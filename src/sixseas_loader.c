/*
 * v3: BACKEND RENDER D3D8 -> OpenGL 1.x (gl4es) SUDAH ADA. Direct3DCreate8 kini membuat device
 * sungguhan: window SDL dgn context GL (cara sama spt loader Luxor), tekstur (A8R8G8B8, X8R8G8B8,
 * R8G8B8, R5G6B5, A1R5G5B5, A4R4G4B4, A8, L8, A8L8, DXT1-5 didekode ke RGBA), vertex FVF + deklarasi
 * shader (tanpa program), transform/viewport, lighting, fog, blend, alpha test, stencil, texture
 * stage (GL_COMBINE), texgen, render target (FBO), letterbox ke layar. Vertex/pixel shader program
 * BELUM didukung (log '!! vertex shader PROGRAMABLE' kalau game memakainya).
 *
 * sixseas_loader.c - loader PE32 (x86) untuk "Secrets Of Six Seas" game.exe,
 * tanpa Wine. Turunan dari luxor_loader.c v20 (test-luxor-loader-v20.yml),
 * memakai ULANG kerangka yang sudah terbukti jalan untuk Luxor3.exe: PE
 * mapper, resolusi IAT generik lewat tabel shim, KERNEL32 lengkap, SEH x86
 * manual, TEB/PEB minimal, gamepad->mouse/keyboard, window SDL2+GL.
 *
 * BEDA UTAMA dari Luxor3.exe (lihat analisis import table game.exe):
 *   - Grafis: game ini TIDAK punya import OPENGL32 sama sekali. Satu-satunya
 *     backend render adalah Direct3D8 (Direct3DCreate8). Tidak ada fallback
 *     OpenGL seperti di Luxor3.
 *     => STATUS SAAT INI: Direct3DCreate8 TRACE-ONLY. Mengembalikan objek COM
 *        palsu (IDirect3D8) yang vtable-nya semua method melompat ke logger
 *        yang mencatat nama method + dikembalikan nilai netral (biasanya 0 =
 *        D3D_OK), supaya kita tahu persis subset method D3D8/IDirect3DDevice8
 *        yang BENAR-BENAR dipanggil game sebelum menulis backend GLES2
 *        sungguhan. Ini BUKAN implementasi render - game akan tetap tidak
 *        tampil grafis, tapi tidak langsung crash di CreateDevice dan log
 *        akan memberi daftar method nyata yang harus diimplementasikan.
 *   - Input: DirectInput8Create (DINPUT8.dll) - stub COM minimal untuk device
 *     keyboard (GetDeviceState 256 byte, diisi dari state tombol yang sama
 *     dipakai jalur USER32/gamepad). SetDataFormat/SetCooperativeLevel/
 *     Acquire semua no-op sukses (DI_OK).
 *   - Audio: OpenAL32 (21 fungsi) + vorbisfile (6 fungsi) - DITERUSKAN ke lib
 *     native lewat dlopen+dlsym (libopenal.so.1 + libvorbisfile.so.3, versi
 *     i386), BUKAN direimplementasi lewat SDL2_mixer seperti fmod di loader
 *     Luxor. Build harus link -lopenal -lvorbisfile (atau dlopen runtime).
 *   - KERNEL32: tambahan vs loader Luxor - SetCurrentDirectoryA, GetFileSize,
 *     CreateFileMappingA, MapViewOfFile, UnmapViewOfFile, Beep, GetProcAddress
 *     (re-exported dari game.exe sendiri tidak dipakai, cuma lookup shim).
 *   - ADVAPI32: + RegOpenKeyExA.
 *   - SHELL32: + SHCreateDirectoryExA, ShellExecuteA.
 *   - SHLWAPI: PathFileExistsA, PathAppendA (DLL baru, tidak ada di Luxor).
 *
 * v2: shim OpenAL32/vorbisfile jadi cdecl (v1 salah stdcall -> crash saat init
 * audio), ov_callbacks by value, OggVorbis_File bayangan, log D3D8 ringkas,
 * Present diberi pacing + input, offset Buffer Lock / RECT LockRect dihormati.
 *
 * Mode -DDRYRUN (atau build non-i386): hanya memetakan, parse import, lapor
 * fungsi mana yang sudah/belum ada shim-nya. Tidak menjalankan kode.
 *
 * Target device: Anbernic RG40xxV (ARM, muOS), via box86 (loader x86 ini
 * jalan di bawah box86; backend GL diteruskan ke gl4es/Mali lewat jalur sama
 * seperti proyek loader Luxor - lihat eglshim.c terpisah).
 */
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdarg.h>
#include <errno.h>
#include <ctype.h>
#include <unistd.h>
#include <fcntl.h>
#include <dirent.h>
#include <fnmatch.h>
#include <limits.h>
#include <time.h>
#include <signal.h>
#include <pthread.h>
#include <malloc.h>
#include <libgen.h>
#include <dlfcn.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/syscall.h>

#if defined(__i386__) && !defined(DRYRUN)
#define CAN_EXEC 1
#include <asm/ldt.h>
#include <ucontext.h>
#include <SDL2/SDL.h>
#include <GL/gl.h>
#endif
#ifdef __i386__
#define WINAPI __attribute__((stdcall))
#else
#define WINAPI
#endif
#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif

typedef uint32_t U;
typedef int32_t  I;

static int g_trace;
#define TR(...) do { if (g_trace) { fprintf(stderr, "[sl] " __VA_ARGS__); } } while (0)

/* ------------------------------------------------------------------ */
/* State global                                                        */
/* ------------------------------------------------------------------ */
static char  g_root[PATH_MAX];      /* "C:\" dipetakan ke sini            */
static char  g_exe_base[64] = "game.exe";
static char  g_cmdline[1024];
static U     g_image_base = 0x400000;
static void *g_peb;
static __thread U t_err;
static __thread U t_tls[64];
static int   g_tls_next;

/* ------------------------------------------------------------------ */
/* Handle table (file, thread, mutex, find, file-mapping)              */
/* ------------------------------------------------------------------ */
enum { H_FREE, H_FD, H_THREAD, H_MUTEX, H_FIND, H_MAP };
typedef struct { int kind; int fd; void *ptr; size_t len; } Hd;
static Hd g_h[1024];
static pthread_mutex_t g_hm = PTHREAD_MUTEX_INITIALIZER;
#define INVALID_HANDLE 0xFFFFFFFFu

static U h_alloc(int kind, int fd, void *ptr) {
    pthread_mutex_lock(&g_hm);
    for (int i = 4; i < 1024; i++) if (g_h[i].kind == H_FREE) {
        g_h[i].kind = kind; g_h[i].fd = fd; g_h[i].ptr = ptr; g_h[i].len = 0;
        pthread_mutex_unlock(&g_hm);
        return (U)(i * 4);
    }
    pthread_mutex_unlock(&g_hm);
    return INVALID_HANDLE;
}
static Hd *h_get(U h) {
    U i = h / 4;
    if ((h & 3) || i == 0 || i >= 1024 || g_h[i].kind == H_FREE) return NULL;
    return &g_h[i];
}
static void h_free(U h) { Hd *p = h_get(h); if (p) { p->kind = H_FREE; p->fd = -1; p->ptr = NULL; p->len = 0; } }

/* ------------------------------------------------------------------ */
/* Path Windows -> Linux. "C:\x" -> <root>/x, '\' -> '/', case-insens. */
/* ------------------------------------------------------------------ */
static void ci_resolve(char *path) {
    if (access(path, F_OK) == 0) return;
    char out[PATH_MAX]; size_t o = 0; const char *p = path;
    if (*p == '/') { out[o++] = '/'; p++; }
    while (*p) {
        char comp[256]; size_t c = 0;
        while (*p && *p != '/' && c < 255) comp[c++] = *p++;
        comp[c] = 0;
        while (*p == '/') p++;
        if (!c) continue;
        char cand[PATH_MAX];
        snprintf(cand, sizeof cand, "%.*s%s", (int)o, out, comp);
        if (access(cand, F_OK) != 0) {
            char dir[PATH_MAX];
            if (o == 0) strcpy(dir, "."); else { memcpy(dir, out, o); dir[o] = 0; }
            DIR *d = opendir(dir);
            if (d) {
                struct dirent *e;
                while ((e = readdir(d))) if (!strcasecmp(e->d_name, comp)) { strncpy(comp, e->d_name, 255); break; }
                closedir(d);
            }
        }
        size_t cl = strlen(comp);
        if (o + cl + 2 >= PATH_MAX) break;
        memcpy(out + o, comp, cl); o += cl;
        if (*p) out[o++] = '/';
    }
    out[o] = 0;
    strcpy(path, out);
}
static void wpath(const char *in, char *out) {
    char tmp[PATH_MAX];
    if (isalpha((unsigned char)in[0]) && in[1] == ':') snprintf(tmp, sizeof tmp, "%s/%s", g_root, in + 2);
    else snprintf(tmp, sizeof tmp, "%s", in);
    for (char *q = tmp; *q; q++) if (*q == '\\') *q = '/';
    strcpy(out, tmp);
    ci_resolve(out);
}

/* ------------------------------------------------------------------ */
/* KERNEL32: error, proses, modul                                      */
/* ------------------------------------------------------------------ */
static U WINAPI w_GetLastError(void) { return t_err; }
static void WINAPI w_SetLastError(U e) { t_err = e; }
#ifdef CAN_EXEC
/* ------------------------------------------------------------------ */
/* SEH Win32 (x86): rantai handler di fs:[0] - sama seperti loader Luxor */
/* ------------------------------------------------------------------ */
typedef int (*SehFn)(U *rec, U *frame, U *ctx, U *dc);
static __thread U t_rec[20];
static __thread U t_ctx[0x2CC / 4];

static U seh_head(void) { U v; __asm__ volatile("movl %%fs:0, %0" : "=r"(v)); return v; }
static void seh_set_head(U v) { __asm__ volatile("movl %0, %%fs:0" :: "r"(v) : "memory"); }

static int seh_dispatch(U *rec, U *ctx) {
    for (U f = seh_head(); f != 0xFFFFFFFFu && f; f = ((U *)(uintptr_t)f)[0]) {
        U *frame = (U *)(uintptr_t)f; U dc = 0;
        SehFn h = (SehFn)(uintptr_t)frame[1];
        TR("SEH: kode=0x%08x frame=%08x handler=%08x\n", rec[0], f, frame[1]);
        int d = h(rec, frame, ctx, &dc);
        TR("SEH: handler balikin %d\n", d);
        if (d == 0) return 1;
    }
    return 0;
}

__attribute__((force_align_arg_pointer))
static void WINAPI w_RtlUnwind(void *target, void *target_ip, U *rec, U retval) {
    (void)target_ip; (void)retval;
    U local[20] = { 0xC0000027u }; U ctx[0x2CC / 4] = { 0x10007u };
    if (!rec) rec = local;
    rec[1] |= target ? 2u : 6u;
    U f = seh_head();
    while (f != 0xFFFFFFFFu && f && f != (U)(uintptr_t)target) {
        U *frame = (U *)(uintptr_t)f; U next = frame[0], dc = 0;
        ((SehFn)(uintptr_t)frame[1])(rec, frame, ctx, &dc);
        seh_set_head(next); f = next;
    }
}

__attribute__((force_align_arg_pointer))
static void WINAPI w_RaiseException(U code, U fl, U n, const U *args) {
    U rec[20] = { code, fl & 1u }; U ctx[0x2CC / 4] = { 0x10007u };
    rec[3] = (U)(uintptr_t)__builtin_return_address(0);
    if (args) { rec[4] = n > 15 ? 15 : n; for (U i = 0; i < rec[4]; i++) rec[5 + i] = args[i]; }
    ctx[0xB8 / 4] = rec[3];
    if (seh_dispatch(rec, ctx)) return;
    fprintf(stderr, "[sl] RaiseException 0x%08x tidak ditangani\n", code); fflush(NULL); _exit(98);
}

__attribute__((noreturn)) static void seh_resume(U *ctx) {
    __asm__ volatile(
        "movl 0xC4(%%eax), %%esp\n\t"
        "pushl 0xB8(%%eax)\n\t" "pushl 0xC0(%%eax)\n\t" "pushl 0xB0(%%eax)\n\t"
        "movl 0x9C(%%eax), %%edi\n\t" "movl 0xA0(%%eax), %%esi\n\t" "movl 0xA4(%%eax), %%ebx\n\t"
        "movl 0xA8(%%eax), %%edx\n\t" "movl 0xAC(%%eax), %%ecx\n\t" "movl 0xB4(%%eax), %%ebp\n\t"
        "popl %%eax\n\t" "popfl\n\t" "ret" :: "a"(ctx));
    __builtin_unreachable();
}

__attribute__((used, force_align_arg_pointer, noreturn)) static void seh_from_fault(void) {
    if (seh_dispatch(t_rec, t_ctx)) seh_resume(t_ctx);
    fprintf(stderr, "[sl] exception di eip=%08x tidak ditangani\n", t_rec[3]); fflush(NULL); _exit(139);
}
__attribute__((naked)) static void seh_entry(void) {
    __asm__("andl $-16, %esp\n\t" "cld\n\t" "call seh_from_fault");
}

static void seh_redirect(greg_t *r, U fault_addr) {
    memset(t_rec, 0, sizeof t_rec); memset(t_ctx, 0, sizeof t_ctx);
    t_rec[0] = 0xC0000005u; t_rec[3] = (U)r[REG_EIP]; t_rec[4] = 2;
    t_rec[5] = (r[REG_ERR] & 2) ? 1 : 0; t_rec[6] = fault_addr;
    U *c = t_ctx; c[0] = 0x10007u;
    c[0x8C/4] = r[REG_GS]; c[0x90/4] = r[REG_FS]; c[0x94/4] = r[REG_ES]; c[0x98/4] = r[REG_DS];
    c[0x9C/4] = r[REG_EDI]; c[0xA0/4] = r[REG_ESI]; c[0xA4/4] = r[REG_EBX]; c[0xA8/4] = r[REG_EDX];
    c[0xAC/4] = r[REG_ECX]; c[0xB0/4] = r[REG_EAX]; c[0xB4/4] = r[REG_EBP]; c[0xB8/4] = r[REG_EIP];
    c[0xBC/4] = r[REG_CS]; c[0xC0/4] = r[REG_EFL]; c[0xC4/4] = r[REG_ESP]; c[0xC8/4] = r[REG_SS];
    r[REG_EIP] = (greg_t)(uintptr_t)seh_entry;
}
#else
static void WINAPI w_RtlUnwind(void *a, void *b, void *c, void *d) { (void)a;(void)b;(void)c;(void)d; fprintf(stderr, "[sl] RtlUnwind dipanggil (belum didukung)\n"); }
static void WINAPI w_RaiseException(U code, U fl, U n, void *args) { (void)fl;(void)n;(void)args; fprintf(stderr, "[sl] RaiseException 0x%08x\n", code); fflush(NULL); _exit(98); }
#endif
static U WINAPI w_TerminateProcess(U h, U code) { (void)h; fflush(NULL); _exit((int)code); }
static void WINAPI w_ExitProcess(U code) { fflush(NULL); _exit((int)code); }
static U WINAPI w_GetCurrentProcess(void) { return 0xFFFFFFFFu; }
static U WINAPI w_GetCurrentProcessId(void) { return (U)getpid(); }
static U WINAPI w_GetCurrentThreadId(void) { return (U)syscall(SYS_gettid); }
static U WINAPI w_UnhandledExceptionFilter(void *p) { (void)p; return 0; }
static void *WINAPI w_SetUnhandledExceptionFilter(void *p) { (void)p; return NULL; }
static U WINAPI w_IsDebuggerPresent(void) { return 0; }
static U WINAPI w_IsProcessorFeaturePresent(U f) { return f == 3 || f == 6 || f == 10; }
static void WINAPI w_OutputDebugStringA(const char *s) { fprintf(stderr, "[dbg] %s", s); }
static U WINAPI w_GetVersionExA(U *v) {
    if (v[0] < 148) return 0;
    v[1] = 5; v[2] = 1; v[3] = 2600; v[4] = 2; ((char *)v)[20] = 0; return 1; }
static void WINAPI w_GetStartupInfoA(U *p) { memset(p, 0, 68); p[0] = 68; }
static const char *WINAPI w_GetCommandLineA(void) { return g_cmdline; }

/* game.exe (Secrets Of Six Seas) butuh d3d8, dinput8, OpenAL32, vorbisfile -
   daftar DLL dikenal beda dari loader Luxor (yang punya opengl32 + fmod). */
static const char *k_dlls[] = { "kernel32","user32","gdi32","advapi32","shell32","shlwapi",
                                 "d3d8","dinput8","openal32","vorbisfile" };
static int known_dll(const char *n) {
    char b[64]; const char *s = strrchr(n, '\\'); if (!s) s = strrchr(n, '/'); s = s ? s + 1 : n;
    size_t l = strlen(s); if (l >= sizeof b) return -1;
    for (size_t i = 0; i <= l; i++) b[i] = (char)tolower((unsigned char)s[i]);
    if (l > 4 && !strcmp(b + l - 4, ".dll")) b[l - 4] = 0;
    for (unsigned i = 0; i < sizeof k_dlls / sizeof *k_dlls; i++) if (!strcmp(b, k_dlls[i])) return (int)i;
    return -1;
}
typedef struct { const char *name; void *fn; } Shim;
extern Shim g_shims[];
static void *shim_lookup(const char *name) {
    for (Shim *s = g_shims; s->name; s++) if (!strcmp(s->name, name)) return s->fn;
    return NULL;
}
static U WINAPI w_GetModuleHandleA(const char *n) {
    if (!n) return g_image_base;
    int i = known_dll(n); TR("GetModuleHandleA(%s) -> %s\n", n, i >= 0 ? "ok" : "NULL");
    if (i < 0) { t_err = 126; return 0; }
    return 0x10000000u + (U)i * 0x10000u;
}
static U WINAPI w_LoadLibraryA(const char *n) {
    int i = known_dll(n); TR("LoadLibraryA(%s) -> %s\n", n, i >= 0 ? "shim" : "NULL");
    if (i < 0) { t_err = 126; return 0; }
    return 0x10000000u + (U)i * 0x10000u;
}
static U WINAPI w_FreeLibrary(U h) { (void)h; return 1; }
static void *WINAPI w_GetProcAddress(U mod, const char *name) {
    (void)mod;
    if ((uintptr_t)name < 0x10000) { t_err = 127; return NULL; }
    void *f = shim_lookup(name);
    TR("GetProcAddress(%s) -> %s\n", name, f ? "shim" : "NULL");
    if (!f) t_err = 127;
    return f;
}
static U WINAPI w_GetModuleFileNameA(U mod, char *buf, U size) {
    (void)mod; char tmp[96]; snprintf(tmp, sizeof tmp, "C:\\%s", g_exe_base);
    U n = (U)strlen(tmp); if (n >= size) n = size ? size - 1 : 0;
    memcpy(buf, tmp, n); if (size) buf[n] = 0; return n;
}

/* ------------------------------------------------------------------ */
/* KERNEL32: memori                                                    */
/* ------------------------------------------------------------------ */
static U WINAPI w_HeapCreate(U o, U i, U m) { (void)o;(void)i;(void)m; return 0x00010000u; }
static U WINAPI w_GetProcessHeap(void) { return 0x00010000u; }
static U WINAPI w_HeapDestroy(U h) { (void)h; return 1; }
static void *WINAPI w_HeapAlloc(U h, U fl, U sz) { (void)h; return (fl & 8) ? calloc(1, sz ? sz : 1) : malloc(sz ? sz : 1); }
static void *WINAPI w_HeapReAlloc(U h, U fl, void *p, U sz) {
    (void)h; size_t old = p ? malloc_usable_size(p) : 0;
    void *n = realloc(p, sz ? sz : 1);
    if (n && (fl & 8) && sz > old) memset((char *)n + old, 0, sz - old);
    return n;
}
static U WINAPI w_HeapFree(U h, U fl, void *p) { (void)h;(void)fl; free(p); return 1; }
static U WINAPI w_HeapSize(U h, U fl, void *p) { (void)h;(void)fl; return p ? (U)malloc_usable_size(p) : 0xFFFFFFFFu; }

typedef struct { void *base; size_t len; } Region;
static Region g_reg[256];
static pthread_mutex_t g_rm = PTHREAD_MUTEX_INITIALIZER;
static void *WINAPI w_VirtualAlloc(void *addr, U size, U type, U prot) {
    size = (size + 4095u) & ~4095u;
    if ((type & 0x2000) || !addr) {
        int pr = PROT_READ | PROT_WRITE | ((prot & 0xF0) ? PROT_EXEC : 0);
        void *p = mmap(addr, size, pr, MAP_PRIVATE | MAP_ANONYMOUS | (addr ? MAP_FIXED_NOREPLACE : 0), -1, 0);
        if (p == MAP_FAILED || (addr && p != addr)) { if (p != MAP_FAILED) munmap(p, size); t_err = 8; return NULL; }
        pthread_mutex_lock(&g_rm);
        for (int i = 0; i < 256; i++) if (!g_reg[i].base) { g_reg[i].base = p; g_reg[i].len = size; break; }
        pthread_mutex_unlock(&g_rm);
        return p;
    }
    return addr;
}
static U WINAPI w_VirtualFree(void *addr, U size, U type) {
    if (type & 0x8000) {
        pthread_mutex_lock(&g_rm);
        for (int i = 0; i < 256; i++) if (g_reg[i].base == addr) { munmap(addr, g_reg[i].len); g_reg[i].base = NULL; break; }
        pthread_mutex_unlock(&g_rm);
    } else if (size) madvise(addr, size, MADV_DONTNEED);
    return 1;
}

/* BARU utk game ini: file-mapping. Game ini mapping file (kemungkinan data
   level/arsip) hanya untuk baca; MAP_PRIVATE langsung cocok 1:1. */
static U WINAPI w_CreateFileMappingA(U hfile, void *sa, U prot, U sizehi, U sizelo, const char *name) {
    (void)sa;(void)name;
    Hd *p = h_get(hfile); if (!p || p->kind != H_FD) { t_err = 6; return 0; }
    int pageprot = (prot == 2) ? PROT_READ : PROT_READ | PROT_WRITE; /* PAGE_READONLY=2 vs PAGE_READWRITE=4 */
    size_t len = ((uint64_t)sizehi << 32) | sizelo;
    if (!len) { struct stat st; if (fstat(p->fd, &st)) { t_err = 6; return 0; } len = (size_t)st.st_size; }
    U h = h_alloc(H_MAP, p->fd, (void *)(uintptr_t)pageprot);
    if (h == INVALID_HANDLE) return INVALID_HANDLE;
    Hd *m = h_get(h); if (m) m->len = len;
    return h;
}
static void *WINAPI w_MapViewOfFile(U hmap, U access_, U offhi, U offlo, U nbytes) {
    (void)access_;
    Hd *p = h_get(hmap); if (!p || p->kind != H_MAP) { t_err = 6; return NULL; }
    int pageprot = (int)(uintptr_t)p->ptr;
    off_t off = (off_t)((((uint64_t)offhi) << 32) | offlo);
    size_t len = nbytes ? nbytes : p->len;
    void *m = mmap(NULL, len, pageprot, MAP_PRIVATE, p->fd, off);
    if (m == MAP_FAILED) { t_err = 8; return NULL; }
    return m;
}
static U WINAPI w_UnmapViewOfFile(void *addr) {
    /* Panjang view per-pointer tidak disimpan; pakai panjang mapping terbesar
       yang pernah dibuat (aman: munmap melepas rentang halaman milik proses
       sendiri di alamat tsb, Linux tidak komplain soal "size" yg kebesaran
       selama rentang itu memang punya kita). */
    size_t maxlen = 0;
    pthread_mutex_lock(&g_hm);
    for (int i = 4; i < 1024; i++) if (g_h[i].kind == H_MAP && g_h[i].len > maxlen) maxlen = g_h[i].len;
    pthread_mutex_unlock(&g_hm);
    if (!maxlen) maxlen = 4096;
    munmap(addr, (maxlen + 4095u) & ~4095u);
    return 1;
}

static U WINAPI w_TlsAlloc(void) { int i = __sync_fetch_and_add(&g_tls_next, 1); return i < 64 ? (U)i : 0xFFFFFFFFu; }
static U WINAPI w_TlsFree(U i) { (void)i; return 1; }
static U WINAPI w_TlsGetValue(U i) { t_err = 0; return i < 64 ? t_tls[i] : 0; }
static U WINAPI w_TlsSetValue(U i, U v) { if (i >= 64) return 0; t_tls[i] = v; return 1; }

static I WINAPI w_InterlockedExchange(volatile I *p, I v) { return __sync_lock_test_and_set(p, v); }
static I WINAPI w_InterlockedIncrement(volatile I *p) { return __sync_add_and_fetch(p, 1); }
static I WINAPI w_InterlockedDecrement(volatile I *p) { return __sync_sub_and_fetch(p, 1); }

/* ------------------------------------------------------------------ */
/* KERNEL32: file I/O                                                  */
/* ------------------------------------------------------------------ */
static U WINAPI w_GetStdHandle(I n) { return n == -10 ? 4 : n == -11 ? 8 : n == -12 ? 12 : INVALID_HANDLE; }
static U WINAPI w_SetStdHandle(I n, U h) { (void)n;(void)h; return 1; }
static U WINAPI w_GetFileType(U h) { Hd *p = h_get(h); if (!p) return 0; return p->fd <= 2 ? 2 : 1; }
static U WINAPI w_SetHandleCount(U n) { return n; }

static U WINAPI w_CreateFileA(const char *name, U acc, U share, void *sa, U disp, U fl, U tmpl) {
    (void)share;(void)sa;(void)fl;(void)tmpl;
    char p[PATH_MAX]; wpath(name, p);
    int fl2 = (acc & 0x40000000u) ? ((acc & 0x80000000u) ? O_RDWR : O_WRONLY) : O_RDONLY;
    switch (disp) { case 1: fl2 |= O_CREAT | O_EXCL; break; case 2: fl2 |= O_CREAT | O_TRUNC; break;
                    case 4: fl2 |= O_CREAT; break; case 5: fl2 |= O_TRUNC; break; default: break; }
    int fd = open(p, fl2, 0644);
    TR("CreateFileA(%s) -> %s fd=%d\n", p, fd >= 0 ? "ok" : strerror(errno), fd);
    if (fd < 0) { t_err = errno == ENOENT ? 2 : errno == EEXIST ? 80 : errno == EACCES ? 5 : 3; return INVALID_HANDLE; }
    return h_alloc(H_FD, fd, NULL);
}
static U WINAPI w_CreateFileW(const uint16_t *name, U acc, U share, void *sa, U disp, U fl, U tmpl) {
    char a[PATH_MAX]; size_t i = 0; for (; name[i] && i < sizeof a - 1; i++) a[i] = name[i] > 255 ? '?' : (char)name[i]; a[i] = 0;
    return w_CreateFileA(a, acc, share, sa, disp, fl, tmpl);
}
static U WINAPI w_CloseHandle(U h) {
    Hd *p = h_get(h); if (!p) { t_err = 6; return 0; }
    if (p->kind == H_FD && p->fd > 2) close(p->fd);
    if (p->kind == H_MUTEX) free(p->ptr);
    if (p->kind == H_FD && p->fd <= 2) return 1;
    h_free(h); return 1;
}
static U WINAPI w_ReadFile(U h, void *buf, U n, U *rd, void *ov) {
    (void)ov; Hd *p = h_get(h); if (!p || p->kind != H_FD) { t_err = 6; return 0; }
    ssize_t r = read(p->fd, buf, n); if (r < 0) { t_err = 5; return 0; }
    if (rd) *rd = (U)r; return 1;
}
static U WINAPI w_WriteFile(U h, const void *buf, U n, U *wr, void *ov) {
    (void)ov; Hd *p = h_get(h); if (!p || p->kind != H_FD) { t_err = 6; return 0; }
    ssize_t r = write(p->fd, buf, n); if (r < 0) { t_err = 5; return 0; }
    if (wr) *wr = (U)r; return 1;
}
static U WINAPI w_WriteConsoleA(U h, const void *buf, U n, U *wr, void *res) { (void)h;(void)res; ssize_t r = write(1, buf, n); if (wr) *wr = r < 0 ? 0 : (U)r; return 1; }
static U WINAPI w_WriteConsoleW(U h, const void *buf, U n, U *wr, void *res) { (void)h;(void)buf;(void)res; if (wr) *wr = n; return 1; }
static U WINAPI w_GetConsoleMode(U h, U *m) { (void)h;(void)m; return 0; }
static U WINAPI w_SetFilePointer(U h, I lo, I *hi, U method) {
    Hd *p = h_get(h); if (!p || p->kind != H_FD) { t_err = 6; return 0xFFFFFFFFu; }
    int64_t off = hi ? (((int64_t)*hi << 32) | (uint32_t)lo) : (int64_t)lo;
    off_t r = lseek(p->fd, (off_t)off, method == 0 ? SEEK_SET : method == 1 ? SEEK_CUR : SEEK_END);
    if (r < 0) { t_err = 87; return 0xFFFFFFFFu; }
    if (hi) *hi = (I)((int64_t)r >> 32);
    return (U)(uint32_t)r;
}
static U WINAPI w_SetEndOfFile(U h) { Hd *p = h_get(h); if (!p) return 0; return ftruncate(p->fd, lseek(p->fd, 0, SEEK_CUR)) == 0; }
static U WINAPI w_FlushFileBuffers(U h) { Hd *p = h_get(h); if (p && p->fd > 2) fsync(p->fd); return 1; }
static U WINAPI w_GetFileAttributesA(const char *n) {
    char p[PATH_MAX]; struct stat st; wpath(n, p);
    if (stat(p, &st)) { t_err = 2; return 0xFFFFFFFFu; }
    return S_ISDIR(st.st_mode) ? 0x10 : 0x80;
}
static U WINAPI w_CreateDirectoryA(const char *n, void *sa) {
    (void)sa; char p[PATH_MAX]; wpath(n, p);
    if (mkdir(p, 0755)) { t_err = errno == EEXIST ? 183 : 3; return 0; }
    return 1;
}
static U WINAPI w_GetCurrentDirectoryA(U size, char *buf) {
    const char *s = "C:\\"; U n = 3; if (size <= n) return n + 1; memcpy(buf, s, n + 1); return n;
}
/* BARU utk game ini (tidak ada di loader Luxor): */
static U WINAPI w_SetCurrentDirectoryA(const char *n) {
    char p[PATH_MAX]; wpath(n, p);
    if (chdir(p)) { t_err = 3; return 0; }
    return 1;
}
static U WINAPI w_GetFileSize(U h, U *hi) {
    Hd *p = h_get(h); if (!p || p->kind != H_FD) { t_err = 6; return 0xFFFFFFFFu; }
    struct stat st; if (fstat(p->fd, &st)) { t_err = 6; return 0xFFFFFFFFu; }
    if (hi) *hi = (U)((uint64_t)st.st_size >> 32);
    return (U)(uint64_t)st.st_size;
}
static void WINAPI w_Beep(U freq, U dur) { (void)freq; usleep(dur * 1000u); } /* no speaker fisik di handheld, cuma delay */

/* FindFirstFile / FindNextFile (WIN32_FIND_DATAA = 320 byte) */
typedef struct { DIR *d; char dir[PATH_MAX]; char pat[260]; } FindCtx;
static void ft_from_unix(time_t t, U *ft) {
    uint64_t v = ((uint64_t)t + 11644473600ull) * 10000000ull; ft[0] = (U)v; ft[1] = (U)(v >> 32);
}
static int find_fill(FindCtx *c, U *fd) {
    struct dirent *e;
    while ((e = readdir(c->d))) {
        if (fnmatch(c->pat, e->d_name, FNM_CASEFOLD)) continue;
        char full[PATH_MAX * 2]; struct stat st;
        snprintf(full, sizeof full, "%s/%s", c->dir, e->d_name);
        if (stat(full, &st)) continue;
        memset(fd, 0, 320);
        fd[0] = S_ISDIR(st.st_mode) ? 0x10 : 0x80;
        ft_from_unix(st.st_mtime, fd + 1); ft_from_unix(st.st_mtime, fd + 3); ft_from_unix(st.st_mtime, fd + 5);
        fd[7] = (U)((uint64_t)st.st_size >> 32); fd[8] = (U)st.st_size;
        strncpy((char *)(fd + 11), e->d_name, 259);
        return 1;
    }
    return 0;
}
static U WINAPI w_FindFirstFileA(const char *pat, U *fd) {
    char p[PATH_MAX]; snprintf(p, sizeof p, "%s", pat);
    for (char *q = p; *q; q++) if (*q == '\\') *q = '/';
    char *slash = strrchr(p, '/'); char dirw[PATH_MAX]; char patt[260];
    if (slash) { *slash = 0; snprintf(dirw, sizeof dirw, "%s", p[0] ? p : "/"); snprintf(patt, sizeof patt, "%s", slash + 1); }
    else { strcpy(dirw, "."); snprintf(patt, sizeof patt, "%s", p); }
    char dirr[PATH_MAX]; wpath(dirw, dirr);
    if (!strcmp(patt, "*.*")) strcpy(patt, "*");
    DIR *d = opendir(dirr); if (!d) { t_err = 3; return INVALID_HANDLE; }
    FindCtx *c = calloc(1, sizeof *c); c->d = d; snprintf(c->dir, sizeof c->dir, "%s", dirr); snprintf(c->pat, sizeof c->pat, "%s", patt);
    if (!find_fill(c, fd)) { closedir(d); free(c); t_err = 2; return INVALID_HANDLE; }
    return h_alloc(H_FIND, -1, c);
}
static U WINAPI w_FindNextFileA(U h, U *fd) {
    Hd *p = h_get(h); if (!p || p->kind != H_FIND) { t_err = 6; return 0; }
    if (!find_fill(p->ptr, fd)) { t_err = 18; return 0; }
    return 1;
}
static U WINAPI w_FindClose(U h) {
    Hd *p = h_get(h); if (!p || p->kind != H_FIND) return 0;
    FindCtx *c = p->ptr; closedir(c->d); free(c); h_free(h); return 1;
}

/* ------------------------------------------------------------------ */
/* KERNEL32: waktu                                                     */
/* ------------------------------------------------------------------ */
static void WINAPI w_GetSystemTimeAsFileTime(U *ft) {
    struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
    uint64_t v = ((uint64_t)ts.tv_sec + 11644473600ull) * 10000000ull + (uint64_t)ts.tv_nsec / 100;
    ft[0] = (U)v; ft[1] = (U)(v >> 32);
}
static void st_fill(uint16_t *st, const struct tm *tm, int ms) {
    st[0] = (uint16_t)(tm->tm_year + 1900); st[1] = (uint16_t)(tm->tm_mon + 1); st[2] = (uint16_t)tm->tm_wday;
    st[3] = (uint16_t)tm->tm_mday; st[4] = (uint16_t)tm->tm_hour; st[5] = (uint16_t)tm->tm_min; st[6] = (uint16_t)tm->tm_sec; st[7] = (uint16_t)ms;
}
static void WINAPI w_GetLocalTime(uint16_t *st) {
    struct timeval tv; gettimeofday(&tv, NULL); struct tm tm; time_t t = tv.tv_sec; localtime_r(&t, &tm); st_fill(st, &tm, tv.tv_usec / 1000);
}
static U WINAPI w_FileTimeToSystemTime(const U *ft, uint16_t *st) {
    uint64_t v = ((uint64_t)ft[1] << 32) | ft[0]; time_t t = (time_t)(v / 10000000ull - 11644473600ull);
    struct tm tm; gmtime_r(&t, &tm); st_fill(st, &tm, (int)((v / 10000ull) % 1000)); return 1;
}
static U WINAPI w_FileTimeToLocalFileTime(const U *ft, U *out) {
    uint64_t v = ((uint64_t)ft[1] << 32) | ft[0]; time_t t = (time_t)(v / 10000000ull - 11644473600ull);
    struct tm tm; localtime_r(&t, &tm); v += (uint64_t)tm.tm_gmtoff * 10000000ull; out[0] = (U)v; out[1] = (U)(v >> 32); return 1;
}
static U WINAPI w_GetTimeZoneInformation(void *tz) { memset(tz, 0, 172); return 0; }
static U WINAPI w_GetTickCount(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return (U)(ts.tv_sec * 1000ull + ts.tv_nsec / 1000000); }
static U WINAPI w_QueryPerformanceCounter(int64_t *c) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); *c = (int64_t)ts.tv_sec * 1000000000ll + ts.tv_nsec; return 1; }
static U WINAPI w_QueryPerformanceFrequency(int64_t *f) { *f = 1000000000ll; return 1; }
static void WINAPI w_Sleep(U ms) { usleep(ms * 1000u); }

/* ------------------------------------------------------------------ */
/* KERNEL32: sinkronisasi dan thread                                   */
/* ------------------------------------------------------------------ */
static pthread_mutex_t *cs_get(U *cs) {
    if (!cs[0]) {
        pthread_mutex_t *m = malloc(sizeof *m); pthread_mutexattr_t a;
        pthread_mutexattr_init(&a); pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE); pthread_mutex_init(m, &a);
        if (!__sync_bool_compare_and_swap(&cs[0], 0, (U)(uintptr_t)m)) { pthread_mutex_destroy(m); free(m); }
    }
    return (pthread_mutex_t *)(uintptr_t)cs[0];
}
static void WINAPI w_InitializeCriticalSection(U *cs) { cs[0] = 0; cs_get(cs); }
static void WINAPI w_DeleteCriticalSection(U *cs) { if (cs[0]) { pthread_mutex_destroy((void *)(uintptr_t)cs[0]); free((void *)(uintptr_t)cs[0]); cs[0] = 0; } }
static void WINAPI w_EnterCriticalSection(U *cs) { pthread_mutex_lock(cs_get(cs)); }
static void WINAPI w_LeaveCriticalSection(U *cs) { pthread_mutex_unlock(cs_get(cs)); }
static U WINAPI w_CreateMutexA(void *sa, U owner, const char *name) {
    (void)sa;(void)owner;(void)name; t_err = 0;
    return h_alloc(H_MUTEX, -1, NULL);
}

typedef U (WINAPI *ThreadFn)(void *);
typedef struct { ThreadFn fn; void *arg; pthread_t th; volatile int done; U code; } Thr;
#ifdef CAN_EXEC
static void setup_thread_teb(size_t stack_bytes);
#endif
static void *thr_tramp(void *a) {
    Thr *t = a;
#ifdef CAN_EXEC
    setup_thread_teb(1 << 20);
#endif
    t->code = t->fn(t->arg); t->done = 1; return NULL;
}
static U WINAPI w_CreateThread(void *sa, U stack, ThreadFn fn, void *arg, U flags, U *tid) {
    (void)sa;
    if (flags & 4) fprintf(stderr, "[sl] CreateThread CREATE_SUSPENDED diabaikan\n");
    Thr *t = calloc(1, sizeof *t); t->fn = fn; t->arg = arg;
    pthread_attr_t at; pthread_attr_init(&at); pthread_attr_setstacksize(&at, stack > (1u << 20) ? stack : (1u << 20));
    if (pthread_create(&t->th, &at, thr_tramp, t)) { free(t); t_err = 8; return 0; }
    pthread_detach(t->th);
    if (tid) *tid = 1;
    return h_alloc(H_THREAD, -1, t);
}
static U WINAPI w_SetThreadPriority(U h, I p) { (void)h;(void)p; return 1; }
static U WINAPI w_TerminateThread(U h, U code) {
    Hd *p = h_get(h); if (!p || p->kind != H_THREAD) return 0;
    Thr *t = p->ptr; (void)code; if (!t->done) pthread_cancel(t->th); t->done = 1; return 1;
}
static U WINAPI w_WaitForMultipleObjects(U n, const U *hs, U all, U ms) {
    uint64_t waited = 0;
    for (;;) {
        U done = 0, first = 0xFFFFFFFFu;
        for (U i = 0; i < n; i++) {
            Hd *p = h_get(hs[i]); int sig = !p || p->kind == H_MUTEX || (p->kind == H_THREAD && ((Thr *)p->ptr)->done);
            if (sig) { done++; if (first == 0xFFFFFFFFu) first = i; }
        }
        if (all ? done == n : done > 0) return all ? 0 : first;
        if (ms != 0xFFFFFFFFu && waited >= ms) return 0x102;
        usleep(1000); waited++;
    }
}

/* ------------------------------------------------------------------ */
/* KERNEL32: string, locale (cukup untuk init CRT locale "C")          */
/* ------------------------------------------------------------------ */
static void *WINAPI w_GetEnvironmentStrings(void) { static char e[2]; return e; }
static void *WINAPI w_GetEnvironmentStringsW(void) { static uint16_t e[2]; return e; }
static U WINAPI w_FreeEnvironmentStringsA(void *p) { (void)p; return 1; }
static U WINAPI w_FreeEnvironmentStringsW(void *p) { (void)p; return 1; }
static U WINAPI w_SetEnvironmentVariableA(const char *a, const char *b) { (void)a;(void)b; return 1; }
static U WINAPI w_GetACP(void) { return 1252; }
static U WINAPI w_GetOEMCP(void) { return 437; }
static U WINAPI w_GetConsoleCP(void) { return 437; }
static U WINAPI w_GetConsoleOutputCP(void) { return 437; }
static U WINAPI w_IsValidCodePage(U cp) { (void)cp; return 1; }
static U WINAPI w_GetCPInfo(U cp, U *info) { (void)cp; memset(info, 0, 20); info[0] = 1; return 1; }
static U WINAPI w_GetUserDefaultLCID(void) { return 0x409; }
static U WINAPI w_IsValidLocale(U l, U f) { (void)l;(void)f; return 1; }
static U WINAPI w_EnumSystemLocalesA(void *cb, U f) { (void)cb;(void)f; return 1; }
static I WINAPI w_GetLocaleInfoA(U lcid, U type, char *buf, I n) {
    (void)lcid; const char *s = type == 0x1004 ? "1252" : type == 0xB ? "437" : NULL;
    if (!s) { t_err = 87; return 0; }
    I l = (I)strlen(s) + 1; if (n && n >= l) memcpy(buf, s, l); return l;
}
static I WINAPI w_GetLocaleInfoW(U lcid, U type, uint16_t *buf, I n) { (void)lcid;(void)type;(void)buf;(void)n; t_err = 87; return 0; }
static U ctype1(unsigned c) {
    U m = 0; if (c > 127) return 0;
    if (isupper(c)) m |= 0x1; if (islower(c)) m |= 0x2; if (isdigit(c)) m |= 0x4; if (isspace(c)) m |= 0x8;
    if (ispunct(c)) m |= 0x10; if (iscntrl(c)) m |= 0x20; if (c == ' ' || c == '\t') m |= 0x40;
    if (isxdigit(c)) m |= 0x80; if (isalpha(c)) m |= 0x100; return m;
}
static U WINAPI w_GetStringTypeA(U lcid, U type, const char *s, I n, uint16_t *out) {
    (void)lcid; if (type != 1) return 0; if (n < 0) n = (I)strlen(s) + 1;
    for (I i = 0; i < n; i++) out[i] = (uint16_t)ctype1((unsigned char)s[i]); return 1;
}
static U WINAPI w_GetStringTypeW(U type, const uint16_t *s, I n, uint16_t *out) {
    if (type != 1) return 0; if (n < 0) { n = 0; while (s[n]) n++; n++; }
    for (I i = 0; i < n; i++) out[i] = (uint16_t)ctype1(s[i]); return 1;
}
static I WINAPI w_LCMapStringA(U lcid, U fl, const char *s, I n, char *d, I dn) {
    (void)lcid; if (n < 0) n = (I)strlen(s) + 1; if (!dn) return n; if (dn < n) { t_err = 122; return 0; }
    for (I i = 0; i < n; i++) { unsigned char c = (unsigned char)s[i]; d[i] = (char)((fl & 0x100) ? tolower(c) : (fl & 0x200) ? toupper(c) : c); }
    return n;
}
static I WINAPI w_LCMapStringW(U lcid, U fl, const uint16_t *s, I n, uint16_t *d, I dn) {
    (void)lcid; if (n < 0) { n = 0; while (s[n]) n++; n++; } if (!dn) return n; if (dn < n) { t_err = 122; return 0; }
    for (I i = 0; i < n; i++) { uint16_t c = s[i]; d[i] = (c < 128) ? (uint16_t)((fl & 0x100) ? tolower(c) : (fl & 0x200) ? toupper(c) : c) : c; }
    return n;
}
static I WINAPI w_CompareStringA(U lcid, U fl, const char *a, I na, const char *b, I nb) {
    (void)lcid; if (na < 0) na = (I)strlen(a); if (nb < 0) nb = (I)strlen(b);
    I m = na < nb ? na : nb; int r = (fl & 1) ? strncasecmp(a, b, m) : memcmp(a, b, m);
    if (!r) r = na - nb; return r < 0 ? 1 : r == 0 ? 2 : 3;
}
static I WINAPI w_CompareStringW(U lcid, U fl, const uint16_t *a, I na, const uint16_t *b, I nb) {
    (void)lcid; if (na < 0) { na = 0; while (a[na]) na++; } if (nb < 0) { nb = 0; while (b[nb]) nb++; }
    I m = na < nb ? na : nb; int r = 0;
    for (I i = 0; i < m && !r; i++) { int x = a[i], y = b[i]; if (fl & 1) { if (x < 128) x = tolower(x); if (y < 128) y = tolower(y); } r = x - y; }
    if (!r) r = na - nb; return r < 0 ? 1 : r == 0 ? 2 : 3;
}
static I WINAPI w_MultiByteToWideChar(U cp, U fl, const char *s, I n, uint16_t *d, I dn) {
    (void)cp;(void)fl; if (n < 0) n = (I)strlen(s) + 1; if (!dn) return n; if (dn < n) { t_err = 122; return 0; }
    for (I i = 0; i < n; i++) d[i] = (unsigned char)s[i]; return n;
}
static I WINAPI w_WideCharToMultiByte(U cp, U fl, const uint16_t *s, I n, char *d, I dn, const char *df, U *ud) {
    (void)cp;(void)fl;(void)df; if (ud) *ud = 0; if (n < 0) { n = 0; while (s[n]) n++; n++; } if (!dn) return n; if (dn < n) { t_err = 122; return 0; }
    for (I i = 0; i < n; i++) d[i] = s[i] > 255 ? '?' : (char)s[i]; return n;
}
static U WINAPI w_FormatMessageA(U fl, const void *src, U id, U lang, char *buf, U n, void *args) {
    (void)fl;(void)src;(void)id;(void)lang;(void)args; const char *m = "Win32 error"; U l = (U)strlen(m);
    if (n > l) { memcpy(buf, m, l + 1); return l; } return 0;
}
static void *WINAPI w_LocalFree(void *p) { (void)p; return NULL; }
static U WINAPI w_LCMapDummy(void) { return 0; }

/* ------------------------------------------------------------------ */
/* ADVAPI32, SHELL32, SHLWAPI                                          */
/* ------------------------------------------------------------------ */
static U WINAPI w_RegOpenKeyA(U k, const char *s, U *out) { (void)k;(void)s;(void)out; return 2; } /* ERROR_FILE_NOT_FOUND: pakai default game */
static U WINAPI w_RegOpenKeyExA(U k, const char *s, U opt, U rights, U *out) { (void)k;(void)s;(void)opt;(void)rights;(void)out; return 2; }
static U WINAPI w_RegQueryValueExA(U k, const char *n, U *r, U *t, void *d, U *c) { (void)k;(void)n;(void)r;(void)t;(void)d;(void)c; return 2; }
static U WINAPI w_RegCloseKey(U k) { (void)k; return 0; }
static void ensure_savedir(void) { char p[PATH_MAX]; snprintf(p, sizeof p, "%s/save", g_root); mkdir(p, 0755); }
static U WINAPI w_SHGetFolderPathA(void *hwnd, I csidl, void *tok, U fl, char *path) { (void)hwnd;(void)csidl;(void)tok;(void)fl; ensure_savedir(); strcpy(path, "C:\\save"); return 0; }
static U WINAPI w_SHGetSpecialFolderPathA(void *hwnd, char *path, I csidl, I create) { (void)hwnd;(void)csidl;(void)create; ensure_savedir(); strcpy(path, "C:\\save"); return 1; }
/* BARU utk game ini: */
static U WINAPI w_SHCreateDirectoryExA(void *hwnd, const char *path, void *sa) {
    (void)hwnd;(void)sa; char p[PATH_MAX]; wpath(path, p);
    /* bikin direktori secara rekursif, mirip mkdir -p */
    char tmp[PATH_MAX]; snprintf(tmp, sizeof tmp, "%s", p);
    for (char *q = tmp + 1; *q; q++) if (*q == '/') { *q = 0; mkdir(tmp, 0755); *q = '/'; }
    mkdir(tmp, 0755);
    return 0; /* ERROR_SUCCESS */
}
static U WINAPI w_ShellExecuteA(void *hwnd, const char *op, const char *file, const char *params, const char *dir, I show) {
    (void)hwnd;(void)params;(void)dir;(void)show;
    /* Dipanggil game biasanya utk buka URL (misal "install.url"/situs publisher) atau EXE lain.
       Di handheld tidak ada browser - log saja dan anggap sukses supaya game tidak macet. */
    TR("ShellExecuteA(op=%s file=%s) -> diabaikan (tidak ada browser di handheld)\n", op ? op : "", file ? file : "");
    return (U)33; /* > 32 dianggap sukses oleh Win32 */
}
static U WINAPI w_PathFileExistsA(const char *path) {
    char p[PATH_MAX]; wpath(path, p);
    return access(p, F_OK) == 0 ? 1 : 0;
}
static char *WINAPI w_PathAppendA(char *path, const char *more) {
    if (!path || !more || !*more) return path;
    size_t l = strlen(path);
    if (l && path[l - 1] != '\\' && path[l - 1] != '/') { path[l] = '\\'; path[l + 1] = 0; l++; }
    strcat(path, more);
    return path;
}

/* ------------------------------------------------------------------ */
/* d3d8.dll: TRACE-ONLY. Direct3DCreate8 mengembalikan objek COM palsu     */
/* (vtable IDirect3D8) yang setiap method-nya mencatat nama + argumen      */
/* lalu kembalikan nilai netral (umumnya 0 = D3D_OK, kecuali yang perlu    */
/* mengembalikan pointer device/surface -> dikembalikan objek trace lain  */
/* juga, supaya chain panggilan device->method tidak langsung crash).     */
/*                                                                          */
/* TUJUAN: dari log ini kita tahu urutan + argumen method D3D8 yang BENAR  */
/* dipakai game (CreateDevice, SetRenderState yang mana, format tekstur,   */
/* fixed-function vs shader, dst) SEBELUM menulis backend GLES2 sungguhan. */
/* Game kemungkinan besar akan berhenti/exit setelah beberapa frame karena */
/* tidak ada gambar nyata yang tampil - itu diharapkan di tahap ini.       */
/* ------------------------------------------------------------------ */
#define D3D_MAXMETHODS 100
#ifdef __i386__
#define CDECL_ __attribute__((cdecl))
#else
#define CDECL_
#endif

typedef struct ComTrace {
    void **lpVtbl;                 /* WAJIB field pertama: COM = [this] -> vtable */
    void *vtbl[D3D_MAXMETHODS];    /* vtable inline, dipakai stub DInput8 */
    const char **names;
    int refcount;
    int kind; U w, h, len; void *mem;   /* dipakai objek D3D8 (tekstur/surface/buffer) */
    void *parent; U fmt, usage, pool;   /* surface -> tekstur induknya; format/usage/pool */
    struct ComTrace *level[12];                    /* tekstur: surface per mip level (dibuat sekali) */
    U nlev, dirty, glid, lvl, lvl_locked, samp_sig, fbo, zrb, rt_alloc, dead;   /* backend GL */
} ComTrace;

static int g_d3d_log_count;
/* generik utk DInput8 (slot yg tidak punya implementasi khusus) */
static void *WINAPI trace_simple(ComTrace *self, int slot, const char *name) {
    if (g_d3d_log_count++ < 1500) fprintf(stderr, "[sl][d3d8-trace] this=%p slot=%d %s()\n", (void *)self, slot, name ? name : "?");
    return NULL;
}
static I WINAPI t_QueryInterface(ComTrace *self, void *riid, void **out) { (void)riid; if (out) *out = self; self->refcount++; return 0; }
static U WINAPI t_AddRef(ComTrace *self) { return (U)++self->refcount; }
static U WINAPI t_Release(ComTrace *self) { self->refcount--; return (U)(self->refcount > 0 ? self->refcount : 0); }

static ComTrace *com_trace_new(const char **names) {
    ComTrace *c = calloc(1, sizeof *c);
    c->lpVtbl = c->vtbl;
    c->names = names; c->refcount = 1;
    for (int i = 0; i < D3D_MAXMETHODS; i++) c->vtbl[i] = (void *)(uintptr_t)trace_simple;
    c->vtbl[0] = (void *)(uintptr_t)t_QueryInterface;
    c->vtbl[1] = (void *)(uintptr_t)t_AddRef;
    c->vtbl[2] = (void *)(uintptr_t)t_Release;
    return c;
}

/* ---------------- spesifikasi method: nama + jumlah argumen (TANPA this) ---------------- */
typedef struct { const char *n; signed char argc; } MSpec;
enum { K_D3D, K_DEV, K_TEX, K_SURF, K_BUF, K_COUNT };
static const char *const kind_name[K_COUNT] = { "D3D8", "Device8", "Texture8", "Surface8", "Buffer8" };
#define IU {"QueryInterface",2},{"AddRef",0},{"Release",0}

static const MSpec spec_d3d[] = { IU,
    {"RegisterSoftwareDevice",1},{"GetAdapterCount",0},{"GetAdapterIdentifier",3},{"GetAdapterModeCount",1},
    {"EnumAdapterModes",3},{"GetAdapterDisplayMode",2},{"CheckDeviceType",5},{"CheckDeviceFormat",6},
    {"CheckDeviceMultiSampleType",5},{"CheckDepthStencilMatch",5},{"GetDeviceCaps",3},{"GetAdapterMonitor",1},
    {"CreateDevice",6} };                                                             /* 0..15 */
static const MSpec spec_dev[] = { IU,
    {"TestCooperativeLevel",0},{"GetAvailableTextureMem",0},{"ResourceManagerDiscardBytes",1},   /* 3-5 */
    {"GetDirect3D",1},{"GetDeviceCaps",1},{"GetDisplayMode",1},{"GetCreationParameters",1},      /* 6-9 */
    {"SetCursorProperties",3},{"SetCursorPosition",3},{"ShowCursor",1},{"CreateAdditionalSwapChain",2}, /* 10-13 */
    {"Reset",1},{"Present",4},{"GetBackBuffer",3},{"GetRasterStatus",1},{"SetGammaRamp",2},{"GetGammaRamp",1}, /* 14-19 */
    {"CreateTexture",7},{"CreateVolumeTexture",8},{"CreateCubeTexture",6},{"CreateVertexBuffer",5},{"CreateIndexBuffer",5}, /* 20-24 */
    {"CreateRenderTarget",6},{"CreateDepthStencilSurface",5},{"CreateImageSurface",4},           /* 25-27 */
    {"CopyRects",5},{"UpdateTexture",2},{"GetFrontBuffer",1},{"SetRenderTarget",2},{"GetRenderTarget",1},{"GetDepthStencilSurface",1}, /* 28-33 */
    {"BeginScene",0},{"EndScene",0},{"Clear",6},                                                 /* 34-36 */
    {"SetTransform",2},{"GetTransform",2},{"MultiplyTransform",2},{"SetViewport",1},{"GetViewport",1}, /* 37-41 */
    {"SetMaterial",1},{"GetMaterial",1},{"SetLight",2},{"GetLight",2},{"LightEnable",2},{"GetLightEnable",2}, /* 42-47 */
    {"SetClipPlane",2},{"GetClipPlane",2},{"SetRenderState",2},{"GetRenderState",2},             /* 48-51 */
    {"BeginStateBlock",0},{"EndStateBlock",1},{"ApplyStateBlock",1},{"CaptureStateBlock",1},{"DeleteStateBlock",1},{"CreateStateBlock",2}, /* 52-57 */
    {"SetClipStatus",1},{"GetClipStatus",1},{"GetTexture",2},{"SetTexture",2},{"GetTextureStageState",3},{"SetTextureStageState",3}, /* 58-63 */
    {"ValidateDevice",1},{"GetInfo",3},{"SetPaletteEntries",2},{"GetPaletteEntries",2},{"SetCurrentTexturePalette",1},{"GetCurrentTexturePalette",1}, /* 64-69 */
    {"DrawPrimitive",3},{"DrawIndexedPrimitive",5},{"DrawPrimitiveUP",4},{"DrawIndexedPrimitiveUP",8},{"ProcessVertices",5}, /* 70-74 */
    {"CreateVertexShader",4},{"SetVertexShader",1},{"GetVertexShader",1},{"DeleteVertexShader",1},   /* 75-78 */
    {"SetVertexShaderConstant",3},{"GetVertexShaderConstant",3},{"GetVertexShaderDeclaration",3},{"GetVertexShaderFunction",3}, /* 79-82 */
    {"SetStreamSource",3},{"GetStreamSource",3},{"SetIndices",2},{"GetIndices",2},               /* 83-86 */
    {"CreatePixelShader",2},{"SetPixelShader",1},{"GetPixelShader",1},{"DeletePixelShader",1},   /* 87-90 */
    {"SetPixelShaderConstant",3},{"GetPixelShaderConstant",3},{"GetPixelShaderFunction",3},      /* 91-93 */
    {"DrawRectPatch",3},{"DrawTriPatch",3},{"DeletePatch",1} };                                  /* 94-96 */
static const MSpec spec_tex[] = { IU,
    {"GetDevice",1},{"SetPrivateData",4},{"GetPrivateData",3},{"FreePrivateData",1},{"SetPriority",1},{"GetPriority",0},{"PreLoad",0},{"GetType",0}, /* 3-10 */
    {"SetLOD",1},{"GetLOD",0},{"GetLevelCount",0},{"GetLevelDesc",2},{"GetSurfaceLevel",2},{"LockRect",4},{"UnlockRect",1},{"AddDirtyRect",1} }; /* 11-18 */
static const MSpec spec_surf[] = { IU,
    {"GetDevice",1},{"SetPrivateData",4},{"GetPrivateData",3},{"FreePrivateData",1},
    {"GetContainer",2},{"GetDesc",1},{"LockRect",3},{"UnlockRect",0} };                         /* 3-10 */
static const MSpec spec_buf[] = { IU,
    {"GetDevice",1},{"SetPrivateData",4},{"GetPrivateData",3},{"FreePrivateData",1},{"SetPriority",1},{"GetPriority",0},{"PreLoad",0},{"GetType",0}, /* 3-10 */
    {"Lock",4},{"Unlock",0},{"GetDesc",1} };                                                     /* 11-13 */
_Static_assert(sizeof(spec_d3d) / sizeof(spec_d3d[0]) == 16, "IDirect3D8 harus 16 slot");
_Static_assert(sizeof(spec_dev) / sizeof(spec_dev[0]) == 97, "IDirect3DDevice8 harus 97 slot");

/* ---------------- objek + dispatcher ---------------- */
typedef struct { int kind, slot; const char *name; } TCtx;
static void **vt_get(int kind);
static ComTrace *g_d3d_obj, *g_dev_obj;

static ComTrace *tobj_new(int kind, U w, U h, U len) {
    ComTrace *c = calloc(1, sizeof *c);
    c->lpVtbl = vt_get(kind); c->kind = kind; c->refcount = 1; c->w = w; c->h = h; c->len = len;
    return c;
}
static ComTrace *out_obj(U p, int kind, U w, U h, U len) {
    static int n_log;
    if (!p) return NULL;
    if (n_log++ < 400) fprintf(stderr, "[sl][d3d8-trace]   alokasi objek %s %ux%u len=%u\n", kind_name[kind], w, h, len);
    ComTrace *o = tobj_new(kind, w, h, len);
    *(void **)(uintptr_t)p = o;
    return o;
}
static U fmt_bytes_pp(U f) {            /* byte per pixel utk format non-kompresi */
    switch (f) {
    case 20: return 3;
    case 21: case 22: case 31: case 34: case 62: case 63: case 64: case 65: case 71: case 75: case 77: case 79: return 4;
    case 23: case 24: case 25: case 26: case 30: case 40: case 51: case 60: case 61: case 70: case 73: case 80: return 2;
    default: return (f == 27 || f == 28 || f == 41 || f == 50 || f == 52) ? 1 : 4;
    }
}
static U fmt_pitch(U f, U w) {          /* pitch baris (untuk DXT = pitch baris blok 4x4) */
    if (f == 0x31545844u) return ((w + 3) / 4 ? (w + 3) / 4 : 1) * 8;
    if (f >= 0x32545844u && f <= 0x35545844u) return ((w + 3) / 4 ? (w + 3) / 4 : 1) * 16;
    return w * fmt_bytes_pp(f);
}
static U fmt_size(U f, U w, U h) {
    if (f == 0x31545844u || (f >= 0x32545844u && f <= 0x35545844u)) { U bh = (h + 3) / 4; return fmt_pitch(f, w) * (bh ? bh : 1); }
    return fmt_pitch(f, w) * h;
}
static void fill_desc(U *p, ComTrace *o, U w, U h) {   /* D3DSURFACE_DESC (8 dword) */
    U f = o->fmt ? o->fmt : 22;
    p[0] = f; p[1] = 1 /* D3DRTYPE_SURFACE */; p[2] = o->usage; p[3] = o->pool; p[4] = fmt_size(f, w, h);
    p[5] = 0; p[6] = w; p[7] = h;
}
static void *obj_mem(ComTrace *c, U bytes) { if (!c->mem) c->mem = calloc(1, bytes ? bytes : 16); return c->mem; }


/* ---------------- state device D3D8 (disimpan; backend GL membacanya saat Draw) ---------------- */
static U g_xf[300][16];                 /* VIEW=2, PROJ=3, TEX0-7=16..23, WORLD=256+n */
static U g_rs[256], g_tss[8][40], g_vp[6], g_mat[17], g_light[16][26], g_lighten[16];
static ComTrace *g_tex[8], *g_stream[16], *g_ib, *g_rt;
static U g_stride[16], g_ibbase, g_vs, g_ps;
static ComTrace *g_bb, *g_zs;
static U g_vsconst[96][4];              /* konstanta vertex shader c0..c95 */
static float f_of(U u) { float f; memcpy(&f, &u, 4); return f; }
static U u_of(float f) { U u; memcpy(&u, &f, 4); return u; }
static int xf_idx(U st) {
    if (st == 2) return 0; if (st == 3) return 1;
    if (st >= 16 && st < 24) return 2 + (int)(st - 16);
    if (st >= 256 && st < 256 + 280) return 10 + (int)(st - 256);
    return -1;
}

/* ---- layout vertex: dari FVF atau dari deklarasi vertex shader D3D8 (D3DVSD_*) ---- */
/* type: -1 tidak ada, 0..3 = FLOAT1..4, 4 = D3DCOLOR, 5 = UBYTE4, 6 = SHORT2, 7 = SHORT4 */
typedef struct { int type, stream, off; } VAttr;
typedef struct { VAttr pos, nrm, dif, spc, tc[8]; int rhw, valid, prog; U fvf_stride; } VLayout;
#define VS_MAX 64
static VLayout g_vstab[VS_MAX];
static int g_vstn;
static int vt_size(int t) { static const int s[8] = { 4, 8, 12, 16, 4, 4, 4, 8 }; return (t >= 0 && t < 8) ? s[t] : 0; }
static void layout_clear(VLayout *L) {
    memset(L, 0, sizeof *L);
    L->pos.type = L->nrm.type = L->dif.type = L->spc.type = -1;
    for (int i = 0; i < 8; i++) L->tc[i].type = -1;
}
static void layout_from_fvf(U fvf, VLayout *L) {
    layout_clear(L); L->valid = 1;
    int off = 0, pos = (int)(fvf & 0xE);
    if (pos == 4) { L->pos = (VAttr){ 3, 0, 0 }; L->rhw = 1; off = 16; }
    else if (pos >= 2) { L->pos = (VAttr){ 2, 0, 0 }; off = 12; if (pos >= 6) off += 4 * ((pos - 4) / 2); }
    if (fvf & 0x10) { L->nrm = (VAttr){ 2, 0, off }; off += 12; }
    if (fvf & 0x20) off += 4;
    if (fvf & 0x40) { L->dif = (VAttr){ 4, 0, off }; off += 4; }
    if (fvf & 0x80) { L->spc = (VAttr){ 4, 0, off }; off += 4; }
    int nt = (int)((fvf >> 8) & 0xF); if (nt > 8) nt = 8;
    for (int i = 0; i < nt; i++) {
        int code = (int)((fvf >> (16 + 2 * i)) & 3), n = code == 0 ? 2 : code == 1 ? 3 : code == 2 ? 4 : 1;
        L->tc[i] = (VAttr){ n - 1, 0, off }; off += 4 * n;
    }
    L->fvf_stride = (U)off;
}
static void layout_from_decl(const U *t, VLayout *L, int prog) {
    layout_clear(L); L->valid = 1; L->prog = prog;
    int st = 0, off[16] = { 0 };
    for (int guard = 0; t && guard < 256; guard++) {
        U v = *t++; if (v == 0xFFFFFFFFu) break;
        switch (v >> 29) {
        case 1: st = (int)(v & 0xF); break;
        case 2: {
            int reg = (int)(v & 0x1F), ty = (int)((v >> 16) & 0xF); VAttr a = { ty, st, off[st] };
            if (reg == 0) { L->pos = a; if (ty == 3) L->rhw = 1; }
            else if (reg == 3) L->nrm = a;
            else if (reg == 5) L->dif = a;
            else if (reg == 6) L->spc = a;
            else if (reg >= 7 && reg <= 14) L->tc[reg - 7] = a;
            off[st] += vt_size(ty); break; }
        case 3: off[st] += 4 * (int)((v >> 16) & 0xF); break;
        case 4: t += (v >> 25) & 0xF; break;      /* D3DVSD_CONST(n) diikuti 4n dword */
        default: break;
        }
    }
}
/* layout untuk g_vs saat ini (FVF langsung, atau handle dari CreateVertexShader) */
static const VLayout *vs_layout(void) {
    static VLayout cur; static U last = 0xFFFFFFFEu;
    if (g_vs & 0x80000000u) {
        U i = (g_vs & 0x7FFFFFFFu) - 1;
        return i < (U)g_vstn && g_vstab[i].valid ? &g_vstab[i] : NULL;
    }
    if (!g_vs) return NULL;
    if (last != g_vs) { layout_from_fvf(g_vs, &cur); last = g_vs; }
    return &cur;
}

static void dev_state_init(U w, U h) {
    for (int i = 0; i < 300; i++) { memset(g_xf[i], 0, 64); g_xf[i][0] = g_xf[i][5] = g_xf[i][10] = g_xf[i][15] = 0x3f800000u; }
    memset(g_rs, 0, sizeof g_rs); memset(g_tss, 0, sizeof g_tss);
    memset(g_mat, 0, sizeof g_mat); memset(g_light, 0, sizeof g_light); memset(g_lighten, 0, sizeof g_lighten);
    g_rs[7] = 1; g_rs[8] = 3; g_rs[9] = 2; g_rs[14] = 1;                 /* ZENABLE ZWRITE FILL=SOLID SHADE=GOURAUD */
    g_rs[19] = 2; g_rs[20] = 1; g_rs[22] = 3; g_rs[23] = 4; g_rs[25] = 8; /* SRC=ONE DST=ZERO CULL=CCW ZFUNC=LEQUAL AFUNC=ALWAYS */
    g_rs[36] = 0; g_rs[37] = u_of(1.0f); g_rs[38] = u_of(1.0f);          /* fog start/end/density */
    g_rs[53] = g_rs[54] = g_rs[55] = 1; g_rs[56] = 8;                    /* stencil KEEP, ALWAYS */
    g_rs[58] = g_rs[59] = g_rs[60] = 0xFFFFFFFFu;                        /* stencil mask, write mask, TFACTOR */
    g_rs[136] = 1; g_rs[137] = 1; g_rs[141] = 1; g_rs[142] = 1;          /* CLIPPING LIGHTING COLORVERTEX LOCALVIEWER */
    g_rs[145] = 1; g_rs[146] = 2;                                        /* DIFFUSE=COLOR1, SPECULAR=COLOR2 */
    g_rs[154] = u_of(1.0f); g_rs[155] = u_of(1.0f); g_rs[166] = u_of(64.0f);
    g_rs[168] = 15; g_rs[171] = 1;                                       /* COLORWRITE=RGBA, BLENDOP=ADD */
    for (int s = 0; s < 8; s++) {
        g_tss[s][1] = s == 0 ? 4 : 1; g_tss[s][2] = 2; g_tss[s][3] = 1;  /* COLOROP ARG1=TEXTURE ARG2=CURRENT */
        g_tss[s][4] = s == 0 ? 2 : 1; g_tss[s][5] = 2; g_tss[s][6] = 1;
        g_tss[s][11] = (U)s; g_tss[s][13] = g_tss[s][14] = g_tss[s][25] = 1;
        g_tss[s][16] = g_tss[s][17] = 1; g_tss[s][26] = g_tss[s][27] = 1;
    }
    memset(g_vp, 0, sizeof g_vp); g_vp[2] = w; g_vp[3] = h; g_vp[5] = 0x3f800000u;
}
static void ret_obj(U pp, void *o) { if (!pp) return; *(void **)(uintptr_t)pp = o; if (o) ((ComTrace *)o)->refcount++; }
/* slot yang dipegang device (texture/stream/index) menahan 1 referensi */
static void ref_swap(ComTrace **slot, ComTrace *n) {
    if (*slot == n) return;
    if (n) n->refcount++;
    if (*slot) (*slot)->refcount--;
    *slot = n;
}

/* ---- state block (CreateStateBlock / Begin+EndStateBlock): hanya render state, texture stage, texture, vertex shader ---- */
typedef struct { uint8_t used, rs_f[256], tss_f[8][40], tex_f[8], vs_f; U rs[256], tss[8][40], vs; ComTrace *tex[8]; } SBlock;
#define SB_MAX 64
static SBlock g_sb[SB_MAX];
static int g_sb_rec = -1;
static void sb_note_rs(U s) { if (g_sb_rec >= 0 && s < 256) { g_sb[g_sb_rec].rs_f[s] = 1; g_sb[g_sb_rec].rs[s] = g_rs[s]; } }
static void sb_note_tss(U st, U t) { if (g_sb_rec >= 0 && st < 8 && t < 40) { g_sb[g_sb_rec].tss_f[st][t] = 1; g_sb[g_sb_rec].tss[st][t] = g_tss[st][t]; } }
static void sb_note_tex(U st) { if (g_sb_rec >= 0 && st < 8) { g_sb[g_sb_rec].tex_f[st] = 1; g_sb[g_sb_rec].tex[st] = g_tex[st]; } }
static void sb_capture(SBlock *b) {
    for (int i = 0; i < 256; i++) if (b->rs_f[i]) b->rs[i] = g_rs[i];
    for (int s = 0; s < 8; s++) {
        for (int t = 0; t < 40; t++) if (b->tss_f[s][t]) b->tss[s][t] = g_tss[s][t];
        if (b->tex_f[s]) b->tex[s] = g_tex[s];
    }
    if (b->vs_f) b->vs = g_vs;
}
static void sb_apply(SBlock *b) {
    for (int i = 0; i < 256; i++) if (b->rs_f[i]) g_rs[i] = b->rs[i];
    for (int s = 0; s < 8; s++) {
        for (int t = 0; t < 40; t++) if (b->tss_f[s][t]) g_tss[s][t] = b->tss[s][t];
        if (b->tex_f[s]) ref_swap(&g_tex[s], b->tex[s]);
    }
    if (b->vs_f) g_vs = b->vs;
}
static U sb_create_all(void) {
    for (int i = 0; i < SB_MAX; i++) if (!g_sb[i].used) {
        SBlock *b = &g_sb[i]; memset(b, 0, sizeof *b); b->used = 1;
        memset(b->rs_f, 1, sizeof b->rs_f); memset(b->tss_f, 1, sizeof b->tss_f); memset(b->tex_f, 1, sizeof b->tex_f); b->vs_f = 1;
        sb_capture(b); return (U)(i + 1) | 0x200u;
    }
    return 0;
}
static SBlock *sb_get(U tok) { U i = (tok & ~0x200u); return (tok & 0x200u) && i >= 1 && i <= SB_MAX && g_sb[i - 1].used ? &g_sb[i - 1] : NULL; }

/* ---- backend GL (didefinisikan di bawah, setelah window SDL) ---- */
#ifdef CAN_EXEC
static void be_create_device(U w, U h, U depth);
static void be_reset(U w, U h);
static void be_present(void);
static void be_clear(U count, const I *rects, U flags, U color, U zbits, U stencil);
static void be_set_rt(ComTrace *surf);
static void be_free_tex(ComTrace *t);
static void be_draw(int prim, U primCount, U startVertex, int indexed, const void *idx, int idx32, U idxBase, const uint8_t *up, U upStride);
#else

static void be_create_device(U w, U h, U depth) { (void)w; (void)h; (void)depth; }
static void be_reset(U w, U h) { (void)w; (void)h; }
static void be_present(void) {}
static void be_clear(U count, const I *rects, U flags, U color, U zbits, U stencil) { (void)count; (void)rects; (void)flags; (void)color; (void)zbits; (void)stencil; }
static void be_set_rt(ComTrace *surf) { (void)surf; }
static void be_free_tex(ComTrace *t) { (void)t; }
static void be_draw(int prim, U primCount, U startVertex, int indexed, const void *idx, int idx32, U idxBase, const uint8_t *up, U upStride) {
    (void)prim; (void)primCount; (void)startVertex; (void)indexed; (void)idx; (void)idx32; (void)idxBase; (void)up; (void)upStride; }
#endif

/* return 1 kalau slot ditangani (hasil di *r) */
static int dev_state(int s, U *a, ComTrace *self, U *r) {
    U *p; *r = 0;
    switch (s) {
    case 16: case 32: case 31:
        if (s == 31) { if (a[1]) { g_rt = (ComTrace *)(uintptr_t)a[1]; be_set_rt(g_rt); } return 1; }
        if (!g_bb) { g_bb = tobj_new(K_SURF, self->w, self->h, 0); g_bb->fmt = 22; g_bb->usage = 1; g_bb->parent = self; }
        ret_obj(s == 16 ? a[3] : a[1], (s == 32 && g_rt) ? (void *)g_rt : (void *)g_bb); return 1;
    case 33:
        if (!g_zs) { g_zs = tobj_new(K_SURF, self->w, self->h, 0); g_zs->fmt = 80; g_zs->usage = 2; g_zs->parent = self; }
        ret_obj(a[1], g_zs); return 1;
    case 37: case 38: { int i = xf_idx(a[1]); p = (U *)(uintptr_t)a[2];
        if (i >= 0 && p) { if (s == 37) memcpy(g_xf[i], p, 64); else memcpy(p, g_xf[i], 64); } return 1; }
    case 39: { int i = xf_idx(a[1]); p = (U *)(uintptr_t)a[2];       /* MultiplyTransform: baru = M x lama */
        if (i >= 0 && p) {
            float m[16], c[16], o[16]; memcpy(m, p, 64); memcpy(c, g_xf[i], 64);
            for (int rr = 0; rr < 4; rr++) for (int cc = 0; cc < 4; cc++) {
                float v = 0; for (int k = 0; k < 4; k++) v += m[rr * 4 + k] * c[k * 4 + cc]; o[rr * 4 + cc] = v; }
            memcpy(g_xf[i], o, 64);
        } return 1; }
    case 40: if (a[1]) memcpy(g_vp, (void *)(uintptr_t)a[1], 24); return 1;
    case 41: if (a[1]) memcpy((void *)(uintptr_t)a[1], g_vp, 24); return 1;
    case 42: if (a[1]) memcpy(g_mat, (void *)(uintptr_t)a[1], 68); return 1;
    case 43: if (a[1]) memcpy((void *)(uintptr_t)a[1], g_mat, 68); return 1;
    case 44: if (a[1] < 16 && a[2]) memcpy(g_light[a[1]], (void *)(uintptr_t)a[2], 104); return 1;
    case 45: if (a[1] < 16 && a[2]) memcpy((void *)(uintptr_t)a[2], g_light[a[1]], 104); return 1;
    case 46: if (a[1] < 16) g_lighten[a[1]] = a[2]; return 1;
    case 47: if (a[1] < 16 && a[2]) *(U *)(uintptr_t)a[2] = g_lighten[a[1]]; return 1;
    case 50: if (a[1] < 256) { g_rs[a[1]] = a[2]; sb_note_rs(a[1]); } return 1;
    case 51: if (a[1] < 256 && a[2]) *(U *)(uintptr_t)a[2] = g_rs[a[1]]; return 1;
    case 52: for (int i = 0; i < SB_MAX; i++) if (!g_sb[i].used) { memset(&g_sb[i], 0, sizeof g_sb[i]); g_sb[i].used = 1; g_sb_rec = i; break; } return 1;
    case 53: if (g_sb_rec >= 0) { if (a[1]) *(U *)(uintptr_t)a[1] = (U)(g_sb_rec + 1) | 0x200u; g_sb_rec = -1; } else if (a[1]) *(U *)(uintptr_t)a[1] = 0; return 1;
    case 54: { SBlock *b = sb_get(a[1]); if (b) sb_apply(b); return 1; }
    case 55: { SBlock *b = sb_get(a[1]); if (b) sb_capture(b); return 1; }
    case 56: { SBlock *b = sb_get(a[1]); if (b) b->used = 0; return 1; }
    case 57: { U t = sb_create_all(); if (a[2]) *(U *)(uintptr_t)a[2] = t; return 1; }
    case 60: if (a[1] < 8) ret_obj(a[2], g_tex[a[1]]); else if (a[2]) *(void **)(uintptr_t)a[2] = NULL; return 1;
    case 61: if (a[1] < 8) { ref_swap(&g_tex[a[1]], (ComTrace *)(uintptr_t)a[2]); sb_note_tex(a[1]); } return 1;
    case 62: if (a[1] < 8 && a[2] < 40 && a[3]) *(U *)(uintptr_t)a[3] = g_tss[a[1]][a[2]]; return 1;
    case 63: if (a[1] < 8 && a[2] < 40) { g_tss[a[1]][a[2]] = a[3]; sb_note_tss(a[1], a[2]); } return 1;
    case 64: if (a[1]) *(U *)(uintptr_t)a[1] = 1; return 1;                  /* ValidateDevice: 1 pass */
    case 76: g_vs = a[1]; if (g_sb_rec >= 0) { g_sb[g_sb_rec].vs_f = 1; g_sb[g_sb_rec].vs = g_vs; } return 1;
    case 77: if (a[1]) *(U *)(uintptr_t)a[1] = g_vs; return 1;
    case 78: return 1;                                                       /* DeleteVertexShader */
    case 79: {                                                               /* SetVertexShaderConstant(reg, data, count) */
        U reg = a[1], n = a[3]; const U *d = (const U *)(uintptr_t)a[2];
        if (d) for (U i = 0; i < n && reg + i < 96; i++) memcpy(g_vsconst[reg + i], d + 4 * i, 16);
        return 1; }
    case 88: g_ps = a[1]; return 1;
    case 89: if (a[1]) *(U *)(uintptr_t)a[1] = g_ps; return 1;
    case 83: if (a[1] < 16) { ref_swap(&g_stream[a[1]], (ComTrace *)(uintptr_t)a[2]); g_stride[a[1]] = a[3]; } return 1;
    case 84: if (a[1] < 16) { ret_obj(a[2], g_stream[a[1]]); if (a[3]) *(U *)(uintptr_t)a[3] = g_stride[a[1]]; }
             else { if (a[2]) *(void **)(uintptr_t)a[2] = NULL; if (a[3]) *(U *)(uintptr_t)a[3] = 0; } return 1;
    case 85: ref_swap(&g_ib, (ComTrace *)(uintptr_t)a[1]); g_ibbase = a[2]; return 1;
    case 86: ret_obj(a[1], g_ib); if (a[2]) *(U *)(uintptr_t)a[2] = g_ibbase; return 1;
    }
    return 0;
}

/* ---- v2: log ringkas. Detail per panggilan hanya utk 3 frame pertama; sesudah
   itu hanya nilai BARU ([d3d8-new]) + hitungan berkala ([d3d8-stat]). ---- */
#define D3D_VERBOSE_FRAMES 3
#define D3D_SEEN_MAX 2048
static U g_frame, g_calls[K_COUNT][D3D_MAXMETHODS];
static struct { U slot, k1, v1, v2; } g_seen[D3D_SEEN_MAX];
static int g_nseen;
/* catat kombinasi (slot,k1,v1,v2) sekali saja; maksimal 24 variasi per (slot,k1) */
static void d3d_new(U slot, const char *name, U k1, U v1, U v2) {
    int same = 0;
    for (int i = 0; i < g_nseen; i++) {
        if (g_seen[i].slot != slot || g_seen[i].k1 != k1) continue;
        if (g_seen[i].v1 == v1 && g_seen[i].v2 == v2) return;
        same++;
    }
    if (same >= 24 || g_nseen >= D3D_SEEN_MAX) return;
    g_seen[g_nseen].slot = slot; g_seen[g_nseen].k1 = k1; g_seen[g_nseen].v1 = v1; g_seen[g_nseen].v2 = v2; g_nseen++;
    fprintf(stderr, "[sl][d3d8-new] frame=%u %s %08x %08x %08x\n", g_frame, name, k1, v1, v2);
}
/* argumen yang menentukan fitur apa saja yang harus ada di backend GLES2 */
static void d3d_survey(int s, const char *n, const U *a) {
    switch (s) {
    case 20: d3d_new(s, n, a[5], a[4], a[6]); break;              /* CreateTexture: fmt, usage, pool */
    case 23: d3d_new(s, n, a[3], a[2], a[4]); break;              /* CreateVertexBuffer: fvf, usage, pool */
    case 24: d3d_new(s, n, a[3], a[2], a[4]); break;              /* CreateIndexBuffer: fmt, usage, pool */
    case 28: case 29: case 31: d3d_new(s, n, 0, 0, 0); break;     /* CopyRects/UpdateTexture/SetRenderTarget */
    case 37: d3d_new(s, n, a[1], 0, 0); break;                    /* SetTransform: state */
    case 50: d3d_new(s, n, a[1], a[2], 0); break;                 /* SetRenderState */
    case 63: d3d_new(s, n, (a[1] << 16) | a[2], a[3], 0); break;  /* SetTextureStageState */
    case 70: case 71: d3d_new(s, n, a[1], 0, 0); break;           /* Draw(Indexed)Primitive: tipe */
    case 72: d3d_new(s, n, a[1], a[4], 0); break;                 /* DrawPrimitiveUP: tipe, stride */
    case 73: d3d_new(s, n, a[1], a[8], a[6]); break;              /* DrawIndexedPrimitiveUP */
    case 75: d3d_new(s, n, a[1] != 0, a[2] != 0, a[4]); break;    /* CreateVertexShader */
    case 76: case 88: d3d_new(s, n, a[1], 0, 0); break;           /* Set{Vertex,Pixel}Shader */
    case 83: d3d_new(s, n, a[1], a[3], 0); break;                 /* SetStreamSource: stream, stride */
    case 87: d3d_new(s, n, 0, 0, 0); break;                       /* CreatePixelShader */
    }
}
static void d3d_stat(void) {
    for (int k = 0; k < K_COUNT; k++) {
        const MSpec *sp = k == K_D3D ? spec_d3d : k == K_DEV ? spec_dev : k == K_TEX ? spec_tex : k == K_SURF ? spec_surf : spec_buf;
        for (int i = 3; i < D3D_MAXMETHODS; i++) if (g_calls[k][i])
            fprintf(stderr, "[sl][d3d8-stat] frame=%u %s::%s total=%u\n", g_frame, kind_name[k], sp[i].n, g_calls[k][i]);
    }
}
#ifdef CAN_EXEC
static void input_pump(void);
static U ms_now(void);
#endif
static void fill_caps(U *p) {                 /* D3DCAPS8 = 212 byte (53 dword) */
    memset(p, 0, 212);
    p[0] = 1; p[2] = 0x20000; p[3] = 0x80000; p[5] = 0x80000001u;
    p[7] = 0x9AFF0; p[8] = 0x8F2; p[9] = 0x4190; p[10] = 0xFF; p[11] = p[12] = 0x1FFF; p[13] = 0xFF;
    p[14] = 0x84208; p[15] = 0x4485; p[16] = 0x03030300u; p[19] = 0x1F; p[21] = 0xF;
    p[22] = p[23] = 2048; p[24] = 256; p[25] = 8192; p[26] = 2048; p[27] = 1;
    p[28] = u_of(1e10f); p[29] = p[30] = u_of(-8192.0f); p[31] = p[32] = u_of(8192.0f);
    p[34] = 0xFF; p[35] = 8; p[36] = 0x9FFFFF; p[37] = p[38] = 4; p[39] = 0x3B; p[40] = 8;
    p[44] = u_of(64.0f); p[45] = p[46] = 0xFFFFF; p[47] = 16; p[48] = 256;
}

static void d3d_present(void) {
    g_frame++;
    if (g_frame == 1 || g_frame == 10 || g_frame == 100 || g_frame % 600 == 0) d3d_stat();
#ifdef CAN_EXEC
    input_pump();                                    /* supaya SELECT+START tetap jalan */
    static U last, beat; U now = ms_now();
    if (now - beat >= 2000) { fprintf(stderr, "[sl][d3d8-beat] frame=%u t=%u ms\n", g_frame, now); beat = now; }
    if (now - last < 16) usleep((16 - (now - last)) * 1000);   /* batas atas ~60 fps (di atas vsync swap) */
    last = ms_now();
#endif
}

/* pointer ke dalam permukaan terkunci, memperhitungkan RECT {left,top,..} */
static void lock_fill(ComTrace *o, U w, U h, U *lr, const I *rect) {
    U f = o->fmt ? o->fmt : 22, pitch = fmt_pitch(f, w), off = 0;
    uint8_t *m = obj_mem(o, w * h * 4 + 64);
    if (rect && rect[0] >= 0 && rect[1] >= 0 && (U)rect[0] < w && (U)rect[1] < h) {
        if (f == 0x31545844u || (f >= 0x32545844u && f <= 0x35545844u))
            off = (U)rect[1] / 4 * pitch + (U)rect[0] / 4 * (f == 0x31545844u ? 8 : 16);
        else off = (U)rect[1] * pitch + (U)rect[0] * fmt_bytes_pp(f);
    }
    lr[0] = pitch; lr[1] = (U)(uintptr_t)(m + off);
}
static int fmt_is_dxt(U f) { return f == 0x31545844u || (f >= 0x32545844u && f <= 0x35545844u); }

/* surface level ke-n dari sebuah tekstur (dibuat sekali) */
static ComTrace *tex_level(ComTrace *t, U n) {
    if (n >= 12) n = 0;
    ComTrace *o = t->level[n];
    if (!o) {
        U lw = t->w >> n, lh = t->h >> n; if (!lw) lw = 1; if (!lh) lh = 1;
        o = tobj_new(K_SURF, lw, lh, 0); o->parent = t; o->fmt = t->fmt; o->usage = t->usage; o->pool = t->pool; o->lvl = n;
        t->level[n] = o;
    }
    return o;
}
static void tex_touch(ComTrace *s) {          /* surface dikunci/ditulis -> tekstur induk perlu upload ulang */
    ComTrace *t = (ComTrace *)s->parent;
    if (t && t->kind == K_TEX) { t->dirty = 1; t->lvl_locked |= 1u << (s->lvl < 12 ? s->lvl : 0); }
}
/* salin isi surface (CopyRects); rect = RECT sumber atau NULL (seluruhnya) */
static void surf_copy(ComTrace *src, ComTrace *dst, const I *r, I dx, I dy) {
    U f = src->fmt ? src->fmt : 22;
    if (!dst->fmt) dst->fmt = f;
    if ((dst->fmt ? dst->fmt : 22) != f) { static int n; if (n++ < 5) fprintf(stderr, "[sl][d3d8-trace]   CopyRects format beda (%u -> %u): dilewati\n", f, dst->fmt); return; }
    uint8_t *sm = obj_mem(src, src->w * src->h * 4 + 64), *dm = obj_mem(dst, dst->w * dst->h * 4 + 64);
    if (fmt_is_dxt(f)) { memcpy(dm, sm, fmt_size(f, src->w, src->h)); tex_touch(dst); return; }
    I l = 0, t = 0, rr = (I)src->w, b = (I)src->h;
    if (r) { l = r[0]; t = r[1]; rr = r[2]; b = r[3]; } else { dx = 0; dy = 0; }
    if (l < 0 || t < 0 || rr > (I)src->w || b > (I)src->h || l >= rr || t >= b || dx < 0 || dy < 0) return;
    U bpp = fmt_bytes_pp(f), sp = fmt_pitch(f, src->w), dp = fmt_pitch(f, dst->w);
    U rw = (U)(rr - l); if ((U)dx + rw > dst->w) rw = dst->w - (U)dx;
    for (I y = t; y < b && (U)(dy + y - t) < dst->h; y++)
        memcpy(dm + (U)(dy + y - t) * dp + (U)dx * bpp, sm + (U)y * sp + (U)l * bpp, rw * bpp);
    tex_touch(dst);
}
static void obj_free_res(ComTrace *o) {
    if (o->dead || o->kind == K_D3D || o->kind == K_DEV) return;
    if (o->kind == K_TEX) {
        be_free_tex(o);
        for (int i = 0; i < 12; i++) if (o->level[i]) { free(o->level[i]->mem); o->level[i]->mem = NULL; o->level[i]->dead = 1; }
    }
    free(o->mem); o->mem = NULL; o->dead = 1;
}
static U obj_release(ComTrace *o) {
    o->refcount--;
    if (o->kind == K_SURF && o->parent && ((ComTrace *)o->parent)->kind == K_TEX) obj_release((ComTrace *)o->parent);
    else if (o->refcount <= 0 && (o->kind == K_TEX || o->kind == K_BUF || (o->kind == K_SURF && o != g_bb && o != g_zs && o->parent == g_dev_obj))) obj_free_res(o);
    return (U)(o->refcount > 0 ? o->refcount : 0);
}

/* dipanggil dari thunk (cdecl): a[0]=this, a[1..]=argumen asli game */
static U CDECL_ tdispatch(TCtx *cx, U *a) {
    ComTrace *self = (ComTrace *)(uintptr_t)a[0];
    int k = cx->kind, s = cx->slot;
    static int n_cdf;
    if (k == K_D3D && s == 10 && ++n_cdf > 40) { /* spam enumerasi format: jangan dilog lagi */ }
    else if (s > 2 && g_frame < D3D_VERBOSE_FRAMES && g_d3d_log_count++ < 4000) {
        fprintf(stderr, "[sl][d3d8-trace] %s::%s [slot %d] this=%p args=%08x %08x %08x %08x %08x %08x\n",
                kind_name[k], cx->name, s, (void *)self, a[1], a[2], a[3], a[4], a[5], a[6]);
    }
    g_calls[k][s]++;
    if (k == K_DEV) d3d_survey(s, cx->name, a);
    if (k == K_DEV && s == 15) { be_present(); d3d_present(); return 0; }
    if (s == 0) { if (a[2]) *(void **)(uintptr_t)a[2] = self; self->refcount++; return 0; }
    if (s == 1) return (U)++self->refcount;
    if (s == 2) return obj_release(self);
    if (s == 3 && k != K_D3D && k != K_DEV) { if (a[1]) { *(void **)(uintptr_t)a[1] = g_dev_obj; g_dev_obj->refcount++; } return 0; }  /* GetDevice */
    U *p;
    switch (k) {
    case K_D3D:
        switch (s) {
        case 4: case 6: return 1;                          /* GetAdapterCount / ModeCount */
        case 7: if (a[2] != 0) return 0x8876086Cu;         /* EnumAdapterModes: cuma 1 mode */
                /* fallthrough */
        case 8: p = (U *)(uintptr_t)a[s == 7 ? 3 : 2];     /* GetAdapterDisplayMode */
                if (p) { p[0] = 640; p[1] = 480; p[2] = 60; p[3] = 22; /* X8R8G8B8 */ }
                return 0;
        case 13: p = (U *)(uintptr_t)a[3]; if (p) fill_caps(p); return 0;   /* GetDeviceCaps */
        case 14: return 1;                                 /* GetAdapterMonitor */
        case 15: {                                         /* CreateDevice */
            U *pp = (U *)(uintptr_t)a[5];
            if (pp) fprintf(stderr, "[sl][d3d8-trace]   PresentParams: %ux%u fmt=%u nBB=%u msaa=%u swap=%u hwnd=%08x windowed=%u zbuf=%u zfmt=%u flags=%08x\n",
                            pp[0], pp[1], pp[2], pp[3], pp[4], pp[5], pp[6], pp[7], pp[8], pp[9], pp[10]);
            if (pp) { g_dev_obj->w = pp[0]; g_dev_obj->h = pp[1]; }
            dev_state_init(g_dev_obj->w, g_dev_obj->h);
            g_rs[7] = (pp && pp[8]) ? 1 : 0;               /* ZENABLE default = ada auto depth/stencil */
            be_create_device(g_dev_obj->w, g_dev_obj->h, pp ? pp[8] : 1);
            fprintf(stderr, "[sl][d3d8-trace]   CreateDevice -> D3D_OK, device=%p\n", (void *)g_dev_obj);
            if (a[6]) *(void **)(uintptr_t)a[6] = g_dev_obj;
            return 0; }
        }
        return 0;
    case K_DEV: {
        { U rv; if (dev_state(s, a, self, &rv)) return rv; }
        U bw = self->w ? self->w : 640, bh = self->h ? self->h : 480;
        switch (s) {
        case 4: return 64u << 20;                          /* GetAvailableTextureMem */
        case 6: if (a[1]) *(void **)(uintptr_t)a[1] = g_d3d_obj; return 0;
        case 7: p = (U *)(uintptr_t)a[1]; if (p) fill_caps(p); return 0;
        case 8: p = (U *)(uintptr_t)a[1]; if (p) { p[0] = bw; p[1] = bh; p[2] = 60; p[3] = 22; } return 0;
        case 14: {                                         /* Reset */
            U *pp = (U *)(uintptr_t)a[1];
            if (pp && pp[0] && pp[1]) { self->w = pp[0]; self->h = pp[1]; }
            dev_state_init(self->w, self->h); g_rs[7] = (pp && pp[8]) ? 1 : 0;
            be_reset(self->w, self->h); return 0; }
        case 20: {                                         /* CreateTexture(w,h,levels,usage,fmt,pool,out) */
            ComTrace *o = out_obj(a[7], K_TEX, a[1], a[2], 0);
            if (o) {
                o->usage = a[4]; o->fmt = a[5]; o->pool = a[6];
                U n = a[3]; if (!n) { U m = a[1] > a[2] ? a[1] : a[2]; n = 1; while (m >>= 1) n++; }
                if (n > 12) n = 12;
                o->nlev = (a[4] & 1) ? 1 : n;
            }
            return 0; }
        case 21: { ComTrace *o = out_obj(a[8], K_TEX, a[1], a[2], 0); if (o) { o->nlev = 1; o->fmt = a[5]; } return 0; }   /* CreateVolumeTexture */
        case 22: { ComTrace *o = out_obj(a[6], K_TEX, a[1], a[1], 0); if (o) { o->nlev = 1; o->fmt = a[3]; } return 0; }   /* CreateCubeTexture */
        case 23: { ComTrace *o = out_obj(a[5], K_BUF, 0, 0, a[1]); if (o) { o->h = 1; o->usage = a[2]; o->fmt = a[3]; o->pool = a[4]; } return 0; } /* CreateVertexBuffer */
        case 24: { ComTrace *o = out_obj(a[5], K_BUF, 0, 0, a[1]); if (o) { o->h = 2; o->usage = a[2]; o->fmt = a[3]; o->pool = a[4]; } return 0; } /* CreateIndexBuffer */
        case 25: { ComTrace *o = out_obj(a[6], K_SURF, a[1], a[2], 0); if (o) { o->fmt = a[3]; o->usage = 1; o->parent = self; } return 0; } /* CreateRenderTarget */
        case 26: { ComTrace *o = out_obj(a[5], K_SURF, a[1], a[2], 0); if (o) { o->fmt = a[3]; o->usage = 2; o->parent = self; } return 0; } /* CreateDepthStencilSurface */
        case 27: { ComTrace *o = out_obj(a[4], K_SURF, a[1], a[2], 0); if (o) { o->fmt = a[3]; o->pool = 3; o->parent = self; } return 0; } /* CreateImageSurface */
        case 28: {                                         /* CopyRects(src, srcRects, n, dst, dstPoints) */
            ComTrace *src = (ComTrace *)(uintptr_t)a[1], *dst = (ComTrace *)(uintptr_t)a[4];
            const I *rc = (const I *)(uintptr_t)a[2], *pt = (const I *)(uintptr_t)a[5];
            if (!src || !dst) return 0;
            if (!a[3] || !rc) surf_copy(src, dst, NULL, 0, 0);
            else for (U i = 0; i < a[3]; i++) surf_copy(src, dst, rc + 4 * i, pt ? pt[2 * i] : rc[4 * i], pt ? pt[2 * i + 1] : rc[4 * i + 1]);
            return 0; }
        case 29: {                                         /* UpdateTexture(src, dst) */
            ComTrace *src = (ComTrace *)(uintptr_t)a[1], *dst = (ComTrace *)(uintptr_t)a[2];
            if (!src || !dst) return 0;
            for (U n = 0; n < src->nlev && n < dst->nlev && n < 12; n++) {
                if (!src->level[n] || !src->level[n]->mem) continue;
                ComTrace *dl = tex_level(dst, n), *sl = src->level[n];
                if (!dl->fmt) dl->fmt = sl->fmt;
                U f = sl->fmt ? sl->fmt : 22, sz = fmt_size(f, sl->w, sl->h);
                memcpy(obj_mem(dl, dl->w * dl->h * 4 + 64), sl->mem, sz);
                dst->lvl_locked |= 1u << n;
            }
            dst->dirty = 1; return 0; }
        case 34: case 35: return 0;                        /* BeginScene / EndScene */
        case 36: be_clear(a[1], (const I *)(uintptr_t)a[2], a[3], a[4], a[5], a[6]); return 0;   /* Clear */
        case 70: be_draw((int)a[1], a[3], a[2], 0, NULL, 0, 0, NULL, 0); return 0;                /* DrawPrimitive */
        case 71: {                                         /* DrawIndexedPrimitive(type,minIdx,numVerts,startIndex,primCount) */
            ComTrace *ib = g_ib; if (!ib || !ib->mem || ib->dead) return 0;
            int i32 = ib->fmt == 102; U off = a[4] * (i32 ? 4 : 2); if (off >= ib->len + 64) return 0;
            be_draw((int)a[1], a[5], 0, 1, (const uint8_t *)ib->mem + off, i32, g_ibbase, NULL, 0); return 0; }
        case 72: be_draw((int)a[1], a[2], 0, 0, NULL, 0, 0, (const uint8_t *)(uintptr_t)a[3], a[4]); return 0;   /* DrawPrimitiveUP */
        case 73: be_draw((int)a[1], a[4], 0, 1, (const void *)(uintptr_t)a[5], a[6] == 102, 0, (const uint8_t *)(uintptr_t)a[7], a[8]); return 0; /* DrawIndexedPrimitiveUP */
        case 75: {                                         /* CreateVertexShader(decl, func, &handle, usage) */
            if (g_vstn >= VS_MAX) { if (a[3]) *(U *)(uintptr_t)a[3] = 0; return 0x8007000E; }
            layout_from_decl((const U *)(uintptr_t)a[1], &g_vstab[g_vstn], a[2] != 0);
            g_vstn++;
            if (a[3]) *(U *)(uintptr_t)a[3] = 0x80000000u | (U)g_vstn;
            if (a[2]) fprintf(stderr, "[sl][d3d8] !! vertex shader PROGRAMABLE dibuat (handle %u) - belum didukung penuh, dipakai heuristik c0-c3 = matriks WVP\n", g_vstn);
            return 0; }
        case 87: {                                         /* CreatePixelShader */
            static int n; if (n++ < 3) fprintf(stderr, "[sl][d3d8] !! pixel shader dibuat - belum didukung (diabaikan)\n");
            if (a[2]) *(U *)(uintptr_t)a[2] = 1; return 0; }
        }
        return 0; }
    case K_TEX: {
        U lv = a[1] < 12 ? a[1] : 0, lw = self->w >> lv, lh = self->h >> lv; if (!lw) lw = 1; if (!lh) lh = 1;
        if (s == 10) return 3;                                                                             /* GetType = D3DRTYPE_TEXTURE */
        if (s == 13) return self->nlev ? self->nlev : 1;                                                   /* GetLevelCount */
        if (s == 14 && a[2]) { fill_desc((U *)(uintptr_t)a[2], self, lw, lh); return 0; }                  /* GetLevelDesc */
        if (s == 15) {                                                                                     /* GetSurfaceLevel */
            if (!a[2]) return 0;
            int fresh = !self->level[lv]; ComTrace *o = tex_level(self, lv);
            if (!fresh) o->refcount++;
            *(void **)(uintptr_t)a[2] = o; self->refcount++; return 0; }
        if (s == 16 && a[2]) {                                                                             /* LockRect(level, &lr, rect, flags) */
            ComTrace *o = tex_level(self, lv);
            lock_fill(o, lw, lh, (U *)(uintptr_t)a[2], (const I *)(uintptr_t)a[3]);
            if (!(a[4] & 0x10)) { self->dirty = 1; self->lvl_locked |= 1u << lv; }
            return 0; }
        if (s == 18) { self->dirty = 1; return 0; }                                                        /* AddDirtyRect */
        return 0; }
    case K_SURF:
        if (s == 7 && a[2]) {                                                                              /* GetContainer */
            ComTrace *c = self->parent ? (ComTrace *)self->parent : g_dev_obj;
            c->refcount++; *(void **)(uintptr_t)a[2] = c; return 0; }
        if (s == 8 && a[1]) { fill_desc((U *)(uintptr_t)a[1], self, self->w, self->h); return 0; }       /* GetDesc */
        if (s == 9 && a[1]) {                                                                              /* LockRect(&lr, rect, flags) */
            lock_fill(self, self->w, self->h, (U *)(uintptr_t)a[1], (const I *)(uintptr_t)a[2]);
            if (!(a[3] & 0x10)) tex_touch(self);
            return 0; }
        return 0;
    case K_BUF:
        if (s == 10) return self->h == 2 ? 7 : 6;                                                          /* GetType */
        if (s == 11 && a[3]) {                                       /* Lock(offset, size, ppData, flags) */
            uint8_t *m = obj_mem(self, self->len + 64);
            *(void **)(uintptr_t)a[3] = m + (a[1] < self->len ? a[1] : 0); return 0; }
        if (s == 13 && a[1]) {                                       /* GetDesc */
            U *d = (U *)(uintptr_t)a[1]; memset(d, 0, 24);
            if (self->h == 2) { d[0] = self->fmt; d[1] = 7; d[2] = self->usage; d[3] = self->pool; d[4] = self->len; }
            else { d[0] = 100; d[1] = 6; d[2] = self->usage; d[3] = self->pool; d[4] = self->len; d[5] = self->fmt; }
            return 0; }
        return 0;
    }
    return 0;
}

/* ---------------- thunk stdcall per slot (kode x86 dibuat saat runtime) ----------------
   lea eax,[esp+4] ; push eax ; push ctx ; mov eax,tdispatch ; call eax ;
   add esp,8 ; ret (argc+1)*4                                               */
static uint8_t *g_thunk_mem; static size_t g_thunk_used;
static void *make_thunk(TCtx *cx, int argc) {
    if (!g_thunk_mem) {
        g_thunk_mem = mmap(NULL, 1 << 16, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (g_thunk_mem == MAP_FAILED) { perror("mmap thunk"); exit(1); }
    }
    uint8_t *p = g_thunk_mem + g_thunk_used, *q = p; g_thunk_used += 32;
    U ctx = (U)(uintptr_t)cx, fn = (U)(uintptr_t)tdispatch; uint16_t n = (uint16_t)((argc + 1) * 4);
    *q++ = 0x8D; *q++ = 0x44; *q++ = 0x24; *q++ = 0x04;
    *q++ = 0x50;
    *q++ = 0x68; memcpy(q, &ctx, 4); q += 4;
    *q++ = 0xB8; memcpy(q, &fn, 4); q += 4;
    *q++ = 0xFF; *q++ = 0xD0;
    *q++ = 0x83; *q++ = 0xC4; *q++ = 0x08;
    *q++ = 0xC2; memcpy(q, &n, 2); q += 2;
    return p;
}
static void **vt_get(int kind) {
    static void **tab[K_COUNT];
    if (tab[kind]) return tab[kind];
    const MSpec *sp = NULL; int n = 0;
    switch (kind) {
    case K_D3D:  sp = spec_d3d;  n = sizeof(spec_d3d)  / sizeof(MSpec); break;
    case K_DEV:  sp = spec_dev;  n = sizeof(spec_dev)  / sizeof(MSpec); break;
    case K_TEX:  sp = spec_tex;  n = sizeof(spec_tex)  / sizeof(MSpec); break;
    case K_SURF: sp = spec_surf; n = sizeof(spec_surf) / sizeof(MSpec); break;
    default:     sp = spec_buf;  n = sizeof(spec_buf)  / sizeof(MSpec); break;
    }
    void **vt = calloc(D3D_MAXMETHODS, sizeof(void *));
    for (int i = 0; i < D3D_MAXMETHODS; i++) {
        TCtx *cx = malloc(sizeof *cx); cx->kind = kind; cx->slot = i;
        if (i < n) cx->name = sp[i].n; else { char *nm = malloc(16); snprintf(nm, 16, "slot%d", i); cx->name = nm; }
        vt[i] = make_thunk(cx, i < n ? sp[i].argc : 0);
    }
    return tab[kind] = vt;
}

/* ---------------- DEBUG: SL_CALLTRACE=1 -> log nama tiap shim Win32 yang dipanggil game ----------------
   thunk: pushfd; pushad; push name; call ct_log; add esp,4; popad; popfd; push real; ret
   (tidak mengubah register/argumen, jadi aman utk semua shim)                                       */
static void CDECL_ ct_log(const char *name) {
    static int n; if (n++ < 4000) fprintf(stderr, "[sl][call] %s\n", name);
}
static void *make_call_trace(const char *name, void *real) {
    if (!g_thunk_mem) {
        g_thunk_mem = mmap(NULL, 1 << 16, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (g_thunk_mem == MAP_FAILED) { perror("mmap thunk"); exit(1); }
    }
    uint8_t *p = g_thunk_mem + g_thunk_used, *q = p; g_thunk_used += 32;
    U nm = (U)(uintptr_t)name, fn = (U)(uintptr_t)ct_log, rl = (U)(uintptr_t)real;
    *q++ = 0x9C; *q++ = 0x60;
    *q++ = 0x68; memcpy(q, &nm, 4); q += 4;
    *q++ = 0xB8; memcpy(q, &fn, 4); q += 4;
    *q++ = 0xFF; *q++ = 0xD0;
    *q++ = 0x83; *q++ = 0xC4; *q++ = 0x04;
    *q++ = 0x61; *q++ = 0x9D;
    *q++ = 0x68; memcpy(q, &rl, 4); q += 4;
    *q++ = 0xC3;
    return p;
}

static void *WINAPI d3d8_Create(U ver) {
    TR("Direct3DCreate8(%u) -> objek trace (bukan render sungguhan)\n", ver);
    if (!g_d3d_obj) {
        /* bangun SEMUA vtable + thunk di awal (sebelum thunk mana pun dieksekusi) dan
           alokasikan objek device sekarang: hindari menulis kode ke halaman RWX yang
           sedang dieksekusi (box86 dynarec) & hindari malloc dari dalam thunk. */
        for (int k = 0; k < K_COUNT; k++) vt_get(k);
        g_d3d_obj = tobj_new(K_D3D, 0, 0, 0);
        g_dev_obj = tobj_new(K_DEV, 640, 480, 0);
        dev_state_init(640, 480);
        fprintf(stderr, "[sl][d3d8-trace] siap: thunk=%zu byte, d3d=%p dev=%p\n", (size_t)g_thunk_used, (void *)g_d3d_obj, (void *)g_dev_obj);
    }
    return g_d3d_obj;
}
static void *WINAPI w_Direct3DCreate8(U ver) { return d3d8_Create(ver); }

/* ------------------------------------------------------------------ */
/* DINPUT8.dll: stub COM minimal, hanya device keyboard.                  */
/* Game kemungkinan pakai ini sbg alternatif input selain Win32 message.  */
/* GetDeviceState(256) diisi dari g_key[] yang SAMA dipakai jalur USER32  */
/* (gamepad->virtual key), supaya tombol gamepad tetap "terbaca" lewat    */
/* jalur DirectInput juga kalau game lebih mengutamakan DInput.           */
/* ------------------------------------------------------------------ */
extern uint8_t g_key[256]; /* didefinisikan di bagian USER32/gamepad di bawah */
static const char *didevice8_names[D3D_MAXMETHODS] = {
    "QueryInterface","AddRef","Release","GetCapabilities","EnumObjects","GetProperty","SetProperty",
    "Acquire","Unacquire","GetDeviceState","GetDeviceData","SetDataFormat","SetEventNotification",
    "SetCooperativeLevel","GetObjectInfo","GetDeviceInfo","RunControlPanel","Initialize",
};
static I WINAPI didev_Acquire(ComTrace *self) { (void)self; TR("IDirectInputDevice8::Acquire -> DI_OK\n"); return 0; }
static I WINAPI didev_Unacquire(ComTrace *self) { (void)self; return 0; }
static I WINAPI didev_SetDataFormat(ComTrace *self, void *fmt) { (void)self;(void)fmt; return 0; }
static I WINAPI didev_SetCooperativeLevel(ComTrace *self, U hwnd, U fl) { (void)self;(void)hwnd;(void)fl; return 0; }
static I WINAPI didev_SetEventNotification(ComTrace *self, void *ev) { (void)self;(void)ev; return 0; }
static I WINAPI didev_GetDeviceState(ComTrace *self, U size, void *buf) {
    (void)self; if (!buf) return 0x80070057; /* E_INVALIDARG */
    memset(buf, 0, size);
    if (size == 256) memcpy(buf, g_key, 256); /* layout DIKEYBOARD: 256 byte, bit7=down, index = DIK_* (beda numbering dr VK_* tapi cukup utk tombol dasar ASCII/alnum yg overlap) */
    return 0;
}
static I WINAPI didev_GetObjectInfo(ComTrace *self, void *out, U obj, U how) { (void)self;(void)out;(void)obj;(void)how; return 0x80070057; }
static ComTrace *g_di_keyboard;
static ComTrace *didevice_new(void) {
    ComTrace *c = com_trace_new(didevice8_names);
    c->vtbl[7] = (void *)(uintptr_t)didev_Acquire;
    c->vtbl[8] = (void *)(uintptr_t)didev_Unacquire;
    c->vtbl[9] = (void *)(uintptr_t)didev_GetDeviceState;
    c->vtbl[11] = (void *)(uintptr_t)didev_SetDataFormat;
    c->vtbl[12] = (void *)(uintptr_t)didev_SetEventNotification;
    c->vtbl[13] = (void *)(uintptr_t)didev_SetCooperativeLevel;
    c->vtbl[14] = (void *)(uintptr_t)didev_GetObjectInfo;
    return c;
}
static const char *di8_names[D3D_MAXMETHODS] = {
    "QueryInterface","AddRef","Release","CreateDevice","EnumDevices","GetDeviceStatus",
    "RunControlPanel","Initialize","FindDevice","EnumDevicesBySemantics","ConfigureDevices",
};
static I WINAPI di8_CreateDevice(ComTrace *self, void *rguid, void **out, void *unk) {
    (void)self;(void)rguid;(void)unk;
    if (!g_di_keyboard) g_di_keyboard = didevice_new();
    g_di_keyboard->refcount++;
    if (out) *out = g_di_keyboard;
    TR("IDirectInput8::CreateDevice -> device keyboard stub\n");
    return 0;
}
static ComTrace *g_di8;
static I WINAPI w_DirectInput8Create(void *hinst, U version, void *riidltf, void **out, void *unk) {
    (void)hinst;(void)version;(void)riidltf;(void)unk;
    TR("DirectInput8Create -> objek stub (hanya keyboard)\n");
    if (!g_di8) { g_di8 = com_trace_new(di8_names); g_di8->vtbl[3] = (void *)(uintptr_t)di8_CreateDevice; }
    g_di8->refcount++;
    if (out) *out = g_di8;
    return 0; /* DI_OK */
}

/* ------------------------------------------------------------------ */
/* INPUT: gamepad -> mouse + keyboard lewat pesan Win32 (sama seperti    */
/* loader Luxor), DITAMBAH array g_key[] non-static supaya bisa dibaca   */
/* oleh stub DirectInput8 GetDeviceState di atas.                        */
/*   stik kiri / D-pad : gerakkan kursor                                 */
/*   A: klik kiri   B: klik kanan                                        */
/*   X: ketik "PLAYER"   Y: backspace                                    */
/*   START: Enter   SELECT: Esc   SELECT+START: keluar                   */
/* ------------------------------------------------------------------ */
typedef struct { U hwnd, msg, wp, lp, time; I x, y; } Msg; /* MSG Win32, 28 byte */
typedef U (WINAPI *WndProc)(U, U, U, U);
static WndProc g_wndproc;
static Msg g_q[128];
static unsigned g_qh, g_qt;
static float g_cx = -1, g_cy = -1;
uint8_t g_key[256];
static uint8_t g_key_hit[256];
#ifdef CAN_EXEC
static SDL_GameController *g_pad;
static int g_win_w = 640, g_win_h = 480;
static int g_scr_w = 640, g_scr_h = 480;
static U g_fake_hwnd = 0x00020000u;
static U g_fake_hdc  = 0x00030000u;
static SDL_Window  *g_win;
static SDL_GLContext g_glctx;

static U ms_now(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return (U)(ts.tv_sec * 1000ull + ts.tv_nsec / 1000000); }
static void post(U msg, U wp, U lp) {
    if (g_qt - g_qh >= 128) return;
    Msg m = { g_fake_hwnd, msg, wp, lp, ms_now(), (I)g_cx, (I)g_cy };
    g_q[g_qt++ % 128] = m;
}
static U mouse_lp(void) { return ((U)(I)g_cx & 0xFFFFu) | ((U)(I)g_cy << 16); }
static U mouse_wp(void) { return (g_key[1] ? 1u : 0u) | (g_key[2] ? 2u : 0u); }
static void set_key(int vk, int down) { if (down && !g_key[vk]) g_key_hit[vk] = 1; g_key[vk] = (uint8_t)down; }
static void key_event(int vk, int ch, int down) {
    set_key(vk, down);
    post(down ? 0x100 : 0x101, (U)vk, down ? 1u : 0xC0000001u);
    if (down && ch) post(0x102, (U)ch, 1u);
}

/* Game ini TIDAK punya import OPENGL32; backend render = Direct3D8 -> OpenGL 1.x fixed-function
   (lewat libGL/gl4es, jalur yang sama dgn loader Luxor). Window dibuat dgn flag OPENGL + context
   dibuat persis spt ensure_sdl_window loader Luxor (SDL_VIDEO_GL_DRIVER=gl4es / mode glX / ES). */
extern void *glXCreateContext(void *dpy, void *vis, void *share, int direct);
extern int   glXMakeCurrent(void *dpy, unsigned long drawable, void *ctx);
extern void  glXSwapBuffers(void *dpy, unsigned long drawable);
extern void *glXGetProcAddressARB(const unsigned char *name) __attribute__((weak));
static int g_glx;   /* context dibuat gl4es sendiri lewat glX (SL_GLX=1) */

static void ensure_sdl_window(void) {
    if (g_win) return;
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMECONTROLLER | SDL_INIT_AUDIO) != 0) {
        fprintf(stderr, "[sl] SDL_Init gagal: %s\n", SDL_GetError()); _exit(96);
    }
    SDL_DisplayMode dm;
    if (SDL_GetDesktopDisplayMode(0, &dm) == 0 && dm.w > 0 && dm.h > 0) { g_scr_w = dm.w; g_scr_h = dm.h; }
    fprintf(stderr, "[sl] video driver=%s layar=%dx%d\n", SDL_GetCurrentVideoDriver(), g_scr_w, g_scr_h);
    /* es=0: GL desktop (lewat gl4es). es=1: context GLES2 langsung = fallback terakhir (gl4es tidak tahu context itu). */
    static const struct { int es, r, g, b, a, depth, stencil; } cfg[] = {
        {0, 8,8,8,8, 24, 8}, {0, 8,8,8,0, 24, 8}, {0, 8,8,8,0, 16, 0}, {0, 5,6,5,0, 16, 0}, {1, 8,8,8,8, 24, 8}, {1, 8,8,8,8, 24, 0} };
    const int ncfg = (int)(sizeof cfg / sizeof cfg[0]);
    if (getenv("SL_GLX")) {
        fprintf(stderr, "[sl] mode glX: SDL_CreateWindow (tanpa flag OPENGL)...\n"); fflush(NULL);
        g_win = SDL_CreateWindow("Secrets Of Six Seas", 0, 0, g_scr_w, g_scr_h, SDL_WINDOW_FULLSCREEN);
        void *gc = glXCreateContext(NULL, NULL, NULL, 1);
        int mk = gc ? glXMakeCurrent(NULL, 0, gc) : 0;
        fprintf(stderr, "[sl] mode glX: window=%p ctx=%p MakeCurrent=%d\n", (void *)g_win, gc, mk); fflush(NULL);
        if (gc) { g_glx = 1; g_glctx = (SDL_GLContext)gc; }
    }
    for (int i = 0; i < ncfg && !g_glctx && !g_glx; i++) {
        int ci = getenv("SL_ES_FIRST") ? (i < 2 ? ncfg - 2 + i : i - 2) : i;   /* ES_FIRST: 2 config ES dulu */
        SDL_GL_ResetAttributes();
        if (cfg[ci].es) {
            SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
            SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 2);
            SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
        }
        SDL_GL_SetAttribute(SDL_GL_RED_SIZE, cfg[ci].r); SDL_GL_SetAttribute(SDL_GL_GREEN_SIZE, cfg[ci].g);
        SDL_GL_SetAttribute(SDL_GL_BLUE_SIZE, cfg[ci].b); SDL_GL_SetAttribute(SDL_GL_ALPHA_SIZE, cfg[ci].a);
        SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, cfg[ci].depth); SDL_GL_SetAttribute(SDL_GL_STENCIL_SIZE, cfg[ci].stencil);
        SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
        fprintf(stderr, "[sl] cfg %d: SDL_CreateWindow...\n", ci); fflush(NULL);
        g_win = SDL_CreateWindow("Secrets Of Six Seas", 0, 0, g_scr_w, g_scr_h, SDL_WINDOW_OPENGL | SDL_WINDOW_FULLSCREEN);
        fprintf(stderr, "[sl] cfg %d: window=%p, SDL_GL_CreateContext...\n", ci, (void *)g_win); fflush(NULL);
        if (g_win) g_glctx = SDL_GL_CreateContext(g_win);
        fprintf(stderr, "[sl] GL cfg %d (es=%d rgba=%d%d%d%d depth=%d stencil=%d): %s\n", ci, cfg[ci].es,
                cfg[ci].r, cfg[ci].g, cfg[ci].b, cfg[ci].a, cfg[ci].depth, cfg[ci].stencil, g_glctx ? "ok" : SDL_GetError());
        if (!g_glctx && g_win) { SDL_DestroyWindow(g_win); g_win = NULL; }
    }
    if (!g_glctx && !g_glx) { fprintf(stderr, "[sl] semua konfigurasi GL gagal\n"); fflush(NULL); _exit(96); }
    if (!g_glx) SDL_GL_GetDrawableSize(g_win, &g_scr_w, &g_scr_h);
    if (!g_glx) SDL_GL_SetSwapInterval(1);
    { typedef const unsigned char *(*gs_t)(unsigned);
      gs_t gs = getenv("SL_NOLINKGL") ? (gs_t)SDL_GL_GetProcAddress("glGetString") : (gs_t)&glGetString;
      const char *rn = gs ? (const char *)gs(GL_RENDERER) : NULL, *ver = gs ? (const char *)gs(GL_VERSION) : NULL;
      fprintf(stderr, "[sl] GL renderer=%s versi=%s drawable=%dx%d\n", rn ? rn : "(null)", ver ? ver : "(null)", g_scr_w, g_scr_h); }
    if (getenv("SL_DIAG")) { fprintf(stderr, "[sl] DIAG ok, keluar\n"); fflush(NULL); _exit(0); }
    TR("window SDL + GL context siap (layar %dx%d)\n", g_scr_w, g_scr_h);
}

/* ================================================================== */
/* BACKEND: Direct3D8 fixed-function -> OpenGL 1.x (gl4es)              */
/* ================================================================== */
/* konstanta GL non-1.1: dijaga #ifndef kalau gl.h tidak memuat glext */
#ifndef GL_CLAMP_TO_EDGE
#define GL_CLAMP_TO_EDGE 0x812F
#endif
#ifndef GL_MIRRORED_REPEAT
#define GL_MIRRORED_REPEAT 0x8370
#endif
#ifndef GL_TEXTURE0
#define GL_TEXTURE0 0x84C0
#endif
#ifndef GL_MAX_TEXTURE_UNITS
#define GL_MAX_TEXTURE_UNITS 0x84E2
#endif
#ifndef GL_GENERATE_MIPMAP
#define GL_GENERATE_MIPMAP 0x8191
#endif
#ifndef GL_COMBINE
#define GL_COMBINE 0x8570
#define GL_COMBINE_RGB 0x8571
#define GL_COMBINE_ALPHA 0x8572
#define GL_RGB_SCALE 0x8573
#define GL_ADD_SIGNED 0x8574
#define GL_INTERPOLATE 0x8575
#define GL_CONSTANT 0x8576
#define GL_PRIMARY_COLOR 0x8577
#define GL_PREVIOUS 0x8578
#define GL_SOURCE0_RGB 0x8580
#define GL_SOURCE0_ALPHA 0x8588
#define GL_OPERAND0_RGB 0x8590
#define GL_OPERAND0_ALPHA 0x8598
#define GL_SUBTRACT 0x84E7
#define GL_DOT3_RGB 0x86AE
#define GL_DOT3_RGBA 0x86AF
#endif
#ifndef GL_SOURCE1_RGB
#define GL_SOURCE1_RGB 0x8581
#endif
#ifndef GL_OPERAND1_RGB
#define GL_OPERAND1_RGB 0x8591
#endif
#ifndef GL_NORMAL_MAP
#define GL_NORMAL_MAP 0x8511
#define GL_REFLECTION_MAP 0x8512
#endif
#ifndef GL_FUNC_ADD
#define GL_FUNC_ADD 0x8006
#define GL_FUNC_SUBTRACT 0x800A
#define GL_FUNC_REVERSE_SUBTRACT 0x800B
#define GL_MIN 0x8007
#define GL_MAX 0x8008
#endif
#ifndef GL_INCR_WRAP
#define GL_INCR_WRAP 0x8507
#define GL_DECR_WRAP 0x8508
#endif
#ifndef GL_FRAMEBUFFER
#define GL_FRAMEBUFFER 0x8D40
#define GL_RENDERBUFFER 0x8D41
#define GL_COLOR_ATTACHMENT0 0x8CE0
#define GL_DEPTH_ATTACHMENT 0x8D00
#define GL_DEPTH_COMPONENT16 0x81A5
#define GL_FRAMEBUFFER_COMPLETE 0x8CD5
#endif

/* fungsi GL > 1.1: diambil lewat getprocaddress (aman di gl4es / mesa) */
static void (*p_glActiveTexture)(unsigned);
static void (*p_glClientActiveTexture)(unsigned);
static void (*p_glBlendEquation)(unsigned);
static void (*p_glGenFramebuffers)(int, unsigned *);
static void (*p_glBindFramebuffer)(unsigned, unsigned);
static void (*p_glFramebufferTexture2D)(unsigned, unsigned, unsigned, unsigned, int);
static void (*p_glGenRenderbuffers)(int, unsigned *);
static void (*p_glBindRenderbuffer)(unsigned, unsigned);
static void (*p_glRenderbufferStorage)(unsigned, unsigned, int, int);
static void (*p_glFramebufferRenderbuffer)(unsigned, unsigned, unsigned, unsigned);
static unsigned (*p_glCheckFramebufferStatus)(unsigned);
static void (*p_glDeleteFramebuffers)(int, const unsigned *);
static void (*p_glDeleteRenderbuffers)(int, const unsigned *);
static void *glfn(const char *n) {
    void *f = NULL;
    if (!g_glx) f = SDL_GL_GetProcAddress(n);
    if (!f && glXGetProcAddressARB) f = glXGetProcAddressARB((const unsigned char *)n);
    return f;
}

static int g_glready;
static U g_bw = 640, g_bh = 480;
static float g_sc = 1.0f; static int g_ox, g_oy;           /* letterbox: backbuffer -> layar */
static int g_rt_on; static float g_ysign = 1.0f;           /* sedang render ke tekstur (FBO)? */
static U g_rt_w, g_rt_h;
static int g_units = 2;
static unsigned g_white;
static int g_cur_unit, g_cur_cunit, g_mm;
static unsigned g_bound[8]; static int g_ten[8], g_ca_tc[8], g_tg_on[8];
static int g_ca_col, g_ca_nrm;
enum { G_VP, G_RAST, G_DEPTH, G_BLEND, G_ATEST, G_STENCIL, G_FOG, G_CW, G_LIGHT, G_PROJ, G_MV, G_N };
static U sg[G_N][40];
static U g_envsig[8][16], g_tmsig[8][20];

static void inval_all(void) {
    memset(sg, 0xFF, sizeof sg); memset(g_envsig, 0xFF, sizeof g_envsig); memset(g_tmsig, 0xFF, sizeof g_tmsig);
    g_mm = 0;
}
static int chg(int g, const U *cur, int n) {
    if (!memcmp(sg[g], cur, (size_t)n * 4)) return 0;
    memcpy(sg[g], cur, (size_t)n * 4); return 1;
}
static void mm(unsigned m) { if ((unsigned)g_mm != m) { glMatrixMode(m); g_mm = (int)m; } }
static void set_unit(int u) { if (g_cur_unit != u) { if (p_glActiveTexture) p_glActiveTexture(GL_TEXTURE0 + (unsigned)u); g_cur_unit = u; } }
static void set_cunit(int u) { if (g_cur_cunit != u) { if (p_glClientActiveTexture) p_glClientActiveTexture(GL_TEXTURE0 + (unsigned)u); g_cur_cunit = u; } }
static void bind_tex(int u, unsigned id) { set_unit(u); if (g_bound[u] != id) { glBindTexture(GL_TEXTURE_2D, id); g_bound[u] = id; } }
static void argb_f(U c, float *f) { f[0] = ((c >> 16) & 255) / 255.0f; f[1] = ((c >> 8) & 255) / 255.0f; f[2] = (c & 255) / 255.0f; f[3] = ((c >> 24) & 255) / 255.0f; }

/* koordinat backbuffer D3D (y ke bawah) -> piksel GL */
static void map_rect(int x, int y, int w, int h, int *gx, int *gy, int *gw, int *gh) {
    if (g_rt_on) { *gx = x; *gy = y; *gw = w; *gh = h; return; }
    *gx = g_ox + (int)(x * g_sc + 0.5f); *gw = (int)(w * g_sc + 0.5f); *gh = (int)(h * g_sc + 0.5f);
    *gy = g_oy + (int)(((int)g_bh - y - h) * g_sc + 0.5f);
}
static void calc_letterbox(void) {
    float sx = g_scr_w / (float)(g_bw ? g_bw : 1), sy = g_scr_h / (float)(g_bh ? g_bh : 1);
    g_sc = sx < sy ? sx : sy; if (g_sc <= 0) g_sc = 1;
    g_ox = (int)((g_scr_w - g_bw * g_sc) / 2); g_oy = (int)((g_scr_h - g_bh * g_sc) / 2);
}

/* ---------------- konversi format piksel D3D -> RGBA8 ---------------- */
static uint8_t e5(U v) { return (uint8_t)((v << 3) | (v >> 2)); }
static uint8_t e6(U v) { return (uint8_t)((v << 2) | (v >> 4)); }
static void rgb565(U c, uint8_t *o) { o[0] = e5((c >> 11) & 31); o[1] = e6((c >> 5) & 63); o[2] = e5(c & 31); }
static void dxt_decode(U f, const uint8_t *s, U w, U h, uint8_t *d) {
    U bw = (w + 3) / 4, bh = (h + 3) / 4; int bs = f == 0x31545844u ? 8 : 16;
    for (U by = 0; by < bh; by++) for (U bx = 0; bx < bw; bx++) {
        const uint8_t *b = s + (size_t)(by * bw + bx) * (size_t)bs, *cb = b;
        uint8_t al[16]; memset(al, 255, sizeof al);
        if (f != 0x31545844u) {
            cb = b + 8;
            if (f == 0x32545844u || f == 0x33545844u) for (int i = 0; i < 16; i++) al[i] = (uint8_t)(((b[i / 2] >> (4 * (i & 1))) & 15) * 17);
            else {
                uint8_t a0 = b[0], a1 = b[1], t[8]; t[0] = a0; t[1] = a1;
                if (a0 > a1) for (int i = 1; i < 7; i++) t[i + 1] = (uint8_t)(((7 - i) * a0 + i * a1) / 7);
                else { for (int i = 1; i < 5; i++) t[i + 1] = (uint8_t)(((5 - i) * a0 + i * a1) / 5); t[6] = 0; t[7] = 255; }
                uint64_t bits = 0; for (int i = 0; i < 6; i++) bits |= (uint64_t)b[2 + i] << (8 * i);
                for (int i = 0; i < 16; i++) al[i] = t[(bits >> (3 * i)) & 7];
            }
        }
        U c0 = (U)(cb[0] | cb[1] << 8), c1 = (U)(cb[2] | cb[3] << 8); uint8_t col[4][4];
        rgb565(c0, col[0]); rgb565(c1, col[1]); col[0][3] = col[1][3] = col[2][3] = col[3][3] = 255;
        if (c0 > c1 || f != 0x31545844u) for (int i = 0; i < 3; i++) { col[2][i] = (uint8_t)((2 * col[0][i] + col[1][i]) / 3); col[3][i] = (uint8_t)((col[0][i] + 2 * col[1][i]) / 3); }
        else { for (int i = 0; i < 3; i++) { col[2][i] = (uint8_t)((col[0][i] + col[1][i]) / 2); col[3][i] = 0; } col[3][3] = 0; }
        U bits = (U)cb[4] | (U)cb[5] << 8 | (U)cb[6] << 16 | (U)cb[7] << 24;
        for (int py = 0; py < 4; py++) for (int px = 0; px < 4; px++) {
            U x = bx * 4 + (U)px, y = by * 4 + (U)py; if (x >= w || y >= h) continue;
            const uint8_t *c = col[(bits >> (2 * (py * 4 + px))) & 3]; uint8_t *o = d + ((size_t)y * w + x) * 4;
            o[0] = c[0]; o[1] = c[1]; o[2] = c[2]; o[3] = f == 0x31545844u ? c[3] : al[py * 4 + px];
        }
    }
}
static void conv_rgba(U f, const uint8_t *s, U w, U h, uint8_t *d) {
    if (fmt_is_dxt(f)) { dxt_decode(f, s, w, h, d); return; }
    U pitch = fmt_pitch(f, w);
    for (U y = 0; y < h; y++) {
        const uint8_t *r = s + (size_t)y * pitch; uint8_t *o = d + (size_t)y * w * 4;
        for (U x = 0; x < w; x++, o += 4) {
            U v;
            switch (f) {
            case 20: o[0] = r[x * 3 + 2]; o[1] = r[x * 3 + 1]; o[2] = r[x * 3]; o[3] = 255; break;
            case 23: v = (U)(r[x * 2] | r[x * 2 + 1] << 8); rgb565(v, o); o[3] = 255; break;
            case 24: case 25: v = (U)(r[x * 2] | r[x * 2 + 1] << 8);
                o[0] = e5((v >> 10) & 31); o[1] = e5((v >> 5) & 31); o[2] = e5(v & 31); o[3] = (f == 25 && !(v & 0x8000)) ? 0 : 255; break;
            case 26: case 30: v = (U)(r[x * 2] | r[x * 2 + 1] << 8);
                o[0] = (uint8_t)(((v >> 8) & 15) * 17); o[1] = (uint8_t)(((v >> 4) & 15) * 17); o[2] = (uint8_t)((v & 15) * 17); o[3] = f == 26 ? (uint8_t)(((v >> 12) & 15) * 17) : 255; break;
            case 28: o[0] = o[1] = o[2] = 0; o[3] = r[x]; break;
            case 50: o[0] = o[1] = o[2] = r[x]; o[3] = 255; break;
            case 51: o[0] = o[1] = o[2] = r[x * 2]; o[3] = r[x * 2 + 1]; break;
            case 52: o[0] = o[1] = o[2] = (uint8_t)((r[x] & 15) * 17); o[3] = (uint8_t)((r[x] >> 4) * 17); break;
            case 27: case 29: case 41: o[0] = o[1] = o[2] = 128; o[3] = 255; break;   /* R3G3B2 / A8R3G3B2 / P8: tidak didukung */
            default: o[0] = r[x * 4 + 2]; o[1] = r[x * 4 + 1]; o[2] = r[x * 4]; o[3] = f == 21 ? r[x * 4 + 3] : 255; break;   /* A8R8G8B8 / X8R8G8B8 */
            }
        }
    }
}

/* ---------------- tekstur ---------------- */
static void tex_upload(ComTrace *t) {           /* tekstur sudah ter-bind di unit aktif */
    U w = t->w ? t->w : 1, h = t->h ? t->h : 1, f = t->fmt ? t->fmt : 21, nl = t->nlev ? t->nlev : 1;
    t->dirty = 0;
    if (t->usage & 1) {                            /* render target: cukup alokasi storage sekali */
        if (!t->rt_alloc) { glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, (int)w, (int)h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL); t->rt_alloc = 1; }
        return;
    }
    int low = 0; for (U n = 1; n < nl; n++) if (t->lvl_locked & (1u << n)) low = 1;
    int autogen = nl > 1 && !low;                  /* game cuma mengisi level 0 -> mipmap dibuat GL */
    glTexParameteri(GL_TEXTURE_2D, GL_GENERATE_MIPMAP, autogen ? 1 : 0);
    U last = autogen ? 1 : nl;
    for (U n = 0; n < last; n++) {
        U lw = w >> n, lh = h >> n; if (!lw) lw = 1; if (!lh) lh = 1;
        ComTrace *lv = t->level[n];
        uint8_t *rgba = calloc((size_t)lw * lh, 4);
        if (!rgba) return;
        if (lv && lv->mem) conv_rgba(f, (const uint8_t *)lv->mem, lw, lh, rgba);
        glTexImage2D(GL_TEXTURE_2D, (int)n, GL_RGBA, (int)lw, (int)lh, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
        free(rgba);
    }
}
static unsigned addr_gl(U a) { return a == 3 || a == 4 ? GL_CLAMP_TO_EDGE : (a == 2 || a == 5) ? GL_MIRRORED_REPEAT : GL_REPEAT; }
static void tex_sampler(ComTrace *t, int st) {
    U au = g_tss[st][13], av = g_tss[st][14], mag = g_tss[st][16], mn = g_tss[st][17], mp = g_tss[st][18];
    if (t->nlev <= 1) mp = 0;
    U sig = (au & 15) | (av & 15) << 4 | (mag & 15) << 8 | (mn & 15) << 12 | (mp & 15) << 16 | 0x80000000u;
    if (t->samp_sig == sig) return;
    t->samp_sig = sig;
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, (int)addr_gl(au));
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, (int)addr_gl(av));
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, (mag == 2 || mag == 3) ? GL_LINEAR : GL_NEAREST);
    int lin = (mn == 2 || mn == 3);
    unsigned mf = mp == 0 ? (lin ? GL_LINEAR : GL_NEAREST)
                : mp == 1 ? (lin ? GL_LINEAR_MIPMAP_NEAREST : GL_NEAREST_MIPMAP_NEAREST)
                          : (lin ? GL_LINEAR_MIPMAP_LINEAR : GL_NEAREST_MIPMAP_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, (int)mf);
}
static void tex_ensure(ComTrace *t, int u) {      /* buat id GL + upload kalau kotor; ter-bind di unit u */
    if (!t->glid) { glGenTextures(1, &t->glid); t->dirty = 1; t->samp_sig = 0; t->rt_alloc = 0; }
    bind_tex(u, t->glid);
    if (t->dirty) tex_upload(t);
}
static void be_free_tex(ComTrace *t) {
    if (t->glid) {
        for (int i = 0; i < 8; i++) if (g_bound[i] == t->glid) g_bound[i] = 0xFFFFFFFFu;
        glDeleteTextures(1, &t->glid); t->glid = 0;
    }
    if (t->fbo && p_glDeleteFramebuffers) { p_glDeleteFramebuffers(1, &t->fbo); t->fbo = 0; }
    if (t->zrb && p_glDeleteRenderbuffers) { p_glDeleteRenderbuffers(1, &t->zrb); t->zrb = 0; }
}

/* ---------------- render target (SetRenderTarget -> FBO) ---------------- */
static void be_set_rt(ComTrace *s) {
    if (!g_glready) return;
    if (!s || s == g_bb || !p_glBindFramebuffer || !p_glGenFramebuffers) {
        if (g_rt_on && p_glBindFramebuffer) p_glBindFramebuffer(GL_FRAMEBUFFER, 0);
        g_rt_on = 0; g_ysign = 1.0f; memset(g_vp, 0, sizeof g_vp); g_vp[2] = g_bw; g_vp[3] = g_bh; g_vp[5] = 0x3f800000u;
        inval_all(); return;
    }
    ComTrace *tx = (s->parent && ((ComTrace *)s->parent)->kind == K_TEX) ? (ComTrace *)s->parent : s;
    U w = tx->w ? tx->w : 1, h = tx->h ? tx->h : 1;
    if (!tx->glid) { glGenTextures(1, &tx->glid); tx->samp_sig = 0; tx->rt_alloc = 0; }
    bind_tex(0, tx->glid);
    if (!tx->rt_alloc) { glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, (int)w, (int)h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL); tx->rt_alloc = 1; tx->dirty = 0; }
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, (int)GL_CLAMP_TO_EDGE); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, (int)GL_CLAMP_TO_EDGE);
    tx->samp_sig = 0;
    if (!tx->fbo) {
        p_glGenFramebuffers(1, &tx->fbo); p_glBindFramebuffer(GL_FRAMEBUFFER, tx->fbo);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tx->glid, 0);
        if (p_glGenRenderbuffers && p_glRenderbufferStorage && p_glFramebufferRenderbuffer) {
            p_glGenRenderbuffers(1, &tx->zrb); p_glBindRenderbuffer(GL_RENDERBUFFER, tx->zrb);
            p_glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT16, (int)w, (int)h);
            p_glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, tx->zrb);
        }
        unsigned st = p_glCheckFramebufferStatus ? p_glCheckFramebufferStatus(GL_FRAMEBUFFER) : 0;
        fprintf(stderr, "[sl][d3d8-gl] FBO render target %ux%u status=0x%x\n", w, h, st);
    } else p_glBindFramebuffer(GL_FRAMEBUFFER, tx->fbo);
    g_rt_on = 1; g_ysign = -1.0f; g_rt_w = w; g_rt_h = h;
    memset(g_vp, 0, sizeof g_vp); g_vp[2] = w; g_vp[3] = h; g_vp[5] = 0x3f800000u;
    inval_all();
}

/* ---------------- state -> GL (dengan cache per grup) ---------------- */
static U fnv(const U *p, int n, U h) { for (int i = 0; i < n; i++) { h ^= p[i]; h *= 16777619u; } return h; }
static unsigned cmp_gl(U v) { return 0x200u + (v >= 1 && v <= 8 ? v - 1 : 7); }
static unsigned blend_gl(U v) { return v == 1 ? 0 : v == 2 ? 1 : (v >= 3 && v <= 11) ? 0x300u + (v - 3) : 1; }
static unsigned sop_gl(U v) {
    switch (v) { case 2: return 0; case 3: return GL_REPLACE; case 4: return GL_INCR; case 5: return GL_DECR; case 6: return GL_INVERT;
                 case 7: return GL_INCR_WRAP; case 8: return GL_DECR_WRAP; default: return GL_KEEP; }
}
static void apply_viewport(void) {
    U cur[8] = { g_vp[0], g_vp[1], g_vp[2], g_vp[3], g_vp[4], g_vp[5], (U)g_rt_on, g_rt_w };
    if (!chg(G_VP, cur, 8)) return;
    int x, y, w, h; map_rect((I)g_vp[0], (I)g_vp[1], (I)g_vp[2], (I)g_vp[3], &x, &y, &w, &h);
    glViewport(x, y, w, h); glDepthRange(f_of(g_vp[4]), f_of(g_vp[5]));
}
static void apply_raster(void) {
    U cur[8] = { g_rs[22], g_rs[8], g_rs[9], (U)g_rt_on, g_rs[168] };
    if (chg(G_RAST, cur, 5)) {
        if (g_rs[22] == 1) glDisable(GL_CULL_FACE);
        else { glEnable(GL_CULL_FACE); glCullFace(g_rs[22] == 2 ? GL_FRONT : GL_BACK); }
        glFrontFace(g_rt_on ? GL_CCW : GL_CW);       /* front D3D = searah jarum jam; FBO dicerminkan -> berbalik */
        glPolygonMode(GL_FRONT_AND_BACK, 0x1AFFu + (g_rs[8] >= 1 && g_rs[8] <= 3 ? g_rs[8] : 3));
        glShadeModel(g_rs[9] == 1 ? GL_FLAT : GL_SMOOTH);
        U m = g_rs[168]; glColorMask((m & 1) != 0, (m & 2) != 0, (m & 4) != 0, (m & 8) != 0);
    }
    U d[6] = { g_rs[7], g_rs[23], g_rs[14], g_rs[47] };
    if (chg(G_DEPTH, d, 4)) {
        if (g_rs[7]) { glEnable(GL_DEPTH_TEST); glDepthFunc(cmp_gl(g_rs[23])); } else glDisable(GL_DEPTH_TEST);
        glDepthMask(g_rs[7] && g_rs[14] ? 1 : 0);
        if (g_rs[47]) { glEnable(GL_POLYGON_OFFSET_FILL); glPolygonOffset(0.0f, -(float)g_rs[47]); } else glDisable(GL_POLYGON_OFFSET_FILL);
    }
}
static void apply_blend_alpha_stencil(void) {
    U b[4] = { g_rs[27], g_rs[19], g_rs[20], g_rs[171] };
    if (chg(G_BLEND, b, 4)) {
        if (!g_rs[27]) glDisable(GL_BLEND);
        else {
            glEnable(GL_BLEND);
            unsigned s = blend_gl(g_rs[19]), d = blend_gl(g_rs[20]);
            if (g_rs[19] == 12) { s = GL_SRC_ALPHA; d = GL_ONE_MINUS_SRC_ALPHA; }
            else if (g_rs[19] == 13) { s = GL_ONE_MINUS_SRC_ALPHA; d = GL_SRC_ALPHA; }
            glBlendFunc(s, d);
            if (p_glBlendEquation) { U op = g_rs[171]; p_glBlendEquation(op == 2 ? GL_FUNC_SUBTRACT : op == 3 ? GL_FUNC_REVERSE_SUBTRACT : op == 4 ? GL_MIN : op == 5 ? GL_MAX : GL_FUNC_ADD); }
        }
    }
    U a[4] = { g_rs[15], g_rs[25], g_rs[24] & 255 };
    if (chg(G_ATEST, a, 3)) {
        if (g_rs[15]) { glEnable(GL_ALPHA_TEST); glAlphaFunc(cmp_gl(g_rs[25]), (g_rs[24] & 255) / 255.0f); } else glDisable(GL_ALPHA_TEST);
    }
    U s[8] = { g_rs[52], g_rs[53], g_rs[54], g_rs[55], g_rs[56], g_rs[57], g_rs[58], g_rs[59] };
    if (chg(G_STENCIL, s, 8)) {
        if (!g_rs[52]) glDisable(GL_STENCIL_TEST);
        else {
            glEnable(GL_STENCIL_TEST);
            glStencilFunc(cmp_gl(g_rs[56]), (int)g_rs[57], g_rs[58]);
            glStencilOp(sop_gl(g_rs[53]), sop_gl(g_rs[54]), sop_gl(g_rs[55]));
            glStencilMask(g_rs[59]);
        }
    }
}
static void apply_fog(int rhw) {
    U mode = g_rs[35] ? g_rs[35] : g_rs[140]; int en = g_rs[28] && !rhw && mode;
    U cur[8] = { (U)en, mode, g_rs[34], g_rs[36], g_rs[37], g_rs[38] };
    if (!chg(G_FOG, cur, 6)) return;
    if (!en) { glDisable(GL_FOG); return; }
    float c[4]; argb_f(g_rs[34], c);
    glEnable(GL_FOG); glFogi(GL_FOG_MODE, mode == 1 ? GL_EXP : mode == 2 ? GL_EXP2 : GL_LINEAR);
    glFogf(GL_FOG_START, f_of(g_rs[36])); glFogf(GL_FOG_END, f_of(g_rs[37])); glFogf(GL_FOG_DENSITY, f_of(g_rs[38]));
    glFogfv(GL_FOG_COLOR, c);
}
static void apply_lighting(const VLayout *L, int rhw) {
    static int nol = -1; if (nol < 0) nol = getenv("SL_NOLIGHT") != NULL;      /* diagnosa: matikan lighting GL */
    int lit = g_rs[137] && !rhw && !L->prog && !nol, has_col = L->dif.type == 4;
    U h = 2166136261u, hd[8] = { (U)lit, (U)has_col, g_rs[139], g_rs[141], g_rs[142], g_rs[29], g_rs[145] | g_rs[146] << 8 | g_rs[147] << 16 | g_rs[148] << 24 };
    h = fnv(hd, 7, h);
    if (lit) {
        h = fnv(g_xf[0], 16, h); h = fnv(g_mat, 17, h);
        for (int i = 0; i < 16; i++) if (g_lighten[i]) { h = fnv(&g_lighten[i], 1, h); h = fnv(g_light[i], 26, h); h = fnv((const U *)&i, 1, h); }
    }
    U cur[2] = { h, 0 };
    if (!chg(G_LIGHT, cur, 1)) return;
    if (!lit) { glDisable(GL_LIGHTING); glDisable(GL_COLOR_MATERIAL); return; }
    glEnable(GL_LIGHTING);
    float amb[4]; argb_f(g_rs[139], amb); amb[3] = 1;
    glLightModelfv(GL_LIGHT_MODEL_AMBIENT, amb); glLightModeli(GL_LIGHT_MODEL_LOCAL_VIEWER, g_rs[142] ? 1 : 0);
    mm(GL_MODELVIEW); glLoadMatrixf((const float *)g_xf[0]);       /* lampu D3D di world space -> transform dgn VIEW */
    int gi = 0;
    for (int i = 0; i < 16 && gi < 8; i++) {
        if (!g_lighten[i]) continue;
        const float *l = (const float *)g_light[i]; unsigned id = GL_LIGHT0 + (unsigned)gi++; U type = g_light[i][0];
        float pos[4] = { l[13], l[14], l[15], 1 }, dir[3] = { l[16], l[17], l[18] };
        if (type == 3) { pos[0] = -dir[0]; pos[1] = -dir[1]; pos[2] = -dir[2]; pos[3] = 0; }
        glEnable(id);
        glLightfv(id, GL_DIFFUSE, l + 1); glLightfv(id, GL_SPECULAR, l + 5); glLightfv(id, GL_AMBIENT, l + 9);
        glLightfv(id, GL_POSITION, pos);
        if (type == 2) {
            float cut = l[25] * 90.0f / 3.14159265f; if (cut > 90) cut = 90;     /* Phi (sudut penuh) / 2, derajat */
            glLightfv(id, GL_SPOT_DIRECTION, dir); glLightf(id, GL_SPOT_CUTOFF, cut);
            glLightf(id, GL_SPOT_EXPONENT, l[20] > 128 ? 128 : l[20]);
        } else glLightf(id, GL_SPOT_CUTOFF, 180.0f);
        if (type == 3) { glLightf(id, GL_CONSTANT_ATTENUATION, 1); glLightf(id, GL_LINEAR_ATTENUATION, 0); glLightf(id, GL_QUADRATIC_ATTENUATION, 0); }
        else { glLightf(id, GL_CONSTANT_ATTENUATION, l[21]); glLightf(id, GL_LINEAR_ATTENUATION, l[22]); glLightf(id, GL_QUADRATIC_ATTENUATION, l[23]); }
    }
    for (; gi < 8; gi++) glDisable(GL_LIGHT0 + (unsigned)gi);
    int cv = g_rs[141] != 0, d1 = cv && g_rs[145] == 1, a1 = cv && g_rs[147] == 1, e1 = cv && g_rs[148] == 1, track = 0;
    if (has_col && (d1 || a1 || e1)) track = (d1 && a1) ? GL_AMBIENT_AND_DIFFUSE : d1 ? GL_DIFFUSE : a1 ? GL_AMBIENT : GL_EMISSION;
    float dif[4], ambm[4], spc[4], emi[4]; memcpy(dif, &g_mat[0], 16); memcpy(ambm, &g_mat[4], 16); memcpy(spc, &g_mat[8], 16); memcpy(emi, &g_mat[12], 16);
    if (d1 && !has_col) dif[0] = dif[1] = dif[2] = dif[3] = 1;       /* vertex tanpa warna = putih */
    if (a1 && !has_col) ambm[0] = ambm[1] = ambm[2] = ambm[3] = 1;
    if (!g_rs[29]) spc[0] = spc[1] = spc[2] = 0;
    glMaterialfv(GL_FRONT_AND_BACK, GL_DIFFUSE, dif); glMaterialfv(GL_FRONT_AND_BACK, GL_AMBIENT, ambm);
    glMaterialfv(GL_FRONT_AND_BACK, GL_SPECULAR, spc); glMaterialfv(GL_FRONT_AND_BACK, GL_EMISSION, emi);
    { float pw = f_of(g_mat[16]); glMaterialf(GL_FRONT_AND_BACK, GL_SHININESS, pw < 0 ? 0 : pw > 128 ? 128 : pw); }
    if (track) { glColorMaterial(GL_FRONT_AND_BACK, (unsigned)track); glEnable(GL_COLOR_MATERIAL); } else glDisable(GL_COLOR_MATERIAL);
    memset(sg[G_MV], 0xFF, sizeof sg[G_MV]);                          /* modelview tadi dipakai utk lampu */
}
static void apply_matrices(const VLayout *L, int rhw) {
    int prog = L->prog;
    U pc[40]; int n = 0;
    pc[n++] = (U)rhw; pc[n++] = (U)prog; pc[n++] = (U)g_rt_on;
    if (prog) memcpy(pc + n, g_vsconst, 64); else memcpy(pc + n, g_xf[1], 64);
    n += 16;
    if (chg(G_PROJ, pc, n)) {
        float m[16];
        if (rhw) { memset(m, 0, 64); m[0] = m[5] = m[10] = m[15] = 1; }
        else if (prog) { const float *c = (const float *)g_vsconst; for (int r = 0; r < 4; r++) for (int cc = 0; cc < 4; cc++) m[cc * 4 + r] = c[r * 4 + cc]; }
        else memcpy(m, g_xf[1], 64);
        if (!rhw) {
            for (int r = 0; r < 4; r++) {
                m[r * 4 + 2] = 2 * m[r * 4 + 2] - m[r * 4 + 3];   /* z clip D3D 0..w -> GL -w..w */
            }
            if (g_ysign < 0) for (int r = 0; r < 4; r++) m[r * 4 + 1] = -m[r * 4 + 1];
        }
        mm(GL_PROJECTION); glLoadMatrixf(m);
    }
    U mv[40]; n = 0; mv[n++] = (U)rhw; mv[n++] = (U)prog; memcpy(mv + n, g_xf[0], 64); n += 16; memcpy(mv + n, g_xf[10], 64); n += 16;
    if (chg(G_MV, mv, n)) {
        mm(GL_MODELVIEW);
        if (rhw || prog) glLoadIdentity(); else { glLoadMatrixf((const float *)g_xf[0]); glMultMatrixf((const float *)g_xf[10]); }
    }
}

/* ---------------- texture stage -> GL_COMBINE ---------------- */
typedef struct { unsigned src, opd; } CArg;
static CArg d3dcarg(U a, int alpha) {
    CArg c; unsigned s;
    switch (a & 7) { case 0: case 4: s = GL_PRIMARY_COLOR; break; case 2: s = GL_TEXTURE; break; case 3: s = GL_CONSTANT; break; default: s = GL_PREVIOUS; }
    int comp = (a & 0x10) != 0, arep = (a & 0x20) != 0;
    c.src = s;
    c.opd = (alpha || arep) ? (comp ? GL_ONE_MINUS_SRC_ALPHA : GL_SRC_ALPHA) : (comp ? GL_ONE_MINUS_SRC_COLOR : GL_SRC_COLOR);
    return c;
}
static void set_combine(int alpha, U op, U a0, U a1, U a2) {
    unsigned fn = GL_MODULATE; int scale = 1, nargs = 2; CArg c[3];
    c[0] = d3dcarg(a1, alpha); c[1] = d3dcarg(a2, alpha); c[2] = d3dcarg(a0, alpha);   /* slot GL: 0=ARG1 1=ARG2 2=faktor */
    switch (op) {
    case 2: fn = GL_REPLACE; nargs = 1; break;
    case 3: fn = GL_REPLACE; nargs = 1; c[0] = c[1]; break;
    case 4: break; case 5: scale = 2; break; case 6: scale = 4; break;
    case 7: case 11: fn = GL_ADD; break;
    case 8: fn = GL_ADD_SIGNED; break; case 9: fn = GL_ADD_SIGNED; scale = 2; break;
    case 10: fn = GL_SUBTRACT; break;
    case 12: case 13: case 14: case 15: case 16:
        fn = GL_INTERPOLATE; nargs = 3;
        c[2].src = op == 12 ? GL_PRIMARY_COLOR : (op == 13 || op == 15) ? GL_TEXTURE : op == 14 ? GL_CONSTANT : GL_PREVIOUS; c[2].opd = GL_SRC_ALPHA; break;
    case 26: fn = GL_INTERPOLATE; nargs = 3; break;
    case 24: fn = alpha ? GL_REPLACE : GL_DOT3_RGBA; if (alpha) nargs = 1; break;
    case 22: case 23: fn = GL_REPLACE; nargs = 1; c[0] = c[1]; break;
    default: break;                                    /* 17-21, 25: aproksimasi MODULATE */
    }
    unsigned pn = alpha ? GL_COMBINE_ALPHA : GL_COMBINE_RGB;
    glTexEnvi(GL_TEXTURE_ENV, pn, (int)fn);
    for (int i = 0; i < nargs; i++) {
        glTexEnvi(GL_TEXTURE_ENV, (alpha ? GL_SOURCE0_ALPHA : GL_SOURCE0_RGB) + (unsigned)i, (int)c[i].src);
        glTexEnvi(GL_TEXTURE_ENV, (alpha ? GL_OPERAND0_ALPHA : GL_OPERAND0_RGB) + (unsigned)i, (int)c[i].opd);
    }
    if (alpha) glTexEnvi(GL_TEXTURE_ENV, GL_ALPHA_SCALE, scale); else glTexEnvi(GL_TEXTURE_ENV, GL_RGB_SCALE, scale);
}
static void stage_env(int u) {
    const U *t = g_tss[u];
    U sg2[16] = { t[1], t[2], t[3], t[4], t[5], t[6], t[26], t[27], g_rs[60] };
    if (!memcmp(g_envsig[u], sg2, 9 * 4)) return;
    memcpy(g_envsig[u], sg2, 9 * 4);
    static int nocomb = -1; if (nocomb < 0) nocomb = getenv("SL_NOCOMBINE") != NULL;   /* diagnosa: tanpa GL_COMBINE */
    if (nocomb) { glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, t[1] == 2 ? (int)GL_REPLACE : (int)GL_MODULATE); return; }
    glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, (int)GL_COMBINE);
    float tf[4]; argb_f(g_rs[60], tf); glTexEnvfv(GL_TEXTURE_ENV, GL_TEXTURE_ENV_COLOR, tf);
    set_combine(0, t[1], t[26], t[2], t[3]);
    if (t[4] == 1) {                                   /* ALPHAOP disable: alpha = sebelumnya */
        glTexEnvi(GL_TEXTURE_ENV, GL_COMBINE_ALPHA, (int)GL_REPLACE);
        glTexEnvi(GL_TEXTURE_ENV, GL_SOURCE0_ALPHA, (int)GL_PREVIOUS); glTexEnvi(GL_TEXTURE_ENV, GL_OPERAND0_ALPHA, (int)GL_SRC_ALPHA);
        glTexEnvi(GL_TEXTURE_ENV, GL_ALPHA_SCALE, 1);
    } else set_combine(1, t[4], t[27], t[5], t[6]);
}
static void stage_texmat(int u, int gen, U cnt, U flags) {
    U sig[20]; sig[0] = cnt | flags << 8 | (U)gen << 20;
    if (cnt) memcpy(sig + 1, g_xf[2 + u], 64); else memset(sig + 1, 0, 64);
    if (memcmp(g_tmsig[u], sig, 17 * 4)) {
        memcpy(g_tmsig[u], sig, 17 * 4);
        mm(GL_TEXTURE);
        if (!cnt) glLoadIdentity();
        else {
            float m[16]; memcpy(m, g_xf[2 + u], 64);
            if (cnt == 2 && !gen) { for (int c = 0; c < 4; c++) { m[12 + c] = m[8 + c]; m[8 + c] = c == 2 ? 1.0f : 0.0f; } }
            if (cnt == 3 && (flags & 0x100)) for (int r = 0; r < 4; r++) m[r * 4 + 3] = m[r * 4 + 2];     /* proyeksi: q = z */
            else if (!(flags & 0x100)) { m[3] = m[7] = m[11] = 0; m[15] = 1; }                          /* q tetap 1 */
            glLoadMatrixf(m);
        }
    }
    if (g_tg_on[u] != gen) {
        if (gen) {
            unsigned md = gen == 1 ? GL_NORMAL_MAP : gen == 3 ? GL_REFLECTION_MAP : GL_EYE_LINEAR;
            static const float pl[3][4] = { {1,0,0,0}, {0,1,0,0}, {0,0,1,0} };
            static const unsigned co[3] = { GL_S, GL_T, GL_R };
            mm(GL_MODELVIEW); glPushMatrix(); glLoadIdentity();
            for (int i = 0; i < 3; i++) { glTexGeni(co[i], GL_TEXTURE_GEN_MODE, (int)md); if (md == GL_EYE_LINEAR) glTexGenfv(co[i], GL_EYE_PLANE, pl[i]); }
            glPopMatrix();
            glEnable(GL_TEXTURE_GEN_S); glEnable(GL_TEXTURE_GEN_T); glEnable(GL_TEXTURE_GEN_R);
        } else { glDisable(GL_TEXTURE_GEN_S); glDisable(GL_TEXTURE_GEN_T); glDisable(GL_TEXTURE_GEN_R); }
        g_tg_on[u] = gen;
    }
}
static int stage_uses_tex(int i) {
    const U *t = g_tss[i]; U op = t[1], aop = t[4];
    if (op == 13 || op == 15 || (op >= 18 && op <= 21) || aop == 13 || aop == 15) return 1;
    if (((t[2] & 7) == 2 && op != 3) || ((t[3] & 7) == 2 && op != 2)) return 1;
    if (aop != 1 && (((t[5] & 7) == 2 && aop != 3) || ((t[6] & 7) == 2 && aop != 2))) return 1;
    return 0;
}

/* ---------------- buffer sementara hasil konversi vertex ---------------- */
static float *tb_pos, *tb_nrm, *tb_tc[8]; static uint8_t *tb_col; static uint16_t *tb_idx; static U tb_cap, tb_icap;
static int tb_reserve(U n) {
    if (n <= tb_cap) return 1;
    U c = n + 512;
    float *p = realloc(tb_pos, (size_t)c * 16); if (!p) return 0; tb_pos = p;
    p = realloc(tb_nrm, (size_t)c * 12); if (!p) return 0; tb_nrm = p;
    uint8_t *q = realloc(tb_col, (size_t)c * 4); if (!q) return 0; tb_col = q;
    for (int i = 0; i < 8; i++) { p = realloc(tb_tc[i], (size_t)c * 16); if (!p) return 0; tb_tc[i] = p; }
    tb_cap = c; return 1;
}
static void attr_read(int t, const uint8_t *p, float *o) {
    switch (t) {
    case 0: case 1: case 2: case 3: memcpy(o, p, 4u * (unsigned)(t + 1)); break;
    case 5: for (int i = 0; i < 4; i++) o[i] = p[i]; break;
    case 6: case 7: { int16_t s[4]; memcpy(s, p, t == 6 ? 4 : 8); for (int i = 0; i < (t == 6 ? 2 : 4); i++) o[i] = s[i]; break; }
    default: break;
    }
}
static const unsigned prim_gl[7] = { 0, GL_POINTS, GL_LINES, GL_LINE_STRIP, GL_TRIANGLES, GL_TRIANGLE_STRIP, GL_TRIANGLE_FAN };

static void be_draw(int prim, U primCount, U startVertex, int indexed, const void *idx, int idx32, U idxBase, const uint8_t *up, U upStride) {
    if (!g_glready || !primCount || prim < 1 || prim > 6) return;
    const VLayout *L = vs_layout(); if (!L || L->pos.type < 0) return;
    const uint8_t *sb[16]; U ss[16], lim[16];
    for (int i = 0; i < 16; i++) { sb[i] = NULL; ss[i] = 0; lim[i] = 0xFFFFFFFFu; }
    if (up) { sb[0] = up; ss[0] = upStride ? upStride : L->fvf_stride; }
    else for (int i = 0; i < 16; i++) { ComTrace *b = g_stream[i]; if (b && b->mem && !b->dead) { sb[i] = (const uint8_t *)b->mem; ss[i] = g_stride[i] ? g_stride[i] : L->fvf_stride; lim[i] = b->len + 64; } }
    if (!sb[L->pos.stream] || !ss[L->pos.stream]) return;
    U ni = prim == 1 ? primCount : prim == 2 ? primCount * 2 : prim == 3 ? primCount + 1 : prim == 4 ? primCount * 3 : primCount + 2;
    U vmin, nv;
    if (indexed) {
        if (!idx) return;
        U lo = 0xFFFFFFFFu, hi = 0;
        for (U i = 0; i < ni; i++) {
            U v; if (idx32) memcpy(&v, (const uint8_t *)idx + i * 4, 4); else { uint16_t w; memcpy(&w, (const uint8_t *)idx + i * 2, 2); v = w; }
            v += idxBase; if (v < lo) lo = v; if (v > hi) hi = v;
        }
        if (hi - lo >= 65536u) { static int n; if (n++ < 5) fprintf(stderr, "[sl][d3d8-gl] DrawIndexed: rentang vertex %u terlalu besar, dilewati\n", hi - lo); return; }
        if (ni > tb_icap) { uint16_t *p = realloc(tb_idx, (size_t)(ni + 1024) * 2); if (!p) return; tb_idx = p; tb_icap = ni + 1024; }
        for (U i = 0; i < ni; i++) {
            U v; if (idx32) memcpy(&v, (const uint8_t *)idx + i * 4, 4); else { uint16_t w; memcpy(&w, (const uint8_t *)idx + i * 2, 2); v = w; }
            tb_idx[i] = (uint16_t)(v + idxBase - lo);
        }
        vmin = lo; nv = hi - lo + 1;
    } else { vmin = startVertex; nv = ni; }
    for (int i = 0; i < 16; i++) if (sb[i] && lim[i] != 0xFFFFFFFFu && (uint64_t)(vmin + nv) * ss[i] > (uint64_t)lim[i] + ss[i]) {
        static int n; if (n++ < 5) fprintf(stderr, "[sl][d3d8-gl] Draw: vertex di luar buffer (stream %d), dilewati\n", i); return; }
    if (!tb_reserve(nv)) return;
    int rhw = L->rhw && !L->prog;

    /* stage tekstur aktif */
    int ns = 0, srcset[8], dim[8], gen[8]; ComTrace *stx[8]; U cnt[8], tflg[8];
    for (int i = 0; i < g_units; i++) {
        if (g_tss[i][1] == 1) break;
        ComTrace *t = g_tex[i]; if (t && (t->kind != K_TEX || t->dead)) t = NULL;
        if (!t && stage_uses_tex(i)) break;
        U tci = g_tss[i][11]; stx[i] = t; gen[i] = (int)((tci >> 16) & 3); srcset[i] = (int)(tci & 0xFFFF); if (srcset[i] > 7) srcset[i] = 0;
        U tf = g_tss[i][24]; cnt[i] = tf & 0xFF; tflg[i] = tf & 0xFF00; if (cnt[i] > 4) cnt[i] = 4;
        dim[i] = cnt[i] == 3 ? 3 : cnt[i] == 4 ? 4 : 2; ns++;
    }
    /* konversi vertex */
    float vx, vy, vw, vh;
    vx = (float)g_vp[0]; vy = (float)g_vp[1]; vw = g_vp[2] ? (float)g_vp[2] : 1.0f; vh = g_vp[3] ? (float)g_vp[3] : 1.0f;
    int has_col = L->dif.type == 4, has_nrm = L->nrm.type == 2;
    for (U i = 0; i < nv; i++) {
        U vi = vmin + i; float p[4] = { 0, 0, 0, 1 };
        const VAttr *a = &L->pos; attr_read(a->type, sb[a->stream] + (size_t)vi * ss[a->stream] + (U)a->off, p);
        float *o = tb_pos + i * 4;
        if (rhw) {
            float w = p[3] != 0 ? 1.0f / p[3] : 1.0f;
            float nx = ((p[0] + 0.5f) - vx) / vw * 2 - 1, ny = (1 - ((p[1] + 0.5f) - vy) / vh * 2) * g_ysign, nz = p[2] * 2 - 1;
            o[0] = nx * w; o[1] = ny * w; o[2] = nz * w; o[3] = w;
        } else { o[0] = p[0]; o[1] = p[1]; o[2] = p[2]; o[3] = (a->type == 3 && !L->prog) ? p[3] : 1.0f; }
        if (has_col && sb[L->dif.stream]) { U c; memcpy(&c, sb[L->dif.stream] + (size_t)vi * ss[L->dif.stream] + (U)L->dif.off, 4);
            uint8_t *q = tb_col + i * 4; q[0] = (uint8_t)(c >> 16); q[1] = (uint8_t)(c >> 8); q[2] = (uint8_t)c; q[3] = (uint8_t)(c >> 24); }
        if (has_nrm && sb[L->nrm.stream]) memcpy(tb_nrm + i * 3, sb[L->nrm.stream] + (size_t)vi * ss[L->nrm.stream] + (U)L->nrm.off, 12);
        for (int s = 0; s < ns; s++) {
            if (gen[s]) continue;
            float *t = tb_tc[s] + i * 4; t[0] = t[1] = t[2] = 0; t[3] = 1;
            const VAttr *ta = &L->tc[srcset[s]];
            if (ta->type >= 0 && ta->type <= 3 && sb[ta->stream]) attr_read(ta->type, sb[ta->stream] + (size_t)vi * ss[ta->stream] + (U)ta->off, t);
            if (dim[s] == 4 || dim[s] == 3) {}  /* komponen ekstra sudah 0 / 1 */
        }
    }
    has_col = has_col && sb[L->dif.stream]; has_nrm = has_nrm && sb[L->nrm.stream];

    /* state */
    apply_viewport(); apply_raster(); apply_blend_alpha_stencil(); apply_fog(rhw);
    apply_lighting(L, rhw); apply_matrices(L, rhw);
    for (int u = 0; u < g_units; u++) {
        set_unit(u);
        if (u < ns) {
            ComTrace *t = stx[u];
            if (!g_ten[u]) { glEnable(GL_TEXTURE_2D); g_ten[u] = 1; }
            if (t) { tex_ensure(t, u); tex_sampler(t, u); } else bind_tex(u, g_white);
            stage_env(u); stage_texmat(u, gen[u], cnt[u], tflg[u]);
            set_cunit(u);
            if (gen[u]) { if (g_ca_tc[u]) { glDisableClientState(GL_TEXTURE_COORD_ARRAY); g_ca_tc[u] = 0; } }
            else {
                if (!g_ca_tc[u]) { glEnableClientState(GL_TEXTURE_COORD_ARRAY); g_ca_tc[u] = 1; }
                glTexCoordPointer(dim[u], GL_FLOAT, 16, tb_tc[u]);
            }
        } else {
            if (g_ten[u]) { glDisable(GL_TEXTURE_2D); g_ten[u] = 0; }
            if (g_tg_on[u]) { stage_texmat(u, 0, 0, 0); }
            if (g_ca_tc[u]) { set_cunit(u); glDisableClientState(GL_TEXTURE_COORD_ARRAY); g_ca_tc[u] = 0; }
        }
    }
    glVertexPointer(4, GL_FLOAT, 0, tb_pos);
    if (has_col) { if (!g_ca_col) { glEnableClientState(GL_COLOR_ARRAY); g_ca_col = 1; } glColorPointer(4, GL_UNSIGNED_BYTE, 0, tb_col); }
    else { if (g_ca_col) { glDisableClientState(GL_COLOR_ARRAY); g_ca_col = 0; } glColor4f(1, 1, 1, 1); }
    if (has_nrm) { if (!g_ca_nrm) { glEnableClientState(GL_NORMAL_ARRAY); g_ca_nrm = 1; } glNormalPointer(GL_FLOAT, 0, tb_nrm); }
    else { if (g_ca_nrm) { glDisableClientState(GL_NORMAL_ARRAY); g_ca_nrm = 0; } glNormal3f(0, 0, 1); }
    { static int nd; if (nd++ < 12) fprintf(stderr, "[sl][d3d8-gl] draw#%d prim=%d n=%u nv=%u fvf/vs=%08x lit=%d col=%d nrm=%d ns=%d tex0=%p z=%u blend=%u fog=%u\n", nd, prim, ni, nv, g_vs, (int)(g_rs[137] != 0), has_col, has_nrm, ns, (void *)g_tex[0], g_rs[7], g_rs[27], g_rs[28]); fflush(NULL); }
    if (indexed) glDrawElements(prim_gl[prim], (int)ni, GL_UNSIGNED_SHORT, tb_idx);
    else glDrawArrays(prim_gl[prim], 0, (int)nv);
    { static int ne; if (ne++ < 12) { fprintf(stderr, "[sl][d3d8-gl] draw selesai glError=0x%x\n", glGetError()); fflush(NULL); } }
}

/* ---------------- clear / present / device ---------------- */
static void be_clear(U count, const I *rects, U flags, U color, U zbits, U stencil) {
    if (!g_glready) return;
    glColorMask(1, 1, 1, 1); glDepthMask(1); glStencilMask(0xFFFFFFFFu);
    float c[4]; argb_f(color, c);
    glClearColor(c[0], c[1], c[2], c[3]); glClearDepth((double)f_of(zbits)); glClearStencil((int)stencil);
    unsigned m = ((flags & 1) ? GL_COLOR_BUFFER_BIT : 0) | ((flags & 2) ? GL_DEPTH_BUFFER_BIT : 0) | ((flags & 4) ? GL_STENCIL_BUFFER_BIT : 0);
    if (m) {
        glEnable(GL_SCISSOR_TEST);
        int x, y, w, h;
        if (count && rects) for (U i = 0; i < count; i++) {
            map_rect(rects[i * 4], rects[i * 4 + 1], rects[i * 4 + 2] - rects[i * 4], rects[i * 4 + 3] - rects[i * 4 + 1], &x, &y, &w, &h);
            glScissor(x, y, w, h); glClear(m);
        } else {
            map_rect((I)g_vp[0], (I)g_vp[1], (I)g_vp[2], (I)g_vp[3], &x, &y, &w, &h);
            glScissor(x, y, w, h); glClear(m);
        }
        glDisable(GL_SCISSOR_TEST);
    }
    memset(sg[G_RAST], 0xFF, sizeof sg[G_RAST]); memset(sg[G_DEPTH], 0xFF, sizeof sg[G_DEPTH]); memset(sg[G_STENCIL], 0xFF, sizeof sg[G_STENCIL]);
}
static void sq(int x, int y, int w, int h, float r, float g, float b) {
    glScissor(x, y, w, h); glClearColor(r, g, b, 1); glClear(GL_COLOR_BUFFER_BIT);
}
static void draw_cursor(void) {
    if (g_cx < 0 || getenv("SL_NOCURSOR")) return;
    int x = g_ox + (int)(g_cx * g_sc), y = g_oy + (int)(((float)g_bh - g_cy) * g_sc);
    glColorMask(1, 1, 1, 1); glEnable(GL_SCISSOR_TEST);
    sq(x - 5, y - 5, 10, 10, 0, 0, 0); sq(x - 3, y - 3, 6, 6, 1, 1, 1);
    glDisable(GL_SCISSOR_TEST);
}
static void be_present(void) {
    if (!g_glready) return;
    if (g_rt_on) be_set_rt(NULL);
    glColorMask(1, 1, 1, 1);
    if (g_ox > 0 || g_oy > 0) {                      /* bar letterbox hitam */
        glEnable(GL_SCISSOR_TEST);
        if (g_ox > 0) { sq(0, 0, g_ox, g_scr_h, 0, 0, 0); sq(g_scr_w - g_ox - 1, 0, g_ox + 1, g_scr_h, 0, 0, 0); }
        if (g_oy > 0) { sq(0, 0, g_scr_w, g_oy, 0, 0, 0); sq(0, g_scr_h - g_oy - 1, g_scr_w, g_oy + 1, 0, 0, 0); }
        glDisable(GL_SCISSOR_TEST);
    }
    draw_cursor();
    glFlush();
    if (g_glx) glXSwapBuffers(NULL, 0); else SDL_GL_SwapWindow(g_win);
    inval_all();
}
static void be_init_gl(void) {
    if (g_glready) return;
    p_glActiveTexture = glfn("glActiveTexture"); p_glClientActiveTexture = glfn("glClientActiveTexture");
    p_glBlendEquation = glfn("glBlendEquation");
    p_glGenFramebuffers = glfn("glGenFramebuffers"); p_glBindFramebuffer = glfn("glBindFramebuffer");
    p_glFramebufferTexture2D = glfn("glFramebufferTexture2D"); p_glGenRenderbuffers = glfn("glGenRenderbuffers");
    p_glBindRenderbuffer = glfn("glBindRenderbuffer"); p_glRenderbufferStorage = glfn("glRenderbufferStorage");
    p_glFramebufferRenderbuffer = glfn("glFramebufferRenderbuffer"); p_glCheckFramebufferStatus = glfn("glCheckFramebufferStatus");
    p_glDeleteFramebuffers = glfn("glDeleteFramebuffers"); p_glDeleteRenderbuffers = glfn("glDeleteRenderbuffers");
    int n = 0; glGetIntegerv(GL_MAX_TEXTURE_UNITS, &n);
    g_units = n >= 2 ? (n > 4 ? 4 : n) : (p_glActiveTexture ? 2 : 1);
    if (!p_glActiveTexture || !p_glClientActiveTexture) g_units = 1;
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1); if (!getenv("SL_NONORM")) glEnable(GL_NORMALIZE); glDisable(GL_DITHER);
    uint8_t w4[4] = { 255, 255, 255, 255 };
    glGenTextures(1, &g_white); glBindTexture(GL_TEXTURE_2D, g_white);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, w4);
    memset(g_bound, 0xFF, sizeof g_bound); g_bound[0] = g_white;
    fprintf(stderr, "[sl][d3d8-gl] backend siap: unit tekstur=%d actTex=%p clientTex=%p blendEq=%p FBO=%p\n", g_units,
            (void *)p_glActiveTexture, (void *)p_glClientActiveTexture, (void *)p_glBlendEquation, (void *)p_glGenFramebuffers);
    g_glready = 1; inval_all();
}
/* diagnosa SL_GLTEST=1: cek shader GLES langsung + jalur FPE gl4es bertahap (polos / lighting / tekstur / combine) */
static void gl_selftest(void) {
    unsigned (*cs)(unsigned) = glfn("glCreateShader");
    void (*ss)(unsigned, int, const char *const *, const int *) = glfn("glShaderSource");
    void (*cc)(unsigned) = glfn("glCompileShader");
    void (*gi)(unsigned, unsigned, int *) = glfn("glGetShaderiv");
    void (*gl)(unsigned, int, int *, char *) = glfn("glGetShaderInfoLog");
    fprintf(stderr, "[sl][selftest] fn: create=%p src=%p comp=%p getiv=%p getlog=%p\n", (void *)cs, (void *)ss, (void *)cc, (void *)gi, (void *)gl); fflush(NULL);
    if (cs && ss && cc && gi && gl) {
        static const char *vs = "attribute vec4 p; void main(){gl_Position=p;}";
        static const char *fs = "precision mediump float; void main(){gl_FragColor=vec4(1.0);}";
        for (int k = 0; k < 2; k++) {
            unsigned sh = cs(k ? 0x8B30u : 0x8B31u); const char *src = k ? fs : vs; int st = -1, ln = 0; char log[512] = "";
            ss(sh, 1, &src, NULL); cc(sh); gi(sh, 0x8B81u, &st); gl(sh, 511, &ln, log);
            fprintf(stderr, "[sl][selftest] shader %s: compile_status=%d err=0x%x log='%s'\n", k ? "fragment" : "vertex", st, glGetError(), log); fflush(NULL);
        }
    }
    static const float tri[12] = { -0.5f,-0.5f,0,1,  0.5f,-0.5f,0,1,  0,0.5f,0,1 };
    static const float nrm[9] = { 0,0,1, 0,0,1, 0,0,1 };
    static const float tc[12] = { 0,0,0,1, 1,0,0,1, 0.5f,1,0,1 };
    glMatrixMode(GL_PROJECTION); glLoadIdentity(); glMatrixMode(GL_MODELVIEW); glLoadIdentity();
    glDisable(GL_DEPTH_TEST); glDisable(GL_CULL_FACE); glDisable(GL_BLEND);
    glEnableClientState(GL_VERTEX_ARRAY); glVertexPointer(4, GL_FLOAT, 0, tri);
    for (int t = 0; t < 5; t++) {
        static const char *nm[5] = { "polos", "lighting", "tekstur", "lighting+tekstur", "tekstur+COMBINE" };
        fprintf(stderr, "[sl][selftest] draw %d (%s) mulai...\n", t, nm[t]); fflush(NULL);
        if (t == 1 || t == 3) { glEnable(GL_LIGHTING); glEnable(GL_LIGHT0); glEnableClientState(GL_NORMAL_ARRAY); glNormalPointer(GL_FLOAT, 0, nrm); }
        else { glDisable(GL_LIGHTING); glDisableClientState(GL_NORMAL_ARRAY); }
        if (t >= 2) {
            if (p_glActiveTexture) p_glActiveTexture(GL_TEXTURE0);
            glEnable(GL_TEXTURE_2D); glBindTexture(GL_TEXTURE_2D, g_white);
            if (p_glClientActiveTexture) p_glClientActiveTexture(GL_TEXTURE0);
            glEnableClientState(GL_TEXTURE_COORD_ARRAY); glTexCoordPointer(4, GL_FLOAT, 0, tc);
            glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, t == 4 ? (int)GL_COMBINE : (int)GL_MODULATE);
            if (t == 4) { glTexEnvi(GL_TEXTURE_ENV, GL_COMBINE_RGB, GL_MODULATE); glTexEnvi(GL_TEXTURE_ENV, GL_SOURCE0_RGB, GL_TEXTURE); glTexEnvi(GL_TEXTURE_ENV, GL_SOURCE1_RGB, GL_PRIMARY_COLOR);
                          glTexEnvi(GL_TEXTURE_ENV, GL_OPERAND0_RGB, GL_SRC_COLOR); glTexEnvi(GL_TEXTURE_ENV, GL_OPERAND1_RGB, GL_SRC_COLOR);
                          glTexEnvi(GL_TEXTURE_ENV, GL_COMBINE_ALPHA, GL_REPLACE); glTexEnvi(GL_TEXTURE_ENV, GL_SOURCE0_ALPHA, GL_TEXTURE); glTexEnvi(GL_TEXTURE_ENV, GL_OPERAND0_ALPHA, GL_SRC_ALPHA); }
        } else { glDisable(GL_TEXTURE_2D); glDisableClientState(GL_TEXTURE_COORD_ARRAY); }
        glColor4f(1, 0, 0, 1);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        fprintf(stderr, "[sl][selftest] draw %d selesai err=0x%x\n", t, glGetError()); fflush(NULL);
    }
    glDisable(GL_LIGHTING); glDisable(GL_TEXTURE_2D); glDisableClientState(GL_NORMAL_ARRAY); glDisableClientState(GL_TEXTURE_COORD_ARRAY);
    glDisableClientState(GL_VERTEX_ARRAY);
    fprintf(stderr, "[sl][selftest] selesai, lanjut normal\n"); fflush(NULL);
}
static void be_create_device(U w, U h, U depth) {
    (void)depth;
    ensure_sdl_window();
    g_bw = w ? w : 640; g_bh = h ? h : 480; g_win_w = (int)g_bw; g_win_h = (int)g_bh;
    if (g_cx >= 0) { g_cx = g_win_w / 2; g_cy = g_win_h / 2; }
    calc_letterbox(); be_init_gl();
    if (getenv("SL_GLTEST")) gl_selftest();
    glClearColor(0, 0, 0, 1); glClearDepth(1.0); glClearStencil(0);
    glDepthMask(1); glColorMask(1, 1, 1, 1); glStencilMask(0xFFFFFFFFu);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
    inval_all();
    fprintf(stderr, "[sl][d3d8-gl] device %ux%u -> layar %dx%d skala=%.3f offset=%d,%d\n", g_bw, g_bh, g_scr_w, g_scr_h, g_sc, g_ox, g_oy);
}
static void be_reset(U w, U h) {
    if (!g_glready) return;
    g_bw = w ? w : g_bw; g_bh = h ? h : g_bh; g_win_w = (int)g_bw; g_win_h = (int)g_bh;
    calc_letterbox(); be_set_rt(NULL); inval_all();
}

static void input_pump(void) {
    if (!g_win) return;
    SDL_Event e;
    while (SDL_PollEvent(&e)) if (e.type == SDL_QUIT) _exit(0);
    if (!g_pad) {
        for (int i = 0; i < SDL_NumJoysticks() && !g_pad; i++)
            if (SDL_IsGameController(i)) g_pad = SDL_GameControllerOpen(i);
        if (g_pad) fprintf(stderr, "[sl] gamepad: %s\n", SDL_GameControllerName(g_pad));
    }
    static U last; U now = ms_now(); U dt = now - last;
    if (g_cx < 0) { g_cx = g_win_w / 2; g_cy = g_win_h / 2; last = now; post(0x6, 1, 0); post(0x7, 0, 0); return; }
    if (!g_pad || dt < 8) return;
    last = now; if (dt > 50) dt = 50;
#define BTN(b) SDL_GameControllerGetButton(g_pad, SDL_CONTROLLER_BUTTON_##b)
    if (BTN(BACK) && BTN(START)) { fprintf(stderr, "[sl] SELECT+START: keluar\n"); fflush(NULL); _exit(0); }
    float ax = SDL_GameControllerGetAxis(g_pad, SDL_CONTROLLER_AXIS_LEFTX) / 32767.0f;
    float ay = SDL_GameControllerGetAxis(g_pad, SDL_CONTROLLER_AXIS_LEFTY) / 32767.0f;
    if (ax > -0.18f && ax < 0.18f) ax = 0;
    if (ay > -0.18f && ay < 0.18f) ay = 0;
    ax *= ax < 0 ? -ax : ax; ay *= ay < 0 ? -ay : ay;
    if (BTN(DPAD_LEFT)) ax = -0.6f;
    if (BTN(DPAD_RIGHT)) ax = 0.6f;
    if (BTN(DPAD_UP)) ay = -0.6f;
    if (BTN(DPAD_DOWN)) ay = 0.6f;
    if (ax != 0 || ay != 0) {
        float speed = g_win_w * 1.1f / 1000.0f * dt;
        g_cx += ax * speed; g_cy += ay * speed;
        if (g_cx < 0) g_cx = 0;
        if (g_cy < 0) g_cy = 0;
        if (g_cx > g_win_w - 1) g_cx = g_win_w - 1;
        if (g_cy > g_win_h - 1) g_cy = g_win_h - 1;
        post(0x200, mouse_wp(), mouse_lp());
    }
    static int prev[6];
    int cur[6] = { BTN(A), BTN(B), BTN(X), BTN(Y), BTN(START), BTN(BACK) };
    for (int i = 0; i < 6; i++) {
        if (cur[i] == prev[i]) continue;
        prev[i] = cur[i]; int d = cur[i];
        if (i < 2) {
            set_key(i + 1, d);
            post((i ? 0x204 : 0x201) + (d ? 0 : 1), mouse_wp(), mouse_lp());
        } else if (i == 2) {
            if (d) for (const char *p = "PLAYER"; *p; p++) { key_event(*p, *p, 1); key_event(*p, 0, 0); }
        } else if (i == 3) key_event(8, 8, d);
        else if (i == 4) key_event(13, 13, d);
        else key_event(27, 27, d);
    }
#undef BTN
}
#endif /* CAN_EXEC */

/* ---- USER32 ---- */
static U WINAPI w_LoadIconA(U hinst, const char *name) { (void)hinst;(void)name; return 1; }
static U WINAPI w_LoadCursorA(U hinst, const char *name) { (void)hinst;(void)name; return 1; }
#ifdef CAN_EXEC
static U WINAPI w_CreateWindowExA(U exs, const char *cls, const char *name, U style,
                                   I x, I y, I w, I h, U parent, U menu, U hinst, void *param) {
    TR("CreateWindowExA(%dx%d)\n", w, h);
    (void)exs;(void)cls;(void)name;(void)style;(void)x;(void)y;(void)parent;(void)menu;(void)hinst;(void)param;
    if (w > 0 && h > 0) { g_win_w = w; g_win_h = h; }
    ensure_sdl_window();
    return g_fake_hwnd;
}
static U WINAPI w_SetWindowPos(U hwnd, U after, I x, I y, I w, I h, U fl) {
    (void)hwnd;(void)after;(void)x;(void)y;(void)fl; if (w > 0 && h > 0) { g_win_w = w; g_win_h = h; } return 1; }
static U WINAPI w_InvalidateRect(U hwnd, const void *r, U erase) { (void)hwnd;(void)r;(void)erase; return 1; }
static U WINAPI w_SetForegroundWindow(U hwnd) { (void)hwnd; if (g_win) SDL_RaiseWindow(g_win); return 1; }
static U WINAPI w_ShowWindow(U hwnd, I cmd) { (void)hwnd;(void)cmd; if (g_win) SDL_ShowWindow(g_win); return 1; }
static U WINAPI w_GetDC(U hwnd) { (void)hwnd; TR("GetDC\n"); ensure_sdl_window(); return g_fake_hdc; }
static U WINAPI w_UpdateWindow(U hwnd) { (void)hwnd; return 1; }
static U WINAPI w_ShowCursor(I show) { static int vis = 1; if (show >= 0) { SDL_ShowCursor(show ? 1 : 0); vis = show ? 1 : 0; } return vis; }
static U WINAPI w_SetCursor(U hcursor) { (void)hcursor; return 1; }
static U WINAPI w_SetCursorPos(I x, I y) { g_cx = x; g_cy = y; return 1; }
static U WINAPI w_GetCursorPos(I *pt) { input_pump(); if (pt) { pt[0] = g_cx < 0 ? 0 : (I)g_cx; pt[1] = g_cy < 0 ? 0 : (I)g_cy; } return 1; }
static U WINAPI w_ScreenToClient(U hwnd, I *pt) { (void)hwnd; return 1; } /* window selalu fullscreen di posisi 0,0: tidak ada perubahan koordinat */
static U WINAPI w_GetClientRect(U hwnd, U *r) { (void)hwnd; if (r) { r[0] = 0; r[1] = 0; r[2] = (U)g_win_w; r[3] = (U)g_win_h; } return 1; }
static U WINAPI w_GetSystemMetrics(I idx) {
    TR("GetSystemMetrics(%d)\n", idx);
    SDL_DisplayMode dm; if (SDL_GetDesktopDisplayMode(0, &dm) != 0) return idx == 0 ? 640 : 480;
    return idx == 0 ? dm.w : idx == 1 ? dm.h : 0;
}
static U WINAPI w_PostQuitMessage(I code) { (void)code; _exit(0); }
static U WINAPI w_UnregisterClassA(const char *cls, U hinst) { (void)cls;(void)hinst; return 1; }
static U WINAPI w_RegisterClassExA(const U *wc) {
    if (wc) g_wndproc = (WndProc)(uintptr_t)wc[2];
    TR("RegisterClassExA wndproc=%p\n", (void *)(uintptr_t)(wc ? wc[2] : 0));
    return 1;
}
static I WINAPI w_GetAsyncKeyState(I vk) {
    input_pump(); if (vk < 0 || vk > 255) return 0;
    I r = (g_key[vk] ? (I)0xFFFF8000 : 0) | g_key_hit[vk]; g_key_hit[vk] = 0; return r;
}
static U WINAPI w_TranslateMessage(const void *m) { (void)m; return 0; }
static U WINAPI w_DispatchMessageA(const Msg *m) { return (m && g_wndproc) ? g_wndproc(m->hwnd, m->msg, m->wp, m->lp) : 0; }
static U WINAPI w_SendMessageA(U hwnd, U msg, U wp, U lp) { return (g_wndproc) ? g_wndproc(hwnd, msg, wp, lp) : 0; }
static U WINAPI w_DefWindowProcA(U hwnd, U msg, U wp, U lp) { (void)hwnd;(void)msg;(void)wp;(void)lp; return 0; }
static U WINAPI w_PeekMessageA(Msg *msg, U hwnd, U lo, U hi, U rm) {
    (void)hwnd; input_pump();
    if (g_qh == g_qt || !msg) return 0;
    Msg *m = &g_q[g_qh % 128];
    if ((lo || hi) && (m->msg < lo || m->msg > hi)) return 0;
    *msg = *m; if (rm & 1) g_qh++;
    return 1;
}
static U WINAPI w_GetMessageA(Msg *msg, U hwnd, U lo, U hi) {
    (void)hwnd;
    for (;;) {
        input_pump();
        if (g_qh != g_qt && msg) {
            Msg *m = &g_q[g_qh % 128];
            if (!(lo || hi) || (m->msg >= lo && m->msg <= hi)) { *msg = *m; g_qh++; return 1; }
        }
        usleep(1000);
    }
}
#endif /* CAN_EXEC */

/* ------------------------------------------------------------------ */
/* OpenAL32.dll + vorbisfile.dll: DITERUSKAN ke lib native via dlopen.    */
/*                                                                          */
/* Game ini pakai OpenAL (bukan fmod/DirectSound) utk audio + libvorbis-   */
/* file utk decode OGG. Linux (termasuk ARM/box86 di muOS) biasanya sudah  */
/* punya openal-soft + libvorbisfile native - signature fungsi ini         */
/* identik dgn Windows (cdecl C API standar), jadi TIDAK perlu translasi   */
/* logic, cukup teruskan pointer fungsi asli. Dimuat lewat dlopen supaya   */
/* build tidak gagal kalau versi dev lib belum terpasang saat compile      */
/* (baru gagal saat runtime kalau benar2 dipanggil & lib tidak ada).       */
/* ------------------------------------------------------------------ */
#ifdef CAN_EXEC
static void *g_al_h, *g_alc_h, *g_vorbis_h;
static void *al_sym(const char *n) {
    if (!g_al_h) { g_al_h = dlopen("libopenal.so.1", RTLD_NOW | RTLD_GLOBAL); if (!g_al_h) g_al_h = dlopen("libopenal.so", RTLD_NOW | RTLD_GLOBAL); }
    void *f = g_al_h ? dlsym(g_al_h, n) : NULL;
    if (!f) fprintf(stderr, "[sl] simbol OpenAL tidak ada: %s (libopenal terpasang?)\n", n);
    return f;
}
static void *vorbis_sym(const char *n) {
    if (!g_vorbis_h) { g_vorbis_h = dlopen("libvorbisfile.so.3", RTLD_NOW | RTLD_GLOBAL); if (!g_vorbis_h) g_vorbis_h = dlopen("libvorbisfile.so", RTLD_NOW | RTLD_GLOBAL); }
    void *f = g_vorbis_h ? dlsym(g_vorbis_h, n) : NULL;
    if (!f) fprintf(stderr, "[sl] simbol vorbisfile tidak ada: %s (libvorbisfile terpasang?)\n", n);
    return f;
}

/* ---- OpenAL32: passthrough cdecl murni, signature identik Win/Linux ----
   v2: WAJIB CDECL_ (bukan WINAPI). OpenAL32.dll & vorbisfile.dll memakai cdecl;
   kalau shim-nya stdcall, argumen dibuang dua kali -> ESP bergeser -> `ret` ke
   alamat sampah (crash eip=f967874c di log v1, tepat saat init audio). */
static void CDECL_ w_alGenSources(I n, U *ids) { typedef void (*F)(I,U*); static F f; if(!f) f=(F)al_sym("alGenSources"); if(f) f(n,ids); }
static void CDECL_ w_alDeleteSources(I n, const U *ids) { typedef void (*F)(I,const U*); static F f; if(!f) f=(F)al_sym("alDeleteSources"); if(f) f(n,ids); }
static U    CDECL_ w_alIsSource(U id) { typedef U (*F)(U); static F f; if(!f) f=(F)al_sym("alIsSource"); return f?f(id):0; }
static void CDECL_ w_alSourcei(U src, I param, I val) { typedef void (*F)(U,I,I); static F f; if(!f) f=(F)al_sym("alSourcei"); if(f) f(src,param,val); }
static void CDECL_ w_alSourcef(U src, I param, float val) { typedef void (*F)(U,I,float); static F f; if(!f) f=(F)al_sym("alSourcef"); if(f) f(src,param,val); }
static void CDECL_ w_alSourcefv(U src, I param, const float *val) { typedef void (*F)(U,I,const float*); static F f; if(!f) f=(F)al_sym("alSourcefv"); if(f) f(src,param,val); }
static void CDECL_ w_alGetSourcei(U src, I param, I *val) { typedef void (*F)(U,I,I*); static F f; if(!f) f=(F)al_sym("alGetSourcei"); if(f) f(src,param,val); else if(val) *val=0; }
static void CDECL_ w_alSourcePlay(U src) { typedef void (*F)(U); static F f; if(!f) f=(F)al_sym("alSourcePlay"); if(f) f(src); }
static void CDECL_ w_alSourceStop(U src) { typedef void (*F)(U); static F f; if(!f) f=(F)al_sym("alSourceStop"); if(f) f(src); }
static void CDECL_ w_alSourceQueueBuffers(U src, I n, const U *bufs) { typedef void (*F)(U,I,const U*); static F f; if(!f) f=(F)al_sym("alSourceQueueBuffers"); if(f) f(src,n,bufs); }
static void CDECL_ w_alSourceUnqueueBuffers(U src, I n, U *bufs) { typedef void (*F)(U,I,U*); static F f; if(!f) f=(F)al_sym("alSourceUnqueueBuffers"); if(f) f(src,n,bufs); }
static void CDECL_ w_alGenBuffers(I n, U *ids) { typedef void (*F)(I,U*); static F f; if(!f) f=(F)al_sym("alGenBuffers"); if(f) f(n,ids); }
static void CDECL_ w_alDeleteBuffers(I n, const U *ids) { typedef void (*F)(I,const U*); static F f; if(!f) f=(F)al_sym("alDeleteBuffers"); if(f) f(n,ids); }
static void CDECL_ w_alBufferData(U buf, I format, const void *data, I size, I freq) {
    typedef void (*F)(U,I,const void*,I,I); static F f; if(!f) f=(F)al_sym("alBufferData"); if(f) f(buf,format,data,size,freq);
}
static void CDECL_ w_alListenerf(I param, float val) { typedef void (*F)(I,float); static F f; if(!f) f=(F)al_sym("alListenerf"); if(f) f(param,val); }
static void CDECL_ w_alListenerfv(I param, const float *val) { typedef void (*F)(I,const float*); static F f; if(!f) f=(F)al_sym("alListenerfv"); if(f) f(param,val); }

static void *CDECL_ w_alcOpenDevice(const char *name) {
    typedef void *(*F)(const char *); static F f;
    if (!g_alc_h) { g_alc_h = dlopen("libopenal.so.1", RTLD_NOW | RTLD_GLOBAL); if (!g_alc_h) g_alc_h = dlopen("libopenal.so", RTLD_NOW | RTLD_GLOBAL); }
    if (!f) f = g_alc_h ? (F)dlsym(g_alc_h, "alcOpenDevice") : NULL;
    return f ? f(name) : NULL;
}
static U CDECL_ w_alcCloseDevice(void *dev) { typedef U (*F)(void *); static F f; if (!f) f = (F)al_sym("alcCloseDevice"); return f ? f(dev) : 0; }
static void *CDECL_ w_alcCreateContext(void *dev, const I *attrlist) {
    typedef void *(*F)(void *, const I *); static F f; if (!f) f = (F)al_sym("alcCreateContext"); return f ? f(dev, attrlist) : NULL;
}
static U CDECL_ w_alcMakeContextCurrent(void *ctx) { typedef U (*F)(void *); static F f; if (!f) f = (F)al_sym("alcMakeContextCurrent"); return f ? f(ctx) : 0; }
static void CDECL_ w_alcDestroyContext(void *ctx) { typedef void (*F)(void *); static F f; if (!f) f = (F)al_sym("alcDestroyContext"); if (f) f(ctx); }

/* ---- vorbisfile: ov_open_callbacks, ov_read, ov_pcm_seek/total (int64!), ov_info, ov_comment ---- */
/* ov_callbacks dikirim BY VALUE (4 pointer = 16 byte di stack), bukan pointer. */
typedef struct { void *read_func, *seek_func, *close_func, *tell_func; } OvCallbacks;
/* Buffer OggVorbis_File milik game berukuran versi x86, sedangkan lib yang jalan
   bisa lib ARM native (lewat box86) yang layout/ukurannya bisa berbeda. Jadi
   lib diberi buffer milik loader yang longgar; pointer game hanya jadi kunci.
   Game tidak mengimpor ov_clear, jadi buffer dipakai ulang per pointer. */
#define OV_SLOTS 128
static struct { void *guest, *host; } g_ov[OV_SLOTS];
static pthread_mutex_t g_ov_m = PTHREAD_MUTEX_INITIALIZER;
static void *ov_host(void *guest, int create) {
    void *h = NULL; int freei = -1;
    pthread_mutex_lock(&g_ov_m);
    for (int i = 0; i < OV_SLOTS; i++) {
        if (g_ov[i].guest == guest) { h = g_ov[i].host; break; }
        if (!g_ov[i].guest && freei < 0) freei = i;
    }
    if (!h && create && freei >= 0) { h = calloc(1, 4096); if (h) { g_ov[freei].guest = guest; g_ov[freei].host = h; } }
    pthread_mutex_unlock(&g_ov_m);
    return h;
}
static I CDECL_ w_ov_open_callbacks(void *datasource, void *vf, const char *initial, long ibytes, OvCallbacks cb) {
    typedef I (*F)(void*, void*, const char*, long, OvCallbacks); static F f;
    if (!f) f = (F)vorbis_sym("ov_open_callbacks");
    void *h = ov_host(vf, 1);
    I r = (f && h) ? f(datasource, h, initial, ibytes, cb) : -1;
    TR("ov_open_callbacks(vf=%p) -> %d\n", vf, r);
    return r;
}
static I CDECL_ w_ov_read(void *vf, char *buf, int len, int bigendianp, int word, int sgned, int *bitstream) {
    typedef long (*F)(void*, char*, int, int, int, int, int*); static F f;
    if (!f) f = (F)vorbis_sym("ov_read");
    void *h = ov_host(vf, 0);
    return (f && h) ? (I)f(h, buf, len, bigendianp, word, sgned, bitstream) : 0;
}
static int64_t CDECL_ w_ov_pcm_total(void *vf, int i) {
    typedef int64_t (*F)(void*, int); static F f; if (!f) f = (F)vorbis_sym("ov_pcm_total");
    void *h = ov_host(vf, 0);
    return (f && h) ? f(h, i) : 0;
}
static I CDECL_ w_ov_pcm_seek(void *vf, int64_t pos) {
    typedef int (*F)(void*, int64_t); static F f; if (!f) f = (F)vorbis_sym("ov_pcm_seek");
    void *h = ov_host(vf, 0);
    return (f && h) ? f(h, pos) : -1;
}
static void *CDECL_ w_ov_info(void *vf, int link) {
    typedef void *(*F)(void*, int); static F f; if (!f) f = (F)vorbis_sym("ov_info");
    void *h = ov_host(vf, 0);
    return (f && h) ? f(h, link) : NULL;
}
static void *CDECL_ w_ov_comment(void *vf, int link) {
    typedef void *(*F)(void*, int); static F f; if (!f) f = (F)vorbis_sym("ov_comment");
    void *h = ov_host(vf, 0);
    return (f && h) ? f(h, link) : NULL;
}
#endif /* CAN_EXEC */

static U WINAPI w_MessageBoxA(U hwnd, const char *text, const char *cap, U type); /* forward decl: didefinisikan setelah g_shims */
#define X(n) { #n, (void *)w_##n }
Shim g_shims[] = {
    /* KERNEL32 (semua 86 yang diimpor game.exe, termasuk yg baru) */
    X(RtlUnwind), X(GetLastError), X(TerminateProcess), X(GetCurrentProcess), X(UnhandledExceptionFilter),
    X(SetUnhandledExceptionFilter), X(IsDebuggerPresent), X(RaiseException), X(FindClose), X(FileTimeToSystemTime),
    X(FileTimeToLocalFileTime), X(FindFirstFileA), X(FindNextFileA), X(LCMapStringA), X(LCMapStringW), X(GetCPInfo),
    X(GetProcAddress), X(GetModuleHandleA), X(ExitProcess), X(WriteFile), X(GetStdHandle), X(GetModuleFileNameA),
    X(FreeEnvironmentStringsA), X(GetEnvironmentStrings), X(FreeEnvironmentStringsW), X(GetEnvironmentStringsW),
    X(SetHandleCount), X(GetFileType), X(TlsGetValue), X(TlsAlloc), X(TlsSetValue), X(TlsFree), X(SetLastError),
    X(GetCurrentThreadId), X(HeapDestroy), X(HeapCreate), X(VirtualFree), X(QueryPerformanceCounter), X(GetStartupInfoA),
    X(GetCurrentProcessId), X(GetSystemTimeAsFileTime), X(HeapSize), X(VirtualAlloc), X(HeapReAlloc), X(GetACP),
    X(GetOEMCP), X(IsValidCodePage), X(GetConsoleCP), X(GetConsoleMode), X(FlushFileBuffers), X(ReadFile),
    X(SetFilePointer), X(CloseHandle), X(GetLocaleInfoA), X(GetStringTypeA), X(GetStringTypeW), X(GetUserDefaultLCID),
    X(EnumSystemLocalesA), X(IsValidLocale), X(FreeLibrary), X(LoadLibraryA), X(GetLocaleInfoW), X(GetTimeZoneInformation),
    X(WriteConsoleA), X(GetConsoleOutputCP), X(WriteConsoleW), X(SetStdHandle), X(CreateFileA), X(CreateFileW),
    X(SetEndOfFile), X(CompareStringA), X(CompareStringW), X(SetEnvironmentVariableA), X(GetProcessHeap), X(HeapAlloc),
    X(GetVersionExA), X(HeapFree), X(GetCommandLineA), X(LeaveCriticalSection), X(EnterCriticalSection),
    X(DeleteCriticalSection), X(InitializeCriticalSection), X(Sleep), X(MultiByteToWideChar), X(InterlockedExchange),
    X(InterlockedDecrement), X(InterlockedIncrement), X(GetTickCount), X(IsProcessorFeaturePresent), X(GetFileAttributesA),
    X(WideCharToMultiByte), X(GetLocalTime), X(CreateThread), X(SetThreadPriority), X(WaitForMultipleObjects),
    X(TerminateThread), X(CreateMutexA), X(OutputDebugStringA), X(FormatMessageA), X(LocalFree), X(CreateDirectoryA),
    X(QueryPerformanceFrequency), X(GetCurrentDirectoryA),
    X(SetCurrentDirectoryA), X(GetFileSize), X(CreateFileMappingA), X(MapViewOfFile), X(UnmapViewOfFile), X(Beep),
    /* ADVAPI32 */
    X(RegOpenKeyA), X(RegOpenKeyExA), X(RegQueryValueExA), X(RegCloseKey),
    /* SHFolder */
    X(SHGetFolderPathA), X(SHGetSpecialFolderPathA),
    /* SHELL32 */
    X(SHCreateDirectoryExA), X(ShellExecuteA),
    /* SHLWAPI */
    X(PathFileExistsA), X(PathAppendA),
    /* d3d8 (trace-only) */
    X(Direct3DCreate8),
#ifdef CAN_EXEC
    /* DINPUT8 */
    X(DirectInput8Create),
    /* USER32 */
    X(LoadIconA), X(LoadCursorA), X(GetAsyncKeyState), X(TranslateMessage), X(DispatchMessageA), X(PeekMessageA),
    X(GetMessageA), X(SendMessageA), X(DefWindowProcA), X(SetWindowPos), X(InvalidateRect), X(RegisterClassExA),
    X(CreateWindowExA), X(SetForegroundWindow), X(GetSystemMetrics), X(MessageBoxA), X(ShowCursor), X(SetCursor),
    X(SetCursorPos), X(GetCursorPos), X(ShowWindow), X(UpdateWindow), X(UnregisterClassA), X(PostQuitMessage),
    X(GetDC), X(GetClientRect), X(ScreenToClient),
    /* OpenAL32 */
    X(alSourceUnqueueBuffers), X(alGetSourcei), X(alDeleteSources), X(alIsSource), X(alSourceStop), X(alSourcePlay),
    X(alSourceQueueBuffers), X(alBufferData), X(alGenBuffers), X(alSourcei), X(alSourcefv), X(alGenSources),
    X(alcCloseDevice), X(alcDestroyContext), X(alDeleteBuffers), X(alListenerfv), X(alcMakeContextCurrent),
    X(alcCreateContext), X(alcOpenDevice), X(alListenerf), X(alSourcef),
    /* vorbisfile */
    X(ov_pcm_total), X(ov_comment), X(ov_info), X(ov_read), X(ov_pcm_seek), X(ov_open_callbacks),
#endif
    { NULL, NULL }
};
static U WINAPI w_MessageBoxA(U hwnd, const char *text, const char *cap, U type) {
    (void)hwnd;(void)type; fprintf(stderr, "[sl] MessageBoxA[%s]: %s\n", cap ? cap : "", text ? text : ""); return 1;
}

/* ------------------------------------------------------------------ */
/* TEB / PEB                                                           */
/* ------------------------------------------------------------------ */
#ifdef CAN_EXEC
static int g_fs_entry = -1;
static int set_fs_base(void *base) {
    struct user_desc ud; memset(&ud, 0, sizeof ud);
    ud.entry_number = (unsigned)g_fs_entry; ud.base_addr = (unsigned)(uintptr_t)base; ud.limit = 0xfff;
    ud.seg_32bit = 1; ud.useable = 1;
    if (syscall(SYS_set_thread_area, &ud) != 0) { perror("[sl] set_thread_area"); return -1; }
    g_fs_entry = (int)ud.entry_number;
    unsigned sel = (ud.entry_number << 3) | 3;
    __asm__ volatile("movw %w0, %%fs" :: "r"(sel)); return 0;
}
static void setup_thread_teb(size_t stack_bytes) {
    U *teb = calloc(1, 4096); char probe; uintptr_t top = ((uintptr_t)&probe + 0xfff) & ~(uintptr_t)0xfff;
    teb[0x00 / 4] = 0xFFFFFFFFu;
    teb[0x04 / 4] = (U)top;
    teb[0x08 / 4] = (U)(top - stack_bytes);
    teb[0x18 / 4] = (U)(uintptr_t)teb;
    teb[0x20 / 4] = (U)getpid(); teb[0x24 / 4] = (U)syscall(SYS_gettid);
    teb[0x2c / 4] = (U)(uintptr_t)(teb + 0x700 / 4);
    teb[0x30 / 4] = (U)(uintptr_t)g_peb;
    if (set_fs_base(teb) != 0) { fprintf(stderr, "[sl] gagal set FS\n"); _exit(97); }
}
static U g_entry_lo, g_entry_hi; /* batas .text diisi saat load_pe, dipakai segv_handler utk dump kode */
static void segv_handler(int sig, siginfo_t *si, void *ctx) {
    ucontext_t *uc = ctx;
    static int n_seh;
    fprintf(stderr, "[sl] SIGSEGV addr=%p eip=%08x esp=%08x eax=%08x\n", si->si_addr,
            (unsigned)uc->uc_mcontext.gregs[REG_EIP], (unsigned)uc->uc_mcontext.gregs[REG_ESP], (unsigned)uc->uc_mcontext.gregs[REG_EAX]);
    greg_t *r = uc->uc_mcontext.gregs;
    fprintf(stderr, "[sl] ebx=%08x ecx=%08x edx=%08x esi=%08x edi=%08x ebp=%08x\n",
            (unsigned)r[REG_EBX], (unsigned)r[REG_ECX], (unsigned)r[REG_EDX],
            (unsigned)r[REG_ESI], (unsigned)r[REG_EDI], (unsigned)r[REG_EBP]);
    U eip = (U)r[REG_EIP];
    if (g_entry_lo && eip >= g_entry_lo && eip < g_entry_hi) {
        const uint8_t *c = (const uint8_t *)(uintptr_t)(eip - 64);
        fprintf(stderr, "[sl] kode eip-64..eip+31:");
        for (int i = 0; i < 96; i++) fprintf(stderr, "%s%02x", i % 16 ? " " : "\n[sl]   ", c[i]);
        fprintf(stderr, "\n");
    }
    const U *sp = (const U *)(uintptr_t)r[REG_ESP];
    for (int i = 0; i < 64; i++) {
        if (i < 8) fprintf(stderr, "[sl] [esp+%03x] = %08x\n", i * 4, sp[i]);
        else if (g_entry_lo && sp[i] >= g_entry_lo && sp[i] < g_entry_hi) fprintf(stderr, "[sl] [esp+%03x] = %08x (.text)\n", i * 4, sp[i]);
    }
    if (sig == SIGSEGV && g_entry_lo && eip >= g_entry_lo && eip < g_entry_hi && n_seh++ < 32) {
        seh_redirect(r, (U)(uintptr_t)si->si_addr); return;
    }
    _exit(139);
}
#endif

/* ------------------------------------------------------------------ */
/* PE loader - IDENTIK dgn loader Luxor (generik, tidak bergantung exe)  */
/* ------------------------------------------------------------------ */
#pragma pack(push, 1)
typedef struct { uint16_t magic; uint8_t pad[58]; uint32_t lfanew; } DosHdr;
typedef struct { uint32_t sig; uint16_t machine, nsec; uint32_t ts, symptr, nsym; uint16_t optsize, chars; } CoffHdr;
typedef struct { uint16_t magic; uint8_t lmaj, lmin; uint32_t szcode, szinit, szuninit, entry, basecode, basedata, imagebase,
                 secalign, filealign; uint16_t osmaj, osmin, imaj, imin, ssmaj, ssmin; uint32_t win32ver, sizeimage, sizehdrs, csum;
                 uint16_t subsys, dllchars; uint32_t stkres, stkcom, heapres, heapcom, ldrflags, ndirs; uint32_t dir[16][2]; } OptHdr;
typedef struct { char name[8]; uint32_t vsize, vaddr, rawsize, rawptr, reloc, line; uint16_t nreloc, nline; uint32_t chars; } SecHdr;
typedef struct { uint32_t oft, ts, fwd, name, ft; } ImpDesc;
#pragma pack(pop)

static void missing_handler(const char *name) {
    fprintf(stderr, "\n[sl] IMPORT BELUM ADA SHIM dipanggil: %s\n", name); fflush(NULL); _exit(99);
}
static uint8_t *g_stub_area; static size_t g_stub_used;
static U make_missing_stub(const char *label) {
#ifdef CAN_EXEC
    if (!g_stub_area) {
        g_stub_area = mmap(NULL, 1 << 16, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (g_stub_area == MAP_FAILED) { perror("mmap stub"); exit(1); }
    }
    uint8_t *s = g_stub_area + g_stub_used; g_stub_used += 16;
    char *copy = strdup(label); U lab = (U)(uintptr_t)copy; U rel = (U)((uintptr_t)missing_handler - ((uintptr_t)s + 10));
    s[0] = 0x68; memcpy(s + 1, &lab, 4); s[5] = 0xE8; memcpy(s + 6, &rel, 4);
    return (U)(uintptr_t)s;
#else
    (void)label; return 0;
#endif
}

static uint8_t *g_mem; static size_t g_filesize;
static U load_pe(const char *path) {
    FILE *f = fopen(path, "rb"); if (!f) { perror(path); exit(1); }
    fseek(f, 0, SEEK_END); g_filesize = (size_t)ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *buf = malloc(g_filesize); if (fread(buf, 1, g_filesize, f) != g_filesize) { fprintf(stderr, "baca gagal\n"); exit(1); } fclose(f);
    DosHdr *dos = (DosHdr *)buf; if (dos->magic != 0x5A4D) { fprintf(stderr, "bukan MZ\n"); exit(1); }
    CoffHdr *coff = (CoffHdr *)(buf + dos->lfanew); if (coff->sig != 0x4550 || coff->machine != 0x14c) { fprintf(stderr, "bukan PE32 x86\n"); exit(1); }
    OptHdr *opt = (OptHdr *)(coff + 1); if (opt->magic != 0x10b) { fprintf(stderr, "bukan PE32\n"); exit(1); }
    SecHdr *sec = (SecHdr *)((uint8_t *)opt + coff->optsize);
    g_image_base = opt->imagebase;
    g_mem = mmap((void *)(uintptr_t)opt->imagebase, opt->sizeimage, PROT_READ | PROT_WRITE | PROT_EXEC,
                 MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (g_mem == MAP_FAILED || (uintptr_t)g_mem != opt->imagebase) {
        fprintf(stderr, "tidak bisa memetakan image di 0x%x (%s). Link loader di base lain.\n", opt->imagebase, strerror(errno)); exit(1);
    }
    memcpy(g_mem, buf, opt->sizehdrs);
    for (int i = 0; i < coff->nsec; i++) {
        size_t n = sec[i].rawsize; if (sec[i].vsize && sec[i].vsize < n) n = sec[i].vsize;
        if (sec[i].rawptr + n > g_filesize) n = g_filesize - sec[i].rawptr;
        memcpy(g_mem + sec[i].vaddr, buf + sec[i].rawptr, n);
        TR("section %-8.8s va=%08x size=%08x\n", sec[i].name, opt->imagebase + sec[i].vaddr, sec[i].vsize);
        /* v20: catat batas .text (section executable pertama) utk dump kode SIGSEGV */
#ifdef CAN_EXEC
        if ((sec[i].chars & 0x20000000u) && !g_entry_lo) { g_entry_lo = opt->imagebase + sec[i].vaddr; g_entry_hi = g_entry_lo + sec[i].vsize; }
#endif
    }
    if (opt->dir[5][0]) fprintf(stderr, "[sl] peringatan: ada base relocation tapi image dipetakan di base aslinya\n");
    if (opt->dir[9][0]) fprintf(stderr, "[sl] peringatan: ada TLS directory (belum didukung)\n");

    int tot_ok = 0, tot_miss = 0;
    ImpDesc *imp = (ImpDesc *)(g_mem + opt->dir[1][0]);
    for (; imp->name; imp++) {
        const char *dll = (const char *)(g_mem + imp->name);
        U *oft = (U *)(g_mem + (imp->oft ? imp->oft : imp->ft)); U *ft = (U *)(g_mem + imp->ft);
        int ok = 0, miss = 0;
        for (; *oft; oft++, ft++) {
            char label[160]; void *fn = NULL;
            if (*oft & 0x80000000u) snprintf(label, sizeof label, "%s!#%u", dll, *oft & 0xFFFF);
            else {
                const char *nm = (const char *)(g_mem + *oft + 2);
                snprintf(label, sizeof label, "%s!%s", dll, nm); fn = shim_lookup(nm);
                if (fn && getenv("SL_CALLTRACE")) fn = make_call_trace(nm, fn);
            }
            if (fn) ok++; else { miss++; fprintf(stderr, "  [kosong] %s\n", label); }
#ifdef CAN_EXEC
            *ft = fn ? (U)(uintptr_t)fn : make_missing_stub(label);
#endif
        }
        fprintf(stderr, "[sl] %-14s shim=%3d  kosong=%3d\n", dll, ok, miss);
        tot_ok += ok; tot_miss += miss;
    }
    U entry_va = opt->imagebase + opt->entry;
    fprintf(stderr, "[sl] total import: shim=%d kosong=%d, entry=0x%08x\n", tot_ok, tot_miss, entry_va);
    free(buf);
    return entry_va;
}

int main(int argc, char **argv) {
    int i = 1; const char *root = NULL; int dry = 0;
    if (getenv("LL_TRACE")) g_trace = 1;
    for (; i < argc && !strncmp(argv[i], "--", 2); i++) {
        if (!strcmp(argv[i], "--trace")) g_trace = 1;
        else if (!strcmp(argv[i], "--dry")) dry = 1;
        else if (!strcmp(argv[i], "--root") && i + 1 < argc) root = argv[++i];
        else { fprintf(stderr, "opsi tidak dikenal: %s\n", argv[i]); return 2; }
    }
    if (i >= argc) { fprintf(stderr, "pakai: %s [--trace] [--dry] [--root DIR] game.exe [argumen game...]\n", argv[0]); return 2; }
    const char *exe = argv[i++];
    char exe_copy[PATH_MAX]; snprintf(exe_copy, sizeof exe_copy, "%s", exe);
    snprintf(g_exe_base, sizeof g_exe_base, "%s", basename(exe_copy));
    if (root) snprintf(g_root, sizeof g_root, "%s", root);
    else { snprintf(exe_copy, sizeof exe_copy, "%s", exe); snprintf(g_root, sizeof g_root, "%s", dirname(exe_copy)); }
    { char rp[PATH_MAX]; if (realpath(g_root, rp)) snprintf(g_root, sizeof g_root, "%s", rp); }
    char exe_abs[PATH_MAX];
    if (realpath(exe, exe_abs)) exe = exe_abs;
    else snprintf(exe_abs, sizeof exe_abs, "%s/%s", g_root, g_exe_base), exe = exe_abs;
    if (chdir(g_root)) perror("chdir root");
    int n = snprintf(g_cmdline, sizeof g_cmdline, "\"C:\\%s\"", g_exe_base);
    for (; i < argc; i++) n += snprintf(g_cmdline + n, sizeof g_cmdline - n, " %s", argv[i]);
    fprintf(stderr, "[sl] root=%s cmdline=%s\n", g_root, g_cmdline);

    g_h[1] = (Hd){ H_FD, 0, NULL, 0 }; g_h[2] = (Hd){ H_FD, 1, NULL, 0 }; g_h[3] = (Hd){ H_FD, 2, NULL, 0 };

    U entry = load_pe(exe);
#ifdef CAN_EXEC
    if (dry) return 0;
    g_peb = calloc(1, 4096); U *peb = g_peb;
    peb[0x08 / 4] = g_image_base;
    peb[0xA4 / 4] = 5; peb[0xA8 / 4] = 1; ((uint16_t *)peb)[0xAC / 2] = 2600; peb[0xB0 / 4] = 2;
    setup_thread_teb(7u << 20);
    struct sigaction sa; memset(&sa, 0, sizeof sa); sa.sa_sigaction = segv_handler; sa.sa_flags = SA_SIGINFO;
    sigaction(SIGSEGV, &sa, NULL); sigaction(SIGILL, &sa, NULL); sigaction(SIGBUS, &sa, NULL);
    fprintf(stderr, "[sl] lompat ke entry 0x%08x\n", entry);
    int rc = ((int (WINAPI *)(void))(uintptr_t)entry)();
    fprintf(stderr, "[sl] entry kembali, rc=%d\n", rc);
    return rc;
#else
    (void)entry; (void)dry;
    fprintf(stderr, "[sl] build dry-run: kode tidak dijalankan.\n");
    return 0;
#endif
}

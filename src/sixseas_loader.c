/*
 * sixseas_loader.c - loader PE32 (x86) untuk "Secrets Of Six Seas" game.exe,
 * tanpa Wine. Turunan dari luxor_loader.c v20 (test-luxor-loader-v20.yml),
 * memakai ULANG kerangka yang sudah terbukti jalan untuk Luxor3.exe: PE
 * mapper, resolusi IAT generik lewat tabel shim, KERNEL32 lengkap, SEH x86
 * manual, TEB/PEB minimal, gamepad->mouse/keyboard, window SDL2+GLES2.
 *
 * BEDA UTAMA dari Luxor3.exe (lihat analisis import table game.exe):
 *   - Grafis: game ini TIDAK punya import OPENGL32 sama sekali. Satu-satunya
 *     backend render adalah Direct3D8 (Direct3DCreate8). Tidak ada fallback
 *     OpenGL seperti di Luxor3.
 *     => Direct3D8 fixed-function diterjemahkan LANGSUNG ke OpenGL ES 2.0
 *        (penanda: SIXSEAS_V4_GLES2). Belum ada: vertex/pixel shader, fog,
 *        stencil test. Tekstur DXT1/3/5 didekode di CPU.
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
 * v4: renderer D3D8 -> OpenGL ES 2.0 langsung (tanpa gl4es/libeglshim), menggantikan
 *     backend gl4es v3 yang hanya menampilkan warna Clear di device.
 * v2: shim OpenAL32/vorbisfile jadi cdecl (v1 salah stdcall -> crash saat init
 * audio), ov_callbacks by value, OggVorbis_File bayangan, log D3D8 ringkas,
 * Present diberi pacing + input, offset Buffer Lock / RECT LockRect dihormati.
 *
 * Mode -DDRYRUN (atau build non-i386): hanya memetakan, parse import, lapor
 * fungsi mana yang sudah/belum ada shim-nya. Tidak menjalankan kode.
 *
 * Target device: Anbernic RG40xxV (ARM, muOS), via box86 (loader x86 ini
 * jalan di bawah box86; panggilan GLES2 diteruskan box86 ke SDL2/Mali native.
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
#define ALIGN_ __attribute__((force_align_arg_pointer))
#else
#define CDECL_
#define ALIGN_
#endif
#if defined(CAN_EXEC) || defined(D3D_HOSTTEST)
#define D3D_RENDER 1
#endif

typedef struct ComTrace {
    void **lpVtbl;                 /* WAJIB field pertama: COM = [this] -> vtable */
    void *vtbl[D3D_MAXMETHODS];    /* vtable inline, dipakai stub DInput8 */
    const char **names;
    int refcount;
    int kind; U w, h, len; void *mem;   /* dipakai objek D3D8 (tekstur/surface/buffer) */
    void *parent; U fmt, usage, pool;   /* surface -> tekstur induknya; format/usage/pool */
    void *level[12];                    /* tekstur: surface per mip level (dibuat sekali) */
    U gen, levels, index;               /* generasi objek (daur ulang), jumlah mip */
    U gltex, glbuf, fbo, rbo, smp; int dirty, mipped;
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
static U g_frame, g_calls[K_COUNT][D3D_MAXMETHODS];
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

/* ---------------- objek + dispatcher + renderer GLES2 ---------------- */
typedef struct { int kind, slot; const char *name; } TCtx;
static void **vt_get(int kind);
static ComTrace *g_d3d_obj, *g_dev_obj;
static ComTrace *g_free_obj;                 /* struct objek didaur ulang (tidak di-free) */

static ComTrace *tobj_new(int kind, U w, U h, U len) {
    ComTrace *c = g_free_obj; U gen = 0;
    if (c) { g_free_obj = c->parent; gen = c->gen; memset(c, 0, sizeof *c); } else c = calloc(1, sizeof *c);
    c->gen = gen + 1; c->lpVtbl = vt_get(kind); c->kind = kind; c->refcount = 1; c->w = w; c->h = h; c->len = len;
    return c;
}
static ComTrace *out_obj(U p, int kind, U w, U h, U len) {
    static int n_log;
    if (!p) return NULL;
    if (n_log++ < 60) fprintf(stderr, "[sl][d3d8-trace]   alokasi objek %s %ux%u len=%u\n", kind_name[kind], w, h, len);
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
#define FMT_DXT1 0x31545844u
static int fmt_is_dxt(U f) { return f == FMT_DXT1 || (f >= 0x32545844u && f <= 0x35545844u); }
static U fmt_pitch(U f, U w) {          /* pitch baris (untuk DXT = pitch baris blok 4x4) */
    if (f == FMT_DXT1) return ((w + 3) / 4 ? (w + 3) / 4 : 1) * 8;
    if (fmt_is_dxt(f)) return ((w + 3) / 4 ? (w + 3) / 4 : 1) * 16;
    return w * fmt_bytes_pp(f);
}
static U fmt_size(U f, U w, U h) {
    if (fmt_is_dxt(f)) { U bh = (h + 3) / 4; return fmt_pitch(f, w) * (bh ? bh : 1); }
    return fmt_pitch(f, w) * h;
}
static void fill_desc(U *p, ComTrace *o, U w, U h) {   /* D3DSURFACE_DESC (8 dword) */
    U f = o->fmt ? o->fmt : 22;
    p[0] = f; p[1] = 1 /* D3DRTYPE_SURFACE */; p[2] = o->usage; p[3] = o->pool; p[4] = fmt_size(f, w, h);
    p[5] = 0; p[6] = w; p[7] = h;
}
static void *obj_mem(ComTrace *c, U bytes) { if (!c->mem) c->mem = calloc(1, bytes ? bytes : 16); return c->mem; }

/* pointer ke dalam permukaan terkunci, memperhitungkan RECT {left,top,..} */
static void lock_fill(ComTrace *o, U w, U h, U *lr, const I *rect) {
    U f = o->fmt ? o->fmt : 22, pitch = fmt_pitch(f, w), off = 0;
    uint8_t *m = obj_mem(o, w * h * 4 + 64);
    if (rect && rect[0] >= 0 && rect[1] >= 0 && (U)rect[0] < w && (U)rect[1] < h) {
        if (fmt_is_dxt(f)) off = (U)rect[1] / 4 * pitch + (U)rect[0] / 4 * (f == FMT_DXT1 ? 8 : 16);
        else off = (U)rect[1] * pitch + (U)rect[0] * fmt_bytes_pp(f);
    }
    lr[0] = pitch; lr[1] = (U)(uintptr_t)(m + off);
}

/* ---------------- state device D3D8 ---------------- */
static U g_xf[300][16];                 /* VIEW=2, PROJ=3, TEX0-7=16..23, WORLD=256+n */
static U g_rs[256], g_tss[8][40], g_vp[6], g_mat[17], g_light[16][26], g_lighten[16];
static ComTrace *g_tex[8], *g_stream[16], *g_ib, *g_rt, *g_ds; static U g_stride[16], g_ibbase, g_vs, g_ps;
static ComTrace *g_bb, *g_zs;
static int xf_idx(U st) {
    if (st == 2) return 0; if (st == 3) return 1;
    if (st >= 16 && st < 24) return 2 + (int)(st - 16);
    if (st >= 256 && st < 256 + 280) return 10 + (int)(st - 256);
    return -1;
}
static float u2f(U u) { union { U u; float f; } c; c.u = u; return c.f; }
static void mat_mul(float *r, const float *a, const float *b) {   /* r = a*b, konvensi baris D3D */
    float t[16];
    for (int i = 0; i < 4; i++) for (int j = 0; j < 4; j++)
        t[i*4+j] = a[i*4]*b[j] + a[i*4+1]*b[4+j] + a[i*4+2]*b[8+j] + a[i*4+3]*b[12+j];
    memcpy(r, t, sizeof t);
}
static void dev_state_init(U w, U h) {
    for (int i = 0; i < 300; i++) { memset(g_xf[i], 0, 64); g_xf[i][0] = g_xf[i][5] = g_xf[i][10] = g_xf[i][15] = 0x3f800000u; }
    g_vp[0] = g_vp[1] = g_vp[4] = 0; g_vp[2] = w; g_vp[3] = h; g_vp[5] = 0x3f800000u;
    /* nilai awal sesuai dokumentasi D3D8 */
    memset(g_rs, 0, sizeof g_rs);
    g_rs[7] = 1; g_rs[8] = 3; g_rs[9] = 2; g_rs[14] = 1; g_rs[19] = 2; g_rs[20] = 1; g_rs[22] = 3; g_rs[23] = 4;
    g_rs[25] = 8; g_rs[60] = 0xFFFFFFFFu; g_rs[137] = 1; g_rs[141] = 1; g_rs[142] = 1; g_rs[145] = 1; g_rs[146] = 2;
    g_rs[168] = 15; g_rs[171] = 1;
    memset(g_tss, 0, sizeof g_tss);
    for (int s = 0; s < 8; s++) {
        U *t = g_tss[s];
        t[1] = s ? 1 : 4; t[2] = 2; t[3] = 1; t[4] = s ? 1 : 2; t[5] = 2; t[6] = 1; t[11] = (U)s;
        t[13] = t[14] = t[25] = 1; t[16] = t[17] = 1;
    }
}

/* ---------------- referensi objek ---------------- */
static void r_destroy(ComTrace *o);
static U obj_addref(ComTrace *o) {
    if (!o) return 0;
    if (o->kind == K_SURF && o->parent && ((ComTrace *)o->parent)->kind == K_TEX) return obj_addref(o->parent);
    return (U)++o->refcount;
}
static U obj_release(ComTrace *o) {
    if (!o) return 0;
    if (o->kind == K_SURF && o->parent && ((ComTrace *)o->parent)->kind == K_TEX) return obj_release(o->parent);
    if (o->refcount > 0) o->refcount--;
    if (o->refcount > 0) return (U)o->refcount;
    if (o != g_d3d_obj && o != g_dev_obj && o != g_bb && o != g_zs && (o->kind == K_TEX || o->kind == K_BUF || o->kind == K_SURF)) r_destroy(o);
    return 0;
}
static void bind_ref(ComTrace **slot, ComTrace *o) { if (*slot == o) return; obj_addref(o); ComTrace *old = *slot; *slot = o; obj_release(old); }
static void ret_obj(U pp, ComTrace *o) { if (!pp) return; *(void **)(uintptr_t)pp = o; obj_addref(o); }

/* ================================================================== */
/* RENDERER GLES2 utk fixed-function D3D8                              */
/* ================================================================== */
#ifdef D3D_RENDER
typedef unsigned int GLenum, GLuint, GLbitfield; typedef int GLint, GLsizei; typedef float GLfloat; typedef unsigned char GLboolean;
typedef intptr_t GLsizeiptr;
#define GLFN(ret, name, args) static ret (*p_##name) args;
#define GL_LIST \
 X(const unsigned char *, glGetString, (GLenum)) X(GLenum, glGetError, (void)) \
 X(void, glViewport, (GLint, GLint, GLsizei, GLsizei)) X(void, glScissor, (GLint, GLint, GLsizei, GLsizei)) \
 X(void, glEnable, (GLenum)) X(void, glDisable, (GLenum)) X(void, glClearColor, (GLfloat, GLfloat, GLfloat, GLfloat)) \
 X(void, glClearDepthf, (GLfloat)) X(void, glClearStencil, (GLint)) X(void, glClear, (GLbitfield)) \
 X(void, glColorMask, (GLboolean, GLboolean, GLboolean, GLboolean)) X(void, glDepthMask, (GLboolean)) \
 X(void, glDepthFunc, (GLenum)) X(void, glBlendFunc, (GLenum, GLenum)) X(void, glFrontFace, (GLenum)) X(void, glCullFace, (GLenum)) \
 X(void, glDepthRangef, (GLfloat, GLfloat)) \
 X(void, glGenTextures, (GLsizei, GLuint *)) X(void, glDeleteTextures, (GLsizei, const GLuint *)) X(void, glBindTexture, (GLenum, GLuint)) \
 X(void, glActiveTexture, (GLenum)) X(void, glTexImage2D, (GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void *)) \
 X(void, glTexParameteri, (GLenum, GLenum, GLint)) X(void, glGenerateMipmap, (GLenum)) X(void, glPixelStorei, (GLenum, GLint)) \
 X(void, glGenBuffers, (GLsizei, GLuint *)) X(void, glDeleteBuffers, (GLsizei, const GLuint *)) X(void, glBindBuffer, (GLenum, GLuint)) \
 X(void, glBufferData, (GLenum, GLsizeiptr, const void *, GLenum)) \
 X(void, glEnableVertexAttribArray, (GLuint)) X(void, glDisableVertexAttribArray, (GLuint)) \
 X(void, glVertexAttribPointer, (GLuint, GLint, GLenum, GLboolean, GLsizei, const void *)) \
 X(void, glVertexAttrib4fv, (GLuint, const GLfloat *)) \
 X(void, glReadPixels, (GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void *)) \
 X(void, glDrawArrays, (GLenum, GLint, GLsizei)) X(void, glDrawElements, (GLenum, GLsizei, GLenum, const void *)) \
 X(GLuint, glCreateShader, (GLenum)) X(void, glShaderSource, (GLuint, GLsizei, const char *const *, const GLint *)) \
 X(void, glCompileShader, (GLuint)) X(void, glGetShaderiv, (GLuint, GLenum, GLint *)) \
 X(void, glGetShaderInfoLog, (GLuint, GLsizei, GLsizei *, char *)) X(GLuint, glCreateProgram, (void)) \
 X(void, glAttachShader, (GLuint, GLuint)) X(void, glBindAttribLocation, (GLuint, GLuint, const char *)) \
 X(void, glLinkProgram, (GLuint)) X(void, glGetProgramiv, (GLuint, GLenum, GLint *)) \
 X(void, glGetProgramInfoLog, (GLuint, GLsizei, GLsizei *, char *)) X(void, glUseProgram, (GLuint)) \
 X(GLint, glGetUniformLocation, (GLuint, const char *)) X(void, glUniform1i, (GLint, GLint)) \
 X(void, glUniform4fv, (GLint, GLsizei, const GLfloat *)) X(void, glUniformMatrix4fv, (GLint, GLsizei, GLboolean, const GLfloat *)) \
 X(void, glUniformMatrix3fv, (GLint, GLsizei, GLboolean, const GLfloat *)) \
 X(void, glGenFramebuffers, (GLsizei, GLuint *)) X(void, glDeleteFramebuffers, (GLsizei, const GLuint *)) \
 X(void, glBindFramebuffer, (GLenum, GLuint)) X(void, glFramebufferTexture2D, (GLenum, GLenum, GLenum, GLuint, GLint)) \
 X(void, glGenRenderbuffers, (GLsizei, GLuint *)) X(void, glDeleteRenderbuffers, (GLsizei, const GLuint *)) \
 X(void, glBindRenderbuffer, (GLenum, GLuint)) X(void, glRenderbufferStorage, (GLenum, GLenum, GLsizei, GLsizei)) \
 X(void, glFramebufferRenderbuffer, (GLenum, GLenum, GLenum, GLuint)) X(GLenum, glCheckFramebufferStatus, (GLenum))
#define X GLFN
GL_LIST
#undef X

/* disediakan platform: SDL (device) atau EGL (uji di PC) */
static int plat_gl_open(int *scr_w, int *scr_h);      /* 1 = konteks GLES2 siap */
static void *plat_gl_proc(const char *name);
static void plat_swap(void);
static void plat_cursor(float *x, float *y, int *show);

static int g_gl_ok, g_sw = 640, g_sh = 480;
static GLuint g_cur_fbo;
static float g_zero4[4], g_white4[4] = { 1, 1, 1, 1 };
static GLuint g_dummy_tex;
/* hapus objek GL ditunda ke thread yang memegang konteks (saat Present) */
static struct { int kind; GLuint id; } g_del[1024]; static int g_ndel;
static void gl_later(int kind, GLuint id) { if (id && g_ndel < 1024) { g_del[g_ndel].kind = kind; g_del[g_ndel].id = id; g_ndel++; } }
static void gl_flush_del(void) {
    for (int i = 0; i < g_ndel; i++) {
        GLuint id = g_del[i].id;
        if (g_del[i].kind == 0) p_glDeleteTextures(1, &id); else if (g_del[i].kind == 1) p_glDeleteBuffers(1, &id);
        else if (g_del[i].kind == 2) p_glDeleteFramebuffers(1, &id); else p_glDeleteRenderbuffers(1, &id);
    }
    g_ndel = 0;
}
static void r_destroy(ComTrace *o) {
    for (int i = 0; i < 12; i++) if (o->level[i]) { ComTrace *l = o->level[i]; o->level[i] = NULL; l->parent = NULL; r_destroy(l); }
    gl_later(0, o->gltex); gl_later(1, o->glbuf); gl_later(2, o->fbo); gl_later(3, o->rbo);
    free(o->mem); o->mem = NULL; o->gltex = o->glbuf = o->fbo = o->rbo = 0; o->refcount = 0;
    o->parent = g_free_obj; g_free_obj = o;
}

static void r_init(void) {
    if (g_gl_ok) return;
    if (!plat_gl_open(&g_sw, &g_sh)) { fprintf(stderr, "[sl][gl] konteks GLES2 gagal - lanjut tanpa gambar\n"); return; }
    int miss = 0;
#define X(ret, name, args) p_##name = (ret (*) args)plat_gl_proc(#name); if (!p_##name) { fprintf(stderr, "[sl][gl] fungsi tidak ada: %s\n", #name); if (strcmp(#name, "glDepthRangef") && strcmp(#name, "glClearDepthf")) miss++; }
    GL_LIST
#undef X
    if (miss) { fprintf(stderr, "[sl][gl] %d fungsi GL hilang - lanjut tanpa gambar\n", miss); return; }
    const unsigned char *rn = p_glGetString(0x1F01), *vr = p_glGetString(0x1F02);
    fprintf(stderr, "[sl][gl] renderer=%s versi=%s layar=%dx%d\n", rn ? (const char *)rn : "?", vr ? (const char *)vr : "?", g_sw, g_sh);
    p_glPixelStorei(0x0CF5 /* UNPACK_ALIGNMENT */, 1);
    p_glGenTextures(1, &g_dummy_tex); p_glBindTexture(0x0DE1, g_dummy_tex);
    static const uint8_t white[4] = { 255, 255, 255, 255 };
    p_glTexImage2D(0x0DE1, 0, 0x1908, 1, 1, 0, 0x1908, 0x1401, white);
    p_glTexParameteri(0x0DE1, 0x2801, 0x2600); p_glTexParameteri(0x0DE1, 0x2800, 0x2600);
    p_glClearColor(0, 0, 0, 1); p_glClear(0x4000);
    g_gl_ok = 1;
}

/* ---------------- tekstur ---------------- */
static void c565(uint16_t c, uint8_t *o) { o[0] = (uint8_t)(((c >> 11) & 31) * 255 / 31); o[1] = (uint8_t)(((c >> 5) & 63) * 255 / 63); o[2] = (uint8_t)((c & 31) * 255 / 31); o[3] = 255; }
static void dxt_decode(U f, const uint8_t *src, U w, U h, uint8_t *dst) {
    U bsz = f == FMT_DXT1 ? 8 : 16;
    for (U by = 0; by < (h + 3) / 4; by++) for (U bx = 0; bx < (w + 3) / 4; bx++, src += bsz) {
        const uint8_t *cb = src + (bsz - 8);
        uint16_t c0 = (uint16_t)(cb[0] | cb[1] << 8), c1 = (uint16_t)(cb[2] | cb[3] << 8);
        uint8_t col[4][4]; c565(c0, col[0]); c565(c1, col[1]);
        if (f != FMT_DXT1 || c0 > c1) for (int i = 0; i < 3; i++) { col[2][i] = (uint8_t)((2 * col[0][i] + col[1][i]) / 3); col[3][i] = (uint8_t)((col[0][i] + 2 * col[1][i]) / 3); }
        else for (int i = 0; i < 3; i++) { col[2][i] = (uint8_t)((col[0][i] + col[1][i]) / 2); col[3][i] = 0; }
        col[2][3] = 255; col[3][3] = (f != FMT_DXT1 || c0 > c1) ? 255 : 0;
        U bits = (U)cb[4] | (U)cb[5] << 8 | (U)cb[6] << 16 | (U)cb[7] << 24;
        uint8_t al[8] = {0}; uint64_t abits = 0;
        if (f >= 0x34545844u) {            /* DXT4/5: alpha interpolasi */
            al[0] = src[0]; al[1] = src[1];
            if (al[0] > al[1]) for (int i = 1; i < 7; i++) al[i + 1] = (uint8_t)(((7 - i) * al[0] + i * al[1]) / 7);
            else { for (int i = 1; i < 5; i++) al[i + 1] = (uint8_t)(((5 - i) * al[0] + i * al[1]) / 5); al[6] = 0; al[7] = 255; }
            for (int i = 0; i < 6; i++) abits |= (uint64_t)src[2 + i] << (8 * i);
        }
        for (U y = 0; y < 4; y++) for (U x = 0; x < 4; x++) {
            if (bx * 4 + x >= w || by * 4 + y >= h) continue;
            U i = y * 4 + x; uint8_t *d = dst + ((by * 4 + y) * w + bx * 4 + x) * 4;
            memcpy(d, col[(bits >> (2 * i)) & 3], 4);
            if (f >= 0x34545844u) d[3] = al[(abits >> (3 * i)) & 7];
            else if (f != FMT_DXT1) d[3] = (uint8_t)(((src[i / 2] >> ((i & 1) * 4)) & 15) * 17);   /* DXT2/3 */
        }
    }
}
static void to_rgba(U f, const uint8_t *s, U w, U h, uint8_t *d) {
    if (fmt_is_dxt(f)) { dxt_decode(f, s, w, h, d); return; }
    U bpp = fmt_bytes_pp(f);
    for (U i = 0; i < w * h; i++, s += bpp, d += 4) {
        U v = bpp == 4 ? (U)s[0] | (U)s[1] << 8 | (U)s[2] << 16 | (U)s[3] << 24 : bpp == 3 ? (U)s[0] | (U)s[1] << 8 | (U)s[2] << 16 : bpp == 2 ? (U)s[0] | (U)s[1] << 8 : s[0];
        switch (f) {
        case 20: case 22: d[0] = (uint8_t)(v >> 16); d[1] = (uint8_t)(v >> 8); d[2] = (uint8_t)v; d[3] = 255; break;
        case 23: c565((uint16_t)v, d); break;
        case 24: case 25: d[0] = (uint8_t)(((v >> 10) & 31) * 255 / 31); d[1] = (uint8_t)(((v >> 5) & 31) * 255 / 31); d[2] = (uint8_t)((v & 31) * 255 / 31); d[3] = (f == 24 || (v & 0x8000)) ? 255 : 0; break;
        case 26: d[0] = (uint8_t)(((v >> 8) & 15) * 17); d[1] = (uint8_t)(((v >> 4) & 15) * 17); d[2] = (uint8_t)((v & 15) * 17); d[3] = (uint8_t)((v >> 12) * 17); break;
        case 28: d[0] = d[1] = d[2] = 0; d[3] = (uint8_t)v; break;
        case 50: d[0] = d[1] = d[2] = (uint8_t)v; d[3] = 255; break;
        case 51: d[0] = d[1] = d[2] = (uint8_t)v; d[3] = (uint8_t)(v >> 8); break;
        default: d[0] = (uint8_t)(v >> 16); d[1] = (uint8_t)(v >> 8); d[2] = (uint8_t)v; d[3] = (uint8_t)(v >> 24); break;  /* A8R8G8B8 */
        }
    }
}
static int is_pot(U v) { return v && !(v & (v - 1)); }
/* pastikan tekstur ada di GL dan isinya terbaru; tekstur aktif harus sudah dipilih */
static void tex_sync(ComTrace *t) {
    int fresh = 0;
    if (!t->gltex) { p_glGenTextures(1, &t->gltex); fresh = 1; t->smp = ~0u; }
    p_glBindTexture(0x0DE1, t->gltex);
    if (t->usage & 1) {                           /* render target */
        if (fresh) p_glTexImage2D(0x0DE1, 0, 0x1908, (int)t->w, (int)t->h, 0, 0x1908, 0x1401, NULL);
        return;
    }
    if (!fresh && !t->dirty) return;
    t->dirty = 0; t->mipped = 0;
    uint8_t *tmp = malloc((size_t)t->w * t->h * 4);
    if (!tmp) return;
    U want = t->levels ? t->levels : 12, have = 0;
    for (U n = 0; n < want && n < 12; n++) {
        U w = t->w >> n, h = t->h >> n; if (!(t->w >> n) && !(t->h >> n)) break; if (!w) w = 1; if (!h) h = 1;
        ComTrace *l = t->level[n]; if (!l || !l->mem) break;
        to_rgba(t->fmt ? t->fmt : 21, l->mem, w, h, tmp);
        p_glTexImage2D(0x0DE1, (int)n, 0x1908, (int)w, (int)h, 0, 0x1908, 0x1401, tmp); have++;
    }
    if (!have) { memset(tmp, 0, (size_t)t->w * t->h * 4); p_glTexImage2D(0x0DE1, 0, 0x1908, (int)t->w, (int)t->h, 0, 0x1908, 0x1401, tmp); }
    free(tmp);
    U full = 1; while ((t->w >> full) || (t->h >> full)) full++;
    if (have >= full) t->mipped = 1;
    t->smp = ~0u;
}
static void tex_sampler(ComTrace *t, int stage) {
    U *s = g_tss[stage];
    int pot = is_pot(t->w) && is_pot(t->h), mip = s[18] && pot && t->levels > 1 && !(t->usage & 1);
    U au = s[13], av = s[14];
    U key = au | av << 4 | s[16] << 8 | s[17] << 12 | (U)mip << 16 | (s[18] == 2 ? 1u << 17 : 0);
    if (mip && !t->mipped) { p_glGenerateMipmap(0x0DE1); t->mipped = 1; }
    if (key == t->smp) return;
    t->smp = key;
    int wu = !pot ? 0x812F : au == 1 ? 0x2901 : au == 2 ? 0x8370 : 0x812F, wv = !pot ? 0x812F : av == 1 ? 0x2901 : av == 2 ? 0x8370 : 0x812F;
    int mag = s[16] >= 2 ? 0x2601 : 0x2600, lin = s[17] >= 2;
    int mn = !mip ? (lin ? 0x2601 : 0x2600) : s[18] == 2 ? (lin ? 0x2701 : 0x2700) : (lin ? 0x2701 : 0x2700);
    p_glTexParameteri(0x0DE1, 0x2802, wu); p_glTexParameteri(0x0DE1, 0x2803, wv);
    p_glTexParameteri(0x0DE1, 0x2800, mag); p_glTexParameteri(0x0DE1, 0x2801, mn);
}

/* ---------------- render target ---------------- */
static int rt_texture(ComTrace **tex) {          /* 0 = backbuffer, 1 = tekstur, -1 = tidak didukung */
    if (!g_rt || g_rt == g_bb) return 0;
    ComTrace *t = g_rt->parent;
    if (t && t->kind == K_TEX && (t->usage & 1)) { *tex = t; return 1; }
    return -1;
}
static int r_target(int *flip, U *tw, U *th) {
    ComTrace *t = NULL; int k = rt_texture(&t);
    if (k < 0) return 0;
    if (k == 0) { p_glBindFramebuffer(0x8D40, 0); g_cur_fbo = 0; *flip = 0; *tw = g_dev_obj->w; *th = g_dev_obj->h; return 1; }
    if (!t->fbo) {
        p_glActiveTexture(0x84C0); tex_sync(t);
        p_glTexParameteri(0x0DE1, 0x2802, 0x812F); p_glTexParameteri(0x0DE1, 0x2803, 0x812F);
        p_glTexParameteri(0x0DE1, 0x2800, 0x2601); p_glTexParameteri(0x0DE1, 0x2801, 0x2601);
        p_glGenFramebuffers(1, &t->fbo); p_glBindFramebuffer(0x8D40, t->fbo);
        p_glFramebufferTexture2D(0x8D40, 0x8CE0, 0x0DE1, t->gltex, 0);
        p_glGenRenderbuffers(1, &t->rbo); p_glBindRenderbuffer(0x8D41, t->rbo);
        p_glRenderbufferStorage(0x8D41, 0x81A5 /* DEPTH16 */, (int)t->w, (int)t->h);
        p_glFramebufferRenderbuffer(0x8D40, 0x8D00, 0x8D41, t->rbo);
        GLenum st = p_glCheckFramebufferStatus(0x8D40);
        if (st != 0x8CD5) fprintf(stderr, "[sl][gl] FBO %ux%u tidak lengkap: 0x%x\n", t->w, t->h, st);
    }
    p_glBindFramebuffer(0x8D40, t->fbo); g_cur_fbo = t->fbo; *flip = 1; *tw = t->w; *th = t->h; return 1;
}
/* viewport D3D (kiri-atas, koordinat game) -> viewport GL */
static void r_viewport(int flip, U tw, U th) {
    int x = (int)g_vp[0], y = (int)g_vp[1], w = (int)g_vp[2], h = (int)g_vp[3];
    if (flip) { p_glViewport(x, y, w, h); p_glScissor(x, y, w, h); }
    else {
        int x0 = x * g_sw / (int)tw, x1 = (x + w) * g_sw / (int)tw, y0 = y * g_sh / (int)th, y1 = (y + h) * g_sh / (int)th;
        p_glViewport(x0, g_sh - y1, x1 - x0, y1 - y0); p_glScissor(x0, g_sh - y1, x1 - x0, y1 - y0);
    }
}
static void col4(U c, float *o) { o[0] = ((c >> 16) & 255) / 255.0f; o[1] = ((c >> 8) & 255) / 255.0f; o[2] = (c & 255) / 255.0f; o[3] = (c >> 24) / 255.0f; }
static void r_clear(U flags, U color, float z, U stencil) {
    if (!g_gl_ok) return;
    int flip; U tw, th; if (!r_target(&flip, &tw, &th)) return;
    r_viewport(flip, tw, th); p_glEnable(0x0C11);
    GLbitfield m = 0; float c[4]; col4(color, c);
    if (flags & 1) { p_glColorMask(1, 1, 1, 1); p_glClearColor(c[0], c[1], c[2], flip ? c[3] : 1.0f); m |= 0x4000; }
    if (flags & 2) { p_glDepthMask(1); if (p_glClearDepthf) p_glClearDepthf(z); m |= 0x100; }
    if (flags & 4) { p_glClearStencil((int)stencil); m |= 0x400; }
    if (m) p_glClear(m);
    p_glDisable(0x0C11);
}

/* ---------------- shader fixed-function (dibuat per kombinasi state) ---------------- */
#define NSTAGE 2
#define NLIGHT 4
typedef struct {
    U fvf; uint8_t lit, nl, ltype[NLIGHT], dsrc, asrc, esrc, norm, spec, atest, flip, nst;
    struct { uint8_t cop, ca1, ca2, aop, aa1, aa2, tci, tcm, ttf, tex, border; } st[NSTAGE];
} Key;
typedef struct { Key k; GLuint prog; GLint wvp, wv, nm, tm[NSTAGE], mat, amb, lg, tf, hp, aref, bc, rhw; } Prog;
#define NPROG 192
static Prog g_prog[NPROG]; static int g_nprog;

typedef struct { char *p; size_t n, cap; } Sb_;
static void sapp(Sb_ *s, const char *fmt, ...) {
    va_list ap; va_start(ap, fmt); int n = vsnprintf(s->p + s->n, s->cap - s->n, fmt, ap); va_end(ap);
    if (n > 0 && s->n + (size_t)n < s->cap) s->n += (size_t)n;
}
static GLuint compile(GLenum type, const char *src) {
    GLuint s = p_glCreateShader(type); p_glShaderSource(s, 1, &src, NULL); p_glCompileShader(s);
    GLint ok = 0; p_glGetShaderiv(s, 0x8B81, &ok);
    if (!ok) { char log[1024] = ""; p_glGetShaderInfoLog(s, sizeof log, NULL, log); fprintf(stderr, "[sl][gl] shader gagal: %s\n%s\n", log, src); }
    return s;
}
static const char *targ(uint8_t a, int stage, char *buf) {
    static const char *const src[] = { "dif", "cur", "t", "uTF", "spc" };
    char t[16]; int b = a & 15; if (b > 4) b = 1;
    if (b == 2) snprintf(t, sizeof t, "t%d", stage); else snprintf(t, sizeof t, "%s", src[b]);
    snprintf(buf, 48, "%s%s%s%s", (a & 0x10) ? "(vec4(1.0)-" : "", t, (a & 0x20) ? ".aaaa" : "", (a & 0x10) ? ")" : "");
    return buf;
}
static void emit_op(Sb_ *f, uint8_t op, const char *a, const char *b, int stage, const char *sw) {
    switch (op) {
    case 2: sapp(f, "%s%s", a, sw); break;
    case 3: sapp(f, "%s%s", b, sw); break;
    case 5: sapp(f, "%s%s*%s%s*2.0", a, sw, b, sw); break;
    case 6: sapp(f, "%s%s*%s%s*4.0", a, sw, b, sw); break;
    case 7: sapp(f, "%s%s+%s%s", a, sw, b, sw); break;
    case 8: sapp(f, "%s%s+%s%s-0.5", a, sw, b, sw); break;
    case 9: sapp(f, "(%s%s+%s%s-0.5)*2.0", a, sw, b, sw); break;
    case 10: sapp(f, "%s%s-%s%s", a, sw, b, sw); break;
    case 11: sapp(f, "%s%s+%s%s-%s%s*%s%s", a, sw, b, sw, a, sw, b, sw); break;
    case 12: sapp(f, "mix(%s%s,%s%s,dif.a)", b, sw, a, sw); break;
    case 13: sapp(f, "mix(%s%s,%s%s,t%d.a)", b, sw, a, sw, stage); break;
    case 14: sapp(f, "mix(%s%s,%s%s,uTF.a)", b, sw, a, sw); break;
    case 15: sapp(f, "%s%s+%s%s*(1.0-t%d.a)", a, sw, b, sw, stage); break;
    case 16: sapp(f, "mix(%s%s,%s%s,cur.a)", b, sw, a, sw); break;
    case 24: sapp(f, "vec4(dot(%s.rgb*2.0-1.0,%s.rgb*2.0-1.0))%s", a, b, sw); break;
    default: sapp(f, "%s%s*%s%s", a, sw, b, sw); break;           /* MODULATE */
    }
}
static Prog *prog_get(const Key *k) {
    for (int i = 0; i < g_nprog; i++) if (!memcmp(&g_prog[i].k, k, sizeof *k)) return &g_prog[i];
    static char vb[8192], fb[8192]; Sb_ v = { vb, 0, sizeof vb }, f = { fb, 0, sizeof fb };
    int rhw = (k->fvf & 0xE) == 4, hasn = !!(k->fvf & 0x10), hasd = !!(k->fvf & 0x40), hass = !!(k->fvf & 0x80);
    sapp(&v, "attribute vec4 aPos;attribute vec3 aNrm;attribute vec4 aDif;attribute vec4 aSpc;attribute vec2 aT0;attribute vec2 aT1;\n"
             "uniform mat4 uWVP,uWV,uTM0,uTM1;uniform mat3 uNM;uniform vec4 uMat[5];uniform vec4 uAmb;uniform vec4 uLg[%d];uniform vec4 uHP;uniform vec4 uRhw;\n"
             "varying vec4 vD,vS;varying vec3 vT0,vT1;\nvoid main(){\n", NLIGHT * 6);
    if (rhw) sapp(&v, "float w=1.0/(aPos.w==0.0?1.0:aPos.w);vec4 p=vec4((aPos.x*uRhw.x-1.0)*w,(1.0-aPos.y*uRhw.y)*w,(aPos.z*2.0-1.0)*w,w);\n");
    else sapp(&v, "vec4 q=vec4(aPos.xyz,1.0);vec4 p=uWVP*q;p.z=2.0*p.z-p.w;\n");
    sapp(&v, "p.x+=uHP.x*p.w;p.y-=uHP.y*p.w;%s\ngl_Position=p;\n", k->flip ? "p.y=-p.y;" : "");
    sapp(&v, "vec3 P=%s;vec3 N=%s;\n", rhw ? "aPos.xyz" : "(uWV*vec4(aPos.xyz,1.0)).xyz", hasn && !rhw ? (k->norm ? "normalize(uNM*aNrm)" : "(uNM*aNrm)") : "vec3(0.0,0.0,-1.0)");
    const char *vc = hasd ? "aDif.bgra" : "vec4(1.0)", *sc = hass ? "aSpc.bgra" : "vec4(0.0)";
    if (k->lit && !rhw) {
        sapp(&v, "vec4 md=%s;vec4 ma=%s;vec4 me=%s;vec3 acc=uAmb.rgb;vec3 dif=vec3(0.0);vec3 spe=vec3(0.0);\n",
             k->dsrc == 1 && hasd ? vc : k->dsrc == 2 && hass ? sc : "uMat[0]", k->asrc == 1 && hasd ? vc : k->asrc == 2 && hass ? sc : "uMat[1]",
             k->esrc == 1 && hasd ? vc : k->esrc == 2 && hass ? sc : "uMat[3]");
        for (int i = 0; i < k->nl; i++) {
            int b = i * 6;   /* 0 dif, 1 spec, 2 amb, 3 pos+range, 4 dir, 5 att */
            if (k->ltype[i] == 3) sapp(&v, "{vec3 L=-uLg[%d].xyz;float at=1.0;\n", b + 4);
            else sapp(&v, "{vec3 L=uLg[%d].xyz-P;float d=length(L);L/=max(d,0.0001);float at=d>uLg[%d].w?0.0:1.0/max(uLg[%d].x+uLg[%d].y*d+uLg[%d].z*d*d,0.0001);\n", b + 3, b + 3, b + 5, b + 5, b + 5);
            sapp(&v, "float nd=max(dot(N,L),0.0);dif+=uLg[%d].rgb*nd*at;acc+=uLg[%d].rgb*at;\n", b, b + 2);
            if (k->spec) sapp(&v, "if(nd>0.0){vec3 H=normalize(L+normalize(-P));spe+=uLg[%d].rgb*pow(max(dot(N,H),0.0001),max(uMat[4].x,0.0001))*at;}\n", b + 1);
            sapp(&v, "}\n");
        }
        sapp(&v, "vD=clamp(vec4(me.rgb+ma.rgb*acc+md.rgb*dif,md.a),0.0,1.0);vS=vec4(clamp(uMat[2].rgb*spe,0.0,1.0),0.0);\n");
    } else sapp(&v, "vD=%s;vS=%s;\n", vc, sc);
    for (int s = 0; s < NSTAGE; s++) {
        if (s >= k->nst) { sapp(&v, "vT%d=vec3(0.0,0.0,1.0);\n", s); continue; }
        int ttf = k->st[s].ttf & 7, proj = k->st[s].ttf & 8, tcm = k->st[s].tcm;
        char in[96];
        if (tcm == 1) snprintf(in, sizeof in, "vec4(N,1.0)");
        else if (tcm == 2) snprintf(in, sizeof in, "vec4(P,1.0)");
        else if (tcm == 3) snprintf(in, sizeof in, "vec4(reflect(normalize(P),N),1.0)");
        else snprintf(in, sizeof in, "vec4(aT%d,1.0,0.0)", k->st[s].tci ? 1 : 0);
        if (!ttf) sapp(&v, "vT%d=vec3(%s.xy,1.0);\n", s, in);
        else sapp(&v, "{vec4 r=uTM%d*%s;vT%d=vec3(r.xy,%s);}\n", s, in, s, !proj ? "1.0" : ttf == 2 ? "r.y" : ttf == 3 ? "r.z" : "r.w");
        if (ttf == 2 && proj) sapp(&v, "vT%d.y=vT%d.z;\n", s, s);
    }
    sapp(&v, "}\n");
    sapp(&f, "#ifdef GL_FRAGMENT_PRECISION_HIGH\nprecision highp float;\n#else\nprecision mediump float;\n#endif\n"
             "varying vec4 vD,vS;varying vec3 vT0,vT1;uniform sampler2D uS0,uS1;uniform vec4 uTF;uniform vec4 uARef;uniform vec4 uBC[2];\n"
             "void main(){vec4 dif=vD;vec4 spc=vS;vec4 cur=vD;\n");
    for (int s = 0; s < k->nst; s++) {
        if (k->st[s].tex) {
            sapp(&f, "vec2 c%d=vT%d.xy/vT%d.z;vec4 t%d=texture2D(uS%d,c%d);\n", s, s, s, s, s, s);
            if (k->st[s].border) sapp(&f, "if(c%d.x<0.0||c%d.x>1.0||c%d.y<0.0||c%d.y>1.0)t%d=uBC[%d];\n", s, s, s, s, s, s);
        } else sapp(&f, "vec4 t%d=vec4(1.0);\n", s);
        char a[48], b[48];
        sapp(&f, "{vec3 rc=clamp(");
        emit_op(&f, k->st[s].cop, targ(k->st[s].ca1, s, a), targ(k->st[s].ca2, s, b), s, ".rgb");
        sapp(&f, ",0.0,1.0);float ra=");
        if (k->st[s].aop <= 1) sapp(&f, "cur.a");
        else { sapp(&f, "clamp("); emit_op(&f, k->st[s].aop, targ(k->st[s].aa1, s, a), targ(k->st[s].aa2, s, b), s, ".a"); sapp(&f, ",0.0,1.0)"); }
        sapp(&f, ";cur=vec4(rc,ra);}\n");
    }
    if (k->spec) sapp(&f, "cur.rgb=min(cur.rgb+spc.rgb,1.0);\n");
    if (k->atest && k->atest != 8) {
        static const char *const cmp[] = { "", "false", "a<r", "a==r", "a<=r", "a>r", "a!=r", "a>=r" };
        sapp(&f, "{float a=floor(cur.a*255.0+0.5);float r=uARef.x;if(!(%s))discard;}\n", cmp[k->atest < 8 ? k->atest : 7]);
    }
    sapp(&f, "gl_FragColor=cur;}\n");

    if (g_nprog == NPROG) { g_nprog = 0; fprintf(stderr, "[sl][gl] cache shader penuh, diulang\n"); }
    Prog *p = &g_prog[g_nprog++]; p->k = *k;
    GLuint vs = compile(0x8B31, vb), fs = compile(0x8B30, fb);
    p->prog = p_glCreateProgram(); p_glAttachShader(p->prog, vs); p_glAttachShader(p->prog, fs);
    static const char *const an[] = { "aPos", "aNrm", "aDif", "aSpc", "aT0", "aT1" };
    for (int i = 0; i < 6; i++) p_glBindAttribLocation(p->prog, i, an[i]);
    p_glLinkProgram(p->prog);
    GLint ok = 0; p_glGetProgramiv(p->prog, 0x8B82, &ok);
    if (!ok) { char log[1024] = ""; p_glGetProgramInfoLog(p->prog, sizeof log, NULL, log); fprintf(stderr, "[sl][gl] link gagal: %s\n", log); }
    else fprintf(stderr, "[sl][gl] shader #%d siap (fvf=%x lit=%d lampu=%d stage=%d)\n", g_nprog, k->fvf, k->lit, k->nl, k->nst);
    p_glUseProgram(p->prog);
#define UL(n) p_glGetUniformLocation(p->prog, n)
    p->wvp = UL("uWVP"); p->wv = UL("uWV"); p->nm = UL("uNM"); p->tm[0] = UL("uTM0"); p->tm[1] = UL("uTM1"); p->mat = UL("uMat");
    p->amb = UL("uAmb"); p->lg = UL("uLg"); p->tf = UL("uTF"); p->hp = UL("uHP"); p->aref = UL("uARef"); p->bc = UL("uBC"); p->rhw = UL("uRhw");
    p_glUniform1i(UL("uS0"), 0); p_glUniform1i(UL("uS1"), 1);
#undef UL
    return p;
}

/* matriks normal = inverse-transpose bagian 3x3 dari world*view */
static void normal_matrix(const float *m, float *o) {
    float a = m[0], b = m[1], c = m[2], d = m[4], e = m[5], f = m[6], g = m[8], h = m[9], i = m[10];
    float det = a * (e * i - f * h) - b * (d * i - f * g) + c * (d * h - e * g), id = det != 0 ? 1.0f / det : 0;
    /* kofaktor/det = inverse-transpose (baris D3D) -> disusun sbg kolom GL */
    o[0] = (e * i - f * h) * id; o[1] = (f * g - d * i) * id; o[2] = (d * h - e * g) * id;
    o[3] = (c * h - b * i) * id; o[4] = (a * i - c * g) * id; o[5] = (b * g - a * h) * id;
    o[6] = (b * f - c * e) * id; o[7] = (c * d - a * f) * id; o[8] = (a * e - b * d) * id;
}

/* siapkan seluruh state GL utk satu draw. vbase = alamat/offset vertex ke-0 */
static int r_setup(U stride, const uint8_t *vbase) {
    int flip; U tw, th; if (!r_target(&flip, &tw, &th)) return 0;
    U fvf = g_vs; if (fvf & 0x80000000u) { static int w; if (!w++) fprintf(stderr, "[sl][gl] vertex shader belum didukung\n"); return 0; }
    r_viewport(flip, tw, th);
    if (p_glDepthRangef) p_glDepthRangef(u2f(g_vp[4]), u2f(g_vp[5]));
    /* depth */
    if (g_rs[7]) { p_glEnable(0x0B71); p_glDepthFunc(0x200 + (g_rs[23] ? g_rs[23] - 1 : 3)); p_glDepthMask(g_rs[14] != 0); }
    else p_glDisable(0x0B71);
    /* blend */
    static const GLenum bf[] = { 1, 0, 1, 0x300, 0x301, 0x302, 0x303, 0x304, 0x305, 0x306, 0x307, 0x308 };
    if (g_rs[27]) { p_glEnable(0x0BE2); p_glBlendFunc(bf[g_rs[19] < 12 ? g_rs[19] : 2], bf[g_rs[20] < 12 ? g_rs[20] : 1]); }
    else p_glDisable(0x0BE2);
    U cw = g_rs[168];
    p_glColorMask(cw & 1, (cw >> 1) & 1, (cw >> 2) & 1, flip ? (cw >> 3) & 1 : 0);
    /* cull: D3DCULL_CW=2 buang segitiga searah jarum jam di layar */
    if (g_rs[22] == 2 || g_rs[22] == 3) {
        int front_cw = g_rs[22] == 3; if (flip) front_cw = !front_cw;
        p_glEnable(0x0B44); p_glCullFace(0x405); p_glFrontFace(front_cw ? 0x900 : 0x901);
    } else p_glDisable(0x0B44);

    Key k; memset(&k, 0, sizeof k);
    k.fvf = fvf; k.flip = (uint8_t)flip;
    int rhw = (fvf & 0xE) == 4;
    k.lit = g_rs[137] && !rhw;
    int lidx[NLIGHT];
    if (k.lit) {
        for (int i = 0; i < 16 && k.nl < NLIGHT; i++) if (g_lighten[i] && g_light[i][0]) { lidx[k.nl] = i; k.ltype[k.nl] = (uint8_t)g_light[i][0]; k.nl++; }
        k.dsrc = g_rs[141] ? (uint8_t)g_rs[145] : 0; k.asrc = g_rs[141] ? (uint8_t)g_rs[147] : 0; k.esrc = g_rs[141] ? (uint8_t)g_rs[148] : 0;
        k.norm = g_rs[143] != 0; k.spec = g_rs[29] != 0;
    }
    k.atest = g_rs[15] ? (uint8_t)g_rs[25] : 0;
    ComTrace *tx[NSTAGE] = { 0 };
    for (int s = 0; s < NSTAGE; s++) {
        U *t = g_tss[s];
        if (t[1] <= 1) break;
        ComTrace *x = g_tex[s]; if (x && x->kind != K_TEX) x = NULL;
        if (x && flip && rt_texture(&(ComTrace *){0}) == 1 && g_rt->parent == x) x = NULL;   /* jangan sampling target sendiri */
        /* D3D8: stage tanpa tekstur yang memakai argumen TEXTURE mematikan stage itu
           dan semua stage di atasnya. Tanpa ini sprite jadi putih (t1=vec4(1) + ADD). */
        if (s >= 1 && !x) {
            int ut = ((t[2] & 15) == 2) || ((t[3] & 15) == 2) || ((t[5] & 15) == 2) || ((t[6] & 15) == 2)
                  || t[1] == 13 || t[1] == 15 || t[4] == 13 || t[4] == 15;
            if (ut) {
                static int warned; if (warned++ < 5) fprintf(stderr, "[sl][gl] stage %d tanpa tekstur (cop=%u) -> stage ini dan di atasnya dimatikan\n", s, t[1]);
                break;
            }
        }
        tx[s] = x;
        k.st[s].cop = (uint8_t)t[1]; k.st[s].ca1 = (uint8_t)t[2]; k.st[s].ca2 = (uint8_t)t[3];
        k.st[s].aop = (uint8_t)t[4]; k.st[s].aa1 = (uint8_t)t[5]; k.st[s].aa2 = (uint8_t)t[6];
        k.st[s].tcm = (uint8_t)(t[11] >> 16); k.st[s].tci = (uint8_t)(t[11] & 7);
        k.st[s].ttf = (uint8_t)((t[24] & 7) | ((t[24] & 0x100) ? 8 : 0));
        k.st[s].tex = x != NULL; k.st[s].border = x && (t[13] == 4 || t[14] == 4);
        k.nst = (uint8_t)(s + 1);
    }
    Prog *p = prog_get(&k);
    p_glUseProgram(p->prog);

    float w[16], vw[16], pr[16], wv[16], wvp[16];
    memcpy(w, g_xf[10], 64); memcpy(vw, g_xf[0], 64); memcpy(pr, g_xf[1], 64);
    mat_mul(wv, w, vw); mat_mul(wvp, wv, pr);
    p_glUniformMatrix4fv(p->wvp, 1, 0, wvp);
    if (p->wv >= 0) p_glUniformMatrix4fv(p->wv, 1, 0, wv);
    if (p->nm >= 0) { float nm[9]; normal_matrix(wv, nm); p_glUniformMatrix3fv(p->nm, 1, 0, nm); }
    float v4[4];
    v4[0] = 1.0f / (g_vp[2] ? g_vp[2] : 1); v4[1] = 1.0f / (g_vp[3] ? g_vp[3] : 1); v4[2] = v4[3] = 0;
    p_glUniform4fv(p->hp, 1, v4);
    if (p->rhw >= 0) { float r[4] = { 2.0f * v4[0], 2.0f * v4[1], 0, 0 }; p_glUniform4fv(p->rhw, 1, r); }
    if (p->tf >= 0) { col4(g_rs[60], v4); p_glUniform4fv(p->tf, 1, v4); }
    if (p->aref >= 0) { v4[0] = (float)(g_rs[24] & 255); p_glUniform4fv(p->aref, 1, v4); }
    if (k.lit) {
        float m[20]; memcpy(m, g_mat, 64); m[16] = u2f(g_mat[16]); m[17] = m[18] = m[19] = 0;
        if (p->mat >= 0) p_glUniform4fv(p->mat, 5, m);
        if (p->amb >= 0) { col4(g_rs[139], v4); p_glUniform4fv(p->amb, 1, v4); }
        float lg[NLIGHT * 24]; memset(lg, 0, sizeof lg);
        for (int i = 0; i < k.nl; i++) {
            float L[26]; memcpy(L, g_light[lidx[i]], sizeof L); float *o = lg + i * 24;
            memcpy(o, L + 1, 48);                                   /* diffuse, specular, ambient */
            for (int c = 0; c < 3; c++) o[12 + c] = L[13] * vw[c] + L[14] * vw[4 + c] + L[15] * vw[8 + c] + vw[12 + c];
            o[15] = L[19];                                          /* range */
            float d[3], len = 0;
            for (int c = 0; c < 3; c++) { d[c] = L[16] * vw[c] + L[17] * vw[4 + c] + L[18] * vw[8 + c]; len += d[c] * d[c]; }
            len = len > 0 ? __builtin_sqrtf(len) : 1;
            for (int c = 0; c < 3; c++) o[16 + c] = d[c] / len;
            o[20] = L[21]; o[21] = L[22]; o[22] = L[23];
        }
        if (p->lg >= 0 && k.nl) p_glUniform4fv(p->lg, k.nl * 6, lg);
    }
    float bc[8] = { 0 };
    for (int s = 0; s < NSTAGE; s++) {
        if (p->tm[s] >= 0) p_glUniformMatrix4fv(p->tm[s], 1, 0, (const float *)g_xf[2 + s]);
        col4(g_tss[s][15], bc + s * 4);
        p_glActiveTexture(0x84C0 + s);
        if (tx[s]) { tex_sync(tx[s]); tex_sampler(tx[s], s); } else p_glBindTexture(0x0DE1, g_dummy_tex);
    }
    if (p->bc >= 0) p_glUniform4fv(p->bc, 2, bc);

    /* layout vertex dari FVF */
    U off = (fvf & 0xE) == 4 ? 16 : 12, pos = fvf & 0xE;
    if (pos >= 6) off = 12 + ((pos - 4) / 2) * 4;          /* XYZBn: bobot dilewati */
    p_glEnableVertexAttribArray(0); p_glVertexAttribPointer(0, rhw ? 4 : 3, 0x1406, 0, (int)stride, vbase);
#define ATTR(i, present, sz, type, nrm, adv, def) \
    if (present) { p_glEnableVertexAttribArray(i); p_glVertexAttribPointer(i, sz, type, nrm, (int)stride, vbase + off); off += adv; } \
    else { p_glDisableVertexAttribArray(i); p_glVertexAttrib4fv(i, def); }
    ATTR(1, fvf & 0x10, 3, 0x1406, 0, 12, g_zero4)
    if (fvf & 0x20) off += 4;
    ATTR(2, fvf & 0x40, 4, 0x1401, 1, 4, g_white4)
    ATTR(3, fvf & 0x80, 4, 0x1401, 1, 4, g_zero4)
    U nt = (fvf >> 8) & 15;
    for (U i = 0; i < 2; i++) {
        if (i < nt) { p_glEnableVertexAttribArray(4 + i); p_glVertexAttribPointer(4 + i, 2, 0x1406, 0, (int)stride, vbase + off);
            U fm = (fvf >> (16 + i * 2)) & 3; off += fm == 0 ? 8 : fm == 1 ? 12 : fm == 2 ? 16 : 4; }
        else { p_glDisableVertexAttribArray(4 + i); p_glVertexAttrib4fv(4 + i, g_zero4); }
    }
#undef ATTR
    return 1;
}
static GLenum prim(U type, U n, U *count) {
    switch (type) {
    case 1: *count = n; return 0;          case 2: *count = n * 2; return 1;
    case 3: *count = n + 1; return 3;      case 4: *count = n * 3; return 4;
    case 5: *count = n + 2; return 5;      case 6: *count = n + 2; return 6;
    }
    *count = 0; return 4;
}
static void buf_sync(ComTrace *b, GLenum target) {
    if (!b->glbuf) { p_glGenBuffers(1, &b->glbuf); b->dirty = 1; }
    p_glBindBuffer(target, b->glbuf);
    if (b->dirty) { b->dirty = 0; p_glBufferData(target, (GLsizeiptr)b->len, obj_mem(b, b->len + 64), (b->usage & 0x200) ? 0x88E0 : 0x88E4); }
}
static void r_draw(U type, U start, U nprim) {
    ComTrace *vb = g_stream[0]; U stride = g_stride[0];
    if (!g_gl_ok || !vb || !stride) return;
    U cnt; GLenum m = prim(type, nprim, &cnt);
    if ((uint64_t)(start + (uint64_t)cnt) * stride > vb->len) return;
    buf_sync(vb, 0x8892);
    if (r_setup(stride, (const uint8_t *)0)) p_glDrawArrays(m, (int)start, (int)cnt);
}
static void r_draw_indexed(U type, U start, U nprim) {
    ComTrace *vb = g_stream[0], *ib = g_ib; U stride = g_stride[0];
    if (!g_gl_ok || !vb || !ib || !stride) return;
    U cnt; GLenum m = prim(type, nprim, &cnt);
    int i32 = ib->fmt == 102; U isz = i32 ? 4 : 2;
    if (((uint64_t)start + cnt) * isz > ib->len || (uint64_t)g_ibbase * stride >= vb->len) return;
    buf_sync(vb, 0x8892); buf_sync(ib, 0x8893);
    if (r_setup(stride, (const uint8_t *)(uintptr_t)(g_ibbase * stride)))
        p_glDrawElements(m, (int)cnt, i32 ? 0x1405 : 0x1403, (const void *)(uintptr_t)(start * isz));
}
static void r_draw_up(U type, U nprim, const void *data, U stride) {
    if (!g_gl_ok || !data || !stride) return;
    U cnt; GLenum m = prim(type, nprim, &cnt);
    p_glBindBuffer(0x8892, 0);
    if (r_setup(stride, data)) p_glDrawArrays(m, 0, (int)cnt);
}
static void r_draw_indexed_up(U type, U minv, U nv, U nprim, const void *idx, U ifmt, const void *data, U stride) {
    (void)minv; (void)nv;
    if (!g_gl_ok || !data || !idx || !stride) return;
    U cnt; GLenum m = prim(type, nprim, &cnt);
    p_glBindBuffer(0x8892, 0); p_glBindBuffer(0x8893, 0);
    if (r_setup(stride, data)) p_glDrawElements(m, (int)cnt, ifmt == 102 ? 0x1405 : 0x1403, idx);
}
/* CopyRects antar permukaan di memori (tanpa konversi format) */
static void r_copy_rects(ComTrace *src, const I *rects, U n, ComTrace *dst, const I *pts) {
    if (!src || !dst || !src->mem || src->fmt != dst->fmt) return;
    U f = src->fmt, unit = fmt_is_dxt(f) ? 4 : 1, bs = fmt_is_dxt(f) ? (f == FMT_DXT1 ? 8 : 16) : fmt_bytes_pp(f);
    uint8_t *d = obj_mem(dst, dst->w * dst->h * 4 + 64);
    U cnt = rects ? n : 1;
    for (U i = 0; i < cnt; i++) {
        I l = 0, t = 0, r = (I)src->w, b = (I)src->h;
        if (rects) { l = rects[i*4]; t = rects[i*4+1]; r = rects[i*4+2]; b = rects[i*4+3]; }
        I dx = pts ? pts[i*2] : l, dy = pts ? pts[i*2+1] : t;
        if (l < 0 || t < 0 || r > (I)src->w || b > (I)src->h || r <= l || b <= t || dx < 0 || dy < 0 || dx + r - l > (I)dst->w || dy + b - t > (I)dst->h) continue;
        U row = ((U)(r - l) + unit - 1) / unit * bs;
        for (U y = 0; y < ((U)(b - t) + unit - 1) / unit; y++)
            memcpy(d + (dy / unit + y) * fmt_pitch(f, dst->w) + dx / unit * bs, (uint8_t *)src->mem + (t / unit + y) * fmt_pitch(f, src->w) + l / unit * bs, row);
    }
    if (dst->parent && ((ComTrace *)dst->parent)->kind == K_TEX) ((ComTrace *)dst->parent)->dirty = 1;
}
static void r_present(void) {
    if (g_gl_ok) {
        p_glBindFramebuffer(0x8D40, 0);
        float cx, cy; int show; plat_cursor(&cx, &cy, &show);
        if (show) {
            int x = (int)(cx * g_sw / g_dev_obj->w), y = g_sh - 1 - (int)(cy * g_sh / g_dev_obj->h);
            p_glEnable(0x0C11); p_glColorMask(1, 1, 1, 1);
            p_glScissor(x - 4, y - 4, 9, 9); p_glClearColor(0, 0, 0, 1); p_glClear(0x4000);
            p_glScissor(x - 2, y - 2, 5, 5); p_glClearColor(1, 1, 1, 1); p_glClear(0x4000);
            p_glDisable(0x0C11);
        }
        if (g_frame == 2 || g_frame == 60 || g_frame % 600 == 0) {   /* diagnosa: berapa titik layar yg bukan warna polos */
            uint8_t px[16 * 4], first[4] = { 0 }; int beda = 0;
            for (int i = 0; i < 16; i++) { p_glReadPixels((i % 4) * g_sw / 4 + g_sw / 8, (i / 4) * g_sh / 4 + g_sh / 8, 1, 1, 0x1908, 0x1401, px + i * 4);
                if (!i) memcpy(first, px, 4); else if (memcmp(first, px + i * 4, 3)) beda++; }
            fprintf(stderr, "[sl][gl] frame=%u draw=%u titik0=%02x%02x%02x titik_beda=%d/15 prog=%d\n", g_frame,
                    g_calls[K_DEV][70] + g_calls[K_DEV][71], first[0], first[1], first[2], beda, g_nprog);
        }
        p_glColorMask(0, 0, 0, 1); p_glClearColor(0, 0, 0, 1); p_glClear(0x4000);   /* alpha layar harus 1 */
        p_glColorMask(1, 1, 1, 1);
        gl_flush_del();
        if (g_frame < 5 || g_frame % 300 == 0) { GLenum e = p_glGetError(); if (e) fprintf(stderr, "[sl][gl] glGetError=0x%x (frame %u)\n", e, g_frame); }
    }
    plat_swap();
}
#else  /* build tanpa renderer (DRYRUN) */
static void r_init(void) {}
static void r_destroy(ComTrace *o) { free(o->mem); o->mem = NULL; o->parent = g_free_obj; g_free_obj = o; }
static void r_clear(U f, U c, float z, U s) { (void)f; (void)c; (void)z; (void)s; }
static void r_draw(U a, U b, U c) { (void)a; (void)b; (void)c; }
static void r_draw_indexed(U a, U b, U c) { (void)a; (void)b; (void)c; }
static void r_draw_up(U a, U b, const void *c, U d) { (void)a; (void)b; (void)c; (void)d; }
static void r_draw_indexed_up(U a, U b, U c, U d, const void *e, U f, const void *g, U h) { (void)a;(void)b;(void)c;(void)d;(void)e;(void)f;(void)g;(void)h; }
static void r_copy_rects(ComTrace *a, const I *b, U c, ComTrace *d, const I *e) { (void)a;(void)b;(void)c;(void)d;(void)e; }
static void r_present(void) {}
#endif

/* ---------------- state block ---------------- */
typedef struct { int slot; U a1, a2, a3; U gen; U data[26]; } SbOp;
typedef struct { U token, used; int n, cap; SbOp *op; } SBlock;
#define SB_MAX 256                    /* game membuat blok baru tiap frame tanpa menghapus: pakai LRU */
static SBlock g_sb[SB_MAX], g_rec; static int g_recording; static U g_sb_next = 1, g_sb_clock;
static int sb_recordable(int s) { return s == 37 || s == 39 || s == 40 || s == 42 || s == 44 || s == 46 || s == 50 || s == 61 || s == 63 || s == 76 || s == 83 || s == 85 || s == 88; }
static U sb_datalen(int s) { return (s == 37 || s == 39) ? 64 : s == 40 ? 24 : s == 42 ? 68 : s == 44 ? 104 : 0; }
static U sb_dataarg(int s) { return (s == 37 || s == 39 || s == 44) ? 2 : (s == 40 || s == 42) ? 1 : 0; }
static void sb_record(int s, const U *a) {
    SbOp o; memset(&o, 0, sizeof o); o.slot = s; o.a1 = a[1]; o.a2 = a[2]; o.a3 = a[3];
    if (sb_datalen(s)) { U p = a[sb_dataarg(s)]; if (p) memcpy(o.data, (void *)(uintptr_t)p, sb_datalen(s)); }
    ComTrace *obj = s == 61 || s == 83 ? (ComTrace *)(uintptr_t)a[2] : s == 85 ? (ComTrace *)(uintptr_t)a[1] : NULL;
    if (obj) o.gen = obj->gen;
    for (int i = 0; i < g_rec.n; i++) {          /* state yang sama: timpa */
        SbOp *q = &g_rec.op[i]; if (q->slot != s) continue;
        int same = (s == 50 || s == 37 || s == 44 || s == 46 || s == 61 || s == 83) ? q->a1 == o.a1 : s == 63 ? q->a1 == o.a1 && q->a2 == o.a2 : s != 39;
        if (same) { *q = o; return; }
    }
    if (g_rec.n == g_rec.cap) { g_rec.cap = g_rec.cap ? g_rec.cap * 2 : 16; g_rec.op = realloc(g_rec.op, g_rec.cap * sizeof(SbOp)); }
    g_rec.op[g_rec.n++] = o;
}
static SBlock *sb_find(U tok) { for (int i = 0; i < SB_MAX; i++) if (tok && g_sb[i].token == tok) return &g_sb[i]; return NULL; }
static U sb_end(void) {
    SBlock *b = NULL;
    for (int i = 0; i < SB_MAX; i++) { if (!g_sb[i].token) { b = &g_sb[i]; break; } if (!b || g_sb[i].used < b->used) b = &g_sb[i]; }
    free(b->op); *b = g_rec; memset(&g_rec, 0, sizeof g_rec); g_recording = 0;
    b->token = g_sb_next++; b->used = ++g_sb_clock; return b->token;
}

static int dev_state(int s, U *a, ComTrace *self, U *r);
static void sb_apply(SBlock *b) {
    b->used = ++g_sb_clock;
    for (int i = 0; i < b->n; i++) {
        SbOp *o = &b->op[i]; U a[10] = {0}; U rv;
        a[1] = o->a1; a[2] = o->a2; a[3] = o->a3;
        if (sb_datalen(o->slot)) a[sb_dataarg(o->slot)] = (U)(uintptr_t)o->data;
        ComTrace *obj = o->slot == 61 || o->slot == 83 ? (ComTrace *)(uintptr_t)o->a2 : o->slot == 85 ? (ComTrace *)(uintptr_t)o->a1 : NULL;
        if (obj && (obj->gen != o->gen || obj->refcount <= 0)) continue;     /* objeknya sudah dihapus */
        dev_state(o->slot, a, g_dev_obj, &rv);
    }
}
static void sb_capture(SBlock *b) {
    b->used = ++g_sb_clock;
    for (int i = 0; i < b->n; i++) {
        SbOp *o = &b->op[i]; ComTrace *obj = NULL;
        switch (o->slot) {
        case 37: { int x = xf_idx(o->a1); if (x >= 0) memcpy(o->data, g_xf[x], 64); } break;
        case 40: memcpy(o->data, g_vp, 24); break;
        case 42: memcpy(o->data, g_mat, 68); break;
        case 44: if (o->a1 < 16) memcpy(o->data, g_light[o->a1], 104); break;
        case 46: if (o->a1 < 16) o->a2 = g_lighten[o->a1]; break;
        case 50: if (o->a1 < 256) o->a2 = g_rs[o->a1]; break;
        case 61: if (o->a1 < 8) { obj = g_tex[o->a1]; o->a2 = (U)(uintptr_t)obj; } break;
        case 63: if (o->a1 < 8 && o->a2 < 40) o->a3 = g_tss[o->a1][o->a2]; break;
        case 76: o->a1 = g_vs; break;
        case 83: if (o->a1 < 16) { obj = g_stream[o->a1]; o->a2 = (U)(uintptr_t)obj; o->a3 = g_stride[o->a1]; } break;
        case 85: obj = g_ib; o->a1 = (U)(uintptr_t)obj; o->a2 = g_ibbase; break;
        case 88: o->a1 = g_ps; break;
        }
        if (obj) o->gen = obj->gen;
    }
}

/* return 1 kalau slot ditangani (hasil di *r) */
static int dev_state(int s, U *a, ComTrace *self, U *r) {
    U *p; *r = 0; (void)self;
    if (g_recording && sb_recordable(s)) { sb_record(s, a); return 1; }
    switch (s) {
    case 16: case 32: case 31: case 33: {
        if (!g_bb) { g_bb = tobj_new(K_SURF, g_dev_obj->w, g_dev_obj->h, 0); g_bb->fmt = 22; g_bb->usage = 1; g_bb->parent = g_dev_obj; }
        if (!g_zs) { g_zs = tobj_new(K_SURF, g_dev_obj->w, g_dev_obj->h, 0); g_zs->fmt = 80; g_zs->usage = 2; g_zs->parent = g_dev_obj; }
        g_bb->w = g_zs->w = g_dev_obj->w; g_bb->h = g_zs->h = g_dev_obj->h;
        if (s == 31) {                                       /* SetRenderTarget(rt, zs) */
            ComTrace *rt = (ComTrace *)(uintptr_t)a[1];
            if (rt) { bind_ref(&g_rt, rt == g_bb ? NULL : rt); g_vp[0] = g_vp[1] = g_vp[4] = 0; g_vp[2] = rt->w; g_vp[3] = rt->h; g_vp[5] = 0x3f800000u; }
            bind_ref(&g_ds, (ComTrace *)(uintptr_t)a[2]);
        } else if (s == 16) ret_obj(a[3], g_bb);
        else if (s == 32) ret_obj(a[1], g_rt ? g_rt : g_bb);
        else ret_obj(a[1], g_ds ? g_ds : g_zs);
        return 1; }
    case 34: case 35: return 1;
    case 36: r_clear(a[3], a[4], u2f(a[5]), a[6]); return 1;
    case 37: case 38: { int i = xf_idx(a[1]); p = (U *)(uintptr_t)a[2];
        if (i >= 0 && p) { if (s == 37) memcpy(g_xf[i], p, 64); else memcpy(p, g_xf[i], 64); } return 1; }
    case 39: { int i = xf_idx(a[1]); if (i >= 0 && a[2]) mat_mul((float *)g_xf[i], (const float *)(uintptr_t)a[2], (float *)g_xf[i]); return 1; }
    case 40: if (a[1]) memcpy(g_vp, (void *)(uintptr_t)a[1], 24); return 1;
    case 41: if (a[1]) memcpy((void *)(uintptr_t)a[1], g_vp, 24); return 1;
    case 42: if (a[1]) memcpy(g_mat, (void *)(uintptr_t)a[1], 68); return 1;
    case 43: if (a[1]) memcpy((void *)(uintptr_t)a[1], g_mat, 68); return 1;
    case 44: if (a[1] < 16 && a[2]) memcpy(g_light[a[1]], (void *)(uintptr_t)a[2], 104); return 1;
    case 45: if (a[1] < 16 && a[2]) memcpy((void *)(uintptr_t)a[2], g_light[a[1]], 104); return 1;
    case 46: if (a[1] < 16) g_lighten[a[1]] = a[2]; return 1;
    case 47: if (a[1] < 16 && a[2]) *(U *)(uintptr_t)a[2] = g_lighten[a[1]]; return 1;
    case 50: if (a[1] < 256) g_rs[a[1]] = a[2]; return 1;
    case 51: if (a[1] < 256 && a[2]) *(U *)(uintptr_t)a[2] = g_rs[a[1]]; return 1;
    case 52: g_recording = 1; g_rec.n = 0; return 1;                       /* BeginStateBlock */
    case 53: if (a[1]) *(U *)(uintptr_t)a[1] = sb_end(); else g_recording = 0; return 1;
    case 54: { SBlock *b = sb_find(a[1]); if (b) sb_apply(b); return 1; }
    case 55: { SBlock *b = sb_find(a[1]); if (b) sb_capture(b); return 1; }
    case 56: { SBlock *b = sb_find(a[1]); if (b) { free(b->op); memset(b, 0, sizeof *b); } return 1; }
    case 60: if (a[1] < 8) ret_obj(a[2], g_tex[a[1]]); else if (a[2]) *(void **)(uintptr_t)a[2] = NULL; return 1;
    case 61: if (a[1] < 8) bind_ref(&g_tex[a[1]], (ComTrace *)(uintptr_t)a[2]); return 1;
    case 62: if (a[1] < 8 && a[2] < 40 && a[3]) *(U *)(uintptr_t)a[3] = g_tss[a[1]][a[2]]; return 1;
    case 63: if (a[1] < 8 && a[2] < 40) g_tss[a[1]][a[2]] = a[3]; return 1;
    case 70: r_draw(a[1], a[2], a[3]); return 1;
    case 71: r_draw_indexed(a[1], a[4], a[5]); return 1;
    case 72: r_draw_up(a[1], a[2], (const void *)(uintptr_t)a[3], a[4]); return 1;
    case 73: r_draw_indexed_up(a[1], a[2], a[3], a[4], (const void *)(uintptr_t)a[5], a[6], (const void *)(uintptr_t)a[7], a[8]); return 1;
    case 76: g_vs = a[1]; return 1;
    case 77: if (a[1]) *(U *)(uintptr_t)a[1] = g_vs; return 1;
    case 88: g_ps = a[1]; return 1;
    case 89: if (a[1]) *(U *)(uintptr_t)a[1] = g_ps; return 1;
    case 83: if (a[1] < 16) { bind_ref(&g_stream[a[1]], (ComTrace *)(uintptr_t)a[2]); g_stride[a[1]] = a[3]; } return 1;
    case 84: if (a[1] < 16) { ret_obj(a[2], g_stream[a[1]]); if (a[3]) *(U *)(uintptr_t)a[3] = g_stride[a[1]]; }
             else { if (a[2]) *(void **)(uintptr_t)a[2] = NULL; if (a[3]) *(U *)(uintptr_t)a[3] = 0; } return 1;
    case 85: bind_ref(&g_ib, (ComTrace *)(uintptr_t)a[1]); g_ibbase = a[2]; return 1;
    case 86: ret_obj(a[1], g_ib); if (a[2]) *(U *)(uintptr_t)a[2] = g_ibbase; return 1;
    }
    return 0;
}

/* ---- log ringkas. Detail per panggilan hanya utk 3 frame pertama; sesudah
   itu hanya nilai BARU ([d3d8-new]) + hitungan berkala ([d3d8-stat]). ---- */
#define D3D_VERBOSE_FRAMES 3
#define D3D_SEEN_MAX 2048
static struct { U slot, k1, v1, v2; } g_seen[D3D_SEEN_MAX];
static int g_nseen;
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
static void d3d_survey(int s, const char *n, const U *a) {
    switch (s) {
    case 20: d3d_new(s, n, a[5], a[4], a[6]); break;
    case 23: case 24: d3d_new(s, n, a[3], a[2], a[4]); break;
    case 28: case 29: d3d_new(s, n, 0, 0, 0); break;
    case 50: d3d_new(s, n, a[1], a[2], 0); break;
    case 63: d3d_new(s, n, (a[1] << 16) | a[2], a[3], 0); break;
    case 70: case 71: case 72: case 73: d3d_new(s, n, a[1], 0, 0); break;
    case 76: case 88: d3d_new(s, n, a[1], 0, 0); break;
    }
}
static void d3d_stat(void) {
    for (int k = 0; k < K_COUNT; k++) {
        const MSpec *sp = k == K_D3D ? spec_d3d : k == K_DEV ? spec_dev : k == K_TEX ? spec_tex : k == K_SURF ? spec_surf : spec_buf;
        for (int i = 3; i < D3D_MAXMETHODS; i++) if (g_calls[k][i])
            fprintf(stderr, "[sl][d3d8-stat] frame=%u %s::%s total=%u\n", g_frame, kind_name[k], sp[i].n, g_calls[k][i]);
    }
}
static void d3d_present(void) {
    g_frame++;
    if (g_frame == 1 || g_frame == 10 || g_frame == 100 || g_frame % 600 == 0) d3d_stat();
    r_present();
}

static U cap_f(float f) { U u; memcpy(&u, &f, 4); return u; }
static void fill_caps(U *p) {                 /* D3DCAPS8 = 212 byte (53 dword) */
    memset(p, 0, 212);
    p[0] = 1; p[2] = 0x20000; p[3] = 0x80000; p[5] = 0x80000001u;
    p[7] = 0x9AFF0; p[8] = 0x8F2; p[9] = 0x4190; p[10] = 0xFF; p[11] = p[12] = 0x1FFF; p[13] = 0xFF;
    p[14] = 0x84208; p[15] = 0x4485; p[16] = 0x03030300u; p[19] = 0x1F; p[21] = 0xF;
    p[22] = p[23] = 2048; p[24] = 256; p[25] = 8192; p[26] = 2048; p[27] = 1;
    p[28] = cap_f(1e10f); p[29] = p[30] = cap_f(-8192.0f); p[31] = p[32] = cap_f(8192.0f);
    p[34] = 0xFF; p[35] = 8; p[36] = 0x9FFFFF; p[37] = p[38] = 2; p[39] = 0x3B; p[40] = 8;
    p[44] = cap_f(64.0f); p[45] = p[46] = 0xFFFFF; p[47] = 16; p[48] = 256;
}

/* dipanggil dari thunk (cdecl): a[0]=this, a[1..]=argumen asli game */
static U CDECL_ ALIGN_ tdispatch(TCtx *cx, U *a) {
    ComTrace *self = (ComTrace *)(uintptr_t)a[0];
    int k = cx->kind, s = cx->slot;
    static int n_cdf;
    if (k == K_D3D && s == 10 && ++n_cdf > 40) { /* spam enumerasi format: jangan dilog lagi */ }
    else if (s > 2 && g_frame < D3D_VERBOSE_FRAMES && g_d3d_log_count++ < 1200) {
        fprintf(stderr, "[sl][d3d8-trace] %s::%s [slot %d] this=%p args=%08x %08x %08x %08x %08x %08x\n",
                kind_name[k], cx->name, s, (void *)self, a[1], a[2], a[3], a[4], a[5], a[6]);
    }
    g_calls[k][s]++;
    if (k == K_DEV) d3d_survey(s, cx->name, a);
    if (k == K_DEV && s == 15) { d3d_present(); return 0; }
    if (s == 0) { if (a[2]) *(void **)(uintptr_t)a[2] = self; obj_addref(self); return 0; }
    if (s == 1) return obj_addref(self);
    if (s == 2) return obj_release(self);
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
        case 13: p = (U *)(uintptr_t)a[3];                 /* GetDeviceCaps (D3DCAPS8 = 212 byte) */
                if (p) fill_caps(p);
                return 0;
        case 14: return 1;                                 /* GetAdapterMonitor */
        case 15: {                                         /* CreateDevice */
            U *pp = (U *)(uintptr_t)a[5];
            if (pp) fprintf(stderr, "[sl][d3d8-trace]   PresentParams: %ux%u fmt=%u nBB=%u msaa=%u swap=%u hwnd=%08x windowed=%u zbuf=%u zfmt=%u flags=%08x\n",
                            pp[0], pp[1], pp[2], pp[3], pp[4], pp[5], pp[6], pp[7], pp[8], pp[9], pp[10]);
            if (pp && pp[0] && pp[1]) { g_dev_obj->w = pp[0]; g_dev_obj->h = pp[1]; }
            dev_state_init(g_dev_obj->w, g_dev_obj->h);
            r_init();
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
        case 14: p = (U *)(uintptr_t)a[1];                 /* Reset */
                 if (p && p[0] && p[1]) { self->w = p[0]; self->h = p[1]; } dev_state_init(self->w, self->h); return 0;
        case 20: { ComTrace *o = out_obj(a[7], K_TEX, a[1], a[2], 0);               /* CreateTexture */
                   if (o) { U full = 1; while (full < 12 && ((a[1] >> full) || (a[2] >> full))) full++; o->levels = a[3] && a[3] < full ? a[3] : full; o->usage = a[4]; o->fmt = a[5]; o->pool = a[6]; } return 0; }
        case 21: out_obj(a[8], K_TEX, a[1], a[2], 0); return 0;                  /* CreateVolumeTexture */
        case 22: out_obj(a[6], K_TEX, a[1], a[1], 0); return 0;                  /* CreateCubeTexture */
        case 23: { ComTrace *o = out_obj(a[5], K_BUF, 0, 0, a[1]); if (o) { o->usage = a[2]; o->fmt = a[3]; } return 0; } /* CreateVertexBuffer */
        case 24: { ComTrace *o = out_obj(a[5], K_BUF, 0, 0, a[1]); if (o) { o->usage = a[2]; o->fmt = a[3]; o->index = 1; } return 0; } /* CreateIndexBuffer */
        case 25: { ComTrace *o = out_obj(a[6], K_SURF, a[1], a[2], 0); if (o) { o->fmt = a[3]; o->usage = 1; } return 0; } /* CreateRenderTarget */
        case 26: { ComTrace *o = out_obj(a[5], K_SURF, a[1], a[2], 0); if (o) { o->fmt = a[3]; o->usage = 2; } return 0; } /* CreateDepthStencilSurface */
        case 27: { ComTrace *o = out_obj(a[4], K_SURF, a[1], a[2], 0); if (o) { o->fmt = a[3]; o->pool = 3; } return 0; } /* CreateImageSurface */
        case 28: r_copy_rects((ComTrace *)(uintptr_t)a[1], (const I *)(uintptr_t)a[2], a[3], (ComTrace *)(uintptr_t)a[4], (const I *)(uintptr_t)a[5]); return 0;
        case 57: if (a[2]) *(U *)(uintptr_t)a[2] = 0; return 0;                  /* CreateStateBlock: belum direkam */
        case 64: if (a[1]) *(U *)(uintptr_t)a[1] = 1; return 0;                  /* ValidateDevice */
        case 75: if (a[3]) *(U *)(uintptr_t)a[3] = 0x80000001u; return 0;        /* CreateVertexShader handle */
        case 87: if (a[2]) *(U *)(uintptr_t)a[2] = 1; return 0;                  /* CreatePixelShader handle */
        }
        return 0; }
    case K_TEX: {
        if (s == 10) return 3;                                                    /* GetType = D3DRTYPE_TEXTURE */
        if (s == 13) return self->levels ? self->levels : 1;                     /* GetLevelCount */
        U n = a[1] < 12 ? a[1] : 0, lw = self->w >> n, lh = self->h >> n; if (!lw) lw = 1; if (!lh) lh = 1;
        if (s == 14 && a[2]) { fill_desc((U *)(uintptr_t)a[2], self, lw, lh); return 0; }                /* GetLevelDesc */
        if (s == 17) { self->dirty = 1; return 0; }                              /* UnlockRect */
        if (s != 15 && s != 16) return 0;
        if (!a[2]) return 0;
        ComTrace *o = self->level[n];
        if (!o) { o = tobj_new(K_SURF, lw, lh, 0); o->parent = self; o->fmt = self->fmt; o->usage = self->usage; o->pool = self->pool; self->level[n] = o; }
        if (s == 15) { *(void **)(uintptr_t)a[2] = o; obj_addref(self); }        /* GetSurfaceLevel */
        else lock_fill(o, lw, lh, (U *)(uintptr_t)a[2], (const I *)(uintptr_t)a[3]); /* LockRect */
        return 0; }
    case K_SURF:
        if (s == 7 && a[2]) {                                                                              /* GetContainer */
            ComTrace *c = self->parent ? (ComTrace *)self->parent : g_dev_obj;
            obj_addref(c); *(void **)(uintptr_t)a[2] = c; return 0; }
        if (s == 8 && a[1]) { fill_desc((U *)(uintptr_t)a[1], self, self->w, self->h); return 0; }       /* GetDesc */
        if (s == 9 && a[1]) { lock_fill(self, self->w, self->h, (U *)(uintptr_t)a[1], (const I *)(uintptr_t)a[2]); return 0; } /* LockRect */
        if (s == 10 && self->parent && ((ComTrace *)self->parent)->kind == K_TEX) ((ComTrace *)self->parent)->dirty = 1;
        return 0;
    case K_BUF:
        if (s == 11 && a[3]) {                                       /* Lock(offset, size, ppData, flags) */
            uint8_t *m = obj_mem(self, self->len + 64);
            *(void **)(uintptr_t)a[3] = m + (a[1] < self->len ? a[1] : 0); return 0; }
        if (s == 12) { self->dirty = 1; return 0; }                  /* Unlock */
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
static float g_cx, g_cy;   /* definisi sebenarnya di bagian input di bawah */
#ifdef CAN_EXEC
static void input_pump(void);
#endif
static ComTrace *g_di_mouse;
/* GetDeviceData (buffered): selalu 0 elemen */
static I WINAPI didev_GetDeviceData(ComTrace *self, U cb, void *dod, U *inout, U fl) { (void)self;(void)cb;(void)dod;(void)fl; if (inout) *inout = 0; return 0; }
static I WINAPI didev_GetDeviceState(ComTrace *self, U size, void *buf) {
    if (!buf) return 0x80070057; /* E_INVALIDARG */
    memset(buf, 0, size);
    if (self == g_di_mouse) {
        /* DIMOUSESTATE (16 byte) / DIMOUSESTATE2 (20 byte): lX,lY,lZ lalu rgbButtons[]. */
        static int px = -100000, py = -100000; static unsigned n_log;
#ifdef CAN_EXEC
        input_pump();
#endif
        int cx = (int)g_cx, cy = (int)g_cy;
        if (px == -100000) { px = cx; py = cy; }
        if (size >= 16) {
            I *d = (I *)buf; d[0] = cx - px; d[1] = cy - py; d[2] = 0;
            uint8_t *b = (uint8_t *)buf + 12; U nb = size - 12 > 8 ? 8 : size - 12;
            if (nb > 0) b[0] = g_key[1] ? 0x80 : 0;
            if (nb > 1) b[1] = g_key[2] ? 0x80 : 0;
            if ((g_key[1] || g_key[2]) && n_log++ < 10) fprintf(stderr, "[sl] DInput mouse: GetDeviceState(size=%u) tombol kiri=%d kanan=%d\n", size, g_key[1], g_key[2]);
        }
        px = cx; py = cy;
        return 0;
    }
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
    c->vtbl[10] = (void *)(uintptr_t)didev_GetDeviceData;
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
    (void)self;(void)unk;
    static int n_call;
    U d1 = rguid ? *(U *)rguid : 0; int idx = n_call++;
    int is_mouse = (d1 == 0x6F1D2B60u || d1 == 0x6F1D2B80u) || (d1 != 0x6F1D2B61u && d1 != 0x6F1D2B82u && idx == 1);
    ComTrace **slot = is_mouse ? &g_di_mouse : &g_di_keyboard;
    if (!*slot) *slot = didevice_new();
    (*slot)->refcount++;
    if (out) *out = *slot;
    TR("IDirectInput8::CreateDevice guid=%08x -> device %s stub\n", d1, is_mouse ? "mouse" : "keyboard");
    return 0;
}
static ComTrace *g_di8;
static I WINAPI w_DirectInput8Create(void *hinst, U version, void *riidltf, void **out, void *unk) {
    (void)hinst;(void)version;(void)riidltf;(void)unk;
    TR("DirectInput8Create -> objek stub (keyboard + mouse)\n");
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

/* Jendela fullscreen seukuran layar + konteks OpenGL ES 2.0 (renderer D3D8). */
static void ensure_sdl_window(void) {
    if (g_win) return;
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMECONTROLLER | SDL_INIT_AUDIO) != 0) {
        fprintf(stderr, "[sl] SDL_Init gagal: %s\n", SDL_GetError()); _exit(96);
    }
    SDL_DisplayMode dm;
    if (SDL_GetDesktopDisplayMode(0, &dm) == 0 && dm.w > 0 && dm.h > 0) { g_scr_w = dm.w; g_scr_h = dm.h; }
    fprintf(stderr, "[sl] video driver=%s layar=%dx%d\n", SDL_GetCurrentVideoDriver(), g_scr_w, g_scr_h);
    static const int depth[] = { 24, 16 };
    for (int i = 0; i < 2 && !g_glctx; i++) {
        SDL_GL_ResetAttributes();
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 2);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
        SDL_GL_SetAttribute(SDL_GL_RED_SIZE, 8); SDL_GL_SetAttribute(SDL_GL_GREEN_SIZE, 8); SDL_GL_SetAttribute(SDL_GL_BLUE_SIZE, 8);
        SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, depth[i]); SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
        g_win = SDL_CreateWindow("Secrets Of Six Seas", 0, 0, g_scr_w, g_scr_h, SDL_WINDOW_OPENGL | SDL_WINDOW_SHOWN | SDL_WINDOW_FULLSCREEN);
        if (g_win) g_glctx = SDL_GL_CreateContext(g_win);
        fprintf(stderr, "[sl] konteks GLES2 depth=%d: %s\n", depth[i], g_glctx ? "ok" : SDL_GetError());
        if (!g_glctx && g_win) { SDL_DestroyWindow(g_win); g_win = NULL; }
    }
    if (!g_win) g_win = SDL_CreateWindow("Secrets Of Six Seas", 0, 0, g_scr_w, g_scr_h, SDL_WINDOW_SHOWN | SDL_WINDOW_FULLSCREEN);
    if (!g_win) { fprintf(stderr, "[sl] SDL_CreateWindow gagal: %s\n", SDL_GetError()); _exit(96); }
    if (g_glctx) { SDL_GL_GetDrawableSize(g_win, &g_scr_w, &g_scr_h); SDL_GL_SetSwapInterval(1); }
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

#ifdef CAN_EXEC
/* ---- platform renderer: SDL2 + konteks OpenGL ES 2.0 ---- */
static void *plat_gl_proc(const char *name) { return SDL_GL_GetProcAddress(name); }
static int plat_gl_open(int *sw, int *sh) {
    ensure_sdl_window();
    if (!g_glctx) return 0;
    SDL_GL_MakeCurrent(g_win, g_glctx);
    g_win_w = (int)g_dev_obj->w; g_win_h = (int)g_dev_obj->h;      /* kursor dalam koordinat game */
    *sw = g_scr_w; *sh = g_scr_h; return 1;
}
static void plat_swap(void) {
    input_pump();                                    /* supaya SELECT+START & kursor tetap jalan */
    static U last, beat, bf; U now = ms_now();
    if (g_glctx) SDL_GL_SwapWindow(g_win);
    now = ms_now();
    if (now - beat >= 5000) {
        fprintf(stderr, "[sl][d3d8-beat] frame=%u t=%u ms fps=%.1f\n", g_frame, now, beat ? (g_frame - bf) * 1000.0 / (now - beat) : 0.0);
        beat = now; bf = g_frame;
    }
    if (now - last < 16) usleep((16 - (now - last)) * 1000);     /* batasi ~60 fps */
    last = ms_now();
}
static void plat_cursor(float *x, float *y, int *show) {
    static int off = -1; if (off < 0) off = getenv("SL_NOCURSOR") != NULL;
    *x = g_cx; *y = g_cy; *show = !off && g_cx >= 0;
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

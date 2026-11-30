/*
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
/* v4: GLES2 TIDAK di-link langsung lagi (-lGLESv2 dihapus dari compile) -
   box86 di device gagal resolve "libGLESv2.so.2" sbg dependency WAJIB saat
   startup proses (persis spt pesan "Error loading needed lib libGLESv2.so.2"
   -> proses mati SEBELUM main() jalan sama sekali, beda dgn OpenAL/vorbisfile
   yg cuma dlopen lazy dan aman kalau tidak ketemu). Semua simbol gl* di bawah
   di-resolve manual via dlopen+dlsym (sama persis pola OpenAL), supaya loader
   tetap bisa START walau nama/versi libGLESv2 di device berbeda - baru gagal
   (dgn pesan jelas) saat BENAR2 dipanggil kalau libnya tak ketemu. */
typedef unsigned int GLenum, GLuint, GLbitfield;
typedef int GLint, GLsizei, GLboolean;
typedef float GLfloat, GLclampf;
typedef char GLchar;
#define GL_COLOR_BUFFER_BIT 0x4000
#define GL_DEPTH_BUFFER_BIT 0x0100
#define GL_STENCIL_BUFFER_BIT 0x0400
#define GL_VERTEX_SHADER 0x8B31
#define GL_FRAGMENT_SHADER 0x8B30
#define GL_COMPILE_STATUS 0x8B81
#define GL_LINK_STATUS 0x8B82
#define GL_FLOAT 0x1406
#define GL_UNSIGNED_BYTE 0x1401
#define GL_UNSIGNED_SHORT 0x1403
#define GL_TRIANGLES 0x0004
#define GL_TEXTURE_2D 0x0DE1
#define GL_TEXTURE0 0x84C0
#define GL_RGBA 0x1908
#define GL_TEXTURE_MIN_FILTER 0x2801
#define GL_TEXTURE_MAG_FILTER 0x2800
#define GL_TEXTURE_WRAP_S 0x2802
#define GL_TEXTURE_WRAP_T 0x2803
#define GL_LINEAR 0x2601
#define GL_CLAMP_TO_EDGE 0x812F
#define GL_FALSE 0
#define GL_TRUE 1
#define GL_RENDERER 0x1F01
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
    void *level[12];                    /* tekstur: surface per mip level (dibuat sekali) */
    U gltex;                            /* K_TEX: GLuint texture id (0 = belum di-upload ke GPU) */
    int dirty;                          /* K_SURF: 1 kalau mem berubah sejak terakhir di-upload (diset di Unlock*) */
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



/* ---------------- state device D3D8 (disimpan supaya method Get* mengembalikan data/objek yang valid) ---------------- */
static U g_xf[300][16];                 /* VIEW=2, PROJ=3, TEX0-7=16..23, WORLD=256+n */
static U g_rs[256], g_tss[8][40], g_vp[6], g_mat[17], g_light[16][26], g_lighten[16];
static void *g_tex[8], *g_stream[16], *g_ib, *g_rt; static U g_stride[16], g_ibbase, g_vs, g_ps;
static ComTrace *g_bb, *g_zs;
static int xf_idx(U st) {
    if (st == 2) return 0; if (st == 3) return 1;
    if (st >= 16 && st < 24) return 2 + (int)(st - 16);
    if (st >= 256 && st < 256 + 280) return 10 + (int)(st - 256);
    return -1;
}
static void dev_state_init(U w, U h) {
    for (int i = 0; i < 300; i++) { memset(g_xf[i], 0, 64); g_xf[i][0] = g_xf[i][5] = g_xf[i][10] = g_xf[i][15] = 0x3f800000u; }
    g_vp[2] = w; g_vp[3] = h; g_vp[5] = 0x3f800000u;
}
static void ret_obj(U pp, void *o) { if (!pp) return; *(void **)(uintptr_t)pp = o; if (o) ((ComTrace *)o)->refcount++; }
/* return 1 kalau slot ditangani (hasil di *r) */
static int dev_state(int s, U *a, ComTrace *self, U *r) {
    U *p; *r = 0;
    switch (s) {
    case 16: case 32: case 31:
        if (s == 31) { if (a[1]) g_rt = (void *)(uintptr_t)a[1]; return 1; }
        if (!g_bb) { g_bb = tobj_new(K_SURF, self->w, self->h, 0); g_bb->fmt = 22; g_bb->usage = 1; g_bb->parent = self; }
        ret_obj(s == 16 ? a[3] : a[1], (s == 32 && g_rt) ? g_rt : (void *)g_bb); return 1;
    case 33:
        if (!g_zs) { g_zs = tobj_new(K_SURF, self->w, self->h, 0); g_zs->fmt = 80; g_zs->usage = 2; g_zs->parent = self; }
        ret_obj(a[1], g_zs); return 1;
    case 37: case 38: { int i = xf_idx(a[1]); p = (U *)(uintptr_t)a[2];
        if (i >= 0 && p) { if (s == 37) memcpy(g_xf[i], p, 64); else memcpy(p, g_xf[i], 64); } return 1; }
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
    case 60: if (a[1] < 8) ret_obj(a[2], g_tex[a[1]]); else if (a[2]) *(void **)(uintptr_t)a[2] = NULL; return 1;
    case 61: if (a[1] < 8) g_tex[a[1]] = (void *)(uintptr_t)a[2]; return 1;
    case 62: if (a[1] < 8 && a[2] < 40 && a[3]) *(U *)(uintptr_t)a[3] = g_tss[a[1]][a[2]]; return 1;
    case 63: if (a[1] < 8 && a[2] < 40) g_tss[a[1]][a[2]] = a[3]; return 1;
    case 76: g_vs = a[1]; return 1;
    case 77: if (a[1]) *(U *)(uintptr_t)a[1] = g_vs; return 1;
    case 88: g_ps = a[1]; return 1;
    case 89: if (a[1]) *(U *)(uintptr_t)a[1] = g_ps; return 1;
    case 83: if (a[1] < 16) { g_stream[a[1]] = (void *)(uintptr_t)a[2]; g_stride[a[1]] = a[3]; } return 1;
    case 84: if (a[1] < 16) { ret_obj(a[2], g_stream[a[1]]); if (a[3]) *(U *)(uintptr_t)a[3] = g_stride[a[1]]; }
             else { if (a[2]) *(void **)(uintptr_t)a[2] = NULL; if (a[3]) *(U *)(uintptr_t)a[3] = 0; } return 1;
    case 85: g_ib = (void *)(uintptr_t)a[1]; g_ibbase = a[2]; return 1;
    case 86: ret_obj(a[1], g_ib); if (a[2]) *(U *)(uintptr_t)a[2] = g_ibbase; return 1;
    }
    return 0;
}


/* ---- Resolver GLES2 via dlopen (lihat komentar panjang di atas blok include - alasan kenapa
   TIDAK link langsung -lGLESv2 lagi). Satu handle dlopen dicoba beberapa nama lib umum. ---- */
#ifdef CAN_EXEC
static void *g_gles2_h;
static void *gles2_sym(const char *n) {
    if (!g_gles2_h) {
        const char *cands[] = { "libGLESv2.so.2", "libGLESv2.so.1", "libGLESv2.so", "libGLESv2.so.0" };
        for (unsigned i = 0; i < sizeof cands / sizeof *cands && !g_gles2_h; i++)
            g_gles2_h = dlopen(cands[i], RTLD_NOW | RTLD_GLOBAL);
        if (!g_gles2_h) fprintf(stderr, "[sl][gl] !! libGLESv2 tidak ketemu (coba .so.2/.so.1/.so/.so.0) - render GLES2 TIDAK akan jalan\n");
        else fprintf(stderr, "[sl][gl] libGLESv2 dimuat via dlopen\n");
    }
    void *f = g_gles2_h ? dlsym(g_gles2_h, n) : NULL;
    if (!f) fprintf(stderr, "[sl][gl] !! simbol GLES2 tidak ada: %s\n", n);
    return f;
}
#define GLFN0(ret, name) static ret name(void) { typedef ret (*F)(void); static F f; if(!f) f=(F)gles2_sym(#name); if(f) return f(); return (ret)0; }
#define GLFN0V(name) static void name(void) { typedef void (*F)(void); static F f; if(!f) f=(F)gles2_sym(#name); if(f) f(); }
#define GLFN1(ret, name, t1) static ret name(t1 a) { typedef ret (*F)(t1); static F f; if(!f) f=(F)gles2_sym(#name); if(f) return f(a); return (ret)0; }
#define GLFN1V(name, t1) static void name(t1 a) { typedef void (*F)(t1); static F f; if(!f) f=(F)gles2_sym(#name); if(f) f(a); }
#define GLFN2V(name, t1, t2) static void name(t1 a, t2 b) { typedef void (*F)(t1,t2); static F f; if(!f) f=(F)gles2_sym(#name); if(f) f(a,b); }
#define GLFN3V(name, t1, t2, t3) static void name(t1 a, t2 b, t3 c) { typedef void (*F)(t1,t2,t3); static F f; if(!f) f=(F)gles2_sym(#name); if(f) f(a,b,c); }
#define GLFN4V(name, t1, t2, t3, t4) static void name(t1 a, t2 b, t3 c, t4 d) { typedef void (*F)(t1,t2,t3,t4); static F f; if(!f) f=(F)gles2_sym(#name); if(f) f(a,b,c,d); }
#define GLFN5V(name, t1, t2, t3, t4, t5) static void name(t1 a, t2 b, t3 c, t4 d, t5 e) { typedef void (*F)(t1,t2,t3,t4,t5); static F f; if(!f) f=(F)gles2_sym(#name); if(f) f(a,b,c,d,e); }
#define GLFN6V(name, t1, t2, t3, t4, t5, t6) static void name(t1 a, t2 b, t3 c, t4 d, t5 e, t6 g) { typedef void (*F)(t1,t2,t3,t4,t5,t6); static F f; if(!f) f=(F)gles2_sym(#name); if(f) f(a,b,c,d,e,g); }
#define GLFN9V(name, t1,t2,t3,t4,t5,t6,t7,t8,t9) static void name(t1 a,t2 b,t3 c,t4 d,t5 e,t6 g,t7 h,t8 i,t9 j) { typedef void (*F)(t1,t2,t3,t4,t5,t6,t7,t8,t9); static F f; if(!f) f=(F)gles2_sym(#name); if(f) f(a,b,c,d,e,g,h,i,j); }

GLFN1V(glClear, GLbitfield)
GLFN4V(glClearColor, GLfloat, GLfloat, GLfloat, GLfloat)
GLFN1V(glClearDepthf, GLfloat)
GLFN1V(glClearStencil, GLint)
static void glShaderSource(GLuint shader, GLsizei count, const char **string, const GLint *length) {
    typedef void (*F)(GLuint, GLsizei, const char **, const GLint *); static F f;
    if (!f) f = (F)gles2_sym("glShaderSource"); if (f) f(shader, count, string, length);
}
GLFN1V(glCompileShader, GLuint)
GLFN1(GLuint, glCreateShader, GLenum)
static void glGetShaderiv(GLuint shader, GLenum pname, GLint *params) {
    typedef void (*F)(GLuint, GLenum, GLint *); static F f; if (!f) f = (F)gles2_sym("glGetShaderiv"); if (f) f(shader, pname, params);
}
static void glGetShaderInfoLog(GLuint shader, GLsizei bufSize, GLsizei *length, char *infoLog) {
    typedef void (*F)(GLuint, GLsizei, GLsizei *, char *); static F f;
    if (!f) f = (F)gles2_sym("glGetShaderInfoLog"); if (f) f(shader, bufSize, length, infoLog);
}
GLFN0(GLuint, glCreateProgram)
GLFN2V(glAttachShader, GLuint, GLuint)
static void glBindAttribLocation(GLuint program, GLuint index, const char *name) {
    typedef void (*F)(GLuint, GLuint, const char *); static F f;
    if (!f) f = (F)gles2_sym("glBindAttribLocation"); if (f) f(program, index, name);
}
GLFN1V(glLinkProgram, GLuint)
static void glGetProgramiv(GLuint program, GLenum pname, GLint *params) {
    typedef void (*F)(GLuint, GLenum, GLint *); static F f; if (!f) f = (F)gles2_sym("glGetProgramiv"); if (f) f(program, pname, params);
}
static void glGetProgramInfoLog(GLuint program, GLsizei bufSize, GLsizei *length, char *infoLog) {
    typedef void (*F)(GLuint, GLsizei, GLsizei *, char *); static F f;
    if (!f) f = (F)gles2_sym("glGetProgramInfoLog"); if (f) f(program, bufSize, length, infoLog);
}
static GLint glGetUniformLocation(GLuint program, const char *name) {
    typedef GLint (*F)(GLuint, const char *); static F f; if (!f) f = (F)gles2_sym("glGetUniformLocation"); return f ? f(program, name) : -1;
}
static const char *glGetString_real(GLenum name) {
    typedef const char *(*F)(GLenum); static F f; if (!f) f = (F)gles2_sym("glGetString"); return f ? f(name) : NULL;
}
#define glGetString glGetString_real
GLFN1V(glUseProgram, GLuint)
static void glUniformMatrix4fv(GLint location, GLsizei count, GLboolean transpose, const GLfloat *value) {
    typedef void (*F)(GLint, GLsizei, GLboolean, const GLfloat *); static F f;
    if (!f) f = (F)gles2_sym("glUniformMatrix4fv"); if (f) f(location, count, transpose, value);
}
GLFN2V(glUniform1f, GLint, GLfloat)
GLFN2V(glUniform1i, GLint, GLint)
GLFN1V(glActiveTexture, GLenum)
GLFN2V(glBindTexture, GLenum, GLuint)
static void glGenTextures(GLsizei n, GLuint *textures) {
    typedef void (*F)(GLsizei, GLuint *); static F f; if (!f) f = (F)gles2_sym("glGenTextures"); if (f) f(n, textures);
}
GLFN3V(glTexParameteri, GLenum, GLenum, GLint)
static void glTexImage2D(GLenum target, GLint level, GLint internalformat, GLsizei width, GLsizei height,
                          GLint border, GLenum format, GLenum type, const void *pixels) {
    typedef void (*F)(GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void *); static F f;
    if (!f) f = (F)gles2_sym("glTexImage2D"); if (f) f(target, level, internalformat, width, height, border, format, type, pixels);
}
GLFN1V(glEnableVertexAttribArray, GLuint)
GLFN1V(glDisableVertexAttribArray, GLuint)
static void glVertexAttribPointer(GLuint index, GLint size, GLenum type, GLboolean normalized, GLsizei stride, const void *pointer) {
    typedef void (*F)(GLuint, GLint, GLenum, GLboolean, GLsizei, const void *); static F f;
    if (!f) f = (F)gles2_sym("glVertexAttribPointer"); if (f) f(index, size, type, normalized, stride, pointer);
}
GLFN3V(glDrawArrays, GLenum, GLint, GLsizei)
static void glDrawElements(GLenum mode, GLsizei count, GLenum type, const void *indices) {
    typedef void (*F)(GLenum, GLsizei, GLenum, const void *); static F f;
    if (!f) f = (F)gles2_sym("glDrawElements"); if (f) f(mode, count, type, indices);
}
GLFN4V(glViewport, GLint, GLint, GLsizei, GLsizei)
#endif /* CAN_EXEC */

#ifdef CAN_EXEC
/* ================================================================== */
/* BACKEND RENDER GLES2 - v3: SEBELUMNYA state D3D8 (transform, render  */
/* state, stream source, texture slot) sudah lengkap direkam (lihat     */
/* dev_state di atas), TAPI tidak pernah dipakai utk menggambar apa pun */
/* ke GPU - makanya window selalu hitam walau loader tidak crash. Di    */
/* sini ditambahkan shader GLES2 sederhana (GLES2 tidak punya fixed-    */
/* function spt GL1.1) + hook nyata ke BeginScene/EndScene/Clear/       */
/* DrawPrimitive/DrawIndexedPrimitive/Present, memakai data state yang  */
/* SUDAH direkam di atas (g_xf utk transform, g_rs utk render state,    */
/* g_tex utk texture slot, g_stream/g_ib utk vertex/index aktif).       */
/* ================================================================== */
static GLuint g_prog, g_cur_gltex_check;
static GLint g_loc_mvp, g_loc_usetex, g_loc_usecol;
static int g_scene_active;

static void mat4_mul(float *r, const float *a, const float *b) {
    float t[16];
    for (int c = 0; c < 4; c++) for (int row = 0; row < 4; row++)
        t[c*4+row] = a[0*4+row]*b[c*4+0] + a[1*4+row]*b[c*4+1] + a[2*4+row]*b[c*4+2] + a[3*4+row]*b[c*4+3];
    memcpy(r, t, sizeof t);
}
/* g_xf: idx 0=VIEW, 1=PROJ, 10+n=WORLD matrix n (game biasa cuma pakai WORLD 0) */
static void mat4_mvp(float *out) {
    float wv[16]; mat4_mul(wv, (float *)g_xf[0], (float *)g_xf[10]); mat4_mul(out, (float *)g_xf[1], wv);
}
static GLuint gl_compile(GLenum type, const char *src) {
    GLuint s = glCreateShader(type); glShaderSource(s, 1, &src, NULL); glCompileShader(s);
    GLint ok = 0; glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) { char log[512]; glGetShaderInfoLog(s, sizeof log, NULL, log); fprintf(stderr, "[sl][gl] shader compile gagal: %s\n", log); }
    return s;
}
static void gles2_init(void) {
    if (g_prog) return;
    static const char *vs =
        "attribute vec3 aPos; attribute vec2 aUV; attribute vec4 aCol;\n"
        "uniform mat4 uMVP; varying vec2 vUV; varying vec4 vCol;\n"
        "void main() { gl_Position = uMVP * vec4(aPos,1.0); vUV = aUV; vCol = aCol; }\n";
    static const char *fs =
        "precision mediump float; varying vec2 vUV; varying vec4 vCol;\n"
        "uniform sampler2D uTex; uniform float uUseTex; uniform float uUseCol;\n"
        "void main() {\n"
        "  vec4 c = mix(vec4(1.0), vCol, uUseCol);\n"
        "  vec4 t = mix(vec4(1.0), texture2D(uTex, vUV), uUseTex);\n"
        "  gl_FragColor = c * t;\n"
        "}\n";
    GLuint v = gl_compile(GL_VERTEX_SHADER, vs), f = gl_compile(GL_FRAGMENT_SHADER, fs);
    g_prog = glCreateProgram(); glAttachShader(g_prog, v); glAttachShader(g_prog, f);
    glBindAttribLocation(g_prog, 0, "aPos"); glBindAttribLocation(g_prog, 1, "aUV"); glBindAttribLocation(g_prog, 2, "aCol");
    glLinkProgram(g_prog);
    GLint ok = 0; glGetProgramiv(g_prog, GL_LINK_STATUS, &ok);
    if (!ok) { char log[512]; glGetProgramInfoLog(g_prog, sizeof log, NULL, log); fprintf(stderr, "[sl][gl] link gagal: %s\n", log); }
    g_loc_mvp = glGetUniformLocation(g_prog, "uMVP");
    g_loc_usetex = glGetUniformLocation(g_prog, "uUseTex");
    g_loc_usecol = glGetUniformLocation(g_prog, "uUseCol");
    fprintf(stderr, "[sl][gl] shader siap, program=%u renderer=%s\n", g_prog, (const char *)glGetString(GL_RENDERER));
}

/* ---- Decode DXT1/DXT3/DXT5 (BC1/2/3) ke RGBA8 - dipakai saat upload tekstur ke GL. ---- */
static void dxt_decode_block_colors(const uint8_t *blk, uint32_t out[16]) {
    uint16_t c0 = blk[0] | (blk[1] << 8), c1 = blk[2] | (blk[3] << 8);
    uint8_t r0=(c0>>11&31)*255/31, g0=(c0>>5&63)*255/63, b0=(c0&31)*255/31;
    uint8_t r1=(c1>>11&31)*255/31, g1=(c1>>5&63)*255/63, b1=(c1&31)*255/31;
    uint8_t pal[4][3] = {{r0,g0,b0},{r1,g1,b1},
        {(uint8_t)((2*r0+r1)/3),(uint8_t)((2*g0+g1)/3),(uint8_t)((2*b0+b1)/3)},
        {(uint8_t)((r0+2*r1)/3),(uint8_t)((g0+2*g1)/3),(uint8_t)((b0+2*b1)/3)}};
    U idx = blk[4] | (blk[5]<<8) | (blk[6]<<16) | (blk[7]<<24);
    for (int i = 0; i < 16; i++) { int p = (idx >> (i*2)) & 3; out[i] = pal[p][0] | (pal[p][1]<<8) | (pal[p][2]<<16) | 0xFF000000u; }
}
static uint8_t *decode_texture_rgba(const uint8_t *src, U w, U h, U fmt) {
    uint8_t *out = calloc((size_t)w * h, 4); if (!out) return NULL;
    if (fmt == 0x31545844u || fmt == 0x33545844u || fmt == 0x35545844u) { /* DXT1/3/5 */
        int bw = (w + 3) / 4, bh = (h + 3) / 4;
        int bsz = (fmt == 0x31545844u) ? 8 : 16;
        const uint8_t *p = src;
        for (int by = 0; by < bh; by++) for (int bx = 0; bx < bw; bx++, p += bsz) {
            uint32_t px[16];
            if (fmt == 0x31545844u) dxt_decode_block_colors(p, px);
            else {
                dxt_decode_block_colors(p + 8, px);
                if (fmt == 0x35545844u) {
                    uint8_t a0 = p[0], a1 = p[1]; uint64_t abits = 0; for (int k=0;k<6;k++) abits |= (uint64_t)p[2+k] << (8*k);
                    uint8_t apal[8]; apal[0]=a0; apal[1]=a1;
                    if (a0 > a1) for (int k=2;k<8;k++) apal[k] = (uint8_t)(((8-k)*a0 + (k-1)*a1)/7);
                    else { for (int k=2;k<6;k++) apal[k] = (uint8_t)(((6-k)*a0 + (k-1)*a1)/5); apal[6]=0; apal[7]=255; }
                    for (int i=0;i<16;i++) { int ai = (abits >> (i*3)) & 7; px[i] = (px[i] & 0xFFFFFFu) | ((U)apal[ai] << 24); }
                } else {
                    for (int i=0;i<16;i++) { int nib = (p[i/2] >> ((i&1)*4)) & 0xF; px[i] = (px[i] & 0xFFFFFFu) | ((U)(nib*17) << 24); }
                }
            }
            for (int yy = 0; yy < 4; yy++) for (int xx = 0; xx < 4; xx++) {
                U px_x = bx*4+xx, px_y = by*4+yy; if (px_x >= w || px_y >= h) continue;
                memcpy(out + (px_y*w+px_x)*4, &px[yy*4+xx], 4);
            }
        }
    } else if (fmt == 21 || fmt == 22 || fmt == 20) { /* A8R8G8B8 / X8R8G8B8 / R8G8B8 -> swap ke RGBA */
        U bpp = fmt == 20 ? 3 : 4;
        for (U y = 0; y < h; y++) for (U x = 0; x < w; x++) {
            const uint8_t *s = src + (y * w + x) * bpp; uint8_t *d = out + (y * w + x) * 4;
            d[0] = s[2]; d[1] = s[1]; d[2] = s[0]; d[3] = bpp == 4 ? s[3] : 0xFF;
        }
    } else {
        /* format tak dikenal: isi abu-abu terang drpd hitam polos, supaya kelihatan ADA tekstur
           (walau salah warna) drpd objek jadi tak terlihat sama sekali di layar. */
        memset(out, 0xC0, (size_t)w * h * 4);
    }
    return out;
}

/* Upload ulang tekstur ke GL kalau dirty (mem surface level-0 berubah sejak terakhir upload). */
static void tex_ensure_uploaded(ComTrace *t) {
    if (!t) return;
    ComTrace *lvl0 = (ComTrace *)t->level[0];
    if (!lvl0 || !lvl0->mem) return;
    if (t->gltex && !lvl0->dirty) return;
    if (!t->gltex) glGenTextures(1, &t->gltex);
    glBindTexture(GL_TEXTURE_2D, t->gltex);
    uint8_t *rgba = decode_texture_rgba(lvl0->mem, t->w, t->h, t->fmt);
    if (rgba) {
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, t->w, t->h, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        free(rgba);
    }
    lvl0->dirty = 0;
}

/* Gambar dari client-side vertex buffer (FVF umum: 0x112=XYZ+TEX1 20 byte/vtx,
   0x142=XYZ+DIFFUSE+TEX1 24 byte/vtx). g_stream[0]/g_stride[0] = stream aktif,
   diisi oleh SetStreamSource (case 83 di dev_state). */
static void gl_draw(U fvf, U start_vtx, U vtx_count, const uint16_t *idx, U idx_count) {
    void *vb = g_stream[0]; U stride = g_stride[0] ? g_stride[0] : 20;
    ComTrace *vbo = (ComTrace *)vb; if (!vbo || !vbo->mem) return;
    gles2_init(); glUseProgram(g_prog);
    float mvp[16]; mat4_mvp(mvp); glUniformMatrix4fv(g_loc_mvp, 1, GL_FALSE, mvp);
    int has_diffuse = (fvf & 0x40) != 0, has_tex1 = (fvf & 0x100) != 0;
    U off_diffuse = 12, off_tex = has_diffuse ? 16 : 12;
    glUniform1f(g_loc_usecol, has_diffuse ? 1.0f : 0.0f);
    ComTrace *tex = (ComTrace *)g_tex[0];
    glUniform1f(g_loc_usetex, (has_tex1 && tex) ? 1.0f : 0.0f);
    if (has_tex1 && tex) { tex_ensure_uploaded(tex); glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_2D, tex->gltex); glUniform1i(glGetUniformLocation(g_prog, "uTex"), 0); }
    const uint8_t *base = (const uint8_t *)vbo->mem + start_vtx * stride;
    glEnableVertexAttribArray(0); glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, stride, base);
    if (has_diffuse) { glEnableVertexAttribArray(2); glVertexAttribPointer(2, 4, GL_UNSIGNED_BYTE, GL_TRUE, stride, base + off_diffuse); }
    else glDisableVertexAttribArray(2);
    if (has_tex1) { glEnableVertexAttribArray(1); glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, stride, base + off_tex); }
    else glDisableVertexAttribArray(1);
    if (idx) glDrawElements(GL_TRIANGLES, idx_count, GL_UNSIGNED_SHORT, idx);
    else glDrawArrays(GL_TRIANGLES, 0, vtx_count);
    glDisableVertexAttribArray(0); glDisableVertexAttribArray(1); glDisableVertexAttribArray(2);
}




#endif /* CAN_EXEC */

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
static SDL_Window *g_win;
#endif
static void d3d_present(void) {
    g_frame++;
    if (g_frame == 1 || g_frame == 10 || g_frame == 100 || g_frame % 600 == 0) d3d_stat();
#ifdef CAN_EXEC
    if (g_win) { SDL_GL_SwapWindow(g_win); }   /* v3: TAMPILKAN frame yg baru digambar ke layar - sebelumnya tidak pernah di-swap */
    input_pump();                                    /* supaya SELECT+START tetap jalan */
    static U last, beat; U now = ms_now();
    if (now - beat >= 2000) { fprintf(stderr, "[sl][d3d8-beat] frame=%u t=%u ms\n", g_frame, now); beat = now; }
    if (now - last < 16) usleep((16 - (now - last)) * 1000);   /* ~60 fps, tidak ada vsync nyata */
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
    if (k == K_DEV && s == 15) { d3d_present(); return 0; }
    if (s == 0) { if (a[2]) *(void **)(uintptr_t)a[2] = self; self->refcount++; return 0; }
    if (s == 1) return (U)++self->refcount;
    if (s == 2) { self->refcount--; return (U)(self->refcount > 0 ? self->refcount : 0); }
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
                if (p) { memset(p, 0, 212); p[0] = 1; p[22] = p[23] = 2048; p[37] = p[38] = 8;
                         p[45] = p[46] = 0xFFFFF; p[47] = 16; }
                return 0;
        case 14: return 1;                                 /* GetAdapterMonitor */
        case 15: {                                         /* CreateDevice */
            U *pp = (U *)(uintptr_t)a[5];
            if (pp) fprintf(stderr, "[sl][d3d8-trace]   PresentParams: %ux%u fmt=%u nBB=%u msaa=%u swap=%u hwnd=%08x windowed=%u zbuf=%u zfmt=%u flags=%08x\n",
                            pp[0], pp[1], pp[2], pp[3], pp[4], pp[5], pp[6], pp[7], pp[8], pp[9], pp[10]);
            if (pp) { g_dev_obj->w = pp[0]; g_dev_obj->h = pp[1]; }
            dev_state_init(g_dev_obj->w, g_dev_obj->h);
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
        case 7: p = (U *)(uintptr_t)a[1]; if (p) { memset(p, 0, 212); p[0] = 1; p[22] = p[23] = 2048; p[37] = p[38] = 8;
                                                     p[45] = p[46] = 0xFFFFF; p[47] = 16; } return 0;
        case 8: p = (U *)(uintptr_t)a[1]; if (p) { p[0] = bw; p[1] = bh; p[2] = 60; p[3] = 22; } return 0;
        case 16: { ComTrace *o = out_obj(a[3], K_SURF, bw, bh, 0); if (o) { o->fmt = 22; o->parent = self; } return 0; } /* GetBackBuffer */
        case 20: { ComTrace *o = out_obj(a[7], K_TEX, a[1], a[2], 0); if (o) { o->usage = a[4]; o->fmt = a[5]; o->pool = a[6]; } return 0; } /* CreateTexture */
        case 21: out_obj(a[8], K_TEX, a[1], a[2], 0); return 0;                  /* CreateVolumeTexture */
        case 22: out_obj(a[6], K_TEX, a[1], a[1], 0); return 0;                  /* CreateCubeTexture */
        case 23: { ComTrace *o = out_obj(a[5], K_BUF, 0, 0, a[1]); if (o) o->fmt = a[3]; return 0; } /* CreateVertexBuffer: a[3]=FVF, disimpan di field fmt (dipakai lg G_BUF) */
        case 24: out_obj(a[5], K_BUF, 0, 0, a[1]); return 0;                     /* CreateIndexBuffer */
        case 25: { ComTrace *o = out_obj(a[6], K_SURF, a[1], a[2], 0); if (o) { o->fmt = a[3]; o->usage = 1; o->parent = self; } return 0; } /* CreateRenderTarget */
        case 26: { ComTrace *o = out_obj(a[5], K_SURF, a[1], a[2], 0); if (o) { o->fmt = a[3]; o->usage = 2; o->parent = self; } return 0; } /* CreateDepthStencilSurface */
        case 27: { ComTrace *o = out_obj(a[4], K_SURF, a[1], a[2], 0); if (o) { o->fmt = a[3]; o->pool = 3; o->parent = self; } return 0; } /* CreateImageSurface */
        case 32: case 33: { ComTrace *o = out_obj(a[1], K_SURF, bw, bh, 0); if (o) { o->fmt = (s == 32) ? 22 : 80; o->parent = self; } return 0; } /* GetRenderTarget / GetDepthStencil */
        case 57: if (a[2]) *(U *)(uintptr_t)a[2] = 1; return 0;                  /* CreateStateBlock token */
        case 60: if (a[2]) *(void **)(uintptr_t)a[2] = NULL; return 0;           /* GetTexture */
        case 75: if (a[3]) *(U *)(uintptr_t)a[3] = 1; return 0;                  /* CreateVertexShader handle */
        case 87: if (a[2]) *(U *)(uintptr_t)a[2] = 1; return 0;                  /* CreatePixelShader handle */
        /* ---- v3/v4: render NYATA lewat GLES2 (sebelumnya semua ini no-op). Dibungkus
           blok CAN_EXEC supaya mode DRYRUN tetap bisa dikompilasi - DRYRUN hanya
           perlu parsing PE/import, tidak perlu render nyata sama sekali. v4: semua
           simbol gl* di-resolve via dlopen (lihat gles2_sym), tidak link -lGLESv2
           langsung lagi. ---- */
#ifdef CAN_EXEC
        case 34: gles2_init(); g_scene_active = 1; return 0;                     /* BeginScene */
        case 35: g_scene_active = 0; return 0;                                  /* EndScene */
        case 36: {                                                              /* Clear */
            U flags = a[2]; GLbitfield mask = 0;
            if (flags & 1) mask |= GL_COLOR_BUFFER_BIT; if (flags & 2) mask |= GL_DEPTH_BUFFER_BIT; if (flags & 4) mask |= GL_STENCIL_BUFFER_BIT;
            U color = a[4]; glClearColor(((color>>16)&0xFF)/255.0f, ((color>>8)&0xFF)/255.0f, (color&0xFF)/255.0f, ((color>>24)&0xFF)/255.0f);
            float zf; memcpy(&zf, &a[5], 4); glClearDepthf(zf); glClearStencil((int)a[6]);
            if (mask) glClear(mask);
            return 0; }
        case 70: { U ptype = a[1], startv = a[2], cnt = a[3];                    /* DrawPrimitive */
            U vtxcnt = ptype == 4 ? cnt * 3 : cnt + 2;                          /* 4=TRIANGLELIST, lain diasumsikan TRIANGLESTRIP/FAN */
            ComTrace *vb = (ComTrace *)g_stream[0]; U fvf = vb ? vb->fmt : 0x112;
            gl_draw(fvf, startv, vtxcnt, NULL, 0); return 0; }
        case 71: { U startidx = a[4], primcnt = a[5];                           /* DrawIndexedPrimitive */
            ComTrace *vb = (ComTrace *)g_stream[0]; U fvf = vb ? vb->fmt : 0x112;
            if (g_ib) { ComTrace *ib = (ComTrace *)g_ib; if (ib->mem) gl_draw(fvf, 0, 0, (const uint16_t *)ib->mem + startidx + g_ibbase, primcnt * 3); }
            return 0; }
#endif /* CAN_EXEC */
        }
        return 0; }
    case K_TEX: {
        U lv = a[1] < 12 ? a[1] : 0, lw = self->w >> lv, lh = self->h >> lv; if (!lw) lw = 1; if (!lh) lh = 1;
        if (s == 14 && a[2]) { fill_desc((U *)(uintptr_t)a[2], self, lw, lh); return 0; }                /* GetLevelDesc */
        if (s == 15) {                                                                                     /* GetSurfaceLevel */
            U n = a[1] < 12 ? a[1] : 0; lw = self->w >> n; lh = self->h >> n; if (!lw) lw = 1; if (!lh) lh = 1;
            if (!a[2]) return 0;
            ComTrace *o = self->level[n];
            if (!o) { o = out_obj(a[2], K_SURF, lw, lh, 0); o->parent = self; o->fmt = self->fmt; o->usage = self->usage; o->pool = self->pool; self->level[n] = o; }
            else { o->refcount++; *(void **)(uintptr_t)a[2] = o; }
            self->refcount++; return 0; }
        if (s == 16 && a[2]) {                                                                             /* LockRect: lewat surface level-nya */
            U n = a[1] < 12 ? a[1] : 0; lw = self->w >> n; lh = self->h >> n; if (!lw) lw = 1; if (!lh) lh = 1;
            ComTrace *o = self->level[n];
            if (!o) { o = tobj_new(K_SURF, lw, lh, 0); o->parent = self; o->fmt = self->fmt; o->usage = self->usage; o->pool = self->pool; self->level[n] = o; }
            lock_fill(o, lw, lh, (U *)(uintptr_t)a[2], (const I *)(uintptr_t)a[3]); return 0; }
        return 0; }
    case K_SURF:
        if (s == 7 && a[2]) {                                                                              /* GetContainer */
            ComTrace *c = self->parent ? (ComTrace *)self->parent : g_dev_obj;
            c->refcount++; *(void **)(uintptr_t)a[2] = c; return 0; }
        if (s == 8 && a[1]) { fill_desc((U *)(uintptr_t)a[1], self, self->w, self->h); return 0; }       /* GetDesc */
        if (s == 9 && a[1]) { lock_fill(self, self->w, self->h, (U *)(uintptr_t)a[1], (const I *)(uintptr_t)a[2]); return 0; } /* LockRect */
        if (s == 10) { self->dirty = 1; return 0; }                                                       /* UnlockRect: tandai dirty utk upload lazy ke GL */
        return 0;
    case K_BUF:
        if (s == 11 && a[3]) {                                       /* Lock(offset, size, ppData, flags) */
            uint8_t *m = obj_mem(self, self->len + 64);
            *(void **)(uintptr_t)a[3] = m + (a[1] < self->len ? a[1] : 0); return 0; }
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
/* g_win sudah dideklarasikan lebih awal (forward decl sebelum d3d_present) */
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

/* Game ini tidak punya window OpenGL (tidak ada import OPENGL32), jadi
   window dibuat TANPA flag SDL_WINDOW_OPENGL - cukup window biasa, karena
   backend render masih trace-only (D3D8). Saat backend GLES2 sungguhan
   ditulis nanti, baris SDL_WINDOW_OPENGL + SDL_GL_CreateContext perlu
   diaktifkan kembali seperti di ensure_sdl_window loader Luxor. */
static SDL_GLContext g_real_glctx;
static void ensure_sdl_window(void) {
    if (g_win) return;
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMECONTROLLER | SDL_INIT_AUDIO) != 0) {
        fprintf(stderr, "[sl] SDL_Init gagal: %s\n", SDL_GetError()); _exit(96);
    }
    SDL_DisplayMode dm;
    if (SDL_GetDesktopDisplayMode(0, &dm) == 0 && dm.w > 0 && dm.h > 0) { g_scr_w = dm.w; g_scr_h = dm.h; }
    fprintf(stderr, "[sl] video driver=%s layar=%dx%d\n", SDL_GetCurrentVideoDriver(), g_scr_w, g_scr_h);
    /* v3: window SEKARANG dibuat DENGAN context GLES2 sungguhan - backend render
       D3D8->GLES2 butuh ini (sebelumnya window dibuat tanpa GL sama sekali,
       makanya layar selalu hitam meski loader tidak crash). */
    static const struct { int es, r, g, b, a, depth; } cfg[] = {
        {1, 8,8,8,8, 24}, {1, 8,8,8,0, 16}, {1, 5,6,5,0, 16}, {0, 8,8,8,8, 24} };
    for (int i = 0; i < 4 && !g_real_glctx; i++) {
        SDL_GL_ResetAttributes();
        if (cfg[i].es) {
            SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
            SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 2);
            SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
        }
        SDL_GL_SetAttribute(SDL_GL_RED_SIZE, cfg[i].r); SDL_GL_SetAttribute(SDL_GL_GREEN_SIZE, cfg[i].g);
        SDL_GL_SetAttribute(SDL_GL_BLUE_SIZE, cfg[i].b); SDL_GL_SetAttribute(SDL_GL_ALPHA_SIZE, cfg[i].a);
        SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, cfg[i].depth); SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
        g_win = SDL_CreateWindow("Secrets Of Six Seas", 0, 0, g_scr_w, g_scr_h, SDL_WINDOW_OPENGL | SDL_WINDOW_FULLSCREEN);
        if (g_win) g_real_glctx = SDL_GL_CreateContext(g_win);
        fprintf(stderr, "[sl] GL cfg %d (es=%d rgba=%d%d%d%d depth=%d): %s\n", i, cfg[i].es,
                cfg[i].r, cfg[i].g, cfg[i].b, cfg[i].a, cfg[i].depth, g_real_glctx ? "ok" : SDL_GetError());
        if (!g_real_glctx && g_win) { SDL_DestroyWindow(g_win); g_win = NULL; }
    }
    if (!g_win || !g_real_glctx) { fprintf(stderr, "[sl] semua konfigurasi GL gagal\n"); fflush(NULL); _exit(96); }
    SDL_GL_GetDrawableSize(g_win, &g_scr_w, &g_scr_h);
    SDL_GL_SetSwapInterval(1);
    glViewport(0, 0, g_scr_w, g_scr_h);
    TR("window SDL + GLES2 context siap %dx%d (renderer=%s)\n", g_scr_w, g_scr_h, (const char *)glGetString(GL_RENDERER));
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

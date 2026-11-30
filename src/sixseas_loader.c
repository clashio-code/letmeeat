/* ==================================================================== */
/* PENGGANTI di sixseas_loader.c: dari baris                              */
/*     #define D3D_MAXMETHODS 64                                          */
/* sampai (termasuk) baris                                                */
/*     static void *WINAPI w_Direct3DCreate8(U ver) { return d3d8_Create(ver); } */
/* (kira2 baris 737-818). Bagian DINPUT8 di bawahnya TIDAK perlu diubah.  */
/*                                                                        */
/* Yang diperbaiki:                                                       */
/*  1. [this] harus menunjuk ke VTABLE (lpVtbl), bukan ke fungsi.         */
/*  2. Vtable 64 slot -> 100 (IDirect3DDevice8 punya 97 slot).            */
/*  3. Daftar nama slot IDirect3DDevice8 diperbaiki (urutan sebelumnya    */
/*     kurang GetDirect3D/GetDeviceCaps/GetDisplayMode/dst).              */
/*  4. Tiap slot punya thunk stdcall dgn jumlah argumen yang BENAR        */
/*     (ret N), jadi stack game tidak rusak.                              */
/*  5. Method yang mengembalikan objek (CreateTexture, GetBackBuffer,     */
/*     CreateVertexBuffer, dst) mengembalikan objek trace, bukan NULL.    */
/* ==================================================================== */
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
static void out_obj(U p, int kind, U w, U h, U len) { if (p) *(void **)(uintptr_t)p = tobj_new(kind, w, h, len); }
static void *obj_mem(ComTrace *c, U bytes) { if (!c->mem) c->mem = calloc(1, bytes ? bytes : 16); return c->mem; }

/* dipanggil dari thunk (cdecl): a[0]=this, a[1..]=argumen asli game */
static U CDECL_ tdispatch(TCtx *cx, U *a) {
    ComTrace *self = (ComTrace *)(uintptr_t)a[0];
    int k = cx->kind, s = cx->slot;
    if (s > 2 && g_d3d_log_count++ < 1500) {
        fprintf(stderr, "[sl][d3d8-trace] %s::%s [slot %d] this=%p args=%08x %08x %08x %08x %08x %08x\n",
                kind_name[k], cx->name, s, (void *)self, a[1], a[2], a[3], a[4], a[5], a[6]);
    }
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
            if (!g_dev_obj) g_dev_obj = tobj_new(K_DEV, pp ? pp[0] : 640, pp ? pp[1] : 480, 0);
            if (a[6]) *(void **)(uintptr_t)a[6] = g_dev_obj;
            return 0; }
        }
        return 0;
    case K_DEV: {
        U bw = self->w ? self->w : 640, bh = self->h ? self->h : 480;
        switch (s) {
        case 4: return 64u << 20;                          /* GetAvailableTextureMem */
        case 6: if (a[1]) *(void **)(uintptr_t)a[1] = g_d3d_obj; return 0;
        case 7: p = (U *)(uintptr_t)a[1]; if (p) { memset(p, 0, 212); p[0] = 1; p[22] = p[23] = 2048; p[37] = p[38] = 8;
                                                     p[45] = p[46] = 0xFFFFF; p[47] = 16; } return 0;
        case 8: p = (U *)(uintptr_t)a[1]; if (p) { p[0] = bw; p[1] = bh; p[2] = 60; p[3] = 22; } return 0;
        case 16: out_obj(a[3], K_SURF, bw, bh, 0); return 0;                     /* GetBackBuffer */
        case 20: out_obj(a[7], K_TEX, a[1], a[2], 0); return 0;                  /* CreateTexture */
        case 21: out_obj(a[8], K_TEX, a[1], a[2], 0); return 0;                  /* CreateVolumeTexture */
        case 22: out_obj(a[6], K_TEX, a[1], a[1], 0); return 0;                  /* CreateCubeTexture */
        case 23: out_obj(a[5], K_BUF, 0, 0, a[1]); return 0;                     /* CreateVertexBuffer */
        case 24: out_obj(a[5], K_BUF, 0, 0, a[1]); return 0;                     /* CreateIndexBuffer */
        case 25: out_obj(a[6], K_SURF, a[1], a[2], 0); return 0;                 /* CreateRenderTarget */
        case 26: out_obj(a[5], K_SURF, a[1], a[2], 0); return 0;                 /* CreateDepthStencilSurface */
        case 27: out_obj(a[4], K_SURF, a[1], a[2], 0); return 0;                 /* CreateImageSurface */
        case 32: case 33: out_obj(a[1], K_SURF, bw, bh, 0); return 0;            /* GetRenderTarget / GetDepthStencil */
        case 57: if (a[2]) *(U *)(uintptr_t)a[2] = 1; return 0;                  /* CreateStateBlock token */
        case 60: if (a[2]) *(void **)(uintptr_t)a[2] = NULL; return 0;           /* GetTexture */
        case 75: if (a[3]) *(U *)(uintptr_t)a[3] = 1; return 0;                  /* CreateVertexShader handle */
        case 87: if (a[2]) *(U *)(uintptr_t)a[2] = 1; return 0;                  /* CreatePixelShader handle */
        }
        return 0; }
    case K_TEX:
        if (s == 14 && a[2]) { p = (U *)(uintptr_t)a[2]; memset(p, 0, 32); p[6] = self->w; p[7] = self->h; return 0; }
        if (s == 15) { out_obj(a[2], K_SURF, self->w, self->h, 0); return 0; }
        if (s == 16 && a[2]) { p = (U *)(uintptr_t)a[2]; p[0] = self->w * 4; p[1] = (U)(uintptr_t)obj_mem(self, self->w * self->h * 4 + 64); return 0; }
        return 0;
    case K_SURF:
        if (s == 8 && a[1]) { p = (U *)(uintptr_t)a[1]; memset(p, 0, 32); p[6] = self->w; p[7] = self->h; return 0; }
        if (s == 9 && a[1]) { p = (U *)(uintptr_t)a[1]; p[0] = self->w * 4; p[1] = (U)(uintptr_t)obj_mem(self, self->w * self->h * 4 + 64); return 0; }
        return 0;
    case K_BUF:
        if (s == 11 && a[3]) { *(void **)(uintptr_t)a[3] = obj_mem(self, self->len + 64); return 0; }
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

static void *WINAPI d3d8_Create(U ver) {
    TR("Direct3DCreate8(%u) -> objek trace (bukan render sungguhan)\n", ver);
    if (!g_d3d_obj) g_d3d_obj = tobj_new(K_D3D, 0, 0, 0);
    return g_d3d_obj;
}
static void *WINAPI w_Direct3DCreate8(U ver) { return d3d8_Create(ver); }

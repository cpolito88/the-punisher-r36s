/*
 * d3d8.c - Direct3D 8: IDirect3D8 and IDirect3DDevice8 (adapter, caps, device, state).
 *
 * The device keeps all the state the game sets and creates the resources with their memory (d3d8_res.c);
 * draws and Present go to the GLES2 renderer (d3d8_gl.c), which reads that state.
 * Convention: stdcall methods, A32(0) = this, arguments from A32(1); RET(value, arguments + 1).
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "recomp_types.h"
#include "win32hle.h"
#include "d3d8_internal.h"
#include "shims.h"

#define ARGS(n) ((n) + 1)
static int g_trace_on = -1;
int d3d8_trace(void) { if (g_trace_on < 0) g_trace_on = getenv("PUNISHER_D3DTRACE") != NULL; return g_trace_on; }
#define TRACE(...) do { if (d3d8_trace()) fprintf(stderr, "[d3d8] " __VA_ARGS__); } while (0)

static void fput(uint32_t va, float f) { memcpy(hle_ptr(va), &f, 4); }

/* ------------------------------------------------------------------ adapter display modes */
static const uint32_t g_modes[][2] = { {640, 480}, {800, 600}, {1024, 768}, {1280, 720}, {1280, 960}, {1600, 1200} };
#define N_MODES (sizeof g_modes / sizeof g_modes[0])

static void write_mode(uint32_t out, uint32_t w, uint32_t h) {
    MEM32(out + 0) = w; MEM32(out + 4) = h; MEM32(out + 8) = 60; MEM32(out + 12) = FMT_X8R8G8B8;
}

/* ------------------------------------------------------------------ caps (D3DCAPS8, 53 4-byte fields) */
static void write_caps(uint32_t c) {
    memset(hle_ptr(c), 0, 212);
    uint32_t i = 0;
#define D(v) MEM32(c + 4u * i++) = (uint32_t)(v)
#define F(v) fput(c + 4u * i++, (float)(v))
    D(1);                       /* DeviceType HAL */
    D(0);                       /* AdapterOrdinal */
    D(0x00020000);              /* Caps: READ_SCANLINE */
    D(0x30020000);              /* Caps2: FULLSCREENGAMMA, CANMANAGERESOURCE, DYNAMICTEXTURES */
    D(0x00000020);              /* Caps3: ALPHA_FULLSCREEN_FLIP_OR_DISCARD */
    D(0x80000001);              /* PresentationIntervals: ONE, IMMEDIATE */
    D(0x00000003);              /* CursorCaps */
    D(0x001BBFF0);              /* DevCaps: memories, DRAWPRIMITIVES2(EX), HWTRANSFORMANDLIGHT, HWRASTERIZATION, PUREDEVICE */
    D(0x000008F2);              /* PrimitiveMiscCaps: MASKZ, CULL*, COLORWRITEENABLE, BLENDOP */
    D(0x00773191);              /* RasterCaps: DITHER, ZTEST, FOG*, MIPMAPLODBIAS, ZBIAS, ANISOTROPY, WFOG, ZFOG */
    D(0x000000FF);              /* ZCmpCaps */
    D(0x00001FFF);              /* SrcBlendCaps */
    D(0x00001FFF);              /* DestBlendCaps */
    D(0x000000FF);              /* AlphaCmpCaps */
    D(0x00084208);              /* ShadeCaps */
    D(0x00014C07);              /* TextureCaps: PERSPECTIVE, POW2, ALPHA, PROJECTED, CUBEMAP, MIPMAP, MIPCUBEMAP */
    D(0x07030700);              /* TextureFilterCaps */
    D(0x07030700);              /* CubeTextureFilterCaps */
    D(0x03030300);              /* VolumeTextureFilterCaps */
    D(0x0000003F);              /* TextureAddressCaps */
    D(0x0000003F);              /* VolumeTextureAddressCaps */
    D(0x0000001F);              /* LineCaps */
    D(2048); D(2048);           /* MaxTextureWidth/Height */
    D(256);                     /* MaxVolumeExtent */
    D(8192);                    /* MaxTextureRepeat */
    D(2048);                    /* MaxTextureAspectRatio */
    D(8);                       /* MaxAnisotropy */
    F(1e10);                    /* MaxVertexW */
    F(-1e8); F(-1e8); F(1e8); F(1e8); /* GuardBand */
    F(0);                       /* ExtentsAdjust */
    D(0x000000FF);              /* StencilCaps */
    D(0x00100008);              /* FVFCaps: 8 texture coordinates, PSIZE */
    D(0x03FFFFFF);              /* TextureOpCaps */
    D(8);                       /* MaxTextureBlendStages */
    D(4);                       /* MaxSimultaneousTextures */
    D(0x0000007B);              /* VertexProcessingCaps */
    D(8);                       /* MaxActiveLights */
    D(6);                       /* MaxUserClipPlanes */
    D(4);                       /* MaxVertexBlendMatrices */
    D(0);                       /* MaxVertexBlendMatrixIndex */
    F(64);                      /* MaxPointSize */
    D(0x000FFFFF);              /* MaxPrimitiveCount */
    D(0x000FFFFF);              /* MaxVertexIndex */
    D(16);                      /* MaxStreams */
    D(255);                     /* MaxStreamStride */
    D(0xFFFE0101);              /* VertexShaderVersion 1.1 */
    D(96);                      /* MaxVertexShaderConst */
    D(0xFFFF0101);              /* PixelShaderVersion 1.1 (the game's 7 pixel shaders are ps_1_1) */
    F(1.0);                     /* MaxPixelShaderValue */
#undef D
#undef F
}

static int format_ok(uint32_t f) {
    switch (f) {
    case FMT_A8R8G8B8: case FMT_X8R8G8B8: case FMT_R5G6B5: case FMT_X1R5G5B5: case FMT_A1R5G5B5:
    case FMT_A4R4G4B4: case FMT_A8: case FMT_L8: case FMT_A8L8: case FMT_V8U8: case FMT_Q8W8V8U8:
    case FMT_D16: case FMT_D16_LOCKABLE: case FMT_D24S8: case FMT_D24X8: case FMT_D32:
    case FMT_DXT1: case FMT_DXT2: case FMT_DXT3: case FMT_DXT4: case FMT_DXT5:
        return 1;
    }
    return 0;
}

/* ------------------------------------------------------------------ IDirect3D8 */
static uint32_t g_d3d;     /* the only IDirect3D8 */

static void d3d8_Direct3DCreate8(void) {                 /* (SDKVersion) */
    uint32_t sdk = A32(0);
    if (!g_d3d) g_d3d = hle_com_new(d3d8_vt_d3d(), 16);
    else MEM32(g_d3d + 4)++;
    fprintf(stderr, "[d3d8] Direct3DCreate8(SDK %u) -> 0x%08X\n", sdk, g_d3d);
    RET(g_d3d, 1);
}

void d3d8_IDirect3D8_QueryInterface(void) { hle_com_QueryInterface(); }
void d3d8_IDirect3D8_AddRef(void)  { uint32_t s = A32(0); RET(++MEM32(s + 4), 1); }
void d3d8_IDirect3D8_Release(void) { uint32_t s = A32(0); uint32_t n = MEM32(s + 4) ? --MEM32(s + 4) : 0; RET(n, 1); }
void d3d8_IDirect3D8_GetAdapterCount(void) { RET(1, ARGS(0)); }

void d3d8_IDirect3D8_GetAdapterIdentifier(void) {        /* (Adapter, Flags, D3DADAPTER_IDENTIFIER8*) */
    uint32_t out = A32(3);
    if (A32(1) != 0 || !out) RET(D3DERR_INVALIDCALL, ARGS(3));
    memset(hle_ptr(out), 0, 1068);
    strcpy(hle_ptr(out), "punisher-port.dll");
    strcpy(hle_ptr(out + 512), "Punisher port D3D8 (OpenGL ES)");
    MEM32(out + 1024) = 0x0001000A; MEM32(out + 1028) = 0x00060000;  /* DriverVersion 6.0.10.1 */
    MEM32(out + 1032) = 0x10DE;      /* VendorId: NVIDIA, like the recommended card (GeForce 4) */
    MEM32(out + 1036) = 0x0250;      /* DeviceId: GeForce4 Ti */
    MEM32(out + 1064) = 1;           /* WHQLLevel */
    RET(D3D_OK, ARGS(3));
}

void d3d8_IDirect3D8_GetAdapterModeCount(void) { RET(A32(1) == 0 ? N_MODES : 0, ARGS(1)); }

void d3d8_IDirect3D8_EnumAdapterModes(void) {            /* (Adapter, Mode, D3DDISPLAYMODE*) */
    uint32_t mode = A32(2), out = A32(3);
    if (A32(1) != 0 || mode >= N_MODES || !out) RET(D3DERR_INVALIDCALL, ARGS(3));
    write_mode(out, g_modes[mode][0], g_modes[mode][1]);
    RET(D3D_OK, ARGS(3));
}

void d3d8_IDirect3D8_GetAdapterDisplayMode(void) {       /* (Adapter, D3DDISPLAYMODE*) */
    if (!A32(2)) RET(D3DERR_INVALIDCALL, ARGS(2));
    write_mode(A32(2), 1024, 768);
    RET(D3D_OK, ARGS(2));
}

void d3d8_IDirect3D8_CheckDeviceType(void) { RET(D3D_OK, ARGS(5)); }

void d3d8_IDirect3D8_CheckDeviceFormat(void) {           /* (Adapter, DevType, AdapterFmt, Usage, RType, CheckFmt) */
    uint32_t f = A32(6);
    TRACE("CheckDeviceFormat(usage 0x%X, type %u, format 0x%X) -> %s\n", A32(4), A32(5), f, format_ok(f) ? "OK" : "no");
    RET(format_ok(f) ? D3D_OK : D3DERR_NOTAVAILABLE, ARGS(6));
}

void d3d8_IDirect3D8_CheckDeviceMultiSampleType(void) { RET(A32(5) == 0 ? D3D_OK : D3DERR_NOTAVAILABLE, ARGS(5)); }
void d3d8_IDirect3D8_CheckDepthStencilMatch(void)     { RET(D3D_OK, ARGS(5)); }

void d3d8_IDirect3D8_GetDeviceCaps(void) {               /* (Adapter, DevType, D3DCAPS8*) */
    if (!A32(3)) RET(D3DERR_INVALIDCALL, ARGS(3));
    write_caps(A32(3));
    TRACE("IDirect3D8::GetDeviceCaps(adapter %u, tipo %u) -> 0x%08X, DevCaps 0x%08X\n", A32(1), A32(2), A32(3), MEM32(A32(3) + 28));
    RET(D3D_OK, ARGS(3));
}

void d3d8_IDirect3D8_GetAdapterMonitor(void) { RET(0x00010001u, ARGS(1)); }

/* ------------------------------------------------------------------ device: state */
d3ddev g_d3d8dev;                    /* the game creates a single device */
#define DEV (&g_d3d8dev)

uint32_t d3d8_res_surface(uint32_t w, uint32_t h, uint32_t fmt, uint32_t usage);

static const float g_identity[16] = { 1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1 };

static void reset_state(uint32_t w, uint32_t h) {
    DEV->state_ver++; DEV->xform_ver++;
    for (int i = 0; i < 512; i++) memcpy(DEV->transform[i], g_identity, sizeof g_identity);
    memset(DEV->rs, 0, sizeof DEV->rs);
    DEV->nlights = 0;
    DEV->rs[7] = 1;      /* ZENABLE */
    DEV->rs[8] = 3;      /* FILLMODE solid */
    DEV->rs[9] = 2;      /* SHADEMODE gouraud */
    DEV->rs[14] = 1;     /* ZWRITEENABLE */
    DEV->rs[19] = 2;     /* SRCBLEND one */
    DEV->rs[22] = 3;     /* CULLMODE ccw */
    DEV->rs[23] = 4;     /* ZFUNC lessequal */
    DEV->rs[25] = 8;     /* ALPHAFUNC always */
    DEV->rs[137] = 1;    /* LIGHTING */
    DEV->rs[141] = 1;    /* COLORVERTEX */
    DEV->rs[142] = 1;    /* LOCALVIEWER */
    DEV->rs[145] = 1;    /* DIFFUSEMATERIALSOURCE color1 */
    DEV->rs[146] = 2;    /* SPECULARMATERIALSOURCE color2 */
    DEV->rs[168] = 0x0000000F; /* COLORWRITEENABLE */
    memset(DEV->tss, 0, sizeof DEV->tss);
    for (int s = 0; s < 8; s++) {
        DEV->tss[s][1] = s == 0 ? 4 : 1;  /* COLOROP: modulate / disable */
        DEV->tss[s][2] = 2;               /* COLORARG1 texture */
        DEV->tss[s][3] = 1;               /* COLORARG2 current */
        DEV->tss[s][4] = s == 0 ? 2 : 1;  /* ALPHAOP: selectarg1 / disable */
        DEV->tss[s][5] = 2; DEV->tss[s][6] = 1;
        DEV->tss[s][11] = (uint32_t)s;    /* TEXCOORDINDEX */
        DEV->tss[s][13] = DEV->tss[s][14] = 1; /* ADDRESSU/V wrap */
        DEV->tss[s][16] = DEV->tss[s][17] = 1; /* MAG/MINFILTER point */
    }
    uint32_t vp[6] = { 0, 0, w, h, 0, 0 };
    float one = 1.0f; memcpy(&vp[5], &one, 4);
    memcpy(DEV->viewport, vp, sizeof vp);
}

void d3d8_IDirect3D8_CreateDevice(void) {   /* (Adapter, DevType, hFocusWindow, BehaviorFlags, pp*, IDirect3DDevice8**) */
    uint32_t hwnd = A32(3), flags = A32(4), pp = A32(5), out = A32(6);
    if (!pp || !out) RET(D3DERR_INVALIDCALL, ARGS(6));
    memcpy(DEV->pp, hle_ptr(pp), sizeof DEV->pp);
    uint32_t w = DEV->pp[0] ? DEV->pp[0] : 640, h = DEV->pp[1] ? DEV->pp[1] : 480;
    DEV->pp[0] = w; DEV->pp[1] = h;
    if (!DEV->pp[2]) DEV->pp[2] = FMT_X8R8G8B8;
    memcpy(hle_ptr(pp), DEV->pp, 8);
    DEV->behavior = flags;
    DEV->hwnd = DEV->pp[6] ? DEV->pp[6] : hwnd;
    fprintf(stderr, "[d3d8] CreateDevice %ux%u format %u, buffers %u, %s, auto depth %u (format %u), "
            "flags 0x%X%s%s\n", w, h, DEV->pp[2], DEV->pp[3], DEV->pp[7] ? "windowed" : "fullscreen",
            DEV->pp[8], DEV->pp[9], flags, flags & 0x2 ? " FPU_PRESERVE" : " (no FPU_PRESERVE)",
            flags & 0x40 ? " HARDWARE_VERTEXPROCESSING" : flags & 0x20 ? " SOFTWARE_VERTEXPROCESSING" : "");
    if (!DEV->obj) DEV->obj = hle_com_new(d3d8_vt_device(), 16);
    DEV->backbuffer = d3d8_res_surface(w, h, DEV->pp[2], 1 /* RENDERTARGET */);
    DEV->depth = DEV->pp[8] ? d3d8_res_surface(w, h, DEV->pp[9], 2 /* DEPTHSTENCIL */) : 0;
    DEV->render_target = DEV->backbuffer;
    DEV->depth_stencil = DEV->depth;
    reset_state(w, h);
    d3d8gl_init(w, h);
    MEM32(out) = DEV->obj;
    RET(D3D_OK, ARGS(6));
}

/* ------------------------------------------------------------------ device: IUnknown and general */
void d3d8_IDirect3DDevice8_QueryInterface(void) { hle_com_QueryInterface(); }
void d3d8_IDirect3DDevice8_AddRef(void)  { uint32_t s = A32(0); RET(++MEM32(s + 4), 1); }
void d3d8_IDirect3DDevice8_Release(void) { uint32_t s = A32(0); uint32_t n = MEM32(s + 4) ? --MEM32(s + 4) : 0; RET(n, 1); }
void d3d8_IDirect3DDevice8_TestCooperativeLevel(void)   { RET(D3D_OK, ARGS(0)); }
void d3d8_IDirect3DDevice8_GetAvailableTextureMem(void) { RET(128u << 20, ARGS(0)); }
void d3d8_IDirect3DDevice8_ResourceManagerDiscardBytes(void) { RET(D3D_OK, ARGS(1)); }

void d3d8_IDirect3DDevice8_GetDirect3D(void) {
    MEM32(g_d3d + 4)++;
    MEM32(A32(1)) = g_d3d;
    RET(D3D_OK, ARGS(1));
}

void d3d8_IDirect3DDevice8_GetDeviceCaps(void) { write_caps(A32(1)); RET(D3D_OK, ARGS(1)); }
void d3d8_IDirect3DDevice8_GetDisplayMode(void) { write_mode(A32(1), DEV->pp[0], DEV->pp[1]); RET(D3D_OK, ARGS(1)); }

void d3d8_IDirect3DDevice8_GetCreationParameters(void) {
    uint32_t o = A32(1);
    MEM32(o) = 0; MEM32(o + 4) = 1; MEM32(o + 8) = DEV->hwnd; MEM32(o + 12) = DEV->behavior;
    RET(D3D_OK, ARGS(1));
}

void d3d8_IDirect3DDevice8_Reset(void) {                 /* (pp*) */
    uint32_t pp = A32(1);
    memcpy(DEV->pp, hle_ptr(pp), sizeof DEV->pp);
    fprintf(stderr, "[d3d8] Reset %ux%u\n", DEV->pp[0], DEV->pp[1]);
    reset_state(DEV->pp[0] ? DEV->pp[0] : 640, DEV->pp[1] ? DEV->pp[1] : 480);
    RET(D3D_OK, ARGS(1));
}

static void usage_frame(void);
void punisher_prof_frame(uint32_t frame);              /* src/host/prof.c */
static uint64_t g_draws_window, g_draws_window_max;     /* draws in the current 300-frame log window */
static double now_s(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec * 1e-9; }
void d3d8_IDirect3DDevice8_Present(void) {               /* (src, dst, hwnd, dirty) */
    static double t0;
    d3d8gl_present();
    DEV->frames++;
    punisher_input_frame(DEV->frames);
    if (DEV->frames == 1) { t0 = now_s(); fprintf(stderr, "[d3d8] Present: frame 1\n"); }
    else if (DEV->frames % 300 == 0) {
        double t = now_s();
        char st[2048]; d3d8gl_stats(st, sizeof st, 300);
        fprintf(stderr, "[d3d8] Present: frame %u, %.1f fps, %llu draws/frame (max %llu)\n        %s\n", DEV->frames,
                300.0 / (t - t0), (unsigned long long)(g_draws_window / 300), (unsigned long long)g_draws_window_max, st);
        t0 = t; g_draws_window = g_draws_window_max = 0;
    }
    usage_frame();
    punisher_prof_frame(DEV->frames);
    {   /* PUNISHER_ROOMLOG=1 (diagnostics): the engine's room visibility every 100 frames: start room, visible
         * rooms (0x75DA48[0x75EA64]), camera position (0x913508) */
        static int on = -1;
        if (on < 0) on = getenv("PUNISHER_ROOMLOG") != NULL;
        if (on && DEV->frames % 100 == 0) {
            float c[3]; memcpy(c, hle_ptr(0x913508), sizeof c);
            uint32_t n = MEM32(0x75EA64);
            fprintf(stderr, "[rooms] frame %u: camera (%.2f, %.2f, %.2f) start room %08X, %u visible:", DEV->frames,
                    c[0], c[1], c[2], MEM32(0x75EA68), n);
            for (uint32_t i = 0; i < n && i < 24; i++) fprintf(stderr, " %08X", MEM32(0x75DA48 + 4 * i));
            fprintf(stderr, "\n");
            uint32_t room = MEM32(0x75EA68);
            int room_ok = 0;                              /* only a start room that is in the visible list */
            for (uint32_t i = 0; i < n && i < 256; i++) room_ok |= MEM32(0x75DA48 + 4 * i) == room;
            uint32_t npl = MEM32(0x9132C4);
            for (uint32_t i = 0; i < npl && i < 8; i++) {          /* frustum planes: normal, d, corner codes */
                const float *pl = (const float *)hle_ptr(0x913520 + 0x18 * i);
                fprintf(stderr, "[rooms]   plane %u: n (%.3f %.3f %.3f) d %.3f codes %u %u\n", i, pl[0], pl[1], pl[2], pl[3],
                        MEM32(0x913520 + 0x18 * i + 0x10), MEM32(0x913520 + 0x18 * i + 0x14));
            }
            if (room && room_ok && DEV->frames >= 10000) {
                uint32_t np = MEM32(room + 0x58);
                fprintf(stderr, "[rooms]   start room flags %08X, %u portals\n", MEM32(room + 0x1C), np);
                for (uint32_t i = 0; i < np && i < 16; i++) {
                    uint32_t pt = MEM32(room + 0x5C + 4 * i);
                    float b[6], r[4]; memcpy(b, hle_ptr(pt + 8), sizeof b); memcpy(r, hle_ptr(pt + 0x4C), sizeof r);
                    fprintf(stderr, "[rooms]   portal %08X rooms %08X-%08X flags %08X box (%.1f %.1f %.1f)-(%.1f %.1f %.1f) "
                            "rect %.0f,%.0f-%.0f,%.0f\n", pt, MEM32(pt), MEM32(pt + 4), MEM32(pt + 0x48),
                            b[0], b[1], b[2], b[3], b[4], b[5], r[0], r[1], r[2], r[3]);
                }
            }
        }
    }
    RET(D3D_OK, ARGS(4));
}

void d3d8_IDirect3DDevice8_GetBackBuffer(void) {         /* (index, type, IDirect3DSurface8**) */
    MEM32(DEV->backbuffer + 4)++;
    MEM32(A32(3)) = DEV->backbuffer;
    RET(D3D_OK, ARGS(3));
}

void d3d8_IDirect3DDevice8_GetRasterStatus(void) { memset(APTR(1), 0, 8); RET(D3D_OK, ARGS(1)); }
void d3d8_IDirect3DDevice8_SetGammaRamp(void) { RET(D3D_OK, ARGS(2)); }
void d3d8_IDirect3DDevice8_GetGammaRamp(void) {
    uint16_t *r = APTR(1);
    for (int c = 0; c < 3; c++) for (int i = 0; i < 256; i++) r[c * 256 + i] = (uint16_t)(i * 257);
    RET(D3D_OK, ARGS(1));
}

/* ------------------------------------------------------------------ device: render target, scene */
void d3d8_IDirect3DDevice8_SetRenderTarget(void) {       /* (rt, zs) */
    if (A32(1)) DEV->render_target = A32(1);
    DEV->depth_stencil = A32(2);
    DEV->state_ver++;
    d3dres *rt = d3d8_res(DEV->render_target);              /* D3D8: the viewport goes back to the whole target */
    if (rt) { float one = 1.0f; DEV->viewport[0] = DEV->viewport[1] = 0; DEV->viewport[2] = rt->width;
              DEV->viewport[3] = rt->height; DEV->viewport[4] = 0; memcpy(&DEV->viewport[5], &one, 4); }
    RET(D3D_OK, ARGS(2));
}
void d3d8_IDirect3DDevice8_GetRenderTarget(void) {
    MEM32(DEV->render_target + 4)++; MEM32(A32(1)) = DEV->render_target; RET(D3D_OK, ARGS(1));
}
void d3d8_IDirect3DDevice8_GetDepthStencilSurface(void) {
    if (!DEV->depth_stencil) { MEM32(A32(1)) = 0; RET(D3DERR_NOTAVAILABLE, ARGS(1)); }
    MEM32(DEV->depth_stencil + 4)++; MEM32(A32(1)) = DEV->depth_stencil; RET(D3D_OK, ARGS(1));
}
void d3d8_IDirect3DDevice8_BeginScene(void) { RET(D3D_OK, ARGS(0)); }
void d3d8_IDirect3DDevice8_EndScene(void)   { RET(D3D_OK, ARGS(0)); }
void d3d8_IDirect3DDevice8_Clear(void) {               /* (count, rects, flags, color, z, stencil) */
    uint32_t zb = A32(5); float z; memcpy(&z, &zb, 4);
    d3d8gl_clear(A32(1), A32(2), A32(3), A32(4), z, A32(6));
    RET(D3D_OK, ARGS(6));
}

/* ------------------------------------------------------------------ device: stored state */
void d3d8_IDirect3DDevice8_SetTransform(void) {          /* (state, matrix*) */
    uint32_t s = A32(1);
    if (s < 512) {
        if ((s == 2 || s == 3 || s >= 256) && memcmp(DEV->transform[s], APTR(2), 64)) {
            if (s == 2 || s == 3) DEV->state_ver++;                    /* VIEW, PROJECTION */
            if (s != 3) DEV->xform_ver++;                              /* VIEW, WORLD(i) */
            memcpy(DEV->transform[s], APTR(2), 64);
        } else memcpy(DEV->transform[s], APTR(2), 64);
    }
    RET(D3D_OK, ARGS(2));
}
void d3d8_IDirect3DDevice8_GetTransform(void) {
    uint32_t s = A32(1);
    memcpy(APTR(2), s < 512 ? DEV->transform[s] : g_identity, 64);
    RET(D3D_OK, ARGS(2));
}
void d3d8_IDirect3DDevice8_MultiplyTransform(void) {     /* M = pM * M */
    uint32_t s = A32(1);
    if (s < 512) {
        float a[16], *b = DEV->transform[s], r[16];
        memcpy(a, APTR(2), 64);
        for (int i = 0; i < 4; i++) for (int j = 0; j < 4; j++) {
            float v = 0; for (int k = 0; k < 4; k++) v += a[i * 4 + k] * b[k * 4 + j]; r[i * 4 + j] = v;
        }
        memcpy(b, r, 64);
        if (s == 2 || s == 3) DEV->state_ver++;
        if (s == 2 || s >= 256) DEV->xform_ver++;
    }
    RET(D3D_OK, ARGS(2));
}
void d3d8_IDirect3DDevice8_SetViewport(void) {
    if (memcmp(DEV->viewport, APTR(1), 24)) { memcpy(DEV->viewport, APTR(1), 24); DEV->state_ver++; }
    RET(D3D_OK, ARGS(1));
}
void d3d8_IDirect3DDevice8_GetViewport(void) { memcpy(APTR(1), DEV->viewport, 24); RET(D3D_OK, ARGS(1)); }
void d3d8_IDirect3DDevice8_SetMaterial(void) {
    if (memcmp(DEV->material, APTR(1), 68)) { memcpy(DEV->material, APTR(1), 68); DEV->state_ver++; }
    RET(D3D_OK, ARGS(1));
}
void d3d8_IDirect3DDevice8_GetMaterial(void) { memcpy(APTR(1), DEV->material, 68); RET(D3D_OK, ARGS(1)); }
/* Lights: a table by index (the game uses small indices). A light enabled without SetLight is D3D's default
 * one: white directional, direction (0,0,1). */
static int light_slot(uint32_t index, int create) {
    for (int i = 0; i < DEV->nlights; i++) if (DEV->light[i].index == index) return i;
    if (!create || DEV->nlights == D3D8_MAX_LIGHTS) return -1;
    int i = DEV->nlights++;
    DEV->state_ver++;
    memset(&DEV->light[i], 0, sizeof DEV->light[i]);
    DEV->light[i].index = index;
    float def[26] = { 0, 1, 1, 1, 0 };                   /* white diffuse */
    def[18] = 1.0f;                                     /* Direction.z */
    memcpy(DEV->light[i].data, def, sizeof def);
    DEV->light[i].data[0] = 3;                          /* D3DLIGHT_DIRECTIONAL */
    return i;
}
void d3d8_IDirect3DDevice8_SetLight(void) {               /* (index, D3DLIGHT8*) */
    int i = light_slot(A32(1), 1);
    if (i < 0) RET(D3DERR_INVALIDCALL, ARGS(2));
    if (memcmp(DEV->light[i].data, APTR(2), sizeof DEV->light[i].data) || !DEV->light[i].set) DEV->state_ver++;
    memcpy(DEV->light[i].data, APTR(2), sizeof DEV->light[i].data);
    DEV->light[i].set = 1;
    RET(D3D_OK, ARGS(2));
}
void d3d8_IDirect3DDevice8_GetLight(void) {
    int i = light_slot(A32(1), 0);
    if (i < 0 || !DEV->light[i].set) RET(D3DERR_INVALIDCALL, ARGS(2));
    memcpy(APTR(2), DEV->light[i].data, sizeof DEV->light[i].data);
    RET(D3D_OK, ARGS(2));
}
void d3d8_IDirect3DDevice8_LightEnable(void) {            /* (index, enable) */
    int i = light_slot(A32(1), 1);
    if (i < 0) RET(D3DERR_INVALIDCALL, ARGS(2));
    if (DEV->light[i].enabled != (A32(2) != 0)) DEV->state_ver++;
    DEV->light[i].enabled = A32(2) != 0;
    RET(D3D_OK, ARGS(2));
}
void d3d8_IDirect3DDevice8_GetLightEnable(void) {         /* (index, BOOL*) */
    int i = light_slot(A32(1), 0);
    if (i < 0) RET(D3DERR_INVALIDCALL, ARGS(2));
    MEM32(A32(2)) = DEV->light[i].enabled ? 1 : 0;
    RET(D3D_OK, ARGS(2));
}

void d3d8_IDirect3DDevice8_SetRenderState(void) {
    uint32_t s = A32(1);
    if (s < 256 && DEV->rs[s] != A32(2)) { DEV->rs[s] = A32(2); DEV->state_ver++; }
    RET(D3D_OK, ARGS(2));
}
void d3d8_IDirect3DDevice8_GetRenderState(void) {
    uint32_t s = A32(1);
    MEM32(A32(2)) = s < 256 ? DEV->rs[s] : 0;
    RET(D3D_OK, ARGS(2));
}
void d3d8_IDirect3DDevice8_SetTextureStageState(void) {
    uint32_t st = A32(1), t = A32(2);
    if (st < 8 && t < 32 && DEV->tss[st][t] != A32(3)) { DEV->tss[st][t] = A32(3); DEV->state_ver++; }
    RET(D3D_OK, ARGS(3));
}
void d3d8_IDirect3DDevice8_GetTextureStageState(void) {
    uint32_t st = A32(1), t = A32(2);
    MEM32(A32(3)) = st < 8 && t < 32 ? DEV->tss[st][t] : 0;
    RET(D3D_OK, ARGS(3));
}

static void swap_ref(uint32_t *slot, uint32_t obj) {
    if (obj) MEM32(obj + 4)++;
    if (*slot && MEM32(*slot + 4)) MEM32(*slot + 4)--;
    *slot = obj;
}
void d3d8_IDirect3DDevice8_SetTexture(void) {
    uint32_t st = A32(1);
    if (st < 8) { if (DEV->texture[st] != A32(2)) DEV->state_ver++; swap_ref(&DEV->texture[st], A32(2)); }
    RET(D3D_OK, ARGS(2));
}
void d3d8_IDirect3DDevice8_GetTexture(void) {
    uint32_t st = A32(1), t = st < 8 ? DEV->texture[st] : 0;
    if (t) MEM32(t + 4)++;
    MEM32(A32(2)) = t;
    RET(D3D_OK, ARGS(2));
}
void d3d8_IDirect3DDevice8_SetStreamSource(void) {       /* (stream, vb, stride) */
    uint32_t n = A32(1);
    if (n < 16) { swap_ref(&DEV->stream[n].vb, A32(2)); DEV->stream[n].stride = A32(3); }
    RET(D3D_OK, ARGS(3));
}
void d3d8_IDirect3DDevice8_GetStreamSource(void) {
    uint32_t n = A32(1), vb = n < 16 ? DEV->stream[n].vb : 0;
    if (vb) MEM32(vb + 4)++;
    MEM32(A32(2)) = vb; MEM32(A32(3)) = n < 16 ? DEV->stream[n].stride : 0;
    RET(D3D_OK, ARGS(3));
}
void d3d8_IDirect3DDevice8_SetIndices(void) {            /* (ib, BaseVertexIndex) */
    swap_ref(&DEV->ib, A32(1)); DEV->base_vertex = A32(2);
    RET(D3D_OK, ARGS(2));
}
void d3d8_IDirect3DDevice8_GetIndices(void) {
    if (DEV->ib) MEM32(DEV->ib + 4)++;
    MEM32(A32(1)) = DEV->ib; MEM32(A32(2)) = DEV->base_vertex;
    RET(D3D_OK, ARGS(2));
}

/* ------------------------------------------------------------------ device: shaders and state blocks */
void d3d8_IDirect3DDevice8_CreateVertexShader(void) {    /* (decl, func, handle*, usage) */
    uint32_t h = ((++DEV->next_vs) << 1) | 1u;           /* bit 0 = programmable shader, not an FVF */
    MEM32(A32(3)) = h;
    d3d8gl_vertex_shader(h, A32(1), A32(2));
    TRACE("CreateVertexShader -> 0x%X (%s)\n", h, A32(2) ? "with function" : "declaration only");
    RET(D3D_OK, ARGS(4));
}
void d3d8_IDirect3DDevice8_SetVertexShader(void) { if (DEV->vs != A32(1)) DEV->state_ver++; DEV->vs = A32(1); RET(D3D_OK, ARGS(1)); }
void d3d8_IDirect3DDevice8_GetVertexShader(void) { MEM32(A32(1)) = DEV->vs; RET(D3D_OK, ARGS(1)); }
void d3d8_IDirect3DDevice8_DeleteVertexShader(void) { RET(D3D_OK, ARGS(1)); }
void d3d8_IDirect3DDevice8_SetVertexShaderConstant(void) {   /* (reg, data*, count) */
    uint32_t r = A32(1), n = A32(3);
    if (r < 96) { if (r + n > 96) n = 96 - r; memcpy(DEV->vs_const[r], APTR(2), n * 16); }
    RET(D3D_OK, ARGS(3));
}
void d3d8_IDirect3DDevice8_CreatePixelShader(void) {     /* (func, handle*) */
    MEM32(A32(2)) = ++DEV->next_ps;
    RET(D3D_OK, ARGS(2));
}
void d3d8_IDirect3DDevice8_SetPixelShader(void) { if (DEV->ps != A32(1)) DEV->state_ver++; DEV->ps = A32(1); RET(D3D_OK, ARGS(1)); }
void d3d8_IDirect3DDevice8_GetPixelShader(void) { MEM32(A32(1)) = DEV->ps; RET(D3D_OK, ARGS(1)); }
void d3d8_IDirect3DDevice8_DeletePixelShader(void) { RET(D3D_OK, ARGS(1)); }
void d3d8_IDirect3DDevice8_SetPixelShaderConstant(void) {
    uint32_t r = A32(1), n = A32(3);
    if (r < 8) { if (r + n > 8) n = 8 - r; memcpy(DEV->ps_const[r], APTR(2), n * 16); }
    RET(D3D_OK, ARGS(3));
}
void d3d8_IDirect3DDevice8_CreateStateBlock(void) { MEM32(A32(2)) = ++DEV->next_sb; RET(D3D_OK, ARGS(2)); }
void d3d8_IDirect3DDevice8_EndStateBlock(void)    { MEM32(A32(1)) = ++DEV->next_sb; RET(D3D_OK, ARGS(1)); }

/* ------------------------------------------------------------------ drawing and usage report
 * Each draw records the state combination it uses (shader/FVF, lighting, blending, texture stages,
 * formats): the renderer's specification. PUNISHER_D3DUSAGE=N prints the report at frame N and exits. */
static const char *const g_dk[] = { "DrawPrimitive", "DrawIndexedPrimitive", "DrawPrimitiveUP", "DrawIndexedPrimitiveUP" };
static const uint8_t g_key_rs[] = { 7, 14, 15, 19, 20, 22, 27, 28, 35, 140, 48, 29, 137, 141, 143, 151, 168 };
static const char *const g_key_rs_name[] = { "Z", "ZW", "ATEST", "SRC", "DST", "CULL", "BLEND", "FOG", "FOGTABLE", "FOGVTX", "RANGEFOG", "SPEC",
                                             "LIGHT", "COLORVTX", "NORMALIZE", "VBLEND", "CWRITE" };
#define KEY_STAGES 4
typedef struct {
    uint32_t kind, prim, vs, ps, rt_is_bb;
    uint32_t rs[sizeof g_key_rs];
    uint32_t st[KEY_STAGES][9];      /* COLOROP, ARG1, ARG2, ALPHAOP, ARG1, ARG2, TEXCOORDINDEX, TTFF, format */
} drawkey;
typedef struct { drawkey k; uint64_t draws, prims; uint32_t first_frame, last_frame; } drawrec;
#define MAX_KEYS 2048
static drawrec g_keys[MAX_KEYS];
static int g_nkeys, g_keys_full;
static uint64_t g_draws, g_draws_frame_max, g_draws_this_frame;
/* Distinct fog parameters seen at draws with FOGENABLE: color, start, end, density (raw render state bits). */
#define MAX_FOGS 32
static struct { uint32_t color, start, end, density; uint64_t draws; } g_fogs[MAX_FOGS];
static int g_nfogs;
static void record_fog(void) {
    uint32_t c = DEV->rs[34], s = DEV->rs[36], e = DEV->rs[37], d = DEV->rs[38];
    for (int i = 0; i < g_nfogs; i++)
        if (g_fogs[i].color == c && g_fogs[i].start == s && g_fogs[i].end == e && g_fogs[i].density == d) { g_fogs[i].draws++; return; }
    if (g_nfogs < MAX_FOGS)
        g_fogs[g_nfogs].color = c, g_fogs[g_nfogs].start = s, g_fogs[g_nfogs].end = e, g_fogs[g_nfogs].density = d, g_fogs[g_nfogs++].draws = 1;
}

static void record_draw(int kind, uint32_t prim, uint32_t count) {
    drawkey k;
    memset(&k, 0, sizeof k);
    k.kind = (uint32_t)kind; k.prim = prim; k.vs = DEV->vs; k.ps = DEV->ps;
    k.rt_is_bb = DEV->render_target == DEV->backbuffer;
    for (size_t i = 0; i < sizeof g_key_rs; i++) k.rs[i] = DEV->rs[g_key_rs[i]];
    for (int st = 0; st < KEY_STAGES; st++) {
        static const uint8_t t[8] = { 1, 2, 3, 4, 5, 6, 11, 24 };
        if (st > 0 && k.st[st - 1][0] == 1) break;          /* COLOROP disable: later stages are off */
        for (int i = 0; i < 8; i++) k.st[st][i] = DEV->tss[st][t[i]];
        d3dres *r = DEV->texture[st] ? d3d8_res(DEV->texture[st]) : NULL;
        k.st[st][8] = r ? r->format : 0;
    }
    if (DEV->rs[28]) record_fog();
    g_draws++; g_draws_this_frame++;
    for (int i = 0; i < g_nkeys; i++)
        if (!memcmp(&g_keys[i].k, &k, sizeof k)) {
            g_keys[i].draws++; g_keys[i].prims += count; g_keys[i].last_frame = DEV->frames; return;
        }
    if (g_nkeys == MAX_KEYS) { g_keys_full = 1; return; }
    drawrec *d = &g_keys[g_nkeys++];
    d->k = k; d->draws = 1; d->prims = count; d->first_frame = d->last_frame = DEV->frames;
}

static void usage_report(FILE *f) {
    fprintf(f, "=== Direct3D 8 usage: %u frames, %llu draws (at most %llu in a frame), %d combinations%s\n",
            DEV->frames, (unsigned long long)g_draws, (unsigned long long)g_draws_frame_max, g_nkeys,
            g_keys_full ? " (table full)" : "");
    d3d8_usage_methods(f);
    fprintf(f, "state combinations at draws:\n");
    for (int i = 0; i < g_nkeys; i++) {
        const drawrec *d = &g_keys[i];
        fprintf(f, "  [%d] %llu draws, %llu primitives, frames %u-%u: %s prim %u, %s 0x%X, ps 0x%X%s\n     ", i,
                (unsigned long long)d->draws, (unsigned long long)d->prims, d->first_frame, d->last_frame,
                g_dk[d->k.kind], d->k.prim, d->k.vs & 1 ? "vs" : "fvf", d->k.vs, d->k.ps, d->k.rt_is_bb ? "" : ", on a render target");
        for (size_t j = 0; j < sizeof g_key_rs; j++) fprintf(f, " %s=%u", g_key_rs_name[j], d->k.rs[j]);
        for (int st = 0; st < KEY_STAGES && d->k.st[st][0]; st++) {
            const uint32_t *t = d->k.st[st];
            fprintf(f, "\n     stage %d: colorop %u(%u,%u) alphaop %u(%u,%u) tci 0x%X ttff %u tex ", st,
                    t[0], t[1], t[2], t[3], t[4], t[5], t[6], t[7]);
            if (t[8] > 0xFF) fprintf(f, "%.4s", (const char *)&t[8]); else fprintf(f, "%u", t[8]);
        }
        fputc('\n', f);
    }
    fprintf(f, "fog parameters at draws with FOGENABLE (%d):\n", g_nfogs);
    for (int i = 0; i < g_nfogs; i++) {
        float s, e, d;
        memcpy(&s, &g_fogs[i].start, 4), memcpy(&e, &g_fogs[i].end, 4), memcpy(&d, &g_fogs[i].density, 4);
        fprintf(f, "  color 0x%08X start %g end %g density %g: %llu draws\n", g_fogs[i].color, s, e, d,
                (unsigned long long)g_fogs[i].draws);
    }
    fflush(f);
}

static int g_usage = -1;                                 /* PUNISHER_D3DUSAGE=<frame>: record and report state at draws */
static void counted(int kind, uint32_t prim, uint32_t count, int argc) {
    if (g_usage) record_draw(kind, prim, count);
    else g_draws_this_frame++;
    d3d8_draw_t d = { .kind = kind, .prim = prim, .count = count };
    switch (kind) {
    case DK_DP:    d.start_vertex = A32(2); break;
    case DK_DIP:   d.min_index = A32(2); d.num_vertices = A32(3); d.start_index = A32(4); break;
    case DK_DPUP:  d.up_vertices = A32(3); d.up_stride = A32(4); break;
    case DK_DIPUP: d.min_index = A32(2); d.num_vertices = A32(3); d.up_indices = A32(5); d.up_index_fmt = A32(6);
                   d.up_vertices = A32(7); d.up_stride = A32(8); break;
    }
    if (count) d3d8gl_draw(&d);
    g_eax = D3D_OK; g_esp += 4u + 4u * (uint32_t)ARGS(argc);
}
void d3d8_IDirect3DDevice8_DrawPrimitive(void)          { counted(DK_DP, A32(1), A32(3), 3); }    /* (type, start, count) */
void d3d8_IDirect3DDevice8_DrawIndexedPrimitive(void)   { counted(DK_DIP, A32(1), A32(5), 5); }   /* (type, min, num, start, count) */
void d3d8_IDirect3DDevice8_DrawPrimitiveUP(void)        { counted(DK_DPUP, A32(1), A32(2), 4); }  /* (type, count, data, stride) */
void d3d8_IDirect3DDevice8_DrawIndexedPrimitiveUP(void) { counted(DK_DIPUP, A32(1), A32(4), 8); } /* (type, min, num, count, idx, fmt, data, stride) */

static void usage_frame(void) {
    static long report_at = -1;
    if (g_draws_this_frame > g_draws_frame_max) g_draws_frame_max = g_draws_this_frame;
    if (g_draws_this_frame > g_draws_window_max) g_draws_window_max = g_draws_this_frame;
    g_draws_window += g_draws_this_frame;
    g_draws_this_frame = 0;
    if (report_at < 0) { const char *v = getenv("PUNISHER_D3DUSAGE"); report_at = v ? atol(v) : 0; g_usage = report_at > 0; }
    static int done;
    if (report_at > 0 && DEV->frames == (uint32_t)report_at && !done++) { usage_report(stderr); fflush(stderr); _exit(0); }
}

uint32_t d3d8_device_obj(void) { return DEV->obj; }

/* ------------------------------------------------------------------ registration */
static const win32hle_shim g_d3d8_exports[] = {
    { "Direct3DCreate8", d3d8_Direct3DCreate8 },
    { NULL, NULL }
};

void d3d8_register(void) { win32hle_register(g_d3d8_exports); }

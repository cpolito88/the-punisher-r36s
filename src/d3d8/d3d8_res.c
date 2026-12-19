/*
 * d3d8_res.c - Direct3D 8 resources: 2D, cube and volume textures, surfaces, vertex and index buffers.
 * Each level's memory is in guest memory; Lock returns a guest pointer, Unlock increments the
 * resource's version (the renderer will reload the changed data).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "recomp_types.h"
#include "win32hle.h"
#include "d3d8_internal.h"

#define ARGS(n) ((n) + 1)
#define MAX_RES 16384
static d3dres *g_res[MAX_RES];
static int g_res_next = 1;
/* Versions come from one counter: a resource's (object, version) pair is never seen again with other content, even
 * when a freed object's address is reused (the renderer caches GPU copies of buffer data by it). */
static uint32_t g_version;
#define BUMP(r) ((r)->version = ++g_version)
extern uint32_t d3d8_device_obj(void);

d3dres *d3d8_res(uint32_t obj) {
    if (!obj) return NULL;
    uint32_t slot = MEM32(obj + 8);
    return slot < MAX_RES && g_res[slot] && g_res[slot]->obj == obj ? g_res[slot] : NULL;
}

static d3dres *res_new(int type, uint32_t vtable) {
    int slot = 0;
    for (int i = 0; i < MAX_RES; i++) {
        int s = (g_res_next + i) % MAX_RES;
        if (s && !g_res[s]) { slot = s; break; }
    }
    if (!slot) hle_fatal("d3d8: too many resources");
    g_res_next = slot + 1;
    d3dres *r = calloc(1, sizeof *r);
    r->type = type;
    BUMP(r);
    r->obj = hle_com_new(vtable, 16);
    MEM32(r->obj + 8) = (uint32_t)slot;
    g_res[slot] = r;
    return r;
}

static void res_free(d3dres *r) {
    d3d8gl_flush();                                        /* batched draws may still read this resource */
    if (!r->parent) {
        for (int f = 0; f < 6; f++) for (int l = 0; l < D3D8_MAX_LEVELS; l++) {
            if (r->mem[f][l]) hle_free(hle_ptr(r->mem[f][l]));
            if (r->surface[f][l]) {
                d3dres *s = d3d8_res(r->surface[f][l]);
                if (s) { d3d8gl_res_free(s); g_res[MEM32(s->obj + 8)] = NULL; hle_com_free(s->obj); free(s); }
            }
        }
    }
    d3d8gl_res_free(r);
    g_res[MEM32(r->obj + 8)] = NULL;
    hle_com_free(r->obj);
    free(r);
}

/* ---- formats ---- */
static int is_dxt(uint32_t f) { return f >= FMT_DXT1 && f <= FMT_DXT5 && (f & 0xFFFFFF) == 0x545844; }

static uint32_t bytes_pp(uint32_t f) {
    switch (f) {
    case FMT_A8: case FMT_L8: case FMT_P8: return 1;
    case FMT_R5G6B5: case FMT_X1R5G5B5: case FMT_A1R5G5B5: case FMT_A4R4G4B4: case FMT_A8L8: case FMT_V8U8:
    case FMT_D16: case FMT_D16_LOCKABLE: case FMT_INDEX16: return 2;
    default: return 4;
    }
}

static void level_layout(uint32_t f, uint32_t w, uint32_t h, uint32_t d, uint32_t *pitch, uint32_t *size) {
    if (is_dxt(f)) {
        uint32_t bs = f == FMT_DXT1 ? 8 : 16, bw = (w + 3) / 4, bh = (h + 3) / 4;
        *pitch = bw * bs; *size = bw * bh * bs * d;
    } else {
        *pitch = w * bytes_pp(f); *size = *pitch * h * d;
    }
}

static uint32_t full_chain(uint32_t w, uint32_t h, uint32_t d) {
    uint32_t m = w > h ? w : h; if (d > m) m = d;
    uint32_t n = 1; while (m > 1) { m >>= 1; n++; }
    return n;
}

static uint32_t dim(uint32_t v, int l) { v >>= l; return v ? v : 1; }

static void alloc_levels(d3dres *r, int faces) {
    for (uint32_t l = 0; l < r->levels; l++) {
        level_layout(r->format, dim(r->width, (int)l), dim(r->height, (int)l), dim(r->depth, (int)l),
                     &r->pitch[l], &r->lsize[l]);
        for (int f = 0; f < faces; f++) r->mem[f][l] = hle_va(hle_alloc(r->lsize[l]));
    }
}

/* ---- creation ---- */
uint32_t d3d8_res_surface(uint32_t w, uint32_t h, uint32_t fmt, uint32_t usage) {
    d3dres *r = res_new(RT_SURFACE, d3d8_vt_surface());
    r->width = w; r->height = h; r->depth = 1; r->levels = 1; r->format = fmt; r->usage = usage;
    alloc_levels(r, 1);
    return r->obj;
}

static uint32_t make_texture(int type, uint32_t vt, uint32_t w, uint32_t h, uint32_t d, uint32_t levels,
                             uint32_t usage, uint32_t fmt, uint32_t pool) {
    d3dres *r = res_new(type, vt);
    r->width = w; r->height = h; r->depth = d; r->format = fmt; r->usage = usage; r->pool = pool;
    uint32_t full = full_chain(w, h, d);
    r->levels = levels == 0 || levels > full ? full : levels;
    if (r->levels > D3D8_MAX_LEVELS) r->levels = D3D8_MAX_LEVELS;
    alloc_levels(r, type == RT_CUBETEXTURE ? 6 : 1);
    if (d3d8_trace()) fprintf(stderr, "[d3d8] texture type %d %ux%ux%u levels %u format 0x%X usage 0x%X pool %u\n",
                              type, w, h, d, r->levels, fmt, usage, pool);
    return r->obj;
}

void d3d8_IDirect3DDevice8_CreateTexture(void) {         /* (w, h, levels, usage, fmt, pool, out) */
    MEM32(A32(7)) = make_texture(RT_TEXTURE, d3d8_vt_texture(), A32(1), A32(2), 1, A32(3), A32(4), A32(5), A32(6));
    RET(D3D_OK, ARGS(7));
}
void d3d8_IDirect3DDevice8_CreateVolumeTexture(void) {   /* (w, h, d, levels, usage, fmt, pool, out) */
    MEM32(A32(8)) = make_texture(RT_VOLUMETEXTURE, d3d8_vt_voltex(), A32(1), A32(2), A32(3), A32(4), A32(5), A32(6), A32(7));
    RET(D3D_OK, ARGS(8));
}
void d3d8_IDirect3DDevice8_CreateCubeTexture(void) {     /* (edge, levels, usage, fmt, pool, out) */
    MEM32(A32(6)) = make_texture(RT_CUBETEXTURE, d3d8_vt_cube(), A32(1), A32(1), 1, A32(2), A32(3), A32(4), A32(5));
    RET(D3D_OK, ARGS(6));
}

static uint32_t make_buffer(int type, uint32_t vt, uint32_t len, uint32_t usage, uint32_t fmt_or_fvf, uint32_t pool) {
    d3dres *r = res_new(type, vt);
    r->size = len ? len : 1; r->usage = usage; r->pool = pool; r->levels = 1;
    if (type == RT_VERTEXBUFFER) r->fvf = fmt_or_fvf; else r->format = fmt_or_fvf;
    r->mem[0][0] = hle_va(hle_alloc(r->size));
    r->lsize[0] = r->size;
    return r->obj;
}
void d3d8_IDirect3DDevice8_CreateVertexBuffer(void) {    /* (len, usage, fvf, pool, out) */
    MEM32(A32(5)) = make_buffer(RT_VERTEXBUFFER, d3d8_vt_vb(), A32(1), A32(2), A32(3), A32(4));
    RET(D3D_OK, ARGS(5));
}
void d3d8_IDirect3DDevice8_CreateIndexBuffer(void) {     /* (len, usage, fmt, pool, out) */
    MEM32(A32(5)) = make_buffer(RT_INDEXBUFFER, d3d8_vt_ib(), A32(1), A32(2), A32(3), A32(4));
    RET(D3D_OK, ARGS(5));
}
void d3d8_IDirect3DDevice8_CreateRenderTarget(void) {    /* (w, h, fmt, ms, lockable, out) */
    MEM32(A32(6)) = d3d8_res_surface(A32(1), A32(2), A32(3), 1);
    RET(D3D_OK, ARGS(6));
}
void d3d8_IDirect3DDevice8_CreateDepthStencilSurface(void) { /* (w, h, fmt, ms, out) */
    MEM32(A32(5)) = d3d8_res_surface(A32(1), A32(2), A32(3), 2);
    RET(D3D_OK, ARGS(5));
}
void d3d8_IDirect3DDevice8_CreateImageSurface(void) {    /* (w, h, fmt, out) */
    MEM32(A32(4)) = d3d8_res_surface(A32(1), A32(2), A32(3), 0);
    RET(D3D_OK, ARGS(4));
}

/* Child surface of a texture level (and face): it shares the parent's memory. */
static uint32_t child_surface(d3dres *t, int face, uint32_t level) {
    if (!t->surface[face][level]) {
        d3dres *s = res_new(RT_SURFACE, d3d8_vt_surface());
        s->width = dim(t->width, (int)level); s->height = dim(t->height, (int)level); s->depth = 1;
        s->levels = 1; s->format = t->format; s->usage = t->usage; s->pool = t->pool;
        s->mem[0][0] = t->mem[face][level]; s->pitch[0] = t->pitch[level]; s->lsize[0] = t->lsize[level];
        s->parent = t->obj; s->face = face; s->level = (int)level;
        t->surface[face][level] = s->obj;
    }
    MEM32(t->surface[face][level] + 4)++;
    return t->surface[face][level];
}

/* CopyRects/UpdateTexture: full copy when size and format match (the usual case). */
void d3d8_IDirect3DDevice8_CopyRects(void) {             /* (src, rects, n, dst, points) */
    d3dres *s = d3d8_res(A32(1)), *d = d3d8_res(A32(4));
    d3d8gl_flush();
    if (s && d && !A32(2) && s->lsize[0] == d->lsize[0]) { memcpy(hle_ptr(d->mem[0][0]), hle_ptr(s->mem[0][0]), s->lsize[0]); BUMP(d); }
    RET(D3D_OK, ARGS(5));
}
void d3d8_IDirect3DDevice8_UpdateTexture(void) {         /* (src, dst) */
    d3dres *s = d3d8_res(A32(1)), *d = d3d8_res(A32(2));
    d3d8gl_flush();
    if (s && d && s->format == d->format && s->width == d->width && s->height == d->height) {
        int faces = s->type == RT_CUBETEXTURE ? 6 : 1;
        for (int f = 0; f < faces; f++)
            for (uint32_t l = 0; l < s->levels && l < d->levels; l++)
                memcpy(hle_ptr(d->mem[f][l]), hle_ptr(s->mem[f][l]), s->lsize[l]);
        BUMP(d);
    }
    RET(D3D_OK, ARGS(2));
}
void d3d8_IDirect3DDevice8_GetFrontBuffer(void) { RET(D3D_OK, ARGS(1)); }

/* ---- common methods ---- */
static uint32_t addref(void)  { return ++MEM32(A32(0) + 4); }
static uint32_t release(void) {
    uint32_t self = A32(0), n = MEM32(self + 4) ? --MEM32(self + 4) : 0;
    d3dres *r = d3d8_res(self);
    if (!n && r && !r->parent && r->obj != 0) {
        /* the device's surfaces (back buffer, depth) and child surfaces stay; the others are freed */
        if (r->type != RT_SURFACE || r->usage == 0) res_free(r);
    }
    return n;
}
static void get_device(void) { uint32_t dev = d3d8_device_obj(); MEM32(dev + 4)++; MEM32(A32(1)) = dev; }

static void lock_out(d3dres *r, int face, uint32_t level, uint32_t out, uint32_t rect) {
    /* batched draws may read the old content (render targets and depth: the GPU's, a readback has flushed) */
    if (!(r->usage & 3)) d3d8gl_flush();
    uint32_t off = 0;
    if (rect) {
        uint32_t left = MEM32(rect), top = MEM32(rect + 4);
        off = is_dxt(r->format) ? (top / 4) * r->pitch[level] + (left / 4) * (r->format == FMT_DXT1 ? 8u : 16u)
                                : top * r->pitch[level] + left * bytes_pp(r->format);
    }
    MEM32(out) = r->pitch[level];
    MEM32(out + 4) = r->mem[face][level] + off;
}

static void write_surface_desc(d3dres *r, uint32_t level, uint32_t out) {
    MEM32(out + 0) = r->format; MEM32(out + 4) = RT_SURFACE; MEM32(out + 8) = r->usage; MEM32(out + 12) = r->pool;
    MEM32(out + 16) = r->lsize[level]; MEM32(out + 20) = 0;
    MEM32(out + 24) = dim(r->width, (int)level); MEM32(out + 28) = dim(r->height, (int)level);
}

/* The 10 common IDirect3DResource8 functions for every interface derived from it. */
#define RESOURCE_COMMON(I, TYPE) \
    void d3d8_##I##_QueryInterface(void) { hle_com_QueryInterface(); } \
    void d3d8_##I##_AddRef(void)   { RET(addref(), 1); } \
    void d3d8_##I##_Release(void)  { RET(release(), 1); } \
    void d3d8_##I##_GetDevice(void){ get_device(); RET(D3D_OK, ARGS(1)); } \
    void d3d8_##I##_SetPriority(void) { RET(0, ARGS(1)); } \
    void d3d8_##I##_GetPriority(void) { RET(0, ARGS(0)); } \
    void d3d8_##I##_PreLoad(void)  { RET(0, ARGS(0)); } \
    void d3d8_##I##_GetType(void)  { RET(TYPE, ARGS(0)); }
RESOURCE_COMMON(IDirect3DTexture8, RT_TEXTURE)
RESOURCE_COMMON(IDirect3DCubeTexture8, RT_CUBETEXTURE)
RESOURCE_COMMON(IDirect3DVolumeTexture8, RT_VOLUMETEXTURE)
RESOURCE_COMMON(IDirect3DVertexBuffer8, RT_VERTEXBUFFER)
RESOURCE_COMMON(IDirect3DIndexBuffer8, RT_INDEXBUFFER)

void d3d8_IDirect3DSurface8_QueryInterface(void) { hle_com_QueryInterface(); }
void d3d8_IDirect3DSurface8_AddRef(void)  { RET(addref(), 1); }
void d3d8_IDirect3DSurface8_Release(void) { RET(release(), 1); }
void d3d8_IDirect3DSurface8_GetDevice(void) { get_device(); RET(D3D_OK, ARGS(1)); }

/* ---- texture 2D ---- */
#define TEX d3d8_res(A32(0))
void d3d8_IDirect3DTexture8_SetLOD(void)        { RET(0, ARGS(1)); }
void d3d8_IDirect3DTexture8_GetLOD(void)        { RET(0, ARGS(0)); }
void d3d8_IDirect3DTexture8_GetLevelCount(void) { RET(TEX->levels, ARGS(0)); }
void d3d8_IDirect3DTexture8_GetLevelDesc(void) {        /* (level, desc*) */
    d3dres *r = TEX; uint32_t l = A32(1);
    if (l >= r->levels) RET(D3DERR_INVALIDCALL, ARGS(2));
    write_surface_desc(r, l, A32(2));
    RET(D3D_OK, ARGS(2));
}
void d3d8_IDirect3DTexture8_GetSurfaceLevel(void) {     /* (level, surface**) */
    d3dres *r = TEX; uint32_t l = A32(1);
    if (l >= r->levels) RET(D3DERR_INVALIDCALL, ARGS(2));
    MEM32(A32(2)) = child_surface(r, 0, l);
    RET(D3D_OK, ARGS(2));
}
void d3d8_IDirect3DTexture8_LockRect(void) {            /* (level, D3DLOCKED_RECT*, rect*, flags) */
    d3dres *r = TEX; uint32_t l = A32(1);
    if (l >= r->levels) RET(D3DERR_INVALIDCALL, ARGS(4));
    lock_out(r, 0, l, A32(2), A32(3));
    RET(D3D_OK, ARGS(4));
}
void d3d8_IDirect3DTexture8_UnlockRect(void)   { BUMP(TEX); RET(D3D_OK, ARGS(1)); }
void d3d8_IDirect3DTexture8_AddDirtyRect(void) { BUMP(TEX); RET(D3D_OK, ARGS(1)); }

/* ---- cube texture ---- */
void d3d8_IDirect3DCubeTexture8_SetLOD(void)        { RET(0, ARGS(1)); }
void d3d8_IDirect3DCubeTexture8_GetLOD(void)        { RET(0, ARGS(0)); }
void d3d8_IDirect3DCubeTexture8_GetLevelCount(void) { RET(TEX->levels, ARGS(0)); }
void d3d8_IDirect3DCubeTexture8_GetLevelDesc(void) {
    d3dres *r = TEX; uint32_t l = A32(1);
    if (l >= r->levels) RET(D3DERR_INVALIDCALL, ARGS(2));
    write_surface_desc(r, l, A32(2));
    RET(D3D_OK, ARGS(2));
}
void d3d8_IDirect3DCubeTexture8_GetCubeMapSurface(void) {   /* (face, level, surface**) */
    d3dres *r = TEX; uint32_t f = A32(1), l = A32(2);
    if (f >= 6 || l >= r->levels) RET(D3DERR_INVALIDCALL, ARGS(3));
    MEM32(A32(3)) = child_surface(r, (int)f, l);
    RET(D3D_OK, ARGS(3));
}
void d3d8_IDirect3DCubeTexture8_LockRect(void) {        /* (face, level, rect_out*, rect*, flags) */
    d3dres *r = TEX; uint32_t f = A32(1), l = A32(2);
    if (f >= 6 || l >= r->levels) RET(D3DERR_INVALIDCALL, ARGS(5));
    lock_out(r, (int)f, l, A32(3), A32(4));
    RET(D3D_OK, ARGS(5));
}
void d3d8_IDirect3DCubeTexture8_UnlockRect(void)   { BUMP(TEX); RET(D3D_OK, ARGS(2)); }
void d3d8_IDirect3DCubeTexture8_AddDirtyRect(void) { BUMP(TEX); RET(D3D_OK, ARGS(2)); }

/* ---- volume texture ---- */
void d3d8_IDirect3DVolumeTexture8_SetLOD(void)        { RET(0, ARGS(1)); }
void d3d8_IDirect3DVolumeTexture8_GetLOD(void)        { RET(0, ARGS(0)); }
void d3d8_IDirect3DVolumeTexture8_GetLevelCount(void) { RET(TEX->levels, ARGS(0)); }
void d3d8_IDirect3DVolumeTexture8_GetLevelDesc(void) {  /* (level, D3DVOLUME_DESC*) */
    d3dres *r = TEX; uint32_t l = A32(1), o = A32(2);
    MEM32(o) = r->format; MEM32(o + 4) = RT_VOLUME; MEM32(o + 8) = r->usage; MEM32(o + 12) = r->pool;
    MEM32(o + 16) = r->lsize[l]; MEM32(o + 20) = dim(r->width, (int)l); MEM32(o + 24) = dim(r->height, (int)l);
    MEM32(o + 28) = dim(r->depth, (int)l);
    RET(D3D_OK, ARGS(2));
}
void d3d8_IDirect3DVolumeTexture8_LockBox(void) {       /* (level, D3DLOCKED_BOX*, box*, flags) */
    d3dres *r = TEX; uint32_t l = A32(1), o = A32(2);
    MEM32(o) = r->pitch[l]; MEM32(o + 4) = r->pitch[l] * dim(r->height, (int)l); MEM32(o + 8) = r->mem[0][l];
    RET(D3D_OK, ARGS(4));
}
void d3d8_IDirect3DVolumeTexture8_UnlockBox(void) { BUMP(TEX); RET(D3D_OK, ARGS(1)); }

/* ---- surfaces ---- */
void d3d8_IDirect3DSurface8_GetContainer(void) {        /* (riid, out**) */
    d3dres *r = TEX;
    uint32_t c = r && r->parent ? r->parent : d3d8_device_obj();
    MEM32(c + 4)++; MEM32(A32(2)) = c;
    RET(D3D_OK, ARGS(2));
}
void d3d8_IDirect3DSurface8_GetDesc(void) { write_surface_desc(TEX, 0, A32(1)); RET(D3D_OK, ARGS(1)); }
void d3d8_IDirect3DSurface8_LockRect(void) {            /* (D3DLOCKED_RECT*, rect*, flags) */
    d3dres *r = TEX;
    /* render target: the data is on the GPU. Except for one known lock: The Punisher's main loop (0x510D50)
     * locks the back buffer READONLY and unlocks it at once without reading it, to make the CPU wait for the GPU;
     * a readback there cost a whole glReadPixels per frame (15-30 ms on the R36S). */
    int sync_lock = (A32(3) & 0x10u) && g_cur_func == 0x00510D50u;
    if ((r->usage & 1) && !sync_lock) d3d8gl_readback(r);
    lock_out(r, 0, 0, A32(1), A32(2));
    RET(D3D_OK, ARGS(3));
}
void d3d8_IDirect3DSurface8_UnlockRect(void) {
    d3dres *r = TEX; BUMP(r);
    d3dres *p = r->parent ? d3d8_res(r->parent) : NULL;
    if (p) BUMP(p);
    RET(D3D_OK, ARGS(0));
}

/* ---- vertex and index buffers ---- */
static void buf_lock(void) {                             /* (offset, size, BYTE**, flags) */
    d3dres *r = TEX;
    d3d8gl_buffer_lock(r->obj);                            /* a pending batch may still need the old content */
    MEM32(A32(3)) = r->mem[0][0] + A32(1);
}
void d3d8_IDirect3DVertexBuffer8_Lock(void)   { buf_lock(); RET(D3D_OK, ARGS(4)); }
void d3d8_IDirect3DVertexBuffer8_Unlock(void) { BUMP(TEX); RET(D3D_OK, ARGS(0)); }
void d3d8_IDirect3DVertexBuffer8_GetDesc(void) {        /* D3DVERTEXBUFFER_DESC: Format Type Usage Pool Size FVF */
    d3dres *r = TEX; uint32_t o = A32(1);
    MEM32(o) = 100 /* VERTEXDATA */; MEM32(o + 4) = RT_VERTEXBUFFER; MEM32(o + 8) = r->usage; MEM32(o + 12) = r->pool;
    MEM32(o + 16) = r->size; MEM32(o + 20) = r->fvf;
    RET(D3D_OK, ARGS(1));
}
void d3d8_IDirect3DIndexBuffer8_Lock(void)   { buf_lock(); RET(D3D_OK, ARGS(4)); }
void d3d8_IDirect3DIndexBuffer8_Unlock(void) { BUMP(TEX); RET(D3D_OK, ARGS(0)); }
void d3d8_IDirect3DIndexBuffer8_GetDesc(void) {         /* D3DINDEXBUFFER_DESC: Format Type Usage Pool Size */
    d3dres *r = TEX; uint32_t o = A32(1);
    MEM32(o) = r->format; MEM32(o + 4) = RT_INDEXBUFFER; MEM32(o + 8) = r->usage; MEM32(o + 12) = r->pool;
    MEM32(o + 16) = r->size;
    RET(D3D_OK, ARGS(1));
}

/*
 * d3d8_defaults.c - fallback implementation of every method of the Direct3D 8 interfaces.
 *
 * For every method (tables in d3d8_methods.h) there is a weak function d3d8_<Interface>_<Method>:
 * it logs the first call and answers D3D_OK, popping this + the arguments off the stack (stdcall).
 * The real implementations (d3d8.c, d3d8_res.c) have the same name and replace it at link time.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "recomp_types.h"
#include "win32hle.h"
#include "d3d8_methods.h"
#include "d3d8_internal.h"

#define MAX_SEEN 512
static const char *g_seen[MAX_SEEN];
static int g_seen_n;

void d3d8_unhandled(const char *iface, const char *method, int argc) {
    int known = 0;
    for (int i = 0; i < g_seen_n; i++) if (g_seen[i] == method) { known = 1; break; }
    if (!known && g_seen_n < MAX_SEEN) {
        g_seen[g_seen_n++] = method;
        fprintf(stderr, "[d3d8] not implemented: %s::%s (%d arguments) -> D3D_OK\n", iface, method, argc);
    }
    g_eax = 0;
    g_esp += 4u + 4u * (uint32_t)(argc + 1);
}

#define X(iface, idx, name, argc) \
    __attribute__((weak)) void d3d8_##iface##_##name(void) { d3d8_unhandled(#iface, #name, argc); }
D3D8_IDIRECT3D8_METHODS(X)
D3D8_IDIRECT3DDEVICE8_METHODS(X)
D3D8_IDIRECT3DSWAPCHAIN8_METHODS(X)
D3D8_IDIRECT3DSURFACE8_METHODS(X)
D3D8_IDIRECT3DVOLUME8_METHODS(X)
D3D8_IDIRECT3DTEXTURE8_METHODS(X)
D3D8_IDIRECT3DCUBETEXTURE8_METHODS(X)
D3D8_IDIRECT3DVOLUMETEXTURE8_METHODS(X)
D3D8_IDIRECT3DVERTEXBUFFER8_METHODS(X)
D3D8_IDIRECT3DINDEXBUFFER8_METHODS(X)
#undef X

/* Call counters per method (usage report, d3d8_usage_methods): every vtable entry goes through a
 * wrapper that increments the counter and calls the implementation. */
#define ALL_METHODS(X) D3D8_IDIRECT3D8_METHODS(X) D3D8_IDIRECT3DDEVICE8_METHODS(X) D3D8_IDIRECT3DSWAPCHAIN8_METHODS(X) \
    D3D8_IDIRECT3DSURFACE8_METHODS(X) D3D8_IDIRECT3DVOLUME8_METHODS(X) D3D8_IDIRECT3DTEXTURE8_METHODS(X) \
    D3D8_IDIRECT3DCUBETEXTURE8_METHODS(X) D3D8_IDIRECT3DVOLUMETEXTURE8_METHODS(X) \
    D3D8_IDIRECT3DVERTEXBUFFER8_METHODS(X) D3D8_IDIRECT3DINDEXBUFFER8_METHODS(X)
#define X(iface, idx, name, argc) M_##iface##_##name,
enum { ALL_METHODS(X) M_COUNT };
#undef X
#define X(iface, idx, name, argc) #iface "::" #name,
static const char *const g_mname[M_COUNT] = { ALL_METHODS(X) };
#undef X
static uint64_t g_mcount[M_COUNT];
#define X(iface, idx, name, argc) \
    static void c_##iface##_##name(void) { g_mcount[M_##iface##_##name]++; d3d8_##iface##_##name(); }
ALL_METHODS(X)
#undef X

static int by_count(const void *a, const void *b) {
    uint64_t x = g_mcount[*(const int *)a], y = g_mcount[*(const int *)b];
    return x < y ? 1 : x > y ? -1 : 0;
}
void d3d8_usage_methods(FILE *f) {
    int idx[M_COUNT], n = 0;
    for (int i = 0; i < M_COUNT; i++) if (g_mcount[i]) idx[n++] = i;
    qsort(idx, (size_t)n, sizeof idx[0], by_count);
    fprintf(f, "methods called: %d\n", n);
    for (int i = 0; i < n; i++) fprintf(f, "  %10llu  %s\n", (unsigned long long)g_mcount[idx[i]], g_mname[idx[i]]);
}

/* Vtables in guest memory, built once. Unique names: win32hle resolves by name. */
#define X(iface, idx, name, argc) { #iface "::" #name, c_##iface##_##name },
#define VTABLE(fn, LIST) \
    uint32_t fn(void) { \
        static uint32_t vt; \
        static const win32hle_shim m[] = { LIST(X) { NULL, NULL } }; \
        if (!vt) vt = hle_com_vtable(m); \
        return vt; \
    }
VTABLE(d3d8_vt_d3d,      D3D8_IDIRECT3D8_METHODS)
VTABLE(d3d8_vt_device,   D3D8_IDIRECT3DDEVICE8_METHODS)
VTABLE(d3d8_vt_swap,     D3D8_IDIRECT3DSWAPCHAIN8_METHODS)
VTABLE(d3d8_vt_surface,  D3D8_IDIRECT3DSURFACE8_METHODS)
VTABLE(d3d8_vt_volume,   D3D8_IDIRECT3DVOLUME8_METHODS)
VTABLE(d3d8_vt_texture,  D3D8_IDIRECT3DTEXTURE8_METHODS)
VTABLE(d3d8_vt_cube,     D3D8_IDIRECT3DCUBETEXTURE8_METHODS)
VTABLE(d3d8_vt_voltex,   D3D8_IDIRECT3DVOLUMETEXTURE8_METHODS)
VTABLE(d3d8_vt_vb,       D3D8_IDIRECT3DVERTEXBUFFER8_METHODS)
VTABLE(d3d8_vt_ib,       D3D8_IDIRECT3DINDEXBUFFER8_METHODS)
#undef X

/* d3d8_internal.h - internal structures of the Direct3D 8 layer. */
#pragma once
#include <stdint.h>
#include <stdio.h>

/* HRESULT */
#define D3D_OK                 0u
#define D3DERR_NOTAVAILABLE    0x8876086Au
#define D3DERR_INVALIDCALL     0x8876086Cu
#define D3DERR_OUTOFVIDEOMEMORY 0x8876017Cu
#define E_NOINTERFACE          0x80004002u

/* D3DRESOURCETYPE */
enum { RT_SURFACE = 1, RT_VOLUME, RT_TEXTURE, RT_VOLUMETEXTURE, RT_CUBETEXTURE, RT_VERTEXBUFFER, RT_INDEXBUFFER };

/* D3DFORMATs used */
#define FMT_A8R8G8B8 21u
#define FMT_X8R8G8B8 22u
#define FMT_R5G6B5   23u
#define FMT_X1R5G5B5 24u
#define FMT_A1R5G5B5 25u
#define FMT_A4R4G4B4 26u
#define FMT_A8       28u
#define FMT_P8       41u
#define FMT_L8       50u
#define FMT_A8L8     51u
#define FMT_V8U8     60u
#define FMT_Q8W8V8U8 63u
#define FMT_D16_LOCKABLE 70u
#define FMT_D32      71u
#define FMT_D24S8    75u
#define FMT_D24X8    77u
#define FMT_D16      80u
#define FMT_INDEX16  101u
#define FMT_INDEX32  102u
#define FMT_DXT1 0x31545844u
#define FMT_DXT2 0x32545844u
#define FMT_DXT3 0x33545844u
#define FMT_DXT4 0x34545844u
#define FMT_DXT5 0x35545844u

#define D3D8_MAX_LEVELS 16

/* A resource: texture (2D, cube, volume), surface, vertex or index buffer. It lives on the host; the COM object
 * in guest memory carries its index at +8. The levels' memory is in guest memory (the game writes it
 * after Lock). */
typedef struct d3dres {
    int      type;
    uint32_t obj;                     /* guest COM object */
    uint32_t width, height, depth, levels;
    uint32_t format, usage, pool, fvf;
    uint32_t size;                    /* buffer: total bytes */
    uint32_t mem[6][D3D8_MAX_LEVELS]; /* [face][level] */
    uint32_t pitch[D3D8_MAX_LEVELS];
    uint32_t lsize[D3D8_MAX_LEVELS];
    uint32_t surface[6][D3D8_MAX_LEVELS]; /* child surfaces for GetSurfaceLevel/GetCubeMapSurface */
    uint32_t parent;                  /* child surface: the texture */
    int      face, level;             /* child surface: where it is in the parent */
    uint32_t version;                 /* grows at every Unlock: the renderer reloads changed data */
    void    *gl;                      /* the renderer's GL objects (d3d8_gl.c) */
} d3dres;

d3dres  *d3d8_res(uint32_t obj);       /* resource of a COM object, or NULL */
void     d3d8_unhandled(const char *iface, const char *method, int argc);
void     d3d8_usage_methods(FILE *f);   /* d3d8_defaults.c: calls per method */

uint32_t d3d8_vt_d3d(void);
uint32_t d3d8_vt_device(void);
uint32_t d3d8_vt_swap(void);
uint32_t d3d8_vt_surface(void);
uint32_t d3d8_vt_volume(void);
uint32_t d3d8_vt_texture(void);
uint32_t d3d8_vt_cube(void);
uint32_t d3d8_vt_voltex(void);
uint32_t d3d8_vt_vb(void);
uint32_t d3d8_vt_ib(void);

/* Registration of the Direct3DCreate8 shim (before the exe's boot). */
void d3d8_register(void);
int  d3d8_trace(void);

/* Device state (d3d8.c), read by the renderer. */
#define D3D8_MAX_LIGHTS 32
typedef struct d3ddev {
    uint32_t obj;
    uint32_t pp[13];                 /* D3DPRESENT_PARAMETERS */
    uint32_t behavior;
    uint32_t hwnd;
    uint32_t backbuffer, depth;      /* surfaces */
    uint32_t render_target, depth_stencil;
    uint32_t rs[256];                /* render state */
    uint32_t tss[8][32];             /* texture stage state */
    float    transform[512][16];
    uint32_t texture[8];
    struct { uint32_t vb, stride; } stream[16];
    uint32_t ib, base_vertex;
    uint32_t viewport[6];
    uint32_t material[17];           /* D3DMATERIAL8: diffuse, ambient, specular, emissive (rgba float), power */
    struct { uint32_t index, set, enabled; uint32_t data[26]; } light[D3D8_MAX_LIGHTS];   /* D3DLIGHT8 */
    int nlights;
    uint32_t vs, ps;
    float    vs_const[96][4], ps_const[8][4];
    uint32_t frames;
    uint32_t next_vs, next_ps, next_sb;
    /* bumped whenever a setter changes the state the renderer batches on (render and stage states, textures,
     * VIEW/PROJ, viewport, material, lights, targets, shaders): the batch compares the whole state only when it moved */
    uint32_t state_ver;
    /* bumped when VIEW or a WORLD matrix changes: the renderer reuses its last WORLD * VIEW products until then */
    uint32_t xform_ver;
} d3ddev;

extern d3ddev g_d3d8dev;

/* GLES2 renderer (d3d8_gl.c). The draw state is read from g_d3d8dev. */
enum { DK_DP, DK_DIP, DK_DPUP, DK_DIPUP };
typedef struct {
    int      kind;                    /* DK_* */
    uint32_t prim, count;             /* D3DPRIMITIVETYPE, primitives */
    uint32_t start_vertex;            /* DrawPrimitive */
    uint32_t min_index, num_vertices, start_index;   /* indexed */
    uint32_t up_vertices, up_stride, up_indices, up_index_fmt;   /* *UP: guest addresses */
} d3d8_draw_t;
int  d3d8gl_init(uint32_t w, uint32_t h);
void d3d8gl_present(void);
void d3d8gl_stats(char *buf, size_t n, uint32_t frames);   /* renderer counters for the log, then reset */
void d3d8gl_clear(uint32_t count, uint32_t rects, uint32_t flags, uint32_t color, float z, uint32_t stencil);
void d3d8gl_draw(const d3d8_draw_t *d);
void d3d8gl_request_shot(void);              /* save the next presented frame as a PNG (F12) */
void d3d8gl_flush(void);                     /* draws the pending batch (before a resource is locked or copied) */
void d3d8gl_res_free(d3dres *r);
void d3d8gl_buffer_lock(uint32_t obj);         /* Lock of a vertex or index buffer */
void d3d8gl_readback(d3dres *surface);       /* LockRect of a render target: GPU -> guest memory */
void d3d8gl_vertex_shader(uint32_t handle, uint32_t decl, uint32_t func);   /* CreateVertexShader */

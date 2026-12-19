/*
 * d3d8_gl.c - GLES2 renderer of the Direct3D 8 layer.
 *
 * It draws by reading the device state (g_d3d8dev) and the resources in guest memory:
 *  - context: an SDL window with GLES2, or surfaceless EGL (Mesa) when SDL_VIDEODRIVER=dummy (container);
 *  - every render target, back buffer included, is a GL texture with an FBO. Drawing is "upside down": D3D's row 0
 *    (top) is GL's row 0, so loaded textures and rendered textures have the same orientation.
 *    On screen the back buffer is copied the right way up;
 *  - fixed-function pipeline: vertex shader for XYZRHW or transformed vertices (vertex blending up to 4 WORLD
 *    matrices, D3D8 per-vertex lighting), pixel shader generated from the texture stages (cached per combination).
 *    D3D8 fog (table, vertex or specular alpha; LINEAR/EXP/EXP2). vs/ps 1.1 shaders are not done yet: draws
 *    with a programmable vertex shader are skipped for now;
 *  - textures converted to RGBA8 (DXT decompressed on the CPU: the Mali-G31 has no S3TC);
 *  - vertices and indices copied from guest memory: batches of small draws, kept on the GPU when the next frames
 *    draw them again (the batch cache), and the other draws one by one;
 *  - GL calls on a thread of their own (the GL thread), which draws a frame while the game builds the next;
 *  - linked programs saved on disk (program binaries), loaded by the next runs.
 * Diagnostics: PUNISHER_SHOT=f1,f2,... saves the back buffer of those frames as PNG (PUNISHER_SHOT_DIR, default
 * "shots"); PUNISHER_NOGL=1 turns the renderer off; PUNISHER_GLDEBUG=1 checks the FBOs; PUNISHER_DRAWTIME=1 adds to
 * the statistics line where draws spend their time (state compare, index walk, vertex copy, batch setup) and what
 * state changes end the batches; PUNISHER_GPUTEST=1 draws the batches with a 1x1 scissor (no fragment work), =2
 * does not draw them (only the CPU's work): how much of the frame the GPU takes.
 *
 * Some choices (the stage GLSL generator, the half-pixel convention) follow d3d9_gles of
 * manuelpllull/nfsu2-recompiled-r36s (MIT), see THIRD_PARTY.md.
 */
#include <math.h>
#include <dirent.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <utime.h>
#include <pthread.h>
#include <SDL2/SDL.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <zlib.h>
#include "recomp_types.h"
#include "win32hle.h"
#include "d3d8_internal.h"
#include "shims.h"

/* The device state the renderer reads: the game's (g_d3d8dev) on the game's threads; on the GL thread, g_rdev, which
 * each queued command fills from its own copy of the state it needs (see "the GL thread"). */
static d3ddev g_rdev;
static __thread d3ddev *t_dev = &g_d3d8dev;
#define DEV t_dev
#define MAX_STAGES 4

/* ------------------------------------------------------------------ GL objects per resource */
typedef struct {
    GLuint   tex;            /* texture (or standalone surface: render target, back buffer) */
    GLuint   fbo;            /* render target surfaces */
    GLuint   depth_rb;       /* depth/stencil surfaces; for render targets, a private depth when the sizes differ */
    uint32_t loaded;         /* version of the loaded resource (+1) */
    uint32_t w, h;
    uint32_t gw, gh;         /* size of the GL texture: smaller than w, h for the full-screen targets at PUNISHER_SCALE */
    int      is_cube;
    int      mip_ok;         /* complete level chain: GLES2 does not sample an incomplete mipmapped texture */
    uint32_t sampler_key;    /* last sampling parameters set */
} glres;

static int g_on;             /* renderer active */
static int g_headless;
static SDL_Window *g_win;
static SDL_GLContext g_sdl_ctx;
static pthread_t g_win_thread;
static int g_view[4];                    /* last 4:3 rectangle in the window, in drawable pixels */
static EGLDisplay g_egl_dpy = EGL_NO_DISPLAY;
static EGLContext g_egl_ctx = EGL_NO_CONTEXT;
static uint32_t g_bb_w, g_bb_h;
/* PUNISHER_SCALE (percent): the render targets of the back buffer's size (the back buffer, the game's scene texture
 * and their depth) get that fraction of the pixels, and the window blit enlarges the result. The game still sees
 * 640x480 surfaces (a smaller mode in the registry stops it at start-up): viewports, clears and readbacks are scaled
 * here, pre-transformed vertices go through the viewport and need nothing. */
static float g_scale = 1.0f;
static int full_size(uint32_t w, uint32_t h) { return g_scale < 1.0f && w == g_bb_w && h == g_bb_h; }
static uint32_t sdim(uint32_t v) { uint32_t r = (uint32_t)((float)v * g_scale + 0.5f); return r ? r : 1; }
static int g_has_packed_ds, g_has_uint_idx;
static GLuint g_white_tex;   /* stage with a texture operation but no texture: (0,0,0,1) like D3D */
static uint64_t g_skipped_vs;

static glres *G(d3dres *r) {
    if (!r->gl) r->gl = calloc(1, sizeof(glres));
    return r->gl;
}

/* ------------------------------------------------------------------ context */
static int ctx_egl_surfaceless(void) {
    PFNEGLGETPLATFORMDISPLAYEXTPROC get_dpy = (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
    if (!get_dpy) { fprintf(stderr, "[gl] eglGetPlatformDisplayEXT missing\n"); return -1; }
    g_egl_dpy = get_dpy(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL);
    EGLint maj, min;
    if (g_egl_dpy == EGL_NO_DISPLAY || !eglInitialize(g_egl_dpy, &maj, &min)) { fprintf(stderr, "[gl] surfaceless EGL not available\n"); return -1; }
    eglBindAPI(EGL_OPENGL_ES_API);
    static const EGLint cfg_attr[] = { EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_SURFACE_TYPE, 0, EGL_NONE };
    EGLConfig cfg; EGLint n = 0;
    if (!eglChooseConfig(g_egl_dpy, cfg_attr, &cfg, 1, &n) || n < 1) { fprintf(stderr, "[gl] no EGL config\n"); return -1; }
    static const EGLint ctx_attr[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
    g_egl_ctx = eglCreateContext(g_egl_dpy, cfg, EGL_NO_CONTEXT, ctx_attr);
    if (g_egl_ctx == EGL_NO_CONTEXT || !eglMakeCurrent(g_egl_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, g_egl_ctx)) {
        fprintf(stderr, "[gl] surfaceless EGL context failed\n"); return -1;
    }
    return 0;
}

static int ctx_sdl_window(uint32_t w, uint32_t h) {
    if (SDL_InitSubSystem(SDL_INIT_VIDEO) != 0) { fprintf(stderr, "[gl] SDL: %s\n", SDL_GetError()); return -1; }
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 2);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
    /* On a console (SDL's KMSDRM driver, no window manager) or with PUNISHER_FULLSCREEN: fullscreen at the
     * display's size; on a desktop: a resizable window at twice the game's size. */
    const char *vd = SDL_GetCurrentVideoDriver();
    int full = getenv("PUNISHER_FULLSCREEN") || (vd && !strcmp(vd, "KMSDRM"));
    g_win = SDL_CreateWindow("The Punisher", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                             full ? (int)w : (int)w * 2, full ? (int)h : (int)h * 2,
                             SDL_WINDOW_OPENGL | (full ? SDL_WINDOW_FULLSCREEN_DESKTOP : SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI));
    if (full) SDL_ShowCursor(SDL_DISABLE);
    if (!g_win) { fprintf(stderr, "[gl] window: %s\n", SDL_GetError()); return -1; }
    if (!(g_sdl_ctx = SDL_GL_CreateContext(g_win))) { fprintf(stderr, "[gl] context: %s\n", SDL_GetError()); return -1; }
    g_win_thread = pthread_self();
    SDL_GL_SetSwapInterval(getenv("PUNISHER_NOVSYNC") ? 0 : 1);
    return 0;
}

/* ------------------------------------------------------------------ statistics (one line every 300 frames) */
static struct {
    uint64_t releases, kept, uploads, upload_bytes, readbacks, compiles, draws, gldraws, batched, bverts, bmats;
    uint64_t bhits, bstores, bstore_bytes, bfallbacks;   /* the batch cache */
    uint64_t progloads;                                  /* programs loaded from the disk cache */
    double draw_s, gldraw_s, swap_s, upload_s, compile_s, readback_s;
    double swap_gl_s, busy_gl_s;
    uint64_t direct, syncs;                  /* draws not batched, waits for the GL thread */             /* the GL thread's swap (blit included) and its time in commands */
    double t_sig, t_tri, t_copy, t_flush;    /* PUNISHER_DRAWTIME: where draw() spends its time */
    double t_setup, t_glflush, t_store;      /* PUNISHER_DRAWTIME: parts of t_flush */
    uint64_t why[24], why_rs[256], why_tss[32];   /* PUNISHER_DRAWTIME: what changed when a state change ended a batch */
} g_stat;
static int g_drawtime = -1;
static double gl_now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec * 1e-9; }

/* ------------------------------------------------------------------ context across threads
 * The game also draws from a timeSetEvent callback (loading screen), which win32hle runs on a thread of
 * its own. Guest execution is serialized anyway (one thread at a time): the context becomes current on the
 * thread that enters the renderer, and is released when that thread gives up the machine (hle_release_hook).
 * Not at every hle_yield, though: those happen at imports whenever another thread waits for the machine,
 * hundreds of times a frame, and releasing a context flushes the GPU (on a tiler like the Mali, the partial
 * frame is written out and read back). There the context goes only if a thread asked for it (g_gl_want). */
static pthread_t g_gl_owner;
static volatile int g_gl_owned, g_gl_want;
extern void (*hle_release_hook)(int yielding);

static void gl_make_current(int on) {
    if (g_win) SDL_GL_MakeCurrent(g_win, on ? g_sdl_ctx : NULL);
    else eglMakeCurrent(g_egl_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, on ? g_egl_ctx : EGL_NO_CONTEXT);
}
static int g_threaded;
static void gl_acquire(void) {
    if (g_threaded) return;            /* the GL thread has the context for good */
    if (g_gl_owned && pthread_equal(g_gl_owner, pthread_self())) return;
    if (g_gl_owned) {                  /* current on a thread that kept it at a yield: ask, and let it run */
        g_gl_want = 1;
        while (g_gl_owned) { hle_block_begin(); usleep(100); hle_block_end(); }
        g_gl_want = 0;
    }
    gl_make_current(1);
    g_gl_owner = pthread_self(); g_gl_owned = 1;
}
static void gl_release(int yielding) {
    if (!g_gl_owned || !pthread_equal(g_gl_owner, pthread_self())) return;
    if (yielding && !g_gl_want) { g_stat.kept++; return; }
    gl_make_current(0);
    g_gl_owned = 0;
    g_stat.releases++;
}

/* ------------------------------------------------------------------ the GL thread
 * The game's thread spent about a third of a frame in the renderer: the GL calls of the batches (state, uniforms,
 * draw calls) and, at Present, waiting for the GPU to finish the frame (the Mali driver's swap waits for the
 * rendering). With the GL thread every GL call happens on a thread of its own, which owns the context: the game's
 * thread batches the draws as before and queues each batch with a copy of its state (bsig), its vertices and its
 * palette; the draws that are not batched (with a copy of the vertices and indices they use), clears and Present
 * are queued too, and the game goes on with the next frame while the GL thread draws this one (at most one frame
 * ahead: Present waits for the previous one). What must see guest memory or the live state as it is now runs on
 * the GL thread after everything queued, while the game's thread waits (gl_sync): readbacks, resource frees, and
 * d3d8gl_flush, called before the game writes a texture (Lock, UpdateTexture, CopyRects), whose upload reads guest
 * memory on the GL thread. Queued commands read the device through g_rdev, which they fill (DEV is per thread);
 * synchronous ones read the game's. Without the thread the same commands run at once, in place.
 * PUNISHER_GLTHREAD: on by default on the console (KMSDRM) and without a window; in a desktop window (X11 or
 * Wayland, whose event pumping and swaps would come from two threads) only with =1; =0 turns it off. */
typedef struct { void (*fn)(void *); void *arg; volatile int *done; } glcmd;
#define GQ_N 512u
static glcmd g_q[GQ_N];
static unsigned g_q_head, g_q_tail;          /* next to run, next free; guarded by g_q_mx */
static int g_q_frames;                       /* Presents queued and not done */
static pthread_mutex_t g_q_mx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_q_cv = PTHREAD_COND_INITIALIZER, g_q_done_cv = PTHREAD_COND_INITIALIZER;
static pthread_t g_gl_thread;

static void gq_push(void (*fn)(void *), void *arg, volatile int *done) {
    pthread_mutex_lock(&g_q_mx);
    while (g_q_tail - g_q_head >= GQ_N) pthread_cond_wait(&g_q_done_cv, &g_q_mx);
    g_q[g_q_tail % GQ_N] = (glcmd){ fn, arg, done };
    g_q_tail++;
    pthread_cond_signal(&g_q_cv);
    pthread_mutex_unlock(&g_q_mx);
}
static void *gl_thread_main(void *unused) {
    (void)unused;
    t_dev = &g_rdev;
    gl_make_current(1);
    for (;;) {
        pthread_mutex_lock(&g_q_mx);
        while (g_q_head == g_q_tail) pthread_cond_wait(&g_q_cv, &g_q_mx);
        glcmd c = g_q[g_q_head % GQ_N];
        pthread_mutex_unlock(&g_q_mx);
        double t0 = gl_now();
        c.fn(c.arg);
        g_stat.busy_gl_s += gl_now() - t0;
        pthread_mutex_lock(&g_q_mx);
        g_q_head++;
        if (c.done) *c.done = 1;
        pthread_cond_broadcast(&g_q_done_cv);
        pthread_mutex_unlock(&g_q_mx);
    }
    return NULL;
}
/* A queued command: fn(arg) reads the device as DEV (g_rdev, which it fills) and frees arg. */
static void gl_async(void (*fn)(void *), void *arg) {
    if (!g_threaded) { t_dev = &g_rdev; fn(arg); t_dev = &g_d3d8dev; return; }
    gq_push(fn, arg, NULL);
}
/* fn(arg) on the GL thread after everything queued, reading the game's device; the caller waits for it. */
typedef struct { void (*fn)(void *); void *arg; } glsync;
static void gl_sync_run(void *a) { glsync *w = a; t_dev = &g_d3d8dev; w->fn(w->arg); t_dev = &g_rdev; }
static void gl_sync(void (*fn)(void *), void *arg) {
    if (!g_threaded) { fn(arg); return; }
    g_stat.syncs++;
    glsync w = { fn, arg };
    volatile int done = 0;
    gq_push(gl_sync_run, &w, &done);
    pthread_mutex_lock(&g_q_mx);
    while (!done) pthread_cond_wait(&g_q_done_cv, &g_q_mx);
    pthread_mutex_unlock(&g_q_mx);
}
static void gl_noop(void *unused) { (void)unused; }

/* ------------------------------------------------------------------ shaders: utilities */
static int g_nprogs;
static void gs_reset(void);
static GLuint compile(GLenum type, const char *src) {
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, NULL);
    glCompileShader(s);
    GLint ok; glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[2048]; glGetShaderInfoLog(s, sizeof log, NULL, log);
        fprintf(stderr, "[gl] shader %u not compiled (glGetError 0x%X, programs %d):\n%s\n--- source ---\n%s\n",
                s, glGetError(), g_nprogs, log, src);
        hle_fatal("d3d8_gl: shader not compiled");
    }
    return s;
}

/* ------------------------------------------------------------------ program binaries on disk
 * A program takes some 200 ms to compile and link on the Mali-G31: the dozen a mission needs at its start, and those
 * of each new effect later, stall the game. Linked programs are saved (glGetProgramBinary, GLES 3 or
 * OES_get_program_binary) in PUNISHER_SHADER_CACHE (default "shadercache" in the game directory), one file per
 * program named by a hash of its sources and of the GL renderer and version; the next runs load them. A binary
 * the driver refuses (another driver version) is compiled again and saved over. A loaded binary is touched, and the
 * files not used for 30 days (programs of an older build, whose sources changed) are deleted at start.
 * PUNISHER_SHADER_CACHE=off turns it off. */
static PFNGLGETPROGRAMBINARYOESPROC g_get_progbin;
static PFNGLPROGRAMBINARYOESPROC g_progbin;
static const char *g_progbin_dir;
static uint64_t g_progbin_salt;
static uint64_t fnv64(uint64_t h, const char *s) { for (; *s; s++) h = (h ^ (uint8_t)*s) * 1099511628211ull; return (h ^ 0xFF) * 1099511628211ull; }
static void progbin_init(void) {
    const char *dir = getenv("PUNISHER_SHADER_CACHE");
    if (dir && !strcmp(dir, "off")) return;
    const char *ext = (const char *)glGetString(GL_EXTENSIONS), *ver = (const char *)glGetString(GL_VERSION);
    const char *ren = (const char *)glGetString(GL_RENDERER);
    int es3 = ver && !strncmp(ver, "OpenGL ES 3", 11);
    if (es3) {
        g_get_progbin = (PFNGLGETPROGRAMBINARYOESPROC)eglGetProcAddress("glGetProgramBinary");
        g_progbin = (PFNGLPROGRAMBINARYOESPROC)eglGetProcAddress("glProgramBinary");
    } else if (ext && strstr(ext, "GL_OES_get_program_binary")) {
        g_get_progbin = (PFNGLGETPROGRAMBINARYOESPROC)eglGetProcAddress("glGetProgramBinaryOES");
        g_progbin = (PFNGLPROGRAMBINARYOESPROC)eglGetProcAddress("glProgramBinaryOES");
    }
    GLint nfmt = 0;
    glGetIntegerv(GL_NUM_PROGRAM_BINARY_FORMATS_OES, &nfmt);
    while (glGetError() != GL_NO_ERROR) {}
    if (!g_get_progbin || !g_progbin || nfmt <= 0) {
        g_get_progbin = NULL; g_progbin = NULL;
        fprintf(stderr, "[gl] no program binaries: shaders are compiled at every run\n");
        return;
    }
    g_progbin_dir = dir && *dir ? dir : "shadercache";
    mkdir(g_progbin_dir, 0755);
    DIR *d = opendir(g_progbin_dir);
    struct dirent *de;
    time_t now = time(NULL);
    int pruned = 0;
    while (d && (de = readdir(d))) {
        size_t n = strlen(de->d_name);
        if (n < 5 || (strcmp(de->d_name + n - 4, ".bin") && strcmp(de->d_name + n - 4, ".tmp"))) continue;
        char path[512]; struct stat st;
        snprintf(path, sizeof path, "%s/%s", g_progbin_dir, de->d_name);
        if (!stat(path, &st) && now - st.st_mtime > 30 * 86400 && !remove(path)) pruned++;
    }
    if (d) closedir(d);
    if (pruned) fprintf(stderr, "[gl] %d program binaries unused for 30 days deleted\n", pruned);
    g_progbin_salt = fnv64(fnv64(14695981039346656037ull, ren ? ren : ""), ver ? ver : "");
    fprintf(stderr, "[gl] program binaries cached in %s\n", g_progbin_dir);
}
static void progbin_path(char *path, size_t n, uint64_t key) { snprintf(path, n, "%s/%016llx.bin", g_progbin_dir, (unsigned long long)key); }
static int progbin_load(GLuint p, uint64_t key) {
    char path[512]; progbin_path(path, sizeof path, key);
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    uint32_t hdr[3] = { 0 }; void *data = NULL; GLint ok = 0;
    if (fread(hdr, 4, 3, f) == 3 && hdr[0] == 0x31425350u && hdr[2] && hdr[2] < (64u << 20) && (data = malloc(hdr[2])) &&
        fread(data, 1, hdr[2], f) == hdr[2]) {
        g_progbin(p, (GLenum)hdr[1], data, (GLint)hdr[2]);
        glGetProgramiv(p, GL_LINK_STATUS, &ok);
        while (glGetError() != GL_NO_ERROR) {}
    }
    free(data); fclose(f);
    if (ok) utime(path, NULL);                  /* in use: kept by the pruning in progbin_init */
    return ok;
}
static void progbin_save(GLuint p, uint64_t key) {
    GLint len = 0; glGetProgramiv(p, GL_PROGRAM_BINARY_LENGTH_OES, &len);
    if (len <= 0) return;
    void *data = malloc((size_t)len); GLenum fmt = 0; GLsizei got = 0;
    g_get_progbin(p, len, &got, &fmt, data);
    if (glGetError() == GL_NO_ERROR && got > 0) {
        char path[512], tmp[520]; progbin_path(path, sizeof path, key);
        snprintf(tmp, sizeof tmp, "%s.tmp", path);
        FILE *f = fopen(tmp, "wb");
        uint32_t hdr[3] = { 0x31425350u /* "PSB1" */, (uint32_t)fmt, (uint32_t)got };
        if (f) {
            int ok = fwrite(hdr, 4, 3, f) == 3 && fwrite(data, 1, (size_t)got, f) == (size_t)got;
            if (fclose(f) == 0 && ok) rename(tmp, path); else remove(tmp);
        }
    }
    free(data);
}

static GLuint link_program(const char *vs, const char *fs, const char *const *attribs, int nattr) {
    GLuint p = glCreateProgram();
    uint64_t key = 0;
    if (g_progbin) {
        key = fnv64(fnv64(g_progbin_salt, vs), fs);
        for (int i = 0; i < nattr; i++) key = fnv64(key, attribs[i]);
        if (progbin_load(p, key)) { g_stat.progloads++; return p; }
    }
    glAttachShader(p, compile(GL_VERTEX_SHADER, vs));
    glAttachShader(p, compile(GL_FRAGMENT_SHADER, fs));
    for (int i = 0; i < nattr; i++) glBindAttribLocation(p, (GLuint)i, attribs[i]);
    glLinkProgram(p);
    GLint ok; glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[2048]; glGetProgramInfoLog(p, sizeof log, NULL, log);
        fprintf(stderr, "[gl] program not linked:\n%s\n", log);
        hle_fatal("d3d8_gl: program not linked");
    }
    if (g_progbin) progbin_save(p, key);
    return p;
}

/* ------------------------------------------------------------------ pipeline fixed-function */
enum { A_POS, A_DIFFUSE, A_SPECULAR, A_TC0, A_WEIGHT = A_TC0 + MAX_STAGES, A_NORMAL, A_PALIDX, A_TSLOT, A_COUNT };
static const char *const g_attr_names[A_COUNT] = { "a_pos", "a_diffuse", "a_specular", "a_tc0", "a_tc1", "a_tc2", "a_tc3",
                                                   "a_weight", "a_normal", "a_pi", "a_ts" };
#define MAX_LIGHTS 8

typedef struct {
    uint32_t rhw;
    /* transformed vertices: matrix blending and lighting */
    uint32_t nmat;                /* blended WORLD(i) matrices: 1..4 (VERTEXBLEND + 1) */
    uint32_t pal;                 /* batch: the matrices come from the palette u_pal, from index a_pi */
    uint32_t lighting, nlights, localviewer, normalize, spec_light;
    uint32_t matsrc[4];           /* diffuse, specular, ambient, emissive: 0 material, 1 color1, 2 color2 */
    uint32_t nstages;
    uint32_t st[MAX_STAGES][9];   /* colorop, carg1, carg2, carg0, alphaop, aarg1, aarg2, aarg0, resultarg */
    uint32_t alpha_func;          /* 0 = alpha test off */
    uint32_t specular;
    /* fog: 0 off, 1 factor = vertex specular alpha, 2 per-vertex formula, 3 per-pixel (table) formula;
     * fog_eq: D3DFOG_EXP 1, EXP2 2, LINEAR 3; fog_range: vertex fog on the real distance (RANGEFOGENABLE) */
    uint32_t fog, fog_eq, fog_range;
    uint32_t ntex;                /* batch with several stage-0 textures: 2..BT_MAX samplers, chosen by a_ts */
} ffp_key;

typedef struct {
    ffp_key key;
    GLuint  prog;
    GLint   u_wv, u_proj, u_rhw, u_halfpx, u_tfactor, u_aref;
    GLint   u_mat, u_power, u_gamb, u_light;
    GLint   u_fog, u_fogcolor;
    GLint   u_pal, u_tfs;
    /* the uniform values last sent to this program (a uniform keeps its value in the program): resent only when
     * they change; `set` is 0 until the first time */
    int     set;
    float   c_proj[16], c_halfpx[2], c_rhw[4], c_tfactor[4], c_aref[1], c_fog[4], c_fogcolor[4];
    float   c_light[4 + 1 + 4 + MAX_LIGHTS * 7 * 4];   /* material, power, global ambient, lights */
} ffp_prog;

/* Matrix palette of a batch: each batched draw's WORLD(i) * VIEW matrices, 3 vec4 each (the first three columns of
 * the D3D matrix, as rows: camera-space x, y, z = dot(row, vec4(p, 1))). Its size follows the driver's vertex
 * uniform space (d3d8gl_init). */
#define PAL_MAX 256
#define BT_MAX 8                  /* stage-0 textures (slots) of a batch */
static uint32_t g_pal_max = 64;

/* On GLES 3 the palette is a uniform block (PalBlock) in a uniform buffer: glUniform4fv took 3.4 ms a frame on the
 * R36S for the bench scene's 150 KB of matrices (the driver's per-element path), a buffer write is a memcpy. The
 * palettes go one after the other in a ring buffer, written unsynchronised (the GPU never reads past what was
 * written, and a range is not written again before the buffer is orphaned at the wrap). The fixed-function shaders
 * are then GLSL ES 3.00 (see ffp_vs, ffp_fs). PUNISHER_NOUBO=1 keeps the uniform array. */
#define GL_UNIFORM_BUFFER_ 0x8A11
#define GL_MAX_UNIFORM_BLOCK_SIZE_ 0x8A30
#define GL_UNIFORM_BUFFER_OFFSET_ALIGNMENT_ 0x8A34
#define GL_MAP_WRITE_BIT_ 0x0002
#define GL_MAP_INVALIDATE_RANGE_BIT_ 0x0004
#define GL_MAP_UNSYNCHRONIZED_BIT_ 0x0020
static void (*p_glBindBufferRange)(GLenum, GLuint, GLuint, GLintptr, GLsizeiptr);
static GLuint (*p_glGetUniformBlockIndex)(GLuint, const GLchar *);
static void (*p_glUniformBlockBinding)(GLuint, GLuint, GLuint);
static void *(*p_glMapBufferRange)(GLenum, GLintptr, GLsizeiptr, GLbitfield);
static GLboolean (*p_glUnmapBuffer)(GLenum);
static int g_ubo;                              /* the palette is a uniform block */
static GLuint g_ubo_buf;
static size_t g_ubo_size, g_ubo_off, g_ubo_align, g_ubo_block;   /* ring size, next offset, alignment, block size */
static void ubo_init(void) {
    const char *ver = (const char *)glGetString(GL_VERSION);
    if (getenv("PUNISHER_NOUBO") || !ver || strncmp(ver, "OpenGL ES 3", 11)) return;
    p_glBindBufferRange = (void (*)(GLenum, GLuint, GLuint, GLintptr, GLsizeiptr))eglGetProcAddress("glBindBufferRange");
    p_glGetUniformBlockIndex = (GLuint (*)(GLuint, const GLchar *))eglGetProcAddress("glGetUniformBlockIndex");
    p_glUniformBlockBinding = (void (*)(GLuint, GLuint, GLuint))eglGetProcAddress("glUniformBlockBinding");
    p_glMapBufferRange = (void *(*)(GLenum, GLintptr, GLsizeiptr, GLbitfield))eglGetProcAddress("glMapBufferRange");
    p_glUnmapBuffer = (GLboolean (*)(GLenum))eglGetProcAddress("glUnmapBuffer");
    if (!p_glBindBufferRange || !p_glGetUniformBlockIndex || !p_glUniformBlockBinding || !p_glMapBufferRange || !p_glUnmapBuffer)
        return;
    GLint maxb = 0, align = 0;
    glGetIntegerv(GL_MAX_UNIFORM_BLOCK_SIZE_, &maxb);
    glGetIntegerv(GL_UNIFORM_BUFFER_OFFSET_ALIGNMENT_, &align);
    while (glGetError() != GL_NO_ERROR) {}
    uint32_t mats = (uint32_t)(maxb > 0 ? maxb : 0) / 48u;
    if (mats < 16 || align <= 0) return;
    if (g_pal_max > mats) g_pal_max = mats;
    g_ubo_align = (size_t)align;
    g_ubo_block = (size_t)g_pal_max * 48;
    g_ubo_size = (size_t)4 << 20;
    glGenBuffers(1, &g_ubo_buf);
    glBindBuffer(GL_UNIFORM_BUFFER_, g_ubo_buf);
    glBufferData(GL_UNIFORM_BUFFER_, (GLsizeiptr)g_ubo_size, NULL, GL_STREAM_DRAW);
    g_ubo_off = 0;
    g_ubo = 1;
}
/* Writes a palette of n matrices in the ring and binds it to the block (binding 0). */
static void ubo_palette(const float *pal, uint32_t n) {
    size_t bytes = (size_t)n * 48;
    glBindBuffer(GL_UNIFORM_BUFFER_, g_ubo_buf);
    if (g_ubo_off + g_ubo_block > g_ubo_size) {     /* wrap: new storage, the old stays with the GPU's pending draws */
        glBufferData(GL_UNIFORM_BUFFER_, (GLsizeiptr)g_ubo_size, NULL, GL_STREAM_DRAW);
        g_ubo_off = 0;
    }
    void *m = p_glMapBufferRange(GL_UNIFORM_BUFFER_, (GLintptr)g_ubo_off, (GLsizeiptr)bytes,
                                 GL_MAP_WRITE_BIT_ | GL_MAP_INVALIDATE_RANGE_BIT_ | GL_MAP_UNSYNCHRONIZED_BIT_);
    if (m) { memcpy(m, pal, bytes); p_glUnmapBuffer(GL_UNIFORM_BUFFER_); }
    p_glBindBufferRange(GL_UNIFORM_BUFFER_, 0, g_ubo_buf, (GLintptr)g_ubo_off, (GLsizeiptr)g_ubo_block);
    g_ubo_off += (bytes + g_ubo_align - 1) / g_ubo_align * g_ubo_align;
}

#define MAX_PROGS 512
static ffp_prog g_progs[MAX_PROGS];

static const char *k_vs_head =
    "precision highp float;\n"
    "attribute vec4 a_pos;\nattribute vec4 a_diffuse;\nattribute vec4 a_specular;\n"
    "attribute vec4 a_tc0;\nattribute vec4 a_tc1;\nattribute vec4 a_tc2;\nattribute vec4 a_tc3;\n"
    "attribute vec4 a_weight;\nattribute vec3 a_normal;\nattribute float a_pi;\nattribute float a_ts;\n"
    "uniform mat4 u_wv[4];\nuniform mat4 u_proj;\nuniform vec4 u_rhw;\nuniform vec2 u_halfpx;\n"
    /* material: diffuse, ambient, specular, emissive; lights: pos (w = range), dir (w = type), diffuse, specular,
     * ambient, attenuation (att0, att1, att2, falloff), spot (cos theta/2, cos phi/2) */
    "uniform vec4 u_mat[4];\nuniform float u_power;\nuniform vec4 u_gamb;\nuniform vec4 u_light[" "56" "];\n"
    "uniform vec4 u_fog;\n"                                                       /* start, end, density */
    "varying vec4 v_diffuse;\nvarying vec4 v_specular;\nvarying float v_fog;\n"
    "varying vec4 v_tc0;\nvarying vec4 v_tc1;\nvarying vec4 v_tc2;\nvarying vec4 v_tc3;\n";

/* D3D fog factor (1 = no fog) for a distance d, as a GLSL function of the key's equation. */
static const char *fog_func(uint32_t eq) {
    switch (eq) {
    case 1:  return "float fogf(float d) { return clamp(exp(-d * u_fog.z), 0.0, 1.0); }\n";
    case 2:  return "float fogf(float d) { float x = d * u_fog.z; return clamp(exp(-x * x), 0.0, 1.0); }\n";
    default: return "float fogf(float d) { return u_fog.y != u_fog.x ? clamp((u_fog.y - d) / (u_fog.y - u_fog.x), 0.0, 1.0)"
                    " : (d < u_fog.y ? 1.0 : 0.0); }\n";
    }
}

/* The vertex shader's fog output: v_fog is the factor (modes 1, 2) or the depth for the pixel shader (mode 3).
 * `depth` is the GLSL expression of the eye-space depth, `pos` that of the eye-space position (or NULL). */
static size_t fog_vs(char *out, size_t n, const ffp_key *k, const char *depth, const char *pos) {
    switch (k->fog) {
    case 1:  return (size_t)snprintf(out, n, "    v_fog = a_specular.w;\n");
    case 2:  return (size_t)snprintf(out, n, "    v_fog = fogf(%s);\n", k->fog_range && pos ? pos : depth);
    case 3:  return (size_t)snprintf(out, n, "    v_fog = %s;\n", depth);
    default: return (size_t)snprintf(out, n, "    v_fog = 1.0;\n");
    }
}

/* Fixed-function vertex shader. D3D matrices and vectors (rows) are loaded as they are: for GL they are columns,
 * so M * v in GLSL is D3D's v * M. Lighting follows D3D8, in camera space. */
static void ffp_vs(char *out, size_t n, const ffp_key *k) {
    size_t p = 0;
#define EMIT(...) p += (size_t)snprintf(out + p, p < n ? n - p : 0, __VA_ARGS__)
    if (g_ubo) EMIT("#version 300 es\n#define attribute in\n#define varying out\n");
    EMIT("%s", k_vs_head);
    if (k->pal && g_ubo) EMIT("layout(std140) uniform PalBlock { vec4 u_pal[%u]; };\n", 3 * g_pal_max);
    else if (k->pal) EMIT("uniform vec4 u_pal[%u];\n", 3 * g_pal_max);
    /* the slot and its texture factor are the same over a triangle: flat when the shaders are GLSL ES 3.00 */
    if (k->ntex > 1) EMIT("uniform vec4 u_tfs[%u];\n%svarying float v_ts;\n%svarying vec4 v_tf;\n", BT_MAX,
                          g_ubo ? "flat " : "", g_ubo ? "flat " : "");
    if (k->fog == 2) EMIT("%s", fog_func(k->fog_eq));
    EMIT("void main() {\n");
    EMIT("    v_tc0 = a_tc0; v_tc1 = a_tc1; v_tc2 = a_tc2; v_tc3 = a_tc3;\n");
    if (k->ntex > 1) EMIT("    v_ts = a_ts;\n    v_tf = u_tfs[int(a_ts + 0.5)];\n");
    if (k->rhw) {
        /* XYZRHW: D3D pixels (centre at integer coordinates) -> viewport NDC; z in [0,1]; w = 1/rhw */
        EMIT("    float w = (a_pos.w > 0.0) ? 1.0 / a_pos.w : 1.0;\n"
             "    vec2 ndc = a_pos.xy * u_rhw.xy + u_rhw.zw;\n"
             "    gl_Position = vec4(ndc * w, (a_pos.z * 2.0 - 1.0) * w, w);\n"
             "    v_diffuse = a_diffuse.zyxw;\n    v_specular = a_specular.zyxw;\n");
        p += fog_vs(out + p, p < n ? n - p : 0, k, "w", NULL);
        EMIT("}\n");
        return;
    }
    EMIT("    vec4 p0 = vec4(a_pos.xyz, 1.0);\n");
    if (k->pal) {
        /* batched draws: matrix m of the vertex is u_pal[3 * (a_pi + m) ..], weights as for WORLD(m) */
        static const char *wc[3] = { "a_weight.x", "a_weight.y", "a_weight.z" };
        EMIT("    int pb = int(a_pi + 0.5) * 3;\n    vec4 ep = vec4(0.0, 0.0, 0.0, 1.0);\n    vec3 en = vec3(0.0);\n");
        if (k->nmat > 1) EMIT("    float wl = 1.0;\n");
        for (uint32_t i = 0; i < k->nmat; i++) {
            char w[32];
            if (k->nmat == 1) snprintf(w, sizeof w, "1.0");
            else if (i + 1 < k->nmat) { snprintf(w, sizeof w, "%s", wc[i]); }
            else snprintf(w, sizeof w, "wl");
            EMIT("    { vec4 r0 = u_pal[pb + %u], r1 = u_pal[pb + %u], r2 = u_pal[pb + %u];\n"
                 "      ep.xyz += %s * vec3(dot(r0, p0), dot(r1, p0), dot(r2, p0));\n"
                 "      en += %s * vec3(dot(r0.xyz, a_normal), dot(r1.xyz, a_normal), dot(r2.xyz, a_normal)); }\n",
                 3 * i, 3 * i + 1, 3 * i + 2, w, w);
            if (k->nmat > 1 && i + 1 < k->nmat) EMIT("    wl -= %s;\n", wc[i]);
        }
    } else if (k->nmat == 1) {
        EMIT("    vec4 ep = u_wv[0] * p0;\n    vec3 en = mat3(u_wv[0]) * a_normal;\n");
    } else {
        static const char *wc[3] = { "a_weight.x", "a_weight.y", "a_weight.z" };
        EMIT("    float wl = 1.0;\n    vec4 ep = vec4(0.0);\n    vec3 en = vec3(0.0);\n");
        for (uint32_t i = 0; i + 1 < k->nmat; i++)
            EMIT("    ep += %s * (u_wv[%u] * p0); en += %s * (mat3(u_wv[%u]) * a_normal); wl -= %s;\n", wc[i], i, wc[i], i, wc[i]);
        EMIT("    ep += wl * (u_wv[%u] * p0); en += wl * (mat3(u_wv[%u]) * a_normal);\n", k->nmat - 1, k->nmat - 1);
    }
    /* D3D clip (z in [0,w]) -> GL clip; y flipped (drawing is upside down) + half a pixel */
    EMIT("    vec4 cp = u_proj * ep;\n"
         "    gl_Position = vec4(cp.x + u_halfpx.x * cp.w, -cp.y + u_halfpx.y * cp.w, cp.z * 2.0 - cp.w, cp.w);\n");
    p += fog_vs(out + p, p < n ? n - p : 0, k, "abs(ep.z)", "length(ep.xyz)");
    if (!k->lighting) {
        EMIT("    v_diffuse = a_diffuse.zyxw;\n    v_specular = a_specular.zyxw;\n}\n");
        return;
    }
    static const char *msrc[3][4] = {
        { "u_mat[0]", "u_mat[2]", "u_mat[1]", "u_mat[3]" }, { "a_diffuse.zyxw", "a_diffuse.zyxw", "a_diffuse.zyxw", "a_diffuse.zyxw" },
        { "a_specular.zyxw", "a_specular.zyxw", "a_specular.zyxw", "a_specular.zyxw" } };
    EMIT("    vec4 md = %s, ms = %s, ma = %s, me = %s;\n",
         msrc[k->matsrc[0] % 3][0], msrc[k->matsrc[1] % 3][1], msrc[k->matsrc[2] % 3][2], msrc[k->matsrc[3] % 3][3]);
    EMIT("    vec3 P = ep.xyz;\n    vec3 N = %s;\n", k->normalize ? "(dot(en, en) > 0.0 ? normalize(en) : en)" : "en");
    EMIT("    vec3 V = %s;\n", k->localviewer ? "normalize(-P)" : "vec3(0.0, 0.0, 1.0)");
    EMIT("    vec3 amb = u_gamb.rgb, dif = vec3(0.0), spc = vec3(0.0);\n");
    for (uint32_t i = 0; i < k->nlights; i++) {
        uint32_t b = i * 7;
        EMIT("    {\n        vec3 L; float att = 1.0;\n"
             "        if (u_light[%u].w < 2.5) {\n"                                   /* 1 point, 2 spot; 3 directional */
             "            vec3 d = u_light[%u].xyz - P; float dist = length(d); L = d / max(dist, 1e-6);\n"
             "            vec4 at = u_light[%u];\n"
             "            att = dist <= u_light[%u].w ? 1.0 / max(at.x + at.y * dist + at.z * dist * dist, 1e-6) : 0.0;\n"
             "            if (u_light[%u].w > 1.5) {\n"
             "                vec4 sp = u_light[%u]; float rho = dot(-L, u_light[%u].xyz);\n"
             "                att *= rho > sp.x ? 1.0 : (rho <= sp.y ? 0.0 : pow(max((rho - sp.y) / max(sp.x - sp.y, 1e-6), 0.0), at.w));\n"
             "            }\n"
             "        } else L = -u_light[%u].xyz;\n"
             "        float ndl = max(dot(N, L), 0.0);\n"
             "        amb += u_light[%u].rgb * att;\n"
             "        dif += u_light[%u].rgb * (ndl * att);\n",
             b + 1, b + 0, b + 5, b + 0, b + 1, b + 6, b + 1, b + 1, b + 4, b + 2);
        if (k->spec_light)
            EMIT("        if (ndl > 0.0) { vec3 H = normalize(L + V); float nh = max(dot(N, H), 0.0);\n"
                 "            spc += u_light[%u].rgb * ((u_power > 0.0 ? pow(nh, u_power) : 1.0) * att); }\n", b + 3);
        EMIT("    }\n");
    }
    EMIT("    v_diffuse = vec4(clamp(me.rgb + ma.rgb * amb + md.rgb * dif, 0.0, 1.0), clamp(md.a, 0.0, 1.0));\n");
    EMIT("    v_specular = vec4(%s, 0.0);\n}\n", k->spec_light ? "clamp(ms.rgb * spc, 0.0, 1.0)" : "vec3(0.0)");
#undef EMIT
}

/* D3DTA_* argument as a vec4 expression. */
static void ffp_arg(char *o, size_t n, uint32_t a, int stage) {
    char base[32];
    switch (a & 0xF) {
    case 0: snprintf(base, sizeof base, "v_diffuse"); break;
    case 1: snprintf(base, sizeof base, stage == 0 ? "v_diffuse" : "cur"); break;
    case 2: snprintf(base, sizeof base, "t%d", stage); break;
    case 3: snprintf(base, sizeof base, "u_tfactor"); break;
    case 4: snprintf(base, sizeof base, "v_specular"); break;
    case 5: snprintf(base, sizeof base, "tmp"); break;
    default: snprintf(base, sizeof base, "vec4(1.0)"); break;
    }
    char m[64];
    if (a & 0x20) snprintf(m, sizeof m, "vec4(%s.a)", base); else snprintf(m, sizeof m, "%s", base);
    if (a & 0x10) snprintf(o, n, "(vec4(1.0) - %s)", m); else snprintf(o, n, "%s", m);
}

/* D3DTOP_* operation as a vec4 expression. */
static void ffp_op(char *o, size_t n, uint32_t op, const uint32_t *args3, int stage) {
    char a0[80], a1[80], a2[80];
    ffp_arg(a0, sizeof a0, args3[0], stage); ffp_arg(a1, sizeof a1, args3[1], stage); ffp_arg(a2, sizeof a2, args3[2], stage);
    char tex[8]; snprintf(tex, sizeof tex, "t%d", stage);
    switch (op) {
    case 2:  snprintf(o, n, "%s", a1); break;
    case 3:  snprintf(o, n, "%s", a2); break;
    case 4:  snprintf(o, n, "%s * %s", a1, a2); break;
    case 5:  snprintf(o, n, "%s * %s * 2.0", a1, a2); break;
    case 6:  snprintf(o, n, "%s * %s * 4.0", a1, a2); break;
    case 7:  snprintf(o, n, "%s + %s", a1, a2); break;
    case 8:  snprintf(o, n, "%s + %s - vec4(0.5)", a1, a2); break;
    case 9:  snprintf(o, n, "(%s + %s - vec4(0.5)) * 2.0", a1, a2); break;
    case 10: snprintf(o, n, "%s - %s", a1, a2); break;
    case 11: snprintf(o, n, "%s + %s - %s * %s", a1, a2, a1, a2); break;
    case 12: snprintf(o, n, "mix(%s, %s, v_diffuse.a)", a2, a1); break;
    case 13: snprintf(o, n, "mix(%s, %s, %s.a)", a2, a1, tex); break;
    case 14: snprintf(o, n, "mix(%s, %s, u_tfactor.a)", a2, a1); break;
    case 15: snprintf(o, n, "%s + %s * (1.0 - %s.a)", a1, a2, tex); break;
    case 16: snprintf(o, n, "mix(%s, %s, %s.a)", a2, a1, stage == 0 ? "v_diffuse" : "cur"); break;
    case 18: snprintf(o, n, "%s + vec4(%s.a) * %s", a1, a1, a2); break;
    case 19: snprintf(o, n, "%s * %s + vec4(%s.a)", a1, a2, a1); break;
    case 20: snprintf(o, n, "vec4(1.0 - %s.a) * %s + %s", a1, a2, a1); break;
    case 21: snprintf(o, n, "(vec4(1.0) - %s) * %s + vec4(%s.a)", a1, a2, a1); break;
    case 24: snprintf(o, n, "vec4(clamp(dot((%s.rgb - 0.5) * 2.0, (%s.rgb - 0.5) * 2.0), 0.0, 1.0))", a1, a2); break;
    case 25: snprintf(o, n, "%s + %s * %s", a0, a1, a2); break;
    case 26: snprintf(o, n, "mix(%s, %s, %s)", a2, a1, a0); break;
    default: snprintf(o, n, "%s", stage == 0 ? "v_diffuse" : "cur"); break;   /* 17 PREMODULATE, 22/23 bump: pass through */
    }
}

static const char *k_cmp[8] = { "false", "a < r", "a == r", "a <= r", "a > r", "a != r", "a >= r", "true" };

/* The stage-0 sample of a multi-texture batch: a binary tree of slot compares over samplers lo..hi-1 (at most 3
 * compares for 8 slots, instead of a chain of 7). */
static size_t slot_tree(char *out, size_t n, uint32_t lo, uint32_t hi, int depth) {
    size_t p = 0;
    if (hi - lo == 1) return (size_t)snprintf(out, n, "%*st0 = texture2D(s%u, v_tc0.xy);\n", 4 * depth, "", lo);
    uint32_t mid = (lo + hi) / 2;
    p += (size_t)snprintf(out + p, p < n ? n - p : 0, "%*sif (v_ts < %u.5) {\n", 4 * depth, "", mid - 1);
    p += slot_tree(out + p, p < n ? n - p : 0, lo, mid, depth + 1);
    p += (size_t)snprintf(out + p, p < n ? n - p : 0, "%*s} else {\n", 4 * depth, "");
    p += slot_tree(out + p, p < n ? n - p : 0, mid, hi, depth + 1);
    p += (size_t)snprintf(out + p, p < n ? n - p : 0, "%*s}\n", 4 * depth, "");
    return p;
}

static void ffp_fs(char *out, size_t n, const ffp_key *k) {
    size_t p = 0;
#define EMIT(...) p += (size_t)snprintf(out + p, p < n ? n - p : 0, __VA_ARGS__)
    if (g_ubo) EMIT("#version 300 es\n#define varying in\n#define texture2D texture\nout mediump vec4 o_color;\n");
    EMIT("precision mediump float;\n"
         "varying vec4 v_diffuse;\nvarying vec4 v_specular;\n"
         "varying highp vec4 v_tc0;\nvarying highp vec4 v_tc1;\nvarying highp vec4 v_tc2;\nvarying highp vec4 v_tc3;\n"
         "uniform float u_aref;\n"
         "varying highp float v_fog;\nuniform highp vec4 u_fog;\nuniform vec4 u_fogcolor;\n");
    /* several slots: the texture factor is the slot's, from the vertex shader */
    if (k->ntex > 1) EMIT("%svarying vec4 v_tf;\n#define u_tfactor v_tf\n", g_ubo ? "flat " : "");
    else EMIT("uniform vec4 u_tfactor;\n");
    if (k->fog == 3) EMIT("highp %s", fog_func(k->fog_eq));
    if (k->ntex > 1) {
        /* stage 0 from one of ntex textures, by the triangle's slot (the same for the whole triangle, and GPUs shade
         * pixel quads of one triangle: the branch is the same across a quad and mipmapping keeps its derivatives) */
        EMIT("%svarying float v_ts;\n", g_ubo ? "flat " : "");
        for (uint32_t t = 0; t < k->ntex; t++) EMIT("uniform sampler2D s%u;\n", t);
        EMIT("void main() {\n    vec4 cur = v_diffuse;\n    vec4 tmp = vec4(0.0);\n    vec4 t0;\n");
        p += slot_tree(out + p, p < n ? n - p : 0, 0, k->ntex, 1);
    } else {
        for (uint32_t s = 0; s < k->nstages; s++) EMIT("uniform sampler2D s%u;\n", s);
        EMIT("void main() {\n    vec4 cur = v_diffuse;\n    vec4 tmp = vec4(0.0);\n");
        for (uint32_t s = 0; s < k->nstages; s++) EMIT("    vec4 t%u = texture2D(s%u, v_tc%u.xy);\n", s, s, s);
    }
    for (uint32_t s = 0; s < k->nstages; s++) {
        const uint32_t *t = k->st[s];
        uint32_t cargs[3] = { t[3], t[1], t[2] }, aargs[3] = { t[7], t[5], t[6] };
        char c[512], a[512];
        ffp_op(c, sizeof c, t[0], cargs, (int)s);
        ffp_op(a, sizeof a, t[4] == 1 ? 2 : t[4], aargs, (int)s);   /* alphaop disable: keeps the current alpha */
        if (t[4] == 1) snprintf(a, sizeof a, "%s", s == 0 ? "v_diffuse" : "cur");
        const char *dst = (t[8] & 0xF) == 5 ? "tmp" : "cur";
        EMIT("    {\n        vec3 c = clamp((%s).rgb, 0.0, 1.0);\n        float a = clamp((%s).a, 0.0, 1.0);\n"
             "        %s = vec4(c, a);\n    }\n", c, a, dst);
    }
    if (k->specular) EMIT("    cur.rgb = clamp(cur.rgb + v_specular.rgb, 0.0, 1.0);\n");
    if (k->alpha_func) EMIT("    { float a = floor(cur.a * 255.0 + 0.5); float r = u_aref; if (!(%s)) discard; }\n", k_cmp[k->alpha_func & 7]);
    if (k->fog) EMIT("    cur.rgb = mix(u_fogcolor.rgb, cur.rgb, %s);\n", k->fog == 3 ? "fogf(v_fog)" : "clamp(v_fog, 0.0, 1.0)");
    EMIT("    %s = cur;\n}\n", g_ubo ? "o_color" : "gl_FragColor");
#undef EMIT
}

static ffp_prog *ffp_get(const ffp_key *k) {
    static ffp_prog *last;
    if (last && !memcmp(&last->key, k, sizeof *k)) return last;
    for (int i = 0; i < g_nprogs; i++) if (!memcmp(&g_progs[i].key, k, sizeof *k)) return last = &g_progs[i];
    if (g_nprogs == MAX_PROGS) hle_fatal("d3d8_gl: too many fixed-function programs");
    static char vs[32768], fs[16384];
    ffp_vs(vs, sizeof vs, k);
    ffp_fs(fs, sizeof fs, k);
    ffp_prog *p = &g_progs[g_nprogs++];
    p->key = *k;
    double t0 = gl_now();
    p->prog = link_program(vs, fs, g_attr_names, A_COUNT);
    g_stat.compiles++; g_stat.compile_s += gl_now() - t0;
    gs_reset();
    glUseProgram(p->prog);
    for (uint32_t s = 0; s < (k->ntex > 1 ? k->ntex : k->nstages); s++) {
        char nm[16]; snprintf(nm, sizeof nm, "s%u", s);
        glUniform1i(glGetUniformLocation(p->prog, nm), (GLint)s);
    }
    p->u_wv = glGetUniformLocation(p->prog, "u_wv");
    p->u_proj = glGetUniformLocation(p->prog, "u_proj");
    p->u_mat = glGetUniformLocation(p->prog, "u_mat");
    p->u_power = glGetUniformLocation(p->prog, "u_power");
    p->u_gamb = glGetUniformLocation(p->prog, "u_gamb");
    p->u_light = glGetUniformLocation(p->prog, "u_light");
    p->u_rhw = glGetUniformLocation(p->prog, "u_rhw");
    p->u_halfpx = glGetUniformLocation(p->prog, "u_halfpx");
    p->u_tfactor = glGetUniformLocation(p->prog, "u_tfactor");
    p->u_aref = glGetUniformLocation(p->prog, "u_aref");
    p->u_fog = glGetUniformLocation(p->prog, "u_fog");
    p->u_fogcolor = glGetUniformLocation(p->prog, "u_fogcolor");
    p->u_pal = glGetUniformLocation(p->prog, "u_pal");
    p->u_tfs = glGetUniformLocation(p->prog, "u_tfs");
    if (g_ubo && k->pal) {
        GLuint bi = p_glGetUniformBlockIndex(p->prog, "PalBlock");
        if (bi != 0xFFFFFFFFu) p_glUniformBlockBinding(p->prog, bi, 0);
    }
    if (d3d8_trace()) fprintf(stderr, "[gl] fixed-function program %d: rhw %u, %u matrices, lighting %u (%u lights), %u stages\n",
                              g_nprogs, k->rhw, k->nmat, k->lighting, k->nlights, k->nstages);
    return last = p;
}

/* ------------------------------------------------------------------ textures: conversion to RGBA8 */
static uint32_t rgb565(uint16_t c, uint8_t *o) {
    o[0] = (uint8_t)(((c >> 11) & 31) * 255 / 31); o[1] = (uint8_t)(((c >> 5) & 63) * 255 / 63); o[2] = (uint8_t)((c & 31) * 255 / 31);
    return 0;
}

static void dxt_color_block(const uint8_t *b, uint8_t px[16][4], int dxt1) {
    uint16_t c0 = (uint16_t)(b[0] | b[1] << 8), c1 = (uint16_t)(b[2] | b[3] << 8);
    uint8_t pal[4][4];
    rgb565(c0, pal[0]); rgb565(c1, pal[1]);
    pal[0][3] = pal[1][3] = 255;
    if (c0 > c1 || !dxt1) {
        for (int i = 0; i < 3; i++) {
            pal[2][i] = (uint8_t)((2 * pal[0][i] + pal[1][i]) / 3);
            pal[3][i] = (uint8_t)((pal[0][i] + 2 * pal[1][i]) / 3);
        }
        pal[2][3] = pal[3][3] = 255;
    } else {
        for (int i = 0; i < 3; i++) { pal[2][i] = (uint8_t)((pal[0][i] + pal[1][i]) / 2); pal[3][i] = 0; }
        pal[2][3] = 255; pal[3][3] = 0;
    }
    uint32_t bits = (uint32_t)b[4] | (uint32_t)b[5] << 8 | (uint32_t)b[6] << 16 | (uint32_t)b[7] << 24;
    for (int i = 0; i < 16; i++) memcpy(px[i], pal[(bits >> (2 * i)) & 3], 4);
}

static void decode_dxt(const uint8_t *src, uint32_t w, uint32_t h, uint32_t fmt, uint8_t *dst) {
    int dxt1 = fmt == FMT_DXT1, bs = dxt1 ? 8 : 16;
    uint32_t bw = (w + 3) / 4, bh = (h + 3) / 4;
    for (uint32_t by = 0; by < bh; by++) for (uint32_t bx = 0; bx < bw; bx++) {
        const uint8_t *b = src + (by * bw + bx) * (uint32_t)bs;
        uint8_t px[16][4];
        dxt_color_block(dxt1 ? b : b + 8, px, dxt1);
        if (fmt == FMT_DXT2 || fmt == FMT_DXT3) {
            for (int i = 0; i < 16; i++) { uint8_t v = (uint8_t)((b[i / 2] >> ((i & 1) * 4)) & 0xF); px[i][3] = (uint8_t)(v * 17); }
        } else if (fmt == FMT_DXT4 || fmt == FMT_DXT5) {
            uint8_t a[8]; a[0] = b[0]; a[1] = b[1];
            if (a[0] > a[1]) for (int i = 1; i < 7; i++) a[i + 1] = (uint8_t)(((7 - i) * a[0] + i * a[1]) / 7);
            else { for (int i = 1; i < 5; i++) a[i + 1] = (uint8_t)(((5 - i) * a[0] + i * a[1]) / 5); a[6] = 0; a[7] = 255; }
            uint64_t bits = 0; for (int i = 0; i < 6; i++) bits |= (uint64_t)b[2 + i] << (8 * i);
            for (int i = 0; i < 16; i++) px[i][3] = a[(bits >> (3 * i)) & 7];
        }
        for (int y = 0; y < 4; y++) for (int x = 0; x < 4; x++) {
            uint32_t X = bx * 4 + (uint32_t)x, Y = by * 4 + (uint32_t)y;
            if (X < w && Y < h) memcpy(dst + (Y * w + X) * 4, px[y * 4 + x], 4);
        }
    }
}

static int is_dxt(uint32_t f) { return (f & 0xFFFFFF) == 0x545844; }

/* One level as RGBA8 (dst w*h*4). Returns 0 if the format is not handled. */
static int to_rgba(const uint8_t *src, uint32_t pitch, uint32_t w, uint32_t h, uint32_t fmt, uint8_t *dst) {
    if (is_dxt(fmt)) { decode_dxt(src, w, h, fmt, dst); return 1; }
    for (uint32_t y = 0; y < h; y++) {
        const uint8_t *s = src + y * pitch;
        uint8_t *d = dst + y * w * 4;
        for (uint32_t x = 0; x < w; x++, d += 4) {
            switch (fmt) {
            case FMT_A8R8G8B8: d[0] = s[4 * x + 2]; d[1] = s[4 * x + 1]; d[2] = s[4 * x]; d[3] = s[4 * x + 3]; break;
            case FMT_X8R8G8B8: d[0] = s[4 * x + 2]; d[1] = s[4 * x + 1]; d[2] = s[4 * x]; d[3] = 255; break;
            case FMT_R5G6B5: { uint16_t c = (uint16_t)(s[2 * x] | s[2 * x + 1] << 8); rgb565(c, d); d[3] = 255; break; }
            case FMT_X1R5G5B5: case FMT_A1R5G5B5: {
                uint16_t c = (uint16_t)(s[2 * x] | s[2 * x + 1] << 8);
                d[0] = (uint8_t)(((c >> 10) & 31) * 255 / 31); d[1] = (uint8_t)(((c >> 5) & 31) * 255 / 31);
                d[2] = (uint8_t)((c & 31) * 255 / 31); d[3] = fmt == FMT_X1R5G5B5 || (c & 0x8000) ? 255 : 0; break;
            }
            case FMT_A4R4G4B4: {
                uint16_t c = (uint16_t)(s[2 * x] | s[2 * x + 1] << 8);
                d[0] = (uint8_t)(((c >> 8) & 15) * 17); d[1] = (uint8_t)(((c >> 4) & 15) * 17);
                d[2] = (uint8_t)((c & 15) * 17); d[3] = (uint8_t)((c >> 12) * 17); break;
            }
            case FMT_A8: d[0] = d[1] = d[2] = 255; d[3] = s[x]; break;
            case FMT_L8: d[0] = d[1] = d[2] = s[x]; d[3] = 255; break;
            case FMT_A8L8: d[0] = d[1] = d[2] = s[2 * x]; d[3] = s[2 * x + 1]; break;
            default: return 0;
            }
        }
    }
    return 1;
}

static uint32_t dimv(uint32_t v, uint32_t l) { v >>= l; return v ? v : 1; }

/* Diagnostics: a mip level left all zero by the game (black DXT1 blocks, transparent DXT3/5 ones) while level 0
 * has data: what the GPU shows at a distance or at grazing angles. */
static int all_zero(const uint8_t *p, size_t n) { for (size_t i = 0; i < n; i++) if (p[i]) return 0; return 1; }
static void check_zero_levels(d3dres *r) {
    static int told;
    if (told >= 30 || r->levels < 2 || !r->lsize[0] || all_zero(hle_ptr(r->mem[0][0]), r->lsize[0])) return;
    for (uint32_t l = 1; l < r->levels; l++)
        if (r->lsize[l] && all_zero(hle_ptr(r->mem[0][l]), r->lsize[l])) {
            told++;
            fprintf(stderr, "[gl] texture %ux%u format 0x%X, %u levels: level %u (%ux%u) and maybe others all zero\n",
                    r->width, r->height, r->format, r->levels, l, dimv(r->width, l), dimv(r->height, l));
            return;
        }
}

/* 16-bit textures: the formats with at most 5-6 bits per colour (DXT1, which is 565 colours, and the 16-bit
 * formats) go to the GPU as 565, 5551 or 4444 instead of RGBA8: half the memory and the texture bandwidth, which
 * the Mali-G31's fragment work is short of. DXT1 is 5551 if its first image has a transparent texel, else 565.
 * PUNISHER_TEX16=0 keeps RGBA8. */
enum { T16_NONE, T16_565, T16_5551, T16_4444 };
static int tex16_mode(uint32_t fmt, const uint8_t *rgba, size_t texels) {
    static int on = -1;
    if (on < 0) { const char *v = getenv("PUNISHER_TEX16"); on = !v || strcmp(v, "0"); }
    if (!on) return T16_NONE;
    switch (fmt) {
    case FMT_R5G6B5: return T16_565;
    case FMT_X1R5G5B5: case FMT_A1R5G5B5: return T16_5551;
    case FMT_A4R4G4B4: return T16_4444;
    case FMT_DXT1:
        for (size_t i = 0; i < texels; i++) if (rgba[4 * i + 3] != 255) return T16_5551;
        return T16_565;
    default: return T16_NONE;
    }
}
/* RGBA8 -> 16 bits, in place (each 16-bit texel is written over bytes already read). */
static void tex16_pack(uint8_t *buf, size_t texels, int mode) {
    uint16_t *o = (uint16_t *)buf;
    for (size_t i = 0; i < texels; i++) {
        uint32_t r = buf[4 * i], g = buf[4 * i + 1], b = buf[4 * i + 2], a = buf[4 * i + 3];
        o[i] = mode == T16_565 ? (uint16_t)((r * 31 + 127) / 255 << 11 | (g * 63 + 127) / 255 << 5 | (b * 31 + 127) / 255)
             : mode == T16_5551 ? (uint16_t)((r * 31 + 127) / 255 << 11 | (g * 31 + 127) / 255 << 6 | (b * 31 + 127) / 255 << 1 | (a >= 128))
             : (uint16_t)((r * 15 + 127) / 255 << 12 | (g * 15 + 127) / 255 << 8 | (b * 15 + 127) / 255 << 4 | (a * 15 + 127) / 255);
    }
}

static void upload_texture(d3dres *r, glres *g) {
    static uint8_t *buf; static size_t cap;
    check_zero_levels(r);
    double t0 = gl_now();
    g_stat.uploads++;
    int faces = r->type == RT_CUBETEXTURE ? 6 : 1;
    GLenum target = faces == 6 ? GL_TEXTURE_CUBE_MAP : GL_TEXTURE_2D;
    gs_reset();
    glBindTexture(target, g->tex);
    int t16 = -1;                                        /* decided on the first image, the same for all levels */
    for (int f = 0; f < faces; f++) for (uint32_t l = 0; l < r->levels; l++) {
        uint32_t w = dimv(r->width, l), h = dimv(r->height, l);
        size_t need = (size_t)w * h * 4;
        if (need > cap) { free(buf); cap = need; buf = malloc(cap); }
        if (!to_rgba(hle_ptr(r->mem[f][l]), r->pitch[l], w, h, r->format, buf)) {
            static uint32_t warned[16]; static int nw;
            int seen = 0; for (int i = 0; i < nw; i++) seen |= warned[i] == r->format;
            if (!seen && nw < 16) { warned[nw++] = r->format; fprintf(stderr, "[gl] texture format not handled: 0x%X\n", r->format); }
            memset(buf, 255, need);
        }
        GLenum t = faces == 6 ? (GLenum)(GL_TEXTURE_CUBE_MAP_POSITIVE_X + f) : GL_TEXTURE_2D;
        if (t16 < 0) t16 = tex16_mode(r->format, buf, (size_t)w * h);
        if (t16 == T16_NONE) glTexImage2D(t, (GLint)l, GL_RGBA, (GLsizei)w, (GLsizei)h, 0, GL_RGBA, GL_UNSIGNED_BYTE, buf);
        else {
            tex16_pack(buf, (size_t)w * h, t16);
            GLenum fmt = t16 == T16_565 ? GL_RGB : GL_RGBA;
            GLenum type = t16 == T16_565 ? GL_UNSIGNED_SHORT_5_6_5 : t16 == T16_5551 ? GL_UNSIGNED_SHORT_5_5_5_1 : GL_UNSIGNED_SHORT_4_4_4_4;
            glTexImage2D(t, (GLint)l, (GLint)fmt, (GLsizei)w, (GLsizei)h, 0, fmt, type, buf);
            need /= 2;
        }
        g_stat.upload_bytes += need;
    }
    g_stat.upload_s += gl_now() - t0;
}

/* Render target surface or render target texture: an empty GL texture + FBO. */
static void make_rt_texture(glres *g, uint32_t w, uint32_t h) {
    gs_reset();
    glGenTextures(1, &g->tex);
    glBindTexture(GL_TEXTURE_2D, g->tex);
    int sc = full_size(w, h);
    g->gw = sc ? sdim(w) : w; g->gh = sc ? sdim(h) : h;
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, (GLsizei)g->gw, (GLsizei)g->gh, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    g->w = w; g->h = h;
}

/* GL texture to sample for a texture resource (NULL if it is not a texture). */
static glres *texture_for_sampling(d3dres *r) {
    if (r->type != RT_TEXTURE && r->type != RT_CUBETEXTURE) return NULL;
    glres *g = G(r);
    if (!g->tex) {
        if (r->usage & 1) { make_rt_texture(g, r->width, r->height); g->loaded = r->version + 1; return g; }
        glGenTextures(1, &g->tex);
        g->is_cube = r->type == RT_CUBETEXTURE;
        g->w = g->gw = r->width; g->h = g->gh = r->height;
        uint32_t m = r->width > r->height ? r->width : r->height, full = 1;
        while (m > 1) { m >>= 1; full++; }
        g->mip_ok = r->levels >= full;
    }
    if (!(r->usage & 1) && g->loaded != r->version + 1) { upload_texture(r, g); g->loaded = r->version + 1; }
    return g;
}

/* ------------------------------------------------------------------ render targets and depth */
static GLuint depth_rb(uint32_t w, uint32_t h) {
    GLuint rb; glGenRenderbuffers(1, &rb);
    glBindRenderbuffer(GL_RENDERBUFFER, rb);
    if (full_size(w, h)) { w = sdim(w); h = sdim(h); }
    glRenderbufferStorage(GL_RENDERBUFFER, g_has_packed_ds ? GL_DEPTH24_STENCIL8_OES : GL_DEPTH_COMPONENT16, (GLsizei)w, (GLsizei)h);
    return rb;
}

/* FBO of the colour surface (back buffer, standalone render target or level 0 of an RT texture). */
static glres *surface_target(d3dres *s) {
    glres *g = G(s);
    if (g->fbo) return g;
    GLuint tex;
    if (s->parent) {
        d3dres *t = d3d8_res(s->parent);
        glres *tg = texture_for_sampling(t);
        tex = tg->tex; g->w = tg->w; g->h = tg->h; g->gw = tg->gw; g->gh = tg->gh;
    } else {
        make_rt_texture(g, s->width, s->height);
        tex = g->tex;
    }
    glGenFramebuffers(1, &g->fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, g->fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
    return g;
}

static GLuint g_bound_fbo = (GLuint)-1, g_bound_depth = (GLuint)-1;
static uint32_t g_rt_w, g_rt_h;
static float g_rt_sx = 1.0f, g_rt_sy = 1.0f;      /* GL pixels per D3D pixel of the bound target (PUNISHER_SCALE) */
static GLint sx_(int32_t v) { return (GLint)lroundf((float)v * g_rt_sx); }
static GLint sy_(int32_t v) { return (GLint)lroundf((float)v * g_rt_sy); }

/* ------------------------------------------------------------------ GL state cache
 * What the draws last sent to the driver: a batch's setup sets some 40 pieces of GL state, nearly all the same as
 * the previous batch's, and each GL call costs on a handheld's driver. Only the changes are sent. gs_reset()
 * forgets it all, after anything that sets GL state on its own (Clear, the window blit, readbacks, texture uploads). */
enum { GS_DEPTH, GS_BLEND, GS_CULL, GS_STENCIL, GS_POFFSET, GS_NCAPS };
static const GLenum g_gs_caps[GS_NCAPS] = { GL_DEPTH_TEST, GL_BLEND, GL_CULL_FACE, GL_STENCIL_TEST, GL_POLYGON_OFFSET_FILL };
typedef struct { int on; GLint size; GLenum type; GLboolean norm; GLsizei stride; const void *ptr; GLuint buf; float c[4]; } gs_attr;
static struct {
    int cap[GS_NCAPS];                                   /* -1 unknown */
    int dmask; GLenum dfunc, bsrc, bdst, beq, cull, front; int cmask;
    GLenum sfunc; int64_t sref, sfmask, smask; GLenum sop[3]; float poff;   /* 64-bit: any 32-bit value is real */
    GLint vp[4]; float dr[2];
    GLuint prog; int active; GLuint tex[MAX_STAGES]; GLenum textarget[MAX_STAGES];
    GLuint abuf, ebuf;                                   /* bound array and element buffers (0: client memory) */
    gs_attr attr[A_COUNT];
} g_gs;
static void gs_reset(void) {
    memset(&g_gs, 0xFF, sizeof g_gs);                    /* impossible values (NaN for the floats): all unknown */
    for (int i = 0; i < A_COUNT; i++) g_gs.attr[i].on = -1;
}
static void gs_cap(int i, int on) {
    if (g_gs.cap[i] == on) return;
    g_gs.cap[i] = on;
    if (on) glEnable(g_gs_caps[i]); else glDisable(g_gs_caps[i]);
}
#define GS_SET(field, val, call) do { if (g_gs.field != (val)) { g_gs.field = (val); call; } } while (0)
static void gs_program(GLuint p) { GS_SET(prog, p, glUseProgram(p)); }
static void gs_active(int unit) { GS_SET(active, unit, glActiveTexture(GL_TEXTURE0 + (GLenum)unit)); }
static void gs_texture(int unit, GLenum target, GLuint tex) {
    gs_active(unit);
    if (g_gs.tex[unit] == tex && g_gs.textarget[unit] == target) return;
    g_gs.tex[unit] = tex; g_gs.textarget[unit] = target;
    glBindTexture(target, tex);
}
static void gs_abuf(GLuint b) { GS_SET(abuf, b, glBindBuffer(GL_ARRAY_BUFFER, b)); }
static void gs_ebuf(GLuint b) { GS_SET(ebuf, b, glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, b)); }
/* an attribute read from ptr in the bound array buffer (gs_abuf), or in client memory */
static void gs_attr_array(GLuint i, GLint size, GLenum type, GLboolean norm, GLsizei stride, const void *ptr) {
    gs_attr *a = &g_gs.attr[i];
    if (a->on != 1) { glEnableVertexAttribArray(i); a->on = 1; }
    if (a->size == size && a->type == type && a->norm == norm && a->stride == stride && a->ptr == ptr && a->buf == g_gs.abuf) return;
    a->size = size, a->type = type, a->norm = norm, a->stride = stride, a->ptr = ptr, a->buf = g_gs.abuf;
    glVertexAttribPointer(i, size, type, norm, stride, ptr);
}
static void gs_attr_const(GLuint i, float x, float y, float z, float w) {
    gs_attr *a = &g_gs.attr[i];
    if (a->on != 0) { glDisableVertexAttribArray(i); a->on = 0; a->c[0] = NAN; }
    if (a->c[0] == x && a->c[1] == y && a->c[2] == z && a->c[3] == w) return;
    a->c[0] = x, a->c[1] = y, a->c[2] = z, a->c[3] = w;
    glVertexAttrib4f(i, x, y, z, w);
}

static void bind_targets(void) {
    d3dres *rt = d3d8_res(DEV->render_target);
    if (!rt) return;
    glres *g = surface_target(rt);
    GLuint want_depth = 0;
    d3dres *ds = DEV->depth_stencil ? d3d8_res(DEV->depth_stencil) : NULL;
    if (ds) {
        glres *dg = G(ds);
        if (ds->width == g->w && ds->height == g->h) {
            if (!dg->depth_rb) dg->depth_rb = depth_rb(ds->width, ds->height);
            want_depth = dg->depth_rb;
        } else {                                    /* GLES2 wants equal sizes: a private depth for the target */
            if (!g->depth_rb) g->depth_rb = depth_rb(g->w, g->h);
            want_depth = g->depth_rb;
        }
    }
    if (g_bound_fbo != g->fbo) { glBindFramebuffer(GL_FRAMEBUFFER, g->fbo); g_bound_fbo = g->fbo; g_bound_depth = (GLuint)-1; }
    if (g_bound_depth != want_depth) {
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, want_depth);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_STENCIL_ATTACHMENT, GL_RENDERBUFFER, g_has_packed_ds ? want_depth : 0);
        g_bound_depth = want_depth;
    }
    g_rt_w = g->w; g_rt_h = g->h;
    g_rt_sx = (float)g->gw / (float)g->w; g_rt_sy = (float)g->gh / (float)g->h;
    static int gldebug = -1;
    if (gldebug < 0) gldebug = getenv("PUNISHER_GLDEBUG") != NULL;
    if (gldebug) {
        GLenum st = glCheckFramebufferStatus(GL_FRAMEBUFFER), e = glGetError();
        static int said;
        if ((st != GL_FRAMEBUFFER_COMPLETE || e) && said++ < 20)
            fprintf(stderr, "[gl] fbo %u (%ux%u, depth %u): status 0x%X, error 0x%X\n", g->fbo, g->w, g->h, want_depth, st, e);
    }
    const uint32_t *vp = DEV->viewport;
    float zn, zf; memcpy(&zn, &vp[4], 4); memcpy(&zf, &vp[5], 4);
    GLint v4[4] = { sx_((int32_t)vp[0]), sy_((int32_t)vp[1]), sx_((int32_t)(vp[0] + vp[2])) - sx_((int32_t)vp[0]),
                    sy_((int32_t)(vp[1] + vp[3])) - sy_((int32_t)vp[1]) };
    if (memcmp(g_gs.vp, v4, sizeof v4)) { memcpy(g_gs.vp, v4, sizeof v4); glViewport(v4[0], v4[1], v4[2], v4[3]); }
    if (g_gs.dr[0] != zn || g_gs.dr[1] != zf) { g_gs.dr[0] = zn; g_gs.dr[1] = zf; glDepthRangef(zn, zf); }
}

/* ------------------------------------------------------------------ state */
static GLenum blend_factor(uint32_t b) {
    static const GLenum m[] = { GL_ONE, GL_ZERO, GL_ONE, GL_SRC_COLOR, GL_ONE_MINUS_SRC_COLOR, GL_SRC_ALPHA,
        GL_ONE_MINUS_SRC_ALPHA, GL_DST_ALPHA, GL_ONE_MINUS_DST_ALPHA, GL_DST_COLOR, GL_ONE_MINUS_DST_COLOR,
        GL_SRC_ALPHA_SATURATE, GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA };
    return b < sizeof m / sizeof m[0] ? m[b] : GL_ONE;
}
static GLenum cmp_func(uint32_t c) { return c >= 1 && c <= 8 ? GL_NEVER + (c - 1) : GL_ALWAYS; }
static GLenum stencil_op(uint32_t o) {
    static const GLenum m[] = { GL_KEEP, GL_KEEP, GL_ZERO, GL_REPLACE, GL_INCR, GL_DECR, GL_INVERT, GL_INCR_WRAP, GL_DECR_WRAP };
    return o < 9 ? m[o] : GL_KEEP;
}

static int gputest_mode(void);
static void apply_state(void) {
    const uint32_t *rs = DEV->rs;
    gs_cap(GS_DEPTH, rs[7] != 0);
    GS_SET(dmask, rs[14] ? 1 : 0, glDepthMask(rs[14] ? GL_TRUE : GL_FALSE));
    GS_SET(dfunc, cmp_func(rs[23]), glDepthFunc(g_gs.dfunc));
    int blend = rs[27] != 0 && gputest_mode() != 9;
    gs_cap(GS_BLEND, blend);
    if (blend) {
        uint32_t src = rs[19], dst = rs[20];
        if (src == 12) { src = 5; dst = 6; } else if (src == 13) { src = 6; dst = 5; }   /* BOTH(INV)SRCALPHA */
        GLenum bs = blend_factor(src), bd = blend_factor(dst);
        if (g_gs.bsrc != bs || g_gs.bdst != bd) { g_gs.bsrc = bs; g_gs.bdst = bd; glBlendFunc(bs, bd); }
        uint32_t op = rs[171];
        GS_SET(beq, op == 2 ? GL_FUNC_SUBTRACT : op == 3 ? GL_FUNC_REVERSE_SUBTRACT : GL_FUNC_ADD, glBlendEquation(g_gs.beq));
    }
    /* CULLMODE: 1 none, 2 CW, 3 CCW. Drawing upside down, D3D's CW is GL's CCW. */
    gs_cap(GS_CULL, rs[22] == 2 || rs[22] == 3);
    GS_SET(front, GL_CCW, glFrontFace(GL_CCW));
    GS_SET(cull, rs[22] == 3 ? GL_BACK : GL_FRONT, glCullFace(g_gs.cull));
    int cw = (int)(rs[168] & 15);
    GS_SET(cmask, cw, glColorMask(cw & 1 ? GL_TRUE : GL_FALSE, cw & 2 ? GL_TRUE : GL_FALSE, cw & 4 ? GL_TRUE : GL_FALSE, cw & 8 ? GL_TRUE : GL_FALSE));
    gs_cap(GS_STENCIL, rs[52] != 0);
    if (rs[52]) {
        GLenum f = cmp_func(rs[56]);
        if (g_gs.sfunc != f || g_gs.sref != rs[57] || g_gs.sfmask != rs[58]) {
            g_gs.sfunc = f; g_gs.sref = rs[57]; g_gs.sfmask = rs[58];
            glStencilFunc(f, (GLint)rs[57], rs[58]);
        }
        GLenum o0 = stencil_op(rs[53]), o1 = stencil_op(rs[54]), o2 = stencil_op(rs[55]);
        if (g_gs.sop[0] != o0 || g_gs.sop[1] != o1 || g_gs.sop[2] != o2) {
            g_gs.sop[0] = o0; g_gs.sop[1] = o1; g_gs.sop[2] = o2;
            glStencilOp(o0, o1, o2);
        }
        GS_SET(smask, rs[59], glStencilMask(rs[59]));
    }
    float bias = 0; if (rs[47]) bias = -(float)rs[47];          /* ZBIAS 0..16 */
    gs_cap(GS_POFFSET, rs[47] != 0);
    if (rs[47] && g_gs.poff != bias) { g_gs.poff = bias; glPolygonOffset(bias, bias); }
}

static int gputest_mode(void) {
    static int m = -1;
    if (m < 0) { const char *gt = getenv("PUNISHER_GPUTEST"); m = gt ? atoi(gt) : 0; }
    return m;
}
static void apply_sampler(glres *g, int stage) {
    const uint32_t *t = DEV->tss[stage];
    uint32_t key = t[13] | t[14] << 4 | t[16] << 8 | t[17] << 12 | t[18] << 16 | 0x80000000u;
    if (g->sampler_key == key) return;
    g->sampler_key = key;
    GLenum target = g->is_cube ? GL_TEXTURE_CUBE_MAP : GL_TEXTURE_2D;
    static const GLenum wrap[] = { GL_REPEAT, GL_REPEAT, GL_MIRRORED_REPEAT, GL_CLAMP_TO_EDGE, GL_CLAMP_TO_EDGE, GL_CLAMP_TO_EDGE };
    glTexParameteri(target, GL_TEXTURE_WRAP_S, (GLint)wrap[t[13] < 6 ? t[13] : 0]);
    glTexParameteri(target, GL_TEXTURE_WRAP_T, (GLint)wrap[t[14] < 6 ? t[14] : 0]);
    int lin_mag = t[16] >= 2, lin_min = t[17] >= 2;
    glTexParameteri(target, GL_TEXTURE_MAG_FILTER, lin_mag ? GL_LINEAR : GL_NEAREST);
    GLint minf = lin_min ? GL_LINEAR : GL_NEAREST;
    if (!g->mip_ok) {}
    else if (t[18] == 1) minf = lin_min ? GL_LINEAR_MIPMAP_NEAREST : GL_NEAREST_MIPMAP_NEAREST;
    else if (t[18] >= 2 && gputest_mode() == 5) minf = lin_min ? GL_LINEAR_MIPMAP_NEAREST : GL_NEAREST_MIPMAP_NEAREST;
    else if (t[18] >= 2) minf = lin_min ? GL_LINEAR_MIPMAP_LINEAR : GL_NEAREST_MIPMAP_LINEAR;
    glTexParameteri(target, GL_TEXTURE_MIN_FILTER, minf);
}

/* ------------------------------------------------------------------ vertices */
typedef struct { int offset, size; GLenum type; GLboolean norm; } vattr;

/* Layout of an FVF: offsets of position, colours and texture coordinates. Returns the stride. */
static int fvf_layout(uint32_t fvf, vattr *pos, vattr *weight, vattr *normal, vattr *diff, vattr *spec, vattr tc[8], int *ntc, int *rhw) {
    int off = 0;
    uint32_t p = fvf & 0x00E;
    *rhw = p == 0x004;
    memset(diff, 0, sizeof *diff); memset(spec, 0, sizeof *spec);
    memset(weight, 0, sizeof *weight); memset(normal, 0, sizeof *normal);
    pos->offset = 0; pos->type = GL_FLOAT; pos->norm = GL_FALSE;
    if (p == 0x004) { pos->size = 4; off = 16; }
    else {
        pos->size = 3; off = 12;
        if (p >= 0x006) {                                                   /* XYZB1..B5: weights after the position */
            int nb = (int)((p - 0x004) / 2);
            weight->offset = 12; weight->size = nb > 4 ? 4 : nb; weight->type = GL_FLOAT;
            off += 4 * nb;
        }
    }
    if (fvf & 0x010) { normal->offset = off; normal->size = 3; normal->type = GL_FLOAT; off += 12; }
    if (fvf & 0x020) off += 4;                     /* point size */
    if (fvf & 0x040) { diff->offset = off; diff->size = 4; diff->type = GL_UNSIGNED_BYTE; diff->norm = GL_TRUE; off += 4; }
    if (fvf & 0x080) { spec->offset = off; spec->size = 4; spec->type = GL_UNSIGNED_BYTE; spec->norm = GL_TRUE; off += 4; }
    *ntc = (int)((fvf >> 8) & 0xF);
    for (int i = 0; i < *ntc && i < 8; i++) {
        static const int sz[4] = { 2, 3, 4, 1 };
        int n = sz[(fvf >> (16 + 2 * i)) & 3];
        tc[i].offset = off; tc[i].size = n; tc[i].type = GL_FLOAT; tc[i].norm = GL_FALSE;
        off += 4 * n;
    }
    return off;
}

static uint32_t prim_vertices(uint32_t prim, uint32_t n) {
    switch (prim) { case 1: return n; case 2: return 2 * n; case 3: return n + 1; case 4: return 3 * n; default: return n + 2; }
}
static GLenum prim_gl(uint32_t prim) {
    static const GLenum m[] = { GL_TRIANGLES, GL_POINTS, GL_LINES, GL_LINE_STRIP, GL_TRIANGLES, GL_TRIANGLE_STRIP, GL_TRIANGLE_FAN };
    return prim < 7 ? m[prim] : GL_TRIANGLES;
}

static void mat_mul(const float *a, const float *b, float *r) {   /* r = a * b (D3D rows) */
    for (int i = 0; i < 4; i++) for (int j = 0; j < 4; j++) {
        float v = 0; for (int k = 0; k < 4; k++) v += a[i * 4 + k] * b[k * 4 + j]; r[i * 4 + j] = v;
    }
}

/* Material, global ambient and enabled lights in camera space (positions and directions transformed by VIEW). */
static void upload_lighting(ffp_prog *p, const ffp_key *k, const int *light_idx) {
    const float *m = (const float *)DEV->material;            /* diffuse, ambient, specular, emissive, power */
    float *c = p->c_light;                                    /* what the program has: material, power, ambient, lights */
    uint32_t ga = DEV->rs[139];
    float gamb[4] = { ((ga >> 16) & 255) / 255.0f, ((ga >> 8) & 255) / 255.0f, (ga & 255) / 255.0f, (ga >> 24) / 255.0f };
    if (memcmp(c, m, 16 * 4) || c[16] != m[16] || memcmp(c + 17, gamb, 16)) {
        memcpy(c, m, 17 * 4); memcpy(c + 17, gamb, 16);
        glUniform4fv(p->u_mat, 4, m);
        glUniform1f(p->u_power, m[16]);
        glUniform4fv(p->u_gamb, 1, gamb);
    }
    if (!k->nlights) return;
    const float *v = DEV->transform[2];
    float u[MAX_LIGHTS * 7][4];
    for (uint32_t i = 0; i < k->nlights; i++) {
        const uint32_t *raw = DEV->light[light_idx[i]].data;
        const float *l = (const float *)raw;
        float (*o)[4] = &u[i * 7];
        const float *P = l + 13, *D = l + 16;
        for (int c = 0; c < 3; c++) {
            o[0][c] = P[0] * v[0 * 4 + c] + P[1] * v[1 * 4 + c] + P[2] * v[2 * 4 + c] + v[3 * 4 + c];
            o[1][c] = D[0] * v[0 * 4 + c] + D[1] * v[1 * 4 + c] + D[2] * v[2 * 4 + c];
        }
        float len = sqrtf(o[1][0] * o[1][0] + o[1][1] * o[1][1] + o[1][2] * o[1][2]);
        if (len > 0) for (int c = 0; c < 3; c++) o[1][c] /= len;
        o[0][3] = l[19];                                       /* range */
        o[1][3] = (float)raw[0];                               /* type */
        memcpy(o[2], l + 1, 16); memcpy(o[3], l + 5, 16); memcpy(o[4], l + 9, 16);
        o[5][0] = l[21]; o[5][1] = l[22]; o[5][2] = l[23]; o[5][3] = l[20];   /* att0, att1, att2, falloff */
        o[6][0] = cosf(l[24] * 0.5f); o[6][1] = cosf(l[25] * 0.5f); o[6][2] = o[6][3] = 0;
    }
    size_t lb = sizeof u[0] * 7 * k->nlights;
    if (memcmp(c + 21, u, lb)) { memcpy(c + 21, u, lb); glUniform4fv(p->u_light, (GLsizei)(k->nlights * 7), u[0]); }
}

/* ------------------------------------------------------------------ draws
 * A draw's vertex source: where each attribute is, and which texture coordinates each stage reads. */
typedef struct {
    vattr pos, weight, normal, diff, spec;
    vattr stc[MAX_STAGES];       /* coordinates read by stage s (size 0: none) */
    int rhw;
    const float *pal; uint32_t npal;   /* batch: the matrix palette (npal matrices) */
    const uint8_t *pidx;               /* batch: each vertex's palette index */
    const uint8_t *vbase; uint32_t stride;
    GLuint vbo;                        /* vbase is an offset in this buffer object (0: vbase is in client memory) */
    const uint32_t *texs; uint32_t ntex; /* batch: its stage-0 textures (ntex > 1), each vertex's slot in tsl */
    const uint32_t *tfs;               /* batch: the texture factor of each slot */
    const uint8_t *tsl;
    uint32_t vbobj, vbver, first;      /* the vertex buffer (object, version) and the first vertex (0: user memory) */
} vsrc;

/* Targets, state, program, textures, uniforms and vertex attributes for a draw from v, with the state in DEV. */
static void setup_draw(const vsrc *v) {
    uint32_t vs = DEV->vs;
    bind_targets();
    apply_state();

    /* fixed-function program key */
    ffp_key k; memset(&k, 0, sizeof k);
    k.rhw = (uint32_t)v->rhw;
    int light_idx[MAX_LIGHTS];
    if (!v->rhw) {
        /* VERTEXBLEND: 1..3 weights -> 2..4 matrices (the last weight is 1 - sum); 0WEIGHTS/TWEENING: just one */
        uint32_t vb = DEV->rs[151];
        uint32_t nw = vb >= 1 && vb <= 3 ? vb : 0;
        if (nw > (uint32_t)v->weight.size) nw = (uint32_t)v->weight.size;
        k.nmat = nw + 1;
        k.pal = v->pal != NULL;
        static int warned;
        if (DEV->rs[167] && !warned++) fprintf(stderr, "[gl] INDEXEDVERTEXBLENDENABLE not handled\n");
        if (DEV->rs[137]) {
            k.lighting = 1;
            for (int i = 0; i < DEV->nlights && k.nlights < MAX_LIGHTS; i++)
                if (DEV->light[i].enabled) light_idx[k.nlights++] = i;
            k.localviewer = DEV->rs[142] != 0;
            k.normalize = DEV->rs[143] != 0;
            k.spec_light = DEV->rs[29] != 0;
            /* material sources: the vertex colour only with COLORVERTEX and if the vertex has it */
            static const uint8_t rsrc[4] = { 145, 146, 147, 148 };
            for (int i = 0; i < 4; i++) {
                uint32_t src = DEV->rs[rsrc[i]];
                if (!DEV->rs[141] || (src == 1 && !v->diff.size) || (src == 2 && !v->spec.size) || src > 2) src = 0;
                k.matsrc[i] = src;
            }
        }
    }
    for (int s = 0; s < MAX_STAGES; s++) {
        const uint32_t *t = DEV->tss[s];
        if (t[1] == 1) break;                         /* COLOROP disable */
        uint32_t *o = k.st[s];
        o[0] = t[1]; o[1] = t[2]; o[2] = t[3]; o[3] = t[26]; o[4] = t[4]; o[5] = t[5]; o[6] = t[6]; o[7] = t[27]; o[8] = t[28];
        k.nstages = (uint32_t)s + 1;
    }
    if (v->ntex > 1) k.ntex = v->ntex;
    if (DEV->rs[15]) k.alpha_func = DEV->rs[25] & 7 ? DEV->rs[25] : 8;
    if (k.alpha_func == 8) k.alpha_func = 0;          /* ALWAYS: no test */
    k.specular = DEV->rs[29] && ((vs & 0x080) || k.lighting);
    /* fog (FOGENABLE): table fog per pixel, else vertex fog for transformed vertices, else the vertex's
     * specular alpha (the application's own fog factor) */
    if (DEV->rs[28]) {
        uint32_t table = DEV->rs[35], vtx = DEV->rs[140];
        if (table >= 1 && table <= 3) k.fog = 3, k.fog_eq = table;
        else if (!v->rhw && vtx >= 1 && vtx <= 3) k.fog = 2, k.fog_eq = vtx, k.fog_range = DEV->rs[48] != 0;
        else k.fog = 1;
    }
    ffp_prog *p = ffp_get(&k);
    gs_program(p->prog);
    if (!p->set) {                                      /* nothing sent yet: make every cached value differ */
        p->set = 1;
        memset(p->c_proj, 0xFF, sizeof p->c_proj); memset(p->c_halfpx, 0xFF, sizeof p->c_halfpx);
        memset(p->c_rhw, 0xFF, sizeof p->c_rhw); memset(p->c_tfactor, 0xFF, sizeof p->c_tfactor);
        memset(p->c_aref, 0xFF, sizeof p->c_aref); memset(p->c_fog, 0xFF, sizeof p->c_fog);
        memset(p->c_fogcolor, 0xFF, sizeof p->c_fogcolor); memset(p->c_light, 0xFF, sizeof p->c_light);
    }

    /* stage textures (texture_for_sampling may upload, which resets the GL state cache: the unit is set after) */
    /* (a batch with several stage-0 textures binds them to units 0..ntex-1, all sampled as stage 0) */
    uint32_t units = k.ntex > 1 ? k.ntex : k.nstages;
    for (uint32_t s = 0; s < units; s++) {
        uint32_t obj = k.ntex > 1 ? v->texs[s] : DEV->texture[s];
        d3dres *tr = obj ? d3d8_res(obj) : NULL;
        if (tr) gs_active((int)s);
        glres *g = tr ? texture_for_sampling(tr) : NULL;
        if (g && g->tex) { gs_texture((int)s, g->is_cube ? GL_TEXTURE_CUBE_MAP : GL_TEXTURE_2D, g->tex); apply_sampler(g, k.ntex > 1 ? 0 : (int)s); }
        else gs_texture((int)s, GL_TEXTURE_2D, g_white_tex);
    }
    gs_active(0);

    /* uniform */
    const uint32_t *vp = DEV->viewport;
    float vw = vp[2] ? (float)vp[2] : 1.0f, vh = vp[3] ? (float)vp[3] : 1.0f;
#define UNI(cache, n, call) do { if (memcmp(p->cache, u_, sizeof(float) * (n))) { memcpy(p->cache, u_, sizeof(float) * (n)); call; } } while (0)
    if (v->rhw) {
        float u_[4] = { 2.0f / vw, 2.0f / vh, (0.5f - (float)vp[0]) * 2.0f / vw - 1.0f, (0.5f - (float)vp[1]) * 2.0f / vh - 1.0f };
        UNI(c_rhw, 4, glUniform4fv(p->u_rhw, 1, u_));
    } else {
        if (v->pal && g_ubo) ubo_palette(v->pal, v->npal);
        else if (v->pal) glUniform4fv(p->u_pal, (GLsizei)(3 * v->npal), v->pal);
        else {
            float wv[4][16];
            for (uint32_t i = 0; i < k.nmat; i++) mat_mul(DEV->transform[256 + i], DEV->transform[2], wv[i]);   /* WORLD(i) * VIEW */
            glUniformMatrix4fv(p->u_wv, (GLsizei)k.nmat, GL_FALSE, wv[0]);   /* D3D rows = GL columns: v * M */
        }
        { const float *u_ = DEV->transform[3]; UNI(c_proj, 16, glUniformMatrix4fv(p->u_proj, 1, GL_FALSE, u_)); }
        { float u_[2] = { 1.0f / vw, 1.0f / vh }; UNI(c_halfpx, 2, glUniform2fv(p->u_halfpx, 1, u_)); }
        if (k.lighting) upload_lighting(p, &k, light_idx);
    }
    uint32_t tf = DEV->rs[60];
    { float u_[4] = { ((tf >> 16) & 255) / 255.0f, ((tf >> 8) & 255) / 255.0f, (tf & 255) / 255.0f, (tf >> 24) / 255.0f };
      UNI(c_tfactor, 4, glUniform4fv(p->u_tfactor, 1, u_)); }
    if (k.ntex > 1) {
        float t[BT_MAX][4];
        for (uint32_t i = 0; i < k.ntex; i++) {
            uint32_t f = v->tfs[i];
            t[i][0] = ((f >> 16) & 255) / 255.0f; t[i][1] = ((f >> 8) & 255) / 255.0f; t[i][2] = (f & 255) / 255.0f; t[i][3] = (f >> 24) / 255.0f;
        }
        glUniform4fv(p->u_tfs, (GLsizei)k.ntex, t[0]);
    }
    { float u_[1] = { (float)(DEV->rs[24] & 255) }; UNI(c_aref, 1, glUniform1f(p->u_aref, u_[0])); }
    if (k.fog) {
        float fs, fe, fd;
        memcpy(&fs, &DEV->rs[36], 4), memcpy(&fe, &DEV->rs[37], 4), memcpy(&fd, &DEV->rs[38], 4);
        uint32_t fc = DEV->rs[34];
        { float u_[4] = { fs, fe, fd, 0.0f }; UNI(c_fog, 4, glUniform4fv(p->u_fog, 1, u_)); }
        { float u_[4] = { ((fc >> 16) & 255) / 255.0f, ((fc >> 8) & 255) / 255.0f, (fc & 255) / 255.0f, 1.0f };
          UNI(c_fogcolor, 4, glUniform4fv(p->u_fogcolor, 1, u_)); }
    }
#undef UNI

    /* attributes */
    const uint8_t *vbase = v->vbase; GLsizei stride = (GLsizei)v->stride;
    gs_abuf(v->vbo);
    gs_attr_array(A_POS, v->pos.size, GL_FLOAT, GL_FALSE, stride, vbase + v->pos.offset);
    if (v->weight.size && k.nmat > 1) gs_attr_array(A_WEIGHT, v->weight.size, GL_FLOAT, GL_FALSE, stride, vbase + v->weight.offset);
    else gs_attr_const(A_WEIGHT, 1, 0, 0, 0);
    if (v->normal.size && k.lighting) gs_attr_array(A_NORMAL, 3, GL_FLOAT, GL_FALSE, stride, vbase + v->normal.offset);
    else gs_attr_const(A_NORMAL, 0, 0, 0, 1);
    if (v->diff.size) gs_attr_array(A_DIFFUSE, 4, GL_UNSIGNED_BYTE, GL_TRUE, stride, vbase + v->diff.offset);
    else gs_attr_const(A_DIFFUSE, 1, 1, 1, 1);
    if (v->spec.size) gs_attr_array(A_SPECULAR, 4, GL_UNSIGNED_BYTE, GL_TRUE, stride, vbase + v->spec.offset);
    else gs_attr_const(A_SPECULAR, 0, 0, 0, 1);                 /* alpha 1: no vertex fog */
    if (v->pal) gs_attr_array(A_PALIDX, 1, GL_UNSIGNED_BYTE, GL_FALSE, 1, v->pidx);
    else gs_attr_const(A_PALIDX, 0, 0, 0, 1);
    if (k.ntex > 1) gs_attr_array(A_TSLOT, 1, GL_UNSIGNED_BYTE, GL_FALSE, 1, v->tsl);
    else gs_attr_const(A_TSLOT, 0, 0, 0, 1);
    for (int s = 0; s < MAX_STAGES; s++) {
        if ((uint32_t)s < k.nstages && v->stc[s].size)
            gs_attr_array(A_TC0 + (GLuint)s, v->stc[s].size, GL_FLOAT, GL_FALSE, stride, vbase + v->stc[s].offset);
        else gs_attr_const(A_TC0 + (GLuint)s, 0, 0, 0, 1);
    }
}

/* ------------------------------------------------------------------ batching
 * The Punisher draws its characters bone group by bone group: thousands of draws of a few triangles a frame,
 * where only the WORLD matrices change. Each GL draw costs tens of microseconds on a handheld's CPU and driver,
 * so consecutive triangle draws with the same state (everything the renderer reads from DEV except the WORLD
 * matrices) and the same vertex stride are joined into one vertex array, drawn with one call when the state
 * changes, at Clear, Present, a readback, a texture lock, or when the array or the matrix palette is full.
 * The vertices are copied as they are, in object space (one memcpy for a draw's range of vertices): each draw puts
 * its WORLD(i) * VIEW matrices in the batch's palette and its vertices get the palette index in a byte array of
 * their own, so the vertex shader moves them to camera space (blending the matrices with the vertex weights) as
 * it does for a single draw. The batch keeps a copy of its state (bsig) and draws with it.
 * Comparing that state (some 3 KB) at every draw was a large part of a draw's cost: the setters bump
 * DEV->state_ver when they change something, and the whole state is compared only when it moved. */
#define B_MAXV 65535u
typedef __typeof__(g_d3d8dev.light[0]) d3dlight;
typedef struct {
    uint32_t ver;                /* DEV->state_ver when this state was known to be the device's */
    uint32_t rs[256], tss[MAX_STAGES][32], texture[8], texver[MAX_STAGES], viewport[6], material[17];
    uint32_t render_target, depth_stencil, vs, ps;
    float view[16], proj[16];
    int nlights;
    d3dlight light[D3D8_MAX_LIGHTS];
} bsig;
/* The batch cache. Most of a frame's draws are the previous frame's again (the same buffers, versions and ranges,
 * in the same order), so most batches are the same vertices and indices as the previous frame's. A batch is
 * remembered by its draws (bkey: what identifies the data a draw reads, and where its matrices are in the palette),
 * with a GPU copy of its vertices, palette indices and indices in buffer objects; it is found by its first draw.
 * While the draws of a new batch are those of a cached one, nothing is read or copied: only the palette is built
 * (the matrices change, their places do not), and the flush draws from the cached copy (all of it, or the indices
 * of the draws so far). At the first draw that differs, the draws so far are copied as usual (from their bdesc)
 * and the batch goes on the usual way; at its flush its copy replaces the cached one. A new batch gets a GPU copy
 * when its first draw was also a batch's first draw in one of the last frames (once-only batches stay in client
 * memory). Buffer data is identified by (object, version): versions are unique and grow at every Unlock, and a
 * Lock of a buffer the pending batch reads copies its draws first. Unused cached batches go after 120 frames.
 * PUNISHER_NOBCACHE=1 turns this off. */
typedef struct {
    uint32_t w[9];               /* VB object, VB version, IB object, IB version, first vertex, start index, primitives,
                                  * type | draw kind << 8 | matrices << 16 | texture slot << 24,
                                  * stride | palette index << 16 */
    uint32_t cum_ni, cum_nv;     /* the batch's indices and vertices up to this draw, included */
} bkey;
typedef struct { const uint8_t *ip, *vbase; uint32_t prim, count, stride, base, slot; int i32, rhw; } bdesc;
typedef struct bentry {
    struct bentry *next;
    uint32_t hash, nd, kcap, frame;
    bkey *keys;
    GLuint vbo, ibo;             /* vertices, palette indices (at pidx_off), texture slots (at tsl_off); indices */
    size_t pidx_off, tsl_off;
} bentry;
typedef struct {
    bsig sig;                    /* the state of the batched draws */
    vsrc src;                    /* their source layout and stride */
    uint8_t *vert; uint8_t *pidx, *tsl; uint16_t *idx;
    uint32_t nv, ni, icap;
    size_t vbytes, pcap;         /* capacity of vert (bytes) and pidx, tsl (vertices) */
    uint32_t nmat;               /* matrices per draw (VERTEXBLEND + 1, the same for the whole batch) */
    float pal[PAL_MAX * 12];     /* the palette: 3 rows of 4 floats per matrix */
    uint32_t npal;
    uint32_t pal_ver, pal_n;     /* DEV->xform_ver + 1 and matrix count of the palette's last entries (0: unknown) */
    bkey *keys; bdesc *descs; uint32_t nd, dcap;   /* the batched draws */
    int cacheable;               /* all from vertex and index buffers (none from user memory) */
    bentry *reuse;               /* the draws so far are this cached batch's first nd: nothing copied */
    bentry *same_first;          /* the cached batch with the same first draw (this batch replaces it) */
    uint32_t seq;                /* start order: of two open batches, the older is drawn first */
    uint32_t tex[8], ntex;       /* the stage-0 textures of its draws (see batch_takes), tex[0] the state's */
    uint32_t tf[8];              /* and the texture factor (TEXTUREFACTOR) of each slot */
    uint32_t slot;               /* the slot of the device's stage-0 texture, for the next draw */
    uint32_t tok_ver, tok_tex, tok_slot;   /* state_ver, texture and slot of the last draw found to differ from the
                                            * state only by the texture */
} batch_t;
/* Two batches can be open at once, for the two passes of the game's alpha-tested objects (foliage, grilles,
 * fences): each object is drawn once with Z writes and alpha >= ref, then once without Z writes and alpha < ref
 * (the blended edge), object after object: a state change at every draw. A draw whose state differs from the open
 * batch's only in Z writes and alpha test (ZWRITEENABLE differing) opens the second batch, and the next draws go to
 * whichever has their state; both are drawn (older first) at the next other change. The two passes of an object
 * cover disjoint pixels (alpha >= ref, alpha < ref), so drawing all first passes then all second passes changes
 * only the order of different objects' edges where they overlap. PUNISHER_NOPAIR=1 turns this off. */
static batch_t g_bat[2];
static batch_t *g_bp = &g_bat[0];             /* the batch draws go to */
#define g_b (*g_bp)
static uint32_t g_bseq;
static int g_pairing = -1;
static int g_batching = -1, g_bcache = -1;
#define BC_BUCKETS 4096u
#define BC_SEEN 8192u
static bentry *g_bc[BC_BUCKETS];
static struct { uint32_t h, frame; } g_bc_seen[BC_SEEN];

static uint32_t bkey_hash(const bkey *k) {
    uint32_t h = 2166136261u;
    for (int i = 0; i < 9; i++) h = (h ^ k->w[i]) * 16777619u;
    return h;
}
static bentry *bc_find(const bkey *k) {
    uint32_t h = bkey_hash(k);
    for (bentry *e = g_bc[h & (BC_BUCKETS - 1)]; e; e = e->next)
        if (e->hash == h && !memcmp(e->keys[0].w, k->w, sizeof k->w)) return e;
    return NULL;
}

static uint32_t tex_version(uint32_t obj) { d3dres *r = obj ? d3d8_res(obj) : NULL; return r ? r->version : 0; }
static int sig_matches(bsig *s) {
    for (int i = 0; i < MAX_STAGES; i++) if (s->texver[i] != tex_version(DEV->texture[i])) return 0;
    if (s->ver == DEV->state_ver) return 1;
    if (s->vs != DEV->vs || s->ps != DEV->ps || s->render_target != DEV->render_target ||
        s->depth_stencil != DEV->depth_stencil || s->nlights != DEV->nlights) return 0;
    if (memcmp(s->rs, DEV->rs, sizeof s->rs) || memcmp(s->tss, DEV->tss, sizeof s->tss) ||
        memcmp(s->texture, DEV->texture, sizeof s->texture) || memcmp(s->viewport, DEV->viewport, sizeof s->viewport) ||
        memcmp(s->material, DEV->material, sizeof s->material) || memcmp(s->view, DEV->transform[2], sizeof s->view) ||
        memcmp(s->proj, DEV->transform[3], sizeof s->proj) ||
        memcmp(s->light, DEV->light, sizeof s->light[0] * (size_t)s->nlights)) return 0;
    s->ver = DEV->state_ver;     /* changed and changed back: the same state */
    return 1;
}
static void sig_take(bsig *s) {
    s->ver = DEV->state_ver;
    memcpy(s->rs, DEV->rs, sizeof s->rs); memcpy(s->tss, DEV->tss, sizeof s->tss);
    memcpy(s->texture, DEV->texture, sizeof s->texture); memcpy(s->viewport, DEV->viewport, sizeof s->viewport);
    memcpy(s->material, DEV->material, sizeof s->material);
    memcpy(s->view, DEV->transform[2], sizeof s->view); memcpy(s->proj, DEV->transform[3], sizeof s->proj);
    s->render_target = DEV->render_target, s->depth_stencil = DEV->depth_stencil, s->vs = DEV->vs, s->ps = DEV->ps;
    s->nlights = DEV->nlights < D3D8_MAX_LIGHTS ? DEV->nlights : D3D8_MAX_LIGHTS;
    memcpy(s->light, DEV->light, sizeof s->light[0] * (size_t)s->nlights);
    for (int i = 0; i < MAX_STAGES; i++) s->texver[i] = tex_version(DEV->texture[i]);
}
/* PUNISHER_DRAWTIME: counts what differs between the batch's state and the device's, when that ends the batch */
static const char *const g_why_names[] = { "texture content", "vertex shader/FVF", "pixel shader", "render target",
    "depth surface", "light count", "render states", "stage states", "textures", "viewport", "material", "view",
    "projection", "lights", "[stage-0 texture: batch full]", "[stage-0 texture: several stages]",
    "[stage-0 texture: render target]", "[stage-0 texture: and other state]", "",
    "[... only sampler states]", "" };
static void sig_why(const bsig *s) {
    uint64_t *w = g_stat.why;
    for (int i = 0; i < MAX_STAGES; i++) if (s->texver[i] != tex_version(DEV->texture[i])) { w[0]++; break; }
    if (s->vs != DEV->vs) w[1]++;
    if (s->ps != DEV->ps) w[2]++;
    if (s->render_target != DEV->render_target) w[3]++;
    if (s->depth_stencil != DEV->depth_stencil) w[4]++;
    if (s->nlights != DEV->nlights) w[5]++;
    if (memcmp(s->rs, DEV->rs, sizeof s->rs)) { w[6]++; for (int i = 0; i < 256; i++) if (s->rs[i] != DEV->rs[i]) g_stat.why_rs[i]++; }
    if (memcmp(s->tss, DEV->tss, sizeof s->tss)) {
        w[7]++;
        for (int st = 0; st < MAX_STAGES; st++) for (int i = 0; i < 32; i++) if (s->tss[st][i] != DEV->tss[st][i]) g_stat.why_tss[i]++;
    }
    if (memcmp(s->texture, DEV->texture, sizeof s->texture)) w[8]++;
    if (memcmp(s->viewport, DEV->viewport, sizeof s->viewport)) w[9]++;
    if (memcmp(s->material, DEV->material, sizeof s->material)) w[10]++;
    if (memcmp(s->view, DEV->transform[2], sizeof s->view)) w[11]++;
    if (memcmp(s->proj, DEV->transform[3], sizeof s->proj)) w[12]++;
    if (s->nlights == DEV->nlights && memcmp(s->light, DEV->light, sizeof s->light[0] * (size_t)s->nlights)) w[13]++;
}

/* Puts a saved state back in DEV (state_ver untouched: the flush puts the current state back after drawing). */
static void sig_put(const bsig *s) {
    memcpy(DEV->rs, s->rs, sizeof s->rs); memcpy(DEV->tss, s->tss, sizeof s->tss);
    memcpy(DEV->texture, s->texture, sizeof s->texture); memcpy(DEV->viewport, s->viewport, sizeof s->viewport);
    memcpy(DEV->material, s->material, sizeof s->material);
    memcpy(DEV->transform[2], s->view, sizeof s->view); memcpy(DEV->transform[3], s->proj, sizeof s->proj);
    DEV->render_target = s->render_target, DEV->depth_stencil = s->depth_stencil, DEV->vs = s->vs, DEV->ps = s->ps;
    DEV->nlights = s->nlights;
    memcpy(DEV->light, s->light, sizeof s->light[0] * (size_t)s->nlights);
}

/* A batch on its way to the GL thread: its state, layout, palette and (unless it is drawn from a cached copy that
 * is not replaced) its arrays, which the packet takes from the batch (the batch gets others from a pool). */
typedef struct { uint8_t *vert, *pidx, *tsl; uint16_t *idx; size_t vbytes, pcap; uint32_t icap; } barrays;
#define BA_POOL 16
static barrays g_ba_pool[BA_POOL];
static int g_ba_n;
static pthread_mutex_t g_ba_mx = PTHREAD_MUTEX_INITIALIZER;
static void ba_take(batch_t *b, barrays *out) {          /* the batch's arrays to out, the batch gets pooled ones */
    *out = (barrays){ b->vert, b->pidx, b->tsl, b->idx, b->vbytes, b->pcap, b->icap };
    barrays n = { 0 };
    pthread_mutex_lock(&g_ba_mx);
    if (g_ba_n) n = g_ba_pool[--g_ba_n];
    pthread_mutex_unlock(&g_ba_mx);
    b->vert = n.vert, b->pidx = n.pidx, b->tsl = n.tsl, b->idx = n.idx, b->vbytes = n.vbytes, b->pcap = n.pcap, b->icap = n.icap;
}
static void ba_give(barrays *a) {                         /* back to the pool (or freed) */
    pthread_mutex_lock(&g_ba_mx);
    if (g_ba_n < BA_POOL) { g_ba_pool[g_ba_n++] = *a; a = NULL; }
    pthread_mutex_unlock(&g_ba_mx);
    if (a) { free(a->vert); free(a->pidx); free(a->tsl); free(a->idx); }
}
typedef struct {
    bsig sig;
    uint32_t backbuffer;
    vsrc src;
    bentry *e;                   /* drawn from this cached copy */
    int store;                   /* which gets this batch's arrays first */
    size_t pidx_off, tsl_off;    /* in e's vertex buffer */
    int has_arrays;
    barrays a;
    uint32_t nv, ni, ntex, tex[8], tf[8], npal;
    float pal[];
} bpkt;

/* The cache entry that gets the batch's copy: the cached batch with the same first draw, or a new one if the first
 * draw was seen in a recent frame. NULL: drawn from client memory. The GL thread fills its buffers. */
static bentry *bc_store(void) {
    uint32_t h = bkey_hash(&g_b.keys[0]), frame = DEV->frames;
    bentry *e = g_b.same_first;
    if (e && e->frame == frame) return NULL;   /* drawn this frame by another batch with that first draw: kept */
    if (!e) {
        uint32_t s = h & (BC_SEEN - 1);
        int seen = g_bc_seen[s].h == h && g_bc_seen[s].frame != frame && frame - g_bc_seen[s].frame <= 8u;
        if (!seen) { g_bc_seen[s].h = h; g_bc_seen[s].frame = frame; return NULL; }
        e = calloc(1, sizeof *e);                    /* its buffers are made by the GL thread */
        e->hash = h;
        e->next = g_bc[h & (BC_BUCKETS - 1)]; g_bc[h & (BC_BUCKETS - 1)] = e;
    }
    if (e->kcap < g_b.nd) { e->kcap = g_b.nd + 16; e->keys = realloc(e->keys, sizeof *e->keys * e->kcap); }
    memcpy(e->keys, g_b.keys, sizeof *e->keys * g_b.nd);
    e->nd = g_b.nd;
    size_t vb = (size_t)g_b.nv * g_b.src.stride;
    e->pidx_off = (vb + 3) & ~(size_t)3;
    e->tsl_off = e->pidx_off + (g_b.src.rhw ? 0 : g_b.nv);
    g_stat.bstores++; g_stat.bstore_bytes += vb + g_b.nv + (uint64_t)g_b.ni * 2;
    return e;
}
/* GL thread: the batch's arrays into its cache entry's buffers. */
static void bc_upload(const bpkt *p) {
    bentry *e = p->e;
    if (!e->vbo) { glGenBuffers(1, &e->vbo); glGenBuffers(1, &e->ibo); }
    size_t vb = (size_t)p->nv * p->src.stride;
    gs_abuf(e->vbo);
    glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(p->tsl_off + (p->ntex > 1 ? p->nv : 0)), NULL, GL_STATIC_DRAW);
    glBufferSubData(GL_ARRAY_BUFFER, 0, (GLsizeiptr)vb, p->a.vert);
    if (!p->src.rhw) glBufferSubData(GL_ARRAY_BUFFER, (GLintptr)p->pidx_off, (GLsizeiptr)p->nv, p->a.pidx);
    if (p->ntex > 1) glBufferSubData(GL_ARRAY_BUFFER, (GLintptr)p->tsl_off, (GLsizeiptr)p->nv, p->a.tsl);
    gs_ebuf(e->ibo);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, (GLsizeiptr)p->ni * 2, p->a.idx, GL_STATIC_DRAW);
}
/* Cached batches not drawn for 120 frames go (at Present, with no batch pending); the GL thread deletes their
 * buffers after the commands queued before. */
static void bc_free_gl(void *a) {
    bentry *e = a;
    if (e->vbo) { glDeleteBuffers(1, &e->vbo); glDeleteBuffers(1, &e->ibo); }
    free(e);
    gs_reset();                              /* the cache may name deleted buffers */
}
static void bc_evict(void) {
    if (DEV->frames % 64) return;
    for (uint32_t i = 0; i < BC_BUCKETS; i++)
        for (bentry **pp = &g_bc[i]; *pp; ) {
            bentry *e = *pp;
            if (DEV->frames - e->frame <= 120u) { pp = &e->next; continue; }
            *pp = e->next;
            free(e->keys); e->keys = NULL;
            gl_async(bc_free_gl, e);
        }
}

static void batch_reset(void) { g_b.nv = g_b.ni = g_b.npal = g_b.nd = g_b.pal_ver = 0; g_b.reuse = g_b.same_first = NULL; }
/* GL thread: draws a queued batch. */
static void batch_draw_gl(void *arg) {
    bpkt *p = arg;
    double tf0 = g_drawtime > 0 ? gl_now() : 0, gl0 = g_stat.gldraw_s;
    sig_put(&p->sig);                          /* into g_rdev */
    DEV->backbuffer = p->backbuffer;
    bentry *e = p->e;
    double tb0 = g_drawtime > 0 ? gl_now() : 0;
    if (p->store) bc_upload(p);
    if (g_drawtime > 0) g_stat.t_store += gl_now() - tb0;
    vsrc v = p->src;
    if (e) { v.vbo = e->vbo; v.vbase = (const uint8_t *)0; }
    else { v.vbo = 0; v.vbase = p->a.vert; }
    if (!v.rhw) { v.pal = p->pal; v.npal = p->npal; v.pidx = e ? (const uint8_t *)(uintptr_t)p->pidx_off : p->a.pidx; }
    if (p->ntex > 1) { v.texs = p->tex; v.tfs = p->tf; v.ntex = p->ntex; v.tsl = e ? (const uint8_t *)(uintptr_t)p->tsl_off : p->a.tsl; }
    double tsu0 = g_drawtime > 0 ? gl_now() : 0;
    setup_draw(&v);
    gs_ebuf(e ? e->ibo : 0);
    if (g_drawtime > 0) g_stat.t_setup += gl_now() - tsu0;
    int timed = g_drawtime > 0 || !(g_stat.gldraws & 7);  /* sampled like the draws (see d3d8gl_draw) */
    double t0 = timed ? gl_now() : 0;
    /* PUNISHER_GPUTEST (where the GPU's time goes, images wrong): 1 no fragments (1x1 scissor), 2 no batch draws,
     * 3 no blended batches, 4 no batches into other targets than the back buffer, 5 no trilinear filtering (see
     * apply_sampler), 6 no alpha-tested batches, 7 no batches into targets smaller than the back buffer,
     * 8 no blended batches without alpha test into full-size targets, 9 no blending (see apply_state), 10 those of
     * 8 with transformed (screen) vertices, 11 the others of 8 */
    int gputest = gputest_mode(), skip = gputest == 2 || (gputest == 3 && DEV->rs[27]) ||
        (gputest == 4 && DEV->render_target != DEV->backbuffer) || (gputest == 6 && DEV->rs[15]) ||
        (gputest == 7 && g_rt_w * g_rt_h < g_bb_w * g_bb_h) ||
        (gputest == 8 && DEV->rs[27] && !DEV->rs[15] && g_rt_w * g_rt_h >= g_bb_w * g_bb_h) ||
        (gputest == 10 && DEV->rs[27] && !DEV->rs[15] && p->src.rhw) ||
        (gputest == 11 && DEV->rs[27] && !DEV->rs[15] && !p->src.rhw && g_rt_w * g_rt_h >= g_bb_w * g_bb_h);
    if (gputest == 1) { glEnable(GL_SCISSOR_TEST); glScissor(0, 0, 1, 1); }
    if (!skip) glDrawElements(GL_TRIANGLES, (GLsizei)p->ni, GL_UNSIGNED_SHORT, e ? (const void *)0 : p->a.idx);
    if (gputest == 1) glDisable(GL_SCISSOR_TEST);
    if (timed) g_stat.gldraw_s += (gl_now() - t0) * (g_drawtime > 0 ? 1 : 8);
    g_stat.gldraws++;
    /* A glFlush every 64 GL draws: the Mali (tile-based) renders a framebuffer only when it is flushed, so without
     * this the whole frame's GPU work started at Present, after the CPU's, and Present waited for all of it (17 ms
     * in the bench scene). Flushing during the frame lets the GPU work while the CPU builds the rest: Present 11 ms,
     * 10.7 -> 11.1 fps (every 32 draws: 10.9, the flushes and tile reloads cost too). PUNISHER_FLUSH_EVERY=N sets
     * the interval, 0 turns it off. */
    static int flush_every = -1;
    if (flush_every < 0) { const char *fe = getenv("PUNISHER_FLUSH_EVERY"); flush_every = fe ? atoi(fe) : 64; }
    if (flush_every > 0 && g_stat.gldraws % (uint64_t)flush_every == 0) {
        double tfl0 = g_drawtime > 0 ? gl_now() : 0;
        glFlush();
        if (g_drawtime > 0) g_stat.t_glflush += gl_now() - tfl0;
    }
    if (p->has_arrays) ba_give(&p->a);
    free(p);
    if (g_drawtime > 0) g_stat.t_flush += gl_now() - tf0 - (g_stat.gldraw_s - gl0);
}
/* Queues the batch for drawing (with a copy of its state) and empties it. */
static void batch_flush_one(void) {
    if (!g_b.ni) { batch_reset(); return; }
    bentry *e = g_b.reuse;
    int store = 0;
    if (!e && g_b.cacheable && (e = bc_store())) store = 1;
    if (e) e->frame = DEV->frames;
    bpkt *p = malloc(sizeof *p + sizeof(float) * 12 * g_b.npal);
    size_t sigb = offsetof(bsig, light) + sizeof g_b.sig.light[0] * (size_t)g_b.sig.nlights;
    memcpy(&p->sig, &g_b.sig, sigb);
    p->backbuffer = DEV->backbuffer;
    p->src = g_b.src;
    p->e = e; p->store = store;
    p->pidx_off = e ? e->pidx_off : 0; p->tsl_off = e ? e->tsl_off : 0;
    p->has_arrays = !e || store;
    if (p->has_arrays) ba_take(&g_b, &p->a);
    p->nv = g_b.nv; p->ni = g_b.ni; p->ntex = g_b.ntex; p->npal = g_b.npal;
    memcpy(p->tex, g_b.tex, sizeof p->tex); memcpy(p->tf, g_b.tf, sizeof p->tf);
    memcpy(p->pal, g_b.pal, sizeof(float) * 12 * g_b.npal);
    gl_async(batch_draw_gl, p);
    batch_reset();
}
/* Draws the open batches, the older first; draws then go to the same batch as before (now empty). */
static void batch_flush(void) {
    batch_t *cur = g_bp, *o = &g_bat[g_bp == &g_bat[0]];
    if (o->ni) {
        batch_t *first = cur->ni && cur->seq < o->seq ? cur : o;
        g_bp = first; batch_flush_one();
        g_bp = first == cur ? o : cur; batch_flush_one();
        g_bp = cur;
    } else batch_flush_one();
}
/* A draw that is not batched (points, lines, very large draws), queued as it comes, with one GL draw call: a copy of
 * the state, of its WORLD matrices, of the vertices it uses and of its indices (rebased to the first vertex used). */
typedef struct {
    bsig sig;
    uint32_t backbuffer, prim, nv, nidx;
    int i32;
    float world[4][16];
    vsrc v;
    uint8_t *vert;
    void *idx;
} dpkt;
static void direct_gl(void *arg) {
    dpkt *p = arg;
    sig_put(&p->sig);                          /* into g_rdev */
    DEV->backbuffer = p->backbuffer;
    memcpy(DEV->transform[256], p->world, sizeof p->world);
    vsrc v = p->v; v.vbo = 0; v.vbase = p->vert;
    setup_draw(&v);
    GLenum mode = prim_gl(p->prim);
    double t0 = gl_now();
    g_stat.gldraws++;
    if (!p->idx) glDrawArrays(mode, 0, (GLsizei)p->nv);
    else { gs_ebuf(0); glDrawElements(mode, (GLsizei)p->nidx, p->i32 ? GL_UNSIGNED_INT : GL_UNSIGNED_SHORT, p->idx); }
    g_stat.gldraw_s += gl_now() - t0;
    free(p);
}
static void draw_direct(const d3d8_draw_t *d, const vsrc *v) {
    uint32_t nv = prim_vertices(d->prim, d->count);
    if (!nv) return;
    const uint8_t *ip = NULL; int i32 = 0;
    if (d->kind == DK_DIPUP) { ip = hle_ptr(d->up_indices); i32 = d->up_index_fmt == FMT_INDEX32; }
    else if (d->kind == DK_DIP) {
        d3dres *ib = d3d8_res(DEV->ib);
        if (!ib) return;
        i32 = ib->format == FMT_INDEX32;
        ip = (const uint8_t *)hle_ptr(ib->mem[0][0]) + (size_t)d->start_index * (i32 ? 4 : 2);
    }
#define IDX(j) (i32 ? ((const uint32_t *)ip)[j] : (uint32_t)((const uint16_t *)ip)[j])
    uint32_t lo = 0, hi = nv - 1;
    if (ip) { lo = UINT32_MAX; hi = 0; for (uint32_t j = 0; j < nv; j++) { uint32_t x = IDX(j); lo = x < lo ? x : lo; hi = x > hi ? x : hi; } }
    uint32_t range = hi - lo + 1;
    int o32 = range > 65536u && g_has_uint_idx;
    size_t vbytes = (size_t)range * v->stride, ibytes = ip ? (size_t)nv * (o32 ? 4 : 2) : 0;
    dpkt *p = malloc(sizeof *p + ((vbytes + 7) & ~(size_t)7) + ibytes);
    sig_take(&p->sig);
    p->backbuffer = DEV->backbuffer; p->prim = d->prim; p->nv = range; p->nidx = nv; p->i32 = o32;
    memcpy(p->world, DEV->transform[256], sizeof p->world);
    p->v = *v;
    p->vert = (uint8_t *)(p + 1);
    memcpy(p->vert, v->vbase + (size_t)lo * v->stride, vbytes);
    p->idx = NULL;
    if (ip) {
        p->idx = p->vert + ((vbytes + 7) & ~(size_t)7);
        if (o32) for (uint32_t j = 0; j < nv; j++) ((uint32_t *)p->idx)[j] = IDX(j) - lo;
        else for (uint32_t j = 0; j < nv; j++) ((uint16_t *)p->idx)[j] = (uint16_t)(IDX(j) - lo);
    }
#undef IDX
    gl_async(direct_gl, p);
    g_stat.direct++;
}
/* The device's state against a batch's s, leaving out what flags name: SB_ALPHA the alpha test and Z writes, SB_TEX0
 * the stage-0 texture, SB_TF the texture factor, SB_SAMP the stage-0 sampler states (address modes, filters). */
enum { SB_ALPHA = 1, SB_TEX0 = 2, SB_TF = 4, SB_SAMP = 8 };
static int sig_same_but(const bsig *s, int flags) {
    int tex0 = (flags & SB_TEX0) != 0;
    for (int i = tex0 ? 1 : 0; i < MAX_STAGES; i++) if (s->texver[i] != tex_version(DEV->texture[i])) return 0;
    if (s->vs != DEV->vs || s->ps != DEV->ps || s->render_target != DEV->render_target ||
        s->depth_stencil != DEV->depth_stencil || s->nlights != DEV->nlights) return 0;
    if (flags & (SB_ALPHA | SB_TF)) {
        static const uint8_t alpha_rs[4] = { 14, 15, 24, 25 };
        uint32_t rs[256];
        memcpy(rs, DEV->rs, sizeof rs);
        if (flags & SB_ALPHA) for (int i = 0; i < 4; i++) rs[alpha_rs[i]] = s->rs[alpha_rs[i]];
        if (flags & SB_TF) rs[60] = s->rs[60];
        if (memcmp(s->rs, rs, sizeof rs)) return 0;
    } else if (memcmp(s->rs, DEV->rs, sizeof s->rs)) return 0;
    if (memcmp(s->texture + (tex0 ? 1 : 0), DEV->texture + (tex0 ? 1 : 0), sizeof s->texture - (tex0 ? 4 : 0))) return 0;
    if (flags & SB_SAMP) {
        static const uint8_t samp[6] = { 13, 14, 16, 17, 18, 25 };
        uint32_t t0[32];
        memcpy(t0, DEV->tss[0], sizeof t0);
        for (int i = 0; i < 6; i++) t0[samp[i]] = s->tss[0][samp[i]];
        if (memcmp(s->tss[0], t0, sizeof t0) || memcmp(s->tss[1], DEV->tss[1], sizeof s->tss - sizeof s->tss[0])) return 0;
    } else if (memcmp(s->tss, DEV->tss, sizeof s->tss)) return 0;
    return !memcmp(s->viewport, DEV->viewport, sizeof s->viewport) &&
           !memcmp(s->material, DEV->material, sizeof s->material) && !memcmp(s->view, DEV->transform[2], sizeof s->view) &&
           !memcmp(s->proj, DEV->transform[3], sizeof s->proj) &&
           !memcmp(s->light, DEV->light, sizeof s->light[0] * (size_t)s->nlights);
}
/* Several textures in a batch: draws whose state differs from the batch's only in the stage-0 texture join it, each
 * with the slot of its texture (up to BT_MAX textures), when stage 0 is the only stage and the textures are plain 2D
 * textures (not render targets). The game changes texture at nearly every object: 176 of the 269 batches of the
 * bench scene ended there. A slot is a texture and a texture factor (TEXTUREFACTOR, which the game changes with the
 * texture for 28 of the remaining 121 batches): the vertex shader passes the slot's factor to the fragment shader. PUNISHER_NOMULTITEX=1 turns this off. */
static int g_multitex = -1;
static int tex_plain(uint32_t obj) {
    d3dres *r = obj ? d3d8_res(obj) : NULL;
    return r && r->type == RT_TEXTURE && !(r->usage & 1);
}
static int multitex_ok(const bsig *s) {
    if (g_multitex < 0) g_multitex = !getenv("PUNISHER_NOMULTITEX");
    return g_multitex && s->tss[0][1] != 1 && s->tss[1][1] == 1 && tex_plain(DEV->texture[0]) && tex_plain(s->texture[0]);
}
/* The second pass of an alpha-tested object: the device's state is the batch's s but for Z writes (different) and
 * the alpha test (and the stage-0 texture, when the batch can take several). */
static int sig_pairs(const bsig *s) {
    return s->rs[14] != DEV->rs[14] && sig_same_but(s, SB_ALPHA | (multitex_ok(s) ? SB_TEX0 : 0));
}
/* PUNISHER_DRAWTIME: why a batch ended at a stage-0 texture change was not taken as one more texture */
static void why_tex(batch_t *b) {
    const bsig *s = &b->sig;
    if (s->texture[0] == DEV->texture[0]) return;
    uint64_t *w = g_stat.why;
    if (s->tss[1][1] != 1 || DEV->tss[1][1] != 1 || s->tss[0][1] == 1) w[15]++;
    else if (!tex_plain(DEV->texture[0]) || !tex_plain(s->texture[0])) w[16]++;
    else if (!sig_same_but(s, SB_TEX0 | SB_TF)) { w[17]++; if (sig_same_but(s, SB_TEX0 | SB_TF | SB_SAMP)) w[19]++; }
    else if (b->ntex == BT_MAX) w[14]++;
}
/* Whether batch b (open) can take a draw with the device's state; b->slot is then the slot of its texture. */
static int batch_takes(batch_t *b) {
    if (!b->ni) return 0;
    if (sig_matches(&b->sig)) { b->slot = 0; return 1; }
    if (b->tok_ver == DEV->state_ver && b->tok_tex == DEV->texture[0] && b->tok_ver) { b->slot = b->tok_slot; return 1; }
    if (!multitex_ok(&b->sig) || !sig_same_but(&b->sig, SB_TEX0 | SB_TF)) return 0;
    uint32_t t = DEV->texture[0], tf = DEV->rs[60], slot = 0;
    while (slot < b->ntex && (b->tex[slot] != t || b->tf[slot] != tf)) slot++;
    if (slot == b->ntex) { if (b->ntex == BT_MAX) return 0; b->tex[b->ntex] = t; b->tf[b->ntex++] = tf; }
    b->slot = b->tok_slot = slot; b->tok_ver = DEV->state_ver; b->tok_tex = t;
    return 1;
}

/* The palette index of this draw's matrices (WORLD(i) * VIEW, i < nmat), adding them; the previous draw's are
 * reused when they are the same (static geometry drawn piece by piece). UINT32_MAX if the palette is full.
 * DEV->xform_ver tells when VIEW and the WORLD matrices have not moved since the last call: the batch's last entries
 * are then this draw's (no product, no compare), or the last products are (no product): about half of the draws. */
typedef float v4f __attribute__((vector_size(16)));
static uint32_t pal_add(uint32_t nmat) {
    static float m[4][12];
    static uint32_t m_ver, m_n;                          /* xform_ver + 1 and nmat of the products in m */
    uint32_t ver = DEV->xform_ver + 1;
    if (g_b.pal_ver == ver && g_b.pal_n == nmat) return g_b.npal - nmat;
    if (m_ver != ver || m_n != nmat) {
        const float *v = DEV->transform[2];
        v4f V[4];
        memcpy(V, v, sizeof V);
        for (uint32_t i = 0; i < nmat; i++) {
            const float *w = DEV->transform[256 + i];
            v4f P[4];                                    /* WORLD * VIEW by rows, 4 lanes at a time */
            for (int r = 0; r < 4; r++) P[r] = w[r * 4] * V[0] + w[r * 4 + 1] * V[1] + w[r * 4 + 2] * V[2] + w[r * 4 + 3] * V[3];
            for (int c = 0; c < 3; c++)                  /* column c of WORLD * VIEW, as a row */
                for (int r = 0; r < 4; r++) m[i][c * 4 + r] = P[r][c];
        }
        m_ver = ver, m_n = nmat;
    }
    size_t bytes = sizeof(float) * 12 * nmat;
    if (g_b.npal >= nmat && !memcmp(g_b.pal + 12 * (g_b.npal - nmat), m, bytes)) {
        g_b.pal_ver = ver, g_b.pal_n = nmat;
        return g_b.npal - nmat;
    }
    if (g_b.npal + nmat > g_pal_max) return UINT32_MAX;
    memcpy(g_b.pal + 12 * g_b.npal, m, bytes);
    g_b.npal += nmat;
    g_b.pal_ver = ver, g_b.pal_n = nmat;
    g_stat.bmats += nmat;
    return g_b.npal - nmat;
}

/* A draw as a triangle list of source vertex numbers, and the vertices it needs: the used range, or one per index
 * if the range is sparse (strips: only dense). 16-bit indexed lists and strips (nearly all of the game's draws: its
 * characters are strips) are read as they are; other draws are turned into a list first (in g_tri). Odd strip
 * triangles swap their first two vertices to keep their winding. */
typedef struct { uint32_t lo, nv, ni; int dense; const uint16_t *list16, *strip16; } bprep;
static uint32_t *g_tri, g_tcap;
static void tri_room(uint32_t n) { if (n > g_tcap) { free(g_tri); g_tcap = n + 1024; g_tri = malloc((size_t)g_tcap * 4); } }
static void batch_prep(const bdesc *b, bprep *o) {
    uint32_t ntri = b->count, ni = 3 * ntri;
    const uint8_t *ip = b->ip; int i32 = b->i32;
    const uint16_t *i16 = ip && !i32 && (b->prim == 4 || b->prim == 5) ? (const uint16_t *)ip : NULL;
    const uint16_t *list16 = i16 && b->prim == 4 ? i16 : NULL, *strip16 = i16 && b->prim == 5 ? i16 : NULL;
    uint32_t lo = UINT32_MAX, hi = 0;
    if (i16) {
        uint32_t n = list16 ? ni : ntri + 2, l = 0xFFFF, h = 0;
        for (uint32_t j = 0; j < n; j++) { uint32_t x = i16[j]; l = x < l ? x : l; h = x > h ? x : h; }
        lo = l, hi = h;
    } else {
        tri_room(ni);
#define SRC(j) (ip ? (i32 ? ((const uint32_t *)ip)[j] : (uint32_t)((const uint16_t *)ip)[j]) : (uint32_t)(j))
        for (uint32_t t = 0; t < ntri; t++) {
            uint32_t *q = g_tri + 3 * t;
            if (b->prim == 4) q[0] = SRC(3 * t), q[1] = SRC(3 * t + 1), q[2] = SRC(3 * t + 2);
            else if (b->prim == 5) { if (t & 1) q[0] = SRC(t + 1), q[1] = SRC(t); else q[0] = SRC(t), q[1] = SRC(t + 1); q[2] = SRC(t + 2); }
            else q[0] = SRC(0), q[1] = SRC(t + 1), q[2] = SRC(t + 2);
            for (int j = 0; j < 3; j++) { if (q[j] < lo) lo = q[j]; if (q[j] > hi) hi = q[j]; }
        }
#undef SRC
    }
    uint64_t range = (uint64_t)hi - lo + 1;
    int dense = range <= 2ull * ni + 32;
    if (strip16 && !dense) {                               /* a sparse strip: as a list, the general way */
        tri_room(ni);
        for (uint32_t t = 0; t < ntri; t++) {
            uint32_t *q = g_tri + 3 * t;
            if (t & 1) q[0] = strip16[t + 1], q[1] = strip16[t]; else q[0] = strip16[t], q[1] = strip16[t + 1];
            q[2] = strip16[t + 2];
        }
        strip16 = NULL;
    }
    o->lo = lo; o->ni = ni; o->dense = dense; o->list16 = list16; o->strip16 = strip16;
    o->nv = dense ? (uint32_t)range : ni;
}
/* Appends a prepared draw's vertices, palette indices and indices to the batch (it fits). */
static void batch_put(const bdesc *b, const bprep *o) {
    uint32_t nv = o->nv, ni = o->ni, stride = b->stride, lo = o->lo;
    const uint16_t *list16 = o->list16, *strip16 = o->strip16;
    size_t need = (size_t)(g_b.nv + nv) * stride;
    if (need > g_b.vbytes) { g_b.vbytes = need + (size_t)4096 * stride; g_b.vert = realloc(g_b.vert, g_b.vbytes); }
    if (g_b.nv + nv > g_b.pcap) {
        g_b.pcap = (size_t)g_b.nv + nv + 4096;
        g_b.pidx = realloc(g_b.pidx, g_b.pcap); g_b.tsl = realloc(g_b.tsl, g_b.pcap);
    }
    if (g_b.ni + ni > g_b.icap) { g_b.icap = (g_b.ni + ni) * 2 + 4096; g_b.idx = realloc(g_b.idx, 2 * (size_t)g_b.icap); }
    uint8_t *out = g_b.vert + (size_t)g_b.nv * stride;
    uint16_t *oi = g_b.idx + g_b.ni;
    uint16_t first = (uint16_t)g_b.nv;
    if (o->dense) {
        memcpy(out, b->vbase + (size_t)lo * stride, (size_t)nv * stride);
        uint16_t off = (uint16_t)(first - lo);              /* modulo 2^16: first + x - lo */
        if (list16) for (uint32_t j = 0; j < ni; j++) oi[j] = (uint16_t)(list16[j] + off);
        else if (strip16) for (uint32_t t = 0; t < b->count; t++, oi += 3) {
            uint16_t a = (uint16_t)(strip16[t] + off), c = (uint16_t)(strip16[t + 1] + off);
            oi[0] = t & 1 ? c : a; oi[1] = t & 1 ? a : c; oi[2] = (uint16_t)(strip16[t + 2] + off);
        }
        else for (uint32_t j = 0; j < ni; j++) oi[j] = (uint16_t)(first + g_tri[j] - lo);
    } else {
        for (uint32_t j = 0; j < ni; j++, out += stride) {
            memcpy(out, b->vbase + (size_t)(list16 ? list16[j] : g_tri[j]) * stride, stride);
            oi[j] = (uint16_t)(first + j);
        }
    }
    if (!b->rhw) memset(g_b.pidx + g_b.nv, (int)b->base, nv);
    memset(g_b.tsl + g_b.nv, (int)b->slot, nv);
    g_b.nv += nv; g_b.ni += ni;
}
static void batch_record(const bkey *k, const bdesc *b) {
    if (g_b.nd >= g_b.dcap) {
        g_b.dcap = g_b.dcap * 2 + 256;
        g_b.keys = realloc(g_b.keys, sizeof *g_b.keys * g_b.dcap); g_b.descs = realloc(g_b.descs, sizeof *g_b.descs * g_b.dcap);
    }
    g_b.keys[g_b.nd] = *k; g_b.keys[g_b.nd].cum_ni = g_b.ni; g_b.keys[g_b.nd].cum_nv = g_b.nv;
    g_b.descs[g_b.nd++] = *b;
}
/* The batch was taking its draws from a cached copy: copy them now, from their sources. */
static void batch_materialize(void) {
    if (!g_b.reuse) return;
    g_b.reuse = NULL;
    g_b.nv = g_b.ni = 0;
    for (uint32_t i = 0; i < g_b.nd; i++) { bprep o; batch_prep(&g_b.descs[i], &o); batch_put(&g_b.descs[i], &o); }
    g_stat.bfallbacks++;
}
void d3d8gl_buffer_lock(uint32_t obj) {
    if (!g_on) return;
    batch_t *cur = g_bp;
    for (int b = 0; b < 2; b++) {
        g_bp = &g_bat[b];
        if (!g_b.reuse) continue;
        for (uint32_t i = 0; i < g_b.nd; i++)
            if (g_b.keys[i].w[0] == obj || g_b.keys[i].w[2] == obj) { batch_materialize(); break; }
    }
    g_bp = cur;
}

/* Adds a draw to the batch (whose state is the current one); 0 if it cannot be batched. */
static int batch_add(const d3d8_draw_t *d, const vsrc *v) {
    if (d->prim < 4 || d->prim > 6 || !d->count) return 0;          /* triangle lists, strips and fans */
    if (g_b.ni && v->stride != g_b.src.stride) batch_flush();      /* the stride is not in the state */
    /* matrices: VERTEXBLEND + 1 (as setup_draw counts them), the same for the whole batch (rs is in the state) */
    uint32_t nmat = 1;
    if (!v->rhw) {
        uint32_t vb = DEV->rs[151];
        uint32_t nw = vb >= 1 && vb <= 3 ? vb : 0;
        if (nw > (uint32_t)v->weight.size) nw = (uint32_t)v->weight.size;
        nmat = nw + 1;
        if (g_b.ni && nmat != g_b.nmat) batch_flush();
    }
    double tt0 = g_drawtime > 0 ? gl_now() : 0;
    bdesc b = { .vbase = v->vbase, .prim = d->prim, .count = d->count, .stride = v->stride, .rhw = v->rhw };
    uint32_t ibobj = 0, ibver = 0;
    if (d->kind == DK_DIPUP) { b.ip = hle_ptr(d->up_indices); b.i32 = d->up_index_fmt == FMT_INDEX32; }
    else if (d->kind == DK_DIP) {
        d3dres *ib = d3d8_res(DEV->ib);
        if (!ib) return 0;
        b.i32 = ib->format == FMT_INDEX32;
        b.ip = (const uint8_t *)hle_ptr(ib->mem[0][0]) + (size_t)d->start_index * (b.i32 ? 4 : 2);
        ibobj = DEV->ib, ibver = ib->version;
    }
    if (g_bcache < 0) g_bcache = !getenv("PUNISHER_NOBCACHE");
    int cacheable = g_bcache && v->vbobj && (d->kind == DK_DP || d->kind == DK_DIP);
    bkey k;
again:
    if (!g_b.ni) {                                       /* a new batch: is it a cached one? */
        batch_reset();
        g_b.src = *v; g_b.nmat = nmat; g_b.cacheable = cacheable; g_b.seq = ++g_bseq;
        g_b.tex[0] = DEV->texture[0]; g_b.tf[0] = DEV->rs[60]; g_b.ntex = 1; g_b.slot = 0; g_b.tok_ver = 0; g_b.tok_tex = 0;
    }
    b.slot = g_b.slot;
    k = (bkey){ { v->vbobj, v->vbver, ibobj, ibver, v->first, d->kind == DK_DIP ? d->start_index : 0, d->count,
                  d->prim | (uint32_t)d->kind << 8 | nmat << 16 | b.slot << 24, v->stride }, 0, 0 };
    if (!g_b.ni) {
        g_b.reuse = g_b.same_first = cacheable ? bc_find(&k) : NULL;
    }
    if (g_b.reuse) {
        bentry *e = g_b.reuse;
        if (g_b.nd == e->nd) { batch_flush(); goto again; }      /* the cached batch ended here: so does this one */
        const bkey *ck = &e->keys[g_b.nd];
        if (cacheable && !memcmp(ck->w, k.w, sizeof k.w - 4)) {
            uint32_t save = g_b.npal, base = v->rhw ? 0 : pal_add(nmat);
            if (base != UINT32_MAX && ck->w[8] == (v->stride | base << 16)) {
                b.base = base; k.w[8] = ck->w[8];
                g_stat.bverts += ck->cum_nv - g_b.nv; g_stat.batched++; g_stat.bhits++;
                g_b.ni = ck->cum_ni; g_b.nv = ck->cum_nv;
                batch_record(&k, &b);
                if (g_drawtime > 0) g_stat.t_tri += gl_now() - tt0;
                return 1;
            }
            g_b.npal = save; g_b.pal_ver = 0;
        }
        batch_materialize();                             /* a different draw: on the usual way from here */
    }
    if (!cacheable) g_b.cacheable = 0;
    bprep o; batch_prep(&b, &o);
    if (o.nv > B_MAXV) return 0;
    if (g_b.nv + o.nv > B_MAXV) { batch_flush(); goto again; }        /* full: draw it, the state (g_b.sig) stays */
    uint32_t base = 0;
    if (!v->rhw && (base = pal_add(nmat)) == UINT32_MAX) { batch_flush(); goto again; }
    b.base = base; k.w[8] = v->stride | base << 16;
    double tc0 = g_drawtime > 0 ? gl_now() : 0;
    batch_put(&b, &o);
    batch_record(&k, &b);
    g_stat.batched++; g_stat.bverts += o.nv;
    if (g_drawtime > 0) { double t = gl_now(); g_stat.t_copy += t - tc0; g_stat.t_tri += tc0 - tt0; }
    return 1;
}

/* Draws what the batch holds (before anything that must see it: a clear, a readback, a texture change). */
void d3d8gl_flush(void) {
    if (!g_on) return;
    gl_acquire();
    if (g_bat[0].ni || g_bat[1].ni) batch_flush();
    if (g_threaded) gl_sync(gl_noop, NULL);         /* and wait for the GL thread: the caller changes what it reads */
}

static void draw(const d3d8_draw_t *d);
void d3d8gl_draw(const d3d8_draw_t *d) {
    if (!g_on) return;
    gl_acquire();
    /* the draw time is sampled (one draw in 8, counted 8 times): a clock read costs some 250 ns on the R36S */
    if (g_stat.draws++ & 7 && g_drawtime <= 0) { draw(d); return; }
    double t0 = gl_now();
    draw(d);
    g_stat.draw_s += (gl_now() - t0) * (g_drawtime > 0 ? 1 : 8);
}
/* PUNISHER_DRAWLOG=f1,f2,...: one line per draw of those frames (diagnostics). */
static int drawlog_frame(uint32_t frame) {
    static char *list; static int init;
    if (!init) { init = 1; const char *v = getenv("PUNISHER_DRAWLOG"); if (v) list = strdup(v); }
    if (!list) return 0;
    for (const char *p = list; *p; ) {
        char *e; unsigned long n = strtoul(p, &e, 10);
        if (e == p) break;
        if (n == frame) return 1;
        p = *e ? e + 1 : e;
    }
    return 0;
}
static void drawlog(const d3d8_draw_t *d) {
    const uint32_t *rs = DEV->rs, *vp = DEV->viewport;
    d3dres *t = DEV->texture[0] ? d3d8_res(DEV->texture[0]) : NULL;
    const float *w = DEV->transform[256];
    float zn, zf; memcpy(&zn, &vp[4], 4); memcpy(&zf, &vp[5], 4);
    fprintf(stderr, "[draw] f%u k%d p%u n%u fvf%03X tex%08X(%ux%u f%X) z%u/%u/%u cull%u ab%u at%u/%u light%u blend%u "
            "vp%u,%u,%ux%u z%.3g-%.3g world(%.1f,%.1f,%.1f) rt%08X\n",
            DEV->frames + 1, d->kind, d->prim, d->count, DEV->vs, DEV->texture[0], t ? t->width : 0, t ? t->height : 0,
            t ? t->format : 0, rs[7], rs[14], rs[23], rs[22], rs[27], rs[15], rs[25], rs[137], rs[151],
            vp[0], vp[1], vp[2], vp[3], zn, zf, w[12], w[13], w[14], DEV->render_target);
    /* the guest's call chain: the calling function, then stack words that look like return addresses into .text */
    char chain[512]; size_t n = (size_t)snprintf(chain, sizeof chain, "[draw]   in %08X stack", g_cur_func);
    for (uint32_t i = 0, found = 0; i < 400 && found < 14 && n < sizeof chain - 12; i++) {
        uint32_t v = MEM32(g_esp + 4 * i);
        if (v >= 0x00401000u && v < 0x005E0000u) { n += (size_t)snprintf(chain + n, sizeof chain - n, " %08X", v); found++; }
    }
    fprintf(stderr, "%s\n", chain);
}

static void draw(const d3d8_draw_t *d) {
    uint32_t vs = DEV->vs;
    static int drawlog_on = -1;
    if (drawlog_on < 0) drawlog_on = getenv("PUNISHER_DRAWLOG") != NULL;
    if (drawlog_on && drawlog_frame(DEV->frames + 1)) drawlog(d);
    if (vs & 1) { g_skipped_vs++; return; }          /* programmable vertex shader: not yet */
    /* the FVF's layout, decoded once per FVF in a row (it changes far less often than every draw) */
    static uint32_t l_vs = UINT32_MAX; static vsrc l_v; static vattr l_tc[8]; static int l_ntc, l_stride;
    if (vs != l_vs) {
        memset(&l_v, 0, sizeof l_v);
        l_stride = fvf_layout(vs, &l_v.pos, &l_v.weight, &l_v.normal, &l_v.diff, &l_v.spec, l_tc, &l_ntc, &l_v.rhw);
        l_vs = vs;
    }
    vsrc v = l_v;
    const vattr *tc = l_tc; int ntc = l_ntc, fvf_stride = l_stride;
    for (int s = 0; s < MAX_STAGES; s++) {
        int set = (int)(DEV->tss[s][11] & 0xFFFF);
        if (set < ntc) v.stc[s] = tc[set];
    }
    /* vertex source (host pointer) and stride */
    if (d->kind == DK_DPUP || d->kind == DK_DIPUP) { v.vbase = hle_ptr(d->up_vertices); v.stride = d->up_stride; }
    else {
        d3dres *vb = d3d8_res(DEV->stream[0].vb);
        if (!vb) return;
        v.stride = DEV->stream[0].stride ? DEV->stream[0].stride : (uint32_t)fvf_stride;
        uint32_t first = d->kind == DK_DP ? d->start_vertex : DEV->base_vertex;
        v.vbase = (const uint8_t *)hle_ptr(vb->mem[0][0]) + (size_t)first * v.stride;
        v.vbobj = DEV->stream[0].vb, v.vbver = vb->version, v.first = first;
    }
    if (g_batching < 0) g_batching = !getenv("PUNISHER_NOBATCH");
    if (g_drawtime < 0) g_drawtime = getenv("PUNISHER_DRAWTIME") != NULL;
    if (g_batching) {
        double ts0 = g_drawtime > 0 ? gl_now() : 0;
        int same = batch_takes(g_bp);
        if (g_drawtime > 0) g_stat.t_sig += gl_now() - ts0;
        if (!same) {
            batch_t *o = &g_bat[g_bp == &g_bat[0]];
            if (g_pairing < 0) g_pairing = !getenv("PUNISHER_NOPAIR");
            if (g_pairing && batch_takes(o)) g_bp = o, same = 1;                      /* back to the other pass */
            else if (g_pairing && g_b.ni && !o->ni && sig_pairs(&g_b.sig)) g_bp = o; /* the second pass opens */
            else if (g_b.ni || o->ni) { if (g_drawtime > 0) { sig_why(g_b.ni ? &g_b.sig : &o->sig); why_tex(g_b.ni ? &g_b : o); } batch_flush(); }
        }
        if (!g_b.ni) { ts0 = g_drawtime > 0 ? gl_now() : 0; sig_take(&g_b.sig); if (g_drawtime > 0) g_stat.t_sig += gl_now() - ts0; }
        if (batch_add(d, &v)) return;
    }
    batch_flush();
    draw_direct(d, &v);
}

/* ------------------------------------------------------------------ Clear */
typedef struct { uint32_t rt, ds, viewport[6], count, flags, color, stencil; float z; int32_t rects[]; } clearpkt;
static void clear_gl(void *arg);
void d3d8gl_clear(uint32_t count, uint32_t rects, uint32_t flags, uint32_t color, float z, uint32_t stencil) {
    if (!g_on) return;
    gl_acquire();
    batch_flush();                                  /* before binding the target: the batch binds its own */
    if (!rects) count = 0;
    clearpkt *c = malloc(sizeof *c + 16 * (size_t)count);
    c->rt = DEV->render_target; c->ds = DEV->depth_stencil; memcpy(c->viewport, DEV->viewport, sizeof c->viewport);
    c->count = count; c->flags = flags; c->color = color; c->stencil = stencil; c->z = z;
    if (count) memcpy(c->rects, hle_ptr(rects), 16 * (size_t)count);
    gl_async(clear_gl, c);
}
static void clear_gl(void *arg) {
    clearpkt *c = arg;
    DEV->render_target = c->rt; DEV->depth_stencil = c->ds; memcpy(DEV->viewport, c->viewport, sizeof c->viewport);
    uint32_t count = c->count, flags = c->flags, color = c->color, stencil = c->stencil; float z = c->z;
    bind_targets();
    GLbitfield mask = 0;
    if (flags & 1) { mask |= GL_COLOR_BUFFER_BIT; glColorMask(1, 1, 1, 1);
        glClearColor(((color >> 16) & 255) / 255.0f, ((color >> 8) & 255) / 255.0f, (color & 255) / 255.0f, (color >> 24) / 255.0f); }
    if ((flags & 2) && g_bound_depth) { mask |= GL_DEPTH_BUFFER_BIT; glDepthMask(GL_TRUE); glClearDepthf(z); }
    if ((flags & 4) && g_bound_depth && g_has_packed_ds) { mask |= GL_STENCIL_BUFFER_BIT; glStencilMask(0xFF); glClearStencil((GLint)stencil); }
    if (!mask) { free(c); return; }
    glEnable(GL_SCISSOR_TEST);
    if (!count) { glScissor(g_gs.vp[0], g_gs.vp[1], g_gs.vp[2], g_gs.vp[3]); glClear(mask); }
    else for (uint32_t i = 0; i < count; i++) {
        const int32_t *r = c->rects + 4 * i;                              /* D3DRECT x1 y1 x2 y2 */
        glScissor(sx_(r[0]), sy_(r[1]), sx_(r[2]) - sx_(r[0]), sy_(r[3]) - sy_(r[1]));
        glClear(mask);
    }
    glDisable(GL_SCISSOR_TEST);
    gs_reset();                                     /* colour, depth and stencil masks changed behind the cache */
    free(c);
}

/* ------------------------------------------------------------------ render target readback */
static void read_rgba(glres *g, uint8_t *dst) {
    glBindFramebuffer(GL_FRAMEBUFFER, g->fbo);
    g_bound_fbo = (GLuint)-1;
    glReadPixels(0, 0, (GLsizei)g->gw, (GLsizei)g->gh, GL_RGBA, GL_UNSIGNED_BYTE, dst);
}

static void readback_gl(void *arg);
void d3d8gl_readback(d3dres *s) {
    if (!g_on || s->format == FMT_D24S8 || s->format == FMT_D16) return;
    gl_acquire();
    batch_flush();
    gl_sync(readback_gl, s);
}
static void readback_gl(void *arg) {
    d3dres *s = arg;
    double t0 = gl_now();
    g_stat.readbacks++;
    glres *g = surface_target(s);
    static int told;
    if (told < 4) { told++; fprintf(stderr, "[gl] readback of a render target %ux%u format %u (lock from guest 0x%08X)\n",
                                    s->width, s->height, s->format, g_cur_func); }
    uint8_t *px = malloc((size_t)g->gw * g->gh * 4);
    read_rgba(g, px);
    uint8_t *dst = hle_ptr(s->mem[0][0]);
    for (uint32_t y = 0; y < g->h && y < s->height; y++) for (uint32_t x = 0; x < g->w && x < s->width; x++) {
        const uint8_t *p = px + ((size_t)(y * g->gh / g->h) * g->gw + x * g->gw / g->w) * 4;   /* nearest when scaled */
        if (s->format == FMT_R5G6B5) {
            uint16_t c = (uint16_t)((p[0] >> 3) << 11 | (p[1] >> 2) << 5 | p[2] >> 3);
            memcpy(dst + y * s->pitch[0] + x * 2, &c, 2);
        } else {
            uint8_t *d = dst + y * s->pitch[0] + x * 4;
            d[0] = p[2]; d[1] = p[1]; d[2] = p[0]; d[3] = p[3];
        }
    }
    free(px);
    g_stat.readback_s += gl_now() - t0;
}

/* ------------------------------------------------------------------ PNG (diagnostics) */
static void put32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }
static void png_chunk(FILE *f, const char *type, const uint8_t *data, uint32_t len) {
    uint8_t h[8]; put32(h, len); memcpy(h + 4, type, 4);
    fwrite(h, 1, 8, f); if (len) fwrite(data, 1, len, f);
    uLong crc = crc32(0, (const Bytef *)type, 4); crc = crc32(crc, data, len);
    uint8_t c[4]; put32(c, (uint32_t)crc); fwrite(c, 1, 4, f);
}
static void write_png(const char *path, const uint8_t *rgba, uint32_t w, uint32_t h) {
    size_t raw_n = (size_t)(w * 3 + 1) * h;
    uint8_t *raw = malloc(raw_n);
    for (uint32_t y = 0; y < h; y++) {
        raw[y * (w * 3 + 1)] = 0;
        for (uint32_t x = 0; x < w; x++) memcpy(raw + y * (w * 3 + 1) + 1 + x * 3, rgba + (y * w + x) * 4, 3);
    }
    uLongf zn = compressBound(raw_n); uint8_t *z = malloc(zn);
    compress2(z, &zn, raw, raw_n, 6);
    FILE *f = fopen(path, "wb");
    if (f) {
        static const uint8_t sig[8] = { 0x89, 'P', 'N', 'G', 13, 10, 26, 10 };
        fwrite(sig, 1, 8, f);
        uint8_t ihdr[13]; put32(ihdr, w); put32(ihdr + 4, h); ihdr[8] = 8; ihdr[9] = 2; ihdr[10] = ihdr[11] = ihdr[12] = 0;
        png_chunk(f, "IHDR", ihdr, 13); png_chunk(f, "IDAT", z, (uint32_t)zn); png_chunk(f, "IEND", NULL, 0);
        fclose(f);
        fprintf(stderr, "[gl] frame saved: %s\n", path);
    }
    free(raw); free(z);
}

static volatile int g_shot_request;
void d3d8gl_request_shot(void) { g_shot_request = 1; }   /* a key (F12): save the next frame */
static int shot_wanted(uint32_t frame) {
    if (g_shot_request) { g_shot_request = 0; return 1; }
    const char *v = getenv("PUNISHER_SHOT");
    if (!v) return 0;
    for (const char *p = v; *p; ) {
        char *e; unsigned long n = strtoul(p, &e, 10);
        if (e == p) break;
        if (n == frame) return 1;
        p = *e ? e + 1 : e;
    }
    return 0;
}

/* ------------------------------------------------------------------ Present */
static GLuint g_blit_prog;
static void blit_to_window(glres *bb) {
    if (!g_blit_prog) {
        static const char *vs = "attribute vec2 a_pos;\nvarying vec2 v_uv;\nvoid main() {\n"
            "    v_uv = vec2(a_pos.x * 0.5 + 0.5, 0.5 - a_pos.y * 0.5);\n    gl_Position = vec4(a_pos, 0.0, 1.0);\n}\n";
        static const char *fs = "precision mediump float;\nvarying vec2 v_uv;\nuniform sampler2D s;\n"
            "void main() { gl_FragColor = vec4(texture2D(s, v_uv).rgb, 1.0); }\n";
        static const char *const at[] = { "a_pos" };
        g_blit_prog = link_program(vs, fs, at, 1);
    }
    int ww, wh; SDL_GL_GetDrawableSize(g_win, &ww, &wh);
    glBindFramebuffer(GL_FRAMEBUFFER, 0); g_bound_fbo = (GLuint)-1;
    glDisable(GL_DEPTH_TEST); glDisable(GL_BLEND); glDisable(GL_CULL_FACE); glDisable(GL_STENCIL_TEST); glDisable(GL_SCISSOR_TEST);
    glColorMask(1, 1, 1, 1);
    glClearColor(0, 0, 0, 1); glViewport(0, 0, ww, wh); glClear(GL_COLOR_BUFFER_BIT);
    /* 4:3, centred */
    int vw = ww, vh = ww * (int)bb->h / (int)bb->w;
    if (vh > wh) { vh = wh; vw = wh * (int)bb->w / (int)bb->h; }
    glViewport((ww - vw) / 2, (wh - vh) / 2, vw, vh);
    g_view[0] = (ww - vw) / 2, g_view[1] = (wh - vh) / 2, g_view[2] = vw, g_view[3] = vh;
    glUseProgram(g_blit_prog);
    glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_2D, bb->tex);
    static const float quad[8] = { -1, -1, 1, -1, -1, 1, 1, 1 };
    for (int i = 1; i < A_COUNT; i++) glDisableVertexAttribArray((GLuint)i);
    glEnableVertexAttribArray(0);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, quad);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    SDL_GL_SwapWindow(g_win);
    gs_reset();
}

/* Window events: only on the thread that created the window (input.c reads them from Present and PeekMessage). */
int d3d8gl_window_events_ok(void) { return g_win && pthread_equal(g_win_thread, pthread_self()); }
int d3d8gl_window_to_game(int wx, int wy, int *gx, int *gy) {
    if (!g_win || g_view[2] <= 0 || g_view[3] <= 0) return 0;
    int ww, wh, dw, dh;
    SDL_GetWindowSize(g_win, &ww, &wh); SDL_GL_GetDrawableSize(g_win, &dw, &dh);
    if (ww <= 0 || wh <= 0) return 0;
    double px = (double)wx * dw / ww, py = (double)wy * dh / wh;
    int x = (int)((px - g_view[0]) * g_bb_w / g_view[2]), y = (int)((py - g_view[1]) * g_bb_h / g_view[3]);
    *gx = x < 0 ? 0 : x >= (int)g_bb_w ? (int)g_bb_w - 1 : x;
    *gy = y < 0 ? 0 : y >= (int)g_bb_h ? (int)g_bb_h - 1 : y;
    return 1;
}

typedef struct { uint32_t backbuffer, frame; int shot; } presentpkt;
static void present_gl(void *arg) {
    presentpkt *p = arg;
    d3dres *bbr = d3d8_res(p->backbuffer);
    if (bbr) {
        glres *bb = surface_target(bbr);
        if (p->shot) {
            const char *dir = getenv("PUNISHER_SHOT_DIR"); if (!dir) dir = "shots";
            mkdir(dir, 0755);
            uint8_t *px = malloc((size_t)bb->gw * bb->gh * 4);
            read_rgba(bb, px);
            char path[512]; snprintf(path, sizeof path, "%s/frame_%05u.png", dir, p->frame);
            write_png(path, px, bb->gw, bb->gh);
            free(px);
        }
        double t0 = gl_now();
        if (g_win) blit_to_window(bb);
        else glFlush();
        g_stat.swap_gl_s += gl_now() - t0;
    }
    free(p);
    if (g_threaded) { pthread_mutex_lock(&g_q_mx); g_q_frames--; pthread_cond_broadcast(&g_q_done_cv); pthread_mutex_unlock(&g_q_mx); }
}
void d3d8gl_present(void) {
    if (!g_on) return;
    gl_acquire();
    double t0 = gl_now();
    batch_flush();
    if (!d3d8_res(DEV->backbuffer)) return;
    bc_evict();
    presentpkt *p = malloc(sizeof *p);
    p->backbuffer = DEV->backbuffer; p->frame = DEV->frames; p->shot = shot_wanted(DEV->frames);
    if (g_threaded) { pthread_mutex_lock(&g_q_mx); g_q_frames++; pthread_mutex_unlock(&g_q_mx); }
    gl_async(present_gl, p);
    if (g_threaded) {                                   /* at most one frame ahead of the GL thread */
        pthread_mutex_lock(&g_q_mx);
        while (g_q_frames > 1) pthread_cond_wait(&g_q_done_cv, &g_q_mx);
        pthread_mutex_unlock(&g_q_mx);
    }
    if (g_win) punisher_input_pump();
    g_stat.swap_s += gl_now() - t0;
    if (DEV->frames % 300 == 0 && g_skipped_vs)
        fprintf(stderr, "[gl] draws with a vertex shader skipped so far: %llu\n", (unsigned long long)g_skipped_vs);
}

/* Renderer counters since the last call, for the Present log line (then reset). */
void d3d8gl_stats(char *buf, size_t n, uint32_t frames) {
    double f = frames ? (double)frames : 1.0;
    snprintf(buf, n, "per frame: GL draws %.0f (%.0f batched: %.0f vertices, %.0f matrices), draw %.1f ms (GL draw calls %.1f), present %.1f ms, "
             "texture uploads %.1f (%.0f KB, %.1f ms), context releases %.1f (kept %.0f), readbacks %.2f (%.1f ms), shaders compiled %llu (%.0f ms, %llu from disk)",
             g_stat.gldraws / f, g_stat.batched / f, g_stat.bverts / f, g_stat.bmats / f, g_stat.draw_s * 1e3 / f, g_stat.gldraw_s * 1e3 / f, g_stat.swap_s * 1e3 / f, g_stat.uploads / f,
             g_stat.upload_bytes / 1024.0 / f, g_stat.upload_s * 1e3 / f, g_stat.releases / f, g_stat.kept / f,
             g_stat.readbacks / f, g_stat.readback_s * 1e3 / f, (unsigned long long)g_stat.compiles,
             g_stat.compile_s * 1e3, (unsigned long long)g_stat.progloads);
    if (g_threaded) {
        size_t l = strlen(buf);
        snprintf(buf + l, n - l, "\n        GL thread: busy %.1f ms, swap %.1f ms (the game's thread: draw and present above); "
                 "draws not batched %.1f, waits for the GL thread %.1f",
                 g_stat.busy_gl_s * 1e3 / f, g_stat.swap_gl_s * 1e3 / f, g_stat.direct / f, g_stat.syncs / f);
    }
    if (g_bcache > 0) {
        size_t l = strlen(buf);
        snprintf(buf + l, n - l, "\n        batch cache: %.0f draws from cached batches, %.0f batches stored (%.0f KB), %.1f fallbacks",
                 g_stat.bhits / f, g_stat.bstores / f, g_stat.bstore_bytes / 1024.0 / f, g_stat.bfallbacks / f);
    }
    if (g_drawtime > 0) {
        size_t l = strlen(buf);
        snprintf(buf + l, n - l, "\n        draw time: state compare %.1f ms, index walk %.1f, vertex copy %.1f, batch draw setup %.1f "
                 "(GL setup %.1f, cache store %.1f, glFlush %.1f)",
                 g_stat.t_sig * 1e3 / f, g_stat.t_tri * 1e3 / f, g_stat.t_copy * 1e3 / f, g_stat.t_flush * 1e3 / f,
                 g_stat.t_setup * 1e3 / f, g_stat.t_store * 1e3 / f, g_stat.t_glflush * 1e3 / f);
        l = strlen(buf);
        l += (size_t)snprintf(buf + l, n - l, "\n        batches ended by a change of:");
        for (int i = 0; i < 21 && l < n; i++)
            if (g_stat.why[i]) l += (size_t)snprintf(buf + l, n - l, " %s %.1f,", g_why_names[i], g_stat.why[i] / f);
        for (int i = 0; i < 256 && l < n; i++)
            if (g_stat.why_rs[i] >= frames) l += (size_t)snprintf(buf + l, n - l, " rs%d %.1f,", i, g_stat.why_rs[i] / f);
        for (int i = 0; i < 32 && l < n; i++)
            if (g_stat.why_tss[i] >= frames) l += (size_t)snprintf(buf + l, n - l, " tss%d %.1f,", i, g_stat.why_tss[i] / f);
    }
    memset(&g_stat, 0, sizeof g_stat);
}

/* ------------------------------------------------------------------ vertex shaders (only recorded for now) */
void d3d8gl_vertex_shader(uint32_t handle, uint32_t decl, uint32_t func) { (void)handle; (void)decl; (void)func; }

/* ------------------------------------------------------------------ resources */
static void res_free_gl(void *arg) {
    glres *g = arg;
    if (g->fbo) glDeleteFramebuffers(1, &g->fbo);
    if (g->depth_rb) glDeleteRenderbuffers(1, &g->depth_rb);
    if (g->tex) glDeleteTextures(1, &g->tex);
    if (g->fbo == g_bound_fbo) g_bound_fbo = (GLuint)-1;
    free(g);
}
void d3d8gl_res_free(d3dres *r) {
    glres *g = r->gl;
    if (!g) return;
    r->gl = NULL;
    if (!g_on) { free(g); return; }
    gl_acquire();
    g->tex = r->parent ? 0 : g->tex;                 /* a texture level's surface shares its texture's */
    gl_sync(res_free_gl, g);
}

/* ------------------------------------------------------------------ startup */
int d3d8gl_init(uint32_t w, uint32_t h) {
    if (g_on) return 0;
    if (getenv("PUNISHER_NOGL")) { fprintf(stderr, "[gl] renderer off (PUNISHER_NOGL)\n"); return -1; }
    const char *drv = getenv("SDL_VIDEODRIVER");
    g_headless = drv && !strcmp(drv, "dummy");
    if ((g_headless ? ctx_egl_surfaceless() : ctx_sdl_window(w, h)) != 0) { fprintf(stderr, "[gl] no context: renderer off\n"); return -1; }
    const char *ext = (const char *)glGetString(GL_EXTENSIONS);
    g_has_packed_ds = ext && strstr(ext, "GL_OES_packed_depth_stencil") != NULL;
    g_has_uint_idx = ext && strstr(ext, "GL_OES_element_index_uint") != NULL;
    fprintf(stderr, "[gl] %s: %s, %s%s%s\n", g_headless ? "surfaceless EGL" : "SDL window", glGetString(GL_RENDERER),
            glGetString(GL_VERSION), g_has_packed_ds ? ", depth+stencil" : "", g_has_uint_idx ? ", 32-bit indices" : "");
    /* the batch palette takes the vertex uniform space the fixed-function uniforms leave (about 90 vectors: lights,
     * material, matrices; 128 kept for them) */
    GLint vecs = 0;
    glGetIntegerv(GL_MAX_VERTEX_UNIFORM_VECTORS, &vecs);
    g_pal_max = vecs > 128 + 3 * 8 ? (uint32_t)(vecs - 128) / 3 : 8;
    progbin_init();
    if (g_pal_max > PAL_MAX) g_pal_max = PAL_MAX;
    ubo_init();
    fprintf(stderr, "[gl] %d vertex uniform vectors: batch palette of %u matrices%s\n", vecs, g_pal_max,
            g_ubo ? " in a uniform buffer" : "");
    glGenTextures(1, &g_white_tex);
    glBindTexture(GL_TEXTURE_2D, g_white_tex);
    static const uint8_t black[4] = { 0, 0, 0, 255 };
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, black);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    g_bb_w = w; g_bb_h = h;
    const char *sc = getenv("PUNISHER_SCALE");
    if (sc && atoi(sc) >= 25 && atoi(sc) < 100) {
        g_scale = (float)atoi(sc) / 100.0f;
        fprintf(stderr, "[gl] full-screen targets at %d%%: %ux%u\n", atoi(sc), sdim(w), sdim(h));
    }
    gs_reset();
    memcpy(&g_rdev, &g_d3d8dev, sizeof g_rdev);
    /* on by default on a console (KMSDRM) and without a window; in a desktop window (X11, Wayland: event pumping and
     * swaps from two threads) only with PUNISHER_GLTHREAD=1 */
    const char *gt = getenv("PUNISHER_GLTHREAD"), *vd = g_win ? SDL_GetCurrentVideoDriver() : NULL;
    if (gt ? atoi(gt) != 0 : !g_win || (vd && !strcmp(vd, "KMSDRM"))) {
        gl_make_current(0);                         /* the GL thread takes the context */
        g_threaded = 1;
        if (pthread_create(&g_gl_thread, NULL, gl_thread_main, NULL) != 0) { g_threaded = 0; gl_make_current(1); }
    }
    fprintf(stderr, "[gl] GL calls on %s\n", g_threaded ? "a thread of their own" : "the game's threads");
    if (!g_threaded) {
        g_gl_owner = pthread_self(); g_gl_owned = 1;
        hle_release_hook = gl_release;
    }
    g_on = 1;
    return 0;
}

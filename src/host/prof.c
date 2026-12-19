/* Sampling profiler for the device (PUNISHER_PROF=<frames per report>, e.g. 600).
 *
 * A sampler thread looks at the thread that calls Present (the game's main thread) every millisecond (no
 * signals: they would cut the game's Sleeps short). Each sample is put in a bucket:
 *   - the lifted guest function running (g_cur_func), when the thread is in lifted code;
 *   - the import it is in (g_cur_import), when it is inside a shim: Direct3D calls, Bink, waits, Present with
 *     the vsync wait...;
 *   - "waiting for the machine" when another guest thread holds it (timer callbacks, sound threads).
 * Every <frames> Presents the busiest buckets of that window go to stderr. Wall clock, not CPU time: waits are
 * part of the frame time, and that is what this is for.
 *
 * PUNISHER_PROF_NATIVE=1 (with PUNISHER_PROF) also samples the host code: the sampler sends SIGPROF to the render
 * thread, whose handler notes the interrupted program counter and link register (for a leaf function, such as
 * memcpy, its caller). At each report the counts per address go to
 * prof_pcs.txt with the process's code mappings, for scripts/prof_symbols.py. The signals cut the game's Sleeps
 * short: a diagnostic mode only. */
#define _GNU_SOURCE
#include <signal.h>
#include <ucontext.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <pthread.h>
#include <unistd.h>

extern uint32_t g_cur_func;
extern const char *g_cur_import;
extern volatile unsigned long hle_mach_owner;
extern volatile int *hle_in_import_of_this_thread(void);
static volatile int *g_in_import;   /* the render thread's flag */

enum { K_GUEST = 1, K_IMPORT, K_WAIT };
#define NB 8192
typedef struct { uintptr_t key; uint32_t kind, n; } bucket;
static bucket g_b[NB];
static uint32_t g_total, g_dropped;
static unsigned long g_self;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;

/* native samples: a ring the signal handler writes and the sampler thread reads */
#define NR 8192
static volatile uintptr_t g_ring[NR][2];     /* program counter, link register (the caller of a leaf) */
static volatile uint32_t g_ring_w;
static uint32_t g_ring_r;
static pthread_t g_render;
static int g_native;
typedef struct { uintptr_t pc, lr; uint32_t n; } pcbucket;
#define NPC 65536
static pcbucket g_pc[NPC];
static uint32_t g_pc_dropped;
static void on_prof(int sig, siginfo_t *si, void *ctx) {
    (void)sig; (void)si;
    ucontext_t *uc = ctx;
#if defined(__aarch64__)
    uintptr_t pc = (uintptr_t)uc->uc_mcontext.pc, lr = (uintptr_t)uc->uc_mcontext.regs[30];
#elif defined(__x86_64__)
#ifndef REG_RIP
#define REG_RIP 16                                   /* glibc's index (a GNU extension: the build's headers hide it) */
#endif
    uintptr_t pc = (uintptr_t)uc->uc_mcontext.gregs[REG_RIP], lr = 0;
#else
    uintptr_t pc = 0, lr = 0;
#endif
    uint32_t w = g_ring_w;
    g_ring[w % NR][0] = pc; g_ring[w % NR][1] = lr;
    __atomic_store_n(&g_ring_w, w + 1, __ATOMIC_RELEASE);
}
static void pc_drain(void) {                  /* sampler thread, with g_lock */
    uint32_t w = __atomic_load_n(&g_ring_w, __ATOMIC_ACQUIRE);
    if (w - g_ring_r > NR) g_ring_r = w - NR;
    for (; g_ring_r != w; g_ring_r++) {
        uintptr_t pc = g_ring[g_ring_r % NR][0], lr = g_ring[g_ring_r % NR][1];
        uint32_t h = (uint32_t)((pc ^ lr * 31) * 2654435761u) & (NPC - 1);
        int i;
        for (i = 0; i < 256; i++, h = (h + 1) & (NPC - 1)) {
            if (g_pc[h].n && g_pc[h].pc == pc && g_pc[h].lr == lr) { g_pc[h].n++; break; }
            if (!g_pc[h].n) { g_pc[h].pc = pc; g_pc[h].lr = lr; g_pc[h].n = 1; break; }
        }
        if (i == 256) g_pc_dropped++;
    }
}
static void pc_report(uint32_t frame) {
    static int first = 1;
    FILE *f = fopen("prof_pcs.txt", first ? "w" : "a");
    first = 0;
    if (!f) return;
    fprintf(f, "# frame %u (dropped %u)\n", frame, g_pc_dropped);
    FILE *m = fopen("/proc/self/maps", "r");          /* the code mappings, to tell the libraries apart */
    char line[512];
    while (m && fgets(line, sizeof line, m)) if (strstr(line, " r-xp ")) fprintf(f, "map %s", line);
    if (m) fclose(m);
    for (uint32_t i = 0; i < NPC; i++) if (g_pc[i].n) fprintf(f, "%lx %lx %u\n", (unsigned long)g_pc[i].pc, (unsigned long)g_pc[i].lr, g_pc[i].n);
    fclose(f);
    memset(g_pc, 0, sizeof g_pc); g_pc_dropped = 0;
}

static void add(uint32_t kind, uintptr_t key) {
    uint32_t h = (uint32_t)((key * 2654435761u) ^ kind) & (NB - 1);
    for (int i = 0; i < 64; i++, h = (h + 1) & (NB - 1)) {
        if (g_b[h].kind == kind && g_b[h].key == key) { g_b[h].n++; return; }
        if (!g_b[h].kind) { g_b[h].key = key; g_b[h].kind = kind; g_b[h].n = 1; return; }
    }
    g_dropped++;
}

static void *sampler(void *arg) {
    (void)arg;
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    for (;;) {
        t.tv_nsec += 1000000; if (t.tv_nsec >= 1000000000) { t.tv_nsec -= 1000000000; t.tv_sec++; }
        clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &t, NULL);
        if (g_native) { pthread_kill(g_render, SIGPROF); pthread_mutex_lock(&g_lock); pc_drain(); pthread_mutex_unlock(&g_lock); }
        unsigned long owner = hle_mach_owner; int in_imp = *g_in_import;
        uint32_t func = *(volatile uint32_t *)&g_cur_func; const char *imp = *(const char *volatile *)&g_cur_import;
        pthread_mutex_lock(&g_lock);
        g_total++;
        if (owner != g_self) add(K_WAIT, 0);
        else if (in_imp) add(K_IMPORT, (uintptr_t)imp);
        else add(K_GUEST, func);
        pthread_mutex_unlock(&g_lock);
    }
    return NULL;
}

/* rdtsc calls by lifted function (PUNISHER_PROF): __rdtsc counts here while the profiler runs */
int g_prof_rdtsc;
static bucket g_rd[NB];
static uint32_t g_rd_total;
void punisher_prof_rdtsc(void) {           /* under the machine: one guest thread at a time */
    uint32_t key = g_cur_func, h = (key * 2654435761u) & (NB - 1);
    g_rd_total++;
    for (int i = 0; i < 64; i++, h = (h + 1) & (NB - 1)) {
        if (g_rd[h].kind && g_rd[h].key == key) { g_rd[h].n++; return; }
        if (!g_rd[h].kind) { g_rd[h].key = key; g_rd[h].kind = K_GUEST; g_rd[h].n = 1; return; }
    }
}

static int cmp_n(const void *a, const void *b) { return (int)((const bucket *)b)->n - (int)((const bucket *)a)->n; }

static void report(uint32_t frame) {
    static bucket snap[NB];
    pthread_mutex_lock(&g_lock);
    memcpy(snap, g_b, sizeof snap); memset(g_b, 0, sizeof g_b);
    uint32_t total = g_total, dropped = g_dropped; g_total = g_dropped = 0;
    if (g_native) { pc_drain(); pc_report(frame); }
    pthread_mutex_unlock(&g_lock);
    if (!total) return;
    uint32_t sum[4] = { 0 };
    for (int i = 0; i < NB; i++) sum[snap[i].kind] += snap[i].n;
    qsort(snap, NB, sizeof *snap, cmp_n);
    fprintf(stderr, "[prof] up to frame %u: %u samples (1 ms): lifted code %.1f%%, imports %.1f%%, "
            "waiting for the machine %.1f%%%s\n", frame, total, 100.0 * sum[K_GUEST] / total,
            100.0 * sum[K_IMPORT] / total, 100.0 * sum[K_WAIT] / total, dropped ? " (some samples dropped)" : "");
    for (int i = 0; i < 30 && snap[i].n; i++) {
        double pc = 100.0 * snap[i].n / total;
        if (pc < 0.5) break;
        if (snap[i].kind == K_GUEST) fprintf(stderr, "[prof]   %5.1f%%  sub_%08X\n", pc, (uint32_t)snap[i].key);
        else if (snap[i].kind == K_IMPORT)
            fprintf(stderr, "[prof]   %5.1f%%  %s\n", pc, snap[i].key ? (const char *)snap[i].key : "(import)");
        else fprintf(stderr, "[prof]   %5.1f%%  (waiting for the machine)\n", pc);
    }
    if (g_rd_total) {                         /* written by any guest thread, read here: approximate */
        uint32_t rt = g_rd_total; g_rd_total = 0;
        memcpy(snap, g_rd, sizeof snap); memset(g_rd, 0, sizeof g_rd);
        qsort(snap, NB, sizeof *snap, cmp_n);
        fprintf(stderr, "[prof] rdtsc: %u calls (all threads)", rt);
        for (int i = 0; i < 8 && snap[i].n; i++) fprintf(stderr, ", sub_%08X %u", (uint32_t)snap[i].key, snap[i].n);
        fprintf(stderr, "\n");
    }
}

/* Called at every Present by the thread that renders. */
void punisher_prof_frame(uint32_t frame) {
    static int every = -1;
    if (every < 0) {
        const char *v = getenv("PUNISHER_PROF");
        every = v ? atoi(v) : 0;
        if (every <= 0) { every = 0; return; }
        g_self = (unsigned long)pthread_self();
        g_in_import = hle_in_import_of_this_thread();
        g_render = pthread_self();
        if (getenv("PUNISHER_PROF_NATIVE")) {
            struct sigaction sa; memset(&sa, 0, sizeof sa);
            sa.sa_sigaction = on_prof; sa.sa_flags = SA_SIGINFO | SA_RESTART;
            sigemptyset(&sa.sa_mask);
            g_native = sigaction(SIGPROF, &sa, NULL) == 0;
            fprintf(stderr, "[prof] native samples of the render thread in prof_pcs.txt\n");
        }
        pthread_t th;
        g_prof_rdtsc = 1;
        if (pthread_create(&th, NULL, sampler, NULL)) { perror("[prof] thread"); every = 0; return; }
        pthread_detach(th);
        fprintf(stderr, "[prof] sampling the render thread every 1 ms, report every %d frames\n", every);
    }
    if (every && frame % (uint32_t)every == 0) report(frame);
}

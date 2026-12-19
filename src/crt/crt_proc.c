/*
 * crt_proc.c - process, memory, per-thread data, time, random numbers, sorting.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "recomp_types.h"
#include "win32hle.h"
#include "crt_native.h"

#define PUN_PTLOCINFO 0x00679E3Cu   /* __ptlocinfo: _getptd()->ptlocinfo must match it for the "C" path */

/* ---- per-thread data (_tiddata, 0x8c bytes in MSVC 7.1) ----
 * The game creates no threads: one block. Fields used: +0x08 errno, +0x0c _doserrno, +0x14 rand seed,
 * +0x64 ptlocinfo. */
static uint32_t g_ptd;

static uint32_t ptd(void) {
    if (!g_ptd) {
        g_ptd = hle_va(hle_alloc(0x100));
        MEM32(g_ptd + 0x14) = 1;                            /* initial holdrand */
        MEM32(g_ptd + 0x64) = MEM32(PUN_PTLOCINFO);
    }
    return g_ptd;
}

void crt_getptd(void) { RET(ptd(), 0); }
void crt_errno(void)  { RET(ptd() + 0x08, 0); }

void crt_set_errno(int e) { MEM32(ptd() + 0x08) = (uint32_t)e; }

/* ---- atexit / exit ---- */
static uint32_t g_atexit[1024];
static int      g_atexit_n;

void crt_atexit(void) {
    uint32_t fn = A32(0);
    if (g_atexit_n >= (int)(sizeof g_atexit / sizeof g_atexit[0])) RET(0xFFFFFFFFu, 0);
    g_atexit[g_atexit_n++] = fn;
    RET(0, 0);
}

void crt_run_atexit(void) {
    while (g_atexit_n > 0) {
        uint32_t none[1] = { 0 };
        hle_call_guest(g_atexit[--g_atexit_n], 0, none);
    }
}

void crt_exit(void) {
    uint32_t code = A32(0);
    fprintf(stderr, "[punisher] exit(%u)\n", code);
    crt_run_atexit();
    crt_stdio_flush_all();
    exit((int)code);
}

/* ---- memory: win32hle's guest heap (zeroed blocks, in guest memory) ---- */
void crt_malloc(void) {
    uint32_t n = A32(0);
    void *p = hle_alloc(n ? n : 1);
    RETP(p, 0);
}

void crt_free(void) {
    void *p = APTR(0);
    if (p) hle_free(p);
    RET(0, 0);
}

void crt_calloc(void) {
    uint64_t n = (uint64_t)A32(0) * A32(1);
    if (n > 0xFFFFFFE0u) { crt_set_errno(12); RET(0, 0); }
    RETP(hle_alloc(n ? (uint32_t)n : 1), 0);
}

/* _aligned_offset_malloc(size, align, offset): the address + offset is aligned to align.
 * As in the MSVC CRT, the original block is saved at ((p & ~3) - 4): _aligned_free finds it there. */
static uint32_t aligned_alloc_va(uint32_t size, uint32_t align, uint32_t offset) {
    if (!align || (align & (align - 1)) || (offset && offset >= size)) { crt_set_errno(22); return 0; }
    if (align < 4) align = 4;
    uint32_t raw = hle_va(hle_alloc(size + align + 8));
    if (!raw) return 0;
    uint32_t p = ((raw + 8 + offset + align - 1) & ~(align - 1)) - offset;
    MEM32((p & ~3u) - 4) = raw;
    return p;
}
void crt_aligned_offset_malloc(void) { RET(aligned_alloc_va(A32(0), A32(1), A32(2)), 0); }
void crt_aligned_malloc(void) { RET(aligned_alloc_va(A32(0), A32(1), 0), 0); }
void crt_aligned_free(void) {
    uint32_t p = A32(0);
    if (p) hle_free(hle_ptr(MEM32((p & ~3u) - 4)));
    RET(0, 0);
}

/* ---- time and random numbers ---- */
void crt_strdate(void) {                                 /* (buf) -> "MM/DD/YY" */
    time_t t = time(NULL);
    struct tm tm;
    localtime_r(&t, &tm);
    char tmp[16];
    snprintf(tmp, sizeof tmp, "%02d/%02d/%02d", (tm.tm_mon + 1) % 100, tm.tm_mday % 100, tm.tm_year % 100);
    memcpy(APTR(0), tmp, 9);
    RET(A32(0), 0);
}

void crt_time(void) {
    uint32_t t = (uint32_t)time(NULL), out = A32(0);
    if (out) MEM32(out) = t;
    RET(t, 0);
}

/* MSVC rand: holdrand = holdrand * 214013 + 2531011; result (holdrand >> 16) & 0x7fff. */
void crt_rand(void) {
    uint32_t h = MEM32(ptd() + 0x14) * 214013u + 2531011u;
    MEM32(ptd() + 0x14) = h;
    RET((h >> 16) & 0x7FFFu, 0);
}

/* ---- qsort(base, num, width, cmp): cmp is cdecl guest code ---- */
static uint32_t q_cmp;

static int q_less(uint32_t a, uint32_t b) {
    uint32_t args[2] = { a, b };
    return (int32_t)hle_call_guest(q_cmp, 2, args) < 0;
}

static void q_swap(uint32_t a, uint32_t b, uint32_t w) {
    if (a == b) return;
    unsigned char *x = hle_ptr(a), *y = hle_ptr(b);
    for (uint32_t i = 0; i < w; i++) { unsigned char t = x[i]; x[i] = y[i]; y[i] = t; }
}

static void q_sort(uint32_t base, uint32_t n, uint32_t w) {
    while (n > 8) {                                         /* quicksort, middle element as pivot */
        uint32_t mid = base + (n / 2) * w, last = base + (n - 1) * w;
        q_swap(mid, last, w);
        uint32_t store = base;
        for (uint32_t p = base; p < last; p += w)
            if (q_less(p, last)) { q_swap(p, store, w); store += w; }
        q_swap(store, last, w);
        uint32_t left = (store - base) / w, right = n - left - 1;
        if (left < right) { q_sort(base, left, w); base = store + w; n = right; }
        else { q_sort(store + w, right, w); n = left; }
    }
    for (uint32_t i = 1; i < n; i++)                        /* insertion */
        for (uint32_t j = i; j > 0 && q_less(base + j * w, base + (j - 1) * w); j--)
            q_swap(base + j * w, base + (j - 1) * w, w);
}

void crt_qsort(void) {
    uint32_t base = A32(0), num = A32(1), width = A32(2), cmp = A32(3);
    uint32_t saved = q_cmp;
    q_cmp = cmp;
    if (num > 1 && width) q_sort(base, num, width);
    q_cmp = saved;
    RET(0, 0);
}

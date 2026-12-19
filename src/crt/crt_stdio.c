/*
 * crt_stdio.c - native stdio with the FILEs in guest memory in the MSVC 7.1 layout (docs/CRT.md).
 *
 * struct _iobuf { char *_ptr; int _cnt; char *_base; int _flag; int _file; int _charbuf; int _bufsiz;
 *                 char *_tmpfname; }  (32 bytes)
 * The buffer lives on the host: _cnt stays 0, so the inline getc/putc macros of the game and of the C++ library
 * always go through _filbuf/_flsbuf. _file is the host stream's index. stdin/stdout/stderr are _iob[0..2].
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "recomp_types.h"
#include "win32hle.h"
#include "crt_native.h"

#define PUN_IOB      0x00679970u
#define F_PTR(f)     MEM32((f) + 0x00)
#define F_CNT(f)     MEM32((f) + 0x04)
#define F_BASE(f)    MEM32((f) + 0x08)
#define F_FLAG(f)    MEM32((f) + 0x0C)
#define F_FILE(f)    MEM32((f) + 0x10)
#define _IOREAD 0x01u
#define _IOWRT  0x02u
#define _IOEOF  0x10u
#define _IOERR  0x20u
#define _IORW   0x80u
#define MAX_STREAMS 512

static FILE *g_host[MAX_STREAMS];
static int   g_trace = -1;

static int trace(void) {
    if (g_trace < 0) g_trace = getenv("PUNISHER_FILETRACE") != NULL;
    return g_trace;
}

void crt_stdio_init(void) {
    g_host[0] = stdin; g_host[1] = stdout; g_host[2] = stderr;
    for (uint32_t i = 0; i < 3; i++) {
        uint32_t f = PUN_IOB + 0x20u * i;
        memset(hle_ptr(f), 0, 0x20);
        F_FILE(f) = i;
        F_FLAG(f) = i == 0 ? _IOREAD : _IOWRT;
    }
}

static FILE *host_of(uint32_t f) {
    uint32_t i = f ? F_FILE(f) : 0xFFFFFFFFu;
    if (i >= MAX_STREAMS || !g_host[i]) hle_fatal("invalid FILE stream 0x%08X", f);
    return g_host[i];
}

void crt_stdio_flush_all(void) {
    for (int i = 0; i < MAX_STREAMS; i++) if (g_host[i]) fflush(g_host[i]);
}

/* MSVC mode -> C mode: keeps r w a + b, drops t c n S R T D. */
static void host_mode(const char *m, char *out) {
    int k = 0;
    for (; *m && k < 7; m++) if (strchr("rwa+b", *m)) out[k++] = *m;
    out[k] = 0;
}

void crt_fopen(void) {
    const char *path = ASTR(0), *mode = ASTR(1);
    char hm[8], host[1024];
    host_mode(mode, hm);
    int writing = strpbrk(hm, "wa+") != NULL;
    int ok = writing ? hle_host_path_for_write(path, host, sizeof host, strpbrk(hm, "a+") != NULL) >= 0
                     : hle_host_path(path, host, sizeof host);
    FILE *h = ok ? fopen(host, hm) : NULL;
    if (trace()) fprintf(stderr, "[crt] fopen(\"%s\", \"%s\") -> %s%s\n", path, mode, h ? host : "NULL",
                         h ? "" : " (not found)");
    if (!h) { crt_set_errno(2); RET(0, 0); }
    if (writing) hle_path_changed();
    int slot = 3;
    while (slot < MAX_STREAMS && g_host[slot]) slot++;
    if (slot == MAX_STREAMS) { fclose(h); crt_set_errno(24); RET(0, 0); }
    g_host[slot] = h;
    uint32_t f = hle_va(hle_alloc(0x20));
    F_FILE(f) = (uint32_t)slot;
    F_FLAG(f) = strchr(hm, '+') ? _IORW : (hm[0] == 'r' ? _IOREAD : _IOWRT);
    RET(f, 0);
}

void crt_fclose(void) {
    uint32_t f = A32(0);
    FILE *h = host_of(f);
    uint32_t slot = F_FILE(f);
    int rc = fclose(h);
    g_host[slot] = NULL;
    if (f < PUN_IOB || f >= PUN_IOB + 0x20u * 20) hle_free(hle_ptr(f));
    else F_FLAG(f) = 0;
    RET(rc ? 0xFFFFFFFFu : 0, 0);
}

void crt_fread(void) {
    uint32_t buf = A32(0), size = A32(1), count = A32(2), f = A32(3);
    if (!size || !count) RET(0, 0);
    size_t n = fread(hle_ptr(buf), size, count, host_of(f));
    if (n < count) F_FLAG(f) |= feof(host_of(f)) ? _IOEOF : _IOERR;
    RET((uint32_t)n, 0);
}

void crt_fwrite(void) {
    uint32_t buf = A32(0), size = A32(1), count = A32(2), f = A32(3);
    if (!size || !count) RET(0, 0);
    size_t n = fwrite(hle_ptr(buf), size, count, host_of(f));
    if (n < count) F_FLAG(f) |= _IOERR;
    RET((uint32_t)n, 0);
}

static uint32_t do_fseek(uint32_t f, int32_t off, int whence) {
    if (whence < 0 || whence > 2) { crt_set_errno(22); return 0xFFFFFFFFu; }
    F_FLAG(f) &= ~_IOEOF;
    return fseek(host_of(f), off, whence) ? 0xFFFFFFFFu : 0;
}
void crt_fseek(void)        { RET(do_fseek(A32(0), (int32_t)A32(1), (int)A32(2)), 0); }
void crt_fseek_nolock(void) { RET(do_fseek(A32(0), (int32_t)A32(1), (int)A32(2)), 0); }

void crt_ftell(void) { RET((uint32_t)(int32_t)ftell(host_of(A32(0))), 0); }

void crt_fflush(void) {
    uint32_t f = A32(0);
    if (!f) crt_stdio_flush_all(); else fflush(host_of(f));
    RET(0, 0);
}

/* _flsbuf(ch, stream): called by the putc macro when _cnt goes below zero. */
void crt_flsbuf(void) {
    int c = (int)(A32(0) & 0xFF);
    uint32_t f = A32(1);
    F_CNT(f) = 0;
    RET(fputc(c, host_of(f)) == EOF ? 0xFFFFFFFFu : (uint32_t)c, 0);
}

/* FILE locks: the guest machine is serialized by win32hle, they are not needed. */
void crt_lock_file(void)   { RET(0, 0); }
void crt_unlock_file(void) { RET(0, 0); }

/* _filelength(fd): fd is the _file field, i.e. the host stream's index. */
void crt_filelength(void) {
    uint32_t fd = A32(0);
    struct stat st;
    if (fd >= MAX_STREAMS || !g_host[fd] || fstat(fileno(g_host[fd]), &st)) { crt_set_errno(9); RET(0xFFFFFFFFu, 0); }
    RET((uint32_t)st.st_size, 0);
}

void crt_remove(void) {
    char host[1024];
    if (!hle_host_path(ASTR(0), host, sizeof host) || remove(host)) { crt_set_errno(2); RET(0xFFFFFFFFu, 0); }
    hle_path_changed();
    RET(0, 0);
}

/* ---- printf family: guest arguments formatted by win32hle ---- */
#define FMT_MAX 65536
static char g_fmt[FMT_MAX];

static int fmt(const char *f, uint32_t args) { return hle_guest_format(g_fmt, sizeof g_fmt, f, args); }

void crt_sprintf(void)  { int n = fmt(ASTR(1), g_esp + 12); memcpy(ASTR(0), g_fmt, (size_t)n + 1); RET((uint32_t)n, 0); }
void crt_vsprintf(void) { int n = fmt(ASTR(1), A32(2));     memcpy(ASTR(0), g_fmt, (size_t)n + 1); RET((uint32_t)n, 0); }

/* MSVC _snprintf: if the text does not fit, writes count characters without a terminator and returns -1. */
static uint32_t bounded(uint32_t dst, uint32_t count, int n) {
    if ((uint32_t)n < count) { memcpy(hle_ptr(dst), g_fmt, (size_t)n + 1); return (uint32_t)n; }
    memcpy(hle_ptr(dst), g_fmt, count);
    return 0xFFFFFFFFu;
}
void crt_snprintf(void)  { RET(bounded(A32(0), A32(1), fmt(ASTR(2), g_esp + 16)), 0); }
void crt_vsnprintf(void) { RET(bounded(A32(0), A32(1), fmt(ASTR(2), A32(3))), 0); }

void crt_printf(void) { int n = fmt(ASTR(0), g_esp + 8); fwrite(g_fmt, 1, (size_t)n, stdout); RET((uint32_t)n, 0); }

/* _output(stream, format, va_list): used directly by the standard C++ library. */
void crt_output(void) {
    int n = fmt(ASTR(1), A32(2));
    fwrite(g_fmt, 1, (size_t)n, host_of(A32(0)));
    RET((uint32_t)n, 0);
}

/* ---- _findfirst/_findnext/_findclose on top of win32hle's FindFirstFileA/FindNextFileA/FindClose ----
 * struct _finddata_t (MSVC 7.1): attrib, time_create, time_access, time_write, size (4 bytes each),
 * name[260]. WIN32_FIND_DATAA: attributes at 0, times at 4/12/20, low size at 32, name at 44. */
static uint32_t ft_to_time(uint32_t fd, uint32_t off) {
    uint64_t ft = (uint64_t)MEM32(fd + off) | ((uint64_t)MEM32(fd + off + 4) << 32);
    return ft < 116444736000000000ull ? 0 : (uint32_t)((ft - 116444736000000000ull) / 10000000ull);
}

static void to_finddata(uint32_t w, uint32_t out) {
    MEM32(out + 0)  = MEM32(w + 0);
    MEM32(out + 4)  = ft_to_time(w, 4);
    MEM32(out + 8)  = ft_to_time(w, 12);
    MEM32(out + 12) = ft_to_time(w, 20);
    MEM32(out + 16) = MEM32(w + 32);
    memcpy(hle_ptr(out + 20), hle_ptr(w + 44), 260);
}

static uint32_t call_shim(const char *name, int n, uint32_t *args) {
    uint32_t va = hle_resolve(name);
    if (!va) hle_fatal("shim %s missing", name);
    return hle_call_guest(va, n, args);
}

void crt_findfirst(void) {
    uint32_t spec = A32(0), out = A32(1);
    uint32_t mark = hle_scratch_mark(), w = hle_scratch(320);
    uint32_t args[2] = { spec, w };
    uint32_t h = call_shim("FindFirstFileA", 2, args);
    if (h == 0xFFFFFFFFu) { hle_scratch_release(mark); crt_set_errno(2); RET(0xFFFFFFFFu, 0); }
    to_finddata(w, out);
    hle_scratch_release(mark);
    RET(h, 0);
}

void crt_findnext(void) {
    uint32_t h = A32(0), out = A32(1);
    uint32_t mark = hle_scratch_mark(), w = hle_scratch(320);
    uint32_t args[2] = { h, w };
    uint32_t ok = call_shim("FindNextFileA", 2, args);
    if (ok) to_finddata(w, out);
    hle_scratch_release(mark);
    if (!ok) { crt_set_errno(2); RET(0xFFFFFFFFu, 0); }
    RET(0, 0);
}

void crt_findclose(void) {
    uint32_t args[1] = { A32(0) };
    RET(call_shim("FindClose", 1, args) ? 0 : 0xFFFFFFFFu, 0);
}

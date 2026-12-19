/*
 * msacm32.c - Audio Compression Manager with a single codec: Microsoft ADPCM (WAVE_FORMAT_ADPCM, 0x0002).
 *
 * All the game's sounds are 4-bit MS-ADPCM (mono 22050 Hz effects and voices in audio.vpp/voice.vpp, stereo
 * 44100 Hz music in music.vpp); the game converts them to 16-bit PCM with acmStream* before writing them into
 * DirectSound buffers. Here is a driver ("MS-ADPCM") that decodes that format, plus an identical PCM -> PCM
 * copy. Streams convert whole blocks; with ACM_STREAMCONVERTF_END also the last partial
 * block. With PUNISHER_ACMTRACE=1 every call is printed.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "recomp_types.h"
#include "win32hle.h"
#include "shims.h"

#define MMSYSERR_NOERROR     0u
#define MMSYSERR_INVALHANDLE 5u
#define MMSYSERR_NOMEM       7u
#define MMSYSERR_INVALFLAG   10u
#define MMSYSERR_INVALPARAM  11u
#define ACMERR_NOTPOSSIBLE   512u

#define WAVE_FORMAT_PCM      1u
#define WAVE_FORMAT_ADPCM    2u

#define HADID   0x4D530001u                     /* the driver (identifier) */
#define HAD     0x4D530002u                     /* the open driver */
#define HAS0    0x4D531000u                     /* first stream handle */
#define MAX_STREAMS 64

#define ACM_STREAMOPENF_QUERY        0x1u
#define ACM_STREAMSIZEF_DESTINATION  0x1u
#define ACM_STREAMCONVERTF_END       0x20u
#define STATUSF_DONE                 0x00010000u
#define STATUSF_PREPARED             0x00020000u

static int g_trace = -1;
#define TRACE(...) do { if (g_trace < 0) { const char *e = getenv("PUNISHER_ACMTRACE"); g_trace = e && *e && *e != '0'; } \
                        if (g_trace) fprintf(stderr, "[msacm32] " __VA_ARGS__); } while (0)

typedef struct {
    int used, adpcm;                            /* adpcm = 0: PCM copy */
    int channels, block_align, spb;             /* MS-ADPCM: bytes per block, samples per block */
    int16_t coef[32][2];
    int ncoef;
} acm_stream;
static acm_stream g_acm[MAX_STREAMS];

static acm_stream *stream_of(uint32_t has) {
    uint32_t i = has - HAS0;
    return i < MAX_STREAMS && g_acm[i].used ? &g_acm[i] : NULL;
}

/* ---- MS-ADPCM ---- */
static const int k_adapt[16] = { 230, 230, 230, 230, 307, 409, 512, 614, 768, 614, 512, 409, 307, 230, 230, 230 };
static const int16_t k_coef[7][2] = { { 256, 0 }, { 512, -256 }, { 0, 0 }, { 192, 64 }, { 240, 0 }, { 460, -208 }, { 392, -232 } };

static inline int16_t clamp16(int v) { return (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v); }

/* One block (possibly partial: `bytes` < block_align) into `out`; returns the frames written. */
static int adpcm_block(const acm_stream *s, const uint8_t *in, int bytes, int16_t *out) {
    int ch = s->channels, hdr = 7 * ch;
    if (bytes < hdr) return 0;
    int pred[2], delta[2], s1[2], s2[2];
    for (int c = 0; c < ch; c++) {
        int p = in[c];
        if (p >= s->ncoef) p = 0;
        pred[c] = p;
        delta[c] = (int16_t)(in[ch + 2 * c] | in[ch + 2 * c + 1] << 8);
        s1[c] = (int16_t)(in[3 * ch + 2 * c] | in[3 * ch + 2 * c + 1] << 8);
        s2[c] = (int16_t)(in[5 * ch + 2 * c] | in[5 * ch + 2 * c + 1] << 8);
    }
    int frames = 2 + (bytes - hdr) * 2 / ch;
    if (frames > s->spb) frames = s->spb;
    for (int c = 0; c < ch; c++) out[c] = (int16_t)s2[c], out[ch + c] = (int16_t)s1[c];
    const uint8_t *p = in + hdr;
    int n = 0;                                  /* nibbles read, high one first */
    for (int f = 2; f < frames; f++)
        for (int c = 0; c < ch; c++, n++) {
            int nib = (n & 1) ? p[n >> 1] & 15 : p[n >> 1] >> 4;
            int sn = nib >= 8 ? nib - 16 : nib;
            int v = (s1[c] * s->coef[pred[c]][0] + s2[c] * s->coef[pred[c]][1]) >> 8;
            v = clamp16(v + sn * delta[c]);
            s2[c] = s1[c], s1[c] = v;
            delta[c] = (k_adapt[nib] * delta[c]) >> 8;
            if (delta[c] < 16) delta[c] = 16;
            out[f * ch + c] = (int16_t)v;
        }
    return frames;
}

/* ---- driver ---- */
static void a_acmGetVersion(void) { RET(0x04000000u, 0); }                       /* 4.0 */
static void a_acmMetrics(void) {                                                  /* (hao, metric, pMetric) */
    uint32_t m = A32(1), v = 0;
    switch (m) {
    case 1: case 2: v = 1; break;               /* ACM_METRIC_COUNT_DRIVERS, _CODECS */
    case 50: v = 50; break;                     /* ACM_METRIC_MAX_SIZE_FORMAT: WAVEFORMATEX MS-ADPCM */
    case 51: v = 0; break;                      /* _MAX_SIZE_FILTER */
    case 100: v = 1; break;                     /* ACM_METRIC_DRIVER_SUPPORT (hadid): SUPPORTF_CODEC */
    case 101: v = 1; break;                     /* ACM_METRIC_DRIVER_PRIORITY */
    default: v = 0; break;
    }
    TRACE("acmMetrics(%u) = %u\n", m, v);
    if (A32(2)) MEM32(A32(2)) = v;
    RET(MMSYSERR_NOERROR, 3);
}
static void a_acmDriverEnum(void) {                                               /* (callback, inst, flags) */
    TRACE("acmDriverEnum\n");
    if (A32(0)) {
        uint32_t a[3] = { HADID, A32(1), 1u /* ACMDRIVERDETAILS_SUPPORTF_CODEC */ };
        hle_call_guest(A32(0), 3, a);
    }
    RET(MMSYSERR_NOERROR, 3);
}
static void put_str(uint32_t va, const char *s, uint32_t max) {
    uint32_t i = 0;
    for (; s[i] && i + 1 < max; i++) MEM8(va + i) = (uint8_t)s[i];
    MEM8(va + i) = 0;
}
static void a_acmDriverDetailsA(void) {                                           /* (hadid, &details, flags) */
    uint32_t d = A32(1);
    TRACE("acmDriverDetailsA(%08X)\n", A32(0));
    if (A32(0) != HADID && A32(0) != HAD) RET(MMSYSERR_INVALHANDLE, 3);
    if (!d) RET(MMSYSERR_INVALPARAM, 3);
    uint32_t cb = MEM32(d);
    uint8_t tmp[920];
    memset(tmp, 0, sizeof tmp);
    *(uint32_t *)(tmp + 0) = cb < sizeof tmp ? cb : (uint32_t)sizeof tmp;
    memcpy(tmp + 4, "audc", 4);
    *(uint16_t *)(tmp + 12) = 1, *(uint16_t *)(tmp + 14) = 33;              /* Microsoft, MSADPCM */
    *(uint32_t *)(tmp + 16) = 0x04000000u, *(uint32_t *)(tmp + 20) = 0x04000000u;
    *(uint32_t *)(tmp + 24) = 1u;                                            /* SUPPORTF_CODEC */
    *(uint32_t *)(tmp + 28) = 2u;                                            /* PCM, ADPCM */
    for (uint32_t i = 0; i < cb && i < sizeof tmp; i++) MEM8(d + i) = tmp[i];
    if (cb >= 72) put_str(d + 40, "MS-ADPCM", 32);
    if (cb >= 200) put_str(d + 72, "Microsoft ADPCM CODEC", 128);
    RET(MMSYSERR_NOERROR, 3);
}
static void a_acmDriverOpen(void) {                                               /* (&had, hadid, flags) */
    TRACE("acmDriverOpen(%08X)\n", A32(1));
    if (A32(1) != HADID) RET(MMSYSERR_INVALHANDLE, 3);
    if (A32(0)) MEM32(A32(0)) = HAD;
    RET(MMSYSERR_NOERROR, 3);
}
static void a_acmDriverClose(void)   { RET(A32(0) == HAD ? MMSYSERR_NOERROR : MMSYSERR_INVALHANDLE, 2); }
static void a_acmDriverPriority(void){ RET(MMSYSERR_NOERROR, 3); }

/* ---- stream ---- */
static void a_acmStreamOpen(void) {                       /* (phas, had, pwfxSrc, pwfxDst, pwfltr, cb, inst, fdwOpen) */
    uint32_t src = A32(2), dst = A32(3), fl = A32(7);
    if (A32(0)) MEM32(A32(0)) = 0;
    if (!src || !dst) RET(MMSYSERR_INVALPARAM, 8);
    unsigned stag = MEM16(src), sch = MEM16(src + 2), sbits = MEM16(src + 14), salign = MEM16(src + 12);
    unsigned dtag = MEM16(dst), dch = MEM16(dst + 2), dbits = MEM16(dst + 14);
    uint32_t srate = MEM32(src + 4), drate = MEM32(dst + 4);
    TRACE("acmStreamOpen(%04X %u Hz %u ch %u bit -> %04X %u Hz %u ch %u bit, flags %X)\n",
          stag, srate, sch, sbits, dtag, drate, dch, dbits, fl);
    acm_stream s;
    memset(&s, 0, sizeof s);
    int ok = dtag == WAVE_FORMAT_PCM && dbits == 16 && dch == sch && drate == srate && (sch == 1 || sch == 2);
    if (ok && stag == WAVE_FORMAT_ADPCM) {
        s.adpcm = 1, s.channels = (int)sch, s.block_align = (int)salign;
        unsigned cbsize = MEM16(src + 16);
        s.spb = cbsize >= 4 ? MEM16(src + 18) : 0;
        s.ncoef = cbsize >= 4 ? MEM16(src + 20) : 0;
        if (s.ncoef > 32 || cbsize < 4 + 4u * (unsigned)s.ncoef) s.ncoef = 0;
        for (int i = 0; i < s.ncoef; i++)
            s.coef[i][0] = (int16_t)MEM16(src + 22 + 4 * i), s.coef[i][1] = (int16_t)MEM16(src + 24 + 4 * i);
        if (!s.ncoef) { s.ncoef = 7; memcpy(s.coef, k_coef, sizeof k_coef); }
        if (!s.spb) s.spb = (s.block_align - 7 * s.channels) * 2 / s.channels + 2;
        ok = s.block_align > 7 * s.channels && s.spb >= 2;
    } else if (ok && stag == WAVE_FORMAT_PCM && sbits == 16) {
        s.channels = (int)sch, s.block_align = 2 * (int)sch, s.spb = 1;
    } else ok = 0;
    if (!ok) {
        fprintf(stderr, "[msacm32] acmStreamOpen: %04X %u Hz %u ch %u bit -> %04X %u Hz %u ch %u bit not supported\n",
                stag, srate, sch, sbits, dtag, drate, dch, dbits);
        RET(ACMERR_NOTPOSSIBLE, 8);
    }
    if (fl & ACM_STREAMOPENF_QUERY) RET(MMSYSERR_NOERROR, 8);
    for (int i = 0; i < MAX_STREAMS; i++)
        if (!g_acm[i].used) {
            g_acm[i] = s, g_acm[i].used = 1;
            if (A32(0)) MEM32(A32(0)) = HAS0 + (uint32_t)i;
            RET(MMSYSERR_NOERROR, 8);
        }
    RET(MMSYSERR_NOMEM, 8);
}
static void a_acmStreamClose(void) {                       /* (has, flags) */
    acm_stream *s = stream_of(A32(0));
    if (!s) RET(MMSYSERR_INVALHANDLE, 2);
    s->used = 0;
    RET(MMSYSERR_NOERROR, 2);
}
static void a_acmStreamSize(void) {                        /* (has, cbInput, &cbOutput, flags) */
    acm_stream *s = stream_of(A32(0));
    uint32_t n = A32(1), out;
    if (!s) RET(MMSYSERR_INVALHANDLE, 4);
    uint32_t pcm_block = (uint32_t)(s->spb * s->channels * 2);
    if (A32(3) & ACM_STREAMSIZEF_DESTINATION)              /* source needed for n PCM bytes */
        out = n / pcm_block * (uint32_t)s->block_align;
    else                                                   /* PCM produced from n source bytes (partial block included) */
        out = (n + (uint32_t)s->block_align - 1) / (uint32_t)s->block_align * pcm_block;
    TRACE("acmStreamSize(%u, %s) = %u\n", n, (A32(3) & 1) ? "dst" : "src", out);
    if (A32(2)) MEM32(A32(2)) = out;
    RET(out || !n ? MMSYSERR_NOERROR : ACMERR_NOTPOSSIBLE, 4);
}
static void a_acmStreamPrepareHeader(void) {               /* (has, hdr, flags) */
    if (!stream_of(A32(0))) RET(MMSYSERR_INVALHANDLE, 3);
    if (!A32(1)) RET(MMSYSERR_INVALPARAM, 3);
    MEM32(A32(1) + 4) |= STATUSF_PREPARED;
    RET(MMSYSERR_NOERROR, 3);
}
static void a_acmStreamUnprepareHeader(void) {
    if (!stream_of(A32(0))) RET(MMSYSERR_INVALHANDLE, 3);
    if (!A32(1)) RET(MMSYSERR_INVALPARAM, 3);
    MEM32(A32(1) + 4) &= ~STATUSF_PREPARED;
    RET(MMSYSERR_NOERROR, 3);
}
static void a_acmStreamConvert(void) {                     /* (has, ACMSTREAMHEADER *, flags) */
    acm_stream *s = stream_of(A32(0));
    uint32_t h = A32(1), fl = A32(2);
    if (!s) RET(MMSYSERR_INVALHANDLE, 3);
    if (!h) RET(MMSYSERR_INVALPARAM, 3);
    uint32_t srcva = MEM32(h + 12), slen = MEM32(h + 16), dstva = MEM32(h + 28), dlen = MEM32(h + 32);
    uint32_t used = 0, made = 0;
    if (!s->adpcm) {
        uint32_t n = slen < dlen ? slen : dlen;
        n -= n % (uint32_t)s->block_align;
        memmove(hle_ptr(dstva), hle_ptr(srcva), n);
        used = made = n;
    } else {
        uint32_t ba = (uint32_t)s->block_align, pcm_block = (uint32_t)(s->spb * s->channels * 2);
        int16_t tmp[2 * 8192];
        while (used < slen) {
            uint32_t left = slen - used, bytes = left < ba ? left : ba;
            if (bytes < ba && !(fl & ACM_STREAMCONVERTF_END)) break;          /* partial block: next time */
            if (s->spb > 8192) break;
            int frames = adpcm_block(s, (const uint8_t *)hle_ptr(srcva + used), (int)bytes, tmp);
            uint32_t out = (uint32_t)frames * (uint32_t)s->channels * 2u;
            if (made + out > dlen || out > pcm_block) break;
            memcpy(hle_ptr(dstva + made), tmp, out);
            made += out, used += bytes;
            if (!frames) break;
        }
    }
    MEM32(h + 20) = used, MEM32(h + 36) = made;
    MEM32(h + 4) |= STATUSF_DONE;
    TRACE("acmStreamConvert(src %u, dst %u, flags %X) -> %u used, %u produced\n", slen, dlen, fl, used, made);
    RET(MMSYSERR_NOERROR, 3);
}

const win32hle_shim punisher_msacm32[] = {
    { "acmGetVersion", a_acmGetVersion }, { "acmMetrics", a_acmMetrics }, { "acmDriverEnum", a_acmDriverEnum },
    { "acmDriverDetailsA", a_acmDriverDetailsA }, { "acmDriverOpen", a_acmDriverOpen },
    { "acmDriverClose", a_acmDriverClose }, { "acmDriverPriority", a_acmDriverPriority },
    { "acmStreamOpen", a_acmStreamOpen }, { "acmStreamClose", a_acmStreamClose },
    { "acmStreamSize", a_acmStreamSize }, { "acmStreamPrepareHeader", a_acmStreamPrepareHeader },
    { "acmStreamUnprepareHeader", a_acmStreamUnprepareHeader }, { "acmStreamConvert", a_acmStreamConvert },
    { NULL, NULL }
};

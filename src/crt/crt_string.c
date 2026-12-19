/*
 * crt_string.c - strings, character classes and number conversions ("C" locale).
 * Pointers in and out are guest addresses.
 */
#include <ctype.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "recomp_types.h"
#include "win32hle.h"
#include "crt_native.h"

#define S(i) ASTR(i)

void crt_strstr(void)  { char *r = strstr(S(0), S(1));                      RETP(r, 0); }
void crt_strchr(void)  { char *r = strchr(S(0), (char)A32(1));              RETP(r, 0); }
void crt_strrchr(void) { char *r = strrchr(S(0), (char)A32(1));             RETP(r, 0); }
void crt_strncpy(void) { strncpy(S(0), S(1), A32(2));                       RET(A32(0), 0); }
void crt_strncat(void) { strncat(S(0), S(1), A32(2));                       RET(A32(0), 0); }
void crt_strncmp(void) { int r = strncmp(S(0), S(1), A32(2));              RET(r < 0 ? 0xFFFFFFFFu : r > 0 ? 1u : 0u, 0); }
void crt_stricmp(void) { RET((uint32_t)strcasecmp(S(0), S(1)), 0); }
void crt_strnicmp(void){ RET((uint32_t)strncasecmp(S(0), S(1), A32(2)), 0); }

/* MSVC character classes: they return the mask (_DIGIT 4, _SPACE 8), not just 0/1. */
static int ch(uint32_t c) { return (int)(int32_t)c; }
void crt_isdigit(void) { int c = ch(A32(0)); RET(c >= 0 && c < 256 && isdigit(c) ? 4 : 0, 0); }
void crt_isspace(void) { int c = ch(A32(0)); RET(c >= 0 && c < 256 && isspace(c) ? 8 : 0, 0); }
void crt_toupper(void) { int c = ch(A32(0)); RET((uint32_t)(c >= 'a' && c <= 'z' ? c - 32 : c), 0); }
void crt_tolower(void) { int c = ch(A32(0)); RET((uint32_t)(c >= 'A' && c <= 'Z' ? c + 32 : c), 0); }

/* Conversions. Functions returning a double put it in st(0). */
void crt_atoi(void) { RET((uint32_t)(int32_t)strtol(S(0), NULL, 10), 0); }
void crt_atol(void) { RET((uint32_t)(int32_t)strtol(S(0), NULL, 10), 0); }

void crt_strtol(void) {
    char *end = NULL;
    errno = 0;
    long v = strtol(S(0), &end, (int)A32(2));
    if (v > INT32_MAX) { v = INT32_MAX; errno = ERANGE; }
    if (v < INT32_MIN) { v = INT32_MIN; errno = ERANGE; }
    if (errno == ERANGE) crt_set_errno(34);
    if (A32(1)) MEM32(A32(1)) = hle_va(end);
    RET((uint32_t)(int32_t)v, 0);
}

void crt_atof(void) {
    fp_push_impl(g_st, &g_fp_top, strtod(S(0), NULL));
    RET(0, 0);
}

void crt_strtod(void) {
    char *end = NULL;
    double v = strtod(S(0), &end);
    if (A32(1)) MEM32(A32(1)) = hle_va(end);
    fp_push_impl(g_st, &g_fp_top, v);
    RET(0, 0);
}

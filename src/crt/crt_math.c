/*
 * crt_math.c - CRT math. The _CI functions work on the x87 stack (argument and result in st(0));
 * the cdecl ones take their doubles on the guest stack and return the result in st(0).
 */
#include <math.h>
#include <string.h>
#include "recomp_types.h"
#include "win32hle.h"
#include "crt_native.h"

static double arg_double(int slot) {           /* slot in 4-byte words after the return address */
    double d;
    memcpy(&d, hle_ptr(g_esp + 4u + 4u * (uint32_t)slot), 8);
    return d;
}

static void push(double v) { fp_push_impl(g_st, &g_fp_top, v); }

void crt_CIacos(void) { g_st[0] = acos(g_st[0]); RET(0, 0); }
void crt_CIasin(void) { g_st[0] = asin(g_st[0]); RET(0, 0); }

/* _CIpow? (guess, docs/CRT.md): base in st(1), exponent in st(0); pops the exponent, result in st(0). */
void crt_CIpow(void) {
    double y = fp_pop_impl(g_st, &g_fp_top);
    g_st[0] = pow(g_st[0], y);
    RET(0, 0);
}

void crt_ceil(void)  { push(ceil(arg_double(0)));                RET(0, 0); }
void crt_floor(void) { push(floor(arg_double(0)));               RET(0, 0); }
void crt_pow(void)   { push(pow(arg_double(0), arg_double(2)));  RET(0, 0); }

void crt_isnan(void) { double d = arg_double(0); RET(d != d ? 1 : 0, 0); }

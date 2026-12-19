/*
 * crt_helpers.c - MSVC 7.1 compiler helpers with non-standard conventions (docs/CRT.md).
 * Each one reproduces exactly the original's effects on the stack, the registers and the x87 stack.
 */
#include <math.h>
#include <stdint.h>
#include "recomp_types.h"
#include "win32hle.h"
#include "crt_native.h"

#define FS0 MEM32(g_fs_base)              /* fs:[0], head of the SEH chain */
#define PUN_EXCEPT_HANDLER3 0x005DE5B0u   /* _except_handler3 put in the frame by _SEH_prolog */

/* __security_check_cookie (fastcall, cookie in ecx): no check, just return. */
void crt_security_check_cookie(void) { g_esp += 4; }

/* __report_gsfailure? called only when a cookie is corrupt. */
void crt_report_gsfailure(void) { hle_fatal("__report_gsfailure: security cookie corrupt"); }

/* _ftol2: converts st(0) to a 64-bit integer truncating toward zero, pops it off the x87 stack, result in
 * edx:eax. Out-of-range values and NaN give 0x8000000000000000 like fistp. */
void crt_ftol2(void) {
    double x = fp_pop_impl(g_st, &g_fp_top);
    int64_t r;
    if (x != x || x >= 9223372036854775808.0 || x < -9223372036854775808.0) r = INT64_MIN;
    else r = (int64_t)x;                                  /* C conversion = truncation toward zero */
    g_edx = (uint32_t)((uint64_t)r >> 32);
    RET((uint32_t)r, 0);
}

/* _chkstk / _alloca_probe: eax = bytes to reserve. The caller's stack goes down by eax; ecx is preserved. */
void crt_chkstk(void) { g_esp = g_esp + 4u - g_eax; }

/* _allmul (stdcall, 4 arguments): 64-bit product in edx:eax. */
void crt_allmul(void) {
    uint64_t a = (uint64_t)A32(0) | ((uint64_t)A32(1) << 32);
    uint64_t b = (uint64_t)A32(2) | ((uint64_t)A32(3) << 32);
    uint64_t r = a * b;
    g_edx = (uint32_t)(r >> 32);
    RET((uint32_t)r, 4);
}

/* _SEH_prolog: called with [esp]=return, [esp+4]=scopetable, [esp+8]=size of the locals.
 * Builds the SEH frame like the original (0x5de55c):
 *   [ebp]=saved ebp  [ebp-4]=trylevel -1  [ebp-8]=scopetable  [ebp-0xc]=_except_handler3
 *   [ebp-0x10]=previous fs:[0]  [ebp-0x18]=esp after the pushes; fs:[0]=ebp-0x10; ebx, esi, edi below the locals. */
void crt_SEH_prolog(void) {
    uint32_t e = g_esp;
    uint32_t ret = MEM32(e), scope = MEM32(e + 4), locals = MEM32(e + 8);
    uint32_t ebp_new = e + 8;
    MEM32(e - 4) = PUN_EXCEPT_HANDLER3;
    MEM32(e - 8) = FS0;
    MEM32(e + 8) = g_ebp;                                  /* the caller's ebp in place of the size */
    uint32_t sp = e - 8 - locals;
    sp -= 4; MEM32(sp) = g_ebx;
    sp -= 4; MEM32(sp) = g_esi;
    sp -= 4; MEM32(sp) = g_edi;
    MEM32(ebp_new - 0x18) = sp;
    sp -= 4; MEM32(sp) = ret;                              /* return address moved to the top */
    MEM32(ebp_new - 4) = 0xFFFFFFFFu;
    MEM32(ebp_new - 8) = scope;
    FS0 = ebp_new - 0x10;
    g_ebp = ebp_new;
    g_eax = ebp_new - 0x10;
    g_esp = sp + 4;                                        /* ret */
}

/* _SEH_epilog: restores fs:[0], edi, esi, ebx, then leave; the return address stays in ecx as in the original. */
void crt_SEH_epilog(void) {
    uint32_t e = g_esp;
    uint32_t ret = MEM32(e);
    FS0 = MEM32(g_ebp - 0x10);
    g_edi = MEM32(e + 4);
    g_esi = MEM32(e + 8);
    g_ebx = MEM32(e + 12);
    uint32_t frame = g_ebp;
    g_ebp = MEM32(frame);
    g_ecx = ret;
    g_esp = frame + 4;                                     /* leave; push ecx; ret */
}

/* The game throws no C++ exceptions (no _CxxThrowException): if the handler is called, it is an error. */
void crt_CxxFrameHandler(void) { hle_fatal("__CxxFrameHandler called: unexpected exception"); }
void crt_purecall(void)        { hle_fatal("_purecall: call to a pure virtual function"); }

/* `eh vector constructor iterator` (stdcall 5): thiscall ctor on count elements of size bytes. */
void crt_ehvec_ctor(void) {
    uint32_t p = A32(0), size = A32(1), count = A32(2), ctor = A32(3);
    for (uint32_t i = 0; i < count; i++, p += size) {
        uint32_t none[1] = { 0 };
        g_ecx = p;
        hle_call_guest(ctor, 0, none);
    }
    RET(0, 5);
}

/* `eh vector destructor iterator` (stdcall 4): thiscall dtor in reverse order. */
void crt_ehvec_dtor(void) {
    uint32_t p = A32(0), size = A32(1), count = A32(2), dtor = A32(3);
    p += size * count;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t none[1] = { 0 };
        p -= size;
        g_ecx = p;
        hle_call_guest(dtor, 0, none);
    }
    RET(0, 4);
}

/* setjmp/longjmp need a runtime mechanism to unwind across lifted frames: to be done
 * when a real path uses them (docs/CRT.md). */
void crt_setjmp3(void) { hle_fatal("_setjmp3: not implemented yet (needs runtime support)"); }
void crt_longjmp(void) { hle_fatal("longjmp: not implemented yet (needs runtime support)"); }

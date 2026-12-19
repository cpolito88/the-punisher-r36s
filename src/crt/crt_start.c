/*
 * crt_start.c - native startup in place of WinMainCRTStartup (0x5dd508, encrypted in the retail exe).
 * Sequence (docs/CRT.md): the game's C++ initializers (__xc_a..__xc_z), WinMain, exit.
 */
#include <stdio.h>
#include <string.h>
#include "recomp_types.h"
#include "win32hle.h"
#include "crt_native.h"

#define PUN_WINMAIN   0x004DE940u
#define PUN_XC_A      0x0061E000u   /* C++ initializers */
#define PUN_XC_Z      0x0061E7B4u
#define PUN_CRT_LO    0x005DA314u   /* the original CRT's code: its initializers are not needed */
#define PUN_CRT_HI    0x005E9F60u
#define SW_SHOWDEFAULT 10u

uint32_t crt_start(const char *cmdline) {
    fprintf(stderr, "[punisher] native CRT: %zu/%zu functions implemented\n", crt_implemented(), crt_total());
    crt_stdio_init();

    unsigned run = 0, skipped = 0;
    for (uint32_t p = PUN_XC_A; p < PUN_XC_Z; p += 4) {
        uint32_t fn = MEM32(p);
        if (!fn) continue;
        if (fn >= PUN_CRT_LO && fn < PUN_CRT_HI) { skipped++; continue; }
        uint32_t none[1] = { 0 };
        hle_call_guest(fn, 0, none);
        run++;
    }
    fprintf(stderr, "[punisher] C++ initializers: %u run, %u of the CRT skipped\n", run, skipped);

    uint32_t mark = hle_scratch_mark();
    uint32_t cl = hle_scratch_copy(cmdline, (uint32_t)strlen(cmdline) + 1);
    uint32_t args[4] = { 0x00400000u, 0, cl, SW_SHOWDEFAULT };   /* hInstance = ImageBase */
    fprintf(stderr, "[punisher] WinMain(0x%08X, 0, \"%s\", %u)\n", args[0], cmdline, args[3]);
    uint32_t rc = hle_call_guest(PUN_WINMAIN, 4, args);
    hle_scratch_release(mark);
    fprintf(stderr, "[punisher] WinMain returned %u\n", rc);
    crt_run_atexit();
    crt_stdio_flush_all();
    return rc;
}

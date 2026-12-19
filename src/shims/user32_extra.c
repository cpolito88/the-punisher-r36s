/*
 * user32_extra.c - user32 functions pun.exe uses that win32hle lacks.
 */
#include <stdint.h>
#include <string.h>
#include <time.h>
#include "recomp_types.h"
#include "win32hle.h"
#include "shims.h"

#define SCREEN_W 1024u
#define SCREEN_H 768u

static void rect(uint32_t va, uint32_t l, uint32_t t, uint32_t r, uint32_t b) {
    MEM32(va) = l; MEM32(va + 4) = t; MEM32(va + 8) = r; MEM32(va + 12) = b;
}

/* GetMonitorInfoA(hMonitor, MONITORINFO*): cbSize, rcMonitor, rcWork, dwFlags. */
static void u_GetMonitorInfoA(void) {
    uint32_t mi = A32(1);
    if (!mi) RET(0, 2);
    rect(mi + 4, 0, 0, SCREEN_W, SCREEN_H);
    rect(mi + 20, 0, 0, SCREEN_W, SCREEN_H);
    MEM32(mi + 36) = 1;                                    /* MONITORINFOF_PRIMARY */
    RET(1, 2);
}

/* SystemParametersInfoA(action, uiParam, pvParam, fWinIni): work area, screen saver and accessibility
 * keys (games read and restore them); the rest answers TRUE with no effect. */
static void u_SystemParametersInfoA(void) {
    uint32_t action = A32(0), pv = A32(2);
    switch (action) {
    case 0x0030: if (pv) rect(pv, 0, 0, SCREEN_W, SCREEN_H); break;        /* SPI_GETWORKAREA */
    case 0x0010: if (pv) MEM32(pv) = 0; break;                             /* SPI_GETSCREENSAVEACTIVE */
    case 0x0032: case 0x0034: case 0x003A:                                 /* GETFILTERKEYS/TOGGLEKEYS/STICKYKEYS */
        if (pv) MEM32(pv + 4) = 0;
        break;
    default: break;
    }
    RET(1, 4);
}

static void u_GetMessageTime(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    RET((uint32_t)(ts.tv_sec * 1000u + ts.tv_nsec / 1000000u), 0);
}

static void u_SetKeyboardState(void) { RET(1, 1); }
static void u_UnregisterClassA(void) { RET(1, 2); }

const win32hle_shim punisher_user32_extra[] = {
    { "GetMonitorInfoA", u_GetMonitorInfoA },
    { "SystemParametersInfoA", u_SystemParametersInfoA },
    { "GetMessageTime", u_GetMessageTime },
    { "SetKeyboardState", u_SetKeyboardState },
    { "UnregisterClassA", u_UnregisterClassA },
    { NULL, NULL }
};

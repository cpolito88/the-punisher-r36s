/*
 * dinput8.c - DirectInput 8 (keyboard and mouse).
 *
 * State and buffered queues come from input.c (SDL events or PUNISHER_INPUT). PUNISHER_DITRACE=1 prints formats,
 * properties and the first accesses of each device.
 * Convention: stdcall methods, A32(0) = this; RET(value, arguments + 1).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "recomp_types.h"
#include "win32hle.h"
#include "shims.h"

#define DI_OK        0u
#define DIERR_NOTFOUND 0x80070002u
#define DIERR_INVALIDPARAM 0x80070057u
#define DEV_KEYBOARD 1u
#define DEV_MOUSE    2u
#define KIND(o)      MEM32((o) + 8)

static const uint8_t GUID_SysMouse[16]    = { 0x60,0x2B,0x1D,0x6F,0xA0,0xD5,0xCF,0x11,0xBF,0xC7,0x44,0x45,0x53,0x54,0x00,0x00 };
static const uint8_t GUID_SysKeyboard[16] = { 0x61,0x2B,0x1D,0x6F,0xA0,0xD5,0xCF,0x11,0xBF,0xC7,0x44,0x45,0x53,0x54,0x00,0x00 };

static uint32_t g_vt_di, g_vt_dev;   /* method names with a prefix: win32hle resolves them by name */

/* ---- generic stubs by argument count ---- */
#define OK_N(name, n) static void name(void) { RET(DI_OK, (n) + 1); }
OK_N(ok0, 0) OK_N(ok1, 1) OK_N(ok2, 2) OK_N(ok3, 3) OK_N(ok4, 4) OK_N(ok5, 5)

static void addref(void)  { RET(++MEM32(A32(0) + 4), 1); }
static void release(void) { uint32_t s = A32(0); RET(MEM32(s + 4) ? --MEM32(s + 4) : 0, 1); }

/* ---- IDirectInputDevice8A ---- */
static void dev_GetCapabilities(void) {                    /* (DIDEVCAPS*) */
    uint32_t c = A32(1), kind = KIND(A32(0));
    MEM32(c + 4) = 1;                                      /* DIDC_ATTACHED */
    MEM32(c + 8) = kind == DEV_KEYBOARD ? 0x0413u : 0x0112u; /* DI8DEVTYPE_KEYBOARD / DI8DEVTYPE_MOUSE */
    MEM32(c + 12) = kind == DEV_MOUSE ? 3 : 0;             /* axes */
    MEM32(c + 16) = kind == DEV_MOUSE ? 4 : 128;           /* buttons */
    MEM32(c + 20) = 0;                                     /* POV */
    RET(DI_OK, 2);
}

static int g_trace = -1;
static int tracing(void) { if (g_trace < 0) g_trace = getenv("PUNISHER_DITRACE") != NULL; return g_trace; }
static const char *kind_name(uint32_t o) { return KIND(o) == DEV_KEYBOARD ? "keyboard" : "mouse"; }

static void dev_GetDeviceState(void) {                     /* (cbData, lpvData) */
    uint32_t o = A32(0), cb = A32(1), p = A32(2);
    if (!p) RET(DIERR_INVALIDPARAM, 3);
    uint8_t *dst = hle_ptr(p);
    memset(dst, 0, cb);
    if (KIND(o) == DEV_KEYBOARD) {
        memcpy(dst, punisher_kbd_state(), cb < 256 ? cb : 256);
    } else {                                               /* DIMOUSESTATE (16) or DIMOUSESTATE2 (20) */
        int32_t ax[3]; uint8_t btn[8];
        punisher_mouse_take(&ax[0], &ax[1], &ax[2], btn);
        memcpy(dst, ax, cb < 12 ? cb : 12);
        if (cb > 12) memcpy(dst + 12, btn, cb - 12 < 8 ? cb - 12 : 8);
    }
    static int once[3];
    if (tracing() && !once[KIND(o)]++) fprintf(stderr, "[dinput8] GetDeviceState(%s, %u bytes)\n", kind_name(o), cb);
    RET(DI_OK, 3);
}

/* DIDEVICEOBJECTDATA: dwOfs, dwData, dwTimeStamp, dwSequence (+ uAppData in DirectInput 8: 20 bytes). */
static void dev_GetDeviceData(void) {                      /* (cbObjectData, rgdod, pdwInOut, flags) */
    uint32_t o = A32(0), cb = A32(1), rg = A32(2), pn = A32(3), peek = A32(4) & 1;
    int dev = KIND(o) == DEV_KEYBOARD ? 0 : 1;
    if (!pn) RET(DIERR_INVALIDPARAM, 5);
    uint32_t want = MEM32(pn), avail = punisher_input_pending(dev);
    uint32_t n = want < avail ? want : avail;
    if (rg) {
        for (uint32_t i = 0; i < n; i++) {
            di_event e; punisher_input_peek(dev, i, &e);
            uint32_t rec[5] = { e.ofs, e.data, e.time, e.seq, 0 };
            memcpy(hle_ptr(rg + i * cb), rec, cb < sizeof rec ? cb : sizeof rec);
            if (cb > sizeof rec) memset(hle_ptr(rg + i * cb + sizeof rec), 0, cb - sizeof rec);
        }
    }
    if (!peek) punisher_input_consume(dev, n);
    MEM32(pn) = n;
    static int once[3];
    if (tracing() && !once[KIND(o)]++) fprintf(stderr, "[dinput8] GetDeviceData(%s, cb %u, max %u, flags %u)\n", kind_name(o), cb, want, A32(4));
    if (tracing() && n) fprintf(stderr, "[dinput8] %s: %u events\n", kind_name(o), n);
    RET(DI_OK, 5);
}

static void dev_SetDataFormat(void) {                      /* (LPCDIDATAFORMAT) */
    uint32_t f = A32(1);
    if (tracing() && f) fprintf(stderr, "[dinput8] SetDataFormat(%s): data %u bytes, %u objects, flags %u\n",
                                kind_name(A32(0)), MEM32(f + 12), MEM32(f + 16), MEM32(f + 8));
    RET(DI_OK, 2);
}

static void dev_SetProperty(void) {                        /* (rguidProp, LPCDIPROPHEADER) */
    uint32_t prop = A32(1), h = A32(2);
    if (tracing()) fprintf(stderr, "[dinput8] SetProperty(%s, %u, value %u)\n", kind_name(A32(0)), prop, h ? MEM32(h + 16) : 0);
    RET(DI_OK, 3);
}

static void dev_SetCooperativeLevel(void) {                /* (hwnd, flags) */
    if (tracing()) fprintf(stderr, "[dinput8] SetCooperativeLevel(%s, 0x%X)\n", kind_name(A32(0)), A32(2));
    RET(DI_OK, 3);
}

static void dev_GetDeviceInfo(void) {                      /* (DIDEVICEINSTANCEA*) */
    uint32_t p = A32(1), kind = KIND(A32(0));
    uint32_t size = MEM32(p);
    memset(hle_ptr(p + 4), 0, size > 4 ? size - 4 : 0);
    memcpy(hle_ptr(p + 4), kind == DEV_KEYBOARD ? GUID_SysKeyboard : GUID_SysMouse, 16);
    memcpy(hle_ptr(p + 20), kind == DEV_KEYBOARD ? GUID_SysKeyboard : GUID_SysMouse, 16);
    MEM32(p + 36) = kind == DEV_KEYBOARD ? 0x0413u : 0x0112u;
    strcpy(hle_ptr(p + 40), kind == DEV_KEYBOARD ? "Keyboard" : "Mouse");
    strcpy(hle_ptr(p + 300), kind == DEV_KEYBOARD ? "Keyboard" : "Mouse");
    RET(DI_OK, 2);
}

static const win32hle_shim g_dev_methods[] = {
    { "IDirectInputDevice8A::QueryInterface", hle_com_QueryInterface }, { "IDirectInputDevice8A::AddRef", addref }, { "IDirectInputDevice8A::Release", release },
    { "IDirectInputDevice8A::GetCapabilities", dev_GetCapabilities }, { "IDirectInputDevice8A::EnumObjects", ok3 }, { "IDirectInputDevice8A::GetProperty", ok2 },
    { "IDirectInputDevice8A::SetProperty", dev_SetProperty }, { "IDirectInputDevice8A::Acquire", ok0 }, { "IDirectInputDevice8A::Unacquire", ok0 }, { "IDirectInputDevice8A::GetDeviceState", dev_GetDeviceState },
    { "IDirectInputDevice8A::GetDeviceData", dev_GetDeviceData }, { "IDirectInputDevice8A::SetDataFormat", dev_SetDataFormat }, { "IDirectInputDevice8A::SetEventNotification", ok1 },
    { "IDirectInputDevice8A::SetCooperativeLevel", dev_SetCooperativeLevel }, { "IDirectInputDevice8A::GetObjectInfo", ok3 }, { "IDirectInputDevice8A::GetDeviceInfo", dev_GetDeviceInfo },
    { "IDirectInputDevice8A::RunControlPanel", ok2 }, { "IDirectInputDevice8A::Initialize", ok3 }, { "IDirectInputDevice8A::CreateEffect", ok4 }, { "IDirectInputDevice8A::EnumEffects", ok3 },
    { "IDirectInputDevice8A::GetEffectInfo", ok2 }, { "IDirectInputDevice8A::GetForceFeedbackState", ok1 }, { "IDirectInputDevice8A::SendForceFeedbackCommand", ok1 },
    { "IDirectInputDevice8A::EnumCreatedEffectObjects", ok3 }, { "IDirectInputDevice8A::Escape", ok1 }, { "IDirectInputDevice8A::Poll", ok0 }, { "IDirectInputDevice8A::SendDeviceData", ok4 },
    { "IDirectInputDevice8A::EnumEffectsInFile", ok4 }, { "IDirectInputDevice8A::WriteEffectToFile", ok4 }, { "IDirectInputDevice8A::BuildActionMap", ok3 },
    { "IDirectInputDevice8A::SetActionMap", ok3 }, { "IDirectInputDevice8A::GetImage", ok1 },
    { NULL, NULL }
};

/* ---- IDirectInput8A ---- */
static void di_CreateDevice(void) {                        /* (rguid, LPDIRECTINPUTDEVICE8A*, outer) */
    const uint8_t *g = APTR(1);
    uint32_t kind = !memcmp(g, GUID_SysKeyboard, 16) ? DEV_KEYBOARD : !memcmp(g, GUID_SysMouse, 16) ? DEV_MOUSE : 0;
    if (!kind) { MEM32(A32(2)) = 0; RET(DIERR_NOTFOUND, 4); }
    uint32_t d = hle_com_new(g_vt_dev, 16);
    KIND(d) = kind;
    fprintf(stderr, "[dinput8] CreateDevice(%s) -> 0x%08X\n", kind == DEV_KEYBOARD ? "keyboard" : "mouse", d);
    MEM32(A32(2)) = d;
    RET(DI_OK, 4);
}

/* EnumDevices: no game controller for now; keyboard and mouse are opened with the system GUIDs. */
static void di_EnumDevices(void) { RET(DI_OK, 5); }
static void di_GetDeviceStatus(void) { RET(DI_OK, 2); }

static const win32hle_shim g_di_methods[] = {
    { "IDirectInput8A::QueryInterface", hle_com_QueryInterface }, { "IDirectInput8A::AddRef", addref }, { "IDirectInput8A::Release", release },
    { "IDirectInput8A::CreateDevice", di_CreateDevice }, { "IDirectInput8A::EnumDevices", di_EnumDevices }, { "IDirectInput8A::GetDeviceStatus", di_GetDeviceStatus },
    { "IDirectInput8A::RunControlPanel", ok2 }, { "IDirectInput8A::Initialize", ok2 }, { "IDirectInput8A::FindDevice", ok3 }, { "IDirectInput8A::EnumDevicesBySemantics", ok5 },
    { "IDirectInput8A::ConfigureDevices", ok4 },
    { NULL, NULL }
};

/* DirectInput8Create(hinst, dwVersion, riidltf, ppvOut, punkOuter) */
static void k_DirectInput8Create(void) {
    if (!g_vt_di) { g_vt_di = hle_com_vtable(g_di_methods); g_vt_dev = hle_com_vtable(g_dev_methods); }
    uint32_t di = hle_com_new(g_vt_di, 16);
    fprintf(stderr, "[dinput8] DirectInput8Create(version 0x%X) -> 0x%08X\n", A32(1), di);
    MEM32(A32(3)) = di;
    RET(DI_OK, 5);
}

const win32hle_shim punisher_dinput8[] = {
    { "DirectInput8Create", k_DirectInput8Create },
    { NULL, NULL }
};

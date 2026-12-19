/* shims.h - import modules written for the port (on top of win32hle). */
#pragma once
#include "win32hle.h"

extern const win32hle_shim punisher_user32_extra[];
extern const win32hle_shim punisher_dinput8[];
extern const win32hle_shim punisher_msacm32[];
extern const win32hle_shim punisher_bink_extra[];

static inline void punisher_shims_register(void) {
    win32hle_register(punisher_user32_extra);
    win32hle_register(punisher_dinput8);
    win32hle_register(punisher_msacm32);
    win32hle_register(punisher_bink_extra);
}

/* input.c: keyboard and mouse from SDL (DirectInput state and queues, window messages). dev: 0 keyboard, 1 mouse. */
typedef struct { uint32_t ofs, data, time, seq; } di_event;
void punisher_input_init(void);
void punisher_input_pump(void);
void punisher_input_frame(uint32_t frame);
const uint8_t *punisher_kbd_state(void);
void punisher_mouse_take(int32_t *dx, int32_t *dy, int32_t *dz, uint8_t btn[8]);
int punisher_input_peek(int dev, uint32_t i, di_event *out);
uint32_t punisher_input_pending(int dev);
void punisher_input_consume(int dev, uint32_t n);
/* d3d8_gl.c: SDL window */
int d3d8gl_window_events_ok(void);
void d3d8gl_request_shot(void);           /* save the next presented frame as a PNG */
int d3d8gl_window_to_game(int wx, int wy, int *gx, int *gy);

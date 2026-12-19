/*
 * input.c - keyboard and mouse from SDL to the game.
 *
 * Each SDL event becomes:
 *   - DirectInput 8 state and buffered queue (DIK codes, read by dinput8.c);
 *   - window messages (WM_KEYDOWN/WM_KEYUP, from which TranslateMessage derives WM_CHAR; WM_MOUSEMOVE and buttons)
 *     through win32hle's hle_input_key / hle_input_mouse.
 *
 * SDL events are read only on the thread that created the window (the game's PeekMessage and Present).
 * Everything runs with the guest machine held: no locks of its own.
 *
 * PUNISHER_INPUT="frame:Key[+duration],..." simulates keys at given frames (SDL names: Return, Escape, Down, A, ...;
 * duration in frames, default 3): for testing the menus without a screen, e.g. PUNISHER_INPUT=2100:Return,2200:Down.
 * MouseUp, MouseDown, MouseLeft and MouseRight move the mouse 20 pixels a frame while held (e.g. 9000:MouseDown+30).
 *
 * PUNISHER_KEYALIAS="Key=Other,..." (SDL names) makes a key also press another one: on the handheld one pad button
 * sends Return, which confirms in the menus, and Return=E makes the same button Grab / Use in the game.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <SDL2/SDL.h>
#include "recomp_types.h"
#include "win32hle.h"
#include "shims.h"

#define WM_MOUSEMOVE   0x0200u
#define WM_LBUTTONDOWN 0x0201u
#define WM_LBUTTONUP   0x0202u
#define WM_RBUTTONDOWN 0x0204u
#define WM_RBUTTONUP   0x0205u
#define WM_MBUTTONDOWN 0x0207u
#define WM_MBUTTONUP   0x0208u

void hle_input_key(int down, uint32_t vk, uint32_t scan);
void hle_input_key_state(uint32_t vk, int down);
void hle_input_mouse(uint32_t message, int sx, int sy);
void hle_set_pump_hook(void (*fn)(void));
uint32_t hle_ticks_ms(void);

/* ---- SDL_Scancode -> (DIK, VK) table ---- */
typedef struct { uint8_t dik, vk; } keymap_t;
#define K(sc, d, v) [SDL_SCANCODE_##sc] = { d, v }
static const keymap_t g_keymap[SDL_NUM_SCANCODES] = {
    K(ESCAPE, 0x01, 0x1B),
    K(1, 0x02, '1'), K(2, 0x03, '2'), K(3, 0x04, '3'), K(4, 0x05, '4'), K(5, 0x06, '5'),
    K(6, 0x07, '6'), K(7, 0x08, '7'), K(8, 0x09, '8'), K(9, 0x0A, '9'), K(0, 0x0B, '0'),
    K(MINUS, 0x0C, 0xBD), K(EQUALS, 0x0D, 0xBB), K(BACKSPACE, 0x0E, 0x08), K(TAB, 0x0F, 0x09),
    K(Q, 0x10, 'Q'), K(W, 0x11, 'W'), K(E, 0x12, 'E'), K(R, 0x13, 'R'), K(T, 0x14, 'T'),
    K(Y, 0x15, 'Y'), K(U, 0x16, 'U'), K(I, 0x17, 'I'), K(O, 0x18, 'O'), K(P, 0x19, 'P'),
    K(LEFTBRACKET, 0x1A, 0xDB), K(RIGHTBRACKET, 0x1B, 0xDD), K(RETURN, 0x1C, 0x0D), K(LCTRL, 0x1D, 0xA2),
    K(A, 0x1E, 'A'), K(S, 0x1F, 'S'), K(D, 0x20, 'D'), K(F, 0x21, 'F'), K(G, 0x22, 'G'),
    K(H, 0x23, 'H'), K(J, 0x24, 'J'), K(K, 0x25, 'K'), K(L, 0x26, 'L'),
    K(SEMICOLON, 0x27, 0xBA), K(APOSTROPHE, 0x28, 0xDE), K(GRAVE, 0x29, 0xC0), K(LSHIFT, 0x2A, 0xA0),
    K(BACKSLASH, 0x2B, 0xDC),
    K(Z, 0x2C, 'Z'), K(X, 0x2D, 'X'), K(C, 0x2E, 'C'), K(V, 0x2F, 'V'), K(B, 0x30, 'B'),
    K(N, 0x31, 'N'), K(M, 0x32, 'M'),
    K(COMMA, 0x33, 0xBC), K(PERIOD, 0x34, 0xBE), K(SLASH, 0x35, 0xBF), K(RSHIFT, 0x36, 0xA1),
    K(KP_MULTIPLY, 0x37, 0x6A), K(LALT, 0x38, 0xA4), K(SPACE, 0x39, 0x20), K(CAPSLOCK, 0x3A, 0x14),
    K(F1, 0x3B, 0x70), K(F2, 0x3C, 0x71), K(F3, 0x3D, 0x72), K(F4, 0x3E, 0x73), K(F5, 0x3F, 0x74),
    K(F6, 0x40, 0x75), K(F7, 0x41, 0x76), K(F8, 0x42, 0x77), K(F9, 0x43, 0x78), K(F10, 0x44, 0x79),
    K(NUMLOCKCLEAR, 0x45, 0x90), K(SCROLLLOCK, 0x46, 0x91),
    K(KP_7, 0x47, 0x67), K(KP_8, 0x48, 0x68), K(KP_9, 0x49, 0x69), K(KP_MINUS, 0x4A, 0x6D),
    K(KP_4, 0x4B, 0x64), K(KP_5, 0x4C, 0x65), K(KP_6, 0x4D, 0x66), K(KP_PLUS, 0x4E, 0x6B),
    K(KP_1, 0x4F, 0x61), K(KP_2, 0x50, 0x62), K(KP_3, 0x51, 0x63), K(KP_0, 0x52, 0x60), K(KP_PERIOD, 0x53, 0x6E),
    K(F11, 0x57, 0x7A), K(F12, 0x58, 0x7B),
    K(KP_ENTER, 0x9C, 0x0D), K(RCTRL, 0x9D, 0xA3), K(KP_DIVIDE, 0xB5, 0x6F), K(PRINTSCREEN, 0xB7, 0x2C),
    K(RALT, 0xB8, 0xA5), K(PAUSE, 0xC5, 0x13), K(HOME, 0xC7, 0x24), K(UP, 0xC8, 0x26), K(PAGEUP, 0xC9, 0x21),
    K(LEFT, 0xCB, 0x25), K(RIGHT, 0xCD, 0x27), K(END, 0xCF, 0x23), K(DOWN, 0xD0, 0x28), K(PAGEDOWN, 0xD1, 0x22),
    K(INSERT, 0xD2, 0x2D), K(DELETE, 0xD3, 0x2E), K(LGUI, 0xDB, 0x5B), K(RGUI, 0xDC, 0x5C),
};
#undef K

/* ---- DirectInput state ---- */
static uint8_t g_dik[256];
static int32_t g_mdx, g_mdy, g_mdz;      /* motion accumulated since the mouse's last GetDeviceState */
static uint8_t g_mbtn[8];
static uint32_t g_seq;

#define QN 512
typedef struct { di_event ev[QN]; uint32_t head, n; int overflow; } queue_t;
static queue_t g_q[2];                   /* 0 keyboard, 1 mouse */

static void q_add(int dev, uint32_t ofs, uint32_t data) {
    queue_t *q = &g_q[dev];
    if (q->n == QN) { q->head = (q->head + 1) % QN; q->n--; q->overflow = 1; }
    di_event *e = &q->ev[(q->head + q->n++) % QN];
    e->ofs = ofs, e->data = data, e->time = hle_ticks_ms(), e->seq = ++g_seq;
}

int punisher_input_peek(int dev, uint32_t i, di_event *out) {
    queue_t *q = &g_q[dev];
    if (i >= q->n) return 0;
    *out = q->ev[(q->head + i) % QN];
    return 1;
}
uint32_t punisher_input_pending(int dev) { return g_q[dev].n; }
void punisher_input_consume(int dev, uint32_t n) {
    queue_t *q = &g_q[dev];
    if (n > q->n) n = q->n;
    q->head = (q->head + n) % QN, q->n -= n;
    if (!q->n) q->overflow = 0;
}
const uint8_t *punisher_kbd_state(void) { return g_dik; }
void punisher_mouse_take(int32_t *dx, int32_t *dy, int32_t *dz, uint8_t btn[8]) {
    *dx = g_mdx, *dy = g_mdy, *dz = g_mdz;
    g_mdx = g_mdy = g_mdz = 0;
    memcpy(btn, g_mbtn, 8);
}

/* ---- keys ---- */
static SDL_Scancode g_alias[SDL_NUM_SCANCODES];   /* PUNISHER_KEYALIAS: key -> the key it also presses (0: none) */

static void alias_parse(void) {
    const char *s = getenv("PUNISHER_KEYALIAS");
    if (!s || !*s) return;
    char *buf = strdup(s), *save = NULL;
    for (char *tok = strtok_r(buf, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
        char *eq = strchr(tok, '=');
        if (!eq) { fprintf(stderr, "[input] PUNISHER_KEYALIAS entry without '=': %s\n", tok); continue; }
        *eq = 0;
        SDL_Scancode from = SDL_GetScancodeFromName(tok), to = SDL_GetScancodeFromName(eq + 1);
        if (from == SDL_SCANCODE_UNKNOWN || to == SDL_SCANCODE_UNKNOWN || from == to) {
            fprintf(stderr, "[input] PUNISHER_KEYALIAS: bad entry %s=%s\n", tok, eq + 1);
            continue;
        }
        g_alias[from] = to;
        fprintf(stderr, "[input] key %s also presses %s\n", tok, eq + 1);
    }
    free(buf);
}

static void key_event_one(SDL_Scancode sc, int down, int repeat);
static void key_event(SDL_Scancode sc, int down, int repeat) {
    if ((unsigned)sc >= SDL_NUM_SCANCODES) return;
    key_event_one(sc, down, repeat);
    if (g_alias[sc]) key_event_one(g_alias[sc], down, repeat);   /* one level only: no alias chains */
}

static void key_event_one(SDL_Scancode sc, int down, int repeat) {
    keymap_t k = g_keymap[sc];
    if (!k.dik && !k.vk) return;
    if (k.dik && !repeat) {
        uint8_t v = down ? 0x80 : 0;
        if (g_dik[k.dik] != v) { g_dik[k.dik] = v; q_add(0, k.dik, v); }
    }
    if (!k.vk) return;
    /* WM_KEYDOWN carries VK_SHIFT/VK_CONTROL/VK_MENU; the left/right key state is set separately */
    uint32_t vk = k.vk;
    if (vk >= 0xA0 && vk <= 0xA5) { hle_input_key_state(vk, down); vk = vk <= 0xA1 ? 0x10 : vk <= 0xA3 ? 0x11 : 0x12; }
    /* extended keys (DIK 0x80 and up: arrows, Home/End...) carry the extended flag: the game builds its key code from
     * WM_KEYDOWN as the scan code plus 0x80 when the flag is set (sub_00534B90), so without it the arrows were the
     * keypad keys and did not move the player. */
    hle_input_key(down, vk, (k.dik & 0x7Fu) | (k.dik & 0x80u ? 0x100u : 0));
}

/* ---- mouse ---- */
static void mouse_button(int sdl_btn, int down, int wx, int wy) {
    int b = sdl_btn == SDL_BUTTON_LEFT ? 0 : sdl_btn == SDL_BUTTON_RIGHT ? 1 : sdl_btn == SDL_BUTTON_MIDDLE ? 2 : sdl_btn + 3 - SDL_BUTTON_X1 + 0;
    if (b > 7) return;
    uint8_t v = down ? 0x80 : 0;
    if (g_mbtn[b] != v) { g_mbtn[b] = v; q_add(1, 12 + (uint32_t)b, v); }
    static const uint32_t msg[3][2] = { { WM_LBUTTONUP, WM_LBUTTONDOWN }, { WM_RBUTTONUP, WM_RBUTTONDOWN }, { WM_MBUTTONUP, WM_MBUTTONDOWN } };
    int gx, gy;
    if (b < 3 && d3d8gl_window_to_game(wx, wy, &gx, &gy)) hle_input_mouse(msg[b][down], gx, gy);
}

/* ---- simulated input ---- */
typedef struct { uint32_t frame; SDL_Scancode sc; int down; } scripted_t;
static scripted_t *g_script;
static int g_script_n;
/* Scripted mouse movement: MouseUp/MouseDown/MouseLeft/MouseRight held move the mouse 20 pixels a frame. */
enum { SC_MOUSE = SDL_NUM_SCANCODES };
static const char *const g_mouse_names[4] = { "MouseUp", "MouseDown", "MouseLeft", "MouseRight" };
static int g_mouse_held[4];

static void script_parse(void) {
    const char *s = getenv("PUNISHER_INPUT");
    if (!s || !*s) return;
    char *buf = strdup(s), *save = NULL;
    for (char *tok = strtok_r(buf, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
        char *colon = strchr(tok, ':');
        if (!colon) { fprintf(stderr, "[input] entry without ':' in PUNISHER_INPUT: %s\n", tok); continue; }
        *colon = 0;
        uint32_t f = (uint32_t)strtoul(tok, NULL, 10), hold = 3;
        char *plus = strchr(colon + 1, '+');
        if (plus) { *plus = 0; hold = (uint32_t)strtoul(plus + 1, NULL, 10); if (!hold) hold = 1; }
        SDL_Scancode sc = SDL_GetScancodeFromName(colon + 1);
        for (int m = 0; m < 4; m++) if (!strcmp(colon + 1, g_mouse_names[m])) sc = (SDL_Scancode)(SC_MOUSE + m);
        if (sc == SDL_SCANCODE_UNKNOWN) { fprintf(stderr, "[input] unknown key: %s\n", colon + 1); continue; }
        g_script = realloc(g_script, sizeof *g_script * (size_t)(g_script_n + 2));
        g_script[g_script_n++] = (scripted_t){ f, sc, 1 };
        g_script[g_script_n++] = (scripted_t){ f + hold, sc, 0 };
    }
    free(buf);
    fprintf(stderr, "[input] %d simulated events from PUNISHER_INPUT\n", g_script_n);
}

void punisher_input_frame(uint32_t frame) {
    static uint32_t tr_from = 1, tr_to;              /* PUNISHER_HLETRACE=from-to: shim calls in those frames */
    if (tr_from == 1 && !tr_to) {
        const char *t = getenv("PUNISHER_HLETRACE");
        tr_from = 0;
        if (t) { char *e; tr_from = (uint32_t)strtoul(t, &e, 10); tr_to = *e == '-' ? (uint32_t)strtoul(e + 1, NULL, 10) : tr_from; }
    }
    if (tr_to) win32hle_trace = frame >= tr_from && frame <= tr_to;
    for (int i = 0; i < g_script_n; i++)
        if (g_script[i].frame == frame) {
            int m = (int)g_script[i].sc - SC_MOUSE;
            fprintf(stderr, "[input] frame %u: %s %s\n", frame, m >= 0 ? g_mouse_names[m] : SDL_GetScancodeName(g_script[i].sc),
                    g_script[i].down ? "down" : "up");
            if (m >= 0) g_mouse_held[m] = g_script[i].down;
            else key_event(g_script[i].sc, g_script[i].down, 0);
        }
    int dx = (g_mouse_held[3] - g_mouse_held[2]) * 20, dy = (g_mouse_held[1] - g_mouse_held[0]) * 20;
    if (dx) { g_mdx += dx; q_add(1, 0, (uint32_t)dx); }
    if (dy) { g_mdy += dy; q_add(1, 4, (uint32_t)dy); }
}

/* ---- SDL events ---- */
void punisher_input_pump(void) {
    if (!d3d8gl_window_events_ok()) return;
    SDL_Event e;
    while (SDL_PollEvent(&e)) {
        switch (e.type) {
        case SDL_QUIT: fprintf(stderr, "[input] window closed\n"); _Exit(0);
        case SDL_KEYDOWN: case SDL_KEYUP:
            if (e.key.keysym.scancode == SDL_SCANCODE_F12) {    /* ours: screenshot (R3 on the handheld) */
                if (e.type == SDL_KEYDOWN && !e.key.repeat) d3d8gl_request_shot();
                break;
            }
            key_event(e.key.keysym.scancode, e.type == SDL_KEYDOWN, e.key.repeat);
            break;
        case SDL_MOUSEMOTION: {
            g_mdx += e.motion.xrel, g_mdy += e.motion.yrel;
            if (e.motion.xrel) q_add(1, 0, (uint32_t)e.motion.xrel);
            if (e.motion.yrel) q_add(1, 4, (uint32_t)e.motion.yrel);
            int gx, gy;
            if (d3d8gl_window_to_game(e.motion.x, e.motion.y, &gx, &gy)) hle_input_mouse(WM_MOUSEMOVE, gx, gy);
            break;
        }
        case SDL_MOUSEWHEEL: {
            int32_t dz = e.wheel.y * 120;
            g_mdz += dz;
            if (dz) q_add(1, 8, (uint32_t)dz);
            break;
        }
        case SDL_MOUSEBUTTONDOWN: case SDL_MOUSEBUTTONUP:
            mouse_button(e.button.button, e.type == SDL_MOUSEBUTTONDOWN, e.button.x, e.button.y);
            break;
        default: break;
        }
    }
}

void punisher_input_init(void) {
    alias_parse();
    script_parse();
    hle_set_pump_hook(punisher_input_pump);   /* the game's PeekMessage/GetMessage read the SDL events */
}

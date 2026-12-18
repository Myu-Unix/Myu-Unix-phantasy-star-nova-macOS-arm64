/* Host input state, written by the presenter's event loop (SDL3), read by the SceCtrl/SceTouch HLE. */
#pragma once
#include <stdint.h>
typedef struct {
    uint32_t buttons;                 /* SCE_CTRL_* bits */
    uint8_t  lx, ly, rx, ry;          /* 0..255, 128 = centre */
    int      ntouch;                  /* front panel */
    struct { uint16_t x, y; uint8_t id; } touch[6];   /* panel units: 0..1919 × 0..1087 */
} InputState;
void input_get(InputState *out);

/* Host text input for the SceIme HLE (hle_ime.c). While text input is on, the presenter turns
 * SDL text/key events into codepoints (IME_KEY_* for editing keys) and stops mapping the keyboard to
 * the pad (gamepads still work). The caller of input_text_begin/end may be any thread. */
enum { IME_KEY_BACKSPACE = 0x08, IME_KEY_ENTER = 0x0A, IME_KEY_ESCAPE = 0x1B };
void input_text_begin(void);
void input_text_end(void);
int  input_text_poll(uint32_t *out, int max);         /* drain queued codepoints; returns how many */
void input_text_show(const char *utf8);               /* feedback line (window title); NULL clears */

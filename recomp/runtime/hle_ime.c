/* HLE: SceIme, the in-game software keyboard (sceImeOpen/Update/Close), on the host keyboard.
 *
 * The game opens it to name the character (sub_812160c6: SceImeParam on its stack, Japanese only,
 * 20 KiB work area, handler 0x812163B9, text filter 0x812163E5). Its handler (sub_812163b8) only reads
 * the event id: UPDATE_TEXT (1) sets a "text changed" byte, PRESS_CLOSE (4) / PRESS_ENTER (5) end
 * the session; the game then reads the UTF-16 inputTextBuffer and calls sceImeClose.
 *
 * Here: sceImeOpen copies initialText into inputTextBuffer and turns on host text input
 * (input_text_begin: SDL text events, keyboard no longer mapped to the pad). sceImeUpdate, called once
 * per frame on the game thread, applies the queued keys to the buffer and calls the handler: printable
 * characters append, Backspace deletes, Enter = PRESS_ENTER, Escape = PRESS_CLOSE. The text being typed
 * is shown in the window title. Not done: the text filter callback and the caret (always at the end).
 */
#include "hle.h"
#include "input.h"
#include <string.h>

__attribute__((weak)) void input_text_begin(void) {}
__attribute__((weak)) void input_text_end(void) {}
__attribute__((weak)) int  input_text_poll(uint32_t *out, int max) { (void)out; (void)max; return 0; }
__attribute__((weak)) void input_text_show(const char *utf8) { (void)utf8; }

/* SceImeParam (vita-headers psp2/ime.h), offsets */
enum { P_SDK = 0x00, P_TYPE = 0x14, P_OPTION = 0x18, P_WORK = 0x1C, P_ARG = 0x20, P_HANDLER = 0x24, P_FILTER = 0x28,
       P_INITIAL = 0x2C, P_MAXLEN = 0x30, P_BUFFER = 0x34 };
/* SceImeEventId */
enum { EV_OPEN = 0, EV_UPDATE_TEXT = 1, EV_UPDATE_CARET = 2, EV_PRESS_CLOSE = 4, EV_PRESS_ENTER = 5 };
#define SCE_IME_ERROR_NOT_OPENED     0x80100811u   /* approximate (the game only tests < 0) */
#define SCE_IME_ERROR_ALREADY_OPENED 0x80100812u

static struct {
    int open;
    uint32_t arg, handler, buf, maxlen, len;
    uint32_t ev;                /* guest scratch: SceImeEvent (id + 40-byte param union) */
} IM;

static void ime_show(void) {
    char t[512]; size_t o = (size_t)snprintf(t, sizeof t, "Name: ");
    for (uint32_t i = 0; i < IM.len && o + 8 < sizeof t; i++) {
        uint32_t cp = ld16(IM.buf + 2 * i);
        if (cp < 0x80) t[o++] = (char)cp;
        else if (cp < 0x800) { t[o++] = (char)(0xC0 | cp >> 6); t[o++] = (char)(0x80 | (cp & 0x3F)); }
        else { t[o++] = (char)(0xE0 | cp >> 12); t[o++] = (char)(0x80 | (cp >> 6 & 0x3F)); t[o++] = (char)(0x80 | (cp & 0x3F)); }
    }
    snprintf(t + o, sizeof t - o, "_   (%u/%u; Enter = OK, Esc = close)", IM.len, IM.maxlen);
    input_text_show(t);
}

static void ime_event(Cpu *c, uint32_t id, uint32_t edit_index, int32_t edit_change) {
    for (int i = 0; i < 44; i += 4) st32(IM.ev + i, 0);
    st32(IM.ev, id);
    if (id == EV_UPDATE_TEXT) {               /* SceImeEditText: preeditIndex, preeditLength, caretIndex, str, editIndex, editLengthChange */
        st32(IM.ev + 4 + 0x08, IM.len);
        st32(IM.ev + 4 + 0x0C, IM.buf);
        st32(IM.ev + 4 + 0x10, edit_index);
        st32(IM.ev + 4 + 0x14, (uint32_t)edit_change);
    } else if (id == EV_UPDATE_CARET) {
        st32(IM.ev + 4, IM.len);
    }
    TRACE("SceIme event %u (len %u)", id, IM.len);
    if (IM.handler) rt_guest_call(c, IM.handler, IM.arg, IM.ev, 0, 0);
}

HLE(0e050613, sceImeOpen) {
    uint32_t p = A(0);
    if (IM.open) { RET(SCE_IME_ERROR_ALREADY_OPENED); return; }
    if (!IM.ev) IM.ev = gmem_alloc(64, 16, "SceImeEvent", 0);
    IM.arg = ld32(p + P_ARG); IM.handler = ld32(p + P_HANDLER);
    IM.buf = ld32(p + P_BUFFER); IM.maxlen = ld32(p + P_MAXLEN);
    uint32_t init = ld32(p + P_INITIAL);
    IM.len = 0;
    if (init) while (IM.len < IM.maxlen && ld16(init + 2 * IM.len)) { st16(IM.buf + 2 * IM.len, ld16(init + 2 * IM.len)); IM.len++; }
    st16(IM.buf + 2 * IM.len, 0);
    IM.open = 1;
    rt_log("sceImeOpen(type %u, max %u chars): type on the keyboard, Enter to confirm", ld32(p + P_TYPE), IM.maxlen);
    input_text_begin();
    ime_show();
    ime_event(c, EV_OPEN, 0, 0);
    RET(0);
}

HLE(71d6898a, sceImeUpdate) {
    if (!IM.open) { RET(SCE_IME_ERROR_NOT_OPENED); return; }
    uint32_t keys[64];
    int n = input_text_poll(keys, 64);
    for (int i = 0; i < n && IM.open; i++) {
        uint32_t k = keys[i];
        if (k == IME_KEY_ENTER) { ime_event(c, EV_PRESS_ENTER, 0, 0); continue; }
        if (k == IME_KEY_ESCAPE) { ime_event(c, EV_PRESS_CLOSE, 0, 0); continue; }
        if (k == IME_KEY_BACKSPACE) {
            if (!IM.len) continue;
            st16(IM.buf + 2 * --IM.len, 0);
            ime_event(c, EV_UPDATE_TEXT, IM.len, -1);
        } else {
            if (IM.len >= IM.maxlen || k > 0xFFFF) continue;     /* UTF-16 BMP only */
            st16(IM.buf + 2 * IM.len, (uint16_t)k);
            st16(IM.buf + 2 * ++IM.len, 0);
            ime_event(c, EV_UPDATE_TEXT, IM.len - 1, 1);
        }
        ime_show();
    }
    RET(0);
}

HLE(889a8421, sceImeClose) {
    if (!IM.open) { RET(SCE_IME_ERROR_NOT_OPENED); return; }
    IM.open = 0;
    input_text_end();
    input_text_show(0);
    TRACE("sceImeClose (%u chars)", IM.len);
    RET(0);
}

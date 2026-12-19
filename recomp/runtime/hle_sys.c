/* HLE: system services the boot path needs — common dialogs, NP trophies, SceCtrl, SceTouch,
 * SceSystemGesture, SceScreenShot. Dialogs finish at once with "OK"; trophies are logged; input comes
 * from input_get() (neutral when no presenter is linked). Savedata (AppUtil + its dialog): hle_savedata.c.
 */
#include "hle.h"
#include "input.h"
#include <string.h>

__attribute__((weak)) void input_get(InputState *out) {
    memset(out, 0, sizeof *out);
    out->lx = out->ly = out->rx = out->ry = 128;
}

/* ------------------------------------------------------------------ common dialogs
 * SceCommonDialogStatus: 0 NONE, 1 RUNNING, 2 FINISHED. Each dialog finishes immediately. */
enum { DLG_TROPHY, DLG_NETCHECK, DLG_IME, DLG_N };
static int dlg_status[DLG_N];
static void dlg_init(Cpu *c, int d, const char *name) { TRACE("%s", name); dlg_status[d] = 2; RET(0); }
static void dlg_term(Cpu *c, int d) { dlg_status[d] = 0; RET(0); }
static void dlg_result(Cpu *c, uint32_t size) { if (A(0)) memset(g_mem + A(0), 0, size); RET(0); }
HLE(90530f2f, sceCommonDialogUpdate) { RET(0); }
HLE(9e2c02c9, sceNpTrophySetupDialogInit) { dlg_init(c, DLG_TROPHY, "sceNpTrophySetupDialogInit"); }
HLE(c3a59547, sceNpTrophySetupDialogGetStatus) { RET(dlg_status[DLG_TROPHY]); }
HLE(e37069d5, sceNpTrophySetupDialogGetResult) { dlg_result(c, 4 + 128); }
HLE(a81082dd, sceNpTrophySetupDialogTerm) { dlg_term(c, DLG_TROPHY); }
/* sceSaveDataDialog*: hle_savedata.c */
HLE(a38a4a0d, sceNetCheckDialogInit) { dlg_init(c, DLG_NETCHECK, "sceNetCheckDialogInit"); }
HLE(8027292a, sceNetCheckDialogGetStatus) { RET(dlg_status[DLG_NETCHECK]); }
HLE(b05fce9e, sceNetCheckDialogGetResult) { dlg_result(c, 0x20); st32(A(0), 1); RET(0); }   /* result: aborted / no network */
HLE(2d8edf09, sceNetCheckDialogAbort) { dlg_status[DLG_NETCHECK] = 2; RET(0); }
HLE(8be51c15, sceNetCheckDialogTerm) { dlg_term(c, DLG_NETCHECK); }
HLE(1e7043bf, sceImeDialogInit) { dlg_init(c, DLG_IME, "sceImeDialogInit"); }
HLE(cf0431fd, sceImeDialogGetStatus) { RET(dlg_status[DLG_IME]); }
HLE(2eb3d046, sceImeDialogGetResult) { dlg_result(c, 0x28); }
HLE(838a3af4, sceImeDialogTerm) { dlg_term(c, DLG_IME); }

/* ------------------------------------------------------------------ NP, trophies */
HLE(04d9f484, sceNpInit) { RET(0); }
HLE(34516838, sceNpTrophyInit) { RET(0); }
HLE(bfe0f28f, sceNpTrophyTerm) { RET(0); }
HLE(c49fd33f, sceNpTrophyCreateContext) { if (A(0)) st32(A(0), 1); RET(0); }
HLE(56f5cba5, sceNpTrophyDestroyContext) { RET(0); }
HLE(4ebc6977, sceNpTrophyCreateHandle) { static uint32_t h = 1; if (A(0)) st32(A(0), h++); RET(0); }
HLE(ff142071, sceNpTrophyDestroyHandle) { RET(0); }
/* (context, handle, trophyId, int *platinumId) */
HLE(b397aa24, sceNpTrophyUnlockTrophy) {
    rt_log("trophy unlocked: id %d", (int)A(2));
    if (A(3)) st32(A(3), 0xFFFFFFFFu);
    RET(0);
}

/* AppUtil (savedata): hle_savedata.c */

/* ------------------------------------------------------------------ screenshots, gestures */
HLE(50ae9ff9, sceScreenShotDisable) { RET(0); }
HLE(76e674d1, sceScreenShotEnable) { RET(0); }
HLE(7061665b, sceScreenShotSetOverlayImage) { RET(0); }
HLE(6078a08b, sceSystemGestureInitializePrimitiveTouchRecognizer) { RET(0); }
HLE(b3875104, sceSystemGestureFinalizePrimitiveTouchRecognizer) { RET(0); }
HLE(df4c665a, sceSystemGestureUpdatePrimitiveTouchRecognizer) { RET(0); }
HLE(c3367370, sceSystemGestureCreateTouchRecognizer) { RET(0); }
HLE(851fb144, sceSystemGestureUpdateTouchRecognizer) { RET(0); }
HLE(13ad2218, sceSystemGestureGetTouchEventsCount) { RET(0); }
HLE(74724147, sceSystemGestureGetTouchEventByIndex) { RET(0x80110801u); }

/* ------------------------------------------------------------------ SceCtrl */
HLE(a497b150, sceCtrlSetSamplingMode) { RET(0); }
/* The "2" reads use the PS TV's button set: L1/R1 are 0x400/0x800, and 0x100/0x200 are L2/R2, with L3/R3 at 0x2/0x4.
 * Nova reads it in fn_815920de as its PS TV control (L2 steps the Subpalette item cursor, R2 uses the slot under it,
 * L3 the radar, R3 the view); answering it with L/R as 0x100/0x200 made every L also step the cursor and every R
 * also use an item (RESEARCH.md §43). */
static void ctrl_fill(uint32_t p, int n, int two) {
    InputState in; input_get(&in);
    uint32_t b = in.buttons;
    if (two) b = (b & ~0x306u) | (b & 0x100 ? 0x400 : 0) | (b & 0x200 ? 0x800 : 0) | (in.ext & 0x306);
    for (int i = 0; i < n; i++, p += 0x20) {
        memset(g_mem + p, 0, 0x20);
        st64(p, rt_time_us());
        st32(p + 8, b);
        g_mem[p + 12] = in.lx; g_mem[p + 13] = in.ly; g_mem[p + 14] = in.rx; g_mem[p + 15] = in.ry;
    }
}
/* int sceCtrlPeekBufferPositive(port, SceCtrlData *data, count) */
HLE(a9c3ced6, sceCtrlPeekBufferPositive) { int n = (int)A(2) > 0 ? (int)A(2) : 1; ctrl_fill(A(1), n, 0); RET(n); }
HLE(c4226a3e, sceCtrlReadBufferPositive2) { int n = (int)A(2) > 0 ? (int)A(2) : 1; ctrl_fill(A(1), n, 1); RET(n); }

/* ------------------------------------------------------------------ SceTouch (front 1920×1088, back 1920×890) */
HLE(1b9c5d14, sceTouchSetSamplingState) { RET(0); }
HLE(10a2ca25, sceTouchGetPanelInfo) {
    uint32_t p = A(1);
    memset(g_mem + p, 0, 0x30);
    int back = A(0) == 1;
    st16(p + 4, 1919); st16(p + 6, back ? 889 : 1087);
    st16(p + 12, 1919); st16(p + 14, back ? 889 : 1087);
    g_mem[p + 16] = 1; g_mem[p + 17] = 128;
    RET(0);
}
/* int sceTouchPeek(port, SceTouchData *data, nBufs): {u64 timeStamp; u32 status; u32 reportNum; report[8] × 16} */
HLE(ff082df0, sceTouchPeek) {
    uint32_t p = A(1);
    InputState in; input_get(&in);
    memset(g_mem + p, 0, 0x90);
    st64(p, rt_time_us());
    if (A(0) == 0) {
        int n = in.ntouch < 6 ? in.ntouch : 6;
        st32(p + 12, n);
        for (int i = 0; i < n; i++) {
            uint32_t r = p + 16 + 16 * i;
            g_mem[r] = in.touch[i].id; g_mem[r + 1] = 128;
            st16(r + 2, in.touch[i].x); st16(r + 4, in.touch[i].y);
        }
    }
    RET(1);
}

/* SceAvPlayer (movies): hle_avplayer.c */

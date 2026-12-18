/* HLE: savedata — SceAppUtil slots and data (sceAppUtilSaveData*) and the savedata common dialog
 * (sceSaveDataDialog*).
 *
 * Storage: "savedata0:" is out/vfs/savedata0/ (hle_io.c's VFS). Data files written by
 * sceAppUtilSaveDataDataSave land there under their own names (the game writes savedata<slot>.bin,
 * 0x8AF14 bytes, and reads it back with sceIoOpen). Slot parameters (SceAppUtilSaveDataSlotParam,
 * 0x34C bytes, the text the system's save list shows) are kept next to them in
 * sce_sys/slot<id>.bin; a slot exists iff that file exists. A mount point other than savedata0 is
 * passed as its device string ("savedata1", ...) and maps to out/vfs/<device>/ the same way.
 *
 * Dialog: there is no system UI. A dialog (sceSaveDataDialogInit) or sub-dialog (Continue) is
 * answered at once — status RUNNING, sub-status FINISHED — with "OK / YES". Exceptions: progress
 * dialogs (PROGRESS_BAR mode and SYSTEM_MSG type PROGRESS) stay RUNNING until sceSaveDataDialogSubClose
 * (the game closes them after its sceAppUtilSaveDataDataSave), and a LOAD/DELETE list with no saved
 * slot is cancelled. In list mode the slot is chosen as the most recently modified existing slot
 * (else, for SAVE, the first empty one); NOVA_SAVE_SLOT=<id> forces it. sceSaveDataDialogFinish makes
 * the main status FINISHED; Term makes it NONE.
 *
 * Layouts (SDK 3.150, checked against the game's callers sub_814248b6 / sub_81424dc6 / sub_8142392e):
 *   SceSaveDataDialogParam (0x9C): sdkVersion, commonParam (0x48), mode @0x50, dispType @0x54,
 *     fixedParam @0x58, listParam @0x5C, userMsgParam @0x60, sysMsgParam @0x64, errorCodeParam @0x68,
 *     progBarParam @0x6C, slotConfParam @0x70, mountPoint @0x74, appUserId @0x78.
 *   mode: 1 FIXED, 2 LIST, 3 USER_MSG, 4 SYSTEM_MSG, 5 ERROR_CODE, 6 PROGRESS_BAR.
 *   dispType: 1 SAVE, 2 LOAD, 3 DELETE.
 *   SceSaveDataDialogFixedParam: targetSlot {id, status, userParam, emptyParam*}.
 *   SceSaveDataDialogListParam: slotList* (SceAppUtilSaveDataSlot, 0x10 each), slotListSize, focusPos, focusId, listTitle*.
 *   SceSaveDataDialogSystemMessageParam: sysMsgType, value, targetSlot (as above).
 *   SceSaveDataDialogResult (0x38): mode, result, buttonId, slotId, slotInfo*, userdata*.
 *   SceSaveDataDialogSlotInfo: isExist, slotParam*.
 */
#include "hle.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define SCE_APPUTIL_ERROR_PARAMETER               0x80100600u
#define SCE_APPUTIL_ERROR_SAVEDATA_SLOT_NOT_FOUND 0x80100641u
#define SCE_COMMON_DIALOG_ERROR_NOT_RUNNING       0x80020403u   /* approximate */
#define SLOT_PARAM_SIZE 0x34C
#define MAX_SLOT 0x400

/* ------------------------------------------------------------------ storage */
static void mount_dev(uint32_t mp, char *dev, size_t cap) {
    const char *m = mp ? GSTR(mp) : "";
    snprintf(dev, cap, "%s", m[0] ? m : "savedata0");
    char *colon = strchr(dev, ':'); if (colon) *colon = 0;
}
/* Host path of a data file; the guest may pass "savedata0:x", "x" or "/x". */
static const char *data_path(uint32_t mp, const char *p, char *buf, size_t cap, int for_write) {
    char g[1024], dev[32];
    if (strchr(p, ':')) snprintf(g, sizeof g, "%s", p);
    else { mount_dev(mp, dev, sizeof dev); snprintf(g, sizeof g, "%s:%s", dev, p); }
    int ro;
    return vfs_host_path(g, buf, cap, for_write, &ro);
}
static const char *slot_path(uint32_t mp, uint32_t id, char *buf, size_t cap, int for_write) {
    char n[64]; snprintf(n, sizeof n, "sce_sys/slot%u.bin", id);
    return data_path(mp, n, buf, cap, for_write);
}
static int slot_exists(uint32_t mp, uint32_t id) {
    char hp[1024]; struct stat st;
    return !stat(slot_path(mp, id, hp, sizeof hp, 0), &st);
}
static time_t slot_mtime(uint32_t mp, uint32_t id) {
    char hp[1024]; struct stat st;
    return stat(slot_path(mp, id, hp, sizeof hp, 0), &st) ? 0 : st.st_mtime;
}
/* Read slot params into guest memory at dst (0x34C). Returns 0 or SLOT_NOT_FOUND. */
static uint32_t slot_read(uint32_t mp, uint32_t id, uint32_t dst) {
    char hp[1024];
    FILE *f = fopen(slot_path(mp, id, hp, sizeof hp, 0), "rb");
    if (!f) return SCE_APPUTIL_ERROR_SAVEDATA_SLOT_NOT_FOUND;
    if (dst) {
        memset(g_mem + dst, 0, SLOT_PARAM_SIZE);
        if (fread(g_mem + dst, 1, SLOT_PARAM_SIZE, f) != SLOT_PARAM_SIZE) rt_log("savedata: short slot file %s", hp);
    }
    fclose(f);
    return 0;
}
static void put_now(uint8_t *p) {                     /* SceDateTime, local time */
    time_t s = time(0); struct tm t; localtime_r(&s, &t);
    uint16_t v[6] = { (uint16_t)(t.tm_year + 1900), (uint16_t)(t.tm_mon + 1), (uint16_t)t.tm_mday,
                      (uint16_t)t.tm_hour, (uint16_t)t.tm_min, (uint16_t)t.tm_sec };
    memcpy(p, v, sizeof v); memset(p + 12, 0, 4);
}
/* Write slot params (from guest memory src, or a blank param if src is 0). */
static void slot_write(uint32_t mp, uint32_t id, uint32_t src, uint32_t size_kb) {
    uint8_t buf[SLOT_PARAM_SIZE];
    if (src) memcpy(buf, g_mem + src, sizeof buf); else memset(buf, 0, sizeof buf);
    memcpy(buf + 0, &(uint32_t){ 0 }, 4);                     /* status: AVAILABLE */
    memcpy(buf + 0x2F0, &size_kb, 4);                         /* sizeKB */
    put_now(buf + 0x2F4);                                     /* modifiedTime */
    char hp[1024];
    FILE *f = fopen(slot_path(mp, id, hp, sizeof hp, 1), "wb");
    if (!f) { rt_log("savedata: cannot write %s: %s", hp, strerror(errno)); return; }
    fwrite(buf, 1, sizeof buf, f);
    fclose(f);
}
static uint32_t dir_size_kb(uint32_t mp) {
    char hp[1024]; data_path(mp, "", hp, sizeof hp, 0);
    uint64_t total = 0;
    DIR *d = opendir(hp);
    if (d) {
        for (struct dirent *e; (e = readdir(d));) {
            char p[2048]; struct stat st;
            snprintf(p, sizeof p, "%s/%s", hp, e->d_name);
            if (!stat(p, &st) && S_ISREG(st.st_mode)) total += (uint64_t)st.st_size;
        }
        closedir(d);
    }
    return (uint32_t)((total + 1023) / 1024);
}

/* ------------------------------------------------------------------ SceAppUtil savedata */
HLE(daffe671, sceAppUtilInit) { RET(0); }
HLE(b220b00b, sceAppUtilShutdown) { RET(0); }
HLE(2db7be3b, sceAppUtilDrmOpen) { RET(0); }
HLE(6a140498, sceAppUtilDrmClose) { RET(0); }
/* int sceAppUtilSaveDataMount(const char titleId[10], const char passCode[32]) mounts another title's
 * savedata as "savedata1:". The game uses it once, to look for a PS Vita PSO2 save (PCSG90131) and grant
 * the "PSO2 Save Bonus Award". It succeeds only if out/vfs/savedata1/ exists (no such save otherwise). */
HLE(e61453b0, sceAppUtilSaveDataMount) {
    char hp[1024]; int ro; struct stat st;
    vfs_host_path("savedata1:", hp, sizeof hp, 0, &ro);
    int ok = !stat(hp, &st) && S_ISDIR(st.st_mode);
    TRACE("sceAppUtilSaveDataMount(%.10s) -> %s", GSTR(A(0)), ok ? "mounted" : "no savedata");
    RET(ok ? 0 : SCE_ERROR_ERRNO(ENOENT));
}
HLE(eb720402, sceAppUtilSaveDataUmount) { RET(0); }

/* int sceAppUtilSaveDataSlotSearch(SceAppUtilWorkBuffer *work, const SceAppUtilSaveDataSlotSearchCond *cond,
 *                                  SceAppUtilSaveDataSlotSearchResult *result, mountPoint)
 * cond: type (0 existing, 1 empty), from, range, key, order. result: hitNum, slotList* (0x10 per slot). */
HLE(e6057a85, sceAppUtilSaveDataSlotSearch) {
    uint32_t cond = A(1), res = A(2), mp = A(3);
    if (!cond || !res) { RET(SCE_APPUTIL_ERROR_PARAMETER); return; }
    uint32_t type = ld32(cond), from = ld32(cond + 4), range = ld32(cond + 8);
    uint32_t list = ld32(res + 4), hits = 0;
    for (uint32_t id = from; id < from + range && id < MAX_SLOT; id++) {
        if (slot_exists(mp, id) != (type == 0)) continue;
        if (list) {
            uint32_t e = list + 0x10 * hits;
            st32(e, id); st32(e + 4, 0); st32(e + 8, 0); st32(e + 12, 0);
        }
        hits++;
    }
    st32(res, hits);
    TRACE("sceAppUtilSaveDataSlotSearch(type %u, %u..%u) -> %u hits", type, from, from + range, hits);
    RET(0);
}
/* int sceAppUtilSaveDataSlotGetParam(slotId, SceAppUtilSaveDataSlotParam *param, mountPoint) */
HLE(93f0d89f, sceAppUtilSaveDataSlotGetParam) {
    uint32_t r = slot_read(A(2), A(0), A(1));
    TRACE("sceAppUtilSaveDataSlotGetParam(%u) -> %#x", A(0), r);
    RET(r);
}
/* int sceAppUtilSaveDataDataSave(SceAppUtilSaveDataFileSlot *slot, SceAppUtilSaveDataFile *files, fileNum,
 *                                mountPoint, SceSize *requiredSizeKB)
 * slot: id, slotParam* (0x28). file (0x40): filePath, buf, bufSize, offset (u64 @0x10), mode @0x18
 * (0 file, 1 file + truncate, 2 directory). */
HLE(607647ba, sceAppUtilSaveDataDataSave) {
    uint32_t slot = A(0), files = A(1), n = A(2), mp = A(3), req = A(4);
    if (req) st32(req, 0);
    for (uint32_t i = 0; i < n; i++) {
        uint32_t f = files + 0x40 * i;
        const char *gp = GSTR(ld32(f));
        uint32_t buf = ld32(f + 4), size = ld32(f + 8), mode = ld32(f + 0x18);
        uint64_t off = ld64(f + 0x10);
        char hp[1024];
        data_path(mp, gp, hp, sizeof hp, 1);
        if (mode == 2) { mkdir(hp, 0755); continue; }
        int fd = open(hp, O_WRONLY | O_CREAT | (mode == 1 ? O_TRUNC : 0), 0644);
        if (fd < 0) { rt_log("savedata: cannot write %s: %s", hp, strerror(errno)); RET(SCE_ERROR_ERRNO(errno)); return; }
        if (buf && size && pwrite(fd, g_mem + buf, size, (off_t)off) != (ssize_t)size)
            rt_log("savedata: short write to %s", hp);
        close(fd);
        rt_log("savedata: wrote %s (%u bytes at %llu)", hp, size, (unsigned long long)off);
    }
    if (slot) {
        uint32_t id = ld32(slot), param = ld32(slot + 4);
        if (param || !slot_exists(mp, id)) {
            slot_write(mp, id, param, dir_size_kb(mp));
            rt_log("savedata: slot %u \"%.64s\" / \"%.128s\"", id, param ? GSTR(param + 4) : "", param ? GSTR(param + 0x44) : "");
        }
    }
    RET(0);
}
/* int sceAppUtilSaveDataDataRemove(SceAppUtilSaveDataFileSlot *slot, SceAppUtilSaveDataRemoveItem *files,
 *                                  fileNum, mountPoint). item (0x2C): dataPath, mode (0 also remove the slot, 1 keep it). */
HLE(d1c6ab8e, sceAppUtilSaveDataDataRemove) {
    uint32_t slot = A(0), files = A(1), n = A(2), mp = A(3);
    int keep_slot = 0;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t f = files + 0x2C * i;
        char hp[1024];
        data_path(mp, GSTR(ld32(f)), hp, sizeof hp, 0);
        if (ld32(f + 4) == 1) keep_slot = 1;
        if (unlink(hp) && rmdir(hp)) TRACE("savedata: remove %s: %s", hp, strerror(errno));
        else rt_log("savedata: removed %s", hp);
    }
    if (slot && !keep_slot) {
        char hp[1024];
        if (!unlink(slot_path(mp, ld32(slot), hp, sizeof hp, 0))) rt_log("savedata: slot %u deleted", ld32(slot));
    }
    RET(0);
}

/* ------------------------------------------------------------------ SceSaveDataDialog */
enum { ST_NONE = 0, ST_RUNNING = 1, ST_FINISHED = 2 };
enum { M_FIXED = 1, M_LIST = 2, M_USER_MSG = 3, M_SYSTEM_MSG = 4, M_ERROR_CODE = 5, M_PROGRESS_BAR = 6 };
enum { D_SAVE = 1, D_LOAD = 2, D_DELETE = 3 };
enum { SYSMSG_PROGRESS = 5 };
static struct {
    int status, sub;
    uint32_t mode, disp, result, button, slot, mp;
} SD;

static const char *mode_name(uint32_t m) {
    static const char *n[] = { "?", "FIXED", "LIST", "USER_MSG", "SYSTEM_MSG", "ERROR_CODE", "PROGRESS_BAR" };
    return m < 7 ? n[m] : "?";
}
/* Pick a slot from a list: NOVA_SAVE_SLOT, else the most recently written existing slot, else (SAVE)
 * the first empty one. Returns -1 if there is nothing to pick. */
static int64_t list_pick(uint32_t lp) {
    uint32_t list = ld32(lp), n = ld32(lp + 4);
    const char *force = getenv("NOVA_SAVE_SLOT");
    if (force && *force) return (int64_t)strtoul(force, 0, 0);
    int64_t best = -1, empty = -1; time_t best_t = 0;
    for (uint32_t i = 0; i < n && i < 256; i++) {
        uint32_t id = ld32(list + 0x10 * i);
        time_t t = slot_mtime(SD.mp, id);
        if (t && (best < 0 || t > best_t)) { best = id; best_t = t; }
        if (!t && empty < 0) empty = id;
    }
    if (best >= 0) return best;
    return SD.disp == D_SAVE ? empty : -1;
}
static void dlg_start(uint32_t p) {
    SD.mode = ld32(p + 0x50); SD.disp = ld32(p + 0x54);
    uint32_t mpp = ld32(p + 0x74);
    SD.mp = mpp;                                     /* SceAppUtilSaveDataMountPoint*: its bytes are the device string */
    SD.result = 0; SD.button = 1; SD.sub = ST_FINISHED;
    uint32_t sys = ld32(p + 0x64), sysType = 0;
    switch (SD.mode) {
    case M_FIXED: SD.slot = ld32(ld32(p + 0x58)); break;
    case M_LIST: {
        int64_t s = list_pick(ld32(p + 0x5C));
        if (s < 0) { SD.result = 1; SD.button = 0; } else SD.slot = (uint32_t)s;
        break;
    }
    case M_SYSTEM_MSG:
        sysType = ld32(sys);
        SD.slot = ld32(sys + 8);
        if (sysType == SYSMSG_PROGRESS) SD.sub = ST_RUNNING;
        break;
    case M_PROGRESS_BAR: SD.sub = ST_RUNNING; break;
    default: break;
    }
    char sm[32] = "";
    if (SD.mode == M_SYSTEM_MSG) snprintf(sm, sizeof sm, ", sysmsg %u", sysType);
    rt_log("savedata dialog: %s (disp %u%s) slot %u -> %s", mode_name(SD.mode), SD.disp, sm, SD.slot,
           SD.sub == ST_RUNNING ? "running until closed" : SD.result ? "cancelled (no data)" : "OK/YES");
}
HLE(bf5248fa, sceSaveDataDialogInit) {
    if (SD.status == ST_RUNNING) { RET(0x80020401u); return; }      /* busy (approximate) */
    SD.status = ST_RUNNING;
    dlg_start(A(0));
    RET(0);
}
HLE(19192c8b, sceSaveDataDialogContinue) {
    if (SD.status != ST_RUNNING) { RET(SCE_COMMON_DIALOG_ERROR_NOT_RUNNING); return; }
    dlg_start(A(0));
    RET(0);
}
HLE(6e258046, sceSaveDataDialogGetStatus) { RET(SD.status); }
HLE(ba0542ca, sceSaveDataDialogGetSubStatus) { RET(SD.status == ST_RUNNING ? SD.sub : ST_NONE); }
/* int sceSaveDataDialogGetResult(SceSaveDataDialogResult *r) */
HLE(b2ff576e, sceSaveDataDialogGetResult) {
    uint32_t r = A(0);
    if (!r) { RET(SCE_APPUTIL_ERROR_PARAMETER); return; }
    st32(r, SD.mode); st32(r + 4, SD.result); st32(r + 8, SD.button); st32(r + 12, SD.slot);
    uint32_t info = ld32(r + 0x10);
    if (info) {
        uint32_t param = ld32(info + 4);
        int exist = slot_exists(SD.mp, SD.slot);
        st32(info, (uint32_t)exist);
        if (param) { if (exist) slot_read(SD.mp, SD.slot, param); else memset(g_mem + param, 0, SLOT_PARAM_SIZE); }
    }
    TRACE("sceSaveDataDialogGetResult: mode %u result %u button %u slot %u", SD.mode, SD.result, SD.button, SD.slot);
    RET(0);
}
HLE(415d6068, sceSaveDataDialogSubClose) { SD.sub = ST_FINISHED; RET(0); }
HLE(6c49924b, sceSaveDataDialogFinish) { SD.status = ST_FINISHED; SD.sub = ST_FINISHED; RET(0); }
HLE(2192a10a, sceSaveDataDialogTerm) { SD.status = ST_NONE; SD.sub = ST_NONE; RET(0); }

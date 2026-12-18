/* HLE: file I/O (SceIofilemgr / SceLibKernel sceIo*), a tiny VFS, sceClib*, asserts, FIOS overlay
 * service, AppMgr bits.
 *
 * VFS: "app0:" is a read-only overlay of rom/patch/PCSG00351 (v1.05) over rom/app/PCSG00351 (v1.00),
 * with an optional language layer on top: out/lang/<code>/ (laid out as app0, e.g. the English
 * NOVA_FileList_Vita_patch.cpk built by tools/localize_en.sh). NOVA_LANG picks <code>; unset, "en" is used
 * when out/lang/en/ exists; NOVA_LANG=original turns the layer off. The ROM is only ever opened read-only. Every other device ("savedata0:", "ux0:", "cache0:", ...)
 * maps to out/vfs/<device>/, created on demand.
 */
#include "hle.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/* app0: layers, topmost first: [out/lang/<code>], rom/patch, rom/app */
static const char *APP0[3];
static int n_app0;
static pthread_once_t app0_once = PTHREAD_ONCE_INIT;
static void app0_init(void) {
    static char lang_dir[300];
    const char *code = getenv("NOVA_LANG");
    struct stat st;
    if (!code || !*code) code = stat("out/lang/en", &st) == 0 && S_ISDIR(st.st_mode) ? "en" : "original";
    if (strcmp(code, "original")) {
        snprintf(lang_dir, sizeof lang_dir, "out/lang/%s", code);
        if (!stat(lang_dir, &st) && S_ISDIR(st.st_mode)) {
            APP0[n_app0++] = lang_dir;
            rt_log("language %s: files in %s replace the game's own", code, lang_dir);
        } else {
            rt_log("NOVA_LANG=%s: no folder %s, the game's own files are used", code, lang_dir);
        }
    }
    APP0[n_app0++] = "rom/patch/PCSG00351";
    APP0[n_app0++] = "rom/app/PCSG00351";
}
static int app0_layers(void) { pthread_once(&app0_once, app0_init); return n_app0; }

/* Map a guest path to a host path. For app0:, picks the first overlay layer where the path exists. */
const char *vfs_host_path(const char *g, char *buf, size_t cap, int for_write, int *readonly) {
    const char *colon = strchr(g, ':');
    *readonly = 0;
    if (!colon) { snprintf(buf, cap, "out/vfs/host/%s", g); return buf; }
    char dev[32]; size_t n = (size_t)(colon - g);
    if (n >= sizeof dev) n = sizeof dev - 1;
    memcpy(dev, g, n); dev[n] = 0;
    const char *rest = colon + 1;
    while (*rest == '/') rest++;
    if (!strcmp(dev, "app0")) {
        *readonly = 1;
        for (int i = 0, n = app0_layers(); i < n; i++) {
            snprintf(buf, cap, "%s/%s", APP0[i], rest);
            struct stat st;
            if (!stat(buf, &st)) return buf;
        }
        return buf;                                   /* base layer path; open fails with ENOENT */
    }
    snprintf(buf, cap, "out/vfs/%s/%s", dev, rest);
    if (for_write) {                                  /* mkdir -p of the parent */
        char tmp[1024]; snprintf(tmp, sizeof tmp, "%s", buf);
        for (char *p = tmp + 1; *p; p++)
            if (*p == '/') { *p = 0; mkdir(tmp, 0755); *p = '/'; }
    }
    return buf;
}

typedef struct { int fd; char path[1024]; } GFile;
static uint32_t std_uid[3];
static uint32_t file_uid(int fd) {
    GFile *f = calloc(1, sizeof *f);
    f->fd = fd;
    return ko_new(KO_FILE, f);
}
static GFile *gfile(uint32_t uid) {
    if (!std_uid[0]) { std_uid[0] = file_uid(0); std_uid[1] = file_uid(1); std_uid[2] = file_uid(2); }
    return ko_get(uid, KO_FILE);
}
HLE(c1727f59, sceKernelGetStdin)  { gfile(0); RET(std_uid[0]); }
HLE(e5aa625c, sceKernelGetStdout) { gfile(0); RET(std_uid[1]); }
HLE(fa5e3ada, sceKernelGetStderr) { gfile(0); RET(std_uid[2]); }

#define ERR(e) SCE_ERROR_ERRNO(e)

/* SceUID sceIoOpen(path, flags, mode) */
HLE(6c60ac61, sceIoOpen) {
    const char *g = GSTR(A(0));
    uint32_t fl = A(1);
    int wr = (fl & 3) != 1 || (fl & 0x700);
    int ro; char hp[1024];
    vfs_host_path(g, hp, sizeof hp, wr, &ro);
    if (ro && wr) { TRACE("sceIoOpen(%s, %#x) -> EROFS", g, fl); RET(ERR(EROFS)); return; }
    int of = ((fl & 3) == 1 ? O_RDONLY : (fl & 3) == 2 ? O_WRONLY : O_RDWR) |
             (fl & 0x100 ? O_APPEND : 0) | (fl & 0x200 ? O_CREAT : 0) | (fl & 0x400 ? O_TRUNC : 0) | (fl & 0x800 ? O_EXCL : 0);
    int fd = open(hp, of, 0644);
    if (fd < 0) { TRACE("sceIoOpen(%s, %#x) -> errno %d", g, fl, errno); RET(ERR(errno)); return; }
    uint32_t uid = file_uid(fd);
    snprintf(((GFile *)ko_get(uid, KO_FILE))->path, 1024, "%s", hp);
    TRACE("sceIoOpen(%s, %#x) -> %08x (%s)", g, fl, uid, hp);
    RET(uid);
}
HLE(c70b8886, sceIoClose) {
    GFile *f = gfile(A(0));
    if (!f) { RET(ERR(EBADF)); return; }
    if (f->fd > 2) close(f->fd);
    ko_del(A(0)); free(f);
    RET(0);
}
HLE(fdb32293, sceIoRead) {
    GFile *f = gfile(A(0));
    if (!f) { RET(ERR(EBADF)); return; }
    ssize_t n = read(f->fd, g_mem + A(1), A(2));
    RET(n < 0 ? ERR(errno) : (uint32_t)n);
}
HLE(34efd876, sceIoWrite) {
    GFile *f = gfile(A(0));
    if (!f) { RET(ERR(EBADF)); return; }
    ssize_t n = write(f->fd, g_mem + A(1), A(2));
    RET(n < 0 ? ERR(errno) : (uint32_t)n);
}
/* SceOff sceIoLseek(fd, SceOff offset (r2:r3), int whence ([sp])) */
HLE(99ba173e, sceIoLseek) {
    GFile *f = gfile(A(0));
    if (!f) { RET64((uint64_t)(int64_t)(int32_t)ERR(EBADF)); return; }
    off_t r = lseek(f->fd, (off_t)(((uint64_t)A(3) << 32) | A(2)), (int)A(4));
    RET64(r < 0 ? (uint64_t)(int64_t)(int32_t)ERR(errno) : (uint64_t)r);
}
/* int sceIoPread(fd, buf, nbyte, SceOff offset): the 64-bit offset does not fit in r3 -> [sp], [sp+4] */
HLE(52315ad7, sceIoPread) {
    GFile *f = gfile(A(0));
    if (!f) { RET(ERR(EBADF)); return; }
    ssize_t n = pread(f->fd, g_mem + A(1), A(2), (off_t)(((uint64_t)A(5) << 32) | A(4)));
    RET(n < 0 ? ERR(errno) : (uint32_t)n);
}
HLE(8ffff5a8, sceIoPwrite) {
    GFile *f = gfile(A(0));
    if (!f) { RET(ERR(EBADF)); return; }
    ssize_t n = pwrite(f->fd, g_mem + A(1), A(2), (off_t)(((uint64_t)A(5) << 32) | A(4)));
    RET(n < 0 ? ERR(errno) : (uint32_t)n);
}
HLE(16512f59, sceIoSyncByFd) { RET(0); }
HLE(98aced6d, sceIoSync) { RET(0); }
HLE(54abacfa, sceIoIoctl) { RET(0); }
/* int sceIoDevctl(dev, cmd, indata, inlen, outdata, outlen): zero the output (e.g. free-space queries) */
HLE(04b30cb2, sceIoDevctl) {
    TRACE("sceIoDevctl(%s, %#x)", GSTR(A(0)), A(1));
    if (A(4) && A(5)) memset(g_mem + A(4), 0, A(5));
    RET(0);
}

/* SceIoStat (0x58): mode, attr, size (u64 @8), ctime/atime/mtime (SceDateTime @0x10/0x20/0x30) */
static void put_dt(uint32_t p, time_t s) {
    struct tm t; gmtime_r(&s, &t);
    st16(p, (uint16_t)(t.tm_year + 1900)); st16(p + 2, (uint16_t)(t.tm_mon + 1)); st16(p + 4, (uint16_t)t.tm_mday);
    st16(p + 6, (uint16_t)t.tm_hour); st16(p + 8, (uint16_t)t.tm_min); st16(p + 10, (uint16_t)t.tm_sec); st32(p + 12, 0);
}
static void put_stat(uint32_t p, const struct stat *st) {
    memset(g_mem + p, 0, 0x58);
    int dir = S_ISDIR(st->st_mode);
    st32(p, (dir ? 0x1000 : 0x2000) | 0x16D);             /* SCE_S_IFDIR / SCE_S_IFREG + rwx bits */
    st32(p + 4, dir ? 0x10 : 0x20);                       /* SCE_SO_IFDIR / SCE_SO_IFREG */
    st64(p + 8, (uint64_t)st->st_size);
    put_dt(p + 0x10, st->st_ctime); put_dt(p + 0x20, st->st_atime); put_dt(p + 0x30, st->st_mtime);
}
HLE(bca5b623, sceIoGetstat) {
    int ro; char hp[1024]; struct stat st;
    vfs_host_path(GSTR(A(0)), hp, sizeof hp, 0, &ro);
    if (stat(hp, &st)) { TRACE("sceIoGetstat(%s) -> errno %d", GSTR(A(0)), errno); RET(ERR(errno)); return; }
    put_stat(A(1), &st);
    RET(0);
}
HLE(57f8cd25, sceIoGetstatByFd) {
    GFile *f = gfile(A(0)); struct stat st;
    if (!f || fstat(f->fd, &st)) { RET(ERR(EBADF)); return; }
    put_stat(A(1), &st);
    RET(0);
}
HLE(29482f7f, sceIoChstat) { RET(0); }
HLE(9670d39f, sceIoMkdir) {
    int ro; char hp[1024];
    vfs_host_path(GSTR(A(0)), hp, sizeof hp, 1, &ro);
    if (ro) { RET(ERR(EROFS)); return; }
    RET(mkdir(hp, 0755) ? ERR(errno) : 0);
}
HLE(e9f91ec8, sceIoRmdir) {
    int ro; char hp[1024];
    vfs_host_path(GSTR(A(0)), hp, sizeof hp, 0, &ro);
    RET(ro ? ERR(EROFS) : rmdir(hp) ? ERR(errno) : 0);
}
HLE(e20ed0f3, sceIoRemove) {
    int ro; char hp[1024];
    vfs_host_path(GSTR(A(0)), hp, sizeof hp, 0, &ro);
    RET(ro ? ERR(EROFS) : unlink(hp) ? ERR(errno) : 0);
}
HLE(f737e369, sceIoRename) {
    int ro1, ro2; char a[1024], b[1024];
    vfs_host_path(GSTR(A(0)), a, sizeof a, 0, &ro1);
    vfs_host_path(GSTR(A(1)), b, sizeof b, 1, &ro2);
    RET(ro1 || ro2 ? ERR(EROFS) : rename(a, b) ? ERR(errno) : 0);
}
/* Directories are listed at open time into a snapshot. app0: is the union of its overlay layers (an entry in
 * the patch layer hides the same name in the base layer): the game finds its CPKs by listing app0:, and
 * NOVA_FileList_Vita.cpk / _movie.cpk only exist in the base layer. */
typedef struct { int n, i; char (*name)[256]; char (*host)[1024]; } GDir;
static void gdir_add(GDir *d, const char *dir, int *cap) {
    DIR *h = opendir(dir);
    if (!h) return;
    for (struct dirent *e; (e = readdir(h));) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        int dup = 0;
        for (int k = 0; k < d->n && !dup; k++) dup = !strcmp(d->name[k], e->d_name);
        if (dup) continue;
        if (d->n == *cap) {
            *cap = *cap ? *cap * 2 : 32;
            d->name = realloc(d->name, (size_t)*cap * sizeof *d->name);
            d->host = realloc(d->host, (size_t)*cap * sizeof *d->host);
        }
        snprintf(d->name[d->n], sizeof d->name[0], "%s", e->d_name);
        snprintf(d->host[d->n], sizeof d->host[0], "%s/%s", dir, e->d_name);
        d->n++;
    }
    closedir(h);
}
HLE(a9283dd0, sceIoDopen) {
    const char *g = GSTR(A(0));
    int ro, cap = 0, found = 0; char hp[1024];
    GDir *d = calloc(1, sizeof *d);
    if (!strncmp(g, "app0:", 5)) {
        const char *rest = g + 5;
        while (*rest == '/') rest++;
        for (int i = 0, n = app0_layers(); i < n; i++) {
            snprintf(hp, sizeof hp, "%s/%s", APP0[i], rest);
            size_t l = strlen(hp);
            while (l && hp[l - 1] == '/') hp[--l] = 0;
            struct stat st;
            if (!stat(hp, &st) && S_ISDIR(st.st_mode)) { found = 1; gdir_add(d, hp, &cap); }
        }
    } else {
        vfs_host_path(g, hp, sizeof hp, 0, &ro);
        struct stat st;
        if (!stat(hp, &st) && S_ISDIR(st.st_mode)) { found = 1; gdir_add(d, hp, &cap); }
    }
    if (!found) {
        free(d);
        TRACE("sceIoDopen(%s) -> errno %d", g, ENOENT);
        RET(ERR(ENOENT));
        return;
    }
    TRACE("sceIoDopen(%s) -> %d entries", g, d->n);
    RET(ko_new(KO_DIR, d));
}
/* int sceIoDread(fd, SceIoDirent *dir): > 0 while entries remain */
HLE(9c8b6624, sceIoDread) {
    GDir *d = ko_get(A(0), KO_DIR);
    if (!d) { RET(ERR(EBADF)); return; }
    if (d->i >= d->n) { RET(0); return; }
    struct stat st;
    memset(g_mem + A(1), 0, 0x160);
    if (!stat(d->host[d->i], &st)) put_stat(A(1), &st);
    snprintf((char *)g_mem + A(1) + 0x58, 256, "%s", d->name[d->i]);
    d->i++;
    RET(1);
}
HLE(422a221a, sceIoDclose) {
    GDir *d = ko_get(A(0), KO_DIR);
    if (!d) { RET(ERR(EBADF)); return; }
    free(d->name); free(d->host); ko_del(A(0)); free(d);
    RET(0);
}

/* ------------------------------------------------------------------ printf over guest arguments */
size_t guest_format(Cpu *c, char *out, size_t cap, const char *fmt, int argi) {
    size_t o = 0;
#define NEXT32() ((uint32_t)A(argi++))
#define PUT(...) do { int _n = snprintf(out + o, o < cap ? cap - o : 0, __VA_ARGS__); if (_n > 0) o += (size_t)_n; } while (0)
    for (const char *p = fmt; *p; p++) {
        if (*p != '%') { if (o + 1 < cap) out[o] = *p; o++; continue; }
        char spec[32]; int k = 0;
        spec[k++] = '%';
        p++;
        while (*p && strchr("-+ #0", *p) && k < 20) spec[k++] = *p++;
        if (*p == '*') { k += snprintf(spec + k, sizeof spec - k, "%d", (int)NEXT32()); p++; }
        else while (*p >= '0' && *p <= '9' && k < 24) spec[k++] = *p++;
        if (*p == '.') {
            spec[k++] = *p++;
            if (*p == '*') { k += snprintf(spec + k, sizeof spec - k, "%d", (int)NEXT32()); p++; }
            else while (*p >= '0' && *p <= '9' && k < 28) spec[k++] = *p++;
        }
        int ll = 0;
        while (*p && strchr("hlLqjzt", *p)) { if (*p == 'l' && p[1] == 'l') { ll = 1; p++; } else if (*p == 'L' || *p == 'q' || *p == 'j') ll = 1; p++; }
        char conv = *p;
        if (!conv) break;
        if (strchr("diouxXc", conv)) {
            if (ll) {
                if (argi & 1) argi++;
                uint64_t lo = NEXT32(), hi = NEXT32(), v = hi << 32 | lo;
                spec[k++] = 'l'; spec[k++] = 'l'; spec[k++] = conv; spec[k] = 0;
                PUT(spec, v);
            } else {
                uint32_t v = NEXT32();
                spec[k++] = conv; spec[k] = 0;
                if (conv == 'd' || conv == 'i') PUT(spec, (int32_t)v); else PUT(spec, v);
            }
        } else if (strchr("fFeEgGaA", conv)) {
            if (argi & 1) argi++;
            uint64_t lo = NEXT32(), hi = NEXT32(), bits = hi << 32 | lo;
            double d; memcpy(&d, &bits, 8);
            spec[k++] = conv; spec[k] = 0;
            PUT(spec, d);
        } else if (conv == 's') {
            uint32_t a = NEXT32();
            spec[k++] = 's'; spec[k] = 0;
            PUT(spec, GSTR(a));
        } else if (conv == 'p') {
            PUT("0x%08x", NEXT32());
        } else if (conv == 'n') {
            st32(NEXT32(), (uint32_t)o);
        } else if (conv == '%') {
            PUT("%%");
        } else {
            PUT("%%%c", conv);
        }
    }
    if (cap) out[o < cap ? o : cap - 1] = 0;
    return o;
#undef NEXT32
#undef PUT
}
HLE(fa26bc62, sceClibPrintf) {
    char buf[4096];
    guest_format(c, buf, sizeof buf, GSTR(A(0)), 1);
    fputs(buf, stdout); fflush(stdout);
    RET(strlen(buf));
}
HLE(8cba03d5, sceClibSnprintf) {
    char buf[8192];
    size_t n = guest_format(c, buf, sizeof buf, GSTR(A(2)), 3);
    uint32_t cap = A(1);
    if (cap) { size_t m = n < cap - 1 ? n : cap - 1; memcpy(g_mem + A(0), buf, m); g_mem[A(0) + m] = 0; }
    RET(n);
}
HLE(632980d7, sceClibMemset) { memset(g_mem + A(0), (int)A(1), A(2)); RET(A(0)); }
/* int sceDbgAssertionHandler(file, line, stop, component, msg, ...) */
HLE(1af3678b, sceDbgAssertionHandler) {
    char buf[2048];
    guest_format(c, buf, sizeof buf, GSTR(A(4)), 5);
    rt_fatal(c, "guest assertion: %s:%u [%s] %s", GSTR(A(0)), A(1), GSTR(A(3)), buf);
}

/* ------------------------------------------------------------------ FIOS overlay service (SceFios2User)
 * libfios2 asks the kernel side to resolve overlays; with none registered, a path resolves to itself. */
/* int sceFiosOverlayResolveWithRangeSync02(pid, resolveFlag, inPath, outPath, maxPath, rangeStart, rangeEnd) */
HLE(61c4aac4, sceFiosOverlayResolveWithRangeSync02) {
    uint32_t out = A(3), max = A(4);
    if (out && max) { snprintf((char *)g_mem + out, max, "%s", GSTR(A(2))); }
    RET(0);
}
HLE(f5c1f928, sceFiosOverlayGetRecommendedScheduler02) { if (A(2)) st32(A(2), 0); RET(0); }
HLE(1dd808d1, sceFiosOverlayGetList02) { if (A(3)) st32(A(3), 0); RET(0); }
HLE(70321220, sceFiosOverlayThreadSetDisabled02) { RET(0); }
HLE(6c4be9cd, sceFiosOverlayAddForProcess02) { RET(SCE_KERNEL_ERROR_ERROR); }
HLE(e5d1b6f5, sceFiosOverlayRemoveForProcess02) { RET(0); }
HLE(ab7b4213, sceFiosOverlayGetInfoForProcess02) { RET(SCE_KERNEL_ERROR_ERROR); }
HLE(ca388053, sceFiosOverlayModifyForProcess02) { RET(SCE_KERNEL_ERROR_ERROR); }

/* ------------------------------------------------------------------ AppMgr */
HLE(5e86319a, _sceAppMgrGetAppState) { if (A(0) && A(1)) memset(g_mem + A(0), 0, A(1)); RET(0); }
HLE(10b5765f, sceAppMgrReceiveSystemEvent) { RET(0x80800002u); }    /* no event pending */

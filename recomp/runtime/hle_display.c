/* HLE: SceDisplay — a 59.94 Hz vblank clock, vblank-start callbacks, the current framebuffer.
 *
 * A host thread ticks the vblank counter at the Vita's refresh rate (59.94005 Hz). Each tick wakes
 * sceDisplayWaitVblankStart* waiters and notifies the kernel callbacks registered with
 * sceDisplayRegisterVblankStartCallback; those run on their owner thread in its next *CB wait (the game's
 * VSync thread loops on sceDisplayWaitVblankStartCB).
 * sceDisplaySetFrameBuf records the framebuffer; the presenter (present.c) shows it at each vblank.
 */
#include "hle.h"
#include "display.h"
#include <string.h>
#include <time.h>

#define REFRESH_HZ 59.94005
static pthread_mutex_t vb_m = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t vb_cv = PTHREAD_COND_INITIALIZER;
static uint64_t vb_count;
static uint32_t vb_cbs[16];
static pthread_once_t vb_once = PTHREAD_ONCE_INIT;

static pthread_mutex_t fb_m = PTHREAD_MUTEX_INITIALIZER;
static DisplayFb fb_cur, fb_pending;
static int fb_pending_valid;
static uint64_t fb_flips;
uint64_t display_flip_count(void) { return __atomic_load_n(&fb_flips, __ATOMIC_RELAXED); }

void display_get_fb(DisplayFb *out) { pthread_mutex_lock(&fb_m); *out = fb_cur; pthread_mutex_unlock(&fb_m); }
uint64_t display_vblank_count(void) { pthread_mutex_lock(&vb_m); uint64_t v = vb_count; pthread_mutex_unlock(&vb_m); return v; }

/* NOVA_FBDUMP=600,1200: write the displayed framebuffer at those vblanks to build/fb_<n>.ppm */
static void fb_dump(uint64_t n) {
    static const char *spec; static int init;
    if (!init) { spec = getenv("NOVA_FBDUMP"); init = 1; }
    if (!spec) return;
    char key[24]; snprintf(key, sizeof key, "%llu", (unsigned long long)n);
    const char *p = spec; size_t kl = strlen(key); int hit = 0;
    while ((p = strstr(p, key))) { if ((p == spec || p[-1] == ',') && (p[kl] == ',' || !p[kl])) { hit = 1; break; } p += kl; }
    if (!hit) return;
    DisplayFb f; display_get_fb(&f);
    if (!f.base || !f.width) { rt_log("fbdump %llu: no framebuffer", (unsigned long long)n); return; }
    char path[64]; snprintf(path, sizeof path, "build/fb_%llu.ppm", (unsigned long long)n);
    FILE *o = fopen(path, "wb");
    if (!o) return;
    fprintf(o, "P6 %u %u 255\n", f.width, f.height);
    for (uint32_t y = 0; y < f.height; y++)
        for (uint32_t x = 0; x < f.width; x++) fwrite(g_mem + f.base + 4 * ((size_t)y * f.pitch + x), 1, 3, o);
    fclose(o);
    rt_log("fbdump: %s (%ux%u @ %08x)", path, f.width, f.height, f.base);
}

static void *vblank_thread(void *arg) {
    (void)arg;
    pthread_setname_np("vblank");
    const uint64_t period_ns = (uint64_t)(1e9 / REFRESH_HZ);
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    uint64_t next = (uint64_t)t.tv_sec * 1000000000ull + t.tv_nsec;
    for (;;) {
        next += period_ns;
        clock_gettime(CLOCK_MONOTONIC, &t);
        uint64_t now = (uint64_t)t.tv_sec * 1000000000ull + t.tv_nsec;
        if (next > now) { struct timespec d = { (time_t)((next - now) / 1000000000ull), (long)((next - now) % 1000000000ull) }; nanosleep(&d, 0); }
        else if (now - next > 10 * period_ns) next = now;              /* host stalled: resync */
        pthread_mutex_lock(&fb_m);
        if (fb_pending_valid) { fb_cur = fb_pending; fb_pending_valid = 0; }  /* SetFrameBuf(…, NEXTFRAME) */
        pthread_mutex_unlock(&fb_m);
        pthread_mutex_lock(&vb_m);
        vb_count++;
        uint32_t cbs[16]; memcpy(cbs, vb_cbs, sizeof cbs);
        pthread_cond_broadcast(&vb_cv);
        pthread_mutex_unlock(&vb_m);
        for (int i = 0; i < 16; i++) if (cbs[i]) kcb_notify(cbs[i], 0);
        fb_dump(vb_count);
        present_vblank();
    }
    return 0;
}
static void vb_start(void) {
    pthread_t th; pthread_create(&th, 0, vblank_thread, 0); pthread_detach(th);
}
void display_init(void) { pthread_once(&vb_once, vb_start); }

static void wait_vblanks(Cpu *c, int n, int cb) {
    display_init();
    if (cb) kcb_process(c);
    pthread_mutex_lock(&vb_m);
    uint64_t target = vb_count + n;
    while (vb_count < target) pthread_cond_wait(&vb_cv, &vb_m);
    pthread_mutex_unlock(&vb_m);
    if (cb) kcb_process(c);
}
HLE(5795e898, sceDisplayWaitVblankStart) { wait_vblanks(c, 1, 0); RET(0); }
HLE(78b41b92, sceDisplayWaitVblankStartCB) { wait_vblanks(c, 1, 1); RET(0); }

HLE(6bdf4c4d, sceDisplayRegisterVblankStartCallback) {
    display_init();
    pthread_mutex_lock(&vb_m);
    for (int i = 0; i < 16; i++) if (!vb_cbs[i]) { vb_cbs[i] = A(0); break; }
    pthread_mutex_unlock(&vb_m);
    TRACE("sceDisplayRegisterVblankStartCallback(%08x)", A(0));
    RET(0);
}
HLE(98436a80, sceDisplayUnregisterVblankStartCallback) {
    pthread_mutex_lock(&vb_m);
    for (int i = 0; i < 16; i++) if (vb_cbs[i] == A(0)) vb_cbs[i] = 0;
    pthread_mutex_unlock(&vb_m);
    RET(0);
}
HLE(a08ca60d, sceDisplayGetRefreshRate) {
    float f = (float)REFRESH_HZ; uint32_t u; memcpy(&u, &f, 4);
    if (A(0)) st32(A(0), u);
    RET(0);
}
/* int sceDisplaySetFrameBuf(const SceDisplayFrameBuf *p, int sync): p = {size, base, pitch, pixelformat,
 * width, height}; sync 0 = immediate, 1 = at the next vblank */
HLE(7a410b64, sceDisplaySetFrameBuf) {
    display_init();
    uint32_t p = A(0);
    DisplayFb f = { 0 };
    if (p) { f.base = ld32(p + 4); f.pitch = ld32(p + 8); f.format = ld32(p + 12); f.width = ld32(p + 16); f.height = ld32(p + 20); }
    static int logged;
    __atomic_fetch_add(&fb_flips, 1, __ATOMIC_RELAXED);
    if (!logged++) rt_log("sceDisplaySetFrameBuf(base=%08x pitch=%u fmt=%#x %ux%u sync=%u)", f.base, f.pitch, f.format, f.width, f.height, A(1));
    pthread_mutex_lock(&fb_m);
    if (A(1) == 1) { fb_pending = f; fb_pending_valid = 1; }
    else { fb_cur = f; fb_pending_valid = 0; }
    pthread_mutex_unlock(&fb_m);
    RET(0);
}

/* default presenter: none (headless); present.c overrides it when built with a window */
__attribute__((weak)) void present_vblank(void) {}

/* Frame-rate target (RESEARCH.md §30). The game's init (sub_8178c3e4, 0x8178c5f4) stores 30 into the timing
 * object's target at +0xCC; the frame limiter sub_81a24692 then waits 60/target vblanks per frame and derives
 * the game's time step from the vblanks that really elapsed. lift.py hooks that store to call this:
 * Default 60 (the engine derives its per-frame steps from the target, RESEARCH.md §30); NOVA_FPS=30 (or 0) keeps the
 * game's own value, NOVA_FPS=20/15 lower it. */
/* the frame-rate target now in force (timing object *0x82474314 + 0xCC), 0 before the game creates it; for the overlay */
unsigned display_fps_target(void) {
    uint32_t o = ld32(0x82474314u);
    return o ? ld32(o + 0xCC) : 0;
}
/* settings menu (settings.h): 60 or 30, written into the timing object at once (the limiter reads it every frame) and
 * used by rt_target_fps if the game has not created that object yet */
static int fps_menu = -1;
void display_set_fps_target(unsigned fps) {
    fps_menu = fps < 15 ? 15 : fps > 60 ? 60 : (int)fps;
    uint32_t o = ld32(0x82474314u);
    if (o) st32(o + 0xCC, (uint32_t)fps_menu);
    rt_log("frame-rate target: %d fps (settings menu)", fps_menu);
}
uint32_t rt_target_fps(uint32_t game) {
    if (fps_menu > 0) return (uint32_t)fps_menu;
    const char *e = getenv("NOVA_FPS");
    int v = e && *e ? atoi(e) : 60;
    if (v <= 0) { rt_log("frame-rate target: %u fps (game default)", game); return game; }
    if (v < 15) v = 15;
    if (v > 60) v = 60;
    rt_log("frame-rate target: %d fps (%s; the game's own %u)", v, e && *e ? "NOVA_FPS" : "default", game);
    return (uint32_t)v;
}

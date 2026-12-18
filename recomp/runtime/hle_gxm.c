/* HLE: SceGxm — state tracking, display queue, shader patcher, textures, transfers.
 *
 * Rendering itself goes to a backend through gxm_backend_* (gxm.h); the default backend does nothing,
 * so draws are tracked but produce no pixels. Everything else is implemented so that the game's own
 * frame pacing works: notifications are written at EndScene, the display queue runs the game's
 * callback on a guest thread, sync objects need no waiting, and transfers (copy/downscale) are done
 * on the CPU. An async backend (gxm_vk.cpp) writes colour surfaces to guest memory after EndScene;
 * gxm_backend_sync lands them before the display queue flips, at sceGxmFinish and before transfers.
 *
 * Guest struct layouts used here (sizes are the SDK's):
 *   SceGxmTexture (16 bytes; hardware-like where known):
 *     w0: vaddr 1-3, uaddr 4-6, mip filter 7, min filter 8-9, mag filter 10-11, mip count 15-18 (min(15, mipCount - 1),
 *         so 15 = "no mip chain"), lod bias 19-24 (31 = 0.0, steps of 1/8), gamma 25-26 (value >> 27),
 *         format bit 31 0 (format >> 31). Init sets clamp addressing and lod bias 31, as GXM does.
 *     w1: height-1 0-11, width-1 12-23, base format 24-28, type 29-31 (type >> 29)
 *     w2: data address
 *     w3: byte stride 0-19 (linear strided), swizzle 28-30 ((format >> 12) & 7)
 *   SceGxmColorSurface (48 bytes): +0 format, +4 type, +8 scale mode, +12 output register size,
 *     +16 width, +20 height, +24 stride (pixels), +28 data, +32 magic 'CSRF' (0 = disabled)
 *   SceGxmDepthStencilSurface (20 bytes): +0 format | type, +4 depth data, +8 stencil data,
 *     +12 background depth (float), +16 stride (samples) | force load << 30 | force store << 31
 *   SceGxmPrecomputedDraw (44): +0 vprog, +4 prim, +8 index type, +12 indices, +16 count,
 *     +20 instances (index wrap), +24 stream block (16 × u32)
 *   SceGxmPrecomputedVertexState (28) / FragmentState (36): +0 program, +4 memory block
 *     (16 textures × 16 bytes, then 16 uniform buffers × u32), +8 default uniform buffer
 */
#include "hle.h"
#include "gxm.h"
#include "display.h"
#include <math.h>
#include <string.h>

/* ------------------------------------------------------------------ handles */
#define HANDLE_BASE 0xF1000000u
#define HANDLE_MAX  65536
static struct { int type; void *p; } hs[HANDLE_MAX];
static uint32_t h_next = 1;
static pthread_mutex_t h_m = PTHREAD_MUTEX_INITIALIZER;
static uint32_t handle_new(int type, void *p) {
    pthread_mutex_lock(&h_m);
    for (uint32_t n = 0; n < HANDLE_MAX - 1; n++) {
        uint32_t i = 1 + (h_next - 1 + n) % (HANDLE_MAX - 1);
        if (!hs[i].type) {
            hs[i].type = type; hs[i].p = p; h_next = i + 1;
            pthread_mutex_unlock(&h_m);
            return HANDLE_BASE + 0x10 * i;
        }
    }
    pthread_mutex_unlock(&h_m);
    rt_fatal(0, "GXM handle table full");
}
void *gxm_handle_get(uint32_t h, int type) {
    uint32_t i = (h - HANDLE_BASE) / 0x10;
    if (h < HANDLE_BASE || i >= HANDLE_MAX || hs[i].type != type) return 0;
    return hs[i].p;
}
static void handle_free(uint32_t h) {
    uint32_t i = (h - HANDLE_BASE) / 0x10;
    if (h >= HANDLE_BASE && i < HANDLE_MAX) { free(hs[i].p); hs[i].type = 0; hs[i].p = 0; }
}

/* ------------------------------------------------------------------ backend (null by default) */
__attribute__((weak)) void gxm_backend_begin_scene(const GxmScene *s) { (void)s; }
__attribute__((weak)) void gxm_backend_draw(const GxmState *st, uint32_t prim, uint32_t it, uint32_t idx, uint32_t n, uint32_t inst) {
    (void)st; (void)prim; (void)it; (void)idx; (void)n; (void)inst;
}
__attribute__((weak)) void gxm_backend_end_scene(const GxmScene *s) { (void)s; }
__attribute__((weak)) void gxm_backend_flush(void) {}
__attribute__((weak)) void gxm_backend_mem_written(uint32_t addr, uint32_t size) { (void)addr; (void)size; }
__attribute__((weak)) void gxm_backend_sync(void) {}
__attribute__((weak)) void gxm_backend_describe(char *out, unsigned cap) { snprintf(out, cap, "GXM: null backend (no rendering)"); }
static uint64_t g_scenes_done;
unsigned long long gxm_scene_count(void) { return __atomic_load_n(&g_scenes_done, __ATOMIC_RELAXED); }

/* ------------------------------------------------------------------ init, display queue */
static struct {
    int init;
    uint32_t dq_cb, dq_size, dq_max;
    uint32_t notif_region;
    /* display queue: ring of entries; callback data copies live in guest memory */
    pthread_mutex_t m; pthread_cond_t cv;
    uint32_t slots, head, tail, data_base;
    GThread *dq_thread;
    uint64_t frames;
} G = { .m = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER };
#define DQ_SLOTS 8

static void dq_main(GThread *t) {
    Cpu *c = &t->cpu;
    for (;;) {
        pthread_mutex_lock(&G.m);
        while (G.head == G.tail) pthread_cond_wait(&G.cv, &G.m);
        uint32_t slot = G.head % DQ_SLOTS;
        pthread_mutex_unlock(&G.m);
        /* the new buffer's scenes must be in guest memory before the game's callback flips to it (async backend) */
        gxm_backend_sync();
        if (G.dq_cb) rt_guest_call(c, G.dq_cb, G.data_base + slot * G.dq_size, 0, 0, 0);
        pthread_mutex_lock(&G.m);
        G.head++; G.frames++;
        pthread_cond_broadcast(&G.cv);
        pthread_mutex_unlock(&G.m);
    }
}

/* int sceGxmInitialize(const SceGxmInitializeParams *p): {flags, displayQueueMaxPendingCount,
 * displayQueueCallback, displayQueueCallbackDataSize, parameterBufferSize} */
HLE(b0f1e4ec, sceGxmInitialize) {
    uint32_t p = A(0);
    if (G.init) { RET(0x805B0001u); return; }
    G.init = 1;
    G.dq_max = ld32(p + 4); G.dq_cb = ld32(p + 8); G.dq_size = (ld32(p + 12) + 15) & ~15u;
    if (!G.dq_max) G.dq_max = 1;
    if (G.dq_max > DQ_SLOTS - 1) G.dq_max = DQ_SLOTS - 1;
    G.notif_region = gmem_alloc(0x1000, 0x1000, "SceGxmNotificationRegion", 0);
    G.data_base = gmem_alloc(DQ_SLOTS * (G.dq_size ? G.dq_size : 16), 16, "SceGxmDisplayQueue", 0);
    G.dq_thread = thread_create("SceGxmDisplayQueue", 0, 0x10000100u, 0x10000, 0);
    thread_start_host(G.dq_thread, dq_main);
    display_init();
    rt_log("sceGxmInitialize(maxPending=%u, callback=%08x, dataSize=%u, pbSize=%#x)", G.dq_max, G.dq_cb, ld32(p + 12), ld32(p + 16));
    RET(0);
}
/* int sceGxmDisplayQueueAddEntry(oldBuffer, newBuffer, const void *callbackData) */
HLE(ec5c26b5, sceGxmDisplayQueueAddEntry) {
    pthread_mutex_lock(&G.m);
    while (G.tail - G.head >= G.dq_max) pthread_cond_wait(&G.cv, &G.m);
    uint32_t slot = G.tail % DQ_SLOTS;
    if (G.dq_size && A(2)) memcpy(g_mem + G.data_base + slot * G.dq_size, g_mem + A(2), G.dq_size);
    G.tail++;
    pthread_cond_broadcast(&G.cv);
    pthread_mutex_unlock(&G.m);
    RET(0);
}
HLE(3d25fce9, sceGxmPadHeartbeat) { RET(0); }
HLE(0733d8ae, sceGxmFinish) {
    gxm_backend_sync();
    pthread_mutex_lock(&G.m);                           /* also drain the display queue */
    while (G.head != G.tail) pthread_cond_wait(&G.cv, &G.m);
    pthread_mutex_unlock(&G.m);
    RET(0);
}
HLE(8bde825a, sceGxmGetNotificationRegion) { RET(G.notif_region); }
/* Notifications are written at EndScene: every input of a scene has been copied by then (deferred draws), so the
 * buffers they guard may be reused. Only the colour surface's guest copy lags behind (async backend). This does NOT
 * wait for it: Aska::Render calls this about 7 times per frame, and a GPU drain there brought back the synchronous
 * cost (RESEARCH.md §32). Nothing seen reads a render target on the CPU; the display queue, Finish and transfers sync. */
HLE(9f448e79, sceGxmNotificationWait) { RET(0); }
static void notify(uint32_t n) { if (n && ld32(n)) st32(ld32(n), ld32(n + 4)); }

HLE(c61e34fc, sceGxmMapMemory) { RET(0); }
HLE(828c68e8, sceGxmUnmapMemory) { RET(0); }
HLE(fa437510, sceGxmMapVertexUsseMemory) { if (A(2)) st32(A(2), A(0)); RET(0); }
HLE(008402c6, sceGxmMapFragmentUsseMemory) { if (A(2)) st32(A(2), A(0)); RET(0); }
HLE(099134f5, sceGxmUnmapVertexUsseMemory) { RET(0); }
HLE(80ccedbb, sceGxmUnmapFragmentUsseMemory) { RET(0); }
HLE(6a6013e1, sceGxmSyncObjectCreate) { if (A(0)) st32(A(0), handle_new(GH_SYNC, calloc(1, 4))); RET(0); }
HLE(889ae88c, sceGxmSyncObjectDestroy) { handle_free(A(0)); RET(0); }

/* ------------------------------------------------------------------ contexts */
typedef struct {
    GxmState st;
    GxmScene scene;
    int in_scene;
    uint32_t ring, ring_size, ring_off;  /* default uniform buffer reservations */
    uint64_t draws, scenes;
} Ctx;
#define RING_SIZE (8u << 20)
static Ctx *ctx_of(Cpu *c) { return gxm_handle_get(A(0), GH_CONTEXT); }

/* int sceGxmCreateContext(const SceGxmContextParams *params, SceGxmContext **context) */
HLE(e84ce5b4, sceGxmCreateContext) {
    Ctx *x = calloc(1, sizeof *x);
    x->ring_size = RING_SIZE;
    x->ring = gmem_alloc(RING_SIZE, 0x100, "SceGxmContextUniforms", 0);
    /* SDK defaults (raw SceGxm enum values): fragment program ENABLED (0), depth write ENABLED (0),
     * depth func ALWAYS, stencil func ALWAYS with KEEP ops and 0xFF masks */
    for (int i = 0; i < 2; i++) {
        x->st.frag_enable[i] = 0; x->st.depth_write[i] = 0;
        x->st.depth_func[i] = 0x01C00000u;
        x->st.stencil_func[i][0] = 0x0E000000u; x->st.stencil_func[i][4] = x->st.stencil_func[i][5] = 0xFF;
    }
    uint32_t h = handle_new(GH_CONTEXT, x);
    st32(A(1), h);
    rt_log("sceGxmCreateContext -> %08x", h);
    RET(0);
}
HLE(eddc5fb2, sceGxmDestroyContext) { handle_free(A(0)); RET(0); }

static uint32_t ub_size(uint32_t prog_handle, int vertex) {
    uint32_t gxp = 0;
    if (vertex) { GxmVertexProgram *v = gxm_handle_get(prog_handle, GH_VPROG); if (v) gxp = v->gxp; }
    else { GxmFragmentProgram *f = gxm_handle_get(prog_handle, GH_FPROG); if (f) gxp = f->gxp; }
    return gxp ? ld32(gxp + GXP_DEFAULT_UB_COUNT) * 4 : 0;
}
static uint32_t ring_reserve(Ctx *x, uint32_t size) {
    size = (size + 15) & ~15u;
    if (!size) size = 16;
    if (x->ring_off + size > x->ring_size) { gxm_backend_flush(); x->ring_off = 0; }   /* held draws still read the old data */
    uint32_t a = x->ring + x->ring_off;
    x->ring_off += size;
    return a;
}
HLE(97118913, sceGxmReserveVertexDefaultUniformBuffer) {
    Ctx *x = ctx_of(c);
    if (!x) { RET(0x805B0003u); return; }
    x->st.vdefub = ring_reserve(x, ub_size(x->st.vprog, 1));
    st32(A(1), x->st.vdefub);
    RET(0);
}
HLE(7b1fabb6, sceGxmReserveFragmentDefaultUniformBuffer) {
    Ctx *x = ctx_of(c);
    if (!x) { RET(0x805B0003u); return; }
    x->st.fdefub = ring_reserve(x, ub_size(x->st.fprog, 0));
    st32(A(1), x->st.fdefub);
    RET(0);
}
HLE(a824eb24, sceGxmSetFragmentDefaultUniformBuffer) { Ctx *x = ctx_of(c); if (x) x->st.fdefub = A(1); RET(0); }
HLE(c68015e4, sceGxmSetVertexUniformBuffer) { Ctx *x = ctx_of(c); if (x && A(1) < 16) x->st.vub[A(1)] = A(2); RET(0); }
HLE(31ff8abd, sceGxmSetVertexProgram) { Ctx *x = ctx_of(c); if (x) x->st.vprog = A(1); }
HLE(ad2f48d9, sceGxmSetFragmentProgram) { Ctx *x = ctx_of(c); if (x) x->st.fprog = A(1); }
HLE(895df2e9, sceGxmSetVertexStream) { Ctx *x = ctx_of(c); if (x && A(1) < 16) x->st.vstream[A(1)] = A(2); RET(0); }
HLE(9eb4380f, sceGxmSetVertexTexture) {
    Ctx *x = ctx_of(c);
    if (x && A(1) < 16 && A(2)) memcpy(x->st.vtex[A(1)], g_mem + A(2), 16);
    RET(0);
}
HLE(29c34df5, sceGxmSetFragmentTexture) {
    Ctx *x = ctx_of(c);
    if (x && A(1) < 16 && A(2)) memcpy(x->st.ftex[A(1)], g_mem + A(2), 16);
    RET(0);
}
/* void sceGxmSetViewport(ctx, float xOffset, xScale, yOffset, yScale, zOffset, zScale): floats in s0-s5 */
HLE(3eb3380b, sceGxmSetViewport) { Ctx *x = ctx_of(c); if (x) for (int i = 0; i < 6; i++) x->st.viewport[i] = c->f.s[i]; }
HLE(814f61eb, sceGxmSetViewportEnable) { Ctx *x = ctx_of(c); if (x) x->st.viewport_enable = A(1); }
HLE(70c86868, sceGxmSetRegionClip) {
    Ctx *x = ctx_of(c);
    if (x) { x->st.region_mode = A(1); x->st.region[0] = A(2); x->st.region[1] = A(3); x->st.region[2] = A(4); x->st.region[3] = A(5); }
}
HLE(e1ca72ae, sceGxmSetCullMode) { Ctx *x = ctx_of(c); if (x) x->st.cull = A(1); }
HLE(0de9aeb7, sceGxmSetTwoSidedEnable) { Ctx *x = ctx_of(c); if (x) x->st.two_sided = A(1); }
#define FB_SET(nid, name, field, side) HLE(nid, name) { Ctx *x = ctx_of(c); if (x) x->st.field[side] = A(1); }
FB_SET(14bd831f, sceGxmSetFrontDepthFunc, depth_func, 0)
FB_SET(b042a4d2, sceGxmSetBackDepthFunc, depth_func, 1)
FB_SET(f32cbf34, sceGxmSetFrontDepthWriteEnable, depth_write, 0)
FB_SET(c18b706b, sceGxmSetBackDepthWriteEnable, depth_write, 1)
FB_SET(fd93209d, sceGxmSetFrontPolygonMode, polygon_mode, 0)
FB_SET(f66ec6fe, sceGxmSetBackPolygonMode, polygon_mode, 1)
FB_SET(575958a8, sceGxmSetFrontFragmentProgramEnable, frag_enable, 0)
FB_SET(e26b4834, sceGxmSetBackFragmentProgramEnable, frag_enable, 1)
FB_SET(8fa6fe44, sceGxmSetFrontStencilRef, stencil_ref, 0)
FB_SET(866a0517, sceGxmSetBackStencilRef, stencil_ref, 1)
HLE(aaa97f81, sceGxmSetFrontDepthBias) { Ctx *x = ctx_of(c); if (x) { x->st.depth_bias[0][0] = (int32_t)A(1); x->st.depth_bias[0][1] = (int32_t)A(2); } }
HLE(17b3bf86, sceGxmSetBackDepthBias) { Ctx *x = ctx_of(c); if (x) { x->st.depth_bias[1][0] = (int32_t)A(1); x->st.depth_bias[1][1] = (int32_t)A(2); } }
/* (ctx, func, stencilFail, depthFail, depthPass, compareMask, writeMask) */
static void stencil(Cpu *c, int side) {
    Ctx *x = ctx_of(c);
    if (x) for (int i = 0; i < 6; i++) x->st.stencil_func[side][i] = A(1 + i);
}
HLE(b8645a9a, sceGxmSetFrontStencilFunc) { stencil(c, 0); }
HLE(1a68c8d2, sceGxmSetBackStencilFunc) { stencil(c, 1); }

/* ------------------------------------------------------------------ surfaces, render targets */
HLE(207af96b, sceGxmCreateRenderTarget) {
    uint32_t *p = calloc(1, 0x20);
    memcpy(p, g_mem + A(0), 0x20);                     /* SceGxmRenderTargetParams copy */
    st32(A(1), handle_new(GH_RENDER_TARGET, p));
    RET(0);
}
HLE(0b94c50a, sceGxmDestroyRenderTarget) { handle_free(A(0)); RET(0); }
/* (surface, colorFormat, surfaceType, scaleMode, outputRegisterSize, width, height, strideInPixels, data) */
HLE(ed0f6e25, sceGxmColorSurfaceInit) {
    uint32_t s = A(0);
    memset(g_mem + s, 0, 48);
    for (int i = 0; i < 8; i++) st32(s + 4 * i, A(1 + i));
    st32(s + 32, 0x46525343u);
    RET(0);
}
HLE(613639fa, sceGxmColorSurfaceInitDisabled) { memset(g_mem + A(0), 0, 48); RET(0); }
/* (surface, format, type, strideInSamples, depthData, stencilData) */
HLE(ca9d41d1, sceGxmDepthStencilSurfaceInit) {
    uint32_t s = A(0);
    memset(g_mem + s, 0, 20);
    st32(s, A(1) | A(2)); st32(s + 4, A(4)); st32(s + 8, A(5));
    float one = 1.0f; memcpy(g_mem + s + 12, &one, 4);
    st32(s + 16, A(3) & 0x3FFFFFFF);
    RET(0);
}
HLE(8504038d, sceGxmDepthStencilSurfaceGetFormat) { RET(ld32(A(0)) & ~0x00011000u); }   /* minus the type (TILED = 0x11000) */
HLE(32f280f0, sceGxmDepthStencilSurfaceSetBackgroundDepth) { memcpy(g_mem + A(0) + 12, &c->f.s[0], 4); }
HLE(0c44acd7, sceGxmDepthStencilSurfaceSetForceLoadMode) {
    st32(A(0) + 16, (ld32(A(0) + 16) & ~(1u << 30)) | (A(1) ? 1u << 30 : 0));
}
HLE(12aaa7af, sceGxmDepthStencilSurfaceSetForceStoreMode) {
    st32(A(0) + 16, (ld32(A(0) + 16) & ~(1u << 31)) | (A(1) ? 1u << 31 : 0));
}

/* ------------------------------------------------------------------ scenes and draws */
/* (ctx, flags, renderTarget, validRegion, vertexSync, fragmentSync, colorSurface, depthStencil) */
HLE(8734ff4e, sceGxmBeginScene) {
    Ctx *x = ctx_of(c);
    if (!x) { RET(0x805B0003u); return; }
    if (x->in_scene) { RET(0x805B0007u); return; }
    GxmScene *s = &x->scene;
    memset(s, 0, sizeof *s);
    s->flags = A(1); s->render_target = A(2); s->valid_region = A(3); s->color_surface = A(6); s->depth_surface = A(7);
    if (s->color_surface && ld32(s->color_surface + 32)) {
        uint32_t cs = s->color_surface;
        s->color[0] = ld32(cs); s->color[1] = ld32(cs + 16); s->color[2] = ld32(cs + 20); s->color[3] = ld32(cs + 24);
        s->color_data = ld32(cs + 28);
    }
    if (s->depth_surface) {
        s->depth_format = ld32(s->depth_surface); s->depth_data = ld32(s->depth_surface + 4); s->stencil_data = ld32(s->depth_surface + 8);
    }
    x->in_scene = 1;
    x->scenes++;
    gxm_backend_begin_scene(s);
    RET(0);
}
/* (ctx, vertexNotification, fragmentNotification) */
HLE(fe300e2f, sceGxmEndScene) {
    Ctx *x = ctx_of(c);
    if (!x) { RET(0x805B0003u); return; }
    if (!x->in_scene) { RET(0x805B0007u); return; }
    gxm_backend_end_scene(&x->scene);
    __atomic_fetch_add(&g_scenes_done, 1, __ATOMIC_RELAXED);
    x->in_scene = 0;
    notify(A(1)); notify(A(2));
    static uint64_t n;
    ++n;
    if ((n & (n - 1)) == 0) TRACE("sceGxmEndScene #%llu (%llu draws so far)", (unsigned long long)n, (unsigned long long)x->draws);
    RET(0);
}
/* (ctx, primType, indexType, indexData, indexCount) */
HLE(bc059afc, sceGxmDraw) {
    Ctx *x = ctx_of(c);
    if (!x || !x->in_scene) { RET(0x805B0007u); return; }
    x->draws++;
    gxm_backend_draw(&x->st, A(1), A(2), A(3), A(4), 1);
    RET(0);
}
/* (ctx, primType, indexType, indexData, indexCount, indexWrap): indexCount / indexWrap instances of indexWrap indices */
HLE(14c4e7d3, sceGxmDrawInstanced) {
    Ctx *x = ctx_of(c);
    if (!x || !x->in_scene) { RET(0x805B0007u); return; }
    uint32_t wrap = A(5);
    if (!wrap || A(4) % wrap) { RET(0x805B0001u); return; }
    x->draws++;
    gxm_backend_draw(&x->st, A(1), A(2), A(3), wrap, A(4) / wrap);
    RET(0);
}

/* ------------------------------------------------------------------ precomputed state */
#define PC_TEX 0
#define PC_UB  (16 * 16)
#define PC_STATE_SIZE (16 * 16 + 16 * 4)
HLE(41bbd792, sceGxmGetPrecomputedDrawSize) { RET(16 * 4); }
HLE(9d83ca3b, sceGxmGetPrecomputedVertexStateSize) { RET(PC_STATE_SIZE); }
HLE(85de8506, sceGxmGetPrecomputedFragmentStateSize) { RET(PC_STATE_SIZE); }
/* (draw, vertexProgram, memBlock) */
HLE(a197f096, sceGxmPrecomputedDrawInit) {
    uint32_t d = A(0);
    memset(g_mem + d, 0, 44);
    st32(d, A(1)); st32(d + 24, A(2));
    if (A(2)) memset(g_mem + A(2), 0, 64);
    RET(0);
}
/* (draw, primType, indexType, indexData, indexCount) */
HLE(884d0d08, sceGxmPrecomputedDrawSetParams) {
    uint32_t d = A(0);
    st32(d + 4, A(1)); st32(d + 8, A(2)); st32(d + 12, A(3)); st32(d + 16, A(4)); st32(d + 20, 1);
}
HLE(6c936214, sceGxmPrecomputedDrawSetVertexStream) {
    uint32_t blk = ld32(A(0) + 24);
    if (!blk || A(1) >= 16) { RET(0x805B0001u); return; }
    st32(blk + 4 * A(1), A(2));
    RET(0);
}
static void pstate_init(Cpu *c) {      /* (state, program, memBlock) */
    uint32_t s = A(0);
    memset(g_mem + s, 0, 28);
    st32(s, A(1)); st32(s + 4, A(2));
    if (A(2)) memset(g_mem + A(2), 0, PC_STATE_SIZE);
    RET(0);
}
HLE(be937f8d, sceGxmPrecomputedVertexStateInit) { pstate_init(c); }
HLE(e297d7af, sceGxmPrecomputedFragmentStateInit) { pstate_init(c); }
HLE(34bf64e3, sceGxmPrecomputedVertexStateSetDefaultUniformBuffer) { st32(A(0) + 8, A(1)); }
HLE(91236858, sceGxmPrecomputedFragmentStateSetDefaultUniformBuffer) { st32(A(0) + 8, A(1)); }
HLE(be5a68ef, sceGxmPrecomputedVertexStateGetDefaultUniformBuffer) { RET(ld32(A(0) + 8)); }
static void pstate_tex(Cpu *c) {        /* (state, index, texture) */
    uint32_t blk = ld32(A(0) + 4);
    if (!blk || A(1) >= 16 || !A(2)) { RET(0x805B0001u); return; }
    memcpy(g_mem + blk + PC_TEX + 16 * A(1), g_mem + A(2), 16);
    RET(0);
}
HLE(6a29eb06, sceGxmPrecomputedVertexStateSetTexture) { pstate_tex(c); }
HLE(29118bf1, sceGxmPrecomputedFragmentStateSetTexture) { pstate_tex(c); }
HLE(dbf97ed6, sceGxmPrecomputedVertexStateSetUniformBuffer) {
    uint32_t blk = ld32(A(0) + 4);
    if (!blk || A(1) >= 16) { RET(0x805B0001u); return; }
    st32(blk + PC_UB + 4 * A(1), A(2));
    RET(0);
}
static void apply_pstate(GxmState *st, uint32_t s, int vertex) {
    uint32_t blk = ld32(s + 4);
    if (vertex) st->vprog = ld32(s), st->vdefub = ld32(s + 8); else st->fprog = ld32(s), st->fdefub = ld32(s + 8);
    if (!blk) return;
    for (int i = 0; i < 16; i++) {
        memcpy(vertex ? st->vtex[i] : st->ftex[i], g_mem + blk + PC_TEX + 16 * i, 16);
        (vertex ? st->vub : st->fub)[i] = ld32(blk + PC_UB + 4 * i);
    }
}
HLE(b7626a93, sceGxmSetPrecomputedVertexState) { Ctx *x = ctx_of(c); if (x && A(1)) apply_pstate(&x->st, A(1), 1); }
HLE(f8952750, sceGxmSetPrecomputedFragmentState) { Ctx *x = ctx_of(c); if (x && A(1)) apply_pstate(&x->st, A(1), 0); }
HLE(ed3f78b8, sceGxmDrawPrecomputed) {
    Ctx *x = ctx_of(c);
    uint32_t d = A(1);
    if (!x || !x->in_scene || !d) { RET(0x805B0007u); return; }
    GxmState st = x->st;
    st.vprog = ld32(d);
    uint32_t blk = ld32(d + 24);
    if (blk) for (int i = 0; i < 16; i++) st.vstream[i] = ld32(blk + 4 * i);
    x->draws++;
    gxm_backend_draw(&st, ld32(d + 4), ld32(d + 8), ld32(d + 12), ld32(d + 16), ld32(d + 20));
    RET(0);
}

/* ------------------------------------------------------------------ programs (GXP) */
static uint32_t gxp_params(uint32_t gxp, uint32_t *count) {
    *count = ld32(gxp + GXP_PARAM_COUNT);
    return gxp + GXP_PARAM_OFFSET + ld32(gxp + GXP_PARAM_OFFSET);
}
HLE(06ff9151, sceGxmProgramGetParameter) {
    uint32_t n, p = gxp_params(A(0), &n);
    RET(A(1) < n ? p + 16 * A(1) : 0);
}
HLE(277794c4, sceGxmProgramFindParameterByName) {
    uint32_t n, p = gxp_params(A(0), &n);
    const char *want = GSTR(A(1));
    for (uint32_t i = 0; i < n; i++, p += 16)
        if (!strcmp((const char *)g_mem + p + (int32_t)ld32(p), want)) { RET(p); return; }
    RET(0);
}
/* (program, semantic, index): vertex attributes only */
HLE(633caa54, sceGxmProgramFindParameterBySemantic) {
    uint32_t n, p = gxp_params(A(0), &n);
    for (uint32_t i = 0; i < n; i++, p += 16)
        if ((ld16(p + 4) & 15) == 0 && g_mem[p + 6] == A(1) && (g_mem[p + 7] & 15) == A(2)) { RET(p); return; }
    RET(0);
}
HLE(8fa3f9c3, sceGxmProgramGetDefaultUniformBufferSize) { RET(ld32(A(0) + GXP_DEFAULT_UB_COUNT) * 4); }
HLE(6af88a5d, sceGxmProgramParameterGetName) { RET(A(0) + (int32_t)ld32(A(0))); }
HLE(1997dc17, sceGxmProgramParameterGetCategory) { RET(ld16(A(0) + 4) & 15); }
HLE(7b9023c3, sceGxmProgramParameterGetType) { RET((ld16(A(0) + 4) >> 4) & 15); }
HLE(bd2998d1, sceGxmProgramParameterGetComponentCount) { RET((ld16(A(0) + 4) >> 8) & 15); }
HLE(bb58267d, sceGxmProgramParameterGetContainerIndex) { RET(ld16(A(0) + 4) >> 12); }
HLE(dba8d061, sceGxmProgramParameterGetArraySize) { RET(ld32(A(0) + 8)); }
HLE(5c79d59a, sceGxmProgramParameterGetResourceIndex) { RET(ld32(A(0) + 12)); }

static uint16_t f2h(float f) { __fp16 h = (__fp16)f; uint16_t u; memcpy(&u, &h, 2); return u; }
/* int sceGxmSetUniformDataF(void *buffer, const SceGxmProgramParameter *p, componentOffset, componentCount, const float *src)
 * Layout as Vita3K writes it (and its shader translator reads it): from resource_index (32-bit words), components
 * of the parameter type's size; a scalar or a single vector is packed (scalars of an array take 4 bytes each);
 * array elements of a vector type are padded to 8 bytes (float types) or 4 bytes (integer types). */
HLE(65dd0c84, sceGxmSetUniformDataF) {
    uint32_t buf = A(0), p = A(1), off = A(2), n = A(3), src = A(4);
    if (!buf || !p || !src) { RET(0x805B0001u); return; }
    uint32_t type = (ld16(p + 4) >> 4) & 15, comps = (ld16(p + 4) >> 8) & 15, arr = ld32(p + 8);
    uint32_t csz = type == 0 || type == 3 || type == 4 ? 4 : type == 7 || type == 8 ? 1 : 2;   /* F32/U32/S32, U8/S8, 16-bit */
    int is_float = type <= 1;
    uint8_t tmp[4];
    #define PUT(dst, i) do { uint32_t _v = ld32(src + 4 * (i)); float _f; memcpy(&_f, &_v, 4); \
        switch (type) { case 1: { uint16_t h = f2h(_f); memcpy(tmp, &h, 2); break; } \
        case 3: { uint32_t u = (uint32_t)_f; memcpy(tmp, &u, 4); break; } case 4: { int32_t u = (int32_t)_f; memcpy(tmp, &u, 4); break; } \
        case 5: { uint16_t u = (uint16_t)_f; memcpy(tmp, &u, 2); break; } case 6: { int16_t u = (int16_t)_f; memcpy(tmp, &u, 2); break; } \
        case 7: tmp[0] = (uint8_t)_f; break; case 8: tmp[0] = (uint8_t)(int8_t)_f; break; default: memcpy(tmp, &_v, 4); } \
        memcpy(g_mem + (dst), tmp, csz); } while (0)
    uint32_t base = buf + 4 * ld32(p + 12);
    if (arr == 1 || comps <= 1) {
        uint32_t step = comps <= 1 ? 4 : csz;
        for (uint32_t i = 0; i < n; i++) PUT(base + (off + i) * step, i);
    } else {
        uint32_t size = comps * csz, pad = is_float ? (8 - (size & 7)) & 7 : (4 - (size & 3)) & 3;
        for (uint32_t i = 0; i < n; i++) {
            uint32_t e = (off + i) / comps, k = (off + i) % comps;
            PUT(base + e * (size + pad) + k * csz, i);
        }
    }
    #undef PUT
    RET(0);
}

/* ------------------------------------------------------------------ shader patcher */
HLE(05032658, sceGxmShaderPatcherCreate) { st32(A(1), handle_new(GH_PATCHER, calloc(1, 4))); RET(0); }
HLE(eaa5b100, sceGxmShaderPatcherDestroy) { handle_free(A(0)); RET(0); }
/* (patcher, const SceGxmProgram *program, SceGxmShaderPatcherId *id) */
HLE(2b528462, sceGxmShaderPatcherRegisterProgram) {
    uint32_t *g = malloc(4); *g = A(1);
    if (ld32(A(1)) != 0x00505847u) rt_log("sceGxmShaderPatcherRegisterProgram: %08x is not a GXP", A(1));
    else if (getenv("NOVA_DUMP_GXP")) {                 /* out/shaders/<fnv64>.gxp, for offline analysis */
        uint32_t sz = ld32(A(1) + 8);
        uint64_t h = 0xcbf29ce484222325ull;
        for (uint32_t i = 0; i < sz; i++) { h ^= g_mem[A(1) + i]; h *= 0x100000001b3ull; }
        char path[96]; snprintf(path, sizeof path, "out/shaders/%016llx.gxp", (unsigned long long)h);
        FILE *f = fopen(path, "wbx");
        if (f) { fwrite(g_mem + A(1), 1, sz, f); fclose(f); }
    }
    st32(A(2), handle_new(GH_PROGRAM_ID, g));
    RET(0);
}
HLE(f103af8a, sceGxmShaderPatcherUnregisterProgram) { handle_free(A(1)); RET(0); }
HLE(a949a803, sceGxmShaderPatcherGetProgramFromId) { uint32_t *g = gxm_handle_get(A(0), GH_PROGRAM_ID); RET(g ? *g : 0); }
/* (patcher, id, attributes, attributeCount, streams ([sp]), streamCount ([sp+4]), SceGxmVertexProgram ** ([sp+8])) */
HLE(b7bba6d5, sceGxmShaderPatcherCreateVertexProgram) {
    uint32_t *g = gxm_handle_get(A(1), GH_PROGRAM_ID);
    if (!g) { RET(0x805B0001u); return; }
    GxmVertexProgram *v = calloc(1, sizeof *v);
    v->gxp = *g;
    v->nattr = A(3) < 16 ? A(3) : 16; v->nstream = A(5) < 16 ? A(5) : 16;
    for (uint32_t i = 0; i < v->nattr; i++) {
        uint32_t a = A(2) + 8 * i;
        v->attr[i].stream = ld16(a); v->attr[i].offset = ld16(a + 2);
        v->attr[i].format = g_mem[a + 4]; v->attr[i].comps = g_mem[a + 5]; v->attr[i].reg = ld16(a + 6);
    }
    for (uint32_t i = 0; i < v->nstream; i++) { v->stream[i].stride = ld16(A(4) + 4 * i); v->stream[i].index_source = ld16(A(4) + 4 * i + 2); }
    st32(A(6), handle_new(GH_VPROG, v));
    RET(0);
}
/* (patcher, id, outputFormat, multisampleMode, blendInfo ([sp]), vertexProgram GXP ([sp+4]), out ([sp+8])) */
HLE(4ed2e49d, sceGxmShaderPatcherCreateFragmentProgram) {
    uint32_t *g = gxm_handle_get(A(1), GH_PROGRAM_ID);
    if (!g) { RET(0x805B0001u); return; }
    GxmFragmentProgram *f = calloc(1, sizeof *f);
    f->gxp = *g; f->output_format = A(2); f->msaa = A(3);
    if (A(4)) { memcpy(f->blend, g_mem + A(4), 4); f->has_blend = 1; }
    st32(A(6), handle_new(GH_FPROG, f));
    RET(0);
}
HLE(a4433427, sceGxmShaderPatcherCreateMaskUpdateFragmentProgram) {
    GxmFragmentProgram *f = calloc(1, sizeof *f);
    f->mask_update = 1;
    st32(A(1), handle_new(GH_FPROG, f));
    RET(0);
}
HLE(ac1ff2da, sceGxmShaderPatcherReleaseVertexProgram) { handle_free(A(1)); RET(0); }
HLE(be2743d1, sceGxmShaderPatcherReleaseFragmentProgram) { handle_free(A(1)); RET(0); }

/* ------------------------------------------------------------------ textures */
#define BF(w, lo, n) (((w) >> (lo)) & ((1u << (n)) - 1))
static uint32_t tw(uint32_t t, int i) { return ld32(t + 4 * i); }
static void tset(uint32_t t, int i, int lo, int n, uint32_t v) {
    uint32_t m = ((1u << n) - 1) << lo;
    st32(t + 4 * i, (tw(t, i) & ~m) | ((v << lo) & m));
}
/* (texture, data, format, width, height, mipCount | byteStride) */
#define SCE_GXM_TEXTURE_ADDR_CLAMP_ 2u
static void tex_init(Cpu *c, uint32_t type) {
    uint32_t t = A(0), fmt = A(2), w = A(3), h = A(4);
    if (!t || !w || !h || w > 4096 || h > 4096) { RET(0x805B0001u); return; }
    memset(g_mem + t, 0, 16);
    tset(t, 0, 31, 1, fmt >> 31);
    tset(t, 1, 0, 12, h - 1); tset(t, 1, 12, 12, w - 1); tset(t, 1, 24, 5, (fmt >> 24) & 0x1F); tset(t, 1, 29, 3, type >> 29);
    st32(t + 8, A(1));
    tset(t, 3, 28, 3, (fmt >> 12) & 7);
    if (type == 0xC0000000u) tset(t, 3, 0, 20, A(5));
    else tset(t, 0, 15, 4, A(5) ? (A(5) - 1 < 15 ? A(5) - 1 : 15) : 15);   /* min(15, mipCount - 1): 0 -> 15, as GXM */
    /* GXM's defaults (Vita3K init_texture_base): clamp addressing and lod bias 31 (= 0.0); filters stay point (0) */
    tset(t, 0, 1, 3, SCE_GXM_TEXTURE_ADDR_CLAMP_); tset(t, 0, 4, 3, SCE_GXM_TEXTURE_ADDR_CLAMP_);
    tset(t, 0, 19, 6, 31);
    RET(0);
}
HLE(d572d547, sceGxmTextureInitSwizzled) { tex_init(c, 0x00000000u); }
HLE(11dc8dc9, sceGxmTextureInitCube) { tex_init(c, 0x40000000u); }
HLE(4811aecb, sceGxmTextureInitLinear) { tex_init(c, 0x60000000u); }
HLE(5dbfba2c, sceGxmTextureInitSwizzledArbitrary) { tex_init(c, 0xA0000000u); }
HLE(6679bef0, sceGxmTextureInitLinearStrided) { tex_init(c, 0xC0000000u); }
HLE(e868d2b3, sceGxmTextureGetFormat) {
    uint32_t t = A(0);
    RET((BF(tw(t, 0), 31, 1) << 31) | (BF(tw(t, 1), 24, 5) << 24) | (BF(tw(t, 3), 28, 3) << 12));
}
HLE(fc943596, sceGxmTextureSetFormat) {
    uint32_t t = A(0), fmt = A(1);
    tset(t, 0, 31, 1, fmt >> 31); tset(t, 1, 24, 5, (fmt >> 24) & 0x1F); tset(t, 3, 28, 3, (fmt >> 12) & 7);
    RET(0);
}
HLE(f65d4917, sceGxmTextureGetType) { RET(BF(tw(A(0), 1), 29, 3) << 29); }
HLE(126a3eb3, sceGxmTextureGetWidth) { RET(BF(tw(A(0), 1), 12, 12) + 1); }
HLE(5420a086, sceGxmTextureGetHeight) { RET(BF(tw(A(0), 1), 0, 12) + 1); }
HLE(5341bd46, sceGxmTextureGetData) { RET(tw(A(0), 2)); }
HLE(f7b7b1e4, sceGxmTextureGetMipmapCount) { RET(BF(tw(A(0), 1), 29, 3) == 6 ? 0 : (BF(tw(A(0), 0), 15, 4) + 1) & 15); }
static uint32_t tex_bpp_bits(uint32_t t) {          /* bits per texel of the base format */
    uint32_t b = BF(tw(t, 1), 24, 5) | (BF(tw(t, 0), 31, 1) << 7);
    if (b == 0x00 || b == 0x01) return 8;
    if (b <= 0x0B) return 16;
    if (b <= 0x1A) return 32;
    if (b <= 0x1F) return 64;
    if (b == 0x80 || b == 0x82) return 2;
    if (b == 0x81 || b == 0x83 || b == 0x85 || b == 0x88) return 4;
    if (b == 0x86 || b == 0x87 || b == 0x89 || b == 0x95) return 8;
    if (b == 0x94) return 4;
    if (b == 0x98) return 24;
    return 32;
}
HLE(b0bd52f3, sceGxmTextureGetStride) {
    uint32_t t = A(0);
    if (BF(tw(t, 1), 29, 3) == 6) { RET(BF(tw(t, 3), 0, 20)); return; }
    uint32_t w = BF(tw(t, 1), 12, 12) + 1;
    RET(((w + 7) & ~7u) * tex_bpp_bits(t) / 8);
}
HLE(2ae22788, sceGxmTextureGetUAddrMode) { RET(BF(tw(A(0), 0), 4, 3)); }
HLE(4281763e, sceGxmTextureSetUAddrMode) { tset(A(0), 0, 4, 3, A(1)); RET(0); }
HLE(126cdaa3, sceGxmTextureSetVAddrMode) { tset(A(0), 0, 1, 3, A(1)); RET(0); }
HLE(416764e3, sceGxmTextureSetMinFilter) { tset(A(0), 0, 8, 2, A(1)); RET(0); }
HLE(fa695fd7, sceGxmTextureSetMagFilter) { tset(A(0), 0, 10, 2, A(1)); RET(0); }
HLE(1ca9fe0b, sceGxmTextureSetMipFilter) { tset(A(0), 0, 7, 1, A(1) ? 1 : 0); RET(0); }
HLE(b65ee6f7, sceGxmTextureSetLodBias) { tset(A(0), 0, 19, 6, A(1)); RET(0); }
HLE(a6d9f4da, sceGxmTextureSetGammaMode) { tset(A(0), 0, 25, 2, A(1) >> 27); RET(0); }
HLE(f23fce81, sceGxmTextureGetGammaMode) { RET(BF(tw(A(0), 0), 25, 2) << 27); }

/* ------------------------------------------------------------------ transfers (CPU) */
static uint32_t xfer_bpp(uint32_t fmt) {
    switch (fmt >> 16) {
    case 0x00: return 1;
    case 0x01: case 0x02: case 0x03: case 0x04: case 0x07: case 0x08: case 0x09: case 0x0a: case 0x0f: return 2;
    case 0x05: return 3;
    case 0x12: return 8;
    case 0x13: return 16;
    default: return 4;
    }
}
/* (width, height, colorKeyValue, colorKeyMask, colorKeyMode, srcFormat ([sp]), srcType, srcAddress, srcX, srcY,
 *  srcStride, destFormat, destType, destAddress, destX, destY, destStride, syncObject, syncFlags, notification) */
HLE(62312bf8, sceGxmTransferCopy) {
    uint32_t w = A(0), h = A(1), sfmt = A(5), stype = A(6), src = A(7), sx = A(8), sy = A(9);
    int32_t sstride = (int32_t)A(10);
    uint32_t dfmt = A(11), dtype = A(12), dst = A(13), dx = A(14), dy = A(15);
    int32_t dstride = (int32_t)A(16);
    uint32_t bpp = xfer_bpp(sfmt);
    gxm_backend_sync();                         /* render targets read or overwritten here must be in memory */
    static int warned;
    if ((stype || dtype || xfer_bpp(dfmt) != bpp || A(4)) && !warned++)
        rt_log("sceGxmTransferCopy: tiled/swizzled/format-converting/color-keyed copy done as a plain copy (src %#x/%#x dst %#x/%#x key %u)", sfmt, stype, dfmt, dtype, A(4));
    for (uint32_t y = 0; y < h; y++)
        memmove(g_mem + dst + (int64_t)(dy + y) * dstride + dx * bpp, g_mem + src + (int64_t)(sy + y) * sstride + sx * bpp, (size_t)w * bpp);
    if (h && dstride > 0) gxm_backend_mem_written(dst + dy * (uint32_t)dstride + dx * bpp, (h - 1) * (uint32_t)dstride + w * bpp);
    notify(A(19));
    RET(0);
}
/* (srcFormat, srcAddress, srcX, srcY, srcWidth, srcHeight, srcStride, destFormat, destAddress, destX, destY,
 *  destStride, syncObject, syncFlags, notification): 2×2 box filter */
HLE(d10f7ead, sceGxmTransferDownscale) {
    uint32_t src = A(1), sx = A(2), sy = A(3), sw = A(4), sh = A(5), dst = A(8), dx = A(9), dy = A(10);
    int32_t ss = (int32_t)A(6), ds = (int32_t)A(11);
    gxm_backend_sync();
    if (xfer_bpp(A(0)) == 4 && xfer_bpp(A(7)) == 4) {
        for (uint32_t y = 0; y < sh / 2; y++)
            for (uint32_t x = 0; x < sw / 2; x++) {
                uint32_t acc[4] = { 0 };
                for (int k = 0; k < 4; k++) {
                    uint32_t p = ld32(src + (int64_t)(sy + 2 * y + (k >> 1)) * ss + 4 * (sx + 2 * x + (k & 1)));
                    for (int ch = 0; ch < 4; ch++) acc[ch] += (p >> (8 * ch)) & 0xFF;
                }
                uint32_t o = 0;
                for (int ch = 0; ch < 4; ch++) o |= ((acc[ch] + 2) / 4) << (8 * ch);
                st32(dst + (int64_t)(dy + y) * ds + 4 * (dx + x), o);
            }
    } else {
        static int warned;
        if (!warned++) rt_log("sceGxmTransferDownscale: format %#x -> %#x not handled", A(0), A(7));
    }
    if (sh >= 2 && ds > 0) gxm_backend_mem_written(dst + dy * (uint32_t)ds + 4 * dx, (sh / 2 - 1) * (uint32_t)ds + 4 * (sw / 2));
    notify(A(14));
    RET(0);
}

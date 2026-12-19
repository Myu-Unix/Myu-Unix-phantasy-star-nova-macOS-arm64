/* GXM rendering backend: Vulkan (MoltenVK) with the vendored Vita3K USSE -> SPIR-V translator.
 *
 * Implements the gxm_backend_* hooks of hle_gxm.c (gxm.h). Design (first version, correctness first):
 *  - Its own headless Vulkan device, independent of the presenter, so it also works with NOVA_HEADLESS.
 *  - Async scenes (struct Slot, NOVA_GXM_ASYNC, RESEARCH.md §32). Draws are recorded into one render pass; EndScene submits
 *    and returns. The image is copied back to guest memory when the scene is retired: when its slot comes round again,
 *    or earlier through gxm_backend_sync (display queue, sceGxmFinish, transfers) or sync_range (a backend read of
 *    guest memory under it). So the presenter, NOVA_FBDUMP and CPU transfers still read guest memory.
 *  - Surface cache (struct Surf, RESEARCH.md §27): one image per guest colour surface, kept across scenes. BeginScene
 *    uploads guest memory only when the image is not the latest contents; a texture describing exactly a cached surface
 *    samples its image through a swizzled view (surface_view) instead of re-decoding guest memory. NOVA_GXM_SURFCACHE=0
 *    turns it off. Other textures are re-decoded only when a fast hash of their guest bytes changes.
 *  - Depth/stencil: one GPU image per guest depth surface, kept across scenes; cleared to the background values unless
 *    the surface has force-load set (then the previous scene's contents are kept). Never written to guest memory.
 *  - Shaders come from shader::convert_gxp (Target::SpirVVulkan) with hints from the bound state.
 *    Interface (Vita3K's Vulkan renderer conventions, non memory-mapped mode):
 *      set 0: binding 0 renderVertInfo (UBO), 1 renderFragInfo (UBO), 2 vertex uniform buffers (SSBO),
 *             3 fragment uniform buffers (SSBO, buffers packed at vec4-aligned offsets);
 *      set 1: attachments (unused: no programmable blending), set 2/3: vertex/fragment combined samplers.
 *  - Textures are decoded on the CPU to RGBA8 (swizzled/tiled/linear layouts, packed formats, BC1-3, PVRTC1),
 *    with their mip chains and cube faces.
 * Per-scene allocations (vertex/index/uniform/staging data, descriptor sets) live in the slot and are reset when it is reused.
 *  - Internal resolution (NOVA_SCALE=2 (default) or 4, 1 for native; RESEARCH.md §31): colour and depth images are S times the guest size and
 *    each cached surface has a mip chain whose level log2(S) is the native size. That level is made by box filtering
 *    at EndScene and is what guest memory receives (still at every EndScene), and an upload from guest memory goes into
 *    it and is replicated up to level 0. Render-to-texture samples the whole chain (Vita3K's surface_lod path keeps
 *    blur taps at the native footprint). The presenter shares this device (gxm_vk_init_shared) and copies the scaled
 *    image of the displayed surface instead of guest memory. NOVA_SCALE_NATIVE lists sizes kept at 1x.
 *
 * Env: NOVA_GXM_BACKEND=0 disables it (null backend); NOVA_SHADER_LOG sets the translator log level.
 */
#include <gxm/functions.h>
#include <gxm/types.h>
#include <shader/spirv_recompiler.h>
#include <shader/usse_program_analyzer.h>

#include <vulkan/vulkan.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstdarg>
#include <cstring>
#include <map>
#include <string>
#include <memory>
#include <mutex>
#include <pthread.h>
#include <unistd.h>
#include <unordered_map>
#include <vector>

extern "C" {
#include "gxm.h"
#include "gxm_vk.h"
extern uint8_t *g_mem;
extern int g_trace;
void rt_log(const char *fmt, ...);
}

#define LOG(...) rt_log(__VA_ARGS__)
#define TRACE(...) do { if (g_trace) rt_log(__VA_ARGS__); } while (0)
#define VKCHECK(x) do { VkResult _r = (x); if (_r != VK_SUCCESS) { LOG("gxm_vk: %s failed: %d", #x, _r); abort(); } } while (0)
#define ONCE(...) do { static bool _done; if (!_done) { _done = true; LOG(__VA_ARGS__); } } while (0)

namespace {

/* NOVA_PERF=1: where the scene thread's time goes, logged every 5 s (ns totals per window) */
static inline uint64_t now_ns() { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
struct Perf {
    int on = -1;
    uint64_t t0 = 0, flips0 = 0, scenes = 0, draws = 0, last_end = 0;
    uint64_t why[4] = {}, why_bytes[4] = {}, changed = 0, decode_ns = 0, hash_ns = 0;
    uint64_t begin = 0, upload = 0, held = 0, tex = 0, submit = 0, wait = 0, wb = 0, outside = 0, uploads_skipped = 0, rtt = 0;
    uint64_t gpu_busy = 0, gpu_sum = 0, gpu_n = 0;     /* GPU timestamps per scene: busy = union of the scenes' spans */
    std::map<uint64_t, std::array<uint64_t, 4>> gpu_by;   /* (addr,w,h) -> (ns, end-of-scene ns, scenes, draws) */
    std::map<uint64_t, uint64_t> draws_by;
} P;
static bool perf() {
    if (P.on < 0) { const char *e = getenv("NOVA_PERF"); P.on = e && *e && *e != '0'; }
    return P.on;
}
struct PerfScope { uint64_t *acc, t; PerfScope(uint64_t *a) : acc(perf() ? a : nullptr), t(acc ? now_ns() : 0) {} ~PerfScope() { if (acc) *acc += now_ns() - t; } };

/* ------------------------------------------------------------------ small helpers */
uint32_t ld32(uint32_t a) { uint32_t v; memcpy(&v, g_mem + a, 4); return v; }
const SceGxmProgram &gxp_at(uint32_t a) { return *reinterpret_cast<const SceGxmProgram *>(g_mem + a); }

/* content hash for change checks on large guest ranges (textures): 4 independent 64-bit lanes, ~10 GB/s on the M1,
 * where the byte-wise FNV below runs at ~0.4 GB/s */
uint64_t fasthash(const uint8_t *p, size_t n) {
    const uint64_t M = 0xff51afd7ed558ccdull;
    uint64_t a = 0x9E3779B97F4A7C15ull ^ n, b = 0xC2B2AE3D27D4EB4Full, c = 0x165667B19E3779F9ull, d = 0x27D4EB2F165667C5ull;
    size_t i = 0;
    for (; i + 32 <= n; i += 32) {
        uint64_t w[4]; memcpy(w, p + i, 32);
        a = std::rotl((a ^ w[0]) * M, 31); b = std::rotl((b ^ w[1]) * M, 31);
        c = std::rotl((c ^ w[2]) * M, 31); d = std::rotl((d ^ w[3]) * M, 31);
    }
    for (; i + 8 <= n; i += 8) { uint64_t w; memcpy(&w, p + i, 8); a = std::rotl((a ^ w) * M, 31); }
    for (; i < n; i++) b = (b ^ p[i]) * M;
    uint64_t h = a ^ std::rotl(b, 17) ^ std::rotl(c, 34) ^ std::rotl(d, 51);
    h ^= h >> 33; h *= M; h ^= h >> 33;
    return h;
}
uint64_t fnv(const void *p, size_t n, uint64_t h = 0xcbf29ce484222325ull) {
    const uint8_t *b = (const uint8_t *)p;
    size_t i = 0;
    for (; i + 8 <= n; i += 8) { uint64_t w; memcpy(&w, b + i, 8); h = (h ^ w) * 0x100000001b3ull; h ^= h >> 29; }
    for (; i < n; i++) h = (h ^ b[i]) * 0x100000001b3ull;
    return h;
}
uint32_t align_up(uint32_t v, uint32_t a) { return (v + a - 1) & ~(a - 1); }

/* ------------------------------------------------------------------ Vulkan device */
struct Buffer { VkBuffer buf = 0; VkDeviceMemory mem = 0; uint8_t *ptr = 0; VkDeviceSize size = 0; };
struct Image { VkImage img = 0; VkDeviceMemory mem = 0; VkImageView view = 0; uint32_t w = 0, h = 0; VkFormat fmt = VK_FORMAT_UNDEFINED; };

struct ShaderInfo {                     /* one translated program (per hints) */
    VkShaderModule mod = 0;
    UniformBufferSizes ub_sizes{}, ub_offsets{};   /* in 32-bit words */
    uint32_t ub_total = 0;
    uint32_t textures = 0;              /* bitmask of texture units used */
    shader::usse::AttributeInformationMap attrs;                  /* vertex programs */
    bool index_used = false;
};

struct TexEntry {
    Image im;
    uint64_t hash = 0;                  /* fasthash of the guest bytes the upload was decoded from */
    uint64_t checked_scene = 0, uploaded_scene = 0;
    uint64_t xfer_seen = 0;             /* CPU transfers up to this sequence number are in the upload */
    uint32_t addr = 0, size = 0;
};

/* Surface cache: one GPU image per guest colour surface (address, size, format, layout, stride), kept across
 * scenes. `valid` = the image holds the surface's latest contents: set when a scene renders it, cleared when another
 * surface overlapping it is rendered or a CPU transfer writes into it. A valid surface is not re-uploaded at
 * BeginScene, and a texture that describes exactly that memory samples the image (render-to-texture) instead of
 * re-decoding guest memory. Guest memory is still written back at every EndScene (RESEARCH.md §27). */
struct Surf {
    Image im;                           /* w*scale x h*scale, `levels` mip levels: level log2(scale) is the native size */
    VkImageView att = 0;                /* level 0 only: the colour attachment */
    uint32_t addr = 0, size = 0, w = 0, h = 0, stride = 0, type = 0, bpp = 4;
    uint32_t scale = 1, levels = 1;
    bool mutable_ = false;              /* created mutable with its sRGB twin (surface_view may make gamma views) */
    bool valid = false;
    bool ready = false;                 /* valid and its latest scene submitted: the presenter may copy it (under qm) */
    uint64_t xfer_seen = 0, scene = 0;
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
    std::unordered_map<uint64_t, VkImageView> views;   /* (format, component mapping) -> view */
};

/* Async scenes (NOVA_GXM_ASYNC, RESEARCH.md §32): a ring of slots, each with what one scene needs until the GPU is
 * done with it. EndScene submits the slot and returns; the slot is retired (fence waited, colour surface written to
 * guest memory, replaced textures destroyed) when the ring comes back to it, or earlier when guest memory it will write
 * is needed: gxm_backend_sync (display queue, sceGxmFinish, transfers) or sync_range (an upload or texture decode over
 * it). Retirement is in submission order, so write-backs land in the order the scenes were ended. */
struct WriteBack {                      /* what the retirement of a scene writes to guest memory */
    bool rb = false, dump = false, dump_scaled = false;   /* dump: NOVA_GXM_VB window, decided at EndScene */
    uint64_t vb = 0;                    /* vblank at EndScene (dump names) */
    uint32_t addr = 0, size = 0, w = 0, h = 0, stride = 0, bpp = 4, type = 0, S = 1, fmt = 0;
    uint64_t scene = 0;
};
struct Slot {
    VkCommandBuffer up_cb = 0, cb = 0; VkFence fence = 0;
    bool ts = false;                    /* NOVA_PERF: timestamps 2*i, 2*i+1 of V.tsq were written for this scene */
    uint32_t ts_w = 0, ts_h = 0, ts_S = 0, ts_draws = 0, ts_addr = 0;   /* its guest size, scale and draws (GPU time by target) */
    VkDescriptorPool dpool = 0;
    Buffer stream, readback;
    std::vector<Image> trash;           /* destroyed when this slot's scene completes */
    WriteBack wb;
    bool pending = false;               /* submitted, not yet retired */
    uint64_t seq = 0;                   /* submission number */
};

struct PipeKey {                        /* memcmp-able */
    VkShaderModule vs, fs;
    VkRenderPass rp;
    uint32_t topology;
    uint32_t nbind, nattr;
    struct { uint32_t binding, stride, rate; } bind[16];
    struct { uint32_t location, binding, format, offset; } attr[32];
    uint8_t blend[4]; uint32_t has_blend;
    uint32_t color_write;
    uint32_t depth_func, depth_write, depth_test;
    uint32_t stencil_test, sfunc[2], sfail[2], zfail[2], zpass[2];
    uint32_t cull, depth_bias;
};

struct V {
    std::mutex m;                       /* held from BeginScene to EndScene */
    bool init = false, disabled = false;
    VkInstance inst = 0; VkPhysicalDevice pd = 0; VkDevice dev = 0; VkQueue q = 0; uint32_t qf = 0;
    VkPhysicalDeviceProperties props{};
    VkCommandPool pool = 0;
    /* the current slot's resources (copies of slots[cur]'s handles, set at BeginScene) */
    VkCommandBuffer up_cb = 0, cb = 0; VkFence fence = 0; VkDescriptorPool dpool = 0;
    VkDescriptorSetLayout set_layout[4]{}; VkPipelineLayout layout = 0;
    static constexpr uint32_t MAX_SLOTS = 4;
    Slot slots[MAX_SLOTS]; uint32_t nslots = 1, cur = 0; uint64_t submitted = 0;
    VkPipelineCache pcache = 0;
    Buffer stream; VkDeviceSize stream_off = 0;
    Buffer readback;
    VkFormat depth_fmt = VK_FORMAT_D32_SFLOAT_S8_UINT;
    FeatureState features{};
    bool rgb_attr_ok[64]{};             /* indexed by VkFormat < 64 */
    Image dummy_tex, dummy_cube; VkSampler dummy_sampler = 0;
    bool mirror_clamp = false;          /* samplerMirrorClampToEdge enabled */
    VkQueryPool tsq = 0; double ts_ns = 0;  /* NOVA_PERF: GPU timestamps, 2 per slot; ns per tick */
    float aniso_max = 0;                /* the device's limit, when samplerAnisotropy is enabled (0: unsupported) */
    std::map<std::pair<VkFormat, int>, VkRenderPass> rps;
    std::map<std::pair<uint64_t, uint64_t>, Image> colors;   /* (w,h,fmt) -> image */
    std::map<uint64_t, Image> depths;
    std::map<uint64_t, Surf> surfs;     /* surface cache, by fnv of (address, w, h, format, type, stride) */
    Surf *surf = 0;                     /* the current scene's colour surface (0: no colour surface) */
    int surf_cache = -1;                /* NOVA_GXM_SURFCACHE=0 disables it (upload every scene, decode render targets) */
    std::map<uint64_t, VkFramebuffer> fbs;
    std::unordered_map<uint64_t, std::unique_ptr<ShaderInfo>> shaders;
    std::vector<std::pair<PipeKey, VkPipeline>> pipe_list;
    std::unordered_map<uint64_t, size_t> pipes;               /* hash -> index in pipe_list (collision checked) */
    std::unordered_map<uint64_t, VkSampler> samplers;
    std::unordered_map<uint64_t, TexEntry> textures;
    std::vector<Image> trash;           /* destroyed after the current scene completes (moved to its slot) */
    /* written-back colour surfaces: guest ranges and the scene that wrote them (under rm) */
    struct Written { uint32_t addr, size; uint64_t scene; };
    std::vector<Written> written;
    /* current scene */
    bool in_scene = false, has_color = false, has_stencil = false;
    GxmScene sc{};
    VkRenderPass rp = 0, rp_compat = 0; Image *color = 0; Image *depth = 0; uint32_t w = 0, h = 0;
    std::unordered_map<uint64_t, uint64_t> depth_stored;   /* depth image key -> scene that last stored it */
    std::unordered_map<uint64_t, bool> depth_wanted;      /* depth image keys some scene has force-loaded: stored from then on */
    uint32_t color_bpp = 4;
    uint32_t S = 1;                     /* this scene's scale: V.w/V.h are guest pixels, the images are S times that */
    /* samples per render-target pixel, per axis: a multisampled render target whose colour surface is not downscaled
     * (SCE_GXM_COLOR_SURFACE_SCALE_NONE) stores its samples as pixels, so the surface is the target times (mx, my)
     * (4X: 2x2). Viewport, region clip and fragment coordinates are in target pixels. Nova draws its particles so:
     * a 480x272 4X target over the 960x544 scene surface (RESEARCH.md §34). */
    uint32_t mx = 1, my = 1;
    bool shared = false;                /* the presenter uses this device (gxm_vk_init_shared) */
    uint32_t color_type = 0;           /* SceGxmColorSurfaceType: 0 linear, 0x04000000 tiled, 0x08000000 swizzled */
    uint64_t scene_no = 0;
    /* stats */
    uint64_t draws = 0, skipped = 0, tex_uploads = 0;
    int debug = 0;                      /* NOVA_GXM_DEBUG=1: log scenes and draws */
    uint64_t dump_scenes = 0;           /* NOVA_GXM_DUMP=n: dump the colour surface of the first n scenes */
    /* NOVA_GXM_VB=from-to: limit NOVA_GXM_DEBUG logging to those vblanks and dump every scene's colour surface
     * (RGBA, build/scene_vb<vblank>_<scene>.pam) and every texture uploaded in that window (build/tex_<addr>_<fmt>.pam) */
    uint64_t vb0 = 0, vb1 = ~0ull; bool vb_window = false;
    uint64_t mask_draws = 0, force_load_scenes = 0, force_store_scenes = 0;
} V;

/* Queue lock: with the presenter on this device (V.shared), every vkQueueSubmit/Present/DeviceWaitIdle and every change
 * of V.surfs' map or of a surface's valid/ready flags is made under it. Taken inside V.m, never the other way round. */
static std::mutex qm;

/* Retirement: ret_m serialises retirers (the scene thread and any gxm_backend_sync caller) and is held while a fence
 * is waited and guest memory written; rm guards the in-flight list and V.written and is only held briefly. Order:
 * ret_m before rm; neither is taken inside qm. */
static std::mutex ret_m, rm;
static std::vector<uint32_t> inflight;  /* slot indices, oldest first (under rm) */
static std::atomic<uint64_t> sync_wait_ns{ 0 }, sync_calls{ 0 };  /* waits by other threads (perf) */
static uint32_t async_slots() {         /* NOVA_GXM_ASYNC=0: one slot, waited at EndScene (the old synchronous path) */
    static uint32_t n = 0;
    if (!n) { const char *e = getenv("NOVA_GXM_ASYNC"); int v = e && *e ? atoi(e) : 3; n = v <= 0 ? 1 : v > 4 ? 4 : (uint32_t)v; }
    return n;
}

/* Options the settings menu (menu.cpp) can change at run time, through gxm_vk_get_option/gxm_vk_set_option (gxm_vk.h).
 * Each starts from its NOVA_* variable, read on first use; -1 = not read yet. Readers take them at scene or draw time. */
static std::atomic<int> opts[GXM_OPT_COUNT] = { -1, -1, -1, -1 };
extern "C" int gxm_vk_get_option(int o) {
    if (o < 0 || o >= GXM_OPT_COUNT) return 0;
    int v = opts[o].load(std::memory_order_relaxed);
    if (v >= 0) return v;
    static const char *const names[GXM_OPT_COUNT] = { "NOVA_GXM_DEFER", "NOVA_GXM_WIDE_LINES", "NOVA_GXM_DEPTH_LOAD", "NOVA_ANISO" };
    const char *e = getenv(names[o]);
    if (o == GXM_OPT_ANISO) { v = e && *e ? atoi(e) : 16; v = v <= 1 ? 1 : v >= 16 ? 16 : v >= 8 ? 8 : v >= 4 ? 4 : 2; }
    else v = !(e && *e == '0');
    int z = -1;
    return opts[o].compare_exchange_strong(z, v) ? v : z;
}
extern "C" void gxm_vk_set_option(int o, int v) { if (o >= 0 && o < GXM_OPT_COUNT) opts[o].store(v < 0 ? 0 : v); }

/* NOVA_SCALE: internal resolution, 1 (native), 2 (default) or 4, at start; the settings menu changes it at run time, and the NOVA_INPUT
 * "scale" step (gxm_vk_toggle_scale) switches between 1x and that scale (2x when started at 1x) at run time, from the next scene on. NOVA_SCALE_NATIVE: colour surface sizes kept at
 * 1x, as WxH separated by commas, or "none" (default: none). */
static std::atomic<uint32_t> scale_now{0}, scale_hi{0};
static uint32_t scale_cfg() {
    uint32_t s = scale_now.load(std::memory_order_relaxed);
    if (!s) {
        const char *e = getenv("NOVA_SCALE");
        int v = e ? atoi(e) : 2;                       /* 2x by default (2026-12-18) */
        s = v >= 4 ? 4 : v >= 2 ? 2 : 1;
        uint32_t z = 0;
        scale_hi.store(s > 1 ? s : 2);
        if (!scale_now.compare_exchange_strong(z, s)) s = z;
    }
    return s;
}
static uint32_t scale_for(uint32_t w, uint32_t h) {
    uint32_t s = scale_cfg();
    if (s == 1) return 1;
    static std::vector<std::pair<uint32_t, uint32_t>> native;
    static bool parsed;
    if (!parsed) {
        parsed = true;
        const char *e = getenv("NOVA_SCALE_NATIVE");
        for (const char *p = e ? e : ""; *p;) {
            char *q; unsigned long a = strtoul(p, &q, 10);
            if (q != p && *q == 'x') { char *r; unsigned long b = strtoul(q + 1, &r, 10); if (r != q + 1) native.push_back({ (uint32_t)a, (uint32_t)b }); q = r; }
            p = *q ? q + 1 : q;
        }
    }
    for (auto &n : native) if (n.first == w && n.second == h) return 1;
    if ((uint64_t)w * s > 8192 || (uint64_t)h * s > 8192) return 1;
    return s;
}

extern "C" uint64_t display_vblank_count(void);
bool in_window() { if (!V.vb_window) return true; uint64_t v = display_vblank_count(); return v >= V.vb0 && v <= V.vb1; }
bool dbg() { return V.debug && in_window(); }
bool dumping() { return V.vb_window && in_window(); }
void write_pam(const char *path, const uint8_t *rgba, uint32_t w, uint32_t h, uint32_t stride_px) {
    FILE *o = fopen(path, "wb");
    if (!o) return;
    fprintf(o, "P7\nWIDTH %u\nHEIGHT %u\nDEPTH 4\nMAXVAL 255\nTUPLTYPE RGB_ALPHA\nENDHDR\n", w, h);
    for (uint32_t y = 0; y < h; y++) fwrite(rgba + (size_t)y * stride_px * 4, 4, w, o);
    fclose(o);
}
/* once-per-key log (formats, surfaces) */
bool first_time(uint64_t key) { static std::unordered_map<uint64_t, bool> seen; return seen.emplace(key, true).second; }

uint32_t mem_type(uint32_t bits, VkMemoryPropertyFlags want) {
    VkPhysicalDeviceMemoryProperties mp; vkGetPhysicalDeviceMemoryProperties(V.pd, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want) return i;
    LOG("gxm_vk: no memory type %#x", want); abort();
}

Buffer make_buffer(VkDeviceSize size, VkBufferUsageFlags usage) {
    Buffer b; b.size = size;
    VkBufferCreateInfo bi{ VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    bi.size = size; bi.usage = usage;
    VKCHECK(vkCreateBuffer(V.dev, &bi, 0, &b.buf));
    VkMemoryRequirements mr; vkGetBufferMemoryRequirements(V.dev, b.buf, &mr);
    VkMemoryAllocateInfo ai{ VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    ai.allocationSize = mr.size;
    ai.memoryTypeIndex = mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VKCHECK(vkAllocateMemory(V.dev, &ai, 0, &b.mem));
    VKCHECK(vkBindBufferMemory(V.dev, b.buf, b.mem, 0));
    VKCHECK(vkMapMemory(V.dev, b.mem, 0, size, 0, (void **)&b.ptr));
    return b;
}

Image make_image(uint32_t w, uint32_t h, VkFormat fmt, VkImageUsageFlags usage, VkImageAspectFlags aspect, uint32_t levels = 1, uint32_t layers = 1,
                 VkImageCreateFlags flags = 0, const void *pnext = nullptr) {
    Image im; im.w = w; im.h = h; im.fmt = fmt;
    VkImageCreateInfo ii{ VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
    ii.pNext = pnext;
    ii.imageType = VK_IMAGE_TYPE_2D; ii.format = fmt; ii.extent = { w, h, 1 }; ii.mipLevels = levels; ii.arrayLayers = layers;
    ii.flags = flags;
    if (layers == 6) ii.flags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    ii.samples = VK_SAMPLE_COUNT_1_BIT; ii.tiling = VK_IMAGE_TILING_OPTIMAL; ii.usage = usage;
    ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VKCHECK(vkCreateImage(V.dev, &ii, 0, &im.img));
    VkMemoryRequirements mr; vkGetImageMemoryRequirements(V.dev, im.img, &mr);
    VkMemoryAllocateInfo ai{ VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    ai.allocationSize = mr.size; ai.memoryTypeIndex = mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    VKCHECK(vkAllocateMemory(V.dev, &ai, 0, &im.mem));
    VKCHECK(vkBindImageMemory(V.dev, im.img, im.mem, 0));
    VkImageViewCreateInfo vi{ VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
    vi.image = im.img; vi.viewType = layers == 6 ? VK_IMAGE_VIEW_TYPE_CUBE : VK_IMAGE_VIEW_TYPE_2D; vi.format = fmt;
    vi.subresourceRange = { aspect, 0, levels, 0, layers };
    VKCHECK(vkCreateImageView(V.dev, &vi, 0, &im.view));
    return im;
}
void destroy_image(Image &im) {
    if (im.view) vkDestroyImageView(V.dev, im.view, 0);
    if (im.img) vkDestroyImage(V.dev, im.img, 0);
    if (im.mem) vkFreeMemory(V.dev, im.mem, 0);
    im = Image{};
}

void barrier(VkCommandBuffer cb, VkImage img, VkImageAspectFlags aspect, VkImageLayout from, VkImageLayout to, uint32_t levels = 1, uint32_t layers = 1) {
    VkImageMemoryBarrier b{ VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
    b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT; b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    b.oldLayout = from; b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img; b.subresourceRange = { aspect, 0, levels, 0, layers };
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, 0, 0, 0, 1, &b);
}
/* colour image, mip levels [base, base+count) */
void barrier_lv(VkCommandBuffer cb, VkImage img, VkImageLayout from, VkImageLayout to, uint32_t base, uint32_t count) {
    if (!count) return;
    VkImageMemoryBarrier b{ VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
    b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT; b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    b.oldLayout = from; b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img; b.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, base, count, 0, 1 };
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, 0, 0, 0, 1, &b);
}
/* blit mip level `from` of a colour image to level `to` (both in the given layouts), whole extents */
void blit_level(VkCommandBuffer cb, VkImage img, uint32_t w0, uint32_t h0, uint32_t from, uint32_t to, VkFilter f) {
    VkImageBlit bl{};
    bl.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, from, 0, 1 };
    bl.srcOffsets[1] = { (int32_t)std::max(1u, w0 >> from), (int32_t)std::max(1u, h0 >> from), 1 };
    bl.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, to, 0, 1 };
    bl.dstOffsets[1] = { (int32_t)std::max(1u, w0 >> to), (int32_t)std::max(1u, h0 >> to), 1 };
    vkCmdBlitImage(cb, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bl, f);
}

/* per-scene linear allocator in the stream buffer; returns offset or ~0 when full */
VkDeviceSize stream_alloc(VkDeviceSize size, VkDeviceSize align = 256) {
    VkDeviceSize o = (V.stream_off + align - 1) & ~(align - 1);
    if (o + size > V.stream.size) return ~0ull;
    V.stream_off = o + size;
    return o;
}

/* shared: the presenter's instance extensions and surface (gxm_vk_init_shared); the queue family must also present to
 * it and the device gets VK_KHR_swapchain */
struct SharedReq { const char *const *iext; uint32_t niext; GxmVkSurfaceFn make_surface; void *ud; VkSurfaceKHR surf; bool ok; };
void vk_init(SharedReq *sh = nullptr) {
    V.init = true;
    if (const char *d = getenv("NOVA_GXM_DEBUG")) V.debug = atoi(d);
    if (const char *d = getenv("NOVA_GXM_DUMP")) V.dump_scenes = strtoull(d, 0, 0);
    if (const char *d = getenv("NOVA_GXM_VB")) {
        char *e; V.vb0 = strtoull(d, &e, 0); V.vb1 = *e == '-' ? strtoull(e + 1, 0, 0) : V.vb0; V.vb_window = true;
    }
    const char *e = getenv("NOVA_GXM_BACKEND");
    if (e && !strcmp(e, "0")) { V.disabled = true; LOG("gxm_vk: disabled (NOVA_GXM_BACKEND=0)"); return; }
    VkApplicationInfo app{ VK_STRUCTURE_TYPE_APPLICATION_INFO };
    app.pApplicationName = "nova-gxm"; app.apiVersion = VK_API_VERSION_1_2;
    std::vector<const char *> iext = { VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME };
    if (sh) for (uint32_t i = 0; i < sh->niext; i++) if (strcmp(sh->iext[i], iext[0])) iext.push_back(sh->iext[i]);
    VkInstanceCreateInfo ic{ VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
    ic.pApplicationInfo = &app; ic.enabledExtensionCount = (uint32_t)iext.size(); ic.ppEnabledExtensionNames = iext.data();
    VKCHECK(vkCreateInstance(&ic, 0, &V.inst));
    if (sh && !sh->make_surface(V.inst, &sh->surf, sh->ud)) { LOG("gxm_vk: presenter surface creation failed"); abort(); }
    uint32_t npd = 1; vkEnumeratePhysicalDevices(V.inst, &npd, &V.pd);
    if (!npd) { LOG("gxm_vk: no Vulkan device, rendering disabled"); V.disabled = true; return; }
    vkGetPhysicalDeviceProperties(V.pd, &V.props);
    uint32_t nqf = 0; vkGetPhysicalDeviceQueueFamilyProperties(V.pd, &nqf, 0);
    std::vector<VkQueueFamilyProperties> qfp(nqf); vkGetPhysicalDeviceQueueFamilyProperties(V.pd, &nqf, qfp.data());
    V.qf = ~0u;
    for (uint32_t i = 0; i < nqf; i++) {
        if (!(qfp[i].queueFlags & VK_QUEUE_GRAPHICS_BIT)) continue;
        VkBool32 pres = 1;
        if (sh) vkGetPhysicalDeviceSurfaceSupportKHR(V.pd, i, sh->surf, &pres);
        if (pres) { V.qf = i; break; }
    }
    if (V.qf == ~0u) { LOG("gxm_vk: no graphics queue%s", sh ? " that presents" : ""); abort(); }
    float prio = 1;
    VkDeviceQueueCreateInfo qi{ VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO };
    qi.queueFamilyIndex = V.qf; qi.queueCount = 1; qi.pQueuePriorities = &prio;
    uint32_t avail = 0; vkEnumerateDeviceExtensionProperties(V.pd, 0, &avail, 0);
    std::vector<VkExtensionProperties> ep(avail); vkEnumerateDeviceExtensionProperties(V.pd, 0, &avail, ep.data());
    std::vector<const char *> dext;
    for (auto &x : ep) if (!strcmp(x.extensionName, "VK_KHR_portability_subset")) dext.push_back("VK_KHR_portability_subset");
    if (sh) dext.push_back(VK_KHR_SWAPCHAIN_EXTENSION_NAME);
    VkPhysicalDeviceFeatures pf; vkGetPhysicalDeviceFeatures(V.pd, &pf);
    VkPhysicalDeviceFeatures want{};
    want.fillModeNonSolid = pf.fillModeNonSolid; want.depthBiasClamp = pf.depthBiasClamp;
    want.independentBlend = pf.independentBlend; want.shaderInt16 = pf.shaderInt16;
    {   /* Anisotropic filtering (2026-12-19): the feature is enabled whenever the GPU has it, so the settings menu can change
         * the level at run time (gxm_opt, GXM_OPT_ANISO); NOVA_ANISO sets the starting level (16 by default, 0/1 off). */
        if (pf.samplerAnisotropy) {
            want.samplerAnisotropy = VK_TRUE;
            VkPhysicalDeviceProperties pp; vkGetPhysicalDeviceProperties(V.pd, &pp);
            V.aniso_max = pp.limits.maxSamplerAnisotropy;
        }
        int a = gxm_vk_get_option(GXM_OPT_ANISO);
        LOG("gxm_vk: anisotropic filtering %s (%dx, device max %.0f)", a > 1 ? "on" : "off", a, V.aniso_max);
    }
    VkPhysicalDeviceVulkan11Features f11{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES };
    VkPhysicalDeviceVulkan12Features f12{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES };
    VkPhysicalDeviceFeatures2 pf2{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2 };
    pf2.pNext = &f11; f11.pNext = &f12;
    vkGetPhysicalDeviceFeatures2(V.pd, &pf2);
    VkPhysicalDeviceVulkan11Features w11{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES };
    VkPhysicalDeviceVulkan12Features w12{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES };
    w11.storageBuffer16BitAccess = f11.storageBuffer16BitAccess; w11.uniformAndStorageBuffer16BitAccess = f11.uniformAndStorageBuffer16BitAccess;
    w12.shaderFloat16 = f12.shaderFloat16; w12.shaderInt8 = f12.shaderInt8;
    w12.storageBuffer8BitAccess = f12.storageBuffer8BitAccess; w12.uniformAndStorageBuffer8BitAccess = f12.uniformAndStorageBuffer8BitAccess;
    w12.samplerMirrorClampToEdge = f12.samplerMirrorClampToEdge; V.mirror_clamp = f12.samplerMirrorClampToEdge;
    w11.pNext = &w12;
    VkDeviceCreateInfo dc{ VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO };
    dc.pNext = &w11;
    dc.queueCreateInfoCount = 1; dc.pQueueCreateInfos = &qi;
    dc.enabledExtensionCount = (uint32_t)dext.size(); dc.ppEnabledExtensionNames = dext.data();
    dc.pEnabledFeatures = &want;
    VKCHECK(vkCreateDevice(V.pd, &dc, 0, &V.dev));
    vkGetDeviceQueue(V.dev, V.qf, 0, &V.q);

    VkCommandPoolCreateInfo pc{ VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
    pc.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT; pc.queueFamilyIndex = V.qf;
    VKCHECK(vkCreateCommandPool(V.dev, &pc, 0, &V.pool));
    V.nslots = async_slots();
    for (uint32_t i = 0; i < V.nslots; i++) {
        Slot &sl = V.slots[i];
        VkCommandBuffer cbs[2];
        VkCommandBufferAllocateInfo ca{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
        ca.commandPool = V.pool; ca.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; ca.commandBufferCount = 2;
        VKCHECK(vkAllocateCommandBuffers(V.dev, &ca, cbs));
        sl.up_cb = cbs[0]; sl.cb = cbs[1];
        VkFenceCreateInfo fi{ VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
        VKCHECK(vkCreateFence(V.dev, &fi, 0, &sl.fence));
    }
    if (perf()) {                       /* GPU time per scene in the perf report */
        uint32_t nqf = 0; vkGetPhysicalDeviceQueueFamilyProperties(V.pd, &nqf, 0);
        std::vector<VkQueueFamilyProperties> qfp(nqf); vkGetPhysicalDeviceQueueFamilyProperties(V.pd, &nqf, qfp.data());
        VkPhysicalDeviceProperties pp; vkGetPhysicalDeviceProperties(V.pd, &pp);
        if (V.qf < nqf && qfp[V.qf].timestampValidBits && pp.limits.timestampPeriod > 0) {
            VkQueryPoolCreateInfo qi{ VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO };
            qi.queryType = VK_QUERY_TYPE_TIMESTAMP; qi.queryCount = 3 * V.nslots;
            VKCHECK(vkCreateQueryPool(V.dev, &qi, 0, &V.tsq));
            V.ts_ns = pp.limits.timestampPeriod;
        }
    }
    VkPipelineCacheCreateInfo pci{ VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO };
    VKCHECK(vkCreatePipelineCache(V.dev, &pci, 0, &V.pcache));

    /* descriptor set layouts (see the header comment) */
    VkDescriptorSetLayoutBinding ub[4] = {
        { 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT, 0 },
        { 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, 0 },
        { 2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT, 0 },
        { 3, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, 0 } };
    VkDescriptorSetLayoutCreateInfo dl{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
    dl.bindingCount = 4; dl.pBindings = ub;
    VKCHECK(vkCreateDescriptorSetLayout(V.dev, &dl, 0, &V.set_layout[0]));
    dl.bindingCount = 0; dl.pBindings = 0;
    VKCHECK(vkCreateDescriptorSetLayout(V.dev, &dl, 0, &V.set_layout[1]));
    VkDescriptorSetLayoutBinding tb[16];
    for (int s = 0; s < 2; s++) {
        for (uint32_t i = 0; i < 16; i++)
            tb[i] = { i, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, s ? VK_SHADER_STAGE_FRAGMENT_BIT : VK_SHADER_STAGE_VERTEX_BIT, 0 };
        dl.bindingCount = 16; dl.pBindings = tb;
        VKCHECK(vkCreateDescriptorSetLayout(V.dev, &dl, 0, &V.set_layout[2 + s]));
    }
    VkPipelineLayoutCreateInfo pl{ VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
    pl.setLayoutCount = 4; pl.pSetLayouts = V.set_layout;
    VKCHECK(vkCreatePipelineLayout(V.dev, &pl, 0, &V.layout));
    VkDescriptorPoolSize ps[3] = { { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 2 * 8192 }, { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2 * 8192 },
                                   { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 32 * 8192 } };
    VkDescriptorPoolCreateInfo dp{ VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
    dp.maxSets = 3 * 8192; dp.poolSizeCount = 3; dp.pPoolSizes = ps;
    for (uint32_t i = 0; i < V.nslots; i++) {   /* host-visible buffers: only the pages a scene touches become resident */
        Slot &sl = V.slots[i];
        VKCHECK(vkCreateDescriptorPool(V.dev, &dp, 0, &sl.dpool));
        sl.stream = make_buffer(256u << 20, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT |
                                                VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
        sl.readback = make_buffer(4096u * 4096u * 4u, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    }
    V.up_cb = V.slots[0].up_cb; V.cb = V.slots[0].cb; V.fence = V.slots[0].fence; V.dpool = V.slots[0].dpool;
    V.stream = V.slots[0].stream; V.readback = V.slots[0].readback;

    VkFormatProperties fp;
    vkGetPhysicalDeviceFormatProperties(V.pd, VK_FORMAT_D32_SFLOAT_S8_UINT, &fp);
    if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT)) V.depth_fmt = VK_FORMAT_D24_UNORM_S8_UINT;

    /* translator features, as Vita3K sets them for this kind of device */
    V.features.spirv_shader = true;
    V.features.support_unknown_format = true;
    vkGetPhysicalDeviceFormatProperties(V.pd, VK_FORMAT_R8G8B8A8_USCALED, &fp);
    V.features.support_scaled_attribute_formats = (fp.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT) != 0;
    bool rgb_all = true;
    for (int f = 0; f < 64; f++) {
        vkGetPhysicalDeviceFormatProperties(V.pd, (VkFormat)f, &fp);
        V.rgb_attr_ok[f] = (fp.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT) != 0;
    }
    for (VkFormat f : { VK_FORMAT_R8G8B8_UNORM, VK_FORMAT_R8G8B8_UINT, VK_FORMAT_R16G16B16_SFLOAT, VK_FORMAT_R16G16B16_UNORM })
        rgb_all &= V.rgb_attr_ok[f];
    V.features.support_rgb_attributes = rgb_all;
    /* f16 packing in translated shaders: NOVA_SHADER_FASTPACK=0 exact Vita emulation, 1 plain, 2 (default) clamp (RESEARCH.md §42) */
    { const char *e = getenv("NOVA_SHADER_FASTPACK"); int m = e && *e ? atoi(e) : 2; V.features.nova_f16_pack = m < 0 || m > 2 ? 2 : m; }

    /* dummy texture (opaque magenta marks an unsupported texture) and sampler */
    V.dummy_tex = make_image(1, 1, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
    V.dummy_cube = make_image(1, 1, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_IMAGE_ASPECT_COLOR_BIT, 1, 6);
    VkSamplerCreateInfo si{ VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
    si.magFilter = si.minFilter = VK_FILTER_NEAREST;
    si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    VKCHECK(vkCreateSampler(V.dev, &si, 0, &V.dummy_sampler));
    {
        VkCommandBufferBeginInfo bb{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
        bb.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        VKCHECK(vkBeginCommandBuffer(V.up_cb, &bb));
        uint32_t px = 0xFFFF00FFu; memcpy(V.stream.ptr, &px, 4);
        barrier(V.up_cb, V.dummy_tex.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkBufferImageCopy c{}; c.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }; c.imageExtent = { 1, 1, 1 };
        vkCmdCopyBufferToImage(V.up_cb, V.stream.buf, V.dummy_tex.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
        barrier(V.up_cb, V.dummy_tex.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        barrier(V.up_cb, V.dummy_cube.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, 6);
        for (uint32_t f = 0; f < 6; f++) {
            VkBufferImageCopy cc = c; cc.imageSubresource.baseArrayLayer = f;
            vkCmdCopyBufferToImage(V.up_cb, V.stream.buf, V.dummy_cube.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &cc);
        }
        barrier(V.up_cb, V.dummy_cube.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 1, 6);
        VKCHECK(vkEndCommandBuffer(V.up_cb));
        VkSubmitInfo s{ VK_STRUCTURE_TYPE_SUBMIT_INFO }; s.commandBufferCount = 1; s.pCommandBuffers = &V.up_cb;
        VKCHECK(vkQueueSubmit(V.q, 1, &s, V.fence));
        VKCHECK(vkWaitForFences(V.dev, 1, &V.fence, VK_TRUE, UINT64_MAX));
        VKCHECK(vkResetFences(V.dev, 1, &V.fence));
    }
    if (sh) { sh->ok = true; V.shared = true; }
    LOG("gxm_vk: %s, depth %s, scaled attributes %s, RGB attributes %s, f16 packing %s, internal resolution %ux%s, %u scene slots%s", V.props.deviceName,
        V.depth_fmt == VK_FORMAT_D32_SFLOAT_S8_UINT ? "D32S8" : "D24S8",
        V.features.support_scaled_attribute_formats ? "yes" : "no", V.features.support_rgb_attributes ? "yes" : "no",
        V.features.nova_f16_pack == 2 ? "fast (clamp)" : V.features.nova_f16_pack == 1 ? "plain" : "exact", scale_cfg(),
        V.shared ? ", device shared with the presenter" : "", V.nslots, V.nslots > 1 ? " (async)" : " (synchronous)");
}

/* ------------------------------------------------------------------ render passes and targets */
/* depth_load: the depth/stencil attachment keeps its contents (a force-loaded depth surface); otherwise it is cleared.
 * depth_store: its contents are stored for a later scene that force-loads them; otherwise they are dropped (DONT_CARE),
 * which on a tile-based GPU saves writing the whole depth image (~42 MB per scene at 4x, RESEARCH.md §41).
 * All variants are compatible render passes, so pipelines and framebuffers are made with the clear+store one. */
VkRenderPass render_pass(VkFormat cf, bool depth_load = false, bool depth_store = true) {
    auto key = std::make_pair(cf, (depth_load ? 1 : 0) | (depth_store ? 2 : 0));
    auto it = V.rps.find(key);
    if (it != V.rps.end()) return it->second;
    VkAttachmentDescription at[2] = {};
    at[0].format = cf; at[0].samples = VK_SAMPLE_COUNT_1_BIT;
    at[0].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD; at[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    at[0].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE; at[0].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    at[0].initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL; at[0].finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    at[1].format = V.depth_fmt; at[1].samples = VK_SAMPLE_COUNT_1_BIT;
    at[1].loadOp = depth_load ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_CLEAR;
    at[1].storeOp = depth_store ? VK_ATTACHMENT_STORE_OP_STORE : VK_ATTACHMENT_STORE_OP_DONT_CARE;
    at[1].stencilLoadOp = at[1].loadOp; at[1].stencilStoreOp = at[1].storeOp;
    at[1].initialLayout = depth_load ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED;
    at[1].finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    VkAttachmentReference cr = { 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL }, dr = { 1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL };
    VkSubpassDescription sp{}; sp.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sp.colorAttachmentCount = 1; sp.pColorAttachments = &cr; sp.pDepthStencilAttachment = &dr;
    VkSubpassDependency dep[2] = {};
    dep[0].srcSubpass = VK_SUBPASS_EXTERNAL; dep[0].dstSubpass = 0;
    dep[0].srcStageMask = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT; dep[0].dstStageMask = VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT;
    dep[0].srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT; dep[0].dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    dep[1].srcSubpass = 0; dep[1].dstSubpass = VK_SUBPASS_EXTERNAL;
    dep[1].srcStageMask = VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT; dep[1].dstStageMask = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    dep[1].srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT; dep[1].dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    VkRenderPassCreateInfo rc{ VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO };
    rc.attachmentCount = 2; rc.pAttachments = at; rc.subpassCount = 1; rc.pSubpasses = &sp;
    rc.dependencyCount = 2; rc.pDependencies = dep;
    VkRenderPass rp; VKCHECK(vkCreateRenderPass(V.dev, &rc, 0, &rp));
    V.rps[key] = rp;
    return rp;
}

/* colour surface format -> Vulkan format and bytes per pixel (0: unsupported) */
VkFormat color_format(uint32_t f, uint32_t *bpp) {
    *bpp = 4;
    switch (f) {
    case SCE_GXM_COLOR_FORMAT_U8U8U8U8_ABGR: return VK_FORMAT_R8G8B8A8_UNORM;
    case SCE_GXM_COLOR_FORMAT_U8U8U8U8_ARGB: return VK_FORMAT_B8G8R8A8_UNORM;
    /* one byte per pixel: the game renders a 512x512 U8_R target (with a DF32M depth buffer) and samples it as a
     * U8 texture with the 1RRR swizzle. Drawn as RGBA8 it also wrote 4 bytes per pixel back to guest memory. */
    case SCE_GXM_COLOR_FORMAT_U8_R: *bpp = 1; return VK_FORMAT_R8_UNORM;
    default:
        if (first_time(0xC0000000000ull | f)) LOG("gxm_vk: colour surface format %#x not supported yet, rendered as U8U8U8U8_ABGR", f);
        return VK_FORMAT_R8G8B8A8_UNORM;
    }
}

/* ------------------------------------------------------------------ textures */
/* bits per texel of a base format (0 = unknown); block formats report per-texel bits */
uint32_t tex_bits(uint32_t base) {
    switch (base) {
    case SCE_GXM_TEXTURE_BASE_FORMAT_U8: case SCE_GXM_TEXTURE_BASE_FORMAT_S8: case SCE_GXM_TEXTURE_BASE_FORMAT_P8: return 8;
    case SCE_GXM_TEXTURE_BASE_FORMAT_U4U4U4U4: case SCE_GXM_TEXTURE_BASE_FORMAT_U8U3U3U2: case SCE_GXM_TEXTURE_BASE_FORMAT_U1U5U5U5:
    case SCE_GXM_TEXTURE_BASE_FORMAT_U5U6U5: case SCE_GXM_TEXTURE_BASE_FORMAT_S5S5U6: case SCE_GXM_TEXTURE_BASE_FORMAT_U8U8:
    case SCE_GXM_TEXTURE_BASE_FORMAT_S8S8: case SCE_GXM_TEXTURE_BASE_FORMAT_U16: case SCE_GXM_TEXTURE_BASE_FORMAT_S16:
    case SCE_GXM_TEXTURE_BASE_FORMAT_F16: return 16;
    case SCE_GXM_TEXTURE_BASE_FORMAT_U8U8U8: case SCE_GXM_TEXTURE_BASE_FORMAT_S8S8S8: return 24;
    case SCE_GXM_TEXTURE_BASE_FORMAT_F16F16F16F16: case SCE_GXM_TEXTURE_BASE_FORMAT_U16U16U16U16:
    case SCE_GXM_TEXTURE_BASE_FORMAT_S16S16S16S16: case SCE_GXM_TEXTURE_BASE_FORMAT_F32F32: case SCE_GXM_TEXTURE_BASE_FORMAT_U32U32: return 64;
    case SCE_GXM_TEXTURE_BASE_FORMAT_PVRT2BPP: case SCE_GXM_TEXTURE_BASE_FORMAT_PVRTII2BPP: return 2;
    case SCE_GXM_TEXTURE_BASE_FORMAT_PVRT4BPP: case SCE_GXM_TEXTURE_BASE_FORMAT_PVRTII4BPP: case SCE_GXM_TEXTURE_BASE_FORMAT_P4:
    case SCE_GXM_TEXTURE_BASE_FORMAT_UBC1: case SCE_GXM_TEXTURE_BASE_FORMAT_UBC4: case SCE_GXM_TEXTURE_BASE_FORMAT_SBC4:
    case SCE_GXM_TEXTURE_BASE_FORMAT_ETC1: return 4;
    case SCE_GXM_TEXTURE_BASE_FORMAT_UBC2: case SCE_GXM_TEXTURE_BASE_FORMAT_UBC3: case SCE_GXM_TEXTURE_BASE_FORMAT_UBC5:
    case SCE_GXM_TEXTURE_BASE_FORMAT_SBC5: return 8;
    default: return base < 0x20000000u ? 32 : 0;
    }
}
bool is_bc(uint32_t base) { return base >= SCE_GXM_TEXTURE_BASE_FORMAT_UBC1 && base <= SCE_GXM_TEXTURE_BASE_FORMAT_UBC3; }

uint32_t morton_compact(uint32_t x) {
    x &= 0x55555555; x = (x ^ (x >> 1)) & 0x33333333; x = (x ^ (x >> 2)) & 0x0f0f0f0f;
    x = (x ^ (x >> 4)) & 0x00ff00ff; x = (x ^ (x >> 8)) & 0x0000ffff; return x;
}
/* GXM swizzled layout of a w×h grid of elements (power-of-two sides): Morton order within squares of the
 * smaller side, squares placed along the longer side (Vita3K swizzled_texture_to_linear_texture) */
void unswizzle(uint8_t *dst, const uint8_t *src, uint32_t w, uint32_t h, uint32_t esize) {
    uint32_t mn = std::min(w, h), k = std::bit_width(mn) - 1;
    for (uint32_t i = 0; i < w * h; i++) {
        uint32_t x = morton_compact(i >> 1) & (mn - 1), y = morton_compact(i) & (mn - 1), up = (i >> (2 * k)) << k;
        if (w >= h) x |= up; else y |= up;
        memcpy(dst + ((size_t)y * w + x) * esize, src + (size_t)i * esize, esize);
    }
}
/* inverse of unswizzle: linear w×h elements -> GXM swizzled layout (render targets with a swizzled colour surface) */
void swizzle(uint8_t *dst, const uint8_t *src, uint32_t w, uint32_t h, uint32_t esize) {
    uint32_t mn = std::min(w, h), k = std::bit_width(mn) - 1;
    for (uint32_t i = 0; i < w * h; i++) {
        uint32_t x = morton_compact(i >> 1) & (mn - 1), y = morton_compact(i) & (mn - 1), up = (i >> (2 * k)) << k;
        if (w >= h) x |= up; else y |= up;
        memcpy(dst + (size_t)i * esize, src + ((size_t)y * w + x) * esize, esize);
    }
}
void untile(uint8_t *dst, const uint8_t *src, uint32_t w, uint32_t h, uint32_t esize) {   /* 32×32 tiles */
    uint32_t wt = (w + 31) >> 5;
    for (uint32_t y = 0; y < h; y++)
        for (uint32_t x = 0; x < w; x++) {
            uint32_t o = ((((x >> 5) + wt * (y >> 5)) << 10) | (x & 31) | ((y & 31) << 5)) * esize;
            memcpy(dst + ((size_t)y * w + x) * esize, src + o, esize);
        }
}

/* BC1-3 block decoders -> RGBA8 */
void rgb565(uint16_t c, uint8_t *o) {
    o[0] = (uint8_t)(((c >> 11) & 31) * 255 / 31); o[1] = (uint8_t)(((c >> 5) & 63) * 255 / 63); o[2] = (uint8_t)((c & 31) * 255 / 31);
}
void bc1_block(const uint8_t *b, uint8_t out[16][4], bool force4) {
    uint16_t c0 = b[0] | b[1] << 8, c1 = b[2] | b[3] << 8;
    uint8_t p[4][4];
    rgb565(c0, p[0]); rgb565(c1, p[1]); p[0][3] = p[1][3] = 255;
    if (c0 > c1 || force4) {
        for (int i = 0; i < 3; i++) { p[2][i] = (uint8_t)((2 * p[0][i] + p[1][i]) / 3); p[3][i] = (uint8_t)((p[0][i] + 2 * p[1][i]) / 3); }
        p[2][3] = p[3][3] = 255;
    } else {
        for (int i = 0; i < 3; i++) { p[2][i] = (uint8_t)((p[0][i] + p[1][i]) / 2); p[3][i] = 0; }
        p[2][3] = 255; p[3][3] = 0;
    }
    uint32_t idx = b[4] | b[5] << 8 | b[6] << 16 | (uint32_t)b[7] << 24;
    for (int i = 0; i < 16; i++) memcpy(out[i], p[(idx >> (2 * i)) & 3], 4);
}
void bc_alpha_block(const uint8_t *b, uint8_t out[16][4]) {   /* BC3 alpha */
    uint8_t a[8]; a[0] = b[0]; a[1] = b[1];
    if (a[0] > a[1]) for (int i = 1; i < 7; i++) a[i + 1] = (uint8_t)(((7 - i) * a[0] + i * a[1]) / 7);
    else { for (int i = 1; i < 5; i++) a[i + 1] = (uint8_t)(((5 - i) * a[0] + i * a[1]) / 5); a[6] = 0; a[7] = 255; }
    uint64_t bits = 0; for (int i = 0; i < 6; i++) bits |= (uint64_t)b[2 + i] << (8 * i);
    for (int i = 0; i < 16; i++) out[i][3] = a[(bits >> (3 * i)) & 7];
}
void decode_bc(uint32_t base, const uint8_t *src, uint8_t *dst, uint32_t w, uint32_t h) {  /* linear block order */
    uint32_t bw = (w + 3) / 4, bh = (h + 3) / 4, bs = base == SCE_GXM_TEXTURE_BASE_FORMAT_UBC1 ? 8 : 16;
    uint8_t px[16][4];
    for (uint32_t by = 0; by < bh; by++)
        for (uint32_t bx = 0; bx < bw; bx++) {
            const uint8_t *b = src + ((size_t)by * bw + bx) * bs;
            if (base == SCE_GXM_TEXTURE_BASE_FORMAT_UBC1) bc1_block(b, px, false);
            else {
                bc1_block(b + 8, px, true);
                if (base == SCE_GXM_TEXTURE_BASE_FORMAT_UBC2) for (int i = 0; i < 16; i++) px[i][3] = (uint8_t)(((b[i / 2] >> (4 * (i & 1))) & 15) * 17);
                else bc_alpha_block(b, px);
            }
            for (int i = 0; i < 16; i++) {
                uint32_t x = bx * 4 + (i & 3), y = by * 4 + (i >> 2);
                if (x < w && y < h) memcpy(dst + ((size_t)y * w + x) * 4, px[i], 4);
            }
        }
}

/* output channel sources: 0-3 = input component (from the lowest bits up), 4 = zero, 5 = one */
struct Swz { uint8_t s[4]; };      /* R, G, B, A */
/* names list fields from the most significant (as GXM names them); for 3/4-component formats they describe the
 * memory layout, for 1/2-component formats the A,B,G,R outputs */
Swz swz_from_layout(const char *name, int n) {      /* n fields named MSB-first, e.g. "ABGR", "1BGR", "BGR" */
    Swz z = { { 4, 4, 4, 5 } };
    for (int i = 0; i < n; i++) {
        int comp = n - 1 - i;      /* field index from the LSB */
        switch (name[i]) { case 'R': z.s[0] = comp; break; case 'G': z.s[1] = comp; break; case 'B': z.s[2] = comp; break; case 'A': z.s[3] = comp; break; }
    }
    return z;
}
Swz swz_from_outputs(const char *abgr) {             /* 4 chars for outputs A,B,G,R; R/G = input 0/1 */
    Swz z;
    for (int i = 0; i < 4; i++) {
        char ch = abgr[i]; uint8_t v = ch == 'R' ? 0 : ch == 'G' ? 1 : ch == '0' ? 4 : 5;
        z.s[3 - i] = v;
    }
    return z;
}
bool tex_swizzle(uint32_t base, uint32_t swz, int ncomp, Swz *out) {
    static const char *s4[8] = { "ABGR", "ARGB", "RGBA", "BGRA", "1BGR", "1RGB", "RGB1", "BGR1" };
    static const char *s3[2] = { "BGR", "RGB" };
    static const char *s2[6] = { "1 GR", "00GR", "GRRR", "RGGG", "GRGR", "00RG" };
    static const char *s1[8] = { "1  R", "000R", "111R", "RRRR", "0RRR", "1RRR", "R000", "R111" };
    uint32_t m = (swz >> 12) & 7;
    (void)base;
    switch (ncomp) {
    case 4: *out = swz_from_layout(s4[m], 4); return true;
    case 3: if (m > 1) return false; *out = swz_from_layout(s3[m], 3); return true;
    case 2:
        if (m > 5) return false;
        if (m == 0) { *out = { { 0, 1, 4, 5 } }; return true; }
        *out = swz_from_outputs(s2[m]); return true;
    case 1:
        if (m == 0) { *out = { { 0, 4, 4, 5 } }; return true; }
        *out = swz_from_outputs(s1[m]); return true;
    }
    return false;
}

/* field widths (MSB first) of the packed unorm formats handled by the generic path */
int packed_widths(uint32_t base, int w[4]) {
    switch (base) {
    case SCE_GXM_TEXTURE_BASE_FORMAT_U8: w[0] = 8; return 1;
    case SCE_GXM_TEXTURE_BASE_FORMAT_U8U8: w[0] = w[1] = 8; return 2;
    case SCE_GXM_TEXTURE_BASE_FORMAT_U5U6U5: w[0] = 5; w[1] = 6; w[2] = 5; return 3;
    case SCE_GXM_TEXTURE_BASE_FORMAT_U8U8U8: w[0] = w[1] = w[2] = 8; return 3;
    case SCE_GXM_TEXTURE_BASE_FORMAT_U4U4U4U4: w[0] = w[1] = w[2] = w[3] = 4; return 4;
    case SCE_GXM_TEXTURE_BASE_FORMAT_U1U5U5U5: w[0] = 1; w[1] = w[2] = w[3] = 5; return 4;
    case SCE_GXM_TEXTURE_BASE_FORMAT_U8U3U3U2: w[0] = 8; w[1] = w[2] = 3; w[3] = 2; return 4;
    case SCE_GXM_TEXTURE_BASE_FORMAT_U8U8U8U8: w[0] = w[1] = w[2] = w[3] = 8; return 4;
    default: return 0;
    }
}

/* ---- PVRTC1 (PVRT2BPP / PVRT4BPP) decoder, after the PowerVR SDK's PVRTDecompress (as Vita3K uses it). The 64-bit
 * words (modulation u32, then colour u32) are stored in twiddled order: y in the even bits, x in the odd bits over the
 * smaller dimension (the same order as GXM's swizzled layout, so swizzled PVRT textures need no other unswizzling). */
namespace pvrtc {
struct C { int r, g, b, a; };
C color_a(uint32_t c) {
    if (c & 0x8000) return { (int)((c & 0x7c00) >> 10), (int)((c & 0x3e0) >> 5), (int)((c & 0x1e) | ((c & 0x1e) >> 4)), 0xf };
    return { (int)(((c & 0xf00) >> 7) | ((c & 0xf00) >> 11)), (int)(((c & 0xf0) >> 3) | ((c & 0xf0) >> 7)),
             (int)(((c & 0xe) << 1) | ((c & 0xe) >> 2)), (int)((c & 0x7000) >> 11) };
}
C color_b(uint32_t c) {
    if (c & 0x80000000u) return { (int)((c & 0x7c000000) >> 26), (int)((c & 0x3e00000) >> 21), (int)((c & 0x1f0000) >> 16), 0xf };
    return { (int)(((c & 0xf000000) >> 23) | ((c & 0xf000000) >> 27)), (int)(((c & 0xf00000) >> 19) | ((c & 0xf00000) >> 23)),
             (int)(((c & 0xf0000) >> 15) | ((c & 0xf0000) >> 19)), (int)((c & 0x70000000) >> 27) };
}
void interp(C P, C Q, C R, C S, C *out, int ww, bool bpp4) {
    C hP = { P.r * ww, P.g * ww, P.b * ww, P.a * ww }, hR = { R.r * ww, R.g * ww, R.b * ww, R.a * ww };
    C qp = { Q.r - P.r, Q.g - P.g, Q.b - P.b, Q.a - P.a }, sr = { S.r - R.r, S.g - R.g, S.b - R.b, S.a - R.a };
    for (int x = 0; x < ww; x++) {
        C res = { 4 * hP.r, 4 * hP.g, 4 * hP.b, 4 * hP.a }, dy = { hR.r - hP.r, hR.g - hP.g, hR.b - hP.b, hR.a - hP.a };
        for (int y = 0; y < 4; y++) {
            C &o = out[y * ww + x];
            if (bpp4) o = { (res.r >> 6) + (res.r >> 1), (res.g >> 6) + (res.g >> 1), (res.b >> 6) + (res.b >> 1), (res.a >> 4) + res.a };
            else o = { (res.r >> 7) + (res.r >> 2), (res.g >> 7) + (res.g >> 2), (res.b >> 7) + (res.b >> 2), (res.a >> 5) + (res.a >> 1) };
            res.r += dy.r; res.g += dy.g; res.b += dy.b; res.a += dy.a;
        }
        hP.r += qp.r; hP.g += qp.g; hP.b += qp.b; hP.a += qp.a;
        hR.r += sr.r; hR.g += sr.g; hR.b += sr.b; hR.a += sr.a;
    }
}
/* modulation values/modes of one word into the 16x8 window at (ox, oy) ([y][x]) */
void unpack_mod(uint32_t mod, uint32_t col, int ox, int oy, int val[8][16], int mode[8][16], bool bpp4) {
    uint32_t mm = col & 1, bits = mod;
    if (!bpp4) {
        if (mm) {
            if (bits & 1) {
                mm = (bits & (1u << 20)) ? 3 : 2;
                if (bits & (1u << 21)) bits |= 1u << 20; else bits &= ~(1u << 20);
            }
            if (bits & 2) bits |= 1; else bits &= ~1u;
            for (int y = 0; y < 4; y++)
                for (int x = 0; x < 8; x++) {
                    mode[y + oy][x + ox] = (int)mm;
                    if (((x ^ y) & 1) == 0) { val[y + oy][x + ox] = bits & 3; bits >>= 2; }
                }
        } else
            for (int y = 0; y < 4; y++)
                for (int x = 0; x < 8; x++) { mode[y + oy][x + ox] = (int)mm; val[y + oy][x + ox] = (bits & 1) ? 3 : 0; bits >>= 1; }
    } else {
        for (int y = 0; y < 4; y++)
            for (int x = 0; x < 4; x++) {
                int v = bits & 3; bits >>= 2;
                if (mm) v = v == 1 ? 4 : v == 2 ? 14 : v == 3 ? 8 : 0;
                else { v *= 3; if (v > 3) v -= 1; }
                val[y + oy][x + ox] = v; mode[y + oy][x + ox] = (int)mm;
            }
    }
}
int get_mod(int val[8][16], int mode[8][16], int x, int y, bool bpp4) {
    if (bpp4) return val[y][x];
    static const int rep[4] = { 0, 3, 5, 8 };
    if (mode[y][x] == 0 || ((x ^ y) & 1) == 0) return rep[val[y][x]];
    if (mode[y][x] == 1) return (rep[val[y - 1][x]] + rep[val[y + 1][x]] + rep[val[y][x - 1]] + rep[val[y][x + 1]] + 2) / 4;
    if (mode[y][x] == 2) return (rep[val[y][x - 1]] + rep[val[y][x + 1]] + 1) / 2;
    return (rep[val[y - 1][x]] + rep[val[y + 1][x]] + 1) / 2;
}
uint32_t twiddle(uint32_t nx, uint32_t ny, uint32_t x, uint32_t y) {
    uint32_t mn = std::min(nx, ny), out = 0, bit = 1, dst = 1, sh = 0;
    while (bit < mn) { if (y & bit) out |= dst; if (x & bit) out |= dst << 1; bit <<= 1; dst <<= 2; sh++; }
    uint32_t rest = (nx > ny ? x : y) >> sh;
    return out | rest << (2 * sh);
}
/* src: words for a pw×ph texture (pow2, at least one word each way); dst: pw×ph RGBA8 */
void decode(const uint8_t *src, uint8_t *dst, uint32_t pw, uint32_t ph, bool bpp4) {
    const int ww = bpp4 ? 4 : 8, wh = 4;
    const int nx = (int)std::max<uint32_t>(pw / ww, 1), ny = (int)std::max<uint32_t>(ph / wh, 1);
    const uint32_t W = nx * ww;
    std::vector<uint8_t> full((size_t)nx * ww * ny * wh * 4);
    auto word = [&](int x, int y, uint32_t &m, uint32_t &c) {
        const uint8_t *p = src + (size_t)twiddle(nx, ny, x, y) * 8;
        memcpy(&m, p, 4); memcpy(&c, p + 4, 4);
    };
    for (int wy = -1; wy < ny - 1; wy++)
        for (int wx = -1; wx < nx - 1; wx++) {
            int px = (wx + nx) % nx, py = (wy + ny) % ny, qx = (wx + 1) % nx, ry = (wy + 1) % ny;
            uint32_t m[4], c[4];
            word(px, py, m[0], c[0]); word(qx, py, m[1], c[1]); word(px, ry, m[2], c[2]); word(qx, ry, m[3], c[3]);
            int val[8][16], mode[8][16];
            unpack_mod(m[0], c[0], 0, 0, val, mode, bpp4); unpack_mod(m[1], c[1], ww, 0, val, mode, bpp4);
            unpack_mod(m[2], c[2], 0, wh, val, mode, bpp4); unpack_mod(m[3], c[3], ww, wh, val, mode, bpp4);
            C ua[32], ub[32];
            interp(color_a(c[0]), color_a(c[1]), color_a(c[2]), color_a(c[3]), ua, ww, bpp4);
            interp(color_b(c[0]), color_b(c[1]), color_b(c[2]), color_b(c[3]), ub, ww, bpp4);
            uint8_t px8[32][4];
            for (int y = 0; y < wh; y++)
                for (int x = 0; x < ww; x++) {
                    int mv = get_mod(val, mode, x + ww / 2, y + wh / 2, bpp4);
                    bool punch = mv > 10;
                    if (punch) mv -= 10;
                    const C &a = ua[y * ww + x], &b = ub[y * ww + x];
                    uint8_t *o = px8[y * ww + x];
                    o[0] = (uint8_t)((a.r * (8 - mv) + b.r * mv) / 8); o[1] = (uint8_t)((a.g * (8 - mv) + b.g * mv) / 8);
                    o[2] = (uint8_t)((a.b * (8 - mv) + b.b * mv) / 8); o[3] = punch ? 0 : (uint8_t)((a.a * (8 - mv) + b.a * mv) / 8);
                }
            /* the decoded word-sized window is centred between the four words: its quarters land in P, Q, R, S */
            for (int y = 0; y < wh / 2; y++)
                for (int x = 0; x < ww / 2; x++) {
                    auto put = [&](int bx, int by, int ox, int oy, int sx, int sy) {
                        memcpy(&full[(((size_t)by * wh + oy + y) * W + (size_t)bx * ww + ox + x) * 4], px8[(sy + y) * ww + sx + x], 4);
                    };
                    put(px, py, ww / 2, wh / 2, 0, 0);
                    put(qx, py, 0, wh / 2, ww / 2, 0);
                    put(px, ry, ww / 2, 0, 0, wh / 2);
                    put(qx, ry, 0, 0, ww / 2, wh / 2);
                }
        }
    for (uint32_t y = 0; y < ph; y++) memcpy(dst + (size_t)y * pw * 4, &full[(size_t)y * W * 4], (size_t)pw * 4);
}
} // namespace pvrtc

/* ---- texture layouts. Mirrors Vita3K's upload_bound_texture / texture_source_size walk:
 *  - levels: min(mip count, bit_width(min(w, h))); each level halves the width and height;
 *  - layout size (the memory a level occupies): power-of-two sides (except a linear texture without a mip chain),
 *    aligned to the block size (linear: width to 8 texels; tiled: 32×32); levels follow each other directly;
 *  - cube: 6 faces, each with its levels; a cube with a mip chain lays out every possible level down to 1×1, and a
 *    face starts 2 KiB-aligned when large enough (see below); otherwise 4-aligned. */
struct TexFmt { uint32_t base, bw, bh, bpp; bool bc, pvrt; };
bool tex_fmt(uint32_t base, TexFmt &f) {
    f = { base, 1, 1, tex_bits(base), is_bc(base), false };
    if (f.bc) { f.bw = f.bh = 4; return true; }
    if (base == SCE_GXM_TEXTURE_BASE_FORMAT_PVRT4BPP) { f.bw = f.bh = 4; f.pvrt = true; return true; }
    if (base == SCE_GXM_TEXTURE_BASE_FORMAT_PVRT2BPP) { f.bw = 8; f.bh = 4; f.pvrt = true; return true; }
    int wd[4];
    return packed_widths(base, wd) != 0;
}

struct DecodedTex {
    uint32_t w = 0, h = 0, levels = 1, faces = 1;
    bool cube = false;
    std::vector<uint8_t> data;                 /* RGBA8: face 0 levels 0..n-1, face 1 ... */
    std::vector<std::pair<size_t, std::pair<uint32_t, uint32_t>>> parts;   /* per face×level: offset, (w, h) */
    uint32_t addr = 0, size = 0;               /* guest bytes read */
};

/* NOVA_SCALE_SURFACE_LOD=0: scaled surfaces are sampled plainly (their mip chain still serves minification) */
static bool surface_lod_on() {
    static int on = -1;
    if (on < 0) { const char *e = getenv("NOVA_SCALE_SURFACE_LOD"); on = !(e && *e == '0'); }
    return on;
}
static bool mips_on() {   /* NOVA_GXM_MIPS=0: upload only level 0 (the old behaviour) */
    static int on = -1;
    if (on < 0) { const char *e = getenv("NOVA_GXM_MIPS"); on = !(e && *e == '0'); }
    return on != 0;
}

/* one level: memory layout -> RGBA8 (w×h) */
bool decode_level(const TexFmt &f, const Swz &z, uint32_t type, const uint8_t *src, uint32_t w, uint32_t h, uint32_t lin_stride, uint8_t *out) {
    const bool swizzled = type == SCE_GXM_TEXTURE_SWIZZLED || type == SCE_GXM_TEXTURE_SWIZZLED_ARBITRARY || type == SCE_GXM_TEXTURE_CUBE ||
                          type == SCE_GXM_TEXTURE_CUBE_ARBITRARY;
    std::vector<uint8_t> rgba;           /* R,G,B,A from the decoder, before the swizzle (block formats only) */
    if (f.pvrt) {
        if (!swizzled) return false;
        uint32_t pw = align_up(std::bit_ceil(w), f.bw), ph = align_up(std::bit_ceil(h), f.bh);
        std::vector<uint8_t> full((size_t)pw * ph * 4);
        pvrtc::decode(src, full.data(), pw, ph, f.base == SCE_GXM_TEXTURE_BASE_FORMAT_PVRT4BPP);
        rgba.resize((size_t)w * h * 4);
        for (uint32_t y = 0; y < h; y++) memcpy(&rgba[(size_t)y * w * 4], &full[(size_t)y * pw * 4], (size_t)w * 4);
    } else {
        const uint32_t ew = (w + f.bw - 1) / f.bw, eh = (h + f.bh - 1) / f.bh;
        const uint32_t esize = f.bc ? (f.base == SCE_GXM_TEXTURE_BASE_FORMAT_UBC1 ? 8 : 16) : f.bpp / 8;
        if (!f.bc && f.bpp % 8) return false;
        std::vector<uint8_t> lin((size_t)ew * eh * esize);
        if (swizzled) {
            uint32_t pw = std::bit_ceil(ew), ph = std::bit_ceil(eh);
            std::vector<uint8_t> tmp((size_t)pw * ph * esize);
            unswizzle(tmp.data(), src, pw, ph, esize);
            for (uint32_t y = 0; y < eh; y++) memcpy(&lin[(size_t)y * ew * esize], &tmp[(size_t)y * pw * esize], (size_t)ew * esize);
        } else if (type == SCE_GXM_TEXTURE_TILED) {
            untile(lin.data(), src, ew, eh, esize);
        } else {
            for (uint32_t y = 0; y < eh; y++) memcpy(&lin[(size_t)y * ew * esize], src + (size_t)y * lin_stride, (size_t)ew * esize);
        }
        if (f.bc) {
            rgba.resize((size_t)w * h * 4);
            decode_bc(f.base, lin.data(), rgba.data(), w, h);
        } else {
            int wd[4]; int n = packed_widths(f.base, wd);
            if (!n) return false;
            int shift[4], width[4], tot = 0;
            for (int i = 0; i < n; i++) tot += wd[i];
            for (int i = 0, s = tot; i < n; i++) { s -= wd[i]; shift[n - 1 - i] = s; width[n - 1 - i] = wd[i]; }
            for (size_t i = 0; i < (size_t)w * h; i++) {
                uint32_t v = 0; memcpy(&v, &lin[i * esize], esize);
                uint8_t comp[6];
                for (int j = 0; j < n; j++) { uint32_t mx = (1u << width[j]) - 1; comp[j] = (uint8_t)(((v >> shift[j]) & mx) * 255 / mx); }
                comp[4] = 0; comp[5] = 255;
                for (int c = 0; c < 4; c++) out[i * 4 + c] = comp[z.s[c]];
            }
            return true;
        }
    }
    /* block formats decode to R,G,B,A = components 0..3 (the ABGR swizzle); apply the texture's swizzle relative to it */
    for (size_t i = 0; i < (size_t)w * h; i++) {
        const uint8_t *p = &rgba[i * 4];
        for (int c = 0; c < 4; c++) out[i * 4 + c] = z.s[c] < 4 ? p[z.s[c]] : z.s[c] == 4 ? 0 : 255;
    }
    return true;
}

/* YUV420 (movie frames: SceAvPlayer output copied into a texture by the game). Level 0 only, linear layouts.
 * Layout: Y rows of align(w, 8) bytes (the stride for LINEAR_STRIDED), then directly the chroma: P2 = one interleaved
 * plane of h/2 rows of the same stride, P3 = two planes of h/2 rows of stride/2. Vita3K (texture_size_first_mip) places
 * the chroma after power-of-two sides when the mip count field is not 15; not done here: the game fills its movie
 * texture with one contiguous copy of the w×h×1.5 frame (sceGxmTransferCopy in 0x81367968), so its planes are tight.
 * Chroma order: GXM names components from the most significant end (U8U8U8U8_ABGR has R in the lowest byte), so YVU is
 * taken as U first in memory (NV12; P3: the U plane first) and YUV as V first. The game's movie texture is
 * 0x90003001 = YUV420P2 YVU_CSC1 (engine format 0xc940c7, mapped in 0x81A5F66A) and SceAvPlayer (hle_avplayer.c) writes
 * NV12, so the two agree; NOVA_YUV_SWAP=1 flips the order if movie colours come out wrong (faces blue / skies orange).
 * Colour space: BT.601 limited range (16-235) for CSC0 and CSC1 alike. Which matrix each CSC selects is not known; the
 * game uses only CSC1, and the one movie that carries colour tags is BT.601 limited (smpte170m). */
bool decode_yuv420(const uint32_t *t, uint32_t base, uint32_t swz, DecodedTex &d) {
    const uint32_t type = (t[1] >> 29) << 29;
    if (type != SCE_GXM_TEXTURE_LINEAR && type != SCE_GXM_TEXTURE_LINEAR_STRIDED) return false;
    const uint32_t w = d.w, h = d.h;
    uint32_t stride = type == SCE_GXM_TEXTURE_LINEAR_STRIDED ? (t[3] & 0xFFFFF) : align_up(w, 8);
    const uint32_t pw = stride, ph = h;
    static int swap_env = -1;
    if (swap_env < 0) { const char *e = getenv("NOVA_YUV_SWAP"); swap_env = e && *e == '1'; }
    const bool p3 = base == SCE_GXM_TEXTURE_BASE_FORMAT_YUV420P3, swap = (((swz >> 12) & 1) == 0) != (swap_env == 1);
    const uint8_t *y = g_mem + d.addr, *c0 = y + (size_t)pw * ph, *c1 = c0 + (size_t)(pw / 2) * (ph / 2);
    const uint32_t cstride = p3 ? stride / 2 : stride;
    /* BT.601 limited-range coefficients in 16.16 */
    const int ky = 76309, krv = 104597, kgu = 25675, kgv = 53279, kbu = 132201;
    d.levels = 1; d.faces = 1; d.cube = false;
    d.data.resize((size_t)w * h * 4);
    for (uint32_t j = 0; j < h; j++) {
        uint8_t *o = &d.data[(size_t)j * w * 4];
        const uint8_t *yr = y + (size_t)j * stride, *cr0 = c0 + (size_t)(j / 2) * cstride, *cr1 = c1 + (size_t)(j / 2) * cstride;
        for (uint32_t i = 0; i < w; i++) {
            int u, v;
            if (p3) { u = cr0[i / 2]; v = cr1[i / 2]; }
            else { u = cr0[(i & ~1u)]; v = cr0[(i & ~1u) + 1]; }
            if (swap) std::swap(u, v);
            int yy = (yr[i] - 16) * ky; u -= 128; v -= 128;
            o[i * 4 + 0] = (uint8_t)std::clamp((yy + krv * v + 32768) >> 16, 0, 255);
            o[i * 4 + 1] = (uint8_t)std::clamp((yy - kgu * u - kgv * v + 32768) >> 16, 0, 255);
            o[i * 4 + 2] = (uint8_t)std::clamp((yy + kbu * u + 32768) >> 16, 0, 255);
            o[i * 4 + 3] = 255;
        }
    }
    d.parts.push_back({ 0, { w, h } });
    d.size = (uint32_t)((size_t)pw * ph * 3 / 2);
    return true;
}

/* decoded RGBA8 of texture t (16-byte SceGxmTexture copy, runtime layout), all faces and levels; false if unsupported */
bool decode_texture(const uint32_t *t, DecodedTex &d) {
    const uint32_t w = ((t[1] >> 12) & 0xFFF) + 1, h = (t[1] & 0xFFF) + 1;
    const uint32_t base = (t[0] >> 31) << 31 | ((t[1] >> 24) & 0x1F) << 24, swz = ((t[3] >> 28) & 7) << 12;
    const uint32_t type = (t[1] >> 29) << 29, mip_field = (t[0] >> 15) & 15;
    d.w = w; d.h = h; d.addr = t[2]; d.size = 0;
    if (base == SCE_GXM_TEXTURE_BASE_FORMAT_YUV420P2 || base == SCE_GXM_TEXTURE_BASE_FORMAT_YUV420P3)
        return decode_yuv420(t, base, swz, d);
    TexFmt f;
    if (!tex_fmt(base, f) || !f.bpp) return false;
    Swz z;
    int ncomp = f.bc || f.pvrt ? 4 : 0;
    if (!ncomp) { int wd[4]; ncomp = packed_widths(base, wd); }
    if (!tex_swizzle(base, swz, ncomp, &z)) return false;
    const bool cube = type == SCE_GXM_TEXTURE_CUBE || type == SCE_GXM_TEXTURE_CUBE_ARBITRARY;
    const bool strided = type == SCE_GXM_TEXTURE_LINEAR_STRIDED;
    uint32_t true_mips = strided ? 1 : ((mip_field + 1) & 15);
    if (!true_mips) true_mips = 1;
    const uint32_t levels = std::min<uint32_t>(true_mips, std::bit_width(std::min(w, h)));
    d.levels = mips_on() ? levels : 1;
    d.faces = cube ? 6 : 1; d.cube = cube;
    /* layout walk */
    const uint32_t block_bytes = f.bw * f.bh * f.bpp / 8, block_shift = std::bit_width(f.bw * f.bh) - 1;
    uint32_t align_w = f.bw, align_h = f.bh;
    if (type == SCE_GXM_TEXTURE_LINEAR || strided) align_w = std::max(align_w, 8u);
    else if (type == SCE_GXM_TEXTURE_TILED) { align_w = std::max(align_w, 32u); align_h = std::max(align_h, 32u); }
    const bool no_chain = mip_field == 15;
    uint32_t lay_w0 = w, lay_h0 = h;
    if (!(no_chain && type == SCE_GXM_TEXTURE_LINEAR) && !strided) { lay_w0 = std::bit_ceil(w); lay_h0 = std::bit_ceil(h); }
    uint32_t face_align = 4;
    if (cube && !no_chain) {
        if ((w >= 32 && h >= 32 && (f.bpp <= 8 || f.bc)) || (w >= 16 && h >= 16 && (f.bpp == 16 || f.bpp == 32)) || (w >= 8 && h >= 8 && f.bpp == 64))
            face_align = 2048;
    }
    const bool all_mips = cube && !no_chain;
    size_t total = 0;
    for (uint32_t l = 0; l < d.levels; l++) total += (size_t)std::max(w >> l, 1u) * std::max(h >> l, 1u) * 4;
    d.data.resize(total * d.faces);
    uint32_t off = 0;           /* guest offset from t[2] */
    size_t doff = 0;
    for (uint32_t face = 0; face < d.faces; face++) {
        uint32_t lw = lay_w0, lh = lay_h0;
        for (uint32_t l = 0; lw > 0 && lh > 0 && (l < levels || all_mips); l++) {
            if (l < d.levels) {
                uint32_t mw = std::max(w >> l, 1u), mh = std::max(h >> l, 1u);
                uint32_t stride;
                if (strided) stride = t[3] & 0xFFFFF;
                else stride = align_up(mw, align_w) / f.bw * (f.bc ? (f.base == SCE_GXM_TEXTURE_BASE_FORMAT_UBC1 ? 8 : 16) : std::max(f.bpp / 8, 1u));
                if (!decode_level(f, z, type, g_mem + d.addr + off, mw, mh, stride, &d.data[doff])) return false;
                d.parts.push_back({ doff, { mw, mh } });
                doff += (size_t)mw * mh * 4;
            }
            if (strided) off += (t[3] & 0xFFFFF) * align_up(h, f.bh);
            else off += ((align_up(lw, align_w) * align_up(lh, align_h)) >> block_shift) * block_bytes;
            lw /= 2; lh /= 2;
        }
        off = align_up(off, face_align);
    }
    d.size = off;
    return true;
}

/* hints format for the translator from a texture */
SceGxmTextureFormat tex_format(const uint32_t *t) {
    return (SceGxmTextureFormat)((t[0] >> 31) << 31 | ((t[1] >> 24) & 0x1F) << 24 | ((t[3] >> 28) & 7) << 12);
}
bool tex_is_cube(const uint32_t *t) { uint32_t ty = t[1] >> 29 << 29; return ty == SCE_GXM_TEXTURE_CUBE || ty == SCE_GXM_TEXTURE_CUBE_ARBITRARY; }

/* sampler: address modes, filters, mip filter and lod bias (31 = 0.0, steps of 1/8, as Vita3K). Levels beyond those
 * uploaded are clamped by the image view, so maxLod is left open. */
VkSampler sampler_for(const uint32_t *t) {
    uint32_t vaddr = (t[0] >> 1) & 7, uaddr = (t[0] >> 4) & 7, mipf = (t[0] >> 7) & 1, minf = (t[0] >> 8) & 3, magf = (t[0] >> 10) & 3;
    uint32_t bias = mips_on() ? (t[0] >> 19) & 63 : 31;
    uint32_t cube = tex_is_cube(t);
    if ((t[1] >> 29 << 29) == SCE_GXM_TEXTURE_LINEAR_STRIDED) minf = magf;     /* linear strided: min filter = mag filter */
    /* the anisotropy level is part of the key: a change in the menu makes new samplers, and the old ones (perhaps still in
     * use by scenes in flight) stay cached */
    const uint32_t aniso = (minf == SCE_GXM_TEXTURE_FILTER_LINEAR || minf == SCE_GXM_TEXTURE_FILTER_MIPMAP_LINEAR) && V.aniso_max > 1 ? (uint32_t)std::min<float>((float)gxm_vk_get_option(GXM_OPT_ANISO), V.aniso_max) : 0;
    uint64_t key = vaddr | uaddr << 3 | minf << 6 | magf << 8 | mipf << 10 | bias << 11 | cube << 17 | (uint64_t)aniso << 18;
    auto it = V.samplers.find(key);
    if (it != V.samplers.end()) return it->second;
    auto addr = [](uint32_t m) {
        switch (m) {
        case SCE_GXM_TEXTURE_ADDR_REPEAT: case SCE_GXM_TEXTURE_ADDR_REPEAT_IGNORE_BORDER: return VK_SAMPLER_ADDRESS_MODE_REPEAT;
        case SCE_GXM_TEXTURE_ADDR_MIRROR: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
        case SCE_GXM_TEXTURE_ADDR_MIRROR_CLAMP: return V.mirror_clamp ? VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE : VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
        default: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        }
    };
    auto filt = [](uint32_t f) { return (f == SCE_GXM_TEXTURE_FILTER_LINEAR || f == SCE_GXM_TEXTURE_FILTER_MIPMAP_LINEAR) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST; };
    VkSamplerCreateInfo si{ VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
    si.magFilter = filt(magf); si.minFilter = filt(minf);
    si.mipmapMode = mipf ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    si.addressModeU = cube ? VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE : addr(uaddr);
    si.addressModeV = cube ? VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE : addr(vaddr);
    si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    si.mipLodBias = std::clamp(((float)bias - 31.0f) / 8.0f, -V.props.limits.maxSamplerLodBias, V.props.limits.maxSamplerLodBias);
    si.minLod = 0; si.maxLod = mips_on() ? VK_LOD_CLAMP_NONE : 0;
    /* anisotropy only where the game asked for linear minification: point-sampled textures (UI, lookup tables) keep
     * their exact texels. Screen-aligned reads (post-processing, 2D) have an isotropic footprint and are unaffected. */
    if (aniso > 1 && si.minFilter == VK_FILTER_LINEAR) { si.anisotropyEnable = VK_TRUE; si.maxAnisotropy = (float)aniso; }
    VkSampler s; VKCHECK(vkCreateSampler(V.dev, &si, 0, &s));
    V.samplers[key] = s;
    return s;
}

/* sRGB textures: sceGxmTextureSetGammaMode's mode (hle_gxm.c keeps it in word 0 bits 25-26). A texture with a gamma
 * mode is stored in sRGB and the hardware converts it to linear when sampling, so it is uploaded as an _SRGB image and
 * the sampler does the same. Every mode (R / G / GR / BGR) is treated as "all colour channels": the texture is decoded
 * to RGBA8 first, so the per-channel modes of one- and two-channel formats are approximated. Without this, sRGB
 * textures sample too bright: per the Project Nativ port, cutscene characters came out washed out (a red outfit pink,
 * black suits grey) and the sky's pink glow turned magenta. NOVA_GXM_SRGB=0 turns it off. (2026-12-16, not yet checked
 * in game.) */
static uint32_t tex_gamma(const uint32_t *t) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("NOVA_GXM_SRGB"); on = !(e && *e == '0'); }
    return on ? (t[0] >> 25) & 3 : 0;
}

/* CPU transfers (gxm_backend_mem_written): guest ranges with the sequence number of their latest write. Kept apart
 * from V.m, which the scene thread holds while a transfer may come from another thread (or from inside the scene). */
static std::mutex xfer_m;
static std::vector<std::pair<std::pair<uint32_t, uint32_t>, uint64_t>> xfers;   /* (addr, size), seq */
static uint64_t xfer_seq;
extern "C" void gxm_backend_mem_written(uint32_t addr, uint32_t size) {
    if (!size) return;
    std::lock_guard<std::mutex> lk(xfer_m);
    ++xfer_seq;
    for (auto &x : xfers)
        if (x.first.first == addr && x.first.second == size) { x.second = xfer_seq; return; }
    if (xfers.size() >= 256) xfers.erase(xfers.begin());      /* oldest first */
    xfers.push_back({ { addr, size }, xfer_seq });
}
/* true if a transfer newer than seq overlaps [addr, addr+size); *now = the current sequence number */
static bool xfer_overlaps(uint32_t addr, uint32_t size, uint64_t seq, uint64_t *now) {
    std::lock_guard<std::mutex> lk(xfer_m);
    *now = xfer_seq;
    if (seq == xfer_seq) return false;
    for (auto &x : xfers)
        if (x.second > seq && x.first.first < addr + size && addr < x.first.first + x.first.second) return true;
    return false;
}

/* ------------------------------------------------------------------ async scenes: retirement (struct Slot) */
/* the bytes of write-back wb (packed rows at src) that fall in guest range [lo, hi). Swizzled surfaces: guest byte
 * offset = Morton index * bpp, so the range is an index range; the power-of-two padding outside w×h is left alone. */
static void write_part(const WriteBack &wb, const uint8_t *src, uint64_t lo, uint64_t hi) {
    if (wb.type == 0x08000000u) {
        const uint32_t bpp = wb.bpp, pw = std::bit_ceil(wb.w), ph = std::bit_ceil(wb.h);
        const uint32_t mn = std::min(pw, ph), k = std::bit_width(mn) - 1;
        lo = std::max<uint64_t>(lo, wb.addr); hi = std::min<uint64_t>(hi, (uint64_t)wb.addr + (uint64_t)pw * ph * bpp);
        if (lo >= hi) return;
        const uint32_t i0 = (uint32_t)((lo - wb.addr) / bpp), i1 = (uint32_t)((hi - wb.addr + bpp - 1) / bpp);
        uint8_t *dst = g_mem + wb.addr;
        for (uint32_t i = i0; i < i1; i++) {
            uint32_t x = morton_compact(i >> 1) & (mn - 1), y = morton_compact(i) & (mn - 1), up = (i >> (2 * k)) << k;
            if (pw >= ph) x |= up; else y |= up;
            if (x >= wb.w || y >= wb.h) continue;
            if (bpp == 1) dst[i] = src[(size_t)y * wb.w + x];
            else memcpy(dst + (size_t)i * bpp, src + ((size_t)y * wb.w + x) * bpp, bpp);
        }
        return;
    }
    const size_t row = (size_t)wb.w * wb.bpp, pitch = (size_t)wb.stride * wb.bpp;
    if (!pitch || lo >= hi) return;
    uint32_t y0 = lo > wb.addr ? (uint32_t)((lo - wb.addr) / pitch) : 0;
    uint32_t y1 = (uint32_t)std::min<uint64_t>(wb.h, hi > wb.addr ? (hi - wb.addr + pitch - 1) / pitch : 0);
    for (uint32_t y = y0; y < y1; y++) {
        uint64_t d0 = wb.addr + (uint64_t)y * pitch, d1 = d0 + row;
        uint64_t a = std::max<uint64_t>(d0, lo), b = std::min<uint64_t>(d1, hi);
        if (a < b) memcpy(g_mem + a, src + (size_t)y * row + (a - d0), b - a);
    }
}

/* guest memory gets the slot's colour surface (the readback of its native-size level) */
void write_back(const Slot &sl) {
    const WriteBack &wb = sl.wb;
    const uint8_t *src = sl.readback.ptr;
    const uint32_t bpp = wb.bpp;
    write_part(wb, src, wb.addr, (uint64_t)wb.addr + wb.size);
    if (wb.dump) {
        char path[96]; snprintf(path, sizeof path, "build/scene_vb%llu_%llu_%08x.pam", (unsigned long long)wb.vb,
                                (unsigned long long)wb.scene, wb.addr);
        if (bpp == 4) write_pam(path, src, wb.w, wb.h, wb.w);
        if (bpp == 4 && wb.dump_scaled) {
            snprintf(path, sizeof path, "build/scene_vb%llu_%llu_%08x_x%u.pam", (unsigned long long)wb.vb,
                     (unsigned long long)wb.scene, wb.addr, wb.S);
            write_pam(path, src + (size_t)wb.w * wb.h * 4, wb.w * wb.S, wb.h * wb.S, wb.w * wb.S);
        }
        else if (bpp == 1) {
            std::vector<uint8_t> g((size_t)wb.w * wb.h * 4);
            for (size_t i = 0; i < (size_t)wb.w * wb.h; i++) g[i * 4] = g[i * 4 + 1] = g[i * 4 + 2] = src[i], g[i * 4 + 3] = 255;
            write_pam(path, g.data(), wb.w, wb.h, wb.w);
        }
    }
    if (wb.scene <= V.dump_scenes && bpp == 4) {        /* NOVA_GXM_DUMP=n: build/scene_<k>.ppm, channels as stored (byte 0,1,2) */
        char path[64]; snprintf(path, sizeof path, "build/scene_%03llu.ppm", (unsigned long long)wb.scene);
        if (FILE *o = fopen(path, "wb")) {
            fprintf(o, "P6 %u %u 255\n", wb.w, wb.h);
            for (uint32_t y = 0; y < wb.h; y++)
                for (uint32_t x = 0; x < wb.w; x++) fwrite(src + ((size_t)y * wb.w + x) * 4, 1, 3, o);
            fclose(o);
            LOG("gxm_vk: %s: surface %08x fmt %#x, first pixel %02x %02x %02x %02x", path, wb.addr, wb.fmt, src[0], src[1], src[2], src[3]);
        }
    }
}

/* Retires the oldest in-flight slot (ret_m held): waits for its fence, destroys its replaced textures, writes its colour
 * surface to guest memory. false if nothing is in flight. */
bool retire_front(bool scene_thread) {
    uint32_t idx;
    { std::lock_guard<std::mutex> lk(rm); if (inflight.empty()) return false; idx = inflight.front(); }
    Slot &sl = V.slots[idx];
    uint64_t t0 = now_ns();
    VKCHECK(vkWaitForFences(V.dev, 1, &sl.fence, VK_TRUE, UINT64_MAX));
    uint64_t t1 = now_ns();
    if (!scene_thread) sync_wait_ns += t1 - t0;
    else if (perf()) P.wait += t1 - t0;
    VKCHECK(vkResetFences(V.dev, 1, &sl.fence));
    if (sl.ts) {                        /* NOVA_PERF: this scene's GPU span, and the union of spans (busy time) */
        sl.ts = false;
        uint64_t q[3];
        if (vkGetQueryPoolResults(V.dev, V.tsq, 3 * idx, 3, sizeof q, q, 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS && q[2] >= q[0]) {
            static uint64_t last_end;
            uint64_t a = (uint64_t)(q[0] * V.ts_ns), b = (uint64_t)(q[2] * V.ts_ns), m = (uint64_t)(q[1] * V.ts_ns);
            P.gpu_sum += b - a; P.gpu_n++;
            auto &g = P.gpu_by[(uint64_t)sl.ts_w | (uint64_t)sl.ts_h << 16 | (uint64_t)sl.ts_addr << 32];
            g[0] += b - a; g[1] += b > m ? b - m : 0; g[2]++; g[3] += sl.ts_draws;
            if (b > last_end) { P.gpu_busy += b - std::max(a, last_end); last_end = b; }
        }
    }
    for (auto &im : sl.trash) destroy_image(im);
    sl.trash.clear();
    if (sl.wb.rb) write_back(sl);
    if (scene_thread && perf()) P.wb += now_ns() - t1;
    std::lock_guard<std::mutex> lk(rm);
    if (sl.wb.rb) {
        const WriteBack &wb = sl.wb;
        auto it = std::find_if(V.written.begin(), V.written.end(), [&](auto &x) { return x.addr == wb.addr; });
        if (it != V.written.end()) { it->size = wb.size; it->scene = wb.scene; }
        else V.written.push_back({ wb.addr, wb.size, wb.scene });
    }
    sl.pending = false;
    inflight.erase(inflight.begin());
    return true;
}
/* retires in order every slot up to submission `last` */
void retire_through(uint64_t last, bool scene_thread) {
    std::lock_guard<std::mutex> g(ret_m);
    for (;;) {
        { std::lock_guard<std::mutex> lk(rm); if (inflight.empty() || V.slots[inflight.front()].seq > last) return; }
        retire_front(scene_thread);
    }
}
/* guest bytes [addr, addr+size) are about to be read by the backend: land the in-flight write-backs over them first */
void sync_range(uint32_t addr, uint32_t size) {
    uint64_t last = 0;
    {
        std::lock_guard<std::mutex> lk(rm);
        for (uint32_t i : inflight) {
            const WriteBack &w = V.slots[i].wb;
            if (w.rb && w.addr < addr + size && addr < w.addr + w.size) last = V.slots[i].seq;
        }
    }
    if (last) retire_through(last, true);
}

/* Render-to-texture from the surface cache: a view of the cached image of a valid colour surface that texture t
 * describes exactly (same address and size, U8U8U8U8 or U8 texels over a 4- or 1-byte surface, the same layout and
 * stride, no mip chain, not the surface being rendered). The texture's swizzle becomes the view's component mapping:
 * Swz gives, for each output R,G,B,A, the texel field (from the LSB; = byte) or a constant 0/1, and the image stores
 * field i as component i (R8G8B8A8, R8) or B,G,R,A (B8G8R8A8, the ARGB surfaces). 0 = no match: decode guest memory. */
static VkFormat srgb_twin(VkFormat f) {
    return f == VK_FORMAT_B8G8R8A8_UNORM ? VK_FORMAT_B8G8R8A8_SRGB : f == VK_FORMAT_R8G8B8A8_UNORM ? VK_FORMAT_R8G8B8A8_SRGB :
           f == VK_FORMAT_R8_UNORM ? VK_FORMAT_R8_SRGB : VK_FORMAT_UNDEFINED;
}
static bool surf_mutable() {   /* NOVA_GXM_MUTABLE=0: surfaces get no sRGB views (gamma textures over them are decoded from guest memory) */
    static int on = -1;
    if (on < 0) { const char *e = getenv("NOVA_GXM_MUTABLE"); on = !(e && *e == '0'); }
    return on;
}
VkImageView surface_view(const uint32_t *t, uint32_t *scale) {
    if (!V.surf_cache || V.surfs.empty()) return 0;
    const uint32_t addr = t[2], w = ((t[1] >> 12) & 0xFFF) + 1, h = (t[1] & 0xFFF) + 1;
    Surf *sf = nullptr;
    for (auto &kv : V.surfs)
        if (kv.second.valid && kv.second.addr == addr && kv.second.w == w && kv.second.h == h) { sf = &kv.second; break; }
    if (!sf || sf == V.surf) return 0;
    const uint32_t base = (t[0] >> 31) << 31 | ((t[1] >> 24) & 0x1F) << 24, swz = ((t[3] >> 28) & 7) << 12;
    const uint32_t type = (t[1] >> 29) << 29, mip_field = (t[0] >> 15) & 15;
    if (sf->bpp == 4 ? base != SCE_GXM_TEXTURE_BASE_FORMAT_U8U8U8U8 : sf->bpp == 1 ? base != SCE_GXM_TEXTURE_BASE_FORMAT_U8 : true) return 0;
    if (sf->type == 0x08000000u) { if (type != SCE_GXM_TEXTURE_SWIZZLED) return 0; }
    else if (sf->type == 0) {
        if (type == SCE_GXM_TEXTURE_LINEAR) { if (align_up(w, 8) != sf->stride) return 0; }
        else if (type == SCE_GXM_TEXTURE_LINEAR_STRIDED) { if ((t[3] & 0xFFFFF) != sf->stride * sf->bpp) return 0; }
        else return 0;
    } else return 0;
    if (type != SCE_GXM_TEXTURE_LINEAR_STRIDED && mip_field != 15 && ((mip_field + 1) & 15) > 1 && mips_on()) return 0;
    uint64_t xnow;
    if (xfer_overlaps(sf->addr, sf->size, sf->xfer_seen, &xnow)) {    /* the CPU wrote it */
        std::lock_guard<std::mutex> lk(qm); sf->valid = sf->ready = false; return 0;
    }
    Swz z;
    if (!tex_swizzle(base, swz, sf->bpp == 4 ? 4 : 1, &z)) return 0;
    static const VkComponentSwizzle rgba[4] = { VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_G, VK_COMPONENT_SWIZZLE_B, VK_COMPONENT_SWIZZLE_A };
    static const VkComponentSwizzle bgra[4] = { VK_COMPONENT_SWIZZLE_B, VK_COMPONENT_SWIZZLE_G, VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_A };
    const VkComponentSwizzle *field = sf->im.fmt == VK_FORMAT_B8G8R8A8_UNORM ? bgra : rgba;
    VkComponentSwizzle m[4];
    for (int c = 0; c < 4; c++) m[c] = z.s[c] == 4 ? VK_COMPONENT_SWIZZLE_ZERO : z.s[c] == 5 ? VK_COMPONENT_SWIZZLE_ONE : field[z.s[c]];
    VkFormat vf = sf->im.fmt;
    if (tex_gamma(t)) {
        if (!sf->mutable_) return 0;
        vf = srgb_twin(vf);
        VkFormatProperties fp; vkGetPhysicalDeviceFormatProperties(V.pd, vf, &fp);
        if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)) return 0;
    }
    uint64_t vk = (uint64_t)vf | (uint64_t)m[0] << 32 | (uint64_t)m[1] << 40 | (uint64_t)m[2] << 48 | (uint64_t)m[3] << 56;
    VkImageView &v = sf->views[vk];
    if (!v) {
        VkImageViewCreateInfo vi{ VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
        vi.image = sf->im.img; vi.viewType = VK_IMAGE_VIEW_TYPE_2D; vi.format = vf;
        vi.components = { m[0], m[1], m[2], m[3] };
        vi.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, sf->levels, 0, 1 };   /* scaled: the chain down to the native size */
        VKCHECK(vkCreateImageView(V.dev, &vi, 0, &v));
        if (first_time(0x5F000000000ull ^ vk ^ sf->addr))
            LOG("gxm_vk: render-to-texture %08x %ux%u: texture fmt %#x type %#x gamma %u -> view of the cached surface", addr, w, h,
                tex_format(t), type, tex_gamma(t));
    }
    if (perf()) P.rtt++;
    *scale = sf->scale;
    return v;
}

/* image view for texture t: cached by descriptor, re-checked by content hash every 64 scenes, after a
 * colour surface write-back over its memory and after a CPU transfer into it (movie frames). All faces (cube) and mip levels are uploaded. */
VkImageView texture_view(const uint32_t *t, uint32_t *surf_scale) {
    *surf_scale = 0;                    /* the scale of the cached surface sampled instead (0: not one) */
    const bool cube = tex_is_cube(t);
    VkImageView dummy = cube ? V.dummy_cube.view : V.dummy_tex.view;
    if (!t[2] || !t[1]) return dummy;
    const uint32_t gamma = tex_gamma(t);
    /* key: words 1-3 (size, format, type, address, swizzle, stride) + format bit, gamma and the mip count */
    uint64_t key = fnv(t + 1, 12, (uint64_t)(t[0] >> 31) | (uint64_t)gamma << 1 | (uint64_t)((t[0] >> 15) & 15) << 3);
    if (dumping() && first_time(key * 0x9E3779B97F4A7C15ull + 1)) {    /* NOVA_GXM_VB: each texture bound in the window (level 0, face 0) */
        DecodedTex d;
        if (decode_texture(t, d))
            for (uint32_t l = 0; l < d.levels; l++) {
                auto &p = d.parts[l];
                char path[96]; snprintf(path, sizeof path, "build/tex_%08x_%08x_%ux%u_l%u.pam", d.addr, tex_format(t), d.w, d.h, l);
                write_pam(path, d.data.data() + p.first, p.second.first, p.second.second, p.second.first);
            }
    }
    if (VkImageView sv = surface_view(t, surf_scale)) return sv;
    TexEntry &e = V.textures[key];
    if (e.im.img) sync_range(e.addr, e.size);       /* a write-back in flight over it lands now (and marks it written) */
    else {                                          /* not decoded yet: its exact size is unknown, a generous bound will do */
        uint64_t est = (uint64_t)(((t[1] >> 12) & 0xFFF) + 1) * ((t[1] & 0xFFF) + 1) * 8 * (cube ? 6 : 1);
        sync_range(t[2], (uint32_t)std::min<uint64_t>(est, 64u << 20));
    }
    bool stale = !e.im.img;
    int why = 0;                                  /* perf: 0 new, 1 transfer, 2 periodic re-check, 3 surface written */
    uint64_t xfer_now = 0;
    if (xfer_overlaps(e.addr, e.size, e.xfer_seen, &xfer_now) && !stale) stale = true, why = 1;
    if (!stale && e.checked_scene + 64 <= V.scene_no) stale = true, why = 2;
    if (!stale) {
        std::lock_guard<std::mutex> lk(rm);
        for (auto &wr : V.written)
            if (wr.scene > e.uploaded_scene && wr.addr < e.addr + e.size && e.addr < wr.addr + wr.size) { stale = true; why = 3; break; }
    }
    if (!stale) return e.im.view;
    PerfScope pt_(&P.tex);
    if (e.im.img && e.size) {           /* same descriptor, so the same guest range: decode only if its bytes changed */
        uint64_t th0 = perf() ? now_ns() : 0;
        uint64_t rh = fasthash(g_mem + e.addr, e.size);
        if (perf()) P.hash_ns += now_ns() - th0;
        if (rh == e.hash) { e.checked_scene = V.scene_no; e.uploaded_scene = V.scene_no; e.xfer_seen = xfer_now; return e.im.view; }
    }
    DecodedTex d;
    uint64_t td0 = perf() ? now_ns() : 0;
    bool ok = decode_texture(t, d);
    if (perf()) { P.decode_ns += now_ns() - td0; P.why[why]++; P.why_bytes[why] += d.size; }
    e.checked_scene = V.scene_no; e.xfer_seen = xfer_now;
    {   /* inventory: every (format, type, gamma, mip count, lod bias) combination once */
        uint32_t mips = (t[0] >> 15) & 15, bias = (t[0] >> 19) & 63;
        uint64_t fk = (uint64_t)tex_format(t) << 32 | (t[1] >> 29) << 16 | bias << 8 | gamma << 4 | mips;
        if (first_time(fk))
            LOG("gxm_vk: texture format %#x type %#x gamma %u mips %u lod bias %u (first: %ux%u @%08x, %u levels x %u faces, %u bytes)%s",
                tex_format(t), t[1] >> 29 << 29, gamma, (mips + 1) & 15, bias, d.w, d.h, d.addr, d.levels, d.faces, d.size,
                ok ? "" : " NOT SUPPORTED (magenta)");
    }
    if (!ok) {
        TRACE("gxm_vk: unsupported texture format %#x type %#x at %08x", tex_format(t), t[1] >> 29 << 29, t[2]);
        if (!e.im.img) { e.addr = d.addr; e.size = 0; e.uploaded_scene = V.scene_no; }
        return e.im.img ? e.im.view : dummy;
    }
    uint64_t th0 = perf() ? now_ns() : 0;
    uint64_t hash = fasthash(g_mem + d.addr, d.size);
    if (perf()) P.hash_ns += now_ns() - th0;
    if (e.im.img && hash != e.hash) P.changed++;
    if (e.im.img && hash == e.hash) { e.uploaded_scene = V.scene_no; e.addr = d.addr; e.size = d.size; return e.im.view; }
    VkDeviceSize off = stream_alloc(d.data.size(), 16);
    if (off == ~0ull) { ONCE("gxm_vk: stream buffer full (texture upload)"); return e.im.img ? e.im.view : dummy; }
    memcpy(V.stream.ptr + off, d.data.data(), d.data.size());
    if (e.im.img) V.trash.push_back(e.im);       /* earlier draws of this scene may still sample it */
    e.im = make_image(d.w, d.h, gamma ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_R8G8B8A8_UNORM,
                      VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_IMAGE_ASPECT_COLOR_BIT, d.levels, d.faces);
    e.hash = hash; e.addr = d.addr; e.size = d.size; e.uploaded_scene = V.scene_no;
    barrier(V.up_cb, e.im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, d.levels, d.faces);
    std::vector<VkBufferImageCopy> cs;
    for (uint32_t f = 0; f < d.faces; f++)
        for (uint32_t l = 0; l < d.levels; l++) {
            auto &p = d.parts[f * d.levels + l];
            VkBufferImageCopy c{}; c.bufferOffset = off + p.first; c.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, l, f, 1 };
            c.imageExtent = { p.second.first, p.second.second, 1 };
            cs.push_back(c);
        }
    vkCmdCopyBufferToImage(V.up_cb, V.stream.buf, e.im.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, (uint32_t)cs.size(), cs.data());
    barrier(V.up_cb, e.im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, d.levels, d.faces);
    V.tex_uploads++;
    TRACE("gxm_vk: texture %08x %ux%u fmt %#x type %#x uploaded (%u levels, %u faces)", d.addr, d.w, d.h, tex_format(t), t[1] >> 29 << 29, d.levels, d.faces);
    return e.im.view;
}

/* ------------------------------------------------------------------ shaders */
uint64_t gxp_hash(uint32_t gxp) { return fnv(g_mem + gxp, ld32(gxp + 8)); }

ShaderInfo *get_shader(uint32_t gxp, uint64_t gxp_h, const shader::Hints &hints, const std::vector<SceGxmVertexAttribute> *attrs, uint32_t tex_mask, const uint32_t (*tex)[4]) {
    const SceGxmProgram &prog = gxp_at(gxp);
    uint64_t key = gxp_h ^ ((uint64_t)hints.color_format * 0x9E3779B97F4A7C15ull);
    for (int i = 0; i < 16; i++) if (tex_mask & (1u << i)) key = (key ^ (tex_format(tex[i]) + 0x1000003u * (i + 1))) * 0x100000001b3ull;
    if (attrs) key = fnv(attrs->data(), attrs->size() * sizeof(SceGxmVertexAttribute), key);
    auto &slot = V.shaders[key];
    if (slot) return slot.get();
    auto si = std::make_unique<ShaderInfo>();
    char name[32]; snprintf(name, sizeof name, "%016llx", (unsigned long long)gxp_h);
    auto gen = shader::convert_gxp(prog, name, V.features, shader::Target::SpirVVulkan, hints);
    if (gen.spirv.empty()) { LOG("gxm_vk: shader %s failed to translate", name); slot = std::move(si); return slot.get(); }
    if (const char *fsp = getenv("NOVA_GXM_FS_SPV"); fsp && prog.is_fragment()) {   /* experiment: replace every fragment shader */
        if (FILE *f = fopen(fsp, "rb")) {
            std::vector<uint32_t> w(65536); w.resize(fread(w.data(), 4, w.size(), f)); fclose(f);
            if (!w.empty()) gen.spirv = std::move(w);
        }
    }
    if (const char *dir = getenv("NOVA_GXM_SPV")) {     /* the SPIR-V as used (with this draw's hints): <dir>/<gxp>_<key>.spv */
        char path[512]; snprintf(path, sizeof path, "%s/%s_%016llx.spv", dir, name, (unsigned long long)key);
        if (FILE *f = fopen(path, "wb")) { fwrite(gen.spirv.data(), 4, gen.spirv.size(), f); fclose(f); }
    }
    VkShaderModuleCreateInfo mi{ VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
    mi.codeSize = gen.spirv.size() * 4; mi.pCode = gen.spirv.data();
    VKCHECK(vkCreateShaderModule(V.dev, &mi, 0, &si->mod));
    shader::usse::get_uniform_buffer_sizes(prog, si->ub_sizes);
    uint32_t last = 0;
    for (size_t i = 0; i < si->ub_sizes.size(); i++) {
        if (si->ub_sizes[i]) { si->ub_offsets[i] = last; last += align_up(si->ub_sizes[i], 4); }
        else si->ub_offsets[i] = ~0u;
    }
    si->ub_total = last;
    si->textures = (uint32_t)gxp::get_textures_used(prog).to_ulong();
    if (!prog.is_fragment()) {
        shader::usse::get_attribute_informations(prog, si->attrs);
        if (si->attrs.empty() && prog.primary_reg_count && attrs)
            for (size_t i = 0; i < attrs->size(); i++)
                si->attrs.emplace((*attrs)[i].regIndex, shader::usse::AttributeInformation((uint16_t)i, SCE_GXM_PARAMETER_TYPE_F32, 1, false, false, false));
        si->index_used = prog.program_flags & SCE_GXM_PROGRAM_FLAG_INDEX_USED;
    }
    TRACE("gxm_vk: shader %s (%s) translated: %zu words", name, prog.is_fragment() ? "frag" : "vert", gen.spirv.size());
    slot = std::move(si);
    return slot.get();
}

/* ------------------------------------------------------------------ vertex input */
VkFormat attr_format(uint32_t fmt, uint32_t n, bool integer, bool sign) {
    static const VkFormat i8u[4] = { VK_FORMAT_R8_UINT, VK_FORMAT_R8G8_UINT, VK_FORMAT_R8G8B8_UINT, VK_FORMAT_R8G8B8A8_UINT };
    static const VkFormat i8s[4] = { VK_FORMAT_R8_SINT, VK_FORMAT_R8G8_SINT, VK_FORMAT_R8G8B8_SINT, VK_FORMAT_R8G8B8A8_SINT };
    static const VkFormat i16u[4] = { VK_FORMAT_R16_UINT, VK_FORMAT_R16G16_UINT, VK_FORMAT_R16G16B16_UINT, VK_FORMAT_R16G16B16A16_UINT };
    static const VkFormat i16s[4] = { VK_FORMAT_R16_SINT, VK_FORMAT_R16G16_SINT, VK_FORMAT_R16G16B16_SINT, VK_FORMAT_R16G16B16A16_SINT };
    static const VkFormat s8u[4] = { VK_FORMAT_R8_USCALED, VK_FORMAT_R8G8_USCALED, VK_FORMAT_R8G8B8_USCALED, VK_FORMAT_R8G8B8A8_USCALED };
    static const VkFormat s8s[4] = { VK_FORMAT_R8_SSCALED, VK_FORMAT_R8G8_SSCALED, VK_FORMAT_R8G8B8_SSCALED, VK_FORMAT_R8G8B8A8_SSCALED };
    static const VkFormat s16u[4] = { VK_FORMAT_R16_USCALED, VK_FORMAT_R16G16_USCALED, VK_FORMAT_R16G16B16_USCALED, VK_FORMAT_R16G16B16A16_USCALED };
    static const VkFormat s16s[4] = { VK_FORMAT_R16_SSCALED, VK_FORMAT_R16G16_SSCALED, VK_FORMAT_R16G16B16_SSCALED, VK_FORMAT_R16G16B16A16_SSCALED };
    static const VkFormat f[6][4] = {
        { VK_FORMAT_R8_UNORM, VK_FORMAT_R8G8_UNORM, VK_FORMAT_R8G8B8_UNORM, VK_FORMAT_R8G8B8A8_UNORM },
        { VK_FORMAT_R8_SNORM, VK_FORMAT_R8G8_SNORM, VK_FORMAT_R8G8B8_SNORM, VK_FORMAT_R8G8B8A8_SNORM },
        { VK_FORMAT_R16_UNORM, VK_FORMAT_R16G16_UNORM, VK_FORMAT_R16G16B16_UNORM, VK_FORMAT_R16G16B16A16_UNORM },
        { VK_FORMAT_R16_SNORM, VK_FORMAT_R16G16_SNORM, VK_FORMAT_R16G16B16_SNORM, VK_FORMAT_R16G16B16A16_SNORM },
        { VK_FORMAT_R16_SFLOAT, VK_FORMAT_R16G16_SFLOAT, VK_FORMAT_R16G16B16_SFLOAT, VK_FORMAT_R16G16B16A16_SFLOAT },
        { VK_FORMAT_R32_SFLOAT, VK_FORMAT_R32G32_SFLOAT, VK_FORMAT_R32G32B32_SFLOAT, VK_FORMAT_R32G32B32A32_SFLOAT } };
    static const VkFormat un[2][4] = {
        { VK_FORMAT_R32_UINT, VK_FORMAT_R32G32_UINT, VK_FORMAT_R32G32B32_UINT, VK_FORMAT_R32G32B32A32_UINT },
        { VK_FORMAT_R32_SINT, VK_FORMAT_R32G32_SINT, VK_FORMAT_R32G32B32_SINT, VK_FORMAT_R32G32B32A32_SINT } };
    if (n < 1) n = 1;
    if (n > 4) n = 4;
    switch (fmt) {
    case SCE_GXM_ATTRIBUTE_FORMAT_U8: return (integer ? i8u : s8u)[n - 1];
    case SCE_GXM_ATTRIBUTE_FORMAT_S8: return (integer ? i8s : s8s)[n - 1];
    case SCE_GXM_ATTRIBUTE_FORMAT_U16: return (integer ? i16u : s16u)[n - 1];
    case SCE_GXM_ATTRIBUTE_FORMAT_S16: return (integer ? i16s : s16s)[n - 1];
    case SCE_GXM_ATTRIBUTE_FORMAT_UNTYPED: return un[sign][n - 1];
    default: return fmt >= SCE_GXM_ATTRIBUTE_FORMAT_U8N && fmt <= SCE_GXM_ATTRIBUTE_FORMAT_F32 ? f[fmt - SCE_GXM_ATTRIBUTE_FORMAT_U8N][n - 1] : VK_FORMAT_R32_SFLOAT;
    }
}
uint32_t attr_comp_size(uint32_t fmt) {
    switch (fmt) {
    case SCE_GXM_ATTRIBUTE_FORMAT_U8: case SCE_GXM_ATTRIBUTE_FORMAT_S8: case SCE_GXM_ATTRIBUTE_FORMAT_U8N: case SCE_GXM_ATTRIBUTE_FORMAT_S8N: return 1;
    case SCE_GXM_ATTRIBUTE_FORMAT_U16: case SCE_GXM_ATTRIBUTE_FORMAT_S16: case SCE_GXM_ATTRIBUTE_FORMAT_U16N: case SCE_GXM_ATTRIBUTE_FORMAT_S16N:
    case SCE_GXM_ATTRIBUTE_FORMAT_F16: return 2;
    default: return 4;
    }
}

/* ------------------------------------------------------------------ pipelines */
VkCompareOp cmp(uint32_t f) { return (VkCompareOp)(f & 7); }
VkStencilOp sop(uint32_t o) { return (VkStencilOp)(o & 7); }
VkBlendFactor bfac(uint32_t f) {
    static const VkBlendFactor t[12] = { VK_BLEND_FACTOR_ZERO, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_SRC_COLOR, VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR,
        VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, VK_BLEND_FACTOR_DST_COLOR, VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR,
        VK_BLEND_FACTOR_DST_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA, VK_BLEND_FACTOR_SRC_ALPHA_SATURATE, VK_BLEND_FACTOR_ONE };
    return f < 12 ? t[f] : VK_BLEND_FACTOR_ONE;
}
VkBlendOp bop(uint32_t f) {
    switch (f) { case SCE_GXM_BLEND_FUNC_SUBTRACT: return VK_BLEND_OP_SUBTRACT; case SCE_GXM_BLEND_FUNC_REVERSE_SUBTRACT: return VK_BLEND_OP_REVERSE_SUBTRACT;
    case SCE_GXM_BLEND_FUNC_MIN: return VK_BLEND_OP_MIN; case SCE_GXM_BLEND_FUNC_MAX: return VK_BLEND_OP_MAX; default: return VK_BLEND_OP_ADD; }
}

VkPipeline get_pipeline(const PipeKey &k) {
    uint64_t h = fnv(&k, sizeof k);
    auto it = V.pipes.find(h);
    if (it != V.pipes.end() && !memcmp(&V.pipe_list[it->second].first, &k, sizeof k)) return V.pipe_list[it->second].second;
    VkPipelineShaderStageCreateInfo st[2] = { { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO }, { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO } };
    st[0].stage = VK_SHADER_STAGE_VERTEX_BIT; st[0].module = k.vs; st[0].pName = "main_vs";
    st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT; st[1].module = k.fs; st[1].pName = "main_fs";
    VkVertexInputBindingDescription bd[16]; VkVertexInputAttributeDescription ad[32];
    for (uint32_t i = 0; i < k.nbind; i++) bd[i] = { k.bind[i].binding, k.bind[i].stride, (VkVertexInputRate)k.bind[i].rate };
    for (uint32_t i = 0; i < k.nattr; i++) ad[i] = { k.attr[i].location, k.attr[i].binding, (VkFormat)k.attr[i].format, k.attr[i].offset };
    VkPipelineVertexInputStateCreateInfo vi{ VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    vi.vertexBindingDescriptionCount = k.nbind; vi.pVertexBindingDescriptions = bd;
    vi.vertexAttributeDescriptionCount = k.nattr; vi.pVertexAttributeDescriptions = ad;
    VkPipelineInputAssemblyStateCreateInfo ia{ VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
    ia.topology = (VkPrimitiveTopology)k.topology;
    VkPipelineViewportStateCreateInfo vp{ VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
    vp.viewportCount = vp.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs{ VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
    rs.polygonMode = VK_POLYGON_MODE_FILL; rs.lineWidth = 1;
    rs.cullMode = k.cull == SCE_GXM_CULL_CW ? VK_CULL_MODE_FRONT_BIT : k.cull == SCE_GXM_CULL_CCW ? VK_CULL_MODE_BACK_BIT : VK_CULL_MODE_NONE;
    rs.frontFace = VK_FRONT_FACE_CLOCKWISE;
    rs.depthBiasEnable = k.depth_bias;
    VkPipelineMultisampleStateCreateInfo ms{ VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineDepthStencilStateCreateInfo ds{ VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO };
    ds.depthTestEnable = k.depth_test; ds.depthWriteEnable = k.depth_write; ds.depthCompareOp = cmp(k.depth_func);
    ds.stencilTestEnable = k.stencil_test;
    for (int s = 0; s < 2; s++) {
        VkStencilOpState &o = s ? ds.back : ds.front;
        o.compareOp = cmp(k.sfunc[s]); o.failOp = sop(k.sfail[s]); o.depthFailOp = sop(k.zfail[s]); o.passOp = sop(k.zpass[s]);
        o.compareMask = o.writeMask = 0xFF;
    }
    VkPipelineColorBlendAttachmentState ba{};
    ba.colorWriteMask = k.color_write;
    if (k.has_blend) {
        uint32_t cf = k.blend[1] & 15, af = k.blend[1] >> 4;
        if (cf || af) {
            ba.blendEnable = VK_TRUE;
            ba.colorBlendOp = bop(cf); ba.alphaBlendOp = bop(af);
            ba.srcColorBlendFactor = bfac(k.blend[2] & 15); ba.dstColorBlendFactor = bfac(k.blend[2] >> 4);
            ba.srcAlphaBlendFactor = bfac(k.blend[3] & 15); ba.dstAlphaBlendFactor = bfac(k.blend[3] >> 4);
        }
    }
    VkPipelineColorBlendStateCreateInfo cb{ VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
    cb.attachmentCount = 1; cb.pAttachments = &ba;
    VkDynamicState dyn[] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK,
                             VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_STENCIL_REFERENCE, VK_DYNAMIC_STATE_DEPTH_BIAS };
    VkPipelineDynamicStateCreateInfo dy{ VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
    dy.dynamicStateCount = 6; dy.pDynamicStates = dyn;
    VkGraphicsPipelineCreateInfo gp{ VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
    gp.stageCount = 2; gp.pStages = st; gp.pVertexInputState = &vi; gp.pInputAssemblyState = &ia; gp.pViewportState = &vp;
    gp.pRasterizationState = &rs; gp.pMultisampleState = &ms; gp.pDepthStencilState = &ds; gp.pColorBlendState = &cb;
    gp.pDynamicState = &dy; gp.layout = V.layout; gp.renderPass = k.rp;
    VkPipeline p = 0;
    VkResult r = vkCreateGraphicsPipelines(V.dev, V.pcache, 1, &gp, 0, &p);
    if (r != VK_SUCCESS) { LOG("gxm_vk: pipeline creation failed (%d)", r); p = 0; }
    V.pipe_list.emplace_back(k, p);
    V.pipes[h] = V.pipe_list.size() - 1;
    TRACE("gxm_vk: pipeline #%zu created", V.pipe_list.size());
    return p;
}

/* ------------------------------------------------------------------ scenes */
void begin_cmd(VkCommandBuffer cb) {
    VkCommandBufferBeginInfo bb{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    bb.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VKCHECK(vkBeginCommandBuffer(cb, &bb));
}

void scene_begin(const GxmScene *s) {
    PerfScope ps_(&P.begin);
    V.sc = *s;
    V.scene_no++;
    {   /* the next slot of the ring: retire it if its scene is still in flight */
        std::lock_guard<std::mutex> g(ret_m);
        while (V.slots[V.cur].pending) retire_front(true);
    }
    Slot &sl = V.slots[V.cur];
    V.up_cb = sl.up_cb; V.cb = sl.cb; V.fence = sl.fence; V.dpool = sl.dpool; V.stream = sl.stream; V.readback = sl.readback;
    V.stream_off = 0;
    VKCHECK(vkResetDescriptorPool(V.dev, V.dpool, 0));
    V.has_color = s->color_data && s->color[1] && s->color[2];
    uint32_t w = s->color[1], h = s->color[2];
    if (!V.has_color) {
        uint32_t *rt = (uint32_t *)gxm_handle_get(s->render_target, GH_RENDER_TARGET);
        w = rt ? (rt[1] & 0xFFFF) : 960; h = rt ? (rt[1] >> 16) : 544;
        if (!w || !h) { w = 960; h = 544; }
    }
    V.w = w; V.h = h;
    V.mx = V.my = 1;
    if (const uint32_t *rt = (const uint32_t *)gxm_handle_get(s->render_target, GH_RENDER_TARGET)) {
        uint32_t rw = rt[1] & 0xFFFF, rh = rt[1] >> 16, ms = rt[2] >> 16;
        bool downscale = V.has_color && s->color_surface && ld32(s->color_surface + 8) == 1;   /* SCALE_MSAA_DOWNSCALE */
        static const bool on = !(getenv("NOVA_GXM_MSAA") && *getenv("NOVA_GXM_MSAA") == '0');   /* 0: the old mapping (A/B) */
        if (on && ms && !downscale && rw && rh && w % rw == 0 && h % rh == 0) {
            V.mx = std::clamp(w / rw, 1u, 2u); V.my = std::clamp(h / rh, 1u, 2u);
            if ((V.mx > 1 || V.my > 1) && first_time(0x3500000000ull ^ ((uint64_t)rw << 16 | rh) ^ ((uint64_t)w << 40)))
                LOG("gxm_vk: %ux%u render target with %uX MSAA over a %ux%u surface: samples stored as pixels (%ux%u per pixel)",
                    rw, rh, ms == 2 ? 4 : 2, w, h, V.mx, V.my);
        }
    }
    const uint32_t S = V.S = scale_for(w, h), sw = w * S, sh = h * S;
    const uint32_t lvl = std::countr_zero(S);          /* mip level of the native size */
    VkFormat cf = color_format(V.has_color ? s->color[0] : SCE_GXM_COLOR_FORMAT_U8U8U8U8_ABGR, &V.color_bpp);
    V.rp_compat = render_pass(cf);
    uint64_t ck = (uint64_t)w | (uint64_t)h << 16 | (uint64_t)S << 32;
    V.color_type = V.has_color && s->color_surface ? ld32(s->color_surface + 4) : 0;
    if (V.surf_cache < 0) { const char *e = getenv("NOVA_GXM_SURFCACHE"); V.surf_cache = !(e && *e == '0'); }
    Image *cip;
    V.surf = nullptr;
    if (V.has_color) {                  /* the surface's own image (surface cache) */
        uint32_t stride = s->color[3] ? s->color[3] : w;
        uint32_t key[7] = { s->color_data, w, h, (uint32_t)cf, V.color_type, stride, S };   /* S: a scale switch makes a new image */
        Surf *sfp;
        { std::lock_guard<std::mutex> lk(qm); sfp = &V.surfs[fnv(key, sizeof key)]; }
        Surf &sf = *sfp;
        if (!sf.im.img) {
            /* Mutable only between the format and its sRGB twin (the gamma views of surface_view), declared in a format list:
             * MoltenVK then leaves out Metal's pixel-format-view usage, which would turn off the GPU's lossless compression
             * of the surface (end-of-scene blits and readback ~1 ms per frame slower at 4x, RESEARCH.md §41). */
            VkFormat twin = srgb_twin(cf);
            VkFormat fl[2] = { cf, twin };
            VkImageFormatListCreateInfo fli{ VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO };
            fli.viewFormatCount = 2; fli.pViewFormats = fl;
            const bool mut = surf_mutable() && twin != VK_FORMAT_UNDEFINED;
            Image im = make_image(sw, sh, cf, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                                  VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_ASPECT_COLOR_BIT, lvl + 1, 1, mut ? VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT : 0,
                                  mut ? &fli : nullptr);
            sf.mutable_ = mut;
            sf.att = im.view;
            if (lvl) {                  /* the attachment is level 0 alone */
                VkImageViewCreateInfo vi{ VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
                vi.image = im.img; vi.viewType = VK_IMAGE_VIEW_TYPE_2D; vi.format = cf;
                vi.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
                VKCHECK(vkCreateImageView(V.dev, &vi, 0, &sf.att));
            }
            sf.scale = S; sf.levels = lvl + 1;
            { std::lock_guard<std::mutex> lk(qm); sf.im = im; }
            sf.addr = s->color_data; sf.w = w; sf.h = h; sf.stride = stride; sf.type = V.color_type; sf.bpp = V.color_bpp;
            sf.size = V.color_type == 0x08000000u ? std::bit_ceil(w) * std::bit_ceil(h) * V.color_bpp : stride * V.color_bpp * h;
            if (dbg() || (S > 1 && first_time(0x5C000000000ull ^ fnv(key, sizeof key))))
                LOG("gxm_vk: surface cache: new %08x %ux%u (x%u) fmt %d type %#x stride %u (%zu surfaces)", sf.addr, w, h, S, (int)cf, sf.type, stride, V.surfs.size());
        }
        V.surf = &sf; cip = &sf.im;
    } else {                            /* no colour surface: a scratch image per size */
        Image &ci = V.colors[{ ck, (uint64_t)cf }];
        if (!ci.img) ci = make_image(sw, sh, cf, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
        cip = &ci;
    }
    Image &ci = *cip;
    /* Depth/stencil: one GPU image per guest depth surface (keyed by its depth and stencil addresses and the size), kept
     * across scenes and always stored, so a scene whose surface has force-load set starts from the previous scene's
     * depth and stencil instead of the background values (NOVA_GXM_DEPTH_LOAD=0: always cleared, the old behaviour).
     * Guest memory is not written: nothing in this game reads depth from the CPU or as a texture (not seen so far). */
    const bool depth_load_on = gxm_vk_get_option(GXM_OPT_DEPTH_LOAD);   /* settings menu: from the next scene on */
    uint64_t dk = ck;
    bool force_load = false;
    if (s->depth_surface) {
        uint32_t ctl = ld32(s->depth_surface + 16);
        force_load = (ctl >> 30) & 1;
        if (depth_load_on) dk = fnv(&s->depth_data, 8, ck) | 1ull << 63;
    }
    Image &di = V.depths[dk];
    if (!di.img) di = make_image(sw, sh, V.depth_fmt, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT);
    bool load = depth_load_on && force_load && V.depth_stored.count(dk);
    if (force_load && !load) ONCE("gxm_vk: depth force-load of a surface never rendered or stored (or NOVA_GXM_DEPTH_LOAD=0): cleared to the background values");
    /* Depth is stored for every scene (default), so any force-load finds the previous scene's depth. With
     * NOVA_GXM_DEPTH_STORE=0 it is stored only for surfaces some scene has force-loaded; the first force-load of a
     * surface then finds nothing and clears. Storing always costs nothing measurable at 4x on the M1 (RESEARCH.md §42). */
    if (depth_load_on && force_load && !V.depth_wanted.count(dk)) {
        V.depth_wanted[dk] = true;
        if (g_trace) LOG("gxm_vk: depth surface %08x force-loaded: its depth is stored from now on", s->depth_data);
    }
    static const bool store_all = !(getenv("NOVA_GXM_DEPTH_STORE") && *getenv("NOVA_GXM_DEPTH_STORE") == '0');
    const bool store = depth_load_on && (store_all || V.depth_wanted.count(dk));
    if (store) V.depth_stored[dk] = V.scene_no; else V.depth_stored.erase(dk);
    V.rp = render_pass(cf, load, store);
    V.color = &ci; V.depth = &di;
    VkImageView fbv[2] = { V.surf ? V.surf->att : ci.view, di.view };
    uint64_t fk = fnv(fbv, sizeof fbv, (uint64_t)V.rp_compat);
    VkFramebuffer &fb = V.fbs[fk];
    if (!fb) {
        VkFramebufferCreateInfo fc{ VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO };
        fc.renderPass = V.rp_compat; fc.attachmentCount = 2; fc.pAttachments = fbv; fc.width = sw; fc.height = sh; fc.layers = 1;
        VKCHECK(vkCreateFramebuffer(V.dev, &fc, 0, &fb));
    }
    uint32_t dfmt = s->depth_format & ~0x00011000u;    /* format | type (TILED = 0x11000) */
    V.has_stencil = s->depth_surface && (dfmt == SCE_GXM_DEPTH_STENCIL_FORMAT_S8 || dfmt == SCE_GXM_DEPTH_STENCIL_FORMAT_DF32_S8 ||
                                         dfmt == SCE_GXM_DEPTH_STENCIL_FORMAT_S8D24 || dfmt == SCE_GXM_DEPTH_STENCIL_FORMAT_DF32M_S8);

    begin_cmd(V.up_cb);
    begin_cmd(V.cb);
    if (V.tsq) {
        vkCmdResetQueryPool(V.up_cb, V.tsq, 3 * V.cur, 3);
        vkCmdWriteTimestamp(V.up_cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, V.tsq, 3 * V.cur);
    }
    /* guest colour surface -> image, unless the cached image is already the surface's latest contents */
    bool reuse = false;
    if (Surf *sf = V.surf) {
        uint64_t xnow = 0;
        bool xfer = xfer_overlaps(sf->addr, sf->size, sf->xfer_seen, &xnow);
        reuse = V.surf_cache && sf->valid && !xfer;
        sf->xfer_seen = xnow;
        std::lock_guard<std::mutex> lk(qm);
        for (auto &kv : V.surfs) {      /* this scene overwrites any other surface over the same memory */
            Surf &o = kv.second;
            if (&o != sf && o.valid && o.addr < sf->addr + sf->size && sf->addr < o.addr + o.size) o.valid = o.ready = false;
        }
        if (!reuse) sf->ready = false;
        sf->valid = true; sf->scene = V.scene_no;
    }
    if (V.color_type == 0x04000000u) ONCE("gxm_vk: tiled colour surfaces are not supported yet (drawn as linear)");
    if (reuse) {
        barrier(V.up_cb, ci.img, VK_IMAGE_ASPECT_COLOR_BIT, V.surf->layout, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        if (perf()) P.uploads_skipped++;
    } else {
    barrier_lv(V.up_cb, ci.img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, V.surf ? V.surf->levels : 1);
    if (V.has_color) {
        PerfScope pu_(&P.upload);
        if (V.surf) sync_range(V.surf->addr, V.surf->size);   /* an earlier scene's write-back over it lands first */
        const uint32_t bpp = V.color_bpp;
        VkDeviceSize off = stream_alloc((VkDeviceSize)w * h * bpp, 16);
        uint32_t stride = s->color[3] ? s->color[3] : w;
        if (V.color_type == 0x08000000u) {      /* swizzled surface (the game's U8 shadow map): unswizzle */
            uint32_t pw = std::bit_ceil(w), ph = std::bit_ceil(h);
            std::vector<uint8_t> tmp((size_t)pw * ph * bpp);
            unswizzle(tmp.data(), g_mem + s->color_data, pw, ph, bpp);
            for (uint32_t y = 0; y < h; y++) memcpy(V.stream.ptr + off + (size_t)y * w * bpp, &tmp[(size_t)y * pw * bpp], (size_t)w * bpp);
        } else
        for (uint32_t y = 0; y < h; y++) memcpy(V.stream.ptr + off + (size_t)y * w * bpp, g_mem + s->color_data + (size_t)y * stride * bpp, (size_t)w * bpp);
        /* scaled: guest memory goes to the native-size level, replicated up to level 0 (each pixel becomes SxS) */
        VkBufferImageCopy c{}; c.bufferOffset = off; c.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, lvl, 0, 1 }; c.imageExtent = { w, h, 1 };
        vkCmdCopyBufferToImage(V.up_cb, V.stream.buf, ci.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
        if (lvl) {
            barrier_lv(V.up_cb, ci.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, lvl, 1);
            blit_level(V.up_cb, ci.img, sw, sh, lvl, 0, VK_FILTER_NEAREST);
            for (uint32_t l = 1; l < lvl; l++) blit_level(V.up_cb, ci.img, sw, sh, lvl, l, VK_FILTER_NEAREST);
            barrier_lv(V.up_cb, ci.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 1, lvl - 1);
            barrier_lv(V.up_cb, ci.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, lvl, 1);
        }
    } else {
        VkClearColorValue z{}; VkImageSubresourceRange rr = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        vkCmdClearColorImage(V.up_cb, ci.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &z, 1, &rr);
    }
    barrier(V.up_cb, ci.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    }

    float bg_depth = 1.0f;
    if (s->depth_surface) {
        uint32_t ctl = ld32(s->depth_surface + 16);
        memcpy(&bg_depth, g_mem + s->depth_surface + 12, 4);
        if (ctl & (1u << 30)) V.force_load_scenes++;
        if (ctl & (1u << 31)) V.force_store_scenes++;
        if ((ctl >> 30) && first_time(0xD0000000000ull | s->depth_surface))
            LOG("gxm_vk: depth surface %08x fmt %#x data %08x stencil %08x stride %u force load %u store %u (colour %08x %ux%u)",
                s->depth_surface, s->depth_format, s->depth_data, s->stencil_data, ctl & 0x3FFFFFFF, ctl >> 30 & 1, ctl >> 31,
                s->color_data, w, h);
        if (!(bg_depth >= 0.0f && bg_depth <= 1.0f)) bg_depth = 1.0f;
    }
    VkClearValue cv[2] = {};
    cv[1].depthStencil = { bg_depth, 0 };
    VkRenderPassBeginInfo rb{ VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
    rb.renderPass = V.rp; rb.framebuffer = fb; rb.renderArea = { { 0, 0 }, { sw, sh } };
    rb.clearValueCount = 2; rb.pClearValues = cv;
    vkCmdBeginRenderPass(V.cb, &rb, VK_SUBPASS_CONTENTS_INLINE);
    V.in_scene = true;
    if (dbg()) LOG("gxm_vk: scene %llu: colour %08x %ux%u (x%u) fmt %#x type %#x stride %u, depth %08x fmt %#x, bg depth %g, depth %s",
                     (unsigned long long)V.scene_no, s->color_data, w, h, S, s->color[0], V.color_type, s->color[3], s->depth_surface, s->depth_format,
                     bg_depth, load ? "loaded" : "cleared");
    if (dbg()) {
        uint32_t *rt = (uint32_t *)gxm_handle_get(s->render_target, GH_RENDER_TARGET);
        LOG("gxm_vk:  rt %ux%u scenes %u msaa %u, colour scale mode %u, valid region %d,%d-%d,%d, flags %#x",
            rt ? rt[1] & 0xFFFF : 0, rt ? rt[1] >> 16 : 0, rt ? rt[2] & 0xFFFF : 0, rt ? rt[2] >> 16 : 0,
            s->color_surface ? ld32(s->color_surface + 8) : 0,
            s->valid_region ? (int)ld32(s->valid_region) : -1, s->valid_region ? (int)ld32(s->valid_region + 4) : -1,
            s->valid_region ? (int)ld32(s->valid_region + 8) : -1, s->valid_region ? (int)ld32(s->valid_region + 12) : -1, s->flags);
    }
}

void scene_end() {
    vkCmdEndRenderPass(V.cb);
    if (V.tsq) vkCmdWriteTimestamp(V.cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, V.tsq, 3 * V.cur + 1);   /* NOVA_PERF: draws done */
    const uint32_t bpp = V.color_bpp, lvl = V.surf ? V.surf->levels - 1 : 0;
    if (lvl) {                          /* scaled: box-filter level 0 down to the native size, one 2:1 step per level */
        const uint32_t sw = V.w * V.S, sh = V.h * V.S;
        for (uint32_t l = 1; l <= lvl; l++) {
            barrier_lv(V.cb, V.color->img, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, l, 1);
            /* the U8 shadow map holds depth-like values: point-sample it */
            blit_level(V.cb, V.color->img, sw, sh, l - 1, l, bpp == 1 ? VK_FILTER_NEAREST : VK_FILTER_LINEAR);
            barrier_lv(V.cb, V.color->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, l, 1);
        }
    }
    VkBufferImageCopy c{}; c.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, lvl, 0, 1 }; c.imageExtent = { V.w, V.h, 1 };
    bool rb = V.has_color && (VkDeviceSize)V.w * V.h * bpp <= V.readback.size;
    if (rb) {
        vkCmdCopyImageToBuffer(V.cb, V.color->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, V.readback.buf, 1, &c);
        if (lvl && dumping() && bpp == 4 && (VkDeviceSize)V.w * V.h * 4 * (1 + V.S * V.S) <= V.readback.size) {
            VkBufferImageCopy c0{}; c0.bufferOffset = (VkDeviceSize)V.w * V.h * 4;   /* NOVA_GXM_VB: the scaled image too */
            c0.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }; c0.imageExtent = { V.w * V.S, V.h * V.S, 1 };
            vkCmdCopyImageToBuffer(V.cb, V.color->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, V.readback.buf, 1, &c0);
        }
        VkMemoryBarrier mb{ VK_STRUCTURE_TYPE_MEMORY_BARRIER }; mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT; mb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        vkCmdPipelineBarrier(V.cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, 0, 0, 0);
    }
    if (V.surf) {                       /* cached surfaces wait in SHADER_READ_ONLY: later scenes may sample them */
        barrier_lv(V.cb, V.color->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0, lvl + 1);
        V.surf->layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    }
    /* uploads recorded during the scene must complete before the draws */
    VkMemoryBarrier mb{ VK_STRUCTURE_TYPE_MEMORY_BARRIER }; mb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT; mb.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT;
    vkCmdPipelineBarrier(V.up_cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0, 0, 0, 0);
    if (V.tsq) {
        vkCmdWriteTimestamp(V.cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, V.tsq, 3 * V.cur + 2);
        Slot &t = V.slots[V.cur]; t.ts = true; t.ts_w = V.w; t.ts_h = V.h; t.ts_S = V.S; t.ts_addr = V.sc.color_data;
    }
    VKCHECK(vkEndCommandBuffer(V.up_cb));
    VKCHECK(vkEndCommandBuffer(V.cb));
    VkCommandBuffer cbs[2] = { V.up_cb, V.cb };
    VkSubmitInfo si{ VK_STRUCTURE_TYPE_SUBMIT_INFO }; si.commandBufferCount = 2; si.pCommandBuffers = cbs;
    Slot &sl = V.slots[V.cur];
    WriteBack &wb = sl.wb;
    wb = WriteBack{};
    if (rb) {
        wb.rb = true; wb.addr = V.sc.color_data; wb.w = V.w; wb.h = V.h; wb.bpp = bpp; wb.type = V.color_type; wb.S = V.S;
        wb.stride = V.sc.color[3] ? V.sc.color[3] : V.w; wb.fmt = V.sc.color[0]; wb.scene = V.scene_no;
        wb.size = V.color_type == 0x08000000u ? std::bit_ceil(V.w) * std::bit_ceil(V.h) * bpp : wb.stride * bpp * V.h;
        wb.dump = dumping(); wb.vb = display_vblank_count();
        wb.dump_scaled = lvl && wb.dump && bpp == 4 && (VkDeviceSize)V.w * V.h * 4 * (1 + V.S * V.S) <= V.readback.size;
    }
    sl.trash.swap(V.trash);             /* textures replaced during this scene: destroyed when it completes */
    {
        PerfScope pw_(&P.submit);
        std::lock_guard<std::mutex> lk(qm);
        VKCHECK(vkQueueSubmit(V.q, 1, &si, sl.fence));
        if (V.surf) V.surf->ready = V.surf->valid;   /* the presenter's copy is queued after this scene */
    }
    {
        std::lock_guard<std::mutex> lk(rm);
        sl.pending = true; sl.seq = ++V.submitted;
        inflight.push_back(V.cur);
    }
    V.cur = (V.cur + 1) % V.nslots;
    if (V.nslots == 1) retire_through(sl.seq, true);   /* synchronous: written back before EndScene returns */
    V.in_scene = false;
    if (g_trace && (V.scene_no & (V.scene_no - 1)) == 0)
        LOG("gxm_vk: scene %llu: %llu draws, %llu skipped (%llu mask), %zu shaders, %zu pipelines, %zu textures (%llu uploads), "
            "depth force-load %llu / force-store %llu scenes",
            (unsigned long long)V.scene_no, (unsigned long long)V.draws, (unsigned long long)V.skipped, (unsigned long long)V.mask_draws,
            V.shaders.size(), V.pipe_list.size(), V.textures.size(), (unsigned long long)V.tex_uploads,
            (unsigned long long)V.force_load_scenes, (unsigned long long)V.force_store_scenes);
}

/* ------------------------------------------------------------------ draws */
bool skip(const char *why) {
    V.skipped++;
    TRACE("gxm_vk: draw skipped: %s", why);
    return false;
}

/* copies a guest uniform-buffer set into the stream: returns the stream offset (or ~0) */
VkDeviceSize upload_uniforms(const ShaderInfo *si, uint32_t def, const uint32_t *ub, VkDeviceSize *size) {
    *size = std::max<VkDeviceSize>(16, (VkDeviceSize)si->ub_total * 4);
    VkDeviceSize off = stream_alloc(*size, std::max<VkDeviceSize>(V.props.limits.minStorageBufferOffsetAlignment, 16));
    if (off == ~0ull) return off;
    memset(V.stream.ptr + off, 0, *size);
    for (size_t i = 0; i < si->ub_sizes.size(); i++) {
        if (!si->ub_sizes[i]) continue;
        uint32_t src = i == 0 ? def : ub[i - 1];
        if (!src) continue;
        uint32_t bytes = si->ub_sizes[i] * 4;   /* guest memory is one flat mapping: over-reads are harmless */
        memcpy(V.stream.ptr + off + (size_t)si->ub_offsets[i] * 4, g_mem + src, bytes);
    }
    return off;
}

bool draw(const GxmState *st, uint32_t prim, uint32_t itype, uint32_t indices, uint32_t count, uint32_t instances) {
    auto *vp = (GxmVertexProgram *)gxm_handle_get(st->vprog, GH_VPROG);
    auto *fp = (GxmFragmentProgram *)gxm_handle_get(st->fprog, GH_FPROG);
    if (!vp || !vp->gxp) return skip("no vertex program");
    if (!fp) return skip("no fragment program");
    if (fp->mask_update) {
        V.mask_draws++;
        if (V.mask_draws == 1 || dbg()) LOG("gxm_vk: mask update draw skipped (#%llu, scene %llu, prim %#x n %u)", (unsigned long long)V.mask_draws,
                                         (unsigned long long)V.scene_no, prim, count);
        return skip("mask update program");
    }
    if (!count || !indices) return skip("empty");
    if (instances == 0) instances = 1;

    /* shaders */
    std::vector<SceGxmVertexAttribute> attrs(vp->nattr);
    for (uint32_t i = 0; i < vp->nattr; i++) {
        attrs[i].streamIndex = vp->attr[i].stream; attrs[i].offset = vp->attr[i].offset;
        attrs[i].format = (SceGxmAttributeFormat)vp->attr[i].format; attrs[i].componentCount = vp->attr[i].comps; attrs[i].regIndex = vp->attr[i].reg;
    }
    shader::Hints hints{};
    hints.attributes = &attrs;
    hints.color_format = (SceGxmColorFormat)(V.has_color ? V.sc.color[0] : SCE_GXM_COLOR_FORMAT_U8U8U8U8_ABGR);
    for (int i = 0; i < 16; i++) { hints.vertex_textures[i] = tex_format(st->vtex[i]); hints.fragment_textures[i] = tex_format(st->ftex[i]); }
    uint64_t vh = gxp_hash(vp->gxp);
    uint32_t vmask = (uint32_t)gxp::get_textures_used(gxp_at(vp->gxp)).to_ulong();
    ShaderInfo *vs = get_shader(vp->gxp, vh, hints, &attrs, vmask, st->vtex);
    ShaderInfo *fs = nullptr;
    if (fp->gxp) {
        uint32_t fmask = (uint32_t)gxp::get_textures_used(gxp_at(fp->gxp)).to_ulong();
        fs = get_shader(fp->gxp, gxp_hash(fp->gxp), hints, nullptr, fmask, st->ftex);
    }
    if (!vs->mod) return skip("vertex shader failed");
    if (!fs || !fs->mod) return skip("fragment shader missing or failed");

    PipeKey k; memset(&k, 0, sizeof k);
    k.vs = vs->mod; k.fs = fs->mod; k.rp = V.rp_compat;

    /* indices: read, expand fans, find the vertex range */
    bool u32 = itype == SCE_GXM_INDEX_FORMAT_U32;
    std::vector<uint32_t> idx(count);
    for (uint32_t i = 0; i < count; i++) idx[i] = u32 ? ld32(indices + 4 * i) : (uint32_t)(g_mem[indices + 2 * i] | g_mem[indices + 2 * i + 1] << 8);
    switch (prim) {
    case SCE_GXM_PRIMITIVE_TRIANGLES: case SCE_GXM_PRIMITIVE_TRIANGLE_EDGES: k.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; break;
    case SCE_GXM_PRIMITIVE_LINES: k.topology = VK_PRIMITIVE_TOPOLOGY_LINE_LIST; break;
    case SCE_GXM_PRIMITIVE_POINTS: k.topology = VK_PRIMITIVE_TOPOLOGY_POINT_LIST; break;
    case SCE_GXM_PRIMITIVE_TRIANGLE_STRIP: k.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP; break;
    case SCE_GXM_PRIMITIVE_TRIANGLE_FAN: {
        k.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        std::vector<uint32_t> l;
        for (uint32_t i = 2; i < count; i++) { l.push_back(idx[0]); l.push_back(idx[i - 1]); l.push_back(idx[i]); }
        idx.swap(l); count = (uint32_t)idx.size();
        if (!count) return skip("degenerate fan");
        break;
    }
    default: return skip("unknown primitive");
    }
    uint32_t mn = UINT32_MAX, mx = 0;
    for (uint32_t v : idx) { mn = std::min(mn, v); mx = std::max(mx, v); }
    if (vs->index_used || instances > 1) mn = 0;
    if (mx - mn > (1u << 22)) return skip("vertex range too large");
    uint32_t nvert = mx - mn + 1;

    /* vertex streams, repacked: every fetched attribute in its own 4-aligned slot */
    struct Slot { uint32_t src_off, size, dst_off; };
    std::vector<Slot> slots[16];
    uint32_t stride_out[16] = {};
    uint32_t used = 0;
    for (auto &a : attrs) {
        auto it = vs->attrs.find(a.regIndex);
        if (it == vs->attrs.end() || a.streamIndex >= 16) continue;
        const auto &info = it->second;
        uint32_t fmt = a.format, n = a.componentCount;
        bool integer = info.is_integer, sign = info.is_signed;
        uint32_t arr = 1, elem = 0;
        if (info.regformat) {
            n = info.component_count;
            switch (info.gxm_type) {
            case SCE_GXM_PARAMETER_TYPE_U8: case SCE_GXM_PARAMETER_TYPE_S8: case SCE_GXM_PARAMETER_TYPE_C10: fmt = SCE_GXM_ATTRIBUTE_FORMAT_U8; break;
            case SCE_GXM_PARAMETER_TYPE_U16: case SCE_GXM_PARAMETER_TYPE_S16: case SCE_GXM_PARAMETER_TYPE_F16: fmt = SCE_GXM_ATTRIBUTE_FORMAT_U16; break;
            default: fmt = SCE_GXM_ATTRIBUTE_FORMAT_UNTYPED; break;
            }
            if (info.gxm_type == SCE_GXM_PARAMETER_TYPE_C10) n = (n * 10 + 7) / 8;
            if (n > 4) { arr = (n + 3) / 4; elem = 4 * attr_comp_size(fmt); n = 4; }
            integer = true; sign = false;
        } else if (!V.features.support_scaled_attribute_formats) integer = true;
        if (n < 1) n = 1;
        if (n > 4) n = 4;
        uint32_t csz = attr_comp_size(fmt);
        uint32_t src_size = arr > 1 ? elem : csz * n;     /* bytes per element read from the guest stream */
        VkFormat vf = attr_format(fmt, n, integer, sign);
        uint32_t fetch_n = n;
        if (n == 3 && (uint32_t)vf < 64 && !V.rgb_attr_ok[vf]) { fetch_n = 4; vf = attr_format(fmt, 4, integer, sign); }
        uint32_t s = a.streamIndex;
        for (uint32_t e = 0; e < arr; e++) {
            uint32_t slot_size = align_up(std::max(src_size, csz * fetch_n), 4);
            Slot sl = { (uint32_t)a.offset + e * elem, src_size, stride_out[s] };
            slots[s].push_back(sl);
            if (k.nattr < 32) k.attr[k.nattr++] = { (uint32_t)info.location + e, s, (uint32_t)vf, stride_out[s] };
            stride_out[s] += slot_size;
        }
        used |= 1u << s;
    }
    VkBuffer vbufs[16]; VkDeviceSize voffs[16]; uint32_t first_bind = 0, nb = 0;
    (void)first_bind;
    for (uint32_t s = 0; s < 16; s++) {
        if (!(used & (1u << s))) continue;
        bool inst = vp->stream[s].index_source & 2;
        uint32_t n = inst ? instances : nvert, first = inst ? 0 : mn;
        uint32_t src_stride = vp->stream[s].stride, base = st->vstream[s];
        VkDeviceSize off = stream_alloc((VkDeviceSize)n * stride_out[s], 16);
        if (off == ~0ull) return skip("stream buffer full");
        uint8_t *dst = V.stream.ptr + off;
        if (!base) memset(dst, 0, (size_t)n * stride_out[s]);
        else
            for (uint32_t v = 0; v < n; v++) {
                const uint8_t *src = g_mem + base + (size_t)(first + v) * src_stride;
                uint8_t *d = dst + (size_t)v * stride_out[s];
                for (auto &sl : slots[s]) memcpy(d + sl.dst_off, src + sl.src_off, sl.size);
            }
        k.bind[k.nbind++] = { s, stride_out[s], inst ? (uint32_t)VK_VERTEX_INPUT_RATE_INSTANCE : (uint32_t)VK_VERTEX_INPUT_RATE_VERTEX };
        vbufs[nb] = V.stream.buf; voffs[nb] = off; nb++;
    }
    /* index data (rebased) */
    VkDeviceSize ioff = stream_alloc((VkDeviceSize)count * 4, 16);
    if (ioff == ~0ull) return skip("stream buffer full");
    uint32_t *ip = (uint32_t *)(V.stream.ptr + ioff);
    for (uint32_t i = 0; i < count; i++) ip[i] = idx[i] - mn;

    /* fixed-function state */
    bool frag_on = st->frag_enable[0] == SCE_GXM_FRAGMENT_PROGRAM_ENABLED;
    if (frag_on) {
        uint32_t m = fp->has_blend ? fp->blend[0] : 0xF;
        k.color_write = ((m & SCE_GXM_COLOR_MASK_R) ? VK_COLOR_COMPONENT_R_BIT : 0) | ((m & SCE_GXM_COLOR_MASK_G) ? VK_COLOR_COMPONENT_G_BIT : 0) |
                        ((m & SCE_GXM_COLOR_MASK_B) ? VK_COLOR_COMPONENT_B_BIT : 0) | ((m & SCE_GXM_COLOR_MASK_A) ? VK_COLOR_COMPONENT_A_BIT : 0);
        if (fp->has_blend) memcpy(k.blend, fp->blend, 4), k.has_blend = 1;
    }
    bool has_depth = V.sc.depth_surface != 0;
    k.depth_test = has_depth;
    k.depth_func = has_depth ? (st->depth_func[0] >> 22) & 7 : 7;
    k.depth_write = has_depth && st->depth_write[0] == SCE_GXM_DEPTH_WRITE_ENABLED;
    k.stencil_test = V.has_stencil;
    for (int s = 0; s < 2; s++) {
        int side = st->two_sided == SCE_GXM_TWO_SIDED_ENABLED ? s : 0;
        k.sfunc[s] = (st->stencil_func[side][0] >> 25) & 7;
        k.sfail[s] = st->stencil_func[side][1]; k.zfail[s] = st->stencil_func[side][2]; k.zpass[s] = st->stencil_func[side][3];
    }
    k.cull = st->cull;
    k.depth_bias = st->depth_bias[0][0] || st->depth_bias[0][1];
    VkPipeline pipe = get_pipeline(k);
    if (!pipe) return skip("pipeline");

    /* uniforms and render info */
    VkDeviceSize vsz, fsz;
    VkDeviceSize voff = upload_uniforms(vs, st->vdefub, st->vub, &vsz);
    VkDeviceSize foff = upload_uniforms(fs, st->fdefub, st->fub, &fsz);
    VkDeviceSize ualign = std::max<VkDeviceSize>(V.props.limits.minUniformBufferOffsetAlignment, 16);
    VkDeviceSize vi_off = stream_alloc(64, ualign), fi_off = stream_alloc(64, ualign);
    if (voff == ~0ull || foff == ~0ull || vi_off == ~0ull || fi_off == ~0ull) return skip("stream buffer full");
    bool vp_on = st->viewport_enable == SCE_GXM_VIEWPORT_ENABLED;
    struct { float flip[4]; float flag, sw, sh, zoff, zscale, unclamped; } vinfo = {
        { 1, 1, 1, 1 }, vp_on ? 1.0f : 0.0f, (float)(V.w / V.mx), (float)(V.h / V.my), st->viewport[4], st->viewport[5], 0 };
    memcpy(V.stream.ptr + vi_off, &vinfo, sizeof vinfo);
    /* res_multiplier: gl_FragCoord reads are divided back to guest pixels. surface_lod/surface_mask (filled below with
     * the textures): fragment samples of scaled surfaces keep the native filter footprint (Vita3K, texture.cpp) */
    struct { float back_disabled, front_disabled, writing_mask, use_raw_image, res_multiplier, is_srgb, surface_lod; uint32_t surface_mask; } finfo = {
        st->frag_enable[1] == SCE_GXM_FRAGMENT_PROGRAM_ENABLED ? 0.0f : 1.0f, frag_on ? 0.0f : 1.0f, 1.0f, 0, (float)(V.S * V.mx), 0, 0, 0 };
    if (st->two_sided != SCE_GXM_TWO_SIDED_ENABLED) finfo.back_disabled = finfo.front_disabled;

    /* descriptor sets */
    VkDescriptorSet sets[3];
    VkDescriptorSetLayout lays[3] = { V.set_layout[0], V.set_layout[2], V.set_layout[3] };
    VkDescriptorSetAllocateInfo da{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
    da.descriptorPool = V.dpool; da.descriptorSetCount = 3; da.pSetLayouts = lays;
    if (vkAllocateDescriptorSets(V.dev, &da, sets) != VK_SUCCESS) return skip("descriptor pool exhausted");
    VkDescriptorBufferInfo bi[4] = { { V.stream.buf, vi_off, 64 }, { V.stream.buf, fi_off, 64 }, { V.stream.buf, voff, vsz }, { V.stream.buf, foff, fsz } };
    VkDescriptorImageInfo ii[2][16];
    VkWriteDescriptorSet wr[6] = {};
    for (int i = 0; i < 4; i++) {
        wr[i] = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
        wr[i].dstSet = sets[0]; wr[i].dstBinding = i; wr[i].descriptorCount = 1;
        wr[i].descriptorType = i < 2 ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        wr[i].pBufferInfo = &bi[i];
    }
    for (int s = 0; s < 2; s++) {
        uint32_t mask = s ? fs->textures : vs->textures;
        const uint32_t (*tex)[4] = s ? st->ftex : st->vtex;
        for (int i = 0; i < 16; i++) {
            ii[s][i] = { V.dummy_sampler, V.dummy_tex.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
            if (mask & (1u << i)) {
                uint32_t ss;
                ii[s][i].imageView = texture_view(tex[i], &ss); ii[s][i].sampler = sampler_for(tex[i]);
                if (s && ss > 1 && surface_lod_on()) {     /* one lod per draw: the largest scale bound wins */
                    float l = (float)std::countr_zero(ss);
                    if (l > finfo.surface_lod) { finfo.surface_lod = l; finfo.surface_mask = 0; }
                    if (l == finfo.surface_lod) finfo.surface_mask |= 1u << i;
                }
            }
        }
        wr[4 + s] = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
        wr[4 + s].dstSet = sets[1 + s]; wr[4 + s].dstBinding = 0; wr[4 + s].descriptorCount = 16;
        wr[4 + s].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; wr[4 + s].pImageInfo = ii[s];
    }
    vkUpdateDescriptorSets(V.dev, 6, wr, 0, 0);
    memcpy(V.stream.ptr + fi_off, &finfo, sizeof finfo);

    /* record */
    VkCommandBuffer cb = V.cb;
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, V.layout, 0, 1, &sets[0], 0, 0);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, V.layout, 2, 2, &sets[1], 0, 0);
    for (uint32_t i = 0; i < k.nbind; i++) vkCmdBindVertexBuffers(cb, k.bind[i].binding, 1, &vbufs[i], &voffs[i]);
    vkCmdBindIndexBuffer(cb, V.stream.buf, ioff, VK_INDEX_TYPE_UINT32);
    VkViewport vpt;                     /* in image pixels: guest pixels times the scale */
    const float fS = (float)V.S, fx = fS * V.mx, fy = fS * V.my;   /* target pixels -> image pixels */
    if (vp_on) {
        float xs = st->viewport[1], ys = st->viewport[3];
        vpt = { (st->viewport[0] - std::fabs(xs)) * fx, (st->viewport[2] - ys) * fy, std::fabs(2 * xs) * fx, 2 * ys * fy, 0, 1 };
    } else vpt = { 0, 0, (float)V.w * fS, (float)V.h * fS, 0, 1 };
    vkCmdSetViewport(cb, 0, 1, &vpt);
    VkRect2D sc = { { 0, 0 }, { V.w * V.S, V.h * V.S } };
    switch (st->region_mode) {
    case SCE_GXM_REGION_CLIP_ALL: sc.extent = { 0, 0 }; break;
    case SCE_GXM_REGION_CLIP_OUTSIDE: {
        int32_t x0 = (int32_t)st->region[0], y0 = (int32_t)st->region[1], x1 = (int32_t)st->region[2] + 1, y1 = (int32_t)st->region[3] + 1;
        x0 = std::max(x0, 0) * V.mx; y0 = std::max(y0, 0) * V.my; x1 = std::min<int32_t>(x1 * V.mx, V.w); y1 = std::min<int32_t>(y1 * V.my, V.h);
        x0 *= V.S; y0 *= V.S; x1 *= V.S; y1 *= V.S;
        sc = { { x0, y0 }, { (uint32_t)std::max(x1 - x0, 0), (uint32_t)std::max(y1 - y0, 0) } };
        break;
    }
    default: break;
    }
    if (!sc.extent.width || !sc.extent.height) return skip("clipped");
    vkCmdSetScissor(cb, 0, 1, &sc);
    for (int s = 0; s < 2; s++) {
        int side = st->two_sided == SCE_GXM_TWO_SIDED_ENABLED ? s : 0;
        VkStencilFaceFlags f = s ? VK_STENCIL_FACE_BACK_BIT : VK_STENCIL_FACE_FRONT_BIT;
        vkCmdSetStencilCompareMask(cb, f, st->stencil_func[side][4] & 0xFF);
        vkCmdSetStencilWriteMask(cb, f, st->stencil_func[side][5] & 0xFF);
        vkCmdSetStencilReference(cb, f, st->stencil_ref[side] & 0xFF);
    }
    /* the slope factor is per pixel: S times as many pixels give 1/S the slope */
    vkCmdSetDepthBias(cb, (float)st->depth_bias[0][1], 0, (float)st->depth_bias[0][0] * fx);
    /* Lines are 1 image pixel wide, i.e. 1/S of a guest pixel, and a guest line through pixel centres (k + 0.5) lands
     * on an image pixel boundary, so it covers one of the S image rows of that guest row, not always the outer one.
     * The game draws a white 1-texel border round its shadow map (a 4-line LINES draw after the casters) so that the
     * CLAMP sampler sees lit texels outside the map; with the border missing, a caster crossing the edge is smeared
     * across the ground as long dark streaks (RESEARCH.md §35). Metal has no wide lines, so at S > 1 a line draw is
     * repeated S x S times with the viewport shifted by sub-pixel steps, covering the whole guest pixel. Only without
     * blending or stencil, where drawing a pixel twice gives the same result. NOVA_GXM_WIDE_LINES=0 turns it off. */
    const bool wide_lines = gxm_vk_get_option(GXM_OPT_WIDE_LINES);
    if (wide_lines && V.S > 1 && k.topology == VK_PRIMITIVE_TOPOLOGY_LINE_LIST && !fp->has_blend && !k.stencil_test) {
        for (uint32_t j = 0; j < V.S; j++)
            for (uint32_t i = 0; i < V.S; i++) {
                VkViewport v = vpt;
                v.x += (float)i - (fS - 1) * 0.5f; v.y += (float)j - (fS - 1) * 0.5f;
                vkCmdSetViewport(cb, 0, 1, &v);
                vkCmdDrawIndexed(cb, count, instances, 0, 0, 0);
            }
    } else
    vkCmdDrawIndexed(cb, count, instances, 0, 0, 0);   /* count = indices per instance */
    if (dbg()) {
        float f[8]; memcpy(f, g_mem + st->fdefub, 32);
        LOG("gxm_vk:  draw prim %#x n %u inst %u verts %u-%u vs %016llx fs %016llx tex %#x/%#x vp %s (%g %g %g %g %g %g) "
            "blend %d %02x%02x%02x%02x depth %u/%u cull %u frag-ub %g %g %g %g %g %g %g %g",
            prim, count, instances, mn, mx, (unsigned long long)vh, (unsigned long long)gxp_hash(fp->gxp), vs->textures, fs->textures,
            vp_on ? "on" : "off", st->viewport[0], st->viewport[1], st->viewport[2], st->viewport[3], st->viewport[4], st->viewport[5],
            fp->has_blend, fp->blend[0], fp->blend[1], fp->blend[2], fp->blend[3], k.depth_func, k.depth_write, k.cull,
            f[0], f[1], f[2], f[3], f[4], f[5], f[6], f[7]);
        for (uint32_t s = 0; s < 16; s++) if (used & (1u << s)) {
            float p[6]; memcpy(p, g_mem + st->vstream[s] + (size_t)mn * vp->stream[s].stride, 24);
            LOG("gxm_vk:   stream %u @%08x stride %u: %g %g %g %g %g %g", s, st->vstream[s], vp->stream[s].stride, p[0], p[1], p[2], p[3], p[4], p[5]);
        }
        for (auto &a : attrs) LOG("gxm_vk:   attr reg %u stream %u off %u fmt %u n %u", a.regIndex, a.streamIndex, a.offset, a.format, a.componentCount);
        for (int i = 0; i < 16; i++) if (fs->textures & (1u << i)) {
            const uint32_t *t = st->ftex[i];
            LOG("gxm_vk:   ftex %d: %08x fmt %#x type %#x %ux%u mips %u gamma %u filt %u/%u addr %u/%u", i, t[2], tex_format(t), t[1] >> 29 << 29,
                ((t[1] >> 12) & 0xFFF) + 1, (t[1] & 0xFFF) + 1, ((t[0] >> 15) & 15) + 1, (t[0] >> 25) & 3, (t[0] >> 8) & 3, (t[0] >> 10) & 3,
                (t[0] >> 4) & 7, (t[0] >> 1) & 7);
        }
        LOG("gxm_vk:   stencil test %u func %u/%u ops %u %u %u ref %u mask %02x/%02x, colour write %#x, region %u",
            k.stencil_test, k.sfunc[0], k.sfunc[1], k.sfail[0], k.zfail[0], k.zpass[0], st->stencil_ref[0] & 0xFF,
            st->stencil_func[0][4] & 0xFF, st->stencil_func[0][5] & 0xFF, k.color_write, st->region_mode);
    }
    V.draws++;
    return true;
}

} // namespace

/* ------------------------------------------------------------------ hooks */
/* Deferred draws (NOVA_GXM_DEFER, on by default; 0 = draw at the call). The console's GPU reads a draw's vertices,
 * indices, uniforms and textures only after the scene is kicked, and games rely on that: Phantasy Star Nova writes its
 * weapon trails' (ribbons') vertices AFTER the sceGxmDraw call. Drawn at the call, those draws read the buffer's stale
 * contents of another layout, which shows as huge red/green/black wedges across the screen in fights (found by the
 * Project Nativ port, which defers the same way). So a draw keeps a copy of the state (handles, addresses, values) and
 * runs at EndScene, reading guest memory then. The default uniform ring wrapping mid-scene (hle_gxm.c ring_reserve)
 * draws what is held first (gxm_backend_flush). (2026-12-16, not yet checked in game.) */
struct HeldDraw { GxmState st; uint32_t prim, it, idx, n, inst; };
static std::vector<HeldDraw> held;
static pthread_t scene_owner;
/* latched at BeginScene, so a change in the settings menu never splits one scene between held and immediate draws */
static bool defer_scene = true;
static bool defer_draws() { return defer_scene; }
static void draw_held() {
    PerfScope ph_(&P.held);
    for (auto &d : held) draw(&d.st, d.prim, d.it, d.idx, d.n, d.inst);
    held.clear();
}
static std::atomic<int> shared_state;  /* 0 not yet, 1 shared init done, 2 refused */
extern "C" void gxm_backend_begin_scene(const GxmScene *s) {
    if (!V.init && !getenv("NOVA_HEADLESS"))     /* let the presenter create the shared device first (scale switchable from the settings menu) */
        for (int i = 0; i < 500 && !shared_state; i++) usleep(10000);
    V.m.lock();
    scene_owner = pthread_self();
    if (!V.init) vk_init();
    if (V.disabled) return;
    held.clear();
    defer_scene = gxm_vk_get_option(GXM_OPT_DEFER);
    if (perf() && P.last_end) P.outside += now_ns() - P.last_end;
    scene_begin(s);
}
extern "C" void gxm_backend_draw(const GxmState *st, uint32_t prim, uint32_t it, uint32_t idx, uint32_t n, uint32_t inst) {
    if (V.disabled || !V.in_scene) return;
    if (defer_draws()) held.push_back(HeldDraw{ *st, prim, it, idx, n, inst });
    else draw(st, prim, it, idx, n, inst);
}
extern "C" void gxm_backend_flush(void) {
    /* only the thread inside the scene (it holds V.m); a reservation outside a scene has nothing held */
    if (V.disabled || !V.in_scene || !pthread_equal(scene_owner, pthread_self())) return;
    draw_held();
}
extern "C" void gxm_backend_sync(void) {
    if (!V.init || V.disabled) return;
    uint64_t last;
    { std::lock_guard<std::mutex> lk(rm); if (inflight.empty()) return; last = V.slots[inflight.back()].seq; }
    sync_calls++;
    retire_through(last, pthread_equal(scene_owner, pthread_self()) && V.in_scene);
}
/* overlay line; read without V.m from the presenter thread (flags only change once, at vk_init) */
extern "C" void gxm_backend_describe(char *out, unsigned cap) {
    if (!V.init) { snprintf(out, cap, "GXM: Vulkan (no scene yet)"); return; }
    if (V.disabled) { snprintf(out, cap, "GXM: null backend (Vulkan disabled)"); return; }
    const uint32_t srgb_probe[4] = { 1u << 25 };          /* a texture word 0 with a gamma mode */
    const char *e = getenv("NOVA_GXM_SURFCACHE");
    snprintf(out, cap, "GXM: Vulkan, %s draws, sRGB tex %s, surface cache %s, %ux internal, %s scenes", gxm_vk_get_option(GXM_OPT_DEFER) ? "deferred" : "immediate",
             tex_gamma(srgb_probe) ? "on" : "off", e && *e == '0' ? "off" : "on", scale_cfg(), V.nslots > 1 ? "async" : "sync");
}

/* ------------------------------------------------------------------ presenter on this device (gxm_vk.h) */
extern "C" uint32_t gxm_vk_scale(void) { return scale_cfg(); }
extern "C" uint32_t gxm_vk_toggle_scale(void) {
    uint32_t cur = scale_cfg(), next = cur > 1 ? 1 : scale_hi.load();
    scale_now.store(next);
    return next;
}
extern "C" void gxm_vk_set_scale(uint32_t s) {
    s = s >= 4 ? 4 : s >= 2 ? 2 : 1;
    scale_cfg();                                       /* parse NOVA_SCALE first, so it cannot overwrite this */
    if (s > 1) scale_hi.store(s);                      /* the NOVA_INPUT "scale" step toggles between 1x and this */
    scale_now.store(s);
}
extern "C" float gxm_vk_aniso_max(void) { return V.init ? V.aniso_max : 0; }
extern "C" int gxm_vk_init_shared(const char *const *iext, uint32_t niext, GxmVkSurfaceFn make_surface, void *ud, VkSurfaceKHR *surf, GxmVkShared *out) {
    std::lock_guard<std::mutex> lk(V.m);
    if (V.init) { shared_state = 2; return 0; }
    const char *e = getenv("NOVA_GXM_BACKEND");
    if (e && !strcmp(e, "0")) { shared_state = 2; return 0; }
    SharedReq rq{ iext, niext, make_surface, ud, VK_NULL_HANDLE, false };
    vk_init(&rq);
    shared_state = rq.ok ? 1 : 2;
    if (!rq.ok) return 0;
    *surf = rq.surf;
    *out = GxmVkShared{ V.inst, V.pd, V.dev, V.q, V.qf };
    return 1;
}
extern "C" void gxm_vk_queue_lock(void) { qm.lock(); }
extern "C" void gxm_vk_queue_unlock(void) { qm.unlock(); }
extern "C" const void *gxm_vk_display_lookup(uint32_t addr, uint32_t w, uint32_t h, uint32_t pitch, uint32_t *iw, uint32_t *ih) {
    if (!V.shared) return nullptr;
    for (auto &kv : V.surfs) {
        const Surf &sf = kv.second;
        if (sf.ready && sf.addr == addr && sf.w == w && sf.h == h && sf.stride == pitch && sf.bpp == 4 && sf.type == 0) {
            *iw = w * sf.scale; *ih = h * sf.scale;
            return &sf;
        }
    }
    return nullptr;
}
extern "C" void gxm_vk_display_copy(const void *token, VkCommandBuffer cb, VkImage dst) {
    const Surf &sf = *(const Surf *)token;
    /* between scenes every level waits in SHADER_READ_ONLY (scene_end); scenes queued after this copy start from there */
    barrier_lv(cb, sf.im.img, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, 0, 1);
    VkImageCopy c{};
    c.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }; c.dstSubresource = c.srcSubresource;
    c.extent = { sf.im.w, sf.im.h, 1 };
    vkCmdCopyImage(cb, sf.im.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
    barrier_lv(cb, sf.im.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0, 1);
}
extern "C" uint64_t display_flip_count(void);
extern "C" unsigned display_fps_target(void);
static void perf_report() {
    uint64_t t = now_ns();
    P.last_end = t;
    P.scenes++;
    if (!P.t0) { P.t0 = t; P.flips0 = display_flip_count(); return; }
    if (t - P.t0 < 5000000000ull) return;
    double sec = (t - P.t0) / 1e9, ms = 1e6 * sec;     /* totals as ms per second of wall time */
    static uint64_t cpu0;                              /* the scene thread's own CPU time (this runs on it) */
    uint64_t cpu = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID), cpu_ns = cpu0 ? cpu - cpu0 : 0;
    cpu0 = cpu;
    uint64_t fl = display_flip_count();
    LOG("perf: %.1f fps, %.0f scenes/s, %.0f draws/s | per s of wall: begin %.0f ms (colour upload %.0f, %llu skipped), "
        "draws %.0f ms (texture decode %.0f), submit %.0f ms, GPU wait %.0f ms, write-back %.0f ms, outside scenes %.0f ms, "
        "%llu render-to-texture binds; other threads' syncs %.0f/s waiting %.0f ms",
        (fl - P.flips0) / sec, P.scenes / sec, P.draws / sec, P.begin / ms, P.upload / ms, (unsigned long long)P.uploads_skipped,
        P.held / ms, P.tex / ms, P.submit / ms, P.wait / ms, P.wb / ms, P.outside / ms, (unsigned long long)P.rtt,
        sync_calls.exchange(0) / sec, sync_wait_ns.exchange(0) / ms);
    LOG("perf: scene thread CPU %.0f ms per s (%.1f ms per frame), game frame-rate target %u", cpu_ns / ms,
        fl > P.flips0 ? cpu_ns / 1e6 / (fl - P.flips0) : 0.0, display_fps_target());
    if (V.tsq && P.gpu_n)
        LOG("perf: GPU busy %.0f ms per s (%.1f ms per frame), %.2f ms per scene on average", P.gpu_busy / ms,
            fl > P.flips0 ? P.gpu_busy / 1e6 / (fl - P.flips0) : 0.0, P.gpu_sum / 1e6 / P.gpu_n);
    if (V.tsq && P.gpu_n) {
        std::string l;
        for (auto &[k, v] : P.gpu_by) {
            char b[160]; snprintf(b, sizeof b, "  %08x %ux%u: %.0f ms/s (%.0f scenes/s, %.2f ms each, end of scene %.2f, %.0f draws)", (unsigned)(k >> 32),
                                  (unsigned)(k & 0xFFFF), (unsigned)(k >> 16 & 0xFFFF), v[0] / ms, v[2] / sec, v[0] / 1e6 / v[2], v[1] / 1e6 / v[2],
                                  (double)v[3] / v[2]);
            l += b;
        }
        LOG("perf: GPU by target:%s", l.c_str());
    }
    LOG("perf: texture re-decodes/s new %.0f, transfer %.0f, periodic %.0f (%.1f MB/s), surface-written %.0f (%.1f MB/s); "
        "%.0f/s changed; decode %.0f ms, hash %.0f ms per s",
        P.why[0] / sec, P.why[1] / sec, P.why[2] / sec, P.why_bytes[2] / sec / 1e6, P.why[3] / sec, P.why_bytes[3] / sec / 1e6,
        P.changed / sec, P.decode_ns / ms, P.hash_ns / ms);
    uint64_t on = P.on;
    P = Perf{}; P.on = (int)on; P.t0 = t; P.flips0 = fl; P.last_end = t;
}
extern "C" void gxm_backend_end_scene(const GxmScene *s) {
    (void)s;
    if (!V.disabled && V.in_scene) { uint64_t d0 = V.draws; draw_held(); V.slots[V.cur].ts_draws = (uint32_t)(V.draws - d0); scene_end(); P.draws += V.draws - d0; }
    if (perf()) perf_report();
    V.m.unlock();
}

/* Presenter: SDL3 window + Vulkan (MoltenVK) swapchain, showing the guest framebuffer
 * (sceDisplaySetFrameBuf) once per vblank, and host input → InputState for SceCtrl/SceTouch.
 *
 * Runs on the process main thread (macOS windowing). NOVA_HEADLESS=1 skips it.
 * Display path per frame: guest framebuffer rows → host-visible staging buffer → R8G8B8A8 image →
 * vkCmdBlitImage (aspect-fit, linear) → swapchain image → present.
 * The presenter runs on the GXM backend's Vulkan device and, at an internal resolution above 1x, when the
 * framebuffer is a surface the backend rendered, copies its scaled image on the GPU instead (gxm_vk.h); guest memory
 * then only holds the native-size copy. Other framebuffers (CPU-drawn, not yet rendered) still come from guest memory.
 *
 * Keys: arrows = d-pad, Z = cross, X = circle, A = square, S = triangle, Q/W = L/R, Enter = start,
 * Backspace = select; left stick = WASD-free (gamepad only); mouse button = front touch.
 * PS TV extras (InputState.ext, only seen by sceCtrlReadBufferPositive2): E/R = L2/R2, C/V = L3/R3; on a gamepad the
 * triggers and the stick clicks. In Nova: L2 steps the item cursor, R2 uses the item, L3 radar, R3 view (RESEARCH.md §43).
 * The overlay is compact (game FPS) / detailed (GXM scenes/s, presenter FPS, rendering path) / hidden, chosen in the
 * settings menu; NOVA_OVERLAY=0 starts it hidden, NOVA_OVERLAY=2 detailed. The menu also switches the internal
 * resolution from the next GXM scene on, so the presenter always runs on the backend's device when it can.
 * F3 (the only function key) opens the settings menu (menu.cpp, Dear ImGui), drawn over the swapchain image after the blit; while the pointer is
 * over it, mouse buttons do not touch the game's panel. Cmd+F (or NOVA_FULLSCREEN=1 at start) toggles fullscreen.
 */
#include "hle.h"
#include "display.h"
#include "input.h"
#include "gxm.h"
#include "gxm_vk.h"
#include "menu.h"
#include "settings.h"
#include "stream.h"
#include "motion.h"
#include <ctype.h>
#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>
#include <vulkan/vulkan.h>
#include <string.h>
#include <unistd.h>

#define VKCHECK(x) do { VkResult _r = (x); if (_r != VK_SUCCESS) rt_fatal(0, "%s failed: %d", #x, _r); } while (0)

static struct {
    SDL_Window *win;
    VkInstance inst; VkSurfaceKHR surf; VkPhysicalDevice pd; VkDevice dev; VkQueue q; uint32_t qf;
    VkSwapchainKHR sc; VkFormat scfmt; VkExtent2D ext; uint32_t nimg; VkImage img[8];
    VkCommandPool pool; VkCommandBuffer cb; VkFence fence; VkSemaphore acq, done;
    VkBuffer stage; VkDeviceMemory stage_mem; void *stage_ptr; VkDeviceSize stage_size;
    VkImage fbimg; VkDeviceMemory fbmem; uint32_t fbw, fbh; int fb_init;
    int shared;                         /* device and queue belong to the GXM backend (gxm_vk_init_shared) */
    int gpu_frame; uint32_t gpu_w, gpu_h;   /* the last frame came from the backend's image, at this size */
    /* NOVA_STREAM (stream.c): fbimg scaled into stimg, copied into the mapped stbuf; published after the next fence wait */
    int streaming, st_pending, st_init;
    VkImage stimg; VkDeviceMemory stimg_mem; VkBuffer stbuf; VkDeviceMemory stbuf_mem; void *st_ptr;
    int motion_on; Motion motion;       /* the pad's gyro + accelerometer, on while a stream client is connected */
} PV;
#define QLOCK()   do { if (PV.shared) gxm_vk_queue_lock(); } while (0)
#define QUNLOCK() do { if (PV.shared) gxm_vk_queue_unlock(); } while (0)

static pthread_mutex_t in_m = PTHREAD_MUTEX_INITIALIZER;
static InputState in_state = { .lx = 128, .ly = 128, .rx = 128, .ry = 128 };
static void script_apply(InputState *s);
void input_get(InputState *out) { pthread_mutex_lock(&in_m); *out = in_state; script_apply(out); pthread_mutex_unlock(&in_m); }

/* ---- text input for the SceIme HLE (guarded by in_m; SDL calls happen on the presenter thread) */
#define TXT_Q 256
static struct {
    int want, on;               /* requested by the HLE / applied with SDL_StartTextInput */
    int kb_mute;                /* keyboard not mapped to the pad: text mode, then until every key is up */
    uint32_t q[TXT_Q]; int n;
    char title[512]; int title_dirty;
} TX;
static void txt_push(uint32_t cp) { if (TX.n < TXT_Q) TX.q[TX.n++] = cp; }
void input_text_begin(void) { pthread_mutex_lock(&in_m); TX.want = 1; TX.n = 0; TX.kb_mute = 1; pthread_mutex_unlock(&in_m); }
void input_text_end(void) { pthread_mutex_lock(&in_m); TX.want = 0; pthread_mutex_unlock(&in_m); }
int input_text_poll(uint32_t *out, int max) {
    pthread_mutex_lock(&in_m);
    { InputState dummy; script_apply(&dummy); }
    int k = TX.n < max ? TX.n : max;
    memcpy(out, TX.q, k * sizeof *out);
    memmove(TX.q, TX.q + k, (TX.n - k) * sizeof *TX.q); TX.n -= k;
    pthread_mutex_unlock(&in_m);
    return k;
}
void input_text_show(const char *utf8) {
    pthread_mutex_lock(&in_m);
    snprintf(TX.title, sizeof TX.title, "%s", utf8 ? utf8 : "");
    TX.title_dirty = 1;
    pthread_mutex_unlock(&in_m);
}
static void utf8_push(const char *s) {          /* SDL_EVENT_TEXT_INPUT → codepoints */
    const unsigned char *p = (const unsigned char *)s;
    while (*p) {
        uint32_t cp; int k;
        if (*p < 0x80) { cp = *p; k = 0; } else if ((*p & 0xE0) == 0xC0) { cp = *p & 0x1F; k = 1; }
        else if ((*p & 0xF0) == 0xE0) { cp = *p & 0x0F; k = 2; } else { cp = *p & 0x07; k = 3; }
        p++;
        while (k-- && (*p & 0xC0) == 0x80) cp = cp << 6 | (*p++ & 0x3F);
        if (cp >= 0x20) txt_push(cp);
    }
}
/* ---- scripted input (NOVA_INPUT), for headless runs; works with or without the window.
 * Comma-separated steps, timed in vblanks (60 Hz):
 *   <vb>:<button>[:<frames>]          hold a button (default 6 frames). Buttons: up down left right l r
 *                                     triangle circle cross square start select
 *                                     l2 r2 l3 r3 (PS TV extras, seen only by sceCtrlReadBufferPositive2)
 *   <from>-<to>/<period>:<button>     press it for 6 frames every <period> vblanks in [from, to)
 *   <vb>:text=<chars>                 type text into an open SceIme; <vb>:enter / <vb>:escape
 *   sticks: lup ldown lleft lright rup rdown rleft rright (pushed fully, like a button: <vb>:lup:120)
 *   <vb>:scale                        toggle the internal resolution between 1x and the higher scale (as F2 did before 2026-12-19)
 *   <vb>:menu                         open/close the settings menu, as F3 does (window only)
 *   <vb>:fullscreen                   toggle fullscreen, as Cmd+F does (window only)
 * Example: NOVA_INPUT=2500:start,2700-4000/60:cross,4100:text=Nova,4160:enter
 * Called with in_m held. */
#define SCRIPT_MAX 128
static struct {
    int parsed, n;
    struct { uint64_t from, to, period, len; uint32_t bits; char text[64]; int fired, scale, menu; } s[SCRIPT_MAX];
    int menu_req, fs_req;               /* menu / fullscreen steps fired, for the presenter thread */
} SC;
static uint32_t script_button(const char *b) {
    static const struct { const char *n; uint32_t bit; } m[] = {
        { "select", 0x1 }, { "start", 0x8 }, { "up", 0x10 }, { "right", 0x20 }, { "down", 0x40 }, { "left", 0x80 },
        { "l", 0x100 }, { "r", 0x200 }, { "triangle", 0x1000 }, { "circle", 0x2000 }, { "cross", 0x4000 }, { "square", 0x8000 },
        /* analog sticks pushed fully (pseudo-buttons, turned into lx/ly/rx/ry by script_apply) */
        { "lup", 1u << 24 }, { "ldown", 1u << 25 }, { "lleft", 1u << 26 }, { "lright", 1u << 27 },
        { "rup", 1u << 28 }, { "rdown", 1u << 29 }, { "rleft", 1u << 30 }, { "rright", 1u << 31 },
        /* PS TV extras (pseudo-buttons, turned into InputState.ext by script_apply) */
        { "l2", 1u << 16 }, { "r2", 1u << 17 }, { "l3", 1u << 18 }, { "r3", 1u << 19 } };
    for (size_t i = 0; i < sizeof m / sizeof *m; i++) if (!strcmp(b, m[i].n)) return m[i].bit;
    rt_log("NOVA_INPUT: unknown button '%s'", b);
    return 0;
}
static void script_parse(void) {
    SC.parsed = 1;
    const char *e = getenv("NOVA_INPUT");
    if (!e) return;
    char buf[4096]; snprintf(buf, sizeof buf, "%s", e);
    for (char *save = 0, *tok = strtok_r(buf, ",", &save); tok && SC.n < SCRIPT_MAX; tok = strtok_r(0, ",", &save)) {
        __typeof__(SC.s[0]) *st = &SC.s[SC.n];
        memset(st, 0, sizeof *st);
        char *colon = strchr(tok, ':');
        if (!colon) continue;
        *colon = 0;
        char *what = colon + 1;
        st->from = strtoull(tok, &tok, 10);
        st->len = 6;
        if (*tok == '-') { st->to = strtoull(tok + 1, &tok, 10); if (*tok == '/') st->period = strtoull(tok + 1, 0, 10); }
        if (!strncmp(what, "text=", 5)) snprintf(st->text, sizeof st->text, "%s", what + 5);
        else if (!strcmp(what, "enter")) st->text[0] = IME_KEY_ENTER;
        else if (!strcmp(what, "escape")) st->text[0] = IME_KEY_ESCAPE;
        else if (!strcmp(what, "scale")) st->scale = 1;
        else if (!strcmp(what, "menu")) st->menu = 1;
        else if (!strcmp(what, "fullscreen")) st->menu = 2;
        else {
            char *c2 = strchr(what, ':');
            if (c2) { *c2 = 0; st->len = strtoull(c2 + 1, 0, 10); }
            st->bits = script_button(what);
        }
        SC.n++;
    }
    rt_log("NOVA_INPUT: %d steps", SC.n);
}
static void script_apply(InputState *s) {
    if (!SC.parsed) script_parse();
    if (!SC.n) return;
    uint64_t vb = display_vblank_count();
    for (int i = 0; i < SC.n; i++) {
        __typeof__(SC.s[0]) *st = &SC.s[i];
        if (st->menu) {
            if (!st->fired && vb >= st->from) { st->fired = 1; if (st->menu == 2) SC.fs_req++; else SC.menu_req++;
                                              rt_log("NOVA_INPUT @%llu: %s", (unsigned long long)vb, st->menu == 2 ? "fullscreen" : "settings menu"); }
        } else if (st->scale) {
            if (!st->fired && vb >= st->from) { st->fired = 1; rt_log("NOVA_INPUT @%llu: internal resolution %ux", (unsigned long long)vb, gxm_vk_toggle_scale()); }
        } else if (st->text[0]) {
            if (!st->fired && vb >= st->from) {
                st->fired = 1;
                rt_log("NOVA_INPUT @%llu: text '%s'", (unsigned long long)vb, st->text[0] >= 0x20 ? st->text : "<key>");
                for (const char *p = st->text; *p; p++) txt_push((uint8_t)*p);
            }
        } else if (st->period) {
            if (vb >= st->from && vb < st->to && (vb - st->from) % st->period < st->len) s->buttons |= st->bits;
        } else if (vb >= st->from && vb < st->from + st->len) {
            if (!st->fired) { st->fired = 1; rt_log("NOVA_INPUT @%llu: buttons %#x", (unsigned long long)vb, st->bits); }
            s->buttons |= st->bits;
        }
    }
    uint32_t x = s->buttons >> 16 & 0xF;         /* PS TV extra pseudo-buttons */
    if (x) s->ext |= (x & 1 ? 0x100 : 0) | (x & 2 ? 0x200 : 0) | (x & 4 ? 0x2 : 0) | (x & 8 ? 0x4 : 0);
    s->buttons &= ~0x000F0000u;
    uint32_t a = s->buttons >> 24;               /* stick pseudo-buttons */
    if (a) {
        if (a & 1) s->ly = 0;
        if (a & 2) s->ly = 255;
        if (a & 4) s->lx = 0;
        if (a & 8) s->lx = 255;
        if (a & 16) s->ry = 0;
        if (a & 32) s->ry = 255;
        if (a & 64) s->rx = 0;
        if (a & 128) s->rx = 255;
        s->buttons &= 0x00FFFFFFu;
    }
}

/* Presenter thread: apply begin/end, the title line, and route one event in text mode. */
static void text_sync(void) {
    pthread_mutex_lock(&in_m);
    int want = TX.want, dirty = TX.title_dirty; char title[512];
    if (dirty) { memcpy(title, TX.title, sizeof title); TX.title_dirty = 0; }
    pthread_mutex_unlock(&in_m);
    if (want != TX.on) {
        if (want) SDL_StartTextInput(PV.win); else SDL_StopTextInput(PV.win);
        TX.on = want;
    }
    if (dirty) SDL_SetWindowTitle(PV.win, title[0] ? title : "Phantasy Star Nova (recompiled)");
}
static void text_event(const SDL_Event *e) {
    if (!TX.on) return;
    pthread_mutex_lock(&in_m);
    if (e->type == SDL_EVENT_TEXT_INPUT) utf8_push(e->text.text);
    else if (e->type == SDL_EVENT_KEY_DOWN) {
        if (e->key.scancode == SDL_SCANCODE_BACKSPACE) txt_push(IME_KEY_BACKSPACE);
        else if (e->key.scancode == SDL_SCANCODE_RETURN || e->key.scancode == SDL_SCANCODE_KP_ENTER) txt_push(IME_KEY_ENTER);
        else if (e->key.scancode == SDL_SCANCODE_ESCAPE) txt_push(IME_KEY_ESCAPE);
    }
    pthread_mutex_unlock(&in_m);
}

static uint32_t mem_type(uint32_t bits, VkMemoryPropertyFlags want) {
    VkPhysicalDeviceMemoryProperties mp; vkGetPhysicalDeviceMemoryProperties(PV.pd, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want) return i;
    rt_fatal(0, "no Vulkan memory type %#x", want);
}

static void create_swapchain(void) {
    VkSurfaceCapabilitiesKHR caps;
    VKCHECK(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(PV.pd, PV.surf, &caps));
    int w, h; SDL_GetWindowSizeInPixels(PV.win, &w, &h);
    PV.ext = caps.currentExtent.width != 0xFFFFFFFFu ? caps.currentExtent : (VkExtent2D){ (uint32_t)w, (uint32_t)h };
    /* The guest framebuffer is display-referred (gamma-encoded) bytes: present them unchanged as UNORM in plain sRGB.
     * MoltenVK lists each format in ~12 colour spaces (60 entries); the old "last B8G8R8A8_UNORM wins" loop picked
     * EXTENDED_SRGB_LINEAR, so macOS treated the bytes as linear light and re-encoded them: lifted blacks and washed-out
     * colours (the "haze", RESEARCH.md §33). Headless runs and NOVA_FBDUMP never saw it. */
    uint32_t n = 0; vkGetPhysicalDeviceSurfaceFormatsKHR(PV.pd, PV.surf, &n, 0);
    VkSurfaceFormatKHR fm[128]; if (n > 128) n = 128; vkGetPhysicalDeviceSurfaceFormatsKHR(PV.pd, PV.surf, &n, fm);
    PV.scfmt = fm[0].format; VkColorSpaceKHR cs = fm[0].colorSpace;
    for (uint32_t i = 0; i < n; i++)
        if (fm[i].colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR &&
            (fm[i].format == VK_FORMAT_B8G8R8A8_UNORM || fm[i].format == VK_FORMAT_R8G8B8A8_UNORM)) {
            PV.scfmt = fm[i].format; cs = fm[i].colorSpace;
            if (fm[i].format == VK_FORMAT_B8G8R8A8_UNORM) break;
        }
    static int logged;
    if (!logged++) rt_log("presenter: swapchain format %d, colour space %d (of %u surface formats)", PV.scfmt, cs, n);
    uint32_t count = caps.minImageCount + 1;
    if (caps.maxImageCount && count > caps.maxImageCount) count = caps.maxImageCount;
    VkSwapchainKHR old = PV.sc;
    menu_swapchain_release();                   /* its framebuffers use the old images */
    VkSwapchainCreateInfoKHR ci = {
        .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR, .surface = PV.surf, .minImageCount = count,
        .imageFormat = PV.scfmt, .imageColorSpace = cs, .imageExtent = PV.ext, .imageArrayLayers = 1,
        .imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
        .imageSharingMode = VK_SHARING_MODE_EXCLUSIVE, .preTransform = caps.currentTransform,
        .compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR, .presentMode = VK_PRESENT_MODE_FIFO_KHR,
        .clipped = VK_TRUE, .oldSwapchain = old };
    VKCHECK(vkCreateSwapchainKHR(PV.dev, &ci, 0, &PV.sc));
    if (old) vkDestroySwapchainKHR(PV.dev, old, 0);
    PV.nimg = 8; VKCHECK(vkGetSwapchainImagesKHR(PV.dev, PV.sc, &PV.nimg, PV.img));
    menu_swapchain(PV.img, PV.nimg, PV.ext, PV.scfmt);
}

static void create_fb_image(uint32_t w, uint32_t h) {
    if (PV.fbimg) { vkDestroyImage(PV.dev, PV.fbimg, 0); vkFreeMemory(PV.dev, PV.fbmem, 0); }
    VkImageCreateInfo ii = { .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_R8G8B8A8_UNORM, .extent = { w, h, 1 }, .mipLevels = 1, .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED };
    VKCHECK(vkCreateImage(PV.dev, &ii, 0, &PV.fbimg));
    VkMemoryRequirements mr; vkGetImageMemoryRequirements(PV.dev, PV.fbimg, &mr);
    VkMemoryAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size,
        .memoryTypeIndex = mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) };
    VKCHECK(vkAllocateMemory(PV.dev, &ai, 0, &PV.fbmem));
    VKCHECK(vkBindImageMemory(PV.dev, PV.fbimg, PV.fbmem, 0));
    PV.fbw = w; PV.fbh = h; PV.fb_init = 0;
}

static int make_surface(VkInstance inst, VkSurfaceKHR *out, void *ud) {
    (void)ud;
    if (!SDL_Vulkan_CreateSurface(PV.win, inst, 0, out)) { rt_log("SDL_Vulkan_CreateSurface: %s", SDL_GetError()); return 0; }
    return 1;
}

static void vk_init(void) {
    uint32_t next = 0;
    const char *const *sext = SDL_Vulkan_GetInstanceExtensions(&next);
    const char *ext[16]; uint32_t ne = 0;
    for (uint32_t i = 0; i < next && ne < 14; i++) ext[ne++] = sext[i];
    ext[ne++] = VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME;
    {
        GxmVkShared sh;
        if (gxm_vk_init_shared(ext, ne, make_surface, 0, &PV.surf, &sh)) {
            PV.inst = sh.inst; PV.pd = sh.pd; PV.dev = sh.dev; PV.q = sh.q; PV.qf = sh.qf; PV.shared = 1;
            rt_log("presenter: on the GXM backend's device (internal resolution %ux)", gxm_vk_scale());
            goto device_done;
        }
        if (gxm_vk_scale() > 1) rt_log("presenter: could not share the GXM device: showing the native-size copy in guest memory");
    }
    {
    VkApplicationInfo app = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "nova", .apiVersion = VK_API_VERSION_1_2 };
    VkInstanceCreateInfo ic = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app,
        .enabledExtensionCount = ne, .ppEnabledExtensionNames = ext };
    VKCHECK(vkCreateInstance(&ic, 0, &PV.inst));
    if (!SDL_Vulkan_CreateSurface(PV.win, PV.inst, 0, &PV.surf)) rt_fatal(0, "SDL_Vulkan_CreateSurface: %s", SDL_GetError());
    uint32_t npd = 1; vkEnumeratePhysicalDevices(PV.inst, &npd, &PV.pd);
    if (!npd) rt_fatal(0, "no Vulkan device");
    VkPhysicalDeviceProperties pp; vkGetPhysicalDeviceProperties(PV.pd, &pp);
    uint32_t nqf = 0; vkGetPhysicalDeviceQueueFamilyProperties(PV.pd, &nqf, 0);
    VkQueueFamilyProperties qfp[16]; if (nqf > 16) nqf = 16; vkGetPhysicalDeviceQueueFamilyProperties(PV.pd, &nqf, qfp);
    PV.qf = 0xFFFFFFFFu;
    for (uint32_t i = 0; i < nqf; i++) {
        VkBool32 pres = 0; vkGetPhysicalDeviceSurfaceSupportKHR(PV.pd, i, PV.surf, &pres);
        if ((qfp[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && pres) { PV.qf = i; break; }
    }
    if (PV.qf == 0xFFFFFFFFu) rt_fatal(0, "no graphics+present queue");
    float prio = 1;
    VkDeviceQueueCreateInfo qi = { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = PV.qf, .queueCount = 1, .pQueuePriorities = &prio };
    const char *dext[] = { VK_KHR_SWAPCHAIN_EXTENSION_NAME, "VK_KHR_portability_subset" };
    uint32_t nde = 1, avail = 0;
    vkEnumerateDeviceExtensionProperties(PV.pd, 0, &avail, 0);
    VkExtensionProperties *ep = calloc(avail, sizeof *ep);
    vkEnumerateDeviceExtensionProperties(PV.pd, 0, &avail, ep);
    for (uint32_t i = 0; i < avail; i++) if (!strcmp(ep[i].extensionName, "VK_KHR_portability_subset")) nde = 2;
    free(ep);
    VkDeviceCreateInfo dc = { .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &qi,
        .enabledExtensionCount = nde, .ppEnabledExtensionNames = dext };
    VKCHECK(vkCreateDevice(PV.pd, &dc, 0, &PV.dev));
    vkGetDeviceQueue(PV.dev, PV.qf, 0, &PV.q);
    rt_log("Vulkan: %s (API %u.%u.%u)", pp.deviceName, VK_API_VERSION_MAJOR(pp.apiVersion), VK_API_VERSION_MINOR(pp.apiVersion), VK_API_VERSION_PATCH(pp.apiVersion));
    }
device_done:;

    VkCommandPoolCreateInfo pc = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = PV.qf };
    VKCHECK(vkCreateCommandPool(PV.dev, &pc, 0, &PV.pool));
    VkCommandBufferAllocateInfo ca = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = PV.pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1 };
    VKCHECK(vkAllocateCommandBuffers(PV.dev, &ca, &PV.cb));
    VkFenceCreateInfo fi = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, .flags = VK_FENCE_CREATE_SIGNALED_BIT };
    VKCHECK(vkCreateFence(PV.dev, &fi, 0, &PV.fence));
    VkSemaphoreCreateInfo si = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
    VKCHECK(vkCreateSemaphore(PV.dev, &si, 0, &PV.acq)); VKCHECK(vkCreateSemaphore(PV.dev, &si, 0, &PV.done));

    PV.stage_size = 2048 * 2048 * 4;
    VkBufferCreateInfo bi = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = PV.stage_size, .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT };
    VKCHECK(vkCreateBuffer(PV.dev, &bi, 0, &PV.stage));
    VkMemoryRequirements mr; vkGetBufferMemoryRequirements(PV.dev, PV.stage, &mr);
    VkMemoryAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size,
        .memoryTypeIndex = mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) };
    VKCHECK(vkAllocateMemory(PV.dev, &ai, 0, &PV.stage_mem));
    VKCHECK(vkBindBufferMemory(PV.dev, PV.stage, PV.stage_mem, 0));
    VKCHECK(vkMapMemory(PV.dev, PV.stage_mem, 0, PV.stage_size, 0, &PV.stage_ptr));
    MenuVk mv = { .win = PV.win, .inst = PV.inst, .pd = PV.pd, .dev = PV.dev, .q = PV.q, .qf = PV.qf };
    menu_attach(&mv);                           /* the swapchain part comes from create_swapchain */
    create_swapchain();
    create_fb_image(960, 544);
    if ((PV.streaming = stream_init())) {
        VkImageCreateInfo ii = { .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
            .format = VK_FORMAT_R8G8B8A8_UNORM, .extent = { STREAM_W, STREAM_H, 1 }, .mipLevels = 1, .arrayLayers = 1,
            .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
            .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED };
        VKCHECK(vkCreateImage(PV.dev, &ii, 0, &PV.stimg));
        vkGetImageMemoryRequirements(PV.dev, PV.stimg, &mr);
        ai = (VkMemoryAllocateInfo){ .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size,
            .memoryTypeIndex = mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) };
        VKCHECK(vkAllocateMemory(PV.dev, &ai, 0, &PV.stimg_mem));
        VKCHECK(vkBindImageMemory(PV.dev, PV.stimg, PV.stimg_mem, 0));
        VkBufferCreateInfo sb = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = STREAM_W * STREAM_H * 4, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT };
        VKCHECK(vkCreateBuffer(PV.dev, &sb, 0, &PV.stbuf));
        vkGetBufferMemoryRequirements(PV.dev, PV.stbuf, &mr);
        ai = (VkMemoryAllocateInfo){ .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size,
            .memoryTypeIndex = mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) };
        VKCHECK(vkAllocateMemory(PV.dev, &ai, 0, &PV.stbuf_mem));
        VKCHECK(vkBindBufferMemory(PV.dev, PV.stbuf, PV.stbuf_mem, 0));
        VKCHECK(vkMapMemory(PV.dev, PV.stbuf_mem, 0, VK_WHOLE_SIZE, 0, &PV.st_ptr));
    }
}

static void barrier(VkImage img, VkImageLayout from, VkImageLayout to, VkAccessFlags sa, VkAccessFlags da) {
    VkImageMemoryBarrier b = { .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .srcAccessMask = sa, .dstAccessMask = da,
        .oldLayout = from, .newLayout = to, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = img, .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };
    vkCmdPipelineBarrier(PV.cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, 0, 0, 0, 1, &b);
}

/* ------------------------------------------------------------------ overlay (settings menu: Overlay)
 * Drawn on the CPU into the staging copy of the frame (not guest memory), so it scales with the picture and
 * needs no pipeline. The compact line ends in a small "F3: settings" hint. 5x7 glyphs, upper case only (lower case is drawn as upper case); bit 4 = left column. */
static const uint8_t font5x7[128][7] = {
    ['0'] = { 0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E }, ['1'] = { 0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E },
    ['2'] = { 0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F }, ['3'] = { 0x1F, 0x02, 0x04, 0x02, 0x01, 0x11, 0x0E },
    ['4'] = { 0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02 }, ['5'] = { 0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E },
    ['6'] = { 0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E }, ['7'] = { 0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08 },
    ['8'] = { 0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E }, ['9'] = { 0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C },
    ['A'] = { 0x0E, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11 }, ['B'] = { 0x1E, 0x11, 0x11, 0x1E, 0x11, 0x11, 0x1E },
    ['C'] = { 0x0E, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0E }, ['D'] = { 0x1C, 0x12, 0x11, 0x11, 0x11, 0x12, 0x1C },
    ['E'] = { 0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F }, ['F'] = { 0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x10 },
    ['G'] = { 0x0E, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0F }, ['H'] = { 0x11, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11 },
    ['I'] = { 0x0E, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E }, ['J'] = { 0x07, 0x02, 0x02, 0x02, 0x02, 0x12, 0x0C },
    ['K'] = { 0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11 }, ['L'] = { 0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F },
    ['M'] = { 0x11, 0x1B, 0x15, 0x15, 0x11, 0x11, 0x11 }, ['N'] = { 0x11, 0x11, 0x19, 0x15, 0x13, 0x11, 0x11 },
    ['O'] = { 0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E }, ['P'] = { 0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10, 0x10 },
    ['Q'] = { 0x0E, 0x11, 0x11, 0x11, 0x15, 0x12, 0x0D }, ['R'] = { 0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11 },
    ['S'] = { 0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E }, ['T'] = { 0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04 },
    ['U'] = { 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E }, ['V'] = { 0x11, 0x11, 0x11, 0x11, 0x11, 0x0A, 0x04 },
    ['W'] = { 0x11, 0x11, 0x11, 0x15, 0x15, 0x15, 0x0A }, ['X'] = { 0x11, 0x11, 0x0A, 0x04, 0x0A, 0x11, 0x11 },
    ['Y'] = { 0x11, 0x11, 0x11, 0x0A, 0x04, 0x04, 0x04 }, ['Z'] = { 0x1F, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1F },
    ['.'] = { 0, 0, 0, 0, 0, 0x0C, 0x0C }, [':'] = { 0, 0x0C, 0x0C, 0, 0x0C, 0x0C, 0 }, [','] = { 0, 0, 0, 0, 0x0C, 0x04, 0x08 },
    ['/'] = { 0, 0x01, 0x02, 0x04, 0x08, 0x10, 0 }, ['-'] = { 0, 0, 0, 0x1F, 0, 0, 0 }, ['+'] = { 0, 0x04, 0x04, 0x1F, 0x04, 0x04, 0 },
    ['('] = { 0x02, 0x04, 0x08, 0x08, 0x08, 0x04, 0x02 }, [')'] = { 0x08, 0x04, 0x02, 0x02, 0x02, 0x04, 0x08 },
    ['%'] = { 0x18, 0x19, 0x02, 0x04, 0x08, 0x13, 0x03 }, ['='] = { 0, 0, 0x1F, 0, 0x1F, 0, 0 }, ['_'] = { 0, 0, 0, 0, 0, 0, 0x1F },
    ['<'] = { 0x02, 0x04, 0x08, 0x10, 0x08, 0x04, 0x02 }, ['>'] = { 0x08, 0x04, 0x02, 0x01, 0x02, 0x04, 0x08 },
};
#define OV_SIZE 0.75f                           /* overlay text size, relative to the original 2 guest pixels per font pixel */
#define OV_SCALE (2.0f * OV_SIZE)               /* image pixels per font pixel at 1x (times the internal resolution); may be fractional */
#define OV_HINT "F3: settings"                 /* after the compact line, at half scale, so the menu can be found */
#define OV_LINES 4
static struct {
    int on;                                     /* 0 hidden, 1 compact (FPS line only), 2 detailed */
    int n;                                      /* lines drawn */
    uint64_t t_us, flips, scenes, frames;       /* at the last sample */
    float game_fps, scene_fps, present_fps;
    char line[OV_LINES][96];
} OV = { .on = -1 };

static void overlay_update(uint64_t presented, uint32_t fbw, uint32_t fbh) {
    uint64_t now = rt_time_us(), flips = display_flip_count(), scenes = gxm_scene_count();
    if (!OV.t_us) { OV.t_us = now; OV.flips = flips; OV.scenes = scenes; OV.frames = presented; }
    double dt = (now - OV.t_us) / 1e6;
    if (dt >= 0.5) {                            /* twice a second, so the numbers are readable */
        OV.game_fps = (float)((flips - OV.flips) / dt);
        OV.scene_fps = (float)((scenes - OV.scenes) / dt);
        OV.present_fps = (float)((presented - OV.frames) / dt);
        OV.t_us = now; OV.flips = flips; OV.scenes = scenes; OV.frames = presented;
    }
    if (OV.on == 1) {                           /* compact: one short line (+ OV_HINT, drawn by overlay_draw) */
        snprintf(OV.line[0], sizeof OV.line[0], "FPS %.1f/%u  %ux ", OV.game_fps, display_fps_target(), gxm_vk_scale());
        OV.n = 1;
        return;
    }
    OV.n = OV_LINES;
    snprintf(OV.line[0], sizeof OV.line[0], "FPS %.1f / %u target  (GXM scenes %.1f/s)", OV.game_fps, display_fps_target(), OV.scene_fps);
    gxm_backend_describe(OV.line[1], sizeof OV.line[1]);
    if (PV.gpu_frame) snprintf(OV.line[2], sizeof OV.line[2], "Present: GPU surface copy, %ux%u (%ux) -> %ux%u, %.1f Hz",
             PV.gpu_w, PV.gpu_h, fbw ? PV.gpu_w / fbw : 1, PV.ext.width, PV.ext.height, OV.present_fps);
    else snprintf(OV.line[2], sizeof OV.line[2], "Present: fb copy + Vulkan blit, %ux%u -> %ux%u, %.1f Hz",
             fbw, fbh, PV.ext.width, PV.ext.height, OV.present_fps);
    snprintf(OV.line[3], sizeof OV.line[3], "F3: settings (overlay, internal resolution %ux)", gxm_vk_scale());
}

/* glyph scale sc = image pixels per font pixel, possibly fractional: font pixel k covers [k*sc, (k+1)*sc) rounded */
static inline int ov_px(float v) { return (int)(v + 0.5f); }
static inline float ov_hint_scale(float sc) { return sc >= 2 ? sc / 2 : 1; }   /* the hint: half size, at least 1 pixel */

/* the overlay's box at glyph scale sc */
static void overlay_box(float sc, int *bw_out, int *bh_out) {
    int bw = 0;
    for (int l = 0; l < OV.n; l++) { int n = ov_px(strlen(OV.line[l]) * 6 * sc); if (n > bw) bw = n; }
    if (OV.on == 1) bw += ov_px(strlen(OV_HINT) * 6 * ov_hint_scale(sc));
    *bw_out = bw + 2 * ov_px(2 * sc); *bh_out = ov_px(OV.n * 9 * sc) + 2 * ov_px(2 * sc);
}

/* draw text at (ox, oy), glyph scale sc, clipped to x1 x y1; returns the x after it */
static int overlay_text(uint8_t *px, uint32_t w, int x1, int y1, int ox, int oy, const char *s, float sc, const uint8_t col[3]) {
    int n = 0;
    for (; *s; s++, n++) {
        const uint8_t *g = font5x7[toupper((unsigned char)*s) & 0x7F];
        const float cx = ox + n * 6 * sc;
        for (int r = 0; r < 7; r++)
            for (int b = 0; b < 5; b++) {
                if (!(g[r] & (0x10 >> b))) continue;
                int xa = ov_px(cx + b * sc), xb = ov_px(cx + (b + 1) * sc), ya = oy + ov_px(r * sc), yb = oy + ov_px((r + 1) * sc);
                for (int y = ya; y < yb && y < y1; y++)
                    for (int x = xa; x < xb && x < x1; x++) {
                        uint8_t *p = px + 4 * ((size_t)y * w + x);
                        p[0] = col[0]; p[1] = col[1]; p[2] = col[2]; p[3] = 255;
                    }
            }
    }
    return ov_px(ox + n * 6 * sc);
}

/* draw the overlay into an RGBA8 image of w x h (row stride w), glyph scale sc */
static void overlay_draw(uint8_t *px, uint32_t w, uint32_t h, float sc) {
    const int pad = ov_px(2 * sc);
    int x1, y1; overlay_box(sc, &x1, &y1);
    if (x1 > (int)w) x1 = (int)w;
    if (y1 > (int)h) y1 = (int)h;
    for (int y = 0; y < y1; y++)                /* darken the box */
        for (int x = 0; x < x1; x++) { uint8_t *p = px + 4 * ((size_t)y * w + x); p[0] = p[0] / 4; p[1] = p[1] / 4; p[2] = p[2] / 4; }
    for (int l = 0; l < OV.n; l++) {
        uint8_t col[3] = { 255, 255, 255 };
        if (l == 0) { col[0] = 120; col[1] = 255; col[2] = 120; }     /* FPS line in green */
        else if (l == OV_LINES - 1) { col[0] = col[1] = col[2] = 150; }  /* hint in grey */
        int ox = overlay_text(px, w, x1, y1, pad, pad + ov_px(l * 9 * sc), OV.line[l], sc, col);
        if (l == 0 && OV.on == 1) {             /* the small grey hint, on the line's baseline */
            const float hs = ov_hint_scale(sc);
            const uint8_t grey[3] = { 150, 150, 150 };
            overlay_text(px, w, x1, y1, ox, pad + ov_px(7 * (sc - hs)), OV_HINT, hs, grey);
        }
    }
}

/* returns 0 if the swapchain must be recreated */
static int present_frame(void) {
    DisplayFb fb; display_get_fb(&fb);
    VKCHECK(vkWaitForFences(PV.dev, 1, &PV.fence, VK_TRUE, UINT64_MAX));
    if (PV.st_pending) {                        /* last frame's readback, with the pad's orientation */
        stream_publish(PV.st_ptr, STREAM_W, STREAM_H, PV.motion_on && PV.motion.valid ? PV.motion.q : 0);
        PV.st_pending = 0;
    }
    uint32_t idx;
    VkResult r = vkAcquireNextImageKHR(PV.dev, PV.sc, UINT64_MAX, PV.acq, VK_NULL_HANDLE, &idx);
    if (r == VK_ERROR_OUT_OF_DATE_KHR) return 0;
    VKCHECK(vkResetFences(PV.dev, 1, &PV.fence));
    int have = fb.base && fb.width && fb.height && fb.width <= 2048 && fb.height <= 2048 && (uint64_t)fb.pitch * fb.height * 4 <= PV.stage_size;
    /* From the lookup to the submit the GXM backend cannot submit (queue lock): the surface's image stays in the layout
     * the lookup saw, and scenes queued after this copy see it finished. */
    QLOCK();
    uint32_t iw = 0, ih = 0;
    /* at 1x guest memory holds the full picture: the CPU copy, as before the presenter shared the device */
    const void *surf = PV.shared && have && gxm_vk_scale() > 1 ? gxm_vk_display_lookup(fb.base, fb.width, fb.height, fb.pitch, &iw, &ih) : 0;
    int ovw = 0, ovh = 0, sc = surf ? (int)(iw / fb.width) : 1;
    if (surf) {                                     /* the backend's scaled image: copied on the GPU */
        if (iw != PV.fbw || ih != PV.fbh) create_fb_image(iw, ih);
        if (OV.on) {                                /* the overlay's box alone, at the image's scale, over a dark fill */
            overlay_box(OV_SCALE * sc, &ovw, &ovh);
            if (ovw > (int)iw) ovw = (int)iw;
            if (ovh > (int)ih) ovh = (int)ih;
            if ((uint64_t)ovw * ovh * 4 <= PV.stage_size) {
                memset(PV.stage_ptr, 0x30, (size_t)ovw * ovh * 4);
                overlay_draw(PV.stage_ptr, (uint32_t)ovw, (uint32_t)ovh, OV_SCALE * sc);
            } else ovw = ovh = 0;
        }
        if (!PV.gpu_frame || iw != PV.gpu_w || ih != PV.gpu_h)
            rt_log("presenter: framebuffer %08x %ux%u shown from the GXM backend's %ux%u image", fb.base, fb.width, fb.height, iw, ih);
        PV.gpu_frame = 1; PV.gpu_w = iw; PV.gpu_h = ih;
    } else if (have) {
        PV.gpu_frame = 0;
        if (fb.width != PV.fbw || fb.height != PV.fbh) create_fb_image(fb.width, fb.height);
        for (uint32_t y = 0; y < fb.height; y++)        /* A8B8G8R8 in memory = R,G,B,A bytes */
            memcpy((uint8_t *)PV.stage_ptr + (size_t)y * fb.width * 4, g_mem + fb.base + (size_t)y * fb.pitch * 4, (size_t)fb.width * 4);
        if (OV.on) overlay_draw(PV.stage_ptr, fb.width, fb.height, OV_SCALE);
    }
    uint32_t srcw = surf ? iw : fb.width, srch = surf ? ih : fb.height;
    VkCommandBufferBeginInfo bb = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    VKCHECK(vkBeginCommandBuffer(PV.cb, &bb));
    VkImage sw = PV.img[idx];
    barrier(sw, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
    VkClearColorValue black = { .float32 = { 0, 0, 0, 1 } };
    VkImageSubresourceRange rr = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    vkCmdClearColorImage(PV.cb, sw, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &rr);
    if (have) {
        barrier(PV.fbimg, PV.fb_init ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
        if (surf) {
            gxm_vk_display_copy(surf, PV.cb, PV.fbimg);
            if (ovw && ovh) {
                barrier(PV.fbimg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
                VkBufferImageCopy oc = { .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .imageExtent = { (uint32_t)ovw, (uint32_t)ovh, 1 } };
                vkCmdCopyBufferToImage(PV.cb, PV.stage, PV.fbimg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &oc);
            }
        } else {
            VkBufferImageCopy bic = { .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .imageExtent = { fb.width, fb.height, 1 } };
            vkCmdCopyBufferToImage(PV.cb, PV.stage, PV.fbimg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bic);
        }
        barrier(PV.fbimg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        PV.fb_init = 1;
        /* aspect-fit */
        float sx = (float)PV.ext.width / srcw, sy = (float)PV.ext.height / srch, s = sx < sy ? sx : sy;
        int32_t dw = (int32_t)(srcw * s), dh = (int32_t)(srch * s);
        int32_t ox = ((int32_t)PV.ext.width - dw) / 2, oy = ((int32_t)PV.ext.height - dh) / 2;
        VkImageBlit bl = { .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .srcOffsets = { { 0, 0, 0 }, { (int32_t)srcw, (int32_t)srch, 1 } },
            .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .dstOffsets = { { ox, oy, 0 }, { ox + dw, oy + dh, 1 } } };
        vkCmdBlitImage(PV.cb, PV.fbimg, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, sw, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bl, VK_FILTER_LINEAR);
        if (PV.streaming && stream_wanted()) {     /* NOVA_STREAM: the same picture at STREAM_W x STREAM_H, read back */
            barrier(PV.stimg, PV.st_init ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED,
                    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
            VkImageBlit sbl = { .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .srcOffsets = { { 0, 0, 0 }, { (int32_t)srcw, (int32_t)srch, 1 } },
                .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .dstOffsets = { { 0, 0, 0 }, { STREAM_W, STREAM_H, 1 } } };
            vkCmdBlitImage(PV.cb, PV.fbimg, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, PV.stimg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &sbl, VK_FILTER_LINEAR);
            barrier(PV.stimg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
            PV.st_init = 1;
            VkBufferImageCopy rc = { .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .imageExtent = { STREAM_W, STREAM_H, 1 } };
            vkCmdCopyImageToBuffer(PV.cb, PV.stimg, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, PV.stbuf, 1, &rc);
            VkMemoryBarrier hb = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT };
            vkCmdPipelineBarrier(PV.cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &hb, 0, 0, 0, 0);
            PV.st_pending = 1;
        }
    }
    if (!menu_record(PV.cb, idx))               /* the menu's render pass ends in PRESENT_SRC itself */
        barrier(sw, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_ACCESS_TRANSFER_WRITE_BIT, 0);
    VKCHECK(vkEndCommandBuffer(PV.cb));
    VkPipelineStageFlags ws = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .waitSemaphoreCount = 1, .pWaitSemaphores = &PV.acq, .pWaitDstStageMask = &ws,
        .commandBufferCount = 1, .pCommandBuffers = &PV.cb, .signalSemaphoreCount = 1, .pSignalSemaphores = &PV.done };
    VKCHECK(vkQueueSubmit(PV.q, 1, &si, PV.fence));
    VkPresentInfoKHR pi = { .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, .waitSemaphoreCount = 1, .pWaitSemaphores = &PV.done,
        .swapchainCount = 1, .pSwapchains = &PV.sc, .pImageIndices = &idx };
    r = vkQueuePresentKHR(PV.q, &pi);
    QUNLOCK();
    return !(r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_SUBOPTIMAL_KHR);
}

/* ------------------------------------------------------------------ input */
static SDL_Gamepad *pad;
static uint32_t key_buttons(uint32_t *ext) {
    const bool *k = SDL_GetKeyboardState(0);
    static const struct { SDL_Scancode sc; uint32_t bit; } map[] = {
        { SDL_SCANCODE_UP, 0x10 }, { SDL_SCANCODE_RIGHT, 0x20 }, { SDL_SCANCODE_DOWN, 0x40 }, { SDL_SCANCODE_LEFT, 0x80 },
        { SDL_SCANCODE_Q, 0x100 }, { SDL_SCANCODE_W, 0x200 }, { SDL_SCANCODE_S, 0x1000 }, { SDL_SCANCODE_X, 0x2000 },
        { SDL_SCANCODE_Z, 0x4000 }, { SDL_SCANCODE_A, 0x8000 }, { SDL_SCANCODE_RETURN, 0x8 }, { SDL_SCANCODE_BACKSPACE, 0x1 } };
    uint32_t b = 0;
    for (size_t i = 0; i < sizeof map / sizeof *map; i++) if (k[map[i].sc]) b |= map[i].bit;
    static const struct { SDL_Scancode sc; uint32_t bit; } xmap[] = {   /* PS TV extras: L2, R2, L3, R3 */
        { SDL_SCANCODE_E, 0x100 }, { SDL_SCANCODE_R, 0x200 }, { SDL_SCANCODE_C, 0x2 }, { SDL_SCANCODE_V, 0x4 } };
    *ext = 0;
    for (size_t i = 0; i < sizeof xmap / sizeof *xmap; i++) if (k[xmap[i].sc]) *ext |= xmap[i].bit;
    return b;
}
static uint8_t axis(Sint16 v) { return (uint8_t)((v + 32768) >> 8); }
static void update_input(void) {
    InputState s = { .lx = 128, .ly = 128, .rx = 128, .ry = 128 };
    s.buttons = menu_wants_keyboard() ? 0 : key_buttons(&s.ext);
    if (menu_wants_keyboard()) s.ext = 0;
    pthread_mutex_lock(&in_m);                   /* typing a name must not press Z/X/A/S/Enter... */
    if (TX.kb_mute) { if (!TX.want && !s.buttons && !s.ext) TX.kb_mute = 0; s.buttons = 0; s.ext = 0; }
    pthread_mutex_unlock(&in_m);
    if (pad) {
        static const struct { SDL_GamepadButton b; uint32_t bit; } map[] = {
            { SDL_GAMEPAD_BUTTON_DPAD_UP, 0x10 }, { SDL_GAMEPAD_BUTTON_DPAD_RIGHT, 0x20 }, { SDL_GAMEPAD_BUTTON_DPAD_DOWN, 0x40 },
            { SDL_GAMEPAD_BUTTON_DPAD_LEFT, 0x80 }, { SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, 0x100 }, { SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, 0x200 },
            { SDL_GAMEPAD_BUTTON_NORTH, 0x1000 }, { SDL_GAMEPAD_BUTTON_EAST, 0x2000 }, { SDL_GAMEPAD_BUTTON_SOUTH, 0x4000 },
            { SDL_GAMEPAD_BUTTON_WEST, 0x8000 }, { SDL_GAMEPAD_BUTTON_START, 0x8 }, { SDL_GAMEPAD_BUTTON_BACK, 0x1 } };
        for (size_t i = 0; i < sizeof map / sizeof *map; i++) if (SDL_GetGamepadButton(pad, map[i].b)) s.buttons |= map[i].bit;
        /* PS TV extras: the triggers are L2/R2 (pressed past half, released below a quarter), the stick clicks L3/R3 */
        static int trig[2];
        for (int t = 0; t < 2; t++) {
            Sint16 v = SDL_GetGamepadAxis(pad, t ? SDL_GAMEPAD_AXIS_RIGHT_TRIGGER : SDL_GAMEPAD_AXIS_LEFT_TRIGGER);
            trig[t] = trig[t] ? v > 8192 : v > 16384;
            if (trig[t]) s.ext |= t ? 0x200 : 0x100;
        }
        if (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_LEFT_STICK)) s.ext |= 0x2;
        if (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_RIGHT_STICK)) s.ext |= 0x4;
        s.lx = axis(SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFTX)); s.ly = axis(SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFTY));
        s.rx = axis(SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHTX)); s.ry = axis(SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHTY));
    }
    float mx, my;
    if ((SDL_GetMouseState(&mx, &my) & SDL_BUTTON_LMASK) && !menu_wants_mouse()) {          /* window → 960×544 picture → panel units */
        int ww, wh; SDL_GetWindowSize(PV.win, &ww, &wh);
        float k = (float)ww / 960 < (float)wh / 544 ? (float)ww / 960 : (float)wh / 544;
        float px = (mx - (ww - 960 * k) / 2) / k, py = (my - (wh - 544 * k) / 2) / k;
        if (px >= 0 && py >= 0 && px < 960 && py < 544) {
            s.ntouch = 1; s.touch[0].id = 1;
            s.touch[0].x = (uint16_t)(px * 2); s.touch[0].y = (uint16_t)(py * 2);
        }
    }
    if (PV.streaming) stream_merge_input(&s);   /* a page's gamepad (NOVA_STREAM, POST /input) */
    pthread_mutex_lock(&in_m); in_state = s; pthread_mutex_unlock(&in_m);
}

/* ------------------------------------------------------------------ settings (settings.h, for the F3 menu) */
int present_overlay_mode(void) { return OV.on < 0 ? 1 : OV.on; }
void present_set_overlay(int mode) { OV.on = mode < 0 ? 0 : mode > 2 ? 2 : mode; OV.t_us = 0; }
int present_fullscreen(void) { return PV.win && (SDL_GetWindowFlags(PV.win) & SDL_WINDOW_FULLSCREEN) != 0; }
void present_set_fullscreen(int on) {
    if (!PV.win) return;
    if (!SDL_SetWindowFullscreen(PV.win, on != 0)) rt_log("fullscreen: %s", SDL_GetError());
    else rt_log("fullscreen %s", on ? "on" : "off");
}
int present_shares_device(void) { return PV.shared; }

/* NOVA_STREAM: the pad's motion sensors run only while a page is watching (they cost battery and USB/BT traffic) */
static void motion_update(void) {
    int want = PV.streaming && pad && stream_wanted() &&
               SDL_GamepadHasSensor(pad, SDL_SENSOR_GYRO) && SDL_GamepadHasSensor(pad, SDL_SENSOR_ACCEL);
    if (want == PV.motion_on) return;
    if (pad) {
        SDL_SetGamepadSensorEnabled(pad, SDL_SENSOR_GYRO, want);
        SDL_SetGamepadSensorEnabled(pad, SDL_SENSOR_ACCEL, want);
    }
    motion_reset(&PV.motion);
    PV.motion_on = want;
    rt_log("stream: gamepad motion sensors %s", want ? "on" : "off");
}

/* ------------------------------------------------------------------ main loop (process main thread) */
static void *join_main(void *arg) { pthread_join(((GThread *)arg)->host, 0); exit(0); }

void present_main(GThread *guest_main) {
    if (getenv("NOVA_HEADLESS")) { pthread_join(guest_main->host, 0); return; }
    pthread_t j; pthread_create(&j, 0, join_main, guest_main);
    /* NOVA_STREAM: the page is in front, so keep reading the pad (buttons, sensors) while this window is not */
    { const char *e = getenv("NOVA_STREAM"); if (e && *e && *e != '0') SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1"); }
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD)) rt_fatal(0, "SDL_Init: %s", SDL_GetError());
    if (!SDL_Vulkan_LoadLibrary("/opt/homebrew/lib/libMoltenVK.dylib") && !SDL_Vulkan_LoadLibrary(0))
        rt_fatal(0, "SDL_Vulkan_LoadLibrary: %s", SDL_GetError());
    PV.win = SDL_CreateWindow("Phantasy Star Nova (recompiled)", 960, 544, SDL_WINDOW_VULKAN | SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY);
    if (!PV.win) rt_fatal(0, "SDL_CreateWindow: %s", SDL_GetError());
    vk_init();
    display_init();
    uint64_t last = 0, frames = 0, t0 = rt_time_us();
    { const char *e = getenv("NOVA_OVERLAY"); OV.on = e && *e == '0' ? 0 : e && *e == '2' ? 2 : 1; }
    { const char *e = getenv("NOVA_FULLSCREEN"); if (e && *e && *e != '0') present_set_fullscreen(1); }
    for (;;) {
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            if (e.type == SDL_EVENT_QUIT) { rt_log("window closed"); QLOCK(); vkDeviceWaitIdle(PV.dev); _exit(0); }
            menu_event(&e);
            if (e.type == SDL_EVENT_GAMEPAD_ADDED && !pad) {
                pad = SDL_OpenGamepad(e.gdevice.which);
                if (pad) rt_log("gamepad: %s%s", SDL_GetGamepadName(pad), SDL_GamepadHasSensor(pad, SDL_SENSOR_GYRO) ? " (gyro)" : "");
            }
            if (e.type == SDL_EVENT_GAMEPAD_REMOVED && pad && e.gdevice.which == SDL_GetGamepadID(pad)) {
                SDL_CloseGamepad(pad); pad = 0; PV.motion_on = 0; rt_log("gamepad removed");
            }
            if (e.type == SDL_EVENT_GAMEPAD_SENSOR_UPDATE && PV.motion_on) {
                if (e.gsensor.sensor == SDL_SENSOR_GYRO) motion_gyro(&PV.motion, e.gsensor.data, e.gsensor.sensor_timestamp);
                else if (e.gsensor.sensor == SDL_SENSOR_ACCEL) motion_accel(&PV.motion, e.gsensor.data, e.gsensor.sensor_timestamp);
            }
            if (e.type == SDL_EVENT_KEY_DOWN && e.key.scancode == SDL_SCANCODE_F3 && !e.key.repeat) {
                menu_toggle();
                rt_log("settings menu %s (F3)", menu_visible() ? "open" : "closed");
            }
            if (e.type == SDL_EVENT_KEY_DOWN && e.key.scancode == SDL_SCANCODE_F && (e.key.mod & SDL_KMOD_GUI) && !e.key.repeat)
                present_set_fullscreen(!present_fullscreen());
            if (e.type == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED) { QLOCK(); vkDeviceWaitIdle(PV.dev); QUNLOCK(); create_swapchain(); }
            text_event(&e);
        }
        text_sync();
        update_input();
        motion_update();
        {   /* NOVA_INPUT menu steps (fired on the guest thread, applied here) */
            static int menu_done, fs_done;
            pthread_mutex_lock(&in_m); int req = SC.menu_req, fs = SC.fs_req; pthread_mutex_unlock(&in_m);
            for (; menu_done < req; menu_done++) { menu_toggle(); rt_log("settings menu %s (NOVA_INPUT)", menu_visible() ? "open" : "closed"); }
            for (; fs_done < fs; fs_done++) present_set_fullscreen(!present_fullscreen());
        }
        uint64_t vb = display_vblank_count();
        if (vb == last) { SDL_Delay(1); continue; }
        last = vb;
        if (OV.on) { DisplayFb f; display_get_fb(&f); overlay_update(frames, f.width, f.height); }
        menu_frame();
        if (!present_frame()) { QLOCK(); vkDeviceWaitIdle(PV.dev); QUNLOCK(); create_swapchain(); }
        if (++frames % 600 == 0) TRACE("presenter: %llu frames, %.1f fps", (unsigned long long)frames, frames / ((rt_time_us() - t0) / 1e6));
    }
}

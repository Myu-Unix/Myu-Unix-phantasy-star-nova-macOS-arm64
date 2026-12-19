/* Presenter <-> Vulkan GXM backend (gxm_vk.cpp), used for the internal resolution (NOVA_SCALE > 1 or F2, RESEARCH.md §31).
 *
 * At a scale above 1 the picture exists only in the backend's images (guest memory gets the native-size copy), so the
 * presenter runs on the backend's device and copies the displayed surface's image on the GPU.
 */
#pragma once
#include <stdint.h>
#include <vulkan/vulkan.h>
#ifdef __cplusplus
extern "C" {
#endif

/* the current internal resolution: 1 (native), 2 or 4 (NOVA_SCALE at start) */
uint32_t gxm_vk_scale(void);
/* NOVA_INPUT "scale" step: switch between 1x and the starting scale (2x if started at 1x), from the next scene on; returns the new scale.
 * Only shows when the presenter shares the backend's device. */
uint32_t gxm_vk_toggle_scale(void);

/* settings menu: set the internal resolution (1, 2 or 4) from the next scene on */
void gxm_vk_set_scale(uint32_t s);

/* Backend options the settings menu changes at run time (each starts from its NOVA_* variable):
 *   GXM_OPT_DEFER       NOVA_GXM_DEFER       draws held to EndScene (1) or immediate (0); from the next scene on
 *   GXM_OPT_WIDE_LINES  NOVA_GXM_WIDE_LINES  line draws widened at scale > 1 (RESEARCH.md §35)
 *   GXM_OPT_DEPTH_LOAD  NOVA_GXM_DEPTH_LOAD  depth/stencil force-load honoured (RESEARCH.md §28)
 *   GXM_OPT_ANISO       NOVA_ANISO           max anisotropy: 1 (off), 2, 4, 8 or 16 (capped by the device) */
enum { GXM_OPT_DEFER, GXM_OPT_WIDE_LINES, GXM_OPT_DEPTH_LOAD, GXM_OPT_ANISO, GXM_OPT_COUNT };
int gxm_vk_get_option(int opt);
void gxm_vk_set_option(int opt, int value);
/* the device's anisotropy limit, 0 when unsupported or before the backend's device exists */
float gxm_vk_aniso_max(void);

typedef int (*GxmVkSurfaceFn)(VkInstance inst, VkSurfaceKHR *out, void *ud);
typedef struct GxmVkShared { VkInstance inst; VkPhysicalDevice pd; VkDevice dev; VkQueue q; uint32_t qf; } GxmVkShared;
/* Creates the backend's instance with these extensions too, the presenter's surface (make_surface), and a device on a
 * queue family that presents to it, with VK_KHR_swapchain. Call before the first scene (the backend waits for the
 * presenter unless NOVA_HEADLESS). Returns 0 if the backend was initialised already or is disabled: the presenter then makes its own. */
int gxm_vk_init_shared(const char *const *iext, uint32_t niext, GxmVkSurfaceFn make_surface, void *ud, VkSurfaceKHR *surf, GxmVkShared *out);
/* every vkQueueSubmit / vkQueuePresentKHR / vkDeviceWaitIdle on the shared device goes under this lock */
void gxm_vk_queue_lock(void);
void gxm_vk_queue_unlock(void);
/* With the queue lock held: is the framebuffer (addr, width, height, pitch in pixels) a cached 4-byte colour surface
 * whose latest scene has been submitted? Gives the image size (scaled) and returns a token for gxm_vk_display_copy. */
const void *gxm_vk_display_lookup(uint32_t addr, uint32_t w, uint32_t h, uint32_t pitch, uint32_t *iw, uint32_t *ih);
/* With the queue lock still held: records into cb a raw copy (bytes as in guest memory) of that image's level 0 into
 * dst at (0,0), dst in TRANSFER_DST_OPTIMAL. The caller submits cb before releasing the lock. */
void gxm_vk_display_copy(const void *token, VkCommandBuffer cb, VkImage dst);
#ifdef __cplusplus
}
#endif

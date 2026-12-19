/* Settings menu (F3, menu.cpp): Dear ImGui drawn by the presenter (present.c) over its swapchain image. */
#pragma once
#include <stdint.h>
#include <vulkan/vulkan.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef union SDL_Event SDL_Event;

typedef struct MenuVk {
    void *win;                          /* SDL_Window */
    VkInstance inst; VkPhysicalDevice pd; VkDevice dev; VkQueue q; uint32_t qf;
    VkFormat fmt; VkExtent2D ext; uint32_t nimg; VkImage img[8];
} MenuVk;

void menu_attach(const MenuVk *vk);     /* after the presenter's device and first swapchain exist */
void menu_swapchain_release(void);      /* before the swapchain is destroyed (device idle) */
void menu_swapchain(VkImage const *img, uint32_t n, VkExtent2D ext, VkFormat fmt);   /* after it is (re)created */
void menu_toggle(void);                 /* F3; initialises ImGui on first use */
int  menu_visible(void);
int  menu_event(const SDL_Event *e);    /* every SDL event, presenter thread */
int  menu_wants_mouse(void);            /* the pointer is over the menu: no front-touch for the game */
int  menu_wants_keyboard(void);         /* a text field has focus: no keys for the game */
void menu_frame(void);                  /* build the frame (before present_frame) */
/* inside present_frame, after the blit, swapchain image idx in TRANSFER_DST: draws the menu and leaves the image in
 * PRESENT_SRC; returns 1 if it did (the caller then skips its own transition), 0 if nothing was drawn */
int  menu_record(VkCommandBuffer cb, uint32_t idx);
#ifdef __cplusplus
}
#endif

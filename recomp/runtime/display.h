/* Display state shared by the SceDisplay HLE, the GXM HLE and the presenter. */
#pragma once
#include <stdint.h>
typedef struct { uint32_t base, pitch, format, width, height; } DisplayFb;   /* pitch in pixels */
void     display_init(void);
void     display_get_fb(DisplayFb *out);
uint64_t display_vblank_count(void);
unsigned display_fps_target(void);    /* the game's frame-rate target (30 by the game, 60 by default here, NOVA_FPS) */
uint64_t display_flip_count(void);     /* sceDisplaySetFrameBuf calls: the game's frame rate */
void     present_vblank(void);          /* called by the vblank thread after each tick (presenter hook) */

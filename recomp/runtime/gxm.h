/* GXM state shared by the SceGxm HLE (hle_gxm.c) and a rendering backend.
 *
 * Guest-visible structures keep the sizes of the SDK; their contents are this runtime's own layout
 * (documented in hle_gxm.c) except where noted. Opaque objects (context, render target, programs, sync
 * objects, shader patcher) are host structs behind guest handles (gxm_handle_*).
 */
#pragma once
#include <stdint.h>

/* SceGxmProgram (GXP) header fields used by the runtime (offsets checked on the game's own shaders) */
#define GXP_TYPE_FLAGS        0x14     /* bit 0: 1 = fragment program */
#define GXP_PARAM_COUNT       0x24
#define GXP_PARAM_OFFSET      0x28     /* relative to this field */
#define GXP_DEFAULT_UB_COUNT  0x64     /* default uniform buffer size in 32-bit words */
/* SceGxmProgramParameter (16 bytes): s32 name_offset (from the parameter); u16 bits: category 0-3,
 * type 4-7, component_count 8-11, container_index 12-15; u8 semantic; u8 semantic_index (low 4 bits);
 * u32 array_size; s32 resource_index */

typedef struct GxmVertexProgram {
    uint32_t gxp;                       /* guest address of the GXP */
    uint32_t nattr, nstream;
    struct { uint16_t stream, offset; uint8_t format, comps; uint16_t reg; } attr[16];
    struct { uint16_t stride, index_source; } stream[16];
} GxmVertexProgram;

typedef struct GxmFragmentProgram {
    uint32_t gxp;                       /* 0 for the mask-update program */
    uint32_t output_format, msaa;
    uint8_t  blend[4];                  /* SceGxmBlendInfo as given (colorMask; func/factor nibbles) */
    int      has_blend, mask_update;
} GxmFragmentProgram;

typedef struct GxmState {               /* draw state of a context */
    uint32_t vprog, fprog;              /* handles */
    uint32_t vstream[16];
    uint32_t vtex[16][4], ftex[16][4];  /* SceGxmTexture copies */
    uint32_t vub[16], fub[16];          /* uniform buffer addresses */
    uint32_t vdefub, fdefub;            /* default uniform buffers */
    float    viewport[6];               /* xOffset, xScale, yOffset, yScale, zOffset, zScale */
    uint32_t viewport_enable;
    uint32_t region_mode, region[4];
    uint32_t cull, two_sided;
    uint32_t depth_func[2], depth_write[2], polygon_mode[2], frag_enable[2];
    int32_t  depth_bias[2][2];
    uint32_t stencil_func[2][6], stencil_ref[2];   /* func, sfail, zfail, zpass, compareMask, writeMask */
} GxmState;

typedef struct GxmScene {               /* BeginScene parameters */
    uint32_t flags, render_target, color_surface, depth_surface;
    uint32_t color[4];                  /* format, width, height, stride (pixels) */
    uint32_t color_data;
    uint32_t depth_data, stencil_data, depth_format;
    uint32_t valid_region;              /* guest SceGxmValidRegion * (0 = whole target) */
} GxmScene;

/* backend hooks: the null backend ignores them */
void gxm_backend_begin_scene(const GxmScene *s);
void gxm_backend_draw(const GxmState *st, uint32_t prim, uint32_t index_type, uint32_t indices, uint32_t count, uint32_t instances);
void gxm_backend_end_scene(const GxmScene *s);
/* the default uniform ring is about to wrap: a backend that holds draws until the scene ends (gxm_vk.cpp,
 * NOVA_GXM_DEFER) draws them now, before their uniforms are overwritten */
void gxm_backend_flush(void);
/* the CPU (sceGxmTransfer*) wrote guest bytes [addr, addr+size): a backend that caches textures re-checks the ones
 * overlapping it. Called from any thread, inside or outside a scene. */
void gxm_backend_mem_written(uint32_t addr, uint32_t size);
/* scenes run asynchronously (gxm_vk.cpp, NOVA_GXM_ASYNC): EndScene returns before the GPU is done, and the colour
 * surface reaches guest memory later. This waits until every scene ended so far is in guest memory. Called before the
 * display queue shows a buffer, by sceGxmFinish/NotificationWait and before CPU transfers. Any thread. */
void gxm_backend_sync(void);
/* one line naming the rendering path in use (overlay); the null backend's says so */
void gxm_backend_describe(char *out, unsigned cap);
unsigned long long gxm_scene_count(void);   /* sceGxmEndScene calls so far */
void *gxm_handle_get(uint32_t handle, int type);
enum { GH_CONTEXT = 1, GH_RENDER_TARGET, GH_SYNC, GH_PATCHER, GH_PROGRAM_ID, GH_VPROG, GH_FPROG };

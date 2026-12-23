/* NOVA_STREAM=port: serve the displayed frames over HTTP on 127.0.0.1:port (stream.c). */
#pragma once
#include <stdint.h>
#include "input.h"

#define STREAM_W 960
#define STREAM_H 544

/* starts the server if NOVA_STREAM is set; returns 1 when streaming is on */
int stream_init(void);
/* is any client connected? (the presenter skips the GPU readback otherwise) */
int stream_wanted(void);
/* hand a frame (RGBA8, w*h*4 bytes, tightly packed) to the connected clients; copied, the caller keeps rgba.
 * q: the gamepad's orientation (motion.h, x y z w) sent along with the frame, or NULL when there is none */
void stream_publish(const void *rgba, uint32_t w, uint32_t h, const float *q);
/* POST /input from a page: OR its buttons into s, and take its sticks where they are off centre */
void stream_merge_input(InputState *s);

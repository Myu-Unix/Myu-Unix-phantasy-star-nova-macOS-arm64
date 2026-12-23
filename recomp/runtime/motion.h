/* Gamepad orientation from its gyroscope and accelerometer (motion.c), for NOVA_STREAM pages.
 *
 * Axes as SDL3 gives them for a pad held in front of you: +X right, +Y up, +Z towards the player
 * (the same as three.js world axes with the camera on +Z). Gyro in rad/s, accel in m/s^2 including gravity
 * (+9.8 on the axis pointing up at rest). The orientation is a unit quaternion taking pad axes to world axes;
 * world "up" is fixed by gravity, the heading (yaw) is relative to where the estimate started and drifts slowly.
 */
#pragma once
#include <stdint.h>

typedef struct {
    float q[4];                 /* x, y, z, w */
    uint64_t gyro_ts, accel_ts; /* last sample times, ns */
    int valid;                  /* set by the first accelerometer sample */
} Motion;

void motion_reset(Motion *m);
void motion_gyro(Motion *m, const float w[3], uint64_t ts_ns);
void motion_accel(Motion *m, const float a[3], uint64_t ts_ns);

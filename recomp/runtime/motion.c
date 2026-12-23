/* Complementary filter: integrate the gyro, pull the estimated "up" toward the measured gravity a little per sample. */
#include "motion.h"
#include <math.h>
#include <string.h>

#define GRAVITY 9.80665f
#define ACCEL_GAIN 0.6f         /* correction rate toward gravity, 1/s (time constant ~1.7 s) */

static void qmul(const float a[4], const float b[4], float o[4]) {     /* o = a * b, (x, y, z, w) */
    float r[4] = {
        a[3] * b[0] + a[0] * b[3] + a[1] * b[2] - a[2] * b[1],
        a[3] * b[1] - a[0] * b[2] + a[1] * b[3] + a[2] * b[0],
        a[3] * b[2] + a[0] * b[1] - a[1] * b[0] + a[2] * b[3],
        a[3] * b[3] - a[0] * b[0] - a[1] * b[1] - a[2] * b[2] };
    memcpy(o, r, sizeof r);
}
static void qnorm(float q[4]) {
    float n = sqrtf(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
    if (n < 1e-9f) { q[0] = q[1] = q[2] = 0; q[3] = 1; return; }
    for (int i = 0; i < 4; i++) q[i] /= n;
}
/* rotation by the vector v (axis * angle, radians) */
static void qexp(const float v[3], float o[4]) {
    float th = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    float s = th > 1e-9f ? sinf(th / 2) / th : 0.5f;
    o[0] = v[0] * s; o[1] = v[1] * s; o[2] = v[2] * s; o[3] = cosf(th / 2);
}
/* rotate v by the inverse of q (world → pad) */
static void qrot_inv(const float q[4], const float v[3], float o[3]) {
    float qi[4] = { -q[0], -q[1], -q[2], q[3] }, p[4] = { v[0], v[1], v[2], 0 }, t[4];
    qmul(qi, p, t); qmul(t, q, t);
    o[0] = t[0]; o[1] = t[1]; o[2] = t[2];
}
/* body-frame rotation step: q = q * exp(v) */
static void step(Motion *m, const float v[3]) {
    float d[4]; qexp(v, d); qmul(m->q, d, m->q); qnorm(m->q);
}

void motion_reset(Motion *m) { memset(m, 0, sizeof *m); m->q[3] = 1; }

void motion_gyro(Motion *m, const float w[3], uint64_t ts) {
    if (m->valid && m->gyro_ts && ts > m->gyro_ts) {
        float dt = (float)((ts - m->gyro_ts) * 1e-9);
        if (dt > 0.05f) dt = 0.05f;             /* a gap (sensor just enabled, lost packets): do not jump */
        float v[3] = { w[0] * dt, w[1] * dt, w[2] * dt };
        step(m, v);
    }
    m->gyro_ts = ts;
}

void motion_accel(Motion *m, const float a[3], uint64_t ts) {
    float n = sqrtf(a[0] * a[0] + a[1] * a[1] + a[2] * a[2]);
    if (n < 1e-3f) return;
    float am[3] = { a[0] / n, a[1] / n, a[2] / n };
    if (!m->valid) {                            /* start from the measured tilt: the rotation taking am to world up */
        float up[3] = { 0, 1, 0 }, c[3] = { am[1] * up[2] - am[2] * up[1], am[2] * up[0] - am[0] * up[2], am[0] * up[1] - am[1] * up[0] };
        float d = am[1];                        /* dot(am, up) */
        m->q[0] = c[0]; m->q[1] = c[1]; m->q[2] = c[2]; m->q[3] = 1 + d;
        if (m->q[3] < 1e-6f) { m->q[0] = 1; m->q[1] = m->q[2] = m->q[3] = 0; }  /* upside down: half turn about X */
        qnorm(m->q);
        m->valid = 1; m->accel_ts = ts;
        return;
    }
    float dt = m->accel_ts && ts > m->accel_ts ? (float)((ts - m->accel_ts) * 1e-9) : 0;
    m->accel_ts = ts;
    if (dt > 0.05f) dt = 0.05f;
    if (n < 0.7f * GRAVITY || n > 1.3f * GRAVITY) return;   /* shaken: gravity is not what it measures */
    /* predicted up in pad axes; rotating it about (u x am) moves it toward am, so the body step is the opposite turn */
    float u[3], wup[3] = { 0, 1, 0 };
    qrot_inv(m->q, wup, u);
    float c[3] = { u[1] * am[2] - u[2] * am[1], u[2] * am[0] - u[0] * am[2], u[0] * am[1] - u[1] * am[0] };
    float k = -ACCEL_GAIN * dt;
    float v[3] = { c[0] * k, c[1] * k, c[2] * k };
    step(m, v);
}

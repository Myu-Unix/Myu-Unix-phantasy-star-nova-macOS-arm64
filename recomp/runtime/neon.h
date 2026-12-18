/* ARMv7 Advanced SIMD (NEON) semantics on top of arm64 NEON intrinsics.
 *
 * Included by cpu.h. Lifted code works on `V` (uint8x16_t). A D-register operand is loaded into the
 * low half (high half zero) and only the low half is written back, so lane-wise ops are written
 * once for both the D and the Q form. Register file: d<n> = c->f.du[n], q<n> = d<2n>:d<2n+1>.
 *
 * ARMv7 NEON floating point always uses the "standard FPSCR value", whatever FPSCR says:
 *   - flush-to-zero: denormal inputs are treated as +-0, and results that are tiny *before
 *     rounding* become +-0 (so a result that rounds up to FLT_MIN is still flushed);
 *   - default NaN: any NaN result is 0x7FC00000;
 *   - round to nearest; no cumulative exception flags are modelled here (nor QC for vqmovn).
 * arm64 with FPCR = 0 (the host default) does neither, so every float op below flushes its inputs
 * (NFI), computes, then fixes its output (NFO / NFO_EDGE). VRECPS/VRSQRTS are *unfused* on ARMv7
 * (ARMv8 FRECPS/FRSQRTS are fused), so they are built from separate mul and sub.
 */
#pragma once
#include <arm_neon.h>

typedef uint8x16_t V;

/* ---- register access ---- */
static inline V VR(Cpu *c, int d, int q) {
    if (q) { V v; memcpy(&v, &c->f.du[d], 16); return v; }
    return vcombine_u8(vcreate_u8(c->f.du[d]), vdup_n_u8(0));
}
static inline void VW(Cpu *c, int d, int q, V v) {
    if (q) memcpy(&c->f.du[d], &v, 16);
    else c->f.du[d] = vgetq_lane_u64(vreinterpretq_u64_u8(v), 0);
}
/* scalar operand d<d>[i] (32-bit) broadcast to all lanes */
static inline V VS32(Cpu *c, int d, int i) { return vreinterpretq_u8_u32(vdupq_n_u32(c->f.su[2 * d + i])); }
static inline V VS16(Cpu *c, int d, int i) { uint16_t h; memcpy(&h, (uint8_t *)&c->f.du[d] + 2 * i, 2); return vreinterpretq_u8_u16(vdupq_n_u16(h)); }
static inline V VIMM(uint64_t lo) { return vreinterpretq_u8_u64(vdupq_n_u64(lo)); }

/* ---- typed views ---- */
#define AS_u8(x)  (x)
#define AS_s8(x)  vreinterpretq_s8_u8(x)
#define AS_u16(x) vreinterpretq_u16_u8(x)
#define AS_s16(x) vreinterpretq_s16_u8(x)
#define AS_u32(x) vreinterpretq_u32_u8(x)
#define AS_s32(x) vreinterpretq_s32_u8(x)
#define AS_u64(x) vreinterpretq_u64_u8(x)
#define AS_s64(x) vreinterpretq_s64_u8(x)
#define AS_f32(x) vreinterpretq_f32_u8(x)
#define FROM_u8(x)  (x)
#define FROM_s8(x)  vreinterpretq_u8_s8(x)
#define FROM_u16(x) vreinterpretq_u8_u16(x)
#define FROM_s16(x) vreinterpretq_u8_s16(x)
#define FROM_u32(x) vreinterpretq_u8_u32(x)
#define FROM_s32(x) vreinterpretq_u8_s32(x)
#define FROM_u64(x) vreinterpretq_u8_u64(x)
#define FROM_s64(x) vreinterpretq_u8_s64(x)
#define FROM_f32(x) vreinterpretq_u8_f32(x)

/* ---- standard-FPSCR float helpers ---- */
static inline float32x4_t NFI(V x) {                       /* flush denormal inputs to signed zero */
#ifdef NEON_TEST_NO_FTZ
    return AS_f32(x);
#endif
    uint32x4_t u = AS_u32(x);
    uint32x4_t den = vceqzq_u32(vandq_u32(u, vdupq_n_u32(0x7f800000u)));
    return vreinterpretq_f32_u32(vbslq_u32(den, vandq_u32(u, vdupq_n_u32(0x80000000u)), u));
}
static inline V NFO(float32x4_t r) {                       /* flush denormal outputs, default NaN */
    uint32x4_t u = vreinterpretq_u32_f32(r);
    uint32x4_t den = vceqzq_u32(vandq_u32(u, vdupq_n_u32(0x7f800000u)));
    u = vbslq_u32(den, vandq_u32(u, vdupq_n_u32(0x80000000u)), u);
#ifdef NEON_TEST_NO_DN
    return FROM_u32(u);
#endif
    uint32x4_t nan = vmvnq_u32(vceqq_f32(r, r));
    return FROM_u32(vbslq_u32(nan, vdupq_n_u32(0x7fc00000u), u));
}
/* Like NFO, but also flushes results that were tiny before rounding and rounded up to +-FLT_MIN.
 * Rare, so it is a scalar slow path. For add/sub/mul of flushed f32 inputs the double result is exact
 * whenever |result| is near FLT_MIN, so it tells which side of FLT_MIN the exact value was. */
enum { NOP_ADD, NOP_SUB, NOP_MUL };
static inline V NFO_EDGE(float32x4_t r, float32x4_t a, float32x4_t b, int op) {
#ifdef NEON_TEST_NO_EDGE
    return NFO(r);
#endif
    uint32x4_t edge = vceqq_u32(vandq_u32(vreinterpretq_u32_f32(r), vdupq_n_u32(0x7fffffffu)), vdupq_n_u32(0x00800000u));
    if (__builtin_expect(vmaxvq_u32(edge) != 0, 0)) {
        float ra[4], aa[4], ba[4];
        vst1q_f32(ra, r); vst1q_f32(aa, a); vst1q_f32(ba, b);
        for (int i = 0; i < 4; i++) {
            double x = op == NOP_ADD ? (double)aa[i] + ba[i] : op == NOP_SUB ? (double)aa[i] - ba[i] : (double)aa[i] * ba[i];
            if (fabs(x) < 0x1p-126) ra[i] = copysignf(0.0f, ra[i]);
        }
        r = vld1q_f32(ra);
    }
    return NFO(r);
}
static inline V NF_ADD(V a, V b) { float32x4_t x = NFI(a), y = NFI(b); return NFO_EDGE(vaddq_f32(x, y), x, y, NOP_ADD); }
static inline V NF_SUB(V a, V b) { float32x4_t x = NFI(a), y = NFI(b); return NFO_EDGE(vsubq_f32(x, y), x, y, NOP_SUB); }
static inline V NF_MUL(V a, V b) { float32x4_t x = NFI(a), y = NFI(b); return NFO_EDGE(vmulq_f32(x, y), x, y, NOP_MUL); }
static inline V NF_MLA(V d, V a, V b) { return NF_ADD(d, NF_MUL(a, b)); }   /* unfused: two roundings */
static inline V NF_MLS(V d, V a, V b) { return NF_SUB(d, NF_MUL(a, b)); }
static inline V NF_NEG(V a) { return veorq_u8(a, VIMM(0x8000000080000000ull)); }   /* sign-bit ops: no flush */
static inline V NF_ABS(V a) { return vbicq_u8(a, VIMM(0x8000000080000000ull)); }
static inline V NF_MAX(V a, V b) { return NFO(vmaxq_f32(NFI(a), NFI(b))); }
static inline V NF_MIN(V a, V b) { return NFO(vminq_f32(NFI(a), NFI(b))); }
static inline V NF_CEQ(V a, V b) { return FROM_u32(vceqq_f32(NFI(a), NFI(b))); }
static inline V NF_CGE(V a, V b) { return FROM_u32(vcgeq_f32(NFI(a), NFI(b))); }
static inline V NF_CGT(V a, V b) { return FROM_u32(vcgtq_f32(NFI(a), NFI(b))); }
static inline V NF_ACGE(V a, V b) { return FROM_u32(vcageq_f32(NFI(a), NFI(b))); }
static inline V NF_ACGT(V a, V b) { return FROM_u32(vcagtq_f32(NFI(a), NFI(b))); }
/* vpadd.f32 Dd, Dn, Dm: Dd = [n0+n1, m0+m1] (D form only) */
static inline V NF_PADD(V n, V m) {
    uint32x4_t x = vcombine_u32(vget_low_u32(AS_u32(n)), vget_low_u32(AS_u32(m)));   /* n0 n1 m0 m1 */
    return NF_ADD(FROM_u32(vuzp1q_u32(x, x)), FROM_u32(vuzp2q_u32(x, x)));
}
/* Estimates: same 8-bit tables on ARMv7 and ARMv8 (validated against Unicorn by the NEON fuzzer). */
static inline V NF_RECPE(V a) { return NFO(vrecpeq_f32(NFI(a))); }
static inline V NF_RSQRTE(V a) { return NFO(vrsqrteq_f32(NFI(a))); }
static inline V NU_RECPE(V a) { return FROM_u32(vrecpeq_u32(AS_u32(a))); }
static inline V NU_RSQRTE(V a) { return FROM_u32(vrsqrteq_u32(AS_u32(a))); }
/* vrecps: 2 - a*b; vrsqrts: (3 - a*b) / 2; inf*0 gives exactly 2 / 1.5 */
static inline V NF_RSTEP(V a, V b, float k, int halve) {
    float32x4_t x = NFI(a), y = NFI(b);
    uint32x4_t infz = vorrq_u32(vandq_u32(vceqq_f32(vabsq_f32(x), vdupq_n_f32(INFINITY)), vceqzq_f32(y)),
                                vandq_u32(vceqq_f32(vabsq_f32(y), vdupq_n_f32(INFINITY)), vceqzq_f32(x)));
    float32x4_t p = AS_f32(NF_MUL(a, b));
    float32x4_t r = AS_f32(NF_SUB(FROM_f32(vdupq_n_f32(k)), FROM_f32(p)));
    if (halve) r = AS_f32(NF_MUL(FROM_f32(r), FROM_f32(vdupq_n_f32(0.5f))));
    r = vbslq_f32(infz, vdupq_n_f32(halve ? 1.5f : 2.0f), r);
    return FROM_f32(r);
}
static inline V NF_RECPS(V a, V b) { return NF_RSTEP(a, b, 2.0f, 0); }
static inline V NF_RSQRTS(V a, V b) { return NF_RSTEP(a, b, 3.0f, 1); }
/* float -> int: round toward zero, saturating, NaN -> 0 (fcvtzs/fcvtzu do exactly that);
 * denormal inputs truncate to 0 either way. int -> float: round to nearest, never denormal. */
#define NF_CVT_S32(a)   FROM_s32(vcvtq_s32_f32(AS_f32(a)))
#define NF_CVT_U32(a)   FROM_u32(vcvtq_u32_f32(AS_f32(a)))
#define NF_CVT_F32S(a)  FROM_f32(vcvtq_f32_s32(AS_s32(a)))
#define NF_CVT_F32U(a)  FROM_f32(vcvtq_f32_u32(AS_u32(a)))
#define NF_CVT_S32N(a, n)  FROM_s32(vcvtq_n_s32_f32(AS_f32(a), n))
#define NF_CVT_U32N(a, n)  FROM_u32(vcvtq_n_u32_f32(AS_f32(a), n))
#define NF_CVT_F32SN(a, n) NFO(vcvtq_n_f32_s32(AS_s32(a), n))
#define NF_CVT_F32UN(a, n) NFO(vcvtq_n_f32_u32(AS_u32(a), n))
/* f32 <-> f16 (IEEE half, FPSCR.AHP = 0). The f32 input is flushed, half denormals are kept,
 * NaNs become the default NaN of the destination format. */
static inline V NF_CVT_F16F32(V a) {                       /* Dd(low half) = f16(Qm) */
    float16x4_t h = vcvt_f16_f32(NFI(a));
    uint16x4_t u = vreinterpret_u16_f16(h);
    uint16x4_t nan = vcgt_u16(vand_u16(u, vdup_n_u16(0x7fff)), vdup_n_u16(0x7c00));
    u = vbsl_u16(nan, vdup_n_u16(0x7e00), u);
    return vcombine_u8(vreinterpret_u8_u16(u), vdup_n_u8(0));
}
static inline V NF_CVT_F32F16(V a) {                       /* Qd = f32(Dm) */
    float32x4_t f = vcvt_f32_f16(vreinterpret_f16_u8(vget_low_u8(a)));
    uint32x4_t nan = vmvnq_u32(vceqq_f32(f, f));
    return FROM_u32(vbslq_u32(nan, vdupq_n_u32(0x7fc00000u), vreinterpretq_u32_f32(f)));
}

/* ---- permutes that write two registers ---- */
static inline void N_TRN32(Cpu *c, int d, int m, int q) {
    uint32x4_t a = AS_u32(VR(c, d, q)), b = AS_u32(VR(c, m, q));
    VW(c, d, q, FROM_u32(vtrn1q_u32(a, b))); VW(c, m, q, FROM_u32(vtrn2q_u32(a, b)));
}
static inline void N_ZIP32(Cpu *c, int d, int m, int q) {
    uint32x4_t a = AS_u32(VR(c, d, q)), b = AS_u32(VR(c, m, q));
    if (q) { VW(c, d, 1, FROM_u32(vzip1q_u32(a, b))); VW(c, m, 1, FROM_u32(vzip2q_u32(a, b))); }
    else { uint32x4_t z = vzip1q_u32(a, b); VW(c, d, 0, FROM_u32(z)); VW(c, m, 0, FROM_u32(vextq_u32(z, z, 2))); }
}
static inline void N_UZP32(Cpu *c, int d, int m, int q) {
    uint32x4_t a = AS_u32(VR(c, d, q)), b = AS_u32(VR(c, m, q));
    if (q) { VW(c, d, 1, FROM_u32(vuzp1q_u32(a, b))); VW(c, m, 1, FROM_u32(vuzp2q_u32(a, b))); }
    else { N_TRN32(c, d, m, 0); }                           /* for 2 lanes, uzp == trn */
}
static inline void N_SWP(Cpu *c, int d, int m, int q) {
    V a = VR(c, d, q), b = VR(c, m, q); VW(c, d, q, b); VW(c, m, q, a);
}

/* ---- element/structure loads and stores (little-endian: element size is irrelevant for vld1) ---- */
static inline void N_LD1(Cpu *c, int d, int n, uint32_t a) { memcpy(&c->f.du[d], g_mem + a, 8 * n); }
static inline void N_ST1(Cpu *c, int d, int n, uint32_t a) { memcpy(g_mem + a, &c->f.du[d], 8 * n); }
static inline void N_LD1LANE(Cpu *c, int d, int lane, int eb, uint32_t a) { memcpy((uint8_t *)&c->f.du[d] + lane * eb, g_mem + a, eb); }
static inline void N_ST1LANE(Cpu *c, int d, int lane, int eb, uint32_t a) { memcpy(g_mem + a, (uint8_t *)&c->f.du[d] + lane * eb, eb); }
static inline void N_LD1DUP(Cpu *c, int d, int n, int eb, uint32_t a) {
    uint8_t e[8]; memcpy(e, g_mem + a, eb);
    uint64_t v = 0;
    for (int i = 0; i < 8; i += eb) memcpy((uint8_t *)&v + i, e, eb);
    for (int k = 0; k < n; k++) c->f.du[d + k] = v;
}
/* vld2/vst2 (multiple 2-element structures): `regs` registers per element, second element `inc` regs later */
static inline void N_LD2(Cpu *c, int d, int regs, int inc, int eb, uint32_t a) {
    for (int r = 0; r < regs; r++)
        for (int e = 0; e < 8 / eb; e++, a += 2 * eb) {
            memcpy((uint8_t *)&c->f.du[d + r] + e * eb, g_mem + a, eb);
            memcpy((uint8_t *)&c->f.du[d + inc + r] + e * eb, g_mem + a + eb, eb);
        }
}
static inline void N_ST2(Cpu *c, int d, int regs, int inc, int eb, uint32_t a) {
    for (int r = 0; r < regs; r++)
        for (int e = 0; e < 8 / eb; e++, a += 2 * eb) {
            memcpy(g_mem + a, (uint8_t *)&c->f.du[d + r] + e * eb, eb);
            memcpy(g_mem + a + eb, (uint8_t *)&c->f.du[d + inc + r] + e * eb, eb);
        }
}

/* Guest CPU state and helpers shared by lifted code and the runtime.
 *
 * Guest = ARMv7-A (Cortex-A9, Thumb-2 + VFPv3/NEON), little-endian, 32-bit.
 * Guest memory is one flat 4 GiB host reservation (g_mem): guest address A lives at g_mem + A.
 * Lifted functions have the signature `void f_XXXXXXXX(Cpu *c)` and communicate only through
 * the Cpu struct and guest memory, exactly like the original code did through registers/stack.
 *
 * Build lifted code with -ffp-contract=off: VFP vmla/vmls are NOT fused, so the host compiler
 * must not turn `d + a*b` into an FMA.
 */
#pragma once
#include <stdint.h>
#include <string.h>
#include <math.h>

typedef struct Cpu {
    uint32_t r[16];          /* r13 = sp, r14 = lr; r15 is never read at run time (PC reads are folded) */
    uint32_t n, z, c, v;     /* APSR flags, each 0 or 1 */
    uint32_t fpscr;
    uint32_t tpidruro;       /* CP15 c13/c0/3: user read-only thread ID register (TLS pointer), set by the runtime */
    uint32_t excl_addr;      /* exclusive monitor: address of the last ldrex* (EXCL_NONE = open) */
    uint32_t excl_size;
    uint64_t excl_val;       /* value ldrex* returned: strex* is a CAS against it */
    union {                  /* VFP/NEON bank: s0..s31 alias d0..d15; d16..d31 extra; q = d pairs */
        float    s[64];
        double   d[32];
        uint32_t su[64];
        uint64_t du[32];
    } f;
} Cpu;

extern uint8_t *g_mem;

/* ---- memory (memcpy: alignment-safe, compiles to plain ldr/str on arm64) ---- */
static inline uint8_t  ld8 (uint32_t a) { return g_mem[a]; }
static inline uint16_t ld16(uint32_t a) { uint16_t v; memcpy(&v, g_mem + a, 2); return v; }
static inline uint32_t ld32(uint32_t a) { uint32_t v; memcpy(&v, g_mem + a, 4); return v; }
static inline uint64_t ld64(uint32_t a) { uint64_t v; memcpy(&v, g_mem + a, 8); return v; }
static inline void st8 (uint32_t a, uint8_t  v) { g_mem[a] = v; }
static inline void st16(uint32_t a, uint16_t v) { memcpy(g_mem + a, &v, 2); }
static inline void st32(uint32_t a, uint32_t v) { memcpy(g_mem + a, &v, 4); }
static inline void st64(uint32_t a, uint64_t v) { memcpy(g_mem + a, &v, 8); }

/* ---- exclusives (ldrex/strex) as a per-CPU monitor + host CAS ----
 * ldrex records (address, size, value); strex succeeds iff it targets the recorded address/size and a
 * compare-and-swap from the recorded value succeeds. Differs from hardware only for ABA (another thread
 * stores the same value in between). ldrex/strex addresses are aligned (ARM faults otherwise). */
#define EXCL_NONE 0xFFFFFFFFu
static inline uint64_t LDREX(Cpu *c, uint32_t a, uint32_t size) {
    uint64_t v;
    switch (size) {
    case 1: v = __atomic_load_n((uint8_t *)(g_mem + a), __ATOMIC_RELAXED); break;
    case 2: v = __atomic_load_n((uint16_t *)(g_mem + a), __ATOMIC_RELAXED); break;
    case 4: v = __atomic_load_n((uint32_t *)(g_mem + a), __ATOMIC_RELAXED); break;
    default: v = __atomic_load_n((uint64_t *)(g_mem + a), __ATOMIC_RELAXED); break;
    }
    c->excl_addr = a; c->excl_size = size; c->excl_val = v;
    return v;
}
static inline uint32_t STREX(Cpu *c, uint32_t a, uint64_t v, uint32_t size) {
    if (c->excl_addr != a || c->excl_size != size) { c->excl_addr = EXCL_NONE; return 1; }
    c->excl_addr = EXCL_NONE;
    int ok;
    switch (size) {
    case 1: { uint8_t e = (uint8_t)c->excl_val; ok = __atomic_compare_exchange_n((uint8_t *)(g_mem + a), &e, (uint8_t)v, 0, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED); break; }
    case 2: { uint16_t e = (uint16_t)c->excl_val; ok = __atomic_compare_exchange_n((uint16_t *)(g_mem + a), &e, (uint16_t)v, 0, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED); break; }
    case 4: { uint32_t e = (uint32_t)c->excl_val; ok = __atomic_compare_exchange_n((uint32_t *)(g_mem + a), &e, (uint32_t)v, 0, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED); break; }
    default: { uint64_t e = c->excl_val; ok = __atomic_compare_exchange_n((uint64_t *)(g_mem + a), &e, v, 0, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED); break; }
    }
    return ok ? 0 : 1;
}
#define DMB() __atomic_thread_fence(__ATOMIC_SEQ_CST)

/* ---- shifts with ARM semantics (amount from a register uses the low byte) ---- */
static inline uint32_t LSL(uint32_t x, uint32_t n) { return n >= 32 ? 0 : x << n; }
static inline uint32_t LSR(uint32_t x, uint32_t n) { return n >= 32 ? 0 : x >> n; }
static inline uint32_t ASR(uint32_t x, uint32_t n) { return (uint32_t)((int32_t)x >> (n >= 32 ? 31 : n)); }
static inline uint32_t ROR(uint32_t x, uint32_t n) { n &= 31; return n ? (x >> n) | (x << (32 - n)) : x; }
static inline uint32_t LSL_C(uint32_t x, uint32_t n, uint32_t cin) { return n == 0 ? cin : n > 32 ? 0 : (x >> (32 - n)) & 1; }
static inline uint32_t LSR_C(uint32_t x, uint32_t n, uint32_t cin) { return n == 0 ? cin : n > 32 ? 0 : (x >> (n - 1)) & 1; }
static inline uint32_t ASR_C(uint32_t x, uint32_t n, uint32_t cin) { return n == 0 ? cin : n >= 32 ? x >> 31 : ((uint32_t)((int32_t)x >> (n - 1))) & 1; }
static inline uint32_t ROR_C(uint32_t x, uint32_t n, uint32_t cin) { return n == 0 ? cin : ROR(x, n) >> 31; }

/* ---- flag-setting arithmetic: a + b + cin (SUB = a + ~b + 1, SBC = a + ~b + C) ---- */
static inline uint32_t ADDS(Cpu *c, uint32_t a, uint32_t b, uint32_t cin) {
    uint64_t r = (uint64_t)a + b + cin;
    uint32_t res = (uint32_t)r;
    c->n = res >> 31; c->z = res == 0; c->c = (uint32_t)(r >> 32);
    c->v = ((~(a ^ b)) & (a ^ res)) >> 31;
    return res;
}
static inline void NZ(Cpu *c, uint32_t res) { c->n = res >> 31; c->z = res == 0; }

/* ---- VFP helpers ---- */
static inline void VCMP(Cpu *c, double a, double b) {
    uint32_t nzcv = (a != a || b != b) ? 0x3 : a == b ? 0x6 : a < b ? 0x8 : 0x2;
    c->fpscr = (c->fpscr & 0x0FFFFFFF) | (nzcv << 28);
}
/* Scalar VFP arithmetic with ARM NaN rules (FPSCR.DN = 0). The fast path is plain IEEE arithmetic,
 * which matches ARM for every non-NaN result. A NaN result takes a slow path that applies ARM's
 * FPProcessNaNs from the operand bits (first signalling NaN, else first quiet NaN, in operand order;
 * otherwise the default NaN). This makes the result independent of clang's operand commuting and of
 * folds such as (-d) + p -> p - d, which are legal in IEEE but change which NaN comes out. */
static inline float fpnan_f(float a, float b) {
    uint32_t x, y, r; memcpy(&x, &a, 4); memcpy(&y, &b, 4);
    int xn = (x & 0x7fffffffu) > 0x7f800000u, yn = (y & 0x7fffffffu) > 0x7f800000u;
    if (xn && !(x & 0x400000u)) r = x | 0x400000u;
    else if (yn && !(y & 0x400000u)) r = y | 0x400000u;
    else r = xn ? x : yn ? y : 0x7fc00000u;
    float f; memcpy(&f, &r, 4); return f;
}
static inline double fpnan_d(double a, double b) {
    uint64_t x, y, r; memcpy(&x, &a, 8); memcpy(&y, &b, 8);
    const uint64_t Q = 1ull << 51;
    int xn = (x & 0x7fffffffffffffffull) > 0x7ff0000000000000ull, yn = (y & 0x7fffffffffffffffull) > 0x7ff0000000000000ull;
    if (xn && !(x & Q)) r = x | Q;
    else if (yn && !(y & Q)) r = y | Q;
    else r = xn ? x : yn ? y : 0x7ff8000000000000ull;
    double f; memcpy(&f, &r, 8); return f;
}
#define FP_BIN(NAME, T, OP, NANF) \
    static inline T NAME(T a, T b) { T r = a OP b; return __builtin_expect(r != r, 0) ? NANF(a, b) : r; }
FP_BIN(FADDS, float, +, fpnan_f)  FP_BIN(FSUBS, float, -, fpnan_f)  FP_BIN(FMULS, float, *, fpnan_f)  FP_BIN(FDIVS, float, /, fpnan_f)
FP_BIN(FADDD, double, +, fpnan_d) FP_BIN(FSUBD, double, -, fpnan_d) FP_BIN(FMULD, double, *, fpnan_d) FP_BIN(FDIVD, double, /, fpnan_d)
static inline float  FSQRTS(float a)  { float r = sqrtf(a); return __builtin_expect(r != r, 0) ? fpnan_f(a, a) : r; }
static inline double FSQRTD(double a) { double r = sqrt(a);  return __builtin_expect(r != r, 0) ? fpnan_d(a, a) : r; }

static inline int32_t  F2S32(double x) { if (x != x) return 0; if (x >= 2147483647.0) return 2147483647; if (x <= -2147483648.0) return (int32_t)0x80000000; return (int32_t)x; }
static inline uint32_t F2U32(double x) { if (x != x || x <= 0.0) return 0; if (x >= 4294967295.0) return 0xFFFFFFFFu; return (uint32_t)x; }

/* ---- runtime services used by lifted code ---- */
void rt_call(Cpu *c, uint32_t target);                       /* indirect call / unknown direct call */
void rt_hle(Cpu *c, uint32_t nid, const char *name);         /* import stub (HLE)                    */
void rt_unimpl(Cpu *c, uint32_t addr, const char *text);     /* instruction the lifter can't handle  */

typedef void (*GuestFn)(Cpu *);
typedef struct { uint32_t addr; GuestFn fn; } FnEntry;
extern const FnEntry g_fn_table[];                           /* generated, sorted by addr */
extern const uint32_t g_fn_count;
#include "neon.h"

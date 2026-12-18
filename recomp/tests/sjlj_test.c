/* Guest setjmp/longjmp as host non-local jumps (runtime/sjlj.c), with mock guest setjmp/longjmp that keep
 * libc's semantics (save/restore r4-r11, sp, lr; longjmp returns val, or 1 for 0). The call site and the
 * longjmp thunk have the shapes lift.py --link emits. Checks: throws from deep frames land at the right
 * setjmp with its registers, nested protected calls (Lua pcall inside pcall), and the fallback for a buffer
 * with no recorded setjmp. Run by recomp/poc.sh. */
#include "hle.h"
#include <setjmp.h>
#include <assert.h>
#include <stdarg.h>
jmp_buf *rt_sj_enter(Cpu *c); void rt_sj_land(Cpu *c, uint32_t buf);
uint8_t *g_mem; int g_trace;
void rt_log(const char *f, ...) { va_list a; va_start(a, f); vprintf(f, a); va_end(a); puts(""); }
void guest_chain(char *o, size_t n) { snprintf(o, n, " (test)"); }
uint64_t rt_time_us(void) { return 0; }
static void g_setjmp(Cpu *c) { uint32_t b = c->r[0]; for (int i = 4; i <= 11; i++) st32(b + 4 * (i - 4), c->r[i]);
    st32(b + 32, c->r[13]); st32(b + 36, c->r[14]); c->r[0] = 0; }
static void g_longjmp_lle(Cpu *c) { uint32_t b = c->r[0]; for (int i = 4; i <= 11; i++) c->r[i] = ld32(b + 4 * (i - 4));
    c->r[13] = ld32(b + 32); c->r[14] = ld32(b + 36); c->r[0] = c->r[1] ? c->r[1] : 1; }
static void stub_longjmp(Cpu *c) { uint32_t _b = c->r[0]; g_longjmp_lle(c); rt_sj_land(c, _b); }
static int depth_reached;
static void thrower(Cpu *c, int depth, uint32_t buf, uint32_t val) {          /* deep frames that clobber regs */
    c->r[13] -= 64; c->r[4] = 0xdead0000 + depth; c->r[11] = 0xbeef;
    if (depth) { thrower(c, depth - 1, buf, val); return; }
    depth_reached = 1; c->r[0] = buf; c->r[1] = val; stub_longjmp(c);
    assert(!"longjmp returned");
}
/* "luaD_rawrunprotected": setjmp, call f, return status */
static uint32_t protected_call(Cpu *c, int throw_depth, uint32_t val, int nest) {
    c->r[13] -= 0x100; uint32_t buf = c->r[13] + 8; uint32_t sp0 = c->r[13];
    c->r[4] = 0x4444 + nest; c->r[0] = buf; c->r[14] = 0x81afdf0d;
    if (_setjmp(*rt_sj_enter(c)) == 0) g_setjmp(c);
    uint32_t r0 = c->r[0];
    if (r0 == 0) {
        if (nest) { uint32_t inner = protected_call(c, throw_depth, val, nest - 1); assert(inner == val + 100); }
        thrower(c, throw_depth, buf, val + 100);
    }
    assert(c->r[13] == sp0 && c->r[4] == 0x4444 + nest && c->r[14] == 0x81afdf0d);
    c->r[13] += 0x100;
    return r0;
}
int main(void) {
    g_mem = calloc(1, 1 << 20);
    Cpu c = {0}; c.r[13] = 0x80000;
    assert(protected_call(&c, 5, 7, 0) == 107);
    assert(c.r[13] == 0x80000);
    /* nested: the inner catches its own, the outer catches the next one */
    c.r[13] = 0x80000;
    for (int i = 0; i < 100000; i++) { uint32_t r = protected_call(&c, i % 7, 0, 3); assert(r == 100); assert(c.r[13] == 0x80000); }
    /* stale buffer (no setjmp recorded for it): falls back to returning */
    Cpu d = {0}; d.r[13] = 0x40000; d.r[0] = 0x3000; d.r[1] = 5; st32(0x3000 + 32, 0x40000);
    stub_longjmp(&d); assert(d.r[0] == 5);
    puts("sjlj test: PASS");
}

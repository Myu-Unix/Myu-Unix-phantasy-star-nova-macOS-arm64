/* Guest setjmp/longjmp as host non-local jumps (RESEARCH.md §25).
 *
 * Lifted guest frames live on the host C stack, so libc's own longjmp, lifted as a plain function,
 * restores the guest registers (sp, r4-r11, lr, d8-d15, fpscr) and then *returns to its caller*,
 * which carries on with another frame's registers. Lua 5.1 raises every error this way (luaD_throw).
 *
 * The lifter (lift.py, LINK mode) emits at each direct call to the setjmp import:
 *     if (_setjmp(*rt_sj_enter(c)) == 0) f_<setjmp stub>(c);
 * so the host frame that called setjmp is recorded, keyed by the guest jmp_buf address (r0). The
 * longjmp stub thunk runs libc's lifted longjmp (guest registers restored, r0 = val or 1) and then
 * rt_sj_land(), which host-_longjmp()s to the recorded frame; _setjmp returns non-zero there, the
 * guest setjmp call is skipped, and lifted code continues after it with the restored registers.
 *
 * The table is global, not per thread: a guest fiber (hle_fiber.c) can be resumed on another host
 * thread with its host stack, so a setjmp and its longjmp can run on different pthreads. Keys are unique
 * among live frames (each is on some guest stack). A record is used only if its Cpu is the caller's and
 * its guest sp equals the sp longjmp restored, so a stale record (dead frame whose buffer address was
 * reused without a new setjmp) is never jumped to; without a valid record, longjmp falls back to the old
 * behaviour (return to the caller) and logs it.
 */
#include "hle.h"
#include <setjmp.h>
#include <os/lock.h>

#define SJ_SLOTS 4096u                      /* power of two */
#define SJ_PROBE 8u

typedef struct {
    uint32_t buf;                           /* guest jmp_buf address, 0 = free */
    uint32_t sp;                            /* guest sp at the setjmp call */
    Cpu     *cpu;                           /* the Cpu the setjmp frame holds */
    uint64_t seq;                           /* for eviction: oldest goes first */
    jmp_buf  host;
} SjRec;

static SjRec g_sj[SJ_SLOTS];
static os_unfair_lock g_sj_lock = OS_UNFAIR_LOCK_INIT;
static uint64_t g_sj_seq;
static uint64_t g_sj_jumps, g_sj_misses;

static inline uint32_t sj_hash(uint32_t a) { return ((a >> 3) * 0x9E3779B1u) >> 20; }   /* 12 bits */

/* NOVA_SJLJ_SELFTEST=N (or @S): raise a real Lua error in the Nth luaD_rawrunprotected (0x81AFDEE4), or in the
 * first one after S seconds, to exercise
 * this path in game. Its setjmp site (lr 0x81AFDF0D) is reached with the protected body's Pfunc at [sp+0xd8]
 * and its ud at [sp+0xd4]; we swap them for luaG_runerror (0x81AFD9DE) and the game's own dummy message
 * "This is a error message.\n..." (0x823BD7A8, no '%'), so lifted guest code formats the error, calls the
 * errfunc, and luaD_throw longjmps back here. Expect "longjmp #1" next, and the game to carry on. */
static void sj_selftest(Cpu *c) {
    static int n = -1;
    static double at;
    static _Atomic int calls, done;
    if (n < 0) {
        const char *e = getenv("NOVA_SJLJ_SELFTEST");
        if (e && *e == '@') { at = atof(e + 1); n = 0; } else n = e ? atoi(e) : 0;
    }
    if ((n <= 0 && at <= 0) || done || c->r[14] != 0x81AFDF0Du) return;
    int k = ++calls;
    if (n > 0 ? k != n : rt_time_us() / 1e6 < at) return;
    if (done++) return;
    uint32_t sp = c->r[13];
    rt_log("sjlj selftest: rawrunprotected call #%d (L %08x, body %08x): body -> luaG_runerror", k, ld32(sp + 0xd0), ld32(sp + 0xd8));
    st32(sp + 0xd4, 0x823BD7A8u);
    st32(sp + 0xd8, 0x81AFD9DFu);
}

jmp_buf *rt_sj_enter(Cpu *c) {
    sj_selftest(c);
    uint32_t buf = c->r[0], h = sj_hash(buf);
    os_unfair_lock_lock(&g_sj_lock);
    SjRec *pick = NULL;
    for (uint32_t i = 0; i < SJ_PROBE; i++) {
        SjRec *r = &g_sj[(h + i) & (SJ_SLOTS - 1)];
        if (r->buf == buf || r->buf == 0) { pick = r; break; }
        if (!pick || r->seq < pick->seq) pick = r;   /* all taken: evict the oldest */
    }
    pick->buf = buf;
    pick->sp = c->r[13];
    pick->cpu = c;
    pick->seq = ++g_sj_seq;
    os_unfair_lock_unlock(&g_sj_lock);
    /* the caller's _setjmp fills pick->host after we unlock; a concurrent eviction of this very slot
     * would need 8 newer setjmps hashing to the same 8 slots in between, on another thread */
    return &pick->host;
}

void rt_sj_land(Cpu *c, uint32_t buf) {
    uint32_t h = sj_hash(buf);
    jmp_buf target;
    int found = 0;
    os_unfair_lock_lock(&g_sj_lock);
    for (uint32_t i = 0; i < SJ_PROBE; i++) {
        SjRec *r = &g_sj[(h + i) & (SJ_SLOTS - 1)];
        if (r->buf == buf) {
            if (r->cpu == c && r->sp == c->r[13]) { memcpy(target, r->host, sizeof target); found = 1; }
            break;
        }
    }
    if (found) g_sj_jumps++; else g_sj_misses++;
    uint64_t jumps = g_sj_jumps, misses = g_sj_misses;
    os_unfair_lock_unlock(&g_sj_lock);
    if (found) {
        if (jumps <= 8 || g_trace)
            rt_log("longjmp #%llu: buf %08x val %u -> host setjmp frame (sp %08x)", (unsigned long long)jumps, buf, c->r[0], c->r[13]);
        _longjmp(target, 1);
    }
    if (misses <= 16) {
        char ch[160];
        guest_chain(ch, sizeof ch);
        rt_log("longjmp: no host setjmp frame for buf %08x (sp %08x, cpu %p); returning to caller, chain:%s",
               buf, c->r[13], (void *)c, ch);
    }
}

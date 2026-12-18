/* HLE: SceFiber on host fibers.
 *
 * Lifted guest code keeps its call frames on the host C stack, so a guest fiber needs a host stack of its
 * own as well as the guest stack it was given (addrContext/sizeContext). Each fiber owns:
 *   - a host stack (mmap, 8 MiB reserved, committed lazily) and a saved arm64 callee-saved context,
 *   - its own Cpu: the lifted frames running on the fiber hold a pointer to it, so a fiber suspended on
 *     one guest thread can be resumed by another (task schedulers do this).
 * The switch itself (fib_switch below) saves/loads x19-x30, sp and d8-d15, which is all the AAPCS64
 * requires across a call; it never enters the kernel, so a switch costs a few nanoseconds.
 *
 * Semantics (from the SceFiber API):
 *   sceFiberRun(f, argOnRunTo, *argOnRun)        thread -> fiber; returns when the fiber calls
 *                                                 sceFiberReturnToThread(argOnReturn, ...): *argOnRun = argOnReturn
 *   sceFiberSwitch(g, argOnRunTo, *argOnRun)     fiber -> fiber, the caller is suspended
 *   sceFiberReturnToThread(arg, *argOnRun)       fiber -> the thread that ran it
 * A suspended fiber resumes inside its Switch/ReturnToThread call with *argOnRun = the argOnRunTo that
 * the resumer passed. A fiber's first run calls entry(argOnInitialize, argOnRunTo); entry must not return.
 */
#include "hle.h"
#include <string.h>
#include <sys/mman.h>

typedef struct { uint64_t x[12]; uint64_t sp; uint64_t d[8]; } HostCtx;   /* x19..x30, sp, d8..d15 */
void fib_switch(HostCtx *save, const HostCtx *load);
__asm__(
    ".text\n.p2align 2\n.globl _fib_switch\n_fib_switch:\n"
    "  stp x19, x20, [x0, #0]\n  stp x21, x22, [x0, #16]\n  stp x23, x24, [x0, #32]\n"
    "  stp x25, x26, [x0, #48]\n  stp x27, x28, [x0, #64]\n  stp x29, x30, [x0, #80]\n"
    "  mov x9, sp\n  str x9, [x0, #96]\n"
    "  stp d8, d9, [x0, #104]\n  stp d10, d11, [x0, #120]\n  stp d12, d13, [x0, #136]\n  stp d14, d15, [x0, #152]\n"
    "  ldp x19, x20, [x1, #0]\n  ldp x21, x22, [x1, #16]\n  ldp x23, x24, [x1, #32]\n"
    "  ldp x25, x26, [x1, #48]\n  ldp x27, x28, [x1, #64]\n  ldp x29, x30, [x1, #80]\n"
    "  ldr x9, [x1, #96]\n  mov sp, x9\n"
    "  ldp d8, d9, [x1, #104]\n  ldp d10, d11, [x1, #120]\n  ldp d12, d13, [x1, #136]\n  ldp d14, d15, [x1, #152]\n"
    "  ret\n"
    /* first entry of a new fiber: x19 = Fiber*, x20 = C entry */
    ".p2align 2\n_fib_boot:\n  mov x0, x19\n  blr x20\n  brk #0x1\n");
extern char fib_boot[] __asm__("_fib_boot");

#define HOST_STACK (8u << 20)
#define MAGIC 0x52424946u                 /* "FIBR" */

typedef struct ThreadSide ThreadSide;
typedef struct Fiber {
    uint32_t guest;                         /* SceFiber address */
    uint32_t entry, arg_init, ctx_addr, ctx_size;
    char name[32];
    Cpu cpu;
    HostCtx host;
    void *stack;
    int started, running;
    uint32_t resume_arg;                    /* argOnRunTo given by whoever resumes this fiber */
    ThreadSide *ts;                         /* thread that ran us (sceFiberRun) */
} Fiber;
struct ThreadSide { HostCtx host; uint32_t ret_arg; Fiber *cur; };

static __thread ThreadSide t_side;
/* thread-locals are read through a non-inlined accessor: after a switch the code may be on another
 * host thread, and a cached TLS address would be the old thread's */
static __attribute__((noinline)) ThreadSide *side(void) { return &t_side; }

static Fiber *fiber_of(uint32_t guest) {
    if (!guest || ld32(guest) != MAGIC) return 0;
    return ko_get(ld32(guest + 4), KO_FIBER);
}

static void fiber_main(Fiber *f) {
    Cpu *c = &f->cpu;
    rt_call(c, f->entry);
    rt_fatal(c, "fiber %s: entry function returned", f->name);
}

/* int _sceFiberInitializeImpl(fiber, name, entry, argOnInitialize, addrContext ([sp]), sizeContext ([sp+4]), optParam ([sp+8])) */
HLE(f24a298c, _sceFiberInitializeImpl) {
    uint32_t g = A(0);
    if (!g || !A(2)) { RET(0x80590001u); return; }
    if (g & 7) { RET(0x80590002u); return; }
    Fiber *f = calloc(1, sizeof *f);
    f->guest = g; f->entry = A(2); f->arg_init = A(3); f->ctx_addr = A(4); f->ctx_size = A(5);
    snprintf(f->name, sizeof f->name, "%s", A(1) ? GSTR(A(1)) : "");
    f->stack = mmap(0, HOST_STACK, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (f->stack == MAP_FAILED) rt_fatal(c, "fiber host stack: out of memory");
    mprotect(f->stack, 0x4000, PROT_NONE);                         /* guard page(s) */
    uint32_t uid = ko_new(KO_FIBER, f);
    memset(g_mem + g, 0, 0x80);
    st32(g, MAGIC); st32(g + 4, uid); st32(g + 8, f->entry); st32(g + 12, f->arg_init);
    st32(g + 16, f->ctx_addr); st32(g + 20, f->ctx_size);
    snprintf((char *)g_mem + g + 0x20, 32, "%s", f->name);
    TRACE("sceFiberInitialize(%s, entry=%08x, ctx=%08x+%#x) -> fiber %08x", f->name, f->entry, f->ctx_addr, f->ctx_size, g);
    RET(0);
}

HLE(e160f844, sceFiberFinalize) {
    Fiber *f = fiber_of(A(0));
    if (!f) { RET(0x80590004u); return; }
    if (f->running) { RET(0x80590007u); return; }
    ko_del(ld32(A(0) + 4));
    st32(A(0), 0);
    munmap(f->stack, HOST_STACK);
    free(f);
    RET(0);
}

/* prepare f to be entered (first time: a fresh Cpu and host context) */
static void fiber_enter_prep(Fiber *f, uint32_t arg, uint32_t tpidruro, uint32_t fpscr) {
    f->resume_arg = arg;
    f->running = 1;
    f->cpu.tpidruro = tpidruro;
    if (!f->started) {
        f->started = 1;
        memset(&f->cpu, 0, sizeof f->cpu);
        f->cpu.r[0] = f->arg_init; f->cpu.r[1] = arg;
        f->cpu.r[13] = (f->ctx_addr + f->ctx_size) & ~7u;
        f->cpu.tpidruro = tpidruro; f->cpu.fpscr = fpscr;
        f->cpu.excl_addr = EXCL_NONE;
        memset(&f->host, 0, sizeof f->host);
        f->host.sp = ((uint64_t)(uintptr_t)f->stack + HOST_STACK) & ~15ull;
        f->host.x[0] = (uint64_t)(uintptr_t)f;                     /* x19 */
        f->host.x[1] = (uint64_t)(uintptr_t)fiber_main;            /* x20 */
        f->host.x[11] = (uint64_t)(uintptr_t)fib_boot;             /* x30: ret lands in fib_boot */
    }
}

/* int sceFiberRun(fiber, argOnRunTo, SceUInt32 *argOnRun) — from a thread, not from a fiber */
HLE(7df23243, sceFiberRun) {
    ThreadSide *ts = side();
    Fiber *f = fiber_of(A(0));
    if (!f) { RET(0x80590004u); return; }
    if (ts->cur) { RET(0x80590005u); return; }
    if (f->running) { RET(0x80590006u); return; }
    uint32_t out = A(2);
    fiber_enter_prep(f, A(1), c->tpidruro, c->fpscr);
    f->ts = ts; ts->cur = f;
    fib_switch(&ts->host, &f->host);
    /* back on this thread: the fiber called sceFiberReturnToThread */
    ts = side();
    if (out) st32(out, ts->ret_arg);
    RET(0);
}

/* a suspended fiber continues here: hand it the resumer's argOnRunTo */
static void resumed(Cpu *c, Fiber *self, uint32_t out) {
    if (out) st32(out, self->resume_arg);
    RET(0);
}

/* int sceFiberSwitch(fiber, argOnRunTo, SceUInt32 *argOnRun) — from a fiber */
HLE(e4283144, sceFiberSwitch) {
    ThreadSide *ts = side();
    Fiber *self = ts->cur, *f = fiber_of(A(0));
    if (!f) { RET(0x80590004u); return; }
    if (!self) { RET(0x80590005u); return; }
    if (f == self) { if (A(2)) st32(A(2), A(1)); RET(0); return; }   /* switching to oneself: no-op */
    if (f->running) { RET(0x80590006u); return; }
    uint32_t out = A(2);
    fiber_enter_prep(f, A(1), c->tpidruro, c->fpscr);
    f->ts = ts; ts->cur = f;
    self->running = 0;
    fib_switch(&self->host, &f->host);
    resumed(c, self, out);
}

/* int sceFiberReturnToThread(argOnReturn, SceUInt32 *argOnRun) — from a fiber */
HLE(3b42921f, sceFiberReturnToThread) {
    ThreadSide *ts = side();
    Fiber *self = ts->cur;
    if (!self) { RET(0x80590005u); return; }
    uint32_t out = A(1);
    ts->ret_arg = A(0);
    ts->cur = 0;
    self->running = 0;
    fib_switch(&self->host, &ts->host);
    resumed(c, self, out);
}

/* int sceFiberGetSelf(SceFiber **fiber) */
HLE(414d8ca5, sceFiberGetSelf) {
    Fiber *self = side()->cur;
    if (!self) { RET(0x80590005u); return; }
    if (A(0)) st32(A(0), self->guest);
    RET(0);
}

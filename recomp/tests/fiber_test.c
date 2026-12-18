/* Host-fiber test for recomp/runtime/hle_fiber.c, without game code.
 *
 * "Guest" fiber entries are C functions reached through rt_call(); they call the SceFiber HLE directly,
 * the way lifted code does (arguments in c->r[], result in c->r[0]). Checks:
 *   1. run / switch / return-to-thread hand the argOnRunTo / argOnReturn values through correctly;
 *   2. a fiber suspended inside sceFiberSwitch on host thread 1 resumes on host thread 2 (its lifted
 *      frames live on its own host stack and use its own Cpu);
 *   3. switch cost: 2,000,000 Run/ReturnToThread round trips.
 * Build: recomp/tests/fiber_test.sh
 */
#include "hle.h"
#include <assert.h>
#include <stdarg.h>
#include <sys/mman.h>
#include <time.h>

uint8_t *g_mem;
int g_trace;
__thread GThread *t_self;
void rt_log(const char *fmt, ...) { va_list ap; va_start(ap, fmt); vprintf(fmt, ap); va_end(ap); putchar('\n'); }
_Noreturn void rt_fatal(Cpu *c, const char *fmt, ...) {
    (void)c; va_list ap; va_start(ap, fmt); vfprintf(stderr, fmt, ap); va_end(ap); fputc('\n', stderr); exit(1);
}
static void *objs[1024]; static int otype[1024]; static int nobj = 1;
uint32_t ko_new(int type, void *p) { objs[nobj] = p; otype[nobj] = type; return 0x40010000u + nobj++; }
void *ko_get(uint32_t uid, int type) { uint32_t i = uid - 0x40010000u; return i < 1024 && otype[i] == type ? objs[i] : 0; }
void ko_del(uint32_t uid) { otype[uid - 0x40010000u] = 0; }

void hle_f24a298c(Cpu *c); void hle_e160f844(Cpu *c); void hle_414d8ca5(Cpu *c);
void hle_3b42921f(Cpu *c); void hle_7df23243(Cpu *c); void hle_e4283144(Cpu *c);

/* guest memory map of the test */
enum { FA = 0x10000, FB = 0x10080, FP = 0x10100, OUT = 0x10200, NAME = 0x10300,
       STK_A = 0x20000, STK_B = 0x30000, STK_P = 0x40000, TSTK1 = 0x50000, TSTK2 = 0x60000 };

static uint32_t call(Cpu *c, void (*h)(Cpu *), uint32_t a0, uint32_t a1, uint32_t a2) {
    c->r[0] = a0; c->r[1] = a1; c->r[2] = a2; h(c); return c->r[0];
}
static uint32_t do_switch(Cpu *c, uint32_t f, uint32_t arg) {          /* returns the argOnRun we got back */
    uint32_t out = c->r[13] - 16;
    assert(call(c, hle_e4283144, f, arg, out) == 0);
    return ld32(out);
}
static uint32_t do_return(Cpu *c, uint32_t arg) {
    uint32_t out = c->r[13] - 16;
    assert(call(c, hle_3b42921f, arg, out, 0) == 0);
    return ld32(out);
}

static Cpu *a_cpu_seen;
static pthread_t a_thread_before, a_thread_after;
/* fiber A: entry(argInit=0xA0, argRun) */
static void entry_a(Cpu *c) {
    assert(c->r[0] == 0xA0 && c->r[1] == 0x111);
    a_cpu_seen = c;
    uint32_t self = 0;
    assert(call(c, hle_414d8ca5, c->r[13] - 32, 0, 0) == 0); self = ld32(c->r[13] - 32);
    assert(self == FA);
    a_thread_before = pthread_self();
    uint32_t got = do_switch(c, FB, 0x222);      /* -> B; resumed later by thread 2's sceFiberRun */
    a_thread_after = pthread_self();
    assert(c == a_cpu_seen);
    assert(got == 0x333);
    do_return(c, 0x444);
    rt_fatal(c, "A resumed after the end");
}
/* fiber B: returns to thread 1 at once */
static void entry_b(Cpu *c) {
    assert(c->r[0] == 0xB0 && c->r[1] == 0x222);
    do_return(c, 0x555);
    rt_fatal(c, "B resumed after the end");
}
/* fiber P: ping-pong for the timing test */
static void entry_p(Cpu *c) {
    uint32_t v = c->r[1];
    for (;;) v = do_return(c, v + 1);
}
void rt_call(Cpu *c, uint32_t target) {
    if (target == 0xA001) entry_a(c);
    else if (target == 0xB001) entry_b(c);
    else if (target == 0xC001) entry_p(c);
    else rt_fatal(c, "rt_call %08x", target);
}

static void init_fiber(Cpu *c, uint32_t f, uint32_t entry, uint32_t arg, uint32_t stk) {
    c->r[13] -= 16;
    st32(c->r[13], stk); st32(c->r[13] + 4, 0x10000); st32(c->r[13] + 8, 0);
    c->r[0] = f; c->r[1] = NAME; c->r[2] = entry; c->r[3] = arg;
    hle_f24a298c(c);
    c->r[13] += 16;
    assert(c->r[0] == 0);
}

static void *thread2(void *arg) {
    (void)arg;
    Cpu c2 = { 0 }; c2.r[13] = TSTK2 + 0x8000; c2.tpidruro = 0x2222;
    assert(call(&c2, hle_7df23243, FA, 0x333, OUT) == 0);       /* resumes A inside its sceFiberSwitch */
    assert(ld32(OUT) == 0x444);
    return 0;
}

int main(void) {
    g_mem = mmap(NULL, 1ull << 32, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
    strcpy((char *)g_mem + NAME, "test");
    Cpu c1 = { 0 }; c1.r[13] = TSTK1 + 0x8000; c1.tpidruro = 0x1111;
    init_fiber(&c1, FA, 0xA001, 0xA0, STK_A);
    init_fiber(&c1, FB, 0xB001, 0xB0, STK_B);
    init_fiber(&c1, FP, 0xC001, 0, STK_P);

    /* 1. thread 1 runs A; A switches to B; B returns to thread 1 with 0x555 */
    assert(call(&c1, hle_7df23243, FA, 0x111, OUT) == 0);
    assert(ld32(OUT) == 0x555);
    assert(call(&c1, hle_414d8ca5, OUT, 0, 0) != 0);           /* not in a fiber any more */
    /* 2. thread 2 resumes A (suspended inside sceFiberSwitch on thread 1) */
    pthread_t t; pthread_create(&t, 0, thread2, 0); pthread_join(t, 0);
    assert(!pthread_equal(a_thread_before, a_thread_after));
    assert(call(&c1, hle_e160f844, FA, 0, 0) == 0);
    printf("fiber semantics: OK (A ran on two host threads, own Cpu %p)\n", (void *)a_cpu_seen);

    /* 3. timing */
    struct timespec t0, t1; clock_gettime(CLOCK_MONOTONIC, &t0);
    const uint32_t N = 2000000;
    uint32_t v = 0;
    for (uint32_t i = 0; i < N; i++) {
        assert(call(&c1, hle_7df23243, FP, v, OUT) == 0);
        uint32_t r = ld32(OUT);
        if (i == 0) assert(r == 1); else assert(r == v + 1);
        v = r;
    }
    clock_gettime(CLOCK_MONOTONIC, &t1);
    double ns = ((t1.tv_sec - t0.tv_sec) * 1e9 + (t1.tv_nsec - t0.tv_nsec)) / N;
    printf("fiber ping-pong: %u round trips, %.1f ns each (2 switches)\n", N, ns);
    printf("PASS\n");
    return 0;
}

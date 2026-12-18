/* HLE: SceLibKernel / SceThreadmgr / SceSysmem / SceProcessmgr / SceRtcUser (+ small misc libraries).
 *
 * Threads are host pthreads (64 MiB host stack each: guest calls are nested C calls). Every guest thread
 * has its own Cpu, guest stack (from the guest memory-block allocator) and a 4 KiB TLS block pointed to by
 * TPIDRURO (sceKernelGetTLSAddr(key) = TLS + 4*key). Synchronisation objects are built on one pthread
 * mutex + condition variable each; LwMutex/LwCond keep their UID in the first word of the guest work area.
 * Priorities and CPU affinity are recorded but left to the host scheduler.
 */
#include "hle.h"
#include "boot.h"
#include <errno.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

__thread GThread *t_self;
uint32_t gmem_find(uint32_t addr, uint32_t *base, uint32_t *size);

/* ------------------------------------------------------------------ waiting helpers */
/* Guest timeout: pointer to a µs count (0 = wait forever); on return it holds the remaining time. */
typedef struct { int has; struct timespec abs; uint64_t end_us; uint32_t ptr; } Deadline;
static Deadline deadline(uint32_t timeout_ptr) {
    Deadline d = { 0 };
    if (!timeout_ptr) return d;
    d.has = 1; d.ptr = timeout_ptr;
    uint32_t us = ld32(timeout_ptr);
    d.end_us = rt_time_us() + us;
    struct timeval tv; gettimeofday(&tv, 0);
    uint64_t ns = (uint64_t)tv.tv_usec * 1000 + (uint64_t)us * 1000;
    d.abs.tv_sec = tv.tv_sec + ns / 1000000000u; d.abs.tv_nsec = ns % 1000000000u;
    return d;
}
/* returns 0, or ETIMEDOUT once the deadline passed */
static int cv_wait(pthread_cond_t *cv, pthread_mutex_t *m, Deadline *d) {
    if (!d->has) { pthread_cond_wait(cv, m); return 0; }
    int r = pthread_cond_timedwait(cv, m, &d->abs);
    return r == ETIMEDOUT ? ETIMEDOUT : 0;
}
static void deadline_done(Deadline *d) {
    if (!d->has) return;
    uint64_t now = rt_time_us();
    st32(d->ptr, now >= d->end_us ? 0 : (uint32_t)(d->end_us - now));
}

/* ------------------------------------------------------------------ threads */
GThread *thread_create(const char *name, uint32_t entry, uint32_t prio, uint32_t stack_size, uint32_t attr) {
    GThread *t = calloc(1, sizeof *t);
    snprintf(t->name, sizeof t->name, "%s", name ? name : "");
    t->entry = entry; t->prio = prio; t->attr = attr;
    t->stack_size = (stack_size + 0xFFF) & ~0xFFFu;
    char nm[48]; snprintf(nm, sizeof nm, "stack:%s", t->name);
    t->stack_base = gmem_alloc(t->stack_size, 0x1000, nm, 0);
    /* Per-thread TLS area: 0x1000 bytes of sceKernelGetTLSAddr slots, then the block TPIDRURO points
     * to. The kernel initialises that block from the main module's TLS template: SceLibc's
     * __tls_get_addr does no allocation for module 0 (the eboot) and uses TPIDRURO as its block
     * directly. With a zeroed block, the eboot's TLS variables lose their initial values (the
     * template is ffffffff ffffffff 0 0), e.g. the per-thread index of the task system's callback
     * buckets, and every thread then shares bucket 0 and corrupts the heap. */
    const BootModule *mm = &g_boot_modules[g_boot_nmod - 1];
    if (mm->tls_memsz > 0x1000) rt_fatal(0, "main module TLS too large (%#x)", mm->tls_memsz);
    t->tls_base = gmem_alloc(0x2000, 0x1000, "tls", 0);
    if (!t->stack_base || !t->tls_base) rt_fatal(0, "out of guest memory for thread %s", t->name);
    t->cpu.r[13] = t->stack_base + t->stack_size;
    t->cpu.tpidruro = t->tls_base + 0x1000;
    if (mm->tls_filesz) memcpy(g_mem + t->cpu.tpidruro, g_mem + mm->tls_init, mm->tls_filesz);
    t->cpu.excl_addr = EXCL_NONE;
    pthread_mutex_init(&t->m, 0);
    pthread_cond_init(&t->cv, 0);
    t->uid = ko_new(KO_THREAD, t);
    return t;
}

/* ---- thread event handlers (sceKernelRegisterThreadEventHandler) ----
 * The kernel calls handler(type, threadId, arg, common) on the thread the event concerns. SceLibc
 * registers one at init (libc 0x81008864 as handler) for thread 0x10027 (every thread of the
 * process), mask EXIT; it frees the exiting thread's libc TLS blocks (its TLS slot 0x8c) through
 * libc's free hook, so it has to run on that thread before waiters see it finished. */
enum { TEV_START = 4, TEV_EXIT = 8, TEV_SYSTEM_ALL = 0x10025, TEV_PROCESS_ALL = 0x10027, TEV_MAX = 16 };
typedef struct { uint32_t uid, thid, mask, fn, common; } ThreadEv;
static ThreadEv tev[TEV_MAX];
static pthread_mutex_t tev_m = PTHREAD_MUTEX_INITIALIZER;

static void thread_events(Cpu *c, GThread *t, uint32_t type, uint32_t arg) {
    ThreadEv run[TEV_MAX]; int n = 0;
    pthread_mutex_lock(&tev_m);
    for (int i = 0; i < TEV_MAX; i++)
        if (tev[i].uid && (tev[i].mask & type) &&
            (tev[i].thid == TEV_PROCESS_ALL || tev[i].thid == TEV_SYSTEM_ALL || tev[i].thid == t->uid))
            run[n++] = tev[i];
    pthread_mutex_unlock(&tev_m);
    for (int i = 0; i < n; i++) {
        TRACE("thread %s (%08x): event %u -> handler %08x", t->name, t->uid, type, run[i].fn);
        rt_guest_call(c, run[i].fn, type, t->uid, arg, run[i].common);
    }
}

static void thread_finish(GThread *t, uint32_t status) {
    pthread_mutex_lock(&t->m);
    t->exit_status = status; t->finished = 1;
    pthread_cond_broadcast(&t->cv);
    pthread_mutex_unlock(&t->m);
    TRACE("thread %s (%08x) exits with %08x", t->name, t->uid, status);
}

static void *thread_tramp(void *arg) {
    GThread *t = arg;
    t_self = t;
    pthread_setname_np(t->name);
    thread_events(&t->cpu, t, TEV_START, 0);
    rt_call(&t->cpu, t->entry);
    uint32_t status = t->cpu.r[0];
    thread_events(&t->cpu, t, TEV_EXIT, status);
    thread_finish(t, status);
    return 0;
}

static void start_host(GThread *t, void *(*fn)(void *)) {
    pthread_attr_t a; pthread_attr_init(&a);
    pthread_attr_setstacksize(&a, 64u << 20);
    t->started = 1;
    if (pthread_create(&t->host, &a, fn, t)) rt_fatal(0, "pthread_create failed for %s", t->name);
    pthread_attr_destroy(&a);
}

/* Start a created thread with r0=r1=0 and wait for it (module_start of dependency modules). */
uint32_t thread_run_sync(GThread *t) {
    t->cpu.r[0] = 0; t->cpu.r[1] = 0; t->cpu.r[14] = 0;
    start_host(t, thread_tramp);
    pthread_join(t->host, 0);
    return t->exit_status;
}

static void *host_tramp(void *arg) {
    GThread *t = arg;
    t_self = t;
    pthread_setname_np(t->name);
    t->host_fn(t);
    thread_finish(t, 0);
    return 0;
}
void thread_start_host(GThread *t, void (*fn)(GThread *)) {
    t->host_fn = fn;
    start_host(t, host_tramp);
}

static void (*main_body_fn)(GThread *);
static void *main_tramp(void *arg) {
    GThread *t = arg;
    t_self = t;
    pthread_setname_np(t->name);
    main_body_fn(t);
    thread_finish(t, t->cpu.r[0]);
    return 0;
}
void thread_run_main(GThread *t, void (*body)(GThread *)) {
    main_body_fn = body;
    start_host(t, main_tramp);
    pthread_join(t->host, 0);
}

static void thread_exit_self(Cpu *c, uint32_t status) {
    TRACE("guest thread exit (status %08x, lr %08x)", status, c->r[14]);
    thread_events(c, t_self, TEV_EXIT, status);
    thread_finish(t_self, status);
    pthread_exit(0);
}

/* SceUID sceKernelCreateThread(name, entry, initPriority, stackSize, attr, cpuAffinityMask, option) */
HLE(c5c11ee7, sceKernelCreateThread) {
    GThread *t = thread_create(GSTR(A(0)), A(1), A(2), A(3), A(4));
    t->affinity = A(5);
    TRACE("sceKernelCreateThread(%s, entry=%08x, prio=%#x, stack=%#x, attr=%#x) -> %08x", t->name, t->entry, t->prio, A(3), t->attr, t->uid);
    RET(t->uid);
}
/* int sceKernelStartThread(uid, argSize, argBlock): the arguments are copied to the new stack */
HLE(f08de149, sceKernelStartThread) {
    GThread *t = ko_get(A(0), KO_THREAD);
    if (!t) { RET(SCE_KERNEL_ERROR_UNKNOWN_UID); return; }
    uint32_t n = A(1), src = A(2), sp = t->cpu.r[13];
    if (n && src) {
        sp = (sp - n) & ~7u;
        memmove(g_mem + sp, g_mem + src, n);
        t->cpu.r[1] = sp;
    } else t->cpu.r[1] = 0;
    t->cpu.r[0] = n; t->cpu.r[13] = sp; t->cpu.r[14] = 0;
    t->start_arg0 = n >= 4 && src ? ld32(src) : 0;
    snprintf(t->starter, sizeof t->starter, " lr=%08x", c->r[14]);
    { size_t o = strlen(t->starter); guest_chain(t->starter + o, sizeof t->starter - o); }
    TRACE("sceKernelStartThread(%s %08x, argSize=%u, arg0=%08x) from%s", t->name, t->uid, n, t->start_arg0, t->starter);
    start_host(t, thread_tramp);
    RET(0);
}
HLE(0c8a38e1, sceKernelExitThread) { thread_exit_self(c, A(0)); }
HLE(1d17decf, sceKernelExitDeleteThread) { thread_exit_self(c, A(0)); }
HLE(1bbde3d9, sceKernelDeleteThread) {
    GThread *t = ko_get(A(0), KO_THREAD);
    if (!t) { RET(SCE_KERNEL_ERROR_UNKNOWN_UID); return; }
    if (t->started && t->finished) pthread_detach(t->host);
    ko_del(t->uid);
    RET(0);
}
/* int sceKernelWaitThreadEnd(uid, int *stat, SceUInt *timeout) */
HLE(ddb395a9, sceKernelWaitThreadEnd) {
    GThread *t = ko_get(A(0), KO_THREAD);
    if (!t) { RET(SCE_KERNEL_ERROR_UNKNOWN_UID); return; }
    Deadline d = deadline(A(2));
    pthread_mutex_lock(&t->m);
    int r = 0;
    while (!t->finished && r == 0) r = cv_wait(&t->cv, &t->m, &d);
    pthread_mutex_unlock(&t->m);
    deadline_done(&d);
    if (!t->finished) { RET(SCE_KERNEL_ERROR_WAIT_TIMEOUT); return; }
    if (A(1)) st32(A(1), t->exit_status);
    RET(t->exit_status);
}
HLE(d5dc26c4, sceKernelGetThreadExitStatus) {
    GThread *t = ko_get(A(0), KO_THREAD);
    if (!t) { RET(SCE_KERNEL_ERROR_UNKNOWN_UID); return; }
    if (!t->finished) { RET(0x80028012u); return; }          /* not dormant */
    if (A(1)) st32(A(1), t->exit_status);
    RET(0);
}
HLE(0fb972f9, sceKernelGetThreadId) { RET(t_self->uid); }
HLE(c53a9848, sceKernelGetThreadCurrentPriority) { RET(t_self->prio); }
HLE(bd0139f2, sceKernelChangeThreadPriority) {
    GThread *t = A(0) ? ko_get(A(0), KO_THREAD) : t_self;
    if (t) t->prio = A(1);
    RET(0);
}
HLE(c5ffca61, sceKernelChangeThreadPriority2) {
    GThread *t = A(0) ? ko_get(A(0), KO_THREAD) : t_self;
    uint32_t old = t ? t->prio : 0;
    if (t) t->prio = A(1);
    RET(old);
}
HLE(15129174, sceKernelChangeThreadCpuAffinityMask) {
    GThread *t = A(0) ? ko_get(A(0), KO_THREAD) : t_self;
    if (t) t->affinity = A(1);
    RET(0);
}
HLE(8c57ac2a, sceKernelGetThreadCpuAffinityMask2) {
    GThread *t = A(0) ? ko_get(A(0), KO_THREAD) : t_self;
    RET(t ? t->affinity : 0);
}
HLE(cc18fbae, sceKernelChangeThreadVfpException) { RET(0); }
/* int sceKernelGetThreadInfo(uid, SceKernelThreadInfo *info) */
HLE(8d9c5461, sceKernelGetThreadInfo) {
    GThread *t = A(0) ? ko_get(A(0), KO_THREAD) : t_self;
    uint32_t p = A(1);
    if (!t || !p) { RET(SCE_KERNEL_ERROR_UNKNOWN_UID); return; }
    uint32_t sz = ld32(p);
    memset(g_mem + p + 4, 0, sz > 4 ? sz - 4 : 0);
    st32(p + 4, 0x10001);                                  /* processId */
    memcpy(g_mem + p + 8, t->name, 32);
    st32(p + 0x28, t->attr);
    st32(p + 0x2C, t->finished ? 0x10 : t->started ? 1 : 0x10);   /* RUNNING / DORMANT */
    st32(p + 0x30, t->entry);
    st32(p + 0x34, t->stack_base);
    st32(p + 0x38, t->stack_size);
    st32(p + 0x3C, t->prio); st32(p + 0x40, t->prio);
    st32(p + 0x44, t->affinity); st32(p + 0x48, t->affinity);
    st32(p + 0x5C, t->exit_status);
    RET(0);
}
/* delays: sceKernelDelayThread(us), sceKernelDelayThreadCB(us) */
HLE(4b675d05, sceKernelDelayThread) { usleep(A(0)); RET(0); }
HLE(9c0180e1, sceKernelDelayThreadCB) { kcb_process(c); usleep(A(0)); kcb_process(c); RET(0); }
/* SceUID sceKernelRegisterThreadEventHandler(name, threadId, mask, handler, common) */
HLE(6d8c0f13, sceKernelRegisterThreadEventHandler) {
    uint32_t thid = A(1), mask = A(2), fn = A(3), common = A(4);
    if (!fn || !(mask & (TEV_START | TEV_EXIT))) { RET(SCE_KERNEL_ERROR_ERROR); return; }
    pthread_mutex_lock(&tev_m);
    int i = 0;
    while (i < TEV_MAX && tev[i].uid) i++;
    if (i == TEV_MAX) { pthread_mutex_unlock(&tev_m); RET(SCE_KERNEL_ERROR_NO_MEMORY); return; }
    uint32_t uid = ko_new(KO_OTHER, &tev[i]);
    tev[i] = (ThreadEv){ uid, thid, mask, fn, common };
    pthread_mutex_unlock(&tev_m);
    rt_log("thread event handler %s: thread %#x, mask %#x, handler %08x, common %08x -> %08x",
           GSTR(A(0)), thid, mask, fn, common, uid);
    RET(uid);
}
HLE(2c8ed6f0, sceKernelUnregisterThreadEventHandler) {
    uint32_t uid = A(0);
    pthread_mutex_lock(&tev_m);
    int found = 0;
    for (int i = 0; i < TEV_MAX; i++) if (tev[i].uid == uid) { tev[i].uid = 0; found = 1; }
    pthread_mutex_unlock(&tev_m);
    if (!found) { RET(SCE_KERNEL_ERROR_UNKNOWN_UID); return; }
    ko_del(uid);
    RET(0);
}
/* ---- kernel callbacks: int func(int notifyId, int notifyCount, int notifyArg, void *common) ----
 * A callback belongs to the thread that created it and only runs on that thread, inside a *CB wait. */
typedef struct { uint32_t uid; GThread *owner; uint32_t func, common, count, arg; char name[32]; } KCallback;
#define KCB_MAX 256
static KCallback *kcbs[KCB_MAX];
static pthread_mutex_t kcb_m = PTHREAD_MUTEX_INITIALIZER;
/* SceUID sceKernelCreateCallback(name, attr, func, common) */
HLE(b19cf7e9, sceKernelCreateCallback) {
    KCallback *k = calloc(1, sizeof *k);
    k->owner = t_self; k->func = A(2); k->common = A(3);
    snprintf(k->name, sizeof k->name, "%s", GSTR(A(0)));
    k->uid = ko_new(KO_CALLBACK, k);
    pthread_mutex_lock(&kcb_m);
    for (int i = 0; i < KCB_MAX; i++) if (!kcbs[i]) { kcbs[i] = k; break; }
    pthread_mutex_unlock(&kcb_m);
    TRACE("sceKernelCreateCallback(%s, func=%08x) -> %08x", k->name, k->func, k->uid);
    RET(k->uid);
}
HLE(d469676b, sceKernelDeleteCallback) {
    KCallback *k = 0;
    pthread_mutex_lock(&kcb_m);
    for (int i = 0; i < KCB_MAX; i++) if (kcbs[i] && kcbs[i]->uid == A(0)) { k = kcbs[i]; kcbs[i] = 0; }
    pthread_mutex_unlock(&kcb_m);
    if (k) { ko_del(k->uid); free(k); }
    RET(k ? 0 : SCE_KERNEL_ERROR_UNKNOWN_UID);
}
void kcb_notify(uint32_t uid, uint32_t arg) {
    pthread_mutex_lock(&kcb_m);
    for (int i = 0; i < KCB_MAX; i++) if (kcbs[i] && kcbs[i]->uid == uid) { kcbs[i]->count++; kcbs[i]->arg = arg; }
    pthread_mutex_unlock(&kcb_m);
}
int kcb_process(Cpu *c) {
    int ran = 0;
    for (int i = 0; i < KCB_MAX; i++) {
        uint32_t func = 0, uid = 0, cnt = 0, arg = 0, common = 0;
        pthread_mutex_lock(&kcb_m);
        KCallback *k = kcbs[i];
        if (k && k->owner == t_self && k->count) {
            func = k->func; uid = k->uid; cnt = k->count; arg = k->arg; common = k->common; k->count = 0;
        }
        pthread_mutex_unlock(&kcb_m);
        if (cnt) { rt_guest_call(c, func, uid, cnt, arg, common); ran++; }
    }
    return ran;
}
/* A sync call on a UID that is not a live object of the right type means the guest loses its
 * mutual exclusion or wake-up silently: say so (a few times), since it shows up later as corruption. */
static void bad_uid(const char *fn, uint32_t uid, uint32_t lr) {
    static int n;
    if (n < 20) { n++; rt_log("%s: unknown uid %08x (lr %08x)", fn, uid, lr); }
}
/* ------------------------------------------------------------------ semaphores */
typedef struct { pthread_mutex_t m; pthread_cond_t cv; int count, max, init; uint32_t attr; char name[32]; int waiters, deleted; } Sema;
/* SceUID sceKernelCreateSema(name, attr, initVal, maxVal, option) */
HLE(1bd67366, sceKernelCreateSema) {
    Sema *s = calloc(1, sizeof *s);
    pthread_mutex_init(&s->m, 0); pthread_cond_init(&s->cv, 0);
    snprintf(s->name, sizeof s->name, "%s", GSTR(A(0)));
    s->attr = A(1); s->init = s->count = (int)A(2); s->max = (int)A(3);
    RET(ko_new(KO_SEMA, s));
    TRACE("sceKernelCreateSema(%s, %d/%d) -> %08x", s->name, s->count, s->max, c->r[0]);
}
/* Deleting wakes the waiters with WAIT_DELETE. The host struct is kept (a woken waiter still
 * holds it); kernel objects are few enough that this leak does not matter. */
HLE(db32948a, sceKernelDeleteSema) {
    Sema *s = ko_get(A(0), KO_SEMA);
    if (!s || ko_del_typed(A(0), KO_SEMA)) { bad_uid("sceKernelDeleteSema", A(0), c->r[14]); RET(SCE_KERNEL_ERROR_UNKNOWN_UID); return; }
    pthread_mutex_lock(&s->m);
    s->deleted = 1;
    pthread_cond_broadcast(&s->cv);
    pthread_mutex_unlock(&s->m);
    RET(0);
}
/* int sceKernelWaitSema(uid, signal, SceUInt *timeout) */
HLE(0c7b834b, sceKernelWaitSema) {
    Sema *s = ko_get(A(0), KO_SEMA);
    if (!s) { bad_uid("sceKernelWaitSema", A(0), c->r[14]); RET(SCE_KERNEL_ERROR_UNKNOWN_UID); return; }
    int need = (int)A(1), r = 0;
    Deadline d = deadline(A(2));
    pthread_mutex_lock(&s->m);
    s->waiters++;
    while (s->count < need && !s->deleted && r == 0) r = cv_wait(&s->cv, &s->m, &d);
    s->waiters--;
    int ok = !s->deleted && s->count >= need, del = s->deleted;
    if (ok) s->count -= need;
    pthread_mutex_unlock(&s->m);
    deadline_done(&d);
    RET(ok ? 0 : del ? SCE_KERNEL_ERROR_WAIT_DELETE : SCE_KERNEL_ERROR_WAIT_TIMEOUT);
}
HLE(866ef048, sceKernelPollSema) {
    Sema *s = ko_get(A(0), KO_SEMA);
    if (!s) { RET(SCE_KERNEL_ERROR_UNKNOWN_UID); return; }
    pthread_mutex_lock(&s->m);
    int ok = s->count >= (int)A(1);
    if (ok) s->count -= (int)A(1);
    pthread_mutex_unlock(&s->m);
    RET(ok ? 0 : SCE_KERNEL_ERROR_SEMA_ZERO);
}
HLE(e6b761d1, sceKernelSignalSema) {
    Sema *s = ko_get(A(0), KO_SEMA);
    if (!s) { RET(SCE_KERNEL_ERROR_UNKNOWN_UID); return; }
    pthread_mutex_lock(&s->m);
    s->count += (int)A(1);
    if (s->max > 0 && s->count > s->max) s->count = s->max;
    pthread_cond_broadcast(&s->cv);
    pthread_mutex_unlock(&s->m);
    RET(0);
}
HLE(595d3fa6, sceKernelGetSemaInfo) {
    Sema *s = ko_get(A(0), KO_SEMA);
    uint32_t p = A(1);
    if (!s) { RET(SCE_KERNEL_ERROR_UNKNOWN_UID); return; }
    pthread_mutex_lock(&s->m);
    st32(p + 4, A(0)); memcpy(g_mem + p + 8, s->name, 32);
    st32(p + 0x28, s->attr); st32(p + 0x2C, s->init); st32(p + 0x30, s->count);
    st32(p + 0x34, s->max); st32(p + 0x38, s->waiters);
    pthread_mutex_unlock(&s->m);
    RET(0);
}

/* ------------------------------------------------------------------ event flags */
typedef struct { pthread_mutex_t m; pthread_cond_t cv; uint32_t bits, attr, cancel_gen; int deleted; char name[32]; } Evf;
enum { EVF_OR = 1, EVF_CLEAR_ALL = 2, EVF_CLEAR_PAT = 4 };
static int evf_match(Evf *e, uint32_t pat, uint32_t mode) {
    return (mode & EVF_OR) ? (e->bits & pat) != 0 : (e->bits & pat) == pat;
}
static void evf_consume(Evf *e, uint32_t pat, uint32_t mode) {
    if (mode & EVF_CLEAR_ALL) e->bits = 0;
    if (mode & EVF_CLEAR_PAT) e->bits &= ~pat;
}
/* SceUID sceKernelCreateEventFlag(name, attr, initPattern, option) */
HLE(8516d040, sceKernelCreateEventFlag) {
    Evf *e = calloc(1, sizeof *e);
    pthread_mutex_init(&e->m, 0); pthread_cond_init(&e->cv, 0);
    snprintf(e->name, sizeof e->name, "%s", GSTR(A(0)));
    e->attr = A(1); e->bits = A(2);
    RET(ko_new(KO_EVF, e));
    TRACE("sceKernelCreateEventFlag(%s, attr=%#x, init=%#x) -> %08x", e->name, e->attr, e->bits, c->r[0]);
}
/* Deleting wakes the waiters with WAIT_DELETE (see sceKernelDeleteSema). The Aska Thread class
 * relies on this: a thread created suspended waits on its event flag, and deleting the flag is
 * how an unexecuted thread is released so that its owner's sceKernelWaitThreadEnd returns. */
HLE(5840162c, sceKernelDeleteEventFlag) {
    Evf *e = ko_get(A(0), KO_EVF);
    if (!e || ko_del_typed(A(0), KO_EVF)) { bad_uid("sceKernelDeleteEventFlag", A(0), c->r[14]); RET(SCE_KERNEL_ERROR_UNKNOWN_UID); return; }
    pthread_mutex_lock(&e->m);
    e->deleted = 1;
    pthread_cond_broadcast(&e->cv);
    pthread_mutex_unlock(&e->m);
    RET(0);
}
HLE(ec94dff7, sceKernelSetEventFlag) {
    Evf *e = ko_get(A(0), KO_EVF);
    if (!e) { RET(SCE_KERNEL_ERROR_UNKNOWN_UID); return; }
    pthread_mutex_lock(&e->m);
    e->bits |= A(1);
    pthread_cond_broadcast(&e->cv);
    pthread_mutex_unlock(&e->m);
    RET(0);
}
/* sceKernelClearEventFlag(uid, bits): bits &= pattern (the pattern lists the bits to keep) */
HLE(4cb87ca7, sceKernelClearEventFlag) {
    Evf *e = ko_get(A(0), KO_EVF);
    if (!e) { RET(SCE_KERNEL_ERROR_UNKNOWN_UID); return; }
    pthread_mutex_lock(&e->m);
    e->bits &= A(1);
    pthread_mutex_unlock(&e->m);
    RET(0);
}
static void evf_wait(Cpu *c) {        /* (uid, pattern, mode, uint *outBits, SceUInt *timeout) */
    Evf *e = ko_get(A(0), KO_EVF);
    if (!e) { bad_uid("sceKernelWaitEventFlag", A(0), c->r[14]); RET(SCE_KERNEL_ERROR_UNKNOWN_UID); return; }
    uint32_t pat = A(1), mode = A(2), out = A(3);
    Deadline d = deadline(A(4));
    pthread_mutex_lock(&e->m);
    uint32_t gen = e->cancel_gen;
    int r = 0;
    while (!evf_match(e, pat, mode) && gen == e->cancel_gen && !e->deleted && r == 0) r = cv_wait(&e->cv, &e->m, &d);
    uint32_t res;
    if (gen != e->cancel_gen) res = SCE_KERNEL_ERROR_WAIT_CANCEL;
    else if (e->deleted) res = SCE_KERNEL_ERROR_WAIT_DELETE;
    else if (evf_match(e, pat, mode)) { if (out) st32(out, e->bits); evf_consume(e, pat, mode); res = 0; }
    else { if (out) st32(out, e->bits); res = SCE_KERNEL_ERROR_WAIT_TIMEOUT; }
    pthread_mutex_unlock(&e->m);
    deadline_done(&d);
    RET(res);
}
HLE(83c0e2af, sceKernelWaitEventFlag) { evf_wait(c); }
HLE(e737b1df, sceKernelWaitEventFlagCB) { kcb_process(c); evf_wait(c); }
HLE(1fbb0fe1, sceKernelPollEventFlag) {
    Evf *e = ko_get(A(0), KO_EVF);
    if (!e) { RET(SCE_KERNEL_ERROR_UNKNOWN_UID); return; }
    uint32_t pat = A(1), mode = A(2), out = A(3), res;
    pthread_mutex_lock(&e->m);
    if (out) st32(out, e->bits);
    if (evf_match(e, pat, mode)) { evf_consume(e, pat, mode); res = 0; } else res = SCE_KERNEL_ERROR_EVF_COND;
    pthread_mutex_unlock(&e->m);
    RET(res);
}
/* int sceKernelCancelEventFlag(uid, setPattern, int *numWaitThreads) */
HLE(2a12d9b7, sceKernelCancelEventFlag) {
    Evf *e = ko_get(A(0), KO_EVF);
    if (!e) { RET(SCE_KERNEL_ERROR_UNKNOWN_UID); return; }
    pthread_mutex_lock(&e->m);
    e->bits = A(1); e->cancel_gen++;
    pthread_cond_broadcast(&e->cv);
    pthread_mutex_unlock(&e->m);
    if (A(2)) st32(A(2), 0);
    RET(0);
}

/* ------------------------------------------------------------------ lightweight mutex / condition */
typedef struct { pthread_mutex_t m; pthread_cond_t cv; GThread *owner; int count; uint32_t attr; char name[32]; } LwMutex;
typedef struct { pthread_cond_t cv; uint32_t mutex_work; int waiters, wake; char name[32]; } LwCond;
enum { LW_RECURSIVE = 2 };
static LwMutex *lwm(uint32_t work) { return work ? ko_get(ld32(work), KO_LWMUTEX) : 0; }
/* int sceKernelCreateLwMutex(work, name, attr, initCount, option) */
HLE(da6ec8ef, sceKernelCreateLwMutex) {
    LwMutex *x = calloc(1, sizeof *x);
    pthread_mutex_init(&x->m, 0); pthread_cond_init(&x->cv, 0);
    snprintf(x->name, sizeof x->name, "%s", GSTR(A(1)));
    x->attr = A(2); x->count = (int)A(3);
    if (x->count) x->owner = t_self;
    uint32_t uid = ko_new(KO_LWMUTEX, x);
    memset(g_mem + A(0), 0, 32);
    st32(A(0), uid);
    RET(0);
}
HLE(244e76d2, sceKernelDeleteLwMutex) { if (A(0)) { ko_del_typed(ld32(A(0)), KO_LWMUTEX); st32(A(0), 0); } RET(0); }
static uint32_t lw_lock(uint32_t work, int n, uint32_t tmo, int try_only) {
    LwMutex *x = lwm(work);
    if (!x) { bad_uid("sceKernelLockLwMutex", work ? ld32(work) : 0, t_self ? t_self->cpu.r[14] : 0); return SCE_KERNEL_ERROR_UNKNOWN_UID; }
    pthread_mutex_lock(&x->m);
    if (x->owner == t_self) {
        uint32_t r = 0;
        if (x->attr & LW_RECURSIVE) x->count += n; else r = 0x80028143u;    /* recursive lock of non-recursive */
        pthread_mutex_unlock(&x->m);
        return r;
    }
    if (try_only && x->owner) { pthread_mutex_unlock(&x->m); return SCE_KERNEL_ERROR_LW_MUTEX_FAILED_TO_OWN; }
    Deadline d = deadline(tmo);
    int r = 0;
    while (x->owner && r == 0) r = cv_wait(&x->cv, &x->m, &d);
    uint32_t res = 0;
    if (x->owner) res = SCE_KERNEL_ERROR_WAIT_TIMEOUT;
    else { x->owner = t_self; x->count = n; }
    pthread_mutex_unlock(&x->m);
    deadline_done(&d);
    return res;
}
HLE(46e7be7b, sceKernelLockLwMutex) { RET(lw_lock(A(0), (int)A(1), A(2), 0)); }
HLE(3148c6b6, sceKernelLockLwMutexCB) { RET(lw_lock(A(0), (int)A(1), A(2), 0)); }
HLE(a6a2c915, sceKernelTryLockLwMutex) { RET(lw_lock(A(0), (int)A(1), 0, 1)); }
HLE(91fa6614, sceKernelUnlockLwMutex) {
    LwMutex *x = lwm(A(0));
    if (!x) { bad_uid("sceKernelUnlockLwMutex", A(0) ? ld32(A(0)) : 0, c->r[14]); RET(SCE_KERNEL_ERROR_UNKNOWN_UID); return; }
    pthread_mutex_lock(&x->m);
    uint32_t res = 0;
    if (x->owner != t_self) res = 0x80028144u;                         /* not owned */
    else if ((x->count -= (int)A(1)) <= 0) { x->count = 0; x->owner = 0; pthread_cond_broadcast(&x->cv); }
    pthread_mutex_unlock(&x->m);
    RET(res);
}
/* int sceKernelCreateLwCond(work, name, attr, LwMutexWork *mutex, option) */
HLE(48c7eae6, sceKernelCreateLwCond) {
    LwCond *k = calloc(1, sizeof *k);
    pthread_cond_init(&k->cv, 0);
    snprintf(k->name, sizeof k->name, "%s", GSTR(A(1)));
    k->mutex_work = A(3);
    uint32_t uid = ko_new(KO_LWCOND, k);
    memset(g_mem + A(0), 0, 16);
    st32(A(0), uid);
    RET(0);
}
HLE(721f6cb3, sceKernelDeleteLwCond) { if (A(0)) { ko_del_typed(ld32(A(0)), KO_LWCOND); st32(A(0), 0); } RET(0); }
/* int sceKernelWaitLwCond(work, SceUInt *timeout): releases the associated LwMutex while waiting */
HLE(e1878282, sceKernelWaitLwCond) {
    LwCond *k = ko_get(ld32(A(0)), KO_LWCOND);
    LwMutex *x = k ? lwm(k->mutex_work) : 0;
    if (!x) { RET(SCE_KERNEL_ERROR_UNKNOWN_UID); return; }
    Deadline d = deadline(A(1));
    pthread_mutex_lock(&x->m);
    if (x->owner != t_self) { pthread_mutex_unlock(&x->m); RET(0x80028144u); return; }
    int saved = x->count;
    x->owner = 0; x->count = 0;
    pthread_cond_broadcast(&x->cv);
    k->waiters++;
    int r = 0;
    while (k->wake == 0 && r == 0) r = cv_wait(&k->cv, &x->m, &d);
    uint32_t res = 0;
    if (k->wake > 0) k->wake--; else res = SCE_KERNEL_ERROR_WAIT_TIMEOUT;
    k->waiters--;
    while (x->owner) pthread_cond_wait(&x->cv, &x->m);               /* re-acquire */
    x->owner = t_self; x->count = saved;
    pthread_mutex_unlock(&x->m);
    deadline_done(&d);
    RET(res);
}
static void lwcond_signal(Cpu *c, int all) {
    LwCond *k = ko_get(ld32(A(0)), KO_LWCOND);
    LwMutex *x = k ? lwm(k->mutex_work) : 0;
    if (!x) { RET(SCE_KERNEL_ERROR_UNKNOWN_UID); return; }
    pthread_mutex_lock(&x->m);
    if (k->waiters > k->wake) {
        if (all) k->wake = k->waiters; else k->wake++;
        pthread_cond_broadcast(&k->cv);
    }
    pthread_mutex_unlock(&x->m);
    RET(0);
}
HLE(3ac63b9a, sceKernelSignalLwCond) { lwcond_signal(c, 0); }
HLE(e5241a0c, sceKernelSignalLwCondAll) { lwcond_signal(c, 1); }

/* ------------------------------------------------------------------ memory blocks */
/* SceUID sceKernelAllocMemBlock(name, type, size, opt) */
HLE(b9d5ebde, sceKernelAllocMemBlock) {
    uint32_t type = A(1), size = A(2), opt = A(3);
    uint32_t align = (type == 0x09408060u) ? 0x40000 : 0x1000;      /* CDRAM: 256 KiB granularity */
    if (opt && ld32(opt) >= 12 && (ld32(opt + 4) & 4)) align = ld32(opt + 8);   /* attr HAS_ALIGNMENT */
    uint32_t uid = 0;
    uint32_t base = gmem_alloc(size, align, GSTR(A(0)), &uid);
    TRACE("sceKernelAllocMemBlock(%s, type=%08x, size=%#x) -> %08x @ %08x", GSTR(A(0)), type, size, uid, base);
    RET(base ? uid : SCE_KERNEL_ERROR_NO_MEMORY);
}
HLE(a91e15ee, sceKernelFreeMemBlock) { gmem_free(A(0)); RET(0); }
HLE(b8ef5818, sceKernelGetMemBlockBase) {
    struct { uint32_t base, size, uid; } *b = ko_get(A(0), KO_MEMBLOCK);
    if (!b) { RET(SCE_KERNEL_ERROR_UNKNOWN_UID); return; }
    st32(A(1), b->base);
    RET(0);
}
HLE(a33b99d1, sceKernelFindMemBlockByAddr) {
    uint32_t uid = gmem_find(A(0), 0, 0);
    RET(uid ? uid : SCE_KERNEL_ERROR_ILLEGAL_ADDR);
}
HLE(87cc580b, sceKernelGetFreeMemorySize) {
    uint32_t p = A(0);
    st32(p + 4, 0x0E000000u); st32(p + 8, 0x06000000u); st32(p + 12, 0x01000000u);   /* plausible Vita values */
    RET(0);
}

/* ------------------------------------------------------------------ TLS, process, modules */
HLE(b295eb61, sceKernelGetTLSAddr) {
    uint32_t key = A(0);
    RET(key < 0x400 ? t_self->tls_base + 4 * key : 0);
}
HLE(2be3e066, sceKernelGetProcessParam) { RET(g_process_param_addr); }
HLE(9dcb4b7a, sceKernelGetProcessId) { RET(0x10001); }
HLE(7595d9aa, sceKernelExitProcess) {
    rt_log("sceKernelExitProcess(%d)", (int)A(0));
    fflush(stdout);
    _exit((int)A(0));
}
HLE(eb6e50bb, sceKernelCallAbortHandler) { rt_fatal(c, "sceKernelCallAbortHandler (guest abort())"); }
HLE(37691bf8, __stack_chk_fail) { rt_fatal(c, "__stack_chk_fail: guest stack smashing detected"); }
HLE(4373b548, __sce_aeabi_idiv0) { RET(0); }
HLE(fb235848, __sce_aeabi_ldiv0) { RET64(0); }
HLE(2dcc4afa, sceKernelLoadStartModule) {
    rt_log("sceKernelLoadStartModule(%s) refused (modules are linked statically)", GSTR(A(0)));
    RET(0x8002D01Cu);
}
/* SceKernelModuleInfo (0x1B8): size, modid, attr/ver, name[28] @0xC, start/stop @0x2C/0x30,
 * tlsInit/tlsInitSize/tlsAreaSize @0x48/0x4C/0x50, path[256] @0x54, segments[4] @0x154 (0x18 each), state @0x1B4 */
static void put_module_info(const BootModule *m, uint32_t p) {
    uint32_t sz = ld32(p);
    memset(g_mem + p + 4, 0, (sz > 4 && sz <= 0x1B8 ? sz : 0x1B8) - 4);
    st32(p + 4, m->uid);
    snprintf((char *)g_mem + p + 0xC, 28, "%s", m->modname);
    st32(p + 0x2C, m->module_start);
    st32(p + 0x48, m->tls_init); st32(p + 0x4C, m->tls_filesz); st32(p + 0x50, m->tls_memsz);
    snprintf((char *)g_mem + p + 0x54, 256, "app0:%s", m->name);
    for (uint32_t i = 0; i < m->nseg && i < 4; i++) {
        uint32_t s = p + 0x154 + 0x18 * i;
        st32(s, 0x18); st32(s + 4, i ? 6 : 5);
        st32(s + 8, m->seg[i].vaddr); st32(s + 12, m->seg[i].memsz); st32(s + 16, m->seg[i].filesz);
    }
}
static const BootModule *module_by_addr(uint32_t a) {
    for (uint32_t i = 0; i < g_boot_nmod; i++)
        for (uint32_t k = 0; k < g_boot_modules[i].nseg; k++) {
            const BootSeg *s = &g_boot_modules[i].seg[k];
            if (a >= s->vaddr && a - s->vaddr < s->memsz) return &g_boot_modules[i];
        }
    return 0;
}
/* int sceKernelGetModuleInfoByAddr(const void *addr, SceKernelModuleInfo *info) */
HLE(d11a5103, sceKernelGetModuleInfoByAddr) {
    const BootModule *m = module_by_addr(A(0));
    TRACE("sceKernelGetModuleInfoByAddr(%08x) -> %s", A(0), m ? m->name : "none");
    if (!m) { RET(0x8002D082u); return; }                     /* module not found */
    put_module_info(m, A(1));
    RET(0);
}
HLE(15e2a45d, sceKernelCallModuleExit) { RET(0); }
HLE(79a0160a, sceSysmoduleLoadModule) { TRACE("sceSysmoduleLoadModule(%#x)", A(0)); RET(0); }
HLE(31d87805, sceSysmoduleUnloadModule) { RET(0); }
HLE(53099b7a, sceSysmoduleIsLoaded) { RET(0); }
HLE(fff8f7f0, sceAppMgrIsGameProgram) { RET(0); }
HLE(2252890c, sceKernelPowerTick) { RET(0); }
HLE(3ce187b6, scePowerSetConfigurationMode) { RET(0); }
HLE(78e702d3, sceKernelSetGPO) { RET(0); }

/* ------------------------------------------------------------------ time */
HLE(b110c123, sceKernelGetProcessTimeWide) { RET64(rt_time_us()); }
HLE(f4ee4fa9, sceKernelGetSystemTimeWide) { RET64(rt_time_us()); }
HLE(9e45da09, sceKernelLibcClock) { RET((uint32_t)rt_time_us()); }
HLE(0039be45, sceKernelLibcTime) {
    uint32_t t = (uint32_t)time(0);
    if (A(0)) st32(A(0), t);
    RET(t);
}
HLE(4b879059, sceKernelLibcGettimeofday) {
    struct timeval tv; gettimeofday(&tv, 0);
    if (A(0)) { st32(A(0), (uint32_t)tv.tv_sec); st32(A(0) + 4, (uint32_t)tv.tv_usec); }
    if (A(1)) { st32(A(1), 0); st32(A(1) + 4, 0); }
    RET(0);
}
static void put_tm(uint32_t p, const struct tm *t) {
    int v[9] = { t->tm_sec, t->tm_min, t->tm_hour, t->tm_mday, t->tm_mon, t->tm_year, t->tm_wday, t->tm_yday, t->tm_isdst };
    for (int i = 0; i < 9; i++) st32(p + 4 * i, (uint32_t)v[i]);
}
HLE(bca437cd, sceKernelLibcGmtime_r) {
    time_t t = (time_t)ld32(A(0)); struct tm r; gmtime_r(&t, &r); put_tm(A(1), &r); RET(A(1));
}
HLE(94f041ed, sceKernelLibcLocaltime_r) {
    time_t t = (time_t)ld32(A(0)); struct tm r; localtime_r(&t, &r); put_tm(A(1), &r); RET(A(1));
}
HLE(890bdc39, sceKernelLibcMktime) {
    uint32_t p = A(0); struct tm r = { 0 };
    int *f[9] = { &r.tm_sec, &r.tm_min, &r.tm_hour, &r.tm_mday, &r.tm_mon, &r.tm_year, &r.tm_wday, &r.tm_yday, &r.tm_isdst };
    for (int i = 0; i < 9; i++) *f[i] = (int)ld32(p + 4 * i);
    time_t t = mktime(&r);
    put_tm(p, &r);
    RET((uint32_t)t);
}
/* SceDateTime { u16 year, month, day, hour, minute, second; u32 microsecond } */
static void put_datetime(uint32_t p, const struct tm *t, uint32_t us) {
    st16(p, (uint16_t)(t->tm_year + 1900)); st16(p + 2, (uint16_t)(t->tm_mon + 1)); st16(p + 4, (uint16_t)t->tm_mday);
    st16(p + 6, (uint16_t)t->tm_hour); st16(p + 8, (uint16_t)t->tm_min); st16(p + 10, (uint16_t)t->tm_sec);
    st32(p + 12, us);
}
#define RTC_EPOCH_TICKS 62135596800000000ull       /* µs from 0001-01-01 to 1970-01-01 */
HLE(70fde8f1, sceRtcGetCurrentClock) {
    struct timeval tv; gettimeofday(&tv, 0);
    time_t s = tv.tv_sec + (int32_t)A(1) * 60; struct tm r; gmtime_r(&s, &r);
    put_datetime(A(0), &r, (uint32_t)tv.tv_usec); RET(0);
}
HLE(0572eddc, sceRtcGetCurrentClockLocalTime) {
    struct timeval tv; gettimeofday(&tv, 0);
    time_t s = tv.tv_sec; struct tm r; localtime_r(&s, &r);
    put_datetime(A(0), &r, (uint32_t)tv.tv_usec); RET(0);
}
HLE(23f79274, sceRtcGetCurrentTick) {
    struct timeval tv; gettimeofday(&tv, 0);
    st64(A(0), RTC_EPOCH_TICKS + (uint64_t)tv.tv_sec * 1000000u + tv.tv_usec); RET(0);
}
HLE(811313b3, sceRtcGetTickResolution) { RET(1000000); }
/* int sceRtcGetTime64_t(const SceDateTime *time, SceUInt64 *t) */
HLE(c995de02, sceRtcGetTime64_t) {
    uint32_t p = A(0); struct tm r = { 0 };
    r.tm_year = ld16(p) - 1900; r.tm_mon = ld16(p + 2) - 1; r.tm_mday = ld16(p + 4);
    r.tm_hour = ld16(p + 6); r.tm_min = ld16(p + 8); r.tm_sec = ld16(p + 10);
    st64(A(1), (uint64_t)timegm(&r)); RET(0);
}
/* int sceRtcSetTime64_t(SceDateTime *time, SceUInt64 t): t in r2:r3 */
HLE(a6c36b6a, sceRtcSetTime64_t) {
    time_t s = (time_t)(((uint64_t)A(3) << 32) | A(2)); struct tm r; gmtime_r(&s, &r);
    put_datetime(A(0), &r, 0); RET(0);
}

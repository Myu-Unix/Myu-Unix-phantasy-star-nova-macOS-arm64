/* Whole-program entry point: load the linked modules into guest memory, start the main guest thread,
 * run every module_start (dependencies first, then the game's crt0) on it.
 *
 * usage: nova [--trace]           (run from the repository root; NOVA_TRACE=1 also enables the trace)
 */
#include "hle.h"
#include "boot.h"
void present_main(GThread *guest_main);
#include <dlfcn.h>
#include <execinfo.h>
#include <signal.h>
#include <stdarg.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

int g_trace;
uint32_t g_process_param_addr;
extern const char *const g_hle_names[][2];

/* ---------------------------------------------------------------- logging */
static pthread_mutex_t log_m = PTHREAD_MUTEX_INITIALIZER;
void rt_log(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    pthread_mutex_lock(&log_m);
    char who[24];
    if (t_self) snprintf(who, sizeof who, "%.12s/%03x", t_self->name, t_self->uid & 0xFFF); else strcpy(who, "host");
    fprintf(stderr, "[%8.3f %-16.16s] ", rt_time_us() / 1e6, who);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    pthread_mutex_unlock(&log_m);
    va_end(ap);
}
void rt_debug_report(Cpu *c, const char *why);           /* heaplog.c */
_Noreturn void rt_fatal(Cpu *c, const char *fmt, ...) {
    if (c) rt_debug_report(c, "fatal");
    va_list ap; va_start(ap, fmt);
    pthread_mutex_lock(&log_m);
    fprintf(stderr, "FATAL [%s]: ", t_self ? t_self->name : "host");
    vfprintf(stderr, fmt, ap);
    if (c) {
        fprintf(stderr, "\n  lr=%08x sp=%08x", c->r[14], c->r[13]);
        for (int i = 0; i < 13; i++) fprintf(stderr, "%s r%d=%08x", i % 7 ? "" : "\n ", i, c->r[i]);
    }
    fputc('\n', stderr);
    { char ch[640]; guest_chain(ch, sizeof ch); fprintf(stderr, "  guest call chain (innermost first):%s\n", ch); }
    if (t_self && t_self->starter[0])
        fprintf(stderr, "  thread %s (%08x, entry %08x, start arg0 %08x) was started from:%s\n",
                t_self->name, t_self->uid, t_self->entry, t_self->start_arg0, t_self->starter);
    pthread_mutex_unlock(&log_m);
    va_end(ap);
    fflush(stdout);
    _exit(3);
}
uint32_t rt_guest_call(Cpu *c, uint32_t fn, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
    Cpu saved = *c;
    c->r[0] = a0; c->r[1] = a1; c->r[2] = a2; c->r[3] = a3; c->r[14] = 0;
    c->r[13] = (c->r[13] - 64) & ~7u;                  /* leave the HLE caller's outgoing args alone */
    rt_call(c, fn);
    uint32_t r = c->r[0];
    *c = saved;
    c->excl_addr = EXCL_NONE;                          /* like an exception return: clears the monitor */
    return r;
}
void rt_call_missing(Cpu *c, uint32_t target) {
    /* A null target is nearly always a virtual call through a dead or unconstructed object: show
     * the object in r0 and the vtable it points to. */
    uint32_t o = c->r[0];
    if (target == 0 && o >= 0x80000000u && o < 0xFFFFFFC0u) {
        fprintf(stderr, "  object r0=%08x:", o);
        for (int i = 0; i < 8; i++) fprintf(stderr, " %08x", ld32(o + 4 * i));
        uint32_t vt = ld32(o);
        if (vt >= 0x80000000u && vt < 0xFFFFFFC0u) {
            fprintf(stderr, "\n  vtable %08x:", vt);
            for (int i = 0; i < 8; i++) fprintf(stderr, " %08x", ld32(vt + 4 * i));
        }
        fputc('\n', stderr);
    }
    /* NOVA_LENIENT=1: a workaround to keep playing (e.g. to reach a save) past a call through a dead object:
     * the call does nothing and returns 0. The game state may already be corrupt, so never use it to judge
     * correctness. */
    static int lenient = -1;
    if (lenient < 0) lenient = getenv("NOVA_LENIENT") && atoi(getenv("NOVA_LENIENT"));
    {   /* the full report (registers, memory blocks, heap history) at the first bad call of each of 4 call sites */
        static uint32_t sites[4]; static int nsites; static pthread_mutex_t sm = PTHREAD_MUTEX_INITIALIZER;
        int fresh = 0;
        pthread_mutex_lock(&sm);
        int k = 0; while (k < nsites && sites[k] != c->r[14]) k++;
        if (k == nsites && nsites < 4) { sites[nsites++] = c->r[14]; fresh = 1; }
        pthread_mutex_unlock(&sm);
        if (fresh && lenient) { char why[64]; snprintf(why, sizeof why, "indirect call to %08x (lr %08x)", target, c->r[14]); rt_debug_report(c, why); }
    }
    if (lenient) {
        static _Atomic int n;
        char ch[640]; guest_chain(ch, sizeof ch);
        if (n++ < 200)
            rt_log("NOVA_LENIENT: skipped indirect call to %08x (lr=%08x r0=%08x), chain:%s", target, c->r[14], c->r[0], ch);
        c->r[0] = 0; c->r[1] = 0;
        return;
    }
    rt_fatal(c, "indirect call to %08x: no lifted function starts there", target);
}
/* an indirect callee came back with a different sp (runtime.c rt_call): RESEARCH.md §24. Logged for the first
 * 32 distinct callees, with the guest chain; the first one also gets the full debug report. */
void rt_sp_mismatch(Cpu *c, uint32_t target, uint32_t sp_before) {
    static uint32_t seen[32]; static int nseen; static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
    int fresh = 0, first = 0;
    pthread_mutex_lock(&m);
    int k = 0; while (k < nseen && seen[k] != (target & ~1u)) k++;
    if (k == nseen && nseen < 32) { seen[nseen++] = target & ~1u; fresh = 1; first = nseen == 1; }
    pthread_mutex_unlock(&m);
    if (!fresh) return;
    char ch[640]; guest_chain(ch, sizeof ch);
    rt_log("SP MISMATCH: indirect call to %08x changed sp %08x -> %08x (%+d); r4=%08x r5=%08x"
           " r6=%08x r7=%08x; chain:%s", target, sp_before, c->r[13], (int)(c->r[13] - sp_before),
           c->r[4], c->r[5], c->r[6], c->r[7], ch);
    if (first) { char why[96]; snprintf(why, sizeof why, "sp mismatch after indirect call to %08x", target); rt_debug_report(c, why); }
}
/* guest call chain from the host stack: lifted functions are named f_<guest address> */
void guest_chain(char *out, size_t cap) {
    void *bt[64]; int n = backtrace(bt, 64);
    char **sy = backtrace_symbols(bt, n);
    size_t o = 0; out[0] = 0;
    for (int i = 0; i < n && sy; i++) {
        const char *f = strstr(sy[i], " f_");
        if (f && o + 12 < cap) o += snprintf(out + o, cap - o, " %.8s", f + 3);
    }
    free(sy);
}
void rt_trace_import(Cpu *c, const char *name) {
    char ch[640] = "";
    if (g_trace > 2) guest_chain(ch, sizeof ch);
    rt_log("> %s(%08x, %08x, %08x, %08x) lr=%08x%s%s", name, c->r[0], c->r[1], c->r[2], c->r[3], c->r[14],
           *ch ? "  <-" : "", ch);
}
void rt_hle_missing(Cpu *c, uint32_t nid, const char *name) {
    static int stub = -1;                          /* NOVA_HLE_STUB=1: keep going, return 0 (0 or unset: stop) */
    if (stub < 0) stub = getenv("NOVA_HLE_STUB") && atoi(getenv("NOVA_HLE_STUB"));
    if (stub) {
        rt_log("HLE missing, stubbed: %s (NID %08x) lr=%08x", name, nid, c->r[14]);
        c->r[0] = 0;
        return;
    }
    rt_fatal(c, "HLE not implemented: %s (NID %08x)", name, nid);
}

uint64_t rt_time_us(void) {
    static uint64_t t0;
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t t = (uint64_t)ts.tv_sec * 1000000u + ts.tv_nsec / 1000;
    if (!t0) t0 = t;
    return t - t0;
}

/* ---------------------------------------------------------------- kernel object table
 * A UID encodes its slot AND the slot's generation: UID_BASE + 2 * (gen * KO_MAX + slot). Deleting an object
 * bumps its slot's generation, so a stale UID (an object already deleted) resolves to nothing instead of to
 * whatever object took the slot later. Slots are also handed out round-robin, so a freed slot waits a whole
 * lap before reuse. Before (2026-12-16) the UID was the slot alone: the game creates and deletes thousands of
 * event flags, semaphores and lightweight mutexes, the table wrapped after ~10 minutes of play, and a stale
 * UID then silently waited on, signalled or deleted an unrelated live object of the same type.
 * Every lookup of a stale UID is logged with the guest call chain (first 50): that is a game bug or an HLE
 * bug, and on the Vita it would return an unknown-id error, which is what ko_get now gives. */
#define KO_MAX 65536
#define KO_GENS 8191                    /* keeps every UID below 0x80000000 (UIDs are positive ints) */
#define UID_BASE 0x40010001u            /* odd, like real UIDs */
static struct { int type; uint32_t gen; void *p; } ko[KO_MAX];
static uint32_t ko_next;
static uint64_t ko_created;
static pthread_mutex_t ko_m = PTHREAD_MUTEX_INITIALIZER;
static uint32_t ko_uid(uint32_t i) { return UID_BASE + 2 * (ko[i].gen * KO_MAX + i); }
/* slot of a UID, or -1; *gen gets the generation it names */
static int ko_slot(uint32_t uid, uint32_t *gen) {
    if (uid < UID_BASE || (uid & 1) != 1) return -1;
    uint32_t k = (uid - UID_BASE) / 2;
    if (k / KO_MAX >= KO_GENS) return -1;
    *gen = k / KO_MAX;
    return (int)(k % KO_MAX);
}
static void ko_stale(uint32_t uid, int i, int want) {     /* ko_m held */
    static int n;
    if (n >= 50) return;
    n++;
    char ch[640]; guest_chain(ch, sizeof ch);
    rt_log("ko: STALE uid %08x (type %d wanted; slot %d now holds type %d, gen %u, uid %08x), chain:%s",
           uid, want, i, ko[i].type, ko[i].gen, ko_uid((uint32_t)i), ch);
}
uint32_t ko_new(int type, void *p) {
    pthread_mutex_lock(&ko_m);
    for (uint32_t n = 0; n < KO_MAX; n++) {
        uint32_t i = (ko_next + n) % KO_MAX;
        if (ko[i].type == KO_FREE) {
            ko[i].type = type; ko[i].p = p; ko_next = i + 1;
            uint32_t uid = ko_uid(i);
            int report = ++ko_created % 10000 == 0;
            uint32_t live = 0;
            if (report) for (uint32_t j = 0; j < KO_MAX; j++) live += ko[j].type != KO_FREE;
            pthread_mutex_unlock(&ko_m);
            if (report) rt_log("ko: %llu objects created so far, %u live", (unsigned long long)ko_created, live);
            return uid;
        }
    }
    pthread_mutex_unlock(&ko_m);
    rt_fatal(0, "kernel object table full");
}
void *ko_get(uint32_t uid, int type) {
    uint32_t g; int i = ko_slot(uid, &g);
    if (i < 0) return 0;
    pthread_mutex_lock(&ko_m);
    void *p = 0;
    if (ko[i].gen != g) ko_stale(uid, i, type);
    else if (ko[i].type == type) p = ko[i].p;
    pthread_mutex_unlock(&ko_m);
    return p;
}
static void ko_free_slot(int i) { ko[i].type = KO_FREE; ko[i].p = 0; ko[i].gen = (ko[i].gen + 1) % KO_GENS; }
int ko_del_typed(uint32_t uid, int type) {
    uint32_t g; int i = ko_slot(uid, &g);
    if (i < 0) return -1;
    pthread_mutex_lock(&ko_m);
    int ok = ko[i].gen == g && ko[i].type == type;
    if (ok) ko_free_slot(i);
    else if (ko[i].gen != g) ko_stale(uid, i, type);
    pthread_mutex_unlock(&ko_m);
    return ok ? 0 : -1;
}
void ko_del(uint32_t uid) {
    uint32_t g; int i = ko_slot(uid, &g);
    if (i < 0) return;
    pthread_mutex_lock(&ko_m);
    if (ko[i].gen == g && ko[i].type != KO_FREE) ko_free_slot(i);
    else if (ko[i].gen != g) ko_stale(uid, i, -1);
    pthread_mutex_unlock(&ko_m);
}

/* ---------------------------------------------------------------- guest memory blocks
 * One region between the main image and the system modules; first-fit over a sorted block list
 * (blocks are few and large). */
#define GMEM_LO 0x83000000u
#define GMEM_HI 0xDFF00000u
typedef struct GBlock { uint32_t base, size, uid; char name[32]; struct GBlock *next; } GBlock;
static GBlock *gblocks;
static pthread_mutex_t gmem_m = PTHREAD_MUTEX_INITIALIZER;
uint32_t gmem_alloc(uint32_t size, uint32_t align, const char *name, uint32_t *uid_out) {
    if (align < 0x1000) align = 0x1000;
    size = (size + 0xFFF) & ~0xFFFu;
    pthread_mutex_lock(&gmem_m);
    uint32_t at = GMEM_LO;
    GBlock **pp = &gblocks;
    for (;;) {
        at = (at + align - 1) & ~(align - 1);
        GBlock *b = *pp;
        uint32_t lim = b ? b->base : GMEM_HI;
        if ((uint64_t)at + size <= lim) break;
        if (!b) { pthread_mutex_unlock(&gmem_m); return 0; }
        at = b->base + b->size;
        pp = &b->next;
    }
    GBlock *nb = calloc(1, sizeof *nb);
    nb->base = at; nb->size = size; nb->next = *pp;
    snprintf(nb->name, sizeof nb->name, "%s", name ? name : "");
    *pp = nb;
    nb->uid = ko_new(KO_MEMBLOCK, nb);
    pthread_mutex_unlock(&gmem_m);                     /* never-used and freed pages are zero */
    if (uid_out) *uid_out = nb->uid;
    return at;
}
void gmem_free(uint32_t uid) {
    pthread_mutex_lock(&gmem_m);
    for (GBlock **pp = &gblocks; *pp; pp = &(*pp)->next)
        if ((*pp)->uid == uid) {
            GBlock *b = *pp; *pp = b->next;
            /* Freed pages read as zero. Blocks are 4 KiB-granular but the host page is 16 KiB on arm64
             * macOS, and mmap rounds a MAP_FIXED range out to whole pages, which used to zero the start
             * of the next block. Release only the whole host pages inside the block; memset the edges. */
            uint32_t pg = (uint32_t)getpagesize(), lo = b->base, hi = b->base + b->size;
            uint32_t plo = (lo + pg - 1) & ~(pg - 1), phi = hi & ~(pg - 1);
            if (plo < phi) {
                memset(g_mem + lo, 0, plo - lo);
                mmap(g_mem + plo, phi - plo, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
                memset(g_mem + phi, 0, hi - phi);
            } else memset(g_mem + lo, 0, hi - lo);
            ko_del(uid); free(b);
            break;
        }
    pthread_mutex_unlock(&gmem_m);
}
/* name of the guest memory block holding addr ("stack:Aska", "ASKA_HEAP", ...), or NULL; per-thread copy */
const char *gmem_name(uint32_t addr, uint32_t *base) {
    static __thread char nm[32];
    const char *r = 0;
    pthread_mutex_lock(&gmem_m);
    for (GBlock *b = gblocks; b; b = b->next)
        if (addr >= b->base && addr - b->base < b->size) { snprintf(nm, sizeof nm, "%s", b->name); if (base) *base = b->base; r = nm; break; }
    pthread_mutex_unlock(&gmem_m);
    return r;
}
uint32_t gmem_find(uint32_t addr, uint32_t *base, uint32_t *size) {
    uint32_t uid = 0;
    pthread_mutex_lock(&gmem_m);
    for (GBlock *b = gblocks; b; b = b->next)
        if (addr >= b->base && addr - b->base < b->size) { uid = b->uid; if (base) *base = b->base; if (size) *size = b->size; break; }
    pthread_mutex_unlock(&gmem_m);
    return uid;
}

/* ---------------------------------------------------------------- loading */
static void load_module(const BootModule *m) {
    FILE *f = fopen(m->elf, "rb");
    if (!f) { perror(m->elf); exit(2); }
    uint8_t eh[52]; fread(eh, 1, 52, f);
    uint32_t phoff; uint16_t phnum; memcpy(&phoff, eh + 28, 4); memcpy(&phnum, eh + 44, 2);
    uint32_t k = 0;
    for (int i = 0; i < phnum; i++) {
        uint32_t p[8];
        fseek(f, phoff + 32 * i, SEEK_SET); fread(p, 4, 8, f);
        if (p[0] != 1) continue;
        if (k >= m->nseg || p[2] != m->seg[k].vaddr) { fprintf(stderr, "%s: segment mismatch\n", m->elf); exit(2); }
        fseek(f, p[1], SEEK_SET);
        if (fread(g_mem + p[2], 1, p[4], f) != p[4]) { fprintf(stderr, "%s: short read\n", m->elf); exit(2); }
        k++;
    }
    fclose(f);
}

/* ---------------------------------------------------------------- read-only text
 * On the Vita each module's first segment (code + rodata, vtables included) is mapped R-X. Mapping it
 * read-only here turns a stray guest or HLE write into an immediate, attributed crash instead of a
 * corrupted vtable found much later. Only whole host pages inside the segment are protected (the
 * host page is 16 KiB on arm64 macOS). NOVA_RO=0 turns this off. */
static struct { uint32_t lo, hi; } ro[8];
static int nro;
static struct sigaction ro_old_bus, ro_old_segv;
static void ro_handler(int sig, siginfo_t *si, void *uc_) {
    uintptr_t a = (uintptr_t)si->si_addr;
    if (a >= (uintptr_t)g_mem && a - (uintptr_t)g_mem < (1ull << 32)) {
        uint32_t ga = (uint32_t)(a - (uintptr_t)g_mem);
        for (int i = 0; i < nro; i++)
            if (ga >= ro[i].lo && ga < ro[i].hi) {
                ucontext_t *uc = uc_;
                Dl_info di = { 0 }; dladdr((void *)uc->uc_mcontext->__ss.__pc, &di);
                rt_fatal(t_self ? &t_self->cpu : 0, "write to read-only guest text/rodata at %08x (holds %08x) from %s",
                         ga, ld32(ga & ~3u), di.dli_sname ? di.dli_sname : "?");
            }
    }
    struct sigaction *o = sig == SIGBUS ? &ro_old_bus : &ro_old_segv;
    if (o->sa_flags & SA_SIGINFO) o->sa_sigaction(sig, si, uc_);
    else { signal(sig, o->sa_handler == SIG_IGN ? SIG_DFL : o->sa_handler); raise(sig); }
}
static void protect_text(void) {
    if (getenv("NOVA_RO") && !atoi(getenv("NOVA_RO"))) return;
    uint32_t pg = (uint32_t)getpagesize();
    for (uint32_t i = 0; i < g_boot_nmod && nro < 8; i++) {
        const BootSeg *s = &g_boot_modules[i].seg[0];
        uint32_t lo = (s->vaddr + pg - 1) & ~(pg - 1), end = s->vaddr + s->memsz;
        uint32_t hi = (end + pg - 1) & ~(pg - 1);          /* the tail page too, if nothing else shares it */
        for (uint32_t j = 0; j < g_boot_nmod; j++)
            for (uint32_t k = 0; k < g_boot_modules[j].nseg; k++) {
                uint32_t v = g_boot_modules[j].seg[k].vaddr;
                if (v >= end && v < hi) hi = end & ~(pg - 1);
            }
        if (hi <= lo) continue;
        if (mprotect(g_mem + lo, hi - lo, PROT_READ)) { perror("mprotect text"); continue; }
        ro[nro].lo = lo; ro[nro].hi = hi; nro++;
        rt_log("%s: text %08x..%08x read-only", g_boot_modules[i].name, lo, hi);
    }
    struct sigaction sa = { 0 };
    sa.sa_sigaction = ro_handler; sa.sa_flags = SA_SIGINFO | SA_ONSTACK; sigemptyset(&sa.sa_mask);
    sigaction(SIGBUS, &sa, &ro_old_bus); sigaction(SIGSEGV, &sa, &ro_old_segv);
}

static void main_body(GThread *t) {
    Cpu *c = &t->cpu;
    for (uint32_t i = 0; i < g_boot_nmod; i++) {
        const BootModule *m = &g_boot_modules[i];
        if (!m->module_start) continue;
        rt_log("module_start %s @ %08x", m->name, m->module_start);
        uint32_t r;
        if (i + 1 < g_boot_nmod) {
            /* Like the Vita loader: a dependency's module_start runs on its own thread (libc ends it
             * with sceKernelExitThread(status) instead of returning). */
            char nm[64]; snprintf(nm, sizeof nm, "%s_start", m->name);
            r = thread_run_sync(thread_create(nm, m->module_start, 0x10000100u, 0x40000, 0));
        } else {
            c->r[0] = 0; c->r[1] = 0; c->r[14] = 0;
            rt_call(c, m->module_start);
            r = c->r[0];
        }
        rt_log("module_start %s returned %08x", m->name, r);
    }
}

int main(int argc, char **argv) {
    { void settings_load(void); settings_load(); }   /* out/settings.env (F3 menu), before anything reads NOVA_* */
    g_trace = getenv("NOVA_TRACE") ? atoi(getenv("NOVA_TRACE")) : 0;      /* 1: HLE log, 2: + every import call */
    if (argc > 1 && !strcmp(argv[1], "--trace")) g_trace = g_trace > 1 ? g_trace : 1;
    rt_time_us();
    g_mem = mmap(NULL, 1ull << 32, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
    if (g_mem == MAP_FAILED) { perror("mmap 4 GiB guest space"); return 1; }
    for (uint32_t i = 0; i < g_boot_nmod; i++) load_module(&g_boot_modules[i]);
    g_process_param_addr = g_process_param;
    for (const BootVar *v = g_boot_vars; v->addr; v++) {
        if (v->nid == 0x93B8AA67u) st32(v->addr, 0x7A3C5E91u);       /* SceLibKernel __stack_chk_guard */
        else rt_log("HLE variable %s (NID %08x) left zero", v->name, v->nid);
    }
    protect_text();
    /* SceProcessParam: +0x10 main thread name*, +0x14 priority*, +0x18 stack size* */
    uint32_t prio = ld32(ld32(g_process_param + 0x14)), stack = ld32(ld32(g_process_param + 0x18));
    GThread *t = thread_create("main", 0, prio ? prio : 0x10000100u, stack ? stack : 0x40000, 0);
    { extern GThread *g_guest_main; g_guest_main = t; }
    rt_log("loaded %u modules; main thread prio %#x stack %#x", g_boot_nmod, t->prio, t->stack_size);
    thread_start_host(t, main_body);
    /* the process main thread belongs to the presenter (macOS windowing must run there); headless, it
     * just waits for the guest main thread */
    present_main(t);
    rt_log("main thread finished");
    return 0;
}

__attribute__((weak)) void present_main(GThread *guest_main) { pthread_join(guest_main->host, 0); }

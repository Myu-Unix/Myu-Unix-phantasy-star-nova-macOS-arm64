/* Heap history and the bad-call report (RESEARCH.md §23).
 *
 *   NOVA_HEAPLOG=1   record every allocation and free of the game's own heap (the Aska Framework allocator, hooked at
 *                    lift time: lift.py _HEAP_HOOKS) in a ring of NOVA_HEAPLOG_EVENTS (default 4M) events: pointer,
 *                    size, thread, time and the host return addresses (the lifted call chain), symbolised only when a
 *                    report needs them. Costs one backtrace() per alloc/free.
 *
 * rt_debug_report(c, why), called at the first few bad indirect calls (boot.c rt_call_missing) and at rt_fatal: every
 * register, which guest memory block each pointer register lies in (e.g. "stack:Aska", "ASKA_HEAP"), 0x60 bytes at
 * each such register, and, with NOVA_HEAPLOG, the last allocations/frees covering each pointer and each pointer word
 * found in those dumps: who allocated the object, who freed it, from which thread and when.
 */
#include "hle.h"
#include <dlfcn.h>
#include <execinfo.h>
#include <signal.h>
#include <string.h>
#include <unistd.h>

int g_heaplog;

typedef struct {
    uint64_t t_us;
    uint32_t ptr, size, tuid;
    uint8_t kind, nbt;                 /* kind: 0 alloc, 1 free */
    char tname[14];
    void *bt[12];
} HEv;
static HEv *ring;
static uint64_t ring_cap;
static uint64_t ring_head;

__attribute__((constructor)) static void heaplog_init(void) {
    const char *e = getenv("NOVA_HEAPLOG");
    if (!e || !atoi(e)) return;
    const char *n = getenv("NOVA_HEAPLOG_EVENTS");
    ring_cap = n ? strtoull(n, 0, 0) : (2u << 20);
    if (ring_cap < 1024) ring_cap = 1024;
    ring = calloc(ring_cap, sizeof *ring);                  /* lazily committed by the host */
    if (ring) g_heaplog = 1;
    fprintf(stderr, "heaplog: recording the game heap's allocations and frees (%llu events, %llu MiB)\n",
            (unsigned long long)ring_cap, (unsigned long long)(ring_cap * sizeof *ring >> 20));
}

void rt_heap_hook(Cpu *c, int kind, uint32_t ptr, uint32_t size) {
    (void)c;
    if (!ptr || ptr < 0x20) return;
    uint32_t hdr = ld32(ptr - 0x20);                        /* block size including the 0x20-byte header */
    if (hdr > 0x20 && hdr < 0x10000000u && (kind == 1 || hdr - 0x20 >= size)) size = hdr - 0x20;
    uint64_t i = __atomic_fetch_add(&ring_head, 1, __ATOMIC_RELAXED);
    HEv *e = &ring[i % ring_cap];
    e->t_us = rt_time_us(); e->ptr = ptr; e->size = size; e->kind = (uint8_t)kind;
    e->tuid = t_self ? t_self->uid : 0;
    snprintf(e->tname, sizeof e->tname, "%s", t_self ? t_self->name : "host");
    void *bt[14]; int n = backtrace(bt, 14);
    int k = n > 2 ? n - 2 : 0; if (k > 12) k = 12;          /* drop rt_heap_hook and the hook wrapper */
    memcpy(e->bt, bt + 2, (size_t)k * sizeof(void *)); e->nbt = (uint8_t)k;
    if ((i + 1) % 1000000 == 0) rt_log("heaplog: %llu events", (unsigned long long)(i + 1));
}

/* the lifted frames of a recorded chain, innermost first */
static void chain_of(const HEv *e, char *out, size_t cap) {
    size_t o = 0; out[0] = 0;
    for (int i = 0; i < e->nbt && o + 12 < cap; i++) {
        Dl_info di = { 0 };
        if (dladdr(e->bt[i], &di) && di.dli_sname && !strncmp(di.dli_sname, "f_", 2))
            o += snprintf(out + o, cap - o, " %.8s", di.dli_sname + 2);
    }
}

/* the newest events covering addr (up to 4) */
static void heap_explain(FILE *f, uint32_t addr, const char *label) {
    if (!g_heaplog) return;
    uint64_t head = __atomic_load_n(&ring_head, __ATOMIC_RELAXED), lim = head < ring_cap ? head : ring_cap;
    int shown = 0;
    for (uint64_t j = 0; j < lim && shown < 4; j++) {
        const HEv *e = &ring[(head - 1 - j) % ring_cap];
        uint32_t sz = e->size ? e->size : 4;
        if (addr < e->ptr || addr - e->ptr >= sz) continue;
        char ch[200]; chain_of(e, ch, sizeof ch);
        fprintf(f, "    %s %08x in block %08x+%#x: %s at %.3f s by %s/%03x, chain:%s\n", shown ? "      " : label, addr,
                e->ptr, e->size, e->kind ? "FREED" : "allocated", e->t_us / 1e6, e->tname, e->tuid & 0xFFF, ch);
        shown++;
    }
    if (!shown) fprintf(f, "    %s %08x: no heap event in the last %llu\n", label, addr, (unsigned long long)lim);
}

static int is_guest_ptr(uint32_t v) { return v >= 0x81000000u && v < 0xE0000000u; }
const char *gmem_name(uint32_t addr, uint32_t *base);      /* boot.c */

static void describe(FILE *f, const char *label, uint32_t v, int words) {
    uint32_t b = 0; const char *nm = gmem_name(v, &b);
    fprintf(f, "  %s=%08x", label, v);
    if (nm) fprintf(f, " [%s +%#x]", nm, v - b);
    else if (v < 0x83000000u) fprintf(f, " [module image]");
    fputc('\n', f);
    if (words) {
        for (int i = 0; i < words; i++) fprintf(f, "%s%08x", i % 8 ? " " : i ? "\n      " : "      ", ld32(v + 4 * i));
        fputc('\n', f);
    }
    heap_explain(f, v, "heap:");
}

void rt_debug_report(Cpu *c, const char *why) {
    FILE *f = stderr;
    fprintf(f, "==== debug report: %s [%s, %.3f s]\n", why, t_self ? t_self->name : "host", rt_time_us() / 1e6);
    if (!c) return;
    fprintf(f, "  lr=%08x sp=%08x", c->r[14], c->r[13]);
    for (int i = 0; i < 13; i++) fprintf(f, "%s r%d=%08x", i % 7 ? "" : "\n ", i, c->r[i]);
    fputc('\n', f);
    { uint32_t b = 0; const char *nm = gmem_name(c->r[13], &b); fprintf(f, "  sp is in [%s]\n", nm ? nm : "?"); }
    uint32_t seen[64]; int nseen = 0;
    for (int i = 0; i < 13; i++) {
        uint32_t v = c->r[i];
        if (!is_guest_ptr(v)) continue;
        char lb[8]; snprintf(lb, sizeof lb, "r%d", i);
        describe(f, lb, v, 24);
        for (int w = 0; w < 24 && nseen < 64; w++) {           /* the pointers inside: an object's buffers */
            uint32_t p = ld32(v + 4 * w);
            if (!is_guest_ptr(p) || p < 0x83000000u) continue;
            int dup = 0; for (int k = 0; k < nseen; k++) dup |= seen[k] == p;
            if (dup) continue;
            seen[nseen++] = p;
            char l2[24]; snprintf(l2, sizeof l2, "[r%d+%#x]", i, 4 * w);
            describe(f, l2, p, 0);
        }
    }
    fprintf(f, "==== end of report\n");
}

/* kill -USR1 <pid>: the report for the guest main thread, from its registers as of its last import call (for a hang:
 * where the main thread waits and what it holds). Runs on a helper thread, not in the signal handler. */
GThread *g_guest_main;                                       /* boot.c */
static volatile sig_atomic_t usr1;
static void on_usr1(int s) { (void)s; usr1 = 1; }
static void *usr1_thread(void *a) {
    (void)a;
    for (;;) {
        usleep(100000);
        if (!usr1) continue;
        usr1 = 0;
        if (g_guest_main) rt_debug_report(&g_guest_main->cpu, "SIGUSR1: guest main thread (registers as of its last import call)");
    }
    return 0;
}
__attribute__((constructor)) static void usr1_init(void) {
    signal(SIGUSR1, on_usr1);
    pthread_t t; pthread_create(&t, 0, usr1_thread, 0); pthread_detach(t);
}

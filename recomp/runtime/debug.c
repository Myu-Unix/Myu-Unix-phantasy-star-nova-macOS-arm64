/* Debugging aids that need no relift.
 *
 *   NOVA_WATCH=addr[,addr...]   poll guest u32s every 2 ms and log each change (hex addresses), e.g. CRI's
 *                               error/warning counters 0x824732e0,0x824732e4
 *   NOVA_WPROT=addr:len         catch writes to [addr, addr+len): the host page is write-protected, each
 *                               write that faults inside the range logs the thread and the lifted function
 *                               (f_<guest addr>) doing it; the page is re-protected every millisecond, so
 *                               writes in between are missed. For "who else touches this object" races.
 */
#include "hle.h"
#include <dlfcn.h>
#include <signal.h>
#include <sys/mman.h>
#include <unistd.h>

/* Function-entry probes: lift with NOVA_PROBE=addr[,addr...] (recomp/lift.py --link) and those guest functions
 * call this on entry. Logs the first 32 calls of each, then every 1000th. */
void rt_probe(Cpu *c, uint32_t fn) {
    static struct { uint32_t fn, n; } seen[256]; static int nseen;
    static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&m);
    int i = 0;
    while (i < nseen && seen[i].fn != fn) i++;
    if (i == nseen && nseen < 256) { seen[nseen].fn = fn; seen[nseen].n = 0; nseen++; }
    uint32_t n = i < 256 ? ++seen[i].n : 0;
    pthread_mutex_unlock(&m);
    if (n <= 32 || n % 1000 == 0) {
        char strs[256] = ""; size_t o = 0;
        for (int i = 0; i < 4; i++) {                /* show arguments that point at printable text */
            uint32_t a = c->r[i];
            if (a < 0x81000000u || a >= 0xF0000000u) continue;
            int k = 0;
            while (k < 48 && g_mem[a + k] >= 0x20 && g_mem[a + k] < 0x7F) k++;
            if (k >= 3 && (g_mem[a + k] == 0 || k == 48) && o < sizeof strs - 64)
                o += snprintf(strs + o, sizeof strs - o, " r%d=\"%.*s\"", i, k, (const char *)g_mem + a);
        }
        rt_log("probe f_%08x #%u (%08x, %08x, %08x, %08x) lr=%08x%s", fn, n, c->r[0], c->r[1], c->r[2], c->r[3],
               c->r[14], strs);
    }
}

static void *watch_thread(void *arg) {
    (void)arg;
    uint32_t addr[32], last[32]; int n = 0;
    for (const char *s = getenv("NOVA_WATCH"); s && *s && n < 32;) {
        char *e; unsigned long a = strtoul(s, &e, 16);
        if (e == s) break;
        addr[n++] = (uint32_t)a & ~3u;
        s = *e == ',' ? e + 1 : e;
    }
    while (!g_mem) usleep(1000);
    for (int i = 0; i < n; i++) { last[i] = ld32(addr[i]); rt_log("watch %08x = %08x", addr[i], last[i]); }
    for (;;) {
        usleep(2000);
        for (int i = 0; i < n; i++) {
            uint32_t v = ld32(addr[i]);
            if (v != last[i]) { rt_log("watch %08x: %08x -> %08x", addr[i], last[i], v); last[i] = v; }
        }
    }
    return 0;
}

static uint32_t wp_lo, wp_hi;                 /* guest range */
static uintptr_t wp_page;                     /* host page holding it */
static struct sigaction wp_old_bus, wp_old_segv;
static void wp_handler(int sig, siginfo_t *si, void *uc_) {
    uintptr_t a = (uintptr_t)si->si_addr, pg = a & ~(uintptr_t)(getpagesize() - 1);
    if (!wp_page || pg != wp_page) {          /* not ours: chain to the previous handler */
        struct sigaction *o = sig == SIGBUS ? &wp_old_bus : &wp_old_segv;
        if (o->sa_flags & SA_SIGINFO) o->sa_sigaction(sig, si, uc_);
        else { signal(sig, SIG_DFL); raise(sig); }
        return;
    }
    uint32_t ga = (uint32_t)(a - (uintptr_t)g_mem);
    if (ga >= wp_lo && ga < wp_hi) {
        ucontext_t *uc = uc_;
        void *pc = (void *)uc->uc_mcontext->__ss.__pc;
        Dl_info di = { 0 }; dladdr(pc, &di);
        char buf[200];
        uint32_t ts = t_self ? ld32(t_self->tls_base + 4 * 0x8c) : 0;     /* libc's per-thread TLS struct */
        int n = snprintf(buf, sizeof buf, "wprot: [%s %08x] writes %08x (old %08x) in %s (libc tls %08x dtv %08x)\n",
                         t_self ? t_self->name : "host", t_self ? t_self->uid : 0, ga, ld32(ga & ~3u),
                         di.dli_sname ? di.dli_sname : "?", ts, ts ? ld32(ts) : 0);
        write(2, buf, n);
    }
    mprotect((void *)wp_page, getpagesize(), PROT_READ | PROT_WRITE);
}
static void *wprot_thread(void *arg) {
    (void)arg;
    for (;;) { usleep(1000); mprotect((void *)wp_page, getpagesize(), PROT_READ); }
    return 0;
}
static void wprot_start(const char *spec) {
    char *e; unsigned long a = strtoul(spec, &e, 16), len = *e == ':' ? strtoul(e + 1, 0, 0) : 4;
    while (!g_mem) usleep(1000);
    wp_lo = (uint32_t)a; wp_hi = (uint32_t)(a + len);
    struct sigaction sa = { 0 };
    sa.sa_sigaction = wp_handler; sa.sa_flags = SA_SIGINFO | SA_NODEFER; sigemptyset(&sa.sa_mask);
    sigaction(SIGBUS, &sa, &wp_old_bus); sigaction(SIGSEGV, &sa, &wp_old_segv);
    wp_page = ((uintptr_t)g_mem + a) & ~(uintptr_t)(getpagesize() - 1);
    rt_log("wprot: watching %08x..%08x (host page %p)", wp_lo, wp_hi, (void *)wp_page);
    pthread_t t; pthread_create(&t, 0, wprot_thread, 0); pthread_detach(t);
}
static void *wprot_boot(void *arg) { wprot_start(arg); return 0; }

__attribute__((constructor)) static void debug_init(void) {
    const char *w = getenv("NOVA_WPROT");
    if (w) { pthread_t t; pthread_create(&t, 0, wprot_boot, (void *)w); pthread_detach(t); }
    if (!getenv("NOVA_WATCH")) return;
    pthread_t t; pthread_create(&t, 0, watch_thread, 0); pthread_detach(t);
}

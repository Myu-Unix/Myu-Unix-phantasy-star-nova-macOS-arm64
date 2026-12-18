/* HLE (high-level emulation) of Vita system libraries for the whole-program build.
 *
 * An imported function with NID N is called by lifted code as hle_<n>(Cpu *c) (see lift.py --link).
 * A weak default for every imported NID (in the generated thunks.c) reports a missing implementation;
 * the definitions here, written with HLE(nid, name), override it. Arguments follow the AAPCS:
 * r0-r3 then the guest stack; 64-bit values in an even/odd register pair or an 8-byte aligned stack slot;
 * results in r0 (and r1 for 64-bit).
 *
 * Threads: every guest thread is a host pthread with its own Cpu, guest stack and TLS block
 * (hle_kernel.c). Kernel objects live in a UID table.
 */
#pragma once
#include "cpu.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>

#define HLE(nid, name) void hle_##nid(Cpu *c)                 /* nid: 8 lowercase hex digits */
#define A(i)    ((i) < 4 ? c->r[i] : ld32(c->r[13] + 4 * ((i) - 4)))
#define RET(v)  do { c->r[0] = (uint32_t)(v); } while (0)
#define RET64(v) do { uint64_t _v = (v); c->r[0] = (uint32_t)_v; c->r[1] = (uint32_t)(_v >> 32); } while (0)
#define PTR(a)  ((void *)(g_mem + (uint32_t)(a)))

/* ---- error codes ----
 * Game code mostly tests `< 0`. WAIT_TIMEOUT is the documented value; the others are approximate
 * (to be checked against vita-headers' error tables when a caller turns out to compare them). */
#define SCE_OK                              0
#define SCE_KERNEL_ERROR_ERROR              0x80020001u
#define SCE_KERNEL_ERROR_ILLEGAL_ADDR       0x8002000Cu
#define SCE_KERNEL_ERROR_NO_MEMORY          0x80020190u
#define SCE_KERNEL_ERROR_UNKNOWN_UID        0x80020206u
#define SCE_KERNEL_ERROR_WAIT_TIMEOUT       0x80028005u
#define SCE_KERNEL_ERROR_WAIT_CANCEL        0x80028007u
#define SCE_KERNEL_ERROR_WAIT_DELETE        0x80028008u
#define SCE_KERNEL_ERROR_SEMA_ZERO          0x80028039u
#define SCE_KERNEL_ERROR_EVF_COND           0x8002803Fu
#define SCE_KERNEL_ERROR_LW_MUTEX_FAILED_TO_OWN 0x80028142u
#define SCE_ERROR_ERRNO(e)                  (0x80010000u | (uint32_t)(e))

/* ---- logging ---- */
extern int g_trace;                                        /* NOVA_TRACE=1: log every HLE call */
void rt_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
#define TRACE(...) do { if (g_trace) rt_log(__VA_ARGS__); } while (0)
_Noreturn void rt_fatal(Cpu *c, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

/* ---- guest strings ---- */
static inline const char *GSTR(uint32_t a) { return a ? (const char *)(g_mem + a) : "(null)"; }

/* ---- kernel objects ---- */
enum { KO_FREE, KO_THREAD, KO_SEMA, KO_EVF, KO_LWMUTEX, KO_LWCOND, KO_MEMBLOCK, KO_FILE, KO_DIR, KO_CALLBACK,
       KO_MUTEX, KO_FIBER, KO_OTHER };
uint32_t ko_new(int type, void *p);                        /* returns a UID */
void    *ko_get(uint32_t uid, int type);                   /* NULL if wrong type / unknown */
void     ko_del(uint32_t uid);
int      ko_del_typed(uint32_t uid, int type);             /* 0, or -1 if uid is not a live object of that type */

/* ---- guest memory blocks (sceKernelAllocMemBlock and runtime allocations) ---- */
uint32_t gmem_alloc(uint32_t size, uint32_t align, const char *name, uint32_t *uid_out);
void     gmem_free(uint32_t uid);

/* ---- threads ---- */
typedef struct GThread {
    uint32_t uid;
    char     name[32];
    uint32_t entry, prio, stack_size, attr, affinity;
    uint32_t stack_base, tls_base;
    Cpu      cpu;
    pthread_t host;
    int      started, finished;
    uint32_t exit_status;
    pthread_mutex_t m;
    pthread_cond_t  cv;
    void   (*host_fn)(struct GThread *);    /* thread_start_host: runtime code running on a guest thread */
    uint32_t start_arg0;                     /* first word of the start argument block (often `this`) */
    char     starter[160];                   /* guest call chain of sceKernelStartThread (for rt_fatal) */
} GThread;
extern __thread GThread *t_self;
GThread *thread_create(const char *name, uint32_t entry, uint32_t prio, uint32_t stack_size, uint32_t attr);
void guest_chain(char *out, size_t cap);                           /* lifted frames on the host stack */
uint32_t thread_run_sync(GThread *t);                               /* start (r0=r1=0) and join */
void     thread_run_main(GThread *t, void (*body)(GThread *));   /* run body on a big host stack, join */
void     thread_start_host(GThread *t, void (*fn)(GThread *));   /* run runtime code as a guest thread (own Cpu/stack) */

/* ---- calling guest code from HLE ----
 * rt_guest_call: run guest function fn(a0..a3) on c, preserving all of c's registers (the HLE caller's
 * state); returns guest r0. Uses the stack below c->r[13]. */
uint32_t rt_guest_call(Cpu *c, uint32_t fn, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3);
/* kernel callbacks (sceKernelCreateCallback): run the pending ones owned by the current thread;
 * called by the *CB waits. Returns how many ran. */
int      kcb_process(Cpu *c);
void     kcb_notify(uint32_t uid, uint32_t arg);          /* notifyCount++, notifyArg = arg */

/* ---- misc ---- */
extern uint32_t g_process_param_addr;
uint64_t rt_time_us(void);                                 /* monotonic, since process start */
size_t   guest_format(Cpu *c, char *out, size_t cap, const char *fmt, int argi);   /* printf on guest args */
const char *vfs_host_path(const char *guest, char *buf, size_t cap, int for_write, int *readonly);

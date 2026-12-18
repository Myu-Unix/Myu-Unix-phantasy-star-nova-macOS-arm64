/* Contention test for the lifted exclusives (ldrex/strex -> per-CPU monitor + CAS).
 * Runs the game's lifted atomic increment f_81291434 (adds 1 to [r0+0x3c] in an ldrex/strex loop)
 * from NT host threads, each with its own Cpu and guest stack, NI times. Expects NT*NI exactly.
 * Built and run by recomp/poc.sh. */
#include "cpu.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
uint8_t *g_mem;
void rt_call(Cpu *c, uint32_t t) { (void)c; (void)t; abort(); }
void rt_hle(Cpu *c, uint32_t n, const char *s) { (void)c; (void)n; (void)s; abort(); }
void rt_unimpl(Cpu *c, uint32_t a, const char *s) { (void)c; (void)a; (void)s; abort(); }
void f_81291434(Cpu *c);
enum { NT = 8, NI = 1000000 };
#define OBJ 0x60000000u
static void *worker(void *arg) {
    Cpu c; memset(&c, 0, sizeof c);
    c.excl_addr = EXCL_NONE;
    uint32_t sp = 0x61000000u + 0x10000u * (uint32_t)(uintptr_t)arg;
    for (int i = 0; i < NI; i++) { c.r[0] = OBJ; c.r[13] = sp; c.r[14] = 0; f_81291434(&c); }
    return 0;
}
int main(void) {
    g_mem = mmap(NULL, 1ull << 32, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
    pthread_t t[NT];
    for (uintptr_t i = 0; i < NT; i++) pthread_create(&t[i], 0, worker, (void *)i);
    for (int i = 0; i < NT; i++) pthread_join(t[i], 0);
    uint32_t v = ld32(OBJ + 0x3c);
    printf("%s: %u threads x %u atomic increments -> %u\n", v == (uint32_t)NT * NI ? "PASS" : "FAIL", NT, NI, v);
    return v != (uint32_t)NT * NI;
}

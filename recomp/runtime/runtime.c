/* Minimal PoC runtime: guest memory, ELF loading, dispatch, traps. */
#include "cpu.h"
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>

uint8_t *g_mem;

int rt_init(const char *elf_path) {
    g_mem = mmap(NULL, 1ull << 32, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
    if (g_mem == MAP_FAILED) { perror("mmap 4GiB guest space"); return -1; }
    FILE *f = fopen(elf_path, "rb");
    if (!f) { perror(elf_path); return -1; }
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *e = malloc(sz);
    if (fread(e, 1, sz, f) != (size_t)sz) { fclose(f); return -1; }
    fclose(f);
    uint32_t phoff; uint16_t phnum;
    memcpy(&phoff, e + 28, 4); memcpy(&phnum, e + 44, 2);
    for (int i = 0; i < phnum; i++) {
        uint32_t p[8]; memcpy(p, e + phoff + 32 * i, 32);
        if (p[0] != 1) continue;                     /* PT_LOAD only; image is already at link base */
        memcpy(g_mem + p[2], e + p[1], p[4]);        /* filesz; bss is already zero (anon mapping)  */
    }
    free(e);
    return 0;
}

static GuestFn lookup(uint32_t a) {
    a &= ~1u;
    uint32_t lo = 0, hi = g_fn_count;
    while (lo < hi) {
        uint32_t mid = (lo + hi) / 2;
        if (g_fn_table[mid].addr < a) lo = mid + 1; else hi = mid;
    }
    return (lo < g_fn_count && g_fn_table[lo].addr == a) ? g_fn_table[lo].fn : NULL;
}

__attribute__((weak)) void rt_call_missing(Cpu *c, uint32_t target) {
    (void)c;
    fprintf(stderr, "rt_call: no lifted function at %#x\n", target);
    abort();
}

/* AAPCS: a callee returns with sp as it found it. A lifted function that does not (a lifter bug, or a
 * mis-split function) silently shifts the caller's frame, and the caller's callee-saved registers come back
 * from the wrong stack slots. boot.c reports it; this weak default ignores it (PoC tests). */
__attribute__((weak)) void rt_sp_mismatch(Cpu *c, uint32_t target, uint32_t sp_before) {
    (void)c; (void)target; (void)sp_before;
}

void rt_call(Cpu *c, uint32_t target) {
    GuestFn fn = lookup(target);
    if (!fn) { rt_call_missing(c, target); return; }
    uint32_t sp = c->r[13];
    fn(c);
    if (__builtin_expect(c->r[13] != sp, 0)) rt_sp_mismatch(c, target, sp);
}

void rt_hle(Cpu *c, uint32_t nid, const char *name) {
    (void)c;
    fprintf(stderr, "rt_hle: import %s (NID %#010x) not implemented\n", name, nid);
    abort();
}

void rt_unimpl(Cpu *c, uint32_t addr, const char *text) {
    (void)c;
    fprintf(stderr, "rt_unimpl: %#x: %s\n", addr, text);
    abort();
}

uint64_t rt_fnv(uint32_t a, uint32_t len) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (uint32_t i = 0; i < len; i++) { h ^= g_mem[a + i]; h *= 0x100000001b3ull; }
    return h;
}

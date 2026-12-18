/* Loopback test of the SceNet/SceNetCtl HLE (recomp/runtime/hle_net.c), outside the game: the game only opens
 * sockets in ad hoc multiplayer, which it does not reach yet.
 *   recomp/tests/net_test.sh
 * Covers: P2P datagram sockets (vport → UDP port), sendto/recvfrom with the Vita sockaddr layout, SO_NBIO and
 * EAGAIN through sceNetErrnoLoc, epoll, TCP connect/accept/send/recv, inet_pton, the resolver, ad hoc address.
 */
#include "../runtime/hle_net.c"
#include <stdarg.h>
#include <sys/mman.h>

/* ---- the few runtime pieces hle_net.c needs ---- */
uint8_t *g_mem;
int g_trace;
void rt_log(const char *fmt, ...) { va_list a; va_start(a, fmt); vfprintf(stderr, fmt, a); va_end(a); fputc('\n', stderr); }
static uint32_t heap = 0x81000000u;
uint32_t gmem_alloc(uint32_t size, uint32_t align, const char *name, uint32_t *uid) {
    (void)name; (void)uid;
    heap = (heap + align - 1) & ~(align - 1);
    uint32_t a = heap; heap += size; return a;
}

static Cpu cpu;
static uint32_t stack_top = 0x90000000u;
/* call an HLE with up to 6 arguments (5th and 6th on the guest stack) */
static uint32_t call(void (*fn)(Cpu *), uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3, uint32_t a4, uint32_t a5) {
    cpu.r[0] = a0; cpu.r[1] = a1; cpu.r[2] = a2; cpu.r[3] = a3;
    cpu.r[13] = stack_top - 16;
    st32(cpu.r[13], a4); st32(cpu.r[13] + 4, a5);
    fn(&cpu);
    return cpu.r[0];
}
#define CALL(fn, ...) call(fn, __VA_ARGS__)
static uint32_t gstr(const char *s) { uint32_t a = gmem_alloc((uint32_t)strlen(s) + 1, 4, 0, 0); strcpy((char *)g_mem + a, s); return a; }
static uint32_t sockaddr(uint32_t ip_be, uint16_t vport) {
    uint32_t a = gmem_alloc(16, 4, 0, 0);
    memset(g_mem + a, 0, 16);
    g_mem[a] = 16; g_mem[a + 1] = 2;
    uint16_t p = htons(3658), v = htons(vport);
    memcpy(g_mem + a + 2, &p, 2); memcpy(g_mem + a + 4, &ip_be, 4); memcpy(g_mem + a + 8, &v, 2);
    return a;
}
static int fails;
#define CHECK(cond, ...) do { if (cond) printf("ok   " __VA_ARGS__); else { printf("FAIL " __VA_ARGS__); fails++; } printf("\n"); } while (0)

int main(void) {
    g_mem = mmap(NULL, 1ull << 32, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
    uint32_t lo = htonl(INADDR_LOOPBACK);
    CHECK(CALL(hle_eb03e265, 0, 0, 0, 0, 0, 0) == 0, "sceNetInit");
    CHECK(CALL(hle_9fa3207b, 0x0E4A, 0, 0, 0, 0, 0) == 0x4A0E, "sceNetHtons");
    uint32_t ina = gmem_alloc(4, 4, 0, 0);
    CHECK(CALL(hle_d5eeb048, 2, gstr("10.1.2.3"), ina, 0, 0, 0) == 1 && ld32(ina) == htonl(0x0A010203), "sceNetInetPton");
    CHECK(CALL(hle_d5eeb048, 2, gstr("nope"), ina, 0, 0, 0) == 0, "sceNetInetPton rejects a name");

    /* P2P datagrams on vports 41001 / 41002, as AdhocPortonPSV does */
    int a = (int)CALL(hle_f084fce3, gstr("AdhocPortonPSV:socket_1"), 2, 6, 0, 0, 0);
    int b = (int)CALL(hle_f084fce3, gstr("AdhocPortonPSV:socket_2"), 2, 6, 0, 0, 0);
    CHECK(a >= 0 && b >= 0 && a != b, "sceNetSocket P2P -> %d, %d", a, b);
    CHECK(CALL(hle_1296a94b, a, sockaddr(htonl(0xA9FE0001), 41001), 16, 0, 0, 0) == 0, "sceNetBind vport 41001 (ad hoc address ignored)");
    CHECK(CALL(hle_1296a94b, b, sockaddr(htonl(0xA9FE0001), 41002), 16, 0, 0, 0) == 0, "sceNetBind vport 41002");
    uint32_t nb = gmem_alloc(4, 4, 0, 0); st32(nb, 1);
    CHECK(CALL(hle_065505ca, b, 0xFFFF, 0x1100, nb, 4, 0) == 0, "SO_NBIO");
    uint32_t buf = gmem_alloc(256, 4, 0, 0), from = gmem_alloc(16, 4, 0, 0), flen = gmem_alloc(4, 4, 0, 0);
    uint32_t r = CALL(hle_b226138b, b, buf, 256, 0, from, flen);
    uint32_t eloc = CALL(hle_e37f34aa, 0, 0, 0, 0, 0, 0);
    CHECK(r == NET_ERR(EAGAIN) && ld32(eloc) == EAGAIN, "non-blocking recvfrom on empty socket -> %#x, errno %u", r, ld32(eloc));

    int ep = (int)CALL(hle_f9d102ae, gstr("ep"), 0, 0, 0, 0, 0);
    uint32_t ev = gmem_alloc(64, 8, 0, 0);
    memset(g_mem + ev, 0, 32); st32(ev, 1); st64(ev + 24, 0x1234);
    CHECK(CALL(hle_4c8764ac, ep, 1, b, ev, 0, 0) == 0, "sceNetEpollControl add");
    CHECK(CALL(hle_45ce337d, ep, ev, 2, 1000, 0, 0) == 0, "sceNetEpollWait times out with nothing pending");

    uint32_t msg = gstr("hello from vport 41001");
    r = CALL(hle_52db31d5, a, msg, 23, 0, sockaddr(lo, 41002), 16);
    CHECK(r == 23, "sceNetSendto -> %d", (int)r);
    r = CALL(hle_45ce337d, ep, ev, 2, 500000, 0, 0);
    CHECK(r == 1 && (ld32(ev) & 1) && ld64(ev + 24) == 0x1234, "sceNetEpollWait reports IN with the user data");
    r = CALL(hle_b226138b, b, buf, 256, 0, from, flen);
    uint16_t vport; memcpy(&vport, g_mem + from + 8, 2);
    uint16_t port; memcpy(&port, g_mem + from + 2, 2);
    CHECK(r == 23 && !strcmp((char *)g_mem + buf, "hello from vport 41001") && ntohs(vport) == 41001 &&
          ntohs(port) == 3658 && ld32(from + 4) == lo && ld32(flen) == 16,
          "sceNetRecvfrom: payload, sender vport %d, port %d", ntohs(vport), ntohs(port));
    CHECK(CALL(hle_7915caf3, ep, 0, 0, 0, 0, 0) == 0, "sceNetEpollDestroy");

    /* TCP: listen/connect/accept/send/recv */
    int ls = (int)CALL(hle_f084fce3, gstr("listen"), 2, 1, 0, 0, 0);
    uint32_t sa = gmem_alloc(16, 4, 0, 0); memset(g_mem + sa, 0, 16); g_mem[sa] = 16; g_mem[sa + 1] = 2;
    uint16_t p = htons(41003); memcpy(g_mem + sa + 2, &p, 2); memcpy(g_mem + sa + 4, &lo, 4);
    CHECK(CALL(hle_1296a94b, ls, sa, 16, 0, 0, 0) == 0 && CALL(hle_7a8da094, ls, 4, 0, 0, 0, 0) == 0, "TCP bind+listen");
    int cs = (int)CALL(hle_f084fce3, gstr("client"), 2, 1, 0, 0, 0);
    CHECK(CALL(hle_11e5b6f6, cs, sa, 16, 0, 0, 0) == 0, "sceNetConnect");
    int as = (int)CALL(hle_1adf9bb1, ls, from, flen, 0, 0, 0);
    CHECK(as >= 0, "sceNetAccept -> %d", as);
    CHECK(CALL(hle_e3dd8cd9, cs, gstr("ping"), 5, 0, 0, 0) == 5, "sceNetSend");
    CHECK(CALL(hle_023643b7, as, buf, 5, 0x40, 0, 0) == 5 && !strcmp((char *)g_mem + buf, "ping"), "sceNetRecv (WAITALL)");
    int all[] = { a, b, ls, cs, as };
    int closed = 1;
    for (int i = 0; i < 5; i++) closed &= CALL(hle_29822b4d, all[i], 0, 0, 0, 0, 0) == 0;
    CHECK(closed, "sceNetSocketClose x5");
    CHECK(CALL(hle_29822b4d, a, 0, 0, 0, 0, 0) == NET_ERR(EBADF), "closing twice -> EBADF");

    uint32_t rid = CALL(hle_6da29319, gstr("r"), 0, 0, 0, 0, 0);
    CHECK(CALL(hle_1eb11857, rid, gstr("localhost"), ina, 0, 0, 0) == 0 && ld32(ina) == lo, "resolver: localhost");
    CHECK(CALL(hle_7118c99d, ina, 0, 0, 0, 0, 0) == 0 && ld32(ina) != 0, "sceNetCtlAdhocGetInAddr -> %s",
          inet_ntoa((struct in_addr){ ld32(ina) }));
    uint32_t len = gmem_alloc(4, 4, 0, 0); st32(len, 99);
    CHECK(CALL(hle_77586c59, len, 0, 0, 0, 0, 0) == 0 && ld32(len) == 0, "sceNetCtlAdhocGetPeerList: no peers");

    printf(fails ? "net_test: %d FAILED\n" : "net_test: PASS\n", fails);
    return fails != 0;
}

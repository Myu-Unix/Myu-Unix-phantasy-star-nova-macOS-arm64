/* HLE: SceNet (BSD sockets, epoll, resolver) and SceNetCtl (ad hoc) on host sockets.
 *
 * What the game uses (RESEARCH.md §17): only its ad hoc multiplayer layer "AdhocPortonPSV" (0x81B17C8E..)
 * talks to the network. It opens SCE_NET_SOCK_DGRAM_P2P sockets bound to {ad hoc address, port 3658, vport},
 * exchanges datagrams with sceNetSendto/sceNetRecvfrom, and watches the ad hoc state through
 * sceNetCtlAdhoc* (callback, own address, peer list). Ad hoc mode is entered through sceNetCheckDialog, which
 * hle_sys.c answers "not connected", so the game stays offline unless that changes.
 *
 * Model:
 *   - A guest socket id is a small integer naming a host socket. Vita error numbers are BSD's, as on macOS, so
 *     host errno values pass through: a failing call returns 0x80410100|errno and stores errno in
 *     sceNetErrnoLoc()'s per-thread slot.
 *   - P2P datagram sockets (type 6) are host UDP sockets; the Vita "vport" becomes the UDP port
 *     (NOVA_NET_P2P_BASE + vport, default base 0) and the 3658 ad hoc port is dropped. Binds use INADDR_ANY.
 *     STREAM_P2P (type 10) is TCP the same way.
 *   - SO_NBIO is a non-blocking flag; SO_RCVTIMEO/SO_SNDTIMEO take microseconds.
 *   - Epoll is poll(2) over the registered sockets; the resolver is getaddrinfo (IPv4).
 *   - Ad hoc: the own address is the first non-loopback IPv4 of the host (NOVA_NET_ADDR overrides it); the
 *     peer list is empty (no discovery yet); callbacks are stored but never fired.
 */
#include "hle.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define NET_ERR(e)  (0x80410100u | (uint32_t)(e))          /* SCE_NET_ERROR_E* = 0x80410100 | BSD errno */
#define NET_ERROR_EBADF  NET_ERR(EBADF)
#define NET_ERROR_EINVAL NET_ERR(EINVAL)
#define NET_ERROR_EMFILE NET_ERR(EMFILE)

enum { SCE_SOCK_STREAM = 1, SCE_SOCK_DGRAM = 2, SCE_SOCK_RAW = 3, SCE_SOCK_DGRAM_P2P = 6, SCE_SOCK_STREAM_P2P = 10 };
enum { SCE_SOL_SOCKET = 0xFFFF, SCE_SO_REUSEADDR = 0x4, SCE_SO_KEEPALIVE = 0x8, SCE_SO_BROADCAST = 0x20,
       SCE_SO_LINGER = 0x80, SCE_SO_REUSEPORT = 0x200, SCE_SO_SNDBUF = 0x1001, SCE_SO_RCVBUF = 0x1002,
       SCE_SO_SNDTIMEO = 0x1005, SCE_SO_RCVTIMEO = 0x1006, SCE_SO_NBIO = 0x1100 };
enum { SCE_MSG_PEEK = 0x2, SCE_MSG_WAITALL = 0x40, SCE_MSG_DONTWAIT = 0x80 };
#define ADHOC_PORT 3658

#define NSOCK 256
typedef struct { int used, fd, type, nbio; char name[32]; } Sock;
static Sock socks[NSOCK];
static pthread_mutex_t net_m = PTHREAD_MUTEX_INITIALIZER;
static int p2p_base = -1;

/* ---------------------------------------------------------------- errno */
static uint32_t errno_block;                                /* one guest int per thread */
static __thread uint32_t t_errno_addr;
static uint32_t errno_loc(void) {
    if (!t_errno_addr) {
        static uint32_t next;
        pthread_mutex_lock(&net_m);
        if (!errno_block) errno_block = gmem_alloc(0x1000, 0x1000, "SceNet errno", 0);
        t_errno_addr = errno_block + 4 * (next++ % 1024);
        pthread_mutex_unlock(&net_m);
    }
    return t_errno_addr;
}
static uint32_t fail(int e) { st32(errno_loc(), (uint32_t)e); return NET_ERR(e); }
HLE(e37f34aa, sceNetErrnoLoc) { RET(errno_loc()); }

static Sock *sock(uint32_t id) { return id < NSOCK && socks[id].used ? &socks[id] : 0; }
static int is_p2p(const Sock *s) { return s->type == SCE_SOCK_DGRAM_P2P || s->type == SCE_SOCK_STREAM_P2P; }

/* SceNetSockaddrIn: {u8 len; u8 family; u16 port (BE); u32 addr (BE); u16 vport (BE); u8 zero[6]} */
static void to_host_addr(const Sock *s, uint32_t ga, struct sockaddr_in *h) {
    memset(h, 0, sizeof *h);
    h->sin_len = sizeof *h; h->sin_family = AF_INET;
    if (!ga) return;
    memcpy(&h->sin_addr.s_addr, g_mem + ga + 4, 4);
    uint16_t port, vport;
    memcpy(&port, g_mem + ga + 2, 2); memcpy(&vport, g_mem + ga + 8, 2);
    if (is_p2p(s)) {
        if (p2p_base < 0) { const char *e = getenv("NOVA_NET_P2P_BASE"); p2p_base = e ? atoi(e) : 0; }
        h->sin_port = htons((uint16_t)(p2p_base + ntohs(vport)));
    } else h->sin_port = port;
}
static void to_guest_addr(const Sock *s, const struct sockaddr_in *h, uint32_t ga, uint32_t lenp) {
    if (!ga) return;
    memset(g_mem + ga, 0, 16);
    g_mem[ga] = 16; g_mem[ga + 1] = 2;
    memcpy(g_mem + ga + 4, &h->sin_addr.s_addr, 4);
    if (is_p2p(s)) {
        uint16_t port = htons(ADHOC_PORT), vport = htons((uint16_t)(ntohs(h->sin_port) - (p2p_base < 0 ? 0 : p2p_base)));
        memcpy(g_mem + ga + 2, &port, 2); memcpy(g_mem + ga + 8, &vport, 2);
    } else memcpy(g_mem + ga + 2, &h->sin_port, 2);
    if (lenp) st32(lenp, 16);
}

/* ---------------------------------------------------------------- init */
/* int sceNetInit(SceNetInitParam *{memory, size, flags}) */
HLE(eb03e265, sceNetInit) { TRACE("sceNetInit(pool %#x bytes)", A(0) ? ld32(A(0) + 4) : 0); RET(0); }
HLE(ea3cc286, sceNetTerm) { RET(0); }
HLE(9fa3207b, sceNetHtons) { RET(htons((uint16_t)A(0))); }
/* int sceNetInetPton(int af, const char *src, void *dst): 1 ok, 0 not an address */
HLE(d5eeb048, sceNetInetPton) {
    if (A(0) != 2) { RET(fail(EAFNOSUPPORT)); return; }
    struct in_addr a;
    int r = inet_pton(AF_INET, GSTR(A(1)), &a);
    if (r == 1 && A(2)) memcpy(g_mem + A(2), &a, 4);
    RET(r == 1 ? 1 : 0);
}

/* ---------------------------------------------------------------- sockets */
/* int sceNetSocket(const char *name, int domain, int type, int protocol) */
HLE(f084fce3, sceNetSocket) {
    int type = (int)A(2), ht;
    switch (type) {
    case SCE_SOCK_STREAM: case SCE_SOCK_STREAM_P2P: ht = SOCK_STREAM; break;
    case SCE_SOCK_DGRAM:  case SCE_SOCK_DGRAM_P2P:  ht = SOCK_DGRAM; break;
    default: RET(fail(EPROTONOSUPPORT)); return;
    }
    if (A(1) != 2) { RET(fail(EAFNOSUPPORT)); return; }
    int fd = socket(AF_INET, ht, 0);
    if (fd < 0) { RET(fail(errno)); return; }
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
    if (ht == SOCK_DGRAM) setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &one, sizeof one);
    pthread_mutex_lock(&net_m);
    int id = 0;
    while (id < NSOCK && socks[id].used) id++;
    if (id == NSOCK) { pthread_mutex_unlock(&net_m); close(fd); RET(fail(EMFILE)); return; }
    socks[id] = (Sock){ 1, fd, type, 0, "" };
    snprintf(socks[id].name, sizeof socks[id].name, "%s", GSTR(A(0)));
    pthread_mutex_unlock(&net_m);
    TRACE("sceNetSocket(%s, type %d) -> %d (fd %d)", GSTR(A(0)), type, id, fd);
    RET(id);
}
HLE(29822b4d, sceNetSocketClose) {
    pthread_mutex_lock(&net_m);
    Sock *s = sock(A(0));
    int fd = s ? s->fd : -1;
    if (s) s->used = 0;
    pthread_mutex_unlock(&net_m);
    if (fd < 0) { RET(fail(EBADF)); return; }
    close(fd);
    RET(0);
}
HLE(69e50bb5, sceNetShutdown) {
    Sock *s = sock(A(0));
    if (!s) { RET(fail(EBADF)); return; }
    RET(shutdown(s->fd, (int)A(1)) ? fail(errno) : 0);
}
/* int sceNetBind(s, const SceNetSockaddr *addr, addrlen) */
HLE(1296a94b, sceNetBind) {
    Sock *s = sock(A(0));
    if (!s) { RET(fail(EBADF)); return; }
    struct sockaddr_in h; to_host_addr(s, A(1), &h);
    if (is_p2p(s)) h.sin_addr.s_addr = htonl(INADDR_ANY);  /* the ad hoc address is not a host address */
    int one = 1;
    setsockopt(s->fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    int r = bind(s->fd, (struct sockaddr *)&h, sizeof h);
    TRACE("sceNetBind(%d, port %d) -> %d", (int)A(0), ntohs(h.sin_port), r ? errno : 0);
    RET(r ? fail(errno) : 0);
}
HLE(11e5b6f6, sceNetConnect) {
    Sock *s = sock(A(0));
    if (!s) { RET(fail(EBADF)); return; }
    struct sockaddr_in h; to_host_addr(s, A(1), &h);
    RET(connect(s->fd, (struct sockaddr *)&h, sizeof h) ? fail(errno) : 0);
}
HLE(7a8da094, sceNetListen) {
    Sock *s = sock(A(0));
    if (!s) { RET(fail(EBADF)); return; }
    RET(listen(s->fd, (int)A(1)) ? fail(errno) : 0);
}
/* int sceNetAccept(s, SceNetSockaddr *addr, unsigned int *addrlen) */
HLE(1adf9bb1, sceNetAccept) {
    Sock *s = sock(A(0));
    if (!s) { RET(fail(EBADF)); return; }
    struct sockaddr_in h; socklen_t hl = sizeof h;
    int fd = accept(s->fd, (struct sockaddr *)&h, &hl);
    if (fd < 0) { RET(fail(errno)); return; }
    pthread_mutex_lock(&net_m);
    int id = 0;
    while (id < NSOCK && socks[id].used) id++;
    if (id == NSOCK) { pthread_mutex_unlock(&net_m); close(fd); RET(fail(EMFILE)); return; }
    socks[id] = (Sock){ 1, fd, s->type, 0, "accepted" };
    pthread_mutex_unlock(&net_m);
    to_guest_addr(&socks[id], &h, A(1), A(2));
    RET(id);
}
static int host_flags(const Sock *s, uint32_t f) {
    int h = 0;
    if (f & SCE_MSG_PEEK) h |= MSG_PEEK;
    if (f & SCE_MSG_WAITALL) h |= MSG_WAITALL;
    if ((f & SCE_MSG_DONTWAIT) || s->nbio) h |= MSG_DONTWAIT;
    return h;
}
/* int sceNetSend(s, const void *msg, len, flags) */
HLE(e3dd8cd9, sceNetSend) {
    Sock *s = sock(A(0));
    if (!s) { RET(fail(EBADF)); return; }
    ssize_t n = send(s->fd, g_mem + A(1), A(2), host_flags(s, A(3)));
    RET(n < 0 ? fail(errno) : (uint32_t)n);
}
/* int sceNetSendto(s, const void *msg, len, flags, const SceNetSockaddr *to, tolen) */
HLE(52db31d5, sceNetSendto) {
    Sock *s = sock(A(0));
    if (!s) { RET(fail(EBADF)); return; }
    struct sockaddr_in h; to_host_addr(s, A(4), &h);
    ssize_t n = A(4) ? sendto(s->fd, g_mem + A(1), A(2), host_flags(s, A(3)), (struct sockaddr *)&h, sizeof h)
                     : send(s->fd, g_mem + A(1), A(2), host_flags(s, A(3)));
    RET(n < 0 ? fail(errno) : (uint32_t)n);
}
/* int sceNetRecv(s, void *buf, len, flags) */
HLE(023643b7, sceNetRecv) {
    Sock *s = sock(A(0));
    if (!s) { RET(fail(EBADF)); return; }
    ssize_t n = recv(s->fd, g_mem + A(1), A(2), host_flags(s, A(3)));
    RET(n < 0 ? fail(errno) : (uint32_t)n);
}
/* int sceNetRecvfrom(s, void *buf, len, flags, SceNetSockaddr *from, unsigned int *fromlen) */
HLE(b226138b, sceNetRecvfrom) {
    Sock *s = sock(A(0));
    if (!s) { RET(fail(EBADF)); return; }
    struct sockaddr_in h; socklen_t hl = sizeof h;
    memset(&h, 0, sizeof h);
    ssize_t n = recvfrom(s->fd, g_mem + A(1), A(2), host_flags(s, A(3)), (struct sockaddr *)&h, &hl);
    if (n < 0) { RET(fail(errno)); return; }
    to_guest_addr(s, &h, A(4), A(5));
    RET((uint32_t)n);
}
/* int sceNetSetsockopt(s, level, optname, const void *optval, optlen) */
HLE(065505ca, sceNetSetsockopt) {
    Sock *s = sock(A(0));
    if (!s) { RET(fail(EBADF)); return; }
    int level = (int)A(1), opt = (int)A(2);
    uint32_t v = A(3) && A(4) >= 4 ? ld32(A(3)) : 0;
    int r = 0;
    if (level == SCE_SOL_SOCKET) {
        switch (opt) {
        case SCE_SO_NBIO: s->nbio = v != 0; break;
        case SCE_SO_REUSEADDR: { int x = v != 0; r = setsockopt(s->fd, SOL_SOCKET, SO_REUSEADDR, &x, sizeof x); break; }
        case SCE_SO_REUSEPORT: { int x = v != 0; r = setsockopt(s->fd, SOL_SOCKET, SO_REUSEPORT, &x, sizeof x); break; }
        case SCE_SO_BROADCAST: { int x = v != 0; r = setsockopt(s->fd, SOL_SOCKET, SO_BROADCAST, &x, sizeof x); break; }
        case SCE_SO_KEEPALIVE: { int x = v != 0; r = setsockopt(s->fd, SOL_SOCKET, SO_KEEPALIVE, &x, sizeof x); break; }
        case SCE_SO_SNDBUF: { int x = (int)v; r = setsockopt(s->fd, SOL_SOCKET, SO_SNDBUF, &x, sizeof x); break; }
        case SCE_SO_RCVBUF: { int x = (int)v; r = setsockopt(s->fd, SOL_SOCKET, SO_RCVBUF, &x, sizeof x); break; }
        case SCE_SO_SNDTIMEO: case SCE_SO_RCVTIMEO: {
            struct timeval tv = { (time_t)(v / 1000000u), (suseconds_t)(v % 1000000u) };
            r = setsockopt(s->fd, SOL_SOCKET, opt == SCE_SO_SNDTIMEO ? SO_SNDTIMEO : SO_RCVTIMEO, &tv, sizeof tv);
            break;
        }
        default: TRACE("sceNetSetsockopt: SOL_SOCKET option %#x ignored", opt); break;
        }
    } else if (level == IPPROTO_TCP && opt == 1) {
        int x = v != 0; r = setsockopt(s->fd, IPPROTO_TCP, TCP_NODELAY, &x, sizeof x);
    } else TRACE("sceNetSetsockopt: level %#x option %#x ignored", level, opt);
    RET(r ? fail(errno) : 0);
}

/* ---------------------------------------------------------------- epoll
 * SceNetEpollEvent (32 bytes): {u32 events; u32 reserved; u32 system[4]; u64 data}. Events: IN 1, OUT 2, ERR 8, HUP 0x10 */
#define NEPOLL 16
#define EPOLL_MAX 64
typedef struct { int used; int n; struct { int id; uint32_t events; uint64_t data; } e[EPOLL_MAX]; } Epoll;
static Epoll epolls[NEPOLL];
HLE(f9d102ae, sceNetEpollCreate) {
    pthread_mutex_lock(&net_m);
    int i = 0;
    while (i < NEPOLL && epolls[i].used) i++;
    if (i < NEPOLL) { memset(&epolls[i], 0, sizeof epolls[i]); epolls[i].used = 1; }
    pthread_mutex_unlock(&net_m);
    RET(i < NEPOLL ? (uint32_t)i : fail(EMFILE));
}
HLE(7915caf3, sceNetEpollDestroy) {
    if (A(0) >= NEPOLL || !epolls[A(0)].used) { RET(fail(EBADF)); return; }
    epolls[A(0)].used = 0;
    RET(0);
}
/* int sceNetEpollControl(eid, op (1 add, 2 del, 3 mod), id, SceNetEpollEvent *event) */
HLE(4c8764ac, sceNetEpollControl) {
    if (A(0) >= NEPOLL || !epolls[A(0)].used) { RET(fail(EBADF)); return; }
    Epoll *ep = &epolls[A(0)];
    int op = (int)A(1), id = (int)A(2), k;
    pthread_mutex_lock(&net_m);
    for (k = 0; k < ep->n && ep->e[k].id != id; k++) {}
    uint32_t r = 0;
    if (op == 1) {
        if (k < ep->n) r = fail(EEXIST);
        else if (ep->n == EPOLL_MAX) r = fail(ENOMEM);
        else { ep->e[ep->n].id = id; ep->e[ep->n].events = A(3) ? ld32(A(3)) : 0; ep->e[ep->n].data = A(3) ? ld64(A(3) + 24) : 0; ep->n++; }
    } else if (op == 2) {
        if (k == ep->n) r = fail(ENOENT); else ep->e[k] = ep->e[--ep->n];
    } else if (op == 3) {
        if (k == ep->n) r = fail(ENOENT);
        else { ep->e[k].events = A(3) ? ld32(A(3)) : 0; ep->e[k].data = A(3) ? ld64(A(3) + 24) : 0; }
    } else r = fail(EINVAL);
    pthread_mutex_unlock(&net_m);
    RET(r);
}
/* int sceNetEpollWait(eid, SceNetEpollEvent *events, maxevents, int timeout_us (-1: forever)) */
HLE(45ce337d, sceNetEpollWait) {
    if (A(0) >= NEPOLL || !epolls[A(0)].used) { RET(fail(EBADF)); return; }
    Epoll *ep = &epolls[A(0)];
    struct pollfd pf[EPOLL_MAX]; int map[EPOLL_MAX], n = 0;
    pthread_mutex_lock(&net_m);
    for (int k = 0; k < ep->n; k++) {
        Sock *s = sock((uint32_t)ep->e[k].id);
        if (!s) continue;
        pf[n].fd = s->fd; pf[n].revents = 0;
        pf[n].events = (short)(((ep->e[k].events & 1) ? POLLIN : 0) | ((ep->e[k].events & 2) ? POLLOUT : 0));
        map[n++] = k;
    }
    pthread_mutex_unlock(&net_m);
    int to = (int)A(3) < 0 ? -1 : (int)((A(3) + 999) / 1000);
    int r = poll(pf, (nfds_t)n, to);
    if (r < 0) { RET(fail(errno)); return; }
    int out = 0, max = (int)A(2);
    for (int i = 0; i < n && out < max; i++) {
        if (!pf[i].revents) continue;
        uint32_t ev = ((pf[i].revents & POLLIN) ? 1 : 0) | ((pf[i].revents & POLLOUT) ? 2 : 0) |
                      ((pf[i].revents & (POLLERR | POLLNVAL)) ? 8 : 0) | ((pf[i].revents & POLLHUP) ? 0x10 : 0);
        uint32_t e = A(1) + 32u * out;
        memset(g_mem + e, 0, 32);
        st32(e, ev); st64(e + 24, ep->e[map[i]].data);
        out++;
    }
    RET(out);
}

/* ---------------------------------------------------------------- resolver */
HLE(6da29319, sceNetResolverCreate) { static uint32_t next = 1; RET(next++); }
HLE(3559f098, sceNetResolverDestroy) { RET(0); }
/* int sceNetResolverStartNtoa(rid, const char *hostname, SceNetInAddr *addr, timeout, retry, flags) */
HLE(1eb11857, sceNetResolverStartNtoa) {
    struct addrinfo hints = { 0 }, *res = 0;
    hints.ai_family = AF_INET;
    int r = getaddrinfo(GSTR(A(1)), 0, &hints, &res);
    if (r || !res) { TRACE("sceNetResolverStartNtoa(%s) failed", GSTR(A(1))); RET(0x80436004u); return; }  /* resolver: no host */
    memcpy(g_mem + A(2), &((struct sockaddr_in *)res->ai_addr)->sin_addr.s_addr, 4);
    freeaddrinfo(res);
    RET(0);
}

/* ---------------------------------------------------------------- SceNetCtl (ad hoc) */
HLE(495ca1db, sceNetCtlInit) { RET(0); }
HLE(cd188648, sceNetCtlTerm) { RET(0); }
static uint32_t own_addr(void) {
    const char *e = getenv("NOVA_NET_ADDR");
    struct in_addr a;
    if (e && inet_pton(AF_INET, e, &a) == 1) return a.s_addr;
    uint32_t r = htonl(INADDR_LOOPBACK);
    struct ifaddrs *ifs;
    if (!getifaddrs(&ifs)) {
        for (struct ifaddrs *i = ifs; i; i = i->ifa_next)
            if (i->ifa_addr && i->ifa_addr->sa_family == AF_INET) {
                uint32_t v = ((struct sockaddr_in *)i->ifa_addr)->sin_addr.s_addr;
                if (v != htonl(INADDR_LOOPBACK)) { r = v; break; }
            }
        freeifaddrs(ifs);
    }
    return r;
}
/* int sceNetCtlAdhocGetInAddr(SceNetInAddr *inaddr) */
HLE(7118c99d, sceNetCtlAdhocGetInAddr) {
    uint32_t a = own_addr();
    if (A(0)) memcpy(g_mem + A(0), &a, 4);
    RET(0);
}
/* int sceNetCtlAdhocGetPeerList(unsigned int *buflen, void *buf): no peers are discovered */
HLE(77586c59, sceNetCtlAdhocGetPeerList) { if (A(0)) st32(A(0), 0); RET(0); }
/* int sceNetCtlAdhocRegisterCallback(SceNetCtlCallback func, void *arg, int *cid) */
HLE(ffa9d594, sceNetCtlAdhocRegisterCallback) { static uint32_t next; if (A(2)) st32(A(2), next++); RET(0); }
HLE(a4471e10, sceNetCtlAdhocUnregisterCallback) { RET(0); }
HLE(ed43b79a, sceNetCtlAdhocDisconnect) { RET(0); }

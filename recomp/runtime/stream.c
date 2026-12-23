/* Frame streaming: NOVA_STREAM=port serves the presenter's frames on http://127.0.0.1:port/ (any path).
 *
 * The response is one endless body (no length, connection closes at the end), CORS-open so a page on another local
 * port can fetch() it and read it as a stream. Each frame is a 40-byte header and a JPEG:
 *     "NOVA"  u32 width  u32 height  u32 sequence  u32 flags  f32 qx qy qz qw  u32 jpeg_bytes     (little-endian)
 *     flags bit 0: q is the gamepad's orientation (motion.h; only while a client is connected and the pad has a gyro)
 *     jpeg_bytes of baseline JPEG (TurboJPEG, 4:2:0, NOVA_STREAM_QUALITY, default 85), display-referred (sRGB) colours
 * Raw RGBA was ~125 MB/s per client, too much for a browser tab; a JPEG frame is ~50-100 KB.
 * One encoder thread compresses the newest frame (frames that arrive meanwhile are skipped) for every client.
 * A slow client gets the latest frame and skips the ones it missed; the game never waits for a client.
 * The presenter reads frames back from the GPU (scaled to STREAM_W x STREAM_H) only while a client is connected.
 *
 * Input: POST /input with a text body "seq buttons ext lx ly rx ry" (decimal; InputState's bits and 0..255 sticks)
 * sets a remote pad, merged into the host input by the presenter (stream_merge_input). An older seq than the last one
 * is dropped; the remote pad lets go of everything when no update has come for REMOTE_TIMEOUT_US.
 */
#include "hle.h"
#include "stream.h"
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#include <turbojpeg.h>

#define REMOTE_TIMEOUT_US 300000
static struct { pthread_mutex_t m; InputState s; uint64_t t_us; uint32_t seq; int on; } R = { PTHREAD_MUTEX_INITIALIZER };

/* raw: the presenter's newest frame (raw_seq); jpg: its encoding, what the clients send (seq) */
typedef struct { uint32_t w, h, flags; float q[4]; } FrameInfo;
static struct {
    pthread_mutex_t m; pthread_cond_t cv, cv_raw;
    uint8_t *raw; FrameInfo raw_info; uint32_t raw_seq;
    uint8_t *jpg; size_t jlen; FrameInfo info; uint32_t seq;
    int clients, quality;
} S = { PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, PTHREAD_COND_INITIALIZER };

static int send_all(int fd, const void *p, size_t n) {
    const uint8_t *b = p;
    while (n) {
        ssize_t k = send(fd, b, n, 0);
        if (k <= 0) return 0;
        b += k; n -= (size_t)k;
    }
    return 1;
}

/* POST /input: headers in req[0..n), the body may still be on its way */
static void handle_input(int fd, char *req, size_t n, size_t cap) {
    char *body = strstr(req, "\r\n\r\n");
    const char *cl = strcasestr(req, "\r\nContent-Length:");
    size_t want = cl ? (size_t)atol(cl + 17) : 0;
    if (body) {
        body += 4;
        while ((size_t)(req + n - body) < want && n < cap - 1) {
            ssize_t k = recv(fd, req + n, cap - 1 - n, 0);
            if (k <= 0) break;
            n += (size_t)k;
        }
        req[n] = 0;
        unsigned seq, b, ext, lx, ly, rx, ry;
        if (sscanf(body, "%u %u %u %u %u %u %u", &seq, &b, &ext, &lx, &ly, &rx, &ry) == 7) {
            pthread_mutex_lock(&R.m);
            if (seq > R.seq || seq + 1000 < R.seq) {    /* newer, or the page was reloaded */
                if (!R.on) rt_log("stream: remote pad active");
                R.seq = seq; R.on = 1; R.t_us = rt_time_us();
                R.s = (InputState){ .buttons = b, .ext = ext, .lx = (uint8_t)lx, .ly = (uint8_t)ly, .rx = (uint8_t)rx, .ry = (uint8_t)ry };
            }
            pthread_mutex_unlock(&R.m);
        }
    }
    static const char ok[] = "HTTP/1.1 204 No Content\r\nAccess-Control-Allow-Origin: *\r\nAccess-Control-Allow-Methods: GET, POST\r\n"
                             "Access-Control-Allow-Headers: *\r\nConnection: close\r\n\r\n";
    send_all(fd, ok, sizeof ok - 1);
    close(fd);
}

static int far_from_centre(uint8_t v) { return v < 128 - 24 || v > 128 + 24; }

void stream_merge_input(InputState *s) {
    pthread_mutex_lock(&R.m);
    if (R.on && rt_time_us() - R.t_us > REMOTE_TIMEOUT_US) { R.on = 0; rt_log("stream: remote pad idle, released"); }
    if (R.on) {
        s->buttons |= R.s.buttons; s->ext |= R.s.ext;
        if (far_from_centre(R.s.lx) || far_from_centre(R.s.ly)) { s->lx = R.s.lx; s->ly = R.s.ly; }
        if (far_from_centre(R.s.rx) || far_from_centre(R.s.ry)) { s->rx = R.s.rx; s->ry = R.s.ry; }
    }
    pthread_mutex_unlock(&R.m);
}

static void *client_main(void *arg) {
    int fd = (int)(intptr_t)arg;
    char req[4096];
    ssize_t n = recv(fd, req, sizeof req - 1, 0);
    if (n > 0) {
        req[n] = 0;
        if (!strncmp(req, "POST /input", 11) || !strncmp(req, "OPTIONS ", 8)) { handle_input(fd, req, (size_t)n, sizeof req); return 0; }
    }
    static const char hdr[] = "HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\nAccess-Control-Allow-Origin: *\r\n"
                              "Cache-Control: no-store\r\nConnection: close\r\n\r\n";
    if (n <= 0 || !send_all(fd, hdr, sizeof hdr - 1)) { close(fd); return 0; }
    pthread_mutex_lock(&S.m); S.clients++; uint32_t seen = S.seq; pthread_mutex_unlock(&S.m);
    rt_log("stream: client connected");
    uint8_t *buf = 0; size_t cap = 0;
    for (;;) {
        pthread_mutex_lock(&S.m);
        while (S.seq == seen) pthread_cond_wait(&S.cv, &S.m);
        FrameInfo fi = S.info; seen = S.seq;
        size_t sz = S.jlen;
        if (sz > cap) { free(buf); buf = malloc(sz); cap = sz; }
        memcpy(buf, S.jpg, sz);
        pthread_mutex_unlock(&S.m);
        uint32_t fh[10] = { 0x41564F4Eu /* "NOVA" */, fi.w, fi.h, seen, fi.flags, 0, 0, 0, 0, (uint32_t)sz };
        memcpy(fh + 5, fi.q, sizeof fi.q);
        if (!send_all(fd, fh, sizeof fh) || !send_all(fd, buf, sz)) break;
    }
    pthread_mutex_lock(&S.m); S.clients--; pthread_mutex_unlock(&S.m);
    rt_log("stream: client gone");
    free(buf); close(fd);
    return 0;
}

static void *encoder_main(void *arg) {
    (void)arg;
    tjhandle tj = tj3Init(TJINIT_COMPRESS);
    tj3Set(tj, TJPARAM_QUALITY, S.quality);
    tj3Set(tj, TJPARAM_SUBSAMP, TJSAMP_420);
    tj3Set(tj, TJPARAM_FASTDCT, 1);
    uint8_t *px = 0, *out = 0; size_t cap = 0, outsz = 0; uint32_t done = 0;
    uint64_t t_enc = 0, n_enc = 0, bytes = 0;
    for (;;) {
        pthread_mutex_lock(&S.m);
        while (S.raw_seq == done) pthread_cond_wait(&S.cv_raw, &S.m);
        FrameInfo fi = S.raw_info; done = S.raw_seq;
        size_t sz = (size_t)fi.w * fi.h * 4;
        if (sz > cap) { free(px); px = malloc(sz); cap = sz; }
        memcpy(px, S.raw, sz);
        pthread_mutex_unlock(&S.m);
        uint64_t t0 = rt_time_us();
        outsz = 0;      /* out is NULL here: TurboJPEG allocates the buffer */
        if (tj3Compress8(tj, px, (int)fi.w, 0, (int)fi.h, TJPF_RGBA, &out, &outsz) < 0) {
            rt_log("stream: JPEG encode failed: %s", tj3GetErrorStr(tj));
            continue;
        }
        t_enc += rt_time_us() - t0; n_enc++; bytes += outsz;
        if (n_enc == 600) {
            rt_log("stream: JPEG %.1f ms/frame, %.0f KB/frame", t_enc / 1000.0 / n_enc, bytes / 1024.0 / n_enc);
            t_enc = n_enc = bytes = 0;
        }
        pthread_mutex_lock(&S.m);
        uint8_t *t = S.jpg; S.jpg = out; out = t;  /* publish the new buffer, free the one it replaces */
        S.jlen = outsz; S.info = fi; S.seq++;
        pthread_cond_broadcast(&S.cv);
        pthread_mutex_unlock(&S.m);
        if (out) { tj3Free(out); out = 0; }
    }
    return 0;
}

static void *server_main(void *arg) {
    int ls = (int)(intptr_t)arg;
    for (;;) {
        int fd = accept(ls, 0, 0);
        if (fd < 0) continue;
        int one = 1;
        setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        struct timeval to = { .tv_sec = 2 };   /* a client that stopped reading (gone, or a page that gave up on it) is dropped */
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &to, sizeof to);
        pthread_t t; pthread_create(&t, 0, client_main, (void *)(intptr_t)fd); pthread_detach(t);
    }
    return 0;
}

int stream_init(void) {
    const char *e = getenv("NOVA_STREAM");
    if (!e || !*e || *e == '0') return 0;
    int port = atoi(e);
    int ls = socket(AF_INET, SOCK_STREAM, 0), one = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port), .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    if (ls < 0 || bind(ls, (struct sockaddr *)&a, sizeof a) || listen(ls, 4)) {
        rt_log("stream: cannot listen on 127.0.0.1:%d, streaming off", port);
        if (ls >= 0) close(ls);
        return 0;
    }
    const char *qe = getenv("NOVA_STREAM_QUALITY");
    S.quality = qe && atoi(qe) > 0 && atoi(qe) <= 100 ? atoi(qe) : 85;
    pthread_t t; pthread_create(&t, 0, server_main, (void *)(intptr_t)ls); pthread_detach(t);
    pthread_t te; pthread_create(&te, 0, encoder_main, 0); pthread_detach(te);
    rt_log("stream: serving %ux%u JPEG frames (quality %d) on http://127.0.0.1:%d/", STREAM_W, STREAM_H, S.quality, port);
    return 1;
}

int stream_wanted(void) {
    pthread_mutex_lock(&S.m); int c = S.clients; pthread_mutex_unlock(&S.m);
    return c > 0;
}

void stream_publish(const void *rgba, uint32_t w, uint32_t h, const float *q) {
    size_t sz = (size_t)w * h * 4;
    pthread_mutex_lock(&S.m);
    if (w != S.raw_info.w || h != S.raw_info.h) { free(S.raw); S.raw = malloc(sz); S.raw_info.w = w; S.raw_info.h = h; }
    memcpy(S.raw, rgba, sz);
    S.raw_info.flags = q ? 1 : 0;
    if (q) memcpy(S.raw_info.q, q, sizeof S.raw_info.q);
    S.raw_seq++;
    pthread_cond_signal(&S.cv_raw);
    pthread_mutex_unlock(&S.m);
}

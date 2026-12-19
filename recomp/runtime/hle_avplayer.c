/* SceAvPlayer (movies) on libavformat/libavcodec.
 *
 * How the game uses it (Movie_Init 0x81366F26 and its methods, RESEARCH.md §26):
 *  - sceAvPlayerInit with a 0x44-byte SceAvPlayerInitData: memory callbacks (allocate 0x81366F17 → Memory_Alloc,
 *    deallocate 0x81366D93, allocateTexture 0x81367E31 → a 1 MiB-aligned CDRAM block mapped for GXM, deallocateTexture
 *    0x81367EBD), file callbacks (open/close = return_false, readOffset 0x81367ED9 and size 0x81367F7D read the movie
 *    through the game's own CRI FS loader from NOVA_FileList_Vita_movie.cpk), the event callback 0x81367FD3,
 *    6 output video buffers, no autoStart.
 *  - sceAvPlayerAddSource(path). The source is opened asynchronously; the event callback gets STATE_READY (2), and the
 *    game's handler (0x81367B28) then wants exactly 2 streams, reads video width/height/duration and audio
 *    channels/rate, enables both and creates a width×height texture of GXM format 0x90003001 (YUV420P2, YVU_CSC1).
 *    Any other stream count sets the movie's error flag and the movie is skipped.
 *  - sceAvPlayerStart later; every frame sceAvPlayerGetVideoData, and on success a sceGxmTransferCopy of the
 *    width×height×1.5 bytes (one contiguous NV12 frame) into that texture.
 *  - MovieAudioThread (0x81367D3E): a 1024-frame stereo 48 kHz SceAudio port; while sceAvPlayerIsActive it outputs
 *    sceAvPlayerGetAudioData's buffer (or silence when there is none). IsActive = 0 ends the thread, and the game's
 *    update (0x813678C2) then stops the movie. Skipping calls sceAvPlayerStop.
 *
 * Implementation: one host thread per player, a guest thread (thread_start_host) so it can call the game's
 * callbacks. It opens the source with a custom AVIOContext over readOffset, decodes H.264 to NV12 (width padded to a
 * multiple of 16 by repeating the last column, so the 854-wide logo movie has a GXM-compatible stride) and AAC to s16
 * stereo 48 kHz (libswresample), into a video queue and an audio FIFO. STATE_READY is sent once a few frames and some
 * audio are buffered. Video is paced by a clock that starts at sceAvPlayerStart (minus pauses): GetVideoData returns
 * the newest frame that is due and drops older ones. Audio is handed out as the audio thread asks (it is paced by the
 * audio device), and samples that fall more than 200 ms behind the clock are dropped.
 *
 * Env: NOVA_MOVIES=0 skips movies (sceAvPlayerInit fails, as before this file).
 */
#include "hle.h"
#include <string.h>
#include <unistd.h>

#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/pixdesc.h>
#include <libswresample/swresample.h>

#define AVP_ERROR_INVALID_PARAMS   0x806A0001u
#define AVP_ERROR_OPERATION_FAILED 0x806A0002u
#define AVP_ERROR_NO_MEMORY        0x806A0003u

enum { EV_STATE_STOP = 1, EV_STATE_READY = 2, EV_STATE_PLAY = 3, EV_STATE_PAUSE = 4 };
enum { ST_IDLE, ST_READY, ST_PLAY, ST_PAUSE, ST_STOP };

#define VQ          48                 /* decoded video frames held (~1.6 s at 29.97 fps) */
#define AF_MAX      (48000 * 3)        /* audio FIFO, frames (3 s) */
#define AUDIO_GRAIN 1024               /* frames per GetAudioData (the game's port size) */
#define AOUT_N      4
#define IO_CHUNK    0x10000

typedef struct { uint8_t *nv12; int64_t pts_ms; } VFrame;

typedef struct Player {
    uint32_t handle;
    /* SceAvPlayerInitData */
    uint32_t mem_obj, f_alloc, f_free, f_alloc_tex, f_free_tex;
    uint32_t file_obj, f_open, f_close, f_read, f_size;
    uint32_t ev_obj, f_event;
    int nbuf;
    char path[512];

    pthread_mutex_t m;
    pthread_cond_t cv;
    GThread *th;
    int quit;
    int state;
    int ready_sent;

    /* streams as the game sees them: [0] video, [1] audio (when present) */
    int nst;
    struct { int type, enabled; } st[2];
    uint32_t w, h, out_w;              /* coded size; out_w = w aligned to 16 (the frame stride and reported width) */
    uint64_t duration_ms;
    int a_channels, a_rate;            /* as reported (output is always stereo 48 kHz) */

    /* decoded data */
    VFrame vq[VQ];
    int vq_head, vq_count;
    int16_t *af;                       /* interleaved stereo */
    int af_rd, af_len;                 /* frames */
    uint64_t a_consumed;               /* frames handed out or dropped since the start of the stream */
    int eof;

    /* clock */
    int started;
    uint64_t t0_us, pause_us, paused_total_us;

    /* guest buffers */
    uint32_t vout[8]; int vout_i, vout_n; uint32_t vout_size, vout_tex;   /* vout_tex: allocated through allocateTexture */
    uint32_t aout[AOUT_N]; int aout_i, aout_cb;
    uint32_t io_buf;

    /* stats */
    uint64_t shown, dropped, a_dropped;

    /* decode thread only */
    uint64_t file_size; int64_t io_pos;
} Player;

#define MAXP 4
static Player *players[MAXP];
static pthread_mutex_t players_m = PTHREAD_MUTEX_INITIALIZER;

static Player *get(uint32_t h) {
    pthread_mutex_lock(&players_m);
    Player *p = 0;
    for (int i = 0; i < MAXP; i++) if (players[i] && players[i]->handle == h) p = players[i];
    pthread_mutex_unlock(&players_m);
    return p;
}

static int movies_flag = -1;                     /* settings menu: applies to the next movie (checked at sceAvPlayerInit) */
int avplayer_movies_on(void) {
    if (movies_flag < 0) { const char *e = getenv("NOVA_MOVIES"); movies_flag = !(e && *e == '0'); }
    return movies_flag;
}
void avplayer_set_movies(int on) { movies_flag = on != 0; }
#define movies_on avplayer_movies_on

/* guest call with up to 5 arguments (the 5th on the stack); returns r0 | r1 << 32 */
static uint64_t gcall(Cpu *c, uint32_t fn, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3, uint32_t a4) {
    Cpu saved = *c;
    c->r[0] = a0; c->r[1] = a1; c->r[2] = a2; c->r[3] = a3; c->r[14] = 0;
    c->r[13] = (c->r[13] - 64) & ~7u;
    st32(c->r[13], a4);
    rt_call(c, fn);
    uint64_t r = c->r[0] | (uint64_t)c->r[1] << 32;
    *c = saved;
    c->excl_addr = EXCL_NONE;
    return r;
}

static uint64_t clock_ms(Player *p) {           /* p->m held */
    if (!p->started) return 0;
    uint64_t now = p->state == ST_PAUSE ? p->pause_us : rt_time_us();
    return (now - p->t0_us - p->paused_total_us) / 1000;
}

/* ------------------------------------------------------------------ decode thread */
static Cpu *io_cpu(void) { return &t_self->cpu; }

static int io_read(void *opaque, uint8_t *buf, int size) {
    Player *p = opaque;
    if ((uint64_t)p->io_pos >= p->file_size) return AVERROR_EOF;
    uint64_t left = p->file_size - (uint64_t)p->io_pos;
    uint32_t n = (uint32_t)(size < IO_CHUNK ? size : IO_CHUNK);
    if (n > left) n = (uint32_t)left;
    int32_t r = (int32_t)gcall(io_cpu(), p->f_read, p->file_obj, p->io_buf, (uint32_t)p->io_pos, (uint32_t)((uint64_t)p->io_pos >> 32), n);
    if (r <= 0) { rt_log("sceAvPlayer: readOffset(%#llx, %u) failed (%d)", (unsigned long long)p->io_pos, n, r); return AVERROR(EIO); }
    if ((uint32_t)r > n) r = (int32_t)n;
    memcpy(buf, g_mem + p->io_buf, (size_t)r);
    p->io_pos += r;
    return r;
}
static int64_t io_seek(void *opaque, int64_t off, int whence) {
    Player *p = opaque;
    switch (whence & ~AVSEEK_FORCE) {
    case AVSEEK_SIZE: return (int64_t)p->file_size;
    case SEEK_SET: p->io_pos = off; break;
    case SEEK_CUR: p->io_pos += off; break;
    case SEEK_END: p->io_pos = (int64_t)p->file_size + off; break;
    default: return -1;
    }
    return p->io_pos;
}

static void event(Player *p, int id) {
    if (p->f_event) gcall(io_cpu(), p->f_event, p->ev_obj, (uint32_t)id, 0, 0, 0);
}

/* yuv420p frame -> NV12 of out_w × h (U first), the right edge padded with the last column */
static void to_nv12(Player *p, const AVFrame *f, uint8_t *dst) {
    const uint32_t w = p->w, h = p->h, ow = p->out_w, cw = (w + 1) / 2, ch = (h + 1) / 2;
    for (uint32_t y = 0; y < h; y++) {
        const uint8_t *s = f->data[0] + (size_t)y * f->linesize[0];
        uint8_t *d = dst + (size_t)y * ow;
        memcpy(d, s, w);
        if (ow > w) memset(d + w, s[w - 1], ow - w);
    }
    uint8_t *uv = dst + (size_t)ow * h;
    for (uint32_t y = 0; y < ch; y++) {
        const uint8_t *u = f->data[1] + (size_t)y * f->linesize[1], *v = f->data[2] + (size_t)y * f->linesize[2];
        uint8_t *d = uv + (size_t)y * ow;
        for (uint32_t x = 0; x < ow / 2; x++) {
            uint32_t sx = x < cw ? x : cw - 1;
            d[2 * x] = u[sx]; d[2 * x + 1] = v[sx];
        }
    }
}

static int64_t ts_ms(int64_t ts, AVStream *s) {
    if (ts == AV_NOPTS_VALUE) return -1;
    if (s->start_time != AV_NOPTS_VALUE) ts -= s->start_time;
    return av_rescale_q(ts, s->time_base, (AVRational){ 1, 1000 });
}

/* called with p->m held (released around the callback): send STATE_READY once some video and audio are buffered, or
 * unconditionally (force) before the decoder blocks on a full queue, so that a file whose streams are interleaved in
 * long runs cannot stall before the game ever starts it */
static void maybe_ready(Player *p, int has_audio, int force) {
    if (p->ready_sent) return;
    if (!force && !p->eof && !(p->vq_count >= 4 && (!has_audio || p->af_len >= 12000))) return;
    p->ready_sent = 1; p->state = ST_READY;
    pthread_mutex_unlock(&p->m);
    event(p, EV_STATE_READY);
    pthread_mutex_lock(&p->m);
}

static void av_thread(GThread *t) {
    Player *p = players[t->start_arg0];
    AVFormatContext *fmt = 0; AVIOContext *io = 0;
    AVCodecContext *vdec = 0, *adec = 0; SwrContext *swr = 0;
    AVPacket *pkt = av_packet_alloc(); AVFrame *fr = av_frame_alloc();
    int vi = -1, ai = -1, ok = 0;
    char why[160] = "";

    p->io_buf = gmem_alloc(IO_CHUNK + 0x200, 64, "SceAvPlayerIo", 0);
    /* open: the game's callback (return_false here) gets the path; its size callback gives the length */
    snprintf((char *)g_mem + p->io_buf, 0x200, "%s", p->path);
    if (p->f_open && (int32_t)gcall(io_cpu(), p->f_open, p->file_obj, p->io_buf, 0, 0, 0) < 0) { snprintf(why, sizeof why, "open callback failed"); goto done; }
    p->file_size = p->f_size ? gcall(io_cpu(), p->f_size, p->file_obj, 0, 0, 0, 0) : 0;
    if (!p->file_size || p->file_size > (1ull << 40)) { snprintf(why, sizeof why, "size callback gave %llu", (unsigned long long)p->file_size); goto done; }

    fmt = avformat_alloc_context();
    uint8_t *iob = av_malloc(IO_CHUNK);
    io = avio_alloc_context(iob, IO_CHUNK, 0, p, io_read, 0, io_seek);
    fmt->pb = io; fmt->flags |= AVFMT_FLAG_CUSTOM_IO;
    int e = avformat_open_input(&fmt, 0, 0, 0);
    if (e < 0) { fmt = 0; snprintf(why, sizeof why, "avformat_open_input: %s", av_err2str(e)); goto done; }
    if ((e = avformat_find_stream_info(fmt, 0)) < 0) { snprintf(why, sizeof why, "find_stream_info: %s", av_err2str(e)); goto done; }
    vi = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, 0, 0);
    ai = av_find_best_stream(fmt, AVMEDIA_TYPE_AUDIO, -1, -1, 0, 0);
    if (vi < 0) { snprintf(why, sizeof why, "no video stream"); goto done; }
    {
        AVStream *s = fmt->streams[vi];
        const AVCodec *cd = avcodec_find_decoder(s->codecpar->codec_id);
        vdec = cd ? avcodec_alloc_context3(cd) : 0;
        if (!vdec || avcodec_parameters_to_context(vdec, s->codecpar) < 0) { snprintf(why, sizeof why, "no video decoder"); goto done; }
        vdec->thread_count = 2;
        if (avcodec_open2(vdec, cd, 0) < 0) { snprintf(why, sizeof why, "video decoder open failed"); goto done; }
        p->w = (uint32_t)s->codecpar->width; p->h = (uint32_t)s->codecpar->height;
        if (!p->w || !p->h || p->w > 4096 || p->h > 4096) { snprintf(why, sizeof why, "bad video size %ux%u", p->w, p->h); goto done; }
        p->out_w = (p->w + 15) & ~15u;
    }
    if (ai >= 0) {
        AVStream *s = fmt->streams[ai];
        const AVCodec *cd = avcodec_find_decoder(s->codecpar->codec_id);
        adec = cd ? avcodec_alloc_context3(cd) : 0;
        if (adec && avcodec_parameters_to_context(adec, s->codecpar) >= 0 && avcodec_open2(adec, cd, 0) >= 0) {
            AVChannelLayout stereo = AV_CHANNEL_LAYOUT_STEREO;
            if (swr_alloc_set_opts2(&swr, &stereo, AV_SAMPLE_FMT_S16, 48000, &adec->ch_layout, adec->sample_fmt, adec->sample_rate, 0, 0) < 0 || swr_init(swr) < 0) {
                rt_log("sceAvPlayer: audio resampler setup failed, audio dropped");
                swr_free(&swr); avcodec_free_context(&adec); ai = -1;
            }
        } else {
            rt_log("sceAvPlayer: no decoder for audio codec %s, audio dropped", avcodec_get_name(s->codecpar->codec_id));
            avcodec_free_context(&adec); ai = -1;
        }
    }
    {
        int64_t d = fmt->duration != AV_NOPTS_VALUE ? fmt->duration / 1000 : ts_ms(fmt->streams[vi]->duration, fmt->streams[vi]);
        p->duration_ms = d > 0 ? (uint64_t)d : 0;
    }
    /* output buffers: video through the game's allocateTexture (as the real library; CDRAM mapped for GXM), audio
     * through allocate. 1 row of slack: the game's copy reads one row past the frame (see the file comment). */
    p->vout_size = p->out_w * p->h * 3 / 2 + p->out_w;
    p->vout_n = p->nbuf < 1 ? 1 : p->nbuf > 8 ? 8 : p->nbuf;
    for (int i = 0; i < p->vout_n; i++) {
        uint32_t a = p->f_alloc_tex ? (uint32_t)gcall(io_cpu(), p->f_alloc_tex, p->mem_obj, 0x100, p->vout_size, 0, 0) : 0;
        if (a) p->vout_tex = 1;
        else a = gmem_alloc(p->vout_size, 0x100, "SceAvPlayerVideo", 0);
        p->vout[i] = a;
    }
    for (int i = 0; i < AOUT_N; i++) {
        uint32_t a = p->f_alloc ? (uint32_t)gcall(io_cpu(), p->f_alloc, p->mem_obj, 0x40, AUDIO_GRAIN * 4, 0, 0) : 0;
        if (a) p->aout_cb = 1;
        else a = gmem_alloc(AUDIO_GRAIN * 4, 0x40, "SceAvPlayerAudio", 0);
        p->aout[i] = a;
    }
    for (int i = 0; i < VQ; i++) p->vq[i].nv12 = malloc((size_t)p->out_w * p->h * 3 / 2);
    p->af = malloc((size_t)AF_MAX * 4);

    pthread_mutex_lock(&p->m);
    p->nst = 0;
    p->st[p->nst++].type = 0;
    if (ai >= 0) p->st[p->nst++].type = 1;
    p->a_channels = ai >= 0 ? 2 : 0; p->a_rate = ai >= 0 ? 48000 : 0;
    pthread_mutex_unlock(&p->m);
    ok = 1;
    rt_log("sceAvPlayer: %s: %s %ux%u (frame %ux%u), %s, %llu ms, %llu bytes", p->path, avcodec_get_name(vdec->codec_id), p->w, p->h,
           p->out_w, p->h, ai >= 0 ? avcodec_get_name(adec->codec_id) : "no audio", (unsigned long long)p->duration_ms,
           (unsigned long long)p->file_size);

    /* decode loop */
    for (int flushing = 0;;) {
        pthread_mutex_lock(&p->m);
        maybe_ready(p, ai >= 0, 0);
        if (!p->quit && !p->eof && (p->vq_count >= VQ || p->af_len > AF_MAX - 8192)) maybe_ready(p, ai >= 0, 1);
        while (!p->quit && !p->eof && (p->vq_count >= VQ || p->af_len > AF_MAX - 8192)) pthread_cond_wait(&p->cv, &p->m);
        int stop = p->quit || p->eof;
        pthread_mutex_unlock(&p->m);
        if (stop) break;

        int si;
        if (!flushing) {
            int r = av_read_frame(fmt, pkt);
            if (r < 0) {
                if (r != AVERROR_EOF) rt_log("sceAvPlayer: read: %s (treated as the end)", av_err2str(r));
                flushing = 1;
                avcodec_send_packet(vdec, 0);
                if (adec) avcodec_send_packet(adec, 0);
            } else {
                si = pkt->stream_index;
                if (si == vi) avcodec_send_packet(vdec, pkt);
                else if (si == ai) avcodec_send_packet(adec, pkt);
                av_packet_unref(pkt);
            }
        }
        int got_any = 0;
        while (avcodec_receive_frame(vdec, fr) >= 0) {
            got_any = 1;
            if (fr->format != AV_PIX_FMT_YUV420P && fr->format != AV_PIX_FMT_YUVJ420P) {
                static int warned;
                if (!warned++) rt_log("sceAvPlayer: video pixel format %s not handled (frames dropped)", av_get_pix_fmt_name(fr->format));
                av_frame_unref(fr); continue;
            }
            pthread_mutex_lock(&p->m);
            if (p->vq_count >= VQ) maybe_ready(p, ai >= 0, 1);
            while (!p->quit && p->vq_count >= VQ) pthread_cond_wait(&p->cv, &p->m);
            if (p->quit) { pthread_mutex_unlock(&p->m); av_frame_unref(fr); break; }
            VFrame *v = &p->vq[(p->vq_head + p->vq_count) % VQ];
            pthread_mutex_unlock(&p->m);
            to_nv12(p, fr, v->nv12);
            v->pts_ms = ts_ms(fr->best_effort_timestamp, fmt->streams[vi]);
            av_frame_unref(fr);
            pthread_mutex_lock(&p->m);
            if (v->pts_ms < 0) v->pts_ms = p->vq_count ? p->vq[(p->vq_head + p->vq_count - 1) % VQ].pts_ms + 33 : 0;
            p->vq_count++;
            pthread_cond_broadcast(&p->cv);
            pthread_mutex_unlock(&p->m);
        }
        while (adec && avcodec_receive_frame(adec, fr) >= 0) {
            got_any = 1;
            int n = swr_get_out_samples(swr, fr->nb_samples);
            pthread_mutex_lock(&p->m);
            if (p->af_len + n > AF_MAX) maybe_ready(p, ai >= 0, 1);
            while (!p->quit && p->af_len + n > AF_MAX) pthread_cond_wait(&p->cv, &p->m);
            if (p->quit) { pthread_mutex_unlock(&p->m); av_frame_unref(fr); break; }
            if (p->af_rd + p->af_len + n > AF_MAX) {               /* compact */
                memmove(p->af, p->af + 2 * p->af_rd, (size_t)p->af_len * 4);
                p->af_rd = 0;
            }
            uint8_t *out = (uint8_t *)(p->af + 2 * (p->af_rd + p->af_len));
            pthread_mutex_unlock(&p->m);
            int got = swr_convert(swr, &out, n, (const uint8_t **)fr->extended_data, fr->nb_samples);
            av_frame_unref(fr);
            pthread_mutex_lock(&p->m);
            if (got > 0) p->af_len += got;
            pthread_cond_broadcast(&p->cv);
            pthread_mutex_unlock(&p->m);
        }
        if (flushing && !got_any) {
            pthread_mutex_lock(&p->m);
            p->eof = 1;
            pthread_cond_broadcast(&p->cv);
            pthread_mutex_unlock(&p->m);
        }
    }
    /* stay until Close: the player's data is read by the game until then */
    pthread_mutex_lock(&p->m);
    maybe_ready(p, ai >= 0, 1);              /* a stream that ended before READY (very short): still announce it */
    while (!p->quit) pthread_cond_wait(&p->cv, &p->m);
    pthread_mutex_unlock(&p->m);

done:
    if (!ok) {
        rt_log("sceAvPlayer: %s: cannot play (%s); the movie is skipped", p->path, why);
        pthread_mutex_lock(&p->m);
        p->nst = 0; p->eof = 1; p->ready_sent = 1; p->state = ST_READY;
        pthread_mutex_unlock(&p->m);
        event(p, EV_STATE_READY);            /* the game's handler sees 0 streams and skips the movie */
        pthread_mutex_lock(&p->m);
        while (!p->quit) pthread_cond_wait(&p->cv, &p->m);
        pthread_mutex_unlock(&p->m);
    }
    if (p->f_close) gcall(io_cpu(), p->f_close, p->file_obj, 0, 0, 0, 0);
    swr_free(&swr);
    avcodec_free_context(&vdec);
    avcodec_free_context(&adec);
    if (fmt) avformat_close_input(&fmt);
    if (io) { av_freep(&io->buffer); avio_context_free(&io); }
    av_packet_free(&pkt);
    av_frame_free(&fr);
}

/* ------------------------------------------------------------------ API */
/* SceAvPlayerHandle sceAvPlayerInit(SceAvPlayerInitData *) */
HLE(4c847adf, sceAvPlayerInit) {
    uint32_t d = A(0);
    if (!movies_on()) { rt_log("sceAvPlayerInit: NOVA_MOVIES=0, movie skipped"); RET(0); return; }
    if (!d) { RET(0); return; }
    av_log_set_level(AV_LOG_ERROR);        /* FFmpeg's own warnings (e.g. "UDTA parsing failed") are harmless here */
    Player *p = calloc(1, sizeof *p);
    pthread_mutex_init(&p->m, 0); pthread_cond_init(&p->cv, 0);
    p->mem_obj = ld32(d + 0x00); p->f_alloc = ld32(d + 0x04); p->f_free = ld32(d + 0x08);
    p->f_alloc_tex = ld32(d + 0x0C); p->f_free_tex = ld32(d + 0x10);
    p->file_obj = ld32(d + 0x14); p->f_open = ld32(d + 0x18); p->f_close = ld32(d + 0x1C);
    p->f_read = ld32(d + 0x20); p->f_size = ld32(d + 0x24);
    p->ev_obj = ld32(d + 0x28); p->f_event = ld32(d + 0x2C);
    p->nbuf = (int)ld32(d + 0x38);
    if (ld8(d + 0x3C)) rt_log("sceAvPlayerInit: autoStart is not implemented (the game does not use it)");
    if (!p->f_read || !p->f_size) { rt_log("sceAvPlayerInit: no file callbacks (direct file access not implemented): movie skipped"); free(p); RET(0); return; }
    pthread_mutex_lock(&players_m);
    int slot = -1;
    for (int i = 0; i < MAXP; i++) if (!players[i]) { slot = i; break; }
    if (slot >= 0) { p->handle = gmem_alloc(16, 16, "SceAvPlayerHandle", 0); players[slot] = p; }
    pthread_mutex_unlock(&players_m);
    if (slot < 0) { rt_log("sceAvPlayerInit: too many players"); free(p); RET(0); return; }
    TRACE("sceAvPlayerInit -> %08x (buffers %d)", p->handle, p->nbuf);
    RET(p->handle);
}

/* int sceAvPlayerAddSource(handle, const char *path) */
HLE(bc83c8fd, sceAvPlayerAddSource) {
    Player *p = get(A(0));
    if (!p || !A(1)) { RET(AVP_ERROR_INVALID_PARAMS); return; }
    if (p->th) { rt_log("sceAvPlayerAddSource: a second source is not supported"); RET(AVP_ERROR_OPERATION_FAILED); return; }
    snprintf(p->path, sizeof p->path, "%s", GSTR(A(1)));
    int slot = 0;
    pthread_mutex_lock(&players_m);
    for (int i = 0; i < MAXP; i++) if (players[i] == p) slot = i;
    pthread_mutex_unlock(&players_m);
    p->th = thread_create("SceAvPlayer", 0, 0x10000100u, 0x10000, 0);
    p->th->start_arg0 = (uint32_t)slot;
    thread_start_host(p->th, av_thread);
    rt_log("sceAvPlayerAddSource(%s)", p->path);
    RET(0);
}

HLE(2acb4217, sceAvPlayerStart) {
    Player *p = get(A(0));
    if (!p) { RET(AVP_ERROR_INVALID_PARAMS); return; }
    pthread_mutex_lock(&p->m);
    int ok = p->ready_sent && p->nst > 0;
    if (ok && !p->started) { p->started = 1; p->t0_us = rt_time_us(); }
    if (ok) p->state = ST_PLAY;
    pthread_mutex_unlock(&p->m);
    TRACE("sceAvPlayerStart(%08x) -> %d", A(0), ok);
    RET(ok ? 0 : AVP_ERROR_OPERATION_FAILED);
}

HLE(bd35e360, sceAvPlayerStop) {
    Player *p = get(A(0));
    if (!p) { RET(AVP_ERROR_INVALID_PARAMS); return; }
    pthread_mutex_lock(&p->m);
    if (p->state != ST_STOP)
        rt_log("sceAvPlayer: %s stopped at %llu ms (%llu frames shown, %llu late frames dropped, %llu audio frames dropped)", p->path,
               (unsigned long long)clock_ms(p), (unsigned long long)p->shown, (unsigned long long)p->dropped, (unsigned long long)p->a_dropped);
    p->state = ST_STOP;
    p->quit = 1;                       /* the decoder stops; the thread is joined in Close */
    pthread_cond_broadcast(&p->cv);
    pthread_mutex_unlock(&p->m);
    RET(0);
}

HLE(34fd744b, sceAvPlayerPause) {
    Player *p = get(A(0));
    if (!p) { RET(AVP_ERROR_INVALID_PARAMS); return; }
    pthread_mutex_lock(&p->m);
    if (p->state == ST_PLAY) { p->pause_us = rt_time_us(); p->state = ST_PAUSE; }
    pthread_mutex_unlock(&p->m);
    RET(0);
}

HLE(11ff162d, sceAvPlayerResume) {
    Player *p = get(A(0));
    if (!p) { RET(AVP_ERROR_INVALID_PARAMS); return; }
    pthread_mutex_lock(&p->m);
    if (p->state == ST_PAUSE) { p->paused_total_us += rt_time_us() - p->pause_us; p->state = ST_PLAY; }
    pthread_mutex_unlock(&p->m);
    RET(0);
}

HLE(7aa29b2d, sceAvPlayerClose) {
    Player *p = get(A(0));
    if (!p) { RET(AVP_ERROR_INVALID_PARAMS); return; }
    pthread_mutex_lock(&p->m);
    p->quit = 1; p->state = ST_STOP;
    pthread_cond_broadcast(&p->cv);
    pthread_mutex_unlock(&p->m);
    if (p->th) pthread_join(p->th->host, 0);
    /* guest buffers back to the game's allocator (when they came from it) */
    for (int i = 0; i < p->vout_n; i++)
        if (p->vout[i] && p->vout_tex && p->f_free_tex) rt_guest_call(c, p->f_free_tex, p->mem_obj, p->vout[i], 0, 0);
    for (int i = 0; i < AOUT_N; i++)
        if (p->aout[i] && p->aout_cb && p->f_free) rt_guest_call(c, p->f_free, p->mem_obj, p->aout[i], 0, 0);
    for (int i = 0; i < VQ; i++) free(p->vq[i].nv12);
    free(p->af);
    pthread_mutex_lock(&players_m);
    for (int i = 0; i < MAXP; i++) if (players[i] == p) players[i] = 0;
    pthread_mutex_unlock(&players_m);
    TRACE("sceAvPlayerClose(%08x)", A(0));
    /* the GThread, the mutex and the small guest blocks (handle, io buffer) are leaked: a few per movie */
    free(p);
    RET(0);
}

/* SceBool sceAvPlayerIsActive(handle): playing or paused, and not yet at the end of every stream */
HLE(2e4ff35f, sceAvPlayerIsActive) {
    Player *p = get(A(0));
    if (!p) { RET(0); return; }
    pthread_mutex_lock(&p->m);
    int a = (p->state == ST_PLAY || p->state == ST_PAUSE) && !(p->eof && p->vq_count == 0 && p->af_len < AUDIO_GRAIN);
    if (!a && p->state == ST_PLAY) {
        rt_log("sceAvPlayer: %s ended at %llu ms (%llu frames shown, %llu late frames dropped, %llu audio frames dropped)", p->path,
               (unsigned long long)clock_ms(p), (unsigned long long)p->shown, (unsigned long long)p->dropped, (unsigned long long)p->a_dropped);
        p->state = ST_STOP;
    }
    pthread_mutex_unlock(&p->m);
    RET(a);
}

HLE(2cd86fd6, sceAvPlayerStreamCount) {
    Player *p = get(A(0));
    if (!p) { RET(AVP_ERROR_INVALID_PARAMS); return; }
    pthread_mutex_lock(&p->m);
    int n = p->nst;
    pthread_mutex_unlock(&p->m);
    RET(n);
}

/* int sceAvPlayerGetStreamInfo(handle, streamIndex, SceAvPlayerStreamInfo *): type (0 video, 1 audio), details at +8
 * (video: width, height, float aspectRatio, languageCode[4]; audio: u16 channelCount, u32 sampleRate at +4, size at +8,
 * languageCode), u64 duration (ms) at +0x18, u64 startTime at +0x20 */
HLE(34e2d370, sceAvPlayerGetStreamInfo) {
    Player *p = get(A(0));
    uint32_t i = A(1), o = A(2);
    if (!p || !o) { RET(AVP_ERROR_INVALID_PARAMS); return; }
    pthread_mutex_lock(&p->m);
    if ((int)i >= p->nst) { pthread_mutex_unlock(&p->m); RET(AVP_ERROR_INVALID_PARAMS); return; }
    memset(g_mem + o, 0, 0x28);
    st32(o, (uint32_t)p->st[i].type);
    if (p->st[i].type == 0) {
        float ar = (float)p->out_w / (float)p->h; uint32_t arb; memcpy(&arb, &ar, 4);
        st32(o + 8, p->out_w); st32(o + 12, p->h); st32(o + 16, arb);
    } else {
        st16(o + 8, (uint16_t)p->a_channels); st32(o + 12, (uint32_t)p->a_rate); st32(o + 16, AUDIO_GRAIN * 4);
    }
    memcpy(g_mem + o + 20, "eng", 4);
    st32(o + 0x18, (uint32_t)p->duration_ms); st32(o + 0x1C, (uint32_t)(p->duration_ms >> 32));
    pthread_mutex_unlock(&p->m);
    RET(0);
}

HLE(70127ab8, sceAvPlayerEnableStream) {
    Player *p = get(A(0));
    if (!p) { RET(AVP_ERROR_INVALID_PARAMS); return; }
    pthread_mutex_lock(&p->m);
    int ok = (int)A(1) < p->nst;
    if (ok) p->st[A(1)].enabled = 1;
    pthread_mutex_unlock(&p->m);
    RET(ok ? 0 : AVP_ERROR_INVALID_PARAMS);
}

/* SceAvPlayerFrameInfo (0x20): pData, u64 timeStamp (ms) at +8, details at +0x10 (as in the stream info) */
static void frame_info(uint32_t o, uint32_t data, uint64_t ts) {
    memset(g_mem + o, 0, 0x20);
    st32(o, data); st32(o + 8, (uint32_t)ts); st32(o + 12, (uint32_t)(ts >> 32));
}

/* SceBool sceAvPlayerGetVideoData(handle, SceAvPlayerFrameInfo *): the newest due frame, older due ones dropped */
HLE(8bc3221b, sceAvPlayerGetVideoData) {
    Player *p = get(A(0));
    uint32_t o = A(1);
    if (!p || !o) { RET(0); return; }
    pthread_mutex_lock(&p->m);
    if (p->state != ST_PLAY || !p->nst || !p->st[0].enabled || !p->vq_count) { pthread_mutex_unlock(&p->m); RET(0); return; }
    int64_t now = (int64_t)clock_ms(p);
    while (p->vq_count >= 2 && p->vq[(p->vq_head + 1) % VQ].pts_ms <= now) {
        p->vq_head = (p->vq_head + 1) % VQ; p->vq_count--; p->dropped++;
    }
    VFrame *v = &p->vq[p->vq_head];
    if (v->pts_ms > now) { pthread_cond_broadcast(&p->cv); pthread_mutex_unlock(&p->m); RET(0); return; }
    uint32_t dst = p->vout[p->vout_i++ % p->vout_n];
    memcpy(g_mem + dst, v->nv12, (size_t)p->out_w * p->h * 3 / 2);
    frame_info(o, dst, (uint64_t)v->pts_ms);
    float ar = (float)p->out_w / (float)p->h; uint32_t arb; memcpy(&arb, &ar, 4);
    st32(o + 0x10, p->out_w); st32(o + 0x14, p->h); st32(o + 0x18, arb); memcpy(g_mem + o + 0x1C, "eng", 4);
    p->vq_head = (p->vq_head + 1) % VQ; p->vq_count--; p->shown++;
    pthread_cond_broadcast(&p->cv);
    pthread_mutex_unlock(&p->m);
    RET(1);
}

/* SceBool sceAvPlayerGetAudioData(handle, SceAvPlayerFrameInfo *): 1024 frames of s16 stereo 48 kHz */
HLE(a10fc252, sceAvPlayerGetAudioData) {
    Player *p = get(A(0));
    uint32_t o = A(1);
    if (!p || !o) { RET(0); return; }
    pthread_mutex_lock(&p->m);
    if (p->state != ST_PLAY || p->nst < 2 || !p->st[1].enabled) { pthread_mutex_unlock(&p->m); RET(0); return; }
    /* behind the video clock by more than 200 ms (e.g. the audio thread started late): catch up */
    uint64_t now_fr = clock_ms(p) * 48;
    if (now_fr > p->a_consumed + 9600) {
        uint64_t skip = now_fr - p->a_consumed - 4800;
        if (skip > (uint64_t)p->af_len) skip = (uint64_t)p->af_len;
        skip -= skip % AUDIO_GRAIN;
        p->af_rd += (int)skip; p->af_len -= (int)skip; p->a_consumed += skip; p->a_dropped += skip;
    }
    if (p->af_len < AUDIO_GRAIN) { pthread_cond_broadcast(&p->cv); pthread_mutex_unlock(&p->m); RET(0); return; }
    uint32_t dst = p->aout[p->aout_i++ % AOUT_N];
    memcpy(g_mem + dst, p->af + 2 * p->af_rd, AUDIO_GRAIN * 4);
    frame_info(o, dst, p->a_consumed / 48);
    st16(o + 0x10, 2); st32(o + 0x14, 48000); st32(o + 0x18, AUDIO_GRAIN * 4); memcpy(g_mem + o + 0x1C, "eng", 4);
    p->af_rd += AUDIO_GRAIN; p->af_len -= AUDIO_GRAIN; p->a_consumed += AUDIO_GRAIN;
    if (!p->af_len) p->af_rd = 0;
    pthread_cond_broadcast(&p->cv);
    pthread_mutex_unlock(&p->m);
    RET(1);
}

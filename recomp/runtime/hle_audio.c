/* HLE: SceAudio output ports on SDL3.
 *
 * sceAudioOutOutput blocks like the hardware: a port holds at most AUDIO_QUEUE grains, so the caller's loop
 * (CRI's NGS server, 0x819F7E20) runs at the output rate. The host device pulls a whole period at a time
 * (CoreAudio on a Mac: 1024 frames at 44.1 kHz, ~1115 source frames, more than 3 grains of 256), so the limit
 * is also at least two device periods. With less, every period was partly padded with silence: crackling
 * audio played at ~45% of the data rate. Each port is an SDL_AudioStream bound to the default
 * playback device; SDL mixes the ports. Without a device (NOVA_AUDIO=0, or SDL fails) the same pacing comes from
 * the host clock.
 *
 *   NOVA_AUDIO=0       no audio device (output is paced and dropped)
 *   NOVA_WAV=<file>    also write the main port's output to a WAV file (s16 stereo 48 kHz)
 */
#include "hle.h"
#include <SDL3/SDL.h>
#include <string.h>
#include <unistd.h>

#define SCE_AUDIO_OUT_ERROR_INVALID_PORT       0x80260004u
#define SCE_AUDIO_OUT_ERROR_INVALID_PARAMETER  0x80260003u   /* approximate; callers test < 0 */
#define SCE_AUDIO_OUT_ERROR_PORT_FULL          0x80260002u
#define NPORTS 8
#define AUDIO_QUEUE 3

typedef struct {
    int open, type, len, freq, ch;
    int limit;                               /* queued bytes above which sceAudioOutOutput waits */
    SDL_AudioStream *st;
    uint64_t due_us;                         /* clock pacing when there is no stream */
    float gain;
} Port;
static Port ports[NPORTS];
static pthread_mutex_t au_m = PTHREAD_MUTEX_INITIALIZER;
static SDL_AudioDeviceID dev;
static int dev_tried, dev_freq, dev_frames;
/* master volume, 0..1 (NOVA_VOLUME=0..100 at start, settings menu at run time): the SDL device's gain */
static float master = -1;
float audio_volume(void) {
    if (master < 0) { const char *e = getenv("NOVA_VOLUME"); int v = e && *e ? atoi(e) : 100; master = (v < 0 ? 0 : v > 100 ? 100 : v) / 100.f; }
    return master;
}
void audio_set_volume(float v) {
    pthread_mutex_lock(&au_m);
    master = v < 0 ? 0 : v > 1 ? 1 : v;
    if (dev) SDL_SetAudioDeviceGain(dev, master);
    pthread_mutex_unlock(&au_m);
}

static FILE *wav; static uint32_t wav_bytes;
static void wav_open(void) {
    const char *p = getenv("NOVA_WAV");
    if (!p || wav) return;
    wav = fopen(p, "wb");
    if (!wav) { rt_log("NOVA_WAV: cannot open %s", p); return; }
    static const uint8_t h[44] = { 'R','I','F','F', 0,0,0,0, 'W','A','V','E', 'f','m','t',' ', 16,0,0,0, 1,0, 2,0,
        0x80,0xBB,0,0, 0x00,0xEE,0x02,0, 4,0, 16,0, 'd','a','t','a', 0,0,0,0 };
    fwrite(h, 1, 44, wav);
}
static void wav_write(const void *d, uint32_t n) {
    fwrite(d, 1, n, wav);
    wav_bytes += n;
    uint32_t riff = 36 + wav_bytes;
    long at = ftell(wav);
    fseek(wav, 4, SEEK_SET); fwrite(&riff, 4, 1, wav);
    fseek(wav, 40, SEEK_SET); fwrite(&wav_bytes, 4, 1, wav);
    fseek(wav, at, SEEK_SET);
    fflush(wav);
}

static void device_open(void) {
    if (dev_tried) return;
    dev_tried = 1;
    const char *e = getenv("NOVA_AUDIO");
    if (e && !strcmp(e, "0")) { rt_log("audio: disabled (NOVA_AUDIO=0)"); return; }
    SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");   /* keep SIGINT/SIGTERM fatal (timeout, Ctrl-C) */
    if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) { rt_log("audio: SDL audio init failed: %s", SDL_GetError()); return; }
    dev = SDL_OpenAudioDevice(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, NULL);
    if (!dev) { rt_log("audio: no playback device: %s", SDL_GetError()); return; }
    SDL_AudioSpec ds;
    if (!SDL_GetAudioDeviceFormat(dev, &ds, &dev_frames)) { ds.freq = 48000; dev_frames = 0; }
    dev_freq = ds.freq;
    SDL_SetAudioDeviceGain(dev, audio_volume());
    rt_log("audio: SDL device '%s' (%d Hz, %d-frame period)", SDL_GetAudioDeviceName(dev), dev_freq, dev_frames);
}

/* int sceAudioOutOpenPort(type, len, freq, mode) — type 0 main, 1 BGM, 2 voice; mode 0 mono, 1 stereo */
HLE(5bc341e4, sceAudioOutOpenPort) {
    int type = (int)A(0), len = (int)A(1), freq = (int)A(2), mode = (int)A(3);
    if (len <= 0 || len > 65536 || freq <= 0 || mode < 0 || mode > 1) { RET(SCE_AUDIO_OUT_ERROR_INVALID_PARAMETER); return; }
    pthread_mutex_lock(&au_m);
    device_open();
    int i = 0;
    while (i < NPORTS && ports[i].open) i++;
    if (i == NPORTS) { pthread_mutex_unlock(&au_m); RET(SCE_AUDIO_OUT_ERROR_PORT_FULL); return; }
    Port *p = &ports[i];
    memset(p, 0, sizeof *p);
    p->open = 1; p->type = type; p->len = len; p->freq = freq; p->ch = mode ? 2 : 1; p->gain = 1;
    if (dev) {
        SDL_AudioSpec sp = { SDL_AUDIO_S16LE, p->ch, freq };
        p->st = SDL_CreateAudioStream(&sp, NULL);
        if (p->st && !SDL_BindAudioStream(dev, p->st)) { SDL_DestroyAudioStream(p->st); p->st = 0; }
    }
    int frame = p->ch * 2;
    p->limit = len * frame * (AUDIO_QUEUE - 1);
    if (dev_frames > 0 && dev_freq > 0) {
        int period = (int)(((int64_t)dev_frames * freq + dev_freq - 1) / dev_freq) * frame;
        if (p->limit < 2 * period) p->limit = 2 * period;
    }
    if (type == 0 && p->ch == 2 && freq == 48000) wav_open();
    pthread_mutex_unlock(&au_m);
    rt_log("sceAudioOutOpenPort(type %d, %d frames, %d Hz, %s) -> %d%s, queue limit %d bytes", type, len, freq,
           mode ? "stereo" : "mono", i + 1, p->st ? "" : " (no device: paced only)", p->limit);
    RET(i + 1);
}
static Port *port(uint32_t id) { return id >= 1 && id <= NPORTS && ports[id - 1].open ? &ports[id - 1] : 0; }

HLE(69e2e6b5, sceAudioOutReleasePort) {
    pthread_mutex_lock(&au_m);
    Port *p = port(A(0));
    if (p) { if (p->st) SDL_DestroyAudioStream(p->st); memset(p, 0, sizeof *p); }
    pthread_mutex_unlock(&au_m);
    RET(p ? 0 : SCE_AUDIO_OUT_ERROR_INVALID_PORT);
}

/* int sceAudioOutOutput(port, const void *buf): blocks until the port can take another grain */
HLE(02db3f5f, sceAudioOutOutput) {
    Port *p = port(A(0));
    if (!p) { RET(SCE_AUDIO_OUT_ERROR_INVALID_PORT); return; }
    uint32_t bytes = (uint32_t)p->len * p->ch * 2;
    uint64_t grain_us = (uint64_t)p->len * 1000000u / (uint64_t)p->freq;
    if (p->st) {
        uint64_t t0 = rt_time_us();
        while (SDL_GetAudioStreamQueued(p->st) > p->limit) {
            if (rt_time_us() - t0 > 250000) break;   /* device stalled: don't hang the game */
            usleep((useconds_t)(grain_us / 4));
        }
        if (A(1)) SDL_PutAudioStreamData(p->st, g_mem + A(1), (int)bytes);
        else {
            static uint8_t zero[65536 * 4];
            SDL_PutAudioStreamData(p->st, zero, (int)bytes);
        }
    } else {
        uint64_t now = rt_time_us();
        if (p->due_us + 100000 < now) p->due_us = now;
        p->due_us += grain_us;
        uint64_t lead = grain_us * (AUDIO_QUEUE - 1);
        if (p->due_us > now + lead) usleep((useconds_t)(p->due_us - lead - now));
    }
    if (wav && p->type == 0 && p->ch == 2 && p->freq == 48000 && A(1)) {
        pthread_mutex_lock(&au_m);
        wav_write(g_mem + A(1), bytes);
        pthread_mutex_unlock(&au_m);
    }
    RET(0);
}

/* int sceAudioOutSetVolume(port, flag (1 L, 2 R), int vol[2]) — 0..32768 */
HLE(64167f11, sceAudioOutSetVolume) {
    Port *p = port(A(0));
    if (!p) { RET(SCE_AUDIO_OUT_ERROR_INVALID_PORT); return; }
    if (A(2)) {
        int l = (int)ld32(A(2)), r = (int)ld32(A(2) + 4);
        int v = (A(1) & 1) && (A(1) & 2) ? (l + r) / 2 : (A(1) & 1) ? l : r;
        p->gain = v < 0 ? 0 : v > 32768 ? 1.f : v / 32768.f;
        if (p->st) SDL_SetAudioStreamGain(p->st, p->gain);
    }
    RET(0);
}
/* "adopt" = the port type may output now (BGM can be taken by the system music player); always yes */
HLE(12fb1767, sceAudioOutGetAdopt) { RET(1); }

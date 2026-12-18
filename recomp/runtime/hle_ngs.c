/* HLE: SceNgs (the Vita's voice/buss audio graph), enough for CRI ADX2's NGS server (Cri_NgsAudioServer).
 *
 * How CRI uses it (RESEARCH.md §17):
 *   - criNcvVita_Initialize (0x819D7324) sizes its work area with sceNgsSystemGetRequiredMemorySize /
 *     sceNgsRackGetRequiredMemorySize (on a scratch system that it releases), then builds the real graph
 *     (0x819D6A58): N "template1" player voices, M ATRAC9 voices, 8 mixer busses and 1 master buss.
 *     It fails with "not enough work size" if the two size computations disagree, so sizes here are
 *     deterministic functions of the descriptions.
 *   - Its server thread (0x819F7E20) loops: sceNgsSystemUpdate → sceNgsVoiceGetStateData(master, module 1)
 *     = `granularity` interleaved s16 stereo frames → sceAudioOutOutput (which blocks and paces the loop).
 *   - Player voices stream by double buffering: buffer i has next_buffer_index = 1-i and loop_count 0; the
 *     player module callback (SWAPPED_BUFFER) tells CRI to refill the buffer that just finished.
 *
 * Model (after Vita3K's ngs/, GPLv2, used as a reference for structure layouts and semantics):
 *   - Every handle is a guest address inside memory the game provides (system memspace, rack buffer);
 *     the first two words there hold a magic and the index of the host-side object.
 *   - Voice processing order is a topological order of the patch graph, recomputed each update.
 *   - Player modules decode PCM s16 (mono/stereo), ATRAC9 modules decode with LibAtrac9 (third_party/libatrac9);
 *     both resample linearly to the system rate. HE-ADPCM is decoded (HEVAG), and ATRAC9
 *     discard-start/end offsets (encoder delay trimming) are ignored. Effects (EQ, envelope, distortion, reverb...) are bypassed. Patches mix
 *     with their 2×2 volume matrix; busses pass their input through; the master converts to s16.
 *   - Module callbacks run on the thread calling sceNgsSystemUpdate, with the NGS lock released.
 */
#include "hevag_coefs.h"
#include "hle.h"
#include "libatrac9.h"
#include <math.h>
#include <string.h>

#define NGS_OK                    0
#define NGS_ERROR                 0x804A0001u
#define NGS_ERROR_INVALID_ARG     0x804A0002u
#define NGS_ERROR_INVALID_HANDLE  0x804A000Cu
#define NGS_ERROR_INVALID_STATE   0x804A0010u
#define NGS_ERROR_PATCH_NOT_AVAIL 0x804A000Eu

enum { MAG_SYS = 0x5359534E, MAG_RACK = 0x4B52534E, MAG_VOICE = 0x4F56534E, MAG_PATCH = 0x4150534E };

/* voice definition types (Vita3K BussType) */
enum { B_MASTER, B_COMPRESSOR, B_SC_COMPRESSOR, B_DELAY, B_DISTORTION, B_ENVELOPE, B_EQ, B_MIXER, B_PAUSER,
       B_PITCHSHIFT, B_REVERB, B_SAS, B_SIMPLE, B_ATRAC9, B_SIMPLE_ATRAC9, B_SCREAM, B_SCREAM_ATRAC9,
       B_NORMAL_PLAYER, B_MAX };

/* module kinds and their parameter-buffer sizes */
enum { M_NONE, M_PLAYER, M_AT9, M_INMIX, M_OUTPUT, M_MIXER, M_EQ, M_GENERIC };
static const uint32_t mod_param_size[] = { 0, 0x54, 0x60, 0, 0, 0x18, 0x48, 0x40 };

#define MAXMOD 10
typedef struct { int n; uint8_t kind[MAXMOD]; int outputs; } VDef;
static void vdef_of(int type, VDef *d) {
    static const uint8_t player10[] = { M_PLAYER, M_GENERIC, M_MIXER, M_EQ, M_GENERIC, M_GENERIC, M_EQ, M_EQ, M_EQ, M_EQ };
    memset(d, 0, sizeof *d);
    d->outputs = 1;
    switch (type) {
    case B_MASTER: d->n = 2; d->kind[0] = M_INMIX; d->kind[1] = M_OUTPUT; break;
    case B_MIXER:  d->n = 1; d->kind[0] = M_INMIX; break;
    case B_SC_COMPRESSOR: d->n = 3; d->kind[0] = d->kind[1] = M_INMIX; d->kind[2] = M_GENERIC; break;
    case B_NORMAL_PLAYER: case B_ATRAC9:
        d->n = 10; memcpy(d->kind, player10, 10); d->outputs = 4;
        if (type == B_ATRAC9) d->kind[0] = M_AT9;
        break;
    case B_SIMPLE: case B_SIMPLE_ATRAC9: case B_SCREAM: case B_SCREAM_ATRAC9:
        d->n = 6; d->kind[0] = (type == B_SIMPLE || type == B_SCREAM) ? M_PLAYER : M_AT9;
        for (int i = 1; i < 6; i++) d->kind[i] = M_GENERIC;
        d->outputs = 2;
        break;
    case B_SAS: d->n = 2; d->kind[0] = M_PLAYER; d->kind[1] = M_GENERIC; break;
    default:       d->n = 2; d->kind[0] = M_INMIX; d->kind[1] = M_GENERIC; break;   /* effect busses */
    }
}
static uint32_t vdef_param_bytes(const VDef *d) {
    uint32_t s = 0;
    for (int i = 0; i < d->n; i++) s += (mod_param_size[d->kind[i]] + 15) & ~15u;
    return s;
}

/* ------------------------------------------------------------------ objects */
struct Voice;
typedef struct Patch {
    uint32_t handle;
    int active, out, sub, dest_in;
    struct Voice *src, *dest;
    float m[2][2];
} Patch;

typedef struct {
    uint8_t  kind;
    uint32_t param_addr, param_size;
    uint8_t  snap[0x60];                 /* params as they were at LockParams; used while locked */
    int      locked, bypass;
    uint32_t cb, cb_user;
} Module;

typedef struct {                         /* SceNgsPlayerStates (guest-visible) */
    int32_t pos, buf, gen_since_key_on, bytes_since_key_on, gen_total, bytes_total;
} PlayerState;

enum { VS_AVAILABLE, VS_ACTIVE, VS_FINALIZING };
typedef struct Voice {
    uint32_t handle;
    struct Rack *rack;
    int index, state, paused, keyed_off;
    uint32_t frames;                     /* updates processed */
    Module mod[MAXMOD];
    PlayerState ps;
    int loopcnt;
    double phase;                        /* resampler position between f0 and f1 */
    float f0[2], f1[2];
    int primed, ended;
    float *src; int src_n, src_i;        /* decoded source frames (stereo float) waiting for the resampler */
    int32_t hist[2][4];                  /* HE-ADPCM predictor history per channel (newest first) */
    void *at9; uint32_t at9_cfg;         /* LibAtrac9 handle and the config it was set up with */
    Atrac9CodecInfo at9i;
    uint8_t *stage; int stage_n;         /* the ATRAC9 superframe being gathered (may straddle buffers) */
    short *at9pcm;
    Patch *patches;                      /* [outputs * patches_per_output] */
    float *in, *out;                     /* granularity stereo frames each */
    int16_t *master;                     /* master output module state */
    int mark;                            /* topological sort */
} Voice;

typedef struct Rack {
    uint32_t handle;
    struct System *sys;
    int type, nvoices, channels, ppo;
    VDef def;
    Voice *v;
    int released;
} Rack;

typedef struct System {
    uint32_t handle;
    int granularity, rate, released;
    Rack **racks; int nracks, cap;
} System;

static pthread_mutex_t ngs_m;
static pthread_once_t ngs_once = PTHREAD_ONCE_INIT;
static void ngs_init_lock(void) {
    pthread_mutexattr_t a; pthread_mutexattr_init(&a);
    pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&ngs_m, &a);
}
static void lock(void) { pthread_once(&ngs_once, ngs_init_lock); pthread_mutex_lock(&ngs_m); }
static void unlock(void) { pthread_mutex_unlock(&ngs_m); }

/* host objects by index; the guest handle holds {magic, index} */
static void **objs; static uint32_t nobjs, capobjs;
static uint32_t obj_register(uint32_t handle, uint32_t magic, void *p) {
    if (nobjs == capobjs) { capobjs = capobjs ? capobjs * 2 : 1024; objs = realloc(objs, capobjs * sizeof *objs); }
    objs[nobjs] = p;
    st32(handle, magic); st32(handle + 4, nobjs);
    return nobjs++;
}
static void *obj_get(uint32_t handle, uint32_t magic) {
    if (!handle || ld32(handle) != magic) return 0;
    uint32_t i = ld32(handle + 4);
    return i < nobjs ? objs[i] : 0;
}
#define SYSTEM(h) ((System *)obj_get((h), MAG_SYS))
#define RACK(h)   ((Rack *)obj_get((h), MAG_RACK))
#define VOICE(h)  ((Voice *)obj_get((h), MAG_VOICE))
#define PATCH(h)  ((Patch *)obj_get((h), MAG_PATCH))

/* ------------------------------------------------------------------ voice definitions */
static uint32_t g_defs;                  /* guest array of B_MAX × {type, output_count} */
static uint32_t voice_def(int type) {
    lock();
    if (!g_defs) {
        g_defs = gmem_alloc(B_MAX * 8, 16, "SceNgs voice definitions", 0);
        for (int i = 0; i < B_MAX; i++) { VDef d; vdef_of(i, &d); st32(g_defs + 8 * i, i); st32(g_defs + 8 * i + 4, d.outputs); }
    }
    unlock();
    return g_defs + 8 * type;
}
static int def_type(uint32_t def) {
    if (!g_defs || def < g_defs || def >= g_defs + 8 * B_MAX) return -1;
    return (int)ld32(def);
}
HLE(79a121d1, sceNgsVoiceDefGetMasterBuss)       { RET(voice_def(B_MASTER)); }
HLE(e0ac8776, sceNgsVoiceDefGetMixerBuss)        { RET(voice_def(B_MIXER)); }
HLE(0e0acb68, sceNgsVoiceDefGetCompressorBuss)   { RET(voice_def(B_COMPRESSOR)); }
HLE(4d705e3e, sceNgsVoiceDefGetDelayBuss)        { RET(voice_def(B_DELAY)); }
HLE(aad90deb, sceNgsVoiceDefGetDistortionBuss)   { RET(voice_def(B_DISTORTION)); }
HLE(f964120e, sceNgsVoiceDefGetEqBuss)           { RET(voice_def(B_EQ)); }
HLE(fbe515d4, sceNgsVoiceDefGetPitchShiftBuss)   { RET(voice_def(B_PITCHSHIFT)); }
HLE(9dcf50f5, sceNgsVoiceDefGetReverbBuss)       { RET(voice_def(B_REVERB)); }
HLE(14ef65a0, sceNgsVoiceDefGetAtrac9Voice)      { RET(voice_def(B_ATRAC9)); }
HLE(e9b572b7, sceNgsVoiceDefGetTemplate1)        { RET(voice_def(B_NORMAL_PLAYER)); }

/* ------------------------------------------------------------------ system */
#define SYS_SIZE 0x100
/* SceNgsSystemInitParams: {maxRacks, maxVoices, granularity, sampleRate, maxModules} */
HLE(6ce8b36f, sceNgsSystemGetRequiredMemorySize) {
    if (!A(0) || !A(1)) { RET(NGS_ERROR_INVALID_ARG); return; }
    st32(A(1), SYS_SIZE);
    RET(NGS_OK);
}
/* (void *mem, size, const SceNgsSystemInitParams *, SceNgsHSystem *out) */
HLE(ed14cf4a, sceNgsSystemInit) {
    uint32_t mem = A(0), size = A(1), p = A(2), out = A(3);
    if (!mem || size < SYS_SIZE || !p || !out) { RET(NGS_ERROR_INVALID_ARG); return; }
    System *s = calloc(1, sizeof *s);
    s->handle = mem;
    s->granularity = (int)ld32(p + 8);
    s->rate = (int)ld32(p + 12);
    if (s->granularity <= 0 || s->granularity > 4096) s->granularity = 512;
    if (s->rate <= 0) s->rate = 48000;
    lock(); obj_register(mem, MAG_SYS, s); unlock();
    st32(out, mem);
    TRACE("sceNgsSystemInit(mem=%08x size=%#x racks=%d voices=%d granularity=%d rate=%d) -> %08x",
          mem, size, ld32(p), ld32(p + 4), s->granularity, s->rate, mem);
    RET(NGS_OK);
}
static void rack_free(Rack *r);
HLE(4a25bebc, sceNgsSystemRelease) {
    lock();
    System *s = SYSTEM(A(0));
    if (!s) { unlock(); RET(NGS_ERROR_INVALID_HANDLE); return; }
    for (int i = 0; i < s->nracks; i++) if (!s->racks[i]->released) rack_free(s->racks[i]);
    s->released = 1;
    st32(s->handle, 0);                              /* invalidate; the host object is leaked on purpose */
    unlock();
    RET(NGS_OK);
}

/* ------------------------------------------------------------------ racks and voices
 * Rack memory: header 0x40, then per voice: header 0x20, params (16-aligned per module), patch slots
 * (outputs × patchesPerOutput × 0x10). */
#define RACK_HDR 0x40
#define VOICE_HDR 0x20
#define PATCH_SLOT 0x10
static uint32_t voice_bytes(const VDef *d, int ppo) {
    return VOICE_HDR + vdef_param_bytes(d) + (uint32_t)(d->outputs * ppo) * PATCH_SLOT;
}
/* SceNgsRackDescription: {const SceNgsVoiceDefinition *def; nVoices; nChannelsPerVoice; nMaxPatchesPerInput;
 *                         nPatchesPerOutput; void *userReleaseData} */
static int rack_desc(uint32_t d, int *type, int *nv, int *ch, int *ppo) {
    if (!d) return 0;
    *type = def_type(ld32(d));
    *nv = (int)ld32(d + 4); *ch = (int)ld32(d + 8); *ppo = (int)ld32(d + 16);
    return *type >= 0 && *nv > 0 && *ch >= 0 && *ch <= 2 && *ppo >= 0;
}
HLE(477318c0, sceNgsRackGetRequiredMemorySize) {
    int type, nv, ch, ppo;
    if (!A(2) || !rack_desc(A(1), &type, &nv, &ch, &ppo)) { RET(NGS_ERROR_INVALID_ARG); return; }
    VDef d; vdef_of(type, &d);
    st32(A(2), RACK_HDR + (uint32_t)nv * voice_bytes(&d, ppo));
    RET(NGS_OK);
}
/* (SceNgsHSystem, const SceNgsBufferInfo *{data, size}, const SceNgsRackDescription *, SceNgsHRack *out) */
HLE(0a92e4ec, sceNgsRackInit) {
    int type, nv, ch, ppo;
    lock();
    System *s = SYSTEM(A(0));
    if (!s) { unlock(); RET(NGS_ERROR_INVALID_HANDLE); return; }
    if (!A(1) || !A(3) || !rack_desc(A(2), &type, &nv, &ch, &ppo)) { unlock(); RET(NGS_ERROR_INVALID_ARG); return; }
    uint32_t mem = ld32(A(1)), size = ld32(A(1) + 4);
    Rack *r = calloc(1, sizeof *r);
    vdef_of(type, &r->def);
    uint32_t need = RACK_HDR + (uint32_t)nv * voice_bytes(&r->def, ppo);
    if (!mem || size < need) { free(r); unlock(); RET(NGS_ERROR_INVALID_ARG); return; }
    memset(g_mem + mem, 0, need);
    r->handle = mem; r->sys = s; r->type = type; r->nvoices = nv; r->channels = ch ? ch : 2; r->ppo = ppo;
    r->v = calloc(nv, sizeof *r->v);
    uint32_t a = mem + RACK_HDR;
    int g = s->granularity;
    for (int i = 0; i < nv; i++) {
        Voice *v = &r->v[i];
        v->handle = a; v->rack = r; v->index = i; v->state = VS_AVAILABLE;
        obj_register(a, MAG_VOICE, v);
        uint32_t p = a + VOICE_HDR;
        for (int m = 0; m < r->def.n; m++) {
            v->mod[m].kind = r->def.kind[m];
            v->mod[m].param_size = mod_param_size[r->def.kind[m]];
            v->mod[m].param_addr = v->mod[m].param_size ? p : 0;
            p += (v->mod[m].param_size + 15) & ~15u;
        }
        int np = r->def.outputs * ppo;
        v->patches = calloc(np ? np : 1, sizeof *v->patches);
        for (int k = 0; k < np; k++) {
            v->patches[k].handle = p + (uint32_t)k * PATCH_SLOT;
            obj_register(v->patches[k].handle, MAG_PATCH, &v->patches[k]);
        }
        v->in = calloc((size_t)g * 2, sizeof(float));
        v->out = calloc((size_t)g * 2, sizeof(float));
        if (type == B_MASTER) v->master = calloc((size_t)g * 2, sizeof(int16_t));
        a += voice_bytes(&r->def, ppo);
    }
    if (s->nracks == s->cap) { s->cap = s->cap ? s->cap * 2 : 16; s->racks = realloc(s->racks, s->cap * sizeof *s->racks); }
    s->racks[s->nracks++] = r;
    obj_register(mem, MAG_RACK, r);
    unlock();
    st32(A(3), mem);
    TRACE("sceNgsRackInit(type %d, %d voices, %d ch, %d patches/output) -> %08x", type, nv, ch, ppo, mem);
    RET(NGS_OK);
}
static void rack_free(Rack *r) {
    System *s = r->sys;
    /* detach patches from other racks that point into this one */
    for (int i = 0; i < s->nracks; i++) {
        Rack *o = s->racks[i];
        if (o->released) continue;
        for (int k = 0; k < o->nvoices; k++)
            for (int p = 0; p < o->def.outputs * o->ppo; p++)
                if (o->v[k].patches[p].active && o->v[k].patches[p].dest && o->v[k].patches[p].dest->rack == r)
                    o->v[k].patches[p].active = 0;
    }
    for (int k = 0; k < r->nvoices; k++) { r->v[k].state = VS_AVAILABLE; st32(r->v[k].handle, 0); }
    st32(r->handle, 0);
    r->released = 1;
}
/* (SceNgsHRack, SceNgsRackReleaseCallbackFunc): released at once (never during an update, see SystemUpdate) */
HLE(dd5ca10b, sceNgsRackRelease) {
    lock();
    Rack *r = RACK(A(0));
    if (!r) { unlock(); RET(NGS_ERROR_INVALID_HANDLE); return; }
    rack_free(r);
    unlock();
    RET(NGS_OK);
}
HLE(fe1a98e9, sceNgsRackGetVoiceHandle) {
    lock();
    Rack *r = RACK(A(0));
    if (!r || !A(2) || A(1) >= (uint32_t)r->nvoices) { unlock(); RET(NGS_ERROR_INVALID_ARG); return; }
    st32(A(2), r->v[A(1)].handle);
    unlock();
    RET(NGS_OK);
}

/* ------------------------------------------------------------------ module parameters */
static uint8_t *mod_params(Module *m) { return m->locked ? m->snap : (m->param_addr ? g_mem + m->param_addr : 0); }
/* (voice, module, paramsInterfaceId, SceNgsBufferInfo *out) */
HLE(ab6bef8f, sceNgsVoiceLockParams) {
    lock();
    Voice *v = VOICE(A(0));
    uint32_t mi = A(1);
    if (!v || mi >= (uint32_t)v->rack->def.n || !A(3)) { unlock(); RET(NGS_ERROR_INVALID_ARG); return; }
    Module *m = &v->mod[mi];
    if (m->locked || !m->param_addr) { unlock(); RET(NGS_ERROR); return; }
    memcpy(m->snap, g_mem + m->param_addr, m->param_size);
    m->locked = 1;
    st32(m->param_addr, A(2));                       /* descriptor id */
    st32(A(3), m->param_addr); st32(A(3) + 4, m->param_size);
    unlock();
    RET(NGS_OK);
}
HLE(3d46d8a7, sceNgsVoiceUnlockParams) {
    lock();
    Voice *v = VOICE(A(0));
    uint32_t mi = A(1);
    if (!v || mi >= (uint32_t)v->rack->def.n) { unlock(); RET(NGS_ERROR_INVALID_ARG); return; }
    Module *m = &v->mod[mi];
    int was = m->locked;
    m->locked = 0;
    if (m->kind == M_PLAYER) {                       /* sanitise the rate like the firmware's range check */
        float *f = (float *)(g_mem + m->param_addr + 0x38);
        if (!(f[0] >= 0 && f[0] <= 192000.f)) f[0] = 48000.f;
        if (!(f[1] >= 0 && f[1] <= 10.f)) f[1] = 1.f;
    }
    unlock();
    RET(was ? NGS_OK : NGS_ERROR);
}
/* (voice, module, char *message): no out-of-range parameters are ever reported */
HLE(4cbe08f3, sceNgsVoiceGetParamsOutOfRange) { if (A(2)) g_mem[A(2)] = 0; RET(NGS_OK); }
HLE(9ab87e71, sceNgsVoiceBypassModule) {
    lock();
    Voice *v = VOICE(A(0));
    if (!v || A(1) >= (uint32_t)v->rack->def.n) { unlock(); RET(NGS_ERROR_INVALID_ARG); return; }
    v->mod[A(1)].bypass = A(2) != 0;
    unlock();
    RET(NGS_OK);
}
/* (voice, module, SceNgsModuleCallbackFunc, void *userData) */
HLE(24e909a8, sceNgsVoiceSetModuleCallback) {
    lock();
    Voice *v = VOICE(A(0));
    if (!v || A(1) >= (uint32_t)v->rack->def.n) { unlock(); RET(NGS_ERROR_INVALID_ARG); return; }
    v->mod[A(1)].cb = A(2); v->mod[A(1)].cb_user = A(3);
    unlock();
    RET(NGS_OK);
}

/* ------------------------------------------------------------------ voice state */
static void player_reset(Voice *v) {
    Module *m = &v->mod[0];
    uint8_t *p = mod_params(m);
    memset(&v->ps, 0, sizeof v->ps);
    if (p && m->kind == M_PLAYER) { v->ps.buf = (int8_t)p[0x51]; memcpy(&v->ps.pos, p + 0x48, 4); }  /* startBuffer, startBytes */
    if (v->ps.pos < 0) v->ps.pos = 0;
    v->loopcnt = 0; v->phase = 0; v->primed = 0; v->ended = 0;
    v->src_n = v->src_i = 0; v->stage_n = 0;
    memset(v->hist, 0, sizeof v->hist);
    v->at9_cfg = 0xFFFFFFFFu;                            /* re-init the ATRAC9 decoder (clears its overlap) */
    memset(v->f0, 0, sizeof v->f0); memset(v->f1, 0, sizeof v->f1);
}
HLE(fa0a0f34, sceNgsVoicePlay) {
    lock();
    Voice *v = VOICE(A(0));
    if (!v) { unlock(); RET(NGS_ERROR_INVALID_ARG); return; }
    if (v->state != VS_AVAILABLE) { unlock(); RET(NGS_ERROR); return; }
    v->state = VS_ACTIVE; v->keyed_off = 0;
    if (v->mod[0].kind == M_PLAYER || v->mod[0].kind == M_AT9) player_reset(v);
    unlock();
    RET(NGS_OK);
}
HLE(bb13373d, sceNgsVoiceKeyOff) {
    lock();
    Voice *v = VOICE(A(0));
    if (!v) { unlock(); RET(NGS_ERROR_INVALID_ARG); return; }
    if (v->state == VS_ACTIVE) { v->state = VS_FINALIZING; v->keyed_off = 1; }   /* ends at the next update */
    unlock();
    RET(NGS_OK);
}
HLE(0e291aad, sceNgsVoiceKill) {
    lock();
    Voice *v = VOICE(A(0));
    if (!v) { unlock(); RET(NGS_ERROR_INVALID_ARG); return; }
    v->state = VS_AVAILABLE; v->keyed_off = 0; v->paused = 0;
    unlock();
    RET(NGS_OK);
}
HLE(d7786e99, sceNgsVoicePause) {
    lock();
    Voice *v = VOICE(A(0));
    uint32_t r = !v ? NGS_ERROR_INVALID_ARG : v->paused ? NGS_ERROR_INVALID_STATE : NGS_OK;
    if (v) v->paused = 1;
    unlock();
    RET(r);
}
HLE(54cfb981, sceNgsVoiceResume) {
    lock();
    Voice *v = VOICE(A(0));
    if (v) v->paused = 0;
    unlock();
    RET(v ? NGS_OK : NGS_ERROR_INVALID_ARG);
}
/* SceNgsVoiceInfo: {state flags, numModules, numInputs, numOutputs, numPatchesPerOutput, updatePassed} */
HLE(5551410d, sceNgsVoiceGetInfo) {
    lock();
    Voice *v = VOICE(A(0));
    if (!v || !A(1)) { unlock(); RET(NGS_ERROR_INVALID_ARG); return; }
    uint32_t st = v->state == VS_ACTIVE ? 1 : v->state == VS_FINALIZING ? 4 : 0;
    if (v->paused) st |= 1u << 5;
    if (v->keyed_off) st |= 1u << 6;
    uint32_t p = A(1);
    st32(p, st); st32(p + 4, v->rack->def.n); st32(p + 8, 1); st32(p + 12, v->rack->def.outputs);
    st32(p + 16, v->rack->ppo); st32(p + 20, v->frames);
    unlock();
    RET(NGS_OK);
}
/* (voice, module, void *mem, size) */
HLE(c9b8c0b4, sceNgsVoiceGetStateData) {
    lock();
    Voice *v = VOICE(A(0));
    uint32_t mi = A(1), dst = A(2), n = A(3);
    if (!v || mi >= (uint32_t)v->rack->def.n) { unlock(); RET(NGS_ERROR_INVALID_ARG); return; }
    if (dst) {
        memset(g_mem + dst, 0, n);
        Module *m = &v->mod[mi];
        if (m->kind == M_OUTPUT && v->master) {
            uint32_t sz = (uint32_t)v->rack->sys->granularity * 4;
            memcpy(g_mem + dst, v->master, n < sz ? n : sz);
        } else if (m->kind == M_PLAYER || m->kind == M_AT9) {
            memcpy(g_mem + dst, &v->ps, n < sizeof v->ps ? n : sizeof v->ps);
        }
    }
    unlock();
    RET(NGS_OK);
}

/* ------------------------------------------------------------------ patches */
/* SceNgsPatchSetupInfo: {hVoiceSource, nSourceOutputIndex, nSourceOutputSubIndex, hVoiceDestination, nTargetInputIndex} */
HLE(d668b49c, sceNgsPatchCreateRouting) {
    lock();
    uint32_t info = A(0);
    Voice *src = info ? VOICE(ld32(info)) : 0, *dst = info ? VOICE(ld32(info + 12)) : 0;
    if (!src || !dst || !A(1)) { unlock(); RET(NGS_ERROR_INVALID_ARG); return; }
    int out = (int)ld32(info + 4), sub = (int)ld32(info + 8), ppo = src->rack->ppo;
    if (out < 0 || out >= src->rack->def.outputs || sub >= ppo) { unlock(); RET(NGS_ERROR_INVALID_ARG); return; }
    if (sub < 0)
        for (int i = 0; i < ppo; i++) if (!src->patches[out * ppo + i].active) { sub = i; break; }
    if (sub < 0) { unlock(); RET(NGS_ERROR_PATCH_NOT_AVAIL); return; }
    Patch *p = &src->patches[out * ppo + sub];
    p->active = 1; p->out = out; p->sub = sub; p->src = src; p->dest = dst; p->dest_in = (int)ld32(info + 16);
    memset(p->m, 0, sizeof p->m);
    unlock();
    st32(A(1), p->handle);
    RET(NGS_OK);
}
HLE(d0c9ae5a, sceNgsPatchRemoveRouting) {
    lock();
    Patch *p = PATCH(A(0));
    if (!p || !p->active) { unlock(); RET(NGS_ERROR_INVALID_ARG); return; }
    p->active = 0;
    unlock();
    RET(NGS_OK);
}
/* (patch, SceNgsPatchAudioPropInfo *{outCh, inCh, float m[2][2]}, SceNgsPatchDeliveryInfo *{src, out, sub, dest, in}) */
HLE(98703dbc, sceNgsPatchGetInfo) {
    lock();
    Patch *p = PATCH(A(0));
    if (!p || !p->active) { unlock(); RET(NGS_ERROR_INVALID_ARG); return; }
    if (A(1)) {
        st32(A(1), p->src->rack->channels); st32(A(1) + 4, p->dest->rack->channels);
        memcpy(g_mem + A(1) + 8, p->m, sizeof p->m);
    }
    if (A(2)) {
        st32(A(2), p->src->handle); st32(A(2) + 4, p->out); st32(A(2) + 8, p->sub);
        st32(A(2) + 12, p->dest->handle); st32(A(2) + 16, p->dest_in);
    }
    unlock();
    RET(NGS_OK);
}
/* (patch, const SceNgsVolumeMatrix *{float m[2][2]}) */
HLE(a0f5402d, sceNgsVoicePatchSetVolumesMatrix) {
    lock();
    Patch *p = PATCH(A(0));
    if (!p || !p->active || !A(1)) { unlock(); RET(NGS_ERROR_INVALID_ARG); return; }
    memcpy(p->m, g_mem + A(1), sizeof p->m);
    unlock();
    RET(NGS_OK);
}

/* ------------------------------------------------------------------ processing */
enum { CB_END_OF_DATA = 0, CB_SWAPPED_BUFFER = 1, CB_LOOPED_BUFFER = 2 };
/* SceNgsCallbackInfo: {hVoice, hRack, uModuleID, nCallbackData, nCallbackData2, pCallbackPtr, pUserData} */
static void module_callback(Cpu *c, Voice *v, int mi, uint32_t r1, uint32_t r2, uint32_t ptr) {
    Module *m = &v->mod[mi];
    if (!m->cb) return;
    static const uint32_t ids[] = { 0, 0x5CE6, 0x5CAA, 0x5CE0, 0, 0x5CE9, 0x5CEC, 0 };
    uint32_t sp0 = c->r[13], info = (sp0 - 0x40) & ~7u;
    st32(info, v->handle); st32(info + 4, v->rack->handle); st32(info + 8, ids[m->kind]);
    st32(info + 12, r1); st32(info + 16, r2); st32(info + 20, ptr); st32(info + 24, m->cb_user);
    c->r[13] = info;
    uint32_t cb = m->cb;
    unlock();                                        /* the callback calls back into NGS from this thread */
    rt_guest_call(c, cb, info, 0, 0, 0);
    lock();
    c->r[13] = sp0;
}

/* Player and ATRAC9 module parameters share the buffer-list shape:
 *   SceNgsPlayerParams (0x54): desc[8]; {u32 buffer; s32 bytes; s16 loopCount; s16 next}[4] @8; f32 freq @0x38;
 *     f32 scalar @0x3C; s32 leadIn @0x40; s32 limit @0x44; s32 startBytes @0x48; s8 channels @0x4C;
 *     s8 channelMap[2] @0x4D; s8 type @0x4F (0 PCM s16, 1 HE-ADPCM); s8 res @0x50; s8 startBuffer @0x51.
 *   SceNgsAT9Params (0x60): desc[8]; {u32 buffer; s32 bytes; s16 loopCount; s16 next; s16 discardStart;
 *     s16 discardEnd}[4] @8; f32 freq @0x48; f32 scalar @0x4C; s32 leadIn @0x50; s32 limit @0x54;
 *     s8 channels @0x58; s8 channelMap[2] @0x59; s8 res @0x5B; u32 configData @0x5C. */
typedef struct { uint32_t buf; int32_t bytes; int16_t loop, next, dstart, dend; } SBuf;
static int sbuf(const Voice *v, const uint8_t *p, int i, SBuf *b) {
    memset(b, 0, sizeof *b);
    if (i < 0 || i >= 4) return 0;
    int at9 = v->mod[0].kind == M_AT9;
    memcpy(b, p + 8 + (at9 ? 16 : 12) * i, at9 ? 16 : 12);
    return b->buf && b->bytes > 0;
}
/* Point (ps.buf, ps.pos) at `need` unread bytes of a valid buffer, moving through the buffer list and running the
 * module callbacks as buffers end, loop or swap. 0 when the data has ended. */
static int seek_data(Cpu *c, Voice *v, int need) {
    for (int guard = 0; guard < 64; guard++) {
        uint8_t *p = mod_params(&v->mod[0]);
        if (!p) return 0;
        SBuf b;
        if (!sbuf(v, p, v->ps.buf, &b)) {
            SBuf nb;
            if (v->ps.buf >= 0 && v->ps.buf < 4 && sbuf(v, p, b.next, &nb)) { v->ps.buf = b.next; v->ps.pos = 0; v->loopcnt = 0; continue; }
            return 0;
        }
        if (v->ps.pos + need <= b.bytes) return 1;
        v->ps.pos = 0;
        v->loopcnt++;
        if (b.loop != -1 && v->loopcnt > b.loop) {
            int prev = v->ps.buf;
            SBuf nb;
            v->ps.buf = b.next; v->loopcnt = 0;
            if (!sbuf(v, p, b.next, &nb)) { module_callback(c, v, 0, CB_END_OF_DATA, 0, 0); return 0; }
            module_callback(c, v, 0, CB_SWAPPED_BUFFER, (uint32_t)prev, nb.buf);
        } else {
            module_callback(c, v, 0, CB_LOOPED_BUFFER, (uint32_t)v->loopcnt, b.buf);
        }
        if (v->state == VS_AVAILABLE) return 0;          /* killed from the callback */
    }
    return 0;
}
static void src_reserve(Voice *v, int frames) {
    v->src = realloc(v->src, (size_t)frames * 2 * sizeof(float));
}
/* HE-ADPCM (HEVAG): 16-byte frames of 28 samples, one frame per channel in turn. Byte 0 = coef index low
 * nibble << 4 | shift; byte 1 = coef index high nibble << 4 | flag; then 14 bytes of nibbles, low first. Each
 * sample = (nibble << (20 - shift) + 4-tap prediction / 32) >> 8. The unclamped value feeds the history
 * (as in vgmstream/Vita3K); flag 7 frames are silent. */
static void hevag_frame(const uint8_t *f, int32_t h[4], float *o, int stride) {
    static const int8_t nib[16] = { 0, 1, 2, 3, 4, 5, 6, 7, -8, -7, -6, -5, -4, -3, -2, -1 };
    int coef = (f[0] >> 4) | (f[1] & 0xF0), shift = 20 - (f[0] & 0xF), flag = f[1] & 0xF;
    if (coef > 127) coef = 0;
    const int16_t *k = hevag_coefs[coef];
    for (int j = 0; j < 28; j++) {
        int32_t smp = 0;
        if (flag < 7) {
            uint8_t b = f[2 + j / 2];
            smp = nib[j & 1 ? b >> 4 : b & 0xF] * (1 << shift);
            smp += (h[0] * k[0] + h[1] * k[1] + h[2] * k[2] + h[3] * k[3]) >> 5;
            smp >>= 8;
        }
        int32_t cl = smp < -32768 ? -32768 : smp > 32767 ? 32767 : smp;
        o[stride * j] = cl * (1.f / 32768.f);
        h[3] = h[2]; h[2] = h[1]; h[1] = h[0]; h[0] = smp;
    }
}
/* PCM / HE-ADPCM: decode up to 256 frames into v->src. 0 when the data has ended. */
static int fill_pcm(Cpu *c, Voice *v) {
    enum { CHUNK = 256 };
    src_reserve(v, CHUNK + 28);
    int n = 0;
    while (n < CHUNK) {
        uint8_t *p = mod_params(&v->mod[0]);
        if (!p) break;
        int ch = (int8_t)p[0x4C] == 1 ? 1 : 2;
        if (p[0x4F] != 0) {                              /* HE-ADPCM: one 28-sample block per channel */
            int fb = 16 * ch;
            if (!seek_data(c, v, fb)) break;
            p = mod_params(&v->mod[0]);
            SBuf b; sbuf(v, p, v->ps.buf, &b);
            const uint8_t *f = g_mem + b.buf + (uint32_t)v->ps.pos;
            float *o = v->src + 2 * n;
            hevag_frame(f, v->hist[0], o, 2);
            if (ch == 2) hevag_frame(f + 16, v->hist[1], o + 1, 2);
            else for (int j = 0; j < 28; j++) o[2 * j + 1] = o[2 * j];
            n += 28;
            v->ps.pos += fb; v->ps.bytes_since_key_on += fb; v->ps.bytes_total += fb;
            continue;
        }
        int fb = 2 * ch;
        if (!seek_data(c, v, fb)) break;
        p = mod_params(&v->mod[0]);
        SBuf b; sbuf(v, p, v->ps.buf, &b);
        int k = (b.bytes - v->ps.pos) / fb;
        if (k > CHUNK - n) k = CHUNK - n;
        const int16_t *s = (const int16_t *)(g_mem + b.buf + (uint32_t)v->ps.pos);
        float *o = v->src + 2 * n;
        if (ch == 2) for (int j = 0; j < 2 * k; j++) o[j] = s[j] * (1.f / 32768.f);
        else for (int j = 0; j < k; j++) o[2 * j] = o[2 * j + 1] = s[j] * (1.f / 32768.f);
        n += k;
        v->ps.pos += k * fb; v->ps.bytes_since_key_on += k * fb; v->ps.bytes_total += k * fb;
    }
    v->src_n = n; v->src_i = 0;
    return n > 0;
}
/* ATRAC9: gather one superframe (it may span buffers) and decode it into v->src. 0 when the data has ended. */
static int fill_at9(Cpu *c, Voice *v) {
    uint8_t *p = mod_params(&v->mod[0]);
    if (!p) return 0;
    uint32_t cfg; memcpy(&cfg, p + 0x5C, 4);
    if (!v->at9 || cfg != v->at9_cfg) {
        if (v->at9) Atrac9ReleaseHandle(v->at9);
        v->at9 = Atrac9GetHandle();
        int err = Atrac9InitDecoder(v->at9, (unsigned char *)&cfg);
        if (err) {
            static int once; if (!once++) rt_log("SceNgs: ATRAC9 config %08x rejected (%d): silence", cfg, err);
            Atrac9ReleaseHandle(v->at9); v->at9 = 0; v->at9_cfg = 0xFFFFFFFFu;
            return 0;
        }
        Atrac9GetCodecInfo(v->at9, &v->at9i);
        v->at9_cfg = cfg;
        v->stage = realloc(v->stage, (size_t)v->at9i.superframeSize);
        v->at9pcm = realloc(v->at9pcm, (size_t)v->at9i.frameSamples * v->at9i.channels * sizeof(short));
        v->stage_n = 0;
    }
    int sf = v->at9i.superframeSize;
    while (v->stage_n < sf) {
        if (!seek_data(c, v, 1)) return 0;
        p = mod_params(&v->mod[0]);
        SBuf b; sbuf(v, p, v->ps.buf, &b);
        int take = b.bytes - v->ps.pos;
        if (take > sf - v->stage_n) take = sf - v->stage_n;
        memcpy(v->stage + v->stage_n, g_mem + b.buf + (uint32_t)v->ps.pos, (size_t)take);
        v->stage_n += take; v->ps.pos += take;
        v->ps.bytes_since_key_on += take; v->ps.bytes_total += take;
    }
    v->stage_n = 0;
    int nf = v->at9i.framesInSuperframe, fs = v->at9i.frameSamples, ch = v->at9i.channels;
    src_reserve(v, nf * fs);
    const uint8_t *in = v->stage;
    int n = 0;
    for (int f = 0; f < nf; f++) {
        int used = 0;
        float *o = v->src + 2 * n;
        if (Atrac9Decode(v->at9, in, v->at9pcm, &used)) {     /* decode error: silence the rest of the superframe */
            memset(o, 0, (size_t)(nf - f) * fs * 2 * sizeof(float));
            n += (nf - f) * fs;
            break;
        }
        in += used;
        const short *s = v->at9pcm;
        if (ch >= 2) for (int j = 0; j < fs; j++) { o[2 * j] = s[ch * j] * (1.f / 32768.f); o[2 * j + 1] = s[ch * j + 1] * (1.f / 32768.f); }
        else for (int j = 0; j < fs; j++) o[2 * j] = o[2 * j + 1] = s[j] * (1.f / 32768.f);
        n += fs;
    }
    v->src_n = n; v->src_i = 0;
    return n > 0;
}
static int fetch_frame(Cpu *c, Voice *v, float f[2]) {
    while (v->src_i >= v->src_n)
        if (!(v->mod[0].kind == M_AT9 ? fill_at9(c, v) : fill_pcm(c, v))) return 0;
    f[0] = v->src[2 * v->src_i]; f[1] = v->src[2 * v->src_i + 1];
    v->src_i++;
    return 1;
}
/* fills v->out with granularity frames, linearly resampled to the system rate; returns 1 when the voice finished */
static int player_process(Cpu *c, Voice *v, int g, int rate) {
    float *o = v->out;
    uint8_t *p = mod_params(&v->mod[0]);
    float freq = 48000.f, scal = 1.f;
    int fo = v->mod[0].kind == M_AT9 ? 0x48 : 0x38;
    if (p) { memcpy(&freq, p + fo, 4); memcpy(&scal, p + fo + 4, 4); }
    double step = (double)freq * scal / rate;
    if (!(step > 0) || step > 16) step = 1;
    if (!v->primed) { if (!fetch_frame(c, v, v->f1)) v->ended = 1; v->f0[0] = v->f0[1] = 0; v->phase = 1; v->primed = 1; }
    int k = 0;
    for (; k < g && !v->ended; k++) {
        while (v->phase >= 1.0) {
            v->f0[0] = v->f1[0]; v->f0[1] = v->f1[1];
            if (!fetch_frame(c, v, v->f1)) { v->ended = 1; break; }
            v->phase -= 1.0;
        }
        if (v->ended) break;
        float t = (float)v->phase;
        o[2 * k] = v->f0[0] + (v->f1[0] - v->f0[0]) * t;
        o[2 * k + 1] = v->f0[1] + (v->f1[1] - v->f0[1]) * t;
        v->phase += step;
    }
    for (; k < g; k++) o[2 * k] = o[2 * k + 1] = 0;
    v->ps.gen_since_key_on += g * 2; v->ps.gen_total += g * 2;
    return v->ended;
}

static int voice_live(Voice *v) { return !v->rack->released && v->state != VS_AVAILABLE && !(v->paused && v->state == VS_ACTIVE); }

/* topological order over live voices: a voice runs after every live voice patched into it */
static Voice **order; static int norder, caporder;
static void visit(System *s, Voice *v) {
    if (v->mark) return;
    v->mark = 1;
    for (int i = 0; i < s->nracks; i++) {
        Rack *r = s->racks[i];
        if (r->released) continue;
        for (int k = 0; k < r->nvoices; k++) {
            Voice *u = &r->v[k];
            if (!voice_live(u)) continue;
            for (int p = 0; p < r->def.outputs * r->ppo; p++)
                if (u->patches[p].active && u->patches[p].dest == v) { visit(s, u); break; }
        }
    }
    if (norder == caporder) { caporder = caporder ? caporder * 2 : 256; order = realloc(order, caporder * sizeof *order); }
    order[norder++] = v;
}

static void system_update(Cpu *c, System *s) {
    int g = s->granularity;
    norder = 0;
    for (int i = 0; i < s->nracks; i++) {
        Rack *r = s->racks[i];
        if (r->released) continue;
        for (int k = 0; k < r->nvoices; k++) { r->v[k].mark = 0; if (voice_live(&r->v[k])) memset(r->v[k].in, 0, (size_t)g * 2 * sizeof(float)); }
    }
    for (int i = 0; i < s->nracks; i++) {
        Rack *r = s->racks[i];
        if (r->released) continue;
        for (int k = 0; k < r->nvoices; k++) if (voice_live(&r->v[k])) visit(s, &r->v[k]);
    }
    for (int i = 0; i < norder; i++) {
        Voice *v = order[i];
        if (v->rack->released || !voice_live(v)) continue;
        int finished = 0;
        uint8_t k0 = v->mod[0].kind;
        if (v->state == VS_FINALIZING) {             /* keyed off: no release envelope yet, ends now */
            memset(v->out, 0, (size_t)g * 2 * sizeof(float));
            finished = 1;
        } else if (k0 == M_PLAYER || k0 == M_AT9) {
            finished = player_process(c, v, g, s->rate);
        } else {
            memcpy(v->out, v->in, (size_t)g * 2 * sizeof(float));
            if (v->master)
                for (int j = 0; j < g * 2; j++) {
                    float x = v->in[j] * 32768.f;
                    v->master[j] = (int16_t)(x > 32767.f ? 32767.f : x < -32768.f ? -32768.f : x);
                }
        }
        if (v->rack->released) continue;
        Rack *r = v->rack;
        for (int p = 0; p < r->def.outputs * r->ppo; p++) {
            Patch *pa = &v->patches[p];
            if (!pa->active || !pa->dest || pa->dest->rack->released || !voice_live(pa->dest)) continue;
            float m[2][2]; memcpy(m, pa->m, sizeof m);
            if (r->channels == 1) m[1][0] = m[1][1] = 0;
            if (pa->dest->rack->channels == 1) m[0][1] = m[1][1] = 0;
            float *d = pa->dest->in, *x = v->out;
            for (int j = 0; j < g; j++) {
                float l = d[2 * j] + x[2 * j] * m[0][0] + x[2 * j + 1] * m[1][0];
                float rr = d[2 * j + 1] + x[2 * j] * m[0][1] + x[2 * j + 1] * m[1][1];
                d[2 * j] = l > 1.f ? 1.f : l < -1.f ? -1.f : l;
                d[2 * j + 1] = rr > 1.f ? 1.f : rr < -1.f ? -1.f : rr;
            }
        }
        if (finished) { v->state = VS_AVAILABLE; v->keyed_off = 0; v->paused = 0; }
        v->frames++;
    }
}
HLE(684f080c, sceNgsSystemUpdate) {
    lock();
    System *s = SYSTEM(A(0));
    if (!s) { unlock(); RET(NGS_ERROR_INVALID_HANDLE); return; }
    system_update(c, s);
    unlock();
    RET(NGS_OK);
}

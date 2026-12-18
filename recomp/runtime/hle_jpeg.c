/* HLE: SceJpegUser (the MJPEG decoder library), on FFmpeg's mjpeg decoder.
 *
 * The only user is the game's JPEG texture loader (RESEARCH.md §36):
 *   sub_81aa02f0 / sub_81aa03f6 (texture creation, called from sub_81a526de, an indirect target)
 *     -> sub_81aad770  size probe:  InitMJpegWithParam, GetOutputInfo(fmt -1, mode 3), FinishMJpeg
 *     -> sub_81a9fee4 -> sub_81aad7ec  decode to a 32-bit texture:
 *          GetOutputInfo(mode 0, else mode 3, then with a 1/2, 1/4, 1/8 downscale bit if the requested
 *          size matches), DecodeMJpegYCbCr into a buffer of info.outputSize, then either
 *          - mode & 0xF == 3: sceJpegCsc (format 0 = R,G,B,A bytes) and a BGRA swizzle by the game, or
 *          - image 64..2032 x 64..1088 and decoded size == image size: one sceJpegMJpegCsc (format 4 = B,G,R,A)
 *            straight into the texture, row pitch = 4th argument, or
 *          - otherwise it cuts the planes into 64-aligned tiles (padding Y with 0, Cb/Cr with 0x80, plane
 *            offsets from info.pitch[0..1]) and runs sceJpegMJpegCsc per tile.
 *
 * Argument order is taken from the game's call sites and differs from vita-headers for the decode call:
 *   sceJpegGetOutputInfo(jpeg, size, outputFormat (-1 = no CSC), decodeMode, SceJpegOutputInfo *)
 *   sceJpegDecodeMJpegYCbCr(jpeg, size, yuv, yuvSize, decodeMode, coefBuffer, coefSize) -> (w << 16) | h
 *   sceJpegCsc / sceJpegMJpegCsc(rgba, yuv, (w << 16) | h, rgbaPitchInPixels, format, sampling)
 * SceJpegOutputInfo (0x34): colorSpace (low 16 bits = luma sampling (H << 8) | V), u16 width, u16 height,
 * outputSize, tempBufferSize, coefBufferSize, pitch[4] {x, y}.
 *
 * Decoded output here is planar and unpadded: Y (w x h), then Cb and Cr (ceil(w/H) x ceil(h/V) each).
 * Grayscale is reported as 4:4:4 with neutral chroma. Downscale modes use the decoder's lowres.
 * Colour conversion is full-range BT.601 (JFIF), alpha 0xFF. Error codes are approximate (the game tests < 0).
 * GetOutputInfo decodes the image too (the loader calls it at most 3 times per texture; textures are rare).
 */
#include "hle.h"
#include <string.h>
#include <libavcodec/avcodec.h>
#include <libavutil/pixdesc.h>

#define SCE_JPEG_ERROR_INVALID_POINTER  0x80650003u
#define SCE_JPEG_ERROR_UNSUPPORT_IMAGE  0x80650020u
#define SCE_JPEG_ERROR_INSUFFICIENT_BUFFER 0x80650024u
#define CS_YCBCR 0x00020000u        /* colorSpace high half: approximate; the game only reads the low 16 bits */

typedef struct { AVFrame *f; uint32_t w, h, cw, ch, hs, vs; int gray; } Dec;

static int lowres_of(uint32_t mode) { return mode & 0x40 ? 3 : mode & 0x20 ? 2 : mode & 0x10 ? 1 : 0; }

/* decode the JPEG at guest [jpeg, jpeg + size); 0 on success */
static int jpeg_decode(uint32_t jpeg, uint32_t size, uint32_t mode, Dec *d) {
    memset(d, 0, sizeof *d);
    if (!jpeg || size < 4 || size > (64u << 20)) return -1;
    const AVCodec *cd = avcodec_find_decoder(AV_CODEC_ID_MJPEG);
    AVCodecContext *cx = cd ? avcodec_alloc_context3(cd) : 0;
    AVPacket *pk = av_packet_alloc();
    int rc = -1;
    if (!cx || !pk || av_new_packet(pk, (int)size) < 0) goto out;
    memcpy(pk->data, PTR(jpeg), size);
    cx->lowres = lowres_of(mode);
    cx->thread_count = 1;
    if (avcodec_open2(cx, cd, 0) < 0) goto out;
    d->f = av_frame_alloc();
    if (avcodec_send_packet(cx, pk) < 0 || avcodec_send_packet(cx, 0) < 0 || avcodec_receive_frame(cx, d->f) < 0) goto out;
    const AVPixFmtDescriptor *pd = av_pix_fmt_desc_get(d->f->format);
    if (!pd || (pd->flags & (AV_PIX_FMT_FLAG_RGB | AV_PIX_FMT_FLAG_PAL)) || pd->comp[0].depth != 8) goto out;
    d->w = (uint32_t)d->f->width; d->h = (uint32_t)d->f->height;
    if (!d->w || !d->h || d->w > 0xFFFF || d->h > 0xFFFF) goto out;
    if (pd->nb_components == 1) { d->gray = 1; d->hs = d->vs = 1; }
    else if (pd->nb_components == 3 && (pd->flags & AV_PIX_FMT_FLAG_PLANAR)) { d->hs = 1u << pd->log2_chroma_w; d->vs = 1u << pd->log2_chroma_h; }
    else goto out;
    d->cw = (d->w + d->hs - 1) / d->hs; d->ch = (d->h + d->vs - 1) / d->vs;
    rc = 0;
out:
    if (rc) { av_frame_free(&d->f); TRACE("sceJpeg: cannot decode %u bytes at %08x (mode %x)", size, jpeg, mode); }
    av_packet_free(&pk);
    avcodec_free_context(&cx);
    return rc;
}

static uint32_t yuv_size(const Dec *d) { return d->w * d->h + 2 * d->cw * d->ch; }

/* sceJpegInitMJpegWithParam(const SceJpegMJpegInitParam *) */
HLE(518163a7, sceJpegInitMJpegWithParam) {
    TRACE("sceJpegInitMJpegWithParam(%08x)", A(0));
    RET(A(0) ? SCE_OK : SCE_JPEG_ERROR_INVALID_POINTER);
}

HLE(62842598, sceJpegFinishMJpeg) { RET(SCE_OK); }

/* sceJpegGetOutputInfo(jpeg, size, outputFormat, decodeMode, SceJpegOutputInfo *info) */
HLE(353ba9b0, sceJpegGetOutputInfo) {
    uint32_t jpeg = A(0), size = A(1), fmt = A(2), mode = A(3), info = A(4);
    if (!info) { RET(SCE_JPEG_ERROR_INVALID_POINTER); return; }
    Dec d;
    if (jpeg_decode(jpeg, size, mode, &d)) { RET(SCE_JPEG_ERROR_UNSUPPORT_IMAGE); return; }
    for (uint32_t i = 0; i < 0x34; i += 4) st32(info + i, 0);
    st32(info + 0x00, CS_YCBCR | d.hs << 8 | d.vs);
    st16(info + 0x04, (uint16_t)d.w);
    st16(info + 0x06, (uint16_t)d.h);
    st32(info + 0x08, yuv_size(&d));
    st32(info + 0x14, d.w); st32(info + 0x18, d.h);
    st32(info + 0x1C, d.cw); st32(info + 0x20, d.ch);
    st32(info + 0x24, d.cw); st32(info + 0x28, d.ch);
    TRACE("sceJpegGetOutputInfo(%08x, %u, fmt %d, mode %x) -> %ux%u, sampling %ux%u, %u bytes", jpeg, size, (int)fmt, mode,
          d.w, d.h, d.hs, d.vs, yuv_size(&d));
    av_frame_free(&d.f);
    RET(SCE_OK);
}

/* sceJpegDecodeMJpegYCbCr(jpeg, size, yuv, yuvSize, decodeMode, coefBuffer, coefSize) -> (w << 16) | h */
HLE(2a769bd8, sceJpegDecodeMJpegYCbCr) {
    uint32_t jpeg = A(0), size = A(1), out = A(2), osize = A(3), mode = A(4);
    if (!out) { RET(SCE_JPEG_ERROR_INVALID_POINTER); return; }
    Dec d;
    if (jpeg_decode(jpeg, size, mode, &d)) { RET(SCE_JPEG_ERROR_UNSUPPORT_IMAGE); return; }
    if (osize < yuv_size(&d)) { av_frame_free(&d.f); RET(SCE_JPEG_ERROR_INSUFFICIENT_BUFFER); return; }
    uint8_t *p = PTR(out);
    for (uint32_t y = 0; y < d.h; y++) memcpy(p + y * d.w, d.f->data[0] + (size_t)y * d.f->linesize[0], d.w);
    p += d.w * d.h;
    for (int k = 1; k <= 2; k++, p += d.cw * d.ch) {
        if (d.gray) { memset(p, 0x80, d.cw * d.ch); continue; }
        for (uint32_t y = 0; y < d.ch; y++) memcpy(p + y * d.cw, d.f->data[k] + (size_t)y * d.f->linesize[k], d.cw);
    }
    TRACE("sceJpegDecodeMJpegYCbCr(%08x, %u -> %08x, %u, mode %x) -> %ux%u", jpeg, size, out, osize, mode, d.w, d.h);
    av_frame_free(&d.f);
    RET(d.w << 16 | d.h);
}

static uint8_t clamp8(int v) { return v < 0 ? 0 : v > 255 ? 255 : (uint8_t)v; }

/* planar YCbCr (as DecodeMJpegYCbCr writes it) -> 32-bit pixels; format 4 = B,G,R,A bytes, else R,G,B,A */
static void csc(Cpu *c, const char *name) {
    uint32_t rgba = A(0), yuv = A(1), xy = A(2), pitch = A(3), fmt = A(4), samp = A(5);
    uint32_t w = xy >> 16, h = xy & 0xFFFF, hs = samp >> 8 & 0xF, vs = samp & 0xF;
    if (!rgba || !yuv) { RET(SCE_JPEG_ERROR_INVALID_POINTER); return; }
    if (!hs) hs = 1;
    if (!vs) vs = 1;
    if (pitch < w) pitch = w;
    uint32_t cw = (w + hs - 1) / hs, ch = (h + vs - 1) / vs;
    const uint8_t *Y = PTR(yuv), *Cb = Y + w * h, *Cr = Cb + cw * ch;
    int bgr = fmt == 4;
    for (uint32_t y = 0; y < h; y++) {
        uint8_t *o = PTR(rgba + y * pitch * 4);
        const uint8_t *yr = Y + y * w, *br = Cb + (y / vs) * cw, *rr = Cr + (y / vs) * cw;
        for (uint32_t x = 0; x < w; x++, o += 4) {
            /* JFIF full range, 16.16 fixed point */
            int yy = yr[x] << 16, cb = br[x / hs] - 128, cr = rr[x / hs] - 128;
            int r = (yy + 91881 * cr + 32768) >> 16;
            int g = (yy - 22554 * cb - 46802 * cr + 32768) >> 16;
            int b = (yy + 116130 * cb + 32768) >> 16;
            o[0] = clamp8(bgr ? b : r); o[1] = clamp8(g); o[2] = clamp8(bgr ? r : b); o[3] = 0xFF;
        }
    }
    TRACE("%s(%08x <- %08x, %ux%u, pitch %u, fmt %u, sampling %x)", name, rgba, yuv, w, h, pitch, fmt, samp);
    RET(SCE_OK);
}

HLE(6263aec2, sceJpegCsc)      { csc(c, "sceJpegCsc"); }
HLE(c2380e3a, sceJpegMJpegCsc) { csc(c, "sceJpegMJpegCsc"); }

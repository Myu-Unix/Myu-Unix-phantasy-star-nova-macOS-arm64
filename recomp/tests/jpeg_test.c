/* SceJpegUser HLE test (runtime/hle_jpeg.c): calls the six imports the way the game's loader
 * (sub_81aad7ec) does and compares the RGBA result with FFmpeg's own conversion of the same file.
 *   jpeg_test <file.jpg> <reference.bgra> <w> <h> <mode> <reference.yuv>
 * mode: decode mode (e.g. 0, 3, 0x10); reference.yuv: FFmpeg's planar output, which must match exactly.
 * Built and run by jpeg_test.sh. Exit status 0 = PASS. */
#include "hle.h"
#include <string.h>
#include <sys/mman.h>
#include <stdarg.h>

uint8_t *g_mem;
int g_trace;
void rt_log(const char *fmt, ...) { va_list a; va_start(a, fmt); vfprintf(stderr, fmt, a); va_end(a); fputc('\n', stderr); }
_Noreturn void rt_fatal(Cpu *c, const char *fmt, ...) { (void)c; va_list a; va_start(a, fmt); vfprintf(stderr, fmt, a); va_end(a); exit(2); }

void hle_518163a7(Cpu *); void hle_62842598(Cpu *); void hle_353ba9b0(Cpu *);
void hle_2a769bd8(Cpu *); void hle_6263aec2(Cpu *); void hle_c2380e3a(Cpu *);

static Cpu C;
static uint32_t call(void (*f)(Cpu *), int n, ...) {
    va_list a; va_start(a, n);
    C.r[13] = 0x70000000 - 0x100;
    for (int i = 0; i < n; i++) { uint32_t v = va_arg(a, uint32_t); if (i < 4) C.r[i] = v; else st32(C.r[13] + 4 * (i - 4), v); }
    va_end(a);
    f(&C);
    return C.r[0];
}

static uint8_t *slurp(const char *p, size_t *n) {
    FILE *f = fopen(p, "rb"); if (!f) { perror(p); exit(2); }
    fseek(f, 0, SEEK_END); *n = (size_t)ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *b = malloc(*n); if (fread(b, 1, *n, f) != *n) exit(2); fclose(f); return b;
}

int main(int argc, char **argv) {
    if (argc < 7) { fprintf(stderr, "usage: jpeg_test file.jpg ref.bgra w h mode ref.yuv\n"); return 2; }
    g_mem = mmap(0, 1ull << 32, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
    if (g_mem == MAP_FAILED) { perror("mmap"); return 2; }
    size_t n, rn, yn; uint8_t *jp = slurp(argv[1], &n), *ref = slurp(argv[2], &rn), *yref = slurp(argv[6], &yn);
    uint32_t ew = (uint32_t)atoi(argv[3]), eh = (uint32_t)atoi(argv[4]), mode = (uint32_t)strtoul(argv[5], 0, 0);
    const uint32_t JPG = 0x81000000, PAR = 0x80000000, INFO = 0x80000100, YUV = 0x82000000, OUT = 0x84000000, TMP = 0x86000000;
    memcpy(g_mem + JPG, jp, n);
    st32(PAR, 12); st32(PAR + 4, 0); st32(PAR + 8, 1);
    int fails = 0;
#define CHECK(cond, ...) do { if (!(cond)) { fprintf(stderr, "FAIL %s: ", argv[1]); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); fails++; } } while (0)
    CHECK(call(hle_518163a7, 1, PAR) == 0, "InitMJpegWithParam");
    int32_t r = (int32_t)call(hle_353ba9b0, 5, JPG, (uint32_t)n, 0xFFFFFFFFu, mode, INFO);
    CHECK(r == 0, "GetOutputInfo -> %08x", r);
    uint32_t cs = ld32(INFO), w = ld16(INFO + 4), h = ld16(INFO + 6), osz = ld32(INFO + 8), samp = cs & 0xFFFF;
    CHECK(w == ew && h == eh, "size %ux%u, expected %ux%u", w, h, ew, eh);
    uint32_t hs = samp >> 8, vs = samp & 0xF;
    CHECK(ld32(INFO + 0x14) * ld32(INFO + 0x18) + 2 * ld32(INFO + 0x1C) * ld32(INFO + 0x20) == osz, "outputSize vs pitches");
    CHECK((int32_t)call(hle_2a769bd8, 7, JPG, (uint32_t)n, YUV, osz - 1, mode, 0u, 0u) < 0, "small buffer accepted");
    uint32_t xy = call(hle_2a769bd8, 7, JPG, (uint32_t)n, YUV, osz, mode, 0u, 0u);
    CHECK(xy == (w << 16 | h), "decode returned %08x", xy);
    CHECK(yn == osz && !memcmp(g_mem + YUV, yref, yn), "YCbCr planes differ from FFmpeg's (%zu vs %u bytes)", yn, osz);
    /* MJpegCsc, format 4 (B,G,R,A), with a padded output pitch; sceJpegCsc format 0 (R,G,B,A) tight */
    uint32_t pitch = w + 7;
    CHECK(call(hle_c2380e3a, 6, OUT, YUV, xy, pitch, 4u, samp) == 0, "MJpegCsc");
    CHECK(call(hle_6263aec2, 6, TMP, YUV, xy, w, 0u, samp) == 0, "Csc");
    CHECK(call(hle_62842598, 0) == 0, "FinishMJpeg");
    CHECK(rn == (size_t)w * h * 4, "reference has %zu bytes", rn);
    double sum = 0; int maxd = 0, swz = 0;
    for (uint32_t y = 0; y < h && rn == (size_t)w * h * 4; y++)
        for (uint32_t x = 0; x < w; x++) {
            const uint8_t *o = g_mem + OUT + (y * pitch + x) * 4, *t = g_mem + TMP + (y * w + x) * 4, *e = ref + (y * w + x) * 4;
            for (int k = 0; k < 3; k++) { int d = abs(o[k] - e[k]); sum += d; if (d > maxd) maxd = d; }
            if (o[3] != 0xFF || t[0] != o[2] || t[1] != o[1] || t[2] != o[0] || t[3] != 0xFF) swz++;
        }
    double mean = sum / (3.0 * w * h);
    CHECK(swz == 0, "%d pixels differ between format 0 and 4 (byte order / alpha)", swz);
    /* FFmpeg's swscale interpolates chroma; we replicate it (as a per-MCU hardware CSC does). Allow that,
     * on images of a texture's size (at 1/8 scale one chroma sample covers too much of the picture). */
    if (w >= 64 && h >= 64) CHECK(mean < (hs * vs == 1 ? 1.0 : 3.0), "mean abs error %.2f vs FFmpeg", mean);
    printf("%s %s: %ux%u sampling %ux%u mode %x: mean err %.2f, max %d\n", fails ? "FAIL" : "ok  ", argv[1], w, h, hs, vs, mode, mean, maxd);
    return fails != 0;
}

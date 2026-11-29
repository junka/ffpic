/* The hevc picture is coded at the block aligned size and the sps
 * conformance window crops it back to the size the container advertises.
 * These cases pin that crop, and make sure the sei blocks real encoders
 * write are skipped instead of spinning on a byte sized counter. */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>

#include "colorspace.h"
#include "file.h"
#include "heif_write.h"
#include "hevc.h"
#include "idct.h"
#include "vlog.h"

static int
check_crop(const struct sps *sps, int x, int y, int width, int height)
{
    int gx = -1, gy = -1, gw = -1, gh = -1;

    hevc_conformance_crop(sps, &gx, &gy, &gw, &gh);
    if (gx != x || gy != y || gw != width || gh != height) {
        printf("crop got %d,%d %dx%d, expected %d,%d %dx%d\n", gx, gy, gw,
               gh, x, y, width, height);
        return -1;
    }
    return 0;
}

static int
test_crop(void)
{
    struct sps sps;

    memset(&sps, 0, sizeof(sps));
    sps.pic_width_in_luma_samples = 320;
    sps.pic_height_in_luma_samples = 216;
    sps.chroma_format_idc = CHROMA_420;
    sps.SubWidthC = 2;
    sps.SubHeightC = 2;

    if (check_crop(&sps, 0, 0, 320, 216)) {
        return -1;
    }

    /* two chroma lines of padding at the bottom, the display size is 212 */
    sps.conf_win_bottom_offset = 2;
    if (check_crop(&sps, 0, 0, 320, 212)) {
        return -1;
    }

    /* cropping is in chroma samples, so the luma offset doubles */
    sps.conf_win_left_offset = 1;
    sps.conf_win_right_offset = 1;
    sps.conf_win_top_offset = 1;
    if (check_crop(&sps, 2, 2, 316, 210)) {
        return -1;
    }

    sps.chroma_format_idc = CHROMA_444;
    sps.SubWidthC = 1;
    sps.SubHeightC = 1;
    sps.conf_win_bottom_offset = 1;
    if (check_crop(&sps, 1, 1, 318, 214)) {
        return -1;
    }

    return 0;
}

/* real streams carry a few hundred bytes of sei, which must be skipped, not
 * walked a byte at a time with a wrapping counter */
static int
test_sei_nal(void)
{
    enum { PAYLOAD = 1000, LEN = PAYLOAD + 2 };
    uint8_t *nal = calloc(1, LEN);
    uint8_t *pixels = NULL;
    int type;

    if (!nal) {
        return -1;
    }
    nal[0] = (uint8_t)(PREFIX_SEI_NUT << 1);
    nal[1] = 1;

    type = parse_nalu(nal, LEN, pixels, 0, 0, NULL, NULL, 0);
    free(nal);
    if (type != PREFIX_SEI_NUT || pixels != NULL) {
        printf("sei nal parsed as type %u\n", (unsigned)type);
        return -1;
    }
    return 0;
}

/* malformed nals are rejected instead of aborting, and a slice is not fed to
 * a null pixel buffer */
static int
test_bad_nal(void)
{
    uint8_t short_nal[1] = {0};
    uint8_t forbidden_bit[2] = {0x80, 0};
    uint8_t slice[2] = {(uint8_t)(IDR_W_RADL << 1), 1};
    uint8_t *pixels = NULL;

    if (parse_nalu(short_nal, sizeof(short_nal), pixels, 0, 0, NULL, NULL, 0) != -EINVAL ||
        parse_nalu(forbidden_bit, sizeof(forbidden_bit), pixels, 0, 0, NULL, NULL, 0) != -EINVAL ||
        parse_nalu(slice, sizeof(slice), pixels, 0, 0, NULL, NULL, 0) != -EINVAL) {
        printf("a malformed nal unit was not rejected\n");
        return -1;
    }
    return 0;
}

/* the destination is the display size; a partial ctb row must not write past
 * its last pixel */
static int
test_conversion_bounds(void)
{
    enum { WIDTH = 320, HEIGHT = 212, CODED_H = 216, CTB = 64, GUARD = 64 };
    int y_stride = WIDTH;
    int uv_stride = WIDTH / 2;
    int pitch = ((((WIDTH + 15) >> 4) * 16 * 32 + 31) >> 5) << 2;
    int size = CODED_H * y_stride;
    int16_t *planes = calloc((size_t)size * 2, sizeof(int16_t));
    uint8_t *dst = malloc((size_t)pitch * HEIGHT + GUARD);
    int rc = 0;

    if (!planes || !dst) {
        free(planes);
        free(dst);
        return -1;
    }
    memset(dst, 0xAA, (size_t)pitch * HEIGHT + GUARD);

    struct cs_yuv_planes in = {
        .y = planes, .u = planes + size, .v = planes + size * 3 / 2,
        .y_stride = y_stride, .uv_stride = uv_stride,
        .ss_x = 1, .ss_y = 1, .bitdepth = 8, .matrix_coeffs = 2,
    };
    cs_yuv_to_bgra(dst, pitch, WIDTH, HEIGHT, 0, &in);

    for (int i = pitch * HEIGHT; i < pitch * HEIGHT + GUARD; i++) {
        if (dst[i] != 0xAA) {
            printf("guard byte %d was written\n", i - pitch * HEIGHT);
            rc = -1;
            break;
        }
    }
    if (dst[pitch * HEIGHT - 1] != 0xFF) {
        printf("last pixel alpha is %d\n", dst[pitch * HEIGHT - 1]);
        rc = -1;
    }

    free(planes);
    free(dst);
    return rc;
}

/* one luma and one chroma sample are enough to pin the matrix and the range
 * handling; rgb comes back as b, g, r in the first three bytes */
static int
check_convert(const char *name, int y, int u, int v, int full_range,
              int matrix, int want_b, int want_g, int want_r)
{
    enum { W = 2, H = 2, PITCH = 64 };
    int16_t planes[8];
    uint8_t dst[PITCH * H];
    int16_t *luma = planes;
    int16_t *cb = planes + W * H;
    int16_t *cr = cb + 2;

    for (int i = 0; i < W * H; i++) {
        luma[i] = (int16_t)y;
    }
    cb[0] = (int16_t)u;
    cr[0] = (int16_t)v;

    struct cs_yuv_planes in = {
        .y = luma, .u = cb, .v = cr, .y_stride = W, .uv_stride = 1,
        .ss_x = 1, .ss_y = 1, .bitdepth = 8, .full_range = full_range,
        .matrix_coeffs = matrix,
    };
    cs_yuv_to_bgra(dst, PITCH, W, H, 0, &in);
    if (dst[0] != want_b || dst[1] != want_g || dst[2] != want_r ||
        dst[3] != 0xFF) {
        printf("%s: got %d,%d,%d,%d expected %d,%d,%d,255\n", name, dst[0],
               dst[1], dst[2], dst[3], want_b, want_g, want_r);
        return -1;
    }
    return 0;
}

static int
test_color_matrix(void)
{
    /* limited bt.601: 16 is black, 235 is white */
    if (check_convert("limited black", 16, 128, 128, 0, 2, 0, 0, 0) ||
        check_convert("limited white", 235, 128, 128, 0, 2, 255, 255, 255) ||
        check_convert("limited gray", 126, 128, 128, 0, 2, 128, 128, 128) ||
        /* the chroma planes are centred on 128 and scaled by 255/224 */
        check_convert("limited chroma", 100, 200, 128, 0, 2, 243, 70, 98) ||
        /* full range leaves the samples alone */
        check_convert("full gray", 128, 128, 128, 1, 2, 128, 128, 128) ||
        check_convert("full chroma", 128, 128, 255, 1, 2, 128, 37, 255)) {
        return -1;
    }
    /* unspecified and bt.601 must agree, bt.709 weights green differently */
    if (check_convert("unspecified", 100, 200, 128, 1, 2, 228, 75, 100) ||
        check_convert("bt601 matrix", 100, 200, 128, 1, 6, 228, 75, 100) ||
        check_convert("bt709 matrix", 100, 200, 128, 1, 1, 234, 87, 100)) {
        return -1;
    }
    return 0;
}

/* The 4x4 intra luma residual uses the dst-vii instead of the dct, and both
 * of its passes add 1 << (shift - 1) before shifting. Dropping that term
 * lowers every output by about one, and the bias then spreads through the
 * intra prediction of the following blocks. */
static int
test_dst_scalar(void)
{
    static const int32_t dc_in[16] = {1000};
    static const int32_t dc_out[16] = {2, 3, 4, 5, 3, 6, 8, 9,
                                       4, 8, 10, 12, 5, 9, 12, 13};
    static const int32_t ac_out[16] = {-3, -3, 0, 3, -3, -3, 0, 3,
                                       0,  0,  0, 0, 3,  3,  0, -3};
    int32_t in[16] = {0};
    int32_t out[16];

    idct_4x4_hevc(dc_in, out, 8, false);
    if (memcmp(out, dc_out, sizeof(out))) {
        printf("dst dc output differs\n");
        return -1;
    }

    in[5] = -300;
    idct_4x4_hevc(in, out, 8, false);
    if (memcmp(out, ac_out, sizeof(out))) {
        printf("dst ac output differs\n");
        return -1;
    }
    return 0;
}

/* The metadata items hang off the primary picture and the report walks
 * them; the identifiers pin the item numbering the fixture uses. */
static int
check_metadata_report(const char *txt)
{
    if (!strstr(txt, "exif item 2") || !strstr(txt, "orientation 6") ||
        !strstr(txt, "application/rdf+xml") ||
        !strstr(txt, "thumbnail item 4")) {
        return -1;
    }
    return 0;
}

/* Real x265 still images wrapped in a minimal heif container, each paired
 * with the bgra frame ffmpeg's own hevc decoder produces.  Both files come
 * from tests/gen_hevc_samples.py.  The samples cover sao on and off, tiles,
 * wavefront processing, ctb 16, an odd size that goes through the
 * conformance window crop, coarse quantization, lossless coding and 4:0:0.
 * Lossy coding moves pixels, so every sample carries its own tolerance and
 * the whole frame is compared, not just a few points. */
static int
test_real_samples(void)
{
    static const struct {
        const char *name;
        int w, h, tol;
        int mono;
        int alpha;
        int wide;
    } cases[] = {
        {"hevc_gradient", 96, 96, 16, 0, 0, 0},
        {"hevc_noise", 96, 96, 16, 0, 0, 0},
        {"hevc_odd", 100, 62, 16, 0, 0, 0},
        {"hevc_ctb16", 96, 96, 16, 0, 0, 0},
        {"hevc_tiles", 128, 96, 16, 0, 0, 0},
        {"hevc_wpp", 128, 96, 16, 0, 0, 0},
        {"hevc_nosao", 96, 96, 16, 0, 0, 0},
        {"hevc_highqp", 96, 96, 16, 0, 0, 0},
        {"hevc_lossless", 64, 64, 4, 0, 0, 0},
        {"hevc_mono", 96, 96, 8, 1, 0, 0},
        {"hevc_alpha", 96, 96, 8, 0, 1, 0},
        {"hevc_alpha_prem", 96, 96, 24, 0, 1, 0},
        {"hevc_colr", 96, 96, 24, 0, 0, 0},
        {"hevc_vui", 96, 96, 24, 0, 0, 0},
        {"hevc_irot90", 96, 96, 8, 0, 0, 0},
        {"hevc_imir0", 96, 96, 8, 0, 0, 0},
        {"hevc_clap", 60, 40, 8, 0, 0, 0},
        {"hevc_rotimir", 96, 96, 8, 0, 0, 0},
        {"hevc_protected", 96, 96, 0, 0, 1, 0},
        {"hevc_meta", 96, 96, 8, 0, 0, 0},
        {"hevc_extents", 96, 96, 8, 0, 0, 0},
        {"hevc_idat", 96, 96, 8, 0, 0, 0},
        /* 16 bit output, the tolerance is in 16 bit units; the colour
         * samples carry swscale's 4:2:0 chroma upsampling difference */
        {"hevc_tenbit", 96, 96, 1024, 0, 0, 1},
        {"hevc_twelvebit", 96, 96, 1024, 0, 0, 1},
        {"hevc_tenbit_mono", 96, 96, 512, 1, 0, 1},
        /* derived images: identity and overlay (the overlay carries a
         * non-opaque canvas and a semitransparent child) */
        {"hevc_iden", 24, 24, 6, 0, 1, 0},
        {"hevc_iovl", 40, 36, 6, 0, 1, 0},
        {"hevc_iovl32", 40, 36, 6, 0, 1, 0},
    };
    int rc = 0;

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        char path[512], refpath[512];
        snprintf(path, sizeof(path), "%s/%s.heic", TEST_DATA_DIR,
                 cases[i].name);
        snprintf(refpath, sizeof(refpath), "%s/%s.ref", TEST_DATA_DIR,
                 cases[i].name);

        struct file_ops *ops = file_probe(path);
        if (!ops || strcmp(ops->name, "HEIF")) {
            printf("%s: not detected as HEIF\n", path);
            rc = -1;
            continue;
        }
        struct pic *p = file_load(ops, path, 0);
        if (!p) {
            printf("%s: did not decode\n", path);
            rc = -1;
            continue;
        }
        if (p->width != cases[i].w || p->height != cases[i].h) {
            printf("%s: decoded as %dx%d, expected %dx%d\n", path, p->width,
                   p->height, cases[i].w, cases[i].h);
            rc = -1;
            goto next;
        }

        if (strcmp(cases[i].name, "hevc_meta") == 0) {
            FILE *inf = tmpfile();
            if (inf) {
                long sz;
                ops->info(inf, p);
                fflush(inf);
                sz = ftell(inf);
                if (sz > 0) {
                    char *txt = malloc((size_t)sz + 1);
                    rewind(inf);
                    if (!txt ||
                        fread(txt, 1, (size_t)sz, inf) != (size_t)sz) {
                        rc = -1;
                    } else {
                        txt[sz] = 0;
                        if (check_metadata_report(txt)) {
                            printf("%s: metadata report is wrong\n", path);
                            rc = -1;
                        }
                    }
                    free(txt);
                }
                fclose(inf);
            }
        }

        FILE *f = fopen(refpath, "rb");
        if (!f) {
            printf("%s: cannot open the reference\n", refpath);
            rc = -1;
            goto next;
        }
        size_t bpp = cases[i].wide ? 8 : 4;
        size_t ref_size = (size_t)cases[i].w * cases[i].h * bpp;
        uint8_t *ref = malloc(ref_size);
        if (!ref || fread(ref, 1, ref_size, f) != ref_size) {
            printf("%s: could not read the reference\n", refpath);
            free(ref);
            fclose(f);
            rc = -1;
            goto next;
        }
        fclose(f);

        int maxdiff = 0;
        int bad = 0;
        for (int y = 0; y < cases[i].h && !bad; y++) {
            uint8_t *row = (uint8_t *)p->pixels + (size_t)y * p->pitch;
            const uint8_t *rrow = ref + (size_t)y * cases[i].w * bpp;
            for (int x = 0; x < cases[i].w && !bad; x++) {
                int channels = cases[i].alpha ? 4 : 3;
                for (int c = 0; c < channels; c++) {
                    int tol = c == 3 ? 2 : cases[i].tol;
                    int value, refv, d;

                    if (cases[i].wide) {
                        value = ((uint16_t *)row)[x * 4 + c];
                        refv = ((const uint16_t *)rrow)[x * 4 + c];
                    } else {
                        value = row[x * 4 + c];
                        refv = rrow[x * 4 + c];
                    }
                    d = abs(value - refv);
                    if (d > maxdiff) {
                        maxdiff = d;
                    }
                    if (d > tol) {
                        printf("%s: (%d,%d) channel %d is %d, reference %d, "
                               "max diff %d exceeds %d\n", path, x, y, c,
                               value, refv, d, tol);
                        bad = 1;
                        rc = -1;
                        break;
                    }
                }
                if (cases[i].mono) {
                    int vb, vg, vr;

                    if (cases[i].wide) {
                        vb = ((uint16_t *)row)[x * 4];
                        vg = ((uint16_t *)row)[x * 4 + 1];
                        vr = ((uint16_t *)row)[x * 4 + 2];
                    } else {
                        vb = row[x * 4];
                        vg = row[x * 4 + 1];
                        vr = row[x * 4 + 2];
                    }
                    if (vb != vg || vg != vr) {
                        printf("%s: (%d,%d) grey came out %d %d %d\n", path, x,
                               y, vb, vg, vr);
                        bad = 1;
                        rc = -1;
                        break;
                    }
                } else if (!cases[i].alpha &&
                           ((cases[i].wide
                                 ? ((uint16_t *)row)[x * 4 + 3]
                                 : row[x * 4 + 3]) !=
                            (cases[i].wide ? 0xFFFF : 0xFF))) {
                    printf("%s: (%d,%d) alpha is not opaque\n", path, x, y);
                    bad = 1;
                    rc = -1;
                    break;
                }
            }
        }
        free(ref);
        if (!bad) {
            printf("%s: ok, max channel diff %d\n", cases[i].name, maxdiff);
        }
next:
        file_free(ops, p);
    }
    return rc;
}

/* Without pitm the loader decodes every top level picture; a thumbnail is a
 * picture only through thmb, so it must not be handed out as one. */
static int
test_no_primary_thumbnail(void)
{
    char path[512];
    int rc = 0;

    snprintf(path, sizeof(path), "%s/hevc_meta_nopitm.heic", TEST_DATA_DIR);
    struct file_ops *ops = file_probe(path);
    if (!ops || strcmp(ops->name, "HEIF")) {
        printf("%s: not detected as HEIF\n", path);
        return -1;
    }
    struct pic *p = file_load(ops, path, 0);
    if (p) {
        printf("%s: returned a picture without a primary item\n", path);
        file_free(ops, p);
        rc = -1;
    }
    struct pic *q = file_dequeue_pic();
    if (!q) {
        printf("%s: no picture was queued\n", path);
        return -1;
    }
    if (q->width != 96 || q->height != 96) {
        printf("%s: queued picture is %dx%d\n", path, q->width, q->height);
        rc = -1;
    }
    struct pic *extra = file_dequeue_pic();
    if (extra) {
        printf("%s: the thumbnail was queued as a picture\n", path);
        file_free(ops, extra);
        rc = -1;
    }
    file_free(ops, q);
    return rc;
}

/* Construction method 2 points at other items instead of bytes in the file;
 * the loader must refuse to hand back a picture for it. */
static int
test_unsupported_method(void)
{
    char path[512];

    snprintf(path, sizeof(path), "%s/hevc_method2.heic", TEST_DATA_DIR);
    struct file_ops *ops = file_probe(path);
    if (!ops || strcmp(ops->name, "HEIF")) {
        printf("%s: not detected as HEIF\n", path);
        return -1;
    }
    struct pic *p = file_load(ops, path, 0);
    if (p) {
        printf("%s: decoded an unsupported construction method\n", path);
        file_free(ops, p);
        return -1;
    }
    return 0;
}

/* tests/data/hevc_anim.heic is an all-intra HEVC image sequence: the
 * container has no primary item, so every frame is queued.  Check the
 * frame count, the timing and that the frames actually differ. */
static int
check_animation_frame(const char *path, struct pic *p, int frames,
                      uint64_t *prev, int *distinct, int *rc)
{
    if (!p) {
        printf("%s: frame %d is missing\n", path, frames);
        *rc = -1;
        return -1;
    }
    if (p->width != 64 || p->height != 48 || p->duration_ms != 125) {
        printf("%s: frame %d is %dx%d duration %u\n", path, frames,
               p->width, p->height, p->duration_ms);
        *rc = -1;
    } else {
        uint64_t h = 1469598103934665603ULL;
        uint8_t *px = (uint8_t *)p->pixels;
        for (size_t i = 0; i < (size_t)p->pitch * p->height; i++) {
            h = (h ^ px[i]) * 1099511628211ULL;
        }
        if (*prev && h != *prev) {
            (*distinct)++;
        }
        *prev = h;
    }
    return 0;
}

static int
test_animation(void)
{
    const char *path = TEST_DATA_DIR "/hevc_anim.heic";
    struct file_ops *ops = file_probe(path);
    int rc = 0, frames = 0, distinct = 0;
    uint64_t prev = 0;
    struct pic *p, *q;

    if (!ops || strcmp(ops->name, "HEIF")) {
        printf("%s: not detected as HEIF\n", path);
        return -1;
    }
    /* animated HEIF has no primary item, so file_load hands every frame to
     * the queue instead of returning one */
    p = file_load(ops, path, 0);
    if (p) {
        printf("%s: an animation returned a picture instead of queuing\n",
               path);
        file_free(ops, p);
        rc = -1;
    }
    while ((q = file_dequeue_pic()) != NULL) {
        frames++;
        check_animation_frame(path, q, frames, &prev, &distinct, &rc);
        file_free(ops, q);
    }
    if (frames != 8) {
        printf("%s: %d frames queued, expected 8\n", path, frames);
        rc = -1;
    }
    if (distinct == 0) {
        printf("%s: every frame is identical\n", path);
        rc = -1;
    }
    if (!rc) {
        printf("OK[hevc_anim]: %d frames, 125 ms each\n", frames);
    }
    return rc;
}

/* tests/data/hevc_anim_alpha.heic has a colour HEVC track and an auxiliary
 * (auxv) alpha track.  Every queued frame must carry the gradient alpha
 * plane, not the opaque value the colour track alone would give. */
static int
check_alpha_frame(const char *path, struct pic *p, int frame, int *rc)
{
    if (!p) {
        printf("%s: frame %d is missing\n", path, frame);
        *rc = -1;
        return -1;
    }
    if (p->width != 64 || p->height != 48 || p->duration_ms != 125) {
        printf("%s: frame %d is %dx%d duration %u\n", path, frame,
               p->width, p->height, p->duration_ms);
        *rc = -1;
    }
    int amin = 255, amax = 0;
    long color = 0;
    for (int y = 0; y < p->height; y++) {
        uint8_t *row = (uint8_t *)p->pixels + (size_t)y * p->pitch;
        for (int x = 0; x < p->width; x++) {
            uint8_t *px = row + (size_t)x * 4;
            if (px[0] || px[1] || px[2]) color++;
            if (px[3] < amin) amin = px[3];
            if (px[3] > amax) amax = px[3];
        }
    }
    if (amin == amax || amin == 255) {
        printf("%s: frame %d alpha is [%d,%d], the alpha track was not "
               "composited\n", path, frame, amin, amax);
        *rc = -1;
    }
    if (color == 0) {
        printf("%s: frame %d has no colour samples\n", path, frame);
        *rc = -1;
    }
    return 0;
}

static int
test_animation_alpha(void)
{
    const char *path = TEST_DATA_DIR "/hevc_anim_alpha.heic";
    struct file_ops *ops = file_probe(path);
    int rc = 0, frames = 0;
    struct pic *p, *q;

    if (!ops || strcmp(ops->name, "HEIF")) {
        printf("%s: not detected as HEIF\n", path);
        return -1;
    }
    p = file_load(ops, path, 0);
    if (p) {
        printf("%s: an animation returned a picture instead of queuing\n",
               path);
        file_free(ops, p);
        rc = -1;
    }
    while ((q = file_dequeue_pic()) != NULL) {
        frames++;
        check_alpha_frame(path, q, frames, &rc);
        file_free(ops, q);
    }
    if (frames != 8) {
        printf("%s: %d frames queued, expected 8\n", path, frames);
        rc = -1;
    }
    if (!rc) {
        printf("OK[hevc_anim_alpha]: %d frames with composed alpha\n",
               frames);
    }
    return rc;
}

static struct pic *
first_animation_frame(const char *name, struct file_ops **ops_out)
{
    char path[512];

    snprintf(path, sizeof(path), "%s/%s", TEST_DATA_DIR, name);
    *ops_out = file_probe(path);
    if (!*ops_out)
        return NULL;
    struct pic *p = file_load(*ops_out, path, 0);
    if (!p) {
        p = file_dequeue_pic();
    }
    return p;
}

static void
free_animation_queue(struct file_ops *ops)
{
    struct pic *q;

    while ((q = file_dequeue_pic()) != NULL) {
        file_free(ops, q);
    }
}

static int
check_animation_dims(const char *name, int want_w, int want_h)
{
    struct file_ops *ops = NULL;
    struct pic *p = first_animation_frame(name, &ops);
    int frames = 1, rc = 0;

    if (!p) {
        printf("%s: no frame decoded\n", name);
        free_animation_queue(ops);
        return -1;
    }
    for (;;) {
        if (p->width != want_w || p->height != want_h ||
            p->duration_ms != 125) {
            printf("%s: frame %d is %dx%d duration %u, want %dx%d 125\n",
                   name, frames, p->width, p->height, p->duration_ms,
                   want_w, want_h);
            rc = -1;
        }
        file_free(ops, p);
        p = file_dequeue_pic();
        if (!p)
            break;
        frames++;
    }
    if (frames != 8) {
        printf("%s: %d frames, expected 8\n", name, frames);
        rc = -1;
    }
    if (!rc) {
        printf("OK[%s]: 8 frames, %dx%d, 125 ms\n", name, want_w, want_h);
    }
    return rc;
}

/* The display matrix must rotate the frame, not just change its reported
 * size: compare a few samples against the unrotated image. */
static int
check_animation_rotation(void)
{
    struct file_ops *bops = NULL, *rops = NULL;
    struct pic *base = first_animation_frame("hevc_anim.heic", &bops);
    /* drain the rest of the first sequence before loading the second, or
     * its frames would be handed out as the rotated file's first frame */
    if (base) free_animation_queue(bops);
    struct pic *rot = first_animation_frame("hevc_anim_rot.heic", &rops);
    int rc = 0;

    if (!base || !rot || base->width != 64 || base->height != 48 ||
        rot->width != 48 || rot->height != 64) {
        printf("rotation: unexpected frame sizes base=%dx%d rot=%dx%d\n",
               base?base->width:-1, base?base->height:-1,
               rot?rot->width:-1, rot?rot->height:-1);
        rc = -1;
        goto out;
    }
    for (int y = 0; y < 64 && !rc; y += 7) {
        for (int x = 0; x < 48 && !rc; x += 5) {
            const uint8_t *a = (uint8_t *)rot->pixels +
                               (size_t)y * rot->pitch + (size_t)x * 4;
            const uint8_t *b = (uint8_t *)base->pixels +
                               (size_t)(47 - x) * base->pitch +
                               (size_t)y * 4;
            if (memcmp(a, b, 4) != 0) {
                printf("rotation: pixel %d,%d does not match the "
                       "unrotated frame\n", x, y);
                rc = -1;
            }
        }
    }
    if (!rc) {
        printf("OK[hevc_anim_rot]: 90 degree display matrix applied\n");
    }
out:
    if (base) file_free(bops, base);
    if (rot) file_free(rops, rot);
    free_animation_queue(bops ? bops : rops);
    return rc;
}

static int
test_animation_variants(void)
{
    int rc = 0;

    if (check_animation_dims("hevc_anim_odd.heic", 62, 48))
        rc = -1;
    if (check_animation_dims("hevc_anim_colr.heic", 64, 48))
        rc = -1;
    if (check_animation_dims("hevc_anim_rot.heic", 48, 64))
        rc = -1;
    if (check_animation_rotation())
        rc = -1;
    return rc;
}

/* A file with both a primary still item and an image sequence: the still is
 * the first frame, the track frames follow it. */
static int
test_animation_primary(void)
{
    const char *path = TEST_DATA_DIR "/heic_anim_primary.heic";
    struct file_ops *ops = file_probe(path);
    int rc = 0, frames = 0;
    struct pic *p, *q;

    if (!ops || strcmp(ops->name, "HEIF")) {
        printf("%s: not detected as HEIF\n", path);
        return -1;
    }
    p = file_load(ops, path, 0);
    if (p) {
        printf("%s: expected the frames to be queued\n", path);
        file_free(ops, p);
        rc = -1;
    }
    q = file_dequeue_pic();
    if (!q || q->width != 32 || q->height != 32) {
        printf("%s: the primary still is not the first queued frame\n",
               path);
        rc = -1;
        if (q)
            file_free(ops, q);
    } else {
        file_free(ops, q);
    }
    while ((q = file_dequeue_pic()) != NULL) {
        frames++;
        if (q->width != 64 || q->height != 48 || q->duration_ms != 125) {
            printf("%s: track frame %d is %dx%d duration %u\n", path, frames,
                   q->width, q->height, q->duration_ms);
            rc = -1;
        }
        file_free(ops, q);
    }
    if (frames != 8) {
        printf("%s: %d track frames, expected 8\n", path, frames);
        rc = -1;
    }
    if (!rc) {
        printf("OK[heic_anim_primary]: still first, then 8 track frames\n");
    }
    return rc;
}

/* An inter-coded HEVC sequence cannot be presented by a still-image
 * decoder: the loader must refuse the whole sequence, not queue the leading
 * keyframe or blank frames. */
static int
test_animation_inter(void)
{
    const char *path = TEST_DATA_DIR "/hevc_anim_inter.heic";
    struct file_ops *ops = file_probe(path);
    int frames = 0, rc = 0;
    struct pic *p, *q;

    if (!ops || strcmp(ops->name, "HEIF")) {
        printf("%s: not detected as HEIF\n", path);
        return -1;
    }
    p = file_load(ops, path, 0);
    if (p) {
        printf("%s: an inter-coded sequence decoded to a picture\n", path);
        file_free(ops, p);
        rc = -1;
    }
    while ((q = file_dequeue_pic()) != NULL) {
        frames++;
        file_free(ops, q);
    }
    if (frames != 0) {
        printf("%s: queued %d frames from an inter-coded sequence\n",
               path, frames);
        rc = -1;
    }
    if (!rc) {
        printf("OK[hevc_anim_inter]: inter-coded sequence refused\n");
    }
    return rc;
}

/* Two files with the same HEVC stream: one has no container colour box, the
 * other carries an nclx matrix/range with an unspecified VUI matrix.  The
 * container values must drive the YUV->RGB conversion, so the decoded
 * pictures differ. */
static int
test_colr_fallback(void)
{
    const char *base_path = TEST_DATA_DIR "/hevc_colr_fallback_base.heic";
    const char *fb_path = TEST_DATA_DIR "/hevc_colr_fallback.heic";
    struct file_ops *bops = file_probe(base_path);
    struct file_ops *fops = file_probe(fb_path);
    struct pic *base = NULL, *fb = NULL;
    int rc = 0, maxdiff = 0;

    if (!bops || !fops) {
        printf("colr fallback: probe failed\n");
        return -1;
    }
    base = file_load(bops, base_path, 0);
    fb = file_load(fops, fb_path, 0);
    if (!base || !fb || base->width != 96 || base->height != 96 ||
        fb->width != 96 || fb->height != 96) {
        printf("colr fallback: load failed\n");
        rc = -1;
        goto out;
    }
    for (int y = 0; y < 96; y++) {
        uint8_t *a = (uint8_t *)base->pixels + (size_t)y * base->pitch;
        uint8_t *b = (uint8_t *)fb->pixels + (size_t)y * fb->pitch;
        for (int x = 0; x < 96 * 4; x++) {
            int d = abs(a[x] - b[x]);
            if (d > maxdiff)
                maxdiff = d;
        }
    }
    if (maxdiff < 8) {
        printf("colr fallback: pictures differ by only %d, the container "
               "matrix/range was ignored\n", maxdiff);
        rc = -1;
    } else {
        printf("OK[colr_fallback]: container matrix/range applied "
               "(max diff %d)\n", maxdiff);
    }
out:
    if (base) file_free(bops, base);
    if (fb) file_free(fops, fb);
    return rc;
}

/* One BGRA sample with a tolerance; the HEVC path stores 8 bit channels for
 * these fixtures. */
static int
check_pixel(const char *name, const struct pic *p, int x, int y,
            int b, int g, int r, int a, int tol)
{
    const uint8_t *px;

    if (x >= p->width || y >= p->height || p->depth != 32) {
        printf("%s: pixel %d,%d is outside the %dx%d picture\n", name, x, y,
               p->width, p->height);
        return -1;
    }
    px = (const uint8_t *)p->pixels + (size_t)y * p->pitch + (size_t)x * 4;
    if (abs(px[0] - b) > tol || abs(px[1] - g) > tol ||
        abs(px[2] - r) > tol || abs(px[3] - a) > tol) {
        printf("%s: pixel %d,%d is %d,%d,%d,%d, expected %d,%d,%d,%d\n",
               name, x, y, px[0], px[1], px[2], px[3], b, g, r, a);
        return -1;
    }
    return 0;
}

/* 'iden' returns the picture of the item it references; 'iovl' composites
 * its children onto a filled canvas.  Check child placement, the fill where
 * no child covers the canvas, and source-over blending where the children
 * overlap and where the semitransparent child sits on the fill. */
static int
test_derived_images(void)
{
    const char *iden_path = TEST_DATA_DIR "/hevc_iden.heic";
    const char *iovl_path = TEST_DATA_DIR "/hevc_iovl.heic";
    const char *iovl32_path = TEST_DATA_DIR "/hevc_iovl32.heic";
    struct file_ops *iops = file_probe(iden_path);
    struct file_ops *oops = file_probe(iovl_path);
    struct file_ops *o32ops = file_probe(iovl32_path);
    struct pic *iden = NULL, *iovl = NULL, *iovl32 = NULL;
    int rc = 0;

    if (!iops || strcmp(iops->name, "HEIF") ||
        !oops || strcmp(oops->name, "HEIF") ||
        !o32ops || strcmp(o32ops->name, "HEIF")) {
        printf("derived: probe failed\n");
        return -1;
    }
    iden = file_load(iops, iden_path, 0);
    if (!iden) {
        printf("%s: identity derived image did not decode\n", iden_path);
        rc = -1;
        goto out;
    }
    if (iden->width != 24 || iden->height != 24) {
        printf("%s: identity is %dx%d, expected 24x24\n", iden_path,
               iden->width, iden->height);
        rc = -1;
    } else if (check_pixel(iden_path, iden, 12, 12, 20, 40, 200, 128, 2) ||
               check_pixel(iden_path, iden, 0, 0, 20, 40, 200, 128, 2)) {
        rc = -1;
    }
    if (file_dequeue_pic()) {
        printf("%s: the primary identity item queued an extra frame\n",
               iden_path);
        rc = -1;
    }

    iovl = file_load(oops, iovl_path, 0);
    if (!iovl) {
        printf("%s: overlay derived image did not decode\n", iovl_path);
        rc = -1;
        goto out;
    }
    if (iovl->width != 40 || iovl->height != 36) {
        printf("%s: overlay is %dx%d, expected 40x36\n", iovl_path,
               iovl->width, iovl->height);
        rc = -1;
        goto out;
    }
    /* fill outside both children: (0,0) and the bottom right corner */
    if (check_pixel(iovl_path, iovl, 0, 0, 30, 90, 0, 128, 1) ||
        check_pixel(iovl_path, iovl, 39, 35, 30, 90, 0, 128, 1) ||
        /* child A alone at its top-left corner */
        check_pixel(iovl_path, iovl, 2, 3, 18, 39, 200, 255, 4) ||
        /* child B over the canvas fill */
        check_pixel(iovl_path, iovl, 30, 20, 143, 71, 13, 192, 4) ||
        /* child B over child A, straight-alpha source-over */
        check_pixel(iovl_path, iovl, 13, 13, 109, 51, 108, 255, 4) ||
        check_pixel(iovl_path, iovl, 20, 20, 109, 51, 108, 255, 4)) {
        rc = -1;
    }
    if (file_dequeue_pic()) {
        printf("%s: the primary overlay item queued an extra frame\n",
               iovl_path);
        rc = -1;
    }

    /* 32 bit fields, a child starting outside the canvas and one running
     * past its right and bottom edges. */
    iovl32 = file_load(o32ops, iovl32_path, 0);
    if (!iovl32) {
        printf("%s: 32 bit overlay did not decode\n", iovl32_path);
        rc = -1;
        goto out;
    }
    if (iovl32->width != 40 || iovl32->height != 36) {
        printf("%s: overlay is %dx%d, expected 40x36\n", iovl32_path,
               iovl32->width, iovl32->height);
        rc = -1;
        goto out;
    }
    if (check_pixel(iovl32_path, iovl32, 0, 0, 18, 39, 200, 255, 4) ||
        check_pixel(iovl32_path, iovl32, 20, 20, 30, 90, 0, 128, 1) ||
        check_pixel(iovl32_path, iovl32, 26, 26, 30, 90, 0, 128, 1) ||
        check_pixel(iovl32_path, iovl32, 35, 33, 143, 71, 13, 192, 4) ||
        check_pixel(iovl32_path, iovl32, 39, 35, 143, 71, 13, 192, 4)) {
        rc = -1;
    }
    if (file_dequeue_pic()) {
        printf("%s: the 32 bit overlay queued an extra frame\n",
               iovl32_path);
        rc = -1;
    }
    if (!rc) {
        printf("OK[hevc_derived]: iden and iovl compose as expected\n");
    }
out:
    if (iden) file_free(iops, iden);
    if (iovl) file_free(oops, iovl);
    if (iovl32) file_free(o32ops, iovl32);
    return rc;
}

/* Without pitm every top level picture is queued.  The iden item must be
 * decoded and the hvc1 item it references must not be queued as well. */
static int
test_no_primary_iden(void)
{
    const char *path = TEST_DATA_DIR "/hevc_iden_nopitm.heic";
    struct file_ops *ops = file_probe(path);
    struct pic *p, *q;
    int rc = 0;

    if (!ops || strcmp(ops->name, "HEIF")) {
        printf("%s: not detected as HEIF\n", path);
        return -1;
    }
    p = file_load(ops, path, 0);
    if (p) {
        printf("%s: returned a primary picture without a pitm\n", path);
        file_free(ops, p);
        rc = -1;
    }
    q = file_dequeue_pic();
    if (!q) {
        printf("%s: the iden item was not queued\n", path);
        return -1;
    }
    if (q->width != 24 || q->height != 24 ||
        check_pixel(path, q, 12, 12, 20, 40, 200, 128, 2)) {
        rc = -1;
    }
    if (file_dequeue_pic()) {
        printf("%s: the referenced item was queued as a second picture\n",
               path);
        rc = -1;
    }
    file_free(ops, q);
    if (!rc) {
        printf("OK[hevc_iden_nopitm]: iden decoded in the no-primary path\n");
    }
    return rc;
}

static uint8_t *
read_whole(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        return NULL;
    }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    rewind(f);
    uint8_t *d = n > 0 ? malloc((size_t)n) : NULL;
    if (d && fread(d, 1, (size_t)n, f) != (size_t)n) {
        free(d);
        d = NULL;
    }
    fclose(f);
    *len = d ? (size_t)n : 0;
    return d;
}

static struct pic *
load_heif(const char *path, struct file_ops **ops)
{
    *ops = file_probe(path);
    if (!*ops || strcmp((*ops)->name, "HEIF")) {
        printf("%s: not detected as HEIF\n", path);
        return NULL;
    }
    return file_load(*ops, path, 0);
}

/* heif_write_still wraps an Annex B stream; the .265 files hold the very
 * NAL units of the matching .heic sample (taken out of its hvcC and item),
 * so the rewrapped file has to decode to exactly the same pixels. */
static int
test_heif_write(void)
{
    static const struct {
        const char *name;
        int w, h, chroma, depth;
        const char *brand;
    } cases[] = {
        /* x265 with keyint=1 signals Main Intra, a format range
         * extensions profile, so even the 8 bit 4:2:0 sample is 'heix' */
        {"hevc_odd", 100, 62, 1, 8, "heix"},           /* conformance crop */
        {"hevc_tenbit_mono", 96, 96, 0, 10, "heix"},
    };
    int rc = 0;

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        char src[512], orig[512], out[512];
        snprintf(src, sizeof(src), "%s/%s.265", TEST_DATA_DIR, cases[i].name);
        snprintf(orig, sizeof(orig), "%s/%s.heic", TEST_DATA_DIR,
                 cases[i].name);
        snprintf(out, sizeof(out), "heif_write_%s.heic", cases[i].name);

        size_t len;
        uint8_t *annexb = read_whole(src, &len);
        if (!annexb) {
            printf("%s: cannot read\n", src);
            return -1;
        }
        struct heif_still s = {.annexb = annexb, .annexb_len = len};
        FILE *f = fopen(out, "wb");
        int wr = f ? heif_write_still(f, &s) : -errno;
        if (f) {
            fclose(f);
        }
        free(annexb);
        if (wr) {
            printf("%s: heif_write_still failed: %d\n", src, wr);
            return -1;
        }

        size_t flen;
        uint8_t *file = read_whole(out, &flen);
        if (!file || flen < 24 || memcmp(file + 4, "ftyp", 4) ||
            memcmp(file + 8, cases[i].brand, 4) ||
            memcmp(file + 16, "mif1", 4)) {
            printf("%s: wrong ftyp\n", out);
            free(file);
            return -1;
        }
        free(file);

        struct file_ops *ops_a, *ops_b;
        struct pic *a = load_heif(orig, &ops_a);
        struct pic *b = load_heif(out, &ops_b);
        if (!a || !b) {
            printf("%s: did not decode\n", a ? out : orig);
            rc = -1;
        } else if (b->width != cases[i].w || b->height != cases[i].h ||
                   a->width != b->width || a->height != b->height ||
                   a->pitch != b->pitch || a->format != b->format ||
                   a->depth != b->depth) {
            printf("%s: decoded as %dx%d pitch %d, the original %dx%d "
                   "pitch %d\n", out, b->width, b->height, b->pitch,
                   a->width, a->height, a->pitch);
            rc = -1;
        } else if (memcmp(a->pixels, b->pixels,
                          (size_t)a->pitch * a->height)) {
            printf("%s: pixels differ from %s\n", out, orig);
            rc = -1;
        }
        if (a) {
            file_free(ops_a, a);
        }
        if (b) {
            file_free(ops_b, b);
        }
        remove(out);
        if (rc) {
            return rc;
        }

        /* the SPS fields hvcC, ispe and pixi are built from */
        annexb = read_whole(src, &len);
        const uint8_t *sps = NULL;
        size_t sps_len = 0;
        for (size_t k = 0; annexb && k + 4 < len; k++) {
            if (annexb[k] == 0 && annexb[k + 1] == 0 && annexb[k + 2] == 1 &&
                ((annexb[k + 3] >> 1) & 0x3F) == 33) {
                size_t e = k + 3;
                while (e + 3 <= len && !(annexb[e] == 0 &&
                       annexb[e + 1] == 0 && annexb[e + 2] == 1)) {
                    e++;
                }
                sps = annexb + k + 3;
                sps_len = (e + 3 <= len ? e : len) - (k + 3);
                break;
            }
        }
        struct heif_sps_info info;
        if (!sps || heif_parse_sps(sps, sps_len, &info) ||
            info.width != cases[i].w || info.height != cases[i].h ||
            info.chroma_format_idc != cases[i].chroma ||
            info.bit_depth_luma != cases[i].depth ||
            info.max_sub_layers != 1) {
            printf("%s: SPS parsed wrong\n", src);
            free(annexb);
            return -1;
        }

        /* no SPS, or a slice that is not IRAP, is not an image item */
        FILE *nul = tmpfile();
        uint8_t *bad = malloc(len);
        if (!nul || !bad) {
            free(annexb);
            free(bad);
            if (nul) {
                fclose(nul);
            }
            return -1;
        }
        memcpy(bad, annexb, len);
        bad[sps - annexb] = (uint8_t)((bad[sps - annexb] & 0x81) | (63 << 1));
        struct heif_still bs = {.annexb = bad, .annexb_len = len};
        int no_sps = heif_write_still(nul, &bs);
        memcpy(bad, annexb, len);
        for (size_t k = 0; k + 4 < len; k++) {
            if (bad[k] == 0 && bad[k + 1] == 0 && bad[k + 2] == 1 &&
                ((bad[k + 3] >> 1) & 0x3F) < 32) {
                bad[k + 3] = (uint8_t)((bad[k + 3] & 0x81) | (1 << 1));
                break;
            }
        }
        int trail = heif_write_still(nul, &bs);
        long wrote = ftell(nul);
        fclose(nul);
        free(bad);
        free(annexb);
        if (no_sps != -EINVAL || trail != -EINVAL || wrote != 0) {
            printf("%s: bad streams gave %d, %d, wrote %ld bytes\n", src,
                   no_sps, trail, wrote);
            return -1;
        }
    }
    return 0;
}

int main(void)
{
    vlog_init();
    vlog_set_global_level(VLOG_DEBUG);
    file_ops_init();
    if (test_crop()) {
        return -1;
    }
    if (test_sei_nal()) {
        return -1;
    }
    if (test_bad_nal()) {
        return -1;
    }
    if (test_conversion_bounds()) {
        return -1;
    }
    if (test_color_matrix()) {
        return -1;
    }
    if (test_dst_scalar()) {
        return -1;
    }
    if (test_real_samples()) {
        return -1;
    }
    if (test_heif_write()) {
        return -1;
    }
    if (test_no_primary_thumbnail()) {
        return -1;
    }
    if (test_unsupported_method()) {
        return -1;
    }
    if (test_animation()) {
        return -1;
    }
    if (test_animation_alpha()) {
        return -1;
    }
    if (test_animation_variants()) {
        return -1;
    }
    if (test_animation_primary()) {
        return -1;
    }
    if (test_animation_inter()) {
        return -1;
    }
    if (test_colr_fallback()) {
        return -1;
    }
    if (test_derived_images()) {
        return -1;
    }
    if (test_no_primary_iden()) {
        return -1;
    }
    return 0;
}

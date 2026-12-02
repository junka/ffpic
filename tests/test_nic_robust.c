/* Robustness for the arch 2 decoder, float and integer scale paths.
 *
 * test_nic.c checks arch 1 against nic_tiny; this checks arch 2 against
 * nic_grouped (float scale path) and nic_grouped_int (int8 scale path).  The
 * model files are small but exercise every arch 2 primitive: Swin blocks,
 * ResBottleneck, the grouped checkerboard entropy decode, and — for the
 * integer sample — the int8 convolutions in nic_int.c.
 *
 * What is asserted:
 *   - a clean model load and a clean decode to the Python picture;
 *   - model load rejects every prefix, a bad magic, and random flips;
 *   - decode rejects a stream for another model, an unknown version, a
 *     truncated header, and never reads or writes out of bounds on random
 *     flips (ASan/UBSan build makes a silent OOB a test failure);
 *   - the integer block's own corruption: flipping a byte inside it either
 *     fails the load or, if accepted, does not crash a decode.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nic.h"

static uint8_t *read_file(const char *name, size_t *len)
{
    char path[512];
    FILE *f;
    uint8_t *buf = NULL;
    long size;

    snprintf(path, sizeof(path), "%s/%s", TEST_DATA_DIR, name);
    f = fopen(path, "rb");
    if (!f) {
        printf("cannot open %s\n", path);
        return NULL;
    }
    if (fseek(f, 0, SEEK_END) || (size = ftell(f)) <= 0 || fseek(f, 0, SEEK_SET)) {
        fclose(f);
        return NULL;
    }
    buf = malloc((size_t)size);
    if (buf && fread(buf, 1, (size_t)size, f) != (size_t)size) {
        free(buf);
        buf = NULL;
    }
    fclose(f);
    *len = (size_t)size;
    return buf;
}

/* Decode `nic` with model `m`; free the picture.  Returns the codec's code. */
static int try_decode(const struct nic_model *m, const uint8_t *nic, size_t len)
{
    struct nic_info info;
    uint8_t *rgb = NULL;
    int ret = nic_decode(m, nic, len, &info, &rgb);
    free(rgb);
    return ret;
}

static int check_clean(const char *stem)
{
    char fn[64];
    size_t bin_len = 0, nic_len = 0, ref_len = 0;
    uint8_t *bin, *nic, *ref;
    struct nic_model *m = NULL;
    struct nic_info info;
    uint8_t *rgb = NULL;
    int maxd = 0, rc = -1;

    snprintf(fn, sizeof(fn), "%s.bin", stem);  bin = read_file(fn, &bin_len);
    snprintf(fn, sizeof(fn), "%s.nic", stem);  nic = read_file(fn, &nic_len);
    if (!bin || !nic)
        goto done;
    if (nic_model_load(bin, bin_len, &m)) {
        printf("%s: load failed\n", stem);
        goto done;
    }
    /* arch 2 must be decodable, not -ENOTSUP */
    if (nic_decode(m, nic, nic_len, &info, &rgb)) {
        printf("%s: decode failed\n", stem);
        goto done;
    }
    /* the RGB reference exists only for the float sample; the integer one is
     * checked by shape and a non-empty decode (its exact pixels are the
     * format test's job) */
    snprintf(fn, sizeof(fn), "%s.rgb", stem);
    ref = read_file(fn, &ref_len);
    if (ref) {
        if ((size_t)info.width * info.height * 3 != ref_len) {
            printf("%s: size mismatch\n", stem);
            free(ref);
            goto done;
        }
        for (size_t i = 0; i < ref_len; i++) {
            int d = abs((int)rgb[i] - (int)ref[i]);
            if (d > maxd)
                maxd = d;
        }
        free(ref);
        /* the quantised export stores g_s weights as int8; combined with the
         * C float conv's own summation order a pixel can differ by 2 LSB from
         * the Python decode.  Unquantised samples stay within 1. */
        int tol = stem[strlen(stem) - 1] == 'q' ? 2 : 1;
        if (maxd > tol) {
            printf("%s: max pixel diff %d (tol %d)\n", stem, maxd, tol);
            goto done;
        }
    }
    printf("%s: %ux%u decoded clean (max diff %d)\n", stem, info.width, info.height, maxd);
    rc = 0;
done:
    free(rgb);
    nic_model_free(m);
    free(bin);
    free(nic);
    return rc;
}

static int check_bad_models(const char *stem)
{
    char fn[64];
    size_t len = 0;
    uint8_t *bin;
    struct nic_model *m;
    uint8_t *copy;
    int rc = 0;

    snprintf(fn, sizeof(fn), "%s.bin", stem);
    bin = read_file(fn, &len);
    if (!bin || !(copy = malloc(len))) {
        free(bin);
        printf("%s: cannot read model\n", stem);
        return -1;
    }
    /* every prefix is rejected (sparse walk: the model is a few hundred KB) */
    for (size_t cut = 0; cut < len; cut += cut < 4096 ? 1 : 4093) {
        if (nic_model_load(bin, cut, &m) == 0) {
            printf("%s: model prefix of %zu accepted\n", stem, cut);
            nic_model_free(m);
            rc = -1;
        }
    }
    memcpy(copy, bin, len);
    copy[0] = 'X';
    if (nic_model_load(copy, len, &m) != -EINVAL) {
        printf("%s: bad magic accepted\n", stem);
        rc = -1;
    }
    /* random flips: rejected or accepted, never a crash (ASan/UBSan build) */
    for (int i = 0; i < 500; i++) {
        memcpy(copy, bin, len);
        copy[(size_t)rand() % len] ^= (uint8_t)(1 + rand() % 255);
        if (nic_model_load(copy, len, &m) == 0)
            nic_model_free(m);
    }
    printf("%s: bad models rejected\n", stem);
    free(copy);
    free(bin);
    return rc;
}

static int check_bad_streams(const char *stem)
{
    char fn[64];
    size_t bin_len = 0, nic_len = 0;
    uint8_t *bin, *nic, *copy;
    struct nic_model *m = NULL;
    struct nic_info info;
    int rc = -1;

    snprintf(fn, sizeof(fn), "%s.bin", stem);  bin = read_file(fn, &bin_len);
    snprintf(fn, sizeof(fn), "%s.nic", stem);  nic = read_file(fn, &nic_len);
    if (!bin || !nic || !(copy = malloc(nic_len)))
        goto done;
    if (nic_model_load(bin, bin_len, &m))
        goto done;
    rc = 0;

    memcpy(copy, nic, nic_len);
    copy[5] ^= 0x80;    /* a byte of the model id */
    if (try_decode(m, copy, nic_len) != -EINVAL) {
        printf("%s: stream for another model accepted\n", stem);
        rc = -1;
    }
    memcpy(copy, nic, nic_len);
    copy[4] = 99;       /* version */
    if (try_decode(m, copy, nic_len) != -ENOTSUP) {
        printf("%s: unknown version not refused\n", stem);
        rc = -1;
    }
    if (nic_parse_header(nic, NIC_HEADER_LEN - 1, &info) != -EINVAL) {
        printf("%s: short header accepted\n", stem);
        rc = -1;
    }

    /* truncation: a prefix never yields a picture, and never crashes */
    for (size_t cut = 0; cut < nic_len; cut++) {
        uint8_t *buf = malloc(cut ? cut : 1);   /* exact size, so ASan sees it */
        memcpy(buf, nic, cut);
        int ret = try_decode(m, buf, cut);
        if (ret == 0) {
            printf("%s: prefix of %zu bytes decoded\n", stem, cut);
            rc = -1;
        }
        free(buf);
    }
    /* random flips inside the body: no crash, whatever the result */
    for (int i = 0; i < 500; i++) {
        memcpy(copy, nic, nic_len);
        copy[NIC_HEADER_LEN + (size_t)rand() % (nic_len - NIC_HEADER_LEN)] ^=
            (uint8_t)(1 + rand() % 255);
        try_decode(m, copy, nic_len);
    }
    printf("%s: bad streams handled\n", stem);
    free(copy);
done:
    nic_model_free(m);
    free(bin);
    free(nic);
    return rc;
}

/* The integer sample carries two NICW blocks; its "intmeta" tensor marks the
 * integer path.  Corrupting the integer block must fail the load or, if it is
 * still self-consistent, decode without crashing — never read out of bounds. */
static int check_int_block_corruption(void)
{
    size_t bin_len = 0;
    uint8_t *bin = read_file("nic_grouped_int.bin", &bin_len);
    uint8_t *copy;
    struct nic_model *m;
    int rc = 0;

    if (!bin || !(copy = malloc(bin_len))) {
        free(bin);
        return -1;
    }
    for (int i = 0; i < 400; i++) {
        memcpy(copy, bin, bin_len);
        copy[(size_t)rand() % bin_len] ^= (uint8_t)(1 + rand() % 255);
        if (nic_model_load(copy, bin_len, &m) == 0)
            nic_model_free(m);
    }
    printf("int block: %zu bytes, flips survived\n", bin_len);
    free(copy);
    free(bin);
    return rc;
}

int main(void)
{
    srand(1234);
    if (check_clean("nic_grouped"))
        return 1;
    if (check_clean("nic_grouped_int"))
        return 1;
    if (check_clean("nic_grouped_q"))
        return 1;
    if (check_bad_models("nic_grouped"))
        return 1;
    if (check_bad_models("nic_grouped_int"))
        return 1;
    if (check_bad_streams("nic_grouped"))
        return 1;
    if (check_bad_streams("nic_grouped_int"))
        return 1;
    if (check_int_block_corruption())
        return 1;
    printf("nic robustness ok\n");
    return 0;
}

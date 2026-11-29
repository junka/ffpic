/* coding/nic.c against python/nic: tests/data/nic_tiny.{bin,nic,rgb} come
 * from tests/gen_nic_samples.py.  The C decoder must load the model, accept
 * the stream (its header carries the model id Python computed) and give
 * back the Python decoder's picture.  h_s and g_s run in floating point with
 * a different summation order, so a pixel may round the other way; anything
 * more means the rANS streams desynchronised.  Also SHA-256 vectors, damaged
 * models and damaged streams. */

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nic.h"
#include "sha256.h"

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
    if (fseek(f, 0, SEEK_END) == 0 && (size = ftell(f)) > 0 && fseek(f, 0, SEEK_SET) == 0) {
        buf = malloc((size_t)size);
        if (buf && fread(buf, 1, (size_t)size, f) != (size_t)size) {
            free(buf);
            buf = NULL;
        }
        *len = (size_t)size;
    }
    fclose(f);
    return buf;
}

static int hex_eq(const uint8_t *d, const char *hex)
{
    char s[2 * SHA256_DIGEST_LEN + 1];
    for (int i = 0; i < SHA256_DIGEST_LEN; i++)
        snprintf(s + 2 * i, 3, "%02x", d[i]);
    return strcmp(s, hex) == 0;
}

static int test_sha256(void)
{
    static const char two_blocks[] =
        "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    uint8_t d[SHA256_DIGEST_LEN];
    uint8_t *mil = malloc(1000000);

    if (!mil)
        return -1;
    sha256((const uint8_t *)"", 0, d);
    if (!hex_eq(d, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"))
        goto fail;
    sha256((const uint8_t *)"abc", 3, d);
    if (!hex_eq(d, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"))
        goto fail;
    sha256((const uint8_t *)two_blocks, strlen(two_blocks), d);
    if (!hex_eq(d, "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1"))
        goto fail;
    memset(mil, 'a', 1000000);
    sha256(mil, 1000000, d);
    if (!hex_eq(d, "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0"))
        goto fail;
    free(mil);
    return 0;
fail:
    free(mil);
    return -1;
}

static int test_decode(const struct nic_model *m, const uint8_t *nic, size_t nic_len,
                       const uint8_t *ref, size_t ref_len)
{
    struct nic_info info;
    uint8_t *rgb;
    size_t off = 0;
    int maxd = 0, ret;

    ret = nic_decode(m, nic, nic_len, &info, &rgb);
    if (ret) {
        printf("decode failed: %d\n", ret);
        return -1;
    }
    if ((size_t)info.width * info.height * 3 != ref_len) {
        printf("decoded %ux%u, reference has %zu bytes\n", info.width, info.height, ref_len);
        free(rgb);
        return -1;
    }
    for (size_t i = 0; i < ref_len; i++) {
        int d = abs((int)rgb[i] - (int)ref[i]);
        off += d != 0;
        maxd = d > maxd ? d : maxd;
    }
    free(rgb);
    printf("decode %ux%u: %zu of %zu samples differ, max %d\n",
           info.width, info.height, off, ref_len, maxd);
    return maxd <= 1 ? 0 : -1;
}

static int test_bad_models(const uint8_t *bin, size_t len)
{
    struct nic_model *m;
    uint8_t *copy = malloc(len);
    int rc = 0;

    if (!copy)
        return -1;
    /* every prefix is rejected; a sparse walk keeps it quick */
    for (size_t cut = 0; cut < len; cut += cut < 4096 ? 1 : 997) {
        if (nic_model_load(bin, cut, &m) == 0) {
            printf("model prefix of %zu bytes accepted\n", cut);
            nic_model_free(m);
            rc = -1;
        }
    }
    memcpy(copy, bin, len);
    copy[0] = 'X';
    if (nic_model_load(copy, len, &m) != -EINVAL)
        rc = -1;
    /* the last CDF entry of the gc tables is RANS_TOTAL; break it */
    memcpy(copy, bin, len);
    copy[len - 4] ^= 1;
    if (nic_model_load(copy, len, &m) != -EINVAL) {
        printf("broken CDF accepted\n");
        rc = -1;
    }
    /* random byte flips: rejected or accepted, never out of bounds */
    for (int i = 0; i < 300; i++) {
        memcpy(copy, bin, len);
        copy[(size_t)rand() % len] ^= (uint8_t)(1 + rand() % 255);
        if (nic_model_load(copy, len, &m) == 0)
            nic_model_free(m);
    }
    free(copy);
    return rc;
}

static int test_bad_streams(const struct nic_model *m, const uint8_t *nic, size_t len)
{
    struct nic_info info;
    uint8_t *rgb, *copy = malloc(len);
    int rc = 0;

    if (!copy)
        return -1;
    memcpy(copy, nic, len);
    copy[5] ^= 0x80;    /* model id */
    if (nic_decode(m, copy, len, &info, &rgb) != -EINVAL) {
        printf("stream for another model accepted\n");
        rc = -1;
    }
    memcpy(copy, nic, len);
    copy[4] = 2;        /* version */
    if (nic_decode(m, copy, len, &info, &rgb) != -ENOTSUP)
        rc = -1;
    if (nic_parse_header(nic, NIC_HEADER_LEN - 1, &info) != -EINVAL)
        rc = -1;

    /* truncation inside the header or the z stream must fail; inside the
     * y stream the last symbols may still decode, so only demand safety */
    for (size_t cut = 0; cut < len; cut++) {
        uint8_t *buf = malloc(cut ? cut : 1);   /* exact size for ASan */
        int ret;
        memcpy(buf, nic, cut);
        ret = nic_decode(m, buf, cut, &info, &rgb);
        if (ret == 0)
            free(rgb);
        if (ret == 0 && cut < NIC_HEADER_LEN + 4) {
            printf("prefix of %zu bytes decoded\n", cut);
            rc = -1;
        }
        free(buf);
    }
    for (int i = 0; i < 300; i++) {
        memcpy(copy, nic, len);
        copy[NIC_HEADER_LEN + (size_t)rand() % (len - NIC_HEADER_LEN)] ^= (uint8_t)(1 + rand() % 255);
        if (nic_decode(m, copy, len, &info, &rgb) == 0)
            free(rgb);
    }
    free(copy);
    return rc;
}

int main(void)
{
    size_t bin_len = 0, nic_len = 0, ref_len = 0;
    uint8_t *bin = read_file("nic_tiny.bin", &bin_len);
    uint8_t *nic = read_file("nic_tiny.nic", &nic_len);
    uint8_t *ref = read_file("nic_tiny.rgb", &ref_len);
    struct nic_model *m = NULL;
    int N, M, rc = -1;

    srand(1);
    if (test_sha256()) {
        printf("sha256 failed\n");
        goto done;
    }
    printf("sha256 done\n");
    if (!bin || !nic || !ref)
        goto done;
    if (nic_model_load(bin, bin_len, &m)) {
        printf("model load failed\n");
        goto done;
    }
    nic_model_channels(m, &N, &M);
    printf("model N=%d M=%d loaded\n", N, M);
    if (test_decode(m, nic, nic_len, ref, ref_len))
        goto done;
    if (test_bad_models(bin, bin_len))
        goto done;
    printf("bad models done\n");
    if (test_bad_streams(m, nic, nic_len))
        goto done;
    printf("bad streams done\n");
    rc = 0;
done:
    nic_model_free(m);
    free(bin);
    free(nic);
    free(ref);
    return rc;
}

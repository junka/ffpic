/* Arch 1: the mean-scale hyperprior.  The shared .bin parsing, conv / GDN /
 * sub-pixel primitives and entropy tables live in nic_common.c; arch 2 is in
 * nic_grouped.c.  This file keeps the public entry points (nic.h). */
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nic_internal.h"
#include "rans.h"
#include "sha256.h"

/* --------------------------------------------------------------- model */

void
nic_model_free(struct nic_model *m)
{
    if (!m)
        return;
    for (int i = 0; i < 3; i++) {
        nic_free_conv(&m->hs[i]);
        free(m->igdn[i].beta);
        free(m->igdn[i].gamma);
    }
    for (int i = 0; i < 4; i++)
        nic_free_conv(&m->gs[i]);
    nic_grouped_free(m);
    if (m->has_int_net)
        nic_int_free(&m->int_net);
    free(m->eb_medians);
    nic_free_tables(&m->eb);
    free(m->scales);
    nic_free_tables(&m->gc);
    free(m);
}

int
nic_model_load(const uint8_t *buf, size_t len, struct nic_model **out)
{
    static const char *const gs_names[4] = {"g_s.0.0", "g_s.2.0", "g_s.4.0", "g_s.6.0"};
    static const char *const gdn_names[3] = {"g_s.1", "g_s.3", "g_s.5"};
    struct tensor_dir *dir;
    struct nic_model *m;
    const struct tensor *t;
    int N, M, H, ret;

    *out = NULL;
    if (!buf)
        return -EINVAL;
    dir = malloc(sizeof(*dir));
    m = calloc(1, sizeof(*m));
    if (!dir || !m) {
        free(dir);
        free(m);
        return -ENOMEM;
    }
    ret = nic_parse_dir(buf, len, dir);
    if (ret)
        goto fail;

    ret = -EINVAL;
    t = nic_find(dir, "meta", DT_I32, 1, NULL);
    if (!t || t->count < 3)
        goto fail;
    m->arch = (int32_t)nic_rd_le32(t->data);
    N = (int32_t)nic_rd_le32(t->data + 4);
    M = (int32_t)nic_rd_le32(t->data + 8);
    if (N < 2 || N > NIC_MAX_CH || M < 1 || M > NIC_MAX_CH)
        goto fail;
    m->N = N;
    m->M = M;

    if (m->arch == NIC_ARCH_GROUPED) {
        /* arch 2: its own weights, entropy tables, then the id over the .bin */
        ret = nic_grouped_load(dir, m, (const int32_t *)t->data, (int)t->count);
        if (ret)
            goto fail;
        if (nic_int_present(dir)) {
            if ((ret = nic_int_load(dir, &m->int_net)))
                goto fail;
            m->has_int_net = 1;
        }
        nic_set_id(m, buf, len);
        free(dir);
        *out = m;
        return 0;
    }
    if (m->arch != NIC_ARCH_MEAN_SCALE || t->count != 3)
        goto fail;
    H = N * 3 / 2;

    if ((ret = nic_load_conv(dir, "h_s.0.0", 4 * N, N, 3, &m->hs[0])) ||
        (ret = nic_load_conv(dir, "h_s.2.0", 4 * H, N, 3, &m->hs[1])) ||
        (ret = nic_load_conv(dir, "h_s.4", 2 * M, H, 3, &m->hs[2])))
        goto fail;
    for (int i = 0; i < 4; i++) {
        int cin = i == 0 ? M : N, cout = i == 3 ? 3 : N;
        if ((ret = nic_load_conv(dir, gs_names[i], 4 * cout, cin, 3, &m->gs[i])))
            goto fail;
    }
    for (int i = 0; i < 3; i++) {
        if ((ret = nic_load_gdn(dir, gdn_names[i], N, &m->igdn[i])))
            goto fail;
    }
    if ((ret = nic_load_entropy(dir, m)))
        goto fail;

    nic_set_id(m, buf, len);
    free(dir);
    *out = m;
    return 0;
fail:
    free(dir);
    nic_model_free(m);
    return ret;
}

void
nic_set_id(struct nic_model *m, const uint8_t *buf, size_t len)
{
    uint8_t digest[SHA256_DIGEST_LEN];
    sha256(buf, len, digest);
    memcpy(m->id, digest, NIC_ID_LEN);
}

const uint8_t *
nic_model_id(const struct nic_model *m)
{
    return m->id;
}

int
nic_model_channels(const struct nic_model *m, int *N, int *M)
{
    *N = m->N;
    *M = m->M;
    return 0;
}

int
nic_model_arch(const struct nic_model *m)
{
    return m->arch;
}

/* ------------------------------------------------------------- decode */

static uint32_t
rd_be32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

int
nic_parse_header(const uint8_t *buf, size_t len, struct nic_info *info)
{
    if (!buf || len < NIC_STREAM_HEADER_LEN ||
        memcmp(buf, NIC_STREAM_MAGIC, NIC_STREAM_MAGIC_LEN))
        return -EINVAL;
    info->version = buf[NIC_STREAM_OFF_VERSION];
    memcpy(info->model_id, buf + NIC_STREAM_OFF_ID, NIC_ID_LEN);
    info->width = rd_be32(buf + NIC_STREAM_OFF_WIDTH);
    info->height = rd_be32(buf + NIC_STREAM_OFF_HEIGHT);
    info->rate_idx = buf[NIC_STREAM_OFF_RATE];
    info->z_len = rd_be32(buf + NIC_STREAM_OFF_ZLEN);
    if (info->version != NIC_STREAM_VERSION)
        return -ENOTSUP;
    if (info->width == 0 || info->height == 0 || info->width > NIC_MAX_DIM ||
        info->height > NIC_MAX_DIM ||
        (uint64_t)info->width * info->height > NIC_MAX_PIXELS ||
        info->z_len > len - NIC_STREAM_HEADER_LEN)
        return -EINVAL;
    return 0;
}

/* g_s from y_hat (M x yh x yw) to cropped, rounded RGB */
static int
synthesize(const struct nic_model *m, float *y_hat, int yh, int yw,
           uint32_t width, uint32_t height, uint8_t *rgb)
{
    int H = yh, W = yw;
    float *x = y_hat, *next;
    size_t plane;

    for (int i = 0; i < 4; i++) {
        next = nic_subpel(&m->gs[i], x, &H, &W);
        if (x != y_hat)
            free(x);
        x = next;
        if (!x)
            return -ENOMEM;
        if (i < 3 && nic_igdn(&m->igdn[i], x, (size_t)H * W)) {
            free(x);
            return -ENOMEM;
        }
    }
    plane = (size_t)H * W;
    for (uint32_t r = 0; r < height; r++) {
        for (uint32_t c = 0; c < width; c++) {
            for (int k = 0; k < 3; k++) {
                float v = x[k * plane + (size_t)r * W + c];
                v = v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v);
                rgb[((size_t)r * width + c) * 3 + k] = (uint8_t)rintf(v * 255.0f);
            }
        }
    }
    free(x);
    return 0;
}

static int
decode_mean_scale(const struct nic_model *m, const struct nic_info *info,
                  const uint8_t *body, size_t body_len, uint8_t *out)
{
    struct rans_dec dec;
    float *z_hat = NULL, *t1 = NULL, *t2 = NULL, *ms = NULL, *y_hat = NULL;
    int hp, wp, zh, zw, yh, yw, H, W, ret;
    size_t zplane, yplane;

    hp = (int)((info->height + NIC_ALIGN - 1) / NIC_ALIGN * NIC_ALIGN);
    wp = (int)((info->width + NIC_ALIGN - 1) / NIC_ALIGN * NIC_ALIGN);
    zh = hp / 64;
    zw = wp / 64;
    yh = hp / 16;
    yw = wp / 16;
    zplane = (size_t)zh * zw;
    yplane = (size_t)yh * yw;

    ret = -ENOMEM;
    z_hat = malloc((size_t)m->N * zplane * sizeof(float));
    if (!z_hat)
        goto done;

    ret = rans_dec_init(&dec, body, info->z_len);
    if (ret)
        goto done;
    for (int c = 0; c < m->N; c++) {
        for (size_t i = 0; i < zplane; i++) {
            int32_t s;
            ret = rans_dec_symbol(&dec, m->eb.cdf[c], m->eb.n[c], &s);
            if (ret)
                goto done;
            z_hat[c * zplane + i] = (float)((int64_t)s + m->eb.offsets[c]) + m->eb_medians[c];
        }
    }

    ret = -ENOMEM;
    H = zh;
    W = zw;
    t1 = nic_subpel(&m->hs[0], z_hat, &H, &W);
    if (!t1)
        goto done;
    nic_relu(t1, (size_t)m->N * H * W);
    t2 = nic_subpel(&m->hs[1], t1, &H, &W);
    if (!t2)
        goto done;
    nic_relu(t2, (size_t)m->hs[1].cout / 4 * H * W);
    ms = malloc((size_t)2 * m->M * yplane * sizeof(float));
    y_hat = malloc((size_t)m->M * yplane * sizeof(float));
    if (!ms || !y_hat)
        goto done;
    nic_conv2d(&m->hs[2], t2, yh, yw, ms);

    /* channels 0..M-1 are the means, M..2M-1 the scales */
    ret = rans_dec_init(&dec, body + info->z_len, body_len - info->z_len);
    if (ret)
        goto done;
    for (size_t i = 0; i < (size_t)m->M * yplane; i++) {
        float scale = ms[(size_t)m->M * yplane + i];
        int idx = 0;
        int32_t q;
        for (int k = 0; k < m->gc.count - 1; k++)
            idx += scale > m->scales[k];
        ret = rans_dec_symbol(&dec, m->gc.cdf[idx], m->gc.n[idx], &q);
        if (ret)
            goto done;
        y_hat[i] = (float)((int64_t)q + m->gc.offsets[idx]) + ms[i];
    }

    ret = synthesize(m, y_hat, yh, yw, info->width, info->height, out);
done:
    free(z_hat);
    free(t1);
    free(t2);
    free(ms);
    free(y_hat);
    return ret;
}

int
nic_decode(const struct nic_model *m, const uint8_t *buf, size_t len,
           struct nic_info *info, uint8_t **rgb)
{
    uint8_t *out;
    int ret;

    *rgb = NULL;
    ret = nic_parse_header(buf, len, info);
    if (ret)
        return ret;
    if (memcmp(info->model_id, m->id, NIC_ID_LEN))
        return -EINVAL;

    out = malloc((size_t)info->width * info->height * 3);
    if (!out)
        return -ENOMEM;

    if (m->arch == NIC_ARCH_MEAN_SCALE)
        ret = decode_mean_scale(m, info, buf + NIC_STREAM_HEADER_LEN,
                                len - NIC_STREAM_HEADER_LEN, out);
    else if (m->arch == NIC_ARCH_GROUPED)
        ret = nic_grouped_decode(m, info, buf + NIC_STREAM_HEADER_LEN,
                                 len - NIC_STREAM_HEADER_LEN, out);
    else
        ret = -ENOTSUP;

    if (ret)
        free(out);
    else
        *rgb = out;
    return ret;
}

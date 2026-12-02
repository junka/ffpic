#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nic.h"
#include "nic_format.h"
#include "rans.h"
#include "sha256.h"

#define NIC_MAX_CH          1024
#define NIC_MAX_TENSORS     256
#define NIC_MAX_NDIM        4
#define NIC_ALIGN           64

enum { DT_F32 = NIC_DT_F32, DT_I32 = NIC_DT_I32 };

struct nic_conv {
    int cout, cin, k;
    float *w, *b;
};

struct nic_gdn {
    int ch;
    float *beta, *gamma;
};

/* count tables, each a CDF of n[i] + 2 entries inside one allocation */
struct nic_tables {
    int count;
    int32_t *offsets;
    int *n;
    const uint32_t **cdf;
    uint32_t *store;
};

struct nic_model {
    int arch;
    int N, M;
    uint8_t id[NIC_ID_LEN];
    struct nic_conv hs[3];      /* subpel, subpel, plain */
    struct nic_conv gs[4];      /* all subpel */
    struct nic_gdn igdn[3];
    float *eb_medians;
    struct nic_tables eb;
    float *scales;
    struct nic_tables gc;
};

/* ---------------------------------------------------------------- .bin */

struct tensor {
    char name[64];
    int dtype, ndim;
    uint32_t dims[NIC_MAX_NDIM];
    size_t count;
    const uint8_t *data;
};

struct tensor_dir {
    struct tensor t[NIC_MAX_TENSORS];
    int count;
};

static uint32_t
rd_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static int
parse_dir(const uint8_t *buf, size_t len, struct tensor_dir *dir)
{
    size_t pos = 12;
    uint32_t count;

    if (len < NIC_MODEL_HEADER_LEN || memcmp(buf, NIC_MODEL_MAGIC, 4) ||
        rd_le32(buf + 4) != NIC_MODEL_VERSION)
        return -EINVAL;
    count = rd_le32(buf + 8);
    if (count > NIC_MAX_TENSORS)
        return -EINVAL;
    for (uint32_t i = 0; i < count; i++) {
        struct tensor *t = &dir->t[i];
        size_t nlen, bytes;

        if (len - pos < 2)
            return -EINVAL;
        nlen = (size_t)buf[pos] | (size_t)buf[pos + 1] << 8;
        pos += 2;
        if (nlen == 0 || nlen >= sizeof(t->name) || len - pos < nlen + 2)
            return -EINVAL;
        memcpy(t->name, buf + pos, nlen);
        t->name[nlen] = '\0';
        pos += nlen;
        t->dtype = buf[pos];
        t->ndim = buf[pos + 1];
        pos += 2;
        if ((t->dtype != DT_F32 && t->dtype != DT_I32) || t->ndim < 1 ||
            t->ndim > NIC_MAX_NDIM || len - pos < (size_t)t->ndim * 4)
            return -EINVAL;
        t->count = 1;
        for (int d = 0; d < t->ndim; d++) {
            t->dims[d] = rd_le32(buf + pos);
            pos += 4;
            if (t->dims[d] == 0 || t->dims[d] > (1u << 28) / t->count)
                return -EINVAL;
            t->count *= t->dims[d];
        }
        bytes = t->count * 4;
        if (len - pos < bytes)
            return -EINVAL;
        t->data = buf + pos;
        pos += bytes;
    }
    dir->count = (int)count;
    return pos == len ? 0 : -EINVAL;
}

/* the tensor called name with exactly the given type and shape */
static const struct tensor *
find(const struct tensor_dir *dir, const char *name, int dtype, int ndim, const uint32_t *dims)
{
    for (int i = 0; i < dir->count; i++) {
        const struct tensor *t = &dir->t[i];
        if (strcmp(t->name, name))
            continue;
        if (t->dtype != dtype || t->ndim != ndim)
            return NULL;
        for (int d = 0; d < ndim; d++) {
            if (dims && t->dims[d] != dims[d])
                return NULL;
        }
        return t;
    }
    return NULL;
}

static float *
copy_f32(const struct tensor *t)
{
    float *f = malloc(t->count * sizeof(*f));
    if (!f)
        return NULL;
    for (size_t i = 0; i < t->count; i++) {
        uint32_t u = rd_le32(t->data + 4 * i);
        memcpy(&f[i], &u, 4);
    }
    return f;
}

static int32_t *
copy_i32(const struct tensor *t)
{
    int32_t *v = malloc(t->count * sizeof(*v));
    if (!v)
        return NULL;
    for (size_t i = 0; i < t->count; i++)
        v[i] = (int32_t)rd_le32(t->data + 4 * i);
    return v;
}

static int
load_conv(const struct tensor_dir *dir, const char *prefix, int cout, int cin, int k,
          struct nic_conv *cv)
{
    char name[64];
    uint32_t wd[4] = {(uint32_t)cout, (uint32_t)cin, (uint32_t)k, (uint32_t)k};
    uint32_t bd[1] = {(uint32_t)cout};
    const struct tensor *w, *b;

    snprintf(name, sizeof(name), "%s.weight", prefix);
    w = find(dir, name, DT_F32, 4, wd);
    snprintf(name, sizeof(name), "%s.bias", prefix);
    b = find(dir, name, DT_F32, 1, bd);
    if (!w || !b)
        return -EINVAL;
    cv->cout = cout;
    cv->cin = cin;
    cv->k = k;
    cv->w = copy_f32(w);
    cv->b = copy_f32(b);
    return cv->w && cv->b ? 0 : -ENOMEM;
}

static int
load_gdn(const struct tensor_dir *dir, const char *prefix, int ch, struct nic_gdn *g)
{
    char name[64];
    uint32_t d[2] = {(uint32_t)ch, (uint32_t)ch};
    const struct tensor *beta, *gamma;

    snprintf(name, sizeof(name), "%s.beta", prefix);
    beta = find(dir, name, DT_F32, 1, d);
    snprintf(name, sizeof(name), "%s.gamma", prefix);
    gamma = find(dir, name, DT_F32, 2, d);
    if (!beta || !gamma)
        return -EINVAL;
    g->ch = ch;
    g->beta = copy_f32(beta);
    g->gamma = copy_f32(gamma);
    return g->beta && g->gamma ? 0 : -ENOMEM;
}

static int
load_tables(const struct tensor_dir *dir, const char *prefix, int count, struct nic_tables *tb)
{
    char name[64];
    uint32_t d[1] = {(uint32_t)count};
    const struct tensor *off, *lens, *cdfs;
    int32_t *len = NULL;
    size_t pos = 0;
    int ret = -EINVAL;

    snprintf(name, sizeof(name), "%s.offsets", prefix);
    off = find(dir, name, DT_I32, 1, d);
    snprintf(name, sizeof(name), "%s.cdf_len", prefix);
    lens = find(dir, name, DT_I32, 1, d);
    snprintf(name, sizeof(name), "%s.cdfs", prefix);
    cdfs = find(dir, name, DT_I32, 1, NULL);
    if (!off || !lens || !cdfs)
        return -EINVAL;

    tb->count = count;
    tb->offsets = copy_i32(off);
    tb->n = malloc(count * sizeof(*tb->n));
    tb->cdf = malloc(count * sizeof(*tb->cdf));
    tb->store = (uint32_t *)copy_i32(cdfs);
    len = copy_i32(lens);
    if (!tb->offsets || !tb->n || !tb->cdf || !tb->store || !len) {
        ret = -ENOMEM;
        goto out;
    }
    for (int i = 0; i < count; i++) {
        if (len[i] < 2 || (size_t)len[i] > cdfs->count - pos)
            goto out;
        tb->n[i] = len[i] - 2;
        tb->cdf[i] = tb->store + pos;
        if (rans_cdf_check(tb->cdf[i], tb->n[i]))
            goto out;
        pos += (size_t)len[i];
    }
    ret = pos == cdfs->count ? 0 : -EINVAL;
out:
    free(len);
    return ret;
}

static void
free_tables(struct nic_tables *tb)
{
    free(tb->offsets);
    free(tb->n);
    free(tb->cdf);
    free(tb->store);
}

void
nic_model_free(struct nic_model *m)
{
    if (!m)
        return;
    for (int i = 0; i < 3; i++) {
        free(m->hs[i].w);
        free(m->hs[i].b);
        free(m->igdn[i].beta);
        free(m->igdn[i].gamma);
    }
    for (int i = 0; i < 4; i++) {
        free(m->gs[i].w);
        free(m->gs[i].b);
    }
    free(m->eb_medians);
    free_tables(&m->eb);
    free(m->scales);
    free_tables(&m->gc);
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
    uint32_t d[1];
    int N, M, H, ret;

    *out = NULL;
    if (!buf)
        return -EINVAL;
    dir = malloc(sizeof(*dir));
    m = calloc(1, sizeof(*m));
    if (!dir || !m) {
        ret = -ENOMEM;
        goto fail;
    }
    ret = parse_dir(buf, len, dir);
    if (ret)
        goto fail;

    ret = -EINVAL;
    t = find(dir, "meta", DT_I32, 1, NULL);
    if (!t || t->count < 3)
        goto fail;
    m->arch = (int32_t)rd_le32(t->data);
    N = (int32_t)rd_le32(t->data + 4);
    M = (int32_t)rd_le32(t->data + 8);
    if (N < 2 || N > NIC_MAX_CH || M < 1 || M > NIC_MAX_CH)
        goto fail;
    m->N = N;
    m->M = M;

    if (m->arch == NIC_ARCH_GROUPED) {
        /* Recognised, but the grouped synthesis (Swin blocks, ResBottleneck,
         * LayerNorm, grouped entropy heads) is not implemented here yet.
         * Keep the id so nic_decode() can reject a stream for this model
         * with -ENOTSUP rather than reporting a damaged one. */
        uint8_t digest[SHA256_DIGEST_LEN];
        sha256(buf, len, digest);
        memcpy(m->id, digest, NIC_ID_LEN);
        free(dir);
        *out = m;
        return 0;
    }
    if (m->arch != NIC_ARCH_MEAN_SCALE || t->count != 3)
        goto fail;
    H = N * 3 / 2;

    if ((ret = load_conv(dir, "h_s.0.0", 4 * N, N, 3, &m->hs[0])) ||
        (ret = load_conv(dir, "h_s.2.0", 4 * H, N, 3, &m->hs[1])) ||
        (ret = load_conv(dir, "h_s.4", 2 * M, H, 3, &m->hs[2])))
        goto fail;
    for (int i = 0; i < 4; i++) {
        int cin = i == 0 ? M : N, cout = i == 3 ? 3 : N;
        if ((ret = load_conv(dir, gs_names[i], 4 * cout, cin, 3, &m->gs[i])))
            goto fail;
    }
    for (int i = 0; i < 3; i++) {
        if ((ret = load_gdn(dir, gdn_names[i], N, &m->igdn[i])))
            goto fail;
    }

    ret = -EINVAL;
    d[0] = (uint32_t)N;
    t = find(dir, "eb.medians", DT_F32, 1, d);
    if (!t || !(m->eb_medians = copy_f32(t)))
        goto fail;
    if ((ret = load_tables(dir, "eb", N, &m->eb)))
        goto fail;

    ret = -EINVAL;
    t = find(dir, "gc.scale_table", DT_F32, 1, NULL);
    if (!t || t->count > RANS_TOTAL || !(m->scales = copy_f32(t)))
        goto fail;
    if ((ret = load_tables(dir, "gc", (int)t->count, &m->gc)))
        goto fail;

    {
        uint8_t digest[SHA256_DIGEST_LEN];
        sha256(buf, len, digest);
        memcpy(m->id, digest, NIC_ID_LEN);
    }
    free(dir);
    *out = m;
    return 0;
fail:
    free(dir);
    nic_model_free(m);
    return ret;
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

/* -------------------------------------------------------------- layers */

/* stride 1, zero padding k / 2, planar C x H x W */
static void
conv2d(const struct nic_conv *cv, const float *in, int H, int W, float *out)
{
    size_t plane = (size_t)H * W;
    int k = cv->k, p = k / 2;

    for (int o = 0; o < cv->cout; o++) {
        float *op = out + o * plane;
        for (size_t i = 0; i < plane; i++)
            op[i] = cv->b[o];
        for (int c = 0; c < cv->cin; c++) {
            const float *ip = in + c * plane;
            const float *wk = cv->w + ((size_t)o * cv->cin + c) * k * k;
            for (int ky = 0; ky < k; ky++) {
                int dy = ky - p;
                for (int kx = 0; kx < k; kx++) {
                    int dx = kx - p;
                    int x0 = dx < 0 ? -dx : 0, x1 = dx > 0 ? W - dx : W;
                    float wv = wk[ky * k + kx];
                    for (int y = 0; y < H; y++) {
                        int iy = y + dy;
                        const float *ir;
                        float *orow;
                        if (iy < 0 || iy >= H)
                            continue;
                        ir = ip + (size_t)iy * W + dx;
                        orow = op + (size_t)y * W;
                        for (int x = x0; x < x1; x++)
                            orow[x] += wv * ir[x];
                    }
                }
            }
        }
    }
}

/* conv to 4C channels, then PixelShuffle(2) as in PyTorch: output channel
 * c, sub-position (i, j) comes from channel 4c + 2i + j */
static float *
subpel(const struct nic_conv *cv, const float *in, int *H, int *W)
{
    int h = *H, w = *W, ch = cv->cout / 4;
    size_t plane = (size_t)h * w;
    float *tmp = malloc((size_t)cv->cout * plane * sizeof(float));
    float *out = malloc((size_t)cv->cout * plane * sizeof(float));

    if (!tmp || !out) {
        free(tmp);
        free(out);
        return NULL;
    }
    conv2d(cv, in, h, w, tmp);
    for (int c = 0; c < ch; c++) {
        for (int i = 0; i < 2; i++) {
            for (int j = 0; j < 2; j++) {
                const float *src = tmp + (size_t)(4 * c + 2 * i + j) * plane;
                float *dst = out + (size_t)c * plane * 4;
                for (int y = 0; y < h; y++) {
                    float *drow = dst + (size_t)(2 * y + i) * (2 * w) + j;
                    for (int x = 0; x < w; x++)
                        drow[2 * x] = src[(size_t)y * w + x];
                }
            }
        }
    }
    free(tmp);
    *H = 2 * h;
    *W = 2 * w;
    return out;
}

static void
relu(float *x, size_t n)
{
    for (size_t i = 0; i < n; i++)
        x[i] = x[i] > 0.0f ? x[i] : 0.0f;
}

/* inverse simplified GDN in place: x_i *= beta_i + sum_j gamma_ij |x_j| */
static int
igdn(const struct nic_gdn *g, float *x, size_t plane)
{
    float *ab = malloc((size_t)g->ch * plane * sizeof(float));
    float *norm = malloc(plane * sizeof(float));

    if (!ab || !norm) {
        free(ab);
        free(norm);
        return -ENOMEM;
    }
    for (size_t i = 0; i < (size_t)g->ch * plane; i++)
        ab[i] = fabsf(x[i]);
    for (int i = 0; i < g->ch; i++) {
        for (size_t p = 0; p < plane; p++)
            norm[p] = g->beta[i];
        for (int j = 0; j < g->ch; j++) {
            float gv = g->gamma[(size_t)i * g->ch + j];
            const float *aj = ab + (size_t)j * plane;
            for (size_t p = 0; p < plane; p++)
                norm[p] += gv * aj[p];
        }
        for (size_t p = 0; p < plane; p++)
            x[(size_t)i * plane + p] *= norm[p];
    }
    free(ab);
    free(norm);
    return 0;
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
    if (!buf || len < NIC_STREAM_HEADER_LEN || memcmp(buf, NIC_STREAM_MAGIC, NIC_STREAM_MAGIC_LEN))
        return -EINVAL;
    info->version = buf[4];
    memcpy(info->model_id, buf + 5, NIC_ID_LEN);
    info->width = rd_be32(buf + 13);
    info->height = rd_be32(buf + 17);
    info->rate_idx = buf[21];
    info->z_len = rd_be32(buf + 22);
    if (info->version != NIC_STREAM_VERSION)
        return -ENOTSUP;
    if (info->width == 0 || info->height == 0 || info->width > NIC_MAX_DIM ||
        info->height > NIC_MAX_DIM ||
        (uint64_t)info->width * info->height > NIC_MAX_PIXELS ||
        info->z_len > len - NIC_HEADER_LEN)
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
        next = subpel(&m->gs[i], x, &H, &W);
        if (x != y_hat)
            free(x);
        x = next;
        if (!x)
            return -ENOMEM;
        if (i < 3 && igdn(&m->igdn[i], x, (size_t)H * W)) {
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

int
nic_decode(const struct nic_model *m, const uint8_t *buf, size_t len,
           struct nic_info *info, uint8_t **rgb)
{
    struct rans_dec dec;
    float *z_hat = NULL, *t1 = NULL, *t2 = NULL, *ms = NULL, *y_hat = NULL;
    uint8_t *out = NULL;
    const uint8_t *body;
    int hp, wp, zh, zw, yh, yw, H, W, ret;
    size_t zplane, yplane;

    *rgb = NULL;
    ret = nic_parse_header(buf, len, info);
    if (ret)
        return ret;
    if (memcmp(info->model_id, m->id, NIC_ID_LEN))
        return -EINVAL;
    if (m->arch != NIC_ARCH_MEAN_SCALE)
        return -ENOTSUP;   /* arch 2 is recognised but not decoded yet */

    hp = (int)((info->height + NIC_ALIGN - 1) / NIC_ALIGN * NIC_ALIGN);
    wp = (int)((info->width + NIC_ALIGN - 1) / NIC_ALIGN * NIC_ALIGN);
    zh = hp / 64;
    zw = wp / 64;
    yh = hp / 16;
    yw = wp / 16;
    zplane = (size_t)zh * zw;
    yplane = (size_t)yh * yw;
    body = buf + NIC_HEADER_LEN;

    ret = -ENOMEM;
    z_hat = malloc((size_t)m->N * zplane * sizeof(float));
    out = malloc((size_t)info->width * info->height * 3);
    if (!z_hat || !out)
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
    t1 = subpel(&m->hs[0], z_hat, &H, &W);
    if (!t1)
        goto done;
    relu(t1, (size_t)m->N * H * W);
    t2 = subpel(&m->hs[1], t1, &H, &W);
    if (!t2)
        goto done;
    relu(t2, (size_t)m->hs[1].cout / 4 * H * W);
    ms = malloc((size_t)2 * m->M * yplane * sizeof(float));
    y_hat = malloc((size_t)m->M * yplane * sizeof(float));
    if (!ms || !y_hat)
        goto done;
    conv2d(&m->hs[2], t2, yh, yw, ms);

    /* channels 0..M-1 are the means, M..2M-1 the scales */
    ret = rans_dec_init(&dec, body + info->z_len, len - NIC_HEADER_LEN - info->z_len);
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
    if (ret)
        free(out);
    else
        *rgb = out;
    return ret;
}

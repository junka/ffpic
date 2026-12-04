/* Arch 2: the grouped hyperprior decoder.
 *
 * Mirrors python/nic/model.py (GroupedHyperprior) and layers.py exactly; the
 * two must agree, or the rANS streams desynchronise.  Only the synthesis half
 * runs here: h_s from z_hat, the grouped entropy decode of y, then g_s to
 * pixels.  The analysis transform g_a is not needed to decode.
 *
 * Layout read off the exported tensors:
 *   g_s:  Swin(M, shift 0), Swin(M, shift ws/2), then 3 x [Subpel,
 *         ResBottleneck x res_blocks], then Subpel to 3 channels.  Slot
 *         numbers: subpels at 2 + st*(res_blocks+1), residual blocks at
 *         3 + st*(res_blocks+1) + b.
 *   h_s:  Subpel(N->N), ReLU, Subpel(N->1.5N), ReLU, conv3x3(1.5N -> 2M).
 *   entropy: y in channel groups; each group in two passes, anchors
 *         ((row+col) even) then the rest.  Per group k:
 *           trunk = h_s(z_hat)                            (2M channels)
 *           cc_k  = two convs over the earlier groups' y_hat (k > 0)
 *           spat  = 0 (anchors) or sc_k(anchors of group k) (the rest)
 *           head_k([trunk, cc_k, spat]) -> mean, scale
 *         Symbols in code_y() order: per channel, row-major over the pass's
 *         positions, each with the table its predicted scale picks.
 */
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nic_internal.h"
#include "rans.h"

#if defined(FFPIC_HAVE_VULKAN_NIC)
#include "vk_nic.h"
#endif

/* ------------------------------------------------------------ loading */

static float *
named(const struct tensor_dir *dir, const char *name, int ndim, const uint32_t *dims)
{
    const struct tensor *t = nic_find(dir, name, NIC_DT_F32, ndim, dims);
    return t ? nic_copy_f32(t) : NULL;
}

static int
load_swin(const struct tensor_dir *dir, const char *prefix, int dim, int heads, int ws,
          struct nic_swin *s)
{
    char n[96];
    uint32_t v1[1] = {(uint32_t)dim}, v2[2] = {(uint32_t)dim, (uint32_t)dim};
    uint32_t q2[2] = {(uint32_t)(3 * dim), (uint32_t)dim}, q1[1] = {(uint32_t)(3 * dim)};
    uint32_t m2[2] = {(uint32_t)(2 * dim), (uint32_t)dim}, m1[1] = {(uint32_t)(2 * dim)};
    uint32_t m2r[2] = {(uint32_t)dim, (uint32_t)(2 * dim)};   /* mlp.2: dim x 2dim */
    int nn = ws * ws;
    uint32_t r3[3] = {(uint32_t)heads, (uint32_t)nn, (uint32_t)nn};
    float **f[13];
    const char *nm[13] = {"norm1.weight", "norm1.bias", "attn.qkv.weight", "attn.qkv.bias",
                          "attn.proj.weight", "attn.proj.bias", "attn.rel_bias",
                          "norm2.weight", "norm2.bias", "mlp.0.weight", "mlp.0.bias",
                          "mlp.2.weight", "mlp.2.bias"};
    int nd[13] = {1, 1, 2, 1, 2, 1, 3, 1, 1, 2, 1, 2, 1};
    const uint32_t *dm[13] = {v1, v1, q2, q1, v2, v1, r3, v1, v1, m2, m1, m2r, v1};

    memset(s, 0, sizeof(*s));
    s->dim = dim;
    s->heads = heads;
    s->ws = ws;
    f[0] = &s->n1w; f[1] = &s->n1b; f[2] = &s->qkvw; f[3] = &s->qkvb;
    f[4] = &s->projw; f[5] = &s->projb; f[6] = &s->rel_bias;
    f[7] = &s->n2w; f[8] = &s->n2b; f[9] = &s->w1; f[10] = &s->b1;
    f[11] = &s->w2; f[12] = &s->b2;
    for (int i = 0; i < 13; i++) {
        snprintf(n, sizeof(n), "%s.%s", prefix, nm[i]);
        *f[i] = named(dir, n, nd[i], dm[i]);
        if (!*f[i])
            return -EINVAL;
    }
    return 0;
}

static void
free_swin(struct nic_swin *s)
{
    free(s->n1w); free(s->n1b); free(s->qkvw); free(s->qkvb);
    free(s->projw); free(s->projb); free(s->rel_bias);
    free(s->n2w); free(s->n2b); free(s->w1); free(s->b1); free(s->w2); free(s->b2);
    memset(s, 0, sizeof(*s));
}

int
nic_grouped_load(const struct tensor_dir *dir, struct nic_model *m, const int32_t *meta,
                 int nmeta)
{
    struct nic_grouped *g = &m->g;
    int N = m->N, M = m->M, ret, sum = 0, stride;
    char n[96];

    if (nmeta < 9)
        return -EINVAL;
    g->N = N;
    g->M = M;
    g->heads = meta[3];
    g->window = meta[4];
    g->ctx = meta[5];
    g->hidden = meta[6];
    g->res_blocks = meta[7];
    g->ngroups = meta[8];
    if (g->heads < 1 || g->heads > 64 || g->window < 1 || g->window > 32 ||
        g->ctx < 1 || g->hidden < 1 || g->res_blocks < 1 ||
        g->res_blocks > NIC_MAX_RES_BLOCKS || g->ngroups < 1 ||
        g->ngroups > NIC_MAX_GROUPS || nmeta < 9 + g->ngroups)
        return -EINVAL;
    for (int i = 0; i < g->ngroups; i++) {
        if (meta[9 + i] < 1)
            return -EINVAL;
        g->groups[i] = meta[9 + i];
        sum += g->groups[i];
    }
    if (sum != M)
        return -EINVAL;

    if ((ret = load_swin(dir, "g_s.0", M, g->heads, g->window, &g->swin_s[0])) ||
        (ret = load_swin(dir, "g_s.1", M, g->heads, g->window, &g->swin_s[1])))
        return ret;

    /* g_s slots: Swin at 0,1; then for stage st in 0..2 the subpel is at
     * 2 + st*(res_blocks+1) followed by res_blocks bottlenecks; the final
     * subpel (to 3 channels) sits right after the third stage's blocks. */
    stride = g->res_blocks + 1;
    for (int st = 0; st < 3; st++) {
        int base = 2 + st * stride;
        int cin = st == 0 ? M : N;
        snprintf(n, sizeof(n), "g_s.%d.0", base);
        if ((ret = nic_load_conv(dir, n, 4 * N, cin, 3, &g->gs_sub[st])))
            return ret;
        for (int b = 0; b < g->res_blocks; b++) {
            struct nic_res *r = &g->gs_res[st][b];
            int idx = base + 1 + b, mid = N / 2;
            snprintf(n, sizeof(n), "g_s.%d.body.0", idx);
            if ((ret = nic_load_conv(dir, n, mid, N, 1, &r->c0)))
                return ret;
            snprintf(n, sizeof(n), "g_s.%d.body.2", idx);
            if ((ret = nic_load_conv(dir, n, mid, mid, 3, &r->c2)))
                return ret;
            snprintf(n, sizeof(n), "g_s.%d.body.4", idx);
            if ((ret = nic_load_conv(dir, n, N, mid, 1, &r->c4)))
                return ret;
        }
    }
    snprintf(n, sizeof(n), "g_s.%d.0", 2 + 3 * stride);
    if ((ret = nic_load_conv(dir, n, 4 * 3, N, 3, &g->gs_sub[3])))
        return ret;

    {
        int H = N * 3 / 2;
        if ((ret = nic_load_conv(dir, "h_s.0.0", 4 * N, N, 3, &g->hs_sub[0])) ||
            (ret = nic_load_conv(dir, "h_s.2.0", 4 * H, N, 3, &g->hs_sub[1])) ||
            (ret = nic_load_conv(dir, "h_s.4", 2 * M, H, 3, &g->hs_out)))
            return ret;
    }

    for (int k = 0; k < g->ngroups; k++) {
        int gk = g->groups[k];
        if (k) {
            int csum = 0;
            for (int j = 0; j < k; j++)
                csum += g->groups[j];
            snprintf(n, sizeof(n), "cc.%d.0", k - 1);
            if ((ret = nic_load_conv(dir, n, g->ctx, csum, 3, &g->cc0[k])))
                return ret;
            snprintf(n, sizeof(n), "cc.%d.2", k - 1);
            if ((ret = nic_load_conv(dir, n, g->ctx, g->ctx, 3, &g->cc2[k])))
                return ret;
        }
        snprintf(n, sizeof(n), "sc.%d", k);
        if ((ret = nic_load_conv(dir, n, g->ctx, gk, 5, &g->sc[k])))
            return ret;
        {
            struct nic_head *h = &g->head[k];
            int cin = 2 * M + (k ? g->ctx : 0) + g->ctx;
            snprintf(n, sizeof(n), "head.%d.0", k);
            if ((ret = nic_load_conv(dir, n, g->hidden, cin, 1, &h->c0)))
                return ret;
            snprintf(n, sizeof(n), "head.%d.2", k);
            if ((ret = nic_load_conv(dir, n, g->hidden, g->hidden, 1, &h->c2)))
                return ret;
            snprintf(n, sizeof(n), "head.%d.4", k);
            if ((ret = nic_load_conv(dir, n, 2 * gk, g->hidden, 1, &h->c4)))
                return ret;
        }
    }

    return nic_load_entropy(dir, m);
}

void
nic_grouped_free(struct nic_model *m)
{
    struct nic_grouped *g = &m->g;

    for (int i = 0; i < 2; i++)
        free_swin(&g->swin_s[i]);
    for (int i = 0; i < 4; i++)
        nic_free_conv(&g->gs_sub[i]);
    for (int st = 0; st < 3; st++)
        for (int b = 0; b < NIC_MAX_RES_BLOCKS; b++) {
            nic_free_conv(&g->gs_res[st][b].c0);
            nic_free_conv(&g->gs_res[st][b].c2);
            nic_free_conv(&g->gs_res[st][b].c4);
        }
    for (int i = 0; i < 2; i++)
        nic_free_conv(&g->hs_sub[i]);
    nic_free_conv(&g->hs_out);
    for (int k = 0; k < NIC_MAX_GROUPS; k++) {
        nic_free_conv(&g->cc0[k]);
        nic_free_conv(&g->cc2[k]);
        nic_free_conv(&g->sc[k]);
        nic_free_conv(&g->head[k].c0);
        nic_free_conv(&g->head[k].c2);
        nic_free_conv(&g->head[k].c4);
    }
}

/* ------------------------------------------------------------- layers */

/* LayerNorm over channels at each spatial position (nn.LayerNorm(dim) on a
 * (H, W, C) tensor).  Planar input C x H x W, in place. */
static void
layer_norm(float *x, int C, int H, int W, const float *w, const float *b)
{
    size_t plane = (size_t)H * W;
    size_t p = 0;

    /* Four pixels at a time, each keeping its own double accumulators and the
     * same channel order, so every pixel's mean and variance are bit-identical
     * to the per-pixel loop; only the loop overhead is shared. */
    for (; p + 4 <= plane; p += 4) {
        double m0 = 0.0, m1 = 0.0, m2 = 0.0, m3 = 0.0;
        double v0 = 0.0, v1 = 0.0, v2 = 0.0, v3 = 0.0;
        double n0, n1, n2, n3;

        for (int c = 0; c < C; c++) {
            const float *r = x + (size_t)c * plane + p;
            m0 += r[0]; m1 += r[1]; m2 += r[2]; m3 += r[3];
        }
        m0 /= C; m1 /= C; m2 /= C; m3 /= C;
        for (int c = 0; c < C; c++) {
            const float *r = x + (size_t)c * plane + p;
            double d0 = r[0] - m0, d1 = r[1] - m1, d2 = r[2] - m2, d3 = r[3] - m3;
            v0 += d0 * d0; v1 += d1 * d1; v2 += d2 * d2; v3 += d3 * d3;
        }
        n0 = 1.0 / sqrt(v0 / C + 1e-5);
        n1 = 1.0 / sqrt(v1 / C + 1e-5);
        n2 = 1.0 / sqrt(v2 / C + 1e-5);
        n3 = 1.0 / sqrt(v3 / C + 1e-5);
        for (int c = 0; c < C; c++) {
            float *q = x + (size_t)c * plane + p;
            float wc = w[c], bc = b[c];
            q[0] = ((float)(q[0] - m0)) * (float)n0 * wc + bc;
            q[1] = ((float)(q[1] - m1)) * (float)n1 * wc + bc;
            q[2] = ((float)(q[2] - m2)) * (float)n2 * wc + bc;
            q[3] = ((float)(q[3] - m3)) * (float)n3 * wc + bc;
        }
    }
    for (; p < plane; p++) {
        double mean = 0.0, var = 0.0;
        for (int c = 0; c < C; c++)
            mean += x[(size_t)c * plane + p];
        mean /= C;
        for (int c = 0; c < C; c++) {
            double d = x[(size_t)c * plane + p] - mean;
            var += d * d;
        }
        var = 1.0 / sqrt(var / C + 1e-5);
        for (int c = 0; c < C; c++) {
            float *q = &x[(size_t)c * plane + p];
            *q = ((float)(*q - mean)) * (float)var * w[c] + b[c];
        }
    }
}

/* y[o] = b[o] + sum_i W[o][i] * v[i], W is cout x cin row-major.
 *
 * Four output channels at a time share each load of v[i].  Each output's sum
 * is still accumulated in increasing i order in a single float, so the result
 * is bit-identical to the per-output loop - the only change is that v is read
 * once per four outputs instead of once per output.  Vectorising across i
 * instead would reassociate the sum and change the last bit. */
static void
linear(const float *W, const float *b, const float *v, int cin, float *y, int cout)
{
    int o = 0;

    for (; o + 4 <= cout; o += 4) {
        const float *r0 = W + (size_t)o * cin;
        const float *r1 = r0 + cin;
        const float *r2 = r1 + cin;
        const float *r3 = r2 + cin;
        float s0 = b[o], s1 = b[o + 1], s2 = b[o + 2], s3 = b[o + 3];
        for (int i = 0; i < cin; i++) {
            float vi = v[i];
            s0 += r0[i] * vi;
            s1 += r1[i] * vi;
            s2 += r2[i] * vi;
            s3 += r3[i] * vi;
        }
        y[o] = s0; y[o + 1] = s1; y[o + 2] = s2; y[o + 3] = s3;
    }
    for (; o < cout; o++) {
        float s = b[o];
        const float *r = W + (size_t)o * cin;
        for (int i = 0; i < cin; i++)
            s += r[i] * v[i];
        y[o] = s;
    }
}

/* y[o] for every row of a stack of tokens, through the GPU when it is
 * available.  nb rows of cin floats in, nb rows of cout out; the arithmetic
 * is linear()'s, so the result does not depend on which path ran. */
static void
linear_batch(const float *W, const float *b, const float *x, int cin,
             float *y, int cout, int nb)
{
#if defined(FFPIC_HAVE_VULKAN_NIC)
    static int off = -1;
    if (off < 0)
        off = getenv("NIC_NO_VULKAN") != NULL;
    if (!off && cin >= 64 && vk_nic_gemm(x, cin, W, b, cout, y, nb) == 0)
        return;
#endif
    for (int r = 0; r < nb; r++)
        linear(W, b, x + (size_t)r * cin, cin, y + (size_t)r * cout, cout);
}

static float
gelu(float x)
{
    return 0.5f * x * (1.0f + erff(x * 0.70710678f));
}

/* The shift-region label table build_mask() works from, with the rolled
 * validity folded in, packed as (region + 1) * 2 + valid.  The GPU prep
 * kernel needs it in that form because it gathers from the rolled map but
 * labels regions on the unrolled one, which is exactly the split
 * build_mask() makes.  Only the GPU path reads it. */
#if defined(FFPIC_HAVE_VULKAN_NIC)
static void
build_label(const struct nic_swin *s, int hp, int wp, int h, int w, int shift,
            int32_t *lab)
{
    int ws = s->ws;
    for (int y = 0; y < hp; y++)
        for (int x = 0; x < wp; x++)
            lab[y * wp + x] = -1;
    if (shift) {
        int cnt = 0;
        for (int a = 0; a < 3; a++) {
            int y0 = a == 0 ? 0 : (a == 1 ? hp - ws : hp - shift);
            int y1 = a == 0 ? hp - ws : (a == 1 ? hp - shift : hp);
            for (int b = 0; b < 3; b++) {
                int x0 = b == 0 ? 0 : (b == 1 ? wp - ws : wp - shift);
                int x1 = b == 0 ? wp - ws : (b == 1 ? wp - shift : wp);
                for (int y = y0; y < y1; y++)
                    for (int x = x0; x < x1; x++)
                        lab[y * wp + x] = cnt;
                cnt++;
            }
        }
    }
    /* validity is rolled: a position is padding if the position it is rolled
     * FROM lies outside the real map */
    {
        int32_t *tmp = malloc((size_t)hp * wp * sizeof(int32_t));
        if (!tmp)
            return;
        for (int y = 0; y < hp; y++)
            for (int x = 0; x < wp; x++) {
                if (shift) {
                    int sy = (y + shift) % hp;
                    int sx = (x + shift) % wp;
                    tmp[y * wp + x] =
                        (lab[y * wp + x] + 1) * 2 + ((sy < h && sx < w) ? 1 : 0);
                } else {
                    tmp[y * wp + x] = (y < h && x < w) ? 1 : 0;
                }
            }
        memcpy(lab, tmp, (size_t)hp * wp * sizeof(int32_t));
        free(tmp);
    }
}
#endif

/* Additive window mask (nW, n, n): -100 across shifted regions and on padded
 * keys.  Mirrors layers._window_mask.  Returns -1 whenever no mask applies. */
static int
build_mask(const struct nic_swin *s, int hp, int wp, int h, int w, int shift, float *mask)
{
    int ws = s->ws, n = ws * ws, nwy = hp / ws, nwx = wp / ws;
    int *label;
    unsigned char *valid;
    float *lw, *vw;

    if (!shift && hp == h && wp == w)
        return -1;
    label = calloc((size_t)hp * wp, sizeof(int));
    valid = calloc((size_t)hp * wp, 1);
    lw = malloc((size_t)nwy * nwx * n * sizeof(float));
    vw = malloc((size_t)nwy * nwx * n * sizeof(float));
    if (!label || !valid || !lw || !vw) {
        free(label); free(valid); free(lw); free(vw);
        return -2;
    }
    if (shift) {
        int cnt = 0;
        for (int a = 0; a < 3; a++) {
            int y0 = a == 0 ? 0 : (a == 1 ? hp - ws : hp - shift);
            int y1 = a == 0 ? hp - ws : (a == 1 ? hp - shift : hp);
            for (int b = 0; b < 3; b++) {
                int x0 = b == 0 ? 0 : (b == 1 ? wp - ws : wp - shift);
                int x1 = b == 0 ? wp - ws : (b == 1 ? wp - shift : wp);
                for (int y = y0; y < y1; y++)
                    for (int x = x0; x < x1; x++)
                        label[y * wp + x] = cnt;
                cnt++;
            }
        }
    }
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++)
            valid[y * wp + x] = 1;
    if (shift) {
        unsigned char *tmp = malloc((size_t)hp * wp);
        if (!tmp) {
            free(label); free(valid); free(lw); free(vw);
            return -2;
        }
        for (int y = 0; y < hp; y++)
            for (int x = 0; x < wp; x++)
                tmp[y * wp + x] = valid[((y + shift) % hp) * wp + ((x + shift) % wp)];
        memcpy(valid, tmp, (size_t)hp * wp);
        free(tmp);
    }
    for (int wy = 0; wy < nwy; wy++)
        for (int wx = 0; wx < nwx; wx++)
            for (int t = 0; t < n; t++) {
                int y = wy * ws + t / ws, x = wx * ws + t % ws;
                size_t idx = (size_t)(wy * nwx + wx) * n + t;
                lw[idx] = (float)label[y * wp + x];
                vw[idx] = (float)valid[y * wp + x];
            }
    for (int win = 0; win < nwy * nwx; win++)
        for (int qi = 0; qi < n; qi++)
            for (int ki = 0; ki < n; ki++) {
                int bad = lw[(size_t)win * n + qi] != lw[(size_t)win * n + ki] ||
                          vw[(size_t)win * n + ki] == 0.0f;
                mask[((size_t)win * n + qi) * n + ki] = bad ? -100.0f : 0.0f;
            }
    free(label); free(valid); free(lw); free(vw);
    return 0;
}

/* Float convolution through the GPU when it can run this shape, else the CPU.
 * The GPU kernel reproduces conv2d_scalar bit for bit (same reduction order,
 * same contraction), so the choice does not change the output. */
static void
conv2d_fast(const struct nic_conv *cv, const float *in, int H, int W, float *out)
{
#if defined(FFPIC_HAVE_VULKAN_NIC)
    static int off = -1;
    if (off < 0)
        off = getenv("NIC_NO_VULKAN") != NULL;
    if (!off && (cv->k == 3 || cv->k == 5) && (size_t)H * W >= 1024 &&
        vk_nic_fconv(in, cv->cin, H, W, cv->w, cv->b, cv->cout, cv->k, out) == 0)
        return;
#endif
    nic_conv2d(cv, in, H, W, out);
}

/* One window's scaled dot-product attention, independent of the head and
 * query loops' placement.  qkv is this window's n x (3 dim) block, mk the
 * window's n x n additive mask, out receives n x dim.  This is the original
 * per-window body, unchanged: the reduction order and the expf calls are what
 * make the decoder bit-exact, so nothing here is reassociated. */
static void
attention_window(const struct nic_swin *s, const float *qkv, const float *mask,
                 float *out, int n, int dim, int heads, int dh)
{
    float *att = malloc((size_t)n * n * sizeof(float));
    float qscale = (float)pow((double)dh, -0.5);

    if (!att) {
        memset(out, 0, (size_t)n * dim * sizeof(float));
        return;
    }
    for (int hd = 0; hd < heads; hd++) {
        for (int qi = 0; qi < n; qi++) {
            const float *mk = mask + (size_t)qi * n;
            float mx = -INFINITY;
            for (int ki = 0; ki < n; ki++) {
                float sdot = 0.0f;
                for (int d = 0; d < dh; d++)
                    sdot += qkv[(size_t)qi * 3 * dim + hd * dh + d] * qscale *
                            qkv[(size_t)ki * 3 * dim + dim + hd * dh + d];
                sdot += s->rel_bias[((size_t)hd * n + qi) * n + ki];
                sdot += mk[ki];
                att[(size_t)qi * n + ki] = sdot;
                if (sdot > mx)
                    mx = sdot;
            }
            {
                /* Masked keys carry -100, so exp(x - mx) is about exp(-100): a
                 * denormal in float32, and glibc's expf takes its slow path for
                 * those.  Skipping the call and storing 0 is exact whenever at
                 * least one key is visible - exp(-100) is 3.8e-44 against a sum
                 * of order 1.  A fully masked row does not occur in this model
                 * (the diagonal always shares the query's region), but if it
                 * ever did the sum would be all denormals and the weights would
                 * not be zero, so that case keeps the original expf path. */
                int any = 0;
                for (int ki = 0; ki < n; ki++)
                    any |= (mk[ki] == 0.0f);
                float sum = 0.0f;
                for (int ki = 0; ki < n; ki++) {
                    float e;
                    if (!any)
                        e = expf(att[(size_t)qi * n + ki] - mx);
                    else
                        e = mk[ki] != 0.0f ? 0.0f
                                           : expf(att[(size_t)qi * n + ki] - mx);
                    att[(size_t)qi * n + ki] = e;
                    sum += e;
                }
                for (int ki = 0; ki < n; ki++)
                    att[(size_t)qi * n + ki] /= sum;
            }
            for (int d = 0; d < dh; d++) {
                float v = 0.0f;
                for (int ki = 0; ki < n; ki++)
                    v += att[(size_t)qi * n + ki] *
                         qkv[(size_t)ki * 3 * dim + 2 * dim + hd * dh + d];
                out[(size_t)qi * dim + hd * dh + d] = v;
            }
        }
    }
    free(att);
}

/* One Swin block, planar C x H x W -> a new buffer (shapes unchanged). */
static float *
swin_forward(const struct nic_swin *s, const float *xin, int C, int H, int W, int shifted)
{
    int ws = s->ws, dim = s->dim, heads = s->heads, dh = dim / heads;
    int n = ws * ws;
    int step = (shifted && (H > ws || W > ws)) ? ws / 2 : 0;
    int hp = (H + ws - 1) / ws * ws, wp = (W + ws - 1) / ws * ws;
    int nwy = hp / ws, nwx = wp / ws, nw = nwy * nwx;
    size_t plane = (size_t)H * W, pp = (size_t)hp * wp;
    float *t = NULL, *p = NULL, *o = NULL, *mask = NULL, *tok = NULL;
    float *all_tok = NULL;
    int gpu_tokens = 0;
    float *qkv = NULL, *acc = NULL, *tmp = NULL;
    /* the projections run over whole batches of windows, so these three are
     * sized for WROWS tokens rather than one window */
    int wbat = nw < 64 ? nw : 64;
    size_t wrows = (size_t)wbat * n;

    t = malloc(plane * C * sizeof(float));
    p = malloc(pp * C * sizeof(float));
    o = malloc(pp * C * sizeof(float));
    mask = malloc((size_t)nw * n * n * sizeof(float));
    tok = malloc(wrows * dim * sizeof(float));
    qkv = malloc(wrows * 3 * dim * sizeof(float));
    acc = malloc(wrows * dim * sizeof(float));
    tmp = malloc(wrows * dim * sizeof(float));
    if (!t || !p || !o || !mask || !tok || !qkv || !acc || !tmp)
        goto fail;

    memcpy(t, xin, plane * C * sizeof(float));

    /* Layer norm + window gather + mask in one GPU dispatch: the whole block
     * below - pad, normalise, roll, gather, mask - becomes one pass that
     * writes the token batch the projections read.  The kernel accumulates the
     * layer norm in double exactly as layer_norm() does, so this is
     * bit-identical to the C path; NIC_NO_SWINGPU forces that path for A/B. */
#if defined(FFPIC_HAVE_VULKAN_NIC)
    {
        static int off = -1;
        if (off < 0)
            off = getenv("NIC_NO_SWINGPU") != NULL;
        if (!off && (size_t)C * H * W >= 4096) {
            int has_mask = !(step == 0 && hp == H && wp == W);
            int32_t *lab = NULL;
            float *gtok = NULL, *gmsk = NULL;
            int gn = 0;
            if (has_mask) {
                lab = malloc((size_t)hp * wp * sizeof(int32_t));
                if (lab)
                    build_label(s, hp, wp, H, W, step, lab);
            }
            if ((!has_mask || lab) &&
                vk_nic_swin_prep(xin, C, H, W, ws, step, s->n1w, s->n1b,
                                 lab, &gtok, &gmsk, &gn) == 0 && gtok) {
                if (gn == nw) {
                    /* the prep kernel writes the whole token batch; the
                     * projections below walk it window by window */
                    all_tok = gtok;
                    if (has_mask) {
                        free(mask);
                        mask = gmsk;
                    } else {
                        /* no mask applies, and build_mask() would have memset
                         * this to zero: the C path does that below, but that
                         * block is skipped when the tokens came from the GPU */
                        memset(mask, 0, (size_t)nw * n * n * sizeof(float));
                        free(gmsk);
                    }
                    gpu_tokens = 1;
                } else {
                    free(gtok);
                    free(gmsk);
                }
            }
            free(lab);
        }
    }
#endif

    if (!gpu_tokens) {
        /* norm1 over the real map, then replicate-free zero pad and roll */
        for (int c = 0; c < C; c++) {
            float *dst = p + (size_t)c * pp;
            const float *src = t + (size_t)c * plane;
            memset(dst, 0, pp * sizeof(float));
            for (int y = 0; y < H; y++)
                memcpy(dst + (size_t)y * wp, src + (size_t)y * W, (size_t)W * sizeof(float));
        }
        layer_norm(p, C, hp, wp, s->n1w, s->n1b);
        if (step) {
            /* roll by (step, step) with wraparound.  The per-pixel form did two
             * integer divisions (% hp, % wp) in the innermost loop, which made
             * this 3x the unshifted path; two memcpy runs per row avoid both. */
            float *r = malloc(pp * C * sizeof(float));
            if (!r)
                goto fail;
            for (int c = 0; c < C; c++) {
                const float *srcp = p + (size_t)c * pp;
                float *dstp = r + (size_t)c * pp;
                for (int y = 0; y < hp; y++) {
                    const float *srow = srcp + (size_t)((y + step) % hp) * wp;
                    float *drow = dstp + (size_t)y * wp;
                    memcpy(drow, srow + step, (size_t)(wp - step) * sizeof(float));
                    memcpy(drow + (wp - step), srow, (size_t)step * sizeof(float));
                }
            }
            free(p);
            p = r;
        }

        {
            int mr = build_mask(s, hp, wp, H, W, step, mask);
            if (mr == -2)
                goto fail;
            if (mr == -1)
                memset(mask, 0, (size_t)nw * n * n * sizeof(float));
        }
    }

    /* Windows are batched for the two projections: the gather is the same
     * work either way, and one GEMM over many windows replaces nw small ones
     * (nw is 24 for a 768x512 picture, so the dispatch overhead was the bulk
     * of the projection time).  The attention between them stays per window
     * because it is not a GEMM in this formulation and it is bit-sensitive. */
    {
        int bat = wbat;
        for (int w0 = 0; w0 < nw; w0 += bat) {
            int wb = nw - w0 < bat ? nw - w0 : bat;
            int rows = wb * n;
            for (int wi = 0; wi < wb && !gpu_tokens; wi++) {
                int win = w0 + wi;
                int wy = win / nwx, wx = win % nwx;
                for (int ti = 0; ti < n; ti++) {
                    int y = wy * ws + ti / ws, x = wx * ws + ti % ws;
                    float *dst = tok + (size_t)(wi * n + ti) * dim;
                    for (int c = 0; c < dim; c++)
                        dst[c] = p[(size_t)c * pp + y * wp + x];
                }
            }
            if (gpu_tokens)
                memcpy(tok, all_tok + (size_t)w0 * n * dim,
                       (size_t)rows * dim * sizeof(float));
            linear_batch(s->qkvw, s->qkvb, tok, dim, qkv, 3 * dim, rows);
            /* attention on the GPU for the whole batch: one workgroup per
             * window and head.  Not bit-exact - the GPU's exp differs from
             * glibc's by up to 23 ulp - but the same algorithm in the same
             * order, and the decoded picture is unchanged.  NIC_NO_SWINATTN
             * keeps the C path for A/B. */
            int done = 0;
#if defined(FFPIC_HAVE_VULKAN_NIC)
            {
                static int aoff = -1;
                if (aoff < 0)
                    aoff = getenv("NIC_NO_SWINATTN") != NULL;
                if (!aoff &&
                    vk_nic_swin_attn(qkv, mask + (size_t)w0 * n * n,
                                     s->rel_bias, wb, n, dim, heads,
                                     acc) == 0)
                    done = 1;
            }
#endif
            for (int wi = 0; wi < wb && !done; wi++) {
                int win = w0 + wi;
                const float *wqkv = qkv + (size_t)wi * n * 3 * dim;
                float *wacc = acc + (size_t)wi * n * dim;
                attention_window(s, wqkv, mask + (size_t)win * n * n, wacc,
                                 n, dim, heads, dh);
            }
            linear_batch(s->projw, s->projb, acc, dim, tmp, dim, rows);
            for (int wi = 0; wi < wb; wi++) {
                int win = w0 + wi;
                int wy = win / nwx, wx = win % nwx;
                for (int ti = 0; ti < n; ti++) {
                    int y = wy * ws + ti / ws, x = wx * ws + ti % ws;
                    const float *src = tmp + (size_t)(wi * n + ti) * dim;
                    for (int c = 0; c < dim; c++)
                        o[(size_t)c * pp + y * wp + x] = src[c];
                }
            }
        }
    }
    free(p);
    p = NULL;

    /* roll back, crop and add the residual */
    if (step) {
        float *r = malloc(pp * C * sizeof(float));
        if (!r)
            goto fail;
        for (int c = 0; c < C; c++)
            for (int y = 0; y < hp; y++)
                for (int x = 0; x < wp; x++)
                    r[(size_t)c * pp + ((y + step) % hp) * wp + ((x + step) % wp)] =
                        o[(size_t)c * pp + y * wp + x];
        free(o);
        o = r;
    }
    for (int c = 0; c < C; c++)
        for (int y = 0; y < H; y++)
            for (int x = 0; x < W; x++)
                t[(size_t)c * plane + y * W + x] += o[(size_t)c * pp + y * wp + x];
    free(o);

    /* norm2 + mlp: normalise a copy, add its output back onto t, so t stays
     * the residual base (t = t + mlp(norm2(t)), as in SwinBlock.forward) */
    {
        float *nrm = malloc(plane * C * sizeof(float));
        float *in = malloc((size_t)dim * sizeof(float));
        float *mid = malloc((size_t)2 * dim * sizeof(float));
        float *out = malloc((size_t)dim * sizeof(float));
        if (!nrm || !in || !mid || !out) {
            free(nrm); free(in); free(mid); free(out);
            goto fail;
        }
        memcpy(nrm, t, plane * C * sizeof(float));
        layer_norm(nrm, C, H, W, s->n2w, s->n2b);
        /* The MLP sees every pixel, so the two projections batch over the
         * whole map.  The per-pixel form below is the fallback for a tiny map
         * and is what ran before the batch. */
        if ((size_t)plane >= 1024) {
            size_t rows = plane;
            float *tin = malloc(rows * dim * sizeof(float));
            float *tmid = malloc(rows * 2 * dim * sizeof(float));
            float *tout = malloc(rows * dim * sizeof(float));
            if (!tin || !tmid || !tout) {
                free(tin); free(tmid); free(tout);
                free(nrm); free(in); free(mid); free(out);
                goto fail;
            }
            /* planar -> token-major, the layout the GEMM reads */
            for (size_t px = 0; px < rows; px++)
                for (int c = 0; c < dim; c++)
                    tin[px * dim + c] = nrm[(size_t)c * plane + px];
            /* The GELU and the residual add run as the GEMMs' epilogues,
             * which is the whole reason to put them on the GPU: folding them
             * into the store costs no extra dispatch and no round trip, where
             * a standalone GELU kernel would upload and download 2.4 MB
             * twice.  The w1 projection writes row-major into tmid with the
             * GELU already applied (row-major because tmid is the w2 input),
             * and the w2 projection reads t's planar residual, adds, and
             * stores planar back into t.
             *
             * The residual add is exact - both sides round e + v once.  The
             * GELU uses the shader's A&S erf, about 2 ulp from the C erff;
             * NIC_NO_VULKAN, or a shape the GEMM declines, keeps the host
             * loops that call erff. */
            int gpu_mlp = 0;
#if defined(FFPIC_HAVE_VULKAN_NIC)
            {
                static int eoff = -1;
                if (eoff < 0)
                    eoff = getenv("NIC_NO_VULKAN") != NULL;
                gpu_mlp = !eoff && dim >= 16 &&
                    /* w1's output is the w2 input, and the GEMM reads its x
                     * row-major, so the GELU epilogue writes row-major too -
                     * only the final store (the residual into t) is planar */
                    vk_nic_gemm_epi(tin, dim, s->w1, s->b1, 2 * dim, NULL,
                                    tmid, (int)rows, 1) == 0 &&
                    vk_nic_gemm_epi(tmid, 2 * dim, s->w2, s->b2, dim, t, t,
                                    (int)rows, 2 | 4) == 0;
            }
#endif
            if (!gpu_mlp) {
                linear_batch(s->w1, s->b1, tin, dim, tmid, 2 * dim, (int)rows);
                for (size_t i = 0; i < rows * 2 * dim; i++)
                    tmid[i] = gelu(tmid[i]);
                linear_batch(s->w2, s->b2, tmid, 2 * dim, tout, dim, (int)rows);
                for (size_t px = 0; px < rows; px++)
                    for (int c = 0; c < dim; c++)
                        t[(size_t)c * plane + px] += tout[px * dim + c];
            }
            free(tin); free(tmid); free(tout);
        } else {
            for (size_t px = 0; px < plane; px++) {
                for (int c = 0; c < dim; c++)
                    in[c] = nrm[(size_t)c * plane + px];
                linear(s->w1, s->b1, in, dim, mid, 2 * dim);
                for (int i = 0; i < 2 * dim; i++)
                    mid[i] = gelu(mid[i]);
                linear(s->w2, s->b2, mid, 2 * dim, out, dim);
                for (int c = 0; c < dim; c++)
                    t[(size_t)c * plane + px] += out[c];
            }
        }
        free(nrm); free(in); free(mid); free(out);
    }
    free(all_tok);
    free(mask); free(tok); free(qkv); free(acc); free(tmp);
    return t;
fail:
    free(all_tok);
    free(t); free(p); free(o); free(mask); free(tok); free(qkv);
    free(acc); free(tmp);
    return NULL;
}

/* residual bottleneck, in place with a scratch output */
static int
res_forward(const struct nic_res *r, float *x, int C, int H, int W)
{
    size_t plane = (size_t)H * W;
    int mid = C / 2;
    float *a = malloc(plane * mid * sizeof(float));
    float *b = malloc(plane * mid * sizeof(float));
    float *c = malloc(plane * C * sizeof(float));
    int ret = 0;

    if (!a || !b || !c) {
        free(a); free(b); free(c);
        return -ENOMEM;
    }
    nic_conv2d(&r->c0, x, H, W, a);
    nic_relu(a, plane * mid);
    nic_conv2d(&r->c2, a, H, W, b);
    nic_relu(b, plane * mid);
    nic_conv2d(&r->c4, b, H, W, c);
    for (size_t i = 0; i < plane * C; i++)
        x[i] += c[i];
    free(a); free(b); free(c);
    return ret;
}

/* ------------------------------------------------------------- decode */

/* h_s(z_hat) -> (2M) x yh x yw, the trunk the group heads read */
static float *
hyper_synthesis(const struct nic_model *m, const float *z_hat, int zh, int zw, int yh, int yw)
{
    const struct nic_grouped *g = &m->g;
    int H = zh, W = zw, N = m->N;
    float *t1, *t2, *ms;

    t1 = nic_subpel(&g->hs_sub[0], z_hat, &H, &W);
    if (!t1)
        return NULL;
    nic_relu(t1, (size_t)N * H * W);
    t2 = nic_subpel(&g->hs_sub[1], t1, &H, &W);
    free(t1);
    if (!t2)
        return NULL;
    nic_relu(t2, (size_t)(N * 3 / 2) * H * W);
    ms = malloc((size_t)2 * m->M * (size_t)yh * yw * sizeof(float));
    if (ms)
        nic_conv2d(&g->hs_out, t2, yh, yw, ms);
    free(t2);
    return ms;
}

/* g_s(y_hat) -> cropped RGB */
static int
grouped_synthesize(const struct nic_model *m, float *y_hat, int yh, int yw,
                   uint32_t width, uint32_t height, uint8_t *rgb)
{
    const struct nic_grouped *g = &m->g;
    int H = yh, W = yw, N = m->N;
    float *cur = y_hat;

    cur = swin_forward(&g->swin_s[0], y_hat, m->M, H, W, 0);
    if (!cur)
        return -ENOMEM;
    {
        float *n2 = swin_forward(&g->swin_s[1], cur, m->M, H, W, 1);
        free(cur);
        if (!n2)
            return -ENOMEM;
        cur = n2;
    }
    /* The g_s integer chains rebuild g_s exactly as python/nic/intscale.py
     * synthesize() does: sub-pixel stages and residual bodies in int8 (the
     * residual add is the one float op), the Swin blocks in float.  Files from
     * before g_s was integerised have no gss/gsr tensors and fall through to
     * the float primitives.
     *
     * The whole sequence is one GPU pipeline when the GPU can take it: these
     * 13 chains each used to upload their float input and read theirs back,
     * which at 384x256x128 is a 50 MB round trip per residual block.  The
     * fallback below is the per-chain path, kept for the CPU build and for
     * shapes the pipeline declines. */
#if defined(FFPIC_HAVE_VULKAN_NIC)
    {
        static int no_pipe = -1;
        if (no_pipe < 0)
            no_pipe = getenv("NIC_NO_GSPIPE") != NULL;
        if (m->has_int_net && m->int_net.has_gs >= 2 && !no_pipe) {
            int oh, ow;
            float *gz = NULL;
            if (vk_nic_run_gs(&m->int_net, cur, H, W, &gz, &oh, &ow) == 0 && gz) {
                free(cur);
                cur = gz;
                H = oh;
                W = ow;
                goto crop;
            }
        }
    }
#endif
    for (int st = 0; st < 4; st++) {
        float *up;
        if (m->has_int_net && m->int_net.has_gs) {
            /* int8 sub-pixel: the chain applies PixelShuffle after its conv,
             * so nic_int_run returns the upsampled float, like nic_subpel */
            int oh, ow;
            up = nic_int_run(&m->int_net.gs_sub[st], cur, H, W, &oh, &ow);
            if (up) {
                H = oh;
                W = ow;
            }
        } else {
            {
                /* nic_subpel is conv2d + PixelShuffle; the conv is the part
                 * worth the GPU round trip, so only it is redirected */
                float *nc = malloc((size_t)g->gs_sub[st].cout * (size_t)H * W *
                                   sizeof(float));
                if (!nc)
                    return -ENOMEM;
                conv2d_fast(&g->gs_sub[st], cur, H, W, nc);
                up = nic_subpel_from(nc, &g->gs_sub[st], H, W);
                free(nc);
                if (up) {
                    H *= 2;
                    W *= 2;
                }
            }
        }
        free(cur);
        if (!up)
            return -ENOMEM;
        cur = up;
        if (st < 3)
            for (int b = 0; b < g->res_blocks; b++) {
                if (m->has_int_net && m->int_net.has_gs >= 2) {
                    /* residual body in int8; nic_int_run adds the float input
                     * back and returns a fresh buffer, like res_forward */
                    int oh, ow;
                    float *out = nic_int_run(&m->int_net.gs_res[st][b], cur, H, W,
                                             &oh, &ow);
                    if (!out) {
                        free(cur);
                        return -ENOMEM;
                    }
                    free(cur);
                    cur = out;
                } else if (res_forward(&g->gs_res[st][b], cur, N, H, W)) {
                    free(cur);
                    return -ENOMEM;
                }
            }
    }
#if defined(FFPIC_HAVE_VULKAN_NIC)
crop:
#endif
    {
        size_t plane = (size_t)H * W;
        for (uint32_t r = 0; r < height; r++)
            for (uint32_t c = 0; c < width; c++)
                for (int k = 0; k < 3; k++) {
                    float v = cur[k * plane + (size_t)r * W + c];
                    v = v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v);
                    rgb[((size_t)r * width + c) * 3 + k] = (uint8_t)rintf(v * 255.0f);
                }
    }
    free(cur);
    return 0;
}

/* The table index for a predicted scale, matching GaussianConditional.
 * A prediction must beat a boundary by SCALE_EPS (relative) to move up a
 * table, so float differences between this code and PyTorch cannot change the
 * choice near a boundary.  SCALE_EPS is defined in nic_internal.h, the same
 * 1e-3 the Python side uses.
 *
 * Binary search over the scale table: the thresholds increase with s, so idx
 * is just "how many thresholds this scale beats", which a search finds in six
 * comparisons instead of 63.  The comparison is the same
 * double > double*(1+eps) test, so the index is unchanged. */
static int
scale_index(const struct nic_model *m, float scale)
{
    int lo = 0, hi = m->gc.count - 1;
    double s = (double)scale;

    while (lo < hi) {
        int mid = lo + (hi - lo) / 2;
        if (s > (double)m->scales[mid] * (1.0 + NIC_SCALE_EPS))
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo;
}

/* Decode the y stream for one group's one pass into y_hat group k. */
static int
code_group(const struct nic_model *m, struct rans_dec *dec, int k, int gk,
           const float *mean, const float *scale, int yh, int yw,
           float *y_hat_group, int half)
{
    size_t plane = (size_t)yh * yw;
    int *pos = malloc(plane * sizeof(int));
    (void)k;   /* only used by the removed QLOG trace */
    int npos = 0, ret = 0;

    if (!pos)
        return -ENOMEM;
    /* the pass's positions, row-major: y[0, s:s+g][:, mask] flattens these
     * first, then the next channel */
    for (int y = 0; y < yh; y++)
        for (int x = 0; x < yw; x++)
            if ((((y + x) & 1) == 0) == (half == 0))
                pos[npos++] = y * yw + x;
    for (int c = 0; c < gk && !ret; c++)
        for (int i = 0; i < npos; i++) {
            size_t p = (size_t)pos[i];
            int idx = scale_index(m, scale[(size_t)c * plane + p]);
            int32_t q;
            if ((ret = rans_dec_symbol_lut(dec, m->gc.cdf[idx],
                                           m->gc.lut + (size_t)idx * RANS_LUT_SIZE,
                                           m->gc.n[idx], &q)))
                break;
            y_hat_group[(size_t)c * plane + p] =
                (float)((int64_t)q + m->gc.offsets[idx]) + mean[(size_t)c * plane + p];
        }
    free(pos);
    return ret;
}

int
nic_grouped_decode(const struct nic_model *m, const struct nic_info *info,
                   const uint8_t *body, size_t body_len, uint8_t *rgb)
{
    const struct nic_grouped *g = &m->g;
    struct rans_dec dec;
    float *z_hat = NULL, *trunk = NULL, *y_hat = NULL, *spat = NULL;
    float *mean = NULL, *scale = NULL, *cat = NULL;
    float *chan_ctx = NULL;       /* cc output for this group, or NULL */
    int hp, wp, zh, zw, yh, yw, ret;
    size_t zplane, yplane, plane;
    int M = m->M;

    hp = (int)((info->height + NIC_ALIGN - 1) / NIC_ALIGN * NIC_ALIGN);
    wp = (int)((info->width + NIC_ALIGN - 1) / NIC_ALIGN * NIC_ALIGN);
    zh = hp / 64;
    zw = wp / 64;
    yh = hp / 16;
    yw = wp / 16;
    zplane = (size_t)zh * zw;
    yplane = (size_t)yh * yw;
    plane = yplane;

    /* z */
    ret = -ENOMEM;
    z_hat = malloc((size_t)m->N * zplane * sizeof(float));
    if (!z_hat)
        goto done;
    if ((ret = rans_dec_init(&dec, body, info->z_len)))
        goto done;
    for (int c = 0; c < m->N; c++)
        for (size_t i = 0; i < zplane; i++) {
            int32_t s;
            if ((ret = rans_dec_symbol_lut(&dec, m->eb.cdf[c],
                                           m->eb.lut + (size_t)c * RANS_LUT_SIZE,
                                           m->eb.n[c], &s)))
                goto done;
            z_hat[c * zplane + i] = (float)((int64_t)s + m->eb.offsets[c]) + m->eb_medians[c];
        }

    int zhO, zwO;
    if (m->has_int_net)
        trunk = nic_int_run(&m->int_net.hs, z_hat, zh, zw, &zhO, &zwO);
    else
        trunk = hyper_synthesis(m, z_hat, zh, zw, yh, yw);
    if (!trunk)
        goto done;
    y_hat = calloc((size_t)M * yplane, sizeof(float));
    spat = malloc(plane * g->ctx * sizeof(float));
    mean = malloc(plane * 2 * M * sizeof(float));
    scale = malloc(plane * 2 * M * sizeof(float));
    cat = malloc(plane * (2 * M + 2 * g->ctx) * sizeof(float));
    if (!y_hat || !spat || !mean || !scale || !cat)
        goto done;

    if ((ret = rans_dec_init(&dec, body + info->z_len, body_len - info->z_len)))
        goto done;

    int start = 0;
    for (int k = 0; k < g->ngroups; k++) {
        int gk = g->groups[k];
        int cdims = 0;

        if (k) {
            int oh, ow;
            if (m->has_int_net) {
                float *ccin = malloc((size_t)start * plane * sizeof(float));
                if (!ccin) {
                    ret = -ENOMEM;
                    goto done;
                }
                memcpy(ccin, y_hat, (size_t)start * plane * sizeof(float));
                chan_ctx = nic_int_run(&m->int_net.cc[k], ccin, yh, yw, &oh, &ow);
                free(ccin);
            } else {
                float *a = malloc(plane * g->ctx * sizeof(float));
                float *c = malloc(plane * g->ctx * sizeof(float));
                if (!a || !c) {
                    free(a); free(c);
                    ret = -ENOMEM;
                    goto done;
                }
                nic_conv2d(&g->cc0[k], y_hat, yh, yw, a);
                nic_relu(a, plane * g->ctx);
                nic_conv2d(&g->cc2[k], a, yh, yw, c);
                free(a);
                chan_ctx = c;
            }
            if (!chan_ctx) {
                ret = -ENOMEM;
                goto done;
            }
            cdims = g->ctx;
        }
        for (int half = 0; half < 2; half++) {
            /* head input = [trunk, chan_ctx?, spat] */
            size_t off = 0;
            for (size_t i = 0; i < plane * 2 * M; i++)
                cat[i] = trunk[i];
            off = plane * 2 * M;
            if (cdims) {
                memcpy(cat + off, chan_ctx, plane * cdims * sizeof(float));
                off += plane * cdims;
            }
            if (half == 0) {
                memset(spat, 0, plane * g->ctx * sizeof(float));
            } else {
                /* sc over the anchors of this group, computed from y_hat
                 * with the non-anchors zeroed */
                float *anch = calloc((size_t)gk * plane, sizeof(float));
                if (!anch) {
                    ret = -ENOMEM;
                    goto done;
                }
                for (int c = 0; c < gk; c++)
                    for (int y = 0; y < yh; y++)
                        for (int x = 0; x < yw; x++)
                            if (((y + x) & 1) == 0)
                                anch[(size_t)c * plane + (size_t)y * yw + x] =
                                    y_hat[(size_t)(start + c) * plane + (size_t)y * yw + x];
                if (m->has_int_net) {
                    int oh, ow;
                    float *s = nic_int_run(&m->int_net.sc[k], anch, yh, yw, &oh, &ow);
                    free(anch);
                    if (!s) {
                        ret = -ENOMEM;
                        goto done;
                    }
                    memcpy(spat, s, plane * g->ctx * sizeof(float));
                    free(s);
                } else {
                    float *tmp = malloc(plane * g->ctx * sizeof(float));
                    if (!tmp) {
                        free(anch);
                        ret = -ENOMEM;
                        goto done;
                    }
                    nic_conv2d(&g->sc[k], anch, yh, yw, tmp);
                    free(anch);
                    memcpy(spat, tmp, plane * g->ctx * sizeof(float));
                    free(tmp);
                }
            }
            memcpy(cat + off, spat, plane * g->ctx * sizeof(float));

            /* head: cat -> mean, scale */
            if (m->has_int_net) {
                int oh, ow;
                float *o = nic_int_run(&m->int_net.head[k], cat, yh, yw, &oh, &ow);
                if (!o) {
                    ret = -ENOMEM;
                    goto done;
                }
                for (int c = 0; c < gk; c++) {
                    memcpy(mean + (size_t)c * plane, o + (size_t)c * plane,
                           plane * sizeof(float));
                    memcpy(scale + (size_t)c * plane, o + (size_t)(gk + c) * plane,
                           plane * sizeof(float));
                }
                free(o);
            } else {
                float *h1 = malloc(plane * g->hidden * sizeof(float));
                float *h2 = malloc(plane * g->hidden * sizeof(float));
                float *o = malloc(plane * 2 * gk * sizeof(float));
                if (!h1 || !h2 || !o) {
                    free(h1); free(h2); free(o);
                    ret = -ENOMEM;
                    goto done;
                }
                nic_conv2d(&g->head[k].c0, cat, yh, yw, h1);
                nic_relu(h1, plane * g->hidden);
                nic_conv2d(&g->head[k].c2, h1, yh, yw, h2);
                nic_relu(h2, plane * g->hidden);
                nic_conv2d(&g->head[k].c4, h2, yh, yw, o);
                free(h1); free(h2);
                for (int c = 0; c < gk; c++) {
                    memcpy(mean + (size_t)c * plane, o + (size_t)c * plane,
                           plane * sizeof(float));
                    memcpy(scale + (size_t)c * plane, o + (size_t)(gk + c) * plane,
                           plane * sizeof(float));
                }
                free(o);
            }
            if ((ret = code_group(m, &dec, k, gk, mean, scale, yh, yw,
                                  y_hat + (size_t)start * plane, half)))
                goto done;
        }
        free(chan_ctx);
        chan_ctx = NULL;
        start += gk;
    }

    ret = grouped_synthesize(m, y_hat, yh, yw, info->width, info->height, rgb);
done:
    free(z_hat); free(trunk); free(y_hat); free(spat);
    free(mean); free(scale); free(cat);
    free(chan_ctx);
    return ret;
}

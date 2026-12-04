/* The Swin GPU operators against their C references.
 *
 * vk_nic_swin_prep fuses layer norm, the zero pad + roll and the window
 * gather, and must reproduce layer_norm() followed by the gather bit for bit:
 * it accumulates in double and rounds where the C code rounds.  The attention
 * kernel follows attention_window() step for step but cannot be bit-exact -
 * the GPU's exp() is not glibc's expf() - so it is checked to a tolerance that
 * a wrong order of operations or a mis-indexed head would blow through.
 *
 * Skips itself (exit 0) when there is no compute device.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "vk_nic.h"

/* layer_norm() as coding/nic_grouped.c does it: double mean and variance,
 * one rounding to float at each of the three sites. */
static void
layer_norm(float *x, int C, int H, int W, const float *w, const float *b)
{
    size_t plane = (size_t)H * W;
    for (size_t p = 0; p < plane; p++) {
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
            /* the shader has `precise` on each of these three steps, so it
             * rounds three times.  This build enables FMA (-march=native), and
             * plain float expressions would contract the last product and the
             * add, differing from the shader by an ulp.  C89 `volatile` holds
             * the intermediate value, which stops the contraction the same
             * way GCC's `#pragma STDC FP_CONTRACT OFF` would. */
            volatile float a = (float)(*q - mean);
            volatile float t = a * (float)var;
            volatile float u = t * w[c];
            *q = u + b[c];
        }
    }
}

/* pad -> layer norm -> roll -> gather, the C path swin_forward takes when the
 * GPU is not used.  label is unused here; the reference needs only the shape */
static void
ref_prep(const float *xin, int C, int H, int W, int ws, int step,
         const float *nw, const float *nb, float *tok, int *nwin_out)
{
    int hp = (H + ws - 1) / ws * ws, wp = (W + ws - 1) / ws * ws;
    int nwy = hp / ws, nwx = wp / ws, nw_ = nwy * nwx, n = ws * ws;
    size_t plane = (size_t)H * W, pp = (size_t)hp * wp;
    float *p = calloc(pp * C, sizeof(float));

    for (int c = 0; c < C; c++)
        for (int y = 0; y < H; y++)
            memcpy(p + (size_t)c * pp + (size_t)y * wp,
                   xin + (size_t)c * plane + (size_t)y * W,
                   (size_t)W * sizeof(float));
    layer_norm(p, C, hp, wp, nw, nb);
    if (step) {
        /* roll by (step, step) with wraparound */
        float *r = malloc(pp * C * sizeof(float));
        for (int c = 0; c < C; c++)
            for (int y = 0; y < hp; y++) {
                const float *s = p + (size_t)c * pp +
                                 (size_t)((y + step) % hp) * wp;
                float *d = r + (size_t)c * pp + (size_t)y * wp;
                memcpy(d, s + step, (size_t)(wp - step) * sizeof(float));
                memcpy(d + (wp - step), s, (size_t)step * sizeof(float));
            }
        free(p);
        p = r;
    }
    for (int wy = 0; wy < nwy; wy++)
        for (int wx = 0; wx < nwx; wx++)
            for (int t = 0; t < n; t++) {
                int y = wy * ws + t / ws, x = wx * ws + t % ws;
                float *d = tok + ((size_t)(wy * nwx + wx) * n + t) * C;
                for (int c = 0; c < C; c++)
                    d[c] = p[(size_t)c * pp + (size_t)y * wp + x];
            }
    *nwin_out = nw_;
    free(p);
}

/* attention_window() from coding/nic_grouped.c, verbatim arithmetic */
static void
ref_attn(const float *qkv, const float *mask, const float *rb, float *out,
         int n, int dim, int heads, int dh)
{
    float *att = malloc((size_t)n * n * sizeof(float));
    float qscale = (float)pow((double)dh, -0.5);

    for (int hd = 0; hd < heads; hd++)
        for (int qi = 0; qi < n; qi++) {
            const float *mk = mask + (size_t)qi * n;
            for (int ki = 0; ki < n; ki++) {
                float sdot = 0.0f;
                for (int d = 0; d < dh; d++)
                    sdot += qkv[(size_t)qi * 3 * dim + hd * dh + d] * qscale *
                            qkv[(size_t)ki * 3 * dim + dim + hd * dh + d];
                sdot += rb[((size_t)hd * n + qi) * n + ki];
                sdot += mk[ki];
                att[(size_t)qi * n + ki] = sdot;
            }
            float mx = -INFINITY;
            for (int ki = 0; ki < n; ki++)
                if (att[(size_t)qi * n + ki] > mx)
                    mx = att[(size_t)qi * n + ki];
            int any = 0;
            for (int ki = 0; ki < n; ki++)
                any |= (mk[ki] == 0.0f);
            float sum = 0.0f;
            for (int ki = 0; ki < n; ki++) {
                float e = !any ? expf(att[(size_t)qi * n + ki] - mx)
                               : (mk[ki] != 0.0f
                                      ? 0.0f
                                      : expf(att[(size_t)qi * n + ki] - mx));
                att[(size_t)qi * n + ki] = e;
                sum += e;
            }
            for (int ki = 0; ki < n; ki++)
                att[(size_t)qi * n + ki] /= sum;
            for (int d = 0; d < dh; d++) {
                float v = 0.0f;
                for (int ki = 0; ki < n; ki++)
                    v += att[(size_t)qi * n + ki] *
                         qkv[(size_t)ki * 3 * dim + 2 * dim + hd * dh + d];
                out[(size_t)qi * dim + hd * dh + d] = v;
            }
        }
    free(att);
}

static unsigned rng = 12345;

static float
rnd(float lo, float hi)
{
    rng = rng * 1103515245u + 12345u;
    return lo + (hi - lo) * (float)((rng >> 8) & 0xFFFF) / 65536.0f;
}

/* the label table build_label() produces: (region + 1) * 2 + rolled-validity */
static void
ref_label(int hp, int wp, int h, int w, int ws, int step, int32_t *lab)
{
    for (int y = 0; y < hp; y++)
        for (int x = 0; x < wp; x++)
            lab[y * wp + x] = -1;
    if (step) {
        int cnt = 0;
        for (int a = 0; a < 3; a++) {
            int y0 = a == 0 ? 0 : (a == 1 ? hp - ws : hp - step);
            int y1 = a == 0 ? hp - ws : (a == 1 ? hp - step : hp);
            for (int b = 0; b < 3; b++) {
                int x0 = b == 0 ? 0 : (b == 1 ? wp - ws : wp - step);
                int x1 = b == 0 ? wp - ws : (b == 1 ? wp - step : wp);
                for (int y = y0; y < y1; y++)
                    for (int x = x0; x < x1; x++)
                        lab[y * wp + x] = cnt;
                cnt++;
            }
        }
    }
    {
        int32_t *tmp = malloc((size_t)hp * wp * sizeof(int32_t));
        for (int y = 0; y < hp; y++)
            for (int x = 0; x < wp; x++) {
                if (step) {
                    int sy = (y + step) % hp, sx = (x + step) % wp;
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

int
main(void)
{
    if (vk_nic_available() != 1) {
        puts("no compute device, skipping");
        return 0;
    }

    int rc_all = 0;

    /* the g_s geometry: 192 channels, 32 x 48, 8x8 windows, both shift states */
    {
        int C = 192, H = 32, W = 48, ws = 8, n = ws * ws;
        int hp = (H + ws - 1) / ws * ws, wp = (W + ws - 1) / ws * ws;
        int steps[2] = { 0, ws / 2 };

        for (int ci = 0; ci < 2; ci++) {
            int step = steps[ci];
            float *x = malloc((size_t)C * H * W * sizeof(float));
            float *nw = malloc(C * sizeof(float)), *nb = malloc(C * sizeof(float));
            for (size_t i = 0; i < (size_t)C * H * W; i++)
                x[i] = rnd(-3, 3);
            for (int c = 0; c < C; c++) {
                nw[c] = rnd(0.5f, 1.5f);
                nb[c] = rnd(-1, 1);
            }
            int32_t *lab = malloc((size_t)hp * wp * sizeof(int32_t));
            ref_label(hp, wp, H, W, ws, step, lab);

            int rn;
            float *ref = malloc((size_t)(hp / ws) * (wp / ws) * n * C *
                                sizeof(float));
            ref_prep(x, C, H, W, ws, step, nw, nb, ref, &rn);

            float *tok = NULL, *msk = NULL;
            int gn = 0;
            int rc = vk_nic_swin_prep(x, C, H, W, ws, step, nw, nb, lab,
                                      &tok, &msk, &gn);
            printf("prep C=%d %dx%d ws=%d step=%d: rc=%d nwin=%d/%d ",
                   C, H, W, ws, step, rc, gn, rn);
            if (rc == 0 && gn == rn) {
                long tot = (long)gn * n * C, bad = 0;
                for (long i = 0; i < tot; i++)
                    if (memcmp(&ref[i], &tok[i], 4))
                        bad++;
                printf("%ld of %ld differ\n", bad, tot);
                if (bad)
                    rc_all = 1;
                free(tok);
                free(msk);
            } else {
                printf("unexpected rc or window count\n");
                rc_all = 1;
            }
            free(x); free(nw); free(nb); free(lab); free(ref);
        }
    }

    /* one batch of windows through the attention kernel */
    {
        int n = 64, dim = 192, heads = 8, dh = dim / heads, nb = 6;
        float *qkv = malloc((size_t)nb * n * 3 * dim * sizeof(float));
        float *mask = malloc((size_t)nb * n * n * sizeof(float));
        float *rb = malloc((size_t)heads * n * n * sizeof(float));
        float *gout = malloc((size_t)nb * n * dim * sizeof(float));
        float *rout = malloc((size_t)nb * n * dim * sizeof(float));

        for (size_t i = 0; i < (size_t)nb * n * 3 * dim; i++)
            qkv[i] = rnd(-2, 2);
        for (size_t i = 0; i < (size_t)nb * n * n; i++)
            mask[i] = rnd(0, 1) < 0.15f ? -100.0f : 0.0f;
        /* the diagonal always shares the query's region, so it stays visible */
        for (int b = 0; b < nb; b++)
            for (int q = 0; q < n; q++)
                mask[((size_t)b * n + q) * n + q] = 0.0f;
        for (size_t i = 0; i < (size_t)heads * n * n; i++)
            rb[i] = rnd(-0.5f, 0.5f);

        int rc = vk_nic_swin_attn(qkv, mask, rb, nb, n, dim, heads, gout);
        printf("attn: rc=%d ", rc);
        if (rc == 0) {
            for (int b = 0; b < nb; b++)
                ref_attn(qkv + (size_t)b * n * 3 * dim,
                         mask + (size_t)b * n * n, rb,
                         rout + (size_t)b * n * dim, n, dim, heads, dh);
            /* the scores are O(1) and the weights average over n keys, so a
             * few ulp in exp cannot move the output by more than ~1e-5; an
             * indexing or ordering mistake moves it by O(1) */
            double maxd = 0.0;
            for (long i = 0; i < (long)nb * n * dim; i++) {
                double d = fabs((double)rout[i] - gout[i]);
                if (d > maxd)
                    maxd = d;
            }
            printf("max|diff|=%.3g\n", maxd);
            if (maxd > 1e-4)
                rc_all = 1;
        } else {
            putchar('\n');
            rc_all = 1;
        }
        free(qkv); free(mask); free(rb); free(gout); free(rout);
    }

    vk_nic_uninit();
    if (rc_all)
        puts("FAIL");
    return rc_all;
}

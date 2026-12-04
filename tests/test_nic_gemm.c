/* Bit-exactness of the Vulkan float GEMM against the C linear().
 *
 * The Swin blocks feed a decoder whose output is compared bit for bit against
 * a reference, so the GPU path has to round exactly like the CPU one: one
 * float accumulator per output, ascending i, a multiply then an add with no
 * FMA contraction on either side.  The reference here is linear()'s inner
 * loop; on the GPU side the shader carries `precise` for the same reason.
 *
 * Skips silently when the machine has no Vulkan compute device, like
 * test_dct does for its idct cases.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "vk_nic.h"

static unsigned g_seed = 987654321u;

static float
rnd(float lo, float hi)
{
    g_seed = g_seed * 1103515245u + 12345u;
    float u = (float)((g_seed >> 8) & 0xFFFFFF) / 16777216.0f;
    return lo + (hi - lo) * u;
}

/* exactly linear() in coding/nic_grouped.c */
static void
ref_linear(const float *W, const float *b, const float *x, int cin, float *y, int cout)
{
    for (int o = 0; o < cout; o++) {
        float s = b[o];
        const float *r = W + (size_t)o * cin;
        for (int i = 0; i < cin; i++)
            s += r[i] * x[i];
        y[o] = s;
    }
}

int
main(void)
{
    /* (cin, cout, nb) for the four projections the Swin blocks run - qkv,
     * proj, mlp in, mlp out - at window batches and at whole-map batches */
    static const int shapes[][3] = {
        { 192, 576,  64 }, { 192, 576, 384 },
        { 192, 192,  64 }, { 192, 192, 384 },
        { 192, 384,  64 }, { 192, 384, 384 },
        { 384, 192,  64 }, { 384, 192, 384 },
        { 192, 576,   6 }, { 192, 192, 100 }
    };
    int nsh = (int)(sizeof shapes / sizeof *shapes);
    int bad_total = 0;

    if (vk_nic_available() != 1) {
        puts("no vulkan compute device; gemm test skipped");
        return 0;
    }

    for (int s = 0; s < nsh; s++) {
        int cin = shapes[s][0], cout = shapes[s][1], nb = shapes[s][2];
        float *x = malloc((size_t)nb * cin * sizeof(float));
        float *w = malloc((size_t)cout * cin * sizeof(float));
        float *b = malloc((size_t)cout * sizeof(float));
        float *y = malloc((size_t)nb * cout * sizeof(float));
        float *ref = malloc((size_t)nb * cout * sizeof(float));
        if (!x || !w || !b || !y || !ref) {
            printf("out of memory\n");
            return 1;
        }
        for (size_t i = 0; i < (size_t)nb * cin; i++)
            x[i] = rnd(-4.0f, 4.0f);
        for (size_t i = 0; i < (size_t)cout * cin; i++)
            w[i] = rnd(-0.2f, 0.2f);
        for (int i = 0; i < cout; i++)
            b[i] = rnd(-1.0f, 1.0f);
        for (int j = 0; j < nb; j++)
            ref_linear(w, b, x + (size_t)j * cin, cin, ref + (size_t)j * cout, cout);

        int rc = vk_nic_gemm(x, cin, w, b, cout, y, nb);
        int bad = 0, first = -1;
        double worst = 0.0;
        if (rc == 0)
            for (size_t i = 0; i < (size_t)nb * cout; i++)
                if (memcmp(&y[i], &ref[i], sizeof(float))) {
                    double d = fabs((double)y[i] - (double)ref[i]);
                    if (d > worst)
                        worst = d;
                    if (first < 0)
                        first = (int)i;
                    bad++;
                }
        if (bad) {
            printf("gemm cin=%d cout=%d nb=%d: %d of %d differ, worst %.3g, "
                   "first at %d\n", cin, cout, nb, bad, nb * cout, worst, first);
            bad_total += bad;
        }
        free(x); free(w); free(b); free(y); free(ref);
    }

    /* The epilogues the Swin MLP folds into its two projections.  The residual
     * add (epi 2) is exact: both the C add and the shader round e + v once.
     * The GELU (epi 1) is the shader's A&S erf, which is a float approximation
     * and is checked against glibc erff to a tolerance instead. */
    {
        int cin = 384, cout = 192, nb = 320;   /* w2's shape: 2*dim -> dim */
        float *x = malloc((size_t)nb * cin * sizeof(float));
        float *w = malloc((size_t)cout * cin * sizeof(float));
        float *b = malloc((size_t)cout * sizeof(float));
        float *res = malloc((size_t)nb * cout * sizeof(float));
        float *y = malloc((size_t)nb * cout * sizeof(float));
        float *ref = malloc((size_t)nb * cout * sizeof(float));
        float *lin = malloc((size_t)cout * sizeof(float));
        unsigned seed2 = 999;
        (void)seed2;
        for (size_t i = 0; i < (size_t)nb * cin; i++)
            x[i] = rnd(-3.0f, 3.0f);
        for (size_t i = 0; i < (size_t)cout * cin; i++)
            w[i] = rnd(-0.1f, 0.1f);
        for (int i = 0; i < cout; i++)
            b[i] = rnd(-0.5f, 0.5f);
        for (size_t i = 0; i < (size_t)nb * cout; i++)
            res[i] = rnd(-2.0f, 2.0f);

        /* residual add, planar: y[o*nb+j] = res[o*nb+j] + linear(...)[o] */
        memcpy(y, res, (size_t)nb * cout * sizeof(float));
        int rc = vk_nic_gemm_epi(x, cin, w, b, cout, res, y, nb, 2 | 4);
        int bad = 0;
        if (rc == 0) {
            /* build the reference in y's planar layout: res first, the
             * projection added per element, as the C code's `t += tout` */
            for (size_t i = 0; i < (size_t)nb * cout; i++)
                ref[i] = res[i];
            for (int j = 0; j < nb; j++) {
                ref_linear(w, b, x + (size_t)j * cin, cin, lin, cout);
                for (int o = 0; o < cout; o++)
                    ref[(size_t)o * nb + j] += lin[o];
            }
            for (size_t i = 0; i < (size_t)nb * cout; i++)
                if (memcmp(&y[i], &ref[i], sizeof(float)))
                    bad++;
        }
        printf("gemm epi residual: rc=%d %d of %d differ\n", rc, bad, nb * cout);
        if (rc != 0 || bad)
            bad_total += bad ? bad : 1;

        /* GELU: row-major, compared to gelu(linear(...)) in double */
        memset(ref, 0, (size_t)nb * cout * sizeof(float));
        rc = vk_nic_gemm_epi(x, cin, w, b, cout, NULL, y, nb, 1);
        if (rc == 0) {
            double worst = 0.0;
            for (int j = 0; j < nb; j++) {
                ref_linear(w, b, x + (size_t)j * cin, cin, lin, cout);
                for (int o = 0; o < cout; o++) {
                    double v = 0.5 * (double)lin[o] *
                               (1.0 + erf((double)lin[o] * 0.70710678));
                    double d = fabs((double)y[(size_t)j * cout + o] - v);
                    if (d > worst)
                        worst = d;
                }
            }
            /* A&S 7.1.26 is good to ~5e-7 in float; anything larger means the
             * epilogue is not applying the function it claims to */
            printf("gemm epi gelu: rc=%d max abs=%.3g\n", rc, worst);
            if (worst > 1e-5)
                bad_total++;
        } else {
            printf("gemm epi gelu: rc=%d\n", rc);
            bad_total++;
        }
        free(x); free(w); free(b); free(res); free(y); free(ref); free(lin);
    }
    vk_nic_uninit();
    if (bad_total) {
        printf("gemm differs from the C linear on %d values\n", bad_total);
        return 1;
    }
    puts("gemm bit-exact");
    return 0;
}

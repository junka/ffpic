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
    vk_nic_uninit();
    if (bad_total) {
        printf("gemm differs from the C linear on %d values\n", bad_total);
        return 1;
    }
    puts("gemm bit-exact");
    return 0;
}

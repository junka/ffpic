/* Bit-exactness of vk_nic_fconv against conv2d_scalar (nic_common.c).
 *
 * The g_s stages feed a decoder whose output is compared bit for bit against
 * a reference, so the GPU conv has to walk the reduction in the same order as
 * the C loop - channel c outer, tap inner - and contract the same way.  gcc
 * compiles that inner loop to vfmadd213ss under -march=native, so the shader
 * uses fma() as well.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "vk_nic.h"

static unsigned g_seed = 24681357u;

static float
rnd(float lo, float hi)
{
    g_seed = g_seed * 1103515245u + 12345u;
    float u = (float)((g_seed >> 8) & 0xFFFFFF) / 16777216.0f;
    return lo + (hi - lo) * u;
}

/* the loop in conv2d_scalar, unchanged */
static void
ref_conv(const float *in, int cin, int H, int W, const float *w,
         const float *b, int cout, int k, float *out)
{
    size_t plane = (size_t)H * W;
    int p = k / 2;

    for (int o = 0; o < cout; o++) {
        float *op = out + (size_t)o * plane;
        for (size_t i = 0; i < plane; i++)
            op[i] = b[o];
        for (int c = 0; c < cin; c++) {
            const float *ip = in + (size_t)c * plane;
            const float *wk = w + ((size_t)o * cin + c) * k * k;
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

int
main(void)
{
    /* the g_s sub-pixel and residual shapes: stage 0 at 48x32 up to the last
     * stage at 384x256, three output channels at the end */
    static const int shapes[][4] = {
        { 192, 192,  48,  32 }, { 192,  96,  96,  64 },
        {  96,  96, 192, 128 }, {  96,  48, 384, 256 },
        {  48,  48, 384, 256 }, {  48,  12, 384, 256 },
        {  12,   3, 384, 256 }, { 192, 192,  32,  48 }
    };
    static const int ks[] = { 3, 5 };
    int bad_total = 0;

    if (vk_nic_available() != 1) {
        puts("no vulkan compute device; conv test skipped");
        return 0;
    }
    for (int ki = 0; ki < 2; ki++) {
        int k = ks[ki];
        int nsh = (int)(sizeof shapes / sizeof *shapes);
        for (int s = 0; s < nsh; s++) {
            int cin = shapes[s][0], cout = shapes[s][1];
            int H = shapes[s][2], W = shapes[s][3];
            size_t plane = (size_t)H * W;
            float *in = malloc(plane * cin * sizeof(float));
            float *w = malloc((size_t)cout * cin * k * k * sizeof(float));
            float *b = malloc((size_t)cout * sizeof(float));
            float *out = malloc(plane * cout * sizeof(float));
            float *ref = malloc(plane * cout * sizeof(float));
            if (!in || !w || !b || !out || !ref) {
                printf("out of memory\n");
                return 1;
            }
            for (size_t i = 0; i < plane * cin; i++)
                in[i] = rnd(-3.0f, 3.0f);
            for (size_t i = 0; i < (size_t)cout * cin * k * k; i++)
                w[i] = rnd(-0.15f, 0.15f);
            for (int i = 0; i < cout; i++)
                b[i] = rnd(-1.0f, 1.0f);

            ref_conv(in, cin, H, W, w, b, cout, k, ref);
            int rc = vk_nic_fconv(in, cin, H, W, w, b, cout, k, out);
            int bad = 0, first = -1;
            double worst = 0.0;
            if (rc == 0)
                for (size_t i = 0; i < plane * cout; i++)
                    if (memcmp(&out[i], &ref[i], sizeof(float))) {
                        double d = fabs((double)out[i] - (double)ref[i]);
                        if (d > worst)
                            worst = d;
                        if (first < 0)
                            first = (int)i;
                        bad++;
                    }
            if (rc != 0) {
                printf("fconv k=%d %dx%d %d->%d: rc=%d\n", k, H, W, cin, cout, rc);
                bad_total++;
            } else if (bad) {
                printf("fconv k=%d %dx%d %d->%d: %d of %zu differ, worst %.3g, "
                       "first at %d\n", k, H, W, cin, cout, bad, plane * cout,
                       worst, first);
                bad_total += bad;
            }
            free(in); free(w); free(b); free(out); free(ref);
        }
    }
    vk_nic_uninit();
    if (bad_total) {
        printf("fconv differs from conv2d_scalar on %d values\n", bad_total);
        return 1;
    }
    puts("fconv bit-exact");
    return 0;
}

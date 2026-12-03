#ifndef _VK_NIC_H_
#define _VK_NIC_H_

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>

/*
 * Vulkan int8 convolution for the NIC decoder.
 *
 * The CPU path in coding/nic_int.c runs a layer as: planar int8 activations
 * -> padded NHWC with +128 (unsigned), int32 accumulation, planar int32 out.
 * vk_nic_conv does the same arithmetic on the GPU, so a layer can be moved
 * over without changing the result.
 *
 * Returns 0 when the layer ran, a negative errno when the GPU path is
 * unavailable or declined this shape; the caller then runs the CPU kernel.
 */
int vk_nic_available(void);

/* act:  planar int8, cin x H x W
 * wT:   int8, (k*k, cout, cin)
 * bq:   int32, cout, as stored in the file (no offset applied)
 * wsum: int32, cout, per-filter weight sums; the kernel starts each
 *       accumulator at bq - 128*wsum to cancel the +128 activation offset
 * acc:  planar int32, cout x H x W  (written)
 */
int vk_nic_conv(const int8_t *act, int cin, int H, int W,
                const int8_t *wT, const int32_t *bq, const int32_t *wsum,
                int cout, int k, int32_t *acc);

/* Batched float GEMM for the Swin blocks:
 *   y[b][o] = bias[o] + sum_i W[o][i] * x[b][i]
 *
 * The result is bit-identical to the C linear() in coding/nic_grouped.c: one
 * accumulator per output, reduction in increasing i, and an explicit fma()
 * on both sides.  x and y are NHWC (nb x cin, nb x cout); W is cout x cin.
 *
 * Returns 0 when it ran, a negative errno when the GPU path is unavailable.
 */
int vk_nic_gemm(const float *x, int cin, const float *w, const float *bias,
                int cout, float *y, int nb);

/* Float convolution for the g_s stages, bit-identical to nic_common.c
 * conv2d_scalar: the reduction walks channel c outer, tap inner, with one
 * accumulator per output element and no FMA contraction on either side.
 *
 * in:   planar float, cin x H x W
 * w:    cout x cin x k*k, as stored in the file
 * bias: cout
 * out:  planar float, cout x H x W
 */
int vk_nic_fconv(const float *in, int cin, int H, int W, const float *w,
                 const float *bias, int cout, int k, float *out);

void vk_nic_uninit(void);

#ifdef __cplusplus
}
#endif

#endif /* _VK_NIC_H_ */

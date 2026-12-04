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
struct nic_int_chain;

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

/* The same GEMM with an epilogue applied to each output element:
 *   epi bit 0: v = gelu(v)                  (the w1 projection's output)
 *   epi bit 1: v = extra[row][o] + v        (the residual add on w2)
 *
 * The epilogue folds into the GEMM's store, so it costs no extra dispatch and
 * no host round trip - which is the only reason to run gelu or the residual on
 * the GPU at all.  The GELU differs from the C erff by about 2 ulp; the
 * residual add is bit-identical.  `extra` is read only when bit 1 is set and
 * may be NULL otherwise.
 *
 * The result of epi == 0 is bit-identical to vk_nic_gemm and to the C
 * linear(); epi == 2 is bit-identical to the C add (both round v + extra
 * once).  epi == 1 or 3 carries the GELU approximation.
 */
int vk_nic_gemm_epi(const float *x, int cin, const float *w, const float *bias,
                    int cout, const float *extra, float *y, int nb, int epi);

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

/* Run a whole int8 chain with the activation resident on the GPU: one upload
 * of the quantised input, one upload of each layer's weights (a few KB), and
 * one readback of the float output.  coding/nic_int.c's nic_int_run instead
 * round-trips the activation through the host for every layer.
 *
 * Returns 0 and fills *out (a malloc'd float buffer of *outH x *outW x cout)
 * when it ran; a negative errno when the GPU cannot take this chain, in which
 * case the caller must use the CPU path.
 */
int vk_nic_chain(const struct nic_int_chain *ch, const float *in, int H, int W,
                 float **out, int *outH, int *outW);

/* Run the whole g_s half of arch 2 as one GPU pipeline: every int8 chain from
 * gs_sub[0] through gs_sub[3], including the residual bodies between them,
 * recorded into a single command buffer.  The only host round trip is the
 * input quantisation; the output is read back once.
 *
 * Returns 0 and fills *out (planar float, *outH x *outW x cout), or a negative
 * errno when the GPU path cannot take it, in which case the caller uses the
 * per-chain path in nic_grouped.c.
 */
struct nic_int_net;
int vk_nic_run_gs(const struct nic_int_net *net, const float *in, int H, int W,
                  float **out, int *outH, int *outW);

/* Swin block primitives, for the two blocks in g_s.
 *
 * vk_nic_swin_prep does layer norm + window gather in one dispatch and, when
 * `label` is given, the attention mask as well.  The layer norm is
 * double-accumulated exactly as the C code, so this operator is bit-identical
 * to layer_norm() plus the C gather.
 *
 * vk_nic_swin_attn runs attention_window() for a batch of windows.  It uses
 * the GPU's exp(), which differs from glibc's expf by up to 23 ulp, so it is
 * NOT bit-identical to the CPU path - but a perturbation of that magnitude
 * left the decoded picture unchanged, so the difference does not reach the
 * output.
 */
int vk_nic_swin_prep(const float *xin, int C, int H, int W, int ws, int step,
                     const float *nw, const float *nb, const int32_t *label,
                     float **tok, float **mask, int *nwin);
int vk_nic_swin_attn(const float *qkv, const float *mask, const float *rel_bias,
                     int nb, int n, int dim, int heads, float *out);

void vk_nic_uninit(void);

#ifdef __cplusplus
}
#endif

#endif /* _VK_NIC_H_ */

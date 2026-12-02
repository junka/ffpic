#ifndef _NIC_INT_H_
#define _NIC_INT_H_

#ifdef __cplusplus
extern "C"{
#endif

#include <stddef.h>
#include <stdint.h>

#define NIC_INT_MAX_GROUPS 16

struct tensor_dir;   /* nic_internal.h */

/*
 * Integer scale path for arch 2 (python/nic/intscale.py).
 *
 * The networks that produce an entropy-model scale — h_s, cc, sc and the
 * group heads — run here as int8 convolutions with int32 accumulation and a
 * fixed-point requantisation, so the scale that picks a CDF table is identical
 * to what Python computed, independent of float rounding.  g_s stays float.
 *
 * Parameters come from the second NICW block that intscale.export_scale_net_bytes
 * appends after the float model; nic_int_load() reads it.
 */

struct nic_int_layer {
    int cout, cin, kh, kw, stride, pad, groups;
    int subpel, relu;    /* post-ops: PixelShuffle(2) and/or ReLU */
    int8_t *wq;          /* cout, cin, kh, kw */
    float *wscale;       /* cout */
    int32_t *bq;         /* cout */
    int64_t *mult;       /* cout */
    float in_scale, out_scale;
};

struct nic_int_chain {
    int nlayers;
    struct nic_int_layer *layer;
};

struct nic_int_net {
    int M, N, ctx, hidden, ngroups, groups[NIC_INT_MAX_GROUPS];
    struct nic_int_chain hs;
    struct nic_int_chain cc[NIC_INT_MAX_GROUPS];
    struct nic_int_chain sc[NIC_INT_MAX_GROUPS];
    struct nic_int_chain head[NIC_INT_MAX_GROUPS];
};

/* Parses the integer block from a directory that already holds the float model
 * tensors (nic_parse_dir merges consecutive blocks).  Presence of an "intmeta"
 * tensor means the stream uses the integer scale path. */
int nic_int_load(const struct tensor_dir *dir, struct nic_int_net *net);
/* 1 if dir carries the integer scale block (has an intmeta tensor). */
int nic_int_present(const struct tensor_dir *dir);
void nic_int_free(struct nic_int_net *net);

/* Run one chain on a float input, returning a malloc'ed float output at the
 * same resolution after subpel/relu as the chain's last layer dictates. */
float *nic_int_run(const struct nic_int_chain *ch, const float *in, int H, int W,
                   int *outH, int *outW);

#ifdef __cplusplus
}
#endif

#endif /*_NIC_INT_H_*/

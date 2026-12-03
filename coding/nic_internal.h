/* Internals shared by nic.c (arch 1) and nic_grouped.c (arch 2).
 *
 * Not installed; both .c files in coding/ include it.  nic.h is the public
 * interface.
 */
#ifndef _NIC_INTERNAL_H_
#define _NIC_INTERNAL_H_

#ifdef __cplusplus
extern "C"{
#endif

#include <stddef.h>
#include <stdint.h>

#include "nic.h"
#include "nic_format.h"
#include "nic_int.h"
#include "rans.h"

#define NIC_MAX_CH          1024
/* the trained arch 2 decoder plus its g_s integer chains is ~690 tensors: a
 * 221-tensor float block and a 466-tensor integer block (h_s, cc, sc, head,
 * the four sub-pixel stages and the nine residual bodies).  Leave headroom for
 * a larger M or more residual blocks. */
#define NIC_MAX_TENSORS     1024
#define NIC_MAX_NDIM        4
#define NIC_ALIGN           64
#define NIC_MAX_GROUPS      16

/* relative dead band on the scale-table boundary, equal to entropy.SCALE_EPS */
#define NIC_SCALE_EPS       1e-3

enum { DT_F32 = NIC_DT_F32, DT_I32 = NIC_DT_I32, DT_I8 = NIC_DT_I8, DT_I64 = NIC_DT_I64 };

/* element size for a dtype id, 0 if unknown */
int nic_dtype_size(int dtype);
int nic_dtype_ok(int dtype);

/* ------------------------------------------------------------ tensors */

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
    size_t end;      /* bytes consumed: one block, or float + integer blocks */
};

uint32_t nic_rd_le32(const uint8_t *p);
int nic_parse_dir(const uint8_t *buf, size_t len, struct tensor_dir *dir);
/* the tensor called name with the given type and shape (dims NULL: any) */
const struct tensor *nic_find(const struct tensor_dir *dir, const char *name,
                              int dtype, int ndim, const uint32_t *dims);
float *nic_copy_f32(const struct tensor *t);
int32_t *nic_copy_i32(const struct tensor *t);

/* ------------------------------------------------------------ layers */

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
    /* Symbol lookup: lut[(x & RANS_MASK) >> LUT_SHIFT] is a symbol whose CDF
     * interval contains the start of that bucket, so a decode is a load and at
     * most a couple of steps forward instead of ~9 binary-search probes. */
    uint16_t *lut;
};

/* rans.h defines RANS_LUT_SHIFT / RANS_LUT_SIZE; nic_internal.h includes it. */

int nic_load_conv(const struct tensor_dir *dir, const char *prefix, int cout, int cin,
                  int k, struct nic_conv *cv);
int nic_load_gdn(const struct tensor_dir *dir, const char *prefix, int ch, struct nic_gdn *g);
int nic_load_tables(const struct tensor_dir *dir, const char *prefix, int count,
                    struct nic_tables *tb);
void nic_free_conv(struct nic_conv *cv);
void nic_free_tables(struct nic_tables *tb);

/* stride 1, zero padding k / 2, planar C x H x W */
void nic_conv2d(const struct nic_conv *cv, const float *in, int H, int W, float *out);
/* conv to 4C channels then PixelShuffle(2); returns a new buffer or NULL */
float *nic_subpel(const struct nic_conv *cv, const float *in, int *H, int *W);
/* PixelShuffle(2) over an already-computed conv result (the GPU path runs the
 * convolution itself and hands the buffer here). */
float *nic_subpel_from(const float *conv, const struct nic_conv *cv, int h, int w);
void nic_relu(float *x, size_t n);
/* inverse simplified GDN in place */
int nic_igdn(const struct nic_gdn *g, float *x, size_t plane);

/* ------------------------------------------------------- arch 2 model */

struct nic_swin {
    int dim, heads, ws;
    float *n1w, *n1b;          /* LayerNorm 1 */
    float *qkvw, *qkvb;        /* (3 dim, dim), (3 dim) */
    float *projw, *projb;      /* (dim, dim), (dim) */
    float *rel_bias;           /* (heads, ws*ws, ws*ws) */
    float *n2w, *n2b;          /* LayerNorm 2 */
    float *w1, *b1, *w2, *b2;  /* mlp: (2 dim, dim) then (dim, 2 dim) */
};

struct nic_res {
    struct nic_conv c0, c2, c4;   /* 1x1, 3x3, 1x1 */
};

struct nic_head {
    struct nic_conv c0, c2, c4;   /* 1x1 each: cin->hidden, hidden->hidden, hidden->2g */
};

struct nic_grouped {
    int N, M, heads, window, ctx, hidden, res_blocks;
    int ngroups, groups[NIC_MAX_GROUPS];

    struct nic_swin swin_s[2];       /* g_s.0, g_s.1 */
    struct nic_conv gs_sub[4];       /* M->N, N->N, N->N, N->3 */
    struct nic_res  gs_res[3][8];    /* 3 stages x up to 8 blocks */

    struct nic_conv hs_sub[2];       /* h_s.0.0, h_s.2.0 */
    struct nic_conv hs_out;          /* h_s.4, 1.5N -> 2M */

    struct nic_conv cc0[NIC_MAX_GROUPS], cc2[NIC_MAX_GROUPS];  /* k-1 indexes these */
    struct nic_conv sc[NIC_MAX_GROUPS];                        /* 5x5 g -> ctx */
    struct nic_head head[NIC_MAX_GROUPS];
};

#define NIC_MAX_RES_BLOCKS 8

/* --------------------------------------------------------------- model */

struct nic_model {
    int arch;
    int N, M;
    uint8_t id[NIC_ID_LEN];

    /* arch 1 */
    struct nic_conv hs[3];      /* subpel, subpel, plain */
    struct nic_conv gs[4];      /* all subpel */
    struct nic_gdn igdn[3];

    /* arch 2 */
    struct nic_grouped g;
    struct nic_int_net int_net;   /* integer scale path, if the .bin has it */
    int has_int_net;

    float *eb_medians;
    struct nic_tables eb;
    float *scales;
    struct nic_tables gc;
};

/* Load eb / gc tables and the medians (either arch). */
int nic_load_entropy(const struct tensor_dir *dir, struct nic_model *m);

/* arch 2 (nic_grouped.c): load weights from the tensor directory (the
 * entropy tables and the id are filled here too), free them, and decode a
 * stream body (the bytes after the .nic header) into RGB. */
int nic_grouped_load(const struct tensor_dir *dir, struct nic_model *m,
                     const int32_t *meta, int nmeta);
/* SHA-256(id) prefix over the whole .bin, stored in m->id */
void nic_set_id(struct nic_model *m, const uint8_t *buf, size_t len);
void nic_grouped_free(struct nic_model *m);
int nic_grouped_decode(const struct nic_model *m, const struct nic_info *info,
                       const uint8_t *body, size_t body_len, uint8_t *rgb);

#ifdef __cplusplus
}
#endif

#endif /*_NIC_INTERNAL_H_*/

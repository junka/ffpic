#ifndef _HEVC_INTERNAL_H_
#define _HEVC_INTERNAL_H_

/* Shared between the HEVC decoder translation units (hevc.c,
 * hevc_ps.c, hevc_recon.c, hevc_filter.c); not a public API. */

#include <stdbool.h>
#include <stdint.h>

#include "bitstream.h"
#include "cabac.h"
#include "hevc.h"

#pragma pack(push, 1)
struct cu_info {
    uint8_t ctDepth : 2;
    uint8_t CuPredMode : 2;
    uint8_t pcm_flag : 1;
    uint8_t cu_transquant_bypass_flag:1; //for sao
    int8_t qpy;
};
#pragma pack(pop)

struct picture {
    int16_t *pixel;
    int size;
    int y_stride;
    int uv_stride;
    int u_offset;   /* U plane starts at pixel + size for all formats */
    int v_offset;   /* V plane: 4:2:0/4:2:2 at size*3/2, 4:4:4 at size*2 */

    uint8_t *IntraPredModeY;
    uint8_t *IntraPredModeC;

    struct cu_info * info;
    uint8_t* split_transform_flag;

    struct ctu** ctus;

    int slice_num;
    struct slice_segment_header *slices;
};

/* hevc_ps.c: parameter sets, derived values and scan orders */
void hevc_byte_alignment(struct bits_vec *v);
void hevc_calc_pps_params(struct sps *sps, struct pps *pps);
void hevc_calc_sps_params(struct sps *sps);
void hevc_free_pps(struct pps *pps);
void hevc_free_sps(struct sps *sps);
void hevc_free_vps(struct vps *vps);
scanpos *hevc_init_horizontal_scan_order(int blkSize);
void hevc_init_scaling_factor(struct slice_segment_header *slice,
                              struct sps *sps, struct scaling_list_data *sld);
scanpos *hevc_init_traverse_scan_order(int blkSize);
scanpos *hevc_init_up_right_scan_order(int blkSize);
scanpos *hevc_init_vertical_scan_order(int blkSize);
struct pps *hevc_parse_pps(struct bits_vec *v);
struct sei *hevc_parse_sei(struct bits_vec *v);
struct sps *hevc_parse_sps(struct hevc_nalu_header *h, struct bits_vec *v,
                           struct vps *vps);
int hevc_parse_st_ref_set(struct bits_vec *v, struct st_ref_pic_set *st,
                          int idx, int num_short_term_ref_pic_sets,
                          const struct st_ref_pic_set *sets);
struct vps *hevc_parse_vps(struct bits_vec *v);
bool hevc_pps_tiles_fit(const struct sps *sps, const struct pps *pps);
int hevc_rbsp_trailing_bits(struct bits_vec *v);

/* hevc.c: picture state and slice data */
void hevc_free_slice_segment_header(struct slice_segment_header *slice);
struct ctu *hevc_get_ctu(struct sps *sps, struct picture *p, int rx, int ry);
uint8_t hevc_get_cu_transquant_bypass_flag(struct sps *sps, struct picture *p,
                                           int x, int y);
uint8_t hevc_get_CuPredMode(struct sps *sps, struct picture *p, int x, int y);
uint8_t hevc_get_IntraPredModeC(struct sps *sps, struct picture *p, int x,
                                int y);
uint8_t hevc_get_IntraPredModeY(struct sps *sps, struct picture *p, int x,
                                int y);
uint8_t hevc_get_pcm_flag(struct sps *sps, struct picture *p, int x, int y);
int8_t hevc_get_qpy(struct sps *sps, struct picture *p, int x, int y);
uint8_t hevc_get_split_transform_flag(struct sps *sps, struct picture *p,
                                      int xTb, int yTb, int trafoDepth);
bool hevc_process_zscan_order_block_availablity(struct slice_segment_header *slice,
                                                struct hevc_param_set *hps,
                                                int xCurr, int yCurr, int xNbY,
                                                int yNbY);
void hevc_set_qpy(struct sps *sps, struct picture *p, int x0, int y0,
                  int log2CbSize, int qpy);

/* hevc_recon.c: intra prediction */
void hevc_decode_cu_coded_intra_prediction_mode(struct slice_segment_header *slice,
                                                struct cu *cu,
                                                struct hevc_param_set *hps,
                                                int xCb, int yCb,
                                                int xBase,
                                                int yBase,
                                                int log2CbSize,
                                                struct picture *p);
int8_t hevc_process_chroma_intra_prediction_mode(struct slice_segment_header *slice,
                                                 struct hevc_param_set *hps,
                                                 int xPb, int yPb,
                                                 int intra_chroma_pred_mode,
                                                 struct picture *p);
int8_t hevc_process_luma_intra_prediction_mode(struct slice_segment_header *slice,
                                               struct hevc_param_set *hps,
                                               int xPb, int yPb, int mpm_idx,
                                               int prev_intra_luma_pred_flag,
                                               int rem_intra_luma_pred_mode,
                                               struct picture *p);

/* hevc_filter.c: in-loop filters */
void hevc_inloop_filter(struct slice_segment_header *slice, struct pps *pps,
                        struct sps *sps, struct picture *p);

#endif /* _HEVC_INTERNAL_H_ */

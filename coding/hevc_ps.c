/* HEVC parameter sets: VPS, SPS, PPS, SEI and the values derived from them. */







#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "vlog.h"
#include "utils.h"
#include "hevc.h"
#include "hevc_internal.h"

/* Defined by hevc.c via VLOG_REGISTER(hevc, DEBUG). */
extern int vlog_hevc;

int
hevc_rbsp_trailing_bits(struct bits_vec *v)
{
    uint8_t rbsp_stop_one_bit = READ_BIT(v);
    if (rbsp_stop_one_bit != 1) {
        VERR(hevc, "rbsp_stop_one_bit is %d", rbsp_stop_one_bit);
        return -EINVAL;
    }
    while (!BYTE_ALIGNED(v)) {
        SKIP_BITS(v, 1);
    }
    return 0;
}

void
hevc_byte_alignment(struct bits_vec *v)
{
    /* a malformed stream may present a zero bit here; just align and carry on */
    SKIP_BITS(v, 1);
    while (!BYTE_ALIGNED(v)) {
        SKIP_BITS(v, 1);
        VDBG(hevc, "skip 1 bit");
    }
}

static bool
more_rbsp_data(struct bits_vec *v)
{
    if (EOF_BITS(v, 1)) {
        return false;
    }
    if (TEST_BIT(v) == 1) {
        return false;
    }
    return true;
}
// table 7-5, 7-6, default value
const uint8_t ScalingList[4][6][64] = {
    {{16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16},
     {16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16},
     {16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16},
     {16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16},
     {16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16},
     {16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16}},
    {
        {16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 17, 16, 17, 16, 17, 18,
         17, 18, 18, 17, 18, 21, 19, 20, 21, 20, 19, 21, 24, 22, 22, 24,
         24, 22, 22, 24, 25, 25, 27, 30, 27, 25, 25, 29, 31, 35, 35, 31,
         29, 36, 41, 44, 41, 36, 47, 54, 54, 47, 65, 70, 65, 88, 88, 115},
        {16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 17, 16, 17, 16, 17, 18,
         17, 18, 18, 17, 18, 21, 19, 20, 21, 20, 19, 21, 24, 22, 22, 24,
         24, 22, 22, 24, 25, 25, 27, 30, 27, 25, 25, 29, 31, 35, 35, 31,
         29, 36, 41, 44, 41, 36, 47, 54, 54, 47, 65, 70, 65, 88, 88, 115},
        {16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 17, 16, 17, 16, 17, 18,
         17, 18, 18, 17, 18, 21, 19, 20, 21, 20, 19, 21, 24, 22, 22, 24,
         24, 22, 22, 24, 25, 25, 27, 30, 27, 25, 25, 29, 31, 35, 35, 31,
         29, 36, 41, 44, 41, 36, 47, 54, 54, 47, 65, 70, 65, 88, 88, 115},
        {16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 17, 17, 17, 17, 17, 18,
         18, 18, 18, 18, 18, 20, 20, 20, 20, 20, 20, 20, 24, 24, 24, 24,
         24, 24, 24, 24, 25, 25, 25, 25, 25, 25, 25, 28, 28, 28, 28, 28,
         28, 33, 33, 33, 33, 33, 41, 41, 41, 41, 54, 54, 54, 71, 71, 91},
        {16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 17, 17, 17, 17, 17, 18,
         18, 18, 18, 18, 18, 20, 20, 20, 20, 20, 20, 20, 24, 24, 24, 24,
         24, 24, 24, 24, 25, 25, 25, 25, 25, 25, 25, 28, 28, 28, 28, 28,
         28, 33, 33, 33, 33, 33, 41, 41, 41, 41, 54, 54, 54, 71, 71, 91},
        {16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 17, 17, 17, 17, 17, 18,
         18, 18, 18, 18, 18, 20, 20, 20, 20, 20, 20, 20, 24, 24, 24, 24,
         24, 24, 24, 24, 25, 25, 25, 25, 25, 25, 25, 28, 28, 28, 28, 28,
         28, 33, 33, 33, 33, 33, 41, 41, 41, 41, 54, 54, 54, 71, 71, 91},
    },
    {
        {16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 17, 16, 17, 16, 17, 18,
         17, 18, 18, 17, 18, 21, 19, 20, 21, 20, 19, 21, 24, 22, 22, 24,
         24, 22, 22, 24, 25, 25, 27, 30, 27, 25, 25, 29, 31, 35, 35, 31,
         29, 36, 41, 44, 41, 36, 47, 54, 54, 47, 65, 70, 65, 88, 88, 115},
        {16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 17, 16, 17, 16, 17, 18,
         17, 18, 18, 17, 18, 21, 19, 20, 21, 20, 19, 21, 24, 22, 22, 24,
         24, 22, 22, 24, 25, 25, 27, 30, 27, 25, 25, 29, 31, 35, 35, 31,
         29, 36, 41, 44, 41, 36, 47, 54, 54, 47, 65, 70, 65, 88, 88, 115},
        {16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 17, 16, 17, 16, 17, 18,
         17, 18, 18, 17, 18, 21, 19, 20, 21, 20, 19, 21, 24, 22, 22, 24,
         24, 22, 22, 24, 25, 25, 27, 30, 27, 25, 25, 29, 31, 35, 35, 31,
         29, 36, 41, 44, 41, 36, 47, 54, 54, 47, 65, 70, 65, 88, 88, 115},
        {16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 17, 17, 17, 17, 17, 18,
         18, 18, 18, 18, 18, 20, 20, 20, 20, 20, 20, 20, 24, 24, 24, 24,
         24, 24, 24, 24, 25, 25, 25, 25, 25, 25, 25, 28, 28, 28, 28, 28,
         28, 33, 33, 33, 33, 33, 41, 41, 41, 41, 54, 54, 54, 71, 71, 91},
        {16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 17, 17, 17, 17, 17, 18,
         18, 18, 18, 18, 18, 20, 20, 20, 20, 20, 20, 20, 24, 24, 24, 24,
         24, 24, 24, 24, 25, 25, 25, 25, 25, 25, 25, 28, 28, 28, 28, 28,
         28, 33, 33, 33, 33, 33, 41, 41, 41, 41, 54, 54, 54, 71, 71, 91},
        {16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 17, 17, 17, 17, 17, 18,
         18, 18, 18, 18, 18, 20, 20, 20, 20, 20, 20, 20, 24, 24, 24, 24,
         24, 24, 24, 24, 25, 25, 25, 25, 25, 25, 25, 28, 28, 28, 28, 28,
         28, 33, 33, 33, 33, 33, 41, 41, 41, 41, 54, 54, 54, 71, 71, 91},
    },
    {
        {16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 17, 16, 17, 16, 17, 18,
         17, 18, 18, 17, 18, 21, 19, 20, 21, 20, 19, 21, 24, 22, 22, 24,
         24, 22, 22, 24, 25, 25, 27, 30, 27, 25, 25, 29, 31, 35, 35, 31,
         29, 36, 41, 44, 41, 36, 47, 54, 54, 47, 65, 70, 65, 88, 88, 115},
        {16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 17, 16, 17, 16, 17, 18,
         17, 18, 18, 17, 18, 21, 19, 20, 21, 20, 19, 21, 24, 22, 22, 24,
         24, 22, 22, 24, 25, 25, 27, 30, 27, 25, 25, 29, 31, 35, 35, 31,
         29, 36, 41, 44, 41, 36, 47, 54, 54, 47, 65, 70, 65, 88, 88, 115},
        {16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 17, 16, 17, 16, 17, 18,
         17, 18, 18, 17, 18, 21, 19, 20, 21, 20, 19, 21, 24, 22, 22, 24,
         24, 22, 22, 24, 25, 25, 27, 30, 27, 25, 25, 29, 31, 35, 35, 31,
         29, 36, 41, 44, 41, 36, 47, 54, 54, 47, 65, 70, 65, 88, 88, 115},
        {16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 17, 17, 17, 17, 17, 18,
         18, 18, 18, 18, 18, 20, 20, 20, 20, 20, 20, 20, 24, 24, 24, 24,
         24, 24, 24, 24, 25, 25, 25, 25, 25, 25, 25, 28, 28, 28, 28, 28,
         28, 33, 33, 33, 33, 33, 41, 41, 41, 41, 54, 54, 54, 71, 71, 91},
        {16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 17, 17, 17, 17, 17, 18,
         18, 18, 18, 18, 18, 20, 20, 20, 20, 20, 20, 20, 24, 24, 24, 24,
         24, 24, 24, 24, 25, 25, 25, 25, 25, 25, 25, 28, 28, 28, 28, 28,
         28, 33, 33, 33, 33, 33, 41, 41, 41, 41, 54, 54, 54, 71, 71, 91},
        {16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 17, 17, 17, 17, 17, 18,
         18, 18, 18, 18, 18, 20, 20, 20, 20, 20, 20, 20, 24, 24, 24, 24,
         24, 24, 24, 24, 25, 25, 25, 25, 25, 25, 25, 28, 28, 28, 28, 28,
         28, 33, 33, 33, 33, 33, 41, 41, 41, 41, 54, 54, 54, 71, 71, 91},
    }
};

/* see 7.3.4 */
static void
parse_scaling_list_data(struct bits_vec *v, struct scaling_list_data *sld)
{
    VDBG(hevc, "parse_scaling_list_data");

    int refMatrixId;
    // table 7-3, sizeid 0 means 4X4, 1 means 8X8, 2 means 16X16, 3 means 32X32
    for (int sizeid = 0; sizeid < 4; sizeid ++) {
        for (int mid = 0; mid < 6; mid += (sizeid == 3)?3:1) {
            sld->scaling_list_pred_mode_flag[sizeid][mid] = READ_BIT(v);
            if (!sld->scaling_list_pred_mode_flag[sizeid][mid]) {
                sld->scaling_list_pred_matrix_id_delta[sizeid][mid] = GOL_UE(v);
                /* the delta picks a reference matrix, an out of range value
                 * would read before ScalingList[sizeid][0] */
                uint32_t max_delta = (sizeid == 3) ? mid / 3 : mid;
                if (sld->scaling_list_pred_matrix_id_delta[sizeid][mid] > max_delta) {
                    VERR(hevc, "scaling_list_pred_matrix_id_delta %u is out of range",
                         sld->scaling_list_pred_matrix_id_delta[sizeid][mid]);
                    sld->scaling_list_pred_matrix_id_delta[sizeid][mid] = max_delta;
                }
                refMatrixId = mid - sld->scaling_list_pred_matrix_id_delta[sizeid][mid] *
                              (sizeid == 3 ? 3 : 1);
                if (sld->scaling_list_pred_matrix_id_delta[sizeid][mid] == 0) {
                    for (int i = 0; i < MIN(63, (1 << (4 + (sizeid << 1))) - 1); i++) {
                      sld->scalinglist[sizeid][mid][i] = ScalingList[sizeid][mid][i];
                    }
                } else {
                    for (int i = 0; i < MIN(63, (1 << (4 + (sizeid << 1))) - 1); i++) {
                      sld->scalinglist[sizeid][mid][i] =  ScalingList[sizeid][refMatrixId][i];
                    }
                }

                if (sld->scaling_list_pred_matrix_id_delta[sizeid][mid] == 0 &&
                    sizeid > 1) {
                    sld->scaling_list_dc_coef_minus8[sizeid - 2][mid] = 8;
                } else if (sld->scaling_list_pred_matrix_id_delta[sizeid][mid] != 0 &&
                           sizeid > 1) {
                    sld->scaling_list_dc_coef_minus8[sizeid - 2][mid] =
                        sld->scaling_list_dc_coef_minus8[sizeid - 2][refMatrixId];
                }
            } else {
                uint8_t nextcoef = 8;
                sld->coefNum = MIN(64, 1 << (4 + (sizeid<<1)));
                if (sizeid > 1) {
                    sld->scaling_list_dc_coef_minus8[sizeid-2][mid] = GOL_SE(v);

                    // refMatrixId = mid - sld->scaling_list_pred_matrix_id_delta[sizeid][mid] *
                    //           (sizeid == 3 ? 3 : 1);
                    // if (sld->scaling_list_pred_matrix_id_delta[sizeid][mid] != 0) {
                    //     sld->scaling_list_dc_coef_minus8[sizeid - 2][mid] =
                    //         sld->scaling_list_dc_coef_minus8[sizeid - 2][refMatrixId];
                    // }
                    nextcoef = sld->scaling_list_dc_coef_minus8[sizeid-2][mid] + 8;
                }
                for (int i = 0; i < sld->coefNum; i ++) {
                    sld->scaling_list_delta_coef[i] = GOL_SE(v);
                    nextcoef = (nextcoef + sld->scaling_list_delta_coef[i] + 256) % 256;
                    sld->scalinglist[sizeid][mid][i] = nextcoef;
                }
            }
        }
    }
}

void hevc_init_scaling_factor(struct slice_segment_header *slice, struct sps *sps, struct scaling_list_data *sld)
{
    // if (sizeid == 0) {
        for (int mid = 0; mid < 6; mid++) {
            for (int i = 0; i < 16; i++) {
                int x = slice->ScanOrder[2][0][i].x;
                int y = slice->ScanOrder[2][0][i].y;
                slice->ScalingFactor[0][mid][x][y] = sld->scalinglist[0][mid][i];
            }
        }
    // } else if (sizeid == 1) {
        for (int mid = 0; mid < 6; mid++) {
            for (int i = 0; i < 64; i++) {
                int x = slice->ScanOrder[3][0][i].x;
                int y = slice->ScanOrder[3][0][i].y;
                slice->ScalingFactor[1][mid][x][y] = sld->scalinglist[1][mid][i];
            }
        }
    // } else if (sizeid == 2) {
        for (int mid = 0; mid < 6; mid++) {
            for (int i = 0; i < 64; i++) {
                int x = slice->ScanOrder[3][0][i].x;
                int y = slice->ScanOrder[3][0][i].y;
                for (int j = 0; j < 2; j++) {
                    for (int k = 0; k < 2; k++) {
                      slice->ScalingFactor[2][mid][x * 2 + k][y * 2 + j] = ScalingList[2][mid][i];
                      slice->ScalingFactor[2][mid][0][0] = sld->scaling_list_dc_coef_minus8[0][mid] + 8;
                    }
                }
            }
        }
    // } else if (sizeid == 3) {
        for (int mid = 0; mid < 4; mid += 3) {
            for (int i = 0; i < 64; i++) {
                int x = slice->ScanOrder[3][0][i].x;
                int y = slice->ScanOrder[3][0][i].y;
                for (int j = 0; j < 4; j++) {
                    for (int k = 0; k < 4; k++) {
                      slice->ScalingFactor[3][mid][x * 4 + k][y * 4 + j] = ScalingList[3][mid][i];
                      slice->ScalingFactor[3][mid][0][0] = sld->scaling_list_dc_coef_minus8[1][mid] + 8;
                    }
                }
            }
        }
    // }
    if (sps->ChromaArrayType == 3) {
        for (int mid = 1; mid == 1 || mid == 2 || mid == 4 || mid == 5;
             mid += 1) {
            for (int i = 0; i < 64; i++) {
                int x = slice->ScanOrder[3][0][i].x;
                int y = slice->ScanOrder[3][0][i].y;
                for (int j = 0; j < 4; j++) {
                    for (int k = 0; k < 4; k++) {
                      slice->ScalingFactor[3][mid][x * 4 + k][y * 4 + j] =
                          ScalingList[2][mid][i];
                    }
                }
            }
            slice->ScalingFactor[3][mid][0][0] =
                sld->scaling_list_dc_coef_minus8[0][mid] + 8;
        }
    }
}

/* see (I-10)*/
static int
ViewIdxfromvps(int picX)
{
    return picX;
}
/* see (I-11)*/
static int UNUSED ViewIdVal(struct vps *vps, int picX) {
    return vps->vps_ext ? vps->vps_ext->view_id_val[ViewIdxfromvps(picX)] : 0;
}

/* See Annex A: Profiles, tiers and levels*/
#define JUDGE_PROFILE(name, value) ((name##_idc == value) || (name##_compatibility_flag & (1 << value)))


// see 7.3.3 
static void
parse_profile_tier_level(struct bits_vec *v, struct profile_tier_level *ptl,
        uint8_t profilepresentFlag, uint8_t maxNumSubLayersMinus1)
{
    VDBG(hevc, "profile flag %d, num %d", profilepresentFlag, maxNumSubLayersMinus1);
    if (profilepresentFlag) {
        ptl->general_profile_space = READ_BITS(v, 2);
        ptl->general_tier_flag = READ_BIT(v);
        ptl->general_profile_idc = READ_BITS(v, 5);
        for (int i = 0; i < 32; i ++) {
            ptl->general_profile_compatibility_flag |= ((uint32_t)READ_BIT(v) << i);
        }
        VDBG(hevc, "general_profile %d idc %d, flag 0x%x", ptl->general_profile_space, ptl->general_profile_idc, ptl->general_profile_compatibility_flag);
        ptl->general_progressive_source_flag = READ_BIT(v);
        ptl->general_interlaced_source_flag = READ_BIT(v);
        ptl->general_non_packed_constraint_flag = READ_BIT(v);
        ptl->general_frame_only_constraint_flag = READ_BIT(v);
#if 0
        if (JUDGE_PROFILE(ptl->general_profile, 4) || JUDGE_PROFILE(ptl->general_profile, 5) ||
            JUDGE_PROFILE(ptl->general_profile, 6) || JUDGE_PROFILE(ptl->general_profile, 7) ||
            JUDGE_PROFILE(ptl->general_profile, 8) || JUDGE_PROFILE(ptl->general_profile, 9) ||
            JUDGE_PROFILE(ptl->general_profile, 10) || JUDGE_PROFILE(ptl->general_profile, 11))
        {
            ptl->general_max_12bit_constraint_flag = READ_BIT(v);
            ptl->general_max_10bit_constraint_flag = READ_BIT(v);
            ptl->general_max_8bit_constraint_flag = READ_BIT(v);
            ptl->general_max_422chroma_constraint_flag = READ_BIT(v);
            ptl->general_max_420chroma_constraint_flag = READ_BIT(v);
            ptl->general_max_monochrome_constraint_flag = READ_BIT(v);
            ptl->general_intra_constraint_flag = READ_BIT(v);
            ptl->general_one_picture_only_constraint_flag = READ_BIT(v);
            ptl->general_lower_bit_rate_constraint_flag = READ_BIT(v);
            if (JUDGE_PROFILE(ptl->general_profile, 5) || JUDGE_PROFILE(ptl->general_profile, 9) ||
                JUDGE_PROFILE(ptl->general_profile, 10) || JUDGE_PROFILE(ptl->general_profile, 11)) {
                ptl->general_max_14bit_constraint_flag = READ_BIT(v);
                SKIP_BITS(v, 33);
            } else {
                SKIP_BITS(v, 34);
            }
        } else if (JUDGE_PROFILE(ptl->general_profile, 2)) {
            SKIP_BITS(v, 7);
            ptl->general_one_picture_only_constraint_flag = READ_BIT(v);
            VDBG(hevc, "one_picture_only_constraint %d", ptl->general_one_picture_only_constraint_flag);
            SKIP_BITS(v, 35);
        } else {
            SKIP_BITS(v, 43);
        }
        if (JUDGE_PROFILE(ptl->general_profile, 1) || JUDGE_PROFILE(ptl->general_profile, 2) ||
            JUDGE_PROFILE(ptl->general_profile, 3) || JUDGE_PROFILE(ptl->general_profile, 4) ||
            JUDGE_PROFILE(ptl->general_profile, 5) || JUDGE_PROFILE(ptl->general_profile, 9) ||
            JUDGE_PROFILE(ptl->general_profile, 11))
        {
            ptl->general_inbld_flag = READ_BIT(v);
            VDBG(hevc, "general_inbld_flag %d", ptl->general_inbld_flag);
        } else {
            SKIP_BITS(v, 1);
        }
#else
        SKIP_BITS(v, 44);
#endif
    }
    ptl->general_level_idc = READ_BITS(v, 8);
    for (int i = 0; i < maxNumSubLayersMinus1; i ++) {
        ptl->sub_layer_flag[i].sub_layer_profile_present_flag = READ_BIT(v);
        ptl->sub_layer_flag[i].sub_layer_level_present_flag = READ_BIT(v);
    }
    if (maxNumSubLayersMinus1 > 0) {
        for (int i = maxNumSubLayersMinus1; i < 8; i ++) {
            SKIP_BITS(v, 2);
        }
    }
    ptl->sublayers = calloc(maxNumSubLayersMinus1 + 1, sizeof(struct sub_layer));
    for (int i = 0; i < maxNumSubLayersMinus1; i ++) {
        if (ptl->sub_layer_flag[i].sub_layer_profile_present_flag) {
            ptl->sublayers[i].sub_layer_profile_space = READ_BITS(v, 2);
            ptl->sublayers[i].sub_layer_tier_flag = READ_BIT(v);
            ptl->sublayers[i].sub_layer_profile_idc = READ_BITS(v, 5);
            for (int j = 0; j < 32; j ++) {
                ptl->sublayers[i].sub_layer_profile_compatibility_flag |= (uint32_t)READ_BIT(v) << j;
            }
            ptl->sublayers[i].sub_layer_progressive_source_flag = READ_BIT(v);
            ptl->sublayers[i].sub_layer_interlaced_source_flag = READ_BIT(v);
            ptl->sublayers[i].sub_layer_non_packed_constraint_flag = READ_BIT(v);
            ptl->sublayers[i].sub_layer_frame_only_constraint_flag = READ_BIT(v);
#if 0
            if (JUDGE_PROFILE(ptl->sublayers[i].sub_layer_profile, 4) || JUDGE_PROFILE(ptl->sublayers[i].sub_layer_profile, 5) ||
                JUDGE_PROFILE(ptl->sublayers[i].sub_layer_profile, 6) || JUDGE_PROFILE(ptl->sublayers[i].sub_layer_profile, 7) ||
                JUDGE_PROFILE(ptl->sublayers[i].sub_layer_profile, 8) || JUDGE_PROFILE(ptl->sublayers[i].sub_layer_profile, 9) ||
                JUDGE_PROFILE(ptl->sublayers[i].sub_layer_profile, 10) || JUDGE_PROFILE(ptl->sublayers[i].sub_layer_profile, 11))
            {
                ptl->sublayers[i].sub_layer_max_12bit_constraint_flag = READ_BIT(v);
                ptl->sublayers[i].sub_layer_max_10bit_constraint_flag = READ_BIT(v);
                ptl->sublayers[i].sub_layer_max_8bit_constraint_flag = READ_BIT(v);
                ptl->sublayers[i].sub_layer_max_422chroma_constraint_flag = READ_BIT(v);
                ptl->sublayers[i].sub_layer_max_420chroma_constraint_flag = READ_BIT(v);
                ptl->sublayers[i].sub_layer_max_monochrome_constraint_flag = READ_BIT(v);
                ptl->sublayers[i].sub_layer_intra_constraint_flag = READ_BIT(v);
                ptl->sublayers[i].sub_layer_one_picture_only_constraint_flag = READ_BIT(v);
                ptl->sublayers[i].sub_layer_lower_bit_rate_constraint_flag = READ_BIT(v);
                if (JUDGE_PROFILE(ptl->sublayers[i].sub_layer_profile, 5) || JUDGE_PROFILE(ptl->sublayers[i].sub_layer_profile, 9) ||
                    JUDGE_PROFILE(ptl->sublayers[i].sub_layer_profile, 10) || JUDGE_PROFILE(ptl->sublayers[i].sub_layer_profile, 11))
                {
                    ptl->sublayers[i].sub_layer_max_14bit_constraint_flag = READ_BIT(v);
                    SKIP_BITS(v, 33);
                } else {
                    SKIP_BITS(v, 34);
                }
            } else if (JUDGE_PROFILE(ptl->sublayers[i].sub_layer_profile, 2)) {
                SKIP_BITS(v, 7);
                ptl->sublayers[i].sub_layer_one_picture_only_constraint_flag = READ_BIT(v);
                SKIP_BITS(v, 35);
            } else {
                SKIP_BITS(v, 43);
            }
            if (JUDGE_PROFILE(ptl->sublayers[i].sub_layer_profile, 1) || JUDGE_PROFILE(ptl->sublayers[i].sub_layer_profile, 2) ||
                JUDGE_PROFILE(ptl->sublayers[i].sub_layer_profile, 3) || JUDGE_PROFILE(ptl->sublayers[i].sub_layer_profile, 4) ||
                JUDGE_PROFILE(ptl->sublayers[i].sub_layer_profile, 5) || JUDGE_PROFILE(ptl->sublayers[i].sub_layer_profile, 9) ||
                JUDGE_PROFILE(ptl->sublayers[i].sub_layer_profile, 11))
            {
                ptl->sublayers[i].sub_layer_inbld_flag = READ_BIT(v);
            } else {
                SKIP_BITS(v, 1);
            }
#else
            SKIP_BITS(v, 44);
#endif
        }
        if (ptl->sub_layer_flag[i].sub_layer_level_present_flag) {
            ptl->sublayers[i].sub_layer_level_idc = READ_BITS(v, 8);
        }
    }
}

static void
parse_sub_layer_hrd_parameters(struct bits_vec *v, struct sub_layer_hrd_parameters * sub,
        int cpb_cnt_minus1, int sub_pic_hrd_params_present_flag)
{
    sub->CpbCnt = cpb_cnt_minus1 + 1;
    sub->cpb = calloc(sub->CpbCnt, sizeof(struct cpb));
    for (int i = 0; i < sub->CpbCnt; i ++) {
        sub->cpb[i].bit_rate_value_minus1 = GOL_UE(v);
        sub->cpb[i].cpb_size_value_minus1 = GOL_UE(v);
        if (sub_pic_hrd_params_present_flag) {
            sub->cpb[i].cpb_size_du_value_minus1 = GOL_UE(v);
            sub->cpb[i].bit_rate_du_value_minus1 = GOL_UE(v);
        }
        sub->cpb[i].cbr_flag = READ_BIT(v);
    }
}

static void
parse_hrd_parameters(struct bits_vec *v, struct hrd_parameters *hrd,
                    uint8_t commonInfPresentFlag, int maxNumSubLayersMinus1)
{
    if (commonInfPresentFlag) {
        hrd->nal_hrd_parameters_present_flag = READ_BIT(v);
        hrd->vcl_hrd_parameters_present_flag = READ_BIT(v);
        if (hrd->nal_hrd_parameters_present_flag || hrd->vcl_hrd_parameters_present_flag) {
            hrd->sub_pic_hrd_params_present_flag = READ_BIT(v);
            if (hrd->sub_pic_hrd_params_present_flag) {
                hrd->tick_divisor_minus2 = READ_BITS(v, 8);
                hrd->du_cpb_removal_delay_increment_length_minus1 = READ_BITS(v, 5);
                hrd->sub_pic_cpb_params_in_pic_timing_sei_flag = READ_BIT(v);
                hrd->dpb_output_delay_du_length_minus1 = READ_BITS(v, 5);
            }
            hrd->bit_rate_scale = READ_BITS(v, 4);
            hrd->cpb_size_scale = READ_BITS(v, 4);
            if (hrd->sub_pic_hrd_params_present_flag) {
                hrd->cpb_size_du_scale = READ_BITS(v, 4);
            }
            hrd->initial_cpb_removal_delay_length_minus1 = READ_BITS(v, 5);
            hrd->au_cpb_removal_delay_length_minus1 = READ_BITS(v, 5);
            hrd->dpb_output_delay_length_minus1 = READ_BITS(v, 5);
        }
    }
    for (int i = 0; i < maxNumSubLayersMinus1; i ++) {
        hrd->hrd_layer[i].fixed_pic_rate_general_flag = READ_BIT(v);
        if (!hrd->hrd_layer[i].fixed_pic_rate_general_flag) {
            hrd->hrd_layer[i].fixed_pic_rate_within_cvs_flag = READ_BIT(v);
            if (hrd->hrd_layer[i].fixed_pic_rate_within_cvs_flag) {
                hrd->hrd_layer[i].elemental_duration_in_tc_minus1 = GOL_UE(v);
            }
        } else {
            hrd->hrd_layer[i].low_delay_hrd_flag =  READ_BIT(v);
            if (!hrd->hrd_layer[i].low_delay_hrd_flag) {
                hrd->hrd_layer[i].cpb_cnt_minus1 = GOL_UE(v);
            }
        }
        if (hrd->nal_hrd_parameters_present_flag) {
            hrd->hrd_layer[i].nal_hrd = calloc(1, sizeof(struct sub_layer_hrd_parameters));
            parse_sub_layer_hrd_parameters(v, hrd->hrd_layer[i].nal_hrd, hrd->hrd_layer[i].cpb_cnt_minus1, hrd->sub_pic_hrd_params_present_flag);
        }
        if (hrd->vcl_hrd_parameters_present_flag) {
            hrd->hrd_layer[i].vcl_hrd = calloc(1, sizeof(struct sub_layer_hrd_parameters));
            parse_sub_layer_hrd_parameters(v, hrd->hrd_layer[i].vcl_hrd, hrd->hrd_layer[i].cpb_cnt_minus1, hrd->sub_pic_hrd_params_present_flag);

        }   
    }
}

static void
parse_vui(struct bits_vec *v, struct vui_parameters *vui, int sps_max_sub_layer_minus1)
{
    vui->aspect_ratio_info_present_flag = READ_BIT(v);
    if (vui->aspect_ratio_info_present_flag) {
        vui->aspect_ratio_idc = READ_BITS(v, 8);
        if (vui->aspect_ratio_idc == EXTENDED_SAR) {
            vui->sar_width = READ_BITS(v, 16);
            vui->sar_height = READ_BITS(v, 16);
        }
    }
    vui->overscan_info_present_flag = READ_BIT(v);
    if (vui->overscan_info_present_flag) {
        vui->overscan_appropriate_flag = READ_BIT(v);
    }
    vui->video_signal_type_present_flag = READ_BIT(v);
    if (vui->video_signal_type_present_flag) {
        vui->video_format = READ_BITS(v, 3);
        vui->video_full_range_flag = READ_BIT(v);
        vui->colour_description_present_flag = READ_BIT(v);
        if (vui->colour_description_present_flag) {
            vui->colour_primaries = READ_BITS(v, 8);
            vui->transfer_characteristics = READ_BITS(v, 8);
            vui->matrix_coeffs = READ_BITS(v, 8);
        }
        VDBG(hevc, "vui: video_format %d, full_range %d, description %d, "
             "primaries %d, transfer %d, matrix %d", vui->video_format,
             vui->video_full_range_flag, vui->colour_description_present_flag,
             vui->colour_primaries, vui->transfer_characteristics,
             vui->matrix_coeffs);
    }
    vui->chroma_loc_info_present_flag = READ_BIT(v);
    if (vui->chroma_loc_info_present_flag) {
        vui->chroma_sample_loc_type_top_field = GOL_UE(v);
        vui->chroma_sample_loc_type_bottom_field = GOL_UE(v);
    }
    vui->neutral_chroma_indication_flag = READ_BIT(v);
    vui->field_seq_flag = READ_BIT(v);
    vui->frame_field_info_present_flag = READ_BIT(v);
    vui->default_display_window_flag = READ_BIT(v);
    if (vui->default_display_window_flag) {
        vui->def_disp_win_left_offset = GOL_UE(v);
        vui->def_disp_win_right_offset = GOL_UE(v);
        vui->def_disp_win_top_offset = GOL_UE(v);
        vui->def_disp_win_bottom_offset = GOL_UE(v);
    }
    vui->vui_timing_info_present_flag = READ_BIT(v);
    if (vui->vui_timing_info_present_flag) {
        vui->vui_num_units_in_tick = READ_BITS(v, 32);
        vui->vui_time_scale = READ_BITS(v, 32);
        // float max_framerate = (float)vui->vui_time_scale / (float)vui->vui_num_units_in_tick;
        vui->vui_poc_proportional_to_timing_flag = READ_BIT(v);
        if (vui->vui_poc_proportional_to_timing_flag) {
            vui->vui_num_ticks_poc_diff_one_minus1 = GOL_UE(v);
        }
        vui->vui_hrd_parameters_present_flag = READ_BIT(v);
        if (vui->vui_hrd_parameters_present_flag) {
            vui->vui_hrd_para = calloc(1, sizeof(struct hrd_parameters));
            parse_hrd_parameters(v, vui->vui_hrd_para, 1, sps_max_sub_layer_minus1);
        }
        vui->bitstream_restriction_flag = READ_BIT(v);
        if (vui->bitstream_restriction_flag) {
            vui->tiles_fixed_structure_flag = READ_BIT(v);
            vui->motion_vectors_over_pic_boundaries_flag = READ_BIT(v);
            vui->restricted_ref_pic_lists_flag = READ_BIT(v);
            vui->min_spatial_segmentation_idc = GOL_UE(v);
            vui->max_bytes_per_pic_denom = GOL_UE(v);
            vui->max_bits_per_min_cu_denom = GOL_UE(v);
            vui->log2_max_mv_length_horizontal = GOL_UE(v);
            vui->log2_max_mv_length_vertical = GOL_UE(v);
        }
    }
}

static void
parse_color_mapping_table(struct bits_vec *v, struct color_mapping_table *t)
{
    t->num_cm_ref_layers_minus1 = GOL_UE(v);
    /* F.7.4.3.3.8: 0..61, and cm_ref_layer_id[] has 64 entries; stop like
     * the num_ref_loc_offsets check in the caller does */
    if (t->num_cm_ref_layers_minus1 > 61) {
        VERR(hevc, "num_cm_ref_layers_minus1 %u out of range",
             t->num_cm_ref_layers_minus1);
        t->num_cm_ref_layers_minus1 = 0;
        return;
    }
    for (uint32_t i = 0; i <= t->num_cm_ref_layers_minus1; i ++) {
        t->cm_ref_layer_id[i] = READ_BITS(v, 6);
    }
    t->cm_octant_depth = READ_BITS(v, 2);
    t->cm_y_part_num_log2 = READ_BITS(v, 2);
    t->luma_bit_depth_cm_input_minus8 = GOL_UE(v);
    t->chroma_bit_depth_cm_input_minus8 = GOL_UE(v);
    t->luma_bit_depth_cm_output_minus8 = GOL_UE(v);
    t->chroma_bit_depth_cm_output_minus8 = GOL_UE(v);
    t->cm_res_quant_bits = READ_BITS(v, 2);
    t->cm_delta_flc_bits_minus1 = READ_BITS(v, 2);
    if (t->cm_octant_depth == 1) {
        t->cm_adapt_threshold_u_delta = GOL_SE(v);
        t->cm_adapt_threshold_v_delta = GOL_SE(v);
    }
    // color _mapping 
}

static int
parse_pps_range_extension(struct bits_vec *v, struct pps *pps)
{
    struct pps_range_extension *pps_range = &pps->pps_range_ext;
    if (pps->transform_skip_enabled_flag) {
        pps_range->log2_max_transform_skip_block_size_minus2 = GOL_UE(v);
    } else {
        pps_range->log2_max_transform_skip_block_size_minus2 = 0;
    }
    pps_range->cross_component_prediction_enabled_flag = READ_BIT(v);
    pps_range->chroma_qp_offset_list_enabled_flag = READ_BIT(v);
    if (pps_range->chroma_qp_offset_list_enabled_flag) {
        pps_range->diff_cu_chroma_qp_offset_depth = GOL_UE(v);
        pps_range->chroma_qp_offset_list_len_minus1 = GOL_UE(v);
        /* 7.4.3.3.2: 0..5, the size of cb/cr_qp_offset_list */
        if (pps_range->chroma_qp_offset_list_len_minus1 > 5) {
            VERR(hevc, "chroma_qp_offset_list_len_minus1 %u out of range",
                 pps_range->chroma_qp_offset_list_len_minus1);
            return -EINVAL;
        }
        for (uint32_t i = 0; i <= pps_range->chroma_qp_offset_list_len_minus1; i ++) {
            pps_range->cb_qp_offset_list[i] = GOL_SE(v);
            pps_range->cr_qp_offset_list[i] = GOL_SE(v);
        }
    }
    pps_range->log2_sao_offset_scale_luma = GOL_UE(v);
    pps_range->log2_sao_offset_scale_chroma = GOL_UE(v);
    /* 7.4.3.3.2: 0..Max(0, BitDepth - 10), and bit depths stop at 16 */
    if (pps_range->log2_sao_offset_scale_luma > 6 ||
        pps_range->log2_sao_offset_scale_chroma > 6) {
        VERR(hevc, "log2_sao_offset_scale %u / %u out of range",
             pps_range->log2_sao_offset_scale_luma,
             pps_range->log2_sao_offset_scale_chroma);
        return -EINVAL;
    }
    return 0;
}

static void
parse_pps_multilayer_extension(struct bits_vec *v, struct pps_multilayer_extension *multilayer)
{
    multilayer->poc_reset_info_present_flag = READ_BIT(v);
    multilayer->pps_infer_scaling_list_flag = READ_BIT(v);
    if (multilayer->pps_infer_scaling_list_flag) {
        multilayer->pps_scaling_list_ref_layer_id = READ_BITS(v, 6);
    }
    multilayer->num_ref_loc_offsets = GOL_UE(v);
    /* F.7.4.3.3.7: at most one per layer, and reflayer[] has 64 entries */
    if (multilayer->num_ref_loc_offsets > 64) {
        VERR(hevc, "pps num_ref_loc_offsets %u out of range",
             multilayer->num_ref_loc_offsets);
        multilayer->num_ref_loc_offsets = 0;
        return;
    }
    for (uint32_t i = 0; i < multilayer->num_ref_loc_offsets; i ++) {
        multilayer->reflayer[i].ref_loc_offset_layer_id = READ_BITS(v, 6);
        multilayer->reflayer[i].scaled_ref_layer_offset_present_flag = READ_BIT(v);
        if (multilayer->reflayer[i].scaled_ref_layer_offset_present_flag) {
            multilayer->reflayer[i].scaled_ref_layer_left_offset = GOL_SE(v);
            multilayer->reflayer[i].scaled_ref_layer_top_offset = GOL_SE(v);
            multilayer->reflayer[i].scaled_ref_layer_right_offset = GOL_SE(v);
            multilayer->reflayer[i].scaled_ref_layer_bottom_offset = GOL_SE(v);
        }
        multilayer->reflayer[i].ref_region_offset_present_flag = READ_BIT(v);
        if (multilayer->reflayer[i].ref_region_offset_present_flag) {
            multilayer->reflayer[i].ref_region_left_offset = GOL_SE(v);
            multilayer->reflayer[i].ref_region_top_offset = GOL_SE(v);
            multilayer->reflayer[i].ref_region_right_offset = GOL_SE(v);
            multilayer->reflayer[i].ref_region_bottom_offset = GOL_SE(v);
        }
        multilayer->reflayer[i].resample_phase_set_present_flag = READ_BIT(v);
        if (multilayer->reflayer[i].resample_phase_set_present_flag) {
            multilayer->reflayer[i].phase_hor_luma = GOL_UE(v);
            multilayer->reflayer[i].phase_ver_luma = GOL_UE(v);
            multilayer->reflayer[i].phase_hor_chroma_plus8 = GOL_UE(v);
            multilayer->reflayer[i].phase_ver_chroma_plus8 = GOL_UE(v);
        }
    }
    multilayer->colour_mapping_enabled_flag = READ_BIT(v);
    if (multilayer->colour_mapping_enabled_flag) {
        multilayer->color_map = calloc(1, sizeof(struct color_mapping_table));
        parse_color_mapping_table(v, multilayer->color_map);
    }
}

static void
parse_pps_3d_extension(struct bits_vec *v, struct pps_3d_extension *pps_3d_ext)
{
    pps_3d_ext->dlts_present_flag = READ_BIT(v);
    if (pps_3d_ext->dlts_present_flag) {
        pps_3d_ext->pps_depth_layers_minus1 = READ_BITS(v, 6);
        pps_3d_ext->pps_bit_depth_for_depth_layers_minus8 = READ_BITS(v, 4);
        for (int8_t i = 0; i < pps_3d_ext->pps_depth_layers_minus1; i ++) {
            pps_3d_ext->pps_3d_layers[i].dlt_flag = READ_BIT(v);
            if (pps_3d_ext->pps_3d_layers[i].dlt_flag) {
                pps_3d_ext->pps_3d_layers[i].dlt_pred_flag = READ_BIT(v);
                if (!pps_3d_ext->pps_3d_layers[i].dlt_pred_flag) {
                    pps_3d_ext->pps_3d_layers[i].dlt_val_flags_present_flag = READ_BIT(v);
                }
                if (pps_3d_ext->pps_3d_layers[i].dlt_val_flags_present_flag) {
                    for (int j = 0; j < (1 << (pps_3d_ext->pps_bit_depth_for_depth_layers_minus8 + 8)) - 1; j ++) {
                        pps_3d_ext->pps_3d_layers[i].dlt_value_flag[j] = READ_BIT(v);
                    }
                } else {
                    //delta_dlt
                    int vl = pps_3d_ext->pps_bit_depth_for_depth_layers_minus8 + 8;
                    pps_3d_ext->pps_3d_layers[i].num_val_delta_dlt = READ_BITS(v, vl);
                    if (pps_3d_ext->pps_3d_layers[i].num_val_delta_dlt > 0) {
                        if (pps_3d_ext->pps_3d_layers[i].num_val_delta_dlt > 1) {
                            pps_3d_ext->pps_3d_layers[i].max_diff = READ_BITS(v, vl);
                        }
                        if (pps_3d_ext->pps_3d_layers[i].num_val_delta_dlt > 2 &&
                                pps_3d_ext->pps_3d_layers[i].max_diff > 0) {
                            pps_3d_ext->pps_3d_layers[i].min_diff_minus1 = READ_BITS(v, log2ceil(pps_3d_ext->pps_3d_layers[i].max_diff + 1));
                        }
                        pps_3d_ext->pps_3d_layers[i].delta_dlt_val0 = READ_BITS(v, vl);
                        if (pps_3d_ext->pps_3d_layers[i].max_diff > (pps_3d_ext->pps_3d_layers[i].min_diff_minus1 + 1)) {
                            for (int k = 1; k < pps_3d_ext->pps_3d_layers[i].num_val_delta_dlt; k ++) {
                                pps_3d_ext->pps_3d_layers[i].delta_val_diff_minus_min[k] = READ_BITS(v, log2ceil(pps_3d_ext->pps_3d_layers[i].max_diff - pps_3d_ext->pps_3d_layers[i].min_diff_minus1));
                            }
                        }
                    }
                }
            }
        }
    }    
}

static void
parse_pps_scc_extension(struct bits_vec *v, struct pps_scc_extension *pps_scc_ext)
{
    pps_scc_ext->pps_curr_pic_ref_enabled_flag = READ_BIT(v);
    pps_scc_ext->residual_adaptive_colour_transform_enabled_flag = READ_BIT(v);
    if (pps_scc_ext->residual_adaptive_colour_transform_enabled_flag) {
        pps_scc_ext->pps_slice_act_qp_offsets_present_flag = READ_BIT(v);
        pps_scc_ext->pps_act_y_qp_offset_plus5 = GOL_SE(v);
        pps_scc_ext->pps_act_cb_qp_offset_plus5 = GOL_SE(v);
        pps_scc_ext->pps_act_cr_qp_offset_plus3 = GOL_SE(v);
    }
    pps_scc_ext->pps_palette_predictor_initializers_present_flag = READ_BIT(v);
    if (pps_scc_ext->pps_palette_predictor_initializers_present_flag) {
        pps_scc_ext->pps_num_palette_predictor_initializers = GOL_UE(v);
        if (pps_scc_ext->pps_num_palette_predictor_initializers) {
            pps_scc_ext->monochrome_palette_flag = READ_BIT(v);
            pps_scc_ext->luma_bit_depth_entry_minus8 = GOL_UE(v);
            if (!pps_scc_ext->monochrome_palette_flag) {
                pps_scc_ext->chroma_bit_depth_entry_minus8 = GOL_UE(v);
            }
            int numComps = pps_scc_ext->monochrome_palette_flag? 1 : 3;
            for (int comp = 0; comp < numComps; comp ++) {
                for (uint32_t i = 0; i < pps_scc_ext->pps_num_palette_predictor_initializers; i ++) {
                    if (i == 0) {
                        pps_scc_ext->pps_palette_predictor_initializer[comp][i] = READ_BITS(v, pps_scc_ext->luma_bit_depth_entry_minus8 + 8);
                    } else {
                        pps_scc_ext->pps_palette_predictor_initializer[comp][i] = READ_BITS(v, pps_scc_ext->chroma_bit_depth_entry_minus8 + 8);
                    }
                }
            }
        }
    }
}


struct pps*hevc_parse_pps(struct bits_vec *v)
{
    struct pps *pps = calloc(1, sizeof(struct pps));
    pps->pps_pic_parameter_set_id = GOL_UE(v);
    pps->pps_seq_parameter_set_id = GOL_UE(v);
    /* 7.4.3.3.1: ids 0..63 and 0..15, the sizes of hps->pps[] / sps[] */
    if (pps->pps_pic_parameter_set_id > 63 || pps->pps_seq_parameter_set_id > 15) {
        VERR(hevc, "pps id %u / sps id %u out of range",
             pps->pps_pic_parameter_set_id, pps->pps_seq_parameter_set_id);
        free(pps);
        return NULL;
    }
    pps->dependent_slice_segments_enabled_flag = READ_BIT(v);
    pps->output_flag_present_flag = READ_BIT(v);
    pps->num_extra_slice_header_bits = READ_BITS(v, 3);
    pps->sign_data_hiding_enabled_flag = READ_BIT(v);
    pps->cabac_init_present_flag = READ_BIT(v);
    pps->num_ref_idx_l0_default_active_minus1 = GOL_UE(v);
    pps->num_ref_idx_l1_default_active_minus1 = GOL_UE(v);
    pps->init_qp_minus26 = GOL_SE(v);
    pps->constrained_intra_pred_flag = READ_BIT(v);
    pps->transform_skip_enabled_flag = READ_BIT(v);
    pps->cu_qp_delta_enabled_flag = READ_BIT(v);
    if (pps->cu_qp_delta_enabled_flag) {
        pps->diff_cu_qp_delta_depth = GOL_UE(v);
    }
    pps->pps_cb_qp_offset = GOL_SE(v);
    pps->pps_cr_qp_offset = GOL_SE(v);
    pps->pps_slice_chroma_qp_offsets_present_flag = READ_BIT(v);
    pps->weighted_pred_flag = READ_BIT(v);
    pps->weighted_bipred_flag = READ_BIT(v);
    pps->transquant_bypass_enabled_flag = READ_BIT(v);
    pps->tiles_enabled_flag = READ_BIT(v);
    pps->entropy_coding_sync_enabled_flag = READ_BIT(v);
    VDBG(hevc, "tiles_enabled_flag %d, entropy_coding_sync_enabled_flag %d",
         pps->tiles_enabled_flag, pps->entropy_coding_sync_enabled_flag);
    if (pps->tiles_enabled_flag) {
        pps->num_tile_columns_minus1 = GOL_UE(v);
        pps->num_tile_rows_minus1 = GOL_UE(v);
        /* 7.4.3.3.1 bounds them by the picture's CTB columns and rows, which
         * the SPS only gives later; no picture this decoder can address has
         * more than 1024 of either, and a count from a damaged PPS otherwise
         * drives billions of ue(v) reads past the end of the NAL */
        if (pps->num_tile_columns_minus1 >= 1024 ||
            pps->num_tile_rows_minus1 >= 1024) {
            VERR(hevc, "pps: %u x %u tiles is out of range",
                 pps->num_tile_columns_minus1 + 1, pps->num_tile_rows_minus1 + 1);
            hevc_free_pps(pps);
            return NULL;
        }
        VDBG(hevc, "num_tile_rows_minus1 %d, num_tile_columns_minus1 %d",
             pps->num_tile_rows_minus1, pps->num_tile_columns_minus1);
        pps->uniform_spacing_flag = READ_BIT(v);
        if (!pps->uniform_spacing_flag) {
            pps->column_width_minus1 = calloc(pps->num_tile_columns_minus1, 4);
            for (uint32_t i = 0; i < pps->num_tile_columns_minus1; i ++) {
                pps->column_width_minus1[i] = GOL_UE(v);
            }
            pps->row_height_minus1 = calloc(pps->num_tile_rows_minus1, 4);
            for (uint32_t i = 0; i< pps->num_tile_rows_minus1; i ++) {
                pps->row_height_minus1[i] = GOL_UE(v);
            }
        }
        pps->loop_filter_across_tiles_enabled_flag = READ_BIT(v);
    }
    pps->pps_loop_filter_across_slices_enabled_flag = READ_BIT(v);
    pps->deblocking_filter_control_present_flag = READ_BIT(v);
    if (pps->deblocking_filter_control_present_flag) {
        pps->deblocking_filter_override_enabled_flag = READ_BIT(v);
        pps->pps_deblocking_filter_disabled_flag = READ_BIT(v);
        if (!pps->pps_deblocking_filter_disabled_flag) {
            pps->pps_beta_offset_div2 = GOL_SE(v);
            pps->pps_tc_offset_div2 = GOL_SE(v);
        }
    }
    pps->pps_scaling_list_data_present_flag = READ_BIT(v);
    if (pps->pps_scaling_list_data_present_flag)  {
        parse_scaling_list_data(v, &pps->list_data);
    }
    pps->lists_modification_present_flag = READ_BIT(v);
    pps->log2_parallel_merge_level_minus2 = GOL_UE(v);
    pps->slice_segment_header_extension_present_flag = READ_BIT(v);
    pps->pps_extension_present_flag = READ_BIT(v);
    if (pps->pps_extension_present_flag) {
        pps->pps_range_extension_flag = READ_BIT(v);
        pps->pps_multilayer_extension_flag = READ_BIT(v);
        pps->pps_3d_extension_flag = READ_BIT(v);
        pps->pps_scc_extension_flag = READ_BIT(v);
        pps->pps_extension_4bits = READ_BITS(v, 4);
    }
    if (pps->pps_range_extension_flag) {
        // pps->pps_range_ext = calloc(1, sizeof(struct pps_range_extension));
        if (parse_pps_range_extension(v, pps)) {
            hevc_free_pps(pps);
            return NULL;
        }
    }
    if (pps->pps_multilayer_extension_flag) {
        pps->pps_multilayer_ext = calloc(1, sizeof(struct pps_multilayer_extension));
        parse_pps_multilayer_extension(v, pps->pps_multilayer_ext);
    }
    if (pps->pps_3d_extension_flag) {
        pps->pps_3d_ext = calloc(1, sizeof(struct pps_3d_extension));
        parse_pps_3d_extension(v, pps->pps_3d_ext);
    }
    if (pps->pps_scc_extension_flag) {
        parse_pps_scc_extension(v, &pps->pps_scc_ext);
    }
    if (pps->pps_extension_4bits) {
        while(more_rbsp_data(v)) {
            // uint8_t pps_extension_data_flag = READ_BIT(v);
            //for now, no meaningful use for pps_extension_data_flag, just skip
            SKIP_BITS(v, 1);
        }
    }
    // hevc_rbsp_trailing_bits(v);
    return pps;
}

static void
parse_lt_ref_set(struct bits_vec *v, struct sps *sps, struct lt_ref_pic_set *lt)
{
    lt->lt_ref_pic_poc_lsb_sps = calloc(sps->num_long_term_ref_pics_sps, 1);
    lt->used_by_curr_pic_lt_sps_flag = calloc(sps->num_long_term_ref_pics_sps, 1);
    for (uint32_t i = 0; i < sps->num_long_term_ref_pics_sps; i ++) {
        lt->lt_ref_pic_poc_lsb_sps[i] = READ_BITS(v, 8);
        lt->used_by_curr_pic_lt_sps_flag[i] = READ_BIT(v);
    }
}

/* 7.4.8  may be present in an SPS or in a slice header. Depending on whether the
 *   syntax structure is included in a slice header or an SPS 
 *   – If present in a slice header, the st_ref_pic_set( stRpsIdx ) syntax structure specifies the short-term RPS of the current
        picture (the picture containing the slice), and the following applies:
        – The content of the st_ref_pic_set( stRpsIdx ) syntax structure shall be the same in all slice headers of the current
        picture.
        – The value of stRpsIdx shall be equal to the syntax element num_short_term_ref_pic_sets in the active SPS.
        – The short-term RPS of the current picture is also referred to as the num_short_term_ref_pic_sets-th candidate
        short-term RPS in the semantics specified in the remainder of this clause.
    – Otherwise (present in an SPS), the st_ref_pic_set( stRpsIdx ) syntax structure specifies a candidate short-term RPS,
        and the term "the current picture" in the semantics specified in the remainder of this clause refers to each picture that
        has short_term_ref_pic_set_idx equal to stRpsIdx in a CVS that has the SPS as the active SPS.
    */
/* sets: the SPS candidate list that an inter predicted set refers into.  For
 * a set in the slice header (idx == num_short_term_ref_pic_sets) st is not
 * part of that list, so the reference cannot be found relative to st.
 * Returns 0, or -EINVAL for a set that breaks the 7.4.8 limits. */
int
hevc_parse_st_ref_set(struct bits_vec *v, struct st_ref_pic_set *st, int idx,
                 int num_short_term_ref_pic_sets,
                 const struct st_ref_pic_set *sets)
{
    /* ref_used[] and the delta arrays hold 16 entries: the DPB limit */
    const uint32_t max_pics = sizeof(st->delta_poc_s0_minus1) /
                              sizeof(st->delta_poc_s0_minus1[0]);
    if (idx != 0) {
        st->inter_ref_pic_set_prediction_flag = READ_BIT(v);
    }
    if (st->inter_ref_pic_set_prediction_flag) {
        if (idx == num_short_term_ref_pic_sets) {
            st->delta_idx_minus1 = GOL_UE(v);
        }
        st->delta_rps_sign = READ_BIT(v);
        st->abs_delta_rps_minus1 = GOL_UE(v);
        if (st->delta_idx_minus1 >= (uint32_t)idx || !sets) {
            VERR(hevc, "st_ref_pic_set %d predicts from a set that is not there", idx);
            return -EINVAL;
        }
        int ref_idx = idx - (st->delta_idx_minus1 + 1);
        const struct st_ref_pic_set *ref_st = sets + ref_idx;
        int num_delta_procs = ref_st->num_negative_pics + ref_st->num_positive_pics;
        for (int j = 0; j < num_delta_procs; j ++) {
            st->ref_used[j].used_by_curr_pic_flag = READ_BIT(v);
            if (st->ref_used[j].used_by_curr_pic_flag) {
                st->ref_used[j].use_delta_flag = READ_BIT(v);
            }
        }
    } else {
        st->num_negative_pics = GOL_UE(v);
        st->num_positive_pics = GOL_UE(v);
        if (st->num_negative_pics > max_pics ||
            st->num_positive_pics > max_pics - st->num_negative_pics) {
            VERR(hevc, "st_ref_pic_set %d has %u + %u pictures", idx,
                 st->num_negative_pics, st->num_positive_pics);
            st->num_negative_pics = st->num_positive_pics = 0;
            return -EINVAL;
        }
        //see 7-63
        // NumNegativePics[idx] = st->num_negative_pics;
        //see 7-64
        // NumPositivePics[idx] = st->num_positive_pics;
        for (uint32_t i = 0; i < st->num_negative_pics; i ++) {
            st->delta_poc_s0_minus1[i] = GOL_UE(v);
            st->used_by_curr_pic_s0_flag[i] = READ_BIT(v);
            //see 7-65
            // UsedByCurrPicS0[idx][i] = used_by_curr_pic_s0_flag[i];
        }
        for (uint32_t i = 0; i < st->num_positive_pics; i ++) {
            st->delta_poc_s1_minus1[i] = GOL_UE(v);
            st->used_by_curr_pic_s1_flag[i] = READ_BIT(v);
            //see 7-66
            // UsedByCurrPicS1[idx][i] = used_by_curr_pic_s1_flag[i];
        }
    }
    return 0;
}

static void
parse_sps_range_ext(struct sps_range_extension *range, struct bits_vec *v)
{
    range->transform_skip_rotation_enabled_flag = READ_BIT(v);
    range->transform_skip_context_enabled_flag = READ_BIT(v);
    range->implicit_rdpcm_enabled_flag = READ_BIT(v);
    range->explicit_rdpcm_enabled_flag = READ_BIT(v);
    range->extended_precision_processing_flag = READ_BIT(v);
    range->intra_smoothing_disabled_flag = READ_BIT(v);
    range->high_precision_offsets_enabled_flag = READ_BIT(v);
    range->persistent_rice_adaptation_enabled_flag = READ_BIT(v);
    range->cabac_bypass_alignment_enabled_flag = READ_BIT(v);
}

static void
parse_sps_3d_ext(struct sps_3d_extension *sps3d, int d, struct bits_vec *v)
{
    sps3d->iv_di_mc_enabled_flag = READ_BIT(v);
    sps3d->iv_mv_scal_enabled_flag = READ_BIT(v);
    if (d == 0) {
        sps3d->log2_ivmc_sub_pb_size_minus3 = GOL_UE(v);
        sps3d->iv_res_pred_enabled_flag = READ_BIT(v);
        sps3d->depth_ref_enabled_flag = READ_BIT(v);
        sps3d->vsp_mc_enabled_flag = READ_BIT(v);
        sps3d->dbbp_enabled_flag = READ_BIT(v);
    } else {
        // sps3d->iv_di_mc_enabled_flag1 = READ_BIT(v);
        // sps3d->iv_mv_scal_enabled_flag1 = READ_BIT(v);
        sps3d->tex_mc_enabled_flag = READ_BIT(v);
        sps3d->log2_texmc_sub_pb_size_minus3 = GOL_UE(v);
        sps3d->intra_contour_enabled_flag = READ_BIT(v);
        sps3d->intra_dc_only_wedge_enabled_flag = READ_BIT(v);
        sps3d->cqt_cu_part_pred_enabled_flag = READ_BIT(v);
        sps3d->inter_dc_only_enabled_flag = READ_BIT(v);
        sps3d->skip_intra_enabled_flag = READ_BIT(v);
    }
}

static void
parse_sps_scc_ext(struct sps_scc_extension *scc, struct bits_vec *v, int numComps)
{
    scc->sps_curr_pic_ref_enabled_flag = READ_BIT(v);
    scc->palette_mode_enabled_flag = READ_BIT(v);
    if (scc->palette_mode_enabled_flag) {
        scc->palette_max_size = GOL_UE(v);
        scc->delta_palette_max_predictor_size = GOL_UE(v);
        scc->sps_palette_predictor_initializers_present_flag = READ_BIT(v);
        if (scc->sps_palette_predictor_initializers_present_flag) {
            scc->sps_num_palette_predictor_initializers_minus1 = GOL_UE(v);
            for (int comp = 0; comp < numComps; comp++ ) {
                for (uint32_t i = 0; i <= scc->sps_num_palette_predictor_initializers_minus1; i++) {
                    scc->sps_palette_predictor_initializer[comp][i] = READ_BITS(v, 8);  // variable
                }
            }
        }
    }
    scc->motion_vector_resolution_control_idc = READ_BITS(v, 2);
    scc->intra_boundary_filtering_disabled_flag = READ_BIT(v);
}

//see F.7.3.2.2.1
struct sps *hevc_parse_sps(struct hevc_nalu_header * h, struct bits_vec *v, struct vps *vps)
{
    // hexdump(stdout, "sps:", data, len);
    struct sps *sps = calloc(1, sizeof(struct sps));
    sps->sps_video_parameter_set_id = READ_BITS(v, 4);
    VDBG(hevc, "sps: sps_video_parameter_set_id %d, nuh_layer_id %d",
         sps->sps_video_parameter_set_id, h->nuh_layer_id);
    if (h->nuh_layer_id == 0) {
        sps->sps_max_sub_layer_minus1 = READ_BITS(v, 3);
    } else {
        sps->sps_ext_or_max_sub_layers_minus1 = READ_BITS(v, 3);
        //nuh_layer_id != 0 means the value is sps_ext_or_max_sub_layers_minus1
        //sps_max_sub_layer_minus1 should less than 7, otherwise get from vps
        if (sps->sps_ext_or_max_sub_layers_minus1 == 7) {
            if (!vps) {
                VERR(hevc, "sps needs a vps to carry the sub layer count");
                free(sps);
                return NULL;
            }
            sps->sps_max_sub_layer_minus1 = vps->vps_max_sub_layers_minus1;
        } else {
            sps->sps_max_sub_layer_minus1 = sps->sps_ext_or_max_sub_layers_minus1;
        }
    }
    bool MultiLayerExtSpsFlag = (h->nuh_layer_id != 0 && sps->sps_max_sub_layer_minus1 == 7);
    if (!MultiLayerExtSpsFlag) {
        //almost must go here
        sps->sps_temporal_id_nesting_flag = READ_BIT(v);
        // when sps_temporal_id_nesting_flag should be 1 if sps_max_sub_layers_minus1 is 0
        VDBG(hevc, "sps_max_sub_layer_minus1 %d", sps->sps_max_sub_layer_minus1);
        parse_profile_tier_level(v, &sps->sps_profile_tier_level, 1, sps->sps_max_sub_layer_minus1);
    }
    sps->sps_seq_parameter_set_id = GOL_UE(v);
    VDBG(hevc, "sps: sps_seq_parameter_set_id %d", sps->sps_seq_parameter_set_id);
    /* 7.4.3.2.1: 0..15, the size of hps->sps[] */
    if (sps->sps_seq_parameter_set_id > 15) {
        VERR(hevc, "sps id %u out of range", sps->sps_seq_parameter_set_id);
        hevc_free_sps(sps);
        return NULL;
    }

    if (MultiLayerExtSpsFlag) {
        // uint8_t update_rep_format_flag = READ_BIT(v);
        if (READ_BIT(v)) {
            sps->sps_rep_format_idx = READ_BITS(v, 8);
        }
    } else {
        sps->chroma_format_idc = GOL_UE(v);
        if (sps->chroma_format_idc == CHROMA_444) {
            sps->separate_colour_plane_flag = READ_BIT(v);
        }
        VDBG(hevc, "sps: chroma_format_idc %d, separate_colour_plane_flag %d",
            sps->chroma_format_idc, sps->separate_colour_plane_flag);
        sps->pic_width_in_luma_samples = GOL_UE(v);
        sps->pic_height_in_luma_samples = GOL_UE(v);
        VDBG(hevc, "sps: pic_width_in_luma_samples %d, pic_height_in_luma_samples %d",
            sps->pic_width_in_luma_samples, sps->pic_height_in_luma_samples);
        // sps->conformance_window_flag = READ_BIT(v);
        if (READ_BIT(v)) {
            sps->conf_win_left_offset = GOL_UE(v);
            sps->conf_win_right_offset = GOL_UE(v);
            sps->conf_win_top_offset = GOL_UE(v);
            sps->conf_win_bottom_offset = GOL_UE(v);
        }
        // bit_depth_luma_minus8 in the range 0 - 8
        // bit_depth_chroma_minus8 in the range 0 - 8
        sps->bit_depth_luma_minus8 = GOL_UE(v);
        sps->bit_depth_chroma_minus8 = GOL_UE(v);

        sps->BitDepthY = sps->bit_depth_luma_minus8 + 8;
        sps->BitDepthC = sps->bit_depth_chroma_minus8 + 8;
        sps->QpBdOffsetY = 6 * sps->bit_depth_luma_minus8;
        sps->QpBdOffsetC = 6 * sps->bit_depth_chroma_minus8;

        VDBG(hevc, "sps: bit_depth_luma_minus8 %d, bit_depth_chroma_minus8 %d",
            sps->bit_depth_luma_minus8, sps->bit_depth_chroma_minus8);
    }

    sps->log2_max_pic_order_cnt_lsb_minus4 = GOL_UE(v);
    VDBG(hevc, "sps: log2_max_pic_order_cnt_lsb %d", sps->log2_max_pic_order_cnt_lsb_minus4+4);
    //should be less than 12
    if (LIKELY(!MultiLayerExtSpsFlag)) {
        uint8_t sps_sub_layer_ordering_info_present_flag = READ_BIT(v);
        for (int i = sps_sub_layer_ordering_info_present_flag ? 0 : sps->sps_max_sub_layer_minus1;
             i <= sps->sps_max_sub_layer_minus1; i++) {
            sps->sps_sublayers[i].sps_max_dec_pic_buffering_minus1 = GOL_UE(v);
            sps->sps_sublayers[i].sps_max_num_reorder_pics = GOL_UE(v);
            sps->sps_sublayers[i].sps_max_latency_increase_plus1 = GOL_UE(v);
        }
    }
    
    sps->log2_min_luma_coding_block_size_minus3 = GOL_UE(v);
    sps->log2_diff_max_min_luma_coding_block_size = GOL_UE(v);
    sps->log2_min_luma_transform_block_size_minus2 = GOL_UE(v);
    sps->log2_diff_max_min_luma_transform_block_size = GOL_UE(v);
    sps->max_transform_hierarchy_depth_inter = GOL_UE(v);
    sps->max_transform_hierarchy_depth_intra = GOL_UE(v);
    VDBG(hevc, "sps: log2_min_luma_coding_block_size %d", sps->log2_min_luma_coding_block_size_minus3+3);

    /* 7.4.3.2.1 limits that every per-picture table below is sized by:
     * CTBs of 16..64, transform blocks inside the smallest CU and no larger
     * than 32 or the CTB, bit depths up to 16, and a picture that is a whole
     * number of minimum CUs.  A stream outside them is damaged. */
    {
        uint32_t min_cb = sps->log2_min_luma_coding_block_size_minus3 + 3;
        uint32_t ctb = min_cb + sps->log2_diff_max_min_luma_coding_block_size;
        uint32_t min_tb = sps->log2_min_luma_transform_block_size_minus2 + 2;
        uint32_t max_tb = min_tb + sps->log2_diff_max_min_luma_transform_block_size;
        int bad = ctb < 4 || ctb > 6 || min_tb >= min_cb || max_tb > 5 ||
                  max_tb > ctb || sps->bit_depth_luma_minus8 > 8 ||
                  sps->bit_depth_chroma_minus8 > 8;
        if (!bad && (sps->pic_width_in_luma_samples ||
                     sps->pic_height_in_luma_samples || !MultiLayerExtSpsFlag)) {
            bad = sps->pic_width_in_luma_samples == 0 ||
                  sps->pic_height_in_luma_samples == 0 ||
                  sps->pic_width_in_luma_samples % (1u << min_cb) ||
                  sps->pic_height_in_luma_samples % (1u << min_cb);
        }
        if (bad) {
            VERR(hevc, "sps: %ux%u with cb %u..%u, tb %u..%u, depth %u/%u is out of range",
                 sps->pic_width_in_luma_samples, sps->pic_height_in_luma_samples,
                 min_cb, ctb, min_tb, max_tb, sps->bit_depth_luma_minus8 + 8,
                 sps->bit_depth_chroma_minus8 + 8);
            hevc_free_sps(sps);
            return NULL;
        }
    }

    sps->scaling_list_enabled_flag = READ_BIT(v);
    VDBG(hevc, "sps: scaling_list_enabled_flag %d", sps->scaling_list_enabled_flag);
    if (sps->scaling_list_enabled_flag) {
        uint8_t sps_infer_scaling_list_flag = 0;
        if (UNLIKELY(MultiLayerExtSpsFlag)) {
            sps_infer_scaling_list_flag = READ_BIT(v);
        }
        if (UNLIKELY(sps_infer_scaling_list_flag)) {
            sps->sps_scaling_list_ref_layer_id = READ_BITS(v, 6);
        } else {
            sps->sps_scaling_list_data_present_flag = READ_BIT(v);
            if (sps->sps_scaling_list_data_present_flag) {
                sps->list_data = calloc(1, sizeof(struct scaling_list_data));
                parse_scaling_list_data(v, sps->list_data);
            }
        }
    }
    sps->amp_enabled_flag = READ_BIT(v);
    sps->sample_adaptive_offset_enabled_flag = READ_BIT(v);
    sps->pcm_enabled_flag = READ_BIT(v);
    VDBG(hevc, "sps: pcm_enabled_flag %d", sps->pcm_enabled_flag);
    if (sps->pcm_enabled_flag) {
        sps->pcm = calloc(1, sizeof(struct pcm));
        sps->pcm->pcm_sample_bit_depth_luma_minus1 = READ_BITS(v, 4);
        sps->pcm->pcm_sample_bit_depth_chroma_minus1 = READ_BITS(v, 4);
        sps->pcm->log2_min_pcm_luma_coding_block_size_minus3 = GOL_UE(v);
        sps->pcm->log2_diff_max_min_pcm_luma_coding_block_size = GOL_UE(v);
        sps->pcm->pcm_loop_filter_disabled_flag = READ_BIT(v);
    }
    sps->num_short_term_ref_pic_sets = GOL_UE(v);
    /* the slice header indexes its rps lists with this count */
    if (sps->num_short_term_ref_pic_sets >= 64) {
        VERR(hevc, "num_short_term_ref_pic_sets %u is out of range",
             sps->num_short_term_ref_pic_sets);
        sps->num_short_term_ref_pic_sets = 63;
    }
    VDBG(hevc, "sps: num_short_term_ref_pic_sets %d",
           sps->num_short_term_ref_pic_sets);
    if (sps->num_short_term_ref_pic_sets) {
        sps->sps_st_ref = calloc(sps->num_short_term_ref_pic_sets, sizeof(struct st_ref_pic_set));
        for (uint32_t i = 0; i < sps->num_short_term_ref_pic_sets; i++) {
            if (hevc_parse_st_ref_set(v, sps->sps_st_ref + i, i,
                                 sps->num_short_term_ref_pic_sets,
                                 sps->sps_st_ref) < 0) {
                hevc_free_sps(sps);
                return NULL;
            }
        }
    }
    sps->long_term_ref_pics_present_flag = READ_BIT(v);
    if (sps->long_term_ref_pics_present_flag) {
        sps->num_long_term_ref_pics_sps = GOL_UE(v);
        VDBG(hevc, "sps: num_long_term_ref_pics_sps %d", sps->num_long_term_ref_pics_sps);
        sps->sps_lt_ref = calloc(1, sizeof(struct lt_ref_pic_set));
        parse_lt_ref_set(v, sps, sps->sps_lt_ref);
    }
    sps->sps_temporal_mvp_enabled_flag = READ_BIT(v);
    sps->strong_intra_smoothing_enabled_flag = READ_BIT(v);
    sps->vui_parameters_present_flag = READ_BIT(v);
    VDBG(hevc, "sps: vui_parameters_present_flag %d",
         sps->vui_parameters_present_flag);
    if (sps->vui_parameters_present_flag) {
        sps->vui = calloc(1, sizeof(struct vui_parameters));
        parse_vui(v, sps->vui, sps->sps_max_sub_layer_minus1);
    }
    // read extension flags
    sps->sps_extension_present_flag = READ_BIT(v);
    VDBG(hevc, "sps: sps_extension_present_flag %d", sps->sps_extension_present_flag);
    if (sps->sps_extension_present_flag) {
        sps->sps_range_extension_flag = READ_BIT(v);
        sps->sps_multilayer_extension_flag = READ_BIT(v);
        sps->sps_3d_extension_flag = READ_BIT(v);
        sps->sps_scc_extension_flag = READ_BIT(v);
        sps->sps_extension_4bits = READ_BITS(v, 4);
    }
    VDBG(hevc, "sps: sps_range_extension_flag %d", sps->sps_range_extension_flag);
    if (sps->sps_range_extension_flag) {
        // sps->sps_range_ext = calloc(1, sizeof(struct sps_range_extension));
        parse_sps_range_ext(&sps->sps_range_ext, v);
    }
    VDBG(hevc, "sps: sps_multilayer_extension_flag %d", sps->sps_multilayer_extension_flag);
    if (sps->sps_multilayer_extension_flag) {
        sps->sps_multilayer_ext.inter_view_mv_vert_constraint_flag = READ_BIT(v);
    }

    VDBG(hevc, "sps: sps_3d_extension_flag %d", sps->sps_3d_extension_flag);
    if (sps->sps_3d_extension_flag) {
        parse_sps_3d_ext(sps->sps_3d_ext, 0, v);
        parse_sps_3d_ext(sps->sps_3d_ext+1, 1, v);
    }

    VDBG(hevc, "sps: sps_scc_extension_flag %d", sps->sps_scc_extension_flag);
    if (sps->sps_scc_extension_flag) {
        int numComps = sps->chroma_format_idc == 0 ? 1: 3;
        parse_sps_scc_ext(&sps->sps_scc_ext, v, numComps);
    }

    VDBG(hevc, "sps: sps_extension_4bits %d", sps->sps_extension_4bits);
    if (sps->sps_extension_4bits) {
        while(more_rbsp_data(v)) {
            // uint8_t sps_extension_data_flag = READ_BIT(v);
            SKIP_BITS(v, 1);
        }
    }
    // bits_vec_dump(v);
    //image3.heic, image4.heic end with 0x40, not a stop bit
    // hevc_rbsp_trailing_bits(v);
    return sps;
}


// see F7.3.2.1.2
static void
parse_rep_format(struct bits_vec *v, struct vps_rep_format * rep)
{
    rep->pic_width_vps_in_luma_samples = READ_BITS(v, 16);
    rep->pic_height_vps_in_luma_samples = READ_BITS(v, 16);
    rep->chroma_and_bit_depth_vps_present_flag = READ_BIT(v);
    if (rep->chroma_and_bit_depth_vps_present_flag) {
        rep->chroma_format_vps_idc = READ_BITS(v, 2);
        if (rep->chroma_format_vps_idc == 3) {
            rep->separate_colour_plane_vps_flag = READ_BIT(v);
        }
        rep->bit_depth_vps_luma_minus8 = READ_BITS(v, 4);
        rep->bit_depth_vps_chroma_minus8 = READ_BITS(v, 4);
    }
    rep->conformance_window_vps_flag = READ_BIT(v);
    if (rep->conformance_window_vps_flag) {
        rep->conf_win_vps_left_offset = GOL_UE(v);
        rep->conf_win_vps_right_offset = GOL_UE(v);
        rep->conf_win_vps_top_offset = GOL_UE(v);
        rep->conf_win_vps_bottom_offset = GOL_UE(v);
    }
}

static void
parse_dpb_size(struct bits_vec *v, struct dpb_size* d, struct vps* vps, int NumOutputLayerSets,
    int OlsIdxToLsIdx[], int MaxSubLayersInLayerSetMinus1[],
    int NecessaryLayerFlag[][64])
{
    // struct vps_extension *vps_ext = vps->vps_ext;
    // const struct vps *vps = CONTAIN_OF(vps_ext, struct vps, vps_ext);
    for (int i = 0; i < NumOutputLayerSets; i ++) {
        int currLsIdx = OlsIdxToLsIdx[i];
        uint8_t sub_layer_flag_info_present_flag = READ_BIT(v);
        for (int j = 0; j <= MaxSubLayersInLayerSetMinus1[currLsIdx]; j ++) {
            uint8_t sub_layer_dpb_info_present_flag = 0;
            if (j > 0 && sub_layer_flag_info_present_flag) {
                sub_layer_dpb_info_present_flag = READ_BIT(v);
            }
            if (sub_layer_dpb_info_present_flag) {
                for (int k = 0; k < vps->NumLayersInIdList[currLsIdx]; k++ ) {
                    if (NecessaryLayerFlag[i][k] && (vps->vps_base_layer_internal_flag ||
                        (vps->LayerSetLayerIdList[currLsIdx][k] != 0 ))) {
                        // d->max_vps_dec_pic_buffering_minus1[i][k][j] = GOL_UE(v);
                        GOL_UE(v);
                    }
                }
                d->max_vps_num_reorder_pics[i][j] = GOL_UE(v);
                d->max_vps_latency_increase_plus1[i][j] = GOL_UE(v);
            }
        }
    }
}

static void
parse_video_signal_info(struct bits_vec *v, struct video_signal_info* vsi)
{
    vsi->video_vps_format = READ_BITS(v, 3);
    vsi->video_full_range_vps_flag = READ_BIT(v);
    vsi->colour_primaries_vps = READ_BITS(v, 8);
    vsi->transfer_characteristics_vps = READ_BITS(v, 8);
    vsi->matrix_coeffs_vps = READ_BITS(v, 8);
}


static void
parse_vps_vui_bsp_hrd_params(struct bits_vec *v, struct vps_vui_bsp_hrd_params *hrd, struct vps *vps,
        int vps_num_hrd_parameters, int NumOutputLayerSets,
        int* OlsIdxToLsIdx, int *MaxSubLayersInLayerSetMinus1, int SubPicHrdFlag)
{
    hrd->vps_num_add_hrd_params = GOL_UE(v);
    hrd->vps_vui_bsp_hrd = calloc(hrd->vps_num_add_hrd_params, sizeof(struct hrd_parameters));
    for (int i = vps_num_hrd_parameters; i < vps_num_hrd_parameters + (int)hrd->vps_num_add_hrd_params; i++) {
        uint8_t cprms_add_present_flag = 0;
        if (i > 0) {
            cprms_add_present_flag = READ_BIT(v);
        }
        uint32_t num_sub_layer_hrd_minus1 = GOL_UE(v);
        parse_hrd_parameters(v, hrd->vps_vui_bsp_hrd + i, cprms_add_present_flag,
                num_sub_layer_hrd_minus1);
    }
    if (hrd->vps_num_add_hrd_params + vps_num_hrd_parameters > 0) {
        hrd->num_partitions_in_scheme_minus1 = calloc(NumOutputLayerSets, sizeof(uint32_t *));
        for (int h = 1; h < NumOutputLayerSets; h ++) {
            uint32_t num_signalled_partitioning_schemes = GOL_UE(v);
            hrd->num_partitions_in_scheme_minus1[h] = calloc(num_signalled_partitioning_schemes, sizeof(uint32_t));
            for (uint32_t j = 1; j < num_signalled_partitioning_schemes; j++) {
                hrd->num_partitions_in_scheme_minus1[h][j] = GOL_UE(v);
                for(uint32_t k = 0; k <= hrd->num_partitions_in_scheme_minus1[h][j]; k++) {
                    for (int r = 0; r < vps->NumLayersInIdList[OlsIdxToLsIdx[h]]; r++ ) {
                        // layer_included_in_partition_flag[h][j][k][r] = READ_BIT(v);
                        SKIP_BITS(v, 1);
                    }
                }
            }
            uint32_t BpBitRate[64][2][2][2][2] UNUSED;
            uint32_t BpbSize[64][2][2][2][2] UNUSED;
            for (uint32_t i = 0; i < num_signalled_partitioning_schemes + 1; i ++) {
                for(int t = 0; t <= MaxSubLayersInLayerSetMinus1[OlsIdxToLsIdx[h]]; t++ ) {
                    uint32_t num_bsp_schedules_minus1 = GOL_UE(v);
                    for (uint32_t j = 0; j < num_bsp_schedules_minus1; j ++) {
                        for (uint32_t k =0; k < hrd->num_partitions_in_scheme_minus1[h][i]; j ++) {
                            if (vps_num_hrd_parameters + hrd->vps_num_add_hrd_params > 1) {
                                // bsp_hrd_idx[h][i][t][j][k] = 
                                uint32_t bsIdx = READ_BITS(v, log2ceil(vps_num_hrd_parameters + hrd->vps_num_add_hrd_params));
                                uint32_t brDu = ((hrd->vps_vui_bsp_hrd->hrd_layer[t].nal_hrd->cpb[bsIdx].bit_rate_du_value_minus1 + 1) << (6 + hrd->vps_vui_bsp_hrd->bit_rate_scale));
                                uint32_t brPu = ((hrd->vps_vui_bsp_hrd->hrd_layer[t].nal_hrd->cpb[bsIdx].bit_rate_value_minus1 + 1) << (6 + hrd->vps_vui_bsp_hrd->bit_rate_scale));
                                uint32_t cpbSizeDu = ((hrd->vps_vui_bsp_hrd->hrd_layer[t].nal_hrd->cpb[bsIdx].cpb_size_du_value_minus1 + 1) << (4 + hrd->vps_vui_bsp_hrd->cpb_size_du_scale));
                                uint32_t cpbSizePu = ((hrd->vps_vui_bsp_hrd->hrd_layer[t].nal_hrd->cpb[bsIdx].cpb_size_value_minus1 + 1) << ( 4 + hrd->vps_vui_bsp_hrd->cpb_size_scale));
                                BpBitRate[h][i][t][j][k] = SubPicHrdFlag ? brDu : brPu;
                                BpbSize[h][i][t][j][k] = SubPicHrdFlag? cpbSizeDu : cpbSizePu;
                            }
                            // bsp_sched_idx[][][][] = GOL_UE(v);
                            GOL_UE(v);
                        }
                    }
                }
            }
        }
    }
}

static void
parse_vps_vui(struct bits_vec *v, struct vps_vui* vui, struct vps *vps, int NumLayerSets,
        int MaxSubLayersInLayerSetMinus1[], int NumOutputLayerSets,
        int *OlsIdxToLsIdx, int SubPicHrdFlag, int* NumDirectRefLayers UNUSED, int IdDirectRefLayer[][64])
{
    struct vps_extension* vps_ext = vps->vps_ext;
    // struct vps *vps = CONTAIN_OF(vps_ext, struct vps, vps_ext);
    int MaxLayersMinus1 = MIN(62, vps->vps_max_layers_minus1);

    // uint8_t cross_layer_pic_type_aligned_flag = READ_BIT(v);
    uint8_t cross_layer_irap_aligned_flag = 0;
    if (!READ_BIT(v)) {
        cross_layer_irap_aligned_flag = READ_BIT(v);
    }
    if (cross_layer_irap_aligned_flag) {
        vui->all_layers_idr_aligned_flag = READ_BIT(v);
    }
    vui->bit_rate_present_vps_flag = READ_BIT(v);
    vui->pic_rate_present_vps_flag = READ_BIT(v);
    if (vui->bit_rate_present_vps_flag || vui->pic_rate_present_vps_flag) {
        vui->avg_bit_rate = calloc(NumLayerSets, sizeof(uint16_t *));
        vui->max_bit_rate = calloc(NumLayerSets, sizeof(uint16_t *));
        vui->constant_pic_rate_idc = calloc(NumLayerSets, sizeof(uint16_t *));
        vui->avg_pic_rate = calloc(NumLayerSets, sizeof(uint16_t *));
        for (int i = vps->vps_base_layer_internal_flag ? 0 : 1; i < NumLayerSets; i++) {
            vui->avg_bit_rate[i] = calloc((MaxSubLayersInLayerSetMinus1[i] + 1), sizeof(uint16_t));
            vui->max_bit_rate[i] = calloc((MaxSubLayersInLayerSetMinus1[i] + 1), sizeof(uint16_t));
            vui->constant_pic_rate_idc[i] = calloc((MaxSubLayersInLayerSetMinus1[i] + 1), sizeof(uint8_t));
            vui->avg_pic_rate[i] = calloc((MaxSubLayersInLayerSetMinus1[i] + 1), sizeof(uint16_t));
            for(int j = 0; j <= MaxSubLayersInLayerSetMinus1[i]; j++ ) {
                uint8_t bit_rate_present_flag = 0;
                uint8_t pic_rate_present_flag = 0;
                if (vui->bit_rate_present_vps_flag) {
                    bit_rate_present_flag = READ_BIT(v);
                }
                if (vui->pic_rate_present_vps_flag) {
                    pic_rate_present_flag = READ_BIT(v);
                }
                if (bit_rate_present_flag) {
                    vui->avg_bit_rate[i][j] = READ_BITS(v, 16);
                    vui->max_bit_rate[i][j] = READ_BITS(v, 16);
                }
                if (pic_rate_present_flag) {
                    vui->constant_pic_rate_idc[i][j] = READ_BITS(v, 2);
                    vui->avg_pic_rate[i][j] = READ_BITS(v, 16);
                }
            }
        }
    }
    uint8_t video_signal_info_idx_present_flag = READ_BIT(v);
    if (video_signal_info_idx_present_flag) {
        vui->vps_num_video_signal_info_minus1 = READ_BITS(v, 4);
    }
    vui->vps_video_signal_info = calloc(vui->vps_num_video_signal_info_minus1, sizeof(struct video_signal_info));
    for (int i = 0; i <= vui->vps_num_video_signal_info_minus1; i++ ) {
        parse_video_signal_info(v, vui->vps_video_signal_info + i);
    }
    if (video_signal_info_idx_present_flag && vui->vps_num_video_signal_info_minus1 > 0 ) {
        vui->vps_video_signal_info_idx = calloc(MaxLayersMinus1, 1);
        for(int i = vps->vps_base_layer_internal_flag ? 0 : 1; i <= MaxLayersMinus1; i++ ){
            vui->vps_video_signal_info_idx[i] = READ_BITS(v, 4);
        }
    }
    // uint8_t tiles_not_in_use_flag = READ_BIT(v);
    if (!READ_BIT(v)) {
        uint8_t *tiles_in_use_flag = calloc(MaxLayersMinus1, 1);

        vui->loop_filter_not_across_tiles_flag = calloc(MaxLayersMinus1, 1);
        for (int i = vps->vps_base_layer_internal_flag ? 0 : 1; i <= MaxLayersMinus1; i++ ) {
            tiles_in_use_flag[i] = READ_BIT(v);
            if(tiles_in_use_flag[i]) {
                vui->loop_filter_not_across_tiles_flag[i] = READ_BIT(v);
            }
        }
        vui->tile_boundaries_aligned_flag = calloc(MaxLayersMinus1, sizeof(uint8_t *));
        for (int i = vps->vps_base_layer_internal_flag ? 1 : 2; i <= MaxLayersMinus1; i++) {
            vui->tile_boundaries_aligned_flag[i] = calloc(vps->NumDirectRefLayers[vps_ext->layer_id_in_nuh[i]], 1);
            for (int j = 0; j < vps->NumDirectRefLayers[vps_ext->layer_id_in_nuh[i]]; j++ ) {
                int layerIdx = vps->LayerIdxInVps[IdDirectRefLayer[vps_ext->layer_id_in_nuh[i]][j]];
                if( tiles_in_use_flag[i] && tiles_in_use_flag[layerIdx]) {
                    vui->tile_boundaries_aligned_flag[i][j] = READ_BIT(v);
                }
            }
        }
        free(tiles_in_use_flag);
    }
    // wpp_not_in_use_flag = READ_BIT(v);
    if (!READ_BIT(v)) {
        vui->wpp_in_use_flag = calloc(MaxLayersMinus1, 1);
        for (int i = vps->vps_base_layer_internal_flag ? 0 : 1; i <= MaxLayersMinus1; i++ ) {
            vui->wpp_in_use_flag[i] = READ_BIT(v);
        }
    }
    vui->single_layer_for_non_irap_flag = READ_BIT(v);
    vui->higher_layer_irap_skip_flag = READ_BIT(v);
    vui->ilp_restricted_ref_layers_flag = READ_BIT(v);
    if (vui->ilp_restricted_ref_layers_flag) {
        vui->min_horizontal_ctu_offset_plus1 = calloc(MaxLayersMinus1, sizeof(uint32_t *));
        for (int i = 0; i < MaxLayersMinus1; i++) {
            vui->min_horizontal_ctu_offset_plus1[i] = calloc(vps->NumDirectRefLayers[vps_ext->layer_id_in_nuh[i]], sizeof(uint32_t)); 
            for (int j = 0; j < vps->NumDirectRefLayers[vps_ext->layer_id_in_nuh[i]]; j++) {
                if( vps->vps_base_layer_internal_flag || IdDirectRefLayer[vps_ext->layer_id_in_nuh[i]][j] > 0 ) {
                    // vui->min_spatial_segment_offset_plus1[i][j] = GOL_UE(v);
                    if (GOL_UE(v)) {
                        // ctu_based_offset_enabled_flag[i][j] = READ_BIT(v);
                        if (READ_BIT(v)) {
                            vui->min_horizontal_ctu_offset_plus1[i][j] = GOL_UE(v);
                        }
                    }
                }
            }
        }
    }
    // uint8_t vps_vui_bsp_hrd_present_flag = READ_BIT(v);
    if (READ_BIT(v)) {
        vui->vui_hrd = calloc(1, sizeof(struct vps_vui_bsp_hrd_params));
        parse_vps_vui_bsp_hrd_params(v, vui->vui_hrd, vps, vps->vps_timing_info->vps_num_hrd_parameters,
            NumOutputLayerSets, OlsIdxToLsIdx, MaxSubLayersInLayerSetMinus1, SubPicHrdFlag);
    }
    vui->base_layer_parameter_set_compatibility_flag = calloc(MaxLayersMinus1, 1);
    for (int i = 0; i < MaxLayersMinus1; i++) {
        if (vps->NumDirectRefLayers[vps_ext->layer_id_in_nuh[i]] == 0) {
            vui->base_layer_parameter_set_compatibility_flag[i] = READ_BIT(v);
        }
    }
}

static int
parse_vps_timing_info(struct bits_vec *v, struct vps *vps, struct vps_timing_info *vps_tim)
{
    vps_tim->vps_num_units_in_tick = READ_BITS(v, 32);
    vps_tim->vps_time_scale = READ_BITS(v, 32);
    // vps_tim->vps_poc_proportional_to_timing_flag = READ_BIT(v);
    if (READ_BIT(v)) {
        vps_tim->vps_num_ticks_poc_diff_one_minus1 = GOL_UE(v);
    }
    vps_tim->vps_num_hrd_parameters = GOL_UE(v);
    VDBG(hevc, "vps hrd num %d", vps_tim->vps_num_hrd_parameters);
    /* 7.4.3.1: at most vps_num_layer_sets_minus1 + 1 */
    if (vps_tim->vps_num_hrd_parameters > vps->vps_num_layer_sets_minus1 + 1) {
        VERR(hevc, "vps has %u hrd parameter sets for %u layer sets",
             vps_tim->vps_num_hrd_parameters, vps->vps_num_layer_sets_minus1 + 1);
        vps_tim->vps_num_hrd_parameters = 0;
        return -EINVAL;
    }
    for (uint32_t i = 0; i < vps_tim->vps_num_hrd_parameters; i ++) {
        vps_tim->hrd_layer_set_idx[i] =  GOL_UE(v);
        if (i > 0) {
            vps_tim->cprms_present_flag[i] = READ_BIT(v);
        }
        vps_tim->vps_hrd_para[i] = calloc(1, sizeof(struct hrd_parameters));
        parse_hrd_parameters(v, vps_tim->vps_hrd_para[i], vps_tim->cprms_present_flag[i], vps->vps_max_sub_layers_minus1);
    }
    return 0;
}

static void
parse_vps_extension(struct bits_vec *v, struct vps *vps, struct vps_extension *vps_ext)
{
    if (vps->vps_max_layers_minus1 > 0 && vps->vps_base_layer_internal_flag) {
        vps_ext->vps_ext_profile_tier_level = calloc(1, sizeof(struct profile_tier_level));
        parse_profile_tier_level(v, vps_ext->vps_ext_profile_tier_level, 0, vps->vps_max_sub_layers_minus1);
    }
    vps_ext->splitting_flag = READ_BIT(v);
    int NumScalabilityTypes = 0;
    int MaxLayersMinus1 = MIN(62, vps->vps_max_layers_minus1);
    for (int i = 0; i < 16; i ++) {
        /* Table F.1 dimensions:
            index 0: texture or depth,  depthLayerFlag
            index 1: multiview,         viewoderIdx
            index 2: spatial/quality scalability,  dependencyId
            index 3: auxiliary,          auxid
            index 4-15: reserved
        */
        int scalability_mask_flag = READ_BIT(v);
        vps_ext->scalability_mask_flag |= (scalability_mask_flag << i);
        NumScalabilityTypes += scalability_mask_flag;
    }
    /* the loop above can set at most 16 flags */
    vps_ext->dimension_id_len_minus1 = calloc(NumScalabilityTypes - vps_ext->splitting_flag, 1);
    for (int j = 0; j < NumScalabilityTypes - vps_ext->splitting_flag; j ++) {
        vps_ext->dimension_id_len_minus1[j] = READ_BITS(v, 3);
    }
    int dimBitOffset[17];
    memset(dimBitOffset, 0, sizeof(dimBitOffset));
    for (int j = 1; j < NumScalabilityTypes; j ++) {
        for (int dimIdx = 0; dimIdx < j; dimIdx ++) {
            dimBitOffset[j] += (vps_ext->dimension_id_len_minus1[dimIdx] + 1);
        }
    }
    if (NumScalabilityTypes > 0) {
        /* (F-2) through (F-4) only hold for conforming streams */
        if (5 - dimBitOffset[NumScalabilityTypes-1] != vps_ext->dimension_id_len_minus1[NumScalabilityTypes-1] ||
            dimBitOffset[NumScalabilityTypes-1] >= 6) {
            VDBG(hevc, "vps extension dimension ids do not fit in 6 bits");
        }
    } else {
        VDBG(hevc, "vps extension without a scalability dimension");
    }

    // vps_ext->vps_nuh_layer_id_present_flag = READ_BIT(v);
    uint8_t vps_nuh_layer_id_present_flag = READ_BIT(v);
    /* both tables are filled for every layer below whatever the flags say,
     * so they always exist */
    vps_ext->layer_id_in_nuh = calloc(MaxLayersMinus1 + 1, 1);
    vps_ext->dimension_id = calloc((MaxLayersMinus1+1), sizeof(uint8_t *));
    if (!vps_ext->layer_id_in_nuh || !vps_ext->dimension_id) {
        return;
    }
    for (int i = 0; i <= MaxLayersMinus1; i ++) {
        if(vps_nuh_layer_id_present_flag && i > 0) {
            vps_ext->layer_id_in_nuh[i] = READ_BITS(v, 6);
        } else {
            vps_ext->layer_id_in_nuh[i] = i;
        }
        vps->LayerIdxInVps[vps_ext->layer_id_in_nuh[i]] = i;

        vps_ext->dimension_id[i] = calloc(NumScalabilityTypes, sizeof(uint8_t));
        for (int j = 0; j < NumScalabilityTypes; j ++) {
            if (!vps_ext->splitting_flag) {
                if (i ==0) {
                    vps_ext->dimension_id[i][j] = 0;
                } else {
                    vps_ext->dimension_id[i][j] = READ_BITS(v, vps_ext->dimension_id_len_minus1[j]+1);
                }
            } else {
                vps_ext->dimension_id[i][j] = ((vps_ext->layer_id_in_nuh[i]&((1 << dimBitOffset[j+1])-1)) >> dimBitOffset[j]);
            }
        }
    }

    int SubPicHrdFlag = 0;
    vps_ext->NumViews = 1;
    uint8_t ScalabilityId[64][16];
    uint8_t DependencyId[64] UNUSED;
    uint8_t AuxId[64] UNUSED;

    for (int i = 0; i <= MaxLayersMinus1; i ++) {
        uint8_t iNuhLId = vps_ext->layer_id_in_nuh[i];
        for (int smIdx = 0, j = 0; smIdx < 16; smIdx ++) {
            if (vps_ext->scalability_mask_flag & (1 << smIdx)) {
                ScalabilityId[i][smIdx] = vps_ext->dimension_id[i][j++];
            } else {
                ScalabilityId[i][smIdx] = 0;
            }
        }
        vps->DepthLayerFlag[iNuhLId] = ScalabilityId[i][0];
        vps->ViewOrderIdx[iNuhLId] = ScalabilityId[i][1];
        DependencyId[iNuhLId] = ScalabilityId[i][2];
        AuxId[iNuhLId] = ScalabilityId[i][3];
        VDBG(hevc, "AuxId %d", AuxId[iNuhLId]);
        if (i > 0) {
            int newViewFlag = 1;
            for (int j = 0; j < i; j ++) {
                if (vps->ViewOrderIdx[iNuhLId] == vps->ViewOrderIdx[vps_ext->layer_id_in_nuh[j]]) {
                    newViewFlag = 0;
                }
            }
            vps_ext->NumViews += newViewFlag;
        }

    }
    vps_ext->view_id_len = READ_BITS(v, 4);
    if (vps_ext->view_id_len) {
        for (int i = 0 ; i < vps_ext->NumViews; i ++) {
            vps_ext->view_id_val[i] = READ_BITS(v, vps_ext->view_id_len);
        }
    }
    for (int i = 1; i <= MaxLayersMinus1; i ++) {
        for (int j = 0; j < i ; j ++) {
            vps_ext->direct_dependency_flag[i] |= (READ_BIT(v) << j);
        }
    }

    int DependencyFlag[64][64];
    // (F-4)
    for (int i = 0; i <= MaxLayersMinus1; i++) {
        for (int j = 0; j <= MaxLayersMinus1; j++ ) {
            DependencyFlag[i][j] = ((vps_ext->direct_dependency_flag[i] >> j) & 0x1);
            for (int k = 0; k < i; k++ ) {
                if(((vps_ext->direct_dependency_flag[i]>>k) & 0x1) && DependencyFlag[k][j]) {
                    DependencyFlag[i][j] = 1;
                }
            }
        }
    }

    int NumRefLayers[64] UNUSED;
    int NumPredictedLayers[64];
    int IdDirectRefLayer[64][64];
    int IdRefLayer[64][64] UNUSED;
    int IdPredictedLayer[64][64];


    // (F-5)
    for (int i = 0; i <= MaxLayersMinus1; i++ ) {
        int iNuhLId = vps_ext->layer_id_in_nuh[i];
        int d = 0, r = 0, p = 0;
        for (int j = 0; j <= MaxLayersMinus1; j++ ) {
            int jNuhLid = vps_ext->layer_id_in_nuh[j];
            if ((vps_ext->direct_dependency_flag[i] >> j) & 0x01 ) {
                IdDirectRefLayer[iNuhLId][ d++] = jNuhLid;
            }
            if (DependencyFlag[i][j]) {
                IdRefLayer[iNuhLId][r++] = jNuhLid;
            }
            if (DependencyFlag[j][i]) {
                IdPredictedLayer[iNuhLId][p++] = jNuhLid;
            }
        }
        vps->NumDirectRefLayers[iNuhLId] = d;
        NumRefLayers[iNuhLId] = r;
        NumPredictedLayers[iNuhLId ] = p;
        //see (I-8)
        vps->NumRefListLayers[iNuhLId] = 0;
        for(int j = 0; j < vps->NumDirectRefLayers[ iNuhLId ]; j++ ) {
            int jNuhLId = IdDirectRefLayer[iNuhLId][j];
            if( vps->DepthLayerFlag[ iNuhLId ] == vps->DepthLayerFlag[ jNuhLId ] ) {
                vps->IdRefListLayer[iNuhLId][vps->NumRefListLayers[iNuhLId]++] = jNuhLId;
            }
        }
    }

    // (F-6)
    int TreePartitionLayerIdList[64][64];
    int NumLayersInTreePartition[64];
    int layerIdInListFlag[64] = {0};
    int k = 0;
    for (int i = 0; i <= MaxLayersMinus1; i++) {
        int iNuhLId = vps_ext->layer_id_in_nuh[i];
        if( vps->NumDirectRefLayers[iNuhLId] == 0 ) {
            TreePartitionLayerIdList[k][0] = iNuhLId;
            int h = 1;
            for(int j = 0; j < NumPredictedLayers[iNuhLId]; j++) {
                int predLId = IdPredictedLayer[iNuhLId][j];
                if(!layerIdInListFlag[ predLId ]) {
                    TreePartitionLayerIdList[k][h++] = predLId;
                    layerIdInListFlag[ predLId ] = 1;
                }
            }
            NumLayersInTreePartition[k++] = h;
        }
    }
    int NumIndependentLayers = k;

    if (NumIndependentLayers > 1) {
        vps_ext->num_add_layer_sets = GOL_UE(v);
    }
    // (F-7)
    int NumLayerSets = vps->vps_num_layer_sets_minus1 + 1 + vps_ext->num_add_layer_sets;
    int OlsIdxToLsIdx[64];
    int NumOutputLayersInOutputLayerSet[64];
    int OlsHighestOutputLayerId[1024];
    int NecessaryLayerFlag[64][64];
    int NumNecessaryLayers[64];
    vps_ext->highest_layer_idx_plus1 = calloc(vps_ext->num_add_layer_sets, sizeof(uint16_t *));
    for (uint32_t i = 0; i < vps_ext->num_add_layer_sets; i ++) {
        vps_ext->highest_layer_idx_plus1[i] = calloc(NumIndependentLayers, sizeof(uint16_t));
        for (int j = 1; j < NumIndependentLayers; j ++) {
            vps_ext->highest_layer_idx_plus1[i][j] = READ_BITS(v, log2ceil(NumLayersInTreePartition[j]+1));
        }
        // (F-9)
        int layerNum = 0;
        int lsIdx = vps->vps_num_layer_sets_minus1 + 1 + i;
        for(int treeIdx = 1; treeIdx < NumIndependentLayers; treeIdx++ ) {
            for(int layerCnt = 0; layerCnt < vps_ext->highest_layer_idx_plus1[i][treeIdx]; layerCnt++) {
                vps->LayerSetLayerIdList[lsIdx][layerNum++] = TreePartitionLayerIdList[treeIdx][layerCnt];
            }
        }
        vps->NumLayersInIdList[lsIdx] = layerNum;
    }

    // uint8_t vps_sub_layers_max_minus1_present_flag = READ_BIT(v);
    // if (vps_sub_layers_max_minus1_present_flag) {
    if (READ_BIT(v)) {
        vps_ext->sub_layers_vps_max_minus1 = calloc(MaxLayersMinus1, 1);
        for (int i = 0; i < MaxLayersMinus1; i ++) {
            vps_ext->sub_layers_vps_max_minus1[i] = READ_BITS(v, 3);
        }
    }

    //(F-10)
    int MaxSubLayersInLayerSetMinus1[64];
    for (int i = 0; i < NumLayerSets; i++ ) {
        int maxSlMinus1 = 0;
        for(int k = 0; k < vps->NumLayersInIdList[i]; k++ ) {
            int lId = vps->LayerSetLayerIdList[i][k];
            maxSlMinus1 = MAX(maxSlMinus1, vps_ext->sub_layers_vps_max_minus1[vps->LayerIdxInVps[lId]]);
            MaxSubLayersInLayerSetMinus1[i] = maxSlMinus1;
        }
    }

    // uint8_t max_tid_ref_present_flag = READ_BIT(v);
    if (READ_BIT(v)) {
        for (int i = 0; i < MaxLayersMinus1 - 1; i ++) {
            for (int j = i + 1; j <= MaxLayersMinus1; j ++) {
                if ((vps_ext->direct_dependency_flag[i]>>j) & 0x1) {
                    vps_ext->max_tid_il_ref_pics_plus1[i][j] = READ_BITS(v, 3);
                }
            }
        }
    }
    vps_ext->default_ref_layers_active_flag = READ_BIT(v);
    vps_ext->vps_num_profile_tier_level_minus1 = GOL_UE(v);
    for (uint32_t i = vps->vps_base_layer_internal_flag ? 2 : 1;
        i <= vps_ext->vps_num_profile_tier_level_minus1; i++ ) {
        uint8_t vps_profile_present_flag = READ_BIT(v);
        parse_profile_tier_level(v, vps_ext->vps_ext_profile_tier_level, vps_profile_present_flag, vps->vps_max_sub_layers_minus1);
    }
    if( NumLayerSets > 1 ) {
        vps_ext->num_add_olss = GOL_UE(v);
        vps_ext->default_output_layer_idc = READ_BITS(v, 2);
    }
    int defaultOutputLayerIdc = MIN(vps_ext->default_output_layer_idc, 2);
    int NumOutputLayerSets = vps_ext->num_add_olss + NumLayerSets;


    vps_ext->layer_set_idx_for_ols_minus1 = calloc(NumOutputLayerSets, sizeof(uint16_t));
    vps_ext->output_layer_flag = calloc(NumOutputLayerSets, sizeof(uint8_t *));
    vps_ext->profile_tier_level_idx = calloc(NumOutputLayerSets, sizeof(uint16_t *));
    vps_ext->alt_output_layer_flag = calloc(NumOutputLayerSets, 1);
    for (int i = 1; i < NumOutputLayerSets; i++ ) {
        if( NumLayerSets > 2 && i >= NumLayerSets ) {
            vps_ext->layer_set_idx_for_ols_minus1[i] = READ_BITS(v, log2ceil(NumLayerSets-1));
            // OlsIdxToLsIdx[i] = (i < NumLayerSets) ? i : (layer_set_idx_for_ols_minus1[i] + 1);
        }
        // (F-11)
        OlsIdxToLsIdx[i] = (i < NumLayerSets) ? i : (vps_ext->layer_set_idx_for_ols_minus1[i] + 1); 
        if (i > (int)vps->vps_num_layer_sets_minus1 || defaultOutputLayerIdc == 2) {
            vps_ext->output_layer_flag[i] = calloc(vps->NumLayersInIdList[OlsIdxToLsIdx[i]], 1);
            for (int j = 0; j < vps->NumLayersInIdList[OlsIdxToLsIdx[i]]; j++) {
                vps_ext->output_layer_flag[i][j] = READ_BIT(v);
            }
        }
        // (F-12)
        if (i >= (int)((defaultOutputLayerIdc == 2) ? 0: (vps->vps_num_layer_sets_minus1 + 1))) {
            NumOutputLayersInOutputLayerSet[i] = 0;
            for (int j = 0; j < vps->NumLayersInIdList[OlsIdxToLsIdx[i]]; j++ ) {
                NumOutputLayersInOutputLayerSet[i] += vps_ext->output_layer_flag[i][j];
                // OutputLayerFlag[i][j] = vps_ext->output_layer_flag[i][j];
                if (vps_ext->output_layer_flag[i][j]) {
                    OlsHighestOutputLayerId[i] = vps->LayerSetLayerIdList[OlsIdxToLsIdx[i]][j];
                }
            }
        }
        //(F-13)
        for (int olsIdx = 0; olsIdx < NumOutputLayerSets; olsIdx++ ) {
            int lsIdx = OlsIdxToLsIdx[olsIdx];
            for (int lsLayerIdx = 0; lsLayerIdx < vps->NumLayersInIdList[lsIdx]; lsLayerIdx++) {
                NecessaryLayerFlag[olsIdx][lsLayerIdx ] = 0;
            }
            for (int lsLayerIdx = 0; lsLayerIdx < vps->NumLayersInIdList[lsIdx]; lsLayerIdx++ ) {
                if (vps_ext->output_layer_flag[olsIdx][lsLayerIdx]) {
                    NecessaryLayerFlag[olsIdx][lsLayerIdx] = 1;
                    int currLayerId = vps->LayerSetLayerIdList[lsIdx][lsLayerIdx];
                    for (int rLsLayerIdx = 0; rLsLayerIdx < lsLayerIdx; rLsLayerIdx++) {
                        int refLayerId = vps->LayerSetLayerIdList[lsIdx][rLsLayerIdx];
                        if (DependencyFlag[vps->LayerIdxInVps[currLayerId]][vps->LayerIdxInVps[refLayerId]]) {
                            NecessaryLayerFlag[olsIdx][rLsLayerIdx] = 1;
                        }
                    }
                }
            }
            NumNecessaryLayers[olsIdx] = 0;
            for (int lsLayerIdx = 0; lsLayerIdx < vps->NumLayersInIdList[lsIdx]; lsLayerIdx++) {
                NumNecessaryLayers[olsIdx] += NecessaryLayerFlag[olsIdx][lsLayerIdx];
            }
        }

        vps_ext->profile_tier_level_idx[i] = calloc(vps->NumLayersInIdList[OlsIdxToLsIdx[i]], sizeof(uint16_t));
        for (int j = 0; j < vps->NumLayersInIdList[OlsIdxToLsIdx[i]]; j++ ) {
            if (NecessaryLayerFlag[i][j] && vps_ext->vps_num_profile_tier_level_minus1 > 0) {
                vps_ext->profile_tier_level_idx[i][j] = READ_BITS(v, log2ceil(vps_ext->vps_num_profile_tier_level_minus1 + 1));
            }
        }
        if( NumOutputLayersInOutputLayerSet[i] == 1 && vps->NumDirectRefLayers[OlsHighestOutputLayerId[i]] > 0) {
            vps_ext->alt_output_layer_flag[i] = READ_BIT(v);
        }
    }
    vps_ext->vps_num_rep_formats_minus1 = GOL_UE(v);
    vps_ext->vps_rep_format = calloc(vps_ext->vps_num_rep_formats_minus1, sizeof(struct vps_rep_format));
    for(uint32_t i = 0; i <= vps_ext->vps_num_rep_formats_minus1; i++ ) {
        parse_rep_format(v, vps_ext->vps_rep_format + i);
    }
    uint8_t rep_format_idx_present_flag = 0;
    if (vps_ext->vps_num_rep_formats_minus1 > 0 ) {
        rep_format_idx_present_flag = READ_BIT(v);
    }
    if (rep_format_idx_present_flag) {
        vps_ext->vps_rep_format_idx = calloc((MaxLayersMinus1 +1), sizeof(uint16_t));
        for (int i = vps->vps_base_layer_internal_flag ? 1 : 0; i <= MaxLayersMinus1; i++ ) {
            vps_ext->vps_rep_format_idx[i] = READ_BITS(v, log2ceil(vps_ext->vps_num_rep_formats_minus1 + 1));
        }
    }
    vps_ext->max_one_active_ref_layer_flag = READ_BIT(v);
    vps_ext->vps_poc_lsb_aligned_flag = READ_BIT(v);
    vps_ext->poc_lsb_not_present_flag = calloc(MaxLayersMinus1+1, 1);
    for (int i = 1; i <= MaxLayersMinus1; i++) {
        if (vps->NumDirectRefLayers[vps_ext->layer_id_in_nuh[i]] == 0 ) {
            vps_ext->poc_lsb_not_present_flag[i] = READ_BIT(v);
        }
    }

    vps_ext->dpb_size = calloc(1, sizeof(struct dpb_size));
    parse_dpb_size(v, vps_ext->dpb_size, vps, NumOutputLayerSets, OlsIdxToLsIdx,
         MaxSubLayersInLayerSetMinus1, NecessaryLayerFlag);

    vps_ext->direct_dep_type_len_minus2 = GOL_UE(v);
    // uint8_t direct_dependency_all_layers_flag = READ_BIT(v);
    if (READ_BIT(v)) {
        vps_ext->direct_dependency_all_layers_type = READ_BITS(v, vps_ext->direct_dep_type_len_minus2 + 2);
    } else {
        vps_ext->direct_dependency_type = calloc(MaxLayersMinus1+1, sizeof(uint32_t *));
        for (int i = vps->vps_base_layer_internal_flag ? 1 : 2; i <= MaxLayersMinus1; i++ ) {
            vps_ext->direct_dependency_type[i] = calloc(i, sizeof(uint32_t));
            for (int j = vps->vps_base_layer_internal_flag ? 0 : 1; j < i; j++ ) {
                if ((vps_ext->direct_dependency_flag[i]>>j) &0x1) {
                    vps_ext->direct_dependency_type[i][j] = READ_BITS(v, vps_ext->direct_dep_type_len_minus2 + 2);
                }
            }
        }
        /* modification from I.7.4.3.1.1*/
    }
    /* see I-7 */
    int idx = 0;
    vps->ViewOIdxList[idx++] = 0;
    for (int i = 0; i <= MaxLayersMinus1; i ++) {
        int lId = (vps->vps_ext ? vps->vps_ext->layer_id_in_nuh[i] : 0);
        int newViewFlag = 1;
        for (int j = 0; j < i; j++) {
            if (vps->ViewOrderIdx[(vps->vps_ext ? vps->vps_ext->layer_id_in_nuh[i] : 0)] ==
                vps->ViewOrderIdx[vps->vps_ext->layer_id_in_nuh[j]]) {
                newViewFlag = 0;
            }
        }
        if (newViewFlag) {
            vps->ViewOIdxList[idx++] = vps->ViewOrderIdx[lId];
        }
    }


    uint32_t vps_non_vui_extension_length = GOL_UE(v);
    vps_ext->vps_non_vui_extension_data_byte = calloc(vps_non_vui_extension_length, 1);
    for(uint32_t i = 0; i < vps_non_vui_extension_length; i++) {
        vps_ext->vps_non_vui_extension_data_byte[i] = READ_BITS(v, 8);
    }
    // uint8_t vps_vui_present_flag = READ_BIT(v);
    if (READ_BIT(v)) {
        while(!BYTE_ALIGNED(v)) {
            SKIP_BITS(v, 1);
        }
        vps_ext->vps_vui = calloc(1, sizeof(struct vps_vui));
        parse_vps_vui(v, vps_ext->vps_vui, vps, NumLayerSets,
            MaxSubLayersInLayerSetMinus1, NumOutputLayerSets,
            OlsIdxToLsIdx, SubPicHrdFlag, vps->NumDirectRefLayers, IdDirectRefLayer);
    }

    while (more_rbsp_data(v)) {
        SKIP_BITS(v, 1);
    }
}

/* see  7.3.2.1.7 */
static void
parse_vps_3d_extension(struct bits_vec *v, struct vps *vps, struct vps_3d_extension *vps_3d_ext)
{
    int i, j;
    vps_3d_ext->cp_precision = GOL_UE(v);
    for (int n = 1; n < vps->vps_ext->NumViews; n ++) {
        i = vps->ViewOIdxList[n];
        vps_3d_ext->cp[i].num_cp = READ_BITS(v, 6);
        if (vps_3d_ext->cp[i].num_cp) {
            vps_3d_ext->cp[i].cp_in_slice_segment_header_flag = READ_BIT(v);
            for (int m = 0; m < vps_3d_ext->cp[i].num_cp; m++) {
                vps_3d_ext->cp[i].cp_ref_voi[m] = GOL_UE(v);
                if (vps_3d_ext->cp[i].cp_in_slice_segment_header_flag) {
                    j = vps_3d_ext->cp[i].cp_ref_voi[m];
                    vps_3d_ext->cp[i].vps_cp_scale[j] = GOL_SE(v);
                    vps_3d_ext->cp[i].vps_cp_off[j] = GOL_SE(v);
                    vps_3d_ext->cp[i].vps_cp_inv_scale_plus_scale[j] = GOL_SE(v);
                    vps_3d_ext->cp[i].vps_cp_inv_off_plus_off[j] = GOL_SE(v);
                }
                /* see (I-12) */
                vps->CpPresentFlag[i][vps_3d_ext->cp[i].cp_ref_voi[m]] = 1;
            }
        }
    }
}

//video parameter set F.7.3.2.1 , I.7.3.2.1
struct vps *hevc_parse_vps(struct bits_vec *v)
{
    // hexdump(stdout, "vps: ", data, len);
    struct vps *vps = calloc(1, sizeof(struct vps));
    vps->vps_video_parameter_set_id = READ_BITS(v, 4);
    VDBG(hevc, "vps id %d", vps->vps_video_parameter_set_id);
    vps->vps_base_layer_internal_flag = READ_BIT(v);
    vps->vps_base_layer_available_flag = READ_BIT(v);
    vps->vps_max_layers_minus1 = READ_BITS(v, 6);
    VDBG(hevc, "vps_max_layers_minus1 %d", vps->vps_max_layers_minus1);
    vps->vps_max_sub_layers_minus1 = READ_BITS(v, 3);
    vps->vps_temporal_id_nesting_flag = READ_BIT(v);
    VDBG(hevc, "vps_max_sub_layers_minus1 %d", vps->vps_max_sub_layers_minus1);
    VDBG(hevc, "vps_temporal_id_nesting_flag %d", vps->vps_temporal_id_nesting_flag);

    uint16_t vps_reserved_0xffff_16bits = READ_BITS(v, 16);
    if (vps_reserved_0xffff_16bits != 0xFFFF) {
        VDBG(hevc, "vps_reserved_0xffff_16bits is %u", vps_reserved_0xffff_16bits);
    }

    parse_profile_tier_level(v, &vps->vps_profile_tier_level, 1, vps->vps_max_sub_layers_minus1);

    vps->vps_sub_layer_ordering_info_present_flag = READ_BIT(v);
    VDBG(hevc, "vps_sub_layer_ordering_info_present_flag %d", vps->vps_sub_layer_ordering_info_present_flag);

    for (int i = vps->vps_sub_layer_ordering_info_present_flag ? 0: vps->vps_max_sub_layers_minus1;
            i <= vps->vps_max_sub_layers_minus1; i ++) {
        vps->vps_sublayers[i].vps_max_dec_pic_buffering_minus1 = GOL_UE(v);
        vps->vps_sublayers[i].vps_max_num_reorder_pics = GOL_UE(v);
        vps->vps_sublayers[i].vps_max_latency_increase_plus1 = GOL_UE(v);
    }

    vps->vps_max_layer_id = READ_BITS(v, 6);
    vps->vps_num_layer_sets_minus1 = GOL_UE(v);
    /* 7.4.3.1: vps_max_layer_id < 63, vps_num_layer_sets_minus1 < 1024;
     * the layer set tables are sized for exactly that */
    if (vps->vps_max_layer_id > 62 || vps->vps_num_layer_sets_minus1 > 1023) {
        VERR(hevc, "vps max_layer_id %u, num_layer_sets_minus1 %u out of range",
             vps->vps_max_layer_id, vps->vps_num_layer_sets_minus1);
        hevc_free_vps(vps);
        return NULL;
    }

    VDBG(hevc, "vps_max_layer_id %d", vps->vps_max_layer_id);
    VDBG(hevc, "vps_num_layer_sets_minus1 %d", vps->vps_num_layer_sets_minus1);

    for (uint32_t i = 1; i <= vps->vps_num_layer_sets_minus1; i ++) {
        int n = 0;
        for (uint32_t j = 0; j <= vps->vps_max_layer_id; j ++) {
            uint8_t layer_id_included_flag = READ_BIT(v);
            vps->layer_id_included_flag[i] |= ((uint64_t)layer_id_included_flag << j);
            //(7-3); the lists keep the first 64 layer sets, the bits of the
            // rest are still read so the syntax that follows stays aligned
            if (layer_id_included_flag && i < 64) {
                vps->LayerSetLayerIdList[i][n++] = j;
            }
        }
        if (i < 64) {
            vps->NumLayersInIdList[i] = n;
        }
    }
    // vps->vps_timing_info_present_flag = READ_BIT(v);
    if (READ_BIT(v)) {
        vps->vps_timing_info = calloc(1, sizeof(struct vps_timing_info));
        if (!vps->vps_timing_info ||
            parse_vps_timing_info(v, vps, vps->vps_timing_info) < 0) {
            hevc_free_vps(vps);
            return NULL;
        }
    }
    /* vps_extension_flag: the multi-layer (F.7.3.2.1.1) and 3D extensions
     * describe layers beyond the base one, which this decoder never
     * decodes.  A single layer decoder may ignore them (7.4.3.1), and their
     * parsers trusted every count in them, so they are not read at all. */
    (void)parse_vps_extension;
    (void)parse_vps_3d_extension;
    // hevc_rbsp_trailing_bits(v);
    return vps;
}

struct sei *hevc_parse_sei(struct bits_vec *v)
{
    VDBG(hevc, "SEI");
    struct sei * sei = calloc(1, sizeof(struct sei));
    if (!sei) {
        return NULL;
    }
    SKIP_BITS(v, v->len * 8);
    // do {
    //     sei->num ++;
    //     if (sei->msg == NULL)
    //         sei->msg = calloc(1, sizeof(struct sei_msg));
    //     else
    //         sei->msg = realloc(sei->msg, sizeof(struct sei_msg) * sei->num);
    //     struct sei_msg *m = &sei->msg[sei->num - 1];
    //     switch (m->last_paylod_type) {
    //         case 0:
    //         break;
    //         default:
    //         break;
    //     }
    // } while(1);
    return sei;
}

/*see (6-10) */
static int **init_zscan_array(struct sps *sps, int *CtbAddrRsToTs) {
    int PicWidthInTbsY = sps->PicWidthInCtbsY
                         << (sps->CtbLog2SizeY - sps->MinTbLog2SizeY);
    int PicHeightInTbsY = sps->PicHeightInCtbsY
                          << (sps->CtbLog2SizeY - sps->MinTbLog2SizeY);
    VDBG(hevc, "MinTbAddrZs: PicWidthInTbsY %d PicHeightInTbsY %d",
         PicWidthInTbsY, PicHeightInTbsY);
    int **MinTbAddrZs;
    MinTbAddrZs = calloc(PicWidthInTbsY, sizeof(int *));
    for (int x = 0; x < PicWidthInTbsY; x++) {
        MinTbAddrZs[x] = calloc(PicHeightInTbsY, sizeof(int));
    }
    for (int y = 0; y < PicHeightInTbsY; y++) {
        for (int x = 0; x < PicWidthInTbsY; x++) {
            int tbX = (x << sps->MinTbLog2SizeY) >> sps->CtbLog2SizeY;
            int tbY = (y << sps->MinTbLog2SizeY) >> sps->CtbLog2SizeY;
            int ctbAddrRs = sps->PicWidthInCtbsY * tbY + tbX;
            MinTbAddrZs[x][y] =
                CtbAddrRsToTs[ctbAddrRs]
                << ((sps->CtbLog2SizeY - sps->MinTbLog2SizeY) * 2);
            int m, p = 0;
            for (int i = 0; i < (sps->CtbLog2SizeY - sps->MinTbLog2SizeY);
                 i++) {
                m = 1 << i;
                p += (m & x ? m * m : 0) + (m & y ? 2 * m * m : 0);
            }
            MinTbAddrZs[x][y] += p;
        }
    }
    return MinTbAddrZs;
}

/* 7.4.3.3.1: every tile column and row is at least one CTB, and explicit
 * sizes leave at least one CTB for the last column / row.  calc_pps_params
 * derives the last one by subtraction, so a layout that does not fit would
 * wrap around and send the tile maps far outside the picture. */
bool
hevc_pps_tiles_fit(const struct sps *sps, const struct pps *pps)
{
    if (!pps->tiles_enabled_flag) {
        return true;
    }
    int64_t ctb_w = sps->PicWidthInCtbsY, ctb_h = sps->PicHeightInCtbsY;
    if ((int64_t)pps->num_tile_columns_minus1 >= ctb_w ||
        (int64_t)pps->num_tile_rows_minus1 >= ctb_h) {
        return false;
    }
    if (!pps->uniform_spacing_flag) {
        int64_t w = 0, h = 0;
        for (uint32_t i = 0; i < pps->num_tile_columns_minus1; i++) {
            w += (int64_t)pps->column_width_minus1[i] + 1;
        }
        for (uint32_t j = 0; j < pps->num_tile_rows_minus1; j++) {
            h += (int64_t)pps->row_height_minus1[j] + 1;
        }
        if (w >= ctb_w || h >= ctb_h) {
            return false;
        }
    }
    return true;
}

void hevc_calc_pps_params(struct sps *sps, struct pps *pps) {

    // the slice header calls this for every slice, so the arrays derived from
    // the previous slice have to be released before they are rebuilt
    if (pps->MinTbAddrZs) {
        for (int j = 0; j < pps->MinTbAddrZsWidth; j++)
            free(pps->MinTbAddrZs[j]);
        free(pps->MinTbAddrZs);
        pps->MinTbAddrZs = NULL;
    }
    free(pps->CtbAddrRsToTs);
    pps->CtbAddrRsToTs = NULL;
    free(pps->CtbAddrTsToRs);
    pps->CtbAddrTsToRs = NULL;
    free(pps->TileId);
    pps->TileId = NULL;

    // see para 6.5.1: CTB raster and tile scanning conversion process
    // see (6-3)
    uint32_t *colWidth = calloc((pps->num_tile_columns_minus1 + 1), 4);
    if (pps->uniform_spacing_flag) {
        for (uint32_t i = 0; i <= pps->num_tile_columns_minus1; i++)
            colWidth[i] = ((i + 1) * sps->PicWidthInCtbsY) /
                    (pps->num_tile_columns_minus1 + 1) -
                (i * sps->PicWidthInCtbsY) / (pps->num_tile_columns_minus1 + 1);
    } else {
        colWidth[pps->num_tile_columns_minus1] = sps->PicWidthInCtbsY;
        for (uint32_t i = 0; i < pps->num_tile_columns_minus1; i++) {
            colWidth[i] = pps->column_width_minus1[i] + 1;
            colWidth[pps->num_tile_columns_minus1] -= colWidth[i];
        }
    }
    // see (6-4)
    uint32_t *rowHeight = calloc((pps->num_tile_rows_minus1 + 1), 4);
    if (pps->uniform_spacing_flag) {
        for (int j = 0; j <= (int)pps->num_tile_rows_minus1; j++)
            rowHeight[j] =
                ((j + 1) * sps->PicHeightInCtbsY) /
                    (pps->num_tile_rows_minus1 + 1) -
                (j * sps->PicHeightInCtbsY) / (pps->num_tile_rows_minus1 + 1);
    } else {
        rowHeight[pps->num_tile_rows_minus1] = sps->PicHeightInCtbsY;
        for (int j = 0; j < (int)pps->num_tile_rows_minus1; j++) {
            rowHeight[j] = pps->row_height_minus1[j] + 1;
            rowHeight[pps->num_tile_rows_minus1] -= rowHeight[j];
        }
    }
    int *colBd = calloc((pps->num_tile_columns_minus1 + 2), 4);
    // see (6-5)
    colBd[0] = 0;
    for (int i = 0; i <= (int)pps->num_tile_columns_minus1; i++) {
        colBd[i + 1] = colBd[i] + colWidth[i];
    }
    // see (6-6)
    int *rowBd = calloc((pps->num_tile_rows_minus1 + 2), 4);
    rowBd[0] = 0;
    for (int j = 0; j <= (int)pps->num_tile_rows_minus1; j++) {
        rowBd[j + 1] = rowBd[j] + rowHeight[j];
    }
    // see (6-7)
    pps->CtbAddrRsToTs = calloc(sps->PicSizeInCtbsY, 4);
    for (int ctbAddrRs = 0; ctbAddrRs < sps->PicSizeInCtbsY; ctbAddrRs++) {
        int tbX = ctbAddrRs % sps->PicWidthInCtbsY;
        int tbY = ctbAddrRs / sps->PicWidthInCtbsY;
        int tileX = -1, tileY = -1;
        for (int i = 0; i <= (int)pps->num_tile_columns_minus1; i++) {
            if (tbX >= colBd[i]) {
                tileX = i;
            }
        }
        for (int j = 0; j <= (int)pps->num_tile_rows_minus1; j++) {
            if (tbY >= rowBd[j]) {
                tileY = j;
            }
        }
        pps->CtbAddrRsToTs[ctbAddrRs] = 0;
        for (int i = 0; i < tileX; i++) {
            pps->CtbAddrRsToTs[ctbAddrRs] += rowHeight[tileY] * colWidth[i];
        }
        for (int j = 0; j < tileY; j++) {
            pps->CtbAddrRsToTs[ctbAddrRs] +=
                sps->PicWidthInCtbsY * rowHeight[j];
        }
        pps->CtbAddrRsToTs[ctbAddrRs] +=
            ((tbY - rowBd[tileY]) * colWidth[tileX] + tbX - colBd[tileX]);
    }
    // see (6-8)
    pps->CtbAddrTsToRs = calloc(sps->PicSizeInCtbsY, 4);
    for (int ctbAddrRs = 0; ctbAddrRs < sps->PicSizeInCtbsY; ctbAddrRs++)
        pps->CtbAddrTsToRs[pps->CtbAddrRsToTs[ctbAddrRs]] = ctbAddrRs;
    // see (6-9)
    VDBG(hevc, "tiles %dx%d", pps->num_tile_rows_minus1 + 1,
         pps->num_tile_columns_minus1 + 1);
    pps->TileId = calloc(sps->PicSizeInCtbsY, sizeof(uint32_t));
    for (int j = 0, tileIdx = 0; j <= (int)pps->num_tile_rows_minus1; j++) {
        for (int i = 0; i <= (int)pps->num_tile_columns_minus1; i++, tileIdx++) {
            for (int y = rowBd[j]; y < rowBd[j + 1]; y++) {
                for (int x = colBd[i]; x < colBd[i + 1]; x++) {
                    pps->TileId[pps->CtbAddrRsToTs[y * sps->PicWidthInCtbsY + x]] = tileIdx;
                }
            }
        }
    }
    free(colWidth);
    free(rowHeight);
    free(colBd);
    free(rowBd);
    // see 6.5.2 z-scan order array initialization process
    // see (6-10)
    pps->MinTbAddrZsWidth = sps->PicWidthInCtbsY << (sps->CtbLog2SizeY - sps->MinTbLog2SizeY);
    pps->MinTbAddrZs = init_zscan_array(sps, pps->CtbAddrRsToTs);
}

void
hevc_calc_sps_params(struct sps *sps)
{
    //see table 6-1
    static int subwidth[4] = {1, 2, 2, 1};
    static int subheight[4] = {1, 2, 1, 1};
    sps->SubWidthC = subwidth[sps->chroma_format_idc];
    sps->SubHeightC = subheight[sps->chroma_format_idc];
    if (sps->chroma_format_idc == 3 && sps->separate_colour_plane_flag) {
        sps->SubWidthC = 1;
        sps->SubHeightC = 1;
    }
    //see 7-10
    VDBG(hevc, "log2_min_luma_coding_block_size_minus3 %d", sps->log2_min_luma_coding_block_size_minus3);
    VDBG(hevc, "log2_diff_max_min_luma_coding_block_size %d", sps->log2_diff_max_min_luma_coding_block_size);
    
    sps->MinCbLog2SizeY = sps->log2_min_luma_coding_block_size_minus3 + 3;
    //see 7-11
    sps->CtbLog2SizeY = sps->MinCbLog2SizeY + sps->log2_diff_max_min_luma_coding_block_size;
    //see 7-12
    sps->MinCbSizeY = 1 << sps->MinCbLog2SizeY;
    //see 7-13
    sps->CtbSizeY = 1 << sps->CtbLog2SizeY;
    VDBG(hevc, "CtbSizeY %d", sps->CtbSizeY);
    //see 7-14
    sps->PicWidthInMinCbsY = sps->pic_width_in_luma_samples / sps->MinCbSizeY;
    //see 7-15
    sps->PicWidthInCtbsY = divceil(sps->pic_width_in_luma_samples, sps->CtbSizeY);

    VDBG(hevc, "pic_height_in_luma_samples %d", sps->pic_height_in_luma_samples);
    //see 7-16
    sps->PicHeightInMinCbsY = sps->pic_height_in_luma_samples / sps->MinCbSizeY;
    //see 7-17
    sps->PicHeightInCtbsY = divceil(sps->pic_height_in_luma_samples, sps->CtbSizeY);
    //see 7-18
    sps->PicSizeInMinCbsY = sps->PicWidthInMinCbsY * sps->PicHeightInMinCbsY;
    //see 7-19
    sps->PicSizeInCtbsY = sps->PicWidthInCtbsY * sps->PicHeightInCtbsY;
    VDBG(hevc, "PicWidthInCtbsY %d, PicHeightInCtbsY %d, PicSizeInCtbsY %d", sps->PicWidthInCtbsY, sps->PicHeightInCtbsY, sps->PicSizeInCtbsY);
    //see 7-20
    sps->PicSizeInSamplesY = sps->pic_width_in_luma_samples * sps->pic_height_in_luma_samples;
    //see 7-21
    sps->PicWidthInSamplesC = sps->pic_width_in_luma_samples / sps->SubWidthC;
    //see 7-22
    sps->PicHeightInSamplesC = sps->pic_height_in_luma_samples / sps->SubHeightC;
    //see 7-23, 7-24
    if (sps->chroma_format_idc == 0 || sps->separate_colour_plane_flag == 1) {
        sps->CtbWidthC = 0;
        sps->CtbHeightC = 0;
    } else {
        sps->CtbWidthC = sps->CtbSizeY / sps->SubWidthC;
        sps->CtbHeightC = sps->CtbSizeY / sps->SubHeightC;
    }
    sps->MinTbLog2SizeY = sps->log2_min_luma_transform_block_size_minus2 + 2;
    sps->MaxTbLog2SizeY = sps->log2_min_luma_transform_block_size_minus2 + 2
                        + sps->log2_diff_max_min_luma_transform_block_size;
    sps->ChromaArrayType = (sps->separate_colour_plane_flag == 1 ? 0 : sps->chroma_format_idc);

}

/*see 6.5.3 (6-11)*/
scanpos *hevc_init_up_right_scan_order(int blkSize) {
    int i = 0;
    int x = 0, y = 0;
    bool stopLoop = false;
    scanpos *diagScan = malloc(sizeof(scanpos) * blkSize * blkSize);

    while (!stopLoop) {
        while (y >= 0) {
            if (x < blkSize && y < blkSize) {
                diagScan[i].x = x;
                diagScan[i].y = y;
                i++;
            }
            y--;
            x++;
        }
        y = x;
        x = 0;
        if (i >= blkSize * blkSize) {
            stopLoop = true;
        }
    }
    return diagScan;
}

/*see 6.5.4 (6-12)*/
scanpos *hevc_init_horizontal_scan_order(int blkSize) {
    int i = 0;
    scanpos *horScan = malloc(sizeof(scanpos) * blkSize * blkSize);

    for (int y = 0; y < blkSize; y++) {
        for (int x = 0; x < blkSize; x++) {
            horScan[i].x = x;
            horScan[i].y = y;
            i++;
        }
    }
    return horScan;
}

/*see 6.5.5 (6-13)*/
scanpos *hevc_init_vertical_scan_order(int blkSize) {
    int i = 0;
    scanpos *verScan = malloc(sizeof(scanpos) * blkSize * blkSize);

    for (int x = 0; x < blkSize; x++) {
        for (int y = 0; y < blkSize; y++) {
            verScan[i].x = x;
            verScan[i].y = y;
            i++;
        }
    }
    return verScan;
}

/*see 6.5.6 (6-14)*/
scanpos *hevc_init_traverse_scan_order(int blkSize) {
    int i = 0;
    scanpos *travScan = malloc(sizeof(scanpos) * blkSize * blkSize);

    for (int y = 0; y < blkSize; y++) {
        if (y % 2 == 0) {
            for (int x = 0; x < blkSize; x++) {
                travScan[i].x = x;
                travScan[i].y = y;
                i++;
            }
        } else {
            for (int x = blkSize - 1; x >= 0; x--) {
                travScan[i].x = x;
                travScan[i].y = y;
                i++;
            }
        }
    }
    return travScan;
}


void hevc_free_pps(struct pps *pps)
{
    if (pps->pps_3d_ext)
        free(pps->pps_3d_ext);
    if (pps->pps_multilayer_ext) {
        free(pps->pps_multilayer_ext->color_map);
        free(pps->pps_multilayer_ext);
    }
    if (pps->MinTbAddrZs) {
        for (int j = 0; j < pps->MinTbAddrZsWidth; j++)
            free(pps->MinTbAddrZs[j]);
        free(pps->MinTbAddrZs);
    }
    free(pps->column_width_minus1);
    free(pps->row_height_minus1);
    free(pps->CtbAddrTsToRs);
    free(pps->CtbAddrRsToTs);
    free(pps->TileId);
    free(pps);
}

void hevc_free_sps(struct sps *sps)
{
    if (sps->list_data)
        free(sps->list_data);
    if (sps->pcm)
        free(sps->pcm);
    if (sps->sps_st_ref)
        free(sps->sps_st_ref);
    if (sps->sps_lt_ref)
        free(sps->sps_lt_ref);
    if (sps->vui)
        free(sps->vui);
    if (sps->sps_profile_tier_level.sublayers)
        free(sps->sps_profile_tier_level.sublayers);
    free(sps);
}

void hevc_free_vps(struct vps *vps)
{
    if (vps->vps_timing_info) {
        for (uint32_t i = 0; i < vps->vps_timing_info->vps_num_hrd_parameters; i++)
            free(vps->vps_timing_info->vps_hrd_para[i]);
        free(vps->vps_timing_info);
    }
    if (vps->vps_ext)
        free(vps->vps_ext);
    if (vps->vps_3d_ext)
        free(vps->vps_3d_ext);
    if (vps->vps_profile_tier_level.sublayers)
        free(vps->vps_profile_tier_level.sublayers);
    free(vps);
}






#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "vlog.h"
#include "utils.h"
#include "hevc.h"
#include "colorspace.h"
#include "hevc_internal.h"

VLOG_REGISTER(hevc, DEBUG)

/* 从 parse_nalu → parse_slice_segment_layer → parse_slice_segment_data 传递
 * NAL 原始 payload 的 emulation prevention 信息，用于修正 entry_point_offset
 * 的坐标系（原始 payload → RBSP）。
 * HEVC spec 7.4.7.1: entry_point_offset 是相对于 slice segment data 的原始
 * 字节偏移；但 ffpic 的 bits_vec v 使用的是去 emulation prevention 后的 RBSP，
 * 两者之间有 skipped_bytes（00 00 03 中的 03）的差值。
 */
static uint8_t *g_nal_raw_payload = NULL;
static int      g_nal_raw_len = 0;
static int     *g_nal_skip_count = NULL;
static int      g_slice_data_offset = 0;


struct rps {
    int* PocStCurrBefore;
    int* PocStCurrAfter;
    int* PocStFoll;
    int* PocLtCurr;
    int* PocLtFoll;
    int NumPocStCurrBefore;
    int NumPocStCurrAfter;
    int NumPocStFoll;
    int NumPocLtCurr;
    int NumPocLtFoll;

    int* RefPicList0;
    int* RefPicList1;

    int* CurrDeltaPocMsbPresentFlag;
    int *FollDeltaPocMsbPresentFlag;

    int *RefPicSetLtCurr;
    int *RefPicSetLtFoll;
    int *RefPicSetStCurrBefore;
    int *RefPicSetStCurrAfter;
    int *RefPicSetStFoll;

    int RpRefPicAvailFlag;
};

enum rps_marking {
    UNUSED_FOR_REFERENCE = -1,
    USED_FOR_SHORT_TERM_REFERENCE = 0,
    USED_FOR_LONG_TERM_REFERENCE = 1,
};

static int
PicOrderCnt(struct hevc_slice *hslice, struct sps *sps, int picX UNUSED, bool IRAP)
{
    /* Random access point pictures, where a decoder may start decoding a coded video sequence.
      These are referred to as Intra Random Access Pictures (IRAP). Three IRAP picture types exist:
      Instantaneous Decoder Refresh (IDR), Clean Random Access (CRA), and Broken Link Access (BLA).
      The decoding process for a coded video sequence always starts at an IRAP. */
    // int prevTid0Pic = 0;//has TemporalId == 0 and not RASL, RADL, SLNR
    int PicOrderCntMsb;
    int PicOrderCntVal = 0;

    struct slice_segment_header *slice = hslice->slice;
    //see 8.3.1
    int prevPicOrderCntMsb = 0;// = PicOrderCntMsb;
    int prevPicOrderCntLsb = 0;
    //see (7-8)
    int MaxPicOrderCntLsb = 2 << (sps->log2_max_pic_order_cnt_lsb_minus4 + 4);
    if (IRAP) {
        PicOrderCntMsb = 0;
    } else {
        //see (8-1)
        if ((slice->slice_pic_order_cnt_lsb < (uint32_t)prevPicOrderCntLsb) &&
            ((prevPicOrderCntLsb - (int)slice->slice_pic_order_cnt_lsb) >= (MaxPicOrderCntLsb / 2))) {
            PicOrderCntMsb = prevPicOrderCntMsb + MaxPicOrderCntLsb;
        } else if ((slice->slice_pic_order_cnt_lsb > (uint32_t)prevPicOrderCntLsb ) &&
            (((int)slice->slice_pic_order_cnt_lsb - prevPicOrderCntLsb) > (MaxPicOrderCntLsb / 2))) {
            PicOrderCntMsb = prevPicOrderCntMsb - MaxPicOrderCntLsb;
        } else {
            PicOrderCntMsb = prevPicOrderCntMsb;
        }
        //for BLA 
        uint16_t pic_type = hslice->nalu->nal_unit_type;
        if (pic_type == BLA_N_LP ||pic_type == BLA_W_LP || pic_type == BLA_W_RADL) {
            PicOrderCntMsb = 0;
        }
        //see (8-2)
        PicOrderCntVal = PicOrderCntMsb + slice->slice_pic_order_cnt_lsb;
    }
    return PicOrderCntVal;
}

static int
DiffPicOrderCnt(struct hevc_slice *hslice, struct sps *sps, int picA, int picB)
{
    return PicOrderCnt(hslice, sps, picA, true) - PicOrderCnt(hslice, sps, picB, true);
}

static bool
is_ref_pic_in_dpb(int picX UNUSED, int PicOrderCntVal, int Poc, int layerid, int currPicLayerId)
{
    if (PicOrderCntVal == Poc && layerid == currPicLayerId) {
        return true;
    }
    return false;
}

/* see 8.3.2 
 This process is invoked once per picture, after decoding of a slice header
 but prior to the decoding of any coding unit and prior to the decoding process
 for reference picture list construction 
*/
static struct rps *
process_reference_picture_set(bool idr, struct hevc_slice *hslice, struct hevc_param_set * hps)
{
    struct slice_segment_header *slice = hslice->slice;
    struct hevc_nalu_header *headr = hslice->nalu;
    struct rps *rps = calloc(1, sizeof(*rps));

    struct pps *pps = hps->pps[slice->slice_pic_parameter_set_id];
    struct sps *sps = hps->sps[pps->pps_seq_parameter_set_id];
    struct vps *vps = hps->vps[sps->sps_video_parameter_set_id];

    int currPicLayerId = headr->nuh_layer_id;
    int picX = 0;

    //see (7-8)
    int MaxPicOrderCntLsb = 2 << (sps->log2_max_pic_order_cnt_lsb_minus4 + 4);
    int PicOrderCntVal = PicOrderCnt(hslice, sps, picX, false);
    /* Five lists of picture order count values are constructed to derive the RPS.
     These five lists are PocStCurrBefore, PocStCurrAfter, PocStFoll, PocLtCurr and PocLtFoll,
     with NumPocStCurrBefore, NumPocStCurrAfter, NumPocStFoll, NumPocLtCurr and NumPocLtFoll
     number of elements, respectively.
     If the current picture is an IDR picture, PocStCurrBefore, PocStCurrAfter,
     PocStFoll, PocLtCurr and PocLtFoll are all set to be empty, and NumPocStCurrBefore, 
     NumPocStCurrAfter, NumPocStFoll, NumPocLtCurr and NumPocLtFoll are all set equal to 0.*/
    if (idr) {
        rps->PocStCurrBefore = NULL;
        rps->PocStCurrAfter = NULL;
        rps->PocStFoll = NULL;
        rps->PocLtCurr = NULL;
        rps->PocLtFoll = NULL;

        rps->NumPocStCurrBefore = 0;
        rps->NumPocStCurrAfter = 0;
        rps->NumPocStFoll = 0;
        rps->NumPocLtCurr = 0;
        rps->NumPocLtFoll = 0;
    } else {

        /*value  CurrRpsIdx in the range of 0 to num_short_term_ref_pic_sets - 1, */
        /* see (8-5) */
        int i = 0, j = 0, k = 0;
        for (; i < slice->NumNegativePics[slice->CurrRpsIdx] ; i++ ) {
            if (slice->UsedByCurrPicS0[slice->CurrRpsIdx][i]) {
                rps->PocStCurrBefore[j++] = PicOrderCntVal + slice->DeltaPocS0[slice->CurrRpsIdx][i];
            } else {
                rps->PocStFoll[k++] = PicOrderCntVal + slice->DeltaPocS0[slice->CurrRpsIdx][i];
            }
        }
        rps->NumPocStCurrBefore = j;
        for (i = 0, j = 0; i < slice->NumPositivePics[slice->CurrRpsIdx]; i++) {
            if (slice->UsedByCurrPicS1[slice->CurrRpsIdx][i]) {
                rps->PocStCurrAfter[j++] = PicOrderCntVal + slice->DeltaPocS1[slice->CurrRpsIdx][i];
            } else {
                rps->PocStFoll[k++] = PicOrderCntVal + slice->DeltaPocS1[slice->CurrRpsIdx][i];
            }
        }
        rps->NumPocStCurrAfter = j;
        rps->NumPocStFoll = k;
        for (i = 0, j = 0, k = 0; i < (int)slice->num_long_term_sps + (int)slice->num_long_term_pics; i++) {
            int pocLt = slice->PocLsbLt[i];
            if (slice->terms[i].delta_poc_msb_present_flag) {
                pocLt += PicOrderCntVal - slice->DeltaPocMsbCycleLt[i] * MaxPicOrderCntLsb -
                    (PicOrderCntVal & ( MaxPicOrderCntLsb - 1));
            }
            if (slice->UsedByCurrPicLt[i]) {
                rps->PocLtCurr[j] = pocLt;
                rps->CurrDeltaPocMsbPresentFlag[j++] = slice->terms[i].delta_poc_msb_present_flag;
            } else {
                rps->PocLtFoll[k] = pocLt;
                rps->FollDeltaPocMsbPresentFlag[k++] = slice->terms[i].delta_poc_msb_present_flag;
            }
        }
        rps->NumPocLtCurr = j;
        rps->NumPocLtFoll = k;
    }

    /* (8-6)*/
    /* step 1 */
    for (int i = 0; i < rps->NumPocLtCurr; i++) {
        if (!rps->CurrDeltaPocMsbPresentFlag[i]) {
            if (is_ref_pic_in_dpb(picX, PicOrderCntVal & (MaxPicOrderCntLsb-1), rps->PocLtCurr[i], (vps->vps_ext ? vps->vps_ext->layer_id_in_nuh[i] : 0), currPicLayerId)) {
                rps->RefPicSetLtCurr[i] = picX;
            } else {
                rps->RefPicSetLtCurr[i] = -1; //means no reference picture
            }
        } else {
            if (is_ref_pic_in_dpb(picX, PicOrderCntVal, rps->PocLtCurr[i], (vps->vps_ext ? vps->vps_ext->layer_id_in_nuh[i] : 0), currPicLayerId)) {
                rps->RefPicSetLtCurr[i] = picX;
            } else {
                rps->RefPicSetLtCurr[i] = -1;
            }
        }
    }
    for (int i = 0; i < rps->NumPocLtFoll; i ++) {
        if (!rps->FollDeltaPocMsbPresentFlag[i]) {
            if (is_ref_pic_in_dpb(picX, PicOrderCntVal & (MaxPicOrderCntLsb-1), rps->PocLtFoll[i], (vps->vps_ext ? vps->vps_ext->layer_id_in_nuh[i] : 0), currPicLayerId)) {
                rps->RefPicSetLtFoll[i] = picX;
            } else {
                rps->RefPicSetLtFoll[i] = -1;
            }
        } else {
            if (is_ref_pic_in_dpb(picX, PicOrderCntVal, rps->PocLtFoll[i], (vps->vps_ext ? vps->vps_ext->layer_id_in_nuh[i] : 0), currPicLayerId)) {
                rps->RefPicSetLtFoll[i] = picX;
            } else {
                rps->RefPicSetLtFoll[i] = -1;
            }
        }
    }
    /* step 2 */
    /* All reference pictures that are included in RefPicSetLtCurr or RefPicSetLtFoll
     and have nuh_layer_id equal to currPicLayerId are marked as "used for long-term reference".*/
    
    /* step 3*/
    for (int i = 0; i < rps->NumPocStCurrBefore; i++ ) {
        if (is_ref_pic_in_dpb(picX, PicOrderCntVal & (MaxPicOrderCntLsb-1), rps->PocStCurrBefore[i], (vps->vps_ext ? vps->vps_ext->layer_id_in_nuh[i] : 0), currPicLayerId)) {
            rps->RefPicSetStCurrBefore[i] = picX;
        } else {
            rps->RefPicSetStCurrBefore[i] = -1;
        }
    }
    for (int i = 0; i < rps->NumPocStCurrAfter; i++ ) {
        if (is_ref_pic_in_dpb(picX, PicOrderCntVal, rps->PocStCurrAfter[i], (vps->vps_ext ? vps->vps_ext->layer_id_in_nuh[i] : 0), currPicLayerId)) {
            rps->RefPicSetStCurrAfter[i] = picX;
        } else {
            rps->RefPicSetStCurrAfter[i] = -1;
        }
    }
    for (int i = 0; i < rps->NumPocStFoll; i++ ) {
        if (is_ref_pic_in_dpb(picX, PicOrderCntVal, rps->PocStFoll[i], (vps->vps_ext ? vps->vps_ext->layer_id_in_nuh[i] : 0), currPicLayerId)) {
            rps->RefPicSetStFoll[i] = picX;
        } else {
            rps->RefPicSetStFoll[i] = -1;
        }
    }
    /*step 4*/
    /*All reference pictures in the DPB that are not included in RefPicSetLtCurr, RefPicSetLtFoll,
    RefPicSetStCurrBefore, RefPicSetStCurrAfter, or RefPicSetStFoll and have nuh_layer_id equal to
    currPicLayerId are marked as "unused for reference"*/

    return rps;
}
#if 0
/* 8.3.3 
 This process is invoked once per coded picture when the current picture is a BLA picture
 or is a CRA picture with NoRaslOutputFlag equal to 1.*/
static void
process_generating_unavailable_reference_pictures(struct hevc_nalu_header *headr, struct slice_segment_header *slice, struct rps *rps)
{
    if (headr->nal_unit_type == BLA_N_LP || headr->nal_unit_type == BLA_W_LP ||
     headr->nal_unit_type == BLA_W_RADL || headr->nal_unit_type == CRA_NUT) {
        for (int i = 0; i < rps->NumPocStFoll; i ++) {
            PicOrderCntVal = rps->PocStFoll[i];
            PicOutputFlag = 0;
            USED_FOR_SHORT_TERM_REFERENCE;
            rps->RefPicSetStFoll[i] = ;
        }
        for (int i = 0; i < rps->NumPocLtFoll; i ++) {
            rps->RefPicSetLtFoll[i] = UNUSED_FOR_REFERENCE;
            PicOrderCntVal = rps->PocLtFoll[i];
            USED_FOR_LONG_TERM_REFERENCE
            rps->RefPicSetLtFoll[i] = ;
        }
     }
}

//8.3.3.2
static void
process_gerneration_of_one_unavailable_picture(void)
{
    luma = 1 << (BitDepth -1);
    if (ChromaArrayType != 0) {
        cr = cb = 1 << (BitDepth -1);
    }

}
#endif
/*see 8.3.4
This process is invoked at the beginning of the decoding process for each P or B slice */
static void
process_reference_picture_lists_construction(struct hevc_slice *hslice, struct hevc_param_set * hps)
{
    struct rps *rps = hslice->rps;
    struct slice_segment_header *slice = hslice->slice;
    if (slice->slice_type == SLICE_TYPE_I) {
        return ;
    }

    struct pps *pps = hps->pps[slice->slice_pic_parameter_set_id];
    // struct sps *sps = hps->sps[pps->pps_seq_parameter_set_id];

    int NumRpsCurrTempList0 = MAX((int)(slice->num_ref_idx_l0_active_minus1) + 1, slice->NumPicTotalCurr);
    //see (8-8)/ f-65 , F.8.3.4 Decoding process for reference picture lists construction
    int rIdx = 0;
    int currPic = 0;
    int * RefPicListTemp0 = calloc(NumRpsCurrTempList0, sizeof(int));
    while (rIdx < NumRpsCurrTempList0) {
        for (int i = 0; i < rps->NumPocStCurrBefore && rIdx < NumRpsCurrTempList0; rIdx++, i++)
            RefPicListTemp0[rIdx] = rps->RefPicSetStCurrBefore[i];
        for (int i = 0; i < rps->NumPocStCurrAfter && rIdx < NumRpsCurrTempList0; rIdx++, i++)
            RefPicListTemp0[rIdx] = rps->RefPicSetStCurrAfter[i];
        for (int i = 0; i < rps->NumPocLtCurr && rIdx < NumRpsCurrTempList0; rIdx++, i++)
            RefPicListTemp0[rIdx] = rps->RefPicSetLtCurr[i];
        if (pps->pps_scc_ext.pps_curr_pic_ref_enabled_flag)
            RefPicListTemp0[rIdx++] = currPic;
    }
    //see (8-9) / f-66
    for (rIdx = 0; rIdx <= (int)slice->num_ref_idx_l0_active_minus1; rIdx++) {
        rps->RefPicList0[rIdx] = slice->ref_pic_list_modification_flag_l0 ? RefPicListTemp0[slice->list_entry_l0[rIdx]] : RefPicListTemp0[rIdx];
    }
    if (pps->pps_scc_ext.pps_curr_pic_ref_enabled_flag && !slice->ref_pic_list_modification_flag_l0 &&
            NumRpsCurrTempList0 > (int)(slice->num_ref_idx_l0_active_minus1 + 1)) {
        rps->RefPicList0[slice->num_ref_idx_l0_active_minus1] = currPic;
    }
    if (slice->slice_type == SLICE_TYPE_B) {
        int NumRpsCurrTempList1 = MAX((int)slice->num_ref_idx_l1_active_minus1 + 1, slice->NumPicTotalCurr);
        int * RefPicListTemp1 = calloc(NumRpsCurrTempList1, sizeof(int));
        /* (8-10) */
        rIdx = 0;
        while (rIdx < NumRpsCurrTempList1) {
            for (int i = 0; i < rps->NumPocStCurrAfter && rIdx < NumRpsCurrTempList1; rIdx++, i++ )
                RefPicListTemp1[rIdx] = rps->RefPicSetStCurrAfter[i];
            for (int i = 0; i < rps->NumPocStCurrBefore && rIdx < NumRpsCurrTempList1; rIdx++, i++ )
                RefPicListTemp1[rIdx] = rps->RefPicSetStCurrBefore[i];
            for (int i = 0; i < rps->NumPocLtCurr && rIdx < NumRpsCurrTempList1; rIdx++, i++ )
                RefPicListTemp1[rIdx] = rps->RefPicSetLtCurr[i];
            if (pps->pps_scc_ext.pps_curr_pic_ref_enabled_flag)
                RefPicListTemp1[rIdx++] = currPic;
        }
        /* (8-11) */
        for( rIdx = 0; rIdx <= (int)slice->num_ref_idx_l1_active_minus1; rIdx++) {
            rps->RefPicList1[rIdx] = slice->ref_pic_list_modification_flag_l1 ? RefPicListTemp1[slice->list_entry_l1[rIdx]] :
                RefPicListTemp1[rIdx];
        }

        free(RefPicListTemp1);
    }

    free(RefPicListTemp0);
}

/* 8.3.5,
  at the beginning of the decoding process for each P or B slice,
   after decoding of the slice header as well as the invocation of the
   decoding process for reference picture set as specified in clause 8.3.2
*/

//I.8.3.5, when the current slice is a P or B slice.
static void
process_target_reference_index_for_residual_predication(struct hevc_slice *hslice, struct hevc_param_set * hps)
{
    struct rps *rps = hslice->rps;
    struct slice_segment_header *slice = hslice->slice;
    if (slice->slice_type == SLICE_TYPE_I) {
        return;
    }

    struct pps *pps = hps->pps[slice->slice_pic_parameter_set_id];
    struct sps *sps = hps->sps[pps->pps_seq_parameter_set_id];

    int RpRefPicAvailFlagL0 = 0, RpRefPicAvailFlagL1 = 0;
    int RpRefIdxL0 UNUSED = -1, RpRefIdxL1 UNUSED = -1;
    int CurrPic = 0;

    for (int x = 0; x <= ((slice->slice_type == SLICE_TYPE_B) ? 1 : 0); x++) {
        int minPocDiff = (1 << 15) - 1;
        if (x == 0) {
            for (uint32_t i = 0; i <= slice->num_ref_idx_l0_active_minus1; i ++) {
                int pocDiff = ABS(DiffPicOrderCnt(hslice, sps, CurrPic, rps->RefPicList0[i]));
                if (pocDiff !=0 && pocDiff < minPocDiff) {
                    minPocDiff = pocDiff;
                    RpRefIdxL0 = 0;
                    RpRefPicAvailFlagL0 = 1;
                }
            }
        } else if (x == 1) {
            for (uint32_t i = 0; i <= slice->num_ref_idx_l1_active_minus1; i++) {
                int pocDiff = ABS(DiffPicOrderCnt(hslice, sps, CurrPic, rps->RefPicList1[i]));
                if (pocDiff !=0 && pocDiff < minPocDiff) {
                    minPocDiff = pocDiff;
                    RpRefIdxL1 = 0;
                    RpRefPicAvailFlagL1 = 1;
                }
            }
        }
    }
    //see I.8.3.2
    int DispAvailFlag = 1;//TODO
    //see (I-61)
    rps->RpRefPicAvailFlag = (RpRefPicAvailFlagL0 || RpRefPicAvailFlagL1) && DispAvailFlag;
}

/* see F.7.2 */
bool
more_data_in_slice_segment_header_extension(uint64_t pos, struct bits_vec *v, struct slice_segment_header *slice)
{
    uint64_t cur_pos = (v->ptr - v->start) * 8 + 7 - v->offset;
    if (cur_pos - pos < slice->slice_segment_header_extension_length * 8) {
        return true;
    }
    return false;
}

void
ref_pic_lists_modification(struct bits_vec *v, struct slice_segment_header *slice, int NumPicTotalCurr)
{
    slice->ref_pic_list_modification_flag_l0 = READ_BIT(v);
    if (slice->ref_pic_list_modification_flag_l0) {
        slice->list_entry_l0 = calloc((slice->num_ref_idx_l0_active_minus1 +1)* 4, 1);
        for (uint32_t i = 0; i <= slice->num_ref_idx_l0_active_minus1; i++ ) {
            slice->list_entry_l0[i] = READ_BITS(v, log2ceil(NumPicTotalCurr));
        }
    }
    if (slice->slice_type == SLICE_TYPE_B) {
        slice->ref_pic_list_modification_flag_l1 = READ_BIT(v);
        if (slice->ref_pic_list_modification_flag_l1) {
            slice->list_entry_l1 = calloc((slice->num_ref_idx_l1_active_minus1+1) *4, 1);
            for (uint32_t i = 0; i <= slice->num_ref_idx_l1_active_minus1; i++ ) {
                slice->list_entry_l1[i] = READ_BITS(v, log2ceil(NumPicTotalCurr));
            }
        }
    }

}

//see I.7.3.6.1
static struct slice_segment_header *
parse_slice_segment_header(struct bits_vec *v, struct hevc_nalu_header *headr,
        struct hevc_param_set * hps, uint32_t *SliceAddrRs)
{
    struct slice_segment_header *slice = calloc(1, sizeof(*slice));

    static int slice_idx = 0;
    slice->idx = slice_idx++;

    //init ScanOrder table
    for (int log2blocksize = 0; log2blocksize < 6; log2blocksize++) {
        if (log2blocksize >= 0 && log2blocksize < 6) {
            if (log2blocksize < 4) {
                slice->ScanOrder[log2blocksize][0] =
                    hevc_init_up_right_scan_order(1 << log2blocksize);
                slice->ScanOrder[log2blocksize][1] =
                    hevc_init_horizontal_scan_order(1 << log2blocksize);
                slice->ScanOrder[log2blocksize][2] =
                    hevc_init_vertical_scan_order(1 << log2blocksize);
            }
            if (log2blocksize >= 2) {
                slice->ScanOrder[log2blocksize][3] =
                    hevc_init_traverse_scan_order(1 << log2blocksize);
            }
        }
    }

    // the first VCL NAL unit of the coded picture shall have first_slice_segment_in_pic_flag = 1 
    uint8_t first_slice_segment_in_pic_flag = READ_BIT(v);
    if (headr->nal_unit_type >= BLA_W_LP && headr->nal_unit_type <= RSV_IRAP_VCL23) {
        slice->no_output_of_prior_pics_flag = READ_BIT(v);
    }
    slice->slice_pic_parameter_set_id = GOL_UE(v);
    /* 7.4.7.1: in the range 0..63, and it indexes hps->pps[64] */
    if (slice->slice_pic_parameter_set_id > 63) {
        VERR(hevc, "slice pps id %u out of range", slice->slice_pic_parameter_set_id);
        hevc_free_slice_segment_header(slice);
        return NULL;
    }

    struct pps *pps = hps->pps[slice->slice_pic_parameter_set_id];
    if (!pps) {
        VERR(hevc, "no pps for slice %d", slice->slice_pic_parameter_set_id);
        hevc_free_slice_segment_header(slice);
        return NULL;
    }
    struct sps *sps = hps->sps[pps->pps_seq_parameter_set_id];
    if (!sps) {
        VERR(hevc, "no sps for pps %d", pps->pps_seq_parameter_set_id);
        hevc_free_slice_segment_header(slice);
        return NULL;
    }
    struct vps *vps = hps->vps[sps->sps_video_parameter_set_id];
    if (!vps) {
        VERR(hevc, "no vps for sps %d", sps->sps_video_parameter_set_id);
        hevc_free_slice_segment_header(slice);
        return NULL;
    }

    VDBG(hevc, "first_slice_segment_in_pic_flag %d", first_slice_segment_in_pic_flag);
    VDBG(hevc, "slice_pic_parameter_set_id %d", slice->slice_pic_parameter_set_id);
    VDBG(hevc, "no_output_of_prior_pics_flag %d", slice->no_output_of_prior_pics_flag);

    hevc_calc_sps_params(sps);
    if (!hevc_pps_tiles_fit(sps, pps)) {
        VERR(hevc, "pps tile layout %ux%u does not fit %ux%u CTBs",
             pps->num_tile_columns_minus1 + 1, pps->num_tile_rows_minus1 + 1,
             sps->PicWidthInCtbsY, sps->PicHeightInCtbsY);
        hevc_free_slice_segment_header(slice);
        return NULL;
    }
    hevc_calc_pps_params(sps, pps);
    /* 7.4.3.3.1: both depths are at most the CTB-to-min-CB depth, so the
     * quantization group sizes below stay at least the minimum CB */
    if (pps->diff_cu_qp_delta_depth > sps->log2_diff_max_min_luma_coding_block_size ||
        pps->pps_range_ext.diff_cu_chroma_qp_offset_depth >
            sps->log2_diff_max_min_luma_coding_block_size) {
        VERR(hevc, "pps qp delta depth %u / %u deeper than the CTB",
             pps->diff_cu_qp_delta_depth,
             pps->pps_range_ext.diff_cu_chroma_qp_offset_depth);
        hevc_free_slice_segment_header(slice);
        return NULL;
    }
    //see 7-36
    slice->Log2MinCuQpDeltaSize = sps->CtbLog2SizeY - pps->diff_cu_qp_delta_depth;
    //see 7-39
    slice->Log2MinCuChromaQpOffsetSize = sps->CtbLog2SizeY - pps->pps_range_ext.diff_cu_chroma_qp_offset_depth;
    VDBG(hevc, "Log2MinCuQpDeltaSize %d, Log2MinCuChromaQpOffsetSize %d",
         slice->Log2MinCuQpDeltaSize, slice->Log2MinCuChromaQpOffsetSize);

    slice->dependent_slice_segment_flag = 0;
    if (!first_slice_segment_in_pic_flag) {
        if (pps->dependent_slice_segments_enabled_flag) {
            slice->dependent_slice_segment_flag = READ_BIT(v);
        }
        slice->slice_segment_address = READ_BITS(v, log2ceil(sps->PicSizeInCtbsY));
    } else {
        slice->slice_segment_address = 0;
    }
    VDBG(hevc, "PicSizeInCtbsY %d, bits %d, slice_segment_address %d", sps->PicSizeInCtbsY, log2ceil(sps->PicSizeInCtbsY), slice->slice_segment_address);

    if (slice->slice_segment_address >= (uint32_t)sps->PicSizeInCtbsY) {
        VERR(hevc, "slice_segment_address %u is outside the picture",
             slice->slice_segment_address);
        hevc_free_slice_segment_header(slice);
        return NULL;
    }
    slice->CuQpDeltaVal = 0;
    VDBG(hevc,
         "dependent_slice_segments_enabled_flag %d, "
         "dependent_slice_segment_flag %d",
         pps->dependent_slice_segments_enabled_flag,
         slice->dependent_slice_segment_flag);
    if (slice->dependent_slice_segment_flag) {
        *SliceAddrRs = pps->CtbAddrTsToRs[pps->CtbAddrRsToTs[slice->slice_segment_address] - 1];
    }
    if (!slice->dependent_slice_segment_flag) {
        //see 7.4.7.1 dependent_slice_segment_flag
        *SliceAddrRs = slice->slice_segment_address;
        //FIXME
        // //see I.7.3.6.1
        // int i = 0;
        // if (pps->num_extra_slice_header_bits > i) {
        //     i ++;
        //     uint8_t discardable_flag = READ_BIT(v);
        // }
        // if (pps->num_extra_slice_header_bits > i) {
        //     i ++;
        //     uint8_t cross_layer_bla_flag = READ_BIT(v);
        // }
        // for (int i = 0; i < pps->num_extra_slice_header_bits; i++ ){
        //     // slice_reserved_flag[ i ] = READ_BIT(v);
        //     SKIP_BITS(v, 1);
        // }
        if (pps->num_extra_slice_header_bits) {
            SKIP_BITS(v, pps->num_extra_slice_header_bits);
        }

        slice->slice_type = GOL_UE(v);
        VDBG(hevc, "slice_type %d, nal_type %d", slice->slice_type, headr->nal_unit_type);

        //make an assumation here, cause we have pic only
        if (slice->slice_type != SLICE_TYPE_I) {
            VERR(hevc, "only intra slices are supported, got type %d",
                 slice->slice_type);
            hevc_free_slice_segment_header(slice);
            return NULL;
        }
        if (pps->output_flag_present_flag) {
            slice->pic_output_flag = READ_BIT(v);
        } else {
            slice->pic_output_flag = 1;
        }
        if (sps->separate_colour_plane_flag == 1) {
            slice->colour_plane_id = READ_BITS(v, 2);
            // 0, 1, 2 refers to Y, Cb, Cr
            VDBG(hevc, "colour_plane_id %d", slice->colour_plane_id);
        }
        if ((vps->vps_ext && headr->nuh_layer_id > 0 && !vps->vps_ext->poc_lsb_not_present_flag[vps->LayerIdxInVps[headr->nuh_layer_id]]) ||
            (headr->nal_unit_type!= IDR_W_RADL && headr->nal_unit_type != IDR_N_LP)) {
            slice->slice_pic_order_cnt_lsb = READ_BITS(v, sps->log2_max_pic_order_cnt_lsb_minus4 + 4);
            VDBG(hevc, "slice_pic_order_cnt_lsb %d", slice->slice_pic_order_cnt_lsb);
        }

        if (headr->nal_unit_type != IDR_W_RADL && headr->nal_unit_type != IDR_N_LP) {
            slice->short_term_ref_pic_set_sps_flag = READ_BIT(v);
            if (!slice->short_term_ref_pic_set_sps_flag) {
                slice->st = calloc(1, sizeof(struct st_ref_pic_set));
                if (hevc_parse_st_ref_set(v, slice->st, sps->num_short_term_ref_pic_sets,
                                     sps->num_short_term_ref_pic_sets,
                                     sps->sps_st_ref) < 0) {
                    hevc_free_slice_segment_header(slice);
                    return NULL;
                }
            } else if (sps->num_short_term_ref_pic_sets > 1) {
                slice->short_term_ref_pic_set_idx = READ_BITS(v, log2ceil(sps->num_short_term_ref_pic_sets));
            }
            /* see 7.4.7.1 short_term_ref_pic_set_idx */
            if (slice->short_term_ref_pic_set_sps_flag) {
                slice->CurrRpsIdx = slice->short_term_ref_pic_set_idx;
            } else {
                slice->CurrRpsIdx = sps->num_short_term_ref_pic_sets;
            }
            VDBG(hevc, "long_term_ref_pics_present_flag %d", sps->long_term_ref_pics_present_flag);
            if (sps->long_term_ref_pics_present_flag) {
                if (sps->num_long_term_ref_pics_sps > 0) {
                    slice->num_long_term_sps = GOL_UE(v);
                }
                slice->num_long_term_pics = GOL_UE(v);
                slice->PocLsbLt = calloc(MAX(sps->num_long_term_ref_pics_sps, slice->num_long_term_sps + slice->num_long_term_pics), 1);
                slice->UsedByCurrPicLt = calloc(MAX(sps->num_long_term_ref_pics_sps, slice->num_long_term_sps + slice->num_long_term_pics), 1);
                slice->terms = calloc((slice->num_long_term_sps + slice->num_long_term_pics), sizeof(struct slice_long_term));
                slice->DeltaPocMsbCycleLt = calloc(slice->num_long_term_sps, sizeof(int));
                VDBG(hevc, "num_long_term_sps %d, num_long_term_pics %d", slice->num_long_term_sps, slice->num_long_term_pics);
                for (uint32_t i = 0; i < slice->num_long_term_sps + slice->num_long_term_pics; i ++) {
                    if (i < slice->num_long_term_sps) {
                        if (sps->num_long_term_ref_pics_sps > 1) {
                            slice->terms[i].lt_idx_sps = READ_BITS(v, log2ceil(sps->num_long_term_ref_pics_sps));
                        }
                        slice->PocLsbLt[i] = sps->sps_lt_ref->lt_ref_pic_poc_lsb_sps[slice->terms[i].lt_idx_sps];
                        slice->UsedByCurrPicLt[i] = sps->sps_lt_ref->used_by_curr_pic_lt_sps_flag[slice->terms[i].lt_idx_sps];
                    } else {
                        slice->terms[i].poc_lsb_lt = READ_BITS(v, sps->log2_max_pic_order_cnt_lsb_minus4 + 4);
                        slice->terms[i].used_by_curr_pic_lt_flag = READ_BIT(v);
                        slice->PocLsbLt[i] = slice->terms[i].poc_lsb_lt;
                        slice->UsedByCurrPicLt[i] = slice->terms[i].used_by_curr_pic_lt_flag;
                    }
                    slice->terms[i].delta_poc_msb_present_flag = READ_BIT(v);
                    if (slice->terms[i].delta_poc_msb_present_flag) {
                        slice->terms[i].delta_poc_msb_cycle_lt = GOL_UE(v);
                    }
                    /* see (7-52) */
                    if (i == 0 || i == slice->num_long_term_sps) {
                        slice->DeltaPocMsbCycleLt[i] = slice->terms[i].delta_poc_msb_cycle_lt;
                    } else {
                        slice->DeltaPocMsbCycleLt[i] = slice->terms[i].delta_poc_msb_cycle_lt+ 
                                slice->DeltaPocMsbCycleLt[i - 1];
                    }
                }
            }
            if (sps->sps_temporal_mvp_enabled_flag) {
                slice->slice_temporal_mvp_enabled_flag = READ_BIT(v);
            } else {
                slice->slice_temporal_mvp_enabled_flag = 0;
            }
        }

        struct st_ref_pic_set *st;
        if (!slice->short_term_ref_pic_set_sps_flag) {
            slice->st = calloc(1, sizeof(struct st_ref_pic_set));
            st = slice->st;
        } else {
            st = sps->sps_st_ref + slice->short_term_ref_pic_set_idx;
        }
        int stRpsIdx = slice->CurrRpsIdx;
        /*see (7-59)*/
        int RefRpsIdx = stRpsIdx - (st->delta_idx_minus1 + 1);
        int deltaRps = (1 - 2 * st->delta_rps_sign) *(st->abs_delta_rps_minus1 + 1);
        if (st->inter_ref_pic_set_prediction_flag == 1) {
            /* (7-61)*/
            int i = 0;
            for (int j = slice->NumPositivePics[ RefRpsIdx ] - 1; j >= 0; j--) {
                int dPoc = slice->DeltaPocS1[ RefRpsIdx ][ j ] + deltaRps;
                if (dPoc < 0 && st->ref_used[slice->NumNegativePics[RefRpsIdx]+j].use_delta_flag) {
                    slice->DeltaPocS0[stRpsIdx][i] = dPoc;
                    slice->UsedByCurrPicS0[stRpsIdx][i++] = st->ref_used[slice->NumNegativePics[RefRpsIdx] + j].used_by_curr_pic_flag;
                }
            }
            if (deltaRps < 0 && st->ref_used[slice->NumDeltaPocs[RefRpsIdx]].use_delta_flag) {
                slice->DeltaPocS0[stRpsIdx][i] = deltaRps;
                slice->UsedByCurrPicS0[ stRpsIdx ][ i++ ] = st->ref_used[slice->NumDeltaPocs[ RefRpsIdx]].used_by_curr_pic_flag;
            }
            for (int j = 0; j < slice->NumNegativePics[ RefRpsIdx ]; j++ ) {
                int dPoc = slice->DeltaPocS0[ RefRpsIdx ][ j ] + deltaRps;
                if (dPoc < 0 && st->ref_used[j].use_delta_flag) {
                    slice->DeltaPocS0[ stRpsIdx ][ i ] = dPoc;
                    slice->UsedByCurrPicS0[ stRpsIdx ][ i++ ] = st->ref_used[j].used_by_curr_pic_flag;
                }
            }
            slice->NumNegativePics[stRpsIdx] = i;
            /*(7-62)*/
            i = 0;
            for (int j = slice->NumNegativePics[RefRpsIdx]-1; j >= 0; j--) {
                int dPoc = slice->DeltaPocS0[RefRpsIdx][j] + deltaRps;
                if (dPoc > 0 && st->ref_used[j].use_delta_flag) {
                    slice->DeltaPocS1[stRpsIdx][i] = dPoc;
                    slice->UsedByCurrPicS1[stRpsIdx][i++] = st->ref_used[j].used_by_curr_pic_flag;
                }
            }
            if (deltaRps > 0 && st->ref_used[slice->NumDeltaPocs[RefRpsIdx]].use_delta_flag) {
                slice->DeltaPocS1[ stRpsIdx ][ i ] = deltaRps;
                slice->UsedByCurrPicS1[ stRpsIdx ][ i++ ] = st->ref_used[slice->NumDeltaPocs[RefRpsIdx]].used_by_curr_pic_flag;
            }
            for (int j = 0; j < slice->NumPositivePics[ RefRpsIdx ]; j++) {
                int dPoc = slice->DeltaPocS1[ RefRpsIdx ][ j ] + deltaRps;
                if (dPoc > 0 && st->ref_used[slice->NumNegativePics[RefRpsIdx] + j].use_delta_flag) {
                    slice->DeltaPocS1[stRpsIdx][i] = dPoc;
                    slice->UsedByCurrPicS1[stRpsIdx][i++] =
                        st->ref_used[slice->NumNegativePics[ RefRpsIdx ] + j ].used_by_curr_pic_flag;
                }
            }
            slice->NumPositivePics[ stRpsIdx ] = i;
        } else {
            /* (7-63) */
            slice->NumNegativePics[stRpsIdx] = st->num_negative_pics;
            /* (7-64) */
            slice->NumPositivePics[stRpsIdx] = st->num_positive_pics;
            /* (7-65)*/
            for (uint32_t i = 0; i < st->num_negative_pics; i ++) {
                slice->UsedByCurrPicS0[stRpsIdx][i] = st->used_by_curr_pic_s0_flag[i];
                slice->UsedByCurrPicS1[stRpsIdx][i] = st->used_by_curr_pic_s1_flag[i];
                if (i == 0) {
                    /*(7-67)*/
                    slice->DeltaPocS0[stRpsIdx][i] = -(st->delta_poc_s0_minus1[i] + 1);
                    slice->DeltaPocS1[stRpsIdx][i] = st->delta_poc_s1_minus1[i] + 1; 
                } else {
                    slice->DeltaPocS0[stRpsIdx][i] = slice->DeltaPocS0[stRpsIdx][i - 1] - (st->delta_poc_s0_minus1[i] + 1);
                    slice->DeltaPocS1[stRpsIdx][i] = slice->DeltaPocS1[stRpsIdx][i - 1] + (st->delta_poc_s1_minus1[i] + 1);
                }
            }
            
        }
        /* (7-71) */
        slice->NumDeltaPocs[stRpsIdx] = slice->NumNegativePics[stRpsIdx] + slice->NumPositivePics[stRpsIdx];

        //see (7-57)
        for (int i = 0; i < slice->NumNegativePics[slice->CurrRpsIdx]; i++ )
            if (sps->sps_st_ref[slice->CurrRpsIdx].used_by_curr_pic_s0_flag[i]) {//TODO
                slice->NumPicTotalCurr ++;
            }
        for (int i = 0; i < slice->NumPositivePics[slice->CurrRpsIdx]; i++) {
            if (sps->sps_st_ref[slice->CurrRpsIdx].used_by_curr_pic_s1_flag[i]) {
                slice->NumPicTotalCurr ++;
            }
        }
        for (uint32_t i = 0; i < slice->num_long_term_sps + slice->num_long_term_pics; i++) {
            if(slice->UsedByCurrPicLt[i]) {
                slice->NumPicTotalCurr++;
            }
        }
        if (pps->pps_scc_extension_flag && pps->pps_scc_ext.pps_curr_pic_ref_enabled_flag) {
            slice->NumPicTotalCurr++;
        }

        if (vps->vps_ext) {
            if (headr->nuh_layer_id > 0 && !vps->vps_ext->default_ref_layers_active_flag &&
                    vps->NumDirectRefLayers[headr->nuh_layer_id] > 0) {
                slice->inter_layer_pred_enabled_flag = READ_BIT(v);
                if (slice->inter_layer_pred_enabled_flag && vps->NumDirectRefLayers[headr->nuh_layer_id] > 1) {
                    if (!vps->vps_ext->max_one_active_ref_layer_flag) {
                        slice->num_inter_layer_ref_pics_minus1 = READ_BITS(v, log2ceil(vps->NumRefListLayers[headr->nuh_layer_id]));
                    }
                    //see I-32, F-52
                    int j = 0;
                    // int refLayerPicIdc[64];
                    for(int i = 0; i < vps->NumRefListLayers[headr->nuh_layer_id]; i++ ) {
                        int TemporalId = headr->nuh_temporal_id;
                        int refLayerIdx = vps->LayerIdxInVps[vps->IdRefListLayer[headr->nuh_layer_id][i]];
                        if( vps->vps_ext->sub_layers_vps_max_minus1[refLayerIdx] >= TemporalId && 
                            ( TemporalId == 0 || vps->vps_ext->max_tid_il_ref_pics_plus1[refLayerIdx][vps->LayerIdxInVps[headr->nuh_layer_id]] > TemporalId))
                            slice->refLayerPicIdc[j++] = i;
                    }
                    slice->numRefLayerPics = j;
                    //see I-33, F-53
                    // int NumActiveRefLayerPics;
                    if (headr->nuh_layer_id == 0 || slice->numRefLayerPics == 0)
                        slice->NumActiveRefLayerPics = 0;
                    else if (vps->vps_ext->default_ref_layers_active_flag )
                        slice->NumActiveRefLayerPics = slice->numRefLayerPics;
                    else if (!slice->inter_layer_pred_enabled_flag)
                        slice->NumActiveRefLayerPics = 0;
                    else if (vps->vps_ext->max_one_active_ref_layer_flag || vps->NumRefListLayers[headr->nuh_layer_id ] == 1 )
                        slice->NumActiveRefLayerPics = 1;
                    else
                        slice->NumActiveRefLayerPics = slice->num_inter_layer_ref_pics_minus1 + 1;
                    if (slice->NumActiveRefLayerPics != vps->NumDirectRefLayers[headr->nuh_layer_id]) {
                        slice->inter_layer_pred_layer_idc = calloc(slice->NumActiveRefLayerPics, sizeof(uint32_t));
                        for (int i = 0; i < slice->NumActiveRefLayerPics; i++) {
                            slice->inter_layer_pred_layer_idc[i] = READ_BITS(v, log2ceil(vps->NumRefListLayers[headr->nuh_layer_id]));
                        }
                    }
                }
            }
        }
        //see I.7.4.7.1
        int DepthFlag = vps->DepthLayerFlag[headr->nuh_layer_id];
        //see I.7.4.7.1
        int inCmpPredAvailFlag = 0;
        int allRefCmpLayersAvailFlag = 1;
        if (allRefCmpLayersAvailFlag) {
            if (DepthFlag == 0) {
                //see (I-17)
                inCmpPredAvailFlag = sps->sps_3d_ext[DepthFlag].vsp_mc_enabled_flag ||
                                     sps->sps_3d_ext[DepthFlag].dbbp_enabled_flag ||
                                     sps->sps_3d_ext[DepthFlag].depth_ref_enabled_flag;
            } else {
                //see (I-18)
                inCmpPredAvailFlag = sps->sps_3d_ext[DepthFlag].intra_contour_enabled_flag ||
                                     sps->sps_3d_ext[DepthFlag].cqt_cu_part_pred_enabled_flag ||
                                     sps->sps_3d_ext[DepthFlag].tex_mc_enabled_flag;
            }
        }
        VDBG(hevc, "inCmpPredAvailFlag %d", inCmpPredAvailFlag);
        if (inCmpPredAvailFlag) {
            slice->in_comp_pred_flag = READ_BIT(v);
        }
        slice->slice_sao_luma_flag = 0;
        slice->slice_sao_chroma_flag = 0;

        VDBG(hevc, "sample_adaptive_offset_enabled_flag %d", sps->sample_adaptive_offset_enabled_flag);
        VDBG(hevc, "ChromaArrayType %d", sps->ChromaArrayType);
        
        if (sps->sample_adaptive_offset_enabled_flag) {
            slice->slice_sao_luma_flag = READ_BIT(v);
            if (sps->ChromaArrayType != 0) {
                slice->slice_sao_chroma_flag = READ_BIT(v);
            } else {
                slice->slice_sao_chroma_flag = 0;
            }
        } else {
            slice->slice_sao_luma_flag = 0;
        }
        VDBG(hevc, "slice_sao_luma_flag %d", slice->slice_sao_luma_flag);
        VDBG(hevc, "slice_sao_chroma_flag %d", slice->slice_sao_chroma_flag);
        if (slice->slice_type == SLICE_TYPE_P || slice->slice_type == SLICE_TYPE_B) {
            uint8_t num_ref_idx_active_override_flag = READ_BIT(v);
            if (num_ref_idx_active_override_flag) {
                slice->num_ref_idx_l0_active_minus1 = GOL_UE(v);
                if (slice->slice_type == SLICE_TYPE_B) {
                    slice->num_ref_idx_l1_active_minus1 = GOL_UE(v);
                } else {
                    slice->num_ref_idx_l1_active_minus1 = pps->num_ref_idx_l1_default_active_minus1;
                }
            } else {
                slice->num_ref_idx_l0_active_minus1 = pps->num_ref_idx_l0_default_active_minus1;
                slice->num_ref_idx_l1_active_minus1 = pps->num_ref_idx_l1_default_active_minus1;
            }

            VDBG(hevc, "lists_modification_present_flag %d", pps->lists_modification_present_flag);
            VDBG(hevc, "NumPicTotalCurr %d", slice->NumPicTotalCurr);
            if (pps->lists_modification_present_flag && slice->NumPicTotalCurr > 1 ) {
                ref_pic_lists_modification(v, slice, slice->NumPicTotalCurr);
            }
            if (slice->slice_type == SLICE_TYPE_B) {
                slice->mvd_l1_zero_flag = READ_BIT(v);
            }
            if (pps->cabac_init_present_flag) {
                slice->cabac_init_flag = READ_BIT(v);
            }
            VDBG(hevc, "mvd_l1_zero_flag %d", slice->mvd_l1_zero_flag);
            VDBG(hevc, "cabac_init_present_flag %d, cabac_init_flag %d", pps->cabac_init_present_flag, slice->cabac_init_flag);

            VDBG(hevc, "slice_temporal_mvp_enabled_flag %d", slice->slice_temporal_mvp_enabled_flag);
            if (slice->slice_temporal_mvp_enabled_flag) {
                uint8_t collocated_from_l0_flag = 0;
                if (slice->slice_type == SLICE_TYPE_B) {
                    collocated_from_l0_flag = READ_BIT(v);
                } else {
                    collocated_from_l0_flag = 1;
                }
                if ((collocated_from_l0_flag && slice->num_ref_idx_l0_active_minus1 > 0) ||
                    (!collocated_from_l0_flag && slice->num_ref_idx_l1_active_minus1 > 0)) {
                    slice->collocated_ref_idx = GOL_UE(v);
                }
            }

            VDBG(hevc, "weighted_pred_flag %d", pps->weighted_pred_flag);
            VDBG(hevc, "weighted_bipred_flag %d", pps->weighted_bipred_flag);
            VDBG(hevc, "NumRefListLayers %d", vps->NumRefListLayers[headr->nuh_layer_id]);
            if ((pps->weighted_pred_flag && slice->slice_type == SLICE_TYPE_P) ||
                (pps->weighted_bipred_flag && slice->slice_type == SLICE_TYPE_B)) {
                    /* pred_weight_table is not parsed; only intra slices get here */
                    VERR(hevc, "pred_weight_table is not supported");
                    hevc_free_slice_segment_header(slice);
                    return NULL;
                // parse_pred_weight_table();
            } else if (!DepthFlag && vps->NumRefListLayers[headr->nuh_layer_id] > 0) {
                slice->slice_ic_enabled_flag = READ_BIT(v);
                if (slice->slice_ic_enabled_flag) {
                    slice->slice_ic_disabled_merge_zero_idx_flag = READ_BIT(v);
                }
            }
            slice->five_minus_max_num_merge_cand = GOL_UE(v);
            VDBG(hevc, "five_minus_max_num_merge_cand %d", slice->five_minus_max_num_merge_cand);

            if (sps->sps_scc_ext.motion_vector_resolution_control_idc == 2) {
                slice->use_integer_mv_flag = READ_BIT(v);
            }
        }

        slice->slice_qp_delta = GOL_SE(v);
        VDBG(hevc, "slice_qp_delta %d", slice->slice_qp_delta);

        if (pps->pps_slice_chroma_qp_offsets_present_flag) {
            slice->slice_cb_qp_offset = GOL_SE(v);
            slice->slice_cr_qp_offset = GOL_SE(v);
            VDBG(hevc, "slice_cb_qp_offset %d", slice->slice_cb_qp_offset);
            VDBG(hevc, "slice_cr_qp_offset %d", slice->slice_cr_qp_offset);
        } else {
            slice->slice_cb_qp_offset = 0;
            slice->slice_cr_qp_offset = 0;
        }
        if (pps->pps_scc_ext.pps_slice_act_qp_offsets_present_flag) {
            slice->slice_act_y_qp_offset = GOL_SE(v);
            slice->slice_act_cb_qp_offset = GOL_SE(v);
            slice->slice_act_cr_qp_offset = GOL_SE(v);
        } else {
            slice->slice_act_y_qp_offset = 0;
            slice->slice_act_cb_qp_offset = 0;
            slice->slice_act_cr_qp_offset = 0;
        }

        if (pps->pps_range_ext.chroma_qp_offset_list_enabled_flag) {
            slice->cu_chroma_qp_offset_enabled_flag = READ_BIT(v);
        } else {
            slice->cu_chroma_qp_offset_enabled_flag = 0;
        }
        uint8_t deblocking_filter_override_flag = 0;
        if (pps->deblocking_filter_override_enabled_flag) {
            deblocking_filter_override_flag = READ_BIT(v);
        }
        if (deblocking_filter_override_flag) {
            slice->slice_deblocking_filter_disabled_flag = READ_BIT(v);
            if (!slice->slice_deblocking_filter_disabled_flag) {
                slice->slice_beta_offset_div2 = GOL_SE(v);
                slice->slice_tc_offset_div2 = GOL_SE(v);
            } else {
                slice->slice_beta_offset_div2 = pps->pps_beta_offset_div2;
                slice->slice_tc_offset_div2 = pps->pps_tc_offset_div2;
            }
        } else {
            slice->slice_deblocking_filter_disabled_flag = pps->pps_deblocking_filter_disabled_flag;
            slice->slice_beta_offset_div2 = pps->pps_beta_offset_div2;
            slice->slice_tc_offset_div2 = pps->pps_tc_offset_div2;
        }
        VDBG(hevc, "slice_deblocking_filter_disabled_flag %d", slice->slice_deblocking_filter_disabled_flag);
        if (pps->pps_loop_filter_across_slices_enabled_flag &&
                (slice->slice_sao_luma_flag || slice->slice_sao_chroma_flag ||
                !slice->slice_deblocking_filter_disabled_flag)) {
            slice->slice_loop_filter_across_slices_enabled_flag = READ_BIT(v);
        } else {
            slice->slice_loop_filter_across_slices_enabled_flag = pps->pps_loop_filter_across_slices_enabled_flag;
        }
        // if (cp_in_slice_segment_header_flag[ViewIdx]) {
        //     for (int m = 0; m < num_cp[ViewIdx][m]; m++) {
        //         j = cp_ref_voi[ViewIdx][m];
        //         cp_scale[j] = GOL_SE(v);
        //         cp_off[j] = GOL_SE(v);
        //         cp_inv_scale_plus_scale[j] = GOL_SE(v);
        //         cp_inv_off_plus_off[j] = GOL_SE(v);
        //     }
        // }
    }

    if (pps->tiles_enabled_flag || pps->entropy_coding_sync_enabled_flag) {
        slice->num_entry_point_offsets = GOL_UE(v);
        VDBG(hevc, "num_entry_point_offsets %d",
             slice->num_entry_point_offsets);
        if (slice->num_entry_point_offsets > 0) {
            uint32_t offset_len_minus1 = GOL_UE(v);
            VDBG(hevc, "offset_len_minus1 %d", offset_len_minus1);
            slice->entry_point_offset = calloc(slice->num_entry_point_offsets, sizeof(uint32_t));
            for (uint32_t i = 0; i < slice->num_entry_point_offsets; i++) {
                // see 7-55, 7-56, here entry_point_offset is firstByte for i > 0
                slice->entry_point_offset[i] = READ_BITS(v, offset_len_minus1 + 1) + 1;
                if (i > 0) {
                    slice->entry_point_offset[i] +=
                        slice->entry_point_offset[i - 1];
                }
                VDBG(hevc, "entry_point_offset %d",
                     slice->entry_point_offset[i]);
            }
        }
    } else {
        slice->num_entry_point_offsets = 0;
    }
    VDBG(hevc, "slice_segment_header_extension_present_flag %d", pps->slice_segment_header_extension_present_flag);
    if (pps->slice_segment_header_extension_present_flag) {
        slice->slice_segment_header_extension_length = GOL_UE(v);
        uint64_t cur_pos = (v->ptr - v->start) * 8 + 7 - v->offset;
        uint8_t poc_reset_idc = 0;
        if (pps->pps_multilayer_ext &&
            pps->pps_multilayer_ext->poc_reset_info_present_flag) {
            poc_reset_idc = READ_BITS(v, 2);
        }
        if (poc_reset_idc != 0) {
            slice->poc_reset_period_id = READ_BITS(v, 6);
        }
        if( poc_reset_idc == 3 ) {
            slice->full_poc_reset_flag = READ_BIT(v);
            slice->poc_lsb_val = READ_BITS(v, sps->log2_max_pic_order_cnt_lsb_minus4 + 4);
        }
        //see (F-1)
        bool CraOrBlaPicFlag = (headr->nal_unit_type == BLA_W_LP || headr->nal_unit_type == BLA_N_LP ||
                headr->nal_unit_type == BLA_W_RADL || headr->nal_unit_type == CRA_NUT);
        /* without a vps extension vps_poc_lsb_aligned_flag is inferred
         * to be 0 (F.7.4.3.1.1) */
        int poc_lsb_aligned = vps->vps_ext ? vps->vps_ext->vps_poc_lsb_aligned_flag : 0;
        //see (F-55)
        bool PocMsbValRequiredFlag = CraOrBlaPicFlag &&
            (!poc_lsb_aligned ||
            (poc_lsb_aligned && vps->NumDirectRefLayers[headr->nuh_layer_id] == 0));
        uint8_t poc_msb_cycle_val_present_flag = 0;
        if (!PocMsbValRequiredFlag && poc_lsb_aligned) {
            poc_msb_cycle_val_present_flag = READ_BIT(v);
        }
        if (poc_msb_cycle_val_present_flag) {
            slice->poc_msb_cycle_val = GOL_UE(v);
        }
        while (more_data_in_slice_segment_header_extension(cur_pos, v, slice)) {
            // slice_segment_header_extension_data_bit = READ_BIT(v);
            SKIP_BITS(v, 1);
        }
    }
    hevc_byte_alignment(v);

    return slice;
}
#ifdef ENABLE_3D
static void parse_intra_mode_ext(cabac_dec *d,
                                 struct hevc_slice *hslice, struct cu *cu,
                                 struct hevc_param_set *hps, int x0, int y0,
                                 int log2PbSize) {
    struct intra_mode_ext *ext = &cu->intra_ext[x0][y0];
    struct vps *vps = hps->vps;
    struct sps *sps = hps->sps;
    struct hevc_nalu_header *h = hslice->nalu;
    struct slice_segment_header *slice = hslice->slice;

    if (log2PbSize < 6) {
        ext->no_dim_flag = CABAC(d, CTX_TYPE_3D_NO_DIM_FLAG);
    } else {
        //see I.7.4.9.5.1, when not present, should be 1
        ext->no_dim_flag = 1;
    }
    //see I.6.6 derivation process for a wedgelet partition pattern table
    //TODO
    //see I.7.4.7.1
    int DepthFlag = vps->DepthLayerFlag[h->nuh_layer_id];
    //see I-25
    int IntraContourEnabledFlag = sps->sps_3d_ext[DepthFlag].intra_contour_enabled_flag && slice->in_comp_pred_flag;
    //see I-26
    int IntraDcOnlyWedgeEnabledFlag = sps->sps_3d_ext[DepthFlag].intra_dc_only_wedge_enabled_flag;
    if (!ext->no_dim_flag && IntraDcOnlyWedgeEnabledFlag && IntraContourEnabledFlag) {
        ext->depth_intra_mode_idx_flag =
            CABAC(d, CTX_TYPE_3D_DEPTH_INTRA_MODE_IDX_FLAG);
    }
    if (!ext->no_dim_flag && !ext->depth_intra_mode_idx_flag) {
        ext->wedge_full_tab_idx = CABAC_FL(d, 1);
    }
}
static void parse_cu_extension(cabac_dec *d, struct hevc_slice *hslice,
                               struct cu *cu, struct hevc_param_set *hps,
                               int x0, int y0, int log2CbSize,
                               int NumPicTotalCurr) {
    struct slice_segment_header *slice = hslice->slice;
    struct hevc_nalu_header *headr = hslice->nalu;
    struct vps *vps = hps->vps;
    struct sps *sps = hps->sps;
    // struct pps *pps = hps->pps;

    struct cu_extension *ext = &cu->ext[x0][y0];

    //see I.7.4.7.1
    int DepthFlag = vps->DepthLayerFlag[headr->nuh_layer_id];
    int ViewIdx = vps->ViewOrderIdx[headr->nuh_layer_id];
    //see (I-23)
    int DbbpEnabledFlag = sps->sps_3d_ext[DepthFlag].dbbp_enabled_flag && slice->in_comp_pred_flag;

    int picx = 0;
    int PicOrderCntVal = PicOrderCnt(hslice, sps, picx, (headr->nal_unit_type >= BLA_W_LP && headr->nal_unit_type <= RSV_IRAP_VCL23));
    
    //see I-29
    int InterDcOnlyEnabledFlag = sps->sps_3d_ext[DepthFlag].inter_dc_only_enabled_flag;
    //see I-21
    int IvResPredEnabledFlag = vps->NumRefListLayers[headr->nuh_layer_id] > 0 && sps->sps_3d_ext[DepthFlag].iv_res_pred_enabled_flag;
    //see 
    int IntraDcOnlyWedgeEnabledFlag = sps->sps_3d_ext[DepthFlag].intra_dc_only_wedge_enabled_flag;

    int DispAvailFlag = 1;//TODO

   
    if (cu->skip_intra_flag[x0][y0]) {
        ext->skip_intra_mode_idx = CABAC(d, CTX_TYPE_3D_SKIP_INTRA_MODE_IDX);
    } else {
        if (!(cu->CuPredMode == MODE_SKIP)) {
            if (DbbpEnabledFlag && DispAvailFlag && log2CbSize > 3 &&
                (cu->PartMode == PART_2NxN || cu->PartMode == PART_Nx2N)) {
                ext->dbbp_flag = CABAC(d, CTX_TYPE_3D_DBBP_FLAG);
            }
            if ((cu->CuPredMode == MODE_INTRA ? IntraDcOnlyWedgeEnabledFlag :
                InterDcOnlyEnabledFlag) && cu->PartMode == PART_2Nx2N) {
                ext->dc_only_flag = CABAC(d, CTX_TYPE_3D_DC_ONLY_FLAG);
            }
        }
         /* see (I-48)(I-49) */
        if (cu->CuPredMode != MODE_INTRA) {
            struct rps *rps = hslice->rps;
            int icCuEnableFlag;
            if (cu->pu[x0][y0].merge_flag == 1) {
                icCuEnableFlag = ((cu->pu[x0][y0].merge_idx != 0) || !slice->slice_ic_disabled_merge_zero_idx_flag);
            } else {
                int refViewIdxL0 = ViewIdxfromvps(rps->RefPicList0[cu->pu[x0][y0].ref_idx_l0]);
                int refViewIdxL1 = ViewIdxfromvps(rps->RefPicList1[cu->pu[x0][y0].ref_idx_l1]);
                icCuEnableFlag = (cu->pu[x0][y0].inter_pred_idc != PRED_L0 && refViewIdxL1 != ViewIdx) ||
                    (cu->pu[x0][y0].inter_pred_idc != PRED_L1 && refViewIdxL0 != ViewIdx);
            }
            if (cu->PartMode == PART_2Nx2N) {
                if (IvResPredEnabledFlag && rps->RpRefPicAvailFlag ) {
                    ext->iv_res_pred_weight_idx =
                        CABAC(d, CTX_TYPE_3D_IV_RES_PRED_WEIGHT_IDX);
                }
                if (slice->slice_ic_enabled_flag && icCuEnableFlag &&
                    ext->iv_res_pred_weight_idx == 0) {
                    ext->illu_comp_flag = CABAC(d, CTX_TYPE_3D_ILLU_COMP_FLAG);
                }
            }
        }
    }
}
/* I.7.3.8.5.3 */
static void
parse_depth_dcs(cabac_dec *d, struct cu *cu, int x0, int y0, int log2CbSize)
{
    int nCbS = (1 <<log2CbSize);
    int pbOffset = (cu->PartMode == PART_NxN && cu->CuPredMode ==MODE_INTRA) ? (nCbS /2) : nCbS;
    
    int DcOnlyFlag = cu->ext[x0][y0].dc_only_flag;
    int DimFlag = !cu->intra_ext[x0][y0].no_dim_flag;

    for (int j = 0; j < nCbS; j = j+ pbOffset) {
        for (int k = 0; k < nCbS; k = k + pbOffset) {
            if (DimFlag || DcOnlyFlag) {
                if (cu->CuPredMode == MODE_INTRA && DcOnlyFlag) {
                    cu->ext[x0 + k][y0 + j].depth_dc_present_flag =
                        CABAC(d, CTX_TYPE_3D_DEPTH_DC_PRESENT_FLAG);
                }
                int dcNumSeg = DimFlag ? 2: 1;
                if ( cu->ext[x0+k][y0+j].depth_dc_present_flag) {
                    for (int i = 0; i < dcNumSeg; i++ ) {
                        cu->ext[x0 + k][y0 + j].depth_dc_abs[i] =
                            CABAC(d, CTX_TYPE_3D_DEPTH_DC_ABS);
                        if ((cu->ext[x0+k][y0+j].depth_dc_abs[i] - dcNumSeg + 2) > 0) {
                           cu->ext[x0+k][y0+j]. depth_dc_sign_flag[i] = CABAC_BP(d);
                        }
                    }
                }
            }
        }
    }
}
#endif

static void set_ctu(struct sps *sps, struct picture *p, int rx, int ry, struct ctu *ctu) {
    p->ctus[rx + ry * sps->PicWidthInCtbsY]= ctu;
}

struct ctu *hevc_get_ctu(struct sps *sps,
                                  struct picture *p, int rx, int ry) {
    struct ctu *ctu = p->ctus[rx + ry * sps->PicWidthInCtbsY];
    return ctu;
}
//see 7.3.8.3 sample adaptive offset
static struct sao *parse_sao(cabac_dec *d, struct sps *sps, struct pps *pps,
                             struct slice_segment_header *slice, struct picture *p,
                             uint32_t rx, uint32_t ry, int *CtbAddrRsToTs,
                             int CtbAddrInTs, int CtbAddrInRs,
                             int SliceAddrRs, int *TileId) {
    struct sao * sao = calloc(1, sizeof(*sao));

    uint8_t sao_merge_left_flag = 0;
    uint8_t sao_merge_up_flag = 0;
    uint8_t sao_offset_abs[3][4];
    uint8_t sao_offset_sign[3][4];
    VDBG(hevc, "parsing sao (%d, %d):", rx, ry);
    if (rx > 0 ) {
        bool leftCtbInSliceSeg = (CtbAddrInRs > SliceAddrRs);
        bool leftCtbInTile = (TileId[CtbAddrInTs] == TileId[CtbAddrRsToTs[CtbAddrInRs - 1]]);
        if (leftCtbInSliceSeg && leftCtbInTile) {
            sao_merge_left_flag = CABAC(d, CTX_TYPE_SAO_MERGE);
            VDBG(hevc, "sao_merge_left_flag %d", sao_merge_up_flag);
        }
    }
    if (ry > 0 && !sao_merge_left_flag) {
        bool upCtbInSliceSeg = ((CtbAddrInRs - sps->PicWidthInCtbsY) >= SliceAddrRs);
        bool upCtbInTile = (TileId[CtbAddrInTs] ==
                TileId[CtbAddrRsToTs[CtbAddrInRs - sps->PicWidthInCtbsY]]);
        if (upCtbInSliceSeg && upCtbInTile) {
            sao_merge_up_flag = CABAC(d, CTX_TYPE_SAO_MERGE);
            VDBG(hevc, "sao_merge_up_flag %d", sao_merge_up_flag);
        }
    }
    if (!sao_merge_up_flag && !sao_merge_left_flag) {
        for (int cIdx = 0; cIdx < (sps->ChromaArrayType != 0 ? 3 : 1 ); cIdx++) {
            if ((slice->slice_sao_luma_flag && cIdx == 0) ||
                (slice->slice_sao_chroma_flag && cIdx > 0)) {
                if (cIdx == 0 || cIdx == 1) {
                    sao->SaoTypeIdx[cIdx] = CABAC_TR(d, CTX_TYPE_SAO_TYPE_INDEX, 2, 0, NULL);
                    if (cIdx == 1) {
                        sao->SaoTypeIdx[2] = sao->SaoTypeIdx[1];
                    }
                }
                VDBG(hevc, "cIdx %d, SaoTypeIdx %d", cIdx, sao->SaoTypeIdx[cIdx]);
                if (sao->SaoTypeIdx[cIdx] != 0 ) {
                    for (int i = 0; i < 4; i++) {
                        int bitdepth = ((i == 0) ? (sps->BitDepthY) : (sps->BitDepthC));
                        int cMax = (1 << (MIN(bitdepth, 10) - 5)) - 1;
                        sao_offset_abs[cIdx][i] = CABAC_TR(d, CTX_TYPE_ALL_BYPASS, cMax, 0, NULL);
                        VDBG(hevc, "cMax %d, sao_offset_abs[%d][%d][%d][%d] %d", cMax,
                             cIdx, rx, ry, i, sao_offset_abs[cIdx][i]);
                    }
                    if (sao->SaoTypeIdx[cIdx] == 1) {
                        for (int i = 0; i < 4; i++ ) {
                            if (sao_offset_abs[cIdx][i] != 0) {
                                sao_offset_sign[cIdx][i] = CABAC_BP(d);
                            } else {
                                // not present but could not be other branch
                                sao_offset_sign[cIdx][i] = 0;
                            }
                            VDBG(hevc, "sao_offset_sign %d", sao_offset_sign[cIdx][i]);
                        }
                        sao->sao_band_position[cIdx] = CABAC_FL(d, (1<<5)-1);
                        VDBG(hevc, "sao_band_position %d", sao->sao_band_position[cIdx]);
                    } else { // sao->SaoTypeIdx[cIdx] == 2
                        if (cIdx == 0 || cIdx == 1) {
                            sao->SaoEoClass[cIdx] = CABAC_FL(d, (1 << 2) - 1);
                            if (cIdx == 1) {
                                sao->SaoEoClass[2] = sao->SaoEoClass[1];
                            }
                        }
                        VDBG(hevc, "sao_eo_class_luma %d, sao_eo_class_chroma %d",
                             sao->SaoEoClass[0], sao->SaoEoClass[1]);
                        for (int i = 0; i < 4; i++ ) {
                            if (i == 0|| i == 1) {
                                sao_offset_sign[cIdx][i] = 0;
                            } {
                                sao_offset_sign[cIdx][i] = 1;
                            }
                        }
                        sao->sao_band_position[cIdx] = 0;
                    }
                    int log2OffsetScale = (cIdx == 0) ? pps->pps_range_ext.log2_sao_offset_scale_luma : pps->pps_range_ext.log2_sao_offset_scale_chroma;
                    //see 7-72
                    sao->saoOffsetVal[cIdx][0] = 0;
                    for (int i = 0; i < 4; i ++) {
                        sao->saoOffsetVal[cIdx][i+1] = (1 - 2 * sao_offset_sign[cIdx][i]) * (sao_offset_abs[cIdx][i] << log2OffsetScale);
                    }
                }
            }
        }
    }

    // when elements not present
    if (sao_merge_left_flag) {
        struct ctu *left = hevc_get_ctu(sps, p, rx - 1, ry);
        memcpy(sao, left->sao, sizeof(struct sao));
    } else if (sao_merge_up_flag) {
        struct ctu *up = hevc_get_ctu(sps, p, rx, ry-1);
        memcpy(sao, up->sao, sizeof(struct sao));
    }

    return sao;
}

//see table 9-48
int qp_delta_abs_ctxInc_from_binIdx(int ctx_idx, int binIdx) {
    if (binIdx > 0) {
        return ctx_idx + 1;
    }
    return ctx_idx; 
}

static void parse_delta_qp(cabac_dec *d, struct slice_segment_header *slice,
                           struct pps *pps) {
    VDBG(hevc, "cu_qp_delta_enabled_flag %d, IsCuQpDeltaCoded %d",
         pps->cu_qp_delta_enabled_flag, slice->IsCuQpDeltaCoded);
    if (pps->cu_qp_delta_enabled_flag && !slice->IsCuQpDeltaCoded ) {
        slice->IsCuQpDeltaCoded = 1;
        // see 9.3.3.10
        uint32_t cu_qp_delta_abs =
            CABAC_TR(d, CTX_TYPE_DELTA_QP_CU_QP_DELTA_ABS, 5, 0,
                     qp_delta_abs_ctxInc_from_binIdx);
        if (cu_qp_delta_abs > 4) {
            cu_qp_delta_abs = cabac_dec_egk(d, 0, 32, 32) + 5;
        }
        VDBG(hevc, "cu_qp_delta_abs %d", cu_qp_delta_abs);
        uint8_t cu_qp_delta_sign_flag = 0;
        if (cu_qp_delta_abs) {
            cu_qp_delta_sign_flag =
                CABAC_BP(d);
            VDBG(hevc, "cu_qp_delta_sign_flag %d", cu_qp_delta_sign_flag);
        }
        slice->CuQpDeltaVal = cu_qp_delta_abs * (1 - 2 * cu_qp_delta_sign_flag);
    }
}

static int ctxInc_for_res_scale_sign_flag(int ctx_idx, int binIdx) { 
    return ctx_idx  + binIdx;
}
/*see 7.3.8.12 */
static void
parse_cross_comp_pred(cabac_dec *d, struct cross_comp_pred *cross, int c)
{
    VDBG(hevc,"cross_comp_pred");
    //FIXME
    int res_scale_sign_flag = 0;
    int log2_res_scale_abs_plus1 = CABAC_TR(d,
        CTX_TYPE_CROSS_COMP_LOG2_RES_SCALE_ABS+4*c,
        4, 0,
        ctxInc_for_res_scale_sign_flag);
    if (log2_res_scale_abs_plus1 != 0) {
        res_scale_sign_flag =
            CABAC(d, CTX_TYPE_CROSS_COMP_RES_SCALE_SIGN);
    }
    if (log2_res_scale_abs_plus1 == 0) {
        cross->ResScaleVal[c+1] = 0;
    } else {
        cross->ResScaleVal[c + 1] =
            (1 << (log2_res_scale_abs_plus1 - 1)) *
            (1 - 2 * res_scale_sign_flag);
    }

}

/* 6.4.1 */
bool
hevc_process_zscan_order_block_availablity(struct slice_segment_header *slice,
                                      struct hevc_param_set *hps, int xCurr,
                                      int yCurr, int xNbY, int yNbY) 
{
    struct pps *pps = hps->pps[slice->slice_pic_parameter_set_id];
    struct sps *sps = hps->sps[pps->pps_seq_parameter_set_id];
    // struct vps *vps = hps->vps[sps->sps_video_parameter_set_id];

    bool availableN;
    int minBlockAddrN;
    /* (6-1) */
    int minBlockAddrCurr = pps->MinTbAddrZs[xCurr >> sps->MinTbLog2SizeY]
                                           [yCurr >> sps->MinTbLog2SizeY];
    if (xNbY < 0 || yNbY < 0 || xNbY >= (int)sps->pic_width_in_luma_samples ||
        yNbY >= (int)sps->pic_height_in_luma_samples) {
        minBlockAddrN = -1;
    } else {
        /* xNbY and yNbY are inside the picture boundaries */
        /* (6-2) */
        minBlockAddrN = pps->MinTbAddrZs[xNbY >> sps->MinTbLog2SizeY]
                                        [yNbY >> sps->MinTbLog2SizeY];
    }
    if (minBlockAddrN < 0 || minBlockAddrN > minBlockAddrCurr) {
        return false;
    }
    int addrRsCurr = (xCurr >> sps->CtbLog2SizeY) + (yCurr >> sps->CtbLog2SizeY) * sps->PicWidthInCtbsY;
    int addrRsN = (xNbY >> sps->CtbLog2SizeY) + (yNbY >> sps->CtbLog2SizeY) * sps->PicWidthInCtbsY;
    // FIXME for more then one slice, should compare SliceAddrRs
    //  if (addrRsCurr != addrRsN) {
    //      return false
    //  }

    if (pps->TileId[pps->CtbAddrRsToTs[addrRsCurr]] !=
            pps->TileId[pps->CtbAddrRsToTs[addrRsN]]) {
        availableN = false;
    } else {
        availableN = true;
    }
    return availableN;
}

uint8_t hevc_get_split_transform_flag(struct sps *sps, struct picture *p,
                                        int xTb, int yTb, int trafoDepth) {
    int PicWidthInTbsY = sps->PicWidthInCtbsY
                         << (sps->CtbLog2SizeY - sps->MinTbLog2SizeY);
    // int PicHeightInTbsY = sps->PicHeightInCtbsY
    //                       << (sps->CtbLog2SizeY - sps->MinTbLog2SizeY);

    return p->split_transform_flag[(xTb >> sps->MinTbLog2SizeY) +
                                   (yTb >> sps->MinTbLog2SizeY) *
                                       PicWidthInTbsY] &
           (1 << trafoDepth);
}

static void set_split_transform_flag(struct sps *sps, struct picture *p,
                                     int xTb, int yTb, int trafoDepth,
                                     int split_transform_flag) {
    int PicWidthInTbsY = sps->PicWidthInCtbsY
                         << (sps->CtbLog2SizeY - sps->MinTbLog2SizeY);
    // int PicHeightInTbsY = sps->PicHeightInCtbsY
    //                       << (sps->CtbLog2SizeY - sps->MinTbLog2SizeY);
    p->split_transform_flag[(xTb >> sps->MinTbLog2SizeY) +
                            (yTb >> sps->MinTbLog2SizeY) * PicWidthInTbsY] |=
        (split_transform_flag << trafoDepth);
}

static inline struct cu_info *get_cu_info(struct sps *sps,
                                          struct picture *p, int x, int y) {
    return &p->info[(x >> sps->MinCbLog2SizeY) +
                    (y >> sps->MinCbLog2SizeY) * sps->PicWidthInMinCbsY];
}

#define set_cu_info(sps, p, x0, y0, log2CbSize, name, value) \
{ \
    int CbSize = 1 << (log2CbSize - sps->MinCbLog2SizeY); \
    int CuIdx = (x0 >> sps->MinCbLog2SizeY) + \
                (y0 >> sps->MinCbLog2SizeY) * sps->PicWidthInMinCbsY; \
    for (int y = 0; y < CbSize; y++) { \
        for (int x = 0; x < CbSize; x++) { \
            p->info[CuIdx + x + y * sps->PicWidthInMinCbsY].name = value; \
        } \
    } \
}

uint8_t hevc_get_CuPredMode(struct sps *sps,
                              struct picture *p, int x, int y) {
    return get_cu_info(sps, p, x, y)->CuPredMode;
}

static void set_CuPredMode(struct sps *sps, struct picture *p, int x0, int y0,
                           int log2CbSize, int CuPredMode) {
    set_cu_info(sps, p, x0, y0, log2CbSize, CuPredMode, CuPredMode);
}
uint8_t hevc_get_pcm_flag(struct sps *sps, struct picture *p, int x, int y) {
    return get_cu_info(sps, p, x, y)->pcm_flag;
}

static void set_pcm_flag(struct sps *sps, struct picture *p, int x0, int y0,
                         int log2CbSize, int pcm_flag) {
    set_cu_info(sps, p, x0, y0, log2CbSize, pcm_flag, pcm_flag);
}

static uint8_t get_ctDepth(struct sps *sps, struct picture *p, int x, int y) {
    return get_cu_info(sps, p, x, y)->ctDepth;
}

static void set_ctDepth(struct sps *sps, struct picture *p, int x0, int y0,
                        int log2CbSize, int ctDepth) {
    set_cu_info(sps, p, x0, y0, log2CbSize, ctDepth, ctDepth);
}
uint8_t hevc_get_cu_transquant_bypass_flag(struct sps *sps,
                                             struct picture *p, int x, int y) {
    return get_cu_info(sps, p, x, y)->cu_transquant_bypass_flag;
}

static void set_cu_transquant_bypass_flag(struct sps *sps, struct picture *p,
                                          int x0, int y0, int log2CbSize,
                                          int cu_transquant_bypass_flag) {
    set_cu_info(sps, p, x0, y0, log2CbSize, cu_transquant_bypass_flag,
                cu_transquant_bypass_flag);
}

int8_t hevc_get_qpy(struct sps *sps, struct picture *p, int x, int y) {
    return get_cu_info(sps, p, x, y)->qpy;
}

void hevc_set_qpy(struct sps *sps, struct picture *p, int x0, int y0,
                    int log2CbSize, int qpy) {
    set_cu_info(sps, p, x0, y0, log2CbSize, qpy, qpy);
}

uint8_t hevc_get_IntraPredModeY(struct sps *sps, struct picture *p, int x,
                                  int y) {
    int Log2MinPUSize = sps->MinCbLog2SizeY - 1;
    int PicWidthInMinPUs = sps->PicWidthInCtbsY << (sps->CtbLog2SizeY - Log2MinPUSize);
    return p->IntraPredModeY[(x >> Log2MinPUSize) + (y >> Log2MinPUSize) * PicWidthInMinPUs];
}

static void set_IntraPredModeY(struct sps *sps, int log2PbSize,
                               struct picture *p, int x0, int y0,
                               int IntraPredModeY) {
    int Log2MinPUSize = sps->MinCbLog2SizeY - 1;
    int PbSize = 1 << (log2PbSize - Log2MinPUSize);
    int PicWidthInMinPUs = sps->PicWidthInCtbsY << (sps->CtbLog2SizeY - Log2MinPUSize);
    int PuIdx = (x0 >> Log2MinPUSize) + (y0 >> Log2MinPUSize) * PicWidthInMinPUs;
    for (int y = 0; y < PbSize; y++) {
        for (int x = 0; x < PbSize; x++) {
            p->IntraPredModeY[PuIdx + x + y * PicWidthInMinPUs] = IntraPredModeY;
        }
    }
}

uint8_t hevc_get_IntraPredModeC(struct sps *sps, struct picture *p, int x,
                                  int y) {
    int Log2MinPUSize = sps->MinCbLog2SizeY - 1;
    int PicWidthInMinPUs = sps->PicWidthInCtbsY << (sps->CtbLog2SizeY - Log2MinPUSize);
    uint8_t v = p->IntraPredModeC[(x >> Log2MinPUSize) + (y >> Log2MinPUSize) * PicWidthInMinPUs];
    return v & 0x3F;
}

static void set_IntraPredModeC(struct sps *sps, int log2PbSize,
                               struct picture *p, int x0, int y0,
                               int IntraPredModeC,
                               bool intra_chroma_pred_mode4) {
    uint8_t v = IntraPredModeC;
    if (intra_chroma_pred_mode4) {
        v |= 0x80;
    }
    int Log2MinPUSize = sps->MinCbLog2SizeY - 1;
    int PbSize = 1 << (log2PbSize - Log2MinPUSize);
    int PicWidthInMinPUs = sps->PicWidthInCtbsY << (sps->CtbLog2SizeY - Log2MinPUSize);
    int PuIdx = (x0 >> Log2MinPUSize) + (y0 >> Log2MinPUSize) * PicWidthInMinPUs;
    for (int y =0; y < PbSize; y++) {
        for(int x = 0; x < PbSize; x++) {
            p->IntraPredModeC[PuIdx + x + y * PicWidthInMinPUs] = v;
        }
    }
}

static bool get_intra_chroma_pred_mode4(struct sps *sps, struct picture *p,
                                        int x, int y) {
    int Log2MinPUSize = sps->MinCbLog2SizeY - 1;
    int PicWidthInMinPUs = sps->PicWidthInCtbsY << (sps->CtbLog2SizeY - Log2MinPUSize);
    uint8_t v = p->IntraPredModeC[(x >> Log2MinPUSize) + (y >> Log2MinPUSize) * PicWidthInMinPUs];

    return  (v & 0x80) ? true: false;
}

/* 6.4.2 */
/*
 * @param:
 * @return: the availability of the neighbouring prediction block covering the
 * location (xNbY, yNbY)
 */
static bool UNUSED process_predication_block_availablity(
    struct slice_segment_header *slice, struct picture *p, struct hevc_param_set *hps,
    int xCb, int yCb, int nCbS, int xPb, int yPb, int nPbW,
    int nPbH, int partIdx, int xNbY, int yNbY) {

    struct pps *pps = hps->pps[slice->slice_pic_parameter_set_id];
    struct sps *sps = hps->sps[pps->pps_seq_parameter_set_id];

    bool availableN;
    bool sameCb;
    if (xCb <= xNbY && yCb <= yNbY && (xCb + nCbS) > xNbY &&
        (yCb + nCbS) > yNbY) {
        sameCb = true;
    } else {
        sameCb = false;
    }

    if (sameCb == false) {
        availableN = hevc_process_zscan_order_block_availablity(slice, hps, xPb, yPb,
                                                           xNbY, yNbY);
    } else if ((nPbW << 1) == nCbS && (nPbH << 1) == nCbS && partIdx == 1 &&
               (yCb + nPbH) <= yNbY && (xCb + nPbW) > xNbY) {
        availableN = false;
    } else {
        availableN = true;
    }
    if (availableN && hevc_get_CuPredMode(sps, p, xNbY, yNbY) == MODE_INTRA) {
        availableN = false;
    }

    return availableN;
}

//9.3.2.3 initialization process for palette predictor entries
static void UNUSED
init_palette_predictor_entries(struct slice_segment_header *slice, struct pps *pps, struct sps *sps) {
    int numComps = (sps->ChromaArrayType == 0) ? 1 : 3; //9-8
    if (pps->pps_scc_ext.pps_palette_predictor_initializers_present_flag) {
        slice->ppe.PredictorPaletteSize = pps->pps_scc_ext.pps_num_palette_predictor_initializers;
        //see (9-9)
        for (int comp = 0; comp < numComps; comp++) {
            for (int i = 0; i < slice->ppe.PredictorPaletteSize; i++ ) 
            slice->ppe.PredictorPaletteEntries[comp][i] = pps->pps_scc_ext.pps_palette_predictor_initializer[comp][i];
        }
    } else if (sps->sps_scc_ext.sps_palette_predictor_initializers_present_flag) {
        slice->ppe.PredictorPaletteSize = sps->sps_scc_ext.sps_num_palette_predictor_initializers_minus1 + 1;
        //see (9-9)
        for (int comp = 0; comp < numComps; comp++) {
            for (int i = 0; i < slice->ppe.PredictorPaletteSize; i++ ) 
            slice->ppe.PredictorPaletteEntries[comp][i] = sps->sps_scc_ext.sps_palette_predictor_initializer[comp][i];
        }
    } else {
        slice->ppe.PredictorPaletteSize = 0;
    }
}


static void
parse_chroma_qp_offset(cabac_dec *d, struct slice_segment_header *slice,
                    struct pps *pps, struct cu *cu, struct chroma_qp_offset *qpoff)
{
    VDBG(hevc,
         "cu_chroma_qp_offset_enabled_flag %d, "
         "IsCuChromaQpOffsetCoded %d",
         slice->cu_chroma_qp_offset_enabled_flag,
         slice->IsCuChromaQpOffsetCoded);
    if (slice->cu_chroma_qp_offset_enabled_flag && !slice->IsCuChromaQpOffsetCoded) {
        qpoff->cu_chroma_qp_offset_flag =
            CABAC(d, CTX_TYPE_CHROMA_QP_OFFSET_CU_CHROME_QP_OFFSET_FLAG);
        slice->IsCuChromaQpOffsetCoded = 1;
        if (qpoff->cu_chroma_qp_offset_flag && pps->pps_range_ext.chroma_qp_offset_list_len_minus1 > 0) {
            qpoff->cu_chroma_qp_offset_idx =
                CABAC(d, CTX_TYPE_CHROMA_QP_OFFSET_CU_CHROME_QP_OFFSET_IDX);
            VDBG(hevc, "cu_chroma_qp_offset_idx %d",
                 qpoff->cu_chroma_qp_offset_idx);
            /* the offset lists have 6 entries whatever the pps claims */
            if (qpoff->cu_chroma_qp_offset_idx > 5) {
                qpoff->cu_chroma_qp_offset_idx = 5;
            }
        } else {
            qpoff->cu_chroma_qp_offset_idx = 0;
        }
        if (qpoff->cu_chroma_qp_offset_flag) {
            //see (7-87)
            cu->CuQpOffsetCb = pps->pps_range_ext.cb_qp_offset_list[qpoff->cu_chroma_qp_offset_idx];
            //see (7-88)
            cu->CuQpOffsetCr = pps->pps_range_ext.cr_qp_offset_list[qpoff->cu_chroma_qp_offset_idx];
        } else {
            cu->CuQpOffsetCb = 0;
            cu->CuQpOffsetCr = 0;
        }
    }
}

//also see 7.3.8.13 Palette syntax
static void parse_palette_coding(cabac_dec *d, struct palette_coding *pc,
                                 struct cu *cu,
                                 struct slice_segment_header *slice,
                                 struct pps *pps, struct sps *sps, int x0,
                                 int y0, int nCbS) {
    int numComps = (sps->ChromaArrayType == 0) ? 1 : 3;
    VDBG(hevc, "parse_palette_coding");

    int palettePredictionFinished = 0;
    int NumPredictedPaletteEntries = 0;
    int PredictorPaletteSize = slice->ppe.PredictorPaletteSize;

    for (int predictorEntryIdx = 0; predictorEntryIdx < PredictorPaletteSize &&
        !palettePredictionFinished && NumPredictedPaletteEntries < (int)sps->sps_scc_ext.palette_max_size;
        predictorEntryIdx++) {
        int palette_predictor_run = CABAC_BP(d);
        if (palette_predictor_run != 1) {
            if (palette_predictor_run > 1) {
                predictorEntryIdx += palette_predictor_run - 1;
            }
            pc->PalettePredictorEntryReuseFlags[predictorEntryIdx] = 1;
            NumPredictedPaletteEntries ++;
        } else {
            palettePredictionFinished = 1;
        }
    }
    if (NumPredictedPaletteEntries < (int)sps->sps_scc_ext.palette_max_size) {
        pc->num_signalled_palette_entries = CABAC_BP(d);
    }

    int CurrentPaletteEntries[3][128];
    int newPredictorPaletteEntries[3][128];
    //7-35
    slice->ppe.PaletteMaxPredictorSize =
        sps->sps_scc_ext.palette_max_size +
        sps->sps_scc_ext.delta_palette_max_predictor_size;

    //see (7-81) // between 0 , palette_max_size
    int CurrentPaletteSize = NumPredictedPaletteEntries + pc->num_signalled_palette_entries;
    //see 7-82 
    for (int i = 0; i < PredictorPaletteSize; i++ ) {
        if (pc->PalettePredictorEntryReuseFlags[i]) {
            for (int cIdx = 0; cIdx < numComps; cIdx++) {
                CurrentPaletteEntries[cIdx][NumPredictedPaletteEntries] = slice->ppe.PredictorPaletteEntries[cIdx][i];
                NumPredictedPaletteEntries++;
            }
        }
    }

    for (int cIdx = 0; cIdx < numComps; cIdx++ ) {
        for(uint32_t i = 0; i < pc->num_signalled_palette_entries; i++ ) {
            pc->new_palette_entries[cIdx][i] = CABAC_BP(d);
            CurrentPaletteEntries[cIdx][NumPredictedPaletteEntries + i] = pc->new_palette_entries[cIdx][i];
        }
    }

    //see 8-79
    for (int i = 0; i < CurrentPaletteSize; i++) {
        for (int cIdx = 0; cIdx < numComps; cIdx++) {
            newPredictorPaletteEntries[cIdx][i] = CurrentPaletteEntries[cIdx][i];
        }
    }
    int newPredictorPaletteSize = CurrentPaletteSize;

    for (int i = 0; i < PredictorPaletteSize && newPredictorPaletteSize < slice->ppe.PaletteMaxPredictorSize; i++) {
        if (!pc->PalettePredictorEntryReuseFlags[i]) {
            for (int cIdx = 0; cIdx < numComps; cIdx++ ) {
                newPredictorPaletteEntries[cIdx][newPredictorPaletteSize] =
                    slice->ppe.PredictorPaletteEntries[cIdx][i];
            }
            newPredictorPaletteSize ++;
        }
    }
    for (int cIdx = 0; cIdx < numComps; cIdx++ ) {
        for (int i = 0; i < newPredictorPaletteSize; i++ ) {
            slice->ppe.PredictorPaletteEntries[cIdx][i] = newPredictorPaletteEntries[cIdx][i];
        }
    }
    slice->ppe.PredictorPaletteSize = newPredictorPaletteSize;

    if (CurrentPaletteSize != 0) {
        pc->palette_escape_val_present_flag = CABAC_BP(d);
    }

    pc->MaxPaletteIndex = CurrentPaletteSize - 1 + pc->palette_escape_val_present_flag;

    if (pc->MaxPaletteIndex > 0) {
        pc->num_palette_indices_minus1 =
            CABAC(d, CTX_TYPE_PALETTE_CODING_COPY_ABOVE_PALLETTE_INDICES);
        int adjust = 0;
        for (uint32_t i = 0; i <= pc->num_palette_indices_minus1; i++ ) {
            if (pc->MaxPaletteIndex - adjust > 0) {
                //see 9.3.3.13 binarization for palette_index_idx
                int palette_idx_idc = CABAC_TB(d, pc->MaxPaletteIndex);
                pc->PaletteIndexIdc[i] = palette_idx_idc;
            }
            adjust = 1;
        }
        pc->copy_above_indices_for_final_run_flag =
            CABAC(d, CTX_TYPE_PALETTE_CODING_COPY_ABOVE_INDICES_FOR_FINAL_RUN);
        pc->palette_transpose_flag =
            CABAC(d, CTX_TYPE_PALETTE_CODING_PALETTE_TRANSPOSE_FLAG);
    }
    if (pc->palette_escape_val_present_flag) {
        parse_delta_qp(d, slice, pps);
        if (!cu->cu_transquant_bypass_flag) {
            // struct chroma_qp_offset *qpoff = calloc(1, sizeof(*qpoff));
            struct chroma_qp_offset qpoff;
            parse_chroma_qp_offset(d, slice, pps, cu, &qpoff);
        }
    }
    int remainingNumIndices = pc->num_palette_indices_minus1 + 1;
    int PaletteScanPos = 0;
    int CurrPaletteIndex = 0;
    int runPos;
    int log2BlockSize = log2floor(nCbS);
    int xC, yC, xR, yR;
    uint8_t CopyAboveIndicesFlag[64][64] = {0};

    while (PaletteScanPos < nCbS * nCbS ) {
        xC = x0 + slice->ScanOrder[log2BlockSize][3][PaletteScanPos].x;
        yC = y0 + slice->ScanOrder[log2BlockSize][3][PaletteScanPos].y;
        int PaletteRunMinus1 = nCbS * nCbS - PaletteScanPos - 1;
        int RunToEnd UNUSED= 1;
        CopyAboveIndicesFlag[xC][yC] = 0;
        if (pc->MaxPaletteIndex > 0 && PaletteScanPos >= nCbS) {
            // PaletteScanPos >= nCbS means the previous position is in the same row
            int xcPrev =
                x0 + slice->ScanOrder[log2BlockSize][3][PaletteScanPos - 1].x;
            int ycPrev =
                y0 + slice->ScanOrder[log2BlockSize][3][PaletteScanPos - 1].y;
            if (CopyAboveIndicesFlag[xcPrev][ycPrev] == 0) {
                if (remainingNumIndices > 0 && PaletteScanPos < nCbS * nCbS - 1) {
                    uint8_t copy_above_palette_indices_flag = CABAC(
                        d, CTX_TYPE_PALETTE_CODING_COPY_ABOVE_PALLETTE_INDICES);
                    CopyAboveIndicesFlag[xC][yC] = copy_above_palette_indices_flag;
                } else {
                    if ( PaletteScanPos == nCbS * nCbS - 1 && remainingNumIndices > 0 ) {
                        CopyAboveIndicesFlag[xC][yC] = 0;
                    } else {
                        CopyAboveIndicesFlag[xC][yC] = 1;
                    }
                }
            }
        }

        uint8_t copyAboveIndices = CopyAboveIndicesFlag[xC][yC];
        //7-83
        int adjustedRefPaletteIndex = pc->MaxPaletteIndex + 1;
        int log2BlkSize = log2floor(nCbS) - 2;
        if (PaletteScanPos > 0) {
            int xcPrev =
                x0 + slice->ScanOrder[log2BlkSize][3][PaletteScanPos - 1].x;
            int ycPrev =
                y0 + slice->ScanOrder[log2BlkSize][3][PaletteScanPos - 1].y;
            if (CopyAboveIndicesFlag[xcPrev][ycPrev] == 0) {
                adjustedRefPaletteIndex = cu->PaletteIndexMap[xcPrev-x0][ycPrev-y0];
            } else {
                adjustedRefPaletteIndex = cu->PaletteIndexMap[xC-x0][yC - 1-y0];
            }
        }
        if (copyAboveIndices == 0) {
            int currNumIndices = pc->num_palette_indices_minus1 + 1 - remainingNumIndices;
            CurrPaletteIndex = pc->PaletteIndexIdc[currNumIndices];
            if (CurrPaletteIndex >= adjustedRefPaletteIndex) {
                CurrPaletteIndex++;
            }
        }
        if (pc->MaxPaletteIndex > 0) {
            if (copyAboveIndices == 0) {
                remainingNumIndices -= 1;
            }
            int palette_run_prefix, palette_run_suffix;
            if (remainingNumIndices > 0 || copyAboveIndices != pc->copy_above_indices_for_final_run_flag) {
                int PaletteMaxRunMinus1 = nCbS * nCbS - PaletteScanPos -1 -remainingNumIndices - pc->copy_above_indices_for_final_run_flag;
                RunToEnd = 0;
                if (PaletteMaxRunMinus1 > 0) {
                    palette_run_prefix =
                        CABAC(d, CTX_TYPE_PALETTE_CODING_PALETTE_RUN_PREFIX);
                    PaletteRunMinus1 = palette_run_prefix;
                    if ((palette_run_prefix > 1) && (PaletteMaxRunMinus1 !=
                        (1 << (palette_run_prefix - 1)))) {
                        palette_run_suffix = CABAC_BP(d);
                        PaletteRunMinus1 = (1 << (palette_run_prefix - 1)) +
                                           palette_run_suffix;
                    }
                } else {
                    PaletteRunMinus1 = 0;
                }
            }
        }
        runPos = 0;
        while (runPos <= PaletteRunMinus1) {
            xR = x0 + slice->ScanOrder[log2BlockSize][3][PaletteScanPos].x;
            yR = y0 + slice->ScanOrder[log2BlockSize][3][PaletteScanPos].y;
            if (copyAboveIndices == 0 ) {
                CopyAboveIndicesFlag[xR][yR] = 0;
                cu->PaletteIndexMap[xR-x0][yR-y0] = CurrPaletteIndex;
            } else {
                CopyAboveIndicesFlag[xR][yR] = 1;
                cu->PaletteIndexMap[xR-x0][yR-y0] = cu->PaletteIndexMap[xR-x0][yR - 1-y0];
            }
            runPos ++;
            PaletteScanPos ++;
        }
    }
    if (pc->palette_escape_val_present_flag) {
        for (int cIdx = 0; cIdx < numComps; cIdx++) {
            for (int sPos = 0; sPos < nCbS * nCbS; sPos++) {
                xC = x0 + slice->ScanOrder[log2BlockSize][3][sPos].x;
                yC = y0 + slice->ScanOrder[log2BlockSize][3][sPos].y;
                if ((int)cu->PaletteIndexMap[xC-x0][yC-y0] == pc->MaxPaletteIndex ) {
                    if (cIdx == 0 || (xC % 2 == 0 && yC % 2 == 0 &&
                        sps->ChromaArrayType == 1 ) || (xC % 2 == 0 &&
                        !pc->palette_transpose_flag && sps->ChromaArrayType == 2 ) ||
                        (yC % 2 == 0 && pc->palette_transpose_flag &&
                        sps->ChromaArrayType == 2 ) || sps->ChromaArrayType == 3 ) {
                        int palette_escape_val = CABAC_FL(
                            d, ((cIdx == 0) ? (sps->BitDepthY) : (sps->BitDepthC)));
                        // quantized escape-coded sample value

                        cu->PaletteEscapeVal[cIdx][xC-x0][yC-y0] = palette_escape_val;
                    }
                }
            }
        }
    }
}

//see 9.3.4.2.3
int ctxOffset, ctxShift;
static int ctx_for_last_sig_coeff_prefix(int ctx_idx, int binIdx) {
    // int ctxOffset, ctxShift;
    // if (cIdx == 0) {
    //     ctxOffset = 3 * (log2TrafoSize - 2) + ((log2TrafoSize - 1) >> 2);
    //     ctxShift = (log2TrafoSize + 1) >> 2;
    // } else {
    //     ctxOffset = 15;
    //     ctxShift = log2TrafoSize - 2;
    // }
    int ctxInc = (binIdx >>ctxShift) + ctxOffset;
    return ctx_idx + ctxInc;
}

static int ctx_for_sig_coeff_flag(struct cu *cu,
                                  struct sps *sps, int log2TrafoSize, int cIdx,
                                  int transform_skip_flag, int scanIdx, int xC, int yC,
                                  int coded_sub_block_flag[8][8]) {
    // see 9.3.4.2.5

    static const int ctxIdMap[15] = {0, 1, 4, 5, 2, 3, 4, 5,
                                     6, 6, 8, 8, 7, 7, 8};
    int sigCtx;
    if (sps->sps_range_ext.transform_skip_context_enabled_flag &&
        (transform_skip_flag == 1 ||
         cu->cu_transquant_bypass_flag == 1)) {
        sigCtx = (cIdx == 0) ? 42 : 16;
    } else if (log2TrafoSize == 2) {
        sigCtx = ctxIdMap[(yC << 2) + xC];
    } else if (xC + yC == 0) {
        sigCtx = 0;
    } else {
        int xS, yS;
        xS = xC >> 2;
        yS = yC >> 2;
        int prevCsbf = 0;
        if (xS < (1 << (log2TrafoSize - 2)) - 1) {
            prevCsbf += coded_sub_block_flag[xS+1][yS];
        }
        if (yS < (1 << (log2TrafoSize - 2)) - 1) {
            prevCsbf += (coded_sub_block_flag[xS][yS+1] << 1);
        }
        int xP = xC & 3;
        int yP = yC & 3;
        assert(prevCsbf < 4);
        if (prevCsbf == 0) {
            sigCtx = (xP + yP == 0) ? 2 : (xP + yP < 3) ? 1 : 0;
        } else if (prevCsbf == 1) {
            sigCtx = (yP == 0) ? 2 : (yP == 1) ? 1 : 0;
        } else if (prevCsbf == 2) {
            sigCtx = (xP == 0) ? 2 : (xP == 1) ? 1 : 0;
        } else {
            sigCtx = 2;
        }
        if (cIdx == 0) {
            if (xS + yS > 0) {
                sigCtx += 3;
            }
            if (log2TrafoSize == 3) {
                sigCtx += (scanIdx == 0) ? 9 : 15;
            } else {
                sigCtx += 21;
            }
        } else {
            if (log2TrafoSize == 3) {
                sigCtx += 9;
            } else {
                sigCtx += 12;
            }
        }
    }
    int sigInc = ((cIdx == 0) ? sigCtx : (27 + sigCtx));
    if (sigInc > 125) {
        //for 126, 127
        sigInc = sigInc - 126 + 42;
    }
    return sigInc;
}

static int ctx_for_coeff_abs_level_greater1(int cIdx, int scanBlockIdx,
                                            bool firstCtx, bool firstSubBlock,
                                            int coeff_abs_level_greater1_flag, int *ctxinc2) {
    // see 9.3.4.2.6
    int ctxSet, lastGreater1Ctx, lastGreater1Flag, greater1Ctx;
    static int prev_ctxSet = 0, prev_greater1Ctx = 0;
    if (firstCtx) {
        // if invoked for the first time
        if (scanBlockIdx == 0 || cIdx > 0) {
            ctxSet = 0;
        } else {
            ctxSet = 2;
        }
        if (firstSubBlock) {
            lastGreater1Ctx = 1;
        } else {
            lastGreater1Ctx = prev_greater1Ctx;
            if (lastGreater1Ctx > 0) {
                lastGreater1Flag = coeff_abs_level_greater1_flag;
                if (lastGreater1Flag == 1) {
                    lastGreater1Ctx = 0;
                } else {
                    lastGreater1Ctx += 1;
                }
            }
        }
        VDBG(hevc, "lastGreater1Ctx %d", lastGreater1Ctx);
        if (lastGreater1Ctx == 0) {
            ctxSet += 1;
        }
        greater1Ctx = 1;
    }
    else {
        ctxSet = prev_ctxSet;
        greater1Ctx = prev_greater1Ctx;
        if (greater1Ctx > 0) {
            lastGreater1Flag = coeff_abs_level_greater1_flag;
            if (lastGreater1Flag == 1) {
                greater1Ctx = 0;
            } else {
                greater1Ctx += 1;
            }
        }
    }
    int ctxInc = (ctxSet * 4) + MIN(3, greater1Ctx);
    if (cIdx > 0) {
        ctxInc += 16;
    }
    prev_ctxSet = ctxSet;
    prev_greater1Ctx = greater1Ctx;

    // see 9.3.4.2.7
    *ctxinc2 = (cIdx > 0) ? ctxSet + 4: ctxSet;

    return ctxInc;
}


//see 9.3.4.2.4
static int ctx_for_coded_sub_block_flag(int xS, int yS, int log2TrafoSize,
                                        int cIdx, int coded_sub_block_flag[8][8]) {
    int csbfCtx = 0;
    if (xS < (1<<(log2TrafoSize-2))-1) {
        csbfCtx += coded_sub_block_flag[xS + 1][yS];
    }
    if (yS < (1 << (log2TrafoSize - 2)) - 1) {
        csbfCtx += coded_sub_block_flag[xS][yS + 1];
    }
    int ctxInc = MIN(csbfCtx, 1);
    if (cIdx > 0) {
        ctxInc += 2;
    }
    return ctxInc;
}

static int StatCoeff[4] = {0};

/*see 7.3.8.11 */
static void
parse_residual_coding(cabac_dec *d, struct cu *cu,
                      struct slice_segment_header *slice,
                      struct hevc_param_set *hps, int x0, int y0,
                      int log2TrafoSize, int cIdx, struct picture *p) {

    struct pps *pps = hps->pps[slice->slice_pic_parameter_set_id];
    struct sps *sps = hps->sps[pps->pps_seq_parameter_set_id];

    struct trans_tree *tt = &cu->tt;
    int coded_sub_block_flag[8][8] = {0};
    int explicit_rdpcm_flag[4] = {0};
    int explicit_rdpcm_dir_flag[4] UNUSED = {0};


    //see 7-38
    int Log2MaxTransformSkipSize = pps->pps_range_ext.log2_max_transform_skip_block_size_minus2 + 2;
    if (pps->transform_skip_enabled_flag && !cu->cu_transquant_bypass_flag &&
        (log2TrafoSize <= Log2MaxTransformSkipSize)) {
        //see table 9-4
        int ctxInc = (cIdx == 0) ? 0 : 1;
        tt->transform_skip_flag[cIdx][x0 - tt->xT0][y0 - tt->yT0] =
            CABAC(d, CTX_TYPE_RESIDUAL_CODING_TRANSFORM_SKIP + ctxInc);
    }
    if (cu->CuPredMode == MODE_INTER &&
        sps->sps_range_ext.explicit_rdpcm_enabled_flag &&
        (tt->transform_skip_flag[cIdx][x0-tt->xT0][y0-tt->yT0] ||
         cu->cu_transquant_bypass_flag)) {
        /* inter blocks do not reach an intra-only stream */
        explicit_rdpcm_flag[cIdx] =
            CABAC(d, CTX_TYPE_RESIDUAL_CODING_EXPLICIT_RDPCM);
        if (explicit_rdpcm_flag[cIdx]) {
            explicit_rdpcm_dir_flag[cIdx] =
                CABAC(d, CTX_TYPE_RESIDUAL_CODING_EXPLICIT_RDPCM_DIR);
        }
    }

    /* see (7-74) (7-75)  (7-76) (7-77)*/
    int LastSignificantCoeffX;
    int LastSignificantCoeffY;

    //see 9.3.4.2.3
    if (cIdx == 0) {
        ctxOffset = 3 * (log2TrafoSize - 2) + ((log2TrafoSize - 1) >> 2);
        ctxShift = (log2TrafoSize + 1) >> 2;
    } else {
        ctxOffset = 15;
        ctxShift = log2TrafoSize - 2;
    }

    int last_sig_coeff_x_prefix =
        CABAC_TR(d, CTX_TYPE_RESIDUAL_CODING_LAST_SIG_COEFF_X_PREFIX,
                 (log2TrafoSize << 1) - 1, 0, ctx_for_last_sig_coeff_prefix);
    int last_sig_coeff_y_prefix =
        CABAC_TR(d, CTX_TYPE_RESIDUAL_CODING_LAST_SIG_COEFF_Y_PREFIX,
                 (log2TrafoSize << 1) - 1, 0, ctx_for_last_sig_coeff_prefix);
    if (last_sig_coeff_x_prefix > 3) {
        int last_sig_coeff_x_suffix = CABAC_FL(d,
            (1 << ((last_sig_coeff_x_prefix >> 1) - 1)) - 1);
        LastSignificantCoeffX =
            (1 << ((last_sig_coeff_x_prefix >> 1) - 1)) *
                (2 + (last_sig_coeff_x_prefix & 1)) + last_sig_coeff_x_suffix;
    } else {
        LastSignificantCoeffX = last_sig_coeff_x_prefix;
    }

    if (last_sig_coeff_y_prefix > 3) {
         int last_sig_coeff_y_suffix = CABAC_FL(d,
            (1 << ((last_sig_coeff_y_prefix >> 1) - 1)) - 1);
        LastSignificantCoeffY =
            (1 << ((last_sig_coeff_y_prefix >> 1) - 1)) *
                (2 + (last_sig_coeff_y_prefix & 1)) +
            last_sig_coeff_y_suffix;
    } else {
        LastSignificantCoeffY = last_sig_coeff_y_prefix;
    }

    int xS, xC, yS, yC;
    //see 7.4.9.11
    int predModeIntra = 0, scanIdx;
    if (cu->CuPredMode == MODE_INTRA &&
        (log2TrafoSize == 2 || (log2TrafoSize == 3 && cIdx == 0) ||
         (log2TrafoSize == 3 && CHROMA_444 == sps->ChromaArrayType))) {
        predModeIntra = (cIdx == 0) ? hevc_get_IntraPredModeY(sps, p, x0, y0)
                                    : hevc_get_IntraPredModeC(sps, p, x0, y0);

        if (predModeIntra >= 6 && predModeIntra <= 14) {
            scanIdx = 2;
        } else if (predModeIntra >= 22 && predModeIntra <= 30) {
            scanIdx = 1;
        } else {
            scanIdx = 0;
        }
    } else {
        scanIdx = 0;
    }
    /*see(7-78)*/
    if (scanIdx == 2) {
        swap(&LastSignificantCoeffX, &LastSignificantCoeffY);
    }

    // int escapeDataPresent;
    int lastScanPos = 16;
    int lastSubBlock =
        (1 << (log2TrafoSize - 2)) * (1 << (log2TrafoSize - 2)) - 1;
    do {
        if (lastScanPos == 0) {
            lastScanPos = 16;
            lastSubBlock --;
        }
        lastScanPos --;
        xS = slice->ScanOrder[log2TrafoSize - 2][scanIdx][lastSubBlock].x;
        yS = slice->ScanOrder[log2TrafoSize - 2][scanIdx][lastSubBlock].y;
        xC = ( xS << 2 ) + slice->ScanOrder[2][scanIdx][lastScanPos].x;
        yC = ( yS << 2 ) + slice->ScanOrder[2][scanIdx][lastScanPos].y;
    } while((xC != LastSignificantCoeffX ) || (yC != LastSignificantCoeffY));
    // find the lastSubBlock and lastScanPos and accordingly xC, yC

    bool firstCtxOfSubBlock = true, firstSubBlock = true;
    int prev_coeff_abs_level_greater1_flag = 0;

    for (int i = lastSubBlock; i >= 0; i--) {
        int coeff_abs_level_greater1_flag[16] = {0};
        int sig_coeff_flag[16] = {0};
        int coeff_sign_flag[16] = {0};
        int coeff_abs_level_greater2_flag[16] = {0};

        xS = slice->ScanOrder[log2TrafoSize - 2][scanIdx][i].x;
        yS = slice->ScanOrder[log2TrafoSize - 2][scanIdx][i].y;
        // int escapeDataPresent = 0;
        int inferSbDcSigCoeffFlag = 0;

        // read this code twice!! coded_sub_block_flag specify the sub-block (4X4) array at location (xS, yS)
        // of 16 transform coefficient levels. 0 means all levels are 0.
        if ((i < lastSubBlock) && (i > 0)) {
            //see 9.3.4.2.4
            int ctxInc = ctx_for_coded_sub_block_flag(
                xS, yS, log2TrafoSize, cIdx, coded_sub_block_flag);
            // rc[xS][yS].coded_sub_block_flag
            coded_sub_block_flag[xS][yS] = CABAC(
                d, CTX_TYPE_RESIDUAL_CODING_CODED_SUB_BLOCK_FLAG + ctxInc);
            inferSbDcSigCoeffFlag = 1;
        } else if ((xS == 0 && yS ==0) || ((xS == (LastSignificantCoeffX>>2)) && (yS == (LastSignificantCoeffY >>2)))) {
            // edge pos for i == 0 and lastSubBlock ?
            coded_sub_block_flag[xS][yS] = 1;
        }

        int lastCoeff;
        // int nz = 0;
        // HIGHLIGHT
        if (i == lastSubBlock) {
            lastCoeff = lastScanPos - 1;
            // did read it from spec, when sig_coeff_flag not present
            // resides outside of for-loop so should be put advance
            // rc[LastSignificantCoeffX][LastSignificantCoeffY].sig_coeff_flag = 1;
            // LastSignificantCoeffX, LastSignificantCoeffY is in the lastCoeff+1
            // so start from this last nz value
            sig_coeff_flag[lastCoeff+1]=1;
            // nz = 1;
        } else {
            lastCoeff = 15;
        }
#if 0
        VDBG(hevc, "lastCoeff %d", lastCoeff);
        for (int n = nz; n >= 0; n--) {
            xC = (xS << 2) + slice->ScanOrder[2][scanIdx][n].x;
            yC = (yS << 2) + slice->ScanOrder[2][scanIdx][n].y;
            if (xC == LastSignificantCoeffX && yC == LastSignificantCoeffY) {
                VDBG(hevc, "last n %d", n);
            }
            if (xC == x0 && yC == y0) {
                VDBG(hevc, "first pos n %d", n);
            }
        }
#endif
        // decode all coeff flag, except last one which already got
        for (int n = lastCoeff; n >= 0; n--) {
            xC = (xS << 2) + slice->ScanOrder[2][scanIdx][n].x;
            yC = (yS << 2) + slice->ScanOrder[2][scanIdx][n].y;
            if (coded_sub_block_flag[xS][yS] &&
                (n > 0 || !inferSbDcSigCoeffFlag)) {
                // see 9.3.4.2.5
                int sigInc = ctx_for_sig_coeff_flag(
                    cu, sps, log2TrafoSize, cIdx,
                    tt->transform_skip_flag[cIdx][xC][yC],
                    scanIdx, xC, yC, coded_sub_block_flag);
                // rc[xC][yC].sig_coeff_flag =
                sig_coeff_flag[n] = CABAC(d, CTX_TYPE_RESIDUAL_CODING_SIG_COEFF_FLAG + sigInc);
                if (sig_coeff_flag[n]) {
                    inferSbDcSigCoeffFlag = 0;
                    // nz ++;
                }
            } else {
                // if sig_coeff_flag not present, inferred as
                if ((((xC & 3) == 0) && ((yC & 3) == 0) &&
                     inferSbDcSigCoeffFlag == 1 &&
                     coded_sub_block_flag[xS][yS] == 1)) {
                    // rc[xC][yC].sig_coeff_flag = 1;
                    sig_coeff_flag[n] = 1;
                    // nz ++;
                }
            }
        }
        int firstSigScanPos = 16;
        int lastSigScanPos = -1;
        int numGreater1Flag = 0;
        int lastGreater1ScanPos = -1;
        firstCtxOfSubBlock = true;
        // sig_coeff_flag specifies for coeff at (xC, yC) in current block whether
        // the coeff is zero or not
        int ctxInc_greater2;

        // since we put sig_coeff_flag in a array, and all calculated scan pos
        // from ScanOrder[2][scanIdx][n], just use the index and ignore the pos
        // cause they should be the same
        for (int n = 15; n >= 0; n--) {
            xC = ( xS << 2 ) + slice->ScanOrder[2][scanIdx][n].x;
            yC = ( yS << 2 ) + slice->ScanOrder[2][scanIdx][n].y;
            //use indexed sig_coeff_flag
            if (sig_coeff_flag[n]) {
                if (numGreater1Flag < 8) {
                    int ctxInc = ctx_for_coeff_abs_level_greater1(
                        cIdx, i, firstCtxOfSubBlock, firstSubBlock,
                        prev_coeff_abs_level_greater1_flag, &ctxInc_greater2);
                    coeff_abs_level_greater1_flag[n] = CABAC(
                        d, CTX_TYPE_RESIDUAL_CODING_COEFF_ABS_LEVEL_GREATER1 +
                               ctxInc);
                    firstSubBlock = false;
                    firstCtxOfSubBlock = false;
                    prev_coeff_abs_level_greater1_flag =
                        coeff_abs_level_greater1_flag[n];
                    numGreater1Flag ++;
                    if (coeff_abs_level_greater1_flag[n] &&
                        lastGreater1ScanPos == -1) {
                        lastGreater1ScanPos = n;
                    } else if (coeff_abs_level_greater1_flag[n]) {
                        // escapeDataPresent = 1;
                    }
                } else {
                    // escapeDataPresent = 1;
                }
                if (lastSigScanPos == -1) {
                    lastSigScanPos = n;
                }
                firstSigScanPos = n;
            }
        }
        int signHidden = 0;
        if (cu->cu_transquant_bypass_flag ||
            (cu->CuPredMode == MODE_INTRA &&
             sps->sps_range_ext.implicit_rdpcm_enabled_flag &&
             tt->transform_skip_flag[cIdx][x0 - tt->xT0][y0 - tt->yT0] &&
             (predModeIntra == 10 || predModeIntra == 26)) ||
            explicit_rdpcm_flag[cIdx]) {
            signHidden = 0;
        } else {
            signHidden = lastSigScanPos - firstSigScanPos > 3;
        }

        if (lastGreater1ScanPos != -1) {
            coeff_abs_level_greater2_flag[lastGreater1ScanPos] =
                CABAC(d, CTX_TYPE_RESIDUAL_CODING_COEFF_ABS_LEVEL_GREATER2 +
                             ctxInc_greater2);
            if (coeff_abs_level_greater2_flag[lastGreater1ScanPos]) {
                // escapeDataPresent = 1;
            }
        }
        // see 9-20, 9-21, 9-22
        int sbType = 0;
        if (cu->cu_transquant_bypass_flag == 0 &&
            tt->transform_skip_flag[cIdx][x0 - tt->xT0][y0 - tt->yT0] == 0) {
            sbType = 2 * (cIdx == 0 ? 1: 0);
        } else {
            sbType = 2 *(cIdx ==0? 1: 0)+ 1;
        }

        for (int n = 15; n >= 0; n--) {
            xC = (xS << 2) + slice->ScanOrder[2][scanIdx][n].x;
            yC = (yS << 2) + slice->ScanOrder[2][scanIdx][n].y;
            if (sig_coeff_flag[n] &&
                (!pps->sign_data_hiding_enabled_flag || !signHidden ||
                 (n != firstSigScanPos))) {
                coeff_sign_flag[n] = CABAC_BP(d);
            }
        }
        int numSigCoeff = 0;
        int sumAbsLevel = 0;
        int cRiceParam = 0;
        if (sps->sps_range_ext.persistent_rice_adaptation_enabled_flag) {
            cRiceParam = StatCoeff[sbType] / 4;
        }
        // bool firstAbsLevelRemaining = true;

        int coeff_abs_level_remaining[16] = {0};
        for (int n = 15; n >= 0; n--) {
            xC = (xS << 2) + slice->ScanOrder[2][scanIdx][n].x;
            yC = (yS << 2) + slice->ScanOrder[2][scanIdx][n].y;
            if (sig_coeff_flag[n]) {
                int baseLevel = 1 + coeff_abs_level_greater1_flag[n] + coeff_abs_level_greater2_flag[n];
                if (baseLevel == ((numSigCoeff < 8) ? ((n == lastGreater1ScanPos) ? 3 : 2) : 1)) {
                    //see 9.3.3.11 binarization process for coeff_abs_level_remaining
                    int prefix = -1;
                    int code = 0;
                    /* the unary prefix of a conforming stream never runs
                     * past 32 bins, and its suffix never past 22 bits (as
                     * FFmpeg bounds them); a damaged stream that asks for
                     * more would shift past the width of an int */
                    do {
                        prefix ++;
                        code = CABAC_BP(d);
                    } while(code && prefix < 32);
                    if (prefix > 3 && prefix - 3 + cRiceParam > 22) {
                        prefix = 22 + 3 - cRiceParam;
                    }
                    if (prefix <= 3) {
                        if (cRiceParam > 0) {
                            code = CABAC_FL(d, (1 << cRiceParam) - 1);
                        }
                        coeff_abs_level_remaining[n] = (prefix << cRiceParam) + code;
                    } else {
                        if (prefix - 3 + cRiceParam > 0) {
                            code = CABAC_FL(d, (1 <<(prefix - 3 + cRiceParam)) -1);
                        }
                        coeff_abs_level_remaining[n] =
                            (((1 << (prefix - 3)) + 2) << cRiceParam) + code;
                    }

                    if (sps->sps_range_ext.persistent_rice_adaptation_enabled_flag) {
                        if (baseLevel + coeff_abs_level_remaining[n] > 3 *(1<< cRiceParam)) {
                            cRiceParam ++;
                        }
                    } else {
                        if (baseLevel + coeff_abs_level_remaining[n] > 3 *(1<< cRiceParam)) {
                            cRiceParam ++;
                            if (cRiceParam > 4) {
                                cRiceParam = 4;
                            }
                        }
                    }
                    // see 9-23
                    if (coeff_abs_level_remaining[n] >= (3 << (StatCoeff[sbType] / 4))) {
                        StatCoeff[sbType]++;
                    } else if (2 * coeff_abs_level_remaining[n] < (1 << (StatCoeff[sbType] / 4)) && StatCoeff[sbType] > 0) {
                        StatCoeff[sbType]--;
                    }
                    // firstAbsLevelRemaining = false;
                }
                //x0, y0 is the top left luma sample
                //xC, yC is the location within the block
                tt->TransCoeffLevel[cIdx][x0 + xC - tt->xT0][y0 + yC - tt->yT0] =
                    (coeff_abs_level_remaining[n] + baseLevel) *
                    (1 - 2 * coeff_sign_flag[n]);
                if (pps->sign_data_hiding_enabled_flag && signHidden) {
                    sumAbsLevel += (coeff_abs_level_remaining[n] + baseLevel);
                    if ((n == firstSigScanPos) && ((sumAbsLevel % 2) == 1)) {
                        tt->TransCoeffLevel[cIdx][x0 + xC - cu->x0]
                                           [y0 + yC - cu->y0] =
                            -tt->TransCoeffLevel[cIdx][x0 + xC - cu->x0]
                                                [y0 + yC - cu->y0];
                    }
                }
                numSigCoeff++;
            }
        }
        tt->numSigCoeff[cIdx] += numSigCoeff;
    }

}

/* see 7.3.8.10 */
/**
 * The function "parse_transform_unit" is used to parse and decode the transform unit in a video coding
 * process.
 * 
 * @param d A pointer to a cabac_dec structure.
 * @param cu A pointer to a struct representing a coding unit in the HEVC video coding standard.
 * @param slice A pointer to a struct slice_segment_header, which contains information about the
 * current slice segment in the HEVC video stream.
 * @param hps hevc_param_set structure containing various HEVC parameters
 * @param x0 The x-coordinate of the top-left corner of the current transform unit (TU) within the
 * coding unit (CU).
 * @param y0 The parameter "y0" represents the starting vertical coordinate of the transform unit
 * within the coding unit. It is used to calculate the position of the transform unit within the frame.
 * @param xBase The x-coordinate of the top-left corner of the current coding unit (CU) in the current
 * coding tree unit (CTU).
 * @param yBase The parameter `yBase` represents the starting y-coordinate of the current transform
 * unit within the coding unit. It is used to calculate the actual y-coordinate of the chroma
 * components within the transform unit.
 * @param log2TrafoSize The variable "log2TrafoSize" represents the logarithm base 2 of the transform
 * size. It determines the size of the transform unit being parsed.
 * @param trafoDepth The variable "trafoDepth" represents the depth of the transform unit in the coding
 * tree. It indicates the level of the transform unit within the hierarchical structure of the video
 * coding process.
 * @param blkIdx The parameter "blkIdx" represents the index of the current block within the coding
 * unit (CU). It is used to determine the position of the block within the CU and is used for various
 * calculations and operations within the function. 0-3
 */
static void parse_transform_unit(cabac_dec *d, struct cu *cu,
                                 struct slice_segment_header *slice,
                                 struct hevc_param_set *hps, int x0, int y0,
                                 int xBase, int yBase, int log2TrafoSize,
                                 int blkIdx, struct picture *p,
                                 int cbf_luma, int cbf_cb, int cbf_cr) {

    struct pps *pps = hps->pps[slice->slice_pic_parameter_set_id];
    struct sps *sps = hps->sps[pps->pps_seq_parameter_set_id];

    struct trans_tree *tt = &cu->tt;
    uint8_t ChromaArrayType = sps->ChromaArrayType;

    tt->tu_num++;
    int log2TrafoSizeC = MAX(2, log2TrafoSize - (ChromaArrayType == 3 ? 0 : 1));
    // int cbfDepthC = trafoDepth - ((ChromaArrayType != 3 && log2TrafoSize == 2) ? 1 : 0);
    // int xC = (ChromaArrayType != 3 && log2TrafoSize == 2) ? xBase : x0;
    // int yC = (ChromaArrayType != 3 && log2TrafoSize == 2) ? yBase : y0;
    int cbfLuma = cbf_luma;
    int cbfChroma = (cbf_cb & 0x1) || (cbf_cr & 0x1)|| (ChromaArrayType == 2 &&
        (cbf_cb & 0x2 || cbf_cr & 0x2));
    cu->blkIdx = blkIdx;

    if (cbfLuma || cbfChroma) {
        int xP = ( x0 >> sps->MinCbLog2SizeY ) << sps->MinCbLog2SizeY;
        int yP = ( y0 >> sps->MinCbLog2SizeY ) << sps->MinCbLog2SizeY;
        int nCbS = 1 << sps->MinCbLog2SizeY;
        if (pps->pps_scc_ext.residual_adaptive_colour_transform_enabled_flag &&
            (cu->CuPredMode == MODE_INTER ||
             (cu->PartMode == PART_2Nx2N &&
              get_intra_chroma_pred_mode4(sps, p, x0, y0)) ||
             (get_intra_chroma_pred_mode4(sps, p, xP, yP) &&
              get_intra_chroma_pred_mode4(sps, p, xP + nCbS / 2, yP) &&
              get_intra_chroma_pred_mode4(sps, p, xP, yP + nCbS / 2) &&
              get_intra_chroma_pred_mode4(sps, p, xP + nCbS / 2,
                                          yP + nCbS / 2)))) {
            tt->tu_residual_act_flag[x0-tt->xT0][y0-tt->yT0] =
                CABAC(d, CTX_TYPE_TU_RESIDUAL_ACT_FLAG);
        }
        parse_delta_qp(d, slice, pps);
        if (cbfChroma && !cu->cu_transquant_bypass_flag &&
            !slice->IsCuChromaQpOffsetCoded) {
            // struct chroma_qp_offset *qpoff = calloc(1, sizeof(*qpoff));
            struct chroma_qp_offset qpoff;
            parse_chroma_qp_offset(d, slice, pps, cu, &qpoff);
        }
        if (cbfLuma) {
            parse_residual_coding(d, cu, slice, hps, x0, y0,
                                  log2TrafoSize, 0, p);
        }
        if (log2TrafoSize > 2 || ChromaArrayType == 3) {
            if (pps->pps_range_ext.cross_component_prediction_enabled_flag &&
                cbfLuma &&
                (cu->CuPredMode == MODE_INTER ||
                 get_intra_chroma_pred_mode4(sps, p, x0, y0))) {
                parse_cross_comp_pred(d, &cu->ccp[x0][y0], 0);
            }
            for (int tIdx = 0; tIdx < (ChromaArrayType == 2 ? 2 : 1); tIdx++) {
                if (cbf_cb & (1 << tIdx)) {
                    parse_residual_coding(d, cu, slice, hps, x0,
                                          y0 + (tIdx << log2TrafoSizeC),
                                          log2TrafoSizeC, 1, p);
                }
            }
            if (pps->pps_range_ext.cross_component_prediction_enabled_flag &&
                cbfLuma && (cu->CuPredMode == MODE_INTER ||
                get_intra_chroma_pred_mode4(sps, p, x0, y0))) {
                parse_cross_comp_pred(d, &cu->ccp[x0][y0], 1);
            }
            for (int tIdx = 0; tIdx < ( ChromaArrayType == 2 ? 2 : 1 ); tIdx++ ) {
                //[trafoDepth][x0 - tt->xT0][y0 - tt->yT0 + (tIdx << log2TrafoSizeC)]
                if (cbf_cr & (1 << tIdx)) {
                    parse_residual_coding(d, cu, slice, hps, x0,
                                          y0 + (tIdx << log2TrafoSizeC),
                                          log2TrafoSizeC, 2, p);
                }
            }
        } else if (blkIdx == 3) {
            for (int tIdx = 0; tIdx < ( ChromaArrayType == 2 ? 2 : 1 ); tIdx++ ) {
                //[trafoDepth - 1][xBase - tt->xT0][yBase - tt->yT0 + (tIdx << log2TrafoSizeC)]
                if (cbf_cb & (1 << tIdx)) {
                    parse_residual_coding(d, cu, slice, hps, xBase,
                                          yBase + (tIdx << log2TrafoSizeC),
                                          log2TrafoSize, 1, p);
                }
            }
            for (int tIdx = 0; tIdx < (ChromaArrayType == 2 ? 2 : 1); tIdx++) {
                //[trafoDepth - 1][xBase - tt->xT0][yBase - tt->yT0 + (tIdx << log2TrafoSizeC)]
                if (cbf_cr & (1 << tIdx)) {
                    parse_residual_coding(d, cu, slice, hps, xBase,
                                          yBase + (tIdx << log2TrafoSizeC),
                                          log2TrafoSize, 2, p);
                }
            }
        }
    }

}

/* see table 9-22 */
static void UNUSED
init_value_for_cbf(int* cbf_cb)
{
    int initv_cb[15] = {
        94, 138, 182, 154, 149, 107, 167, 154,
        149, 92, 167, 154, 154, 154, 154};
    for (int i = 0; i < 15; i ++) {
        cbf_cb[i] = initv_cb[i];
    }
}

/* see 7.3.8.8 */
static void parse_transform_tree(cabac_dec *d, struct cu *cu,
                                 struct slice_segment_header *slice,
                                 struct hevc_param_set *hps, int x0, int y0,
                                 int xBase, int yBase, int log2TrafoSize,
                                 int trafoDepth, int blkIdx, struct picture *p,
                                 int parent_cbf_cb, int parent_cbf_cr) {

    struct pps *pps = hps->pps[slice->slice_pic_parameter_set_id];
    struct sps *sps = hps->sps[pps->pps_seq_parameter_set_id];

    VDBG(hevc, "parse_transform_tree %d (%d, %d) (%d, %d) parent %d, %d",
          1 << log2TrafoSize, x0, y0, xBase, yBase, parent_cbf_cb,
          parent_cbf_cr);
    // struct trans_tree *tt = &cu->tt;
    int split_transform_flag = 0;
    int cbf_cb = -1, cbf_cr = -1; // bit 0: top block, bit 1: bottom block
    //see 7.4.9.8
    if (log2TrafoSize <= sps->MaxTbLog2SizeY &&
        log2TrafoSize > sps->MinTbLog2SizeY &&
        trafoDepth < cu->MaxTrafoDepth && !(cu->IntraSplitFlag && (trafoDepth == 0))) {
        split_transform_flag = CABAC(d, CTX_TYPE_TU_SPLIT_TRANSFORM_FLAG + 5 - log2TrafoSize);
    } else {
        int interSplitFlag = (sps->max_transform_hierarchy_depth_inter == 0 &&
             hevc_get_CuPredMode(sps, p, x0, y0) == MODE_INTER &&
             cu->PartMode != PART_2Nx2N && trafoDepth == 0)? 1: 0;
        if (log2TrafoSize > sps->MaxTbLog2SizeY || interSplitFlag == 1 ||
            (cu->IntraSplitFlag == 1 && trafoDepth == 0)) {
            split_transform_flag = 1;
        }
    }
    if (split_transform_flag) {
        VDBG(hevc, "split_transform_flag(%d, %d, %d) %d", x0, y0, trafoDepth, split_transform_flag);
        set_split_transform_flag(sps, p, x0, y0, trafoDepth, split_transform_flag);
    }
    if ((log2TrafoSize > 2 && sps->ChromaArrayType != 0) || sps->ChromaArrayType == 3) {
        if (trafoDepth == 0 || parent_cbf_cb) {
            //[trafoDepth][x0][y0]
            cbf_cb = CABAC(d, CTX_TYPE_TU_CBF_CBCR + trafoDepth);
            VDBG(hevc, "cbf_cb %d, ChromaArrayType %d", cbf_cb, sps->ChromaArrayType);
            if (sps->ChromaArrayType == 2 &&
                (!split_transform_flag || log2TrafoSize == 3)) {
                //[trafoDepth][x0][y0 + (1 << (log2TrafoSize - 1))]
                cbf_cb |= (CABAC(d, CTX_TYPE_TU_CBF_CBCR + trafoDepth) << 1);
            }
        }
        if (trafoDepth == 0 || parent_cbf_cr) {
            //[trafoDepth][x][y]
            cbf_cr = CABAC(d, CTX_TYPE_TU_CBF_CBCR + trafoDepth);
            VDBG(hevc, "cbf_cr %d", cbf_cr);
            if (sps->ChromaArrayType == 2 && (!split_transform_flag || log2TrafoSize == 3)) {
                //[trafoDepth][x][y + (1 << (log2TrafoSize - 1))]
                cbf_cr |= (CABAC(d, CTX_TYPE_TU_CBF_CBCR + trafoDepth) << 1);
                VDBG(hevc, "cbf_cr %d", cbf_cr);
            }
        }
    }
    // if not present, use parent value
    if (cbf_cb < 0) {
        if (trafoDepth > 0 && log2TrafoSize == 2) {
            cbf_cb = parent_cbf_cb;
        } else {
            cbf_cb = 0;
        }
    }
    if (cbf_cr < 0) {
        if (trafoDepth > 0 && log2TrafoSize == 2) {
            cbf_cr = parent_cbf_cr;
        } else {
            cbf_cr = 0;
        }
    }
    if (split_transform_flag) {
        int x1 = x0 + ( 1 << ( log2TrafoSize - 1));
        int y1 = y0 + ( 1 << ( log2TrafoSize - 1));
        parse_transform_tree(d, cu, slice, hps, x0, y0, x0, y0,
                             log2TrafoSize - 1, trafoDepth + 1, 0, p, cbf_cb,
                             cbf_cr);
        parse_transform_tree(d, cu, slice, hps, x1, y0, x0, y0,
                            log2TrafoSize - 1, trafoDepth + 1, 1, p,
                            cbf_cb, cbf_cr);
        parse_transform_tree(d, cu, slice, hps, x0, y1, x0, y0,
                             log2TrafoSize - 1, trafoDepth + 1, 2, p, cbf_cb,
                             cbf_cr);
        parse_transform_tree(d, cu, slice, hps, x1, y1, x0, y0,
                             log2TrafoSize - 1, trafoDepth + 1, 3, p, cbf_cb,
                             cbf_cr);
    } else {
        int cbf_luma = 1;
        // no tt split
        if (cu->CuPredMode == MODE_INTRA || trafoDepth != 0 || (cbf_cb & 0x1) ||
            (cbf_cr & 0x1) || (sps->ChromaArrayType == 2 && /*[trafoDepth][x][y + (1 << (log2TrafoSize - 1))]*/
             (cbf_cb & 0x2 || cbf_cr & 0x2))) {
            cbf_luma =
                CABAC(d, CTX_TYPE_TU_CBF_LUMA + ((trafoDepth == 0) ? 1 : 0));
            VDBG(hevc, "cbf_luma %d", cbf_luma);
        }

        parse_transform_unit(d, cu, slice, hps, x0, y0, xBase, yBase,
                             log2TrafoSize, blkIdx, p, cbf_luma,
                             cbf_cb, cbf_cr);
    }
    // decode the transform unit including split tree from the top trafo level
    if (trafoDepth == 0) {
        hevc_decode_cu_coded_intra_prediction_mode(slice, cu, hps, x0, y0, xBase,
                                              yBase, log2TrafoSize, p);
    }
}

static void UNUSED parse_mvd_coding(cabac_dec *d, struct mvd_coding *mvd) {
    mvd->abs_mvd_greater0_flag[0] = CABAC(d, CTX_TYPE_MV_ABS_MVD_GREATER0);
    mvd->abs_mvd_greater0_flag[1] = CABAC(d, CTX_TYPE_MV_ABS_MVD_GREATER0);
    if (mvd->abs_mvd_greater0_flag[0]) {
        mvd->abs_mvd_greater1_flag[0] = CABAC(d, CTX_TYPE_MV_ABS_MVD_GREATER1);
    }
    if (mvd->abs_mvd_greater0_flag[1]) {
        mvd->abs_mvd_greater1_flag[1] = CABAC(d, CTX_TYPE_MV_ABS_MVD_GREATER1);
    }
    if (mvd->abs_mvd_greater0_flag[0]) {
        if (mvd->abs_mvd_greater1_flag[0]) {
            mvd->abs_mvd_minus2[0] = GOL_UE(d->bits);
        }
        mvd->mvd_sign_flag[0] = CABAC_BP(d);
    }
    if (mvd->abs_mvd_greater0_flag[1]) {
        if (mvd->abs_mvd_greater1_flag[1]) {
            mvd->abs_mvd_minus2[1] = GOL_UE(d->bits);
        }
        mvd->mvd_sign_flag[1] = CABAC_BP(d);
    }
}

static void parse_prediction_unit(cabac_dec *d,
                                  struct slice_segment_header *slice,
                                  struct cu *cu, struct hevc_nalu_header *h,
                                  struct hevc_param_set *hps, int x0, int y0,
                                  int nxCbS UNUSED, int nyCbS UNUSED) {

    struct pps *pps = hps->pps[slice->slice_pic_parameter_set_id];
    struct sps *sps = hps->sps[pps->pps_seq_parameter_set_id];
    struct vps *vps = hps->vps[sps->sps_video_parameter_set_id];

    struct predication_unit *pu = &cu->pu[x0][y0];
    VDBG(hevc, "parse_prediction_unit");

    //see I.7.4.7.1
    int DepthFlag = vps->DepthLayerFlag[h->nuh_layer_id];
    int ViewIdx = vps->ViewOrderIdx[h->nuh_layer_id];

    uint8_t cpAvailableFlag = 1;
    /* see (I-34) */
    /* changed IdRefListLayer to IdDirectRefLayer in F-54 */
    for (int i = 0; i < slice->NumActiveRefLayerPics; i++) {
        slice->RefPicLayerId[i] = vps->IdRefListLayer[(vps->vps_ext ? vps->vps_ext->layer_id_in_nuh[i] : 0)][slice->inter_layer_pred_layer_idc[i]];
    }

    int numCurCmpLIds = DepthFlag ? 1 : slice->NumActiveRefLayerPics;



    for (int i =0; i < numCurCmpLIds; i ++) {
        int curCmpLIds = DepthFlag ? h->nuh_layer_id : slice->RefPicLayerId[i];
        int inCmpRefViewIdcs = vps->ViewOrderIdx[curCmpLIds];
        if (vps->CpPresentFlag[ViewIdx][inCmpRefViewIdcs] == 0)
            cpAvailableFlag = 0;
    }
    //see I-19
    uint8_t IvDiMcEnabledFlag = vps->NumRefListLayers[h->nuh_layer_id] > 0 && sps->sps_3d_ext[DepthFlag].iv_di_mc_enabled_flag;
    //see I-25
    uint8_t TexMcEnabledFlag = sps->sps_3d_ext[DepthFlag].tex_mc_enabled_flag && slice->in_comp_pred_flag;
    //see I-22
    uint8_t VspMcEnabledFlag = vps->NumRefListLayers[h->nuh_layer_id] > 0 &&
        sps->sps_3d_ext[DepthFlag].vsp_mc_enabled_flag && slice->in_comp_pred_flag && cpAvailableFlag;
    //see I-35
    int NumExtraMergeCand = IvDiMcEnabledFlag || TexMcEnabledFlag || VspMcEnabledFlag;
    /*MaxNumMergeCand should be range of 1 to 5 + NumExtraMergeCand */
    //see I-36
    int MaxNumMergeCand = 5 + NumExtraMergeCand - slice->five_minus_max_num_merge_cand;
    if (cu->CuPredMode==MODE_SKIP) {
        if (MaxNumMergeCand > 1) {
            pu->merge_idx = CABAC(d, CTX_TYPE_PU_MERGE_IDX);
        } else {
            //when merge_idx is not present, it is inferred to be 0
            pu->merge_idx = 0;
        }
    } else {/*MODE_INTER, unreachable in an intra-only stream*/
#if 0
        pu->merge_flag = CABAC(d, CTX_TYPE_PU_MERGE_FLAG);
        if (pu->merge_flag) {
            if (MaxNumMergeCand > 1) {
                pu->merge_idx = CABAC(d, CTX_TYPE_PU_MERGE_IDX);
            }
        } else {
            if (slice->slice_type == SLICE_TYPE_B) {
                pu->inter_pred_idc = CABAC(d, CTX_TYPE_PU_INTER_PRED_IDC + nPbW);
            }
            if (pu->inter_pred_idc != PRED_L1) {
                if (slice->num_ref_idx_l0_active_minus1 > 0) {
                    pu->ref_idx_l0 = CABAC(d, CTX_TYPE_PU_REF_IDX);
                }
                parse_mvd_coding(d, &pu->mvd, x0, y0, 0);
                pu->mvp_l0_flag = CABAC(d, CTX_TYPE_PU_MVP_FLAG);
            }
            if (pu->inter_pred_idc != PRED_L0) {
                if (slice->num_ref_idx_l1_active_minus1 > 0) {
                    pu->ref_idx_l1 = CABAC(d, CTX_TYPE_PU_REF_IDX);
                }
                if (slice->mvd_l1_zero_flag && pu->inter_pred_idc == PRED_BI) {
                    pu->MvdL1[x0][y0][0] = 0;
                    pu->MvdL1[x0][y0][1] = 0;
                } else {
                    parse_mvd_coding(d, &pu->mvd, x0, y0, 1);
                }
                pu->mvp_l1_flag = CABAC(d, CTX_TYPE_PU_MVP_FLAG);
            }
        }
#endif
    }
}

//see 7.3.8.7 PCM sample sytax
static void parse_pcm_sample(struct bits_vec *v, struct pcm_sample *pcm,
                             struct sps *sps, int x0 UNUSED, int y0 UNUSED, int log2CbSize) {
    int PcmBitDepthY = sps->pcm->pcm_sample_bit_depth_luma_minus1 + 1;
    int PcmBitDepthC = sps->pcm->pcm_sample_bit_depth_chroma_minus1 + 1;


    pcm->pcm_sample_luma = calloc((1<<(log2CbSize << 1)), 4);
    for (int i = 0; i < 1<<(log2CbSize << 1); i ++) {
        pcm->pcm_sample_luma[i] = READ_BITS(v, PcmBitDepthY);
    }
    if (sps->ChromaArrayType != 0) {
        pcm->pcm_sample_chroma = calloc(((2 << (log2CbSize << 1)) / (sps->SubWidthC * sps->SubHeightC)), 4);
        for (int i = 0; i < ((2 << (log2CbSize << 1)) / (sps->SubWidthC * sps->SubHeightC)); i++) {
            pcm->pcm_sample_chroma[i] = READ_BITS(v, PcmBitDepthC);
        }
    }
}

// see Table 9-49, for split_cu_flag and cu_skip_flag
int get_split_cu_flag_ctxInc(struct slice_segment_header *slice,
                            struct hevc_param_set *hps, struct picture *p,
                            int CtDepth, int x0, int y0) {

    struct pps *pps = hps->pps[slice->slice_pic_parameter_set_id];
    struct sps *sps = hps->sps[pps->pps_seq_parameter_set_id];

    int availableL =
        hevc_process_zscan_order_block_availablity(slice, hps, x0, y0, x0 - 1, y0);
    int availableA =
        hevc_process_zscan_order_block_availablity(slice, hps, x0, y0, x0, y0 - 1);
    int condL = 0;
    int condA = 0;
    if (availableL && get_ctDepth(sps, p, x0 - 1, y0) > CtDepth) {
        condL = 1;
    }
    if (availableA && get_ctDepth(sps, p, x0, y0 - 1) > CtDepth) {
        condA = 1;
    }
    VDBG(hevc, "availableL %d, availableA %d ctDepth %d,", availableL,
         availableA, CtDepth);
    return ((condL && availableL) + (condA && availableA));
}

int get_cu_skip_flag_ctxInc(struct slice_segment_header *slice, struct picture *p,
                            struct hevc_param_set *hps,
                            int x0, int y0) {

    struct pps *pps = hps->pps[slice->slice_pic_parameter_set_id];
    struct sps *sps = hps->sps[pps->pps_seq_parameter_set_id];

    int availableL =
        hevc_process_zscan_order_block_availablity(slice, hps, x0, y0, x0 - 1, y0);
    int availableA =
        hevc_process_zscan_order_block_availablity(slice, hps, x0, y0, x0, y0 - 1);
    int condL = 0;
    int condA = 0;

    if (availableL && (hevc_get_CuPredMode(sps, p, x0 - 1, y0)==MODE_SKIP)) {
        condL = 1;
    }
    if (availableA && (hevc_get_CuPredMode(sps, p, x0, y0 - 1)==MODE_SKIP)) {
        condA = 1;
    }
    return ((condL && availableL) + (condA && availableA));
}


//see I.7.3.8.5
static void
parse_coding_unit(cabac_dec *d, struct hevc_slice *hslice,
                  struct hevc_param_set *hps, int x0, int y0,
                  int log2CbSize, int cqtDepth, struct picture *p)
{
    struct cu cum = {.log2CbSize = log2CbSize,};
    struct cu *cu = &cum;
    struct slice_segment_header *slice = hslice->slice;
    struct hevc_nalu_header *headr = hslice->nalu;

    struct pps *pps = hps->pps[slice->slice_pic_parameter_set_id];
    struct sps *sps = hps->sps[pps->pps_seq_parameter_set_id];
    // struct vps *vps = hps->vps[sps->sps_video_parameter_set_id];

    // nCbS specify the size of current coding block, number of samples
    int nCbS = (1<< log2CbSize);
    cu->x0 = x0;
    cu->y0 = y0;
    cu->log2CbSize = log2CbSize;
    cu->nCbS = nCbS;
    set_ctDepth(sps, p, x0, y0, log2CbSize, cqtDepth);
    //see I.7.4.7.1
    // int DepthFlag = vps->DepthLayerFlag[headr->nuh_layer_id];
    //see (I-30)
    // int SkipIntraEnabledFlag =  sps->sps_3d_ext[DepthFlag].skip_intra_enabled_flag;
    uint8_t ChromaArrayType = (sps->separate_colour_plane_flag == 1 ? 0 : sps->chroma_format_idc);

    //see 7-10
    int MinCbLog2SizeY = (int)sps->log2_min_luma_coding_block_size_minus3 + 3;
    if (pps->transquant_bypass_enabled_flag) {
        cu->cu_transquant_bypass_flag = CABAC(d, CTX_TYPE_CU_TRANSQUANT_BYPASS_FLAG);
        set_cu_transquant_bypass_flag(sps, p, x0, y0, log2CbSize, cu->cu_transquant_bypass_flag);
    }
    /* the slice header only admits intra slices, so no cu_skip_flag here */
    int cu_skip_flag = 0, pcm_flag = 0;
    if (slice->slice_type != SLICE_TYPE_I) {
        cu_skip_flag =
            CABAC(d, CTX_TYPE_CU_SKIP_FLAG +
                         get_cu_skip_flag_ctxInc(slice, p, hps, x0, y0));
    }

    if (cu_skip_flag) {
        parse_prediction_unit(d, slice, cu, headr, hps, x0, y0, nCbS, nCbS);
    }
#ifdef ENABLE_3D
    else if (SkipIntraEnabledFlag) {
        cu->skip_intra_flag[x0][y0] = CABAC(d, CTX_TYPE_3D_SKIP_INTRA_FLAG);
    }
#endif
    if (!cu_skip_flag
#ifdef ENABLE_3D
        && !cu->skip_intra_flag[x0][y0]
#endif
    ) {
        if (slice->slice_type != SLICE_TYPE_I) {
            uint8_t pred_mode_flag = CABAC(d, CTX_TYPE_CU_PRED_MODE_FLAG);
            if (pred_mode_flag == 0) {
                cu->CuPredMode = MODE_INTER;
            } else {
                cu->CuPredMode = MODE_INTRA;
            }
        } else {
            cu->CuPredMode = MODE_INTRA;
        }
    } else {
        //if pred_mode_flag not present
        if (slice->slice_type == SLICE_TYPE_I
#ifdef ENABLE_3D
            || cu->skip_intra_flag[x0][y0] == 1
#endif
        ) {
            cu->CuPredMode = MODE_INTRA;
        } else {
            cu->CuPredMode = MODE_SKIP;
        }
    }
    set_CuPredMode(sps, p, x0, y0, log2CbSize, cu->CuPredMode);

    // int CqtCuPartPredEnabledFlag = sps->sps_3d_ext[DepthFlag].cqt_cu_part_pred_enabled_flag && slice->in_comp_pred_flag &&
    //     slice->slice_type != SLICE_TYPE_I && !( headr->nal_unit_type >= BLA_W_LP && headr->nal_unit_type <= RSV_IRAP_VCL23 );
    // int predPartModeFlag;
    // if (CqtCuPartPredEnabledFlag == 1) {
    //     int log2TextCbSize = log2CbSize;
    //     int partTextMode = PartMode;
    //     predPartModeFlag = ((log2TextCbSize == log2CbSize) && (partTextMode == PART_2Nx2N));
    // } else {
    //     predPartModeFlag = 0;
    // }
    if (!cu_skip_flag
#ifdef ENABLE_3D
        && !cu->skip_intra_flag[x0][y0]
#endif
    ) {
        if (sps->sps_scc_ext.palette_mode_enabled_flag &&
            cu->CuPredMode == MODE_INTRA &&
            log2CbSize <= sps->MaxTbLog2SizeY) {
            cu->palette_mode_flag =
                CABAC(d, CTX_TYPE_CU_PALETTE_MODE_FLAG);
        } else {
            cu->palette_mode_flag = 0;
        }
        if (cu->palette_mode_flag) {
            cu->pc[x0][y0] = calloc(1, sizeof(struct palette_coding));
            parse_palette_coding(d, cu->pc[x0][y0], cu, slice, pps, sps, x0, y0, nCbS);
        } else {
            if ((cu->CuPredMode != MODE_INTRA) ||
                (log2CbSize == MinCbLog2SizeY)) {
                //FIXME table 9-45
                int part_mode = 0;
                if (cu->CuPredMode == MODE_INTRA) {
                    int bit0 = CABAC(d, CTX_TYPE_CU_PART_MODE);
                    part_mode = (bit0 == 1? PART_2Nx2N:PART_NxN);
                } else {
                    int bit0 = CABAC(d, CTX_TYPE_CU_PART_MODE);
                    if (bit0) {
                        part_mode = PART_2Nx2N;
                    } else {
                        int bit1 = CABAC(d, CTX_TYPE_CU_PART_MODE+1);
                        if (log2CbSize > MinCbLog2SizeY && sps->amp_enabled_flag == 0) {
                            part_mode = (bit1? PART_2Nx2N: PART_NxN);
                        } else if ((log2CbSize > MinCbLog2SizeY && sps->amp_enabled_flag == 1)) {
                            int bit3 = CABAC(d, CTX_TYPE_CU_PART_MODE + 3);
                            if (bit3) {
                                part_mode = bit1 ? PART_2Nx2N: PART_NxN;
                            }
                            int bit4 = CABAC_BP(d);
                            if (bit1 && bit4) {
                                part_mode = PART_2Nx2N;
                            }
                            if (bit1 && !bit4) {
                                part_mode = PART_NxN;
                            }
                            if (!bit1 && !bit4) {
                                part_mode = PART_nLx2N;
                            }
                            if (!bit1 && bit4) {
                                part_mode = PART_nRx2N;
                            }
                        } else if (log2CbSize < MinCbLog2SizeY) {
                            if (bit1) {
                                part_mode = PART_2NxN;
                            }
                            if (log2CbSize == 3) {
                                part_mode = PART_Nx2N;
                            } else {
                                int bit2 = CABAC(d, CTX_TYPE_CU_PART_MODE+2);
                                part_mode = PART_NxN - bit2;
                            }
                        }
                    }
                }
                cu->PartMode = part_mode;
                //see table7-10
                if (cu->CuPredMode == MODE_INTRA) {
                    cu->PartMode = (part_mode == 0) ? PART_2Nx2N : PART_NxN;
                    cu->IntraSplitFlag = (part_mode == 0) ? 0 : 1;
                } else if (cu->CuPredMode == MODE_INTER) {
                    cu->PartMode = part_mode;// already aligned the value be define
                    cu->IntraSplitFlag = 0;
                }
            } else {
                // if part_mode is not preset
                cu->PartMode = PART_2Nx2N;
                cu->IntraSplitFlag = 0;
            }
            // for a picture, make sure it is MODE_INTRA

            assert(cu->CuPredMode == MODE_INTRA);
            assert(cu->PartMode == PART_2Nx2N || cu->PartMode == PART_NxN);
            if (cu->CuPredMode == MODE_INTRA) {
                if (sps->pcm_enabled_flag) {
                    int Log2MinIpcmCbSizeY = sps->pcm->log2_min_pcm_luma_coding_block_size_minus3 + 3;
                    int Log2MaxIpcmCbSizeY = sps->pcm->log2_diff_max_min_pcm_luma_coding_block_size + Log2MinIpcmCbSizeY;
                    if (cu->PartMode == PART_2Nx2N &&
                        log2CbSize >= Log2MinIpcmCbSizeY &&
                        log2CbSize <= Log2MaxIpcmCbSizeY) {
                        pcm_flag = cabac_dec_terminate(d);
                    }
                }
                if (pcm_flag) {
                    set_pcm_flag(sps, p, x0, y0, log2CbSize, pcm_flag);
                    cu->pcm = calloc(1, sizeof(struct pcm_sample));
                    while (!BYTE_ALIGNED(d->bits)) {
                        //pcm_alignment_zero_bit
                        SKIP_BITS(d->bits, 1);
                    }
                    parse_pcm_sample(d->bits, cu->pcm, sps, x0, y0, log2CbSize);
                } else {
                    int pbOffset = (cu->PartMode == PART_NxN) ? (nCbS / 2) : nCbS;
                    int log2PbSize = log2CbSize - ((cu->PartMode == PART_NxN) ? 1 : 0);

                    int prev_intra_luma_pred_flag[4];
                    int mpm_idx[4], rem_intra_luma_pred_mode[4];
                    int intra_chroma_pred_mode[4];
                    int pred_idx = 0;

                    for (int j = 0; j < nCbS; j = j + pbOffset) {
#ifdef ENABLE_3D
                        //see I.7.4.7.1
                        int DepthFlag = vps->DepthLayerFlag[hslice->nalu->nuh_layer_id];
                        //see I-25
                        int IntraContourEnabledFlag = sps->sps_3d_ext[DepthFlag].intra_contour_enabled_flag && slice->in_comp_pred_flag;
                        //see I-26
                        int IntraDcOnlyWedgeEnabledFlag = sps->sps_3d_ext[DepthFlag].intra_dc_only_wedge_enabled_flag;
#endif
                        for (int i = 0; i < nCbS; i = i + pbOffset) {
#ifdef ENABLE_3D
                            if (IntraDcOnlyWedgeEnabledFlag || IntraContourEnabledFlag) {
                                parse_intra_mode_ext(d, hslice, cu, hps, x0+i, y0+j, log2PbSize);
                            } else {
                                //see I.7.4.9.5.1 when not present, no_dim_flag should be 1
                                cu->intra_ext[x0 + i][y0 + j].no_dim_flag = 1;
                            }
                            assert(cu->intra_ext[x0 + i][y0 + j].no_dim_flag==1);
                            if (cu->intra_ext[x0+i][y0+j].no_dim_flag) {
#endif
                                prev_intra_luma_pred_flag[pred_idx++] =
                                    CABAC(d,
                                        CTX_TYPE_CU_PREV_INTRA_LUMA_PRED_FLAG);
                            }
                        }
#ifdef ENABLE_3D
                    }
#endif
                    pred_idx = 0;
                    for (int j = 0; j < nCbS; j = j + pbOffset) {
                        for (int i = 0; i < nCbS; i = i + pbOffset) {
                            if (prev_intra_luma_pred_flag[pred_idx]) {
                                int t;
                                for (t = 0; t < 2; t++) {
                                    if (CABAC_BP(d) == 0) {
                                        mpm_idx[pred_idx] = t;
                                        break;
                                    }
                                }
                                if (t >= 2) {
                                     mpm_idx[pred_idx] = 2;
                                }
                            } else {
                                rem_intra_luma_pred_mode[pred_idx] =
                                    CABAC_FL(d, (1<<5)-1);
                            }

                            int predY = hevc_process_luma_intra_prediction_mode(
                                slice, hps, x0 + i, y0 + j,
                                mpm_idx[pred_idx],
                                prev_intra_luma_pred_flag[pred_idx],
                                rem_intra_luma_pred_mode[pred_idx], p);
                            set_IntraPredModeY(sps, log2PbSize, p, x0 + i,
                                               y0 + j, predY);
                            pred_idx++;
                        }
                    }
                    pred_idx = 0;
                    //chroma 444
                    if (ChromaArrayType == 3) {
                        for (int j = 0; j < nCbS; j = j + pbOffset ) {
                            for (int i = 0; i < nCbS; i = i + pbOffset) {
                                int prefix = CABAC(d, CTX_TYPE_CU_INTRA_CHROME_PRED_MODE);
                                if (prefix == 0) {
                                    intra_chroma_pred_mode[pred_idx] = 4;
                                } else {
                                    intra_chroma_pred_mode[pred_idx] = CABAC_FL(d, 3);
                                }

                                int IntraPredModeC =hevc_process_chroma_intra_prediction_mode(slice,
                                    hps, x0+i, y0+j,
                                    intra_chroma_pred_mode[pred_idx], p);
                                set_IntraPredModeC(
                                    sps, log2PbSize, p, x0 + i, y0 + j,
                                    IntraPredModeC,
                                    intra_chroma_pred_mode[pred_idx] == 4);
                                pred_idx ++;
                            }

                        }
                    } else if(ChromaArrayType != 0) {
                        //see 9.3.3.8, and table 9-46
                        int prefix = CABAC(d, CTX_TYPE_CU_INTRA_CHROME_PRED_MODE);
                        if (prefix == 0) {
                            intra_chroma_pred_mode[0] = 4;
                        } else {
                            intra_chroma_pred_mode[0] =
                                CABAC_FL(d, 3);
                        }

                        int IntraPredModeC = hevc_process_chroma_intra_prediction_mode(slice,
                            hps, x0, y0, intra_chroma_pred_mode[0], p);
                        set_IntraPredModeC(sps, log2PbSize, p, x0, y0, IntraPredModeC, intra_chroma_pred_mode[0] == 4);
                    }
                }
            } else {
                //inter, which is not possible a I frame
                if( cu->PartMode == PART_2Nx2N )
                    parse_prediction_unit(d, slice, cu, headr, hps, x0, y0, nCbS, nCbS);
                else if( cu->PartMode == PART_2NxN ) {
                    parse_prediction_unit(d, slice, cu, headr, hps, x0, y0, nCbS, nCbS / 2 );
                    parse_prediction_unit(d, slice, cu, headr, hps, x0, y0 + ( nCbS / 2 ), nCbS, nCbS / 2 );
                } else if( cu->PartMode == PART_Nx2N ) {
                    parse_prediction_unit(d, slice, cu, headr, hps, x0, y0, nCbS / 2, nCbS );
                    parse_prediction_unit(d, slice, cu, headr, hps, x0 + ( nCbS / 2 ), y0, nCbS / 2, nCbS );
                } else if( cu->PartMode == PART_2NxnU ) {
                    parse_prediction_unit(d, slice, cu, headr, hps, x0, y0, nCbS, nCbS / 4 );
                    parse_prediction_unit(d, slice, cu, headr, hps, x0, y0 + ( nCbS / 4 ), nCbS, nCbS * 3 / 4 );
                } else if( cu->PartMode == PART_2NxnD ) {
                    parse_prediction_unit(d, slice, cu, headr, hps, x0, y0, nCbS, nCbS * 3 / 4 );
                    parse_prediction_unit(d, slice, cu, headr, hps, x0, y0 + ( nCbS * 3 / 4 ), nCbS, nCbS / 4 );
                } else if( cu->PartMode == PART_nLx2N ) {
                    parse_prediction_unit(d, slice, cu, headr, hps, x0, y0, nCbS / 4, nCbS );
                    parse_prediction_unit(d, slice, cu, headr, hps, x0 + ( nCbS / 4 ), y0, nCbS * 3 / 4, nCbS );
                } else if( cu->PartMode == PART_nRx2N ) {
                    parse_prediction_unit(d, slice, cu, headr, hps, x0, y0, nCbS * 3 / 4, nCbS );
                    parse_prediction_unit(d, slice, cu, headr, hps, x0 + ( nCbS * 3 / 4 ), y0, nCbS / 4, nCbS );
                } else if (cu->PartMode == PART_NxN) {
                    parse_prediction_unit(d, slice, cu, headr, hps, x0, y0, nCbS / 2, nCbS / 2 );
                    parse_prediction_unit(d, slice, cu, headr, hps, x0 + ( nCbS / 2 ), y0, nCbS / 2, nCbS / 2 );
                    parse_prediction_unit(d, slice, cu, headr, hps, x0, y0 + ( nCbS / 2 ), nCbS / 2, nCbS / 2 );
                    parse_prediction_unit(d, slice, cu, headr, hps, x0 + ( nCbS / 2 ), y0 + ( nCbS / 2 ), nCbS / 2, nCbS / 2 );
                }
            }
        }
    }
    // I.7.3.8.5 for 3D high efficiency video coding
    // we should skip this function since it is not really get supported
#ifdef ENABLE_3D
    parse_cu_extension(d, hslice, cu, hps, x0, y0, log2CbSize, slice->NumPicTotalCurr);
    int DcOnlyFlag = cu->ext[x0][y0].dc_only_flag;
    if (DcOnlyFlag || (!cu->skip_intra_flag[x0][y0] && cu->CuPredMode == MODE_INTRA))
        parse_depth_dcs(d, cu, x0, y0, log2CbSize);
#endif

    if (!cu_skip_flag && !pcm_flag
#ifdef ENABLE_3D
        && !cu->skip_intra_flag[x0][y0] && !DcOnlyFlag
#endif
    ) {
            if (cu->CuPredMode != MODE_INTRA &&
                !(cu->PartMode == PART_2Nx2N && cu->pu[x0][y0].merge_flag)) {
                cu->rqt_root_cbf = CABAC(d, CTX_TYPE_CU_RQT_ROOT_CBF);
            } else {
                // for inter blocks with 2NX2N, must be 1
#ifdef ENABLE_3D
                cu->rqt_root_cbf = !DcOnlyFlag;
#endif
                cu->rqt_root_cbf = 1;
            }
            if (cu->rqt_root_cbf) {
                cu->MaxTrafoDepth = (cu->CuPredMode == MODE_INTRA ?
                    (sps->max_transform_hierarchy_depth_intra + cu->IntraSplitFlag) :
                    sps->max_transform_hierarchy_depth_inter);
                cu->tt.xT0 = x0;
                cu->tt.yT0 = y0;
                parse_transform_tree(d, cu, slice, hps, x0, y0, x0, y0,
                                     log2CbSize, 0, 0, p,
                                     sps->ChromaArrayType != 0 ? 1 : 0,
                                     sps->ChromaArrayType != 0 ? 1 : 0);

            }
    }
}

static void
coding_quadtree(cabac_dec *d, struct ctu *ctu, struct hevc_slice *hslice,
                struct hevc_param_set *hps, int x0,
                int y0, int log2CbSize, int cqtDepth, struct picture *p)
{
    struct slice_segment_header *slice = hslice->slice;

    struct pps *pps = hps->pps[slice->slice_pic_parameter_set_id];
    struct sps *sps = hps->sps[pps->pps_seq_parameter_set_id];
    // struct vps *vps = hps->vps[sps->sps_video_parameter_set_id];

    uint8_t split_cu_flag = 0;

    if (x0 + (1 << log2CbSize) <= (int)sps->pic_width_in_luma_samples &&
        y0 + (1 << log2CbSize) <= (int)sps->pic_height_in_luma_samples &&
        log2CbSize > sps->MinCbLog2SizeY) {
            int ctxInc =
                get_split_cu_flag_ctxInc(slice, hps, p, cqtDepth, x0, y0);
            split_cu_flag = CABAC(d, CTX_TYPE_SPLIT_CU_FLAG + ctxInc);
    } else {
            // see 7.4.9.4
            // if split_cu_flag is not present
            if (log2CbSize > sps->MinCbLog2SizeY)
                split_cu_flag = 1;
    }
    if (pps->cu_qp_delta_enabled_flag && log2CbSize >= slice->Log2MinCuQpDeltaSize ) {
        slice->IsCuQpDeltaCoded = 0;
        slice->CuQpDeltaVal = 0;
    }
    if (slice->cu_chroma_qp_offset_enabled_flag &&
        log2CbSize >= slice->Log2MinCuChromaQpOffsetSize) {
        slice->IsCuChromaQpOffsetCoded = 0;
    }
    if (split_cu_flag) {
        int x1 = x0 + (1 << (log2CbSize - 1 ));
        int y1 = y0 + (1 << (log2CbSize - 1 ));
        coding_quadtree(d, ctu, hslice, hps, x0, y0, log2CbSize - 1, cqtDepth + 1, p);
        if (x1 < (int)sps->pic_width_in_luma_samples)
            coding_quadtree(d, ctu, hslice, hps, x1, y0, log2CbSize - 1, cqtDepth + 1, p);
        if (y1 < (int)sps->pic_height_in_luma_samples)
            coding_quadtree(d, ctu, hslice, hps, x0, y1, log2CbSize - 1, cqtDepth + 1, p);
        if (x1 < (int)sps->pic_width_in_luma_samples && y1 < (int)sps->pic_height_in_luma_samples )
            coding_quadtree(d, ctu, hslice, hps, x1, y1, log2CbSize - 1, cqtDepth + 1, p);
    } else {
        parse_coding_unit(d, hslice, hps, x0, y0, log2CbSize, cqtDepth, p);
    }
}

static struct ctu *coding_tree_unit(cabac_dec *d, struct hevc_slice *hslice,
                                    struct hevc_param_set *hps, int CtbAddrInTs,
                                    int CtbAddrInRs, int SliceAddrRs,
                                    int *TileId, struct picture *p) {
    struct slice_segment_header *slice = hslice->slice;

    struct pps *pps = hps->pps[slice->slice_pic_parameter_set_id];
    struct sps *sps = hps->sps[pps->pps_seq_parameter_set_id];
    // struct vps *vps = hps->vps[sps->sps_video_parameter_set_id];

    struct ctu *ctu = calloc(1, sizeof(*ctu));
    ctu->CtbAddrInTs = CtbAddrInTs;
    ctu->slice_id = slice->idx;
    uint32_t xCtb = (CtbAddrInRs % sps->PicWidthInCtbsY) << sps->CtbLog2SizeY;
    uint32_t yCtb = (CtbAddrInRs / sps->PicWidthInCtbsY) << sps->CtbLog2SizeY;

    set_ctu(sps, p, xCtb >> sps->CtbLog2SizeY, yCtb >> sps->CtbLog2SizeY, ctu);

    if (slice->slice_sao_luma_flag || slice->slice_sao_chroma_flag) {
        ctu->sao = parse_sao(d, sps, pps, slice, p, xCtb >> sps->CtbLog2SizeY, yCtb >> sps->CtbLog2SizeY, pps->CtbAddrRsToTs,
         CtbAddrInTs, CtbAddrInRs, SliceAddrRs, TileId);
    }
    coding_quadtree(d, ctu, hslice, hps, xCtb, yCtb, sps->CtbLog2SizeY, 0, p);
    return ctu;
}

/* see 7.3.8.1 */
static int
parse_slice_segment_data(struct bits_vec *v, struct hevc_slice *hslice,
        struct hevc_param_set *hps, int SliceAddrRs, struct picture *p)
{
    struct slice_segment_header *slice = hslice->slice;
    struct hevc_nalu_header *headr = hslice->nalu;

    struct pps *pps = hps->pps[slice->slice_pic_parameter_set_id];
    struct sps *sps = hps->sps[pps->pps_seq_parameter_set_id];
    // struct vps *vps = hps->vps[sps->sps_video_parameter_set_id];

    uint8_t end_of_slice_segment_flag = 0;
    /* parse_slice_segment_layer 在调用本函数之前已经调了
     * bits_vec_reinit_cur(v)，把 v->start 移到了 slice header 结束位置，
     * 所以这里 v->start = v->ptr = slice_segment_data() 在 RBSP 里的起点。
     * 但 entry_point_offset[i] 是在 x265 编码时（emulation prevention 之前）
     * 写入的，是相对于原始 NAL payload 里 slice_data_start 的偏移。
     * 所以 tile 跳转时需要用 skip_count + data_offset 修正到 RBSP 坐标系。
     */
    const uint8_t *slice_data_start = v->start;

    int slice_qpy = pps->init_qp_minus26 + 26 + slice->slice_qp_delta;

    memset(StatCoeff, 0, sizeof(StatCoeff));
    cabac_init_models(slice_qpy, 0);

    /* invoke at the beginning of the decoding process */
    hslice->rps =
    process_reference_picture_set((headr->nal_unit_type == IDR_W_RADL ||
                                  headr->nal_unit_type == IDR_N_LP),
                                  hslice, hps);
    process_reference_picture_lists_construction(hslice, hps);
    process_target_reference_index_for_residual_predication(hslice, hps);

    //see 7.4.7.1 slice_segment_address
    int CtbAddrInRs = SliceAddrRs;//slice->slice_segment_address;
    int CtbAddrInTs = pps->CtbAddrRsToTs[CtbAddrInRs];
    VDBG(hevc, "starting CtbAddrInTs %d", CtbAddrInTs);
    // int i = 0;
    cabac_dec *d = NULL;
    bool first_ctu_in_slice_segment = true;
    do {
        // see 7-55, 7-56, but slice->entry_point_offset is alreay accumlated
        // int firstByte = (i > 0) ? slice->entry_point_offset[i-1]: 0;
        // int lastByte = (i < (int)slice->num_entry_point_offsets) ? (slice->entry_point_offset[i] - firstByte): v->len;
        // bits_vec_dump(v);
        VDBG(hevc, "CtbAddrInTs %u, CtbAddrInRs %u, TileId %d", CtbAddrInTs,
             CtbAddrInRs, pps->TileId[CtbAddrInTs]);

        uint32_t xCtb = (CtbAddrInRs % sps->PicWidthInCtbsY) << sps->CtbLog2SizeY;
        uint32_t yCtb = (CtbAddrInRs / sps->PicWidthInCtbsY) << sps->CtbLog2SizeY;
        //see Figure 9-3
        // tile 边界检测：仅 tiles_enabled_flag=1 且 TileId 变化时触发
        bool tile_boundary = pps->tiles_enabled_flag &&
                             d != NULL &&
                             CtbAddrInTs > 0 &&
                             pps->TileId[CtbAddrInTs] != pps->TileId[CtbAddrInTs - 1];
        if (d == NULL || first_ctu_in_slice_segment) {
            // 切片第一个 CTU，首次初始化 CABAC 解码器
            d = cabac_dec_init(v);
            first_ctu_in_slice_segment = false;
        } else if (tile_boundary) {
            // 进入新 tile：清零 CABAC 上下文状态，重建 init_models
            VDBG(hevc, "tile boundary at CtbAddrInTs %d, TileId %d",
                 CtbAddrInTs, pps->TileId[CtbAddrInTs]);
            memset(StatCoeff, 0, sizeof(StatCoeff));
            cabac_init_models(slice_qpy, 0);
            // commit 2: 此处按 entry_point_offset 跳 bitstream 后再 cabac_dec_reset
        } else if ((xCtb == 0) && pps->entropy_coding_sync_enabled_flag) {
            //load cabac context with upper-right CTU if it is avaibale and at the start of a line
            int availableFlagT = hevc_process_zscan_order_block_availablity(slice, hps, xCtb, yCtb, xCtb + sps->CtbSizeY, yCtb - sps->CtbSizeY);
            if (availableFlagT) {
                sync_process_for_cabac_context(StatCoeff);
            } else {
                // reset cabac
            }
        } else if (first_ctu_in_slice_segment &&
                   slice->dependent_slice_segment_flag) {
            first_ctu_in_slice_segment = false;
        }

        (void)coding_tree_unit(d, hslice, hps, CtbAddrInTs, CtbAddrInRs, SliceAddrRs, pps->TileId, p);

        // store the second CTU state in a row
        // see Figure 9-4 and H.265 9.3.2.5
        if (pps->entropy_coding_sync_enabled_flag &&
            (CtbAddrInRs % sps->PicWidthInCtbsY == 1 ||
             (CtbAddrInRs > 1 &&
              pps->TileId[pps->CtbAddrRsToTs[CtbAddrInRs - 1]] !=
                  pps->TileId[CtbAddrInTs]))) {
            VDBG(hevc, "storage process for cabac context");
            storage_process_for_cabac_context(StatCoeff);
        }

        end_of_slice_segment_flag = cabac_dec_terminate(d);
        VDBG(hevc, "end_of_slice_segment_flag %d", end_of_slice_segment_flag);
        // bits_vec_dump(v);
        CtbAddrInTs++;
        if (CtbAddrInTs < sps->PicSizeInCtbsY) {
            CtbAddrInRs = pps->CtbAddrTsToRs[CtbAddrInTs];
        } else {
            CtbAddrInRs = sps->PicSizeInCtbsY;
            if (!end_of_slice_segment_flag) {
                VERR(hevc, "slice does not end on the last ctu");
                cabac_dec_free(d);
                return -EINVAL;
            }
        }

        if (!end_of_slice_segment_flag && ((pps->tiles_enabled_flag && pps->TileId[CtbAddrInTs] != pps->TileId[CtbAddrInTs - 1]) ||
                (pps->entropy_coding_sync_enabled_flag && (CtbAddrInRs % sps->PicWidthInCtbsY == 0 ||
                pps->TileId[CtbAddrInTs] != pps->TileId[pps->CtbAddrRsToTs[CtbAddrInRs - 1]])))) {
            /* HEVC spec 7.3.8.1 + FFmpeg cabac.c:480-491: tile/subset 边界
             * 不需要再调 CABAC terminate。规范里的 end_of_subset_one_bit 由
             * 每个 tile 子流末尾的 byte_alignment 自然处理；并行解码器直接跳
             * 入独立子流起点。ffpic 这里通过 entry_point_offset 跳到新 tile
             * 子流起点，cabac_dec_reset 重新初始化 CABAC range/value，等价于
             * FFmpeg cabac_reinit。二次 terminate 会从已被旧 tile 消耗完的
             * CABAC 状态中读垃圾值，导致 range/value 错乱。
             */
            if (slice->num_entry_point_offsets > 0) {
                int next_tile = pps->TileId[CtbAddrInTs];
                if (next_tile > 0 && next_tile <= (int)slice->num_entry_point_offsets) {
                    uint32_t cumul = slice->entry_point_offset[next_tile - 1];
                    /* entry_point_offset 是 x265 在 emulation prevention 之前编码的，
                     * 是原始 NAL payload 坐标系里从 slice_data_start（原始位置
                     * data_offset）到 entry point 的偏移。需要扣掉两者之间的
                     * skipped_bytes（emulation prevention 里的 03 字节）才能落到
                     * RBSP 坐标系。
                     * 修正公式：rbsp_offset = cumul - (skip_count[data_offset + cumul]
                     *                       - skip_count[data_offset])
                     */
                    if (g_nal_skip_count && g_slice_data_offset > 0) {
                        int raw_entry = g_slice_data_offset + cumul;
                        if (raw_entry > g_nal_raw_len) {
                            VERR(hevc, "entry_point_offset[%d]=%u 超出原始 payload 长度 %d",
                                 next_tile - 1, cumul, g_nal_raw_len);
                            cabac_dec_free(d);
                            return -EINVAL;
                        }
                        int sc_entry = g_nal_skip_count[raw_entry];
                        int sc_start = g_nal_skip_count[g_slice_data_offset];
                        int rbsp_offset = (int)cumul - (sc_entry - sc_start);
                        v->ptr = (uint8_t *)slice_data_start + rbsp_offset;
                    } else {
                        /* 没有 skip_count 信息（非 VCL slice 或构建问题），
                         * 直接用原始值跳转 */
                        v->ptr = (uint8_t *)slice_data_start + cumul;
                    }
                    v->offset = 0;
                }
            }
            cabac_dec_reset(d);
        }
    } while (!end_of_slice_segment_flag);
    cabac_dec_free(d);
    return 0;
}
void
hevc_free_slice_segment_header(struct slice_segment_header *slice)
{
    for (int log2blocksize = 0; log2blocksize < 6; log2blocksize++) {
        for (int i = 0; i < 4; i++) {
            free(slice->ScanOrder[log2blocksize][i]);
        }
    }
    free(slice->entry_point_offset);
    free(slice->st);
    free(slice);
}

void
hevc_conformance_crop(const struct sps *sps, int *x, int *y,
                      int *width, int *height)
{
    int left = sps->SubWidthC * (int)sps->conf_win_left_offset;
    int right = sps->SubWidthC * (int)sps->conf_win_right_offset;
    int top = sps->SubHeightC * (int)sps->conf_win_top_offset;
    int bottom = sps->SubHeightC * (int)sps->conf_win_bottom_offset;

    *x = left;
    *y = top;
    *width = (int)sps->pic_width_in_luma_samples - left - right;
    *height = (int)sps->pic_height_in_luma_samples - top - bottom;
}

static int parse_slice_segment_layer(struct hevc_nalu_header *headr,
                                     struct bits_vec *v,
                                     struct hevc_param_set *hps,
                                     uint8_t *pixels, int buf_pitch,
                                     int buf_height, int out_bits,
                                     const struct hevc_color_override *color) {
    int ret = 0;
    uint32_t SliceAddrRs;
    struct hevc_slice hslice = {
        .nalu = headr,
    };

    /* bits per packed pixel: 0 means the 8 bit BGRA output */
    if (out_bits == 0) {
        out_bits = 32;
    }

    hslice.slice = parse_slice_segment_header(v, headr, hps, &SliceAddrRs);
    if (!hslice.slice) {
        VERR(hevc, "failed to parse the slice segment header");
        return -EINVAL;
    }

    struct pps *pps = hps->pps[hslice.slice->slice_pic_parameter_set_id];
    struct sps *sps = hps->sps[pps->pps_seq_parameter_set_id];
    // struct vps *vps = hps->vps[sps->sps_video_parameter_set_id];

    VDBG(hevc, "scaling_list_enabled_flag %d", sps->scaling_list_enabled_flag);
    if (sps->scaling_list_enabled_flag) {
        if (pps->pps_scaling_list_data_present_flag) {
            hevc_init_scaling_factor(hslice.slice, sps, &pps->list_data);
        } else if (sps->sps_scaling_list_data_present_flag) {
            hevc_init_scaling_factor(hslice.slice, sps, sps->list_data);
        }
    }
    // bits_vec_dump(v);
    /* 计算 slice header 在原始 NAL payload 里的长度 data_offset：
     * RBSP 里 slice header 消耗了 slice_header_rbsp_len = v->ptr - v->start 字节。
     * 原始位置 raw 对应 RBSP 位置 rbsp = raw - skip_count[raw]。
     * 求 data_offset 使得 slice_header_rbsp_len = data_offset - skip_count[data_offset]。
     * 这是一个单调递增函数，直接遍历 skip_count 数组即可。
     */
    int slice_header_rbsp_len = (int)(v->ptr - v->start);
    if (g_nal_skip_count && g_nal_raw_len > 0 && slice_header_rbsp_len >= 0) {
        g_slice_data_offset = 0;
        for (int raw = 0; raw <= g_nal_raw_len; raw++) {
            int rbsp_at_raw = raw - g_nal_skip_count[raw];
            if (rbsp_at_raw == slice_header_rbsp_len) {
                g_slice_data_offset = raw;
                break;
            }
        }
    }
    //we have process the segment header done, reinit for segment_data, move pointer
    bits_vec_reinit_cur(v);
    // bits_vec_dump(v);
    int width = sps->pic_width_in_luma_samples;
    int height = ((sps->pic_height_in_luma_samples + 3)>>2)<<2;
    if (width <= 0 || height <= 0) {
        VERR(hevc, "invalid picture size %dx%d", width, height);
        hevc_free_slice_segment_header(hslice.slice);
        return -EINVAL;
    }
    if ((int64_t)height * (((int64_t)width + 3) & ~(int64_t)3) >
        INT32_MAX / 2) {
        VERR(hevc, "picture is too large: %dx%d", width, height);
        hevc_free_slice_segment_header(hslice.slice);
        return -EINVAL;
    }
    int y_stride = ((width + 3) >> 2) << 2;
    int uv_stride = (sps->chroma_format_idc == CHROMA_444) ? y_stride : (y_stride >> 1);
    int pixel_multiplier = (sps->chroma_format_idc == CHROMA_444) ? 3 : 2;
    struct picture p = {
        .size = height * y_stride,
        .pixel = calloc((size_t)height * y_stride * pixel_multiplier, sizeof(int16_t)),
        .y_stride = y_stride,
        .uv_stride = uv_stride,
        .u_offset = height * y_stride,
        .v_offset = (sps->chroma_format_idc == CHROMA_444)
                    ? height * y_stride * 2
                    : height * y_stride * 3 / 2,
    };
    int Log2MinPUSize = sps->MinCbLog2SizeY - 1;
    int PicWidthInMinPUs = sps->PicWidthInCtbsY
                           << (sps->CtbLog2SizeY - Log2MinPUSize);
    int PicHeightInMinPUs = sps->PicHeightInCtbsY
                            << (sps->CtbLog2SizeY - Log2MinPUSize);
    p.IntraPredModeY =
        calloc(PicWidthInMinPUs * PicHeightInMinPUs, sizeof(uint8_t));
    p.IntraPredModeC =
        calloc(PicWidthInMinPUs * PicHeightInMinPUs, sizeof(uint8_t));

    p.info = calloc(sps->PicWidthInMinCbsY * sps->PicHeightInMinCbsY,
                    sizeof(struct cu_info));

    int PicWidthInTbsY = sps->PicWidthInCtbsY << (sps->CtbLog2SizeY - sps->MinTbLog2SizeY);
    int PicHeightInTbsY = sps->PicHeightInCtbsY << (sps->CtbLog2SizeY - sps->MinTbLog2SizeY);

    p.split_transform_flag = calloc(PicWidthInTbsY * PicHeightInTbsY, sizeof(uint8_t));
    p.ctus = calloc(sps->PicHeightInCtbsY * sps->PicWidthInCtbsY,
                    sizeof(struct ctu *));
    p.slice_num ++;
    p.slices = realloc(p.slices, p.slice_num * sizeof(struct slice_segment_header *));

    int crop_x = 0, crop_y = 0, crop_w = 0, crop_h = 0;
    int out_pitch = 0;

    if (!p.pixel || !p.IntraPredModeY || !p.IntraPredModeC || !p.info ||
        !p.split_transform_flag || !p.ctus || !p.slices) {
        VERR(hevc, "no memory for a %dx%d picture", width, height);
        ret = -ENOMEM;
        goto out;
    }

    ret = parse_slice_segment_data(v, &hslice, hps, SliceAddrRs, &p);
    if (ret < 0) {
        VERR(hevc, "failed to decode slice segment data");
        goto out;
    }
    if (!bits_vec_aligned(v) && hevc_rbsp_trailing_bits(v) < 0) {
        ret = -EINVAL;
        goto out;
    }

    /* the destination holds the display size, so check the cropped picture
     * fits before the colour conversion writes into it */
    if (sps->chroma_format_idc == CHROMA_420 ||
        sps->chroma_format_idc == CHROMA_422 ||
        sps->chroma_format_idc == CHROMA_444) {
        hevc_conformance_crop(sps, &crop_x, &crop_y, &crop_w, &crop_h);
        out_pitch = ((crop_w + 15) >> 4) * 16 * (out_bits >> 3);
        if (crop_x < 0 || crop_y < 0 || crop_w <= 0 || crop_h <= 0 ||
            (int64_t)crop_x + crop_w > width ||
            (int64_t)crop_y + crop_h > height ||
            out_pitch > buf_pitch || crop_h > buf_height) {
            VERR(hevc, "crop %dx%d at pitch %d does not fit a buffer %d high at pitch %d",
                 crop_w, crop_h, out_pitch, buf_height, buf_pitch);
            ret = -EINVAL;
            goto out;
        }
    } else if (sps->chroma_format_idc == CHROMA_400) {
        hevc_conformance_crop(sps, &crop_x, &crop_y, &crop_w, &crop_h);
        out_pitch = ((crop_w + 15) >> 4) * 16 * (out_bits >> 3);
        if (crop_x < 0 || crop_y < 0 || crop_w <= 0 || crop_h <= 0 ||
            (int64_t)crop_x + crop_w > width ||
            (int64_t)crop_y + crop_h > height ||
            out_pitch > buf_pitch || crop_h > buf_height) {
            VERR(hevc, "crop %dx%d at pitch %d does not fit a buffer %d high at pitch %d",
                 crop_w, crop_h, out_pitch, buf_height, buf_pitch);
            ret = -EINVAL;
            goto out;
        }
    }

    hevc_inloop_filter(hslice.slice, pps, sps, &p);

    if (sps->chroma_format_idc == CHROMA_420 ||
        sps->chroma_format_idc == CHROMA_422 ||
        sps->chroma_format_idc == CHROMA_444) {
        int16_t *y_plane, *u_plane, *v_plane;
        int full_range = 0;
        int matrix_coeffs = 2;
        int have_range = 0, have_matrix = 0;
        int sub_w = sps->SubWidthC;
        int sub_h = sps->SubHeightC;

        if (sps->vui && sps->vui->video_signal_type_present_flag) {
            full_range = sps->vui->video_full_range_flag;
            have_range = 1;
            if (sps->vui->colour_description_present_flag) {
                matrix_coeffs = sps->vui->matrix_coeffs;
                have_matrix = 1;
            }
        }
        if (color) {
            if (!color->only_if_missing || !have_range)
                full_range = color->full_range;
            if (!color->only_if_missing || !have_matrix)
                matrix_coeffs = color->matrix_coeffs;
        }
        y_plane = p.pixel + crop_y * y_stride + crop_x;
        u_plane = p.pixel + p.u_offset +
                  (crop_y / sub_h) * uv_stride + crop_x / sub_w;
        v_plane = p.pixel + p.v_offset +
                  (crop_y / sub_h) * uv_stride + crop_x / sub_w;

        struct cs_yuv_planes in = {
            .y = y_plane,
            .u = u_plane,
            .v = v_plane,
            .y_stride = y_stride,
            .uv_stride = uv_stride,
            .ss_x = sub_w == 2,
            .ss_y = sub_h == 2,
            .bitdepth = sps->BitDepthY,
            .chroma_bitdepth = sps->BitDepthC,
            .full_range = full_range,
            .matrix_coeffs = matrix_coeffs,
        };
        cs_yuv_to_bgra(pixels, out_pitch, crop_w, crop_h, out_bits > 32, &in);
    } else if (sps->chroma_format_idc == CHROMA_400) {
        VDBG(hevc, "we got CHROMA_400");
        struct cs_yuv_planes in = {
            .y = p.pixel + crop_y * y_stride + crop_x,
            .y_stride = y_stride,
            .bitdepth = sps->BitDepthY,
        };
        cs_yuv_to_bgra(pixels, out_pitch, crop_w, crop_h, out_bits > 32, &in);
    }

out:
    free(p.pixel);
    free(p.info);
    free(p.split_transform_flag);
    free(p.IntraPredModeC);
    free(p.IntraPredModeY);
    for (int i = 0; i < sps->PicHeightInCtbsY * sps->PicWidthInCtbsY; i++) {
        if (p.ctus[i]) {
            if (p.ctus[i]->sao) {
                free(p.ctus[i]->sao);
            }
            free(p.ctus[i]);
        }
    }
    free(p.ctus);
    if (hslice.rps) {
        free(hslice.rps);
    }
    hevc_free_slice_segment_header(hslice.slice);
    free(p.slices);
    return ret;
}

int
parse_nalu_ex(uint8_t *data, int len, uint8_t *pixels, int dst_pitch,
              int dst_height, void **param_set, struct hevc_param_set *hps,
              int out_bits, const struct hevc_color_override *color)
{
    struct hevc_nalu_header h;
    int ret = -EINVAL;

    if (len < 2) {
        VERR(hevc, "nal unit is %d bytes long", len);
        return -EINVAL;
    }
    h.forbidden_zero_bit = (data[0] & 0x80) >> 7;
    h.nal_unit_type = (data[0] & 0x7E) >> 1;
    h.nuh_layer_id = (((data[0] & 1) << 5) | ((data[1] & 0xF8) >> 3));
    h.nuh_temporal_id = (data[1] & 0x7) - 1;
    VDBG(hevc, "len %d f %d type %d, layer id %d, temp id %d", len, h.forbidden_zero_bit,
        h.nal_unit_type, h.nuh_layer_id, h.nuh_temporal_id);
    if (h.forbidden_zero_bit) {
        VERR(hevc, "forbidden_zero_bit is set");
        return -EINVAL;
    }
    struct vps *new_vps = NULL;
    struct sps *new_sps = NULL;
    struct pps *new_pps = NULL;

    uint8_t *rbsp = malloc(len - 2);

    // See 7.3.1.1
    int nrbsp = 0;
    uint8_t *p = data + 2;
    int raw_payload_len = len - 2;
    int *skip_count = calloc(raw_payload_len + 1, sizeof(int));
    for (int l = 2; l < len; l ++) {
        if ((l + 2 < len) && ((p[0]<<16| p[1]<<8| p[2]) == 0x3)) {
            rbsp[nrbsp++] = p[0];
            rbsp[nrbsp++] = p[1];
            l += 2;
            /* skip third byte */
            // skip_count 从 emulation prevention 的 03 位置开始 +1
            int raw_pos = (int)(p - (data + 2)) + 2;  // 03 byte 在原始 payload 里的位置
            if (raw_pos < raw_payload_len) {
                for (int k = raw_pos; k <= raw_payload_len; k++)
                    skip_count[k]++;
            }
            p += 3;
        } else {
            rbsp[nrbsp++] = *p;
            p++;
        }
    }

    /* 记录原始 payload skip_count 信息给 tile 跳转使用
     * 只对 VCL slice NAL 设置，不影响 VPS/SPS/PPS/SEI */
    int is_vcl_slice = (h.nal_unit_type >= IDR_W_RADL && h.nal_unit_type <= RSV_IRAP_VCL23);
    if (g_nal_skip_count) {
        free(g_nal_skip_count);
        g_nal_skip_count = NULL;
    }
    if (is_vcl_slice) {
        g_nal_raw_payload = data + 2;
        g_nal_raw_len = raw_payload_len;
        g_nal_skip_count = skip_count;
        g_slice_data_offset = 0;  // 在 parse_slice_segment_layer 里设置
    } else {
        g_nal_raw_payload = NULL;
        g_nal_raw_len = 0;
        g_nal_skip_count = NULL;
        g_slice_data_offset = 0;
        free(skip_count);
        skip_count = NULL;
    }

    struct bits_vec *v = bits_vec_alloc(rbsp, nrbsp, BITS_MSB);

    switch (h.nal_unit_type) {
    case IDR_W_RADL:
    case IDR_N_LP:
        // hexdump(stdout, "data: ", "", data, 32);
        // hexdump(stdout, "rbsp: ", "", rbsp, 32);
        if (pixels == NULL || dst_pitch <= 0 || dst_height <= 0) {
            VERR(hevc, "slice nal without a pixel buffer");
            break;
        }
        if (parse_slice_segment_layer(&h, v, hps, pixels, dst_pitch,
                                      dst_height, out_bits, color) == 0) {
            ret = h.nal_unit_type;
        } else {
            VERR(hevc, "failed to decode slice nal");
        }
        break;
    case VPS_NUT:
        new_vps = hevc_parse_vps(v);
        if (!new_vps) {
            VERR(hevc, "can no parse vps correctly");
            break;
        }
        if (hps->vps[new_vps->vps_video_parameter_set_id])
            hevc_free_vps(hps->vps[new_vps->vps_video_parameter_set_id]);
        hps->vps[new_vps->vps_video_parameter_set_id] = new_vps;
        if (param_set) {
            *param_set = new_vps;
        }
        ret = h.nal_unit_type;
        break;
    case SPS_NUT:
        new_sps = hevc_parse_sps(&h, v, new_vps);
        if (!new_sps) {
            VERR(hevc, "can no parse sps correctly");
            break;
        }
        if (hps->sps[new_sps->sps_seq_parameter_set_id])
            hevc_free_sps(hps->sps[new_sps->sps_seq_parameter_set_id]);
        hps->sps[new_sps->sps_seq_parameter_set_id] = new_sps;
        if (param_set) {
            *param_set = new_sps;
        }
        ret = h.nal_unit_type;
        break;
    case PPS_NUT:
        new_pps = hevc_parse_pps(v);
        if (!new_pps) {
            VERR(hevc, "can no parse pps correctly");
            break;
        }
        if (hps->pps[new_pps->pps_pic_parameter_set_id])
            hevc_free_pps(hps->pps[new_pps->pps_pic_parameter_set_id]);
        hps->pps[new_pps->pps_pic_parameter_set_id] = new_pps;
        if (param_set) {
            *param_set = new_pps;
        }
        ret = h.nal_unit_type;
        break;
    case PREFIX_SEI_NUT:
    case SUFFIX_SEI_NUT:
        /* this is not necessary for decoding a picture */
        free(hevc_parse_sei(v));
        ret = h.nal_unit_type;
        break;
    default:
        /* Only IDR slices can be decoded: every other VCL NAL (TRAIL, CRA,
         * BLA, ...) needs reference pictures this still-image decoder does
         * not keep.  Return an error instead of pretending it was handled. */
        if (h.nal_unit_type >= 1 && h.nal_unit_type <= 31) {
            VERR(hevc, "unsupported slice nal type %d; only IDR slices are "
                 "supported", h.nal_unit_type);
            ret = -ENOTSUP;
            break;
        }
        VDBG(hevc, "unhandle nal_unit_type %d", h.nal_unit_type);
        ret = h.nal_unit_type;
        break;
    }
    bits_vec_free(v);
    return ret;
}

int
parse_nalu(uint8_t *data, int len, uint8_t *pixels, int dst_pitch,
           int dst_height, void **param_set, struct hevc_param_set *hps,
           int out_bits)
{
    return parse_nalu_ex(data, len, pixels, dst_pitch, dst_height, param_set,
                         hps, out_bits, NULL);
}

void free_hevc_param_set(struct hevc_param_set *hps)
{
    /* pps[] has 64 slots, not 16 like sps[] and vps[] */
    for (size_t i = 0; i < sizeof(hps->pps) / sizeof(hps->pps[0]); i++) {
        if (hps->pps[i]) {
            hevc_free_pps(hps->pps[i]);
            hps->pps[i] = NULL;
        }
    }
    for (int i = 0; i < 16; i++) {
        if (hps->sps[i]) {
            hevc_free_sps(hps->sps[i]);
            hps->sps[i] = NULL;
        }
    }
    for (int i = 0; i < 16; i++) {
        if (hps->vps[i]) {
            hevc_free_vps(hps->vps[i]);
            hps->vps[i] = NULL;
        }
    }
}

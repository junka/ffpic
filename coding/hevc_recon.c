/* HEVC reconstruction: dequantisation, inverse transform, intra and palette prediction. */






#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "idct.h"
#include "vlog.h"
#include "utils.h"
#include "hevc.h"
#include "predict.h"

#include "hevc_internal.h"

#ifdef __AVX2__
void idct_dct2_4x4_hevc_avx2(const int32_t *in, int32_t *out, int bdShift);
void idct_dct2_8x8_hevc_avx2(const int32_t *in, int32_t *out, int bdShift);
void hevc_dequant_avx2_plain(const int16_t *coeffs, int stride,
                             int32_t *out, int nTbS, int C, int bdShift);
#endif

/* Defined by hevc.c via VLOG_REGISTER(hevc, DEBUG). */
extern int vlog_hevc;

// see 8.6.3 Scaling process for transform coefficients
static void scale_transform_coefficients(struct sps *sps, struct cu *cu,
                                         struct slice_segment_header *slice,
                                         struct picture *p,
                                         int transform_skip_flag, int xTbY,
                                         int yTbY, int nTbS, int cIdx, int qP,
                                         int32_t *d) {
    const int levelScale[] = {40, 45, 51, 57, 64, 72};
    int log2TransformRange, bdShift;
    struct trans_tree *tt = &cu->tt;
    // see 7-27, 7-30
    // HEVC spec does NOT clip dequantized coefficients; d must hold values
    // up to ~19 bits (for 10-bit, qP=37, nTbS=16) which far exceeds int16_t.
    if (cIdx == 0) {
        log2TransformRange =
            sps->sps_range_ext.extended_precision_processing_flag
                ? MAX(15, sps->BitDepthY + 6)
                : 15;
        bdShift = sps->BitDepthY + log2floor(nTbS) + 10 - log2TransformRange;
    } else {
        log2TransformRange =
            sps->sps_range_ext.extended_precision_processing_flag
                ? MAX(15, sps->BitDepthC + 6)
                : 15;
        bdShift = sps->BitDepthC + log2floor(nTbS) + 10 - log2TransformRange;
    }
    // scaling factor
    VDBG(hevc, "nTbS %d, scaling_list_enabled_flag %d", nTbS, sps->scaling_list_enabled_flag);
    int m = 16;
    int sizeid = log2floor(nTbS) - 2;
    assert(sizeid < 4);
    int mid = (hevc_get_CuPredMode(sps, p, xTbY, yTbY) == MODE_INTRA) ? cIdx : cIdx - 3;
    if (sps->scaling_list_enabled_flag == 0 ||
        (transform_skip_flag == 1 && nTbS > 4)) {
        const int C = m * levelScale[qP % 6] * (1 << (qP / 6));
#ifdef __AVX2__
        if (__builtin_cpu_supports("avx2")) {
            /* coeffs is [cIdx][x][y]; a block coefficient (x, y) sits at
             * coeffs[(xTbY + x - xT0)*64 + (yTbY + y - yT0)]. */
            hevc_dequant_avx2_plain(
                &tt->TransCoeffLevel[cIdx][xTbY - tt->xT0][yTbY - tt->yT0],
                64, d, nTbS, C, bdShift);
            return;
        }
#endif
        for (int y = 0; y < nTbS; y++) {
            for (int x = 0; x < nTbS; x++) {
                // scaled transform coefficient (no clip per HEVC 8.6.3)
                int64_t scaled = (int64_t)tt->TransCoeffLevel[cIdx][xTbY + x - tt->xT0][yTbY + y - tt->yT0]
                                 * C;
                d[x + y * nTbS] = (int32_t)((scaled + (1 << (bdShift - 1))) >> bdShift);
            }
        }
    } else {
        for (int y = 0; y < nTbS; y++) {
            for (int x = 0; x < nTbS; x++) {
                m = slice->ScalingFactor[sizeid][mid][x][y];
                int64_t scaled = (int64_t)tt->TransCoeffLevel[cIdx][xTbY + x - tt->xT0][yTbY + y - tt->yT0]
                                 * m * levelScale[qP % 6] * (1 << (qP / 6));
                d[x + y * nTbS] = (int32_t)((scaled + (1 << (bdShift - 1))) >> bdShift);
            }
        }
    }
#ifndef NDEBUG
    VDBG(hevc, "scale_transform_coefficients");
    for (int j = 0; j < nTbS; j++) {
        for (int i = 0; i < nTbS; i++) {
            vlog(VLOG_DEBUG, vlog_hevc, " %d", d[i + j * nTbS]);
        }
        vlog(VLOG_DEBUG, vlog_hevc,"\n");
    }
#endif
}

// see 8.6.4.2
static void transformation(int nTbS, int trType, int32_t *x, int64_t *y) {
    const int8_t transMatrix[4][4] = {
        {29, 55, 74, 84},
        {74, 74, 0, -74},
        {84, -29, -74, 55},
        {55, -84, 74, -29}
    };
    const int8_t transMatrixCol[32][32] = {
        {64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64,  64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64},
        {90, 90, 88, 85, 82, 78, 73, 67, 61, 54, 46, 38, 31, 22, 13,  4,  -4,-13,-22,-31,-38,-46,-54,-61,-67,-73,-78,-82,-85,-88,-90,-90},
        {90, 87, 80, 70, 57, 43, 25,  9, -9,-25,-43,-57,-70,-80,-87,-90,  -90,-87,-80,-70,-57,-43,-25, -9,  9, 25, 43, 57, 70, 80, 87, 90},
        {90, 82, 67, 46, 22, -4,-31,-54,-73,-85,-90,-88,-78,-61,-38,-13,  13, 38, 61, 78, 88, 90, 85, 73, 54, 31,  4,-22,-46,-67,-82,-90},
        {89, 75, 50, 18,-18,-50,-75,-89,-89,-75,-50,-18, 18, 50, 75, 89,  89, 75, 50, 18,-18,-50,-75,-89,-89,-75,-50,-18, 18, 50, 75, 89},
        {88, 67, 31,-13,-54,-82,-90,-78,-46, -4, 38, 73, 90, 85, 61, 22,  -22,-61,-85,-90,-73,-38,  4, 46, 78, 90, 82, 54, 13,-31,-67,-88},
        {87, 57,  9,-43,-80,-90,-70,-25, 25, 70, 90, 80, 43, -9,-57,-87,  -87,-57, -9, 43, 80, 90, 70, 25,-25,-70,-90,-80,-43,  9, 57, 87},
        {85, 46,-13,-67,-90,-73,-22, 38, 82, 88, 54, -4,-61,-90,-78,-31,  31, 78, 90, 61,  4,-54,-88,-82,-38, 22, 73, 90, 67, 13,-46,-85},
        {83, 36,-36,-83,-83,-36, 36, 83, 83, 36,-36,-83,-83,-36, 36, 83,  83, 36,-36,-83,-83,-36, 36, 83, 83, 36,-36,-83,-83,-36, 36, 83},
        {82, 22,-54,-90,-61, 13, 78, 85, 31,-46,-90,-67,  4, 73, 88, 38,  -38,-88,-73, -4, 67, 90, 46,-31,-85,-78,-13, 61, 90, 54,-22,-82},
        {80,  9,-70,-87,-25, 57, 90, 43,-43,-90,-57, 25, 87, 70, -9,-80, -80, -9, 70, 87, 25,-57,-90,-43, 43, 90, 57,-25,-87,-70,  9, 80},
        {78, -4,-82,-73, 13, 85, 67,-22,-88,-61, 31, 90, 54,-38,-90,-46, 46, 90, 38,-54,-90,-31, 61, 88, 22,-67,-85,-13, 73, 82,  4,-78},
        {75,-18,-89,-50, 50, 89, 18,-75,-75, 18, 89, 50,-50,-89,-18, 75, 75,-18,-89,-50, 50, 89, 18,-75,-75, 18, 89, 50,-50,-89,-18, 75},
        {73,-31,-90,-22, 78, 67,-38,-90,-13, 82, 61,-46,-88, -4, 85, 54, -54,-85,  4, 88, 46,-61,-82, 13, 90, 38,-67,-78, 22, 90, 31,-73},
        {70,-43,-87,  9, 90, 25,-80,-57, 57, 80,-25,-90, -9, 87, 43,-70, -70, 43, 87, -9,-90,-25, 80, 57,-57,-80, 25, 90,  9,-87,-43, 70},
        {67,-54,-78, 38, 85,-22,-90,  4, 90, 13,-88,-31, 82, 46,-73,-61, 61, 73,-46,-82, 31, 88,-13,-90, -4, 90, 22,-85,-38, 78, 54,-67},
        {64,-64,-64, 64, 64,-64,-64, 64, 64,-64,-64, 64, 64,-64,-64, 64, 64,-64,-64, 64, 64,-64,-64, 64, 64,-64,-64, 64, 64,-64,-64, 64},
        {61,-73,-46, 82, 31,-88,-13, 90, -4,-90, 22, 85,-38,-78, 54, 67, -67,-54, 78, 38,-85,-22, 90,  4,-90, 13, 88,-31,-82, 46, 73,-61},
        {57,-80,-25, 90, -9,-87, 43, 70,-70,-43, 87,  9,-90, 25, 80,-57, -57, 80, 25,-90,  9, 87,-43,-70, 70, 43,-87, -9, 90,-25,-80, 57},
        {54,-85, -4, 88,-46,-61, 82, 13,-90, 38, 67,-78,-22, 90,-31,-73, 73, 31,-90, 22, 78,-67,-38, 90,-13,-82, 61, 46,-88,  4, 85,-54},
        {50,-89, 18, 75,-75,-18, 89,-50,-50, 89,-18,-75, 75, 18,-89, 50, 50,-89, 18, 75,-75,-18, 89,-50,-50, 89,-18,-75, 75, 18,-89, 50},
        {46,-90, 38, 54,-90, 31, 61,-88, 22, 67,-85, 13, 73,-82,  4, 78, -78, -4, 82,-73,-13, 85,-67,-22, 88,-61,-31, 90,-54,-38, 90,-46},
        {43,-90, 57, 25,-87, 70,  9,-80, 80, -9,-70, 87,-25,-57, 90,-43, -43, 90,-57,-25, 87,-70, -9, 80,-80,  9, 70,-87, 25, 57,-90, 43},
        {38,-88, 73, -4,-67, 90,-46,-31, 85,-78, 13, 61,-90, 54, 22,-82, 82,-22,-54, 90,-61,-13, 78,-85, 31, 46,-90, 67,  4,-73, 88,-38},
        {36,-83, 83,-36,-36, 83,-83, 36, 36,-83, 83,-36,-36, 83,-83, 36, 36,-83, 83,-36,-36, 83,-83, 36, 36,-83, 83,-36,-36, 83,-83, 36},
        {31,-78, 90,-61,  4, 54,-88, 82,-38,-22, 73,-90, 67,-13,-46, 85, -85, 46, 13,-67, 90,-73, 22, 38,-82, 88,-54, -4, 61,-90, 78,-31},
        {25,-70, 90,-80, 43,  9,-57, 87,-87, 57, -9,-43, 80,-90, 70,-25, -25, 70,-90, 80,-43, -9, 57,-87, 87,-57,  9, 43,-80, 90,-70, 25},
        {22,-61, 85,-90, 73,-38, -4, 46,-78, 90,-82, 54,-13,-31, 67,-88, 88,-67, 31, 13,-54, 82,-90, 78,-46,  4, 38,-73, 90,-85, 61,-22},
        {18,-50, 75,-89, 89,-75, 50,-18,-18, 50,-75, 89,-89, 75,-50, 18, 18,-50, 75,-89, 89,-75, 50,-18,-18, 50,-75, 89,-89, 75,-50, 18},
        {13,-38, 61,-78, 88,-90, 85,-73, 54,-31,  4, 22,-46, 67,-82, 90, -90, 82,-67, 46,-22, -4, 31,-54, 73,-85, 90,-88, 78,-61, 38,-13},
        {9,-25, 43,-57, 70,-80, 87,-90, 90,-87, 80,-70, 57,-43, 25, -9,  -9, 25,-43, 57,-70, 80,-87, 90,-90, 87,-80, 70,-57, 43,-25,  9},
        {4,-13, 22,-31, 38,-46, 54,-61, 67,-73, 78,-82, 85,-88, 90,-90,  90,-90, 88,-85, 82,-78, 73,-67, 61,-54, 46,-38, 31,-22, 13, -4}
    };

    // save unnecessary multiply with zero
    int last_nz = 0;
    for (int i = nTbS -1; i>=0; i--) {
        if (x[i]) {
            last_nz = i;
            break;
        }
    }

    if (trType == 1) {
        for (int i = 0; i < nTbS; i++) {
            y[i] = 0;
            for (int j = 0; j <= last_nz; j++) {
                y[i] += (int64_t)transMatrix[j][i] * x[j];
            }
        }
    } else {
        for (int i = 0; i < nTbS; i++) {
            y[i] = 0;
            for (int j = 0; j <= last_nz; j++) {
                y[i] += (int64_t)transMatrixCol[j * (1 << (5 - log2floor(nTbS)))][i] * x[j];
            }
        }
    }
}

// see 8.6.4.1 Transformation process for scaled transform coefficients
static int transform_scaled_coeffients(struct sps *sps, struct picture *p,
                                       int xTbY, int yTbY, int nTbS, int cIdx,
                                       int32_t* d, int32_t* r) {
    int bitdepth = (cIdx == 0) ? sps->BitDepthY : sps->BitDepthC;
    struct sps_range_extension *sre = &sps->sps_range_ext;
    int bdShift = MAX(20 - bitdepth,(sre->extended_precision_processing_flag ? 11 : 0));
    int trType = 0;
    if (hevc_get_CuPredMode(sps, p, xTbY, yTbY) == MODE_INTRA && nTbS == 4 && cIdx == 0) {
        trType = 1;
        VDBG(hevc, "trType %d, nTbS %d", trType, nTbS);
        /* the accelerated 4x4 transform in the accl ops is the vp8 butterfly,
         * not the hevc dst-vii, so stay on the scalar implementation */
        idct_4x4_hevc(d, r, sps->BitDepthY,
                      sre->extended_precision_processing_flag);
        return 0;
    }
    VDBG(hevc, "trType %d, nTbS %d", trType, nTbS);

#ifdef __AVX2__
    if (__builtin_cpu_supports("avx2")) {
        if (nTbS == 4) {
            idct_dct2_4x4_hevc_avx2(d, r, bdShift);
            return 0;
        }
        if (nTbS == 8) {
            idct_dct2_8x8_hevc_avx2(d, r, bdShift);
            return 0;
        }
    }
#endif
    // Each (vertical) column of scaled transform coefficients s d[x][y]  is
    // transformed by invoking the one-dimensional transformation process
    int32_t tmp[32];
    int32_t g[32][32];

    for (int x = 0; x < nTbS; x++) {
        for (int y = 0; y < nTbS; y++) {
            tmp[y] = d[x+y*nTbS];
        }
        // invoke 8.6.4.2
        int64_t e[32];
        transformation(nTbS, trType, tmp, e);
        for (int y = 0; y < nTbS; y++) {
            // HEVC spec does NOT clip intermediate transform results
            g[x][y] = (e[y]+64)>>7;
        }
    }

    // Each (horizontal) row of the resulting array g[x][y] is transformed to
    // r[x][y] by invoking the one-dimensional transformation
    for (int y = 0; y < nTbS; y++) {
        int64_t out[32];
        for (int x = 0; x < nTbS; x++) {
            tmp[x] = g[x][y];
        }
        // invoke 8.6.4.2
        transformation(nTbS, trType, tmp, out);
        for (int x = 0; x < nTbS; x++) {
            r[x + y * nTbS] = (int32_t)((out[x] + (1 << (bdShift - 1))) >> bdShift);
        }
    }

    return 0;
}

// 8.6.5 Residual modification process for blocks using a transform bypass
static void
residual_modification_transform_bypass(int mDir, int nTbs, int32_t *r)
{
    if (mDir == 0) { // horizontal direction
        for (int y = 1; y < nTbs; y++) {
            for (int x = 0; x < nTbs; x++) {
                r[x + nTbs * y] += r[x - 1 + nTbs * y];
            }
        }
    } else { // vertical direction
        for (int y = 1; y < nTbs; y++) {
            for (int x = 0; x < nTbs; x++) {
                r[x + nTbs * y] += r[x + nTbs * (y - 1)];
            }
        }
    }
}

// 8.6.6 Residual modification process for transform blocks using cross-component
// prediction
static void
residual_modification_transform_cross_prediction(struct sps *sps,struct cu *cu, int xTbY, int yTbY, int nTbS, int cIdx, int32_t *rY, int32_t* r)
{
    int ResScaleVal = cu->ccp[xTbY][yTbY].ResScaleVal[cIdx];
    for (int y = 0; y < nTbS; y++) {
        for (int x = 0; x < nTbS; x++) {
            r[x + nTbS * y] += (ResScaleVal * ((rY[x + nTbS *y] << sps->BitDepthC) >> sps->BitDepthY)) >> 3;
        }
    }
}


struct quant_pixel {
    int q_y;
    int q_cb;
    int q_cr;
};

// 8.6.1 derivation process for quatization parameters
static struct quant_pixel
quatization_parameters(int xCb, int yCb,
                       struct hevc_param_set *hps,
                       struct slice_segment_header *slice, struct cu *cu,
                       struct picture *p) {

    // See table 8-10, qpc for ChromaArrayType equal to 1
    static const int qpc_from_qpi[] = {
        0,  1,  2,  3,  4,  5,  6,  7,  8,  9,  10, 11, 12, 13, 14, 15, 16, 17,
        18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 29, 30, 31, 32, 33, 33,
        34, 34, 35, 35, 36, 36, 37, 37, 38, 39, 40, 41, 42, 43, 44, 45, 46, 47,
        48, 49, 50, 51
    };

    struct pps *pps = hps->pps[slice->slice_pic_parameter_set_id];
    struct sps *sps = hps->sps[pps->pps_seq_parameter_set_id];

    struct trans_tree *tt = &cu->tt;
    int qPY_prev, qPY_pred;
    static int last_xQg = -1, last_yQg = -1;
    static struct quant_pixel last_q;
    static struct quant_pixel prev_q;

    bool first_quant_group_in_slice = false;
    bool first_quant_group_in_tile = false;
    bool first_quant_group_in_row = false;

    // see 7-54, SliceQpY should be in the range of [-QpBdOffsetY, +51]
    int SliceQpY = pps->init_qp_minus26 + 26 + slice->slice_qp_delta;
    int xQg = xCb - (xCb & ((1 << slice->Log2MinCuQpDeltaSize) - 1));
    int yQg = yCb - (yCb & ((1 << slice->Log2MinCuQpDeltaSize) - 1));

    if (xQg == last_xQg && yQg == last_yQg) {
        VDBG(hevc, "last q %d (%d, %d)", last_q.q_y, xQg, yQg);
    } else {
        last_xQg = xQg;
        last_yQg = yQg;
        prev_q = last_q;
    }
    // struct tu *tu = &tt->tus[tt->tu_num-1];

    int firstCtbaddrRs = slice->slice_segment_address;
    int xSinSlice = sps->CtbSizeY * (firstCtbaddrRs % sps->PicWidthInCtbsY);
    int ySinSlice = sps->CtbSizeY * (firstCtbaddrRs / sps->PicWidthInCtbsY);
    if (xSinSlice == xQg && ySinSlice == yQg) {
        first_quant_group_in_slice = true;
    }
    VDBG(hevc, "first qg (%d %d) %d", xSinSlice, ySinSlice,
         first_quant_group_in_slice);
    if (xQg == 0 && (yQg & ((1<<sps->CtbLog2SizeY)-1))==0) {
        first_quant_group_in_row = true;
    }
    if (pps->tiles_enabled_flag) {
        if ((xQg & (sps->CtbSizeY-1)) == 0 &&
            (yQg & (sps->CtbSizeY-1)) == 0) {
            //FIXME
            first_quant_group_in_tile = true;
        }
    }

    VDBG(hevc, "first qg %d %d %d (%d, %d)", first_quant_group_in_slice,
         first_quant_group_in_tile, first_quant_group_in_row, xCb, yCb);
    if (first_quant_group_in_slice || first_quant_group_in_tile ||
        (first_quant_group_in_row &&
         (pps->entropy_coding_sync_enabled_flag == 1))) {
        qPY_prev = SliceQpY;
    } else {
        qPY_prev = prev_q.q_y;
    }
    VDBG(hevc, "xQg, yQg(%d, %d) qPY_prev %d, MinTbLog2SizeY %d", xQg,
         yQg, qPY_prev, sps->MinTbLog2SizeY);
    bool availableA = hevc_process_zscan_order_block_availablity(slice, hps, xCb,
                                                            yCb, xQg - 1, yQg);
    int qPY_A = 0, qPY_B = 0;
    // int CtbAddrInRs = 
    // (xQg >> sps->CtbLog2SizeY) + (yQg >> sps->CtbLog2SizeY) * sps->PicWidthInCtbsY;
    // int CtbAddrInTs = pps->CtbAddrRsToTs[CtbAddrInRs];
    // int CtbAddrInTs = p->ctus[p->ctu_num - 1]->CtbAddrInTs;
    int CtbAddrInTs =
        hevc_get_ctu(sps, p, xQg >> sps->CtbLog2SizeY, yQg >> sps->CtbLog2SizeY)
            ->CtbAddrInTs;

    int xTmp = (xQg - 1) >> sps->MinTbLog2SizeY;
    int yTmp = yQg >> sps->MinTbLog2SizeY;
    if (availableA == true) {
        int minTbAddrA = pps->MinTbAddrZs[xTmp][yTmp];
        int ctbAddrA = minTbAddrA >> (2 * (sps->CtbLog2SizeY - sps->MinTbLog2SizeY));
        if ( ctbAddrA == CtbAddrInTs) {
            qPY_A = hevc_get_qpy(sps, p, xQg - 1, yQg); // qpy of (xQg - 1, yQg)
        } else {
            qPY_A = qPY_prev;
        }
    } else {
        qPY_A = qPY_prev;
    }
    bool availableB = hevc_process_zscan_order_block_availablity(slice, hps, xCb,
                                                            yCb, xQg, yQg - 1);
    xTmp = (xQg) >> sps->MinTbLog2SizeY;
    yTmp = (yQg - 1) >> sps->MinTbLog2SizeY;
    if (availableB == true) {
        int minTbAddrB = pps->MinTbAddrZs[xTmp][yTmp];
        int ctbAddrB = minTbAddrB >> (2 * (sps->CtbLog2SizeY - sps->MinTbLog2SizeY));
        if(ctbAddrB == CtbAddrInTs) {
            VDBG(hevc, "ctbAddrB %d, (%d, %d)", ctbAddrB,
                 xQg >> sps->MinCbLog2SizeY, (yQg -1) >> sps->MinCbLog2SizeY);
            qPY_B = hevc_get_qpy(sps, p, xQg, yQg - 1); // qpy of (xQg, yQg-1)
        } else {
            qPY_B = qPY_prev;
        }
    } else {
        qPY_B = qPY_prev;
    }
    qPY_pred = (qPY_A + qPY_B + 1) >> 1;
    VDBG(hevc,
         "avalaibleA %d, avalaibleB %d, qPY_A %d, qPY_B %d, qpy_pred %d, "
         "QpBdOffsetY %d",
         availableA, availableB, qPY_A, qPY_B, qPY_pred, sps->QpBdOffsetY);
    int qPcb = 0, qPcr = 0;
    int Qpy = clip3(-sps->QpBdOffsetY, 51, qPY_pred + slice->CuQpDeltaVal);
    VDBG(hevc, "Qpy %d, CuQpDeltaVal %d, log2CbSize %d, %d", Qpy,
         slice->CuQpDeltaVal, cu->log2CbSize, sps->CtbLog2SizeY);

    hevc_set_qpy(sps, p, xCb, yCb, cu->log2CbSize, Qpy);
    int Qp_Y = Qpy + sps->QpBdOffsetY;
    int Qp_Cb = 0;
    int Qp_Cr = 0;
    if (sps->ChromaArrayType != 0) {
        VDBG(hevc, "tu_residual_act_flag %d, Qp_Y %d, CuQpDeltaVal %d, "
             "CuQpOffsetCb %d, CuQpOffsetCr %d",
             tt->tu_residual_act_flag[xCb - tt->xT0][yCb - tt->yT0], Qp_Y,
             slice->CuQpDeltaVal, cu->CuQpOffsetCb, cu->CuQpOffsetCr);
        if (tt->tu_residual_act_flag[xCb - tt->xT0][yCb-tt->yT0] == 0) {
            qPcb = clip3(-sps->QpBdOffsetC, 57,
                         Qpy + pps->pps_cb_qp_offset +
                             slice->slice_cb_qp_offset + cu->CuQpOffsetCb);
            qPcr = clip3(-sps->QpBdOffsetC, 57,
                         Qpy + pps->pps_cr_qp_offset +
                             slice->slice_cr_qp_offset + cu->CuQpOffsetCr);
            VDBG(hevc,
                 "qPiCb %d, qPiCr %d, pps_cb_qp_offset %d slice_cb_qp_offset %d",
                 qPcb, qPcr, pps->pps_cb_qp_offset, slice->slice_cb_qp_offset);
        } else {
            int PpsActQpOffsetCb =
                    pps->pps_scc_ext.pps_act_cb_qp_offset_plus5 - 5;
            int PpsActQpOffsetCr =
                    pps->pps_scc_ext.pps_act_cr_qp_offset_plus3 - 3;

            qPcb = clip3(-sps->QpBdOffsetC, 57,
                         Qpy + PpsActQpOffsetCb +
                             slice->slice_act_cb_qp_offset + cu->CuQpOffsetCb);
            qPcr = clip3(-sps->QpBdOffsetC, 57,
                         Qpy + PpsActQpOffsetCr +
                             slice->slice_act_cr_qp_offset + cu->CuQpOffsetCr);
        }
        if (sps->ChromaArrayType == 1) {
            /* ITU-T H.265 8.6.1: the QPc lookup table is indexed by a qPi
             * clipped to 0..57; with a QpBdOffsetC the value can be
             * negative before clipping. */
            qPcb = qpc_from_qpi[clip3(0, 57, qPcb)];
            qPcr = qpc_from_qpi[clip3(0, 57, qPcr)];
        } else {
            qPcb = MIN(qPcb, 51);
            qPcr = MIN(qPcr, 51);
        }
        Qp_Cb = qPcb + sps->QpBdOffsetC;
        Qp_Cr = qPcr + sps->QpBdOffsetC;
    }
    last_q.q_y = Qpy;
    last_q.q_cb = qPcb;
    last_q.q_cr = qPcr;
    VDBG(hevc, "qp (%d, %d, %d)", Qp_Y, Qp_Cb, Qp_Cr);

    struct quant_pixel ret_q = {
        .q_y = Qp_Y,
        .q_cb = Qp_Cb,
        .q_cr = Qp_Cr,
    };
    return ret_q;
}

// see 8.6.2 Scaling and transformation process
static int scale_and_transform(struct cu *cu, int transform_skip_flag,
                              struct hevc_param_set *hps,
                              struct slice_segment_header *slice, int xTbY, int yTbY,
                              int cIdx, int nTbS, int32_t* r, struct picture *p) {

    struct pps *pps = hps->pps[slice->slice_pic_parameter_set_id];
    struct sps *sps = hps->sps[pps->pps_seq_parameter_set_id];

    int qP;
    int PpsActQpOffsetY = pps->pps_scc_ext.pps_act_y_qp_offset_plus5 - 5;
    /* 8.6.1 is invoked at the coding block, not the transform block: a
     * 64x64 CU holds four 32x32 TUs, and keying the CU sized QP store and
     * the quantization group on a TU corner stamps the CU's QP over the
     * neighbouring area (and off the end of the map at the picture edge) */
    struct quant_pixel q = quatization_parameters(cu->x0, cu->y0, hps, slice, cu, p);
    struct trans_tree *tt = &cu->tt;
    // see 8-291, 8-292
    if (cIdx == 0) {
        qP = clip3(0, 51 + sps->QpBdOffsetY,
                   q.q_y + (tt->tu_residual_act_flag[xTbY-tt->xT0][yTbY-tt->yT0]
                                ? PpsActQpOffsetY + slice->slice_act_y_qp_offset
                                : 0));
    } else if (cIdx == 1) {
        qP = q.q_cb;
    } else {
        qP = q.q_cr;
    }
    VDBG(hevc, "(%d, %d) qP %d, transform_skip_flag %d, cu_transquant_bypass_flag %d",
         xTbY, yTbY, qP, transform_skip_flag, cu->cu_transquant_bypass_flag);
    // int bitdepth = (cIdx == 0) ? sps->BitDepthY : sps->BitDepthC;
    
    int rotateCoeffs = 0;

    if (sps->sps_range_ext.transform_skip_rotation_enabled_flag == 1 &&
        nTbS == 4 && hevc_get_CuPredMode(sps, p, xTbY, yTbY) == MODE_INTRA) {
        rotateCoeffs = 1;
    }

    if (cu->cu_transquant_bypass_flag == 1) {
        for (int y = 0; y < nTbS; y++) {
            for (int x = 0; x < nTbS; x++) {
                //see 8-297
                if (rotateCoeffs == 1) {
                    r[x+y*nTbS] = tt->TransCoeffLevel[cIdx][xTbY + nTbS - x - 1 - tt->xT0]
                                                 [yTbY + nTbS - y - 1 - tt->yT0];
                } else {
                    r[x + y * nTbS] =
                        tt->TransCoeffLevel[cIdx][xTbY + x - tt->xT0]
                                           [yTbY + y - tt->yT0];
                }
            }
        }
    } else {
        int tsShift = 5 + log2floor(nTbS);
        int32_t d[32*32];

        // step 1, invoke 8.6.3
        scale_transform_coefficients(sps, cu, slice, p, transform_skip_flag, xTbY, yTbY, nTbS,
                                     cIdx, qP, d);
        // step 2
        if (transform_skip_flag == 1) {
            for (int y = 0; y < nTbS; y++) {
                for (int x = 0; x < nTbS; x++) {
                    /* residuals are signed: the spec's << is a multiply */
                    r[x + y*nTbS] =
                        (rotateCoeffs ? d[nTbS - x - 1 + (nTbS - y - 1)*nTbS] : d[x+y*nTbS]) * (1 << tsShift);
                }
            }
        } else {
            // invoke 8.6.4
            transform_scaled_coeffients(sps, p, xTbY, yTbY, nTbS, cIdx, d, r);
        }
        // step 3, move this step in transform_scaled_coeffients so int16 array
        // can hold the right value range
        //  for (int y = 0; y < nTbS; y++) {
        //      for (int x = 0; x < nTbS; x++) {
        //          r[x + y * nTbS] =
        //              (r[x + y * nTbS] + (1 << (bdShift - 1))) >> bdShift;
        //      }
        //  }

    }

    return 0;
}
#define Clip1Y(x) clip3(0, (1 << sps->BitDepthY) - 1, (x))
#define Clip1C(x) clip3(0, (1 << sps->BitDepthC) - 1, (x))
// 8.6.7
static void
construct_pic_pior_to_filtering(struct sps *sps, int xCurr, int yCurr, int nCurrSw, int nCurrSh,
                                int cIdx, int16_t *predSamples, int32_t *resSamples,
                                int16_t *recSamples, int stride) {
    if (cIdx == 0) {
        for (int i = 0; i < nCurrSw; i++) {
            for (int j = 0; j < nCurrSh; j++) {
                recSamples[xCurr + i + stride * (yCurr + j)] = Clip1Y(
                    predSamples[i + j * nCurrSw] + resSamples[i + j * nCurrSw]);
            }
        }
    } else {
        for (int i = 0; i < nCurrSw; i++) {
            for (int j = 0; j < nCurrSh; j++) {
                recSamples[xCurr + i + stride * (yCurr + j)] = Clip1C(
                    predSamples[i + j * nCurrSw] + resSamples[i + j * nCurrSw]);
            }
        }
    }
}

// 8.4.4.2.2
static void reference_sample_substitution(struct sps *sps, int16_t *left,
                                          int16_t *top, int nTbS, int cIdx,
                                          int unavailable, int8_t *unavaibleL,
                                          int8_t *unavaibleT) {

    // so bitDepth - 1 should use 15bit at most which a int16_t could hold
    int bitDepth = (cIdx == 0) ? sps->BitDepthY : sps->BitDepthC;
    VDBG(hevc, "unavailable %d, %d", unavailable, 4 * nTbS + 1);
    if (unavailable == 4*nTbS + 1) {
        for (int i = 0; i < nTbS * 2; i++) {
            left[i] = 1 << (bitDepth - 1);
        }
        for (int i = -1; i < nTbS * 2; i++) {
            top[i] = 1 << (bitDepth - 1);
        }
    } else {
        VDBG(hevc, "unavaibleL");
#ifndef NDEBUG
        for (int i = 0; i < 2 * nTbS; i++) {
            vlog(VLOG_DEBUG, vlog_hevc, "%x ", unavaibleL[i]);
        }
        vlog(VLOG_DEBUG, vlog_hevc, "\n");
        VDBG(hevc, "unavaibleT: %x", unavaibleT[-1]);
        for (int i = 0; i < 2 * nTbS; i++) {
            vlog(VLOG_DEBUG, vlog_hevc, "%x ", unavaibleT[i]);
        }
        vlog(VLOG_DEBUG, vlog_hevc, "\n");
#endif
        if (unavaibleL[nTbS * 2 - 1]) {
            int y;
            for (y = nTbS*2-1; y >= 0; y--) {
                if (unavaibleL[y] == 0) {
                    left[nTbS*2-1] = left[y];
                    break;
                }
            }
            if (y < 0) {
                for (int x = -1; x < nTbS * 2; x++) {
                    if (unavaibleT[x] == 0) {
                        left[nTbS*2-1] = top[x];
                        break;
                    }
                }
            }
        }

        for (int y = nTbS * 2 - 2; y >= 0; y--) {
            if (unavaibleL[y]) {
                left[y] = left[y + 1];
            }
        }
        if (unavaibleT[-1]) {
            top[-1] = left[0];
        }
        for (int x = 0; x < nTbS * 2; x++) {
            if (unavaibleT[x]) {
                top[x] = top[x-1];
            }
        }
    }
    // now all samples are marked as "available"
#ifndef NDEBUG
    VDBG(hevc, "left: %d", 2 * nTbS);
    for (int i = 0; i < 2 * nTbS; i++) {
        vlog(VLOG_DEBUG, vlog_hevc, "%x ", left[i]);
    }
    vlog(VLOG_DEBUG, vlog_hevc, "\n");
    VDBG(hevc, "top: %x", top[-1]);
    for (int i = 0; i < 2 * nTbS; i++) {
        vlog(VLOG_DEBUG, vlog_hevc, "%x ", top[i]);
    }
    vlog(VLOG_DEBUG, vlog_hevc, "\n");
#endif
}

//8.4.4.2.3
static void
filtering_neighbouring_samples(struct sps *sps, int predModeIntra, int cIdx, int nTbS, int16_t* left, int16_t *top)
{

    const int intraHorVerDistThres[] = {7, 1, 0};
    int filterFlag = -1;
    if (predModeIntra == INTRA_DC || nTbS == 4) {
        filterFlag = 0;
    } else {
        int minDistVerHor = MIN(ABS(predModeIntra-26), ABS(predModeIntra-10));
        if (minDistVerHor > intraHorVerDistThres[log2floor(nTbS/8)]) {
            filterFlag = 1;
        } else {
            filterFlag = 0;
        }
    }
    VDBG(hevc, "predModeIntra %d, filterFlag %d, %d", predModeIntra,
         filterFlag, log2floor(nTbS / 8));
    if (filterFlag == 1) {
        int biIntFlag = 0;
        if (sps->strong_intra_smoothing_enabled_flag == 1 && cIdx == 0 &&
            nTbS == 32 &&
            ABS(top[-1] + top[nTbS * 2 - 1] - 2 * top[nTbS - 1]) <
                (1 << (sps->BitDepthY - 5)) &&
            ABS(top[-1] + left[nTbS * 2 - 1] - 2 * left[nTbS - 1]) <
                (1 << (sps->BitDepthY - 5))) {
            biIntFlag = 1;
        }

        int16_t fleft[64];
        int16_t mftop[65];
        assert(nTbS <= 32);
        int16_t *ftop = mftop + 1;
        if (biIntFlag == 1) {
            ftop[-1] = top[-1];
            for (int y = 0; y < 63; y++) {
                fleft[y] = (top[-1] * (63 - y) + (y + 1) * left[63] + 32) >> 6;
            }
            fleft[63] = left[63];
            for (int x = 0; x < 63; x++) {
                ftop[x] = (top[-1] * (63 - x) + (x + 1) * top[63] + 32) >> 6;
            }
            ftop[63] = top[63];
            memcpy(top - 1, mftop, 65 * sizeof(int16_t));
            memcpy(left, fleft, 64 * sizeof(int16_t));
        } else {
            ftop[-1] = (left[0] + 2 * top[-1] + top[0] + 2) >> 2;
            fleft[0] = (left[1] + 2 * left[0] + top[-1] + 2) >> 2;
            for (int y = 1; y < nTbS * 2 - 1; y++) {
                fleft[y] = (left[y + 1] + 2 * left[y] + left[y - 1] + 2) >> 2;
            }
            fleft[nTbS * 2 - 1] = left[nTbS * 2 - 1];
            for (int x = 0; x < nTbS * 2 - 1; x++) {
                ftop[x] = (top[x - 1] + 2 * top[x] + top[x + 1] + 2) >> 2;
            }
            ftop[nTbS * 2 - 1] = top[nTbS * 2 - 1];
            memcpy(top - 1, mftop, (nTbS * 2 + 1) * sizeof(int16_t));
            memcpy(left, fleft, nTbS * 2 * sizeof(int16_t));
        }
    }
#ifndef NDEBUG
    VDBG(hevc, "filtering left: ");
    for (int i = 0; i < 2*nTbS; i++) {
        vlog(VLOG_DEBUG, vlog_hevc, "%x ", left[i]);
    }
    vlog(VLOG_DEBUG, vlog_hevc, "\n");
    VDBG(hevc, "filtering top: %x", top[-1]);
    for (int i = 0; i < 2*nTbS; i++) {
        vlog(VLOG_DEBUG, vlog_hevc, "%x ", top[i]);
    }
    vlog(VLOG_DEBUG, vlog_hevc, "\n");
#endif
}

// see 8.4.4.2.7
static void decode_palette_mode(struct hevc_param_set *hps,
                                struct slice_segment_header *slice,
                                struct cu *cu, int xCb,
                                int yCb, int cIdx, int nCbSX, int nCbSY,
                                int16_t *recSamples, struct picture *p) {

    struct pps *pps = hps->pps[slice->slice_pic_parameter_set_id];
    struct sps *sps = hps->sps[pps->pps_seq_parameter_set_id];

    // struct trans_tree *tt = &cu->tt;
    int nSubWidth, nSubHeight;
    if (cIdx == 0) {
        nSubWidth = 1;
        nSubHeight = 1;
    }
    else {
        nSubWidth = sps->SubWidthC;
        nSubHeight = sps->SubHeightC;
    }
    for (int y = 0; y < nCbSY; y++) {
        for (int x = 0; x < nCbSX; x++) {
            int xL = cu->pc[xCb][yCb]->palette_transpose_flag ? y * nSubHeight
                                                              : x * nSubWidth;
            int yL = cu->pc[xCb][yCb]->palette_transpose_flag ? x * nSubWidth
                                                              : y * nSubHeight;
            int bIsEscapeSample = 0;
            if ((int)cu->PaletteIndexMap[xCb + xL - xCb][yCb + yL - yCb] ==
                    cu->pc[xCb][yCb]->MaxPaletteIndex &&
                cu->pc[xCb][yCb]->palette_escape_val_present_flag == 1) {
                bIsEscapeSample = 1;
            }
            if (!bIsEscapeSample) {
                recSamples[x + nCbSX * y] =
                    slice->ppe
                        .PredictorPaletteEntries[cIdx]
                                                [cu->PaletteIndexMap[xL][yL]];
            } else if (cu->cu_transquant_bypass_flag == 1) {
                recSamples[x + nCbSX *y] = cu->PaletteEscapeVal[cIdx][xL][yL];
            } else {
                //invoke 8.6.1
                struct quant_pixel qp =
                    quatization_parameters(xCb, yCb, hps, slice, cu, p);
                int qP = (cIdx == 0) ? MAX(0, qp.q_y)
                             : (cIdx == 1 ? MAX(0, qp.q_cb) : MAX(0, qp.q_cr));
                int bitDepth = (cIdx == 0)
                                   ? (sps->BitDepthY)
                                   : (sps->BitDepthC);
                const int levelScale[] = {40, 45, 51, 57, 64, 72};
                int tmpVal = ((cu->PaletteEscapeVal[cIdx][xL][yL] * levelScale[qP % 6]) << ((qP / 6) + 32)) >> 6;
                recSamples[x + nCbSX*y] = clip3(0, (1 << bitDepth) - 1, tmpVal);
            }
        }
    }
#if 0
    // called in parsing process
    // see 8-79
    int numComps = ( sps->ChromaArrayType == 0 ) ? 1 : 3;
    for (int i = 0; i < CurrentPaletteSize; i++ ) {
        for( cIdx = 0; cIdx < numComps; cIdx++ ) {
            newPredictorPaletteEntries[cIdx][i] = CurrentPaletteEntries[cIdx][i];
        }
    }

    int newPredictorPaletteSize = CurrentPaletteSize;
    for (int i = 0; i < PredictorPaletteSize && newPredictorPaletteSize < PaletteMaxPredictorSize; i++ ){
        if( !PalettePredictorEntryReuseFlags[i]) {
            for( cIdx = 0; cIdx < numComps; cIdx++) {
                newPredictorPaletteEntries[cIdx][newPredictorPaletteSize] =
                    PredictorPaletteEntries[cIdx][i];
            }
            newPredictorPaletteSize++;
        }
    }
    for (cIdx = 0; cIdx < numComps; cIdx++) {
        for (int i = 0; i < newPredictorPaletteSize; i++) {
            PredictorPaletteEntries[cIdx][i] =
                newPredictorPaletteEntries[cIdx][i];
        }
    }
    PredictorPaletteSize = newPredictorPaletteSize;
#endif
}

// 8.4.4.2.1
/**
 * The function performs intra-sample prediction for a given coding unit in a video slice, using
 * neighboring samples and various prediction modes.
 * 
 * @param slice A pointer to the slice segment header structure.
 * @param hps A structure containing the HEVC parameter set information.
 * @param cu A structure representing a coding unit in the HEVC (High Efficiency Video Coding)
 * standard. It contains information about the coding mode, prediction mode, and other parameters for a
 * specific block in the video frame.
 * @param xTbCmp The variable `xTbCmp` represents the x-coordinate of the current coding unit (CU) in
 * the component (luma or chroma) being processed. It is used to calculate the x-coordinate of
 * neighboring CUs for intra-sample prediction.
 * @param yTbCmp The parameter `yTbCmp` represents the vertical position of the current coding unit
 * (CU) in terms of the number of transform blocks (Tb) for the Y component. It is used to calculate
 * the vertical position of neighboring CUs for intra-sample prediction.
 * @param predModeIntra The parameter "predModeIntra" represents the prediction mode for intra coding.
 * It determines the type of intra prediction used for encoding a particular block. The possible values
 * for "predModeIntra" are:
 * @param nTbS The parameter "nTbS" represents the size of the coding unit (CU) in terms of the number
 * of transform blocks (Tb) in each dimension. It is used to determine the number of iterations in the
 * for loops that iterate over the transform blocks in the CU.
 * @param cIdx The parameter "cIdx" represents the chroma component index. It is used to determine the
 * position of the current chroma component within the picture. If cIdx is 0, it means the current
 * component is the luma component (Y). If cIdx is 1 or 2,
 * @param predSamples A pointer to the array where the predicted samples will be stored.
 * @param stride The `stride` parameter represents the number of bytes between the start of each row in
 * the `predSamples` array. It is used to calculate the memory offset for accessing the prediction
 * samples in the `dst` array.
 */
static void intra_sample_prediction(struct slice_segment_header *slice,
                                    struct hevc_param_set *hps, struct cu *cu,
                                    int xTbCmp, int yTbCmp, int predModeIntra,
                                    int nTbS, int cIdx, int16_t *predSamples,
                                    struct picture *p) {

    struct pps *pps = hps->pps[slice->slice_pic_parameter_set_id];
    struct sps *sps = hps->sps[pps->pps_seq_parameter_set_id];

    int unavaible = 0;
    int8_t unavaibleL[64] = {0}, unavaibleA[65] = {0};
    int8_t *unavaibleT = unavaibleA + 1;
    int16_t left_default[64] = {0};
    int16_t top_default[65] = {0};
    int16_t *top = top_default + 1;
    int16_t *left = left_default;
    // int16_t *dst = (cIdx == 0) ? p->Y: ((cIdx == 1) ? p->U : p->V);
    int16_t *dst = (cIdx == 0) ? p->pixel: ((cIdx == 1) ? p->pixel + p->u_offset : p->pixel + p->v_offset);
    int stride = (cIdx == 0) ? p->y_stride : p->uv_stride;

    int xTbY = (cIdx == 0) ? xTbCmp : xTbCmp * sps->SubWidthC;
    int yTbY = (cIdx == 0) ? yTbCmp : yTbCmp * sps->SubHeightC;
    int yNbCmp = yTbCmp - 1;
    int yNbY = (cIdx == 0) ? yNbCmp : yNbCmp * sps->SubHeightC;
    int xNbCmp;
    int xNbY;
    for (int x = -1; x < nTbS * 2; x++) {
        xNbCmp = xTbCmp + x;
        xNbY = (cIdx == 0) ? xNbCmp : xNbCmp * sps->SubWidthC;
        bool availableN = hevc_process_zscan_order_block_availablity(
            slice, hps, xTbY, yTbY, xNbY, yNbY);

        if (availableN == false || (hevc_get_CuPredMode(sps, p, xNbY,yNbY) != MODE_INTRA &&
                                    pps->constrained_intra_pred_flag == 1)) {
            // mark unavaible;
            unavaible ++;
            unavaibleT[x] = 1;
        } else {
            top[x] = dst[xNbCmp + yNbCmp*stride];
        }
    }
    xNbCmp = xTbCmp - 1;
    xNbY = (cIdx == 0) ? xNbCmp : xNbCmp * sps->SubWidthC;
    for (int y = 0; y < nTbS*2; y++) {
        yNbCmp = yTbCmp + y;
        yNbY = (cIdx == 0) ? yNbCmp : yNbCmp * sps->SubHeightC;
        bool availableN = hevc_process_zscan_order_block_availablity(
            slice, hps, xTbY, yTbY, xNbY, yNbY);
        if (availableN == false ||
            (hevc_get_CuPredMode(sps, p, xNbY, yNbY) != MODE_INTRA &&
             pps->constrained_intra_pred_flag == 1)) {
            // mark unavaible;
            unavaible++;
            unavaibleL[y] = 1;
        } else {
            left[y] = dst[xNbCmp + yNbCmp * stride];
        }
    }
#ifndef NDEBUG
    VDBG(hevc, "from image left: %d", 2 * nTbS);
    for (int i = 0; i < 2 * nTbS; i++) {
        vlog(VLOG_DEBUG, vlog_hevc, "%x ", left[i]);
    }
    vlog(VLOG_DEBUG, vlog_hevc, "\n");
    VDBG(hevc, "from image top: %x", top[-1]);
    for (int i = 0; i < 2 * nTbS; i++) {
        vlog(VLOG_DEBUG, vlog_hevc, "%x ", top[i]);
    }
    vlog(VLOG_DEBUG, vlog_hevc, "\n");
#endif
    if (unavaible > 0 && predModeIntra != INTRA_SINGLE) {
        // 8.4.4.2.2 invoked
        reference_sample_substitution(sps, left, top, nTbS, cIdx, unavaible,
                                      unavaibleL, unavaibleT);
    }

    if (sps->sps_range_ext.intra_smoothing_disabled_flag == 0 &&
        (cIdx == 0 || sps->ChromaArrayType == 3)) {
        // 8.4.4.2.3 invoked
        filtering_neighbouring_samples(sps, predModeIntra, cIdx, nTbS, left, top);
    }
    if (predModeIntra == INTRA_PLANAR) {
        hevc_intra_planar((uint16_t *)predSamples, (uint16_t *)left,
                          (uint16_t *)top, nTbS, nTbS);
    } else if (predModeIntra == INTRA_DC) {
        hevc_intra_DC((uint16_t *)predSamples, (uint16_t *)left,
                      (uint16_t *)top, nTbS, nTbS, cIdx,
                      sps->sps_scc_ext.intra_boundary_filtering_disabled_flag);
    } else {
        int disableIntraBoundaryFilter = 0;
        if (sps->sps_scc_ext.intra_boundary_filtering_disabled_flag==1 ) {
            disableIntraBoundaryFilter= 1;
        } else if (sps->sps_range_ext.implicit_rdpcm_enabled_flag == 1 &&
            cu->cu_transquant_bypass_flag == 1) {
            disableIntraBoundaryFilter = 1;
        }
        hevc_intra_angular((uint16_t *)predSamples, (uint16_t *)left,
                           (uint16_t *)top, nTbS, nTbS, cIdx, predModeIntra,
                           disableIntraBoundaryFilter,
                           sps->BitDepthY);
    }
#ifndef NDEBUG
    VDBG(hevc, "predication %d (%d, %d)-(%d, %d) %d", nTbS, xTbCmp, yTbCmp,
         xTbY, yTbY, predModeIntra);
    for (int j = 0; j < nTbS; j++) {
        for (int i = 0; i < nTbS; i++) {
            vlog(VLOG_DEBUG, vlog_hevc, " %x", predSamples[i + j * nTbS]);
        }
        vlog(VLOG_DEBUG, vlog_hevc, "\n");
    }
#endif
}

// 8.4.4.1, resSamplesRec is the reconstructed residual samples
void decode_intra_block(struct slice_segment_header *slice, struct cu *cu,
                        struct hevc_param_set *hps, int xTb0, int yTb0,
                        int log2TrafoSize, int trafoDepth, int predModeIntra,
                        int cIdx, int controlParaAct, struct picture *p) {
    int xTbY, yTbY;

    struct pps *pps = hps->pps[slice->slice_pic_parameter_set_id];
    struct sps *sps = hps->sps[pps->pps_seq_parameter_set_id];

    xTbY = (cIdx == 0) ? xTb0 : xTb0 * sps->SubWidthC;
    yTbY = (cIdx == 0) ? yTb0 : yTb0 * sps->SubHeightC;
    int splitFlag = 0;
    int split_transform_flag = hevc_get_split_transform_flag(sps, p, xTbY, yTbY, trafoDepth);
    if (cIdx == 0) {
        splitFlag = split_transform_flag;
    } else if (split_transform_flag == 1 && log2TrafoSize > 2) {
        splitFlag = 1;
    }

    if (splitFlag == 1) {
        int xTb1, yTb1;
        if (cIdx == 0 || sps->ChromaArrayType != 2) {
            xTb1 = xTb0 + (1 << (log2TrafoSize - 1));
            yTb1 = yTb0 + (1 << (log2TrafoSize - 1));
        } else {
            xTb1 = xTb0 + (1 << (log2TrafoSize - 1));
            yTb1 = yTb0 + (2 << (log2TrafoSize - 1));
        }
        decode_intra_block(slice, cu, hps, xTb0, yTb0, log2TrafoSize - 1, trafoDepth + 1,
                            predModeIntra, cIdx, controlParaAct, p);
        decode_intra_block(slice, cu, hps, xTb1, yTb0, log2TrafoSize - 1,
                           trafoDepth + 1, predModeIntra, cIdx, controlParaAct,
                           p);
        decode_intra_block(slice, cu, hps, xTb0, yTb1, log2TrafoSize - 1,
                           trafoDepth + 1, predModeIntra, cIdx, controlParaAct,
                           p);
        decode_intra_block(slice, cu, hps, xTb1, yTb1, log2TrafoSize - 1,
                           trafoDepth + 1, predModeIntra, cIdx, controlParaAct,
                           p);
    } else {
        for (int blkIdx = 0; blkIdx <=((cIdx > 0 && sps->ChromaArrayType == 2) ? 1 : 0); blkIdx++) {
            int nTbS = 1 << log2TrafoSize;
            int yTbOffset = blkIdx * nTbS;
            int yTbOffsetY = yTbOffset * sps->SubHeightC;
            int residualDpcm = 0;
            int16_t predSamples[64 * 64];
            int32_t resSamples[32*32] = {0};
            struct trans_tree *tt = &cu->tt;
            int transform_skip_flag =
                tt->transform_skip_flag[cIdx][xTbY-tt->xT0][yTbY + yTbOffsetY- tt->yT0];

            // step 4
            if (controlParaAct != 2) {
                if (sps->sps_range_ext.implicit_rdpcm_enabled_flag == 1 &&
                    (transform_skip_flag == 1 ||
                    cu->cu_transquant_bypass_flag == 1) &&
                    (predModeIntra == 10 || predModeIntra == 26)) {
                    residualDpcm = 1;
                }
            }

            if (controlParaAct != 1) {
                // step 5, invoke 8.4.4.2.1
                intra_sample_prediction(slice, hps, cu, xTb0, yTb0 + yTbOffsetY,
                                        predModeIntra, nTbS, cIdx, predSamples,
                                        p);
            }
            if (controlParaAct != 2) {
                if (tt->numSigCoeff[cIdx] != 0) {
                    // step 6,  8.6.2
                    scale_and_transform(cu, transform_skip_flag,
                                    hps, slice, xTbY, yTbY + yTbOffsetY,
                                    cIdx, nTbS, resSamples, p);

                    //step 7
                    VDBG(hevc, "residualDpcm %d", residualDpcm);
                    if (residualDpcm == 1) {
                        // 8.6.5 directional residual modification
                        residual_modification_transform_bypass(predModeIntra / 26, nTbS,
                                                            resSamples);
                    }
                    //step 8
                    if (pps->pps_range_ext.cross_component_prediction_enabled_flag == 1 &&
                        sps->ChromaArrayType == 3 && cIdx != 0) {
                        //  8.6.6 residual modification process
                        residual_modification_transform_cross_prediction(
                            sps, cu, xTbY, yTbY, nTbS, cIdx, resSamples,
                            resSamples);
                    }
                }
            }
            // step 9
            // int16_t *dst = (cIdx == 0) ? p->Y : (cIdx == 1 ? p->U : p->V);
            int16_t *dst = (cIdx == 0) ? p->pixel: ((cIdx == 1) ? p->pixel + p->u_offset : p->pixel + p->v_offset);
            int stride = (cIdx == 0) ? p->y_stride : p->uv_stride;
            int xTbInCb, yTbInCb;
            if (controlParaAct != 0) {
                int nCbS = 1 << (log2TrafoSize + trafoDepth);
                xTbInCb = xTb0 & (nCbS - 1);
                yTbInCb = yTb0 & (nCbS - 1);
            }
            // step 10
            if (controlParaAct == 2) {
                for (int y = 0; y < nTbS; y++) {
                    for (int x = 0; x < nTbS; x++) {
                        resSamples[x + nTbS * y] =
                            dst[x + xTbInCb + stride * (y + yTbInCb)];
                    }
                }
            }
            // step 11
            if (controlParaAct == 1) {
                for (int y = 0; y < nTbS; y++) {
                    for (int x = 0; x < nTbS; x++) {
                        // TBD, did not find resSamplesArray declare
                        resSamples[x + xTbInCb + nTbS * (y + yTbInCb)] =
                            resSamples[x + nTbS * y];
                    }
                }
            } else {
                // in 8.6.7 ( xTb0, yTb0 + yTbOffset )
                // int16_t recSamples[64*64]; // reconstructed sample array as output
                //add predSamples and resSamples to recSamples
                construct_pic_pior_to_filtering(sps, xTb0, yTb0+yTbOffset, nTbS, nTbS, cIdx, predSamples, resSamples, dst, stride);
#ifndef NDEBUG
                VDBG(hevc, "construct_pic_pior_to_filtering %d ", nTbS);
                for (int j = 0; j < nTbS; j++) {
                    for (int i = 0; i < nTbS; i++) {
                        vlog(VLOG_DEBUG, vlog_hevc, " %x",
                             dst[xTb0 + i + (yTb0 + yTbOffset + j) * stride]);
                    }
                    vlog(VLOG_DEBUG, vlog_hevc, "\n");
                }
#endif
            }
        }
    }
}

/* 8.4.2 and (I.8.4.2) */
int8_t hevc_process_luma_intra_prediction_mode(
    struct slice_segment_header *slice,
    struct hevc_param_set *hps, int xPb, int yPb, int mpm_idx,
    int prev_intra_luma_pred_flag, int rem_intra_luma_pred_mode, struct picture *p) {
    int candModeList[3] = {0};
    int candIntraPredModeA;
    int candIntraPredModeB;
    int8_t IntraPredModeY;

    struct pps *pps = hps->pps[slice->slice_pic_parameter_set_id];
    struct sps *sps = hps->sps[pps->pps_seq_parameter_set_id];

#ifdef ENABLE_3D
    int DimFlag = !cu->intra_ext[xPb][yPb].no_dim_flag;
    VDBG(hevc, "skip_intra_flag (%d, %d) %d, DimFlag %d", xPb, yPb,
         cu->skip_intra_flag[xPb][yPb], DimFlag);
    assert(cu->skip_intra_flag[xPb][yPb] == 0 && DimFlag == 0);
    if (cu->skip_intra_flag[xPb][yPb] == 1) {
        if (cu->ext[xPb][yPb].skip_intra_mode_idx == 0) {
            cu->IntraPredModeY[xPb][yPb] = INTRA_ANGULAR26;
        } else if (cu->ext[xPb][yPb].skip_intra_mode_idx == 1) {
            cu->IntraPredModeY[xPb][yPb] = INTRA_ANGULAR10;
        } else {
            cu->IntraPredModeY[xPb][yPb] = INTRA_SINGLE;
        }
    } else if (DimFlag == 1) {
        if (cu->intra_ext[xPb][yPb].depth_intra_mode_idx_flag == 0) {
            cu->IntraPredModeY[xPb][yPb] = INTRA_WEDGE;
        } else if (cu->intra_ext[xPb][yPb].depth_intra_mode_idx_flag == 1) {
            cu->IntraPredModeY[xPb][yPb] = INTRA_CONTOUR;
        }
    } else if (cu->skip_intra_flag[xPb][yPb] == 0 && DimFlag == 0) {
#endif
        int xNbA = xPb - 1;
        int yNbA = yPb;
        int xNbB = xPb;
        int yNbB = yPb - 1;

        /*step 2*/
        bool availableA = hevc_process_zscan_order_block_availablity(
            slice, hps, xPb, yPb, xNbA, yNbA);
        VDBG(hevc, "availableA (%d, %d), %d", xNbA, yNbA, availableA);
        if (availableA == false) {
            candIntraPredModeA = INTRA_DC;
        } else if (hevc_get_CuPredMode(sps, p, xNbA, yNbA) != MODE_INTRA ||
                   hevc_get_pcm_flag(sps, p, xNbA, yNbA) == 1) {
            candIntraPredModeA = INTRA_DC;
        } else if (hevc_get_IntraPredModeY(sps, p, xNbA, yNbA) > 34) {
            candIntraPredModeA = INTRA_DC;
        } else {
            candIntraPredModeA = hevc_get_IntraPredModeY(sps, p, xNbA, yNbA);
        }

        bool availableB = hevc_process_zscan_order_block_availablity(
            slice, hps, xPb, yPb, xNbB, yNbB);
        VDBG(hevc, "availableB (%d, %d), %d", xNbB, yNbB, availableB);

        if (availableB == false) {
            candIntraPredModeB = INTRA_DC;
        } else if (hevc_get_CuPredMode(sps, p, xNbB, yNbB) != MODE_INTRA ||
                   hevc_get_pcm_flag(sps, p, xNbB, yNbB) == 1) {
            candIntraPredModeB = INTRA_DC;
        } else if (yPb - 1 <
                   ((yPb >> sps->CtbLog2SizeY) << sps->CtbLog2SizeY)) {
            candIntraPredModeB = INTRA_DC;
        } else {
            candIntraPredModeB = hevc_get_IntraPredModeY(sps, p, xNbB, yNbB);
        }
#ifdef ENABLE_3D
    }
#endif
    VDBG(hevc, "candIntraPredModeA %d, candIntraPredModeB %d (%d, %d)",
         candIntraPredModeA, candIntraPredModeB, xPb, yPb);
    /*step 3*/
    if (candIntraPredModeB == candIntraPredModeA) {
        if (candIntraPredModeA < 2) {
            /*see (8-21)(I-62)*/
            candModeList[0] = INTRA_PLANAR;
            /*see (8-22)(I-63)*/
            candModeList[1] = INTRA_DC;
            /*see (8-23)(I-64)*/
            candModeList[2] = INTRA_ANGULAR26;
        } else {
            /*see (8-24)(I-65)*/
            candModeList[0] = candIntraPredModeA;
            /*see (8-25)(I-66)*/
            candModeList[1] = 2 + ((candIntraPredModeA + 29) % 32);
            /*see (8-26)(I-67)*/
            candModeList[2] = 2 + ((candIntraPredModeA - 2 + 1) % 32);
        }
    } else {
        /*see (8-27)(I-68)*/
        candModeList[0] = candIntraPredModeA;
        /*see (8-28)(I-69)*/
        candModeList[1] = candIntraPredModeB;
        if (candModeList[0] != INTRA_PLANAR &&
            candModeList[1] != INTRA_PLANAR) {
            candModeList[2] = INTRA_PLANAR;
        } else if (candModeList[0] != INTRA_DC &&
                   candModeList[1] != INTRA_DC) {
            candModeList[2] = INTRA_DC;
        } else {
            candModeList[2] = INTRA_ANGULAR26;
        }
    }
    VDBG(hevc, "candModeList %d, %d, %d", candModeList[0], candModeList[1],
         candModeList[2]);
    /* step 4 */
    if (prev_intra_luma_pred_flag== 1) {
        IntraPredModeY = candModeList[mpm_idx];
    } else {
        if (candModeList[0] > candModeList[1]) {
            /* (8-29)(I-70) */
            swap(&candModeList[0], &candModeList[1]);
        }
        if (candModeList[0] > candModeList[2]) {
            /* (8-30)(I-71) */
            swap(&candModeList[0], &candModeList[2]);
        }
        if (candModeList[1] > candModeList[2]) {
            /* (8-31)(I-72) */
            swap(&candModeList[1], &candModeList[2]);
        }
        IntraPredModeY = rem_intra_luma_pred_mode;
        for (int i = 0; i < 3; i++) {
            if (IntraPredModeY >= candModeList[i]) {
                IntraPredModeY += 1;
            }
        }
    }
    VDBG(hevc, "process_luma_intra_prediction_mode %d", IntraPredModeY);
    return IntraPredModeY;
}

/* 8.4.3
This process is only invoked when ChromaArrayType is not equal to 0.
*/
int8_t hevc_process_chroma_intra_prediction_mode(struct slice_segment_header* slice, struct hevc_param_set *hps,
                                                   int xPb, int yPb,
                                                   int intra_chroma_pred_mode,
                                                   struct picture *p) {

    struct pps *pps = hps->pps[slice->slice_pic_parameter_set_id];
    struct sps *sps = hps->sps[pps->pps_seq_parameter_set_id];

    int modeIdx = 0;
    int IntraPredModeY = hevc_get_IntraPredModeY(sps, p, xPb, yPb);
    int IntraPredModeC;
    /* table 8-2 */
    if (intra_chroma_pred_mode == 0) {
        switch (IntraPredModeY) {
        case 0:
            modeIdx = 34;
            break;
        default:
            modeIdx = 0;
            break;
        }
    } else if (intra_chroma_pred_mode == 1) {
        switch (IntraPredModeY) {
        case 26:
            modeIdx = 34;
            break;
        default:
            modeIdx = 26;
            break;
        }
    } else if (intra_chroma_pred_mode == 2) {
        switch (IntraPredModeY) {
        case 10:
            modeIdx = 34;
            break;
        default:
            modeIdx = 10;
            break;
        }
    } else if (intra_chroma_pred_mode == 3) {
        switch (IntraPredModeY) {
        case 1:
            modeIdx = 34;
            break;
        default:
            modeIdx = 1;
            break;
        }
    } else {
        // intra_chroma_pred_mode 4: derived from the luma mode
        modeIdx = IntraPredModeY;
    }

    /* table 8-3 */
    const int modeIdxToIntraPred[] = {
        0,  1,  2,  2,  2,  2,  3,  5,  7,  8,  10, 12, 13, 15, 17, 18, 19, 20,
        21, 22, 23, 23, 24, 24, 25, 25, 26, 27, 27, 28, 28, 29, 29, 30, 31
    };
    if (sps->ChromaArrayType == 2) {
        IntraPredModeC = modeIdxToIntraPred[modeIdx];
    } else {
        IntraPredModeC = modeIdx;
    }
    return IntraPredModeC;
}

// see 8.4.1
void hevc_decode_cu_coded_intra_prediction_mode(
    struct slice_segment_header *slice, struct cu *cu,
    struct hevc_param_set *hps,
    int xCb, int yCb, int xBase UNUSED, int yBase UNUSED, int log2CbSize, struct picture *p) {
    // invoke 8.6.1
    quatization_parameters(xBase, yBase, hps, slice, cu, p);
    int nCbS = 1 << log2CbSize;

    struct pps *pps = hps->pps[slice->slice_pic_parameter_set_id];
    struct sps *sps = hps->sps[pps->pps_seq_parameter_set_id];

    // struct trans_tree *tt = &cu->tt;
    int16_t recSamples[64*64];

    // residual sample arrays resSamplesL, resSamplesCb, and resSamplesCr 
    // store the residual samples of the current coding unit
    if (hevc_get_pcm_flag(sps, p, xCb, yCb) == 1) {
        int PcmBitDepthY = sps->pcm->pcm_sample_bit_depth_luma_minus1 + 1;
        for (int j = 0; j < nCbS; j ++) {
            for (int i = 0; i < nCbS; i++) {
                p->pixel[xCb + i + (yCb + j) * p->y_stride] = cu->pcm->pcm_sample_luma[(nCbS*j)+i] << (sps->BitDepthY - PcmBitDepthY);
            }
        }
    } else if (!hevc_get_pcm_flag(sps, p, xCb, yCb) &&
               cu->palette_mode_flag == 1) {
        //invoke 8.4.4.2.7
        decode_palette_mode(hps, slice, cu, xCb, yCb, 0, nCbS, nCbS, recSamples, p);
        for (int j = 0; j < nCbS; j++) {
            for (int i = 0; i < nCbS; i++) {
                if (cu->pc[xCb][yCb]->palette_transpose_flag == 1) {
                    p->pixel[xCb + i+(yCb + j)*p->y_stride] = recSamples[j + i*nCbS];
                } else {
                    p->pixel[xCb + i+(yCb + j)*p->y_stride] = recSamples[i + j*nCbS];
                }
            }
        }
    } else if (!hevc_get_pcm_flag(sps, p, xCb, yCb) && !cu->palette_mode_flag &&
               cu->IntraSplitFlag == 0) {

        // 8.4.2 invoked for calculate IntraPredModeY, which is precomputed
        // hevc_process_luma_intra_prediction_mode(slice, ctu, cu, hps, xCb, yCb);
        if (pps->pps_scc_ext.residual_adaptive_colour_transform_enabled_flag == 1) {
            //invoke 8.4.4.1 for three component
            decode_intra_block(slice, cu, hps, xCb, yCb, log2CbSize, 0,
                               hevc_get_IntraPredModeY(sps, p, xCb, yCb), 0, 1, p);
            decode_intra_block(slice, cu, hps, xCb, yCb, log2CbSize, 0,
                               hevc_get_IntraPredModeC(sps, p, xCb, yCb), 1, 1, p);
            decode_intra_block(slice, cu, hps, xCb, yCb, log2CbSize, 0,
                               hevc_get_IntraPredModeC(sps, p, xCb, yCb), 2, 1, p);
            // invoke 8.6.8
            // which is only valid for ChromaArrayType == 3
            //TBD: the scc colour transform is not implemented
        }
        //invoke 8.4.4.1
        decode_intra_block(
            slice, cu, hps, xCb, yCb, log2CbSize, 0,
            hevc_get_IntraPredModeY(sps, p, xCb, yCb), 0,
            pps->pps_scc_ext.residual_adaptive_colour_transform_enabled_flag ? 2 : 0,
            p);

    } else if (!hevc_get_pcm_flag(sps, p, xCb, yCb) && !cu->palette_mode_flag &&
               cu->IntraSplitFlag == 1) {
        for (int blkIdx = 0; blkIdx < 4; blkIdx ++) {
            int xPb = xCb + (nCbS >> 1) * (blkIdx % 2);
            int yPb = yCb + (nCbS >> 1) * (blkIdx / 2);
            //invoke 8.4.2 for calculate IntraPredModeY, which is precomputed
            // hevc_process_luma_intra_prediction_mode(slice, ctu, cu, hps, xPb, yPb);
            if (pps->pps_scc_ext.residual_adaptive_colour_transform_enabled_flag == 1) {
                //invoke 8.4.4.1
                decode_intra_block(slice, cu, hps, xPb, yPb,
                                   log2CbSize - 1, 1,
                                   hevc_get_IntraPredModeY(sps, p, xPb, yPb), 0, 1, p);
                decode_intra_block(slice, cu, hps, xPb, yPb, log2CbSize - 1,
                                   1, hevc_get_IntraPredModeC(sps, p, xPb, yPb), 1, 1, p);
                decode_intra_block(slice, cu, hps, xPb, yPb, log2CbSize - 1,
                                   1, hevc_get_IntraPredModeC(sps, p, xPb, yPb), 2, 1, p);
                // invoke 8.6.8
                // which is only valid for ChromaArrayType == 3
                // TBD: the scc colour transform is not implemented
            }
            decode_intra_block(
                slice, cu, hps, xPb, yPb, log2CbSize - 1, 1,
                hevc_get_IntraPredModeY(sps, p, xPb, yPb), 0,
                pps->pps_scc_ext.residual_adaptive_colour_transform_enabled_flag ? 2 : 0, p);
        }
    }
    if (sps->ChromaArrayType != 0) {
        int log2CbSizeC = log2CbSize - (sps->ChromaArrayType == 3 ? 0 : 1);
        int pcm_flag = hevc_get_pcm_flag(sps, p, xCb, yCb);
        if (pcm_flag == 1) {
            // int PcmBitDepthY = sps->pcm->pcm_sample_bit_depth_luma_minus1 + 1;
            int PcmBitDepthC = sps->pcm->pcm_sample_bit_depth_chroma_minus1 + 1;
            for (int i = 0; i < nCbS / sps->SubWidthC - 1; i++) {
                for (int j = 0; j < nCbS / sps->SubHeightC - 1; j++) {
                    p->pixel[p->u_offset + xCb / sps->SubWidthC + i+ (yCb / sps->SubHeightC + j)*p->uv_stride] =
                        cu->pcm->pcm_sample_chroma[(nCbS / sps->SubWidthC * j) +i] << (sps->BitDepthC - PcmBitDepthC);
                    p->pixel[p->v_offset + xCb / sps->SubWidthC + i+(yCb / sps->SubHeightC + j)*p->uv_stride] =
                        cu->pcm->pcm_sample_chroma[(nCbS / sps->SubWidthC * ( j + nCbS / sps->SubHeightC)) +i] << (sps->BitDepthC - PcmBitDepthC);
                }
            }
        } else if (!pcm_flag && cu->palette_mode_flag == 1) {
            int nCbsX = (cu->pc[xCb][yCb]->palette_transpose_flag == 1)
                            ? (nCbS / sps->SubHeightC)
                            : (nCbS / sps->SubWidthC);
            int nCbsY = (cu->pc[xCb][yCb]->palette_transpose_flag == 1)
                            ? (nCbS / sps->SubWidthC)
                            : (nCbS / sps->SubHeightC);
            //invoke 8.4.4.2.7
            decode_palette_mode(hps, slice, cu, xCb, yCb, 1, nCbsX, nCbsY, recSamples, p);
            if (cu->pc[xCb][yCb]->palette_transpose_flag == 1) {
                for (int y = 0; y < nCbS / sps->SubHeightC; y++) {
                    for (int x = 0; x < nCbS / sps->SubWidthC; x++) {
                        p->pixel[p->v_offset + xCb / sps->SubWidthC + x+(yCb / sps->SubHeightC + y)*p->uv_stride] =
                               recSamples[y + x * nCbS];
                    }
                }
            } else {
                for (int y = 0; y < nCbS / sps->SubHeightC; y++) {
                    for (int x = 0; x < nCbS / sps->SubWidthC; x++) {
                        p->pixel[p->v_offset + xCb / sps->SubWidthC + x+ (yCb / sps->SubHeightC + y)*p->uv_stride] =
                            recSamples[x + nCbS * y];
                    }
                }
            }
        } else if (!pcm_flag && !cu->palette_mode_flag &&
                   (cu->IntraSplitFlag == 0 || sps->ChromaArrayType != 3)) {
            // invoke 8.4.3
            // hevc_process_chroma_intra_prediction_mode(slice, cu, hps, xCb, yCb);
            // invoke 8.4.4.1
            decode_intra_block(
                slice, cu, hps, xCb / sps->SubWidthC,
                yCb / sps->SubHeightC, log2CbSizeC, 0, hevc_get_IntraPredModeC(sps, p,xCb, yCb), 1,
                pps->pps_scc_ext.residual_adaptive_colour_transform_enabled_flag ? 2 : 0, p);

            decode_intra_block(
                slice, cu, hps, xCb / sps->SubWidthC,
                yCb / sps->SubHeightC, log2CbSizeC, 0, hevc_get_IntraPredModeC(sps, p, xCb, yCb), 2,
                pps->pps_scc_ext.residual_adaptive_colour_transform_enabled_flag ? 2 : 0, p);

        } else if (!pcm_flag && !cu->palette_mode_flag &&
                   (cu->IntraSplitFlag == 1 && sps->ChromaArrayType == 3)) {
            for (int blkIdx = 0; blkIdx < 4; blkIdx++) {
                int xPb = xCb + (nCbS >> 1) * (blkIdx % 2);
                int yPb = yCb + (nCbS >> 1) * (blkIdx / 2);
                // invoke 8.4.3
                // hevc_process_chroma_intra_prediction_mode(slice, cu, hps, xPb, yPb);
                // invoke 8.4.4.1 — U plane (cIdx=1)
                decode_intra_block(
                    slice, cu, hps, xPb, yPb, log2CbSizeC - 1, 1,
                    hevc_get_IntraPredModeC(sps, p, xPb, yPb), 1,
                    pps->pps_scc_ext.residual_adaptive_colour_transform_enabled_flag ? 2 : 0,
                    p);
                // invoke 8.4.4.1 — V plane (cIdx=2)
                decode_intra_block(
                    slice, cu, hps, xPb, yPb, log2CbSizeC - 1, 1,
                    hevc_get_IntraPredModeC(sps, p, xPb, yPb), 2,
                    pps->pps_scc_ext.residual_adaptive_colour_transform_enabled_flag?2:0,
                    p);
            }
        }
    }
}

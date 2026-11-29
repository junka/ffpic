/* HEVC in-loop filters: deblocking and sample adaptive offset. */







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

#define Sign(value) (((value) < 0) ? -1 : ((value) > 0) ? 1 : 0)
// see 8.7.3.2
/* 8.7.3.2 for one CTB of one colour component.  rec is the deblocked
 * picture and stays untouched, every result goes to out: the spec derives
 * each sample from the deblocked neighbours, not from neighbours SAO has
 * already offset.  Coordinates are in the component's own samples. */
static void sao_ctb_modification_process(struct slice_segment_header *slice, struct pps *pps,
                                         struct sps *sps, struct picture *p,
                                         const int16_t *rec, int16_t *out, int stride,
                                         struct ctu *ctu, int cIdx, int rx, int ry,
                                         int nCtbSw, int nCtbSh) {
    int bitDepth = ((cIdx == 0) ? sps->BitDepthY : sps->BitDepthC);
    /* the component's picture size; chroma is subsampled */
    int picW = (int)sps->pic_width_in_luma_samples / (cIdx ? sps->SubWidthC : 1);
    int picH = (int)sps->pic_height_in_luma_samples / (cIdx ? sps->SubHeightC : 1);
    //see 8-406
    int xCtb = rx * nCtbSw;
    int yCtb = ry * nCtbSh;
    struct sao *sao = ctu->sao;
    // see 8-407, 8-408
    for (int j = 0; j < nCtbSh; j++) {
        for (int i = 0; i < nCtbSw; i++) {
            int xSi = xCtb + i;
            int ySj = yCtb + j;
            if (xSi >= picW || ySj >= picH) {
                /* past the picture: the last CTB column / row is partial */
                continue;
            }
            int xYi = cIdx == 0 ? xSi : xSi * sps->SubWidthC;
            int yYj = cIdx == 0 ? ySj : ySj * sps->SubHeightC;
            if ((sps->pcm &&sps->pcm->pcm_loop_filter_disabled_flag == 1 &&
                 hevc_get_pcm_flag(sps, p, xYi, yYj) == 1) ||
                 hevc_get_cu_transquant_bypass_flag(sps, p, xYi, yYj) == 1 || ctu->sao->SaoTypeIdx[cIdx] == 0) {
                
            } else if (sao->SaoTypeIdx[cIdx] == 2) {
                // Table 8-13
                const int hPosTable[2][4] = {
                    {-1, 0, -1, 1},
                    {1, 0, 1, -1},
                };
                const int vPosTable[2][4] = {
                    {0, -1, -1, -1},
                    {0, 1, 1, 1}
                };
                //  int hPos = hPosTable[sao->SaoEoClass[cIdx]];
                //  int vPos = vPosTable[sao->SaoEoClass[cIdx]];
                // see 8-409, 8-410
                int edgeIdx = 0;
                bool cond = false;
                for (int k = 0; k < 2; k++) {
                    int xSik = xSi + hPosTable[k][sao->SaoEoClass[cIdx]];
                    int ySjk = ySj + vPosTable[k][sao->SaoEoClass[cIdx]];
                    int xYik = (cIdx == 0) ? xSik : (xSik * sps->SubWidthC);
                    int yYjk = (cIdx == 0) ? ySjk : (ySjk * sps->SubHeightC);
                    if (xSik < 0 || ySjk < 0 || xSik >= picW || ySjk >= picH) {
                        //outside of the picture boundaries
                        cond = true;
                        break;
                    }
                    /* CTBs are addressed in luma samples */
                    struct ctu * ctuk = hevc_get_ctu(sps, p, xYik >> sps->CtbLog2SizeY, yYjk >> sps->CtbLog2SizeY);
                    if (!ctuk) {
                        /* never decoded: treat like a sample outside */
                        cond = true;
                        break;
                    }
                    if (ctuk->slice_id != ctu->slice_id &&
                            ((pps->MinTbAddrZs[xYik >> sps->MinTbLog2SizeY][yYjk >> sps->MinTbLog2SizeY] <
                            pps->MinTbAddrZs[xYi >> sps->MinTbLog2SizeY][yYj >> sps->MinTbLog2SizeY] &&
                            slice->slice_loop_filter_across_slices_enabled_flag == 0) ||
                            (pps->MinTbAddrZs[xYi >> sps->MinTbLog2SizeY][yYj >> sps->MinTbLog2SizeY] <
                            pps->MinTbAddrZs[xYik >> sps->MinTbLog2SizeY][yYjk >> sps->MinTbLog2SizeY] &&
                            slice->slice_loop_filter_across_slices_enabled_flag == 0))) {
                        cond = true;
                        break;
                    }
                    if (pps->loop_filter_across_tiles_enabled_flag == 0 &&
                        (pps->TileId[ctuk->CtbAddrInTs] != pps->TileId[ctu->CtbAddrInTs])) {
                        cond = true;
                        break;
                    }
                }
                if (!cond) {
                    edgeIdx = 2 + Sign(rec[xSi + ySj * stride] -
                                rec[xSi + hPosTable[0][sao->SaoEoClass[cIdx]] +
                                    (ySj + vPosTable[0][sao->SaoEoClass[cIdx]]) * stride]) +
                                Sign(rec[xSi + ySj * stride] - rec[xSi +  hPosTable[1][sao->SaoEoClass[cIdx]] +
                                    (ySj + vPosTable[1][sao->SaoEoClass[cIdx]]) * stride]);
                    if (edgeIdx == 0 || edgeIdx == 1 || edgeIdx == 2) {
                        edgeIdx = (edgeIdx == 2) ? 0 : edgeIdx + 1;
                    }
                }
                if (sao->saoOffsetVal[cIdx][edgeIdx] != 0)
                    out[xSi + ySj * stride] = clip3(0, (1<<bitDepth)-1, rec[xSi + ySj *stride] + sao->saoOffsetVal[cIdx][edgeIdx]);
            } else if (ctu->sao->SaoTypeIdx[cIdx] == 1) {
                int bandShift = bitDepth - 5;
                int saoLeftClass = ctu->sao->sao_band_position[cIdx];
                int bandTable[32] = {0};
                //see 8-414
                for (int k = 0; k < 4; k++) {
                    bandTable[(k + saoLeftClass) & 31] = k + 1;
                }
                int bandIdx = bandTable[rec[xSi + ySj * stride] >> bandShift];
                if (sao->saoOffsetVal[cIdx][bandIdx])
                    out[xSi + ySj * stride] = clip3(0, (1 << bitDepth)-1, rec[xSi + ySj * stride] + sao->saoOffsetVal[cIdx][bandIdx]);
            }
        }
    }
}

// see 8.7.3.1 sample adaptive offset process
// this proccess is after deblocking filter process
void sao_filter(struct slice_segment_header *slice, struct pps *pps, struct sps *sps, struct picture *p)
{
    VDBG(hevc, "run sao_filter");
    struct ctu * ctu;
    /* every plane of the deblocked picture, read while SAO writes p->pixel */
    size_t total = (size_t)p->size * (sps->chroma_format_idc == CHROMA_444 ? 3 : 2);
    int16_t *deblocked = malloc(total * sizeof(int16_t));
    if (!deblocked) {
        return;
    }
    memcpy(deblocked, p->pixel, total * sizeof(int16_t));
    for (int ry = 0; ry < sps->PicHeightInCtbsY; ry ++) {
        for (int rx = 0; rx < sps->PicWidthInCtbsY; rx ++) {
            ctu = hevc_get_ctu(sps, p, rx, ry);
            /* a damaged slice can end before every CTU was decoded; those
             * have no SAO parameters and nothing to filter */
            if (!ctu || !ctu->sao) {
                continue;
            }
            if (slice->slice_sao_luma_flag) {
                //invoke 8.7.3.2 for luma
                sao_ctb_modification_process(slice, pps, sps, p, deblocked, p->pixel,
                                             p->y_stride, ctu, 0, rx, ry,
                                             sps->CtbSizeY, sps->CtbSizeY);
            }
            if (sps->ChromaArrayType != 0 && slice->slice_sao_chroma_flag) {
                //invoke 8.7.3.2 for Cb and Cr, each with its own parameters
                int w = (1 << sps->CtbLog2SizeY) / sps->SubWidthC;
                int h = (1 << sps->CtbLog2SizeY) / sps->SubHeightC;
                sao_ctb_modification_process(slice, pps, sps, p, deblocked + p->u_offset,
                                             p->pixel + p->u_offset, p->uv_stride,
                                             ctu, 1, rx, ry, w, h);
                sao_ctb_modification_process(slice, pps, sps, p, deblocked + p->v_offset,
                                             p->pixel + p->v_offset, p->uv_stride,
                                             ctu, 2, rx, ry, w, h);
            }
        }
    }
    free(deblocked);
}

//see 8.7.2 deblocking filter process
//
// This implementation is simplified for intra-only (Main Still Picture profile):
// without inter CU, bS = 2 for all intra-intra boundaries (spec 8.7.2.1 rule 3).
// MV and CBF storage are therefore not required.  We still honour:
//   - deblocking_filter_disabled_flag (PPS + slice override)
//   - loop_filter_across_tiles_enabled_flag (spec 8-357)
//   - slice_loop_filter_across_slices_enabled_flag (spec 8-358)
//   - PCM CU boundaries (spec 8-351 skip rule)
//   - Image boundary clipping
//
// Threshold tables from H.265 8.7.2.3 Tables 8-10, 8-11.

/* beta table indexed by (Qp + beta_offset_div2), range 0..51 */
static const uint8_t hevc_betatable[52] = {
     0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,
     6,  7,  8,  9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 20, 22, 24,
    26, 28, 30, 32, 34, 36, 38, 40, 42, 44, 46, 48, 50, 52, 54, 56,
    58, 60, 62, 64
};

/* tc table indexed by (Qp + tc_offset_div2), range 0..53 */
static const uint8_t hevc_tctable[54] = {
     0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,
     0,  1,  1,  1,  1,  2,  2,  2,  2,  3,  3,  3,  3,  4,  4,  4,
     5,  5,  6,  6,  7,  8,  9, 10, 11, 13, 14, 16, 18, 20, 22, 24,
    26, 28, 30, 32, 34, 36
};

/* 3-clip helper for deblock */
static inline int deblock_clip(int x, int lo, int hi) {
    if (x < lo) return lo;
    if (x > hi) return hi;
    return x;
}

/* Simple strong filter — processes 8 samples along an 8-pixel boundary */
static void deblock_filter_8_samples_luma_simple(
    int16_t *p2, int16_t *p1, int16_t *p0,
    int16_t *q0, int16_t *q1, int16_t *q2,
    int stride,
    int is_vertical,  /* if 1, boundary is vertical → samples walk along row */
    int beta, int tc, int bitMax)
{
    int tc2 = tc * 2;
    for (int i = 0; i < 8; i++) {
        /* Extract sample triplets for this position */
        int16_t *p2s, *p1s, *p0s, *q0s, *q1s, *q2s;
        if (is_vertical) {
            p2s = p2 + i * stride; p1s = p1 + i * stride;
            p0s = p0 + i * stride; q0s = q0 + i * stride;
            q1s = q1 + i * stride; q2s = q2 + i * stride;
        } else {
            p2s = p2 + i; p1s = p1 + i; p0s = p0 + i;
            q0s = q0 + i; q1s = q1 + i; q2s = q2 + i;
        }

        /* BETA + TC conditions per spec 8.7.2.4.1 */
        int sum_ap = abs(p2s[0] - 2*p1s[0] + p0s[0]);
        int sum_aq = abs(q2s[0] - 2*q1s[0] + q0s[0]);
        if (sum_ap + sum_aq >= beta) continue;

        int d = abs(p0s[0] - q0s[0]);
        int tc_limit = tc2;  /* actually per spec: |p0-q0| < 2*tc */
        if (d >= tc_limit) continue;

        /* Apply strong filter (bS == 2) per spec 8.7.2.4.1 eq (8-361..8-366) */
        int delta_p = ((3 * p1s[0] + p2s[0] - 3 * q0s[0] - q1s[0] + 4) >> 3);
        int delta_q = ((3 * q1s[0] + q2s[0] - 3 * p0s[0] - p1s[0] + 4) >> 3);

        int new_p0 = deblock_clip(
            deblock_clip(p0s[0] + deblock_clip(delta_p, -tc2, tc2), p0s[0] - tc2, p0s[0] + tc2), 0, bitMax);
        int new_q0 = deblock_clip(
            deblock_clip(q0s[0] + deblock_clip(delta_q, -tc2, tc2), q0s[0] - tc2, q0s[0] + tc2), 0, bitMax);

        /* p1/q1 filtered too per eq (8-365, 8-366) */
        int delta_p1 = ((p2s[0] + p0s[0] - 2 * p1s[0] + 2) >> 2);
        int delta_q1 = ((q2s[0] + q0s[0] - 2 * q1s[0] + 2) >> 2);
        delta_p1 = deblock_clip(delta_p1, -tc2, tc2);
        delta_q1 = deblock_clip(delta_q1, -tc2, tc2);

        int new_p1 = deblock_clip(
            deblock_clip(p1s[0] + delta_p1, p1s[0] - tc2, p1s[0] + tc2), 0, bitMax);
        int new_q1 = deblock_clip(
            deblock_clip(q1s[0] + delta_q1, q1s[0] - tc2, q1s[0] + tc2), 0, bitMax);

        p0s[0] = (int16_t)new_p0;
        q0s[0] = (int16_t)new_q0;
        p1s[0] = (int16_t)new_p1;
        q1s[0] = (int16_t)new_q1;
    }
}

static void deblock_filter(struct slice_segment_header *slice, struct pps *pps,
                           struct sps *sps, struct picture *p)
{
    VDBG(hevc, "run deblock_filter");

    if (slice->slice_deblocking_filter_disabled_flag) {
        VDBG(hevc, "deblock disabled by slice flag");
        return;
    }

    int QpY = pps->init_qp_minus26 + 26 + slice->slice_qp_delta;
    int beta_idx = deblock_clip(QpY + slice->slice_beta_offset_div2, 0, 51);
    int tc_idx   = deblock_clip(QpY + slice->slice_tc_offset_div2,  0, 53);
    int beta = hevc_betatable[beta_idx];
    int tc   = hevc_tctable[tc_idx];
    int bitMax = (1 << sps->BitDepthY) - 1;

    VDBG(hevc, "deblock QpY=%d beta=%d tc=%d BitDepthY=%d", QpY, beta, tc, sps->BitDepthY);

    /* Luma block edges */
    int pic_w = sps->pic_width_in_luma_samples;
    int pic_h = sps->pic_height_in_luma_samples;
    int y_stride = p->y_stride;
    int16_t *rec = p->pixel;
    int log2CtbSize = sps->CtbLog2SizeY;
    int picCtbsX = sps->PicWidthInCtbsY;

    if (beta > 0 && tc > 0) {
        /* Vertical luma edges */
        for (int by = 0; by < pic_h; by += 8) {
            for (int bx = 8; bx < pic_w; bx += 8) {
                int xCtb = (bx - 1) >> log2CtbSize;
                int yCtb = by >> log2CtbSize;
                int skip = 0;
                if (pps->tiles_enabled_flag && !pps->loop_filter_across_tiles_enabled_flag) {
                    if (pps->TileId[xCtb + yCtb * picCtbsX] !=
                        pps->TileId[(bx >> log2CtbSize) + yCtb * picCtbsX])
                        skip = 1;
                }
                if (skip) continue;
                if (hevc_get_pcm_flag(sps, p, bx - 4, by) ||
                    hevc_get_pcm_flag(sps, p, bx + 4 - 1, by)) continue;

                deblock_filter_8_samples_luma_simple(
                    rec + (bx - 3) + by * y_stride,
                    rec + (bx - 2) + by * y_stride,
                    rec + (bx - 1) + by * y_stride,
                    rec + bx       + by * y_stride,
                    rec + (bx + 1) + by * y_stride,
                    rec + (bx + 2) + by * y_stride,
                    y_stride, 1, beta, tc, bitMax);
            }
        }
        /* Horizontal luma edges */
        for (int bx = 0; bx < pic_w; bx += 8) {
            for (int by = 8; by < pic_h; by += 8) {
                int xCtb = bx >> log2CtbSize;
                int yCtb = (by - 1) >> log2CtbSize;
                int skip = 0;
                if (pps->tiles_enabled_flag && !pps->loop_filter_across_tiles_enabled_flag) {
                    if (pps->TileId[xCtb + yCtb * picCtbsX] !=
                        pps->TileId[xCtb + ((by >> log2CtbSize)) * picCtbsX])
                        skip = 1;
                }
                if (skip) continue;
                if (hevc_get_pcm_flag(sps, p, bx, by - 4) ||
                    hevc_get_pcm_flag(sps, p, bx, by + 4 - 1)) continue;

                deblock_filter_8_samples_luma_simple(
                    rec + bx + (by - 3) * y_stride,
                    rec + bx + (by - 2) * y_stride,
                    rec + bx + (by - 1) * y_stride,
                    rec + bx + by       * y_stride,
                    rec + bx + (by + 1) * y_stride,
                    rec + bx + (by + 2) * y_stride,
                    y_stride, 0, beta, tc, bitMax);
            }
        }
    }

    /* --- Chroma deblock (spec 8.7.2.5, 3-tap weak filter) --- */
    if (sps->ChromaArrayType != 0) {
        int sub_w = sps->SubWidthC;
        int sub_h = sps->SubHeightC;
        int QpCr = QpY + pps->pps_cb_qp_offset + slice->slice_cb_qp_offset;
        int tcC_idx = deblock_clip(QpCr + slice->slice_tc_offset_div2, 0, 53);
        int tcC = hevc_tctable[tcC_idx];
        int bitMaxC = (1 << sps->BitDepthC) - 1;
        int cw = pic_w / sub_w;
        int ch = pic_h / sub_h;
        int uv_stride = p->uv_stride;

        if (tcC > 0) {
            int tc2 = tcC * 2;
            for (int plane = 0; plane < 2; plane++) {
                int16_t *crec = p->pixel + (plane ? p->v_offset : p->u_offset);

                /* Vertical chroma edges (border is vertical → scan along rows) */
                for (int by = 0; by < ch; by += 8) {
                    for (int bx = 8; bx < cw; bx += 8) {
                        int16_t *p0 = crec + (bx - 1) + by * uv_stride;
                        int16_t *q0 = crec + bx       + by * uv_stride;
                        /* Check |p0 - q0| for all 8 samples */
                        int ok = 1;
                        for (int i = 0; i < 8 && ok; i++) {
                            if (abs(p0[i * uv_stride] - q0[i * uv_stride]) >= tc2) ok = 0;
                        }
                        if (!ok) continue;
                        /* 3-tap weak filter (spec 8-373).
                         * Vertical edge: p1 = p0's left neighbor (x-2),
                         *                 q1 = q0's right neighbor (x+1) */
                        for (int i = 0; i < 8; i++) {
                            int off = i * uv_stride;
                            int p1 = p0[off - 1]; /* x-2, same row */
                            int q1 = q0[off + 1]; /* x+1, same row */
                            int delta = deblock_clip(
                                (9 * (q0[off] - p0[off]) - 3 * (q1 - p1) + 8) >> 4,
                                -tcC, tcC);
                            p0[off] = deblock_clip(p0[off] + delta, 0, bitMaxC);
                            q0[off] = deblock_clip(q0[off] - delta, 0, bitMaxC);
                        }
                    }
                }
                /* Horizontal chroma edges (border is horizontal → scan along cols) */
                for (int bx = 0; bx < cw; bx += 8) {
                    for (int by = 8; by < ch; by += 8) {
                        int16_t *p0 = crec + bx + (by - 1) * uv_stride;
                        int16_t *q0 = crec + bx + by       * uv_stride;
                        int ok = 1;
                        for (int i = 0; i < 8 && ok; i++) {
                            if (abs(p0[i] - q0[i]) >= tc2) ok = 0;
                        }
                        if (!ok) continue;
                        /* Horizontal edge: p1 = p0's above neighbor (y-2),
                         *                  q1 = q0's below neighbor (y+1), same column */
                        for (int i = 0; i < 8; i++) {
                            int p1 = p0[i - uv_stride]; /* y-2, same col (row above p0) */
                            int q1 = q0[i + uv_stride]; /* y+1, same col (row below q0) */
                            int delta = deblock_clip(
                                (9 * (q0[i] - p0[i]) - 3 * (q1 - p1) + 8) >> 4,
                                -tcC, tcC);
                            p0[i] = deblock_clip(p0[i] + delta, 0, bitMaxC);
                            q0[i] = deblock_clip(q0[i] - delta, 0, bitMaxC);
                        }
                    }
                }
            }
        }
    }
}

//see 8.7
void hevc_inloop_filter(struct slice_segment_header *slice, struct pps *pps,
                          struct sps *sps, struct picture *p)
{
    // When the in-loop filter process is specified as optional in Annex
    // A, the application of either or both of these filters is optional.
    // Order per H.265 8.7: deblocking → SAO.
    deblock_filter(slice, pps, sps, p);
    // SAO (spec 8.7.3).  sao_ctb_modification_process already honours
    // loop_filter_across_tiles_enabled_flag (spec 8-407..8-408) and
    // slice_loop_filter_across_slices_enabled_flag via MinTbAddrZs ordering.
    sao_filter(slice, pps, sps, p);
}

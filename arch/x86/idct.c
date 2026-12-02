/*
 * arch/x86/idct.c — AVX2-accelerated HEVC inverse transforms.
 *
 * Covers HEVC spec 8.6.4.2 DST-VII 4x4 (intra luma), and DCT-II 4x4/8x8
 * used by every other transform (inter 4x4, all chroma, 8x8, 16x16, 32x32).
 *
 * Scalar reference lives in utils/idct.c (idct_4x4_hevc DST-VII) and
 * coding/hevc_recon.c (transformation).  Both are matrix-multiply followed
 * by rounding.  This file replicates exactly that arithmetic using AVX2
 * int32 vectors — same multiply order, same final rounding — so output is
 * bit-for-bit identical to the scalar path.
 *
 * int32 accumulators are safe: the worst-case intermediate is
 *   sum = 8 * 90 * 2^20 ≈ 755M  <<  2^31
 * and int32 vector math is pure AVX2 (no AVX512 needed).
 */

#include <stdint.h>
#include <stdbool.h>

#include "utils.h"

#ifdef __AVX2__
#include <immintrin.h>

/* ==================================================================== */
/*  4x4 — shared lane layout                                             */
/*                                                                      */
/*  128-bit halves hold two independent 4-input batches:                 */
/*      y = _mm256_set_m128i(xB, xA)  →  [xA0,xA1,xA2,xA3, xB0,xB1,xB2,xB3] */
/*  _mm256_shuffle_epi32(_MM_SHUFFLE(j,j,j,j)) broadcasts y[j] to all   */
/*  4 lanes of each half independently — exactly the coefficient-vector  */
/*  multiply shape we need for 4x4 1D DCT/DST.                          */
/* ==================================================================== */

/* One 1D 4-vector DST-VII (HEVC intra-luma 4x4), two blocks in parallel. */
static inline __m256i hevc_dst4_1d(const int32_t *xinA, const int32_t *xinB)
{
    __m128i xA = _mm_loadu_si128((const __m128i *)xinA);
    __m128i xB = _mm_loadu_si128((const __m128i *)xinB);
    __m256i y = _mm256_set_m128i(xB, xA);

    __m256i acc = _mm256_setzero_si256();
    __m256i bj, cf;

    /* j=0 coef [29, 55, 74, 84] */
    bj = _mm256_shuffle_epi32(y, _MM_SHUFFLE(0, 0, 0, 0));
    cf = _mm256_set_epi32(84, 74, 55, 29,  84, 74, 55, 29);
    acc = _mm256_add_epi32(acc, _mm256_mullo_epi32(bj, cf));
    /* j=1 coef [74, 74, 0, -74] */
    bj = _mm256_shuffle_epi32(y, _MM_SHUFFLE(1, 1, 1, 1));
    cf = _mm256_set_epi32(-74, 0, 74, 74,  -74, 0, 74, 74);
    acc = _mm256_add_epi32(acc, _mm256_mullo_epi32(bj, cf));
    /* j=2 coef [84, -29, -74, 55] */
    bj = _mm256_shuffle_epi32(y, _MM_SHUFFLE(2, 2, 2, 2));
    cf = _mm256_set_epi32(55, -74, -29, 84,  55, -74, -29, 84);
    acc = _mm256_add_epi32(acc, _mm256_mullo_epi32(bj, cf));
    /* j=3 coef [55, -84, 74, -29] */
    bj = _mm256_shuffle_epi32(y, _MM_SHUFFLE(3, 3, 3, 3));
    cf = _mm256_set_epi32(-29, 74, -84, 55,  -29, 74, -84, 55);
    acc = _mm256_add_epi32(acc, _mm256_mullo_epi32(bj, cf));

    return acc;
}

/* One 1D 4-vector DCT-II (HEVC inter/chroma 4x4), two blocks in parallel.
 * Coefficients taken from HEVC transMatrixCol[stride=8] at rows 0, 8, 16, 24. */
static inline __m256i hevc_dct2_4_1d(const int32_t *xinA, const int32_t *xinB)
{
    __m128i xA = _mm_loadu_si128((const __m128i *)xinA);
    __m128i xB = _mm_loadu_si128((const __m128i *)xinB);
    __m256i y = _mm256_set_m128i(xB, xA);

    __m256i acc = _mm256_setzero_si256();
    __m256i bj, cf;

    /* j=0 coef [64, 64, 64, 64] */
    bj = _mm256_shuffle_epi32(y, _MM_SHUFFLE(0, 0, 0, 0));
    cf = _mm256_set_epi32(64, 64, 64, 64,  64, 64, 64, 64);
    acc = _mm256_add_epi32(acc, _mm256_mullo_epi32(bj, cf));
    /* j=1 coef [83, 36, -36, -83] */
    bj = _mm256_shuffle_epi32(y, _MM_SHUFFLE(1, 1, 1, 1));
    cf = _mm256_set_epi32(-83, -36, 36, 83,  -83, -36, 36, 83);
    acc = _mm256_add_epi32(acc, _mm256_mullo_epi32(bj, cf));
    /* j=2 coef [64, -64, -64, 64] */
    bj = _mm256_shuffle_epi32(y, _MM_SHUFFLE(2, 2, 2, 2));
    cf = _mm256_set_epi32(64, -64, -64, 64,  64, -64, -64, 64);
    acc = _mm256_add_epi32(acc, _mm256_mullo_epi32(bj, cf));
    /* j=3 coef [36, -83, 83, -36] */
    bj = _mm256_shuffle_epi32(y, _MM_SHUFFLE(3, 3, 3, 3));
    cf = _mm256_set_epi32(-36, 83, -83, 36,  -36, 83, -83, 36);
    acc = _mm256_add_epi32(acc, _mm256_mullo_epi32(bj, cf));

    return acc;
}

/* Apply a 4x4 1D transform twice (col → mid_shift → row → final_shift)
 * using the supplied 1D kernel. */
static inline void tfm4x4_double(
    __m256i (*kernel)(const int32_t *, const int32_t *),
    const int32_t *in, int32_t *out,
    int midShift, int bdShift)
{
    int32_t e[4][4];
    __m128i rndMid = _mm_set1_epi32(1 << (midShift - 1));
    __m128i rndEnd = _mm_set1_epi32(1 << (bdShift - 1));
    int32_t pair[2][4];

    /* Column pass. */
    for (int p = 0; p < 2; p++) {
        int c0 = p * 2, c1 = c0 + 1;
        for (int r = 0; r < 4; r++) {
            pair[0][r] = in[c0 + r * 4];
            pair[1][r] = in[c1 + r * 4];
        }
        __m256i acc = kernel(pair[0], pair[1]);
        __m128i lo = _mm_srai_epi32(_mm_add_epi32(_mm256_castsi256_si128(acc), rndMid), midShift);
        __m128i hi = _mm_srai_epi32(_mm_add_epi32(_mm256_extracti128_si256(acc, 1), rndMid), midShift);
        _mm_storeu_si128((__m128i *)e[c0], lo);
        _mm_storeu_si128((__m128i *)e[c1], hi);
    }
    /* Row pass. */
    for (int p = 0; p < 2; p++) {
        int j0 = p * 2, j1 = j0 + 1;
        for (int i = 0; i < 4; i++) {
            pair[0][i] = e[i][j0];
            pair[1][i] = e[i][j1];
        }
        __m256i acc = kernel(pair[0], pair[1]);
        __m128i lo = _mm_srai_epi32(_mm_add_epi32(_mm256_castsi256_si128(acc), rndEnd), bdShift);
        __m128i hi = _mm_srai_epi32(_mm_add_epi32(_mm256_extracti128_si256(acc, 1), rndEnd), bdShift);
        _mm_storeu_si128((__m128i *)(out + j0 * 4), lo);
        _mm_storeu_si128((__m128i *)(out + j1 * 4), hi);
    }
}

/* Full 4x4 HEVC DST-VII — exported, dispatched from utils/idct.c. */
void idct_4x4_hevc_avx2(const int32_t *in, int32_t *out, int bitdepth, bool epp)
{
    int epp_shift = epp ? 11 : 0;
    int bdShift = 20 - bitdepth > epp_shift ? 20 - bitdepth : epp_shift;
    tfm4x4_double(hevc_dst4_1d, in, out, /*mid*/ 7, bdShift);
}

/* Full 4x4 HEVC DCT-II — exported, dispatched from coding/hevc_recon.c. */
void idct_dct2_4x4_hevc_avx2(const int32_t *in, int32_t *out, int bdShift)
{
    tfm4x4_double(hevc_dct2_4_1d, in, out, /*mid*/ 7, bdShift);
}


/* ==================================================================== */
/*  8x8 — one full column fills the YMM's 8 int32 lanes                 */
/*                                                                      */
/*  Broadcast of y[j] (j = 0..7) to all 8 lanes needs two steps because */
/*  _mm256_shuffle_epi32 only acts within each 128-bit half:            */
/*    permute4x64_epi64  →  select the 64-bit pair containing y[j]      */
/*    shuffle_epi32      →  pick y[j] from that pair in every half      */
/* ==================================================================== */

/* One 1D 8-vector DCT-II, 8 outputs for one input column/row.
 * Basis rows are transMatrixCol[4*j] of the scalar reference in
 * coding/hevc_recon.c (nTbS == 8 selects stride 4).  y[i] = sum_j x[j]*k[j][i],
 * so each coefficient row is broadcast across all eight output lanes. */
static inline __m256i hevc_dct2_8_1d(const int32_t *x)
{
    static const int32_t k0[8] = { 64,  64,  64,  64,  64,  64,  64,  64};
    static const int32_t k1[8] = { 89,  75,  50,  18, -18, -50, -75, -89};
    static const int32_t k2[8] = { 83,  36, -36, -83, -83, -36,  36,  83};
    static const int32_t k3[8] = { 75, -18, -89, -50,  50,  89,  18, -75};
    static const int32_t k4[8] = { 64, -64, -64,  64,  64, -64, -64,  64};
    static const int32_t k5[8] = { 50, -89,  18,  75, -75, -18,  89, -50};
    static const int32_t k6[8] = { 36, -83,  83, -36, -36,  83, -83,  36};
    static const int32_t k7[8] = { 18, -50,  75, -89,  89, -75,  50, -18};
    static const int32_t *coef[8] = {k0, k1, k2, k3, k4, k5, k6, k7};

    __m256i acc = _mm256_setzero_si256();
    for (int j = 0; j < 8; j++) {
        __m256i bj = _mm256_set1_epi32(x[j]);
        __m256i cf = _mm256_loadu_si256((const __m256i *)coef[j]);
        acc = _mm256_add_epi32(acc, _mm256_mullo_epi32(bj, cf));
    }
    return acc;
}

/* Full 8x8 HEVC DCT-II inverse transform, AVX2 accelerated. */
void idct_dct2_8x8_hevc_avx2(const int32_t *in, int32_t *out, int bdShift)
{
    int32_t g[8][8];  /* intermediate: g[col][row] after column pass */
    __m128i rndMid = _mm_set1_epi32(64);     /* 1 << (7 - 1), same as scalar */
    __m128i rndEnd = _mm_set1_epi32(1 << (bdShift - 1));

    /* Column pass. */
    for (int c = 0; c < 8; c++) {
        int32_t col[8];
        for (int r = 0; r < 8; r++) col[r] = in[c + r * 8];
        __m256i acc = hevc_dct2_8_1d(col);
        /* Round (acc + 64) >> 7, split into two 128-bit halves. */
        __m128i lo = _mm256_castsi256_si128(acc);
        __m128i hi = _mm256_extracti128_si256(acc, 1);
        lo = _mm_srai_epi32(_mm_add_epi32(lo, rndMid), 7);
        hi = _mm_srai_epi32(_mm_add_epi32(hi, rndMid), 7);
        _mm_storeu_si128((__m128i *)&g[c][0], lo);
        _mm_storeu_si128((__m128i *)&g[c][4], hi);
    }
    /* Row pass. */
    for (int j = 0; j < 8; j++) {
        int32_t row[8];
        for (int i = 0; i < 8; i++) row[i] = g[i][j];
        __m256i acc = hevc_dct2_8_1d(row);
        __m128i lo = _mm256_castsi256_si128(acc);
        __m128i hi = _mm256_extracti128_si256(acc, 1);
        lo = _mm_srai_epi32(_mm_add_epi32(lo, rndEnd), bdShift);
        hi = _mm_srai_epi32(_mm_add_epi32(hi, rndEnd), bdShift);
        _mm_storeu_si128((__m128i *)(out + j * 8), lo);
        _mm_storeu_si128((__m128i *)(out + j * 8 + 4), hi);
    }
}

#endif /* __AVX2__ */

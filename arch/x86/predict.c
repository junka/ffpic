/*
 * arch/x86/predict.c — AVX2-accelerated HEVC intra prediction.
 *
 * Public entry points match the signatures in coding/predict.c so the
 * scalar wrappers there can dispatch with a single `if`.  Both operate on
 * uint16_t pixels and are called from coding/hevc_recon.c via
 * intra_sample_prediction().
 *
 * The scalar references are hevc_intra_DC/planar in coding/predict.c.  The
 * destination there is addressed as dst[x + y*stride], and every in-tree
 * caller passes stride == nTbS, so this file assumes that too and fills a
 * contiguous n×n block.
 */

#include <stdint.h>

#include "utils.h"

#ifdef __AVX2__
#include <immintrin.h>

/* Fill the whole n×n block with val.  dst is contiguous (stride == n), so
 * the block is treated as one n*n array of uint16 and written 16 samples
 * (32 bytes) at a time, with a scalar tail. */
static void fill_block_u16_avx2(uint16_t *dst, int n, uint16_t val)
{
    int total = n * n;
    __m256i vv = _mm256_set1_epi16((short)val);
    int i = 0;
    for (; i + 16 <= total; i += 16)
        _mm256_storeu_si256((__m256i *)(dst + i), vv);
    __m128i vv128 = _mm_set1_epi16((short)val);
    if (i + 8 <= total) {
        _mm_storeu_si128((__m128i *)(dst + i), vv128);
        i += 8;
    }
    for (; i < total; i++)
        dst[i] = val;
}

/* 8x8 signed host->little-endian copy of the top row, widened to int32.
 * For n > 8 the caller feeds a second chunk at top+8. */
static inline __m256i top_row_i32(const uint16_t *top)
{
    return _mm256_cvtepu16_epi32(_mm_loadu_si128((const __m128i *)top));
}

/* see 8.4.4.2.5 — DC prediction */
void hevc_intra_DC_avx2(uint16_t *dst, uint16_t *left, uint16_t *top,
                        int nTbS, int stride, int cIdx,
                        int intra_boundary_filtering_disabled_flag)
{
    (void)stride;   /* every caller passes stride == nTbS */

    /* dc = sum(left[0..n-1]) + sum(top[0..n-1]), rounded.  Both are int16
     * in practice; sum in int32 lanes to stay exact for any input. */
    uint32_t dc = 0;
    {
        __m256i acc = _mm256_setzero_si256();
        int i = 0;
        for (; i + 8 <= nTbS; i += 8) {
            __m256i l = _mm256_cvtepu16_epi32(
                            _mm_loadu_si128((const __m128i *)(left + i)));
            __m256i t = _mm256_cvtepu16_epi32(
                            _mm_loadu_si128((const __m128i *)(top + i)));
            acc = _mm256_add_epi32(acc, _mm256_add_epi32(l, t));
        }
        __m128i lo = _mm256_castsi256_si128(acc);
        __m128i hi = _mm256_extracti128_si256(acc, 1);
        __m128i s = _mm_add_epi32(lo, hi);
        s = _mm_add_epi32(s, _mm_shuffle_epi32(s, _MM_SHUFFLE(1, 0, 3, 2)));
        s = _mm_add_epi32(s, _mm_shuffle_epi32(s, _MM_SHUFFLE(2, 3, 0, 1)));
        dc = (uint32_t)_mm_cvtsi128_si32(s);
        for (; i < nTbS; i++)
            dc += left[i] + top[i];
    }
    int shift = 1;
    for (int t = nTbS; t > 1; t >>= 1) shift++;
    int dci = (int)((dc + (1u << (shift - 1))) >> shift);

    uint16_t dcu = (uint16_t)dci;

    fill_block_u16_avx2(dst, nTbS, dcu);

    if (cIdx == 0 && nTbS < 32 && intra_boundary_filtering_disabled_flag == 0) {
        dst[0] = (uint16_t)(((int)left[0] + 2 * dci + (int)top[0] + 2) >> 2);
        for (int x = 1; x < nTbS; x++)
            dst[x] = (uint16_t)(((int)top[x] + 3 * dci + 2) >> 2);
        for (int y = 1; y < nTbS; y++)
            dst[y * nTbS] = (uint16_t)(((int)left[y] + 3 * dci + 2) >> 2);
    }
}

/* see 8.4.4.2.4 — planar prediction.
 *   dst[x,y] = ((n-1-x)*left[y] + (x+1)*top[n] +
 *               (n-1-y)*top[x]  + (y+1)*left[n] + n) >> (log2(n)+1)
 * Per row only left[y]/left[n]/y are scalars; the x-varying parts are
 * (n-1-x)*left[y] + (x+1)*top[n] + (n-1-y)*top[x] + n, all int32 safe. */
void hevc_intra_planar_avx2(uint16_t *dst, uint16_t *left, uint16_t *top,
                            int nTbS, int stride)
{
    (void)stride;   /* every caller passes stride == nTbS */

    int n = nTbS;
    int log2v = 0;
    for (int t = n; t > 1; t >>= 1) log2v++;
    int shift = log2v + 1;

    int32_t c1m[64 + 8], c1p[64 + 8];
    for (int x = 0; x < n; x++) {
        c1m[x] = n - 1 - x;
        c1p[x] = x + 1;
    }
    /* Padding so the 8-lane loads at x0 == n-8 stay inside the arrays. */
    for (int x = n; x < n + 8 && x < 64 + 8; x++) {
        c1m[x] = 0;
        c1p[x] = 0;
    }
    const __m128i vshift = _mm_cvtsi32_si128(shift);

    for (int y = 0; y < n; y++) {
        __m256i ly   = _mm256_set1_epi32((int)left[y]);
        
        __m256i tn   = _mm256_set1_epi32((int)top[n]);
        __m256i yn1  = _mm256_set1_epi32(n - 1 - y);
        __m256i yp1  = _mm256_set1_epi32((y + 1) * (int)left[n] + n);
        uint16_t *row = dst + y * n;

        for (int x0 = 0; x0 < n; x0 += 8) {
            int wide = (n - x0 < 8) ? (n - x0) : 8;
            __m256i c1m_v = _mm256_loadu_si256((const __m256i *)(c1m + x0));
            __m256i c1p_v = _mm256_loadu_si256((const __m256i *)(c1p + x0));
            __m256i t     = top_row_i32(top + x0);

            __m256i sum = _mm256_add_epi32(
                _mm256_add_epi32(_mm256_mullo_epi32(ly, c1m_v),
                                 _mm256_mullo_epi32(tn, c1p_v)),
                _mm256_add_epi32(_mm256_mullo_epi32(t, yn1), yp1));
            __m256i out = _mm256_srl_epi32(sum, vshift);

            /* Values are non-negative and below 1<<16, so packus is the
             * truncation to uint16 the scalar cast performs. */
            __m128i lo = _mm256_castsi256_si128(out);
            __m128i hi = _mm256_extracti128_si256(out, 1);
            __m128i out16 = _mm_packus_epi32(lo, hi);
            if (wide == 8) {
                _mm_storeu_si128((__m128i *)(row + x0), out16);
            } else {
                __m128i mask = _mm_set_epi16(wide > 7, wide > 6, wide > 5,
                                             wide > 4, wide > 3, wide > 2,
                                             wide > 1, wide > 0);
                mask = _mm_cmpeq_epi16(mask, _mm_set1_epi16(1));
                _mm_maskmoveu_si128(out16, mask, (char *)(row + x0));
            }
        }
    }
}

#endif /* __AVX2__ */

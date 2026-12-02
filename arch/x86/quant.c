/*
 * arch/x86/quant.c — AVX2-accelerated HEVC inverse quantization (8.6.3).
 *
 * Scalar reference: coding/hevc_recon.c — scale_transform_coefficients(),
 * plain-scaling branch (scaling_list disabled).  Its inner loop is
 *     d[x + y*nTbS] = TransCoeffLevel[cIdx][xTbY+x][yTbY+y] * C
 * so the coefficient array is read with the x index outer and the output
 * is the transpose, d[y][x].  This kernel reproduces that exactly.
 *
 * TransCoeffLevel is int16_t[3][64][64]; coeffs points at
 * &TransCoeffLevel[cIdx][0][0] and a coefficient (x, y) of the transform
 * block is coeffs[x*stride + y].
 *
 * C = m*levelScale[qP%6]*(1<<qP/6) fits int32.  coeff16 * C peaks near
 * 32767 * 294912 ≈ 9.7e9, so the product needs int64; AVX2 gets there with
 * _mm256_mul_epi32 (which multiplies the even 32-bit lanes and widens to
 * int64) run twice, once on the lanes and once on the lanes shifted down.
 */

#include <stdint.h>
#include <string.h>

#ifdef __AVX2__
#include <immintrin.h>

/* Signed 64-bit right shift, n in [1, 63].  AVX2 only offers srli_epi64,
 * which fills with zeros, so the sign bits have to be put back by hand:
 * arithmetic == logical | (sign_mask << (64 - n)). */
static inline __m256i srai_epi64_avx2(__m256i v, int n)
{
    __m256i sign = _mm256_cmpgt_epi64(_mm256_setzero_si256(), v);
    __m256i srl  = _mm256_srli_epi64(v, n);
    __m256i fill = _mm256_slli_epi64(sign, 64 - n);
    return _mm256_or_si256(srl, fill);
}

/* TransCoeffLevel lives in a #pragma pack(1) struct, so the coefficients
 * need not be 2-byte aligned: read them through memcpy, not an int16_t *. */
static inline int32_t coeff_at(const uint8_t *base, int i)
{
    int16_t c;
    memcpy(&c, base + (size_t)i * sizeof(c), sizeof(c));
    return c;
}

/* One row of the output (fixed y) over x = 0..nTbS-1. */
void hevc_dequant_avx2_plain(
    const void *coeff_base, int stride,
    int32_t *out, int nTbS,
    int C, int bdShift)
{
    const int64_t round = (int64_t)1 << (bdShift - 1);
    const __m256i vC32   = _mm256_set1_epi32(C);
    const __m256i vround = _mm256_set1_epi64x(round);
    const uint8_t *coeffs = coeff_base;

    for (int y = 0; y < nTbS; y++) {
        int32_t *o_row = out + y * nTbS;
        int x = 0;

        /* Four x at a time.  The source coefficients are a column of the
         * [x][y] array, so they are gathered one scalar load each; the
         * multiply, rounding and narrowing are still vectorised. */
        for (; x + 4 <= nTbS; x += 4) {
            __m128i c4 = _mm_setr_epi32(coeff_at(coeffs, (x + 0) * stride + y),
                                        coeff_at(coeffs, (x + 1) * stride + y),
                                        coeff_at(coeffs, (x + 2) * stride + y),
                                        coeff_at(coeffs, (x + 3) * stride + y));
            __m256i cYMM = _mm256_castsi128_si256(c4);

            __m256i even = _mm256_mul_epi32(cYMM, vC32);            /* p0,p2 */
            __m256i odd  = _mm256_mul_epi32(_mm256_srli_epi64(cYMM, 32),
                                            vC32);                  /* p1,p3 */

            __m128i e = _mm256_castsi256_si128(even);
            __m128i o = _mm256_castsi256_si128(odd);
            __m256i prod = _mm256_set_m128i(_mm_unpackhi_epi64(e, o),
                                            _mm_unpacklo_epi64(e, o));

            __m256i rounded = _mm256_add_epi64(prod, vround);
            __m256i shifted = srai_epi64_avx2(rounded, bdShift);

            /* Gather the low 32 bits of each int64: shuffle pulls elements
             * 0 and 2 of each 128-bit half into the low pair, then one
             * 64-bit unpack merges the halves. */
            __m256i packed = _mm256_shuffle_epi32(shifted,
                                                  _MM_SHUFFLE(2, 0, 2, 0));
            __m128i res = _mm_unpacklo_epi64(_mm256_castsi256_si128(packed),
                                             _mm256_extracti128_si256(packed, 1));
            _mm_storeu_si128((__m128i *)(o_row + x), res);
        }

        /* Scalar tail for block sizes not divisible by 4 (shouldn't happen
         * for HEVC — nTbS ∈ {4,8,16,32} — but kept for safety). */
        for (; x < nTbS; x++) {
            int64_t scaled = (int64_t)coeff_at(coeffs, x * stride + y) * C;
            o_row[x] = (int32_t)((scaled + round) >> bdShift);
        }
    }
}

#endif /* __AVX2__ */

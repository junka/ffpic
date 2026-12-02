/*
 * arch/x86/colorspace.c — AVX2-accelerated YUV→BGRA conversion.
 *
 * A bit-exact port of cs_yuv_to_bgra() in utils/colorspace.c.  The scalar
 * caller computes the YUV→RGB coefficients (and the range scaling) and
 * passes them in; this module performs only the per-pixel arithmetic and
 * the rounding, in the same order the scalar code uses.
 *
 * cs_yuv_to_bgra() writes either 8-bit BGRA (wide == 0) or 16-bit
 * BGRA64 (wide != 0), with chroma possibly at a different bit depth than
 * luma and 4:2:0 / 4:2:2 / 4:4:4 all expressed through ss_x / ss_y.
 *
 * The int32 sums are not wide enough for 16-bit output (a 16-bit value can
 * carry 2^24 in the G term), so the arithmetic is done in float and
 * rounded exactly like the scalar: clip(v) == v <= 0 ? 0 : v >= max ? max
 * : (T)(v + 0.5f).  float is chosen over double so that the same expression
 * tree produces the same rounding as the scalar build.
 */

#include <stdint.h>

#ifdef __AVX2__
#include <immintrin.h>

/* clip_sample / clip_sample16 from utils/colorspace.c, eight lanes at once.
 * The comparisons are ordered (non-NaN), matching the scalar <= / >= tests.
 * v is already an integer-valued float in [0, max] by the time it arrives,
 * so cvttps (round toward zero) reproduces the scalar (T)(v + 0.5f). */
static inline __m256i round_clip_ps(__m256 v, float maxf)
{
    const __m256 zero = _mm256_setzero_ps();
    const __m256 half = _mm256_set1_ps(0.5f);
    const __m256 vmaxf = _mm256_set1_ps(maxf);
    __m256 r = _mm256_min_ps(_mm256_max_ps(_mm256_add_ps(v, half), zero), vmaxf);
    return _mm256_cvttps_epi32(r);
}

/* Convert eight luma/chroma lanes to eight int32 channel values.
 *
 * The scalar reference is compiled with -march=native, where GCC contracts
 * every mul+add pair into a single-rounded FMA.  Intrinsics are opaque to
 * that contraction, so the FMA forms are written out explicitly to keep the
 * last bit identical; without FMA in the target the scalar does not fuse
 * either, and the plain mul+add form matches it. */
static inline void yuv8(__m256 yf, __m256 uf, __m256 vf,
                        __m256 yscale, __m256 yoff,
                        __m256 rv, __m256 bu, __m256 gu, __m256 gv,
                        __m256 dc,
                        __m256 *R, __m256 *G, __m256 *B)
{
#ifdef __FMA__
    __m256 yy = _mm256_fmadd_ps(yf, yscale, yoff);
    __m256 uu = _mm256_sub_ps(uf, dc);
    __m256 vv = _mm256_sub_ps(vf, dc);
    *R = _mm256_fmadd_ps(rv, vv, yy);
    __m256 g_tmp = _mm256_fnmadd_ps(gu, uu, yy);
    *G = _mm256_fnmadd_ps(gv, vv, g_tmp);
    *B = _mm256_fmadd_ps(bu, uu, yy);
#else
    __m256 yy = _mm256_add_ps(_mm256_mul_ps(yf, yscale), yoff);
    __m256 uu = _mm256_sub_ps(uf, dc);
    __m256 vv = _mm256_sub_ps(vf, dc);
    *R = _mm256_add_ps(yy, _mm256_mul_ps(rv, vv));
    *G = _mm256_sub_ps(_mm256_sub_ps(yy, _mm256_mul_ps(gu, uu)),
                       _mm256_mul_ps(gv, vv));
    *B = _mm256_add_ps(yy, _mm256_mul_ps(bu, uu));
#endif
}

/* Expand four 32-bit chroma samples [c0..c3] to eight, duplicating each
 * horizontally ([c0,c0,c1,c1,c2,c2,c3,c3]) for 4:2:x subsampling. */
static inline __m256i chroma_dup(__m128i four)
{
    return _mm256_permutevar8x32_epi32(
        _mm256_castsi128_si256(four),
        _mm256_setr_epi32(0, 0, 1, 1, 2, 2, 3, 3));
}

/* Store eight pixels as 8-bit BGRA.  The four int32 channels are packed to
 * bytes in B,G,R,A order. */
static inline void store_bgra8(uint8_t *row, int x,
                               __m256i R, __m256i G, __m256i B)
{
    __m128i r16 = _mm_packus_epi32(_mm256_castsi256_si128(R),
                                   _mm256_extracti128_si256(R, 1));
    __m128i g16 = _mm_packus_epi32(_mm256_castsi256_si128(G),
                                   _mm256_extracti128_si256(G, 1));
    __m128i b16 = _mm_packus_epi32(_mm256_castsi256_si128(B),
                                   _mm256_extracti128_si256(B, 1));
    __m128i r8 = _mm_packus_epi16(r16, r16);
    __m128i g8 = _mm_packus_epi16(g16, g16);
    __m128i b8 = _mm_packus_epi16(b16, b16);

    __m128i bg = _mm_unpacklo_epi8(b8, g8);   /* b0 g0 b1 g1 ... */
    __m128i ra = _mm_unpacklo_epi8(r8, _mm_set1_epi8((char)0xFF));
    __m128i px0 = _mm_unpacklo_epi16(bg, ra); /* b0 g0 r0 a0 ... up to 3 */
    __m128i px1 = _mm_unpackhi_epi16(bg, ra);
    _mm_storeu_si128((__m128i *)(row + 4 * x), px0);
    _mm_storeu_si128((__m128i *)(row + 4 * (x + 4)), px1);
}

/* Store eight pixels in 16-bit-per-channel BGRA64 (uint16 little endian).
 * packus_epi32 saturates to 65535, which is exactly the clip_sample16
 * upper bound the caller has already applied, so the pack is the store. */
static inline void store_bgra16(uint16_t *row, int x,
                                __m256i R, __m256i G, __m256i B)
{
    __m128i r16 = _mm_packus_epi32(_mm256_castsi256_si128(R),
                                   _mm256_extracti128_si256(R, 1));
    __m128i g16 = _mm_packus_epi32(_mm256_castsi256_si128(G),
                                   _mm256_extracti128_si256(G, 1));
    __m128i b16 = _mm_packus_epi32(_mm256_castsi256_si128(B),
                                   _mm256_extracti128_si256(B, 1));

    __m128i bg_lo = _mm_unpacklo_epi16(b16, g16);  /* b0 g0 b1 g1 b2 g2 b3 g3 */
    __m128i bg_hi = _mm_unpackhi_epi16(b16, g16);
    __m128i ra_lo = _mm_unpacklo_epi16(r16, _mm_set1_epi16((short)0xFFFF));
    __m128i ra_hi = _mm_unpackhi_epi16(r16, _mm_set1_epi16((short)0xFFFF));

    uint16_t *o = row + (size_t)x * 4;
    _mm_storeu_si128((__m128i *)(o + 0), _mm_unpacklo_epi32(bg_lo, ra_lo));
    _mm_storeu_si128((__m128i *)(o + 8), _mm_unpackhi_epi32(bg_lo, ra_lo));
    _mm_storeu_si128((__m128i *)(o + 16), _mm_unpacklo_epi32(bg_hi, ra_hi));
    _mm_storeu_si128((__m128i *)(o + 24), _mm_unpackhi_epi32(bg_hi, ra_hi));
}

/* Broadcast a scalar into an __m256. */
static inline __m256 vb(float v) { return _mm256_set1_ps(v); }

/* Shared body.  in-wide is 0 for 8-bit output, non-zero for 16-bit.  The
 * caller supplies the already-derived coefficients, mirroring how the
 * scalar function computes them once before the pixel loops. */
void cs_yuv_to_bgra_avx2(uint8_t *dst, int pitch, int width, int height,
                         int wide,
                         const int16_t *Yp, const int16_t *Up, const int16_t *Vp,
                         int y_stride, int uv_stride,
                         int ss_x, int ss_y, int dc,
                         float y_scale, float y_offset,
                         float rv, float bu, float gu, float gv)
{
    const __m256 vys = vb(y_scale), vyoff = vb(y_offset);
    const __m256 vrv = vb(rv), vbu = vb(bu), vgu = vb(gu), vgv = vb(gv);
    const __m256 vdc = vb((float)dc);
    const float maxf = wide ? 65535.0f : 255.0f;

    for (int y = 0; y < height; y++) {
        const int16_t *Yr = Yp + (size_t)y * y_stride;
        const int16_t *Ur = Up + (size_t)(y >> ss_y) * uv_stride;
        const int16_t *Vr = Vp + (size_t)(y >> ss_y) * uv_stride;

        int x = 0;
        for (; x + 8 <= width; x += 8) {
            __m256 yf = _mm256_cvtepi32_ps(
                _mm256_cvtepi16_epi32(_mm_loadu_si128((const __m128i *)(Yr + x))));

            __m256 uf, vf;
            if (ss_x == 0) {
                uf = _mm256_cvtepi32_ps(_mm256_cvtepi16_epi32(
                        _mm_loadu_si128((const __m128i *)(Ur + x))));
                vf = _mm256_cvtepi32_ps(_mm256_cvtepi16_epi32(
                        _mm_loadu_si128((const __m128i *)(Vr + x))));
            } else {
                __m128i u4 = _mm_loadl_epi64((const __m128i *)(Ur + (x >> 1)));
                __m128i v4 = _mm_loadl_epi64((const __m128i *)(Vr + (x >> 1)));
                uf = _mm256_cvtepi32_ps(chroma_dup(_mm_cvtepi16_epi32(u4)));
                vf = _mm256_cvtepi32_ps(chroma_dup(_mm_cvtepi16_epi32(v4)));
            }

            __m256 R, G, B;
            yuv8(yf, uf, vf, vys, vyoff, vrv, vbu, vgu, vgv, vdc, &R, &G, &B);

            __m256i Ri = round_clip_ps(R, maxf);
            __m256i Gi = round_clip_ps(G, maxf);
            __m256i Bi = round_clip_ps(B, maxf);
            if (wide) {
                store_bgra16((uint16_t *)(dst + (size_t)y * pitch), x, Ri, Gi, Bi);
            } else {
                store_bgra8(dst + (size_t)y * pitch, x, Ri, Gi, Bi);
            }
        }
        /* Scalar tail: identical expression to cs_yuv_to_bgra. */
        for (; x < width; x++) {
            float yy = Yr[x] * y_scale + y_offset;
            float u = Ur[x >> ss_x] - dc;
            float v = Vr[x >> ss_x] - dc;
            float b = yy + bu * u, g = yy - gu * u - gv * v, r = yy + rv * v;
            if (wide) {
                uint16_t *px = (uint16_t *)(dst + (size_t)y * pitch) + (size_t)x * 4;
                px[0] = (uint16_t)(b <= 0 ? 0 : b >= 65535 ? 65535 : b + 0.5f);
                px[1] = (uint16_t)(g <= 0 ? 0 : g >= 65535 ? 65535 : g + 0.5f);
                px[2] = (uint16_t)(r <= 0 ? 0 : r >= 65535 ? 65535 : r + 0.5f);
                px[3] = 0xFFFF;
            } else {
                uint8_t *px = dst + (size_t)y * pitch + (size_t)x * 4;
                px[0] = (uint8_t)(b <= 0 ? 0 : b >= 255 ? 255 : b + 0.5f);
                px[1] = (uint8_t)(g <= 0 ? 0 : g >= 255 ? 255 : g + 0.5f);
                px[2] = (uint8_t)(r <= 0 ? 0 : r >= 255 ? 255 : r + 0.5f);
                px[3] = 0xFF;
            }
        }
    }
}

#endif /* __AVX2__ */

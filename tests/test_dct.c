#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <math.h>

#include "idct.h"
#include "utils.h"
#include "accl.h"
#ifdef ENABLE_METAL
#include "mtl_idct.h"
#endif

#define DCTSIZE (8)
#define RIGHT_SHIFT(x, n) ((x) >> (n))
#define CONST_BITS 8

/* Some C compilers fail to reduce "FIX(constant)" at compile time, thus
 * causing a lot of useless floating-point operations at run time.
 * To get around this we use the following pre-calculated constants.
 * If you change CONST_BITS you may want to add appropriate values.
 * (With a reasonable C compiler, you can just rely on the FIX() macro...)
 */

#if CONST_BITS == 8
#define FIX_0_382683433 ((int32_t)98)  /* FIX(0.382683433) */
#define FIX_0_541196100 ((int32_t)139) /* FIX(0.541196100) */
#define FIX_0_707106781 ((int32_t)181) /* FIX(0.707106781) */
#define FIX_1_306562965 ((int32_t)334) /* FIX(1.306562965) */
#else
#define FIX_0_382683433 FIX(0.382683433)
#define FIX_0_541196100 FIX(0.541196100)
#define FIX_0_707106781 FIX(0.707106781)
#define FIX_1_306562965 FIX(1.306562965)
#endif

/* We can gain a little more speed, with a further compromise in accuracy,
 * by omitting the addition in a descaling shift.  This yields an incorrectly
 * rounded result half the time...
 */

#ifndef USE_ACCURATE_ROUNDING
#undef DESCALE
#define DESCALE(x, n) RIGHT_SHIFT(x, n)
#endif

/* Multiply a int16_t variable by an int32_t constant, and immediately
 * descale to yield a int16_t result.
 */

#define MULTIPLY(var, const) ((int16_t)DESCALE((var) * (const), CONST_BITS))

static void row_fdct(int16_t *data) {
  int tmp0, tmp1, tmp2, tmp3, tmp4, tmp5, tmp6, tmp7;
  int tmp10, tmp11, tmp12, tmp13;
  int z1, z2, z3, z4, z5, z11, z13;
  int16_t *dataptr;
  int ctr;

  /* Pass 1: process rows. */

  dataptr = data;
  for (ctr = DCTSIZE - 1; ctr >= 0; ctr--) {
    tmp0 = dataptr[0] + dataptr[7];
    tmp7 = dataptr[0] - dataptr[7];
    tmp1 = dataptr[1] + dataptr[6];
    tmp6 = dataptr[1] - dataptr[6];
    tmp2 = dataptr[2] + dataptr[5];
    tmp5 = dataptr[2] - dataptr[5];
    tmp3 = dataptr[3] + dataptr[4];
    tmp4 = dataptr[3] - dataptr[4];

    /* Even part */

    tmp10 = tmp0 + tmp3; /* phase 2 */
    tmp13 = tmp0 - tmp3;
    tmp11 = tmp1 + tmp2;
    tmp12 = tmp1 - tmp2;

    // 0, 7, 3, 4, 1, 6, 2, 5
    dataptr[0] = tmp10 + tmp11; /* phase 3 */
    // printf("data0 is %d\n", dataptr[0]);
    // 0, 7, 3, 4, -1, -6, -2, -5
    dataptr[4] = tmp10 - tmp11;

    // c4 * (1 + 6 - 2 - 5 + 0 + 7 - 3 - 4)
    z1 = MULTIPLY(tmp12 + tmp13, FIX_0_707106781); /* c4 */
    dataptr[2] = tmp13 + z1;                       /* phase 5 */
    dataptr[6] = tmp13 - z1;

    /* Odd part */

    tmp10 = tmp4 + tmp5; /* phase 2 */
    tmp11 = tmp5 + tmp6;
    tmp12 = tmp6 + tmp7;

    /* The rotator is modified from fig 4-8 to avoid extra negations. */
    z5 = MULTIPLY(tmp10 - tmp12, FIX_0_382683433); /* c6 */
    z2 = MULTIPLY(tmp10, FIX_0_541196100) + z5;    /* c2-c6 */
    z4 = MULTIPLY(tmp12, FIX_1_306562965) + z5;    /* c2+c6 */
    z3 = MULTIPLY(tmp11, FIX_0_707106781);         /* c4 */

    z11 = tmp7 + z3; /* phase 5 */
    z13 = tmp7 - z3;

    dataptr[5] = z13 + z2; /* phase 6 */
    dataptr[3] = z13 - z2;
    dataptr[1] = z11 + z4;
    dataptr[7] = z11 - z4;

    dataptr += DCTSIZE; /* advance pointer to next row */
  }
}

/*
 * Perform the forward DCT on one block of samples.
 */

void ff_fdct_ifast(int16_t *data) {
  int tmp0, tmp1, tmp2, tmp3, tmp4, tmp5, tmp6, tmp7;
  int tmp10, tmp11, tmp12, tmp13;
  int z1, z2, z3, z4, z5, z11, z13;
  int16_t *dataptr;
  int ctr;

  row_fdct(data);
  printf("intermedia fast:\n");
  for (int i = 0; i < DCTSIZE; i++) {
    for (int j = 0; j < DCTSIZE; j++) {
      printf("%d ", data[DCTSIZE * i + j]);
    }
    printf("\n");
  }
  printf("\n");

  /* Pass 2: process columns. */

  dataptr = data;
  for (ctr = DCTSIZE - 1; ctr >= 0; ctr--) {
    tmp0 = dataptr[DCTSIZE * 0] + dataptr[DCTSIZE * 7];
    tmp7 = dataptr[DCTSIZE * 0] - dataptr[DCTSIZE * 7];
    tmp1 = dataptr[DCTSIZE * 1] + dataptr[DCTSIZE * 6];
    tmp6 = dataptr[DCTSIZE * 1] - dataptr[DCTSIZE * 6];
    tmp2 = dataptr[DCTSIZE * 2] + dataptr[DCTSIZE * 5];
    tmp5 = dataptr[DCTSIZE * 2] - dataptr[DCTSIZE * 5];
    tmp3 = dataptr[DCTSIZE * 3] + dataptr[DCTSIZE * 4];
    tmp4 = dataptr[DCTSIZE * 3] - dataptr[DCTSIZE * 4];

    /* Even part */

    tmp10 = tmp0 + tmp3; /* phase 2 */
    tmp13 = tmp0 - tmp3;
    tmp11 = tmp1 + tmp2;
    tmp12 = tmp1 - tmp2;

    dataptr[DCTSIZE * 0] = tmp10 + tmp11; /* phase 3 */
    dataptr[DCTSIZE * 4] = tmp10 - tmp11;

    z1 = MULTIPLY(tmp12 + tmp13, FIX_0_707106781); /* c4 */
    dataptr[DCTSIZE * 2] = tmp13 + z1;             /* phase 5 */
    dataptr[DCTSIZE * 6] = tmp13 - z1;

    /* Odd part */

    tmp10 = tmp4 + tmp5; /* phase 2 */
    tmp11 = tmp5 + tmp6;
    tmp12 = tmp6 + tmp7;

    /* The rotator is modified from fig 4-8 to avoid extra negations. */
    z5 = MULTIPLY(tmp10 - tmp12, FIX_0_382683433); /* c6 */
    z2 = MULTIPLY(tmp10, FIX_0_541196100) + z5;    /* c2-c6 */
    z4 = MULTIPLY(tmp12, FIX_1_306562965) + z5;    /* c2+c6 */
    z3 = MULTIPLY(tmp11, FIX_0_707106781);         /* c4 */

    z11 = tmp7 + z3; /* phase 5 */
    z13 = tmp7 - z3;

    dataptr[DCTSIZE * 5] = z13 + z2; /* phase 6 */
    dataptr[DCTSIZE * 3] = z13 - z2;
    dataptr[DCTSIZE * 1] = z11 + z4;
    dataptr[DCTSIZE * 7] = z11 - z4;

    dataptr++; /* advance pointer to next column */
  }
}

#define alpha(u) ((u == 0) ? (1.0f/sqrt(8)) : 0.5)

static void fdct2d8x8(int16_t *data)
{
  int u, v;
  int x, y, i;
  float buf[64];
  float temp;
  for (u = 0; u < 8; u++) {
    for (v = 0; v < 8; v++) {
        temp = 0;
        for (x = 0; x < 8; x++) {
          for (y = 0; y < 8; y++) {
            temp += (data[y * 8 + x]) *
                    (float)cos((2.0f * x + 1.0f) / 16.0f * u * M_PI) *
                    (float)cos((2.0f * y + 1.0f) / 16.0f * v * M_PI);
          }
        }
        buf[v * 8 + u] = (alpha(u) * alpha(v) * temp);
    }
  }
  for (i = 0; i < 64; i++)
    data[i] = buf[i];
}


// 实现结果实际上加上了128，保证数值由[-128, 127] -> [0, 255] 范围
void idct2d8x8(int16_t *data) {
  int x, y, u, v, i;
  float buf[64];
  float temp;

  for (x = 0; x < 8; x++) {
    for (y = 0; y < 8; y++) {
      temp = 0;
      for (u = 0; u < 8; u++) {
        for (v = 0; v < 8; v++) {
          temp += alpha(u) * alpha(v) * data[v * 8 + u] *
                  (float)cos((2.0f * x + 1.0f) / 16.0f * u * M_PI) *
                  (float)cos((2.0f * y + 1.0f) / 16.0f * v * M_PI);
        }
      }
      buf[y * 8 + x] = temp + 128;
    }
  }

  for (i = 0; i < 64; i++)
    data[i] = (int16_t)roundf(buf[i]);
}


void idct2d4x4(int16_t *data) {
  int x, y, u, v, i;
  float buf[16];
  float temp;

  for (x = 0; x < 4; x++) {
    for (y = 0; y < 4; y++) {
      temp = 0;
      for (u = 0; u < 4; u++) {
        for (v = 0; v < 4; v++) {
          temp += alpha(u) * alpha(v) * data[v * 4 + u] *
                  (float)cos((2.0f * x + 1.0f) / 8.0f * u * M_PI) *
                  (float)cos((2.0f * y + 1.0f) / 8.0f * v * M_PI);
        }
      }
      buf[y * 4 + x] = temp;
    }
  }

  for (i = 0; i < 16; i++)
    data[i] = (int16_t)roundf(buf[i]);
}

int test_verify(int size, int16_t *data, int16_t *exp)
{
  for (int i = 0; i < size; i ++) {
    if (ABS(data[i]-exp[i])>1) {
        printf("not match %d: %d vs %d\n", i, data[i], exp[i]);
        return -1;
    }
  }
  return 0;
}


int test_idct4x4(void) {
  int16_t data[] = {
    117, 115, 112, 112,
    110, 108, 103, 101,
    117, 115, 113, 113,
    111, 108, 103, 99,
  };
  int16_t data1[] = {
    117, 115, 112, 112,
    110, 108, 103, 101,
    117, 115, 113, 113,
    111, 108, 103, 99,
  };
  const struct dct_ops *dct = get_dct_ops(16);
  dct->idct_4x4(data, 12);

  // int16_t out[16];
  // idct_4x4_hevc(data1, out, 8, false);
  idct2d4x4(data1);
#if 0
  block_dump(stdout, "data", data, 4);
  // block_dump(stdout, "out", out, 4);
  block_dump(stdout, "data1", data1, 4);
#endif
  
  return test_verify(16, data, data1);
}


/* The 8x8 slot is the SSE2 port of the scalar idct_8x8_16: same matrix, same
 * rounding, same int16 round trip between the passes, so it has to match it
 * exactly - not within one step.  The DC only block comes first because that
 * shortcut is where the two could drift apart. */
static int
test_idct8x8_simd(void)
{
    int16_t data[64], want[64];
    const struct dct_ops *dct = get_dct_ops(16);
    struct accl_ops *ops;
    uint32_t seed = 7;
    int t;

    accl_ops_init();
    ops = accl_find_idct8x8();
    if (!ops) {
        return 0;               /* no 8x8 backend registered on this machine */
    }
    for (t = 0; t < 256; t++) {
        for (int i = 0; i < 64; i++) {
            seed = seed * 1103515245u + 12345u;
            data[i] = (int16_t)((int)((seed >> 16) % 240) - 120);
        }
        if (t == 0) {           /* DC only */
            memset(data, 0, sizeof(data));
            data[0] = 400;
        }
        memcpy(want, data, sizeof(data));
        ops->idct_8x8(data, 8);
        dct->idct_8x8(want, 8);
        for (int i = 0; i < 64; i++) {
            if (data[i] != want[i]) {
                printf("%s idct_8x8 differs on case %d at %d: %d vs %d\n",
                       ops->type == SIMD_TYPE_SSE2 ? "sse2" : "simd", t, i,
                       data[i], want[i]);
                accl_ops_uninit();
                return -1;
            }
        }
    }
    accl_ops_uninit();
    return 0;
}

/* The accl idct_4x4 slot holds VP8's transform, and the VP8 decoder asks for
 * the SSE2 backend (format/webp.c).  That backend used to be libwebp's
 * TransformOne - prediction plus residual - dropped into a slot that expects a
 * bare inverse transform, so it added every block's own coefficients back into
 * its residual.  A DC only block is the clearest case: its transform is flat,
 * so anything that comes out proportional to the input is that bug.
 *
 * The AVX2 backend is a different transform altogether (an HEVC shaped matrix
 * with bdShift = 20 - depth), so it is deliberately not compared here. */
static int
test_idct4x4_simd(void)
{
    int16_t data[16], want[16];
    uint32_t seed = 1;
    struct accl_ops *ops;
    int t;

    accl_ops_init();
    ops = accl_find(SIMD_TYPE_SSE2);
    if (!ops) {
        return 0;               /* no SIMD backend registered on this machine */
    }
    for (t = 0; t < 64; t++) {
        for (int i = 0; i < 16; i++) {
            seed = seed * 1103515245u + 12345u;
            data[i] = (int16_t)((int)((seed >> 16) % 400) - 200);
        }
        if (t == 0) {           /* DC only */
            memset(data, 0, sizeof(data));
            data[0] = 400;
        }
        memcpy(want, data, sizeof(data));
        ops->idct_4x4(data, 8);
        idct2d4x4(want);
        if (test_verify(16, data, want)) {
            printf("sse2 idct_4x4 mismatch on case %d\n", t);
            accl_ops_uninit();
            return -1;
        }
    }
    accl_ops_uninit();
    return 0;
}

#ifdef ENABLE_VULKAN
/* The Vulkan shader is VP8's transform like idct_4x4_16, so it agrees with it
 * to the bit.  The coefficients stay within +-2048: the shader clamps its
 * int16 first pass where the C code wraps, and real VP8 coefficients never
 * get near either. */
static int
test_idct4x4_vulkan(void)
{
    const struct dct_ops *dct = get_dct_ops(16);
    struct accl_ops *ops;
    uint32_t seed = 11;

    accl_ops_init();
    ops = accl_find(GPU_TYPE_VULKAN);
    if (!ops) {
        accl_ops_uninit();
        return 0;               /* no Vulkan GPU on this machine */
    }
    for (int t = 0; t < 256; t++) {
        int16_t got[16], want[16];
        for (int i = 0; i < 16; i++) {
            seed = seed * 1103515245u + 12345u;
            got[i] = (int16_t)((int)((seed >> 16) % 4096) - 2048);
        }
        memcpy(want, got, sizeof(got));
        ops->idct_4x4(got, 8);
        dct->idct_4x4(want, 8);
        if (memcmp(got, want, sizeof(got))) {
            printf("vulkan idct_4x4 differs from the C transform on case %d\n", t);
            accl_ops_uninit();
            return -1;
        }
    }
    accl_ops_uninit();
    return 0;
}
#endif

#ifdef ENABLE_METAL
/* The Metal kernel is the scalar idct_4x4_16 run on the GPU, so it has to
 * agree with it to the bit - through the one block accl slot, and through a
 * batch large enough to span many threadgroups and to grow the buffer.  The
 * extreme coefficients overflow the int16 first pass on purpose: the shader
 * has to wrap there exactly like the C temporaries do. */
static int
test_idct4x4_metal(void)
{
    const struct dct_ops *dct = get_dct_ops(16);
    struct accl_ops *ops;
    enum { NBLK = 5000 };
    int16_t *got, *want;
    uint32_t seed = 7;
    int ret = -1;

    accl_ops_init();
    ops = accl_find(GPU_TYPE_METAL);
    if (!ops) {
        accl_ops_uninit();
        return 0;               /* no Metal device on this machine */
    }
    got = malloc(NBLK * 16 * sizeof(int16_t));
    want = malloc(NBLK * 16 * sizeof(int16_t));
    if (!got || !want) {
        goto out;
    }
    for (int i = 0; i < NBLK * 16; i++) {
        seed = seed * 1103515245u + 12345u;
        int r = (int)((seed >> 8) & 0xffff) - 32768;
        /* mostly small values, every 16th block at full range */
        got[i] = (int16_t)(((i / 16) % 16 == 0) ? r : r / 16);
    }
    memcpy(want, got, NBLK * 16 * sizeof(int16_t));
    for (int b = 0; b < NBLK; b++) {
        dct->idct_4x4(want + b * 16, 8);
    }

    ops->idct_4x4(got, 8);
    if (memcmp(got, want, 16 * sizeof(int16_t))) {
        printf("metal idct_4x4 differs from the C transform on one block\n");
        goto out;
    }
    if (metal_idct_4x4_batch(got + 16, NBLK - 1)) {
        printf("metal idct_4x4 batch failed\n");
        goto out;
    }
    for (int i = 16; i < NBLK * 16; i++) {
        if (got[i] != want[i]) {
            printf("metal idct_4x4 batch differs in block %d at %d: %d vs %d\n",
                   i / 16, i % 16, got[i], want[i]);
            goto out;
        }
    }
    ret = 0;
out:
    free(got);
    free(want);
    accl_ops_uninit();
    return ret;
}
#endif

int test_fdct8x8(void) {
    int16_t data[64] = {
        117, 115, 112, 112, 110, 108, 103, 101, 117, 115, 113, 113, 111,
        108, 103, 99,  116, 116, 115, 113, 111, 108, 102, 98,  116, 116,
        116, 114, 111, 107, 101, 97,  116, 117, 117, 115, 111, 104, 99,
        97,  117, 118, 117, 114, 109, 102, 98,  97,  118, 118, 117, 112,
        106, 100, 98,  98,  118, 118, 117, 111, 104, 99,  98,  97,
    };
    int16_t data1[64];
    memcpy(data1, data, 64 * sizeof(int16_t));

    const struct dct_ops *dct = get_dct_ops(8);
    // int16_t out[64];
    dct->fdct_8x8(data);
    // for (int i = 0; i < 64; i ++) {
    //   data1[i] -= 128;
    // }
    fdct2d8x8(data1);
    // ff_fdct_ifast(data1);
#if 0
    block_dump(stdout, "data", data, 8);
    block_dump(stdout, "data1", data1, 8);
#endif
    return test_verify(64, data, data1);
}

int test_idct8x8_8bit(void)
{
    int16_t data[] = {
        511, 55, -11, 0, 0, 0, 0, 0, 
        05, -10, -2, 7, 0, 0, 0, -1, 
        -2, 0, 6, 0, 0, 0, 0, 0,
        0, 0, 0, 0, 1, 0, 0, 0, 
        0, 0, 0, 0, 0, 0, 0, 0,
        0, 0, 0, 0, 0, 0, 0, 0, 
        0, 0, 0, 0, 0, 0, 0, 0,
        0, 0, 0, 0, 0, 0, 0, 0
    };
    int16_t data1[64];
    memcpy(data1, data, 64 * 2);

    const struct dct_ops *dct = get_dct_ops(16);
    dct->idct_8x8(data, 16);
    idct2d8x8(data1);
#if 0
    block_dump(stdout, "data", data, 8);
    block_dump(stdout, "data1", data1, 8);
#endif

    return test_verify(64, data, data1);
}

int test_idct8x8_16bit(void)
{
    int16_t data[] = {
        873, 55, -11, 0, 0, 0, 0, 0, 
        05, -10, -2, 7, 0, 0, 0, -1, 
        -2, 0, 6, 0, 0, 0, 0, 0,
        0, 0, 0, 0, 1, 0, 0, 0, 
        0, 0, 0, 0, 0, 0, 0, 0,
        0, 0, 0, 0, 0, 0, 0, 0, 
        0, 0, 0, 0, 0, 0, 0, 0,
        0, 0, 0, 0, 0, 0, 0, 0
    };
    int16_t data1[64];
    memcpy(data1, data, 64 * 2);

    const struct dct_ops *dct = get_dct_ops(16);
    dct->idct_8x8(data, 16);
    idct2d8x8(data1);
#if 0
    block_dump(stdout, "data", data, 8);
    block_dump(stdout, "data1", data1, 8);
#endif

    return test_verify(64, data, data1);
}


int main(void)
{
    if (test_fdct8x8())
      return -1;
    if (test_idct8x8_16bit())
      return -1;
    if (test_idct4x4())
      return -1;
    if (test_idct4x4_simd())
      return -1;
    if (test_idct8x8_simd())
      return -1;
#ifdef ENABLE_VULKAN
    if (test_idct4x4_vulkan())
      return -1;
#endif
#ifdef ENABLE_METAL
    if (test_idct4x4_metal())
      return -1;
#endif
    return 0;
}

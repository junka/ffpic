#include <string.h>
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "bitstream.h"
#include "vlog.h"

#if 0
static const uint8_t BitReverseTable256[] = {
  0x00, 0x80, 0x40, 0xC0, 0x20, 0xA0, 0x60, 0xE0, 0x10, 0x90, 0x50, 0xD0, 0x30, 0xB0, 0x70, 0xF0, 
  0x08, 0x88, 0x48, 0xC8, 0x28, 0xA8, 0x68, 0xE8, 0x18, 0x98, 0x58, 0xD8, 0x38, 0xB8, 0x78, 0xF8, 
  0x04, 0x84, 0x44, 0xC4, 0x24, 0xA4, 0x64, 0xE4, 0x14, 0x94, 0x54, 0xD4, 0x34, 0xB4, 0x74, 0xF4, 
  0x0C, 0x8C, 0x4C, 0xCC, 0x2C, 0xAC, 0x6C, 0xEC, 0x1C, 0x9C, 0x5C, 0xDC, 0x3C, 0xBC, 0x7C, 0xFC, 
  0x02, 0x82, 0x42, 0xC2, 0x22, 0xA2, 0x62, 0xE2, 0x12, 0x92, 0x52, 0xD2, 0x32, 0xB2, 0x72, 0xF2, 
  0x0A, 0x8A, 0x4A, 0xCA, 0x2A, 0xAA, 0x6A, 0xEA, 0x1A, 0x9A, 0x5A, 0xDA, 0x3A, 0xBA, 0x7A, 0xFA,
  0x06, 0x86, 0x46, 0xC6, 0x26, 0xA6, 0x66, 0xE6, 0x16, 0x96, 0x56, 0xD6, 0x36, 0xB6, 0x76, 0xF6, 
  0x0E, 0x8E, 0x4E, 0xCE, 0x2E, 0xAE, 0x6E, 0xEE, 0x1E, 0x9E, 0x5E, 0xDE, 0x3E, 0xBE, 0x7E, 0xFE,
  0x01, 0x81, 0x41, 0xC1, 0x21, 0xA1, 0x61, 0xE1, 0x11, 0x91, 0x51, 0xD1, 0x31, 0xB1, 0x71, 0xF1,
  0x09, 0x89, 0x49, 0xC9, 0x29, 0xA9, 0x69, 0xE9, 0x19, 0x99, 0x59, 0xD9, 0x39, 0xB9, 0x79, 0xF9, 
  0x05, 0x85, 0x45, 0xC5, 0x25, 0xA5, 0x65, 0xE5, 0x15, 0x95, 0x55, 0xD5, 0x35, 0xB5, 0x75, 0xF5,
  0x0D, 0x8D, 0x4D, 0xCD, 0x2D, 0xAD, 0x6D, 0xED, 0x1D, 0x9D, 0x5D, 0xDD, 0x3D, 0xBD, 0x7D, 0xFD,
  0x03, 0x83, 0x43, 0xC3, 0x23, 0xA3, 0x63, 0xE3, 0x13, 0x93, 0x53, 0xD3, 0x33, 0xB3, 0x73, 0xF3, 
  0x0B, 0x8B, 0x4B, 0xCB, 0x2B, 0xAB, 0x6B, 0xEB, 0x1B, 0x9B, 0x5B, 0xDB, 0x3B, 0xBB, 0x7B, 0xFB,
  0x07, 0x87, 0x47, 0xC7, 0x27, 0xA7, 0x67, 0xE7, 0x17, 0x97, 0x57, 0xD7, 0x37, 0xB7, 0x77, 0xF7, 
  0x0F, 0x8F, 0x4F, 0xCF, 0x2F, 0xAF, 0x6F, 0xEF, 0x1F, 0x9F, 0x5F, 0xDF, 0x3F, 0xBF, 0x7F, 0xFF
};
#endif

struct bits_vec *bits_vec_alloc(uint8_t *buff, int len, uint8_t msb) {
  struct bits_vec *vec = (struct bits_vec *)malloc(sizeof(struct bits_vec));
  vec->start = vec->ptr = buff;
  vec->buff = buff;
  vec->offset = 0;
  vec->len = len;
  vec->reserve = 0;
  vec->msb = msb;
  vec->nostuff = 0;
  vec->cache = 0;
  vec->cache_ptr = buff;
  vec->cache_off = 0;
  vec->cache_bits = 0;
  return vec;
}

void bits_vec_free(struct bits_vec *v) {
  if (v->buff) {
    free(v->buff);
  }
  free(v);
}

/* ---- reader bit cache ---------------------------------------------------
 * A read used to walk the stream one bit at a time, with a function call and
 * a bounds test per bit.  Instead the next bytes are pulled into a 64 bit
 * window that always starts at the current position, so reading n bits is a
 * shift.  The window is only ever filled with bytes from within the stream;
 * past its end the missing bits read as zero, which is what the bit at a
 * time reader did too.
 */
#define BITS_CACHE_MAX (57)     /* bits one fill can hold below the top bit */

/* throw the window away; the next read rebuilds it from ptr/offset */
static inline void
bits_cache_drop(struct bits_vec *v)
{
    v->cache_bits = 0;
}

/* make sure at least n bits are waiting in the window */
static void
bits_cache_fill(struct bits_vec *v, int n)
{
    if (v->cache_ptr != v->ptr || v->cache_off != v->offset) {
        /* the position moved behind our back, start a fresh window here */
        v->cache = 0;
        v->cache_bits = 0;
        v->cache_ptr = v->ptr;
        v->cache_off = v->offset;
    }

    int want = n + 8;
    if (want > BITS_CACHE_MAX) {
        want = BITS_CACHE_MAX;
    }

    uint64_t c = v->cache;
    int bits = v->cache_bits;
    uint8_t *end = v->start + v->len;

    if (bits == 0) {
        /* first byte: the bits before the current position are consumed */
        uint8_t b = v->ptr < end ? *(v->ptr) : 0;
        if (v->msb) {
            c = ((uint64_t)b << 56) << v->offset;
        } else {
            c = (uint64_t)b >> v->offset;
        }
        bits = 8 - v->offset;
    }

    while (bits < want) {
        /* whole bytes append at the tail, which stays byte aligned */
        uint8_t *tail = v->cache_ptr + ((v->cache_off + bits) >> 3);
        uint8_t b = tail < end ? *tail : 0;
        if (v->msb) {
            c |= (uint64_t)b << (56 - bits);
        } else {
            c |= (uint64_t)b << bits;
        }
        bits += 8;
    }

    v->cache = c;
    v->cache_bits = (uint8_t)bits;
}

static inline uint32_t
bits_cache_mask(int n)
{
    return n == 32 ? 0xFFFFFFFFu : (((uint32_t)1 << n) - 1u);
}

/* take n bits out of the window and move the position forward by n */
static inline int
bits_cache_take(struct bits_vec *v, int n)
{
    int ret;
    if (v->msb) {
        ret = (int)(v->cache >> (64 - n));
        v->cache <<= n;
    } else {
        ret = (int)(v->cache & bits_cache_mask(n));
        v->cache >>= n;
    }
    v->cache_bits -= (uint8_t)n;

    int adv = v->offset + n;
    v->ptr += adv >> 3;
    v->offset = (uint8_t)(adv & 7);
    v->cache_ptr = v->ptr;
    v->cache_off = v->offset;
    return ret;
}

/* the window must be valid and holding n bits when this is called */
static inline int
bits_cache_ready(struct bits_vec *v, int n)
{
    return v->cache_bits >= n && v->cache_ptr == v->ptr &&
           v->cache_off == v->offset;
}

int bits_vec_eof_bits(struct bits_vec *v, int n) {
  if (v->ptr + (v->offset + n) / 8 - v->start > (long)v->len) {
    return 1;
  } else if (v->ptr + (v->offset + n) / 8 - v->start == (long)v->len) {
    if (v->offset + n % 8 > 8) {
      return 1;
    }
  }
  return 0;
}

int bits_vec_left_bits(struct bits_vec *v)
{
  return (v->start+v->len - v->ptr)*8 - v->offset;
}

void bits_vec_step_back(struct bits_vec *v, int n) {
  if (n <= 0) {
    return;
  }
  long pos = (long)(v->ptr - v->start) * 8 + v->offset - n;
  if (pos < 0) {
    /* never walk in front of the stream */
    pos = 0;
  }
  v->ptr = v->start + (pos >> 3);
  v->offset = (uint8_t)(pos & 7);
  bits_cache_drop(v);
}
#if 0
int 
read_bits(struct bits_vec *v, int n)
{
    uint8_t read = 0;
    int ret = 0, shift;
    if (v->offset > 0)
    {
        ret = *(v->ptr);
        if (v->msb)
            ret &= ((1 << (8 - v->offset)) - 1);
        else
            ret >>= v->offset;
        read = 8 - v->offset;
        v->ptr ++;
    }
    while (read < n) {
        ret = (ret << 8) | *(v->ptr);
        v->ptr ++;
        read += 8;
    }
    if (read > 8) {
        if (v->msb) {
            ret >>= ((read - n) % 8);
        } else {
            ret &= (((1 << read) - 1) - ((1 << 8) - 1));
            ret >>= ((read - n) % 8);
            ret |= (*(v->ptr - 1) & ((1 << ((read - n) % 8)) -1));
        }

    }
    if (v->msb)
        ret &= ((1 << n) -1);

    if((n + v->offset) % 8) {
        v->ptr --;
    }
    v->offset = ((v->offset + (n % 8)) % 8);
    return ret;
}
#endif

int bits_vec_read_bit(struct bits_vec *v) {
  /* A single bit is cheaper to pick out of the byte directly than to pull a
   * window in for it, and some coders walk a Huffman tree one bit at a time.
   * The burst of bits the window may be holding is now behind the cursor, so
   * drop it. */
  v->cache_bits = 0;
  if (v->ptr - v->start >= (long)v->len) {
    // coders peek a few bits past the last byte to fill their lookup key;
    // pad with zeros rather than reading outside the buffer
    v->offset++;
    if (v->offset == 8) {
      v->ptr++;
      v->offset = 0;
    }
    return 0;
  }
  int ret, shift;
  if (v->msb)
    shift = 7 - v->offset;
  else
    shift = v->offset;
  ret = (*(v->ptr) >> shift) & 0x1;
  v->offset++;
  if (v->offset == 8) {
    v->ptr++;
    v->offset = 0;
  }
  return ret;
}

int bits_vec_read_bits(struct bits_vec *v, int n) {
  if (n <= 0) {
    return 0;
  }
  if (n == 1) {
    return bits_vec_read_bit(v);
  }
  if (n <= 32) {
    if (!bits_cache_ready(v, n)) {
      bits_cache_fill(v, n);
    }
    return bits_cache_take(v, n);
  }
  /* a read this wide would not fit an int anyway; keep the old behaviour */
  int ret = 0;
  for (int i = 0; i < n; i++) {
    int a = bits_vec_read_bit(v);
    if (v->msb) {
      ret = ((ret << 1) | a);
    } else {
      ret |= (a << i);
    }
  }
  return ret;
}

int bits_vec_peek_bits(struct bits_vec *v, int n) {
  if (n <= 0) {
    return 0;
  }
  if (n > 32) {
    n = 32;
  }
  if (!bits_cache_ready(v, n)) {
    bits_cache_fill(v, n);
  }
  if (v->msb) {
    return (int)(v->cache >> (64 - n));
  }
  return (int)(v->cache & bits_cache_mask(n));
}

void bits_vec_consume_bits(struct bits_vec *v, int n) {
  if (n <= 0) {
    return;
  }
  if (n > 32) {
    bits_vec_skip_bits(v, n);
    return;
  }
  if (!bits_cache_ready(v, n)) {
    bits_cache_fill(v, n);
  }
  (void)bits_cache_take(v, n);
}

void bits_vec_skip_bits(struct bits_vec *v, int n) {
  if (n <= 0) {
    return;
  }
  /* unsigned so that a caller handing us a silly bit count cannot overflow */
  unsigned adv = (unsigned)v->offset + (unsigned)n;
  v->ptr += adv >> 3;
  v->offset = (uint8_t)(adv & 7);
  bits_cache_drop(v);
}

int bits_vec_aligned(struct bits_vec *v) {
  if (v->offset == 0) {
    return 1;
  }
  return 0;
}

int bits_vec_test_bit(struct bits_vec *v) {
  int shift;
  /* past the last byte there is nothing to peek at; read it as 0 like
   * the reader does */
  if (v->ptr >= v->start + v->len) {
    return 0;
  }
  if (v->msb)
    shift = 7 - v->offset;
  else
    shift = v->offset;
  return (*(v->ptr) >> shift) & 0x1;
}

void bits_vec_reset_border(struct bits_vec *v) {
  if (v->offset) {
    v->ptr++;
    v->offset = 0;
    bits_cache_drop(v);
  }
}

int bits_vec_position(struct bits_vec *v) {
  return (v->ptr - v->start) * 8 + v->offset;
}

/* Read a num bit value from stream and add base */
int bits_vec_read_bits_base(struct bits_vec *v, int n, int base) {
  return base + (n ? bits_vec_read_bits(v, n) : 0);
}

void bits_vec_dump(struct bits_vec *v) {
  fprintf(vlog_get_stream(),
          "stream start %p, current %ld, len %d, bits in use %d\n",
          (void *)v->start, v->ptr - v->start, v->len, v->offset);
}

void bits_vec_reinit_cur(struct bits_vec *v) {
  assert(v->offset == 0);
  v->len -= (v->ptr - v->start);
  v->start = v->ptr;
  bits_cache_drop(v);
}

//--- below is for bitstream writer ---
#define DELTA_PART (4096)
#define INIT_PART (2048)
struct bits_vec *bits_writer_reserve(uint8_t msb, uint8_t nostuff) {
  struct bits_vec *vec = (struct bits_vec *)malloc(sizeof(struct bits_vec));
  // the writer ors every bit into the byte it fills, so those bytes must be zero
  vec->buff = vec->start = vec->ptr = calloc(INIT_PART, 1);
  vec->offset = 0;
  vec->len = 0;
  vec->reserve = INIT_PART;
  vec->msb = msb;
  vec->nostuff = nostuff;
  vec->cache = 0;
  vec->cache_ptr = vec->ptr;
  vec->cache_off = 0;
  vec->cache_bits = 0;
  return vec;
}

/* Make room for at least need more bytes past len.  The writer ors bits
 * into the bytes it fills, so the new space must start out zero. */
static int bits_writer_grow(struct bits_vec *v, int need) {
  if (v->len + need < v->reserve) {
    return 0;
  }
  int reserve = v->reserve + (need > DELTA_PART ? need : DELTA_PART);
  uint8_t *b = realloc(v->buff, (size_t)reserve);
  if (!b) {
    return -1;
  }
  memset(b + v->reserve, 0, (size_t)(reserve - v->reserve));
  v->start = v->buff = b;
  v->ptr = b + v->len;
  v->cache_ptr = v->ptr;
  v->reserve = reserve;
  return 0;
}

void bits_vec_write_bit(struct bits_vec *v, int8_t a) {
  int shift;
  if (v->msb)
    shift = 7 - v->offset;
  else
    shift = v->offset;
  *(v->ptr) |= ((a & 0x1) << shift);
  v->offset++;
  if (v->offset == 8) {
    if (bits_writer_grow(v, 2) < 0) {
        return;
    }
    v->offset = 0;
    v->len++;
    v->ptr++;
    if (!v->nostuff && *(v->ptr-1) == 0xFF) {
        *(v->ptr) = 0;
        v->ptr++;
        v->len++;
    }
  }
}

void bits_vec_write_bits(struct bits_vec *v, int a, int n) {
  int val = a;
  if (v->offset == 0) {
    /* room for every byte, a stuffing zero after each, and one spare */
    if (bits_writer_grow(v, 2 * (n / 8 + 1) + 1) < 0) {
        return;
    }
    uint8_t b;
    while (n >=8) {
        if (v->msb) {
          b = (val >> (n - 8)) & 0xFF;
          val -= (b << (n-8));
        } else {
          b = (val)&0xFF;
          val >>= 8;
        }
        *v->ptr = b;
        v->ptr++;
        v->len++;
        if (!v->nostuff && b == 0xFF) {
          *(v->ptr) = 0;
          v->ptr++;
          v->len++;
        }
        n-=8;
    }
    if (n>0) {
        if (v->msb) {
          b = (val << (8 - n)) & 0xFF;
        } else {
          b = (val) & 0xFF;
        }
        *v->ptr = b;
        v->offset = n;
    }
  } else {
    for (int i = 0; i < n; i++) {
        int8_t b;
        if (v->msb) {
            b = (val >> (n - 1 - i)) & 0x1;
        } else {
            b = (val >> i) & 0x1;
        }
        bits_vec_write_bit(v, b);
    }
  }
}

void bits_vec_align_byte(struct bits_vec *v) {
  if (v->offset > 0) {
    bits_vec_write_bits(v, 0, 8 - v->offset);
  }
}

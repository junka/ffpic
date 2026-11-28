#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>

#include "bitstream.h"
#include "deflate.h"
#include "vlog.h"
#include "byteorder.h"

extern uint32_t adler32(const void *data, unsigned int length);

VLOG_REGISTER(deflate, INFO)

struct deflate_tree {
    uint16_t counts[16]; /* Number of codes with a given length */
    uint16_t symbols[288]; /* Symbols sorted by code */
    int max_sym;
};

struct deflate_decoder {
    struct bits_vec *v;

    uint8_t *dest_start;
    uint8_t *dest;
    uint8_t *dest_end;

    struct deflate_tree ltree; /* Literal/length tree */
    struct deflate_tree dtree; /* Distance tree */
};


enum {
    BTYPE_NOCOMPRESSION = 0,
    BTYPE_COMPRESSED_WITH_FIXED_HUFFMAN = 1,
    BTYPE_COMPRESSED_WITH_DYNAMIC_HUFFMAN = 2,
};


/* Build fixed Huffman trees */
static void
build_fixed_trees(struct deflate_tree *lt, struct deflate_tree *dt)
{
    int i;

    /* Build fixed literal/length tree */
    for (i = 0; i < 16; ++i) {
        lt->counts[i] = 0;
    }

    lt->counts[7] = 24;
    lt->counts[8] = 152;
    lt->counts[9] = 112;

    for (i = 0; i < 24; ++i) {
        lt->symbols[i] = 256 + i;
    }
    for (i = 0; i < 144; ++i) {
        lt->symbols[24 + i] = i;
    }
    for (i = 0; i < 8; ++i) {
        lt->symbols[24 + 144 + i] = 280 + i;
    }
    for (i = 0; i < 112; ++i) {
        lt->symbols[24 + 144 + 8 + i] = 144 + i;
    }

    lt->max_sym = 285;

    /* Build fixed distance tree */
    for (i = 0; i < 16; ++i) {
        dt->counts[i] = 0;
    }

    dt->counts[5] = 32;

    for (i = 0; i < 32; ++i) {
        dt->symbols[i] = i;
    }

    dt->max_sym = 29;
}

/* Given an array of code lengths, build a tree */
static int
deflate_build_tree(struct deflate_tree *t, const uint8_t *lengths,
                           uint32_t num)
{
    uint16_t offs[16];
    uint32_t num_codes, available, i;

    assert(num <= 288);

    for (int i = 0; i < 16; ++i) {
        t->counts[i] = 0;
    }

    t->max_sym = -1;

    /* Count number of codes for each non-zero length */
    for (i = 0; i < num; ++i) {
        assert(lengths[i] <= 15);

        if (lengths[i]) {
            t->max_sym = i;
            t->counts[lengths[i]]++;
        }
    }

    /* Compute offset table for distribution sort */
    for (available = 1, num_codes = 0, i = 0; i < 16; ++i) {
        uint32_t used = t->counts[i];

        /* Check length contains no more codes than available */
        if (used > available) {
            return -1;
        }
        available = 2 * (available - used);

        offs[i] = num_codes;
        num_codes += used;
    }

    /*
     * Check all codes were used, or for the special case of only one
     * code that it has length 1
     */
    if ((num_codes > 1 && available > 0)
     || (num_codes == 1 && t->counts[1] != 1)) {
        return -1;
    }

    /* Fill in symbols sorted by code */
    for (i = 0; i < num; ++i) {
        if (lengths[i]) {
            t->symbols[offs[lengths[i]]++] = i;
        }
    }

    /*
     * For the special case of only one code (which will be 0) add a
     * code 1 which results in a symbol that is too large
     */
    if (num_codes == 1) {
        t->counts[1] = 2;
        t->symbols[1] = t->max_sym + 1;
    }

    return 0;
}

/* Inflate an uncompressed block of data */
static int 
deflate_nocompression_block(struct deflate_decoder *d)
{
    int length, invlength;

    /* Get length */
    length = READ_BITS(d->v, 16);

    /* Get one's complement of length */
    invlength = READ_BITS(d->v, 16);

    VDBG(deflate, "no compression %d, %d", length, invlength);
    /* Check length */
    if (length != (~invlength & 0x0000FFFF)) {
        return -2;
    }

    // EOF_BITS is a yes/no predicate, the raw copy needs this many bits left
    if (bits_vec_left_bits(d->v) < length * 8) {
        return -3;
    }

    if (d->dest_end - d->dest < length) {
        return -4;
    }

    /* Copy block */
    while (length--) {
        *d->dest++ = READ_BITS(d->v, 8);
    }

    /* Make sure we start next block on a byte boundary */
    RESET_BORDER(d->v);

    return 0;
}

/* Given a data stream and a tree, decode a symbol */
static int
deflate_decode_symbol(struct bits_vec *v, const struct deflate_tree *t)
{
    int base = 0, offs = 0;
    int len;

    /*
     * Get more bits while code index is above number of codes
     *
     * Rather than the actual code, we are computing the position of the
     * code in the sorted order of codes, which is the index of the
     * corresponding symbol.
     *
     * Conceptually, for each code length (level in the tree), there are
     * counts[len] leaves on the left and internal nodes on the right.
     * The index we have decoded so far is base + offs, and if that
     * falls within the leaves we are done. Otherwise we adjust the range
     * of offs and add one more bit to it.
     */
    for (len = 1; ; ++len) {
        offs = 2 * offs + READ_BIT(v);

        assert(len <= 15);

        if (offs < t->counts[len]) {
            break;
        }

        base += t->counts[len];
        offs -= t->counts[len];
    }

    assert(base + offs >= 0 && base + offs < 288);

    return t->symbols[base + offs];
}


/* Given a stream and two trees, inflate a block of data */
static int
deflate_block_data(struct deflate_decoder *d, struct deflate_tree *lt,
                    struct deflate_tree *dt)
{
    /* Extra bits and base tables for length codes */
    static const uint8_t length_bits[30] = {
        0, 0, 0, 0, 0, 0, 0, 0, 1, 1,
        1, 1, 2, 2, 2, 2, 3, 3, 3, 3,
        4, 4, 4, 4, 5, 5, 5, 5, 0, 127
    };

    static const uint16_t length_base[30] = {
         3,  4,  5,   6,   7,   8,   9,  10,  11,  13,
        15, 17, 19,  23,  27,  31,  35,  43,  51,  59,
        67, 83, 99, 115, 131, 163, 195, 227, 258,   0
    };

    /* Extra bits and base tables for distance codes */
    static const uint8_t dist_bits[30] = {
        0, 0,  0,  0,  1,  1,  2,  2,  3,  3,
        4, 4,  5,  5,  6,  6,  7,  7,  8,  8,
        9, 9, 10, 10, 11, 11, 12, 12, 13, 13
    };

    static const uint16_t dist_base[30] = {
           1,    2,    3,    4,    5,    7,    9,    13,    17,    25,
          33,   49,   65,   97,  129,  193,  257,   385,   513,   769,
        1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577
    };

    for (;;) {
        int sym = deflate_decode_symbol(d->v, lt);

        if (sym < 256) {
            if (d->dest == d->dest_end) {
                return -2;
            }
            *d->dest++ = sym;
        }
        else {
            int length, dist, offs;

            /* Check for end of block */
            if (sym == 256) {
                return 0;
            }

            /* Check sym is within range and distance tree is not empty */
            if (sym > lt->max_sym || sym - 257 > 28 || dt->max_sym == -1) {
                VERR(deflate, "error for sym");
                return -1;
            }

            sym -= 257;

            /* Possibly get more bits from length code */
            length = READ_BITS_BASE(d->v, length_bits[sym], length_base[sym]);

            dist = deflate_decode_symbol(d->v, dt);

            /* Check dist is within range */
            if (dist > dt->max_sym || dist > 29) {
                VERR(deflate, "error for dist");
                return -1;
            }

            /* Possibly get more bits from distance code */
            offs = READ_BITS_BASE(d->v, dist_bits[dist],
                                     dist_base[dist]);

            if (offs > d->dest - d->dest_start) {
                return -1;
            }

            if (d->dest_end - d->dest < length) {
                return -2;
            }

            /* Copy match */
            for (int i = 0; i < length; ++i) {
                d->dest[i] = d->dest[i - offs];
            }
            d->dest += length;
        }
    }
}

/* Given a data stream, decode dynamic trees from it */
static int
deflate_decode_trees(struct deflate_decoder *d, struct deflate_tree *lt,
                     struct deflate_tree *dt)
{
    uint8_t lengths[288 + 32];

    /* Special ordering of code length codes */
    static const uint8_t clcidx[19] = {
        16, 17, 18, 0,  8, 7,  9, 6, 10, 5,
        11,  4, 12, 3, 13, 2, 14, 1, 15
    };

    uint32_t hlit, hdist, hclen;
    uint32_t num, length;
    int res;

    /* Get 5 bits HLIT (257-286) */
    hlit = READ_BITS_BASE(d->v, 5, 257);

    /* Get 5 bits HDIST (1-32) */
    hdist = READ_BITS_BASE(d->v, 5, 1);

    /* Get 4 bits HCLEN (4-19) */
    hclen = READ_BITS_BASE(d->v, 4, 4);

    VDBG(deflate, "hlit %d, hdist %d, hclen %d", hlit, hdist, hclen);

    /*
     * The RFC limits the range of HLIT to 286, but lists HDIST as range
     * 1-32, even though distance codes 30 and 31 have no meaning. While
     * we could allow the full range of HLIT and HDIST to make it possible
     * to decode the fixed trees with this function, we consider it an
     * error here.
     *
     * See also: https://github.com/madler/zlib/issues/82
     */
    if (hlit > 286 || hdist > 30) {
        return -1;
    }

    for (int i = 0; i < 19; ++i) {
        lengths[i] = 0;
    }

    /* Read code lengths for code length alphabet */
    for (uint32_t i = 0; i < hclen; ++i) {
        /* Get 3 bits code length (0-7) */
        lengths[clcidx[i]] = READ_BITS(d->v, 3);
    }

    /* Build code length tree (in literal/length tree to save space) */
    res = deflate_build_tree(lt, lengths, 19);

    if (res != 0) {
        return res;
    }

    /* Check code length tree is not empty */
    if (lt->max_sym == -1) {
        return -1;
    }

    /* Decode code lengths for the dynamic trees */
    for (num = 0; num < hlit + hdist; ) {
        int sym = deflate_decode_symbol(d->v, lt);

        if (sym > lt->max_sym) {
            return -1;
        }

        switch (sym) {
        case 16:
            /* Copy previous code length 3-6 times (read 2 bits) */
            if (num == 0) {
                return -1;
            }
            sym = lengths[num - 1];
            length = READ_BITS_BASE(d->v, 2, 3);
            break;
        case 17:
            /* Repeat code length 0 for 3-10 times (read 3 bits) */
            sym = 0;
            length = READ_BITS_BASE(d->v, 3, 3);
            break;
        case 18:
            /* Repeat code length 0 for 11-138 times (read 7 bits) */
            sym = 0;
            length = READ_BITS_BASE(d->v, 7, 11);
            break;
        default:
            /* Values 0-15 represent the actual code lengths */
            length = 1;
            break;
        }

        if (length > hlit + hdist - num) {
            return -1;
        }

        while (length--) {
            lengths[num++] = sym;
        }
    }

    /* Check EOB symbol is present */
    if (lengths[256] == 0) {
        return -1;
    }

    /* Build dynamic trees */
    res = deflate_build_tree(lt, lengths, hlit);

    if (res != 0) {
        return res;
    }

    res = deflate_build_tree(dt, lengths + hlit, hdist);

    if (res != 0) {
        return res;
    }

    return 0;
}

/* Inflate a block of data compressed with fixed Huffman trees */
static int
deflate_fixed_block(struct deflate_decoder *d)
{
    /* Build fixed Huffman trees */
    build_fixed_trees(&d->ltree, &d->dtree);

    /* Decode block using fixed trees */
    return deflate_block_data(d, &d->ltree, &d->dtree);
}

/* Inflate a block of data compressed with dynamic Huffman trees */
static int
deflate_dynamic_block(struct deflate_decoder *d)
{
    /* Decode trees from stream */
    int res = deflate_decode_trees(d, &d->ltree, &d->dtree);
    if (res != 0) {
        VERR(deflate, "decode trees error");
        return res;
    }

    /* Decode block using decoded trees */
    return deflate_block_data(d, &d->ltree, &d->dtree);
}


int 
deflate_decode(uint8_t* compressed, int compressed_length, uint8_t* decompressed, int* decomp_len)
{
    unsigned bfinal = 0;

    struct zlib_header h;
    uint16_t check;
    // uint32_t adler32 = *(uint32_t *)(compressed + compressed_length - 4);

    memcpy(&h, compressed, 2);
    if (h.compress_method != 8) {
        VERR(deflate, "not deflate, cm %d", h.compress_method);
    }
    memcpy(&check, &h, 2);
    if( SWAP(check) % 31) {
        VERR(deflate, "fcheck zlib error, fcheck %x", h.FCHECK);
    }
    if (h.compression_info > 7) {
        VERR(deflate, "too big window for lz77 not allowed %d", h.compression_info);
    }
    //PNG does not have a preset dict, so 
    if (h.preset_dict) {
        VERR(deflate, "for png preset dict should not be set");
    }
    compressed += 2;

    /* Initialise data */
    struct deflate_decoder d = {
        .dest = decompressed,
        .dest_start = decompressed,
        .dest_end = decompressed + *decomp_len,
    };

    /* first two bytes zlib header and last four bytes adler32 */
    d.v = bits_vec_alloc(compressed, compressed_length - 6, BITS_LSB);

     while (!bfinal)
     {
        uint32_t btype;
        int res;

        /* Read final block flag */
        bfinal = READ_BIT(d.v);
        /* Read block type (2 bits) */
        btype = READ_BITS(d.v, 2);

        VDBG(deflate, "btype %d", btype);
        /* Decompress block */
        switch (btype) {
        case BTYPE_NOCOMPRESSION:
            /* skip any remaining bits in byte */
            RESET_BORDER(d.v);
            res = deflate_nocompression_block(&d);
            break;
        case BTYPE_COMPRESSED_WITH_FIXED_HUFFMAN:
            res = deflate_fixed_block(&d);
            break;
        case BTYPE_COMPRESSED_WITH_DYNAMIC_HUFFMAN:
            /* Decompress block with dynamic Huffman trees */
            res = deflate_dynamic_block(&d);
            break;
        default:
            res = -1;
            break;
        }

        if (res != 0) {
            VERR(deflate, "deflate error %d", res);
        }
    }
    *decomp_len = d.dest - d.dest_start;

    free(d.v);

    return 0;
}

/* ================================================================
 * ENCODER SECTION
 * ================================================================ */

/* Fixed Huffman code table: symbol -> (code, nbits).
 * From RFC 1951 §3.2.6. Canonical Huffman codes.
 * For litlen codes, codes[0..287] are valid.
 * For distance codes, codes_d[0..31] are valid (all 5 bits).
 */

static const uint16_t length_base[29] = {
     3,  4,  5,   6,   7,   8,   9,  10,  11,  13,
    15, 17, 19,  23,  27,  31,  35,  43,  51,  59,
    67, 83, 99, 115, 131, 163, 195, 227, 258
};
static const uint8_t length_extras[29] = {
    0, 0, 0, 0, 0, 0, 0, 0, 1, 1,
    1, 1, 2, 2, 2, 2, 3, 3, 3, 3,
    4, 4, 4, 4, 5, 5, 5, 5, 0
};

static const uint16_t dist_base[30] = {
       1,    2,    3,    4,    5,    7,    9,    13,    17,    25,
      33,   49,   65,   97,  129,  193,  257,   385,   513,   769,
    1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577
};
static const uint8_t dist_extras[30] = {
    0, 0,  0,  0,  1,  1,  2,  2,  3,  3,
    4, 4,  5,  5,  6,  6,  7,  7,  8,  8,
    9, 9, 10, 10, 11, 11, 12, 12, 13, 13
};

/* Return the fixed Huffman code for a literal/length symbol (0..287),
 * and set *nbits to the code length. */
static int
fixed_litlen_code(int sym, int *nbits)
{
    if (sym <= 143) {
        *nbits = 8;
        return sym + 48;     /* 00110000 + sym */
    } else if (sym <= 255) {
        *nbits = 9;
        return sym + 256;    /* 110010000 + (sym-144) ... 144+256=400=110010000 */
    } else if (sym <= 279) {
        *nbits = 7;
        return sym - 256;    /* 0000000 + (sym-256) */
    } else if (sym <= 287) {
        *nbits = 8;
        return sym - 88;     /* 280: 280-88=192=11000000 */
    }
    *nbits = 0;
    return 0;
}

/* RFC 1951 3.2.5: a length or distance is sent as the code whose base is
 * the largest one not above it, plus the difference in extra bits */
static int
length_to_code(int length, int *out_extras)
{
    int i = 28;
    while (i > 0 && length_base[i] > length) {
        i--;
    }
    *out_extras = length_extras[i];
    return 257 + i;
}

static int
dist_to_code(int dist, int *out_extras)
{
    int i = 29;
    while (i > 0 && dist_base[i] > dist) {
        i--;
    }
    *out_extras = dist_extras[i];
    return i;
}

/* Write a Huffman code MSB-first into the BITS_LSB bit writer.
 * Per RFC 1951: "The Huffman codes are packed starting with the
 * most significant bit of the code." Bits are packed LSB-first
 * within each byte, so we write MSB of code into the LSB of the byte. */
static void
write_huffman_code(struct bits_vec *v, int code, int nbits)
{
    for (int i = nbits - 1; i >= 0; i--) {
        bits_vec_write_bit(v, (code >> i) & 1);
    }
}

/* LZ77 hash chain parameters */
#define HASH_BITS    15
#define HASH_SIZE    (1 << HASH_BITS)   /* 32768 */
#define MAX_WINDOW   32768
#define MIN_MATCH    3
#define MAX_MATCH    258
#define MAX_CHAIN    64                 /* max entries to walk per position */

/* Compute a 3-byte hash */
static inline unsigned
hash3(const uint8_t *p)
{
    /* multiplicative hash, fits in HASH_BITS */
    unsigned h = ((unsigned)p[0] << 10) ^ ((unsigned)p[1] << 5) ^ (unsigned)p[2];
    return h & (HASH_SIZE - 1);
}

/* Find the longest match at position pos in data[0..in_len-1].
 * Returns match length (0 if no match found), and *out_dist = distance. */
static int
lz77_match(const uint8_t *data, int in_len, int pos,
           const int *heads, const int *prev, int *out_dist)
{
    if (pos + MIN_MATCH > in_len) return 0;

    unsigned h = hash3(data + pos);
    int best_len = 0;
    int best_dist = 0;
    int chain_left = MAX_CHAIN;

    int j = heads[h];
    while (j >= 0 && chain_left-- > 0) {
        int dist = pos - j;
        if (dist > MAX_WINDOW) break;
        if (dist < 1) { j = prev[j]; continue; }

        /* Quick check: first byte must match */
        if (data[j] != data[pos]) { j = prev[j]; continue; }

        /* Compute match length */
        int max_possible = in_len - pos;
        if (max_possible > MAX_MATCH) max_possible = MAX_MATCH;
        int len = 0;
        while (len < max_possible && data[j + len] == data[pos + len]) len++;

        if (len > best_len) {
            best_len = len;
            best_dist = dist;
            if (len == MAX_MATCH) break;
        }
        j = prev[j];
    }

    if (best_len >= MIN_MATCH) {
        *out_dist = best_dist;
        return best_len;
    }
    return 0;
}

/* One LZ77 decision: a literal (len 0) or a length/distance pair */
struct lz_token {
    uint16_t len;
    uint16_t dist;
    uint8_t lit;
};

/* Turn data[0..block_len) into tokens and return the size in bits of the
 * fixed Huffman block they make (header and end of block included). */
static int64_t
lz77_tokens(const uint8_t *data, int block_len, struct lz_token *tok,
            int *ntok)
{
    int *heads = malloc(HASH_SIZE * sizeof(int));
    int *prev = malloc((size_t)(block_len ? block_len : 1) * sizeof(int));
    int64_t bits = 3 + 7;               /* header, end of block */
    int n = 0;

    if (!heads || !prev) {
        free(heads);
        free(prev);
        return -1;
    }
    for (int i = 0; i < HASH_SIZE; i++) {
        heads[i] = -1;
    }
    for (int pos = 0; pos < block_len;) {
        if (pos + MIN_MATCH <= block_len) {
            unsigned h = hash3(data + pos);
            prev[pos] = heads[h];
            heads[h] = pos;
        }
        int dist = 0, nb = 0, ex = 0;
        int mlen = lz77_match(data, block_len, pos, heads, prev, &dist);
        if (mlen >= MIN_MATCH) {
            int lcode = length_to_code(mlen, &ex);
            fixed_litlen_code(lcode, &nb);
            bits += nb + ex;
            dist_to_code(dist, &ex);
            bits += 5 + ex;
            tok[n++] = (struct lz_token){(uint16_t)mlen, (uint16_t)dist, 0};
            /* the positions a match covers still go into the hash chains */
            for (int k = 1; k < mlen && pos + k + MIN_MATCH <= block_len; k++) {
                unsigned h = hash3(data + pos + k);
                prev[pos + k] = heads[h];
                heads[h] = pos + k;
            }
            pos += mlen;
        } else {
            fixed_litlen_code(data[pos], &nb);
            bits += nb;
            tok[n++] = (struct lz_token){0, 0, data[pos]};
            pos++;
        }
    }
    free(heads);
    free(prev);
    *ntok = n;
    return bits;
}

/* Append one block to the stream in bf: fixed Huffman when that is smaller
 * than storing the bytes, a stored block otherwise.  The blocks share one
 * bit stream; only a stored block aligns to a byte, after its header. */
static int
emit_block(struct bits_vec *bf, const uint8_t *data, int block_len, int bfinal)
{
    struct lz_token *tok = malloc((size_t)(block_len ? block_len : 1) *
                                  sizeof(*tok));
    int ntok = 0;
    int64_t fixed_bits = tok ? lz77_tokens(data, block_len, tok, &ntok) : -1;
    /* a stored block: 3 header bits, padding to the byte, LEN, NLEN, data */
    int64_t stored_bits = 3 + 7 + 32 + (int64_t)block_len * 8;

    if (fixed_bits >= 0 && fixed_bits < stored_bits) {
        WRITE_BITS(bf, (bfinal & 1) | (BTYPE_COMPRESSED_WITH_FIXED_HUFFMAN << 1), 3);
        for (int i = 0; i < ntok; i++) {
            int nb, ex, code;
            if (!tok[i].len) {
                code = fixed_litlen_code(tok[i].lit, &nb);
                write_huffman_code(bf, code, nb);
                continue;
            }
            int lcode = length_to_code(tok[i].len, &ex);
            code = fixed_litlen_code(lcode, &nb);
            write_huffman_code(bf, code, nb);
            if (ex > 0) {
                WRITE_BITS(bf, tok[i].len - length_base[lcode - 257], ex);
            }
            int dcode = dist_to_code(tok[i].dist, &ex);
            /* fixed distance codes are the 5 bit code number itself */
            write_huffman_code(bf, dcode, 5);
            if (ex > 0) {
                WRITE_BITS(bf, tok[i].dist - dist_base[dcode], ex);
            }
        }
        int nb, code = fixed_litlen_code(256, &nb);
        write_huffman_code(bf, code, nb);
    } else {
        WRITE_BITS(bf, bfinal & 1, 3);          /* BTYPE 00 */
        ALIGN_BYTE(bf);
        WRITE_BITS(bf, block_len & 0xFFFF, 16);
        WRITE_BITS(bf, ~block_len & 0xFFFF, 16);
        for (int i = 0; i < block_len; i++) {
            WRITE_BITS(bf, data[i], 8);
        }
    }
    free(tok);
    return 0;
}

#define MAX_BLOCK_INPUT 65535   /* max input per deflate block */

int
deflate_encode_zlib(const uint8_t *in, int in_len, uint8_t *out, int out_cap)
{
    if (in_len <= 0) return -1;
    if (out_cap < 8) return -1;

    struct bits_vec *bf = bits_writer_reserve(BITS_LSB, 1);
    if (!bf) return -1;
    /* zlib header: CMF=0x78 (deflate, 32K window), FLG=0x9C */
    WRITE_BITS(bf, 0x78, 8);
    WRITE_BITS(bf, 0x9C, 8);

    const uint8_t *src = in;
    int remaining = in_len;
    while (remaining > 0) {
        int chunk = remaining > MAX_BLOCK_INPUT ? MAX_BLOCK_INPUT : remaining;
        emit_block(bf, src, chunk, remaining == chunk);
        src += chunk;
        remaining -= chunk;
    }
    ALIGN_BYTE(bf);

    /* Adler32 trailer, most significant byte first */
    uint32_t adl = adler32(in, in_len);
    int p = (int)bf->len;
    if (p + 4 > out_cap) {
        bits_vec_free(bf);
        return -1;
    }
    memcpy(out, bf->buff, (size_t)p);
    bits_vec_free(bf);
    out[p++] = (uint8_t)(adl >> 24);
    out[p++] = (uint8_t)(adl >> 16);
    out[p++] = (uint8_t)(adl >> 8);
    out[p++] = (uint8_t)adl;
    return p;
}

#include <stdio.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdlib.h>

#include "lzw.h"

typedef struct {
    int length;
    int prev;
    uint8_t data;
} Entry;

/* order 0 tiff usually use,
 * while 1 means compatible mode, gif use it
 */
/* the maximum code size of a gif lzw stream, the spec allows 2..8 */
#define LZW_GIF_MIN_CODE_SIZE    2
#define LZW_GIF_MAX_CODE_SIZE    8
#define LZW_GIF_MAX_OUTPUT_CODE  4096
#define LZW_GIF_MAX_DICT_ENTRY   (1 << 12)

int 
lzw_decode_gif(int order, int codesize, const uint8_t* compressed, 
            int compressed_length, uint8_t* decompressed, int out_capacity)
{
    if (!compressed || !decompressed || compressed_length < 0 || out_capacity < 0)
        return -1;

    /* the code size decides how many dictionary entries, code_clear and the
     * rest of the codes the loops below touch, so it must be in range
     */
    if (codesize < LZW_GIF_MIN_CODE_SIZE || codesize > LZW_GIF_MAX_CODE_SIZE)
        return -1;

    int code_clear = 1 << codesize;
    int pos = 0;
    int code_length = codesize + 1;
    int code_eoi = code_clear + 1;
    int reset_code_length = code_length;
    int prev = code_clear;
    int code;

    int buffer = 0;
    int buffer_size = 0;

    int dict_index = 0;
    int dict_capacity = 1 << code_length;

    Entry* dict = (Entry*)malloc(LZW_GIF_MAX_DICT_ENTRY * sizeof(Entry));
    if (!dict)
        return -1;
    for (int i = 0; i < code_clear; i++) {
        dict[i].data = i;
        dict[i].prev = 0;
        dict[i].length = 1;
    }
    dict_index = (code_eoi + 1);

    for (int i = 0; i < compressed_length; i++) {
        if (order == 1) {
            buffer |= (compressed[i] << buffer_size);
        } else {
            buffer = ((buffer<<8)|compressed[i]);
        }
        buffer_size += 8;

        while (buffer_size >= code_length) {
            if (order == 1) {
                code = buffer & ((1 << code_length) - 1);
                buffer >>= code_length;
            } else {
                // buffer 
                code = (buffer >> (buffer_size - code_length)) & ((1 << code_length) -1);
                buffer = buffer & ((1 << (buffer_size - code_length)) - 1);
            }
            buffer_size -= code_length;

            if (code == code_clear) {
                code_length = reset_code_length;
                dict_capacity = 1 << code_length;

                // for (int i = 0; i < code_clear; i++) {
                //     dict[i].data = i;
                //     dict[i].prev = -1;
                //     dict[i].length = 1;
                // }
                dict_index = code_clear + 2;
                prev = code;
                continue;
            }

            if (code == code_eoi) {
                free(dict);
                return pos;
            }
            if (prev == code_clear) {
                /* the code right after a clear has to be a literal, a
                 * dictionary code can not exist yet
                 */
                if (code >= code_clear) {
                    free(dict);
                    return -1;
                }
                if (pos >= out_capacity) {
                    free(dict);
                    return -1;
                }
                decompressed[pos++] = code;
                prev = code;
                continue;
            }

            if (code > dict_index) {
                /* an entry that was never built, the standard kwkwk case is
                 * code == dict_index which is handled below
                 */
                free(dict);
                return -1;
            }

            if ((dict_index < LZW_GIF_MAX_DICT_ENTRY)) {
                /* prev is a code decoded before and it must already be in the
                 * dictionary, otherwise its entry is uninitialized garbage
                 */
                if (prev < 0 || prev >= dict_index) {
                    free(dict);
                    return -1;
                }
                int ptr = (code == dict_index ? prev : code);
                // int ptr = code;
                int len = dict[ptr].length;
                /* any expansion is at least one output byte, a string can
                 * never be longer than the number of codes left plus the
                 * bytes already decoded
                 */
                if (len > LZW_GIF_MAX_OUTPUT_CODE + (out_capacity - pos)) {
                    free(dict);
                    return -1;
                }
                for (int i = 0; i <= len; i++) {
                    if (dict[ptr].length > 1)
                        ptr = dict[ptr].prev;
                }
                dict[dict_index].prev = prev;
                dict[dict_index].data = dict[ptr].data;
                dict[dict_index].length = dict[prev].length + 1;

                dict_index ++;
                if ((dict_index == dict_capacity) && (code_length < 12)) {
                    code_length ++;
                    dict_capacity <<= 1;
                }
            }
            
            if (code <= dict_index) {
                int match_length = dict[code].length;
                int tempcode = code;
                if (match_length <= 0 || match_length > LZW_GIF_MAX_OUTPUT_CODE ||
                    match_length > (out_capacity - pos)) {
                    free(dict);
                    return -1;
                }
                for (int ii = 0; ii < match_length; ii++) {
                    decompressed[pos + match_length - ii - 1] = dict[tempcode].data;
                    tempcode = dict[tempcode].prev;
                }
                pos += match_length;
            }
            prev = code;
        }
    }

    free(dict);
    return pos;
}

static bool
big_endian(int codesize, const uint8_t* raw)
{
    int code_clear = 1 << codesize;
    int code_len = codesize + 1;
    uint16_t big = (raw[0] << 8 | raw[1]);
    if (((big >> (16 - code_len)) & ((1 << code_len)-1)) == code_clear) {
        return true;
    }
    return false;
}

int 
lzw_decode_tiff(int legacy, int codesize, const uint8_t *raw,
             int count, uint8_t *dec, int dec_len)
{
    int code_clear = 1 << codesize;
    int code_eoi = code_clear + 1;
    int code_len = codesize + 1;;
    int capacity = 1 << code_len;
    int dict_index = code_eoi + 1;

    /* the variant is told from the first code, which needs two bytes; an
     * empty or one byte strip decodes to nothing */
    if (!raw || !dec || count < 2)
        return raw && dec && count >= 0 ? 0 : -1;
    bool endian = big_endian(codesize, raw);

    int pos = 0;
    int ii, tsize;
    int len;
    int second;
    // the stream starts as if just after a clear code, so the first code word
    // is emitted on its own instead of extending a previous entry
    int buf = code_clear;
    int tempcode;
    int ch = 0;
    int buffer = 0;
    int buffer_size = 0;

    Entry *table = malloc(sizeof(Entry) * (1 << 12));
    if (!table)
        return -1;
    if (legacy == 1)
        tsize = code_clear;
    else 
        tsize = dict_index;

    for (ii = 0; ii < tsize; ii++) {
        table[ii].prev = 0;
        table[ii].length = 1;
        table[ii].data = ii;
    }

    for (int i = 0; i < count; i++)
    {
        if (legacy == 1) {
            buffer |= (raw[i] << buffer_size);
        } else {
            buffer = ((buffer << 8) | raw[i]);
        }
        buffer_size += 8;

        while (buffer_size >= code_len) {
            if (legacy == 1) {
                second = buffer & ((1 << code_len) - 1);
                buffer >>= code_len;
            } else {
                second = (buffer >> (buffer_size - code_len)) & ((1 << code_len) -1);
                buffer = buffer & ((1 << (buffer_size - code_len)) - 1);
            }
            buffer_size -= code_len;

            if (second == code_eoi) {
                break;
            }

            if (second == code_clear) {
                //reset 
                dict_index = code_eoi + 1;
                code_len = codesize + 1;
                capacity = (1 << code_len);

                buf = second;
                continue;
            }

            if (buf == code_clear) {
                /* right after a clear only a literal can follow */
                if (second >= code_clear || pos >= dec_len) {
                    goto done;
                }
                ch = second;
                dec[pos++] = ch;
                buf = second;
                continue;
            }

            /* a code may name an existing entry or the one about to be
             * added (the KwKwK case); anything beyond is a damaged stream,
             * and an entry must also fit what is left of the output */
            if (second > dict_index + (legacy ? 1 : 0)) {
                goto done;
            }
            {
                /* KwKwK writes the previous string plus one byte */
                int kwk = second >= dict_index + (legacy ? 1 : 0);
                int need = kwk ? table[buf].length + 1 : table[second].length;
                if (pos + need > dec_len) {
                    goto done;
                }
            }
            if (second >= (dict_index + (legacy?1:0))) {
                len = table[buf].length;

                tempcode = buf;
                for (ii = 0; ii < len; ii++) {
                    if (legacy == 1)
                        dec[pos + len - ii - 1] = (uint8_t)table[tempcode].data;
                    else
                        dec[pos + len - ii - 1] = (uint8_t)table[tempcode].data;
                    tempcode = table[tempcode].prev;
                }
                
                dec[pos + len] = (uint8_t)ch;
                pos += (len + 1);
            } else {
                len = table[second].length;
                tempcode = second;

                for (ii = 0; ii < len; ii++) {
                    ch = table[tempcode].data;
                    dec[pos + len - ii - 1] = (uint8_t)ch;
                    tempcode = table[tempcode].prev;
                }
                pos += len;
            }

            if (dict_index < (1 << 12)) {
                table[dict_index].prev = buf;
                table[dict_index].length = table[buf].length + 1;
                table[dict_index].data = ch;

                dict_index ++;
                if ((dict_index == capacity - ((endian == 1) ? 1 : 0))&&
                    code_len < 12) {
                    code_len ++;
                    capacity = (1 << code_len);
                }
            }

            buf = second;
        }
    }

done:
    free(table);
    return pos;
}

/* ------------------------------------------------------------ encoder */

struct lzw_bits {
    uint8_t *out;
    int cap;
    int pos;
    uint32_t acc;
    int nacc;
};

static int
lzw_put(struct lzw_bits *b, int code, int nbits)
{
    b->acc = (b->acc << nbits) | (uint32_t)code;
    b->nacc += nbits;
    while (b->nacc >= 8) {
        if (b->pos >= b->cap) {
            return -1;
        }
        b->nacc -= 8;
        b->out[b->pos++] = (uint8_t)(b->acc >> b->nacc);
    }
    b->acc &= (1u << b->nacc) - 1;
    return 0;
}

/* the dictionary is an open addressed hash of (prefix code, byte) pairs;
 * 8192 slots keep it under half full at 4094 codes */
#define LZW_HASH_SIZE 8192

int
lzw_encode_tiff(const uint8_t *in, int in_len, uint8_t *out, int out_cap)
{
    enum { CLEAR = 256, EOI = 257, FIRST = 258, LAST = 4094 };
    if (!in || !out || in_len < 0 || out_cap <= 0) {
        return -1;
    }
    int32_t *keys = malloc(sizeof(int32_t) * LZW_HASH_SIZE);
    int16_t *vals = malloc(sizeof(int16_t) * LZW_HASH_SIZE);
    if (!keys || !vals) {
        free(keys);
        free(vals);
        return -1;
    }
    for (int i = 0; i < LZW_HASH_SIZE; i++) {
        keys[i] = -1;
    }
    struct lzw_bits b = {out, out_cap, 0, 0, 0};
    int nbits = 9, next = FIRST, rc = 0;

    /* a TIFF strip starts with a clear code; the decoder also uses it to
     * tell this MSB-first, early-change variant from the old one */
    rc |= lzw_put(&b, CLEAR, nbits);
    if (in_len > 0) {
        int w = in[0];
        for (int i = 1; i < in_len && rc == 0; i++) {
            int32_t key = (w << 8) | in[i];
            unsigned h = ((unsigned)key * 2654435761u) >> 19;   /* 13 bits */
            while (keys[h] != -1 && keys[h] != key) {
                h = (h + 1) & (LZW_HASH_SIZE - 1);
            }
            if (keys[h] == key) {
                w = vals[h];
                continue;
            }
            rc |= lzw_put(&b, w, nbits);
            keys[h] = key;
            vals[h] = (int16_t)next++;
            /* early change: the decoder adds this entry one code later,
             * and widens when its table is one short of full */
            if (next == LAST) {
                rc |= lzw_put(&b, CLEAR, nbits);
                for (int k = 0; k < LZW_HASH_SIZE; k++) {
                    keys[k] = -1;
                }
                next = FIRST;
                nbits = 9;
            } else if (next == (1 << nbits)) {
                nbits++;
            }
            w = in[i];
        }
        rc |= lzw_put(&b, w, nbits);
        /* account for the entry the decoder adds on this last code */
        if (++next == (1 << nbits) && nbits < 12) {
            nbits++;
        }
    }
    rc |= lzw_put(&b, EOI, nbits);
    if (rc == 0 && b.nacc > 0) {
        rc |= lzw_put(&b, 0, 8 - b.nacc);
    }
    free(keys);
    free(vals);
    return rc ? -1 : b.pos;
}

/* GIF codes are packed LSB first */
static int
lzw_put_lsb(struct lzw_bits *b, int code, int nbits)
{
    b->acc |= (uint32_t)code << b->nacc;
    b->nacc += nbits;
    while (b->nacc >= 8) {
        if (b->pos >= b->cap) {
            return -1;
        }
        b->out[b->pos++] = (uint8_t)b->acc;
        b->acc >>= 8;
        b->nacc -= 8;
    }
    return 0;
}

int
lzw_encode_gif(int codesize, const uint8_t *in, int in_len, uint8_t *out,
               int out_cap)
{
    if (!in || !out || in_len < 0 || out_cap <= 0 ||
        codesize < LZW_GIF_MIN_CODE_SIZE || codesize > LZW_GIF_MAX_CODE_SIZE) {
        return -1;
    }
    const int clear = 1 << codesize, eoi = clear + 1, first = clear + 2;
    int32_t *keys = malloc(sizeof(int32_t) * LZW_HASH_SIZE);
    int16_t *vals = malloc(sizeof(int16_t) * LZW_HASH_SIZE);
    if (!keys || !vals) {
        free(keys);
        free(vals);
        return -1;
    }
    for (int i = 0; i < LZW_HASH_SIZE; i++) {
        keys[i] = -1;
    }
    struct lzw_bits b = {out, out_cap, 0, 0, 0};
    int nbits = codesize + 1, next = first, rc = 0;
    /* The decoder's table, mirrored: it adds no entry for the first code
     * after a clear, one for every later code, and widens its codes right
     * after an addition fills 1 << nbits.  next is the encoder's own table,
     * one entry ahead; at 4095 it is full and a clear starts over. */
    int dnext = first, fresh = 1;
#define GIF_PUT(code) do {                                   \
        rc |= lzw_put_lsb(&b, (code), nbits);                \
        if (!fresh && dnext < 4096 && ++dnext == (1 << nbits) && nbits < 12) { \
            nbits++;                                         \
        }                                                    \
        fresh = 0;                                           \
    } while (0)

    rc |= lzw_put_lsb(&b, clear, nbits);
    if (in_len > 0) {
        int w = in[0];
        if (w >= clear) {
            rc = -1;    /* an index beyond the code size */
        }
        for (int i = 1; i < in_len && rc == 0; i++) {
            if (in[i] >= clear) {
                rc = -1;
                break;
            }
            int32_t key = (w << 8) | in[i];
            unsigned h = ((unsigned)key * 2654435761u) >> 19;
            while (keys[h] != -1 && keys[h] != key) {
                h = (h + 1) & (LZW_HASH_SIZE - 1);
            }
            if (keys[h] == key) {
                w = vals[h];
                continue;
            }
            GIF_PUT(w);
            if (next >= 4095) {
                rc |= lzw_put_lsb(&b, clear, nbits);
                for (int k = 0; k < LZW_HASH_SIZE; k++) {
                    keys[k] = -1;
                }
                next = first;
                nbits = codesize + 1;
                dnext = first;
                fresh = 1;
            } else {
                keys[h] = key;
                vals[h] = (int16_t)next++;
            }
            w = in[i];
        }
        if (rc == 0) {
            GIF_PUT(w);
        }
    }
    if (rc == 0) {
        rc |= lzw_put_lsb(&b, eoi, nbits);
    }
#undef GIF_PUT
    if (rc == 0 && b.nacc > 0) {
        rc |= lzw_put_lsb(&b, 0, 8 - b.nacc);
    }
    free(keys);
    free(vals);
    return rc ? -1 : b.pos;
}

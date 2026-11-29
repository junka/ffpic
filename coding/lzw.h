#ifndef _LZW_H_
#define _LZW_H_

#ifdef __cplusplus
extern "C"{
#endif

/* return the decoded length, or -1 if the parameters are invalid or the
 * output would exceed out_capacity
 */
int lzw_decode_gif(int legacy, int code_size, const uint8_t* compressed, 
        int compressed_length, uint8_t* decompressed, int out_capacity);

/* Decode a TIFF LZW strip into out, writing at most out_len bytes; a code
 * sequence that would write past that, or that names a code the dictionary
 * does not hold yet, ends the decode.  Returns the number of bytes written,
 * or -1 for bad arguments. */
int lzw_decode_tiff(int legacy, int codesize, const uint8_t *compressed, 
        int compressed_length, uint8_t *out, int out_len);

/* Encode in as one TIFF LZW strip (MSB first, 9..12 bit codes with early
 * change, starting with a clear code and ending with EOI).  Returns the
 * number of bytes written, or -1 if out_cap is too small; in_len * 3 / 2 +
 * 16 is always enough. */
int lzw_encode_tiff(const uint8_t *in, int in_len, uint8_t *out, int out_cap);

/* Encode indices (each below 1 << codesize, codesize 2..8) as a GIF LZW
 * stream: LSB first, codesize + 1 up to 12 bit codes, a clear code first,
 * EOI last, no sub-block framing.  Returns the bytes written, or -1 for
 * bad input or a too small out; in_len * 3 / 2 + 16 is always enough. */
int lzw_encode_gif(int codesize, const uint8_t *in, int in_len, uint8_t *out,
                   int out_cap);

#ifdef __cplusplus
}
#endif

#endif /*_LZW_H_*/

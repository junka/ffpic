#ifndef _VP8L_H_
#define _VP8L_H_

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>

#include "bitstream.h"

/* Decode a VP8L (WebP lossless) image_data payload, the bytes after the
 * 0x2f signature and the 14 bit size fields, into width * height packed
 * pixels.  alpha_is_used is the header flag; the alpha channel is always
 * decoded.  0 on success. */
int vp8l_decode_image(struct bits_vec *v, int width, int height,
                      int alpha_is_used, uint32_t *out_pixels);

#ifdef __cplusplus
}
#endif

#endif /* _VP8L_H_ */

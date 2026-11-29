#ifndef _MTL_IDCT_H__
#define _MTL_IDCT_H__

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

void metal_init(void);
void metal_uninit(void);

/* Transform nblocks 4x4 blocks of 16 coefficients each, stored back to back,
 * in place and in one dispatch.  Returns 0, or -1 when the backend is not up
 * or a buffer could not be had; the blocks are left untouched then. */
int metal_idct_4x4_batch(int16_t *blocks, size_t nblocks);

#ifdef __cplusplus
}
#endif

#endif

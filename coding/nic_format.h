/* Layout definitions for the .nic bitstream and .bin model file, the one
 * place both the C side and python/nic describe them.
 *
 * These constants are duplicated in python/nic/codec.py (_HEADER) and
 * python/nic/export.py (serialize).  tests/test_nic_format.c parses a stream
 * and a model built by Python and checks every field against these macros,
 * so a change on one side alone fails the test.
 *
 * .nic, big-endian:
 *   off  size  field
 *     0     4  magic "NIC0"
 *     4     1  version (1)
 *     5     8  model id, first 8 bytes of SHA-256 over the .bin file
 *    13     4  width in pixels
 *    17     4  height in pixels
 *    21     1  rate_idx (informational, the encoder's rate point)
 *    22     4  z_len, byte length of the z rANS stream
 *    26     -  z rANS stream (z_len bytes), then the y rANS stream
 *
 * .bin, little-endian:
 *     0     4  magic "NICW"
 *     4     4  version (1)
 *     8     4  tensor count
 *    12     -  per tensor:
 *              u16 name_len, name (ASCII), u8 dtype, u8 ndim,
 *              u32 dims[ndim] (LE), data in C order
 */
#ifndef _NIC_FORMAT_H_
#define _NIC_FORMAT_H_

#ifdef __cplusplus
extern "C"{
#endif

#define NIC_STREAM_MAGIC       "NIC0"
#define NIC_STREAM_VERSION     1

#define NIC_STREAM_MAGIC_LEN   4
#define NIC_STREAM_OFF_VERSION 4
#define NIC_STREAM_OFF_ID      5
#define NIC_STREAM_OFF_WIDTH   13
#define NIC_STREAM_OFF_HEIGHT  17
#define NIC_STREAM_OFF_RATE    21
#define NIC_STREAM_OFF_ZLEN    22
#define NIC_STREAM_HEADER_LEN  26

#define NIC_MODEL_MAGIC        "NICW"
#define NIC_MODEL_VERSION      1
#define NIC_MODEL_HEADER_LEN   12

/* tensor dtypes in the .bin directory */
#define NIC_DT_F32             0
#define NIC_DT_I32             1
#define NIC_DT_I8              2
#define NIC_DT_I64             3

/* architecture ids recorded in the "meta" tensor's first entry */
#define NIC_ARCH_MEAN_SCALE    1
#define NIC_ARCH_GROUPED       2

#ifdef __cplusplus
}
#endif

#endif /*_NIC_FORMAT_H_*/

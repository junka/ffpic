#ifndef _BYTE_ORDER_H_
#define _BYTE_ORDER_H_

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>
#if __APPLE__
#include <machine/endian.h>
#else
#include <endian.h>
#endif

uint16_t host_order_16(uint16_t a);
uint32_t host_order_32(uint32_t a);
uint64_t host_order_64(uint64_t a);

#define SWAP(a) _Generic((a) , \
                    uint32_t : host_order_32, \
                    int32_t : host_order_32, \
                    uint64_t : host_order_64, \
                    int64_t : host_order_64, \
                    uint16_t : host_order_16, \
                    int16_t : host_order_16, \
                    default : host_order_32)(a)

/* Unaligned fixed-endian loads and stores on byte buffers. */
static inline uint16_t rd_be16(const uint8_t *p)
{
    return (uint16_t)((p[0] << 8) | p[1]);
}

static inline uint32_t rd_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | p[3];
}

static inline uint16_t rd_le16(const uint8_t *p)
{
    return (uint16_t)(p[0] | (p[1] << 8));
}

static inline uint32_t rd_le32(const uint8_t *p)
{
    return p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static inline void wr_be16(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

static inline void wr_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static inline void wr_le16(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static inline void wr_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}


#ifdef __cplusplus
}
#endif

#endif /* _BYTE_ORDER_H_ */

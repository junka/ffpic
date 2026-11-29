#ifndef _SHA256_H_
#define _SHA256_H_

#ifdef __cplusplus
extern "C"{
#endif

#include <stdint.h>
#include <stddef.h>

#define SHA256_DIGEST_LEN 32

/* FIPS 180-4 SHA-256 of a whole buffer */
void sha256(const uint8_t *data, size_t len, uint8_t digest[SHA256_DIGEST_LEN]);

#ifdef __cplusplus
}
#endif

#endif /*_SHA256_H_*/

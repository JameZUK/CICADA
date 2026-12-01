/* SHA-512 (FIPS 180-4) — needed by Ed25519. Portable, no deps. */
#ifndef SHA512_H
#define SHA512_H
#include <stdint.h>
#include <stddef.h>
#define SHA512_DIGEST 64
typedef struct { uint64_t s[8]; uint64_t lenlo, lenhi; uint8_t buf[128]; size_t n; } sha512_ctx;
void sha512_init(sha512_ctx *c);
void sha512_update(sha512_ctx *c, const void *data, size_t len);
void sha512_final(sha512_ctx *c, uint8_t out[64]);
void sha512(const void *data, size_t len, uint8_t out[64]);
#endif

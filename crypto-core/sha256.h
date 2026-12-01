/* SHA-256 (FIPS 180-4) — portable, no deps; the same code in the host tests and the firmware. */
#ifndef SHA256_H
#define SHA256_H
#include <stdint.h>
#include <stddef.h>

#define SHA256_BLOCK 64
#define SHA256_DIGEST 32

typedef struct { uint32_t s[8]; uint64_t len; uint8_t buf[64]; size_t n; } sha256_ctx;

void sha256_init(sha256_ctx *c);
void sha256_update(sha256_ctx *c, const void *data, size_t len);
void sha256_final(sha256_ctx *c, uint8_t out[32]);
void sha256(const void *data, size_t len, uint8_t out[32]);

#endif

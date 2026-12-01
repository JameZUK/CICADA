/* AES-256 (FIPS-197) block encrypt + CTR mode. Encrypt-only core (CTR/CMAC need only encrypt). */
#ifndef AES256_H
#define AES256_H
#include <stdint.h>
#include <stddef.h>

typedef struct { uint8_t rk[240]; } aes256_ctx;   /* 15 round keys * 16 bytes */

void aes256_init(aes256_ctx *c, const uint8_t key[32]);
void aes256_encrypt_block(const aes256_ctx *c, const uint8_t in[16], uint8_t out[16]);

/* AES-256-CTR: encrypt/decrypt (symmetric). `ctr` is the 128-bit initial counter block,
 * big-endian, incremented per 16-byte block. Modifies nothing else; out may alias in. */
void aes256_ctr(const aes256_ctx *c, const uint8_t ctr[16],
                const uint8_t *in, uint8_t *out, size_t len);

#endif

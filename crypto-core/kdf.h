/* HMAC-SHA256, HKDF-SHA256 (RFC 5869), AES-256-CMAC (NIST SP800-38B). */
#ifndef KDF_H
#define KDF_H
#include <stdint.h>
#include <stddef.h>
#include "aes256.h"

void hmac_sha256(const uint8_t *key, size_t keylen,
                 const uint8_t *msg, size_t msglen, uint8_t out[32]);

/* HKDF: extract-then-expand. okm length L up to 255*32. */
void hkdf_sha256(const uint8_t *salt, size_t saltlen,
                 const uint8_t *ikm, size_t ikmlen,
                 const uint8_t *info, size_t infolen,
                 uint8_t *okm, size_t L);

/* Wipe key material with stores the compiler cannot drop. A memset() of a local that is never read again is a dead
 * store that GCC and Clang remove at -O2 (memset is a builtin), leaving the key on the stack; volatile stores are
 * observable, so they stay. Use this, never memset, to clear secrets. */
static inline void aesfh_wipe(void *p, size_t n){ volatile uint8_t *v = (volatile uint8_t *)p; while (n--) *v++ = 0; }

/* AES-256-CMAC over msg -> 16-byte tag. */
void aes256_cmac(const aes256_ctx *c, const uint8_t *msg, size_t len, uint8_t tag[16]);

#endif

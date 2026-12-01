/* X25519 (Curve25519 ECDH, RFC 7748). Buffers are 32-byte little-endian.
 * Implementation adapted from TweetNaCl (D. Bernstein et al.), public domain. */
#ifndef CURVE25519_H
#define CURVE25519_H
#include <stdint.h>

/* out = scalar * point  (raw X25519). */
void x25519(uint8_t out[32], const uint8_t scalar[32], const uint8_t point[32]);
/* out = scalar * basepoint(9)  -> the public key for a private scalar. */
void x25519_base(uint8_t out[32], const uint8_t scalar[32]);

#endif

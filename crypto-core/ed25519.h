/* Ed25519 signatures (RFC 8032) + a compressed-point group API for PAKE.
 * Adapted from TweetNaCl (public domain). Keys/sigs are little-endian byte strings. */
#ifndef ED25519_H
#define ED25519_H
#include <stdint.h>
#include <stddef.h>

/* --- signatures --- */
void ed25519_pubkey(uint8_t pk[32], const uint8_t seed[32]);
void ed25519_sign(uint8_t sig[64], const uint8_t *msg, size_t n,
                  const uint8_t seed[32], const uint8_t pk[32]);
int  ed25519_verify(const uint8_t sig[64], const uint8_t *msg, size_t n,
                    const uint8_t pk[32]);   /* 1 = valid, 0 = invalid */

/* --- group ops on compressed edwards25519 points (for SPAKE2) ---
 * Points are 32-byte compressed encodings; scalars are 32-byte LE (caller reduces mod L).
 * Return 0 on success, -1 on a bad point encoding. */
int  ed25519_scalarbase(uint8_t out[32], const uint8_t k[32]);            /* out = k*B */
int  ed25519_scalarmult(uint8_t out[32], const uint8_t k[32], const uint8_t P[32]); /* k*P */
int  ed25519_point_add(uint8_t out[32], const uint8_t P[32], const uint8_t Q[32]);
int  ed25519_point_sub(uint8_t out[32], const uint8_t P[32], const uint8_t Q[32]);
void ed25519_sc_reduce(uint8_t out[32], const uint8_t in[64]);           /* in mod L -> out */

#endif

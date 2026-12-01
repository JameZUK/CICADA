/* Fleet identity — a tiny Ed25519-signed "certificate" so radios authenticate
 * each other at scale without pairwise out-of-band contact. The fleet CA's public
 * key is baked into firmware; each radio carries a cert the CA signed once.
 *
 * cert = body(72) || sig(64) = 136 bytes
 *   body = radio_id(4 BE) | ed25519_id_pub(32) | x25519_kex_pub(32) | valid_until(4 BE) */
#ifndef IDENTITY_H
#define IDENTITY_H
#include <stdint.h>

#define AESFH_CERT_BODY 72u
#define AESFH_CERT_LEN  136u

/* CA signs a cert for a radio (ca_seed = CA's 32-byte Ed25519 private seed). */
void aesfh_cert_make(uint8_t cert[AESFH_CERT_LEN], uint32_t radio_id,
                     const uint8_t id_pub[32], const uint8_t kex_pub[32],
                     uint32_t valid_until, const uint8_t ca_seed[32]);

/* Verify the CA signature and that valid_until >= now. Returns 1 if valid. */
int aesfh_cert_verify(const uint8_t cert[AESFH_CERT_LEN], const uint8_t ca_pub[32], uint32_t now);

uint32_t       aesfh_cert_radio_id(const uint8_t cert[AESFH_CERT_LEN]);
const uint8_t *aesfh_cert_id_pub(const uint8_t cert[AESFH_CERT_LEN]);   /* Ed25519 identity pubkey */
const uint8_t *aesfh_cert_kex_pub(const uint8_t cert[AESFH_CERT_LEN]);  /* X25519 key for aesfh_pair */

#endif

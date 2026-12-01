/* Fleet identity certificates: aesfh_cert_make signs a radio's cert with the fleet CA's seed, aesfh_cert_verify checks
 * the signature and the expiry, and the accessors read the fields. Layout in identity.h; integers are big-endian.
 * Pure functions on caller buffers: reentrant, never block. */
#include "identity.h"
#include "ed25519.h"
#include <string.h>

static void be32(uint8_t *p, uint32_t v){ p[0]=v>>24; p[1]=v>>16; p[2]=v>>8; p[3]=v; }
static uint32_t rd32(const uint8_t *p){ return ((uint32_t)p[0]<<24)|(p[1]<<16)|(p[2]<<8)|p[3]; }

void aesfh_cert_make(uint8_t cert[AESFH_CERT_LEN], uint32_t radio_id,
                     const uint8_t id_pub[32], const uint8_t kex_pub[32],
                     uint32_t valid_until, const uint8_t ca_seed[32]){
    be32(cert+0, radio_id);
    memcpy(cert+4, id_pub, 32);
    memcpy(cert+36, kex_pub, 32);
    be32(cert+68, valid_until);
    uint8_t ca_pub[32];
    ed25519_pubkey(ca_pub, ca_seed);
    ed25519_sign(cert+AESFH_CERT_BODY, cert, AESFH_CERT_BODY, ca_seed, ca_pub);
}

int aesfh_cert_verify(const uint8_t cert[AESFH_CERT_LEN], const uint8_t ca_pub[32], uint32_t now){
    if (!ed25519_verify(cert+AESFH_CERT_BODY, cert, AESFH_CERT_BODY, ca_pub)) return 0;
    if (rd32(cert+68) < now) return 0;                 /* expired */
    return 1;
}

uint32_t       aesfh_cert_radio_id(const uint8_t cert[AESFH_CERT_LEN]){ return rd32(cert+0); }
const uint8_t *aesfh_cert_id_pub(const uint8_t cert[AESFH_CERT_LEN]){ return cert+4; }
const uint8_t *aesfh_cert_kex_pub(const uint8_t cert[AESFH_CERT_LEN]){ return cert+36; }

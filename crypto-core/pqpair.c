/* pqpair.c — the hybrid pairing's root: HKDF over both secrets and the whole transcript (pqpair.h).
 * Fault injections (test_pqpair must FAIL, each in its own check): PQPAIR_FAULT_NO_SS (the ML-KEM secret is left out of
 * the ikm: SPAKE2 alone decides the root), PQPAIR_FAULT_NO_TRANSCRIPT (the ML-KEM messages are left out of the salt), and
 * PQPAIR_FAULT_NO_WIPE (test_wipe: the stacked secrets survive the call). */
#include <string.h>
#include "pqpair.h"
#include "kdf.h"

#define PQ_INFO "AESFH/pair/v4"

void aesfh_pair_root_v4(uint8_t root[32], const uint8_t t_a[32], const uint8_t t_b[32], const uint8_t ek_hash[32],
                        const uint8_t ct_hash[32], const uint8_t k_spake[32], const uint8_t ss_kem[32]) {
    uint8_t salt[128], ikm[64];
    size_t saltlen = 128u, ikmlen = 64u;
    memcpy(salt, t_a, 32); memcpy(salt + 32, t_b, 32); memcpy(salt + 64, ek_hash, 32); memcpy(salt + 96, ct_hash, 32);
    memcpy(ikm, k_spake, 32); memcpy(ikm + 32, ss_kem, 32);
#ifdef PQPAIR_FAULT_NO_TRANSCRIPT
    saltlen = 64u;
#endif
#ifdef PQPAIR_FAULT_NO_SS
    ikmlen = 32u;
#endif
    hkdf_sha256(salt, saltlen, ikm, ikmlen, (const uint8_t *)PQ_INFO, sizeof PQ_INFO - 1u, root, 32);
#ifndef PQPAIR_FAULT_NO_WIPE
    aesfh_wipe(ikm, sizeof ikm);
#endif
    aesfh_wipe(salt, sizeof salt);
}

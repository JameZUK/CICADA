/* pqpair.h — the hybrid pairing's root (#129): SPAKE2 AND ML-KEM-1024, so a recorded pairing reveals the root only to an
 * attacker who can break both. Host-tested by test_pqpair (a pinned vector from an independent implementation, and the
 * properties below with fault injections).
 *
 *   root = HKDF-SHA256(salt = T_A | T_B | H(ek) | H(ct),                 the whole exchange: both SPAKE2 elements and
 *                                                                        both ML-KEM messages, each side's as it saw it
 *                      ikm  = k_spake | ss_kem,                          both secrets (concatenation combiner)
 *                      info = "AESFH/pair/v4")                           -> 32 bytes
 *
 * H is ML-KEM's own SHA3-256 (aesfh_mlkem_h): the initiator's dk already holds H(ek), the joiner hashes the ek it heard,
 * each side hashes ct. k_spake is spake2_finish's output (HKDF of the SPAKE2 point, salted with T_A | T_B); ss_kem is ML-KEM-1024's shared
 * secret. Either one alone leaves the root pseudorandom to whoever lacks the other; the transcript in the salt means a
 * substituted ek or ct gives each side a different root, which key confirmation then refuses. */
#ifndef AESFH_PQPAIR_H
#define AESFH_PQPAIR_H
#include <stdint.h>

void aesfh_pair_root_v4(uint8_t root[32], const uint8_t t_a[32], const uint8_t t_b[32], const uint8_t ek_hash[32],
                        const uint8_t ct_hash[32], const uint8_t k_spake[32], const uint8_t ss_kem[32]);

#endif

/* ============================================================================
 *  AESFH key establishment — asymmetric layer over the symmetric core.
 *
 *    L0 identity : per-radio X25519 keypair (Ed25519 fleet certificates: identity.h).
 *    L1 pairing  : out-of-band authenticated ECDH ->
 *                    - PAIRWISE root  (2 radios), or
 *                    - GROUP root     (a net: controller wraps one root to each member's pubkey), or
 *                    - JOIN           (the net's master wraps its root to a joiner under a SPAKE2 key).
 *                  Every wrap is the one SIV construction (aesfh_siv_wrap) under its own KEK.
 *    L2 forward  : per-HOUR hash ratchet on the root (delete the past) -> forward secrecy
 *                  with no return channel; lockstep via the shared clock, with catch-up.
 *    L3 runtime  : feed the current-epoch root into aesfh_session_init() (derive.h) — unchanged.
 *
 *  Both pairwise and group roots are supported; the ratchet epoch is one hour.
 *  Pure functions on caller buffers: reentrant, never block, safe on any thread.
 * ========================================================================== */
#ifndef KEX_H
#define KEX_H
#include <stdint.h>
#include <stddef.h>

#define AESFH_EPOCH_SECONDS 3600u           /* per-hour forward ratchet */
#define AESFH_WRAP_LEN      48u              /* group-key wrap: 32 ct + 16 tag */

/* identity: public key for a private scalar (caller supplies priv from a CSPRNG). */
void aesfh_pubkey(uint8_t pub[32], const uint8_t priv[32]);

/* PAIRWISE: derive the shared root from my private key + peer public key.
 * Symmetric: both sides get the same 32-byte root (pubkeys sorted into the KDF salt).
 * Returns 0 on success, -1 (root zeroed) when the X25519 result is all-zero — a low-order / small-subgroup
 * peer point, whose "shared secret" is a constant every eavesdropper can compute (RFC 7748 §6.1). */
int aesfh_pair(uint8_t root[32], const uint8_t my_priv[32], const uint8_t peer_pub[32]);

/* SIV WRAP WITH ASSOCIATED DATA, under a symmetric 64-byte KEK = enc key (32) || CMAC key (32).
 *   tag = AES-256-CMAC(kek[32..63], pt || ad);  ct = AES-256-CTR(kek[0..31], iv = tag, pt);  out = ct || tag
 * Deterministic and nonce-free: wrapping two different secrets under one KEK never reuses keystream, and the same
 * inputs give the same bytes (a re-aired frame is identical). The protocol fixes ptlen: both sides pass the same
 * value, which is what keeps pt || ad unambiguous. pt + ad may total AESFH_SIV_MAX bytes; more is refused.
 * wrap: out = ptlen + AESFH_SIV_TAG bytes (may alias pt, not ad); returns 0, or -1 when too long.
 * unwrap: returns 1 and writes pt (ptlen bytes) only when the tag verifies over the AD given; 0 otherwise.
 * The plaintext copy and every AES schedule are wiped before return (test_wipe). */
#define AESFH_KEK_LEN 64u
#define AESFH_SIV_TAG 16u
#define AESFH_SIV_MAX 64u                    /* pt + ad bytes MACed in one stack buffer */
int aesfh_siv_wrap(uint8_t *out, const uint8_t kek[AESFH_KEK_LEN], const uint8_t *ad, size_t adlen,
                   const uint8_t *pt, size_t ptlen);
int aesfh_siv_unwrap(uint8_t *pt, const uint8_t kek[AESFH_KEK_LEN], const uint8_t *ad, size_t adlen,
                     const uint8_t *in, size_t ptlen);

/* GROUP: a controller wraps `group_root` to one member's pubkey -> wrapped[AESFH_WRAP_LEN].
 * Member unwraps with its private key + the controller's pubkey. Returns 1 on success
 * (CMAC valid), 0 on failure/tamper. The SIV wrap above with an empty AD. */
void aesfh_group_wrap(uint8_t wrapped[AESFH_WRAP_LEN], const uint8_t group_root[32],
                      const uint8_t ctrl_priv[32], const uint8_t member_pub[32]);
int  aesfh_group_unwrap(uint8_t group_root[32], const uint8_t wrapped[AESFH_WRAP_LEN],
                        const uint8_t member_priv[32], const uint8_t ctrl_pub[32]);

/* JOIN: the net's master hands its EXISTING root and a member index to a joiner, over a SPAKE2 exchange whose key
 * K_pake both sides now hold. The root is never re-derived: K_pake only keys the wrap.
 *   KEK = HKDF-SHA256(ikm = K_pake, info = "AESFH/join/v1" | session(4, LE))           -> 64 bytes
 *   AD  = "AESFH/join/v1" | 'A' | session(4, LE) | flags(1) | joiner DMR ID(3, BE)
 *   pt  = root(32) | member index(2, LE)                                              -> out = 34 ct + 16 tag
 * The tag proves the wrapper holds K_pake and binds the joiner's DMR ID and the flags, so a wrap made for one joiner,
 * session or flags byte does not open for another. joiner_id must be a 24-bit DMR ID, 1..0xFFFFFF: wrap returns -1
 * and unwrap 0 for anything else. unwrap returns 1 and writes root and *idx only when authentic. */
#define AESFH_JOIN_PT  34u
#define AESFH_JOIN_LEN (AESFH_JOIN_PT + AESFH_SIV_TAG)
int aesfh_join_wrap(uint8_t out[AESFH_JOIN_LEN], const uint8_t k_pake[32], uint32_t session, uint8_t flags,
                    uint32_t joiner_id, const uint8_t root[32], uint16_t idx);
int aesfh_join_unwrap(uint8_t root[32], uint16_t *idx, const uint8_t in[AESFH_JOIN_LEN], const uint8_t k_pake[32],
                      uint32_t session, uint8_t flags, uint32_t joiner_id);
/* JOIN v2 (#129, the hybrid pairing): the same wrap, its KEK keyed by BOTH secrets of the exchange and labelled v2 —
 *   KEK = HKDF-SHA256(ikm = K_pake | ss_kem, info = "AESFH/join/v2" | session(4, LE)), AD as above with the v2 label.
 * A joiner's root then stays hidden from whoever recorded the join unless they break SPAKE2 and ML-KEM-1024 both.
 * Replaces v1 when the firmware's pairing moves to v4 (#129 S3). */
int aesfh_join_wrap2(uint8_t out[AESFH_JOIN_LEN], const uint8_t k_pake[32], const uint8_t ss_kem[32], uint32_t session,
                     uint8_t flags, uint32_t joiner_id, const uint8_t root[32], uint16_t idx);
int aesfh_join_unwrap2(uint8_t root[32], uint16_t *idx, const uint8_t in[AESFH_JOIN_LEN], const uint8_t k_pake[32],
                       const uint8_t ss_kem[32], uint32_t session, uint8_t flags, uint32_t joiner_id);

/* FORWARD RATCHET. Hold (root, epoch); advance forward to the target epoch (one-way,
 * deletes the past). No-op if target <= current. epoch = unixtime / AESFH_EPOCH_SECONDS. */
typedef struct { uint8_t root[32]; uint32_t epoch; } aesfh_ratchet_t;
uint32_t aesfh_epoch(uint64_t unixtime);
void     aesfh_ratchet_advance(aesfh_ratchet_t *r, uint32_t target_epoch);

#endif

/* ============================================================================
 *  AESFH key establishment — asymmetric layer over the symmetric core.
 *
 *    L0 identity : per-radio X25519 keypair (Ed25519 fleet certificates: identity.h).
 *    L1 pairing  : out-of-band authenticated ECDH ->
 *                    - PAIRWISE root  (2 radios), or
 *                    - GROUP root     (a net: controller wraps one root to each member's pubkey).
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

#define AESFH_EPOCH_SECONDS 3600u           /* per-hour forward ratchet */
#define AESFH_WRAP_LEN      48u              /* group-key wrap: 32 ct + 16 tag */

/* identity: public key for a private scalar (caller supplies priv from a CSPRNG). */
void aesfh_pubkey(uint8_t pub[32], const uint8_t priv[32]);

/* PAIRWISE: derive the shared root from my private key + peer public key.
 * Symmetric: both sides get the same 32-byte root (pubkeys sorted into the KDF salt).
 * Returns 0 on success, -1 (root zeroed) when the X25519 result is all-zero — a low-order / small-subgroup
 * peer point, whose "shared secret" is a constant every eavesdropper can compute (RFC 7748 §6.1). */
int aesfh_pair(uint8_t root[32], const uint8_t my_priv[32], const uint8_t peer_pub[32]);

/* GROUP: a controller wraps `group_root` to one member's pubkey -> wrapped[AESFH_WRAP_LEN].
 * Member unwraps with its private key + the controller's pubkey. Returns 1 on success
 * (CMAC valid), 0 on failure/tamper. */
void aesfh_group_wrap(uint8_t wrapped[AESFH_WRAP_LEN], const uint8_t group_root[32],
                      const uint8_t ctrl_priv[32], const uint8_t member_pub[32]);
int  aesfh_group_unwrap(uint8_t group_root[32], const uint8_t wrapped[AESFH_WRAP_LEN],
                        const uint8_t member_priv[32], const uint8_t ctrl_pub[32]);

/* FORWARD RATCHET. Hold (root, epoch); advance forward to the target epoch (one-way,
 * deletes the past). No-op if target <= current. epoch = unixtime / AESFH_EPOCH_SECONDS. */
typedef struct { uint8_t root[32]; uint32_t epoch; } aesfh_ratchet_t;
uint32_t aesfh_epoch(uint64_t unixtime);
void     aesfh_ratchet_advance(aesfh_ratchet_t *r, uint32_t target_epoch);

#endif

/* ============================================================================
 *  AESFH derivation core — the project's `state = f(root_seed, time)` generator.
 *
 *  Two radios sharing `root_seed` and a synchronized clock derive, in lockstep:
 *    - a per-transmission AES-256 voice key   (OTP/TOTP-style, rotates with time)
 *    - per-frame AES-256-CTR keystream         (unique counter, never reused)
 *    - a per-frame AES-256-CMAC auth tag        (a primitive only: v3 voice has NO per-frame MAC by design,
 *                                                see voice_session.h)
 *    - a per-PTT hop frequency index            (same seed+time picks the channel)
 *
 *  Anyone without `root_seed` gets none of these. All KDF/PRF use HKDF/HMAC-SHA256
 *  and AES-256 (KAT-verified primitives). Domain-separated, versioned labels.
 *
 *  TIME MODEL (policy lives in the caller):
 *    time_slot = floor(unix_time / SLOT_SECONDS).  Both radios must agree on the
 *    slot (GPS time-of-day, or in-band sync). tx_nonce is a per-PTT value chosen at
 *    key-up and sent in the in-band header so RX reconstructs the same session.
 *    => session key is unique per (slot, tx_nonce): fresh key every transmission.
 *
 *  Pure functions on caller buffers: reentrant, never block, safe on any thread.
 * ========================================================================== */
#ifndef DERIVE_H
#define DERIVE_H
#include <stdint.h>
#include <stddef.h>
#include "aes256.h"

typedef struct {
    aes256_ctx enc;        /* K_tx  — AES-256-CTR voice key schedule */
    aes256_ctx mac;        /* K_mac — AES-256-CMAC auth key schedule */
    uint32_t   tx_nonce;
    uint64_t   time_slot;
} aesfh_session;

/* Derive the per-transmission session (enc+mac keys) from seed + (slot, tx_nonce). */
void aesfh_session_init(aesfh_session *s, const uint8_t seed[32],
                        uint64_t time_slot, uint32_t tx_nonce);

/* ── VOICE KEY v2: the sender's DMR ID in the derivation ─────────────────────────────────────────────────────────
 *   K_sf = HKDF-SHA256(salt = time_slot(8, BE) | iv(4, BE), ikm = key,
 *                      info = "AESFH/keys/v2" | sender DMR ID(3, BE))           -> K_tx(32) | K_mac(32), as v1
 * In a net of more than two radios two members can pick the same IV (each radio's IV space is its own), and under v1
 * they would share keystream. Naming the sender in the derivation keeps every member's keystream unrelated with the IV
 * format and the over budget unchanged. A receiver needs the sender's DMR ID (from the call's LC) before it can derive
 * the key; an unknown sender is 0, which this refuses.
 * Returns 0, or -1 when sender_id is 0 or above 24 bits — and then *s is wiped, so no earlier key survives in it.
 * Two radios must run the same version: a v1 receiver does not open a v2 sender (test_kdf_v2). */
int aesfh_session_init_v2(aesfh_session *s, const uint8_t key[32], uint64_t time_slot, uint32_t iv,
                          uint32_t sender_id);

/* AES-256-CTR over one voice frame. out may alias in. Each (tx_nonce,frame_index)
 * gets a unique 128-bit counter region, so no keystream is ever reused. Symmetric:
 * call again on ciphertext to decrypt. */
void aesfh_frame_crypt(const aesfh_session *s, uint32_t frame_index,
                       const uint8_t *in, uint8_t *out, size_t len);

/* 8-byte truncated AES-256-CMAC over (frame_index || data) — bind index to detect
 * reorder/replay/forgery. */
void aesfh_frame_tag(const aesfh_session *s, uint32_t frame_index,
                     const uint8_t *data, size_t len, uint8_t tag[8]);

/* Constant-time tag verify. Returns 1 if valid, 0 otherwise. */
int  aesfh_frame_check(const aesfh_session *s, uint32_t frame_index,
                       const uint8_t *data, size_t len, const uint8_t tag[8]);

/* Per-PTT hop selection: index into a hopset of N channels, from seed + time. */
uint32_t aesfh_hop_index(const uint8_t seed[32], uint64_t time_slot,
                         uint32_t hop_counter, uint32_t N);
/* Each channel is its own net. `net` names the net that hops: the firmware passes the channel's identity
 * ((frequency kHz << 4) | colour code, hop_net()), so radios on the same channel hop together and radios on different
 * channels hop cryptographically independent sequences over the SAME plan. A nonzero net is appended to the PRF input;
 * net 0 is the original message byte for byte, so aesfh_hop_index / aesfh_bfh_index are exactly the net-0 forms and
 * the earlier vectors hold (test_interop pins both). One implementation each: the _net form. */
uint32_t aesfh_hop_index_net(const uint8_t seed[32], uint32_t net, uint64_t time_slot,
                             uint32_t hop_counter, uint32_t N);

/* ── Burst FH: hop every `every` TDMA bursts, on a clock BOTH radios read off the air ──────────────
 * The clock is the v3 voice codec's own phase: the IV advances +1 per superframe and its low 12 bits count
 * superframes within the over (IV_0 = role<<31 | over<<12 | 0), and a superframe is 6 bursts of 3
 * sub-frames. So burst = (iv & 0xFFF)*6 + sub/3 is the same number at the TX (its encrypt state) and at a
 * LOCKED RX (its decrypt state). Do not use event counters instead: two such counters were measured to
 * desync at N=3.
 * RENDEZVOUS: the first AESFH_BFH_RV_LEN superframes of every AESFH_BFH_RV_EVERY sit on the slow-FH channel,
 * so an unlocked receiver (late joiner, lost thread) parks there and re-locks; the over's head is always one
 * (its superframe count starts at 0). */
#define AESFH_BFH_SUBS_PER_BURST 3u
#define AESFH_BFH_BURSTS_PER_SF  6u
#ifndef AESFH_BFH_RV_LEN                /* #ifndef only so test_burst_fh's fault injection can move it */
/* 4 superframes (1.44 s). v3's blind lock needs TWO COMPLETE clean MI windows (2-of-2), and a parked receiver hears
 * its first delivery ~443 ms into the window (measured SCT late entry). Do not shorten to 2 superframes (720 ms): that
 * holds no complete window after the entry, and a receiver that lost a call mid-way rejoined 2 of 4 times, 16-37 s
 * late or never. 4 superframes lock in one visit for any entry up to 720 ms (test_burst_fh t_rejoin). A receiver
 * re-entering a call it followed and lost keeps that call's clock (#189: iv_expect, voice_session.h) and locks on ONE
 * window, so any entry up to 1080 ms — the visit's last superframe — locks (test_burst_fh t_rejoin_expect). */
#define AESFH_BFH_RV_LEN         4u    /* superframes: ~443 ms late entry + v3's 2-of-2 cold lock fit in one visit */
#endif
#define AESFH_BFH_RV_EVERY      16u    /* superframes (5.76 s): 25 % of airtime on the slow-FH channel, the rejoin cost */
uint32_t aesfh_bfh_burst(uint32_t iv, uint32_t sub);          /* burst number within the over */
int      aesfh_bfh_is_rendezvous(uint32_t burst);             /* 1 = this burst sits on the slow-FH channel */
/* Channel index in [0,N) for `burst` of the over identified by iv's high bits, changing every `every`
 * bursts. Domain-separated from aesfh_hop_index (its own label), so the burst sequence and the slow-FH
 * sequence are unrelated. every 0 is treated as 1. */
uint32_t aesfh_bfh_index(const uint8_t seed[32], uint64_t time_slot, uint32_t iv,
                         uint32_t burst, uint32_t every, uint32_t N);
uint32_t aesfh_bfh_index_net(const uint8_t seed[32], uint32_t net, uint64_t time_slot, uint32_t iv,
                             uint32_t burst, uint32_t every, uint32_t N);   /* net: see aesfh_hop_index_net */

/* THE CHANNEL KEY: a key per channel, derived from the pairing root and the channel's identity, with no extra pairing.
 * key = HKDF-SHA256(salt "AESFH/chan/v1", ikm = the pairing root, info = be32(net)), 32 bytes, where net is the
 * firmware's channel identity ((frequency kHz << 4) | colour code). Two radios paired to one root derive the same key
 * on the same channel and unrelated keys on different channels, so a radio on another channel can neither follow nor
 * decrypt a net it shares the root with, even on a chance frequency overlap. Every message, voice, hop and plan-digest
 * key in the firmware is this; the root itself is only stored and paired. */
void aesfh_chan_key(uint8_t out[32], const uint8_t root[32], uint32_t net);

/* Replay/stale guard: accept only if |rx_slot - tx_slot| <= window. */
int  aesfh_slot_acceptable(uint64_t rx_slot, uint64_t tx_slot, uint32_t window);

#endif

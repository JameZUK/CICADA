/* ============================================================================
 *  AESFH in-band session channel ("MI") — carries the per-PTT session state
 *  inside the voice payload, at zero extra airtime.
 *
 *  WHY THIS EXISTS
 *  `aesfh_session_init(seed, time_slot, tx_nonce)` needs two runtime inputs the
 *  receiver cannot know a priori: `tx_nonce` (chosen fresh at every key-up) and
 *  which `time_slot` the transmitter used (the two radios' clocks differ). This
 *  module is the wire channel that carries both, so RX can reconstruct the
 *  session and join a call already in progress.
 *
 *  THE BEARER (the stock D878 v4.00 bearer, reverse-engineered)
 *  One nibble per AMBE sub-frame. 18 sub-frames = one 360 ms voice superframe
 *  = 18 nibbles = 72 bits of coded capacity, i.e.
 *
 *      36 payload bits per superframe (100 bit/s), FEC'd and interleaved.
 *
 *  Stock's FEC chain is reused verbatim — 3x Golay(24,12,8) then a 4-bit block
 *  interleave across the three codewords — because it is proven on this exact
 *  channel. Stock's payload (a 32-bit LFSR IV + 4 CRC bits) is NOT reused as is:
 *  v1 needed room for a nonce, a slot and a frame counter, and v3's IV is an
 *  advancing counter (below), not stock's LFSR. Payload semantics are ours; only
 *  the error-correction layer is inherited.
 *
 *  WHERE THE NIBBLE RIDES IS NOT DEFINED HERE: AESFH_MI_BYTE in voice_session.h
 *  is the only definition, with the measurement behind it (do not copy its
 *  value here; copies drift).
 *
 *  Note: the word below is the RETIRED v1 format (VER/SFC/NONCE), kept for the
 *  offline analysis tools that decode old captures. The channel today carries the
 *  v3 word, IV(32) || CRC4, built by aesfh_iv_encode (mi.c); read that, not this,
 *  for what goes on the air.
 *  THE 36-BIT WORD (MSB-first; bit 35 is transmitted first)
 *      [35:32]  VER  (4)   protocol version, currently 1. Present in every word,
 *                          so a mis-decode is cheap to reject before it is trusted.
 *      [31:20]  SFC  (12)  superframe counter, 0 at key-up. Present in every word:
 *                          it is both the CTR synchroniser and the field-selector.
 *      [19: 0]  PAY  (20)  rotates with SFC bit 0:
 *          SFC even -> NONCE_LO = tx_nonce[19:0]
 *          SFC odd  -> NONCE_HI = tx_nonce[31:20] (12b) || SLOT_LO = slot[7:0] (8b)
 *
 *  LATE ENTRY: a receiver needs one even and one odd word, so it acquires in <=2
 *  superframes (<=720 ms) from any point in a call. SFC wraps at 4096 superframes
 *  = 24.6 min of continuous key-down, far beyond any real over.
 *
 *  CLOCK DRIFT / RESYNC: only the low 8 bits of the slot are sent. RX picks the
 *  candidate slot congruent to SLOT_LO mod 256 nearest its own clock, tolerating
 *  +/-127 slots of disagreement. With the default 1 s slot that is +/-2 min of RTC
 *  error between radios; the sender's slot is used verbatim for key derivation, so
 *  the two ends agree exactly even across a slot boundary.
 *
 *  Pure functions on caller buffers: reentrant, never block. The RX path decodes a
 *  window on every sub-frame, so decode cost matters (golay24.c).
 * ========================================================================== */
#ifndef MI_H
#define MI_H
#include <stdint.h>

#define AESFH_MI_VER        1
#define AESFH_MI_NIBBLES    18   /* one voice superframe */
#define AESFH_SUBFRAMES     18   /* AMBE sub-frames per superframe */
#define AESFH_MI_SLOT_MOD   256  /* SLOT_LO modulus (8 bits) */

/* ---- transmit ---------------------------------------------------------- */

/* Build the 18 nibbles (each 0..15) for superframe `sfc` of a session identified
 * by (tx_nonce, time_slot). Call once per superframe; emit nib[i] into the low
 * nibble of byte AESFH_MI_BYTE (voice_session.h) of AMBE sub-frame i. */
void aesfh_mi_encode(uint16_t sfc, uint32_t tx_nonce, uint64_t time_slot,
                     uint8_t nib[AESFH_MI_NIBBLES]);

/* ---- receive ----------------------------------------------------------- */

/* Decoded contents of one superframe's MI word. */
typedef struct {
    uint8_t  ver;
    uint16_t sfc;
    uint8_t  is_hi;      /* 1 = this word carried NONCE_HI+SLOT_LO, 0 = NONCE_LO */
    uint32_t pay;        /* raw 20-bit payload */
    int      errors;     /* total bit errors corrected across the 3 codewords */
} aesfh_mi_word;

/* Decode 18 received nibbles. Returns 0 on success, -1 if any codeword was
 * uncorrectable or the version field is not AESFH_MI_VER. */
int aesfh_mi_decode(const uint8_t nib[AESFH_MI_NIBBLES], aesfh_mi_word *w);

/* ── v3: single advancing 32-bit IV + 4-bit CRC in one superframe (same FEC bearer) ──────
 * The IV is its own phase (advancing counter), so one clean superframe recovers a full IV candidate.
 * aesfh_iv_advance: the ONE definition of the advance. aesfh_iv_encode packs IV+CRC4 into the 18
 * nibbles; aesfh_iv_decode returns 0 + the IV (and Golay error count) only if the CRC validates, else
 * -1. RX cold-lock = two consecutive clean windows with cand == aesfh_iv_advance(accepted) (voice
 * layer). Selected in the voice path by the runtime `use_v3` field (like `use_v2`), so one build runs
 * both codecs. The codec itself is always compiled and available. */
uint32_t aesfh_iv_advance(uint32_t iv);
void     aesfh_iv_encode(uint32_t iv, uint8_t nib[AESFH_MI_NIBBLES]);
int      aesfh_iv_decode(const uint8_t nib[AESFH_MI_NIBBLES], uint32_t *iv_out, int *errors_out);

/* Receiver-side session accumulator: feed it decoded words until `acquired`. */
typedef struct {
    uint32_t nonce;
    uint8_t  slot_lo;
    uint16_t sfc;          /* SFC of the most recently accepted word */
    uint16_t sfc_lo, sfc_hi;
    uint8_t  have_lo, have_hi;
    uint8_t  acquired;     /* 1 = nonce+slot_lo are complete and consistent */
} aesfh_mi_rx;

void aesfh_mi_rx_init(aesfh_mi_rx *rx);

/* Fold one decoded word in. Returns 1 when the session has just become (or
 * remains) acquired, 0 while still incomplete. A backwards or far-jumping SFC is
 * treated as a new call and resets the half-collected state. */
int aesfh_mi_rx_feed(aesfh_mi_rx *rx, const aesfh_mi_word *w);

/* ---- v2 codec (phase-first triple-SFC beacon) ---------------------------------------------------
 * Stronger coding for the PHASE: v2 spends the whole 72-bit budget on ROBUSTNESS:
 *   even SFC  -> BEACON: all 3 Golay codewords carry the 12-bit SFC; decode = strict >=2-of-3 AGREE
 *               (recover ~97% at the measured BER vs ~79% for v1; 0% falselock; 0% mis-lock).
 *   odd  SFC  -> NONCE:  g0 = SFC (1 copy), g1|g2 = a 24-bit nonce/slot chunk; two rotations
 *               (sfc>>1)&1 carry nonce[31:8] then nonce[7:0]||slot[7:0] over 2 odd superframes.
 * Acquisition trusts ONLY beacons (>=2-agree, even) -> the 18-position window search stays clean.
 * The nonce is read from NONCE superframes POST-lock (when the RX knows sfc is odd). Same 18-nibble
 * airtime, same Golay, same interleave as v1 — only the payload allocation changes. Wire-incompatible
 * with v1: BOTH radios must run the same codec. */
typedef struct {
    uint8_t  ok;        /* 1 = decoded to a usable beacon or nonce word            */
    uint8_t  beacon;    /* 1 = high-confidence SFC (>=2-of-3 agree, even)           */
    uint16_t sfc;       /* the SFC (beacon: agreed even; nonce-sf: g0, odd)         */
    uint8_t  rot;       /* nonce rotation (sfc>>1)&1 — valid when !beacon           */
    uint8_t  chunk_ok;  /* 1 = the 24-bit nonce chunk (g1,g2) both decoded          */
    uint32_t chunk;     /* 24-bit nonce chunk = g1<<12 | g2                         */
} aesfh_mi2_word;

void aesfh_mi_encode2(uint16_t sfc, uint32_t tx_nonce, uint64_t time_slot,
                      uint8_t nib[AESFH_MI_NIBBLES]);
int  aesfh_mi_decode2(const uint8_t nib[AESFH_MI_NIBBLES], aesfh_mi2_word *w);
int  aesfh_mi_rx_feed2(aesfh_mi_rx *rx, const aesfh_mi2_word *w);   /* accumulates the nonce chunks */

/* ---- helpers ----------------------------------------------------------- */

/* Rebuild the transmitter's full slot from our own clock plus the 8 low bits
 * heard on air, choosing the congruent candidate nearest `local_slot`. */
uint64_t aesfh_slot_reconstruct(uint64_t local_slot, uint8_t slot_lo);

/* The CTR frame index for sub-frame `sub` (0..17) of superframe `sfc`. Both ends
 * compute this identically, so no keystream is ever reused or misaligned. */
static inline uint32_t aesfh_mi_frame_index(uint16_t sfc, uint8_t sub)
{
    return (uint32_t)sfc * AESFH_SUBFRAMES + sub;
}

#endif

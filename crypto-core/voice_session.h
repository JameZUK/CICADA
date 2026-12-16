/* ============================================================================
 *  AESFH voice session — the v3 encrypted-voice codec. Ties the crypt
 *  (derive.c), the 49-bit AMBE footprint (crypt49, voice_session.c) and the
 *  in-band IV channel (mi.c) into one TX/RX pair.
 *
 *  THE PROBLEM THIS SOLVES
 *  A free-running frame index on each radio only stays locked if both ends
 *  start counting at the same instant — false for any receiver that joins late,
 *  misses a burst, or simply powers on mid-over. Here the keystream position is
 *  instead DERIVED from what is on the air: every superframe is keyed from its
 *  own IV and the talker's DMR ID,
 *
 *      K_sf = aesfh_session_init_v2(seed, time_slot, IV_sf, sender),   frame_index = sub
 *
 *  and the IV rides, FEC'd, one MI nibble per sub-frame. IV_0 is fresh per
 *  key-down and advances +1 per superframe. A receiver is therefore
 *  self-synchronising and cannot silently drift out of keystream alignment.
 *
 *  THE SENDER. Each radio draws its IVs from its own space, so in a net of more
 *  than two radios two members can send on the same IV; the sender's DMR ID in
 *  the derivation keeps their keystreams unrelated (derive.h). The transmitter
 *  names itself (the SRC of the over's own LC); the receiver learns the talker
 *  from the call's LC (aesfh_voice_rx_set_sender). The phase lock needs only the
 *  MI, so a receiver can lock before it knows the talker; until it does, nothing
 *  is decrypted: voice carries no MAC, so a guessed talker would play noise.
 *
 *  FRAME GEOMETRY
 *  One superframe = 18 AMBE sub-frames x 9 bytes = 360 ms. Per sub-frame:
 *    bytes 0..5 + bit7 of byte 6 = 49 voice info bits -> encrypted
 *    low nibble of byte AESFH_MI_BYTE = the MI nibble, stamped AFTER the crypt
 *                                       so it survives it (see AESFH_MI_BYTE)
 *
 *  RX BEHAVIOUR
 *  Unlocked: output is muted or held (a receiver without the session must emit
 *  nothing, not noise). The PI header carries IV_0, so a receiver that hears it
 *  finds the phase by matching the known IV stream; otherwise it locks on two
 *  advance-consistent clean MI windows (2-of-2). Locked, it FREE-WHEELS —
 *  advances the IV every superframe and re-keys — and confirms each superframe
 *  boundary, so a noise burst never loses the session.
 *
 *  Pure functions on caller-owned state: no I/O, no blocking, no internal
 *  locking, so one aesfh_voice_tx / aesfh_voice_rx must not be shared between
 *  threads. The RX path decodes an MI window on every 20 ms sub-frame, so its
 *  cost matters (golay24.c).
 * ========================================================================== */
#ifndef VOICE_SESSION_H
#define VOICE_SESSION_H
#include <stdint.h>
#include "derive.h"
#include "mi.h"

#define AESFH_SUBFRAME_BYTES 9
#define AESFH_SUBFRAME_MS    20   /* 3 AMBE sub-frames per 60 ms DMR burst */

/* ---- where the in-band MI rides --------------------------------------------
 * These two are the ONE definition of the position (hardcoding it in several
 * files is how copies drift apart). The MI rides the LOW NIBBLE OF BYTE 8,
 * as measured THROUGH THE REAL SCT RELAY: a known pattern sent through it and
 * captured on the far radio passed byte 3 24/24 and byte 8's low nibble 24/24,
 * but byte 5's low nibble only 8/24 (= chance): the SCT TRANSFORMS bytes
 * 5 (low nibble) to 7. Byte 8's low nibble survives the relay intact AND is the
 * low-audio-impact scratch byte.
 * Do not move it on DMR-air-codeword reasoning ("byte 8 is FEC scratch that
 * ambe_fec_encode consumes"): the SCT does not deliver the codeword form (a
 * pre-crypt tap, host-decoded, is 26-62 % uncorrectable at every offset — it is
 * the SCT's own AMBE frame), and the TX path does not call ambe_fec_encode. */
#define AESFH_MI_BYTE        8
#define AESFH_MI_MASK        0x0fu

/* ---- transmit ---------------------------------------------------------- */

typedef struct {
    aesfh_session ses;                   /* keyed for the superframe in flight (K_sf from its IV)            */
    const uint8_t *seed;                 /* borrowed; v3 re-keys from it at every superframe                 */
    uint32_t nonce;                      /* IV_0 of this over (the PI carries it; diag/interop echo)          */
    uint64_t slot;                       /* the time slot this over is keyed in                               */
    uint32_t sender;                     /* this radio's DMR ID, the SRC of the over's LC: the key's sender    */
    uint8_t  sub;                        /* 0..17 within the current superframe                               */
    uint8_t  nib[AESFH_MI_NIBBLES];      /* the 18 IV nibbles of the superframe in flight                     */
    uint32_t v3_iv;                      /* IV of the superframe in flight (advances +1 each superframe)       */
    uint8_t  exhausted;                  /* no keystream: all 4096 superframe IVs used, or no valid sender     */
} aesfh_voice_tx;

/* ── v3 transmit (advancing in-band IV) — THE codec (v1/v2 are retired) ──────────────────────────────
 * Begin a transmission at key-up with a fresh base IV `iv0` (its own phase — no separate SFC). Each
 * superframe is keyed directly from its IV and this radio's DMR ID:
 * K_sf = aesfh_session_init_v2(seed, time_slot, IV_sf, sender_id), and within the superframe crypt uses
 * frame_index = sub. The IV advances +1 per superframe. `sender_id` must be the SRC of the LC this over airs:
 * receivers key with what the LC says. Returns 0, or -1 when sender_id is 0 or above 24 bits: the transmitter is then
 * exhausted from the start and every sub-frame goes out as zeros (no keystream, nothing a receiver could open). */
int  aesfh_voice_tx_start_v3(aesfh_voice_tx *tx, const uint8_t seed[32],
                             uint64_t time_slot, uint32_t iv0, uint32_t sender_id);

/* Encrypt one 9-byte AMBE sub-frame in place and stamp its MI nibble.
 * Call for every sub-frame, in order, for the life of the transmission. */
void aesfh_voice_tx_subframe(aesfh_voice_tx *tx, uint8_t sf[AESFH_SUBFRAME_BYTES]);

/* ---- receive ----------------------------------------------------------- */

typedef enum {
    AESFH_RX_ACQUIRING = 0,   /* no session yet — caller MUST mute this sub-frame */
    AESFH_RX_OK        = 1,   /* decrypted in place */
    AESFH_RX_HELD      = 2,   /* held (hold_head): emit NOTHING now — it is released, decrypted, through the
                               * output queue once the v3 PI anchor finds the phase (aesfh_voice_rx_feed/_pop),
                               * or once the blind acquire of a PI-lost call locks, or — its phase known — once
                               * the talker is (aesfh_voice_rx_set_sender) */
    AESFH_RX_CONCEAL   = 3,   /* pop() only: decrypted, but the burst-FH at-risk check found it damaged —
                               * the caller should replace it (repeat its previous frame). Only with conceal_on. */
} aesfh_rx_state;

/* The rolling MI nibble history: 18 window nibbles plus slack (the v3 PI anchor matches the newest
 * AESFH_V3_PI_MATCH_N of it). Sized as under the retired v1 gap-skip (AESFH_ACQ_SKIP = 4), so the ring and
 * every v3 host fixture stay byte-for-byte the same. */
#define AESFH_ACQ_SKIP 4
#define AESFH_HIST_N   (AESFH_MI_NIBBLES + AESFH_ACQ_SKIP + 2)  /* 24 */
/* The most recent MI nibbles that must match the PI's known IV_0 stream at ONE unique offset before the
 * v3 PI anchor locks. Only the NEWEST N count, so a bad head delivery (the first delivered frame's 3 nibbles
 * can be non-voice) delays the lock by N sub-frames instead of blocking it until it leaves the history.
 * False-match odds ~18 offsets * 16^-6 per step, ~4e-5 over the whole two-superframe search. */
#define AESFH_V3_PI_MATCH_N 6u
/* An alignment that overlaps the known IV_0/IV_0+1 stream by at least this many nibbles at either END also
 * counts as a rival hit (see the search in voice_session.c) — 4 nibbles: a chance rival costs ~16^-4 per offset,
 * and only delays the lock one sub-frame. */
#define AESFH_V3_PI_MIN_OVERLAP 4u
/* THE ANCHOR'S CEILING. The anchor arms before the over's first sub-frame, so after n fed sub-frames the newest
 * one's index in the known stream is AT MOST n-1+AESFH_V3_PI_LOST_SLACK: only head sub-frames the SCT never delivered
 * push it above n-1 (3 in one real capture). Non-voice head records pull it below n-1 by any amount, so there is no
 * floor. An alignment past the ceiling is not a candidate, so the rival one superframe AHEAD (n-1+18) never competes.
 * It matters because IV_0 and IV_0+1 encode identically in nibbles 0-4 and differ at nibble 5 by ONE bit: without the
 * ceiling one bit error there locks IV_0+1 after 6 fed sub-frames (measured: 35 frames played on the wrong IV until
 * the boundary re-sync, in 3 of 72 pairs). */
#ifndef AESFH_V3_PI_LOST_SLACK
#define AESFH_V3_PI_LOST_SLACK 6u
#endif   /* closes the #ifndef AESFH_V3_PI_LOST_SLACK, not the include guard */
/* v3 cold-acquire candidate ring depth (see v3_cand_iv): covers ~AESFH_ACQ_SPAN superframes of clean windows at
 * the observed ~2/superframe density (1 real + ~1 false positive). */
#define AESFH_V3_CANDS 16
/* The held call head. AESFH_V3_HOLD_MAX is sized to the anchor's measured lock (sub-frame 9 on real captures, ~13 on
 * the bench), not to the 54-sub-frame search limit: RAM (the monitor's .bss) is the constraint. It is also the
 * LATENCY CAP: the hold also covers the blind acquire of a PI-lost call (lock ~sub-frame 39) and SLIDES (once full,
 * the oldest held goes out muted), so a PI-lost over is delayed at most 18 x 20 ms = ~0.36 s — chosen over a full
 * ~0.8 s hold (~40) and over no hold. The output queue takes a whole released head plus one CHAN_D frame. */
#ifndef AESFH_V3_HOLD_MAX
#define AESFH_V3_HOLD_MAX 18
#endif
#define AESFH_V3_OQ_N     (AESFH_V3_HOLD_MAX + 6)
/* An output-queue entry whose phase is known but whose talker is not yet: AESFH_OQ_KEYWAIT | its sub-frame index (bits
 * 0..4), | AESFH_OQ_KW_CONCEAL to release it as AESFH_RX_CONCEAL, | AESFH_OQ_KW_HEAD when it was held from the call head.
 * Its superframe IV is in oq_iv. pop() stops at it, as at a held (2) entry. */
#define AESFH_OQ_KEYWAIT    0x80u
#define AESFH_OQ_KW_CONCEAL 0x40u
#define AESFH_OQ_KW_HEAD    0x20u
#define AESFH_OQ_KW_SUB     0x1Fu

/* At-risk bursts that may wait at once: the receive arm leads its burst by 2 (bfh_rx_on_delivery: past the delivery +
 * BFH_RXLEAD), so a hop every burst keeps up to 3 waiting; 4 is that plus one. */
#define AESFH_CONCEAL_Q 4u
typedef struct {
    aesfh_session ses;                   /* keyed for the superframe in flight (v3_rekey)                   */
    const uint8_t *seed;                 /* borrowed; not copied                                            */
    uint64_t local_slot;                 /* our clock (v3_slot's initial value)                             */
    /* THE TALKER: the DMR ID every key is derived for (aesfh_voice_rx_set_sender, from the call's LC). 0 until the call
     * names it: the lock runs on the MI alone, but nothing decrypts. A sub-frame placed while it is 0 waits in the
     * output queue (AESFH_OQ_KEYWAIT) and is decrypted when the talker arrives, or released muted once the wait passes
     * AESFH_V3_HOLD_MAX. */
    uint32_t sender;
    uint8_t  hist[AESFH_HIST_N];         /* rolling MI nibble history (circular)                            */
    uint8_t  hpos;                       /* index of the OLDEST entry                                       */
    uint8_t  filled;
    uint8_t  have_session;               /* a key is known (set at lock; read by the firmware)              */
    uint32_t pi_anchors;                 /* diag: PI anchor locks                                           */
    uint16_t dbg_first_sync;             /* diag: sf_total at first lock (head latency); 0xFFFF until locked       */
    uint16_t dbg_last_desync;            /* diag: sf_total at the last desync/re-acquire; 0xFFFF if none          */
    uint32_t matched;                    /* sub-frames released decrypted                                   */
    uint32_t sf_total, sf_muted;         /* sub-frames fed / released muted                                 */

    /* ── v3 (advancing in-band IV) RX state. The IV is its own phase: stock's 2-of-2
     *    advance-consistency + free-wheel. ───────────────────────────────────────────────────────────── */
    uint8_t  v3_locked;        /* 1 = IV+phase locked (free-wheeling)                                     */
    uint8_t  v3_sub;           /* 0..17 within the superframe in flight, valid once locked                */
    uint32_t v3_iv;            /* accepted IV of the superframe in flight (advances +1 each boundary)      */
    uint32_t v3_key_iv;        /* IV that rx->ses is currently keyed for (per-superframe re-key cache)     */
    uint8_t  v3_have_key;      /* 1 = rx->ses holds a v3 per-superframe key (v3_key_iv valid)             */
    uint64_t v3_slot;          /* the SENDER's time slot v3 keys with — initialised to local_slot at
                                * rx_start (a PI-less blind acquire keys from our own clock) and replaced by
                                * aesfh_voice_rx_set_tx_slot once the PI/embedded LC says which slot the over
                                * was keyed in. v3 carries no slot in its MI, so this is the only way RX learns it. */
    /* Asked for the SENDER's key slot WHEN THE IV IS ADOPTED FROM THE AIR (blind lock, re-acquire, re-sync), with
     * the IV in flight; returns 1 and fills *slot to re-key, 0 to keep the current slot (a PI-named slot, no clock,
     * an ambiguous estimate). NULL (rx_start's default) = keep. The firmware's own slot follower runs only after
     * aesfh_voice_rx_feed returns, so without this hook the held head and the locking delivery would be decrypted
     * under the ARM's slot: across a 30 s slot boundary, ~0.4 s of wrong-key output released as "decrypted". */
    int  (*slot_at_lock)(void *ctx, uint32_t iv, uint64_t *slot);
    void  *slot_ctx;
    /* THE CALLER'S PREDICTION (#189). Asked by the cold acquire, for each clean window it decodes, whether `iv` is the
     * IV the caller predicts for the superframe that window just completed; 1 = lock on it now, on ONE window; 0 = the
     * ordinary 2-of-2 decides. A burst-FH receiver whose follow expired keeps the faded call's IV and when it last heard
     * it: the IV advances +1 per 360 ms superframe, so it knows which IV the call is airing when it rejoins on a
     * rendezvous visit. A clean window equal to one specific predicted value is as strong as the 2-of-2 (the CRC4 and a
     * 32-bit equality, ~2^-32 per predicted value); a wrong prediction (a new over) never matches, and the acquire runs
     * exactly as without it. NULL (rx_start's default) = no prediction. No context pointer, no counter of its own: RAM
     * (the monitor's MSP headroom); the caller holds its state, and counts the 1s it returns — each one is a lock. */
    int  (*iv_expect)(uint32_t iv);
    /* cold-lock: a RING of recent clean windows, each awaiting an advance-consistent continuation. Not a single
     * slot: a false-positive window (passes the 4-bit CRC by chance, ~1/16, with a garbage IV) lands ~1 sub-frame
     * after each real superframe boundary and would overwrite the real candidate before its pair arrives (on a real
     * capture a single-slot acquire won 0 locks). Each new clean window is tested against ALL retained ones; the
     * advance-consistency test (cand == advance^g(prior), ~2^-32 false-lock — test_iv_advance 0/40000) keeps every
     * retained candidate safe, so a larger ring can only help, never false-lock. */
    uint32_t v3_cand_iv[AESFH_V3_CANDS];
    uint32_t v3_cand_at[AESFH_V3_CANDS];   /* sf_total when each candidate window was recorded            */
    uint8_t  v3_cand_n;                    /* valid entries (saturates at AESFH_V3_CANDS)                  */
    uint8_t  v3_cand_head;                 /* next write slot (circular)                                  */
    /* steady-state re-sync: a decodable boundary disagreeing with the free-wheel is held for a 2-of-2 adopt */
    uint8_t  v3_pend_valid;
    uint32_t v3_pend_iv;
    uint8_t  v3_disagree;      /* consecutive decodable boundaries disagreeing with the free-wheeled IV    */
    /* diag */
    uint32_t v3_locks;         /* cold locks won (2-of-2, or ONE window on the caller's prediction)        */
    uint32_t v3_freewheels;    /* boundaries carried by the deterministic advance (undecodable window)     */
    uint32_t v3_resyncs;       /* IV re-adopted after a slip (2-of-2)                                      */
    uint32_t v3_desyncs;       /* locks given up (sustained disagreement) -> blind re-acquire              */
    uint32_t v3_reacq;         /* parallel re-locks onto a decodable off-phase IV (new over / drift)        */
    /* PI ANCHOR (v3). The PI header carries IV_0; armed only before the call's first sub-frame. */
    uint8_t  v3_pi_pending;    /* 1 = searching the phase of the known IV_0 (v3_pi_iv) in the received MI   */
    uint32_t v3_pi_iv;         /* IV_0 from the PI                                                          */
    uint8_t  v3_pi_phase;      /* diag: sub (mod 18) of the first fed sub-frame at anchor lock (15 = 3 head records) */
    uint32_t v3_pi_gaveup;     /* diag: PI anchors that found no unique phase (wrong/degenerate IV_0)      */
    /* HOLD-THEN-DECRYPT THE CALL HEAD. The PI anchor locks ~sub-frame 9-13; muting everything before that loses ~12
     * of ~180 sub-frames in a 4 s over. Once the phase is found, every EARLIER sub-frame's phase is known too, so with
     * hold_head set the searching sub-frames are HELD, decrypted at the lock, and released first through an ordered
     * output queue — at the cost of a constant ~0.25 s playout latency, with no false-lock risk added. Sub-frames
     * BEFORE the known stream (the SCT's non-voice head records) and a search that gives up release MUTED. */
    uint8_t  hold_head;                                  /* 1 = hold the unlocked call head (set by the caller) */
    /* ONE ring: held sub-frames are queued as PENDING (oq_st 2) and pop() stops at them; the PI lock decrypts them
     * IN PLACE (-> 1) or a give-up mutes them (-> 0). No second copy of the head (RAM: the monitor's .bss). */
    uint8_t  oq[AESFH_V3_OQ_N][AESFH_SUBFRAME_BYTES];    /* ordered output queue (feed/pop)                  */
    uint8_t  oq_st[AESFH_V3_OQ_N];                       /* 0 = mute, 1 = decrypted, 2 = held (pending),
                                                          * 3 = conceal, AESFH_OQ_KEYWAIT|... = waiting for the talker */
    uint32_t oq_iv[AESFH_V3_OQ_N];                       /* AESFH_OQ_KEYWAIT: the superframe IV it decrypts under */
    uint8_t  oq_head, oq_n;
    uint8_t  held_n;                                     /* pending (held) entries at the queue's tail        */
    uint16_t held_base;                                  /* call-relative feed index of the first held entry  */
    uint8_t  hold_req;                                   /* subframe() -> feed(): queue this one as held      */
    uint8_t  key_req;                                    /* subframe() -> feed(): queue this one to wait for the
                                                          * talker, as key_st with IV key_iv                  */
    uint8_t  key_st;
    uint32_t key_iv;
    uint32_t talker_held;      /* diag: sub-frames that waited for the talker and were released decrypted          */
    uint32_t talker_lost;      /* diag: ...released muted (the wait passed AESFH_V3_HOLD_MAX, or the call ended)   */
    uint32_t talker_changes;   /* diag: an LC named another talker after one was known (a new call's key)          */
    uint32_t talker_voided;    /* diag: sub-frames decrypted under the previous talker, still queued, muted        */
    /* BURST-FH CONCEALMENT. A receive hop damages the PRE-SYNC half of the first burst heard on the new channel
     * (measured: its first sub-frame garbled in ~half the hops). The SCT flags nothing per frame, but a LOCKED v3
     * receiver knows the MI nibble every sub-frame must carry, so the at-risk sub-frame's own nibble says whether it
     * arrived intact. The caller arms the burst it hopped to (aesfh_voice_rx_atrisk). A mismatch is always COUNTED
     * (conceal_hits) and, with conceal_on, queued as AESFH_RX_CONCEAL for the caller to replace. */
    uint8_t  conceal_on;       /* 1 = mark a damaged at-risk sub-frame AESFH_RX_CONCEAL (caller-set)       */
    uint8_t  conceal_n;        /* armed at-risk bursts waiting to be checked, 0..AESFH_CONCEAL_Q          */
    uint8_t  conceal_req;      /* subframe() -> feed(): queue THIS sub-frame as CONCEAL                    */
    uint32_t conceal_q[AESFH_CONCEAL_Q];   /* their aesfh_bfh_burst numbers, oldest first                        */
    uint32_t v3_enc_iv;        /* IV whose nibbles v3_enc_nib holds (cache: one encode per superframe)     */
    uint8_t  v3_enc_ok;
    uint8_t  v3_enc_nib[AESFH_MI_NIBBLES];
    /* THE NIBBLE GUARD (v3_nib_guard): each sub-frame carries one nibble of its superframe's IV in the clear, so a
     * LOCKED receiver can check frame by frame, without the key, that the air is still on ITS IV stream.
     * AESFH_V3_NIB_MUTE consecutive disagreeing nibbles = the air has left it (e.g. a new over after a missed call end:
     * 33 wrong frames on a real capture) -> MUTE until AESFH_V3_NIB_CLEAR agree or a lock / re-sync / re-acquire. */
    uint8_t  nib_guard_on;     /* 1 = mute while the guard is tripped (caller-set: the setting / bench override)   */
    uint8_t  v3_nib_mute;      /* the guard is tripped (tracked even with nib_guard_on 0: the off arm's evidence)  */
    uint8_t  v3_nib_run;       /* consecutive locked sub-frames whose nibble disagreed                             */
    uint8_t  v3_nib_agree;     /* ...agreed, while tripped                                                         */
    uint8_t  v3_nib_run_max;   /* diag: the longest disagreeing run                                                */
    uint32_t v3_nib_miss;      /* diag: locked sub-frames whose nibble disagreed                                   */
    uint32_t v3_nib_trips;     /* diag: times the guard tripped                                                    */
    uint32_t v3_nib_flagged;   /* diag: locked sub-frames decrypted while tripped (would be / were muted)          */
    uint32_t v3_nib_muted;     /* diag: ...of them muted (nib_guard_on)                                            */
    /* ADAPTIVE: the guard LEARNS, per call (zeroed with the session), which burst positions (v3_sub % 3) the channel
     * damages and judges by the trusted ones only (v3_nib_trusted). Why: burst FH's retune damages slots 0/1 of every
     * hopped burst, and an all-slot guard trips on that ordinary hop damage (measured: 24 trips, 150 sub-frames muted
     * in 12 overs, 480 s). A wrong stream disagrees on EVERY position, so the best one still catches it. */
    uint16_t v3_nib_rate[AESFH_BFH_SUBS_PER_BURST];   /* per position: nibble-miss EWMA, Q12 (4096 = every nibble wrong) */
    uint32_t v3_nib_untrusted; /* diag: locked sub-frames the guard set aside (their position was not trusted)         */
    uint32_t conceal_checked;  /* diag: at-risk sub-frames checked                                         */
    uint32_t conceal_hits;     /* diag: ... whose nibble was wrong (concealed when conceal_on)             */
    uint32_t held_recovered;   /* diag: head sub-frames decrypted after the lock instead of muted          */
    uint32_t held_dropped;     /* diag: head sub-frames released muted (non-voice head / search gave up)    */
    uint32_t oq_overflow;      /* diag: outputs lost to a full queue (must stay 0)                         */
} aesfh_voice_rx;

/* v3 lock tuning. AESFH_V3_DESYNC_FAILS: consecutive DECODABLE boundaries that disagree with
 * the free-wheeled IV and do not form a 2-of-2 adopt pair before the lock is given up. Noise never trips
 * it — an undecodable window free-wheels (advances deterministically); only a sustained, decodable,
 * non-continuing disagreement (a genuinely wrong phase) counts. */
/* The nibble guard's thresholds (see aesfh_voice_rx.nib_guard_on): a wrong stream disagrees 15 times in 16, so 4 in a
 * row trips within ~4 sub-frames of leaving it, while one lost burst-FH burst (3 sub-frames) cannot; 3 agreeing in a row on a
 * wrong stream is 1 in 4096. */
#ifndef AESFH_V3_NIB_MUTE
#define AESFH_V3_NIB_MUTE  4u
#endif
#ifndef AESFH_V3_NIB_CLEAR
#define AESFH_V3_NIB_CLEAR 3u
#endif
/* The ADAPTIVE guard (aesfh_voice_rx.v3_nib_rate): each position's miss rate is an EWMA with alpha = 2^-SHIFT per
 * update of THAT position (1/64: a damaged slot is set aside ~1.7 s into a call); a position is trusted while its rate
 * is within MARGIN of the best position's (Q12, 384 = 9.4 %). Only trusted positions count toward MUTE / CLEAR, so a
 * wrong stream's false-clear odds stay (1/16)^CLEAR; on a clean channel every position is trusted.
 * CHOSEN BY SWEEP against a REAL new-over boundary (test_v3_reacq; all-slot guard: run 5 / 4 played wrong) and
 * burst-FH hop damage (test_burst_fh t_nib_adaptive; all-slot guard: 295 trips / 1734 muted). SHIFT/MARGIN -> real
 * run/wrong | hop trips/muted: 5/256 7/6 | 4/27 · 5/384 7/6 | 9/56 · 5/512 5/4 | 16/96 · 6/256 7/6 | 4/29 ·
 * 6/384 5/4 | 7/41 · 6/512 5/4 | 15/104. 6/384 alone keeps the real-boundary result AND removes ~98 % of the false
 * trips: a tighter margin is slower on the real boundary, a wider one re-trusts the hop-damaged slots. */
#ifndef AESFH_V3_NIB_EWMA_SHIFT
#define AESFH_V3_NIB_EWMA_SHIFT 6u
#endif
#ifndef AESFH_V3_NIB_TRUST_MARGIN
#define AESFH_V3_NIB_TRUST_MARGIN 384u
#endif
#ifndef AESFH_V3_DESYNC_FAILS
#define AESFH_V3_DESYNC_FAILS 4
#endif

/* The cold acquire (and the parallel re-acquire) pair two clean windows up to this many superframes apart: 8, not 4,
 * at the measured real-air sub-frame loss (measured on the retired v1 blind acquire; v3 inherits the width).
 * Note: no v3-specific test pins 8 vs 4. */
#ifndef AESFH_ACQ_SPAN
#define AESFH_ACQ_SPAN 8
#endif

/* `seed` must outlive the session. `local_slot` is this radio's own clock. The talker starts unknown. */
void aesfh_voice_rx_start(aesfh_voice_rx *rx, const uint8_t seed[32],
                          uint64_t local_slot);

/* THE TALKER, from the call's LC (its SRC): the DMR ID the receiver keys with. The first one known releases every
 * sub-frame waiting for it, decrypted. A different one after that is a new call's key: the cached key is dropped, and
 * everything not yet released that was decrypted under the previous talker, or held before its phase was known, is
 * muted, so nothing plays under the wrong key. The phase lock is kept (it is the MI's, not the key's); a new over on
 * another IV is found by the re-acquire as before. Returns 0 (adopted, or the same talker), 1 (another talker), -1 (0
 * or above 24 bits: refused, nothing changes). There is no cache across arms: aesfh_voice_rx_start forgets it. */
int  aesfh_voice_rx_set_sender(aesfh_voice_rx *rx, uint32_t sender_id);

/* TIME-ROTATING KEY: adopt the sender's key slot (the full slot, already reconstructed from the
 * 8-bit slot_lo the TX puts in the PI key-ID byte — aesfh_slot_reconstruct). A change drops the cached
 * per-superframe key so the next superframe re-keys under it. The slot only enters the HKDF salt, never the
 * CTR block, so a wrong slot can fail to decrypt but can never reuse keystream. */
void aesfh_voice_rx_set_tx_slot(aesfh_voice_rx *rx, uint64_t tx_slot);

/* Feed one received 9-byte sub-frame; decrypted in place when the return value is
 * AESFH_RX_OK. NO sub-frame index is required: neither bearer supplies one (stock's
 * CHAN_D carries none, and neither does ours — chan_d_recv returns bare AMBE), so
 * RX recovers the superframe phase from the in-band IV itself (2-of-2 advance-consistency). */
aesfh_rx_state aesfh_voice_rx_subframe(aesfh_voice_rx *rx,
                                       uint8_t sf[AESFH_SUBFRAME_BYTES]);

/* The PI's IV_0: arms the v3 known-IV phase search, ONLY before the call's first sub-frame (see the .c). */
void aesfh_voice_rx_pi_anchor(aesfh_voice_rx *rx, uint32_t nonce);

/* ---- frame-level convenience -------------------------------------------
 * A CHAN_D frame is len/9 AMBE sub-frames (DMR: 27 B = 3). These loop the
 * per-sub-frame calls over a whole frame for the relay. Trailing bytes
 * (len % 9) pass through untouched. */

void aesfh_voice_tx_frame(aesfh_voice_tx *tx, uint8_t *buf, int len);

/* Returns the number of sub-frames successfully decrypted. If that is less than
 * len/9 the frame is NOT fully recovered and the caller must MUTE it — never
 * re-inject a partially-decrypted frame into the vocoder. */
int  aesfh_voice_rx_frame(aesfh_voice_rx *rx, uint8_t *buf, int len);
/* The ORDERED path (use with hold_head): feed `len` bytes of sub-frames; results go to the output queue in
 * transmission order — held head sub-frames are released (decrypted, or muted) BEFORE anything fed after them.
 * Returns the number of sub-frames queued by this call. pop returns 1 = decrypted, 0 = mute (caller silences the
 * AMBE bytes), 3 = AESFH_RX_CONCEAL (decrypted but damaged: replace it — only with conceal_on), -1 = empty, or the
 * oldest is still pending (held for its phase, or waiting for the talker). */
int  aesfh_voice_rx_feed(aesfh_voice_rx *rx, const uint8_t *buf, int len);
int  aesfh_voice_rx_pop(aesfh_voice_rx *rx, uint8_t out[AESFH_SUBFRAME_BYTES]);
int  aesfh_voice_rx_queued(const aesfh_voice_rx *rx);
/* The call ENDED: drop everything still queued (as stock's teardown re-inits its decrypt ring). A held head, and anything
 * still waiting for the talker, is released muted first so its counters stay honest. The session and the per-call counters are untouched — the next call's crypto
 * arm (aesfh_voice_rx_start) resets those. */
void aesfh_voice_rx_drop_queue(aesfh_voice_rx *rx);

/* BURST FH on a v3 receiver. next_burst: 1 + the burst number (aesfh_bfh_burst) of the NEXT sub-frame
 * the receiver expects, if it is locked; 0 if not (the caller then has no clock: park on the rendezvous).
 * atrisk: the caller just hopped and `burst` is the first burst it will hear on the new channel — check that
 * burst's first sub-frame (see conceal_on in aesfh_voice_rx). Arms QUEUE (up to AESFH_CONCEAL_Q, oldest dropped): the
 * receiver arms two bursts ahead, so with a hop every burst the next arm comes before the armed burst is fed. A new arm
 * must not replace an unchecked one: that checks 0 of 130 damaged bursts (test_burst_fh t_conceal_every1). */
int  aesfh_voice_rx_next_burst(const aesfh_voice_rx *rx, uint32_t *burst);
/* The caller KNOWS sub-frames were lost (a burst-FH receiver measured a delivery gap in time): advance a
 * LOCKED v3 receiver's phase past them, so its burst clock and keystream index stay on the air's. Unlocked: no-op
 * (there is no phase to advance; re-acquisition finds it). Returns 1 if it advanced. */
int  aesfh_voice_rx_skip(aesfh_voice_rx *rx, uint32_t nsub);
void aesfh_voice_rx_atrisk(aesfh_voice_rx *rx, uint32_t burst);

#endif

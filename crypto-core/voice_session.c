/* The v3 voice codec (voice_session.h): the TX that encrypts each AMBE sub-frame on its superframe's IV key (named for
 * this radio as the sender) and stamps the IV nibble, and the RX that recovers the IV and phase from the air — PI anchor,
 * blind 2-of-2 acquire, free-wheel, boundary re-sync, parallel re-acquire — with the held call head, the wait for the
 * talker's DMR ID, the nibble guard and burst-FH concealment.
 *
 * Pure functions on caller-owned state: no I/O, no blocking, no locking. Each "fault injection (R-C3)" switch below
 * reintroduces one defect for a crypto-core test to catch. */
#include "voice_session.h"
#include <string.h>

/* The 49-bit AMBE footprint: bytes 0..5 plus bit 7 of byte 6. Symmetric, so the
 * same call decrypts. The other bits are not encrypted; the MI nibble rides the
 * low nibble of byte AESFH_MI_BYTE in the clear. */
static void crypt49(const aesfh_session *s, uint32_t frame_index,
                    uint8_t sf[AESFH_SUBFRAME_BYTES])
{
    uint8_t zero[9] = {0}, ks[9];
    aesfh_frame_crypt(s, frame_index, zero, ks, 9);
    for (int j = 0; j < 6; j++) sf[j] ^= ks[j];
    sf[6] ^= (uint8_t)(ks[6] & 0x80);
}

/* V3 ONLY. The v1 split-nonce and v2 triple-SFC-beacon MI codecs and their receive machinery are retired: v3 is the
 * only codec the PI / role / lease machinery supports. */

/* ---- transmit ---------------------------------------------------------- */

/* v3 transmit — begin an advancing-IV over. IV_0 is the fresh per-PTT base (its own phase, no SFC).
 * Superframe 0 is keyed from IV_0 and its 18 nibbles carry IV_0; each wrap advances the IV, re-keys from it
 * (K_sf = HKDF(seed, slot, IV_sf, sender)) and re-encodes. */
int aesfh_voice_tx_start_v3(aesfh_voice_tx *tx, const uint8_t seed[32],
                            uint64_t time_slot, uint32_t iv0, uint32_t sender_id)
{
    /* K_sf for superframe 0. A refused sender wipes the session (derive.c): exhausted, so nothing is encrypted with it */
    const int r = aesfh_session_init_v2(&tx->ses, seed, time_slot, iv0, sender_id);
    tx->seed   = seed;
    tx->nonce  = iv0;                    /* diag/interop echo; the live value is v3_iv */
    tx->slot   = time_slot;
    tx->sender = sender_id;
    tx->sub    = 0;
    tx->v3_iv  = iv0;
    tx->exhausted = (uint8_t)(r != 0);
    aesfh_iv_encode(iv0, tx->nib);       /* the 18 nibbles for superframe 0 */
    return r;
}

/* Encrypt one sub-frame on the superframe's IV key (frame_index = sub) and stamp its IV nibble. At the
 * superframe wrap, advance the IV, re-key from it, and re-encode the 18 nibbles for the new superframe. */
void aesfh_voice_tx_subframe(aesfh_voice_tx *tx, uint8_t sf[AESFH_SUBFRAME_BYTES])
{
    /* THE OVER'S IV SPACE IS 12 BITS. IV_sf = role<<31 | over<<12 | sf, +1 per superframe, so after superframe 0xFFF
     * the next +1 would CARRY INTO THE OVER FIELD: IV_0 of the NEXT over index, whose keystream that over will use
     * again — reuse across overs. 4096 x 360 ms = 1474.6 s; the PA interlock (300 s) keeps 4.9x of margin (checked by
     * check_keydown_caps.py), and this stop holds even if that changes. Exhausted, the sub-frame goes out as ZEROS —
     * no keystream, nothing to cancel against. test_sfc_wrap proves both edges. */
    if (tx->exhausted) {
        for (unsigned i = 0; i < AESFH_SUBFRAME_BYTES; i++) sf[i] = 0;
        return;
    }
    crypt49(&tx->ses, tx->sub, sf);
    sf[AESFH_MI_BYTE] = (uint8_t)((sf[AESFH_MI_BYTE] & ~AESFH_MI_MASK)
                                 | (tx->nib[tx->sub] & AESFH_MI_MASK));
    if (++tx->sub >= AESFH_SUBFRAMES) {
        tx->sub   = 0;
#ifndef AESFH_V3_FAULT_IV_CARRY           /* fault injection (R-C3): carry into the next over's IV_0 */
        if ((tx->v3_iv & 0xFFFu) == 0xFFFu) { tx->exhausted = 1; return; }
#endif
        tx->v3_iv = aesfh_iv_advance(tx->v3_iv);
        if (aesfh_session_init_v2(&tx->ses, tx->seed, tx->slot, tx->v3_iv, tx->sender) != 0) tx->exhausted = 1;
        aesfh_iv_encode(tx->v3_iv, tx->nib);
    }
}

/* ---- receive ----------------------------------------------------------- */

void aesfh_voice_rx_start(aesfh_voice_rx *rx, const uint8_t seed[32],
                          uint64_t local_slot)
{
    memset(rx, 0, sizeof *rx);
    rx->dbg_first_sync = 0xFFFFu; rx->dbg_last_desync = 0xFFFFu;   /* diag: no lock / desync yet */
    rx->seed       = seed;
    rx->local_slot = local_slot;
    rx->v3_slot    = local_slot;
}

void aesfh_voice_rx_set_tx_slot(aesfh_voice_rx *rx, uint64_t tx_slot)
{
#ifndef AESFH_V3_NO_TX_SLOT   /* fault injection (R-C3): RX keeps keying from its own clock */
    if (rx->v3_slot != tx_slot) { rx->v3_slot = tx_slot; rx->v3_have_key = 0; }
#else
    (void)rx; (void)tx_slot;
#endif
}

/* Read out the trailing AESFH_MI_NIBBLES (18) in transmission order, from the AESFH_HIST_N-deep ring.
 * rx->hpos points at the OLDEST slot, so the newest 18 are the last 18 of the ring: hist[hpos + (HIST_N -
 * 18) .. hpos + HIST_N-1] modulo HIST_N. When HIST_N == 18 this reduces to the old hist[hpos..hpos+17]. */
static void window(const aesfh_voice_rx *rx, uint8_t out[AESFH_MI_NIBBLES])
{
    for (unsigned i = 0; i < AESFH_MI_NIBBLES; i++)
        out[i] = rx->hist[(rx->hpos + (AESFH_HIST_N - AESFH_MI_NIBBLES) + i) % AESFH_HIST_N];
}

/* v3 PI anchor: the PI carries IV_0. Knowing IV_0, the receiver knows the exact MI nibbles of
 * superframes 0 and 1, and v3_rx_subframe finds the PHASE by matching them (it does NOT assume the next
 * sub-frame is sub 0 — the SCT can drop the first voice burst). Without it v3 waits for two advance-consistent
 * blind windows: ~50 sub-frames = ~1 s muted at the head of EVERY over (measured, n=8: kp ~95 %).
 * ARMED ONLY BEFORE THE CALL'S FIRST SUB-FRAME (sf_total == 0): a late joiner or a mid-call PI falls back
 * to the blind acquire unchanged. */
void aesfh_voice_rx_pi_anchor(aesfh_voice_rx *rx, uint32_t nonce)
{
#ifndef AESFH_V3_NO_PI_ANCHOR   /* fault injection (R-C3): the head returns to the blind 2-of-2 acquire */
    if (!rx->v3_locked && rx->sf_total == 0) { rx->v3_pi_pending = 1; rx->v3_pi_iv = nonce; }
#else
    (void)rx; (void)nonce;
#endif
}

/* ==== v3 receive (advancing in-band IV) ============================================================
 * The IV is its own phase, so this is stock's whole crypt-stream receiver lock structure-for-structure,
 * NOT a looser invention: recover a candidate IV from
 * one clean MI window, confirm it against the deterministic advance of the last accepted (2-of-2), then
 * FREE-WHEEL — advance the IV every superframe and re-key from it, so a locked session is never lost to
 * a noise burst. */

/* re-key rx->ses to K_sf = HKDF(seed, v3_slot, iv, sender) for this superframe's IV, if not already there. 0 = no key:
 * the talker is not known yet, so nothing may be decrypted (the caller makes the sub-frame wait for it, or mutes it). */
static int v3_rekey(aesfh_voice_rx *rx, uint32_t iv)
{
#ifndef AESFH_V3_FAULT_TALKER_GUESSED   /* fault injection (R-C3): an unknown talker is keyed as a guessed one */
    const uint32_t snd = rx->sender;
#else
    const uint32_t snd = rx->sender ? rx->sender : 1u;
#endif
    if (!snd) return 0;
    if (rx->v3_have_key && rx->v3_key_iv == iv) return 1;
    if (aesfh_session_init_v2(&rx->ses, rx->seed, rx->v3_slot, iv, snd) != 0) { rx->v3_have_key = 0; return 0; }
    rx->v3_key_iv   = iv;
    rx->v3_have_key = 1;
    return 1;
}

/* The sub-frame being fed is placed at (iv, sub) but there is no key: the talker is not known yet. With the ordered
 * path (hold_head) it waits in the output queue (feed() queues it; aesfh_voice_rx_set_sender decrypts it); the in-place
 * path has no queue and mutes it. */
static aesfh_rx_state v3_keywait(aesfh_voice_rx *rx, uint32_t iv, uint8_t sub)
{
    if (rx->hold_head) {
        rx->key_req = 1; rx->key_iv = iv; rx->key_st = (uint8_t)(AESFH_OQ_KEYWAIT | sub);
        return AESFH_RX_HELD;
    }
    rx->talker_lost++; rx->sf_muted++;
    return AESFH_RX_ACQUIRING;
}

/* The sub-frame being fed, at (iv, sub): decrypted in place (AESFH_RX_OK), or waiting for the talker. */
static aesfh_rx_state v3_crypt_fed(aesfh_voice_rx *rx, uint32_t iv, uint8_t sub, uint8_t sf[AESFH_SUBFRAME_BYTES])
{
    if (!v3_rekey(rx, iv)) return v3_keywait(rx, iv, sub);
    crypt49(&rx->ses, sub, sf);
    rx->matched++;
    return AESFH_RX_OK;
}

/* A held head entry (queue index `at`) whose phase is now known: decrypted in place, or left waiting for the talker. */
static void v3_place(aesfh_voice_rx *rx, uint8_t at, uint32_t iv, uint8_t sub)
{
    if (v3_rekey(rx, iv)) {
        crypt49(&rx->ses, sub, rx->oq[at]);
        rx->oq_st[at] = 1; rx->held_recovered++; rx->matched++;
        return;
    }
    rx->oq_st[at] = (uint8_t)(AESFH_OQ_KEYWAIT | AESFH_OQ_KW_HEAD | sub);
    rx->oq_iv[at] = iv;
}

/* The wait for the talker is bounded like the head hold: once AESFH_V3_HOLD_MAX entries are queued from the oldest one
 * still waiting, that one is released muted, in order, so the playout delay never exceeds the head hold's. */
static void v3_keywait_bound(aesfh_voice_rx *rx)
{
    for (;;) {
        uint8_t k = 0;
        while (k < rx->oq_n && !(rx->oq_st[(rx->oq_head + k) % AESFH_V3_OQ_N] & AESFH_OQ_KEYWAIT)) k++;
        if (k >= rx->oq_n || (uint8_t)(rx->oq_n - k) <= AESFH_V3_HOLD_MAX) return;
        rx->oq_st[(rx->oq_head + k) % AESFH_V3_OQ_N] = 0;
        rx->talker_lost++; rx->sf_muted++;
    }
}

/* The IV was just adopted from the air: ask the firmware which slot the sender keyed in, BEFORE anything is
 * decrypted under it (the held head, the locking sub-frame). `iv` is the superframe IV in flight after the adoption — the
 * same value the firmware's per-delivery follower reads (rx->v3_iv), so both resolve the same key-down slot. */
static void v3_slot_at_lock(aesfh_voice_rx *rx, uint32_t iv)
{
#ifndef AESFH_V3_FAULT_LOCK_SLOT_IGNORED   /* fault injection (R-C3): the lock keys with the ARM's slot */
    uint64_t s;
    if (rx->slot_at_lock && rx->slot_at_lock(rx->slot_ctx, iv, &s)) aesfh_voice_rx_set_tx_slot(rx, s);
#else
    (void)rx; (void)iv;
#endif
}

/* The held entries are the LAST held_n of the output queue; this is the queue index of the i-th of them. */
static uint8_t v3_held_at(const aesfh_voice_rx *rx, uint8_t i)
{
    return (uint8_t)((rx->oq_head + rx->oq_n - rx->held_n + i) % AESFH_V3_OQ_N);
}

/* The PI search ended without a phase: the held head is released MUTED, in order. */
static void v3_release_held_muted(aesfh_voice_rx *rx)
{
    for (uint8_t i = 0; i < rx->held_n; i++) rx->oq_st[v3_held_at(rx, i)] = 0;
    rx->held_dropped += rx->held_n;
    rx->sf_muted     += rx->held_n;
    rx->held_n = 0;
}

/* The talker (voice_session.h aesfh_voice_rx_set_sender). */
int aesfh_voice_rx_set_sender(aesfh_voice_rx *rx, uint32_t sender_id)
{
    if (sender_id == 0u || sender_id > 0xFFFFFFu) return -1;
    if (sender_id == rx->sender) return 0;
    const int changed = rx->sender != 0u;
    if (changed) {
#ifdef AESFH_V3_FAULT_TALKER_KEPT        /* fault injection (R-C3): another talker is ignored, the first one is kept */
        return 1;
#endif
        rx->talker_changes++;
#ifndef AESFH_V3_FAULT_TALKER_KEEPS_KEY  /* fault injection (R-C3): the previous talker's cached key stays in use */
        rx->v3_have_key = 0;
#endif
        v3_release_held_muted(rx);       /* held before its phase was known: whose it was cannot be told */
#ifndef AESFH_V3_FAULT_TALKER_NO_VOID    /* fault injection (R-C3): what the previous talker's key decrypted still plays */
        for (uint8_t k = 0; k < rx->oq_n; k++) {
            uint8_t *st = &rx->oq_st[(rx->oq_head + k) % AESFH_V3_OQ_N];
            if (*st == 1u || *st == (uint8_t)AESFH_RX_CONCEAL) { *st = 0; rx->talker_voided++; rx->sf_muted++; }
        }
#endif
    }
    rx->sender = sender_id;
    /* everything placed while the talker was unknown is decrypted now, in place, in order */
    for (uint8_t k = 0; k < rx->oq_n; k++) {
        const uint8_t at = (uint8_t)((rx->oq_head + k) % AESFH_V3_OQ_N);
        const uint8_t st = rx->oq_st[at];
        if (!(st & AESFH_OQ_KEYWAIT)) continue;
#ifndef AESFH_V3_FAULT_TALKER_LATE_MUTED /* fault injection (R-C3): what waited for the talker is released muted */
        if (v3_rekey(rx, rx->oq_iv[at])) {
            crypt49(&rx->ses, st & AESFH_OQ_KW_SUB, rx->oq[at]);
            rx->oq_st[at] = (st & AESFH_OQ_KW_CONCEAL) ? (uint8_t)AESFH_RX_CONCEAL : 1u;
            rx->matched++; rx->talker_held++;
            if (st & AESFH_OQ_KW_HEAD) rx->held_recovered++;
            continue;
        }
#endif
        rx->oq_st[at] = 0; rx->talker_lost++; rx->sf_muted++;
    }
    return changed;
}

/* The call head is still unlocked: HOLD this sub-frame (or mute it). Holding covers the PI search AND the blind 2-of-2
 * acquire of a call whose PI was lost — but only the HEAD (before the call's first lock: have_session). A mid-call
 * re-acquire is not held: that would push the rest of a running over later. The hold SLIDES: once AESFH_V3_HOLD_MAX
 * are held, the OLDEST goes out muted (in order) and this one is held, so the added latency never exceeds
 * AESFH_V3_HOLD_MAX sub-frames (~0.36 s = 18 x 20 ms). */
static aesfh_rx_state v3_unlocked(aesfh_voice_rx *rx)
{
#if defined(AESFH_V3_HOLD_PI_ONLY)   /* fault injection (R-C3): hold during the PI search only */
    if (rx->hold_head && !rx->have_session && rx->v3_pi_pending) {
#elif defined(AESFH_V3_HOLD_ANYTIME) /* fault injection (R-C3): a mid-call re-acquire is held too */
    if (rx->hold_head) {
#else
    if (rx->hold_head && !rx->have_session) {
#endif
        if (rx->held_n >= AESFH_V3_HOLD_MAX) {          /* full: the oldest held goes out muted, in order */
            rx->oq_st[v3_held_at(rx, 0)] = 0;
            rx->held_n--;
#ifndef AESFH_V3_HOLD_SLIDE_KEEPS_BASE   /* fault injection (R-C3): the slide loses its base */
            rx->held_base++;
#endif
            rx->held_dropped++; rx->sf_muted++;
        }
        /* the head hold never restarts, so the held run always starts at the call's first sub-frame; the live risk is
         * the slide losing its base (AESFH_V3_HOLD_SLIDE_KEEPS_BASE above) */
        if (!rx->held_n) rx->held_base = (uint16_t)(rx->sf_total - 1u);   /* this sub-frame's call-relative index */
        rx->hold_req = 1;                               /* feed() queues THIS sub-frame as pending */
        rx->held_n++;
        return AESFH_RX_HELD;
    }
    rx->sf_muted++;
    return AESFH_RX_ACQUIRING;
}

/* The blind 2-of-2 locked on candidate (civ, cat): that window completed sub 17 of superframe IV civ at
 * call index cat-1, so call index h sits rel = h - (cat-1-17) sub-frames into that superframe's stream — superframe
 * civ advanced rel/18 times, sub rel%18. Every held sub-frame at or after the candidate's superframe is placed and
 * decrypted (or waits for the talker); one before it (rel < 0) cannot be (the IV does not run backwards) and is released
 * muted. */
static void v3_place_held_blind(aesfh_voice_rx *rx, uint32_t civ, uint32_t cat)
{
    int32_t start = (int32_t)cat - 1 - (int32_t)(AESFH_SUBFRAMES - 1u);
    for (uint8_t i = 0; i < rx->held_n; i++) {
        const uint8_t at = v3_held_at(rx, i);
        int32_t rel = (int32_t)rx->held_base + (int32_t)i - start;
#ifdef AESFH_V3_BLIND_PLACE_SKEW   /* fault injection (R-C3): held head placed one sub-frame off */
        rel++;
#endif
        if (rel < 0) { rx->oq_st[at] = 0; rx->held_dropped++; rx->sf_muted++; continue; }
        uint32_t iv = civ;
        for (int32_t z = 0; z < rel / (int32_t)AESFH_SUBFRAMES; z++) iv = aesfh_iv_advance(iv);
        v3_place(rx, at, iv, (uint8_t)(rel % (int32_t)AESFH_SUBFRAMES));
    }
    rx->held_n = 0;
}

/* The at-risk check (see conceal_on in voice_session.h). Locked path only, BEFORE the crypt, on the received
 * nibble: the MI nibble rides byte AESFH_MI_BYTE in the clear, so it is the air's own evidence for this frame. */
/* THE NIBBLE GUARD — see aesfh_voice_rx.nib_guard_on. Called for every LOCKED sub-frame before it is decrypted, with
 * the nibble it arrived with; 1 = mute it. The trip state is kept with the guard switched off too, so an A/B reads what
 * it WOULD have muted (v3_nib_flagged) on the arm that plays it. */
static void v3_nib_reset(aesfh_voice_rx *rx) { rx->v3_nib_run = rx->v3_nib_agree = 0; rx->v3_nib_mute = 0; }
/* Is this burst position's nibble trusted? Within AESFH_V3_NIB_TRUST_MARGIN of the best position's learned miss rate
 * (the best is trusted by construction). Fault injections (R-C3): TRUST_ALL = the all-slot guard (burst FH's hop damage
 * trips it again), TRUST_NONE = every position neutral (a wrong stream is never caught) — each must fail
 * test_burst_fh's guard test. */
static int v3_nib_trusted(const aesfh_voice_rx *rx, unsigned pos)
{
#if defined(AESFH_V3_NIB_TRUST_ALL)
    (void)rx; (void)pos; return 1;
#elif defined(AESFH_V3_NIB_TRUST_NONE)
    (void)rx; (void)pos; return 0;
#else
    uint16_t best = rx->v3_nib_rate[0];
    for (unsigned i = 1; i < AESFH_BFH_SUBS_PER_BURST; i++) if (rx->v3_nib_rate[i] < best) best = rx->v3_nib_rate[i];
    return rx->v3_nib_rate[pos] <= (uint32_t)best + AESFH_V3_NIB_TRUST_MARGIN;
#endif
}

static int v3_nib_guard(aesfh_voice_rx *rx, uint8_t recv_nib)
{
    if (!rx->v3_enc_ok || rx->v3_enc_iv != rx->v3_iv) {
        aesfh_iv_encode(rx->v3_iv, rx->v3_enc_nib); rx->v3_enc_iv = rx->v3_iv; rx->v3_enc_ok = 1;
    }
    const int miss = recv_nib != (rx->v3_enc_nib[rx->v3_sub] & AESFH_MI_MASK);
    const unsigned pos = rx->v3_sub % AESFH_BFH_SUBS_PER_BURST;
    const int trusted = v3_nib_trusted(rx, pos);          /* judged on what was learned BEFORE this nibble */
    uint16_t *rate = &rx->v3_nib_rate[pos];
    *rate = (uint16_t)(*rate - (*rate >> AESFH_V3_NIB_EWMA_SHIFT) + (miss ? (4096u >> AESFH_V3_NIB_EWMA_SHIFT) : 0u));
    if (miss) rx->v3_nib_miss++;
    if (!trusted) {
        rx->v3_nib_untrusted++;                          /* neutral: neither a miss nor an agreement */
    } else if (miss) {
        rx->v3_nib_agree = 0;
        if (rx->v3_nib_run < 255u) rx->v3_nib_run++;
        if (rx->v3_nib_run > rx->v3_nib_run_max) rx->v3_nib_run_max = rx->v3_nib_run;
        if (rx->v3_nib_run >= AESFH_V3_NIB_MUTE && !rx->v3_nib_mute) { rx->v3_nib_mute = 1; rx->v3_nib_trips++; }
    } else {
        rx->v3_nib_run = 0;
        if (rx->v3_nib_mute && ++rx->v3_nib_agree >= AESFH_V3_NIB_CLEAR) { rx->v3_nib_mute = 0; rx->v3_nib_agree = 0; }
    }
    if (!rx->v3_nib_mute) return 0;
    rx->v3_nib_flagged++;
#ifndef AESFH_V3_FAULT_NIB_NOGUARD                     /* fault injection (R-C3): a guard that mutes nothing */
    if (rx->nib_guard_on) { rx->v3_nib_muted++; return 1; }
#endif
    return 0;
}

/* A QUEUE, NOT ONE SLOT: see aesfh_voice_rx_atrisk. At each burst's first sub-frame: take this burst's arm if
 * it is waiting, keep the arms still ahead, drop any whose burst is already past (it never arrived). */
static void v3_conceal_check(aesfh_voice_rx *rx, uint8_t recv_nib)
{
    if (!rx->conceal_n || (rx->v3_sub % AESFH_BFH_SUBS_PER_BURST) != 0u) return;
    uint32_t b = aesfh_bfh_burst(rx->v3_iv, rx->v3_sub);
    unsigned n = 0; int mine = 0;
    for (unsigned i = 0; i < rx->conceal_n; i++) {
        const uint32_t q = rx->conceal_q[i];
        if (q == b) { mine = 1; continue; }
        if ((int32_t)(b - q) > 0) continue;              /* its burst never arrived: drop the arm */
        rx->conceal_q[n++] = q;
    }
    rx->conceal_n = (uint8_t)n;
    if (!mine) return;
    if (!rx->v3_enc_ok || rx->v3_enc_iv != rx->v3_iv) {
        aesfh_iv_encode(rx->v3_iv, rx->v3_enc_nib); rx->v3_enc_iv = rx->v3_iv; rx->v3_enc_ok = 1;
    }
    rx->conceal_checked++;
#ifndef AESFH_CONCEAL_NOCHECK                          /* fault injection (R-C3): conceal without looking */
    if (recv_nib == (rx->v3_enc_nib[rx->v3_sub] & AESFH_MI_MASK)) return;
#else
    (void)recv_nib;
#endif
    rx->conceal_hits++;
    if (rx->conceal_on) rx->conceal_req = 1;
}

int aesfh_voice_rx_next_burst(const aesfh_voice_rx *rx, uint32_t *burst)
{
    if (!rx->v3_locked) return 0;
    *burst = aesfh_bfh_burst(rx->v3_iv, rx->v3_sub);
    return 1;
}

int aesfh_voice_rx_skip(aesfh_voice_rx *rx, uint32_t nsub)
{
    if (!rx->v3_locked || !nsub) return 0;
#ifndef AESFH_SKIP_NOOP                                  /* fault injection (R-C3): a skip that does nothing */
    uint32_t pos = (uint32_t)rx->v3_sub + nsub;
    for (uint32_t k = pos / AESFH_SUBFRAMES; k; k--) rx->v3_iv = aesfh_iv_advance(rx->v3_iv);
    rx->v3_sub = (uint8_t)(pos % AESFH_SUBFRAMES);
#endif
    return 1;
}

void aesfh_voice_rx_atrisk(aesfh_voice_rx *rx, uint32_t burst)
{
    for (unsigned i = 0; i < rx->conceal_n; i++) if (rx->conceal_q[i] == burst) return;   /* already waiting */
#ifndef AESFH_CONCEAL_ONE_SLOT                     /* fault injection (R-C3): a single arm slot */
    if (rx->conceal_n >= AESFH_CONCEAL_Q) {        /* full: the oldest goes (it is the likeliest never to arrive) */
        for (unsigned i = 1; i < AESFH_CONCEAL_Q; i++) rx->conceal_q[i - 1] = rx->conceal_q[i];
        rx->conceal_n--;
    }
    rx->conceal_q[rx->conceal_n++] = burst;
#else
    rx->conceal_q[0] = burst; rx->conceal_n = 1;
#endif
}

static aesfh_rx_state v3_rx_subframe(aesfh_voice_rx *rx, uint8_t sf[AESFH_SUBFRAME_BYTES])
{
    const uint8_t recv_nib = (uint8_t)(sf[AESFH_MI_BYTE] & AESFH_MI_MASK);   /* before anything rewrites sf */
    /* push this sub-frame's MI nibble into the rolling window. */
    rx->hist[rx->hpos] = (uint8_t)(sf[AESFH_MI_BYTE] & AESFH_MI_MASK);
    rx->hpos = (uint8_t)((rx->hpos + 1) % AESFH_HIST_N);
    if (rx->filled < AESFH_HIST_N) rx->filled++;
    rx->sf_total++;

    uint8_t  nib[AESFH_MI_NIBBLES];
    uint32_t cand; int errs;

    /* PI ANCHOR — KNOWN-IV PHASE SEARCH. With IV_0 from the PI, the 36 MI nibbles of superframes 0 and 1 are known
     * (aesfh_iv_encode). The phase is NOT assumed: the SCT may not deliver the call's first voice burst (sub 0-2), and
     * an anchor that takes "the next sub-frame is sub 0" locks the RIGHT IV at the WRONG phase, which nothing corrects
     * (the boundary confirm and the re-acquire only act when the IV differs; measured kp 2-66 % vs 95 % blind). So
     * match the NEWEST AESFH_V3_PI_MATCH_N nibbles against the expected stream and lock only at a UNIQUE offset;
     * nothing is emitted before that. A wrong or degenerate IV_0 (e.g. 0: several offsets match) never finds a unique
     * offset and the search gives up, leaving the blind 2-of-2 acquire as it was. */
    /* The blind acquire locked first (a wrong/degenerate IV_0 never matches; the search window now outlasts the
     * blind head): the anchor never found its phase — close it and count it, so pending is never stale. */
    if (rx->v3_pi_pending && rx->v3_locked) { rx->v3_pi_pending = 0; rx->v3_pi_gaveup++; v3_release_held_muted(rx); }
    if (rx->v3_pi_pending && !rx->v3_locked) {
        /* WHERE THE NEWEST NIBBLES SIT, NOT WHERE DELIVERY STARTED. Do not assume "fed sub-frame #0 is sub 0..17":
         * with a request-paced TX relay (stock's rule) sub 0 arrives after three non-voice head records (o = -3), no
         * such offset matches, and every over falls back to the blind acquire (test_v3_pianchor fixture 2: kp 78.9 %).
         * So match the newest m nibbles against EVERY window k of the known 36-nibble stream and lock at a unique k;
         * the search runs two superframes of stream plus a superframe of head slack. */
        uint32_t n = rx->sf_total;                               /* sub-frames fed since the anchor armed */
        if (n > 3u * AESFH_SUBFRAMES) {
            rx->v3_pi_pending = 0; rx->v3_pi_gaveup++;          /* no unique match: blind acquire continues */
            /* the held head stays held: the blind acquire that continues can still place it */
        } else if (n >= AESFH_V3_PI_MATCH_N) {
            uint8_t exp[2 * AESFH_MI_NIBBLES];
            aesfh_iv_encode(rx->v3_pi_iv, exp);
            aesfh_iv_encode(aesfh_iv_advance(rx->v3_pi_iv), exp + AESFH_MI_NIBBLES);
            /* A PARTIAL ALIGNMENT IS A RIVAL. IV_0 and IV_0+1 share their leading nibbles, so a window of one head
             * nibble + the real start of superframe 0 can match the END of sf0 + the start of sf1 EXACTLY when that
             * nibble happens to equal it — a unique full-window match 17 sub-frames off (1 in 16 overs; fixture 3).
             * The true alignment hangs off the start of the stream (k < 0), so alignments overlapping the stream by
             * >= AESFH_V3_PI_MIN_OVERLAP nibbles at either end also count as hits, and the anchor locks only on a
             * unique FULL-window hit; an ambiguous frame waits for the next. */
            int32_t m = (int32_t)AESFH_V3_PI_MATCH_N;             /* newest m received nibbles */
            int32_t L = 2 * AESFH_MI_NIBBLES, ov = (int32_t)AESFH_V3_PI_MIN_OVERLAP;
#ifdef AESFH_V3_PI_NO_RIVAL
            ov = m;                                               /* fault injection (R-C3): full windows only */
#endif
            int hits = 0; int32_t at = 0;
            for (int32_t k = ov - m; k <= L - ov; k++) {          /* k = exp[] index of the oldest of them */
#ifndef AESFH_V3_PI_NO_FEASIBLE   /* fault injection (R-C3): every alignment a candidate */
                /* the newest's index k+m-1 cannot be past what n fed sub-frames reach (voice_session.h) */
                if (k + m - 1 > (int32_t)n - 1 + (int32_t)AESFH_V3_PI_LOST_SLACK) continue;
#endif
                int ok = 1;
                for (int32_t j = 0; j < m && ok; j++) {
                    if (k + j < 0 || k + j >= L) continue;        /* off the known stream: no evidence either way */
                    uint8_t r = rx->hist[(rx->hpos + AESFH_HIST_N - (uint32_t)m + (uint32_t)j) % AESFH_HIST_N];
                    if (r != exp[k + j]) ok = 0;
                }
                if (ok) { hits++; at = k; }
            }
            if (hits == 1 && at >= 0 && at + m <= L) {
                uint32_t pos = (uint32_t)(at + m - 1);             /* this sub-frame's index in exp[] */
                rx->v3_pi_pending = 0;
                rx->v3_iv     = pos < AESFH_SUBFRAMES ? rx->v3_pi_iv : aesfh_iv_advance(rx->v3_pi_iv);
                rx->v3_sub    = (uint8_t)(pos % AESFH_SUBFRAMES);
                rx->v3_locked = 1;
                rx->v3_cand_n = rx->v3_cand_head = 0;
                rx->v3_pend_valid = rx->v3_disagree = 0;
                rx->have_session = 1;
                rx->pi_anchors++;
                v3_nib_reset(rx);                                    /* on the air's stream by construction */
                /* diag: the sub (mod 18) fed sub-frame #0 had — 3 = the SCT dropped sub 0-2, 15 = three head
                 * records preceded sub 0 */
                rx->v3_pi_phase = (uint8_t)(((int32_t)pos - (int32_t)(n - 1u) + 2 * AESFH_SUBFRAMES) % AESFH_SUBFRAMES);
                if (rx->dbg_first_sync == 0xFFFFu) rx->dbg_first_sync = (uint16_t)rx->sf_total;
                /* THE HELD HEAD IS NOW PLACEABLE. held[i] was fed as sub-frame i of this call (all sub-frames
                 * before the lock were held), so it sits (n-1-i) sub-frames before THIS one: stream index pos-(n-1-i).
                 * Inside the known IV_0/IV_0+1 stream it decrypts exactly like a locked sub-frame; before it (<0) it
                 * is one of the SCT's non-voice head records and is released muted. */
#ifndef AESFH_V3_NO_HOLD_DECRYPT   /* fault injection (R-C3): the held head is released MUTED */
                for (uint8_t i = 0; i < rx->held_n; i++) {
                    const uint8_t at = v3_held_at(rx, i);
                    int32_t pi = (int32_t)pos - ((int32_t)(n - 1u) - ((int32_t)rx->held_base + (int32_t)i));
                    if (pi >= 0)
                        v3_place(rx, at, pi < (int32_t)AESFH_SUBFRAMES ? rx->v3_pi_iv : aesfh_iv_advance(rx->v3_pi_iv),
                                 (uint8_t)(pi % (int32_t)AESFH_SUBFRAMES));
                    else { rx->oq_st[at] = 0; rx->held_dropped++; rx->sf_muted++; }
                }
                rx->held_n = 0;
#else
                v3_release_held_muted(rx);
#endif
            }
        }
    }

    if (!rx->v3_locked) {
        /* ---- cold acquire: two advance-consistent clean windows anywhere in the span ---- */
        if (rx->filled < AESFH_MI_NIBBLES) return v3_unlocked(rx);
        window(rx, nib);
        if (aesfh_iv_decode(nib, &cand, &errs) != 0) return v3_unlocked(rx);
        /* Advance-consistency, GAP-TOLERANT, MULTI-CANDIDATE: a real superframe boundary and this clean window
         * sit an integer number `g` of superframes apart (span a multiple of 18 — a non-boundary Golay false
         * positive fails this outright). Accept iff this IV is the `g`-fold advance of SOME retained clean window,
         * which a false positive's ~random value cannot fake (~2^-32). Test against EVERY retained window, not
         * just the last (see the v3_cand ring comment in voice_session.h). */
        int accept = 0, hit = 0;
        for (int c = 0; c < rx->v3_cand_n && !accept; c++) {
            uint32_t span = (uint32_t)(rx->sf_total - rx->v3_cand_at[c]);
            if (span && (span % AESFH_SUBFRAMES) == 0) {
                uint32_t g = span / AESFH_SUBFRAMES;
                if (g <= AESFH_ACQ_SPAN) {
                    uint32_t exp = rx->v3_cand_iv[c];
                    for (uint32_t z = 0; z < g; z++) exp = aesfh_iv_advance(exp);
                    accept = (cand == exp);
                    if (accept) hit = c;
                }
            }
        }
        /* ...or this ONE clean window is the IV the caller predicts (iv_expect, #189): a faded burst-FH call re-entered
         * late in a rendezvous visit has room for one complete window, not two. The caller names a few IVs (the firmware:
         * three, +-1 superframe), a ~2^-30 gate beside the advance test's ~2^-32; a wrong prediction never matches and the
         * 2-of-2 decides. The
         * window is placed exactly as the ring would record it (at this sf_total), so the held head lands the same. */
        int expected = 0;
#ifndef AESFH_V3_FAULT_EXPECT_IGNORED   /* fault injection (R-C3): the prediction is never consulted */
        if (!accept && rx->iv_expect && rx->iv_expect(cand)) accept = expected = 1;
#endif
#ifdef AESFH_V3_FAULT_EXPECT_TRUSTS_ANY /* fault injection (R-C3): any clean window locks once a prediction is installed */
        if (!accept && rx->iv_expect) accept = expected = 1;
#endif
#ifdef AESFH_V3_NO2OF2
        accept = 1;   /* fault injection (R-C3): lock on the FIRST clean window (no advance-consistency) ->
                       * random/Golay-false windows false-lock -> the noise + control KATs fail. */
#endif
        if (accept) {
            /* 2-of-2: this clean window is the deterministic advance of the last accepted -> LOCK. This
             * sub-frame is the just-completed superframe's LAST (sub 17); emit it, then set up sub 0 of
             * the NEXT superframe (IV advanced). A ~1/16-per-window Golay false positive cannot fake the
             * advance of a specific prior value (test_iv_advance: 0/40000), so this is the real gate. */
            v3_slot_at_lock(rx, aesfh_iv_advance(cand));        /* the sender's slot BEFORE the head is decrypted */
#ifndef AESFH_V3_NO_BLIND_HOLD_DECRYPT   /* fault injection (R-C3): blind lock mutes the held head */
            if (rx->held_n) {
                if (expected) v3_place_held_blind(rx, cand, rx->sf_total);   /* this window, as the ring records one */
                else          v3_place_held_blind(rx, rx->v3_cand_iv[hit], rx->v3_cand_at[hit]);
            }
#else
            (void)hit; (void)expected; (void)v3_place_held_blind; v3_release_held_muted(rx);
#endif
            rx->v3_iv  = cand;
            const aesfh_rx_state got = v3_crypt_fed(rx, cand, AESFH_SUBFRAMES - 1u, sf);   /* sub 17 of the completed superframe */
            rx->v3_locked = 1;
            rx->v3_cand_n = rx->v3_cand_head = 0;
            rx->v3_pend_valid = rx->v3_disagree = 0;
            rx->have_session = 1;                               /* keep the shared "session known" flag coherent */
            rx->v3_locks++;
            v3_nib_reset(rx);                                   /* back on the air's stream */
            if (rx->dbg_first_sync == 0xFFFFu) rx->dbg_first_sync = (uint16_t)rx->sf_total;
            rx->v3_iv  = aesfh_iv_advance(cand);               /* next feed = sub 0 of the next superframe */
            rx->v3_sub = 0;
            return got;
        }
        /* record this clean window in the candidate ring (circular, saturating). A false positive is
         * recorded harmlessly — its own advance never continues, and it can never advance-match a real
         * window (~2^-32) — while the true earlier window is retained until its pair arrives one (or up to
         * AESFH_ACQ_SPAN) superframes later, even when false positives land in between. */
#ifdef AESFH_V3_SINGLECAND
        rx->v3_cand_n = rx->v3_cand_head = 0;   /* fault injection (R-C3): ONE slot -> false-positive
                                                 * clobbering returns and the real fixture never locks. */
#endif
        rx->v3_cand_iv[rx->v3_cand_head] = cand;
        rx->v3_cand_at[rx->v3_cand_head] = rx->sf_total;
        rx->v3_cand_head = (uint8_t)((rx->v3_cand_head + 1) % AESFH_V3_CANDS);
        if (rx->v3_cand_n < AESFH_V3_CANDS) rx->v3_cand_n++;
        return v3_unlocked(rx);
    }

    /* ---- locked: decrypt on the in-flight IV; free-wheel + confirm at the superframe boundary ---- */

    /* PARALLEL RE-ACQUIRE. The boundary confirm below only inspects the window at OUR superframe phase, so two real
     * cases look UNDECODABLE there and would be free-wheeled on the WRONG keystream: (a) a NEW over (fresh IV_0, its
     * own phase), and (b) a mid-over slip, when unseen sub-frame drops make the +1-per-18-DELIVERED advance outrun the
     * air's +1-per-18-TRANSMITTED. The boundary desync-detect never fires for either (it needs a DECODABLE window that
     * merely disagrees). So at EVERY locked sub-frame also test the trailing window at ITS OWN phase: a clean window
     * that is the g-fold advance (g<=ACQ_SPAN) of a recent clean window is a real boundary (~2^-32 by chance); if its
     * IV DISAGREES with v3_iv the air is on a different IV stream -> re-lock onto it. Reuses the idle cold-acquire
     * candidate ring (R-S5). Host-measured: fires ~2 superframes into a new over and on a 3-superframe drift, and
     * stays silent when aligned or in pure noise. */
#ifndef AESFH_V3_NO_REACQ   /* fault injection (R-C3): no parallel re-acquire */
    if (rx->filled >= AESFH_MI_NIBBLES) {
        window(rx, nib);
        if (aesfh_iv_decode(nib, &cand, &errs) == 0) {
            int reacq = 0;
            for (int c = 0; c < rx->v3_cand_n && !reacq; c++) {
                uint32_t span = (uint32_t)(rx->sf_total - rx->v3_cand_at[c]);
                if (span && (span % AESFH_SUBFRAMES) == 0) {
                    uint32_t g = span / AESFH_SUBFRAMES;
                    if (g <= AESFH_ACQ_SPAN) {
                        uint32_t exp = rx->v3_cand_iv[c];
                        for (uint32_t z = 0; z < g; z++) exp = aesfh_iv_advance(exp);
                        if (cand == exp) reacq = 1;
                    }
                }
            }
            /* ...OR on the SAME IV at the wrong position. A clean, advance-confirmed window at its own phase says
             * THIS sub-frame is the air's sub 17; if we are not at our sub 17 we lag (undelivered sub-frames with no
             * skip) or lead inside one superframe. The IV test alone catches a lag of 18 or more only: a mid-over drop
             * of 1-17 sub-frames would decode 0 exact for the REST of the over, with nothing else ever firing
             * (test_v3_pianchor run_midover_lag). */
#ifndef AESFH_V3_FAULT_LAG_KEPT     /* fault injection (R-C3): a lag inside one superframe is kept */
            if (reacq && (cand != rx->v3_iv || rx->v3_sub != AESFH_SUBFRAMES - 1u)) {
#else
            if (reacq && cand != rx->v3_iv) {
#endif
                /* the air's superframe IV is `cand`; THIS sub-frame is its last (sub 17). Decrypt it
                 * correctly on the new IV, then set up sub 0 of the next superframe and clear the ring. */
                rx->v3_iv = cand;
                v3_slot_at_lock(rx, aesfh_iv_advance(cand));    /* a new over = a new key-down slot, maybe */
                const aesfh_rx_state got = v3_crypt_fed(rx, cand, AESFH_SUBFRAMES - 1u, sf);
                rx->v3_iv = aesfh_iv_advance(cand);
                rx->v3_sub = 0;
                rx->v3_cand_n = rx->v3_cand_head = 0;
                rx->v3_pend_valid = rx->v3_disagree = 0;
                rx->v3_reacq++;
                v3_nib_reset(rx);                               /* back on the air's stream */
                rx->dbg_last_desync = (uint16_t)rx->sf_total;
                return got;
            }
            /* record this clean window for the pairing above (ring is idle while locked) */
            rx->v3_cand_iv[rx->v3_cand_head] = cand;
            rx->v3_cand_at[rx->v3_cand_head] = rx->sf_total;
            rx->v3_cand_head = (uint8_t)((rx->v3_cand_head + 1) % AESFH_V3_CANDS);
            if (rx->v3_cand_n < AESFH_V3_CANDS) rx->v3_cand_n++;
        }
    }
#endif

    const int nib_mute = v3_nib_guard(rx, recv_nib);  /* is the air still on our IV stream? (before the sub advances) */
    v3_conceal_check(rx, recv_nib);                   /* the burst-FH at-risk sub-frame */
    /* decrypted, but not on the air's stream: mute. No talker yet: wait for it (unless the guard mutes it anyway). */
    aesfh_rx_state got;
    if (v3_rekey(rx, rx->v3_iv)) {
        crypt49(&rx->ses, rx->v3_sub, sf);
        rx->matched++;
        got = nib_mute ? AESFH_RX_ACQUIRING : AESFH_RX_OK;
    } else got = nib_mute ? AESFH_RX_ACQUIRING : v3_keywait(rx, rx->v3_iv, rx->v3_sub);

    if (++rx->v3_sub >= AESFH_SUBFRAMES) {
        /* superframe complete: the trailing window carried THIS superframe's IV (== v3_iv if aligned). */
        window(rx, nib);
        if (aesfh_iv_decode(nib, &cand, &errs) == 0) {
            if (cand == rx->v3_iv) {
                rx->v3_disagree = 0; rx->v3_pend_valid = 0;            /* the air agrees */
            } else if (rx->v3_pend_valid && cand == aesfh_iv_advance(rx->v3_pend_iv)) {
                rx->v3_iv = cand;                                      /* 2-of-2 on the OTHER stream: a real slip/re-key -> adopt */
                v3_slot_at_lock(rx, aesfh_iv_advance(cand));           /* before the next superframe re-keys */
                rx->v3_pend_valid = rx->v3_disagree = 0;
                rx->v3_resyncs++;
                v3_nib_reset(rx);
            } else {
                rx->v3_pend_iv = cand; rx->v3_pend_valid = 1;         /* a lone disagreeing window: hold, don't obey on sight */
                if (++rx->v3_disagree >= AESFH_V3_DESYNC_FAILS) {
                    rx->v3_locked = 0;                                /* sustained decodable disagreement = wrong phase -> re-acquire */
                    rx->v3_cand_n = rx->v3_cand_head = 0;
                    rx->v3_pend_valid = rx->v3_disagree = 0;
                    rx->v3_desyncs++;
                    rx->dbg_last_desync = (uint16_t)rx->sf_total;
                }
            }
        } else {
            rx->v3_freewheels++;                                      /* undecodable: no information -> free-wheel */
        }
        if (rx->v3_locked) {
            rx->v3_iv  = aesfh_iv_advance(rx->v3_iv);                 /* deterministic advance carries the keystream through noise */
            rx->v3_sub = 0;
        }
    }
    return got;
}


aesfh_rx_state aesfh_voice_rx_subframe(aesfh_voice_rx *rx, uint8_t sf[AESFH_SUBFRAME_BYTES])
{
    return v3_rx_subframe(rx, sf);
}

/* ---- frame-level convenience ------------------------------------------- */

void aesfh_voice_tx_frame(aesfh_voice_tx *tx, uint8_t *buf, int len)
{
    int n = len / AESFH_SUBFRAME_BYTES;
    for (int f = 0; f < n; f++)
        aesfh_voice_tx_subframe(tx, buf + f * AESFH_SUBFRAME_BYTES);
}

/* ordered output queue. Returns the entry's index. */
static uint8_t oq_push(aesfh_voice_rx *rx, const uint8_t sf[AESFH_SUBFRAME_BYTES], uint8_t st)
{
    if (rx->oq_n >= AESFH_V3_OQ_N) {                       /* full: drop the OLDEST (sized so it is never reached) */
        rx->oq_head = (uint8_t)((rx->oq_head + 1u) % AESFH_V3_OQ_N); rx->oq_n--; rx->oq_overflow++;
    }
    uint8_t at = (uint8_t)((rx->oq_head + rx->oq_n) % AESFH_V3_OQ_N);
    memcpy(rx->oq[at], sf, AESFH_SUBFRAME_BYTES);
    rx->oq_st[at] = st;
    rx->oq_n++;
    return at;
}

int aesfh_voice_rx_feed(aesfh_voice_rx *rx, const uint8_t *buf, int len)
{
    int n = len / AESFH_SUBFRAME_BYTES, q = 0;
    for (int f = 0; f < n; f++) {
        uint8_t sf[AESFH_SUBFRAME_BYTES];
        memcpy(sf, buf + f * AESFH_SUBFRAME_BYTES, AESFH_SUBFRAME_BYTES);
        aesfh_rx_state st = aesfh_voice_rx_subframe(rx, sf);
        if (rx->hold_req) { rx->hold_req = 0; (void)oq_push(rx, sf, 2); continue; }   /* held: pending, decrypted later */
        if (rx->key_req) {                                 /* placed, waiting for the talker: decrypted at set_sender */
            uint8_t ks = rx->key_st;
            if (rx->conceal_req) { rx->conceal_req = 0; ks |= AESFH_OQ_KW_CONCEAL; }
            rx->key_req = 0;
            rx->oq_iv[oq_push(rx, sf, ks)] = rx->key_iv;
            v3_keywait_bound(rx);
            continue;
        }
        if (rx->conceal_req) { rx->conceal_req = 0; if (st == AESFH_RX_OK) { (void)oq_push(rx, sf, AESFH_RX_CONCEAL); q++; v3_keywait_bound(rx); continue; } }
        (void)oq_push(rx, sf, (uint8_t)(st == AESFH_RX_OK)); q++;
        v3_keywait_bound(rx);
    }
    return q;
}

/* pending: held for its phase (2), or waiting for the talker */
static int oq_pending(uint8_t st) { return st == 2u || (st & AESFH_OQ_KEYWAIT); }

int aesfh_voice_rx_pop(aesfh_voice_rx *rx, uint8_t out[AESFH_SUBFRAME_BYTES])
{
    if (!rx->oq_n || oq_pending(rx->oq_st[rx->oq_head])) return -1;   /* empty, or the head is still pending */
    memcpy(out, rx->oq[rx->oq_head], AESFH_SUBFRAME_BYTES);
    int ok = rx->oq_st[rx->oq_head];
    rx->oq_head = (uint8_t)((rx->oq_head + 1u) % AESFH_V3_OQ_N);
    rx->oq_n--;
    return ok;
}

void aesfh_voice_rx_drop_queue(aesfh_voice_rx *rx)
{
    v3_release_held_muted(rx);
    for (uint8_t k = 0; k < rx->oq_n; k++) {               /* the call ended before its talker was named */
        uint8_t *st = &rx->oq_st[(rx->oq_head + k) % AESFH_V3_OQ_N];
        if (*st & AESFH_OQ_KEYWAIT) { *st = 0; rx->talker_lost++; rx->sf_muted++; }
    }
    rx->key_req = 0;
#ifndef AESFH_V3_FAULT_DROP_KEEPS_QUEUE           /* fault injection (R-C3): the queue survives the call */
    rx->oq_head = 0; rx->oq_n = 0;
#endif
    rx->hold_req = 0;
}

/* sub-frames ready to pop (a held head blocks everything after it — order is the contract).
 * COUNTED FROM THE QUEUE, not derived from held_n: `oq_n - held_n` is only right while held_n equals the number of
 * state-2 entries. The firmware pops `while(queued >= want)` and pop() returns -1 WITHOUT consuming on a held head, so
 * any drift between the two would spin the RX service forever with g_bus held. Counting the contiguous ready run from
 * the head makes "queued >= want => every pop succeeds" true by construction. <= AESFH_V3_OQ_N steps. */
int aesfh_voice_rx_queued(const aesfh_voice_rx *rx)
{
#ifdef AESFH_V3_QUEUED_FROM_HELDN                 /* fault injection (R-C3): the derived count */
    return rx->oq_n - rx->held_n;
#else
    int n = 0;
    while (n < rx->oq_n && !oq_pending(rx->oq_st[(rx->oq_head + n) % AESFH_V3_OQ_N])) n++;
    return n;
#endif
}

int aesfh_voice_rx_frame(aesfh_voice_rx *rx, uint8_t *buf, int len)
{
    int n = len / AESFH_SUBFRAME_BYTES, ok = 0;
    uint8_t h = rx->hold_head; rx->hold_head = 0;   /* the in-place path has no queue: it never holds */
    for (int f = 0; f < n; f++)
        if (aesfh_voice_rx_subframe(rx, buf + f * AESFH_SUBFRAME_BYTES) == AESFH_RX_OK)
            ok++;
    rx->hold_head = h;
    return ok;
}

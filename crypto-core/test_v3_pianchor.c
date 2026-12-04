/* test_v3_pianchor — the v3 PI anchor on three captured call heads (v3_pianchor_fixture*.h).
 *
 * WHY CAPTURED HEADS: a modelled channel cannot see the head the receiving SCT actually delivers, so each fixture replays
 * a real capture's delivery — its MI nibbles, non-voice head records, lost sub-frames and bit errors — re-encrypted under
 * the published test seed by tools/gen_v3_fixtures.c. Three overs, three heads:
 *   1. the RX SCT does not deliver the call's first voice burst, so the first fed sub-frame is sub 3; a "next
 *      sub-frame is sub 0" anchor locks the right IV at the wrong phase (measured kp 2-66 % vs 95 % blind). The
 *      known-IV phase search must find phase 3, lock early and decrypt the txpat-5 known plaintext;
 *   2. the opposite head: with a request-paced TX relay the call's first voice burst reaches the air, so sub 0
 *      arrives AFTER three non-voice records (phase 15 = -3). A search over "first fed sub-frame is sub 0..17" can
 *      never contain it (measured kp 78.9 %, blind lock at 39) — the search may not assume where delivery started;
 *   3. fixture 2's head, but a garbage head nibble equals exp[17] and IV_0/IV_0+1 share their first five encoded
 *      nibbles, so a full-window-only search finds a UNIQUE match 17 sub-frames off (measured kp 77.8 %). The anchor
 *      must treat the partial alignment off the start of the stream as a rival and wait.
 * Each capture also runs through the HOLD path (hold_head + feed/pop): the head the anchor needed to find its phase
 * comes back decrypted, in order, to the air ceiling.
 * Fault injections (R-C3), each must fail this test: -DAESFH_V3_NO_PI_ANCHOR (head back to ~50),
 * -DAESFH_V3_NO_HOLD_DECRYPT (the head is held but released muted: the hold-kp check). */
#include <stdio.h>
#include <string.h>
#include "voice_session.h"
#include "v3_pianchor_fixture.h"
#include "v3_pianchor_fixture2.h"
#include "v3_pianchor_fixture3.h"
#include "v3_fixture_seed.h"

#define KP V3_FIXTURE_TXPAT                                 /* the known plaintext: bytes 0..4 are compared */

static int g_last_kp;                                     /* run()'s known-plaintext count, for the hold comparison */
static int run(const char *name, const unsigned char (*rec)[9], int n, uint32_t iv0, unsigned want_phase, int min_kp)
{
    aesfh_voice_rx rx; aesfh_voice_rx_start(&rx, V3_FIXTURE_SEED, 0); aesfh_voice_rx_set_sender(&rx, V3_FIXTURE_SENDER);
    aesfh_voice_rx_pi_anchor(&rx, iv0);
    int kp = 0, wrong = 0;
    for (int i = 0; i < n; i++) {
        uint8_t b[9]; memcpy(b, rec[i], 9);
        if (aesfh_voice_rx_subframe(&rx, b) == AESFH_RX_OK) { if (!memcmp(b, KP, 5)) kp++; else wrong++; }
    }
    double pct = 100.0 * kp / n;
    int fail = 0;
    if (rx.pi_anchors != 1 || rx.v3_pi_phase != want_phase) { printf("  FAIL anchor [%s]: anchors=%u phase=%u (want 1, %u)\n", name, rx.pi_anchors, rx.v3_pi_phase, want_phase); fail = 1; }
    if (rx.dbg_first_sync > 12) { printf("  FAIL head [%s]: first lock at sub-frame %u (want <= 12; blind is ~40-51)\n", name, rx.dbg_first_sync); fail = 1; }
    if (kp < min_kp) { printf("  FAIL decrypt [%s]: %d/%d = %.1f%% exact (want >= %d)\n", name, kp, n, pct, min_kp); fail = 1; }
    if (!fail) printf("  ok %s: phase %u found, lock at sub-frame %u, %d/%d (%.1f%%) known-plaintext exact, %d emitted non-exact\n",
                      name, rx.v3_pi_phase, rx.dbg_first_sync, kp, n, pct, wrong);
    g_last_kp = kp;
    return fail;
}

/* The SAME capture through the ordered hold path (hold_head + feed/pop): nothing may be lost or reordered
 * (popped == fed, queue never overflows), the held head must come back decrypted (recovered > 0), and the known-
 * plaintext count must reach `min_kp` — the air ceiling once the anchor's lock latency no longer costs frames. */
static int run_hold(const char *name, const unsigned char (*rec)[9], int n, uint32_t iv0, int nohold_kp, int min_kp)
{
    aesfh_voice_rx rx; aesfh_voice_rx_start(&rx, V3_FIXTURE_SEED, 0); aesfh_voice_rx_set_sender(&rx, V3_FIXTURE_SENDER); rx.hold_head = 1;
    aesfh_voice_rx_pi_anchor(&rx, iv0);
    int kp = 0, popped = 0, first_kp = -1;
    for (int i = 0; i < n; i += 3) {                       /* a CHAN_D frame = 3 sub-frames, as the radio feeds */
        int k = (n - i) < 3 ? (n - i) : 3;
        aesfh_voice_rx_feed(&rx, rec[i], k * 9);
        uint8_t b[9]; int ok;
        while ((ok = aesfh_voice_rx_pop(&rx, b)) >= 0) {
            if (ok && !memcmp(b, KP, 5)) { kp++; if (first_kp < 0) first_kp = popped; }
            popped++;
        }
    }
    int fail = 0;
    if (popped != n || rx.oq_overflow) { printf("  FAIL hold-order [%s]: popped %d of %d fed, overflow %u\n", name, popped, n, rx.oq_overflow); fail = 1; }
    if (!rx.held_recovered) { printf("  FAIL hold-head [%s]: nothing recovered from the held head (dropped %u)\n", name, rx.held_dropped); fail = 1; }
    if (kp < min_kp) { printf("  FAIL hold-kp [%s]: %d/%d exact (no-hold %d, want >= %d)\n", name, kp, n, nohold_kp, min_kp); fail = 1; }
    if (!fail) printf("  ok hold %s: %d/%d (%.1f%%) exact vs %d without the hold; head recovered %u, muted %u, first exact at output %d\n",
                      name, kp, n, 100.0 * kp / n, nohold_kp, rx.held_recovered, rx.held_dropped, first_kp);
    return fail;
}

/* A HEAD LONGER THAN THE HOLD. 20 garbage sub-frames before fixture 2's over: the hold fills with garbage + real
 * sub-frames and SLIDES (the oldest goes out muted), and the anchor then locks on the real stream. The held frames
 * must be PLACED by where the held run now starts (held_base) — every emitted "decrypted" sub-frame must be exact
 * (fixture 2 has no air corruption: the un-held decode emits 0 non-exact), and nothing may be lost or reordered.
 * Fault injection (R-C3): -DAESFH_V3_HOLD_SLIDE_KEEPS_BASE (the sliding hold forgets where its run starts) must fail
 * it. */
static int run_longhead(void)
{
    enum { PRE = 20 };
    static unsigned char rec[PRE + PIANCHOR2_N][9];
    uint32_t x = 0x9E3779B9u;
    for (int i = 0; i < PRE; i++) for (int j = 0; j < 9; j++) { x ^= x << 13; x ^= x >> 17; x ^= x << 5; rec[i][j] = (unsigned char)x; }
    memcpy(rec[PRE], pianchor2_rec, sizeof pianchor2_rec);
    aesfh_voice_rx rx; aesfh_voice_rx_start(&rx, V3_FIXTURE_SEED, 0); aesfh_voice_rx_set_sender(&rx, V3_FIXTURE_SENDER); rx.hold_head = 1;
    aesfh_voice_rx_pi_anchor(&rx, PIANCHOR2_IV0);
    int n = PRE + PIANCHOR2_N, kp = 0, wrong = 0, popped = 0;
    for (int i = 0; i < n; i += 3) {
        int k = (n - i) < 3 ? (n - i) : 3;
        aesfh_voice_rx_feed(&rx, rec[i], k * 9);
        uint8_t b[9]; int ok;
        while ((ok = aesfh_voice_rx_pop(&rx, b)) >= 0) { popped++; if (ok) { if (!memcmp(b, KP, 5)) kp++; else wrong++; } }
    }
    int fail = 0;
    if (popped != n || rx.oq_overflow) { printf("  FAIL hold-order [long head]: popped %d of %d, overflow %u\n", popped, n, rx.oq_overflow); fail = 1; }
    if (!rx.pi_anchors || !rx.held_recovered) { printf("  FAIL hold-head [long head]: anchors %u recovered %u\n", rx.pi_anchors, rx.held_recovered); fail = 1; }
    if (wrong) { printf("  FAIL hold-place [long head]: %d decrypted sub-frames are NOT the plaintext — the held frames were misplaced\n", wrong); fail = 1; }
    if (!fail) printf("  ok hold long head (%d garbage first): %d exact, 0 wrong, recovered %u, released muted %u, lock at %u\n",
                      PRE, kp, rx.held_recovered, rx.held_dropped, rx.dbg_first_sync);
    return fail;
}

/* queued() IS THE PROMISE THE FIRMWARE LOOPS ON: `while(queued >= want) pop` (mode_dmr.inc.c),
 * and pop() returns -1 WITHOUT consuming on a held head. So queued() must never count past a held entry,
 * whatever held_n says — drift there spins the RX service with g_bus held. Force the drift and check. */
static int run_queued_invariant(void)
{
    aesfh_voice_rx rx; aesfh_voice_rx_start(&rx, V3_FIXTURE_SEED, 0); aesfh_voice_rx_set_sender(&rx, V3_FIXTURE_SENDER);
    rx.oq_head = 0; rx.oq_n = 3; rx.oq_st[0] = 2; rx.oq_st[1] = 1; rx.oq_st[2] = 0;
    rx.held_n = 0;                                   /* drifted: says nothing is held, but the head IS */
    int q = aesfh_voice_rx_queued(&rx); uint8_t b[9];
    int fail = 0;
    if (q != 0 || aesfh_voice_rx_pop(&rx, b) != -1) { printf("  FAIL queued-invariant: held head, held_n=0 -> queued %d (must be 0)\n", q); fail = 1; }
    rx.oq_st[0] = 1;                                 /* released: all three are now ready */
    if (aesfh_voice_rx_queued(&rx) != 3) { printf("  FAIL queued-invariant: 3 ready -> queued %d\n", aesfh_voice_rx_queued(&rx)); fail = 1; }
    rx.oq_head = AESFH_V3_OQ_N - 1; rx.oq_n = 3;     /* wraps the ring */
    rx.oq_st[AESFH_V3_OQ_N - 1] = 1; rx.oq_st[0] = 0; rx.oq_st[1] = 2;
    if (aesfh_voice_rx_queued(&rx) != 2) { printf("  FAIL queued-invariant: wrap, held at 3rd -> queued %d (must be 2)\n", aesfh_voice_rx_queued(&rx)); fail = 1; }
    if (!fail) printf("  ok queued() never counts past a held entry (drifted held_n, wrap)\n");
    return fail;
}

/* A call's end drops the queue: nothing decrypted for the dead call pops into the next one, and a held
 * head is counted as released muted */
static int run_drop_queue(void)
{
    aesfh_voice_rx rx; aesfh_voice_rx_start(&rx, V3_FIXTURE_SEED, 0); aesfh_voice_rx_set_sender(&rx, V3_FIXTURE_SENDER);
    rx.oq_head = 5; rx.oq_n = 4; rx.oq_st[5] = 1; rx.oq_st[6] = 1; rx.oq_st[7] = 2; rx.oq_st[8] = 2; rx.held_n = 2;
    uint32_t m0 = rx.sf_muted, d0 = rx.held_dropped;
    aesfh_voice_rx_drop_queue(&rx); uint8_t b[9];
    int fail = 0;
    if (aesfh_voice_rx_queued(&rx) != 0 || aesfh_voice_rx_pop(&rx, b) != -1 || rx.oq_n || rx.held_n) {
        printf("  FAIL drop-queue: after the drop queued=%d oq_n=%u held_n=%u (all must be 0)\n",
               aesfh_voice_rx_queued(&rx), rx.oq_n, rx.held_n); fail = 1; }
    if (rx.sf_muted != m0 + 2u || rx.held_dropped != d0 + 2u) {
        printf("  FAIL drop-queue: the 2 held entries were not counted released-muted (muted +%u dropped +%u)\n",
               rx.sf_muted - m0, rx.held_dropped - d0); fail = 1; }
    if (!fail) printf("  ok a call's end drops the output queue (2 ready + 2 held; held counted muted)\n");
    return fail;
}

/* THE PI WAS LOST. The same captured overs with NO PI anchor: the head waits for the blind 2-of-2 (lock ~sub-frame 40)
 * and, with hold_head, the last AESFH_V3_HOLD_MAX sub-frames before that lock come back DECRYPTED, placed from the
 * matched candidate's superframe. Checked: nothing lost or reordered; every decrypted output is the plaintext (a
 * misplaced frame decrypts to garbage, not to KP); more known plaintext than the un-held blind decode; and the added
 * lag never exceeds the latency cap — 18 sub-frames (0.36 s), a literal here on purpose, so a build with a bigger
 * AESFH_V3_HOLD_MAX fails it (+3: one CHAN_D frame of feed granularity). */
enum { OPERATOR_HOLD_CAP_SF = 18 };
static int run_blind_hold(const char *name, const unsigned char (*rec)[9], int n)
{
    aesfh_voice_rx rx; aesfh_voice_rx_start(&rx, V3_FIXTURE_SEED, 0); aesfh_voice_rx_set_sender(&rx, V3_FIXTURE_SENDER);
    int blind_kp = 0;
    for (int i = 0; i < n; i++) { uint8_t b[9]; memcpy(b, rec[i], 9); if (aesfh_voice_rx_subframe(&rx, b) == AESFH_RX_OK && !memcmp(b, KP, 5)) blind_kp++; }
    unsigned blind_lock = rx.dbg_first_sync;
    aesfh_voice_rx_start(&rx, V3_FIXTURE_SEED, 0); aesfh_voice_rx_set_sender(&rx, V3_FIXTURE_SENDER); rx.hold_head = 1;
    int kp = 0, wrong = 0, popped = 0, fed = 0, maxlag = 0;
    for (int i = 0; i < n; i += 3) {
        int k = (n - i) < 3 ? (n - i) : 3;
        aesfh_voice_rx_feed(&rx, rec[i], k * 9); fed += k;
        uint8_t b[9]; int ok;
        while ((ok = aesfh_voice_rx_pop(&rx, b)) >= 0) { popped++; if (ok) { if (!memcmp(b, KP, 5)) kp++; else wrong++; } }
        if (fed - popped > maxlag) maxlag = fed - popped;
    }
    int fail = 0;
    if (popped != n || rx.oq_overflow) { printf("  FAIL blind-order [%s]: popped %d of %d, overflow %u\n", name, popped, n, rx.oq_overflow); fail = 1; }
    if (rx.pi_anchors || !rx.v3_locks) { printf("  FAIL blind-lock [%s]: anchors %u locks %u (want 0, >0)\n", name, rx.pi_anchors, rx.v3_locks); fail = 1; }
    if (!rx.held_recovered) { printf("  FAIL blind-hold [%s]: nothing recovered at the blind lock (dropped %u)\n", name, rx.held_dropped); fail = 1; }
    if (wrong > 2) { printf("  FAIL blind-place [%s]: %d decrypted outputs are NOT the plaintext — the held head was misplaced\n", name, wrong); fail = 1; }
    if (kp < blind_kp + 10) { printf("  FAIL blind-kp [%s]: %d exact vs %d un-held (want >= +10)\n", name, kp, blind_kp); fail = 1; }
    if (maxlag > OPERATOR_HOLD_CAP_SF + 3) { printf("  FAIL blind-cap [%s]: output lagged the input by %d sub-frames (operator cap %d)\n", name, maxlag, OPERATOR_HOLD_CAP_SF); fail = 1; }
    if (!fail) printf("  ok blind hold %s: lock at %u (no PI), %d exact vs %d un-held, recovered %u, muted %u, %d non-exact, max lag %d sub-frames\n",
                      name, blind_lock, kp, blind_kp, rx.held_recovered, rx.held_dropped, wrong, maxlag);
    return fail;
}

/* THE SAME PI-LOST OVER, ARMED IN THE NEXT 30 s SLOT. The receiver armed on its own clock's slot (1) while the
 * sender keyed in slot 0 — a late entry or a mid-call re-arm across a slot boundary. The firmware's follower
 * (modelled here: after every delivery, once locked, re-key to the sender's slot) runs after the feed, so without the
 * lock-time hook the held head and the locking delivery are decrypted under slot 1. With the hook the slot is
 * resolved BEFORE anything is decrypted. Checked: as many exact outputs as the slot-0 blind hold, no wrong decrypt,
 * the hook asked. CONTROL (no hook, follower only): the held head comes out wrong — so this can fail. */
static int g_hook_calls;
static int slot0_hook(void *ctx, uint32_t iv, uint64_t *slot) { (void)ctx; (void)iv; g_hook_calls++; *slot = 0; return 1; }
static int blind_slot_once(const unsigned char (*rec)[9], int n, int hook, int *wrong_out)
{
    aesfh_voice_rx rx; aesfh_voice_rx_start(&rx, V3_FIXTURE_SEED, 1); aesfh_voice_rx_set_sender(&rx, V3_FIXTURE_SENDER); rx.hold_head = 1;     /* armed in the NEXT slot */
    if (hook) rx.slot_at_lock = slot0_hook;
    int kp = 0, wrong = 0;
    for (int i = 0; i < n; i += 3) {
        int k = (n - i) < 3 ? (n - i) : 3;
        aesfh_voice_rx_feed(&rx, rec[i], k * 9);
        if (rx.v3_locked) aesfh_voice_rx_set_tx_slot(&rx, 0);                 /* the firmware's follower, after the feed */
        uint8_t b[9]; int ok;
        while ((ok = aesfh_voice_rx_pop(&rx, b)) >= 0) if (ok) { if (!memcmp(b, KP, 5)) kp++; else wrong++; }
    }
    *wrong_out = wrong;
    return kp;
}
static int run_blind_slot(const char *name, const unsigned char (*rec)[9], int n)
{
    int w1, wc;
    g_hook_calls = 0;
    int kp_ref = 0;
    {   /* the reference: the same over armed in the RIGHT slot (0) — what the hook must reach */
        aesfh_voice_rx rx; aesfh_voice_rx_start(&rx, V3_FIXTURE_SEED, 0); aesfh_voice_rx_set_sender(&rx, V3_FIXTURE_SENDER); rx.hold_head = 1;
        for (int i = 0; i < n; i += 3) {
            int k = (n - i) < 3 ? (n - i) : 3;
            aesfh_voice_rx_feed(&rx, rec[i], k * 9);
            uint8_t b[9]; int ok;
            while ((ok = aesfh_voice_rx_pop(&rx, b)) >= 0) if (ok && !memcmp(b, KP, 5)) kp_ref++;
        }
    }
    int kp = blind_slot_once(rec, n, 1, &w1);
    int kpc = blind_slot_once(rec, n, 0, &wc);
    int fail = 0;
    if (!g_hook_calls) { printf("  FAIL blind-slot [%s]: the lock never asked for the sender's slot\n", name); fail = 1; }
    if (w1 > 2 || kp < kp_ref) { printf("  FAIL blind-slot [%s]: armed in the next slot, %d exact (right slot: %d), %d decrypted WRONG — the head was keyed with the arm's slot\n", name, kp, kp_ref, w1); fail = 1; }
    if (wc <= 2) { printf("  FAIL blind-slot-control [%s]: without the hook only %d came out wrong — the test cannot see the defect\n", name, wc); fail = 1; }
    if (!fail) printf("  ok blind slot %s: armed a slot late, %d exact = right-slot %d, %d wrong (control without the hook: %d exact, %d wrong)\n",
                      name, kp, kp_ref, w1, kpc, wc);
    return fail;
}

/* Only the call HEAD is held: once the call has locked (have_session), an unlocked stretch (a mid-call
 * desync re-acquire) is muted as before — holding there would push the rest of a running over later. */
static int run_midcall_not_held(void)
{
    aesfh_voice_rx rx; aesfh_voice_rx_start(&rx, V3_FIXTURE_SEED, 0); aesfh_voice_rx_set_sender(&rx, V3_FIXTURE_SENDER); rx.hold_head = 1;
    rx.have_session = 1; rx.v3_locked = 0;          /* locked earlier in this call, now re-acquiring */
    int q = 0;
    for (int i = 0; i < 12; i += 3) q += aesfh_voice_rx_feed(&rx, pianchor2_rec[60 + i], 27);
    if (rx.held_n || q != 12 || aesfh_voice_rx_queued(&rx) != 12) {
        printf("  FAIL midcall-hold: a re-acquire after the call's lock held %u (queued %d of 12)\n", rx.held_n, aesfh_voice_rx_queued(&rx));
        return 1;
    }
    printf("  ok a mid-call re-acquire is not held (12/12 queued at once)\n");
    return 0;
}

/* THE SUPERFRAME-OFF RIVAL (as measured on the air). A synthetic over keyed from IV_0 = 0x01231000 (low 12 bits zero,
 * as every over's), first fed sub-frame = sub 0, with ONE bit flipped in sub-frame 5's MI nibble — 6 (IV_0's) to 7
 * (IV_0+1's): the newest six nibbles then match superframe 1's window uniquely. The anchor must NOT lock there (n = 6
 * fed cannot be 23 sub-frames in); it waits for a window clear of the error and locks superframe 0. Pass = no re-sync
 * needed and the over decrypts. */
static int run_superframe_rival(void)
{
    enum { N = 180 };
    static uint8_t ct[N][9];
    const uint32_t iv0 = 0x01231000u;
    aesfh_voice_tx tx; aesfh_voice_tx_start_v3(&tx, V3_FIXTURE_SEED, 0, iv0, V3_FIXTURE_SENDER);
    for (int i = 0; i < N; i++) { uint8_t f[9] = {0}; memcpy(f, KP, 5); aesfh_voice_tx_subframe(&tx, f); memcpy(ct[i], f, 9); }
    uint8_t e0[AESFH_MI_NIBBLES], e1[AESFH_MI_NIBBLES];
    aesfh_iv_encode(iv0, e0); aesfh_iv_encode(iv0 + 1u, e1);
    int fail = 0;
    if ((ct[5][AESFH_MI_BYTE] & AESFH_MI_MASK) != e0[5] || e0[5] == e1[5] || memcmp(e0, e1, 5) != 0) {
        printf("  FAIL superframe rival: the fixture premise broke (sub 5 nibble %x, IV_0 %x / IV_0+1 %x)\n",
               ct[5][AESFH_MI_BYTE] & AESFH_MI_MASK, e0[5], e1[5]); return 1;
    }
    ct[5][AESFH_MI_BYTE] = (uint8_t)((ct[5][AESFH_MI_BYTE] & ~AESFH_MI_MASK) | e1[5]);   /* the one-bit channel error */
    aesfh_voice_rx rx; aesfh_voice_rx_start(&rx, V3_FIXTURE_SEED, 0); aesfh_voice_rx_set_sender(&rx, V3_FIXTURE_SENDER);
    aesfh_voice_rx_pi_anchor(&rx, iv0);
    int kp = 0, wrong = 0;
    for (int i = 0; i < N; i++) {
        uint8_t b[9]; memcpy(b, ct[i], 9);
        if (aesfh_voice_rx_subframe(&rx, b) == AESFH_RX_OK) { if (!memcmp(b, KP, 5)) kp++; else wrong++; }
    }
    if (rx.pi_anchors != 1 || rx.v3_resyncs != 0 || wrong > 1 || kp < N - 14) {
        printf("  FAIL superframe rival: anchors=%u resyncs=%u lock at %u, %d exact / %d emitted wrong (want 1, 0, kp >= %d, wrong <= 1)\n",
               rx.pi_anchors, rx.v3_resyncs, rx.dbg_first_sync, kp, wrong, N - 14); fail = 1;
    } else printf("  ok superframe rival: no lock on the IV_0+1 window; locked at sub-frame %u, %d/%d exact, %d wrong, resyncs 0\n",
                  rx.dbg_first_sync, kp, N, wrong);
    return fail;
}

/* A locked receiver that loses L sub-frames mid-over with NO skip re-aligns within ~2 superframes, for every L (1-17
 * included: a re-acquire that tests the IV only never re-aligns those) — the guard on and off; L = 0 / 18 / 21 too.
 * Fault injection (R-C3): -DAESFH_V3_FAULT_LAG_KEPT must fail it. */
static int run_midover_lag(void)
{
    enum { N = 540, DROP_AT = 120, SETTLE = 54 };
    static uint8_t ct[N][9];
    const uint32_t iv0 = 0x01231000u;
    aesfh_voice_tx tx; aesfh_voice_tx_start_v3(&tx, V3_FIXTURE_SEED, 0, iv0, V3_FIXTURE_SENDER);
    for (int i = 0; i < N; i++) { uint8_t f[9] = {0}; memcpy(f, KP, 5); aesfh_voice_tx_subframe(&tx, f); memcpy(ct[i], f, 9); }
    static const int Ls[] = {0, 1, 2, 3, 6, 9, 12, 15, 17, 18, 21, 33};
    int fail = 0, worst = 1 << 30;
    for (unsigned li = 0; li < sizeof Ls / sizeof Ls[0]; li++) for (int guard = 0; guard <= 1; guard++) {
        const int L = Ls[li];
        aesfh_voice_rx rx; aesfh_voice_rx_start(&rx, V3_FIXTURE_SEED, 0); aesfh_voice_rx_set_sender(&rx, V3_FIXTURE_SENDER); rx.nib_guard_on = (uint8_t)guard;
        aesfh_voice_rx_pi_anchor(&rx, iv0);
        int fed = 0, kp = 0, wrong = 0;
        for (int i = 0; i < N; i++) {
            if (i >= DROP_AT && i < DROP_AT + L) continue;          /* never delivered: no skip */
            uint8_t b[9]; memcpy(b, ct[i], 9);
            const int r = aesfh_voice_rx_subframe(&rx, b);
            if (i < DROP_AT + L + SETTLE) continue;                  /* <= 3 superframes to re-align */
            fed++;
            if (r == AESFH_RX_OK) { if (!memcmp(b, KP, 5)) kp++; else wrong++; }
        }
        if (kp < fed - 4 || wrong > 4) {
            printf("  FAIL mid-over lag L=%d guard=%d: %d/%d exact, %d wrong after re-alignment (resyncs %u reacq %u)\n",
                   L, guard, kp, fed, wrong, rx.v3_resyncs, rx.v3_reacq); fail = 1;
        }
        if (fed - kp < worst) worst = fed - kp;
    }
    if (!fail) printf("  ok mid-over lag: a drop of 1-33 sub-frames with no skip re-aligns within 3 superframes, guard on and off\n");
    return fail;
}

int main(void)
{
    /* min_kp: fixtures 1-2 hold the 95 % bar. Fixture 3's bar is its AIR CEILING, measured independently of this
     * decoder (regenerate the TX ciphertext from IV_0 and match every received record):
     * 3 non-voice head records + 2 records corrupted on air, and the lock needs 6 real nibbles — 180-3-5-2 = 170.
     * The wrong-phase lock this fixture exists for decodes 140. */
    int fail = run("#191 head, record 0 = sub 3", pianchor_rec, PIANCHOR_N, PIANCHOR_IV0, 3, (PIANCHOR_N * 95 + 99) / 100);
    int kp1 = g_last_kp;
    fail |= run("#195 head, sub 0 at record 3", pianchor2_rec, PIANCHOR2_N, PIANCHOR2_IV0, 15, (PIANCHOR2_N * 95 + 99) / 100);
    int kp2 = g_last_kp;
    fail |= run("#195 head, garbage nibble == exp[17]", pianchor3_rec, PIANCHOR3_N, PIANCHOR3_IV0, 15, 170);
    int kp3 = g_last_kp;
    /* Hold-then-decrypt. Bars are the AIR CEILINGS, not this decoder's output: fixture 3 = 180 - 3 non-voice
     * head records - 2 corrupted on air = 175 (the txmap measurement above, minus nothing for lock latency now);
     * fixture 2 = 180 - its 3 non-voice head records = 177; fixture 1 (no non-voice head) must at least win back
     * the lock latency it lost: +5 over the un-held decode. */
    fail |= run_hold("#191 head, record 0 = sub 3", pianchor_rec, PIANCHOR_N, PIANCHOR_IV0, kp1, kp1 + 5);
    fail |= run_hold("#195 head, sub 0 at record 3", pianchor2_rec, PIANCHOR2_N, PIANCHOR2_IV0, kp2, PIANCHOR2_N - 3);
    fail |= run_hold("#195 head, garbage nibble == exp[17]", pianchor3_rec, PIANCHOR3_N, PIANCHOR3_IV0, kp3, 175);
    fail |= run_longhead();
    fail |= run_blind_hold("#191 over, PI lost", pianchor_rec, PIANCHOR_N);
    fail |= run_blind_hold("#195 over, PI lost", pianchor2_rec, PIANCHOR2_N);
    fail |= run_blind_hold("#195 garbage-nibble over, PI lost", pianchor3_rec, PIANCHOR3_N);
    fail |= run_blind_slot("#191 over, PI lost", pianchor_rec, PIANCHOR_N);
    fail |= run_blind_slot("#195 over, PI lost", pianchor2_rec, PIANCHOR2_N);
    fail |= run_midcall_not_held();
    fail |= run_queued_invariant();
    fail |= run_drop_queue();
    fail |= run_superframe_rival();
    fail |= run_midover_lag();
    printf(fail ? "test_v3_pianchor: FAIL\n" : "test_v3_pianchor: PASS — the v3 PI anchor finds the real phase on all three captured heads\n");
    return fail;
}

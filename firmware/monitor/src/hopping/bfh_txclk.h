/* bfh_txclk.h — the TX burst clock's two decisions. Pure, host-tested (bfhtxclkhost.c); the burst engine in
 * mode_dmr.inc.c (bfh_tx_tick) calls both, with the milliseconds since the clock's anchor = the last relay edge it took.
 *
 * A relay edge (the SCT took a frame on its request, ~2 ms after a burst left the air) triggers every TX burst hop, and
 * mid-call it is exact — 0 split bursts in ~1,200 on air (7 burst-FH overs, HackRF). Around the terminator the SCT's
 * requests leave the 60 ms cadence — an extra one 18-20 ms after the regular edge, or the regular one ~20 ms late — and a
 * retune armed on them landed 6.4-6.8 ms inside the terminator in 6 of 7 overs, splitting it across two channels: the
 * receiver never counted it. Hence:
 *   bfh_txclk_on_cadence: an edge is a hop trigger only within BFH_TX_CADENCE_TOL_MS of a whole number of slots after the
 *     anchor (measured: regular edges 56.4-61.7 ms apart, the stray ones 18-20 ms off). With no anchor (the over's first
 *     edge), yes.
 *   bfh_txclk_wheel: a slot whose edge has not come by BFH_TX_HOP_US past where it was due is hopped anyway — for the
 *     anchor's burst + m — once per slot, unless the slot was noticed so late (past BFH_TX_WHEEL_LATE_MS) that its burst is
 *     near: then it is consumed with no hop. The clock gives up BFH_FREEWHEEL_MS after its last edge (as the receiver's
 *     free-wheel does).
 * Where the two are called from matters as much: bfh_tx_tick gets a pass only when the SCT sends a record, and around the
 * un-key the record ~16 ms after a regular edge is the stray request itself. A stray edge therefore does not end its pass
 * (otherwise the retune already due, or the slot clock, would wait for the next record and land inside the terminator).
 * bfhtxclkhost scenarios 8 and 9 run on that record-paced loop. */
#ifndef BFH_TXCLK_H
#define BFH_TXCLK_H
#include <stdint.h>
#include "voice_session.h"      /* AESFH_SUBFRAMES / AESFH_SUBFRAME_MS (the kept clock, #189) */
#define BFH_SLOT_MS        60u      /* one TDMA burst slot: the burst clock's period, both directions */
#define BFH_FREEWHEEL_MS 1000u      /* the TX slot clock runs at most this long past its last relay edge */
#define BFH_RX_FOLLOW_MS 2000u      /* a receiver follows a live call it has stopped hearing (no terminator) this long past
                                     * its last delivery, then parks on the rendezvous (bfh_rx_follow, #70) */
#define BFH_TX_HOP_US 12000u        /* relay -> TX retune: lands 15-20 ms after the relay on the loop's pass cadence */
#define BFH_TX_CADENCE_TOL_MS 8u    /* an edge further than this from the slot cadence is not a slot edge */
#define BFH_TX_WHEEL_LATE_MS 24u    /* a slot clock noticed later than this past its edge skips that slot: the burst is near */

/* 1 = the due TX retune runs in this pass, `since_us` after the edge (real or the slot clock's) made it due.
 * An in-band hop waits BFH_TX_HOP_US: it then lands on the loop's 15-20 ms pass (split-free). A band change does not
 * wait: rf_xband_keyed may run only < 20 ms after PD0's fall (this radio's off-slot), and where the relay edge sits against
 * that fall is fixed for an over: within ~8 ms after the fall (0-2, 2-6, 4-6, 6-8 ms on different overs), or >= 30 ms after
 * it with the crossings running 8-16 ms after the next one. In the first phase the 15-20 ms pass is fall + 15-28 — at or past
 * the window's close — and the passes after it are in this radio's burst, so a band change that waited ran only when a pass
 * happened to land just after the next fall: such overs took 8-9 of ~16 crossings and lost 34-57 % (4 of 6 two-band overs
 * of 240 s; the other 2 took all 15-17, 94 / 96 %). So a band change takes the first pass inside its window: the edge's own
 * (fall + 0-8) in the first phase, the 15-20 ms pass in the second. With that, 3 near-fall two-band overs took 21 / 15 / 17
 * crossings in the edge pass (94.2-95.0 %). */
static inline int bfh_txclk_hop_now(int xband, uint32_t since_us)
{
    return xband || since_us >= BFH_TX_HOP_US;
}

/* 1 = an edge `since_ms` after the anchor is a slot edge (a hop trigger); always 1 with no anchor */
static inline int bfh_txclk_on_cadence(int anchored, uint32_t since_ms)
{
    if (!anchored) return 1;
    const uint32_t ph = since_ms % BFH_SLOT_MS;
    return !(ph > BFH_TX_CADENCE_TOL_MS && ph < BFH_SLOT_MS - BFH_TX_CADENCE_TOL_MS);
}

/* the slot clock `el_ms` past the anchor, `*done` slots already run: -> m (> 0) = hop now, for the anchor's burst + m (*done = m);
 * 0 = nothing (not due yet, already run, consumed late, or the clock has given up) */
static inline uint32_t bfh_txclk_wheel(uint32_t el_ms, uint32_t *done)
{
    if (el_ms > BFH_FREEWHEEL_MS) return 0u;
    const uint32_t m = el_ms / BFH_SLOT_MS, into = el_ms - m * BFH_SLOT_MS;
    if (m <= *done || into * 1000u < BFH_TX_HOP_US) return 0u;
    *done = m;
    return into <= BFH_TX_WHEEL_LATE_MS ? m : 0u;
}

/* THE RECEIVER'S FOLLOW (#70), each RX tick while a burst-FH call is live (bfh_rx_freewheel): keep hopping the call's
 * schedule, or park on the rendezvous, and why. term = the call's terminator was heard (it ended: park now, where a
 * quick re-key's header will air); el_ms = ms since the last delivery.
 * A loss with no terminator is a fade as often as an un-key, and the call is kept through it (dmr_rx_tick, kept = 3):
 * followed for BFH_RX_FOLLOW_MS, it resumes the moment the signal does. Measured before (s_f70a, 2026-12-13): a 300 ms
 * or 1.5 s fade cost 168 sub-frames (3.4 s) or 447 (8.9 s), whatever its length — the wait for the sender's next
 * rendezvous visit; after (s_f70b): 6 and 75-78. The window is bounded so a call that really ended without its
 * terminator parks in time for a re-key's first visit (header + 1.44 s on the rendezvous): re-key heard 6/6 (control 3/12).
 * The baseband's carrier lost / lost sync is NOT an input: the Hopping > Carrier Park setting that parked on it at once
 * was retired on 2026-12-14 (operator, after s_f70b) — it was the old behaviour, fades and all. */
enum { BFH_FW_FOLLOW = 0, BFH_FW_TERM, BFH_FW_EXPIRED };
static inline int bfh_rx_follow(int term, uint32_t el_ms)
{
    if (term) return BFH_FW_TERM;
    if (el_ms > BFH_RX_FOLLOW_MS) return BFH_FW_EXPIRED;
    return BFH_FW_FOLLOW;
}

/* THE KEPT CLOCK (#189). A follow that expired parks the call but keeps its decrypt position: kept_iv / kept_sub = the
 * IV and sub-frame owed next after the last delivery (the session's v3_iv / v3_sub), el_ms = ms from that delivery to
 * the one now completing a clean window. Sub-frames arrive at AESFH_SUBFRAME_MS each (three per 60 ms burst) and a
 * window completes on its superframe's last one, so the window completing el_ms later is superframe
 *     kept_iv + (kept_sub + el_ms / 20 + 9) / 18 - 1
 * — the +9 puts the true completion in the middle of its superframe's range (+-180 ms) rather than on its edge, where a
 * delivery 1 ms early would name the superframe before. 1 = cand is that IV +-1 superframe (so +-540 ms of service
 * jitter in all), in the same over (role + over count, the IV's top 20 bits); 0 = not this call. The cold acquire then
 * locks on ONE clean window equal to it (voice_session.h iv_expect) instead of two. Why it is needed: re-entered late
 * in a rendezvous visit the receiver has room for one complete window, and the 2-of-2 lost the call to the next visit
 * (s_r189c 2026-12-15, PL1080: 4/4, ~280 sub-frames each). An over's superframe count starts at 0 and stays far below
 * its 12-bit wrap (MP_PA_INTERLOCK_S: 300 s = 833 superframes), and a prediction past it matches nothing. */
static inline int bfh_rx_kept_iv(uint32_t kept_iv, uint32_t kept_sub, uint32_t el_ms, uint32_t cand)
{
    if ((cand ^ kept_iv) & 0xFFFFF000u) return 0;                          /* another over */
    const int32_t pred = (int32_t)(kept_iv & 0xFFFu)
                       + (int32_t)((kept_sub + el_ms / AESFH_SUBFRAME_MS + 9u) / AESFH_SUBFRAMES) - 1;
    const int32_t d = (int32_t)(cand & 0xFFFu) - pred;
    return d >= -1 && d <= 1;
}

/* #200: COULD AN ONSET HEARD NOW BE THE KEPT CALL COMING BACK? A fade that outlasts the follow (BFH_RX_FOLLOW_MS) is picked
 * up again only on a rendezvous visit (every other burst airs on a channel keyed on the call), and always on a LATER one:
 * the first visit (bursts 0-23, 1.44 s) is over before a 2 s follow can expire. A later visit airs on the schedule's
 * channel, which moves at the dwell edge part-way through the visit (bfh_rv_khz). Taken for a new call's onset, the
 * receiver held the channel it heard the onset on through the edge (bfh_rv.h), the sender moved, and the call was lost to
 * the next visit, 5.76 s on: s_p200a 2026-12-15, the sender's edge 7.25-7.35 s into the over, inside the visit the fade
 * ended in, 3/3 lost (417 sub-frames each) against 2/2 picked up with the edge 2 s earlier (171 / 183).
 * The kept call's superframe at the onset, el_ms after its last delivery: burst b's onset (the baseband's 0x10 at its sync)
 * comes ~160 ms before b's delivery (e10 -> D 200 ms, s_p200a), b's deliveries every 60 ms from the last one, so b's first
 * sub-frame is kept_sub + (el_ms + 160) / 20 - 3 on from the kept superframe's start:
 *     kept_iv + (kept_sub + el_ms / 20 + 5) / 18
 * 1 = that superframe +-1 (+-360 ms: the lag's spread, the service jitter) is in one of the call's rendezvous visits
 * (superframe % AESFH_BFH_RV_EVERY < AESFH_BFH_RV_LEN, aesfh_bfh_is_rendezvous's rule); 0 = the kept call airs on its own
 * channels now, so what was heard on the rendezvous is a new call. A prediction past the 12-bit count names nothing. */
static inline int bfh_rx_kept_visit(uint32_t kept_iv, uint32_t kept_sub, uint32_t el_ms)
{
    const int32_t p = (int32_t)(kept_iv & 0xFFFu)
                    + (int32_t)((kept_sub + el_ms / AESFH_SUBFRAME_MS + 5u) / AESFH_SUBFRAMES);
    if (p > 0xFFF) return 0;
    for (int32_t s = p - 1; s <= p + 1; s++)
        if (s >= 0 && (uint32_t)s % AESFH_BFH_RV_EVERY < AESFH_BFH_RV_LEN) return 1;
    return 0;
}
#endif

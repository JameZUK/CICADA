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
#define BFH_SLOT_MS        60u      /* one TDMA burst slot: the burst clock's period, both directions */
#define BFH_FREEWHEEL_MS 1000u      /* a clock runs at most this long past its last reference (RX: then park on the rendezvous) */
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
#endif

/* ============================================================================
 *  Per-sender replay window for the control plane.
 *
 *  The control counter is one per radio across every message type and only rises (aesfh_ctrl_counter_next:
 *  max(prev + 1, clock_s x 2)), so the receiver keeps one entry per SENDER: its index, the fingerprint of the key the
 *  entry was learned under, the highest counter seen (the high-water) and a 128-bit window of the counters below it.
 *  The window is needed because the control channel re-airs: the confirmed-data ARQ sends the SAME message (same
 *  counter) up to 5 times, 7.5 s apart, and messages the sender mints in between carry higher counters. A plain
 *  high-water would refuse the late first copy of an earlier message as a replay. 37.5 s of re-airing at 2 counter
 *  values a second is 75 values; the window holds 128 (64 s).
 *
 *  Verdict for an AUTHENTIC message (call it after the CMAC verified, with the counter the message carries):
 *    AESFH_RW_NEW    above the high-water, or inside the window and not seen: process and ACK it; it is now marked
 *    AESFH_RW_DUP    inside the window and already seen: ACK (the first copy was processed), never process it again
 *    AESFH_RW_STALE  below the window, or counter 0: refuse, no ACK (it may never have been processed here)
 *    AESFH_RW_FULL   no entry for a new sender: refuse, no ACK (it cannot be replay-protected)
 *  An entry belongs to the key it was learned under (`kfp`, a fingerprint the caller derives one-way from the root),
 *  so a new key starts every sender afresh. When the table is full an entry learned under ANOTHER key is reclaimed;
 *  an entry for the current key is never evicted, because that would reopen the window it exists to close.
 *  A new entry knows only its first counter: earlier counters inside its window are unseen, so each is accepted once —
 *  the exposure any receiver has after a reboot, bounded by the freshness window (aesfh_ctrl_counter_fresh).
 *
 *  Pure logic on a caller-owned table (AESFH_RW_SENDERS x 28 bytes): no hardware, never blocks. Not thread-safe: one
 *  thread owns a table.
 * ========================================================================== */
#ifndef REPLAY_WINDOW_H
#define REPLAY_WINDOW_H
#include <stdint.h>

#define AESFH_RW_SENDERS 24u        /* senders per table: RAM, 28 B each; a full table refuses, never evicts */
#define AESFH_RW_BITS    128u       /* counters per window: > the 75 a 37.5 s ARQ re-air spans at 2 per second */

typedef struct {
    uint32_t kfp;                   /* fingerprint of the key the entry was learned under */
    uint32_t hw;                    /* the highest counter accepted */
    uint32_t win[AESFH_RW_BITS / 32u];   /* bit p (word p/32, bit p%32) = counter hw - p was accepted; bit 0 = hw */
    uint16_t idx;                   /* the sender's control-plane index */
    uint8_t  used, _pad;
} aesfh_rw_entry;
typedef struct {
    aesfh_rw_entry e[AESFH_RW_SENDERS];
    uint32_t reclaimed;             /* entries of another key taken for a new sender (counted, never reset by the table) */
} aesfh_rw_t;

enum { AESFH_RW_STALE = 0, AESFH_RW_NEW = 1, AESFH_RW_DUP = 2, AESFH_RW_FULL = 3 };

void aesfh_rw_init(aesfh_rw_t *t);
/* Judge, and on AESFH_RW_NEW mark, counter `counter` from sender `idx` under key `kfp`. Returns an AESFH_RW_* verdict. */
int  aesfh_rw_accept(aesfh_rw_t *t, uint32_t kfp, uint16_t idx, uint32_t counter);

#endif

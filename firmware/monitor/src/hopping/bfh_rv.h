/* bfh_rv.h — a call's start does not move at a dwell edge. Pure, host-tested (bfhrvhost.c); mode_dmr.inc.c applies all
 * three (bfh_khz / bfh_park / fh_hop_tick).
 *
 * Why (measured). Every over's IV_0 starts the superframe counter at 0, so every burst-FH call begins in its rendezvous: the
 * LC and PI headers, then superframes 0..AESFH_BFH_RV_LEN-1 (1.44 s), all on the slow-FH channel — which each radio computes
 * from its own RTC at every burst (fh_net_khz_at(rtc_read())), and which moves at every 8 s dwell edge. A receiver counts as
 * cold until its first delivery (radio_rx_call_active is delivery recency), so without these rules a dwell edge inside a
 * call's onset retuned it through the headers while the sender, not yet live, fast-hopped the same edge on its own clock.
 * Measured with presses 150-600 ms before the edge: the PI header lost, the call locked blind and muted 17 sub-frames
 * (340 ms) — a whole short tap lost — or a superframe lost; the mid-dwell controls were clean. Random-phase taps on burst FH
 * lost 5 of 60 overs (fixed channel 0 of 60).
 *
 * The rules. (1) bfh_rv_khz: a rendezvous burst of the call's first visit airs on the call's home — the channel the sender
 * keyed on, the channel the receiver heard the onset on (the same channel: it heard the carrier there) — and later visits
 * follow the schedule. Both sides call it through bfh_khz, so they cannot disagree. (2) bfh_rv_rx_window: a received call's
 * home governs from its onset until BFH_RV_FIRST_MS after its first delivery (a receiver with no burst clock parks there).
 * (3) fh_dwell_waits: the dwell edge waits (it is not consumed: the first tick after takes it) through this radio's over's
 * header and first visit (fewer than BFH_RV_FIRST_BURSTS frames handed to the SCT), a received call's onset (carrier/call
 * evidence, no delivery) and the receiver's first visit. Slow FH uses the same window on both sides: the sender holds through
 * its header + the first BFH_RV_FIRST_BURSTS frames it hands the SCT (1.44 s of voice), the receiver from its onset until
 * BFH_RV_FIRST_MS after its call became active; both then take the edge within the pipeline's ~2-3 bursts of each other — a
 * mid-call hop, after the call is established. Measured on slow FH without it: a press 300 ms before the edge muted 17
 * sub-frames (1 of 4), at 450 ms a superframe was lost (3 of 4: a retune before the first delivery costs the SCT a
 * superframe to re-find voice sync). Encrypted calls only (mode_dmr.inc.c asks g_enc_on): a clear over does not engage the
 * relay, so its frame count stays 0 — a clear FH call keeps the behaviour it had without these rules.
 * Note: the cost, a real trade. A receiver whose clock is ahead of the sender's — already past the edge when the sender keys
 * just before its edge — is on the next channel. Without this rule the sender's rendezvous followed its own edge a skew
 * later, and that receiver could late-enter in the first visit; now the call stays on the old channel for the whole visit
 * and that receiver hears it at the next visit (superframe 16, 5.76 s) or not at all. Exposure: a press within |skew| of
 * the edge, vs the ~500 ms onset this rule protects — a gain while the clocks agree to the time sync's 50 ms (a follower
 * applies every estimate under 50 ms, so the pair holds to one estimate's scatter); measured on hardware. */
#ifndef BFH_RV_H
#define BFH_RV_H
#include <stdint.h>

/* the call's first rendezvous visit: superframes 0 .. AESFH_BFH_RV_LEN-1 of an over (IV_0's superframe counter starts at 0) */
#define BFH_RV_FIRST_BURSTS (AESFH_BFH_RV_LEN * AESFH_BFH_BURSTS_PER_SF)
#define BFH_RV_FIRST_MS     (BFH_RV_FIRST_BURSTS * BFH_SLOT_MS)   /* the same visit in time, from the call's first delivery */

/* The channel a RENDEZVOUS burst of this over airs on: the call's home through its first visit, then the slow-FH schedule.
 * home 0 = none latched (the schedule, as before this rule). */
static inline uint32_t bfh_rv_khz(uint32_t burst, uint32_t home, uint32_t sched){
    return (home && burst < BFH_RV_FIRST_BURSTS) ? home : sched;
}

/* A received call's home still governs: from its onset (no delivery yet) until BFH_RV_FIRST_MS after its first delivery. */
static inline int bfh_rv_rx_window(uint32_t first_dlv_ms, uint32_t now_ms){
    return first_dlv_ms == 0u || (uint32_t)(now_ms - first_dlv_ms) < BFH_RV_FIRST_MS;
}

/* A deferred edge is taken by both radios at the same clock instant: FH_EDGE_DEFER_MS after the edge, longer than either
 * side's call-start window (the sender's: its relay loop ~300 ms + BFH_RV_FIRST_MS; the receiver's: its onset + first
 * delivery + BFH_RV_FIRST_MS — under ~1.9 s from the press). Each radio hopping when its own hold ended would be up to ~3
 * bursts apart (the SCT's transmit depth + the receiver's delivery lag), and that misaligned hop cost a superframe on slow FH
 * (~17 of 24 bursts lost ~16 sub-frames there), while an aligned mid-call hop costs ~nothing (60 s slow-FH overs: 0 lost
 * across ~7 edges each). Both radios compute the edge from their RTCs, so the hop is aligned to the clock skew. */
#define FH_EDGE_DEFER_MS (2u * BFH_RV_FIRST_MS)
static inline int fh_deferred_due(uint32_t now_ms, uint32_t edge_ms){
    return (int32_t)(now_ms - edge_ms) >= (int32_t)FH_EDGE_DEFER_MS;
}
/* ...but the instant is for a call that is still up. It exists so that the two radios of one call release together,
 * mid-call. Once the call that deferred an edge has ended — or never was one — nothing is aligned by waiting: the sender,
 * un-keyed, sits on the schedule's channel (its park, and its next key, follow the schedule), and every tick the receiver
 * stays behind is a tick on a channel the sender has left. Measured on a two-band burst-FH plan, from the radios' own call
 * timelines:
 *   - a quick re-key: the sender's edge fell 84 ms after its first un-key and it keyed the second over 16 ms after landing;
 *     the receiver's edge fell 12 ms after the SCT's carrier event that follows its own park after every call end (a false
 *     carrier), and it landed 2869 ms after the edge — the whole second over on a channel it was not on;
 *   - the range test, 2 of the 3 failed exchanges of 8: an edge 607 ms before the end of the answerer's report (a control
 *     over), and one 74 ms after it; the asker landed 2263 / 2929 ms after the report's terminator, and the echo keyed
 *     ~0.85 s after the report was not heard at its start. A control over is ~1.1 s of an 8 s dwell, so this is roughly one
 *     exchange in six for each over in it.
 * So: an edge that waits now waits; one deferred earlier keeps waiting for the instant only while a call is up (this radio's
 * own over, or a received call's deliveries); with neither, it is taken at the first tick nothing holds it.
 * Note: the cost. A receiver that loses a call mid-way (no delivery and no carrier evidence for the holds) no longer waits on
 * the old channel for the instant; on slow FH it is then a dwell ahead of a sender still inside its deferral (burst FH's
 * rendezvous follows the schedule after the first visit either way). Exposure: an edge inside the start of a call that then
 * fades out.
 * -> 1 = this edge waits this tick. deferred = it waited at an earlier tick; call_up = this radio's over is keyed, or a
 * received call is delivering; waits_now = fh_dwell_waits() this tick. */
static inline int fh_edge_waits(int deferred, int call_up, int waits_now){
    return waits_now || (deferred && call_up);
}

/* The free-wheel's evidence. A burst-FH receiver whose deliveries stop keeps hopping the call's schedule for
 * BFH_FREEWHEEL_MS (1 s) in case the call is still there, then parks on the rendezvous. After a missed terminator that second
 * is spent on a finished call, while a quick re-key's header airs on the rendezvous ~0.5 s after the old call's last
 * delivery. How short the free-wheel could be is a question about the gaps it actually bridges — this buckets each bridged
 * gap by the bursts lost (upper bounds inclusive; the last bucket takes the rest). Pure, so bfhrvhost pins the boundaries. */
#define BFH_GAP_NB 10u
static const uint8_t BFH_GAP_HI[BFH_GAP_NB] = { 1u, 2u, 3u, 4u, 5u, 6u, 8u, 11u, 16u, 255u };
static inline uint32_t bfh_gap_bucket(uint32_t lost){
    uint32_t i = 0u;
    while (i + 1u < BFH_GAP_NB && lost > BFH_GAP_HI[i]) i++;
    return i;
}

/* Not done here: ending a burst-FH call early on silence. A missed terminator's end is reported by the SCT +52 .. +419 ms
 * after the last delivery, or never (the 1 s free-wheel expires), against a quick re-key's header at ~+500 ms. Two early
 * ends were measured and both lost more calls than waiting for the SCT's own end event:
 *   - parking the receiver on the rendezvous after 150 ms without a delivery retunes the RF but tells the SCT nothing: it
 *     stays in call 1, then cycles sync found / lost on call 2's bursts and joins call 2 late, mid-call. The SCT's own end
 *     event works because its teardown also sends it back to hunt (dmr_rx_pm82_hunt, the stock firmware's teardown).
 *   - posting this radio's carrier lost after the same silence, so the 0x0d teardown (PM=0x82 hunt) runs before the park:
 *     the next sync-found opens call 2 (RX FSM state 1), then a sync-lost arrives in state 1 before the deliver setup and
 *     the state-1 pre-deliver rule re-hunts (PM=0x82, state 0) — the open is torn down and the call is joined only at the
 *     next acquisition.
 * An early end has to leave the SCT and the RX FSM agreeing on the carrier; that is still open. */

/* 1 = the dwell edge WAITS now (not consumed). tx_active / rl_sent = our over and the frames handed to the SCT in it; rx_busy /
 * rx_call_active = a received call's evidence (carrier, the RX FSM's onset, a delivery) / its delivery recency; rx_home = the
 * receiver's first-visit home is governing (bfh_rv_rx_window, burst FH only). */
static inline int fh_dwell_waits(int tx_active, uint32_t rl_sent, int rx_busy, int rx_call_active, int rx_home){
    if (tx_active) return rl_sent < BFH_RV_FIRST_BURSTS;   /* this radio's header + first visit: the LC, the PI, 24 frames */
    if (rx_busy && !rx_call_active) return 1;        /* a received call's onset: carrier .. first delivery */
    return rx_home;                                  /* burst FH: the received call's first rendezvous visit */
}
#endif

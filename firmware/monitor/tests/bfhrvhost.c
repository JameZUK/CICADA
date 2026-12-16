/* bfhrvhost — the call-start rendezvous rule (bfh_rv.h): a burst-FH call's first visit stays on its home, a received call's
 * home governs until RV_LEN superframes after its first delivery, and the dwell edge waits through a call's start. Each
 * case is a shape measured on hardware (a timed edge sweep: a call whose start straddled a dwell edge lost its header and
 * stayed muted) or its boundary, and the scenario at the end replays an edge inside the onset through both radios and must
 * keep them on one channel; with no home and no wait it must not (the scenario provokes the defect, so its passing means
 * something). */
#include <stdio.h>
#include <stdint.h>
#include "derive.h"            /* AESFH_BFH_RV_LEN, AESFH_BFH_BURSTS_PER_SF */
#include "bfh_txclk.h"         /* BFH_SLOT_MS */
#include BFH_RV_SRC

static int fails;
#define CHECK(c, what) do { if (!(c)) { printf("  FAIL %s\n", what); fails++; } } while (0)

/* A two-radio walk through a call that starts `lead_ms` before a dwell edge: the slow-FH channel is A before the edge, B
 * after (both radios' clocks agree). Every 10 ms from the press: is the receiver listening on the sender's channel? Returns
 * the 10 ms steps of the call's start (header + first visit) in which it is not. rule = 1 the bfh_rv.h rules, 0 no rule.
 * The two timings that make the defect, as measured: the sender's first hop tick runs only when its relay loop starts,
 * ~300 ms after the press, so an edge inside the key-up is taken there; a receiver's dwell landing leaves it deaf ~200 ms
 * (until the SCT re-syncs). */
#define WALK_TX_LOOP_MS 300     /* the sender's relay loop (its first hop tick and its first frame to the SCT) */
#define WALK_RX_DLV_MS  460     /* the receiver's first delivery (its onset ran 340-460 ms) */
#define WALK_RX_DEAF_MS 200     /* a receiver's landing: deaf until the SCT has the carrier again */
static int walk(int lead_ms, int rule){
    const uint32_t A = 440000u, B = 441275u;
    uint32_t tx_ch = A, rx_ch = A;
    const uint32_t home = rule ? A : 0u;                     /* the sender keyed on A; the receiver heard the carrier on A */
    int rx_deaf_until = -1, rx_moved = 0, differ = 0;
    for (int t = 0; t < WALK_TX_LOOP_MS + (int)BFH_RV_FIRST_MS; t += 10) {
        const uint32_t sched = t >= lead_ms ? B : A;
        const uint32_t rl_sent = t >= WALK_TX_LOOP_MS ? 1u : 0u;
        const int rx_active = t >= WALK_RX_DLV_MS;
        /* the sender: no hop tick before its loop; at the loop's first tick (rl_sent still 0 in the no-rule tick order) a
         * passed edge is taken unless it waits; once live every first-visit burst goes through bfh_rv_khz */
        if (t >= WALK_TX_LOOP_MS) {
            const uint32_t burst = (uint32_t)((t - WALK_TX_LOOP_MS) / (int)BFH_SLOT_MS);
            if (!rule && t == WALK_TX_LOOP_MS && sched == B) tx_ch = B;              /* the hop at +300 */
            tx_ch = bfh_rv_khz(burst, home, rule ? sched : tx_ch == B ? B : sched);
        } else if (rule) {
            (void)fh_dwell_waits(1, rl_sent, 0, 0, 0);                               /* waits: the header stays on A */
        }
        /* the receiver: its hop tick runs throughout; before its first delivery it is cold */
        if (!rx_moved && t >= lead_ms) {
            const int waits = rule && fh_dwell_waits(0, 0u, 1, rx_active, bfh_rv_rx_window(rx_active ? WALK_RX_DLV_MS : 0u, (uint32_t)t));
            if (!waits && !(rx_active && rule)) { rx_ch = B; rx_moved = 1; rx_deaf_until = t + WALK_RX_DEAF_MS; }
        }
        if (rx_active && rule) {
            const uint32_t burst = (uint32_t)((t - WALK_TX_LOOP_MS) / (int)BFH_SLOT_MS);
            rx_ch = bfh_rv_khz(burst, home, sched);
        }
        if (tx_ch != rx_ch || t < rx_deaf_until) differ++;
    }
    return differ;
}

/* Slow FH: no burst engine — each radio's channel is the dwell channel, moved by its hop tick. Returns the 10 ms steps of
 * the call's start (until the sender releases its hold) in which the receiver is not listening on the sender's channel, or
 * is re-finding voice sync after a retune before its first delivery (WALK_RX_RESYNC_MS, a superframe). *offset_ms (rule
 * only) = how long after the sender the receiver takes the waited edge: the pipeline (the SCT's transmit depth + the
 * receiver's delivery lag, ~3 bursts) — a mid-call hop, after the call is established. */
#define WALK_RX_RESYNC_MS 360
static int walk_slow(int lead_ms, int rule, int *offset_ms){
    uint32_t tx_ch = 0u, rx_ch = 0u;                         /* 0 = A, 1 = B */
    int rx_deaf_until = -1, differ = 0, tx_at = -1, rx_at = -1, tx_def = 0, rx_def = 0;
    const int tx_first_ms = WALK_TX_LOOP_MS, rx_dlv0 = WALK_RX_DLV_MS;
    for (int t = 0; t < 4000; t += 10) {
        const int start = 1;   /* the whole walk: with the aligned release there is no split even at the release */
        const int edge = t >= lead_ms;
        /* the sender's tick runs from its loop; frames handed over one per slot from then */
        if (t >= tx_first_ms && edge && !tx_ch) {
            const uint32_t sent = (uint32_t)((t - tx_first_ms) / (int)BFH_SLOT_MS) + 1u;
            /* through fh_edge_waits, as fh_hop_tick does: the over is keyed for the whole walk (a call up), so the fixed
             * instant stands */
            const int w = rule && fh_dwell_waits(1, sent, 0, 0, 0);
            const int holds = rule && fh_edge_waits(tx_def, 1, w);
            if (holds) tx_def = 1;                                               /* this edge is deferred */
            if (!(holds && !fh_deferred_due((uint32_t)t, (uint32_t)lead_ms))) { tx_ch = 1u; tx_at = t; }
        }
        /* the receiver's tick runs throughout */
        if (edge && !rx_ch) {
            const int active = t >= rx_dlv0;
            const int home = rule && bfh_rv_rx_window(active ? (uint32_t)rx_dlv0 : 0u, (uint32_t)t);
            const int w = rule && fh_dwell_waits(0, 0u, 1, active, home);
            const int holds = rule && fh_edge_waits(rx_def, active, w);          /* delivering = the call is UP: the instant stands */
            if (holds) rx_def = 1;
            if (!(holds && !fh_deferred_due((uint32_t)t, (uint32_t)lead_ms))) {
                rx_ch = 1u; rx_at = t;
                if (!active) rx_deaf_until = t + WALK_RX_RESYNC_MS;  /* a retune before the first delivery */
            }
        }
        if (start && (tx_ch != rx_ch || t < rx_deaf_until)) differ++;
    }
    if (offset_ms) *offset_ms = (tx_at >= 0 && rx_at >= 0) ? rx_at - tx_at : 99999;
    return differ;
}

/* The edge between two overs, as measured (the one pair missed of 42 at Very Low): the sender is idle at the dwell edge
 * (t = 0: it un-keyed 84 ms before), takes it at once and keys its next over `key_ms` later on the new channel; the
 * receiver has carrier evidence with no call — the false carrier after its own park, from 12 ms before the edge for
 * WALK_BLIP_MS, then the carrier hold (WALK_HOLD_MS) — and no delivery ever. Returns the 10 ms steps of the new over's
 * start (key .. key + its header + first visit) in which the receiver is not on the sender's channel. *land_ms = when it
 * landed. */
#define WALK_BLIP_MS 119        /* the false carrier's length (119-139 ms on every call end's record) */
#define WALK_HOLD_MS 300        /* RADIO_RX_CARRIER_HOLD_MS: evidence counts this long after it */
static int walk_gap(int key_ms, int *land_ms){
    int rx_on_new = 0, rx_def = 0, differ = 0, landed = -1;
    const int busy_from = -12, busy_to = -12 + WALK_BLIP_MS + WALK_HOLD_MS;
    for (int t = 0; t < key_ms + WALK_TX_LOOP_MS + (int)BFH_RV_FIRST_MS; t += 10) {
        if (!rx_on_new) {
            const int busy = t >= busy_from && t < busy_to;                      /* evidence, no delivery: an onset only */
            const int w = fh_dwell_waits(0, 0u, busy, 0, 0);
            const int holds = fh_edge_waits(rx_def, 0, w);                       /* no call is up at any tick of this wait */
            if (holds) rx_def = 1;
            if (!(holds && !fh_deferred_due((uint32_t)t, 0u))) { rx_on_new = 1; landed = t; }
        }
        if (t >= key_ms && !rx_on_new) differ++;                                 /* the sender is on the new channel from the edge */
    }
    if (land_ms) *land_ms = landed;
    return differ;
}

/* The edge in or just after a control over, as measured (2 of 3 failed range-test exchanges of 8): the answerer's report
 * (a control over: WALK_CTL_MS of data bursts, no voice delivery ever) ends at t = 0 at the asker; the dwell edge is at
 * `edge_ms` (negative = inside the report). The report's sender is keyed until t = 0, then un-keyed: it parks on the
 * schedule's channel and keys its next over (the echo) there `reply_ms` later. The receiver is busy with no delivery from
 * the report's onset until WALK_CTL_END_MS after its terminator (its teardown: +333 / +376 ms). Returns the 10 ms steps from
 * the reply's key through its header + first visit in which the receiver is not on the schedule's channel. */
#define WALK_CTL_MS     1100    /* a control over's length on the timelines: 1084-1184 ms */
#define WALK_CTL_END_MS 380     /* the terminator .. the receiver's teardown of a data over */
static int walk_ctl(int edge_ms, int reply_ms, int *land_ms){
    int rx_on_new = 0, rx_def = 0, differ = 0, landed = -1;
    for (int t = -WALK_CTL_MS - 300; t < reply_ms + WALK_TX_LOOP_MS + (int)BFH_RV_FIRST_MS; t += 10) {
        if (t >= edge_ms && !rx_on_new) {
            const int busy = t >= -WALK_CTL_MS - 200 && t < WALK_CTL_END_MS;     /* the report's onset .. its teardown */
            const int w = fh_dwell_waits(0, 0u, busy, 0, 0);                     /* a data over: busy, never a delivery */
            const int holds = fh_edge_waits(rx_def, 0, w);
            if (holds) rx_def = 1;
            if (!(holds && !fh_deferred_due((uint32_t)(t - edge_ms), 0u))) { rx_on_new = 1; landed = t; }
        }
        if (t >= reply_ms && t >= edge_ms && !rx_on_new) differ++;               /* the reply is keyed on the schedule's channel */
    }
    if (land_ms) *land_ms = landed;
    return differ;
}

/* #203: a key just before the dwell edge (the sender's clock; t = 0 at the edge). The key is asked for at -lead_ms (a
 * negative lead = after the edge); under the rule it waits fh_key_edge_wait_ms (+2, as dmr_over does) and keys on the
 * channel the schedule gives then: A before the edge, B from it. Its carrier reaches the receiver lat_ms after the key
 * (measured -13 .. +76 ms, n=58: each radio read from its own landing, so the clocks' skew is in it), and the receiver takes
 * its own edge at skew_ms: it stays on A only with carrier evidence on A by then (fh_dwell_waits: an onset waits), else it
 * moves to B. Returns the ms of the call's start the receiver is not on the sender's channel for: 0 = none, WALK_KEY_LOST =
 * the whole first visit (the call keyed on A, the receiver gone to B — on hardware, the whole over unheard). */
#define WALK_KEY_LOST 100000
static int walk_key(int lead_ms, int lat_ms, int skew_ms, int rule){
    int key = -lead_ms;
    if (rule) { const uint32_t w = fh_key_edge_wait_ms((uint32_t)key, 0u); if (w) key += (int)w + 2; }
    const int on_b = key >= 0, carrier = key + lat_ms;
    const int stays_a = !on_b && carrier <= skew_ms && fh_dwell_waits(0, 0u, 1, 0, 0);
    if (!on_b) return stays_a ? 0 : WALK_KEY_LOST;
    return carrier < skew_ms ? skew_ms - carrier : 0;     /* keyed on B while the receiver was still on A: its start, missed */
}

int main(void){
    /* (1) the first visit stays on home; later visits and no-home follow the schedule */
    CHECK(bfh_rv_khz(0u, 440000u, 441275u) == 440000u, "burst 0 of the call airs on its home");
    CHECK(bfh_rv_khz(BFH_RV_FIRST_BURSTS - 1u, 440000u, 441275u) == 440000u, "the first visit's last burst is still home");
    CHECK(bfh_rv_khz(BFH_RV_FIRST_BURSTS, 440000u, 441275u) == 441275u, "after the first visit: the schedule");
    CHECK(bfh_rv_khz(16u * AESFH_BFH_BURSTS_PER_SF, 440000u, 441275u) == 441275u, "the second visit (superframe 16): the schedule");
    CHECK(bfh_rv_khz(0u, 0u, 441275u) == 441275u, "no home latched: the schedule (the pre-rule behaviour)");
    CHECK(BFH_RV_FIRST_BURSTS == 24u && BFH_RV_FIRST_MS == 1440u, "the first visit = 4 superframes = 24 bursts = 1.44 s");
    /* (1b) #173: the later visits' bursts — what only a receiver on the shared clock hears */
    CHECK(!bfh_rv_later(0u) && !bfh_rv_later(BFH_RV_FIRST_BURSTS - 1u), "#173 the first visit (the call's home) is not counted");
    CHECK(!bfh_rv_later(BFH_RV_FIRST_BURSTS) && !bfh_rv_later(16u * AESFH_BFH_BURSTS_PER_SF - 1u),
          "#173 bursts between visits are keyed on the call, not counted");
    CHECK(bfh_rv_later(16u * AESFH_BFH_BURSTS_PER_SF) && bfh_rv_later(20u * AESFH_BFH_BURSTS_PER_SF - 1u),
          "#173 the second visit (superframes 16-19) is counted, first to last burst");
    CHECK(!bfh_rv_later(20u * AESFH_BFH_BURSTS_PER_SF) && bfh_rv_later(32u * AESFH_BFH_BURSTS_PER_SF),
          "#173 after the second visit: not; the third (superframe 32): counted");
    {   uint32_t n = 0u;
        for (uint32_t b = 0u; b < 300u; b++) n += (uint32_t)bfh_rv_later(b);   /* an 18 s over: 300 bursts */
        CHECK(n == 24u + 24u + 12u, "#173 an 18 s over holds 60 later-visit bursts (visits 2 and 3 whole, 12 of visit 4)");
    }
    /* (2) the receiver's window: open through the onset, closes RV_LEN superframes after the first delivery (and wraps) */
    CHECK(bfh_rv_rx_window(0u, 123456u), "no delivery yet (the onset): the home governs");
    CHECK(bfh_rv_rx_window(1000u, 1000u + BFH_RV_FIRST_MS - 1u), "inside the first visit after the first delivery");
    CHECK(!bfh_rv_rx_window(1000u, 1000u + BFH_RV_FIRST_MS), "the first visit is over");
    CHECK(bfh_rv_rx_window(0xFFFFFF00u, 0x00000100u), "k_ticks wrap inside the window");
    /* (3) the dwell edge waits through a call's start, and only then */
    CHECK(fh_dwell_waits(1, 0u, 0, 0, 0), "our header (nothing handed to the SCT): wait");
    CHECK(fh_dwell_waits(1, 5u, 0, 0, 0), "#26 our first visit (frame 5): wait — slow FH holds it too");
    CHECK(fh_dwell_waits(1, BFH_RV_FIRST_BURSTS - 1u, 0, 0, 0), "#26 the first visit's last frame: still wait");
    CHECK(!fh_dwell_waits(1, BFH_RV_FIRST_BURSTS, 0, 0, 0), "#26 after the first visit: hop (mid-call)");
    CHECK(fh_dwell_waits(0, 0u, 1, 0, 0), "a received onset (busy, no delivery): wait");
    CHECK(fh_dwell_waits(0, 0u, 1, 1, 1), "a received call in its first visit (burst FH): wait");
    CHECK(!fh_dwell_waits(0, 0u, 1, 1, 0), "a received call after its first visit: hop");
    CHECK(!fh_dwell_waits(0, 0u, 0, 0, 0), "idle: hop (the schedule)");
    /* (3d) #200: the kept call picked up again after its follow expired is in a LATER visit, whose channel moves with the
     *      schedule at the edge (bfh_rv_khz): its sender does not wait. Its home never governs (bfh_home_now: rx_home 0),
     *      and it does not hold a deferred edge (fh_call_up) — s_p200a, held like a new call: 3/3 lost to the next visit.
     *      Its ONSET still waits: until a decoded burst says which call it is, it may be a new over keyed just before the
     *      edge — s_f200a, an onset that did not wait: a new over's header lost 2 times of 3. */
    CHECK(fh_dwell_waits(0, 0u, 1, 0, 0), "#200 a presumed return's onset (busy, no delivery yet) waits like any onset");
    CHECK(!fh_dwell_waits(0, 0u, 1, 1, 0), "#200 a presumed return delivering, no home: the edge does not wait now");
    CHECK(fh_call_up(1, 0, 0) && fh_call_up(1, 1, 1), "#200 our own over is a call up, whatever we heard before it");
    CHECK(fh_call_up(0, 1, 0), "#200 a received new call delivering is a call up: its deferral holds to the instant");
    CHECK(!fh_call_up(0, 1, 1), "#200 the kept call's return delivering is NOT a call up: its sender did not defer");
    CHECK(!fh_call_up(0, 0, 0) && !fh_call_up(0, 0, 1), "#200 nothing delivering, nothing keyed: no call up");
    /* the two together, as fh_hop_tick asks them: an edge deferred in a presumed return's onset */
    CHECK(fh_edge_waits(0, fh_call_up(0, 0, 1), fh_dwell_waits(0, 0u, 1, 0, 0)),
          "#200 an edge inside a presumed return's onset waits (it may be a new over's header)");
    CHECK(!fh_edge_waits(1, fh_call_up(0, 1, 1), fh_dwell_waits(0, 0u, 1, 1, 0)),
          "#200 ...and is let go at the return's first delivery, not held to edge + FH_EDGE_DEFER_MS");
    CHECK(fh_edge_waits(1, fh_call_up(0, 1, 0), fh_dwell_waits(0, 0u, 1, 1, 1)),
          "#200 ...while a new call's (the header made it one) keeps its first-visit hold");
    CHECK(fh_edge_waits(1, fh_call_up(0, 1, 0), fh_dwell_waits(0, 0u, 1, 1, 0)),
          "#200 ...and its deferral, after the first visit, holds to the instant like any call up");
    /* (3a) the free-wheel gap histogram's buckets: 1..6 one each, 7-8, 9-11, 12-16, >16 */
    CHECK(bfh_gap_bucket(1u) == 0u && bfh_gap_bucket(6u) == 5u, "#30 one bucket per lost burst up to 6");
    CHECK(bfh_gap_bucket(7u) == 6u && bfh_gap_bucket(8u) == 6u, "#30 7-8 lost share a bucket");
    CHECK(bfh_gap_bucket(16u) == 8u, "#30 a gap of 16 lost (the 1 s free-wheel's reach) is the last bounded bucket");
    CHECK(bfh_gap_bucket(17u) == BFH_GAP_NB - 1u && bfh_gap_bucket(100000u) == BFH_GAP_NB - 1u, "#30 longer gaps land in the last bucket");
    /* (3b) a deferred edge is due at the same clock instant on both radios, and only then (wrap-safe) */
    CHECK(!fh_deferred_due(1000u + FH_EDGE_DEFER_MS - 1u, 1000u), "#26 a deferred edge waits until edge + FH_EDGE_DEFER_MS");
    CHECK(fh_deferred_due(1000u + FH_EDGE_DEFER_MS, 1000u), "#26 ...and is taken then");
    CHECK(fh_deferred_due(0x00000100u, 0x00000100u - FH_EDGE_DEFER_MS), "#26 across the 2^32 ms wrap");
    CHECK(FH_EDGE_DEFER_MS > (uint32_t)(300 + 460) + BFH_RV_FIRST_MS, "#26 the deferral outlasts either side's call-start window");
    /* (3c) a deferred edge waits for the fixed instant only while a call is up */
    CHECK(fh_edge_waits(0, 0, 1) && fh_edge_waits(0, 1, 1), "#90 an edge that waits now is waited, deferred before or not");
    CHECK(fh_edge_waits(1, 1, 0), "#26 deferred and the call still up: it waits for the instant after this radio's own hold has ended");
    CHECK(!fh_edge_waits(1, 0, 0), "#90 deferred, and no call up and nothing holding it: taken now");
    CHECK(fh_edge_waits(1, 0, 1), "#90 deferred for an onset (or a data over) that still holds it: waits");
    CHECK(!fh_edge_waits(0, 0, 0) && !fh_edge_waits(0, 1, 0), "an edge nothing waits for is taken (idle, or mid-call past the first visit)");
    {   /* the measured shape: the receiver lands when its false carrier's evidence lapses, not at edge + FH_EDGE_DEFER_MS */
        int land = -1;
        const int d_quick = walk_gap(16, &land);            /* the bench's 150 ms re-key: keyed 16 ms after the sender's landing */
        CHECK(land >= 0 && land <= -12 + WALK_BLIP_MS + WALK_HOLD_MS + 10, "#90 the receiver lands when the false carrier's evidence ends");
        CHECK(land < (int)FH_EDGE_DEFER_MS / 4, "#90 ...far sooner than the fixed instant (it sat 2869 ms on hardware)");
        CHECK(d_quick * 10 <= WALK_BLIP_MS + WALK_HOLD_MS, "#90 a re-key 16 ms after the edge: the receiver is late by the evidence's hold at most");
        CHECK(walk_gap(600, 0) == 0 && walk_gap(1500, 0) == 0 && walk_gap(2800, 0) == 0,
              "#90 a re-key 0.6 - 2.8 s after the edge (a hand on the button): the receiver is already there");
        /* the range test's two: the edge 607 ms before the report's end, and 74 ms after it; the echo keyed ~850 ms after */
        int l1 = -1, l2 = -1;
        CHECK(walk_ctl(-607, 850, &l1) == 0 && walk_ctl(74, 850, &l2) == 0,
              "#90 an edge in or just after a control over: the receiver is on the schedule's channel when the reply is keyed");
        CHECK(l1 >= 0 && l1 <= WALK_CTL_END_MS + 10 && l2 >= 0 && l2 <= WALK_CTL_END_MS + 10,
              "#90 ...it lands when the control over's teardown ends its wait (it landed 2263 / 2929 ms after the terminator on hardware)");
        CHECK(walk_ctl(-607, 300, 0) * 10 <= WALK_CTL_END_MS, "#90 a reply only 300 ms after the control over: late by the teardown at most");
        CHECK(walk_ctl(-3000, 850, 0) == 0 && walk_ctl(3000, 850, 0) == 0, "an edge far from the control over: no split (the control)");
    }
    /* (4) the scenario: an edge inside the call's start keeps both radios on one channel under the rule — and splits them
     * without it (the defect, provoked) */
    int bad = 0, provoked = 0;
    for (int lead = 0; lead <= 600; lead += 30) {
        bad += walk(lead, 1);
        if (walk(lead, 0)) provoked++;
    }
    CHECK(bad == 0, "the rule: sender and receiver never on different channels through the call's start");
    CHECK(provoked > 0, "the pre-rule code splits them for some lead (the scenario provokes the defect)");
    CHECK(walk(4000, 0) == 0 && walk(4000, 1) == 0, "an edge far from the call's start: no split either way (the control)");
    /* (5) slow FH: the same window on both sides keeps the call's start whole; without the rule it does not */
    int sbad = 0, sprov = 0, worst = 0;
    for (int lead = 0; lead <= 600; lead += 30) {
        int off = 0;
        sbad += walk_slow(lead, 1, &off);
        if (off > worst) worst = off;
        if (walk_slow(lead, 0, 0)) sprov++;
    }
    CHECK(worst <= (int)BFH_SLOT_MS, "#26 both radios take the deferred edge at the same instant (within one 10 ms step + a slot)");
    CHECK(sbad == 0, "#26 slow FH under the rule: the receiver never retunes before its first delivery, never off the sender's channel");
    CHECK(sprov > 0, "#26 slow FH under the pre-rule code: a retune inside the onset (the scenario provokes the defect)");
    /* (6) #203: a key just before the edge waits for it, and keys where the receiver will be */
    CHECK(fh_key_edge_wait_ms(1000u, 1000u) == 0u, "#203 a key AT the edge: no wait (the schedule already gives the next dwell)");
    CHECK(fh_key_edge_wait_ms(999u, 1000u) == 1u && fh_key_edge_wait_ms(1000u - FH_KEY_EDGE_GUARD_MS, 1000u) == FH_KEY_EDGE_GUARD_MS,
          "#203 1 ms before, and the guard's full width before: wait to the edge");
    CHECK(fh_key_edge_wait_ms(1000u - FH_KEY_EDGE_GUARD_MS - 1u, 1000u) == 0u, "#203 farther than the guard: key now");
    CHECK(fh_key_edge_wait_ms(1010u, 1000u) == 0u && fh_key_edge_wait_ms(1000u + FH_KEY_EDGE_GUARD_MS, 1000u) == 0u,
          "#203 a key after the edge never waits (the next edge is a dwell away)");
    CHECK(fh_key_edge_wait_ms(0xFFFFFFF0u, 0x00000010u) == 0x20u && fh_key_edge_wait_ms(0x00000010u, 0xFFFFFFF0u) == 0u,
          "#203 the wrapping ms clock: 32 ms before an edge across the wrap waits 32; 32 ms after it, none");
    {   int rbad = 0, rworst = 0, prov = 0;
        static const int lat[] = { -13, 0, 30, 76 }, skew[] = { -50, 0, 50 };
        for (int li = 0; li < 4; li++) for (int si = 0; si < 3; si++) {
            const int at_edge = walk_key(0, lat[li], skew[si], 1);           /* a key AT the edge: what the rule maps to */
            for (int lead = -300; lead <= 400; lead++) {
                const int r = walk_key(lead, lat[li], skew[si], 1);
                if (r == WALK_KEY_LOST || r > at_edge) rbad++;
                if (r > rworst) rworst = r;
                if (walk_key(lead, lat[li], skew[si], 0) == WALK_KEY_LOST) prov++;
            }
        }
        CHECK(rbad == 0, "#203 the rule: no key in -300 .. +400 ms of the edge loses its call, nor more of its start than a key at the edge");
        CHECK(rworst <= 63, "#203 ...at most the clocks' skew less the shortest latency (50 + 13 ms, a key at the edge today)");
        CHECK(prov > 0, "#203 without the rule a key just before the edge loses the whole call (the scenario provokes the defect)");
        CHECK(walk_key(36, 71, 0, 0) == WALK_KEY_LOST && walk_key(36, 71, 0, 1) == 0,
              "#203 the hardware case (s_f202c: key 36 ms before the edge, the receiver's landing 35 ms after the key): lost, then whole");
        CHECK(walk_key(2000, 76, 50, 0) == 0 && walk_key(2000, 76, 50, 1) == 0, "#203 a key far from the edge: whole either way (the control)");
    }
    printf("bfhrvhost: %s\n", fails ? "FAIL" : "PASS");
    return fails ? 1 : 0;
}

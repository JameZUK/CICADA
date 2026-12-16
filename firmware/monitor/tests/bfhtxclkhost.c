/* bfhtxclkhost — the TX burst clock (bfh_txclk.h) replayed against relay-edge sequences measured on hardware (`hop burst`
 * traces + HackRF air), plus its edge cases. The glue below is bfh_tx_tick's, line for line (mode_dmr.inc.c;
 * check_fh_timing rule 14 holds that text): an edge -> bfh_txclk_on_cadence -> accept (anchor, retune 12 ms later for
 * sent - 2) or count it stray; no edge -> bfh_txclk_wheel -> a retune from the slot's virtual edge for the anchor's burst
 * + m. Time is in 0.1 ms units. A burst occupies [edge + 29.0, edge + 57.9] ms of its slot's regular edge (measured: retune
 * at edge + 16.6 lands 12.7 ms before the burst; bursts 28.9 ms).
 * Each terminator scenario is also run through an older rule (every edge a trigger) and must fail there: the scenario
 * provokes the defect, so its passing under the current rule means something.
 * The loop does not pass every 1 ms on the radio: it passes when the SCT sends a record (chan_d_recv blocks until one
 * comes), and once the SCT has the terminator, the record ~16 ms after a regular edge — the pass that runs the retune —
 * is itself the stray request. Scenarios 8 and 9 run on that record-paced loop, and under a rule where a stray edge ended
 * its pass (old_rule 2) they must fail as the hardware did (the terminator's retune 32-35 ms after its edge in 19 of 24
 * echoes; on time in 12 of 12 with the current rule). Scenario 10 is the other late retune of those overs: the
 * terminator send's blocking wait — a loop that does not run, which no rule in here can mend. */
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include BFH_TXCLK_SRC

#define MAXE 64
#define MAXR 128
typedef struct { int32_t t; } edge_t;                  /* a relay edge (0.1 ms); its sent burst = its index + 100 */
typedef struct { int32_t t; uint32_t burst; int wheel; } retune_t;
static int fails;

/* the firmware tick, modelled: returns the retunes; old_rule 1 = every edge a trigger, no slot clock (the oldest design);
 * old_rule 2 = a stray edge ends its pass (nothing else in that pass runs) */
static uint32_t g_late;                                 /* tx-late of the last run (bfh_tx_tick's g_bfh_tx_late) */
/* xb: 0 = every hop in-band; 1 = every hop a band change (bfh_txclk_hop_now told so); 2 = a band change under the older
 * rule (waits BFH_TX_HOP_US like an in-band hop). A band change may run only < 20.0 ms after PD0's fall
 * (rf_xband_slot_ok); refused, it stays due. fo: PD0 falls fo (0.1 ms) before each edge — measured per over: the edge came
 * 6-8 ms after the fall in one over (fo = 70) and ~5 ms before it in another (fo = -50). pass_p: 0 = a loop pass every 1 ms;
 * else passes only at the slot's edge + {0, pass_p, 30.0, 46.0} ms (measured: ~0, 15-20, 30-35, 45-50). */
static int run(const edge_t *e, int ne, int32_t t_end, int old_rule, int32_t stall_a, int32_t stall_b,
               retune_t *out, uint32_t *offcad_out, int xb, int32_t pass_p, int32_t fo)
{
    g_late = 0;
    uint8_t anch = 0, due = 0, live = 1;                /* live: the over's v3 frames are flowing (the tests start mid-call) */
    int32_t anc_t = 0, due_t = 0, last_e = e[0].t, fall = e[0].t - fo - 600;
    uint32_t wheel = 0, tx_b = 0, offcad = 0;
    int nr = 0, ei = 0, fi = 0;
    for (int32_t now = e[0].t; now <= t_end; now += 10) {
        if (now > stall_a && now < stall_b) continue;   /* the loop is stalled: no pass */
        while (fi < ne && e[fi].t - fo <= now) { fall = e[fi].t - fo; fi++; }   /* PD0's fall, fo before each edge */
        const int edge_now = ei < ne && e[ei].t <= now;
        if (pass_p && !edge_now) { const int32_t ph = now - last_e;
            if (ph != 0 && ph != pass_p && ph != 300 && ph != 460) continue; }   /* not one of the loop's passes */
        if (edge_now) {                                  /* a relay edge: handled in the pass that sees it, at its own time */
            const int32_t te = e[ei].t; const uint32_t sent = (uint32_t)ei + 100u; ei++; last_e = te;
            if (old_rule != 1 && !bfh_txclk_on_cadence(anch, (uint32_t)(te - anc_t) / 10u)) {
                offcad++;
                if (old_rule == 2) continue;              /* the old rule 2: the stray's pass did nothing more */
            } else {                                      /* a stray moves nothing and ends nothing: the pass goes on */
                if (due) g_late++;                        /* the last retune never found a loop pass in time */
                due = 1; due_t = te; tx_b = sent; anch = 1; anc_t = te; wheel = 0;
            }
            /* no `continue`: this pass decides, as bfh_tx_tick's edge branch falls through */
        }
        if (old_rule != 1 && !due && anch && live) {
            const uint32_t m = bfh_txclk_wheel((uint32_t)(now - anc_t) / 10u, &wheel);
            if (m) { due = 2; due_t = anc_t + (int32_t)(m * BFH_SLOT_MS * 10u); }
        }
        if (!due || !bfh_txclk_hop_now(xb == 1, (uint32_t)(now - due_t) * 100u)) continue;
        if (xb && now - fall >= 200) continue;           /* outside the band change's off-slot window: refused, still due */
        if (nr < MAXR) { out[nr].t = now; out[nr].burst = tx_b - 2u + wheel; out[nr].wheel = due == 2; nr++; }
        due = 0;
    }
    if (offcad_out) *offcad_out = offcad;
    return nr;
}

/* a retune inside [slot_edge + 29.0, slot_edge + 57.9] for any of the given slot edges (0.1 ms) */
static int inside(const retune_t *r, int nr, const int32_t *slots, int ns)
{
    for (int i = 0; i < nr; i++)
        for (int s = 0; s < ns; s++)
            if (r[i].t >= slots[s] + 290 && r[i].t <= slots[s] + 579) return 1;
    return 0;
}
/* the burst the transmitter is tuned for when the burst of slot edge `slot` starts (the last retune before it), or -1 */
static int64_t tuned_at(const retune_t *r, int nr, int32_t slot)
{
    int64_t b = -1;
    for (int i = 0; i < nr; i++) if (r[i].t < slot + 290) b = r[i].burst;
    return b;
}
static void ok(const char *name, int cond) { if (!cond) { printf("FAIL %s\n", name); fails++; } }

int main(void)
{
    edge_t e[MAXE]; retune_t r[MAXR]; int ne, nr; uint32_t off;

    /* 1. MID-CALL, the measured spacings (56.4 .. 61.7 ms) and a 2-slot gap (a same-channel burst: -959.9 -> -840.1 = 119.8) */
    static const int32_t sp[] = { 600, 564, 617, 603, 598, 600, 1198, 601, 600, 599, 617, 564, 600 };
    ne = 0; e[ne++].t = 0;
    for (unsigned i = 0; i < sizeof sp / sizeof sp[0]; i++) { e[ne].t = e[ne - 1].t + sp[i]; ne++; }
    nr = run(e, ne, e[ne - 1].t + 200, 0, 0, 0, r, &off, 0, 0, 0);
    int wh = 0; for (int i = 0; i < nr; i++) wh += r[i].wheel;
    ok("mid-call: every measured edge is a slot edge (0 stray)", off == 0);
    ok("mid-call: the slot clock hops only for the 2-slot gap's missing slot", wh == 1);
    ok("mid-call: one retune per edge (+1 for the gap)", nr == ne + 1);
    ok("mid-call: no edge finds a retune still due (tx-late 0; an edge 1.7 ms past a slot boundary is not late)", g_late == 0);
    { int good = 1; for (int i = 0; i < nr; i++) if (!r[i].wheel) { int k = -1;
        for (int j = 0; j < ne; j++) if (e[j].t <= r[i].t - 120 && e[j].t > r[i].t - 140) k = j;
        if (k < 0 || r[i].burst != (uint32_t)k + 100u - 2u) good = 0; }
      ok("mid-call: each edge's retune comes 12-13 ms later, for its sent burst - 2", good); }
    { int32_t sl[MAXE]; for (int i = 0; i < ne; i++) sl[i] = e[i].t;
      ok("mid-call: no retune inside a burst", !inside(r, nr, sl, ne)); }

    /* 2. The extra edge (measured): regular edges to +1.7, a stray one at +19.9 (= 18.2 ms after) */
    ne = 0; for (int i = 0; i < 10; i++) e[ne++].t = 17 - 600 * (9 - i);   /* ..., -58.3, +1.7 ms */
    e[ne++].t = 199;
    { const int32_t term = e[9].t;                     /* the terminator airs in the slot of the last regular edge */
      nr = run(e, ne, 6000, 0, 0, 0, r, &off, 0, 0, 0);
      ok("extra edge: counted stray", off == 1);
      ok("extra edge: no retune inside the terminator", !inside(r, nr, &term, 1));
      ok("extra edge: the terminator's slot is tuned for the last regular edge's burst (sent - 2)", tuned_at(r, nr, term) == 9 + 100 - 2);
      nr = run(e, ne, 6000, 1, 0, 0, r, NULL, 0, 0, 0);
      ok("extra edge: the OLD rule retunes inside the terminator (the scenario provokes the defect)", inside(r, nr, &term, 1)); }

    /* 3. The late edge (measured): regular edges to +240.1, the one due at +300 never comes, one arrives at +319.9 */
    ne = 0; for (int i = 0; i < 6; i++) e[ne++].t = 37 + 600 * i;   /* +3.7 ... +303.7 ms (measured: +3.7 .. +240.1, regular) */
    { const int32_t last = e[ne - 1].t, term = last + 600;          /* the terminator's slot: the next on the cadence */
      e[ne++].t = last + 798;                                         /* 79.8 ms after the anchor: 19.8 ms late */
      nr = run(e, ne, last + 3000, 0, 0, 0, r, &off, 0, 0, 0);
      ok("late edge: counted stray", off == 1);
      ok("late edge: no retune inside the terminator", !inside(r, nr, &term, 1));
      ok("late edge: the slot clock tunes the terminator's slot for the anchor's burst + 1", tuned_at(r, nr, term) == (5 + 100 - 2) + 1);
      nr = run(e, ne, last + 3000, 1, 0, 0, r, NULL, 0, 0, 0);
      ok("late edge: the OLD rule retunes inside the terminator (the scenario provokes the defect)", inside(r, nr, &term, 1)); }

    /* 4. A STALLED LOOP: the slot clock noticed 26 ms (past BFH_TX_WHEEL_LATE_MS, the burst 3 ms off) and 35 ms (inside the
     *    burst) into a missing slot must SKIP that slot — no retune for it at all — and the next edge is a slot edge again */
    for (int st = 0; st < 2; st++) {
      ne = 0; for (int i = 0; i < 4; i++) e[ne++].t = 600 * i;
      const int32_t last = e[ne - 1].t, slot = last + 600, resume = last + (st ? 950 : 860);
      e[ne++].t = last + 1200;                                        /* the edge after the missing one */
      nr = run(e, ne, last + 1400, 0, last + 700, resume, r, &off, 0, 0, 0);
      int w = 0; for (int i = 0; i < nr; i++) w += r[i].wheel;
      ok(st ? "stalled loop (35 ms): no retune inside the missing slot's burst" : "stalled loop (26 ms): the slot is skipped, no retune for it",
         st ? !inside(r, nr, &slot, 1) : w == 0);
      ok("stalled loop: the next edge is a slot edge again", off == 0);
    }

    /* 5. THE HORIZON + ONE HOP PER SLOT: edges stop; the clock hops once per slot, for slots 1..16 (<= 1000 ms), then gives up */
    ne = 0; e[ne++].t = 0;
    nr = run(e, ne, 30000, 0, 0, 0, r, &off, 0, 0, 0);
    { int w = 0, dup = 0; for (int i = 0; i < nr; i++) if (r[i].wheel) { w++;
        for (int j = 0; j < i; j++) if (r[j].wheel && r[j].burst == r[i].burst) dup = 1; }
      ok("horizon: exactly 16 slot-clock hops after the last edge (<= BFH_FREEWHEEL_MS)", w == 16);
      ok("horizon: never twice for one slot", !dup);
      ok("horizon: the k-th hop is for the anchor's burst + k", nr == 17 && r[16].burst == 100u - 2u + 16u); }

    /* 6. THE OVER'S FIRST EDGE anchors wherever it falls (no anchor yet) */
    ne = 0; e[ne++].t = 12345; e[ne++].t = 12345 + 600;
    nr = run(e, ne, 12345 + 800, 0, 0, 0, r, &off, 0, 0, 0);
    ok("first edge: anchors, and the next on the cadence is a slot edge", off == 0 && nr == 2);

    /* 7. A band change on the measured pass cadence, in both measured phases. Edges every 60 ms; the loop passes at
     *    edge + 0 / 16 / 30 / 46 ms (the measured 16.6); every due hop is a band change, allowed only < 20 ms after PD0's
     *    fall. Bad phase (fo = 70: the edge 7 ms after the fall): the 16 ms pass is fall + 23 — the older rule must lose
     *    every crossing; the rule takes each in its edge's own pass (fall + 7). Good phase (fo = -50: the fall 5 ms after
     *    the edge): the edge pass is in our burst (refused), the 16 ms pass is fall + 11 — both rules take every crossing
     *    there. An in-band hop on the same cadence still waits for the 16 ms pass in both. */
    ne = 0; for (int i = 0; i < 20; i++) e[ne++].t = 600 * i;
    for (int ph = 0; ph < 2; ph++) {
      const int32_t fo = ph ? 70 : -50, P = 160;
      const char *nm = ph ? "#467 BAD phase" : "#467 GOOD phase";
      char t[160];
      nr = run(e, ne, e[ne - 1].t + 400, 0, 0, 0, r, &off, 2, P, fo);
      snprintf(t, sizeof t, ph ? "%s: the pre-#467 rule loses EVERY crossing (the scenario provokes the defect)"
                               : "%s: the pre-#467 rule takes every crossing at the 16 ms pass", nm);
      ok(t, ph ? (nr == 0 && g_late == (uint32_t)ne - 1u) : (nr == ne && g_late == 0));
      nr = run(e, ne, e[ne - 1].t + 400, 0, 0, 0, r, &off, 1, P, fo);
      { int at_want = 1, inwin = 1; for (int i = 0; i < nr; i++) { int k = -1;
          for (int j = 0; j < ne; j++) if (e[j].t <= r[i].t && r[i].t - e[j].t < 600) k = j;
          if (k < 0 || r[i].t - e[k].t != (ph ? 0 : P)) at_want = 0;
          int32_t f = -1000000; for (int j = 0; j < ne; j++) if (e[j].t - fo <= r[i].t) f = e[j].t - fo;
          if (r[i].t - f >= 200) inwin = 0; }
        snprintf(t, sizeof t, "%s: every crossing taken (tx-late 0)", nm); ok(t, nr == ne && g_late == 0);
        snprintf(t, sizeof t, ph ? "%s: each crossing runs in its edge's own pass" : "%s: each crossing runs at the 16 ms pass "
                 "(the edge pass is in our burst)", nm); ok(t, at_want);
        snprintf(t, sizeof t, "%s: each crossing runs inside its off-slot window (< 20 ms after the fall)", nm); ok(t, inwin); }
      nr = run(e, ne, e[ne - 1].t + 400, 0, 0, 0, r, &off, 0, P, fo);
      { int waited = 1; for (int i = 0; i < nr; i++) { int k = -1;
          for (int j = 0; j < ne; j++) if (e[j].t <= r[i].t && r[i].t - e[j].t < 600) k = j;
          if (k < 0 || r[i].t - e[k].t != P) waited = 0; }
        snprintf(t, sizeof t, "%s: an in-band hop still waits for the 16 ms pass", nm); ok(t, nr == ne && waited && g_late == 0); }
    }

    /* 8. The stray request is the retune's own pass (measured, 19 of 24 echoes: `hop burst` strays 14-20 ms after the
     *    regular edge of the terminator's slot — the SCT has the terminator by then — and that slot's retune 32-35 ms after
     *    its edge; where the stray came after the retune's pass the retune ran at 17-19 ms). The loop passes on the SCT's
     *    records only: at each edge, and at edge + 16 / 30 / 46 ms. Regular edges every 60 ms; in the last two slots the
     *    record at +16.0 ms is a stray edge (and one more 2 ms on in the last, as measured in the terminator's slot — the
     *    slot before it is given one too: the rule may not depend on which slot). The last slot's burst is the terminator.
     *    The 60-62 ms late retunes of the same overs are not a stray's doing (scenario 10). */
    ne = 0; for (int i = 0; i < 8; i++) e[ne++].t = 600 * i;          /* regular edges 0 .. 420.0 ms */
    { const int32_t prev = e[6].t, last = e[7].t;
      /* the edges in time order: ..., 360.0, [376.0], 420.0, [436.0], [438.0] */
      e[7].t = prev + 160; e[ne++].t = last; e[ne++].t = last + 160; e[ne++].t = last + 180;
      const int32_t sl[2] = { prev, last };
      nr = run(e, ne, last + 1500, 0, 0, 0, r, &off, 0, 160, 0);
      ok("#30 stray on the retune's pass: three strays counted", off == 3);
      ok("#30 stray on the retune's pass: no retune inside the last two bursts (the terminator's included)", !inside(r, nr, sl, 2));
      { int at16 = 0; for (int i = 0; i < nr; i++) if (r[i].t == prev + 160 || r[i].t == last + 160) at16++;
        ok("#30 stray on the retune's pass: both retunes run IN the stray's pass, 16 ms after their edge", at16 == 2); }
      ok("#30 stray on the retune's pass: no retune is found still due by the next edge (tx-late 0)", g_late == 0);
      /* the regular edges are indices 0..6 and 8 (index 7 is the first stray): the retune for index 6 is sent - 2 */
      ok("#30 stray on the retune's pass: the terminator's slot is tuned for its own edge's burst", tuned_at(r, nr, last) == 8 + 100 - 2);
      nr = run(e, ne, last + 1500, 2, 0, 0, r, NULL, 0, 160, 0);
      ok("#30 stray on the retune's pass: the pre-#30 rule retunes INSIDE those bursts (the scenario provokes the defect)",
         inside(r, nr, sl, 2)); }

    /* 9. The late edge on the record-paced loop (scenario 3's edges): the edge due at +60 comes 19.8 ms late and no record
     *    comes before it, so its own pass is the first one the slot clock gets. The pass must run the clock (the slot is
     *    19.8 ms old: inside BFH_TX_WHEEL_LATE_MS) and retune for the anchor's burst + 1, 9 ms before the terminator. Under
     *    old rule 2 that pass ended at the stray, and the next one came too late to hop at all. */
    ne = 0; for (int i = 0; i < 6; i++) e[ne++].t = 37 + 600 * i;
    { const int32_t last = e[ne - 1].t, term = last + 600;
      e[ne++].t = last + 798;
      nr = run(e, ne, last + 3000, 0, 0, 0, r, &off, 0, 160, 0);
      ok("#30 late edge, record-paced: counted stray", off == 1);
      ok("#30 late edge, record-paced: no retune inside the terminator", !inside(r, nr, &term, 1));
      ok("#30 late edge, record-paced: the slot clock tunes the terminator's slot for the anchor's burst + 1",
         tuned_at(r, nr, term) == (5 + 100 - 2) + 1);
      nr = run(e, ne, last + 3000, 2, 0, 0, r, NULL, 0, 160, 0);
      ok("#30 late edge, record-paced: under the pre-#30 rule the terminator's slot is NOT tuned for it (the scenario provokes "
         "the defect)", tuned_at(r, nr, term) != (5 + 100 - 2) + 1 || inside(r, nr, &term, 1)); }

    /* 10. The terminator send's blocking wait (measured with `hw txlast` beside the retune trace: the release hold ended
     *     1.9 ms after a relay edge, `sct_wait_drain("dterm")` then held the loop 58.0 ms, and that edge's retune ran
     *     61.6 ms after it — its burst aired whole on the previous burst's channel, in 21 of 24 and 11 of 12 echoes on two
     *     builds). A loop that does not run cannot hop: with the block, the burst after that edge is still tuned for the
     *     burst before it, under every rule here (the scenario provokes the defect). The fix is not in this clock: a voice
     *     over still on the air no longer blocks there (dmr_drv_tx_unkey; check_burst_route rule 6e holds it) — and with
     *     no block every burst is tuned for its own edge. */
    ne = 0; for (int i = 0; i < 8; i++) e[ne++].t = 600 * i;
    { const int32_t E = e[5].t;
      nr = run(e, ne, e[ne - 1].t + 400, 0, E + 19, E + 599, r, &off, 0, 160, 0);
      ok("#30 blocking send: with the 58 ms block the burst after that edge is tuned for the burst BEFORE it (the scenario "
         "provokes the defect)", tuned_at(r, nr, E) == 4 + 100 - 2);
      nr = run(e, ne, e[ne - 1].t + 400, 0, 0, 0, r, &off, 0, 160, 0);
      { int own = 1; for (int i = 0; i < ne; i++) if (tuned_at(r, nr, e[i].t) != i + 100 - 2) own = 0;
        ok("#30 blocking send: with no block every burst is tuned for its own edge (tx-late 0)", own && g_late == 0); } }

    /* 11. The receiver's follow (#70, bfh_rx_follow). Measured before the change (s_f70a, 2026-12-13): a 300 ms or 1.5 s
     *     mid-call fade cost 168 sub-frames (3.4 s) or 447 (8.9 s) — the wait for the sender's next rendezvous visit,
     *     whatever the fade's length. A fade must be followed past the old 1 s free-wheel; a heard terminator still parks
     *     at once; the follow ends. (Hopping > Carrier Park, which parked on the loss at once, was retired 2026-12-14.) */
    ok("#70 a terminator parks at once", bfh_rx_follow(1, 0) == BFH_FW_TERM);
    ok("#70 a terminator parks at once, whatever the time", bfh_rx_follow(1, 5000) == BFH_FW_TERM);
    ok("#70 a fresh loss is followed (no park on the carrier lost)", bfh_rx_follow(0, 10) == BFH_FW_FOLLOW);
    ok("#70 the measured 300 ms fade is followed", bfh_rx_follow(0, 300 + 120) == BFH_FW_FOLLOW);
    ok("#70 the measured 1.5 s fade is followed (the old 1 s free-wheel parked it)", bfh_rx_follow(0, 1500 + 120) == BFH_FW_FOLLOW);
    ok("#70 the follow runs to its window", bfh_rx_follow(0, BFH_RX_FOLLOW_MS) == BFH_FW_FOLLOW);
    ok("#70 the follow ends past its window", bfh_rx_follow(0, BFH_RX_FOLLOW_MS + 1u) == BFH_FW_EXPIRED);
    ok("#70 the follow ends long after (the deliveries just stopped)", bfh_rx_follow(0, 10000) == BFH_FW_EXPIRED);
    ok("#70 the window parks in time for a re-key's first visit (header + 1.44 s from a re-key <= 1 s after the un-key)",
       BFH_RX_FOLLOW_MS <= 1000u + 1440u);

    /* 12. The kept clock (#189, bfh_rx_kept_iv). A follow that expired keeps (IV, sub owed next, last delivery); a clean
     *     window completing el ms later is that call's if its IV is the predicted superframe +-1, in the same over.
     *     Measured case (s_r189c PL1080, 2026-12-15): the fade began at burst 51 of the over, so the last delivery was
     *     burst 50 (superframe 8, its sub-frames 6-8: sub 9 owed next); the receiver re-entered the rendezvous visit at
     *     burst 111, and the visit's one complete superframe (bursts 114-119, superframe 19) completed with burst 119's
     *     delivery, (119 - 50) x 60 = 4140 ms later. With the 2-of-2 alone the call was lost to the next visit 4/4. */
    {   const uint32_t ov = 0x00013000u;                                   /* role 0, over 0x13, superframe 0 */
        ok("#189 the measured PL1080 re-entry: superframe 19 is the kept call's", bfh_rx_kept_iv(ov + 8u, 9u, 4140u, ov + 19u));
        ok("#189 ...and superframe 21 is not (two away)", !bfh_rx_kept_iv(ov + 8u, 9u, 4140u, ov + 21u));
        ok("#189 the superframe in flight, completing on time (sub 6 owed, 12 sub-frames later)", bfh_rx_kept_iv(ov + 5u, 6u, 240u, ov + 5u));
        ok("#189 ...completing 1 ms early by the clock is still that superframe", bfh_rx_kept_iv(ov + 5u, 6u, 239u, ov + 5u));
        /* superframe s (kept: superframe 5, sub 6 owed) completes 240 + 360 (s - 5) ms after the last delivery */
        ok("#189 a completion seen 400 ms early (a late last delivery) is still its superframe", bfh_rx_kept_iv(ov + 5u, 6u, 960u - 400u, ov + 7u));
        ok("#189 a completion seen 400 ms late is still its superframe", bfh_rx_kept_iv(ov + 5u, 6u, 600u + 400u, ov + 6u));
        ok("#189 a completion seen 600 ms late is refused (outside +-540 ms)", !bfh_rx_kept_iv(ov + 5u, 6u, 240u + 600u, ov + 5u));
        ok("#189 a completion seen 600 ms early is refused", !bfh_rx_kept_iv(ov + 5u, 6u, 960u - 600u, ov + 7u));
        ok("#189 one superframe either side is accepted (jitter, the boundary)", bfh_rx_kept_iv(ov + 5u, 6u, 600u, ov + 5u)
           && bfh_rx_kept_iv(ov + 5u, 6u, 600u, ov + 6u) && bfh_rx_kept_iv(ov + 5u, 6u, 600u, ov + 7u));
        ok("#189 two superframes either side are refused", !bfh_rx_kept_iv(ov + 5u, 6u, 600u, ov + 4u) && !bfh_rx_kept_iv(ov + 5u, 6u, 600u, ov + 8u));
        ok("#189 a 4 s fade (11 superframes on): superframe 16", bfh_rx_kept_iv(ov + 5u, 6u, 240u + 11u * 360u, ov + 16u)
           && !bfh_rx_kept_iv(ov + 5u, 6u, 240u + 11u * 360u, ov + 14u));
        ok("#189 another over with the predicted superframe count is refused", !bfh_rx_kept_iv(ov + 8u, 9u, 4140u, 0x00014000u + 19u));
        ok("#189 the other role's over is refused", !bfh_rx_kept_iv(ov + 8u, 9u, 4140u, 0x80000000u | (ov + 19u)));
        ok("#189 a prediction past the 12-bit count names nothing (no wrap back onto a low superframe)",
           !bfh_rx_kept_iv(ov + 5u, 6u, 240u + 4096u * 360u, ov + 5u) && !bfh_rx_kept_iv(ov + 5u, 6u, 240u + 4097u * 360u, ov + 6u)); }

    /* 13. #200: could an onset heard now be the kept call coming back (bfh_rx_kept_visit)? Only on one of its rendezvous
     *     visits (+-1 superframe). Same kept call as above: last delivery burst 50 (superframe 8, sub 9 owed); an onset is
     *     heard ~2 slots before its burst's delivery, so burst b's onset comes el = (b - 50) x 60 - 120 ms after the last
     *     delivery. Measured case (s_p200a 2026-12-15): the fade ended at burst 114 (superframe 19), inside the visit of
     *     superframes 16-19 (bursts 96-119); held as a new call, the receiver lost it to the next visit 3/3. */
    {   const uint32_t ov = 0x00013000u;
#define ONSET_EL(b) ((uint32_t)(((b) - 50) * 60 - 120))
        ok("#200 the measured return: an onset at burst 114 could be the kept call", bfh_rx_kept_visit(ov + 8u, 9u, ONSET_EL(114)));
        int all = 1, jit = 1, next = 1, none = 1;
        for (int b = 96; b <= 119; b++) {
            all &= bfh_rx_kept_visit(ov + 8u, 9u, ONSET_EL(b));
            jit &= bfh_rx_kept_visit(ov + 8u, 9u, ONSET_EL(b) + 200u) && bfh_rx_kept_visit(ov + 8u, 9u, ONSET_EL(b) - 200u);
        }
        for (int b = 192; b <= 215; b++) next &= bfh_rx_kept_visit(ov + 8u, 9u, ONSET_EL(b));
        for (int b = 126; b <= 185; b++) none &= !bfh_rx_kept_visit(ov + 8u, 9u, ONSET_EL(b));
        ok("#200 every burst of the visit the fade ends in (96-119)", all);
        ok("#200 ...with 200 ms of onset jitter either way", jit);
        ok("#200 ...and of the visit after that (192-215)", next);
        ok("#200 two superframes off a visit (bursts 126-185) the kept call airs on its own channels: a new call", none);
        ok("#200 two superframes before the visit (burst 84) is a new call's", !bfh_rx_kept_visit(ov + 8u, 9u, ONSET_EL(84)));
        ok("#200 a prediction past the 12-bit count names nothing (superframe 4096 would be a visit mod 16)",
           !bfh_rx_kept_visit(ov + 4090u, 0u, 2400u) && bfh_rx_kept_visit(ov + 4078u, 0u, 2400u));
#undef ONSET_EL
    }

    printf(fails ? "bfhtxclkhost: FAIL\n" : "bfhtxclkhost: PASS — measured mid-call cadence, extra + late terminator edges "
           "(both FAIL the old rule), stalled loop, horizon, first edge, #467 band change on the measured pass cadence "
           "(the pre-#467 rule FAILS the bad over), #30 a stray edge on the retune's own pass and a late edge on the "
           "record-paced loop (both FAIL the pre-#30 rule), #30 the terminator send's 58 ms block (the burst after it is "
           "tuned for the one before; none with no block), #70 the receiver's follow (a fade past the old 1 s is followed, a "
           "terminator still parks at once, the follow ends), #189 the kept clock (the measured PL1080 re-entry, +-1 superframe, "
           "centred, another over refused), #200 the kept call's return (its visits +-1 superframe, a new call off them, no wrap)\n");
    return fails != 0;
}

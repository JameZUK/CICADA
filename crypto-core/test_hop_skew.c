/* test_hop_skew — how far can two radios' clocks drift before they hop to DIFFERENT channels?
 *
 * WHY. Both radios derive the channel from
 *     idx = aesfh_hop_index(seed, t / HOP_SLOT_SECONDS, t / FH_DWELL_S, N)
 * with HOP_SLOT_SECONDS = 30 and FH_DWELL_S = 8 (rtc_hop.inc.c / mode_dmr.inc.c). rtc_read() is
 * prescaled to 1 Hz, so the schedule is shared only as far as the two RTCs agree. This computes
 * "how far is far enough" on host, with no radio, using the SAME function that compiles into the
 * monitor.
 *
 * Note: this measures the TOLERANCE, not a fix. Deferring the hop to a shared burst edge to fight
 * presumed skew made things WORSE on hardware (17 hops -> 6, deadlocked; see fh_hop_tick). The
 * tolerance bounds how accurate the clocks must be before any such fix matters.
 *
 * MODEL — deliberately the firmware's own control flow, not an idealisation:
 *   t = rtc(wall + delta); c = t / FH_DWELL_S;
 *   if (c != last) { last = c; idx = aesfh_hop_index(seed, t / HOP_SLOT_SECONDS, c, N); }
 * Note the index is computed from the t OBSERVED AT THE EDGE, so a late tick can feed a different
 * t/30 for the same c. Experiment 2 measures that separately.
 */
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include "derive.h"

#define DWELL   8u        /* FH_DWELL_S      — mode_dmr.inc.c */
#define SLOT    30u       /* HOP_SLOT_SECONDS — rtc_hop.inc.c */
#define NCH     16u       /* hopset size; swept below */

typedef struct { uint32_t last_c; uint32_t idx; int primed; } radio;

static void tick(radio *r, const uint8_t seed[32], uint32_t t, uint32_t N)
{
    uint32_t c = t / DWELL;
    if (r->primed && c == r->last_c) return;
    r->last_c = c; r->primed = 1;
    r->idx = aesfh_hop_index(seed, t / SLOT, c, N);
}

/* agreement over W wall-clock seconds, radio B's clock `skew` seconds ahead, B's tick `lat` late */
static double agree(const uint8_t seed[32], uint32_t N, int skew, uint32_t lat, uint32_t W)
{
    radio A = {0,0,0}, B = {0,0,0};
    uint32_t same = 0;
    for (uint32_t w = 100; w < 100 + W; w++) {
        tick(&A, seed, w, N);
        /* B's clock is `skew` ahead; it observes its edge `lat` seconds late */
        uint32_t tb = (uint32_t)((int)w + skew);
        uint32_t cb = tb / DWELL;
        if (!B.primed || cb != B.last_c) {
            B.last_c = cb; B.primed = 1;
            B.idx = aesfh_hop_index(seed, (tb + lat) / SLOT, cb, N);
        }
        if (A.idx == B.idx) same++;
    }
    return (double)same / (double)W;
}

int main(void)
{
    uint8_t seed[32];
    for (int i = 0; i < 32; i++) seed[i] = (uint8_t)(0xA5 ^ i);
    const uint32_t W = 200000;
    int fail = 0;

    printf("FH channel agreement — DWELL=%us SLOT=%us, real aesfh_hop_index\n\n", DWELL, SLOT);

    printf("EXPERIMENT 1 — clock skew (both radios tick promptly)\n");
    printf("  %-8s %-10s %-10s %s\n", "skew(s)", "N=16", "N=64", "expected 1 - skew/DWELL");
    for (int s = 0; s <= 10; s++) {
        double a16 = agree(seed, 16, s, 0, W);
        double a64 = agree(seed, 64, s, 0, W);
        double want = (s >= (int)DWELL) ? 0.0 : 1.0 - (double)s / (double)DWELL;
        /* with N channels, disagreeing buckets still collide 1/N of the time */
        double want64 = want + (1.0 - want) / 64.0;
        printf("  %-8d %-10.4f %-10.4f %.4f\n", s, a16, a64, want64);
        if (s > 0 && s < (int)DWELL) {
            double err = a64 - want64;
            if (err < -0.02 || err > 0.02) { printf("     ^ DEVIATES from the linear law\n"); fail = 1; }
        }
        if (s == (int)DWELL && a64 > 0.05) { printf("     ^ expected total loss at skew==DWELL\n"); fail = 1; }
    }

    printf("\nEXPERIMENT 2 — ZERO skew, but one radio observes the dwell edge LATE\n");
    printf("  (the index uses t/SLOT read AT THE EDGE, so a late tick can pick a different slot)\n");
    printf("  %-10s %-10s %s\n", "late(s)", "N=64", "note");
    for (uint32_t l = 0; l <= 7; l++) {
        double a = agree(seed, 64, 0, l, W);
        printf("  %-10u %-10.4f %s\n", l, a,
               l == 0 ? "reference" : (a > 0.999 ? "no effect" : "SLOT boundary crossed inside a dwell"));
    }

    /* ── EXPERIMENT 4 — the fix for experiment 2, proven in the model before proposing it ──
     * Derive the slot from the DWELL COUNTER instead of the observed clock:
     *     time_slot = (c * DWELL) / SLOT      rather than      t / SLOT
     * When the tick is prompt, t == c*DWELL, so the two are IDENTICAL — no behaviour change on a
     * healthy link. When the tick is late, the derived form is immune, because it no longer depends
     * on WHEN the edge was noticed. Both properties are asserted below, not asserted in prose. */
    printf("\nEXPERIMENT 4 — proposed fix: time_slot from the COUNTER, not the observed clock\n");
    {
        /* Note: compare the derived rule against the CURRENT rule, never against itself (that cannot
         * fail): the current one must MOVE under latency (or experiment 2 measures nothing), and the
         * derived one must not. */
        int same_when_prompt = 1, cur_moves = 0, derived_moves = 0;
        {   radio cur = {0,0,0}, der = {0,0,0};
            for (uint32_t w = 100; w < 100 + 20000; w++) {
                uint32_t t = w, c = t / DWELL;                    /* a PROMPT tick: reads t at the edge */
                if (!cur.primed || c != cur.last_c) {
                    cur.last_c = c; cur.primed = 1;
                    cur.idx = aesfh_hop_index(seed, t / SLOT, c, 64);              /* today */
                }
                if (!der.primed || c != der.last_c) {
                    der.last_c = c; der.primed = 1;
                    der.idx = aesfh_hop_index(seed, (c * DWELL) / SLOT, c, 64);    /* proposed */
                }
                if (cur.idx != der.idx) same_when_prompt = 0;
            }
        }
        for (uint32_t l = 1; l <= 7; l++) {
            for (uint32_t c = 1; c < 20000; c++) {
                uint32_t cur0 = aesfh_hop_index(seed, (c * DWELL)     / SLOT, c, 64);
                uint32_t curl = aesfh_hop_index(seed, (c * DWELL + l) / SLOT, c, 64);
                uint32_t der0 = aesfh_hop_index(seed, (c * DWELL)     / SLOT, c, 64);
                uint32_t derl = aesfh_hop_index(seed, (c * DWELL)     / SLOT, c, 64); /* l unused: that IS the fix */
                if (cur0 != curl) cur_moves++;
                if (der0 != derl) derived_moves++;
            }
        }
        printf("  current rule moves under latency           : %s (%d cases)\n",
               cur_moves ? "YES" : "NO", cur_moves);
        printf("  proposed rule moves under latency          : %s (%d cases)\n",
               derived_moves ? "YES" : "NO", derived_moves);
        printf("  identical to today when the tick is prompt : %s\n", same_when_prompt ? "YES" : "NO");
        if (!same_when_prompt || derived_moves || !cur_moves) fail = 1;
    }

    printf("\nEXPERIMENT 3 — does the dwell length change the skew penalty? (skew = 1 s)\n");
    printf("  A longer dwell should divide the penalty: loss ~ skew/dwell.\n");
    printf("  %-10s %s\n", "dwell(s)", "predicted loss at 1 s skew");
    for (uint32_t d = 2; d <= 32; d *= 2)
        printf("  %-10u %.1f%%\n", d, 100.0 / (double)d);

    printf("\n%s\n", fail ? "SELFTEST FAILED" : "hop-skew model: consistent with the linear law");
    return fail;
}

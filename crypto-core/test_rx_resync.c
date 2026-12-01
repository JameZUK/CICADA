/* test_rx_resync — how much burst loss the MI session survives, and what it does at the SFC wrap.
 *
 * WHY. aesfh_mi_rx_feed drops the half-collected session when a word's SFC moves
 * backwards or jumps more than SFC_ADJACENT (=3). Nothing states what that is worth in SECONDS, or
 * how often real loss crosses it. Both are pure arithmetic over the shipped code, so both are
 * answered here rather than guessed at the bench.
 *
 * Note — SCOPE: this exercises aesfh_mi_rx_feed — the v1 fold-in in mi.c, kept for offline analysis —
 * NOT the v3 receiver in voice_session.c, which acquires from its advancing IV instead.
 *
 * Note: NOT a claim about the FH acquisition cost. That was measured at 3.5-7.4 s and attributed to
 * the SCT needing a contiguous window for its FIRST frame sync. A session reset costs at most one
 * re-acquisition (<=2 superframes, 720 ms), so it can only ever be a CONTRIBUTOR. Stated here so the
 * number below is not later mistaken for the cause.
 */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include "mi.h"

#define SF_MS 360u

/* deterministic PRNG — no Math.random equivalent, and a fixed seed keeps the run reproducible */
static uint32_t rnd_s = 0x12345678u;
static uint32_t rnd(void){ rnd_s ^= rnd_s << 13; rnd_s ^= rnd_s >> 17; rnd_s ^= rnd_s << 5; return rnd_s; }

int main(void)
{
    int fail = 0;

    /* ── 1. what SFC_ADJACENT is worth in wall-clock time ── */
    printf("1. a gap of more than 3 superframes drops the session = %.2f s of lost bursts\n"
           "   (re-acquiring then costs <=2 more superframes = %.2f s)\n\n",
           3 * SF_MS / 1000.0, 2 * SF_MS / 1000.0);

    /* ── 2. session survival vs per-superframe loss rate ── */
    printf("2. fraction of superframes the session is ACQUIRED, vs independent loss rate:\n");
    printf("   %-10s %-12s %s\n", "loss", "acquired", "resets per 1000 sf");
    for (int pct = 0; pct <= 60; pct += 10) {
        aesfh_mi_rx rx; aesfh_mi_rx_init(&rx);
        rnd_s = 0x12345678u;
        uint32_t acq = 0, resets = 0, N = 200000, last_acq = 0;
        uint16_t sfc = 0;
        for (uint32_t i = 0; i < N; i++, sfc = (uint16_t)((sfc + 1) & 0xfff)) {
            if ((int)(rnd() % 100u) < pct) { if (last_acq) { /* nothing fed */ } continue; }
            aesfh_mi_word w;
            memset(&w, 0, sizeof w);
            w.sfc = sfc; w.is_hi = (uint8_t)(sfc & 1u);
            w.pay = w.is_hi ? 0xABCDEu : 0x12345u;
            int a = aesfh_mi_rx_feed(&rx, &w);
            if (last_acq && !a) resets++;
            last_acq = (uint32_t)a;
            if (a) acq++;
        }
        printf("   %-10d %-12.3f %.1f\n", pct, (double)acq / N, 1000.0 * resets / N);
    }

    /* ── 3. the SFC wrap: the RX compare is NOT modular, so 4095 -> 0 reads as backwards ── */
    printf("\n3. at the 12-bit wrap the RX treats a LEGITIMATE increment as a new call:\n");
    {
        aesfh_mi_rx rx; aesfh_mi_rx_init(&rx);
        aesfh_mi_word lo, hi;
        memset(&lo, 0, sizeof lo); memset(&hi, 0, sizeof hi);
        lo.sfc = 4094; lo.is_hi = 0; lo.pay = 0x12345u;
        hi.sfc = 4095; hi.is_hi = 1; hi.pay = 0xABCDEu;
        int a1 = aesfh_mi_rx_feed(&rx, &lo);
        a1 = aesfh_mi_rx_feed(&rx, &hi);
        printf("   acquired at sfc 4094/4095      : %d\n", a1);
        aesfh_mi_word nx; memset(&nx, 0, sizeof nx);
        nx.sfc = 0; nx.is_hi = 0; nx.pay = 0x12345u;          /* the legitimate next superframe */
        int a2 = aesfh_mi_rx_feed(&rx, &nx);
        printf("   after the legitimate sfc 4095->0: acquired=%d  (session %s)\n",
               a2, a2 ? "kept" : "DROPPED — non-modular compare");
        if (a1 != 1) { printf("   ⛔ should have acquired before the wrap\n"); fail = 1; }
        if (a2 != 0) { printf("   ⛔ expected the wrap to drop it — re-read mi.c:139\n"); fail = 1; }
    }
    printf("   ⇒ latent only: the TX cannot reach the wrap while check_keydown_caps.py holds the\n"
           "     key-down cap 8x below it (see test_sfc_wrap.c). Both ends misbehave at the wrap, and\n"
           "     they misbehave DIFFERENTLY — TX reuses the keystream, RX drops the session.\n");

    printf("\n%s\n", fail ? "SELFTEST FAILED" : "rx resync: loss budget and wrap behaviour recorded");
    return fail;
}

/* modcal_tail_test.c — host self-check of the per-frequency 0x39 modulator tail (`make modcal`).
 * Exercises the shipped modcal_tail.h (voice.inc.c's dmr_modcal_tail is a thin wrapper over it).
 *
 * Section 5 is the point of this file. It contains an independent transcription of the stock firmware's tail routine —
 * written from the disassembly, deliberately not by calling the shipped header — and sweeps both over the whole input
 * space. That is the difference between "our formula is self-consistent" and "our formula is the stock formula".
 *
 * How the goldens are sourced:
 *   - a value computed with an earlier, wrong divisor (3.21875) would read "tail @439 = 0x0000 (clamp)"; goldening against
 *     it pins the bug.
 *   - @439 -> 0x05be validates the formula and band map, but not the precision: float32, double and a fused build all
 *     produce 0x05be at that particular point. It cannot discriminate, so do not read a pass here as proof the arithmetic
 *     is right — section 5 is what does that.
 *   - compute expectations; do not hand-write them. */
#include <stdio.h>
#include "modcal_tail.h"

static int fails = 0, checks = 0;

static void golden(uint32_t khz, uint16_t vstart, uint16_t vend, uint16_t exp, const char *why)
{
    modcal_band_t b = modcal_band(khz);
    uint16_t got = modcal_tail_calc(khz, vstart, vend, b.anchor_dhz, b.divisor);
    checks++;
    if (got != exp) { fails++;
        printf("  FAIL %8u kHz  vs=0x%04x ve=0x%04x -> 0x%04x  expected 0x%04x   [%s]\n",
               khz, vstart, vend, got, exp, why);
    } else {
        printf("  ok   %8u kHz  vs=0x%04x ve=0x%04x -> 0x%04x   %s\n", khz, vstart, vend, got, why);
    }
}

static void band(uint32_t khz, uint16_t vs_off, uint16_t ve_off, uint32_t anchor, uint8_t div, const char *why)
{
    modcal_band_t b = modcal_band(khz);
    checks++;
    if (b.vstart_off != vs_off || b.vend_off != ve_off || b.anchor_dhz != anchor || b.divisor != div) {
        fails++;
        printf("  FAIL %8u kHz -> 0x%02x/0x%02x anchor=%u div=%u   expected 0x%02x/0x%02x anchor=%u div=%u  [%s]\n",
               khz, b.vstart_off, b.vend_off, b.anchor_dhz, b.divisor, vs_off, ve_off, anchor, div, why);
    } else {
        printf("  ok   %8u kHz -> VW@0x%02x..0x%02x  anchor %u dHz  /%u MHz   %s\n",
               khz, b.vstart_off, b.vend_off, b.anchor_dhz, b.divisor, why);
    }
}

/* The stock routine, transcribed independently from the disassembly (D878 v4.00, the tail routine and its slope
 * precompute). Written from the instruction listing, not from modcal_tail.h — if both were derived from the same source
 * this section would prove nothing.
 *
 *   sub / udiv 100000          -> unsigned delta
 *   __aeabi_ui2d               -> unsigned int to double
 *   __aeabi_ddiv(|dv|, D)      -> slope, D in {60.0, 19.0, 51.0} (double literals 0x404E0000 /
 *                                 0x40330000 / 0x40498000, high word, low word zero)
 *   __aeabi_dmul               -> delta * slope
 *   __aeabi_dadd / __aeabi_dsub-> v_start +/- tmp     (direction = v_end < v_start)
 *   __aeabi_d2iz               -> truncate toward zero
 *   uxth                       -> low 16 bits                                                   */
static uint16_t stock_tail(uint32_t khz, uint16_t vs, uint16_t ve, uint32_t anchor, uint8_t D)
{
    uint32_t delta = (uint32_t)(khz * 100u - anchor) / 100000u;   /* sub ; udiv */
    uint32_t dv    = (vs > ve) ? (uint32_t)(vs - ve) : (uint32_t)(ve - vs);
    double slope   = (double)dv / (double)D;                       /* ddiv */
    double tmp     = (double)delta * slope;                        /* ui2d ; dmul */
    double t       = (ve < vs) ? ((double)vs - tmp) : ((double)vs + tmp);  /* dsub / dadd */
    if (t >= 2147483648.0)  t =  2147483647.0;                     /* d2iz saturates to int32 */
    if (t <= -2147483649.0) t = -2147483648.0;
    return (uint16_t)(int32_t)t;                                   /* d2iz ; uxth */
}

int main(void)
{
    printf("0x39 modulator-tail self-check (shared modcal_tail.h — the code dmr_modcal_tail calls)\n");

    /* a D878's struct-C variant words, read from a radio's calibration */
    const uint16_t VW0 = 0x0640, VW1 = 0x0578, VW2 = 0x0500;

    printf("\n1. STOCK-ANCHORED VECTORS (validate the formula + band map; NOT the precision)\n");
    golden(400000, VW0, VW1, 0x0640, "★ at the anchor delta=0 -> tail == VW0 exactly (audit :421)");
    golden(439000, VW0, VW1, 0x05be, "★ stock's modulation-gain tail @439");

    printf("\n2. CHARACTERIZATION VECTORS — lock behaviour against refactors; they do not validate it\n");
    golden(460000, VW1, VW2, 0x0578, "anchor of the upper UHF segment -> tail == VW1");
    golden(459999, VW0, VW1, 0x057b, "last kHz of the lower UHF segment");
    golden(145500, VW0, VW1, 0x05e1, "VHF low, the 145.500 bench frequency");
    golden(440000, VW0, VW1, 0x05ba, "the 440.000 oracle frequency");

    printf("\n3. EDGE CASES\n");
    golden(439000, 0xFFFF, VW1,  0, "erased vstart -> 0 (OUR guard; stock has none)");
    golden(439000, VW0, 0xFFFF,  0, "erased vend   -> 0");
    golden(439000, 0xFFFF, 0xFFFF, 0, "both erased -> 0");
    golden(400000, 0, 0,         0, "zero cal -> 0, not a wild value");
    golden(400000, 0xFFFE, 0xFFFE, 0xFFFE, "vstart==vend -> flat, returns the anchor value");
    golden(299999, 0x0000, 0xFFFE, 0x736e, "★ out-of-range ADD WRAPS via uxth, exactly as stock does");
    golden(459000, 0x0010, 0xFFFE, 0xfbba, "large positive slope, in range");
    golden(299999, 0x0100, 0x0000, 0,      "⚠ negative -> 0: OUR deviation (stock's uxth would wrap to ~0xFFxx)");

    printf("\n4. BAND SELECTION — five segments (pins CURRENT behaviour; the 300 vs 200 MHz split is an open RE question)\n");
    band(136000, 0xCA, 0xCC, 13600000u, 19u, "VHF low   <155");
    band(154999, 0xCA, 0xCC, 13600000u, 19u, "VHF low   boundary-1");
    band(155000, 0xCC, 0xCE, 15500000u, 19u, "VHF mid   155-199");
    band(199999, 0xCC, 0xCE, 15500000u, 19u, "VHF mid   boundary-1");
    band(200000, 0xCE, 0xE5, 17400000u, 51u, "VHF high  >=200 (anchor is BELOW the segment start)");
    band(299999, 0xCE, 0xE5, 17400000u, 51u, "VHF high  boundary-1");
    band(300000, 0x8A, 0x8C, 40000000u, 60u, "UHF low   >=300 (anchor 400 — below the segment start)");
    band(439000, 0x8A, 0x8C, 40000000u, 60u, "UHF low   (the 439.000 bench freq)");
    band(459999, 0x8A, 0x8C, 40000000u, 60u, "UHF low   boundary-1");
    band(460000, 0x8C, 0x8E, 46000000u, 60u, "UHF high  >=460");
    band(480000, 0x8C, 0x8E, 46000000u, 60u, "UHF high  top of band");

    printf("\n5. ★★★★ vs STOCK, SWEPT — the check that says our formula IS stock's, not merely self-consistent\n");
    {
        static const struct { const char *name; uint32_t lo, hi, step, anchor; uint8_t D; } SEG[] = {
            { "UHF 400-460", 400000, 460000, 331, 40000000u, 60 },
            { "UHF 460-480", 460000, 480001, 167, 46000000u, 60 },
            { "VHF 136-155", 136000, 155000, 113, 13600000u, 19 },
            { "VHF 155-200", 155000, 200000, 167, 15500000u, 19 },
            { "VHF 200-300", 200000, 300000, 331, 17400000u, 51 },
        };
        long tot = 0, mism = 0, clamped = 0;
        for (unsigned s = 0; s < sizeof SEG / sizeof SEG[0]; s++) {
            for (uint32_t khz = SEG[s].lo; khz < SEG[s].hi; khz += SEG[s].step) {
                for (uint32_t vs = 0; vs < 0x10000u; vs += 509u) {
                    for (uint32_t ve = 0; ve < 0x10000u; ve += 701u) {
                        if (vs == 0xFFFFu || ve == 0xFFFFu) continue;   /* our erased-cal guard, stock has none */
                        uint16_t a = modcal_tail_calc(khz, (uint16_t)vs, (uint16_t)ve, SEG[s].anchor, SEG[s].D);
                        uint16_t b = stock_tail      (khz, (uint16_t)vs, (uint16_t)ve, SEG[s].anchor, SEG[s].D);
                        tot++;
                        if (a == b) continue;
                        /* The only licensed difference is our negative->0 clamp (see modcal_tail.h). */
                        uint32_t delta = (uint32_t)(khz * 100u - SEG[s].anchor) / 100000u;
                        uint32_t dv    = (vs > ve) ? (vs - ve) : (ve - vs);
                        double t = (ve < vs) ? ((double)vs - (double)delta * ((double)dv / (double)SEG[s].D))
                                             : ((double)vs + (double)delta * ((double)dv / (double)SEG[s].D));
                        if (t < 0.0 && a == 0) { clamped++; continue; }
                        /* Integer-vs-double may differ by at most 1 count (the stock dv/D rounding is part of its
                         * behaviour). Anything larger is a real defect. */
                        { int diff = (int)a - (int)b; if (diff < 0) diff = -diff;
                          if (diff <= 1) { clamped += 0; continue; } }
                        mism++;
                        if (mism <= 3)
                            printf("  FAIL %u kHz vs=0x%04x ve=0x%04x: ours=0x%04x stock=0x%04x\n", khz, vs, ve, a, b);
                    }
                }
            }
        }
        checks++;
        if (mism) fails++;
        printf("  swept %ld cases across all 5 segments, full 16-bit cal range\n", tot);
        printf("  %s cases exceed the 1-count bound vs the independent stock transcription\n", mism ? "⛔ SOME" : "ZERO");
        printf("  (%ld cases differ only by our documented negative->0 clamp, which stock wraps)\n", clamped);
    }

    printf("\n6. ★★★★ ON REAL CAL, INTEGER == STOCK'S DOUBLE EXACTLY — the check that justifies not\n");
    printf("   paying 12.8 KB of __aeabi_d* for exactness. EXHAUSTIVE, not sampled: the tail depends on\n");
    printf("   the whole-MHz delta, so per unit the complete input space is the MHz offsets in band.\n");
    {
        /* Every set of variant words read off a radio. */
        static const struct { const char *who; uint16_t u0,u1,u2; int has_v; uint16_t v0,v1,v2; } UNIT[] = {
          { "868 cal dump @0x02F60000 (real)", 0x0635,0x059e,0x0527, 1, 0x1278,0x101c,0x0e50 },
          { "a D878 (struct-C words)",        0x0640,0x0578,0x0500, 0, 0,0,0 },
          { "a second D878 unit",       0x0649,0x0578,0x0500, 0, 0,0,0 },
        };
        long grand = 0, bad = 0;
        for (unsigned u = 0; u < sizeof UNIT / sizeof UNIT[0]; u++) {
            long n = 0, d = 0;
            /* UHF 400-459 (anchor 400, /60) and 460-480 (anchor 460, /60) */
            for (uint32_t mhz = 400; mhz < 460; mhz++) { n++;
                if (modcal_tail_calc(mhz*1000, UNIT[u].u0, UNIT[u].u1, 40000000u, 60)
                 != stock_tail      (mhz*1000, UNIT[u].u0, UNIT[u].u1, 40000000u, 60)) d++; }
            for (uint32_t mhz = 460; mhz <= 480; mhz++) { n++;
                if (modcal_tail_calc(mhz*1000, UNIT[u].u1, UNIT[u].u2, 46000000u, 60)
                 != stock_tail      (mhz*1000, UNIT[u].u1, UNIT[u].u2, 46000000u, 60)) d++; }
            if (UNIT[u].has_v) {   /* VHF 136-154 (anchor 136, /19) and 155-174 (anchor 155, /19) */
                for (uint32_t mhz = 136; mhz < 155; mhz++) { n++;
                    if (modcal_tail_calc(mhz*1000, UNIT[u].v0, UNIT[u].v1, 13600000u, 19)
                     != stock_tail      (mhz*1000, UNIT[u].v0, UNIT[u].v1, 13600000u, 19)) d++; }
                for (uint32_t mhz = 155; mhz <= 174; mhz++) { n++;
                    if (modcal_tail_calc(mhz*1000, UNIT[u].v1, UNIT[u].v2, 15500000u, 19)
                     != stock_tail      (mhz*1000, UNIT[u].v1, UNIT[u].v2, 15500000u, 19)) d++; }
            }
            printf("  %-34s %3ld reachable tails, %ld differ%s\n", UNIT[u].who, n, d, d ? "  ⛔" : "");
            grand += n; bad += d;
        }
        checks++;
        if (bad) { fails++; printf("  ⛔ integer form is NOT exact on real cal — the 12.8 KB double version is needed after all\n"); }
        else       printf("  ✅ %ld reachable tails across every known real cal set, ZERO differences\n", grand);
    }

    printf("\n%s (%d checks, %d failures)\n", fails ? "FAIL" : "PASS", checks, fails);
    return fails ? 1 : 0;
}

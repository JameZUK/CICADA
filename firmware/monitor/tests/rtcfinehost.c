/* rtcfinehost.c — host self-check of the sub-second RTC arithmetic (rtc_fine.inc.c).
 *
 * What it is for: the fine clock's three pieces of integer arithmetic are each wrong in a way that still yields a plausible
 * number — a mirrored sub-second, a 30 ppm period error, or a negative residue from truncating division. None is visible
 * to the compiler or to a person reading the code, and none can be seen on a radio without a reference clock.
 *
 * Prove the gate by reintroducing each fault (R-C3):
 *   direction : return ((div) * 1000u) / (psc + 1u)              -> t_direction fails
 *   period    : divide by psc instead of psc + 1                 -> t_period fails
 *   floor     : drop the `if (r < 0)` correction in rtc_fold_ms  -> t_fold_negative fails
 */
#include <stdio.h>
#include <stdint.h>

#include "rtc_fine.inc.c"

static int fails;
#define CHECK(c, msg) do { if (!(c)) { printf("FAIL  %s\n", msg); fails++; } } while (0)
#define OK(msg)       printf("PASS  %s\n", (msg))

#define PSC_LSE 32767u          /* 32768 Hz / 32768 = 1 Hz */
#define PSC_LSI 39999u          /* 40000 Hz / 40000 = 1 Hz */

/* The one that matters. The divider counts down (UM Fig 15-2: with PSC=3 it runs 2 1 0 3 2 1 0), so a full divider means
 * the second has just started and an empty one means it is nearly over. Reversing this is the single most likely error
 * and it is completely invisible on a radio. */
static void t_direction(void)
{
    CHECK(rtc_ms_from_div(PSC_LSE, PSC_LSE) == 0, "div==psc is the START of the second (0 ms)");
    CHECK(rtc_ms_from_div(PSC_LSE, 0)       >  900, "div==0 is the END of the second (~999 ms)");
    /* ...and ms must rise monotonically as div falls, which pins the direction over the whole range rather than at the two
     * endpoints only. Note: written `ms <= prev`, this guard would encode the direction backwards — a check is code too. */
    uint16_t prev = 0;
    for (uint32_t d = PSC_LSE; ; d -= 1024) {
        uint16_t ms = rtc_ms_from_div(PSC_LSE, d);
        CHECK(ms >= prev, "ms rises monotonically as div falls");
        prev = ms;
        if (d < 1024) break;
    }
    OK("divider direction: full=start, empty=end, monotonic");
}

/* One second is PSC+1 ticks, not PSC. Half the divider must read ~500 ms on BOTH prescalers — a
 * period error shows up as a value that is right for one clock source and wrong for the other. */
static void t_period(void)
{
    uint16_t a = rtc_ms_from_div(PSC_LSE, (PSC_LSE + 1u) / 2u);   /* half way through */
    uint16_t b = rtc_ms_from_div(PSC_LSI, (PSC_LSI + 1u) / 2u);
    CHECK(a >= 499 && a <= 501, "LSE half-divider is ~500 ms");
    CHECK(b >= 499 && b <= 501, "LSI half-divider is ~500 ms");
    /* the value can never reach 1000, or rtc_carry_off's single-carry invariant breaks */
    CHECK(rtc_ms_from_div(PSC_LSE, 0) < 1000, "LSE never reaches 1000 ms");
    CHECK(rtc_ms_from_div(PSC_LSI, 0) < 1000, "LSI never reaches 1000 ms");
    OK("period is PSC+1 ticks on both clock sources");
}

/* Out-of-range inputs must be refused, not scaled. A psc of 0 would divide by one and report the raw
 * tick count as milliseconds. */
static void t_guards(void)
{
    CHECK(rtc_ms_from_div(0, 0) == 0,            "psc==0 (unknown prescaler) yields 0, not garbage");
    CHECK(rtc_ms_from_div(PSC_LSE, PSC_LSE + 1u) == 0, "div>psc is refused");
    OK("out-of-range inputs are refused");
}

static void t_carry(void)
{
    uint32_t s; uint16_t m;
    s = 100; m = 0;   rtc_carry_off(&s, &m, 0);   CHECK(s == 100 && m == 0,   "zero offset is inert");
    s = 100; m = 300; rtc_carry_off(&s, &m, 400); CHECK(s == 100 && m == 700, "no carry below 1000");
    s = 100; m = 800; rtc_carry_off(&s, &m, 300); CHECK(s == 101 && m == 100, "carries into the next second");
    s = 100; m = 999; rtc_carry_off(&s, &m, 999); CHECK(s == 101 && m == 998, "worst case carries ONCE only");
    OK("residue carry is exact and carries at most once");
}

/* Floor, not truncation. C truncates toward zero, so -1500/1000 is -1 with remainder -500. A negative residue stored in a
 * uint16_t breaks every later read. */
static void t_fold_negative(void)
{
    int32_t w, r;
    CHECK(rtc_fold_ms(-1500, &w, &r) && w == -2 && r == 500, "-1500 ms folds to -2 s + 500 ms");
    CHECK(rtc_fold_ms(-500,  &w, &r) && w == -1 && r == 500, "-500 ms folds to -1 s + 500 ms");
    CHECK(rtc_fold_ms(-1000, &w, &r) && w == -1 && r == 0,   "-1000 ms folds to exactly -1 s");
    CHECK(rtc_fold_ms(-1,    &w, &r) && w == -1 && r == 999, "-1 ms folds to -1 s + 999 ms");
    OK("negative folds use FLOOR division");
}

static void t_fold_positive(void)
{
    int32_t w, r;
    CHECK(rtc_fold_ms(0,    &w, &r) && w == 0 && r == 0,   "0 folds to nothing");
    CHECK(rtc_fold_ms(999,  &w, &r) && w == 0 && r == 999, "999 ms stays entirely in the residue");
    CHECK(rtc_fold_ms(1000, &w, &r) && w == 1 && r == 0,   "1000 ms is exactly one second");
    CHECK(rtc_fold_ms(2500, &w, &r) && w == 2 && r == 500, "2500 ms folds to 2 s + 500 ms");
    OK("positive folds split whole seconds from the residue");
}

/* The invariant the whole design rests on: the residue never escapes [0,1000). If it could, it would stop being "the
 * remainder the hardware cannot express" and become a second clock. */
static void t_residue_stays_bounded(void)
{
    int32_t w, r;
    for (int32_t off = 0; off < 1000; off += 37)
        for (int32_t d = -5000; d <= 5000; d += 311) {
            CHECK(rtc_fold_ms(off + d, &w, &r), "fold accepts a plausible correction");
            CHECK(r >= 0 && r < 1000, "residue stays inside [0,1000) for every offset/delta pair");
            /* and the split must reconstruct the input exactly — no correction is lost or invented */
            CHECK(w * 1000 + r == off + d, "whole*1000 + rem reconstructs the total exactly");
        }
    CHECK(!rtc_fold_ms(2000000001, &w, &r), "an absurd correction is refused, not wrapped");
    CHECK(!rtc_fold_ms(-2000000001, &w, &r), "an absurd negative correction is refused");
    OK("residue is bounded and the fold is lossless across the range");
}

/* End to end: a hardware reading plus a residue, for every quarter-second of offset. */
static void t_roundtrip(void)
{
    for (uint32_t div = 0; div <= PSC_LSE; div += 4096) {
        uint32_t s = 1757000000u; uint16_t m = rtc_ms_from_div(PSC_LSE, div);
        CHECK(m < 1000, "raw reading is a valid millisecond");
        rtc_carry_off(&s, &m, 750);
        CHECK(m < 1000, "reading stays a valid millisecond after the residue");
        CHECK(s == 1757000000u || s == 1757000001u, "the carry moves the second by at most one");
    }
    OK("hardware reading + residue is well-formed across the divider range");
}

/* The counter write restarts the second (UM 15.4.6). Model it: after a write, the hardware phase is 0, so what the clock
 * reads is cnt*1000 + residue. The plan must make that equal old_time + delta exactly. */
static int64_t rd(uint32_t cnt, uint16_t res) { return (int64_t)cnt * 1000 + res; }
static void t_adjust_plan(void)
{
    uint32_t cnt = 0; uint16_t res = 0;
    const int32_t D[5] = { 300, -300, 5000, -1500, 999 };
    for (unsigned i = 0; i < 5u; i++) {
        int64_t before = (int64_t)100 * 1000 + 600 + 200;           /* hw 100 s + 600 ms elapsed, residue 200 */
        CHECK(rtc_adjust_plan(100u, 600u, 200u, D[i], &cnt, &res), "plan accepted");
        CHECK(rd(cnt, res) == before + D[i], "★ after the write the clock reads EXACTLY old + delta");
        CHECK(res < 1000u, "residue stays in [0,1000)");
    }
    /* the residue-only fold (residue + delta only) — the defect, kept as the control that must be wrong */
    { int32_t w, r; (void)rtc_fold_ms(200 + 300, &w, &r);
      CHECK(rd((uint32_t)(100 + w), (uint16_t)r) - (100800 + 300) == -600,
            "(the old fold lands short by exactly the elapsed 600 ms — the HW residual)"); }
    CHECK(!rtc_adjust_plan(100u, 0u, 0u, RTC_FOLD_MAX_MS, &cnt, &res), "an out-of-bound delta is refused");
}
static void t_residue_persist(void)
{
    uint16_t r = 0xFFFFu;
    CHECK(rtc_res_restore(437u, rtc_res_check(437u), &r) && r == 437u, "a saved residue restores exactly");
    r = 0xFFFFu; CHECK(!rtc_res_restore(0u, 0u, &r) && r == 0xFFFFu, "★ a backup-domain reset (0,0) restores NOTHING");
    CHECK(!rtc_res_restore(1200u, rtc_res_check(1200u), &r), "an out-of-range residue is refused");
    CHECK(!rtc_res_restore(437u, rtc_res_check(436u), &r), "a torn/corrupt pair is refused");
}

int main(void)
{
    t_adjust_plan();
    t_residue_persist();
    t_direction();
    t_period();
    t_guards();
    t_carry();
    t_fold_negative();
    t_fold_positive();
    t_residue_stays_bounded();
    t_roundtrip();
    if (fails) { printf("\n%d FAILURE(S)\n", fails); return 1; }
    printf("\nALL RTC FINE-CLOCK TESTS PASSED\n");
    return 0;
}

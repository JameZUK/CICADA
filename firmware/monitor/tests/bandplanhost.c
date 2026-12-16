/* bandplanhost — host self-check of the FH band plan's validation and hopset arithmetic.
 *
 * Why: this validation stops a menu-editable range from configuring an out-of-band or overflowing hopset, and keeps the PA
 * off a frequency the calibration cannot describe. It is pure arithmetic, so it can be proven completely on host — and it
 * must be, because the failures it prevents are silent on hardware (a wrong APC does not announce itself).
 *
 * The cases are chosen so that a pass means something: each reject case is a plan that a non-zero-only check would have
 * accepted. */
#include <stdio.h>
#include <stdint.h>
#include <string.h>

static int fails;
#define CK(c, ...) do{ if(!(c)){ fails++; printf("  FAIL %s:%d ", __func__, __LINE__); \
                                 printf(__VA_ARGS__); printf("\n"); } }while(0)

#include "variant.h"
static radio_variant_t g_test_var = { 0u, 1u, 0u, 0u, 0u, 1u };   /* the radio's factory variant (rf.inc.c loads it on target) */
#define BP_VARIANT() (&g_test_var)
/* a synthetic per-unit calibration: fully programmed except an optional hole of one MHz */
static uint32_t g_cal_hole_mhz = 0u;
static int test_cal_ok(uint32_t khz){ return g_cal_hole_mhz == 0u || khz / 1000u != g_cal_hole_mhz; }
#define BP_CAL_OK(k) test_cal_ok(k)
#include "bandplan.inc.c"

/* ── 1. the ranges we actually ship must all be accepted ─────────────────────────────────────── */
static void t_shipped(void)
{
    struct { uint32_t b, s, c; const char *name; } ok[] = {
        { 145000, 12500,  40, "VHF 145.0-145.5" },
        { 433000, 12500,  80, "UHF 433.0-434.0" },
        { 440000, 12500, 160, "UHF 440.0-442.0" },
        { 136000, 12500,   1, "VHF bottom edge, single channel" },
        { 174000, 12500,   1, "VHF top edge" },
        { 400000, 25000,   1, "UHF bottom edge" },
        { 480000,  6250,   1, "UHF top edge (cal window, not the spec sheet)" },
    };
    for(unsigned i = 0; i < sizeof ok / sizeof ok[0]; i++){
        int e = bp_set_single(ok[i].b, ok[i].s, ok[i].c);
        CK(e == BP_OK, "★ shipped range REJECTED: %s -> %s", ok[i].name, bp_why(e));
    }
}

/* ── 2. every reject case a non-zero-only check would have waved through ───────────────────────── */
static void t_rejects(void)
{
    struct { uint32_t b, s, c; int want; const char *name; } bad[] = {
        /* the headline: without a count check this computes a ~1.68 GHz top channel and simply tries it. */
        { 433000, 12500, 100000, BP_E_COUNT,    "the #120 case: count 100000" },
        /* the aliasing one: past ~309k channels the uint32 wraps to a low frequency. */
        { 433000, 12500, 400000, BP_E_COUNT,    "count that would have wrapped uint32 (caps catch it first)" },
        { 433000, 999,      10,  BP_E_STEP,     "step below the floor" },
        { 433000, 2000000,  10,  BP_E_STEP,     "step above the ceiling" },
        { 433000, 12500,     0,  BP_E_COUNT,    "zero count" },
        { 300000, 12500,    10,  BP_E_BAND,     "base between the bands (300 MHz)" },
        { 100000, 12500,    10,  BP_E_BAND,     "base below VHF" },
        { 500000, 12500,    10,  BP_E_BAND,     "base above the UHF cal window" },
        /* base is legal, the top is not — the case a base-only check misses entirely. */
        { 173000, 12500,   500,  BP_E_TOP,      "starts in VHF, runs off the top of it" },
        { 479000, 12500,   500,  BP_E_TOP,      "starts in UHF, runs past the cal window" },
    };
    for(unsigned i = 0; i < sizeof bad / sizeof bad[0]; i++){
        int e = bp_set_single(bad[i].b, bad[i].s, bad[i].c);
        CK(e == bad[i].want, "★ %s: wanted %s, got %s",
           bad[i].name, bp_why(bad[i].want), bp_why(e));
    }
}

/* ── 3. a rejected edit must change nothing — a half-applied plan is worse than a refused one ── */
static void t_reject_is_atomic(void)
{
    CK(bp_set_single(440000, 12500, 160) == BP_OK, "setup");
    uint32_t n_before = bp_total(), f_before = bp_freq_hz(0);
    /* The input matters: count=100000 trips bp_set_single's own count>0xFFFF gate and returns before the validation runs,
     * so the test would pass even with the atomicity broken. To test check N the input must be valid for checks 1..N-1. */
    int e = bp_set_single(300000, 12500, 10);        /* out of band; everything else legal */
    CK(e == BP_E_BAND, "the bad edit must be refused for the RIGHT reason, got %s", bp_why(e));
    CK(bp_total() == n_before && bp_freq_hz(0) == f_before,
       "★ a REFUSED edit modified the live plan (N %u->%u, f0 %u->%u)",
       n_before, bp_total(), f_before, bp_freq_hz(0));
}

/* ── 3b. does the plan span both bands? ─────────────────────────────────────────────────────────
 * Every range is individually legal, so a VHF range plus a UHF range is a plan both the editor and the wire accept — and
 * then rf_hop_fast() refuses every hop that would cross the divide, sitting out roughly half the dwells. Three places ask
 * this question (`plan show`, the over-the-air accept, and here), which is why the predicate lives in the model rather
 * than at any one of them. */
static void t_spans(void)
{
    memset(&g_bp, 0, sizeof g_bp);
    CK(!bp_spans_bands(), "an EMPTY plan spans nothing");

    g_bp.n = 1; g_bp.r[0] = (bp_range_t){ 145000, 12500, 4, 1, 0 };
    CK(!bp_spans_bands(), "VHF alone does not span");

    g_bp.n = 1; g_bp.r[0] = (bp_range_t){ 440000, 12500, 4, 1, 0 };
    CK(!bp_spans_bands(), "UHF alone does not span");

    g_bp.n = 2;
    g_bp.r[0] = (bp_range_t){ 145000, 12500, 4, 1, 0 };   /* VHF on  */
    g_bp.r[1] = (bp_range_t){ 440000, 12500, 4, 1, 0 };   /* UHF on  */
    CK(bp_spans_bands(),
       "* VHF + UHF both enabled MUST report spanning - the case that gets half its hops"
       " refused mid-call");

    /* The cry-wolf case. A range the operator deliberately turned off contributes no channels to bp_total(), so it can
     * never be hopped to and can never cause a refusal. Warning about it would train the operator to ignore the warning. */
    g_bp.r[1].on = 0;
    CK(!bp_spans_bands(), "★ a DISABLED UHF range must not trigger the warning — it hops nothing");

    g_bp.r[0].on = 0; g_bp.r[1].on = 1;
    CK(!bp_spans_bands(), "...and symmetrically with the VHF range disabled");

    /* order must not matter: UHF first, VHF second */
    g_bp.r[0] = (bp_range_t){ 440000, 12500, 4, 1, 0 };
    g_bp.r[1] = (bp_range_t){ 145000, 12500, 4, 1, 0 };
    CK(bp_spans_bands(), "spanning is order-independent (UHF listed first)");
}

/* ── 4. hopset arithmetic across multiple ranges, including a disabled one ───────────────────── */
static void t_multi(void)
{
    memset(&g_bp, 0, sizeof g_bp);
    g_bp.n = 3;
    g_bp.r[0] = (bp_range_t){ 145000, 12500, 4, 1, 0 };   /* VHF, on  */
    g_bp.r[1] = (bp_range_t){ 433000, 12500, 3, 0, 0 };   /* UHF, OFF */
    g_bp.r[2] = (bp_range_t){ 440000, 25000, 2, 1, 0 };   /* UHF, on  */

    uint32_t w = 0; CK(bp_check(&w) == BP_OK, "a mixed VHF+UHF plan must validate");
    CK(bp_total() == 6, "★ total must count ENABLED ranges only, got %u", bp_total());
    /* and this very plan is a spanning one — VHF r0 and UHF r2 are both enabled. The disabled UHF r1 is irrelevant either
     * way, which is the point of checking it here as well as in t_spans. */
    CK(bp_spans_bands(), "★ this VHF+UHF plan must report spanning (r0 VHF on, r2 UHF on)");

    CK(bp_freq_hz(0) == 145000000u, "idx0 = 145.000, got %u", bp_freq_hz(0));
    CK(bp_freq_hz(3) == 145037500u, "idx3 = 145.0375, got %u", bp_freq_hz(3));
    /* idx 4 must skip the disabled range entirely and land in range 2, not range 1. */
    CK(bp_freq_hz(4) == 440000000u, "★ idx4 must skip the disabled range -> 440.000, got %u", bp_freq_hz(4));
    CK(bp_freq_hz(5) == 440025000u, "idx5 = 440.025, got %u", bp_freq_hz(5));
    /* Out of range must be 0 — not a plausible-looking frequency. */
    CK(bp_freq_hz(6) == 0u, "★ idx past the end must be 0, got %u", bp_freq_hz(6));

    /* Cross-band is a VHF range AND a UHF range... */
    CK(bp_band_of(bp_freq_hz(0)/1000u) == 1 && bp_band_of(bp_freq_hz(4)/1000u) == 2,
       "the plan spans both bands as two ranges");
    /* ...but a single range may NOT straddle the divide. */
    { bp_range_t s = { 174000, 1000000, 300, 1, 0 };
      CK(bp_range_check(&s) == BP_E_TOP || bp_range_check(&s) == BP_E_STRADDLE,
         "★ one range spanning VHF->UHF must be refused, got %s", bp_why(bp_range_check(&s))); }
}

/* ── 5. an invalid range must be caught even while disabled (a trap for whoever enables it) ──── */
static void t_disabled_still_checked(void)
{
    memset(&g_bp, 0, sizeof g_bp);
    g_bp.n = 2;
    g_bp.r[0] = (bp_range_t){ 145000, 12500, 4, 1, 0 };
    g_bp.r[1] = (bp_range_t){ 300000, 12500, 4, 0, 0 };   /* out of band, but OFF */
    uint32_t w = 99;
    CK(bp_check(&w) == BP_E_BAND, "★ a DISABLED invalid range must still fail the plan check");
    CK(w == 1, "the fault must name slot 1, got %u", w);
}

/* ── 6. the digest bytes: hopset-defining fields only, disabled ranges excluded ──────────────── */
static void t_serialise(void)
{
    uint8_t a[128], b[128];
    memset(&g_bp, 0, sizeof g_bp);
    g_bp.n = 2;
    g_bp.r[0] = (bp_range_t){ 145000, 12500, 4, 1, 0 };
    g_bp.r[1] = (bp_range_t){ 433000, 12500, 3, 0, 0 };   /* disabled */
    uint32_t na = bp_serialise_of(&g_bp, a, sizeof a);
    CK(na == 10, "★ one enabled range serialises to 10 B, got %u", na);

    /* The invariant that matters: two radios with the same hopset must produce the same bytes, however the
     * disabled/editor state differs. Otherwise the digest reports a false mismatch and the operator chases a divergence that
     * is not there. */
    memset(&g_bp, 0, sizeof g_bp);
    g_bp.n = 1;
    g_bp.r[0] = (bp_range_t){ 145000, 12500, 4, 1, 0 };
    uint32_t nb = bp_serialise_of(&g_bp, b, sizeof b);
    CK(na == nb && memcmp(a, b, na) == 0,
       "★ identical hopsets must serialise identically regardless of disabled ranges");

    /* A padding byte must not reach the digest. */
    g_bp.r[0]._pad = 0xAB;
    uint8_t c[128]; uint32_t nc = bp_serialise_of(&g_bp, c, sizeof c);
    CK(nc == nb && memcmp(b, c, nb) == 0, "★ struct padding must not affect the digest bytes");

    /* And a too-small buffer must refuse rather than truncate. */
    CK(bp_serialise_of(&g_bp, a, 4) == 0u, "a short buffer must return 0, not a partial record");
}

/* ── an erased per-MHz cal entry inside a range must refuse the range, not only one at its ends ────────── */
static void t_cal_hole(void)
{
    bp_range_t r = { .base_kHz = 433000, .step_Hz = 12500, .count = 400 };   /* 433.000 .. 437.987 */
    g_cal_hole_mhz = 0u;   CK(bp_range_check(&r) == BP_OK,     "a fully calibrated range must pass");
    g_cal_hole_mhz = 435u; CK(bp_range_check(&r) == BP_E_CAL,  "★ a hole at an interior MHz must refuse it, got %s", bp_why(bp_range_check(&r)));
    g_cal_hole_mhz = 433u; CK(bp_range_check(&r) == BP_E_BAND, "a hole at the base MHz is the base refusal");
    g_cal_hole_mhz = 437u; CK(bp_range_check(&r) == BP_E_TOP,  "a hole at the top MHz is the top refusal");
    g_cal_hole_mhz = 438u; CK(bp_range_check(&r) == BP_OK,     "a hole just past the top is not the range's problem");
    g_cal_hole_mhz = 0u;
}

/* ── the band-masked walk: a channel hops only some of the plan's bands ─────────────────────────── */
static void t_bands(void)
{
    g_bp.n = 3;
    g_bp.r[0] = (bp_range_t){ 440000, 40000, 4, 1, 0 };     /* UHF, ON  */
    g_bp.r[1] = (bp_range_t){ 136000, 25000, 3, 1, 0 };     /* VHF, ON  */
    g_bp.r[2] = (bp_range_t){ 145000, 12500, 5, 0, 0 };     /* VHF, OFF: never in any hopset */
    CK(bp_bands_on() == 3u, "both bands present (an OFF range does not count): %u", (unsigned)bp_bands_on());
    CK(bp_total() == 7u && bp_total_in(BP_BANDS_ALL) == 7u, "the plan's N = every ON range (4+3): %u", (unsigned)bp_total());
    CK(bp_total_in(2u) == 4u, "★ UHF only: N = 4 (%u)", (unsigned)bp_total_in(2u));
    CK(bp_total_in(1u) == 3u, "★ VHF only: N = 3 (%u)", (unsigned)bp_total_in(1u));
    CK(bp_total_in(0u) == 0u, "no band: N = 0");
    /* the walk agrees with the count, channel by channel, and never leaves the mask's band */
    for(uint32_t k = 0; k < 4u; k++) CK(bp_freq_hz_in(k, 2u) == (440000u + k * 40u) * 1000u, "UHF k=%u", (unsigned)k);
    for(uint32_t k = 0; k < 3u; k++) CK(bp_freq_hz_in(k, 1u) == (136000u + k * 25u) * 1000u, "★ VHF k=%u is the VHF range's k-th", (unsigned)k);
    CK(bp_freq_hz_in(4u, 2u) == 0u && bp_freq_hz_in(3u, 1u) == 0u, "past the masked N: 0 (never a frequency)");
    /* all bands = the unmasked walk, in plan order (a one-band plan is unchanged, bit for bit) */
    for(uint32_t k = 0; k < 7u; k++) CK(bp_freq_hz_in(k, BP_BANDS_ALL) == bp_freq_hz(k), "all bands = bp_freq_hz at %u", (unsigned)k);
    CK(bp_freq_hz(4u) == 136000000u, "plan order: UHF range first, then VHF");
    /* the inverse walk: every channel of every mask maps back to its own index; a non-member maps past the end */
    { const uint32_t masks[3] = { 1u, 2u, BP_BANDS_ALL };
      for(unsigned m = 0; m < 3u; m++)
          for(uint32_t k = 0; k < bp_total_in(masks[m]); k++)
              CK(bp_index_of_hz_in(bp_freq_hz_in(k, masks[m]), masks[m]) == k, "★ index_of(freq(%u)) == %u in mask %u", (unsigned)k, (unsigned)k, (unsigned)masks[m]); }
    CK(bp_index_of_hz_in(440020000u, 2u) == 4u, "between two channels: not a member (= N)");
    CK(bp_index_of_hz_in(136000000u, 2u) == 4u, "a VHF channel is not in the UHF-only set (= N)");
    CK(bp_index_of_hz_in(145000000u, BP_BANDS_ALL) == 7u, "an OFF range's channel is not in any set (= N)");
    /* the strip's band dividers: one where the walk changes band, none inside a band, none for one band */
    { uint32_t e[4] = { 99, 99, 99, 99 };
      CK(bp_band_edges_in(BP_BANDS_ALL, e, 4u) == 1u && e[0] == 4u, "★ UHF(4) then VHF: one edge at index 4 (%u)", (unsigned)e[0]);
      CK(bp_band_edges_in(2u, e, 4u) == 0u && bp_band_edges_in(1u, e, 4u) == 0u, "one band: no edge");
      g_bp.r[2].on = 1;                                       /* a second VHF range right after the first: still ONE edge */
      CK(bp_band_edges_in(BP_BANDS_ALL, e, 4u) == 1u && e[0] == 4u, "★ UHF, VHF, VHF: still one edge (same band, no divider)");
      CK(bp_band_edges_in(1u, e, 4u) == 0u, "★ VHF, VHF alone: no edge");
      g_bp.n = 4; g_bp.r[3] = (bp_range_t){ 460000, 40000, 2, 1, 0 };   /* U V V U: two edges, at 4 and 4+3+5 */
      CK(bp_band_edges_in(BP_BANDS_ALL, e, 4u) == 2u && e[0] == 4u && e[1] == 12u, "U V V U: edges at 4 and 12 (%u %u)", (unsigned)e[0], (unsigned)e[1]);
      CK(bp_band_edges_in(BP_BANDS_ALL, e, 1u) == 1u, "never more than max");
      g_bp.n = 3; g_bp.r[2].on = 0; }
    g_bp.r[1].on = 0;
    CK(bp_bands_on() == 2u && bp_total_in(1u) == 0u, "VHF switched off: only UHF present, VHF N = 0");
    g_bp.n = 0;
}

/* The plan edits (bp_ed_*): the pure half of plan_edit(), which the console's `plan add|on|off|del` and the menu's Hop Plan
 * page both call. An add appends a checked range, in use; a full plan refuses; a set keeps In Use and refuses a bad range
 * without touching the old one; on/off/del name a range that exists or refuse. Mutant-proven (Makefile:
 * BP_FAULT_ADD_NOT_APPENDED, BP_FAULT_SET_UNCHECKED). */
static void t_edits(void)
{
    bandplan_t p; memset(&p, 0, sizeof p);
    bp_range_t a = { 433000u, 12500u, 80u, 0u, 7u };
    CK(bp_ed_add(&p, &a) == BP_OK && p.n == 1u, "add: one range (n %u)", p.n);
    CK(p.r[0].base_kHz == 433000u && p.r[0].on == 1u && p.r[0]._pad == 0u, "add: the range as given, IN USE, pad cleared");
    bp_range_t bad = { 433000u, 12500u, 0u, 1u, 0u };
    CK(bp_ed_add(&p, &bad) == BP_E_COUNT && p.n == 1u, "add: a 0-channel range is refused and nothing is added");
    for (unsigned k = 1; k < BP_MAX_RANGES; k++) { bp_range_t r = { 440000u + k * 1000u, 25000u, 1u, 1u, 0u };
        CK(bp_ed_add(&p, &r) == BP_OK, "add %u", k); }
    CK(bp_ed_add(&p, &a) == BP_E_FULL && p.n == BP_MAX_RANGES, "add: a full plan says FULL (n %u)", p.n);

    memset(&p, 0, sizeof p); (void)bp_ed_add(&p, &a); (void)bp_ed_on(&p, 0u, 0);
    bp_range_t s = { 434000u, 25000u, 40u, 1u, 0u };
    CK(bp_ed_set(&p, 0u, &s) == BP_OK && p.r[0].base_kHz == 434000u && p.r[0].step_Hz == 25000u && p.r[0].count == 40u,
       "set: start, step and channels change");
    CK(p.r[0].on == 0u, "★ set: In Use stays as it was (off), not the caller's");
    bp_range_t straddle = { 170000u, 25000u, 2000u, 1u, 0u };   /* runs off the VHF band */
    CK(bp_ed_set(&p, 0u, &straddle) != BP_OK, "set: a range off the band is refused");
    CK(p.r[0].base_kHz == 434000u && p.r[0].count == 40u, "★ set: a REFUSED range leaves the old one exactly as it was");
    CK(bp_ed_set(&p, 1u, &s) == BP_E_SLOT, "set: no such range");

    CK(bp_ed_on(&p, 0u, 1) == BP_OK && p.r[0].on == 1u, "on");
    CK(bp_ed_on(&p, 3u, 1) == BP_E_SLOT, "on: no such range");
    bp_range_t b2 = { 440000u, 12500u, 10u, 1u, 0u }; (void)bp_ed_add(&p, &b2);
    CK(bp_ed_del(&p, 0u) == BP_OK && p.n == 1u && p.r[0].base_kHz == 440000u, "del: the rest move up (n %u)", p.n);
    CK(bp_ed_del(&p, 1u) == BP_E_SLOT && p.n == 1u, "del: no such range, nothing removed");
    CK(bp_ed_del(&p, 0u) == BP_OK && p.n == 0u, "del: the last range");
}

/* The plan's flags byte: written first and only when a flag is set. A Live plan's bytes — the digest's input, and what every
 * older build sends and expects — must not change; a Per-Over plan is the same bytes behind one 0x01. */
static void t_flags(void)
{
    uint8_t live[128], over[128];
    memset(&g_bp, 0, sizeof g_bp);
    g_bp.n = 2;
    g_bp.r[0] = (bp_range_t){ 145000, 12500, 4, 1, 0 };
    g_bp.r[1] = (bp_range_t){ 433000, 12500, 3, 1, 0 };
    uint32_t nl = bp_serialise_of(&g_bp, live, sizeof live);
    CK(nl == 20u, "★ a Live plan has NO flags byte (20 B for two ranges), got %u", nl);
    g_bp.flags = BP_F_OVERS;
    uint32_t no = bp_serialise_of(&g_bp, over, sizeof over);
    CK(no == nl + 1u && over[0] == BP_F_OVERS && memcmp(over + 1, live, nl) == 0,
       "★ a Per-Over plan is 0x01 then the Live bytes (%u B, first 0x%02x)", no, over[0]);
    g_bp.flags = BP_F_OVERS | 0x80u;   /* a bit this build does not know is never sent */
    uint32_t nu = bp_serialise_of(&g_bp, over, sizeof over);
    CK(nu == no && over[0] == BP_F_OVERS, "an unknown flag bit is not serialised (first 0x%02x)", over[0]);
    CK(bp_serialise_of(&g_bp, over, 0u) == 0u, "no room for the flags byte returns 0, not a partial record");
    g_bp.flags = 0u;
}

int main(void)
{
    t_flags();
    t_edits();
    t_bands();
    t_cal_hole();
    t_shipped(); t_rejects(); t_reject_is_atomic();
    t_spans();   /* wired here, not just defined: an uncalled test is not a test */
    t_multi(); t_disabled_still_checked(); t_serialise();
    if(fails){ printf("bandplanhost: %d FAILED\n", fails); return 1; }
    printf("bandplanhost: all checks passed\n");
    return 0;
}

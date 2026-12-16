/* bandplan.inc.c — the FH band plan: several frequency ranges, validated, as one shared object.
 *
 * Why this exists. Frequency hopping only works if every radio in a net hops the same set. Once the ranges are
 * user-editable the plan is shared state, and shared state that can silently diverge is a dead link with no
 * symptom. This unit is the data model for that object: what a plan is, and — the load-bearing half — what makes
 * one invalid. Pure: the live plan g_bp plus functions over it; bandplanhost proves them.
 *
 * Validation is the point, not a courtesy. Without it, `hop range 433000 12500 100000` would compute a 1.68 GHz top
 * channel and simply try it, and past ~309,000 channels the uint32 arithmetic would wrap and alias to a low
 * frequency — a wrong answer rather than a refusal, which is the worse failure. Handing that to a menu would let a
 * user configure an out-of-band hopset with a few keypresses.
 *
 * Note: the band edges below are the calibration's edges, not the radio's spec sheet. cal_apc() (rf.inc.c)
 * indexes a per-MHz NAND table: VHF from 136 MHz clamped at idx 38, UHF from 400 MHz clamped at idx 80.
 * Outside those windows the clamp silently returns the edge entry, so the PA would be keyed with a
 * calibration meant for a different frequency. That is the class of fault that has destroyed a radio (wrong PA
 * drive), so the plan refuses what the calibration cannot describe. check_bandplan.py pins these numbers
 * against cal_apc's own constants so the two cannot drift apart.
 *
 * Note: a range may not straddle the two bands. cal_apc() branches at khz>=200000 and reads a different
 * NAND table either side; a range crossing that line would change calibration mid-sweep with nothing
 * to show for it. Cross-band hopping is a plan with a VHF range and a UHF range, not one range that
 * spans the gap. A band change takes a full retune (measured ~4 ms) — keyed in the TDMA off-slot
 * (rf_xband_keyed), receiving via rf_tune + the RX map — so a VHF+UHF plan hops across the divide in a call.
 * rf_hop_fast() itself refuses to cross and counts it (`dmr2 stat` -> band: rejected=N): it is the cal-free path,
 * and crossing on it would retune through the wrong filter, front end and PA calibration. */

#define BP_MAX_RANGES 8u          /* 8 x 12 B = 96 B — fits the persisted record with room to spare */

/* The calibration windows, in kHz — see the banner: these are cal_apc()'s, gated against it. */
#define BP_VHF_LO 136000u
#define BP_VHF_HI 174000u
#define BP_UHF_LO 400000u
#define BP_UHF_HI 480000u
#define BP_BAND_SPLIT 200000u     /* cal_apc()'s own khz>=200000 branch = the VHF/UHF divide */

/* Step bounds. The floor stops a "step" that is really a rounding error from generating thousands of
 * near-identical channels; the ceiling stops one range from spanning the whole band in three hops.
 * 6250 / 12500 / 25000 are the DMR/dPMR rasters and are the values that matter. */
#define BP_STEP_MIN 1000u
#define BP_STEP_MAX 1000000u
#define BP_COUNT_MAX 2000u        /* 2000 x 12.5 kHz = 25 MHz — wider than one calibration span */

typedef struct {
    uint32_t base_kHz;            /* first channel                                    */
    uint32_t step_Hz;             /* channel spacing, Hz so 12500/6250 are exact      */
    uint16_t count;               /* number of channels                               */
    uint8_t  on;                  /* 0 = present but excluded from the hopset         */
    uint8_t  _pad;
} bp_range_t;

/* The promise made at the overflow guard: the caps keep every representable range inside 32 bits, so
 * BP_E_COUNT/BP_E_STEP always fire first. Raise BP_COUNT_MAX or BP_STEP_MAX past this and the build
 * stops — go and read the guard, because it will start mattering. */
_Static_assert((unsigned long long)BP_UHF_HI * 1000ull
                 + (unsigned long long)(BP_COUNT_MAX - 1u) * (unsigned long long)BP_STEP_MAX
               <= 0xFFFFFFFFull,
               "BP_COUNT_MAX/BP_STEP_MAX now allow a range to overflow 32 bits: the BP_E_OVERFLOW "
               "guard in bp_range_check() is no longer unreachable — re-read it and re-test it.");

typedef struct {
    uint8_t    n;                 /* ranges defined, 0..BP_MAX_RANGES                 */
    uint8_t    flags;             /* the plan's policy bits (BP_F_*): carried by the plan itself */
    bp_range_t r[BP_MAX_RANGES];
} bandplan_t;
/* Band change is the plan's, per channel: it travels with the plan. Set = a hop that crosses VHF/UHF waits for the gap
 * between overs (fhband.h FHB_MODE_OVERS); clear = Live. bp_serialise_of writes the flags byte only when a flag is set, so
 * a Live plan's bytes — and its digest — are exactly what every older build sends and expects. */
#define BP_F_OVERS 0x01u
#define BP_F_KNOWN BP_F_OVERS
/* the ops of plan_edit() (plan_edit.inc.c) — here, so every unit that names one sees it (FLAGS: i = the new BP_F_* bits) */
enum { PLAN_ED_ADD = 0, PLAN_ED_SET, PLAN_ED_ON, PLAN_ED_OFF, PLAN_ED_DEL, PLAN_ED_FLAGS, PLAN_ED_CLEAR };

static bandplan_t g_bp;           /* the live plan */

/* Validation verdicts. Returned as codes, not booleans, so the caller can say what is wrong — a user told only
 * "invalid" edits blind, and a bench log that says "invalid" costs a session. */
enum { BP_OK = 0, BP_E_STEP, BP_E_COUNT, BP_E_BAND, BP_E_TOP, BP_E_STRADDLE, BP_E_OVERFLOW, BP_E_CAL,
       BP_E_FULL, BP_E_SLOT };   /* appended: codes are stable. FULL / SLOT: the plan edits (bp_ed_*, below) */

static const char *bp_why(int e)
{
    switch(e){
        case BP_OK:         return "ok";
        case BP_E_STEP:     return "step out of range (1 kHz .. 1 MHz)";
        case BP_E_COUNT:    return "count must be 1..2000";
        case BP_E_BAND:     return "base is outside this radio's permitted/calibrated VHF/UHF windows";
        case BP_E_TOP:      return "top channel is outside this radio's permitted/calibrated window";
        case BP_E_STRADDLE: return "range crosses the VHF/UHF divide (calibration differs)";
        case BP_E_OVERFLOW: return "base + count*step overflows 32 bits";
        case BP_E_CAL:      return "a channel inside the range is not calibrated on THIS radio";
        case BP_E_FULL:     return "plan full (8 ranges)";
        case BP_E_SLOT:     return "no such range";
        default:            return "?";
    }
}

/* Is khz inside a calibrated window this radio may transmit in? Returns 1 = VHF, 2 = UHF, 0 = neither. */
static int bp_band_of(uint32_t khz)
{
    /* and inside the region the radio runs as (BP_VARIANT: rf.inc.c's region-0 policy; the window logic is stock's,
     * variant.h). Every plan channel is transmitted on, so plans, `rf tx` and the hop guard share it. */
    if(!var_tx_ok(BP_VARIANT(), khz)) return 0;
#ifdef BP_CAL_OK
    if(!BP_CAL_OK(khz)) return 0;   /* and this unit's own APC calibration covers it (rf.inc.c cal_tx_ok) */
#endif
    if(khz >= BP_VHF_LO && khz <= BP_VHF_HI) return 1;
    if(khz >= BP_UHF_LO && khz <= BP_UHF_HI) return 2;
    return 0;
}

/* The guard. Checked in this order so the message names the first thing wrong, and so the overflow
 * test runs before anything multiplies — a check that overflows while checking for overflow is not a
 * check. All arithmetic is done in uint64 for exactly that reason. */
static int bp_range_check(const bp_range_t *r)
{
    if(r->step_Hz < BP_STEP_MIN || r->step_Hz > BP_STEP_MAX)  return BP_E_STEP;
    if(r->count == 0u || r->count > BP_COUNT_MAX)             return BP_E_COUNT;
    if(!bp_band_of(r->base_kHz))                              return BP_E_BAND;

    /* The overflow guard is currently unreachable, and that is proven, not assumed. With the caps
     * above, the worst case is BP_UHF_HI + (BP_COUNT_MAX-1)*BP_STEP_MAX, which is well inside 32 bits
     * — so BP_E_COUNT or BP_E_STEP always fires first. It is kept as a backstop for whoever raises
     * BP_COUNT_MAX, and the _Static_assert after bp_range_t fails the build at the moment it stops being
     * unreachable, so that person is told rather than left with a guard they assume is doing something.
     * (Fault injection showed it: removing the guard changed no test result.) */
    uint64_t base_hz = (uint64_t)r->base_kHz * 1000u;
    uint64_t top_hz  = base_hz + (uint64_t)(r->count - 1u) * (uint64_t)r->step_Hz;
    if(top_hz > 0xFFFFFFFFull)                                return BP_E_OVERFLOW;

    uint32_t top_khz = (uint32_t)(top_hz / 1000u);
    if(!bp_band_of(top_khz))                                  return BP_E_TOP;
    if(bp_band_of(top_khz) != bp_band_of(r->base_kHz))        return BP_E_STRADDLE;
    /* Belt and braces: a range that starts below the split and ends above it is caught by the two
     * lines above, but state it directly too — the split is cal_apc()'s branch and is the reason. */
    if((r->base_kHz < BP_BAND_SPLIT) != (top_khz < BP_BAND_SPLIT)) return BP_E_STRADDLE;
#ifdef BP_CAL_OK
    /* Every MHz the range crosses, not just its two ends. The calibration is a per-MHz table (cal_tx_ok -> cf_level_ok
     * checks that MHz's curve entry), so an erased entry inside a range would pass the end checks and rf_hop_fast would
     * then key on it with cf_apc's base-only fallback — the drive the calibration gate exists to refuse. The base and
     * top bins are covered by bp_band_of above; this walks the ones between (<= 120 on UHF).
     * Note: a plan is validated against this radio's cal, so a peer with a different hole can still refuse a plan this
     * radio accepts — inherent to per-unit calibration; the refusal is at least the same everywhere it applies. */
    for(uint32_t m = r->base_kHz / 1000u + 1u; m <= top_khz / 1000u; m++)
        if(!BP_CAL_OK(m * 1000u))                             return BP_E_CAL;
#endif
    return BP_OK;
}

/* The plan edits, on a plan. The live plan is edited through bandplan_store.inc.c plan_edit(), which is what the
 * console's `plan add|on|off|del` and the menu's Hop Plan page (plan_menu.inc.c) both call (R-U1): these are its pure
 * half, so bandplanhost proves them. A range is validated by bp_range_check (the guard above); a refused edit leaves the
 * plan exactly as it was. Returns BP_OK or the refusal (bp_why names it). */
static int bp_ed_add(bandplan_t *p, const bp_range_t *r)
{
    bp_range_t c = *r; c.on = 1u; c._pad = 0u;
    if(p->n >= BP_MAX_RANGES) return BP_E_FULL;
    int e = bp_range_check(&c);
    if(e != BP_OK) return e;
#ifndef BP_FAULT_ADD_NOT_APPENDED   /* R-C3: bandplanhost t_edits FAILS */
    p->r[p->n++] = c;
#endif
    return BP_OK;
}
/* a range's start / step / channels; its In Use stays as it was */
static int bp_ed_set(bandplan_t *p, unsigned i, const bp_range_t *r)
{
    if(i >= p->n) return BP_E_SLOT;
    bp_range_t c = *r; c.on = p->r[i].on; c._pad = 0u;
    int e = bp_range_check(&c);
#ifndef BP_FAULT_SET_UNCHECKED      /* R-C3: bandplanhost t_edits FAILS (a refused range replaced the old one) */
    if(e != BP_OK) return e;
#endif
    p->r[i] = c;
    return e;
}
static int bp_ed_on(bandplan_t *p, unsigned i, int on)
{
    if(i >= p->n) return BP_E_SLOT;
    p->r[i].on = on ? 1u : 0u;
    return BP_OK;
}
static int bp_ed_del(bandplan_t *p, unsigned i)
{
    if(i >= p->n) return BP_E_SLOT;
    for(unsigned k = i; k + 1u < p->n; k++) p->r[k] = p->r[k + 1u];
    p->n--; p->r[p->n].on = 0u;
    return BP_OK;
}
/* every range and the policy bits: an empty plan (`plan clear`) */
static int bp_ed_clear(bandplan_t *p)
{
    for(unsigned k = 0; k < BP_MAX_RANGES; k++){ p->r[k].base_kHz = 0u; p->r[k].step_Hz = 0u; p->r[k].count = 0u;
                                                 p->r[k].on = 0u; p->r[k]._pad = 0u; }
    p->n = 0u; p->flags = 0u;
    return BP_OK;
}

/* Does this plan hold enabled ranges in both bands?
 *
 * Every range is individually legal — bp_range_check only forbids one range crossing the divide — so a VHF range plus
 * a UHF range is a plan the editor and the wire both accept, and a hop between them takes a full retune per band
 * change. rf_hop_fast() alone refuses it (it skips the VCO cal, reg 0x05, reg 0x1F and the APC, so crossing on it
 * would key through the wrong filter, front end and PA calibration).
 *
 * Note: it lives here, in the model, because it has three consumers: `plan show` (configure time), the over-the-air
 * accept path (a plan that arrives, which no one typed), and bandplanhost. Written inline at any one of them it would
 * be copied to the next — and the sync path is the one where nobody was asked a question, so it is the one that most
 * needs the answer.
 * Disabled ranges do not count: they contribute no channels to bp_total(), so they cannot be hopped to and cannot
 * cause a refusal. Counting them would cry wolf over a range deliberately turned off. */
static int bp_spans_bands(void)
{
    int has_v = 0, has_u = 0, i;
    for(i = 0; i < (int)g_bp.n && i < (int)BP_MAX_RANGES; i++){
        if(!g_bp.r[i].on) continue;
        if(bp_band_of(g_bp.r[i].base_kHz) == 1) has_v = 1; else has_u = 1;
    }
    return has_v && has_u;
}

/* ---- the hopset the plan presents: enabled ranges, concatenated, lowest slot first ------------- */

/* The walk takes a band mask. A channel may hop only some of the plan's bands (hopbands.h: Own band / Both), so the
 * one walk over the ranges takes the mask of bands to include — bit 0 VHF, bit 1 UHF (hopbands.h HB_VHF / HB_UHF,
 * = 1 << fhb_band) — and every hopset question is asked through it: rtc_hop.inc.c's hop_N / hop_freq_hz /
 * hop_band_count / hop_band_khz pass the channel's selection, bp_total / bp_freq_hz pass every band (the plan's
 * numbers: `plan`, the digest's neighbours, the handover). A range lies wholly in one band (bp_range_check), so its
 * band is its base's side of BP_BAND_SPLIT. One walk, here (P1): rtc_hop asks it rather than repeating it. */
#define BP_BANDS_ALL 3u
static uint32_t bp_range_bandbit(const bp_range_t *r){ return r->base_kHz >= BP_BAND_SPLIT ? 2u : 1u; }
static int bp_range_in(const bp_range_t *r, uint32_t mask)
{
#ifndef BP_FAULT_MASK_IGNORED   /* R-C3: bandplanhost t_bands FAILS */
    return r->on && (bp_range_bandbit(r) & mask);
#else
    (void)mask; return r->on;
#endif
}
/* The bands a plan has at least one enabled range in — hopbands.h's `present`. Of any plan: the Hop Plan page asks it of
 * the plan it shows, which on a master in a net is the draft (plan_edit.inc.c, #111). */
static uint32_t bp_bands_on_of(const bandplan_t *p)
{
    uint32_t m = 0u, i;
    for(i = 0; i < p->n && i < BP_MAX_RANGES; i++) if(p->r[i].on) m |= bp_range_bandbit(&p->r[i]);
    return m;
}
static uint32_t bp_bands_on(void) { return bp_bands_on_of(&g_bp); }   /* the live plan's */
/* Total channels across enabled ranges in `mask`. This is the N handed to aesfh_hop_index(). */
static uint32_t bp_total_in(uint32_t mask)
{
    uint32_t t = 0, i;
    for(i = 0; i < g_bp.n && i < BP_MAX_RANGES; i++)
        if(bp_range_in(&g_bp.r[i], mask)) t += g_bp.r[i].count;
    return t;
}
/* Channel idx of the `mask` hopset -> Hz. idx is [0, bp_total_in(mask)); out of range returns 0, which hop_tune must never
 * see and which is deliberately not a valid frequency so a bug cannot quietly key one. */
static uint32_t bp_freq_hz_in(uint32_t idx, uint32_t mask)
{
    uint32_t i;
    for(i = 0; i < g_bp.n && i < BP_MAX_RANGES; i++){
#ifndef BP_FAULT_FREQ_WALKS_ALL   /* R-C3: bandplanhost t_bands FAILS (the count and the walk would disagree) */
        if(!bp_range_in(&g_bp.r[i], mask)) continue;
#else
        if(!g_bp.r[i].on) continue;
#endif
        if(idx < g_bp.r[i].count)
            return g_bp.r[i].base_kHz * 1000u + idx * g_bp.r[i].step_Hz;
        idx -= g_bp.r[i].count;
    }
    return 0u;
}
/* The inverse: where `hz` sits in the `mask` hopset — its index, or bp_total_in(mask) when it is not one of the set's
 * channels (the main screen's burst strip places a hop by its index, so a two-band set shows no 200–400 MHz gap). */
static uint32_t bp_index_of_hz_in(uint32_t hz, uint32_t mask)
{
    uint32_t off = 0u, i;
    for(i = 0; i < g_bp.n && i < BP_MAX_RANGES; i++){
        const bp_range_t *r = &g_bp.r[i];
        if(!bp_range_in(r, mask)) continue;
        const uint32_t b = r->base_kHz * 1000u;
        if(hz >= b && r->step_Hz){
            const uint32_t k = (hz - b) / r->step_Hz;
            if(k < r->count && b + k * r->step_Hz == hz)
#ifndef BP_FAULT_INDEX_NO_OFFSET   /* R-C3: bandplanhost t_bands FAILS (a later range's channels alias the first's) */
                return off + k;
#else
                return k;
#endif
        }
        off += r->count;
    }
    return off;
}
/* Where the `mask` hopset changes band, walking it in index order: each entry is the index of the first channel of
 * a range whose band differs from the range before it. Ranges keep the order they were added (`plan add` appends), so a
 * UHF range then a VHF range has one edge at the UHF count. Returns how many (at most `max`); the strip draws a divider at
 * each, so a two-band set reads as two bands. */
static uint32_t bp_band_edges_in(uint32_t mask, uint32_t *edges, uint32_t max)
{
    uint32_t off = 0u, prev = 0u, n = 0u, i;
    for(i = 0; i < g_bp.n && i < BP_MAX_RANGES; i++){
        const bp_range_t *r = &g_bp.r[i];
        if(!bp_range_in(r, mask)) continue;
        const uint32_t b = bp_range_bandbit(r);
#ifndef BP_FAULT_EDGE_EVERY_RANGE   /* R-C3: bandplanhost t_edges FAILS (a same-band second range would draw a divider) */
        if(prev && b != prev && n < max) edges[n++] = off;
#else
        if(prev && n < max) edges[n++] = off;
#endif
        prev = b; off += r->count;
    }
    return n;
}
/* The plan's hopset: every band. */
static uint32_t bp_total(void){ return bp_total_in(BP_BANDS_ALL); }
static uint32_t bp_freq_hz(uint32_t idx){ return bp_freq_hz_in(idx, BP_BANDS_ALL); }

/* Whole-plan check: every defined range must be valid, whether enabled or not — an invalid range
 * sitting disabled is a trap for whoever enables it later. Returns BP_OK or the first fault, and
 * writes the offending slot to *which. */
static int bp_check_of(const bandplan_t *p, uint32_t *which)
{
    uint32_t i;
    if(p->n > BP_MAX_RANGES){ if(which) *which = 0; return BP_E_COUNT; }
    for(i = 0; i < p->n; i++){
        int e = bp_range_check(&p->r[i]);
        if(e != BP_OK){ if(which) *which = i; return e; }
    }
    return BP_OK;
}
static int bp_check(uint32_t *which) { return bp_check_of(&g_bp, which); }   /* the live plan */

/* Serialisation for the digest — the bytes two radios must agree on, and nothing else.
 * Note: only semantic fields, in a fixed order, little-endian: no padding, no struct memcpy. A digest
 * over a struct would depend on the compiler's padding and on `_pad`, so two builds could disagree
 * about identical plans — the exact silent divergence the digest exists to catch.
 * Note: disabled ranges are excluded: two radios whose hopsets are identical must agree, regardless of
 * what either happens to be storing but not using. The digest describes the hopset, not the editor
 * state. Returns bytes written, or 0 if the buffer is too small. */
static uint32_t bp_serialise_of(const bandplan_t *p, uint8_t *out, uint32_t max)
{
    uint32_t i, n = 0;
    /* the flags byte first, and only when a flag is set: a Live plan serialises exactly as before (its digest unchanged,
     * an older build still adopts it); a Between-Overs plan is 10k+1 bytes, which an older build's deserialiser refuses
     * whole (n % 10) — never misreads. bpw_deserialise is the inverse. */
#ifndef BP_FAULT_FLAGS_ALWAYS       /* R-C3: bandplanhost t_flags FAILS (a Live plan's bytes — its digest — change) */
    if(p->flags & BP_F_KNOWN)
#endif
    { if(max < 1u) return 0u; out[n++] = (uint8_t)(p->flags & BP_F_KNOWN); }
    for(i = 0; i < p->n && i < BP_MAX_RANGES; i++){
        if(!p->r[i].on) continue;
        if(n + 10u > max) return 0u;
        out[n++] = (uint8_t)(p->r[i].base_kHz      ); out[n++] = (uint8_t)(p->r[i].base_kHz >>  8);
        out[n++] = (uint8_t)(p->r[i].base_kHz >> 16); out[n++] = (uint8_t)(p->r[i].base_kHz >> 24);
        out[n++] = (uint8_t)(p->r[i].step_Hz       ); out[n++] = (uint8_t)(p->r[i].step_Hz  >>  8);
        out[n++] = (uint8_t)(p->r[i].step_Hz  >> 16); out[n++] = (uint8_t)(p->r[i].step_Hz  >> 24);
        out[n++] = (uint8_t)(p->r[i].count         ); out[n++] = (uint8_t)(p->r[i].count    >>  8);
    }
    return n;
}

/* Replace the whole plan with a single range — the shape `hop range` has always had. Validates
 * first and changes nothing on failure: a half-applied plan is worse than a rejected one. */
static int bp_set_single(uint32_t base_kHz, uint32_t step_Hz, uint32_t count)
{
    bp_range_t r;
    if(count > 0xFFFFu) return BP_E_COUNT;
    r.base_kHz = base_kHz; r.step_Hz = step_Hz; r.count = (uint16_t)count; r.on = 1u; r._pad = 0u;
    { int e = bp_range_check(&r); if(e != BP_OK) return e; }
    for(unsigned i = 0; i < BP_MAX_RANGES; i++){ g_bp.r[i].base_kHz = 0; g_bp.r[i].step_Hz = 0;
                                                 g_bp.r[i].count = 0; g_bp.r[i].on = 0; g_bp.r[i]._pad = 0; }
    g_bp.r[0] = r; g_bp.n = 1u;
    return BP_OK;
}

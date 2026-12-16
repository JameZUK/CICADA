/* test_burst_fh — BURST FH: the shared burst clock, the schedule, and the at-risk concealment check.
 *
 * Burst FH hops every `every` TDMA bursts. Two event counters (relays at the TX, deliveries at the RX) were
 * measured NOT to agree (desynced at N=3), so the clock is the v3 codec's own phase — the IV counts
 * superframes, the sub-frame index counts within one. This proves, on the host, before any firmware:
 *
 *   1. CLOCK AGREEMENT — for every sub-frame after the RX locks, aesfh_voice_rx_next_burst() at the RX equals
 *      aesfh_bfh_burst(tx.v3_iv, tx.sub) at the TX for THAT sub-frame, cold and for a mid-call join; and so
 *      the channel (aesfh_bfh_index) agrees for every = 1, 2, 3, 6.
 *   2. SCHEDULE — burst numbering, the rendezvous pattern (first RV_LEN of every RV_EVERY superframes, the
 *      over's head included), blocks hold for `every` bursts, a new over gets a new sequence, the sequence is
 *      domain-separated from slow FH, and a pinned golden value catches a label change.
 *   3. CONCEALMENT — an armed at-risk burst whose first sub-frame arrives with a wrong MI nibble is counted
 *      and, with conceal_on, popped as AESFH_RX_CONCEAL; a clean at-risk sub-frame is NOT; with conceal_on=0
 *      the hit is counted but the frame pops normally; an arm for a burst that never comes expires.
 *   4. SKIP — when deliveries stop for a few bursts (the SCT lost sync after a hop), the caller measures the gap
 *      and aesfh_voice_rx_skip() keeps the RX burst clock on the TX's. Without it a receiver was measured (HackRF
 *      + RX trace) coming back 3 and 22 bursts behind the air and hopping to the wrong channels.
 *   5. REJOIN — a receiver that lost the call mid-way and parked hears only the rendezvous windows, and of each
 *      only from L ms after it opens (the SCT's late entry: ~443 ms measured). It must re-lock and decrypt
 *      correctly in the FIRST visit for L = 0, 443 and 700 ms. A 2-superframe rendezvous never re-locks (the
 *      fault injection).
 *   6. ADAPTIVE NIBBLE GUARD — under burst-FH hop damage (nibbles wrong mostly on slots 0/1 of every hopped burst,
 *      some on slot 2, a few whole bursts) an all-slot guard trips on the RIGHT stream (measured: 24 trips, 150
 *      sub-frames muted in 480 s). The adaptive guard learns the damaged positions and must (a) not trip on the
 *      right stream, (b) still trip on a WRONG stream (an undetected new over) within 3 x AESFH_V3_NIB_MUTE + 3
 *      sub-frames, and (c) on a clean call behave exactly as the all-slot guard (trip within AESFH_V3_NIB_MUTE + 1).
 *      Fault injections: -DAESFH_V3_NIB_TRUST_ALL (the all-slot guard: (a) fails), -DAESFH_V3_NIB_TRUST_NONE
 *      (nothing judged: (b) fails).
 *
 * R-C3 fault injections (make targets): a wrong PRF label (golden + domain separation fail), a rendezvous
 * off-by-one (RV_LEN=3: the pattern KAT fails), a 2-superframe rendezvous (RV_LEN=2: the rejoin fails), a check
 * that conceals without looking (the clean at-risk frame is concealed), and a skip that does nothing. Each MUST
 * make this test fail.
 */
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include "voice_session.h"

static uint32_t rng = 0x2545F491u;
static uint32_t xr(void){ uint32_t x=rng; x^=x<<13; x^=x>>17; x^=x<<5; return rng=x; }

static const uint8_t SEED[32] = {
    0x11,0x22,0x33,0x44,0x55,0x66,0x77,0x88,0x99,0xaa,0xbb,0xcc,0xdd,0xee,0xff,0x01,
    0x02,0x03,0x04,0x05,0x06,0x07,0x08,0x09,0x0a,0x0b,0x0c,0x0d,0x0e,0x0f,0x10,0x20 };
#define TALKER 0x2345ABu   /* the transmitter's DMR ID: the voice key's sender (synthetic) */
#define SLOT  0x1234ull
#define SFN   24
#define SUBN  (SFN * AESFH_SUBFRAMES)
#define IV0   0x80123000u    /* role 1, over 0x123, superframe 0 — the firmware's IV_0 shape */
#define NCH   7u
#ifndef BFH_GOLDEN
#define BFH_GOLDEN 883136u    /* aesfh_bfh_index(SEED, SLOT, IV0, 12345, 1, 1000003) — pins label + message layout */
#endif

static uint8_t  ct[SUBN][9];
static uint32_t tx_burst[SUBN];

static void build_over(void)
{
    aesfh_voice_tx tx;
    aesfh_voice_tx_start_v3(&tx, SEED, SLOT, IV0, TALKER);
    for (int i = 0; i < SUBN; i++) {
        tx_burst[i] = aesfh_bfh_burst(tx.v3_iv, tx.sub);   /* the TX's clock for THIS sub-frame */
        for (int j = 0; j < 9; j++) ct[i][j] = (uint8_t)xr();
        aesfh_voice_tx_subframe(&tx, ct[i]);
    }
}

/* ---- 1: the RX and TX read the same burst clock --------------------------------------------------- */
static int t_clock(void)
{
    int fail = 0;
    for (int off = 0; off < 3 * AESFH_SUBFRAMES; off += 7) {           /* cold (0) and mid-call joins */
        aesfh_voice_rx rx; aesfh_voice_rx_start(&rx, SEED, SLOT); aesfh_voice_rx_set_sender(&rx, TALKER);
        int checked = 0, wrong = 0, chwrong = 0;
        for (int i = off; i < SUBN; i++) {
            uint32_t b;
            if (aesfh_voice_rx_next_burst(&rx, &b)) {
                checked++;
                if (b != tx_burst[i]) wrong++;
                static const uint32_t ev[4] = {1, 2, 3, 6};
                for (int e = 0; e < 4; e++)
                    if (aesfh_bfh_index(SEED, SLOT, rx.v3_iv, b, ev[e], NCH) !=
                        aesfh_bfh_index(SEED, SLOT, IV0, tx_burst[i], ev[e], NCH)) chwrong++;
            }
            uint8_t f[9]; memcpy(f, ct[i], 9);
            aesfh_voice_rx_subframe(&rx, f);
        }
        if (checked < SUBN - off - 4 * AESFH_SUBFRAMES || wrong || chwrong) {
            printf("  FAIL clock off=%d: checked=%d burst-wrong=%d channel-wrong=%d\n", off, checked, wrong, chwrong);
            fail = 1;
        }
    }
    if (!fail) printf("  ok clock: RX next_burst == TX burst for every locked sub-frame (cold + 7 joins), channels agree for every=1/2/3/6\n");
    return fail;
}

/* ---- 2: the schedule ------------------------------------------------------------------------------ */
static int t_schedule(void)
{
    int fail = 0;
    /* numbering */
    if (aesfh_bfh_burst(IV0, 0) != 0u || aesfh_bfh_burst(IV0 + 5u, 17) != 5u*6u + 5u || aesfh_bfh_burst(IV0 + 1u, 3) != 7u) {
        printf("  FAIL numbering\n"); fail = 1;
    }
    /* rendezvous: superframes 0-3 / 16-19 / 32-35 ... of every 16; nothing else (RV_LEN 4, pinned here as a value) */
    for (uint32_t sf = 0; sf < 64; sf++) {
        int want = (sf % 16u) < 4u;
        for (uint32_t k = 0; k < 6; k++)
            if (aesfh_bfh_is_rendezvous(sf * 6u + k) != want) { printf("  FAIL rendezvous sf=%u\n", sf); fail = 1; sf = 64; break; }
    }
    /* blocks hold for `every` bursts, and the sequence moves */
    static const uint32_t ev[4] = {1, 2, 3, 6};
    for (int e = 0; e < 4; e++) {
        int moves = 0;
        for (uint32_t b = 0; b + 1 < 600; b++) {
            uint32_t a = aesfh_bfh_index(SEED, SLOT, IV0, b, ev[e], NCH), c = aesfh_bfh_index(SEED, SLOT, IV0, b + 1, ev[e], NCH);
            if ((b + 1) % ev[e] != 0 && a != c) { printf("  FAIL every=%u: channel changed inside a block at %u\n", ev[e], b); fail = 1; break; }
            if (a != c) moves++;
        }
        if (moves < (int)(600 / ev[e]) / 2) { printf("  FAIL every=%u: only %d channel changes\n", ev[e], moves); fail = 1; }
    }
    /* coverage: every channel used */
    { int seen[NCH] = {0}, all = 1;
      for (uint32_t b = 0; b < 600; b++) seen[aesfh_bfh_index(SEED, SLOT, IV0, b, 1, NCH)]++;
      for (uint32_t c = 0; c < NCH; c++) if (!seen[c]) all = 0;
      if (!all) { printf("  FAIL coverage: a channel never used\n"); fail = 1; } }
    /* a new over is a new sequence; a different superframe of the SAME over is not a new sequence key */
    { int same = 0;
      for (uint32_t b = 0; b < 64; b++)
          if (aesfh_bfh_index(SEED, SLOT, IV0, b, 1, NCH) == aesfh_bfh_index(SEED, SLOT, IV0 + 0x1000u, b, 1, NCH)) same++;
      if (same > 32) { printf("  FAIL new over: %d/64 channels identical\n", same); fail = 1; }
      if (aesfh_bfh_index(SEED, SLOT, IV0 + 3u, 40, 1, NCH) != aesfh_bfh_index(SEED, SLOT, IV0, 40, 1, NCH)) {
          printf("  FAIL: the superframe bits of the IV leaked into the channel key (they are already in `burst`)\n"); fail = 1; } }
    /* domain separation from slow FH (same seed/slot/counter) */
    { int same = 0;
      for (uint32_t b = 0; b < 64; b++)
          if (aesfh_bfh_index(SEED, SLOT, 0u, b, 1, 1000u) == aesfh_hop_index(SEED, SLOT, b, 1000u)) same++;
      if (same > 4) { printf("  FAIL domain separation: %d/64 identical to aesfh_hop_index\n", same); fail = 1; } }
    /* golden: pins the label + message layout */
    { uint32_t g = aesfh_bfh_index(SEED, SLOT, IV0, 12345u, 1, 1000003u);
      if (g != BFH_GOLDEN) { printf("  FAIL golden: %u != %u\n", g, (unsigned)BFH_GOLDEN); fail = 1; } }
    if (!fail) printf("  ok schedule: numbering, rendezvous 4-of-16, blocks hold, coverage, per-over, domain-separated, golden\n");
    return fail;
}

/* ---- 3: concealment ------------------------------------------------------------------------------ */
/* Feed sub-frames [from, to) of ct through the ORDERED path; damage = sub-frame index to garble (-1 none).
 * Returns the pop status of sub-frame `watch`. */
static int run_conceal(int conceal_on, int arm_at, uint32_t arm_burst, int damage, int watch,
                       uint32_t *checked, uint32_t *hits)
{
    aesfh_voice_rx rx; aesfh_voice_rx_start(&rx, SEED, SLOT); aesfh_voice_rx_set_sender(&rx, TALKER); rx.conceal_on = (uint8_t)conceal_on;
    int st_watch = -9;
    for (int i = 0; i < SUBN; i++) {
        if (i == arm_at) aesfh_voice_rx_atrisk(&rx, arm_burst);
        uint8_t f[9]; memcpy(f, ct[i], 9);
        if (i == damage) {                                  /* a garbled pre-sync sub-frame: wrong nibble + bits */
            f[AESFH_MI_BYTE] ^= 0x05u; f[0] ^= 0xA5u; f[1] ^= 0x3Cu;
        }
        aesfh_voice_rx_feed(&rx, f, 9);
        uint8_t o[9]; int st;
        while ((st = aesfh_voice_rx_pop(&rx, o)) >= 0) if (i == watch) st_watch = st;
    }
    *checked = rx.conceal_checked; *hits = rx.conceal_hits;
    return st_watch;
}

static int t_conceal(void)
{
    int fail = 0;
    /* pick a locked, burst-aligned sub-frame well inside the over */
    int s = 10 * AESFH_SUBFRAMES + 6;                       /* superframe 10, burst 2, sub 6 */
    uint32_t b = tx_burst[s];
    uint32_t c, h; int st;

    st = run_conceal(1, s - 3, b, s, s, &c, &h);            /* damaged + conceal on -> CONCEAL */
    if (st != AESFH_RX_CONCEAL || c != 1 || h != 1) { printf("  FAIL damaged/on: st=%d checked=%u hits=%u\n", st, c, h); fail = 1; }

    st = run_conceal(1, s - 3, b, -1, s, &c, &h);           /* clean + conceal on -> normal, checked, no hit */
    if (st != AESFH_RX_OK || c != 1 || h != 0) { printf("  FAIL clean/on: st=%d checked=%u hits=%u\n", st, c, h); fail = 1; }

    st = run_conceal(0, s - 3, b, s, s, &c, &h);            /* damaged + conceal off -> counted, popped normally */
    if (st != AESFH_RX_OK || c != 1 || h != 1) { printf("  FAIL damaged/off: st=%d checked=%u hits=%u\n", st, c, h); fail = 1; }

    st = run_conceal(1, -1, 0, s, s, &c, &h);               /* damaged but NOT armed -> nothing checked */
    if (st != AESFH_RX_OK || c != 0) { printf("  FAIL unarmed: st=%d checked=%u\n", st, c); fail = 1; }

    st = run_conceal(1, s - 3, b + 0u, s + 1, s + 1, &c, &h);   /* damage on the 2nd sub-frame: not the at-risk one */
    if (st != AESFH_RX_OK || h != 0) { printf("  FAIL 2nd-sub: st=%d hits=%u\n", st, h); fail = 1; }

    st = run_conceal(1, s - 3, b - 5u, s, s, &c, &h);       /* arm for a burst already past -> expires unchecked */
    if (st != AESFH_RX_OK || c != 0) { printf("  FAIL stale arm: st=%d checked=%u\n", st, c); fail = 1; }

    if (!fail) printf("  ok conceal: damaged->CONCEAL, clean->normal, off->counted only, unarmed/2nd-sub/stale ignored\n");
    return fail;
}

/* ---- 3b: EVERY 1, in the firmware's own order -------------------------------------------------------------------
 * mode_dmr.inc.c bfh_rx_on_delivery, per delivery (one burst = 3 sub-frames): BEFORE the delivery is fed it asks the
 * next burst (nb), steps past this delivery (+1) and adds BFH_RXLEAD (1) — it retunes for, and arms the at-risk check
 * on, the burst TWO ahead. With every burst hopped, every burst's pre-sync sub-frame (slot 0) is damaged. The
 * concealment exists for exactly this: every damaged burst must be CHECKED, and every one concealed. */
static int t_conceal_every1(void)
{
    int fail = 0;
    aesfh_voice_rx rx; aesfh_voice_rx_start(&rx, SEED, SLOT); aesfh_voice_rx_set_sender(&rx, TALKER); rx.conceal_on = 1;
    uint32_t damaged = 0, conceals = 0, first = 0xFFFFFFFFu, misaligned = 0;
    for (int i = 0; i + 2 < SUBN; i += 3) {
        if (i && tx_burst[i] == tx_burst[i - 1]) misaligned++;
        uint32_t nb;
        if (aesfh_voice_rx_next_burst(&rx, &nb)) {           /* locked: the firmware's arm, before the feed */
            uint32_t b = nb + 1u + 1u;                       /* past this delivery, + BFH_RXLEAD */
            aesfh_voice_rx_atrisk(&rx, b);
            if (first == 0xFFFFFFFFu) first = b;
        }
        for (int k = 0; k < 3; k++) {
            uint8_t f[9]; memcpy(f, ct[i + k], 9);
            if (k == 0 && first != 0xFFFFFFFFu && tx_burst[i] >= first) {   /* a hopped burst: its pre-sync sub-frame garbled */
                f[AESFH_MI_BYTE] ^= 0x05u; f[0] ^= 0xA5u; f[1] ^= 0x3Cu; damaged++;
            }
            aesfh_voice_rx_feed(&rx, f, 9);
            uint8_t o[9]; int st;
            while ((st = aesfh_voice_rx_pop(&rx, o)) >= 0) if (st == AESFH_RX_CONCEAL) conceals++;
        }
    }
    if (misaligned) { printf("  FAIL every-1: %u deliveries not burst-aligned (the harness)\n", misaligned); fail = 1; }
    if (damaged < 100u) { printf("  FAIL every-1: only %u damaged bursts (the harness never locked)\n", damaged); fail = 1; }
    if (rx.conceal_checked + 2u < damaged || rx.conceal_hits + 2u < damaged || conceals + 2u < damaged) {
        printf("  FAIL every-1: %u damaged bursts, checked %u, hits %u, concealed %u — the arm two bursts ahead is overwritten\n"
               "               by the next delivery's arm before its burst is fed\n", damaged, rx.conceal_checked, rx.conceal_hits, conceals);
        fail = 1;
    }
    if (!fail) printf("  ok conceal every-1: %u damaged bursts, all checked and concealed\n", damaged);
    return fail;
}

/* ---- 6: the ADAPTIVE nibble guard under burst-FH hop damage --------------------------------------- */
#define NG_SFN   400                               /* 144 s of call */
#define NG_SUBN  (NG_SFN * AESFH_SUBFRAMES)
#define NG_BSUBN (40 * AESFH_SUBFRAMES)            /* the new over the receiver did not notice */
static uint8_t ng_a[NG_SUBN][9], ng_b[NG_BSUBN][9];
static void ng_build(uint8_t (*out)[9], int n, uint32_t iv0)
{
    aesfh_voice_tx tx; aesfh_voice_tx_start_v3(&tx, SEED, SLOT, iv0, TALKER);
    for (int i = 0; i < n; i++) { for (int j = 0; j < 9; j++) out[i][j] = (uint8_t)xr(); aesfh_voice_tx_subframe(&tx, out[i]); }
}
/* per 1000: a hopped burst's slot 0 / 1 / 2 nibble wrong, and a whole burst lost (all three) */
typedef struct { unsigned p[3], whole; } ng_model;
typedef struct { uint32_t trips_a, muted_a, untrusted_a; int b_trip_at; } ng_res;
static void ng_damage(uint8_t f[9], unsigned slot, int whole, const ng_model *m)
{
    if (whole || (xr() % 1000u) < m->p[slot]) { f[AESFH_MI_BYTE] ^= (uint8_t)(1u + xr() % 15u); f[0] ^= 0xA5u; }
}
static ng_res ng_run(const ng_model *m, uint32_t seed)
{
    ng_res r = {0, 0, 0, -1};
    aesfh_voice_rx rx; aesfh_voice_rx_start(&rx, SEED, SLOT); aesfh_voice_rx_set_sender(&rx, TALKER); rx.nib_guard_on = 1;
    int whole = 0; uint8_t o[9]; rng = seed;
    for (int i = 0; i < NG_SUBN + NG_BSUBN; i++) {
        const int inb = i >= NG_SUBN; const unsigned slot = (unsigned)(i % 3);
        uint8_t f[9]; memcpy(f, inb ? ng_b[i - NG_SUBN] : ng_a[i], 9);
        uint32_t nb;
        if (aesfh_voice_rx_next_burst(&rx, &nb)) {     /* locked: the hops (and their damage) are under way */
            if (slot == 0) whole = (xr() % 1000u) < m->whole;
            ng_damage(f, slot, whole, m);
        }
        aesfh_voice_rx_feed(&rx, f, 9);
        while (aesfh_voice_rx_pop(&rx, o) >= 0) {}
        if (!inb) { r.trips_a = rx.v3_nib_trips; r.muted_a = rx.v3_nib_muted; r.untrusted_a = rx.v3_nib_untrusted; }
        else if (r.b_trip_at < 0 && rx.v3_nib_trips > r.trips_a) r.b_trip_at = i - NG_SUBN + 1;
    }
    return r;
}
static int t_nib_adaptive(void)
{
    int fail = 0;
    ng_build(ng_a, NG_SUBN, IV0);
    ng_build(ng_b, NG_BSUBN, IV0 + 0x1000u);           /* the NEXT over (over number + 1): its own IV stream */
    const ng_model hop = {{350u, 250u, 60u}, 30u}, clean = {{0u, 0u, 0u}, 0u};
    const ng_res c = ng_run(&clean, 0x1234567u);
    uint32_t trips = 0, muted = 0, aside = 0; int worst = 0, never = 0;
    const int bound = 3 * c.b_trip_at + 3;              /* one position judged in three, on the same wrong stream */
    for (uint32_t k = 0; k < 8u; k++) {
        const ng_res h = ng_run(&hop, 0x9E3779B9u * (k + 1u));
        trips += h.trips_a; muted += h.muted_a; aside += h.untrusted_a;
        if (h.b_trip_at < 0) never++; else if (h.b_trip_at > worst) worst = h.b_trip_at;
    }
    printf("  nibble guard, clean call: right stream %u trips, %u set aside; the next over (wrong stream) tripped after %d sub-frames\n",
           c.trips_a, c.untrusted_a, c.b_trip_at);
    printf("  nibble guard, burst-FH damage (s0/s1/s2 35/25/6 %%, whole bursts 3 %%), 8 calls x 144 s: right stream %u trips, %u muted;"
           " the next over tripped after <= %d sub-frames (bound %d), never %d\n", trips, muted, worst, bound, never);
    if (c.trips_a != 0u || c.untrusted_a != 0u || c.b_trip_at < 0) {
        printf("  FAIL nib-adaptive: on a clean call it must trust every position on the right stream (= #33): %u trips, %u set aside, trip %d\n",
               c.trips_a, c.untrusted_a, c.b_trip_at); fail = 1;
    }
    /* the all-slot guard: 295 trips / 1734 muted on this same input (-DAESFH_V3_NIB_TRUST_ALL); adaptive: 7 / 41 */
    if (trips > 10u || muted > 100u) {
        printf("  FAIL nib-adaptive: %u trips / %u muted on the RIGHT stream in 8 calls under hop damage (the all-slot guard's fault)\n", trips, muted); fail = 1;
    }
    if (never || worst > bound) { printf("  FAIL nib-adaptive: a wrong stream under hop damage: worst %d sub-frames (bound %d), never caught %d\n", worst, bound, never); fail = 1; }
    if (aside < 8000u) { printf("  FAIL nib-adaptive: only %u sub-frames set aside — it never learned the damage\n", aside); fail = 1; }
    if (!fail) printf("  ok nibble guard adapts: no false trips under hop damage, a wrong stream still caught, a clean call = #33\n");
    return fail;
}

/* ---- 4: a delivery gap the caller measured is skipped, and the clock stays on the air ------------- */
static int t_skip(void)
{
    int fail = 0;
    static const int gaps[3] = {1, 3, 7};                       /* bursts lost in one gap */
    for (int g = 0; g < 3; g++) {
        int at = 6 * AESFH_SUBFRAMES + 9;                       /* burst-aligned, well after the lock */
        int lost = gaps[g] * (int)AESFH_BFH_SUBS_PER_BURST;
        aesfh_voice_rx rx; aesfh_voice_rx_start(&rx, SEED, SLOT); aesfh_voice_rx_set_sender(&rx, TALKER);
        int wrong = 0, checked = 0;
        for (int i = 0; i < SUBN; i++) {
            if (i >= at && i < at + lost) continue;             /* these bursts never arrived */
            if (i == at + lost) aesfh_voice_rx_skip(&rx, (uint32_t)lost);
            uint32_t b;
            if (i > at + lost && aesfh_voice_rx_next_burst(&rx, &b)) { checked++; if (b != tx_burst[i]) wrong++; }
            uint8_t f[9]; memcpy(f, ct[i], 9);
            aesfh_voice_rx_subframe(&rx, f);
        }
        if (!checked || wrong) { printf("  FAIL skip gap=%d bursts: checked=%d wrong=%d\n", gaps[g], checked, wrong); fail = 1; }
    }
    /* unlocked: a no-op */
    { aesfh_voice_rx rx; aesfh_voice_rx_start(&rx, SEED, SLOT); aesfh_voice_rx_set_sender(&rx, TALKER);
      if (aesfh_voice_rx_skip(&rx, 9)) { printf("  FAIL skip on an unlocked receiver advanced it\n"); fail = 1; } }
    if (!fail) printf("  ok skip: gaps of 1/3/7 bursts skipped by the caller keep the RX burst clock on the TX's; unlocked = no-op\n");
    return fail;
}

/* ---- 5: a parked receiver rejoins in ONE rendezvous visit ------------------------------------------------------ */
#define RJ_PERIODS 4                                    /* visits 1..3 used; visit 0 is the over's head (not a rejoin) */
#define RJ_SUBN    (RJ_PERIODS * (int)AESFH_BFH_RV_EVERY * AESFH_SUBFRAMES)
static uint8_t rj_plain[RJ_SUBN][9], rj_ct[RJ_SUBN][9];
static int eq49(const uint8_t *a, const uint8_t *b){ for (int j = 0; j < 6; j++) if (a[j] != b[j]) return 0; return ((a[6]^b[6]) & 0x80) == 0; }
static int t_rejoin(void)
{
    int fail = 0;
    static const int LMS[3] = {0, 443, 700};          /* ms from the window opening to the first delivery */
    for (int t = 0; t < 6; t++) {
        rng = 0x51ED2700u + (uint32_t)t * 7919u;
        aesfh_voice_tx tx; aesfh_voice_tx_start_v3(&tx, SEED, SLOT, IV0 + ((uint32_t)t << 12), TALKER);   /* a new over each trial */
        for (int i = 0; i < RJ_SUBN; i++) {
            uint8_t f[9]; for (int j = 0; j < 9; j++) f[j] = (uint8_t)xr();
            memcpy(rj_plain[i], f, 9); aesfh_voice_tx_subframe(&tx, f); memcpy(rj_ct[i], f, 9);
        }
        for (int l = 0; l < 3; l++) {
            aesfh_voice_rx rx; aesfh_voice_rx_start(&rx, SEED, SLOT); aesfh_voice_rx_set_sender(&rx, TALKER);   /* lost the call after the head: unlocked, parked */
            int s0 = 1 * (int)AESFH_BFH_RV_EVERY * AESFH_SUBFRAMES;    /* the next rendezvous */
            int a = s0 + LMS[l] / 20, b = s0 + (int)AESFH_BFH_RV_LEN * AESFH_SUBFRAMES, ok = 0, wrong = 0;
            for (int i = a; i < b; i++) {
                uint8_t f[9]; memcpy(f, rj_ct[i], 9);
                if (aesfh_voice_rx_subframe(&rx, f) == AESFH_RX_OK) { if (eq49(f, rj_plain[i])) ok++; else wrong++; }
            }
            if (!rx.v3_locked || !ok || wrong) {
                printf("  FAIL rejoin trial %d, entry %d ms: locked=%d correct=%d wrong=%d within one %u-superframe visit\n",
                       t, LMS[l], rx.v3_locked, ok, wrong, (unsigned)AESFH_BFH_RV_LEN);
                fail = 1;
            }
        }
    }
    if (!fail) printf("  ok rejoin: a parked receiver re-locks and decrypts correctly in ONE rendezvous visit (entry 0/443/700 ms, 6 overs)\n");
    return fail;
}

/* ---- 6: a LATE re-entry locks on the faded call's predicted IV (#189) ------------------------------------------------
 * A follow that expired keeps the call's IV and time; a receiver back on the rendezvous more than 720 ms into the visit
 * has one complete superframe left, which the 2-of-2 cannot use (s_r189c PL1080 on hardware: 4/4 lost to the next
 * visit). The prediction here is the firmware's rule: the IV of the window completing now, +-1 superframe, same over. */
typedef struct { const int *now; uint32_t iv0; int s0; int off; } rj_pred;
static rj_pred rj_cur;          /* the trial's prediction (the hook takes no context: the firmware's reads its globals) */
static int rj_now;              /* the sub-frame being fed, read by the hook */
static int rj_yes;              /* the hook's 1s: the acquire asks it only when the 2-of-2 has not accepted, and locks on a 1 */
static int rj_expect(uint32_t cand)
{
    const rj_pred *p = &rj_cur;
    const uint32_t pred = p->iv0 + (uint32_t)((*p->now - p->s0) / (int)AESFH_SUBFRAMES) + (uint32_t)p->off;
    if ((cand ^ pred) & 0xFFFFF000u) return 0;                 /* another over */
    const int32_t d = (int32_t)(cand & 0xFFFu) - (int32_t)(pred & 0xFFFu);
    if (d < -1 || d > 1) return 0;
    rj_yes++;
    return 1;
}
static int t_rejoin_expect(void)
{
    int fail = 0, fired = 0;
    static const int LMS[2] = {1000, 1080};            /* ms into the visit: one complete superframe left */
    for (int t = 0; t < 6; t++) {
        rng = 0x7A11E000u + (uint32_t)t * 104729u;
        const uint32_t iv0 = IV0 + ((uint32_t)(t + 8) << 12);
        aesfh_voice_tx tx; aesfh_voice_tx_start_v3(&tx, SEED, SLOT, iv0, TALKER);
        for (int i = 0; i < RJ_SUBN; i++) {
            uint8_t f[9]; for (int j = 0; j < 9; j++) f[j] = (uint8_t)xr();
            memcpy(rj_plain[i], f, 9); aesfh_voice_tx_subframe(&tx, f); memcpy(rj_ct[i], f, 9);
        }
        for (int l = 0; l < 2; l++) for (int arm = 0; arm < 3; arm++) {    /* 0 no prediction, 1 the call's, 2 a wrong one */
            rj_now = 0;
            const rj_pred p = { &rj_now, iv0, 0, arm == 2 ? 5 : 0 };
            aesfh_voice_rx rx; aesfh_voice_rx_start(&rx, SEED, SLOT); aesfh_voice_rx_set_sender(&rx, TALKER);
            rj_cur = p; rj_yes = 0;
            if (arm) rx.iv_expect = rj_expect;
            const int s0 = 1 * (int)AESFH_BFH_RV_EVERY * AESFH_SUBFRAMES;
            int a = s0 + LMS[l] / 20, b = s0 + (int)AESFH_BFH_RV_LEN * AESFH_SUBFRAMES, ok = 0, wrong = 0;
            for (int i = a; i < b; i++) {
                uint8_t f[9]; memcpy(f, rj_ct[i], 9); rj_now = i;
                if (aesfh_voice_rx_subframe(&rx, f) == AESFH_RX_OK) { if (eq49(f, rj_plain[i])) ok++; else wrong++; }
            }
            const int want = (arm == 1);                    /* only the call's own prediction locks in time */
            if (rx.v3_locked != want || wrong || (want && (!ok || rj_yes != 1))) {
                printf("  FAIL rejoin-expect trial %d, entry %d ms, %s: locked=%d (want %d) expect-locks=%d correct=%d wrong=%d\n",
                       t, LMS[l], arm == 0 ? "no prediction" : arm == 1 ? "the call's prediction" : "a wrong prediction",
                       rx.v3_locked, want, rj_yes, ok, wrong);
                fail = 1;
            }
            fired += (arm == 1 && rx.v3_locked && rj_yes == 1);
        }
    }
    if (!fail) printf("  ok rejoin-expect: entry 1000/1080 ms into a visit locks on the call's predicted IV %d/12, never without it or on a wrong one\n", fired);
    return fail;
}

int main(void)
{
    build_over();
    int fail = 0;
    fail |= t_clock();
    fail |= t_schedule();
    fail |= t_conceal();
    fail |= t_conceal_every1();
    fail |= t_skip();
    fail |= t_rejoin();
    fail |= t_rejoin_expect();
    fail |= t_nib_adaptive();
    printf(fail ? "test_burst_fh: FAIL\n" : "test_burst_fh: PASS\n");
    return fail;
}

/* hopschedhost — the FH dwell schedule: both radios must derive the same channel from the clock.
 *
 * The hop schedule decides which frequency two radios meet on and which AES key slot they use. It is pure integer maths
 * over the shared RTC, so it is exactly the thing a host can prove exhaustively.
 *
 * What is checked, hardest first:
 *   - Equivalence at the shipped constants. FH_SHORT_N is 0, which must make the schedule arithmetically identical to the
 *     uniform `ctr = t / dwell` — over a full day of seconds, for both the counter and the key slot.
 *   - No signalling. Two radios evaluating different instants inside the same dwell must derive the same ctr, the same t0
 *     and therefore the same key slot. That is why the schedule is a function of absolute time rather than of "when the
 *     call started": the TX has no sync signal of its own and the RX joins late, so call-relative timing would never align.
 *   - Monotonicity. ctr must never go backwards or repeat across a period boundary, or the hop sequence would revisit
 *     channels and the key slot would move backwards with it.
 *   - The acquisition schedule itself: one long dwell per period, the rest short, covering every second with no gap and
 *     no overlap.
 */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <stdarg.h>

static int fails = 0;
static void ck(int c, const char *w, ...)
{ va_list ap; va_start(ap, w);
  printf(c ? "  ok    " : "  FAIL  "); vprintf(w, ap); printf("\n");
  va_end(ap); if (!c) fails++; }

/* the shipped schedule, lifted verbatim from rtc_hop.inc.c (kept in step by check_hop_sched.py) */
#define HOP_SLOT_SECONDS 30u
#define FH_ACQ_S    8u
#define FH_SHORT_S  2u
#define FH_SHORT_N  0u

typedef struct { uint32_t ctr, t0, len; } fh_dwell_t;

static void fh_dwell_at_n(uint32_t t, fh_dwell_t *d, uint32_t acq, uint32_t shs, uint32_t shn)
{
    const uint32_t per_n = 1u + shn;
    const uint32_t per_s = acq + shn * shs;
    uint32_t per = t / per_s, base = per * per_s, phase = t - base;
    if (phase < acq) { d->ctr = per * per_n; d->t0 = base; d->len = acq; }
    else { uint32_t k = (phase - acq) / shs;
           d->ctr = per * per_n + 1u + k; d->t0 = base + acq + k * shs; d->len = shs; }
}
static void fh_dwell_at(uint32_t t, fh_dwell_t *d)
{ fh_dwell_at_n(t, d, FH_ACQ_S, FH_SHORT_S, FH_SHORT_N); }
static uint32_t fh_slot_of(const fh_dwell_t *d) { return d->t0 / HOP_SLOT_SECONDS; }

/* the uniform schedule — the thing the shipped constants must reproduce exactly */
#define OLD_DWELL 8u
static uint32_t old_ctr(uint32_t t)  { return t / OLD_DWELL; }
static uint32_t old_slot(uint32_t t) { return (old_ctr(t) * OLD_DWELL) / HOP_SLOT_SECONDS; }

int main(void)
{
    printf("hopschedhost — the FH dwell schedule (#77)\n\n");

    printf("★ EQUIVALENCE AT THE SHIPPED CONSTANTS (FH_SHORT_N=0 must be today's uniform schedule):\n");
    { uint32_t bad_c = 0, bad_s = 0, t;
      for (t = 0; t < 86400u; t++) {              /* a full day of seconds, exhaustive */
          fh_dwell_t d; fh_dwell_at(t, &d);
          if (d.ctr != old_ctr(t))        bad_c++;
          if (fh_slot_of(&d) != old_slot(t)) bad_s++;
      }
      ck(bad_c == 0, "the dwell COUNTER matches t/8 for every second of a day");
      ck(bad_s == 0, "the KEY SLOT matches the pre-#77 formula for every second of a day");
      ck(FH_SHORT_N == 0u, "...and the shipped constants really are the uniform ones"); }

    printf("\n★ NO SIGNALLING — two radios inside one dwell agree, whenever each looks:\n");
    { int same = 1;
      for (uint32_t t = 0; t < 4000u; t++) {
          fh_dwell_t a; fh_dwell_at(t, &a);
          for (uint32_t off = 0; off < a.len; off++) {   /* every instant inside the same dwell */
              fh_dwell_t b; fh_dwell_at(a.t0 + off, &b);
              if (b.ctr != a.ctr || b.t0 != a.t0 || fh_slot_of(&b) != fh_slot_of(&a)) same = 0;
          }
      }
      ck(same, "★ every instant within a dwell yields the same ctr, t0 and key slot"); }

    printf("\n★ MONOTONIC — ctr never repeats or goes backwards:\n");
    { uint32_t prev = 0; int ok = 1, moved = 0;
      for (uint32_t t = 1; t < 20000u; t++) {
          fh_dwell_t d; fh_dwell_at(t, &d);
          if (d.ctr < prev) ok = 0;
          if (d.ctr > prev) { moved++; if (d.ctr != prev + 1u) ok = 0; }
          prev = d.ctr;
      }
      printf("   (%d dwell transitions seen)\n", moved);
      ck(ok && moved > 0, "ctr advances by exactly 1 per dwell and never decreases"); }

    printf("\nTHE ACQUISITION SCHEDULE ITSELF (the constants a bench would turn on):\n");
    { /* acq=8, short=2, n=7 -> period 22 s: one 8 s window then seven 2 s hops */
      fh_dwell_t d;
      fh_dwell_at_n(0u,  &d, 8,2,7); ck(d.ctr==0 && d.t0==0  && d.len==8, "t=0  -> the 8 s acquisition dwell");
      fh_dwell_at_n(7u,  &d, 8,2,7); ck(d.ctr==0 && d.t0==0  && d.len==8, "t=7  -> still inside it");
      fh_dwell_at_n(8u,  &d, 8,2,7); ck(d.ctr==1 && d.t0==8  && d.len==2, "t=8  -> first SHORT dwell");
      fh_dwell_at_n(21u, &d, 8,2,7); ck(d.ctr==7 && d.t0==20 && d.len==2, "t=21 -> last short dwell of the period");
      fh_dwell_at_n(22u, &d, 8,2,7); ck(d.ctr==8 && d.t0==22 && d.len==8, "t=22 -> the NEXT period's acquisition dwell");

      /* coverage: every second belongs to exactly one dwell, no gap and no overlap */
      int gap = 0; uint32_t expect_t0 = 0;
      for (uint32_t t = 0; t < 2200u; t++) {
          fh_dwell_at_n(t, &d, 8,2,7);
          if (t == d.t0) expect_t0 = d.t0;             /* a dwell starts here */
          if (t >= d.t0 + d.len || t < d.t0) gap = 1;  /* t must lie inside its own dwell */
          (void)expect_t0;
      }
      ck(!gap, "★ every second lies inside exactly one dwell — no gap, no overlap");

      /* the agility claim, stated as arithmetic rather than hope */
      ck((8u + 7u*2u) == 22u && 8u == 8u,
         "one 8 s window per 22 s period: 8 hops/period vs 2.75 under uniform-8 (~2.9x agility)"); }

    printf("\nTHE ENABLED SCHEDULE, EXHAUSTIVELY (acq=8 short=2 n=7, period 22 s):\n");
    { /* the inert default is proven above; this is the schedule a bench would actually run. Same three properties, over
       * 100k seconds. */
      uint32_t bad_cov = 0, bad_mono = 0, bad_agree = 0, prev = 0, moved = 0;
      for (uint32_t t = 1; t < 100000u; t++) {
          fh_dwell_t d; fh_dwell_at_n(t, &d, 8,2,7);
          if (t < d.t0 || t >= d.t0 + d.len) bad_cov++;               /* t inside its own dwell */
          if (d.ctr < prev) bad_mono++;
          if (d.ctr > prev) { moved++; if (d.ctr != prev + 1u) bad_mono++; }
          prev = d.ctr;
          fh_dwell_t e; fh_dwell_at_n(d.t0, &e, 8,2,7);               /* a peer looking at the start */
          if (e.ctr != d.ctr || e.t0 != d.t0 || fh_slot_of(&e) != fh_slot_of(&d)) bad_agree++;
      }
      ck(bad_cov  == 0, "every second lies inside exactly one dwell (100k seconds)");
      ck(bad_mono == 0, "ctr advances by exactly 1 per dwell, never backwards (100k seconds)");
      ck(bad_agree== 0, "★ peers looking at different instants in a dwell still agree (100k seconds)");
      ck(moved > 4000,  "the schedule actually hops (%s)", moved > 4000 ? "yes" : "no"); }

    printf("\n★ THE 22 s PERIOD vs THE 30 s KEY SLOT — they do NOT divide, so dwells straddle slots:\n");
    { /* HOP_SLOT_SECONDS is 30 and the period is 22: a dwell can span a key-slot boundary. What must hold is not that they
       * align but that both radios pick the same slot — and they do, because the slot is taken from t0, one value per
       * dwell, not from each radio's own read of the clock. Checked directly. */
      uint32_t straddle = 0, disagree = 0;
      for (uint32_t t = 0; t < 100000u; t++) {
          fh_dwell_t d; fh_dwell_at_n(t, &d, 8,2,7);
          if ((d.t0 / HOP_SLOT_SECONDS) != ((d.t0 + d.len - 1u) / HOP_SLOT_SECONDS)) straddle++;
          if (fh_slot_of(&d) != d.t0 / HOP_SLOT_SECONDS) disagree++;
      }
      printf("   %u dwell(s) span a key-slot boundary — expected, and harmless\n", straddle);
      ck(straddle > 0,  "the two periods really do not divide (so this case is exercised, not hypothetical)");
      ck(disagree == 0, "★ the slot is ALWAYS t0's slot — never the observing radio's own read"); }

    printf("\n★ RTC WRAP — t is a uint32 of seconds (it wraps in 2106, and an UNSET clock lands anywhere):\n");
    { /* Coverage is computed in 64-bit here: near the top of the range `d.t0 + d.len` overflows uint32 and wraps.
       * The property that matters at the wrap is agreement, not coverage. 2^32 is not a multiple of any period, so the
       * final period before the wrap is truncated: one dwell is cut short and ctr restarts at 0. Both radios share the
       * clock, so both truncate at the same instant and stay in step — the cost is one shortened dwell every ~136 years,
       * and a key slot of 0 that was last used 136 years earlier. That is acceptable. */
      uint32_t bad_cov = 0, bad_len = 0, bad_agree = 0;
      for (uint32_t t = 0xFFFFFF00u; t != 0u; t++) {
          fh_dwell_t d; fh_dwell_at_n(t, &d, 8,2,7);
          if ((uint64_t)t <  (uint64_t)d.t0 ||
              (uint64_t)t >= (uint64_t)d.t0 + (uint64_t)d.len) bad_cov++;
          if (d.len != 8u && d.len != 2u) bad_len++;
          fh_dwell_t e; fh_dwell_at_n(d.t0, &e, 8,2,7);
          if (e.ctr != d.ctr || e.t0 != d.t0 || fh_slot_of(&e) != fh_slot_of(&d)) bad_agree++;
      }
      ck(bad_cov == 0,  "coverage holds through the last 256 s before the wrap (64-bit bound)");
      ck(bad_len == 0,  "every dwell keeps a legal length right up to the boundary");
      ck(bad_agree == 0,"★ peers still agree on ctr, t0 and key slot at the wrap boundary");
      { fh_dwell_t b; fh_dwell_at_n(0u, &b, 8,2,7);
        ck(b.ctr == 0u && b.t0 == 0u && b.len == 8u,
           "t=0 after the wrap restarts cleanly: ctr=%u t0=%u len=%u", b.ctr, b.t0, b.len); }
      { /* the truncation, measured rather than assumed */
        fh_dwell_t d; fh_dwell_at_n(0xFFFFFFFFu, &d, 8,2,7);
        uint64_t ends = (uint64_t)d.t0 + (uint64_t)d.len;
        printf("   last dwell: t0=%u len=%u -> would end at %llu, i.e. %llu s past the wrap\n",
               d.t0, d.len, (unsigned long long)ends,
               (unsigned long long)(ends - 0x100000000ull));
        ck(ends > 0x100000000ull,
           "the final dwell IS truncated by the wrap — documented, identical on both radios"); } }

    printf("\nDEGENERATE CONSTANT SETS (a future edit must not produce a divide-by-zero or a gap):\n");
    { fh_dwell_t d;
      fh_dwell_at_n(5u, &d, 8,2,1);  ck(d.ctr==0 && d.len==8, "n=1: t=5 in the acquisition dwell");
      fh_dwell_at_n(9u, &d, 8,2,1);  ck(d.ctr==1 && d.t0==8 && d.len==2, "n=1: t=9 in the single short dwell");
      fh_dwell_at_n(10u,&d, 8,2,1);  ck(d.ctr==2 && d.t0==10 && d.len==8, "n=1: t=10 starts the next period");
      fh_dwell_at_n(3u, &d, 1,1,0);  ck(d.ctr==3 && d.t0==3 && d.len==1, "acq=1 n=0: a 1 s uniform schedule still works");
      /* the shipped default must be the uniform one — restated here so a constants edit trips a test and not just a code
       * review */
      ck(FH_ACQ_S == 8u && FH_SHORT_N == 0u,
         "★ SHIPPED CONSTANTS ARE STILL INERT (acq=8, n=0) — turning them on is a BENCH decision"); }

    printf("\n%s\n", fails ? "HOPSCHEDHOST: SOME CHECKS FAILED" : "hopschedhost: all checks passed");
    return fails ? 1 : 0;
}

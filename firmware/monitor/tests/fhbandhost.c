/* fhbandhost — host self-check of fhband.h (Band Change: between overs). No hardware.
 * The band rule (an over never leaves its band; a one-band plan is untouched) and the dual-watch search (dwell, hold on
 * activity, cut when it stops). FHB_SRC lets the Makefile substitute a mutant copy; each must fail (R-C3). */
#include <stdio.h>
#include <stdint.h>
#ifndef FHB_SRC
#define FHB_SRC "fhband.h"
#endif
#include FHB_SRC

static int fails;
#define CK(c, m) do { int x_ = (c); printf("  [%s] %s\n", x_ ? "PASS" : "FAIL", m); if (!x_) fails++; } while (0)

int main(void){
    printf("=== fhbandhost: band rule + dual-watch search (#278) ===\n");
    /* the rule */
    CK(fhb_rule(440000, 145500, FHB_NONE) == 440000, "no band held: the schedule channel, as today (Live / idle)");
    CK(fhb_rule(440000, 145500, 1) == 440000, "schedule in the held band: use it");
    CK(fhb_rule(145500, 441000, 1) == 441000, "★ schedule in the OTHER band while an over holds UHF: the UHF substitute");
    CK(fhb_rule(440000, 146000, 0) == 146000, "★ ... and the same the other way (VHF held)");
    CK(fhb_rule(440000, 0, 0) == 440000, "a one-band plan (no substitute in the other band): never substituted");
    { int ok = 1; uint32_t sched[6] = { 440000, 145500, 145500, 440000, 145500, 440000 };
      for (int i = 0; i < 6; i++) if (fhb_band(fhb_rule(sched[i], 441000, 1)) != 1) ok = 0;
      CK(ok, "★ an over holding UHF stays in UHF for every dwell, whatever the schedule does"); }

    /* the over: keyed / voice call / a control message being received (a Radio Check) */
    CK(fhb_over_now(1, 0, 0, 5000) && fhb_over_now(0, 1, 0, 5000), "keyed, or receiving a voice call: an over");
    CK(!fhb_over_now(0, 0, 0, 5000), "nothing: no over (never stamped)");
    CK(!fhb_over_now(0, 0, 0, 100), "never stamped, 100 ms after boot: still no over (0 means never, not t=0)");
    CK(fhb_over_now(0, 0, 4900, 5000), "★ a control burst 100 ms ago: an over (hold + hang -> the reply goes out on this band)");
    CK(!fhb_over_now(0, 0, 4600, 5000), "a control burst 400 ms ago: the message is over (the hang takes it from here)");
    CK(fhb_over_now(0, 0, 0xFFFFFFF0u, 0x40u), "the control window survives a uint32 ms wrap");

    /* the search */
    fhb_search s; fhb_search_reset(&s, 1000);
    CK(s.on_sub == 0, "a search starts on the schedule channel");
    CK(!fhb_search_step(&s, 1000 + FHB_DWELL_MS - 1, 0), "no flip before the dwell is up");
    CK(fhb_search_step(&s, 1000 + FHB_DWELL_MS, 0) && s.on_sub == 1, "★ flips to the substitute after one dwell (stock's period)");
    CK(fhb_search_step(&s, 1000 + 2 * FHB_DWELL_MS, 0) && s.on_sub == 0, "... and back after the next");
    uint32_t t = 1000 + 2 * FHB_DWELL_MS;
    { int moved = 0; for (uint32_t k = 1; k <= 4000; k += 10) moved |= fhb_search_step(&s, t + k, 1);
      CK(!moved && s.on_sub == 0, "★ activity HOLDS the side for as long as it lasts (4 s of carrier, no flip)"); }
    t += 4000;
    CK(!fhb_search_step(&s, t + 1, 0), "activity gone: not an instant flip ...");
    CK(fhb_search_step(&s, t + 1 + FHB_DWELL_MS, 0), "★ ... but leaves after ONE dwell, not the 2.2 s hold (stock's cut)");
    { fhb_search w; fhb_search_reset(&w, 0xFFFFFF00u);
      CK(fhb_search_step(&w, 0xFFFFFF00u + FHB_DWELL_MS, 0), "the dwell survives a uint32 ms wrap"); }

    printf("\n%s (%d failures)\n", fails ? "FHBANDHOST FAILED" : "FHBANDHOST OK", fails);
    return fails ? 1 : 0;
}

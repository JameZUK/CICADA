/* hopbandshost — host self-check of hopbands.h (the channel's Hop Bands: Own band / Both). No hardware.
 * Every combination of setting x the channel's band x the plan's bands, the fallback that keeps a one-band plan serving
 * every channel, and the main screen's label. The Makefile rebuilds it with each HB_FAULT_* defined; each must fail (R-C3). */
#include <stdio.h>
#include <stdint.h>
#include "hopbands.h"

static int fails;
#define CK(c, m) do { int x_ = (c); printf("  [%s] %s\n", x_ ? "PASS" : "FAIL", m); if (!x_) fails++; } while (0)

enum { VHF = 0, UHF = 1 };
#define BOTHB (HB_VHF | HB_UHF)

int main(void){
    printf("=== hopbandshost: the channel's Hop Bands (#436) ===\n");
    /* t_own: a two-band plan, Own picks the channel's band only */
    CK(hb_sel(HB_OWN, UHF, BOTHB) == HB_UHF, "★ Own, UHF channel, two-band plan: UHF only (the operator's channel 14)");
    CK(hb_sel(HB_OWN, VHF, BOTHB) == HB_VHF, "★ Own, VHF channel, two-band plan: VHF only (the operator's channel 15)");
    CK(hb_sel(HB_OWN, UHF, HB_UHF) == HB_UHF, "Own, UHF channel, UHF-only plan: UHF (what every channel did before #436)");
    CK(hb_sel(HB_OWN, VHF, HB_VHF) == HB_VHF, "Own, VHF channel, VHF-only plan: VHF");
    /* t_both */
    CK(hb_sel(HB_BOTH, UHF, BOTHB) == BOTHB, "★ Both, two-band plan: both bands (the operator's channel 16)");
    CK(hb_sel(HB_BOTH, VHF, BOTHB) == BOTHB, "Both, whichever band the channel's own frequency is in");
    CK(hb_sel(HB_BOTH, UHF, HB_UHF) == HB_UHF, "Both, UHF-only plan: just UHF (nothing to add)");
    CK(hb_sel(HB_BOTH, VHF, HB_VHF) == HB_VHF, "Both, VHF-only plan: just VHF");
    /* t_fallback: the plan has nothing in the channel's band -> every ON range (never an empty hopset) */
    CK(hb_sel(HB_OWN, VHF, HB_UHF) == HB_UHF, "★ Own, VHF channel, UHF-only plan: falls back to UHF (as before #436 — never an empty hopset)");
    CK(hb_sel(HB_OWN, UHF, HB_VHF) == HB_VHF, "★ Own, UHF channel, VHF-only plan: falls back to VHF");
    /* no plan */
    CK(hb_sel(HB_OWN, UHF, 0) == 0 && hb_sel(HB_BOTH, VHF, 0) == 0, "no ON range: no bands (and no hopset either way)");
    /* robustness: a corrupt record / stray bits never widen the set */
    CK(hb_sel(7u, UHF, BOTHB) == HB_UHF, "an out-of-range setting reads as Own (a corrupt record never widens the set)");
    CK(hb_sel(HB_OWN, UHF, 0xFCu | BOTHB) == HB_UHF, "stray bits in the plan mask are ignored");
    CK(hb_sel(HB_OWN, 3u, BOTHB) == HB_UHF, "only the band's low bit counts (1 = UHF)");
    /* the label */
    CK(hb_label(BOTHB)[0] == 'U' && hb_label(BOTHB)[1] == '+', "label: both bands = U+V");
    CK(hb_label(HB_UHF)[0] == 'U' && hb_label(HB_UHF)[1] == 'H', "label: UHF");
    CK(hb_label(HB_VHF)[0] == 'V', "label: VHF");
    CK(hb_label(0)[0] == 0, "label: none = empty");
    printf(fails ? "hopbandshost: %d FAILED\n" : "hopbandshost: all pass\n", fails);
    return fails ? 1 : 0;
}

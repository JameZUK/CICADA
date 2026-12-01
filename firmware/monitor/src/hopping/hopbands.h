/* hopbands.h — the channel's hop bands: which of the hop plan's bands a channel hops. Pure: no device, no globals;
 * host-tested by hopbandshost.c (with mutants that must fail).
 *
 * Why. A hop plan has up to 8 ranges, each wholly VHF or UHF (bandplan.inc.c: the digest both radios agree on). Hopping
 * every ON range would make every FH channel on a plan with a VHF and a UHF range a two-band channel. The rule is "Own
 * band / Both" rather than an explicit UHF / VHF / Both, because a channel's frequency already says which band it lives in.
 *
 * The rule.
 *   Own  (0, the default — every record written before the setting existed reads 0): only the plan's ranges in the band
 *        of the channel's frequency. If the plan has none in that band, every ON range, so a one-band plan still serves
 *        every channel (a VHF-named channel on a UHF-only plan hops UHF).
 *   Both (1): every ON range.
 * The result is a band mask (bit b = band b, fhband.h's numbering: 0 VHF, 1 UHF). The hop layer (rtc_hop.inc.c
 * hop_range_in) keeps a range only if its band's bit is set, so every consumer of the hopset — the slow schedule, the
 * burst picks, the control bursts, Between-overs, Hop View — sees the same set. Both radios must be on the same channel to
 * meet, as they must share a frequency.
 *
 * The per-channel setting is retired: each channel has its own hop plan, and its plan is its bands. The rule lives on as
 * the base copy's (bandplan_chan.inc.c bpc_base): a channel with no plan of its own hops the radio's legacy radio-wide plan
 * cut by this rule over its stored bit — exactly the set it hopped before per-channel plans. hb_label names the main
 * screen's bands. */
#ifndef HOPBANDS_H
#define HOPBANDS_H
#include <stdint.h>

#define HB_OWN   0u
#define HB_BOTH  1u
#define HB_N     2u          /* the stored bit's values (the setting is retired: the base copy reads it) */

#define HB_VHF   0x1u        /* band-mask bits = 1 << fhb_band() */
#define HB_UHF   0x2u

/* `setting` = the channel's Hop Bands; `own` = the band of the channel's frequency (0 VHF, 1 UHF); `present` = the mask of
 * bands the plan has at least one ON range in. Returns the mask of bands this channel hops (0 only when the plan has no ON
 * range at all — then there is no hopset either way). An out-of-range setting reads as Own (a corrupt record never widens). */
static inline uint8_t hb_sel(uint32_t setting, uint32_t own, uint32_t present)
{
    present &= (HB_VHF | HB_UHF);
#ifndef HB_FAULT_BOTH_DROPS_A_BAND      /* R-C3: hopbandshost t_both FAILS */
    if(setting == HB_BOTH) return (uint8_t)present;
#else
    if(setting == HB_BOTH) return (uint8_t)(present & HB_UHF);
#endif
#ifndef HB_FAULT_OWN_IGNORES_BAND       /* R-C3: hopbandshost t_own FAILS */
    const uint32_t m = 1u << (own & 1u);
#else
    const uint32_t m = present;
#endif
#ifndef HB_FAULT_NO_FALLBACK            /* R-C3: hopbandshost t_fallback FAILS */
    return (uint8_t)((present & m) ? m : present);
#else
    return (uint8_t)(present & m);
#endif
}

/* The main screen's band label for a mask: "VHF", "UHF", "U+V" — or "" for none. */
static inline const char *hb_label(uint32_t mask)
{
    mask &= (HB_VHF | HB_UHF);
    return mask == (HB_VHF | HB_UHF) ? "U+V" : mask == HB_UHF ? "UHF" : mask == HB_VHF ? "VHF" : "";
}
#endif

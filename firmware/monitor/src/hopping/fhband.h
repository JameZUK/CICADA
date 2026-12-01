/* fhband.h — FH "Band Change: Between overs": the band rule and the dual-watch search. Pure: no device, no
 * globals; host-tested by fhbandhost.c (with mutants that must fail).
 *
 * The mode. A hop plan with ranges in both bands changes band whenever the time-locked schedule does — "Live",
 * which costs ~0.2–0.4 s of audio per band change mid-over. "Between overs" holds the band an over started in for the
 * whole over: each dwell the over uses the schedule channel if it is in the held band, else the substitute — the
 * channel the same keyed schedule picks among the held band's channels alone. Both ends compute it from the seed and
 * the time, so nothing is signalled. A radio with no over to follow does not know which band one is on, but there are
 * only two candidates each dwell (the schedule channel, and the other band's substitute), so it watches both, like
 * the stock firmware's dual watch.
 *
 * The search policy is the stock firmware's dual watch:
 *   · a short dwell on each candidate, then flip            (878: reload 8 ticks; 868 measured 148–172 ms)
 *   · activity (a carrier) holds the side, for as long as it persists (878: hold 220 ticks, the S-meter keeps adding)
 *   · activity gone -> cut the remaining hold to the short dwell (878: `> 8 -> 8`)
 *   · never flip during a received call — the caller does not search then: it holds the call's band.
 * The tick is ~10 ms (measured on the 868's flip period; inferred for the 878), so: dwell 170 ms (the measured
 * flip period), hold 2.2 s (220 ticks). The hang after a call — how long a radio keeps the band so a reply lands on it
 * — reuses the hold (2.2 s): stock's own "stay where the signal was" figure. */
#ifndef FHBAND_H
#define FHBAND_H
#include <stdint.h>

#define FHB_SPLIT_KHZ  200000u    /* = RF_BAND_SPLIT_KHZ / BP_BAND_SPLIT (cal_apc's divide) */
#define FHB_NONE       0xFFu      /* no band held */
#define FHB_DWELL_MS   170u       /* per-candidate dwell — the stock dual-watch flip period, measured (868) */
#define FHB_HOLD_MS    2200u      /* hold on activity — stock 220 ticks x ~10 ms */
#define FHB_HANG_MS    2200u      /* keep an over's band after it ends, for the reply */
#define FHB_CTL_HOLD_MS 300u      /* a received control burst counts as an over this long (bursts arrive every 60 ms)  */
enum { FHB_MODE_LIVE = 0, FHB_MODE_OVERS, FHB_MODE_N };

static uint8_t fhb_band(uint32_t khz){ return (uint8_t)(khz >= FHB_SPLIT_KHZ ? 1u : 0u); }

/* The channel an over holding `held` uses this dwell. `sub_khz` = the substitute in the held band (0 = that band has
 * no channels, i.e. not a two-band plan: then nothing is substituted). */
static uint32_t fhb_rule(uint32_t sched_khz, uint32_t sub_khz, uint8_t held){
    if (held == FHB_NONE || !sub_khz || fhb_band(sched_khz) == held) return sched_khz;
    return sub_khz;
}

/* Is an over in progress on this radio — so the band is held now, and for FHB_HANG_MS after? Keyed, a voice call being
 * received, or a control message being received (ctl_tk = time of the last control burst, 0 = never). The control
 * term matters for Radio Check: a ping is a data burst, not a voice call, so without it the responder takes no hold
 * and no hang, its search flips away, and its reply (~1.7 s later) goes out on whichever candidate it then sits on —
 * measured 23/40 replies in two-band Between overs vs 39/40 on a one-band plan. Wrap-safe. */
static int fhb_over_now(int keyed, int rx_call, uint32_t ctl_tk, uint32_t now){
    if (keyed || rx_call) return 1;
    return ctl_tk && (uint32_t)(now - ctl_tk) < FHB_CTL_HOLD_MS;
}

typedef struct { uint8_t on_sub, holding; uint32_t until, flips; } fhb_search;

/* Start (or restart) a search on the schedule channel. */
static void fhb_search_reset(fhb_search *s, uint32_t now){ s->on_sub = 0; s->holding = 0; s->until = now + FHB_DWELL_MS; }

/* One step. `activity` = carrier/sync seen on the current candidate. Returns 1 when the radio must move to the other
 * candidate (on_sub has been toggled). Wrap-safe on a uint32 ms clock. */
static int fhb_search_step(fhb_search *s, uint32_t now, int activity){
    if (activity) {                                              /* hold, and keep holding while it lasts */
        s->holding = 1;
        if ((int32_t)(s->until - (now + FHB_HOLD_MS)) < 0) s->until = now + FHB_HOLD_MS;
        return 0;
    }
    if (s->holding) {                                            /* gone: leave soon (stock's cut to 8) */
        s->holding = 0;
        if ((int32_t)(s->until - (now + FHB_DWELL_MS)) > 0) s->until = now + FHB_DWELL_MS;
    }
    if ((int32_t)(now - s->until) < 0) return 0;
    s->on_sub ^= 1u; s->until = now + FHB_DWELL_MS; s->flips++;
    return 1;
}
#endif

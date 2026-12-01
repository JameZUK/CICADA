#!/usr/bin/env python3
"""evt_decode.py — decode the monitor's streamed event trace and read the PHASE.

INPUT: lines `#T <tick8> <kind4> <aux4>` (hex), as emitted by `evt on`. Anything else on the console is
ignored, so this can be pointed at a raw session log.

WHAT IT IS FOR. Aggregates (min/avg/max) cannot distinguish the three things that matter, and all three
look alike in a spread:

    RAMP  in phase error -> CLOCK DRIFT, and the slope IS the ppm error
    STEP                 -> a SLIPPED SLOT (one lost or doubled 60 ms instant)
    NOISE about zero     -> jitter only; timing is exonerated as a mechanism

Note: DWT wraps every ~35.8 s at 120 MHz; ticks are unwrapped here.
Note: A run whose `evt` stat reports lost>0 is INVALID for timing — a biased sample of events gives
  meaningless intervals. This tool cannot see that counter; read it from the radio and check it.
"""
import re, sys

EV = re.compile(r"#T\s+([0-9a-f]{8})\s+([0-9a-f]{4})\s+([0-9a-f]{4})", re.I)
KIND = {1: "TXFRAME", 2: "RXFRAME", 3: "VOICE", 4: "RESEND", 5: "PA", 6: "ENTRY", 7: "MARK",
        8: "PWM", 9: "DAC0", 10: "DAC1"}
ENTRY = {0: "cold canon", 1: "warm subset", 2: "delta"}
HZ = 120e6


# ── SHARED DETECTION ──────────────────────────────────────────────────────────────────────────────
# The recipe imports this rather than keeping its own copy, so the host unit test exercises THE CODE
# THAT RUNS. The traps are in this logic, not in the firmware:
#   * differencing a noisy series double-counts every spike (once up, once back down);
#   * the baseline is NOT zero — the relay runs ~1600-2100 us fast on every write — so a planted delay
#     sits N above the MEDIAN, not near N.
HEAD_SKIP = 3          # the first interval spans the call opening and legitimately saturates
SATURATED = 32000 * 10      # +/-320 ms, in the us domain used here


def find_planted_spikes(ivl, min_delta=12000, head=HEAD_SKIP):
    """(baseline, [(index, value_above_its_own_baseline), ...], saturated_in_body).

    Note: DETREND BY PARITY FIRST. The relay alternates by ~+/-4500 us on EVERY OTHER write, so a single
    median sits on ONE phase of that alternation and a spike landing on the other phase is measured
    against the wrong reference (in the host unit test a genuine 20 ms plant on the low phase reaches only
    median+11000 and falls UNDER a 12000 threshold — a real fault MISSED). Comparing each write against the
    median of its OWN parity removes the known structure, so what is left is anomaly.
    """
    body = ivl[head:]
    if len(body) < 8:
        return None, [], False
    med = {}
    for par in (0, 1):
        vals = sorted(v for i, v in enumerate(body) if (i + head) % 2 == par)
        med[par] = vals[len(vals) // 2] if vals else 0
    out = []
    for i, v in enumerate(body):
        idx = i + head
        d = v - med[idx % 2]
        if d >= min_delta:
            out.append((idx, d))
    return (med[0] + med[1]) // 2, out, any(abs(v) >= SATURATED for v in body)


VOICE_LSB_US = 10        # EV_VOICE aux is in TENS of microseconds (see engine.inc.c)


def s16(v):
    return v - 0x10000 if v & 0x8000 else v


def voice_intervals(events):
    """EV_VOICE interval errors in MICROSECONDS, in order. The one place the LSB scale is applied, so
    the recipe and the host test cannot disagree with the decoder about units."""
    return [a * VOICE_LSB_US for _t, k, a in events if k == 3]


def main():
    if len(sys.argv) < 2:
        print(__doc__.strip()); return 2
    txt = open(sys.argv[1], errors="replace").read()
    ev, hi, prev = [], 0, None
    for m in EV.finditer(txt):
        t = int(m.group(1), 16)
        if prev is not None and t < prev:
            hi += 1 << 32                      # DWT wrap
        prev = t
        ev.append((hi + t, int(m.group(2), 16), s16(int(m.group(3), 16))))
    if not ev:
        print("no #T events found"); return 1

    t0 = ev[0][0]
    print("%d events over %.3f s" % (len(ev), (ev[-1][0] - t0) / HZ))
    counts = {}
    for _t, k, _a in ev:
        counts[k] = counts.get(k, 0) + 1
    print("  " + "  ".join("%s=%d" % (KIND.get(k, "k%d" % k), v) for k, v in sorted(counts.items())))

    for t, k, a in ev:
        if k == 6:
            print("  entry path: %s" % ENTRY.get(a, a))
        if k == 5:
            print("  PA %-3s at %+.6f s   <- RF ANCHOR (match to the carrier edge in the IQ)"
                  % ("ON" if a else "OFF", (t - t0) / HZ))

    ph = [(t, a) for t, k, a in ev if k == 3]
    if len(ph) < 4:
        print("\n%d voice writes — too few to read a phase trend" % len(ph)); return 0
    ivl = [a * VOICE_LSB_US for _t, a in ph]        # per-write INTERVAL error vs 60000 us
    # Cumulative phase is the running SUM — computed here, where 32 bits are free. The firmware logs
    # the interval instead because a cumulative field saturates at 16 bits within ~20 writes (the relay runs
    # ~1638 us fast every write) and buries a planted 5 ms fault under the clamp.
    errs, acc = [], 0
    for v in ivl:
        acc += v
        errs.append(acc)
    print("\nINTERVAL error vs 60000 us, %d writes: median=%+d  min=%+d  max=%+d"
          % (len(ivl), sorted(ivl)[len(ivl)//2], min(ivl), max(ivl)))
    if any(abs(v) >= 32000 for v in ivl):
        print("  *** SATURATED (|value| >= 32000) — the field cannot represent this; do not trust it ***")
    print("CUMULATIVE phase (running sum): first=%+d us  last=%+d us  min=%+d  max=%+d"
          % (errs[0], errs[-1], min(errs), max(errs)))
    n = len(errs)
    mx = (n - 1) / 2.0
    my = sum(errs) / float(n)
    den = sum((i - mx) ** 2 for i in range(n))
    slope = (sum((i - mx) * (errs[i] - my) for i in range(n)) / den) if den else 0.0
    resid = [errs[i] - (my + slope * (i - mx)) for i in range(n)]
    rms = (sum(r * r for r in resid) / n) ** 0.5
    ppm = slope / 60000.0 * 1e6
    print("  slope=%+.2f us/write (%+.1f ppm of the slot)   residual RMS=%.1f us" % (slope, ppm, rms))
    steps = [(i, ivl[i]) for i in range(1, n) if abs(ivl[i]) > 20000]
    if steps:
        print("  STEPS >20 ms at writes: %s" % ", ".join("#%d %+d us" % s for s in steps[:8]))
    print()
    if abs(slope) > 1.0 and abs(slope) * n > 3 * rms:
        print("VERDICT: RAMP — the write phase DRIFTS at %+.1f ppm. A clock/rate mismatch, not jitter."
              % ppm)
    elif steps:
        print("VERDICT: STEP(s) — the phase SLIPPED %d time(s). Slots are being lost or doubled."
              % len(steps))
    else:
        print("VERDICT: NOISE about zero (residual RMS %.1f us, no ramp, no steps)." % rms)
        print("  Timing of our writes is exonerated at this layer — the schedule holds.")
    return 0


if __name__ == "__main__":
    sys.exit(main())

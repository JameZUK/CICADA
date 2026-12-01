#!/usr/bin/env python3
"""test_evt_tooling.py — HOST test of the event-trace TOOLING. No radio, seconds to run.

WHY: three acceptance attempts failed on three different defects and only ONE was in the firmware.
The other two were in this analysis code — a detector that differenced a noisy series (double-counting
every spike) and one that compared against zero when the baseline is ~-2000 us. Those are fully
testable against synthetic traces, in seconds, without keying anything.

Run this BEFORE any bench run that depends on the trace.
"""
import os, sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import evt_decode as D

FAILS = []


def check(name, cond, detail=""):
    print(("PASS  " if cond else "FAIL  ") + name + (("  — " + detail) if detail and not cond else ""))
    if not cond:
        FAILS.append(name)


def synth(n=134, base=-2050, alt=4500, plant=None, every=10, head_spike=34000):
    """A trace shaped like the real one: a negative baseline, +/- alternation every OTHER write, a
    saturating first interval (the call opening), and optionally a planted spike every `every`."""
    out = []
    for i in range(n):
        v = base + (alt if i % 2 else -alt)
        if plant and i and i % every == 0:
            v += plant
        out.append(v)
    out[1] = head_spike            # the call-opening gap, in the head we skip
    return out


def main():
    # 1. a planted 20 ms fault IS found, at the right count and spacing
    ivl = synth(plant=20000, every=10)   # us throughout: the decoder applies the LSB scale
    base, out, sat = D.find_planted_spikes(ivl, min_delta=12000)
    idx = [i for i, _v in out]
    gaps = [idx[k] - idx[k - 1] for k in range(1, len(idx))]
    expect = (len(ivl) - D.HEAD_SKIP) // 10
    check("planted 20 ms spikes are FOUND", len(out) > 0, "found none")
    check("spike COUNT matches ~1 in 10", expect * 0.5 <= len(out) <= expect * 2.0,
          "found %d, expected ~%d" % (len(out), expect))
    check("spike SPACING is ~10 writes", gaps and all(8 <= g <= 12 for g in gaps), str(gaps[:6]))
    check("spike SIZES are ~20 ms", all(14000 <= v <= 26000 for _i, v in out),
          str([v for _i, v in out][:5]))
    check("baseline is the true CENTRE, not zero and not one phase of the alternation",
          base is not None and -3000 < base < -1000, "base=%s" % base)

    # 2. the SAME series WITHOUT a plant must yield nothing — this is the check that failed for real,
    #    when the +/-4.5 ms alternation was mistaken for 62 planted spikes.
    _b, out2, _s = D.find_planted_spikes(synth(plant=None), min_delta=12000)
    check("natural +/-4.5 ms alternation is NOT mistaken for a plant", len(out2) == 0,
          "found %d false spikes" % len(out2))

    # 3. a 5 ms plant is correctly NOT detectable against a 4.5 ms alternation — proving the threshold
    #    is honest rather than tuned to pass
    _b, out3, _s = D.find_planted_spikes(synth(plant=5000, every=10), min_delta=12000)
    check("a 5 ms plant is honestly UNRESOLVABLE at this threshold", len(out3) == 0,
          "found %d — the threshold is too loose to be meaningful" % len(out3))

    # 4. saturation in the BODY is flagged; saturation in the HEAD (call opening) is not
    _b, _o, sat_head = D.find_planted_spikes(synth(plant=None), min_delta=12000)
    # saturation is now +/-320 ms (the field is TENS of us), so the test value tracks the scale —
    # it is read from the decoder rather than hard-coded, so a future rescale cannot silently
    # de-fang this check the way 33000 just did.
    body_sat = synth(plant=None); body_sat[60] = D.SATURATED + 1000
    _b, _o, sat_body = D.find_planted_spikes(body_sat, min_delta=12000)
    check("head saturation (call opening) is NOT flagged", not sat_head)
    check("body saturation IS flagged", sat_body)

    # 5. too-short input is refused rather than guessed at
    _b, out5, _s = D.find_planted_spikes([1, 2, 3], min_delta=12000)
    check("a too-short trace yields no verdict", out5 == [])

    print()
    if FAILS:
        print("FAILED: %d" % len(FAILS)); return 1
    print("ALL EVENT-TOOLING TESTS PASSED")
    return 0


if __name__ == "__main__":
    sys.exit(main())

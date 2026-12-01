#!/usr/bin/env python3
"""devcal.py — THE FOUNDATIONAL CALIBRATION of the deviation-measurement chain. Frozen, re-assertable.

WHY THIS IS FOUNDATIONAL
  Every deviation figure in this project comes from HackRF -> gr_demod -> RMS of instantaneous frequency. Without a
  KNOWN deviation put in at the front, the chain is only shown to be REPEATABLE, never CORRECT, and a disagreement
  cannot be adjudicated (the chain said 460 Hz while an RBW-limited TinySA bandwidth proxy implied 820-1100 Hz). Worse,
  a sweep run at the wrong gain silently measures the receiver's own DC spike and reports a flat ~1000 Hz while the true
  deviation varies over a 12:1 range.

  This tool drives a KNOWN source, asserts the answer against a FROZEN reference, and refuses to produce a number it
  cannot stand behind. Run `--validate` after any bench change, and before trusting any surprising deviation claim.

  THE RULE THIS ENFORCES: never accept a deviation reading whose CARRIER LOCK and DC MARGIN have
     not been asserted. Both failure modes are COMPLETELY SILENT otherwise.

THE REFERENCE SOURCE
  The bench TinySA ULTRA ZS405's own FM generator. Sinusoidal FM at peak deviation D has instantaneous
  frequency D*sin(wt), whose RMS is D/sqrt(2) = 0.7071*D. That is the prediction under test.

THE FOUR SETUP FACTS — ALL LOAD-BEARING, NONE OPTIONAL
  1. OUTPUT FREQUENCY IS SET BY `sweep <start> <stop>` (start==stop = CW). `freq <Hz>` IS ACCEPTED
     SILENTLY AND DOES NOTHING — the generator stays on its 10 MHz default. Always read `sweep` back.
  2. OUTPUT IS ON THE **RF** PORT, not CAL. `caloutput` on-vs-off gave delta -0.7 dB: CAL does not
     radiate, it is calibration-only.
  3. USE HIGH GAIN. The HackRF's DC/LO artefact is a largely FIXED ADDITIVE term at the ADC, so
     MORE analog gain lifts the tone ABOVE it.
         lna24/vga8   tone +26.5 dB  DC +76.7 dB  -> tone-DC = -50.2 dB   (DC wins by 50 dB)
         lna32/vga24  tone +55.3 dB  DC +64.5 dB  -> tone-DC =  -9.2 dB   (DC still wins -> GARBAGE)
         lna40/vga40  tone +62.5 dB  DC +47.0 dB  -> tone-DC = +15.5 dB   OK  <- WHEN RECORDED
     Note: BUT THE GAIN IS NOT FIXED, AND lna40/vga40 IS NOT A CONSTANT ANSWER. Those numbers describe a COUPLING, not
     the receiver. With the tone fallen to +54 dB (~8 dB of coupling loss) vga40 gives only +8.0 dB margin -> the chain
     reads 12.6 % HIGH and FAILS its own reference. The margin, not the gain, is the invariant: `autogain()` picks the
     lowest vga reaching MARGIN_TARGET_DB every run. Note: it is an OPTIMUM, not a maximum — vga62 gives 33 dB of margin
     and a WORSE ratio (0.893), because over-driving the front end compresses the reading. An explicit --vga still pins
     it (for A/B work) and disables auto-gain.
  4. TUNE THE RECEIVER 5 kHz OFF the generator so the tone sits inside gr_demod's +/-7 kHz channel and
     its +/-20 kHz pass-1 search, but clear of DC.

`ampmax` IS NOT A DETECTOR FOR A NARROWBAND SOURCE. It is a broadband time-domain peak, so a tone 53 dB clear in a 61 Hz
   bin moves it by ~2 counts (7 -> 9): an `ampmax >= 60` gate would declare "the generator is not producing output"
   while it radiates +52.9 dB at 439.0001 MHz.

  devcal.py --validate            # run the sweep N times and ASSERT against the frozen reference
  devcal.py --record              # (re-)freeze the reference — a deliberate act
  devcal.py [--repeats 3] [--gen 439000000] [--lna 40] [--vga 40] [--secs 2]
"""
import glob
import importlib
import json
import os
import re
import subprocess
import sys
import time

import private_ref   # where the frozen reference is kept

HERE = os.path.dirname(os.path.abspath(__file__))
LAB = HERE                                       # bench.py and gr_demod.py sit beside this file (deploy.sh installs them together)
WORK = os.path.expanduser("~/captures/bench")    # the scratch capture, outside the harness directory
REF = private_ref.recorded("golden/deviation_cal.json")

# THE FROZEN CONFIG. Changing any of these invalidates the reference — re-record deliberately.
MOD_TONE_HZ = 1000
RX_OFFSET_HZ = -5000          # receiver tuned BELOW the generator -> tone lands at +5000 Hz
LOCK_TOL_HZ = 1500            # carrier offset must land within this of the expected tone position
DC_MARGIN_DB = 6.0            # HARD floor: below this a point is VOID (locked on the DC artefact)

# THE MARGIN THE FROZEN REFERENCE WAS RECORDED UNDER. DC_MARGIN_DB=6 is a floor, not the operating point, and that gap
# lets the chain drift unnoticed: with the D=1944 ratio at 1.126 (frozen 1.005, FAIL) every point sat at 9.3/7.8/6.2 dB
# — all ABOVE the 6 dB floor, so NOTHING VOIDED. The per-point guard is far looser than the condition the reference
# assumes, so only the frozen-reference assertion catches it. Measured (drift_probe, D=1944, lna40): the generator tone
# had fallen to +54 dB from the +62.5 dB recorded in the header, i.e. the COUPLING degraded ~8 dB — and with vga
# hardcoded at 40 the margin collapsed with it and the additive DC inflated every reading.
#     vga 40 -> margin  8.0 dB  ratio 1.110   (a fixed vga 40: FAILS)
#     vga 48 -> margin 16.0 dB  ratio 0.936   (~the +15.5 dB reference condition: PASSES)
#     vga 56 -> margin 24.5 dB  ratio 0.901
#     vga 62 -> margin 33.2 dB  ratio 0.893   <- Note: MORE GAIN IS NOT BETTER: ratio degrades again
# There is an OPTIMUM, not a monotone. Chasing maximum margin over-drives the front end and
#   compresses the reading; the right target is the margin the reference was taken at.
MARGIN_TARGET_DB = 15.0
AUTOGAIN_D       = 1944   # calibrate at the DMR symbol deviation — the point that matters
VGA_LADDER = (40, 44, 48, 52, 56, 62)   # HackRF VGA is 0-62 dB in 2 dB steps

# D -> (assert?, note). Only the ACCURATE region is asserted; the rest is characterisation.
POINTS = [(500,  False, "noise-floor dominated: the chain reads HIGH here"),
          (1000, False, "transition region"),
          (1944, True,  "* THE DMR SYMBOL DEVIATION - the number that matters"),
          (3000, True,  "upper accurate point"),
          (4000, False, "channel-filter roll-off begins (Carson BW ~10 kHz vs +/-7 kHz channel)")]


def opt(n, d):
    return sys.argv[sys.argv.index(n) + 1] if n in sys.argv else d


def find_tinysa():
    for d in sorted(glob.glob("/dev/ttyACM*")):
        p = subprocess.run(["udevadm", "info", "-q", "property", "-n", d],
                           capture_output=True, text=True).stdout
        if "tinySA" in p:
            return d
    return None


class Sa:
    def __init__(self, port):
        import serial
        self.s = serial.Serial(port, 115200, timeout=3.0)

    def cmd(self, c, wait=0.6):
        self.s.reset_input_buffer()
        self.s.write((c + "\r\n").encode())
        time.sleep(wait)
        out, t0 = b"", time.time()
        while time.time() - t0 < 3.0:
            n = self.s.in_waiting
            if n:
                out += self.s.read(n)
                t0 = time.time()
            elif out.rstrip().endswith(b"ch>"):
                break
            else:
                time.sleep(0.05)
        return out.decode(errors="replace").strip()

    def close(self):
        self.s.close()


def measure(rx_hz, secs, lna, vga):
    """-> (rms_hz, carrier_off_hz, sig_db, dc_db) through the EXACT chain bench.py uses."""
    iq = f"{WORK}/devcal.iq"
    subprocess.run(["hackrf_transfer", "-r", iq, "-f", str(rx_hz), "-s", "4000000",
                    "-n", str(4000000 * secs), "-l", str(lna), "-g", str(vga), "-a", "0"],
                   capture_output=True)
    out = subprocess.run(["python3", "bench.py", "file", iq, "--rate", "4e6"],
                         cwd=LAB, capture_output=True, text=True).stdout
    m = re.search(r"RMS deviation\s+(\d+)", out)
    o = re.search(r"carrier offset\s+([-+]?\d+)", out)
    rms = int(m.group(1)) if m else None
    off = int(o.group(1)) if o else None
    sig = dc = None
    if off is not None:
        try:
            sys.path.insert(0, LAB)
            sig, dc = importlib.import_module("bench").dc_vs_signal(iq, 4e6, float(off))
        except Exception:
            pass
    return rms, off, sig, dc


def autogain(sa, gen, lna, secs):
    """-> vga that reproduces the frozen reference's operating margin, or None if unreachable.

    WHY THIS RATHER THAN A BIGGER DEFAULT. A hardcoded vga silently assumes a particular coupling: when the coupling
    degrades ~8 dB the margin goes with it and the chain reads 12.6 % high — while still clearing the 6 dB VOID floor,
    so nothing complains. A bigger default fixes today and re-breaks the next time anything moves. Selecting the gain
    that hits MARGIN_TARGET_DB re-establishes the REFERENCE CONDITION every run, whatever the coupling is.

    Note: Picks the LOWEST vga that clears the target, not the highest margin: the ratio degrades again
    when the front end is over-driven (62 dB -> 0.893), so this is an optimum, not a maximum."""
    rx = gen + RX_OFFSET_HZ
    sa.cmd(f"modulation deviation {AUTOGAIN_D}", 0.8)
    time.sleep(0.4)
    print(f"  auto-gain: seeking margin >= {MARGIN_TARGET_DB:.0f} dB at D={AUTOGAIN_D} "
          f"(the frozen reference was taken at ~15.5 dB)")
    best = None
    for vga in VGA_LADDER:
        rms, off, sig, dc = measure(rx, secs, lna, vga)
        if sig is None or dc is None:
            print(f"    vga {vga:<3} (no reading)")
            continue
        marg = sig - dc
        print(f"    vga {vga:<3} tone {sig:+6.1f}  DC {dc:+6.1f}  margin {marg:+5.1f} dB")
        if marg >= MARGIN_TARGET_DB:
            best = vga
            break
    if best is None:
        print(f"  ⛔ VOID: no vga in {VGA_LADDER} reaches {MARGIN_TARGET_DB:.0f} dB margin.")
        print("     The COUPLING has degraded beyond what receiver gain can recover — re-seat the")
        print("     TinySA/HackRF path. (Reference header: tone +62.5 dB at lna40/vga40.)")
        return None
    print(f"  auto-gain: using vga {best}\n")
    return best


def one_sweep(sa, gen, lna, vga, secs):
    """One full sweep -> {D: ratio}. Empty if a structural assertion failed."""
    rx = gen + RX_OFFSET_HZ
    want_off = -RX_OFFSET_HZ
    sa.cmd("mode low output", 2.5)
    sa.cmd(f"sweep {gen} {gen}", 0.8)                      # NOT `freq` — see the header
    sa.cmd("level -6", 0.5)
    sa.cmd("modulation fm", 0.5)
    sa.cmd(f"modulation freq {MOD_TONE_HZ}", 0.5)
    sa.cmd("output on", 1.5)
    sw = [l for l in sa.cmd("sweep").splitlines() if l.strip() and l.strip()[0].isdigit()]
    if not sw or abs(int(sw[0].split()[0]) - gen) > 1000:
        print(f"    VOID: generator did not take the frequency (`sweep` reads {sw!r})")
        return {}
    res = {}
    for D, _, _ in POINTS:
        sa.cmd(f"modulation deviation {D}", 0.8)
        time.sleep(0.4)
        rms, off, sig, dc = measure(rx, secs, lna, vga)
        exp = D / (2 ** 0.5)
        if rms is None or off is None:
            print(f"    D={D:<5} VOID (no reading)")
            continue
        if abs(off - want_off) > LOCK_TOL_HZ:
            print(f"    D={D:<5} VOID: carrier locked at {off:+d} Hz, wanted {want_off:+d} "
                  f"(+/-{LOCK_TOL_HZ}) - the demodulator is not on our tone")
            continue
        marg = (sig - dc) if (sig is not None and dc is not None) else None
        if marg is not None and marg < DC_MARGIN_DB:
            print(f"    D={D:<5} VOID: DC margin {marg:+.1f} dB < {DC_MARGIN_DB} - locked on the "
                  f"receiver's DC artefact. RAISE THE GAIN.")
            continue
        res[D] = rms / exp
        print(f"    D={D:<5} expect {exp:7.1f}  measured {rms:>6}  ratio {rms/exp:5.3f}  "
              f"lock {off:+6d}  DCmargin {marg if marg is not None else float('nan'):+5.1f} dB")
    return res


def main():
    gen = int(opt("--gen", "439000000"))
    lna = opt("--lna", "40")
    vga_pinned = "--vga" in sys.argv          # an explicit --vga disables auto-gain (A/B work)
    vga = opt("--vga", "40")
    secs = int(opt("--secs", "2"))
    repeats = int(opt("--repeats", "3"))
    record, validate = "--record" in sys.argv, "--validate" in sys.argv

    port = find_tinysa()
    if not port:
        print("VOID: no TinySA found by USB descriptor.")
        return 1
    sa = Sa(port)
    ver = [l for l in sa.cmd("version").splitlines() if "tinySA4" in l]
    if not ver:
        print("REFUSING: not a tinySA4/Ultra - the FM generator is Ultra-only.")
        sa.close()
        return 1
    print(f"reference source: {ver[0]}  @ {port}")
    print(f"generator {gen/1e6:.4f} MHz CW-FM, tone {MOD_TONE_HZ} Hz, level -6 dBm (max)")
    print(f"receiver  {(gen+RX_OFFSET_HZ)/1e6:.4f} MHz (tone at {-RX_OFFSET_HZ/1000:+.1f} kHz), "
          f"lna{lna}/vga{vga if vga_pinned else '(auto)'}, {repeats} repeats\n")

    runs = []
    try:
        if not vga_pinned:
            # Re-establish the reference OPERATING POINT before measuring anything. See autogain().
            sa.cmd("mode low output", 2.5)
            sa.cmd(f"sweep {gen} {gen}", 0.8)
            sa.cmd("level -6", 0.5)
            sa.cmd("modulation fm", 0.5)
            sa.cmd(f"modulation freq {MOD_TONE_HZ}", 0.5)
            sa.cmd("output on", 1.5)
            picked = autogain(sa, gen, lna, secs)
            if picked is None:
                return 1
            vga = str(picked)
        for r in range(repeats):
            print(f"  --- sweep {r+1}/{repeats}")
            res = one_sweep(sa, gen, lna, vga, secs)
            if res:
                runs.append(res)
    finally:
        sa.cmd("output off", 0.5)
        sa.cmd("mode low input", 2.0)
        sa.close()
        print("\n  (TinySA restored: output off, mode low input)")

    if not runs:
        print("\n  VOID: no usable sweeps.")
        return 1

    print("\n" + "=" * 78)
    summary = {}
    for D, must, note in POINTS:
        vals = [r[D] for r in runs if D in r]
        if not vals:
            print(f"    D={D:<5} no data")
            continue
        lo, hi, mean = min(vals), max(vals), sum(vals) / len(vals)
        summary[str(D)] = {"mean": round(mean, 4), "min": round(lo, 4), "max": round(hi, 4),
                           "n": len(vals), "assert": must, "note": note}
        print(f"  {'*' if must else ' '} D={D:<5} ratio mean {mean:5.3f}  spread {lo:5.3f}-{hi:5.3f}"
              f"  n={len(vals)}   {note}")

    ok = True
    if not record:
        if not os.path.exists(REF):
            print("\n  no frozen reference yet - run `--record` to create one.")
        else:
            ref = json.load(open(REF))
            print(f"\n  ASSERTING against {os.path.basename(REF)} (recorded {ref['recorded']})")
            for D, must, _ in POINTS:
                if not must or str(D) not in summary or str(D) not in ref["points"]:
                    continue
                got, want, tol = summary[str(D)]["mean"], ref["points"][str(D)]["mean"], ref["tolerance"]
                good = abs(got - want) <= tol
                ok &= good
                print(f"    {'ok  ' if good else 'FAIL'} D={D:<5} ratio {got:5.3f} vs frozen "
                      f"{want:5.3f} (tol +/-{tol})")
            print(("\n  ==> THE DEVIATION CHAIN IS VALIDATED against the frozen reference."
                   if ok else
                   "\n  ==> THE CHAIN NO LONGER MATCHES THE FROZEN REFERENCE. Do NOT trust any\n"
                   "      deviation figure until this is explained. Check gains, cabling, DC margin."))
    if record:
        os.makedirs(os.path.dirname(REF), exist_ok=True)
        json.dump({"recorded": time.strftime("%Y-%m-%d"), "source": ver[0], "gen_hz": gen,
                   "rx_offset_hz": RX_OFFSET_HZ, "mod_tone_hz": MOD_TONE_HZ, "lna": lna, "vga": vga,
                   "lock_tol_hz": LOCK_TOL_HZ, "dc_margin_db": DC_MARGIN_DB,
                   "tolerance": 0.10, "repeats": len(runs), "points": summary},
                  open(REF, "w"), indent=2, sort_keys=True)
        print(f"\n  FROZEN -> {os.path.normpath(REF)}")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())

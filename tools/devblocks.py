#!/usr/bin/env python3
"""devblocks.py — per-block deviation, to separate "weak modulation" from "unmodulated carrier".

WHY THIS EXISTS
  gr_demod's carrier gate is `mag > 0.5*p90` — an AMPLITUDE gate. It asks "is the PA on?", NOT "is
  anything being modulated?". For a TDMA-gated transmitter the two coincide: the PA drops in the
  unused slot, those samples leave the mask, and RMS deviation is computed over modulated symbols
  only. For a transmitter that keys the PA CONTINUOUSLY, they do not: the unused slot contributes
  carrier-on samples with ~zero deviation, and they drag the RMS down.

  The dilution is exact. With a fraction `a` of carrier-on time actually modulated at deviation D,
      RMS = sqrt(a*D^2 + (1-a)*0^2) = D*sqrt(a)
  so a 50%-duty continuous-carrier transmitter reads 0.707*D and looks like a 30% modulation
  shortfall that is not there. Note: that is a sqrt(2), and sqrt(2) numerology is a known dead end. The difference is
  that this one is MECHANISTIC and FALSIFIABLE: if it is real, the per-block deviation is BIMODAL
  and the modulated blocks read full deviation. If the transmitter is genuinely weak, every block
  reads low and there is no second mode. This tool distinguishes them; arithmetic cannot.

WHAT IT DOES
  Nothing bespoke: it calls gr_demod's OWN run() and carrier_on(), i.e. the same GNU Radio
  freq_xlating_fir -> quadrature_demod chain that every project deviation figure comes from, and the
  same gate. The ONLY added arithmetic is per-block mean/RMS, which bench.py's rule 1 permits.

  devblocks.py <capture.iq> [--rate 4e6] [--bw 7000] [--if-offset 0] [--block-ms 10]
"""
import os
import sys

import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import gr_demod


def opt(n, d):
    return sys.argv[sys.argv.index(n) + 1] if n in sys.argv else d


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        return 2
    path = sys.argv[1]
    fs = float(opt("--rate", "4e6"))
    bw = float(opt("--bw", "7000"))
    ifo = float(opt("--if-offset", "0"))
    blk_ms = float(opt("--block-ms", "10"))

    # ---- identical to gr_demod.main's two passes, so the numbers are directly comparable ----
    f1, m1, fsi = gr_demod.run(path, fs, ifo, 20e3)
    on1 = gr_demod.carrier_on(m1)
    if on1.sum() < 1000:
        print("no carrier found in the capture")
        return 1
    offset = ifo + float(np.mean(f1[on1]))
    f2, m2, fsi = gr_demod.run(path, fs, offset, bw)
    on = gr_demod.carrier_on(m2)
    v = f2 - np.mean(f2[on])

    whole = float(np.sqrt(np.mean(v[on] * v[on])))
    print(f"{os.path.basename(path)}")
    print(f"  carrier offset {offset:+.0f} Hz   carrier-on {100.0*on.mean():.0f}%   "
          f"({on.sum()} samples @ {fsi/1e3:.0f} ksps)")
    print(f"  RMS deviation over ALL carrier-on samples : {whole:7.0f} Hz   <- what bench.py reports")

    # ---- per-block statistics over the carrier-on region ----
    n = int(round(fsi * blk_ms / 1000.0))
    nb = len(v) // n
    bl_dev, bl_on = [], []
    for i in range(nb):
        sl = slice(i * n, (i + 1) * n)
        msk = on[sl]
        if msk.mean() < 0.8:            # only blocks that are essentially fully keyed
            continue
        seg = v[sl][msk]
        bl_dev.append(float(np.sqrt(np.mean(seg * seg))))
        bl_on.append(i)
    if len(bl_dev) < 10:
        print("  too few fully-keyed blocks to analyse")
        return 0
    bl = np.array(bl_dev)

    # Split at the midpoint between the block-deviation extremes (robust percentiles, not a fit).
    lo, hi = float(np.percentile(bl, 5)), float(np.percentile(bl, 95))
    thr = 0.5 * (lo + hi)
    mod, qui = bl[bl >= thr], bl[bl < thr]
    print(f"  {len(bl)} fully-keyed {blk_ms:.0f} ms blocks:  p5 {lo:.0f}  p50 "
          f"{np.percentile(bl,50):.0f}  p95 {hi:.0f} Hz")
    print(f"  split at {thr:.0f} Hz -> MODULATED {len(mod)} blocks ({100.0*len(mod)/len(bl):.0f}%), "
          f"QUIET {len(qui)} blocks ({100.0*len(qui)/len(bl):.0f}%)")
    if len(mod):
        print(f"    modulated blocks : RMS deviation {np.sqrt(np.mean(mod*mod)):7.0f} Hz  "
              f"<- THE TRANSMITTER'S ACTUAL DEVIATION")
    if len(qui):
        print(f"    quiet blocks     : RMS deviation {np.sqrt(np.mean(qui*qui)):7.0f} Hz  "
              f"<- carrier on, (almost) nothing modulated")

    # A bimodal split means the whole-capture figure is a DILUTION, and by exactly sqrt(a).
    # THE SEPARATION TEST IS LOAD-BEARING. A midpoint split ALWAYS produces two
    # non-empty groups, so "10% in each" fires on a perfectly unimodal capture too — it does, on the
    # `ber` control (p5 784, p95 1272, quiet-mode 857 vs modulated 1139, ratio 0.75: one mode with
    # spread, not two modes): an assertion whose failing branch is unreachable.
    # Require the quiet mode to be genuinely SEPARATED before claiming dilution.
    sep = (float(np.sqrt(np.mean(qui * qui))) / max(float(np.sqrt(np.mean(mod * mod))), 1e-9)
           if len(qui) else 1.0)
    print(f"  mode separation quiet/modulated = {sep:.2f}   (<0.55 = genuinely two modes)")
    if sep < 0.55 and len(qui) >= 0.1 * len(bl) and len(mod) >= 0.1 * len(bl):
        a = len(mod) / len(bl)
        pred = float(np.sqrt(np.mean(mod * mod))) * np.sqrt(a)
        print(f"  ⇒ BIMODAL. modulated fraction a={a:.2f}; predicted whole-capture RMS "
              f"= dev*sqrt(a) = {pred:.0f} Hz vs measured {whole:.0f} Hz")
        print("    ⇒ the whole-capture figure UNDERSTATES the deviation: the carrier is keyed")
        print("      through unmodulated slots, which the amplitude gate cannot exclude.")
    else:
        print("  ⇒ NOT SEPARATED — one mode with spread, no unmodulated-carrier dilution.")
        print("    The whole-capture RMS is the transmitter's real deviation.")

    # Block timeline, so TDMA structure (or its absence) is visible rather than inferred.
    print("\n  block timeline (each char = one block; '#'=modulated '.'=quiet):")
    marks = "".join("#" if d >= thr else "." for d in bl)
    for i in range(0, len(marks), 100):
        print(f"    {i*blk_ms/1000.0:6.2f}s {marks[i:i+100]}")
    return 0


if __name__ == "__main__":
    sys.exit(main())

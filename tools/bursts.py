#!/usr/bin/env python3
"""bursts.py — locate key-downs in a long IQ capture and slice them out.

WHY: a whole-file deviation/decode analysis of a capture that is mostly silence is MEANINGLESS. A 95 s stock capture of
11 key-downs, decoded whole, runs the carrier gate over 70 % noise (carrier-on 100 %, obviously wrong) and
FEC-uncorrected frames emit garbage IDs — it reads as "EIGHT radios of off-air traffic". Sliced to where the signal
actually is, the SAME file gives carrier-on 23 %, RMS 1231 Hz, 14 calls, STRICT PASS. Nothing was wrong with the data.

BURST LOCATION NEEDS A ROLLING MAX OVER ~120 ms. DMR gates the carrier every 30 ms, so ANY short
contiguity test finds ZERO bursts — and a stock transmitter gates its PA to its own slot
(measured), which makes this mandatory, not optional, for stock captures.

  bursts.py <capture.iq> [--rate 4e6] [--min-s 1.5] [--outdir DIR] [--pad-ms 150]

Prints one line per burst, and writes <outdir>/<stem>_bN.iq slices ready for `bench.py file` and
`devblocks.py`. Envelope maths is mean/RMS/percentile only (bench.py rule 1); every VERDICT about a
slice comes from those two validated tools, never from here.
"""
import os
import sys

import numpy as np


def opt(n, d):
    return sys.argv[sys.argv.index(n) + 1] if n in sys.argv else d


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        return 2
    path = sys.argv[1]
    fs = float(opt("--rate", "4e6"))
    min_s = float(opt("--min-s", "1.5"))
    pad = float(opt("--pad-ms", "150")) / 1000.0
    outdir = opt("--outdir", os.path.dirname(os.path.abspath(path)))
    os.makedirs(outdir, exist_ok=True)

    # ---- envelope at 10 ms resolution, streamed so a 1.2 GB file does not need to fit in RAM ----
    step = int(fs * 0.010)
    env, amax = [], 0
    with open(path, "rb") as f:
        while True:
            b = f.read(step * 2 * 64)
            if not b:
                break
            a = np.frombuffer(b, dtype=np.int8).astype(np.float32)
            amax = max(amax, float(np.abs(a).max()))
            iq = a[0::2] + 1j * a[1::2]
            n = (len(iq) // step) * step
            if n == 0:
                continue
            env.extend(np.sqrt(np.mean(np.abs(iq[:n].reshape(-1, step)) ** 2, axis=1)))
    env = np.array(env)
    if env.size < 10:
        print("capture too short")
        return 1

    # rolling max over 120 ms bridges the 30 ms TDMA gating; without it every burst fragments
    w = 12
    roll = np.array([env[max(0, i - w):i + w + 1].max() for i in range(len(env))])
    floor = float(np.percentile(roll, 10))
    peak = float(np.percentile(roll, 99.5))
    print(f"{os.path.basename(path)}  {env.size*0.010:.0f} s  ampmax {amax:.0f}  "
          f"envelope floor {floor:.1f} peak {peak:.1f}")
    if peak <= floor * 2.0:
        print("  NO BURSTS: envelope has no contrast — nothing keyed in this capture.")
        return 0
    thr = floor + 0.30 * (peak - floor)
    on = roll > thr

    # contiguous runs
    idx = np.flatnonzero(np.diff(np.concatenate(([0], on.view(np.int8), [0]))))
    runs = [(idx[i] * 0.010, idx[i + 1] * 0.010) for i in range(0, len(idx), 2)]
    runs = [(a, b) for a, b in runs if (b - a) >= min_s]
    if not runs:
        print(f"  NO BURSTS >= {min_s}s above threshold.")
        return 0

    stem = os.path.splitext(os.path.basename(path))[0]
    for k, (t0, t1) in enumerate(runs):
        s0 = max(0.0, t0 - pad)
        s1 = t1 + pad
        out = os.path.join(outdir, f"{stem}_b{k}.iq")
        off = int(s0 * fs) * 2
        cnt = int((s1 - s0) * fs) * 2
        with open(path, "rb") as f:
            f.seek(off)
            data = f.read(cnt)
        with open(out, "wb") as g:
            g.write(data)
        print(f"  burst {k}: {t0:7.2f}-{t1:7.2f} s  ({t1-t0:5.2f} s)  -> {out}  "
              f"({len(data)/1e6:.0f} MB)")
    print(f"\n  now judge each slice with the VALIDATED tools, never from this file:")
    print(f"    bench.py file <slice> --rate {fs:.0f}")
    print(f"    devblocks.py <slice> --rate {fs:.0f}")
    return 0


if __name__ == "__main__":
    sys.exit(main())

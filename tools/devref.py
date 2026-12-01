#!/usr/bin/env python3
"""devref.py — a POSITIVE CONTROL for the deviation detector: synthesise 4FSK at a KNOWN deviation,
feed it to the SAME gr_demod.py pipeline, and see what number comes back.

WHY THIS EXISTS
  bench.py compares the transmitter against 1449 Hz — "the RMS of equiprobable +/-1944 / +/-648".
  That target is not validated end to end by anything else: the chain is calibrated only against a SINUSOID
  (TinySA FM: reads 1.005 at D=1944), and a sinusoid is not a pulse-shaped 4FSK waveform through a
  +/-7 kHz channel filter. So "reads 1057 where spec says 1449" has two possible readings, and no
  other measurement separates them:
      (a) the transmitter is 27% low
      (b) 1449 is not what a CORRECT transmitter reads through THIS pipeline
  This tool puts a signal of known deviation in at the front and reads the number out of the back.
  Nothing here touches hardware; it needs no radio and no bench time.

  Note: It does NOT tell you what pulse shape the SCT uses — that is not guessed here. It sweeps several
  shapes so the SPREAD is visible: if every shape reads ~1449 the target is shape-independent and
  trustworthy; if they scatter, the target is only meaningful once the shape is known.

OUTPUT FORMAT
  int8 interleaved IQ at --rate, exactly what gr_demod.py / bench.py consume (HackRF format).

USAGE
  ./devref.py                      # sweep the shapes at spec deviation, print the table
  ./devref.py --write out.iq --shape rrc --outer 1944
  ./devref.py --solve 1057         # what outer symbol would READ 1057 Hz through the pipeline
"""
import os
import subprocess
import sys

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
DMR_SYM = 4800.0                       # DMR symbol rate, baud
DMR_LEVELS = (1944.0, 648.0)           # outer, inner — ETSI TS 102 361-1
SPEC_RMS = float(np.sqrt((1944.0**2 + 648.0**2) / 2.0))   # 1449 Hz, equiprobable


def opt(n, d):
    return sys.argv[sys.argv.index(n) + 1] if n in sys.argv else d


# ---------------------------------------------------------------- pulse shapes
def rrc(beta, sps, span):
    """root-raised-cosine, unit peak at t=0 (the standard g(0)=1 normalisation)."""
    t = np.arange(-span * sps, span * sps + 1) / sps
    h = np.zeros_like(t)
    for i, x in enumerate(t):
        if abs(x) < 1e-9:
            h[i] = 1.0 - beta + 4.0 * beta / np.pi
        elif beta > 0 and abs(abs(x) - 1.0 / (4.0 * beta)) < 1e-9:
            h[i] = (beta / np.sqrt(2.0)) * (
                (1 + 2 / np.pi) * np.sin(np.pi / (4 * beta))
                + (1 - 2 / np.pi) * np.cos(np.pi / (4 * beta)))
        else:
            num = (np.sin(np.pi * x * (1 - beta))
                   + 4 * beta * x * np.cos(np.pi * x * (1 + beta)))
            den = np.pi * x * (1 - (4 * beta * x) ** 2)
            h[i] = num / den
    return h


def raised_cosine(beta, sps, span):
    t = np.arange(-span * sps, span * sps + 1) / sps
    with np.errstate(divide="ignore", invalid="ignore"):
        sinc = np.sinc(t)
        cos = np.cos(np.pi * beta * t)
        den = 1.0 - (2.0 * beta * t) ** 2
        h = sinc * np.where(np.abs(den) < 1e-9, np.pi / 4.0, cos / np.where(den == 0, 1, den))
    return h


def gaussian(bt, sps, span):
    t = np.arange(-span * sps, span * sps + 1) / sps
    a = np.sqrt(np.log(2.0) / 2.0) / bt
    h = np.exp(-(np.pi ** 2) * (t ** 2) / (2 * a ** 2)) if bt > 0 else None
    h = np.exp(-0.5 * (t / (a / np.pi)) ** 2)
    return h / h.max()


SHAPES = {
    "rect":   None,                                  # piecewise-constant frequency: RMS == 1449 BY DEFINITION
    "rc0.2":  lambda sps: raised_cosine(0.2, sps, 6),
    "rrc0.2": lambda sps: rrc(0.2, sps, 6),
    "rrc0.3": lambda sps: rrc(0.3, sps, 6),
    "gauss":  lambda sps: gaussian(0.5, sps, 4),
}


# ---------------------------------------------------------------- synthesis
def make_iq(shape, outer, secs, fs, seed=1, noise_db=None, duty=None):
    """Build int8 interleaved IQ of 4FSK whose SYMBOL-INSTANT levels are +/-outer, +/-outer/3."""
    inner = outer * (DMR_LEVELS[1] / DMR_LEVELS[0])
    levels = np.array([-outer, -inner, +inner, +outer])
    rng = np.random.default_rng(seed)
    nsym = int(secs * DMR_SYM)
    syms = levels[rng.integers(0, 4, nsym)]           # equiprobable, by construction

    sps_i = int(round(fs / DMR_SYM))                  # integer samples per symbol at the IQ rate
    if shape is None or SHAPES[shape] is None:
        freq = np.repeat(syms, sps_i)                 # rectangular: exact, no filter
    else:
        h = SHAPES[shape](sps_i)
        up = np.zeros(nsym * sps_i)
        up[::sps_i] = syms
        freq = np.convolve(up, h, mode="same")

    # instantaneous frequency -> phase -> complex baseband
    phase = 2.0 * np.pi * np.cumsum(freq) / fs
    iq = np.exp(1j * phase).astype(np.complex64)

    if duty:                                          # optional TDMA-like gating
        per = int(fs * 0.0275)                        # 27.5 ms DMR slot
        env = (np.arange(len(iq)) % (2 * per)) < int(2 * per * duty)
        iq = iq * env

    amp = 100.0                                       # ampmax ~100 = the admissible bench regime
    if noise_db is not None:
        n = (rng.normal(size=len(iq)) + 1j * rng.normal(size=len(iq))) / np.sqrt(2)
        iq = iq + n * (10 ** (-noise_db / 20.0))
    out = np.empty(2 * len(iq), dtype=np.int8)
    out[0::2] = np.clip(np.round(iq.real * amp), -127, 127)
    out[1::2] = np.clip(np.round(iq.imag * amp), -127, 127)
    return out, float(np.sqrt(np.mean(syms ** 2)))


def measure(path, fs, bw):
    """Run the REAL gr_demod.py and scrape its RMS deviation — the same code bench.py uses."""
    r = subprocess.run([sys.executable, os.path.join(HERE, "gr_demod.py"), path,
                        "--rate", repr(fs), "--bw", repr(bw)],
                       capture_output=True, text=True)
    rms = clip = duty = None
    for ln in r.stdout.splitlines():
        if ln.startswith("RMS deviation"):
            rms = float(ln.split()[2])
        if ln.startswith("carrier-on"):
            duty = ln.split()[1]
    if rms is None:
        sys.stderr.write(r.stdout + r.stderr)
    return rms, duty


def main():
    fs = float(opt("--rate", "4e6"))
    bw = float(opt("--bw", "7000"))
    secs = float(opt("--secs", "2"))
    outer = float(opt("--outer", "1944"))
    tmp = opt("--write", "/tmp/devref.iq")

    if "--write" in sys.argv and "--shape" in sys.argv:
        d, srms = make_iq(opt("--shape", "rrc0.2"), outer, secs, fs)
        d.tofile(tmp)
        print(f"wrote {tmp}  symbol-instant RMS = {srms:.0f} Hz")
        return 0

    print(f"POSITIVE CONTROL — synthetic 4FSK, outer +/-{outer:.0f} Hz, inner +/-{outer/3:.0f} Hz,")
    print(f"equiprobable by construction, through the SAME gr_demod.py pipeline "
          f"({fs/1e6:.0f} Msps, +/-{bw/1000:.0f} kHz channel).\n")
    gate = float(opt("--duty", "0")) or None
    noise = opt("--noise", None)
    noise = float(noise) if noise is not None else None
    if gate or noise is not None:
        print(f"  CONDITIONS: TDMA duty {gate if gate else 'CW'}   noise {noise if noise is not None else 'none'} dB\n")

    print(f"  {'shape':8s} {'symbol RMS':>11s} {'pipeline reads':>15s} {'ratio':>8s}   verdict")
    print("  " + "-" * 62)
    for name in SHAPES:
        d, srms = make_iq(name, outer, secs, fs, noise_db=noise, duty=gate)
        d.tofile(tmp)
        rms, duty = measure(tmp, fs, bw)
        if rms is None:
            print(f"  {name:8s}  PIPELINE FAILED")
            continue
        note = ""
        if name == "rect":
            note = "<- definitional: MUST read ~1449 or the control itself is broken"
        print(f"  {name:8s} {srms:11.0f} {rms:15.0f} {rms/srms:8.3f}   carrier-on {duty}  {note}")
    os.path.exists(tmp) and os.remove(tmp)
    print(f"\n  spec target quoted by bench.py: {SPEC_RMS:.0f} Hz")
    return 0


if __name__ == "__main__":
    sys.exit(main())

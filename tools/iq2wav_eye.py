#!/usr/bin/env python3
"""iq2wav_eye.py — int8 IQ -> 48 kHz discriminator WAV for dsd-fme, scaled from the MEASURED EYE.

WHY THIS EXISTS
---------------
iq2wav_gated.py fixes a real bug (peak-normalising a TDMA-gated signal scales the 4FSK down ~12x)
but two defects survive it, both measured against a stock DMR reference capture whose in-band SNR is
42.7 dB and whose eye is demonstrably clean (openness 3.4):

  1. CENTRE FREQUENCY FROM argmax. `find_offset()` takes the PSD peak. A 4FSK spectrum carries strong
     lines from sync patterns and symbol statistics, so its peak is NOT the carrier: on this capture
     the peak sits +1757 Hz from the true centre (measured, devdiag.py). Feeding an already-centred
     file through it re-introduces that error. Fix: power-weighted spectral CENTROID.

  2. SCALE REFERENCE SET BY PHASE-NULL SPIKES. The carrier-on mask is built from a 0.5 ms SMOOTHED
     envelope. Wherever |IQ| passes near zero the phase slews arbitrarily fast, so a single null
     sample produces an enormous discriminator excursion -- and a smoothed envelope stays high across
     such a null and admits it. Result on the reference capture: scale-ref 1.7889 rad = a claimed
     13565 Hz deviation on a signal whose real deviation is 1944 Hz, i.e. 7x too large, putting the
     actual 4FSK at 1/7 of full scale in the WAV. This is the very artefact iq2wav_gated's own
     comment warns about; masking on the SMOOTHED envelope did not eliminate it.
     Fix: mask on the RAW per-sample magnitude, and set the scale from the eye measured at the symbol
     instants rather than from an extreme percentile of a heavy-tailed distribution.

Everything here is measured, not tuned: the scale comes from the 4FSK outer level recovered by
timing recovery at 4800 Bd, and the tool PRINTS that level in Hz so a wrong scale is visible rather
than silent.

  iq2wav_eye.py in.iq out.wav [fs=4e6] [bw=7000] [--blank] [--sym 4800]

  --blank   silence the carrier-off gaps (default: keep them, which decodes better -- a real
            receiver's limiter presents full-scale noise between bursts and dsd-fme's symbol clock
            recovery prefers that to digital silence)
"""
import sys
from fractions import Fraction

import numpy as np
from scipy import signal

sys.path.insert(0, __file__.rsplit("/", 1)[0])
from iqreplay import (DMR_DEV_OUTER, DMR_SYMRATE, carrier_mask,  # noqa: E402
                      centre_offset, eye_deviation, inst_freq)

INTERMEDIATE = 250e3
WAV_RATE = 48000
FULL_SCALE = 22000          # what the 4FSK outer level maps to; leaves headroom for overshoot


def main():
    if len(sys.argv) < 3:
        print(__doc__)
        return 2
    infn, outfn = sys.argv[1], sys.argv[2]
    pos = [a for a in sys.argv[3:] if not a.startswith("--")]
    fs = float(pos[0]) if pos else 4e6
    bw = float(pos[1]) if len(pos) > 1 else 7000.0
    blank = "--blank" in sys.argv
    symrate = DMR_SYMRATE
    if "--sym" in sys.argv:
        symrate = float(sys.argv[sys.argv.index("--sym") + 1])
    outer = DMR_DEV_OUTER            # dPMR: pass --outer 1050 (inner assumed outer/3 for both)
    if "--outer" in sys.argv:
        outer = float(sys.argv[sys.argv.index("--outer") + 1])

    # --shift: files built by iqreplay.py --if-offset put the signal well outside the +/-12 kHz
    # centroid search (250 kHz by default), so this tool would otherwise demodulate pure noise and
    # report a confident-looking 0 syncs (a replay of a 26-call capture "fails" validation for exactly
    # this reason). Pass the same value used to generate the file.
    shift = 0.0
    if "--shift" in sys.argv:
        shift = float(sys.argv[sys.argv.index("--shift") + 1])

    d = np.fromfile(infn, dtype=np.int8).astype(np.float32)
    d = d[: (len(d) // 2) * 2]
    iq = d[0::2] + 1j * d[1::2]
    if shift:
        iq = iq * np.exp(-2j * np.pi * shift * np.arange(len(iq)) / fs)

    off = centre_offset(iq, fs)
    iq = iq * np.exp(-2j * np.pi * off * np.arange(len(iq)) / fs)

    dec = int(round(fs / INTERMEDIATE))
    if abs(fs / dec - INTERMEDIATE) > 1:
        print(f"fs={fs:g} is not an integer multiple of {INTERMEDIATE:g}")
        return 1
    x = signal.resample_poly(iq, 1, dec) if dec > 1 else iq
    fsi = fs / dec
    taps = signal.firwin(401, bw, fs=fsi)
    x = signal.fftconvolve(x, taps.astype(x.dtype), mode="same")

    fr = Fraction(WAV_RATE, int(fsi)).limit_denominator(10000)
    x = signal.resample_poly(x, fr.numerator, fr.denominator)
    fsw = fsi * fr.numerator / fr.denominator

    disc = np.angle(x[1:] * np.conj(x[:-1]))            # radians / sample
    fhz = disc * fsw / (2 * np.pi)
    mask = carrier_mask(x)[: len(fhz)]

    lv, rms, openness, nsym, cnts = eye_deviation(fhz, mask, fsw, symrate, outer)
    live = [x for x in lv if np.isfinite(x)]
    if len(live) < 4 or not np.isfinite(openness):
        # NEVER derive a scale from an unpopulated cluster. Doing so invents a 5425 Hz "outer
        # level" on a signal whose real deviation is 225 Hz, scales the WAV ~24x too small, and
        # produces a confident 0-sync decode that is pure tool artefact.
        print(f"EYE NOT 4-LEVEL ({len(live)} of 4 populated, counts {cnts}, "
              f"RMS dev {rms:.0f} Hz) — refusing to derive a scale from an empty cluster")
        return 1
    outer_m = max(abs(live[0]), abs(live[-1]))            # Hz
    rad = outer_m * 2 * np.pi / fsw

    out = disc.copy()
    if blank:
        out[~mask] = 0.0
    s16 = np.clip(out / rad * FULL_SCALE, -32767, 32767).astype(np.int16)

    import wave
    w = wave.open(outfn, "w")
    w.setnchannels(1)
    w.setsampwidth(2)
    w.setframerate(int(round(fsw)))
    w.writeframes(s16.tobytes())
    w.close()

    print(f"wrote {outfn}: {len(s16)} samples @{fsw:.0f} Hz")
    print(f"  centre offset {off:+.0f} Hz (centroid, not argmax)   carrier-on {100*mask.mean():.0f}%")
    print(f"  eye @{symrate:.0f}Bd levels " + " ".join(f"{v:+.0f}" for v in lv) +
          f" Hz  openness {openness:.1f}  n={nsym}")
    print(f"  scale ref = outer level {outer_m:.0f} Hz = {rad:.4f} rad -> {FULL_SCALE}"
          f"   (spec outer {DMR_DEV_OUTER:.0f} Hz; a ref of ~1.8 rad means the old null-spike bug)")
    clip = 100.0 * np.mean(np.abs(s16) >= 32767)
    print(f"  clipped {clip:.2f}%   RMS dev {rms:.0f} Hz")
    return 0


if __name__ == "__main__":
    sys.exit(main())

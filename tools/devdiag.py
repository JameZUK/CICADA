#!/usr/bin/env python3
"""devdiag.py — is the 4FSK deviation constellation of a captured DMR burst actually resolvable?

iqreplay.py can report nonsense deviation stats on a capture whose in-band SNR is a healthy 42.5 dB: 40 kHz "peak
deviation" (DMR max is 1944 Hz) and four all-negative clusters with wrong spacing. Two candidate causes, and they need
separating before --devscale can be trusted:

  A. TDMA carrier-off gaps. iq2wav_gated.py documents this exact trap: with no carrier the
     discriminator emits random phase steps up to +-pi, the largest value it can produce. If the
     envelope mask does not fully exclude the gaps, gap noise dominates every statistic.
  B. A wrong centre-frequency estimate. An FFT PEAK is not the centre of a modulated 4FSK spectrum
     -- sync patterns and symbol statistics put spectral lines off-centre. A constant offset error
     slides the whole constellation, which is what "all four clusters negative" looks like.

This prints the evidence to tell them apart: the two offset estimates side by side, the deviation
histogram as text at several envelope-mask strictnesses, and the gap duty cycle. No guessing.

  devdiag.py <capture.iq> --start S --dur D [--rate 4e6] [--bw 7000]
"""
import argparse

import numpy as np
from scipy import signal
from scipy.ndimage import uniform_filter1d

INTERMEDIATE = 250e3


def load(path, rate, t0, dur):
    with open(path, "rb") as f:
        f.seek(int(t0 * rate) * 2)
        raw = np.frombuffer(f.read(int(dur * rate) * 2), dtype=np.int8).astype(np.float32)
    raw = raw[: (len(raw) // 2) * 2]
    return raw[0::2] + 1j * raw[1::2]


def fft_peak_offset(x, rate):
    nf = 1 << 16
    win = np.hanning(nf)
    acc = np.zeros(nf)
    u = 0
    for i in range(0, len(x) - nf, nf):
        acc += np.abs(np.fft.fftshift(np.fft.fft(x[i:i + nf] * win))) ** 2
        u += 1
    acc /= max(u, 1)
    fax = np.fft.fftshift(np.fft.fftfreq(nf, 1 / rate))
    acc[np.abs(fax) < 2000] = 0
    acc[np.abs(fax) > 60e3] = 0
    return float(fax[np.argmax(acc)])


def centroid_offset(x, rate, bw=12e3):
    """Power-weighted spectral centroid inside +/-bw -- the CENTRE of the modulated spectrum,
    which is what an FM carrier estimate actually needs (unlike the peak)."""
    f, p = signal.welch(x, fs=rate, nperseg=1 << 14, return_onesided=False)
    f, p = np.fft.fftshift(f), np.fft.fftshift(p)
    m = np.abs(f) < bw
    f, p = f[m], p[m]
    p = p - np.median(p)
    p[p < 0] = 0
    return float((f * p).sum() / max(p.sum(), 1e-30))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("capture")
    ap.add_argument("--start", type=float, required=True)
    ap.add_argument("--dur", type=float, required=True)
    ap.add_argument("--rate", type=float, default=4e6)
    ap.add_argument("--bw", type=float, default=7000.0)
    a = ap.parse_args()

    x = load(a.capture, a.rate, a.start, a.dur)
    pk = fft_peak_offset(x, a.rate)
    ct = centroid_offset(x, a.rate)
    print(f"window {a.start:.2f}s +{a.dur:.2f}s   {len(x)} samples @ {a.rate:g}")
    print(f"  offset by FFT PEAK     {pk:+8.0f} Hz")
    print(f"  offset by SPECTRAL CENTROID {ct:+8.0f} Hz    (difference {ct-pk:+.0f} Hz)")

    for name, off in (("peak", pk), ("centroid", ct)):
        n = np.arange(len(x), dtype=np.float64)
        y = x * np.exp(-2j * np.pi * off * n / a.rate)
        dec = int(round(a.rate / INTERMEDIATE))
        y = signal.resample_poly(y, 1, dec)
        fs = a.rate / dec
        taps = signal.firwin(401, a.bw, fs=fs)
        y = signal.fftconvolve(y, taps.astype(y.dtype), mode="same")

        d = y[1:] * np.conj(y[:-1])
        fhz = np.angle(d) * fs / (2 * np.pi)
        env = uniform_filter1d(np.abs(y), size=int(fs / 1000))[1:]
        p99 = np.percentile(env, 99)

        print(f"\n=== centred on {name} offset ({off:+.0f} Hz), fs={fs:g} ===")
        print(f"  envelope: p1={np.percentile(env,1):.1f} p50={np.percentile(env,50):.1f} "
              f"p99={p99:.1f}   (deep gating => large p99/p1)")
        for strict in (0.30, 0.50, 0.70, 0.85):
            m = env > strict * p99
            v = fhz[m]
            if v.size < 500:
                print(f"  mask>{strict:.2f}p99: only {v.size} samples")
                continue
            keep = 100.0 * v.size / fhz.size
            print(f"  mask>{strict:.2f}p99 keeps {keep:5.1f}%  mean={v.mean():+7.0f} "
                  f"median={np.median(v):+7.0f}  |f| p99={np.percentile(np.abs(v),99):6.0f} "
                  f"p99.9={np.percentile(np.abs(v),99.9):7.0f} max={np.abs(v).max():8.0f} Hz")

        # histogram at the strictest useful mask, printed as text
        m = env > 0.70 * p99
        v = fhz[m]
        hist, edges = np.histogram(v, bins=48, range=(-3000, 3000))
        top = hist.max()
        print(f"  deviation histogram, mask>0.70p99, {v.size} samples "
              f"(DMR levels: -1944 -648 +648 +1944):")
        for i in range(48):
            c = 0.5 * (edges[i] + edges[i + 1])
            bar = "#" * int(60 * hist[i] / max(top, 1))
            mark = ""
            for lvl in (-1944, -648, 648, 1944):
                if abs(c - lvl) < 62.5:
                    mark = " <== spec"
            print(f"    {c:+6.0f} Hz |{bar:<60}| {hist[i]:7d}{mark}")


if __name__ == "__main__":
    main()

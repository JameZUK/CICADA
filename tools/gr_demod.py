#!/usr/bin/env python3
"""gr_demod.py — IQ -> 48 kHz NBFM WAV for dsd-fme, using GNU RADIO blocks instead of our own DSP.

WHY THIS REPLACES iq2wav_*.py
  Hand-rolled DSP produces confident WRONG answers whenever the code derives a reference value FROM THE DATA:
    * centre frequency from a PSD argmax           -> off by 1757 Hz on a 4FSK spectrum
    * envelope smoothing across TDMA gaps          -> deviation inflated 1.67x at K=1.0
    * k-means clusters left at their SEED when empty -> an unpopulated level printed as exactly
      +/-1944 Hz, i.e. a perfect spec match, and a WAV then scaled off that phantom "outer level"
      (5425 Hz on a signal whose real deviation is 225 Hz => ~24x too small => a confident 0-sync
      decode that was pure tool artefact)
    * a validator blind to its own --if-offset      -> 0 syncs reported on a 26-call recording
  dsd-fme's own help states the intended architecture: input is `tcp for SDR++/GNURadio Companion` or
  `filename.wav for 48K/1 wav files (SDR++, GQRX)`. A real SDR program is supposed to do the demod.

WHAT IS DIFFERENT IN PRINCIPLE
  Every DSP stage is a standard GNU Radio block, and the demodulator scale is a CLOSED-FORM CONSTANT
  rather than an estimate:
      quadrature_demod_cf(gain = fs / (2*pi))   ->  output is INSTANTANEOUS FREQUENCY IN Hz
  Nothing about that can be fooled by an empty cluster or a spectral artefact. The carrier offset is
  then just the DC component of the discriminator output -- textbook, not invented here -- and the
  only numpy left is mean/RMS/threshold.

  pass 1  wide channel (+/-20 kHz) -> demod -> mean = carrier offset in Hz
  pass 2  freq_xlating centred on that offset, narrow channel -> demod -> stats + WAV

  gr_demod.py in.iq [out.wav] [--rate 4e6] [--bw 7000] [--dev 1944] [--sym 4800] [--if-offset 0] [--overs]
  --overs     also print one `OVER {json}` line per over: its carrier offset, RMS deviation, first-burst transient
              and burst-to-burst spread (over_stats) — the transmitter per over, for a recover capture
  --selftest  over_stats on synthetic TDMA 4FSK of known offset/deviation/transient (pure numpy, no gnuradio needed)
"""
import os
import sys
import wave

import numpy as np
try:
    from gnuradio import analog, blocks, filter, gr
except ImportError:      # over_stats() + its selftest are pure numpy: they run (and gate the build) without the toolbox
    gr = None


def opt(n, d):
    return sys.argv[sys.argv.index(n) + 1] if n in sys.argv else d


def carrier_on(mag):
    """Boolean carrier-on mask: `mag > 0.5 * percentile(mag, 90)` (or, with --sparse, the opt-in rule below).

    The default assumes the burst occupies MORE than 10% of the file (a ~17%-duty capture passes), and it is the rule
    the golden fixtures are validated against. It is load-bearing: this mask has THREE consumers (the carrier-offset
    estimate, the deviation statistics, the WAV scale reference), so a change made for one moves the others. Two
    replacements were measured and both are wrong:
      * span rule `floor + 0.30*(peak-floor)` — fixes the sparse case, BREAKS high-duty captures: on the
        oracle-validated dPMR fixture the scale ref goes 1997 -> 2279 Hz, scaling the audio down and turning clean
        frames into CRC errors (TG=0000001 -> TG=(CRC ERR), same file, same decoder).
      * Otsu — worse: on a MOSTLY-KEYED file there is no noise/carrier bimodality, so the two-class split carves up the
        burst itself (carrier-on 68% -> 53%, calls 18 -> 7).
    Both assume a duty regime as much as the default does. Do not re-tune a load-bearing DSP primitive to accommodate
    ONE awkward input; a sparse capture gets its OWN entry point.
    """
    import numpy as _np
    if "--sparse" in sys.argv:
        # SPARSE ENTRY POINT — OPT-IN, and deliberately SEPARATE: never automatic, and the default `0.5*p90` below is
        # untouched and still what the goldens gate.
        #
        # WHEN TO USE IT: a capture whose keyed burst occupies UNDER ~10% of the file. There
        # `percentile(mag,90)` never reaches the burst, so `0.5*p90` lands in the NOISE FLOOR and
        # gates noise as carrier. MEASURED on an off-DC 15 s capture of an 8 s keying:
        #     p50=0.0001  p90=0.0002  p99=0.7009  ->  thr=0.0001, carrier-on 25% of NOISE
        # Consequences downstream: RMS deviation 2287 Hz (vs ~1074 baseband), WAV scale ref p99.5=6816 Hz (vs 2541),
        # syncs=0, with the transmitter fine throughout (a stock radio took the call) — purely a gating failure.
        #
        # THE RULE: floor + 0.30*(peak-floor), on percentiles so a single spike cannot set it.
        # This is the span rule the docstring records as "fixes the sparse case, BREAKS high-duty
        # captures" — which is exactly why it lives HERE, behind a flag, instead of replacing the
        # default. Regime-appropriate and explicitly chosen, not auto-detected.
        floor = float(_np.percentile(mag, 10))
        peak  = float(_np.percentile(mag, 99.5))
        if peak <= floor * 1.5:      # no contrast -> continuous carrier; keep everything
            return _np.ones_like(mag, dtype=bool)
        return mag > floor + 0.30 * (peak - floor)
    return mag > 0.5 * _np.percentile(mag, 90)


class Demod(gr.top_block if gr else object):
    """int8 IQ file -> channel filter -> FM discriminator in Hz -> float files."""

    def __init__(self, path, fs, centre, bw, out_f, out_mag, decim=16):
        gr.top_block.__init__(self)
        src = blocks.file_source(gr.sizeof_char, path, False)
        i2c = blocks.interleaved_char_to_complex()
        scl = blocks.multiply_const_cc(1.0 / 128.0)
        taps = filter.firdes.low_pass(1.0, fs, bw, bw * 0.4)
        xlat = filter.freq_xlating_fir_filter_ccf(decim, taps, centre, fs)
        fsi = fs / decim
        # closed-form scale: output of the discriminator is then literally Hz.
        qd = analog.quadrature_demod_cf(fsi / (2.0 * np.pi))
        mag = blocks.complex_to_mag()
        self.connect(src, i2c, scl, xlat, qd, blocks.file_sink(gr.sizeof_float, out_f, False))
        self.connect(xlat, mag, blocks.file_sink(gr.sizeof_float, out_mag, False))
        self.fsi = fsi


def over_stats(f, mag, fsi, gap_s=0.15, min_s=0.1, trim_s=0.001):
    """the TRANSMITTER, PER OVER — for a recover capture: is the data message sent right after a primer on a different
    carrier or deviation from one sent alone? (dsd-fme re-derives DC and gain from every sync, so its clean decode
    proves the bits, not the carrier.) f = discriminator output in Hz, mag = its magnitude, both at fsi.

    The mask is its OWN, not carrier_on(): a recover chunk is ~5 % carrier (TDMA halves it again), below the 10 % that
    carrier_on's p90 rule assumes, where it gates everything "on". Here the threshold is 12 dB over the NOISE — 4 x the 10th
    percentile magnitude (noise, for any duty < 90 %) — and never relative to the loudest over: a High primer next to a Low
    message spans ~40 dB on this bench (-79 .. -1 dBFS back to back), and a midpoint between noise and the primer sits
    ABOVE the message (the selftest's weak over). Noise crossing it is dropped by the 5 ms run rule.
    Runs of carrier-on samples = TDMA bursts (< 5 ms runs dropped as noise); bursts whose off-time is < gap_s join one over;
    overs shorter than min_s are dropped. Each burst is trimmed by trim_s at both ends (the PA ramp). Per over -> dict:
      t0, t1        seconds from the start of f
      bursts        TDMA bursts in it
      off_hz        the mean frequency over its carrier-on samples = its carrier offset from the demod centre
      rms_hz        RMS deviation about that mean
      first_hz      the first burst's mean minus off_hz (a key-up transient)
      burst_sd_hz   the standard deviation of the per-burst means (a drift or wander across the over)
    Note: The mean of 4FSK depends on the symbols as well as the carrier (the sync words are +-3 only): compare like
    with like — a data message with a data message — never a voice over with a data over. RESOLUTION: one burst's mean
    of ~132 random symbols scatters 1449/sqrt(132) = ~126 Hz (1 sigma) — first_hz on ONE over cannot see a transient
    under ~400 Hz; average it across many messages. An over's off_hz scatters 126/sqrt(bursts) (~38 Hz for an 11-burst
    data message)."""
    f = np.asarray(f, dtype=np.float64); mag = np.asarray(mag, dtype=np.float64)
    n = min(len(f), len(mag)); f, mag = f[:n], mag[:n]
    if n == 0:
        return []
    lo, hi = np.percentile(mag, 10), np.percentile(mag, 99.5)
    if not hi > 4.0 * max(lo, 1e-12):          # < 12 dB from noise to peak: no carrier to segment
        return []
    on = mag > 4.0 * max(lo, 1e-12)            # 12 dB over the NOISE — never relative to the loudest over (see above)
    d = np.diff(np.concatenate(([0], on.astype(np.int8), [0])))
    st, en = np.flatnonzero(d == 1), np.flatnonzero(d == -1)
    keep = (en - st) >= int(0.005 * fsi)
    st, en = st[keep], en[keep]
    tr = int(trim_s * fsi)
    out, i = [], 0
    while i < len(st):
        j = i
        while j + 1 < len(st) and (st[j + 1] - en[j]) < gap_s * fsi:
            j += 1
        if (en[j] - st[i]) >= min_s * fsi:
            bs = [(a + tr, b - tr) for a, b in zip(st[i:j + 1], en[i:j + 1]) if b - a > 2 * tr + 10]
            if bs:
                sel = np.concatenate([f[a:b] for a, b in bs])
                mu = float(np.mean(sel))
                bm = np.array([np.mean(f[a:b]) for a, b in bs])
                out.append({"t0": round(st[i] / fsi, 4), "t1": round(en[j] / fsi, 4), "bursts": len(bs),
                            "off_hz": round(mu, 1), "rms_hz": round(float(np.sqrt(np.mean((sel - mu) ** 2))), 1),
                            "first_hz": round(float(bm[0] - mu), 1), "burst_sd_hz": round(float(np.std(bm)), 1)})
        i = j + 1
    return out


def _selftest_overs():
    """Synthetic 4FSK (+-1944/+-648 Hz, 4800 baud, TDMA 27.5 ms on / 32.5 ms off) at fsi = 250 ksps in BAND-LIMITED noise
    (correlated, as after the channel filter), 15 s at ~5 % burst duty like a real recover chunk: a strong 1 s over at +200 Hz
    (a High primer), then a 0.66 s over 27 dB WEAKER at -100 Hz whose FIRST burst sits +1500 Hz higher (a Low message with a
    key-up transient). over_stats must find exactly 2 overs with the right burst counts, offsets, deviation, transient and
    timing — and none in noise alone. Tolerances are 3 sigma of the SYMBOL noise: one burst's mean of ~132 random symbols
    scatters 1449/sqrt(132) = 126 Hz; an over's mean 126/sqrt(bursts)."""
    rng = np.random.default_rng(7)
    fsi, sps = 250e3, 250e3 / 4800.0
    T = int(15.0 * fsi)                         # ~5 % burst duty, as a real recover chunk (the p90 rule fails here)
    def noise():
        z = rng.normal(0, 0.002, T) + 1j * rng.normal(0, 0.002, T)
        z = np.convolve(z, np.ones(25) / 5.0, mode="same")        # ~10 kHz wide: runs of noise last ~0.1 ms, not 1 sample
        return rng.normal(0, 3000, T), np.abs(z)
    f, mag = noise()
    def over(t0, dur, off, amp, first_extra=0.0):
        k, t = 0, t0
        while t + 0.0275 <= t0 + dur + 1e-9:
            a, b = int(t * fsi), int((t + 0.0275) * fsi)
            sym = rng.choice((-1944.0, -648.0, 648.0, 1944.0), size=int((b - a) / sps) + 2)
            f[a:b] = np.repeat(sym, int(np.ceil(sps)))[:b - a] + off + (first_extra if k == 0 else 0.0)
            mag[a:b] = amp * (1.0 + rng.normal(0, 0.01, b - a))
            k += 1; t += 0.060
        return k
    k1 = over(0.5, 1.0, 200.0, 0.5); k2 = over(2.0, 0.66, -100.0, 0.5 * 10 ** (-27 / 20.0), 1500.0)
    o = over_stats(f, mag, fsi)
    bad = 0
    def chk(name, ok):
        nonlocal bad
        print("  %-60s -> %s" % (name, "ok" if ok else "*** WRONG: %r ***" % o)); bad += not ok
    chk("two overs found (the second 27 dB weaker)", len(o) == 2)
    if len(o) == 2:
        chk("burst counts %d / %d" % (k1, k2), o[0]["bursts"] == k1 and o[1]["bursts"] == k2)
        exp2 = -100.0 + 1500.0 / k2
        chk("offsets +200 / %+.0f Hz (within 3 sigma)" % exp2, abs(o[0]["off_hz"] - 200) < 3 * 126 / k1 ** 0.5
            and abs(o[1]["off_hz"] - exp2) < 3 * 126 / k2 ** 0.5)
        chk("RMS deviation 1449 Hz (within 6 %)", abs(o[0]["rms_hz"] - 1449) < 87)
        chk("over 2's first-burst transient ~+%.0f Hz, over 1's ~0 (3 sigma)" % (1500 - 1500.0 / k2),
            abs(o[1]["first_hz"] - (1500 - 1500.0 / k2)) < 380 and abs(o[0]["first_hz"]) < 380)
        chk("timing: over 1 at 0.5 s, over 2 at 2.0 s", abs(o[0]["t0"] - 0.5) < 0.01 and abs(o[1]["t0"] - 2.0) < 0.01)
    f, mag = noise()
    o = over_stats(f, mag, fsi)
    chk("noise alone -> no overs", o == [])
    print("SELFTEST %s" % ("PASSED" if not bad else "FAILED"))
    return 1 if bad else 0


def run(path, fs, centre, bw):
    f_out, m_out = "/tmp/grf.f32", "/tmp/grm.f32"
    tb = Demod(path, fs, centre, bw, f_out, m_out)
    tb.run()
    f = np.fromfile(f_out, dtype=np.float32)
    m = np.fromfile(m_out, dtype=np.float32)
    n = min(len(f), len(m))
    os.remove(f_out)
    os.remove(m_out)
    return f[:n], m[:n], tb.fsi


def main():
    if "--selftest" in sys.argv:
        return _selftest_overs()
    if len(sys.argv) < 2:
        print(__doc__)
        return 2
    path = sys.argv[1]
    outwav = sys.argv[2] if len(sys.argv) > 2 and not sys.argv[2].startswith("--") else None
    fs = float(opt("--rate", "4e6"))
    bw = float(opt("--bw", "7000"))
    dev = float(opt("--dev", "1944"))
    sym = float(opt("--sym", "4800"))

    # ---- pass 1: wide, to find the carrier offset as the DC of the discriminator ----
    # --if-offset: iqreplay.py deliberately parks the signal ~250 kHz off DC so the HackRF's LO leakage falls outside
    # the receiver's channel. Pass 1 only searches +/-20 kHz, so without being TOLD about that offset it demodulates
    # noise and reports confident garbage (RMS dev 3019 Hz on a 1266 Hz signal, 0 syncs). The offset must be declared,
    # never guessed.
    ifo = float(opt("--if-offset", "0"))
    f1, m1, fsi = run(path, fs, ifo, 20e3)
    on = carrier_on(m1)
    if on.sum() < 1000:
        print("no carrier found in the capture")
        return 1
    offset = ifo + float(np.mean(f1[on]))
    print(f"carrier offset {offset:+.0f} Hz   (DC of the FM discriminator — no argmax, no centroid)")
    if "--overs" in sys.argv:
        # per-over carrier/deviation from pass 1's WIDE discriminator (centred on the DECLARED --if-offset, so it does
        # not depend on carrier_on's mask, which a sparse capture defeats); offsets are relative to that centre, i.e.
        # absolute carrier offset + the HackRF's own LO error — compare overs WITHIN one capture.
        import json
        for k, o in enumerate(over_stats(f1, m1, fsi)):
            print("OVER " + json.dumps(dict(o, k=k)))

    # ---- pass 2: centred, narrow channel ----
    f2, m2, fsi = run(path, fs, offset, bw)
    on = carrier_on(m2)
    v = f2[on] - np.mean(f2[on])
    duty = 100.0 * on.mean()
    print(f"carrier-on {duty:.0f}%   samples {on.sum()}   channel +/-{bw/1000:.1f} kHz @ {fsi/1e3:.0f} ksps")
    # 1449 is not just quoted here, it is VALIDATED: tools/devref.py pushes synthetic 4FSK of known deviation through
    # this exact pipeline and it comes back 1396-1459 Hz (0.999 for RRC) under CW, 17% TDMA gating and 20 dB SNR alike.
    # Any figure printed automatically beside every result becomes the target, so this one had to earn it.
    print(f"RMS deviation   {np.sqrt(np.mean(v*v)):8.0f} Hz     (DMR spec 1449 Hz for equiprobable "
          f"+/-1944/+/-648; pipeline VALIDATED at 1396-1459 for a correct signal — devref.py)")
    print(f"|dev| p99       {np.percentile(np.abs(v), 99):8.0f} Hz     (DMR outer symbol is 1944 Hz)")

    # deviation histogram at the symbol instants, printed so the level structure is visible
    sps = fsi / sym
    best, bestph = None, 0
    for ph in range(int(sps)):
        idx = np.round(ph + np.arange(int((len(f2) - ph - 1) / sps)) * sps).astype(int)
        idx = idx[(idx < len(f2))]
        idx = idx[on[idx]]
        if idx.size < 200:
            continue
        s = f2[idx] - np.mean(f2[on])
        if best is None or np.mean(s * s) > np.mean(best * best):
            best, bestph = s, ph
    if best is not None:
        hist, edges = np.histogram(best, bins=24, range=(-3000, 3000))
        top = max(hist.max(), 1)
        print(f"\nsymbol-instant deviation histogram ({best.size} symbols, timing phase {bestph}):")
        for i in range(24):
            c = 0.5 * (edges[i] + edges[i + 1])
            mark = "  <== DMR level" if min(abs(c - l) for l in (-1944, -648, 648, 1944)) < 125 else ""
            print(f"  {c:+6.0f} Hz |{'#' * int(50 * hist[i] / top):<50}| {hist[i]:6d}{mark}")
        # NO VERDICT HERE. Scoring "bins above 10% of peak" declares a capture dsd-fme decodes 26 CALLS from to be "not
        # 4-level 4FSK": invented thresholds on a pulse-shaped signal produce confident wrong answers. The histogram is
        # INFORMATION; the decode is the verdict.

    # ---- WAV for dsd-fme: scale is deviation-relative, not data-derived ----
    if outwav:
        # dsd-fme accepts 48000 or 96000 ONLY (its own help): 250 kHz decimated by 5 = 50 kHz, which dsd-fme cannot use
        # — a silent zero-decode.
        #
        # SCALE: a robust percentile of |deviation| over CARRIER-ON samples, not a fixed constant and not a cluster fit.
        # A fixed `dev` constant is honest but clips an out-of-spec transmitter: a capture with p99 |dev| = 4479 Hz,
        # scaled as if the outer symbol were 1944 Hz, clips and drops the decode from 26 calls to 0. A percentile adapts
        # without being fooled by an empty cluster or an envelope null.
        from fractions import Fraction
        from scipy import signal as _sig
        d = f2 - np.mean(f2[on])
        if "--noblank" not in sys.argv:
            d = np.where(on, d, 0.0)          # silence carrier-off gaps, not amplified noise
        ref = float(np.percentile(np.abs(d[on]), 99.5))
        fr = Fraction(48000, int(round(fsi))).limit_denominator(1000)
        y = _sig.resample_poly(d, fr.numerator, fr.denominator)
        s16 = np.clip(y / max(ref, 1e-9) * 26000.0, -32767, 32767).astype(np.int16)
        print(f"  WAV scale ref = p99.5|dev| {ref:.0f} Hz -> 26000  "
              f"(clipped {100.0*np.mean(np.abs(s16) >= 32767):.2f}%)")
        w = wave.open(outwav, "w")
        w.setnchannels(1)
        w.setsampwidth(2)
        w.setframerate(48000)
        w.writeframes(s16.tobytes())
        w.close()
        print(f"wrote {outwav}: {len(s16)} samples @48000 Hz")
    return 0


if __name__ == "__main__":
    sys.exit(main())

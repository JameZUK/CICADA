#!/usr/bin/env python3
"""iqreplay.py — turn a captured OTA key-down into a LOOPABLE HackRF TX file.

WHY THIS EXISTS
---------------
Hand-keyed transmissions are the scarcest resource on a bench. They cannot be scripted, a mis-timed capture window
wastes them outright, and a hypothesis that needs an A/B/C/D sweep needs perfectly-comparable transmissions dozens of
times — and every hand-keyed run differs in level, timing and duration, so "intermittent" results cannot be told apart
from real effects.

This tool converts one key-down of a raw-sample capture of a real stock DMR transmission into a clean int8 IQ file
that `hackrf_transfer -t <file> -R` transmits ON AN INFINITE LOOP: identical modulation, identical duration, identical
level, forever, with nobody keying. That turns a scarce one-shot event into a bench signal generator.

It does two more things that matter more than the convenience:

  1. It MEASURES what it is about to transmit -- carrier offset, TRUE in-band SNR, peak deviation,
     the 4FSK deviation clusters and OBW99 -- so a replay is never trusted on the assumption that
     the capture was good. `--list` reports this per key-down before anything is generated.

  2. `--devscale K` rescales the instantaneous frequency deviation by K, re-modulating the SAME symbols at a different
     deviation — the direct test of a deviation hypothesis (a receiver that responds to an ~2-3x UNDER-deviated TX and
     is deaf to a spec-deviated commercial signal => RX chain over-ranging). Sweeping K holds EVERYTHING else identical
     -- same symbols, same timing, same level, same frequency -- which sweeping a transmitter's MOD_GAIN can never do.

THE "16.6 dB MARGINAL CAPTURE" WARNING FROM ota_segment.py DOES NOT APPLY TO A FILTERED REPLAY.
  That figure is a WIDEBAND envelope contrast over the full ~3 MHz capture bandwidth. DMR occupies
  ~9 kHz, so filtering to the channel recovers 10*log10(3e6/12.5e3) ~= 24 dB of processing gain.
  This tool reports the in-band SNR it actually measures after filtering -- read THAT number, and
  do not carry the wideband verdict over to a replay.

SIGNAL PATH
  int8 IQ @ 4 Msps
    -> shift measured carrier offset to exact DC      (so the replay is on-frequency by construction)
    -> decimate /16 to 250 ksps                       (cheap; DMR is 9 kHz wide, nothing is lost)
    -> narrow FIR LPF to +/-BW                        (discards ~99.6% of the capture's noise power)
    -> [optional] scale instantaneous deviation by K   (--devscale; the hypothesis sweep)
    -> interpolate back up to the TX rate
    -> 1 ms raised-cosine on/off ramp, normalise to full scale, int8
    -> [burst][silence gap] so `-R` looping presents a CARRIER EDGE every cycle

THE GAP IS NOT COSMETIC. dPMR RX acquisition arms CARRIER_READY on the carrier EDGE rather than holding it asserted,
  so a continuously-transmitting replay would present no edge at all and could not exercise acquisition. Every
  generated file therefore ends in silence.

USAGE
  iqreplay.py <capture.iq> --list
  iqreplay.py <capture.iq> --seg N  -o out.iq [--devscale 1.0] [--gap 2.0] [--tx-rate 2e6]
  iqreplay.py <capture.iq> --start 11.72 --dur 1.53 -o out.iq

  --rate       capture sample rate (default 4e6), int8 interleaved I,Q (hackrf_transfer -r)
  --seg N      use auto-detected key-down N (see --list)
  --start/--dur  explicit window in seconds instead of --seg
  --guard      seconds trimmed off EACH end of the key-down to drop the PA ramp (default 0.15).
               Note: 0.15 s CUTS THE CALL START (voice LC header + PI header live in the first ~200 ms): use
               --guard 0 for anything that tests call setup.
  --in-offset  where the signal sits in the CAPTURE, Hz (default 0 = centred). Recipe captures (paircap,
               hrfsens record=, oraclecap hackrf=1, the reference captures) park it at +250000: pass that,
               or --list/--seg measure nothing (the /16 decimation aliases a +250 kHz carrier onto DC).
  --bw         one-sided channel filter in Hz (default 7000; DMR OBW ~8.7 kHz total)
  --devscale K deviation multiplier (default 1.0 = faithful). K=1.0 STILL goes through the
               demod/remod path, so validating K=1.0 decodes proves the path is transparent and
               makes K!=1 results trustworthy. --faithful skips demod/remod entirely.
  --faithful   bypass demod/remod (shift+filter+resample only); ignores --devscale
  --gap        seconds of silence appended, so `-R` gives a carrier edge each loop (default 2.0)
  --tx-rate    HackRF TX sample rate (default 2e6; HackRF supports 2-20 MHz)
  --amp        peak int8 amplitude (default 100 of 127 -- headroom avoids DAC clipping spurs)
"""
import argparse
import os
import sys

import numpy as np
from scipy import signal
from scipy.ndimage import maximum_filter1d

# DMR 4FSK symbol deviations, ETSI TS 102 361-1: outer +/-1944 Hz, inner +/-648 Hz.
DMR_DEV_OUTER = 1944.0
DMR_DEV_INNER = 648.0
DMR_SYMRATE = 4800.0

INTERMEDIATE = 250e3  # rate we filter and demod at; 4e6/16, ~52 samples per DMR symbol


# ---------------------------------------------------------------- capture access

def iq_bytes(path):
    return os.path.getsize(path)


def load_window(path, rate, t0, dur, in_offset=0.0):
    """Read one time window as complex64. Seeks -- never loads the whole capture.
    in_offset: where the signal SITS in the capture (Hz); it is shifted to DC here, so everything downstream sees the
    centred signal it was written for (every recipe capture parks the carrier at +250 kHz)."""
    off = int(t0 * rate) * 2
    n = int(dur * rate) * 2
    with open(path, "rb") as f:
        f.seek(off)
        raw = np.frombuffer(f.read(n), dtype=np.int8).astype(np.float32)
    raw = raw[: (len(raw) // 2) * 2]
    x = raw[0::2] + 1j * raw[1::2]
    if in_offset:
        x = x * np.exp(-2j * np.pi * in_offset * (np.arange(len(x)) + int(t0 * rate)) / rate)
    return x


def envelope(path, rate, res=0.01, in_offset=0.0, bw=7000.0):
    """Streamed envelope, one value per `res` seconds.
    in_offset == 0: wideband RMS (the original behaviour, for captures centred on the signal).
    in_offset != 0: IN-CHANNEL amplitude (+/-bw around in_offset). A wideband RMS of an off-centre capture follows
    whatever else is in the 4 MHz — measured on a stock ENCRYPTED reference: a segment began 1.8 s after the real
    key-up, and the window shift then cut the call start (VLC + PI) off."""
    n = int(round(rate * res))
    # one envelope value is EXACTLY `res` seconds or the index->time map (index * res, every caller) drifts: rounding
    # the block down to whole decimation groups makes it shorter at a rate where rate*res is not a multiple of dec
    # (3.2 MS/s: 32000 % 12 != 0). Refuse such a rate loudly instead of drifting quietly; exact at 4 MS/s (40000/16).
    if abs(rate * res - n) > 1e-6:
        raise ValueError("envelope: rate*res = %g samples is not whole" % (rate * res))
    blk = n * 2
    out = []
    if in_offset:
        dec = max(1, int(rate // 250e3))
        if n % dec:
            raise ValueError("envelope: %d samples per %g s block is not a whole number of %d-sample decimation groups "
                             "at %g S/s — the block would be shorter than res and the time axis would drift" % (n, res, dec, rate))
        h = signal.firwin(255, bw, fs=rate / dec)
        zi = np.zeros(len(h) - 1, dtype=np.complex64)
        k0 = 0
    with open(path, "rb") as f:
        while True:
            b = f.read(blk)
            if len(b) < blk:
                break
            a = np.frombuffer(b, dtype=np.int8).astype(np.float32)
            if not in_offset:
                out.append(float((a * a).mean() ** 0.5))
                continue
            x = (a[0::2] + 1j * a[1::2]) * np.exp(-2j * np.pi * in_offset * (np.arange(blk // 2) + k0) / rate)
            k0 += blk // 2
            # ANTI-ALIAS BEFORE DECIMATING. `x[::dec]` folds every 250 kHz band onto the channel — including the
            # HackRF's DC spike, which the -in_offset shift moves to -250 kHz = exactly 0 Hz after decimation (a
            # constant floor inside the 7 kHz filter) and ~12 dB of wideband noise. Integrate-and-dump (a dec-sample
            # boxcar, then one sample per group) nulls k*fs/dec — every frequency that would land on DC — with
            # negligible droop across +/-bw. The FIR below then sets the channel.
            y, zi = signal.lfilter(h, 1, x.reshape(-1, dec).mean(axis=1), zi=zi)
            out.append(float(np.mean(np.abs(y) ** 2) ** 0.5))
    return np.array(out)


def find_bursts(env, res, min_seg=0.4, bridge=0.25, on_frac=0.50, off_frac=0.30):
    """Key-downs via hysteresis on a BRIDGED envelope.

    The bridge is mandatory for DMR: TDMA gates the carrier off every ~30 ms, so a single 8 s
    key-down returns to the noise floor ~130 times and direct thresholding finds ZERO key-downs.
    A sliding MAX over a window longer than one 60 ms TDMA period collapses the gating into the
    burst envelope, which is what "a key-down" means. (Same reasoning as ota_segment.py.)
    """
    w = max(1, int(bridge / res))
    br = maximum_filter1d(env, size=w, mode="nearest")
    lo, hi = np.percentile(br, [5, 99])
    on, off = lo + on_frac * (hi - lo), lo + off_frac * (hi - lo)
    segs, start, active = [], None, False
    for i, v in enumerate(br):
        if not active and v > on:
            active, start = True, i
        elif active and v < off:
            active = False
            if (i - start) * res >= min_seg:
                segs.append((start * res, i * res))
    if active and (len(br) - start) * res >= min_seg:
        segs.append((start * res, len(br) * res))
    return segs


# ---------------------------------------------------------------- measurement

def centre_offset(x, rate, search=12e3):
    """Centre of the MODULATED spectrum -- its power-weighted centroid, NOT its peak.

    MEASURED (devdiag.py, a stock DMR segment): the FFT peak sits +1757 Hz away from the true centre. A 4FSK spectrum
    carries strong lines from sync patterns and symbol statistics, so its peak is not the carrier. Centring on the peak
    slides the entire deviation constellation negative by exactly that 1757 Hz and makes every deviation statistic wrong
    (four "clusters" all negative, at nothing like the spec levels). Centring on the centroid puts the mean
    instantaneous frequency at -36 Hz, i.e. correct. Do not "simplify" this back to an argmax.
    """
    f, p = signal.welch(x, fs=rate, nperseg=min(len(x), 1 << 14), return_onesided=False)
    f, p = np.fft.fftshift(f), np.fft.fftshift(p)
    m = np.abs(f) < search
    f, p = f[m], p[m]
    p = p - np.median(p)                 # strip the noise pedestal so it cannot pull the centroid
    p[p < 0] = 0
    return float((f * p).sum() / max(p.sum(), 1e-30))


def inband_snr(x, rate, bw):
    """TRUE in-band SNR: signal+noise power inside +/-bw vs noise density outside, scaled to bw.

    This is the number that decides whether a replay is clean. The wideband envelope contrast that
    ota_segment.py reports is ~24 dB pessimistic for a narrowband signal in a 3 MHz capture.
    """
    f, p = signal.welch(x, fs=rate, nperseg=min(len(x), 1 << 14), return_onesided=False)
    f = np.fft.fftshift(f)
    p = np.fft.fftshift(p)
    inb = np.abs(f) <= bw
    # noise reference: a guard band well clear of the channel but inside the capture passband
    ref = (np.abs(f) > 4 * bw) & (np.abs(f) < 40 * bw)
    if ref.sum() < 8 or inb.sum() < 8:
        return float("nan")
    n_density = np.median(p[ref])                 # median => immune to stray spurs
    n_in = n_density * inb.sum()
    s_in = p[inb].sum() - n_in
    if s_in <= 0:
        return float("-inf")
    return float(10 * np.log10(s_in / n_in))


def obw(x, rate, frac=0.99):
    f, p = signal.welch(x, fs=rate, nperseg=min(len(x), 1 << 14), return_onesided=False)
    f = np.fft.fftshift(f)
    p = np.fft.fftshift(p)
    keep = np.abs(f) < 30e3
    f, p = f[keep], p[keep]
    p = p - np.median(p)                          # remove the noise pedestal
    p[p < 0] = 0
    c = np.cumsum(p) / max(p.sum(), 1e-30)
    lo = f[np.searchsorted(c, (1 - frac) / 2)]
    hi = f[min(np.searchsorted(c, 1 - (1 - frac) / 2), len(f) - 1)]
    return float(hi - lo)


def inst_freq(x, rate):
    """Per-sample frequency in Hz. Uses the conjugate-product form -- no unwrap needed, and at
    4 Msps a +/-1944 Hz DMR deviation is only 0.003 rad/sample so wrapping cannot occur."""
    d = x[1:] * np.conj(x[:-1])
    return np.angle(d) * rate / (2 * np.pi)


def carrier_mask(x, strict=0.5):
    """Samples where the carrier is genuinely present, from the RAW per-sample magnitude.

    Must NOT be built from a smoothed envelope. Where |x| passes near zero the phase can slew
    arbitrarily fast, so one null sample yields a colossal instantaneous-frequency spike -- measured
    max 123975 Hz on a signal whose true deviation is 1944 Hz. A 1 ms-smoothed envelope stays high
    across such a null and lets it through; the raw magnitude does not. This is the same trap
    iq2wav_gated.py documents for TDMA gaps, one level finer.
    """
    a = np.abs(x)
    return a > strict * np.percentile(a, 90)


def eye_deviation(fhz, mask, fs, symrate=DMR_SYMRATE, outer=DMR_DEV_OUTER):
    """Deviation at the SYMBOL INSTANTS -- the only place a pulse-shaped 4FSK eye is open.

    Histogramming every sample CANNOT resolve the constellation. DMR is pulse-shaped, so the
    instantaneous frequency merely passes through the four levels on its way between them; the
    all-sample histogram is a smooth continuum (measured, devdiag.py) and any "cluster finder" run
    over it reports artefacts. Sampling once per symbol at the best timing phase is what opens the
    eye.

    Timing recovery is the standard maximum-output-power metric: at correct timing the samples sit at
    the constellation extremes, at wrong timing pulse shaping pulls them toward zero, so the phase
    maximising mean(f^2) is the right one. Symbol rate is known exactly (4800 Bd), and crystal error
    over a ~1 s burst drifts under 0.1 symbol, so no tracking loop is needed.

    Returns (levels, rms_dev, eye_openness, n_symbols). eye_openness = mean level spacing divided by
    mean within-cluster sigma: >3 is a clean eye, <1.5 means the capture cannot support a deviation
    claim.
    """
    sps = fs / symrate
    best = None
    for ph in range(int(sps)):
        n = int((len(fhz) - ph - 1) / sps)
        if n < 200:
            continue
        idx = np.round(ph + np.arange(n) * sps).astype(int)
        idx = idx[idx < len(fhz)]
        sel = idx[mask[idx]]
        if sel.size < 200:
            continue
        v = fhz[sel]
        m = float(np.mean(v * v))
        if best is None or m > best[0]:
            best = (m, v)
    if best is None:
        return [], float("nan"), float("nan"), 0
    v = best[1]
    # 1-D k-means, k=4, seeded at the spec levels. DMR and dPMR are both 4-level with a 3:1
    # outer:inner ratio (DMR 1944/648, dPMR 1050/350), so one `outer` parameter covers both.
    c = np.array([-outer, -outer / 3, outer / 3, outer], dtype=np.float64)
    for _ in range(30):
        lab = np.abs(v[:, None] - c[None, :]).argmin(axis=1)
        for j in range(4):
            if (lab == j).any():
                c[j] = v[lab == j].mean()

    # AN EMPTY CLUSTER MUST NOT REPORT ITS SEED. Returning c[j] unchanged when no samples are assigned prints an
    # UNPOPULATED level as exactly +/-1944 — a perfect match to the DMR spec — and hides the real finding. Measured on a
    # transmitter: `levels -1944 -214 +191 +1944` was really a TWO-level signal at +/-200 Hz with both outer clusters
    # empty, and a WAV scaled off that phantom 1944/5425 Hz "outer level" gave a confident 0-sync decode from a pure
    # tool artefact. Empty => NaN, and say so.
    counts = np.array([int((lab == j).sum()) for j in range(4)])
    levels = np.where(counts > 0, c, np.nan)
    sig = np.array([v[lab == j].std() if counts[j] > 1 else np.nan for j in range(4)])
    live = np.sort(levels[np.isfinite(levels)])
    if live.size >= 2 and np.isfinite(np.nanmean(sig)) and np.nanmean(sig) > 0:
        openness = float(np.mean(np.diff(live))) / float(np.nanmean(sig))
    else:
        openness = float("nan")
    order = np.argsort(np.where(np.isfinite(levels), levels, np.inf))
    return ([float(levels[i]) for i in order], float(np.sqrt(np.mean(v * v))),
            openness, int(v.size), [int(counts[i]) for i in order])


# ---------------------------------------------------------------- processing

def to_intermediate(x, rate, offset_hz, bw):
    """Shift to exact DC, decimate to INTERMEDIATE, then narrow-filter to the channel."""
    n = np.arange(len(x), dtype=np.float64)
    x = x * np.exp(-2j * np.pi * offset_hz * n / rate)
    dec = int(round(rate / INTERMEDIATE))
    if dec > 1:
        x = signal.resample_poly(x, 1, dec)
    fs = rate / max(dec, 1)
    taps = signal.firwin(401, bw, fs=fs)
    # fftconvolve 'same' on a symmetric FIR: linear phase, constant group delay, already centred --
    # and unlike filtfilt it is unambiguously correct on complex input.
    return signal.fftconvolve(x, taps.astype(x.dtype), mode="same"), fs


def rescale_deviation(x, fs, k):
    """Re-modulate the same symbols at K x the deviation.

    The amplitude envelope is carried across UNMODIFIED. At K=1 this makes the whole function an
    exact identity (up to one sample and a constant phase), which is what makes the K != 1 results
    trustworthy -- see the transparency check in the module docstring.

    DO NOT SMOOTH THE ENVELOPE HERE. Low-passing |x| over 1 ms (to strip noise AM) fills in the ~30 ms TDMA carrier-off
    gaps, so the replay emits amplitude where the original had none, while the phase in those gaps is still pure noise:
    K=1.0 then measures RMS deviation 2118 Hz against the source's 1267 Hz and OBW 11246 Hz against 8041 Hz — a 1.67x
    error in what should be an identity — because carrier_mask() admits 2472 symbols instead of 1789, the extra ones gap
    noise. At 42 dB in-band SNR there is no noise AM worth removing, and DMR's gating IS real amplitude information.
    """
    fhz = inst_freq(x, fs)
    ph = np.cumsum(fhz * k) * (2 * np.pi / fs)
    return np.abs(x[1:]) * np.exp(1j * ph)


def ramp(y, fs, ms=1.0):
    n = max(1, int(fs * ms / 1000.0))
    if 2 * n >= len(y):
        return y
    r = 0.5 * (1 - np.cos(np.pi * np.arange(n) / n))
    y = y.copy()
    y[:n] *= r
    y[-n:] *= r[::-1]
    return y


def write_int8(path, y, amp, gap_samples):
    peak = max(np.abs(y.real).max(), np.abs(y.imag).max())
    y = y * (amp / max(peak, 1e-12))
    out = np.zeros(2 * (len(y) + gap_samples), dtype=np.int8)
    i = np.round(y.real).astype(np.int16).clip(-127, 127)
    q = np.round(y.imag).astype(np.int16).clip(-127, 127)
    out[0:2 * len(y):2] = i.astype(np.int8)
    out[1:2 * len(y):2] = q.astype(np.int8)
    out.tofile(path)
    return len(y), gap_samples


# ---------------------------------------------------------------- reporting

def rms_spec(outer):
    """RMS of the four equiprobable levels, e.g. DMR sqrt((1944^2 + 648^2)/2) = 1449 Hz."""
    return ((outer ** 2 + (outer / 3) ** 2) / 2) ** 0.5


def describe(x, rate, bw, label, symrate=DMR_SYMRATE, outer=DMR_DEV_OUTER, obw_spec=8700):
    off = centre_offset(x, rate)
    snr = inband_snr(x, rate, bw)
    xs, fs = to_intermediate(x, rate, off, bw)
    fhz = inst_freq(xs, fs)
    mask = carrier_mask(xs)[: len(fhz)]
    resid = float(np.mean(fhz[mask])) if mask.any() else float("nan")
    lv, rms, openness, nsym, cnts = eye_deviation(fhz, mask, fs, symrate, outer)
    ob = obw(xs, fs)
    print(f"  {label}")
    print(f"     centre offset {off:+7.0f} Hz  residual {resid:+5.0f} Hz"
          f"  in-band SNR(+/-{bw/1000:.1f}k) {snr:5.1f} dB")
    print(f"     OBW99 {ob:5.0f} Hz (spec ~{obw_spec})     RMS dev {rms:5.0f} Hz"
          f" (spec {rms_spec(outer):.0f})")
    if lv:
        s = " ".join(("  EMPTY" if not np.isfinite(c) else f"{c:+6.0f}") for c in lv)
        verdict = ("clean eye" if openness >= 3 else
                   "usable" if openness >= 1.5 else
                   "EYE CLOSED — no deviation claim supportable")
        nlive = sum(1 for c in lv if np.isfinite(c))
        if nlive < 4:
            verdict = f"ONLY {nlive} LEVELS POPULATED — not 4-level 4FSK"
        print(f"     eye @{symrate:.0f}Bd  levels {s} Hz  openness {openness:4.1f}"
              f"  n={nsym}  [{verdict}]")
        print(f"                   count {' '.join(f'{c:6d}' for c in cnts)}")
        print(f"                   spec  {-outer:+6.0f} {-outer/3:+6.0f}"
              f" {outer/3:+6.0f} {outer:+6.0f} Hz")
    else:
        print("     eye: NOT RESOLVED")
    return dict(offset=off, snr=snr, rms=rms, obw=ob, levels=lv, openness=openness)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("capture")
    ap.add_argument("-o", "--out")
    ap.add_argument("--rate", type=float, default=4e6)
    ap.add_argument("--list", action="store_true")
    ap.add_argument("--seg", type=int)
    ap.add_argument("--start", type=float)
    ap.add_argument("--dur", type=float)
    ap.add_argument("--guard", type=float, default=0.15)
    ap.add_argument("--bw", type=float, default=7000.0)
    ap.add_argument("--devscale", type=float, default=1.0)
    ap.add_argument("--faithful", action="store_true")
    ap.add_argument("--gap", type=float, default=2.0)
    ap.add_argument("--tx-rate", type=float, default=2e6)
    ap.add_argument("--amp", type=int, default=100)
    ap.add_argument("--freq", type=float, default=440e6, help="for the printed TX command only")
    ap.add_argument("--sym", type=float, default=DMR_SYMRATE,
                    help="symbol rate for the eye measurement (DMR 4800, dPMR 2400)")
    ap.add_argument("--outer", type=float, default=DMR_DEV_OUTER,
                    help="spec outer deviation (DMR 1944, dPMR 1050); inner is assumed outer/3")
    ap.add_argument("--obw-spec", type=float, default=8700,
                    help="spec OBW for the report only (DMR ~8700, dPMR ~4500)")
    ap.add_argument("--in-offset", type=float, default=0.0,
                    help="where the signal sits IN THE CAPTURE (Hz). Every recipe capture parks it at +250000 "
                         "(the HackRF's LO/DC leakage off-channel); 0 = a capture centred on the signal.")
    ap.add_argument("--if-offset", type=float, default=250e3,
                    help="put the signal this far above baseband DC and tune the LO down by the same "
                         "amount, so HackRF LO/DC leakage falls outside the receive channel. 0 to "
                         "disable (leakage then raises the receiver's floor ~14 dB — measured).")
    a = ap.parse_args()

    dur_total = iq_bytes(a.capture) / 2 / a.rate
    print(f"capture {a.capture}  {dur_total:.1f}s @ {a.rate:g} sps")

    if a.list or (a.seg is None and a.start is None):
        env = envelope(a.capture, a.rate, in_offset=a.in_offset, bw=a.bw)
        if a.in_offset:   # thresholds in dB: a key-down 5 dB under the loudest one would sit ON a linear 50 % line
            env = 20 * np.log10(env + 1e-6)
        segs = find_bursts(env, 0.01)
        print(f"  {len(segs)} key-down(s) detected\n")
        for i, (s, e) in enumerate(segs):
            s2, e2 = s + a.guard, e - a.guard
            if e2 - s2 < 0.2:
                print(f"  seg {i}: {s:.2f}-{e:.2f}s  too short after guard trim")
                continue
            x = load_window(a.capture, a.rate, s2, e2 - s2, a.in_offset)
            describe(x, a.rate, a.bw, f"seg {i}: {s:.2f}-{e:.2f}s  ({e2-s2:.2f}s usable)",
                     a.sym, a.outer, a.obw_spec)
            print()
        if a.list:
            return

    if a.seg is not None:
        env = envelope(a.capture, a.rate, in_offset=a.in_offset, bw=a.bw)
        if a.in_offset:   # thresholds in dB: a key-down 5 dB under the loudest one would sit ON a linear 50 % line
            env = 20 * np.log10(env + 1e-6)
        segs = find_bursts(env, 0.01)
        if a.seg >= len(segs):
            sys.exit(f"seg {a.seg} out of range (found {len(segs)})")
        s, e = segs[a.seg]
        t0, dur = s + a.guard, (e - a.guard) - (s + a.guard)
    else:
        t0, dur = a.start, a.dur

    if not a.out:
        sys.exit("need -o OUT")

    print(f"\nsource window {t0:.3f}s +{dur:.3f}s")
    x = load_window(a.capture, a.rate, t0, dur, a.in_offset)
    m = describe(x, a.rate, a.bw, "AS CAPTURED:", a.sym, a.outer, a.obw_spec)

    xs, fs = to_intermediate(x, a.rate, m["offset"], a.bw)
    if a.faithful:
        mode = "faithful (no demod/remod)"
    else:
        xs = rescale_deviation(xs, fs, a.devscale)
        mode = f"demod/remod, devscale K={a.devscale:g}"

    up = a.tx_rate / fs
    if abs(up - round(up)) > 1e-9:
        sys.exit(f"tx-rate {a.tx_rate:g} is not an integer multiple of {fs:g}")
    y = signal.resample_poly(xs, int(round(up)), 1)
    y = ramp(y, a.tx_rate)

    # IF OFFSET — WITHOUT THIS THE "SILENT" GAP IS NOT SILENT.
    # A HackRF transmitting exact zeros still radiates its local oscillator, because the quadrature modulator has a DC
    # offset. MEASURED at 439 MHz into a receiver: armed idle floor 0x23, rising to 0x33 (+14 dB) while streaming an
    # all-zeros file with the TX amp on, and 0x2b (+7 dB) with `-a 0`. The dPMR squelch releases below floor+margin/2 =
    # 0x2e, so LO leakage alone holds the receiver above its own release threshold: the gap never presents a carrier
    # edge, the edge-triggered arming can never re-arm, and the replay looks like a receiver fault.
    # Putting the signal at a baseband offset and tuning the LO down by the same amount moves the
    # leakage OUT of the 12.5 kHz receive channel while the wanted signal lands exactly on frequency.
    if a.if_offset:
        if abs(a.if_offset) > 0.4 * a.tx_rate:
            sys.exit(f"--if-offset {a.if_offset:g} too large for tx-rate {a.tx_rate:g}")
        n = np.arange(len(y), dtype=np.float64)
        y = y * np.exp(2j * np.pi * a.if_offset * n / a.tx_rate)

    gap = int(a.gap * a.tx_rate)
    nb, ng = write_int8(a.out, y, a.amp, gap)

    print(f"\n  mode: {mode}")
    print("  GENERATED:")
    rb = load_window(a.out, a.tx_rate, 0, nb / a.tx_rate)
    if a.if_offset:            # de-rotate before measuring, or the report looks at empty spectrum
        n = np.arange(len(rb), dtype=np.float64)
        rb = rb * np.exp(-2j * np.pi * a.if_offset * n / a.tx_rate)
    describe(rb, a.tx_rate, a.bw, "     (read back)", a.sym, a.outer, a.obw_spec)
    total = (nb + ng) / a.tx_rate
    print(f"\n  wrote {a.out}  {os.path.getsize(a.out)/1e6:.1f} MB"
          f"  burst {nb/a.tx_rate:.2f}s + gap {ng/a.tx_rate:.2f}s = {total:.2f}s per loop")
    lo_hz = a.freq - a.if_offset
    print("\n  TRANSMIT (loops forever, Ctrl-C to stop):")
    print(f"    hackrf_transfer -t {a.out} -f {lo_hz:.0f} -s {a.tx_rate:.0f}"
          f" -a 1 -x 20 -R -b 1750000")
    if a.if_offset:
        print(f"    ^ LO tuned {a.if_offset/1e3:+.0f} kHz LOW on purpose: the signal sits at"
              f" +{a.if_offset/1e3:.0f} kHz in the file, so it lands on {a.freq/1e6:.5f} MHz")
        print(f"      while the HackRF's DC/LO leakage stays at {lo_hz/1e6:.5f} MHz, outside the"
              " receiver's 12.5 kHz channel.")
    print("    ^ raise/lower -x (TX VGA, 0-47 dB) to set the level at the receiver")


def selftest():
    """the in-channel envelope of an off-centre capture must not see the HackRF DC spike or the out-of-channel bands. A
    synthetic 4 MS/s capture: noise + a DC spike, a tone burst at +250 kHz (seconds 1-2 of 3). The idle floor with the
    spike must match the floor without it (<1 dB), and the burst must stand >20 dB above that floor. A plain `x[::dec]`
    decimation fails the first (the spike lands on 0 Hz)."""
    import tempfile
    rate, n = 4e6, int(3 * 4e6)
    rng = np.random.default_rng(1)
    t = np.arange(n) / rate
    noise = (rng.normal(0, 2, n) + 1j * rng.normal(0, 2, n))
    burst = np.where((t >= 1.0) & (t < 2.0), 20 * np.exp(2j * np.pi * 250e3 * t), 0)
    def write(x):
        f = tempfile.NamedTemporaryFile(suffix=".iq", delete=False)
        iq = np.empty(2 * n, dtype=np.int8)
        iq[0::2] = np.clip(np.round(x.real), -127, 127); iq[1::2] = np.clip(np.round(x.imag), -127, 127)
        f.write(iq.tobytes()); f.close(); return f.name
    a, b = write(noise + burst), write(noise + burst + 40)        # b: + a 40-count DC spike (HackRF LO leak)
    try:
        ea, eb = envelope(a, rate, 0.01, 250e3), envelope(b, rate, 0.01, 250e3)
    finally:
        os.remove(a); os.remove(b)
    fa, fb = np.median(ea[20:90]), np.median(eb[20:90])          # idle floor (skip the filter's start-up)
    on = np.median(ea[110:190])
    d_spike = 20 * np.log10(fb / fa); d_burst = 20 * np.log10(on / fa)
    ok = abs(d_spike) < 1.0 and d_burst > 20.0
    # a rate whose 10 ms block is not whole decimation groups (3.2 MS/s: 32000 % 12) is REFUSED, not drifted
    try:
        envelope(os.devnull, 3.2e6, 0.01, 250e3); refused = False
    except ValueError:
        refused = True
    ok = ok and refused
    print("iqreplay selftest: floor with DC spike %+.2f dB (want |x|<1), burst %+.1f dB over floor (want >20), 3.2 MS/s "
          "refused=%s -> %s" % (d_spike, d_burst, refused, "PASS" if ok else "FAIL"))
    return 0 if ok else 1


if __name__ == "__main__":
    if "--selftest" in sys.argv:
        sys.exit(selftest())
    main()

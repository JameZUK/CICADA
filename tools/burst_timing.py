#!/usr/bin/env python3
"""burst_timing — WHEN is a transmitter on air, and WHERE in its burst does a retune land? (HackRF IQ)

Reads a hackrf_transfer capture (int8 I/Q interleaved) and measures, in 0.1 ms steps, the power at two
frequencies: the HOME channel (`--ifo`, the carrier's offset from the LO) and an EXCURSION channel
(`--ifo + --off`). From the home trace it reports the on-air burst structure (length, period, duty); for
every excursion it reports WHERE in the burst cycle it landed (ms after the burst's rising edge).

WHY: a burst-hopping transmitter must retune only while it is NOT on air. The firmware cannot see that — the SCT decides
when a relayed frame airs — and inference from RX decode results is not reliable. This reads the air directly,
independently of either radio.

CHANNEL MODE: `--channels STEP_HZ --nch N` instead reports, for every on-air burst, WHICH of N channels (ifo + i*STEP)
it was on — separately for its first and second half, so a retune inside a burst shows as two different channels. That
sequence is what the TX's own trace is aligned against, independently of the RX.
VALIDATED ON AIR against a KNOWN sequence: 8 x 25 kHz at 440 MHz, a transmitter at link level, the receiver's own
per-channel decodes (`hop quality`, txtransport hackrf=1 fh=1) as the truth — fixed channel 339/339 bursts ch0; slow FH
(8 s dwells) 3 channel runs per 20 s call, full dwells EXACT (133=133, 266=266), edges within 3 bursts, per-channel
overlap 0.99 / 0.99, 0 split bursts. NOT validated: per-burst (60 ms) hopping against a per-burst truth (the receiver
gives none).

DE-HOP MODE: `--channels STEP_HZ --nch N --dehop OUT.iq` writes the capture with every 0.1 ms step mixed from its own
channel down to the home one (phase-continuous; a split burst followed through both halves), in hackrf_transfer's int8
format — so `gr_demod.py OUT.iq --if-offset IFO` -> dsd-fme decodes a hopping over burst by burst, as a fixed-channel
capture.

Usage: burst_timing.py IQ [--rate 4e6] [--ifo 250000] [--off 1000000] [--step-ms 0.1] [--thr-db 25]
       burst_timing.py IQ --channels 25000 --nch 8 [--rate 4e6] [--ifo 250000] [--dehop OUT.iq]
  (25 dB over the 10th-percentile floor: single-bin noise power is exponential, so 15 dB false-triggers
   a few % of steps — the selftest's noise-only case caught exactly that)
Selftest (synthetic bursts + excursions, proves both detectors, that a no-burst file reports none, and that the de-hop
recovers each burst's message — the split one's both halves — and refuses the un-de-hopped, first-half-only and
phase-discontinuous versions):
       burst_timing.py --selftest
"""
import argparse, sys
import numpy as np


def bin_power(x, f, rate):
    """mean |DFT|^2 of each row of x (rows = one step) at frequency f — a single-bin DFT per step"""
    n = x.shape[1]
    w = np.exp(-2j * np.pi * f * np.arange(n) / rate)
    return np.abs((x * w).mean(axis=1)) ** 2


def traces(iq, rate, ifo, off, step_ms):
    n = int(rate * step_ms / 1000.0)
    steps = len(iq) // n
    x = iq[: steps * n].reshape(steps, n)
    home = 10 * np.log10(bin_power(x, ifo, rate) + 1e-12)
    exc = 10 * np.log10(bin_power(x, ifo + off, rate) + 1e-12)
    return home, exc


def edges(on):
    d = np.diff(on.astype(np.int8))
    return np.where(d == 1)[0] + 1, np.where(d == -1)[0] + 1


def analyse(home, exc, step_ms, thr_db, min_burst_ms=5.0):
    out = {}
    hf, ef = np.percentile(home, 10), np.percentile(exc, 10)
    hon = home > hf + thr_db
    eon = exc > ef + thr_db
    up, dn = edges(hon)
    # bursts: rising edges that stay on >= min_burst_ms (an excursion punches a short HOLE in the home
    # trace mid-burst; a hole is not a burst boundary, so merge gaps shorter than 1 ms first)
    bursts = []
    for u in up:
        d = dn[dn > u]
        if len(d) and (d[0] - u) * step_ms >= 0:
            bursts.append((u, d[0]))
    merged = []
    for b in bursts:
        if merged and (b[0] - merged[-1][1]) * step_ms < 4.0:
            merged[-1] = (merged[-1][0], b[1])
        else:
            merged.append(b)
    merged = [b for b in merged if (b[1] - b[0]) * step_ms >= min_burst_ms]
    out["bursts"] = len(merged)
    if len(merged) >= 2:
        lens = np.array([(b[1] - b[0]) * step_ms for b in merged])
        per = np.diff([b[0] for b in merged]) * step_ms
        out["burst_ms"] = float(np.median(lens))
        out["period_ms"] = float(np.median(per))
        out["duty"] = float(hon.mean())
    # excursion EVENTS: merge gaps < 0.5 ms and require >= 0.3 ms on, so one retune is one event
    ru, rd = edges(eon)
    ev = []
    for u in ru:
        d = rd[rd > u]
        e1 = d[0] if len(d) else len(eon)
        if ev and (u - ev[-1][1]) * step_ms < 0.5:
            ev[-1] = (ev[-1][0], e1)
        else:
            ev.append((u, e1))
    eu = [a for a, b in ev if (b - a) * step_ms >= 0.3]
    out["excursions"] = len(eu)
    starts = np.array([b[0] for b in merged])
    phases, inside = [], 0
    for e in eu:
        k = np.searchsorted(starts, e, side="right") - 1
        if k < 0:
            continue
        phases.append((e - starts[k]) * step_ms)
        if merged[k][0] <= e < merged[k][1]:
            inside += 1
    out["exc_phases"] = phases
    out["exc_inside_burst"] = inside
    return out


def channel_bursts(iq, rate, ifo, step_hz, nch, step_ms=0.1, thr_db=25.0, min_burst_ms=5.0):
    """[(start_ms, len_ms, ch_first_half, ch_second_half)] — the channel = argmax of the channels' power"""
    n = int(rate * step_ms / 1000.0)
    steps = len(iq) // n
    x = iq[: steps * n].reshape(steps, n)
    P = np.vstack([bin_power(x, ifo + i * step_hz, rate) for i in range(nch)])   # nch x steps
    tot = 10 * np.log10(P.max(axis=0) + 1e-12)
    on = tot > np.percentile(tot, 10) + thr_db
    up, dn = edges(np.concatenate(([False], on, [False])))   # padded: a burst already on at sample 0 still counts
    up, dn = up - 1, dn - 1
    raw = []
    for u in up:
        d = dn[dn > u]
        raw.append((u, d[0] if len(d) else steps))
    merged = []
    for b in raw:                                    # a retune punches a sub-ms hole: not a burst boundary
        if merged and (b[0] - merged[-1][1]) * step_ms < 1.0:
            merged[-1] = (merged[-1][0], b[1])
        else:
            merged.append(b)
    out = []
    for a, b in merged:
        if (b - a) * step_ms < min_burst_ms:
            continue
        m = (a + b) // 2
        c1 = int(np.argmax(P[:, a:m].sum(axis=1)))
        c2 = int(np.argmax(P[:, m:b].sum(axis=1)))
        out.append((a * step_ms, (b - a) * step_ms, c1, c2))
    return out


def step_channels(iq, rate, ifo, step_hz, nch, step_ms=0.1, thr_db=25.0):
    """-> (n samples per step, per-step channel held through the gaps): the strongest of the N channels in every ON-AIR step
    (the threshold channel_bursts uses), the last on-air step's channel in between bursts (0 before the first one)"""
    n = int(rate * step_ms / 1000.0)
    steps = len(iq) // n
    x = iq[: steps * n].reshape(steps, n)
    P = np.vstack([bin_power(x, ifo + i * step_hz, rate) for i in range(nch)])
    tot = 10 * np.log10(P.max(axis=0) + 1e-12)
    on = tot > np.percentile(tot, 10) + thr_db
    last = np.maximum.accumulate(np.where(on, np.arange(steps), -1))
    ch = np.argmax(P, axis=0)
    return n, np.where(last >= 0, ch[np.maximum(last, 0)], 0)


def dehop(iq, rate, ifo, step_hz, nch, step_ms=0.1, thr_db=25.0, chunk=20000):
    """THE CAPTURE AS A FIXED-CHANNEL RECEIVER WOULD HAVE HEARD IT IF IT HAD FOLLOWED EVERY BURST: each
    0.1 ms step is mixed from ITS OWN channel (step_channels) down to the home channel (ifo), phase-continuous, so the
    validated gr_demod -> dsd-fme chain decodes a hopping over burst by burst — which slot holds the voice, the PI header and
    the TERMINATOR, on whichever channels it aired. A burst a retune split is followed through BOTH halves (a hopping receiver
    hears only one of them; this says what was in it). -> complex64, len = whole steps."""
    n, ch = step_channels(iq, rate, ifo, step_hz, nch, step_ms, thr_db)
    f = ch.astype(np.float64) * step_hz                          # the shift of each step
    ph0 = -2 * np.pi * np.concatenate(([0.0], np.cumsum(f[:-1]))) * n / rate   # phase at each step's first sample
    tt = np.arange(n) / rate
    out = np.empty(len(ch) * n, dtype=np.complex64)
    for a in range(0, len(ch), chunk):
        b = min(a + chunk, len(ch))
        x = iq[a * n: b * n].reshape(b - a, n)
        out[a * n: b * n] = (x * np.exp(1j * (ph0[a:b, None] - 2 * np.pi * f[a:b, None] * tt[None, :]))).astype(np.complex64).reshape(-1)
    return out


def write_iq8(path, y):
    """the hackrf_transfer format (int8 I/Q interleaved) — what gr_demod.py reads"""
    v = np.empty(2 * len(y), dtype=np.int8)
    v[0::2] = np.clip(np.round(y.real), -128, 127)
    v[1::2] = np.clip(np.round(y.imag), -128, 127)
    v.tofile(path)


def inst_freq_avg(y, rate, ifo, L):
    """frequency (Hz) relative to the home channel, estimated over every L consecutive per-sample phase steps (the mean of
    y[i+1]*conj(y[i]) after mixing the home channel to 0 Hz: unambiguous to +/- rate/2, noise falling with L)"""
    z = y * np.exp(-2j * np.pi * ifo * np.arange(len(y)) / rate).astype(np.complex64)
    d = z[1:] * np.conj(z[:-1])
    a = np.convolve(d, np.ones(L) / L, mode="valid")
    return np.angle(a) * rate / (2 * np.pi)


def report_channels(bl):
    print("bursts on air: %d" % len(bl))
    for t, ln, c1, c2 in bl:
        print("CH %.1f %.1f %d %d%s" % (t, ln, c1, c2, "" if c1 == c2 else "  <- retune inside the burst"))


def report(o):
    print("bursts on air: %d" % o["bursts"])
    if "burst_ms" in o:
        print("  burst length %.1f ms (median), period %.1f ms, home-channel duty %.0f%%"
              % (o["burst_ms"], o["period_ms"], 100 * o["duty"]))
    print("excursion energy events: %d (%d while the home burst was on air)" % (o["excursions"], o["exc_inside_burst"]))
    if o["exc_phases"]:
        p = np.array(o["exc_phases"])
        print("  landed at %.1f..%.1f ms after the burst's rising edge (median %.1f)" % (p.min(), p.max(), np.median(p)))
        h, b = np.histogram(p, bins=np.arange(0, 65, 5))
        for c, lo in zip(h, b[:-1]):
            if c:
                print("    %2d-%2d ms: %d" % (lo, lo + 5, c))


def selftest():
    rate, ifo, off, step = 4e6, 250000.0, 1000000.0, 0.1
    t = np.arange(int(rate * 1.2)) / rate
    rng = np.random.default_rng(1)
    noise = (rng.normal(size=t.size) + 1j * rng.normal(size=t.size)) * 0.01
    # bursts: 27.5 ms on every 60 ms at home; inside each, a 2 ms excursion to +off starting 10 ms in
    on = ((t * 1000) % 60.0) < 27.5
    ex = on & (((t * 1000) % 60.0) >= 10.0) & (((t * 1000) % 60.0) < 12.0)
    sig = np.where(ex, np.exp(2j * np.pi * (ifo + off) * t), np.where(on, np.exp(2j * np.pi * ifo * t), 0))
    o = analyse(*traces(sig + noise, rate, ifo, off, step), step, 25.0)
    ok = (o["bursts"] >= 18 and abs(o.get("burst_ms", 0) - 27.5) < 1.5 and abs(o.get("period_ms", 0) - 60) < 1
          and o["excursions"] >= 18 and abs(np.median(o["exc_phases"]) - 10.0) < 1.0 and o["exc_inside_burst"] >= 18)
    # the bad input: no carrier at all — must report no bursts and no excursions
    z = analyse(*traces(noise, rate, ifo, off, step), step, 25.0)
    ok2 = z["bursts"] == 0 and z["excursions"] == 0
    # channel mode: 18 bursts on a known 8-channel sequence at 25 kHz steps; burst 9 retunes HALFWAY through
    seq = [3, 0, 7, 7, 2, 5, 1, 6, 4, 0, 2, 3, 5, 6, 1, 7, 4, 2]
    f = np.zeros(t.size)
    k = ((t * 1000) // 60.0).astype(int)
    ph = (t * 1000) % 60.0
    for i, c in enumerate(seq):
        f[k == i] = ifo + c * 25000.0
    f[(k == 9) & (ph >= 13.75)] = ifo + 6 * 25000.0
    on2 = (ph < 27.5) & (k < len(seq))
    sig2 = np.where(on2, np.exp(2j * np.pi * np.cumsum(f) / rate), 0)
    bl = channel_bursts(sig2 + noise, rate, ifo, 25000.0, 8)
    want = [(c, c) for c in seq]; want[9] = (seq[9], 6)
    got = [(c1, c2) for _, _, c1, c2 in bl]
    ok3 = got == want
    ok4 = channel_bursts(noise, rate, ifo, 25000.0, 8) == []
    print("selftest: channel mode %d/%d bursts right (retune inside burst 9 seen: %s) | noise-only bursts=%d"
          % (sum(1 for a, b in zip(got, want) if a == b), len(want), got[9:10] == want[9:10] if len(got) > 9 else False,
             len(channel_bursts(noise, rate, ifo, 25000.0, 8))))
    ok2 = ok2 and ok3 and ok4
    # de-hop: the same hopping sequence, each burst FM-modulated by a known +/-1 kHz square wave (a 4FSK-like message,
    # 4.8 symbols/ms), then de-hopped: inside every burst — BOTH halves of burst 9 — the instantaneous frequency at the home
    # channel must equal the message, within 150 Hz, on >= 95 % of samples. The bad inputs: the capture NOT de-hopped, and a
    # de-hop that follows each burst's FIRST half only (the split burst's second half then sits 125 kHz away) — both must fail.
    msg = np.where(((t * 4800).astype(int) % 2) == 0, 1000.0, -1000.0)
    fd = np.where(on2, f + msg, ifo)
    sig3 = np.where(on2, np.exp(2j * np.pi * np.cumsum(fd) / rate), 0) * 60 + noise * 6
    L = 100   # the frequency estimate averages L per-sample phase steps (one sample's step is ~1 kHz of noise here)
    def dh_ok(y, mask):
        """fraction of in-burst samples (a whole window inside one message symbol) whose estimated frequency at the home
        channel is the message within 150 Hz"""
        fe = inst_freq_avg(y, rate, ifo, L)
        c = np.arange(len(fe)) + L // 2 + 1                               # the sample each window is centred on
        sym = (t * 4800).astype(int)
        m = mask[c] & (sym[c - L // 2] == sym[np.minimum(c + L // 2, len(t) - 1)]) & (((t * 1000) % 60.0)[c] > 0.5)
        return float((np.abs(fe - msg[c])[m] < 150).mean()) if m.any() else 0.0
    def dh_jumps(y, mask):
        """in-burst samples (0.5 ms clear of each burst edge) whose ONE-sample phase step exceeds 0.5 rad: a de-hop that is
        not phase-continuous across its 0.1 ms steps jumps at every step boundary — invisible to the averaged estimate above
        (one bad step in L), fatal to the FM discriminator dsd-fme is fed"""
        d = np.abs(np.angle(y[1:] * np.conj(y[:-1]) * np.exp(-2j * np.pi * ifo / rate)))
        p = ((t * 1000) % 60.0)[1:len(y)]
        return int((d > 0.5)[mask[1:len(y)] & (p > 0.5) & (p < 27.0)].sum())
    y = dehop(sig3.astype(np.complex64), rate, ifo, 25000.0, 8)
    split2 = on2 & (k == 9) & (ph >= 13.75)
    good_all, good_split = dh_ok(y, on2), dh_ok(y, split2)
    bad_raw = dh_ok(sig3[: len(y)].astype(np.complex64), on2)
    n_, chs = step_channels(sig3.astype(np.complex64), rate, ifo, 25000.0, 8)
    first = chs.copy()                                    # the mutant: hold each burst's first-half channel through the split
    s9 = int(9 * 60.0 / step) + 5
    first[int((9 * 60.0 + 13.75) / step):int((9 * 60.0 + 27.5) / step) + 2] = chs[s9]
    fm = first.astype(np.float64) * 25000.0
    ph0 = -2 * np.pi * np.concatenate(([0.0], np.cumsum(fm[:-1]))) * n_ / rate
    tt = np.arange(n_) / rate
    xm = sig3[: len(first) * n_].reshape(len(first), n_)
    ym = (xm * np.exp(1j * (ph0[:, None] - 2 * np.pi * fm[:, None] * tt[None, :]))).reshape(-1)
    bad_first = dh_ok(ym, split2)
    jumps = dh_jumps(y, on2)
    ok5 = good_all >= 0.95 and good_split >= 0.95 and bad_raw < 0.5 and bad_first < 0.5 and jumps == 0
    print("selftest: dehop in-burst message right %.1f %% (split burst's 2nd half %.1f %%) | NOT de-hopped %.1f %% | "
          "first-half-only de-hop on the split %.1f %% | phase jumps in bursts %d  -> %s"
          % (100 * good_all, 100 * good_split, 100 * bad_raw, 100 * bad_first, jumps, "ok" if ok5 else "FAIL"))
    ok2 = ok2 and ok5
    print("selftest: bursts=%d len=%.1f period=%.1f excursions=%d phase=%.1f inside=%d | noise-only bursts=%d exc=%d"
          % (o["bursts"], o.get("burst_ms", 0), o.get("period_ms", 0), o["excursions"],
             float(np.median(o["exc_phases"])) if o["exc_phases"] else -1, o["exc_inside_burst"], z["bursts"], z["excursions"]))
    print("selftest: %s" % ("PASS" if ok and ok2 else "FAIL"))
    return 0 if ok and ok2 else 1


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("iq", nargs="?")
    ap.add_argument("--rate", type=float, default=4e6)
    ap.add_argument("--ifo", type=float, default=250000.0)
    ap.add_argument("--off", type=float, default=1000000.0)
    ap.add_argument("--step-ms", type=float, default=0.1)
    ap.add_argument("--thr-db", type=float, default=25.0)
    ap.add_argument("--selftest", action="store_true")
    ap.add_argument("--channels", type=float, default=0.0, help="channel step Hz: per-burst channel mode")
    ap.add_argument("--nch", type=int, default=8)
    ap.add_argument("--dehop", metavar="OUT_IQ", help="with --channels: write the capture de-hopped to the home channel "
                    "(int8 I/Q, for gr_demod.py --if-offset IFO -> dsd-fme)")
    a = ap.parse_args()
    if a.selftest:
        return selftest()
    if not a.iq:
        ap.error("IQ file required")
    raw = np.fromfile(a.iq, dtype=np.int8).astype(np.float32)
    iq = raw[0::2] + 1j * raw[1::2]
    if a.dehop:
        if not a.channels:
            ap.error("--dehop needs --channels STEP_HZ")
        y = dehop(iq, a.rate, a.ifo, a.channels, a.nch, a.step_ms, a.thr_db)
        write_iq8(a.dehop, y)
        print("dehopped %.1f s -> %s" % (len(y) / a.rate, a.dehop))
        return 0
    if a.channels:
        report_channels(channel_bursts(iq, a.rate, a.ifo, a.channels, a.nch, a.step_ms, a.thr_db))
        return 0
    report(analyse(*traces(iq, a.rate, a.ifo, a.off, a.step_ms), a.step_ms, a.thr_db))
    return 0


if __name__ == "__main__":
    sys.exit(main())

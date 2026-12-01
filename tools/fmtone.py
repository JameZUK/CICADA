#!/usr/bin/env python3
"""fmtone.py — which audio TONE an analog FM transmission carries, over time: the TBST witness.

WHY. The repeater tone burst is stock's AT1846S tone engine modulating the FM carrier (1750 Hz by
default). The radio's own counters can only say "rf_tbst_start ran"; the question is what went on the AIR, when, and
for how long. This demodulates a HackRF capture and reports, per --block seconds: carrier present (envelope), the
dominant audio frequency in 200..3400 Hz and how far it stands above that block's audio floor (dB). A summary line
gives the span of blocks carrying the expected tone (--expect Hz, ±--tol) and of carrier-on blocks without it.

METHOD. int8 IQ at --rate, signal at +--if-offset (the hrfsens/iqpower convention: LO below the channel). Shift to DC,
low-pass + decimate to ~50 kHz, FM discriminator (angle of z[n]·conj(z[n-1])), per block: Hann FFT of the audio, peak
bin in band, tone_db = peak − median(band). Carrier = block envelope > floor + 10 dB (floor = quietest 20 %).

  fmtone.py <capture.iq> [--rate 2e6] [--if-offset 250e3] [--block 0.1] [--skip 1.0] [--expect 1750] [--tol 25]
            [--min-db 15] [--trace]
  fmtone.py <capture.iq> --sub [--rate 2e6] [--if-offset 250e3] [--skip 1.0]      (CTCSS / DCS)
  fmtone.py --selftest
Prints `FMTONE {json}`; with --trace one `TONE t carrier hz db dev` line per block. dev_rms_hz_med/_p90 = the
voice-band (300..3000 Hz) deviation over carrier blocks: a carrier with NO audio on it reads only discriminator noise —
the witness for "did the transmitter put any audio on the air at all".
--sub prints `FMSUB {json}`: the CTCSS tone (Hz, to ~0.05) and/or the DCS readings ("023 lsb-first +") of the carrier —
the independent witness for the sub-audio two radios cannot judge between themselves (see analyse_sub).
"""
import json, sys
import numpy as np


def opt(name, dflt):
    return type(dflt)(sys.argv[sys.argv.index(name) + 1]) if name in sys.argv else dflt


def analyse(iq, rate, ifo, block, skip, expect, tol, min_db, trace=False):
    z = iq[int(skip * rate):]
    n = np.arange(z.size)
    z = z * np.exp(-2j * np.pi * ifo * n / rate)
    dec = max(1, int(rate // 50000))
    k = np.ones(dec) / dec                                   # boxcar low-pass, then decimate (≈ 50 kHz)
    z = np.convolve(z, k, mode="same")[::dec]
    fs = rate / dec
    env = np.abs(z)
    aud = np.angle(z[1:] * np.conj(z[:-1])) * fs / (2 * np.pi)   # instantaneous frequency, Hz
    nb = int(block * fs)
    blocks = []
    for i in range(0, aud.size - nb, nb):
        a = aud[i:i + nb]; e = float(np.mean(env[i:i + nb]))
        spec = np.abs(np.fft.rfft((a - a.mean()) * np.hanning(a.size)))
        f = np.fft.rfftfreq(a.size, 1 / fs)
        band = (f >= 200) & (f <= 3400)
        sb, fb = spec[band], f[band]
        j = int(np.argmax(sb))
        db = 20 * np.log10(sb[j] / (np.median(sb) + 1e-12))
        # the VOICE-BAND DEVIATION: the block's instantaneous frequency band-passed to 300..3000 Hz (an
        # FFT mask — rectangular, so Parseval holds and the RMS is in Hz of deviation), DC (= the carrier's offset) and the
        # sub-audio CTCSS/STE band removed. A carrier that carries NO audio reads only the discriminator noise; a mic over or
        # a tone reads its deviation. This is the instrument that tells a silent TRANSMITTER from a deaf receiver.
        A = np.fft.rfft(a - a.mean())
        A[~((f >= 300) & (f <= 3000))] = 0
        dev = float(np.std(np.fft.irfft(A, a.size)))
        blocks.append((i / fs + skip, e, float(fb[j]), float(db), dev))
    if not blocks:
        return {"blocks": 0}
    es = np.array([b[1] for b in blocks])
    floor = float(np.percentile(es, 20)) + 1e-12
    out, tone_t, other_t, devs = [], [], [], []
    for t, e, hz, db, dv in blocks:
        car = 20 * np.log10(e / floor) > 10
        if car:
            devs.append(dv)
        is_tone = car and abs(hz - expect) <= tol and db >= min_db
        if trace:
            print("TONE %.2f %d %.0f %.1f %.0f" % (t, int(car), hz, db, dv))
        if is_tone:
            tone_t.append(t)
        elif car:
            other_t.append(t)
    return {"blocks": len(blocks), "block_s": block, "carrier_blocks": len(tone_t) + len(other_t),
            "tone_blocks": len(tone_t), "tone_first_s": tone_t[0] if tone_t else None,
            "tone_last_s": tone_t[-1] if tone_t else None, "expect_hz": expect,
            "tone_hz_med": float(np.median([b[2] for b in blocks if b[0] in tone_t])) if tone_t else None,
            "dev_rms_hz_med": float(np.median(devs)) if devs else None,          # voice-band deviation, carrier blocks
            "dev_rms_hz_p90": float(np.percentile(devs, 90)) if devs else None}


# ── SUB-AUDIO: which CTCSS tone or DCS code an FM carrier carries — an INDEPENDENT witness ──
# Two radios sharing one encoder and one decoder (subaudio.h) pass a radio-to-radio test whatever the encoder does: it
# cannot tell a CTCSS tone off by 0.5 % or a DCS word sent in the wrong bit order (stock writes the Golay word
# BIT-REVERSED relative to the AT1846S guide's example). This reads the AIR: the FM discriminator's sub-audio (< 300 Hz)
# gives
#   CTCSS  the tone frequency to ~0.05 Hz (a long, zero-padded FFT of the carrier span, 50..300 Hz);
#   DCS    the 134.4 bit/s NRZ stream, sliced at the best of 16 bit phases, then EVERY 23-bit window tried in BOTH time orders
#          and BOTH polarities against the standard Golay(23,12) generator 0xC75 plus the 0b100 marker (data = 0x800 | code).
#          The decoder shares NOTHING with subaudio.h (no parity rows; divisibility only), so it is a second path (R-P3).
# "lsb-first" = the first bit on the air is bit 0 of the word (the code's LSB) — the conventional DCS order.
DCS_BAUD = 134.4
GOLAY_G = 0xC75
SUB_MIN_DEV = 50.0     # Hz of tone deviation to call a CTCSS tone present (bare carrier ~3 Hz; a radio sends hundreds)


def _pmod(a, g=GOLAY_G):
    gl = g.bit_length()
    while a.bit_length() >= gl:
        a ^= g << (a.bit_length() - gl)
    return a


def _dcs_ok(w):
    """A standard DCS word: a Golay(23,12) codeword whose data field is 0b100 + the 9-bit code."""
    return (w & 0xE00) == 0x800 and _pmod(w) == 0


def _bits_to_word(bits, lsb_first):
    w = 0
    for i, b in enumerate(bits):
        if lsb_first:
            w |= (int(b) & 1) << i
        else:
            w = (w << 1) | (int(b) & 1)
    return w


def _audio(iq, rate, ifo, skip):
    z = iq[int(skip * rate):]
    n = np.arange(z.size)
    z = z * np.exp(-2j * np.pi * ifo * n / rate)
    dec = max(1, int(rate // 50000))
    z = np.convolve(z, np.ones(dec) / dec, mode="same")[::dec]
    fs = rate / dec
    env = np.abs(z)
    aud = np.angle(z[1:] * np.conj(z[:-1])) * fs / (2 * np.pi)
    return aud, env[1:], fs


def analyse_sub(iq, rate, ifo, skip=0.0):
    aud, env, fs = _audio(iq, rate, ifo, skip)
    floor = float(np.percentile(env, 5)) + 1e-12
    car = 20 * np.log10(env / floor + 1e-12) > 10
    if car.sum() < fs * 0.5:
        return {"carrier_s": float(car.sum() / fs), "ctcss_hz": None, "ctcss_dev_hz": None, "ctcss": None, "dcs": None}
    a = aud[car]
    a = a - np.mean(a)
    # low-pass to the sub-audio band (FFT mask, < 300 Hz)
    A = np.fft.rfft(a); f = np.fft.rfftfreq(a.size, 1 / fs)
    A[f > 300] = 0
    sub = np.fft.irfft(A, a.size)
    # CTCSS: zero-padded FFT of the whole carrier span, 50..300 Hz
    npad = 1 << int(np.ceil(np.log2(max(a.size, int(fs * 20)))))
    S = np.abs(np.fft.rfft(sub * np.hanning(sub.size), npad)); fp = np.fft.rfftfreq(npad, 1 / fs)
    band = (fp >= 50) & (fp <= 300)
    j = int(np.argmax(S[band])); hz = float(fp[band][j])
    dev = float(2 * S[band][j] / np.sum(np.hanning(sub.size)))     # the tone's peak deviation, Hz (a bare carrier reads ~3)
    # DCS: 134.4 bit/s NRZ — slice at the best of 16 phases (largest mean |level| at bit centres)
    spb = fs / DCS_BAUD
    nbits = int(sub.size / spb) - 1
    best = None
    for ph in range(16):
        off = ph * spb / 16
        centres = (off + spb * (np.arange(nbits) + 0.5)).astype(int)
        centres = centres[centres < sub.size]
        lv = sub[centres]
        score = float(np.mean(np.abs(lv)))
        if best is None or score > best[0]:
            best = (score, lv)
    lv = best[1]
    bits = (lv > 0).astype(int)
    hits = {}
    for start in range(0, max(0, bits.size - 23)):
        win = bits[start:start + 23]
        for pol in (1, 0):                           # pol 1 = positive deviation is a 1
            wb = win if pol else 1 - win
            for lsb in (True, False):
                w = _bits_to_word(wb, lsb)
                if _dcs_ok(w):
                    k = (w & 0x1FF, "lsb-first" if lsb else "msb-first", "+" if pol else "-")
                    hits[k] = hits.get(k, 0) + 1
    # ⓘ A DCS word is NOT one reading: the Golay code holds the all-ones word and is cyclic, so the complement of a code's
    # word, rotated, can carry the 100 marker for ANOTHER code (the well-known D023N = D047I pairs) — the same waveform. So
    # every reading that repeats as often as the best one is reported; a reading must repeat >= 3 times to count at all.
    dcs = None
    top = max(hits.values()) if hits else 0
    if top >= 3:
        dcs = {"readings": sorted("%03o %s %s" % k for k, n in hits.items() if n == top), "windows": top,
               "bits": int(bits.size)}
    return {"carrier_s": float(car.sum() / fs), "ctcss_hz": hz, "ctcss_dev_hz": dev,
            "ctcss": hz if dev >= SUB_MIN_DEV else None, "dcs": dcs}


def _golay_word(code):
    """Independent of subaudio.h: the 11 parity bits found by search, so that (p << 12 | 0x800 | code) divides by 0xC75."""
    d = 0x800 | (code & 0x1FF)
    for p in range(2048):
        if _pmod((p << 12) | d) == 0:
            return (p << 12) | d
    raise ValueError("no codeword")


def synth_sub(rate, ifo, kind, val, secs=3.0, dev=600.0, lsb_first=True, invert=False, seed=2):
    rng = np.random.default_rng(seed)
    t = np.arange(int(rate * secs)) / rate
    if kind == "ctcss":
        mod = np.sin(2 * np.pi * val * t)
    elif kind == "dcs":
        w = _golay_word(val)
        bits = [(w >> i) & 1 for i in range(23)] if lsb_first else [(w >> (22 - i)) & 1 for i in range(23)]
        if invert:
            bits = [1 - b for b in bits]
        idx = (t * DCS_BAUD).astype(int) % 23
        mod = np.where(np.array(bits)[idx] == 1, 1.0, -1.0)
    elif kind == "dcs1":              # ONE word inside random 134.4 bit/s data: a single window is not a code being sent
        w = _golay_word(val)
        seq = rng.integers(0, 2, int(secs * DCS_BAUD) + 2)
        seq[100:123] = [(w >> i) & 1 for i in range(23)]
        mod = np.where(seq[(t * DCS_BAUD).astype(int)] == 1, 1.0, -1.0)
    else:
        mod = 0 * t
    ph = 2 * np.pi * np.cumsum(ifo + dev * mod) / rate
    car = ((t >= 0.5) & (t < secs - 0.3)).astype(float)
    return car * 60 * np.exp(1j * ph) + rng.normal(0, 3, t.size) + 1j * rng.normal(0, 3, t.size)


def selftest_sub():
    rate, ifo, ok = 1e6, 250e3, True     # 1 MS/s keeps the build's selftest quick; the method is rate-independent
    good = _golay_word(0o023) == 0x763813     # the AT1846S programming guide's own D023 example — an EXTERNAL anchor
    print("  Golay word for D023 = the guide's 0x763813        -> 0x%06x            %s" % (_golay_word(0o023), "ok" if good else "WRONG")); ok &= good
    for hz in (100.0, 103.5, 67.0):
        r = analyse_sub(synth_sub(rate, ifo, "ctcss", hz), rate, ifo)
        good = r["ctcss"] is not None and abs(r["ctcss"] - hz) < 0.1 and r["dcs"] is None
        print("  CTCSS %5.1f Hz                                   -> %s Hz, %.0f Hz dev, dcs=%s   %s" % (
            hz, "%.2f" % r["ctcss"] if r["ctcss"] else None, r["ctcss_dev_hz"] or -1, r["dcs"], "ok" if good else "WRONG")); ok &= good
    r = analyse_sub(synth_sub(rate, ifo, "ctcss", 100.0), rate, ifo)
    good = abs(r["ctcss"] - 100.2) > 0.1           # stock DETECTS on a skewed list (100.2 for 100.0) but SENDS the nominal
    print("  100.0 is told from stock's 100.2 detect value    -> %.2f Hz                   %s" % (r["ctcss"], "ok" if good else "WRONG")); ok &= good
    def readings(code, lsb, inv):
        d = analyse_sub(synth_sub(rate, ifo, "dcs", code, lsb_first=lsb, invert=inv), rate, ifo)["dcs"]
        return set(d["readings"]) if d else set()
    n23, i23, m23 = readings(0o023, True, False), readings(0o023, True, True), readings(0o023, False, False)
    n754 = readings(0o754, True, False)
    for label, got, want, wrong in (
            ("D023 normal, LSB first", n23, "023 lsb-first +", "023 lsb-first -"),
            ("D023 inverted, LSB first", i23, "023 lsb-first -", "023 lsb-first +"),
            ("D754 normal, LSB first", n754, "754 lsb-first +", "754 lsb-first -"),
            ("D023 sent MSB first (the wrong order)", m23, "023 msb-first +", "023 lsb-first +")):
        good = want in got and wrong not in got and not any(("msb" in g) != ("msb" in want) for g in got)
        print("  %-38s -> %-40s %s" % (label, ", ".join(sorted(got)) or "nothing", "ok" if good else "WRONG")); ok &= good
    good = n23 != i23
    print("  normal and inverted D023 read differently        -> %s                        %s" % (n23 != i23, "ok" if good else "WRONG")); ok &= good
    r = analyse_sub(synth_sub(rate, ifo, "dcs1", 0o023), rate, ifo)
    good = r["dcs"] is None
    print("  one D023 word in random data is NOT a decode     -> dcs=%s                        %s" % (r["dcs"], "ok" if good else "WRONG")); ok &= good
    r = analyse_sub(synth_sub(rate, ifo, "none", 0), rate, ifo)
    good = r["dcs"] is None and r["ctcss"] is None
    print("  bare carrier: no DCS, no tone (%.0f Hz dev)          -> dcs=%s ctcss=%s          %s" % (
        r["ctcss_dev_hz"] or -1, r["dcs"], r["ctcss"], "ok" if good else "WRONG")); ok &= good
    return ok


def load(path):
    raw = np.fromfile(path, dtype=np.int8).astype(np.float32)
    return raw[0::2] + 1j * raw[1::2]


def synth(rate, ifo, tone_hz, tone_span, car_span, dev=3000.0, secs=6.0, seed=1, voice_rms=0.0):
    rng = np.random.default_rng(seed)
    t = np.arange(int(rate * secs)) / rate
    mod = np.where((t >= tone_span[0]) & (t < tone_span[1]), np.sin(2 * np.pi * tone_hz * t), 0.0) if tone_hz else 0 * t
    if voice_rms:                       # a mic stand-in: noise band-limited to 300..3000 Hz, `voice_rms` Hz of
                                        # deviation
        V = np.fft.rfft(rng.normal(0, 1, t.size)); fv = np.fft.rfftfreq(t.size, 1 / rate)
        V[~((fv >= 300) & (fv <= 3000))] = 0
        v = np.fft.irfft(V, t.size); mod = mod + v * (voice_rms / dev) / np.std(v)
    ph = 2 * np.pi * np.cumsum(ifo + dev * mod) / rate
    car = ((t >= car_span[0]) & (t < car_span[1])).astype(float)
    z = car * 60 * np.exp(1j * ph) + rng.normal(0, 3, t.size) + 1j * rng.normal(0, 3, t.size)
    return z


def selftest():
    rate, ifo, ok = 2e6, 250e3, True
    def run(z, expect=1750):
        return analyse(z, rate, ifo, 0.1, 0.0, expect, 25, 15)
    r = run(synth(rate, ifo, 1750, (2.0, 3.5), (1.0, 5.0)))
    good = r["tone_blocks"] >= 12 and 1.9 <= r["tone_first_s"] <= 2.2 and 3.2 <= r["tone_last_s"] <= 3.5 \
        and r["carrier_blocks"] > r["tone_blocks"]
    print("  1750 Hz for 1.5 s inside a 4 s carrier -> found %d blocks %.1f..%.1f s     %s" % (
        r["tone_blocks"], r["tone_first_s"] or -1, r["tone_last_s"] or -1, "ok" if good else "WRONG")); ok &= good
    r = run(synth(rate, ifo, 0, (0, 0), (1.0, 5.0)))
    good = r["tone_blocks"] == 0 and r["carrier_blocks"] > 30
    print("  bare carrier (no tone)                -> %d tone blocks                   %s" % (r["tone_blocks"], "ok" if good else "WRONG")); ok &= good
    r = run(synth(rate, ifo, 1000, (2.0, 3.5), (1.0, 5.0)))
    good = r["tone_blocks"] == 0
    print("  a 1000 Hz tone is NOT the 1750 Hz one -> %d tone blocks                   %s" % (r["tone_blocks"], "ok" if good else "WRONG")); ok &= good
    r = run(synth(rate, ifo, 1750, (2.0, 3.5), (9, 9)))
    good = r["tone_blocks"] == 0
    print("  no carrier at all                     -> %d tone blocks                   %s" % (r["tone_blocks"], "ok" if good else "WRONG")); ok &= good
    # the deviation meter: it must READ a known deviation and must NOT read one on a bare carrier (the control)
    r = run(synth(rate, ifo, 0, (0, 0), (1.0, 5.0)))
    bare = r["dev_rms_hz_med"]
    good = bare is not None and bare < 150
    print("  bare carrier: voice-band deviation    -> %.0f Hz rms (want < 150)          %s" % (bare or -1, "ok" if good else "WRONG")); ok &= good
    r = run(synth(rate, ifo, 1000, (1.0, 5.0), (1.0, 5.0), dev=1500.0))
    got = r["dev_rms_hz_med"] or 0
    good = abs(got - 1500 / np.sqrt(2)) < 0.1 * 1500 / np.sqrt(2)
    print("  1000 Hz tone at 1500 Hz peak          -> %.0f Hz rms (want ~%.0f)          %s" % (got, 1500 / np.sqrt(2), "ok" if good else "WRONG")); ok &= good
    r = run(synth(rate, ifo, 0, (0, 0), (1.0, 5.0), voice_rms=500.0))
    got = r["dev_rms_hz_med"] or 0
    good = 400 < got < 600
    print("  voice-band noise at 500 Hz rms        -> %.0f Hz rms (want 400..600)       %s" % (got, "ok" if good else "WRONG")); ok &= good
    r = run(synth(rate, ifo, 60, (1.0, 5.0), (1.0, 5.0), dev=500.0))    # a sub-audio (CTCSS/STE) tone is NOT voice audio
    got = r["dev_rms_hz_med"] or 0
    good = got < 150
    print("  60 Hz sub-audio tone, 500 Hz peak     -> %.0f Hz rms (want < 150)          %s" % (got, "ok" if good else "WRONG")); ok &= good
    ok &= selftest_sub()
    print("fmtone selftest: %s" % ("PASS" if ok else "FAILED"))
    return 0 if ok else 1


if __name__ == "__main__":
    if "--selftest" in sys.argv:
        sys.exit(selftest())
    if "--sub" in sys.argv:
        r = analyse_sub(load(sys.argv[1]), opt("--rate", 2e6), opt("--if-offset", 250e3), opt("--skip", 1.0))
        print("FMSUB " + json.dumps(r))
        sys.exit(0)
    r = analyse(load(sys.argv[1]), opt("--rate", 2e6), opt("--if-offset", 250e3), opt("--block", 0.1), opt("--skip", 1.0),
                opt("--expect", 1750.0), opt("--tol", 25.0), opt("--min-db", 15.0), "--trace" in sys.argv)
    print("FMTONE " + json.dumps(r))

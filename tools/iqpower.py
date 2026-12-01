#!/usr/bin/env python3
"""iqpower.py — in-band channel power of a HackRF capture, over TIME: a relative TX power meter and on-air witness.

A continuous, independent in-band power meter: the HackRF samples the whole key, so power vs time shows exactly when the
carrier is on, and gives a relative TX power meter (for a power-level calibration, say). Because it sees the whole key
it also exposes timing faults in other instruments (a spectrum-analyser driver measuring after the key, for one).

METHOD. int8 IQ at --rate, LO tuned --if-offset BELOW the channel (the HackRF's DC/LO spike stays out of band, as
iqreplay/replay_rx). Per --block seconds: FFT, sum the power in the bins within ±--bw of +if-offset -> dBFS.
Floor = median of the quietest 20 % of blocks. "On" = blocks > floor + 10 dB — unless the carrier was on for MORE than
~80 % of the capture: then the "quietest 20 %" are carrier blocks, the floor rises to the carrier and on-time collapses
to ~0. So every block also measures a REFERENCE band of the same width ±--ref-off (100 kHz) from the channel; when the
quiet-block floor sits more than 6 dB above that reference, the reference is the floor (floor_src="offband" in the
JSON). Reports the on-time, the median on-power (dBFS, and dB over floor), the clip percentage (int8 at ±127/−128), and
the per-block trace.

  iqpower.py <capture.iq> [--rate 2e6] [--if-offset 250e3] [--bw 6250] [--block 0.1] [--skip 1.0] [--trace]
  --skip: seconds dropped at the start (the HackRF's start-up transient); times are then from capture start + skip.
Prints one `IQPOWER {...}` JSON line (and the trace with --trace).
"""
import json, sys
import numpy as np


def opt(name, dflt):
    return type(dflt)(sys.argv[sys.argv.index(name) + 1]) if name in sys.argv else dflt


def selftest():
    """Synthetic: noise + a 3 s tone at +250 kHz must read on_s≈3 and >=20 dB over floor; noise alone must read
    NO on-time; a tone OUT of band (+300 kHz) must read none — so the meter can fail, and fails for the right reason."""
    import os, tempfile
    rate, ok = 2e6, True
    rng = np.random.default_rng(1)
    def mk(tone_hz, amp, t_on=(1.5, 4.5)):
        t = np.arange(int(rate * 6)) / rate
        z = (rng.normal(0, 3, t.size) + 1j * rng.normal(0, 3, t.size))
        if amp:
            g = (t >= t_on[0]) & (t < t_on[1])
            z = z + g * amp * np.exp(2j * np.pi * tone_hz * t)
        iq = np.empty(2 * t.size, dtype=np.int8)
        iq[0::2] = np.clip(np.round(z.real), -127, 127); iq[1::2] = np.clip(np.round(z.imag), -127, 127)
        fd, path = tempfile.mkstemp(suffix=".iq"); os.close(fd); iq.tofile(path); return path
    import subprocess
    # the high-duty case: on for 4.9 of the 5.0 s measured (98 %) — the quiet-block floor alone reads ~0 s here
    for name, tone, amp, want, t_on, lo, hi in (("tone in band", 250e3, 60, "on", (1.5, 4.5), 2.7, 3.3),
                                                ("noise only", 0, 0, "off", None, 0, 0),
                                                ("tone out of band", 300e3, 60, "off", None, 0, 0),
                                                ("tone at 98 % duty", 250e3, 60, "on", (1.1, 6.0), 4.6, 5.0)):
        path = mk(tone, amp, t_on or (1.5, 4.5))
        out = subprocess.run([sys.executable, __file__, path], capture_output=True, text=True).stdout
        os.remove(path)
        r = json.loads(out.split("IQPOWER ", 1)[1])
        got = "on" if (r["on_s"] or 0) > 0.5 else "off"
        good = got == want and (want == "off" or (lo <= r["on_s"] <= hi and r["on_over_floor_db"] >= 20))
        print("  %-18s -> on_s=%s over_floor=%s  %s" % (name, r["on_s"], r["on_over_floor_db"], "ok" if good else "WRONG"))
        ok &= good
    print("SELFTEST " + ("PASSED" if ok else "FAILED"))
    return 0 if ok else 1


def main():
    if "--selftest" in sys.argv:
        return selftest()
    if len(sys.argv) < 2 or sys.argv[1].startswith("--"):
        print(__doc__); return 2
    path = sys.argv[1]
    rate, ifo = opt("--rate", 2e6), opt("--if-offset", 250e3)
    bw, blk = opt("--bw", 6250.0), opt("--block", 0.1)
    # health check: every txcarrier capture opens with ~0.7 s at -5 dBFS BEFORE the key is fired — hackrf_transfer's
    # start-up transient, not RF. Counted as carrier it reads on_s 10.2 for an 8.5 s key, first_on_s 0.
    skip = opt("--skip", 1.0)
    # memory-mapped and converted one block at a time: a 120 s pairing capture at 4 Msps is 960 MB of int8, and a
    # whole-file complex64 copy needs ~4 GB — more than the lab host has free.
    raw = np.memmap(path, dtype=np.int8, mode="r")[2 * int(rate * skip):]
    if raw.size < 4:
        print("IQPOWER " + json.dumps({"error": "empty capture"})); return 1
    n = int(rate * blk)
    nb = (raw.size // 2) // n
    if nb < 3:
        print("IQPOWER " + json.dumps({"error": "capture shorter than 3 blocks"})); return 1
    f = np.fft.fftfreq(n, 1.0 / rate)
    sel = np.abs(f - ifo) <= bw
    roff = opt("--ref-off", 100e3)                      # the off-channel reference band (same width, both sides)
    rsel_a, rsel_b = np.abs(f - (ifo + roff)) <= bw, np.abs(f - (ifo - roff)) <= bw
    win = np.hanning(n).astype(np.float32)
    norm = float(np.sum(win ** 2)) * n
    p = []; pref = []; nclip = 0
    for i in range(nb):
        r = np.asarray(raw[2 * i * n:2 * (i + 1) * n])
        nclip += int(np.count_nonzero((r == 127) | (r == -128)))
        xb = (r[0::2].astype(np.float32) + 1j * r[1::2].astype(np.float32)) / 128.0
        X = np.fft.fft(xb * win)
        p.append(10.0 * np.log10(np.sum(np.abs(X[sel]) ** 2) / norm + 1e-20))
        pref.append(10.0 * np.log10(0.5 * (np.sum(np.abs(X[rsel_a]) ** 2) + np.sum(np.abs(X[rsel_b]) ** 2)) / norm + 1e-20))
    clip = nclip * 100.0 / max(1, 2 * n * nb)
    p = np.array(p)
    floor = float(np.median(np.sort(p)[:max(1, nb // 5)]))
    ref = float(np.median(pref))
    floor_src = "quiet-blocks"
    if floor > ref + 6.0:                               # the quiet blocks are carrier: use the off-channel floor
        floor, floor_src = ref, "offband"
    on = p > floor + 10.0
    res = {"blocks": int(nb), "block_s": blk, "skip_s": skip, "floor_dbfs": round(floor, 1), "floor_src": floor_src,
           "ref_dbfs": round(ref, 1), "clip_pct": round(clip, 4),
           "on_s": round(float(np.sum(on)) * blk, 2),
           "on_dbfs": round(float(np.median(p[on])), 1) if np.any(on) else None,
           "on_over_floor_db": round(float(np.median(p[on]) - floor), 1) if np.any(on) else None,
           "first_on_s": round(float(np.argmax(on)) * blk, 2) if np.any(on) else None,
           "last_on_s": round(float(nb - 1 - np.argmax(on[::-1])) * blk, 2) if np.any(on) else None}
    print("IQPOWER " + json.dumps(res))
    if "--trace" in sys.argv:
        print("TRACE " + " ".join("%.0f" % v for v in p))
    return 0


if __name__ == "__main__":
    sys.exit(main())

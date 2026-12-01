#!/usr/bin/env python3
"""ota_segment.py — split an IQ capture into INDIVIDUAL key-downs, then demod + decode each one.

WHY THIS EXISTS
---------------
Hand-keyed TX timing can never be made to line up with a capture window, and it must not have to. Hand-cutting a window
with `dd` and hoping it contains exactly one transmission gives wrong answers:
  * a window that catches only 0.5 s of a key's power ramp        -> 0 decodes, read as "not DMR"
  * a window spanning 5 separate keys and 4 gaps spliced together -> 0 decodes, read as "not DMR"
  * captures at wildly wrong gain (41 % / 62 % ADC clipping, then 13 dB under-level)
In every case a SETUP defect produces a null that looks like a finding about the radio. This tool
removes the guesswork: it finds every key-down automatically, trims the ramps, decodes each one
separately, and reports capture health so an unusable capture announces itself.

USAGE
  ota_segment.py <capture.iq> [--rate 4e6] [--res 0.01] [--min-seg 0.4] [--guard 0.15]
                 [--bridge 0.25] [--mode -fs] [--bw 6500] [--no-decode] [--keep] [--out-dir DIR]

  --rate      sample rate of the capture (default 4e6), 8-bit interleaved I,Q (hackrf_transfer -r)
  --res       envelope resolution in seconds (default 0.01 = 10 ms)
  --min-seg   ignore bursts shorter than this (default 0.4 s)
  --guard     seconds trimmed off EACH end of a segment to drop the PA ramp (default 0.15)
  --bridge    sliding-max window (s) that bridges TDMA gating (default 0.25; MUST exceed one
              DMR TDMA period of 60 ms or a gated key-down is not seen as a key-down at all)
  --mode      dsd-fme framing: -fs DMR (default), -fm dPMR, -fa auto, -f1 P25, -fi NXDN
  --no-decode segment + report levels only (fast; no iq2wav/dsd-fme)

OUTPUT: one row per key-down — start/end/duration, level, clipping, demod contrast, and the
decode result (colour code, talkgroup, call count, FEC errors). Plus an explicit capture-health
verdict, because "0 decodes" from a clipped or under-level capture says nothing about the signal.
"""
import os, re, subprocess, sys

def sh(cmd):
    return subprocess.run(cmd, shell=True, capture_output=True, text=True).stdout

def envelope(path, rate, res):
    """RMS + clipping fraction per res-second block. Streams; never loads the whole capture."""
    import numpy as np
    blk = int(rate * res) * 2                      # 2 bytes per complex sample (I,Q int8)
    out, t = [], 0.0
    with open(path, "rb") as f:
        while True:
            b = f.read(blk)
            if len(b) < blk: break
            a = np.frombuffer(b, dtype=np.int8).astype(np.float32)
            out.append((t, float((a*a).mean()**0.5), float((abs(a) >= 126).mean()*100)))
            t += res
    return out

def segments(env, res, min_seg, bridge=0.25, on_frac=0.50, off_frac=0.30):
    """Contiguous key-downs via a HYSTERETIC threshold (on>off) applied to a BRIDGED envelope.

    The bridge is not optional for TDMA. DMR gates the carrier off every ~30 ms, so the raw
    envelope of a single 8 s key-down looks like `..+###..+###..+###..` — it returns to the noise
    floor ~130 times. Thresholding that directly finds ZERO key-downs (measured: a capture with 7
    obvious transmissions yielded no segments at all). Taking a sliding MAX over a window longer
    than one TDMA period (60 ms) collapses the gating into a continuous burst envelope, which is
    what "a key-down" actually means. Analog/CW carriers are unaffected — a sliding max over an
    already-continuous signal is the same signal."""
    import numpy as np
    v = np.array([e[1] for e in env])
    if len(v) == 0: return [], 0.0, 0.0, v
    w = max(1, int(round(bridge/res)))
    if w > 1:                                    # sliding max, edge-padded
        pad = np.pad(v, (w//2, w//2), mode="edge")
        vb = np.array([pad[i:i+w].max() for i in range(len(v))])
    else:
        vb = v
    floor = float(np.percentile(v, 5)); peak = float(np.percentile(v, 99))
    span = peak - floor
    on_th, off_th = floor + span*on_frac, floor + span*off_frac
    segs, start = [], None
    for i, x in enumerate(vb):
        if start is None and x > on_th:   start = i
        elif start is not None and x < off_th:
            if (i-start)*res >= min_seg: segs.append((start*res, i*res))
            start = None
    if start is not None and (len(vb)-start)*res >= min_seg:
        segs.append((start*res, len(vb)*res))
    return segs, floor, peak, vb

def decode_seg(iq_path, rate, mode, bw, tools):
    wav = iq_path[:-3] + ".wav"
    dem = sh(f'cd {tools} && python3 iq2wav_gated.py {iq_path} {wav} {rate:g} auto {bw} 2>&1')
    m = re.search(r'contrast ([\d.]+) dB', dem)
    contrast = float(m.group(1)) if m else None
    m = re.search(r'carrier-on (\d+)%', dem)
    on_pct = int(m.group(1)) if m else None
    raw = sh(f'dsd-fme {mode} -i {wav} -o /dev/null 2>&1')
    raw = re.sub(r'\x1b\[[0-9;]*m', '', raw)
    calls = len(re.findall(r'Group Call|Private Call', raw))
    syncs = len(re.findall(r'Sync:', raw))
    ferr  = len(re.findall(r'FEC ERR|CRC ERR', raw))
    ccs = {}
    for cc in re.findall(r'Color Code=(\w+)', raw): ccs[cc] = ccs.get(cc, 0) + 1
    tgt = re.findall(r'TGT=(\d+)\s+SRC=(\d+)', raw)
    return dict(contrast=contrast, on_pct=on_pct, calls=calls, syncs=syncs,
                ferr=ferr, ccs=ccs, tgt=tgt[0] if tgt else None, wav=wav)

def main(argv):
    a = argv[1:]
    if not a or a[0] in ("-h", "--help"): print(__doc__); return 2
    cap = a[0]
    def opt(n, d):
        return a[a.index(n)+1] if n in a else d
    rate   = float(opt("--rate", "4e6"));  res  = float(opt("--res", "0.01"))
    minseg = float(opt("--min-seg", "0.4")); guard = float(opt("--guard", "0.15"))
    mode   = opt("--mode", "-fs");         bw   = int(opt("--bw", "6500"))
    outdir = opt("--out-dir", os.path.dirname(os.path.abspath(cap)) or ".")
    tools  = opt("--tools", os.path.dirname(os.path.abspath(__file__)))   # where iq2wav_gated.py is: beside this file
    decode = "--no-decode" not in a

    env = envelope(cap, rate, res)
    if not env: print("EMPTY/short capture"); return 1
    bridge = float(opt("--bridge", "0.25"))
    segs, floor, peak, vb = segments(env, res, minseg, bridge)
    maxclip = max(e[2] for e in env)
    dur = len(env)*res

    print(f"capture {cap}  {dur:.1f}s @ {rate:g} sps")
    print(f"  envelope floor={floor:.1f} peak={peak:.1f}  max ADC clipping={maxclip:.2f}%")
    # ---- capture health: an unusable capture must SAY SO, never be silently decoded ----
    health = []
    if maxclip > 1.0:   health.append(f"CLIPPING {maxclip:.1f}% — REDUCE HackRF gain (lna/vga); phase is distorted")
    if peak - floor < 8: health.append(f"UNDER-LEVEL (peak-floor={peak-floor:.1f}) — RAISE gain; decodes will fail regardless of signal")
    if health:
        for h in health: print(f"  ** {h}")
        print("  ** => a 0-decode result from THIS capture says nothing about the transmitter.")
    else:
        print("  capture level OK (no clipping, adequate dynamic range)")

    if not segs:
        print("  NO key-downs found. Envelope (each char = %.0f ms: '#'>on, '+'>off, '.'=floor):" % (res*1000))
        on_th, off_th = floor + (peak-floor)*0.5, floor + (peak-floor)*0.3
        row = "".join("#" if x > on_th else ("+" if x > off_th else ".") for x in vb)
        for i in range(0, len(row), 100): print("   %6.2fs %s" % (i*res, row[i:i+100]))
        return 0

    print(f"  {len(segs)} key-down(s) detected\n")
    contrasts = []
    hdr = f"{'#':>2}  {'start':>7} {'end':>7} {'dur':>6}  {'contrast':>8} {'on%':>4}  {'syncs':>5} {'FECerr':>6} {'calls':>5}  colour-code / call"
    print(hdr); print("  " + "-"*(len(hdr)-2))
    for i, (s, e) in enumerate(segs):
        s2, e2 = s + guard, e - guard          # trim PA ramp-up/down from both ends
        if e2 - s2 < 0.2:
            print(f"{i:>2}  {s:7.2f} {e:7.2f} {e-s:6.2f}   (too short after {guard}s guard trim — skipped)")
            continue
        out = os.path.join(outdir, f"seg{i:02d}.iq")
        bs, skip, cnt = 4096, int(s2*rate*2)//4096, int((e2-s2)*rate*2)//4096
        sh(f"dd if={cap} of={out} bs={bs} skip={skip} count={cnt} 2>/dev/null")
        if not decode:
            print(f"{i:>2}  {s:7.2f} {e:7.2f} {e-s:6.2f}   -> {out}")
            continue
        r = decode_seg(out, rate, mode, bw, tools)
        if r["contrast"] is not None: contrasts.append(r["contrast"])
        ccs = " ".join(f"{k}x{v}" for k, v in sorted(r["ccs"].items(), key=lambda kv: -kv[1])) or "-"
        call = f"TGT={r['tgt'][0]} SRC={r['tgt'][1]}" if r["tgt"] else ""
        con = f"{r['contrast']:.1f}dB" if r["contrast"] is not None else "  -   "
        print(f"{i:>2}  {s:7.2f} {e:7.2f} {e-s:6.2f}  {con:>8} {str(r['on_pct'] or '-'):>4}  "
              f"{r['syncs']:>5} {r['ferr']:>6} {r['calls']:>5}  {ccs} {call}")
        if "--keep" not in a:
            for p in (out, r["wav"]):
                try: os.remove(p)
                except OSError: pass

    # ---- THE criterion that matters, and the one a peak-vs-floor check MISSES.
    # A capture can have "adequate dynamic range" by envelope and still be far too noisy to decode.
    # Measured on this bench: 30.5 dB contrast -> 25 Group Calls; 16 dB -> 0. Without this warning
    # the tool prints "capture level OK" over a capture whose 0 decodes mean nothing at all.
    if contrasts:
        contrasts.sort()
        med = contrasts[len(contrasts)//2]
        print()
        if maxclip > 1.0:
            # CLIPPING OVERRIDES CONTRAST. A hard-clipped capture can show EXCELLENT contrast
            # (measured: 87.9% clipping at 31.3 dB) because clipping raises the on/off ratio while
            # destroying the phase the demodulator needs. Reporting "good enough to trust" there
            # directly contradicts the clipping warning above and would license a false conclusion.
            print(f"  ** contrast {med:.1f} dB is MEANINGLESS at {maxclip:.1f}% clipping — clipping RAISES")
            print(f"  ** contrast while destroying phase. Lower the gain and re-capture; this run is VOID.")
        elif med < 20.0:
            print(f"  ** MARGINAL CAPTURE: median demod contrast {med:.1f} dB (want >=25 dB; 30+ decodes reliably).")
            print(f"  ** A 0-decode result here is NOT evidence about the transmitter — raise HackRF gain")
            print(f"  ** (lna/vga) or improve coupling and re-capture before drawing any conclusion.")
        else:
            print(f"  median demod contrast {med:.1f} dB — capture is good enough to trust a null result.")
    return 0

if __name__ == "__main__":
    sys.exit(main(sys.argv))

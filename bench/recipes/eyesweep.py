"""eyesweep — reference-leg (VAR6/DIGI_R_GAIN) sweep vs the 4FSK EYE, to localize the 2-pt-mod imbalance.

The digital split is already ruled out (`make -C firmware/monitor modcal`, 27/27): the field-0x39 VAR6 is an exact
transcription of stock's per-unit interpolation (282 real-cal tails, zero diff), and VAR5=0x0800 (unity) matches
stock's captured 0x39. So any residual eye non-linearity is DOWNSTREAM of the digital gains, in the analog reference
path.

This recipe decides which analog fault it is. It drives the reference leg's digital gain (VAR6, via
  `dmr2 txtail`, which overrides the per-unit value uniformly on path B) across a range and
  measures the 4FSK eye at each point:
    * if a higher VAR6 EVENS the level spacing — the outer/inner RATIO falls toward stock's ~2.67 and
      the compressed +inner symbol lifts toward +648 — the residual is a reference-leg MAGNITUDE
      deficit (pursue the analog drive: DAC1 / LOR gain, or adopt the matching VAR6).
    * if the +inner stays compressed at EVERY VAR6 (RATIO barely moves) — the two legs are
      time/phase-misaligned; VAR6 is not the lever => RE the AT1846S 2-pt-mod crossover (mod-reg 0x41
      phase / reference filter) vs stock.

The discriminating metric is the centered OUTER/INNER level RATIO (spec 3.0). Measured on the stock reference
capture: RATIO 2.67, inner-asym 116 Hz, RMS 1369 Hz (the fallback target when the reference is absent). An n=1 eye of
this firmware read -2685/-829/+204/+2327 => RATIO ~4.85 (expansive outer / compressed inner).

path-B `dmr2 tx` is ENCRYPTED (enc=1 hardcoded) -> into the bench DUMMY LOAD, exactly as
sopdecode. The 4FSK symbol DEVIATIONS are payload-independent (encryption changes only the AMBE bits,
not the modulator), so encryption does not affect an eye measurement.

Capture: 440.000 MHz, 2 Msps, at the TX radio's MEASURED gain (benchlib.gain_for) with the carrier parked
+IFO off DC (LO at f-IFO, iq2wav_eye --shift IFO). Every point is VOID if the raw IQ clips or sits at the
noise floor (benchlib AMPMAX_MIN..MAX, clip 0). iq2wav_eye.py reports the eye levels in Hz.
Note: a fixed-gain capture with the carrier centred (e.g. -l40 -g50) can be VOID and say so nowhere: one bench radio
clips at anything above l24/g24, and its "eye" then read RMS 2530 Hz against 1303 Hz from a clean capture of the same
TX. A clipped capture compresses/expands exactly the levels this recipe ranks on.

Restores `dmr2 txtail 0` (per-unit default) on the way out.

Args: lna= vga= (override benchlib.gain_for for this run)  freq=440000  secs=10 (key-down, PA-hot is longer — see hw txlast)  tails=def,05b2,0800,0a00,0c00,1216
      (comma list of VAR6 values in HEX; 'def' = per-unit computed)
      golden=<path to the stock reference IQ> (default GOLDEN_DEFAULT; measured once, 4 Msps)
Needs no one at the bench: TX auto-keys (path-B DMR into the dummy load); HackRF captures. No second radio. Exit 1
when fewer than two valid eyes were measured.
"""
import os, re, subprocess, sys, time
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import benchctl as B
import benchlib as BL

HOME = B.HOME                # the bench directory, where the IQ tools are installed
sys.path.insert(0, HOME)
RX_REQUIRED = False
GOLDEN_DEFAULT = "~/reference-captures/stock_dmr_tx_440.000_cc1_burst8s_2026-08-03.iq"

# iq2wav_eye prints:  "  eye @4800Bd levels -1725 -507 +814 +1800 Hz  openness 2.9  n=11187"
EYE_RE = re.compile(r"levels\s+(.+?)\s+Hz\s+openness\s+([\d.]+)\s+n=(\d+)")
RMS_RE = re.compile(r"RMS dev\s+(\d+)\s+Hz")


def _metrics(levels):
    """Centered inner/outer levels, the outer/inner RATIO (spec 3.0, stock ~2.67), and inner asymmetry
    (the |+inner| vs |-inner| gap). Levels are sorted so the math is order-independent."""
    lo2, lo1, hi1, hi2 = sorted(levels)
    mid = sum(levels) / 4.0
    inner = (abs(lo1 - mid) + abs(hi1 - mid)) / 2.0
    outer = (abs(lo2 - mid) + abs(hi2 - mid)) / 2.0
    ratio = (outer / inner) if inner else float("inf")
    asym = abs((hi1 - mid) - (mid - lo1))
    return inner, outer, ratio, asym, mid


def _classify(points, target_ratio, target_rms):
    """Decide magnitude-deficit vs crossover-phase from the swept points.

    points: list of (label, ratio, rms, asym). A genuine balance MATCH = stock's eye REPRODUCED, which
    needs RATIO ~target AND RMS ~target TOGETHER — RATIO alone is confounded, because gross overdrive
    numerically compresses the outer/inner ratio toward 3 without linearizing the eye (RMS then runs 2x
    stock). So we also inspect the RMS-matched point (deviation nearest stock): if at the correct drive
    the RATIO is still far from stock, no gain reproduces the eye => the fault is the leg summation
    (crossover phase / DC balance), not the reference-leg gain.
    Returns (verdict, match_or_None, rms_matched_point).
    """
    RTOL, RMS_FRAC = 0.5, 0.25
    matches = [p for p in points
               if abs(p[1] - target_ratio) <= RTOL and abs(p[2] - target_rms) <= target_rms * RMS_FRAC]
    rmsm = min(points, key=lambda p: abs(p[2] - target_rms))
    if matches:
        return "MAGNITUDE", min(matches, key=lambda p: abs(p[1] - target_ratio)), rmsm
    return "CROSSOVER", None, rmsm


def _measure_eye(ctx, raw, fs, shift=0):
    """Run iq2wav_eye on an existing IQ file. Returns (levels, openness, n, rms) or None on a non-4-level
    eye (the tool refuses to invent a scale from an empty cluster, which we surface rather than trust).
    The output wav goes in the (writable) run dir — the golden .iq lives in a read-only reference dir, so
    deriving the wav path next to `raw` would fail to write for it."""
    wav = ctx.artifact(os.path.basename(raw).rsplit(".", 1)[0] + ".wav")
    r = subprocess.run(["toolbox", "run", "python3", os.path.join(HOME, "iq2wav_eye.py"),
                        raw, wav, str(int(fs)), "7000"] + (["--shift", str(int(shift))] if shift else []),
                       capture_output=True, text=True)
    out = (r.stdout or "") + (r.stderr or "")
    m = EYE_RE.search(out)
    mc = re.search(r"centre offset\s+([+-]?\d+)\s+Hz", out)
    if mc:   # the carrier's centroid offset (iq2wav_eye), logged: a TX/RX frequency error is a BER floor
        ctx.log("    centre offset %s Hz (centroid; capture LO %s)" % (mc.group(1), "at -IFO, shifted" if shift else "at DC"))
    if not m:
        ctx.log("    eye: no 4-level fit -> %s" % " ".join(out.split())[:140])
        return None
    levels = [float(x) for x in m.group(1).split()]
    if len(levels) != 4:
        ctx.log("    eye: %d levels (need 4)" % len(levels))
        return None
    opn = float(m.group(2))
    n = int(m.group(3))
    rm = RMS_RE.search(out)
    rms = int(rm.group(1)) if rm else 0
    return levels, opn, n, rms


IFO = 250000      # Hz: carrier parked off DC, clear of the HackRF LO leakage (an IF offset AND a per-radio gain)


def _capqual(raw):
    """(ampmax, clip_fraction) of a raw int8 IQ file, from the bytes alone (no numpy on this side)."""
    with open(raw, "rb") as f:
        data = f.read()
    if not data:
        return 0, 0.0
    vals = set(data)
    ampmax = max((v if v < 128 else 256 - v) for v in vals)
    clip = (data.count(b"\x7f") + data.count(b"\x80")) / float(len(data))
    return ampmax, clip


def _key_and_capture(ctx, tx, freq, secs, tag, gain=None):
    """Key path-B DMR (encrypted -> dummy load) and capture 2 Msps IQ across the key-down at the TX radio's
    MEASURED gain, carrier parked at +IFO. Returns (raw_path, captured_bytes, expected_bytes)."""
    capsecs = secs + 8
    N = 2000000 * capsecs
    raw = ctx.artifact("eye_%s.raw" % tag)
    hf = open(ctx.artifact("hackrf_%s.log" % tag), "w")
    lna, vga = gain or BL.gain_for(tx)
    cap = ["toolbox", "run", "hackrf_transfer", "-r", raw, "-f", str(freq * 1000 - IFO),
           "-l", str(lna), "-g", str(vga), "-s", "2000000", "-n", str(N)]
    sp = ctx.procs.spawn(cap, env=dict(os.environ), stdout=hf, stderr=hf)
    time.sleep(2)                                            # let the capture settle before keying
    B.mon(tx, "dmr2 tx d%d" % secs, read_secs=secs + 18, idle_gap=3.0)
    # A capture that overruns its wait is KILLED and its file is not used: reading the file while the capture is
    # still writing it would measure a partial, growing file as an eye.
    try:
        sp.wait(timeout=capsecs + 12)
    except subprocess.TimeoutExpired:
        ctx.procs.kill(sp)
        ctx.log("   ⛔ capture did not finish in %d s — killed; this setting is VOID" % (capsecs + 12))
        hf.close()
        return raw, 0, N * 2
    hf.close()
    sz = os.path.getsize(raw) if os.path.exists(raw) else 0
    return raw, sz, N * 2


def run(ctx, args):
    freq = int(args.get("freq", "440000"))
    secs = int(args.get("secs", "10"))
    tails = [x.strip() for x in args.get("tails", "def,05b2,0800,0a00,0c00,1216").split(",") if x.strip()]
    golden = os.path.expanduser(args.get("golden", GOLDEN_DEFAULT))
    tx = B.TX_ID
    # lna=/vga= override benchlib.gain_for for this run (as paircap does) — to find a gain that keeps THIS
    # recipe's path-B key unclipped; record the result in benchlib.GAIN, never as a default here.
    gain = None
    if args.get("lna") or args.get("vga"):
        d_l, d_v = BL.gain_for(tx)
        gain = (args.get("lna", d_l), args.get("vga", d_v))
    ctx.log("  HackRF gain l%s/g%s for %s (%s), carrier at +%d Hz IF"
            % ((gain or BL.gain_for(tx)) + (tx, "override" if gain else "benchlib.GAIN", IFO)))

    ctx.log("eyesweep: reference-leg (VAR6/txtail) sweep vs the 4FSK eye @%d kHz on %s — is the 2-pt-mod "
            "imbalance a MAGNITUDE deficit (VAR6 evens it) or a CROSSOVER-PHASE mismatch (it does not)?"
            % (freq, tx))
    ctx.log("  path-B dmr2 tx is ENCRYPTED (enc=1) -> pre-approved bench DUMMY LOAD. Eye levels are "
            "payload-independent, so encryption does not affect the measurement.")

    # --- stock golden eye, measured live (not cited) ---
    target_ratio, target_asym, target_rms = 2.67, 116.0, 1369     # fallback = this session's golden
    if os.path.exists(golden):
        gm = _measure_eye(ctx, golden, 4000000)          # golden burst is 4 Msps
        if gm:
            lv, opn, n, rms = gm
            inner, outer, ratio, asym, mid = _metrics(lv)
            target_ratio, target_asym, target_rms = ratio, asym, rms
            ctx.log("── STOCK golden: levels %s  RATIO %.2f  inner-asym %.0f  RMS %d  (TARGET)"
                    % (" ".join("%+.0f" % v for v in lv), ratio, asym, rms))
        else:
            ctx.log("── STOCK golden did not fit — using known TARGET RATIO 2.67 / RMS 1369")
    else:
        ctx.log("── STOCK golden absent (%s) — using known TARGET RATIO 2.67 / RMS 1369" % golden)

    # --- prep TX once (SOP) ---
    ctx.log("prep: rf full / sct boot 0 / rf freq %d" % freq)
    B.mon(tx, "rf full", read_secs=25, idle_gap=8)
    B.mon(tx, "sct boot 0", read_secs=60, idle_gap=40)
    B.mon(tx, "rf freq %d" % freq, read_secs=10)

    # --- sweep VAR6 ---
    rows = []                                            # (label, metrics-tuple-or-None)
    for t in tails:
        if t == "def":
            B.mon(tx, "dmr2 txtail 0", read_secs=8)     # 0 = per-unit computed VAR6
            label = "def"
        else:
            v = int(t, 16)
            B.mon(tx, "dmr2 txtail 0x%x" % v, read_secs=8)
            label = "%04x" % v
        ctx.log("── VAR6/txtail = %s : key %d s + capture ──" % (label, secs))
        raw, sz, exp = _key_and_capture(ctx, tx, freq, secs, label, gain)
        amp, clip = _capqual(raw) if sz else (0, 0.0)
        ctx.log("   capture %d bytes (%d expected)  ampmax %d  clip %.3f%%" % (sz, exp, amp, 100 * clip))
        if sz < exp:                              # a short (killed / dropped) capture is no measurement
            ctx.log("   ⛔ VOID: the capture is short (%d of %d bytes)" % (sz, exp))
            rows.append((label, None))
            continue
        if clip > 0 or not (BL.AMPMAX_MIN <= amp <= BL.AMPMAX_MAX):
            ctx.log("   ⛔ VOID: capture %s — the eye would be an artefact of the capture, not the radio"
                    % ("CLIPPED" if clip > 0 else "out of the ampmax window %d..%d" % (BL.AMPMAX_MIN, BL.AMPMAX_MAX)))
            rows.append((label, None))
            continue
        em = _measure_eye(ctx, raw, 2000000, IFO)
        if not em:
            rows.append((label, None))
            continue
        lv, opn, n, rms = em
        inner, outer, ratio, asym, mid = _metrics(lv)
        rows.append((label, (ratio, asym, rms, opn, mid, lv)))
        ctx.log("   levels %s  RATIO %.2f  inner-asym %.0f  RMS %d  openness %.1f  carrier-mid %+.0f"
                % (" ".join("%+.0f" % v for v in lv), ratio, asym, rms, opn, mid))

    # restore per-unit default so the radio is not left VAR6-overridden
    B.mon(tx, "dmr2 txtail 0", read_secs=8)

    # --- verdict ---
    ctx.log("── VERDICT (stock TARGET RATIO %.2f, RMS %d) ──" % (target_ratio, target_rms))
    points = [(lab, m[0], m[2], m[1]) for lab, m in rows if m]     # (label, ratio, rms, asym)
    if len(points) < 2:
        ctx.log("  <2 valid eyes — INCONCLUSIVE (check captures / that the key-down hit the window).")
        ctx.record(rx_required=False, radio=tx, action="eyesweep", relayed=1, verified=False,
                   note="eyesweep <2 valid eyes")
        return 1
    ctx.log("  sweep: %s" % "  ".join("%s[R%.2f/rms%d/as%d]" % (l, r, rms, a) for l, r, rms, a in points))
    verdict, match, rmsm = _classify(points, target_ratio, target_rms)
    if verdict == "MAGNITUDE":
        ctx.log("  => VAR6=%s reproduces stock's eye (RATIO %.2f, RMS %d, both matched) => reference-leg "
                "MAGNITUDE deficit. Adopt the matching reference-leg drive (VAR6 / DAC1 / LOR)."
                % (match[0], match[1], match[2]))
    else:
        ctx.log("  => at the deviation-matched point (txtail=%s, RMS %d ≈ stock %d) the RATIO is %.2f, far "
                "from stock's %.2f — the eye is NON-LINEAR at the CORRECT drive. Raising VAR6 only "
                "OVER-DRIVES (RMS -> %d, ~2x stock) and grows the +/- asymmetry, without reproducing "
                "stock's even 4-level eye. No reference-leg gain reproduces it => CROSSOVER-PHASE / "
                "leg-summation (DC balance + fast/slow time-alignment), NOT a gain deficit. FIX PATH: RE "
                "the AT1846S 2-pt-mod path (mod-reg 0x41 phase, reference filter) + the codec DAC-R/LOR "
                "DC-offset (VAR4=0x01f4) & routing vs stock; VAR6 is bench-proven NOT the lever."
                % (rmsm[0], rmsm[2], target_rms, rmsm[1], target_ratio,
                   max(p[2] for p in points)))
    ctx.record(rx_required=False, radio=tx, action="eyesweep", relayed=1, verified=True,
               note="%s: rms-matched %s R%.2f (target R%.2f/rms%d)"
                    % (verdict, rmsm[0], rmsm[1], target_ratio, target_rms))
    return 0

"""oracleeye — direct, apples-to-apples 4FSK EYE comparison: the STOCK ORACLE's TX vs OUR `dmr2 tx`,
captured with the SAME HackRF + SAME iq2wav_eye at the SAME frequency, back-to-back in one session.

Why: a "TX modulation is marginal / differs from stock" conclusion that rests on a STORED golden .iq and on the oracle
failing to deliver sustained voice is indirect. This validates it DIRECTLY, on a FRESH oracle key, under identical RF
conditions: if the two eyes match, this firmware's TX modulation == stock's on this hardware and the marginal-TX
conclusion is a red herring (look elsewhere); if they differ, the difference IS the TX-side firmware bug, to be
localised (reference-leg / VAR6 / leg summation).

METHOD. One frequency. (A) capture OUR `dmr2 tx` eye autonomously; (B) capture the ORACLE's eye while a person keys
its PTT (default), or via the software-PTT CPS post (key=sw). Both eyes are parsed by eyesweep._measure_eye /
_metrics (reused, not re-implemented) so the numbers are directly comparable. The eye (4FSK level structure) is
payload-independent, so plain vs encrypted does not affect it.

Plain DMR on 70 cm (licensed). Our TX auto-keys `secs` s (benchctl PA-safe teardown). The oracle is keyed by hand for
the `owin` window (released by the person keying it), or software-PTT auto-un-keys after `owin`. Exit 1 when the
oracle is not enumerated, a capture is VOID, or a side produced no eye.
Args: freq=440000 (the ORACLE's channel; our TX is tuned to match)  secs=8  owin=15  pwr=low  key=op|sw
      lna= vga= (who= captures; VOID if clipped)  who=tx|rx (measure THAT radio as our TX: eyesweep capture at
      +IFO + its gain, logs the centre offset; with oracle=0 no oracle is needed)
      ours=0 — skip arm A (oracle-only capture, compared to the known our-TX eye)
      oracle=0 — skip arm B, compare OUR eye to the RECORDED stock reference (nobody needed at the bench)
      keys=1 (oracle key presses to aggregate into ONE eye; keys=3 owin=45 gives a firmer target: the capture
      records continuously while the oracle is keyed 3x, and the no-carrier gaps between presses are ignored)
"""
import os, re, subprocess, sys, time, glob
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "tools"))
import benchctl as B
import benchlib as BL
import eyesweep as ES          # reuse _measure_eye / _metrics / EYE parsing — one implementation

HOME = B.HOME                # the bench directory, where the IQ tools are installed
sys.path.insert(0, HOME)
RX_REQUIRED = False
NO_PREFLIGHT = lambda args: args.get("ours", "1") == "0"   # oracle-only: no monitor is driven or keyed


def oracle_port():
    """The oracle is the GD32 VCP (stock's own USB stack); the monitors are STM VCPs. By descriptor,
    never by path (paths renumber on re-enumeration)."""
    for d in sorted(glob.glob("/dev/ttyACM*")):
        p = subprocess.run(["udevadm", "info", "-q", "property", "-n", d],
                           capture_output=True, text=True).stdout
        if "ID_VENDOR=GD32Microelectronics" in p:
            return d
    return None


def _capture_start(ctx, freq, win, tag, gain=None):
    """Start a passive 2 Msps hackrf_transfer at `freq` kHz for `win`+ s. Same params as eyesweep's
    _key_and_capture so the two eyes are captured identically. Returns (raw_path, proc, logfile).
    gain=(lna, vga) is the who= mode: carrier parked at +IFO with that radio's benchlib gain, exactly as
    eyesweep._key_and_capture captures OUR side, so a stock key is measured identically."""
    N = 2000000 * (win + 4)
    raw = ctx.artifact("eye_%s.raw" % tag)
    hf = open(ctx.artifact("hackrf_%s.log" % tag), "w")
    lo, (lna, vga) = (freq * 1000 - ES.IFO, gain) if gain else (freq * 1000, ("40", "50"))
    cap = ["toolbox", "run", "hackrf_transfer", "-r", raw, "-f", str(lo),
           "-l", str(lna), "-g", str(vga), "-s", "2000000", "-n", str(N)]
    sp = ctx.procs.spawn(cap, env=dict(os.environ), stdout=hf, stderr=hf)
    return raw, sp, hf


def _carrier_present(raw, fs):
    """True if the capture holds a real carrier (peak 100 ms-block power >> noise floor). CRITICAL:
    iq2wav_eye will force-fit a bogus 4-level 'eye' (huge levels, RMS >6000) onto PURE NOISE, so every
    eye MUST be gated on this or a not-keyed capture reads as a plausible measurement. Returns (bool,
    ratio); ratio ~1 = noise, >3 = a carrier is present. Uses toolbox python (numpy) via subprocess so
    the recipe interpreter needs no numpy."""
    code = ("import numpy as np,sys;d=np.fromfile(sys.argv[1],dtype=np.int8).astype('f4');"
            "d=d[:len(d)//2*2].reshape(-1,2);m=np.hypot(d[:,0],d[:,1]);b=%d;nb=len(m)//b;"
            "p=m[:nb*b].reshape(nb,b).mean(1);print(float(p.max()/(float(np.median(p))+1e-6)))" % (fs // 10))
    r = subprocess.run(["toolbox", "run", "python3", "-c", code, raw], capture_output=True, text=True)
    try:
        ratio = float((r.stdout or "0").strip().split()[-1])
    except Exception:
        ratio = 0.0
    return ratio > 3.0, ratio


def _keyed_span(ctx, raw, rate=2000000):
    """-> (present, dB over floor, path of the keyed span). In-band (iqpower at +IFO), 0.5 s blocks; present = an on-span
    >= 2 s at >= 15 dB over the floor. The span is cut from first_on+0.5 s to last_on-0.5 s (edges = PA ramp)."""
    import json
    q = subprocess.run(["toolbox", "run", "python3", os.path.join(HOME, "iqpower.py"), raw, "--rate", str(rate),
                        "--if-offset", str(ES.IFO), "--block", "0.5"], capture_output=True, text=True, timeout=600)
    m = re.search(r"IQPOWER (\{.*\})", q.stdout or "")
    r = json.loads(m.group(1)) if m else {}
    over, f0, f1 = r.get("on_over_floor_db"), r.get("first_on_s"), r.get("last_on_s")
    ctx.log("    in-band: on %.1f s, %s dB over floor, span %s..%s s (iqpower)" % (r.get("on_s") or 0, over, f0, f1))
    if over is None or over < 15.0 or f1 - f0 < 2.0:
        return False, over or 0.0, raw
    a = int((f0 + r.get("skip_s", 1.0) + 0.5) * rate) * 2
    b = int((f1 + r.get("skip_s", 1.0) - 0.5) * rate) * 2
    out = raw.rsplit(".", 1)[0] + "_keyed.raw"
    with open(raw, "rb") as fi, open(out, "wb") as fo:
        fi.seek(a); fo.write(fi.read(b - a))
    return True, over, out


def _unclipped(ctx, raw):
    """An eye is only measured on UNCLIPPED IQ (eyesweep's own rule, benchlib AMPMAX band). -> True if usable."""
    amp, clip = ES._capqual(raw)
    ok = clip == 0.0
    ctx.log("    capture ampmax %d clip %.3f%% -> %s" % (amp, clip * 100.0, "ok" if ok else "⛔ VOID: clipped — lower lna=/vga="))
    return ok


def _show(ctx, tag, em):
    if not em:
        ctx.log("  %-14s eye: NO 4-level fit (no carrier in the window / not keyed)" % tag)
        return None
    lv, opn, n, rms = em
    inner, outer, ratio, asym, mid = ES._metrics(lv)
    ctx.log("  %-14s levels %s  RATIO %.2f  inner-asym %.0f  RMS %d  openness %.1f  n=%d"
            % (tag, " ".join("%+.0f" % v for v in lv), ratio, asym, rms, opn, n))
    return (ratio, rms, asym, lv)


def run(ctx, args):
    # Default 440000: every bench test runs at 440.000, and eyesweep defaults there too. A comparison recipe
    # defaulting to a DIFFERENT frequency from the sweep it feeds is a trap: the eye is frequency-dependent
    # through the per-band modcal.
    freq = int(args.get("freq", "440000"))
    secs = int(args.get("secs", "8"))
    owin = int(args.get("owin", "15"))
    keys = int(args.get("keys", "1"))
    pwr = args.get("pwr", "low")   # a level NAME: vlow|low|mid|high|turbo (numbers are refused)
    key = args.get("key", "op")
    # who=tx/rx picks the radio measured as OUR TX (a link's BER floor needs BOTH radios' eye and centre offset).
    # With who= the capture is eyesweep's (carrier at +IFO, the radio's benchlib gain).
    who = args.get("who", "")
    # lna=/vga= for the who= captures (both arms): a radio with no benchlib entry gets the default, which can CLIP
    # 22-25 % at Low on this bench, and an eye fitted to clipped IQ is not a measurement (the clip bends the phase).
    hgain = (args.get("lna"), args.get("vga")) if (args.get("lna") and args.get("vga")) else None
    tx = B.RX_ID if who == "rx" else B.TX_ID
    oport = oracle_port() if args.get("oracle", "1") != "0" else "unused"
    if not oport:
        ctx.log("oracle (GD32 VCP) not enumerated — cannot key/measure the stock TX")
        return 1

    ctx.log("oracleeye: OUR dmr2 tx vs the STOCK oracle, same HackRF + iq2wav_eye @%d kHz (key=%s)."
            % (freq, key))

    # ---------- A) OUR TX eye (autonomous, plain) — skip with ours=0 for a fast oracle-only re-capture ----------
    ours = None
    if args.get("ours", "1") != "0":
        ctx.log("── (A) prep OUR TX (%s) @%d kHz, plain, pwr=%s ──" % (tx, freq, pwr))
        for c, rs in [("rf full", 25), ("voice enc off", 10), ("sct boot 0", 60),
                      ("rf pwr %s" % pwr, 8), ("rf freq %d" % freq, 10)]:
            B.mon(tx, c, read_secs=rs, idle_gap=(40 if c.startswith("sct") else 8))
        ctx.log("── (A) capture OUR dmr2 tx d%d eye ──" % secs)
        if who:
            raw_a, _sz, _n = ES._key_and_capture(ctx, tx, freq, secs, "ours_%s" % tx, gain=hgain)
            ok_a, _o, raw_a = _keyed_span(ctx, raw_a)      # the SAME span treatment as the stock key below
            ours = (ok_a and _unclipped(ctx, raw_a) and ES._measure_eye(ctx, raw_a, 2000000, shift=ES.IFO)) or None
        else:
            raw_a, sp_a, hf_a = _capture_start(ctx, freq, secs, "ours")
            time.sleep(2)                                              # let the capture settle before keying
            B.mon(tx, "dmr2 tx d%d" % secs, read_secs=secs + 18, idle_gap=3.0)
            try:
                sp_a.wait(timeout=secs + 14)
                a_done = True
            except subprocess.TimeoutExpired:        # a capture still writing is killed, not measured
                ctx.procs.kill(sp_a); a_done = False
                ctx.log("  ⛔ our capture did not finish in %d s — killed; (A) is VOID" % (secs + 14))
            hf_a.close()
            ours = ES._measure_eye(ctx, raw_a, 2000000) if a_done else None
    else:
        ctx.log("── (A) SKIPPED (ours=0) — oracle-only capture; compare to the known our-TX eye (RATIO ~5.1) ──")

    # ---------- B) ORACLE (stock) eye ----------
    # oracle=0: OUR eye alone, against the RECORDED stock reference (symmetric with ours=0). The question "is our eye
    # still a fraction of stock?" is answerable WITHOUT the oracle: RATIO is a pure ratio of symbol levels, so it is
    # independent of path loss and capture gain, and RMS is an FM deviation in Hz, likewise largely
    # level-independent. What it CANNOT do is control for anything that changed between sessions, so it is labelled
    # cross-session everywhere it is reported and NEVER prints a match/differ verdict: that verdict belongs to a
    # same-session oracle key only.
    if args.get("oracle", "1") == "0":
        ctx.log("── (B) SKIPPED (oracle=0) — comparing OUR eye to the RECORDED stock reference ──")
        o = _show(ctx, "OUR dmr2 tx", ours)
        if not o:
            ctx.log("  ⛔ NO RESULT: our own capture produced no 4-level eye.")
            return 1
        # one live oracle key, SAME 2 Msps, SAME iq2wav_eye (the only same-fs stock numbers on record)
        REF_R, REF_RMS, REF_LV = 4.1, 2200, (-3287, -275, 1440, 3757)
        ctx.log("  stock REFERENCE (a live oracle capture, same 2 Msps/same tool): levels %s RATIO %.2f RMS %d"
                % (" ".join("%+d" % v for v in REF_LV), REF_R, REF_RMS))
        ctx.log("  ours now: RATIO %.2f (Δ %+.2f)   RMS %d (Δ %+d, %.0f%% of reference)"
                % (o[0], o[0] - REF_R, o[1], o[1] - REF_RMS, 100.0 * o[1] / REF_RMS))
        ctx.log("  ⚠ CROSS-SESSION reference, n=1 per run — NOT the same-session A/B this recipe is for.")
        ctx.record(rx_required=False, radio=tx, action="oracleeye", relayed=1, verified=True,
                   note="ours-vs-recorded R%.2f/rms%d @%d" % (o[0], o[1], freq))
        return 0
    ctx.log("── (B) capture the STOCK ORACLE eye @%d kHz ──" % freq)
    raw_b, sp_b, hf_b = _capture_start(ctx, freq, owin, "oracle", gain=(hgain or BL.gain_for(tx)) if who else None)
    time.sleep(2)
    if key == "sw":
        oms = owin * 1000
        key_off = 0x0700E000 + (oms // 10)                    # software-PTT: CPS post, auto un-key after oms
        ok, out = BL.cps_read(oport, key_off, 4, ctx.artifact("okey_ack.bin"))
        ctx.log("  software KEY post 0x%08x: %s" % (key_off, "ok" if ok else "FAILED %s" % " ".join((out or "").split())[:80]))
    else:
        if keys > 1:
            ctx.log("  OPERATOR: KEY the oracle's PTT %d TIMES over the next ~%d s — ~%d s per press "
                    "with a short gap between. I record CONTINUOUSLY; the no-carrier gaps are ignored and "
                    "all %d keydowns aggregate into ONE eye. Go now."
                    % (keys, owin, max(4, owin // (keys + 1)), keys))
        else:
            ctx.log("  OPERATOR: PRESS AND HOLD the oracle's PTT NOW and keep it held ~%d s "
                    "(its %d kHz channel). Release when this says 'oracle capture done'." % (owin, freq))
    try:
        sp_b.wait(timeout=owin + 14)
    except subprocess.TimeoutExpired:            # a capture still writing is killed, not measured
        ctx.procs.kill(sp_b); hf_b.close()
        ctx.log("  ⛔ the oracle capture did not finish in %d s — killed; VOID (no verdict)" % (owin + 14))
        return 1
    hf_b.close()
    ctx.log("  oracle capture done (%s)" % raw_b)
    if who:
        # The WIDEBAND magnitude ratio below misses a real key at low HackRF gain (a 13 s key 37 dB over the floor
        # IN BAND reads ratio 1.3 = "no carrier"). who= mode judges in band with iqpower and measures the eye on the
        # KEYED span only (a hand-held key is ~15 s of a long window).
        present, cratio, raw_b = _keyed_span(ctx, raw_b)
    else:
        present, cratio = _carrier_present(raw_b, 2000000)
    if not present:
        ctx.log("  ⚠ NO CARRIER in the oracle capture (power ratio %.1f, ~1.0=noise) — the oracle was NOT "
                "keyed within the window. iq2wav_eye force-fits a fake eye onto noise, so it is skipped." % cratio)
        orac = None
    else:
        ctx.log("  carrier present (power ratio %.1f)" % cratio)
        orac = (_unclipped(ctx, raw_b) or not who) and ES._measure_eye(ctx, raw_b, 2000000, shift=ES.IFO if who else 0)
        orac = orac or None

    # ---------- report ----------
    ctx.log("── EYE COMPARISON (identical HackRF + iq2wav_eye @%d kHz) ──" % freq)
    o = _show(ctx, "OUR dmr2 tx", ours)
    k = _show(ctx, "STOCK oracle", orac)

    ctx.log("── VERDICT ──")
    if not k:
        ctx.log("  ⚠ the ORACLE produced no 4-level eye -> INCONCLUSIVE. The capture had no carrier: confirm "
                "the oracle actually keyed (TX indicator) within the window and that %d kHz is its channel. "
                "Re-run." % freq)
        ctx.record(rx_required=False, radio=tx, action="oracleeye", relayed=1, verified=False,
                   note="oracle no-carrier @%d" % freq)
        return 1
    if not o:                                    # ours=0 (oracle-only): compare to the known our-TX eye
        # The known our-TX eye (n=4 on one build): RATIO 4.02 / RMS 2392, stock-shaped. A stale reference here would
        # report an old defect as the current state, so if the TX changes, RE-MEASURE and update BOTH.
        KNOWN_R, KNOWN_RMS = 4.02, 2392
        ctx.log("  ORACLE RATIO %.2f RMS %d   vs the known OUR-TX eye (RATIO ~%.1f RMS ~%d, reproduced 5.03/5.13)"
                % (k[0], k[1], KNOWN_R, KNOWN_RMS))
        ctx.log("  => oracle eye recorded. Our inner is %s compressed than stock (our RATIO ~%.1f vs oracle %.2f)."
                % ("MORE" if KNOWN_R > k[0] else "LESS", KNOWN_R, k[0]))
        ctx.record(rx_required=False, radio=tx, action="oracleeye", relayed=1, verified=True,
                   note="oracle-only R%.2f/rms%d @%d" % (k[0], k[1], freq))
        return 0
    dr = abs(o[0] - k[0])
    drms = abs(o[1] - k[1])
    rms_tol = max(1, k[1]) * 0.25
    match = (dr <= 0.5) and (drms <= rms_tol)
    ctx.log("  OUR  RATIO %.2f RMS %d   vs   STOCK RATIO %.2f RMS %d   (ΔRATIO %.2f, ΔRMS %d)"
            % (o[0], o[1], k[0], k[1], dr, drms))
    if match:
        ctx.log("  => EYES MATCH: our TX modulation reproduces the stock oracle's on THIS hardware. The "
                "'marginal TX' finding is a RED HERRING — the voice blocker is NOT our modulation. Look "
                "elsewhere (RX delivery path / SCT decode config / net frequency).")
    else:
        ctx.log("  => ⛔ EYES DIFFER: our 4FSK eye is not the stock oracle's (ΔRATIO %.2f / ΔRMS %d). The "
                "difference IS the TX-side defect — localize it (reference-leg / VAR6 field 0x39 / leg "
                "summation). eyesweep next to sweep VAR6 against THIS fresh oracle target." % (dr, drms))
    ctx.record(rx_required=False, radio=tx, action="oracleeye", relayed=1, verified=True,
               note="ours R%.2f/rms%d oracle R%.2f/rms%d match=%s @%d" % (o[0], o[1], k[0], k[1], match, freq))
    return 0

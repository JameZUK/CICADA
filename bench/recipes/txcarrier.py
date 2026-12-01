"""txcarrier — measure the CURRENT TX radio's carrier centre-frequency offset with the TinySA.

Why: one bench radio's TX carrier was measured off by
    offset(f) = -3035 Hz + (-1.690 Hz/MHz)*f      (least-squares RMS 7 Hz over 400-480 MHz)
i.e. ~-3.8 kHz at 436 MHz. That is TWO faults: a FIXED -3035 Hz DC offset on the MODULATOR/VCO path
(TX-only) plus a -1.69 ppm reference/crystal error (~-744 Hz, shared by TX *and* RX). A ~-3.8 kHz TX
offset is far larger than DMR's +-1944 Hz 4FSK symbol deviation, so no real receiver (the stock oracle)
can frame-sync such a TX, while dsd-fme's SDR AFC removes it and decodes. The RX side is off by only the
ppm/reference part, which still shifts the 4FSK eye past its decision thresholds -> an SCT (no AFC)
cannot sync stock's on-freq TX either. This recipe measures that offset on the CURRENT TX radio, which has its own
modulator DC + crystal error, and SEPARATES the fixed (modulator) part from the ppm (reference, RX-relevant) part via
a multi-freq fit.

The TinySA is the bench's designated FREQUENCY AUTHORITY (spectrum/frequency = TinySA hardware); the HackRF number is
NOT admissible for absolute frequency. Methodology is copied verbatim
from tsacarrier.py: host-side max-hold over the key, then TWO independent centre estimators (power
centroid + -26 dB midpoint) that must AGREE within 1500 Hz or the reading is VOID.

Note: the default key is the SCT's debug generator, and it is BIMODAL. `dmr2 ber` keys land at one of two spots (one
radio -55 / +318 Hz; another, a UVII Plus with an AT1846N, +540 Hz / about -16 kHz, half the keys or more). The
offset scales with the debug pattern (0x0b -16, 0x09 -15.5, 0x02 -8 kHz), so it is a DC level on the MODULATION path,
not a synthesiser mis-lock; real overs (`keycmd=dmr2 tx d8`) on the same radio land 10/10 within +/-0.5 kHz. Use the
debug key for modulator-isolated A/Bs on one unit; use keycmd= for "is this radio on frequency" (accept does).

Args: freqs=436325            comma-separated kHz list; >=3 -> least-squares fit a + b*f
      span=60000 (Hz)  rbw=1  secs=8 (<=10, hex-capped in fw)  dbg=0x0b (DMR BER STD-ID-511, real 4FSK)
      vcocal=0|1            force the per-key VCO cal off(0, TX-eye fix)/on(1, old) before measuring
                           (omit = firmware default) — A/Bs whether the +62-LSB carrier bias was cal-fighting
      who=tx|rx            which radio's carrier to measure (default tx)
      pwr=<vlow|low|mid|high|turbo> key at this TX power level instead of the radio's current one; the
                           previous level (or Auto) is restored afterwards, whatever happens.
      txapc=<hex>           cap DAC0 APC at this value for the keys (`rf apccap`, the ONE helper _common.txapc_cap,
                           echo-checked; restored to ff afterwards). With pwr=turbo the key runs AT the cap, so the
                           TinySA reads the output of a chosen APC — the dB scale of a receive-threshold sweep.
      tape=1               arm `rf tape mode span` before EACH key and save `rf tape dump` after it as tape_<who>_<kHz>.bin:
                           the RF control state AT the PA-on edge (GPIO snapshot of every port, DAC0 APC / DAC1 bias,
                           every AT1846S write around the key) beside the TinySA power of the SAME key. Decode with
                           iocap_decode.py. Diff two radios / two bands to see which control differs.
      hackrf=1 hlna=16 hvga=10 ALSO capture every key on the HackRF (antenna off; LO 250 kHz below) and log
                           tools/iqpower.py's in-band power over time (IQPOWER json + TRACE per 100 ms): a second,
                           continuous instrument beside the TinySA's ~2 s traces. clip_pct must be 0 for a level.
      steps=low,mid,...,58 reps=3 RELATIVE power table on TinySA + HackRF at once: names key that calibrated
                           level, a DECIMAL number keys Turbo capped at that raw APC; round-robin reps; dB vs `low`;
                           the per-step TinySA-HackRF difference is the instruments' cross-check. Use a fixed HackRF
                           gain that does not clip at Turbo (clip_pct must be 0) and att= so the TinySA does not clip.
      tsacmd="cmd;cmd"      send these TinySA commands before measuring (instrument setup, e.g. its LNA) and log replies
      shot=1                capture the TinySA's own LCD (PNG artifacts tinysa_<kHz>_t0/mid/end.png) and its peak
                           marker readout before the key (control), mid-key and after it (control): what it SHOWS.
      vlow=<apc>            DECIMAL: set this radio's Very Low APC (`rf vlow`) for the run, restored after; with pwr=vlow
                           and hackrf=1 it measures one candidate Very Low; the value that lands Low-10 dB is then saved.
      sweepc=<kHz>          DECIMAL: centre the TinySA window HERE (with span=) while still keying at freqs=: a spurious-
                           emission survey away from the carrier (harmonics, far spurs). The raw max-hold trace is the
                           artifact (tinysa_trace_<kHz>.txt); the carrier-centre verdict is then meaningless (VOID).
      att=<0..31>           switch in the TinySA's own input attenuator for the sweeps (restored to auto after): a
                           radio beside the TinySA clips it (~66 dB SNR) at Low/VLO; ~20-30 dB brings both radios'
                           named levels into range so their OUTPUTS can be compared. SNR is then relative, not absolute.
      ext=1                 the radio is NOT a monitor (stock firmware): nothing is sent to it; per freq the TinySA
                            sweeps `secs` (default 20, lead=10 s warning) while the radio is keyed by hand. Same gates;
                            an unkeyed window is VOID (the mode's own control). freqs default 145400,440000.
Needs no one at the bench (except ext=1): the TX auto-keys (plain 4FSK carrier, <=10 s each), the TinySA sweeps. No
second radio needed. Every setting a run changes (power level, vlow, vcocal, APC cap, voice enc, TinySA attenuator)
is read first, refused if unreadable, and restored afterwards.
"""
import json, os, re, subprocess, sys, time
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import benchctl as B
import benchlib as BL
sys.path.insert(0, B.HOME)   # the bench directory: mon_client.py and tinysa.py are deployed there
from mon_client import Mon
from tinysa import TinySA, sweepmax, centre_estimates

RX_REQUIRED = False
# ext=1 sends NOTHING to either monitor (the radio under test runs stock and is keyed by hand), so the monitor-health
# preflight has no bearing on it, and would refuse it whenever that radio is off the monitor.
NO_PREFLIGHT = lambda args: args.get("ext", "0") == "1"


# centre_estimates now lives ONCE in tinysa.py (imported above). It was duplicated here
# "verbatim from tsacarrier.py" — two copies of the bench's FREQUENCY AUTHORITY, which is
# exactly the second-source-of-truth this project keeps paying for.

def _tape_save(ctx, sid, base_khz):
    """The armed tape, saved raw (hex lines -> bytes) beside this key's TinySA reading."""
    out = B.mon(sid, "rf tape dump", read_secs=30) or ""
    body = "".join(l.strip() for l in out.replace("\r", "\n").split("\n")
                   if re.fullmatch(r"[0-9a-fA-F]{8,}", l.strip()) and len(l.strip()) % 2 == 0)
    if not body:
        ctx.log("  %d kHz -> rf tape dump EMPTY (not saved)" % base_khz); return
    path = ctx.artifact("tape_%s_%d.bin" % (sid, base_khz))
    open(path, "wb").write(bytes.fromhex(body))
    ctx.log("  %d kHz -> tape saved %s (%d B)" % (base_khz, os.path.basename(path), len(body) // 2))


SWEEP_MARGIN_S = 6     # extra max-hold seconds beyond the key: covers the key's entry (see measure_one)
PAHOT = re.compile(r"PA hot on the LAST key \(ANY path\): (\d+) ms\s+seq=(\d+)")


def _pahot(tx):
    """-> (ms, seq) of the last COMPLETE PA-hot window from the single PA owner (rf_tx_on/off, `hw txstat`), or None.
    Covers EVERY key path (dmr2 ber included) — `hw txlast` does not."""
    m = PAHOT.search(B.mon(tx, "hw txstat", read_secs=8) or "")
    return (int(m.group(1)), int(m.group(2))) if m else None


def measure_one(ctx, tx, tp, base_khz, span, rbw, secs, dbg, keycmd=None, tape=False):
    """Key a 4FSK carrier at base_khz and return the TinySA carrier offset in Hz (or None=VOID).
    keycmd=None -> `dmr2 ber <dbg> <secs>`: the SCT self-generated pattern on the CLEAN driver (verified on air:
    440.000 MHz, SNR 63.6 dB, 4 sweeps). Set keycmd to measure another path verbatim, e.g. `dmr2 tx d8`."""
    center = (SWEEPC if SWEEPC else base_khz) * 1000      # sweepc= surveys a window away from the carrier
    B.mon(tx, "rf freq %d" % base_khz, read_secs=10)
    if tape:
        B.mon(tx, "rf tape mode span", read_secs=6); B.mon(tx, "rf tape on", read_secs=6)
    hrf = None
    if HACKRF:
        # the HackRF records the WHOLE key continuously (2 Msps, LO 250 kHz below, antenna off): iqpower then gives
        # in-band power over time, a second instrument that cannot share the TinySA's failure.
        hrf_iq = "/tmp/txcarrier_hrf.iq"
        hrf_secs = secs + SWEEP_MARGIN_S + 6
        import _common as C                      # run-owned (teardown kills it), bounded inside the toolbox
        hrf = C.hackrf_rx(ctx, ["toolbox", "run", "hackrf_transfer", "-r", hrf_iq,
                                "-f", str(base_khz * 1000 - 250000), "-s", "2000000", "-a", "0",
                                "-l", str(HACKRF[0]), "-g", str(HACKRF[1]), "-n", str(2000000 * hrf_secs)], hrf_secs + 5,
                          stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        time.sleep(2.5)                          # the capture is running before the key
    # KEY WITNESS (R-B5: a run is a measurement only when the harness shows the key happened). A key that reads SNR ~10
    # (no carrier) says nothing about whether the radio keyed or the TinySA missed it. The PA-hot sequence must ADVANCE
    # across this key and the window must cover most of it, or VOID.
    w0 = _pahot(tx)
    tl0 = re.search(r"last TX: seq=(\d+)", B.mon(tx, "hw txlast", read_secs=8) or "")   # its OWN counter
    m = Mon(BL.radio(tx))
    d = TinySA(tp)
    if ATT is not None:
        d.cmd("attenuate %d" % ATT)              # TinySA input attenuator: keep a strong carrier below its clip
        ctx.log("  TinySA attenuate %d -> reads back %r" % (ATT, (d.cmd("attenuate") or "").strip()[:40]))
    vals = None
    nsweeps = 0
    def _shot(tag, t_fire):
        # read the instrument: what the TinySA's own LCD shows + its peak marker, stamped vs the key's fire.
        import tinysa as _T
        t = time.time()
        png = ctx.artifact("tinysa_%s_%s.png" % (base_khz, tag))
        nb = _T.capture_png(d, png)
        d.cmd("marker 1 peak")
        mk = " ".join(d.cmd("marker 1").split())[:80]
        ctx.log("  TinySA screen %-4s @fire%+.1fs (%.1fs) -> %s (%d B)  marker1: %s"
                % (tag, t - t_fire if t_fire else 0.0, time.time() - t, os.path.basename(png), nb, mk))
    try:
        # The instrument is set up BEFORE the key, never after it: at ~2 s per TinySA command, setup after m.fire()
        # would land every sweep and screen capture after an 8 s key had ended. The t0 screen is the pre-key control,
        # `end` the post-key one.
        for c in TSACMD:
            # instrument setup, verbatim, with the TinySA's own reply logged (e.g. "lna on", "help")
            ctx.log("  TinySA> %s -> %s" % (c, " ".join(d.cmd(c).split())[:600]))
        if SHOT:
            d.cmd("pause"); d.cmd("sweep %d %d" % (center - span // 2, center + span // 2)); d.cmd("rbw %s" % rbw)
            d.cmd("calc off"); d.cmd("resume")
            time.sleep(2.5)                      # one full screen sweep of the window before the capture
            _shot("t0", None)
        t_fire = time.time()
        m.fire(keycmd if keycmd else ("dmr2 ber %s %d" % (dbg, secs)))
        time.sleep(0.7)
        if SHOT:
            time.sleep(5.0)                      # the carrier is up ~3.5 s after the fire (HackRF trace), plus a sweep
            _shot("mid", t_fire)
        t_sw = time.time()
        vals, nsweeps = sweepmax(d, center, span, rbw, max(4, secs + SWEEP_MARGIN_S - (t_sw - t_fire)))
        ctx.log("  TinySA max-hold window fire%+.1f..%+.1fs" % (t_sw - t_fire, time.time() - t_fire))
        if SHOT:
            _shot("end", t_fire)
        import tinysa as _T
        st = _T.LAST_STATS
        ctx.log("  TinySA polls: %d traces, %d distinct, %d short; per-poll peak dBm %s"
                % (nsweeps, st.get("distinct", 0), st.get("short", 0), st.get("peaks", [])))
        ctx.log("  TinySA calc (trace processing) before the scans: %r" % st.get("calc_before"))
        ctx.log("  TinySA sweep read-back (first 3 polls; set %d..%d): %s" % (center - span // 2, center + span // 2, st.get("sweep_rb")))
    finally:
        try:
            if ATT is not None:
                d.cmd("attenuate auto")          # leave the TinySA as found
            d.close()
        except Exception:
            pass
    # the key's own reply is READ, not drained and thrown away: the firmware says when the drive was held and never
    # repaid (NO carrier for part of the key), or the interlock / TOT cut it; a PE5-counted PA-hot witness would still
    # score that key as keyed, and the TinySA miss would then read as an instrument fault
    key_reply = ""
    try:
        key_reply = m.cmd("", read_secs=25, require_sync=False, idle_gap=8) or ""
    except Exception:
        pass
    m.close()
    key_cut = [w for w in ("never repaid", "PA INTERLOCK", "TOT expired") if w in key_reply]
    if tape:
        _tape_save(ctx, tx, base_khz)
    if hrf is not None:
        try:
            hrf.wait(timeout=secs + SWEEP_MARGIN_S + 40)
        except Exception:
            ctx.procs.kill(hrf)   # kills the process group and the in-container capture
        q = subprocess.run(["toolbox", "run", "python3", os.path.join(B.HOME, "iqpower.py"),
                            "/tmp/txcarrier_hrf.iq", "--trace"], capture_output=True, text=True, timeout=300)
        for ln in (q.stdout or "").splitlines():
            if ln.startswith("IQPOWER"):
                ctx.log("  HackRF " + ln[:400])
                try:
                    LAST_HRF.update(json.loads(ln.split(None, 1)[1]))   # the steps= table reads on_dbfs / clip_pct
                except Exception:
                    pass
            elif ln.startswith("TRACE"):
                # the whole per-100 ms trace as an artifact: a log line cut at 400 chars would throw away everything
                # after ~8 s of a 20 s capture, the part that says what keyed when
                tp_ = ctx.artifact("hackrf_trace_%d.txt" % base_khz)
                open(tp_, "w").write(ln[6:] + "\n")
                ctx.log("  HackRF TRACE (dBFS per 100 ms from capture start + skip) -> %s" % os.path.basename(tp_))
        try:
            os.remove("/tmp/txcarrier_hrf.iq")
        except OSError:
            pass
    w1 = _pahot(tx)
    need_ms = int(secs * 1000 * 0.6)
    keyed = bool(w0 and w1 and w1[1] > w0[1] and w1[0] >= need_ms)
    # WHERE it keyed: `hw txlast` latches the band the over actually radiated on. A key that ran its
    # full length but read no carrier at base_khz is otherwise indistinguishable from a dead PA.
    tl = B.mon(tx, "hw txlast", read_secs=8) or ""
    fk = re.search(r"@(\d+) kHz", tl)
    tseq = re.search(r"last TX: seq=(\d+)", tl)
    # `hw txlast` is not written by a `dmr2 ber` key, so its kHz can be the LAST OTHER key's (a background time reply on
    # a hop channel: "keyed on 430440 kHz", a false VOID). The band is THIS key's only when txlast's OWN seq advanced
    # across this key (a separate counter from the PA-hot seq). Every control/data burst also publishes its kHz and
    # bumps the seq, so a background burst inside this key would read same=True on the burst's hop channel; a burst
    # publishes relayed=0, so the band is this key's only if the same read shows voice relayed.
    rly = re.search(r"relayed=(\d+)", tl)
    same = bool(fk and tseq and tl0 and int(tseq.group(1)) > int(tl0.group(1)) and rly and int(rly.group(1)) > 0)
    ctx.log("  keyed on: %s kHz (asked %d)%s" % (fk.group(1) if fk else "?", base_khz,
            "" if same else "  [hw txlast did not advance across this key with voice relayed (seq %s -> %s) — band unverified]"
            % (tl0.group(1) if tl0 else "?", tseq.group(1) if tseq else "?")))
    if keyed and same and int(fk.group(1)) != base_khz:
        ctx.log("  %d kHz -> the radio keyed on %s kHz, not the measured frequency -> VOID" % (base_khz, fk.group(1)))
        return None
    ctx.log("  key witness: PA hot %s ms (seq %s -> %s; need >= %d ms) -> %s"
            % (w1[0] if w1 else "?", w0[1] if w0 else "?", w1[1] if w1 else "?", need_ms,
               "KEYED" if keyed else "NOT KEYED"))
    if not keyed:
        ctx.log("  %d kHz -> the radio did not key (or the witness is unreadable) -> VOID, not a TinySA reading" % base_khz)
        return None
    if key_cut:
        ctx.log("  %d kHz -> the key's reply says %s — the carrier was not driven for the whole key -> VOID, not a TinySA "
                "reading" % (base_khz, " / ".join(key_cut)))
        return None
    if vals:
        # the raw max-hold trace (dBm per point, `center span` header) so an estimator can be judged on the SAME data
        with open(ctx.artifact("tinysa_trace_%d.txt" % base_khz), "w") as f:
            f.write("%d %d\n%s\n" % (center, span, " ".join("%.1f" % v for v in vals)))
    if SWEEPC and vals:
        # sweepc= is a SURVEY away from the carrier: an offset against the survey centre would be a spur read as a
        # ppm error (and fed to the fit). Report the strongest point as what it is, and return VOID.
        i = max(range(len(vals)), key=vals.__getitem__)
        f_pk = center - span / 2.0 + i * span / max(1, len(vals) - 1)
        ctx.log("  survey %d kHz (keyed %d kHz): strongest point %.3f kHz at %.1f dBm, floor %.1f dBm -> carrier "
                "verdict VOID (sweepc=)" % (SWEEPC, base_khz, f_pk / 1000.0, vals[i], sorted(vals)[len(vals) // 2]))
        return None
    return evaluate(ctx, base_khz, vals, nsweeps, center, span)


def evaluate(ctx, base_khz, vals, nsweeps, center, span):
    """ONE verdict for a max-hold trace, whoever keyed it (our TX via measure_one, or a hand-keyed PTT, ext=1)."""
    if not vals:
        ctx.log("  %d kHz -> no TinySA trace (no key in window) -> VOID" % base_khz)
        return None
    cen, mid, snr = centre_estimates(vals, center, span)
    # Note: 20 dB, by measurement. The centroid weights bins above floor+6 dB, so at SNR 10.6 only bins within ~4.6 dB
    # of the peak qualify: a handful, and noise-dominated. Observed at 440.000, same radio, same command, minutes apart:
    #     SNR 35.7 dB -> centroid +928 and +943 Hz   (repeatable to 15 Hz)
    #     SNR 10.6 dB -> centroid +4126 Hz           (which a 10 dB gate admits)
    # A 10 dB gate lets that through as admissible once the -26 dB estimator is suppressed: a loosened guard turns a
    # marginal trace into a confident wrong number. A reading this instrument cannot repeat must be VOID, not
    # reported: this is the bench FREQUENCY AUTHORITY.
    if snr < 20 or cen is None:
        ctx.log("  %d kHz -> WEAK/ABSENT (SNR %.1f dB, need >=20, sweeps=%d) -> VOID"
                % (base_khz, snr, nsweeps))
        return None
    if mid is not None and abs(cen - mid) > 1500:
        ctx.log("  %d kHz -> estimators DISAGREE %.0f Hz (centroid %+.0f / -26dB %+.0f, SNR %.1f dB) -> VOID"
                % (base_khz, abs(cen - mid), cen - center, mid - center, snr))
        return None
    off = ((cen + mid) / 2 - center) if mid is not None else (cen - center)
    ctx.log("  %d kHz -> carrier offset %+.0f Hz  (%+.2f ppm)  [centroid %+.0f, -26dB %s; SNR %.1f, sweeps %d]"
            % (base_khz, off, off * 1000.0 / base_khz, cen - center,
               ("%+.0f" % (mid - center)) if mid is not None else "n/a", snr, nsweeps))
    return off


def _who(args):
    return B.RX_ID if str(args.get("who", "tx")).lower() == "rx" else B.TX_ID  # who=rx measures the RX radio's carrier


TSACMD = []     # set by run(): tsacmd="a;b" — TinySA commands sent before measuring, replies logged
SHOT = False    # set by run(): shot=1 captures the TinySA's own screen + peak marker during the key
HACKRF = None   # set by run(): (lna, vga) when hackrf=1 — capture each key on the HackRF too
ATT = None   # set by run(): the TinySA's input attenuator in dB (att=), or None = leave it alone
SWEEPC = None   # set by run(): sweepc= kHz — sweep a window centred HERE instead of on the keyed carrier (emission survey)
LAST_HRF = {}   # the last key's HackRF IQPOWER result (cleared before each steps= key)


def run(ctx, args):
    global ATT, HACKRF, SHOT, SWEEPC
    SWEEPC = int(args["sweepc"]) if args.get("sweepc") not in (None, "") else None
    SHOT = args.get("shot") == "1"
    global TSACMD
    TSACMD = [c.strip() for c in args.get("tsacmd", "").split(";") if c.strip()]
    HACKRF = (int(args.get("hlna", "16")), int(args.get("hvga", "10"))) if args.get("hackrf") == "1" else None
    ATT = max(0, min(31, int(args["att"]))) if args.get("att") not in (None, "") else None
    """Measure, then PUT THE RADIO'S ENCRYPTION STATE BACK. The prep below sends `voice enc off` (the BER-pattern
    key must be clear), which also clears g_dmr_pi / g_dmr_lc_priv / g_dmr_minib for the rest of the session: a later
    ENCRYPTED run on the same radios would then key with no in-band MI and a legacy RX decrypt path (kp 0/0, which
    reads as a decrypt failure). The live state is read from `cfg show` (the radio's own truth)
    and restored with `voice enc on` in a finally, so no exit path — including an exception — leaks it."""
    if args.get("ext", "0") == "1":
        return _measure_ext(ctx, args)
    tx = _who(args)
    cs = B.mon(tx, "cfg show", read_secs=8) or ""
    m = re.search(r"LIVE:.*?\benc=(AES|CLEAR)", cs)
    was = m.group(1) if m else None
    ctx.log("txcarrier: %s live enc before = %s" % (tx, was or "UNKNOWN (cfg show unparsed)"))
    # the prep sends `voice enc off`: with the prior unreadable it could not be put back, so it is read first
    if was is None:
        ctx.log("⛔ %s: `cfg show` did not parse — not clearing encryption this run cannot restore" % tx)
        return 1
    pwr = args.get("pwr")
    prev = None
    vprev = None
    # Read everything this run will change, and refuse an unreadable prior, BEFORE changing anything: a power level
    # set before a refusal would stay changed (the refusal returns past the `finally`), and an unparsed `rf pwr`
    # prior (prev=None) cannot be restored.
    # steps= sets `rf pwr <step>` / `rf pwr turbo` too (and ends Auto Power): its prior is read and restored like
    # pwr='s
    if pwr or args.get("steps"):
        cur = B.mon(tx, "rf pwr", read_secs=8) or ""
        m2 = re.search(r"TX power level=(\w+)", cur)
        prev = "auto" if "(AUTO" in cur else (m2.group(1).lower() if m2 else None)
        if prev is None:
            ctx.log("⛔ %s: `rf pwr` did not parse — not changing a power level this run cannot put back" % tx)
            return 1
    # vlow=<apc> (DECIMAL: `rf vlow` uses parse_dec, R-M5): this radio's Very Low APC for the run, so a sweep can
    # find the APC that lands Very Low a measured step under Low. The previous setting (0 = derived) is restored after.
    if args.get("vlow"):
        cur = B.mon(tx, "rf vlow", read_secs=8) or ""
        mv = re.search(r"\(set (\d+)", cur)
        # "not measured" is the only reply that means 0; an unreadable one taken as 0 would make the restore WIPE the
        # radio's measured Very Low APC (and a later `cfg save` persist the loss). Refuse instead.
        if not mv and "(not measured" not in cur:
            ctx.log("⛔ %s: `rf vlow` did not parse — not changing a setting this run cannot put back" % tx)
            return 1
        vprev = int(mv.group(1)) if mv else 0
    # vcocal= is restored too
    vc_prev = None
    if args.get("vcocal") is not None:
        vr = B.mon(tx, "rf vcocal", read_secs=6) or ""
        mvc = re.search(r"force VCO recal every tune = (ON|OFF)", vr)
        if not mvc:
            ctx.log("⛔ %s: `rf vcocal` did not parse — not changing a setting this run cannot put back" % tx)
            return 1
        vc_prev = "1" if mvc.group(1) == "ON" else "0"
    capped = False
    import _common as C
    try:
        if pwr:
            got = B.mon(tx, "rf pwr %s" % pwr, read_secs=8) or ""
            ctx.log("txcarrier: %s power %s -> %s (%s)" % (tx, prev, pwr, " ".join(got.split())[:90]))
            if ("level=" + pwr.lower()) not in got.lower():
                ctx.log("⛔ `rf pwr %s` not confirmed — refusing to measure at an unknown level" % pwr)
                return 1
        if vprev is not None:
            got = B.mon(tx, "rf vlow %d" % int(args["vlow"]), read_secs=8) or ""
            ctx.log("txcarrier: %s rf vlow %s (was %s) -> %s" % (tx, args["vlow"], vprev or "derived", " ".join(got.split())[:90]))
            # the SET value, as an integer: a substring `APC=1` would match `APC=12`
            ms = re.search(r"\(set (\d+)", got)
            want_v = int(args["vlow"])
            if (want_v == 0 and "(not measured" not in got) or (want_v != 0 and (not ms or int(ms.group(1)) != want_v)):
                ctx.log("⛔ `rf vlow %s` not confirmed (clamped or refused) — refusing to measure" % args["vlow"])
                return 1
        if args.get("txapc"):
            # a failed cap REFUSES (the rule every other caller keeps): measuring after a failed echo would key the
            # radio UNCAPPED while the log said capped. Inside the try, so the finally still restores vlow/power/enc;
            # capped is set on any attempt (a half-applied cap is restored, not left).
            capped = True
            ok_, cap = C.txapc_cap(ctx, args["txapc"], tx)
            if not ok_ or not cap:
                ctx.log("⛔ txapc=%s could not be applied to %s — refusing to measure an uncapped radio as capped"
                        % (args["txapc"], tx))
                return 1
        return _measure(ctx, args)
    finally:
        if vprev is not None:
            r = B.mon(tx, "rf vlow %d" % vprev, read_secs=8) or ""
            ctx.log("txcarrier: restored %s rf vlow -> %s (%s)" % (tx, vprev or "derived", " ".join(r.split())[:70]))
        if capped:
            C.txapc_restore(ctx, tx)
        if prev:
            r = B.mon(tx, "txpwr auto" if prev == "auto" else "rf pwr %s" % prev, read_secs=8) or ""
            ctx.log("txcarrier: restored %s power -> %s (%s)" % (tx, prev, " ".join(r.split())[:80]))
        elif pwr:
            ctx.log("⚠ txcarrier: %s previous power level unknown — NOT restored (now %s)" % (tx, pwr))
        if vc_prev is not None:
            r = B.mon(tx, "rf vcocal %s" % vc_prev, read_secs=6) or ""
            ctx.log("txcarrier: restored %s rf vcocal -> %s (%s)" % (tx, vc_prev, " ".join(r.split())[:60]))
        if was == "AES":
            e = B.mon(tx, "voice enc on", read_secs=10) or ""
            ctx.log("txcarrier: restored `voice enc on` on %s -> %s"
                    % (tx, "OK" if "ARMED" in e else "⚠ NO ECHO — encrypted runs on this radio are suspect: " + e.strip()[:60]))


def _measure_ext(ctx, args):
    """ext=1: the radio under test is NOT a monitor (e.g. STOCK firmware), so nothing is sent to it. For each
    frequency the TinySA max-holds for `secs` while it is keyed by hand; the same gates as measure_one decide
    (a window nobody keyed comes back WEAK/ABSENT -> VOID, which is this mode's own control). Logs SNR per frequency so a
    band-to-band power DIFFERENCE on one unit can be compared with the same difference under our firmware."""
    freqs = [int(x) for x in str(args.get("freqs", "145400,440000")).replace(",", " ").split()]
    span = int(args.get("span", "60000")); rbw = int(args.get("rbw", "1"))
    secs = min(30, int(args.get("secs", "20"))); lead = int(args.get("lead", "10"))
    tp = BL.tinysa_port()
    if not tp:
        ctx.log("TinySA not enumerated -> cannot measure (the designated authority is absent)")
        return 1
    ctx.log("txcarrier ext: OPERATOR-KEYED, nothing sent to the radio; TinySA %s; freqs=%s kHz; %d s windows" % (tp, freqs, secs))
    got = 0
    for f in freqs:
        ctx.log("  >>> set the radio to %d kHz. KEY IN %d s, hold PTT ~%d s <<<" % (f, lead, secs - 4))
        time.sleep(lead)
        ctx.log("  >>> KEY NOW (%d kHz) <<<" % f)
        d = TinySA(tp)
        try:
            vals, nsweeps = sweepmax(d, f * 1000, span, rbw, secs)
        finally:
            try: d.close()
            except Exception: pass
        ctx.log("  >>> window closed — UNKEY <<<")
        if evaluate(ctx, f, vals, nsweeps, f * 1000, span) is not None:
            got += 1
    ctx.record(rx_required=False, radio="ext", action="txcarrier-ext", relayed=got, verified=got > 0,
               note="operator-keyed %d/%d admissible" % (got, len(freqs)))
    return 0 if got else 1


def _onpeak(peaks):
    """TinySA: the median of the polls taken while the carrier was up (within 15 dB of the strongest)."""
    v = [p for p in peaks if isinstance(p, (int, float))]
    if not v:
        return None
    top = max(v)
    on = sorted(p for p in v if p >= top - 15.0)
    return on[len(on) // 2]


def _power_steps(ctx, args, tx, tp, khz, span, rbw, secs, dbg):
    """steps=low,mid,high,turbo,58,57,...: RELATIVE output power of one radio, on BOTH instruments at once.
    A level name keys that calibrated level (cap off); a DECIMAL number keys Turbo capped at that APC, i.e. that raw
    DAC0 value (`rf apccap`, echo-checked). Steps run round-robin `reps` times so slow drift spreads over every step.
    Every number is reported in dB RELATIVE to the `low` step (which must be listed): over the air the path loss is
    unknown and constant, so absolute power is not claimed. The two instruments' disagreement is printed per step —
    the cross-check that decides whether either can be trusted (TinySA ~2 s max-hold polls vs HackRF 100 ms IQ power).
    HackRF gain is FIXED for the whole run (hlna/hvga); a step with clip_pct > 0 is VOID for the HackRF."""
    import tinysa as _T
    import _common as C
    steps = [t.strip().lower() for t in str(args["steps"]).split(",") if t.strip()]
    if "low" not in steps:
        ctx.log("⛔ steps= must include `low` — every result is relative to it"); return 1
    reps = max(1, min(5, int(args.get("reps", "3"))))
    rows = {st: [] for st in steps}
    ctx.log("── POWER STEPS at %d kHz: %s x%d (round-robin), HackRF %s, TinySA att=%s ──"
            % (khz, ",".join(steps), reps, HACKRF, ATT))
    try:
        for rep in range(reps):
            for st in steps:
                if st.isdigit():
                    B.mon(tx, "rf pwr turbo", read_secs=8)
                    ok_, cap = C.txapc_cap(ctx, "%02x" % int(st), tx)   # the ONE cap helper (echo-checked, logs RAW)
                    if not ok_ or not cap:
                        ctx.log("  ⛔ step %s: APC cap not applied — skipped" % st); continue
                else:
                    C.txapc_restore(ctx, tx)
                    g = B.mon(tx, "rf pwr %s" % st, read_secs=8) or ""
                    if ("level=" + st) not in g.lower():
                        ctx.log("  ⛔ step %s: `rf pwr %s` not confirmed — skipped" % (st, st)); continue
                LAST_HRF.clear()
                _T.LAST_STATS.clear()
                off = measure_one(ctx, tx, tp, khz, span, rbw, secs, dbg)
                ts = _onpeak(_T.LAST_STATS.get("peaks", []))
                hr = LAST_HRF.get("on_dbfs") if not LAST_HRF.get("clip_pct") else None
                ctx.log("  STEP rep%d %-6s TinySA %s dBm  HackRF %s dBFS (clip %s%%)  %s"
                        % (rep + 1, st, "%.1f" % ts if ts is not None else "-", "%.1f" % hr if hr is not None else "-",
                           LAST_HRF.get("clip_pct", "?"), "keyed" if off is not None else "VOID"))
                if off is not None:
                    rows[st].append((ts, hr))
    finally:
        C.txapc_restore(ctx, tx)
    med = lambda v: (sorted(v)[len(v) // 2] if v else None)
    spread = lambda v: (max(v) - min(v) if len(v) > 1 else 0.0)
    ref_t = med([r[0] for r in rows["low"] if r[0] is not None])
    ref_h = med([r[1] for r in rows["low"] if r[1] is not None])
    ctx.log("── RESULT (dB relative to Low; spread = max-min over reps) ──")
    ctx.log("    %-6s %-20s %-20s %s" % ("step", "TinySA dB (spread)", "HackRF dB (spread)", "TinySA-HackRF"))
    out = []
    for st in steps:
        t = [r[0] for r in rows[st] if r[0] is not None]
        h = [r[1] for r in rows[st] if r[1] is not None]
        tr = (med(t) - ref_t) if (t and ref_t is not None) else None
        hrr = (med(h) - ref_h) if (h and ref_h is not None) else None
        ctx.log("    %-6s %-20s %-20s %s" % (st,
                "%+.1f (%.1f) n=%d" % (tr, spread(t), len(t)) if tr is not None else "-",
                "%+.1f (%.1f) n=%d" % (hrr, spread(h), len(h)) if hrr is not None else "-",
                "%+.1f" % (tr - hrr) if (tr is not None and hrr is not None) else "-"))
        out.append({"step": st, "tinysa_db": tr, "hackrf_db": hrr, "n_t": len(t), "n_h": len(h),
                    "spread_t": spread(t), "spread_h": spread(h)})
    ctx.record(rx_required=False, radio=tx, action="txcarrier-steps", relayed=1 if ref_t is not None else 0,
               verified=ref_t is not None, khz=khz, steps=out)
    return 0 if ref_t is not None else 1


def _measure(ctx, args):
    freqs = [int(x) for x in str(args.get("freqs", "436325")).replace(",", " ").split()]
    span = int(args.get("span", "60000"))
    rbw = int(args.get("rbw", "1"))
    secs = min(10, int(args.get("secs", "8")))
    dbg = args.get("dbg", "0x0b")
    keycmd = args.get("keycmd", "")          # verbatim key cmd; e.g. "dmr2 tx d8" to measure the clean path
    tx = _who(args)
    tp = BL.tinysa_port()
    if not tp:
        ctx.log("TinySA not enumerated -> cannot measure frequency (the designated authority is absent)")
        return 1

    bid = " ".join((B.mon(tx, "id", read_secs=14) or "").split())[:60]
    ctx.log("txcarrier: TX %s (%s)" % (tx, bid))
    ctx.log("           TinySA %s ; freqs=%s kHz ; span %d Hz ; %d s key (4FSK BER dbg=%s)"
            % (tp, freqs, span, secs, dbg))

    ctx.log("prep TX: rf full / voice enc off / sct boot 0")
    B.mon(tx, "rf full", read_secs=25, idle_gap=8)
    B.mon(tx, "voice enc off", read_secs=12)
    B.mon(tx, "sct boot 0", read_secs=60, idle_gap=40)

    # A/B the per-key VCO cal against the carrier CENTRE. vcocal=0 is the shipped TX-eye fix (skip the per-key cal,
    # relock on tx_on); vcocal=1 restores the per-key cal. It decides whether the +62-LSB TX_CARRIER_BIAS_LSB
    # (rf.inc.c) compensates the cal pull (arms differ ⇒ part of the bias is cal-fighting) or a genuine
    # crystal-reference error (arms agree ⇒ the bias stays). Omit to leave the firmware default (0). parse_num is
    # hex-default but 0/1 coincide.
    vcocal = args.get("vcocal")
    if vcocal is not None:
        # the arm is what the RADIO says it set, not the argument's text
        vr = B.mon(tx, "rf vcocal %s" % vcocal, read_secs=6) or ""
        mvc = re.search(r"force VCO recal every tune = (ON|OFF)", vr)
        want = "OFF" if str(vcocal).strip().lower() in ("0", "0x0") else ("ON" if str(vcocal).strip().lower() in ("1", "0x1") else None)
        if not mvc or want is None or mvc.group(1) != want:
            ctx.log("⛔ `rf vcocal %s` not confirmed (radio says %s; use 0 or 1) — refusing to label an A/B arm that did not happen"
                    % (vcocal, mvc.group(1) if mvc else "nothing"))
            return 1
        ctx.log("           vcocal=%s (%s)" % (vcocal,
                "per-key VCO cal ON — OLD behaviour" if str(vcocal).lower() not in ("0", "0x0")
                else "per-key VCO cal OFF — TX-eye fix / shipped default"))

    # PWM-SWEEP MODE: hold freq=freqs[0], force each PA6/TIMER2_CH0 duty via `rf pwm <duty>`, measure the
    # carrier. If the full 12-bit range barely moves the carrier, the varactor drive is DEAD (the reference
    # trim never reaches the crystal); one measurement read 19 Hz over the full range.
    pwm = str(args.get("pwm", "")).replace(",", " ").split()
    if pwm:
        base = freqs[0]
        ctx.log("── PWM SWEEP at %d kHz (force PA6/TIMER2_CH0 duty, watch carrier) ──" % base)
        prows = []
        try:
            for duty in pwm:
                r = B.mon(tx, "rf pwm %s" % duty, read_secs=8) or ""
                # a refused duty is not measured, and the duty is read as the firmware reads it (parse_num: HEX by
                # default; a bare `800` is 0x800, which int(duty, 0) would label 800 decimal, R-M5)
                if "bad" in r.lower():
                    ctx.log("  duty %s refused by the radio (%s) — skipped" % (duty, " ".join(r.split())[:60])); continue
                # only a LOWER-case `d` is the decimal prefix (mp_parse_num): `D12` is hex 0xD12
                dv = int(duty[1:]) if duty.startswith("d") else int(duty, 16)
                off = measure_one(ctx, tx, tp, base, span, rbw, secs, dbg)
                if off is not None:
                    prows.append((dv, off))
        finally:
            B.mon(tx, "rf pwm off", read_secs=6)  # restore cal-derived duty, even when a measurement raises
        ctx.log("── PWM SWEEP DONE ──")
        if len(prows) >= 2:
            offs = [o for _, o in prows]
            spread = max(offs) - min(offs)
            ctx.log("VERDICT: carrier moved %.0f Hz across duty 0x%03x..0x%03x (%d pts). "
                    "[per-measurement noise floor ~600 Hz]"
                    % (spread, prows[0][0], prows[-1][0], len(prows)))
            ctx.log("  -> %s" % ("DRIVE IS DEAD — the PA6->varactor reference trim does NOT reach the "
                                 "crystal (a working trim pulls kHz, well above the ~600 Hz noise floor). "
                                 "This IS the untrimmed-reference RX offset; fix is the PA6/TIMER2 pin/AF "
                                 "config." if spread < 900 else
                                 "drive WORKS (moves the carrier kHz) — the reference trim is live; the "
                                 "residual offset is elsewhere (modulator DC)."))
            ctx.record(rx_required=False, radio=tx, action="txcarrier-pwm", relayed=1, verified=True,
                       note="pwm sweep %d..%d moved carrier %.0f Hz" % (prows[0][0], prows[-1][0], spread))
        else:
            ctx.log("VERDICT: too few admissible points (%d) — inconclusive." % len(prows))
            ctx.record(rx_required=False, radio=tx, action="txcarrier-pwm", relayed=0, verified=False,
                       note="pwm sweep inconclusive")
        return 0

    if args.get("steps"):
        return _power_steps(ctx, args, tx, tp, freqs[0], span, rbw, secs, dbg)

    ctx.log("── measuring ──")
    pts = []
    for f in freqs:
        off = measure_one(ctx, tx, tp, f, span, rbw, secs, dbg, keycmd=keycmd or None,
                          tape=args.get("tape", "0") == "1")
        if off is not None:
            pts.append((f / 1000.0, off))  # (MHz, Hz)

    ctx.log("── DONE ──")
    if not pts:
        ctx.log("VERDICT: no admissible reading (all VOID). Check TX keyed + TinySA coupled.")
        ctx.record(rx_required=False, radio=tx, action="txcarrier", relayed=0, verified=False,
                   note="all VOID")
        return 1

    if len(pts) == 1:
        f_mhz, off = pts[0]
        ctx.log("VERDICT: current TX carrier offset = %+.0f Hz at %.3f MHz (%+.2f ppm)."
                % (off, f_mhz, off / f_mhz))
        if keycmd:
            # a VOICE key (TDMA bursts) is not the frequency reference: on the same radio its centroid repeats within
            # ~±50 Hz but the -26 dB midpoint swings to -735 Hz at high SNR (averaged verdicts -351/-1222 Hz), and it
            # sits ~250 Hz below the `dmr2 ber` reading. Indicative only: no blocker verdict from it.
            ctx.log("  ⚠ measured on a non-default key (%s): INDICATIVE only — the frequency reference is the default "
                    "`dmr2 ber` key (omit keycmd=); no blocker verdict from this reading" % keycmd)
        else:
            ctx.log("  |offset| vs DMR 4FSK max deviation 1944 Hz: %s -> %s"
                    % ("%.1fx" % (abs(off) / 1944.0),
                       "TOO FAR for a real receiver to frame-sync (blocker confirmed)"
                       if abs(off) > 972 else "within a slicer's tolerance"))
        note = "TX carrier %+.0f Hz @ %.3f MHz (%+.2f ppm)" % (off, f_mhz, off / f_mhz)
    else:
        # least-squares offset(f) = a + b*f  (a = fixed/modulator Hz ; b = ppm-slope Hz/MHz)
        nq = len(pts)
        sx = sum(f for f, _ in pts)
        sy = sum(o for _, o in pts)
        sxx = sum(f * f for f, _ in pts)
        sxy = sum(f * o for f, o in pts)
        den = nq * sxx - sx * sx
        b = (nq * sxy - sx * sy) / den if den else 0.0
        a = (sy - b * sx) / nq
        resid = [(o - (a + b * f)) for f, o in pts]
        rms = (sum(r * r for r in resid) / nq) ** 0.5
        at436 = a + b * 436.325
        ctx.log("VERDICT: offset(f) = %+.0f Hz %+.3f Hz/MHz * f   (RMS residual %.0f Hz, n=%d)"
                % (a, b, rms, nq))
        ctx.log("  -> FIXED  %+.0f Hz  = modulator/VCO DC offset (TX-only)" % a)
        ctx.log("  -> SLOPE  %+.3f Hz/MHz = %+.2f ppm reference/crystal error (shared by TX *and* RX)"
                % (b, b))
        ctx.log("  -> at 436.325 MHz: %+.0f Hz total ; RX sees only the ~%+.0f Hz reference part"
                % (at436, b * 436.325))
        note = "fit a=%+.0f Hz b=%+.3f Hz/MHz rms=%.0f n=%d @436=%+.0f" % (a, b, rms, nq, at436)

    ctx.record(rx_required=False, radio=tx, action="txcarrier", relayed=1, verified=True, note=note)
    return 0

"""txtransport — L3/L4 TRANSPORT INTEGRITY test: is the MCU->SCT->air->SCT->MCU path 1:1?

WHAT IT PROVES (the foundation-up rung below decrypt, R-P4). Before "why is acquisition slow" can be answered, the
transport under the self-sync index must be proven 1:1: a dropped / duplicated / re-ordered / inserted sub-frame
shifts the receiver's free-running keystream index and forces a re-acquire, which the mi_ehist data points at as the
real muting driver. This test removes crypto and voice entirely: the TX sends a SEQUENCED KNOWN pattern (`hw txpat 4`:
byte 3 of each 9-byte sub-frame = a running seq that the SCT passes 24/24; the other 8 bytes = a fixed pattern), and
the RX (`dmr2 patchk 1`) checks each delivered sub-frame's RAW bytes BEFORE decrypt. The `dmr2 rx` epilogue reports:
    transport: sf=.. exact=.. drop=.. dup=.. reorder=.. foreign=.. byteerr=..
A 1:1 transport = drop=0 dup=0 reorder=0 foreign=0, exact≈sf, byteerr low. Any non-zero drop/dup/reorder/
foreign localises the count break to L3 (MCU->SCT relay) or L4 (SCT demod->MCU delivery): the layer that
must be green before L5/L6 (acquisition/decrypt) can be trusted.

Fixed channel (no hop). Plain (the pattern is post-crypt, so no crypto is involved either way). Keys the PA into the
dummy load.
Args: secs=14 (TX hold: at most 60 with hackrf=1, its IQ budget; else up to the PA interlock less 5 s, for the
      sustained overs burst FH is tested with)  base=440000  rxpad=14
      txapc=<vlow|low|..|link|hex> (cap the TX APC for the run, restored after; '' = the radio's own level)
      pwr=<vlow|low|mid|high|turbo> (the TX's LIVE level for the run: txapc= is only a ceiling and cannot raise it;
      restored to the channel's saved level at teardown)
BURST FH (mode=kp only: burst FH needs the encrypted v3 call): fh=1 arms the hop set on both radios (slow FH, the
control arm); bfh=<1|2|3|6> also turns burst FH on at that interval (the bench override); bfh=chan arms FH and sets
NO override, so each radio's CHANNEL Burst FH (Chan Set / `chan burst`) drives it; conceal=0|1;
hopset=<base_kHz>,<step_Hz>,<count> (default <base>,25000,8); plan=<base_kHz>,<step_Hz>,<count>[/<base>,<step>,<count>...]
(a MULTI-RANGE hop plan, e.g. VHF + UHF, built with `plan clear` + one `plan add` per range in place of hopset's
single `hop range`; every add must be accepted or the run is VOID; the teardown reloads the saved plan);
hackrf=1 records the TX on air and writes every burst's channel to air_channels.txt (tools/burst_timing.py
--channels), then DECODES the air: the capture de-hopped burst by burst (burst_timing --dehop: each burst mixed from
its own channel, both halves of a split one) -> gr_demod -> dsd-fme -> air_dsd.txt, logging the over's burst labels
(VLC / PI / VC* / TLC) and whether a TERMINATOR aired after the voice, beside the RX's own terminator count for the
over (term=, `dmr2 stat`). A fixed-channel over runs the same chain unchanged (de-hop of one channel = no shift): the
control arm; rxcap=1 saves the RX's first 256 delivered sub-frames raw (rxcap.txt) for offline v3 replay; txlog=1
(with rxcap=1) logs the TX's first 256 AIRED sub-frames (txlog.txt) and scores the delivered ciphertext against them
(tools/refber.py): RF vs decrypt; rxtape=1 arms `sct tape rx` on the RX (fill-once from the SCT's 0x0C carrier event,
~3 s) and saves the receiver's HPI wire, both directions, as rx_tape.txt: what the MCU sent the baseband and what it
reported, call head vs hopping. rxtape=end (the call's END, not its head) arms `sct tape wrap` on the RX before the
key instead (the ring keeps the LAST TAPE_MAX bytes, sct.inc.c) and after the over saves it as rx_tape_end.txt and logs every frame
from END_BEFORE_MS before the last voice delivery to END_AFTER_MS after it: what the baseband reported (or did not)
as the terminator aired, beside the air decode's TLC (hackrf=1). Reports each radio's `hop burst` counters; teardown
drops the burst-FH bench override (`hop burst chan`: the radio follows its channel's Burst FH again; benchctl's
restore_fh does it too, for an interrupted run) and restores the fixed channel.
"""
import os, re, sys, threading, time
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
try:
    import benchctl as B
    import benchlib as BL
    import _common as C
except ImportError:                  # `--selftest` on the host: no lab deploy there, and air_vs_rx needs none of them
    B = BL = C = None

RX_REQUIRED = True

TRANSPORT = re.compile(r"transport:\s*sf=(\d+)\s+exact=(\d+)\s+drop=(\d+)\s+dup=(\d+)\s+reorder=(\d+)\s+foreign=(\d+)\s+byteerr=(\d+)")
KP        = re.compile(r"decrypt-correct:\s*kp_ok=(\d+)\s+of\s+(\d+)\s+sub-frames.*?survivor-bytes=(\d+)\s+of\s+(\d+)")
RELAY     = re.compile(r"relayed=(\d+)")
# L5 acquisition + lock-retention (the decrypt & acquire epilogue lines the RX prints when enc+minib+txsym):
DECRYPT   = re.compile(r"decrypt:\s*matched=(\d+)\s+muted=(\d+)\s+of\s+(\d+)\s+synced=(\d+)\s+resyncs=(\d+)\s+desyncs=(\d+)")
ACQUIRE   = re.compile(r"acquire:\s*pi_anchors=(\d+)\s+pi_gaveup=(\d+)")   # v3 head: PI anchor locks / give-ups


def air_vs_rx(air_txt, quality_txt):
    """One line: the HackRF classifier's per-channel share of on-air bursts (burst_timing --channels: `CH t len c1 c2`,
    index 0 = the hop set's first channel) against the RX's per-channel share of decoded frames (`hop quality`: `chN <kHz> kHz
    delivered/decoded`, N = index+1), and their histogram OVERLAP = sum over channels of min(share_air, share_rx): 1.00 when
    the classifier names the channels the RX actually decoded on, in the same proportions; a broken classifier sits near
    chance. Both halves of each burst count (a retune inside a burst splits it)."""
    air = {}
    for m in re.finditer(r"^CH\s+\S+\s+\S+\s+(\d+)\s+(\d+)", air_txt, re.M):
        for c in (int(m.group(1)), int(m.group(2))):
            air[c] = air.get(c, 0) + 1
    rxd = {int(m.group(1)) - 1: int(m.group(3)) for m in re.finditer(r"ch(\d+)\s+(\d+) kHz\s+\d+/(\d+)", quality_txt)}
    na, nr = sum(air.values()), sum(rxd.values())
    if not na or not nr:
        return "no comparison (air halves %d, rx decoded %d)" % (na, nr)
    chans = sorted(set(air) | set(k for k, v in rxd.items() if v))
    ov = sum(min(air.get(c, 0) / na, rxd.get(c, 0) / nr) for c in chans)
    return "overlap %.2f  [%s]" % (ov, " ".join("ch%d air %d%%/rx %d%%" % (c + 1, round(100 * air.get(c, 0) / na),
                                                                        round(100 * rxd.get(c, 0) / nr)) for c in chans))


ANSI = re.compile(r"\x1b\[[0-9;]*m")
DSD_SYNC = re.compile(r"Sync: \+DMR [^|]*\|[^|]*\|\s*([A-Za-z*0-9/ ]+?)\s*$", re.M)


def air_labels(dsd_txt):
    """dsd-fme `-fs -Z` text -> (labels, ambe, verdict): the burst label of every SYNC line in air order (VLC = voice LC
    header, PI = privacy header, VC* = a voice superframe's burst A — B-F carry no sync, so their 3 AMBE lines each are counted
    in `ambe` instead — TLC = terminator with LC, and data headers / blocks for control traffic) and whether a TLC aired AFTER
    the last voice burst: "terminator after the voice", "no terminator after the voice", or "no voice decoded"."""
    t = ANSI.sub("", dsd_txt or "")
    labels = [m.group(1).strip() for m in DSD_SYNC.finditer(t)]
    ambe = len(re.findall(r"^\s*AMBE [0-9A-F]+", t, re.M))
    vi = [i for i, l in enumerate(labels) if l.startswith("VC")]
    if not vi:
        return labels, ambe, "no voice decoded"
    return labels, ambe, ("terminator after the voice" if "TLC" in labels[vi[-1] + 1:] else "no terminator after the voice")


def squash(labels):
    """['VLC','VLC','VC*','VC*','TLC'] -> 'VLCx2 VC*x2 TLC' (runs collapsed, order kept)"""
    out = []
    for l in labels:
        if out and out[-1][0] == l:
            out[-1][1] += 1
        else:
            out.append([l, 1])
    return " ".join(l if n == 1 else "%sx%d" % (l, n) for l, n in out)


def rx_term(sid):
    """the RX's terminators heard since boot (`dmr2 stat`'s lc77 census, term=) — None if unreadable"""
    m = re.search(r"\bterm=(\d+)", B.mon(sid, "dmr2 stat", read_secs=10) or "")
    return int(m.group(1)) if m else None


def run(ctx, args):
    # pwr= sets the TX radio's LIVE level for the run (`rf pwr <name>`, echo-checked), as audiotest / oracleeye do.
    # txapc= is only a CEILING on the DAC (min(level, cap)), so it cannot raise a radio above its channel's saved
    # level; pwr= can. The level is that radio's own per-frequency CALIBRATION (the same name is the same power on
    # every band and radio). No restore here: benchctl journals the first power write and the teardown's restore_pwr
    # hands the radio back on its channel's SAVED Tx Power.
    pwr = args.get("pwr")
    if pwr:
        if pwr not in C.CAL_LEVELS:
            ctx.log("  ⛔ VOID: pwr=%s is not a level name (%s)" % (pwr, "|".join(C.CAL_LEVELS)))
            return 1
        r = " ".join((B.mon(B.TX_ID, "rf pwr %s" % pwr, read_secs=8) or "").split())
        if ("TX power level=%s " % pwr) not in (r + " "):
            ctx.log("  ⛔ VOID: %s did not confirm `rf pwr %s` (%s)" % (B.TX_ID, pwr, r[:100] or "<no reply>"))
            return 1
        ctx.log("  TX %s live level -> %s (its calibrated %s; restored to the saved level at teardown)" % (B.TX_ID, pwr, pwr))
    # txapc= caps the TX radio's APC for the run (C.txapc_cap: vlow|low|..|link|raw hex; '' = none, the radio's own
    # level) and restores it after, whatever happens: the ONE shared implementation, as qualify uses.
    ok_, applied = C.txapc_cap(ctx, args.get("txapc", ""))
    if not ok_:
        return 1
    try:
        return _run_body(ctx, args)
    finally:
        if applied:
            C.txapc_restore(ctx)


HACKRF_WINDOW_S = 60   # hackrf=1's IQ (8 MB/s, loaded whole as float32 by burst_timing.py) fits the lab's RAM at 60 s


def window_secs(args, interlock_s):
    """The run's TX hold. With hackrf=1 up to 60 s: a two-band slow-FH over needs several 8 s dwells to cross
    VHF->UHF more than once, and that 60 s is the HackRF's IQ budget, a measurement window, not a key-down cap
    (check_keydown_caps RECIPE_WINDOW_MAX_S). Without hackrf=1 nothing is recorded, so the hold may run to the PA
    interlock less 5 s (as vbert): burst FH is tested with SUSTAINED overs (at least 240 s; a U+V dropout appears
    only after 2 min or more)."""
    return min(int(args.get("secs", "14")), HACKRF_WINDOW_S if args.get("hackrf") == "1" else interlock_s - 5)


def _run_body(ctx, args):
    secs  = window_secs(args, B.PA_INTERLOCK_S)
    base  = args.get("base", "440000")
    # rxpad: the RX starts ~5 s before the TX keys and listens rxwin=secs+rxpad total, so rxpad=6 gives a ~5 s
    # pre-roll + secs keydown + ~1 s tail, the CALL window. A longer pad leaves the RX decoding seconds of
    # post-keydown IDLE (no carrier: the SCT delivers noise/filler that can NEVER sync), which inflates sf_total and
    # the muted/foreign counts and understates kp/locked_frac (14 vs 6: kp 32%→43%, locked_frac 50%→72%, mi_win
    # UNCHANGED at 29; the tail adds only junk, not real content).
    rxpad = int(args.get("rxpad", "6"))
    mode  = args.get("mode", "transport")   # transport = L3/L4 (txpat 4); kp = L6 decrypt-correctness (txpat 5)
    txmode = "5" if mode == "kp" else "4"

    # fixed channel, no hop, on both, unless this is an FH arm
    bfh = args.get("bfh"); fh = args.get("fh") == "1" or bool(bfh)
    for sid in (B.TX_ID, B.RX_ID):
        B.mon(sid, "hop clear", read_secs=6)
        B.mon(sid, "rf freq %s" % base, read_secs=10)
        if fh:
            if args.get("plan"):
                # a multi-range plan (VHF + UHF): `plan clear`, then one `plan add` per range, each confirmed
                B.mon(sid, "plan clear", read_secs=6)
                for rng in args["plan"].split("/"):
                    parts = rng.split(",")
                    if len(parts) != 3:
                        ctx.log("  ⛔ VOID: plan range %r is not <base_kHz>,<step_Hz>,<count>" % rng)
                        return 1
                    r = " ".join((B.mon(sid, "plan add %s %s %s" % tuple(parts), read_secs=8) or "").split())
                    if "added as slot" not in r:
                        ctx.log("  ⛔ VOID: %s refused `plan add %s` (%s)" % (sid, " ".join(parts), r[:120] or "<no reply>"))
                        return 1
                if not C.plan_local(ctx, sid, ["plan clear"]):   # #111: a paired master holds its edit as a draft
                    return 1
                pl = " ".join((B.mon(sid, "plan", read_secs=8) or "").split())
                m = re.search(r"hopset N=(\d+)\s+(\w+).*?digest=([0-9a-f]+)", pl)
                ctx.log("  %s plan: %s" % ("TX" if sid == B.TX_ID else "RX",
                                            ("N=%s %s digest=%s" % m.groups()) if m else pl[:160]))
            else:
                hs = (args.get("hopset") or "%s,25000,8" % base).split(",")
                B.mon(sid, "hop range %s %s %s" % tuple(hs), read_secs=8)
            B.mon(sid, "hop on", read_secs=6)
            if bfh == "chan":                        # no override: the CHANNEL's Burst FH drives the engine
                B.mon(sid, "hop burst chan", read_secs=6)
            else:
                B.mon(sid, "hop burst %s" % ("on" if bfh else "off"), read_secs=6)
            if bfh and bfh != "chan":
                B.mon(sid, "hop burst every %s" % bfh, read_secs=6)
            if bfh:
                B.mon(sid, "hop burst conceal %s" % ("on" if args.get("conceal") == "1" else "off"), read_secs=6)
            st = B.mon(sid, "hop burst", read_secs=6) or ""
            ctx.log("  %s %s" % ("TX" if sid == B.TX_ID else "RX", " ".join(st.split())[:220]))
    # the txapc=link cap must be checked AFTER this block chose what the TX radio transmits on (the bench channel, a
    # hop range, a multi-range plan): a link level holds only on the frequencies it was measured on. (C is the module's
    # import: a local `import _common as C` here would make C local to the whole function and unbound above it.)
    if not C.link_check(ctx):
        ctx.log("  ⛔ VOID: txapc=link is not measured for this run's hop set — pass a calibrated level (txapc=vlow)")
        return 1

    # TX-eye A/B: rf vcocal 0 = SKIP the per-key VCO cal + relock on the tx_on edge (the eye fix: it removes the
    # reference-node pull that crushes the +inner); 1 = per-key cal (control). TX-only (the transmitter's
    # modulation). Judge on relayed>0 (carrier alive) + kp-per-byte[4].
    if args.get("txvcocal") is not None:
        # as txcarrier: the set is CONFIRMED; a refused value (`on`, `2`) leaves the radio on its previous setting,
        # and the run must not be scored as that A/B arm
        vr = B.mon(B.TX_ID, "rf vcocal %s" % args.get("txvcocal"), read_secs=6) or ""
        if "REFUSED" in vr or "bad" in vr or not vr.strip():
            ctx.log("  ⛔ VOID: `rf vcocal %s` was not accepted (%s)" % (args.get("txvcocal"), " ".join(vr.split())[:80] or "no reply"))
            return 1
    # arm the probe. transport (txpat 4): sequenced pattern, RX byte-checks delivery. kp (txpat 5): KNOWN
    # plaintext PRE-crypt, RX DECRYPTS and checks the recovered bytes 0-4 (L6 decrypt-correctness).
    B.mon(B.TX_ID, "hw txpat %s" % txmode, read_secs=6)
    B.mon(B.RX_ID, "dmr2 patchk 1",        read_secs=6)
    # CONTROL (kp ctrl=1): give the RX a WRONG seed so decrypt CANNOT recover: kp_ok must collapse to
    # chance (~0.4%/byte). This proves a real-key kp_ok is decrypt, not artifact (R-P3).
    restore_rx = False
    if mode == "kp" and args.get("ctrl") == "1":
        ctx.log("  ── CONTROL: WRONG RX seed (decrypt must FAIL to recover) ──")
        B.mon(B.RX_ID, "hop seed deadbeefdeadbeefdeadbeefdeadbeefdeadbeefdeadbeefdeadbeefdeadbeef", read_secs=8)
        restore_rx = True

    if args.get("rxcap") == "1":                      # the RX's DELIVERED sub-frames, raw (first 256), for offline replay
        B.mon(B.RX_ID, "dmr2 rxcap 1", read_secs=6)
    if args.get("txlog") == "1":                      # the TX's AIRED sub-frames (post-crypt, `dmr2 rxcap tx`)
        B.mon(B.TX_ID, "dmr2 rxcap tx", read_secs=6)
    if args.get("rxtape") == "1":                     # the receiver's HPI wire from the call's 0x0C (C.save_rx_tape)
        B.mon(B.RX_ID, "sct tape rx", read_secs=8, idle_gap=4)
    elif args.get("rxtape") == "end":                 # the call's END: a wrap ring keeps the last bytes
        B.mon(B.RX_ID, "sct tape wrap", read_secs=8, idle_gap=4)
    rxwin = min(B.RX_LISTEN_MAX_S, secs + rxpad)
    box = {}
    # ENCRYPTED relay path (PM=0x02), NOT plain: `plain` relays the SCT's OWN vocoder AMBE, so the
    # injected txpat bytes never reach air. The MCU->air relay that carries our bytes is the encrypted
    # path (the one the stuck-at probe used). txpat overwrites the ciphertext post-crypt, so the KEY is
    # irrelevant to what is radiated, and the RX patchk reads the RAW delivered bytes BEFORE decrypt.
    def _rx(): box["rx"] = B.mon(B.RX_ID, "dmr2 rx d%d" % rxwin, read_secs=rxwin + 20, idle_gap=8.0) or ""
    ctx.log("")
    ctx.log("── L3/L4 TRANSPORT probe: TX sequenced known pattern (hw txpat 4, ENCRYPTED relay) → RX byte-check ──")
    ctx.log("  ⚠ KEYS THE PA (→ dummy load)")
    _term0 = rx_term(B.RX_ID) if args.get("hackrf") == "1" else None   # the RX's terminator count before the over
    th = threading.Thread(target=_rx, daemon=True); th.start()
    time.sleep(5.0)
    # hackrf=1: record the TX ON AIR and report every burst's channel (tools/burst_timing.py --channels):
    # the transmitter's real burst->channel sequence, independent of both radios, to align against its trace
    _hcap = None
    if args.get("hackrf") == "1":
        import subprocess as _sp
        _rate, _ifo = 4000000, 250000
        _iq = ctx.artifact("tx_air.iq")
        _lna, _vga = BL.gain_for(B.TX_ID)
        _hcap = C.hackrf_rx(ctx, ["toolbox", "run", "hackrf_transfer", "-r", _iq, "-f", str(int(base) * 1000 - _ifo), "-s", str(_rate),
                                  "-n", str(_rate * (secs + 3)), "-l", str(_lna), "-g", str(_vga), "-a", "0"], secs + 40,
                            cwd=B.HOME, stdout=_sp.PIPE, stderr=_sp.STDOUT)   # run-owned
        time.sleep(1.0)
    box["tx"] = B.mon(B.TX_ID, "dmr2 tx d%d" % secs, read_secs=secs + 30, idle_gap=3.0) or ""
    if _hcap is not None:
        try:
            _hcap.wait(timeout=60)
        except Exception:
            ctx.procs.kill(_hcap)   # kills the process group and the in-container capture
        _hs = (args.get("hopset") or "%s,25000,8" % base).split(",")
        _r = _sp.run(["toolbox", "run", "python3", "burst_timing.py", _iq, "--rate", "4e6", "--ifo", "250000",
                      "--channels", _hs[1], "--nch", _hs[2]],
                     cwd=B.HOME, capture_output=True, text=True, timeout=900)
        open(ctx.artifact("air_channels.txt"), "w").write((_r.stdout or "") + (_r.stderr or ""))
        ctx.log("  AIR: %s (per-burst channels -> air_channels.txt)" % ((_r.stdout or "").splitlines() or ["?"])[0])
        # WHAT AIRED, BURST BY BURST: de-hop (each burst mixed from its own channel to the home one, a split burst
        # through both halves) -> the validated gr_demod -> dsd-fme chain. A fixed over goes through it unchanged (control).
        _dh, _wav = ctx.artifact("tx_air_dehop.iq"), ctx.artifact("tx_air_dehop.wav")
        _r1 = _sp.run(["toolbox", "run", "python3", "burst_timing.py", _iq, "--rate", "4e6", "--ifo", "250000",
                       "--channels", _hs[1], "--nch", _hs[2], "--dehop", _dh],
                      cwd=B.HOME, capture_output=True, text=True, timeout=900)
        _r2 = _sp.run(["toolbox", "run", "python3", "gr_demod.py", _dh, _wav, "--rate", "4e6", "--bw", "7000", "--sym", "4800",
                       "--if-offset", "250000"], cwd=B.HOME, capture_output=True, text=True, timeout=900)
        _r3 = _sp.run(["toolbox", "run", "dsd-fme", "-fs", "-Z", "-i", _wav, "-o", "/dev/null"],
                      cwd=B.HOME, capture_output=True, text=True, timeout=900)
        _dsd = (_r3.stdout or "") + (_r3.stderr or "")
        open(ctx.artifact("air_dsd.txt"), "w").write(_dsd)
        _lab, _ambe, _verdict = air_labels(_dsd)
        if _r1.returncode or _r2.returncode:
            ctx.log("  ⚠ AIR DECODE did not run (dehop rc=%s, gr_demod rc=%s): %s" % (_r1.returncode, _r2.returncode,
                    " | ".join(((_r1.stderr or "") + (_r2.stderr or "")).strip().splitlines()[-2:])[:200]))
        ctx.log("  AIR DECODE (de-hopped, dsd-fme -> air_dsd.txt): %s · AMBE frames %d · %s"
                % (squash(_lab)[-300:] or "(no sync lines)", _ambe, _verdict))
        for f in (_iq, _dh, _wav):
            try:
                os.remove(f)
            except OSError:
                pass
    th.join(timeout=rxwin + 30)
    if _term0 is not None:
        _term1 = rx_term(B.RX_ID)
        ctx.log("  RX terminators heard (term= since boot): %s -> %s  (%s this over)"
                % (_term0, _term1, "+%d" % (_term1 - _term0) if _term1 is not None else "?"))

    if args.get("rxtape") == "1":
        C.save_rx_tape(ctx, "rx_tape.txt")
    elif args.get("rxtape") == "end":                 # what the baseband said as the call ended
        C.save_rx_tape(ctx, "rx_tape_end.txt", label="end (wrap: the LAST bytes)")
        win = end_window(C.tape_frame_lines(open(ctx.artifact("rx_tape_end.txt")).read()))
        if win is None:
            ctx.log("  ⛔ rx tape end: no voice delivery in the ring — it cannot show this over's end (VOID for that question)")
        else:
            ctx.log("  rx tape end (the baseband's frames %d ms before .. %d ms after the LAST voice delivery):" % (END_BEFORE_MS, END_AFTER_MS))
            for ln in win:
                ctx.log("      " + ln)
    # what the burst engine did on each side (counters are since boot: read the delta across runs)
    if fh:
        for sid in (B.TX_ID, B.RX_ID):
            st = B.mon(sid, "hop burst", read_secs=6) or ""
            ctx.log("  %s after: %s" % ("TX" if sid == B.TX_ID else "RX", " ".join(st.split())[:260]))
            if sid == B.RX_ID:
                # the RX's per-channel decode counts (`hop quality`, since this run's `hop range` armed the set), read
                # BEFORE the `hop clear` below resets them: the independent truth a HackRF per-burst channel
                # classification (hackrf=1, air_channels.txt) is checked against: the same channels, same proportions.
                q = B.mon(sid, "hop quality", read_secs=8) or ""
                open(ctx.artifact("hop_quality_rx.txt"), "w").write(q)
                ctx.log("  RX hop quality: %s" % " ".join(l.strip() for l in q.splitlines() if l.strip().startswith("ch"))[:300])
                if args.get("hackrf") == "1" and os.path.exists(ctx.artifact("air_channels.txt")):
                    ctx.log("  AIR vs RX per channel: %s" % air_vs_rx(open(ctx.artifact("air_channels.txt")).read(), q))
            B.mon(sid, "hop burst chan", read_secs=6)     # drop the bench override: the channel's Burst FH again
            B.mon(sid, "hop clear", read_secs=6)
            B.mon(sid, "rf freq %s" % base, read_secs=10)
    if args.get("rxcap") == "1":
        _d = B.mon(B.RX_ID, "dmr2 rxcap dump", read_secs=20, idle_gap=6.0) or ""
        B.mon(B.RX_ID, "dmr2 rxcap 0", read_secs=6)
        open(ctx.artifact("rxcap.txt"), "w").write(_d)
        ctx.log("  rxcap: %d records -> rxcap.txt" % sum(1 for l in _d.splitlines() if re.match(r"RXCAP \d+:", l)))
    if args.get("txlog") == "1":
        # what the TX AIRED vs what the RX was HANDED: the same ciphertext bits on both ends means the air
        # path carried them and the fault is the decrypt; different bits means RF (tools/refber.py aligner, carried BER).
        import refber as RB
        _t = B.mon(B.TX_ID, "dmr2 rxcap dump", read_secs=20, idle_gap=6.0) or ""
        B.mon(B.TX_ID, "dmr2 rxcap 0", read_secs=6)
        open(ctx.artifact("txlog.txt"), "w").write(_t)
        _tx = RB.parse_rxcap(_t)
        _rx = RB.parse_rxcap(open(ctx.artifact("rxcap.txt")).read()) if args.get("rxcap") == "1" else []
        if _tx and _rx:
            _s = RB.score(_rx, _tx)
            ctx.log("  AIR vs DELIVERED (txlog %d, rxcap %d): aligned %d unaligned %d · carried BER %s (%d/%d)"
                    % (len(_tx), len(_rx), _s["aligned"], _s["unaligned"],
                       "%.2e" % (_s["cerr"] / _s["cbits"]) if _s["cbits"] else "?", _s["cerr"], _s["cbits"]))
        else:
            ctx.log("  AIR vs DELIVERED: no comparison (txlog %d frames, rxcap %d — rxcap=1 needed)" % (len(_tx), len(_rx)))
    # RESTORE the diagnostics off, whatever happened
    B.mon(B.TX_ID, "hw txpat 0",   read_secs=6)
    B.mon(B.RX_ID, "dmr2 patchk 0", read_secs=6)
    if restore_rx:
        ctx.log("  ── restoring RX seed to the provisioned value ──")
        B.mon(B.RX_ID, "hop seed stored", read_secs=8)

    rx = box.get("rx", ""); tx = box.get("tx", "")
    # the receiver's WHOLE listen output, kept: the log above keeps only the lines its regexes pick, and a per-time
    # instrument is read from the artifact, never from run.log
    open(ctx.artifact("rx_listen.txt"), "w").write(rx)
    rm = RELAY.search(tx); relayed = int(rm.group(1)) if rm else 0
    ctx.log("  TX relayed=%d" % relayed)
    for ln in tx.splitlines():   # confirm the pattern was actually INJECTED (txpat-seq>0) + the mode print
        if re.search(r"txpat-seq|relay payload|delivered=", ln):
            ctx.log("    tx| %s" % ln.strip()[:140])
    for ln in rx.splitlines():
        # transport/decrypt-correct (L3/L4/L6) + the decrypt & acquisition-attribution epilogue (L5):
        # `decrypt:` (matched/muted/synced/desyncs), `acquire:` (pi_anchors/pi_gaveup/held head),
        # `mi_ehist` (byte-8 quality), and the PI bootstrap (pi-seen/pi-seeds).
        if re.search(r"transport:|rx-delivered|got\[|exp\(seq|decrypt-correct|kp-per-byte|kp-raw|err34|kp-ber|bitcnt|decrypt:|acquire:|mi_ehist|pi-seen|pi-seeds", ln):
            ctx.log("    raw| %s" % ln.strip()[:200])

    # ── L6 decrypt-CORRECTNESS (mode=kp, TX hw txpat 5): did the RX RECOVER the sender's plaintext? ──
    if mode == "kp":
        k = KP.search(rx)
        if not k:
            ctx.log("  ⇒ CHECK — no decrypt-correct line (RX never decrypted a sub-frame? key/lock?)")
            ctx.record(kind="txtransport_kp", relayed=relayed, rx_answered=bool(rx), sub_frames=0)
            return 1
        kp_ok, kp_sf, kp_b, kp_bt = (int(k.group(i)) for i in range(1, 5))
        okpct = (100.0 * kp_ok / kp_sf) if kp_sf else 0.0
        bytepct = (100.0 * kp_b / kp_bt) if kp_bt else 0.0
        ctx.log("  DECRYPT-CORRECT: %d/%d sub-frames bytes0-4 EXACT (%.1f%%);  survivor-bytes %d/%d (%.1f%%)"
                % (kp_ok, kp_sf, okpct, kp_b, kp_bt, bytepct))
        # a WRONG-key/failed decrypt recovers bytes 0-4 at chance (~1/256 per byte ≈ 0%); a working decrypt
        # recovers them ~100% on locked sub-frames. Threshold well above chance and below perfect.
        ok = (kp_sf > 0 and okpct >= 50.0)
        verdict = ("PASS — decrypt RECOVERS the sender's plaintext (%.0f%% of locked sub-frames bit-exact on bytes0-4)" % okpct) if ok \
                  else ("CHECK — low decrypt recovery %.0f%% (%d/%d) — decrypt not locking/correct" % (okpct, kp_ok, kp_sf))
        ctx.log(""); ctx.log("  ⇒ L6 (decrypt correctness): %s" % verdict)

        # ── L5 ACQUISITION + LOCK-RETENTION (same run, the decrypt:/acquire: epilogue). Separate axis from
        # L6 correctness: L6 asks "is a LOCKED sub-frame decrypted right?"; L5 asks "how MUCH of the call is
        # locked, and does it STAY locked?". v3: a sub-frame is released decrypted ONLY while locked (or recovered
        # from the held head), so locked_frac = matched/sf_total.
        d = DECRYPT.search(rx); a = ACQUIRE.search(rx)
        if d and a:
            matched, muted, sftot, synced, resyncs, desyncs = (int(d.group(i)) for i in range(1, 7))
            pi_anchors, pi_gaveup = int(a.group(1)), int(a.group(2))
            lockfrac = min(100.0, 100.0 * matched / sftot) if sftot else 0.0
            acquired = (synced > 0 or pi_anchors > 0 or matched > 0)
            l5_ok = (acquired and lockfrac >= 80.0 and desyncs <= 1)
            ctx.log("  L5 acquire/lock: locked_frac=%.0f%% (%d/%d sf)  desyncs=%d resyncs=%d pi_anchors=%d pi_gaveup=%d"
                    "  matched=%d muted=%d" % (lockfrac, matched, sftot, desyncs, resyncs, pi_anchors, pi_gaveup, matched, muted))
            l5v = ("PASS — RX acquires and HOLDS lock (%.0f%% of the call, desyncs=%d)" % (lockfrac, desyncs)) if l5_ok \
                  else ("CHECK — lock coverage %.0f%%, desyncs=%d — mid-call re-lock is the gap" % (lockfrac, desyncs))
            ctx.log("  ⇒ L5 (acquisition + lock-retention): %s" % l5v)
            ctx.record(kind="txtransport_l5", relayed=relayed, rx_answered=True,
                       lockfrac=round(lockfrac, 1), desyncs=desyncs, resyncs=resyncs, pi_gaveup=pi_gaveup,
                       pi_anchors=pi_anchors, matched=matched, kp_ok=kp_ok, kp_sf=kp_sf, sub_frames=kp_ok)
        else:
            ctx.log("  ⇒ L5: no decrypt:/acquire: epilogue found (RX build without the counters?)")
        ctx.record(kind="txtransport_kp", relayed=relayed, rx_answered=True, sub_frames=kp_ok)
        return 0 if ok else 1

    m = TRANSPORT.search(rx)
    if not m:
        ctx.log("  ⇒ CHECK — no transport line (RX delivered nothing, or patchk not armed)")
        ctx.record(kind="txtransport", relayed=relayed, rx_answered=bool(rx), sub_frames=0)
        return 1
    sf, exact, drop, dup, reorder, foreign, byteerr = (int(m.group(i)) for i in range(1, 8))
    ctx.log("  TRANSPORT: sf=%d exact=%d drop=%d dup=%d reorder=%d foreign=%d byteerr=%d"
            % (sf, exact, drop, dup, reorder, foreign, byteerr))
    # The verdict is the ORDERING + LOSS of the ALIGNED stream (frames that validated on bytes 0,1,2),
    # measured from the byte-8-low seq. `foreign` = frames that are NOT our pattern — dominated by the RX
    # listening PAST the keydown (idle/noise delivery) + head-of-call — so it is reported as CONTEXT, not a
    # transport fault. `exact` = aligned frames; the aligned stream size = exact+drop. `byteerr` counts only
    # the 3 pass-through survivor bytes (0,1,2); bytes 3-7 are SCT-transformed on delivery and excluded.
    aligned = exact + drop
    droppct = (100.0 * drop / aligned) if aligned else 0.0
    ordered = (dup == 0 and reorder == 0)
    low_loss = (aligned > 0 and droppct < 10.0)
    ok = ordered and low_loss
    ctx.log("  aligned stream: exact=%d drop=%d (%.1f%%)  dup=%d reorder=%d   | foreign(non-keyed/head)=%d byteerr=%d"
            % (exact, drop, droppct, dup, reorder, foreign, byteerr))
    if not aligned:
        verdict = "CHECK — no aligned pattern frames (TX pattern not reaching RX?)"
    elif ok:
        verdict = "PASS — transport well-ordered (0 dup, 0 reorder) with %.1f%% sub-frame drop; payload+MI survive" % droppct
    elif not ordered:
        verdict = "FAIL — transport re-orders/dups (dup=%d reorder=%d) — shifts the free-running index" % (dup, reorder)
    else:
        verdict = "CHECK — high sub-frame drop %.1f%% (%d/%d) — real loss that stresses the self-sync index" % (droppct, drop, aligned)
    ctx.log("")
    ctx.log("  ⇒ %s" % verdict)
    ctx.record(kind="txtransport", relayed=relayed, rx_answered=True, sub_frames=sf)
    return 0 if ok else 1


END_BEFORE_MS, END_AFTER_MS = 400, 700   # rxtape=end: the window around the last voice delivery


def end_window(lines, before=END_BEFORE_MS, after=END_AFTER_MS):
    """The frames around a call's END: from `before` ms ahead of the LAST voice delivery (`I 20:01` carrying a
    payload, the CHAN_D voice record; the 1-byte `I 20:01 00` is not one) to `after` ms past it — the last voice, the terminator's
    report or its absence, the SCT's end events. lines = _common.tape_frame_lines() output, [(ms, text)]. None = no voice delivery
    in the tape (it cannot show an end). Pure; _selftest."""
    import re as _re
    last = None
    for ms, ln in lines:
        m = _re.search(r" I 20:01 ([0-9a-f]+)\s*$", ln)
        if m and len(m.group(1)) >= 8:
            last = ms
    if last is None:
        return None
    return [ln for ms, ln in lines if last - before <= ms <= last + after]


def _selftest():
    """R-C3: air_vs_rx must score the classifier HIGH when it names the channels the RX decoded on, and near ZERO when
    it names other channels (scattered, or off by one: the shape a mislabelled raster gives), and refuse an empty
    capture. air_labels must find a terminator only AFTER the voice."""
    q = ("hop quality (voice frames/decoded per channel ...):\n  ch1  440000 kHz  120/118  98%\n  ch2  440025 kHz  0/0\n"
         "  ch4  440075 kHz  130/127  97%\n  ch7  440150 kHz  100/99  99%\n  ch8  440175 kHz  0/0\n")
    mk = lambda seq: "bursts on air: %d\n" % len(seq) + "".join("CH %d.0 27.5 %d %d\n" % (i * 60, c, c) for i, c in enumerate(seq))
    ov = lambda r: float(re.match(r"overlap ([0-9.]+)", r).group(1)) if r.startswith("overlap") else None
    cases = [("match", mk([0, 0, 3, 3, 6, 6]), lambda v: v is not None and v >= 0.90),
             ("scattered", mk([1, 5, 2, 7, 4, 1]), lambda v: v is not None and v <= 0.10),
             ("off by one", mk([1, 1, 4, 4, 7, 7]), lambda v: v is not None and v <= 0.10),
             ("empty capture", "bursts on air: 0\n", lambda v: v is None)]
    bad = [n for n, air, want in cases if not want(ov(air_vs_rx(air, q)))]
    # air_labels: a TLC after the last voice = the terminator aired; a control message's TLC BEFORE the call does not
    # count; no voice at all is its own answer. Lines as dsd-fme prints them (ANSI colour included).
    hd = "15:08:06 Sync: +DMR MS/DM MODE/MONO | Color Code=01 | %s \x1b[32m\n"
    am = " AMBE 74E34AA6E76E80 err = [0] [0] \n" * 3
    call = hd % "VLC" + hd % "PI" + (hd % "VC*" + am * 6) * 2
    lcases = [("terminator aired", call + hd % "TLC", "terminator after the voice", 2 * 18),
              ("no terminator", call, "no terminator after the voice", 2 * 18),
              ("control TLC before the call only", hd % "TLC" + call, "no terminator after the voice", 2 * 18),
              ("no voice", hd % "VLC" + hd % "TLC", "no voice decoded", 0)]
    for n, txt, want, nambe in lcases:
        lab, ambe, v = air_labels(txt)
        if v != want or ambe != nambe:
            bad.append("air_labels %s: %r ambe=%d" % (n, v, ambe))
    if squash(["VLC", "VLC", "PI", "VC*", "VC*", "TLC"]) != "VLCx2 PI VC*x2 TLC":
        bad.append("squash")
    # the window: the HackRF's 60 s only binds a recorded run; a sustained 240 s over runs whole without one, and
    # nothing reaches the interlock
    for a, want in (({"secs": "240"}, 240), ({"secs": "240", "hackrf": "1"}, 60), ({"secs": "400"}, 295),
                    ({}, 14), ({"secs": "30", "hackrf": "1"}, 30)):
        if window_secs(a, 300) != want:
            bad.append("window_secs %r = %r, want %r" % (a, window_secs(a, 300), want))
    # end_window: anchored on the LAST payload-carrying delivery, not a 1-byte `20:01 00` after it; the window
    # holds the frames around it and nothing far before; a tape with no voice delivery is None (not an empty, "quiet" end)
    fl = lambda ms, t: (ms, "%8.1f ms %s" % (ms, t))
    tl = [fl(100.0, "I 20:01 1bd1574cddbd993d62043f1d"), fl(1000.0, "I 20:01 1b0ebe0d75435e7b3503f6a5"),
          fl(1100.0, "I 30:77 0143020000"), fl(1240.0, "I 30:1b 0d"), fl(1950.0, "I 20:01 00"), fl(3000.0, "I 30:1b 0c")]
    w = end_window(tl)                               # a 1-byte 20:01 950 ms after the end must not move the anchor off the voice
    if not w or "1b0ebe0d" not in w[0] or not any("30:1b 0d" in x for x in w) or any("1bd1574c" in x or "30:1b 0c" in x for x in w):
        bad.append("end_window anchor/window: %r" % (w,))
    if end_window([fl(5.0, "I 20:01 00"), fl(9.0, "I 30:1b 0d")]) is not None:
        bad.append("end_window: a tape with no voice delivery must be None")
    print("txtransport selftest:", "PASSED" if not bad else "FAILED %s" % bad)
    return 1 if bad else 0


if __name__ == "__main__":
    if "--selftest" in sys.argv:
        sys.exit(_selftest())

"""dmr2rx — the CLEAN DMR driver end-to-end: one radio keys with `dmr2 tx`, the other decrypts with
`dmr2 rx`. This is the both-radio proof of the rebuilt RX loop (mode_dmr.inc.c dmr_drv_rx_run).

Why its own recipe (not one_call/oracle_prefill): oracle_prefill carries ~30 commands that configure the LEGACY
aes_rx_run (rxstockarm, rxc, rxtrust, rxpump …). The clean `dmr2 rx` driver is self-contained (enter (guarded HUNT
arm) + a symmetric decrypt loop + leave) and shares the fixed loopback session (seed/slot, nonce=0xA1B2C3D4) with
`dmr2 tx` by construction, so NONE of those knobs apply. What it does reuse is the prep a skipped-prep run shows is
essential (rf full / rf freq / sct ensure), applied to BOTH radios, so the RX is genuinely tuned.

HOW. Thread the RX radio in `dmr2 rx d<rxwin>` (self-arms, then listens); once it has had time to arm,
key the TX radio with `dmr2 tx d<secs>`; join and read each side's telemetry.

PASS CRITERION: rx-decoded > 0 — the RX driver received delivered AMBE (rx-delivered) AND ran the
symmetric decrypt + re-inject on it. relayed (TX health) is reported alongside so a dead TX is never
misread as an RX VOID (an absent reading is not a zero, R-M1).

Encrypted, into the dummy load. At most 30 s PA-hot on the TX radio.
Args: secs=10 (TX key-down), rxpad=12 (extra RX-window seconds over secs, for arm + settle),
      pre=/txpre= mon command(s) on the RX / TX radio before the call; several separated by ';'
               (e.g. a two-band FH plan: pre='plan clear;plan add 440000 25000 1;plan add 145500 25000 1;hop on';
               a `plan` edit is followed by `plan local` there: the paired master holds it as a draft otherwise, #111)
      plain=1 (BOTH ends unencrypted — isolates dmr_ambe_crypt49 from the RX delivery failure)
      hackrf=1 ALSO capture the TX on air with the HackRF and report its burst timing + where any
               retune excursion lands (tools/burst_timing.py); hackoff=<Hz> excursion offset (default 1000000),
               freq=<kHz> channel (default 440000)
      rxcap=1 capture the RX radio's DELIVERED sub-frames raw (`dmr2 rxcap`, first 256) into
               rxcap.txt, with each record's tick + hop tag, for tools/rxcap_damage.py (which bits a retune damages)
      recover=1 (force `sct boot 0` once)  audiorx=1 (stopaudio=1) / extx=1 (preponly=1 / listenonly=1): the sanity arms
      tape=1 (capture the RX radio's SCT arm wire)
"""
import os, re, sys, threading, time

# THE FH REPORT SELECTOR: one list. Every line the firmware's frequency-hop summary prints must be matched by one of
# these keys, or it never leaves rx.txt. check_fh_report.py fails the build if the firmware grows a line this misses.
FH_REPORT_KEYS = ("FH-v3:", "FH band:", "FH cross-band:", "PLL:", "re-acquisition:", "delivered-on", "FH band-change:", "PLL(TX):")

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import _common as C  # HOME/parity, and plan_local (#111); orchestration is local by design

RX_REQUIRED = True


def run(ctx, args):
    import benchctl as B
    import benchlib as BL
    secs = int(args.get("secs", "10"))
    # DERIVED, never a literal: B.KEYDOWN_MAX_S is the mirror of the firmware's ONE constant
    # MP_PA_INTERLOCK_S and is gated against it by check_keydown_caps.py (R-B2).
    if secs > B.KEYDOWN_MAX_S:
        secs = B.KEYDOWN_MAX_S
    rxpad = int(args.get("rxpad", "12"))
    # derived: the listen must OUTLAST arm + the whole key-down, or a long key is measured through a short window
    rxwin = min(B.RX_LISTEN_MAX_S, secs + rxpad)

    # ── prep BOTH radios. `rf keydown` gets the derived cap (B.KEYDOWN_CAP_MS, the interlock), so no default trips
    # mid-call. SCT load: `sct ensure` is load-once (it will not clear a hung bank); recover=1 forces `sct boot 0`
    # (full reload) ONE time to recover a wedged SCT. Do not leave it on: repeated forced reloads hang the SCT. ──
    recover = args.get("recover")     # 1 = force `sct boot 0` (full reload) on BOTH radios' SCT, once
    sct_cmd = "sct boot 0" if recover else "sct ensure 0"

    # ── ANALOG sanity test: put the RX radio in analog FM RX (`audio rx`), then a person keys analog FM on 440.000
    # and LISTENS. RSSI jump = RF path healthy; audible FM = demod->codec->SCT->DAC path healthy => the DMR failure is
    # purely the 4FSK/digital config. The recipe keys nothing in this arm. ──
    if args.get("audiorx"):
        import time as _t
        # stopaudio: just stop the reactive loop (cleanup after the USB-unplug listen test).
        if args.get("stopaudio"):
            r = B.mon(B.RX_ID, "audio rx 0", read_secs=8)
            ctx.log("  audio rx stopped -> %s" % " ".join((r or "").split())[:60])
            ctx.record(rx_required=False, kind="dmr2rx-audiorx-stop", relayed=1, sub_frames=0, rx_answered=True)
            return 0
        hold = min(60, int(args.get("hold", "30")))
        ctx.log("── ANALOG sanity: prep RX + `audio rx`, then YOU key analog FM on 440.000 and listen ──")
        for c, rs in [("rf full", 25), ("rf freq 440000", 12), ("rf pwr low", 8)]:
            r = B.mon(B.RX_ID, c, read_secs=rs)
            ctx.log("  RX %-14s -> %s" % (c, " ".join((r or "").split())[:60]))
        ar = B.mon(B.RX_ID, "audio rx", read_secs=30, idle_gap=6.0) or ""
        for ln in ar.splitlines():
            if re.search(r"RSSI|PLL|INIT|verify|OK|reactive", ln): ctx.log("    " + " ".join(ln.split())[:90])
        # arm: leave audio rx running so the radio can be UNPLUGGED from USB (which enables the speaker), analog FM
        # keyed and LISTENED to, then USB replugged. No poll/stop here: stopaudio cleans up afterwards.
        if args.get("arm"):
            ctx.log("")
            ctx.log(">>> audio rx ARMED. Now, at the RX radio: UNPLUG USB -> key analog FM 440.000 + LISTEN")
            ctx.log("    -> replug USB. With USB out the speaker is live. Then tell me what you heard.")
            ctx.record(rx_required=False, kind="dmr2rx-audiorx-arm", relayed=1, sub_frames=0, rx_answered=True)
            return 0

        def _rssi():
            r = B.mon(B.RX_ID, "rf r 1b", read_secs=6) or ""
            m = re.search(r"1b\s*=\s*([0-9a-fA-F]{4})", r) or re.search(r"([0-9a-fA-F]{4})", r)
            return m.group(1) if m else "?"
        base = _rssi()
        ctx.log("")
        ctx.log(">>> KEY ANALOG FM ON 440.000 MHz NOW, HOLD ~%ds, AND LISTEN TO THE RX SPEAKER <<<" % hold)
        ctx.log("  baseline RSSI(0x1b)=%s" % base)
        trace = [base]
        for i in range(hold // 5):
            _t.sleep(5)
            r = _rssi(); trace.append(r)
            ctx.log("  +%02ds RSSI(0x1b)=%s" % ((i + 1) * 5, r))
        ctx.log("")
        ctx.log("  RSSI trace: %s" % " ".join(trace))
        ctx.log("  ⇒ RSSI RISE during your key = RF reception OK. Tell me if you HEARD the FM audio")
        ctx.log("     (that confirms the demod->codec->SCT->DAC path, isolating DMR to the 4FSK config).")
        B.mon(B.RX_ID, "audio rx 0", read_secs=8)   # stop the reactive loop
        ctx.record(rx_required=False, kind="dmr2rx-audiorx", relayed=1, sub_frames=0, rx_answered=True)
        return 0

    # ── EXTERNAL-TX bisection: a person keys a known-good DMR radio; the recipe ONLY listens on the RX radio (no TX
    # from us). Isolates "the RX can't sync anything" (fault = the RX analog path) from "the RX can't sync OUR TX"
    # (fault = the TX signal). Verdict = vsync>0 / rx-delivered>0 on the reference. ──
    # plain also applies to the EXTERNAL-TX reference test: if the reference is a PLAIN DMR radio, the RX must not
    # run its decrypt over cleartext AMBE. Delivery is upstream of decrypt either way, but matching the mode keeps
    # the census honest.
    pl = " plain" if args.get("plain") else ""
    if args.get("extx"):
        # Decoupled to solve coordination: `preponly=1` does the slow prep (nobody needed, no keying); `listenonly=1`
        # does just the enter+listen (the reference key is held through it). Run preponly first, say GO, then run
        # listenonly, so the tight window is only the listen, which the reference is keyed into and HELD.
        listen = min(60, int(args.get("listen", "25")))
        preponly = args.get("preponly")
        listenonly = args.get("listenonly")
        if not listenonly:
            ctx.log("── EXTERNAL-TX: prep RX (rf + SCT); no keying yet ──")
            for c, rs in [("rf full", 25), ("rf freq 440000", 12), ("rf pwr low", 8),
                          ("rf keydown %d" % B.KEYDOWN_CAP_MS, 8), (sct_cmd, 35)]:
                r = B.mon(B.RX_ID, c, read_secs=rs)
                ctx.log("  RX %-16s -> %s" % (c, " ".join((r or "").split())[:64]))
            ctx.log("  ✅ RX prepped and tuned to 440.000 MHz — ready for the reference signal.")
        if preponly:
            ctx.record(rx_required=False, kind="dmr2rx-extx-prep", relayed=1, sub_frames=0, rx_answered=True)
            return 0
        ctx.log("")
        ctx.log(">>> LISTENING — KEY THE REFERENCE DMR RADIO NOW (440.000 MHz, DMR simplex) AND HOLD <<<")
        # generous read: enter can take ~15-20s before the listen, then `listen`s of heartbeat, then the
        # census. read well past all of it so the final ev-hist line is captured (the last miss lost it).
        out = B.mon(B.RX_ID, "dmr2 rx d%d%s" % (listen, pl), read_secs=listen + 45, idle_gap=20.0) or ""
        o1 = " ".join(out.split())
        open(ctx.artifact("rx_extx.txt"), "w").write(out)

        def _x(pat):
            m = re.search(pat, o1)
            return int(m.group(1)) if m else None
        evn = _x(r"rx-events=(\d+)"); car = _x(r"0c\(carrier\)=(\d+)"); vs = _x(r"05\(vsync\)=(\d+)")
        ds = _x(r"04\(dsync\)=(\d+)"); fec = _x(r"01\(fec\)=(\d+)"); dlv = _x(r"rx-delivered=(\d+)\s+rx-decoded=")
        m = re.search(r"ev-hist:([^\r\n]*)", out); eh = m.group(1).strip() if m else "?"
        ctx.log("")
        ctx.log("  RX (external TX): rx-delivered=%s events total=%s carrier=%s vsync=%s dsync=%s fec=%s"
                % (dlv, evn, car, vs, ds, fec))
        ctx.log("  ev-hist: %s" % eh)
        if (vs or 0) > 0 or (dlv or 0) > 0:
            ctx.log("  ✅ RX SYNCED THE REFERENCE — our RX PATH WORKS; the fault is OUR TX signal.")
        elif (car or 0) > 0:
            ctx.log("  ⛔ RX saw carrier but did NOT sync the reference either — fault is OUR RX ANALOG PATH.")
        else:
            ctx.log("  ⚠ RX saw NO carrier — was the reference keyed on 440.000 MHz during the window?")
        ctx.record(rx_required=False, kind="dmr2rx-extx", relayed=1,
                   sub_frames=(dlv or 0), rx_answered=(evn is not None),
                   rx_vsync=(vs or 0), rx_delivered=(dlv or 0))
        return 0

    for who, sid in (("TX", B.TX_ID), ("RX", B.RX_ID)):
        ctx.log("── prep %s (%s) ──" % (who, sid))
        prep = [("rf full", 25), ("rf freq 440000", 12), ("rf pwr low", 8),
                ("rf keydown %d" % B.KEYDOWN_CAP_MS, 8), (sct_cmd, 35)]
        for c, rs in prep:
            r = B.mon(sid, c, read_secs=rs)
            ctx.log("  %s %-16s -> %s" % (who, c, " ".join((r or "").split())[:64]))

    # Establish the hop state every run; do not inherit it. `hop range` lives in RAM on the radio (hop_N() reads
    # g_range_count while g_hop_mode=1) and SURVIVES the end of a run, so a measurement taken after an FH run is STILL
    # HOPPING while reporting itself as a plain run (four "no-hop" runs scoring 219/219/405/333 read as RX
    # intermittency, against 470..483, spread 2.7%, once a reboot cleared it). A measurement must not depend on what
    # the previous one left behind: when this run does not ask for hopping, hopping is explicitly turned OFF on BOTH
    # radios, and either way the state actually in force is logged with the result.
    _want_hop = (args.get("pre", "") or "").startswith("hop") or \
                (args.get("txpre", "") or "").startswith("hop")
    if not _want_hop:
        for _nm, _sid in (("RX", B.RX_ID), ("TX", B.TX_ID)):
            _r = B.mon(_sid, "hop clear", read_secs=8) or ""
            ctx.log("  %s hop state: %s" % (_nm, " ".join(_r.split())[:60] or "(no reply)"))

    pre = args.get("pre")                  # optional mon command(s) on the RX radio before the arm; ';' separates several
    if pre:
        for _c in [c.strip() for c in pre.split(";") if c.strip()]:   # a two-band plan needs several commands
            r = B.mon(B.RX_ID, _c, read_secs=8)
            ctx.log("  RX pre: %s -> %s" % (_c, " ".join((r or "").split())[:80]))
        if not C.plan_local(ctx, B.RX_ID, [c.strip() for c in pre.split(";")]):   # #111: a master's edit is a draft
            return 1

    if args.get("rxcap", "0") not in ("0", ""):
        B.mon(B.RX_ID, "dmr2 rxcap 1", read_secs=6)    # re-arming clears the ring
        ctx.log("  RX rxcap armed (first %s delivered sub-frames, from the first carrier event)" % "256")
    box = {"rx": "", "tx": ""}
    # (pl is defined ABOVE, before the extx branch, so external-TX listens honour it too)
    # plain=1 runs BOTH ends with NO AES (`dmr2 tx|rx ... plain`). Against an ENCRYPTED TX, "SLOT_FOUND fires but
    # zero deliveries" cannot distinguish a broken RX from a TX whose voice bits are malformed by dmr_ambe_crypt49:
    # sync locks on the sync PATTERN, not the voice bits, so a wrong 49-bit crypt layout would look EXACTLY like it.
    # plain removes the crypt from both ends: if plain DELIVERS the crypt is implicated; if plain is ALSO empty, AMBE
    # content is exonerated and the fault is elsewhere.
    tape = args.get("tape")                # 1 = capture the RX radio's SCT arm wire (dmr2 rx enter)

    # ── arm the RX SCT tape (fill-once) BEFORE dmr2 rx runs, so its enter arm is the FIRST thing on
    # the tape. The RX thread owns the RX port while it runs, so tape on (now) / dump (after join). ──
    if tape:
        B.mon(B.RX_ID, "sct tape off", read_secs=6)
        B.mon(B.RX_ID, "sct tape on", read_secs=6)   # fill-once: keeps the FIRST bytes = the enter arm
        ctx.log("  RX sct tape armed (fill-once) — captures the dmr2 rx enter arm (MCU->SCT)")

    def _rx():
        box["rx"] = B.mon(B.RX_ID, "dmr2 rx d%d%s" % (rxwin, pl),
                          read_secs=rxwin + 20, idle_gap=8.0) or ""

    ctx.log("")
    ctx.log("── RX listening (dmr2 rx d%d%s) while TX keys (dmr2 tx d%d%s) ──" % (rxwin, pl, secs, pl))
    th = threading.Thread(target=_rx, daemon=True)
    th.start()
    _t_rx0 = time.monotonic()              # when the RX listen was issued: the zero for `acquire`
    time.sleep(5.0)                        # let the RX finish enter()/arm before the carrier appears
    # Symmetric txpre: `pre` configures only the RX radio, so a TWO-SIDED experiment would run with the transmitter
    # unconfigured (for frequency hopping: hop_N()==0 on TX, only the receiver hops, and the link parts). Same shape
    # as `pre`, TX side.
    if args.get("txpre"):
        for _c in [c.strip() for c in args["txpre"].split(";") if c.strip()]:   # ';' separates several
            _r = B.mon(B.TX_ID, _c, read_secs=15) or ""
            ctx.log("  TX txpre: %s -> %s" % (_c, " ".join(_r.split())[:80]))
        if not C.plan_local(ctx, B.TX_ID, [c.strip() for c in args["txpre"].split(";")]):   # #111, as `pre`
            th.join(timeout=rxwin + 30)   # the listen owns the RX port: let it end before the run does (no key)
            return 1
    # Log when the TX actually keyed, relative to the RX listen. The radio's `acquire=` is measured from the START OF
    # THE LISTEN, but the TX does not key until after a fixed 5 s sleep AND after `txpre`, a console round-trip that
    # only runs on some arms. So `acquire` is (this delay) + (true RX acquisition), and the delay is NOT constant
    # across arms: a hopping run issues `pre` and `txpre` that a plain run does not, keying LATER and shortening the
    # overlap with the RX window. Comparing rx-delivered between those arms without this number compares two
    # different overlap lengths and books the difference against the feature under test.
    _key_at = time.monotonic() - _t_rx0
    ctx.log("  TX keyed at +%.2f s after the RX listen began (5.0 s fixed settle%s)"
            % (_key_at, " + txpre" if args.get("txpre") else ""))
    # hackrf=1: watch the TX ON AIR (independent of both radios): burst timing + where a retune lands
    _hcap = None
    if args.get("hackrf", "0") not in ("0", ""):
        import subprocess as _sp
        _rate, _ifo = 4000000, 250000
        _iq = ctx.artifact("tx_air.iq")
        _lna, _vga = BL.gain_for(B.TX_ID)
        _lo = int(args.get("freq", "440000")) * 1000 - _ifo
        ctx.log("  HackRF: LO %.3f MHz (carrier at +%d Hz), %d s, l%s/g%s -> %s" % (_lo / 1e6, _ifo, secs + 3, _lna, _vga, _iq))
        _hcap = C.hackrf_rx(ctx, ["toolbox", "run", "hackrf_transfer", "-r", _iq, "-f", str(_lo), "-s", str(_rate),
                           "-n", str(_rate * (secs + 3)), "-l", str(_lna), "-g", str(_vga), "-a", "0"], secs + 33,
                          cwd=B.HOME, stdout=_sp.PIPE, stderr=_sp.STDOUT)
        time.sleep(1.0)
    box["tx"] = B.mon(B.TX_ID, "dmr2 tx d%d%s" % (secs, pl), read_secs=secs + 30, idle_gap=3.0) or ""
    if _hcap is not None:
        try:
            _hcap.wait(timeout=60)
        except Exception:
            ctx.procs.kill(_hcap)   # kills the process group and the in-container capture
        _r = _sp.run(["toolbox", "run", "python3", "burst_timing.py", _iq, "--rate", "4e6", "--ifo", "250000",
                      "--off", str(int(args.get("hackoff", "1000000")))],
                     cwd=B.HOME, capture_output=True, text=True, timeout=600)
        for _ln in ((_r.stdout or "") + (_r.stderr or "")).splitlines():
            ctx.log("  AIR " + _ln)
        try:
            os.remove(_iq)                     # ~100 MB; the analysis above is the record
        except OSError:
            pass
    th.join(timeout=rxwin + 30)
    ctx.log("  => overlap available to the RX: %.1f s of its %d s listen; subtract %.2f s from the "
            "radio's `acquire=` for TRUE acquisition." % (max(0.0, rxwin - _key_at), rxwin, _key_at))

    if args.get("rxcap", "0") not in ("0", ""):
        _d = B.mon(B.RX_ID, "dmr2 rxcap dump", read_secs=20, idle_gap=6.0) or ""
        B.mon(B.RX_ID, "dmr2 rxcap 0", read_secs=6)
        open(ctx.artifact("rxcap.txt"), "w").write(_d)
        ctx.log("  rxcap: %d records -> rxcap.txt" % sum(1 for l in _d.splitlines() if l.startswith("RXCAP ") and ":" in l and "session" not in l))

    # ── dump + decode the RX arm tape (after the RX thread released the port) ──
    if tape:
        import subprocess as _sp
        HOME = B.HOME
        st = B.mon(B.RX_ID, "sct tape stat", read_secs=12) or ""
        ctx.log("  tape stat: %s" % " ".join(st.split())[:80])
        dmp = B.mon(B.RX_ID, "sct tape dump 0 d3000", read_secs=180, idle_gap=40) or ""
        B.mon(B.RX_ID, "sct tape off", read_secs=6)
        tp = ctx.artifact("rxtape.txt"); open(tp, "w").write(dmp)
        tf = os.path.join(HOME, "tapefields.py")
        if os.path.exists(tf):
            d = _sp.run(["python3", tf, tp], capture_output=True, text=True)
            open(ctx.artifact("rxtape_decoded.txt"), "w").write((d.stdout or "") + (d.stderr or ""))
            ctx.log("")
            ctx.log("  ── OUR dmr2 rx ENTER ARM (MCU->SCT field sequence) ──")
            for ln in (d.stdout or "").splitlines():
                ctx.log("    " + ln.rstrip()[:150])
        else:
            ctx.log("  ⚠ tapefields.py not on the lab; raw tape saved (rxtape.txt), decode offline.")

    # Frequency-hopping readout, on BOTH radios, whenever a hop set is configured. The FH counters (hops, per-hop
    # retune cost, and the re-acquisition gap from each hop to the next delivered burst) live on the radios and vanish
    # at the next call; scoring a re-acquisition change on the delivery counter alone conflates "the hop was slow"
    # with "the call was poor". Reading the real per-hop gap out with every FH run is what makes that judgeable.
    # Only runs that set a hop range print it.
    # The counters are printed by the driver's own end-of-run summary, which is ALREADY in box[]: read them out of
    # what was captured, and do not send a command for something already on the wire (there is no `dmr2 fh`).
    if args.get("pre", "").startswith("hop") or args.get("txpre", "").startswith("hop"):
        fh = [(nm, " ".join(l.split())) for nm in ("RX", "TX")
              for l in box[nm.lower()].splitlines()
              if any(k in l for k in FH_REPORT_KEYS)]
        # A line the firmware prints and this filter does not select is lost: a real nolock event (1 of 17 hops,
        # worst lock 1584 us vs a 139 us norm) sits in rx.txt and never reaches the run log; with every hop refused
        # (a band rejection) there are no other FH lines either, so `fh` is EMPTY and the block prints nothing for a
        # link that is parked rather than broken. The keys live in FH_REPORT_KEYS at module scope and
        # check_fh_report.py fails the build when the firmware prints an FH line this list does not select.
        if fh:
            ctx.log("")
            ctx.log("  ── FREQUENCY HOPPING ──")
            for nm, t in fh:
                ctx.log("    %s %s" % (nm, t[:140]))
            # The headline is n vs hops: the stopwatch is restarted by the NEXT hop, so a hop whose
            # whole dwell delivered nothing never contributes to n. n << hops means hops are failing
            # OUTRIGHT, which is a different defect from a slow re-acquisition and has a different fix.
            import re as _re
            m_h = _re.search(r"hops=(\d+)", " ".join(t for _, t in fh))
            m_n = _re.search(r"re-acquisition: n=(\d+)", " ".join(t for _, t in fh))
            if m_h and m_n and int(m_h.group(1)):
                h, n = int(m_h.group(1)), int(m_n.group(1))
                ctx.log("    => %d/%d hop(s) re-acquired (%d%%); %d delivered NOTHING for their whole "
                        "dwell. A hop that never re-acquires is not a slow hop." % (n, h, 100 * n // h, h - n))

    tx1 = " ".join(box["tx"].split())
    rx1 = " ".join(box["rx"].split())
    open(ctx.artifact("tx.txt"), "w").write(box["tx"])
    open(ctx.artifact("rx.txt"), "w").write(box["rx"])

    # The audio gate and the bus, as provenance of this result. A repl() that holds g_bus for a console command's
    # WHOLE span starves the service thread, where squelch_poll lives, and squelch_poll's MODE_DMR branch IS the
    # audio gate (it drives PA7/PE0 from radio_rx_call_active()): the amp cannot follow the call during the one span
    # in which a call happens, which makes the PA7 gate unmeasurable. That is a property of EVERY RX result taken
    # here, so it is read out WITH every result rather than reconstructed afterwards.
    gate = [l for l in box["rx"].splitlines() if "audio-gate" in l]
    # "entry" lines are the 0xFF-sentinel print of the state at listen start (and at each background
    # handback), NOT an edge: counting them as transitions inflates one edge to "3". Count edges; still SHOW the
    # entry states, since the state PA7 is in when the listen begins is itself evidence.
    edges = [l for l in gate if "entry" not in l]
    ctx.log("")
    if gate:
        ctx.log("  audio gate — %d real PA7 edge(s) during the listen (+%d entry-state line(s)):"
                % (len(edges), len(gate) - len(edges)))
        for l in gate[:12]:
            ctx.log("    " + " ".join(l.split())[:100])
    else:
        ctx.log("  audio gate: NOTHING logged — the service never drove PA7 (see the bus numbers).")
    # max-hold naming main.c:847 with a value near the listen length means the listen still owns the bus
    # outright, so the service — and therefore the gate — did NOT run. A flash resets these to 0, so on a
    # freshly-flashed radio the first listen's numbers are unambiguous.
    st = B.mon(B.RX_ID, "dmr2 stat", read_secs=12) or ""
    # `lc77-bursts=... term=N` is printed by lc77_census_print() (sct.inc.c) and carries the only evidence of the
    # inbound terminator, so this filter must select it, not only the bus/svc lines: the firmware prints it, the
    # recipe asks for it, and a display filter that drops it loses it silently.
    for l in st.splitlines():
        # lc77-seq and the raw lc77[k] dumps are the terminator's DIAGNOSIS, not decoration: the hook tests
        # b[1]==0x02, so the raw bytes say directly whether a terminator ever arrived and what its
        # type byte actually was. Without them a term=0 is unactionable.
        if re.search(r"bus:|svc-ticks|svc-state|lc77-census|lc77-bursts|lc77-seq|lc77\[", l):
            ctx.log("  RX " + " ".join(l.split())[:200])

    # The slot-gate telemetry, from the TX side. `hw txstat` carries
    #   "slot gate: ON|OFF  last TX gated N RF_TIMING edges  EXTI0 entries=N" plus the interval report.
    #   The edge count is the ONLY evidence the gate actually ran during a keyed call. Note: the COUNT says the gate
    #   RAN; only the INTERVAL says it ran ON THE SLOT (rf.inc.c makes that distinction, and so should anyone reading
    #   this output).
    ts = B.mon(B.TX_ID, "hw txstat", read_secs=20) or ""
    for l in ts.splitlines():
        t = " ".join(l.split())
        # The filter is checked against the actual puts_ calls in engine.inc.c/rf.inc.c, the only way to write one
        # of these. `last sub-20ms edge at N ms from key` is slotgate_ivl_report's answer to "does the FAST phase
        # ever END" (742 edges in 8010 ms = mean 10.8 ms, while the last-64 ring shows a perfect 30.0 ms: both true,
        # the fast edges being early).
        if re.search(r"slot gate|EXTI0 entries|gate ARMED|sub-20ms|half-period|interval", t):
            ctx.log("  TX " + t[:200])

    def _i(pat, s):
        m = re.search(pat, s)
        return int(m.group(1)) if m else None

    relayed = _i(r"relayed=(\d+)", tx1)
    keyed = _i(r"keyed=(\d+)", tx1)
    rxdlv = _i(r"rx-delivered=(\d+)\s+rx-decoded=", rx1)
    rxdec = _i(r"rx-decoded=(\d+)", rx1)
    listened = _i(r"listened=(\d+)", rx1)

    slotf = _i(r"slot-found=(\d+)", rx1)   # the counter the LCD's SLOT row shows
    evn = _i(r"rx-events=(\d+)", rx1)
    carrier = _i(r"0c\(carrier\)=(\d+)", rx1)
    vsync = _i(r"05\(vsync\)=(\d+)", rx1)
    dsync = _i(r"04\(dsync\)=(\d+)", rx1)
    fec = _i(r"01\(fec\)=(\d+)", rx1)
    trans = _i(r"trans=(\d+)", rx1)

    ctx.log("")
    ctx.log("  TX: relayed=%s keyed=%sms" % (relayed, keyed))
    ctx.log("  RX: rx-delivered=%s rx-decoded=%s listened=%sms" % (rxdlv, rxdec, listened))
    # Report slot-found FIRST. vsync(05) is g_ev_hist[0x05] (a NEW_EVENT code) and stays 0 even on a healthy synced
    # call; SLOT_FOUND (field 0x7f) is the CONTROL field that actually marks frame sync, and is what the radio's LCD
    # shows. Reading vsync alone gives a false "the RX never syncs" verdict for a link visibly syncing on the screen.
    ctx.log("  RX sync: SLOT_FOUND=%s  (vsync(05)=%s is a DIFFERENT counter — 0 is normal)" % (slotf, vsync))
    ctx.log("  RX events: total=%s carrier(0c)=%s vsync(05)=%s dsync(04)=%s fec(01)=%s call-active-edge=%s"
            % (evn, carrier, vsync, dsync, fec, trans))
    # Note: the SERIAL CENSUS (carrier/vsync/delivered) is NOT ground truth on its own: an RX that receives, demods
    # and vocodes (audio out), from a TX a stock radio decodes continuously, can still read "0 carrier / RX not
    # receiving" on this census. So vsync=0 / delivered=0 over serial are not by themselves a demod/frame-sync fault.
    # The on-LCD telemetry (SLOT/DLV/DEC/ST/F1E) is the corroborating instrument. The known real gap is the
    # decrypt/deliver SUSTAIN (stock gates the per-slot pull via the 0x1e query; a clean loop gating on raw
    # SLOT_FOUND without the per-slot CARRIER_READY pull misses it), not the demod layer.
    if carrier is not None:
        if carrier > 0 and (slotf or 0) > 0:
            ctx.log("  ↳ SLOT_FOUND=%s -> the RX DID frame-sync. (vsync(05)=0 is expected and does NOT"
                    " mean no sync.) Delivery/decrypt is the next layer." % slotf)
        elif carrier > 0 and (vsync or 0) == 0:
            ctx.log("  ↳ serial: carrier=%s, SLOT_FOUND=%s. NOT a demod verdict on vsync alone —"
                    " check SLOT_FOUND / the LCD." % (carrier, slotf))
        elif (carrier or 0) == 0:
            ctx.log("  ↳ serial: no carrier event. Census-unreliable — confirm on the LCD before calling"
                    " it RF/tuning; a working link has read 0 carrier here.")
        elif (vsync or 0) > 0:
            ctx.log("  ↳ serial: voice-sync seen — SCT framed the call; decrypt/deliver sustain is the layer.")

    # ── verdict (provenance first: a dead TX is not an RX VOID) ──
    if relayed is None or relayed <= 8:
        ctx.log("  ⚠ TX did not sustain (relayed=%s) — RX result is INCONCLUSIVE, not a VOID." % relayed)
    elif rxdlv is None:
        ctx.log("  ⛔ RX radio gave no telemetry — did `dmr2 rx` run? (check rx.txt)")
    elif rxdlv == 0:
        if (slotf or 0) > 0:
            # Split "nothing at all" from "LC but no voice": read the LC counter instead of asserting "no CHAN_D voice,
            # no 0x77 LC" whenever delivered==0 (that would print on runs reporting lc77-bursts=3 ok=3). LC delivered
            # but no voice is a DIFFERENT and much later failure than the SCT handing over nothing.
            lcb = _i(r"lc77-bursts=(\d+)", rx1)   # same extractor + source as slotf/rxdlv above
            if (lcb or 0) > 0:
                ctx.log("  ⚠ SLOT_FOUND=%s and the SCT IS delivering LC (lc77-bursts=%s) — but"
                        " delivered=0: no CHAN_D voice. NOT the old 'hands us nothing' state; the LC"
                        " layer is through and the VOICE layer alone is missing." % (slotf, lcb))
            else:
                ctx.log("  ⛔ SLOT_FOUND=%s (the RX SYNCED) but delivered=0, pi-bursts=0 AND lc77-bursts=0"
                        " — the SCT hands the MCU NOTHING after sync. This is a DELIVERY failure, not a"
                        " demod one." % slotf)
        else:
            ctx.log("  ⚠ delivered=0, SLOT_FOUND=0, TX sustained (relayed=%s) — no sync this run." % relayed)
    elif rxdec == 0:
        ctx.log("  ⚠ serial: delivered=%s but decoded=0 — decrypt/re-inject path (confirm on LCD DEC row)." % rxdlv)
    else:
        ctx.log("  ✅ RX DECODES — delivered=%s decoded=%s: the clean RX driver received and"
                " decrypted+re-injected live AMBE." % (rxdlv, rxdec))

    # ── the inbound TERMINATOR ────────────────────────────────────────────────────────────────
    # PASS = term>0 on a call that plainly ended. term=0 is only a PARSER question if LC bursts were
    # actually arriving; if lc77-bursts=0 too, the burst never reached us and it is a TRANSPORT
    # question. Reporting the two together is what keeps those apart.
    term  = _i(r"\bterm=(\d+)", st)
    lc77  = _i(r"\blc77-bursts=(\d+)", st)
    if term is None:
        ctx.log("  terminator: NO term= IN `dmr2 stat` — the firmware did not print it. That is a"
                " BUILD question (an older build?), not a bench result.")
    elif term > 0:
        ctx.log("  ✅ PASS — term=%d inbound terminator burst(s) parsed (lc77-bursts=%s)."
                % (term, lc77 if lc77 is not None else "?"))
    elif lc77 == 0:
        ctx.log("  ⚠ INCONCLUSIVE — term=0 AND lc77-bursts=0: no LC burst reached us at all, so"
                " this is a TRANSPORT question. Do not blame the parser.")
    else:
        ctx.log("  ⛔ FAIL — term=0 but lc77-bursts=%s: bursts ARRIVED and none parsed as a"
                " terminator. The 400 ms fallback carried the call end." % lc77)

    ctx.record(rx_required=True, kind="dmr2rx", relayed=(relayed or 0),
               term=(term if term is not None else -1),
               lc77_bursts=(lc77 if lc77 is not None else -1),
               sub_frames=(rxdlv if rxdlv is not None else 0),   # gate needs sub_frames; = delivered frames
               rx_delivered=(rxdlv if rxdlv is not None else 0),
               rx_decoded=(rxdec if rxdec is not None else 0),
               rx_answered=(rxdlv is not None), keyed_ms=(keyed or 0))
    return 0

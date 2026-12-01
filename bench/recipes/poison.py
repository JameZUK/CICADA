"""poison — A/B: does a NO-CARRIER listen poison the NEXT console listen on the same SCT lifetime?

What the wire showed (svcwire), on ONE SCT lifetime:
    console1  dmr2 rx + TX          delivered=240   steady CHAN_D on the tape
    boundary  dmr2 rx d2, NO TX     tape ends: hand-back entry -> spurious 0x0c -> 40:18 -> trans=1
    console2  dmr2 rx + TX          delivered=0     tape: 0c 0d 0c 0d 0c 10 0d 0c 0d — NEVER SLOT_FOUND
The console path failed on the third listen of the chip's life, with the demodulator reporting a FLAPPING carrier
across a solid 14 s over. A "console works" result is usually the FIRST listen after `sct boot 0` (every recipe
preps). The same arms WITHOUT the no-carrier listen delivered 220 on console2, and four TX cells on one prep
delivered 275/274/279/279 (paircap). So entry cycles alone do not do it; the candidate poison is the no-carrier
listen. This recipe tests exactly that, with a control, and with the HackRF on every over, so a TX that stopped
radiating decodable DMR (the PLL is not checked during a key, and `relayed` is blind to RF) is ruled in or out.

ARMS (each rep is a FRESH SCT lifetime — prep runs `sct boot 0` — and reps interleave A B A B so
drift cannot masquerade as an arm effect; the control therefore also runs LAST, R-P3):
    A   prep -> cell1(TX) -> `dmr2 rx d2` with NO carrier -> cell2(TX)
    B   prep -> cell1(TX) -> cell2(TX) -> cell3(TX)                         <- CONTROL
Every cell(TX): HackRF capture of the over (capqual health gate, then the SOP's GNU Radio -> dsd-fme
decode: ON-AIR / STRICT), clean_call (console `dmr2 rx` in a thread, TX keys), and `dmr2 stat` on the
RX before/after for trans, slot-found and rx-events.

READ:
    A: cell1 delivers, cell2 does NOT, and the air is STRICT PASS on both  =>  the no-carrier listen
       poisons the receiver. The TX is exonerated by the third party. Fix is in the RX FSM's
       handling of a carrier that vanishes without a 0x0d, plus the service's missing reset.
    A: cell2 fails AND the air is bad on cell2                              =>  the TX degraded.
    B: all three deliver                                                    =>  the control holds.
    B: cell2/3 fail too                                                     =>  it is not the no-carrier
       listen; entry cycles (or time) do it, and paircap's 4-cell run needs re-examining.
    Any cell with a VOID capture scores the AIR as unknown, never as bad.

Keys the PA into the standing dummy load for `secs` on every TX cell (5 per A+B rep pair). Writes nothing to a radio
beyond the listen/TX state. Exit 1 when a radio is off channel, a first cell fails, or the control does not hold.

Args: n=2 (reps per arm)  secs=14  freq=440000  ifo=250000  plain=1  [lna=  vga=]
"""
import os, re, subprocess, sys, threading, time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import _common as C

RX_REQUIRED = True
LAB  = C.HOME                              # the bench directory (benchctl.HOME): the HackRF tools run there
WORK = os.path.expanduser("~/captures/bench")   # the HackRF capture directory on the bench host (as oraclecap.WORK)
RATE = 4000000


def _tb(ctx, args, timeout, tag):
    """Run one command inside the toolbox. Returns (rc, output). Touches no radio."""
    p = subprocess.run(["toolbox", "run"] + args, cwd=LAB, timeout=timeout,
                       stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    out = p.stdout.decode("utf-8", "replace")
    if p.returncode != 0:
        ctx.log("      ⚠ %s exited rc=%d" % (tag, p.returncode))
    return p.returncode, out


def _stat(B, rx):
    st = B.mon(rx, "dmr2 stat", read_secs=25, idle_gap=6) or ""
    g = lambda k: (lambda m: int(m.group(1)) if m else None)(re.search(k + r"=(\d+)", st))
    return {"trans": g("trans"), "slot": g("slot-found"), "ev": g("rx-events"), "dlv": g("rx-delivered")}


def run(ctx, args):
    import benchctl as B

    n     = max(1, min(4, int(args.get("n", "2"))))
    secs  = max(6, min(30, int(args.get("secs", "14"))))
    freq  = int(args.get("freq", "440000"))
    ifo   = int(args.get("ifo", "250000"))
    plain = args.get("plain", "1") not in ("0", "no", "off")
    rxpad = 6
    capsecs = secs + rxpad + 8
    lo_hz = freq * 1000 - ifo
    rx = B.RX_ID

    import benchlib as BL
    _lna, _vga = BL.gain_for(BL.tx_id())
    lna, vga = args.get("lna", _lna), args.get("vga", _vga)
    ctx.log("poison: A/B — does a NO-CARRIER listen poison the next console listen? n=%d per arm" % n)
    ctx.log("  ⚠ KEYS THE PA into the standing dummy load, %d s per TX cell, 5 cells per A+B pair." % secs)
    ctx.log("  HackRF l%s/g%s for %s; LO %d Hz (carrier at +%d Hz in baseband)" % (lna, vga, BL.tx_id(), lo_hz, ifo))
    os.makedirs(WORK, exist_ok=True)

    # Clear FH first and prove it: a flash re-arms the saved hop plan, and with it armed the RX lands off channel and
    # most cells void (clean_call's guard catches it, but the run measures nothing).
    if not C.hop_clear_verify(ctx, want=freq):
        ctx.log("  ⛔ ABORTING: a radio is not on %d kHz even after `hop clear`. Nothing below could" % freq)
        ctx.log("     be a measurement, and a run of VOID cells is not worth the bench time.")
        return 1

    rc, out = _tb(ctx, ["python3", "bench.py", "selftest"], 600, "selftest")
    ctx.log("  toolchain selftest: %s" % ("TRUSTWORTHY" if "TRUSTWORTHY" in out else "⛔ NOT trustworthy — every AIR verdict below is void"))
    chain_ok = "TRUSTWORTHY" in out

    results = []   # (arm, rep, cell_label, delivered, relayed, onair, strict, trans_pre, trans_post, dslot, dev)

    def tx_cell(arm, rep, label, first):
        """One captured, scored over. `first` preps (sct boot 0) = a fresh SCT lifetime."""
        pre = _stat(B, rx)
        iq = "%s/poison_%s%d_%s_%d.iq" % (WORK, arm, rep, label, int(time.time()))
        cap = C.hackrf_rx(ctx, ["toolbox", "run", "hackrf_transfer", "-r", iq, "-f", str(lo_hz),
             "-s", str(RATE), "-n", str(RATE * capsecs), "-l", str(lna), "-g", str(vga), "-a", "0"], capsecs + 30,
            cwd=LAB, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        time.sleep(2.0)
        rec = C.clean_call(ctx, secs=secs, rxpad=rxpad, plain=plain, prep=first)
        try: cap.wait(timeout=capsecs + 90)
        except Exception: ctx.procs.kill(cap)   # kills the process group and the in-container capture
        post = _stat(B, rx)
        delivered = rec.get("sub_frames"); relayed = rec.get("relayed")
        onair = strict = None
        if not chain_ok or not os.path.exists(iq) or os.path.getsize(iq) < 10_000_000:
            ctx.log("      capture missing/short or chain untrusted — AIR unknown for this cell")
        else:
            qrc, qout = _tb(ctx, ["python3", "bench.py", "capqual", iq, "--if-offset", str(ifo)], 900, "capqual")
            for ln in qout.splitlines():
                if re.search(r"CAPQUAL|VOID|clip=|margin", ln): ctx.log("      " + ln.strip()[:150])
            if qrc == 0:
                drc, dout = _tb(ctx, ["python3", "bench.py", "file", iq, "--rate", "4e6", "--bw", "7000",
                                      "--sym", "4800", "--if-offset", str(ifo)], 900, "decode")
                for ln in dout.splitlines():
                    if re.search(r"syncs=|STRICT|VLC", ln): ctx.log("      " + ln.strip()[:150])
                m = re.search(r"calls=(\d+)", dout)
                if m:
                    onair = int(m.group(1)) > 0
                    strict = "STRICT PASS" in dout
        if os.path.exists(iq): os.remove(iq)
        dslot = (post["slot"] or 0) - (pre["slot"] or 0)
        dev   = (post["ev"] or 0) - (pre["ev"] or 0)
        air = "void" if onair is None else ("yes/STRICT" if strict else ("yes" if onair else "NO"))
        ctx.log("  [%s rep%d %s] delivered=%-4s relayed=%-4s  AIR=%-10s  slot %+d  ev %+d  trans %s->%s"
                % (arm, rep, label, delivered, relayed, air, dslot, dev, pre["trans"], post["trans"]))
        results.append((arm, rep, label, delivered, relayed, onair, strict, pre["trans"], post["trans"], dslot, dev))

    def nocarrier_listen(arm, rep):
        pre = _stat(B, rx)
        B.mon(rx, "dmr2 rx d2", read_secs=45, idle_gap=8)
        time.sleep(3.0)
        post = _stat(B, rx)
        ctx.log("  [%s rep%d d2-noTX] trans %s->%s  slot %+d  ev(per-listen)=%s"
                % (arm, rep, pre["trans"], post["trans"], (post["slot"] or 0) - (pre["slot"] or 0), post["ev"]))
        results.append((arm, rep, "d2-noTX", None, None, None, None, pre["trans"], post["trans"], 0, 0))

    for rep in range(1, n + 1):
        ctx.log("── rep %d, ARM A: prep -> TX -> d2 no-TX -> TX ──" % rep)
        tx_cell("A", rep, "cell1", first=True)
        nocarrier_listen("A", rep)
        tx_cell("A", rep, "cell2", first=False)
        ctx.log("── rep %d, ARM B (control): prep -> TX -> TX -> TX ──" % rep)
        tx_cell("B", rep, "cell1", first=True)
        tx_cell("B", rep, "cell2", first=False)
        tx_cell("B", rep, "cell3", first=False)

    # ── READ ────────────────────────────────────────────────────────────────────────────────────
    ctx.log("-- READ (n=%d per arm) --" % n)
    def cells(arm, label): return [r for r in results if r[0] == arm and r[2] == label]
    def dlv_ok(r): return (r[3] or 0) >= 50
    def air_ok(r): return r[5] is True
    def air_void(r): return r[5] is None
    a1, a2 = cells("A", "cell1"), cells("A", "cell2")
    b1, b2, b3 = cells("B", "cell1"), cells("B", "cell2"), cells("B", "cell3")
    ctx.log("  A cell1 delivered: %s   A cell2 delivered: %s" % ([r[3] for r in a1], [r[3] for r in a2]))
    ctx.log("  B cells delivered: %s / %s / %s" % ([r[3] for r in b1], [r[3] for r in b2], [r[3] for r in b3]))
    ctx.log("  AIR on A cell2: %s   AIR on B cell2/3: %s / %s"
            % (["void" if air_void(r) else ("ok" if air_ok(r) else "BAD") for r in a2],
               ["void" if air_void(r) else ("ok" if air_ok(r) else "BAD") for r in b2],
               ["void" if air_void(r) else ("ok" if air_ok(r) else "BAD") for r in b3]))
    ctrl_holds = all(dlv_ok(r) for r in b1 + b2 + b3)
    a_first_ok = all(dlv_ok(r) for r in a1)
    a_second_fails = all(not dlv_ok(r) for r in a2)
    a2_air_known = all(not air_void(r) for r in a2)
    a2_air_ok = all(air_ok(r) for r in a2)
    if not (a_first_ok and all(dlv_ok(r) for r in b1)):
        ctx.log("  ⛔ a FIRST cell failed on a fresh lifetime — the premise (first listen works) did not hold this run.")
        return 1
    if not ctrl_holds:
        ctx.log("  ⇒ THE CONTROL DOES NOT HOLD: back-to-back TX listens on one lifetime also fail. It is NOT")
        ctx.log("    (only) the no-carrier listen — entry cycles or time degrade the receiver. paircap's 4-cell")
        ctx.log("    275-279 run and this disagree; the difference between them is the next question.")
        return 1
    if a_second_fails:
        if a2_air_known and a2_air_ok:
            ctx.log("  ⇒ CONFIRMED: a no-carrier listen POISONS the next listen (A cell2 fails, n=%d) while the" % n)
            ctx.log("    control holds and the AIR on the failing cell is decodable DMR — the TX is exonerated")
            ctx.log("    by the third party. The receiver is left in a state the next carrier cannot wake.")
        elif a2_air_known:
            ctx.log("  ⇒ A cell2 fails BUT the air is bad too — the TX degraded, or both. Not a receiver verdict.")
        else:
            ctx.log("  ⇒ A cell2 fails, control holds, but the AIR is unknown (capture void) — the RX is implicated,")
            ctx.log("    the TX is not yet exonerated. Re-run with the HackRF healthy before quoting.")
    elif all(dlv_ok(r) for r in a2):
        ctx.log("  ⇒ REFUTED: the no-carrier listen does NOT poison the next listen (A cell2 delivered, n=%d)." % n)
        ctx.log("    svcwire v3's console2 failure had another cause; the service arms between are the next suspect.")
    else:
        ctx.log("  ⇒ MIXED across reps — not a verdict either way. n is too small or the effect is intermittent.")
    return 0

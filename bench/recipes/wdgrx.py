"""wdgrx — is the PLL WATCHDOG re-calibrating the VCO out from under the receiver?

THE MECHANISM, read from source, which this A/B confirms or refutes.

pll_watchdog_poll() (rf.inc.c) runs from t_service every ~100 ms. During RX (rx_on set, tx_on clear), if
rf_pll_locked() reads false it raises E_RF_PLL (E-0302) and calls at1846s_vco_cal(): a VCO RECALIBRATION, on the
synthesizer the demodulator is currently using. Every 100 ms, for as long as the PLL keeps reading unlocked.

The asymmetry is in the firmware's own comment there: dispatch() holds g_bus for the WHOLE of a keyed command, and
k_mutex is recursive, so t_service blocks for the entire key and the 100 ms watchdog does not run. That applies
identically to a console RX listen: `dmr2 rx` holds g_bus for its whole span (bar a brief 100 ms bus_yield). So:

    CONSOLE listen   t_service starved  -> the watchdog barely runs -> the VCO is left alone -> 244 delivered
    BACKGROUND svc   t_service free     -> the watchdog runs at 10 Hz -> the VCO is re-calibrated
                                           under the demodulator -> frame sync is impossible

This fits the measurements of the background-service deafness:
  · RF ARRIVES (RSSI idle 0x28 -> keyed 0x65, +61) yet the SCT never frame-syncs: a wideband power reading survives a
    VCO cal; a 4FSK sync correlator does not.
  · cd-notready 100.0%: the SCT never produces a byte, because it never locks onto the stream.
  · E-0302 is systemic on the RX radio specifically, and equals the watchdog's own repair count exactly.
  · It is untouched by entry, by g_bus ownership, by the FSM, by FH.

THE TEST. `rf pllwd 0|1` is an EXISTING shipped setter, so this needs no firmware change:
    A  watchdog ON   (the shipped default)   -> expect delivered 0, the deaf-service symptom
    B  watchdog OFF                          -> if delivery APPEARS, the watchdog is the cause
    C  watchdog ON   (the control, LAST)     -> must fail again, or the effect was drift not the knob
Arm C is what makes B mean something: an improvement that does not reverse when the knob goes back
is not attributable to the knob (R-P3).

Note: this is a diagnostic A/B on an existing knob, not a proposed fix. If it confirms, "leave the watchdog off" is
NOT the answer: a receiver whose PLL genuinely drops still needs repairing, and the drop is real on that unit. The fix
would be to stop the repair from running while the demodulator is mid-stream (stock gates its own watchdog with a
hold flag), or to fix the underlying idle drop. The knob is only how to find out. The watchdog is restored to ON
(`rf pllwd 1`) at the end whatever the verdict.

Note: the mechanism is checked, not just the outcome (R-P6): repairs/E-0302 are read per arm, so a
"delivery appeared" that is NOT accompanied by the repairs stopping would mean something else moved.

Keys the PA into the standing dummy load once per arm. Exit 1 only when an arm is VOID; the READ line gives the
verdict (n=1 per arm).

Args: secs=14  base=440000
"""
import os, re, sys, threading, time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import _common as C

RX_REQUIRED = True


def _nums(B, rx):
    st = B.mon(rx, "dmr2 stat", read_secs=25, idle_gap=6) or ""
    g = lambda k: (lambda m: int(m.group(1)) if m else None)(re.search(k + r"=(\d+)", st))
    pw = B.mon(rx, "rf pllwd", read_secs=20, idle_gap=6) or ""
    flat = " ".join(pw.split())
    rp = (lambda m: int(m.group(1)) if m else None)(re.search(r"repairs=(\d+)", flat))
    return {"dlv": g("rx-delivered"), "slot": g("slot-found"), "ev": g("rx-events"),
            "cdc": g("cd-calls"), "cdn": g("cd-notready"), "repairs": rp,
            "on": "watchdog = ON" in flat}


def run(ctx, args):
    import benchctl as B

    secs = max(8, min(30, int(args.get("secs", "14"))))
    base = int(args.get("base", "440000"))
    tx, rx = B.TX_ID, B.RX_ID

    ctx.log("wdgrx: is the PLL watchdog re-calibrating the VCO under the receiver?")
    ctx.log("  ⚠ KEYS THE PA into the standing dummy load, %d s per arm, 3 arms." % secs)

    if not C.hop_clear_verify(ctx, want=base):
        ctx.log("  ⛔ VOID: not on %d kHz even after `hop clear`." % base)
        return 1

    res = []

    def arm(label, wd_on):
        B.mon(rx, "rf pllwd %d" % (1 if wd_on else 0), read_secs=15, idle_gap=5)
        st = B.mon(rx, "dmr2 stat", read_secs=25, idle_gap=6) or ""
        m_a, m_s = re.search(r"armed=(\d+)", st), re.search(r"svc-state=(\S+)", st)
        armed = m_a.group(1) if m_a else "?"
        state = m_s.group(1) if m_s else "?"
        if armed != "1" or state != "ran":
            ctx.log("  [%s] ⛔ VOID: RX not armed-and-ticking (armed=%s svc-state=%s)"
                    % (label, armed, state))
            res.append((label, wd_on, None, None, None)); return
        pre = _nums(B, rx)
        if pre["on"] != wd_on:
            ctx.log("  [%s] ⛔ VOID: asked for watchdog=%s, radio reports %s — the knob did not take."
                    % (label, "ON" if wd_on else "OFF", "ON" if pre["on"] else "OFF"))
            res.append((label, wd_on, None, None, None)); return

        out = B.mon(tx, "dmr2 tx d%d plain" % secs, read_secs=secs + 30, idle_gap=3.0) or ""
        rel = re.search(r"relayed=(\d+)", out)
        post = _nums(B, rx)
        if not rel:
            # R-B5: an unkeyed window is not a measurement, and it reads exactly like a deaf receiver.
            ctx.log("  [%s] ⛔ VOID: the TX never reported `relayed=` — key not confirmed." % label)
            res.append((label, wd_on, None, None, None)); return

        d_dlv  = (post["dlv"]  or 0) - (pre["dlv"]  or 0)
        d_slot = (post["slot"] or 0) - (pre["slot"] or 0)
        d_cdc  = ((post["cdc"] or 0) - (pre["cdc"] or 0)) & 0xFFFF   # uint16 on the radio
        d_cdn  = ((post["cdn"] or 0) - (pre["cdn"] or 0)) & 0xFFFF
        d_rep  = (post["repairs"] or 0) - (pre["repairs"] or 0)
        pct = (100.0 * d_cdn / d_cdc) if d_cdc else float("nan")
        ctx.log("  [%-7s wd=%-3s] relayed=%s  delivered %+d  slot-found %+d  "
                "cd %d/%d notready=%.1f%%  PLL-repairs %+d"
                % (label, "ON" if wd_on else "OFF", rel.group(1), d_dlv, d_slot, d_cdn, d_cdc, pct, d_rep))
        res.append((label, wd_on, d_dlv, d_slot, d_rep))

    arm("A-on",  True)    # the shipped default — the deaf-receiver symptom
    arm("B-off", False)   # the test
    arm("C-on",  True)    # the control, LAST (R-P3): the effect must REVERSE

    # leave the radio as we found it, whatever the verdict
    B.mon(rx, "rf pllwd 1", read_secs=15, idle_gap=5)
    ctx.log("  (watchdog restored to ON — the shipped default)")

    ctx.log("-- READ --")
    by = {r[0]: r for r in res}
    a, b, c = by.get("A-on"), by.get("B-off"), by.get("C-on")
    if any(x is None or x[2] is None for x in (a, b, c)):
        ctx.log("  NO VERDICT: an arm was void. Nothing here says anything about the deaf receiver.")
        return 1
    ctx.log("  delivered:  A(wd ON)=%+d   B(wd OFF)=%+d   C(wd ON)=%+d" % (a[2], b[2], c[2]))
    ctx.log("  PLL repairs: A=%+d  B=%+d  C=%+d" % (a[4], b[4], c[4]))
    OK = 50
    if b[2] >= OK and a[2] < OK and c[2] < OK:
        ctx.log("  ⇒ CONFIRMED: the receiver DELIVERS with the watchdog off (%+d) and is deaf with it" % b[2])
        ctx.log("    on (%+d, %+d) — and the effect REVERSES, so it is the knob and not drift." % (a[2], c[2]))
        ctx.log("    The PLL watchdog's VCO recalibration is re-calibrating the synthesizer out from")
        ctx.log("    under the demodulator every 100 ms. The console path was immune only because it")
        ctx.log("    holds g_bus and starves t_service — the firmware's own comment says so.")
        ctx.log("    ⚠ NOT THE FIX: a PLL that genuinely drops still needs repairing. The fix is")
        ctx.log("    to stop the repair running mid-stream (stock gates its own with a hold flag), or")
        ctx.log("    to cure the underlying idle drop. This says WHERE, not WHAT to ship.")
    elif b[2] >= OK and c[2] >= OK:
        ctx.log("  ⇒ NOT ATTRIBUTABLE: delivery appeared in B AND stayed in C with the watchdog back on.")
        ctx.log("    Something else changed between the arms; the knob did not cause it.")
    elif b[2] < OK:
        ctx.log("  ⇒ REFUTED: the receiver is still deaf with the watchdog OFF (%+d delivered)." % b[2])
        ctx.log("    The VCO recalibration is NOT what is stopping frame sync.")
        if b[4] == 0 and a[4] > 0:
            ctx.log("    (And the knob did work: repairs went %+d -> %+d.)" % (a[4], b[4]))
    else:
        ctx.log("  ⇒ MIXED — not a verdict. Re-run before reading anything into it.")
    ctx.log("  ⚠ n=1 per arm.")
    return 0

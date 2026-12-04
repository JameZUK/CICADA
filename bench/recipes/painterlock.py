"""painterlock — FIRE the PA runaway interlock on purpose and prove it works.

Why: the interlock is the last line of defence against a stuck transmitter on a radio whose power rail is
SOFTWARE-HELD (a wedged MCU cannot be switched off) and whose hung loops keep kicking the IWDG (so the watchdog will
not rescue it either). An untested last line of defence is not a defence (R-C3).

WHAT THE RADIO DOES, and why it is safe to ask for:
  * drives PE5 HIGH — what a stuck transmitter leaves behind — with NO drive: DAC0 APC stays 0 and the
    AT1846S is never keyed, so the pin under test is exercised and RF is not;
  * wedges the foreground WHILE FEEDING THE WATCHDOG, which is exactly why the IWDG cannot save it;
  * self-terminates on an INDEPENDENT deadline and forces PE5 low regardless. The test does not depend
    on the mechanism under test to end, so a broken interlock yields a REPORT, not a stuck transmitter.

Note: the console goes quiet for the duration of the wedge: ~300 s, the MP_PA_INTERLOCK_S ceiling, and up to ~315 s
if the interlock does NOT fire and the independent escape has to end it. That is the point, so read_secs must outlast
it, and the wait is DERIVED from the constant (R-B2).

Note: a fault is the expected result. This run SHOULD record E_PA_RUNAWAY and raise the on-screen banner.
benchctl's per-run fault delta will read +1 and that is a PASS, not a contaminated measurement — the
one case in this suite where a clean fault count means the test FAILED.

Args: [who=tx|rx]  [escape=<ms>]   Non-emitting: PE5 only, no APC, no AT1846S key.
      case=hold — the OTHER classification: a REAL key whose hold was requested AT the limit
      (`dmr2 tx d<MP_PA_INTERLOCK_S>`, capped at txapc= default link) trips the interlock a little before its own timer,
      and that trip is "hold reached" (UI_INFO, `hw txlast` hold-reached=+1), NOT E_PA_RUNAWAY. PASS = interlock +1,
      hold-reached +1, no new E-0501. The default case (the wedge) is its control: it must still raise E-0501. EMITS.
"""
import os
import re
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))   # _common (case=hold), as the sibling recipes do

import benchctl as B

RX_REQUIRED = False

RESULT = re.compile(r"result:\s+PE5\s+(WAS DROPPED|STAYED HIGH)\s+after\s+(\d+)ms\s+"
                    r"interlock trips=\+(\d+)\s+trip_ms=(\d+)")


TXLAST = re.compile(r"interlock=(\d+)\s+\(hold-reached=(\d+)")


def _txlast(sid):
    m = TXLAST.search(B.mon(sid, "hw txlast", read_secs=8) or "")
    return (int(m.group(1)), int(m.group(2))) if m else None


# one fault-ring entry: "    <ms since boot>ms  E-<code>  ..." (devcheck.inc.c `fault`)
FAULT_LINE = re.compile(r"(?m)^\s+(\d+)ms\s+E-([0-9A-Fa-f]{4})\b")


def _e0501(sid, after=None):
    """(E-0501 entries NEWER than `after` ms, the newest entry's ms), counted by TIMESTAMP. The ring is 16 deep: a LINE
    count stays flat once it is full (each new E-0501 evicts an old one), so a hold that raised one would read "+0"."""
    ents = [(int(ms), code.upper()) for ms, code in FAULT_LINE.findall(B.mon(sid, "fault", read_secs=12) or "")]
    newest = max([ms for ms, _c in ents], default=0)
    return sum(1 for ms, code in ents if code == "0501" and (after is None or ms > after)), newest


def _run_hold(ctx, args, sid):
    """case=hold: a real key held for the full MP_PA_INTERLOCK_S — the trip must classify as hold reached."""
    import _common as C
    from mon_client import Mon
    if not B.fh_clear_home(Mon(B.port_wait(sid)), ctx.log, "painterlock-hold", sid):
        ctx.log("  ⛔ REFUSED: FH would not clear — nothing keyed")
        return 1
    t0, (_n0, ms0) = _txlast(sid), _e0501(sid)
    if t0 is None:
        ctx.log("  ⛔ `hw txlast` has no interlock/hold-reached line — wrong build? nothing keyed")
        return 1
    ok_, applied = C.txapc_cap(ctx, args.get("txapc", "link"), sid)
    if not ok_:
        ctx.log("  ⛔ REFUSED: the APC cap did not apply — nothing keyed")
        return 1
    try:
        wait_s = B.PA_INTERLOCK_S + 45.0
        import benchlib as BL
        ctx.log("painterlock case=hold: `dmr2 tx d%d` on %s (APC cap %s); waiting up to %.0f s"
                % (B.PA_INTERLOCK_S, sid, BL.apc_fmt(applied) if applied else "none", wait_s))
        out = B.mon(sid, "dmr2 tx d%d" % B.PA_INTERLOCK_S, read_secs=wait_s, idle_gap=wait_s) or ""
        for ln in out.replace("\r", "\n").split("\n")[-8:]:
            if ln.strip():
                ctx.log("  " + " ".join(ln.split())[:150])
    finally:
        C.txapc_restore(ctx, sid)
    t1, (de, _ms1) = _txlast(sid), _e0501(sid, after=ms0)
    if t1 is None:
        ctx.log("  ⛔ no `hw txlast` reading after the key — NO VERDICT")
        return 1
    dt, dh = t1[0] - t0[0], t1[1] - t0[1]
    ctx.log("  interlock %d -> %d (+%d)   hold-reached %d -> %d (+%d)   new E-0501 entries %d"
            % (t0[0], t1[0], dt, t0[1], t1[1], dh, de))
    if dt == 1 and dh == 1 and de <= 0:
        ctx.log("  ✅ PASS: the trip on a hold requested at the limit was classified as HOLD REACHED, no E-0501")
        return 0
    if dt == 0:
        ctx.log("  ⚠ NO TRIP: the hold ended before the interlock — the classification was not exercised (NO VERDICT)")
        return 1
    ctx.log("  ⛔ FAIL: a trip at the requested hold was not classified as hold reached")
    return 1


def run(ctx, args):
    who = args.get("who", "tx")
    sid = B.TX_ID if who == "tx" else B.RX_ID
    if args.get("case", "wedge") == "hold":
        return _run_hold(ctx, args, sid)
    escape = args.get("escape")
    # Refuse locally what the firmware refuses (escape must clear the threshold by 2 s and stay within +30 s, DECIMAL
    # ms): a refused escape leaves PE5 untouched while this recipe waits out the escape and then blames the radio.
    if escape is not None:
        # plain ASCII decimal digits only, as the firmware's parse_dec reads it: Python's int() also takes `305_000`,
        # `+305000`, spaces and non-ASCII digits, which the radio refuses (and the recipe would then wait ~350 s)
        e = int(escape) if re.fullmatch(r"[0-9]+", escape) else -1
        lo, hi = B.PA_INTERLOCK_S * 1000 + 2000, B.PA_INTERLOCK_S * 1000 + 30000
        if not (lo <= e <= hi):
            ctx.log("  ⛔ REFUSED: escape=%s ms must be DECIMAL %d..%d (above the interlock threshold) — nothing keyed" % (escape, lo, hi))
            return 1
        escape = str(e)                  # what is sent is what was checked

    ctx.log("painterlock: deliberately wedging %s with PE5 HIGH to fire the PA runaway interlock." % sid)
    ctx.log("  no RF: DAC0 APC stays 0 and the AT1846S is never keyed — the PIN is under test, not the PA.")
    ctx.log("  the console will be UNRESPONSIVE for the whole wedge (see the duration below); that is"
            " the wedge, not a hang.")

    # The read window must outlast the wedge. A window shorter than the wedge gives up early, reports "no result line
    # parsed", and leaves teardown talking to a radio that is still deliberately wedged (which then reads as "PA state
    # UNKNOWN"), even when the interlock fired correctly. So the wait is sized from the wedge, and the wedge from the
    # constant: ceiling = MP_PA_INTERLOCK_S * 1000 ms; default escape = ceiling + 15 s. Never a literal: the
    # interlock's value can move, and a hardcoded wait would silently go stale (R-B2).
    wedge_ms = int(escape) if escape else (B.PA_INTERLOCK_S + 15) * 1000
    wait_s = wedge_ms / 1000.0 + 45.0
    ctx.log("  wedge up to %.0f s; waiting %.0f s for it (the console is silent throughout)."
            % (wedge_ms / 1000.0, wait_s))
    cmd = "paproof" + (" %s" % escape if escape else "")
    out = B.mon(sid, cmd, read_secs=wait_s, idle_gap=wait_s) or ""
    for ln in out.replace("\r", "\n").split("\n"):
        t = " ".join(ln.split())
        if t:
            ctx.log("  " + t[:150])

    m = RESULT.search(" ".join(out.split()))
    if not m:
        ctx.log("  ⛔ no result line parsed — the command did not complete or its format changed. "
                "NO VERDICT (and check the radio is not left keyed).")
        return 1

    dropped, elapsed, trips, trip_ms = m.group(1) == "WAS DROPPED", int(m.group(2)), \
        int(m.group(3)), int(m.group(4))

    ctx.log("-- DONE --")
    if dropped and trips:
        ctx.log("  ✅ PASS: the supervisor dropped PE5 after %d ms (trip_ms=%d) while the foreground was "
                "wedged AND feeding the watchdog." % (elapsed, trip_ms))
        ctx.log("  Expect E_PA_RUNAWAY in the fault delta below. benchctl will mark the run SUSPECT for"
                " it — that flag is correct in general and WRONG here: this is the one recipe whose"
                " pass condition IS a raised fault. A clean fault count would mean the test FAILED.")
        rc = 0
    elif dropped:
        ctx.log("  ⚠ AMBIGUOUS: PE5 dropped after %d ms but the trip counter did not move. Something "
                "other than the supervisor cleared it — do NOT record this as a pass." % elapsed)
        rc = 1
    else:
        ctx.log("  ⛔ FAIL: the PA stayed enabled for the whole %d ms wedge. THE INTERLOCK DID NOT FIRE. "
                "The independent escape ended the test — that is the backstop, not the feature." % elapsed)
        rc = 1

    # Corroborate from the fault ring, which is the durable record and survives a console that gave up: E-0501
    # carries `a` = seconds the PA had been hot at the trip.
    st = B.mon(sid, "fault", read_secs=12) or ""
    for ln in st.replace("\r", "\n").split("\n"):
        if "0501" in ln or "PA ran past" in ln:
            ctx.log("  fault ring: " + " ".join(ln.split())[:140])
    return rc

"""calspan — how wide is ONE AT1846S VCO calibration valid? Non-keying, RX only.

Why this is the pivotal hopping measurement: the SCT keeps frame sync through a mid-call retune (so in-call hopping is
not ruled out), and a retune costs 11.55 ms. Against DMR that means a 30 ms SLOT fits comfortably but the ~2.5 ms GUARD
INTERVAL does not.

The gap is the calibration. at1846s_vco_cal_reg27() carries stock's 10 ms delay between the first and second write, so
the cal is roughly 10 of those 11.55 ms, and a cal-free retune should land near 1.5 ms, inside the guard interval.
Whether the cal may be skipped depends entirely on how far one calibration reaches.

This also sizes the hop set empirically: the delta at which the PLL stops locking on the previous cal is the widest
span a cal-free hop can cover.

HOW TO READ IT
  * every step LOCKs, cost ~1-2 ms  -> one cal spans at least that range. Guard-interval hopping is
    reachable, and the hop set may be as wide as the sweep.
  * locks then fails at +N kHz      -> N is the hop-set ceiling for cal-free hopping. Hop wider than
    that and each hop must pay the ~10 ms cal, which only fits a 30 ms slot, not a guard.
  * fails immediately               -> a cal is required per frequency; guard-interval hopping is out
    and per-slot hopping is the ceiling.
  * LOCKs but the cost stays ~11 ms -> the fast path is not actually being taken; the measurement is
    invalid, not a result. Check rf_tune's gate before believing it.

Note: a locked PLL is necessary, not sufficient. reg 0x0D[15] says the loop is locked, not that the carrier is clean
or on-frequency at the far end. A pass here earns a link test (transmit on BASE's cal at BASE+delta and confirm the
receiver still delivers); it does not replace one.

Non-keying: rf_tune() does not key the PA, so nothing is emitted. Exit 1 only when no rows parse.

Args: who=tx|rx (default tx)  base=440000 (kHz)  step=250 (kHz)  n=12 (steps)
"""
import os, re, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import benchctl as B

RX_REQUIRED = False

ROW = re.compile(r"\+(\d+)\s+(\d+)\s+(LOCK|unlock)\s+(\d+)")


def run(ctx, args):
    who = args.get("who", "tx")
    sid = B.TX_ID if who == "tx" else B.RX_ID
    base = args.get("base", "440000")
    step = args.get("step", "250")
    n = args.get("n", "12")

    ctx.log("calspan: cal ONCE at %s kHz, then retune WITHOUT cal in +%s kHz steps (x%s)"
            % (base, step, n))
    ctx.log("  non-keying: rf_tune does not key the PA")

    B.mon(sid, "rf full", read_secs=25)
    out = B.mon(sid, "rf calspan %s %s %s" % (base, step, n), read_secs=90) or ""

    rows = []
    for ln in out.replace("\r", "\n").split("\n"):
        t = " ".join(ln.split())
        if t:
            ctx.log("  " + t[:100])
        m = ROW.search(t)
        if m:
            rows.append((int(m.group(1)), int(m.group(2)), m.group(3) == "LOCK", int(m.group(4))))

    if not rows:
        ctx.log("  ⛔ no rows parsed — the command did not run or its format changed. No verdict.")
        return 1

    locked = [r for r in rows if r[2]]
    costs = [r[3] for r in locked]
    ctx.log("-- DONE --")
    ctx.log("  %d step(s), %d locked" % (len(rows), len(locked)))
    if costs:
        ctx.log("  cal-free retune cost: min=%d us  max=%d us  (a cal'd retune measured 11552 us)"
                % (min(costs), max(costs)))
    if len(locked) == len(rows):
        ctx.log("  => ONE CAL SPANS AT LEAST +%d kHz. Guard-interval hopping is reachable if the cost "
                "above is inside ~2.5 ms; the hop set may be at least this wide." % rows[-1][0])
        ctx.log("  ⚠ PLL lock is necessary, NOT sufficient — earn it with T3b (a real link on BASE's "
                "cal at BASE+delta) before designing on it.")
    elif locked:
        ctx.log("  => CEILING FOUND: one cal reaches +%d kHz, fails at +%d kHz. That is the hop-set "
                "ceiling for cal-free hopping." % (locked[-1][0], rows[len(locked)][0]))
    else:
        ctx.log("  => a cal is needed at EVERY frequency: guard-interval hopping is out, per-slot "
                "(30 ms, which fits the 11.55 ms cal'd retune) is the ceiling.")
    if costs and min(costs) > 5000:
        ctx.log("  ⚠ costs are near the cal'd figure — the fast path may not be taken at all. Verify "
                "rf_tune's gate before believing this run.")
    return 0

"""sqmeasure — stock's squelch noise-floor sampling on BOTH radios. Non-keying, applies nothing.

Why: the SQ_LEVEL (0x6c) OOBE_LO this firmware ships is a frozen constant, where stock CALIBRATES it per unit.
Correcting OOBE_HI to stock's per-mode values fixes the gate on this bench, but does not make the low threshold right:
the constant is one radio's answer replayed onto every unit (R-S2).

Before building a calibration, measure: how far is that constant from EACH radio's actual noise floor?
Two radios is the smallest sample that can show unit-to-unit spread at all, and if the two disagree
with each other, no single constant can be right for both — which settles the question outright.

The radio does stock's sampling half: force all four OOBE thresholds to 0xFFFF so it sees the true
floor, settle 2 s, take N samples of the 0x6c QUERY, sort descending, report the 2nd-highest (stock
dispatch cmd 0x19) and the MEDIAN (cmd 0x0d). It restores the shipped record before returning.

⚠ Which percentile applies to our digital RX is NOT established — both are reported, neither chosen.
Non-keying: reads a config field. Nothing touches the PA.

Args: [n=<samples>] [open=1] [pulse=1]
"""
import re

import benchctl as B

RX_REQUIRED = False

# The fields are printed across several console lines; match them independently rather than as one rigid sequence
# (a single ordered match fails on real output, and a run that HAS the data reports "could not parse both radios").
FLD = {k: re.compile(k + r"=0x([0-9a-fA-F]+)") for k in ("max", "2nd", "median", "min")}
# Stock's FIVE-POSITION WALK: its calibration command 0x19 does not "pick the 2nd-highest": it STARTS there and walks
# samples 1/25/49/73/97 of 100 descending, requiring each to verify, and RETURNS THE FIFTH. Reporting only 2nd and
# median cannot say what stock would choose.
WALK = re.compile(r"stock cmd 0x19 walk[^:]*:((?:\s+0x[0-9a-fA-F]+){5})")
FROZEN = re.compile(r"frozen OOBE_LO=0x([0-9a-fA-F]+)")
NS = re.compile(r"samples=(\d+)")
# The firmware's own failed-read count (the line sqbisect reads): a run where 6-7 of 20 samples are the 0x40 sentinel
# would otherwise still print a confident floor.
BAD = re.compile(r"failed 0x6c reads:\s*(\d+)\s+of\s+(\d+)")


def run(ctx, args):
    # `open=1` forces the thresholds to 0xFFFF first, which on this hardware PEGS the reading at 0x7fff (a
    # reproducible finding, not a floor). It is also the REPAIR: that path RESTORES the shipped 0x6c record on the
    # way out, so it re-seats a radio left holding opened thresholds by an interrupted earlier run (the signature:
    # one radio reading a pegged 0x7fff on every sample while the other reads a stable 0x16b8).
    n = args.get("n")
    # Any flag forces an explicit count of 100 when n= is not given: stock samples exactly 100, and the five-position
    # walk is only stock-exact at 100 (at any other count the firmware scales the indices and says so). A flag about
    # opening the thresholds must not quietly change the sample size. `pulse=1` sends CARRIER_READY 0x02 before EACH
    # sample. The count must be present whenever ANY flag is, because the firmware parses it positionally at argv[2]
    # (`sq measure pulse` would read "pulse" as the count).
    cmd = "sq measure" + (" %s" % (n or "100") if (n or args.get("open") or args.get("pulse")) else "")
    if args.get("open"):
        cmd += " open"
    if args.get("pulse"):
        cmd += " pulse"
    out = {}
    bad = {}
    for nm, sid in (("TX", B.TX_ID), ("RX", B.RX_ID)):
        ctx.log("%s (%s): %s" % (nm, sid, cmd))
        r = B.mon(sid, cmd, read_secs=90, idle_gap=40.0) or ""
        for ln in r.replace("\r", "\n").split("\n"):
            t = " ".join(ln.split())
            if t and not t.startswith(">"):
                ctx.log("  " + t[:150])
        flat = " ".join(r.split())
        vals = {k: (int(p.search(flat).group(1), 16) if p.search(flat) else None) for k, p in FLD.items()}
        fz = FROZEN.search(flat)
        ns = NS.search(flat)
        wk = WALK.search(flat)
        walk = [int(x, 16) for x in re.findall(r"0x([0-9a-fA-F]+)", wk.group(1))] if wk else None
        bd = BAD.search(flat)
        bad[nm] = (int(bd.group(1)), int(bd.group(2))) if bd else None
        if all(v is not None for v in vals.values()) and fz and ns:
            out[nm] = (int(ns.group(1)), vals["max"], vals["2nd"], vals["median"], vals["min"],
                       int(fz.group(1), 16), walk)

    if len(out) != 2:
        ctx.log("  ⛔ could not parse both radios — no verdict.")
        return 1

    ctx.log("-- DONE --")
    for nm in ("TX", "RX"):
        if bad.get(nm) is None:
            ctx.log("  ⚠ %s: no 'failed 0x6c reads' line — cannot say how many samples were real. UNQUALIFIED" % nm)
        elif bad[nm][0]:
            ctx.log("  ⛔ %s: %d of %d samples were FAILED reads (the 0x40 sentinel) — this floor is NOT a measurement"
                    % (nm, bad[nm][0], bad[nm][1]))
        else:
            ctx.log("  %s: 0 of %d samples failed — every sample is a matched reply" % (nm, bad[nm][1]))
    frozen = out["TX"][5]
    for nm in ("TX", "RX"):
        ns_, mx, second, med, mn, _, walk = out[nm]
        ctx.log("  %s floor: max=0x%04x 2nd=0x%04x median=0x%04x min=0x%04x  (n=%d)"
                % (nm, mx, second, med, mn, ns_))
        if walk:
            ctx.log("    stock 0x19 walk %s -> stock's answer = 0x%04x%s"
                    % (" ".join("0x%04x" % w for w in walk), walk[-1],
                       "" if ns_ == 100 else "   ⚠ n!=100, indices SCALED — not stock-exact"))
        else:
            ctx.log("    ⚠ no five-position walk in the output — an older firmware; "
                    "the 2nd-highest alone cannot say what stock would choose")
    ctx.log("  frozen OOBE_LO = 0x%04x" % frozen)

    # The decisive comparison is BETWEEN the radios: if they disagree, no constant can serve both.
    d_med = abs(out["TX"][3] - out["RX"][3])
    d_2nd = abs(out["TX"][2] - out["RX"][2])
    ctx.log("  unit-to-unit spread: median %d, 2nd-highest %d" % (d_med, d_2nd))
    if d_med > 0x100 or d_2nd > 0x100:
        ctx.log("  => THE TWO RADIOS DISAGREE. No single constant can be correct for both; the "
                "per-unit calibration is required, not optional.")
    else:
        ctx.log("  => the two floors are close. A constant may be accidentally adequate on THESE two "
                "units — which says nothing about a third. Note it as luck, not as correctness.")
    for nm in ("TX", "RX"):
        med = out[nm][3]
        ctx.log("  %s: frozen constant is %+d from this radio's median floor" % (nm, frozen - med))

    # The comparison that matters: the frozen constant against what stock's own algorithm would have returned on
    # THIS radio (the 5th walk position), not against the median.
    if all(out[nm][6] for nm in ("TX", "RX")):
        for nm in ("TX", "RX"):
            ans = out[nm][6][-1]
            ctx.log("  %s: frozen constant is %+d from what stock's 0x19 walk would return here "
                    "(0x%04x)" % (nm, frozen - ans, ans))
        d_ans = abs(out["TX"][6][-1] - out["RX"][6][-1])
        ctx.log("  unit-to-unit spread on stock's OWN answer: %d" % d_ans)
    return 0

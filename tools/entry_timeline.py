#!/usr/bin/env python3
"""Build a mode-entry timeline from a stock stream capture: is each step EVENT-GATED or FIXED-PACED?

THE QUESTION is "does stock wait a fixed time here, or gate on a signal?" A stream capture
answers it without a radio, because every command and every reply is timestamped. The trick is to
separate two very different quantities that a naive "time between commands" conflates:

  reply latency  = TX -> its RX reply. This is the SCT's OWN work time. Not stock's choice.
  post-reply gap = that RX -> the NEXT TX. This IS stock's choice, and it is the answer:
                     ~2 ms   -> EVENT-GATED: stock proceeded the moment the reply landed.
                     tens of ms, consistent -> FIXED PACE: stock waited on a clock, not a signal.

Reading only the command-to-command interval would report the 1579 ms AMBE bank load as "stock waits
1579 ms", which is the wrong lesson entirely: stock waits for the REPLY, and the reply happens to take
1579 ms. The firmware cannot copy the number — it has to copy the mechanism.

Usage: entry_timeline.py <decoded-stream.txt> [--compare]
       --compare also prints our own fixed delays for the same fields.
"""
import re, sys, pathlib

ROW = re.compile(r"^\s*([\d.]+)\s+(\d+)\s+HPI-(TX|RX)\s+len=(\d+)\s+type=([0-9a-f]+)\s+field=([0-9a-f]+)\s+(\S+)(?:\s+\[(\w+)\])?")

# our own fixed delays for the same fields (firmware/monitor), for --compare
OURS = {("00", "10", "04"): ("engine.inc.c:3168 / audio.inc.c:2142", 2500),
        ("00", "12", "00"): ("engine.inc.c:3169 / audio.inc.c:2143", 100),
        ("00", "2d", "01"): ("engine.inc.c:3170 / audio.inc.c:2144", 200),
        ("00", "10", "0c"): ("audio.inc.c:2145", 200)}

def parse(path):
    out = []
    for ln in pathlib.Path(path).read_text(errors="replace").splitlines():
        m = ROW.match(ln)
        if m:
            t, idx, dr, ln_, typ, fld, body, name = m.groups()
            out.append({"t": float(t), "i": int(idx), "dir": dr, "type": typ,
                        "fld": fld, "body": body, "name": name or ""})
    return out

def main():
    if len(sys.argv) < 2:
        print(__doc__); return 2
    recs = parse(sys.argv[1])
    if not recs:
        print("no records parsed — is this a flat-stream decode?"); return 1
    compare = "--compare" in sys.argv

    # pair each TX with the next RX; then measure that RX -> the following TX
    steps = []
    for i, r in enumerate(recs):
        if r["dir"] != "TX":
            continue
        rep = next((x for x in recs[i + 1:] if x["dir"] == "RX"), None)
        if rep is None:
            continue
        nxt = next((x for x in recs[recs.index(rep) + 1:] if x["dir"] == "TX"), None)
        val = r["body"][-2:] if len(r["body"]) >= 2 else ""
        steps.append({"i": r["i"], "type": r["type"], "fld": r["fld"], "val": val,
                      "name": r["name"], "lat": rep["t"] - r["t"],
                      "gap": (nxt["t"] - rep["t"]) if nxt else None})

    gaps = [s["gap"] for s in steps if s["gap"] is not None]
    floor = min(gaps) if gaps else 0.0
    print("mode-entry timeline: %d commands, %.3f ms span" % (len(steps), recs[-1]["t"] - recs[0]["t"]))
    print("  post-reply floor (bus turnaround) = %.3f ms — a gap at the floor means EVENT-GATED\n" % floor)
    print("  %-4s %-5s %-4s %-16s %10s %10s  %s" % ("#", "type", "fld", "name", "reply_ms", "gap_ms", "verdict"))
    for s in steps:
        if s["gap"] is None:
            continue
        # "event-gated" = stock moved on within a hair of the bus floor
        ev = s["gap"] <= max(floor * 1.6, floor + 1.0)
        print("  %-4d %-5s %-4s %-16s %10.3f %10.3f  %s"
              % (s["i"], s["type"], s["fld"], s["name"][:16], s["lat"], s["gap"],
                 "EVENT-GATED" if ev else "fixed pace"))
        if compare:
            key = (s["type"], s["fld"], s["val"])
            if key in OURS:
                where, ms = OURS[key]
                print("       %s-> OURS: rf_msdelay(%d) at %s   [stock spent %.0f ms and it was the REPLY, not a wait]"
                      % (" " * 34, ms, where, s["lat"]))
    return 0

if __name__ == "__main__":
    sys.exit(main())

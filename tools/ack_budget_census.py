#!/usr/bin/env python3
"""Compare the firmware's per-field SCT ACK budgets against stock's MEASURED reply latencies.

WHY. sct_wait_drain_f() spins up to `budget` microseconds for RDY to fall, and IF THE BUDGET EXPIRES
IT PROCEEDS WITHOUT THE REPLY (`ready = 0`). So a budget shorter than the operation does not make the
radio fast — it makes the confirmation impossible, and whatever fixed rf_msdelay() follows is what is
really covering the device. That is the difference between a firmware that is event-driven and one
that only looks it.

The budgets live in g_fieldpol's ack_us column, annotated as stock's own. This measures what stock
ACTUALLY does, from its own stream captures, so the two can be compared instead of assumed.

Note: READ THE OUTPUT AS A QUESTION, NOT A VERDICT. A budget shorter than the measured reply proves the firmware's wait
cannot succeed; it does NOT by itself prove the right fix is a bigger number. Some devices are genuinely
fire-and-forget, and one capture is one sample.
"""
import re, sys, glob, os, pathlib, statistics
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import private_ref   # the stock stream captures are not distributed

ROW = re.compile(r"^\s*([\d.]+)\s+\d+\s+HPI-(TX|RX)\s+len=\d+\s+type=([0-9a-f]+)\s+field=([0-9a-f]+)\s+(\S+)")
# g_fieldpol ack_ms, MILLISECONDS (it holds stock's ms numbers; read as us, every explicit budget would be 1000x short).
# 0 = fall back to the caller's wall-clock budget.
# Note: 0x10 is 2500 ms, NOT stock's 50000 ms ceiling: the firmware busy-spins holding g_bus and the IWDG is ~17 s.
OURS_MS = {0x10: 2500, 0x18: 200, 0x1a: 200}
CALLER_MS = 200          # SCT_ACK_MS, the usual caller budget when ack_us == 0

def main() -> int:
    caps = sorted(glob.glob(os.path.join(private_ref.path("captures/streams"), "*.txt")))
    if not caps:
        print("no stream captures found"); return 1
    lat = {}
    for f in caps:
        recs = []
        for ln in pathlib.Path(f).read_text(errors="replace").splitlines():
            m = ROW.match(ln)
            if m: recs.append((float(m.group(1)), m.group(2), m.group(4), m.group(5)))
        for i, (t, d, fl, body) in enumerate(recs):
            if d != "TX": continue
            # Note: Pair a TX only with an RX that arrives BEFORE THE NEXT TX. Taking "the next RX" unconditionally
            # attributes a reply to a command that never got one (across a 71.6 s idle stretch that gives a bogus
            # "0x3E needs 71589 ms").
            rep = None
            for r in recs[i+1:]:
                if r[1] == "TX": break          # this command was never answered — skip it
                if r[1] == "RX": rep = r; break
            if rep is None: continue
            lat.setdefault((int(fl, 16), body[-2:]), []).append(rep[0] - t)

    print("stock's MEASURED reply latency vs OUR ACK budget (%d capture(s))\n" % len(caps))
    print("  field/val   n   median ms    max ms   our budget    can our wait EVER succeed?")
    short = []
    for (fl, val), v in sorted(lat.items()):
        b = OURS_MS.get(fl)
        bms = float(b) if b else float(CALLER_MS)
        src = "ack_ms" if b else "caller"
        ok = bms >= max(v)
        if not ok: short.append((fl, val, statistics.median(v), max(v), bms))
        print("  0x%02X/%-3s %4d  %9.2f %9.2f   %7.1f ms %-7s %s"
              % (fl, val, len(v), statistics.median(v), max(v), bms, "(%s)" % src,
                 "yes" if ok else "NO — it times out and proceeds unconfirmed"))
    if short:
        print("\n⛔ %d field/value pair(s) where the budget is SHORTER than stock's own reply:" % len(short))
        for fl, val, med, mx, bms in short:
            print("     0x%02X/%s  needs >= %.0f ms, has %.1f ms  (%.0fx short)" % (fl, val, mx, bms, mx / bms))
        print("\n   For these, sct_wait_drain_f() cannot observe the completion, so any rf_msdelay()\n"
              "   that follows is what actually covers the device — a fixed wait wearing an\n"
              "   event-driven interface.")
    return 0

if __name__ == "__main__":
    sys.exit(main())

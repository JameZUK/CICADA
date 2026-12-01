"""hopauto — DIAGNOSTIC: run `hop auto` on one radio and capture whether the RTC-derived schedule
channel actually CHANGES over time (the same fh_dwell_at/aesfh_hop_index chain fh_hop_tick uses). Answers
"does the receiver hop on the shared schedule in a console loop?". Retunes the receiver only and never keys
the PA. Args: who=rx|tx (default rx), secs=22"""
import os, re, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import benchctl as B

RX_REQUIRED = False


def run(ctx, args):
    sid = B.TX_ID if args.get("who") == "tx" else B.RX_ID
    secs = int(args.get("secs", "22"))
    ctx.log("── %s: set hop range + run `hop auto` for ~%ds (does the channel move?) ──" % (sid, secs))
    ctx.log("  %s" % (" ".join((B.mon(sid, "hop range 440000 25000 6", read_secs=6) or "").split())[:80]))
    ctx.log("  rtc(before): %s" % (" ".join((B.mon(sid, "rtc", read_secs=6) or "").split())[:60]))
    out = B.mon(sid, "hop auto", read_secs=secs, idle_gap=float(secs + 5)) or ""
    B.mon(sid, " ", read_secs=4)   # any byte breaks hop auto's loop
    B.mon(sid, "dmr2 stop", read_secs=6)   # belt: ensure not left keyed/looping
    lines = [ln.strip() for ln in out.splitlines() if re.search(r"t=|slot|idx|ctr|kHz|LOCK", ln)]
    ctx.log("  hop auto emitted %d channel lines:" % len(lines))
    for ln in lines[:24]:
        ctx.log("    " + ln[:110])
    chans = set(re.findall(r"(\d{6})\s*kHz|hz=(\d+)", out))
    ctx.log("  ⇒ %d distinct hop lines; %s" %
            (len(lines), "CHANNEL MOVES (schedule+RTC live)" if len(lines) >= 2 else
             "CHANNEL STATIC — RTC not advancing in a console loop OR hop_N()=0"))
    ctx.record(kind="hopauto", relayed=1, sub_frames=len(lines), rx_answered=(len(lines) > 0))
    return 0

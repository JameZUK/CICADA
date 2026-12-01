#!/usr/bin/env python3
"""frame_diff.py — WHICH frames are the extra ones? Diff a live run against the golden's 145-frame block.

THE QUESTION
  Same build, same bytes, same per-unit values — but versus the golden:
      nframes        147, 147, 148   ->  161
      median_gap_us  2094            ->  3080
      span_us        17.1M           ->  23.0M
  `golden_wire check` reports the 145-frame structural block "found intact", so the run is THE GOLDEN
  SEQUENCE PLUS ~16 EXTRA FRAMES. The golden's own runs carried only 2-3 extra.

  So the question is precise and answerable: WHAT are the extra frames, and WHERE do they sit?
  That plausibly explains all three symptoms at once — more frames -> longer span, and if the extras
  land in the slow long-ACK group the median moves too. Ordinary fields unchanged at ~2.1 ms fit extra WORK, not a
  global slowdown.

  Two outcomes, both actionable:
    * extras are RETRIES        -> the no-ACK / unanswered-write path
    * extras are a REPEATED BLOCK -> entry is running a stage twice

WHY IT IMPORTS golden_wire
  Frame parsing and the structural tokenisation (per-unit values and the radio's own DMR ID) must be
  BYTE-IDENTICAL to how the golden was recorded, or the diff invents differences that are not there.
  Reusing the recorder's own functions is the only way to guarantee that. Re-implementing a parser
  next to an existing one is the exact defect class benchlib.py exists to stop.

  frame_diff.py [--serial <id>] [--golden dmr_tx]
"""
import json
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import golden_wire as G          # noqa: E402  — parsing MUST come from the recorder itself
import benchlib as B             # noqa: E402


def opt(n, d):
    return sys.argv[sys.argv.index(n) + 1] if n in sys.argv else d


def main():
    serial = opt("--serial", B.tx_id())
    name = opt("--golden", "dmr_tx")
    ref = json.load(open(os.path.join(G.GOLDEN_DIR, f"{name}.json")))
    gold = ref["frames"]
    print(f"golden '{name}' recorded {ref['stamp']} — {len(gold)} structural frames")
    print(f"        its own runs: nframes {[m['nframes'] for m in ref['run_metrics']]}, "
          f"median_gap {[m['median_gap_us'] for m in ref['run_metrics']]}\n", flush=True)

    # capture() returns ((frames, metrics), status) — the pair is nested one level.
    res, why = G.capture(serial)
    if res is None:
        print(f"VOID: {why}")
        return 1
    frs, metrics = res
    rid = G.radio_id_hex(serial)
    live = [G.canon_line(f, rid) for f in frs]
    print(f"  live run: {len(live)} frames, median_gap {metrics.get('median_gap_us')}, "
          f"span {metrics.get('span_us')}, dev {metrics.get('dev')}, "
          f"inbound {metrics.get('inbound')}", flush=True)

    # THE WINDOW CONFOUND — CHECK THIS BEFORE READING ANY FRAME-COUNT DELTA.
    # `sct tape` is a FIXED 3000-record window counting BOTH directions. If the SCT sends FEWER inbound bytes, more of
    # the window is available for outbound frames and the capture simply reaches FURTHER INTO THE RUN — which looks
    # exactly like "extra frames" while nothing extra was done (tail_diff.py's header warns about this class).
    gi = [m["inbound"] for m in ref["run_metrics"]]
    gf = [m["nframes"] for m in ref["run_metrics"]]
    print(f"  golden   : {sum(gf)/len(gf):.0f} frames avg, inbound {gi}")

    # locate the golden block inside the live sequence
    i, j, ln = G.lcsubstr(live, gold)
    print(f"  golden block of {len(gold)} matched {ln} frames at live #{i} (golden #{j})")
    if ln < len(gold):
        print(f"  ⚠ only {ln}/{len(gold)} of the golden block matched — the structure ALSO diverges, "
              f"so this is not purely 'extra frames'.")

    before, after = live[:i], live[i + ln:]
    print(f"\n  EXTRA FRAMES: {len(before)} before the block, {len(after)} after it "
          f"({len(before)+len(after)} total)")

    def show(tag, seq, base):
        if not seq:
            print(f"\n  {tag}: none")
            return
        print(f"\n  {tag} ({len(seq)}):")
        for k, l in enumerate(seq):
            print(f"    live #{base+k:<4} {l}")

    show("BEFORE the golden block", before, 0)
    show("AFTER the golden block", after, i + ln)

    # THE WINDOW-CONSERVATION TEST — the verdict, not a footnote.
    # `sct tape` is a FIXED 3000-record window counting BOTH directions. If the extra outbound frames cost the SAME
    # number of bytes as the inbound shortfall, the window is CONSERVED: nothing extra was done, the capture merely saw
    # FURTHER into the same run because the SCT answered less (measured: 14 extra frames = 126 bytes; inbound 1102 vs
    # golden 1228 = -126 bytes; delta ZERO). Without this test the frame-count delta reads as "the firmware is doing
    # extra work", the opposite of the truth.
    def frame_bytes(lines):
        n = 0
        for l in lines:
            parts = l.split()
            if len(parts) >= 2:
                n += 3 + 2 + 1 + int(parts[1], 16)     # magic + len + type + payload
        return n

    cost = frame_bytes(before) + frame_bytes(after)
    g_in = sum(gi) / len(gi)
    short = g_in - metrics.get("inbound", g_in)
    print("\n" + "=" * 78)
    print(f"  WINDOW CONSERVATION: extra outbound frames cost {cost} bytes; inbound is {short:+.0f} "
          f"bytes vs golden ({metrics.get('inbound')} vs {g_in:.0f})")
    if abs(cost - short) <= max(30, 0.25 * cost):
        print(f"  ==> WINDOW ARTEFACT (residual {abs(cost-short):.0f} bytes). The firmware is NOT doing")
        print("      extra work. The REAL finding is the INBOUND SHORTFALL: the SCT is answering us")
        print(f"      {100*short/g_in:.1f}% less than when the golden was recorded. Chase THAT — it is")
        print("      the same direction as the raised median gap and the longer span.")
    else:
        print(f"  ==> NOT explained by the window (residual {abs(cost-short):.0f} bytes). The extra")
        print("      frames are genuine additional work; identify what emits them.")

    # is the tail a REPEAT of the head of the golden block?
    if after:
        rep = 0
        while rep < min(len(after), len(gold)) and after[rep] == gold[rep]:
            rep += 1
        print("\n" + "=" * 78)
        if rep >= 3:
            print(f"  THE TRAILING {rep} FRAMES ARE A VERBATIM REPEAT OF THE GOLDEN BLOCK'S OPENING.")
            print("    ⇒ the sequence is STARTING AGAIN — entry is being re-entered, not retried.")
            print("    Look at what re-triggers channel entry after the call, not at the ACK path.")
        else:
            from collections import Counter
            fld = Counter(l.split()[2] for l in after if len(l.split()) > 2)
            print(f"  trailing frames are NOT a restart. Field histogram: {dict(fld)}")
            print("    ⇒ if one field dominates, that field is being re-sent — look at its ACK/retry")
            print("      path (stock's ACK wait propagates an unanswered write).")
    return 0


if __name__ == "__main__":
    sys.exit(main())

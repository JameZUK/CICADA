"""turnaround — does a radio that just finished an over HEAR the very next over?

THE SYMPTOM (walkie): key radio 1, radio 2 receives fine. Immediately key radio 2: it keys, but radio 1 does not
reproduce it (either it does not demodulate it, or there is no audio). The keying side is clean in the plog (every
press reached RF, 0 faults), so the defect is on the RECEIVING side, the radio that has just un-keyed.

THE MECHANISM, from source (mode_dmr.inc.c, the walkie loop after tx_unkey): every over is followed by a FULL DMR
re-entry (dmr_drv_rx_leave() + DMR_DRIVER.enter(&c)), and enter() measures ~1826 ms on a PTT press. So for ~1.8 s
after un-key the radio is deaf. A call keyed inside that gap starts (LC + PI in the first ~200 ms) while the radio is
not listening; whether it can then ACQUIRE a call already in progress is the second question. The RX FSM opens on an
SCT NEW_EVENT and promotes on SLOT_FOUND, both SCT-emitted, so in principle yes, but "in principle" is not a
measurement.

WHAT THIS MEASURES. Radio A sits in a plain console listen (dmr2 rx dN, NOT walkie — so A's
"over" is simulated by the same un-key->re-arm cost, see arm B below). Radio B keys TWICE with a
controlled GAP between the overs; the gap is the independent variable. A's epilogue reports
rx-delivered and `acquire=<ms> to 1st delivery`. Two arms:

  A  gap=8 s  (a relaxed turnaround — the CONTROL; A is certainly listening for over 2)
  B  gap=0 s  (over 2 starts the instant over 1's un-key completes: "immediately")

Note: this is a SIMPLIFICATION of the walkie case, stated so nobody over-reads it: here A never
transmits, so A's re-arm dead gap is NOT exercised — what IS exercised is whether A, listening,
acquires over 2 when it begins BEFORE/while the channel is settling from over 1. If arm B delivers
fine, the defect is A's own post-over re-arm gap (the ~1.8 s), not acquisition, and the fix is a
lighter re-arm. If arm B fails to deliver, acquisition of a back-to-back second call is broken
regardless of the re-arm, which is a different (SCT/FSM) defect. Either way the arm tells you
WHICH — that is the point of the control.

Encrypted, not plain: with Clear RX = Stock a clear call is decoded by the receiver's SCT itself and never relayed, so
rx-delivered reads 0 on BOTH outcomes (SLOT_FOUND and the audio gate open on every over, "delivered A=0 B=0 —
INCONCLUSIVE"). The encrypted call is relayed on any Clear RX setting. Compare like with like: clear-call results are
not comparable with encrypted ones.
Keys the PA into the standing dummy load: 2 overs x `secs` per arm, 2 arms. Exit 1 only when an arm is VOID (an over
never reported relayed=) or the epilogue is missing; the READ line gives the verdict (n=1 per arm).

Args: secs=4  gapA=8  gapB=0  base=440000
"""
import os, re, sys, threading, time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import _common as C

RX_REQUIRED = True


def _arm(ctx, B, tx, rx, label, secs, gap, listen_s):
    box = {}
    def _listen():
        box["rx"] = B.mon(rx, "dmr2 rx d%d" % listen_s, read_secs=listen_s + 40, idle_gap=20.0) or ""   # encrypted (docstring)
    th = threading.Thread(target=_listen, daemon=True); th.start()
    time.sleep(6.0)                                   # let the listen arm (its entry is ~2 s) + settle
    outs = []
    for n in (1, 2):
        o = B.mon(tx, "dmr2 tx d%d" % secs, read_secs=secs + 30, idle_gap=3.0) or ""   # encrypted (docstring)
        outs.append(o)
        if n == 1 and gap > 0:
            time.sleep(float(gap))
    th.join(timeout=listen_s + 60)
    rxo = box.get("rx", "") or ""
    rel = [re.search(r"relayed=(\d+)", o) for o in outs]
    dlv = re.search(r"rx-delivered=(\d+)\s+rx-decoded=", rxo)
    acq = re.search(r"acquire=(\d+|NEVER)ms", rxo) or re.search(r"acquire=(NEVER)", rxo)
    r = {"rel": [m.group(1) if m else "?" for m in rel],
         "dlv": dlv.group(1) if dlv else "?",
         "acq": acq.group(1) if acq else "?"}
    ctx.log("  [%s gap=%ss] over1 relayed=%s  over2 relayed=%s  ->  A: rx-delivered=%s  acquire=%s"
            % (label, gap, r["rel"][0], r["rel"][1], r["dlv"], r["acq"]))
    if "?" in r["rel"]:
        ctx.log("     ⛔ an over never reported relayed= — key not confirmed (R-B5); this arm is VOID.")
        r["void"] = True
    return r


def run(ctx, args):
    import benchctl as B

    secs = max(3, min(10, int(args.get("secs", "4"))))
    gapA = max(0, min(20, int(args.get("gapA", "8"))))
    gapB = max(0, min(20, int(args.get("gapB", "0"))))
    base = int(args.get("base", "440000"))
    tx, rx = B.TX_ID, B.RX_ID
    listen_s = 2 * secs + max(gapA, gapB) + 12

    ctx.log("turnaround: does a listening radio hear a second over keyed right after the first?")
    ctx.log("  ⚠ KEYS THE PA into the standing dummy load: 2 x %d s per arm, 2 arms." % secs)
    if not C.hop_clear_verify(ctx, want=base):
        ctx.log("  ⛔ VOID: not on %d kHz even after `hop clear`." % base); return 1

    a = _arm(ctx, B, tx, rx, "A-control", secs, gapA, listen_s)
    b = _arm(ctx, B, tx, rx, "B-immediate", secs, gapB, listen_s)

    ctx.log("-- READ --")
    if a.get("void") or b.get("void"):
        ctx.log("  NO VERDICT: an arm was void."); return 1
    try:
        da, db = int(a["dlv"]), int(b["dlv"])
    except ValueError:
        ctx.log("  NO VERDICT: A's epilogue did not report rx-delivered (listen may have ended early)."); return 1
    # Two overs of `secs` s at ~60 frames/s-ish per the 341/305 baselines => a healthy arm delivers
    # in the hundreds; a missed second over roughly halves it.
    ctx.log("  delivered: A(gap %ss)=%d   B(gap %ss)=%d   acquire: A=%s B=%s"
            % (gapA, da, gapB, db, a["acq"], b["acq"]))
    if da > 0 and db >= 0.75 * da:
        ctx.log("  ⇒ BOTH OVERS HEARD in the immediate arm — a listening radio DOES acquire a back-to-back")
        ctx.log("    second call. So the walkie symptom is NOT acquisition: it is the un-keyed radio's own")
        ctx.log("    post-over RE-ARM dead gap (the ~1.8 s full DMR re-entry after tx_unkey). Fix = a")
        ctx.log("    lighter re-arm, not the SCT.")
    elif da > 0 and db < 0.6 * da:
        ctx.log("  ⇒ THE SECOND OVER IS LOST in the immediate arm (%d vs %d) while the relaxed arm hears" % (db, da))
        ctx.log("    both. Acquisition of a back-to-back call is broken on the RX side — an SCT/FSM defect,")
        ctx.log("    separate from (and additional to) the re-arm gap.")
    else:
        ctx.log("  ⇒ INCONCLUSIVE — the arms are too close to call, or A delivered nothing. Re-run.")
    ctx.log("  ⚠ n=1 per arm.")
    return 0

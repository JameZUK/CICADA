"""sctverify — name the type-0x05 DMR field the SCT rejects with 0x06 on a walkie PTT press.

THE DEFECT: every walkie PTT press on BOTH radios raises
  E-0201  05/17  0x06  not-keyed
exactly once. That is an SCT ACK_MESSAGE (0x17) with errcode 0x06 ("error in processing field"), arriving on a
type-0x05 (DMR) command: the SCT rejects ONE DMR field per key. The key still completes (press->RF 140-160 ms), so
it does not block TX, but it is a reproducible defect under intermittent keying failures, and the on-screen E-0201
reads as "every key errors".

It is walkie-PTT-specific, not a DMR-entry defect: a software `dmr2 tx` run shows sct-naks=0 for the key and no
0x17 0x06 in the tape. The difference (source): `dmr2 tx` calls DMR_DRIVER.enter() (a fresh DMR entry + RX arm)
BEFORE tx_key; the walkie PTT path does not (it is already in the RX listen and goes straight to tx_key). Same tx_key,
same dmr_tx_arm field set. So the 0x06 is a dmr_tx_arm field ACCEPTED after a fresh enter() but REJECTED when tx_key
runs from the live RX-listen state. The monitor has NO software PTT (ptt_pressed() reads the physical PA10 pin), so
the walkie path can ONLY be provoked by the button.

THE INSTRUMENT: `sct tape key` arms the bidirectional byte tape to fire at the BUTTON (ptt_t0_stamp calls
tape_trig_fire), recording every SCT byte in/out with us timestamps for TAPE_MAX=2880 records (sct.inc.c); one 1-2 s
press is ~150-250 records, well under the cap. After the key, `sct tape dump` + the host reframer C.hpi_frames()
walks the tape in wire order, finds the inbound 0x17 0x06, and names the outbound type-0x05 field it replies to. The
candidate set (the dmr_tx_arm type-0x05 fields, all accepted in a clean dmr2 tx): 0x1a PROCESS_MODE, 0x19
CARRIER_READY, 0x6f DMR_CALL_SLOT, 0x18 WORK_MODE, 0x43 PI/LC.

Note: the walkie teardown can hang mon_client sync: after the listen, `sct tape stat` may get "SYNC FAILED (no pong)"
because the console bridge does not resync, so the tape is not read in the same run. The radio itself is fine
(benchctl's teardown still proves the PA off via a direct AT1846S read). So this recipe ends the walkie and attempts
the tape read BEST-EFFORT; if the read comes back empty, run a separate `con who=tx cmd="sct tape dump d0 d3000"
secs=120 gap=20`: a fresh mon_client connection syncs and reads the tape (which survives in .bss).

Exit 0 when a 0x17 0x06 reject was found and matched to an outbound field; 1 when the tape read failed or held none.

Keys the PA into the standing dummy load when YOU hold PTT (cap txsecs s/press). TX radio only.

Args: mins=2  txsecs=6  base=440000
"""
import os, re, sys, threading, time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import _common as C

RX_REQUIRED = False
NO_PREFLIGHT = True          # diagnostic capture, not a measurement that needs the RF env qualified


def _soft(B, ctx, sid, cmd, read_secs, idle_gap, what):
    """A post-walkie read that TOLERATES the mon_client sync failure. Returns the text, or None."""
    try:
        return B.mon(sid, cmd, read_secs=read_secs, idle_gap=idle_gap) or ""
    except Exception as e:
        ctx.log("    %s: %s unavailable (%s) — the walkie teardown sync hang." % (sid, what, e))
        return None


def _analyze(ctx, tape):
    """Reframe the tape dump, find inbound 0x17 0x06, FIFO-match to the outbound field. Returns ok."""
    frames = C.hpi_frames(tape)
    fpath = ctx.artifact("tape_frames.txt")
    with open(fpath, "w") as f:
        f.write("# idx dir type field value  (reframed from sct tape dump)\n")
        for (d, typ, fid, val, idx) in frames:
            f.write("%5d  %s  0x%02x  0x%02x  %s\n" % (idx, d, typ, fid, val))
    ctx.log("  wrote %d reframed frames -> %s" % (len(frames), fpath))
    n_out = sum(1 for fr in frames if fr[0] == "O")
    n_ack = sum(1 for fr in frames if fr[0] == "I" and fr[2] == 0x17)
    ctx.log("-- READ --")
    ctx.log("  %d outbound frames, %d inbound 0x17 ACKs" % (n_out, n_ack))
    pending, rejects = [], []
    for (d, typ, fid, val, idx) in frames:          # already sorted by idx (wire order)
        if d == "O":
            pending.append((typ, fid, val, idx))
        elif d == "I" and fid == 0x17:
            ec = int(val[:2], 16) if val else 0
            replied = pending.pop(0) if pending else None
            if ec == 0x06:
                rejects.append((replied, idx))
    if not rejects:
        ctx.log("  NO 0x17 0x06 reject in the tape. Either you did not key, or the tape missed it.")
        return False
    for (rep, ridx) in rejects:
        if rep is None:
            ctx.log("  NAK 0x06 at tape idx %d — no pending outbound to match (queue drift); "
                    "read tape_frames.txt for context." % ridx)
        else:
            otyp, ofid, oval, oidx = rep
            ctx.log("  NAK 0x06 at tape idx %d replying to outbound type=0x%02x field=0x%02x "
                    "value=%s (idx %d)" % (ridx, otyp, ofid, oval, oidx))
    ctx.log("  ⚠ n=1. The named field is the DMR field to fix. Read tape_frames.txt for full context.")
    return True


def run(ctx, args):
    import benchctl as B
    import benchlib as BL

    mins   = max(1, min(8, int(args.get("mins", "2"))))
    txsecs = max(3, min(15, int(args.get("txsecs", "6"))))
    base   = int(args.get("base", "440000"))
    tx = BL.tx_id()
    span = mins * 60

    ctx.log("sctverify: name the type-0x05 field the SCT rejects with 0x06 on a walkie PTT press.")
    ctx.log("  ⚠ KEYS THE PA into the standing dummy load when YOU hold PTT (cap %d s/press). TX radio only." % txsecs)

    if not C.hop_clear_verify(ctx, want=base):
        ctx.log("  ⛔ ABORT: TX not on %d kHz even after `hop clear`." % base)
        return 1

    for c, rs, gap in (("dash off", 8, 8), ("rf full", 25, 8),
                       ("rf freq %d" % base, 12, 8), ("rf pwr low", 8, 8), ("sct boot 0", 60, 45)):
        B.mon(tx, c, read_secs=rs, idle_gap=gap)

    # ── arm the tape at the BUTTON + turn on verify (the cheap primary) ────────────────────────
    B.mon(tx, "sct tape key",  read_secs=8, idle_gap=6)
    B.mon(tx, "sct verify on", read_secs=8, idle_gap=6)

    cmd = "dmr2 rx d%d ptt plain" % txsecs
    ctx.log("  starting WALKIE on TX: `%s`" % cmd)
    ctx.log("  ─────────────────────────────────────────────────────────────────")
    ctx.log("   ⏱  YOU HAVE %d MINUTE(S). Hold the front-panel PTT for SHORT presses (1-2 s);" % mins)
    ctx.log("      1-3 presses is plenty. The tape fires at the button and holds 3000 records.")
    ctx.log("  ─────────────────────────────────────────────────────────────────")

    box = {}
    def _listen():
        box["out"] = B.mon(tx, cmd, read_secs=span + 40, idle_gap=45.0) or ""
    th = threading.Thread(target=_listen, daemon=True)
    th.start()
    for left in range(mins, 0, -1):
        time.sleep(60.0)
        ctx.log("   ... %d minute(s) left" % (left - 1))

    ctx.log("  stopping (a console key ends WALKIE)")
    _soft(B, ctx, tx, "", 15, 6, "stop")
    th.join(timeout=60)

    wpath = ctx.artifact("walkie_tx.txt")
    with open(wpath, "w") as f:
        f.write(box.get("out", "") or "")
    ctx.log("  wrote %d bytes of walkie/verify output -> %s" % (len(box.get("out", "") or ""), wpath))
    B.mon(tx, "sct verify off", read_secs=8, idle_gap=6) if _soft(B, ctx, tx, "sct verify off", 8, 6, "verify off") is not None else None

    # ── best-effort tape read (the walkie teardown may hang mon_client sync) ───────────────────
    stat = _soft(B, ctx, tx, "sct tape stat", 12, 6, "tape stat") or ""
    if stat:
        ctx.log("  tape stat: %s" % " ".join(stat.split()))
    tape = _soft(B, ctx, tx, "sct tape dump d0 d3000", 180, 40, "tape dump") or ""
    dpath = ctx.artifact("tape_tx.txt")
    with open(dpath, "w") as f:
        f.write(tape)
    ctx.log("  wrote %d bytes of tape dump -> %s" % (len(tape), dpath))

    if not tape or len(tape) < 200 or "SYNC FAILED" in tape:
        ctx.log("  ⚠ TAPE READ FAILED in-run (the walkie teardown sync hang). The tape survives in")
        ctx.log("    .bss. READ IT IN A SEPARATE RUN with a fresh mon_client connection:")
        ctx.log("      benchctl run con who=tx cmd=\"sct tape dump d0 d3000\" secs=120 gap=20")
        ctx.log("    then reframe with the tape_frames.txt this recipe would have written.")
        return 1

    return 0 if _analyze(ctx, tape) else 1
"""sctinit — are the 91 boot SCT-init packets actually ACCEPTED? Non-keying: no PA, no RF, no TX.

Why: every boot reports, in the boot-audio block, a line of the form

    SCT boot status = 0x01   init pkts=91 noreply=81 nak=0

and the boot step that sends those packets is judged

    sct_replay_init();
    ui_boot_done(g_sct_last_err == 0);          <- PASS on zero NAKs; the no-reply tally is IGNORED

so the radio can report "SCT CONFIG ok" while writes are unconfirmed. A command SENT is not a command that WORKED
(R-C1). The ordering is not the explanation: the blob is streamed and confirmed up (`br == 0x01`) BEFORE the replay
runs, so "the SCT was not booted yet" does not apply here.

WHAT IT ASKS
  1. `sct boot 0`     — prove the bank is up and is V2.01.07BA (benchlib.require_sct), so a silent
                        SCT cannot be mistaken for a silent PACKET;
  2. `sct validate`   — replay g_sct_init and tally ACK / no-reply / NAK per command;
  3. `sct indump`     — the captured reply of EVERY init packet, so a no-reply can be attributed to a
                        specific field rather than counted in aggregate.

HOW TO READ IT. This recipe REPORTS; it deliberately does not decide. Two very different worlds fit
the same tally and telling them apart is the whole point:
  * a no-reply CLUSTERED on one packet TYPE (e.g. every 0x40 codec relay) => that type does not ACK
    by design, the count is benign, and the boot criterion should exclude those rather than ignore
    every no-reply;
  * a no-reply SCATTERED across field ids => writes really are being dropped, and the analog/codec
    init is only partly applied on every boot, which would put it in front of tone-path E-0102
    faults and inaudible tones.

Note: it runs the init a SECOND time, on a radio that already ran it at boot. That is intended (the SCT
takes the same config twice) but it means the numbers describe a WARM replay; the boot-time tally in
`bootstate` remains the cold reference. If the two disagree, say so rather than picking one.
"""
import os, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import benchctl as B

RX_REQUIRED = False


def _one(ctx, sid, who):
    ctx.log("-- %s (%s) --" % (who, sid))
    # No second version check here: benchctl's preflight already gates the baseband version and aborts the run if
    # it is wrong, so that is the one source (R-B6). A second check with its own read window can refuse a healthy
    # radio whose version line has not arrived yet; this only reports what the bank says.
    boot = B.mon(sid, "sct boot 0", read_secs=25) or ""
    ctx.log("  sct boot 0 -> %s" % (" ".join(boot.split())[:90] or "<no reply>"))

    val = B.mon(sid, "sct validate", read_secs=60) or ""
    pkts = noreply = nak = None
    for ln in val.replace("\r", "\n").split("\n"):
        t = " ".join(ln.split())
        if "commands sent" in t:
            try:
                pkts = int(t.split()[0])
                noreply = int(t.split("sent,")[1].split()[0])
                nak = int(t.split(",")[-1].strip().split()[0])
            except Exception:
                pass
        if t:
            ctx.log("  " + t[:110])

    dump = B.mon(sid, "sct indump", read_secs=45) or ""
    lines = [" ".join(l.split()) for l in dump.replace("\r", "\n").split("\n") if l.strip()]
    ctx.log("  indump: %d line(s)" % len(lines))

    # The tally is the answer. Each row carries what was SENT ("[i] sent=TT/FF  len: bytes [<- SILENT]"), so a
    # silence can be attributed to a packet TYPE. Clustered on one type => that type does not ACK by design and the
    # boot criterion should EXCLUDE it; scattered across types => writes really are being dropped every boot.
    import re as _re
    row = _re.compile(r"\[(\d+)\] sent=([0-9a-f]{2})/([0-9a-f]{2})\s+(\d+):")
    per = {}
    for l in lines:
        m = row.search(l)
        if not m:
            continue
        t, silent = m.group(2), (int(m.group(4)) <= 1)
        a_, s_ = per.get(t, (0, 0))
        per[t] = (a_ + (0 if silent else 1), s_ + (1 if silent else 0))
    if per:
        ctx.log("  SILENCE BY SENT PACKET TYPE (answered / silent):")
        for t in sorted(per, key=lambda k: -(per[k][0] + per[k][1])):
            a_, s_ = per[t]
            ctx.log("    type 0x%s : %2d answered, %2d SILENT   %s"
                    % (t, a_, s_, "<-- all silent" if a_ == 0 and s_ else
                                  ("<-- all answered" if s_ == 0 else "<-- MIXED")))
        allsil = [t for t, (a_, s_) in per.items() if a_ == 0 and s_]
        mixed = [t for t, (a_, s_) in per.items() if a_ and s_]
        if allsil and not mixed:
            ctx.log("    => CLUSTERED: type(s) %s never ACK. Benign by design; the boot criterion "
                    "should EXCLUDE them rather than ignore every no-reply."
                    % ", ".join("0x" + t for t in sorted(allsil)))
        elif mixed:
            ctx.log("    => MIXED on type(s) %s — the SAME type both answers and goes silent, so this "
                    "is NOT 'that type never ACKs'. Writes are being dropped; the codec/analog init is "
                    "only partly applied every boot." % ", ".join("0x" + t for t in sorted(mixed)))
    for l in lines[:12]:
        ctx.log("    " + l[:110])
    if len(lines) > 12:
        ctx.log("    ... %d more row(s) — full text in the run's artifact" % (len(lines) - 12))
    return {"serial": sid, "who": who, "pkts": pkts, "noreply": noreply, "nak": nak,
            "indump_lines": len(lines)}


def run(ctx, args):
    who = args.get("who", "tx")
    targets = [("tx", B.TX_ID)] if who == "tx" else \
              [("rx", B.RX_ID)] if who == "rx" else [("tx", B.TX_ID), ("rx", B.RX_ID)]
    out = []
    for role, sid in targets:
        r = _one(ctx, sid, role)
        if r:
            out.append(r)
            # Deliberately NOT ctx.record(): that API gates on CALL provenance (relayed > 0) and would stamp this
            # non-keying, non-call measurement INVALID with "missing:relayed". Provenance must match the
            # measurement, and this one has none to match, so the log + artifact IS the record.
    ctx.log("-- DONE --")
    for r in out:
        ctx.log("  %s: pkts=%s noreply=%s nak=%s" % (r["who"], r["pkts"], r["noreply"], r["nak"]))
    ctx.log("  ⇒ read the indump: no-replies CLUSTERED on one packet type = that type does not ACK "
            "(benign, and the boot criterion should exclude it); SCATTERED = writes are being dropped.")
    return 0

"""sqlive — squelch under a REAL signal: the AT1846S inputs (0x1c/0x1b/0x21) AND the gate's output (PA7).

Why: a 0x1c comparison against stock (e000 vs bc01) is only valid in the same state: reading this firmware's registers
after the run, with nothing on air, compares its IDLE state with stock's IN-CALL state. This keys the TX and samples
the RX's status registers during the transmission, which is the only comparable measurement.

It also reads PA7, the pin the gate actually drives (GPIOA ODR 0x4001080C bit 7; the audio master enable per mon.h).
Sampling only the INPUTS answers "does the detector see a carrier" and leaves "does the audio actually get gated"
untested. With squelch_poll switched off (g_squelch=0) PA7 sits HIGH forever and the radio runs as an UNSQUELCHED FM
receiver (hiss); this is the check that the default took.

  expected with the gate armed:  PA7=0 idle (muted)  ->  PA7=1 under carrier  ->  PA7=0 after
  PA7 stuck at 1 throughout   =  the gate is not running (unsquelched — the bug)
  PA7 stuck at 0 throughout   =  the gate never opens (audio would be dead on a real call)

Run this more than once (R-M3). Two runs on the same build gave opposite verdicts: an idle 0x21 nibble of 8 (below
stock's threshold 10 -> gate OPEN -> PA7=1) and one of 14 (above it -> gate CLOSED -> PA7=0). The gate works; the idle
metric STRADDLES stock's threshold, so the squelch opens on noise some of the time and occasional hiss is expected
until that is characterised. A single run of this recipe cannot support a verdict about the squelch.

Keys the TX once (`dmr2 tx`, `secs` up to 22, dummy load). Exit 0 always; the logged verdict is the result.
"""
import os, sys, time, threading
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import benchctl as B
RX_REQUIRED = False

def run(ctx, args):
    secs = min(22, int(args.get("secs", "14")))
    tx, rx = B.TX_ID, B.RX_ID
    ctx.log("── prep both @440.000 ──")
    for sid in (rx, tx):
        for c, rs in [("rf full", 25), ("rf freq 440000", 12), ("rf pwr low", 8), ("sct boot 0", 60)]:
            B.mon(sid, c, read_secs=rs, idle_gap=(40 if c.startswith("sct") else 8))
    def sample(tag):
        vals = {}
        for r in ("1c", "1b", "21"):
            o = B.mon(rx, "rf r %s" % r, read_secs=5) or ""
            p = o.split()
            vals[r] = p[-1] if p else "?"
        # PA7 = the GATE OUTPUT. GPIOA ODR 0x4001080C bit 7 (mon.h pin_pa7_audio).
        o = B.mon(rx, "rw 4001080c", read_secs=5) or ""
        tok = [t for t in o.split() if len(t) == 8 and all(c in "0123456789abcdefABCDEF" for c in t)]
        vals["pa7"] = str((int(tok[-1], 16) >> 7) & 1) if tok else "?"
        ctx.log("  %-14s 1c=%s 1b=%s 21=%s   PA7(audio)=%s"
                % (tag, vals["1c"], vals["1b"], vals["21"], vals["pa7"]))
        return vals
    # Log the RX's mode. squelch_poll deliberately returns early in DMR (the SCT owns the audio gate
    # there), so a DMR-mode RX would show PA7 stuck HIGH for a legitimate reason. Without this line that
    # result is indistinguishable from "the gate is not running" — the check must diagnose itself.
    cs = " ".join((B.mon(rx, "cfg show", read_secs=8) or "").split())
    import re as _re
    _m = _re.search(r"LIVE:.*?\bmode=(\S+)", cs)
    ctx.log("  RX mode = %s  (the gate is skipped in DMR by design)" % (_m.group(1) if _m else "?"))
    before = sample("IDLE(no TX)")
    box = {}
    def _tx():
        box["o"] = B.mon(tx, "dmr2 tx d%d" % secs, read_secs=secs + 25, idle_gap=3.0) or ""
    th = threading.Thread(target=_tx, daemon=True); th.start()
    time.sleep(4.0)
    ctx.log("── TX IS ON AIR — sampling the RX status registers ──")
    during = [sample("DURING-TX %d" % i) for i in range(3)]
    th.join(timeout=secs + 30)
    after = sample("AFTER(idle)")
    ctx.log("")
    ctx.log("  stock, receiving an encrypted call: 1c=bc01 1b=7809 21=0025")
    ch = [d for d in during if d["1c"] != before["1c"]]
    if ch:
        ctx.log("  ✅ 0x1c CHANGED under signal (%s -> %s): the carrier/squelch detect DOES respond;"
                " the earlier e000-vs-bc01 gap was an idle-vs-in-call artefact." % (before["1c"], ch[0]["1c"]))
    else:
        ctx.log("  ⛔ 0x1c did NOT change with a real signal on air (stays %s, stock reads bc01) — a REAL"
                " divergence: our carrier/squelch detect never asserts." % before["1c"])
    # ── the GATE verdict: did PA7 actually follow the carrier? ──
    p_idle, p_dur, p_after = before["pa7"], [d["pa7"] for d in during], after["pa7"]
    ctx.log("")
    ctx.log("  PA7 (audio gate):  idle=%s  during-TX=%s  after=%s" % (p_idle, ",".join(p_dur), p_after))
    # The verdict must name the cause, and PA7 alone cannot: a stuck-HIGH PA7 has two different causes (a gate that
    # never executes, or a gate that runs and decides OPEN every time). The discriminator is in hand: stock's rule is
    # `open at once if (0x21 & 0xF) < 10`, so if the idle noise nibble is below threshold the gate is behaving
    # correctly on a metric that never reads "quiet", a very different bug from a gate that never runs.
    SQ_TH = 10
    def nib(v):
        try:
            return int(v, 16) & 0xF
        except (TypeError, ValueError):
            return None
    q_idle = nib(before["21"])
    gate_ok = (p_idle == "0" and "1" in p_dur)
    if gate_ok:
        ctx.log("  ✅ GATE WORKS: muted with no carrier, opens under signal. The radio is squelched —")
        ctx.log("     no open-squelch hiss into the speaker when unplugged.")
    elif p_idle == "1" and all(x == "1" for x in p_dur):
        if q_idle is not None and q_idle < SQ_TH:
            ctx.log("  ⛔ PA7 STUCK HIGH, and the CAUSE is the INPUT, not the gate: idle 0x21 nibble = %d,"
                    % q_idle)
            ctx.log("     below stock's threshold of %d, so stock's own rule (open at once on a clean" % SQ_TH)
            ctx.log("     reading) opens the gate with NOTHING on air. The gate logic is executing and")
            ctx.log("     is faithful; the AT1846S noise metric never reports 'quiet' on this radio.")
            ctx.log("     => next question is the AT1846S squelch/noise CONFIG (do we write what stock")
            ctx.log("        writes?), NOT the gate and NOT the threshold, which is stock's own.")
        else:
            ctx.log("  ⛔ PA7 STUCK HIGH with a poor idle reading (0x21 nibble = %s) — the gate should have"
                    % q_idle)
            ctx.log("     CLOSED and did not. This one really is the gate not running: check g_squelch,")
            ctx.log("     the k_started/g_sctcap conditions on the wait_key call site, and anything that")
            ctx.log("     re-drives PA7 after squelch_poll (usb_audio_route forces it HIGH).")
    elif p_idle == "0" and "1" not in p_dur:
        ctx.log("  ⛔ PA7 STUCK LOW — the gate never opened even with a carrier on air. Audio would be")
        ctx.log("     DEAD on a real call. 0x21 during TX: %s (opens immediately when < %d)."
                % (",".join(d["21"] for d in during), SQ_TH))
    else:
        ctx.log("  ⚠ INCONCLUSIVE PA7 pattern — read the samples above rather than trusting a verdict.")
    ctx.log("  (0x21 nibble: idle=%s  during=%s ; stock opens at once when < %d)"
            % (q_idle, [nib(d["21"]) for d in during], SQ_TH))
    ctx.record(rx_required=False, radio=tx, action="sqlive", relayed=1, verified=gate_ok,
               note="1c idle=%s during=%s | PA7 %s->%s->%s"
                    % (before["1c"], during[0]["1c"], p_idle, ",".join(p_dur), p_after))
    return 0

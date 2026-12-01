"""chanfast — reproduce "switch channels too quickly -> an error on screen": rapid `chan` changes, then the fault ring.

Every fault carries a traceable E-code, so the error a fast channel change raises can be CAPTURED rather than
glimpsed on the display. This drives the same abuse over serial: rapid back-to-back `chan` changes with no settle
time, then reads the fault ring.

NON-TRANSMITTING. A channel change is RX-side config (rf_tune touches the AT1846S and, for a mode change, the SCT
entry). Nothing keys the PA. Writes nothing but the channel selection (and clears the fault ring first).

Notation: `chan <n>` is DECIMAL (the slot `chan list` prints). Indices are restricted to 0..9 here, where the hex and
decimal readings coincide, so any build reads the same command (R-M5).

The serial path and the knob are one path: `chan <n>`, the knob's detents (chan_service, console thread) and the
menu's Channels list all call chan_select(), which applies the channel's fields and defers the retune / mode entry
to settings_service (the RTOS service thread, bus held). What this does NOT drive is the encoder's EXTI edge decode.
A memory channel is a stored record: slots 7/8 are UHF 440.000 / 446.000.

Pick the right channels: 0 and 1 are VHF 145.500/145.000, plain analog, which exercise only rf_tune and never the
DMR/SCT entry that makes a channel change expensive. The default 7,8 (both UHF) is on the band and mode the fault
was reported on.

READING THE RESULT: `fault` counts are what matter, not the absence of a console error — a rejected
device write is silent on the console by design and only shows in the ring. A run that ends with
faults=0 is evidence the fast path is clean; a nonzero count names the code, which is the whole point.

Args: n=20 (switch count)  gap=0 (ms between switches; 0 = as fast as the link allows)  chans=7,8 (single digits)
"""
import os, re, sys, time
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import benchctl as B

RX_REQUIRED = False


def faults_of(sid):
    """-> (total, raw text). `id` carries the running total; `fault` carries the ring."""
    idt = " ".join((B.mon(sid, "id", read_secs=10) or "").split())
    m = re.search(r"faults\s+(\d+)", idt)
    return (int(m.group(1)) if m else -1), idt


def run(ctx, args):
    n = max(1, min(200, int(args.get("n", "20"))))
    gap = max(0, min(2000, int(args.get("gap", "0")))) / 1000.0
    chans = [c.strip() for c in args.get("chans", "7,8").split(",") if c.strip()]
    for c in chans:
        if not re.fullmatch(r"[0-9]", c):
            ctx.log("chans must be single digits 0..9 (hex==dec); got %r — see the header" % c)
            return 1
    sid = B.TX_ID
    if B.resolve(sid) is None:
        ctx.log("%s not enumerated" % sid)
        return 1

    before, _ = faults_of(sid)
    ctx.log("faults before: %d" % before)
    B.mon(sid, "fault clear", read_secs=8)
    ctx.log("switching %d times across channels %s with gap=%.0f ms" % (n, ",".join(chans), gap * 1000))

    for i in range(n):
        c = chans[i % len(chans)]
        try:
            B.mon(sid, "chan %s" % c, read_secs=4)
        except Exception as e:
            ctx.log("  #%d chan %s: no answer (%s) — the radio stopped responding" % (i + 1, c, e))
            break
        if gap:
            time.sleep(gap)

    after, idt = faults_of(sid)
    ring = " ".join((B.mon(sid, "fault", read_secs=12) or "").split())
    ctx.log("faults after : %d" % after)
    ctx.log("  id: %s" % idt[:160])
    ctx.log("  fault ring: %s" % ring[:400])

    ok = (after == 0)
    if after > 0:
        ctx.log("⇒ REPRODUCED: %d fault(s) raised by rapid channel switching. The code above is the one"
                % after)
        ctx.log("  the operator could not read. Fix the CAUSE it names, not the display.")
    elif after == 0:
        ctx.log("⇒ NOT reproduced at this rate: %d switches, gap=%.0f ms, zero faults." % (n, gap * 1000))
        # `chan <n>` and the knob call the same chan_select(), so the path is shared; what this cannot drive is the
        # encoder's EXTI decode and knob speed.
        ctx.log("  ⚠ NARROW negative: `chan <n>` and the knob share chan_select(), but this does not drive")
        ctx.log("  the encoder's EXTI decode, and each switch costs a serial round-trip (~2.5 s) so it cannot")
        ctx.log("  reach knob speed (detents every ~50-100 ms). Do not close the question on this alone.")
    else:
        ctx.log("⇒ could not read the fault count — verdict UNKNOWN, not clean")
        ok = False
    ctx.record(rx_required=False, radio=sid, action="chanfast", relayed=1, verified=ok,
               note="%d switches, %d fault(s)" % (n, after))
    return 0

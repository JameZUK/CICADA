"""slotgateproof — prove the TDMA slot gate's EXTI0 vector in SOFTWARE, PA OFF. Non-keying.

Why this runs before any keyed test: the slot gate re-applies PA drive from an interrupt, and slotgate_arm() is on the
live TX path, so the vector can fire during a real key-down. `hw slotgate selftest` fires EXTI0 via EXTI_SWIEV with the
gate disarmed, so a wrong vector faults with the PA off (a reset) rather than leaving a stuck transmitter. A startup
table that stops after SysTick, with no external-IRQ entries, would branch into whatever flash follows while the PA is
keyed. Prove it cold, on the build under test, first.

WHAT IT ASSERTS, per radio:
  * `hw slotgate selftest N` fires N software EXTI0 events with the gate DISARMED and reports how many
    times the ISR ran. ISR count == N is the pass.
  * a count of 0 means the vector is not reaching the handler at all — do NOT key.
  * a partial count is worse than either: it means the vector works but events are being lost, and the
    gate would then drop PA transitions mid-call rather than failing loudly.
  * the radio must still be ALIVE afterwards (it answers `id`), because a wrong vector shows up as a
    reset rather than as a wrong number.

Non-keying: the gate is disarmed throughout and the PA is never enabled. This touches no RF.

Args: [n=<events, DECIMAL, default 32>]
"""
import re

import benchctl as B

RX_REQUIRED = False

FIRED = re.compile(r"fired\s+(\d+)\s+software EXTI0 events,\s*ISR ran\s+(\d+)")
IDLINE = re.compile(r"\bbuild\s+([0-9a-f]{8})")


def run(ctx, args):
    n = int(args.get("n") or 32)
    ok_all, saw_any = True, False

    for nm, sid in (("TX", B.TX_ID), ("RX", B.RX_ID)):
        ctx.log("%s (%s): hw slotgate selftest %d   [gate DISARMED, PA off]" % (nm, sid, n))
        # Decimal, explicitly: the monitor's parse_num is hex by default, so a bare 32 fires 0x32 = 50 events and still
        # reads as a pass (50 fired, 50 ran): the ratio is right and only the count differs. `d<n>` is the decimal
        # prefix (R-M5).
        r = B.mon(sid, "hw slotgate selftest d%d" % n, read_secs=45, idle_gap=20.0) or ""
        flat = " ".join(r.split())
        m = FIRED.search(flat)
        if not m:
            ctx.log("    ⛔ no 'fired N ... ISR ran M' line — command missing or the build predates it."
                    " DO NOT KEY on this build.")
            ok_all = False
            continue
        saw_any = True
        fired, ran = int(m.group(1)), int(m.group(2))
        if ran == fired:
            ctx.log("    ✅ vector OK — fired %d, ISR ran %d" % (fired, ran))
        elif ran == 0:
            ctx.log("    ⛔ ISR NEVER RAN (fired %d, ran 0) — EXTI0 is not reaching the handler."
                    " DO NOT KEY: the gate would arm an interrupt that goes nowhere." % fired)
            ok_all = False
        else:
            ctx.log("    ⛔ PARTIAL: fired %d, ISR ran %d. Worse than a clean failure — the vector works"
                    " but events are LOST, so the gate would silently drop PA transitions mid-call"
                    " instead of failing loudly. DO NOT KEY." % (fired, ran))
            ok_all = False

        # a wrong vector presents as a RESET, not as a wrong number — so prove it is still alive.
        idr = B.mon(sid, "id", read_secs=20) or ""
        mi = IDLINE.search(" ".join(idr.split()))
        if mi:
            ctx.log("    still alive after the burst: build %s" % mi.group(1))
        else:
            ctx.log("    ⛔ NO `id` ANSWER after the burst — the radio may have RESET, which is exactly"
                    " what a wrong vector looks like. DO NOT KEY.")
            ok_all = False

    ctx.log("")
    ctx.log("-- DONE --")
    if ok_all and saw_any:
        ctx.log("  ✅ EXTI0 vector proven on both radios with the PA OFF. The keyed A/B may proceed:")
        ctx.log("     `hw slotgate on|off` then dmr2rx, comparing relayed/delivered and the edge")
        ctx.log("     count. ⚠ the COUNT only says the gate RAN; the INTERVAL says it ran ON THE SLOT.")
    else:
        ctx.log("  ⛔ NOT PROVEN — do not run a keyed test with the slot gate armed. Disable it first")
        ctx.log("     (`hw slotgate off`) or revert the slotgate_arm() call.")
    ctx.record(rx_required=False, kind="slotgateproof", relayed=1, sub_frames=0,
               rx_answered=True, events=n, proven=(1 if (ok_all and saw_any) else 0))
    return 0 if (ok_all and saw_any) else 1

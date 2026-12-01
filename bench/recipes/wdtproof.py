"""wdtproof — PROVE THE INDEPENDENT WATCHDOG ACTUALLY BITES.

Why: the failure the IWDG exists for is a radio that locks up and needs the BATTERY REMOVED to recover. `id` prints
"watchdog ON (~17-26 s, supervised)", but that line only reports g_wdt_on, a SOFTWARE FLAG set by wdt_start() itself;
it does not confirm the peripheral is running (only a boot with FWDGTRSTF set does). A check that has never fired on
the data it was written for is an assumption; prove it by reintroducing the fault (R-C3).

WHAT IT DOES. Sends `wdt test`, which hangs the radio's foreground with INTERRUPTS OFF after forcing
the PA off. Nothing in the firmware can then recover it — not the SysTick reload, not the PA interlock,
not the power-switch supervisor. The watchdog is the only thing left.

THE TWO OUTCOMES LEAD OPPOSITE WAYS, which is the point:
  · comes back, reset cause = IWDG-WATCHDOG  -> the dog is real. Every lock-up that needed a battery
    pull therefore KEPT IT FED, so the wedge is a loop that calls wdt_kick() (the
    `while(ptt_pressed()) wdt_kick()` class), or the foreground was never wedged and it is USB that
    died. Both are narrow and findable.
  · does not come back  -> the watchdog does not work, and that alone explains why every hang so far
    has been terminal, AND why the .noinit log has never held evidence: a battery pull erases it.

IT ALSO CHECKS THE LOG SURVIVED. A watchdog reset is a WARM reset, so `log` must still show records
from the previous boot generation ("PREV"). That is the forensic path this whole class needs: hang ->
self-reset -> the log says where it was. If the dog bites but the log is empty, the recovery works and
the evidence trail still does not.

Warning: if it fails, the radio is left hung with IRQs off and needs a POWER CYCLE (battery). That is the lock-up
failure reproduced deliberately, once, under control, instead of at random during a bench run.

MODES.
  mode=dog   (default) `wdt test` — hang with INTERRUPTS OFF. Only the IWDG can recover the radio.
  mode=stall           `wdt stall` — wedge the foreground with interrupts ON while calling wdt_kick()
                       every iteration, holding g_bus. This is the real failure shape: a radio frozen with a
                       dead display and a dead knob while STILL ENUMERATED on USB, because the ~40 in-loop
                       wdt_kick() sites feed the dog from inside the wedge. The IWDG cannot catch it; only
                       the foreground-stall supervisor can (it records at 90 s and resets at 300 s), and
                       the pass condition is stricter: the radio must come back AND `log` must name
                       the bus acquirer, because a reset without evidence still leaves the class
                       undiagnosable.

Keys nothing (the PA is forced off before the hang). PASS (exit 0): mode=dog, the reset cause is IWDG-WATCHDOG and
the .noinit log kept records from before it; mode=stall, the radio came back and the stall record names the bus
acquirer.  Args: who=tx|rx  (default tx)  mode=dog|stall
"""
import os, re, sys, time
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import benchctl as B

RX_REQUIRED = False
NO_PREFLIGHT = True          # nothing is keyed; the radio is deliberately hung mid-run


def run(ctx, args):
    who = args.get("who", "tx")
    sid = {"tx": B.TX_ID, "rx": B.RX_ID}.get(who)
    if sid is None:
        ctx.log("who= must be tx or rx (got %r)" % who); return 1

    before = B.mon(sid, "wdt", read_secs=8) or ""
    for line in before.strip().splitlines():
        ctx.log("  before: " + line.strip())
    if "STARTED" not in before:
        ctx.log("✗ REFUSED: this radio reports the watchdog NOT started (an ESC/recovery boot).")
        ctx.log("  Hanging it would need a battery pull and would prove nothing. Reboot it normally.")
        return 1

    mode = args.get("mode", "dog")
    if mode not in ("dog", "stall"):
        ctx.log("mode= must be dog or stall (got %r)" % mode); return 1
    cmd  = "wdt test" if mode == "dog" else "wdt stall"
    ctx.log("sending `%s` — %s" % (cmd, "hang with interrupts OFF, expect ~17-26 s"
                                   if mode == "dog" else
                                   "wedge the foreground WITH the dog fed; the supervisor RECORDS at 90 s, RESETS at 300 s"))
    try:
        B.mon(sid, cmd, read_secs=3)
    except Exception as e:
        ctx.log("  (send returned %s — expected, the radio stops answering mid-command)" % type(e).__name__)

    # It MUST actually go away. If it never does, `wdt test` did not hang it and a pass would be a lie.
    time.sleep(3)
    ctx.log("  hung: %s" % ("yes, USB gone" if B.resolve(sid) is None
                            else "still enumerated (USB is ISR-driven, so this alone is not a failure)"))

    t0, back = time.time(), None
    # Tracks the firmware: the stall supervisor RECORDS at 90 s but only RESETS at 300 s, because a freeze can be
    # transient and rebooting at 90 s would destroy a recovering radio's evidence. 300 s + ~30 s of boot and USB
    # re-enumeration.
    deadline = 90 if mode == "dog" else 400
    while time.time() - t0 < deadline:
        time.sleep(3)
        try:
            r = B.mon(sid, "id", read_secs=6)
            if r and "build" in r:
                back = time.time() - t0
                idtext = r
                break
        except Exception:
            pass

    if back is None:
        ctx.log("")
        ctx.log("✗ FAIL — %d s and no reboot. %s" % (deadline,
                "THE WATCHDOG DOES NOT BITE." if mode == "dog"
                else "THE STALL SUPERVISOR DID NOT FIRE — a wedged radio is still terminal."))
        ctx.log("  This is the root cause of every terminal lock-up: nothing recovers a wedged radio.")
        ctx.log("  The radio needs a POWER CYCLE now. Then fix wdt_start() before anything else.")
        return 1

    ctx.log("  back after %.0f s" % back)
    cause = ""
    for line in idtext.splitlines():
        if "reset " in line:
            cause = line.strip(); ctx.log("  " + cause)
    log = B.mon(sid, "log", read_secs=10) or ""
    prev = len(re.findall(r"PREV", log))
    ctx.log("  persistent log: %d record(s) from BEFORE the reset" % prev)

    if mode == "stall":
        # A soft reset with no evidence is only half the fix: the whole point is that the next freeze
        # NAMES the code holding the bus. Require the record, and require it to name a real call site.
        stalled = "FOREGROUND STALL" in log
        named   = re.search(r"last bus acquirer: (\S+:\d+)", log)
        ctx.log("  stall record: %s" % ("present" if stalled else "MISSING"))
        if named:
            ctx.log("  names: %s" % named.group(1))
        ctx.log("")
        if stalled and named:
            ctx.log("✅ PASS: the radio wedged with the dog FED, reset itself after %.0f s, and the "
                    "record names %s." % (back, named.group(1)))
            ctx.log("   => the lock-up class is now self-recovering AND self-diagnosing.")
            return 0
        ctx.log("✗ FAIL: it came back, but %s" %
                ("the stall record is missing — .noinit did not survive, or the supervisor did not "
                 "write it" if not stalled else "the record does not name a bus acquirer"))
        return 1

    ok_dog = "IWDG-WATCHDOG" in cause
    ok_log = prev > 0
    ctx.log("")
    if ok_dog and ok_log:
        ctx.log("✅ PASS: the watchdog bit (%.0f s) AND the .noinit log survived it." % back)
        ctx.log("   => a hang that needed a battery pull was FEEDING the dog. Look for a wdt_kick()")
        ctx.log("      inside a spin loop, or a dead USB link on a healthy radio.")
        return 0
    if ok_dog:
        ctx.log("⚠ PARTIAL: the watchdog bit, but the persistent log kept nothing from before the reset.")
        ctx.log("   Recovery works; the forensic trail does not. Fix plog before the next lock-up.")
        return 1
    ctx.log("✗ FAIL: the radio rebooted but NOT via the watchdog (%s)." % (cause or "no reset line"))
    ctx.log("   Something else reset it, so this run proves nothing about the dog.")
    return 1

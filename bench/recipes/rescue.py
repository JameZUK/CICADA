"""rescue — patient, sync-free console probe for a radio that enumerates but will not talk.

Why: a radio can enumerate perfectly (right VID/PID/serial/strings, ACM created) and answer nothing to every tool,
because every tool asks the same way: mon_client.sync() sends `ping` and waits ONE SECOND for `pong`, ten times. A
radio whose foreground is holding the bus in a long device operation cannot answer inside 1 s (holds of 3.8 s have
been measured on a healthy radio), so a slow-but-alive console is indistinguishable from a dead one. An impatient
observer manufactures false failures (R-B7).

  * `require_sync=False` — no ping/pong gate. Send and listen.
  * a LONG read window, so a console that services input every few seconds still gets heard.
  * report the RAW BYTES of whatever arrives, ASCII and hex. Any output at all — a prompt, a banner,
    a fault line — identifies what is running, which is more than "no pong" has ever told us.

Escalates only if something answers: it will not blind-fire recovery commands at a silent radio.

Args: who=tx|rx|m<i>  [secs=<read window, default 45>]  [cmd=<what to send, default a bare newline>]
Non-keying: sends a newline or a read-only command.
"""
import os, sys, time
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))   # _common, beside this recipe

import benchctl as B

RX_REQUIRED = False

# NO_PREFLIGHT is not optional for a recovery tool. benchctl's preflight reads `id` off every radio and refuses the
# run if it cannot parse a build stamp, which would gate this recipe on the health of the very radio it exists to
# rescue. The one operation that can fix a radio must not be blocked by the state of the firmware it is replacing
# (sctrecover carries the same flag). Teardown and the PA-safe checks still run: those are safety, not measurement
# hygiene.
NO_PREFLIGHT = True


def _probe(ctx, sid, what, secs):
    """Sync-free send + long listen, via the SHARED benchctl helper (one implementation)."""
    return B.mon_raw(sid, what, read_secs=secs)


def run(ctx, args):
    import _common as C
    who = args.get("who", "rx")
    sid = C.by_tag(who)
    if sid is None:
        ctx.log("rescue: who=%r is not a bench radio — one of %s" % (who, " ".join(t for t, _ in B.bench_ids())))
        return 1
    secs = float(args.get("secs", "45"))
    # Wait for a window: a wedging radio cycles (measured ~46 s up, ~14 s down), so a single resolve() can land in a
    # gap and bail on the very radio this exists to rescue.
    port = B.resolve(sid)
    if port is None:
        ctx.log("  %s not enumerated right now — watching up to 150 s for a window "
                "(a wedging radio appears and disappears)" % sid)
        t0 = time.time()
        while port is None and time.time() - t0 < 150:
            time.sleep(1.0)
            port = B.resolve(sid)
        if port is not None:
            ctx.log("  %s appeared after %.0f s -> %s" % (sid, time.time() - t0, port))
    if port is None:
        ctx.log("  %s never enumerated within the window — nothing to probe." % sid)
        return 1

    ctx.log("rescue: %s on %s — sync-free probe, %.0f s window per attempt." % (sid, port, secs))
    ctx.log("  (every other tool gates on a 1 s ping/pong; a console that is merely SLOW looks dead to it)")

    attempts = [("", "a bare newline — just show me a prompt"),
                ("ping", "ping, unsynced"),
                ("id", "id, unsynced")]
    if args.get("cmd"):
        attempts.insert(0, (args["cmd"], "operator-supplied"))

    got = ""
    for what, why in attempts:
        ctx.log("  -> sending %-6r (%s)" % (what or "\n", why))
        r = _probe(ctx, sid, what, secs)
        printable = " ".join(x.strip() for x in r.replace("\r", "\n").split("\n") if x.strip())
        if printable and "SYNC FAILED" not in printable:
            ctx.log("    ANSWERED: %s" % printable[:300])
            ctx.log("    raw hex: %s" % r.encode("utf-8", "replace")[:64].hex(" "))
            got = printable
            break
        ctx.log("    silence (%d byte(s))" % len(r))

    ctx.log("-- DONE --")
    if got:
        ctx.log("  ✅ THE CONSOLE IS ALIVE — it was only too slow for the 1 s sync gate. Recovery is "
                "possible over the wire: re-run with cmd=… , or flash it.")
        return 0
    ctx.log("  ⛔ genuinely silent across %d sync-free attempts of %.0f s each. The MCU runs (USB "
            "enumerates and stays up) but the foreground never services the console." % (len(attempts), secs))
    ctx.log("     That is consistent with the boot path blocking on a device. An MCU reset does NOT "
            "reset the SCT or the AT1846S, which is why the watchdog resets it has already taken did "
            "not help — only a POWER CYCLE clears that.")
    return 1

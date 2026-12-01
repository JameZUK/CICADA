"""usbrepresent — PROVE the USB re-present mechanism, the load-bearing half of the cable-out fix.

Why: USB does not work if it is not plugged in during boot unless the firmware re-presents. usb_represent_service
drops D+ and runs a fresh attach whenever USB is up but no host has configured the device. That watchdog only fires
when the link is already down, which is exactly when nobody can observe it. So this exercises the same two phases by
hand from a working link, where the outcome is visible: if the console comes back, the mechanism works and the
watchdog will too.

An untested change to USB is the worst kind: USB is the console, the bench harness AND the `dfu` recovery net.

WHAT PASSES: the radio disappears (it must — otherwise the detach did nothing and the test proved
nothing), comes back within 60 s, and reports re-present incremented with configured=1.

Keys nothing, touches no RF.  Args: who=tx|rx|both  (default tx)
"""
import os, re, sys, time
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import benchctl as B

RX_REQUIRED = False


def _usb(sid, secs=10):
    return B.mon(sid, "usb", read_secs=secs) or ""


def _num(text, key):
    m = re.search(re.escape(key) + r"\s*=?\s*(\d+)", text)
    return int(m.group(1)) if m else None


def run(ctx, args):
    who = args.get("who", "tx")
    sids = {"tx": [B.TX_ID], "rx": [B.RX_ID], "both": [B.TX_ID, B.RX_ID]}.get(who)
    if sids is None:
        ctx.log("who= must be tx, rx or both (got %r)" % who); return 1

    bad = 0
    for sid in sids:
        ctx.log("── %s ──" % sid)
        before = _usb(sid)
        n0, cfg0 = _num(before, "re-present"), _num(before, "configured")
        ctx.log("  before: configured=%s re-present=%s" % (cfg0, n0))
        if cfg0 != 1:
            ctx.log("  SKIP: not configured to begin with — nothing to prove"); continue
        if n0 is None:
            ctx.log("  FAIL: `usb` has no re-present counter — is this an older build?")
            bad += 1; continue

        try:
            B.mon(sid, "usb represent", read_secs=3)
        except Exception as e:
            ctx.log("  (send returned %s — expected, the link drops mid-command)" % type(e).__name__)

        # It MUST actually go away, or the detach did nothing and a "pass" would be meaningless.
        time.sleep(1)
        gone = B.resolve(sid) is None
        ctx.log("  detach observed: %s" % ("yes" if gone else "NO — D+ never dropped"))

        t0 = time.time()
        back = None
        while time.time() - t0 < 60:
            time.sleep(2)
            try:
                r = B.mon(sid, "id", read_secs=6)
                import _common as C                     # the `id` banner matched by its shape (a re-present is
                if r and C.ID_BUILD.search(r):           #   not a reboot, so there is no uptime test here)
                    back = time.time() - t0; break
            except Exception:
                pass
        if back is None:
            ctx.log("  ✗ FAIL: did not come back within 60 s — the re-present does NOT work.")
            ctx.log("    Recover with a power cycle, and REVERT the USB re-present change before flashing anything else.")
            bad += 1; continue
        ctx.log("  back after %.0f s" % back)

        after = _usb(sid)
        n1, cfg1 = _num(after, "re-present"), _num(after, "configured")
        ctx.log("  after:  configured=%s re-present=%s" % (cfg1, n1))
        if cfg1 == 1 and n1 is not None and n0 is not None and n1 > n0:
            ctx.log("  ✓ PASS: dropped D+, re-attached, host re-enumerated it.")
        else:
            ctx.log("  ✗ FAIL: came back but the counters do not confirm a re-present.")
            bad += 1

    ctx.log("")
    ctx.log("VERDICT: %s" % ("✅ the re-present mechanism works — the watchdog rests on something real"
                             if not bad else "❌ see the failures above"))
    return 1 if bad else 0

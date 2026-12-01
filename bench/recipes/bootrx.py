"""bootrx — after a BOOT and nothing else, does the radio actually receive?

THE QUESTION, and it has two completely different answers with completely different fixes:
    "no RX on boot" == received-and-decoded-but-SILENT   (audio output path)
                    or never-synced-at-all               (the boot arm itself)

WHY IT NEEDS ITS OWN RECIPE. `dmr2 rx` performs an enter() before it listens, so running it MASKS
the very state under test — it would establish the arm that boot was supposed to have left behind.
`dmr2 stat` is read-only and reports ABSOLUTE counters since boot, so it observes the boot arm
without touching it. That distinction is the whole design of this recipe.

METHOD
  1. reboot the RX radio and let the DEFERRED boot arm run (it lives on t_service, not the boot path)
  2. `dmr2 stat` -> baseline
  3. key the TX radio with the ordinary `dmr2 tx`
  4. `dmr2 stat` -> after
  5. read the DELTAS

READING IT
  slot-found > 0 and delivered > 0  -> the boot arm WORKS and the radio hears; any silence is the
                                       AUDIO OUTPUT path (HPL mute / the deliver-time unmute)
  slot-found > 0, delivered = 0     -> syncs but the SCT hands the MCU nothing — the delivery blocker
  slot-found = 0                    -> never syncs: the boot arm did not leave a listening radio
  rx-events / last-ev                 tell you whether the SCT saw a carrier at all

Note: the RX radio receives NO command that could arm it. If this recipe ever grows a `dmr2 rx` on the RX side it
stops answering its own question.

Keys the TX radio once (`dmr2 tx enc`, `secs`, dummy load) and reboots the RX radio. Exit 1 only when the reboot or
the TX provenance fails (VOID / INVALID); the verdict line says which branch the deltas landed in.

Args: secs=8 (TX hold)  freq=440000 (kHz)
"""
import os, sys, time
_UP = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
# benchctl one up; benchlib beside it (bench host) or in tools/ (repo), so make's --selftest runs bare
sys.path[:0] = [_UP, os.path.join(_UP, "..", "tools")]
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import benchctl as B
from _common import reboot, parse_stat, prep_tx
STAT_KEYS = ("slot-found", "rx-delivered", "rx-decoded", "rx-events", "rx-reinjected")   # the ONLY keys this recipe reads


def _stat(sid):
    """Parse `dmr2 stat`'s TELEMETRY — and nothing else.

    Note: `dmr2 stat` prints a human-readable READ: legend AFTER the numbers, and that legend contains literal
    examples, including the token `slot-found=0`. A parser that splits every token in the whole output on "=" lets
    the legend overwrite the real `slot-found=1`, and scores a radio that delivered 255 frames as "never synced".

    Two guards, one the fix and one that proves it stays fixed:
      1. STOP AT THE LEGEND: only lines before the first `READ:` are telemetry;
      2. REFUSE A DUPLICATE KEY: if any key is seen twice the parse is ambiguous, so raise instead of returning
         whichever one happened to be last.
    """
    out = B.mon(sid, "dmr2 stat", read_secs=30, idle_gap=4.0) or ""   # a remote radio's reply arrives in bursts
    return parse_stat(out, STAT_KEYS), out


def run(ctx, args):
    tx, rx = B.TX_ID, B.RX_ID
    secs = int(args.get("secs", "8"))
    ctx.log("bootrx: does a freshly BOOTED radio receive? (the RX side gets no arming command)")

    ctx.log("-- rebooting rx (%s) so the state under test is the BOOT arm --" % rx)
    # The reboot re-arms the saved hop plan; reboot() clears it and retunes (fh_clear_home: `hop clear` + `rf freq`).
    # Neither arms the DMR receiver, so the state under test (what the boot arm left) is untouched.
    try:
        reboot(rx, ctx)
    except B.BenchError as e:
        ctx.log("  ⛔ %s — VOID" % e); return 1
    time.sleep(6)                      # let the deferred boot arm (t_service, 100 ms tick) complete
    before, raw0 = _stat(rx)
    ctx.log("  baseline: slot-found=%s delivered=%s decoded=%s events=%s"
            % (before.get("slot-found"), before.get("rx-delivered"),
               before.get("rx-decoded"), before.get("rx-events")))

    ctx.log("-- keying tx (%s) for %d s --" % (tx, secs))
    prep_tx(tx, ctx, int(args.get("freq", "440000")))
    k = B.mon(tx, "dmr2 tx enc d%d" % secs, read_secs=secs + 40, idle_gap=10) or ""
    ctx.log("  tx: %s" % " ".join(k.split())[-90:])

    # TX provenance: the read can return while the radio is still transmitting (only the opening banner of `dmr2 tx`,
    # not its completion summary with relayed=), and RX counters read mid-call understate reception several-fold
    # (34 frames where neighbouring complete runs read 185 and 184). No relayed= means the run is INVALID (R-B5).
    relayed = 0
    for tok in k.replace("\n", " ").split():
        if tok.startswith("relayed="):
            try: relayed = int(tok.split("=", 1)[1])
            except ValueError: pass
    if relayed <= 0:
        ctx.log("VERDICT: INVALID — `dmr2 tx` never reported completion (no relayed=), so the RX")
        ctx.log("  counters below were read MID-CALL or with nothing on air. This says NOTHING about")
        ctx.log("  reception; do not record it as a low or zero result. Re-run.")
        ctx.record(rx_required=False, radio=rx, action="bootrx", relayed=0, verified=False,
                   note="INVALID (TX did not confirm completion)")
        return 1
    ctx.log("  tx provenance OK: relayed=%d" % relayed)

    after, raw1 = _stat(rx)
    d = {k2: (after.get(k2, 0) - before.get(k2, 0)) if isinstance(after.get(k2), int)
                                                    and isinstance(before.get(k2), int) else None
         for k2 in ("slot-found", "rx-delivered", "rx-decoded", "rx-events", "rx-reinjected")}
    ctx.log("  DELTAS: slot-found=%s delivered=%s decoded=%s events=%s reinjected=%s"
            % (d["slot-found"], d["rx-delivered"], d["rx-decoded"], d["rx-events"], d["rx-reinjected"]))
    for ln in raw1.splitlines():
        t = " ".join(ln.split())
        if t and not t.startswith("dmr2 stat:"):
            ctx.log("    " + t[:110])

    sf, dl = d["slot-found"] or 0, d["rx-delivered"] or 0
    if sf > 0 and dl > 0:
        ctx.log("VERDICT: the radio LISTENS with no arming command — synced and the SCT delivered %d "
                "frame(s). That is the boot arm AND the background RX service (radio_rx_service on "
                "t_service). Any 'no RX' the operator hears is now the AUDIO OUTPUT path." % dl)
    elif sf > 0:
        ctx.log("VERDICT: syncs (slot-found=%d) but delivered NOTHING — the boot arm leaves a listening "
                "radio, and the fault is SCT->MCU delivery." % sf)
    else:
        ctx.log("VERDICT: NEVER SYNCED after a boot — nothing left the radio listening. events=%s "
                "last-ev tells you whether a carrier was even seen. ⚠ Before believing this, check "
                "the RAW dump above: a legend-collision in _stat once reported exactly this on a run "
                "that had delivered 255 frames (now guarded by the duplicate-key check)."
                % d["rx-events"])
    ctx.record(rx_required=False, radio=rx, action="bootrx", relayed=max(sf, 1),
               verified=(sf > 0 and dl > 0),
               note="boot-arm RX: slot-found+%d delivered+%d decoded+%d" % (sf, dl, d["rx-decoded"] or 0))
    return 0


def _selftest():
    """The parse guard on real `dmr2 stat` output: unread repeats pass; a repeat of a READ key still raises."""
    good = ("svc-ticks=1 now=5\nbus holds now=7\necho-guard: hit=0 miss=0  all-echo-waits: hit=1 miss=0\n"
            "rx-delivered=3 rx-decoded=2 rx-reinjected=2 rx-dropped=0\nslot-found=1 trans=0 rx-events=5\n"
            "READ: slot-found=0 = never synced\n")
    v = parse_stat(good, STAT_KEYS)
    ok = v["slot-found"] == 1 and v["rx-delivered"] == 3 and v["rx-events"] == 5
    try:
        parse_stat(good.replace("rx-events=5", "rx-events=5 slot-found=9"), STAT_KEYS); ok = False   # must refuse
    except RuntimeError:
        pass
    print("bootrx selftest:", "PASSED" if ok else "FAILED")
    return 0 if ok else 1


if __name__ == "__main__" and "--selftest" in sys.argv:
    sys.exit(_selftest())

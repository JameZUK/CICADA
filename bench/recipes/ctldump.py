"""ctldump — read the control-transport counters off both radios (NO keying, no lock contention).

Why: ctlrx keys and then parses the RX `ctl` output, but logs only `rx ok=`. When a message reassembles (msgs=1) yet
`ctl ok=0`, the question is which counter moved: `reject` (aesfh_ctrl_open refused it: CMAC or the derived length),
`noseed` (no root seed), `nospace` (no replay slot), or none of them (ctlm_deliver was never reached, or pairing took
the frame: `pair` rx>0). The counters are cumulative since boot, so this reads the verdict of the last ctlrx run
without keying again. Pure reads (`ctl`, `pair`): it never keys, so RX_REQUIRED is False and there is no PA to prove
off.

Args: (none)
"""
import os, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import benchctl as B

RX_REQUIRED = False


def _read(sid, cmd):
    """The whole reply on one line. Never cut: the `ctl` line outgrew a 400-character cut and the counters after it
    (shelf, nohdr, again, pre) went missing from the log while the wire log still had them (2026-12-11, #172)."""
    out = B.mon(sid, cmd, read_secs=8) or ""
    return " ".join(out.split())


def run(ctx, args):
    for role, sid in (("TX", B.TX_ID), ("RX", B.RX_ID)):
        ctx.log("── %s %s ──" % (role, sid))
        ctx.log("  ctl : %s" % (_read(sid, "ctl") or "(no reply)"))
        ctx.log("  pair: %s" % (_read(sid, "pair") or "(no reply)"))
    ctx.record(rx_required=False, kind="ctldump", relayed=1, sub_frames=1, rx_answered=True)
    return 0

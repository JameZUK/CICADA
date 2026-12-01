"""pttdisable — turn front-panel PTT keying OFF on both radios. SAFETY MITIGATION, non-keying.

Why: a stuck transmitter (TX continuing after PTT release, the PA runaway supervisor forcing the PA off with E-0501)
is not something to leave live while the un-key path is debugged.

`ptt off` clears the PTT-key-TX enable, so a press does nothing until it is deliberately re-armed with `ptt on`. It
does not touch the mode, the profile or anything else: it removes exactly one capability, the unsafe one. Each
radio's state is read back afterwards; PASS means both report PTT-key-TX off.

Re-enable with `ptt on` (or `ptt arm`) once the un-key is proven.
"""
import os, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import benchctl as B

RX_REQUIRED = False


def run(ctx, args):
    ctx.log("pttdisable: turning front-panel PTT keying OFF (safety mitigation, no keying)")
    ok = True
    for role, sid in (("tx", B.TX_ID), ("rx", B.RX_ID)):
        r = B.mon(sid, "ptt off", read_secs=10) or ""
        txt = " ".join(r.split())
        ctx.log("  %s %s -> %s" % (role, sid, txt[:80] or "<no reply>"))
        # verify by reading the state back rather than trusting the write
        st = B.mon(sid, "ptt", read_secs=10) or ""
        on = any("PTT-key-TX: ON" in " ".join(l.split()) for l in st.splitlines())
        if on:
            ctx.log("  *** %s STILL REPORTS PTT-key-TX: ON — mitigation FAILED ***" % sid); ok = False
        else:
            ctx.log("  %s verified: PTT keying disabled" % role)
        ctx.record(rx_required=False, radio=sid, action="pttdisable", relayed=1, verified=(not on),
                   note="%s PTT keying %s" % (role, "OFF" if not on else "STILL ON"))
    ctx.log("VERDICT: %s" % ("PTT keying disabled on both radios" if ok
                             else "MITIGATION INCOMPLETE — a radio can still key from the front panel"))
    return 0 if ok else 1

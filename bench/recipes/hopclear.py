"""hopclear — read + clear the frequency-hop plan on both radios (diagnose/fix intermittent RX decode).

Why: intermittent RX decode (voice delivered 0 then 194 under identical conditions; ctl parked 0/2/4) is not signal
strength but FH self-hop. fh_hop_tick fires in the RX delivery loop, and `hop clear` + the re-tune are RAM state that
survive unplugging but NOT a power cycle, which RELOADS the saved plan and RE-ARMS FH. A FLASH resets RAM like a power
cycle, so after flashing the saved hop plan reloads -> FH armed (hop_N()!=0) -> the RX hops on a plain-DMR test and
cannot acquire a transmitter (an armed RX can only hop once it is already receiving). This reads the hop state on both
radios, CLEARS it, and reads back, so a plain-DMR RX/data test runs on a fixed base channel. NEVER keys. `hop` is a
console read; `hop clear` sets RAM state only. Exit 1 when a radio still reads ARMED/RUN afterwards (or a persist=1
`hop off` was not confirmed saved).

Note: RAM only. A power cycle reloads the saved plan and re-arms FH again; re-run after any flash.

Args: freq=440000 (base channel to re-tune to after clearing, kHz)
      persist=1  ALSO `hop off`: FH disabled AND SAVED (g_fh_enabled=0, radio_cfg_save), so a power cycle no longer
                 re-arms a saved plan. Needed after a pairing run leaves a plan behind (pairota's N=6 plan re-arms on
                 every boot). Undo with `hop on`.
"""
import os, re, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import benchctl as B

RX_REQUIRED = False

# `hop` prints the FH state (OFF/ARMED/RUN n). Pull whatever count/state tokens it shows.
HOP_N = re.compile(r"(?:hop|fh|range|N)\s*[=:]?\s*(\d+)", re.I)
STATE = re.compile(r"\b(OFF|ARMED|RUN|CLEAR|LIST|PLAN)\b", re.I)


def _hop(sid):
    out = B.mon(sid, "hop", read_secs=8) or ""
    return " ".join(out.split())[:160]


def run(ctx, args):
    freq = args.get("freq", "440000")
    ids = [B.TX_ID, B.RX_ID]
    ctx.log("── hop state BEFORE clear ──")
    for sid in ids:
        ctx.log("  %s hop: %s" % (sid, _hop(sid) or "(no reply)"))

    persist = args.get("persist", "0") not in ("0", "", "no")
    ctx.log("── clearing the FH plan (RAM%s) + re-tuning to %s ──" % (" + hop off SAVED" if persist else "", freq))
    for sid in ids:
        if persist:
            r = B.mon(sid, "hop off", read_secs=8) or ""
            ctx.log("  %s hop off -> %s" % (sid, " ".join(r.split())[:90] or "(no reply)"))
            if "Saved" not in r:
                ctx.log("    ⛔ %s did not confirm the saved `hop off`" % sid); return 1
        r = B.mon(sid, "hop clear", read_secs=8) or ""
        ctx.log("  %s hop clear -> %s" % (sid, " ".join(r.split())[:80] or "(no reply)"))
        t = B.mon(sid, "rf freq %s" % freq, read_secs=12) or ""
        ctx.log("  %s rf freq %s -> %s" % (sid, freq, " ".join(t.split())[:70] or "(no reply)"))

    ctx.log("── hop state AFTER clear ──")
    ok = True
    for sid in ids:
        h = _hop(sid)
        ctx.log("  %s hop: %s" % (sid, h or "(no reply)"))
        # a cleared plan should read OFF / N=0; flag anything that still looks armed
        m = STATE.search(h or "")
        if m and m.group(1).upper() in ("ARMED", "RUN"):
            ctx.log("    ⚠ %s STILL reads %s after clear" % (sid, m.group(1)))
            ok = False
    ctx.log("")
    ctx.log("  ⇒ %s — FH cleared on both radios; a plain-DMR RX/data test should now decode "
            "reliably (re-run ctlrx). RAM only: re-run after any flash/power-cycle." %
            ("OK" if ok else "CHECK — a radio still looks armed"))
    ctx.record(rx_required=False, kind="hopclear", relayed=1, sub_frames=1, rx_answered=True)
    return 0 if ok else 1

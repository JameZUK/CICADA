"""walkie — put BOTH radios into hold-to-talk so a person can key them BY HAND, and score it.

SAVES both radios' console streams to the run dir (console_tx.txt / console_rx.txt) and reports, per
call, whether each radio DELIVERED and REINJECTED, with the calls that followed its own over marked
(a radio that has just transmitted going silent).

Why it works while the background RX service is deaf: in that configuration a radio sitting idle with nobody at its
console hears nothing (delivered +0, cd-notready 100%), while the CONSOLE listen path delivers 220-244 frames per
over, measured repeatedly. `dmr2 rx ... ptt` is WALKIE mode: the console listen runs CONTINUOUSLY and the front-panel
PTT interrupts it to transmit, then it returns to listening. So both radios stay on the path that works, and the
front-panel button does the keying. The service defect is bypassed, not fixed: say so.

    LISTEN (console path, works) -> PTT press -> TRANSMIT while held -> release -> LISTEN

Warning: FH will ruin this silently if it is not cleared. The hop plan persists in FLASH, so a power-cycle or a
reflash RE-ARMS it, and the radios then hop off 440.000 onto different channels while every console reading still
says 440000. hop_clear_verify() clears it on both and READS BACK the live frequency to prove it.

Note: the per-over cap is the HOLD, not PA-on time. `txsecs` bounds a single press (clamped by
clamp_keydown to MP_PA_INTERLOCK_S). Read `hw txlast` afterwards for the true PA-hot time.

Note: a key that produces no carrier says so. E-0305 is raised when the keyed path finds the PLL unlocked ("the over
went out as NOTHING"), while `relayed` can still read 238 (`relayed` is blind to RF), so this run reports the E-0305
delta per radio at the end. A rise means those presses may have radiated nothing. Exit 1 on a rise.

Keys the PA into the standing dummy load, on WHICHEVER radio is pressed, for as long as it is held, up to `txsecs`.
That is the whole purpose.

Args: mins=3  txsecs=10  plain=1  base=440000
"""
import os, re, sys, threading, time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import _common as C

RX_REQUIRED = True

# ── the firmware's console lines this recipe reads (check_recipe_parsers.py proves both directions:
#    these parse what mode_dmr.inc.c prints, and mode_dmr.inc.c still prints it) ──
OVER     = re.compile(r"PTT pressed -> TX over #(\d+)")
REARM    = re.compile(r"\(re-arm (\d+) ms\)")
CALL_END = re.compile(r"call ended: PM=82 re-hunt\s+rx-delivered=(\d+) rx-reinjected=(\d+)")


def _soft(B, ctx, sid, cmd, read_secs, idle_gap, what):
    """A post-window radio read that TOLERATES an unplugged radio. Returns the text, or None.

    Note: B.mon() raises BenchError the moment a radio is off the bus, and UNPLUGGING BOTH RADIOS IS THIS RECIPE'S
    ENTIRE WORKFLOW (they are taken away to key by hand). So EVERY post-window read goes through here, and the
    reporting block runs to completion however many radios are absent; guarding one call site and not the class
    only moves the crash to the next read. Teardown (the part that proves the PA off) is benchctl's and always
    runs; what an unguarded read loses is the RESULT.
    None means UNREADABLE, and callers must say so rather than printing a zero: an absent measurement is not a
    measurement of zero (R-M1), and "E-0305 +0" on a radio nobody asked would be a fabricated all-clear."""
    try:
        return B.mon(sid, cmd, read_secs=read_secs, idle_gap=idle_gap) or ""
    except Exception as e:
        ctx.log("    %s: %s unavailable (%s) — expected if you unplugged it" % (sid, what, e))
        return None


def _percall(ctx, role, out):
    """Per-call read of ONE radio's console stream: which calls it HEARD (delivered>0) and DECODED
    (reinjected>0), with the calls that followed its own over marked.
    The firmware prints SINCE-BOOT totals on every call boundary; the deltas are taken here (R-M1).
    Returns (heard, silent) so a host test can check the arithmetic without a radio."""
    ev = sorted([(m.start(), ("over",  int(m.group(1)))) for m in OVER.finditer(out)] +
                [(m.start(), ("rearm", int(m.group(1)))) for m in REARM.finditer(out)] +
                [(m.start(), ("call",  int(m.group(1)), int(m.group(2)))) for m in CALL_END.finditer(out)])
    ev = [e for _, e in ev]
    pd = pr = None; after_over = False; heard = silent = 0
    for e in ev:
        if e[0] == "over":
            after_over = True
            ctx.log("    %s: ── its own over #%d ──" % (role, e[1]))
        elif e[0] == "rearm":
            ctx.log("    %s:    re-arm %d ms" % (role, e[1]))
        else:
            d = e[1] - pd if pd is not None else e[1]
            r = e[2] - pr if pr is not None else e[2]
            pd, pr = e[1], e[2]
            tag = "AFTER ITS OWN OVER" if after_over else "before any over"
            verdict = ("HEARD+DECODED" if d > 0 and r > 0 else
                       "delivered but NOT reinjected" if d > 0 else "NOTHING DELIVERED")
            if d > 0 and r > 0: heard += 1
            else: silent += 1
            ctx.log("    %s: call ended: +%d delivered +%d reinjected  [%s]  (%s)" % (role, d, r, verdict, tag))
    if ev:
        ctx.log("  %s: %d call(s) heard+decoded, %d silent — the ear says whether 'decoded' was VOICE"
                % (role, heard, silent))
    return heard, silent


def run(ctx, args):
    import benchctl as B

    mins   = max(1, min(15, int(args.get("mins", "3"))))
    txsecs = max(3, min(30, int(args.get("txsecs", "10"))))
    plain  = args.get("plain", "1") not in ("0", "no", "off")
    base   = int(args.get("base", "440000"))
    tx, rx = B.TX_ID, B.RX_ID
    span   = mins * 60

    ctx.log("walkie: BOTH radios hold-to-talk — key them BY HAND for %d minute(s)." % mins)
    ctx.log("  ⚠ KEYS THE PA into the standing dummy load whenever YOU hold a PTT (cap %d s/press)." % txsecs)
    ctx.log("  ⓘ This BYPASSES the deaf idle receiver, it does not fix it: walkie keeps the CONSOLE listen running on")
    ctx.log("    both radios, and that is the RX path that works (220-244 frames/over). A radio left")
    ctx.log("    idle with no console listen is still deaf — still open.")

    if not C.hop_clear_verify(ctx, want=base):
        ctx.log("  ⛔ ABORT: a radio is not on %d kHz even after `hop clear`. It would hop off channel" % base)
        ctx.log("     mid-test and look like a dead link.")
        return 1

    # ── prep both into a known DMR state, once (a per-call reload is documented to hang the SCT) ──
    for sid in (rx, tx):
        for c, rs, gap in (("dash off", 8, 8), ("rf full", 25, 8),
                           ("rf freq %d" % base, 12, 8), ("rf pwr low", 8, 8), ("sct boot 0", 60, 45)):
            B.mon(sid, c, read_secs=rs, idle_gap=gap)

    f0 = {}
    for role, sid in (("tx", tx), ("rx", rx)):
        t = B.mon(sid, "fault", read_secs=20, idle_gap=6) or ""
        f0[role] = len(re.findall(r"E-0305", t))

    pl  = " plain" if plain else ""
    cmd = "dmr2 rx d%d ptt%s" % (txsecs, pl)
    ctx.log("  starting WALKIE on both radios: `%s`" % cmd)
    ctx.log("  ─────────────────────────────────────────────────────────────────")
    ctx.log("   ⏱  YOU HAVE %d MINUTE(S). Hold the front-panel PTT on EITHER radio to talk;" % mins)
    ctx.log("      release to listen. The other radio should reproduce your audio.")
    ctx.log("      Both directions work — try each, and try short and long presses.")
    ctx.log("  ─────────────────────────────────────────────────────────────────")

    box = {}
    def _listen(role, sid):
        # WALKIE listens FOREVER (secs is ignored) and stops on any console key, so the read window
        # IS the session length; the 1 Hz '.' heartbeat keeps the idle gap from ending it early.
        box[role] = B.mon(sid, cmd, read_secs=span + 40, idle_gap=45.0) or ""

    ths = []
    for role, sid in (("rx", rx), ("tx", tx)):
        t = threading.Thread(target=_listen, args=(role, sid), daemon=True)
        t.start(); ths.append(t)
        time.sleep(3.0)                      # stagger the two entries; they are slow and bus-heavy

    for left in range(mins, 0, -1):
        time.sleep(60.0)
        ctx.log("   ... %d minute(s) left" % (left - 1))

    # WALKIE stops on ANY console byte — send one to each so neither radio is left holding its console.
    ctx.log("  stopping both (a console key ends WALKIE)")
    for sid in (rx, tx):
        # A de-enumerated radio must not abort the stop. B.mon raises BenchError when a radio is off the bus, and the
        # whole point of walkie is that the radios are UNPLUGGED to key them by hand, so an unguarded stop would
        # throw, the recipe would die before teardown, and the run would end with PA state UNKNOWN on both radios:
        # a safety condition caused by a bookkeeping step. Stopping an unplugged radio is a no-op anyway (WALKIE ends
        # on the next console byte, and a radio with no console has already stopped talking), so this is logged and
        # skipped, and teardown, which proves the PA off, always runs.
        _soft(B, ctx, sid, "", 15, 6, "stop")
    for t in ths:
        t.join(timeout=60)

    ctx.log("-- RESULT --")
    tot = {}
    for role in ("tx", "rx"):
        out = box.get(role, "") or ""
        # Save the stream: a regex-scrape that discards the console output leaves nothing to say which side
        # (relay/FSM vs codec) failed when a radio goes silent after an over. The whole text goes to the run dir; the
        # summary below is derived from it, not instead of it.
        path = ctx.artifact("console_%s.txt" % role)
        with open(path, "w") as f:
            f.write(out)
        ctx.log("  %s: console stream -> %s (%d bytes, %d lines)" % (role, os.path.basename(path), len(out), out.count("\n")))
        dlv = re.findall(r"rx-delivered=(\d+)\s+rx-decoded=", out)
        rel = re.findall(r"relayed=(\d+)", out)
        tot[role] = (dlv[-1] if dlv else "?", rel[-1] if rel else "?")
        ctx.log("  %s: rx-delivered=%s  relayed=%s  (epilogue totals; '?' = the listen never printed its"
                " epilogue, e.g. the radio was unplugged)" % (role, tot[role][0], tot[role][1]))
        _percall(ctx, role, out)

    bad = False
    for role, sid in (("tx", tx), ("rx", rx)):
        t = _soft(B, ctx, sid, "fault", 20, 6, "E-0305 delta")
        if t is None:
            ctx.log("  %s: E-0305 UNREADABLE — radio off the bus. That is an ABSENT measurement, not"
                    " a +0; this run cannot say whether your presses radiated." % role)
            continue
        n = len(re.findall(r"E-0305", t))
        d = n - f0[role]
        if d > 0:
            ctx.log("  ⛔ %s: E-0305 +%d — %d of your presses KEYED WITH AN UNLOCKED PLL and may have"
                    % (role, d, d))
            ctx.log("     radiated NOTHING. `relayed` cannot tell you that. If the far end")
            ctx.log("     heard nothing for a press, this is why.")
            bad = True
        else:
            ctx.log("  %s: E-0305 +0 — every key had a locked synthesizer." % role)
        hw = _soft(B, ctx, sid, "hw txlast", 15, 6, "hw txlast") or ""
        m = re.search(r"(\d+)\s*ms", " ".join(hw.split()))
        if m:
            ctx.log("  %s: hw txlast = %s ms (the TRUE PA-hot time of the last press)" % (role, m.group(1)))

    ctx.log("  ⓘ The EAR is the instrument here: did each radio reproduce the other's audio? The")
    ctx.log("    counters above say frames moved; only you can say it sounded like speech.")
    return 1 if bad else 0

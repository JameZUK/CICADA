"""codecack — WHY does P1/R0x11 (HPR) fail its relay ACK when P1/R0x10 (HPL) does not?

Non-keying. Single-variable phases, fault count read between each:

  A  P1/R0x10 (HPL) alone, N times      -> is the HPL write reliable on its own?
  B  P1/R0x11 (HPR) alone, N times      -> is HPR reliable ALONE? if yes, the register is fine
  C  0x10 then 0x11, N x                -> two SEPARATE console writes (see the warning below)
  D  the C pair during a LOCAL_TONE     -> is the trigger the SCT's own state?
  E  `hw mute` / `hw unmute`, N x       -> the pair AS THE ENGINE ACTUALLY EMITS IT
  F  E again with `sct verify on`       -> per-drain frame counts: LOST vs MIS-ASSOCIATED

Warning: phases A-D cannot test the engine's pairing. Each write here is its own console command over its own serial
round-trip, so phase C's "pair" is two writes SECONDS apart. The engine emits F_HPL and F_HPR from ONE hw_converge()
loop with NO pacing between fields (the loop calls hw_field_apply() back to back; only the normally-zero
g_hw_armdelay sits between them), milliseconds apart, under a single g_bus hold. A clean C does not eliminate the
pairing hypothesis. Phase E does: `hw unmute` -> hw_unmute() -> hw_out_refresh() + hw_converge(), which is the exact
emission that raises E-0102 on 01/11.

READING IT:
  * B clean, C faulty      -> it is the PAIR. The second relay write of a back-to-back pair does not
                              get its own ACK — either the SCT coalesces, or the first drain reads
                              ahead and consumes the second reply. Fix belongs in codec_wr_p/converge.
  * B faulty too           -> HPR itself is the problem, not the pairing. Look at the register, not
                              the sequencing.
  * A faulty as well       -> the relay is marginal generally and the 200 ms budget is still short.

WHY IT MATTERS: hw_out_refresh() stages F_HPL and F_HPR together and FORCES both, so every mute /
unmute / volume change emits exactly the pair in phase C. Our DMR arm tables write HPL only, which is
what stock's capture shows — so the HPR write is ours, not stock's.

Values are 0x40 = D6 mute, which is the idle state, so this does not change what the speaker plays.
⚠ `audio cw` parses its arguments as HEX (parse_num), so `1 10 40` is page 1, reg 0x10, val 0x40.
"""
import os, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import benchctl as B

RX_REQUIRED = False
N = 10


def _faults(sid):
    out = B.mon(sid, "fault", read_secs=10) or ""
    for ln in out.splitlines():
        s = " ".join(ln.split())
        if "faults this session:" in s:
            try:
                return int(s.split("faults this session:")[1].split()[0])
            except (IndexError, ValueError):
                return -1
    return -1


def _phase(ctx, sid, name, writes):
    B.mon(sid, "fault clear", read_secs=8)
    before = _faults(sid)
    for w in writes:
        B.mon(sid, w, read_secs=8)
    after = _faults(sid)
    d = (after - before) if (after >= 0 and before >= 0) else -1
    ctx.log("  %-28s %d write(s) -> faults %s" % (name, len(writes), d if d >= 0 else "UNREADABLE"))
    return d


def run(ctx, args):
    ctx.log("codecack: isolate the P1/R0x11 relay-ACK failure — non-keying, no PA, no RF")
    tot = {}
    acks_n = {}
    for role, sid in (("tx", B.TX_ID), ("rx", B.RX_ID)):
        ctx.log("-- %s (%s) --" % (role, sid))
        for c, rs in [("rf full", 25), ("sct boot 0", 60)]:
            r = B.mon(sid, c, read_secs=rs, idle_gap=(40 if c.startswith("sct") else 8)) or ""
            ctx.log("  prep %-12s -> %s" % (c, " ".join(r.split())[:60]))

        a = _phase(ctx, sid, "A: HPL 0x10 alone",  ["audio cw 1 10 40"] * N)
        b = _phase(ctx, sid, "B: HPR 0x11 alone",  ["audio cw 1 11 40"] * N)
        c = _phase(ctx, sid, "C: 0x10,0x11 paired", ["audio cw 1 10 40", "audio cw 1 11 40"] * N)
        # D: the SAME pair, but while the SCT is GENERATING A LOCAL TONE. Phases A-C proved the register,
        # the pairing and the 200 ms budget are all fine on an idle radio, so the trigger is state.
        # The faults were only ever seen around tone playback — and during a LOCAL_TONE the SCT is
        # driving the codec itself, which is exactly when a relay write might not be serviced.
        B.mon(sid, "sct tone d1000", read_secs=8)
        d = _phase(ctx, sid, "D: pair DURING local tone", ["audio cw 1 10 40", "audio cw 1 11 40"] * N)
        B.mon(sid, "sct tone off", read_secs=8)
        # E: the engine's own pair. `hw unmute` runs hw_out_refresh() + hw_converge(), which emits F_HPL then F_HPR
        # back-to-back inside ONE converge under g_bus: the emission A-D cannot reproduce, and the one the fault
        # comes from (E-0102 01/11). Measure the mechanism, not just the count. `sct rdystat` exposes
        #   whole frames read       — was the second write's 0x17 physically RECEIVED?
        #   pre-send drained frames — "REAL pushes discarded by sct_send for reply correlation",
        #                             i.e. a reply that ARRIVED and was thrown away by the NEXT send.
        # LOST vs MIS-ASSOCIATED is the whole question, and the fix differs completely:
        #   frames ~= writes AND predrain rises  -> MIS-ASSOCIATED: the reply came, correlation ate it.
        #                                           Fix the drain/correlation, NOT the pacing.
        #   frames  <  writes AND predrain flat  -> LOST: the SCT never answered the 2nd write.
        #                                           Then pacing / one-leg-at-a-time (stock) is the fix.
        B.mon(sid, "sct rdystat clear", read_secs=8)
        e = _phase(ctx, sid, "E: hw mute/unmute (ENGINE pair)", ["hw mute", "hw unmute"] * N)
        rd = B.mon(sid, "sct rdystat", read_secs=10) or ""
        for _l in rd.replace("\r", "\n").split("\n"):
            _t = " ".join(_l.split())
            if "frames read" in _t or "drained frames" in _t or "stale-word" in _t:
                ctx.log("    rdystat: " + _t[:100])
        ctx.log("    (each hw mute/unmute = ONE converge = 2 codec writes -> %d writes expected)"
                % (2 * 2 * N))
        # Phase F: the mechanism, directly. `sct verify on` makes sct_wait_drain print "ack codec rdy|NO-RDY
        # frames=N" after EVERY codec drain. Phase E's rdystat totals cannot discriminate (g_sct_frames_rd counts
        # background service drains too, and pre-send drained frames can differ between radios that both fault, so
        # the pre-send drain is not the mechanism). Per-drain counts settle it:
        #   failing write shows frames=0 AND a preceding write shows frames=2 -> MIS-ASSOCIATED
        #   failing write shows frames=0 and every other shows frames=1       -> LOST (SCT silent)
        # Measured: with verify ON the fault does NOT reproduce (40/40 drains show frames=1 last=type0x40[17 00],
        # faults 0, on both radios, from the command sequence that faults in phase E). The per-drain puts_() adds
        # milliseconds between the two writes, and that is enough. No frames=2 appears (nothing is MIS-ASSOCIATED)
        # and pacing removes the fault (the ACK is genuinely LOST): the SCT cannot service two back-to-back 0x40
        # relay writes ~2 ms apart. Keep this phase: a clean F beside a dirty E is the evidence.
        B.mon(sid, "sct verify on", read_secs=8)
        B.mon(sid, "fault clear", read_secs=8)
        f_before = _faults(sid)
        acks = []
        for i in range(2 * N):
            r = B.mon(sid, "hw mute" if i % 2 == 0 else "hw unmute", read_secs=10) or ""
            for ln in r.replace("\r", "\n").split("\n"):
                t = " ".join(ln.split())
                if "ack codec" in t:
                    acks.append("%02d %s %s" % (i, "mute " if i % 2 == 0 else "unmut", t[:60]))
        f_after = _faults(sid)
        B.mon(sid, "sct verify off", read_secs=8)
        ctx.log("  F: per-drain frame counts (verify on) -> faults %s, %d ack line(s)"
                % ((f_after - f_before) if (f_after >= 0 and f_before >= 0) else "?", len(acks)))
        # The ack count is the structural witness. Each hw mute/unmute is one converge. With the engine forcing BOTH
        # output legs that is 2 codec writes per converge (4*N acks); with F_HPR dropped it is 1 (2*N). So the count
        # says whether the PAIR still exists at all, independently of whether it happened to fault this run.
        acks_n[role] = len(acks)
        bad = [x for x in acks if "NO-RDY" in x or "frames=0" in x or "frames=2" in x]
        for x in (bad if bad else acks[:12]):
            ctx.log("      " + x)
        if bad:
            ctx.log("      ^ frames=2 on one write means the PREVIOUS drain took two replies "
                    "(MIS-ASSOCIATED); all-frames=1 with one NO-RDY means the SCT never answered (LOST).")
        else:
            ctx.log("      ^ NO anomaly, and F faulted %s while E faulted on the SAME commands. The "
                    "verbose print PACES the pair and the bug vanishes => the ACK is LOST to "
                    "back-to-back timing, not mis-associated. That contrast is the measurement."
                    % ((f_after - f_before) if (f_after >= 0 and f_before >= 0) else "?"))
        tot[role] = (a, b, c, d, e)
        ctx.record(rx_required=False, radio=sid, action="codecack", relayed=1,
                   verified=(a == 0 and b == 0 and c == 0 and d == 0 and e == 0),
                   note="%s: A=%d B=%d C=%d D(tone)=%d E(engine-pair)=%d faults" % (role, a, b, c, d, e))

    ctx.log("-- DONE --")
    for role, (a, b, c, d, e) in tot.items():
        ctx.log("  %s  A(HPL)=%s  B(HPR)=%s  C(2 console writes)=%s  D(during tone)=%s  "
                "E(ENGINE pair)=%s" % (role, a, b, c, d, e))
    anyd = any(v[3] > 0 for v in tot.values())
    anyb = any(v[1] > 0 for v in tot.values())
    anyc = any(v[2] > 0 for v in tot.values())
    anya = any(v[0] > 0 for v in tot.values())
    anye = any(v[4] > 0 for v in tot.values())
    # E is checked BEFORE C, because C cannot reproduce the engine's back-to-back emission at all (two console
    # round-trips, seconds apart) while E is that exact emission. A clean C says nothing about the pairing; a dirty
    # E indicts it.
    if anye and not anyb:
        ctx.log("VERDICT: it is the ENGINE'S BACK-TO-BACK PAIR — HPR is fine alone and fine as two "
                "separate console writes, but faults when hw_converge() emits F_HPL then F_HPR with no "
                "pacing under one g_bus hold. The second relay write loses its ACK. Fix belongs in "
                "codec_wr_p / the converge (pace or re-sync between codec fields), NOT in the register.")
    elif anya:
        ctx.log("VERDICT: even HPL alone faults — the relay is marginal generally, budget still short")
    elif anyc and not anyb:
        ctx.log("VERDICT: it is the PAIR — HPR is fine alone but the SECOND back-to-back relay write "
                "loses its ACK. Fix belongs in codec_wr_p / the converge, not in the register.")
    elif anyb:
        ctx.log("VERDICT: HPR itself faults even alone — the register, not the sequencing")
    elif anyd:
        ctx.log("VERDICT: the trigger is the SCT'S OWN STATE — the identical pair is clean on an idle "
                "radio and faults while the SCT drives a LOCAL_TONE. A relay write is not serviced "
                "while the SCT owns the codec; the fix is to not write then, or to wait for it.")
    else:
        paired = [r for r, n in acks_n.items() if n > 2 * N + (N // 2)]   # ~4N = both legs still sent
        if paired:
            ctx.log("VERDICT: no faults this run, but phase F still shows ~2 codec writes per converge "
                    "on %s — the PAIR IS STILL THERE and simply did not lose an ACK this time. E is "
                    "intermittent (~1 in 10); do NOT read a single clean run as fixed."
                    % ", ".join(sorted(paired)))
        else:
            ctx.log("VERDICT: clean in every phase AND phase F shows ONE codec write per converge "
                    "(%s ack lines, was ~%d) — the back-to-back pair is GONE BY CONSTRUCTION, not "
                    "merely lucky: F_HPR is no longer written."
                    % ("/".join(str(acks_n[r]) for r in sorted(acks_n)), 4 * N))
    return 0

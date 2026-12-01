"""retuneband — does a CROSS-BAND retune (VHF<->UHF) fail to lock where a same-band one does not? Non-keying.

Why: an RX can log E-0303 "retune did not lock" twice in one boot, both with context 01/b8 = 440 MHz, at uptime 770 ms
and 32165 ms, each followed 5-10 ms later by E-0302 (the PLL watchdog reporting the same event late). Alternating
retunes 440000<->440500 produce ZERO failures, but that is not a valid test of the failure: BOTH frequencies are UHF,
so it never crosses the band split (RF_BAND_SPLIT_KHZ = 200000) and cannot exercise the path the boot takes.

The boot really does cross the band, and that is what makes this the right axis:
  main.c  audio_boot_seq()  -> "PLL TUNE" = rf_tune(g_cur_khz), and g_cur_khz is still its
                               static initialiser 145500 (VHF): radio_cfg_load() has not run.
  main.c  systick_1ms_start()  <- the fault clock's ZERO. Uptime is measured from HERE, not reset.
  main.c  chan_boot() -> chan_load() -> rf_tune(440000)   (UHF)  ~770 ms on that clock.
So the 770 ms failure is the session's FIRST VHF->UHF transition, taken with g_vco_cal_khz=145500,
i.e. the full at1846s_vco_cal() + 100x1ms lock poll path, which returned never-locked.

ARMS (control FIRST and LAST, R-P3: a control that also fails is the only thing that can tell a real effect from a
sick bench):
  1. same-band  440000 <-> 440500   (control)
  2. cross-band 145500 <-> 440000   (the boot's own transition)
  3. same-band  440000 <-> 440500   (control, again, LAST)
Both radios run every arm, so the TX is a second, independent control on a different unit.

HOW TO READ IT
  * cross-band fails, same-band clean, on BOTH radios -> the band transition is the trigger; the
    driver needs to handle a band change (settle/retry/verify) rather than assume one cal pulse.
  * cross-band fails on the RX only                   -> per-unit marginality ON THE CROSS-BAND PATH.
    Still a firmware bug to handle: stock tunes the same silicon across bands.
  * every arm clean                                   -> the band crossing is NOT the trigger either;
    the two boot failures are tied to something else at boot and this axis is eliminated. Say so.
  * a CONTROL arm fails                               -> the bench/radio is not in a fit state; the
    cross-band numbers from this run mean nothing. Report it as void, not as a result.

TWO INDEPENDENT SIGNALS PER TUNE, deliberately: `rf freq` prints its own per-tune verdict (LOCKED /
unlock) AND rf_tune increments g_rf_tune_fail, reported by `rf pllwd` as "retunes that never locked".
They are read separately and compared; if they disagree, the instrument is wrong and neither is a
result.

RESTORES 440000 ON EVERY EXIT PATH and verifies it: a radio left parked off-frequency reads as "RX delivers nothing".

Non-keying: rf_tune() does not key the PA, and tuning the RFIC to VHF emits nothing. Writes only RAM tuning state and
the `rf` A/B switches below, each restored to its shipped value on every exit.

samefreq=1 (the RX re-entry repair): the arms become control(440000<->440500, a real retune = VCO cal) ->
SAME-FREQ(440000<->440000, the cached no-cal path = rx_on latch only, where run-start E-0303s come from) -> control
LAST. Every unlocked tune is then scored REPAIRED or not: wait past the watchdog's 100 ms backoff, read `rf pllwd`,
and require LOCKED plus an RX re-entry.
force=1: FORCE an idle unlock the natural rate will not give on demand (0 misses in 120 same-freq tunes): latch an
out-of-range word (1000 MHz) with the chip's own x006 -> x026 rx_on edge while g_cur_khz stays at 440000, then, past
the 100 ms backoff, require `rf pllwd` to read LOCKED with an RX re-entry. A synth cannot lock at 1000 MHz, so a
relock proves the re-entry rewrote the real frequency. An iteration whose forced write did not unlock (re-entries
unchanged AND locked) is VOID, never a pass. Non-keying: 0x30 writes keep tx_on clear.
sweep=1 (the LOCK-QUALITY MAP): is a radio's marginal relock tied to FREQUENCY? For each point lo..hi (kHz, step
kHz): one MOVE retune onto it, then k SAME-frequency re-latches, the exact operation that misses in service (the RX
re-entry at an unchanged frequency, mode_dmr.inc.c). Per point it scores the `retune re-edges` delta (a 2nd/3rd latch
edge was needed = a first-edge miss) and `retunes that never locked` (all three edges missed = E-0303). Home (440000)
is measured FIRST and LAST as the per-radio control; the other radio is the independent-unit control. vcocal=1 runs
the same map with `rf vcocal 1` (the forced full-cal path: edges are then not used, so only never-locked scores;
restored to 0 on every exit).
cond=1 (the VCO-CAL A/B): does ONE full VCO cal on ARRIVAL at a frequency stop the first-edge misses of the no-cal
SAME-frequency re-latches that follow (the in-service miss)? Per point and round, two arms in alternating order (A B,
then B A): A = arrive from point+500 kHz the shipped way (no cal); B = arrive with `rf vcocal 1` (one full cal), then
`rf vcocal 0`. Both arms then run the SAME k no-cal re-latches, and ONLY those are scored (re-edge / never-locked
deltas read after the arrival), so the arms differ in one variable.
ab=idlefirst|e78|both (WHICH rf_tune step makes a radio miss?): the hop path (rf_hop_fast: idle only for three
register writes, then ONE edge) can land first-time 159/165 on a radio whose rf_tune re-latch misses ~80 %.
rf_tune's extra steps are A/B-able with its existing stock-order switches: `rf idlefirst` (0x30 idle + 1 ms BEFORE
the writes) and `rf e78` (stock's 0x3A/0x7A/0x79 RMW clears). Arms at pts (default 440000), base vs variant (the
switch OFF), alternating order per round; the SAME k no-cal re-latches scored. Switches restored ON on every exit.
ab=latchgap: the IDLE LENGTH before the edge: `rf latchgap 0` (shipped) vs `rf latchgap 20` (~stock's 21 ms un-key
idle).
Args: ab=idlefirst|e78|both|latchgap pts=440000 k=10 rounds=4
single=1 (is a missing radio SLOW or DEAD?): this firmware's retune gives each latch edge ~2 ms, then fires ANOTHER
edge, restarting the acquisition; stock fires ONE edge (0x4006 -> 0x4026) and its watchdog looks 100 ms later. With
the firmware's watchdog off (`rf pllwd 0`, so nothing re-latches behind it), each trial fires exactly stock's one edge
at the parked frequency and reads 0x0D[15] ~0.5 s later (a console round trip). Locked = the unit locks on one edge
given time (the re-edge policy would then be the defect); unlocked = it truly did not lock. Refuses to run unless
0x30 reads 0x4026 (DMR idle RX). Watchdog restored ON and 440000 re-tuned on every exit.
Args: single=1 n=20
Args: cond=1 pts=440000,441000,445000 k=10 rounds=3 (vcocal restored to 0 on every exit)
Args: n=8  who=both|tx|rx  samefreq=0|1  force=0|1  sweep=0|1 lo=430000 hi=450000 step=250 k=6 vcocal=0|1
"""
import os, re, sys, time
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import benchctl as B
from _common import prep_tx

RX_REQUIRED = False

NEVER_LOCKED = re.compile(r"retunes that never locked\s*=\s*(\d+)")
REPAIRS      = re.compile(r"repairs=(\d+)")
REENTRIES    = re.compile(r"RX re-entries=(\d+)")
REEDGES      = re.compile(r"retune re-edges = (\d+)")
HOME_KHZ     = 440000


def _counters(sid):
    """(never_locked, pll_repairs) from `rf pllwd`, or (None, None) if it could not be read."""
    out = B.mon(sid, "rf pllwd", read_secs=10) or ""
    nl, rp = NEVER_LOCKED.search(out), REPAIRS.search(out)
    return (int(nl.group(1)) if nl else None, int(rp.group(1)) if rp else None)


def _arm(ctx, sid, tag, a_khz, b_khz, n, verify_repair=False):
    """Alternate a<->b n times. Returns (tunes, unlock_from_text, counter_delta[, repaired]) or None.
    verify_repair: after each unlocked tune, wait past the 100 ms backoff and require `rf pllwd` to read
    LOCKED with an RX re-entry — the watchdog's repair, scored per miss (samefreq=1)."""
    repaired = 0
    before, rep_before = _counters(sid)
    if before is None:
        ctx.log("    %s: rf pllwd UNREADABLE -- arm VOID (an absent measurement, not a zero)" % tag)
        return None

    tunes, unlocks, fails = 0, 0, []
    for i in range(n):
        for khz in (a_khz, b_khz):
            out = B.mon(sid, "rf freq %d" % khz, read_secs=8) or ""
            tunes += 1
            if "LOCKED" in out:
                pass
            elif "unlock" in out:
                unlocks += 1
                fails.append(khz)
                ctx.log("    %s: ** unlock ** on tune %d -> %d kHz" % (tag, tunes, khz))
                if verify_repair:
                    r0 = REENTRIES.search(B.mon(sid, "rf pllwd", read_secs=10) or "")
                    time.sleep(0.5)
                    pw = B.mon(sid, "rf pllwd", read_secs=10) or ""
                    r1 = REENTRIES.search(pw)
                    ok = ("** UNLOCKED **" not in pw and "LOCKED" in pw)
                    dre = (int(r1.group(1)) - int(r0.group(1))) if (r0 and r1) else None
                    repaired += 1 if ok else 0
                    ctx.log("    %s:    -> %s  (RX re-entries +%s)" % (tag, "REPAIRED (locked)" if ok
                            else "⛔ STILL UNLOCKED", dre if dre is not None else "?"))
            else:
                ctx.log("    %s: no verdict parsed on tune %d -> %d kHz (raw: %r)"
                        % (tag, tunes, khz, " ".join(out.split())[:80]))

    after, rep_after = _counters(sid)
    if after is None:
        ctx.log("    %s: rf pllwd UNREADABLE after the arm -- arm VOID" % tag)
        return None
    delta = after - before
    ctx.log("    %s: %d tunes | text says %d unlock | counter delta %d (%d -> %d) | pll repairs +%d"
            % (tag, tunes, unlocks, delta, before, after, (rep_after or 0) - (rep_before or 0)))
    if delta != unlocks:
        ctx.log("    %s: ⚠ THE TWO SIGNALS DISAGREE (text %d vs counter %d) -- the instrument is "
                "wrong, so neither number is a result." % (tag, unlocks, delta))
    if fails:
        ctx.log("    %s: failing targets = %s" % (tag, ", ".join("%d" % f for f in sorted(set(fails)))))
    if verify_repair:
        ctx.log("    %s: unlocked tunes repaired by the watchdog: %d/%d" % (tag, repaired, unlocks))
        return (tunes, unlocks, delta, repaired)
    return (tunes, unlocks, delta)


def _edges(sid):
    """(re_edges, never_locked) from ONE `rf pllwd`, or None if either is unreadable."""
    out = B.mon(sid, "rf pllwd", read_secs=10) or ""
    e, nl = REEDGES.search(out), NEVER_LOCKED.search(out)
    return (int(e.group(1)), int(nl.group(1))) if (e and nl) else None


def _sweep(ctx, sid, tag, points, k):
    """The lock-quality map: per point one MOVE + k SAME re-latches; score re-edge / never-locked deltas.
    Returns {khz: (tunes, edges, nolock, text_unlocks)}; a point whose counters did not read is omitted (VOID)."""
    res = {}
    prev = _edges(sid)
    if prev is None:
        ctx.log("    %s: rf pllwd UNREADABLE -- map VOID" % tag); return res
    for khz in points:
        txt = 0
        for i in range(k + 1):                               # i == 0 is the MOVE onto the point
            out = B.mon(sid, "rf freq %d" % khz, read_secs=8) or ""
            if "LOCKED" not in out:
                txt += 1
        cur = _edges(sid)
        if cur is None:
            ctx.log("    %s: %d kHz counters UNREADABLE -- point VOID" % (tag, khz)); continue
        de, dn = cur[0] - prev[0], cur[1] - prev[1]
        prev = cur
        res[khz] = (k + 1, de, dn, txt)
        ctx.log("    %s: %7d kHz  tunes=%d  re-edges=+%d  never-locked=+%d%s%s"
                % (tag, khz, k + 1, de, dn, "  " + "#" * de if de else "",
                   "" if dn == txt else "  ⚠ text says %d unlocked (counter %d) -- instrument disagrees" % (txt, dn)))
    return res


def _cond_arm(ctx, sid, tag, khz, k, cal):
    """One cond=1 A/B arm: arrive at khz from khz+500 (cal=True: through ONE forced full VCO cal), then k no-cal
    SAME re-latches. Returns (k, re_edges, never_locked) over the k re-latches only, or None if unreadable."""
    B.mon(sid, "rf freq %d" % (khz + 500), read_secs=8)
    if cal:
        B.mon(sid, "rf vcocal 1", read_secs=6)
    B.mon(sid, "rf freq %d" % khz, read_secs=8)
    if cal:
        B.mon(sid, "rf vcocal 0", read_secs=6)
    c0 = _edges(sid)
    for i in range(k):
        B.mon(sid, "rf freq %d" % khz, read_secs=8)
    c1 = _edges(sid)
    if c0 is None or c1 is None:
        ctx.log("    %s: %d kHz %s counters UNREADABLE -- arm VOID" % (tag, khz, "B(cal)" if cal else "A(plain)"))
        return None
    r = (k, c1[0] - c0[0], c1[1] - c0[1])
    ctx.log("    %s: %7d kHz  %-8s  %d re-latches  re-edges=+%d  never-locked=+%d"
            % (tag, khz, "B(cal)" if cal else "A(plain)", k, r[1], r[2]))
    return r


# name -> (base commands, variant commands, restore commands). Base = the shipped value.
AB_SWITCH = {
    "idlefirst": (["rf idlefirst 1"], ["rf idlefirst 0"], ["rf idlefirst 1"]),
    "e78":       (["rf e78 1"], ["rf e78 0"], ["rf e78 1"]),
    "both":      (["rf idlefirst 1", "rf e78 1"], ["rf idlefirst 0", "rf e78 0"], ["rf idlefirst 1", "rf e78 1"]),
    # idle BEFORE the edge: stock's un-key idles ~21 ms, this firmware's ~1-2 ms. latchgap holds rx_on low
    # between the latch's 0x4006 and 0x4026 (rf.inc.c, max 50 ms); shipped 0.
    "latchgap":  (["rf latchgap 0"], ["rf latchgap 20"], ["rf latchgap 0"]),
}


def _ab_arm(ctx, sid, tag, khz, k, sw, variant):
    """k no-cal SAME re-latches at khz under the base or variant commands."""
    base, var, _ = AB_SWITCH[sw]
    for c in (var if variant else base):
        B.mon(sid, c, read_secs=6)
    B.mon(sid, "rf freq %d" % khz, read_secs=8)
    c0 = _edges(sid)
    for i in range(k):
        B.mon(sid, "rf freq %d" % khz, read_secs=8)
    c1 = _edges(sid)
    for c in AB_SWITCH[sw][2]:
        B.mon(sid, c, read_secs=6)
    name = "VARIANT(%s)" % ",".join(var) if variant else "base"
    if c0 is None or c1 is None:
        ctx.log("    %s: %d kHz %s counters UNREADABLE -- arm VOID" % (tag, khz, name)); return None
    r = (k, c1[0] - c0[0], c1[1] - c0[1])
    ctx.log("    %s: %7d kHz  %-26s %d re-latches  re-edges=+%d  never-locked=+%d" % (tag, khz, name, k, r[1], r[2]))
    return r


def _single(ctx, sid, tag, n):
    """n single stock-shaped latch edges with the watchdog off; count 0x0D[15] set ~0.5 s later."""
    m = re.search(r"reg 30 = ([0-9a-fA-F]{4})", B.mon(sid, "rf r 0x30", read_secs=6) or "")
    if not m or int(m.group(1), 16) != 0x4026:
        ctx.log("    %s: 0x30=%s is not DMR idle RX 4026 -- VOID" % (tag, m.group(1) if m else "?")); return None
    B.mon(sid, "rf pllwd 0", read_secs=6)
    locked = unl = void = 0
    try:
        for i in range(n):
            B.mon(sid, "rf w 0x30 0x4006", read_secs=4)
            B.mon(sid, "rf w 0x30 0x4026", read_secs=4)
            time.sleep(0.5)
            r = re.search(r"reg 0d = ([0-9a-fA-F]{4})", B.mon(sid, "rf r 0x0d", read_secs=6) or "", re.I)
            if not r:
                void += 1; continue
            v = int(r.group(1), 16)
            if v & 0x8000: locked += 1
            else:
                unl += 1; ctx.log("    %s #%d: ** UNLOCKED ** 0x0D=%04x ~0.5 s after ONE edge" % (tag, i + 1, v))
    finally:
        B.mon(sid, "rf pllwd 1", read_secs=6)
    ctx.log("    %s: one edge, left alone: LOCKED %d / UNLOCKED %d / VOID %d" % (tag, locked, unl, void))
    return (locked, unl, void)


def _force(ctx, sid, tag, n):
    """force=1: n forced idle unlocks, each scored REPAIRED / NOT REPAIRED / VOID."""
    ok = bad = void = 0
    for i in range(n):
        m = re.search(r"reg 30 = ([0-9a-fA-F]{4})", B.mon(sid, "rf r 0x30", read_secs=6) or "")
        if not m:
            ctx.log("    %s #%d: could not read 0x30 -- VOID" % (tag, i + 1)); void += 1; continue
        r30 = int(m.group(1), 16)
        if r30 & 0x40 or not r30 & 0x20:
            ctx.log("    %s #%d: 0x30=%04x is not idle RX (tx_on set or rx_on clear) -- VOID" % (tag, i + 1, r30))
            void += 1; continue
        r0 = REENTRIES.search(B.mon(sid, "rf pllwd", read_secs=10) or "")
        word = 1000000 * 16                                    # 1000 MHz: outside the AT1846S range
        B.mon(sid, "rf w 0x29 0x%x" % ((word >> 16) & 0x3FFF), read_secs=4)
        B.mon(sid, "rf w 0x2a 0x%x" % (word & 0xFFFF), read_secs=4)
        B.mon(sid, "rf w 0x30 0x%x" % (r30 & ~0x60), read_secs=4)  # x006
        B.mon(sid, "rf w 0x30 0x%x" % r30, read_secs=4)            # x026: the rx_on edge latches the bogus word
        time.sleep(0.6)                                         # > the 100 ms backoff + one watchdog poll
        pw = B.mon(sid, "rf pllwd", read_secs=10) or ""
        r1 = REENTRIES.search(pw)
        dre = (int(r1.group(1)) - int(r0.group(1))) if (r0 and r1) else None
        locked = ("** UNLOCKED **" not in pw and "LOCKED" in pw)
        if dre is None:
            ctx.log("    %s #%d: counters unreadable -- VOID" % (tag, i + 1)); void += 1
        elif dre == 0 and locked:
            ctx.log("    %s #%d: the forced word did not unlock (no re-entry, locked) -- VOID" % (tag, i + 1)); void += 1
        elif dre > 0 and locked:
            ctx.log("    %s #%d: REPAIRED -- RX re-entries +%d, LOCKED" % (tag, i + 1, dre)); ok += 1
        else:
            ctx.log("    %s #%d: ⛔ NOT REPAIRED -- RX re-entries +%d, still unlocked" % (tag, i + 1, dre)); bad += 1
    ctx.log("    %s: forced unlocks REPAIRED %d / NOT %d / VOID %d" % (tag, ok, bad, void))
    return ok, bad, void


def run(ctx, args):
    n = int(args.get("n", "8"))                    # round trips per arm -> 2n tunes
    samefreq = str(args.get("samefreq", "0")) not in ("0", "", "no")
    force = str(args.get("force", "0")) not in ("0", "", "no")
    who = args.get("who", "both")
    sweep = str(args.get("sweep", "0")) not in ("0", "", "no")
    vcocal = str(args.get("vcocal", "0")) not in ("0", "", "no")
    cond = str(args.get("cond", "0")) not in ("0", "", "no")
    single = str(args.get("single", "0")) not in ("0", "", "no")
    ab = args.get("ab", "")
    if ab and ab not in AB_SWITCH:
        ctx.log("ab=%s unknown (%s)" % (ab, "|".join(AB_SWITCH))); return 1
    sids = []
    if who in ("both", "tx"): sids.append(("tx", B.TX_ID))
    if who in ("both", "rx"): sids.append(("rx", B.RX_ID))

    ctx.log("retuneband: is a CROSS-BAND retune the thing that fails?")
    ctx.log("  arms per radio: same-band(control) -> cross-band -> same-band(control LAST)")
    ctx.log("  %d round trips per arm = %d tunes per arm; non-keying (rf_tune does not key the PA)" % (n, 2 * n))

    results = {}
    try:
        for role, sid in sids:
            ctx.log("=" * 12 + " %s : %s " % (role, sid) + "=" * 12)
            # `rf full` ALONE resets the SCT (rf_poweron pulses PD6) and nothing reloads it, leaving the radio with no
            # baseband, a phantom carrier pinning the RX service, and a console too starved to answer this recipe or
            # its teardown (every arm VOID). prep_tx is the one shared prep: full init, tune, `sct boot 0`.
            prep_tx(sid, ctx, HOME_KHZ)
            if ab:
                pts = [int(x) for x in str(args.get("pts", "440000")).split(",")]
                k, rounds = int(args.get("k", "10")), int(args.get("rounds", "4"))
                tot = {False: [0, 0, 0], True: [0, 0, 0]}
                for rd in range(rounds):
                    for khz in pts:
                        for var in ((False, True) if rd % 2 == 0 else (True, False)):
                            r = _ab_arm(ctx, sid, "%s r%d" % (role, rd + 1), khz, k, ab, var)
                            if r:
                                for j in range(3): tot[var][j] += r[j]
                results[role] = {"ab": tot}
                continue
            if single:
                results[role] = {"single": _single(ctx, sid, "%s ONE-EDGE" % role, int(args.get("n", "20")))}
                continue
            if cond:
                pts = [int(x) for x in str(args.get("pts", "440000,441000,445000")).split(",")]
                k, rounds = int(args.get("k", "10")), int(args.get("rounds", "3"))
                tot = {False: [0, 0, 0], True: [0, 0, 0]}
                for rd in range(rounds):
                    for khz in pts:
                        for cal in ((False, True) if rd % 2 == 0 else (True, False)):
                            r = _cond_arm(ctx, sid, "%s r%d" % (role, rd + 1), khz, k, cal)
                            if r:
                                for j in range(3): tot[cal][j] += r[j]
                results[role] = {"cond": tot}
                continue
            if sweep:
                lo, hi = int(args.get("lo", "430000")), int(args.get("hi", "450000"))
                step, k = int(args.get("step", "250")), int(args.get("k", "6"))
                pts = [HOME_KHZ] + list(range(lo, hi + 1, step)) + [HOME_KHZ]
                if vcocal:
                    ctx.log("    %s: `rf vcocal 1` -> %s" % (role, " ".join((B.mon(sid, "rf vcocal 1", read_secs=6) or "").split())[:70]))
                ctx.log("    %s: map %d..%d step %d kHz, k=%d same-freq re-latches per point (home first+last)"
                        % (role, lo, hi, step, k))
                first = _sweep(ctx, sid, role + " ctl-first", pts[:1], k)
                body = _sweep(ctx, sid, role, pts[1:-1], k)
                last = _sweep(ctx, sid, role + " ctl-last", pts[-1:], k)
                results[role] = {"sweep": (first, body, last)}
                continue
            if force:
                results[role] = {"force": _force(ctx, sid, "%s FORCED" % role, n)}
                continue
            if samefreq:
                results[role] = {
                    "control_first": _arm(ctx, sid, "%s same-band #1" % role, HOME_KHZ, 440500, n),
                    "crossband":     _arm(ctx, sid, "%s SAME-FREQ" % role, HOME_KHZ, HOME_KHZ, n, True),
                    "control_last":  _arm(ctx, sid, "%s same-band #2" % role, HOME_KHZ, 440500, n),
                }
                continue
            results[role] = {
                "control_first": _arm(ctx, sid, "%s same-band #1" % role, HOME_KHZ, 440500, n),
                "crossband":     _arm(ctx, sid, "%s CROSS-BAND"  % role, 145500,   HOME_KHZ, n),
                "control_last":  _arm(ctx, sid, "%s same-band #2" % role, HOME_KHZ, 440500, n),
            }
    finally:
        # never leave a radio parked off its bench frequency, on ANY exit path.
        for role, sid in sids:
            if ab:
                for c in AB_SWITCH[ab][2]:
                    B.mon(sid, c, read_secs=6)               # the shipped default; never leave an A/B arm set
            if (sweep and vcocal) or cond:
                B.mon(sid, "rf vcocal 0", read_secs=6)       # the shipped default; never leave the A/B arm set
            B.mon(sid, "rf freq %d" % HOME_KHZ, read_secs=10)
            out = B.mon(sid, "rf pllstat", read_secs=8) or ""
            ctx.log("  restore %s -> %d kHz : %s" % (role, HOME_KHZ, " ".join(out.split())[:90]))

    if ab:
        ctx.log("-- rf_tune STEP A/B: %s --" % ab)
        for role, r in results.items():
            a, b = r["ab"][False], r["ab"][True]
            ctx.log("  %s: base %d/%d re-edges (%.1f%%) never-locked %d | variant %s %d/%d (%.1f%%) never-locked %d"
                    % (role, a[1], a[0], 100.0 * a[1] / max(a[0], 1), a[2], ",".join(AB_SWITCH[ab][1]), b[1], b[0],
                       100.0 * b[1] / max(b[0], 1), b[2]))
        return 0
    if single:
        ctx.log("-- ONE STOCK EDGE, LEFT ALONE --")
        for role, r in results.items():
            ctx.log("  %s: %s" % (role, "VOID" if not r["single"] else
                    "locked %d / unlocked %d / void %d" % r["single"]))
        return 0
    if cond:
        ctx.log("-- VCO-CAL A/B --  first-edge misses on no-cal SAME re-latches, by how the radio ARRIVED")
        for role, r in results.items():
            a, b = r["cond"][False], r["cond"][True]
            ctx.log("  %s: A(plain arrival) %d/%d re-edges (%.1f%%) never-locked %d | B(cal arrival) %d/%d (%.1f%%) never-locked %d"
                    % (role, a[1], a[0], 100.0 * a[1] / max(a[0], 1), a[2], b[1], b[0], 100.0 * b[1] / max(b[0], 1), b[2]))
        return 0
    if sweep:
        ctx.log("-- LOCK-QUALITY MAP --  a first-edge miss rate per point; never-locked = E-0303")
        rc = 0
        for role, r in results.items():
            first, body, last = r["sweep"]
            if not body or not first or not last:
                ctx.log("  %s: map or a home control VOID -- no verdict" % role); rc = 1; continue
            t = sum(v[0] for v in body.values()); e = sum(v[1] for v in body.values())
            nl = sum(v[2] for v in body.values())
            worst = sorted(body.items(), key=lambda kv: -kv[1][1])[:6]
            ctx.log("  %s: %d points, %d tunes: re-edges %d (%.1f%%/tune) never-locked %d | home first %s last %s"
                    % (role, len(body), t, e, 100.0 * e / max(t, 1), nl,
                       "%d/%d" % (list(first.values())[0][1], list(first.values())[0][0]),
                       "%d/%d" % (list(last.values())[0][1], list(last.values())[0][0])))
            ctx.log("  %s: worst points: %s" % (role, "  ".join("%d:+%d" % (f, v[1]) for f, v in worst)))
            clean = [f for f, v in sorted(body.items()) if v[1] == 0 and v[2] == 0]
            ctx.log("  %s: clean points %d/%d" % (role, len(clean), len(body)))
        return rc
    if force:
        ctx.log("-- VERDICT (force: the idle RX re-entry repair) --")
        rc = 0
        for role, r in results.items():
            ok, bad, void = r["force"]
            ctx.log("  %s: forced idle unlocks repaired %d/%d (VOID %d)" % (role, ok, ok + bad, void))
            if bad or ok == 0:
                rc = 1
        return rc
    if samefreq:
        ctx.log("-- VERDICT (samefreq: the idle repair) --")
        rc = 0
        for role, r in results.items():
            sf = r.get("crossband")
            if not sf or r.get("control_first") is None or r.get("control_last") is None:
                ctx.log("  %s: an arm was UNREADABLE -- no verdict." % role); rc = 1; continue
            t, u, d, rep = sf
            ctx.log("  %s: same-freq %d tunes, %d unlocked, %d REPAIRED by the RX re-entry%s"
                    % (role, t, u, rep, "" if rep == u else "  ⛔ %d NOT repaired" % (u - rep)))
            if rep != u:
                rc = 1
        return rc
    ctx.log("-- VERDICT --")
    rc = 0
    for role, r in results.items():
        cf, cb, cl = r["control_first"], r["crossband"], r["control_last"]
        if cf is None or cb is None or cl is None:
            ctx.log("  %s: an arm was UNREADABLE -- no verdict for this radio." % role); rc = 1; continue
        ctrl = cf[2] + cl[2]
        if ctrl:
            ctx.log("  %s: ⛔ A CONTROL ARM FAILED (%d same-band no-locks). This radio is not in a fit "
                    "state; its cross-band number (%d) proves nothing." % (role, ctrl, cb[2]))
            rc = 1
        elif cb[2]:
            ctx.log("  %s: REPRODUCED -- cross-band %d/%d never locked, same-band 0/%d across BOTH "
                    "controls. The band transition is the trigger." % (role, cb[2], cb[0], cf[0] + cl[0]))
        else:
            ctx.log("  %s: cross-band 0/%d and same-band 0/%d -- NOT reproduced on this unit."
                    % (role, cb[0], cf[0] + cl[0]))
    if all(r["crossband"] and r["crossband"][2] == 0 for r in results.values() if r["control_first"]):
        ctx.log("  => the band crossing is ELIMINATED as the trigger. The two boot failures are tied "
                "to something else about boot; do not re-chase this axis.")
    return rc

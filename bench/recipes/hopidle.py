"""hopidle — is IDLE FH HOPPING what makes retunes fail to lock (E-0303)? Intervention test, non-keying.

Why: an FH-armed RX accumulates E-0303 "retune did not lock" at roughly 1 per 370 s, each followed 5-10 ms later by
E-0302 from the PLL watchdog, while a TX with no hop plan logs ZERO in 269856 watchdog checks (~7.5 h). The units are
the same silicon, so the difference is CONFIGURATION:

    RX: `hop RANGE N=8 [440000..440175 @25000Hz]`   -> idle-hops; MEASURED khz 440000 -> 440075
    TX: `hop LIST N=0`                              -> never retunes at all

and when a radio is idle (not keyed, no live RX call) fh_hop_tick takes its `cold` branch, which calls hop_tune() ->
rf_tune() with a FULL VCO cal + 100x1ms lock poll ON EVERY DWELL (mode_dmr.inc.c, the cold-acquisition path). So the
RX runs a full cal every 8 s and the TX runs none.

Why the test is set-and-wait: a probe driven from the CONSOLE (forced `hop step`, alternating retunes, a cross-band
A/B) holds g_bus for its whole span, which serialises the service thread out of the way: precisely the context the
failure happens in (0 failures in 96 console tunes vs a steady rate in the background). A test that cannot produce
the event is not evidence of its absence.

THE INTERVENTION. Stop the hopping and see whether the failures stop with it; then put it back and see
whether they return. Nothing is driven from the console during an observation window -- the recipe
sets the state, then waits and reads counters.

  ARM 1  hop cleared  (the intervention)
  ARM 2  hop re-armed (the CONTROL, run LAST: an arm that ALSO fails would mean the bench, not FH)

Baseline for power: ~1 failure per 370 s while armed, so a 900 s window expects ~2.4. Seeing 0 with
hopping cleared and >0 with it restored is the result; seeing 0 in BOTH means the window was too
short to conclude anything and the recipe says so rather than claiming a null.

RESTORES `hop range 440000 25000 8` and parks 440000 on every exit path: a radio left on a stale FH channel reads as
"RX delivers nothing".

Non-keying: rf_tune()/hop_tune() do not key the PA. Writes the RAM hop plan only (the restore above). Exit 1 when an
arm is VOID or the hop state did not clear / re-arm.
Args: secs=900 (per arm)  who=rx|tx (default rx)

land=1, the hop-landing measurement: what does a radio with a marginal relock pay when it HOPS? Both radios, the
PAIRED plan as it stands (no `hop range`, which would rewrite the band plan), FH toggled with `hop on`/`hop off`
only. Arms, console idle through each window: FH OFF (control) -> FH ON -> FH OFF (control LAST). Per arm and radio,
the `rf pllwd` deltas: FH land cal-free (landed on the first latch) / escalated (missed it; hop_land fell back to
rf_tune's re-edge path) / still-deaf (never locked = E-0303), plus re-edges and never-locked. The escalation rate IS
the per-landing first-latch miss rate, the other radio being the control. Restores the FH enable to what it found and
parks 440000 on every exit path.
Args: land=1 secs=600 (FH-on window; each control is secs/2)
      plan='<cmd>;<cmd>...' with land=1: apply these plan commands to BOTH radios (RAM) first, e.g. a two-band
      plan + `hop band overs`, so the idle dual-watch search lands CROSS-BAND every ~170 ms; `plan local` follows, so a
      paired master hops the edit instead of holding it as a draft (#111). benchctl's teardown reloads the stored plan.
"""
import os, re, sys, time
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import benchctl as B
import _common as C   # plan_local (#111): a paired master holds a `plan` edit as a draft

RX_REQUIRED = False

NEVER_LOCKED = re.compile(r"retunes that never locked\s*=\s*(\d+)")
REPAIRS      = re.compile(r"repairs=(\d+)")
HOME_KHZ     = 440000
HOP_BASE, HOP_STEP, HOP_N = 440000, 25000, 8     # the RX's shipped bench hopset, restored verbatim


def _counters(sid):
    out = B.mon(sid, "rf pllwd", read_secs=10) or ""
    nl, rp = NEVER_LOCKED.search(out), REPAIRS.search(out)
    return (int(nl.group(1)) if nl else None, int(rp.group(1)) if rp else None, out)


def _pllwd_detail(ctx, sid, tag, raw):
    """Log the caller tag and the landing counters, not just two totals.
    `rf pllwd` carries the one line that says WHICH retune failed, "last no-lock: <kHz> asked by <file>:<line>"
    (rf.inc.c's g_rf_tf_file/_line), plus the hop_land tally (cal-free landings vs escalated-to-cal vs still-deaf).
    never-locked/repairs alone say THAT a retune failed, never WHICH; naming the site is the difference between
    chasing it and guessing."""
    for ln in (raw or "").splitlines():
        ln = " ".join(ln.split())
        if not ln:
            continue
        if ("no-lock" in ln or "asked by" in ln or "land" in ln
                or "held" in ln or "checks=" in ln or "tuning" in ln):
            ctx.log("    %s | %s" % (tag, ln[:160]))


def _observe(ctx, sid, tag, secs):
    """Set-and-wait: read counters, sleep WITHOUT touching the console, read again."""
    nl0, rp0, raw0 = _counters(sid)
    if nl0 is None:
        ctx.log("  %s: rf pllwd UNREADABLE -- arm VOID" % tag); return None
    ctx.log("  %s: observing %d s with the console IDLE (never-locked=%d repairs=%d)"
            % (tag, secs, nl0, rp0))
    _pllwd_detail(ctx, sid, tag + " before", raw0)
    time.sleep(secs)
    nl1, rp1, raw1 = _counters(sid)
    if nl1 is None:
        ctx.log("  %s: rf pllwd UNREADABLE after the window -- arm VOID" % tag); return None
    ctx.log("  %s: %d s -> never-locked +%d   pll repairs +%d" % (tag, secs, nl1 - nl0, rp1 - rp0))
    _pllwd_detail(ctx, sid, tag + " after ", raw1)
    return nl1 - nl0


LAND = re.compile(r"FH land: cal-free=(\d+)\s+escalated-to-cal=(\d+)\s+still-deaf=(\d+)")
REEDGES = re.compile(r"retune re-edges = (\d+)")


def _land(sid):
    """(cal_free, escalated, still_deaf, re_edges, never_locked) from ONE `rf pllwd`, or None."""
    out = B.mon(sid, "rf pllwd", read_secs=10) or ""
    m, e, nl = LAND.search(out), REEDGES.search(out), NEVER_LOCKED.search(out)
    if not (m and e and nl):
        return None
    return tuple(int(x) for x in m.groups()) + (int(e.group(1)), int(nl.group(1)))


def _land_arm(ctx, sids, tag, secs):
    """Both radios: counters, sleep with the console idle, counters. {sid: delta tuple} (None = VOID)."""
    before = {sid: _land(sid) for sid in sids}
    ctx.log("  %s: observing %d s, console idle" % (tag, secs))
    time.sleep(secs)
    res = {}
    for sid in sids:
        a = _land(sid)
        if before[sid] is None or a is None:
            ctx.log("    %s %s: counters UNREADABLE -- VOID" % (tag, sid)); res[sid] = None; continue
        d = tuple(x - y for x, y in zip(a, before[sid]))
        res[sid] = d
        ctx.log("    %s %s: landings %d  cal-free %d  escalated %d  still-deaf %d | re-edges +%d never-locked +%d"
                % (tag, sid, d[0] + d[1], d[0], d[1], d[2], d[3], d[4]))
    return res


def _run_land(ctx, args):
    secs = int(args.get("secs", "600"))
    sids = [B.TX_ID, B.RX_ID]
    was_on = {}
    arms = []
    try:
        for sid in sids:
            st = " ".join((B.mon(sid, "hop", read_secs=8) or "").split())
            # The preflight's reading (taken before its `hop clear`), not this one: after the clear every radio reads
            # N=0, and restoring "off" from that would persist FH OFF on both radios on every run.
            was_on[sid] = B.FH_PRE_ARMED.get(sid, "N=0" not in st)
            ctx.log("  %s found: %s  (FH %s)" % (sid, st[:70], "ON" if was_on[sid] else "OFF"))
            pcmds = [c.strip() for c in str(args.get("plan", "")).split(";") if c.strip()]
            for c in pcmds:
                r = " ".join((B.mon(sid, c, read_secs=10) or "").split())
                ctx.log("  %s plan: %s -> %s" % (sid, c, r[:80]))
            if not C.plan_local(ctx, sid, pcmds):   # #111: the test plan must be LIVE, not a draft waiting for a push
                return 1
            B.mon(sid, "hop off", read_secs=8); B.mon(sid, "rf freq %d" % HOME_KHZ, read_secs=10)
        arms.append(("FH OFF (control)", _land_arm(ctx, sids, "FH OFF ctl-first", secs // 2)))
        for sid in sids:
            B.mon(sid, "hop on", read_secs=8)
            st = " ".join((B.mon(sid, "hop", read_secs=8) or "").split())
            ctx.log("  %s now: %s" % (sid, st[:70]))
            if "N=0" in st:
                ctx.log("  ⛔ %s: FH did not arm (N=0) -- no hops to measure; aborting." % sid); return 1
        arms.append(("FH ON", _land_arm(ctx, sids, "FH ON", secs)))
        for sid in sids:
            B.mon(sid, "hop off", read_secs=8); B.mon(sid, "rf freq %d" % HOME_KHZ, read_secs=10)
        arms.append(("FH OFF (control LAST)", _land_arm(ctx, sids, "FH OFF ctl-last", secs // 2)))
    finally:
        for sid in sids:
            B.mon(sid, "hop %s" % ("on" if was_on.get(sid) else "off"), read_secs=8)
            B.mon(sid, "rf freq %d" % HOME_KHZ, read_secs=10)
            ctx.log("  restored %s: %s" % (sid, " ".join((B.mon(sid, "hop", read_secs=8) or "").split())[:70]))
    ctx.log("-- HOP LANDING --")
    rc = 0
    for name, res in arms:
        for sid in sids:
            d = res.get(sid)
            if d is None:
                ctx.log("  %-22s %s: VOID" % (name, sid)); rc = 1; continue
            n = d[0] + d[1]
            ctx.log("  %-22s %s: %3d landings, first-latch misses %d (%.1f%%), still-deaf %d, never-locked +%d"
                    % (name, sid, n, d[1], 100.0 * d[1] / max(n, 1), d[2], d[4]))
    return rc


def run(ctx, args):
    if str(args.get("land", "0")) not in ("0", "", "no"):
        return _run_land(ctx, args)
    secs = int(args.get("secs", "900"))
    sid  = B.RX_ID if args.get("who", "rx") == "rx" else B.TX_ID

    ctx.log("hopidle: does idle FH hopping cause the failed retunes?")
    ctx.log("  radio=%s  window=%d s per arm  (baseline while armed: ~1 failure / 370 s => expect ~%.1f)"
            % (sid, secs, secs / 370.0))
    ctx.log("  arm 1 = hop CLEARED (intervention); arm 2 = hop RE-ARMED (control, LAST)")

    cleared = armed = None
    try:
        B.mon(sid, "hop clear", read_secs=8)
        B.mon(sid, "rf freq %d" % HOME_KHZ, read_secs=10)
        st = " ".join((B.mon(sid, "hop", read_secs=8) or "").split())[:70]
        ctx.log("  state now: %s" % st)
        if "N=0" not in st:
            ctx.log("  ⛔ hop did NOT clear -- the intervention never happened. Aborting rather than "
                    "reporting a window that measured nothing.")
            return 1
        cleared = _observe(ctx, sid, "hop CLEARED ", secs)

        B.mon(sid, "hop range %d %d %d" % (HOP_BASE, HOP_STEP, HOP_N), read_secs=10)
        st = " ".join((B.mon(sid, "hop", read_secs=8) or "").split())[:70]
        ctx.log("  state now: %s" % st)
        if "N=%d" % HOP_N not in st:
            ctx.log("  ⛔ hop did NOT re-arm -- no control arm. Result is not usable.")
            return 1
        armed = _observe(ctx, sid, "hop RE-ARMED", secs)
    finally:
        B.mon(sid, "hop range %d %d %d" % (HOP_BASE, HOP_STEP, HOP_N), read_secs=10)
        B.mon(sid, "rf freq %d" % HOME_KHZ, read_secs=10)
        ctx.log("  restored: %s" % " ".join((B.mon(sid, "hop", read_secs=8) or "").split())[:70])

    ctx.log("-- VERDICT --")
    if cleared is None or armed is None:
        ctx.log("  an arm was VOID -- no verdict."); return 1
    if cleared == 0 and armed > 0:
        ctx.log("  CAUSAL: %d failure(s) with hopping ON, ZERO with it off, same radio, same window."
                "  The idle FH cold-hop IS the failing retune." % armed)
    elif cleared > 0 and armed > 0:
        ctx.log("  ⛔ failures in BOTH arms (%d cleared / %d armed) -- hopping is NOT the whole cause; "
                "something retunes (or drops lock) with the hopset cleared too." % (cleared, armed))
    elif cleared == 0 and armed == 0:
        ctx.log("  INCONCLUSIVE: zero in both arms. At ~1/370 s a %d s window expects ~%.1f, so this "
                "is an underpowered null, NOT a refutation. Re-run with a longer secs=." 
                % (secs, secs / 370.0))
    else:
        ctx.log("  ⚠ failures ONLY with hopping cleared (%d vs %d) -- unexpected; do not interpret this "
                "as support for either direction without a repeat." % (cleared, armed))
    return 0

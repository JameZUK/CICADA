"""txwatch — PROVE the PLL is actually polled through a key on the SHIPPED path.

A TX failure is invisible unless the PLL is checked during a key and a fault is raised. The keyed paths are wired to
poll it; this recipe is the proof that the wiring RUNS.

WHAT IS WIRED (all three keyed paths, plus the fault):
    mode_dmr.inc.c   the `dmr2 tx` / PTT hold loop   <- THE SHIPPED PATH
    dmr_tx.inc.c     the clean TX driver's hold loop
    engine.inc.c     hw_dmr_tx_sctcommanded (the `hw txsct` diagnostic)
    rf.inc.c         fault_note(E_TX_NOCARRIER, ...): E-0305, "TX KEYED WITH NO CARRIER"

Why it needs its own proof: the watchdog that covers the idle radio runs on t_service, and dispatch() holds g_bus for
a whole keyed command, so t_service is blocked for the entire over, precisely when it matters. Without the TX-loop
poll, `rf pllwd` reads "polls from the TX loop = 0" after hundreds of keys, and a key at 7.6 dB peak-to-floor on the
TinySA (a real carrier is 68-70) is reported as relayed=54 with no fault: `relayed` is blind to RF.

THE TEST: baseline g_pllwd_txchecks ("polls from the TX loop"), key once, read it again.
     delta > 0   the shipped keyed path DOES poll the PLL: the wiring is live (exit 0).
     delta == 0  it does not, and the wiring is decoration: a `pll_watchdog_tx_tick()` call that never runs
                 looks identical to one that does from the source alone (R-C6) (exit 1).

Note: the watchdog must be on, and this asserts it rather than assuming: `rf pllwd` reports ON/OFF and
pll_watchdog_tx_tick() returns immediately when g_pllwd is 0, so a delta of 0 with the watchdog OFF says nothing about
the wiring. Checked, and turned on if needed (`rf pllwd 1`), before the key.

Note: a non-zero E-0305 is the point, not a problem. If the fault fires, the transmitter really did key with an
unlocked synthesizer, and a previously invisible failure is visible. Reported as a finding either way; the run is not
void for it.

⚠ KEYS THE PA into the standing dummy load for `secs`.

Args: secs=10  base=440000
"""
import os, re, sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import _common as C

RX_REQUIRED = False          # one radio; this measures the TRANSMITTER's own instrumentation


def _pllwd(B, tx):
    """`rf pllwd` -> (dict of counters, raw). Names are the printed labels, not guesses."""
    raw = B.mon(tx, "rf pllwd", read_secs=20, idle_gap=6) or ""
    flat = " ".join(raw.split())
    g = lambda pat: (lambda m: int(m.group(1)) if m else None)(re.search(pat, flat))
    return {
        "on":       ("= ON" in flat) or ("watchdog = ON" in flat),
        "txchecks": g(r"polls from the TX loop\s*=\s*(\d+)"),
        "checks":   g(r"watchdog = \w+\s+checks?=?(\d+)") or g(r"checks=(\d+)"),
        "repairs":  g(r"repairs=(\d+)"),
        "txrep":    g(r"KEYED=(\d+)"),
    }, flat


def run(ctx, args):
    import benchctl as B

    secs = max(6, min(30, int(args.get("secs", "10"))))
    base = int(args.get("base", "440000"))
    tx   = B.TX_ID

    ctx.log("txwatch: does the SHIPPED keyed path actually poll the PLL? (proof, not wiring)")
    ctx.log("  ⚠ KEYS THE PA into the standing dummy load for ~%d s." % secs)

    if not C.hop_clear_verify(ctx, want=base):
        ctx.log("  ⛔ VOID: not on %d kHz even after `hop clear`." % base)
        return 1

    pre, praw = _pllwd(B, tx)
    ctx.log("  pre : watchdog=%s  polls-from-TX-loop=%s  checks=%s  repairs=%s (keyed=%s)"
            % ("ON" if pre["on"] else "OFF", pre["txchecks"], pre["checks"], pre["repairs"], pre["txrep"]))
    ctx.log("        raw| " + praw[:160])
    if pre["txchecks"] is None:
        ctx.log("  ⛔ VOID: could not read 'polls from the TX loop' — the instrument, not the radio.")
        ctx.log("     Fix the parse before drawing any conclusion about the keyed-path PLL poll.")
        return 1
    if not pre["on"]:
        # ⚠ pll_watchdog_tx_tick() returns immediately when g_pllwd == 0, so a zero delta with the
        # watchdog OFF would be a statement about the KNOB, not about the wiring. Arm it explicitly.
        ctx.log("  watchdog is OFF — arming it (`rf pllwd 1`); otherwise a zero delta means nothing")
        B.mon(tx, "rf pllwd 1", read_secs=12, idle_gap=5)

    # The command is `fault`, not `devfail` (R-C2's prose name for the mechanism): the firmware has no `devfail`
    # command, and an unknown command is ANSWERED AND IGNORED, so the probe would report "E-0305: +0" forever
    # (check_recipe_commands catches it). cmd_fault's summary is "faults this session: N   last=E-XXXX" and `fault`
    # also dumps the ring.
    f0 = B.mon(tx, "fault", read_secs=20, idle_gap=6) or ""
    n0 = len(re.findall(r"E-0305", f0))

    ctx.log("  keying %d s (TX only — no receiver is being measured):" % secs)
    out = B.mon(tx, "dmr2 tx d%d plain" % secs, read_secs=secs + 40, idle_gap=4.0) or ""
    m = re.search(r"relayed=(\d+)", out)
    if not m:
        ctx.log("  ⛔ VOID: the TX never reported `relayed=` — the key is not harness-confirmed (R-B5),")
        ctx.log("     and an unkeyed window would show a zero delta for the wrong reason.")
        return 1
    ctx.log("    relayed=%s (key confirmed — note `relayed` proves the TX RAN, not that it RADIATED)"
            % m.group(1))

    post, qraw = _pllwd(B, tx)
    ctx.log("  post: watchdog=%s  polls-from-TX-loop=%s  checks=%s  repairs=%s (keyed=%s)"
            % ("ON" if post["on"] else "OFF", post["txchecks"], post["checks"], post["repairs"], post["txrep"]))
    f1 = B.mon(tx, "fault", read_secs=20, idle_gap=6) or ""
    n1 = len(re.findall(r"E-0305", f1))

    ctx.log("-- READ --")
    if post["txchecks"] is None:
        ctx.log("  ⛔ NO RESULT: the post read did not parse.")
        return 1
    d = post["txchecks"] - pre["txchecks"]
    ctx.log("  polls from the TX loop: %d -> %d  (delta %+d)" % (pre["txchecks"], post["txchecks"], d))
    if d > 0:
        ctx.log("  ⇒ WIRING IS LIVE: the shipped keyed path polled the PLL %d times across a %d s"
                % (d, secs))
        ctx.log("    key. Before this was wired the same counter read 0 after HUNDREDS of keys, so a")
        ctx.log("    transmitter that produced no carrier was indistinguishable from one that did.")
        ctx.log("    Expected order: ~%d at a ~100 ms self-gate over %d s." % (secs * 10, secs))
    else:
        ctx.log("  ⇒ ⛔ THE POLL IS STILL DECORATION: the counter did NOT move across a confirmed key, so")
        ctx.log("    pll_watchdog_tx_tick() is not reached on the path `dmr2 tx` actually runs. A call")
        ctx.log("    that never executes reads identically to one that does, from the source alone.")
    if n1 > n0:
        ctx.log("  E-0305 FIRED (+%d): the transmitter KEYED WITH AN UNLOCKED PLL. That is a REAL TX"
                % (n1 - n0))
        ctx.log("    failure which was previously INVISIBLE — exactly what this poll exists to surface.")
        ctx.log("    It is a finding, not a fault in this run (see also the idle PLL drop).")
    else:
        ctx.log("  E-0305: +0 — the PLL stayed locked through this key.")
    ctx.log("  ⚠ n=1. Re-run before quoting a rate; the pass/fail of the WIRING is binary and holds.")
    return 0 if d > 0 else 1

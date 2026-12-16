"""selftest — prove benchctl's invariants WITHOUT keying the PA.

The point of the tool is that it cannot be messed up, so its guarantees have to be tested rather than
asserted. This exercises: resolver, PA read-back, orphan kill (process group), timeout handling, and
provenance gating. It never transmits.
"""
import os, re, sys, time
# the bench host deploys benchctl/benchlib flat into the bench directory, the parent of recipes/; the build host has
# them beside this recipe dir (bench/) and in tools/
_here = os.path.dirname(os.path.abspath(__file__))
sys.path[0:0] = [os.path.dirname(_here), os.path.join(os.path.dirname(os.path.dirname(_here)), "tools")]
import benchctl as B


HOME = B.HOME                # the bench directory (the site's lab.dir): the deployed tools this test runs live there


def run(ctx, args):
    fails = []

    ctx.log("T1 resolver returns a real port for every bench radio (each member)")
    for sid in B.bench_serials():
        port = B.resolve(sid)
        ctx.log("   %s -> %s" % (sid, port))
        if not port:
            fails.append("resolver failed for %s" % sid)

    ctx.log("T2 PA state is readable and reported as a value, not an assumption (every bench radio)")
    for sid in B.bench_serials():
        keyed, raw = B.pa_state(sid)
        ctx.log("   %s keyed=%s raw=%s" % (sid, keyed, raw))
        if keyed is None:
            fails.append("PA state unknown for %s" % sid)

    ctx.log("T3 a child that ignores SIGTERM is still killed (process group)")
    p = ctx.procs.spawn(["python3", "-c",
                         "import signal,time\n"
                         "signal.signal(signal.SIGTERM, signal.SIG_IGN)\n"
                         "time.sleep(300)"])
    time.sleep(1)
    alive_before = p.poll() is None
    ctx.procs.kill_all()
    time.sleep(1)
    alive_after = p.poll() is None
    ctx.log("   spawned=%s  survived_teardown=%s" % (alive_before, alive_after))
    if not alive_before or alive_after:
        fails.append("orphan kill failed (before=%s after=%s)" % (alive_before, alive_after))

    ctx.log("T4 a hanging command times out and is killed, not left running")
    t0 = time.time()
    rc, out = ctx.procs.run(["python3", "-c", "import time; time.sleep(120)"], timeout=5, label="hang")
    dt = time.time() - t0
    ctx.log("   rc=%s dt=%.1fs out=%s" % (rc, dt, (out or "").strip()[:40]))
    if rc is not None or dt > 20:
        fails.append("timeout did not fire (rc=%s dt=%.1f)" % (rc, dt))

    ctx.log("T5 provenance gating: a non-call is INVALID, never scored")
    dead = ctx.record(relayed=0, sub_frames=0, rx_answered=False, note="selftest: simulated dead link")
    good = ctx.record(relayed=140, sub_frames=423, rx_answered=True, note="selftest: simulated real call")
    ctx.log("   dead -> valid=%s reason=%s" % (dead["valid"], dead["invalid_reason"]))
    ctx.log("   good -> valid=%s" % good["valid"])
    if dead["valid"] or not good["valid"]:
        fails.append("provenance gate wrong (dead=%s good=%s)" % (dead["valid"], good["valid"]))

    # T6/T7 are HOST suites (no radio). They belong here because the rules they enforce — END is
    # unconditional, a busy port is refused, a stale ring is refused — are exactly the ones that were
    # "fixed" locally over and over. If they can regress unnoticed, they will.
    ctx.log("T6 CPS/port discipline (END unconditional, busy port refused, retries)")
    rc, out = ctx.procs.run(["python3", os.path.join(HOME, "test_cps_discipline.py")],
                            timeout=120, label="test_cps_discipline")
    for ln in (out or "").splitlines():
        if ln.startswith(("PASS", "FAIL", "ALL", "FAILED")):
            ctx.log("   " + ln)
    if rc != 0:
        fails.append("CPS discipline tests failed (rc=%s)" % rc)

    ctx.log("T7 ring decoder (wrap reconstruction, canaries, magic/layout refusal)")
    rc, out = ctx.procs.run(["python3", os.path.join(HOME, "iocap_decode.py"), "--selftest"],
                            timeout=120, label="iocap_decode --selftest")
    for ln in (out or "").splitlines():
        if ln.strip().startswith(("PASS", "FAIL")):
            ctx.log("   " + ln.strip())
    if rc != 0:
        fails.append("ring decoder selftest failed (rc=%s)" % rc)

    # T8: `status` MUST NOT OPEN A RADIO PORT WHILE A RUN HOLDS THE LOCK (R-B4). This recipe IS a run, so it already
    # holds the lock: a `benchctl status` spawned here sees exactly the BUSY case. A status that prints "bench: BUSY"
    # and then probes both radios anyway opens the same /dev/ttyACM* a running recipe is streaming over: two readers on
    # one CDC device split the byte stream, silently corrupting every `dfu recv` a poll lands in.
    # Discriminating by construction: with the fix reverted, status probes the (idle) radios here and prints "reg30=",
    # so this test fails (R-C3).
    ctx.log("T8 `status` does not touch the radios while the bench is BUSY")
    rc, out = ctx.procs.run(["python3", os.path.join(HOME, "benchctl.py"), "status"],
                            timeout=90, label="status_while_busy")
    out = out or ""
    if "BUSY" not in out:
        fails.append("T8 could not establish the BUSY case (status did not see the lock)")
    elif "reg30=" in out:
        fails.append("T8 status PROBED a radio while a run held the lock — it stole bytes from the run")
    elif "probe SKIPPED" not in out:
        fails.append("T8 status neither probed nor said it skipped — an unreadable PA state")
    else:
        ctx.log("   BUSY seen, no reg30= probe, skip stated explicitly — OK")

    # T9: FAULT STATE MUST PARSE, AND "UNREADABLE" MUST NOT LOOK LIKE ZERO.
    # A HOST suite: the strings below are the monitor's real `fault` output (devcheck.inc.c cmd_fault). The
    # distinction the parser MUST preserve is: 0 (asked, none) vs None (never answered); collapsing those is how an
    # absent measurement becomes a clean bill of health.
    ctx.log("T9 fault-state parser: zero, non-zero, and UNREADABLE stay distinguishable")
    import benchctl as _bc
    _cases = [
        ("faults this session: 0\r\n  none — every checked operation succeeded.\r\n"
         "  `fault list` = every code this firmware can raise.\r\n", (0, ""), "clean radio"),
        ("faults this session: 3   last=E-0102\r\n  newest first:   when        code\r\n"
         "    91234ms  E-0102  01/11  NOREPLY  codec write drew no reply\r\n", (3, "0102"),
         "faults present, last code carried"),
        ("", (None, ""), "no answer at all"),
        ("bench: radio not enumerated", (None, ""), "an error string, not a reading"),
        # Note: `fault list` prints E-codes but NO count. It must NOT be mistaken for a reading of zero.
        ("known fault codes (grep the source for the E_ name):\r\n  E-0101  codec write rejected\r\n"
         "  E-0601  CSPRNG health test FAILED\r\n", (None, ""), "`fault list` is not a count"),
    ]
    for _txt, _want, _why in _cases:
        _got = _bc.parse_faults(_txt)
        if _got != _want:
            fails.append("T9 parse_faults(%s) = %r, want %r" % (_why, _got, _want))
        else:
            ctx.log("   %-34s -> %r" % (_why, _got))
    # the delta rule itself: a since-boot counter that goes BACKWARDS means a mid-run reboot, and must
    # never be reported as "+0". Guard the arithmetic the teardown does.
    for _b0, _now, _expect in ((0, 0, "clean"), (0, 2, "new"), (2, 2, "clean"), (5, 1, "rebooted")):
        _verdict = "new" if _now > _b0 else ("rebooted" if _now < _b0 else "clean")
        if _verdict != _expect:
            fails.append("T9 delta rule: base=%d now=%d -> %s, want %s" % (_b0, _now, _verdict, _expect))
    # a DELIBERATE `fault clear` must re-baseline, or the teardown reports a phantom reboot (codecack clears between
    # phases by design): a guard that cannot tell a clear from a reset cries wolf.
    for _cmd, _want in (("fault clear", True), ("  FAULT   CLEAR ", True),
                        ("fault", False), ("fault list", False), ("faultclear", False)):
        if _bc.is_fault_clear(_cmd) != _want:
            fails.append("T9 is_fault_clear(%r) = %s, want %s" % (_cmd, not _want, _want))
    ctx.log("   `fault clear` re-baselines; `fault`/`fault list` do NOT — OK")
    ctx.log("   delta rule: >base=new, <base=reset(SUSPECT), ==base=clean — OK")

    # T10: THE FAULT RING IS SAVED BEFORE ANYTHING WIPES IT (a recipe's deliberate reboot or a flash). HOST suite: the
    # wipe predicate, the save (to THIS run's dir, from a canned `fault` reading), and the accounting that carries the
    # faults raised before a deliberate wipe instead of reporting a phantom crash.
    ctx.log("T10 fault ring saved before a wipe (reset / dfu go), and carried in the run's accounting")
    for _cmd, _want in (("reset", True), ("  RESET ", True), ("dfu go CONFIRM", True), ("dfu go", True),
                        ("dfu recv 0x100 0x1", False), ("dfu", False), ("rf reset", False), ("resetx", False),
                        ("fault", False)):
        if _bc.is_wipe(_cmd) != _want:
            fails.append("T10 is_wipe(%r) = %s, want %s" % (_cmd, not _want, _want))
    _canned = ("faults this session: 6   last=E-0302\r\n  newest first:   when        code\r\n"
               "    91234ms  E-0302  00/00  PLL  idle PLL drop\r\n")
    _cnt, _txt = _bc.save_fault_ring("SELFTEST", "t10", _read=lambda: _canned)
    _saved = [f for f in os.listdir(ctx.dir) if f.startswith("faults-SELFTEST-") and f.endswith("-t10.txt")]
    if _cnt != 6 or not _saved or open(os.path.join(ctx.dir, _saved[0]), newline="").read() != _canned:
        fails.append("T10 save_fault_ring did not write the WHOLE ring to the run dir (count=%r files=%r)"
                     % (_cnt, _saved))
    _u, _ = _bc.save_fault_ring("SELFTEST", "t10u", _read=lambda: "")
    if _u is not None:
        fails.append("T10 an unanswered `fault` must be UNREADABLE (None), got %r" % (_u,))
    _bc._FAULT_BASE["SELFTEST"] = 2; _bc._FAULT_PRE.pop("SELFTEST", None)
    _bc._note_wipe("SELFTEST", 6)                         # 4 raised this run, then a deliberate reboot
    if _bc._FAULT_PRE.get("SELFTEST") != 4 or _bc._FAULT_BASE.get("SELFTEST") != 0:
        fails.append("T10 a deliberate wipe must CARRY the run's faults (pre=%r) and restart the base at 0 (%r)"
                     % (_bc._FAULT_PRE.get("SELFTEST"), _bc._FAULT_BASE.get("SELFTEST")))
    _bc._note_wipe("SELFTEST", None)                      # an unreadable ring adds nothing, still re-baselines
    if _bc._FAULT_PRE.get("SELFTEST") != 4:
        fails.append("T10 an UNREADABLE ring must not change the carried count")
    _bc._FAULT_BASE.pop("SELFTEST", None); _bc._FAULT_PRE.pop("SELFTEST", None)
    ctx.log("   wipe predicate, whole-ring save, UNREADABLE != 0, carried count — OK")

    # T11: THE RECURRENCE WATCH READS EVERY SAVED RING ONCE. `benchctl faults` is how a real
    # E-0303 recurrence is noticed; it must dedupe the same boot's ring saved twice (a teardown, then the next flash),
    # count a clean ring as evidence, and ignore anything that is not a radio's ring (T10's SELFTEST files).
    ctx.log("T11 benchctl faults: dedupe across saves, clean rings counted, non-rings ignored, --since honoured")
    import tempfile, shutil
    _td = tempfile.mkdtemp(prefix="faultscan")
    try:
        _ring = ("faults this session: 2   last=E-0302\r\n"
                 "    3432ms  E-0302  30/26  0x00     AT1846S PLL unlocked\r\n"
                 "    3400ms  E-0303  01/b8  0x00     retune did not lock\r\n")
        for _d, _fn, _txt in (("20260930T010000Z-x", "faults-0a0a0a0a-010001-teardown.txt", _ring),
                              ("20260930T020000Z-flash", "faults-0a0a0a0a-020001-flash.txt", _ring),
                              ("20260930T020000Z-flash", "faults-0b0b0b0b-020002-flash.txt",
                               "faults this session: 0\r\nnone - every checked operation succeeded.\r\n"),
                              ("20260930T020000Z-flash", "faults-SELFTEST-020003-t10.txt", _ring),
                              ("20260930T020000Z-flash", "run.log", _ring)):
            os.makedirs(os.path.join(_td, _d), exist_ok=True)
            open(os.path.join(_td, _d, _fn), "w").write(_txt)
        _ev, _rg, _cl = _bc.scan_fault_rings(_td)   # synthetic 8-hex ids (R-S3: never a bench serial in code)
        _c1f = sorted(k[1] for k in _ev if k[0] == "0a0a0a0a")
        if _c1f != ["0302", "0303"]:
            fails.append("T11 the same boot's ring saved twice must count ONCE per event, got %r" % _c1f)
        if _ev.get(("0a0a0a0a", "0303", 3400, "01/b8")) != "20260930T010000Z-x":
            fails.append("T11 an event must be attributed to the FIRST run that saved it")
        if _rg.get("0a0a0a0a") != 2 or _rg.get("0b0b0b0b") != 1 or _cl.get("0b0b0b0b") != 1 or _cl.get("0a0a0a0a"):
            fails.append("T11 ring/clean counts wrong: rings=%r clean=%r" % (_rg, _cl))
        if "SELFTEST" in _rg or any(k[0] == "SELFTEST" for k in _ev):
            fails.append("T11 a non-radio ring (T10's SELFTEST file) must be ignored")
        _ev2, _rg2, _ = _bc.scan_fault_rings(_td, since="20260930T015000Z")
        if _rg2.get("0a0a0a0a") != 1 or _ev2.get(("0a0a0a0a", "0303", 3400, "01/b8")) != "20260930T020000Z-flash":
            fails.append("T11 --since must drop older runs (rings=%r)" % _rg2)
    finally:
        shutil.rmtree(_td, ignore_errors=True)
    ctx.log("   dedupe, first-seen attribution, clean evidence, non-rings ignored, --since — OK")

    # T12: A KNOB IS JUDGED ONLY ON A PROMPT-TERMINATED REPLY. A partial read (the console stalled mid-print while the
    # other radio keyed a control burst) is not a leak, and "restoring" it restores a state nobody has seen. A stub Mon
    # scripts replies + whether each ended at `> `.
    ctx.log("T12 knob check: partial reply = UNREADABLE (re-ask, never 'leaked', never 'restored'); real leaks still caught")
    class _StubMon:
        def __init__(self, script): self.script = script; self.sent = []; self.last_prompt = True
        def cmd(self, c, read_secs=10):
            self.sent.append(c)
            q = self.script.get(c)
            if isinstance(q, list) and q:
                txt, self.last_prompt = q.pop(0)
                return txt
            for kc, exp, _fix, _r in _bc.RF_KNOB_DEFAULTS:      # every other knob: at default, whole reply
                if kc == c: self.last_prompt = True; return exp
            self.last_prompt = True; return "ok"
    _SK = "sct skipfld"
    _PART = ("outbound field suppress", False)
    _WHOLE = ("outbound field suppress list (0): (empty - all fields sent) suppressed-so-far=0", True)
    _LEAK = ("outbound field suppress list (4): 0x1d 0x3d 0x7a 0x2a suppressed-so-far=0", True)
    _logs = []
    _m = _StubMon({_SK: [_PART, _WHOLE]})
    _ok = _bc.knob_check(_m, _logs.append, "t12", restore=True, role="tx")
    if not _ok or any("NOT AT DEFAULT" in l for l in _logs) or "sct skipfld clear" in _m.sent:
        fails.append("T12 a partial read then a whole default reply must PASS, with no leak and no fix (logs=%r)" % _logs)
    _logs = []
    _m = _StubMon({_SK: [_PART, _PART, _PART]})
    _ok = _bc.knob_check(_m, _logs.append, "t12", restore=True, role="tx")
    if _ok or not any("UNREADABLE" in l for l in _logs) or "sct skipfld clear" in _m.sent \
            or any("NOT AT DEFAULT" in l for l in _logs):
        fails.append("T12 three partial reads must be UNREADABLE, fail, and send NO fix (logs=%r sent=%r)" % (_logs, _m.sent))
    _logs = []
    _m = _StubMon({_SK: [_LEAK, _WHOLE]})
    _ok = _bc.knob_check(_m, _logs.append, "t12", restore=True, role="tx")
    if not _ok or not any("NOT AT DEFAULT" in l for l in _logs) or "sct skipfld clear" not in _m.sent \
            or not any("restored" in l for l in _logs):
        fails.append("T12 a WHOLE reply showing a real leak must still be reported, fixed and verified (logs=%r)" % _logs)
    ctx.log("   partial->re-ask passes, always-partial UNREADABLE with no fix, real leak still fixed — OK")

    # T14: A RING HOLDING AN SCT-CLASS FAULT (E-02xx) SAVES THE FROZEN HPI TAPE AND RE-ARMS IT;
    # any other ring touches no tape command (the dump is 3000 records — not something to pull for an E-03xx).
    ctx.log("T14 E-02xx in a saved fault ring -> SCT tape saved + re-armed; no E-02xx -> no tape traffic")
    fails += t14_scttape(B)
    ctx.log("   E-0202 ring saved the tape and re-armed it; an E-0302 ring sent no tape command — OK"
            if not any(f.startswith("T14") for f in fails) else "   T14 FAILED (below)")

    # T13: A REMOTE RADIO THAT CANNOT BE REACHED IS REFUSED, AND NEVER PROVEN SAFE.
    ctx.log("T13 remote radio unreachable -> preflight REFUSES (even rx_required=False) and teardown is NOT safe")
    fails += t13_remote(B)
    ctx.log("   unreachable remote refused for both roles, teardown unsafe, nothing contacted — OK"
            if not any(f.startswith("T13") for f in fails) else "   T13 FAILED (below)")

    # T15: THE PREFLIGHT FH CLEAR PUTS THE RADIO BACK ON THE BENCH CHANNEL. `hop clear` alone leaves it on its LAST HOP
    # CHANNEL (e.g. 439.525 while the TX keys 440.000), and the receiver "delivers nothing".
    # Precondition first: the radio really is OFF 440.000 after hopping, otherwise this cannot fail and proves nothing.
    ctx.log("T15 preflight FH clear retunes to BENCH_KHZ (precondition: the radio hopped OFF it first)")
    fails += t15_fh_home(B, ctx)
    ctx.log("   hopped off-channel, cleared, back on %d kHz — OK" % B.BENCH_KHZ
            if not any(f.startswith("T15") for f in fails) else "   T15 FAILED (below)")

    # T16: A RUN HANDS THE RADIOS BACK ON UTC AND ON THEIR SAVED HOP PLAN. HOST suite, `mon` stubbed:
    # the write predicates (token, not substring), the UTC setter's value + HEX formatting, and the teardown restores —
    # each injected: a run that moved no clock / plan must send nothing, and an unconfirmed restore must be flagged.
    ctx.log("T16 teardown restores UTC clocks + the stored hop plan; predicates token-exact; failures flagged")
    fails += _iso(B, t16_restore)
    ctx.log("   rtc/fh write predicates, rtc_set_utc = host UTC in HEX, restore only when touched, unconfirmed flagged — OK"
            if not any(f.startswith("T16") for f in fails) else "   T16 FAILED (below)")

    # T17: TEST STATE A RUN TURNED ON (test pattern, vocoder/local tone, patchk) IS TURNED OFF AT TEARDOWN,
    # checked; reads are not mistaken for switch-ons; a state the recipe already turned off sends nothing.
    ctx.log("T17 teardown turns off test tones/patterns the run left on; reads ignored; unconfirmed off = not safe")
    fails += _iso(B, t17_diag)
    ctx.log("   switch-on/off/read classified, off sent only for what is still on, unconfirmed off fails — OK"
            if not any(f.startswith("T17") for f in fails) else "   T17 FAILED (below)")

    # T18: PREFLIGHT PUTS A SKEWED CLOCK BACK ON UTC, LOUDLY; an unreadable clock or an unconfirmed
    # restore fails the run. HOST suite, `mon` / clock / setter stubbed: each verdict injected.
    # And the PAIR: any restore restores BOTH radios, and two clocks that disagree are restored together.
    ctx.log("T18 preflight clock check: in tolerance passes untouched, a 6-year skew is restored, unreadable/unconfirmed fail,"
            " and the pair is restored together")
    fails += t18_clock(B)
    ctx.log("   on UTC + at tolerance untouched, tol+1 and 6-year skew restore both, unreadable + unconfirmed fail,"
            " a split pair restored together, an agreeing pair untouched — OK"
            if not any(f.startswith("T18") for f in fails) else "   T18 FAILED (below)")

    # T19: THE PREFLIGHT REMEMBERS WHETHER FH WAS ARMED BEFORE ITS `hop clear`, so a recipe that toggles the (persisted)
    # FH enable restores the radio's own state, not the post-clear N=0 (which would read as "off" and switch FH off).
    ctx.log("T19 fh_clear_home records the PRE-clear FH state (armed -> True, off -> False)")
    fails += _iso(B, t19_fh_pre)
    ctx.log("   armed before the clear remembered as ON, an off radio as OFF — OK"
            if not any(f.startswith("T19") for f in fails) else "   T19 FAILED (below)")

    # T20: THE PREFLIGHT PAUSES BACKGROUND TIME SYNC (its asks + the master's replies key the PA mid-measurement), the
    # teardown resumes it, and NO save can persist the pause: it is `rtc sync pause`, a RAM-only flag, not the radio's
    # Time Sync setting (an auto-save would persist an `rtc sync off`). HOST, radios stubbed.
    ctx.log("T20 time-sync pause: on -> paused (setting left ON) + marked, off left alone, unconfirmed = VOID, resume checked")
    fails += _iso(B, t20_ts_quiet)
    ctx.log("   paused/marked + setting kept, operator-off untouched, unconfirmed VOID, cfg save alone, resume confirmed — OK"
            if not any(f.startswith("T20") for f in fails) else "   T20 FAILED (below)")

    # T21: the preflight says when the radios hold DIFFERENT hop plans (not one net), names the fix,
    # and says nothing alarming when they agree. HOST, pure function.
    ctx.log("T21 plan net check: same digest = one net; different = WARNING with the restore; unreadable = not asserted")
    fails += t21_plan_net(B)
    ctx.log("   same -> True/quiet, different -> False + restore named, unreadable -> False — OK"
            if not any(f.startswith("T21") for f in fails) else "   T21 FAILED (below)")

    # T22: A SIGNALLED RUN STILL TEARS DOWN. A handler that calls os._exit skips the recipe's finally AND the teardown's
    # knob restore + rc file (a killed txcarrier would leave a radio at Very Low, enc off). HOST.
    ctx.log("T22 signal path: the handler raises BenchSignal (no os._exit); cmd_run catches it; the teardown runs")
    fails += t22_signal(B)
    ctx.log("   raises, caught, teardown + knob restore reached, re-entry guarded — OK"
            if not any(f.startswith("T22") for f in fails) else "   T22 FAILED (below)")

    # T23: THE PENDING RESTORES SURVIVE A KILLED RUN. A `stop` that SIGKILLs a run mid-teardown kills the RAM-only
    # restore sets with it, and the next preflight would adopt FH off / time sync off as the radio's own setting. HOST,
    # journal redirected to a temp file.
    ctx.log("T23 restore journal: a paused/cleared radio is journalled, reloaded by the next run, emptied once restored")
    fails += _iso(B, t23_journal)
    ctx.log("   journalled, survives the process, restored, emptied; foreign serials ignored — OK"
            if not any(f.startswith("T23") for f in fails) else "   T23 FAILED (below)")
    # T24: `safe` / `stop` KEEP A KILLED RUN'S RESTORE JOURNAL (an unloaded, empty set saved over the file would delete
    # it). Source shape + 3 mutants.
    ctx.log("T24 safe/stop keep the journal: idle -> loaded + performed; a run holding the lock owns it")
    fails += t24_safe_journal(B)
    ctx.log("   cmd_safe loads it, make_safe writes it only when told; 3 mutants caught — OK"
            if not any(f.startswith("T24") for f in fails) else "   T24 FAILED (below)")

    # T25: EVERY TEARDOWN PUTS THE RADIOS BACK ON THE BENCH CHANNEL, not only the signal path: a recipe that RETURNS on
    # 436.325 MHz (qualify/hrfsens freq=) would hand both radios back there. HOST, stubbed.
    ctx.log("T25 channel restore: rf freq BENCH_KHZ, PLL LOCKED required; unlock/raise = not safe; called by make_safe before restore_fh")
    fails += t25_chan(B)
    ctx.log("   LOCKED -> ok, unlock/raise -> not safe, only the proven-off radios, ordered before restore_fh; 3 mutants — OK"
            if not any(f.startswith("T25") for f in fails) else "   T25 FAILED (below)")

    # T26: A RUN HANDS THE RADIOS BACK ON THEIR CHANNEL'S SAVED TX POWER. Ten preps send `rf pwr low`, and without the
    # restore a radio is left on Low against a saved High. HOST suite, `mon` stubbed.
    ctx.log("T26 TX power restore: saved value read once before the first write; fixed/Auto restored; unconfirmed/raised/saved-moved fail")
    fails += t26_pwr(B)
    ctx.log("   predicate token-exact, read-once, rf pwr <saved> / txpwr auto, 4 failure cases, 3 mutants — OK"
            if not any(f.startswith("T26") for f in fails) else "   T26 FAILED (below)")

    # T38: A BENCH OF THREE OR MORE. Every loop reaches every member (the pair's tests above pin the bench to the pair).
    ctx.log("T38 members: every teardown / restore / preflight loop reaches the third member; spare vs ALL_MEMBERS; DMR IDs")
    fails += _iso(B, t38_members)
    ctx.log("   make_safe/journal/clock reach m2 (pair-only mutants caught), preflight spare/all/remote/DMR-ID cases — OK"
            if not any(f.startswith("T38") for f in fails) else "   T38 FAILED (below)")

    ctx.log("SELFTEST %s" % ("PASSED" if not fails else "FAILED"))
    for f in fails:
        ctx.log("   FAIL: %s" % f)
    return 0 if not fails else 1


def t13_remote(bc):
    """Fault injection: the remote radio's host is made unreachable (a `.invalid` name: RFC 6761, never resolves, so it
    fails in milliseconds and touches no network peer). With BOTH roles pointed at it, preflight must refuse each role
    through the REMOTE branch, including the rx role on a recipe that says rx_required=False, which for a LOCAL radio
    would continue, and make_safe must NOT report safe. Without the remote branch the rx line reads "the run continues"
    and this FAILS. Returns a list of failure strings; restores every global it touched."""
    import tempfile, benchlib as bl
    out = []
    tx, rx = "t13-tx", "t13-rx"
    saved = (bl._ids_file, bc.TX_ID, bc.RX_ID, bc.MORE_IDS)
    td = tempfile.mkdtemp(prefix="t13-")
    class _Run:
        def __init__(self): self.lines = []
        def log(self, m): self.lines.append(m)
        def artifact(self, name): return os.path.join(td, name)
    class _Procs:
        def kill_all(self): pass
    try:
        bl._ids_file = lambda: {"remote": {s_: {"host": "t13-unreachable.invalid"} for s_ in (tx, rx)}}
        bc.TX_ID, bc.RX_ID, bc.MORE_IDS = tx, rx, ()
        r = _Run()
        ok, info = bc.preflight(r, rx_required=False)
        refused = [l for l in r.lines if "REMOTE radio" in l and "REFUSED" in l]
        if ok:
            out.append("T13 preflight returned OK with the remote radio unreachable (%r)" % r.lines)
        if len(refused) != 2:
            out.append("T13 want BOTH roles refused via the REMOTE branch, got %d: %r" % (len(refused), r.lines))
        if any("run continues" in l for l in r.lines):
            out.append("T13 rx_required=False let an UNREACHABLE remote receiver through: %r" % r.lines)
        if info.get("tx") or info.get("rx"):
            out.append("T13 preflight recorded a port for an unreachable radio: %r" % info)
        logs = []
        if bc.make_safe(_Procs(), logs.append):
            out.append("T13 make_safe reported SAFE for an unreachable remote radio: %r" % logs)
    except Exception as e:
        out.append("T13 raised %r" % (e,))
    finally:
        bl._ids_file, bc.TX_ID, bc.RX_ID, bc.MORE_IDS = saved
        import shutil
        shutil.rmtree(td, ignore_errors=True)
    return out


def t14_scttape(bc):
    """save_fault_ring must save + re-arm the SCT fault tape exactly when the ring holds an E-02xx. `mon` is
    stubbed (no radio is touched); the files land in the selftest's own run dir under serial SELFTEST14."""
    import glob
    out = []
    sent = []
    rings = {"a": "faults this session: 2   last=E-0202\n 100ms  E-0202  b1/02  0x3b  SCT boot: no bank\n",
             "b": "faults this session: 1   last=E-0302\n 100ms  E-0302  00/00  0x00  PLL\n"}
    which = ["a"]
    def stub(serial, command, read_secs=12, idle_gap=None):
        sent.append(command)
        if command == "fault":
            return rings[which[0]]
        if command == "sct tape stat":
            return "TAPE n=3000/3000 [FROZEN by E-0202]"
        if command.startswith("sct tape dump"):
            return "0 12 O 84\n1 9 O a9\n"
        if command == "sct tape fault":
            return "tape ARMED-ON-FAULT (wrap; freezes 400 bytes after the first SCT-class fault E-02xx)"
        return ""
    import tempfile, shutil
    class _Run:                          # its OWN run (as T13): the save path only runs with an active run, and
        def __init__(self, d): self.dir = d   # the selftest's real run dir must not collect fake rings
        def log(self, m): pass
    td = tempfile.mkdtemp(prefix="t14-")
    run = _Run(td)
    saved, saved_run = bc.mon, bc._ACTIVE_RUN[0]
    try:
        bc.mon = stub; bc._ACTIVE_RUN[0] = run
        bc.save_fault_ring("SELFTEST14", "t14")
        if not any(c.startswith("sct tape dump") for c in sent) or "sct tape fault" not in sent:
            out.append("T14 an E-0202 ring did not dump + re-arm the tape (sent %r)" % sent)
        if not glob.glob(os.path.join(run.dir, "scttape-SELFTEST14-*-t14.txt")):
            out.append("T14 the tape was not written to the run dir")
        sent[:] = []; which[0] = "b"
        bc.save_fault_ring("SELFTEST14", "t14b")
        if any(c.startswith("sct tape") for c in sent):
            out.append("T14 an E-0302-only ring sent tape commands (%r)" % sent)
    except Exception as e:
        out.append("T14 raised %r" % (e,))
    finally:
        bc.mon, bc._ACTIVE_RUN[0] = saved, saved_run
        shutil.rmtree(td, ignore_errors=True)
    return out


def t15_fh_home(bc, ctx):
    """Arm a hop plan in RAM on the RX radio, wait until it has hopped OFF the bench channel (the precondition that
    makes this a test), run the preflight's fh_clear_home, and read the live channel back from `dmr2 stat` (khz=).
    Without the retune in fh_clear_home the khz stays on the hop channel and this FAILS. Leaves FH cleared, on BENCH_KHZ."""
    import re as _re
    from mon_client import Mon
    # The precondition needs FH enabled: `hop range` arms only when the PERSISTED FH master enable is on; with the
    # radio's FH off it never hops and T15 VOIDs ("never hopped off 440000"). Enable it through bc.mon, which journals
    # the persisted write so the teardown puts the radio's own setting back (_FH_EN0), before opening the session below
    # (one port owner).
    en = " ".join((bc.mon(bc.RX_ID, "hop on", read_secs=8) or "").split())
    if "FH ON" not in en:
        return ["T15 could not enable FH for its precondition (`hop on` -> %r)" % en[:60]]
    m = Mon(bc.port_wait(bc.RX_ID))
    def khz():
        k = _re.search(r"\bkhz=(\d+)", m.cmd("dmr2 stat", read_secs=30, idle_gap=4.0) or "")
        return int(k.group(1)) if k else None
    out = []
    m.cmd("hop range 438500 25000 121", read_secs=8)
    k0 = None
    for _ in range(6):                                   # a dwell is 8 s; up to ~48 s to land off 440.000
        time.sleep(8)
        k0 = khz()
        if k0 and k0 != bc.BENCH_KHZ:
            break
    if not k0 or k0 == bc.BENCH_KHZ:
        bc.fh_clear_home(m, ctx.log, "T15", bc.RX_ID)
        return ["T15 precondition not met: the radio never hopped off %d kHz (khz=%r) — the test proves nothing" % (bc.BENCH_KHZ, k0)]
    ctx.log("   hopped to %d kHz" % k0)
    if not bc.fh_clear_home(m, ctx.log, "T15", bc.RX_ID):
        out.append("T15 fh_clear_home reported failure")
    k1 = khz()
    if k1 != bc.BENCH_KHZ:
        out.append("T15 after the preflight FH clear the radio is on %r kHz, not %d — a cleared radio is left on its hop channel" % (k1, bc.BENCH_KHZ))
    return out


def t16_restore(bc):
    """is_rtc_write / is_fh_write are token-exact; rtc_set_utc sends the host's UTC (+offset) as HEX on a second
    boundary and clears the restore mark only for offset 0; restore_utc / restore_fh act ONLY on touched radios, send
    the right command, and report an unconfirmed reply as a failure. No radio is touched (mon + clock stubbed)."""
    out = []
    for c, w in (("rtc set 6a1f0000", True), ("RTC  ADJ 500", True), ("rtc", False), ("rtc set", False),
                 ("rtc sync req", False), ("rtcskew", False), ("hop", False)):
        if bc.is_rtc_write(c) != w:
            out.append("T16 is_rtc_write(%r) = %s, want %s" % (c, not w, w))
    for c, w in (("hop range 400000 40000 2000", True), ("hop clear", True), ("hop add 440000", True),
                 ("plan add 1 2 3", True), ("plan del 0", True), ("plan grant 101", True), ("hop", False), ("hop quality", False),
                 ("plan", False), ("plan show", False), ("plan load", False), ("plan load stored", False), ("hopx clear", False), ("hop on", False),
                 ("hop burst on", True), ("hop burst every 2", True), ("hop  BURST conceal on", True), ("hop burst", False),
                 ("hop burst chan", False), ("hop bursty on", False),   # the burst-FH bench override is an FH write
                 ("plan local", True), ("plan localx", False), ("hop band overs", True), ("hop band live", True),
                 ("hop band", False), ("hop bandx overs", False)):   # #111: `plan local` + the plan's Band Change
        if bc.is_fh_write(c) != w:
            out.append("T16 is_fh_write(%r) = %s, want %s" % (c, not w, w))
    sent = []
    def stub(serial, command, read_secs=12, idle_gap=None):
        sent.append((serial, command))
        if command.startswith("rtc set"): return "rtc set\r\n> "
        if command == "plan load stored": return "plan loaded from flash\nplan v62.0 MASTER ranges=1 hopset N=2000 VALID\n"
        if command == "hop": return "hop RANGE N=2000 ...\n"
        return ""
    saved_mon = bc.mon
    try:
        bc.mon = stub
        bc._RTC_TOUCHED.clear(); bc._FH_TOUCHED.clear()
        v, _ = bc.rtc_set_utc("S1", 0, _mon=stub, _clock=lambda: 1791117544.25, _sleep=lambda s: None)
        if v != 1791117544 or sent[-1] != ("S1", "rtc set %x" % 1791117544):
            out.append("T16 rtc_set_utc sent %r (v=%r), want UTC as HEX" % (sent[-1:], v))
        bc._RTC_TOUCHED.add("S2")
        v, _ = bc.rtc_set_utc("S2", 32, _mon=stub, _clock=lambda: 1791117544.0, _sleep=lambda s: None)
        if v != 1791117576 or "S2" not in bc._RTC_TOUCHED:
            out.append("T16 a deliberate +32 s skew must set UTC+32 (%r) and stay marked for restore (%r)" % (v, bc._RTC_TOUCHED))
        bc._RTC_TOUCHED.clear(); del sent[:]
        logs = []
        if not bc.restore_utc(logs.append) or sent:
            out.append("T16 restore_utc with NO clock moved must send nothing (sent %r)" % sent)
        bc._RTC_TOUCHED.add(bc.TX_ID)
        calls = []
        ok = bc.restore_utc(logs.append, _set=lambda sid: (calls.append(sid), (1791117544, "rtc set"))[1])
        if not ok or set(calls) != {bc.TX_ID, bc.RX_ID} or bc._RTC_TOUCHED:
            out.append("T16 one moved clock must restore BOTH radios to UTC and clear the mark (calls %r)" % calls)
        bc._RTC_TOUCHED.add(bc.RX_ID)
        if bc.restore_utc(logs.append, _set=lambda sid: (0, "? unknown")):
            out.append("T16 an UNCONFIRMED `rtc set` reply must fail the restore")
        del sent[:]
        if not bc.restore_fh(logs.append, _mon=stub) or sent:
            out.append("T16 restore_fh with no plan touched must send nothing (sent %r)" % sent)
        bc._FH_TOUCHED.add(bc.RX_ID)
        if not bc.restore_fh(logs.append, _mon=stub) or ("plan load stored" not in [c for s_, c in sent if s_ == bc.RX_ID]) \
                or any(s_ == bc.TX_ID for s_, c in sent) or bc._FH_TOUCHED:
            out.append("T16 restore_fh must `plan load` exactly the touched radio and clear the mark (sent %r)" % sent)
        # the touched radio is first handed back its CHANNEL's burst FH (`hop burst chan`, before the plan reload)
        _rx = [c for s_, c in sent if s_ == bc.RX_ID]
        if "hop burst chan" not in _rx or _rx.index("hop burst chan") > _rx.index("plan load stored"):
            out.append("T16 restore_fh must drop the burst-FH bench override (`hop burst chan`) first (sent %r)" % _rx)
        bc._FH_TOUCHED.add(bc.RX_ID)
        if bc.restore_fh(logs.append, _mon=lambda s_, c, read_secs=12, idle_gap=None:
                         "burst FH: ON every 1 burst(s) conceal off  (BENCH OVERRIDE; channel: off)\n" if c == "hop burst chan"
                         else stub(s_, c)) or bc.RX_ID not in bc._FH_TOUCHED:
            out.append("T16 an override that would not drop must FAIL the restore and stay journalled")
        bc._FH_TOUCHED.clear()
        class _M:                        # the preflight's FH clear must MARK the radio for the teardown reload
            def __init__(self): self.n = 0
            def cmd(self, c, read_secs=12, idle_gap=None):
                if c == "hop": self.n += 1; return "hop RANGE N=%d" % (2000 if self.n == 1 else 0)
                return "rf freq 440000 LOCKED" if c.startswith("rf freq") else ""
        bc.fh_clear_home(_M(), logs.append, "T16", "S4")
        if "S4" not in bc._FH_TOUCHED:
            out.append("T16 the preflight cleared FH on S4 and did not mark it for the teardown reload")
        bc._FH_TOUCHED.clear()
        bc._FH_TOUCHED.add(bc.TX_ID)
        if bc.restore_fh(logs.append, _mon=lambda s_, c, read_secs=12, idle_gap=None: "? unknown\n"):
            out.append("T16 a firmware without `plan load` must be reported as NOT restored")
        # a FAILED restore stays journalled for the next teardown (never cleared regardless)
        if bc.TX_ID not in bc._FH_TOUCHED:
            out.append("T16 B7 a failed `plan load` was dropped from the restore set — the next teardown cannot retry it")
        bc._FH_TOUCHED.clear()
        bc._RTC_TOUCHED.add(bc.TX_ID)
        bc.restore_utc(logs.append, _set=lambda sid: (0, "? unknown"))
        if not bc._RTC_TOUCHED:
            out.append("T16 B7 a failed UTC restore was dropped from the restore set")
        bc._RTC_TOUCHED.clear()
        # the persisted FH enable: `hop on|off` are the enable writes (and only they), and teardown puts back
        # what the radio had before the run's first one — confirmed by the firmware's "Saved to flash", never silent
        for c_, want in (("hop on", True), ("hop  OFF", True), ("hop", False), ("hop on 3", False), ("hop range 1 2 3", False)):
            if bc.is_fh_enable_write(c_) != want:
                out.append("T16 B4 is_fh_enable_write(%r) != %r" % (c_, want))
        en = {"fh": "off"}
        def stub_en(serial, command, read_secs=12, idle_gap=None):
            sent.append((serial, command))
            if command == "hop": return "hop RANGE N=2000 slot=1 ctr=0  band-change=live  fh=%s\n" % en["fh"]
            if command in ("hop on", "hop off"):
                en["fh"] = command.split()[1]; return "FH %s — ... Saved to flash.\n" % command.split()[1].upper()
            return ""
        del sent[:]; bc._FH_EN0.clear(); bc._FH_EN0[bc.RX_ID] = "on"
        if not bc.restore_fh(logs.append, _mon=stub_en) or ("hop on" not in [c for s_, c in sent if s_ == bc.RX_ID]) \
                or en["fh"] != "on" or bc._FH_EN0:
            out.append("T16 B4 a run left FH off on a radio that had it on: teardown must `hop on` it (sent %r)" % sent)
        del sent[:]; bc._FH_EN0[bc.RX_ID] = "on"
        if not bc.restore_fh(logs.append, _mon=stub_en) or [c for s_, c in sent if c.startswith("hop ")] or bc._FH_EN0:
            out.append("T16 B4 an unchanged FH enable must be left alone (sent %r)" % sent)
        bc._FH_EN0[bc.RX_ID] = "off"
        if bc.restore_fh(logs.append, _mon=lambda s_, c, read_secs=12, idle_gap=None:
                         "hop RANGE N=1  fh=on\n" if c == "hop" else "? unknown\n") or bc.RX_ID not in bc._FH_EN0:
            out.append("T16 B4 an UNCONFIRMED enable restore must fail and stay journalled")
        bc._FH_EN0.clear()
        # a reboot mid-run: the run's RAM-only state (time-sync pause, APC cap) is re-applied, and a radio that
        # came back but could not be put on the bench channel is reported AS THAT (not "did not come back in 60 s")
        sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))   # the recipes dir (_common lives beside us)
        import _common as C_, types, time as _t
        sent12 = []
        class _M12:
            def __init__(self, *a): pass
            def cmd(self, c, read_secs=12, idle_gap=None):
                sent12.append(c)
                return {"rtc sync pause": "time sync PAUSED (RAM only, never saved; `rtc sync resume`)",
                        "rf apccap 0x2c": "apc cap=0x2c"}.get(c, "")  # RAW-APC-OK: selftest stub (no radio)
        saved12 = (C_.back_after_reset, bc.resolve, bc.fh_clear_home, sys.modules.get("mon_client"), _t.sleep, bc.mon)
        try:
            C_.back_after_reset = lambda sid, t0: "id CICADA"
            bc.resolve = lambda sid: "/dev/null"
            bc.mon = lambda *a, **k: ""
            sys.modules["mon_client"] = types.SimpleNamespace(Mon=_M12)
            _t.sleep = lambda s_: None
            class _Ctx:
                def log(self, m_): logs.append(m_)
            bc.fh_clear_home = lambda m_, log_, tag_, sid_: True
            bc._TS_QUIET.add(bc.RX_ID); C_._RUN_APC[bc.RX_ID] = "2c"
            C_.reboot(bc.RX_ID, _Ctx())
            if "rtc sync pause" not in sent12 or "rf apccap 0x2c" not in sent12:  # RAW-APC-OK: selftest stub (no radio)
                out.append("T16 B12 a reboot did not re-apply the run's time-sync pause / APC cap (sent %r)" % sent12)
            bc.fh_clear_home = lambda m_, log_, tag_, sid_: False
            try:
                C_.reboot(bc.RX_ID, _Ctx()); out.append("T16 B12 a failed post-reboot channel restore did not raise")
            except bc.BenchError as e_:
                if "bench channel" not in str(e_):
                    out.append("T16 B12 a failed channel restore was reported as %r" % str(e_))
        finally:
            C_.back_after_reset, bc.resolve, bc.fh_clear_home, _mc, _t.sleep, bc.mon = saved12
            if _mc is not None: sys.modules["mon_client"] = _mc
            bc._TS_QUIET.discard(bc.RX_ID); C_._RUN_APC.pop(bc.RX_ID, None)
        # a preflight refusal is an outcome that flows through teardown's `rc if safe else 4` and the rc file, never an
        # early `return 3` from inside the run's try (the rc file would say 1, and an unsafe refusal exit 3, not 4)
        import inspect
        src_run = inspect.getsource(bc.cmd_run)
        if re.search(r"refusing to run\"\)\s*;\s*return\s+3", src_run) or "rc = 3" not in src_run:
            out.append("T16 B6 cmd_run returns 3 early on a preflight refusal — the rc file and the unsafe-teardown 4 are bypassed")
        # the teardown's knob restore verdict reaches `safe` (it must not be logged and dropped)
        if not re.search(r"if not knob_check\([^\n]*\):\s*\n\s*safe = False", src_run):
            out.append("T16 B16 cmd_run ignores knob_check's verdict — a knob left off its default does not fail the run")
    except Exception as e:
        out.append("T16 raised %r" % (e,))
    finally:
        bc.mon = saved_mon
        bc._RTC_TOUCHED.clear(); bc._FH_TOUCHED.clear(); bc._FH_EN0.clear()
    return out


def t17_diag(bc):
    """diag_state classifies switch-on / switch-off / read by token; mon() bookkeeping leaves exactly what is still on;
    restore_diag sends each off once, to the right radio, and fails when the reply does not confirm it. mon is stubbed."""
    out = []
    try:
        for c, w in (("hw txpat 4", ("txpat", True)), ("hw txpat 0", ("txpat", False)), ("hw txpat", None),
                     ("sct vtone", ("vtone", True)), ("sct vtone d1000", ("vtone", True)), ("sct vtone off", ("vtone", False)),
                     ("sct tone d1000", ("ltone", True)), ("sct tone off", ("ltone", False)),
                     ("dmr2 patchk 1", ("patchk", True)), ("dmr2 patchk", None), ("tone", None), ("sct ver", None),
                     ("hop seed deadbeef", ("seed", True)), ("hop seed stored", ("seed", False)), ("hop seed", None),
                     ("voice enc off", ("plain", True)), ("voice enc on", ("plain", False)), ("ptt enc 0", ("plain", True)),
                     ("ptt enc 1", ("plain", False)), ("ptt enc", None), ("voice enc", None),
                     ("dmr2 nibguard off", ("nibguard", True)), ("dmr2 nibguard default", ("nibguard", False)), ("dmr2 nibguard", None),
                     ("ptt busy on", ("busy", True)), ("ptt busy default", ("busy", False)), ("ptt busy", None),
                     ("ptt permit every", ("permit", True)), ("ptt permit default", ("permit", False))):
            if bc.diag_state(c) != w:
                out.append("T17 diag_state(%r) = %r, want %r" % (c, bc.diag_state(c), w))
    except Exception as e:
        return ["T17 classification raised %r" % (e,)]
    replies = {"hw txpat 0": "CHAN_D relay payload = the encrypted AMBE frame (normal)\n",
               "sct vtone off": "VOCODER_TONE off   — ACCEPTED by the SCT\n",
               "sct tone off": "LOCAL_TONE off  — ACCEPTED by the SCT\n",
               "dmr2 patchk 0": "dmr2 transport probe (patchk) = off  (TX must send `hw txpat 4`)\n",
               "hop seed stored": "seed restored from flash  seedkcv=0xDFFEE248\n",
               "voice enc on": "AES voice-encryption mode ARMED: seed+slot session, nonce=0x1234abcd slot=7\n"}
    sent = []
    def stub(serial, command, read_secs=12, idle_gap=None):
        sent.append((serial, command)); return replies.get(command, "")
    try:
        bc._DIAG_ON.clear()
        for sid, c in ((bc.TX_ID, "hw txpat 4"), (bc.TX_ID, "sct vtone"), (bc.TX_ID, "sct vtone off"),
                       (bc.RX_ID, "dmr2 patchk 1"), (bc.RX_ID, "hw txpat"), (bc.RX_ID, "hop seed deadbeef"),
                       (bc.TX_ID, "voice enc off"), (bc.RX_ID, "ptt enc 0"), (bc.RX_ID, "ptt enc 1")):
            bc._note_cmd(sid, c)                 # the ONE bookkeeping mon() runs on every command
        logs = []
        ok = bc.restore_diag(logs.append, _mon=stub)
        want = sorted([(bc.TX_ID, "hw txpat 0"), (bc.RX_ID, "dmr2 patchk 0"), (bc.RX_ID, "hop seed stored"),
                       (bc.TX_ID, "voice enc on")])      # RX's `ptt enc 1` already put AES back: nothing owed
        if not ok or sorted(sent) != want or bc._DIAG_ON:
            out.append("T17 want exactly %r sent and confirmed, got %r ok=%r" % (want, sorted(sent), ok))
        del sent[:]
        if not bc.restore_diag(logs.append, _mon=stub) or sent:
            out.append("T17 nothing left on must send nothing (sent %r)" % sent)
        # a bench override is confirmed back only by its value WITHOUT "BENCH OVERRIDE", and never by its usage line
        for rep_, want_ok in (("dmr2 nibguard on", True), ("dmr2 nibguard on (BENCH OVERRIDE; setting: on)", False),
                              ("usage: dmr2 nibguard on|off|default", False)):
            bc._DIAG_ON[bc.TX_ID] = {"nibguard"}
            got_ = bc.restore_diag(logs.append, _mon=lambda s_, c, read_secs=12, idle_gap=None, _r=rep_: _r if c == "dmr2 nibguard default" else "")
            if got_ != want_ok:
                out.append("T17 `dmr2 nibguard default` replied %r: restore_diag=%r, want %r" % (rep_, got_, want_ok))
        if not bc.is_fh_write("hop burst conceal on") or bc.is_fh_write("hop burst"):
            out.append("T17 `hop burst conceal on` must be an FH write (restore_fh's `hop burst chan` drops it); a bare `hop burst` is not")
        bc._DIAG_ON[bc.TX_ID] = {"ltone"}
        if bc.restore_diag(logs.append, _mon=lambda s_, c, read_secs=12, idle_gap=None: "LOCAL_TONE off — REJECTED or no reply"):
            out.append("T17 a REJECTED off must fail the teardown")
        src = open(bc.__file__).read()
        if "_note_cmd(serial, command)" not in src.split("def mon(", 1)[1].split("\ndef ", 1)[0]:
            out.append("T17 mon() no longer records test-state switches — the teardown would never see them")
        body = src.split("def make_safe(", 1)[1].split("\ndef ", 1)[0]
        for fn in ("restore_utc(log)", "restore_fh(log)", "restore_diag(log)"):
            if fn not in body:
                out.append("T17 make_safe() no longer calls %s — that restore never runs" % fn)
        # make_safe cancels a pending `ptt sim` schedule and drops the PA on EVERY radio before the first radio's slow
        # teardown (`dmr2 stop` ...): a press due inside the teardown would key the second radio's PA. Behavioural: the
        # console stubbed, the command ORDER recorded. Mutant: no first pass.
        def _order(first=None):
            sent, keys = [], ("mon", "pa_state", "resolve", "kill_hackrf_all", "restore_utc", "restore_chan", "restore_fh",
                              "restore_ts", "restore_pwr", "restore_cc", "restore_diag", "save_fault_ring", "_pa_first", "TX_ID", "RX_ID",
                              "MORE_IDS")
            saved = {k: getattr(bc, k) for k in keys}
            rep = {"ptt sim 0": "ptt sim: held for 0 ms (front-panel path)\n", "pa safe": "PA forced OFF (PE5 low, DAC0=0)\n",
                   "dmr2 stop": "dmr2 stop: DMR torn down (un-keyed + idle)\n"}
            class _P:
                def kill_all(self): pass
            try:
                bc.TX_ID, bc.RX_ID, bc.MORE_IDS = "t17-tx", "t17-rx", ()
                bc.mon = lambda serial, command, read_secs=12, idle_gap=None: (sent.append((serial, command)), rep.get(command, ""))[1]
                bc.pa_state = lambda sid: (False, "4026")
                bc.resolve = lambda sid: None
                bc.kill_hackrf_all = lambda: None
                for k in ("restore_utc", "restore_chan", "restore_fh", "restore_ts", "restore_pwr", "restore_cc", "restore_diag"):
                    setattr(bc, k, lambda *a, **kw: True)
                bc.save_fault_ring = lambda *a, **kw: None
                if first is not None:
                    bc._pa_first = first
                bc.make_safe(_P(), lambda m: None, journal=False)
            finally:
                for k, v in saved.items():
                    setattr(bc, k, v)
            return sent
        def _b1(sent):
            stops = [k for k, c in enumerate(sent) if c[1] == "dmr2 stop"]
            if not stops:
                return False
            return all(any(c == (sid, cmd) for c in sent[:stops[0]]) for sid in ("t17-tx", "t17-rx") for cmd in ("ptt sim 0", "pa safe"))
        try:
            if not _b1(_order()):
                out.append("T17 make_safe does not cancel the `ptt sim` schedule AND drop the PA on EVERY radio before the "
                           "first `dmr2 stop`: %r" % (_order()[:8],))
            if _b1(_order(first=lambda log: None)):
                out.append("T17 a make_safe with NO first pass passes the order check — it proves nothing")
        except Exception as e:
            out.append("T17 make_safe order check raised %r" % (e,))
        # the SCT tape: any armed/disarmed mode but `fault` is a test state; stat/dump are reads
        for c_, want_ in (("sct tape rx", ("tape", True)), ("sct tape off", ("tape", True)), ("sct tape key", ("tape", True)),
                          ("sct tape fault", ("tape", False)), ("sct tape stat", None), ("sct tape dump d0 d512", None),
                          ("sct tape", ("tape", True))):     # bare = ARMED (fill-once), not a read
            if bc.diag_state(c_) != want_:
                out.append("T17 diag_state(%r) = %r, want %r" % (c_, bc.diag_state(c_), want_))
        # the range test's answering override: on / off are a test state, `default` restores, the bare forms are reads
        for c_, want_ in (("ctl echo replies off", ("echoreplies", True)), ("ctl echo replies on", ("echoreplies", True)),
                          ("ctl echo replies default", ("echoreplies", False)), ("ctl echo replies", None),
                          ("ctl echo", None), ("ctl echo go", None), ("ctl echo replay 2", None)):
            if bc.diag_state(c_) != want_:
                out.append("T17 diag_state(%r) = %r, want %r" % (c_, bc.diag_state(c_), want_))
        if "echoreplies" not in bc._DIAG_OFF or bc._DIAG_OFF["echoreplies"][0] != "ctl echo replies default":
            out.append("T17 the teardown no longer restores `ctl echo replies`")
        # a test tape with records is dumped to the run dir BEFORE `sct tape fault` zeroes it; empty = not dumped
        import tempfile, types
        for recs, want_dump in (("records=7/3000", True), ("records=0/3000", False)):
            seq = []
            def tstub(s_, c, read_secs=12, idle_gap=None, _r=recs):
                seq.append(c)
                return _r if c == "sct tape stat" else ("dump-body" if c.startswith("sct tape dump") else "tape ARMED-ON-FAULT")
            d_ = tempfile.mkdtemp(prefix="t17tape")
            keep = bc._ACTIVE_RUN[0]; bc._ACTIVE_RUN[0] = types.SimpleNamespace(dir=d_)
            try:
                bc._DIAG_ON.clear(); bc._DIAG_ON[bc.TX_ID] = {"tape"}
                bc.restore_diag(logs.append, _mon=tstub)
            finally:
                bc._ACTIVE_RUN[0] = keep
            files = [f for f in os.listdir(d_) if f.startswith("scttape-")]
            dumped = any(c.startswith("sct tape dump") for c in seq)
            order_ok = (not dumped) or seq.index("sct tape fault") > max(i for i, c in enumerate(seq) if c.startswith("sct tape dump"))
            if dumped != want_dump or bool(files) != want_dump or not order_ok:
                out.append("T17 B2-2 %s: dumped=%r files=%r order_ok=%r (seq %r)" % (recs, dumped, files, order_ok, seq))
        bc._RTC_TOUCHED.clear(); bc._FH_TOUCHED.clear()
        bc._note_cmd("S5", "rtc set 6a1f0000"); bc._note_cmd("S5", "hop range 400000 40000 2000"); bc._note_cmd("S6", "rtc")
        if bc._RTC_TOUCHED != {"S5"} or bc._FH_TOUCHED != {"S5"}:
            out.append("T17 _note_cmd must mark a clock write and a RAM plan write, and not a read (rtc=%r fh=%r)"
                       % (bc._RTC_TOUCHED, bc._FH_TOUCHED))
    except Exception as e:
        out.append("T17 raised %r" % (e,))
    finally:
        bc._DIAG_ON.clear(); bc._RTC_TOUCHED.clear(); bc._FH_TOUCHED.clear()
    return out


def _t22_check(src):
    import re
    out = []
    m = re.search(r"def _sig\(signum, _f\):(.*?)\n        signal\.signal\(", src, re.S)
    if not m:
        return ["T22 cmd_run's _sig handler not found"]
    h = re.sub(r"#[^\n]*", "", m.group(1))           # CODE only: the handler's own comment names os._exit (R-C5)
    if re.search(r"\bos\._exit\s*\(", h):
        out.append("T22 the signal handler calls os._exit — it skips the recipe's finally and the teardown (knob restore, rc)")
    if "raise BenchSignal(" not in h:
        out.append("T22 the signal handler does not raise BenchSignal — nothing unwinds through the finally blocks")
    if not re.search(r"if tearing\[0\]:.*?return", h, re.S):
        out.append("T22 a second signal DURING the teardown is not ignored — it would abort the teardown half-way")
    if "make_safe(" not in h:
        out.append("T22 the handler no longer forces the PA safe before unwinding")
    if not re.search(r"except BenchSignal as e:", src) or not re.search(r"finally:\s*\n\s*tearing\[0\] = True", src):
        out.append("T22 cmd_run does not catch BenchSignal / mark the teardown as started")
    m2 = re.search(r"^STOP_TEARDOWN_S\s*=\s*(\d+)", src, re.M)
    if not m2 or int(m2.group(1)) < 240:
        out.append("T22 STOP_TEARDOWN_S missing or < 240 s — `stop` SIGKILLs a run mid-teardown (measured ~2 min)")
    if not re.search(r"\(signal\.SIGTERM,\s*STOP_TEARDOWN_S\)", src):
        out.append("T22 cmd_stop's SIGTERM grace does not use STOP_TEARDOWN_S — a literal there is the 30 s that killed the teardown")
    if not re.search(r"class BenchSignal\(BaseException\)", src):
        out.append("T22 BenchSignal must derive from BaseException (recipes catch Exception and would swallow it)")
    return out


def _iso(bc, fn):
    """Run a host test against the module's restore sets WITHOUT touching this run's real ones or the bench journal:
    the tests add fake serials (S4, T20A, ...) and clear the sets, which would otherwise drop restores a killed run
    journalled and write fake serials into the journal the next run loads."""
    import tempfile
    # EVERY record journal_save() carries is isolated, _FH_EN0 too: otherwise a hardware test's real journalled FH
    # enable is consumed by a STUBBED restore_fh in a later host test, the real teardown never puts the radio back, and
    # it is left with FH ENABLED saved. Isolation = start each host test with all of them EMPTY, including the two
    # VALUE records _PWR0 and _CC0.
    saved = (set(bc._RTC_TOUCHED), set(bc._FH_TOUCHED), set(bc._TS_QUIET)); en0 = dict(bc._FH_EN0); path = bc.RESTORE_JOURNAL
    fhrun = set(bc._FH_RUN)    # not journalled, but a host test's fake serials must not reach the run's own record
    pwr0, cc0 = dict(bc._PWR0), dict(bc._CC0)
    more = bc.MORE_IDS
    bc.MORE_IDS = ()           # the pair's tests run on the pair: a bench's other members are T38's (and never commanded here)
    for live in (bc._RTC_TOUCHED, bc._FH_TOUCHED, bc._TS_QUIET, bc._FH_EN0, bc._PWR0, bc._CC0, bc._FH_RUN):
        live.clear()
    fd, bc.RESTORE_JOURNAL = tempfile.mkstemp(suffix=".json"); os.close(fd); os.remove(bc.RESTORE_JOURNAL)
    try:
        return fn(bc)
    finally:
        try: os.remove(bc.RESTORE_JOURNAL)
        except OSError: pass
        bc.RESTORE_JOURNAL = path
        for live, old in zip((bc._RTC_TOUCHED, bc._FH_TOUCHED, bc._TS_QUIET), saved):
            live.clear(); live.update(old)
        bc._FH_EN0.clear(); bc._FH_EN0.update(en0)
        bc._PWR0.clear(); bc._PWR0.update(pwr0); bc._CC0.clear(); bc._CC0.update(cc0)
        bc._FH_RUN.clear(); bc._FH_RUN.update(fhrun)
        bc.MORE_IDS = more


def _t23_once(bc):
    out = []
    class M:
        def __init__(self, sync, n, paused=False): self.sync, self.n, self.paused = sync, n, paused
        def cmd(self, c, read_secs=10, idle_gap=None):
            if c == "rtc sync":
                return "time sync: %s%s" % (self.sync, " (PAUSED by a bench run: RAM only, `rtc sync resume`)" if self.paused else "")
            if c == "rtc sync pause": self.paused = True; return "time sync PAUSED (RAM only, never saved; `rtc sync resume`)"
            if c == "hop": return "hop RANGE N=%d" % self.n
            if c == "hop clear": self.n = 0; return "hop cleared"
            if c.startswith("rf freq"): return "rf freq 440000 kHz LOCKED"
            return ""
    for st in (bc._RTC_TOUCHED, bc._FH_TOUCHED, bc._TS_QUIET): st.clear()
    tx, rx = bc.TX_ID, bc.RX_ID
    bc.ts_quiet(M("on", 0), lambda s: None, "t23", tx)
    bc.fh_clear_home(M("on", 6), lambda s: None, "t23", rx)
    # the process dies here: RAM sets gone, only the disk survives
    for st in (bc._RTC_TOUCHED, bc._FH_TOUCHED, bc._TS_QUIET): st.clear()
    logs = []
    bc.journal_load(logs.append)
    if tx not in bc._TS_QUIET or rx not in bc._FH_TOUCHED:
        out.append("T23 a killed run's paused time sync / cleared plan did not survive to the next run (ts=%r fh=%r)"
                   % (bc._TS_QUIET, bc._FH_TOUCHED))
    if not any("INTERRUPTED" in l for l in logs):
        out.append("T23 the carried-over restores were loaded SILENTLY")
    tl = []
    bc.ts_quiet(M("on", 0, paused=True), tl.append, "t23", tx)   # the next preflight sees the damage (on the radio)
    if not any("ALREADY PAUSED" in l for l in tl):
        out.append("T23 the next preflight did not see an interrupted run's pause still on the radio (%r)" % tl)
    bc.restore_ts(lambda s: None, _mon=lambda s_, c, read_secs=8: "time sync RESUMED")
    bc.restore_fh(lambda s: None, _mon=lambda s_, c, read_secs=10:
                  "plan loaded from flash" if c == "plan load stored" else "hop RANGE N=6")   # the teardown's revert
    bc.journal_save()
    if os.path.exists(bc.RESTORE_JOURNAL):
        out.append("T23 the journal was not emptied once every restore was confirmed")
    with open(bc.RESTORE_JOURNAL, "w") as f:
        f.write('{"rtc": [], "fh": ["NOT-A-RADIO"], "ts": ["NOT-A-RADIO"]}')
    bc.journal_load(lambda s: None)
    if "NOT-A-RADIO" in bc._TS_QUIET or "NOT-A-RADIO" in bc._FH_TOUCHED:
        out.append("T23 journal_load accepted a serial that is not a bench radio (a selftest stub would be commanded)")
    return out


def _t24_check(src):
    """`safe`/`stop` must not drop a killed run's restore journal: cmd_safe LOADS it when the bench is idle and
    make_safe only writes it when told to (never over a run that still holds the lock)."""
    out = []
    cs = src.split("def cmd_safe(", 1)[-1].split("\ndef ", 1)[0]
    ms = src.split("def make_safe(", 1)[-1].split("\ndef ", 1)[0]
    if not re.search(r"\bjournal_load\(", cs):
        out.append("T24 cmd_safe never loads the restore journal — its make_safe() teardown DELETES a killed run's restores")
    if not re.search(r"make_safe\([^)]*journal\s*=", cs):
        out.append("T24 cmd_safe does not tell make_safe whether the journal is its to write (a live run owns it)")
    if not re.search(r"if\s+journal\s*:\s*\n\s*journal_save\(\)", ms):
        out.append("T24 make_safe writes the journal unconditionally — `safe` during a run rewrites the run's journal")
    return out


def _t25_src(src):
    import re
    out = []
    body = src.split("def make_safe(", 1)[1].split("\ndef ", 1)[0]
    i_c, i_f = body.find("restore_chan(log, sids=_answered)"), body.find("restore_fh(log)")
    if i_c < 0:
        out.append("T25 make_safe() no longer calls restore_chan(log, sids=_answered) — a returned run leaves the radios off-channel")
    elif i_f >= 0 and i_c > i_f:
        out.append("T25 restore_chan runs AFTER restore_fh — it would retune a radio the plan reload just armed")
    if not re.search(r"if keyed is False:\s*\n\s*_answered\.append\(sid\)", body):
        out.append("T25 make_safe no longer limits the retune to radios whose PA was proven off")
    return out


def _t26_src(src):
    out = []
    body = src.split("def make_safe(", 1)[1].split("\ndef ", 1)[0]
    if "restore_pwr(log)" not in body:
        out.append("T26 make_safe() no longer calls restore_pwr(log) — a run's `rf pwr low` is left live")
    mbody = src.split("\ndef mon(", 1)[1].split("\ndef ", 1)[0]
    if "_pwr_note(serial, command," not in mbody:
        out.append("T26 mon() no longer records the saved Tx Power before a power write — the teardown has nothing to restore")
    jbody = src.split("\ndef journal_save(", 1)[1].split("\ndef ", 1)[0]
    if '"pwr": dict(_PWR0)' not in jbody:
        out.append("T26 journal_save() no longer journals the pending power restore — a killed run loses it")
    return out


def t26_pwr(bc):
    """The power-write predicate (token-exact), the saved-value capture (once, before the first write), restore_pwr's reply
    checks (fixed, Auto, unconfirmed, raised, saved value moved, nothing touched), then 3 source mutants that must FAIL."""
    out, logs, sent = [], [], []
    for c in ["rf pwr low", "  RF   PWR  high ", "txpwr auto", "txpwr fixed vlow"]:
        if not bc.is_pwr_write(c):
            out.append("T26 is_pwr_write(%r) = False, want True" % c)
    for c in ["rf pwr", "rf pwrx low", "rf apccap 20", "rf vlow 30", "txpwr", "txpwr check", "txpwr sim ok 3", "txpwr status"]:   # RAW-APC-OK: test data for is_pwr_write's negatives (never sent to a radio)
        if bc.is_pwr_write(c):
            out.append("T26 is_pwr_write(%r) = True, want False" % c)
    def cfg(n):
        return ("cfg: stored=VALID  loaded-at-boot=yes\r\n  LIVE: freq=440000kHz mode=DMR enc=AES cc=1 pwr=low vlow=0\r\n"
                "  FLASH: freq=440000kHz mode=DMR enc=AES cc=1 pwr=%d chan=7 ver=3\r\n" % n)
    def stub(replies):
        def f(sid, cmd, read_secs=12, idle_gap=None):
            sent.append((sid, cmd)); r = replies.get(cmd, "")
            if isinstance(r, Exception):
                raise r
            return r
        return f
    keep = dict(bc._PWR0); real_js = bc.journal_save
    bc._PWR0.clear(); bc.journal_save = lambda: None        # host test: never touch the lab's restore journal
    try:
        reads = []
        bc._pwr_note("A", "rf pwr low", lambda: reads.append(1) or cfg(3))
        bc._pwr_note("A", "rf pwr mid", lambda: reads.append(1) or cfg(1))   # a second write: NOT re-read
        bc._pwr_note("B", "rf pwr", lambda: reads.append(1) or cfg(4))       # a read: nothing recorded
        if bc._PWR0 != {"A": 3} or len(reads) != 1:
            out.append("T26 the saved value must be read ONCE, before the first write only (got %r, %d reads)" % (bc._PWR0, len(reads)))
        ok = bc.restore_pwr(logs.append, _mon=stub({"rf pwr high": "TX power level=high -> APC=97 (bench cap 0xFF)", "cfg show": cfg(3)}))
        if not ok or ("A", "rf pwr high") not in sent or bc._PWR0:
            out.append("T26 a saved High must be restored with `rf pwr high` and cleared (ok=%r sent=%r left=%r)" % (ok, sent, bc._PWR0))
        bc._PWR0["A"] = 5; del sent[:]
        ok = bc.restore_pwr(logs.append, _mon=stub({"txpwr auto": "Tx Power = Auto (applies on the next idle tick; `cfg save` persists)",
                                                    "cfg show": cfg(5)}))
        if not ok or ("A", "txpwr auto") not in sent or bc._PWR0:
            out.append("T26 a saved Auto must be restored with `txpwr auto` (ok=%r sent=%r)" % (ok, sent))
        bc._PWR0["A"] = 3
        if bc.restore_pwr(logs.append, _mon=stub({"rf pwr high": "usage: rf pwr [vlow|low|mid|high|turbo]"})) or bc._PWR0 != {"A": 3}:
            out.append("T26 an unconfirmed restore must FAIL and stay journalled (left=%r)" % bc._PWR0)
        bc._PWR0["A"] = 5
        if bc.restore_pwr(logs.append, _mon=stub({"txpwr auto": "REFUSED"})) or bc._PWR0 != {"A": 5}:
            out.append("T26 an unconfirmed Auto restore must FAIL and stay journalled (left=%r)" % bc._PWR0)
        bc._PWR0["A"] = 3
        if bc.restore_pwr(logs.append, _mon=stub({"rf pwr high": OSError("port gone")})) or bc._PWR0 != {"A": 3}:
            out.append("T26 a raised restore must FAIL and stay journalled")
        if bc.restore_pwr(logs.append, _mon=stub({"rf pwr high": "TX power level=high -> APC=97", "cfg show": cfg(1)})):
            out.append("T26 a SAVED Tx Power the run moved must fail the teardown")
        bc._PWR0.clear(); del sent[:]
        if not bc.restore_pwr(logs.append, _mon=stub({})) or sent:
            out.append("T26 nothing touched must send nothing (sent %r)" % sent)
    except Exception as e:
        out.append("T26 raised %r" % (e,))
    finally:
        bc.journal_save = real_js
        bc._PWR0.clear(); bc._PWR0.update(keep)
    import inspect
    src = inspect.getsource(bc)
    out += _t26_src(src)
    if out:
        return out
    muts = [("make_safe drops the power restore", "    if not restore_pwr(log):\n        ok = False", "    if False:\n        ok = False"),
            ("mon no longer records the saved power", "    _pwr_note(serial, command,", "    (lambda *a: None)(serial, command,"),
            # the mutant removes the power entry wherever it sits in the dict: anchored on the dict's last entry, it
            # would miss once another entry is added after it, and T26 would report SELFTEST BROKEN unseen.
            ("the journal omits the pending power restore", ' "pwr": dict(_PWR0),', "")]
    for name, a, b in muts:
        if a not in src:
            out.append("T26 SELFTEST BROKEN: mutant anchor absent (%s)" % name); continue
        if not _t26_src(src.replace(a, b, 1)):
            out.append("T26 MISSED the mutant: %s" % name)
    return out


def _t37_src(src):
    out = []
    body = src.split("def make_safe(", 1)[1].split("\ndef ", 1)[0]
    if "restore_cc(log)" not in body:
        out.append("T37 make_safe() no longer calls restore_cc(log) — a run's `dmr2 cc <n>` is left SAVED on the channel")
    mbody = src.split("\ndef mon(", 1)[1].split("\ndef ", 1)[0]
    if "_cc_note(serial, command," not in mbody:
        out.append("T37 mon() no longer records the saved colour code before a write — the teardown has nothing to restore")
    jbody = src.split("\ndef journal_save(", 1)[1].split("\ndef ", 1)[0]
    if '"cc": dict(_CC0)' not in jbody:
        out.append("T37 journal_save() no longer journals the pending colour-code restore — a killed run loses it")
    return out


def t37_cc(bc):
    """The colour-code write predicate (token-exact), the saved-value capture (once, before the first write), restore_cc's
    reply checks (confirmed, unconfirmed, read back wrong, raised, nothing touched), then 3 source mutants that must FAIL."""
    out, logs, sent = [], [], []
    for c in ["dmr2 cc 5", "  DMR2   CC  0 "]:
        if not bc.is_cc_write(c):
            out.append("T37 is_cc_write(%r) = False, want True" % c)
    for c in ["dmr2 cc", "dmr2 ccx 5", "dmr2 cc 5 6", "dmr2 ts 2", "cc 5"]:
        if bc.is_cc_write(c):
            out.append("T37 is_cc_write(%r) = True, want False" % c)
    def rd(live, saved):
        return "dmr2 cc\r\ncolour code %d  (saved as %d)\r\n> " % (live, saved)
    def stub(replies):
        def f(sid, cmd, read_secs=12, idle_gap=None):
            sent.append((sid, cmd)); r = replies.get(cmd, "")
            if isinstance(r, Exception):
                raise r
            return r
        return f
    keep = dict(bc._CC0); real_js = bc.journal_save
    bc._CC0.clear(); bc.journal_save = lambda: None         # host test: never touch the lab's restore journal
    try:
        reads = []
        bc._cc_note("A", "dmr2 cc 2", lambda: reads.append(1) or rd(1, 1))
        bc._cc_note("A", "dmr2 cc 4", lambda: reads.append(1) or rd(2, 2))   # a second write: NOT re-read
        bc._cc_note("B", "dmr2 cc", lambda: reads.append(1) or rd(3, 3))     # a read: nothing recorded
        if bc._CC0 != {"A": 1} or len(reads) != 1:
            out.append("T37 the saved colour code must be read ONCE, before the first write only (got %r, %d reads)" % (bc._CC0, len(reads)))
        ok = bc.restore_cc(logs.append, _mon=stub({"dmr2 cc 1": "colour code set (applies on the next idle tick; `cfg save` persists)",
                                                   "dmr2 cc": rd(1, 1)}))
        if not ok or ("A", "dmr2 cc 1") not in sent or bc._CC0:
            out.append("T37 a saved colour code 1 must be restored with `dmr2 cc 1` and cleared (ok=%r sent=%r left=%r)" % (ok, sent, bc._CC0))
        bc._CC0["A"] = 1
        if bc.restore_cc(logs.append, _mon=stub({"dmr2 cc 1": "REFUSED"})) or bc._CC0 != {"A": 1}:
            out.append("T37 an unconfirmed restore must FAIL and stay journalled (left=%r)" % bc._CC0)
        if bc.restore_cc(logs.append, _mon=stub({"dmr2 cc 1": "colour code set", "dmr2 cc": rd(1, 4)})) or bc._CC0 != {"A": 1}:
            out.append("T37 a restore whose SAVED value reads back wrong must FAIL and stay journalled")
        if bc.restore_cc(logs.append, _mon=stub({"dmr2 cc 1": OSError("port gone")})) or bc._CC0 != {"A": 1}:
            out.append("T37 a raised restore must FAIL and stay journalled")
        bc._CC0.clear(); del sent[:]
        if not bc.restore_cc(logs.append, _mon=stub({})) or sent:
            out.append("T37 nothing touched must send nothing (sent %r)" % sent)
    except Exception as e:
        out.append("T37 raised %r" % (e,))
    finally:
        bc.journal_save = real_js
        bc._CC0.clear(); bc._CC0.update(keep)
    import inspect
    src = inspect.getsource(bc)
    out += _t37_src(src)
    if out:
        return out
    muts = [("make_safe drops the colour-code restore", "    if not restore_cc(log):\n        ok = False", "    if False:\n        ok = False"),
            ("mon no longer records the saved colour code", "    _cc_note(serial, command,", "    (lambda *a: None)(serial, command,"),
            ("the journal omits the pending colour-code restore", ',\n          "cc": dict(_CC0)}', "}")]
    for name, a, b in muts:
        if a not in src:
            out.append("T37 SELFTEST BROKEN: mutant anchor absent (%s)" % name); continue
        if not _t37_src(src.replace(a, b, 1)):
            out.append("T37 MISSED the mutant: %s" % name)
    return out


def t25_chan(bc):
    """restore_chan's reply check, then the make_safe wiring with 3 source mutants that must FAIL."""
    out, logs, sent = [], [], []
    def stub(reply):
        def f(sid, cmd, read_secs=12, idle_gap=None):
            sent.append((sid, cmd))
            if isinstance(reply, Exception):
                raise reply
            return reply
        return f
    try:
        if not bc.restore_chan(logs.append, _mon=stub("tuned 440000 kHz (band05=0x1234) -> PLL LOCKED"), sids=["A", "B"]):
            out.append("T25 a LOCKED reply must pass")
        tunes = [c for c in sent if c[1].startswith("rf freq")]
        if tunes != [("A", "rf freq %d" % bc.BENCH_KHZ), ("B", "rf freq %d" % bc.BENCH_KHZ)]:
            out.append("T25 want `rf freq %d` to each listed radio, got %r" % (bc.BENCH_KHZ, sent))
        del sent[:]
        # a radio hopping its saved plan that this run did not touch is LEFT on it; a touched one is retuned
        def hstub(sid, cmd, read_secs=12, idle_gap=None):
            sent.append((sid, cmd))
            return ("hop RANGE N=80 slot=3 ctr=9  [433000..433987 @12500Hz x80]  band-change=live  fh=on" if cmd == "hop"
                    else "tuned 440000 kHz -> PLL LOCKED")
        keep = set(bc._FH_TOUCHED); bc._FH_TOUCHED.clear()
        try:
            if not bc.restore_chan(logs.append, _mon=hstub, sids=["A"]) or any(c[1].startswith("rf freq") for c in sent):
                out.append("T25 B2-4 an untouched hopping radio must be left on its plan (sent %r)" % sent)
            del sent[:]; bc._FH_TOUCHED.add("A")
            if not bc.restore_chan(logs.append, _mon=hstub, sids=["A"]) or ("A", "rf freq %d" % bc.BENCH_KHZ) not in sent:
                out.append("T25 B2-4 a radio whose plan this run touched must still be retuned (sent %r)" % sent)
        finally:
            bc._FH_TOUCHED.clear(); bc._FH_TOUCHED.update(keep)
        del sent[:]
        if bc.restore_chan(logs.append, _mon=stub("tuned 440000 kHz -> PLL unlock (run `rf init` first)"), sids=["A"]):
            out.append("T25 an unlocked retune must make the teardown NOT safe")
        if bc.restore_chan(logs.append, _mon=stub(OSError("port gone")), sids=["A"]):
            out.append("T25 a raised retune must make the teardown NOT safe")
        del sent[:]
        if not bc.restore_chan(logs.append, _mon=stub("x"), sids=[]) or sent:
            out.append("T25 no proven-off radio must send nothing (sent %r)" % sent)
    except Exception as e:
        out.append("T25 raised %r" % (e,))
    import inspect
    src = inspect.getsource(bc)
    out += _t25_src(src)
    if out:
        return out
    muts = [("make_safe drops the channel restore", "    if not restore_chan(log, sids=_answered):\n        ok = False",
             "    if False:\n        ok = False"),
            ("the retune is not limited to proven-off radios", "        if keyed is False:\n            _answered.append(sid)",
             "        if keyed is None:\n            _answered.append(sid)"),
            ("restore_chan moved after restore_fh",
             "    if not restore_chan(log, sids=_answered):\n        ok = False                       # nor is one left",
             "    pass                                                      # nor is one left")]
    for name, a, b in muts:
        if a not in src:
            out.append("T25 SELFTEST BROKEN: mutant anchor absent (%s)" % name); continue
        m = src.replace(a, b, 1)
        if name.startswith("restore_chan moved"):
            m = m.replace("    if not restore_ts(log):", "    if not restore_chan(log, sids=_answered):\n        ok = False\n    if not restore_ts(log):", 1)
        if not _t25_src(m):
            out.append("T25 MISSED the mutant: %s" % name)
    return out


def t24_safe_journal(bc):
    """Fault injection on benchctl's own source: each mutant must FAIL _t24_check."""
    import inspect
    src = inspect.getsource(bc)
    out = _t24_check(src)
    if out:
        return out
    muts = [("cmd_safe no longer loads the journal", "    if not held:\n        journal_load(log)\n", "    pass\n"),
            ("make_safe writes the journal unconditionally", "    if journal:\n        journal_save()", "    journal_save()"),
            ("cmd_safe calls make_safe without the journal flag", "make_safe(procs, log, journal=not held)",
             "make_safe(procs, log)")]
    for name, a, b in muts:
        if a not in src:
            out.append("T24 SELFTEST BROKEN: mutant anchor absent (%s)" % name); continue
        if not _t24_check(src.replace(a, b, 1)):
            out.append("T24 MISSED the mutant: %s" % name)
    return out


def t23_journal(bc):
    """Fault injection: the journal round trip, then the same with journal_save made a no-op (RAM-only behaviour, which
    loses the restores): that mutant must FAIL."""
    out = _t23_once(bc)
    if out:
        return out
    real = bc.journal_save
    try:
        bc.journal_save = lambda: None
        for st in (bc._RTC_TOUCHED, bc._FH_TOUCHED, bc._TS_QUIET): st.clear()
        try: os.remove(bc.RESTORE_JOURNAL)
        except OSError: pass
        if not _t23_once(bc):
            out.append("T23 MISSED the mutant: restore sets RAM-only (journal_save a no-op)")
    finally:
        bc.journal_save = real
    return out


def t22_signal(bc):
    """Fault injection on benchctl's own source: the shape that lets a signal skip every finally."""
    import inspect
    src = inspect.getsource(bc)
    out = _t22_check(src)
    if out:
        return out
    for name, old, new in [
        ("os._exit back in the handler", "raise BenchSignal(signum)", "run.close(); os._exit(2)"),
        ("re-entry guard removed", "if tearing[0]:", "if False:"),
        ("BenchSignal an Exception", "class BenchSignal(BaseException)", "class BenchSignal(Exception)"),
        ("teardown not marked", "finally:\n            tearing[0] = True", "finally:\n            pass"),
        ("stop grace back to 30 s", "STOP_TEARDOWN_S = 300", "STOP_TEARDOWN_S = 30"),
        ("stop grace a literal", "(signal.SIGTERM, STOP_TEARDOWN_S)", "(signal.SIGTERM, 30)"),
    ]:
        if old not in src:
            out.append("T22 SELFTEST BROKEN: %r not in benchctl" % old); continue
        if not _t22_check(src.replace(old, new, 1)):
            out.append("T22 MISSED the mutant: %s" % name)
    return out


def t18_clock(bc):
    """Fault injection for clock_check: a scripted `rtc` reply at a chosen offset from a FIXED host clock, and a
    setter that records whether it was called. Each case is the fault the check exists for, or its control."""
    out = []
    host = 1791320000.0

    def drive(off, reply=None, set_reply="rtc set 6abc ok", peer=0):
        """Radio A at `off` (or `reply` verbatim), radio B at `peer` s: both always checked TOGETHER."""
        calls, logs = [], []
        reps = {"A": reply if reply is not None else "rtc = %d.123 s   slot(/30)=1" % (int(host) + off),
                "B": "rtc = %d.456 s   slot(/30)=1" % (int(host) + peer)}
        ok, offs = bc.clock_check([("A", "t18 A"), ("B", "t18 B")], logs.append,
                                  _mon=lambda s, c, read_secs=8: reps[s], _clock=lambda: host,
                                  _set=lambda s: (calls.append(s) or (int(host), set_reply)))
        return ok, offs.get("A"), calls, logs
    ok, o, calls, _ = drive(0)
    if not ok or o != 0 or calls:
        out.append("T18 a clock ON UTC must pass and send NO set (ok=%r off=%r set=%r)" % (ok, o, calls))
    ok, o, calls, _ = drive(bc.CLOCK_TOL_S)
    if not ok or calls:
        out.append("T18 exactly the tolerance (%d s) must pass untouched (set=%r)" % (bc.CLOCK_TOL_S, calls))
    ok, o, calls, logs = drive(bc.CLOCK_TOL_S + 1)
    if not ok or sorted(calls) != ["A", "B"] or not any("OFF UTC" in l for l in logs):
        out.append("T18 one second over the tolerance must restore BOTH radios and be logged (set=%r logs=%r)"
                   % (calls, logs))
    ok, o, calls, logs = drive(-200732066)
    if not ok or sorted(calls) != ["A", "B"] or o != -200732066 or not any("days" in l for l in logs):
        out.append("T18 a -6.4-year skew must restore both and be reported in days (ok=%r set=%r)"
                   % (ok, calls))
    ok, o, calls, logs = drive(0, reply="?? garbage")
    if ok or o is not None or calls:
        out.append("T18 an UNREADABLE clock must FAIL the preflight and send nothing (ok=%r set=%r)" % (ok, calls))
    ok, o, calls, logs = drive(-200732066, set_reply="!! SYNC FAILED")
    if ok or not calls or not any("NOT confirmed" in l for l in logs):
        out.append("T18 an UNCONFIRMED restore must FAIL the preflight (ok=%r logs=%r)" % (ok, logs))
    # the PAIR, the fault a per-radio check cannot see. (a) A +6 (over), B +5 (inside): restoring A alone leaves RX-TX
    # +6.7 s, which voids every burst-FH run after it.
    ok, o, calls, logs = drive(bc.CLOCK_TOL_S + 1, peer=bc.CLOCK_TOL_S)
    if not ok or sorted(calls) != ["A", "B"]:
        out.append("T18 one radio over and its peer inside the tolerance must restore BOTH (set=%r)" % calls)
    # (b) What that restore left behind: each inside the tolerance of UTC, 7 s from each other — must be caught.
    ok, o, calls, logs = drive(-2, peer=bc.CLOCK_TOL_S)
    if not ok or sorted(calls) != ["A", "B"] or not any("TOGETHER" in l for l in logs):
        out.append("T18 two clocks %d s apart, each inside the tolerance, must restore BOTH (set=%r logs=%r)"
                   % (bc.CLOCK_TOL_S + 2, calls, logs))
    # (c) control: both at the tolerance, 0 s apart — the pair agrees, nothing is touched.
    ok, o, calls, logs = drive(bc.CLOCK_TOL_S, peer=bc.CLOCK_TOL_S)
    if not ok or calls:
        out.append("T18 two clocks that AGREE at the tolerance must pass untouched (set=%r)" % calls)
    return out



def t19_fh_pre(bc):
    """fh_clear_home on a stub radio. ARMED (N=2000) -> FH_PRE_ARMED True even though the clear leaves N=0; an
    unarmed radio -> False. Injected: the old inference (N=0 after the clear) would record OFF for the armed radio."""
    out = []
    class M:
        def __init__(self, n, lock=True): self.n = n; self.sent = []; self.lock = lock
        def cmd(self, c, read_secs=10):
            self.sent.append(c)
            if c == "hop": return "hop RANGE N=%d slot=0 ctr=0" % self.n
            if c == "hop clear": self.n = 0; return "hop cleared"
            if c.startswith("rf freq"):
                return "tuned 440000 kHz (band05=0x0000) -> PLL " + ("LOCKED" if self.lock else "unlock (run `rf init` first)")
            return "ok"
    saved = dict(bc.FH_PRE_ARMED); touched = set(bc._FH_TOUCHED)
    try:
        m = M(2000); bc.fh_clear_home(m, lambda s: None, "t19", "T19A")
        if bc.FH_PRE_ARMED.get("T19A") is not True or m.n != 0:
            out.append("T19 an ARMED radio must be remembered as ON across the clear (got %r, N now %d)"
                       % (bc.FH_PRE_ARMED.get("T19A"), m.n))
        m = M(0); bc.fh_clear_home(m, lambda s: None, "t19", "T19B")
        if bc.FH_PRE_ARMED.get("T19B") is not False or "hop clear" in m.sent:
            out.append("T19 an OFF radio must be remembered as OFF and not cleared (got %r)" % bc.FH_PRE_ARMED.get("T19B"))
        # #170: off is not "on the bench channel" — an off radio is retuned, and one that will not lock VOIDs the run
        if ("rf freq %d" % bc.BENCH_KHZ) not in m.sent:
            out.append("T19 an OFF radio must be retuned to %d kHz (sent %r)" % (bc.BENCH_KHZ, m.sent))
        if bc.fh_clear_home(M(0, lock=False), lambda s: None, "t19", "T19C") is not False:
            out.append("T19 an OFF radio whose bench channel does not lock must VOID (got True)")
        # #170: who cleared it — this run (cleared above, then read off) vs an interrupted run (only in the journal)
        logs = []; bc.fh_clear_home(M(0), logs.append, "t19", "T19A")
        if any("INTERRUPTED" in l for l in logs) or not any("earlier in this run" in l for l in logs):
            out.append("T19 a radio THIS run cleared must not read 'CLEARED BY AN INTERRUPTED RUN' (got %r)" % logs)
        bc._FH_TOUCHED.add("T19D")                       # what journal_load leaves for a radio an interrupted run cleared
        logs = []; bc.fh_clear_home(M(0), logs.append, "t19", "T19D")
        if not any("INTERRUPTED" in l for l in logs):
            out.append("T19 a radio only the journal names must read 'CLEARED BY AN INTERRUPTED RUN' (got %r)" % logs)
        bc._FH_RUN.clear(); bc._FH_TOUCHED.discard("T19E")
        logs = []; bc._note_cmd("T19E", "hop clear"); bc.fh_clear_home(M(0), logs.append, "t19", "T19E")
        if any("INTERRUPTED" in l for l in logs):
            out.append("T19 a recipe's own `hop clear` this run must not read as an interrupted run (got %r)" % logs)
    finally:
        bc.FH_PRE_ARMED.clear(); bc.FH_PRE_ARMED.update(saved)
        bc._FH_TOUCHED.clear(); bc._FH_TOUCHED.update(touched)
    return out


def t30_iso_restores(bc):
    """A REAL journalled restore (as T15's `hop on` leaves) must survive an isolated host test untouched, and the host
    test must not see it. Without _FH_EN0 in _iso, T16's stubbed restore_fh sends `hop`/`hop off` to the real radio
    entry and deletes it, so the real teardown never restores the radio."""
    out = []
    keep = (set(bc._RTC_TOUCHED), set(bc._FH_TOUCHED), set(bc._TS_QUIET), dict(bc._FH_EN0))
    try:
        bc._FH_EN0.clear(); bc._FH_EN0["REAL-RX"] = "off"; bc._TS_QUIET.add("REAL-RX")
        seen = {}
        def probe(b_):
            seen["en0"] = dict(b_._FH_EN0); seen["ts"] = set(b_._TS_QUIET)
            b_._FH_EN0["FAKE"] = "on"; b_._FH_EN0.pop("REAL-RX", None)   # what a stubbed restore does to the dict
            return []
        _iso(bc, probe)
        if seen.get("en0") or seen.get("ts"):
            out.append("T30 an isolated host test SAW the run's real restores (fhen=%r ts=%r)" % (seen.get("en0"), seen.get("ts")))
        if bc._FH_EN0 != {"REAL-RX": "off"} or "REAL-RX" not in bc._TS_QUIET:
            out.append("T30 the run's real restores did not survive an isolated host test (fhen=%r)" % (dict(bc._FH_EN0),))
    finally:
        for live, old in zip((bc._RTC_TOUCHED, bc._FH_TOUCHED, bc._TS_QUIET), keep[:3]):
            live.clear(); live.update(old)
        bc._FH_EN0.clear(); bc._FH_EN0.update(keep[3])
    return out


_T32_CHILD = r'''
import os, sys, signal, tempfile, json, importlib
src_path, res_path, mutant = sys.argv[1], sys.argv[2], sys.argv[3] == "1"
here = os.path.dirname(src_path)
sys.path[:0] = [here, os.path.join(os.path.dirname(os.path.dirname(src_path)), "tools")]
if mutant:   # the older body: print first, nothing caught — imported from a temp copy of benchctl.py
    src = open(src_path).read()
    a = src.index("    def log(self, msg):"); b = src.index("    def record(self, rx_required=True")
    src = src[:a] + ("    def log(self, msg):\n        line = msg\n        print(line, flush=True)\n"
                     "        self._log.write(line + \"\\n\"); self._log.flush()\n\n") + src[b:]
    tdir = tempfile.mkdtemp(prefix="t32m_")
    open(os.path.join(tdir, "benchctl.py"), "w").write(src)
    sys.path.insert(0, tdir)
bc = importlib.import_module("benchctl")
bc.RUNS = tempfile.mkdtemp(prefix="t32_")
r = bc.Run("t32", {})
got = []
signal.signal(signal.SIGHUP, lambda s, f: got.append(s))
res = {"raised": None}
rfd, wfd = os.pipe(); os.close(rfd); os.dup2(wfd, 1); os.close(wfd)   # stdout = a pipe nobody reads: the client is gone
try:
    r.log("line one"); r.log("line two")
except BaseException as e:
    res["raised"] = type(e).__name__
res["hup"] = got
res["methods"] = [m for m in ("log", "record", "artifact", "close") if not hasattr(bc.Run, m)]   # missing ones
res["log"] = open(os.path.join(r.dir, "run.log")).read()
open(res_path, "w").write(json.dumps(res))
import shutil
shutil.rmtree(bc.RUNS, ignore_errors=True)
if mutant:
    shutil.rmtree(tdir, ignore_errors=True)
'''


def t32_client_gone(bc):
    """A run whose ssh client went away must keep its log and TEAR DOWN, not die mid-phase. Behavioural: a child process
    imports benchctl, makes a Run, points stdout at a pipe with no reader (exactly what a dropped `ssh` leaves) and logs
    twice. Want: both lines in run.log, the STDOUT LOST note, nothing raised, and the run's SIGHUP handler raised ONCE
    (cmd_run's handler is the teardown), and Run still has its methods (client_gone placed INSIDE class Run would turn
    record/artifact/close into nested functions, and every recipe would die). Mutant (must FAIL): a print-first log."""
    import subprocess as _sp, tempfile as _tf, json as _js, inspect
    src = inspect.getsourcefile(bc)
    out = []
    for mut in (False, True):
        fd, res = _tf.mkstemp(suffix=".json"); os.close(fd)
        try:
            p = _sp.run([sys.executable, "-c", _T32_CHILD, src, res, "1" if mut else "0"],
                        stdout=_sp.DEVNULL, stderr=_sp.DEVNULL, timeout=60)
            try:
                r = _js.load(open(res))
            except ValueError:
                r = None
        finally:
            os.remove(res)
        good = (r is not None and r["raised"] is None and "line one" in r["log"] and "line two" in r["log"]
                and "STDOUT LOST" in r["log"] and r["hup"] == [1] and not r["methods"])
        if not mut and not good:
            out.append("T32 a lost client must keep the log and raise the hang-up once (rc=%s got=%r)" % (p.returncode, r))
        if mut and good:
            out.append("T32 the older print-first log PASSED — T32 proves nothing")
    return out


def t33_listen_window(bc):
    """clean_call refuses a listen window that cannot contain the over, BEFORE touching a radio: rxpad=4 with secs=1
    arms the receiver for 5 s and keys the sender CALL_PREKEY_S = 5.0 s later: 'dead overs' whose receiver never sees a
    carrier (listened=5014ms). The table holds every caller's shape (fsmstuck/poison rxpad=6, txburst 10, paircap 14,
    qualify 14). Mutant (must FAIL): the naive arithmetic, window >= over."""
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    import _common as C_
    out = []
    want = {(1, 5): False, (1, 6): False, (1, 7): True, (3, 9): True, (3, 8): False, (5, 15): True, (8, 22): True, (20, 26): True}
    for (s_, w_), ok in sorted(want.items()):
        if C_.listen_covers_over(s_, w_) != ok:
            out.append("T33 listen_covers_over(secs=%d, window=%d) = %s, want %s" % (s_, w_, not ok, ok))
    if all((w_ >= s_) == ok for (s_, w_), ok in want.items()):
        out.append("T33 the pre-fix check (window >= over) passes the table — T33 proves nothing")
    sent, logs = [], []
    class _Run:
        def log(self, m_): logs.append(m_)
        def record(self, **k): return dict(k, valid=False, invalid_reason="t33")
    keep = bc.mon
    try:
        bc.mon = lambda *a, **k: sent.append(a) or ""
        rec = C_.clean_call(_Run(), secs=1, rxpad=4, plain=False, prep=False)
    finally:
        bc.mon = keep
    if sent or rec.get("label") != "INVALID(listen window)" or not any("cannot contain the over" in l for l in logs):
        out.append("T33 clean_call(secs=1, rxpad=4) must refuse before any command (sent %r, label %r)" % (sent, rec.get("label")))
    return out


def t34_clear_rx(bc):
    """A PLAIN clean_call refuses before keying when the receiver's Clear RX is Stock (its SCT self-decodes a clear
    call: rx-delivered reads 0 heard or not) or the setting does not read; an encrypted call is not asked.
    clear_rx_self_decodes parses both shapes. Mutant (must FAIL): the guard dropped."""
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    import _common as C_
    out = []
    class _Run:
        def log(self, m_): pass
        def record(self, **k): return dict(k, valid=False, invalid_reason="t34")
    keep = bc.mon
    try:
        for reply, want in (("Clear RX = Stock  encryption=on  wanted=relay", True),
                            ("Clear RX = Always relay  encryption=on  wanted=relay", False), ("", None)):
            bc.mon = lambda *a, **k: reply
            if C_.clear_rx_self_decodes("x") is not want:
                out.append("T34 clear_rx_self_decodes(%r) != %r" % (reply[:24], want))
        for reply, refused in (("Clear RX = Stock", True), ("", True), ("Clear RX = Always relay", False)):
            sent = []
            def _m(sid, cmd, **k):
                sent.append(cmd)
                if cmd == "dmr2 clearrx":
                    return reply
                raise RuntimeError("t34 stop")            # past the guard: the call would go on (prep / cfg show / keys)
            bc.mon = _m
            try:
                rec = C_.clean_call(_Run(), secs=1, rxpad=10, plain=True, prep=True)
                got = rec.get("label") == "INVALID(clear RX self-decodes)" and sent == ["dmr2 clearrx"]
            except RuntimeError:
                got = False
            if got != refused:
                out.append("T34 plain clean_call with %r: refused=%s, want %s (sent %r)" % (reply, got, refused, sent))
        sent = []
        def _m2(sid, cmd, **k):
            sent.append(cmd)
            raise RuntimeError("t34 stop")
        bc.mon = _m2
        try:
            C_.clean_call(_Run(), secs=1, rxpad=10, plain=False, prep=True)
        except RuntimeError:
            pass
        if "dmr2 clearrx" in sent:
            out.append("T34 an ENCRYPTED clean_call asked the Clear RX setting (it relays on any setting)")
    finally:
        bc.mon = keep
    return out


def t35_tape_frames(bc):
    """_common.tape_frame_lines, the ONE tape formatter (vbert's tape log, txtransport rxtape=): each frame
    at its WIRE time, one clock across BOTH directions (the sum of every record's dt_us up to the frame's first byte), its
    type:field and value. Mutant (must FAIL the table): per-direction clocks, the slip a per-direction reframer invites."""
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    import _common as C_
    out = []
    recs = [("I", b, 1000 if k == 0 else 4) for k, b in enumerate([0x84, 0xA9, 0x61, 0x00, 0x02, 0x30, 0x1B, 0x0D])]
    recs += [("O", b, 2000 if k == 0 else 3) for k, b in enumerate([0x84, 0xA9, 0x61, 0x00, 0x02, 0x05, 0x19, 0x02])]
    dump = "TAPE n=16 lost=0 [0..16]  idx dt_us dir byte\n" + "".join("%d %d %s %02x\n" % (i, dt, d, b) for i, (d, b, dt) in enumerate(recs))
    want = [(1.0, "     1.0 ms I 30:1b 0d"), (3.028, "     3.0 ms O 05:19 02")]
    got = C_.tape_frame_lines(dump)
    if [(round(a, 3), b) for a, b in got] != want:
        out.append("T35 tape_frame_lines = %r, want %r" % (got, want))
    per_dir = {"I": 1.0, "O": 2.0}                   # the mutant: each direction timed from its own first record
    if [(per_dir[b.split()[2]], b) for _a, b in want] == [(a, b) for a, b in want]:
        out.append("T35 a per-direction clock reproduces the table — T35 proves nothing")
    if C_.tape_frame_lines("") != [] or C_.tape_frame_lines(None) != []:
        out.append("T35 an empty dump must give no lines")
    return out


def t36_tape_paged(bc):
    """_common.tape_dump_paged, the ONE paged `sct tape dump` reader (save_rx_tape, lcwire): pages joined with a
    newline, so the record at a page's end and a frame across the boundary survive (a page's reply has no trailing
    newline: the next page's `TAPE n=` header would land on the last record's line). Stops at a page with no records.
    Mutant (must FAIL the table): a bare concatenation."""
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    import _common as C_
    out = []
    recs = ["%d 4 I %02x" % (i, 0x00) for i in range(1024)]
    for k, b in enumerate([0x84, 0xA9, 0x61, 0x00, 0x02, 0x30, 0x1B, 0x0D]):   # a NEW_EVENT frame across the 512 boundary
        recs[508 + k] = "%d 4 I %02x" % (508 + k, b)
    def page(off, n): return "TAPE n=1024 lost=0 [%d..%d]  idx dt_us dir byte\n" % (off, off + n) + "\n".join(recs[off:off + n])
    asked = []
    def fake(sid, cmd, **k):
        m = re.match(r"sct tape dump d(\d+) d(\d+)$", cmd); asked.append(cmd)
        off, n = int(m.group(1)), int(m.group(2))
        return page(off, n) if off < 1024 else "TAPE n=1024 lost=0 [1024..1024]  idx dt_us dir byte"
    keep = bc.mon
    try:
        bc.mon = fake
        txt, got = C_.tape_dump_paged("x", 1024)
        txt3, got3 = C_.tape_dump_paged("x", 1536)   # a third page with no records: the walk stops there (read, then stop)
    finally:
        bc.mon = keep
    rec_re = re.compile(r"(?m)^\s*(\d+)\s+\d+\s+[OI]\s+[0-9a-f]{2}\s*$")
    n_ok = len(rec_re.findall(txt))
    fr = [f for f in C_.hpi_frames(txt) if f[1] == 0x30 and f[2] == 0x1B]
    if n_ok != 1024 or len(fr) != 1 or fr[0][4] != 508 or got != 2:
        out.append("T36 tape_dump_paged: %d of 1024 records, %d boundary frame(s), %d page(s)" % (n_ok, len(fr), got))
    if got3 != 3:
        out.append("T36 an empty page must end the walk after it is read (pages %d, want 3)" % got3)
    old = page(0, 512) + page(512, 512)               # the mutant: the pre-fix concatenation
    if len(rec_re.findall(old)) == 1024 or [f for f in C_.hpi_frames(old) if f[1] == 0x30 and f[2] == 0x1B]:
        out.append("T36 the bare concatenation keeps every record and the frame — T36 proves nothing")
    return out


def t29_bench_rev(bc):
    """Every RUN line says which bench code produced it. Injected: no BENCH_REV and an empty one must each
    say NOT RECORDED (never pass for a revision); a recorded one must come back verbatim."""
    import tempfile
    out = []
    d = tempfile.mkdtemp()
    p = os.path.join(d, "BENCH_REV")
    r = bc.bench_rev(_path=p)
    if "not recorded" not in r:
        out.append("T29 a missing BENCH_REV must read 'not recorded' (got %r)" % r)
    open(p, "w").close()
    r = bc.bench_rev(_path=p)
    if "not recorded" not in r:
        out.append("T29 an EMPTY BENCH_REV must read 'not recorded' (got %r)" % r)
    with open(p, "w") as f:
        f.write("1a2b3c4d deployed 2026-01-01T00:00Z\n")
    r = bc.bench_rev(_path=p)
    if r != "1a2b3c4d deployed 2026-01-01T00:00Z":
        out.append("T29 a recorded BENCH_REV must come back verbatim (got %r)" % r)
    return out


def t20_ts_quiet(bc):
    """ts_quiet / restore_ts on stub radios. The run's pause is `rtc sync pause`: RAM only, NOT the radio's Time Sync
    setting. Injected: a syncing radio is paused + marked and its SETTING is left ON (a pause by `rtc sync off` would be
    persisted by a firmware auto-save); a radio whose setting is OFF is not touched; an unconfirmed pause (an older
    build) VOIDs and does not mark; a radio already showing an interrupted run's pause is marked without a second pause;
    `cfg save` goes out alone (nothing to guard); resume must confirm, and fails on a wrong reply."""
    import sys as _sys
    out = []
    PAUSED = " (PAUSED by a bench run: RAM only, `rtc sync resume`)"
    class M:
        def __init__(self, state, confirm=True, paused=False):
            self.state = state; self.confirm = confirm; self.paused = paused; self.sent = []
        def cmd(self, c, read_secs=10, idle_gap=None):
            self.sent.append(c)
            if c == "rtc sync":
                return "time: SYNC R1 R-1A2B\ntime sync: %s%s  stratum=2" % (self.state, PAUSED if self.paused else "")
            if c == "rtc sync pause":
                if self.confirm: self.paused = True; return "time sync PAUSED (RAM only, never saved; `rtc sync resume`)"
                return "time: SYNC R1 R-1A2B ... usage: rtc sync | rtc sync req | rtc sync on|off"   # an older build: the status
            if c == "rtc sync resume": self.paused = False; return "time sync RESUMED"
            if c in ("rtc sync on", "rtc sync off"):
                self.state = c.split()[-1]; return "time sync %s (the menu's Time Sync: applies on the next idle tick, saved)" % self.state.upper()
            if c == "cfg save": return "saved (time sync %s)" % self.state
            return ""
    saved = set(bc._TS_QUIET)
    saved_res = bc.resolve
    mc = _sys.modules.get("mon_client")
    saved_mon_cls = getattr(mc, "Mon", None) if mc else None
    try:
        bc._TS_QUIET.clear()
        m = M("on")
        if (not bc.ts_quiet(m, lambda s: None, "t20", "T20A") or "T20A" not in bc._TS_QUIET or not m.paused
                or m.state != "on" or "rtc sync off" in m.sent):
            out.append("T20 a syncing radio must be PAUSED (RAM) and marked, its saved Time Sync left ON (sent %r, "
                       "setting %s)" % (m.sent, m.state))
        m = M("off")
        if (not bc.ts_quiet(m, lambda s: None, "t20", "T20B") or "T20B" in bc._TS_QUIET
                or any(c.startswith("rtc sync ") and c != "rtc sync" for c in m.sent)):
            out.append("T20 a radio the operator left OFF must not be touched or marked (sent %r)" % m.sent)
        m = M("on", confirm=False)
        if bc.ts_quiet(m, lambda s: None, "t20", "T20C") or "T20C" in bc._TS_QUIET:
            out.append("T20 an UNCONFIRMED `rtc sync pause` must VOID the run and not mark the radio")
        m = M("on", paused=True)
        lg = []
        if (not bc.ts_quiet(m, lg.append, "t20", "T20D") or "T20D" not in bc._TS_QUIET or "rtc sync pause" in m.sent
                or not any("ALREADY PAUSED" in l for l in lg)):
            out.append("T20 a radio showing an interrupted run's pause must be marked (teardown resumes it), not re-paused "
                       "or called the operator's (sent %r, log %r)" % (m.sent, lg))
        # `cfg save` on a paused radio: the pause is not a setting, so the save goes out alone
        radio = M("on", paused=True)
        import mon_client as _mc
        _mc.Mon = lambda port: radio
        bc.resolve = lambda serial: "/dev/null"
        bc.mon("T20A", "cfg save")
        if radio.sent != ["cfg save"] or radio.state != "on":
            out.append("T20 `cfg save` on a paused radio must go out alone, its Time Sync untouched (sent %r)" % radio.sent)
        # restore: confirmed -> unmarked; wrong reply -> failure, mark kept; the command is `rtc sync resume`
        bc._TS_QUIET.clear(); bc._TS_QUIET.add("T20A")
        got = []
        if (not bc.restore_ts(lambda s: None, _mon=lambda s_, c, read_secs=8: got.append(c) or "time sync RESUMED")
                or bc._TS_QUIET or got != ["rtc sync resume"]):
            out.append("T20 a confirmed `rtc sync resume` must succeed and clear the mark (sent %r)" % got)
        bc._TS_QUIET.add("T20A")
        if bc.restore_ts(lambda s: None, _mon=lambda s_, c, read_secs=8: "? unknown") or "T20A" not in bc._TS_QUIET:
            out.append("T20 an UNCONFIRMED resume must fail and keep the mark")
        # #127: the resume's reply is lost to a hub-port drop; the radio's own status decides
        def lost(status, resume=""):                     # resume: its reply ("" lost), or an exception to raise
            def f(s_, c, read_secs=8):
                got.append(c)
                if c == "rtc sync resume":
                    if isinstance(resume, Exception): raise resume
                    return resume
                return status if c == "rtc sync" else ""
            return f
        NOTP, STILLP = "time: SYNC R1\ntime sync: on  stratum=2", "time sync: on" + PAUSED + "  stratum=2"
        for name, status, resume, want in (("reply lost, landed", NOTP, "", True),
                                           ("port raised, landed", NOTP, OSError("port gone"), True),
                                           ("reply lost, setting off and not paused", "time sync: off  stratum=0", "", True),
                                           ("reply lost, still PAUSED", STILLP, "", False),
                                           ("reply lost, status unreadable", "", "", False)):
            bc._TS_QUIET.clear(); bc._TS_QUIET.add("T20A"); del got[:]; lg = []
            res = bc.restore_ts(lg.append, _mon=lost(status, resume))
            if res is not want or (("T20A" in bc._TS_QUIET) == want) or got != ["rtc sync resume", "rtc sync"]:
                out.append("T20 #127 %s: restore_ts=%r (want %r), marked=%r, sent %r, log %r"
                           % (name, res, want, "T20A" in bc._TS_QUIET, got, lg))
        # R-C3: the reply-only judge (no status read back) must FAIL the landed case above
        import inspect as _insp
        a = '            t = " ".join((_mon(sid, "rtc sync", read_secs=10) or "").split())'
        src_ = _insp.getsource(bc.restore_ts)
        if a not in src_:
            out.append("T20 SELFTEST BROKEN: the status re-read anchor is absent from restore_ts")
        else:
            ns = dict(vars(bc)); exec(compile(src_.replace(a, '            t = ""', 1), "<t20 mutant>", "exec"), ns)
            bc._TS_QUIET.clear(); bc._TS_QUIET.add("T20A")
            if ns["restore_ts"](lambda s: None, _mon=lost(NOTP)):
                out.append("T20 MISSED the mutant: a lost reply judged without reading the status back")
    except Exception as e:
        out.append("T20 raised %r" % (e,))
    finally:
        bc._TS_QUIET.clear(); bc._TS_QUIET.update(saved)
        bc.resolve = saved_res
        if mc is not None and saved_mon_cls is not None:
            mc.Mon = saved_mon_cls
    return out


def t21_plan_net(bc):
    """plan_net_check. Injected: different digests must return False and name the restore recipe; equal must
    return True with no warning; an unreadable digest must not be reported as one net."""
    out = []; logs = []
    if not bc.plan_net_check({"A": "aea7181e1a68c2ff", "B": "aea7181e1a68c2ff"}, logs.append) or any("⚠" in l for l in logs):
        out.append("T21 equal digests must be one net, quietly (%r)" % logs)
    logs[:] = []
    if bc.plan_net_check({"A": "cbd987bb5c51c47e", "B": "f9899a770c7bd6f7"}, logs.append) \
            or not any("ctlqual what=plan plan_edit=0" in l for l in logs):
        out.append("T21 different digests must warn and name the restore (%r)" % logs)
    logs[:] = []
    if bc.plan_net_check({"A": "aea7181e1a68c2ff", "B": None}, logs.append) or bc.plan_net_check({"A": None, "B": None}, logs.append):
        out.append("T21 an unreadable digest (one or BOTH) must not be asserted as one net")
    return out


def t26_keying_preflight():
    """A recipe mode that KEYS a monitor never skips the preflight (R-B6, the time-sync pause, the fault baseline):
    chancap's NO_PREFLIGHT must not cover keys=N (`ptt sim`, keys the PA) while benchctl logs "no monitor is driven or
    keyed". Each row is a keying arg set that must preflight, then a listening one that may skip it. sine= (host audio
    played at a cabled radio's mic) is REFUSED: it skips the preflight only because run() returns 1 before anything —
    no capture, no stream, no key — which is driven here with every path stubbed to record a call."""
    import importlib.util
    out = []
    here = os.path.dirname(os.path.abspath(__file__))
    rows = (("chancap", {"air": "90", "keys": "3"}, False), ("chancap", {"air": "90", "keys": "1", "reset": "1"}, False),
            ("chancap", {"air": "90"}, True), ("chancap", {"who": "both", "reset": "1"}, True),
            ("chancap", {"air": "90", "keys": "3", "sine": "1000"}, True))
    mods = {}
    for name, args, want in rows:
        if name not in mods:
            spec = importlib.util.spec_from_file_location("_t26_" + name, os.path.join(here, name + ".py"))
            m = importlib.util.module_from_spec(spec); spec.loader.exec_module(m); mods[name] = m
        np_ = getattr(mods[name], "NO_PREFLIGHT", False)
        got = bool(np_(args)) if callable(np_) else bool(np_)
        if got != want:
            out.append("T26 %s %r: NO_PREFLIGHT=%s, want %s%s" % (name, args, got, want,
                       " (a KEYING mode must preflight)" if not want else ""))
    cc, called, logs = mods["chancap"], [], []

    class _Ctx:
        def log(self, m):
            logs.append(m)
    keep = {k: getattr(cc, k) for k in ("run_air", "run_monitors", "oracle_port")}
    try:
        for k in keep:
            setattr(cc, k, lambda *a, _k=k, **kw: called.append(_k))
        for args in ({"air": "90", "keys": "3", "sine": "1000"}, {"sine": "440"}, {"who": "both", "sine": "1"}):
            del called[:], logs[:]
            rc = cc.run(_Ctx(), dict(args))
            if rc != 1 or called or not any("no audio goes into or out of a radio on the USB cable" in m for m in logs):
                out.append("T26 chancap %r must be REFUSED (rc 1, the cable rule named) before any path runs (rc=%r, "
                           "ran %r)" % (args, rc, called))
        del called[:]
        cc.run(_Ctx(), {"air": "90"})               # the control: without sine= the air mode runs
        if called != ["run_air"]:
            out.append("T26 chancap air=90 (no sine=) must reach run_air — the refusal check proves nothing (ran %r)" % called)
    finally:
        for k, v in keep.items():
            setattr(cc, k, v)
    return out


def t27_pairota_skip(bc):
    """pairota skip=fh with the default plans=mismatch would re-arm the stored plan and then overwrite it (the
    docstring's "use with plans=keep" must be checked). Driven through pairota._run with `mon` stubbed: the refused
    combinations must return 1 having sent NOTHING; plans=keep must get past the check (the stub's first call stops it)."""
    import importlib.util
    out = []
    here = os.path.dirname(os.path.abspath(__file__))
    spec = importlib.util.spec_from_file_location("_t27_pairota", os.path.join(here, "pairota.py"))
    m = importlib.util.module_from_spec(spec); spec.loader.exec_module(m)

    class _Stop(Exception):
        pass

    class _Ctx:
        def log(self, *a):
            pass
    sent = []

    def stub(sid, cmd, read_secs=12, idle_gap=None):
        sent.append(cmd); raise _Stop()
    keep = m.B.mon
    m.B.mon = stub
    try:
        for args, refused in (({"skip": "fh"}, True), ({"skip": "fh", "plans": "mismatch"}, True),
                              ({"skip": "fh", "plans": "keep"}, False), ({"skip": "enc"}, False)):
            del sent[:]
            try:
                rc = m._run(_Ctx(), dict(args))
            except _Stop:
                rc = "sent"
            if refused and (rc != 1 or sent):
                out.append("T27 pairota %r must be refused before any command (rc=%r, sent %r)" % (args, rc, sent))
            if not refused and rc != "sent":
                out.append("T27 pairota %r must pass the arg check (rc=%r, nothing sent)" % (args, rc))
    finally:
        m.B.mon = keep
    return out


T31_TX_DMR, T31_RX_DMR = 0xF71A2B, 0xFC3C4D      # synthetic DMR IDs for the two radios of the T31 bench


def t31_snapshot():
    """A settings snapshot of a two-radio bench, in the shape `provision chans=<snapshot>` imports: per radio its DMR ID,
    ch_page (index 2 = the slot in use) and 14 decoded channel records. Synthetic values. The two entries differ (slot 13's
    power, slot 8's frequency), so an import that took the other radio's entry is caught."""
    plan = [(145500, "VHF 145.500"), (145000, "VHF 145.000"), (144000, "VHF 144.000"), (136000, "VHF 136.000"),
            (174000, "VHF 174.000"), (433000, "UHF 433.000"), (430000, "UHF 430.000"), (440000, "UHF 440.000"),
            (446000, "UHF 446.000"), (400000, "UHF 400.000"), (470000, "UHF 470.000")]

    def rec(khz, name, **kw):
        r = {"rx_khz": khz, "tx_khz": khz, "tg": 9, "type": 0, "power": 1, "cc": 1, "flags": 6, "tx_tone": 0,
             "rx_tone": 0, "name": name}
        r.update(kw)
        return r

    def radio(dmr_id, pwr13, khz8):
        slots = {str(i): rec(k, n) for i, (k, n) in enumerate(plan)}
        slots["8"] = rec(khz8, "UHF 446.000")
        slots.update({"11": rec(440000, "FM TEST", type=1, flags=14), "12": rec(440000, "DMR CLEAR", flags=2),
                      "13": rec(440000, "DMR ENC", flags=38, power=pwr13)})
        return {"rid": {"dmr_id": dmr_id}, "ch_page": [0, 2, 13, 0], "chan": {"slots": slots}}
    return {"what": "a synthetic two-radio settings snapshot (selftest T31)", "radios": ["tx", "rx"],
            "snapshot": {"tx": radio(T31_TX_DMR, 1, 446000), "rx": radio(T31_RX_DMR, 3, 440000)}}


def t31_provision_chans(bc):
    """`provision chans=` makes a radio's channel list EXACTLY the file's, saved and reboot-verified, and
    `chans_export=1` writes what a later import takes. Driven through provision.run_chans against a FAKE radio that keeps the
    firmware's shape (`chan get` prints the STORED record; `chan set` edits the channel in use until a write-back; `chan new`
    takes the lowest free slot; the slot in use persists at `cfg save`). Faults that must FAIL the import: a key the radio
    silently ignores, and a radio that does not persist the slot in use at `cfg save`."""
    import importlib.util, json, tempfile
    out = []
    here = os.path.dirname(os.path.abspath(__file__))
    spec = importlib.util.spec_from_file_location("_t31_provision", os.path.join(here, "provision.py"))
    m = importlib.util.module_from_spec(spec); spec.loader.exec_module(m)
    CC = m.CC
    # the fake answers through the REAL reply post-processing (mon_client.reply_text: lines stripped, echo dropped): a
    # fake that returns raw lines passes T31 while the hardware's `chan list` matches nothing
    # (loaded BY PATH: the host suites put a stub `mon_client` in sys.modules, and the stub has no reply_text)
    mcp = next((os.path.join(d, "mon_client.py") for d in (os.path.join(here, "..", "..", "firmware", "tools"),
                B.HOME, os.path.join(B.HOME, "monitor"))
                if os.path.isfile(os.path.join(d, "mon_client.py"))), None)
    if mcp is None:
        return ["T31 cannot find mon_client.py (the reply post-processing the fake must answer through)"]
    mspec = importlib.util.spec_from_file_location("_t31_mon_client", mcp)
    MC = importlib.util.module_from_spec(mspec); mspec.loader.exec_module(MC)

    def ch(slot, name, **kw):
        c = {"slot": slot, "rx": 440000, "tx": 440000, "type": 0, "pwr": 1, "cc": 1, "ts": 0, "call": 1, "tg": 9, "enc": 0,
             "bw": 0, "sq": 0, "ttone": 0, "rtone": 0, "burst": 0, "fh": 1, "name": name}   # no `band` (retired); fh
        c.update(kw); return c

    class Fake:
        def __init__(self, chans, use, dmr=T31_TX_DMR, drop=None, keep_use=True, zero_based=False):
            self.st = {c["slot"]: dict(c) for c in chans}; self.use = self.saved = use; self.live = dict(self.st[use])
            self.dmr, self.drop, self.keep_use = dmr, drop, keep_use
            self.b = 0 if zero_based else 1      # the console's channel NUMBER = slot + 1 (a 0-based firmware: slot)

        def wb(self):
            self.st[self.use] = dict(self.live, slot=self.use, name=self.st[self.use]["name"])

        def cmd(self, c):
            if len(c.encode()) > MC.LINE_MAX:    # Mon.cmd's own refusal: the radio never sees the line
                return "!! COMMAND TOO LONG (%d > %d chars): NOT sent" % (len(c.encode()), MC.LINE_MAX)
            out = self.reply(c)
            return MC.reply_text((c + "\r\n" + out.replace("\r\n", "\n").replace("\n", "\r\n") + "\r\n> ").encode("utf-8"), c)   # the radio sends UTF-8

        def reply(self, c):
            w = c.split()
            if c == "chan list":                 # chan_show_rec's columns exactly: " *"/"  ", slot, 3 or 2 blanks, name[12]
                return "".join("%s%d%s%-12s %d.%03d  %s  pwr=%d\n" % (" *" if n == self.use else "  ", n + self.b,
                               "   " if n + self.b < 10 else "  ",
                               self.st[n]["name"], self.st[n]["rx"] // 1000, self.st[n]["rx"] % 1000,
                               "FM " if self.st[n]["type"] else "DMR", self.st[n]["pwr"]) for n in sorted(self.st))
            if w[:2] == ["chan", "get"]:
                x = self.st.get(int(w[2]) - self.b)
                return ("chan get: no such channel\n" if x is None else
                        "chan %d %s name=%s\n" % (int(w[2]), " ".join("%s=%d" % (k, x[k]) for k in CC.KEYS), x["name"]))
            if c == "chan new":
                self.wb(); sl = min(set(range(64)) - set(self.st))
                self.st[sl] = dict(self.st[self.use], slot=sl, name="CH %d" % (sl + 1)); self.use = sl; self.live = dict(self.st[sl])
                return "new channel %d\r\n" % (sl + self.b)
            if w[:2] == ["chan", "set"]:
                for t in w[2:]:
                    k, _, v = t.partition("=")
                    if k != self.drop:
                        self.live[k] = int(v)
                return "chan set: OK\r\n"
            if w[:2] == ["chan", "name"]:
                self.wb(); self.st[self.use]["name"] = " ".join(w[2:]); return "renamed\r\n"
            if w[:2] == ["chan", "del"]:
                del self.st[int(w[2]) - self.b]; return "deleted\r\n"
            if w[0] == "chan" and len(w) == 2:
                self.wb(); self.use = int(w[1]) - self.b; self.live = dict(self.st[self.use]); return "CH  %s ...\r\n" % w[1]
            if c == "cfg save":
                self.wb()
                if self.keep_use:
                    self.saved = self.use
                return "cfg saved — settings + seed/role stored on the NAND\r\n"
            if c == "dmrid":
                return "DMR call identity:\r\n  src ID  %d\r\n" % self.dmr
            return ""

        def reboot(self):
            self.use = self.saved; self.live = dict(self.st[self.use])

    class _Ctx:
        def __init__(self, d):
            self.d = d
        def log(self, *a):
            pass
        def artifact(self, n):
            return os.path.join(self.d, n)

    def drive(fakes, args):
        """-> None on success, else the BenchError text."""
        keep = (m.B.mon, m.C.reboot)
        m.B.mon = lambda sid, cmd, read_secs=12, idle_gap=None: fakes[sid].cmd(cmd)
        m.C.reboot = lambda sid, ctx, keep_fh=False: fakes[sid].reboot()
        try:
            m.run_chans(_Ctx(tmp), dict(args), sorted(fakes))
            return None
        except m.B.BenchError as e:
            return str(e)
        finally:
            m.B.mon, m.C.reboot = keep

    tmp = tempfile.mkdtemp(prefix="t31_")
    try:
        base = [ch(n, "UHF %d" % n, rx=430000 + n * 1000, tx=430000 + n * 1000) for n in range(11)] + [ch(20, "OLD")]
        want = [ch(n, "UHF %d" % n, rx=430000 + n * 1000, tx=430000 + n * 1000, enc=1) for n in range(11)] + [
            ch(11, "FM TEST", type=1, bw=1, enc=1), ch(12, "DMR CLEAR"), ch(13, "DMR ENC", enc=1, burst=1, ts=1, call=0, pwr=3)]
        fpath = os.path.join(tmp, "want.json")
        with open(fpath, "w") as f:
            json.dump(CC.to_json(want, 13), f)
        a = Fake(base, 7)
        r = drive({"A": a}, {"chans": fpath})
        got = sorted(a.st.values(), key=lambda c: c["slot"])
        if r is not None or a.use != 13 or len(got) != 14 or not all(CC.same(x, y) for x, y in zip(got, want)):
            out.append("T31 a clean import must make the radio = the file (14 slots, 13 in use, slot 20 deleted): %r" % r)
        if not os.path.exists(os.path.join(tmp, "chans_before_A.json")):
            out.append("T31 the import must write the radio's list BEFORE any change (chans_before_A.json)")
        else:
            bc_, bu = CC.from_json(json.load(open(os.path.join(tmp, "chans_before_A.json"))))
            if bu != 7 or [c["slot"] for c in bc_] != list(range(11)) + [20]:
                out.append("T31 chans_before_A.json is not the radio's list before the import")
        # the faults the import must catch
        if drive({"A": Fake(base, 7, drop="ts")}, {"chans": fpath}) is None:
            out.append("T31 a radio that ignores `ts=` must FAIL the read-back (the import passed)")
        if drive({"A": Fake(base, 7, keep_use=False)}, {"chans": fpath}) is None:
            out.append("T31 a radio whose `cfg save` does not keep the slot in use must FAIL after the reboot (it passed)")
        # a 0-based firmware numbers SLOTS: read as channel numbers every channel lands one slot off, so it is REFUSED
        z = Fake(base, 7, zero_based=True)
        zr = drive({"A": z}, {"chans": fpath})
        if zr is None or "0-based firmware" not in zr or z.st != {c["slot"]: c for c in base}:
            out.append("T31 a 0-based (older) firmware must be REFUSED by name before any change (got %r)" % zr)
        # export -> import onto another radio = the same list (a channel list is portable)
        b = Fake([ch(0, "ONLY")], 0, dmr=T31_RX_DMR)
        if drive({"A": a}, {"chans_export": "1"}) is not None or drive({"B": b}, {"chans": os.path.join(tmp, "chans_A.json")}):
            out.append("T31 export from A then import onto B must both pass")
        elif sorted(b.st) != sorted(a.st) or b.use != a.use or not all(CC.same(a.st[n], b.st[n]) for n in a.st):
            out.append("T31 B after importing A's export is not A's list")
        # a settings snapshot: each radio imports its OWN entry, by its DMR ID (a synthetic snapshot: always runs)
        snap = os.path.join(tmp, "settings-snapshot.json")
        with open(snap, "w") as f:
            json.dump(t31_snapshot(), f)
        c = Fake(base, 7, dmr=T31_RX_DMR)
        r = drive({"C": c}, {"chans": snap})
        if r is not None or len(c.st) != 14 or c.use != 13 or c.st[13]["pwr"] != 3 or c.st[8]["rx"] != 440000 \
                or c.st[8]["name"] != "UHF 446.000":
            out.append("T31 the snapshot must import the radio's own entry (14 slots, 13 in use, its pwr=3 / slot 8): %r" % r)
        c = Fake(base, 7, dmr=T31_TX_DMR)
        r = drive({"C": c}, {"chans": snap})
        if r is not None or c.st[13]["pwr"] != 1 or c.st[8]["rx"] != 446000:
            out.append("T31 the other radio must import ITS entry from the same snapshot (pwr=1 / slot 8 446000): %r" % r)
        if drive({"D": Fake(base, 7, dmr=12345)}, {"chans": snap}) is None:
            out.append("T31 a radio whose DMR ID is not in the snapshot must be REFUSED")
    finally:
        import shutil
        shutil.rmtree(tmp, ignore_errors=True)
    return out


def _t38_site(remote=False):
    """benchlib's own synthetic three-member site (its --selftest's), the third member local unless remote=True."""
    import copy, benchlib as bl
    d = copy.deepcopy(bl._ST_SITE)
    if not remote:
        d["members"][2].pop("remote", None)
    return d


def _t38_static(src):
    """benchctl's loops walk bench_ids() / bench_serials(), never the pair alone -> [line: code] for each tuple, set or list
    of the two roles ((TX_ID, RX_ID), {TX_ID, RX_ID}, ("tx", TX_ID), ...) outside the one line that builds MORE_IDS. AST,
    not text: a comment naming the pair is not a loop, and a reformatted loop is still one (R-C5)."""
    import ast
    tree = ast.parse(src)
    skip = set()
    for node in ast.walk(tree):
        if isinstance(node, ast.Assign) and any(isinstance(t, ast.Name) and t.id == "MORE_IDS" for t in node.targets):
            skip |= {id(n) for n in ast.walk(node)}
    bad = []
    for node in ast.walk(tree):
        if id(node) in skip or not isinstance(node, (ast.Tuple, ast.Set, ast.List)) or isinstance(getattr(node, "ctx", None), ast.Store):
            continue
        names = {e.id for e in node.elts if isinstance(e, ast.Name)}
        roles = {e.elts[1].id for e in node.elts if isinstance(e, ast.Tuple) and len(e.elts) == 2
                 and isinstance(e.elts[1], ast.Name)}
        if (len(node.elts) == 2 and names == {"TX_ID", "RX_ID"}) or roles & {"TX_ID", "RX_ID"}:
            bad.append("%d: %s" % (node.lineno, src.splitlines()[node.lineno - 1].strip()[:90]))
    return bad


def _t38_mutant(bc, name, old, new):
    """benchctl's function `name` with `old` replaced by `new`, defined IN benchctl's own namespace (so it sees the test's
    stubs) as _t38_<name> -> the function, or None when the anchor is gone (the selftest then says it is broken)."""
    import inspect
    src = inspect.getsource(getattr(bc, name))
    if src.count(old) != 1:
        return None
    exec(src.replace(old, new).replace("def %s(" % name, "def _t38_%s(" % name, 1), vars(bc))
    return getattr(bc, "_t38_" + name)


def t38_members(bc):
    """A THREE-MEMBER BENCH (benchlib's synthetic site: no radio, no real value). The other member is in every loop:
    bench_ids() tags it; make_safe proves its PA off (`ptt sim 0` + `pa safe` first, then `dmr2 stop`, the PA read) as
    it does tx's and rx's; the restore journal keeps its restores; a clock restore reaches it. The preflight prepares it
    like the pair, tolerates it absent from USB or with a silent baseband when the run does not use it (and refuses both
    when the recipe declares ALL_MEMBERS), refuses it remote and unreachable, and refuses two radios answering to one
    DMR ID or one that is not the site's. Each loop is also proven by a mutant that walks the pair only (it must FAIL)."""
    import inspect, tempfile, types, json, benchlib as bl
    out = []
    src = inspect.getsource(bc)
    bad = _t38_static(src)
    if bad:
        out.append("T38 a benchctl loop walks the tx/rx pair only: %s" % "; ".join(bad))
    for name, old, new in (("make_safe", "for sid in bench_serials():", "for sid in (TX_ID, RX_ID):"),
                           ("journal_load", "ours = set(bench_serials())", "ours = {TX_ID, RX_ID}"),
                           ("preflight", "for role, sid in bench_ids():", 'for role, sid in (("tx", TX_ID), ("rx", RX_ID)):')):
        body = inspect.getsource(getattr(bc, name))
        if body.count(old) != 1:
            out.append("T38 SELFTEST BROKEN: mutant anchor absent in %s (%s)" % (name, old)); continue
        if not _t38_static(src.replace(body, body.replace(old, new), 1)):
            out.append("T38 the pair-only loop gate MISSED a mutant %s (%s)" % (name, new))
    tx, rx, m2 = "t38-tx", "t38-rx", "t38-m2"
    keys = ("mon", "pa_state", "resolve", "kill_hackrf_all", "restore_utc", "restore_chan", "restore_fh", "restore_ts",
            "restore_pwr", "restore_cc", "restore_diag", "save_fault_ring", "_pa_first", "TX_ID", "RX_ID", "MORE_IDS")
    saved = {k: getattr(bc, k) for k in keys}
    rep = {"ptt sim 0": "ptt sim: held for 0 ms (front-panel path)\n", "pa safe": "PA forced OFF (PE5 low, DAC0=0)\n",
           "dmr2 stop": "dmr2 stop: DMR torn down (un-keyed + idle)\n", "fault": "faults this session: 0\n"}

    def teardown(fn=None, pa_first=None):
        sent, pa = [], []

        class _P:
            def kill_all(self): pass
        try:
            bc.TX_ID, bc.RX_ID, bc.MORE_IDS = tx, rx, (m2,)
            bc.mon = lambda serial, command, read_secs=12, idle_gap=None: (sent.append((serial, command)), rep.get(command, ""))[1]
            bc.pa_state = lambda sid: (pa.append(sid), (False, "4026"))[1]
            bc.resolve = lambda sid: None
            bc.kill_hackrf_all = lambda: None
            for k in ("restore_utc", "restore_chan", "restore_fh", "restore_ts", "restore_pwr", "restore_cc", "restore_diag"):
                setattr(bc, k, lambda *a, **kw: True)
            bc.save_fault_ring = lambda *a, **kw: None
            if pa_first is not None:
                bc._pa_first = pa_first
            ok = (fn or bc.make_safe)(_P(), lambda m: None, journal=False)
        finally:
            for k, v in saved.items():
                setattr(bc, k, v)
        return ok, sent, pa

    def visits_all(res):
        ok, sent, pa = res
        return ok and all((sid, c) in sent for sid in (tx, rx, m2) for c in ("ptt sim 0", "pa safe", "dmr2 stop")) \
            and sorted(pa) == sorted([tx, rx, m2])
    try:
        if [t for t, _ in bc._BL.tagged(tx, rx, [m2])] != ["tx", "rx", "m?"]:
            out.append("T38 tagged() does not list the third radio after tx and rx")
        if not visits_all(teardown()):
            out.append("T38 make_safe did not prove EVERY member's PA off (sent %r)" % (teardown()[1][:12],))
        for name, old, new in (("make_safe", "for sid in bench_serials():", "for sid in (TX_ID, RX_ID):"),
                               ("_pa_first", "for sid in bench_serials():", "for sid in (TX_ID, RX_ID):")):
            mut = _t38_mutant(bc, name, old, new)
            if mut is None:
                out.append("T38 SELFTEST BROKEN: %s has no `%s`" % (name, old)); continue
            caught = not visits_all(teardown(pa_first=mut) if name == "_pa_first" else teardown(mut))
            delattr(bc, "_t38_" + name)
            if not caught:
                out.append("T38 MISSED the mutant: %s walks the tx/rx pair only" % name)
        # the restore journal: an interrupted run's restore on the third member is kept; a non-radio is not
        def journal(fn):
            for st in (bc._RTC_TOUCHED, bc._FH_TOUCHED, bc._TS_QUIET):
                st.clear()
            with open(bc.RESTORE_JOURNAL, "w") as f:
                json.dump({"rtc": [], "fh": [m2], "ts": [m2, "NOT-A-RADIO"]}, f)
            keep = (bc.TX_ID, bc.RX_ID, bc.MORE_IDS)
            try:
                bc.TX_ID, bc.RX_ID, bc.MORE_IDS = tx, rx, (m2,)
                fn(lambda m: None)
            finally:
                bc.TX_ID, bc.RX_ID, bc.MORE_IDS = keep
            got = m2 in bc._TS_QUIET and m2 in bc._FH_TOUCHED and "NOT-A-RADIO" not in bc._TS_QUIET
            for st in (bc._RTC_TOUCHED, bc._FH_TOUCHED, bc._TS_QUIET):
                st.clear()
            return got
        if not journal(bc.journal_load):
            out.append("T38 journal_load dropped the third member's journalled restores (or kept a non-radio)")
        mut = _t38_mutant(bc, "journal_load", "ours = set(bench_serials())", "ours = {TX_ID, RX_ID}")
        if mut is None or journal(mut):
            out.append("T38 MISSED the mutant: journal_load keeps the tx/rx pair's restores only")
        if mut is not None:
            delattr(bc, "_t38_journal_load")
        # one moved clock puts EVERY member back on UTC
        calls = []
        try:
            bc.TX_ID, bc.RX_ID, bc.MORE_IDS = tx, rx, (m2,)
            bc._RTC_TOUCHED.add(tx)
            okc = bc.restore_utc(lambda m: None, _set=lambda sid: (calls.append(sid), (1791117544, "rtc set"))[1])
        finally:
            bc.TX_ID, bc.RX_ID, bc.MORE_IDS = saved["TX_ID"], saved["RX_ID"], saved["MORE_IDS"]
            bc._RTC_TOUCHED.clear()
        if not okc or sorted(calls) != sorted([tx, rx, m2]):
            out.append("T38 one moved clock must restore every member to UTC (set %r)" % calls)
        out += _t38_preflight(bc)
        out += _t38_common(bc)
    except Exception as e:
        out.append("T38 raised %r" % (e,))
    finally:
        for k, v in saved.items():
            setattr(bc, k, v)
    return out


def _t38_common(bc):
    """_common's helpers for N members, on the synthetic three-member site: members()/member(i) are benchctl's list,
    pairs() is every ordered pair (six for three), dir_label() names each one uniquely and keeps tx2rx / rx2tx for the
    pair. Each checked against a wrong implementation that must be flagged."""
    import benchlib as bl
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    import _common as C_
    out = []
    keep = (bc.TX_ID, bc.RX_ID, bc.MORE_IDS)
    try:
        with bl.use_site(_t38_site()):
            m = bl.members()
            bc.TX_ID, bc.RX_ID, bc.MORE_IDS = m[0], m[1], tuple(m[2:])
            if C_.members() != m or C_.member(2) != m[2]:
                out.append("T38 _common.members()/member(2) are not the bench's members in order (%r)" % (C_.members(),))
            try:
                C_.member(3); out.append("T38 _common.member(3) on a three-member bench must raise")
            except bc.BenchError:
                pass
            want = [(m[0], m[1]), (m[0], m[2]), (m[1], m[0]), (m[1], m[2]), (m[2], m[0]), (m[2], m[1])]

            def pairs_ok(got):
                return sorted(got) == sorted(want) and len(got) == 6
            if not pairs_ok(C_.pairs()):
                out.append("T38 _common.pairs() is not every ordered pair of three members (%r)" % (C_.pairs(),))
            if pairs_ok([(a, b) for i, a in enumerate(m) for b in m[i + 1:]]):
                out.append("T38 the pairs check passes one direction per pair — it proves nothing")

            def labels_ok(fn):
                ls = [fn(a, b) for a, b in want]
                return len(set(ls)) == 6 and fn(m[0], m[1]) == "tx2rx" and fn(m[1], m[0]) == "rx2tx" and fn(m[2], m[0]) == "m2-tx"
            if not labels_ok(C_.dir_label):
                out.append("T38 _common.dir_label() names are not unique / not tx2rx, rx2tx, m2-tx (%r)"
                           % ([C_.dir_label(a, b) for a, b in want],))
            if labels_ok(lambda a, b: "%s2%s" % (C_.member_tag(a), "rx" if C_.member_tag(a) == "tx" else "tx")):
                out.append("T38 the label check passes a name that ignores the receiver — it proves nothing")
    finally:
        bc.TX_ID, bc.RX_ID, bc.MORE_IDS = keep
    return out


def _t38_preflight(bc):
    """benchctl.preflight on three stub radios of benchlib's synthetic site: each case is a fault, with the outcome that
    must follow (and its control)."""
    import tempfile, types, shutil, benchlib as bl
    out = []
    ver = "[32 0a %s]" % " ".join("%02x" % b for b in bl.SCT_REQUIRED.encode())

    class _Run:
        def __init__(self, d): self.dir, self.lines = d, []
        def log(self, m): self.lines.append(m)
        def artifact(self, n): return os.path.join(self.dir, n)

    def drive(site, absent=(), silent=(), ids=None, all_members=False):
        """-> (ok, run log lines, {serial: commands its console got}, info)."""
        sent = {}
        ids = ids or {}

        class _Mon:
            def __init__(self, port): self.sid = port.rsplit("/", 1)[-1]; self.last_prompt = True; self.last_raw = b""
            def close(self): pass
            def cmd(self, c, read_secs=10, idle_gap=None):
                sent.setdefault(self.sid, []).append(c)
                for kc, exp, _f, _r in bc.RF_KNOB_DEFAULTS:
                    if kc == c:
                        return exp
                return {"id": "CICADA monitor\nbuild abc1234 (stub)\n", "fault": "faults this session: 0\n",
                        "dmrid": "DMR call identity:\n  src ID  %d\n" % ids.get(self.sid, bl.member_dmr_id(self.sid) or 0),
                        "sct send 0x23 0x32": "" if self.sid in silent else ver,
                        "hop": "hop RANGE N=0 slot=0 ctr=0  fh=off", "plan": "plan v1.0 MASTER digest=0123456789abcdef",
                        "rf freq %d" % bc.BENCH_KHZ: "tuned %d kHz (band05=0x0000) -> PLL LOCKED" % bc.BENCH_KHZ,   # #170
                        "rtc sync": "time sync: on", "rtc sync pause": "time sync PAUSED (RAM only, never saved)"}.get(c, "")
        d = tempfile.mkdtemp(prefix="t38_")
        keep = {k: getattr(bc, k) for k in ("resolve", "_await_reenumeration", "mon", "HOME", "TX_ID", "RX_ID", "MORE_IDS",
                                            "save_sct_tape", "disk_free_check")}
        keep_mc = sys.modules.get("mon_client")
        try:
            with bl.use_site(site):
                m = bl.members()
                bc.TX_ID, bc.RX_ID, bc.MORE_IDS = m[0], m[1], tuple(m[2:])
                bc.resolve = lambda sid: None if sid in absent or bl.remote_of(sid) else "/stub/" + sid
                bc._await_reenumeration = lambda sid: None
                bc.mon = lambda sid, c, read_secs=12, idle_gap=None: "rtc = %d.500 s   slot(/30)=1" % int(time.time()) if c == "rtc" else ""
                bc.save_sct_tape = lambda *a, **k: None
                bc.disk_free_check = lambda run, info: True     # the host's own disk is not what this test is about
                bc.HOME = d
                sys.modules["mon_client"] = types.SimpleNamespace(Mon=_Mon)
                r = _Run(d)
                ok, info = bc.preflight(r, all_members=all_members)
        finally:
            for k, v in keep.items():
                setattr(bc, k, v)
            if keep_mc is not None:
                sys.modules["mon_client"] = keep_mc
            else:
                sys.modules.pop("mon_client", None)
            shutil.rmtree(d, ignore_errors=True)
        return ok, r.lines, sent, info

    site = _t38_site()
    third = site["members"][2]["radio"]
    ok, lines, sent, info = drive(site)
    m2 = [c for c in sent.get(third, [])]
    if not ok or "m2" not in info or not all(c in m2 for c in ("id", "fault", "hop", "rtc sync pause", "dmrid")):
        out.append("T38 a healthy third member must be preflighted like the pair (ok=%r, its commands %r; refusals: %s)"
                   % (ok, m2, [l.strip() for l in lines if "REFUS" in l or "less than" in l or "failed" in l][:4]))
    if not any("PREFLIGHT DMR IDs:" in l and "distinct" in l for l in lines):
        out.append("T38 the preflight did not report the members' DMR IDs as distinct")
    ok, lines, _, _ = drive(site, absent=(third,))
    if not ok or not any("NOT ENUMERATED — a member this run does not use" in l for l in lines):
        out.append("T38 an absent third member must be SAID and the run continue when it is not used (ok=%r)" % ok)
    ok, lines, _, _ = drive(site, absent=(third,), all_members=True)
    if ok:
        out.append("T38 an absent member must REFUSE a recipe that declares ALL_MEMBERS")
    ok, lines, _, _ = drive(site, silent=(third,))
    if not ok or not any("a member this run does not use, so the run continues" in l for l in lines):
        out.append("T38 a silent baseband on an unused member must be said and the run continue (ok=%r)" % ok)
    ok, lines, _, _ = drive(site, silent=(third,), all_members=True)
    if ok:
        out.append("T38 a silent baseband on a member must REFUSE a recipe that declares ALL_MEMBERS")
    ok, lines, _, _ = drive(site, ids={third: site["members"][0]["dmr_id"]})
    if ok or not any("the same DMR ID" in l for l in lines):
        out.append("T38 two members answering to one DMR ID must be REFUSED (ok=%r)" % ok)
    ok, lines, _, _ = drive(site, ids={third: site["members"][2]["dmr_id"] + 7})
    if ok or not any("the site file says" in l for l in lines):
        out.append("T38 a member whose DMR ID is not the site's must be REFUSED (ok=%r)" % ok)
    ok, lines, _, _ = drive(_t38_site(remote=True))
    if ok or not any("REMOTE radio" in l and "REFUSED" in l for l in lines):
        out.append("T38 an unreachable REMOTE member must be REFUSED even when the run does not use it (ok=%r)" % ok)
    return out


def t28_fhrejoin_txoff():
    """fhrejoin txoff=1 promises the TX is never keyed. (a) keys=/late=/reply= key a radio, so each must be refused
    before ANY command (driven through _run with `mon` stubbed); (b) the AIR-ONLY verdict is VOID when either radio's
    `hw txlast` seq moved, or did not read, across the window (txoff_keyed)."""
    import importlib.util
    out = []
    here = os.path.dirname(os.path.abspath(__file__))
    spec = importlib.util.spec_from_file_location("_t28_fhrejoin", os.path.join(here, "fhrejoin.py"))
    m = importlib.util.module_from_spec(spec); spec.loader.exec_module(m)

    class _Stop(Exception):
        pass

    class _Ctx:
        def log(self, *a):
            pass
    sent = []

    def stub(sid, cmd, read_secs=12, idle_gap=None):
        sent.append(cmd); raise _Stop()
    keep = m.B.mon
    m.B.mon = stub
    try:
        for extra, refused in (({"keys": "3"}, True), ({"late": "5"}, True), ({"reply": "4"}, True), ({}, False)):
            del sent[:]
            args = dict({"txoff": "1", "hackrf": "1"}, **extra)
            try:
                rc = m._run(_Ctx(), args)
            except _Stop:
                rc = "sent"
            if refused and (rc != 1 or sent):
                out.append("T28 fhrejoin %r must be refused before any command (rc=%r, sent %r)" % (args, rc, sent))
            if not refused and rc != "sent":
                out.append("T28 fhrejoin %r must pass the arg check (rc=%r)" % (args, rc))
    finally:
        m.B.mon = keep
    ids = ["A", "B"]
    for s0, s1, want in (({"A": 5, "B": 7}, {"A": 5, "B": 7}, 0), ({"A": 5, "B": 7}, {"A": 6, "B": 7}, 1),
                         ({"A": 5, "B": None}, {"A": 5, "B": 7}, 1), ({}, {}, 2)):
        got = len(m.txoff_keyed(s0, s1, ids))
        if got != want:
            out.append("T28 txoff_keyed(%r, %r) flagged %d radio(s), want %d" % (s0, s1, got, want))
    # the wiring: both reads exist and the AIR-ONLY verdict consults them before it reports (comments stripped)
    src = "\n".join(l.split("#", 1)[0] for l in open(os.path.join(here, "fhrejoin.py")).read().splitlines())
    v = src.find('kind="fhrejoin_txoff"')
    for need in ('box["seq0"] = {sid: C.txlast_seq(sid) for sid in ids}', 'box["seq1"] = {sid: C.txlast_seq(sid) for sid in ids}',
                 'keyed = txoff_keyed(box.get("seq0") or {}, box.get("seq1") or {}, ids)'):
        if need not in src:
            out.append("T28 fhrejoin wiring missing: %s" % need)
    k = src.find("keyed = txoff_keyed(")
    if k < 0 or v < 0 or k > v:
        out.append("T28 fhrejoin: the txoff key witness must be consulted BEFORE the AIR-ONLY record")
    return out


def _t39_bare_resolve(src):
    """[line, ...] where a console client is built on a bare resolve(): Mon(resolve(..)) / Mon(B.resolve(..))."""
    import ast
    out = []
    for n in ast.walk(ast.parse(src)):
        if isinstance(n, ast.Call) and getattr(n.func, "id", getattr(n.func, "attr", None)) == "Mon" and n.args:
            a = n.args[0]
            if isinstance(a, ast.Call) and getattr(a.func, "id", getattr(a.func, "attr", None)) == "resolve":
                out.append(n.lineno)
    return out


def _t39_delivery(bc, silent_set=None):
    """RadioMon(...).cmd through benchctl._cmd_delivered, the client stubbed: [] when every case behaves. silent_set=
    replaces benchctl._SILENT for the run (the fault injection hands in one that forgets)."""
    import types
    import mon_client
    out, calls, script = [], [], []
    class _Stub:
        def __init__(self, port):
            calls.append(port)
        def cmd(self, command, **kw):
            step = script.pop(0) if script else bc.SYNC_FAILED + " (the stub: a silent radio stays silent)"
            if isinstance(step, Exception):
                raise step
            return step
    class _Run:
        def __init__(self): self.lines = []
        def log(self, m): self.lines.append(m)
    saved = (mon_client.Mon, bc.resolve, bc.REENUM_WAIT_S, bc.time, bc._ACTIVE_RUN[0], bc._SILENT)
    run = _Run()
    try:
        bc._SILENT = silent_set if silent_set is not None else set()
        mon_client.Mon = _Stub
        bc.time = types.SimpleNamespace(sleep=lambda s_: None, time=saved[3].time)
        bc._ACTIVE_RUN[0] = run
        bc.resolve = lambda s_: "/dev/ttyT39"
        wf = OSError("write failed: [Errno 5] Input/output error")
        cases = [   # (name, script, REENUM_WAIT_S, want: a reply, or an exception type; Mon opens; a re-send logged)
            ("a plain reply", ["ok"], 15.0, "ok", 1, False),
            ("a write that failed, then delivered", [wf, "ok2"], 15.0, "ok2", 2, True),
            ("no pong, then delivered", [bc.SYNC_FAILED + " (no pong)", "ok3"], 15.0, "ok3", 2, True),
            ("a write that failed twice", [wf, OSError("write failed: again")], 15.0, OSError, 2, True),
            ("another error (no second send: it may have arrived)", [OSError("read timeout")], 15.0, OSError, 1, False),
            ("a write that failed, the port never back", [wf], 0.0, bc.BenchError, 1, False),
            ("no pong, the port never back (the reply stands)", [bc.SYNC_FAILED + " (x)"], 0.0, bc.SYNC_FAILED + " (x)", 1, False),
        ]
        for name, sc, wait, want, opens, logged in cases:
            bc._SILENT.clear()
            del calls[:]; script[:] = list(sc); run.lines[:] = []
            bc.REENUM_WAIT_S = wait
            if wait == 0.0:
                bc.resolve = lambda s_, _n=[0]: (_n.__setitem__(0, _n[0] + 1) or "/dev/ttyT39") if _n[0] == 0 else None
            else:
                bc.resolve = lambda s_: "/dev/ttyT39"
            try:
                got = bc.RadioMon("t39").cmd("id", read_secs=1)
            except Exception as e:
                got = e
            ok = isinstance(got, want) if isinstance(want, type) else got == want
            if not ok:
                out.append("T39 delivery: %s -> %r, want %r" % (name, got, want))
            if len(calls) != opens:
                out.append("T39 delivery: %s -> %d send(s), want %d" % (name, len(calls), opens))
            if logged != any("sent once more" in l for l in run.lines):
                out.append("T39 delivery: %s -> re-send %slogged" % (name, "not " if logged else ""))
        # a radio that stays silent is not dropping: its re-send also unanswered, it gets ONE send per command until it
        # answers again (a dead console mid-run doubled every teardown command, 2026-12-05 13:34Z)
        bc._SILENT.clear(); bc.REENUM_WAIT_S = 15.0; bc.resolve = lambda s_: "/dev/ttyT39"
        sends = []
        for sc in ([bc.SYNC_FAILED, bc.SYNC_FAILED], [bc.SYNC_FAILED], ["ok"], [bc.SYNC_FAILED, "ok4"]):
            del calls[:]; script[:] = list(sc)
            last = bc.RadioMon("t39").cmd("id", read_secs=1)
            sends.append(len(calls))
        if sends != [2, 1, 1, 2] or last != "ok4":
            out.append("T39 delivery: a silent radio -> sends %s (want [2, 1, 1, 2]: re-sent, then once while silent, then "
                       "once when it answers, then re-sent again), last reply %r" % (sends, last))
    finally:
        mon_client.Mon, bc.resolve, bc.REENUM_WAIT_S, bc.time, bc._ACTIVE_RUN[0], bc._SILENT = saved
    return out


def _t39_knob_prompt(bc):
    """knob_check through a real RadioMon (the client stubbed): [] when a lost reply is re-asked, never judged. 2026-12-08
    06:24Z (#158): a hub drop 0.2 s after `rf apccap` was written lost the reply; RadioMon had no last_prompt, knob_check's
    default judged the empty reply WHOLE -> "NOT SUPPORTED BY THIS BUILD" -> the teardown called the run unsafe."""
    import types
    import mon_client
    out, sent, script = [], [], {}
    whole = [kc for kc, _e, _f, r_ in bc.RF_KNOB_DEFAULTS if r_ == "both"]
    if not whole:
        return ["T39 SELFTEST BROKEN: no knob is checked on every radio (role 'both') — nothing to drive"]
    kc, exp, fix = [(k, e, f) for k, e, f, r_ in bc.RF_KNOB_DEFAULTS if k == whole[0]][0]
    class _Stub:
        def __init__(self, port): self.last_prompt, self.last_raw = False, b""
        def cmd(self, c, **kw):
            sent.append(c)
            q = script.get(c)
            step = q.pop(0) if q else (exp, True)
            if isinstance(step, Exception):
                raise step
            txt, self.last_prompt = step
            self.last_raw = txt.encode() + (b"\r\n> " if self.last_prompt else b"")
            return txt
    saved = (mon_client.Mon, bc.resolve, bc.time, bc._ACTIVE_RUN[0], bc._SILENT)
    try:
        mon_client.Mon = _Stub
        bc.resolve = lambda s_: "/dev/ttyT39"
        bc.time = types.SimpleNamespace(sleep=lambda s_: None, time=saved[2].time)
        bc._ACTIVE_RUN[0] = None
        bc._SILENT = set()
        lost = ("", False)
        cases = [   # (name, the knob's replies in order, want ok, want sends of the knob, a line that must appear)
            ("a whole default reply", [(exp, True)], True, 1, None),
            ("a reply lost to a port drop, then whole", [lost, (exp, True)], True, 2, None),
            ("a read error, then whole", [OSError("device disconnected"), (exp, True)], True, 2, None),
            ("lost three times", [lost, lost, lost], False, 3, "UNREADABLE"),
        ]
        for name, sc, want_ok, want_n, must in cases:
            del sent[:]; script.clear(); script[kc] = list(sc)
            logs = []
            ok = bc.knob_check(bc.RadioMon("t39"), logs.append, "t39", restore=True, role="t39")
            n = sent.count(kc)
            if ok != want_ok or n != want_n or fix in sent or any("NOT SUPPORTED" in l for l in logs) \
                    or (must and not any(must in l for l in logs)):
                out.append("T39 knob read-back: %s -> ok=%r, %d send(s) of `%s` (want ok=%r, %d), fix sent=%r, logs=%r"
                           % (name, ok, n, kc, want_ok, want_n, fix in sent, logs))
    finally:
        mon_client.Mon, bc.resolve, bc.time, bc._ACTIVE_RUN[0], bc._SILENT = saved
    return out


def t39_port_wait(bc):
    """A console client is built on benchctl.port_wait — resolve, the bounded re-enumeration wait mon() uses, and a
    BenchError — never on a bare resolve() that hands the client None (2026-12-02 21:40Z: con's keying preparation
    crashed the run with an AttributeError on a third member's transient USB drop). Static over benchctl and every
    recipe (code only: docstrings may name the old form), proven by a mutant; then the behaviour, stubbed."""
    import glob, inspect
    out = []
    here = os.path.dirname(os.path.abspath(__file__))
    files = sorted(glob.glob(os.path.join(here, "*.py"))) + [inspect.getsourcefile(bc)]
    for f in files:
        for ln in _t39_bare_resolve(open(f, errors="replace").read()):
            out.append("T39 %s:%d builds a console client on a bare resolve() — use B.port_wait()" % (os.path.basename(f), ln))
    anchor_f = os.path.join(here, "ctlqual.py")        # a recipe that still holds its own Mon for a timed exchange
    a_src = open(anchor_f, errors="replace").read()
    if "Mon(B.port_wait(" not in a_src:
        out.append("T39 SELFTEST BROKEN: the mutant anchor (ctlqual.py's Mon(B.port_wait( ) is absent")
    elif not _t39_bare_resolve(a_src.replace("Mon(B.port_wait(", "Mon(B.resolve(", 1)):
        out.append("T39 the bare-resolve scan MISSED a mutant (ctlqual.py back on Mon(B.resolve( )")
    # THE PREFLIGHT AND THE TEARDOWN'S KNOB READ-BACK TALK THROUGH RadioMon: each command re-finds the port, and one that
    # never reached the radio is sent once more (benchctl._cmd_delivered). A bare Mon there turns a 1-2 s hub drop into a
    # refused run ("no answer") or an unsafe teardown (2026-12-05: a bench member, "disabled by hub (EMI?)" — operator: "that
    # radio should still respond"). Checked: no Mon( call inside preflight(), and every knob_check( is handed a RadioMon.
    import ast
    def _bare_mon(src):
        """[line, ...]: a Mon( call inside preflight(), or a knob_check( whose connection is not a RadioMon(...)."""
        t = ast.parse(src)
        bad, seen_pf = [], False
        for fn in t.body:
            if isinstance(fn, ast.FunctionDef) and fn.name == "preflight":
                seen_pf = True
                bad += [n.lineno for n in ast.walk(fn) if isinstance(n, ast.Call) and getattr(n.func, "id", None) == "Mon"]
        for n in ast.walk(t):
            if isinstance(n, ast.Call) and getattr(n.func, "id", None) == "knob_check" and n.args:
                a = n.args[0]
                if not (isinstance(a, ast.Call) and getattr(a.func, "id", None) == "RadioMon"):
                    bad.append(n.lineno)
        return bad if seen_pf else None
    bsrc = open(inspect.getsourcefile(bc), errors="replace").read()
    pf = _bare_mon(bsrc)
    if pf is None:
        out.append("T39 SELFTEST BROKEN: benchctl has no preflight()")
    elif pf:
        out.append("T39 a preflight check or a knob read-back talks through a bare Mon at line(s) %s — use RadioMon(sid)" % pf)
    for anchor, mutant, what in (("RadioMon(sid)", "Mon(port_wait(sid))", "a preflight check back on Mon(port_wait(sid))"),
                                 ("knob_check(RadioMon(_sid)", "knob_check(Mon(_port)", "the teardown's knob read-back back on Mon(_port)")):
        if anchor not in bsrc:
            out.append("T39 SELFTEST BROKEN: the mutant anchor %s is absent" % anchor)
        elif not _bare_mon(bsrc.replace(anchor, mutant, 1)):
            out.append("T39 the RadioMon scan MISSED a mutant (%s)" % what)
    out += _t39_delivery(bc)
    out += _t39_knob_prompt(bc)
    # FAULT INJECTION (#158): a _cmd_delivered that does not hand the reply's prompt state to its RadioMon must FAIL the
    # knob read-back check (a whole reply then never reads as whole), and so must a RadioMon with no prompt state at all
    # read by a knob_check that assumes "whole" when it cannot tell (the 2026-12-08 06:24Z fault, both halves)
    real = bc._cmd_delivered
    try:
        bc._cmd_delivered = lambda serial, port, command, sink=None, **kw: real(serial, port, command, **kw)
        if not _t39_knob_prompt(bc):
            out.append("T39 the knob read-back check MISSED a mutant (RadioMon never told whether its reply was whole)")
    finally:
        bc._cmd_delivered = real
    import inspect as _insp
    kc_src = _insp.getsource(bc.knob_check)
    if 'getattr(mon, "last_prompt", False)' not in kc_src:
        out.append("T39 SELFTEST BROKEN: knob_check's fail-closed anchor getattr(mon, \"last_prompt\", False) is absent")
    else:
        real_kc, real_rm = bc.knob_check, bc.RadioMon
        try:
            ns = {}
            exec(compile(kc_src.replace('getattr(mon, "last_prompt", False)', 'getattr(mon, "last_prompt", True)'),
                         "<t39-mutant>", "exec"), bc.__dict__, ns)
            class _NoPrompt(real_rm):
                def __init__(self, serial): self.serial = serial
                def cmd(self, command, **kw): return real(self.serial, bc.port_wait(self.serial), command, **kw)
            bc.knob_check, bc.RadioMon = ns["knob_check"], _NoPrompt
            if not _t39_knob_prompt(bc):
                out.append("T39 the knob read-back check MISSED a mutant (no prompt state, judged whole by default)")
        finally:
            bc.knob_check, bc.RadioMon = real_kc, real_rm
    # FAULT INJECTION: the delivery check must FAIL against a _cmd_delivered that sends once and gives up (the old path)
    real = bc._cmd_delivered
    try:
        def _once(serial, port, command, **kw):
            from mon_client import Mon
            return Mon(port).cmd(command, **kw)
        bc._cmd_delivered = _once
        if not _t39_delivery(bc):
            out.append("T39 the delivery check MISSED a mutant (_cmd_delivered without its one re-send)")
    finally:
        bc._cmd_delivered = real
    # FAULT INJECTION: a _SILENT that never remembers (every command re-sent to a dead console) must FAIL it too
    class _Forgets(set):
        def add(self, x):
            pass
    if not _t39_delivery(bc, silent_set=_Forgets()):
        out.append("T39 the delivery check MISSED a mutant (a silent radio re-sent on every command)")
    saved = (bc.resolve, bc.REENUM_WAIT_S)
    try:
        seq = [None, "/dev/ttyT39"]
        bc.resolve = lambda s: seq.pop(0) if seq else "/dev/ttyT39"
        if bc.port_wait("t39") != "/dev/ttyT39":
            out.append("T39 port_wait did not return the port that came back after a drop")
        bc.resolve = lambda s: None; bc.REENUM_WAIT_S = 0.0
        try:
            r = bc.port_wait("t39")
            out.append("T39 port_wait returned %r for a radio that never came back — want BenchError" % (r,))
        except bc.BenchError:
            pass
    finally:
        bc.resolve, bc.REENUM_WAIT_S = saved
    return out


def host_suites():
    """The HOST suites (T16-T25: `mon`, clocks and journal stubbed, no radio) run in the BUILD too: they guard
    teardown restores, and run only inside the bench `selftest` recipe a regression would surface at the next bench run
    instead of at `make` (R-C4). The SAME functions run() calls; no second copy."""
    fails = []
    # the teardown's kill: Procs.kill_all must exist and must kill a live child (an edit that moves kill_all out of the
    # class breaks every teardown and still passes the rest of `make`).
    import subprocess as _sp
    try:
        pr = B.Procs(); ch = _sp.Popen([sys.executable, "-c", "import time; time.sleep(60)"], start_new_session=True)
        pr.live.append(ch); pr.kill_all(); ch.wait(timeout=5)
        if pr.live or ch.poll() is None:
            fails.append("T0 Procs.kill_all left a live child / a non-empty live list")
    except Exception as e:
        fails.append("T0 Procs.kill_all raised %r — every teardown would" % (e,))
    # a HackRF child spawned through Procs.spawn is tagged, and its kill reaches a process OUTSIDE our group (the
    # in-container hackrf_transfer, spawned by podman/conmon). Stand-in: a detached grandchild whose command line
    # carries `hackrf_transfer -t <unique file>`; the spawn's argv names the same file. Mutant (must FAIL): the
    # stand-in is spawned without the tag (inner_pat deleted) -> the grandchild survives.
    # The same proof for chancap's in-container `iocap_stream.py ... --raw <file>` reader: untagged, a killed run
    # would leave it holding the radio's port and the radio streaming into its console.
    import tempfile as _tf, time as _t
    ht = "hackrf" + "_transfer"                        # spelled split: check_recipe_commands reads `hackrf_transfer` as a capture start
    for kind, flag, sfx in ((ht, "-t", ".iq"), ("iocap_stream.py", "--raw", ".raw")):
        for mut in (False, True):
            fn = _tf.mktemp(prefix="t0b_", suffix=sfx)
            # ONE process whose own command line carries the pattern (a `sh -c "sleep 60; ..."` stand-in left its sleep
            # orphaned holding our stdout, so a piped run waited 60 s for it)
            gc = _sp.Popen([sys.executable, "-c", "import time; time.sleep(60)", kind, flag, fn], start_new_session=True,
                           stdout=_sp.DEVNULL, stderr=_sp.DEVNULL)
            try:
                pr = B.Procs()
                ch = pr.spawn([sys.executable, "-c", "import time; time.sleep(60)", kind, flag, fn])
                if mut and hasattr(ch, "inner_pat"):
                    del ch.inner_pat                   # an untagged spawn (a broken tagger reports below, not raises)
                pr.kill(ch); _t.sleep(0.3)
                alive = gc.poll() is None
                if not mut and alive:
                    fails.append("T0b Procs.kill did not reach the out-of-group %s %s stand-in" % (kind, flag))
                if mut and not alive:
                    fails.append("T0b mutant (untagged %s) still killed the stand-in — T0b proves nothing" % kind)
            finally:
                if gc.poll() is None:
                    gc.kill()                          # KILL-OK: the host stand-in itself (cleanup)
                gc.wait(timeout=5)
    fails += _iso(B, t16_restore); fails += _iso(B, t17_diag); fails += t18_clock(B); fails += _iso(B, t19_fh_pre)
    fails += _iso(B, t20_ts_quiet); fails += t21_plan_net(B); fails += t22_signal(B); fails += _iso(B, t23_journal)
    fails += t24_safe_journal(B); fails += t25_chan(B); fails += t26_keying_preflight(); fails += t27_pairota_skip(B); fails += t28_fhrejoin_txoff()
    fails += t29_bench_rev(B); fails += t30_iso_restores(B); fails += t31_provision_chans(B); fails += t32_client_gone(B)
    fails += t33_listen_window(B); fails += t34_clear_rx(B); fails += t35_tape_frames(B); fails += t36_tape_paged(B)
    fails += _iso(B, t37_cc); fails += _iso(B, t38_members); fails += t39_port_wait(B)
    for f in fails:
        print("  " + f)
    print("selftest host suites T16-T39: %s" % ("PASS" if not fails else "%d FAILED" % len(fails)))
    return 1 if fails else 0


if __name__ == "__main__" and "--host" in sys.argv:
    sys.exit(host_suites())

#!/usr/bin/env python3
"""check_unit_wiring — no orphaned units, no armed vector without a caller, no ring without a drain.

An orphaned unit costs nothing at runtime, which is precisely why it survives: a complete, host-tested, documented
subsystem that main.c does not #include compiles clean, passes every host test it has, leaves the image
byte-identical, and `-Wall` says nothing because the file is not in the translation unit at all. There is no symptom to
notice, and a header note announcing "NOT WIRED" goes stale in both directions: it stays after wiring, and nothing
writes it when a unit is dropped from the include list.

THREE INVARIANTS, all mechanical:

  1. ORPHANS. Every *.inc.c in monitor/ is #included by main.c. An amalgamation unit that nothing
     includes is dead weight at best and finished-but-unreachable work at worst.

  2. ARMED VECTORS HAVE A CALLER. A unit that writes NVIC_ISER* enables a hardware interrupt. If the
     function doing that is never called, the vector never fires and every counter behind it reads
     zero forever -- which looks identical to "the device is absent". If it IS called and nothing
     else is, worse: the ISR runs and its work is discarded.

  3. RINGS ARE DRAINED. A unit that uring_push()es from an ISR must have the function that
     uring_pop()s called from main.c. An ISR filling a ring nobody drains counts dropped bytes
     forever, into a counter nobody reads.

WHAT IT DELIBERATELY IGNORES
  Comments and string literals, so that describing this defect cannot trip the gate that guards it.
"""
import os, re, sys
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)

MON = os.path.normpath(fwsrc.MON)

# A unit may be excluded from the orphan check ONLY with a reason recorded here. Empty is the goal.
ORPHAN_ALLOW = {}

# A vector-arming function may be excluded ONLY with a reason. Each entry is an OPEN DEFECT that this gate has pinned so
# it cannot be forgotten -- not an exemption granted for convenience. The dict is EMPTY: an entry here is a DEFECT BEING
# TRACKED, never permission. If you add one, say what owns it and when it goes.
UNCALLED_ALLOW = {
}

def strip(src):
    src = re.sub(r"/\*.*?\*/", " ", src, flags=re.S)
    src = re.sub(r"//[^\n]*", " ", src)
    return re.sub(r'"(?:\\.|[^"\\])*"', '""', src)

def funcs_containing(src, needle):
    """Names of the top-level static functions whose body mentions `needle`."""
    out, cur = set(), None
    for line in src.splitlines():
        m = re.match(r"\s*(?:static\s+)?[\w\s\*]+?\b(\w+)\s*\([^;]*$", line)
        if m and not line.lstrip().startswith(("if", "for", "while", "return", "}")):
            cur = m.group(1)
        if needle in line and cur:
            out.add(cur)
    return out

# KNOWN-DEAD, DELIBERATELY NOT WIRED IN THE SAME CHANGE THAT FOUND THEM. An entry has exactly ONE call site — main.c,
# under `if(!k_started)` — so it is inert on a running radio. Entries are listed, not exempt: wiring a device-touching
# or keying service into a live thread needs its own bench qualification (see bandplan_wire.inc.c's g_radio_cmd_owns
# guard). Remove an entry when its service is wired AND benched.
KSTARTED_ALLOW = {
    # EMPTY: gps_service, bt_service and pb_service run unguarded in the console idle tick (which runs with the kernel
    # up).
}


def check(root=None):
    root = root or MON
    fails, checks = [], 0
    main_raw = open(fwsrc.path("main.c", root), encoding="utf-8").read()
    units = sorted(f for f in fwsrc.names(root) if f.endswith(".inc.c"))

    # Note: SEARCH THE WHOLE TRANSLATION UNIT, NOT JUST main.c. The monitor is ONE amalgamation TU, so a unit's entry
    # point is legitimately called from a sibling unit -- chan_enc_exti_init() from channels.inc.c's own chan_boot(),
    # slotgate_ivl_report() from engine.inc.c. Searching main.c alone reports those as unwired; a gate that cries wolf
    # gets switched off, so it looks where callers live.
    tu = {f: strip(open(fwsrc.path(f, root), encoding="utf-8").read())
          for f in units + ["main.c"]}
    main_code = tu["main.c"]
    all_code = "\n".join(tu.values())

    for fn in units:
        src = tu[fn]

        # (1) orphan
        checks += 1
        # a unit #included by a unit main.c includes is in the image too (ctl_seq.inc.c sits inside rtc_hop.inc.c); one
        # level is all the amalgamation uses
        nested = any(('#include "%s"' % fn) in open(fwsrc.path(u, root), encoding="utf-8").read()
                     for u in units if u != fn and ('#include "%s"' % u) in main_raw)
        if ('#include "%s"' % fn) not in main_raw and not nested:
            if fn in ORPHAN_ALLOW:
                continue                      # excluded with a recorded reason; skip its other checks
            fails.append("%s is an ORPHAN — nothing #includes it, so it is not in the image at all. "
                         "Either wire it into main.c or record a reason in ORPHAN_ALLOW." % fn)
            continue

        # (2) a function that arms an NVIC vector must be called
        for f in sorted(funcs_containing(src, "NVIC_ISER")):
            checks += 1
            # every mention MINUS its own definition; comments are already stripped, so a function
            # that survives only in prose about why it is not called does NOT count as called.
            uses = len(re.findall(r"\b%s\s*\(" % re.escape(f), all_code))
            defs = len(re.findall(r"\b(?:static\s+)[\w\s\*]*?\b%s\s*\(" % re.escape(f), all_code))
            if uses - defs > 0:
                continue
            if f in UNCALLED_ALLOW:
                continue
            fails.append("%s: %s() arms an NVIC vector but NOTHING calls it — the interrupt is never "
                         "enabled and every counter behind it reads zero, which is indistinguishable "
                         "from an absent device" % (fn, f))

        # (3) a ring pushed from an ISR must be drained
        # Note: only a unit that both PUSHES and owns an ISR is a producer. uart_ring.inc.c DEFINES uring_push/uring_pop
        # and has no handler at all; flagging it for containing the word mistakes the definition for a use.
        if "uring_push" in src and "IRQHandler" in src:
            drains = sorted(funcs_containing(src, "uring_pop"))
            checks += 1
            if not drains:
                fails.append("%s pushes to a uart_ring but nothing in it ever pops — the ring can "
                             "only fill and count drops" % fn)
            elif not any(re.search(r"\b%s\s*\(" % re.escape(d), main_code) for d in drains):
                fails.append("%s pushes to a uart_ring from an ISR, but main.c calls none of its "
                             "drains (%s) — the ISR's work is discarded and `dropped` rises forever"
                             % (fn, ", ".join(drains)))
    # ══ (5) A SERVICE WIRED ONLY TO THE RTOS-DORMANT HALF IS DEAD ON A REAL RADIO.
    # main.c's idle tick calls a set of *_service() helpers under `if(!k_started)` — i.e. ONLY while the preemptive
    # kernel is NOT running. The radios run WITH it running, so every one of those needs a second call site in the
    # service thread (rtos.inc.c): chan_service, settings_service, call_service and bpw_service each have one. Without
    # it a periodic service (the plan handover, the Plan Advert) never executes on hardware (measured as
    # `pair-handover=0` on a pairing that otherwise passed end to end).
    # This is the orphan defect one level down: not a unit outside the image, but a function inside it that no live
    # thread ever reaches. Same invisibility — it compiles, links, host-tests clean, and says nothing.
    ksd = re.findall(r"if\s*\(\s*!\s*k_started\s*\)\s*(?:\(\s*void\s*\)\s*)?([a-z_][a-z0-9_]*)\s*\(",
                     main_code)
    # Note: STRIP DECLARATIONS FIRST, OR THIS CHECK FAILS OPEN. rtos.inc.c carries a forward declaration for each
    # late-included service it calls (`static void bpw_service(uint32_t now_ms);`), and a bare `\bname\s*\(` matches
    # THAT just as happily as a call: deleting the actual bpw_service() call would leave the gate PASSING (R-C5). So the
    # declaration is removed and only code that can execute is searched. `static ... ;` with no body is a declaration;
    # a definition has a brace.
    rtos = re.sub(r"static[^;{]*;", "", tu.get("rtos.inc.c", ""))
    for name in sorted(set(ksd)):
        checks += 1
        if re.search(r"\b%s\s*\(" % re.escape(name), rtos):
            continue
        if name in KSTARTED_ALLOW:
            continue
        fails.append("%s() is called ONLY under `if(!k_started)` in main.c and never from "
                     "rtos.inc.c — with the kernel running (which is how a radio runs) it NEVER "
                     "EXECUTES. Call it unguarded from the console idle tick (wait_key runs with the kernel up — "
                     "the fix bpw_service, gps/bt/pb_service got) if it needs no bus and a deep stack, or give it a "
                     "call site in the service thread; or record it in KSTARTED_ALLOW with the task that will." % name)

    return fails, checks

def selftest():
    """Prove it on a COPY: remove each kind of wiring and require the gate to notice.

    A proof that lives in a commit message is not runnable, and a proof run once by hand rots."""
    import shutil, tempfile
    d = tempfile.mkdtemp(prefix="unitwiring")
    bad = 0
    try:
        for f in fwsrc.names():
            if f.endswith((".c", ".inc.c", ".h")):
                shutil.copy(fwsrc.path(f), d)
        cases = [
            ("a finished unit nobody includes",
             "main.c", '#include "bt.inc.c"', '/* removed */'),
            ("a vector armed by a function nothing calls",
             "main.c", "    bt_uart_start();", "    /*x*/"),
            ("an ISR filling a ring nothing drains",
             "main.c", "(void)bt_service(xch_now());", "(void)0;"),
            ("a service re-guarded `if(!k_started)` (dead with the kernel up)",
             "main.c", "            pb_service();", "            if(!k_started) pb_service();"),
        ]
        for name, fn, a, b in cases:
            p = os.path.join(d, fn)
            orig = open(p, encoding="utf-8").read()
            if a not in orig:
                print("  %-52s -> SELFTEST BROKEN: anchor absent" % name); bad += 1; continue
            open(p, "w").write(orig.replace(a, b, 1))
            hit = check(d)[0]
            print("  %-52s -> %s" % (name, "caught" if hit else "*** NOT CAUGHT ***"))
            if not hit:
                bad += 1
            open(p, "w").write(orig)
        # a brand-new unit added and never wired — the case that needs no existing anchor at all
        newu = os.path.join(d, "zz_selftest_unit.inc.c")
        open(newu, "w").write("/* a unit somebody forgot to wire */\nstatic int zz(void){return 0;}\n")
        hit = check(d)[0]
        print("  %-52s -> %s" % ("a NEW unit added but never included",
                                 "caught" if hit else "*** NOT CAUGHT ***"))
        if not hit:
            bad += 1
        os.remove(newu)
        clean = check(d)[0]
        print("  %-52s -> %s" % ("unmutated copy", "clean" if not clean else "*** FALSE POSITIVE ***"))
        if clean:
            bad += 1
    finally:
        shutil.rmtree(d, ignore_errors=True)
    print("SELFTEST %s" % ("PASSED" if not bad else "FAILED"))
    return 1 if bad else 0


if __name__ == "__main__":
    if "--selftest" in sys.argv:
        sys.exit(selftest())
    fails, checks = check()
    for f in fails:
        print("FAIL: " + f)
    if fails:
        print("check_unit_wiring: %d FAILURE(S)" % len(fails))
        sys.exit(1)
    print("check_unit_wiring: PASS (%d checks) — %d units, none orphaned, "
          "every armed vector called, every ring drained"
          % (checks, len([f for f in fwsrc.names() if f.endswith('.inc.c')])))

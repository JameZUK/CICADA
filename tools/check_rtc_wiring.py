#!/usr/bin/env python3
"""check_rtc_wiring — the RTC must be STARTED at boot, and only ONE writer may bypass the residue.

The frequency-hop schedule is a function of rtc_read() — the RTC IS the shared state — so the clock the entire hop
design rests on must be started by the boot path. An rtc_init() reached only from the `rtc init` console command starts
it by hand or not at all.

That defect is INVISIBLE TO TESTS, and invisible in the worst possible direction: a STOPPED RTC reads the SAME CONSTANT
on both radios, so the two hop schedules agree PERFECTLY. FH passes on the bench (where a recipe sets both clocks by
hand) and is broken anywhere the clocks have to track real time. Nothing about "a call worked" can distinguish the two.
So the check cannot be a test; it has to be structural. This gate asserts that the wiring exists.

WHAT IT ENFORCES
  1. main() calls rtc_boot()          -- the clock is started without an operator.
  2. main() calls gps_uart_start()    -- the discipline source's port is opened.
  3. gps_service() is called somewhere -- an ISR filling a ring nobody drains is worse than no ISR.
  4. rtc_set_hw() is called ONLY by rtc_set() and rtc_adjust_ms(). It deliberately does NOT touch the sub-second
     residue, which is exactly right for those two and silently wrong for anyone else: a third caller would move the
     seconds and leave the residue describing the old phase.
  7. rtc_adjust_ms() reads, writes CNT and updates the residue inside ONE masked section.
  8. a CNT write that did not happen leaves the residue alone (rtc_set_hw returns it, adjust checks it), and the reader
     rtc_fine() takes the hardware read and the residue as ONE masked snapshot. The absolute rtc_set() too: one masked
     step, residue cleared only after CNT landed, verdict returned.
  5. RTC_CNTH/CNTL/DIVH/DIVL are read only through the accessors in rtc_hop.inc.c, with ONE allowed exception
     (misc_cmds.inc.c's rate check, which must read the counter raw to measure the prescaler that the write-only PSC
     register cannot be asked about directly).

WHAT IT DELIBERATELY IGNORES
  Comments and strings -- describing this bug must not trip the gate that guards it.
"""
import os, re, sys
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)

MON = fwsrc.MON
MON = os.path.normpath(MON)

# raw-register reads outside the accessors are allowed only here, and only for this reason
RAW_ALLOW = {"misc_cmds.inc.c", "rtc_hop.inc.c"}

def strip(src):
    """Remove /*...*/, //... and string literals so only CODE is matched."""
    src = re.sub(r"/\*.*?\*/", " ", src, flags=re.S)
    src = re.sub(r"//[^\n]*", " ", src)
    src = re.sub(r'"(?:\\.|[^"\\])*"', '""', src)
    return src

def read(name, root=None):
    with open(fwsrc.path(name, root), encoding="utf-8") as f:
        return f.read()

def main_body(src):
    """The text of main() -- from `int main(` to the end of file is enough; we only search forward."""
    m = re.search(r"\bint\s+main\s*\(", src)
    if not m:
        return None
    return src[m.start():]

def check(root=None):
    fails, checks = [], 0
    mainsrc = strip(read("main.c", root))
    body = main_body(mainsrc)
    if body is None:
        return ["main.c: could not find main() -- the gate cannot verify anything"], 0

    # 1/2 -- boot wiring
    for fn, why in (("rtc_boot",       "the RTC is never started; a stopped clock reads a constant "
                                       "that two radios agree on perfectly"),
                    ("gps_uart_start", "the GPS port is never opened, so nothing can discipline the "
                                       "clock")):
        checks += 1
        if not re.search(r"\b%s\s*\(" % fn, body):
            fails.append("main() never calls %s() -- %s" % (fn, why))

    # 2b -- an ANALOG boot applies the operator's saved squelch after prefs_load restored it
    checks += 1
    # The FM boot is the DMR boot
    # arm + the warm switch: main() queues it (g_boot_arm_to_fm = 1) AFTER prefs_load, and the switch's channel apply
    # fm_s_rx_entry runs rf_ana_rx_entry (stock's whole analog receive entry), which ends in the squelch write. So the
    # saved level reaches the chip through that chain — the call may be either, and when it is the entry, the entry
    # itself must still contain rf_apply_squelch(); check_analog_stock checks the arm -> radio_mode_entry(MODE_ANALOG)
    # link.
    i_p = body.find("prefs_load()")
    i_s = body.find("g_boot_arm_to_fm = 1;")
    fmsrc = strip(read("mode_fm.inc.c", root))
    rf = strip(read("rf.inc.c", root))
    fsr = re.search(r"static\s+void\s+fm_s_rx_entry\s*\(void\)\s*\{([^}]*)\}", fmsrc)
    m = re.search(r"static\s+void\s+rf_ana_rx_entry\s*\([^)]*\)\s*\{(.*?)\n\}", rf, re.S)
    if i_p < 0 or i_s < 0 or i_s < i_p:
        fails.append("main() does not queue the FM boot's switch (g_boot_arm_to_fm = 1) after prefs_load() -- the saved "
                     "squelch is not applied on an analog boot")
    elif not fsr or "rf_ana_rx_entry(" not in fsr.group(1):
        fails.append("fm_s_rx_entry no longer runs rf_ana_rx_entry -- the FM boot's warm switch applies no squelch")
    elif not m or "rf_apply_squelch(" not in m.group(1):
        fails.append("rf_ana_rx_entry() no longer writes the squelch (rf_apply_squelch) -- the saved level is not applied "
                     "after boot")
    # 3 -- the ring must be drained
    checks += 1
    if not re.search(r"\bgps_service\s*\(", mainsrc):
        fails.append("nothing calls gps_service() -- USART1's ISR would fill a ring that is never "
                     "drained, which counts dropped bytes forever and parses nothing")

    # 4 -- rtc_set_hw has exactly two legitimate callers
    checks += 1
    rtc = strip(read("rtc_hop.inc.c", root))
    callers = set()
    cur = None
    for line in rtc.splitlines():
        m = re.match(r"\s*static\s+[\w\s\*]+?\b(\w+)\s*\(", line)
        if m:
            cur = m.group(1)
        if re.search(r"\brtc_set_hw\s*\(", line) and cur and cur != "rtc_set_hw":
            callers.add(cur)
    allowed = {"rtc_set", "rtc_adjust_ms"}
    extra = callers - allowed
    if extra:
        fails.append("rtc_set_hw() is called by %s -- it BYPASSES the sub-second residue on purpose, "
                     "so only rtc_set() and rtc_adjust_ms() may use it; any other caller leaves "
                     "g_rtc_sub_off describing a phase that no longer exists"
                     % ", ".join(sorted(extra)))
    missing = allowed - callers
    if missing:
        fails.append("rtc_set_hw() is NOT called by %s -- the chokepoint has been bypassed or renamed"
                     % ", ".join(sorted(missing)))

    # 6 -- the control counter starts ABOVE the last one used before a reboot (no CTR keystream reuse)
    checks += 1
    # the counter lives in ctl_seq.inc.c (included by rtc_hop.inc.c at the same place)
    cs = strip(read("ctl_seq.inc.c", root))
    m = re.search(r"static uint32_t ctl_next_seq\(void\)\s*\{(.*?)\n\}", cs, re.S)
    b = m.group(1) if m else ""
    # the floor read is in ctl_seq_load() (ctl_seq_exhausted reads it too): follow the helper, and require the helper
    # itself to read the floor.
    ld = re.search(r"static void ctl_seq_load\(void\)\s*\{(.*?)\n\}", cs, re.S)
    if ld and "ctl_seq_floor_read()" in ld.group(1):
        b = b.replace("ctl_seq_load();", "ctl_seq_floor_read();", 1)
    i_r, i_n, i_w = b.find("ctl_seq_floor_read()"), b.find("aesfh_ctrl_counter_next("), b.find("ctl_seq_floor_write(g_ctl_seq)")
    if not m or i_r < 0 or i_n < 0 or i_w < 0 or not (i_r < i_n < i_w):
        fails.append("ctl_seq.inc.c: ctl_next_seq() does not restore the persisted counter floor before advancing and "
                     "persist the new counter after it -- after a reboot the control CTR counter falls back to the "
                     "clock and a counter used before the reboot is reused: the same keystream twice")
    # 7 -- a correction is ONE masked step: read -> plan -> CNT write -> residue, no reader in between
    checks += 1
    m = re.search(r"static int rtc_adjust_ms\(int32_t delta_ms\)\s*\{(.*?)\n\}", rtc, re.S)
    b = m.group(1) if m else ""
    i_m, i_r, i_w, i_o, i_u = (b.find("mon_irq_save()"), b.find("rtc_hw_fine("), b.find("rtc_set_hw(cnt)"),
                               b.find("g_rtc_sub_off = res"), b.rfind("mon_irq_restore(pm)"))
    if not m or min(i_m, i_r, i_w, i_o, i_u) < 0 or not (i_m < i_r < i_w < i_o < i_u):
        fails.append("rtc_hop.inc.c: rtc_adjust_ms() does not read, write CNT and update the residue inside ONE masked "
                     "section -- a service-thread read between the CNT write and the residue update sees the new "
                     "seconds with the old residue (up to +-999 ms), and a preemption makes the step land short")
    # 8 -- a failed CNT write is not a correction; the reader's snapshot is atomic too
    checks += 1
    if not re.search(r"static int rtc_set_hw\(uint32_t sec\)", rtc) or "if (!rtc_set_hw(cnt)) { mon_irq_restore(pm); return 0; }" not in b:
        fails.append("rtc_hop.inc.c: rtc_adjust_ms() applies the new residue when the CNT write did not happen "
                     "(rtc_set_hw must return it, and adjust must return 0) -- the clock then holds the OLD seconds "
                     "with the NEW residue, reported as applied")
    # every refusal inside the masked step is captured (R-C2): the fine read and the plan must not return 0 with nothing
    # recorded (rtc_set_hw notes its own)
    for tok in ("if (!rtc_hw_fine(&s, &m)) { mon_irq_restore(pm); fault_note(E_RTC_WRITE,",
                "&cnt, &res)) { mon_irq_restore(pm); fault_note(E_RTC_WRITE,"):
        if tok not in b:
            fails.append("rtc_hop.inc.c: rtc_adjust_ms() refuses inside the masked step without a fault_note — the caller's "
                         "\"NOT applied\" is the only trace")
            break
    m = re.search(r"static int rtc_set\(uint32_t sec\)\s*\{(.*?)\n\}", rtc, re.S)
    sb = m.group(1) if m else ""
    i_m, i_w, i_o, i_u = (sb.find("mon_irq_save()"), sb.find("if (!rtc_set_hw(sec)) { mon_irq_restore(pm); return 0; }"),
                          sb.find("g_rtc_sub_off = 0"), sb.rfind("mon_irq_restore(pm)"))
    if not m or min(i_m, i_w, i_o, i_u) < 0 or not (i_m < i_w < i_o < i_u):
        fails.append("rtc_hop.inc.c: rtc_set() must write CNT and clear the residue inside ONE masked section, clearing "
                     "it only when CNT landed, and return that verdict -- a failed set stepped the clock by minus the "
                     "residue while every caller reported success; a reader in between saw old seconds + zero residue")
    # both masked writers refuse BEFORE masking when the previous write never completed (a stopped RTC): going on masked
    # spins the full RTC_SYNC_WAIT_US with interrupts off for a write already known to fail
    for fname in ("rtc_set", "rtc_adjust_ms"):
        mw = re.search(r"static int %s\([^)]*\)\s*\{(.*?)\n\}" % fname, rtc, re.S)
        wb = mw.group(1) if mw else ""
        g, mk = wb.find("if (!rtc_wait_lwoff()) { fault_note(E_RTC_WRITE, 0, 0, 1); return 0; }"), wb.find("mon_irq_save()")
        if not mw or g < 0 or mk < 0 or g > mk:
            fails.append("rtc_hop.inc.c: %s() goes on into its masked section after the unmasked pre-wait failed — on a "
                         "stopped RTC it spins %s with interrupts off for a write that cannot land"
                         % (fname, "RTC_SYNC_WAIT_US"))
    m = re.search(r"static int rtc_fine\(uint32_t \*sec, uint16_t \*ms\)\s*\{(.*?)\n\}", rtc, re.S)
    fb = m.group(1) if m else ""
    i_m, i_h, i_o, i_u = fb.find("mon_irq_save()"), fb.find("rtc_hw_fine("), fb.find("= g_rtc_sub_off"), fb.rfind("mon_irq_restore(pm)")
    if not m or min(i_m, i_h, i_o, i_u) < 0 or not (i_m < i_h < i_o < i_u):
        fails.append("rtc_hop.inc.c: rtc_fine() does not take the hardware read and g_rtc_sub_off as ONE masked snapshot "
                     "-- a reader preempted between them by rtc_adjust_ms mixes old seconds with the new residue")
    # 5 -- raw register reads stay behind the accessors
    checks += 1
    for fn in fwsrc.names(root):
        if not (fn.endswith(".inc.c") or fn == "main.c") or fn in RAW_ALLOW:
            continue
        src = strip(read(fn, root))
        for i, line in enumerate(src.splitlines(), 1):
            if re.search(r"\bRTC_(CNTH|CNTL|DIVH|DIVL)\b", line):
                fails.append("%s:%d reads the RTC registers directly -- go through rtc_read() / "
                             "rtc_fine() so the software residue is applied and there is ONE clock"
                             % (fn, i))
    return fails, checks

def selftest():
    """Prove it by REMOVING each piece of wiring, on a COPY of the tree.

    The proof has to be runnable or it is prose: a gate whose only "selftest" is the word in a comment would be counted
    as proven by a containment test and exit 0 when run with the argument (audit_gates checks for dispatch, not
    mention)."""
    import shutil, tempfile
    d = tempfile.mkdtemp(prefix="rtcwiring")
    bad = 0
    try:
        for f in fwsrc.names():
            if f.endswith((".c", ".inc.c", ".h")):
                shutil.copy(fwsrc.path(f), d)
        cases = [
            # (name, file, old, new) — each is the defect the corresponding check exists for
            ("itself: boot no longer starts the RTC",
             "main.c", "int rs = rtc_boot();", "int rs = 1;"),
            ("the GPS port is never opened",
             "main.c", "\n    gps_uart_start();", "\n    /*x*/"),
            ("the ISR fills a ring nothing drains",
             "main.c", "(void)gps_service(rtc_read(), tone_busy_blocked());", "(void)0;"),
            ("a third rtc_set_hw caller bypasses the sub-second residue",
             "rtc_hop.inc.c", "static void rtc_res_save(uint16_t res){",
             "static void rtc_sneaky(uint32_t s){ (void)rtc_set_hw(s); }\nstatic void rtc_res_save(uint16_t res){"),
            ("a refused fine read is not recorded",
             "rtc_hop.inc.c", "{ mon_irq_restore(pm); fault_note(E_RTC_WRITE, 0, 0, 2); return 0; }", "{ mon_irq_restore(pm); return 0; }"),
            ("a refused plan is not recorded",
             "rtc_hop.inc.c", "{ mon_irq_restore(pm); fault_note(E_RTC_WRITE, 0, 0, 3); return 0; }", "{ mon_irq_restore(pm); return 0; }"),
            ("a failed absolute set still clears the residue",
             "rtc_hop.inc.c", "    if (!rtc_set_hw(sec)) { mon_irq_restore(pm); return 0; }   /* E_RTC_WRITE",
             "    (void)rtc_set_hw(sec);   /* E_RTC_WRITE"),
            ("the absolute set clears the residue outside the mask",
             "rtc_hop.inc.c", "    g_rtc_sub_off = 0; rtc_res_save(0);\n    mon_irq_restore(pm);\n    return 1;",
             "    mon_irq_restore(pm);\n    g_rtc_sub_off = 0; rtc_res_save(0);\n    return 1;"),
            ("a masked write ignores the pre-wait's verdict",
             "rtc_hop.inc.c", "    if (!rtc_wait_lwoff()) { fault_note(E_RTC_WRITE, 0, 0, 1); return 0; }\n    uint32_t pm = mon_irq_save();",
             "    (void)rtc_wait_lwoff();\n    uint32_t pm = mon_irq_save();"),
            ("a failed CNT write still applies the residue",
             "rtc_hop.inc.c", "    if (!rtc_set_hw(cnt)) { mon_irq_restore(pm); return 0; }", "    (void)rtc_set_hw(cnt);"),
            ("the reader takes the residue outside the mask",
             "rtc_hop.inc.c", "    uint16_t off = g_rtc_sub_off;\n    mon_irq_restore(pm);", "    mon_irq_restore(pm);\n    uint16_t off = g_rtc_sub_off;"),
            ("an analog boot keeps the default squelch (the FM boot never queues its switch)",
             "main.c", "        g_boot_arm_to_fm = 1;\n", ""),
            ("the FM boot's switch applies no receive entry",
             "mode_fm.inc.c", "static void fm_s_rx_entry(void){ rf_ana_rx_entry(g_cur_khz); }", "static void fm_s_rx_entry(void){ }"),
            ("the analog receive entry stops writing the squelch",
             "rf.inc.c", "    rf_apply_squelch(khz);", "    /* squelch dropped */"),
            ("the counter floor is not restored after a reboot",
             "ctl_seq.inc.c", "uint32_t f = ctl_seq_floor_read();", "uint32_t f = 0u;"),
            ("the counter is not persisted",
             "ctl_seq.inc.c", "    if (!g_ctl_seq_hold) ctl_seq_floor_write(g_ctl_seq);", ""),
            ("the residue is updated after the mask is dropped",
             "rtc_hop.inc.c", "    g_rtc_sub_off = res; rtc_res_save(res);\n    mon_irq_restore(pm);\n",
             "    mon_irq_restore(pm);\n    g_rtc_sub_off = res; rtc_res_save(res);\n"),
            ("the read is taken before the mask",
             "rtc_hop.inc.c", "    uint32_t pm = mon_irq_save();\n    if (!rtc_hw_fine(&s, &m)) { mon_irq_restore(pm); fault_note(E_RTC_WRITE, 0, 0, 2); return 0; }",
             "    if (!rtc_hw_fine(&s, &m)) return 0;\n    uint32_t pm = mon_irq_save();"),
            ("a raw RTC_CNTH read outside the accessors",
             "voice.inc.c", "#define MON_UNIT_VOICE 1",
             "#define MON_UNIT_VOICE 1\nstatic uint32_t stray(void){ return RTC_CNTH; }"),
        ]
        for name, fn, a, b in cases:
            p = os.path.join(d, fn)
            orig = open(p, encoding="utf-8").read()
            if a not in orig:
                print("  %-52s -> SELFTEST BROKEN: anchor absent in %s" % (name, fn)); bad += 1; continue
            open(p, "w").write(orig.replace(a, b, 1))
            hit = check(d)[0]
            print("  %-52s -> %s" % (name, "caught" if hit else "*** NOT CAUGHT ***"))
            if not hit:
                bad += 1
            open(p, "w").write(orig)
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
        print("check_rtc_wiring: %d FAILURE(S)" % len(fails))
        sys.exit(1)
    print("check_rtc_wiring: PASS (%d checks) -- RTC started at boot, GPS drained, "
          "one hardware writer" % checks)

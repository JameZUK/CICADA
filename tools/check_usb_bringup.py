#!/usr/bin/env python3
"""check_usb_bringup — USB must be SERVICED whenever it is up, not only when the console is on it.

THE TRAP. g_io_usb means "the CONSOLE is on USB", and the callback that sets it — usb_present_changed() — is invoked
FROM usb_cdc_poll(). A pump gated `if(g_io_usb) usb_cdc_poll();` can therefore only ever adopt USB if it has already
been adopted:

    boot with the cable out -> g_io_usb = 0 -> the tick never polls -> plugging in later
    can never complete enumeration, for the rest of that boot.

Keying by hand REQUIRES the cable out (the mic and speaker are disabled while USB is connected, so `ptt arm` says to
unplug), so a radio rebooted in that state never comes back on USB — while the host, seeing PE2 asserted by
usb_cdc_init(), logs "device descriptor read/64, error -71" because nothing is answering. It looks like dead hardware or
a bad cable.

THE INVARIANT THIS GATE HOLDS, and why the compiler cannot:
  1. usb_cdc_init() is called ONLY through usb_cdc_bringup(), which is the single place that sets g_usb_ready. With the
     flag set by hand at several call sites, the next one is where it is forgotten, and the symptom of forgetting is a
     radio that never enumerates again.
  2. The SysTick polls gate on g_usb_ready, never on g_io_usb. Re-conflating "is it up" with "is the console on it"
     restores the circular dependency exactly.

Order-only prerequisite of the build, like the other gates.
Prove it: `python3 check_usb_bringup.py --selftest`.
"""
import os
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
MON = fwsrc.MON
HELPER = "usb_cdc_bringup"
POLL_PUMP_FILES = ("kernel.inc.c",)   # the SysTick fallback pump lives here


def strip_comments(src):
    """Comments describe the bug; they must not be mistaken for it (see check_fault_codes)."""
    out, i, n = [], 0, len(src)
    while i < n:
        c = src[i]
        if c in '"\'':
            q = c
            out.append(c)
            i += 1
            while i < n:
                if src[i] == "\\":
                    out.append(" ")
                    i += 2
                    continue
                out.append(src[i])
                if src[i] == q:
                    i += 1
                    break
                i += 1
            continue
        if c == "/" and i + 1 < n and src[i + 1] == "*":
            i += 2
            while i + 1 < n and not (src[i] == "*" and src[i + 1] == "/"):
                out.append("\n" if src[i] == "\n" else " ")
                i += 1
            i += 2
            continue
        if c == "/" and i + 1 < n and src[i + 1] == "/":
            while i < n and src[i] != "\n":
                i += 1
            continue
        out.append(c)
        i += 1
    return "".join(out)


def check(mon):
    bad, files = [], []
    for fn in fwsrc.names(mon):
        if fn.endswith((".inc.c", ".c")) and fn != "usb_cdc.c":
            files.append(fn)
    helper_def = None
    for fn in files:
        src = strip_comments(open(fwsrc.path(fn, mon), errors="replace").read())
        # Note: THE EXEMPTION MUST BE THE HELPER'S OWN BODY, NOT "the helper is mentioned nearby". A look-back window
        # for the name reaches the helper's definition in a small file, so a genuinely illegal call a few lines below it
        # would be EXCUSED (the selftest's "direct init" case). Brace-match the definition instead, so the exemption is
        # exactly one span and cannot stretch.
        body = None
        hm = re.search(r"\b" + HELPER + r"\s*\([^)]*\)\s*\{", src)
        if hm:
            depth, i = 0, hm.end() - 1
            while i < len(src):
                if src[i] == "{":
                    depth += 1
                elif src[i] == "}":
                    depth -= 1
                    if depth == 0:
                        break
                i += 1
            body = (hm.start(), i)
            helper_def = "%s:%d" % (fn, src[:hm.start()].count("\n") + 1)
        for m in re.finditer(r"\busb_cdc_init\s*\(", src):
            line = src[:m.start()].count("\n") + 1
            if body and body[0] <= m.start() <= body[1]:
                continue
            bad.append("%s:%d calls usb_cdc_init() directly — use %s(), which is what sets "
                       "g_usb_ready; without it the tick never pumps USB and the radio can never "
                       "enumerate after a boot with the cable out" % (fn, line, HELPER))
        # WIDE, NOT ONE SPELLING. `if(g_io_usb){ usb_cdc_poll(); ... }` (a brace, hpi_poll_gap's shape) and
        # `if(g_io_usb && <time>)` (a compound condition, rf_msdelay's) are the SAME circular dependency as the adjacent
        # `if(g_io_usb) usb_cdc_poll(`, and a gate that only recognises the one spelling it was born from is barely a
        # gate. So: find every `if (...)` whose condition mentions g_io_usb, take the span it guards (a braced block, or
        # the single statement up to the next `;`), and fail if a usb_cdc_poll() is anywhere inside it.
        # SCOPED TO THE FALLBACK PUMP. The peripheral is serviced by USBD_LP_CAN0_RX0_IRQHandler (checked below, and
        # that is the real invariant), so the other polls only keep the CONSOLE ring drained, and "is the console on
        # USB" is the correct question for them. The SysTick pumps stay under this rule because they are the fallback if
        # the interrupt is ever lost.
        for m in (re.finditer(r"\bif\s*\(", src) if fn in POLL_PUMP_FILES else []):
            depth, i = 0, m.end() - 1
            while i < len(src):                      # brace-match the CONDITION's parens
                if src[i] == "(":
                    depth += 1
                elif src[i] == ")":
                    depth -= 1
                    if depth == 0:
                        break
                i += 1
            cond = src[m.end():i]
            if "g_io_usb" not in cond:
                continue
            j = i + 1
            while j < len(src) and src[j] in " \t\n\r":
                j += 1
            if j < len(src) and src[j] == "{":        # guarded span = the braced block
                depth, k = 0, j
                while k < len(src):
                    if src[k] == "{":
                        depth += 1
                    elif src[k] == "}":
                        depth -= 1
                        if depth == 0:
                            break
                    k += 1
                span = src[j:k]
            else:                                     # ...or the single statement
                k = src.find(";", j)
                span = src[j:k if k > 0 else len(src)]
            if "usb_cdc_poll" in span:
                line = src[:m.start()].count("\n") + 1
                bad.append("%s:%d gates usb_cdc_poll() on g_io_usb (\"console is on USB\") — that is "
                           "the circular dependency: only usb_cdc_poll() can set g_io_usb, so a radio "
                           "booted with the cable out can never enumerate. Gate on g_usb_ready."
                           % (fn, line))
    if helper_def is None:
        bad.append("%s() is gone — the single bring-up path is what keeps g_usb_ready honest" % HELPER)
    # THE INTERRUPT IS THE GUARANTEE, so it is what this gate must hold. Stock services USB from IRQ20. With the USB
    # vectors on Default_Handler (`b .`) the only pump is SysTick — which the cpsid-atomic SCT HPI strobes defer — so a
    # radio booted with the cable out never enumerates. Losing any one of these three lines silently restores that bug.
    u = fwsrc.path("usb_cdc.c", mon)
    if os.path.exists(u):
        usrc = strip_comments(open(u, errors="replace").read())
        if "USBD_LP_CAN0_RX0_IRQHandler" not in usrc:
            bad.append("usb_cdc.c does not define USBD_LP_CAN0_RX0_IRQHandler — the vector falls back to "
                       "Default_Handler (`b .`) and USB is polled-only again, which is the cable-out bug")
        if not re.search(r"USB_CNTR\s*=\s*[^;]*CNTR_CTRM", usrc):
            bad.append("usb_cdc.c never enables the CNTR interrupt masks — the handler exists but the "
                       "peripheral will never raise the interrupt")
        # a control WRITE (SET_LINE_CODING) is closed with an IN ZLP after its data stage, and only that one
        m = re.search(r"static void ep0_out_done\(void\)\{(.*?)\n\}", usrc, re.S)
        if not m or not re.search(r"if\(g_lc_pending\)\{[^}]*ep0_send_zlp\(\);", m.group(1)) \
                or not re.search(r"case 0x20:[^;]*g_lc_pending = 1u;", usrc):
            bad.append("usb_cdc.c: the SET_LINE_CODING data stage is not closed with an IN zero-length status packet "
                       "(ep0_out_done / g_lc_pending) — the host's port-open waits out its control timeout")
        if not re.search(r"0xE000E100u?\s*\)\s*=\s*\(?\s*1u?\s*<<\s*20", usrc):
            bad.append("usb_cdc.c never enables NVIC IRQ20 — masks set, vector present, interrupt still "
                       "disabled at the controller")
    # EVERY ISR THIS FIRMWARE DEFINES MUST CLEAR ITS SOURCE. An enabled-but-uncleared interrupt is a storm — a radio
    # dead until the battery comes out — and it is the failure mode that makes the event-driven model dangerous. Cheap,
    # blunt, and it cannot be forgotten: an EXTI handler must write EXTI_PD, a USB handler must reach usb_cdc_poll
    # (which clears ISTR and drains CTR).
    # Note: files + usb_cdc.c: the main loop above EXCLUDES usb_cdc.c (it is the USB driver, so the g_io_usb poll rule
    # cannot apply to it) — but the USB ISRs LIVE there, so scanning only `files` would make the USB leg of this check
    # dead code.
    for fn in files + ["usb_cdc.c"]:
        fp = fwsrc.path(fn, mon)
        if not os.path.exists(fp):
            continue
        src = strip_comments(open(fp, errors="replace").read())
        for m in re.finditer(r"\bvoid\s+(\w+_IRQHandler)\s*\(void\)\s*\{", src):
            name = m.group(1)
            depth, i = 0, m.end() - 1
            while i < len(src):
                if src[i] == "{":
                    depth += 1
                elif src[i] == "}":
                    depth -= 1
                    if depth == 0:
                        break
                i += 1
            body = src[m.end():i]
            if name.startswith("EXTI"):
                if "EXTI_PD" not in body:
                    bad.append("%s: %s never writes EXTI_PD — an EXTI source that is enabled but not "
                               "cleared re-enters forever (storm)" % (fn, name))
            elif "USB" in name:
                if "usb_cdc_poll" not in body:
                    bad.append("%s: %s does not call usb_cdc_poll() — nothing clears ISTR/CTR (storm)"
                               % (fn, name))
    # NVIC-ENABLED BUT NEVER UNMASKED = a silently dead interrupt: the line configured, the vector installed, the IRQ
    # enabled, but EXTI_INTEN never written — the ISR never runs, a backstop poll hides it, and every outward sign says
    # it works (only an ISR-entry counter shows it). A file that enables an EXTI IRQ in the NVIC must also unmask the
    # line.
    EXTI_IRQS = {6: "EXTI0", 7: "EXTI1", 8: "EXTI2", 9: "EXTI3", 10: "EXTI4", 23: "EXTI5_9", 40: "EXTI10_15"}
    for fn in files:
        fp = fwsrc.path(fn, mon)
        if not os.path.exists(fp):
            continue
        src = strip_comments(open(fp, errors="replace").read())
        for m in re.finditer(r"NVIC_ISER0\s*=\s*\(?\s*1u?\s*<<\s*(\d+)", src):
            irq = int(m.group(1))
            if irq in EXTI_IRQS and "EXTI_INTEN" not in src:
                bad.append("%s: enables %s (IRQ%d) in the NVIC but never writes EXTI_INTEN — the line "
                           "stays MASKED and the handler never runs. A backstop poll will hide this."
                           % (fn, EXTI_IRQS[irq], irq))
    return bad


def main():
    if not os.path.isdir(MON):
        print("check_usb_bringup: monitor sources absent — skipping")
        return 0
    bad = check(MON)
    if bad:
        print("check_usb_bringup: FAILED")
        for b in bad:
            print("    %s" % b)
        return 1
    print("usb bring-up: single path intact; USB interrupt wired (handler + CNTR masks + NVIC); "
          "SysTick fallback pumps gate on g_usb_ready")
    return 0


def _selftest_irq():
    """The interrupt legs are checked against the REAL usb_cdc.c, so prove them by removing each."""
    u = fwsrc.path("usb_cdc.c")
    if not os.path.exists(u):
        return 0
    src = open(u, errors="replace").read()
    legs = [("handler removed",   src.replace("USBD_LP_CAN0_RX0_IRQHandler", "SomeOtherHandler")),
            ("CNTR masks removed", src.replace("USB_CNTR = CNTR_CTRM", "USB_CNTR = 0; /*")),
            ("NVIC enable removed", src.replace("REG(0xE000E100u) = (1u << 20);", "")),
            ("no status ZLP", src.replace(" ep0_send_zlp(); }\n    set_stat_rx(0, STAT_VALID);\n}", " }\n    set_stat_rx(0, STAT_VALID);\n}"))]
    bad = 0
    for why, mutated in legs:
        if mutated == src:
            print("  %-24s -> SELFTEST BROKEN: anchor moved" % why); bad += 1; continue
        import tempfile, shutil
        d = tempfile.mkdtemp(prefix="usbirq")
        try:
            for fn in fwsrc.names():
                if fn.endswith((".inc.c", ".c")):
                    shutil.copy(fwsrc.path(fn), d)
            open(os.path.join(d, "usb_cdc.c"), "w").write(mutated)
            hit = [b for b in check(d) if "usb_cdc.c" in b]
            print("  %-24s -> %s" % (why, "caught" if hit else "*** NOT CAUGHT ***"))
            if not hit:
                bad += 1
        finally:
            shutil.rmtree(d, ignore_errors=True)
    return bad


def selftest():
    import shutil
    import tempfile
    d = tempfile.mkdtemp(prefix="usbgate")
    ok = True
    try:
        good = ('static inline void usb_cdc_bringup(void){ usb_cdc_init(); g_usb_ready = 1; }\n'
                'void t(void){ if(g_usb_ready) usb_cdc_poll(); }\n'
                'void b(void){ usb_cdc_bringup(); }\n')
        cases = [
            # the two shapes a narrow rule lets through — regression cases, not inventions
            ("braced g_io_usb gate (hpi_poll_gap)",
             good + 'static inline void g(void){ if(g_io_usb){ usb_cdc_poll(); evt_drain(); } }\n', True),
            ("compound g_io_usb gate (rf_msdelay)",
             good + 'void h(void){ if(g_io_usb && (t - last) >= X){ usb_cdc_poll(); last = t; } }\n', True),
            ("clean", good, 0),
            ("direct init", good + 'void x(void){ usb_cdc_init(); }\n', 1),
            ("re-conflated poll", good + 'void y(void){ if(g_io_usb) usb_cdc_poll(); }\n', 1),
            ("helper deleted",
             'void t(void){ if(g_usb_ready) usb_cdc_poll(); }\n', 1),
            ("comment mentions it",
             good + '/* usb_cdc_init() is called only via the helper; if(g_io_usb) usb_cdc_poll() was the bug */\n', 0),
        ]
        for what, src, want in cases:
            # kernel.inc.c: the poll rule is scoped to the FALLBACK PUMP, so the fixture must
            # live where that pump lives or the cases silently stop testing anything.
            open(os.path.join(d, "kernel.inc.c"), "w").write(src)
            bad = check(d)
            got = 1 if bad else 0
            mark = "ok" if got == want else "<<< WRONG"
            print("  %-20s -> %s  %s" % (what, (bad[0][:52] if bad else "clean"), mark))
            ok &= (got == want)
    finally:
        shutil.rmtree(d, ignore_errors=True)
    print("SELFTEST", "PASSED" if ok else "FAILED")
    return (0 if ok else 1) + _selftest_irq()


if __name__ == "__main__":
    sys.exit(selftest() if "--selftest" in sys.argv else main())

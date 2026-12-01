#!/usr/bin/env python3
"""check_usb_spin — usb_cdc_putc's back-pressure spin must be bounded IN TIME, and small.

    while (nh==tx_t){ ... if(++spin>200000){ g_tx_stalled=1; return; } }

Two properties combine badly in a spin like this. A bound that is an ITERATION COUNT waits for a time that depends on
CPU and bus speed — unknown, and long. And the stall latch it sets is cleared by bulk_in_done() on ANY completed IN
transfer, so a host that reads sporadically — or just the kernel draining one buffer as a tool exits — RE-ARMS the
whole spin for the next byte. Boot prints heavily, so it re-arms over and over: the radio sits enumerated, watchdog fed
(the loop kicks it), and never reaches wait_key (393 re-enumerations in one afternoon, and remote access to the radio
lost). A count is a guess about speed; a deadline is not (the same class as a poll-count PLL bound).

WHAT IT CHECKS
  1. the spin has a DWT DEADLINE (reads CYCCNT at 0xE0001004 and compares an elapsed delta);
  2. it ALSO keeps an iteration cap — DWT CYCCNT is 0 before it is enabled, so a deadline alone could
     spin forever that early. Belt and braces, deliberately;
  3. that cap is <= 50000, i.e. far below 200000;
  4. CPU_HCLK_HZ_LOCAL matches mon.h's CPU_HCLK_HZ — usb_cdc.c is compiled separately and cannot
     include mon.h, so its copy is a MIRROR and mirrors drift.

Prove it: `--selftest`. Order-only prerequisite of the build.
"""
import os
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
MON = fwsrc.MON
USB = fwsrc.path("usb_cdc.c")
MONH = fwsrc.path("mon.h")
MAX_ITERS = 50000


def spin_body(text):
    m = re.search(r"while \(nh==tx_t\)\{(.*?)\n        \}", text, re.S)
    if m:
        return m.group(1)
    m = re.search(r"while \(nh==tx_t\)\{(.*?)\}", text, re.S)
    return m.group(1) if m else None


def check(usb, monh):
    bad = []
    body = spin_body(usb)
    if body is None:
        bad.append("the usb_cdc_putc back-pressure spin was not found — it may have been rewritten; "
                   "re-verify it is bounded before removing this gate.")
        return bad

    if "DWT_CYCCNT_LOCAL" not in body:
        bad.append("the spin has NO DWT DEADLINE (no DWT_CYCCNT read). An iteration count is a guess "
                   "about CPU and bus speed — this exact loop cost us remote access to a radio for an "
                   "afternoon, 393 re-enumerations.")
    # usb_cdc.c keeps its OWN constants and must NOT include mon.h. mon.h owns DWT_CYCCNT, but it ALSO defines REG /
    # RCU_CFG0 / RCU_APB1EN / RCU_APB2EN, which usb_cdc.c defines for itself and uses for USB BRING-UP: identical
    # addresses, so nothing warns and every gate stays green — and after flashing, the radio does not enumerate. The
    # duplication is deliberate and is kept honest by comparing the values below. (A guard is code: one that demands
    # the shared header here encodes the wrong invariant and rejects good work.)
    if re.search(r'^\s*#include "mon\.h"', usb, re.M):
        bad.append('usb_cdc.c includes mon.h. DO NOT: mon.h also defines REG/RCU_CFG0/RCU_APB1EN/'
                   'RCU_APB2EN, which this file defines itself and uses for USB BRING-UP. Doing this '
                   'once took BOTH radios off the bus with every gate green.')

    m = re.search(r"\+\+spin\s*>\s*(\d+)", body)
    if not m:
        bad.append("the spin has no iteration cap. DWT CYCCNT reads 0 before DWT is enabled, so a "
                   "deadline ALONE could spin forever during early boot. Keep both bounds.")
    elif int(m.group(1)) > MAX_ITERS:
        bad.append("the spin's iteration cap is %s, above the %d ceiling. It was 200000, which is what "
                   "made a sporadically-reading host wedge the radio." % (m.group(1), MAX_ITERS))

    a = re.search(r"#define\s+CPU_HCLK_HZ_LOCAL\s+(\d+)", usb)
    b = re.search(r"#define\s+CPU_HCLK_HZ\s+(\d+)", monh)
    if not a:
        bad.append("CPU_HCLK_HZ_LOCAL is missing — the deadline has no clock.")
    elif b and a.group(1) != b.group(1):
        bad.append("CPU_HCLK_HZ_LOCAL (%s) != mon.h CPU_HCLK_HZ (%s). The duplication here is "
                   "DELIBERATE (mon.h must not be included), so the values must be compared instead."
                   % (a.group(1), b.group(1)))
    # Note: SCOPE: the deadline constant is defined just ABOVE the while loop, so look at the whole usb_cdc_putc
    # function, not the loop body (the loop body alone fails correct code).
    fn = re.search(r"void usb_cdc_putc\(uint8_t c\)\{.*?\n\}", usb, re.S)
    fn = fn.group(0) if fn else usb
    if "CYCLES_PER_MS_LOCAL" not in fn:
        bad.append("the deadline is not expressed in CYCLES_PER_MS_LOCAL — state it in milliseconds so it "
                   "cannot be a raw cycle count nobody can read.")
    return bad


def selftest():
    usb = open(USB, encoding="utf-8").read()
    monh = open(MONH, encoding="utf-8").read()
    if check(usb, monh):
        print("selftest: the CURRENT tree already fails:")
        for x in check(usb, monh):
            print("   " + x)
        return 1
    rc = 0
    cases = [
        ("the DWT deadline removed", usb.replace("DWT_CYCCNT_LOCAL", "0u"), monh),
        ("the old 200000 iteration cap restored", re.sub(r"\+\+spin > \d+u", "++spin > 200000u", usb), monh),
        ("mon.h included again (the change that took both radios down)",
         usb.replace('#include "usb_cdc.h"', '#include "usb_cdc.h"\n#include "mon.h"', 1), monh),
        ("the clock constant drifted from mon.h",
         usb.replace("#define CPU_HCLK_HZ_LOCAL 120000000u", "#define CPU_HCLK_HZ_LOCAL 72000000u", 1), monh),
    ]
    for name, u, h in cases:
        if check(u, h):
            print("  caught: %s" % name)
        else:
            print("  MISSED: %s" % name); rc = 1
    print("selftest: %s" % ("PASS" if rc == 0 else "FAIL"))
    return rc


def main():
    if "--selftest" in sys.argv:
        return selftest()
    bad = check(open(USB, encoding="utf-8").read(), open(MONH, encoding="utf-8").read())
    if bad:
        print("check_usb_spin FAILED:")
        for x in bad:
            print("   " + x)
        return 1
    print("usb tx spin: DWT deadline in CYCLES_PER_MS + iteration cap <= %d; its own clock constant "
          "(mon.h deliberately NOT included), its value pinned against mon.h's" % MAX_ITERS)
    return 0


if __name__ == "__main__":
    sys.exit(main())

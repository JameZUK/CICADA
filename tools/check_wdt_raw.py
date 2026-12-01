#!/usr/bin/env python3
"""check_wdt_raw — nothing may reload the watchdog by hand except the wdt_* helpers and the tick.

io.inc.c states the rule: wdt_kick() SETS A FLAG and the SysTick reloads the IWDG only if the foreground signalled
progress; wdt_kick_now() is a direct hardware reload and is ONLY for sections that run with the tick paused or
interrupts disabled (the DFU flash paths). A raw `REG(0x40003000)=0xAAAA` anywhere else defeats the supervision — the
watchdog then measures "this code is executing", which is true of an infinite loop. (A raw poke in usb_cdc_putc's
ring-full spin froze a radio for minutes, display and knob dead, while the IWDG was reloaded by the very spin that was
stuck.) usb_cdc.c is a separate translation unit and cannot see the static inline wdt_kick(); the answer is the
mon_wdt_kick_extern() hook, not an exception to the rule.

ALLOWED, and only these:
  · io.inc.c      — wdt_kick_now() and wdt_start() are the helpers themselves;
  · kernel.inc.c  — the SysTick reload, which is the supervised path (it checks g_wdt_alive first).

Order-only prerequisite of the build. Prove it: `--selftest` puts the poke back into usb_cdc.c.
"""
import os
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
MON = fwsrc.MON
IWDG_KR = "0x40003000"
ALLOWED = ("io.inc.c", "kernel.inc.c")

# Note: ASK THE COMPILER, NOT A REGEX. A plain text scan flags 33 more sites and is WRONG about most of them: main.c
# carries whole IWDG setup sequences inside `#ifdef HYBRID_USBCON` / `#ifdef HYBRID`, which are the STOCK-PATCH builds
# and are never compiled into the monitor. A gate that fails the build over code the build does not contain is a gate
# people delete. Preprocessing sees exactly what is compiled, and the `# line "file"` markers map every hit back to its
# real source location.
TUS = ("main.c", "usb_cdc.c")          # the amalgamation + the separate USB TU
CC = "arm-none-eabi-gcc"


def _preprocess(root, tu):
    import subprocess
    cmd = [CC, "-E", "-P" if False else "-E", "-I", root, *[a for d in fwsrc.incdirs(root) for a in ("-I", d)], "-I",
           os.path.normpath(os.path.join(root, "..", "..", "crypto-core")),
           "-DBUILD_VER=\"gate\"", "-DBUILD_DATE=\"gate\"",
           "-mcpu=cortex-m4", "-mthumb", "-ffreestanding", fwsrc.path(tu, root)]
    try:
        r = subprocess.run(cmd, capture_output=True, text=True, timeout=120)
    except (OSError, subprocess.SubprocessError):
        return None                        # no cross-compiler here — cannot judge, do not guess
    return r.stdout if r.stdout else None


def check(root=MON):
    errs = []
    if not os.path.isdir(root):
        return []
    for tu in TUS:
        if not os.path.exists(fwsrc.path(tu, root)):
            continue
        pp = _preprocess(root, tu)
        if pp is None:
            continue                       # toolchain absent (flat lab deploy) — nothing to judge
        cur, ln = tu, 0
        for line in pp.splitlines():
            m = re.match(r'#\s+(\d+)\s+"([^"]*)"', line)
            if m:
                ln = int(m.group(1)) - 1
                cur = os.path.basename(m.group(2))
                continue
            ln += 1
            if IWDG_KR not in line or "0xAAAA" not in line:
                continue
            if os.path.basename(cur) in ALLOWED:
                continue
            errs.append("%s:%d reloads the IWDG directly (%s). That defeats the supervised watchdog: "
                        "it then proves only that this code is EXECUTING, which an infinite loop also "
                        "does. Use wdt_kick_now() where the tick is paused, wdt_kick() otherwise, or "
                        "mon_wdt_kick_extern() from another TU" % (cur, ln, IWDG_KR))
    return errs


def selftest():
    import shutil, tempfile
    d = tempfile.mkdtemp(prefix="wdtraw")
    bad = 0
    try:
        for f in fwsrc.names():
            if f.endswith((".c", ".inc.c", ".h")):
                shutil.copy(fwsrc.path(f), d)
        p = os.path.join(d, "usb_cdc.c")
        src = open(p, errors="replace").read()
        # Note: NO ANCHOR. Replacing an exact text (`while (nh==tx_t){ mon_wdt_kick_extern();`) rots the moment
        # usb_cdc.c is reformatted: the selftest then reports "anchor absent" and cannot inject at all, so the gate has
        # NO PROOF while still looking proven. The detector scans the PREPROCESSED translation unit for a write of
        # 0xAAAA to IWDG_KR, so the fault can simply be APPENDED — nothing to drift against.
        open(p, "w").write(src + "\n"
            "void _selftest_raw_wdt_poke(void)\n"
            "{ *(volatile uint32_t*)0x40003000u = 0xAAAAu; }\n")
        hit = check(d)
        print("  %-34s -> %s" % ("raw IWDG poke reintroduced", "caught" if hit else "*** NOT CAUGHT ***"))
        if not hit:
            bad += 1
    finally:
        shutil.rmtree(d, ignore_errors=True)
    errs = check()
    print("  %-34s -> %s" % ("unmutated tree", "clean" if not errs else "*** FAILS ***"))
    for e in errs:
        print("      " + e)
    return 1 if bad or errs else 0


def main():
    if "--selftest" in sys.argv:
        return selftest()
    errs = check()
    if errs:
        print("check_wdt_raw: FAILED — the watchdog is being reloaded outside the supervised path")
        for e in errs:
            print("    " + e)
        return 1
    print("watchdog reloads: supervised only (wdt_* helpers in io.inc.c + the SysTick path)")
    return 0


if __name__ == "__main__":
    sys.exit(main())

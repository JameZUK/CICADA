#!/usr/bin/env python3
"""check_ramfunc_calls — a RAM-resident function must never branch into flash.

ramfunc_dfu_install() runs from RAM with IRQs off while it erases and rewrites the app region page by page. A `static
inline` helper (wdt_kick_now()) that GCC at -Os chooses NOT to inline into the .data.ramfunc section becomes
`bl __wdt_kick_now_veneer` -> a flash address instead. Once the installer has rewritten that app page, every later call
jumps into whatever the NEW image has at that address: when old and new images agree there the install survives by
luck; when they do not, the CPU runs garbage mid-install and leaves a half-written app — a black-screen brick,
recoverable only by the bootloader (seen five times on two radios, and easily misread as a bad build or a size
threshold). `inline` is a hint; this gate checks what the linker actually produced.

RULE: every function symbol linked into RAM (0x2000_0000..0x2001_8000) may branch only to RAM
addresses, and never through a linker veneer (a veneer exists precisely to reach out of range).
Post-link: it reads monitor.elf, so it gates monitor.bin (order-only on the .elf would be circular).

RULE 2 (source): the installer ERASES page 0 before the copy loop and WRITES page 0 LAST, so the app has no valid vector
table for exactly the window in which it is incomplete (the bootloader's SP check then refuses to jump); written FIRST,
an interrupted install leaves a valid vector table over a half-written image. And `dfu recv` must REQUIRE the CRC
(argc<4 refused). A page that failed every retry WITHHOLDS page 0, so a corrupt image is never made bootable.

Prove it: `--selftest` feeds a disassembly carrying the original veneer call and a direct flash call, and the
page-0-first install loop / the optional CRC.
"""
import os
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)
import re
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
MON = fwsrc.MON
RAM_LO, RAM_HI = 0x20000000, 0x20018000
CROSS = "arm-none-eabi-"
# direct branches with a resolved target: `bl 200003b8 <sym>` / `b.w 08001234 <sym>` / `blx 0800.. <..>`
BR = re.compile(r"^\s*([0-9a-f]+):\s+(bl|blx|b|b\.w|b\.n|b[a-z]{2}(?:\.[wn])?)\s+([0-9a-f]+)\s+<([^>]+)>")
FN = re.compile(r"^([0-9a-f]+) <([^>]+)>:")


def ram_function_disasm(elf):
    """objdump of every function symbol that the linker placed in RAM (they live in .data)."""
    nm = subprocess.run([CROSS + "nm", "-S", "--defined-only", elf], capture_output=True, text=True).stdout
    fns = set()
    for ln in nm.splitlines():
        p = ln.split()
        if len(p) == 4 and p[2] in "tT" and RAM_LO <= int(p[0], 16) < RAM_HI:
            fns.add(p[3])
    dis = subprocess.run([CROSS + "objdump", "-D", "-j", ".data", "--no-show-raw-insn", elf],
                         capture_output=True, text=True).stdout
    return fns, dis


def check_text(fns, dis):
    errs, cur = [], None
    for ln in dis.splitlines():
        m = FN.match(ln)
        if m:
            cur = m.group(2) if m.group(2) in fns else None
            continue
        if not cur:
            continue
        b = BR.match(ln)
        if not b:
            continue
        tgt, sym = int(b.group(3), 16), b.group(4)
        # a function that is itself only a veneer is the thing being checked for, not a caller
        if cur.endswith("_veneer"):
            continue
        if not (RAM_LO <= tgt < RAM_HI):
            errs.append("%s @%s: %s to FLASH 0x%08x <%s>" % (cur, b.group(1), b.group(2), tgt, sym))
        elif "_veneer" in sym:
            errs.append("%s @%s: %s through veneer <%s> — it reaches OUT of RAM (make the callee "
                        "always_inline or move it into .data.ramfunc)" % (cur, b.group(1), b.group(2), sym))
    return errs


def check_install_order(src):
    errs = []
    m = re.search(r"static void ramfunc_dfu_install\(uint32_t npages\)\{(.*?)\n\}", src, re.S)
    if not m:
        return ["ramfunc_dfu_install() not found in dfu.inc.c"]
    b = m.group(1)
    loop = b.find("for(uint32_t q=1; q<=npages; q++)")
    pre = re.search(r"\*ADDR\s*=\s*DFU_APP;\s*\*C\|=\(1u<<6\)", b)
    if loop < 0 or not re.search(r"uint32_t p = \(q == npages\) \? 0u : q;", b):
        errs.append("the install loop no longer writes page 0 LAST (pages 1..n-1, then 0)")
    if not pre or loop < 0 or pre.start() > loop:
        errs.append("page 0 is not ERASED before the copy loop — a valid vector table would sit over a "
                    "half-written app for the whole install")
    w = re.search(r"if\(p == 0u && g_dfu_last\.bad\) break;", b)
    if not w:
        errs.append("a failed page no longer WITHHOLDS page 0 — the installer makes a corrupt image bootable")
    r = re.search(r'if\(!o \|\| argc<4 \|\| size==0', src)
    if not r:
        errs.append("`dfu recv` no longer REQUIRES the crc32 (the only integrity check)")
    return errs


def selftest():
    src = open(fwsrc.path("dfu.inc.c"), encoding="utf-8", errors="replace").read()
    rc = 0
    if check_install_order(src):
        print("check_ramfunc_calls selftest: the CURRENT dfu.inc.c fails rule 2:", check_install_order(src)); rc = 1
    for name, old, new in [
        ("page 0 written FIRST again", "uint32_t p = (q == npages) ? 0u : q;", "uint32_t p = q - 1u;"),
        ("page 0 not pre-erased", "*ADDR=DFU_APP; *C|=(1u<<6);", "*ADDR=DFU_STAGE; *C|=(1u<<6);"),
        ("CRC optional again", "if(!o || argc<4 || size==0", "if(!o || size==0"),
        ("page 0 written over a bad page", "if(p == 0u && g_dfu_last.bad) break;", "/* no withhold */"),
    ]:
        if old not in src:
            print("  SELFTEST BROKEN: %r not in dfu.inc.c" % old); rc = 1; continue
        if check_install_order(src.replace(old, new, 1)): print("  caught: %s" % name)
        else: print("  MISSED: %s" % name); rc = 1
    fns = {"ramfunc_dfu_install", "ramfunc_ok"}
    good = ("20000294 <ramfunc_dfu_install>:\n"
            "200002be:\tb.n\t200002be <ramfunc_dfu_install+0x2a>\n"
            "200002c0:\tbl\t20000020 <ramfunc_ok>\n")
    veneer = good + "200002c6:\tbl\t200003b8 <__wdt_kick_now_veneer>\n"      # the inline-not-inlined codegen
    direct = good + "200002ca:\tbl\t08005378 <wdt_kick_now>\n"
    other = ("08004000 <cmd_dfu>:\n08004002:\tbl\t08005378 <wdt_kick_now>\n")  # flash->flash is fine
    ok = (check_text(fns, good) == [] and len(check_text(fns, veneer)) == 1
          and len(check_text(fns, direct)) == 1 and check_text(fns, other) == [])
    print("check_ramfunc_calls selftest:", "PASS" if (ok and rc == 0) else "FAIL")
    return 0 if (ok and rc == 0) else 1


def main():
    if "--selftest" in sys.argv:
        return selftest()
    elf = next((a for a in sys.argv[1:] if not a.startswith("-")), fwsrc.path("monitor.elf"))
    fns, dis = ram_function_disasm(elf)
    if not fns:
        print("check_ramfunc_calls: FAIL — no RAM-resident functions found in %s (the check would be "
              "vacuous; did the section or the symbol types change?)" % elf)
        return 1
    errs = check_text(fns, dis)
    errs += check_install_order(open(fwsrc.path("dfu.inc.c"), encoding="utf-8", errors="replace").read())
    if errs:
        print("check_ramfunc_calls: FAIL — a RAM function branches into flash (this bricked "
              "radios mid-DFU-install):")
        for e in errs:
            print("  " + e)
        return 1
    print("check_ramfunc_calls: PASS — %d RAM functions, no branch leaves RAM" % len(fns))
    return 0


if __name__ == "__main__":
    sys.exit(main())

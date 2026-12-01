#!/usr/bin/env python3
"""check_macro_collisions — a file must not include a header that redefines ITS OWN macros.

A file that defines its own register macros and then includes a header that defines them too is silent when the values
agree. usb_cdc.c defines REG, RCU_CFG0, RCU_APB1EN and RCU_APB2EN for itself and uses them for USB BRING-UP; mon.h ALSO
defines those four (including it for DWT_CYCCNT brings them in). The addresses are identical, so the preprocessor is
silent, the compiler is silent, and every build gate stays green — and after flashing, the radio does not enumerate (two
radios, two different USB ports, same build).

A review asks "does the symbol I want already exist?" and stops. The question to ask is "what does this header bring in
for EVERYTHING ELSE, in a file that defines its own register macros?" A human pass reliably asks the first and reliably
forgets the second, which is precisely the kind of question to give a machine.

WHAT IT CHECKS
  For every .c / .inc.c: the macros the file defines itself, against the macros defined by each
  local header it includes. Any name defined in both is reported — identical values included, because
  identical-today is what makes it silent, not what makes it safe.

Prove it: `--selftest` re-adds the mon.h include to usb_cdc.c and requires a failure.
Order-only prerequisite of the build.
"""
import os
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
MON = fwsrc.MON
DEF = re.compile(r"^\s*#\s*define\s+(\w+)", re.M)
INC = re.compile(r'^\s*#\s*include\s+"([^"]+)"', re.M)
# headers whose whole purpose is to be shared; a file including these is expected to use their names.
EXPECTED_SHARED = {"monparse.h", "ambe_layout.h", "modcal_tail.h", "lc_pi.h", "usb_cdc.h", "st7735.h"}


def real_defines(text):
    """Every #define EXCEPT overridable defaults — a `#define X` sitting inside `#ifndef X`.

    That idiom is a DEFAULT, not a definition: if an includer defined X first, the guarded block never expands, so there
    is no redefinition and no collision — the opposite of the mon.h/usb_cdc.c failure this gate exists for, where BOTH
    definitions were unconditional. A host test uses it to point a hardware seam elsewhere (settings_apply.inc.c's
    SETAP_RADIO_BUSY, say); counting that as a collision would flag a deliberate, safe override. Narrowed rather than
    allowlisted: an UNGUARDED duplicate still fails (radio_cfg.inc.c's RC_MAGIC in the selftest), and selftest() proves
    both directions."""
    out, guards = set(), []
    for ln in text.splitlines():
        t = ln.strip()
        m = re.match(r'#\s*ifn?def\s+(\w+)', t)
        if m:
            guards.append(m.group(1) if t.lstrip("#").lstrip().startswith("ifndef") else None)
            continue
        if re.match(r'#\s*if\b', t):
            guards.append(None); continue
        if re.match(r'#\s*endif\b', t):
            if guards: guards.pop()
            continue
        m = re.match(r'#\s*define\s+(\w+)', t)
        if m and m.group(1) not in guards:
            out.add(m.group(1))
    return out


def defines(path):
    try:
        with open(path, encoding="utf-8", errors="replace") as fh:
            return real_defines(fh.read())
    except OSError:
        return set()


def check(extra=None):
    """extra: {filename: text} overriding on-disk content, for the selftest."""
    extra = extra or {}
    bad = []
    # include synthetic names from `extra`: iterating os.listdir alone would NEVER VISIT a selftest case using a
    # filename not on disk — it would "pass" by not being looked at.
    for fn in sorted(set(fwsrc.names()) | set(extra)):
        if not (fn.endswith(".c") or fn.endswith(".inc.c")):
            continue
        path = fwsrc.path(fn)
        text = extra.get(fn)
        if text is None:
            with open(path, encoding="utf-8", errors="replace") as fh:
                text = fh.read()
        own = real_defines(text)
        if not own:
            continue
        for inc in INC.findall(text):
            if inc in EXPECTED_SHARED or os.path.basename(inc) in EXPECTED_SHARED:
                continue
            hp = fwsrc.path(os.path.basename(inc))
            if not os.path.exists(hp):
                continue
            clash = sorted(own & defines(hp))
            if clash:
                bad.append("%s defines %s AND includes %s, which defines the same name(s). Identical "
                           "values are what makes this SILENT, not what makes it safe — including "
                           "mon.h in usb_cdc.c once collided on the RCU clock-enable macros "
                           "used for USB bring-up and took BOTH radios off the bus with every gate "
                           "green." % (fn, ", ".join(clash), inc))
    return bad


def selftest():
    if check():
        print("selftest: the CURRENT tree already fails:")
        for b in check():
            print("   " + b)
        return 1
    with open(fwsrc.path("usb_cdc.c"), encoding="utf-8", errors="replace") as fh:
        usb = fh.read()
    mutated = usb.replace('#include "usb_cdc.h"', '#include "usb_cdc.h"\n#include "mon.h"', 1)
    if not check({"usb_cdc.c": mutated}):
        print("  MISSED: the exact change that took both radios down")
        print("selftest: FAIL")
        return 1
    print("  caught: the exact change that took both radios down (mon.h into usb_cdc.c)")

    # and prove the narrowing in BOTH directions, or it is just a hole.
    guarded = ("#ifndef SOME_SEAM\n#define SOME_SEAM 1\n#endif\n"
               "#include \"settings_apply.inc.c\"\n")
    if "#ifndef SETAP_RADIO_BUSY" not in open(fwsrc.path("settings_apply.inc.c"), errors="replace").read():
        print("  SELFTEST BROKEN: settings_apply.inc.c no longer has the guarded SETAP_RADIO_BUSY seam this case relies on")
        print("selftest: FAIL")
        return 1
    if check({"zz_selftest_guarded.c": guarded + "#define SETAP_RADIO_BUSY() 0\n"}):
        print("  FALSE POSITIVE: an #ifndef-guarded default counted as a collision")
        print("selftest: FAIL")
        return 1
    print("  ok: an #ifndef-guarded default is not a collision")
    plain = "#define RC_MAGIC 0u\n#include \"radio_cfg.inc.c\"\n"
    if not check({"zz_selftest_plain.c": plain}):
        print("  MISSED: an UNGUARDED duplicate (#define RC_MAGIC beside radio_cfg.inc.c's own)")
        print("selftest: FAIL")
        return 1
    print("  caught: an UNGUARDED duplicate still fails")
    print("selftest: PASS")
    return 0
    print("  MISSED: the exact change that took both radios down")
    print("selftest: FAIL")
    return 1


def main():
    if "--selftest" in sys.argv:
        return selftest()
    bad = check()
    if bad:
        print("check_macro_collisions FAILED:")
        for b in bad:
            print("   " + b)
        return 1
    print("macro collisions: no file includes a local header that redefines its own macros")
    return 0


if __name__ == "__main__":
    sys.exit(main())

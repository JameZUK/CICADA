#!/usr/bin/env python3
"""check_codec_route — every g_codec_route entry must be a KNOWN AIC3204 register, and it stays OFF.

g_codec_route drives the AIC3204 through the SCT's type-0x40 relay. Its registers are SCT-PRIVATE, so unlike almost
everything else here there is NO CAPTURED GROUND TRUTH to diff against — the only check available is that each
page/register is one the datasheet actually defines and that the firmware has named. A typo'd register on this path
writes somewhere unintended in a codec whose output stage is otherwise owned by the SCT's own blob.

It also pins the table DEFAULT-OFF. The traced stock analog path does WORK_MODE + gains + packets but NEVER writes the
codec LDO, clocks, power or routing. So this table is an A/B ARM reached by `audio route 1`, and switching it on by
default would silently diverge from stock on the one subsystem stock does not touch from the host.

WHAT IT CHECKS
  1. every {page,reg,val} entry names a register present in capture_legend.json `aic3204_regs`
     (which carries the datasheet-verified names, conf=proven) — no unknown registers;
  2. g_codec_force_route defaults to 0;
  3. the entry count matches what the banner documents, so a silent addition is noticed.

Prove it: `--selftest`. Order-only prerequisite of the build.
"""
import json
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
SRC = fwsrc.path("audio.inc.c")
LEGEND = os.path.join(HERE, "capture_legend.json")
EXPECT_N = 26


def entries(text):
    m = re.search(r"g_codec_route\[\]\[3\]\s*=\s*\{(.*?)\n\};", text, re.S)
    if not m:
        return None
    return [(int(p, 16), int(r, 16)) for p, r, _v in
            re.findall(r"\{\s*0x([0-9a-fA-F]+)\s*,\s*0x([0-9a-fA-F]+)\s*,\s*0x([0-9a-fA-F]+)\s*\}", m.group(1))]


def check(text, legend):
    bad = []
    known = set(legend.get("aic3204_regs", {}).keys())
    if not known:
        bad.append("capture_legend.json has no `aic3204_regs` — the register names this gate checks "
                   "against are gone.")
        return bad

    ents = entries(text)
    if ents is None:
        bad.append("g_codec_route not found — renamed or removed.")
        return bad

    for page, reg in ents:
        key = "p%d_0x%02x" % (page, reg)
        if key not in known:
            bad.append("g_codec_route writes page %d register 0x%02x, which is NOT a named AIC3204 "
                       "register in the legend. These registers are SCT-private — there is no capture "
                       "to diff against, so a name in the legend is the only ground truth we have."
                       % (page, reg))

    if len(ents) != EXPECT_N:
        bad.append("g_codec_route has %d entries, the banner documents %d. Update both together, or "
                   "an entry was added without being decoded." % (len(ents), EXPECT_N))

    m = re.search(r"static int g_codec_force_route\s*=\s*(\d+)", text)
    if not m:
        bad.append("g_codec_force_route not found.")
    elif m.group(1) != "0":
        bad.append("g_codec_force_route defaults to %s, not 0. The traced stock analog path NEVER "
                   "writes the codec LDO/clocks/power/routing — the SCT's blob owns the output stage. "
                   "Defaulting this ON silently diverges from stock on the one subsystem stock does "
                   "not touch from the host." % m.group(1))
    return bad


def selftest():
    text = open(SRC, encoding="utf-8").read()
    legend = json.load(open(LEGEND, encoding="utf-8"))
    if check(text, legend):
        print("selftest: the CURRENT tree already fails:")
        for b in check(text, legend):
            print("   " + b)
        return 1
    rc = 0
    cases = [
        ("an unknown register added",
         text.replace("{0x01,0x0A,0x08},", "{0x01,0x0A,0x08},{0x01,0x77,0x01},", 1), legend),
        ("the table switched ON by default",
         text.replace("static int g_codec_force_route = 0", "static int g_codec_force_route = 1", 1), legend),
        ("an entry removed without updating the banner",
         text.replace("{0x01,0x0A,0x08},", "", 1), legend),
        ("the legend's aic3204_regs deleted",
         text, {k: v for k, v in legend.items() if k != "aic3204_regs"}),
    ]
    for name, t, lg in cases:
        if check(t, lg):
            print("  caught: %s" % name)
        else:
            print("  MISSED: %s" % name); rc = 1
    print("selftest: %s" % ("PASS" if rc == 0 else "FAIL"))
    return rc


def main():
    if "--selftest" in sys.argv:
        return selftest()
    bad = check(open(SRC, encoding="utf-8").read(), json.load(open(LEGEND, encoding="utf-8")))
    if bad:
        print("check_codec_route FAILED:")
        for b in bad:
            print("   " + b)
        return 1
    print("codec route: %d entries, every page/register named in the legend (datasheet-verified); "
          "table default-OFF as the traced stock path requires" % EXPECT_N)
    return 0


if __name__ == "__main__":
    sys.exit(main())

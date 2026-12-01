#!/usr/bin/env python3
"""check_control_map — the front-panel pins we USE must match the ones STOCK uses.

Hand-written pin annotations can be WRONG, and each wrong one costs bench sessions of pressing buttons:
  - a row list that says "rows: PC5(0), PB1(1) - NOT PB2 (=top-red)" switches matrix ROW 2 off, and front P1/P2 do
    nothing: stock's own scan reads three rows including PB2, and a second stock function checks PE7-low/PB2 on its
    own. P1 and P2 live there.
  - PE1 labelled "P1" when PE1 is SIDE 1 makes three missing buttons look like one.
  - the two ADC channels written backwards ("ch11 = aux key-ladder candidate", "ch12 = battery") send an investigation
    chasing a key ladder that does not exist.
An annotation is not evidence. This gate makes the STOCK-derived map in capture_legend.json the single source (R-S1),
and fails the build if the firmware stops agreeing with it.

WHAT IT CHECKS: for each control in the legend's control_map with conf=proven, the pin/mask (or ADC
channel) it names must actually appear in the firmware file that implements that control. It is a
containment check, not a parse of the logic — enough to catch a pin being changed, dropped or
transposed, which is exactly what went wrong.

Order-only prerequisite of the build. Prove it: `python3 check_control_map.py --selftest`.
"""
import json
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
LEGEND = os.path.join(HERE, "capture_legend.json")
MON = fwsrc.MON
# control -> (file that must contain it, list of regexes that prove the pin/mask is used)
EXPECT = {
    "keypad_row0":     ("panel.inc.c",   [r"0x40011008u\)\s*&\s*\(1u<<5\)"]),
    "keypad_row1":     ("panel.inc.c",   [r"0x40010C08u\)\s*&\s*\(1u<<1\)"]),
    "keypad_row2":     ("panel.inc.c",   [r"0x40010C08u\)\s*&\s*\(1u<<2\)"]),
    "keypad_columns":  ("panel.inc.c",   [r"1u\s*<<\s*\(7\s*\+\s*col\)"]),
    "side1":           ("panel.inc.c",   [r"\{\s*4\s*,\s*1\s*\}"]),
    "side2":           ("panel.inc.c",   [r"\{\s*0\s*,\s*14\s*\}"]),
    "ptt":             ("panel.inc.c",   [r"pin_low\(0,\s*10\)"]),
    # stock's decode: line 8 only, both edges, direction = PC9 against PC8 (not the gray-code IDR>>8 & 3)
    "channel_encoder": ("channels.inc.c",[r"EXTI_FTEN\s*\|=\s*\(1u<<8\)", r"pend\s*&\s*\(1u<<8\)",
                                          r"\(idr\s*>>\s*8\)\s*&\s*1u,\s*\(idr\s*>>\s*9\)\s*&\s*1u"]),
    "adc_volume":      ("engine.inc.c",  [r"#define\s+VOL_ADC_CH\s+12u"]),
}


def check(mon, legend_path):
    if not os.path.exists(legend_path):
        return None, "legend absent"
    cm = json.load(open(legend_path)).get("control_map")
    if not cm:
        return None, "legend has no control_map"
    bad = []
    checked = 0
    for name, (fname, pats) in sorted(EXPECT.items()):
        entry = cm.get(name)
        if entry is None:
            bad.append("%s is checked here but MISSING from the legend's control_map" % name)
            continue
        if entry.get("conf") != "proven":
            continue                      # only stock-proven entries are enforced
        path = fwsrc.path(fname, mon)
        if not os.path.exists(path):
            continue
        src = open(path, errors="replace").read()
        for pat in pats:
            checked += 1
            if not re.search(pat, src):
                bad.append("%s: %s no longer uses %s (%s) — legend says stock does, per %s"
                           % (fname, name,
                              entry.get("pin") or entry.get("pins") or
                              ("ADC ch%s" % entry.get("channel")),
                              pat, entry.get("src", "?")))
    return (bad, checked), None


def main():
    r, skip = check(MON, LEGEND)
    if skip:
        print("check_control_map: %s — skipping" % skip)
        return 0
    bad, checked = r
    if bad:
        print("check_control_map: FAILED — the firmware and the stock-derived control map disagree")
        for b in bad:
            print("    %s" % b)
        print("  The legend is the single source (RE'd from the D878 image, each entry cited).")
        print("  If the firmware is right and the legend is stale, RE it again and update the legend")
        print("  in the same change — do not weaken this check.")
        return 1
    print("control map: %d stock-derived pin/channel assertion(s) still hold" % checked)
    return 0


def selftest():
    import shutil
    import tempfile
    d = tempfile.mkdtemp(prefix="ctlmap")
    ok = True
    try:
        # a legend with one proven entry, and a firmware file that satisfies it
        leg = os.path.join(d, "legend.json")
        json.dump({"control_map": {"keypad_row2": {"pin": "PB2", "conf": "proven", "src": "x"}}},
                  open(leg, "w"))
        good = "if(!(REG(0x40010C08u) & (1u<<2))) rows |= 4;\n"
        open(os.path.join(d, "panel.inc.c"), "w").write(good)
        saved = dict(EXPECT)
        EXPECT.clear()
        EXPECT["keypad_row2"] = ("panel.inc.c", [r"0x40010C08u\)\s*&\s*\(1u<<2\)"])
        (bad, n), _ = check(d, leg)
        print("  row 2 present   -> %s" % ("clean" if not bad else bad[0][:60]))
        ok &= not bad
        # now remove it, exactly as the real regression did
        open(os.path.join(d, "panel.inc.c"), "w").write("/* row 2 removed */\n")
        (bad2, _), _ = check(d, leg)
        print("  row 2 removed   -> %s" % (bad2[0][:70] if bad2 else "MISSED"))
        ok &= bool(bad2)
        EXPECT.clear()
        EXPECT.update(saved)
    finally:
        shutil.rmtree(d, ignore_errors=True)
    print("SELFTEST", "PASSED" if ok else "FAILED")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(selftest() if "--selftest" in sys.argv else main())

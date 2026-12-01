#!/usr/bin/env python3
"""check_band_class.py — do our AT1846S sub-band spur tables match the D878's?

WHY THIS EXISTS
---------------
CLAUDE.md carried a standing OPEN AUDIT ITEM: rf.inc.c's sub-band classifier and its window tables
were "ported verbatim from the 868 image", tables "read out of re/868_app_v240.bin". The radios are
878s, and the ★★★★★ rule is that the 878 is the SPEC — an 868 VALUE is never the right answer.

Task #58 (2026-08-31) resolved the D878 side. Stock's at1846s_freq_set picks reg 0x05
from three words 0x8543/0x8643/0x8763 via a class 0/1/2 returned by one of two classifiers —
band_class_uhf (UHF) and band_class_vhf (VHF) — each of which walks lo/hi window tables plus exact-match
lists of PLL spur frequencies, in units of 10 Hz. Measured against those, the shipped 868-sourced
tables were SHORT: g_uhf1_eq had 15 entries where the D878 has 17, and the c=2 exact match was a
single #define where the D878 has 3.

HOW
---
Both sides are derived, so agreement means something. Stock's table POINTERS and LENGTHS are read out
of the image, not pasted here: objdump the two classifiers, take each `ldr rX,[pc,#N]` in order of
appearance — if the next instruction indexes it (`ldr.w r0,[r0,r1,lsl #2]`) the literal is a table
POINTER, otherwise it is a bare comparison VALUE — and take each loop's trip count from its `cmp rN,#K`.

    --show      print stock's tables in MHz
    --selftest  prove the gate by shortening / perturbing a shipped table
"""
import os
import re
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import private_ref   # a reference that is not distributed: required in the maintainer's tree, SKIPPED in a public one
import check_rf_init as C

UHF = (0x0805e76c, 0x0805e7f4, "UHF", ["uhf2_lo", "uhf2_hi", "uhf1_lo", "uhf1_hi", "uhf1_eq", "uhf2_eq"])
VHF = (0x0805e7f4, 0x0805e870, "VHF", ["vhf2_lo", "vhf2_hi", "vhf1_lo", "vhf1_hi", "vhf1_eq"])


def _img():
    return open(C.IMAGE, "rb").read()


def stock_tables(fn):
    """-> (dict name->list, list of bare comparison values), all derived from the image."""
    lo, hi, band, names = fn
    lines = C.disasm(lo, hi)
    img = _img()
    lits, counts, prev = [], [], None
    for ln in lines:
        m = re.match(r"\s*[0-9a-f]+:\s+[0-9a-f ]+\s+(\S+)\s*(.*)", ln)
        if not m:
            continue
        mn, args = m.group(1), m.group(2)
        lm = re.search(r"ldr(?:\.w)?\s+r\d+,\s*\[pc,[^\]]*\]\s*@\s*\(0x([0-9a-f]+)\)", ln)
        if lm:
            lits.append([int(lm.group(1), 16), False])
        elif prev is not None and re.match(r"ldr\.w\s+r0,\s*\[r0,\s*r1,\s*lsl #2\]", (mn + " " + args)):
            lits[-1][1] = True
        cm = re.match(r"cmp\s+r\d+,\s*#(\d+)", mn + " " + args)
        if cm:
            counts.append(int(cm.group(1)))
        prev = mn
    ptrs = [a for a, is_tbl in lits if is_tbl]
    vals = [struct.unpack_from("<I", img, a - C.BASE)[0] for a, is_tbl in lits if not is_tbl]
    # each window pair shares one trip count; exact lists have their own
    if band == "UHF":
        lens = [counts[0], counts[0], counts[1], counts[1], counts[2], counts[3]]
    else:
        lens = [counts[0], counts[0], counts[1], counts[1], counts[2]]
    out = {}
    for name, p, n in zip(names, ptrs, lens):
        base = struct.unpack_from("<I", img, p - C.BASE)[0]
        out[name] = list(struct.unpack_from("<%dI" % n, img, base - C.BASE))
    return out, vals


def shipped(src=None):
    src = src if src is not None else open(C.RFINC, encoding="utf-8", errors="replace").read()
    out = {}
    for m in re.finditer(r"static const uint32_t g_(\w+)\[\d+\]\s*=\s*\{(.*?)\};", src, re.S):
        body = re.sub(r"/\*.*?\*/", "", m.group(2), flags=re.S)
        out[m.group(1)] = [int(v) for v in re.findall(r"(\d+)u", body)]
    for m in re.finditer(r"#define\s+(UHF2_EQ|VHF2_EQA|VHF2_EQB)\s+(\d+)u", src):
        out.setdefault("_defines", {})[m.group(1)] = int(m.group(2))
    return out


# ★★★★ 2026-09-03 THE DEVIATION OFFSETS, PINNED. check_band_class already derives stock's sub-band
# CLASSIFIER (tables and lengths) from the image. Its OFFSETS were a separate, unverified transcription
# from the 868 and were the last open item of the CLAUDE.md "878 is the SPEC" audit. Now read off the
# D878: deviation_band_offset branches at 0x1c9c381 (300 MHz in stock's 10 Hz unit) and applies
#     VHF (band_class_vhf): class1 +0x06, class2 +0x11, else 0
#     UHF (band_class_uhf): class1 +0x10, class2 +0x06, else 0
# The band-swapped look is stock's own, NOT a slip — pinned here so nobody "unifies" it.
DEV_OFF = {"uhf": (0x10, 0x06), "vhf": (0x06, 0x11)}


def check_dev_offsets(rf_src):
    bad = []
    m = re.search(r"rf_dev_band_off\(uint32_t khz\)\{(.*?)\n\}", rf_src, re.S)
    if not m:
        return ["rf_dev_band_off() not found — the deviation offsets are gone or renamed."]
    body = m.group(1)
    nums = [int(x, 16) for x in re.findall(r"0x([0-9a-fA-F]{2})", body)]
    want = list(DEV_OFF["uhf"]) + list(DEV_OFF["vhf"])
    if nums[:4] != want:
        bad.append("rf_dev_band_off offsets are %s, expected %s (D878 deviation_band_offset: UHF class1 +0x10 "
                   "class2 +0x06; VHF class1 +0x06 class2 +0x11). The band-swap is stock's own."
                   % (["0x%02x" % n for n in nums[:4]], ["0x%02x" % n for n in want]))
    return bad


# ★ #323 G-1 (2026-11-04) THE ARMS, PINNED. The tables above are compared by NAME, so swapping which class an arm returns
# (rf_uhf_class `r=2` <-> `r=1`) or which reg-0x05 word a class selects (rf_band05) passed this gate with every table intact.
# Read off the D878 decompiles (pyghidra, ELF VA), 2026-11-04:
#   band_class_uhf (UHF): 14 windows uhf2 -> 2 (break); 11 windows uhf1 -> 1 (then the lists); 17 exact uhf1_eq -> return 1;
#                       3 exact uhf2_eq -> return 2; else the window result
#   band_class_vhf (VHF): 21 windows vhf2 -> 2 (break); 6 windows vhf1 -> return 1; 27 exact vhf1_eq -> return 1;
#                       the two bare compares (VHF2_EQA/B) -> 2; else the window result
#   at1846s_freq_set: VHF (< 0x1c9c381) class 2 -> 0x8543, 1 -> 0x8643, else 0x8763;
#                                    UHF class 2 -> 0x8643, 1 -> 0x8543, else 0x8763
ARMS = {"rf_uhf_class": [("g_uhf2_lo", "r=2"), ("g_uhf1_lo", "r=1"), ("g_uhf1_eq", "return 1"), ("g_uhf2_eq", "return 2")],
        "rf_vhf_class": [("g_vhf2_lo", "r=2"), ("g_vhf1_lo", "return 1"), ("g_vhf1_eq", "return 1"), ("VHF2_EQB", "r=2")]}
BAND05 = {"uhf": "(c==2) ? 0x8643u : (c==1 ? 0x8543u : 0x8763u)", "vhf": "(c==2) ? 0x8543u : (c==1 ? 0x8643u : 0x8763u)"}


def check_arms(rf_src):
    bad = []
    t = re.sub(r"/\*.*?\*/", " ", rf_src, flags=re.S)
    for fn, want in ARMS.items():
        m = re.search(r"static int %s\(uint32_t f10\)\s*\{(.*?)\n\}" % fn, t, re.S)
        if not m:
            bad.append("%s() not found — the classifier is gone or renamed" % fn); continue
        lines = [ln for ln in m.group(1).split("\n") if ln.strip()]
        got = []
        for ln in lines:
            arm = re.search(r"\b(r=\d|return \d)\b", ln)
            tab = re.search(r"\b(g_[uv]hf\d_(?:lo|eq)|VHF2_EQB)\b", ln)
            if arm and tab:
                got.append((tab.group(1), arm.group(1)))
        if got != want:
            bad.append("%s arms are %s, D878 has %s (band_class_uhf / band_class_vhf)" % (fn, got, want))
    m = re.search(r"if\(rf_is_uhf\(khz\)\) return (\(c==2\).*?);\s*return\s+(\(c==2\).*?);", t, re.S)
    if not m or m.group(1).strip() != BAND05["uhf"] or m.group(2).strip() != BAND05["vhf"]:
        bad.append("rf_band05 class -> reg 0x05 words differ from D878 at1846s_freq_set (UHF %s / VHF %s)"
                   % (BAND05["uhf"], BAND05["vhf"]))
    return bad


def check(src=None):
    errs = []
    ours = shipped(src)
    # the deviation offsets ride the SAME classifiers this gate derives, so they are checked here —
    # a separate gate would let one drift while the other passed.
    rf_src = src if src is not None else open(C.RFINC, encoding="utf-8", errors="replace").read()
    errs += check_dev_offsets(rf_src)
    errs += check_arms(rf_src)
    for fn in (UHF, VHF):
        stock, singles = stock_tables(fn)
        for name, want in stock.items():
            got = ours.get(name)
            if got is None:
                errs.append("%s: table g_%s is missing from rf.inc.c" % (fn[2], name))
            elif got != want:
                errs.append("%s: g_%s has %d entries, D878 has %d%s"
                            % (fn[2], name, len(got), len(want),
                               "" if len(got) != len(want) else
                               "; first difference at [%d]: ours %d, stock %d"
                               % next((i, g, w) for i, (g, w) in enumerate(zip(got, want)) if g != w)))
                for extra in want[len(got):]:
                    errs.append("        MISSING: %.5f MHz" % (extra / 100000.0))
        d = ours.get("_defines", {})
        if fn[2] == "VHF":
            want = sorted(singles)
            got = sorted(v for k, v in d.items() if k.startswith("VHF2_EQ"))
            if got != want:
                errs.append("VHF: c=2 singles %s != D878 %s" % (got, want))
    return errs


def show():
    for fn in (UHF, VHF):
        stock, singles = stock_tables(fn)
        print("══ %s classifier (stock FUN_0806%x) ══" % (fn[2], fn[0] + 0x10000 & 0xfffff))
        for name, vals in stock.items():
            print("  g_%-9s (%2d)  %s" % (name, len(vals),
                                          " ".join("%.5f" % (v / 100000.0) for v in vals)))
        if singles:
            print("  bare compares    %s" % " ".join("%.5f" % (v / 100000.0) for v in singles))


def selftest():
    src = open(C.RFINC, encoding="utf-8", errors="replace").read()
    faults = [
        ("a window value is perturbed", src.replace("43230250u", "43230251u", 1)),
        ("a table is truncated",        re.sub(r"(static const uint32_t g_vhf1_eq\[)27(\][^{]*\{)",
                                               r"\g<1>26\g<2>", src, count=1).replace("  17062750u,\n", "", 1)),
        ("an exact list is shortened",   re.sub(r"(static const uint32_t g_uhf2_eq\[)3(\])",
                                               r"\g<1>2\g<2>", src, count=1).replace("  52000000u ", "", 1)),
        # ★ #323 G-1 the arm swaps the table comparison could not see
        ("UHF window arms swapped (2<->1)", src.replace("g_uhf2_hi[i]){ r=2; break; }", "g_uhf2_hi[i]){ r=1; break; }", 1)
                                              .replace("g_uhf1_hi[i]){ r=1; break; }", "g_uhf1_hi[i]){ r=2; break; }", 1)),
        ("VHF exact list returns class 2", src.replace("if(g_vhf1_eq[i]==f10) return 1;", "if(g_vhf1_eq[i]==f10) return 2;", 1)),
        ("UHF reg-0x05 words swapped",   src.replace("? 0x8643u : (c==1 ? 0x8543u : 0x8763u);\n    return",
                                                     "? 0x8543u : (c==1 ? 0x8643u : 0x8763u);\n    return", 1)),
    ]
    bad = 0
    for why, mutated in faults:
        if mutated == src:
            print("  SELFTEST BROKEN: could not inject '%s'" % why); bad += 1; continue
        print("  %-30s -> %s" % (why, "caught" if check(mutated) else "*** NOT CAUGHT ***"))
        if not check(mutated):
            bad += 1
    errs = check(src)
    print("  %-30s -> %s" % ("unmutated source", "clean" if not errs else "*** FAILS ***"))
    for e in errs:
        print("      " + e)
    return 1 if bad or errs else 0


def main():
    private_ref.need(C.IMAGE)
    for need in (C.RFINC,):
        if not os.path.exists(need):
            print("SKIP: %s not present" % need); return 0
    if "--selftest" in sys.argv:
        return selftest()
    if "--show" in sys.argv:
        show(); return 0
    errs = check()
    if errs:
        print("sub-band spur tables do NOT match the D878 image:")
        for e in errs:
            print("  " + e)
        print("\nFAIL: %d problem(s). These tables were 868-sourced; the 878 is the SPEC." % len(errs))
        return 1
    print("sub-band spur tables match the D878 image (UHF + VHF windows, exact lists and singles); "
          "deviation offsets UHF 0x10/0x06, VHF 0x06/0x11 match D878 deviation_band_offset.")
    return 0


if __name__ == "__main__":
    sys.exit(main())

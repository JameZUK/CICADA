#!/usr/bin/env python3
"""check_raw_writes — a RATCHET on direct device access. It may go down; it may never go up.

THE PROBLEM. The monitor is supposed to drive the codec / AT1846S / SCT through the engine and the driver layer, but a
large amount of older code pokes those devices directly. That is not merely untidy: when two writers own one register,
the engine's shadow stops being the truth, and the bug is invisible — e.g. a tone framework hardcoding the HP driver
gain (overriding the volume control), or g_muted failing to track a call because the DMR path drives HPL through the SCT
relay instead of hw_mute().

WHY A RATCHET RATHER THAN A PROHIBITION. There are ~500 such writes today. A gate that simply banned
them would have to be switched off, which is the same as not having one. So this freezes the CURRENT
count per file and fails the build if any file's count RISES. Existing debt is tolerated; new debt is
not. As the migration removes writes, `--update` re-baselines and the ceiling drops permanently.

LEGITIMATE BY DESIGN, and never counted as debt:
  * the driver layer itself -- rf.inc.c owns the AT1846S, audio.inc.c the codec, sct.inc.c the SCT
    HPI, engine.inc.c the field converge. Direct access there IS the abstraction.
  * MCU peripheral REG() access (GPIO/timers/USB/LCD) -- not a device bus, not in scope.

Usage:  check_raw_writes.py            gate (exit 1 if any file rose above its baseline)
        check_raw_writes.py --update   re-baseline to the current counts (use after removing writes)
        check_raw_writes.py --report   show every file with its count and headroom
"""
import json, os, re, sys
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)

HERE = os.path.dirname(os.path.abspath(__file__))
MON  = fwsrc.MON
BASE = os.path.join(HERE, "raw_write_baseline.json")

# These files ARE the driver layer -- direct device access is their job, not a violation.
DRIVER_LAYER = {"rf.inc.c", "audio.inc.c", "sct.inc.c", "engine.inc.c"}
PAT = re.compile(r"\b(codec_wr_p|at1846_write|sct_send(?:_at|_raw)?)\s*\(")


def counts():
    out = {}
    for fn in fwsrc.names():
        if not fn.endswith(".inc.c") or fn in DRIVER_LAYER:
            continue
        src = open(fwsrc.path(fn)).read()
        src = re.sub(r"/\*.*?\*/", "", src, flags=re.S)
        src = re.sub(r"//[^\n]*", "", src)
        # A macro DEFINITION is not a device write. devcheck.inc.c defines codec_wr_p as a
        # caller-tagging wrapper (the sct_send pattern), and counting that line as a write is a false
        # positive that would otherwise have to be papered over by bumping the baseline -- which would
        # blind the gate to the real class. Any macro that does write still gets counted at its CALL
        # sites, so nothing is lost by skipping the definition.
        src = re.sub(r"^\s*#\s*define[^\n]*(?:\\\n[^\n]*)*", "", src, flags=re.M)
        n = len(PAT.findall(src))
        if n:
            out[fn] = n
    return out


def contested_check():
    """A file that raw-writes an ENGINE-OWNED codec register must also call hw_codec_forget().

    WHY: the engine models 23 codec registers as fields with a shadow, and every one of them is also
    written raw somewhere. A raw write behind the engine's back leaves `have` stale, and the next
    converge then SUPPRESSES a write as redundant against a value the chip no longer holds. The tone
    framework hit exactly this on P1/R0x10 -- the HP driver gain, which is the volume control.

    The raw writes are not the problem and are often the whole point (the `audio` subcommands exist to
    poke the chip directly). Failing to tell the engine afterwards IS the problem. This does not try
    to match write-to-call pairs -- that needs dataflow -- it just refuses a file that writes an
    engine-owned codec register and never calls hw_codec_forget() at all."""
    eng = set()
    src = open(fwsrc.path("engine.inc.c")).read()
    for m in re.finditer(r"\{\s*HW_CODEC\s*,\s*HW_T_\w+\s*,\s*(0x[0-9a-fA-F]+)\s*,\s*(0x[0-9a-fA-F]+)\s*,", src):
        eng.add((int(m.group(1), 16), int(m.group(2), 16)))
    if not eng:
        print("raw writes: could not read the engine codec field table -- check refused")
        return 1
    bad = []
    for fn in fwsrc.names():
        if not fn.endswith(".inc.c") or fn == "engine.inc.c":
            continue
        code = open(fwsrc.path(fn)).read()
        code = re.sub(r"/\*.*?\*/", "", code, flags=re.S)
        code = re.sub(r"//[^\n]*", "", code)
        code = re.sub(r"^\s*#\s*define[^\n]*(?:\\\n[^\n]*)*", "", code, flags=re.M)
        hits = [(int(a, 16), int(b, 16)) for a, b in
                re.findall(r"codec_wr_p\s*\(\s*(0x[0-9a-fA-F]+)\s*,\s*(0x[0-9a-fA-F]+)\s*,", code)]
        owned = sorted(set(h for h in hits if h in eng))
        if owned and "hw_codec_forget()" not in code:
            bad.append((fn, owned))
    if bad:
        print("raw writes: engine-owned CODEC registers written raw with no hw_codec_forget() in the file:")
        for fn, owned in bad:
            regs = " ".join("P%d/R0x%02x" % r for r in owned[:8])
            print("   %-22s %s%s" % (fn, regs, " ..." if len(owned) > 8 else ""))
        print("   The raw write may be correct -- but the engine must be told to forget its shadow,")
        print("   or a later converge will suppress a write against a value the chip no longer holds.")
        return 1
    return 0


def main():
    cur = counts()
    if "--update" in sys.argv:
        json.dump(cur, open(BASE, "w"), indent=1, sort_keys=True)
        open(BASE, "a").write("\n")
        print("raw writes: baseline updated -- %d files, %d direct device writes outside the driver layer"
              % (len(cur), sum(cur.values())))
        return 0
    if not os.path.exists(BASE):
        print("raw writes: no baseline -- run check_raw_writes.py --update once to create it")
        return 1
    base = json.load(open(BASE))

    if "--report" in sys.argv:
        print("%-24s %6s %9s %s" % ("file", "now", "baseline", "headroom"))
        for f in sorted(set(cur) | set(base)):
            n, b = cur.get(f, 0), base.get(f, 0)
            print("%-24s %6d %9d %+d" % (f, n, b, b - n))
        print("%-24s %6d %9d" % ("TOTAL", sum(cur.values()), sum(base.values())))
        return 0

    if contested_check():
        return 1
    rose = [(f, base.get(f, 0), n) for f, n in cur.items() if n > base.get(f, 0)]
    if rose:
        print("raw writes: NEW direct device access outside the driver layer -- the ratchet only goes down:")
        for f, b, n in rose:
            print("   %-24s %d -> %d  (+%d)" % (f, b, n, n - b))
        print("   Use the engine (hw_set/hw_stage) or the driver layer, or state why this file must")
        print("   poke the device directly. If the rise is deliberate and correct, --update the baseline.")
        return 1

    fell = sum(base.get(f, 0) for f in base) - sum(cur.values())
    msg = ("raw writes: %d direct writes outside the driver layer, none above baseline"
           % sum(cur.values()))
    if fell > 0:
        msg += "  (%d fewer than baseline -- run --update to tighten the ratchet)" % fell
    print(msg)
    return 0




def selftest():
    """Fault injection via the shared gateproof harness — the ratchet must only go down."""
    import gateproof
    return gateproof.prove(__file__, [
        # The ratchet: direct device access outside the driver layer may fall, never rise.
        ("a NEW raw codec write outside the driver layer", "mode_dmr.inc.c", None,
         "\nstatic void zz_selftest_raw(void){ codec_wr_p(1, 0x10, 0x40); }\n"),
        ("a NEW raw AT1846S write outside the driver layer", "mode_dmr.inc.c", None,
         "\nstatic void zz_selftest_rf(void){ at1846_write(0x30, 0x0001); }\n"),
        # POSITIVE CONTROL 1: the driver layer is where these calls BELONG. A gate that counted
        #   them there would ratchet the drivers themselves shut.
        ("...the same write inside the driver layer", "rf.inc.c", None,
         "\nstatic void zz_selftest_ok(void){ at1846_write(0x30, 0x0001); }\n", False),
        # POSITIVE CONTROL 2: comments are stripped, so documenting the pattern must not ratchet.
        ("...the same write, in a comment", "mode_dmr.inc.c", None,
         "\n/* e.g. codec_wr_p(1, 0x10, 0x40); */\n", False),
    ])


if __name__ == "__main__":
    sys.exit(selftest() if "--selftest" in sys.argv else main())

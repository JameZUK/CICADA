#!/usr/bin/env python3
"""check_build_stamp — the build stamp must be a BUILD INPUT, and `all` must be the default goal.

The rule that every compile is committed first (R-D1) rests on one check: flash, then read `id` and confirm the stamp. Two traps make
that check unenforceable:

  1. NOTHING DEPENDING ON BUILD_VER. It is a make VARIABLE; make decides whether to relink by looking at FILES.
     `git commit` touches no file here, so the documented sequence — commit, `make`, flash — is a NO-OP make that ships
     a binary still stamped with the PREVIOUS commit. The radio then correctly reports the old hash, the flash recipe
     calls it a STAMP MISMATCH, and "the install did not take" sends you debugging DFU instead of the build. So
     `.buildver` holds BUILD_VER, is rewritten only when it changes, and monitor.elf depends on it — a commit, and a
     dirty<->clean transition, each force a rebuild.

  2. A RULE IN THE WRONG PLACE. A `FORCE:` written ABOVE `all:` makes FORCE the FIRST target and therefore make's
     DEFAULT GOAL: a bare `make` prints "Nothing to be done for 'FORCE'", builds NOTHING, exits 0, and leaves the
     previous binary sitting there — silent AND passing. A rule can be correct in content and wrong in position; only
     its position is observable here.

WHAT IT CHECKS
  1. make's default goal is `all` (not FORCE, not a helper) — asks make, does not parse the file;
  2. `.buildver` is a prerequisite of the monitor.elf rule;
  3. the .buildver rule exists and writes BUILD_VER.

A FAULT BUILD SAYS SO. An R-C3 fault define can reach a FIRMWARE build (one `CFLAGS += -DAESFH_V3_FAULT_LAG_KEPT`, say),
pass every gate, and its `id` read like any release — so a mutant could ship looking normal. A deliberate arm stays
allowed; an UNNAMED one does not. Also checked:
  4. make NAMES every -D..._FAULT_... it compiles in — asked of make itself (a probe makefile prints BUILD_FAULTS): none for the
     tree as it is, the define for `EXTRA=-D..._FAULT_...`, and the define for a `CFLAGS +=` line;
  5. the image is told: monitor.elf's compile line carries $(FAULTFLAG), and .buildver carries BUILD_FAULTS (adding or dropping
     one relinks — a fault set is a build input like the hash);
  6. the image says it: cmd_id prints BUILD_FAULTS, and the About page and the boot screen show BUILD_VER_SHOWN ("<hash> FAULT");
  7. nothing bypasses the naming: no image source #defines a _FAULT_ name the image tests with #ifdef / #ifndef / defined().
     (A constant that merely contains _FAULT_ — MON_FAULT_SLOTS, TAPE_FAULT_TAIL — is not a fault switch and is not refused.)

Prove it: `--selftest` reintroduces every fault and requires a failure for each.
Order-only prerequisite of the build, like the other gates.
"""
import glob, os, re, subprocess, sys, tempfile
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)

HERE = os.path.dirname(os.path.abspath(__file__))
MON = fwsrc.MON
MK = fwsrc.path("Makefile")
CORE = os.path.join(HERE, "..", "crypto-core")


def image_sources():
    """{path: text} of what the image compiles: the monitor's amalgamation (main.c + every *.inc.c / *.h it can include), its
    other units, and crypto-core's .c/.h. Host harnesses (the monitor's other *.c) are not the image."""
    names = [fwsrc.path(n) for n in ("main.c", "usb_cdc.c", "st7735.c")]
    names += sorted(fwsrc.glob("*.inc.c") + fwsrc.glob("*.h"))
    names += sorted(glob.glob(os.path.join(CORE, "*.c")) + glob.glob(os.path.join(CORE, "*.h")))
    return {p: open(p, encoding="utf-8", errors="replace").read() for p in names if os.path.isfile(p)}


TESTED_RE = re.compile(r"^\s*#\s*(?:ifdef|ifndef)\s+([A-Z][A-Z0-9_]*_FAULT_[A-Z0-9_]*)|defined\s*\(?\s*([A-Z][A-Z0-9_]*_FAULT_[A-Z0-9_]*)",
                       re.M)
DEFINE_RE = re.compile(r"^\s*#\s*define\s+([A-Z][A-Z0-9_]*_FAULT_[A-Z0-9_]*)\b", re.M)


def defined_fault_switches(srcs):
    """[(file, name)] — a _FAULT_ name the image TESTS that an image source also #DEFINES (so it is compiled in unnamed)."""
    tested = set()
    for t in srcs.values():
        for m in TESTED_RE.finditer(t):
            tested.add(m.group(1) or m.group(2))
    return [(os.path.basename(p), n) for p, t in srcs.items() for n in DEFINE_RE.findall(t) if n in tested]


def make_faults(mk_text=None, extra=None):
    """Ask make: BUILD_FAULTS as the image's compile would get it. mk_text = a Makefile to use instead (run from the monitor
    directory, so its relative paths hold); extra = EXTRA= on the command line. None = make could not be asked."""
    probe = "$(info G6FAULTS=[$(BUILD_FAULTS)])\n$(info G6FLAG=[$(FAULTFLAG)])\ng6probe: ; @:\n"
    # THE PROBE ASKS ABOUT THE MAKEFILE, NOT ABOUT THIS BUILD. Run from inside `make EXTRA=-DX_FAULT_Y` (a deliberate
    # fault arm), make hands its command-line variables to every child through MAKEFLAGS, so a "no fault define" probe
    # would see the arm's define and this gate would REFUSE the very build rule 4 exists to allow. The probe's
    # environment is scrubbed of make's own variables and of EXTRA (EXTRA ?= also reads the environment); the probe sets
    # EXTRA itself where a case wants it.
    env = {k: v for k, v in os.environ.items() if k not in ("MAKEFLAGS", "MFLAGS", "MAKELEVEL", "MAKEOVERRIDES", "EXTRA", "CFLAGS")}
    with tempfile.TemporaryDirectory() as d:
        pf = os.path.join(d, "probe.mk"); open(pf, "w").write(probe)
        mf = MK
        if mk_text is not None:
            mf = os.path.join(d, "Makefile"); open(mf, "w").write(mk_text)
        cmd = ["make", "-s", "--no-print-directory", "-f", mf, "-f", pf, "g6probe"] + (["EXTRA=" + extra] if extra else [])
        try:
            out = subprocess.run(cmd, cwd=MON, capture_output=True, text=True, timeout=120, env=env).stdout
        except Exception:
            return None
    m = re.search(r"^G6FAULTS=\[(.*)\]$", out, re.M); f = re.search(r"^G6FLAG=\[(.*)\]$", out, re.M)
    return (m.group(1), f.group(1)) if (m and f) else None


def check_faults(text, srcs, asked):
    """G6 rules 4-7. asked = {"none": make_faults(text), "extra": ..., "cflags": ...} (the probe's answers for THIS text)."""
    bad = []
    want = {"none": "", "extra": "ZZ_FAULT_EXTRA", "cflags": "ZZ_FAULT_CFLAGS"}
    for k, w in want.items():
        a = asked.get(k)
        if a is None:
            bad.append("G6: make could not be asked what BUILD_FAULTS is (%s) — the fault naming is unverified" % k)
        elif a[0] != w or ('"%s"' % w) not in a[1]:
            bad.append("G6: with %s, make names %r and passes %r — want %r: a fault build would not say so"
                       % ({"none": "no fault define", "extra": "EXTRA=-D" + want["extra"],
                           "cflags": "CFLAGS += -D" + want["cflags"]}[k], a[0], a[1], w))
    m = re.search(r"^monitor\.elf:[^\n]*\n\t([^\n]*)", text, re.M)
    if not m or "$(FAULTFLAG)" not in m.group(1).split():
        bad.append("G6: monitor.elf's compile line does not pass $(FAULTFLAG) — the image is never told which faults it carries")
    if re.search(r"^\.buildver:", text, re.M):
        rule = text[text.index(".buildver:"):text.index(".buildver:") + 400]
        if "$(BUILD_FAULTS)" not in rule:
            bad.append("G6: .buildver does not carry BUILD_FAULTS — adding or dropping a fault define would not relink")
    cs = srcs.get(fwsrc.path("cmd_sys.inc.c"), "")
    i = cs.find("static void cmd_id(void)")
    if i < 0 or "puts_(BUILD_FAULTS)" not in cs[i:i + 1200]:
        bad.append("G6: cmd_id does not print BUILD_FAULTS — `id` on a fault build reads like a release")
    if "return BUILD_VER_SHOWN;" not in srcs.get(fwsrc.path("about.inc.c"), ""):
        bad.append("G6: the About page's Build row does not show BUILD_VER_SHOWN")
    if "ui_boot_begin(BUILD_VER_SHOWN," not in srcs.get(fwsrc.path("main.c"), ""):
        bad.append("G6: the boot screen does not show BUILD_VER_SHOWN")
    for f, n in defined_fault_switches(srcs):
        bad.append("G6: %s #defines %s — a fault switch compiled in WITHOUT a name (BUILD_FAULTS sees only -D flags)" % (f, n))
    return bad


def ask_all(text):
    cf = re.sub(r"^(EXTRA\s*\?=.*)$", r"\1\nCFLAGS += -DZZ_FAULT_CFLAGS", text, count=1, flags=re.M)
    return {"none": make_faults(text), "extra": make_faults(text, "-DZZ_FAULT_EXTRA"), "cflags": make_faults(cf)}


def default_goal(mkdir=MON):
    """Ask make, rather than guessing from the text — the goal is whatever make resolves."""
    try:
        out = subprocess.run(["make", "-p", "-n", "--no-print-directory"], cwd=mkdir,
                             capture_output=True, text=True, timeout=120).stdout
    except Exception as e:
        return "?? (%s)" % e
    m = re.search(r"^\.DEFAULT_GOAL\s*:=\s*(\S+)", out, re.M)
    return m.group(1) if m else "??"


def check(text, goal):
    bad = []
    if goal != "all":
        bad.append("make's DEFAULT GOAL is '%s', expected 'all'. A bare `make` then builds the wrong "
                   "thing (or nothing) and leaves the PREVIOUS binary in place — which reads as a "
                   "stale stamp and gets blamed on the flash. Move any FORCE:/helper rule BELOW "
                   "`all:`." % goal)

    m = re.search(r"^monitor\.elf:([^\n]*)$", text, re.M)
    if not m:
        bad.append("no monitor.elf rule found")
    elif ".buildver" not in m.group(1).split("|")[0].split():   # a TOKEN, not a substring (R-C5)
        bad.append("monitor.elf does not depend on .buildver — the git stamp is not a build input, so "
                   "`git commit && make` is a NO-OP and ships the previous commit's stamp.")

    if not re.search(r"^\.buildver:", text, re.M):
        bad.append(".buildver rule is missing")
    elif "BUILD_VER" not in text[text.index(".buildver:"):text.index(".buildver:") + 400]:
        bad.append(".buildver rule does not write BUILD_VER")
    return bad


def selftest():
    text = open(MK, encoding="utf-8").read()
    goal = default_goal()
    if check(text, goal):
        print("selftest: the CURRENT tree already fails:")
        for b in check(text, goal):
            print("   " + b)
        return 1
    rc = 0
    # the injection edits the PARSED rule, not a copy of its text: replacing a literal copy of the whole prerequisite
    # line becomes a silent no-op the moment that line changes, so the UNCHANGED Makefile is "the fault" and the
    # selftest reports MISSED for a gate that still works (R-C5: an injection must prove it applied).
    def edit_rule(t, swap):
        def sub(mm):
            pre, bar, rest = mm.group(1).partition("|")
            return "monitor.elf:" + " ".join(swap(w) for w in pre.split() if swap(w) is not None) + " " + bar + rest
        return re.sub(r"^monitor\.elf:([^\n]*)$", sub, t, count=1, flags=re.M)
    for label, swap in ((".buildver dropped from monitor.elf's prerequisites", lambda w: None if w == ".buildver" else w),
                        ("a prerequisite that only CONTAINS .buildver (a token, not a substring)",
                         lambda w: ".buildver_old" if w == ".buildver" else w)):
        bad_text = edit_rule(text, swap)
        if bad_text == text:
            print("  INJECTION DID NOT APPLY (%s): .buildver is not a token of monitor.elf's prerequisites" % label); rc = 1
        elif check(bad_text, goal):
            print("  caught: " + label)
        else:
            print("  MISSED: " + label); rc = 1
    if check(text, "FORCE"):
        print("  caught: FORCE became the default goal (the rule placed above `all:`)")
    else:
        print("  MISSED: FORCE became the default goal"); rc = 1
    if check(re.sub(r"^\.buildver:.*$", "unused:", text, count=1, flags=re.M), goal):
        print("  caught: the .buildver rule removed")
    else:
        print("  MISSED: the .buildver rule removed"); rc = 1
    # every rule reintroduced, on the Makefile (asked of make again) or on the sources (in memory)
    srcs = image_sources()
    asked = ask_all(text)
    if check_faults(text, srcs, asked):
        print("  the CURRENT tree fails G6: %s" % check_faults(text, srcs, asked)); return 1
    mk_cases = (
        ("G6 the compile line drops $(FAULTFLAG)", " $(FAULTFLAG) -DMON_ZTEXT -E main.c", " -DMON_ZTEXT -E main.c"),
        ("G6 BUILD_FAULTS names nothing", "BUILD_FAULTS = $(strip $(foreach f,$(CFLAGS) $(EXTRA),", "BUILD_FAULTS = $(strip $(foreach f,,"),
        ("G6 BUILD_FAULTS reads EXTRA only (a CFLAGS arm unnamed — the K1-off shape)",
         "$(foreach f,$(CFLAGS) $(EXTRA),", "$(foreach f,$(EXTRA),"),
        ("G6 .buildver does not carry the fault set", "@echo '$(BUILD_VER) $(BUILD_FAULTS)' > $@.tmp", "@echo '$(BUILD_VER)' > $@.tmp"),
    )
    for label, a, b in mk_cases:
        bt = text.replace(a, b, 1)
        if bt == text:
            print("  INJECTION DID NOT APPLY (%s)" % label); rc = 1; continue
        hit = check_faults(bt, srcs, ask_all(bt))
        print("  %s: %s" % ("caught" if hit else "MISSED", label)); rc |= 0 if hit else 1
    p = lambda n: fwsrc.path(n)
    src_cases = (
        ("G6 `id` stops printing BUILD_FAULTS", p("cmd_sys.inc.c"), "puts_(BUILD_FAULTS)", "puts_(\"\")"),
        ("G6 the About page shows the bare hash", p("about.inc.c"), "return BUILD_VER_SHOWN;", "return BUILD_VER;"),
        ("G6 the boot screen shows the bare hash", p("main.c"), "ui_boot_begin(BUILD_VER_SHOWN,", "ui_boot_begin(BUILD_VER,"),
        ("G6 a fault switch #defined in an image source", p("main.c"), "#include \"cmd_sys.inc.c\"",
         "#define PTT_FAULT_PERMIT_PER_PRESS\n#include \"cmd_sys.inc.c\""),
    )
    for label, f, a, b in src_cases:
        ms = dict(srcs)
        if a not in ms.get(f, ""):
            print("  INJECTION DID NOT APPLY (%s): %r not in %s" % (label, a, os.path.basename(f))); rc = 1; continue
        ms[f] = ms[f].replace(a, b, 1)
        hit = check_faults(text, ms, asked)
        print("  %s: %s" % ("caught" if hit else "MISSED", label)); rc |= 0 if hit else 1
    # the gate run INSIDE a deliberate fault build (`make EXTRA=-D..._FAULT_...`): make's MAKEFLAGS and an EXTRA in the
    # environment must not reach the probe. Both channels at once.
    keep = {k: os.environ.get(k) for k in ("MAKEFLAGS", "EXTRA")}
    os.environ["MAKEFLAGS"] = " -- EXTRA=-DZZ_FAULT_INHERITED"; os.environ["EXTRA"] = "-DZZ_FAULT_INHERITED"
    try:
        inherited = check_faults(text, srcs, ask_all(text))
    finally:
        for k, v in keep.items():
            if v is None: os.environ.pop(k, None)
            else: os.environ[k] = v
    if inherited:
        print("  FALSE ALARM: the gate run inside a fault build (MAKEFLAGS / EXTRA inherited) refused it: %s" % inherited[0]); rc = 1
    else:
        print("  not refused (correct): the gate run inside a deliberate fault build (inherited MAKEFLAGS + EXTRA)")
    ms = dict(srcs); ms[p("main.c")] = ms[p("main.c")] + "\n#define ZZ_FAULT_SIZE 4u\n"   # a constant, never tested: NOT a switch
    if check_faults(text, ms, asked):
        print("  FALSE ALARM: a constant containing _FAULT_ (never #ifdef'd) was refused"); rc = 1
    else:
        print("  not refused (correct): a constant that merely contains _FAULT_")
    print("selftest: %s" % ("PASS" if rc == 0 else "FAIL"))
    return rc


def main():
    if "--selftest" in sys.argv:
        return selftest()
    text = open(MK, encoding="utf-8").read()
    goal = default_goal()
    bad = check(text, goal) + check_faults(text, image_sources(), ask_all(text))
    if bad:
        print("check_build_stamp FAILED:")
        for b in bad:
            print("   " + b)
        return 1
    print("build stamp: .buildver is a prerequisite of monitor.elf (a commit forces a rebuild); "
          "default goal is 'all'; a fault define is NAMED in the image (BUILD_FAULTS)")
    return 0


if __name__ == "__main__":
    sys.exit(main())

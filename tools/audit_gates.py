#!/usr/bin/env python3
"""audit_gates — which build gates are actually PROVEN, and which merely pass?

A check that has never failed on data it was written for is an assumption (R-C3), and a vacuous gate is worse than an
absent one — it reads as coverage, and work gets built on top of it (a manifest test that matched SUBSTRINGS and hid 14
undocumented commands; a gate that flagged a function's own definition; gates that failed on their first contact with
real data).

This does not judge whether a gate checks the RIGHT thing; that needs a human reading it. It answers
the mechanical questions, which are the ones nobody has asked:

  1. PROOF      — does the gate carry the project's `--selftest` convention?
  2. LIVE       — does that selftest actually PASS today? (A selftest nothing runs is not evidence: self-checks the
                  build never ran have rotted.)
  3. WIRED      — is the gate an order-only prerequisite of `make`? (a gate nothing runs rots)
  4. GREEN      — does the gate itself pass on the current tree?

Note: IT DELIBERATELY DOES NOT SCORE "quality". A gate can have a passing selftest and still be vacuous. What this
produces is the TRIAGE LIST for a human pass, ordered so the ones with
no proof at all are read first.
"""
import os, re, subprocess, sys
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.normpath(os.path.join(HERE, ".."))
MK = fwsrc.path("Makefile")
TIMEOUT = 900       # per proof; generous because they now run 8 at a time beside make -j's other gates

# Note: DISPATCH, NOT MENTION. `"--selftest" in src` is a CONTAINMENT test: a gate that carries the string only inside a
# comment ("self-test hook: --selftest proves...") would count as proven, and running it with an argument it ignores
# exits 0 — a tool auditing for vacuous checks, failing open in exactly the way it audits for (R-C5).
HAS_SELFTEST = re.compile(r'["\']--selftest["\']\s*(?:in|==)|add_argument\(\s*["\']--selftest')

def wired_targets():
    """Every target named as an order-only prerequisite of monitor.elf, plus its recipe body."""
    mk = open(MK, encoding="utf-8").read()
    m = re.search(r"^monitor\.elf:.*?\|(.*)$", mk, re.M)
    names = set(m.group(1).split()) if m else set()
    if "$(GATES)" in names:                      # the list lives in GATES := ... since #133 (hotpath-update links without it)
        g = re.search(r"^GATES\s*:=\s*(.*)$", mk, re.M)
        names = (names - {"$(GATES)"}) | (set(g.group(1).split()) if g else set())
    bodies = {}
    for mm in re.finditer(r"^([a-zA-Z0-9_]+):\n((?:\t.*\n)+)", mk, re.M):
        bodies[mm.group(1)] = mm.group(2)
    return names, bodies

# gates that legitimately carry no --selftest, each with WHY. An entry here is a decision, not an omission.
NO_SELFTEST = {}

def selftests_only():
    """Run every gate's --selftest and FAIL if any does not pass.

    THIS FIXES THE CAUSE: a gate's proof that NOTHING RUNS rots while the gate prints PASS on every build (an injection
    anchor dead since a reformat, a selftest reporting MISSED, a gate blind to 20 slots after a refactor). `make` runs
    the gates; this runs their proofs. A proof nobody runs is not a proof; it is a comment that looks like one."""
    fails, todo = [], []
    for g in sorted(f for f in os.listdir(HERE) if f.startswith("check_") and f.endswith(".py")):
        if not HAS_SELFTEST.search(open(os.path.join(HERE, g), encoding="utf-8").read()):
            # a gate with no proof is not SKIPPED SILENTLY (it would pass this audit by having nothing to run): it
            # fails unless NO_SELFTEST names it with the reason it needs none.
            if g not in NO_SELFTEST:
                fails.append((g, "has no --selftest and is not in audit_gates.NO_SELFTEST (add a proof, or a reason)"))
            continue
        todo.append(g)

    def one(g):
        try:
            r = subprocess.run([sys.executable, g, "--selftest"], cwd=HERE,
                               capture_output=True, timeout=TIMEOUT)
            if r.returncode != 0:
                return (g, (r.stdout + r.stderr).decode("utf-8", "replace")[-400:])
        except subprocess.TimeoutExpired:
            return (g, "TIMED OUT after %ds" % TIMEOUT)
        return None
    # ALL CORES (#133, measured 2026-12-04): one at a time these 94 proofs took 20.7 min of a 43-min build, 8 at a time
    # 4.9 min. Each is its own process on its own scratch copy, so they are independent; results are reported in name
    # order whatever finishes first, so the output does not depend on the schedule.
    from concurrent.futures import ThreadPoolExecutor
    with ThreadPoolExecutor(max_workers=os.cpu_count() or 2) as ex:
        fails += [f for f in ex.map(one, todo) if f]
    ran = len(todo)
    for g, out in fails:
        print("FAIL: %s --selftest does not pass:" % g)
        for ln in out.strip().splitlines()[-6:]:
            print("        " + ln)
    if fails:
        print("audit_gates: %d of %d gate selftest(s) FAILING — a gate whose own proof does not run "
              "is an assumption (CLAUDE.md PASS 3)." % (len(fails), ran))
        return 1
    print("audit_gates: %d gate selftest(s) all pass" % ran)
    return 0


def main():
    if "--selftests" in sys.argv:
        return selftests_only()
    names, bodies = wired_targets()
    # which gate script does each wired target invoke?
    wired_scripts = set()
    for t in names:
        for s in re.findall(r"([a-z0-9_]+\.py)", bodies.get(t, "")):
            wired_scripts.add(s)

    gates = sorted(f for f in os.listdir(HERE) if f.startswith("check_") and f.endswith(".py"))
    rows = []
    for g in gates:
        src = open(os.path.join(HERE, g), encoding="utf-8").read()
        has_st = bool(HAS_SELFTEST.search(src))
        st = "n/a"
        if has_st:
            try:
                r = subprocess.run([sys.executable, g, "--selftest"], cwd=HERE,
                                   capture_output=True, timeout=TIMEOUT)
                st = "PASS" if r.returncode == 0 else "FAIL"
            except subprocess.TimeoutExpired:
                st = "TIMEOUT"
        try:
            r = subprocess.run([sys.executable, g], cwd=HERE, capture_output=True, timeout=TIMEOUT)
            green = "PASS" if r.returncode == 0 else "FAIL"
        except subprocess.TimeoutExpired:
            green = "TIMEOUT"
        rows.append((g, has_st, st, g in wired_scripts, green))

    print("%-34s %-6s %-8s %-6s %s" % ("GATE", "PROOF", "SELFTEST", "WIRED", "GREEN"))
    print("-" * 74)
    for g, has_st, st, wired, green in rows:
        print("%-34s %-6s %-8s %-6s %s" % (g, "yes" if has_st else "NONE", st,
                                           "yes" if wired else "NO", green))

    noproof = [r[0] for r in rows if not r[1]]
    rotted  = [r[0] for r in rows if r[1] and r[2] != "PASS"]
    unwired = [r[0] for r in rows if not r[3]]
    red     = [r[0] for r in rows if r[4] == "FAIL"]
    print("\n%d gates. %d with NO recorded proof, %d whose selftest does NOT pass, "
          "%d not wired into the build, %d failing now."
          % (len(rows), len(noproof), len(rotted), len(unwired), len(red)))
    for label, lst in (("NO PROOF — read these first", noproof),
                       ("SELFTEST ROTTED — worse than none, it reads as proof", rotted),
                       ("NOT WIRED — a gate nothing runs rots", unwired),
                       ("FAILING ON THE CURRENT TREE", red)):
        if lst:
            print("\n%s (%d):" % (label, len(lst)))
            for x in lst:
                print("   " + x)
    return 0

if __name__ == "__main__":
    sys.exit(main())

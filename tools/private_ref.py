#!/usr/bin/env python3
"""private_ref.py — the one rule for a gate whose reference is a file that is not distributed: the stock firmware image, a
stock capture, the maintainer's research notes or the private repository's history. A public tree cannot run that check, so
there the gate says so loudly and passes; the maintainer's tree must never skip it, so there a missing file is a failure.

  private_ref.path(rel)             <repository>/<private directory>/<rel>: the one place the private directory is named (a
                                    flat copy of tools/ with the file beside it, as on the bench host, finds it there)
  private_ref.D878_IMAGE            the stock D878 application image (flash base 0x08004000) most stock-derived gates read
  private_ref.RULES_DOC             the maintainer's full rule reference, which the private CLAUDE.md indexes
  private_ref.py --path REL         print path(REL): how the Makefile finds the stock image without naming the private tree
  private_ref.py --run REL WHAT [ARG...]
                                    a check that itself lives in the private tree (its subject is the private history):
                                    need(path(REL), WHAT), then run it with ARGs and exit with its status
  private_ref.need(path, what)      -> path, when it exists. Otherwise: in a public tree a loud SKIPPED line and exit 0; in the
                                    maintainer's tree FAIL and exit 1 (a gate there must not pass by checking nothing)
  private_ref.find(path, what)      the same, but in a public tree it returns None after the SKIPPED line, so a gate can still
                                    run the checks that need no private file and leave out only the one that does
  private_ref.private_only(what)    for a check whose reference is the private tree itself: in a public tree SKIPPED and
                                    exit 0, in the maintainer's tree nothing
  private_ref.recorded(rel)         where a bench tool KEEPS a reference it records and reads back (a golden capture, a
                                    frozen calibration): path(rel) in the maintainer's tree, else beside the tools
  private_ref.is_private()          whether this is the maintainer's tree (its private directory sits beside tools/)
  private_ref.py --selftest         both outcomes in scratch trees: for this module, and for every gate that calls it

`what` names the missing reference in words ("the stock image", "a stock capture"); the SKIPPED line reads
"<gate>: SKIPPED — needs <what> (not distributed)". Paths are printed relative to the repository."""
import os, re, shutil, subprocess, sys, tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
PRIVATE_DIR = "anytone-research"
STOCK_IMAGE = "the stock image"
STOCK_CAPTURE = "a stock capture"


def is_private(root=ROOT):
    return os.path.isdir(os.path.join(root, PRIVATE_DIR))


def path(rel, root=ROOT):
    p = os.path.join(root, PRIVATE_DIR, rel)
    flat = os.path.join(HERE, os.path.basename(rel))
    return flat if not os.path.exists(p) and root == ROOT and os.path.exists(flat) else p


D878_IMAGE = path("re/R4_878_backup/d878uv_v400_stock_raw.bin")
RULES_DOC = path("docs/standing-rules.md")          # the maintainer's full rule reference (CLAUDE.md is its index)


def _gate():
    return os.path.splitext(os.path.basename(sys.argv[0] or "gate"))[0]


def _rel(p):
    p = os.path.abspath(p)
    return os.path.relpath(p, ROOT) if p.startswith(ROOT + os.sep) else os.path.basename(p)


def find(p, what=STOCK_IMAGE, root=ROOT):
    """-> p when it exists; None in a public tree (after a loud SKIPPED line); exit 1 in the maintainer's tree."""
    if p and os.path.exists(p):
        return p
    if is_private(root):
        print("*** %s: FAIL — %s is missing from this tree (%s); the maintainer's tree must run this check"
              % (_gate(), what, _rel(p)))
        sys.exit(1)
    print("*** %s: SKIPPED — needs %s (not distributed): %s" % (_gate(), what, _rel(p)))
    return None


def need(p, what=STOCK_IMAGE, root=ROOT):
    """-> p when it exists; otherwise exit 0 (public tree, SKIPPED) or exit 1 (the maintainer's tree, FAIL)."""
    if find(p, what, root) is None:
        sys.exit(0)
    return p


def private_only(what, root=ROOT):
    """A check whose reference is the private tree itself: SKIPPED + exit 0 in a public tree, a no-op in the maintainer's."""
    if not is_private(root):
        print("*** %s: SKIPPED — needs %s (not distributed)" % (_gate(), what))
        sys.exit(0)


def recorded(rel, root=ROOT):
    """Where a tool keeps a reference it RECORDS on a bench and reads back later: path(rel) in the maintainer's tree; in any
    other tree a file of the same name beside the tools (where path(rel) finds it again), so recording one never creates
    the private directory — which would make every gate treat that tree as the maintainer's."""
    return path(rel, root) if is_private(root) else os.path.join(HERE, os.path.basename(rel))


CALL = re.compile(r"\bprivate_ref\.(?:need|find|private_only)\s*\(")


def callers(tools=HERE):
    """Every script in tools/ that calls need / find / private_only (its own module excluded)."""
    return sorted(f for f in os.listdir(tools) if f.endswith(".py") and f != os.path.basename(__file__)
                  and CALL.search(open(os.path.join(tools, f), encoding="utf-8", errors="ignore").read()))


def _tree(d, private, tools_src=HERE):
    """A scratch repository: tools/ copied, the firmware and crypto library linked read-only, and (private) an EMPTY private
    directory, so every private reference a gate looks for is missing."""
    shutil.copytree(tools_src, os.path.join(d, "tools"), ignore=shutil.ignore_patterns("__pycache__", "results"))
    for name in ("firmware", "crypto-core", "bench", "docs", "assets"):
        if os.path.isdir(os.path.join(ROOT, name)):
            os.symlink(os.path.join(ROOT, name), os.path.join(d, name))
    for name in os.listdir(ROOT):                 # the root pages (README.md, CONTRIBUTING.md, CLAUDE.md, ...): small text
        if name.endswith(".md") or name in ("LICENSE", "NOTICE"):
            shutil.copy(os.path.join(ROOT, name), d)
    if private:
        os.makedirs(os.path.join(d, PRIVATE_DIR))
    return d


def _run(d, script, *args, env=None):
    r = subprocess.run([sys.executable, os.path.join(d, "tools", script)] + list(args), cwd=os.path.join(d, "tools"),
                       capture_output=True, text=True, timeout=180, env=env)
    return r.returncode, r.stdout + r.stderr


def selftest():
    bad = 0

    def check(name, ok, got=""):
        nonlocal bad
        bad += not ok
        print("  %-66s %s" % (name, "ok" if ok else "*** WRONG %s" % got[-300:]))

    probe = ("import sys, private_ref as P\n"
             "mode = sys.argv[1]\n"
             "if mode == 'need': P.need(P.path('re/absent.bin')); print('RAN')\n"
             "if mode == 'have': P.need(P.path('re/here.bin')); print('RAN')\n"
             "if mode == 'find': print('GOT', P.find(P.path('re/absent.bin'))); print('RAN')\n"
             "if mode == 'only': P.private_only(\"the private repository's history\"); print('RAN')\n"
             "if mode == 'rec': print('REC', P.recorded('golden/x.json'))\n")
    here = os.path.basename(__file__)
    for private in (False, True):
        with tempfile.TemporaryDirectory() as d:
            os.makedirs(os.path.join(d, "tools"))
            shutil.copy(__file__, os.path.join(d, "tools"))
            with open(os.path.join(d, "tools", "probe_gate.py"), "w") as f:
                f.write(probe)
            if private:
                os.makedirs(os.path.join(d, PRIVATE_DIR, "re"))
                open(os.path.join(d, PRIVATE_DIR, "re", "here.bin"), "w").close()
            tag = "maintainer's tree" if private else "public tree"
            rc, out = _run(d, "probe_gate.py", "need")
            if private:
                check("%s, reference missing: need() FAILS (rc 1, no SKIPPED)" % tag,
                      rc == 1 and "FAIL" in out and "SKIPPED" not in out and "RAN" not in out, out)
            else:
                check("%s, reference missing: need() SKIPPED, rc 0, gate body not run" % tag,
                      rc == 0 and "probe_gate: SKIPPED — needs the stock image (not distributed)" in out
                      and "RAN" not in out, out)
            rc, out = _run(d, "probe_gate.py", "find")
            if private:
                check("%s, reference missing: find() FAILS" % tag, rc == 1 and "RAN" not in out, out)
            else:
                check("%s, reference missing: find() -> None, SKIPPED, the rest runs" % tag,
                      rc == 0 and "GOT None" in out and "SKIPPED" in out and "RAN" in out, out)
            rc, out = _run(d, "probe_gate.py", "only")
            if private:
                check("%s: private_only() runs the gate" % tag, rc == 0 and "RAN" in out and "SKIPPED" not in out, out)
            else:
                check("%s: private_only() SKIPPED, rc 0" % tag, rc == 0 and "SKIPPED" in out and "RAN" not in out, out)
            rc, out = _run(d, "probe_gate.py", "rec")
            want = os.path.join(d, PRIVATE_DIR, "golden", "x.json") if private else os.path.join(d, "tools", "x.json")
            check("%s: recorded() keeps it %s" % (tag, "in the private directory" if private else "beside the tools"),
                  rc == 0 and ("REC " + want) in out and os.path.isdir(os.path.join(d, PRIVATE_DIR)) == private, out)
            rc, out = _run(d, here, "--run", "checks/absent_check.py", "the private history")
            if private:
                check("%s, --run of a missing private check FAILS, naming it" % tag,
                      rc == 1 and "absent_check: FAIL" in out and "SKIPPED" not in out, out)
            else:
                check("%s, --run of a private check: SKIPPED, rc 0" % tag,
                      rc == 0 and "absent_check: SKIPPED — needs the private history" in out, out)
            if private:
                rc, out = _run(d, "probe_gate.py", "have")
                check("%s, reference present: the gate runs" % tag, rc == 0 and "RAN" in out and "SKIPPED" not in out, out)
                os.makedirs(os.path.join(d, PRIVATE_DIR, "checks"))
                with open(os.path.join(d, PRIVATE_DIR, "checks", "here_check.py"), "w") as f:
                    f.write("import sys\nprint('CHECK', sys.argv[1:])\nsys.exit(3)\n")
                rc, out = _run(d, here, "--run", "checks/here_check.py", "the private history", "a1")
                check("%s, --run of a present private check: runs it, its args and status" % tag,
                      rc == 3 and "CHECK ['a1']" in out and "SKIPPED" not in out, out)

    # EVERY gate that calls the helper, run for real in both scratch trees: a gate that reads its private file before it
    # asks (a Traceback), skips in the maintainer's tree, or stays silent in a public one shows up here, not first in a
    # public build. Its --selftest must pass in a public tree (skipped, or synthetic) and must never skip in the maintainer's.
    gates = [] if "--probe-only" in sys.argv else callers()
    if gates or "--probe-only" not in sys.argv:
        check("the helper's callers were found (%d)" % len(gates), len(gates) >= 8, " ".join(gates))
    if gates:
        import fwsrc
        env = dict(os.environ, CPATH=":".join(fwsrc.incdirs()))   # what the Makefile exports for a gate's host compile
    for private in (False, True) if gates else ():
        with tempfile.TemporaryDirectory() as d:
            _tree(d, private)
            for g in gates:
                for args in ((), ("--selftest",)):
                    rc, out = _run(d, g, *args, env=env)
                    name = "%s%s, %s" % (g, " --selftest" if args else "", "maintainer's tree" if private else "public tree")
                    clean = "Traceback" not in out
                    if private and not args:
                        check(name + ": FAILS", rc != 0 and "SKIPPED" not in out and clean, out)
                    elif private:
                        check(name + ": never SKIPPED", "SKIPPED" not in out and clean, out)
                    elif not args:
                        check(name + ": SKIPPED, rc 0", rc == 0 and ": SKIPPED — needs " in out and clean, out)
                    else:
                        check(name + ": passes, rc 0", rc == 0 and clean, out)

    # The proof proves something: each way the helper could break must make the probe half above FAIL.
    if "--mutant" not in sys.argv:
        src = open(__file__).read()
        for why, old, new in [
                ("the maintainer's tree SKIPS too", "    if is_private(root):\n        print(", "    if False:\n        print("),
                ("a public tree runs the gate body after SKIPPED", "is None:\n        sys.exit(0)\n", "is None:\n        pass\n"),
                ("a public tree skips SILENTLY", '    print("*** %s: SKIPPED — needs %s (not distributed): %s"',
                 '    0 and print("*** %s: SKIPPED — needs %s (not distributed): %s"'),
                ("the private directory is never recognised", "    return os.path.isdir(os.path.join(root, PRIVATE_DIR))",
                 "    return False")]:
            mut = src.replace(old, new, 1)
            if mut == src:
                check("mutant '%s' applies" % why, False, "anchor absent"); continue
            with tempfile.TemporaryDirectory() as d:
                os.makedirs(os.path.join(d, "tools"))
                open(os.path.join(d, "tools", os.path.basename(__file__)), "w").write(mut)
                r = subprocess.run([sys.executable, os.path.join(d, "tools", os.path.basename(__file__)), "--selftest",
                                    "--mutant", "--probe-only"], capture_output=True, text=True, timeout=300)
                check("mutant '%s' -> the selftest FAILS" % why, r.returncode != 0 and "SELFTEST FAILED" in r.stdout,
                      r.stdout)
    print("SELFTEST %s" % ("FAILED" if bad else "PASSED"))
    return 1 if bad else 0


if __name__ == "__main__":
    if "--selftest" in sys.argv:
        sys.exit(selftest())
    if sys.argv[1:2] == ["--path"] and len(sys.argv) == 3:
        print(path(sys.argv[2]))
        sys.exit(0)
    if sys.argv[1:2] == ["--run"] and len(sys.argv) >= 4:
        script = path(sys.argv[2])
        sys.argv[0] = script                     # the SKIPPED / FAIL line names the check, not this helper
        need(script, sys.argv[3])
        sys.exit(subprocess.run([sys.executable, script] + sys.argv[4:]).returncode)
    print(__doc__)
    sys.exit(2)

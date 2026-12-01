#!/usr/bin/env python3
"""check_mutant_loops — every Makefile mutant loop must FAIL when a mutant does not compile, never count it as "caught".

An R-C3 proof builds each mutant and requires the test to FAIL on it. A mutant loop that runs `gcc ... -o /tmp/X_mut;`
and then `if /tmp/X_mut ...; then FAULT-INJECT FAILED` scores a mutant that did not COMPILE as "caught": the binary is
missing (the exec fails -> nonzero) or STALE from the previous mutant (which fails its test), and either way the loop
prints OK — a broken mutant indistinguishable from a proven one (R-C5: gates fail open, and quietly). The required shape
is the compile followed by `|| { echo "...BROKEN..."; exit 1; }`.

WHAT IT CHECKS, per logical recipe command (backslash continuations joined): a command that RUNS a mutant binary expecting it to
fail (`if /tmp/<name>mut... > /dev/null ...; then ... FAULT-INJECT FAILED`) must build it so that a failed compile cannot reach the run:
  * compiled in the SAME command: `|| { ...; exit 1; }` or `|| exit 1` right after the compile. `;` never stops it, and `&&` only
    looks safe: `gcc ... && if bin; then fail; fi; rm -f bin; echo ok` skips a broken mutant and the trailing echo makes the
    line exit 0 (seen in crypto-core test_interop); in a `for` loop a non-final iteration's failed chain is ignored
    outright. One explicit rule, not a judgement of what follows the chain;
  * compiled on an EARLIER recipe line of the same target (make stops on a failed line): that line must END on the compile, or
    follow it with the same explicit guard.
`--selftest` proves it on synthetic recipes (each good and bad shape) and on the REAL Makefile with one compile check removed.
"""
import os, re, sys
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)

HERE = os.path.dirname(os.path.abspath(__file__))
MK = fwsrc.path("Makefile")
# the crypto-core Makefile's mutant loops are the same class (its proofs run the v3 / control code this image ships, via
# cryptofwtests): ONE gate for both
MK_CORE = os.path.normpath(os.path.join(HERE, "..", "crypto-core", "Makefile"))
MAKEFILES = (MK, MK_CORE)

# a mutant binary RUN expecting failure: `if <bin> > <sink> ...; then [\] echo "...FAULT-INJECT FAILED` — <bin> is /tmp/... (firmware)
# or ./name (crypto-core), <sink> /dev/null or a log file
RUN_RE = re.compile(r"if\s+((?:/tmp/|\./)\S+)\s*>\s*\S+[^;]*;\s*then\s+echo\s+\"[^\"]*FAULT-INJECT FAILED")


def commands(text):
    """(first line number, logical command) for every recipe line, continuations joined."""
    out, cur, start = [], "", 0
    for i, ln in enumerate(text.split("\n"), 1):
        if not cur:
            start = i
        if ln.endswith("\\"):
            cur += ln[:-1] + " "
            continue
        out.append((start, cur + ln)); cur = ""
    if cur:
        out.append((start, cur))
    return out


def _out_re(binary):
    """`-o <binary>` — a crypto-core run of ./name compiles `-o name` (or `-o ./name`)"""
    b = binary[2:] if binary.startswith("./") else binary
    return r"-o\s+(?:\./)?" + re.escape(b) + r"(?=\s|;|\||&|$)"


def _guarded(after, in_loop=None):
    """after = the command text just past `-o <binary>`: is a failed compile an explicit exit before the run?"""
    return bool(re.match(r"(?:\s*\d?>>?\s*\S+)*\s*\|\|\s*(?:\{[^}]*\bexit\s+1\b|exit\s+1\b)", after))   # a `2>/dev/null` may sit between


def check(text):
    bad = []
    cmds = commands(text)
    for k, (n, c) in enumerate(cmds):
        for m in RUN_RE.finditer(c):
            binary = m.group(1)
            pre = c[:m.start()]
            comp = list(re.finditer(_out_re(binary), pre))
            if comp:
                head = pre[:comp[-1].start()]
                in_loop = bool(re.search(r"\bfor\s+\S+\s+in\b[^;]*;\s*do\b", head)) and not re.search(r"\bdone\b", head[head.rfind(" do "):] if " do " in head else "")
                if not _guarded(pre[comp[-1].end():], in_loop):
                    bad.append("Makefile:%d compiles %s %swithout `|| { ...; exit 1; }` / `|| exit 1` — a mutant that does not COMPILE is "
                               "scored \"caught\" or skipped" % (n, binary, "in a loop " if in_loop else ""))
                continue
            # an earlier recipe line of the same target (a line not starting with a tab ends the target)
            found = None
            for j in range(k - 1, -1, -1):
                pn, pc = cmds[j]
                if not pc.startswith("\t"):
                    break
                mm = list(re.finditer(_out_re(binary), pc))
                if mm:
                    found = (pn, pc[mm[-1].end():]); break
            if found is None:
                bad.append("Makefile:%d runs %s but no earlier line of its recipe compiles it" % (n, binary)); continue
            pn, after = found
            if not (after.strip() == "" or _guarded(after, False)):
                bad.append("Makefile:%d compiles %s and its line goes on (no `|| exit 1`): a broken mutant does not stop make" % (pn, binary))
    return bad


def selftest():
    run = '\t  if /tmp/x_mut > /dev/null 2>&1; then echo "  FAULT-INJECT FAILED: $$m passed"; exit 1; fi; done\n'
    cases = [   # (name, recipe, want flagged)
        ("loop, || exit", '\t@for m in A B; do gcc -D$$m x.c -o /tmp/x_mut || { echo "  FAULT-INJECT BROKEN: $$m"; exit 1; }; \\\n' + run, False),
        ("loop, ;", '\t@for m in A B; do gcc -D$$m x.c -o /tmp/x_mut; \\\n' + run, True),
        ("loop, &&", '\t@for m in A B; do gcc -D$$m x.c -o /tmp/x_mut && \\\n' + run, True),
        ("loop, || exit 1", '\t@for m in A B; do gcc -D$$m x.c -o /tmp/x_mut || exit 1; \\\n' + run, False),
        ("loop, 2>/dev/null || exit", '\t@for m in A B; do gcc -D$$m x.c -o /tmp/x_mut 2>/dev/null || { echo "  B"; exit 1; }; \\\n' + run, False),
        ("one line, 2>/dev/null ; (silent and open)", '\t@gcc -DA x.c -o ./x_mut 2>/dev/null; \\\n\t  if ./x_mut >/dev/null 2>&1; then echo "  FAULT-INJECT FAILED: A"; exit 1; fi\n', True),
        ("one line, && then an echo (test_interop)", '\t@gcc -DA x.c -o ./x_mut && \\\n\t  if ./x_mut >/dev/null 2>&1; then echo "  FAULT-INJECT FAILED: A"; exit 1; fi; echo ok\n', True),
        ("one line, ;", '\t@gcc -DA x.c -o /tmp/x_mut; \\\n\t  if /tmp/x_mut > /dev/null 2>&1; then echo "  FAULT-INJECT FAILED: A"; exit 1; fi\n', True),
        ("earlier line, ends on the compile", 't:\n\t@gcc -DA x.c -o /tmp/x_mut\n\t@if /tmp/x_mut > /dev/null 2>&1; then echo "  FAULT-INJECT FAILED: A"; exit 1; fi\n', False),
        ("earlier line, || exit", 't:\n\t@gcc -DA x.c -o /tmp/x_mut \\\n\t  || { echo "  FAULT-INJECT BROKEN: A"; exit 1; }\n\t@if /tmp/x_mut > /dev/null 2>&1; then echo "  FAULT-INJECT FAILED: A"; exit 1; fi\n', False),
        ("earlier line, ;", 't:\n\t@gcc -DA x.c -o /tmp/x_mut; echo built\n\t@if /tmp/x_mut > /dev/null 2>&1; then echo "  FAULT-INJECT FAILED: A"; exit 1; fi\n', True),
        ("never compiled", 't:\n\t@if /tmp/x_mut > /dev/null 2>&1; then echo "  FAULT-INJECT FAILED: A"; exit 1; fi\n', True),
    ]
    fails = []
    for name, text, want in cases:
        got = bool(check(text))
        if got != want:
            fails.append("%s: flagged=%s, want %s (%s)" % (name, got, want, check(text)))
    real = open(MK, encoding="utf-8").read()
    if check(real):
        fails.append("the real Makefile fails the gate: %s" % check(real)[:2])
    i = real.find("|| { echo \"  FAULT-INJECT BROKEN")
    if i < 0:
        fails.append("SELFTEST BROKEN: no compile check in the real Makefile to remove")
    else:
        j = real.index("}", i) + 1
        if not check(real[:i] + ";" + real[j:]):
            fails.append("the real Makefile with one compile check REMOVED passes — the gate proves nothing")
    for f in fails:
        print("  " + f)
    print("check_mutant_loops selftest: %s" % ("PASS (%d synthetic recipes + the real Makefile with a check removed)" % len(cases)
                                               if not fails else "%d FAILED" % len(fails)))
    return 1 if fails else 0


def main():
    if "--selftest" in sys.argv:
        return selftest()
    bad, loops = [], 0
    for mk in MAKEFILES:
        text = open(mk, encoding="utf-8").read()
        tag = os.path.relpath(mk, os.path.join(HERE, ".."))
        bad += [b.replace("Makefile:", tag + ":", 1) for b in check(text)]
        loops += sum(1 for _n, c in commands(text) for _m in RUN_RE.finditer(c))
    if bad:
        print("check_mutant_loops FAILED:")
        for b in bad:
            print("   " + b)
        return 1
    print("check_mutant_loops: PASS — %d mutant runs, every one compiled with an explicit failure exit" % loops)
    return 0


if __name__ == "__main__":
    sys.exit(main())

#!/usr/bin/env python3
"""cut_unused_vars — delete whole-line unused variable declarations, from a build log, safely.

WHY A TOOL AND NOT A ONE-LINER. Deleting dozens of declaration lines by hand or by regex is the shape of edit that goes
wrong. GCC reports exactly which SYMBOLS are unused; the risk is entirely in the LINE surgery, so every way that can go
wrong is a refusal here:

  R1  the line must be a COMPLETE statement — code (comments stripped) ending in ';'. A declaration
      continued on the next line would otherwise be cut in half.
  R2  the line must not open a block comment it does not close. `static x; /* note` continues onto
      the following lines, and deleting the line orphans the tail.
  R3  every g_-prefixed symbol in the line's CODE must be in the unused set. GCC warns per variable,
      so a co-declared symbol that is NOT warned is LIVE, and the line must be left alone.
  R4  braces must still balance afterwards, or nothing is written.
  R5  the LINE COUNT must be unchanged. Lines are BLANKED, never deleted: __LINE__ is baked
      into the image by sct_send/_SCT_STAMP, so a delete renumbers every later call site and
      the binary changes for reasons that have nothing to do with the dead variable.

Anything that fails a rule is REPORTED, not guessed at. Usage:
    make > /tmp/b.log 2>&1 ; python3 cut_unused_vars.py /tmp/b.log <srcdir>
    python3 cut_unused_vars.py --selftest
"""
import collections
import os
import re
import sys

WARN = re.compile(r"(?:^|/)([a-z_0-9]+\.(?:(?:inc\.)?c|h)):(\d+):\d+: warning: "
                  r"'([a-zA-Z_0-9]+)' defined but not used \[-Wunused-(?:const-)?variable", re.M)


def code_only(s):
    s = re.sub(r"/\*.*?\*/", "", s)
    s = re.sub(r"/\*.*$", "", s)
    return re.sub(r"//.*$", "", s)


def opens_unclosed_comment(s):
    return s.count("/*") > s.count("*/")


def plan(log_text, srcdir):
    warn = collections.defaultdict(lambda: collections.defaultdict(list))
    for m in WARN.finditer(log_text):
        warn[m.group(1)][int(m.group(2))].append(m.group(3))
    todo, refused = collections.defaultdict(list), []
    for f, lines in warn.items():
        p = os.path.join(srcdir, f)
        if not os.path.exists(p):
            refused.append((f, 0, "file not found")); continue
        L = open(p, errors="replace").read().splitlines()
        for ln, names in lines.items():
            if ln > len(L):
                refused.append((f, ln, "line past EOF")); continue
            raw = L[ln - 1]
            code = code_only(raw).strip()
            span_end = ln - 1
            if not code.endswith(";"):
                # R6 — a MULTI-LINE initialiser. Dead capture-replay tables are the reason (g_dmr_rxc2_steps is 51
                # lines, g_dmr_init 92): R1 alone refuses every one of them, so the largest dead objects in the tree
                # would be the ones the tool could not touch.
                # Walk to the terminating ';' at brace depth 0 over COMMENT-STRIPPED text, and refuse
                # rather than guess if it does not terminate inside a sane window.
                depth, j, done = 0, ln - 1, False
                while j < len(L) and j < ln - 1 + 500:
                    c = code_only(L[j])
                    depth += c.count("{") - c.count("}")
                    if depth == 0 and c.rstrip().endswith(";"):
                        done = True; break
                    j += 1
                if not done:
                    refused.append((f, ln, "R6 initialiser does not terminate within 500 lines")); continue
                span_end = j
                code = " ".join(code_only(x) for x in L[ln - 1:span_end + 1])
                blob = "".join(L[ln - 1:span_end + 1])
                if blob.count("/*") != blob.count("*/"):
                    refused.append((f, ln, "R6 span is not comment-balanced (%d /* vs %d */)"
                                    % (blob.count("/*"), blob.count("*/")))); continue
            if opens_unclosed_comment(raw):
                refused.append((f, ln, "R2 opens a block comment that continues")); continue
            # R3 over the whole span: a second symbol anywhere inside it must not be blanked with it.
            decl = code.split("=")[0] if "=" in code else code
            live = [g for g in dict.fromkeys(re.findall(r"\bg_[a-zA-Z_0-9]+\b", decl)) if g not in names]
            if live:
                refused.append((f, ln, "R3 declares LIVE %s alongside it" % live)); continue
            todo[f].append((ln, names, span_end))
    return todo, refused


def apply(todo, srcdir):
    total = 0
    for f, items in sorted(todo.items()):
        p = os.path.join(srcdir, f)
        L = open(p, errors="replace").read().splitlines(True)
        for ln, _names, end in sorted(items, reverse=True):   # bottom-up: earlier line numbers stay valid
            # BLANK, NEVER DELETE. sct_send/_SCT_STAMP bake __LINE__ into the image, so removing a line renumbers every
            # later call site and the binary changes (measured: a delete-based run moved voice.inc.c 3601 -> 3588
            # lines). Keeping the newline preserves the numbering, which is what makes the bindiff proof exact.
            for k in range(ln - 1, end + 1):                 # R6: `end` == ln-1 for a single line
                L[k] = "\n" if L[k].endswith("\n") else ""
        out = "".join(L)
        chk = re.sub(r"/\*.*?\*/", "", out, flags=re.S)
        if chk.count("{") != chk.count("}"):
            print("  ⛔ R4 braces unbalanced in %s — NOT WRITTEN" % f); continue
        before = open(p, errors="replace").read()
        if out.count("\n") != before.count("\n"):
            print("  ⛔ R5 line count moved in %s (%d -> %d) — NOT WRITTEN. Blanking must preserve "
                  "numbering or the __LINE__ stamps shift and bindiff can no longer prove inertness."
                  % (f, before.count("\n"), out.count("\n"))); continue
        open(p, "w").write(out)
        n = sum(len(it[1]) for it in items)
        total += n
        print("  %-22s %3d line(s), %3d variable(s)" % (f, len(items), n))
    return total


def selftest():
    import tempfile
    d = tempfile.mkdtemp()
    src = ('static uint8_t g_dead = 0;\n'
           'static uint8_t g_live = 0, g_dead2 = 0;\n'
           'static uint8_t g_multi_a,\n               g_multi_b;\n'
           'static uint8_t g_tail = 0; /* note that runs\n   onto the next line */\n'
           'void f(void){ g_live = 1; }\n'
           'static const uint8_t g_table[] = {\n  1, 2, 3,\n  4, 5, 6,\n};\n'
           'static const uint8_t g_keep[] = { 9 };\n'
           'void g(void){ (void)g_keep; }\n')
    open(os.path.join(d, "t.inc.c"), "w").write(src)
    log = ("t.inc.c:1:16: warning: 'g_dead' defined but not used [-Wunused-variable]\n"
           "t.inc.c:2:31: warning: 'g_dead2' defined but not used [-Wunused-variable]\n"
           "t.inc.c:3:16: warning: 'g_multi_a' defined but not used [-Wunused-variable]\n"
           "t.inc.c:5:16: warning: 'g_tail' defined but not used [-Wunused-variable]\n"
           "t.inc.c:8:22: warning: 'g_table' defined but not used [-Wunused-const-variable]\n")
    todo, refused = plan(log, d)
    ok = True
    got = sorted(ln for ln, _n, _e in todo.get("t.inc.c", []))
    if got != [1, 8]:
        print("  FAIL: should plan line 1 and the R6 span at 8, planned %s" % got); ok = False
    span = [e for ln, _n, e in todo.get("t.inc.c", []) if ln == 8]
    if span != [10]:                                 # 0-based index of `};` on source line 11
        print("  FAIL: R6 span end wrong: %s (want [9])" % span); ok = False
    rules = " ".join(r[2] for r in refused)
    # Note: R1 is NOT expected any more: since R6, a continued declaration is walked to its ';' and then
    # refused by R3 for its LIVE co-declarator — a better reason, and the same refusal.
    for want in ("R3", "R2"):
        if want not in rules:
            print("  FAIL: %s not exercised (refusals: %s)" % (want, rules)); ok = False
    before_lines = src.count("\n")
    apply(todo, d)
    after = open(os.path.join(d, "t.inc.c")).read()
    if after.count("\n") != before_lines:            # R5: blanking must preserve __LINE__ numbering
        print("  FAIL: line count moved %d -> %d; a delete renumbers every later __LINE__ stamp"
              % (before_lines, after.count("\n"))); ok = False
    if "g_live" not in after or "g_multi_b" not in after or "onto the next line" not in after:
        print("  FAIL: removed something it should have refused"); ok = False
    if "g_dead = 0" in after:
        print("  FAIL: did not remove the safe line"); ok = False
    if "g_table" in after or "4, 5, 6" in after:     # R6: the WHOLE span goes, not just its first line
        print("  FAIL: R6 left part of the multi-line table behind"); ok = False
    if "g_keep" not in after:
        print("  FAIL: R6 span over-reached into the next declaration"); ok = False
    print("  R2 open-comment refused, R3 live co-declarator refused, R6 multi-line span blanked whole,"
          " safe line blanked, R5 line count preserved")
    print("SELFTEST", "PASSED" if ok else "FAILED")
    return 0 if ok else 1


if __name__ == "__main__":
    if "--selftest" in sys.argv: sys.exit(selftest())
    if len(sys.argv) < 3: print(__doc__); sys.exit(2)
    todo, refused = plan(open(sys.argv[1], errors="replace").read(), sys.argv[2])
    print("planned: %d line(s) across %d file(s)" % (sum(len(v) for v in todo.values()), len(todo)))
    for f, ln, why in refused: print("  REFUSED %s:%s  %s" % (f, ln, why))
    n = apply(todo, sys.argv[2])
    print("removed %d variable(s)" % n)

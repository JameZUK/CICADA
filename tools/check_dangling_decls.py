#!/usr/bin/env python3
"""check_dangling_decls — a forward declaration with no definition is dead source the compiler cannot see.

The monitor is ONE translation unit, so every `static f(...);` must have a matching `static f(...) { }` somewhere or it
declares a function that does not exist. GCC never warns about that — an unused DECLARATION is silent — so when a
function is deleted its forward declaration survives indefinitely, and the comment block above it survives with it,
still describing live wiring ("forward-declared here so digital_tx_run (below) can call them", for a caller long gone).
Reading such a comment tells you code is wired when it is not, which is how a capability can stay invisible: an arm
whose only call site sits inside a function whose own caller is long gone.

Note: SCOPE, and why this is NOT the more general check. "A comment names a function that does not exist" measured 173
candidates on this tree, nearly all legitimate: D878 STOCK symbol names from RE, symbols in OTHER translation units
(usb_cdc_poll, aesfh_session_init), and AT1846S register bits written like calls (tx_on, rx_on). A gate at that noise
level gets disabled, so it was not built. This one is exact instead: within the single TU, a declared static with no
definition is dead BY CONSTRUCTION, no judgement and no allowlist.

Prove it: check_dangling_decls.py --selftest
"""
import glob
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
MON = fwsrc.MON
# Note: BLANK comments, never delete them: deleting shifts every line number after the first comment, and the whole
# value of this check is telling the operator WHERE (a deleting prototype reported line 677 for a declaration really on
# line 1898).
def blank_comments(s):
    out, i, n = [], 0, len(s)
    st = 0                                   # 0 code, 1 block comment, 2 line comment, 3 string, 4 char
    while i < n:
        c, nx = s[i], s[i + 1] if i + 1 < n else ""
        if st == 0:
            if c == "/" and nx == "*": st, out = 1, out + ["  "]; i += 2; continue
            if c == "/" and nx == "/": st, out = 2, out + ["  "]; i += 2; continue
            if c == '"': st = 3
            elif c == "'": st = 4
            out.append(c)
        elif st == 1:
            if c == "*" and nx == "/": st, out = 0, out + ["  "]; i += 2; continue
            out.append("\n" if c == "\n" else " ")
        elif st == 2:
            if c == "\n": st = 0; out.append("\n")
            else: out.append(" ")
        else:
            out.append(c)
            if c == "\\" and i + 1 < n: out.append(s[i + 1]); i += 2; continue
            if (st == 3 and c == '"') or (st == 4 and c == "'"):
                if len(out) > 1: st = 0
        i += 1
    return "".join(out)


ATTR = r"(?:__attribute__\s*\(\([^()]*\)\)[ \t\n]*)*"
DEF = re.compile(r"(?m)^[ \t]*" + ATTR + r"static\b[^\n;{]*?\b([a-z_][a-z0-9_]*)[ \t]*\([^;{]*\)[ \t\n]*\{")
DECL = re.compile(r"(?m)^[ \t]*" + ATTR + r"static\b[^\n;{]*?\b([a-z_][a-z0-9_]*)[ \t]*\([^;{]*\)[ \t]*;")


def strip_attrs(s):
    """Blank every `__attribute__((...))` (balanced parens, newlines kept). An attribute BETWEEN the return type and the
    name (`static uint32_t __attribute__((section(".text.dfu_crit"))) dfu_crc32(...){`) would make DEF/DECL capture
    `__attribute__` as the function's name, so such a definition would be invisible and a correct forward declaration
    of it reported dangling (and a DANGLING one in that form missed)."""
    out, i = [], 0
    while True:
        j = s.find("__attribute__", i)
        if j < 0:
            out.append(s[i:]); return "".join(out)
        k = j + len("__attribute__")
        while k < len(s) and s[k] in " \t\n":
            k += 1
        if k >= len(s) or s[k] != "(":
            out.append(s[i:k]); i = k; continue
        depth, e = 0, k
        while e < len(s):
            depth += {"(": 1, ")": -1}.get(s[e], 0)
            e += 1
            if depth == 0:
                break
        out.append(s[i:j]); out.append(re.sub(r"[^\n]", " ", s[j:e])); i = e


def scan(files):
    code = {f: strip_attrs(blank_comments(t)) for f, t in files.items()}
    defined = set()
    for s in code.values():
        defined |= set(DEF.findall(s))
    bad = []
    for f, s in sorted(code.items()):
        for m in DECL.finditer(s):
            if m.group(1) not in defined:
                bad.append((f, s.count("\n", 0, m.start()) + 1, m.group(1)))
    return defined, bad


def selftest():
    ok = True
    live = {"a.inc.c": "static int f(void);\nstatic int f(void){ return 1; }\n"}
    _, bad = scan(live)
    if bad: print("selftest FAIL: a declared+defined static was flagged: %s" % bad); ok = False
    dead = {"a.inc.c": "static int gone(void);\nstatic int f(void){ return 1; }\n"}
    _, bad = scan(dead)
    if [b[2] for b in bad] != ["gone"]: print("selftest FAIL: dangling decl not caught: %s" % bad); ok = False
    # the line-number trap the prototype fell into
    off = {"a.inc.c": "/* c\n c\n c */\nstatic int gone(void);\n"}
    _, bad = scan(off)
    if not bad or bad[0][1] != 4:
        print("selftest FAIL: line number wrong after a multi-line comment: %s (want line 4)" % bad); ok = False
    # a prototype inside a comment must not count as a declaration
    cm = {"a.inc.c": "/* static int gone(void); */\nstatic int f(void){ return 1; }\n"}
    _, bad = scan(cm)
    if bad: print("selftest FAIL: a declaration inside a COMMENT was counted: %s" % bad); ok = False
    # an attribute between the return type and the name: the definition must count, and a dangling one must not hide
    at = {"a.inc.c": "static uint32_t g(const uint8_t *p);\n"
                     "static uint32_t __attribute__((section(\".text.x\"))) g(const uint8_t *p){ return 0; }\n"}
    _, bad = scan(at)
    if bad: print("selftest FAIL: a definition with a mid-signature __attribute__ was not seen: %s" % bad); ok = False
    at2 = {"a.inc.c": "static uint32_t __attribute__((section(\".text.x\"))) gone2(int a);\nstatic int f(void){ return 1; }\n"}
    _, bad = scan(at2)
    if [b[2] for b in bad] != ["gone2"]: print("selftest FAIL: a dangling decl with a mid-signature attribute was missed: %s" % bad); ok = False
    print("check_dangling_decls selftest: %s" % ("PASS" if ok else "FAIL"))
    return 0 if ok else 1


def main():
    if "--selftest" in sys.argv:
        return selftest()
    files = {}
    for p in fwsrc.glob("*.inc.c") + [fwsrc.path("main.c")]:
        if os.path.exists(p):
            files[os.path.basename(p)] = open(p, errors="replace").read()
    if not files:
        print("check_dangling_decls: no monitor sources found — refusing to pass vacuously"); return 1
    defined, bad = scan(files)
    if bad:
        print("check_dangling_decls FAILED: %d forward declaration(s) with NO definition:" % len(bad))
        for f, ln, n in bad:
            print("   %-28s %s:%d" % (n, f, ln))
        print("   ⇒ the monitor is ONE translation unit, so each of these declares a function that does")
        print("     not exist. Delete the declaration AND the comment block above it — that comment is")
        print("     describing wiring which is gone, and a reader will believe it.")
        return 1
    print("dangling decls: none (%d static definitions scanned)" % len(defined))
    return 0


if __name__ == "__main__":
    sys.exit(main())

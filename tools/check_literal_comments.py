#!/usr/bin/env python3
"""check_literal_comments — no firmware string literal may contain a C comment token (`/*`, `*/`, `//`).

Dozens of gates in this directory read firmware source with a regex comment stripper
(`re.sub(r"/\\*.*?\\*/", "", src)`, `re.sub(r"//.*", "", ...)`) and then pin a rule on what is left. Those strippers do
not know string literals: ONE help line carrying `"0-9/*/#"` makes every naive stripper open a comment at that `/*` and
close it at the next `*/` — 47 lines later — so every rule pinned on those 47 lines checks NOTHING, and passes. This
gate keeps the class away from every gate, cheaply: if no literal ever contains a comment token, a naive stripper is
right everywhere. Scope: firmware/monitor/*.c and *.h (host test harnesses excluded — no gate strips them).

The lexer honours /* */ and // comments, character literals and string escapes, so a comment that MENTIONS a quote
or a literal that contains an escaped quote is read correctly.
    --selftest  reintroduce each fault (and the false-positive traps) and prove each is judged right
"""
import glob, os, sys
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)

HERE = os.path.dirname(os.path.abspath(__file__))
MON = fwsrc.MON
TOKENS = ("/*", "*/", "//")


def literals(src):
    """Yield (line, text) for every C string literal in `src` (comments and char literals skipped)."""
    i, n, line = 0, len(src), 1
    while i < n:
        c = src[i]
        if c == "\n":
            line += 1; i += 1; continue
        if src.startswith("/*", i):
            j = src.find("*/", i + 2); j = n if j < 0 else j + 2
            line += src.count("\n", i, j); i = j; continue
        if src.startswith("//", i):
            j = src.find("\n", i); i = n if j < 0 else j; continue
        if c == "'":
            j = i + 1
            while j < n and src[j] != "'":
                j += 2 if src[j] == "\\" else 1
            i = j + 1; continue
        if c == '"':
            j, start = i + 1, line
            while j < n and src[j] != '"':
                if src[j] == "\\":
                    j += 2; continue
                if src[j] == "\n":
                    line += 1
                j += 1
            yield start, src[i + 1:j]
            i = j + 1; continue
        i += 1


def sources():
    out = {}
    for p in sorted(fwsrc.glob("*.c") + fwsrc.glob("*.h")):
        b = os.path.basename(p)
        if "host" in b or b.endswith("_test.c"):
            continue
        out[b] = open(p, encoding="utf-8", errors="replace").read()
    return out


def check(srcs):
    err = []
    for name, src in srcs.items():
        for line, lit in literals(src):
            for tok in TOKENS:
                if tok in lit:
                    err.append("%s:%d: string literal contains %r — a regex comment stripper in a gate reads a comment "
                               "there and every rule pinned on the code after it checks nothing: %r"
                               % (name, line, tok, lit[:60]))
    return err


def selftest():
    base = sources()
    probe = "cmd_sys.inc.c" if "cmd_sys.inc.c" in base else sorted(base)[0]
    cases = [
        ("a help string with `/*`", 'static const char *zz = "keys 0-9/*/#";\n', True),
        ("a literal with `*/`", 'static const char *zz = "end */ here";\n', True),
        ("a literal with `//` (a URL)", 'static const char *zz = "see https://example";\n', True),
        ("a split literal across a line join", 'static const char *zz = "a/" "*b";\n', False),   # each part alone is clean
        ("an escaped quote before the token", 'static const char *zz = "q\\"/*";\n', True),
        ("TRAP: a comment that mentions a literal", '/* "x/*y" */\n', False),
        ("TRAP: a line comment with quotes", '// say "a//b"\n', False),
        ("TRAP: a char literal '\"' then code", "static const char zq = '\"'; static int zz = 1; // /* \n", False),
    ]
    bad = 0
    e0 = check(base)
    print("  %-52s -> %s" % ("unmutated tree", "clean" if not e0 else "*** FALSE POSITIVE: %s ***" % e0[:2]))
    bad += 1 if e0 else 0
    for why, inject, should_fail in cases:
        m = dict(base); m[probe] = base[probe] + "\n" + inject
        e = check(m)
        ok = bool(e) == should_fail
        print("  %-52s -> %s" % (why, ("caught" if e else "clean (correct)") if ok else "*** WRONG ***"))
        bad += 0 if ok else 1
    print("SELFTEST %s" % ("PASSED" if not bad else "FAILED"))
    return 1 if bad else 0


if __name__ == "__main__":
    if "--selftest" in sys.argv:
        sys.exit(selftest())
    e = check(sources())
    for x in e:
        print("FAIL: " + x)
    if e:
        print("check_literal_comments: %d FAILURE(S)" % len(e)); sys.exit(1)
    print("check_literal_comments: PASS — no firmware string literal contains /*, */ or //")

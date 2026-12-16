#!/usr/bin/env python3
"""check_fault_codes — the traceable fault codes must stay traceable.

A fault code must be one you can trace, from a bench log back to the line that raised it.

A code is only traceable if three things hold, and none of them is enforced by the compiler:
  1. every E_* constant has a row in g_fault_defs  — otherwise `fault list` and the `fault` dump print
     "(unknown code)" for a fault the firmware can actually raise, which is worse than no code at all;
  2. no two codes share a number — a duplicate makes a bench log ambiguous, permanently, and the whole
     point of a stable code is that a log from months ago still means one thing;
  3. every fault_note() call names an E_* constant rather than a bare literal — a magic number at the
     raise site is invisible to a grep for the name, which is exactly how an operator traces it.
  4. every code has a row on the user's page (docs/user/troubleshooting.md, `| E-XXXX |`), and every row there names
     a code that exists — the radio puts E-XXXX on its screen, and that page is where its owner looks it up. A new
     code was added on 2026-12-13 (E-0A01, #179) and its row had to be remembered by hand; this makes it mechanical.

The raise sites are spread across audio/sct/rf/main, and the table lives in devcheck.inc.c, so adding a fault in one
file and forgetting the other is the natural mistake.

Order-only prerequisite of the build, like the other gates.
Prove it: `python3 check_fault_codes.py --selftest`.
"""
import os
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
MON = fwsrc.MON
DEF_FILE = "devcheck.inc.c"
USER_DOC = os.path.join(HERE, "..", "docs", "user", "troubleshooting.md")
DOC_ROW = re.compile(r"^\|\s*E-([0-9A-Fa-f]{4})\s*\|", re.M)

ENUM = re.compile(r"^\s*(E_[A-Z0-9_]+)\s*=\s*(0x[0-9A-Fa-f]+)\s*,", re.M)
ROW = re.compile(r"\{\s*(E_[A-Z0-9_]+)\s*,\s*\"")
# Note: WORD BOUNDARY, NOT A SUBSTRING. Without the `\b` this also matches a function whose NAME merely ENDS in
# fault_note (a `boot_fault_note()` would trip it on its own definition, and the gate would report the definition line
# as a bare-value call site). A gate that fires on a name it was never meant to see is the same class of defect as one
# that misses a real call.
CALL = re.compile(r"\bfault_note\(\s*([^,]+?)\s*,")


def strip_comments(src):
    """Remove C comments so the gate reads CODE, not prose.

    A raise-site regex run on raw text matches the words "fault_note()" inside explanatory COMMENTS, so documenting the
    fault system would fail the very gate that guards it (the PA-runaway interlock describes itself). A gate that
    punishes comments teaches people to delete comments, which is the opposite of what this codebase wants.

    String and char literals are honoured, so a "/*" inside one cannot open a phantom comment. Newlines
    inside block comments are preserved because the ENUM pattern is line-anchored (re.M).
    """
    out = []
    i, n = 0, len(src)
    while i < n:
        c = src[i]
        if c in '"\'':
            q = c
            out.append(c)
            i += 1
            while i < n:
                if src[i] == "\\":
                    out.append(" ")
                    i += 2
                    continue
                out.append(src[i])
                if src[i] == q:
                    i += 1
                    break
                i += 1
            continue
        if c == "/" and i + 1 < n and src[i + 1] == "*":
            i += 2
            while i + 1 < n and not (src[i] == "*" and src[i + 1] == "/"):
                out.append("\n" if src[i] == "\n" else " ")
                i += 1
            i += 2
            out.append(" ")
            continue
        if c == "/" and i + 1 < n and src[i + 1] == "/":
            while i < n and src[i] != "\n":
                i += 1
            continue
        out.append(c)
        i += 1
    return "".join(out)


def analyse(mon):
    path = fwsrc.path(DEF_FILE, mon)
    if not os.path.exists(path):
        return None
    src = strip_comments(open(path, errors="replace").read())
    codes = {m.group(1): int(m.group(2), 16) for m in ENUM.finditer(src)}
    rows = [m.group(1) for m in ROW.finditer(src)]
    calls = []
    for fn in fwsrc.names(mon):
        if not fn.endswith((".inc.c", ".c")):
            continue
        text = strip_comments(open(fwsrc.path(fn, mon), errors="replace").read())
        for m in CALL.finditer(text):
            arg = m.group(1).strip()
            # the DEFINITION is not a call site: `static void fault_note(uint16_t code, ...)`. Match on
            # the argument being a parameter declaration rather than on surrounding text, so it stays
            # correct if the definition is ever reformatted.
            if re.match(r"(?:const\s+)?u?int\d*_t\s+\w+$", arg) or arg.startswith("void"):
                continue
            calls.append((fn, arg))
    return codes, rows, calls


def check(mon, doc=None):
    got = analyse(mon)
    if got is None:
        return None
    codes, rows, calls = got
    bad = []
    if doc is not None:
        if not os.path.exists(doc):
            bad.append("%s is missing — the page a radio's owner reads an E-code on" % doc)
        else:
            listed = set(int(m.group(1), 16) for m in DOC_ROW.finditer(open(doc, errors="replace").read()))
            for name, val in sorted(codes.items(), key=lambda kv: kv[1]):
                if val not in listed:
                    bad.append("%s (E-%04X) has no row on the user's troubleshooting page — the radio shows the code "
                               "and its owner cannot look it up" % (name, val))
            for val in sorted(listed - set(codes.values())):
                bad.append("the user's troubleshooting page lists E-%04X, which the firmware does not define" % val)
    for name in sorted(codes):
        if name not in rows:
            bad.append("%s is defined but has NO row in g_fault_defs — `fault` would print "
                       "\"(unknown code)\" for a fault the firmware can raise" % name)
    for name in rows:
        if name not in codes:
            bad.append("g_fault_defs names %s, which is not a defined code" % name)
    seen = {}
    for name, val in sorted(codes.items()):
        if val in seen:
            bad.append("DUPLICATE code 0x%04X: %s and %s — a bench log mentioning it is ambiguous "
                       "forever" % (val, seen[val], name))
        seen[val] = name
    for fn, arg in calls:
        if not arg.startswith("E_"):
            bad.append("%s: fault_note(%s, ...) uses a bare value, not an E_* name — invisible to a "
                       "grep for the code" % (fn, arg))
        elif arg not in codes:
            bad.append("%s: fault_note(%s, ...) names an undefined code" % (fn, arg))
    return bad, codes, calls


def main():
    r = check(MON, USER_DOC)
    if r is None:
        print("check_fault_codes: devcheck.inc.c absent — skipping")
        return 0
    bad, codes, calls = r
    if bad:
        print("check_fault_codes: FAILED")
        for b in bad:
            print("    %s" % b)
        return 1
    print("fault codes: %d defined, all in the table and on the user's page, no duplicates, %d raise site(s) all named"
          % (len(codes), len(calls)))
    return 0


def selftest():
    import shutil
    import tempfile
    d = tempfile.mkdtemp(prefix="faultgate")
    ok = True
    try:
        base = ('enum {\n'
                '    E_A = 0x0101,   /* a */\n'
                '    E_B = 0x0102,   /* b */\n'
                '};\n'
                'static const fault_def_t g_fault_defs[] = {\n'
                '    { E_A, "a" },\n'
                '    { E_B, "b" },\n'
                '};\n')
        user = 'void f(void){ fault_note(E_A, 1, 2, 0); }\n'
        page = '| Code | Meaning |\n|---|---|\n| E-0101 | a |\n| E-0102 | b |\n'
        doc = os.path.join(d, "troubleshooting.md")
        def write(defs, use, pg=page):
            open(os.path.join(d, DEF_FILE), "w").write(defs)
            open(os.path.join(d, "user.inc.c"), "w").write(use)
            open(doc, "w").write(pg)
        # Each case names the RULE it must trip (a substring of its message), not just "something failed": a case that
        # fails through a different rule proves nothing about its own (the duplicate case once failed only because
        # its page row named a code that was no longer defined).
        cases = [
            ("clean",              base, user, page, None),
            ("code with no row",   base.replace('    { E_B, "b" },\n', ""), user, page, "NO row in g_fault_defs"),
            ("duplicate number",   base.replace("E_B = 0x0102", "E_B = 0x0101"), user,
             page.replace('| E-0102 | b |\n', ''), "DUPLICATE"),
            ("bare literal raise", base, 'void f(void){ fault_note(0x0101, 1, 2, 0); }\n', page, "bare value"),
            ("undefined code",     base, 'void f(void){ fault_note(E_ZZZ, 1, 2, 0); }\n', page, "undefined code"),
            # prose describing the mechanism is NOT a raise site. Without strip_comments this case fails, which is
            # exactly how documenting the interlock would break the build.
            ("comment mentions it", base,
             '/* the ISR latches; fault_note(0x0501, ...) happens in the foreground */\n'
             'void f(void){ fault_note(E_A, 1, 2, 0); }\n', page, None),
            ("commented-out raise", base,
             '// fault_note(0x0101, 1, 2, 0);\nvoid f(void){ fault_note(E_A, 1, 2, 0); }\n', page, None),
            # rule 4: the user's page
            ("code not on the page", base, user, page.replace('| E-0102 | b |\n', ''), "has no row on the user"),
            ("page names no code",   base, user, page + '| E-0199 | gone |\n', "does not define"),
            ("code in prose only",   base, user, page.replace('| E-0102 | b |\n', 'See E-0102 below.\n'),
             "has no row on the user"),
        ]
        for what, defs, use, pg, want in cases:
            write(defs, use, pg)
            bad, _, _ = check(d, doc)
            good = (not bad) if want is None else (len(bad) == 1 and want in bad[0])
            mark = "ok" if good else "<<< WRONG"
            print("  %-20s -> %s  %s" % (what, (bad[0][:58] if bad else "clean"), mark))
            ok &= good
    finally:
        shutil.rmtree(d, ignore_errors=True)
    print("SELFTEST", "PASSED" if ok else "FAILED")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(selftest() if "--selftest" in sys.argv else main())

#!/usr/bin/env python3
"""cut_function — delete a C function DEFINITION by brace-matching, safely.

WHY THIS EXISTS AS A TOOL. Hand-rolled function deletion goes wrong in two characteristic ways:
  1. slicing from km_lcd to the next function swallows km_pin, which sits between them;
  2. anchoring on `render_dashboard` matches its FORWARD DECLARATION, takes the next `{` — which
     belongs to a different function — and removes stock_indicator_update and friends.
Both can be silent deletions of live code. The fix is not "be more careful"; it is a tool with the
invariants built in.

INVARIANTS, each closing one of those failure modes:
  - anchors ONLY on a definition: `static ... name(...)` followed by `{`, never by `;`
  - REFUSES when the name has 0 or >1 definitions, rather than guessing which
  - brace-matches from the definition's OWN opening brace, so nothing between functions is caught
  - skips braces inside strings, chars and comments — a `{` in a string literal must not count
  - prints the exact byte range and the first/last line removed, so the diff is checkable
  - --check verifies the file still has balanced braces afterwards

Usage:
  python3 cut_function.py <file> <name> [<name> ...]     # delete
  python3 cut_function.py --selftest
"""
import re
import sys


def _spans(src):
    """-> a list of (start,end) byte ranges that are string/char/comment, to be ignored."""
    out, i, n = [], 0, len(src)
    while i < n:
        c, nx = src[i], src[i+1] if i+1 < n else ""
        if c == "/" and nx == "*":
            j = src.find("*/", i+2); j = n if j < 0 else j+2; out.append((i, j)); i = j; continue
        if c == "/" and nx == "/":
            j = src.find("\n", i); j = n if j < 0 else j; out.append((i, j)); i = j; continue
        if c in "\"'":
            q, j = c, i+1
            while j < n:
                if src[j] == "\\": j += 2; continue
                if src[j] == q: j += 1; break
                j += 1
            out.append((i, j)); i = j; continue
        i += 1
    return out


def _masked(src):
    """src with string/char/comment bytes replaced by spaces (length preserved)."""
    b = list(src)
    for a, z in _spans(src):
        for k in range(a, min(z, len(b))):
            if b[k] != "\n": b[k] = " "
    return "".join(b)


def find_def(src, name):
    """-> (start,end) of the whole definition, or None. Never matches a prototype."""
    m_src = _masked(src)
    hits = []
    # Tolerate a GCC ATTRIBUTE PREFIX. hw_dmr_tx_direct is written
    #   `__attribute__((noinline)) static int hw_dmr_tx_direct(...)`, so a bare `static` anchor finds
    #   0 definitions and REFUSES (correctly — it refuses rather than guessing). The same blind
    #   spot makes a `^static` grep misreport such a function as "deleted from source".
    #   A nested/complex attribute still will not match, and that still refuses: safe either way.
    for m in re.finditer(r"(?:^|\n)([ \t]*(?:__attribute__\s*\(\([^()]*\)\)\s*)*static[^\n;{]*?\b%s\s*\([^;{]*\)\s*)\{" % re.escape(name), m_src):
        hits.append(m)
    if len(hits) != 1:
        return None, len(hits)
    m = hits[0]
    start = m.start(1)
    b = m.end() - 1                     # the definition's own '{'
    d, j = 0, b
    while j < len(m_src):
        ch = m_src[j]
        if ch == "{": d += 1
        elif ch == "}":
            d -= 1
            if d == 0: break
        j += 1
    end = src.find("\n", j)
    end = len(src) if end < 0 else end + 1
    return (start, end), 1


def cut(path, names, verbose=True):
    src = open(path).read()
    removed = []
    for name in names:
        span, nhits = find_def(src, name)
        if span is None:
            print("  REFUSED %-24s %d definitions found (need exactly 1)" % (name, nhits))
            continue
        a, z = span
        first = src[:a].count("\n") + 1
        last = src[:z].count("\n")
        src = src[:a] + src[z:]
        removed.append((name, z - a, first, last))
        if verbose:
            print("  cut %-24s %6d bytes  lines %d..%d" % (name, z - a, first, last))
    m = _masked(src)
    if m.count("{") != m.count("}"):
        print("  ⛔ BRACES UNBALANCED after cutting %s — NOT WRITING" % path)
        return None
    open(path, "w").write(src)
    return removed


def selftest():
    src = '''static void keep_me(void){ int x=1; }
/* static void commented_out(void){ } */
static void target(int a);                 /* prototype must NOT match */
__attribute__((noinline)) static int attr_target(void){ return 1; }   /* attribute prefix must match */
static void between(void){ char *s = "}{"; (void)s; }
static void target(int a){
    if(a){ int y = 2; (void)y; }
}
static void also_keep(void){ }
'''
    ok = True
    span, n = find_def(src, "target")
    if span is None:
        print("  FAIL: target not found uniquely (n=%d)" % n); ok = False
    else:
        out = src[:span[0]] + src[span[1]:]
        for must in ("keep_me", "between", "also_keep", "static void target(int a);"):
            if must not in out:
                print("  FAIL: removed too much — lost %r" % must); ok = False
        if "if(a)" in out:
            print("  FAIL: body not removed"); ok = False
    # a name with two definitions must be refused, not guessed
    two = src + "\nstatic void target(int a){ }\n"
    if find_def(two, "target")[0] is not None:
        print("  FAIL: two definitions should be REFUSED"); ok = False
    # a brace inside a string must not confuse the matcher
    if find_def(src, "between")[0] is None:
        print("  FAIL: string-literal braces broke the matcher"); ok = False
    # an __attribute__ prefix must still be recognised as a DEFINITION (a bare `static` anchor refuses it as
    #   "0 definitions").
    aspan, an = find_def(src, "attr_target")
    if aspan is None:
        print("  FAIL: __attribute__((noinline)) prefix not matched (n=%d)" % an); ok = False
    elif "return 1;" in src[:aspan[0]] + src[aspan[1]:]:
        print("  FAIL: attributed body not removed"); ok = False
    print("  prototype ignored, neighbours intact, string braces safe, ambiguity refused,"
          " __attribute__ prefix matched")
    print("SELFTEST", "PASSED" if ok else "FAILED")
    return 0 if ok else 1


if __name__ == "__main__":
    if "--selftest" in sys.argv: sys.exit(selftest())
    if len(sys.argv) < 3: print(__doc__); sys.exit(2)
    sys.exit(0 if cut(sys.argv[1], sys.argv[2:]) is not None else 1)

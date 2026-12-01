#!/usr/bin/env python3
"""cmd_inventory — map the monitor's ENTIRE serial command surface, and find the overlaps.

WHY. The monitor grows one command at a time, and the whole surface is never seen at once: 59 cmd_* handlers and ~340
subcommand string compares spread across 20 .inc.c files that share one translation unit. Duplicated and
near-duplicated commands are invisible at that scale by reading, which is how you end up with two spellings of the same
thing (`vol`/`volume`), two commands that set the same global from different files, and — worst — a SECOND dispatch
entry for a name already claimed earlier in the same else-if chain, which is simply unreachable code that reads like a
feature.

This derives the surface from the source instead of from memory, so the refactor can be argued from data.

WHAT IT REPORTS
  1. every interpreter (there is more than one: the main REPL and the live-stock `usbcon_cmd` mini-REPL)
  2. top-level command -> handler, with ALIASES grouped (two names, one handler)
  3. SHADOWED entries: a name matched earlier in the same if/else-if chain, so a later entry is DEAD
  4. subcommand collisions: the same verb implemented in N different handlers
  5. handler size, so "which of these two do I keep" has a cheap tiebreak
  6. cmd_* functions never reached from any dispatch chain

Note: IT IS A READER, NOT A JUDGE. Two handlers sharing the verb `dump` is normal and good (`sct dump`,
`cal dump`); two handlers sharing `on`/`off` is normal. The report ranks by how suspicious a collision
is, but a human decides. Do not delete anything because this tool listed it.

Usage:
  python3 cmd_inventory.py                 # summary + the actionable findings
  python3 cmd_inventory.py --full          # every command and every subcommand
  python3 cmd_inventory.py --used          # cross-reference against what the bench/tools actually CALL
  python3 cmd_inventory.py --selftest      # prove the scanner on synthetic input

--used EXISTS BECAUSE RENAMING A COMMAND SILENTLY BREAKS THE HARNESS. 50 benchctl recipes and the
host tools drive this REPL by command NAME, in string literals. There is no compiler between them and
the firmware, so a rename or removal fails at RUN TIME, on the bench, as a weird measurement (the same
class as a bumped ring magic leaving rftape_fetch.py refusing every dump). Any refactor of the command
surface must start from which names are LIVE.
"""
import os
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)
import re
import sys
from collections import defaultdict

HERE = os.path.dirname(os.path.abspath(__file__))
MON = fwsrc.MON
def strip_noncode(src):
    """Blank out comments and string bodies, KEEPING length and newlines so offsets stay valid.

    Offsets must survive: the function extractor and the streq scanner both index into the original
    text. Replacing rather than deleting is what keeps those two views in agreement."""
    out = list(src)
    i, n = 0, len(src)
    state = None            # None | 'line' | 'block' | 'str' | 'chr'
    while i < n:
        c = src[i]
        nxt = src[i + 1] if i + 1 < n else ""
        if state is None:
            if c == "/" and nxt == "*":
                state = "block"; out[i] = out[i + 1] = " "; i += 2; continue
            if c == "/" and nxt == "/":
                state = "line"; out[i] = out[i + 1] = " "; i += 2; continue
            if c == '"':
                state = "str"; i += 1; continue        # keep the quotes; blank the body
            if c == "'":
                state = "chr"; i += 1; continue
        elif state == "block":
            if c == "*" and nxt == "/":
                out[i] = out[i + 1] = " "; i += 2; state = None; continue
            if c != "\n":
                out[i] = " "
        elif state == "line":
            if c == "\n":
                state = None
            else:
                out[i] = " "
        elif state in ("str", "chr"):
            q = '"' if state == "str" else "'"
            if c == "\\":
                i += 2; continue                       # escape: skip the pair
            if c == q:
                state = None
        i += 1
    return "".join(out)


# Note: THE COMPARED OPERAND IS NOT ALWAYS A BARE IDENTIFIER. cmd_sct writes `streq(argv[1],"get")`
# directly, and a `\w+` pattern silently skips every one of them — reporting ZERO subcommands for a
# 72 KB handler, the kind of obviously-wrong number that must be chased rather than published. The
# selftest pins the argv[N] form.
# Note: ONE RULE MAKES THIS SCANNER CORRECT: find POSITIONS in the stripped view, read TEXT from the
# original. strip_noncode blanks comment bodies and string bodies but preserves every offset, so a
# `streq(s,"x")` sitting inside a comment or inside a string literal simply is not there to match,
# while the real ones keep their exact positions. Scanning the ORIGINAL for literals pulls in
# commented-out code (the selftest catches it).
def functions(src, code=None):
    """-> {name: (start, end)} byte offsets of each `static ... name(...) { ... }` body."""
    code = strip_noncode(src) if code is None else code
    out = {}
    for m in re.finditer(r"\bstatic\s+(?:void|int|uint\d+_t)\s+(\w+)\s*\(", code):
        name = m.group(1)
        b = code.find("{", m.end())
        if b < 0:
            continue
        depth, i, n = 0, b, len(code)
        while i < n:
            if code[i] == "{":
                depth += 1
            elif code[i] == "}":
                depth -= 1
                if depth == 0:
                    break
            i += 1
        out[name] = (b, i)
    return out


def literals(src, lo, hi, code=None):
    """Every REAL streq(x,"lit") in [lo,hi): positions from the stripped view, text from the original."""
    code = strip_noncode(src) if code is None else code
    out = []
    for m in re.finditer(r'streq\s*\(\s*(\w+(?:\[\s*\d+\s*\])?)\s*,\s*"[^"]*"\s*\)', code[lo:hi]):
        off = lo + m.start()
        real = re.match(r'streq\s*\(\s*(\w+(?:\[\s*\d+\s*\])?)\s*,\s*"([^"]*)"', src[off:off + len(m.group(0)) + 8])
        if real:
            out.append((real.group(1), real.group(2), off))
    return out


def analyse(src, code=None):
    code = strip_noncode(src) if code is None else code
    fns = functions(src, code)
    # An interpreter = a function whose streq compares are mostly against ONE variable and which calls
    # other cmd_* handlers, OR the one carrying the unknown-command fallback.
    interps = {}
    for name, (b, e) in fns.items():
        lits = literals(src, b, e, code)
        if not lits:
            continue
        calls = re.findall(r"\b(cmd_\w+)\s*\(", code[b:e])
        top_var = defaultdict(int)
        for v, _l, _o in lits:
            top_var[v] += 1
        if (len(calls) >= 5 and len(lits) >= 5) or "? unknown" in src[b:e]:
            interps[name] = (b, e, lits, calls)
    return fns, interps


def dispatch_map(src, b, e, code=None):
    """Within an interpreter body, pair each streq literal with the handler on the SAME line/branch.

    Ordered, because an else-if chain means an earlier match SHADOWS a later duplicate."""
    code = strip_noncode(src) if code is None else code
    entries = []            # (name, handler_or_inline, offset)
    for var, lit, off in literals(src, b, e, code):
        m_end = off + len(re.match(r'streq\s*\(\s*\w+(?:\[\s*\d+\s*\])?\s*,\s*"[^"]*"\s*\)', code[off:off + 200]).group(0))
        tail = code[m_end:m_end + 260]
        h = re.search(r"\b(cmd_\w+)\s*\(", tail)
        stop = re.search(r"else\s+if", tail)
        handler = h.group(1) if (h and (not stop or h.start() < stop.start())) else "(inline)"
        entries.append((lit, handler, off))
    return entries


def command_users(roots=None):
    """-> {command_name: [files that call it]} by scanning the bench recipes + host tools for literals.

    Deliberately GREEDY (matches the command as the first word of any quoted string, and bare mentions
    in mon/fire calls): for a refactor-safety question, a false "in use" costs nothing while a false
    "unused" is how you delete something the harness needs."""
    if roots is None:
        roots = [os.path.join(HERE, "..", "bench"), HERE,
                 fwsrc.FIRMWARE]
    users = defaultdict(set)
    pat = re.compile(r'["\']\s*([a-z][a-z0-9_]*)\b')
    for root in roots:
        for dp, _dn, fn in os.walk(root):
            if "__pycache__" in dp or "/_archive" in dp:
                continue
            for f in fn:
                if not f.endswith((".py", ".sh")):
                    continue
                fp = os.path.join(dp, f)
                try:
                    t = open(fp, errors="replace").read()
                except OSError:
                    continue
                for m in pat.finditer(t):
                    users[m.group(1)].add(os.path.relpath(fp, os.path.join(HERE, "..")))
    return users


def main(argv):
    full = "--full" in argv
    used = "--used" in argv
    src = ""
    files = sorted(f for f in fwsrc.names() if f.endswith(".inc.c")) + ["main.c"]
    spans = {}
    for f in files:
        p = fwsrc.path(f)
        t = open(p, errors="replace").read()
        spans[f] = (len(src), len(src) + len(t))
        src += t

    def whose(off):
        for f, (a, b) in spans.items():
            if a <= off < b:
                return f
        return "?"

    CODE = strip_noncode(src)
    fns, interps = analyse(src, CODE)
    print("=" * 78)
    print("MONITOR SERIAL COMMAND SURFACE")
    print("=" * 78)
    print("sources: %d files, %d cmd_* handlers, %d streq() compares total"
          % (len(files), len([f for f in fns if f.startswith("cmd_")]),
             len(re.findall(r"streq\s*\(", CODE))))
    print("\nINTERPRETERS (each is a separate command language on the same wire):")
    for name, (b, e, lits, calls) in sorted(interps.items(), key=lambda kv: -len(kv[1][2])):
        print("  %-22s %s   %d commands, %d handler calls"
              % (name, whose(b), len(lits), len(set(calls))))

    # --- the main dispatch ---
    main_name = max(interps, key=lambda k: len(interps[k][2])) if interps else None
    if not main_name:
        print("\nNO INTERPRETER FOUND — the scanner needs re-anchoring, not deleting.")
        return 1
    b, e, _l, _c = interps[main_name]
    entries = dispatch_map(src, b, e, CODE)

    seen, shadowed, byhandler = {}, [], defaultdict(list)
    for nm, h, off in entries:
        if nm in seen:
            shadowed.append((nm, seen[nm], h, off))
        else:
            seen[nm] = h
        byhandler[h].append(nm)

    print("\n%d top-level commands in `%s`" % (len(seen), main_name))

    print("\n── ALIASES (several names, ONE handler) ──")
    al = {h: ns for h, ns in byhandler.items() if len(ns) > 1 and h != "(inline)"}
    if al:
        for h, ns in sorted(al.items()):
            print("  %-22s <- %s" % (h, ", ".join(sorted(set(ns)))))
    else:
        print("  none")

    print("\n── SHADOWED / UNREACHABLE dispatch entries ──")
    if shadowed:
        for nm, first, second, off in shadowed:
            print("  ⛔ `%s` matched earlier by %s; the later entry (%s, %s) is DEAD CODE"
                  % (nm, first, second, whose(off)))
    else:
        print("  none — no name is claimed twice in the chain")

    # --- subcommand collisions ---
    sub = defaultdict(list)
    for fname, (fb, fe) in fns.items():
        if not fname.startswith("cmd_") or fname == main_name:
            continue
        for var, lit, off in literals(src, fb, fe, CODE):
            if lit:
                sub[lit].append(fname)
    coll = {k: sorted(set(v)) for k, v in sub.items() if len(set(v)) > 1}
    GENERIC = {"on", "off", "0", "1", "show", "status", "help", "dump", "reset", "stat",
               "clear", "test", "raw", "all", "auto", "get", "set", "list", "info"}
    interesting = {k: v for k, v in coll.items() if k not in GENERIC}
    print("\n── SUBCOMMAND VERBS implemented in MORE THAN ONE handler (%d total, %d non-generic) ──"
          % (len(coll), len(interesting)))
    for k, v in sorted(interesting.items(), key=lambda kv: -len(kv[1]))[:25]:
        print("  %-16s %d handlers: %s" % (k, len(v), ", ".join(x[4:] for x in v)))
    print("  (generic verbs like on/off/show/dump are EXPECTED and are excluded above)")

    # --- handler sizes, as a tiebreak when merging ---
    print("\n── LARGEST HANDLERS (bytes of body) — merge candidates need a size tiebreak ──")
    sizes = sorted(((fe - fb, n) for n, (fb, fe) in fns.items() if n.startswith("cmd_")), reverse=True)
    for sz, n in sizes[:12]:
        print("  %-22s %6d B   %s" % (n, sz, whose(fns[n][0])))

    # --- unreached handlers ---
    called = set()
    for name, (ib, ie, _l, _c) in interps.items():
        called |= set(re.findall(r"\b(cmd_\w+)\s*\(", CODE[ib:ie]))
    orphans = sorted(n for n in fns if n.startswith("cmd_") and n not in called and n not in interps)
    print("\n── cmd_* HANDLERS NOT CALLED FROM ANY INTERPRETER (%d) ──" % len(orphans))
    for o in orphans:
        print("  %-22s %s" % (o, whose(fns[o][0])))
    print("  ⚠ 0 xrefs is an ANALYSIS GAP, not proof of death — some are called from other handlers.")

    if used:
        U = command_users()
        live, dead = [], []
        for nm in sorted(seen):
            fs = sorted(U.get(nm, []))
            (live if fs else dead).append((nm, fs))
        print("\n── COMMANDS THE HARNESS ACTUALLY CALLS (%d of %d) ──" % (len(live), len(seen)))
        for nm, fs in live:
            print("  %-14s %d caller(s): %s%s"
                  % (nm, len(fs), ", ".join(os.path.basename(x) for x in fs[:4]),
                     " …" if len(fs) > 4 else ""))
        print("\n── NOT REFERENCED by any recipe/tool (%d) — SAFE(ER) to rename/merge ──" % len(dead))
        print("  " + " ".join(nm for nm, _ in dead))
        print("  ⚠ 'not referenced' means not by the SCRIPTS. Interactive/operator use and other")
        print("    firmware call sites are NOT covered here. Check before deleting, not after.")

    if full:
        print("\n── FULL COMMAND TREE ──")
        for nm in sorted(seen):
            h = seen[nm]
            subs = []
            if h in fns:
                subs = sorted({l for _v, l, _o in literals(src, fns[h][0], fns[h][1], CODE) if l})
            print("  %-14s -> %-22s %s" % (nm, h, " ".join(subs[:18]) + (" …" if len(subs) > 18 else "")))
    return 0


def selftest():
    src = '''
static void cmd_alpha(int argc, char *argv[]){
    const char *s = argv[1];
    if(streq(s,"one")) x(); else if(streq(s,"two")) y();   /* streq(s,"NOTREAL") in a comment */
    const char *lit = "streq(s,\\"NOTREAL2\\")";
}
static void cmd_beta(int argc, char *argv[]){ if(streq(s,"two")) z(); if(streq(argv[1],"argvform")) w(); }
static void repl_exec(int argc, char *argv[]){
    const char *c = argv[0];
    if(streq(c,"alpha")) cmd_alpha(argc,argv);
    else if(streq(c,"a2")) cmd_alpha(argc,argv);
    else if(streq(c,"beta")) cmd_beta(argc,argv);
    else if(streq(c,"alpha")) cmd_beta(argc,argv);
    else if(streq(c,"g")) cmd_g(argc,argv);
    else if(streq(c,"h")) cmd_h(argc,argv);
    else { puts_("? unknown"); }
}
'''
    fns, interps = analyse(src)
    ok = True
    if "repl_exec" not in interps:
        print("  FAIL: interpreter not detected"); ok = False
    else:
        b, e, _l, _c = interps["repl_exec"]
        ent = dispatch_map(src, b, e)
        names = [n for n, _h, _o in ent]
        if names.count("alpha") != 2:
            print("  FAIL: shadowed duplicate not seen (%s)" % names); ok = False
        if ("a2", "cmd_alpha") not in [(n, h) for n, h, _o in ent]:
            print("  FAIL: alias a2->cmd_alpha not paired (%s)" % ent); ok = False
    # comments and string literals must NOT contribute
    bad = [l for _v, l, _o in literals(src, fns["cmd_alpha"][0], fns["cmd_alpha"][1])]
    if "NOTREAL" in bad or "NOTREAL2" in bad:
        print("  FAIL: comment/string leaked into the scan: %s" % bad); ok = False
    if sorted(bad) != ["one", "two"]:
        print("  FAIL: cmd_alpha subcommands = %s, want [one, two]" % sorted(bad)); ok = False
    bb = sorted(l for _v, l, _o in literals(src, fns["cmd_beta"][0], fns["cmd_beta"][1]))
    if bb != ["argvform", "two"]:
        print("  FAIL: streq(argv[1],..) form missed in cmd_beta: %s" % bb); ok = False
    # --- --used cross-reference, on a synthetic tree (it shipped with no test at all) ---
    import tempfile
    d = tempfile.mkdtemp()
    open(os.path.join(d, "a_recipe.py"), "w").write(
        'B.mon(sid, "rf freq 440000")\nm.fire("dmr2 tx d8")\n# noise: "notacommand_zz"\n')
    open(os.path.join(d, "b.sh"), "w").write('echo "voice enc on"\n')
    U = command_users([d])
    for want, where in (("rf", "a_recipe.py"), ("dmr2", "a_recipe.py"), ("voice", "b.sh")):
        if not any(where in f for f in U.get(want, [])):
            print("  FAIL: --used missed `%s` in %s (got %s)" % (want, where, U.get(want))); ok = False
    if "notacommand_zz" not in U:
        print("  FAIL: matcher should be GREEDY (a false 'in use' is safe; a false 'unused' deletes"
              " something the harness needs) — it dropped a quoted first-word token"); ok = False
    if "freq" in U or "d8" in U:
        print("  FAIL: --used matched a non-leading word (%s) — that inflates beyond greedy into noise"
              % [k for k in ("freq", "d8") if k in U]); ok = False
    print("  --used: finds .py and .sh callers, stays greedy, matches only the leading word")
    print("  scanner: interpreter found, alias paired, duplicate flagged, comment+string ignored,")
    print("           argv[N] compare form recognised")
    print("SELFTEST", "PASSED" if ok else "FAILED")
    return 0 if ok else 1


if __name__ == "__main__":
    if "--selftest" in sys.argv:
        sys.exit(selftest())
    sys.exit(main(sys.argv))

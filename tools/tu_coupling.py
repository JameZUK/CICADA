#!/usr/bin/env python3
"""tu_coupling.py — measure what splitting the monitor's amalgamation TU would actually cost.

WHY THIS EXISTS
  Stage 5 of the 2026-07-31 refactor ("split the amalgamation TU into real translation units") was
  argued on ASSERTIONS: "benefit is modest", "cost is high". Both are testable. This turns them into
  numbers so the decision is made once, on evidence, and is not re-litigated from opinion.

WHAT IT MEASURES
  1. every file-scope `static` definition per unit;
  2. which of those are REFERENCED FROM ANOTHER UNIT — those are exactly the symbols a split must
     publish through a header and give external linkage. The rest can stay static and cost nothing.
  3. the definer -> user edge weights, i.e. the dependency graph the include order encodes.

  Run from firmware/monitor/.  python3 ../../tools/tu_coupling.py
"""
import re, collections, sys
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)


def strip(s):
    s = re.sub(r'/\*.*?\*/', '', s, flags=re.S)
    s = re.sub(r'//[^\n]*', '', s)
    return re.sub(r'"(\\.|[^"\\])*"', '""', s)


def main():
    files = sorted(os.path.basename(p) for p in fwsrc.glob("*.inc.c"))
    if not files:
        print("no *.inc.c under %s" % fwsrc.MON)
        return 2
    clean = {f: strip(open(fwsrc.path(f), errors="ignore").read()) for f in files}
    defs = {}
    for f, s in clean.items():
        for m in re.finditer(r'^static\s+(?:const\s+|inline\s+|volatile\s+)*'
                             r'[A-Za-z_][A-Za-z0-9_]*\s*\**\s*([A-Za-z_][A-Za-z0-9_]*)\s*[\(\[=;]', s, re.M):
            defs.setdefault(m.group(1), f)
    cross = collections.Counter(); pairs = collections.Counter(); exported = set()
    for sym, home in defs.items():
        if len(sym) < 3:
            continue
        pat = re.compile(r'\b%s\b' % re.escape(sym))
        for f, s in clean.items():
            if f != home and pat.search(s):
                cross[home] += 1; pairs[(home, f)] += 1; exported.add(sym); break
    print("file-scope static definitions      : %d" % len(defs))
    print("REFERENCED FROM ANOTHER UNIT       : %d  (%.0f%%)  <- the real cost of a split"
          % (len(exported), 100 * len(exported) / max(len(defs), 1)))
    print("\nsymbols each unit would have to publish:")
    for f in files:
        print("  %-20s %4d" % (f, cross.get(f, 0)))
    print("\ndependency edges (definer -> user):")
    for (a, b), n in pairs.most_common(20):
        print("  %-18s -> %-18s %4d" % (a, b, n))
    return 0


if __name__ == "__main__":
    sys.exit(main())

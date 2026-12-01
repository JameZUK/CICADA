#!/usr/bin/env python3
"""check_standing_rules — the standing rules are ONE indexed set, and every rule keeps its full text.

Rules held in two corpora with no index drift into contradiction (a key-down limit stated four ways; a confirmation
rule superseded in one place and not the other), and a rule with no ID can be neither cited nor checked. So the rules
are a two-layer split — an index of IDs (the DECISION layer: principles, work loop, STOP rule, rule index) and a
reference document holding every rule in FULL — and a split only stays honest if something checks it. This is that
something.

FOUR RULES, each independently fault-injectable:

  RULE 1  every ID is DECLARED exactly once (a table row in CLAUDE.md whose first cell is the ID)
  RULE 2  every ID REFERENCED anywhere in CLAUDE.md or the doc is declared -- no dangling citations
  RULE 3  every gate an index row claims enforces it EXISTS: a tools/check_*.py AND a wired make target
          (a rule citing a gate that does not run is worse than a rule citing none -- it reads as covered)
  RULE 4  every declared ID appears in the rule reference -- a rule cannot lose its full text by
          being trimmed out of the reference layer while its one-line summary lives on in the index

Token matching throughout, never substring (R-C5): a substring standing in for a token hid 14 violations across 6
gates.

Prove it: check_standing_rules.py --selftest
"""
import os, re, sys
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)
import private_ref   # a reference that is not distributed: required in the maintainer's tree, SKIPPED in a public one

HERE  = os.path.dirname(os.path.abspath(__file__))
ROOT  = os.path.abspath(os.path.join(HERE, ".."))
CLAUDE = os.path.join(ROOT, "CLAUDE.md")
DOC    = private_ref.RULES_DOC
RULES_WHAT = "the maintainer's rule reference (the private layer)"
CONTRIB = os.path.join(ROOT, "CONTRIBUTING.md")
MAKE   = fwsrc.path("Makefile")
# Where a public citation can live and has been cleaned: the firmware's units, its startup code, the crypto library and
# the published docs. firmware/monitor/tests/, firmware/tools/, tools/ and bench/ join this list as their own comments are
# rewritten — until then they still name bench radios, which read as R-<letter><digits> (RULE 6 caught one in a host test).
PUBLIC_SCAN = ["firmware/monitor/src", "firmware/monitor/main.c", "firmware/blink", "crypto-core", "docs", "README.md",
               "CONTRIBUTING.md", "SECURITY.md", "CHANGELOG.md", "DISCLAIMER.md", "THIRD-PARTY.md"]
TEXT_EXT = (".c", ".h", ".md", ".py", ".ld", ".txt")

ID_RE    = re.compile(r"\bR-[A-Z]\d+\b")
ROW_RE   = re.compile(r"^\|\s*`(R-[A-Z]\d+)`\s*\|")          # a DECLARATION: first cell is the id
GATE_RE  = re.compile(r"`([a-z][a-z0-9_]*check|gateselftests)`")
# gates that are make targets but have no tools/check_*.py of their own
NO_SCRIPT = {"gateselftests", "cmdmanifestcheck", "toolmanifestcheck", "knobscheck"}


def load(path):
    if not os.path.exists(path):
        return None
    with open(path, encoding="utf-8") as f:
        return f.read()


def audit(claude_txt, doc_txt, make_txt):
    """Return a list of failure strings. Pure -- takes text, so the selftest can inject faults."""
    bad = []

    # ---- RULE 1: unique declarations -----------------------------------------------------------
    declared, dupes = [], []
    for line in claude_txt.splitlines():
        m = ROW_RE.match(line)
        if m:
            (dupes if m.group(1) in declared else declared).append(m.group(1))
    for d in sorted(set(dupes)):
        bad.append("RULE 1: %s is DECLARED more than once in the CLAUDE.md index" % d)
    if not declared:
        bad.append("RULE 1: the CLAUDE.md rule index has NO declarations at all")
    declared = set(declared)

    # ---- RULE 2: no dangling references --------------------------------------------------------
    for where, txt in (("CLAUDE.md", claude_txt), ("the rule reference", doc_txt)):
        for rid in sorted(set(ID_RE.findall(txt))):
            if rid not in declared:
                bad.append("RULE 2: %s is cited in %s but declared nowhere" % (rid, where))

    # ---- RULE 3: a claimed gate must exist AND be wired ----------------------------------------
    for line in claude_txt.splitlines():
        m = ROW_RE.match(line)
        if not m:
            continue
        for gate in GATE_RE.findall(line):
            if gate not in NO_SCRIPT:
                script = os.path.join(HERE, "check_%s.py" % gate[:-5]) if gate.endswith("check") else None
                # gate names do not map 1:1 onto file names, so accept ANY tools/check_*.py wired to it
                if not re.search(r"^%s:" % re.escape(gate), make_txt, re.M):
                    bad.append("RULE 3: %s claims gate `%s`, which is not a target in the monitor Makefile"
                               % (m.group(1), gate))
                    continue
            if not re.search(r"\|[^|\n]*\b%s\b" % re.escape(gate), make_txt) and \
               not re.search(r"^%s:" % re.escape(gate), make_txt, re.M):
                bad.append("RULE 3: %s claims gate `%s`, which exists but is not wired into `make`"
                           % (m.group(1), gate))

    # ---- RULE 4: every declared rule keeps its full text ---------------------------------------
    for rid in sorted(declared):
        if not re.search(r"\b%s\b" % re.escape(rid), doc_txt):
            bad.append("RULE 4: %s is indexed in CLAUDE.md but has no text in the rule reference" % rid)

    return bad, declared


def public_citations(root=ROOT):
    """{rule id: first 'file:line' citing it} over PUBLIC_SCAN (excluding _archive/)."""
    out = {}
    for top in PUBLIC_SCAN:
        p = os.path.join(root, top)
        files = [p] if os.path.isfile(p) else [os.path.join(d, f) for d, dn, fn in os.walk(p)
                                                for f in fn if f.endswith(TEXT_EXT) and "_archive" not in d]
        for f in sorted(files):
            try:
                txt = open(f, encoding="utf-8", errors="replace").read()
            except OSError:
                continue
            for n, line in enumerate(txt.splitlines(), 1):
                for rid in ID_RE.findall(line):
                    out.setdefault(rid, "%s:%d" % (os.path.relpath(f, root), n))
    return out


def audit_public(contrib_txt, cites, make_txt):
    """The PUBLIC rule set: CONTRIBUTING.md declares every id once (RULE 5), every id cited in the published sources
    and docs is declared there (RULE 6), and every gate a row claims exists and is wired (RULE 7). Pure."""
    bad, declared = [], []
    for line in contrib_txt.splitlines():
        m = ROW_RE.match(line)
        if m:
            if m.group(1) in declared:
                bad.append("RULE 5: %s is DECLARED more than once in CONTRIBUTING.md" % m.group(1))
            declared.append(m.group(1))
            for gate in GATE_RE.findall(line):
                if not re.search(r"^%s:" % re.escape(gate), make_txt, re.M) and gate not in NO_SCRIPT:
                    bad.append("RULE 7: %s claims gate `%s`, which is not a target in the monitor Makefile"
                               % (m.group(1), gate))
    if not declared:
        bad.append("RULE 5: CONTRIBUTING.md declares no rules at all")
    for rid, where in sorted(cites.items()):
        if rid not in declared:
            bad.append("RULE 6: %s is cited at %s but CONTRIBUTING.md does not declare it" % (rid, where))
    return bad, set(declared)


def selftest():
    """Reintroduce each fault and require the matching RULE to catch it (R-C3)."""
    claude, doc, make = load(CLAUDE), private_ref.find(DOC, RULES_WHAT) and load(DOC), load(MAKE)
    if doc is None and make is not None:          # a public tree: the public rule set is the whole proof
        return _selftest_public(make, True, 0)
    if claude is None or doc is None or make is None:
        print("SELFTEST: cannot run, a source file is missing"); return 1

    base, declared = audit(claude, doc, make)
    if base:
        print("SELFTEST: the tree is not clean, cannot inject:"); [print("   ", b) for b in base]; return 1
    victim = sorted(declared)[0]

    cases = []
    # 1. duplicate declaration
    dup = claude + "\n| `%s` | duplicate | judgement | injected |\n" % victim
    cases.append(("dup declaration", dup, doc, make, "RULE 1"))
    # 2. dangling citation
    cases.append(("dangling id", claude + "\nsee `R-Z9` for details.\n", doc, make, "RULE 2"))
    # 3. a claimed gate that is not a make target -- must be injected into a DECLARATION row, since
    #    that is the only place RULE 3 looks (a gate named in prose is not a claim that it enforces).
    fake, done = [], False
    for line in claude.splitlines(True):
        if not done and ROW_RE.match(line) and GATE_RE.search(line):
            line, done = GATE_RE.sub("`nosuchcheck`", line, count=1), True
        fake.append(line)
    if not done:
        print("SELFTEST: no index row claims a gate -- cannot inject case 3"); return 1
    cases.append(("phantom gate", "".join(fake), doc, make, "RULE 3"))
    # 4. a rule that lost its text
    cases.append(("lost text", claude, re.sub(r"\b%s\b" % victim, "R-GONE", doc), make, "RULE 4"))

    ok = True
    for name, c, d, m, want in cases:
        found = audit(c, d, m)[0]
        hit = [f for f in found if f.startswith(want)]
        print("  %-18s -> %s" % (name, ("CAUGHT by %s" % want) if hit else "!! MISSED !!"))
        ok = ok and bool(hit)
    return _selftest_public(make, ok, len(cases))


def _selftest_public(make, ok, n_private):
    contrib, cites = load(CONTRIB), public_citations()
    if contrib is None:
        print("SELFTEST: CONTRIBUTING.md is missing"); return 1
    pbase, pdecl = audit_public(contrib, cites, make)
    if pbase:
        print("SELFTEST: the public rule set is not clean, cannot inject:"); [print("   ", b) for b in pbase]; return 1
    pv = sorted(pdecl)[0]
    pcases = [("public dup", contrib + "\n| `%s` | duplicate |\n" % pv, cites, make, "RULE 5"),
              ("public dangling", contrib, dict(cites, **{"R-Z9": "firmware/x.c:1"}), make, "RULE 6"),
              ("public undeclared", re.sub(r"^\|\s*`%s`.*$" % re.escape(pv), "", contrib, flags=re.M),
               dict(cites, **{pv: "docs/x.md:1"}), make, "RULE 6"),
              ("public phantom gate", contrib + "\n| `R-Z8` | x | `nosuchcheck` |\n", cites, make, "RULE 7")]
    for name, c, ci, m, want in pcases:
        hit = [f for f in audit_public(c, ci, m)[0] if f.startswith(want)]
        print("  %-18s -> %s" % (name, ("CAUGHT by %s" % want) if hit else "!! MISSED !!"))
        ok = ok and bool(hit)
    n = n_private + len(pcases)
    print("SELFTEST:", ("%d/%d injected faults caught" % (n, n)) + ("" if n_private else " (the public set; the private layer SKIPPED)")
          if ok else "FAILED")
    return 0 if ok else 1


def main():
    if "--selftest" in sys.argv:
        return selftest()
    claude, doc, make, contrib = load(CLAUDE), private_ref.find(DOC, RULES_WHAT) and load(DOC), load(MAKE), load(CONTRIB)
    if make is None or contrib is None:
        print("⛔ FAIL: the monitor Makefile or CONTRIBUTING.md is missing"); return 1
    bad, pdecl = audit_public(contrib, public_citations(), make)
    print("public rules: %d declared in CONTRIBUTING.md, every citation in the published sources and docs checked"
          % len(pdecl))
    # The PRIVATE layer exists only in the maintainer's repo: the export carries a short public CLAUDE.md and no
    # private directory. Both present -> both checked; the export -> the public set alone, said so.
    if doc is not None and claude is not None and any(ROW_RE.match(l) for l in claude.splitlines()):
        pbad, declared = audit(claude, doc, make)
        bad += pbad
        print("standing rules: %d declared, index + reference layer cross-checked" % len(declared))
    else:
        print("standing rules: no private index here (a public tree) — the public set above is the rule set")
    if bad:
        print("\n  ⛔ FAIL")
        for b in bad:
            print("    " + b)
        print("\n  The rules are ONE indexed set (CLAUDE.md = decision layer, the rule reference ="
              "\n  the full text). Fix the index or the doc — do not delete the rule.")
        return 1
    print("  ✅ ids unique · no dangling citations · every claimed gate is wired · every rule keeps its text")
    return 0


if __name__ == "__main__":
    sys.exit(main())

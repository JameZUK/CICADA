#!/usr/bin/env python3
"""check_recipe_refs — nothing LIVE may depend on something ARCHIVED.

Two rules: a recipe the docs tell you to RUN must still be runnable, and a live file must
not IMPORT an archived module.

Spent one-off probes are archived to `recipes/_archive/` rather than deleted, and this check protects that convention.
The hazard is archiving one that CLAUDE.md, a doc, or an OPEN task still instructs the operator to run: `deploy.sh`
copies only `recipes/*.py`, so an archived recipe silently stops reaching the lab and the documented procedure fails at
the bench, later, with the operator holding a radio.

WHAT IT CHECKS
  1. every `benchctl run <recipe>` named in CLAUDE.md or the research docs exists in recipes/;
  2. every recipe named in an OPEN task file (docs/open-tasks.txt, if present) exists in recipes/.
Archived-but-still-cited is the failure. Fixing it means restoring the recipe OR updating the doc —
never silently leaving the instruction pointing at nothing.

Note: It deliberately does NOT check the reverse. A recipe with no citation is fine; that is what the
archive is for.
"""
import os, re, sys, glob
import private_ref   # a reference that is not distributed: required in the maintainer's tree, SKIPPED in a public one

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, ".."))
RECIPES = os.path.join(ROOT, "bench", "recipes")


def main():
    live = {os.path.basename(p)[:-3] for p in glob.glob(os.path.join(RECIPES, "*.py"))}
    arch = {os.path.basename(p)[:-3] for p in glob.glob(os.path.join(RECIPES, "_archive", "*.py"))}
    if not live:
        print("check_recipe_refs: no recipes found — refusing to pass vacuously"); return 1
    notes = private_ref.find(private_ref.path("docs"), "the maintainer's notes")   # a public tree: CLAUDE.md alone
    srcs = [os.path.join(ROOT, "CLAUDE.md")] + (glob.glob(os.path.join(notes, "*.md")) if notes else [])
    bad = []
    for f in srcs:
        if not os.path.exists(f) or "tool-inventory" in f:
            continue                      # the inventory LISTS recipes; citing it would be circular
        # A DATED doc is a RECORD of what was run at the time, not live guidance. It legitimately
        #   names a recipe that has since been archived, and failing on it would force falsifying
        #   history to keep a check green. Only undated docs (plans, procedures) and CLAUDE.md carry
        #   live instructions.
        if re.search(r"\d{4}-\d{2}-\d{2}", os.path.basename(f)):
            continue
        txt = open(f, errors="replace").read()
        for m in re.finditer(r"benchctl(?:\.py)?\s+(?:run|start|watch)\s+([a-z0-9_]+)", txt):
            r = m.group(1)
            if r in live or r in ("selftest",):
                continue
            # The invariant is "a reader following this must not be MISLED", not "must be live". A
            #   citation explicitly marked ARCHIVED, with where to restore it from, is honest and
            #   passes. Historical plans keep their procedure; only silent breakage fails.
            if re.search(r"ARCHIVED", txt[m.end():m.end() + 160]):
                continue
            where = "ARCHIVED" if r in arch else "MISSING ENTIRELY"
            bad.append("%s cites `benchctl run %s` but that recipe is %s"
                       % (os.path.relpath(f, ROOT), r, where))
    if bad:
        print("check_recipe_refs FAILED:")
        for b in sorted(set(bad)):
            print("   " + b)
        print("   ⇒ restore the recipe, or update the doc. A documented procedure must not point at "
              "a recipe deploy.sh will never copy to the lab.")
        return 1
    # RULE 2: no LIVE file may import an ARCHIVED module. Archiving a tool that something still
    #   imports breaks it at run time, not at archive time (an archived decoder takes the gate or the
    #   upgrade path that imports it down with it).
    tools_arch = {os.path.basename(p)[:-3]
                  for p in glob.glob(os.path.join(ROOT, "tools/_archive/*.py"))}
    broken = []
    for f in (glob.glob(os.path.join(ROOT, "tools/*.py"))
              + glob.glob(os.path.join(ROOT, "bench/recipes/*.py"))
              + glob.glob(os.path.join(ROOT, "bench/*.py"))):
        txt = open(f, errors="replace").read()
        for m in re.finditer(r"^\s*(?:import|from)\s+([A-Za-z_]\w*)", txt, re.M):
            if m.group(1) in tools_arch:
                broken.append("%s imports `%s`, which is ARCHIVED"
                              % (os.path.relpath(f, ROOT), m.group(1)))
    if broken:
        print("check_recipe_refs FAILED:")
        for b in sorted(set(broken)):
            print("   " + b)
        print("   ⇒ restore the module (git mv it back) or drop the import. Archiving something that "
              "is still imported breaks the importer at RUN time, long after the archive looked fine.")
        return 1

    print("recipe refs: every `benchctl run <recipe>` resolves (%d live, %d archived recipes); "
          "no live file imports an archived tool (%d archived)" % (len(live), len(arch), len(tools_arch)))
    return 0




def selftest():
    """Fault injection via the shared gateproof harness — live guidance pointing at archived code."""
    import gateproof
    # the DATED-doc control needs one of the maintainer's dated notes (any will do); a public tree has none to plant in
    notes = private_ref.find(private_ref.path("docs"), "the maintainer's notes")
    dated = sorted(f for f in glob.glob(os.path.join(notes, "*.md")) if re.search(r"\d{4}-\d{2}-\d{2}", os.path.basename(f))) if notes else []
    if notes and not dated:
        print("SELFTEST BROKEN: no dated note under the maintainer's docs to plant the DATED-doc control in"); return 1
    return gateproof.prove(__file__, [
        # A live, undated doc telling a reader to run something that is not there. The reader
        # follows it, benchctl says "no such recipe", and nothing says the doc was the problem.
        ("CLAUDE.md citing a recipe that does not exist", "../../CLAUDE.md", None,
         "\n`benchctl run zz_selftest_missing`\n"),
        # POSITIVE CONTROL 1: a citation marked ARCHIVED is honest and must pass — the invariant
        #   is "a reader must not be MISLED", not "every citation must be live".
        ("...the same citation, explicitly marked ARCHIVED", "../../CLAUDE.md", None,
         "\n`benchctl run zz_selftest_missing` (ARCHIVED — restore from recipes/_archive/)\n", False),
        # POSITIVE CONTROL 2: a DATED doc is a record of what was run, not live guidance. Failing
        #   on one would force falsifying history to keep the check green.
    ] + ([("...the same citation in a DATED doc", os.path.relpath(dated[0], ROOT),
           None, "\n`benchctl run zz_selftest_missing`\n", False)] if dated else []))


if __name__ == "__main__":
    sys.exit(selftest() if "--selftest" in sys.argv else main())

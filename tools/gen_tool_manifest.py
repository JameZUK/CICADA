#!/usr/bin/env python3
"""gen_tool_manifest — generate tools/MANIFEST.md from every live tool's own docstring.

Every new tool and test is DOCUMENTED IN THE MANIFEST (R-D3).

The manifest is GENERATED, never hand-maintained, so it cannot drift from the code: the source of
truth is each file's first docstring line, which lives next to what it describes. This mirrors
gen_knobs.py / knobscheck exactly — generate with `make toolmanifest`, gate freshness with
`make toolmanifestcheck` (an order-only prerequisite of the build).

WHY GATED AND NOT JUST ASKED FOR. A rule that nothing enforces rots (R-C4: self-checks wired to
nothing quietly break). So:
  * a tool or recipe with NO docstring FAILS the check — an undescribed tool is exactly the thing
    that becomes unclassifiable a month later, and makes an obsolescence sweep expensive;
  * a stale manifest FAILS the check, so adding a tool without regenerating cannot be committed.

Note: Archived tools are NOT listed here. They have their own manifest in `_archive/MANIFEST.md`, kept
because their PURPOSE is the part worth preserving after the code stops being useful.
"""
import glob, os, re, sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, ".."))
OUT  = os.path.join(HERE, "MANIFEST.md")


def purpose(path):
    t = open(path, errors="replace").read()
    m = re.match(r'\s*(?:#![^\n]*\n)?\s*(?:#[^\n]*\n)*\s*"""(.{8,}?)(?:\n|""")', t, re.S)
    return " ".join(m.group(1).split())[:140] if m else None


def collect():
    groups = [("Build gates", sorted(glob.glob(os.path.join(HERE, "check_*.py")))),
              ("Bench recipes", sorted(glob.glob(os.path.join(ROOT, "bench/recipes/*.py")))),
              ("Tools", sorted(p for p in glob.glob(os.path.join(HERE, "*.py"))
                               if not os.path.basename(p).startswith("check_")))]
    rows, missing = [], []
    for name, paths in groups:
        items = []
        for p in paths:
            b = os.path.basename(p)
            if b.startswith("_"):
                continue
            d = purpose(p)
            if d is None:
                missing.append(os.path.relpath(p, ROOT))
            items.append((b, d or "**(no docstring — REQUIRED)**"))
        rows.append((name, items))
    return rows, missing


def render(rows):
    out = ["# Tool & test manifest — every live tool, generated from its own docstring", "",
           "⚠ **GENERATED — do not hand-edit.** `make toolmanifest` regenerates; `toolmanifestcheck`",
           "gates freshness on every build. The source of truth is each file's docstring.", "",
           "**Every new tool and test is documented here.**",
           "In practice that means: give it a docstring whose first line says what it is for. The",
           "manifest then writes itself, and the gate refuses a tool that has none.", ""]
    for name, items in rows:
        out += ["## %s (%d)" % (name, len(items)), "", "| file | purpose |", "|---|---|"]
        out += ["| `%s` | %s |" % (b, d.replace("|", "/")) for b, d in items]
        out += [""]
    return "\n".join(out) + "\n"


def main(argv):
    rows, missing = collect()
    if missing:
        print("gen_tool_manifest FAILED: %d file(s) have NO docstring, so the manifest cannot "
              "describe them:" % len(missing))
        for m in missing:
            print("   " + m)
        print("   ⇒ add a docstring whose first line says what it is for. R-D3: every new "
              "tool and test is documented in the manifest, and the manifest is generated from that "
              "docstring.")
        return 1
    text = render(rows)
    if "--check" in argv:
        cur = open(OUT).read() if os.path.exists(OUT) else ""
        if cur != text:
            print("gen_tool_manifest FAILED: tools/MANIFEST.md is STALE — run `make toolmanifest`. "
                  "A tool was added, removed or re-described without regenerating.")
            return 1
        n = sum(len(i) for _, i in rows)
        print("tool manifest: %d live tools/recipes/gates, all documented, manifest current" % n)
        return 0
    open(OUT, "w").write(text)
    print("tools/MANIFEST.md: %d entries" % sum(len(i) for _, i in rows))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))

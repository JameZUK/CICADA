#!/usr/bin/env python3
"""gen_cmd_manifest — generate the firmware COMMANDS.md from help text and knob comments.

Every console COMMAND and every KNOB says what it is for (R-D3). The manifest is GENERATED, so it cannot drift:
  * a COMMAND is documented by its line in `cmd_help()` — the operator-facing surface. A command you
    cannot discover with `help` is undocumented however good the source comment is.
  * a KNOB is documented by the comment on its declaration.

WHY GATED. A command can be dispatchable but absent from `help` (the main DMR driver `dmr2`, and 18 others including
`paproof`, which KEYS THE PA), and a knob can have no comment at all. Neither gap is visible by reading; both are
trivial for a check.

FAILS ON: a top-level command missing from help · a knob with no purpose comment · a stale manifest.

A COMMAND IS DOCUMENTED ONLY IF A help LINE STARTS WITH IT AS A TOKEN. The commands are extracted from main.c's
streq(c,"...") dispatch sites; the trap is the MATCH. `c not in hb` — the command name appearing ANYWHERE in the help
text AS A SUBSTRING — makes `sq` "documented" by the word *squelch*, `diag` by *diagnostic*, `st` by any word containing
those two letters (seven commands passed that way). A check can be present, correct in shape, and still prove nothing,
which is worse than an absent one because it reads as covered. The shape is always the same — a containment test
standing in for an identity test — and it always fails OPEN (R-C5).

ALLOW covers the two legitimate cases: `help`/`?` themselves, and short ALIASES whose long form is
documented on the same line.
"""
import glob, os, re, sys
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)

HERE = os.path.dirname(os.path.abspath(__file__))
MON  = fwsrc.MON
OUT  = fwsrc.path("COMMANDS.md")


def sources():
    return {f: open(fwsrc.path(f), errors="replace").read()
            for f in sorted(set(os.path.basename(p) for p in
                                fwsrc.glob("*.inc.c") + fwsrc.glob("*.c")))}


def help_body(src):
    m = re.search(r"static void cmd_help\b.*?\n\}", src.get("cmd_sys.inc.c", ""), re.S)
    return m.group(0) if m else ""


# The only legitimate reasons a dispatched token need not have its own help line.
HELP_ALLOW = {
    "help", "?",          # they ARE the help
    "st",                 # alias printed on `status`'s line
    "batt", "vol",        # aliases of battery / volume
    "rb", "rh", "rw",     # grouped read primitives
    "wb", "wh", "ww",     # grouped write primitives
}


def collect():
    src = sources()
    hb = help_body(src)
    cmds = sorted(set(re.findall(r'streq\s*\(\s*c\s*,\s*"([a-z0-9_?]+)"\s*\)', src.get("main.c", ""))))
    # SUBSYSTEM = the file the handler lives in. A hand-grouped command reference drifts (6 weeks stale, missing 25 of
    #   82 while marked "canonical"); deriving the grouping keeps that value without a second source to rot.
    handler = {}
    for m in re.finditer(r'streq\s*\(\s*c\s*,\s*"([a-z0-9_?]+)"\s*\)[^;\n]*?\b(cmd_[a-z0-9_]+)\s*\(',
                         src.get("main.c", "")):
        handler[m.group(1)] = m.group(2)
    where = {}
    for c, h in handler.items():
        for f, t in src.items():
            if re.search(r'\b(?:static\s+)?void\s+%s\b' % h, t):
                where[c] = f.replace(".inc.c", "").replace(".c", ""); break
    subsys = {}
    for c in cmds:
        subsys.setdefault(where.get(c, "main / inline"), []).append(c)
    # A TOKEN AT THE START OF A HELP LINE — never a substring of the help text. See the docstring.
    # Grouped lines are honoured: "  rb|rh|rw <addr>" documents all three.
    def documented(c):
        if c in HELP_ALLOW:
            return True
        return bool(re.search(r'puts_\("\s{2}[a-z0-9_|]*\b%s\b' % re.escape(c), hb))
    undoc_cmd = [c for c in cmds if not documented(c)]
    # help lines, as the operator sees them
    lines = [re.sub(r'\\n"?\s*\)?;?\s*$', "", m.group(1)).rstrip()
             for m in re.finditer(r'puts_\("(\s{2}[^"]+)"\)', hb)]

    knobs = [m.group(1) for m in re.finditer(r'\{\s*"([a-zA-Z_0-9]+)"\s*,\s*\(void\*\)&',
                                             open(fwsrc.path("knobs_gen.h")).read())]
    kdoc, undoc_knob = {}, []
    for k in knobs:
        found = None
        for f, t in src.items():
            if os.sep + "tests" + os.sep in fwsrc.path(f):
                continue                                     # a host test's stub is not the knob's declaration
            L = t.splitlines()
            for i, l in enumerate(L):
                if re.search(r"\b(?:static|volatile)\b[^;]*\b%s\b\s*(?:=|;|\[)" % k, l):
                    m = re.search(r"/\*+\s*(.+?)(?:\*/|$)", l)
                    if m: found = " ".join(m.group(1).split())[:120]
                    elif i and "*" in L[i - 1]:
                        found = " ".join(re.sub(r"^[\s*/]+", "", L[i - 1]).split())[:120]
                    break
            if found is not None: break
        if found: kdoc[k] = found
        else: undoc_knob.append(k)
    return cmds, lines, knobs, kdoc, undoc_cmd, undoc_knob, subsys


def render(cmds, lines, knobs, kdoc, subsys):
    out = ["# Monitor console surface — commands and knobs", "",
           "⚠ **GENERATED — do not hand-edit.** `make cmdmanifest` regenerates; `cmdmanifestcheck` gates",
           "it on every build. Commands are documented by their line in `cmd_help()`; knobs by the",
           "comment on their declaration.", "",
           "**Every command and knob says what it is for (R-D3).**", "",
           "## Commands (%d top-level, all present in `help`)" % len(cmds), "", "```"]
    out += lines + ["```", "",
                    "## Commands by subsystem (derived from the handler's source file)", ""]
    for f in sorted(subsys):
        out += ["- **%s** — %s" % (f, ", ".join("`%s`" % c for c in sorted(subsys[f])))]
    out += ["", "## Knobs (%d, all documented)" % len(knobs), "",
                    "| knob | purpose |", "|---|---|"]
    out += ["| `%s` | %s |" % (k, kdoc.get(k, "").replace("|", "/")) for k in knobs]
    return "\n".join(out) + "\n"


def main(argv):
    cmds, lines, knobs, kdoc, undoc_cmd, undoc_knob, subsys = collect()
    bad = []
    if undoc_cmd:
        bad.append("%d top-level command(s) are NOT in cmd_help(), so `help` cannot discover them: %s"
                   % (len(undoc_cmd), ", ".join(undoc_cmd)))
    if undoc_knob:
        bad.append("%d knob(s) have NO purpose comment on their declaration: %s"
                   % (len(undoc_knob), ", ".join(undoc_knob)))
    if bad:
        print("gen_cmd_manifest FAILED:")
        for b in bad: print("   " + b)
        print("   ⇒ R-D3: every console command appears in `help`, and every knob carries a "
              "comment saying what it is for.")
        return 1
    text = render(cmds, lines, knobs, kdoc, subsys)
    if "--check" in argv:
        cur = open(OUT).read() if os.path.exists(OUT) else ""
        if cur != text:
            print("gen_cmd_manifest FAILED: COMMANDS.md is STALE — run `make cmdmanifest`."); return 1
        print("command manifest: %d commands all in help, %d knobs all documented, manifest current"
              % (len(cmds), len(knobs)))
        return 0
    open(OUT, "w").write(text)
    print("COMMANDS.md: %d commands, %d knobs" % (len(cmds), len(knobs)))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))

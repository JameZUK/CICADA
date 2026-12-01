#!/usr/bin/env python3
"""Fail the build if cmd_help() advertises a RETIRED command family (`voice dmr`/`voice dpmr`).

The `voice dmr <sub>` / `voice dpmr <sub>` interface (cmd_voice_dmr's 169 subcommands, cmd_voice_dpmr's 67) is retired:
it moved to `dmr2`, and typing it prints a "RETIRED — use `dmr2`" notice. Help text that still advertises the dead
family tells an operator to type commands that no longer dispatch. `cmdmanifestcheck` cannot catch this (it only checks
help matches COMMANDS.md; regenerating COMMANDS.md would just propagate the stale line), so this dedicated gate does.

It is deliberately NARROW and robust: it scans ONLY the `puts_(...)` advertisement lines inside the
`cmd_help()` function of cmd_sys.inc.c. It does NOT scan comments or other functions — the "RETIRED"
notice lives in cmd_voice() (not cmd_help), and knob-declaration comments legitimately say "the
`voice dmr X` setter was retired", so a whole-file grep would false-positive. Advertising a command in
help means offering it as usable; that is exactly what must not happen for a retired family.

Order-only prerequisite of `make` (helpretiredcheck). Fault-injection proven: re-adding a
`puts_("  voice dmr ...")` line to cmd_help() makes it fail.
"""
import pathlib
import re
import os
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)
import sys
from pathlib import Path

RETIRED = ("voice dmr ", "voice dpmr ")
SRC = pathlib.Path(fwsrc.path("cmd_sys.inc.c"))


def cmd_help_body(text: str) -> str:
    """Return the body of the cmd_help() function (brace-matched), or '' if not found."""
    m = re.search(r"\bcmd_help\s*\([^)]*\)\s*\{", text)
    if not m:
        return ""
    i = m.end() - 1  # at the opening brace
    depth = 0
    start = i
    for j in range(i, len(text)):
        if text[j] == "{":
            depth += 1
        elif text[j] == "}":
            depth -= 1
            if depth == 0:
                return text[start:j + 1]
    return ""


def main() -> int:
    if not SRC.exists():
        print(f"helpretiredcheck: FAIL — {SRC} not found", file=sys.stderr)
        return 1
    text = SRC.read_text()
    body = cmd_help_body(text)
    if not body:
        print("helpretiredcheck: FAIL — could not locate cmd_help() body in cmd_sys.inc.c", file=sys.stderr)
        return 1
    offenders = []
    for ln in body.splitlines():
        if "puts_(" not in ln:
            continue
        for fam in RETIRED:
            if fam in ln:
                offenders.append((fam.strip(), ln.strip()))
    if offenders:
        print("helpretiredcheck: FAIL — cmd_help() advertises RETIRED command families "
              "(voice dmr / voice dpmr moved to `dmr2`). Remove the line(s):", file=sys.stderr)
        for fam, ln in offenders:
            print(f"    [{fam}] {ln}", file=sys.stderr)
        return 1
    print("helpretiredcheck: ok — cmd_help() advertises no retired voice dmr/dpmr commands")
    return 0


def selftest() -> int:
    """the proof: a retired family advertised in cmd_help() must FAIL it, and the same words in a comment (not a puts_
    line) must NOT — the narrowness the docstring promises."""
    import gateproof
    anchor = 'puts_("  rf page0|page1'   # anchored on the help line that names both banks
    return gateproof.prove(__file__, [
        ("cmd_help() advertises `voice dmr` again", "cmd_sys.inc.c", anchor,
         'puts_("  voice dmr rx         retired family\\n");\n    ' + anchor),
        ("...the same words only in a comment", "cmd_sys.inc.c", anchor,
         '/* voice dmr rx (retired) */\n    ' + anchor, False),
    ])


if __name__ == "__main__":
    sys.exit(selftest() if "--selftest" in sys.argv else main())

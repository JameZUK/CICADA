#!/usr/bin/env python3
"""Fail the build if a HOST TOOL or BENCH RECIPE sends a RETIRED monitor command family.

A retired command prints a RETIRED notice (or a usage line) and dispatches nothing, so a tool that sends one SILENTLY
MEASURES NOTHING and reports it as a hardware result: a two-radio link test that drives the retired `voice dmr` family

    fired `voice dmr ber 0x0b 8` -> NO slots= line
    VOID: transmitter did not key

reads exactly like a dead transmitter. helpretiredcheck keeps retired families out of cmd_help() and is deliberately
narrow — it scans ONLY the puts_() lines inside cmd_help() in cmd_sys.inc.c, because comments legitimately say "the
`voice dmr X` setter was retired" — so this gate watches the HOST side, where a retired command is worse than in help
text: help merely misinforms an operator, while a tool measures nothing and reports it as a result.

HOW IT AVOIDS THE FALSE POSITIVES THAT MAKE THE FIRMWARE GATE NARROW: it parses each file with `ast` and inspects STRING
LITERALS, not raw text.
  - COMMENTS are not in the AST at all, so "# the old `voice dmr ber` arm" cannot trip it.
  - DOCSTRINGS are identified structurally (module/class/function position) and EXEMPT, so prose — including the
    paragraph above — is safe.
  - Everything else that is a str literal in a .py file and starts with a retired family IS a command being built,
    because that is the only thing such a string is for.
This is the token-vs-substring rule applied up front (R-C5): match the STRUCTURE, not a grep.

Order-only prerequisite of `make` (retiredcmdcheck). `--selftest` proves it fires on a command literal AND stays silent
on a docstring, a comment and the replacement command.
"""
import ast
import os
import re
import sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import private_ref   # the private directory's name lives there (a public tree has no such directory)
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]

# The retired families, with what replaced them. Keep this in step with cmd_voice()'s RETIRED notice.
RETIRED = {
    "voice dmr":  "dmr2 (e.g. `voice dmr ber 0x0b 8` -> `dmr2 ber 0x0b 8`, "
                  "`voice dmr rxc2 N` -> `dmr2 rx d<secs>`, `voice dmr tx N` -> `dmr2 tx d<secs>`)",
    "voice dpmr": "dmr2 / the dPMR arms were retired",
    # the v1 frame-cipher console commands (g_vses, retired from the air): a tool sending one gets the RETIRED notice
    # and no crypto — exactly the "measured nothing" shape this gate is for.
    "voice test": "`make -C crypto-core` (the v3 KATs)",
    "voice send": "`dmr2 tx enc` (v3 voice on the air)",
    "voice mac":  "nothing — the v1 MFID MAC LC had no receiver",
    "voice enc <hex>": "`dmr2 tx enc`; `voice enc on|off` (the operator setting) is NOT retired",
    # console-only subcommands retired for flash room (nothing in tools/, bench/ or a recipe sends one —
    # recipecmdcheck). A retired `sct X` fails the hex TYPE parse ("bad type") and sends nothing; `rf`/`voice`/`hw`
    # print usage/status — the same "measured nothing" shape this gate exists to stop.
    "sct <retired>": "nothing — dlraw rawrd nohdr multiread rawreply activate rdy strobe csframe i2caddr lowpower "
                     "chipreset codecselect parity paritystat berreport acktest bootstat",
    "rf <retired>":  "nothing — bpab bringup early bandpath calmode tunestat idlesettle subaudio",
    "voice <retired>": "nothing — alt pb9 2pt txmap modcal modfaithful",
    "hw <retired>":  "nothing — vocio cryptinit entrylast txstrand chandctl sctver sctread txphase",
    # retired for the NAND settings store's flash: `flwr` (the internal-flash write test — no settings live in internal
    # flash) and `cfg digest` (a second plan digest; `plan show` prints it). A tool sending either gets nothing back:
    # unknown-command / the `cfg` usage line — the "measured nothing" shape.
    "flwr":       "nothing (internal flash holds no settings; `md` reads it)",
    "cfg digest": "`plan show` (its digest line)",
    # retired for flash room in the menu rework: knobs folded to the value they always shipped with, and debug aids
    # nothing on the host sends. hw/voice print usage/status; a retired `sct X` fails the hex TYPE parse.
    "hw <retired in the menu rework>":    "nothing — nodrainsend pilc pump step queue observe armdelay seqdelay (round 1)",
    "voice <retired in the menu rework>": "nothing — probe pa7 keytime stockkey (round 2)",
    "sct <retired in the menu rework>":   "nothing — loop (use `audio loopback`) ackwait (always stock 1 us polling) (round 2)",
    # retired bench-only code, for flash room: the route-writer log (its __FILE__/__LINE__ tag cost every at1846_write
    # site) and the lock snapshot. `rf` prints usage.
    "rf <retired B2>":      "nothing — whowrote (`rf regdump` reads the live values) locksnap (closed) (B2)",
    # retired for flash room. `rf` prints usage, `dash` repaints, a retired `sct X` fails the hex TYPE parse — nothing
    # is measured.
    "rf <retired for flash room>":     "nothing — validate / val (every write is verified at the chokepoint, E-0304; `rf wv` checks one by hand)",
    "dash <retired for flash room>":   "nothing — smeter (the Display menu's S-Meter row is the setting)",
    "sct <retired for flash room>":    "nothing — wire (the arbiter's report; a type/length conflict still prints inline) "
                            "cdstash (`dmr2 stat` prints stash= and stash-ovf=)",
    # bench knobs removed when the burst-FH re-latch was adopted (R-S4): the receive-hop offset (not the fix) and the
    # hop-landing log. `rf` prints usage; an unknown dmr2 word (`dmr2 hoplog`) prints the dmr2 usage. Nothing is
    # measured.
    "rf <retired with the re-latch>":     "nothing — rxbias (closed: a receive offset is not the burst-FH fix)",
    "dmr2 <retired with the re-latch>":   "nothing — hoplog (the hop-landing log; `hop burst` prints relatch= and the retune trace) "
                            "relatch (a bench switch: the burst-FH re-latch is unconditional; `hop burst` prints relatch=)",
    # the manual X25519 public-key pairing, retired for flash room: `pair` prints its usage line and pairs nothing
    "pair pub / pair x": "`pair auto` + `pair join <code>` (over the air)",
    # the hand-driven SPAKE2 pairing and its SAS answer, retired with the hybrid pairing (#129, 2026-12-05): it could only
    # make a SPAKE2-only root. `pair` prints its usage line and pairs nothing; the wizard decides, `pair cancel` stops it
    "pair pw / pair fin / pair confirm / pair reject": "`pair auto` + `pair join <code>` (finishes by itself; `pair cancel` stops it)",
    # the burst-FH carrier-lost park's bench override, retired with Hopping > Carrier Park (#70, 2026-12-14): `hop burst`
    # prints its usage line and forces nothing, so an A/B arm built on it would compare two identical receivers
    "hop burst clpark": "nothing — a burst-FH receiver always follows a fade for 2 s (`hop burst` prints fw-expired= / term-ended=)",
}
_R377_SCT = "dlraw|rawrd|nohdr|multiread|rawreply|activate|rdy|strobe|csframe|i2caddr|lowpower|chipreset|codecselect|parity|paritystat|berreport|acktest|bootstat"
_R377_RF = "bpab|bringup|early|bandpath|calmode|tunestat|idlesettle|subaudio"
_R377_VOICE = "alt|pb9|2pt|txmap|modcal|modfaithful"
_R377_HW = "vocio|cryptinit|entrylast|txstrand|chandctl|sctver|sctread|txphase"
_R463_HW = "nodrainsend|pilc|pump|step|queue|observe|armdelay|seqdelay"
_R463_VOICE = "probe|pa7|keytime|stockkey"
_R463_SCT = "loop|ackwait"
_RB2_RF = "whowrote|locksnap"
_R61_RF = "validate|val"
_R61_DASH = "smeter"
_R61_SCT = "wire|cdstash"
_R65_RF = "rxbias"
_R65_DMR2 = "hoplog|relatch"
_RX25519_PAIR = "pub|x|pw|fin|confirm|reject"
PAT = re.compile(r"^\s*(voice\s+(?:dmr|dpmr|test|send|mac)\b|voice\s+enc\s+(?:0x)?[0-9a-f]|flwr(?![\w-])|cfg\s+digest(?![\w-])"
                 r"|sct\s+(?:" + _R377_SCT + r")(?![\w-])|rf\s+(?:" + _R377_RF + r")(?![\w-])"
                 r"|voice\s+(?:" + _R377_VOICE + r")(?![\w-])|hw\s+(?:" + _R377_HW + r")(?![\w-])"
                 r"|hw\s+(?:" + _R463_HW + r")(?![\w-])|voice\s+(?:" + _R463_VOICE + r")(?![\w-])"
                 r"|sct\s+(?:" + _R463_SCT + r")(?![\w-])|rf\s+(?:" + _RB2_RF + r")(?![\w-])"
                 r"|rf\s+(?:" + _R61_RF + r")(?![\w-])|(?:dash|display)\s+(?:" + _R61_DASH + r")(?![\w-])"
                 r"|sct\s+(?:" + _R61_SCT + r")(?![\w-])"
                 r"|rf\s+(?:" + _R65_RF + r")(?![\w-])|dmr2\s+(?:" + _R65_DMR2 + r")(?![\w-])"
                 r"|pair\s+(?:" + _RX25519_PAIR + r")(?![\w-])"
                 r"|hop\s+burst\s+clpark(?![\w-]))", re.I)

SCAN_DIRS = ["tools", "bench", "firmware", private_ref.PRIVATE_DIR + "/firmware-private"]   # + the lab scripts that left firmware/


def docstring_nodes(tree):
    """-> set of id() for every Expr-string that is a DOCSTRING (module/class/def first statement)."""
    out = set()
    for node in ast.walk(tree):
        if isinstance(node, (ast.Module, ast.ClassDef, ast.FunctionDef, ast.AsyncFunctionDef)):
            body = getattr(node, "body", None)
            if body and isinstance(body[0], ast.Expr) and isinstance(body[0].value, ast.Constant) \
                    and isinstance(body[0].value.value, str):
                out.add(id(body[0].value))
    return out


def scan_source(src, name):
    """-> list of (line, text) command literals naming a retired family."""
    try:
        tree = ast.parse(src)
    except SyntaxError as e:
        return [(getattr(e, "lineno", 0) or 0, "UNPARSEABLE: %s" % e)]
    skip = docstring_nodes(tree)
    hits = []
    for node in ast.walk(tree):
        if isinstance(node, ast.Constant) and isinstance(node.value, str) and id(node) not in skip:
            if PAT.match(node.value):
                hits.append((node.lineno, node.value.strip()[:70]))
        elif isinstance(node, ast.JoinedStr):
            # an f-string: judge it by its LEADING literal part, which is where the command name is
            for v in node.values:
                if isinstance(v, ast.Constant) and isinstance(v.value, str):
                    if PAT.match(v.value):
                        hits.append((node.lineno, v.value.strip()[:70]))
                break
    return hits


def selftest():
    cases = [
        # (source, expect_hit, what it proves)
        ('tx.fire("voice dmr ber 0x0b 8")', True,  "a command literal IS caught"),
        ('x = f"voice dmr tx tone {cc} 8"', True,  "an f-string command IS caught"),
        ('"""History: `voice dmr ber` was retired."""', False, "a DOCSTRING is exempt"),
        ('# the old voice dmr ber arm\nx = 1', False, "a COMMENT is exempt"),
        ('tx.fire("dmr2 ber 0x0b 8")', False, "the REPLACEMENT command passes"),
        ('def f():\n    """uses voice dpmr cap"""\n    return 1', False, "a func docstring is exempt"),
        ('tx.fire("voice enc off")', False, "a LIVE voice subcommand is not a retired family"),
        ('tx.fire("voice enc on")', False, "`voice enc on` (the operator setting) is NOT the retired hex form"),
        ('tx.fire("voice enc 0011223344556677aa")', True, "`voice enc <hex9>` (v1 frame cipher) IS caught"),
        ('tx.fire("voice send 00112233")', True, "`voice send` IS caught"),
        ('tx.fire("voice mac")', True, "`voice mac` IS caught"),
        ('x = f"voice test {n}"', True, "`voice test` IS caught"),
        ('tx.fire("voice testpattern")', False, "a word that only STARTS with a retired name is not it (token, not substring)"),
        ('tx.fire("sct parity on")', True, "`sct parity` IS caught"),
        ('x = f"rf calmode {m}"', True, "`rf calmode` (f-string) IS caught"),
        ('tx.fire("hw txphase 8")', True, "`hw txphase` IS caught"),
        ('tx.fire("voice 2pt off")', True, "`voice 2pt` IS caught"),
        ('tx.fire("sct ring clear")', False, "a LIVE sct subcommand is not retired"),
        ('tx.fire("rf bandpathx")', False, "token, not substring: `rf bandpathx` is not `rf bandpath`"),
        ('tx.fire("hw sctver2")', False, "token, not substring: `hw sctver2` is not `hw sctver`"),
        ('tx.fire("hw seqdelay 2")', True, "round 1 `hw seqdelay` IS caught"),
        ('tx.fire("voice stockkey 0")', True, "round 2 `voice stockkey` IS caught"),
        ('x = f"sct ackwait {v}"', True, "round 2 `sct ackwait` IS caught"),
        ('tx.fire("sct loopback")', False, "token, not substring: `sct loopback` is not `sct loop`"),
        ('tx.fire("voice txapc 0x30")', False, "a LIVE voice subcommand is not retired"),
        ('tx.fire("rf full 440000")', False, "`rf full` (kept) passes"),
        ('tx.fire("flwr 0807f000 1234")', True, "`flwr` IS caught"),
        ('x = f"cfg digest {v}"', True, "`cfg digest` (f-string) IS caught"),
        ('tx.fire("cfg show")', False, "`cfg show` (kept) passes"),
        ('tx.fire("flwrx")', False, "token, not substring: `flwrx` is not `flwr`"),
        ('tx.fire("rf validate")', True, "`rf validate` IS caught"),
        ('tx.fire("rf val")', True, "`rf val` (its short form) IS caught"),
        ('tx.fire("rf vlow d55")', False, "token, not substring: `rf vlow` is not `rf val`"),
        ('tx.fire("sct validate")', False, "`sct validate` (kept) passes — only the rf form went"),
        ('x = f"dash smeter {m}"', True, "`dash smeter` (f-string) IS caught"),
        ('tx.fire("display smeter raw")', True, "`display smeter` (the alias) IS caught"),
        ('tx.fire("display text")', False, "`display text` (kept) passes"),
        ('tx.fire("sct wire reset")', True, "`sct wire` IS caught"),
        ('tx.fire("sct wired")', False, "token, not substring: `sct wired` is not `sct wire`"),
        ('tx.fire("sct cdstash 0")', True, "`sct cdstash` IS caught"),
        ('tx.fire("rf rxbias 0xc")', True, "`rf rxbias` IS caught"),
        ('x = "rf rxbias 0x%x" % v', True, "`rf rxbias` (a %-format) IS caught"),
        ('tx.fire("dmr2 hoplog on")', True, "`dmr2 hoplog` IS caught"),
        ('tx.fire("hop burst clpark off")', True, "`hop burst clpark` (retired with Carrier Park) IS caught"),
        ('x = {"1": "hop burst clpark on"}', True, "`hop burst clpark` in a table IS caught"),
        ('tx.fire("hop burst conceal off")', False, "`hop burst conceal` (kept) passes"),
        ('tx.fire("dmr2 relatch off")', True, "`dmr2 relatch` (the bench switch, gone with the final build) IS caught"),
        ('tx.fire("dmr2 relatchx")', False, "token, not substring: `dmr2 relatchx` is not `dmr2 relatch`"),
        ('tx.fire("hop burst")', False, "`hop burst` (it prints relatch=) passes"),
        ('tx.fire("rf rxbiasx")', False, "token, not substring: `rf rxbiasx` is not `rf rxbias`"),
        ('tx.fire("pair pub")', True, "`pair pub` IS caught"),
        ('x = f"pair x {peer}"', True, "`pair x <peer>` (f-string) IS caught"),
        ('tx.fire("pair pw a 123456")', True, "`pair pw` (retired with the hybrid pairing) IS caught"),
        ('B.mon(I, "pair fin %s" % el)', True, "`pair fin` IS caught"),
        ('B.mon(J, "pair confirm", read_secs=6)', True, "`pair confirm` IS caught"),
        ('tx.fire("pair reject")', True, "`pair reject` IS caught"),
        ('tx.fire("pair cancel")', False, "`pair cancel` (kept) passes"),
        ('tx.fire("pair pwr")', False, "token, not substring: `pair pwr` is not `pair pw`"),
        ('tx.fire("pair auto")', False, "`pair auto` (kept) passes"),
        ('tx.fire("pair xyz")', False, "token, not substring: `pair xyz` is not `pair x`"),
    ]
    bad = 0
    for src, want, why in cases:
        got = bool(scan_source(src, "<selftest>"))
        ok = (got == want)
        print("  %s  %s" % ("PASS" if ok else "FAIL", why))
        if not ok:
            print("        expected hit=%s, got hit=%s for: %r" % (want, got, src))
            bad += 1
    print("  selftest: %d/%d" % (len(cases) - bad, len(cases)))
    return bad == 0


def main():
    if "--selftest" in sys.argv:
        return 0 if selftest() else 1
    violations = []
    for d in SCAN_DIRS:
        base = ROOT / d
        if not base.exists():
            continue
        for dirpath, dirnames, filenames in os.walk(base):
            dirnames[:] = [x for x in dirnames if x != "_archive" and not x.startswith(".")]
            for fn in filenames:
                if not fn.endswith(".py"):
                    continue
                p = Path(dirpath) / fn
                # Note: THE TWO GATES THAT NAME THE FAMILIES ON PURPOSE. Both hold the retired prefixes
                # as DATA — this file in RETIRED/PAT, check_help_retired.py in its own RETIRED tuple
                # — so a scanner that flags them is flagging the fire alarm for containing the word
                # "fire". Exempted BY NAME rather than by pattern: an exemption that matched, say,
                # "any file starting with check_" would silently excuse a real violation in the next
                # gate somebody writes.
                if p.name in (Path(__file__).name, "check_help_retired.py"):
                    continue
                try:
                    src = p.read_text(encoding="utf-8", errors="replace")
                except Exception:
                    continue
                for line, text in scan_source(src, str(p)):
                    violations.append((p.relative_to(ROOT), line, text))
    if violations:
        print("check_retired_cmds: FAIL — %d host-side use(s) of a RETIRED command family"
              % len(violations))
        for p, line, text in violations:
            print("  %s:%d  %s" % (p, line, text))
        print("  These commands no longer dispatch. A tool that sends one measures")
        print("  NOTHING and reports it as a hardware result — that is how a link test once read")
        print("  as a dead transmitter. Replacements:")
        for k, v in RETIRED.items():
            print("    %-12s -> %s" % (k, v))
        return 1
    print("check_retired_cmds: PASS — no host tool or recipe sends a retired command family")
    return 0


if __name__ == "__main__":
    sys.exit(main())

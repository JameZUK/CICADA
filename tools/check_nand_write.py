#!/usr/bin/env python3
"""Fail the build if anything but the ONE NAND writer chokepoint can program, erase or unlock the SPI-NAND.

WHY. The same chip holds the irreplaceable per-radio factory calibration (blocks 379/380), the identity record
(381/382), stock's bad-block table (block 0) and its substitute pool (384..511). The settings store (nvstore.h) needs
program and erase, in exactly the 4 blocks of the region nvregion.h approves. This gate makes "only the chokepoint, only
the region, only when armed" a property of the source rather than of care.

RULES (every *.inc.c / *.h / main.c of firmware/monitor):
  R1 `fl_out(0x2A)` (Protect Execute) appears NOWHERE. Its block protection is PERMANENT (datasheet 4.11).
  R2 the write opcodes — 0x06 Write Enable, 0x02 Program Load, 0x84 Program Load Random, 0x10 Program Execute,
     0xD8 Block Erase, 0x1F Set Feature — are sent (`fl_out(0x..)`) only inside the chokepoint functions:
       fl_nand_lock_set     0x1F (and nothing else)
       fl_nand_prog_page    0x06 0x02 0x10
       fl_nand_erase_block  0x06 0xD8
     0x84 is sent nowhere (one program per page: nvstore.h never reloads a page buffer).
  R3 the only Set Feature is `1F A0 <v>`: fl_nand_lock_set sends 0x1F immediately followed by 0xA0. Feature B0
     (ECC_E / PRT_E / BBI / HSE) and C0/D0 are never written.
  R4 fl_nand_prog_page and fl_nand_erase_block call fl_nand_write_ok(...) and return on refusal BEFORE their first
     fl_out; fl_nand_write_ok consults nv_block_allowed (the region table) and the arm record (nvk_armed).
  R5 NV_REGIONS is defined in nvregion.h and nowhere else; no other file declares an nv_region_t table.
  R7 fl_nand_load returns the page load's ECCS bits only (`st & 0x30u`): C0's PRG_F / ERS_F / WEL report the PREVIOUS
     program / erase and stay latched (datasheet Table 12) — measured: after one provoked P_FAIL every page of an erased
     block read 0x08, so whole-byte callers saw it as not clean.
  R6 the arm fingerprint's block set (flash.inc.c NVK_FP_FIRST / NVK_FP_END, used by nvk_fingerprint) equals the host's
     (firmware/tools/nandlib.py FP_FIRST, FP_END) and is exactly 376..383: a mismatch makes `nv arm` refuse every
     radio, or arms on a fingerprint that leaves a cal / identity block out.
  R8 the host side is ONE implementation: nandlib.py, imported by the nandbackup and provision recipes
     and by nandtool.py. No other host file (bench/, tools/, firmware/tools/) defines FP_FIRST / FP_END or its own
     gd32_crc / fingerprint / parse_chunk / parse_nv — a second copy is the one R6 would not be reading.

Order-only prerequisite of `make` (nandwritecheck). `--selftest` reintroduces each fault and proves the gate fires.
"""
import pathlib
import re
import os
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)
import sys
from pathlib import Path

MON = pathlib.Path(fwsrc.MON)
REPO = Path(__file__).resolve().parents[1]
RECIPE = REPO / "firmware" / "tools" / "nandlib.py"          # the host's fingerprint (R6); the name is historical
HOST_DIRS = [REPO / "bench", REPO / "tools", REPO / "firmware" / "tools"]
IMPORTERS = ["bench/recipes/nandbackup.py", "bench/recipes/provision.py", "firmware/tools/nandtool.py"]
SECOND_COPY = re.compile(r"^(?:FP_FIRST\s*,\s*FP_END\s*=|FP_FIRST\s*=|FP_END\s*=|def (?:gd32_crc|fingerprint|parse_chunk|parse_nv)\s*\()", re.M)
WRITE_OPS = {0x06, 0x02, 0x84, 0x10, 0xD8, 0x1F}
ALLOWED = {"fl_nand_lock_set": {0x1F}, "fl_nand_prog_page": {0x06, 0x02, 0x10}, "fl_nand_erase_block": {0x06, 0xD8}}
FL_OUT = re.compile(r"fl_out\(\s*\(?\s*(?:uint8_t\s*\)\s*)?(0x[0-9a-fA-F]+|\d+)\s*\)")
FUNC = re.compile(r"^static[^;{()]*?\b([A-Za-z_][A-Za-z0-9_]*)\s*\(([^)]*)\)\s*\{", re.M)


def strip_comments(t):
    t = re.sub(r"/\*.*?\*/", lambda m: re.sub(r"[^\n]", " ", m.group(0)), t, flags=re.S)
    return re.sub(r"//[^\n]*", "", t)


def functions(text):
    """{name: body} for every top-level static function (brace-matched)."""
    out = {}
    for m in FUNC.finditer(text):
        i, depth = m.end() - 1, 0
        for j in range(i, len(text)):
            if text[j] == "{": depth += 1
            elif text[j] == "}":
                depth -= 1
                if depth == 0:
                    out[m.group(1)] = (m.start(), text[i:j + 1]); break
    return out


def check_fp(fw, recipe):
    """R6: the firmware's fingerprint blocks == the recipe's == 376..383, and nvk_fingerprint uses the defines."""
    errs = []
    t = strip_comments(fw)
    a = re.search(r"#define\s+NVK_FP_FIRST\s+(\d+)u?\b", t); b = re.search(r"#define\s+NVK_FP_END\s+(\d+)u?\b", t)
    r = re.search(r"^FP_FIRST,\s*FP_END\s*=\s*(\d+)\s*,\s*(\d+)\s*$", recipe, re.M)
    if not (a and b):
        return ["R6 flash.inc.c: NVK_FP_FIRST / NVK_FP_END not defined"]
    if not r:
        return ["R6 nandlib.py: `FP_FIRST, FP_END = <first>, <end>` not found"]
    fwv, rv = (int(a.group(1)), int(b.group(1))), (int(r.group(1)), int(r.group(2)))
    if fwv != rv:
        errs.append(f"R6 fingerprint blocks differ: firmware {fwv[0]}..{fwv[1] - 1}, nandlib.py {rv[0]}..{rv[1] - 1}")
    if fwv != (376, 384):
        errs.append(f"R6 fingerprint blocks {fwv[0]}..{fwv[1] - 1} != 376..383 (cal A/B, identity A/B, Cal-2)")
    body = functions(t).get("nvk_fingerprint", (0, ""))[1]
    if "NVK_FP_FIRST" not in body or "NVK_FP_END" not in body:
        errs.append("R6 nvk_fingerprint must iterate NVK_FP_FIRST..NVK_FP_END (not literals the gate cannot see)")
    return errs


def check(files, recipe=None):
    """files: {name: source}. Returns a list of violations."""
    errs = []
    if recipe is not None:
        errs += check_fp(files.get("flash.inc.c", ""), recipe)
    owners = {}
    for name, src in files.items():
        t = strip_comments(src)
        funcs = functions(t)
        spans = sorted((start, start + len(body) + (t.find(body, start) - start), fn) for fn, (start, body) in funcs.items())
        for m in FL_OUT.finditer(t):
            v = int(m.group(1), 0)
            if v == 0x2A:
                errs.append(f"R1 {name}: fl_out(0x2A) — Protect Execute is permanent and must never be sent")
                continue
            if v not in WRITE_OPS:
                continue
            fn = next((f for (a, b, f) in spans if a <= m.start() < b), None)
            if fn not in ALLOWED or v not in ALLOWED[fn]:
                errs.append(f"R2 {name}: write opcode 0x{v:02X} sent from {fn or 'file scope'} — only the chokepoint may")
        for fn in ALLOWED:
            if fn in funcs:
                owners.setdefault(fn, []).append(name)
                body = funcs[fn][1]
                if fn == "fl_nand_lock_set":
                    if not re.search(r"fl_out\(\s*0x1[fF]\s*\)\s*;\s*fl_out\(\s*0x[aA]0\s*\)", body):
                        errs.append(f"R3 {name}: fl_nand_lock_set must send 1F immediately followed by A0 (feature A0 only)")
                else:
                    first_out = body.find("fl_out(")
                    gate = re.search(r"if\s*\(\s*!\s*fl_nand_write_ok\s*\([^)]*\)\s*\)\s*\{?[^;]*?return\b", body)
                    if not gate or (first_out >= 0 and gate.start() > first_out):
                        errs.append(f"R4 {name}: {fn} must refuse on !fl_nand_write_ok(...) before its first fl_out")
        if "fl_nand_write_ok" in funcs:
            body = funcs["fl_nand_write_ok"][1]
            if "nv_block_allowed" not in body or "nvk_armed" not in body:
                errs.append(f"R4 {name}: fl_nand_write_ok must consult nv_block_allowed AND nvk_armed")
        for m in re.finditer(r"\bnv_region_t\s+[A-Za-z_][A-Za-z0-9_]*\s*\[\s*\]\s*=", t):
            if name != "nvregion.h":
                errs.append(f"R5 {name}: a second nv_region_t table — the region lives in nvregion.h only")
    for fn in ALLOWED:
        if len(owners.get(fn, [])) != 1:
            errs.append(f"R2 the chokepoint {fn} must be defined exactly once (found in {owners.get(fn, [])})")
    if "fl_nand_write_ok" not in "".join(files.values()):
        errs.append("R4 fl_nand_write_ok is not defined")
    ld = functions(strip_comments(files.get("flash.inc.c", ""))).get("fl_nand_load", (0, ""))[1]
    if not re.search(r"if\s*\(\s*!\s*\(\s*st\s*&\s*0x01u?\s*\)\s*\)\s*return\s*\(\s*uint8_t\s*\)\s*\(\s*st\s*&\s*0x30u?\s*\)\s*;", ld):
        errs.append("R7 flash.inc.c: fl_nand_load must return (uint8_t)(st & 0x30u) — PRG_F/ERS_F/WEL are the previous op's, not the load's")
    return errs


def host_files():
    """{repo-relative path: text} of every host .py that could hold a second copy (R8); nandlib.py itself and _archive/ out."""
    out = {}
    for d in HOST_DIRS:
        for p in sorted(d.rglob("*.py")):
            if "_archive" in p.parts or "__pycache__" in p.parts or p == RECIPE:
                continue
            out[str(p.relative_to(REPO))] = p.read_text(errors="ignore")
    return out


def check_hosts(hosts):
    """R8: no second host copy of the fingerprint / CRC / parsers, and the three users import nandlib."""
    errs = []
    for name, src in sorted(hosts.items()):
        m = SECOND_COPY.search(src)
        if m:
            errs.append(f"R8 {name}: `{m.group(0).strip()}` — a second host copy of nandlib.py's NAND protocol; import nandlib")
    for name in IMPORTERS:
        if name not in hosts:
            errs.append(f"R8 {name}: missing (moved? update IMPORTERS)")
        elif not re.search(r"^import nandlib\b", hosts[name], re.M):
            errs.append(f"R8 {name}: does not `import nandlib` — the NAND / font protocol has one implementation")
    return errs


def load():
    files = {}
    for p in sorted(list((pathlib.Path(_p) for _p in fwsrc.glob("*.inc.c"))) + list((pathlib.Path(_p) for _p in fwsrc.glob("*.h"))) + [pathlib.Path(fwsrc.path("main.c"))]):
        if p.name in ("nandsim.h",):            # host-only chip model: never compiled into the firmware
            continue
        files[p.name] = p.read_text(errors="ignore")
    return files


def selftest():
    base, rec, hosts = load(), RECIPE.read_text(), host_files()
    if check(base, rec) or check_hosts(hosts):
        print("check_nand_write --selftest: the tree itself fails:", (check(base, rec) + check_hosts(hosts))[:3]); return 1
    def mut(desc, fname, old, new, *more):
        """one edit (fname, old, new), or several: more = further (fname, old, new) triples applied together"""
        f, r, h = dict(base), rec, dict(hosts)
        for fn, o, n in ((fname, old, new),) + tuple(more):
            if fn == "nandlib.py":
                if o not in r:
                    return f"mutant '{desc}' did not apply"
                r = r.replace(o, n, 1)
            elif "/" in fn:
                if o not in h[fn]:
                    return f"mutant '{desc}' did not apply"
                h[fn] = h[fn].replace(o, n, 1)
            else:
                if o not in f[fn]:
                    return f"mutant '{desc}' did not apply"
                f[fn] = f[fn].replace(o, n, 1)
        return None if (check(f, r) or check_hosts(h)) else f"mutant '{desc}' PASSED the gate"
    fl = "flash.inc.c"
    cases = [
        ("Protect Execute sent", fl, "static void cmd_flash(int argc, char *argv[])\n{\n", "static void cmd_flash(int argc, char *argv[])\n{\n    fl_out(0x2A);\n"),
        ("erase outside the chokepoint", fl, "static void cmd_flash(int argc, char *argv[])\n{\n", "static void cmd_flash(int argc, char *argv[])\n{\n    fl_out(0xD8);\n"),
        ("feature B0 written", fl, "fl_out(0x1F); fl_out(0xA0);", "fl_out(0x1F); fl_out(0xB0);"),
        ("program before the check", fl, "    if(!fl_nand_write_ok(block, 1)) return 0;", "    fl_out(0x06);\n    if(!fl_nand_write_ok(block, 1)) return 0;"),
        ("check dropped from erase", fl, "    if(!fl_nand_write_ok(block, 0)) return 0;", "    (void)0;"),
        ("allowlist not consulted", fl, "nv_block_allowed(r, block)", "(r != 0)"),
        ("arm not consulted", fl, "nvk_armed()", "1"),
        ("random-load opcode", fl, "    fl_out(0x10);", "    fl_out(0x84);\n    fl_out(0x10);"),
        ("second region table", fl, "static k_mutex g_nand;", "static const nv_region_t X_REGIONS[] = { {0,0,0,0,0} };\nstatic k_mutex g_nand;"),
        ("firmware fingerprint drops Cal-2", fl, "#define NVK_FP_END   384u", "#define NVK_FP_END   383u"),
        ("host fingerprint drops Cal-2", "nandlib.py", "FP_FIRST, FP_END = 376, 384", "FP_FIRST, FP_END = 376, 383"),
        ("both shrink together", fl, "#define NVK_FP_FIRST 376u", "#define NVK_FP_FIRST 379u",
         ("nandlib.py", "FP_FIRST, FP_END = 376, 384", "FP_FIRST, FP_END = 379, 384")),
        ("R8 a recipe keeps its own fingerprint blocks", "bench/recipes/nandbackup.py", "import nandlib as L\n",
         "import nandlib as L\nFP_FIRST, FP_END = 376, 384\n"),
        ("R8 the user tool grows its own CRC", "firmware/tools/nandtool.py", "def open_radio(port):",
         "def gd32_crc(data):\n    return 0\n\n\ndef open_radio(port):"),
        ("R8 provision stops importing nandlib", "bench/recipes/provision.py", "import nandlib as L", "import _chanconf as L"),
        ("page load returns the whole status byte", fl, "return (uint8_t)(st & 0x30u);", "return st;"),
        ("page load keeps PRG_F", fl, "return (uint8_t)(st & 0x30u);", "return (uint8_t)(st & 0x38u);"),
        ("fingerprint loop on literals", fl, "blk < NVK_FP_END; blk = blk ? blk + 1u : NVK_FP_FIRST", "blk < 384u; blk = blk ? blk + 1u : 376u"),
    ]
    bad = [r for r in (mut(*c) for c in cases) if r]
    if bad:
        print("check_nand_write --selftest FAILED:", "; ".join(bad)); return 1
    print(f"check_nand_write --selftest: OK — {len(cases)} reintroduced faults all caught")
    return 0


if __name__ == "__main__":
    if "--selftest" in sys.argv:
        sys.exit(selftest())
    e = check(load(), RECIPE.read_text()) + check_hosts(host_files())
    if e:
        print("check_nand_write FAILED:"); [print("  " + x) for x in e]; sys.exit(1)
    print("check_nand_write: OK — NAND program/erase/unlock only in the chokepoint, region + arm checked first, 0x2A never, feature A0 only, fingerprint = nandlib's, one host copy")

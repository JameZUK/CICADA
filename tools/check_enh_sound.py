#!/usr/bin/env python3
"""check_enh_sound.py — do the monitor's four "Enhance Sound" equaliser profiles match what a REAL D878 sends?

WHY THIS EXISTS (#72, 2026-11-28)
---------------------------------
Stock's setting Radio Set > Voice Func > "Enhance Sound" (Normal / Mic Enhance / Indoor / Outdoor) selects one of FOUR
sequences of six SCT 0x70 EQUALIZER_FILTER blocks. Until #72 the monitor replayed profile 0 from a capture and had no
setting; mode_dmr.inc.c now carries all four as decoded tables (g_eq_set / g_eq_prof) and sends the one in force through
EQ_STEPS. Three of the four profiles appear in NO capture we hold, so check_dmr_entry.py (which holds profile 0 against the
cold-entry capture) cannot see a wrong byte in them. This gate can: like check_rf_init.py it derives the reference from the
STOCK IMAGE itself — no golden list lives in this file, both sides are derived, so agreement means something.

HOW
---
objdump disassembles stock's loader enh_sound_load (flash 0x080896a0) and this INTERPRETS it once per profile value:
the function builds a 12-byte record on its stack (a C bitfield index byte + ten coefficient bytes), calls the 0x70 sender,
and waits delay_ms(500) (= 50 ms) between blocks. Every instruction the interpreter does not model is a FAILURE, never
a skip — a walker that passes over what it cannot read reads as agreement (R-C5).

WHAT IT REQUIRES OF THE FIRMWARE (on live code — comments cannot satisfy it). The tables and the RAM image of the six
blocks live in sct.inc.c; the steps and the profile change in mode_dmr.inc.c; the substitution in voice.inc.c.
  1. g_eq_prof[p] expanded through g_eq_set == stock's six blocks for p = 0..3, in stock's order;
  2. THE DEFAULT (#76, operator 2026-11-28: "enable mic enhance by default"): ENH_SOUND_DEFAULT is 1 (Mic Enhance), g_enh_sound
     starts at it, and g_eq_blk's initialiser == THAT profile expanded — an arm that runs before any
     eq_profile_fill() must send the profile the setting shows (a static initialiser cannot call the fill: a mirror);
  3. EQ_STEPS is exactly the six S_RAWP(0x00, g_eq_blk[i], 12) in order with S_DELAY(50) between (stock's 50 ms pacing);
  4. dmr_rx_enter sends EQ_STEPS and eq_reload_tbl is EQ_STEPS alone (one sender for the entry and for a profile change);
  5. eq_profile_fill() writes the field byte, the profile's index byte and the set's ten bytes into the block;
  6. EVERY OTHER SENDER FOLLOWS THE IMAGE: the FM entry's capture (audio.inc.c g_sct_init) carries stock's Normal blocks
     literally, so field 0x70's policy row must name SUB_EQ70 (type 0x00, 12 bytes) and sct_canon_subst must replace such a
     record with eq_blk_for(index) — otherwise a DMR -> FM switch reloads Normal behind a setting that says otherwise;
  7. eq_blk_for() keys a block by (section, bit 5) — and the STOCK IMAGE is held to the order that key assumes: every
     profile sends (section 1, 2, 3) x (bit 5 clear, set), in that order.

`--selftest` proves it by reintroducing each fault (gateproof).
"""
import os, re, subprocess, sys
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)
import private_ref   # a reference that is not distributed: required in the maintainer's tree, SKIPPED in a public one

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(HERE)


def _find(*cands):
    for c in cands:
        if os.path.exists(c):
            return c
    return cands[0]


IMAGE = private_ref.D878_IMAGE
MONDIR = fwsrc.MON
SRCS = ("sct.inc.c", "mode_dmr.inc.c", "voice.inc.c")     # tables + image · steps + profile change · the substitution


def read_sources():
    """The three files this gate judges, as one text (a missing one is a failure, never a skip)."""
    return "\n".join(open(fwsrc.path(f), encoding="utf-8", errors="replace").read() for f in SRCS)
BASE = 0x08004000
LOADER = (0x080896a0, 0x08089e60)     # enh_sound_load — runtime addresses; the Ghidra ELF sits 0x10000 higher
SEND70 = 0x08086b80                   # sct_send_field_70 (ELF 0x08096b80)
DELAY = 0x080825b0                    # delay_ms(n): n = 500 is 50 ms (it calls delay_ticks(n / 10))
OBJDUMP = os.environ.get("OBJDUMP", "arm-none-eabi-objdump")
NPROF = 4
DEFAULT_PROFILE = 1    # ★ #76 Mic Enhance — the profile a radio with no saved Sound setting comes up in (operator 2026-11-28)


def disasm(lo, hi):
    out = subprocess.run(
        [OBJDUMP, "-D", "-b", "binary", "-m", "arm", "-M", "force-thumb", "--adjust-vma=0x%x" % BASE,
         "--start-address=0x%x" % lo, "--stop-address=0x%x" % hi, IMAGE],
        capture_output=True, text=True, check=True).stdout
    ins = {}
    order = []
    for ln in out.splitlines():
        # objdump's own columns are TAB separated: "<addr>:\t<halfwords>\t<mnemonic>\t<operands>" — split on the tabs, so a
        # mnemonic made of hex letters can never be read as a code halfword
        f = ln.split("\t")
        m = re.fullmatch(r"\s*([0-9a-f]+):", f[0]) if len(f) >= 3 else None
        if not m or not re.fullmatch(r"(?:[0-9a-f]{4} ?)+\s*", f[1]):
            continue
        addr = int(m.group(1), 16)
        size = 2 * len(f[1].split())
        args = re.split(r"[;@]", "\t".join(f[3:]))[0].strip()
        ins[addr] = (f[2].strip(), [x.strip() for x in re.split(r",\s*(?![^\[]*\])", args) if x.strip()], size)
        order.append(addr)
    return ins, order


class Unmodelled(Exception):
    pass


def _imm(s):
    s = s.strip().lstrip("#")
    return int(s, 0)


def _spoff(s):
    m = re.fullmatch(r"\[sp(?:,\s*#(\d+))?\]", s.strip())
    return (int(m.group(1)) if m.group(1) else 0) if m else None


def run_profile(ins, p):
    """Interpret the loader with the selector byte = p. -> [("b", index, ten bytes) | ("d", n)]"""
    pc = LOADER[0]
    reg = {}
    mem = [0] * 16
    z = False
    out = []
    for _ in range(4000):
        if pc not in ins:
            raise Unmodelled("fell off the disassembly at 0x%08x" % pc)
        mn, a, size = ins[pc]
        nxt = pc + size
        base = mn.split(".")[0]
        if base in ("push", "nop"):
            pass
        elif base == "pop":
            if any("pc" in x for x in a):
                return out
        elif base in ("movs", "mov"):
            if a[1] == "sp":
                reg[a[0]] = "sp"
            elif a[1].startswith("#"):
                reg[a[0]] = _imm(a[1])
            else:
                raise Unmodelled("0x%08x %s %s" % (pc, mn, a))
        elif base == "str" and _spoff(a[1]) is not None:
            off, v = _spoff(a[1]), reg.get(a[0])
            if not isinstance(v, int):
                raise Unmodelled("0x%08x word store of a non-constant" % pc)
            for k in range(4):
                mem[off + k] = (v >> (8 * k)) & 0xFF
        elif base == "ldr" and "[pc" in a[1]:
            reg[a[0]] = "ptr"                                   # the selector's address
        elif base == "ldrb":
            off = _spoff(a[1])
            if off is not None:
                reg[a[0]] = mem[off]
            elif reg.get(re.match(r"\[(\w+)", a[1]).group(1)) == "ptr":
                reg[a[0]] = p                                   # THE selector read: enh_sound_sel
            else:
                raise Unmodelled("0x%08x %s %s" % (pc, mn, a))
        elif base == "strb" and _spoff(a[1]) is not None:
            v = reg.get(a[0])
            if not isinstance(v, int):
                raise Unmodelled("0x%08x byte store of a non-constant" % pc)
            mem[_spoff(a[1])] = v & 0xFF
        elif base == "bic" and len(a) == 3 and a[2].startswith("#"):
            reg[a[0]] = reg[a[1]] & ~_imm(a[2]) & 0xFFFFFFFF
        elif base in ("adds", "add") and a[-1].startswith("#") and a[0] != "sp":
            src = a[1] if len(a) == 3 else a[0]
            reg[a[0]] = (reg[src] + _imm(a[-1])) & 0xFFFFFFFF
        elif base == "add" and a[0] == "sp":
            pass                                                # the epilogue's stack release
        elif base == "cmp" and a[1].startswith("#"):
            z = (reg[a[0]] == _imm(a[1]))
        elif base in ("cbz", "cbnz"):
            if (reg[a[0]] == 0) == (base == "cbz"):
                nxt = int(a[1], 16)
        elif base in ("beq", "bne"):
            if z == (base == "beq"):
                nxt = int(a[0], 16)
        elif base == "b":
            nxt = int(a[0], 16)
        elif base == "bl":
            t = int(a[0], 16)
            if t == SEND70:
                if reg.get("r0") != "sp":
                    raise Unmodelled("0x%08x the 0x70 sender is not given the stack record" % pc)
                out.append(("b", mem[0], tuple(mem[1:11])))
            elif t == DELAY:
                out.append(("d", reg.get("r0")))
            else:
                raise Unmodelled("0x%08x call to 0x%08x" % (pc, t))
        elif base == "bx":
            return out
        else:
            raise Unmodelled("0x%08x %s %s" % (pc, mn, " ".join(a)))
        pc = nxt
    raise Unmodelled("did not return")


def stock_profiles():
    ins, _ = disasm(*LOADER)
    return [run_profile(ins, p) for p in range(NPROF)]


def live(src):
    """C with comments and string literals blanked (a comment or a help text cannot satisfy a rule)."""
    src = re.sub(r"/\*.*?\*/", lambda m: re.sub(r"[^\n]", " ", m.group(0)), src, flags=re.S)
    src = re.sub(r"//[^\n]*", "", src)
    return re.sub(r'"(?:\\.|[^"\\])*"', '""', src)


def _bytes(expr, macros):
    out = []
    for tok in [t.strip() for t in expr.split(",") if t.strip()]:
        if tok in macros:
            out += macros[tok]
        else:
            out.append(int(tok, 0))
    return out


def ours(src=None):
    """-> (profiles, blk_init, errs) from the firmware's live code (read_sources() unless a text is given)."""
    errs = []
    if src is None:
        src = read_sources()
    s = live(src)
    macros = {m.group(1): [int(x, 16) for x in re.findall(r"0x([0-9a-fA-F]{2})", m.group(2))]
              for m in re.finditer(r"^#define\s+(EQ_[A-Z]\d)\s+((?:0x[0-9a-fA-F]{2}\s*,?\s*)+)$", s, re.M)}
    en = re.search(r"enum\s*\{\s*(EQS_\w+\s*=\s*0\s*(?:,\s*EQS_\w+\s*)*)\}", s)
    names = [x.split("=")[0].strip() for x in en.group(1).split(",")] if en else []
    st = re.search(r"static const uint8_t g_eq_set\[5\]\[10\]\s*=\s*\{(.*?)\};", s, re.S)
    sets = [_bytes(x, macros) for x in re.findall(r"\{([^{}]*)\}", st.group(1))] if st else []
    if len(names) != len(sets) or not sets or any(len(x) != 10 for x in sets):
        errs.append("g_eq_set / its EQS_ enum not found or not five 10-byte sets (names %d, sets %d)" % (len(names), len(sets)))
        return [], [], errs
    idx = {n: i for i, n in enumerate(names)}
    pr = re.search(r"static const uint8_t g_eq_prof\[ENH_SOUND_N\]\[6\]\[2\]\s*=\s*\{(.*?)\n\};", s, re.S)
    profs = []
    if pr:
        for row in re.findall(r"\{\s*((?:\{[^{}]*\}\s*,?\s*){6})\}", pr.group(1)):
            blocks = []
            for i_, set_ in re.findall(r"\{\s*(0x[0-9a-fA-F]{2})\s*,\s*(EQS_\w+)\s*\}", row):
                blocks.append((int(i_, 16), tuple(sets[idx[set_]]) if set_ in idx else None))
            profs.append(blocks)
    bl = re.search(r"static uint8_t g_eq_blk\[6\]\[12\]\s*=\s*\{(.*?)\};", s, re.S)
    blk = [_bytes(x, macros) for x in re.findall(r"\{([^{}]*)\}", bl.group(1))] if bl else []
    return profs, blk, errs


def check(src_text=None):
    src = src_text if src_text is not None else read_sources()
    bad = []
    try:
        stock = stock_profiles()
    except Unmodelled as e:
        return ["the stock loader holds an instruction this gate does not model (%s) — fix the walker, do not skip it" % e]
    for p, seq in enumerate(stock):
        kinds = "".join(k[0] for k in seq)
        if kinds != "bdbdbdbdbdb" or any(k[0] == "d" and k[1] != 500 for k in seq):
            bad.append("stock profile %d is not six blocks 500 apart (%s) — the walker or the image changed" % (p, kinds))
    if bad:
        return bad
    for p, seq in enumerate(stock):                      # (7) the order eq_blk_for()'s key assumes — a fact about STOCK
        for i, k in enumerate(x for x in seq if x[0] == "b"):
            if (k[1] & 0x0F, (k[1] >> 5) & 1) != (i // 2 + 1, i % 2):
                bad.append("stock profile %d block %d has index 0x%02x: not (section %d, bit5 %d) — eq_blk_for()'s key "
                           "(section, bit 5) no longer names a unique row; redesign the substitution"
                           % (p, i + 1, k[1], i // 2 + 1, i % 2))
    if bad:
        return bad
    profs, blk, errs = ours(src)
    bad += errs
    if errs:
        return bad
    if len(profs) != NPROF or any(len(b) != 6 for b in profs):
        bad.append("g_eq_prof is not %d profiles of six { index, set } blocks (found %s)" % (NPROF, [len(b) for b in profs]))
        return bad
    names = ("Normal", "Mic Enhance", "Indoor", "Outdoor")
    for p in range(NPROF):
        want = [(k[1], k[2]) for k in stock[p] if k[0] == "b"]
        for i, (w, o) in enumerate(zip(want, profs[p])):
            if w != o:
                bad.append("profile %d (%s) block %d: stock sends index 0x%02x %s, ours index 0x%02x %s"
                           % (p, names[p], i + 1, w[0], bytes(w[1]).hex(), o[0], bytes(o[1]).hex() if o[1] else "?"))
    s = live(src)
    dm = re.search(r"^#define\s+ENH_SOUND_DEFAULT\s+(\d+)u\b", s, re.M)
    dflt = int(dm.group(1)) if dm else -1
    if dflt != DEFAULT_PROFILE:
        bad.append("ENH_SOUND_DEFAULT is %s, not %d (%s) — Mic Enhance is the chosen default; "
                   "changing it is a product decision, not a code edit" % (dm.group(1) if dm else "missing", DEFAULT_PROFILE, names[DEFAULT_PROFILE]))
    if not re.search(r"static\s+uint8_t\s+g_enh_sound\s*=\s*ENH_SOUND_DEFAULT\s*;", s):
        bad.append("g_enh_sound does not start at ENH_SOUND_DEFAULT — the setting would show one profile while the boot "
                   "image holds another")
    if 0 <= dflt < NPROF:
        want0 = [[0x70, i_] + list(c) for i_, c in profs[dflt]]
        if blk != want0:
            bad.append("g_eq_blk's initialiser is not profile %d (%s) expanded — an arm before eq_profile_fill() would "
                       "send a profile the setting does not show" % (dflt, names[dflt]))
    steps = re.search(r"#define EQ_STEPS\s*\\\n(.*?)\nARM_TABLE\(eq_reload_tbl,\s*EQ_STEPS\);", s, re.S)
    flat = re.sub(r"[\\\s]", "", steps.group(1)) if steps else ""
    want = ",".join("S_RAWP(0x00,g_eq_blk[%d],12)%s" % (i, ",S_DELAY(50)" if i < 5 else "") for i in range(6))
    if flat != want:
        bad.append("EQ_STEPS is not the six S_RAWP(0x00, g_eq_blk[i], 12) in order with S_DELAY(50) between, followed by "
                   "ARM_TABLE(eq_reload_tbl, EQ_STEPS) — stock paces the blocks 50 ms apart and sends all six on a change")
    i = s.find("ARM_TABLE(dmr_rx_enter,")
    j = s.find("\n);", i) if i >= 0 else -1
    if i < 0 or j < 0 or len(re.findall(r"^\s*EQ_STEPS\s*,", s[i:j], re.M)) != 1:
        bad.append("dmr_rx_enter does not send EQ_STEPS exactly once — the entry and a profile change must send the "
                   "same six steps (one sender)")
    if not re.search(r"g_eq_blk\[i\]\[0\]\s*=\s*0x70u;\s*g_eq_blk\[i\]\[1\]\s*=\s*g_eq_prof\[p\]\[i\]\[0\];\s*"
                     r"memcpy\(&g_eq_blk\[i\]\[2\],\s*g_eq_set\[g_eq_prof\[p\]\[i\]\[1\]\],\s*10u\);", s):
        bad.append("eq_profile_fill() does not build a block as { 0x70, the profile's index byte, the set's ten bytes }")
    # (6) every other sender follows the image
    if not re.search(r"\{\s*0x70u\s*,\s*0x00u\s*,\s*0u\s*,\s*0x00u\s*,\s*12u\s*,\s*GATE_NONE\s*,\s*SUB_EQ70\s*,", s):
        bad.append("field 0x70's policy row (sct.inc.c g_fieldpol) is not { type 0x00, 12 bytes, SUB_EQ70 } — the FM "
                   "entry's capture would send stock's Normal blocks whatever profile is in force")
    if not re.search(r"if\(g_fieldpol\[pi\]\.subst == SUB_EQ70\)\{\s*const uint8_t \*b = eq_blk_for\(in\[1\]\);\s*"
                     r"if\(!b \|\| !memcmp\(b, in, 12u\)\) return 0;\s*memcpy\(out, b, 12u\);\s*return 1;\s*\}", s):
        bad.append("sct_canon_subst (voice.inc.c) does not replace a 0x70 record with eq_blk_for(index) — the image is "
                   "not what every sender sends")
    if not re.search(r"static const uint8_t \*eq_blk_for\(uint8_t idx\)\{\s*uint8_t sec = \(uint8_t\)\(idx & 0x0Fu\);\s*"
                     r"if\(sec < 1u \|\| sec > 3u\) return 0;\s*"
                     r"return g_eq_blk\[\(sec - 1u\) \* 2u \+ \(\(idx >> 5\) & 1u\)\];\s*\}", s):
        bad.append("eq_blk_for() is not row = (section - 1) * 2 + bit 5 — the key stock's block order gives")
    return bad


def main():
    bad = check()
    if bad:
        print("check_enh_sound: FAIL")
        for b in bad:
            print("  ⛔ " + b)
        return 1
    print("check_enh_sound: PASS — the four Enhance Sound profiles (Normal / Mic Enhance / Indoor / Outdoor) equal the "
          "stock image's own six-block sequences; one sender, 50 ms pacing")
    return 0


def selftest():
    """Fault injection via the shared gateproof harness."""
    import gateproof
    M, T, V = "mode_dmr.inc.c", "sct.inc.c", "voice.inc.c"      # steps · tables + image · the substitution
    return gateproof.prove(__file__, [
        ("a coefficient byte wrong in a set no capture covers (B2, Mic Enhance)", T,
         "#define EQ_B2 0x9c,0xc2,0x33,0x4c,0x41,0x0d,", "#define EQ_B2 0x9c,0xc2,0x33,0x4c,0x41,0x0e,"),
        ("Outdoor's low block given the Mic Enhance set", T,
         "{0x12,EQS_C2}", "{0x12,EQS_B2}"),
        ("a flag bit dropped from an index byte (Indoor 0x13 -> 0x03)", T,
         "{0x13,EQS_A3}", "{0x03,EQS_A3}"),
        ("two profiles swapped (Mic Enhance <-> Indoor rows)", T,
         "    { {0x01,EQS_A1}, {0x31,EQS_A1}, {0x02,EQS_B2}, {0x32,EQS_B2}, {0x03,EQS_A3}, {0x33,EQS_A3} },   /* 1 Mic Enhance */\n"
         "    { {0x11,EQS_A1}, {0x21,EQS_A1}, {0x12,EQS_A2}, {0x22,EQS_A2}, {0x13,EQS_A3}, {0x23,EQS_A3} },   /* 2 Indoor      */\n",
         "    { {0x11,EQS_A1}, {0x21,EQS_A1}, {0x12,EQS_A2}, {0x22,EQS_A2}, {0x13,EQS_A3}, {0x23,EQS_A3} },   /* 1 Mic Enhance */\n"
         "    { {0x01,EQS_A1}, {0x31,EQS_A1}, {0x02,EQS_B2}, {0x32,EQS_B2}, {0x03,EQS_A3}, {0x33,EQS_A3} },   /* 2 Indoor      */\n"),
        ("the boot image of the six blocks is not the default profile (an index byte: Mic Enhance's 0x31 -> Normal's 0x21)", T,
         "    { 0x70, 0x01, EQ_A1 }, { 0x70, 0x31, EQ_A1 }, { 0x70, 0x02, EQ_B2 },",
         "    { 0x70, 0x01, EQ_A1 }, { 0x70, 0x21, EQ_A1 }, { 0x70, 0x02, EQ_B2 },"),
        ("the boot image left on Normal's coefficients while the default says Mic Enhance", T,
         "    { 0x70, 0x32, EQ_B2 }, { 0x70, 0x03, EQ_A3 }, { 0x70, 0x33, EQ_A3 } };",
         "    { 0x70, 0x32, EQ_A2 }, { 0x70, 0x03, EQ_A3 }, { 0x70, 0x33, EQ_A3 } };"),
        ("the default put back to Normal (the constant)", T,
         "#define ENH_SOUND_DEFAULT 1u", "#define ENH_SOUND_DEFAULT 0u"),
        ("the setting starts at a literal, not at the default the image follows", T,
         "static uint8_t g_enh_sound = ENH_SOUND_DEFAULT;", "static uint8_t g_enh_sound = 0u;"),
        ("the pacing between two blocks removed", M,
         "S_RAWP(0x00, g_eq_blk[2], 12), S_DELAY(50), S_RAWP(0x00, g_eq_blk[3], 12), S_DELAY(50), \\",
         "S_RAWP(0x00, g_eq_blk[2], 12), S_RAWP(0x00, g_eq_blk[3], 12), S_DELAY(50), \\"),
        ("a block sent twice and one never (steps point at the wrong image row)", M,
         "S_RAWP(0x00, g_eq_blk[4], 12), S_DELAY(50), S_RAWP(0x00, g_eq_blk[5], 12)",
         "S_RAWP(0x00, g_eq_blk[4], 12), S_DELAY(50), S_RAWP(0x00, g_eq_blk[4], 12)"),
        ("the entry no longer sends the equaliser steps", M,
         "    EQ_STEPS,", "    "),
        ("the fill takes the index byte from another profile row", T,
         "g_eq_blk[i][1] = g_eq_prof[p][i][0];", "g_eq_blk[i][1] = g_eq_prof[0][i][0];"),
        ("the correct table only in a comment, the live one wrong", T,
         "    { {0x11,EQS_A1}, {0x31,EQS_A1}, {0x12,EQS_C2}, {0x32,EQS_A2}, {0x03,EQS_A3}, {0x33,EQS_A3} },   /* 3 Outdoor     */\n",
         "    /* { {0x11,EQS_A1}, {0x31,EQS_A1}, {0x12,EQS_C2}, {0x32,EQS_A2}, {0x03,EQS_A3}, {0x33,EQS_A3} }, */\n"
         "    { {0x11,EQS_A1}, {0x31,EQS_A1}, {0x12,EQS_C2}, {0x32,EQS_A2}, {0x13,EQS_A3}, {0x33,EQS_A3} },   /* 3 Outdoor     */\n"),
        ("the FM entry's blocks no longer follow the profile (policy row back to no substitution)", T,
         "{ 0x70u,0x00u,0u, 0x00u,12u, GATE_NONE,SUB_EQ70,", "{ 0x70u,0x00u,0u, 0x00u,12u, GATE_NONE,SUB_NONE,"),
        ("the substitution rule removed from the one substitution point", V,
         "    if(g_fieldpol[pi].subst == SUB_EQ70){\n", "    if(0){\n"),
        ("the row key ignores bit 5 (both halves of a section get the first half's block)", T,
         "return g_eq_blk[(sec - 1u) * 2u + ((idx >> 5) & 1u)];", "return g_eq_blk[(sec - 1u) * 2u];"),
    ])


if __name__ == "__main__":
    private_ref.need(IMAGE)
    sys.exit(selftest() if "--selftest" in sys.argv else main())

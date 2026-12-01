#!/usr/bin/env python3
"""check_rf_init.py — does the monitor's AT1846S init table match what a REAL D878 writes?

WHY THIS EXISTS
---------------
`g_rf_init` in firmware/monitor/src/radio/rf.inc.c was transcribed from the **868** image. The AT1846S is
a hardware primitive, so the 868 is a legitimate source for the SHAPE of the init — but not for its
VALUES, and on 2026-08-21 the two images turned out to disagree: registers 0x67-0x76 are a full
non-zero coefficient bank on the 868 and **zero** on the D878 (0x6A = 0x0410 excepted), with
0x77 = 0x2284 rather than 0x2264. The radios are 878s. We were loading another radio's coefficients.

A comment saying "re-derived from the D878" is not a guarantee; the next edit can undo it silently.
So this reads the sequence out of the **D878 binary** and compares it to the **shipped table**. No
golden list lives in this file — both sides are derived, so agreement means something.

HOW
---
objdump disassembles the two functions that make up stock's init and this walks the instruction
stream tracking r0/r1, emitting a write on every call to the AT1846S write primitive and a delay on
every call to the ms-delay helper. Addresses are RUNTIME (the raw app image is based at 0x08004000);
the Ghidra ELF sits 0x10000 higher (ELF VA = flash VA + 0x10000, for code).
"""
import re, subprocess, sys, os
import private_ref   # a reference that is not distributed: required in the maintainer's tree, SKIPPED in a public one

HERE   = os.path.dirname(os.path.abspath(__file__))
REPO   = os.path.dirname(HERE)


def _find(*cands):
    """First candidate that exists. The bench host is a FLAT deploy — deploy.sh drops every tool and
    rf.inc.c into one directory — so a repo-relative path resolves to nonsense there and the failure
    (a path under the bench host's home) points at the wrong thing entirely."""
    for c in cands:
        if c and os.path.exists(c):
            return c
    return cands[0]


IMAGE  = private_ref.D878_IMAGE
RFINC  = _find(os.path.join(REPO, "firmware/monitor/src/radio/rf.inc.c"),
               os.path.join(HERE, "rf.inc.c"))
BASE   = 0x08004000
WRITE  = 0x0807a6fc          # AT1846S write primitive  (ELF 0x0808a6fc) — the iocap RF-WR hook site
DELAY  = 0x08007e08          # ms delay helper          (ELF 0x08017e08)
# stock's init is two functions: the reset preamble, then the main register map
FUNCS  = [("at1846s_reset (reset preamble)", 0x0805e870, 0x0805e8ce),
          ("at1846s_init (main init)",      0x0805e8ce, 0x0805eab0)]
OBJDUMP = os.environ.get("OBJDUMP", "arm-none-eabi-objdump")


def disasm(lo, hi):
    out = subprocess.run(
        [OBJDUMP, "-D", "-b", "binary", "-m", "arm", "-M", "force-thumb",
         "--adjust-vma=0x%x" % BASE,
         "--start-address=0x%x" % lo, "--stop-address=0x%x" % hi, IMAGE],
        capture_output=True, text=True, check=True).stdout
    return out.splitlines()


RF_CHIP_FLAG = 0x20000de0   # rf_is_1846n = (NAND 0x02FA0120 == "1846N"): set on an AT1846N, clear on our AT1846S units


def _lit32(addr):
    """The 32-bit literal-pool word at flash VA `addr` (what `ldr rX, [pc, #n]` loads)."""
    with open(IMAGE, "rb") as f:
        f.seek(addr - BASE)
        b = f.read(4)
    return int.from_bytes(b, "little") if len(b) == 4 else None


def walk(lines):
    """Track r0/r1 through the stream; emit ('w', reg, val, cond) and ('d', ms).

    cond is None for an unconditional write, else (flag_addr, "set"|"clear", arm_addr): the write runs only when
    the byte at flag_addr is non-zero ("set") or zero ("clear"). flag_addr is None when the branch tests something
    this walker could not resolve — callers must treat that as UNMODELLED and fail, never as unconditional.

    BRANCH-AWARE. A straight-line walk of stock reads
    `if (rf_is_1846n) write(0x0F, 0x8C24)` — an AT1846N-only row — as unconditional, and our table passed for
    writing it on every AT1846S (it broke a bench radio's PLL lock: 0/6 vs 6/6 locked). The same blindness made the two
    arms of at1846s_map_wide's `0x13 = flag ? 0xB100 : 0xA100` read as "a B100 strobe, then A100".
    Shapes handled (both measured in stock): `ldr rX,[pc,#n]; ldrb rX,[rX]; cbz/cbnz rX, T` opens a then-arm
    [here, T); an unconditional forward `b T2` as the then-arm's last instruction makes [T, T2) its else-arm."""
    r = {}          # r0..r7 -> int constant | ("ptr", addr) | ("flag", addr)
    ops = []
    regions = []    # [lo, hi, flag_addr, sense]
    for ln in lines:
        m = re.match(r"\s*([0-9a-f]+):\s+[0-9a-f ]+\s+(\S+)\s*(.*)", ln)
        if not m:
            continue
        addr = int(m.group(1), 16)
        mn, rest = m.group(2), m.group(3)
        args = re.split(r"[;@]", rest)[0].strip()
        a = [x.strip() for x in args.split(",")]
        if mn in ("cbz", "cbnz") and len(a) == 2:
            t = int(a[1], 16)
            if t > addr:
                v = r.get(a[0])
                flag = v[1] if isinstance(v, tuple) and v[0] == "flag" else None
                # cbz skips when zero, so the fall-through arm runs when the flag is SET (and vice versa)
                regions.append([addr, t, flag, "set" if mn == "cbz" else "clear"])
            continue
        if mn in ("b", "b.n", "b.w") and a and re.fullmatch(r"(0x)?[0-9a-f]+", a[0]):
            t = int(a[0], 16)
            for lo, hi, flag, sense in list(regions):
                if t > addr and hi - 4 <= addr < hi and lo < addr:      # last instr of a then-arm jumping forward
                    regions.append([hi, t, flag, "clear" if sense == "set" else "set"])
            continue
        if mn in ("ldr", "ldr.w") and len(a) >= 2 and "[pc" in args:
            lm = re.search(r"\(0x([0-9a-f]+)\)", rest)
            if lm and a[0].startswith("r"):
                w = _lit32(int(lm.group(1), 16))
                r[a[0]] = ("ptr", w) if w is not None else None
                continue
        if mn == "ldrb" and len(a) >= 2 and a[0].startswith("r"):
            base = re.match(r"\[(r\d+)(?:,\s*#0)?\]", ",".join(a[1:]).strip())
            v = r.get(base.group(1)) if base else None
            r[a[0]] = ("flag", v[1]) if isinstance(v, tuple) and v[0] == "ptr" else None
            continue
        if mn in ("movs", "mov.w", "movw", "mov"):
            if len(a) == 2 and a[0] in ("r0", "r1"):
                if a[1].startswith("#"):
                    r[a[0]] = int(a[1][1:], 0)
                elif a[1] in ("r0", "r1"):
                    r[a[0]] = r.get(a[1])
                else:
                    r.pop(a[0], None)
        elif mn == "bl":
            t = int(a[0].split()[0], 16)
            if t == WRITE:
                inner = [g for g in regions if g[0] < addr < g[1]] or [g for g in regions if g[0] <= addr < g[1]]
                cond = None
                if inner:
                    g = min(inner, key=lambda g: g[1] - g[0])
                    cond = (g[2], g[3], g[0])
                ops.append(("w", r.get("r0"), r.get("r1"), cond))
            elif t == DELAY:
                ops.append(("d", r.get("r0")))
        elif mn in ("ldrh", "adds", "subs", "add", "sub", "orr", "and", "bic", "lsls", "lsrs", "uxtb", "asrs"):
            if a and a[0] in ("r0", "r1"):
                r.pop(a[0], None)
    return ops


def stock_sequence():
    """Stock's init as (reg, val, delay) rows, plus the set of registers it writes only under a branch."""
    seq, cond = [], set()
    for name, lo, hi in FUNCS:
        ops = walk(disasm(lo, hi))
        # fold each delay onto the preceding write (that is how the table stores it)
        for kind, a, *rest in ops:
            if kind == "w":
                c = rest[1]
                if c is not None and (c[0] != RF_CHIP_FLAG or c[1] != "set"):
                    sys.exit("FAIL: stock init write reg 0x%02x sits under a condition this gate does not model "
                             "(%s) — model it before trusting the comparison" % (a, c))
                seq.append([a, rest[0], 0])
                if c is not None:
                    cond.add(a)
            elif seq:
                seq[-1][2] += (a or 0)
    return [tuple(x) for x in seq], cond


def shipped_conditional():
    """The rows our init writes ONLY on an AT1846N (g_rf_init_1846n_only), and whether rf_init_rows honours it."""
    src = open(RFINC).read()
    m = re.search(r"static const uint8_t g_rf_init_1846n_only\[\]\s*=\s*\{([^}]*)\}", src)
    regs = {int(v, 0) for v in re.findall(r"0x[0-9A-Fa-f]+", m.group(1))} if m else None
    body = re.search(r"static void rf_init_rows\(unsigned lo, unsigned hi\)\{(.*?)\n\}", src, re.S)
    honoured = bool(body and re.search(r"if\(rf_init_row_skipped\(\(uint8_t\)g_rf_init\[i\]\[0\]\)\)\s*continue;",
                                       re.sub(r"/\*.*?\*/", "", body.group(1), flags=re.S)))
    return regs, honoured


def shipped_table():
    src = open(RFINC).read()
    m = re.search(r"static const uint16_t g_rf_init\[\]\[3\]\s*=\s*\{(.*?)\n\};", src, re.S)
    if not m:
        sys.exit("FAIL: could not find `g_rf_init[][3]` in rf.inc.c — has its shape changed?")
    body = re.sub(r"/\*.*?\*/", "", m.group(1), flags=re.S)
    return [tuple(int(v, 0) for v in t)
            for t in re.findall(r"\{\s*(0x[0-9A-Fa-f]+)\s*,\s*(0x[0-9A-Fa-f]+)\s*,\s*(\d+)\s*\}", body)]


def main():
    (stock, scond), ours = stock_sequence(), shipped_table()
    bad = 0
    ocond, honoured = shipped_conditional()
    if ocond is None:
        print("FAIL: g_rf_init_1846n_only[] not found in rf.inc.c — stock writes %s only on an AT1846N" % ["0x%02x" % x for x in sorted(scond)])
        bad += 1
    elif ocond != scond:
        print("CONDITIONAL ROWS: stock writes %s only under its AT1846N branch; g_rf_init_1846n_only = %s"
              % (["0x%02x" % x for x in sorted(scond)], ["0x%02x" % x for x in sorted(ocond)]))
        bad += 1
    if not honoured:
        print("FAIL: rf_init_rows does not skip the g_rf_init_1846n_only rows (`if(rf_init_row_skipped(...)) continue;`)"
              " — the list would be decoration and every AT1846S gets the AT1846N writes")
        bad += 1
    if len(stock) != len(ours):
        print("LENGTH MISMATCH: stock writes %d registers, we ship %d" % (len(stock), len(ours)))
        bad += 1
    for i in range(max(len(stock), len(ours))):
        s = stock[i] if i < len(stock) else None
        o = ours[i] if i < len(ours) else None
        if s != o:
            bad += 1
            f = lambda t: "--" if t is None else "reg %02x = %04x  d%d" % t
            print("  [%2d] stock %-24s   ours %s" % (i, f(s), f(o)))
    if bad:
        print("\nFAIL: the shipped AT1846S init does NOT match the D878 image (%d differences)." % bad)
        print("      The radios are 878s. Fix rf.inc.c, or explain the deviation in the table comment.")
        return 1
    print("rf init table matches the D878 image: %d writes, %d with a settle delay, AT1846N-only %s (honoured)"
          % (len(stock), sum(1 for t in stock if t[2]), ["0x%02x" % x for x in sorted(scond)]))
    return 0




def selftest():
    """Fault injection via the shared gateproof harness — a drift back toward the 868 coefficients."""
    import gateproof
    return gateproof.prove(__file__, [
        # THE defect this gate exists for: an 868 value on an 878. 0x77 was the real one (0x2264
        # on the 868, 0x2284 on the D878), so the mutation is the historical bug, not an invention.
        ("a register VALUE edited away from the D878's", "rf.inc.c",
         "{0x0A,0x43A5,  0}", "{0x0A,0x43A6,  0}"),
        ("a register DROPPED from the init", "rf.inc.c",
         "{0x0A,0x43A5,  0},{0x04,0x0FD0,  0},", "{0x0A,0x43A5,  0},"),
        ("an EXTRA register the D878 never writes", "rf.inc.c",
         "{0x0A,0x43A5,  0},{0x04,0x0FD0,  0},",
         "{0x0A,0x43A5,  0},{0x67,0x1234,  0},{0x04,0x0FD0,  0},"),
        # The settle DELAY is pinned too, and that is right: stock_sequence() walks stock's own
        # `bl DELAY` calls and folds each onto the preceding write. This case was first written as a
        # positive control on the belief that the delays were OURS and unsourceable from the image —
        # they are not, the gate caught it, and the premise was the thing that was wrong. Kept as a
        # caught case because a silently-shortened settle is a real AT1846S defect.
        ("a settle delay shortened away from stock's", "rf.inc.c",
         "{0x30,0x0001,100}", "{0x30,0x0001, 90}"),
        # ★ #322 the AT1846N-only rows: the defect was writing 0x0F unconditionally. Dropping the skip, or naming the
        #   wrong register, must both fail — the list is only worth anything if the init consults it.
        ("the init no longer SKIPS the AT1846N-only rows", "rf.inc.c",
         "if(rf_init_row_skipped((uint8_t)g_rf_init[i][0])) continue;", "(void)0;"),
        ("the AT1846N-only list names the WRONG register", "rf.inc.c",
         "g_rf_init_1846n_only[] = { 0x0F };", "g_rf_init_1846n_only[] = { 0x0A };"),
        # ★ POSITIVE CONTROL: comments inside the table are stripped before parsing, so annotating a
        #   row must not fire — otherwise the gate freezes the documentation along with the values.
        ("...a comment-only edit inside the table", "rf.inc.c",
         "/* --- main init: the stock D878 sequence --- */",
         "/* --- main init: the stock D878 sequence (selftest) --- */", False),
    ])


if __name__ == "__main__":
    private_ref.need(IMAGE)
    sys.exit(selftest() if "--selftest" in sys.argv else main())

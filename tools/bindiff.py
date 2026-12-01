#!/usr/bin/env python3
"""bindiff — prove a source change is INERT by comparing the built binary before and after.

No hardware is needed to prove a cleanup safe. A cleanup of dead symbols is exactly the work that should be safe — but
"should be" is not evidence. This turns it into evidence.

THE PROOF: unreferenced statics are not emitted, so deleting them must leave monitor.bin BYTE
IDENTICAL. An identical binary cannot behave differently — that is a proof, not an argument, and it
needs no radio. Where bytes DO differ, that is a signal to stop and look, not a thing to wave through.

Note: IT ONLY PROVES WHAT IT PROVES. Identical bytes mean the change is inert. DIFFERENT bytes do not
mean the change is wrong — moving code in an amalgamation changes inlining, and a build stamp changes
every build. So: `--ignore-stamp` masks the BUILD_VER/BUILD_DATE strings, and any remaining difference
must be explained, not assumed benign.

    bindiff.py --save before          # build + snapshot
    ...edit...
    bindiff.py --compare before       # build + byte-compare, report verdict
"""
import hashlib
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)
import os
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
MON = fwsrc.MON
BIN = fwsrc.path("monitor.bin")
ELF = fwsrc.path("monitor.elf")
SNAP = fwsrc.path(".bindiff")


def build():
    # PIN THE STAMP INSTEAD OF MASKING IT. Masking BUILD_VER/BUILD_DATE with a regex over the BINARY (`[0-9a-f]{8}`)
    # matches eight hex characters ANYWHERE, including code bytes, rewrites ~71k bytes at random and makes every
    # comparison read DIFFERENT.
    # Note: a DIRTY tree stamps `abc12345*` (9 chars) where a clean one stamps `abc12345` (8). That ONE character shifts
    # the whole string pool: a raw `cmp` of a dirty build against a clean one reports 71,782 differing bytes — 26% of an
    # unchanged image — at the SAME total size (measured). Never compare builds without pinning; the verdict is
    # otherwise pure noise. Command-line variables beat makefile assignments, so this pins the stamp at source and the
    # comparison can then be exact bytes, no masking anywhere.
    r = subprocess.run(["make", "-s", "BUILD_VER=bindiff0", "BUILD_DATE=00000000.0000Z"],
                       cwd=MON, capture_output=True, text=True)
    if r.returncode != 0:
        print("BUILD FAILED — cannot compare.")
        sys.stdout.write(r.stdout[-2000:] + r.stderr[-2000:])
        sys.exit(2)


def blob(_unused=None):
    """Raw bytes. No masking — build() pins the stamp, so any difference is a REAL difference."""
    with open(BIN, "rb") as fh:
        return fh.read()



# ── EXPLAINING a difference ────────────────────────────────────────────────────────────────────
# A pure CODE-MOTION refactor (splitting a unit out of the amalgamation) cannot be byte-identical: inserting the new
# #include shifts main.c's line numbers, and __FILE__/__LINE__ are baked into the image by k_mutex_lock(&g_bus) and the
# device-write stamps. Decoding those bytes by eye is how a REAL difference gets waved through as "probably just line
# numbers".
#
# So classify instead: every differing byte must belong to a Thumb-2 immediate whose value moved by
# EXACTLY the line shift that file took. Anything else is UNEXPLAINED and stops the change.
#
# Note: WHAT THIS PROVES: that the only bytes that moved are line-number constants. It does NOT prove the
# refactor is correct — a moved function could still be wrong. It proves no CODE changed.

def _thumb_imm(b):
    """Decode a 32-bit Thumb-2 MOVW / MOV.W-immediate at b[0:4]. -> (value, mnemonic) or (None,'?')."""
    if len(b) < 4:
        return None, "?"
    h1 = int.from_bytes(b[0:2], "little")
    h2 = int.from_bytes(b[2:4], "little")
    if (h1 >> 11) == 0b11110 and ((h1 >> 4) & 0x3F) == 0b100100:            # MOVW (T3)
        i = (h1 >> 10) & 1
        return ((h1 & 0xF) << 12) | (i << 11) | (((h2 >> 12) & 7) << 8) | (h2 & 0xFF), "movw"
    if (h1 >> 11) == 0b11110 and ((h1 >> 5) & 0x1F) == 0b00010 and (h1 & 0xF) == 0xF:  # MOV.W imm (T2)
        i = (h1 >> 10) & 1
        imm12 = (i << 11) | (((h2 >> 12) & 7) << 8) | (h2 & 0xFF)
        if (imm12 >> 10) == 0:                       # the four byte-replication forms
            v, mode = imm12 & 0xFF, (imm12 >> 8) & 3
            return (v, v | v << 16, v << 8 | v << 24, v | v << 8 | v << 16 | v << 24)[mode], "mov.w"
        unrot, rot = 0x80 | (imm12 & 0x7F), (imm12 >> 7) & 0x1F
        return ((unrot >> rot) | (unrot << (32 - rot))) & 0xFFFFFFFF, "mov.w"
    return None, "?"


def _thumb_imm16(b):
    """MOVS <Rd>, #imm8 (T1, 16-bit) at b[0:2].

    _SCT_STAMP emits its line as `movs r2,#N` + `strh` into a uint16_t global, so a line number under 256 is a 16-BIT
    instruction that the 32-bit decoders cannot see (the site would report "old=None new=None").

    Note: KEPT SEPARATE, AND TRIED ONLY AFTER EVERY 32-BIT CANDIDATE FAILS. Folding it into _thumb_imm makes things
    WORSE (1 unexplained site becomes 4): the caller probes the halfword BEFORE the differing byte first, to catch a
    changed second halfword of a 32-bit encoding, and a 16-bit decode there succeeds on the WRONG instruction. Order is
    the whole correctness argument here.
    """
    if len(b) < 2:
        return None, "?"
    h = int.from_bytes(b[0:2], "little")
    if (h >> 11) == 0b00100:
        return h & 0xFF, "movs"
    return None, "?"


def _bin_base():
    """Flash VA of byte 0 of monitor.bin = lowest LMA of the LOADED sections. Derived, never hardcoded.

    Note: objdump -h lists DEBUG sections too, and they have a nonzero Size with LMA 0 — a plain min()
    over every row returns 0, every addr2line lookup then answers "??:0", and the tool reports a
    correct refactor as unexplained code change. The flags line (the line AFTER each header row) is
    what separates them: require both ALLOC and LOAD.
    """
    r = subprocess.run(["arm-none-eabi-objdump", "-h", ELF], capture_output=True, text=True)
    lines = r.stdout.splitlines()
    lmas = []
    for i, ln in enumerate(lines):
        f = ln.split()
        if len(f) >= 7 and f[0].isdigit() and int(f[2], 16) > 0:
            flags = lines[i + 1] if i + 1 < len(lines) else ""
            if "ALLOC" in flags and "LOAD" in flags:
                lmas.append(int(f[4], 16))
    return min(lmas) if lmas else None


def _addr2line(vas):
    """{va: 'file:line'} via addr2line, one batched call."""
    if not vas:
        return {}
    r = subprocess.run(["arm-none-eabi-addr2line", "-e", ELF] + ["0x%08x" % v for v in vas],
                       capture_output=True, text=True)
    out = {}
    for va, ln in zip(vas, r.stdout.strip().splitlines()):
        out[va] = ln.split(" (")[0].strip().split("/")[-1]   # basename:line — the path is noise
    return out


def _data_stamp(img, off, base):
    """A __LINE__ inside a STATIC INITIALIZER is a DATA WORD, not a MOVW immediate.

    `{ .tag="burst", .file=__FILE__, .line=__LINE__, ... }` in audio.inc.c puts the line number in .rodata, where
    addr2line has no line info and the instruction decoder sees nothing — so the site would read as "real code changed"
    when it is the same stamp class as all the others. Recognise the shape instead: a small integer whose struct carries
    a nearby pointer to a source-file string. Returns (file, value) or (None, None).
    """
    # Note: base is _bin_base()'s result and CAN legitimately be None (no ELF, or no ALLOC+LOAD section). Without it the
    # .file pointer below cannot be resolved to an offset, so there is no stamp to find — return empty rather than
    # reaching `- base` and dying (phase 2 calls this unconditionally, so a None base would take the whole run down on
    # any diff at all).
    if base is None:
        return None, None
    w = off - (off % 4)
    if w + 4 > len(img):
        return None, None
    val = int.from_bytes(img[w:w + 4], "little")
    if not (0 < val < 100000):                      # a line number, not an address or a flag word
        return None, None
    for back in (4, 8, 12):                         # .file is usually the field just before .line
        q = w - back
        if q < 0:
            continue
        o = int.from_bytes(img[q:q + 4], "little") - base
        if not (0 <= o < len(img)):
            continue
        e = img.find(b"\0", o, o + 64)
        if e <= o:
            continue
        try:
            name = img[o:e].decode("ascii")
        except UnicodeDecodeError:
            continue
        if name.endswith((".c", ".h")) and "/" not in name and " " not in name:
            return name, val
    return None, None


def explain(old, new):
    """Classify every differing byte. Returns (rows, unexplained_count).

    THE PROOF IS PER-SITE, NOT PER-DELTA. Decoding the immediate and checking every site moved by the SAME amount only
    works when ONE file shifted. Splitting a unit out shifts the SOURCE file (down) and main.c (up), so the deltas
    legitimately differ and a same-delta rule would refuse a correct refactor. Instead ask addr2line what source line
    each differing address IS, and require the immediate to EQUAL it: that is what makes a constant a __LINE__ constant,
    and it holds however many files moved (on an ADC split, all 7 sites decode to exactly the line addr2line
    reports)."""
    diffs = [i for i in range(min(len(old), len(new))) if old[i] != new[i]]
    groups = []
    for i in diffs:
        if groups and i == groups[-1][-1] + 1:
            groups[-1].append(i)
        else:
            groups.append([i])
    base_va = _bin_base()
    pre, want = [], []
    for g in groups:
        s = g[0]
        ov = nv = None
        # the instruction covering this byte is halfword-aligned and may start one halfword back
        for dec, span in ((_thumb_imm, 4), (_thumb_imm16, 2)):     # ALL 32-bit candidates before any 16-bit
            for b in (s - (s % 2) - 2, s - (s % 2)):
                if b < 0:
                    continue
                ov, _ = dec(old[b:b + span])
                nv, _ = dec(new[b:b + span])
                if ov is not None and nv is not None:
                    break
            if ov is not None and nv is not None:
                break
        pre.append((s, len(g), ov, nv))
        if nv is not None and base_va is not None:
            want.append(base_va + s)
    # Note: a REAL code change relocates the whole image: fault injection produced 13236 differing sites,
    # and passing that many addresses to one addr2line exec risks ARG_MAX and is pure waste — the
    # verdict is already decided. Look up a bounded head; anything beyond it counts as unexplained,
    # which is the correct answer for a diff that size.
    LOOKUP_CAP = 256
    loc = _addr2line(sorted(set(want))[:LOOKUP_CAP])

    # PHASE 1 — code sites, proven individually: the immediate must EQUAL the line addr2line reports.
    rows, pending = [], []
    shifts = {}                                    # file -> {delta seen at a PROVEN code site}
    for s, n, ov, nv in pre:
        where = loc.get(base_va + s, "") if base_va is not None else ""
        line = None
        if ":" in where:
            t = where.rsplit(":", 1)[1]
            if t.isdigit():
                line = int(t)
        if ov is not None and nv is not None and line is not None and line == nv:
            shifts.setdefault(where.rsplit(":", 1)[0], set()).add(nv - ov)
            rows.append([s, n, ov, nv, nv - ov, where, True])
        else:
            # Note: BOTH sides must decode before subtracting. Guarding only `ov` crashes with TypeError whenever the
            # NEW side has no decodable immediate — which happens as soon as the two images differ in SIZE, i.e. on a
            # real code change, exactly when this tool matters most (same-size, inert comparisons never hit it).
            delta = (nv - ov) if (ov is not None and nv is not None) else None
            rows.append([s, n, ov, nv, delta, where, False])
            pending.append(len(rows) - 1)

    # PHASE 2 — data sites. A .rodata stamp has no line info to check against, so it is accepted ONLY
    # if its file's shift was already PROVEN by a code site above and this delta matches it. An
    # unmatched one stays unexplained: guessing here would defeat the whole point of the tool.
    for i in pending:
        s, n = rows[i][0], rows[i][1]
        fo, vo = _data_stamp(old, s, base_va)
        fn, vn = _data_stamp(new, s, base_va)
        if fo and fn == fo and vo is not None and vn is not None:
            d = vn - vo
            if d in shifts.get(fo, set()):
                rows[i] = [s, n, vo, vn, d, "%s (static initializer)" % fo, True]
    bad = sum(1 for r in rows if not r[6])
    return [tuple(r) for r in rows], bad


def selftest():
    """Exercise explain()'s classification paths on synthetic blobs. NO build, NO hardware.

    explain() must survive a size-changing diff: `nv - ov` guarded on `ov` only takes the whole run down at any site
    where the OLD side decodes to an immediate and the NEW side does not. That path is only reachable when the two
    images differ structurally, i.e. on a REAL code change — every same-size (inert) comparison misses it, so the tool
    can work for months of "prove this cleanup is inert" and break the moment it judges an actual change.

    A crash cannot fake a PASS, but an operator tool that dies on its hardest input is not a check: this is the
    regression test that keeps it honest."""
    global _bin_base
    orig, fails = _bin_base, 0
    _bin_base = lambda: None                 # hermetic: no ELF, so no addr2line, no build needed
    DEC, NODEC, NODEC2 = bytes([0x64, 0x20]), bytes([0xc0, 0x46]), bytes([0x00, 0xbf])
    try:
        print("bindiff selftest — explain() must classify, never throw\n")
        for name, a, b in (("old decodes, new does NOT  (a crash)", DEC, NODEC),
                           ("new decodes, old does NOT  (was already safe)",     NODEC, DEC),
                           ("neither side decodes",                              NODEC, NODEC2),
                           ("both decode, different values",                     DEC, bytes([0x2a, 0x20]))):
            old, new = b"\x00" * 8 + a + b"\x00" * 8, b"\x00" * 8 + b + b"\x00" * 8
            try:
                rows, bad = explain(old, new)
            except Exception as e:
                print("  FAIL  %-42s -> %s: %s" % (name, type(e).__name__, e)); fails += 1; continue
            if not rows:
                print("  FAIL  %-42s -> no rows; the diff was not classified" % name); fails += 1; continue
            print("  ok    %-42s -> %d row(s), %d unexplained" % (name, len(rows), bad))
        # identical images must yield nothing at all
        try:
            rows, bad = explain(b"\x00" * 16, b"\x00" * 16)
            if rows or bad:
                print("  FAIL  identical images produced %d row(s)" % len(rows)); fails += 1
            else:
                print("  ok    %-42s -> 0 rows" % "identical images")
        except Exception as e:
            print("  FAIL  identical images -> %s: %s" % (type(e).__name__, e)); fails += 1
    finally:
        _bin_base = orig
    print("\n%s" % ("BINDIFF SELFTEST FAILED" if fails else
                     "bindiff selftest: explain() classifies every decode combination without throwing"))
    return 1 if fails else 0

def main():
    if "--selftest" in sys.argv:
        return selftest()
    if "--save" in sys.argv:
        build()
        data = blob()
        with open(SNAP, "wb") as fh:
            fh.write(data)
        print("saved: %d bytes, sha256 %s" % (len(data), hashlib.sha256(data).hexdigest()[:16]))
        return 0
    if "--compare" in sys.argv:
        if not os.path.exists(SNAP):
            print("no snapshot — run --save first"); return 2
        build()
        old = open(SNAP, "rb").read()
        new = blob()
        if old == new:
            print("✅ BYTE IDENTICAL (%d bytes, stamp pinned) — the change is INERT. It cannot have "
                  "altered behaviour, and that is proven without a radio." % len(new))
            return 0
        diffs = [i for i in range(min(len(old), len(new))) if old[i] != new[i]]
        print("⚠ DIFFERENT: %d byte(s) changed, size %d -> %d" % (len(diffs), len(old), len(new)))
        if diffs:
            print("  first difference at offset 0x%06x" % diffs[0])
        rows, bad = explain(old, new)
        CAP = 20
        print("  %-10s %-5s %-9s %-9s %-7s %s" % ("offset", "bytes", "old", "new", "delta", "addr2line says"))
        for off, n, ov, nv, dl, where, isl in rows[:CAP]:
            print("  0x%06x   %-5d %-9s %-9s %-7s %s%s"
                  % (off, n, ov if ov is not None else "?", nv if nv is not None else "?",
                     ("%+d" % dl) if dl is not None else "-",
                     where or "(no line info)",
                     "" if isl else "   ⛔ not a __LINE__ constant"))
        if len(rows) > CAP:
            print("  … %d more group(s) NOT SHOWN — the verdict below counts ALL of them, not just"
                  % (len(rows) - CAP))
            print("     the ones listed. (A real code change relocates the whole image, so an")
            print("     unexplained diff runs to thousands of sites, not a handful.)")
        if bad == 0:
            files = sorted({r[5].rsplit(":", 1)[0].split("/")[-1].replace(" (static initializer)", "")
                            for r in rows if r[5]})
            print()
            print("  ✅ EXPLAINED: all %d differing site(s) are __LINE__ constants — each immediate EQUALS"
                  % len(rows))
            print("     the source line addr2line reports for that address. Files that shifted: %s."
                  % ", ".join(files))
            print("     NO CODE CHANGED. (This does not prove the refactor is CORRECT, only that the")
            print("     only bytes that moved are line numbers. Verify placement separately.)")
            return 0
        print()
        print("  ⛔ %d of %d differing site(s) are NOT __LINE__ constants — real code changed."
              % (bad, len(rows)))
        print("     Do not wave through.")
        return 1
    print(__doc__)
    return 0


if __name__ == "__main__":
    sys.exit(main())

"""caldump — READ-ONLY dump of the per-unit NAND calibration blob from BOTH radios, and a DIFF.

Why: stock's SCT config block is a SHADOW in RAM loaded at runtime through its config API (a bulk load of every item,
dirty mask all-ones). Four of the fields dmr_rx_enter hardcodes as literals are sourced by stock from that shadow:
SQ_LEVEL 0x6c (12B), DEMOD_GAIN 0x1c, and fields 0x69 and 0x68. So the constants are one captured radio's values;
they must be understood and, if per-unit, read from THIS radio (R-S2). This recipe gets the raw material: each unit's
own cal blob.

Note: a dump that is almost all 0xFF can be a mechanically successful read of nothing (a clean transfer with a sha256,
99.7% erased). SPI-NAND cannot be read linearly; it needs 0x13 page-load -> poll OIP -> 0x03 read-cache, which is what
the monitor's `flash nread` does. A blank dump scoring "absent" is the same error class as scoring a VOID off a dead
receiver.

WHAT IT READS. The monitor's own cal loader (rf.inc.c/audio.inc.c) defines the layout:
  bank A base 0x02F60000, bank B base 0x02F80000; per-bank markers at +0x1FFFC ("valid") and
  +0x1FFF8 ("superseded"); blob length 0x76C (1900 B).
Known offsets already mapped: +0x00 DAC1/PA5 reference trim, +0x06 dev_idx/wide/narrow scale,
+0x0A UHF anchors, +0x2A VHF anchors.

⚠ TWO HARD LIMITS OF `flash nread`, both respected below:
  1. it clamps len to 512 (`if(n>512) n=512`), and
  2. it issues ONE page-load then reads sequentially, so a span that crosses a 2048-byte page
     boundary returns garbage past the boundary.
  0x76C fits inside page 0 of a bank, so the blob is read as 0x200+0x200+0x200+0x16C at
  col 0/512/1024/1536. Any future length > 0x800 MUST re-page.
⚠ NOTATION: `flash nread` parses BOTH args with parse_num, i.e. HEX. Addresses/lengths are formatted
  with %x here deliberately -- a "%d" would be read as hex and silently address the wrong page.

NO KEYING, NO WRITES — pure console reads. RX_REQUIRED=False.
Args: who=both|tx|rx (default both)   bank=both|a|b (default both)
      [addr=<hex> len=<hex>] — read ONE arbitrary NAND span instead of the cal blob (<=0x200, must not cross a 0x800
      page). E.g. stock's RF-chip identity at 0x02FA0120 (5 B; "1846N" selects stock's AT1846N paths), next to the
      "D878UV" signature at +0x10: `caldump addr=2fa0000 len=130` and `addr=2fc0000 len=130`.
Exit 1 when no blob could be read (or a span read failed).
"""
import os, sys, re
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import benchctl as B

RX_REQUIRED = False

BANKS = {"a": 0x02F60000, "b": 0x02F80000}
BLOB_LEN = 0x76C
PAGE = 0x800
# the SQ_LEVEL bytes our firmware currently ships, from stock's cold-entry capture
SHIPPED_SQ = bytes.fromhex("0000003c0f3c0a8c0f3c0a8c")


def _nread(ctx, sid, addr, n, raw=None):
    """One `flash nread`, decoded to bytes. Returns b'' on a read that cannot be trusted.

    Note: addresses are matched on their low 24 bits. An older build printed the address column with six nibbles,
    so every label above 0x00FFFFFF lost its top nibble (0x02F60000 appeared as "f60000"); the firmware now prints 8,
    and masking keeps this recipe correct against either. A span here is <=512 B and never straddles a 0x1000000
    boundary, so the mask is unambiguous."""
    out = B.mon(sid, "flash nread 0x%x 0x%x" % (addr, n), read_secs=14, idle_gap=5) or ""
    if raw is not None:
        raw.append("$ flash nread %x %x\n%s" % (addr, n, out))   # keep the RAW: a parse failure must be diagnosable
    # The firmware's own verdict on the page read (fl_nread_dump: uncorrectable ECC, or the page load timed out and
    # the bytes are the cache's stale contents): a complete, contiguous blob of bytes it disowns is not a read.
    if "NOT TRUSTWORTHY" in out:
        ctx.log("    ⛔ the firmware marked the read at 0x%06x NOT TRUSTWORTHY — REJECTED" % addr)
        return b""
    got = {}
    for ln in out.splitlines():
        # {6,8} and search-not-match, deliberately: the label is 8 digits on a current build but 6 on an older one (a
        # {6} pattern would silently eat the first 6 of an 8-digit label and mis-key every byte), and a line may carry
        # the command echo as a prefix. The colon is required, so the echoed "flash nread 2f60000 200" cannot
        # false-match.
        # Note: no trailing separator. The firmware emits a space after every byte, but the console reader STRIPS
        # trailing whitespace, so the last byte of each line has none. Requiring one after every byte silently drops
        # exactly one byte per line (512 -> 480, 8 -> 7); the .raw artifact shows "... 0f 0e$".
        m = re.search(r"([0-9a-fA-F]{6,8}):\s+([0-9a-fA-F]{2}(?:[ \t]+[0-9a-fA-F]{2})*)", ln)
        if not m:
            continue
        base = int(m.group(1), 16) & 0xFFFFFF
        for i, byte in enumerate(m.group(2).split()):
            got[(base + i) & 0xFFFFFF] = int(byte, 16)
    # Contiguity is CHECKED, never assumed: a dropped console line would otherwise silently
    # shift every later byte and produce a confident, wrong blob.
    buf = bytearray()
    for a in range((addr & 0xFFFFFF), (addr & 0xFFFFFF) + n):
        if a not in got:
            ctx.log("    ⛔ gap at 0x%06x — read REJECTED (%d/%d bytes seen)" % (a, len(got), n))
            return b""
        buf.append(got[a])
    return bytes(buf)


def _read_blob(ctx, sid, base, raw=None):
    """The 0x76C cal blob, in page-safe 512-byte pieces."""
    blob = bytearray()
    for off in (0x000, 0x200, 0x400, 0x600):
        n = min(0x200, BLOB_LEN - off)
        if (off % PAGE) + n > PAGE:            # guard 2 above, enforced not just documented
            ctx.log("    ⛔ span at +0x%03x would cross a page boundary — refusing" % off)
            return b""
        part = _nread(ctx, sid, base + off, n, raw)
        if len(part) != n:
            return b""
        blob += part
    return bytes(blob)


def _span(ctx, sids, addr, n):
    """addr=/len= mode: one page-safe NAND span per radio, hex-dumped, raw kept."""
    if n > 0x200 or (addr % PAGE) + n > PAGE:
        ctx.log("  ⛔ span 0x%x+0x%x exceeds 0x200 or crosses a 0x800 page — refusing" % (addr, n))
        return 1
    ok = True
    for role, sid in sids:
        raw = []
        b = _nread(ctx, sid, addr, n, raw)
        open(ctx.artifact("%s_%s_%08x.raw.txt" % (role, sid, addr)), "w").write("\n".join(raw))
        if not b:
            ctx.log("  %s %s: READ FAILED" % (role, sid)); ok = False; continue
        ctx.log("  %s %s @0x%08x (%d B, 0xFF=%d):" % (role, sid, addr, n, b.count(0xFF)))
        for o in range(0, n, 16):
            chunk = b[o:o + 16]
            ctx.log("    +%03x  %-47s  %s" % (o, chunk.hex(" "),
                    "".join(chr(c) if 32 <= c < 127 else "." for c in chunk)))
    return 0 if ok else 1


def run(ctx, args):
    who = str(args.get("who", "both")).lower()
    which = str(args.get("bank", "both")).lower()
    sids = []
    if who in ("both", "tx"):
        sids.append(("tx", B.TX_ID))
    if who in ("both", "rx"):
        sids.append(("rx", B.RX_ID))
    banks = [k for k in ("a", "b") if which in ("both", k)]
    if "addr" in args:
        return _span(ctx, sids, int(str(args["addr"]), 16), int(str(args.get("len", "10")), 16))

    ctx.log("caldump: READ-ONLY per-unit NAND cal blob (0x%x B/bank). No keying, no writes." % BLOB_LEN)
    blobs = {}
    for role, sid in sids:
        r = B.mon(sid, "rf cal", read_secs=12, idle_gap=5) or ""
        ctx.log("  %s %s: rf cal -> %s" % (role, sid, " ".join(r.split())[:100]))
        for bk in banks:
            base = BANKS[bk]
            raw = []
            mark = _nread(ctx, sid, base + 0x1FFF8, 8, raw)  # superseded(4) + valid(4), one 8-B read
            blob = _read_blob(ctx, sid, base, raw)
            # The RAW console text is kept for EVERY bank, pass or fail: a rejected read must be diagnosable (R-M4).
            open(ctx.artifact("%s_%s_bank%s.raw.txt" % (role, sid, bk.upper())), "w").write(
                "\n".join(raw))
            if not blob:
                ctx.log("  %s bank %s: READ FAILED — not recorded" % (role, bk.upper()))
                continue
            name = "%s_%s_bank%s.bin" % (role, sid, bk.upper())
            open(ctx.artifact(name), "wb").write(blob)
            ff = blob.count(0xFF)
            ctx.log("  %s bank %s @0x%08x: %d B  markers=%s  0xFF=%d (%.1f%%)"
                    % (role, bk.upper(), base, len(blob),
                       mark.hex(" ") if mark else "?", ff, 100.0 * ff / len(blob)))
            # a blank blob is a failed/empty read; say so rather than let it read as "no cal"
            if ff > len(blob) * 0.9:
                ctx.log("     ⛔ >90%% erased — this is NOT evidence of 'no cal', it is a failed/empty"
                        " region. Do not conclude absence from it.")
            else:
                blobs[(role, bk)] = blob
                hit = blob.find(SHIPPED_SQ)
                ctx.log("     shipped SQ_LEVEL 12B %s" %
                        ("FOUND at +0x%03x" % hit if hit >= 0 else "not present verbatim"))
                for lbl, pat in (("HI/LO_D 0f3c0a8c", "0f3c0a8c"), ("0f3c", "0f3c"), ("0a8c", "0a8c")):
                    p = bytes.fromhex(pat)
                    at = [hex(i) for i in range(len(blob) - len(p) + 1) if blob[i:i + len(p)] == p]
                    if at:
                        ctx.log("     %-16s at %s" % (lbl, " ".join(at[:8])))

    # ── the discriminator: bytes that DIFFER between two units are genuinely per-unit ──
    for bk in banks:
        a, b = blobs.get(("tx", bk)), blobs.get(("rx", bk))
        if not (a and b):
            continue
        diff = [i for i in range(min(len(a), len(b))) if a[i] != b[i]]
        ctx.log("")
        ctx.log("  bank %s: TX vs RX differ in %d/%d bytes" % (bk.upper(), len(diff), len(a)))
        ctx.log("  ⇒ a byte that DIFFERS between two units is per-unit by construction; one that")
        ctx.log("    matches is either global or coincidence. This is the evidence, not the RE.")
        dset = set(diff)                      # hoisted: was rebuilt on every iteration
        runs, start = [], None
        for i in range(len(a) + 1):
            if i < len(a) and i in dset:
                if start is None:
                    start = i
            elif start is not None:
                runs.append((start, i - 1)); start = None
        for s, e in runs[:40]:
            ctx.log("    +0x%03x..+0x%03x  tx=%s  rx=%s"
                    % (s, e, a[s:e + 1].hex(" ")[:44], b[s:e + 1].hex(" ")[:44]))
        if len(runs) > 40:
            ctx.log("    … %d more differing runs (see the .bin artifacts)" % (len(runs) - 40))

    ctx.record(rx_required=False, action="caldump", relayed=1, verified=bool(blobs),
               note="read-only per-unit NAND cal dump + inter-unit diff")
    return 0 if blobs else 1

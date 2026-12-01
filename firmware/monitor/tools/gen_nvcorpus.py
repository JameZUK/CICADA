#!/usr/bin/env python3
"""gen_nvcorpus.py — generate tests/testdata/nvcorpus.bin.zst, the synthetic foreign-NAND corpus nvstorehost's T5 runs on.

T5 proves that the NAND settings store (src/platform/nvstore.h) never takes blocks another firmware wrote for one of its
banks or objects, claims such a region and works in it, and never erases a factory-bad block. The corpus stands in for
the blocks the stock firmware leaves in a radio's NAND. It is synthetic: generated here from a fixed seed, so it holds no
radio's codeplug, identity or calibration, and it is reproducible byte for byte.

What it models, block by block (two images of the same layout family, 19 + 22 blocks, in this order):
  - a bad-block table: a table page at page 0, the block otherwise erased but for a few bytes at its last page;
  - codeplug bodies: blocks programmed on every page with structured records (channel-like rows, lookup tables);
  - codeplug halves whose last page carries a marker in one of four programmed states (set, cleared, half set, half
    cleared), next to blocks whose marker page is still erased, so neighbouring blocks form pairs in every combination;
  - recorder index / header blocks: a few data pages among erased ones;
  - blocks whose only programmed bytes are ten 0x55 at page 0;
  - a block with a run of all-zero pages that is NOT bad (only a block that reads 0x00 throughout is factory-bad);
  - the erased ring (all 0xFF) and one factory-bad block (all 0x00) per image.
nvstorehost slides a window of 4 blocks (the store's bank count) over the corpus, so the order fixes where the bad
blocks fall: 41 blocks give 38 windows and 8 bad-block placements, never more than one bad bank in a window.

The generator asserts that no page 0 is a valid bank header and no page carries the store's entry mark: T5 must test
foreign data, not data that is ours by accident.

Format (what nvstorehost.c corpus_load reads; the file is zstd-compressed):
  "NVCORPUS" | u32 count | count x ( 4-byte image id | u32 block number | 64 pages x 2048 bytes )   (little-endian)

Usage (from firmware/monitor):
  python3 tools/gen_nvcorpus.py            # write tests/testdata/nvcorpus.bin.zst (needs the zstd command)
  python3 tools/gen_nvcorpus.py --check    # the committed file decompresses to exactly what this script generates
"""
import os
import struct
import subprocess
import sys
import zlib

PAGE, PPB = 2048, 64
BANK_MAGIC, ENT_MARK = 0x3142564E, 0x564E          # nvstore.h NV_BANK_MAGIC / NV_ENT_MARK
OUT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "tests", "testdata", "nvcorpus.bin.zst")

# One string per block, one character per page:
#   F erased · 0 all zero · d data (structured records) · t data (lookup table) · b bad-block table · m marker (last page;
#   state from the block) · h header bytes (a few programmed bytes, rest erased) · 5 ten 0x55 then erased · B factory-bad
E = "F" * 63
IMG1 = [
    "b" + "F" * 62 + "h",              # bad-block table
    "d" * 64,                          # codeplug body
    "t" * 64,                          # lookup tables
    "dFFFd" + "F" * 58 + "m",          # recorder index / header
    E + "m", E + "m",                  # codeplug halves (marker states)
    "FdFFFd" + "F" * 57 + "m",
    "dh" + "F" * 61 + "m",
    "hh" + "F" * 61 + "m",
    "B",                               # factory-bad
    E + "m", "F" * 64, E + "m", "F" * 64,
    "5" + E,                           # ten 0x55
    "F" * 64, "F" * 64, "F" * 64, "F" * 64,   # the erased ring
]
IMG2 = [
    "b" + "F" * 62 + "h",
    "d" * 64,
    "t" * 64,
    "dFFFd" + "F" * 58 + "m", "dFFFd" + "F" * 58 + "m",
    E + "m",
    "FdFFFd" + "F" * 57 + "m",
    "h" + "F" * 62 + "m",
    "dFFFhFd" + "F" * 56 + "m",
    "h" + "F" * 62 + "m",
    "B",
    "hddddFFFd" + "0" * 7 + "h" + "F" * 46 + "m",   # zero pages inside a block that is not bad
    E + "m", "F" * 64, E + "m",
    "5" + E,
    "F" * 64, "F" * 64, "F" * 64, "F" * 64,
    "5" + E, "5" + E,
]


class Rng:
    """xorshift32: the same sequence on every host and Python version."""
    def __init__(self, seed):
        self.s = seed & 0xFFFFFFFF or 1

    def next(self):
        s = self.s
        s ^= (s << 13) & 0xFFFFFFFF; s ^= s >> 17; s ^= (s << 5) & 0xFFFFFFFF
        self.s = s
        return s


def bcd(v, n):
    out = 0
    for i in range(n * 2):
        out |= (v % 10) << (4 * i); v //= 10
    return out.to_bytes(n, "little")


def page_records(rng, base):
    """A codeplug-like page: 32 rows of 64 bytes — index, flags, a name, BCD frequencies, small settings, padding."""
    out = bytearray()
    for r in range(PAGE // 64):
        idx = base + r
        rx = 40000000 + (rng.next() % 1200) * 1250              # 400.0000-414.9875 MHz in 10 Hz units, 12.5 kHz steps
        tx = rx if rng.next() % 3 else rx + 500000
        name = ("CH %04d" % idx).encode().ljust(16, b"\x00")
        row = struct.pack("<HBB", idx & 0xFFFF, rng.next() & 0x0F, 0x01) + name + bcd(rx, 4) + bcd(tx, 4)
        row += bytes(rng.next() % 16 for _ in range(8)) + b"\x00" * 16
        out += row.ljust(64, b"\xff")
    return bytes(out)


def page_table(rng, k):
    """A lookup-table page: two alternating step values with a slow ramp, as a gain or curve table stores them."""
    a, b = 0x19 + (k % 3), 0x4A - (k % 5)
    out = bytearray()
    for i in range(PAGE // 2):
        out += bytes((a, b)) if (i // 32) % 4 else bytes(((i + k) & 0xFF, rng.next() % 4))
    return bytes(out)


def page_bbt(rng):
    """A bad-block-table page: 512 little-endian u32 entries (block number, status), unused entries erased."""
    out = bytearray()
    for i in range(PAGE // 4):
        out += struct.pack("<HH", i * 3 + rng.next() % 3, 0x0001) if i < 384 else b"\xff\xff\xff\xff"
    return bytes(out)


def page_few(rng, n):
    """A mostly-erased page: n programmed bytes at column 0 (a header or index entry), the rest 0xFF."""
    head = bytes((rng.next() % 0x60) for _ in range(n))
    return head + b"\xff" * (PAGE - n)


MARKERS = [b"\x55\xaa\x55\xaa", b"\x00\x00\x00\x00", b"\x55\xaa\xff\xff", b"\x00\x00\x55\xaa"]   # four marker states


def block(spec, rng, nb):
    if spec == "B":
        return b"\x00" * (PAGE * PPB)
    pages = []
    for p, c in enumerate(spec):
        if c == "F":
            pages.append(b"\xff" * PAGE)
        elif c == "0":
            pages.append(b"\x00" * PAGE)
        elif c == "d":
            pages.append(page_records(rng, nb * 64 + p * 32))
        elif c == "t":
            pages.append(page_table(rng, p))
        elif c == "b":
            pages.append(page_bbt(rng))
        elif c == "h":
            pages.append(page_few(rng, 8 + rng.next() % 24))
        elif c == "5":
            pages.append(b"\x55" * 10 + b"\xff" * (PAGE - 10))
        elif c == "m":
            pages.append(MARKERS[nb % 4] + b"\xff" * (PAGE - 4))
        else:
            raise SystemExit("gen_nvcorpus: unknown page class %r" % c)
    assert len(pages) == PPB, spec
    return b"".join(pages)


def is_ours(blk):
    """1 = page 0 parses as a bank header, or any page carries the entry mark (nvstore.h nv_hdr_ok / nv_ent_load)."""
    m, nm, g, ng, crc = struct.unpack_from("<5I", blk, 0)
    if m == BANK_MAGIC and nm == (~BANK_MAGIC & 0xFFFFFFFF) and g == (~ng & 0xFFFFFFFF) \
            and zlib.crc32(blk[:16]) == crc:
        return 1
    return any((struct.unpack_from("<I", blk, p * PAGE)[0] >> 16) == ENT_MARK for p in range(PPB))


def generate():
    rng = Rng(0x4E56C0DE)
    out = bytearray(b"NVCORPUS") + struct.pack("<I", len(IMG1) + len(IMG2))
    for tag, img in ((b"IMG1", IMG1), (b"IMG2", IMG2)):
        for nb, spec in enumerate(img):
            blk = block(spec, rng, nb)
            assert not is_ours(blk), "block %s/%d would be read as the store's own data" % (tag, nb)
            out += tag + struct.pack("<I", nb) + blk
    return bytes(out)


def main():
    raw = generate()
    if "--check" in sys.argv[1:]:
        have = subprocess.run(["zstd", "-dc", OUT], capture_output=True, check=True).stdout
        if have != raw:
            print("gen_nvcorpus: %s does not match the generator (run it to regenerate)" % OUT)
            return 1
        print("gen_nvcorpus: %s matches (%d blocks)" % (OUT, struct.unpack_from("<I", raw, 8)[0]))
        return 0
    zst = subprocess.run(["zstd", "-19", "-q", "-c"], input=raw, capture_output=True, check=True).stdout
    with open(OUT, "wb") as f:
        f.write(zst)
    print("gen_nvcorpus: wrote %s (%d blocks, %d B compressed)" % (OUT, struct.unpack_from("<I", raw, 8)[0], len(zst)))
    return 0


if __name__ == "__main__":
    sys.exit(main())

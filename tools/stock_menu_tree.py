#!/usr/bin/env python3
"""stock_menu_tree — list every menu page table in the stock D878 image (names + option lists).

WHY. The stock menu's STRUCTURE is not in the string pool (the pool is not an index). It is in
small const tables next to the code: a run of N string pointers into the pool 0x080e1000-0x080e4000, followed somewhere
by a descriptor word pair {ptr_to_run, 0x100 | N}. Every page (Settings > Radio Set > Voice Func ...) and every option
list (TX Timer's values, Key Func's functions, Band width's Narrow/Wide) is one such pair. This scans for them so a
menu built from them copies stock's tree, names and option values (R-R1, R-R3) instead of guessing.

What it does NOT tell you: which handler owns a table, or what stored value each option maps to. A list of option
NAMES is not proof of the encoding — read the descriptor's xref (D878 ELF VA = flash VA + 0x10000) for that.

Usage: stock_menu_tree.py [--image PATH] [--grep TEXT] [--selftest]
"""
import argparse
import os
import struct
import sys

import private_ref   # the stock image is not distributed

HERE = os.path.dirname(os.path.abspath(__file__))
DEFAULT_IMG = private_ref.D878_IMAGE
BASE = 0x08004000                          # app base: the raw image starts here
POOL = (0x080e1000, 0x080e4000)            # the menu string pool (flash VAs)
SCAN = (0x080a0000, 0x080ac000)            # where the page tables live (found from the Radio Set xrefs)


def tables(img, scan=SCAN, pool=POOL, base=BASE):
    """Yield (descriptor_va, run_va, [names]) for every {ptr, 0x1NN} pair whose run starts with a pool string."""
    def u32(va):
        return struct.unpack_from("<I", img, va - base)[0]

    def name(va):
        if not (pool[0] <= va < pool[1]):
            return None
        o = va - base
        e = img.find(b"\0", o)
        t = img[o:e]
        if 1 <= len(t) < 40 and all(32 <= c < 127 for c in t):
            return t.decode()
        return None

    for a in range(scan[0], scan[1] - 4, 4):
        run, n = u32(a), u32(a + 4)
        if not (scan[0] <= run < a and 0x100 < n <= 0x1ff):
            continue
        cnt = n & 0xff
        names = [name(u32(run + 4 * i)) for i in range(cnt)]
        if names and names[0]:
            yield a, run, ["None" if x is None else x for x in names]


def selftest():
    """A synthetic image: one real table, one whose run is not a pool string, one with a count over 0xff."""
    base, pool, scan = 0x1000, (0x1800, 0x1900), (0x1000, 0x1800)
    img = bytearray(0x900)
    def put(va, v): struct.pack_into("<I", img, va - base, v)
    img[0x1800 - base:0x1800 - base + 4] = b"Off\0"
    img[0x1804 - base:0x1804 - base + 3] = b"On\0"
    put(0x1100, 0x1800); put(0x1104, 0x1804)            # the run
    put(0x1200, 0x1100); put(0x1204, 0x102)             # good descriptor
    put(0x1300, 0x1100); put(0x1304, 0x202)             # bad: count field out of range
    put(0x1310, 0x1500); put(0x1314, 0x101)             # bad: run starts with a non-pool word
    got = list(tables(bytes(img), scan, pool, base))
    ok = got == [(0x1200, 0x1100, ["Off", "On"])]
    print("stock_menu_tree selftest:", "PASS" if ok else "FAIL %r" % got)
    return 0 if ok else 1


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--image", default=DEFAULT_IMG)
    ap.add_argument("--grep", help="only tables containing this name (case-insensitive)")
    ap.add_argument("--selftest", action="store_true")
    a = ap.parse_args()
    if a.selftest:
        return selftest()
    img = open(a.image, "rb").read()
    for d, run, names in tables(img):
        if a.grep and not any(a.grep.lower() in x.lower() for x in names):
            continue
        print("desc 0x%08x run 0x%08x n=%d: %s" % (d, run, len(names), " | ".join(names)))
    return 0


if __name__ == "__main__":
    sys.exit(main())

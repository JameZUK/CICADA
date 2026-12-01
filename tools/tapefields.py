#!/usr/bin/env python3
"""tapefields.py — turn an `sct tape dump` into the sequence of OUTBOUND field writes.

The tape is one line per byte: `idx dt_us dir byte`. The HPI frame is
    84 a9 61 <len_hi> <len_lo> <field> <payload...>
so re-framing the OUT stream gives the exact sequence of field writes at key-down — which is what a
decodable-vs-undecodable diff needs. MOD_GAIN is field 0x2c (u16, stock default 0x0DAC); the project
has already had a wrong MOD_GAIN "overdrive the deviation and block DMR decode", and VOID calls are
~12% lower deviation and undecodable, so it is the first thing to look for.

Prints the field sequence with values, and a compact multiset so two calls can be diffed directly.
"""
import sys, re, collections

SYNC = [0x84, 0xa9, 0x61]


def load(path):
    out = []
    for line in open(path, errors="replace").read().replace("\r", "\n").splitlines():
        m = re.match(r"\s*(\d+)\s+(\d+)\s+([OI])\s+([0-9a-fA-F]{2})\s*$", line)
        if m:
            out.append((int(m.group(1)), int(m.group(2)), m.group(3), int(m.group(4), 16)))
    return out


def frames(recs, direction="O"):
    b = [r[3] for r in recs if r[2] == direction]
    t = [r[1] for r in recs if r[2] == direction]
    i, fr = 0, []
    while i + 5 < len(b):
        if b[i] == SYNC[0] and b[i+1] == SYNC[1] and b[i+2] == SYNC[2]:
            ln = (b[i+3] << 8) | b[i+4]
            if 1 <= ln <= 64 and i + 5 + ln <= len(b):
                # b[i+5] is the packet TYPE (0x00/0x05/0x20); the FIELD id is the next byte.
                fr.append((b[i+6] if ln >= 2 else b[i+5], b[i+5], bytes(b[i+5:i+5+ln])))
                i += 5 + ln
                continue
        i += 1
    return fr


for path in sys.argv[1:]:
    recs = load(path)
    fr = frames(recs)
    nO = sum(1 for r in recs if r[2] == "O")
    print("=== %s: %d records (%d OUT), %d outbound frames ===" % (path, len(recs), nO, len(fr)))
    seq = []
    for fid, typ, pay in fr:
        val = pay[2:]                      # pay = [type, field, value...]
        v = val.hex() if len(val) <= 4 else val[:4].hex() + ".."
        seq.append("%02x:%02x=%s" % (typ, fid, v) if v else "%02x:%02x" % (typ, fid))
    print("  " + " ".join(seq[:60]))
    if len(seq) > 60:
        print("  ... (%d more)" % (len(seq) - 60))
    mg = [s for s in seq if ":2c=" in s]
    print("  MOD_GAIN(0x2c) writes: %s" % (" ".join(mg) if mg else "NONE in this window"))
    c = collections.Counter(s.split("=")[0].split(":")[1] for s in seq)
    print("  field multiset: %s" % " ".join("%s x%d" % (k, v) for k, v in sorted(c.items())))
    print()

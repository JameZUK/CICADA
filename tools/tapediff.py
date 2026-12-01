#!/usr/bin/env python3
"""tapediff.py — full-depth diff of a decodable vs an undecodable transmission.

VOID is TX-side (an independent SDR decodes 29 syncs/23 VC on a healthy call and 3/0 and 1/0 on VOID
ones) and the key-down SETUP is byte-identical including MOD_GAIN, so whatever differs is in the
VOICE PHASE. This compares the two 3000-record tapes on the things that could plausibly differ:

  * field multiset      — is any field present/absent, or sent a different number of times?
  * CHAN_D cadence      — the 60 ms voice write interval, and its spread
  * payload length      — are the voice records the same size?
  * gaps                — any stall long enough to break the receiver's slot tracking?

The tape's own overhead was MEASURED at 9 us / 0.015% (WR 58370 off vs 58370/58361 on), so timing
read from it is trustworthy.
"""
import sys, re, collections

SYNC = [0x84, 0xa9, 0x61]


def load(p):
    out = []
    for line in open(p, errors="replace").read().replace("\r", "\n").splitlines():
        m = re.match(r"\s*(\d+)\s+(\d+)\s+([OI])\s+([0-9a-fA-F]{2})\s*$", line)
        if m:
            out.append((int(m.group(1)), int(m.group(2)), m.group(3), int(m.group(4), 16)))
    return out


def parse(path):
    recs = load(path)
    out = [r for r in recs if r[2] == "O"]
    t, abs_t = 0, []
    for r in out:
        t += r[1]
        abs_t.append(t)
    b = [r[3] for r in out]
    fr, i = [], 0
    while i + 6 < len(b):
        if b[i] == SYNC[0] and b[i+1] == SYNC[1] and b[i+2] == SYNC[2]:
            ln = (b[i+3] << 8) | b[i+4]
            if 1 <= ln <= 64 and i + 5 + ln <= len(b):
                fr.append((abs_t[i], b[i+5], b[i+6] if ln >= 2 else -1, ln))
                i += 5 + ln
                continue
        i += 1
    return recs, fr


for tag, path in (("HEALTHY", sys.argv[1]), ("VOID", sys.argv[2])):
    recs, fr = parse(path)
    span = sum(r[1] for r in recs if r[2] == "O") / 1e6
    cd = [f for f in fr if f[2] == 0x01]
    gaps = [(cd[k+1][0] - cd[k][0]) / 1000.0 for k in range(len(cd) - 1)]
    big = sorted(g for g in gaps if g > 20)
    lens = collections.Counter(f[3] for f in cd)
    fields = collections.Counter(f[2] for f in fr)
    print("=== %-7s %s ===" % (tag, path))
    print("  records=%d  OUT span=%.3f s  frames=%d  CHAN_D=%d" % (len(recs), span, len(fr), len(cd)))
    if big:
        print("  CHAN_D cadence (gaps >20 ms): n=%d  min=%.1f  p50=%.1f  p90=%.1f  max=%.1f ms"
              % (len(big), big[0], big[len(big)//2], big[int(len(big)*0.9)], big[-1]))
    else:
        print("  CHAN_D cadence: no gaps >20 ms in this window")
    print("  CHAN_D payload lengths: %s" % dict(lens.most_common(4)))
    print("  fields: %s" % " ".join("%02x x%d" % (k, v) for k, v in sorted(fields.items())))
    print()

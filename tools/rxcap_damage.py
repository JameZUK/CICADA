#!/usr/bin/env python3
"""rxcap_damage — WHICH bits does a receiver restart damage? Byte/bit error map of `dmr2 rxcap dump` captures.

Burst FH: an RX retune (the 0x30 rx_on restart that latches a frequency) costs ~7 % of
sub-frames, independent of step size, phase and level. This locates the damage. The TX sends the sequenced
known pattern (`hw txpat 4`): byte 8 low nibble = per-sub-frame seq, every other byte = a fixed value per
(seq % 3) slot. The REFERENCE is learnt from a no-hop CONTROL capture (majority value per slot per byte), so no
firmware table is copied (one source of truth = the air). Each sub-frame of the TEST capture is then scored:
bit errors per byte position, per sub-frame index within its delivery (same `t=` tick), split by the `hx=`
tag (bit1 = an RX retune ran before this burst arrived; bit0 = it arrived on the other channel).

Usage: rxcap_damage.py CONTROL_DUMP TEST_DUMP [TEST_DUMP ...]
       rxcap_damage.py --selftest      (synthetic capture with injected damage — must be found exactly)
"""
import re, sys
from collections import Counter, defaultdict

REC = re.compile(r"RXCAP\s+(\d+):\s+([0-9a-fA-F]{18})(?:.*?\bt=([0-9a-fA-F]+))?(?:.*?\bhx=([0-9a-fA-F]+))?")


def parse(text):
    out = []
    for ln in text.splitlines():
        m = REC.search(ln)
        if not m:
            continue
        b = bytes.fromhex(m.group(2))
        out.append({"b": b, "t": int(m.group(3), 16) if m.group(3) else -1,
                    "hx": int(m.group(4), 16) if m.group(4) else 0})
    # position within its delivery: consecutive records sharing a tick
    pos, prev_t = 0, None
    for r in out:
        pos = pos + 1 if r["t"] == prev_t else 0
        r["pos"] = pos
        prev_t = r["t"]
    return out


STABLE = 0.98   # a bit is scored only if the control agrees on it in >= this fraction of its frames


def reference(ctrl):
    """slot -> (9 reference bytes, 9 stable-bit masks), learnt BIT BY BIT from the control.
    Not every delivered bit is the TX's: the RX AMBE re-encode rewrites some (bytes 5-7 vary in a clean
    control), so a bit is scored only where the control itself agrees >= STABLE. Byte 8's low nibble is
    the seq and is never scored."""
    ones = defaultdict(lambda: [[0] * 8 for _ in range(9)])
    n = Counter()
    for r in ctrl:
        slot = (r["b"][8] & 0x0F) % 3
        n[slot] += 1
        for i in range(9):
            for k in range(8):
                ones[slot][i][k] += (r["b"][i] >> k) & 1
    ref = {}
    for slot, o in ones.items():
        val, mask = [], []
        for i in range(9):
            v = m = 0
            for k in range(8):
                if i == 8 and k < 4:
                    continue
                f = o[i][k] / float(n[slot])
                if f >= STABLE or f <= 1 - STABLE:
                    m |= 1 << k
                    v |= (1 << k) if f >= 0.5 else 0
            val.append(v)
            mask.append(m)
        ref[slot] = (val, mask)
    return ref


def score(test, ref):
    by = defaultdict(lambda: {"frames": 0, "bad": 0, "bits": 0, "bytebits": [0] * 9})
    for r in test:
        slot = (r["b"][8] & 0x0F) % 3
        if slot not in ref:
            continue
        val, mask = ref[slot]
        bb = [bin((r["b"][i] ^ val[i]) & mask[i]).count("1") for i in range(9)]
        n = sum(bb)
        for key in (("hop" if r["hx"] & 2 else "nohop", "pos%d" % r["pos"]), ("hop" if r["hx"] & 2 else "nohop", "all")):
            d = by[key]
            d["frames"] += 1
            d["bad"] += 1 if n else 0
            d["bits"] += n
            for i in range(9):
                d["bytebits"][i] += bb[i]
    return by


def report(name, by):
    print("== %s" % name)
    for key in sorted(by):
        d = by[key]
        print("  %-6s %-4s frames=%4d damaged=%4d (%4.1f%%) biterr=%5d  per-byte=%s"
              % (key[0], key[1], d["frames"], d["bad"], 100.0 * d["bad"] / max(1, d["frames"]), d["bits"],
                 " ".join("%d" % x for x in d["bytebits"])))


def selftest():
    import random
    rnd = random.Random(7)
    pat = {s: [rnd.randrange(256) for _ in range(9)] for s in range(3)}
    def frame(seq, dmg=None):
        s = (seq & 0x0F) % 3            # = the firmware: slot = (seq mod 16) % 3
        b = [pat[s][i] for i in range(8)] + [(pat[s][8] & 0xF0) | (seq & 0x0F)]
        b[6] = rnd.randrange(256)              # the hard case: a byte the RX re-encode rewrites (churns in the control too)
        if dmg is not None:
            b[dmg] ^= 0x81                     # 2 bits wrong in byte `dmg`
        return bytes(b).hex()
    ctrl, test, t, seq = [], [], 100, 0
    for d in range(60):                        # 60 deliveries x 3 sub-frames, no damage
        for p in range(3):
            ctrl.append("RXCAP %d: %s ev=0c t=%04x rs=40" % (len(ctrl), frame(seq), t)); seq += 1
        t += 60
    for d in range(60):                        # every 2nd delivery hopped; its FIRST sub-frame damaged in byte 2
        hop = d % 2
        for p in range(3):
            dmg = 2 if (hop and p == 0) else None
            test.append("RXCAP %d: %s ev=0c t=%04x rs=40 hx=%02x" % (len(test), frame(seq, dmg), t, 2 if hop else 0)); seq += 1
        t += 60
    ref = reference(parse("\n".join(ctrl)))
    by = score(parse("\n".join(test)), ref)
    h0, h1, n0 = by[("hop", "pos0")], by[("hop", "pos1")], by[("nohop", "all")]
    ok = (h0["bad"] == 30 and h0["bytebits"][2] == 60 and sum(h0["bytebits"]) == 60
          and h1["bad"] == 0 and n0["bad"] == 0 and all(ref[k][1][6] == 0 for k in ref))
    # the bad input: an EMPTY dump must not report clean frames
    ok2 = len(parse("garbage\nno records here")) == 0
    print("selftest: hop/pos0 bad=%d byte2bits=%d | hop/pos1 bad=%d | nohop bad=%d | empty-parse=%s -> %s"
          % (h0["bad"], h0["bytebits"][2], h1["bad"], n0["bad"], ok2, "PASS" if ok and ok2 else "FAIL"))
    return 0 if ok and ok2 else 1


def main(argv):
    if len(argv) >= 2 and argv[1] == "--selftest":
        return selftest()
    if len(argv) < 3:
        print(__doc__)
        return 2
    ctrl = parse(open(argv[1], errors="replace").read())
    if not ctrl:
        print("FAIL: no RXCAP records in the control %s" % argv[1])
        return 1
    ref = reference(ctrl)
    print("scored bits per slot (of 68): %s" % " ".join("s%d=%d" % (k, sum(bin(m).count("1") for m in ref[k][1])) for k in sorted(ref)))
    report("CONTROL (self-scored) %s" % argv[1], score(ctrl, ref))
    for f in argv[2:]:
        test = parse(open(f, errors="replace").read())
        if not test:
            print("FAIL: no RXCAP records in %s" % f)
            return 1
        report(f, score(test, ref))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))

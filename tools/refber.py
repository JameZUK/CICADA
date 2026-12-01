#!/usr/bin/env python3
"""refber.py — payload-independent voice BER: receiver sub-frames scored against an independent decode of the SAME over.

WHY. vbert scores a receiver against a KNOWN pattern, so it needs this firmware on the sender (`hw txpat 6`). A stock
sender transmits real voice, whose bits nobody knows in advance. The HackRF -> gr_demod -> dsd-fme chain is the bench's
independent decode path, and `dsd-fme -Z` prints every AMBE frame's 49 info bits (7 bytes, `AMBE <14 hex> err = [c0]
[c1]`) — in the SAME byte layout as the SCT's 9-byte sub-frame (verified on a txpat-6 recording: dsd frames 3,4,5 =
vb_pat(0,1,2) at 2/49 bits, the two structural positions). So the HackRF's decode of an over is its reference, whatever
the payload, and the receiver's `dmr2 rxcap dump` (RXCAP lines, 9-byte sub-frames) is scored against it. dsd-fme's own
err counts are the Golay corrections AT THE HACKRF — the reference's own channel quality.

ALIGNMENT. The rxcap window is a contiguous run of the receiver's deliveries (it may drop frames); the reference holds
the whole over. The first frame matching a reference frame strictly (<= WIDE_D of 49) locks, then each next frame takes
the best of the next SKIP reference positions (a dropped delivery skips one), re-acquiring strictly up to WIDE ahead. A frame whose best
distance is over LOST_D is counted unaligned, not as bit errors (a foreign frame is not a BER sample).
Note: A repeated reference frame (AMBE silence) makes the placement ambiguous but not the score: identical candidates
give identical distances.

  refber.py --selftest
  refber.py <dsd_Z.txt> <rxcap.txt>          -> one summary line + per-position errors
"""
import re
import sys

DSD = re.compile(r"AMBE ([0-9A-Fa-f]{14}) err = \[(\d+)\] \[(\d+)\]")
RXC = re.compile(r"^RXCAP \d+: ([0-9a-fA-F]{18})")
SKIP, LOST_D = 4, 15
CONFIRM = True               # a lock must be confirmed by the next frame (see _lock)
WIDE, WIDE_D = 400, 8        # re-acquire after a gap (dsd-fme drops a whole superframe = 18 frames; a receiver can lose
                             # seconds): search this far ahead, but accept only <= WIDE_D of 49 — a random 49-bit frame
                             # lands that close with p ~ 2e-6, so 400 candidates still give a false re-lock < 1e-3
NOT_CARRIED = {(5, 2), (5, 1), (5, 0), (6, 7)}    # vbert's structural positions (byte, bit): ~50 % wrong, every arm


def parse_dsd(txt):
    """-> [(7 bytes, c0 errs, c1 errs)] in air order."""
    return [(bytes.fromhex(m.group(1)), int(m.group(2)), int(m.group(3))) for m in DSD.finditer(txt)]


def parse_rxcap(txt):
    """-> [first 7 bytes of each captured 9-byte sub-frame] in delivery order."""
    out = []
    for ln in txt.splitlines():
        m = RXC.match(ln.strip())
        if m:
            out.append(bytes.fromhex(m.group(1))[:7])
    return out


def _bits(b):
    return [(b[i // 8] >> (7 - i % 8)) & 1 for i in range(49)]   # byte 6: bit 7 only


def _dist(a, b):
    return sum(x != y for x, y in zip(_bits(a), _bits(b)))


def _lock(rx, ref, i):
    """Unlocked: the first reference position c where rx[i] matches STRICTLY (<= WIDE_D) AND rx[i+1] lands within LOST_D
    at one of the next SKIP positions. CONFIRMED LOCK: a strict match searched over a ~1000-frame reference for each of
    ~1000 foreign frames WILL find a chance near-match (p ~2e-6 each); locking on it puts the cursor past the real
    window, which the forward-only re-acquire can never reach (measured: 122 of 1017 aligned instead of 987). A chance
    match is not followed by a second in-sequence match. -> c or None."""
    f = rx[i]
    for c in range(len(ref)):
        if _dist(f, ref[c]) > WIDE_D:
            continue
        if not CONFIRM:
            return c
        if i + 1 < len(rx) and any(_dist(rx[i + 1], ref[c2]) <= LOST_D for c2 in range(c + 1, min(len(ref), c + 1 + SKIP))):
            return c
    return None


def align(rx, ref):
    """-> [(rx index, ref index or None, distance)]. Unlocked: a CONFIRMED strict lock anywhere in the reference (the rx
    window may start before or after the reference's first frame). Locked: the best of the next SKIP reference frames
    within LOST_D, else a strict re-acquire up to WIDE ahead, else the frame is unaligned."""
    out, j = [], None
    for i, f in enumerate(rx):
        if j is None:
            k = _lock(rx, ref, i)
            if k is None:
                out.append((i, None, None)); continue
            out.append((i, k, _dist(f, ref[k]))); j = k; continue
        cand = range(j + 1, min(len(ref), j + 1 + SKIP))
        k = min(cand, key=lambda c: _dist(f, ref[c])) if cand else None
        if k is not None and _dist(f, ref[k]) <= LOST_D:
            out.append((i, k, _dist(f, ref[k]))); j = k; continue
        wide = range(j + 1, min(len(ref), j + 1 + WIDE))
        k = min(wide, key=lambda c: _dist(f, ref[c])) if wide else None
        d = _dist(f, ref[k]) if k is not None else None
        if k is None or d > WIDE_D:
            out.append((i, None, d)); continue
        out.append((i, k, d)); j = k
    return out


def score(rx, ref):
    """-> dict: aligned, unaligned, carried bit errors/bits, all-49 errors/bits, per-position errors, ref Golay errs."""
    al = align(rx, ref)
    pos = [0] * 49
    for i, k, _d in al:
        if k is None:
            continue
        a, b = _bits(rx[i]), _bits(ref[k][0] if isinstance(ref[k], tuple) else ref[k])
        for p in range(49):
            pos[p] += a[p] != b[p]
    n = sum(1 for _i, k, _d in al if k is not None)
    carried = [p for p in range(49) if (p // 8, 7 - p % 8) not in NOT_CARRIED]
    return {"aligned": n, "unaligned": len(al) - n, "cerr": sum(pos[p] for p in carried), "cbits": n * len(carried),
            "err": sum(pos), "bits": n * 49, "pos": pos}


def vb_pat(p):
    """vbert's sub-frame pattern for position p (firmware vbert.inc.c vb_mix/vb_pat, byte for byte): the 49 info bits."""
    m = (1 << 64) - 1
    z = (p + 0x9E3779B97F4A7C15) & m
    z = ((z ^ (z >> 30)) * 0xBF58476D1CE4E5B9) & m
    z = ((z ^ (z >> 27)) * 0x94D049BB133111EB) & m
    z ^= z >> 31
    return bytes([(z >> (8 * i)) & 0xFF for i in range(6)] + [(z >> 48) & 0x80])


def ref_frames(dsd):
    return [b for b, _e1, _e2 in dsd]


def golay(dsd):
    """-> (frames, frames with any Golay correction, total corrected bits) at the HackRF."""
    return len(dsd), sum(1 for _b, e1, e2 in dsd if e1 or e2), sum(e1 + e2 for _b, e1, e2 in dsd)


def _selftest():
    import random
    rnd = random.Random(308)
    ref = [bytes(rnd.getrandbits(8) for _ in range(6)) + bytes([rnd.getrandbits(1) << 7]) for _ in range(600)]
    carried = [p for p in range(49) if (p // 8, 7 - p % 8) not in NOT_CARRIED]

    def flip(b, ps):
        x = bytearray(b)
        for p in ps:
            x[p // 8] ^= 0x80 >> (p % 8)
        return bytes(x)

    # the receiver's window: ref[200:456] minus 6 dropped deliveries, with known errors on carried positions
    drops = {210, 260, 261, 300, 333, 401}
    rx, want = [], 0
    for k in range(200, 456):
        if k in drops:
            continue
        e = [carried[(k * 7) % len(carried)]] if k % 5 == 0 else []
        if k % 50 == 0:
            e += [carried[(k * 3 + 1) % len(carried)]]
        e = sorted(set(e)); want += len(e)
        rx.append(flip(ref[k], e))
    rx.insert(120, bytes(7))                                    # one foreign frame -> unaligned, not 49 bit errors
    s = score(rx, ref)
    fails = []
    if s["cerr"] != want or s["aligned"] != len(rx) - 1 or s["unaligned"] != 1:
        fails.append("exact count: got cerr=%d aligned=%d unaligned=%d, want %d/%d/1" % (s["cerr"], s["aligned"], s["unaligned"], want, len(rx) - 1))
    # a GAP in the reference (dsd-fme lost a superframe) and a gap in the receiver (lost 2 s): both must re-acquire
    gref = ref[:300] + ref[318:]
    gs = score(ref[250:290] + ref[290:330] + ref[430:470], gref)
    if gs["aligned"] != 40 + 22 + 40 or gs["unaligned"] != 18 or gs["err"] != 0:
        fails.append("gap re-acquire: aligned %d unaligned %d err %d, want 102/18/0" % (gs["aligned"], gs["unaligned"], gs["err"]))
    # a chance near-match inside a FOREIGN run must not lock: 300 foreign frames, one of them = ref[550] with 5 bits
    # flipped, then the real window ref[100:300] (behind the coincidence, which a forward-only cursor could never reach)
    foreign = [bytes(rnd.getrandbits(8) for _ in range(6)) + bytes([rnd.getrandbits(1) << 7]) for _ in range(300)]
    foreign[150] = flip(ref[550], [0, 9, 17, 26, 33])
    ps = score(foreign + ref[100:300], ref)
    if ps["aligned"] != 200 or ps["err"] != 0:
        fails.append("chance near-match: aligned %d err %d, want 200/0 (a single-frame lock was taken)" % (ps["aligned"], ps["err"]))
    if score(ref[10:200], ref)["err"] != 0:
        fails.append("identity window must score 0")
    # dsd/rxcap parsers on real-format lines
    d = parse_dsd(" AMBE AFCD1D7B39AC80 err = [0] [1] \nAMBE C15C0289EC2C80 err = [2] [0]")
    if [x[1:] for x in d] != [(0, 1), (2, 0)] or golay(d) != (2, 2, 3):
        fails.append("parse_dsd/golay")
    if _dist(vb_pat(0), bytes.fromhex("afcd1d7b39ac80")) > 2:     # only the 2 structural positions may differ
        fails.append("vb_pat(0) != the firmware's (dsd-fme read afcd1d7b39ac80 off a bench radio's txpat-6 over)")
    if parse_rxcap("RXCAP 0: afcd1d7b39ac801234 ev=05 t=0001 rs=4d\nRXCAP end") != [bytes.fromhex("afcd1d7b39ac80")]:
        fails.append("parse_rxcap")

    # MUTANTS — each must make the exact-count case FAIL (R-C3)
    global align, SKIP, LOST_D
    good_align, good_skip, good_lost = align, SKIP, LOST_D
    muts = {}
    try:
        good_wd = WIDE_D
        globals()["WIDE_D"] = 49                                # re-acquire accepts anything: the foreign frame aligns
        muts["loose re-acquire"] = score(rx, ref)["unaligned"] != 1
        globals()["WIDE_D"] = good_wd
        LOST_D = 49                                             # a foreign frame scored as bit errors
        muts["foreign frame scored"] = score(rx, ref)["unaligned"] != 1
        LOST_D = good_lost
        align = lambda r, f: [(i, i, 0) for i in range(len(r))]   # positional pairing, no search
        muts["no alignment search"] = score(rx, ref)["cerr"] != want
        align = good_align
        good_wide = WIDE
        globals()["WIDE"] = 0                                     # no re-acquire after a gap
        g2 = score(ref[250:290] + ref[290:330] + ref[430:470], gref)
        muts["no gap re-acquire"] = g2["aligned"] != 102
        globals()["WIDE"] = good_wide
        globals()["CONFIRM"] = False                              # single-frame lock: the coincidence wins
        muts["unconfirmed lock"] = score(foreign + ref[100:300], ref)["aligned"] != 200
        globals()["CONFIRM"] = True
    finally:
        align, SKIP, LOST_D = good_align, good_skip, good_lost
    for name, caught in muts.items():
        if not caught:
            fails.append("mutant NOT caught: " + name)
    for f in fails:
        print("FAIL", f)
    print("refber selftest: %s (exact %d carried errors over %d frames, %d mutants caught)"
          % ("FAIL" if fails else "PASS", want, s["aligned"], sum(muts.values())))
    return 1 if fails else 0


def main(argv):
    if len(argv) > 1 and argv[1] == "--selftest":
        return _selftest()
    if len(argv) != 3:
        print(__doc__); return 2
    dsd = parse_dsd(open(argv[1], errors="replace").read())
    rx = parse_rxcap(open(argv[2], errors="replace").read())
    s = score(rx, ref_frames(dsd))
    g = golay(dsd)
    print("ref %d frames (HackRF Golay: %d frames corrected, %d bits) · rx %d frames: aligned %d unaligned %d · "
          "carried BER %s (%d/%d) · all-49 %s"
          % (g[0], g[1], g[2], len(rx), s["aligned"], s["unaligned"],
             "%.2e" % (s["cerr"] / s["cbits"]) if s["cbits"] else "?", s["cerr"], s["cbits"],
             "%.2e" % (s["err"] / s["bits"]) if s["bits"] else "?"))
    print("per position (byte.bit:errors): " + " ".join("b%d.%d:%d" % (p // 8, 7 - p % 8, e) for p, e in enumerate(s["pos"]) if e))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))

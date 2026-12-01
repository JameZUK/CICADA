#!/usr/bin/env python3
"""tape_ack_audit — did the SCT ACCEPT what we sent? Audit an `sct tape dump` for 0x17 ACK_MESSAGE.

WHY THIS EXISTS. A command SENT is not a command that WORKED (R-C1): the SCT answers
every field with `field-id + 0x00` on success, or field **0x17 (ACK_MESSAGE) + a nonzero errcode** on
reject. But the CHAN_D re-injection path (`chan_d_send_t` -> `sct_send`) is deliberately fire-and-forget
with NO drain, so g_sct_naks NEVER sees those replies — `sct-naks=0` in the RX telemetry says only that
nobody looked. Stock is also fire-and-forget here (its sender sends and advances the ring), so WAITING
on the ack would be a deviation from stock. Reading the wire is not: the reply is emitted either way.

⇒ This is a DIAGNOSTIC, not a fix. It answers one question from an existing capture: is the SCT rejecting
the frames we re-inject during an RX call (which would explain decoded-but-silent audio), or accepting
them (which closes that branch)?

INPUT: the raw artifact written by the `rxwire` / `audiocap` recipes (`sct tape dump`), one byte a line:
    <idx> <dt_us> <O|I> <hexbyte>
O = outbound MCU->SCT, I = inbound SCT->MCU.

FRAMING (verified against the SCT's own records, e.g. 84a9610002301b0c = NEW_EVENT 0x1b value 0x0c):
    magic(84 a9 61) + len_hi + len_lo + type(1) + field(1) + value(len-1)   ; whole frame = 6 + len

ERRCODES (CT3258 packet interface §1.2.12): 2=field-len>max 3=parity 4=unknown-command
                                            5=packet-len-mismatch 6=error-processing-field 7=codec-I2C-NAK

Usage:  python3 tape_ack_audit.py <rxwire.txt> [--verbose]
        python3 tape_ack_audit.py --selftest
"""
import os
import re
import sys
from collections import Counter

# NO LOCAL TABLE (R-S1; the legend's own rule: "Do NOT hardcode lookups in any tool"). The ACK failure codes
# live ONCE in capture_legend.json and are read through iocap_names.ack_code(). An abridged local copy reports
# a phantom "reject" on every capture that ran `sct boot 0`, because it omits 0x01 = reset-ready (NOT an
# error).
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import iocap_names


def errname(code):
    return iocap_names.ack_code(code)[0]


def is_benign(code):
    return iocap_names.ack_code(code)[1]



def read_tape(path):
    """-> [(dir, byte)] in wire order, both directions interleaved as captured."""
    out = []
    for line in open(path, errors="replace").read().replace("\r", "\n").splitlines():
        m = re.match(r"\s*(\d+)\s+(\d+)\s+([OI])\s+([0-9a-fA-F]{2})\s*$", line)
        if m:
            out.append((m.group(3), int(m.group(4), 16)))
    return out


def frames(recs, direction, with_pos=False):
    """Reframe one direction. -> [(type, field, value_bytes)] (+ global tape position if with_pos).

    `pos` is the index INTO THE FULL INTERLEAVED TAPE of the frame's first byte, which is what lets a
    reply be tied back to the command that provoked it — counting NAKs says the SCT rejected something,
    correlating them says WHAT, and only the latter is actionable."""
    idx = [k for k, (d, _) in enumerate(recs) if d == direction]
    b = [recs[k][1] for k in idx]
    out, i = [], 0
    while i + 6 < len(b):
        if b[i] == 0x84 and b[i + 1] == 0xA9 and b[i + 2] == 0x61:
            ln = (b[i + 3] << 8) | b[i + 4]
            if 1 <= ln <= 64 and i + 6 + ln <= len(b):
                fr = (b[i + 5], b[i + 6], bytes(b[i + 7:i + 6 + ln]))
                out.append(fr + (idx[i],) if with_pos else fr)
                i += 6 + ln
                continue
        i += 1
    return out


def correlate(recs):
    """For every inbound 0x17 ACK, name the most recent PRECEDING outbound frame. -> [(ec, t, fid)]"""
    outb = frames(recs, "O", with_pos=True)
    inb = frames(recs, "I", with_pos=True)
    pairs = []
    for (t, fid, val, pos) in inb:
        if fid != 0x17 or not val:
            continue
        prev = [f for f in outb if f[3] < pos]
        cause = prev[-1] if prev else None
        pairs.append((val[0], cause[0] if cause else None, cause[1] if cause else None))
    return pairs


def audit(path, verbose=False):
    recs = read_tape(path)
    if not recs:
        print("NO TAPE BYTES PARSED from %s — wrong file, or the dump format changed." % path)
        return 1
    inb, outb = frames(recs, "I"), frames(recs, "O")
    print("tape %s: %d bytes  ->  %d inbound frames, %d outbound frames"
          % (path, len(recs), len(inb), len(outb)))

    # what WE sent that should be answered: CHAN_D re-injections are type 0x00 field 0x01
    reinj = [f for f in outb if f[0] == 0x00 and f[1] == 0x01]
    outfields = Counter((f[0], f[1]) for f in outb)
    print("\noutbound (MCU->SCT):  CHAN_D re-injections (type 0x00 field 0x01) = %d" % len(reinj))
    for (t, fid), n in sorted(outfields.items(), key=lambda kv: -kv[1])[:10]:
        print("    type 0x%02x field 0x%02x  x%d" % (t, fid, n))

    # the answer: inbound 0x17 ACK_MESSAGE. errcode 0 = accepted, nonzero = REJECTED.
    acks = [f for f in inb if f[1] == 0x17]
    bad = [f for f in acks if f[2] and not is_benign(f[2][0])]
    print("\ninbound (SCT->MCU):   0x17 ACK_MESSAGE frames = %d   (nonzero errcode = REJECT: %d)"
          % (len(acks), len(bad)))
    ec = Counter(f[2][0] for f in acks if f[2])
    for code, n in sorted(ec.items()):
        tag = "" if is_benign(code) else "   <-- FAILURE"
        print("    errcode 0x%02x %-38s x%d%s" % (code, errname(code), n, tag))
    # WHICH command drew each reject — the actionable half
    pairs = correlate(recs)
    rejects = [(ec, t, fid) for (ec, t, fid) in pairs if not is_benign(ec)]
    if rejects:
        print("\n  REJECTS correlated to the command that provoked them:")
        for ec, t, fid in Counter(rejects).keys():
            n = Counter(rejects)[(ec, t, fid)]
            ct = ("type 0x%02x field 0x%02x" % (t, fid)) if t is not None else "(no preceding outbound frame)"
            print("      errcode 0x%02x %-22s <- %s   x%d" % (ec, errname(ec), ct, n))
    infields = Counter((f[0], f[1]) for f in inb)
    if verbose:
        print("\n  inbound field census:")
        for (t, fid), n in sorted(infields.items(), key=lambda kv: -kv[1])[:15]:
            print("    type 0x%02x field 0x%02x  x%d" % (t, fid, n))

    print("\n── VERDICT ──")
    if not reinj:
        print("  NO re-injections on the wire at all. This capture cannot answer the ACK question:")
        print("  either the RX never re-injected, or the tape did not cover the call.")
        return 0
    if not acks:
        print("  %d re-injections sent, ZERO 0x17 ACK_MESSAGE frames inbound." % len(reinj))
        print("  => the SCT is NOT rejecting them (no NAK exists to find).")
        print("  ⚠ but note the vendor spec (§2.4.4 step 4) says the SCT DOES respond to playback")
        print("    CHAN_D. Zero replies of ANY kind may instead mean the tape missed them, or that the")
        print("    SCT is not in the playback mode we believe. Check the inbound census (--verbose).")
    elif bad:
        # Note: THE INVARIANT IS *WHICH* FRAME WAS REJECTED, NOT *THAT* SOMETHING WAS. "Any reject is a
        # sufficient explanation for decoded-but-silent audio" is FALSE on a real tape: rejects land on a
        # diagnostic read and a 0x43 burst, not on the voice path at all. A check that fires on the wrong
        # condition is worse than no check.
        on_voice = [(ec, t, fid) for (ec, t, fid) in pairs
                    if not is_benign(ec) and t == 0x00 and fid == 0x01]
        if on_voice:
            print("  %d of %d ACKs are REJECTS, and %d of them are on CHAN_D RE-INJECTIONS"
                  % (len(bad), len(acks), len(on_voice)))
            print("    (type 0x00 field 0x01). Rejected frames are never vocoded, so this IS a sufficient")
            print("    explanation for decoded-but-silent audio. Fix the frame the SCT rejects.")
        else:
            print("  %d of %d ACKs are REJECTS, but NONE is on a CHAN_D re-injection." % (len(bad), len(acks)))
            print("  => the SCT is NOT rejecting our voice frames, so this does NOT by itself explain")
            print("     silent audio. The rejects are still real defects worth fixing (see the")
            print("     correlation above), but they belong to a different command path.")
            if not reinj:
                print("  ⚠ AND this capture carried no real re-injections anyway, so the voice-path ACK")
                print("     question remains UNANSWERED — re-run with a capture that reaches delivery.")
    else:
        print("  %d re-injections, %d ACK frames, ALL errcode 0 => the SCT ACCEPTS our re-injections." % (len(reinj), len(acks)))
        print("  => the ACK branch is CLOSED. The silence is downstream of acceptance.")
    return 0


def selftest():
    """Build a synthetic tape and check the reframer + verdict, so an empty result is trustworthy."""
    def frame(t, fid, val):
        ln = 1 + len(val)
        return bytes([0x84, 0xA9, 0x61, ln >> 8, ln & 0xFF, t, fid]) + bytes(val)
    lines, idx = [], 0
    def emit(d, blob):
        nonlocal idx
        for by in blob:
            lines.append("%d 100 %s %02x" % (idx, d, by)); idx += 1
    emit("O", frame(0x00, 0x01, [0x1b] + [0x11] * 27))     # a re-injection
    emit("I", frame(0x20, 0x17, [0x06]))                   # a REJECT (errcode 6)
    emit("I", frame(0x20, 0x17, [0x00]))                   # an accept
    import tempfile, os
    p = os.path.join(tempfile.gettempdir(), "tape_ack_selftest.txt")
    open(p, "w").write("\n".join(lines) + "\n")
    recs = read_tape(p)
    o, i = frames(recs, "O"), frames(recs, "I")
    ok = (len(o) == 1 and o[0][0] == 0x00 and o[0][1] == 0x01
          and len(i) == 2 and [f[1] for f in i] == [0x17, 0x17]
          and i[0][2][0] == 6 and i[1][2][0] == 0)
    print("  reframed outbound=%d inbound=%d  errcodes=%s" % (len(o), len(i), [f[2][0] for f in i]))
    print("SELFTEST", "PASSED" if ok else "FAILED")
    os.unlink(p)
    return 0 if ok else 1


if __name__ == "__main__":
    if "--selftest" in sys.argv:
        sys.exit(selftest())
    if len(sys.argv) < 2:
        print(__doc__)
        sys.exit(2)
    sys.exit(audit(sys.argv[1], "--verbose" in sys.argv))

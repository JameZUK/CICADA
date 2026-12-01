#!/usr/bin/env python3
"""check_rx_postsync — gate the RX POST-SYNC (SLOT_FOUND -> deliver) sequence against stock's capture.

The DMR *entry* is gated by check_dmr_entry.py; this gates the post-sync block — the fields sent between SLOT_FOUND and
the first CHAN_D. Without a mechanical check a sequence's prose and behaviour diverge: a field (`19=00`, CARRIER_READY)
sent two fields before stock sends it, in the exact window where delivery fails, while the code's own comment says
otherwise; or a console line printing the values a capture REPLACED, so the instrument describes a sequence that was
not sent.

WHAT IT CHECKS. Stock's own wire, from the key-matched DECRYPTING capture (confirmed clear audio — the muted control
cannot show this window at all), taken from the first SLOT_FOUND to the first CHAN_D, compared field-by-field IN ORDER
against the RXCFG sequence in mode_dmr.inc.c.

PROVENANCE. Parsed from the .txt, which IS this project's own decoder output
(`iocap_decode.py --flat --names`) — not a second decoder.

Note: WHY NOT THE .raw HERE. The rule is "read the .raw, the .txt truncates payloads" (R-M4), and that rule is right for
CHAN_D voice frames. But this capture's .raw is a FIXED 40-BYTE-RECORD iocap ring, so the magic-scan-and-stride parse
used for the cold-entry capture does NOT apply: it produces 973 phantom records against 970 real ones. Every record in
THIS window is a short config field whose full hex the .txt line already carries, so the .txt is exact here — and
TRUNCATION IS CHECKED, NOT ASSUMED: each line's hex must match its own len= field, or the gate refuses rather than
silently comparing half a command.

DECLARED DEVIATIONS carry a reason. An undeclared difference fails the gate.
"""
import re, sys, pathlib
import os
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)
import private_ref   # a reference that is not distributed: required in the maintainer's tree, SKIPPED in a public one

HERE = pathlib.Path(__file__).resolve().parents[1]
TXT = pathlib.Path(private_ref.path("captures/streams/stock_ENCRYPTED_RX_decrypting_20260828.txt"))
MON = pathlib.Path(fwsrc.path("mode_dmr.inc.c"))
# (type, field, payload) -> reason. Exempt on BOTH sides: may be absent from ours, or present in
# ours and absent from stock's wire (the dirty-field case). Every entry states which and why.
DEVIATIONS = {
    ("40", "00", "0110400000"):
        "the codec MUTE. In the capture this is the TEARDOWN of a 7 ms false-start call (0x18 unmute "
        "at 79534, 0x40 mute at 79541, call aborted), not part of a call-start sequence. On a real "
        "call stock sends ONE write at the head and nothing until teardown, so our mute lives in "
        "dmr_rx_leave_tbl. Transcribing both as one atomic start muted HPL two commands into every "
        "call — the silent-RX bug, mechanically (removed 2026-08-30).",
}


LINE = re.compile(r'HPI-(TX|RX)\s+len=(\d+)\s+type=([0-9a-f]{2})\s+field=([0-9a-f]{2})\s+([0-9a-f]+)')


def capture_records():
    """(dir, type, field, payload) for every HPI record, from this project's own decoder output.

    Each record carries a `full` flag: len= counts the whole record (magic 4 + len 1 + type 1 + body,
    padded to a 16-bit boundary), so a line whose printed hex is shorter WAS truncated.

    Note: the flag is carried rather than raised here, deliberately. This capture genuinely does truncate
    -- the inbound 20-byte LC burst prints 12 bytes -- so failing on any truncated line rejects the
    whole file over records the comparison never reads. But silently tolerating truncation is how you
    ship half a command. So: mark them, and let the comparison refuse if a truncated record actually
    reaches it. The protection stays exactly where it can do harm."""
    out = []
    for m in LINE.finditer(TXT.read_text(errors="replace")):
        dr, ln, typ, fid, hexs = m.group(1), int(m.group(2)), m.group(3), m.group(4), m.group(5)
        raw = bytes.fromhex(hexs)
        full = len(raw) >= ln
        # LEN16 IS AUTHORITATIVE, NOT the printed len=. The decode prints the PADDED record length (a frame whose
        # 6+LEN16 is odd carries a 16-bit pad byte), so `ln - 6` pulls the pad into the payload: stock's CHAN_D would
        # read as ff0000 instead of ff00 and every comparison against it would fail on a byte the SCT never sent.
        # LEN16 lives at bytes[3:5], big-endian.
        body = raw[6:6 + int.from_bytes(raw[3:5], "big")]
        if not body:
            continue
        out.append((dr, typ, body[0:1].hex(), body[1:].hex(), full))
    return out


def stock_window():
    """Stock's TX records after the SLOT_FOUND OF A CALL THAT ACTUALLY DELIVERED VOICE.

    THE REFERENCE WINDOW IS CHOSEN BY OUTCOME, and that is the whole point of this gate. This capture contains TWO
    SLOT_FOUNDs:

      call 1 @79522  -> 1a=02, 40:..10 18, 6f=01, 19=00, 40:..10 40, 18=01, 1a=82, 6f=00, 3e=00
                       ... and then NOT ONE voice frame. The call aborted.
      call 2 @151345 -> 1a=02
                       ... and inbound CHAN_D voice 10 ms later. THIS is a delivering call.

    A deliver setup transcribed from call 1 copies stock's FAILED call. On the call that works, stock sends ONE field
    after sync and then simply receives. The 10 ms from SLOT_FOUND to the first inbound CHAN_D leaves no room for the
    8-field sequence, which took stock ~49 ms in call 1, so this is not an artifact of a sparse capture: record indices
    across the window are contiguous (40825..40837) and carry no HPI-TX besides the 1a=02 and its echo.

    So the window is chosen by OUTCOME, never by position: the SLOT_FOUND that is followed by inbound CHAN_D voice (type
    20 field 01) before the next SLOT_FOUND. Gating against a call that did not deliver would make a failed sequence the
    reference."""
    recs = capture_records()
    marks = [i for i, r in enumerate(recs) if r[0] == "RX" and r[1] == "30" and r[2] == "7f"]
    if not marks:
        print("check_rx_postsync: no SLOT_FOUND (30:7f) in the capture — wrong capture or parse")
        sys.exit(1)
    start = None
    for n, i in enumerate(marks):
        end = marks[n + 1] if n + 1 < len(marks) else len(recs)
        if any(r[0] == "RX" and r[1] == "20" and r[2] == "01" for r in recs[i:end]):
            start = i                                  # this call actually delivered voice
            break
    if start is None:
        print("check_rx_postsync: no SLOT_FOUND is followed by inbound CHAN_D — this capture has no "
              "DELIVERING call, so it cannot be the reference for a deliver sequence")
        sys.exit(1)
    out = []
    for dr, typ, fid, pay, full in recs[start + 1:]:
        if dr != "TX":
            continue                                  # inbound (the LC burst, ACKs) is context, not the firmware's
                                                      # stream
        if (typ, fid) == ("00", "01"):
            break                                     # the firmware's CHAN_D re-inject = end of the setup window
        if not full:
            print("check_rx_postsync: the record we must compare (type=%s field=%s) is TRUNCATED in "
                  "the decode — regenerate the .txt; comparing half a command is worse than not "
                  "checking" % (typ, fid))
            sys.exit(1)
        out.append((typ, fid, pay))
    return out


def ours():
    """The RXCFG(...) sequence, in source order, from the deliver-setup block."""
    src = MON.read_text()
    i = src.index("#define RXCFG")
    j = src.index("#undef RXCFG", i)
    body = src[i:j]
    arrays = dict(re.findall(r'uint8_t\s+(\w+)\s*\[\s*\d*\s*\]\s*=\s*\{([^}]*)\}', body))
    out = []
    for m in re.finditer(r'RXCFG\s*\(\s*0x([0-9a-fA-F]{2})\s*,\s*(\w+)\s*,', body):
        typ, name = m.group(1).lower(), m.group(2)
        if name not in arrays:
            print("check_rx_postsync: RXCFG(%s) has no matching array — parse gap, not a pass" % name)
            sys.exit(1)
        vals = [int(v, 16) for v in re.findall(r'0x([0-9a-fA-F]{2})', arrays[name])]
        if (typ, "%02x" % vals[0]) == ("00", "01"):
            break                                     # the firmware's CHAN_D bracket — same window end as stock's
        out.append((typ, "%02x" % vals[0], bytes(vals[1:]).hex()))
    return out


def main():
    st, ou = stock_window(), ours()
    # a declared deviation is exempt on BOTH sides: filtered from stock's list only, it could express "stock sends it,
    # the firmware does not" but NOT "the firmware sends it, stock does not" — and the second case is the one that
    # matters for a dirty-field engine, where a field is absent from stock's wire precisely because stock's state
    # already had it right.
    st_kept = [r for r in st if r not in DEVIATIONS]
    ou = [r for r in ou if r not in DEVIATIONS]
    fails = []
    for n, (s, o) in enumerate(zip(st_kept, ou)):
        if s != o:
            fails.append("step %d: stock %s:%s=%s  ours %s:%s=%s" % (n, s[0], s[1], s[2], o[0], o[1], o[2]))
    if len(st_kept) != len(ou):
        fails.append("length: stock has %d step(s) here, ours has %d — %s"
                     % (len(st_kept), len(ou),
                        "we send extra" if len(ou) > len(st_kept) else "we are missing some"))
    if fails:
        print("RX post-sync gate FAILED — our SLOT_FOUND->deliver stream is not stock's:")
        for f in fails:
            print("   " + f)
        print("   stock: " + " | ".join("%s:%s=%s" % r for r in st_kept))
        print("   ours : " + " | ".join("%s:%s=%s" % r for r in ou))
        print("   Fix the sequence, or declare the difference in DEVIATIONS with a reason.")
        return 1
    print("RX post-sync gate: %d stock step(s) matched in order; %d declared deviation(s)"
          % (len(st_kept), len(DEVIATIONS)))
    return 0




def selftest():
    """Fault injection via the shared gateproof harness — the deliver setup drifting off stock's."""
    import gateproof
    return gateproof.prove(__file__, [
        # PROCESS_MODE 0x02 is the value the whole RX path turns on: 0x03 regressed the decode once
        # already (WORKMODE-00 / WM02), so this is the historical shape, not an invention.
        ("the PROCESS_MODE value in the deliver setup changed", "mode_dmr.inc.c",
         "uint8_t pm02[2]  = { 0x1a, 0x02 };", "uint8_t pm02[2]  = { 0x1a, 0x03 };"),
        ("the deliver-setup step DELETED", "mode_dmr.inc.c",
         "uint8_t pm02[2]  = { 0x1a, 0x02 };                         RXCFG(0x05, pm02, 0x1a);", ""),
    ])


if __name__ == "__main__":
    private_ref.need(TXT, private_ref.STOCK_CAPTURE)
    sys.exit(selftest() if "--selftest" in sys.argv else main())

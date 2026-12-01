#!/usr/bin/env python3
"""check_rx_arm — gate the RX ARM (the tail of dmr_rx_enter) against stock's CHANNEL-ENTRY arm.

check_dmr_entry.py gates the DMR entry, and check_rx_postsync.py gates the SLOT_FOUND->deliver block; between them sits
the ARM (to the entry gate, "further step(s) beyond stock's capture window"). It is where wrong-phase transcription
errors land — a deliver sequence copied from stock's ABORTED call, `01 ff 83` copied from a call TEARDOWN into call
setup — so this gate closes the window.

WINDOW SELECTION IS BY PHASE, NOT POSITION.
`dmr_rx_enter` is a COLD arm: the radio has just entered the channel and no call has happened. So the
reference must be stock's CHANNEL-ENTRY arm, not the re-arm it performs after a call has torn down
(those differ — the re-arm skips the close/idle triple because the teardown already closed things).
The cold arm is selected as: the run of TX records ending at the LAST `19=02` that precedes the FIRST
SLOT_FOUND (`30:7f`) in the capture — i.e. the arm the radio was actually sitting in when the first
call arrived. That is a relationship to an outcome, not an offset.

Note: The cold-entry capture CANNOT serve here: it ends at the codec relays, before the arm. That is precisely why the
entry gate reports the arm as "beyond its window".

PROVENANCE. Parsed from the .txt, which is this project's own decoder output. Truncation is CHECKED,
not assumed — a record whose printed hex is shorter than its len= is refused rather than compared.

DECLARED DEVIATIONS carry a reason; an undeclared difference fails the gate.
"""
import re, sys, pathlib
import os
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)
import private_ref   # a reference that is not distributed: required in the maintainer's tree, SKIPPED in a public one

HERE = pathlib.Path(__file__).resolve().parents[1]
TXT  = pathlib.Path(private_ref.path("captures/streams/stock_ENCRYPTED_RX_decrypting_20260828.txt"))
MON  = pathlib.Path(fwsrc.path("mode_dmr.inc.c"))
# (type, field, payload) -> reason. Exempt on BOTH sides: absent from ours, or present in ours and
# absent from stock's arm.
DEVIATIONS = {
    ("05", "77", "01"):
        "DMR_CC. Stock's channel-entry arm does not carry it, but `dmr2 rx` must set the colour code "
        "somewhere or it inherits whatever the SCT last held — the CC-mismatch failure mode. "
        "Stock sets CC on its own schedule (2x type-05 field-77 across the capture) which "
        "we do not replicate; sending it once at arm is the deliberate substitute. Value follows "
        "g_dmr_cc via dmr_s_cc rather than a third hardcoded copy.",
    ("40", "00", "0110400000"):
        "codec P1/R0x10 = 0x40, the HPL idle MUTE. Stock issues it inside the arm; ours is the last "
        "codec relay of the ENTRY table immediately before, so the same write reaches the SCT in the "
        "same phase — a placement difference inside one uninterrupted sequence, not a behavioural one. "
        "Verified by check_hpl_shadow.py, which owns every P1/R0x10 writer.",
}


LINE = re.compile(r'HPI-(TX|RX)\s+len=(\d+)\s+type=([0-9a-f]{2})\s+field=([0-9a-f]{2})\s+([0-9a-f]+)')


def capture_records():
    """(dir, type, field, payload, full) for every HPI record in the decode."""
    out = []
    for m in LINE.finditer(TXT.read_text(errors="replace")):
        dr, ln, typ, fid, hexs = m.group(1), int(m.group(2)), m.group(3), m.group(4), m.group(5)
        raw = bytes.fromhex(hexs)
        # LEN16 IS AUTHORITATIVE, NOT the printed len=. The decode prints the PADDED record length (a frame whose
        # 6+LEN16 is odd carries a 16-bit pad byte), so `ln - 6` pulls the pad into the payload: stock's CHAN_D would
        # read as ff0000 instead of ff00 and every comparison against it would fail on a byte the SCT never sent.
        # LEN16 lives at bytes[3:5], big-endian.
        body = raw[6:6 + int.from_bytes(raw[3:5], "big")]
        if not body:
            continue
        out.append((dr, typ, body[0:1].hex(), body[1:].hex(), len(raw) >= ln))
    return out


def stock_arm():
    """Stock's COLD arm: TX records up to the last 19=02 before the first SLOT_FOUND."""
    recs = capture_records()
    first_call = next((i for i, r in enumerate(recs)
                       if r[0] == "RX" and r[1] == "30" and r[2] == "7f"), None)
    if first_call is None:
        print("check_rx_arm: no SLOT_FOUND in the capture — cannot locate the arm by outcome")
        sys.exit(1)
    end = None
    for i in range(first_call - 1, -1, -1):
        dr, typ, fid, pay, _ = recs[i]
        if dr == "TX" and (typ, fid, pay) == ("05", "19", "02"):
            end = i
            break
    if end is None:
        print("check_rx_arm: no 19=02 precedes the first call — the capture has no cold arm")
        sys.exit(1)
    # walk back to the start of this uninterrupted arm: stop at the first TX 19=00 (stock opens the
    # arm with it) or after 24 records, whichever comes first.
    start = end
    for i in range(end - 1, max(-1, end - 40), -1):
        if recs[i][0] != "TX":
            continue
        start = i
        if (recs[i][1], recs[i][2], recs[i][3]) == ("05", "19", "00"):
            break
    out = []
    for dr, typ, fid, pay, full in recs[start:end + 1]:
        if dr != "TX":
            continue
        if not full:
            print("check_rx_arm: a record in the arm window is TRUNCATED in the decode "
                  "(type=%s field=%s) — regenerate the .txt; half a command is not a reference"
                  % (typ, fid))
            sys.exit(1)
        out.append((typ, fid, pay))
    return out


from check_dmr_entry import codec_fields as _codec_fields   # shared: reads engine.inc.c's own table
CODEC_FIELDS = _codec_fields()

def ours():
    """The firmware's arm = the ARM_TABLE(dmr_rx_enter) steps AFTER the last codec relay (type 0x40).

    The codec relays are the end of the config block in stock's capture too, so that boundary is the
    same one the entry gate stops at — the two gates meet without overlapping or leaving a gap."""
    src = MON.read_text()
    i = src.index("ARM_TABLE(dmr_rx_enter,")
    j = src.index("\n);", i)
    steps = []
    for ln in src[i:j].splitlines()[1:]:
        if re.match(r'\s*(/\*|\*)', ln):
            continue
        m = re.match(r'\s*S_RAW\s*\(\s*0x([0-9a-f]{2})\s*,\s*0x([0-9a-f]{2})\s*,([^)]*)\)', ln)
        if m:
            vals = re.findall(r'0x([0-9a-fA-F]{2})', m.group(3))
            steps.append((m.group(1), m.group(2), "".join(v.lower() for v in vals)))
            continue
        # A CODEC RELAY WRITTEN AS AN ENGINE FIELD IS STILL A CODEC RELAY, and this gate's whole boundary is "after the
        # LAST type-0x40 step". The DMR entry writes its codec relays as engine fields, so a parser that sees only type
        # 0x40 finds ZERO of them, `last40` falls back to -1, and the "arm" becomes the ENTIRE TABLE (28 steps against
        # stock's 11). The page/reg map comes from check_dmr_entry.codec_fields(), which reads engine.inc.c itself — one
        # source of truth, shared, never a second copy that could drift from the wire.
        m = re.match(r'\s*S_FIELD\s*\(\s*(F_\w+)\s*,\s*(0x[0-9a-fA-F]{2})\s*\)', ln)
        if m and m.group(1) in CODEC_FIELDS:
            page, reg = CODEC_FIELDS[m.group(1)]
            steps.append(("40", "00", "%02x%02x%02x0000" % (page, reg, int(m.group(2), 16))))
            continue
        m = re.search(r'S_CHAND\s*\(\s*0x([0-9a-fA-F]{2})', ln)
        if m:
            steps.append(("00", "01", "ff" + m.group(1).lower()))
            continue
        if re.search(r'S_CALL\s*\(\s*dmr_s_cc', ln):
            steps.append(("05", "77", "01"))
    last40 = max((n for n, s in enumerate(steps) if s[0] == "40"), default=-1)
    return steps[last40 + 1:]


def main():
    st = [r for r in stock_arm() if r not in DEVIATIONS]
    ou = [r for r in ours() if r not in DEVIATIONS]
    fails = []
    for n, (s, o) in enumerate(zip(st, ou)):
        if s != o:
            fails.append("step %d: stock %s:%s=%s   ours %s:%s=%s" % (n, s[0], s[1], s[2], o[0], o[1], o[2]))
    if len(st) != len(ou):
        fails.append("length: stock arm has %d step(s), ours has %d — %s"
                     % (len(st), len(ou), "we send extra" if len(ou) > len(st) else "we are missing some"))
    if fails:
        print("RX arm gate FAILED — our arm is not stock's channel-entry arm:")
        for f in fails:
            print("   " + f)
        print("   stock: " + " | ".join("%s:%s=%s" % r for r in st))
        print("   ours : " + " | ".join("%s:%s=%s" % r for r in ou))
        print("   Fix the arm, or declare the difference in DEVIATIONS with a reason.")
        return 1
    print("RX arm gate: %d stock step(s) matched in order; %d declared deviation(s)"
          % (len(st), len(DEVIATIONS)))
    return 0




def selftest():
    """Fault injection via the shared gateproof harness — the wrong-phase transcriptions."""
    import gateproof
    return gateproof.prove(__file__, [
        ("an arm step's value edited off stock's", "mode_dmr.inc.c",
         "S_RAW(0x05, 0x18, 0x01,0x00,0x00),", "S_RAW(0x05, 0x18, 0x01,0x00,0x01),"),
        ("an arm step DELETED", "mode_dmr.inc.c",
         "S_RAW(0x05, 0x1a, 0x82),", ""),
    ])


if __name__ == "__main__":
    private_ref.need(TXT, private_ref.STOCK_CAPTURE)
    sys.exit(selftest() if "--selftest" in sys.argv else main())

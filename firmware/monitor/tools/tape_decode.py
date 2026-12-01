#!/usr/bin/env python3
"""tape_decode.py — reassemble the monitor's byte-level HPI tape (`sct tape dump`) on the host.

WHY HOST-SIDE. Every on-radio observable we have built filters, and each one has at some point
turned a real signal into a zero:
  - sct_send() drains and DISCARDS pending pushes before every command frame
  - sct_rd_frame() drops partial frames silently, gives up its magic scan after 96 bytes, caps len 64
  - the pump/rxobs classifiers bucket by field id and have twice binned the frames that mattered
So the radio now records BYTES (`sct tape`), below all of that, and the interpretation happens here
where it can be re-run against the same capture as many times as we like without re-keying a radio.

This decoder deliberately reports THREE categories and never hides the third:
  FRAMED    bytes that formed a well-formed 84 a9 61 | len16 | type | fid | payload frame
  ORPHAN    bytes between frames that no framing rule explains -- if this is non-zero the SCT is
            emitting something our on-radio parser would have thrown away
  TRUNCATED a frame whose declared length ran past the end of the tape

Usage:
  monitor_console.py /dev/ttyACM1 -c 'sct tape dump 0 3000' > cap.txt
  tape_decode.py cap.txt              # summary + frame list
  tape_decode.py cap.txt --raw        # also dump the raw byte stream per direction
  tape_decode.py cap.txt --in-only    # only what the SCT sent us (the RX question)
"""
import sys, re, collections

MAGIC = (0x84, 0xA9, 0x61)

# CT3258 packet TYPE byte (spec Table 1-2): bit5=Read bit4=Far-end bits3-0=packet type
def type_str(t):
    base = {0: "Control", 3: "dPMR", 5: "DMR"}.get(t & 0x0F, f"type{t & 0x0F}")
    fl = ("R" if t & 0x20 else "") + ("F" if t & 0x10 else "")
    return f"{base}{'|' + fl if fl else ''}"

# The field ids that actually decide the RX question, so the report names them instead of leaving hex.
FIELD = {
    0x01: "CHAN_D(voice tap)", 0x14: "AMBE", 0x17: "ACK", 0x18: "WORK_MODE", 0x19: "CARRIER_READY",
    0x1A: "PROCESS_MODE", 0x1B: "NEW_EVENT", 0x1D: "REPORT_FIELD", 0x1E: "WORK_MODE_Q",
    0x2A: "SET_SCRKEY", 0x3E: "VOCODER_IO_SET", 0x43: "FULL_LC", 0x47: "DPMR_CALL_OPTION",
    0x50: "RX_CALLED_ID", 0x51: "RX_CALLER_ID", 0x55: "PROTOCOL_OPT", 0x6F: "CALL_SLOT",
    0x70: "EQUALIZER", 0x77: "DMR_CC/call-addr", 0x79: "DMR_CALL_OPTION",
}
# Table 1-26 NEW_EVENT codes -- the difference between "no event" and a real decode.
EVENT = {0: "No event", 1: "FEC error", 4: "SYNC acquired", 5: "SYNC acquired",
         8: "Lost sync", 12: "Carrier detected", 13: "Carrier lost"}
# ACK_MESSAGE (0x17) failure codes
ACKERR = {0: "OK", 1: "OK/loaded", 5: "length mismatch", 6: "error processing field",
          13: "UNSUPPORTED feature", 14: "function NOT LOADED"}


def parse(path):
    """Read `sct tape dump` output -> [(idx, dt_us, dir, byte)]. Tolerates surrounding console noise."""
    rec = []
    line_re = re.compile(r"^\s*(\d+)\s+(\d+)\s+([IO])\s+([0-9a-fA-F]{2})\s*$")
    for line in open(path, errors="replace"):
        m = line_re.match(line)
        if m:
            rec.append((int(m.group(1)), int(m.group(2)), m.group(3), int(m.group(4), 16)))
    return rec


def frames(stream):
    """Reassemble frames from a single direction's [(idx,dt,byte)] stream.

    WIRE FORMAT (authoritative — taken from the firmware's own sct_send/sct_rd_frame, not guessed):
        84 A9 61 | len_hi len_lo | TYPE | <len FIELD bytes> | pad-to-even
    len counts the FIELD bytes ONLY; it does NOT include TYPE. Total = 6 + len, and a pad byte
    follows when (6+len) is odd. fid = field[0]. Getting this wrong (counting TYPE inside len)
    mis-frames every packet and dumps them all into the orphan bucket, which is precisely the class
    of error the tape exists to eliminate — so it is spelled out here.

    Returns (frames, orphan_runs). Bytes not consumed by a frame are reported, never dropped."""
    out, orphans, i, n = [], [], 0, len(stream)
    pending = []
    while i < n:
        if i + 6 <= n and tuple(b for _, _, b in stream[i:i + 3]) == MAGIC:
            ln = (stream[i + 3][2] << 8) | stream[i + 4][2]
            if 1 <= ln <= 256 and i + 6 + ln <= n:
                if pending:
                    orphans.append(pending); pending = []
                typ = stream[i + 5][2]
                fields = stream[i + 6:i + 6 + ln]
                out.append({"idx": stream[i][0], "dt": stream[i][1], "len": ln, "type": typ,
                            "fid": fields[0][2],
                            "payload": [b for _, _, b in fields[1:]]})
                i += 6 + ln
                if (6 + ln) & 1 and i < n:          # HPI 16-bit even pad
                    i += 1
                continue
            if 1 <= ln <= 256:                       # declared length overruns the tape
                out.append({"idx": stream[i][0], "dt": stream[i][1], "len": ln, "type": None,
                            "fid": None, "payload": [], "truncated": True})
                break
        pending.append(stream[i]); i += 1
    if pending:
        orphans.append(pending)
    return out, orphans


def describe(f):
    if f.get("truncated"):
        return f"TRUNCATED (declared len={f['len']}, tape ended)"
    t, fid, p = f["type"], f["fid"], f["payload"]
    s = f"{type_str(t):<12} fid=0x{fid:02x} {FIELD.get(fid, ''):<18}"
    if fid == 0x1B and p:
        s += f" EVENT {p[0]} = {EVENT.get(p[0], '?')}"
    elif fid == 0x17 and len(p) >= 2:
        s += f" ack field 0x{p[0]:02x} -> {ACKERR.get(p[1], f'code {p[1]}')}"
    elif p:
        s += " " + " ".join(f"{b:02x}" for b in p)
    return s


def main():
    args = [a for a in sys.argv[1:] if not a.startswith("--")]
    opts = {a for a in sys.argv[1:] if a.startswith("--")}
    if not args:
        print(__doc__); sys.exit(1)
    rec = parse(args[0])
    if not rec:
        print("no tape records found — is this the output of `sct tape dump`?"); sys.exit(1)

    ins = [(i, d, b) for i, d, x, b in rec if x == "I"]
    outs = [(i, d, b) for i, d, x, b in rec if x == "O"]
    span_us = sum(d for _, d, _, _ in rec)
    print(f"tape: {len(rec)} bytes  IN(SCT->MCU)={len(ins)}  OUT(MCU->SCT)={len(outs)}"
          f"  span={span_us/1000.0:.1f} ms")

    for name, stream in (("IN  (SCT -> MCU)", ins), ("OUT (MCU -> SCT)", outs)):
        if "--in-only" in opts and name.startswith("OUT"):
            continue
        fr, orph = frames(stream)
        orphan_bytes = sum(len(o) for o in orph)
        print(f"\n=== {name}: {len(fr)} frames, {orphan_bytes} orphan bytes ===")
        counts = collections.Counter()
        for f in fr:
            if not f.get("truncated"):
                counts[(f["type"], f["fid"])] += 1
            print(f"  [{f['idx']:>5}] +{f['dt']:>7}us  {describe(f)}")
        if counts:
            print("  --- totals by (type, field) ---")
            for (t, fid), c in counts.most_common():
                print(f"   {c:>5}x  type=0x{t:02x} {type_str(t):<12} fid=0x{fid:02x} {FIELD.get(fid,'')}")
        if orphan_bytes:
            print(f"  ** {orphan_bytes} ORPHAN BYTES — bytes the framing rule does not explain.")
            print("     These are exactly what an on-radio frame parser would have discarded.")
            for o in orph[:12]:
                print(f"     [{o[0][0]:>5}] " + " ".join(f"{b:02x}" for _, _, b in o[:32]))
        if "--raw" in opts:
            print("  --- raw ---")
            for k in range(0, len(stream), 32):
                print("   " + " ".join(f"{b:02x}" for _, _, b in stream[k:k + 32]))

    # The RX verdict: pushes are TYPE 0x30 (Read|Far|Control) and friends -- types we never send.
    fr_in, _ = frames(ins)
    pushes = [f for f in fr_in if f.get("type") is not None and (f["type"] & 0x30)]
    print(f"\n=== VERDICT ===\n  inbound frames with a PUSH type (bit4/bit5 set): {len(pushes)}")
    ev = [f for f in fr_in if f.get("fid") == 0x1B and f["payload"] and f["payload"][0] != 0]
    print(f"  NEW_EVENT with a NON-ZERO code (a real event, not 'No event'): {len(ev)}")
    for f in ev[:20]:
        print(f"    +{f['dt']}us  code {f['payload'][0]} = {EVENT.get(f['payload'][0], '?')}")
    cd = [f for f in fr_in if f.get("fid") in (0x77, 0x50, 0x51, 0x01)]
    print(f"  call-address / voice-tap frames (0x77/0x50/0x51/0x01): {len(cd)}")
    if not pushes and not ev and not cd:
        print("  -> the SCT reported NOTHING decodable in this window.")


if __name__ == "__main__":
    main()

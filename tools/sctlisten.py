#!/usr/bin/env python3
"""sctlisten.py — LISTEN to the oracle's live SCT->MCU stream. No PC mode, no CPS, no polling.

WHAT THIS IS
    The oracle running the stream build of the SCT-capture patch re-emits every inbound SCT packet over its USB CDC as
    it happens, using stock's OWN transmit path (the 2-byte NOP over its USB gate). So capturing it is just: open the
    port and read. Do NOT send "PROGRAM" — entering PC mode was MEASURED to freeze the SCT conversation dead (120 polls
    / 30.2 s / +0 packets), which is precisely why the ring alone could never stream.

FRAMING
    Each frame is stock's raw inbound packet:  84 a9 61 | LEN_hi LEN_lo | TYPE | FID | payload...
    where LEN is big-endian and counts TYPE+FID+payload, so the whole frame is 5 + LEN bytes. Frames
    are self-delimiting, which is what makes a byte-stream transport safe here.

    Note: STOCK TRANSMITS AT MOST ONE 64-BYTE USB PACKET PER SCT PACKET. Its sender sends min(maxpacket=64, len) and its
      CDC DataIn callback only ever appends a ZLP -- it never continues a longer transfer. So a frame with 5+LEN > 64
      arrives TRUNCATED. Largest packet seen in the ring so far is 34 B, but this tool flags any oversize frame rather
      than trusting it.

COMPLETENESS -- the whole point
    This stream is BEST-EFFORT by construction: stock does not check its USB TX-idle flag before
    overwriting the shared TX buffer. This tool therefore never claims to have seen everything. It
    counts frames and resync-discarded bytes, and the firmware independently counts both every packet
    it saw (`total`) and every packet streamed while a previous transfer was still in flight
    (`usbbusy`). After a run, reconcile:

        frames_received  vs  ring total   ->  EXACT stream loss
        usbbusy                            ->  the firmware's own estimate of that loss

    Agreement between two independent instruments is the evidence; either alone is a claim.
"""
import sys, time, collections, argparse

try:
    import serial
except ImportError:
    sys.exit("ERROR: pyserial not available")

SYNC = bytes.fromhex("84a961")
MAXUSB = 64


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("port")
    ap.add_argument("--secs", type=float, default=30.0)
    ap.add_argument("--raw", default=None, help="also write the raw byte stream here")
    ap.add_argument("--quiet", action="store_true", help="summary only, no per-frame lines")
    ap.add_argument("--only", default=None, help="only print frames whose TYPE matches, e.g. 0x30")
    a = ap.parse_args()
    only = int(a.only, 0) if a.only else None

    ser = serial.Serial(a.port, 115200, timeout=0.2)
    raw = open(a.raw, "wb") if a.raw else None
    buf = bytearray()
    frames = 0; discarded = 0; oversize = 0
    hist = collections.Counter()
    first_t = None
    t0 = time.time()
    print("listening on %s for %.0fs (NORMAL mode — nothing is sent to the radio)\n" % (a.port, a.secs))
    try:
        while time.time() - t0 < a.secs:
            d = ser.read(4096)
            if d:
                buf += d
                if raw: raw.write(d)
            # frame the buffer
            while True:
                i = buf.find(SYNC)
                if i < 0:
                    if len(buf) > 2:                      # keep a 2-byte tail for a split sync
                        discarded += len(buf) - 2; del buf[:-2]
                    break
                if i:
                    discarded += i; del buf[:i]
                if len(buf) < 5:
                    break
                ln = (buf[3] << 8) | buf[4]
                total = 5 + ln
                if total > MAXUSB:
                    oversize += 1
                if len(buf) < total:
                    break
                f = bytes(buf[:total]); del buf[:total]
                frames += 1
                T, fid = f[5], f[6]
                hist[(T, fid)] += 1
                if first_t is None: first_t = time.time()
                if not a.quiet and (only is None or T == only):
                    tag = "  <-- GENUINE SCT PUSH" if T == 0x30 else ""
                    print("  [%7.3fs] len=%-3d T=0x%02x f=0x%02x  %s%s"
                          % (time.time() - t0, total, T, fid, f[7:].hex(), tag))
    except KeyboardInterrupt:
        pass
    finally:
        ser.close()
        if raw: raw.close()

    el = time.time() - t0
    print("\n  ---- STREAM SUMMARY ----")
    print("  %.1fs: %d frames (%.1f/s), %d bytes discarded to resync, %d oversize(>64B, TRUNCATED by stock)"
          % (el, frames, frames / max(el, 1e-6), discarded, oversize))
    if frames == 0:
        print("  NOTHING RECEIVED. Either the stream image is not installed, or the radio is in PC mode")
        print("  (which freezes the SCT conversation), or the port is wrong.")
        return 1
    print("\n  packet types:")
    for (T, fid), n in hist.most_common(30):
        tag = "   <-- GENUINE SCT PUSH" if T == 0x30 else ("   <-- CHAN_D VOICE" if (T, fid) == (0x00, 0x01) else "")
        print("    T=0x%02x f=0x%02x  x%-5d%s" % (T, fid, n, tag))
    print("\n  reconcile: read the ring and compare `total` against %d frames received." % frames)
    if raw: print("  raw stream -> %s" % a.raw)
    return 0


if __name__ == "__main__":
    sys.exit(main())

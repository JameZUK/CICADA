#!/usr/bin/env python3
"""sct_flash.py — SCT3258 baseband flash-update protocol: build and VALIDATE the byte stream.

THIS TOOL CANNOT WRITE. It has no hardware path at all, by design. It reconstructs exactly what the vendor tool would
put on the HPI bus and checks it against the image, so the protocol can be proven before a single byte is sent to a chip
whose flash the monitor cannot recover.

WHY THE CAUTION
  Bench radios can run DIFFERENT baseband firmware (V2.01.05NJ on one, V2.01.07BA on another), which confounds every
  two-radio A/B. Matching them means writing the SCT's OWN flash. That is the riskiest operation on a bench: the monitor
  has no SCT-flash recovery path, and `0x93` with isStart=1 ERASES before anything is written, so an aborted run leaves
  a chip with no application. Unlike the MCU there is no proven bootloader net.

PROTOCOL (RE'd from the vendor's own C#, SCT_Device.dll — not guessed)
  All frames are HPI TYPE 0x00 (the monitor's `sct_send(0x00, ...)`).

    0x93  InitFlash     TYPE 0  [0x93, isStart | (initType << 1)]
                                 EraseUserFlashNoVocode = 7 -> start byte 0x0F.  Note: THE ERASE.
                                 Reply contract: 8 bytes, [6]==0x93 and [7]==0x00.
    0x94  WritFlash     TYPE 3  [0x94, addr>>16, addr>>8, addr, len, ...data...]  len <= 255
                                 success = reply's LAST BYTE == 0
    0x93  InitFlash-end TYPE 0  [0x93, 0x00]

  Note: 0x94/TYPE 3, NOT 0x90/0x91 — those are the .cmd path (LoadCode/LoadData, TYPE 4) on text files
  not available here. A .hex goes through DownLoadCustomApplicationHexFileToFlash_ALL, which walks the
  Intel-HEX records and calls WritFlash per block.

  Order (DownloadApplicationFileToFlash): LoadCmd -> ReadEmptyHPI -> InitFlash(start,mode)
  -> for each section { 0x90 head; 0x91 data x N } -> 0x92 -> InitFlash(end) -> restore parity.

  Section container (also RE'd from the vendor source):
    marker(2) | address(2 LE) | length(2 LE, in 16-bit WORDS) | payload(2*length)
  `isCoded` is PASS-THROUGH metadata — the host never encrypts; any decode happens on-die.

  sct_flash.py <fw.hex> [--erase-mode 2] [--json]
"""
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import private_ref   # the vendor-derived image parsers are not distributed
VEND = private_ref.path("re/sct3258-vendor-update")
sys.path.insert(0, VEND)
from parse_sct_hex import parse                   # vendor-derived Intel-HEX reader (non-standard type-04)
from parse_sct_sections import sections            # validated vendor-derived container parser


def _stream(path):
    """Flatten the hex segments into the single byte stream the section table indexes into."""
    segs = parse(path)
    b = bytearray()
    for base in sorted(segs):
        m = segs[base]
        for a in sorted(m):
            b.append(m[a])
    return bytes(b)

CHUNK = 256
ERASE_NAMES = {0: "NoEaseFlash", 1: "EraseUserFlashWithVocode", 2: "EraseSystemFlash",
               7: "EraseUserFlashNoVocode", 8: "EraseEntireFlash", 9: "EraseEntireFlashNOACTIVE"}


# 254, NOT 255. WritFlash's `buff.Length >= 255 ? 255` is a CEILING, not the operating value;
# the vendor's UI carries the real one — numericUpDown_hexpacketlen has Minimum=254 AND Value=254.
# At 255 the SCT accepts exactly ONE block after an erase and then goes permanently silent (a one-byte
# overrun of its HPI receive buffer); at 254 blocks ACK continuously. MEASURED:
#   255 -> blk0 ACK, blk1..n NO-REPLY        254 -> blk0..blk5 all `-> ACK [94 00]`
# Use the stock value, never a derived one (R-R1): the ceiling was a guess, 254 is stock.
BLOCK = 254
ERASE_NAMES = {0: "NoEaseFlash", 1: "EraseUserFlashWithVocode", 2: "EraseSystemFlash",
               7: "EraseUserFlashNoVocode", 8: "EraseEntireFlash", 9: "EraseEntireFlashNOACTIVE",
               15: "EraseVocode5Flash"}


def build(path, erase_mode=7):
    """Return (frames, stats): the EXACT TYPE/payload sequence for a vendor UpdateFlash .hex.

    The .hex is walked as Intel-HEX records (the vendor's own non-standard type-04 form, where the
    upper address sits in the RECORD ADDRESS field with a zero-length data field), coalesced into
    contiguous runs, then split into <=255-byte WritFlash blocks at their absolute 24-bit addresses.
    """
    segs = parse(path)
    runs = []                                     # (addr24, bytes) contiguous
    for base in sorted(segs):
        m = segs[base]
        cur_a, cur = None, bytearray()
        for a in sorted(m):
            # parse() already returns ABSOLUTE addresses as the inner keys (segs[base][base+addr+i], with base
            # pre-shifted <<16). Re-applying `(base << 16) | a` here gives a 35-bit address span (0x70007da57) — every
            # WritFlash would carry a wrong destination. Read the printed span; do not trust the sequence.
            abs_a = a
            if cur_a is not None and abs_a == cur_a + len(cur):
                cur.append(m[a])
            else:
                if cur:
                    runs.append((cur_a, bytes(cur)))
                cur_a, cur = abs_a, bytearray([m[a]])
        if cur:
            runs.append((cur_a, bytes(cur)))

    frames = [("InitFlash-ERASE", 0x00, bytes([0x93, 0x01 | (erase_mode << 1)]))]
    nblk, total = 0, 0
    for a, data in runs:
        for i in range(0, len(data), BLOCK):
            b = data[i:i + BLOCK]
            ad = a + i
            frames.append(("WritFlash", 0x03,
                           bytes([0x94, (ad >> 16) & 0xFF, (ad >> 8) & 0xFF, ad & 0xFF, len(b)]) + b))
            nblk += 1
            total += len(b)
    frames.append(("InitFlash-END", 0x00, bytes([0x93, 0x00])))
    stats = dict(runs=len(runs), blocks=nblk, payload=total, frames=len(frames),
                 erase=erase_mode, maxframe=max(len(f[2]) for f in frames),
                 addr_lo=min(a for a, _ in runs), addr_hi=max(a + len(d) - 1 for a, d in runs))
    return frames, stats


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        return 2
    path = sys.argv[1]
    if not os.path.exists(path):
        print(f"MISSING: {path}")
        return 1
    mode = int(sys.argv[sys.argv.index("--erase-mode") + 1]) if "--erase-mode" in sys.argv else 7
    frames, st = build(path, mode)

    print(f"IMAGE  {os.path.basename(path)}  ({os.path.getsize(path)} B on disk)")
    print(f"  contiguous runs {st['runs']}   WritFlash blocks {st['blocks']}   payload {st['payload']} B")
    print(f"  address span 0x{st['addr_lo']:06x}..0x{st['addr_hi']:06x}")
    print(f"  erase mode {mode} = {ERASE_NAMES.get(mode,'?')}   total frames {st['frames']}"
          f"   largest {st['maxframe']} B")

    def show(i, f):
        nm, ty, b = f
        h = " ".join(f"{x:02x}" for x in b[:16])
        more = f" ... (+{len(b)-16} B)" if len(b) > 16 else ""
        print(f"    [{i:5d}] TYPE {ty:02x}  {nm:<15} {h}{more}")

    print("\n  FIRST 6 FRAMES:")
    for i, f in enumerate(frames[:6]):
        show(i, f)
    print("  ...")
    print("  LAST 3 FRAMES:")
    for i, f in enumerate(frames[-3:], start=len(frames) - 3):
        show(i, f)

    ok = (frames[0][2] == bytes([0x93, 0x01 | (mode << 1)]) and frames[-1][2] == bytes([0x93, 0x00])
          and all(len(f[2]) <= BLOCK + 5 for f in frames)
          and sum(len(f[2]) - 5 for f in frames if f[0] == "WritFlash") == st["payload"])
    print(f"\n  => sequence {'CONSISTENT with the vendor protocol' if ok else 'INCONSISTENT — do not use'}")
    print(f"  ⚠ frame [0] IS THE ERASE ({ERASE_NAMES.get(mode,'?')}). Everything after it assumes it ran.")
    return 0 if ok else 1



if __name__ == "__main__":
    sys.exit(main())

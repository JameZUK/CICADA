#!/usr/bin/env python3
"""stock_rx_detect.py — count DMR detections by a STOCK radio, from its SCTcap inbound ring.

WHAT THIS IS FOR
----------------
Turns a stock AnyTone into an AUTOMATED, COUNTABLE reference DMR receiver. Instead of a human
watching a screen and reporting "a few", a stock radio running the inbound SCT-capture patch logs every SCT->MCU inbound
packet to a wrapping SRAM ring, read back over the normal CPS protocol. A genuine reception shows up as **TYPE 0x30**
frames (`30 1b` NEW_EVENT, `30 77` call address); the MCU never sends TYPE 0x30, so it is unambiguous.

This exists because "does a real radio decode our signal, and how OFTEN" could not be answered any
other way. dsd-fme and a spectrum analyser examine the signal in isolation -- neither tests a
not a rate: a human watcher reporting "a few, but not watching properly" is exactly the
ambiguity this removes.
ambiguity this removes.

RING FORMAT (from the inbound capture-patch builder)
    magic @0x20012800 = 0xa11846aa   total @0x20012804 (monotonic)   widx @0x20012808
    ring  @0x2001280C   NREC=512 records x RECSZ=24, WRAPPING (keeps the LAST 512 packets)
    read over CPS at 0x07000000 (HOOK2 redirects flash_read 0x07000000+off -> ring)

    record: [len:1][84 a9 61][len_hi len_lo][TYPE][fid][payload...]  zero/stale padded to 24
            ^^^^^ total packet length, i.e. 3 + 2 + 1 + len

TIMING -- the constraint that makes or breaks a run
    Stock emits ~40 inbound packets/s of react-loop echo, so 512 records ~= 13 SECONDS of history.
    Read within ~10 s of the key or the reception has already been overwritten. Space keys ~18 s
    apart so the ring fully turns over and each count is INDEPENDENT.
    A 12 KB CPS read takes well under a second, so key -> wait 7 s -> read is comfortable.

USAGE
    stock_rx_detect.py <ring.bin> [ring2.bin ...]      # one file per key; prints a rate
    stock_rx_detect.py --hist <ring.bin>               # full (TYPE,fid) histogram of one ring
"""
import struct, sys, os

MAGIC = 0xa11846aa
NREC, RECSZ, HDR = 512, 24, 12
SYNC = bytes.fromhex("84a961")

# TWO LAYOUTS. The original 868 build is [magic|total|widx][512 x 24 B]. The D878 port (written because the 868 app has
# NO AES and can never judge an encrypted call) adds GUARD BANDS and a TRUNCATION COUNTER, and widens the record to 32 B
# so an 18-byte LC burst is captured WHOLE — a 3-payload-byte record cannot support a stock-vs-ours LC comparison.
# Layout: [32 B guard 0xA5][magic|total|widx|trunc][300 x 32 B][32 B guard 0x5A].
# Detected by where the magic sits, so both dumps decode with one tool.
LAYOUTS = [
    dict(name="868/24B",  gl=0,  hdr_at=0,  hdr_len=12, recsz=24, nrec=512, guards=False),
    dict(name="D878/32B", gl=32, hdr_at=32, hdr_len=16, recsz=32, nrec=300, guards=True),
]


def _layout(d):
    for L in LAYOUTS:
        if len(d) >= L["hdr_at"] + 4 and struct.unpack_from("<I", d, L["hdr_at"])[0] == MAGIC:
            return L
    return None


def parse(path):
    """Return (ok, total, widx, [(type,fid), ...]) for one ring dump — either layout."""
    d = open(path, "rb").read()
    L = _layout(d)
    if L is None:
        return False, 0, 0, []
    magic, total, widx = struct.unpack_from("<III", d, L["hdr_at"])
    trunc = struct.unpack_from("<I", d, L["hdr_at"] + 12)[0] if L["hdr_len"] >= 16 else 0
    ring = L["hdr_at"] + L["hdr_len"]
    # Note: COMPLETENESS, the whole point of the accounting: `total` is every packet the hook SAW, so anything beyond
    # the ring depth was overwritten and the tool can say so instead of guessing.
    lost = max(0, total - L["nrec"])
    if L["guards"]:
        glo = d[0:32]; ghi = d[ring + L["nrec"] * L["recsz"]: ring + L["nrec"] * L["recsz"] + 32]
        bad = (glo != b"\xa5" * 32) or (ghi != b"\x5a" * 32)
        print("  [%s] guards %s | total=%d (lost to wrap: %d) | truncated records: %d"
              % (L["name"], "INTACT" if not bad else "*** VIOLATED — stock wrote into our window, "
                 "THIS CAPTURE IS VOID ***", total, lost, trunc))
    else:
        print("  [%s] total=%d (lost to wrap: %d)" % (L["name"], total, lost))
    out = []
    for i in range(L["nrec"]):
        r = d[ring + i * L["recsz"]: ring + (i + 1) * L["recsz"]]
        if len(r) < 8 or r[1:4] != SYNC:
            continue
        out.append((r[6], r[7]))          # TYPE, fid
    return True, total, widx, out


def counts(frames):
    """TYPE-0x30 is the only unambiguous PUSH: the MCU never sends it."""
    c30 = sum(1 for t, f in frames if t == 0x30)
    c1b = sum(1 for t, f in frames if t == 0x30 and f == 0x1b)   # NEW_EVENT
    c77 = sum(1 for t, f in frames if t == 0x30 and f == 0x77)   # call address
    return c30, c1b, c77


def main(argv):
    a = argv[1:]
    if not a or a[0] in ("-h", "--help"):
        print(__doc__); return 2

    if a[0] == "--hist":
        ok, total, widx, fr = parse(a[1])
        if not ok:
            print("BAD RING (magic/size) — wrong address, or the radio is not running SCTcap"); return 1
        h = {}
        for k in fr: h[k] = h.get(k, 0) + 1
        print(f"total={total} widx={widx} parsed={len(fr)}")
        for (t, f), v in sorted(h.items(), key=lambda x: -x[1]):
            tag = "  <-- GENUINE PUSH" if t == 0x30 else ""
            print(f"   T=0x{t:02x} f=0x{f:02x}  x{v}{tag}")
        return 0

    det = tot = 0
    print("key | T30 | 0x1b | 0x77 | verdict")
    print("----+-----+------+------+---------")
    for i, path in enumerate(a, 1):
        if not os.path.exists(path):
            print(f"{i:3d} | (missing)"); continue
        ok, total, widx, fr = parse(path)
        if not ok:
            print(f"{i:3d} | (BAD RING — magic/size)"); continue
        c30, c1b, c77 = counts(fr)
        tot += 1
        hit = c30 > 0
        det += hit
        print(f"{i:3d} | {c30:3d} | {c1b:4d} | {c77:4d} | {'DETECTED' if hit else '** MISSED **'}")
    if tot:
        print(f"\nDETECTION RATE: {det}/{tot}  ({100.0*det/tot:.0f}%)")
        # Note: a miss is only meaningful if the far end actually transmitted in that window, and if the
        # read happened inside the ~13 s ring history. State it rather than let a null read as a fault.
        if det < tot:
            print("  ⚠ verify each MISS: did the TX fire, and was the read within ~10 s of the key?")
            print("    A late read or a dead key is indistinguishable from a non-detection.")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))

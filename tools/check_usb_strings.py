#!/usr/bin/env python3
"""check_usb_strings — the USB string descriptors are well-formed, and the by-id name agrees everywhere.

A USB string descriptor is `bLength, bDescriptorType, then UTF-16LE`, so the LENGTH BYTE IS PART OF THE STRING: 5 chars
is 12 bytes, 6 chars is 14. Getting it wrong does not produce a wrong name — it produces a malformed GET_DESCRIPTOR
reply, i.e. a radio that does not enumerate (and a bootloader recovery to get it back).

A name change also has to land in THREE places: usb_cdc.c (the descriptor itself), radio_id.inc.c and cmd_sys.inc.c
(both PRINT the resulting /dev/serial/by-id name to the operator). A printed name that disagrees with the descriptor
sends somebody to a symlink that does not exist.

WHAT IT CHECKS
  1. every `static const uint8_t strN[] = {...}` descriptor has bLength == its own byte count, and
     bDescriptorType == 3 (STRING);
  2. the UTF-16LE payload is well-formed (every odd byte zero — this firmware is ASCII-only);
  3. the manufacturer string (str1) matches the name printed in the by-id lines elsewhere, so the
     console cannot advertise a symlink the descriptor does not produce.

Note: str3 (iSerialNumber) is built at runtime by build_serial() from the MCU UID; only its declared
size is checkable here, which is why its initialiser is a valid 8-char fallback.
"""
import re, sys, pathlib
import os
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)

MON = pathlib.Path(fwsrc.MON)
DESC = re.compile(r"static\s+(?:const\s+)?uint8_t\s+(str\d)\s*\[[^\]]*\]\s*=\s*\{([^}]*)\}", re.S)
BYID = re.compile(r'by-id ([A-Za-z0-9]+)_D868_Monitor_')


def parse(body):
    out = []
    for tok in body.split(","):
        tok = tok.strip()
        if not tok:
            continue
        if tok.startswith("'") and tok.endswith("'") and len(tok) >= 3:
            out.append(ord(tok[1]))
        else:
            try:
                out.append(int(tok, 0))
            except ValueError:
                return None
    return out


def main():
    rc, mfr = 0, None
    src = (pathlib.Path(fwsrc.path("usb_cdc.c"))).read_text()
    for name, body in DESC.findall(src):
        b = parse(body)
        if b is None:
            print("⛔ %s: could not parse the initialiser" % name)
            rc = 1
            continue
        if b[0] != len(b):
            print("⛔ %s: bLength is %d but the descriptor is %d bytes. A USB string descriptor "
                  "carries its own length; a wrong one is a malformed GET_DESCRIPTOR reply — the "
                  "radio will not enumerate, and recovery is over the bootloader." % (name, b[0], len(b)))
            rc = 1
        if b[1] != 3:
            print("⛔ %s: bDescriptorType is %d, must be 3 (STRING)" % (name, b[1]))
            rc = 1
        if name == "str0":
            continue                      # LANGID, not text
        text, bad = "", False
        for i in range(2, len(b), 2):
            if i + 1 < len(b) and b[i + 1] != 0:
                bad = True
            text += chr(b[i])
        if bad:
            print("⛔ %s: not valid UTF-16LE ASCII (a high byte is non-zero)" % name)
            rc = 1
        if name == "str1":
            mfr = text
            print("  iManufacturer = %r (%d bytes)" % (text, b[0]))
        elif name == "str2":
            print("  iProduct      = %r (%d bytes)" % (text, b[0]))

    # the console must not advertise a by-id name the descriptor does not produce
    for f in sorted((pathlib.Path(_p) for _p in fwsrc.glob("*.inc.c"))):
        for shown in set(BYID.findall(f.read_text())):
            if mfr and shown != mfr:
                print("⛔ %s prints by-id %s_D868_Monitor_ but iManufacturer is %r — the console "
                      "would send the operator to a symlink that does not exist."
                      % (f.name, shown, mfr))
                rc = 1
    if rc == 0:
        print("check_usb_strings: OK — descriptors well-formed, by-id name consistent")
    return rc


def selftest():
    """Fault injection on the two failure modes that actually brick enumeration."""
    cases = [
        ("correct 6-char string", False, "{14,3,'C',0,'I',0,'C',0,'A',0,'D',0,'A',0}"),
        ("length left at the OLD 5-char value (the rename bug)", True,
         "{12,3,'C',0,'I',0,'C',0,'A',0,'D',0,'A',0}"),
        ("length too long", True, "{16,3,'C',0,'I',0,'C',0,'A',0,'D',0,'A',0}"),
        ("wrong bDescriptorType", True, "{14,4,'C',0,'I',0,'C',0,'A',0,'D',0,'A',0}"),
        ("high byte not zero (not UTF-16LE)", True, "{14,3,'C',1,'I',0,'C',0,'A',0,'D',0,'A',0}"),
    ]
    bad = 0
    for name, expect, body in cases:
        b = parse(body.strip("{}"))
        hit = (b[0] != len(b)) or (b[1] != 3) or any(
            b[i + 1] != 0 for i in range(2, len(b) - 1, 2))
        ok = (hit == expect)
        print("  %-52s -> %s" % (name, ("caught" if hit else "correctly allowed") if ok else
                                 ("*** FALSE POSITIVE ***" if hit else "*** NOT CAUGHT ***")))
        bad += 0 if ok else 1
    print("  %-52s -> %s" % ("the live tree passes", "clean" if main() == 0 else "*** FAILING ***"))
    print("SELFTEST %s" % ("PASSED" if not bad else "FAILED"))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(selftest() if "--selftest" in sys.argv else main())

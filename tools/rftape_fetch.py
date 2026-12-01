#!/usr/bin/env python3
"""rftape_fetch.py — pull our monitor's `rf tape` ring and write it as a binary iocap_decode.py reads.

The monitor emits the ring in exactly the layout the stock iocap patch uses, so once hex-decoded the
two firmwares' captures go through ONE decoder and can be compared directly. That symmetry is the
point: a stock-only capture says what stock does, not what we do differently.

  python3 rftape_fetch.py /dev/ttyACM0 ours.bin
  python3 rftape_fetch.py --from-text dump.txt ours.bin     # offline, from saved console output
"""
import sys, re, subprocess, os

# DERIVED, NOT HARDCODED. The ring magic has moved (a11846AD, then AE when records gained a DWT stamp, then AF when
# the ring gained GPIO, analog and PA-edge coverage). A hardcoded magic does not fail loudly when the firmware moves:
# it REFUSES every current dump with "tape never armed", which points the reader at the radio instead of at this line.
# The magic is read from the firmware source, with the older ones accepted by name so an archived
# dump still decodes — the same policy iocap_decode uses, for the same reason.
def _magics():
    import re as _re
    here = os.path.dirname(os.path.abspath(__file__))
    known = [0xA11846AF, 0xA11846AE, 0xA11846AD]          # newest first; AD predates the DWT stamp
    for c in (os.path.join(here, "..", "firmware", "monitor", "src", "radio", "rf.inc.c"),
              os.path.join(here, "rf.inc.c")):
        try:
            m = _re.search(r"^#define\s+RFTAPE_MAGIC\s+(0x[0-9A-Fa-f]+)", open(c).read(), _re.M)
            if m:
                v = int(m.group(1), 16)
                if v not in known:
                    known.insert(0, v)
                break
        except OSError:
            continue
    return known


MAGICS = [m.to_bytes(4, "little") for m in _magics()]


def hex_to_bin(text):
    body = []
    for line in text.replace('\r', '\n').split('\n'):
        t = line.strip()
        if re.fullmatch(r'[0-9a-fA-F]{8,}', t) and len(t) % 2 == 0:
            body.append(t)
    if not body:
        raise SystemExit("no hex payload found in the dump output")
    raw = bytes.fromhex("".join(body))
    if not any(m in raw for m in MAGICS):
        raise SystemExit("REFUSED: no known monitor ring magic (%s) is present. Either the tape was "
                         "never armed (`rf tape on`), or this dump is from a firmware this tool does "
                         "not know. Decoding it would be decoding noise."
                         % ", ".join("%08x" % int.from_bytes(m, "little") for m in MAGICS))
    return raw


def main():
    a = sys.argv[1:]
    if len(a) >= 3 and a[0] == "--from-text":
        raw = hex_to_bin(open(a[1], errors="replace").read()); out = a[2]
    elif len(a) >= 2:
        here = os.path.dirname(os.path.abspath(__file__))
        cli = os.path.join(here, "..", "firmware", "tools", "mon_client.py")
        # mon_client takes the command POSITIONALLY (<port> <cmd> [read_secs]); the dump is ~12 KB
        # so it needs a generous read window or the tail is silently truncated.
        r = subprocess.run(["python3", cli, a[0], "rf tape dump", "25"],
                           capture_output=True, text=True, timeout=180)
        raw = hex_to_bin(r.stdout); out = a[1]
    else:
        raise SystemExit(__doc__)
    open(out, "wb").write(raw)
    print("wrote %s (%d bytes)" % (out, len(raw)))


if __name__ == "__main__":
    main()

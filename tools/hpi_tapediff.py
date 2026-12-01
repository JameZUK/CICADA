#!/usr/bin/env python3
"""hpi_tapediff.py — capture the OUTBOUND HPI stream on a PASS and a FAIL key-down, and diff them.

WHY THIS IS THE RIGHT NEXT INSTRUMENT
  An offline analysis of the PASS and FAIL captures excludes almost everything else for the LOW-state VLC failure:
    * RF chain, PLL/VCO, deviation calibration, AT1846S — peak deviation is UNCHANGED between PASS
      and FAIL (ratio 0.97-0.98) while RMS falls ~7.5%, on both radios to within half a percent.
    * burst structure, timing, TDMA gating — syncs=28 and colour code correct in EVERY capture.
    * TX-entry priming — the deficit is FLAT across the whole ~8.5 s call (drift -0.030 / +0.008).
    * the LC CONTENT — the embedded LC decodes PERFECTLY (right TGT, right SRC) in both FAILs, and
      it carries the same LC as the header that failed.
  What is left is what the MCU actually puts on the HPI bus. This reads it directly.

HOW
  `sct tape` already records EVERY HPI byte, both directions, with microsecond deltas, below
  sct_send's pre-drain and below the frame parser. It is armed via bench.py's --pre AFTER the SCT
  boot (the boot streams a blob that would otherwise fill the 3000-record tape), so the tape covers
  TX entry and call start — where the Voice LC Header is emitted.

  Tape capacity is 3000 bytes: this is a WINDOW, not the whole call. That is sound here only because
  the fault was measured to be flat in time; it would not be sound for a transient.

  hpi_tapediff.py [--serial <id>] [--tries 12]
"""
import os as _os, sys as _sys
_sys.path.insert(0, _os.path.dirname(_os.path.abspath(__file__)))
import benchlib as _B   # radio IDs are RESOLVED, never literal — see benchlib.tx_id()/rx_id()/ref_id()
import re
import shlex
import subprocess
import sys

# The bench host and the harness directory there, from the site file (lab.host / lab.dir; benchlib reads it)
LAB, LABDIR = _B.site()["lab_host"], _B.site()["lab_dir"]
MAGIC = bytes([0x84, 0xA9, 0x61])


def opt(n, d):
    return sys.argv[sys.argv.index(n) + 1] if n in sys.argv else d


def ssh(cmd, t=1200):
    return subprocess.run(f"ssh {LAB} {shlex.quote(cmd)}", shell=True,
                          capture_output=True, text=True, timeout=t).stdout


def port_of(serial):
    return ssh("for d in /dev/ttyACM*; do udevadm info -q property -n $d 2>/dev/null "
               f"| grep -q ID_SERIAL_SHORT={serial} && echo $d; done").strip().split("\n")[0]


def parse_tape(txt):
    """-> (outbound bytes, inbound bytes, list of (idx,dt,dir,byte)). Format: `idx dt_us dir byte`."""
    recs = []
    for ln in txt.splitlines():
        m = re.match(r"\s*(\d+)\s+(\d+)\s+([OI])\s+([0-9a-fA-F]{2})\s*$", ln)
        if m:
            recs.append((int(m.group(1)), int(m.group(2)), m.group(3), int(m.group(4), 16)))
    out = bytes(r[3] for r in recs if r[2] == "O")
    inn = bytes(r[3] for r in recs if r[2] == "I")
    return out, inn, recs


def frames(buf):
    """Reassemble vendor frames: 84 A9 61 | lenHi lenLo | type | payload."""
    fr, i = [], 0
    while True:
        j = buf.find(MAGIC, i)
        if j < 0 or j + 6 > len(buf):
            break
        n = (buf[j + 3] << 8) | buf[j + 4]
        ty = buf[j + 5]
        if n > 4096:                                   # implausible length: resync past the magic
            i = j + 3
            continue
        fr.append((ty, n, buf[j + 6:j + 6 + n]))
        i = j + 6 + n
    return fr


def one_run(serial, port):
    out = ssh(f"cd {LABDIR} && toolbox run python3 bench.py tx --serial " + serial +
              " --mode ber --pre 'sct boot 0;sct tape' --lna 24 --vga 8 --skip-selftest 2>&1", t=900)
    v = re.search(r"VLC ok=(\d+) bad=(\d+)", out)
    d = re.search(r"RMS deviation\s+(\d+)", out)
    if not v or not d:
        return None, "VOID(unparsed)", None
    dev = int(d.group(1))
    if dev < 500:
        return None, f"VOID(SCT latch dev={dev})", None
    if dev > 2000:
        return None, f"VOID(DOUBLE state dev={dev}) — not the mode under study", None
    ok = int(v.group(1)) > 0
    tape = ssh(f"cd {LABDIR} && python3 mon_client.py {port} 'sct tape dump 0 3000' 90 2>&1", t=300)
    return ok, f"{'PASS' if ok else 'FAIL'} dev={dev}", tape


def main():
    serial = opt("--serial", _B.tx_id())
    tries = int(opt("--tries", "12"))
    port = port_of(serial)
    if not port:
        print(f"radio {serial} not found")
        return 1

    got = {True: None, False: None}
    for i in range(tries):
        ok, why, tape = one_run(serial, port)
        n = len(parse_tape(tape)[2]) if tape else 0
        print(f"  run {i+1}: {why}   tape records={n}", flush=True)
        if ok is not None and got[ok] is None and n:
            got[ok] = tape
        if got[True] and got[False]:
            break
    if not (got[True] and got[False]):
        print("\nINCOMPLETE — need both a PASS and a LOW-state FAIL tape.")
        return 1

    po, pi, pr = parse_tape(got[True])
    fo, fi, fr_ = parse_tape(got[False])

    # PERSIST. A summary without the tapes makes every follow-up question cost another bench run.
    # Raw first, analysis second.
    import os
    d = os.path.expanduser("~/hpi_tapes")
    os.makedirs(d, exist_ok=True)
    for tag, raw in (("pass", got[True]), ("fail", got[False])):
        with open(f"{d}/tape_{serial}_{tag}.txt", "w") as fh:
            fh.write(raw)
    print(f"\nraw tapes saved to {d}/tape_{serial}_{{pass,fail}}.txt")

    print("=" * 74)
    print(f"PASS tape: {len(pr):5d} records  {len(po):5d} outbound  {len(pi):5d} inbound")
    print(f"FAIL tape: {len(fr_):5d} records  {len(fo):5d} outbound  {len(fi):5d} inbound")

    pf, ff = frames(po), frames(fo)
    print(f"\noutbound frames: PASS {len(pf)}   FAIL {len(ff)}")
    from collections import Counter
    cp, cf = Counter(f[0] for f in pf), Counter(f[0] for f in ff)
    print(f"\n{'type':>6} {'PASS':>6} {'FAIL':>6}   (outbound frame counts by TYPE)")
    for ty in sorted(set(cp) | set(cf)):
        mark = "" if cp.get(ty, 0) == cf.get(ty, 0) else "   <== differs"
        print(f"  0x{ty:02x} {cp.get(ty,0):6d} {cf.get(ty,0):6d}{mark}")
    print("\n  ⚠ COUNTS ARE CONFOUNDED: the tape is a fixed 3000-record window over BOTH directions.")
    print(f"    This run: PASS {len(pi)} inbound vs FAIL {len(fi)} — the run with more inbound traffic")
    print("    fits FEWER outbound bytes in the same window, so a count delta may only mean the")
    print("    window ended at a different point in the call. Trust the ORDERED prefix below instead.")

    print("\nfirst 16 outbound frames, side by side (position-aligned):")
    print(f"  {'#':>3}  {'PASS':<34} {'FAIL':<34}")
    def show(x):
        return "(none)" if x is None else f"0x{x[0]:02x} len={x[1]:<3} {x[2][:10].hex(' ')}"
    firstdiff = None
    for k in range(16):
        a = pf[k] if k < len(pf) else None
        b = ff[k] if k < len(ff) else None
        mark = "" if a == b else "  <<<"
        if a != b and firstdiff is None:
            firstdiff = k
        print(f"  {k:>3}  {show(a):<34} {show(b):<34}{mark}")
    print(f"\n  first divergence at frame #{firstdiff}" if firstdiff is not None
          else "\n  no divergence in the first 16 frames")
    return 0


if __name__ == "__main__":
    sys.exit(main())

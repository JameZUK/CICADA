#!/usr/bin/env python3
"""vlc_pair.py — capture one PASS burst and one FAIL burst of the SAME build on the SAME radio.

WHY THIS EXISTS
  vlc_rate.py answers "how often". It cannot answer "why", because it keeps only three numbers per run and deletes the
  IQ. A rate run shows the failure selected by a BINARY latent state — audio_err strictly bimodal (4-25 vs 392-436 over
  20 runs, nothing between) and the RMS deviation tracking it (~90 Hz apart, per-unit offset). But one run in the "bad"
  state still produced a CRC-valid header, so the state does NOT simply delete the VLC.

  That leaves the question this tool exists to settle:

    Is the failing burst STRUCTURALLY different (no/few frame syncs => the wrong thing is emitted),
    or structurally intact with a CORRUPTED header (syncs fine, CRC-24 bad => the right thing with
    wrong bits)?

  Those point at completely different subsystems, and the rate data cannot distinguish them. A
  matched PASS/FAIL pair from one radio and one build holds everything else constant.

WHAT IT KEEPS
  * the FULL bench.py output (syncs=, calls=, ccs=, crc_err=, fec_err=, VLC ok/bad) — vlc_rate.py
    throws these away, and they are exactly the field that answers the question
  * the raw IQ (--keep), so the pair can be re-demodulated offline as often as needed

  vlc_pair.py [--serial <id>] [--tries 12] [--fail-state low|double|any]

FAILURE MODES ARE NOT INTERCHANGEABLE
  One radio fails in the LOW state (dev ~1250): 28 syncs, CC fine, payload bits corrupt. Another also produced a DOUBLE
  state (dev ~2700): 4 syncs, no CC, no VLC at all, peak deviation 4.3x the DMR outer-symbol spec — a structurally
  destroyed burst, an entirely different fault. A pair is only comparable across radios if BOTH failures are the SAME
  state, so --fail-state lets you insist on the one you are actually studying instead of taking whichever turns up.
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


def opt(n, d):
    return sys.argv[sys.argv.index(n) + 1] if n in sys.argv else d


def ssh(cmd, t=1200):
    return subprocess.run(f"ssh {LAB} {shlex.quote(cmd)}", shell=True,
                          capture_output=True, text=True, timeout=t).stdout


def main():
    serial = opt("--serial", _B.tx_id())
    tries = int(opt("--tries", "12"))
    fstate = opt("--fail-state", "any")          # low | double | any
    if fstate not in ("low", "double", "any"):
        print(f"unknown --fail-state {fstate!r}: use low, double or any")
        return 2

    stamp = ssh(f"cd {LABDIR} && for d in /dev/ttyACM*; do udevadm info -q property -n $d 2>/dev/null "
                f"| grep -q ID_SERIAL_SHORT={serial} && python3 mon_client.py $d 'id' 20; done 2>&1")
    m = re.search(r"build ([0-9a-f]{8}\*?)", stamp)
    build = m.group(1) if m else "UNKNOWN"
    if build.endswith("*") or build == "UNKNOWN":
        print(f"REFUSING: radio reports build {build!r} — a dirty or unreadable stamp cannot be traced "
              f"back to source, so any pair captured from it is worthless as evidence.")
        return 1
    print(f"radio {serial} running build {build}\n")

    want = {True: None, False: None}
    for i in range(tries):
        out = ssh(f"cd {LABDIR} && toolbox run python3 bench.py tx --serial " + serial +
                  " --mode ber --pre 'sct boot 0' --lna 24 --vga 8 --skip-selftest --keep 2>&1", t=900)
        v = re.search(r"VLC ok=(\d+) bad=(\d+)", out)
        d = re.search(r"RMS deviation\s+(\d+)", out)
        iq = re.search(r"capture kept: (\S+)", out)
        if not v or not d:
            print(f"  run {i+1}: VOID (unparsed / capture unhealthy)")
            continue
        if int(d.group(1)) < 500:
            print(f"  run {i+1}: VOID (SCT latch, dev={d.group(1)})")
            continue
        ok = int(v.group(1)) > 0
        dev = int(d.group(1))
        st = "double" if dev > 2000 else "low"
        if not ok and fstate != "any" and st != fstate:
            print(f"  run {i+1}: FAIL but {st} state (dev={dev}), wanted {fstate} — discarded")
            if iq:
                ssh(f"rm -f {iq.group(1)}")
            continue
        a = re.search(r"audio_err=(\d+)", out)
        print(f"  run {i+1}: {'PASS' if ok else 'FAIL'} dev={d.group(1)} "
              f"audio_err={a.group(1) if a else '?'} iq={iq.group(1) if iq else '(none)'}")
        if want[ok] is None and iq:
            tag = "pass" if ok else "fail"
            # .iq, NOT .cf32 — these are int8 INTERLEAVED I/Q at 4 Msps, which is how gr_demod reads them
            # (file_source(sizeof_char) + interleaved_char_to_complex). A .cf32 suffix says complex-float32, and
            # loading them as such gives noise. Older captures may carry .cf32; the BYTES are identical, so an old file
            # just needs renaming (or reading as int8 regardless of suffix).
            dst = f"{LABDIR}/vlcpair_{build}_{serial}_{tag}.iq"
            ssh(f"mv {iq.group(1)} {dst}")
            want[ok] = (dst, out)
            print(f"      -> kept as {dst}")
        elif iq:
            ssh(f"rm -f {iq.group(1)}")          # already have this outcome; do not fill the disk
        if want[True] and want[False]:
            break

    print("\n" + "=" * 74)
    for ok in (True, False):
        tag = "PASS" if ok else "FAIL"
        if not want[ok]:
            print(f"{tag}: NOT CAPTURED in {tries} tries")
            continue
        dst, out = want[ok]
        print(f"\n===== {tag}  {dst}")
        for line in out.splitlines():
            if re.search(r"syncs=|calls=|VLC |RMS deviation|ampmax|=>", line):
                print("   " + line.strip())
    if not (want[True] and want[False]):
        print("\nINCOMPLETE — a pair needs BOTH outcomes; re-run with more --tries.")
        return 1
    print("\nPair captured. Compare syncs/calls first: intact sync on the FAIL burst means the "
          "bearer is fine and the HEADER BITS are wrong; missing sync means we emit the wrong burst.")
    return 0


if __name__ == "__main__":
    sys.exit(main())

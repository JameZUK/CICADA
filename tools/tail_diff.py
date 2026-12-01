#!/usr/bin/env python3
"""tail_diff.py — do the TAIL-OF-ENTRY wire bytes differ between the two ACK regimes?

THE QUESTION
  Abandoning ACK waits gives ~1247 Hz deviation (86% of the 1449 Hz spec); honouring them gives ~3170 Hz (219%). The
  jump tracks "the tail of entry now gets waited for", where the modulator records live. So: when the firmware waits
  properly, do DIFFERENT BYTES reach the modulator, or the SAME bytes in a different order / at different times? Those
  have completely different fixes.

WHAT IT COMPARES — and why not by position
  `sct tape` is a fixed 3000-record WINDOW. The two regimes take very different wall-clock times, so
  the window covers different fractions of entry and frame COUNTS/POSITIONS are not comparable — that
  confound invalidates position-based readings (hpi_tapediff's, for one). This extracts the ORDERED SEQUENCE of the
  modulator-relevant records by FIELD ID and compares those sequences:
      0x2c MOD_GAIN      0x39 2-point mod cal      0x3d modulator config      0x12 TX deviation cal
      0x3c ANALOG_CONFIG 0x6b MISC_GAIN
  Identical sequences => the bytes are the same and the difference is TIMING/ORDER.
  Differing sequences  => the firmware is literally sending the modulator different numbers.

  tail_diff.py [--serial <id>] [--image monitor_probe.bin] [--stamp <stamp8>]
"""
import os as _os, sys as _sys
_sys.path.insert(0, _os.path.dirname(_os.path.abspath(__file__)))
import benchlib as _B   # radio IDs are RESOLVED, never literal — see benchlib.tx_id()/rx_id()/ref_id()
import re
import shlex
import subprocess
import sys
import time

# The bench host and the harness directory there, from the site file (lab.host / lab.dir; benchlib reads it)
LAB, LABDIR = _B.site()["lab_host"], _B.site()["lab_dir"]
MAGIC = bytes([0x84, 0xA9, 0x61])
MOD_FIELDS = {0x2c: "MOD_GAIN", 0x39: "2pt mod cal", 0x3d: "modulator cfg",
              0x12: "TX dev cal", 0x3c: "ANALOG_CONFIG", 0x6b: "MISC_GAIN"}


def opt(n, d):
    return sys.argv[sys.argv.index(n) + 1] if n in sys.argv else d


def ssh(cmd, t=1200):
    return subprocess.run(f"ssh {LAB} {shlex.quote(cmd)}", shell=True,
                          capture_output=True, text=True, timeout=t).stdout


def port_of(serial):
    return ssh("for d in /dev/ttyACM*; do udevadm info -q property -n $d 2>/dev/null "
               f"| grep -q ID_SERIAL_SHORT={serial} && echo $d; done").strip().split("\n")[0]


def reset_ok(port):
    """PROVE the MCU RAM was reset, not just that the stamp matches.

    The stamp check alone is VACUOUS when reflashing the SAME image: a DFU that aborts (the "NO ACK for page 0"
    failure, ~1 in 3 here) leaves the old image running with an identical stamp, and the check passes — the ABANDON arm
    then runs against a radio still carrying a 2.1 s budget from a previous experiment (dev=3182 where the baseline is
    ~1247), silently voiding the comparison.

    g_fieldpol[0x70].ack_us is 0 at boot and non-zero only if an experiment set it, so reading it
    back is a direct proof that RAM is fresh."""
    out = ssh(f"cd {LABDIR} && python3 mon_client.py {port} 'sct ackbudget' 30 2>&1", t=300)
    m = re.search(r"0x70 = (\d+) us", out)
    return (m is not None and m.group(1) == "0"), (m.group(1) if m else "?")


def reflash(image, serial, want):
    for _ in range(4):
        p = port_of(serial)
        if p:
            ssh(f"cd {LABDIR} && python3 dfu_send.py {p} {image} --install 2>&1 | tail -1", t=900)
        for _ in range(12):
            time.sleep(10)
            p = port_of(serial)
            if not p:
                continue
            out = ssh(f"cd {LABDIR} && python3 mon_client.py {p} 'id' 25 2>&1 | grep -i '^build'", t=200)
            m = re.search(r"build ([0-9a-f]{8})", out)
            if m:
                if m.group(1) == want:
                    ok, got = reset_ok(p)
                    if ok:
                        return True
                    print(f"  reflash did NOT reset RAM (0x70 ack_us={got}, expected 0) — retrying",
                          flush=True)
                    break
                break
    return False


def frames(tape_txt):
    """-> ordered [(type, payload_bytes)] of OUTBOUND frames."""
    recs = []
    for ln in tape_txt.splitlines():
        m = re.match(r"\s*(\d+)\s+(\d+)\s+([OI])\s+([0-9a-fA-F]{2})\s*$", ln)
        if m:
            recs.append((m.group(3), int(m.group(4), 16)))
    ob = bytes(b for d, b in recs if d == "O")
    out, i = [], 0
    while True:
        j = ob.find(MAGIC, i)
        if j < 0 or j + 6 > len(ob):
            break
        n = (ob[j + 3] << 8) | ob[j + 4]
        ty = ob[j + 5]
        if n > 4096:
            i = j + 3
            continue
        out.append((ty, ob[j + 6:j + 6 + n]))
        i = j + 6 + n
    return out


def modseq(frs):
    return [(ty, p[0], p.hex()) for ty, p in frs if p and p[0] in MOD_FIELDS]


def capture(serial, port, pre, tag):
    out = ssh(f"cd {LABDIR} && toolbox run python3 bench.py tx --serial " + serial +
              f" --mode ber --pre {shlex.quote(pre)} --lna 24 --vga 8 --skip-selftest 2>&1 | tail -14",
              t=1200)
    d = re.search(r"RMS deviation\s+(\d+)", out)
    tape = ssh(f"cd {LABDIR} && python3 mon_client.py {port} 'sct tape dump 0 3000' 90 2>&1", t=400)
    frs = frames(tape)
    dev = int(d.group(1)) if d else None
    print(f"  {tag:9s} dev={dev}  outbound frames={len(frs)}  modulator records={len(modseq(frs))}",
          flush=True)
    return dev, frs


def main():
    serial = opt("--serial", _B.tx_id())
    image = opt("--image", "monitor_probe.bin")
    stamp = opt("--stamp", "ba5508ad")
    if not reflash(image, serial, stamp):
        print("VOID: could not confirm the reflash")
        return 1
    port = port_of(serial)
    print(f"radio {serial} @ {port}  image {stamp}\n", flush=True)

    dev_a, fr_a = capture(serial, port, "sct boot 0;sct tape wrap", "ABANDON")
    # VALIDATE THE ABANDON ARM. It must reproduce the ~1247 Hz baseline, or the comparison is between two runs of the
    # SAME regime and proves nothing (two runs BOTH at ~3180 Hz would report "bytes identical").
    if dev_a is None or not (1150 <= dev_a <= 1350):
        print(f"\n  ⛔ VOID: the ABANDON arm read dev={dev_a}, not the ~1247 Hz baseline. The radio is")
        print("     not in the abandoned-wait regime, so there is nothing to compare against. Reset")
        print("     it (reflash + confirm `sct ackbudget` 0x70 = 0) and re-run.", flush=True)
        return 1
    # Note: `d` PREFIX = DECIMAL. parse_num defaults to HEX (R-M5), which would silently make every budget ~6.5x larger
    # than intended. 0x10 needs 524-1180 ms, so 1.5 s.
    dev_b, fr_b = capture(serial, port, "sct boot 0;sct ackbudget 10 d1500000;sct tape wrap", "HONOUR")

    a, b = modseq(fr_a), modseq(fr_b)
    print(f"\n  modulator-record sequence: ABANDON {len(a)}   HONOUR {len(b)}\n")
    print(f"  {'#':>3}  {'ABANDON':<46} {'HONOUR':<46}")
    for k in range(max(len(a), len(b))):
        x = a[k] if k < len(a) else None
        y = b[k] if k < len(b) else None
        def s(v):
            return "(none)" if v is None else f"0x{v[0]:02x} {MOD_FIELDS.get(v[1],'?')[:12]:<12} {v[2][:26]}"
        mark = "" if x == y else "   <<< DIFFERS"
        print(f"  {k:>3}  {s(x):<46} {s(y):<46}{mark}")

    # COMPARE THE COMMON PREFIX ONLY. Comparing the padded lists scores a HONOUR run's MISSING trailing records (its
    # tape window ended earlier) as "DIFFERS" and reports BYTES DIFFER from a run whose captured bytes are identical.
    # "(none)" means NOT CAPTURED, not NOT SENT.
    n = min(len(a), len(b))
    same = [x[2] for x in a[:n]] == [y[2] for y in b[:n]]
    trunc = len(a) - n, len(b) - n
    print("\n" + "=" * 78)
    if n == 0:
        # ZERO records compared is NOT a pass: a green tick from an empty comparison is a known bug class. An empty
        # comparison is VOID.
        print("  ⛔ VOID: ZERO modulator records were captured in both regimes — nothing was compared.")
        print("     `sct tape wrap` keeps the last records of the WHOLE RUN (the voice feed), not the")
        print("     end of ENTRY, so it cannot see the entry tail either. Use fill-once and accept")
        print("     that the final repeats fall outside the window, or shorten the run.")
        return 1
    if same:
        print(f"  ✅ THE MODULATOR BYTES ARE IDENTICAL over the {n} records captured in BOTH regimes.")
        if any(trunc):
            print(f"  ⚠ but {trunc[0]} ABANDON / {trunc[1]} HONOUR trailing records were NOT CAPTURED")
            print("    (fixed-size tape window). Re-run with `sct tape wrap`, which keeps the LAST")
            print("    records, to compare the tail — that is where 0x39/0x2c land.")
        print("  => we are NOT sending the modulator different numbers. The 1247 vs 3170 Hz difference")
        print("     is therefore about ORDER or TIMING — when the records land relative to the SCT's")
        print("     internal state — not about their content. Chase the sequencing, not the values.")
    else:
        print("  ⛔ THE MODULATOR BYTES DIFFER between regimes — see the <<< rows above.")
        print("  => we literally send different numbers depending on whether we waited. Find which")
        print("     record changed and why: a substitution that depends on state read back mid-entry")
        print("     is the obvious candidate.")
    print("\n  ⚠ The tape is a 3000-record WINDOW and the two regimes take very different wall-clock")
    print("    times, so a length difference alone may only mean the window ended sooner. Trust the")
    print("    ORDERED PREFIX, and treat a trailing '(none)' as 'not captured', not 'not sent'.")
    return 0


if __name__ == "__main__":
    sys.exit(main())

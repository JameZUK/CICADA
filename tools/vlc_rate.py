#!/usr/bin/env python3
"""vlc_rate.py — measure the Voice LC Header PASS RATE, with enough n to mean something.

WHY THIS EXISTS
  The VLC failure is ~50 % INTERMITTENT. Causal claims made about it on 2-3 run samples turn out
  wrong: "one radio passes consistently", "it is a per-unit hardware difference", "the complete
  baseband image fixes it", "the at1846_write guard took a radio from always-fail to intermittent".
  At a coin flip, three passes in a row happen 12 % of the time by chance alone.

  1-3-run eliminations are INVALID at 50 % intermittency (R-M3), and a written rule alone does not
  stop them. This tool exists so the rule is enforced by the harness instead of by memory.

CONTRACT
  * n >= 8 per (build, radio) cell, default 10.
  * The verdict is a PASS RATE with a 95 % Wilson interval, never a single run.
  * Two builds are compared head-to-head on the SAME radios in the SAME session.
  * A cell whose capture is unhealthy (clip / ampmax at the floor / no key) is VOID and re-run, not
    scored — VOID is never a FAIL.
  * Overlapping intervals => NOT DEMONSTRATED. Say so plainly rather than picking the nicer number.

  vlc_rate.py --builds <a.bin>[,<b.bin>] [--serials <tx>,<ref>] [--n 10]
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


def opt(n, d):
    return sys.argv[sys.argv.index(n) + 1] if n in sys.argv else d


def ssh(cmd, t=3600):
    return subprocess.run(f"ssh {LAB} {shlex.quote(cmd)}", shell=True,
                          capture_output=True, text=True, timeout=t).stdout


def wilson(k, n):
    """95 % Wilson score interval — correct for small n and for rates near 0/1, unlike normal approx."""
    if n == 0:
        return (0.0, 1.0)
    z, p = 1.96, k / n
    d = 1 + z * z / n
    c = (p + z * z / (2 * n)) / d
    h = z * ((p * (1 - p) / n + z * z / (4 * n * n)) ** 0.5) / d
    return (max(0.0, c - h), min(1.0, c + h))


def port_of(serial):
    return ssh("for d in /dev/ttyACM*; do udevadm info -q property -n $d 2>/dev/null "
               f"| grep -q ID_SERIAL_SHORT={serial} && echo $d; done").strip().split("\n")[0]


def wait_port(serial, secs=120):
    """Block until the radio's tty re-enumerates. A DFU install resets the MCU, so /dev/ttyACM* is
    GONE for a while — reading `id` during that window raises FileNotFoundError, which is what made
    every cell go VOID on the first attempt. Absence of a port is not absence of a radio."""
    end = time.time() + secs
    while time.time() < end:
        p = port_of(serial)
        if p:
            return p
        time.sleep(5)
    return ""


def flash(binname, serial, want=None, tries=3):
    """Install and VERIFY against the stamp baked into the image itself. Retries, because dfu_send
    intermittently loses the page-0 ACK — and a cell that silently kept the PREVIOUS build would be
    scored under the wrong condition, the single worst failure mode for a comparison."""
    for attempt in range(tries):
        p = wait_port(serial)
        if not p:
            continue
        if want:                                     # already there? don't reflash for nothing
            got = ssh(f"cd {LABDIR} && python3 mon_client.py {p} 'id' 20 2>&1", t=250)
            m = re.search(r"build ([0-9a-f]{8}\*?)", got)
            if m and m.group(1) == want:
                return want
        ssh(f"cd {LABDIR} && python3 mon_client.py {p} 'voice dmr stop' 8 >/dev/null 2>&1; "
            f"python3 mon_client.py {p} 'rf off' 8 >/dev/null 2>&1; true", t=200)
        time.sleep(3)
        ssh(f"cd {LABDIR} && python3 dfu_send.py {p} {binname} --install 2>&1 | tail -1", t=900)
        time.sleep(20)
        for _ in range(4):
            p = wait_port(serial) or p
            got = ssh(f"cd {LABDIR} && python3 mon_client.py {p} 'id' 20 2>&1", t=250)
            m = re.search(r"build ([0-9a-f]{8}\*?)", got)
            if m:
                if want and m.group(1) != want:
                    print(f"   (running {m.group(1)}, wanted {want})", flush=True)
                    break                            # install silently no-op'd — redo it
                return m.group(1)
            time.sleep(10)
        print(f"   (install attempt {attempt+1}/{tries} did not verify)", flush=True)
    return None


def one_run(serial):
    """-> True (pass) / False (fail) / None (VOID: unhealthy capture, never scored)."""
    out = ssh(f"cd {LABDIR} && toolbox run python3 bench.py tx --serial " + serial +
              " --mode ber --pre 'sct boot 0' --lna 24 --vga 8 --skip-selftest 2>&1 | tail -12", t=900)
    if "VOID" in out:
        return None, "VOID(capture)"
    v = re.search(r"VLC ok=(\d+) bad=(\d+)", out)
    a = re.search(r"audio_err=(\d+)", out)
    d = re.search(r"RMS deviation\s+(\d+)", out)
    if not v or not d:
        return None, "VOID(unparsed)"
    if int(d.group(1)) < 500:
        return None, "VOID(SCT latch)"
    ok = int(v.group(1)) > 0
    return ok, f"{'PASS' if ok else 'FAIL'} audio_err={a.group(1) if a else '?'} dev={d.group(1)}"


def main():
    builds = opt("--builds", "").split(",")
    serials = opt("--serials", "%s,%s" % (_B.tx_id(), _B.ref_id())).split(",")
    N = int(opt("--n", "10"))
    if not builds or not builds[0]:
        print(__doc__)
        return 2
    if N < 8:
        print(f"REFUSING: n={N} is below the contract minimum of 8 — that is how we got here.")
        return 1

    # expected stamp per binary, read from the image itself — so a silent no-op install is caught
    STAMPS = {}
    for b in builds:
        # The Makefile emits "build \0 <hash> \0 <YYYYMMDD.HHMMZ>" as separate NUL-terminated
        # strings, so split on NUL and take the lone bare-hex line. (No strings(1) on the lab host.)
        o = ssh(f"cd {LABDIR} && LC_ALL=C tr '\\0' '\\n' < " + b +
                " | grep -xE '[0-9a-f]{8}[*]?' | head -1")
        m = re.search(r"([0-9a-f]{8}\*?)", o)
        STAMPS[b] = m.group(1) if m else None
        print(f"  {b} expects build {STAMPS[b]}")

    results = {}
    for b in builds:
        for s in serials:
            stamp = flash(b, s, want=STAMPS.get(b))
            print(f"\n=== {b} -> {s}   flashed build {stamp}", flush=True)
            if not stamp:
                print("   VOID: flash unverified, skipping cell")
                continue
            k = n = voids = 0
            while n < N and voids < N:
                ok, why = one_run(s)
                if ok is None:
                    voids += 1
                    print(f"   [void] {why}", flush=True)
                    continue
                n += 1
                k += ok
                print(f"   {n:2d}/{N}  {why}", flush=True)
            lo, hi = wilson(k, n)
            results[(stamp, s)] = (k, n, lo, hi)
            print(f"   => {k}/{n} pass = {100*k/max(n,1):.0f}%  95% CI [{100*lo:.0f}, {100*hi:.0f}]%",
                  flush=True)

    print("\n" + "=" * 74)
    print("PASS RATES (95 % Wilson)")
    for (stamp, s), (k, n, lo, hi) in results.items():
        print(f"  build {stamp}  {s}   {k:2d}/{n}  {100*k/max(n,1):3.0f}%   [{100*lo:3.0f}, {100*hi:3.0f}]%")
    ivs = list(results.values())
    if len(ivs) >= 2:
        overlap = not (max(i[2] for i in ivs) > min(i[3] for i in ivs))
        print("\n  => " + ("intervals OVERLAP — NO DEMONSTRATED DIFFERENCE between conditions"
                           if overlap else
                           "intervals are DISJOINT — a real difference between conditions"))
    return 0


if __name__ == "__main__":
    sys.exit(main())

#!/usr/bin/env python3
"""hrf_couple.py — does HackRF TX reach the receiver, and at what TX gain?

Coupling is reciprocal: the HackRF RECEIVES this radio's transmissions, so a path exists. But the levels are very
different (radio TX ~+30 dBm, HackRF TX ~0..+10 dBm at 440 MHz), so the only question that matters is whether the
resulting level at the radio lands in a useful range.

Target: reproduce what STOCK's transmissions produce at this receiver — RSSI floor 0x23 rising to peak 0x6d. If a
HackRF gain lands in that band, a replay is level-comparable to a hand-keyed reference and the two are directly
comparable.

CW (unmodulated) is used deliberately: a constant envelope gives a stable RSSI, so the gain->level
mapping is clean. rxwatch will correctly report "CONTINUOUS -- NOT DMR" for it; that is expected and
is not a receiver result.

  hrf_couple.py [freq_khz]
"""
import os
import re
import subprocess
import sys
import time

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "firmware", "tools"))   # mon_client.py: a checkout keeps it in firmware/tools/, the bench host beside this file
from mon_client import Mon
import benchlib as B

FREQ_KHZ = int(sys.argv[1]) if len(sys.argv) > 1 else 440000
RATE = 2_000_000
# RESOLVE BY SERIAL, NEVER BY PATH. Ports SWAP between sessions (even mid-session: a path taken for a radio can turn out
# to be the TinySA). A hardcoded path silently drives the WRONG DEVICE, and for a two-radio test that means keying the
# wrong radio. See benchlib.py.
PORT = B.radio(B.tx_id())
GAINS = [0, 8, 16, 24, 32, 40, 47]
WATCH = 4                      # seconds per rxwatch window


def cw(gain, secs):
    return subprocess.Popen(
        ["hackrf_transfer", "-c", "127", "-f", str(FREQ_KHZ * 1000), "-s", str(RATE),
         "-a", "1", "-x", str(gain), "-n", str(int(RATE * secs))],
        stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)


def parse(out):
    r = {}
    m = re.search(r"RSSI min=0x(\w\w) max=0x(\w\w)", out)
    if m:
        r["min"], r["max"] = int(m.group(1), 16), int(m.group(2), 16)
    m = re.search(r"RF-present samples=(\d+)", out)
    if m:
        r["hi"] = int(m.group(1))
    m = re.search(r"gating transitions=(\d+)", out)
    if m:
        r["trans"] = int(m.group(1))
    m = re.search(r"PUSH\(type30\)=(\d+)", out)
    if m:
        r["push"] = int(m.group(1))
    return r


m = Mon(PORT)
m.cmd("rf full", read_secs=25, idle_gap=6)
tune = m.cmd(f"rf freq {FREQ_KHZ}", read_secs=15)
print("tune:", " ".join(l.strip() for l in tune.splitlines() if "tuned" in l or "PLL" in l))
m.cmd("audio rx", read_secs=20, idle_gap=5)
sys.stdout.flush()

print(f"\n{'TX gain':>8}  {'RSSI min':>8} {'RSSI max':>8} {'lift':>5}  {'RF-samp':>7} {'trans':>5} {'push':>4}")
print("  " + "-" * 62)

base = parse(m.cmd(f"rf rxwatch {WATCH}", read_secs=25, idle_gap=12))
print(f"{'(none)':>8}  {base.get('min',0):#8x} {base.get('max',0):#8x} "
      f"{base.get('max',0)-base.get('min',0):>5} "
      f"{base.get('hi',0):>7} {base.get('trans',0):>5} {base.get('push',0):>4}")
sys.stdout.flush()

rc_note = ""
for g in GAINS:
    p = cw(g, WATCH + 4)
    time.sleep(1.0)
    r = parse(m.cmd(f"rf rxwatch {WATCH}", read_secs=25, idle_gap=12))
    try:
        o = p.communicate(timeout=25)[0]
    except subprocess.TimeoutExpired:
        p.kill()
        o = ""
    if p.returncode not in (0, None) and not rc_note:
        rc_note = f"  (hackrf rc={p.returncode}: {o.strip().splitlines()[-1] if o.strip() else ''})"
    print(f"{g:>8}  {r.get('min',0):#8x} {r.get('max',0):#8x} "
          f"{r.get('max',0)-r.get('min',0):>5} "
          f"{r.get('hi',0):>7} {r.get('trans',0):>5} {r.get('push',0):>4}")
    sys.stdout.flush()

if rc_note:
    print(rc_note)
print("\n  reference: stock's operator key-downs gave floor 0x23 -> peak 0x6d at this receiver.")
print("  pick the gain whose RSSI max lands nearest 0x6d for a level-comparable replay.")
m.close()

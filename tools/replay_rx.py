#!/usr/bin/env python3
"""replay_rx.py — transmit an EXTERNALLY-VALIDATED DMR signal from the HackRF at one of our radios.

WHY
  A DMR-RX null measured against a stimulus of this project's own making cannot tell a silent receiver from a stimulus
  that was never decodable in the first place (a transmitter emitting a bare carrier, ~180 Hz deviation, for a whole
  session; stock captures written off as "not decodable" when the file had simply been scaled off its own dead air).

  This drives the receiver with a signal that a THIRD-PARTY commercial DMR radio produced, that
  dsd-fme decodes to a real TGT/SRC, and — the part that matters — it re-verifies that decode on the
  exact file it is about to transmit, immediately before transmitting it. A null from this harness is
  a statement about the receiver and nothing else.

TWO GATES BEFORE ANY RADIO RESULT IS REPORTED
  1. `bench.selftest()` — the golden fixtures still decode, so the toolchain is trustworthy.
  2. the replay file itself decodes a CALL, at its declared IF offset.
  Fail either and the run is VOID, never a negative.

THE IF OFFSET IS NOT OPTIONAL. iqreplay.py parks the signal +250 kHz off DC so the HackRF's LO/DC
leakage (which it emits even while radiating exact zeros) lands outside the receiver's 12.5 kHz
channel, leaving a clean carrier EDGE every loop. So the LO is tuned 250 kHz BELOW the wanted centre,
and the decoder must be told the same 250 kHz or it demodulates noise.

  replay_rx.py <file.iq> [--rx <serial>] [--freq 439000] [--cc 1] [--gain 47] [--amp 1]
               [--rate 2e6] [--watch 30] [--skip-selftest]
"""
import os as _os, sys as _sys
_sys.path.insert(0, _os.path.dirname(_os.path.abspath(__file__)))
import benchlib as _B   # radio IDs are RESOLVED, never literal — see benchlib.tx_id()/rx_id()/ref_id()
import os
import re
import threading
import signal as sig
import subprocess
import sys
import time

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "firmware", "tools"))   # mon_client.py: a checkout keeps it in firmware/tools/, the bench host beside this file
import bench
from mon_client import Mon

IF_OFFSET = 250_000


def opt(n, d):
    return sys.argv[sys.argv.index(n) + 1] if n in sys.argv else d


def main():
    if len(sys.argv) < 2 or sys.argv[1].startswith("--"):
        print(__doc__)
        return 2
    path = sys.argv[1]
    rxs = opt("--rx", _B.tx_id())
    freq = int(opt("--freq", "439000"))
    cc = opt("--cc", "1")
    gain, amp = opt("--gain", "47"), opt("--amp", "1")
    rate = float(opt("--rate", "2e6"))
    watch = int(opt("--watch", "30"))

    if not os.path.exists(path):
        print(f"VOID: {path} does not exist")
        return 1
    if "--skip-selftest" not in sys.argv and not bench.selftest():
        print("\nREFUSING to run a hardware test on a broken toolchain.")
        return 1

    # ---- gate 2: the artifact that will actually be transmitted must decode a CALL ----
    print(f"\nVALIDATING THE FILE TO BE TRANSMITTED: {path}")
    st, info = bench.decode(path, rate, 7000, 4800, "-fs", "replay", IF_OFFSET)
    if st is None:
        print(f"  VOID: tooling error — {info}")
        return 1
    calls, srcs = st["calls"], st["srcs"]
    print(f"  {info}")
    print(f"  {bench.fmt(st)}")
    if not calls:
        print("  VOID: this file carries no decodable call — it cannot test a receiver.")
        return 1
    print(f"  => VALID STIMULUS (a real DMR call, SRC={srcs})")

    # ---- receiver: tune and arm with nothing radiating ----
    rxp = None
    for d in bench.sh("ls /dev/ttyACM* 2>/dev/null", t=30).split():
        if f"ID_SERIAL_SHORT={rxs}" in bench.sh(f"udevadm info -q property -n {d} 2>/dev/null", t=30):
            rxp = d
    if not rxp:
        print(f"VOID: radio {rxs} not found")
        return 1
    rx = Mon(rxp)
    stamp = "?"
    for ln in rx.cmd("id", read_secs=14).splitlines():
        g = re.search(r"build ([0-9a-f]{7,8}\*?)", ln)
        if g:
            stamp = g.group(1)
    print(f"\nRECEIVER {rxs} @ {rxp}  build {stamp}   listening on {freq} kHz  CC={cc}")
    rx.cmd("rf full", read_secs=25, idle_gap=6)
    print("  tune:", [l.strip() for l in rx.cmd(f"rf freq {freq}", read_secs=15).splitlines()
                      if "tuned" in l])
    rx.cmd("audio rx", read_secs=20, idle_gap=5)
    rx.cmd("sct boot 0", read_secs=90, idle_gap=45)
    sys.stdout.flush()

    # ---- transmit on a loop; LO 250 kHz low so the signal lands ON the wanted centre ----
    lo = freq * 1000 - IF_OFFSET
    print(f"\nHACKRF: looping {os.path.basename(path)}  LO {lo/1e6:.5f} MHz "
          f"-> signal at {freq/1000:.5f} MHz   gain -x {gain}  amp {amp}")
    def _tx():
        return subprocess.Popen(
            ["hackrf_transfer", "-t", path, "-f", str(lo), "-s", str(int(rate)),
             "-a", amp, "-x", gain, "-R", "-b", "1750000"],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    # THE LISTEN RUNS IN A THREAD AND THE TRANSMIT HAPPENS INSIDE IT. `dmr2 rx d<secs>` BLOCKS for the whole listen, so
    # starting the HackRF after it would transmit only AFTER the listen had already finished — a tool that silently
    # measures an empty window. This is the shape `_common.clean_call` uses for every two-ended bench call.
    # The evidence: `dmr2 rx` reports rx-delivered / rx-decoded — delivered VOICE frames, the same number every live
    # recipe scores, so this tool's result is directly comparable to theirs (and with the HackRF as the source and the
    # radio only receiving, there is no echo of an outbound to discount).
    box = {}
    def _listen():
        box["rx"] = rx.cmd(f"dmr2 rx d{watch}", read_secs=watch + 35, idle_gap=12) or ""
    th = threading.Thread(target=_listen, daemon=True)
    th.start()
    time.sleep(5.0)              # let dmr2's enter() finish arming before the carrier appears
    p = _tx()                    # ...and only THEN put the replay on the air
    th.join(timeout=watch + 45)
    w = box.get("rx", "")
    p.send_signal(sig.SIGINT)
    try:
        p.communicate(timeout=15)
    except subprocess.TimeoutExpired:
        p.kill()
    rx.close()

    print("\n  RECEIVER (firmware's own summary, verbatim):")
    keep = ("rx-delivered", "rx-decoded", "slot-found", "RXWATCH (latched", "RSSI timeline",
            "push timeline", "NEW_EVENT codes:", "carrier:", "=> ", "SNR (")
    shown = [l.strip() for l in w.splitlines() if any(k in l for k in keep)]
    for ln in shown:
        print("     " + ln)
    if not shown:
        print("     (no RXWATCH summary — NO RESULT, not silence)")
        return 1
    md, mdec, msl = (re.search(pat, w) for pat in
                     (r"rx-delivered=(\d+)\s+rx-decoded=", r"rx-decoded=(\d+)", r"slot-found=(\d+)"))
    if not md:
        print("     !! unparsed summary — NO RESULT, not silence")
        return 1
    fr = int(md.group(1))
    echo = 0                     # the HackRF is the source; the radio never transmits, so no echo
    push = int(msl.group(1)) if msl else 0
    ev = int(mdec.group(1)) if mdec else 0
    # An inbound frame that is an ECHO of the radio's own outbound is NOT a reception: counting raw `frames` turns an
    # echo=1 into a "receiver responded" PASS on a run where the SCT reported nothing. Only frames BEYOND the echo
    # count, plus pushes/events, are proof.
    real = fr - echo
    alive = (push > 0) or (ev > 0) or (real > 0)
    print(f"     => parsed frames={fr} echo={echo} (non-echo {real}) PUSH={push} NEW_EVENT={ev}")

    mr = re.search(r"RSSI min=0x([0-9a-f]+) max=0x([0-9a-f]+)", w)
    heard = int(mr.group(2), 16) > int(mr.group(1), 16) + 8 if mr else None
    print("\n" + "=" * 72)
    if alive:
        print(f"  PASS: the receiver RESPONDED to externally-validated DMR (SRC={srcs}).")
    elif heard is False:
        print("  VOID: the receiver never saw a carrier rise — level/frequency problem, not an RX fault.")
    else:
        print(f"  REAL NEGATIVE: a genuine third-party DMR call (SRC={srcs}) was radiated at a level")
        print("        the receiver clearly measured, and the SCT reported nothing. Receive-side fault.")
    return 0


if __name__ == "__main__":
    sys.exit(main())

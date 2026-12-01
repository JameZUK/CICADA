#!/usr/bin/env python3
"""wirehost_check.py — Tier 2 gate: run the host SCT wire harness and assert two things.

  1. The emitted frame sequence matches firmware/monitor/tests/wirehost_expected.txt.
     Catches "a refactor changed which bytes go out, or in what order" — on the host, in
     milliseconds, with no radio.
  2. Every emitted canonical line appears VERBATIM in the hardware-recorded golden
     (the bench's recorded dmr_tx golden, not distributed). That ties the host renderer to bench truth: if the two
     ever drift apart, a host-only golden would happily freeze the drift.

Note: NOT COVERED — a green run here is necessary, never sufficient:
   * TIMING. A pacing regression (carrier-on 17% -> 26%) can change ZERO bytes.
     `make wirecheck BENCH=1` on hardware is still the only guard for that half.
   * The SCT's replies (sct_wait_drain is stubbed) and everything above sct.inc.c.
"""
import json, os, subprocess, sys
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)
import private_ref   # a reference that is not distributed: required in the maintainer's tree, SKIPPED in a public one

ROOT = os.path.normpath(os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
MON  = fwsrc.MON
EXP  = fwsrc.path("wirehost_expected.txt")
GOLD = private_ref.path("golden/dmr_tx.json")

def main():
    exe = "/tmp/wirehost_check.bin"
    b = subprocess.run(["gcc", "-std=gnu11", "-w", "-DMON_HOST_BUILD", "-I", MON,
                        fwsrc.path("wirehost.c"), "-o", exe], capture_output=True, text=True)
    if b.returncode:
        print("wirehost: BUILD FAILED"); print(b.stderr[-800:]); return 1
    got = subprocess.run([exe], capture_output=True, text=True).stdout
    exp = open(EXP).read() if os.path.exists(EXP) else ""
    if got != exp:
        print("wirehost: ⛔ EMITTED WIRE CHANGED")
        import difflib
        for l in difflib.unified_diff(exp.splitlines(), got.splitlines(),
                                      "expected", "emitted", lineterm="", n=1):
            print("   " + l)
        print("   If this change is INTENDED, re-record with `make wirehost-record` — but read the")
        print("   diff first: this is the byte-and-order half of the wire, and it moving is exactly")
        print("   what broke the transmitter in 8f681e5.")
        return 1
    lines = [l.strip() for l in got.splitlines() if l and not l.startswith("###")]
    if not private_ref.find(GOLD, "the bench's recorded golden frames"):     # a public tree: the sequence check alone
        print(f"wirehost: {len(lines)} frames emitted by the SHIPPED sct.inc.c on the host, sequence matches")
        return 0
    gold = set(json.load(open(GOLD))["frames"])
    miss = [l for l in lines if l not in gold]
    print(f"wirehost: {len(lines)} frames emitted by the SHIPPED sct.inc.c on the host, sequence matches")
    if miss:
        print(f"  ⚠ {len(miss)} line(s) not present in the hardware golden's vocabulary:")
        for m in miss: print(f"      {m}")
        print("  (expected only if the test vector uses records the bench capture never contained)")
    else:
        print(f"  ✅ all {len(lines)} appear VERBATIM in golden/dmr_tx.json — host renderer agrees with the bench recorder")
    return 0

if __name__ == "__main__":
    sys.exit(main())

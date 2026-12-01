#!/usr/bin/env python3
"""check_elapsed_ms — the over-duration accumulator must not drop sub-millisecond time.

elapsed_ms_step() bounds THREE loops: the DMR TX over, the RX window, and the walkie over. The lossy form is:

    *acc += (now - *last) / CYCLES_PER_MS;   *last = now;

The integer division truncates and `*last = now` then advances past the remainder, so that time is gone. An iteration
shorter than 1 ms contributes ZERO while consuming real time — and when a CHAN_D frame is already waiting, chan_d_recv
returns immediately and the sustain loop iterates exactly that fast. Arithmetic, not opinion: 20000 iterations of 0.9 ms
is 18000 ms of real time and accumulates as 0 ms.

Consequence on hardware: the TX over runs far past hold_ms — measured "keyed ... (hold 25157 ms)" against a requested
8000 — until the PA runaway supervisor forces the transmitter off (E-0501); felt as "unkeying sometimes takes a really
long time". It is a TX-SAFETY defect: the duration cap on a transmitter silently does not hold.

THE INVARIANT: *last advances by the WHOLE milliseconds consumed, never to `now`, so the remainder
carries. `--selftest` proves the gate by restoring the lossy form, and also re-runs the arithmetic.
"""
import os
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
MON = fwsrc.MON
CYC = 60000


def _fn(src):
    m = re.search(r"static inline uint32_t elapsed_ms_step\s*\([^)]*\)\s*\{", src)
    if not m:
        return None
    depth, i = 0, src.index("{", m.start())
    while i < len(src):
        if src[i] == "{":
            depth += 1
        elif src[i] == "}":
            depth -= 1
            if depth == 0:
                return src[m.start():i]
        i += 1
    return None


def check(root=MON, src=None):
    if src is None:
        p = fwsrc.path("mode_dmr.inc.c", root)
        if not os.path.exists(p):
            return []
        src = open(p, errors="replace").read()
    b = _fn(src)
    if b is None:
        return ["mode_dmr.inc.c: elapsed_ms_step() not found — re-anchor this gate, do not delete it. "
                "It is the duration cap on a transmitter."]
    if re.search(r"\*\s*last\s*=\s*now", b):
        return ["mode_dmr.inc.c: elapsed_ms_step() sets *last = now, which DISCARDS the sub-millisecond "
                "remainder. Sub-ms iterations then contribute zero and the TX over runs past hold_ms "
                "until the PA supervisor forces it off (E-0501). *last must advance by the WHOLE "
                "milliseconds consumed."]
    if not re.search(r"\*\s*last\s*\+=", b):
        return ["mode_dmr.inc.c: elapsed_ms_step() no longer advances *last by whole milliseconds — the "
                "remainder is not being carried"]
    return []


def _arith():
    def run(keep):
        last = acc = t = 0
        for _ in range(20000):
            t += 54000                      # 0.9 ms per iteration
            w = (t - last) // CYC
            acc += w
            last = last + w * CYC if keep else t
        return t // CYC, acc
    real, lossy = run(False)
    _, kept = run(True)
    print("  arithmetic: %d ms real -> lossy %d ms, carrying %d ms" % (real, lossy, kept))
    return 0 if (lossy == 0 and kept == real) else 1


def selftest():
    bad = _arith()
    p = fwsrc.path("mode_dmr.inc.c")
    src = open(p, errors="replace").read()
    b = _fn(src)
    mutated = src.replace(b, b.replace("*last += whole * CYCLES_PER_MS", "*last = now"), 1)
    hit = check(src=mutated)
    print("  %-34s -> %s" % ("lossy form restored", "caught" if hit else "*** NOT CAUGHT ***"))
    if not hit:
        bad += 1
    errs = check()
    print("  %-34s -> %s" % ("unmutated tree", "clean" if not errs else "*** FAILS ***"))
    return 1 if (bad or errs) else 0


def main():
    if "--selftest" in sys.argv:
        return selftest()
    errs = check()
    if errs:
        print("check_elapsed_ms: FAILED — the transmitter's duration cap can under-count")
        for e in errs:
            print("    " + e)
        return 1
    print("elapsed_ms_step carries the sub-ms remainder (TX duration cap holds)")
    return 0


if __name__ == "__main__":
    sys.exit(main())

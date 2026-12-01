#!/usr/bin/env python3
"""check_tx_precondition — every DMR TX key must be preceded by an SCT state establishment.

THE RULE, and it is written in the working code's own comment:
    DMR_DRIVER.enter(&c);   /* DMR mode, RX-armed — the SCT must be in DMR first */

`tx_key` runs the TX arm table. That table assumes the SCT is already in DMR and RX-armed; it is a
DELTA, not a from-scratch setup. Key it from an arbitrary state and the arm lands on top of
something it does not expect, the un-key cannot find the arm it means to tear down, and the
transmitter stays on.

Keying without it is what leaves a transmitter stuck on: a front-panel PTT that calls tx_key with NO preceding enter()
keeps transmitting after PTT is released, with the wrong audio, RX stopped, and the PA-runaway supervisor forcing the PA
off (E-0501 in the persistent log) — while `dmr2 tx`, the path every bench run exercises, honours the precondition and
works. The difference between "works from a command" and "sticks on from a button" is this one call.

ACCEPTED ESTABLISHERS, within LOOKBACK lines above the key:
    DMR_DRIVER.enter(    — the explicit arm (what `dmr2 tx` uses)
    DMR_DRIVER.rx_run(   — returns from the armed RX state (what the walkie loop uses)
    .enter(              — a driver-generic spelling, for future mode drivers
"""
import os, re, sys
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)

HERE = os.path.dirname(os.path.abspath(__file__))
MON  = fwsrc.MON
LOOKBACK = 40          # generous: the establisher may sit above a long comment block
KEY  = re.compile(r"DMR_DRIVER\s*\.\s*tx_key\s*\(")
ESTB = re.compile(r"(?:DMR_DRIVER\s*\.\s*(?:enter|rx_run)|\.\s*enter)\s*\(")


def strip(src):
    src = re.sub(r"/\*.*?\*/", lambda m: "\n" * m.group(0).count("\n"), src, flags=re.S)
    return re.sub(r"//[^\n]*", "", src)


def main(mon=None):
    mon = mon or MON
    bad, checked = [], 0
    for fn in fwsrc.names(mon):
        if not (fn.endswith(".inc.c") or fn == "main.c"):
            continue
        lines = strip(open(fwsrc.path(fn, mon)).read()).split("\n")
        for i, ln in enumerate(lines):
            if not KEY.search(ln):
                continue
            checked += 1
            lo = max(0, i - LOOKBACK)
            if not any(ESTB.search(l) for l in lines[lo:i]):
                bad.append((fn, i + 1, ln.strip()[:60]))
    if bad:
        print("tx precondition: tx_key() with no enter()/rx_run() within %d lines above it:" % LOOKBACK)
        for fn, n, txt in bad:
            print("   %s:%d  %s" % (fn, n, txt))
        print("   The TX arm table is a DELTA on an SCT that is already in DMR and RX-armed.")
        print("   Keying from an arbitrary state leaves the transmitter ON (fault E-0501).")
        return 1
    if not checked:
        print("tx precondition: no DMR_DRIVER.tx_key() call sites found — has the driver been renamed?")
        return 1
    print("tx precondition: all %d DMR tx_key() call site(s) establish the SCT state first" % checked)
    return 0



def selftest():
    """Prove it on a COPY: a tx_key() with no state establishment above it must be caught.

    Note: THE PROBE MUST USE THE REAL CALL SHAPE. A bare `tx_key()` is correctly ignored — the gate matches
    `DMR_DRIVER.tx_key(`, the driver's key, not any function with that name — so such a probe never reaches the
    detector and reports NOT CAUGHT against a working gate. An injection has to be VALID input for the check it is
    testing.

    Note: THE CONSEQUENCE IS NOT COSMETIC. The TX arm table is a DELTA on an SCT already in DMR and RX-armed; keying
    from an arbitrary state leaves the transmitter ON (E-0501). This is one of the PA-safety gates."""
    import contextlib, io, shutil, tempfile
    d = tempfile.mkdtemp(prefix="txpre")
    bad = 0

    def quiet():
        with contextlib.redirect_stdout(io.StringIO()):
            return main(d)

    try:
        for f in fwsrc.names():
            if f.endswith((".c", ".inc.c", ".h")):
                shutil.copy(fwsrc.path(f), d)
        if quiet() != 0:
            print("  %-52s -> *** FALSE POSITIVE ***" % "unmutated copy"); bad += 1
        else:
            print("  %-52s -> clean" % "unmutated copy")

        p = os.path.join(d, "voice.inc.c")
        orig = open(p, encoding="utf-8").read()
        # a bare key with nothing establishing SCT state above it
        open(p, "w").write(orig + "\nstatic void zz_bare_key(void){ DMR_DRIVER.tx_key(&c); }\n")
        hit = quiet() != 0
        print("  %-52s -> %s" % ("DMR_DRIVER.tx_key() with no enter()/rx_run() above",
                                 "caught" if hit else "*** NOT CAUGHT ***"))
        bad += 0 if hit else 1

        # ...and the same key WITH an establishment must NOT be flagged
        open(p, "w").write(orig + "\nstatic void zz_ok_key(void)\n{\n    DMR_DRIVER.enter(&c);\n"
                                  "    DMR_DRIVER.tx_key(&c);\n}\n")
        hit = quiet() != 0
        print("  %-52s -> %s" % ("the same key WITH an enter() above it",
                                 "*** FALSE POSITIVE ***" if hit else "correctly allowed"))
        bad += 1 if hit else 0
        open(p, "w").write(orig)
    finally:
        shutil.rmtree(d, ignore_errors=True)
    print("SELFTEST %s" % ("PASSED" if not bad else "FAILED"))
    return 1 if bad else 0


if __name__ == "__main__":
    if "--selftest" in sys.argv:
        sys.exit(selftest())
    sys.exit(main())

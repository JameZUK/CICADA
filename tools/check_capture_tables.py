#!/usr/bin/env python3
"""check_capture_tables.py — EVERY VERBATIM-REPLAY TABLE MUST ANNOUNCE ITSELF.

A captured device sequence replayed verbatim is unfalsifiable code (R-S2): it cannot be reasoned about, it hides band-
and unit-specific values, and one wrong entry silently disables an entire path — and whether a table value is cause or
coincidence becomes a question at all only because the table is undecoded. The tables that announce themselves are
survivable; the ones that do not are traps.

THE INVARIANT: every known replay table carries a CAPTURE-REPLAY banner recording SOURCE, DEVICE, DECODED status,
BAND/UNIT dependence and GATE. This gate does not judge the CONTENTS (check_rxaudio_table.py does, for the table that
reaches hardware) — it only guarantees the reader is told what they are looking at, and that a new table cannot be added
silently.

Note: NOT a decode check. A banner saying "DECODED: NONE" passes. That is deliberate: the point is that
the honest status is written down, not that it is already good.

Run standalone, or as an order-only prerequisite of the monitor build.
`--selftest` proves the gate by stripping a banner from a scratch copy.
"""
import os
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
MON = fwsrc.MON
# (file, table symbol). Add a row when a new replay table is introduced — that is the point.
TABLES = [
    ("audio.inc.c", "g_stock_rxaudio"),
    ("audio.inc.c", "g_codec_route"),
    ("rf.inc.c",    "g_rf_init"),
    ("rf.inc.c",    "g_rf_coef868"),
]
FIELDS = ("SOURCE", "DEVICE", "DECODED", "GATE")
BANNER = "CAPTURE-REPLAY TABLE"


def check(root=MON):
    errs = []
    for fname, sym in TABLES:
        path = fwsrc.path(fname, root)
        if not os.path.exists(path):
            errs.append("%s: missing (expected to hold %s)" % (fname, sym))
            continue
        src = open(path, encoding="utf-8", errors="replace").read()
        m = re.search(r"^\s*static\s+const\s+\w+\s+%s\s*\[" % re.escape(sym), src, re.M)
        if not m:
            errs.append("%s: table %s not found — if it was renamed or removed, update TABLES here "
                        "in the SAME change (a stale gate is worse than none)." % (fname, sym))
            continue
        # Look back to the previous top-level declaration, not a fixed char count: a banner is allowed to be as long as
        # the decode needs, and a fixed window silently starts failing the moment someone documents a table properly.
        head = src[:m.start()]
        prev = [x.start() for x in re.finditer(r"^static\s", head, re.M)]
        head = head[prev[-1]:] if prev else head
        if BANNER not in head:
            errs.append("%s: %s has NO '%s' banner. A verbatim replay must state SOURCE / DEVICE / "
                        "DECODED / BAND-UNIT / GATE so a reader knows what they are trusting."
                        % (fname, sym, BANNER))
            continue
        missing = [f for f in FIELDS if (f + " ") not in head and (f + ":") not in head]
        if missing:
            errs.append("%s: %s banner is missing field(s): %s"
                        % (fname, sym, ", ".join(missing)))
    return errs


def _selftest():
    import shutil, tempfile
    d = tempfile.mkdtemp()
    ok = True
    try:
        for f in fwsrc.names():
            if f.endswith((".c", ".h")):
                shutil.copy(fwsrc.path(f), d)
        p = os.path.join(d, "rf.inc.c")
        s = open(p, encoding="utf-8", errors="replace").read()
        # strip the banner above g_rf_coef868 only
        m = re.search(r"/\* ══ CAPTURE-REPLAY TABLE.*?\*/\s*(?=static const uint16_t g_rf_coef868)",
                      s, re.S)
        if not m:
            print("  ?? could not locate a banner to strip — selftest inconclusive")
            return False
        open(p, "w").write(s[:m.start()] + s[m.end():])
        if check(d):
            print("  ✓ gate FIRES when a banner is stripped")
        else:
            print("  ✗ gate MISSED a stripped banner")
            ok = False
    finally:
        shutil.rmtree(d, ignore_errors=True)
    return ok


if __name__ == "__main__":
    if "--selftest" in sys.argv:
        print("check_capture_tables selftest:")
        sys.exit(0 if _selftest() else 1)
    problems = check()
    if problems:
        print("capture-table gate: %d PROBLEM(S)\n" % len(problems))
        for e in problems:
            print("  ✗ " + e)
        sys.exit(1)
    print("capture-table gate: %d replay table(s), all announcing SOURCE/DEVICE/DECODED/GATE"
          % len(TABLES))

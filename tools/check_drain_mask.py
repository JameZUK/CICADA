#!/usr/bin/env python3
"""check_drain_mask — sct_wait_drain() returns a BITMASK; it may not be tested as a boolean.

sct_wait_drain() returns
    bit0 = the SCT REPLIED (ready)      bit1 = a REAL NAK (0x17, errcode not in {0, 0x01, 0x0A})
Tested with `== 0`, it demands that the SCT NEITHER REPLY NOR NAK: success then requires SILENCE, which is the one
outcome this codebase treats as serious everywhere else (g_sct_silent), and the healthy case (SCT answers, no NAK,
mask == 1) is scored a FAILURE.

Measured on hardware: with that test every control burst was judged rejected, ctlb_tx_one() aborted after the FIRST
burst, ctlb_tx_message() returned 0 at an exit with no counter, and `plan push` reported "push FAILED (no seed, or the
burst path refused)" — blaming a seed that was fine — so the over-the-air band-plan sync never worked. Both readings
look plausible: `== 0` is an ordinary "no error" idiom, and the bug is invisible unless you know the return is a mask.
The counters exposed it — ctlb naks +1 while the SCT's own sct-naks stayed 0 with last-ec=0x00.

WHAT IT CHECKS. A call to sct_wait_drain() may be:
  · a bare statement          sct_wait_drain(...);            (result deliberately ignored)
  · assigned                  r = sct_wait_drain(...);        (masked later, or stored for a report)
  · combined with a bitmask   (sct_wait_drain(...) & 2u) == 0
It may NOT be compared with == / != or used directly as a condition WITHOUT a `&`, because both
readings of such a test are wrong in one direction or the other:
    mask == 0   passes only on SILENCE            (the bug this gate was written for)
    mask != 0   passes a NAK whenever bit0 is set (the same mistake, mirrored)

Exit 0 clean, 1 on a violation. `--selftest` proves it catches both directions and allows the rest.
"""
import os
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))   # the repository: tools/ sits at its root
REPO = ROOT
SRC = fwsrc.MON
FN = "sct_wait_drain"


def _strip_comments(src):
    src = re.sub(r"/\*.*?\*/", lambda m: "\n" * m.group(0).count("\n"), src, flags=re.S)
    return re.sub(r"//[^\n]*", "", src)


def _call_end(src, start):
    """Index just past the matching ')' of the call beginning at `start`."""
    i = src.index("(", start)
    depth = 0
    while i < len(src):
        if src[i] == "(":
            depth += 1
        elif src[i] == ")":
            depth -= 1
            if depth == 0:
                return i + 1
        i += 1
    return -1


def scan(path):
    bad = []
    try:
        raw = open(path, encoding="utf-8", errors="replace").read()
    except Exception:
        return bad
    src = _strip_comments(raw)
    for m in re.finditer(r"\b%s\w*\s*\(" % FN, src):
        # skip the definition itself
        line_start = src.rfind("\n", 0, m.start()) + 1
        if re.match(r"\s*static\s", src[line_start:m.start()]):
            continue
        end = _call_end(src, m.start())
        if end < 0:
            continue
        after = src[end:end + 40]
        before = src[line_start:m.start()]
        cmp_m = re.match(r"\s*(==|!=)", after)
        if cmp_m and "&" not in after[:cmp_m.start()]:
            lineno = src.count("\n", 0, m.start()) + 1
            bad.append((path, lineno, "compared with %s and no bitmask" % cmp_m.group(1)))
            continue
        # used directly as a condition: if(...) / while(...) / return ...;  with no '&' anywhere
        # ⓘ PURE PROPAGATION IS ALLOWED: `return sct_wait_drain(...);` hands the mask STRAIGHT UP,
        #   losing nothing, and is how sct_wait_drain() itself wraps sct_wait_drain_f(). Flagging it
        #   would fire on the definition and on sq_cr_pulse() (whose result all four callers ignore)
        #   — noise, and a gate that cries wolf gets switched off. Only a COMPARISON or a BOOLEAN use
        #   collapses the two bits into one answer, and that is the defect.
        if re.match(r"\s*;", after) and re.match(r"\s*return\s*$", before):
            continue
        if re.search(r"\b(if|while)\s*\(\s*$", before) or re.match(r"\s*return\s*$", before):
            # Note: `after` here begins with the ENCLOSING if's ')', not the call's — the call's own paren was already
            # consumed by _call_end(). Treating that ')' as "fine" would allow the very shape this exists to catch:
            # `if (sct_wait_drain(...))`. Only a following '&' makes it a masked test.
            if not re.match(r"\s*&", after) and "&" not in before:
                lineno = src.count("\n", 0, m.start()) + 1
                bad.append((path, lineno, "used as a boolean condition without a bitmask"))
    return bad


def walk():
    bad = []
    for dirpath, dirnames, filenames in os.walk(SRC):
        dirnames[:] = [d for d in dirnames if d != "_archive" and not d.startswith(".")]
        for fn in filenames:
            if fn.endswith((".c", ".h")):
                bad += scan(os.path.join(dirpath, fn))
    return bad


def selftest():
    import tempfile
    cases = [
        ('int f(void){ return sct_wait_drain("t", 1, 16, 0) == 0; }\n',
         True, "THE REAL BUG: == 0 (success only on SILENCE)"),
        ('int f(void){ return sct_wait_drain("t", 1, 16, 0) != 0; }\n',
         True, "the mirrored mistake: != 0 (passes a NAK when bit0 set)"),
        ('int f(void){ return (sct_wait_drain("t", 1, 16, 0) & 2u) == 0u; }\n',
         False, "masked test is CORRECT"),
        ('void f(void){ sct_wait_drain("t", 1, 16, 0); }\n',
         False, "bare statement, result ignored — allowed"),
        ('void f(void){ int r = sct_wait_drain("t", 1, 16, 0); (void)r; }\n',
         False, "assigned — allowed"),
        ('void f(void){ if (sct_wait_drain("t", 1, 16, 0)) g(); }\n',
         True, "used directly as a condition, no mask"),
        ('void f(void){ if (sct_wait_drain("t", 1, 16, 0) & 2u) g(); }\n',
         False, "condition WITH a mask — allowed"),
        ('void f(void){ int sdr = sct_wait_drain("codec", 1, 8, 1); if (sdr & 2) g(); }\n',
         False, "the audio.inc.c idiom — allowed"),
        ('static int w(const char *t){ return sct_wait_drain_f(t, 1, 16, 0, 0); }\n',
         False, "PURE PROPAGATION — hands the mask up unchanged, allowed"),
        ('static int p(const char *t){ sct_send(5,0,0); return sct_wait_drain(t, 1, 8, 0); }\n',
         False, "propagation from a helper — allowed (sq_cr_pulse's shape)"),
    ]
    ok = 0
    for src, must_fail, label in cases:
        with tempfile.NamedTemporaryFile("w", suffix=".c", delete=False) as f:
            f.write(src)
            p = f.name
        bad = scan(p)
        os.unlink(p)
        if bool(bad) == must_fail:
            ok += 1
        else:
            print("  SELFTEST FAIL: %s — expected %s, got %s"
                  % (label, "violation" if must_fail else "clean", bad or "clean"))
    print("check_drain_mask selftest: %d/%d" % (ok, len(cases)))
    return 0 if ok == len(cases) else 1


def main():
    if "--selftest" in sys.argv:
        return selftest()
    bad = walk()
    if bad:
        print("check_drain_mask: FAIL — %d boolean test(s) on a BITMASK return" % len(bad))
        for p, ln, why in sorted(bad):
            print("  %s:%d  %s" % (os.path.relpath(p, REPO), ln, why))
        print("\n  sct_wait_drain returns bit0=REPLIED, bit1=REAL NAK. Test the bit you mean:")
        print("    success (stock-shaped) = (sct_wait_drain(...) & 2u) == 0u   — fail only on a NAK")
        return 1
    print("check_drain_mask: OK — every sct_wait_drain result is masked, assigned or ignored")
    return 0


if __name__ == "__main__":
    sys.exit(main())

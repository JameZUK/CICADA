"""check_readme_fresh — the root README must not fall behind the firmware it describes.

The README is updated WITH the progress, as part of the work that made it (R-D4). This gate is the "a comment is not a
guard" half of that rule: a README months stale tells anyone arriving at the repo about a far less capable project than
the one that exists, and nothing else would say so.

HOW IT DECIDES. It compares the README's `<!-- status-reviewed: YYYY-MM-DD -->` stamp against the
date of the most recent commit that touched `firmware/`. Keying on the FIRMWARE's own progress
rather than on wall-clock means a dormant repo never nags, while active development cannot silently
outrun its own front page. The allowance is deliberately generous — this is about months of drift,
not days.

Note: WHAT IT CANNOT CHECK. It cannot tell whether the status text is TRUE, only whether anyone has
re-read it lately. Bumping the date without re-reading the status against reality defeats it
entirely, and the gate has no way to know. The rule (R-D4) carries the substance: the status
section must separate what is MEASURED ON HARDWARE from what is host-tested-only from what is
openly broken, and a capability with no bench evidence does not appear under "working".

Order-only prerequisite of `make` (target: readmecheck).
"""
import datetime
import os
import re
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, ".."))
README = os.path.join(ROOT, "README.md")
ALLOWANCE_DAYS = 21


def main():
    if not os.path.exists(README):
        print("check_readme_fresh FAILED: no README.md at the repo root")
        return 1
    text = open(README, encoding="utf-8", errors="replace").read()

    m = re.search(r'<!--\s*status-reviewed:\s*(\d{4})-(\d{2})-(\d{2})\s*-->', text)
    if not m:
        print("check_readme_fresh FAILED: README.md has no `<!-- status-reviewed: YYYY-MM-DD -->` "
              "stamp. Add one after re-reading the status section against reality — that stamp is "
              "what this gate keys on.")
        return 1
    try:
        stamp = datetime.date(int(m.group(1)), int(m.group(2)), int(m.group(3)))
    except ValueError:
        print("check_readme_fresh FAILED: status-reviewed stamp '%s' is not a real date"
              % m.group(0))
        return 1

    try:
        out = subprocess.run(["git", "-C", ROOT, "log", "-1", "--format=%cs", "--", "firmware"],
                             capture_output=True, text=True, timeout=30)
    except (OSError, subprocess.SubprocessError):
        print("check_readme_fresh: SKIPPED — git not usable here (source tarball?); "
              "stamp is %s" % stamp)
        return 0
    if out.returncode != 0 or not out.stdout.strip():
        print("check_readme_fresh: SKIPPED — no git history for firmware/; stamp is %s" % stamp)
        return 0
    try:
        y, mo, d = out.stdout.strip().split("-")
        fw = datetime.date(int(y), int(mo), int(d))
    except ValueError:
        print("check_readme_fresh: SKIPPED — could not parse the firmware commit date %r"
              % out.stdout.strip())
        return 0

    return drift_verdict(stamp, fw)


def drift_verdict(stamp, fw):
    """Has the firmware moved on further past the last README review than the allowance permits?

    SPLIT OUT SO IT CAN BE PROVEN. This is the gate's ACTUAL check — the stamp parsing above is only its input — and it
    needs `git log` over firmware/, which the fault-injection mirror does not have (it is not a git repo), so in the
    mirror the whole branch SKIPS and returns 0 and a mutation aimed at it could not fire. As pure date arithmetic it is
    testable directly.
    """
    drift = (fw - stamp).days
    if drift > ALLOWANCE_DAYS:
        print("check_readme_fresh FAILED:")
        print("   README status-reviewed: %s" % stamp)
        print("   newest firmware commit: %s  (%d days later)" % (fw, drift))
        print("   The firmware has moved on %d days past the last README review, over the %d-day"
              % (drift, ALLOWANCE_DAYS))
        print("   allowance. Re-read the status section against what is actually true — separating")
        print("   MEASURED ON HARDWARE from host-tested-only from openly broken — then update the")
        print("   `<!-- status-reviewed: -->` stamp (R-D4): the")
        print("   README is the project's front door and is updated WITH the progress.")
        return 1

    print("check_readme_fresh: PASS — reviewed %s, newest firmware commit %s (%d day(s), allowance %d)"
          % (stamp, fw, drift, ALLOWANCE_DAYS))
    return 0




def selftest():
    """Fault injection: the stamp parsing via the shared harness, the drift verdict directly."""
    import gateproof, datetime, io, contextlib
    bad = 0

    # ── the STAMP half: mutate README.md in a mirrored tree and run the whole gate ──────────────
    bad += gateproof.prove(__file__, [
        ("the stamp removed entirely", "../../README.md",
         "<!-- status-reviewed:", "<!-- status-not-reviewed:"),
        ("a stamp that is not a real date", "../../README.md",
         "<!-- status-reviewed:", "<!-- status-reviewed: 2026-02-31 --><!-- old:"),
    ], verdict=False)

    # ── the DRIFT half: called directly, because the mirror has no git history for it to read ───
    #    (the check that catches a README stamp months behind the firmware)
    ref = datetime.date(2026, 9, 7)
    cases = [("firmware %d days past the stamp (allowance %d)" % (ALLOWANCE_DAYS + 40, ALLOWANCE_DAYS),
              ALLOWANCE_DAYS + 40, 1),
             ("...exactly ON the allowance", ALLOWANCE_DAYS, 0),
             ("...one day OVER it", ALLOWANCE_DAYS + 1, 1),
             ("...a README reviewed AFTER the last commit", -3, 0)]
    for name, days, want in cases:
        with contextlib.redirect_stdout(io.StringIO()):
            got = drift_verdict(ref, ref + datetime.timedelta(days=days))
        ok = (got == want)
        print("  %-54s -> %s" % (name, "correct (%s)" % ("fails" if want else "passes")
                                 if ok else "*** WRONG: returned %d, wanted %d ***" % (got, want)))
        if not ok:
            bad += 1

    print("SELFTEST %s" % ("PASSED" if not bad else "FAILED"))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(selftest() if "--selftest" in sys.argv else main())

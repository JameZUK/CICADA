#!/usr/bin/env python3
"""check_pa7_gate — PA7 (the audio-active enable) may only be FORCED HIGH from a declared site.

Stock drives its audio-active gate FROM THE CARRIER and is silent at idle because the amp is off until NEW_EVENT 0x0c.
The firmware's equivalent is stock_indicator_update(), driven by the squelch poll, and a site that forces PA7 high
overrides it. The two such overrides this gate exists to keep out:
    rf.inc.c   rf_tx_off()          pin_pa7_audio(1)   after EVERY transmission
    audio.inc.c usb_audio_route()   pin_pa7_audio(1)   on USB UNPLUG  <- the EAR-TEST configuration
With PA7 stuck high the audio path is open at idle, the mic path is audible, and the only remaining gate is the codec
HPL — so a "mute HPL at entry" appears to fix a sidetone it is actually masking.

A forced-high PA7 cannot be caught by any counter and is invisible on the SCT wire (it is an MCU
GPIO). It is only findable by reading, which is how it survived. So: freeze the set.
"""
import re, sys, pathlib
import os
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)

MON = pathlib.Path(fwsrc.MON)
# function -> why it is allowed to force the audio gate open
ALLOWED = {
    "audio_boot_seq":  "boot bring-up, one-shot; the squelch poll re-closes it within ~100 ms",
    "analog_rx_entry": "analog FM RX entry — the analog path wants audio up; the poll then gates it",
    "cmd_audio_inner": "console diagnostics incl. `audio sq off`, an explicit operator override",
}
# Note: must NOT match a forward DECLARATION (`static void f(void);`): one poisons the ownership tracking and
# mis-attributes a site hundreds of lines later. Require that the line does not end the statement with `;`.
FN = re.compile(r"^static\s+[\w \*]+?(\w+)\s*\([^;]*$")

def main(mon=None):
    mon = mon or MON
    bad, found = [], {}
    for f in sorted(pathlib.Path(_p) for _p in fwsrc.glob("*.inc.c", mon)):
        cur = "<file>"
        for i, ln in enumerate(f.read_text().splitlines(), 1):
            m = FN.match(ln)
            if m:
                cur = m.group(1)
            st = ln.lstrip()
            if st.startswith("*") or st.startswith("//") or st.startswith("/*"):
                continue          # Note: block-comment CONTINUATION lines start with `*`; a comment that
                                  # merely MENTIONS pin_pa7_audio(1) is not a call. Caught by this gate
                                  # flagging its own explanatory comment.
            t = ln.split("/*")[0]
            if re.search(r"pin_pa7_audio\s*\(\s*1\s*\)", t):
                found.setdefault(cur, []).append("%s:%d" % (f.name, i))
    for fn, sites in sorted(found.items()):
        if fn not in ALLOWED:
            bad.append("PA7 FORCED HIGH in %s (%s) — this overrides stock_indicator_update()'s "
                       "carrier gate and opens the audio path at idle. Drive it from the carrier, or "
                       "declare it in check_pa7_gate.py with a reason." % (fn, ", ".join(sites)))
    for fn in ALLOWED:
        if fn not in found:
            bad.append("declared PA7 site %s no longer forces it high — remove it from ALLOWED "
                       "(a stale allowance hides the next one)" % fn)
    if bad:
        print("PA7 gate FAILED:")
        for b in bad:
            print("  " + b)
        return 1
    # the parenthetical is DERIVED from what the scan found, never hardcoded text: a fixed "rf_tx_off and
    # usb_audio_route are NOT among them" would keep printing the reassurance after either came back. Derive it, or
    # say nothing.
    watch = [f for f in ("rf_tx_off", "usb_audio_route") if f in found]
    note = ("REGRESSED: %s force(s) PA7 again" % ", ".join(watch)) if watch \
           else "rf_tx_off and usb_audio_route do not force it — the gate holds"
    print("PA7 gate: %d site(s) force the audio enable high, all declared (%s)"
          % (sum(len(v) for v in found.values()), note))
    return 0

def selftest():
    """Prove it: an UNDECLARED force-high is caught, a stale allowance is caught, and the same call
    named only in a COMMENT is NOT. That last case is a defect this gate actually had — it flagged
    its own explanatory comment — and a gate that fires on prose is one that gets switched off."""
    import contextlib, io, shutil, tempfile
    d = pathlib.Path(tempfile.mkdtemp(prefix="pa7"))
    bad = 0

    def quiet():
        with contextlib.redirect_stdout(io.StringIO()):
            return main(d)

    try:
        for f in (pathlib.Path(_p) for _p in fwsrc.glob("*.inc.c")):
            shutil.copy(f, d)
        if quiet() != 0:
            print("  %-52s -> *** FALSE POSITIVE ***" % "unmutated copy"); bad += 1
        else:
            print("  %-52s -> clean" % "unmutated copy")

        vp = d / "voice.inc.c"
        orig = vp.read_text()

        vp.write_text(orig + "\nstatic void zz_force(void){ pin_pa7_audio(1); }\n")
        hit = quiet() != 0
        print("  %-52s -> %s" % ("PA7 forced high from an UNDECLARED site",
                                 "caught" if hit else "*** NOT CAUGHT ***"))
        bad += 0 if hit else 1

        vp.write_text(orig + "\n/* a note mentioning pin_pa7_audio(1) and why we do not */\n")
        hit = quiet() != 0
        print("  %-52s -> %s" % ("the same call named only in a COMMENT",
                                 "*** FALSE POSITIVE ***" if hit else "correctly ignored"))
        bad += 1 if hit else 0
        vp.write_text(orig)

        ap = d / "audio.inc.c"
        a0 = ap.read_text()
        ap.write_text(a0.replace("pin_pa7_audio(1)", "pin_pa7_audio(0)"))
        hit = quiet() != 0
        print("  %-52s -> %s" % ("a DECLARED site that no longer forces it high",
                                 "caught" if hit else "*** NOT CAUGHT ***"))
        bad += 0 if hit else 1
        ap.write_text(a0)
    finally:
        shutil.rmtree(d, ignore_errors=True)
    print("SELFTEST %s" % ("PASSED" if not bad else "FAILED"))
    return 1 if bad else 0


if "--selftest" in sys.argv:
    sys.exit(selftest())
sys.exit(main())

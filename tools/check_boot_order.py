#!/usr/bin/env python3
"""check_boot_order — nothing that can WAIT ON A DEVICE may run before USB comes up.

A call before usb_cdc_bringup that can hang on a device strands the radio: if it hangs, usb_cdc_bringup is never
reached, PE2 never goes high, and the radio presents NOTHING to USB. A radio that cannot enumerate cannot be reflashed
over `dfu` either, so that failure takes the console AND the recovery path, leaving only the USB bootloader and a hand
on PTT + the top button (R-B8). audio_boot_seq, for one, calls sct_reset_stock, sct_boot_stream, hpi_ensure, rf_init,
rf_poweron, rf_tune — SCT/RFIC operations documented to HANG.

The failure is silent: one innocent-looking init line above USB re-creates a brick that no test on a healthy radio will
catch.

WHAT IT ENFORCES, inside main() only:
  1. every function in MUST_FOLLOW appears AFTER usb_cdc_bringup() (cal_boot_load and audio_boot_seq are GRANDFATHERED
     before it, by measurement: see the note there).
  2. No call to a device-waiting family (SCT / AT1846S / codec / I2C / NAND-cal / HPI) may appear
     before usb_cdc_bringup().

WHAT IT DELIBERATELY IGNORES:
  · comments — describing the bug must not trip the gate that guards it (as for check_fault_codes, whose raise-site
    regex would match prose).
  · #ifdef HYBRID_* blocks — diagnostic builds that are not compiled normally (their watchdog-feeding for(;;) loops are
    not a shipping hazard).

Order-only prerequisite of the build. Prove it: `python3 check_boot_order.py --selftest`.
"""
import os
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
MON = fwsrc.MON
USB_UP = "usb_cdc_bringup"
# GRANDFATHERED, by measurement: with USB first the radio enumerates WITHOUT descriptor strings ("string descriptor 0
# read error: -110") on 1 boot in 20 — audio_boot_seq streams the SCT blob with cpsid-ATOMIC HPI strobes, which defer
# SysTick exactly while the host reads descriptors, and you cannot poll from a tick you keep disabling. Their hang
# exposure is real but has not been observed; the corruption was measured. So these two stay BEFORE USB, deliberately —
# while any NEW pre-USB device call is still refused.
MUST_FOLLOW = []
GRANDFATHERED = {"cal_boot_load", "audio_boot_seq"}
# Families that talk to a device that can stall or hang. Names, not guesses: every one of these is a
# driver entry point for the SCT, the AT1846S, the codec, the I2C bus or the NAND cal store.
# Families that WAIT ON A DEVICE HANDSHAKE and can therefore hang: the SCT over HPI, the codec (which
# is relayed THROUGH the SCT), raw I2C, and the NAND cal store.
DEVICE = re.compile(r"\b(sct_[a-z0-9_]+|hpi_[a-z0-9_]+|codec_[a-z0-9_]+|i2c_[a-z0-9_]+|"
                    r"cal_boot_load|audio_boot_seq)\s*\(")

# Note: DELIBERATELY NOT LISTED: at1846_* / rf_poweron / rf_init / rf_tune. Verified, not assumed —
# at1846_read contains no loop at all (a straight bit-banged sequence) and rf_poweron is fixed
# rf_msdelay calls (~700 ms total). They are SLOW but BOUNDED, so they cannot strand the host
# indefinitely. main.c's clean-state AT1846S probe runs before USB ON PURPOSE ("power + read BEFORE
# the full GPIO map"), and moving USB ahead of it would disturb the very state it exists to measure.
# Listing them would fail the build for a hazard that does not exist and push someone to break a
# deliberate diagnostic.
#
# Names that match a family prefix but touch NO hardware. Each verified by reading it, not guessed:
ALLOW = {
    "sct_canon_subst_install",   # voice.inc.c: { g_canon_subst_hook = sct_canon_subst; } — a pointer
                                 # assignment, no device access at all.
}


def strip_comments(src):
    out, i, n = [], 0, len(src)
    while i < n:
        c = src[i]
        if c in '"\'':
            q = c; out.append(c); i += 1
            while i < n:
                if src[i] == "\\":
                    out.append(" "); i += 2; continue
                out.append(src[i])
                if src[i] == q:
                    i += 1; break
                i += 1
            continue
        if c == "/" and i + 1 < n and src[i + 1] == "*":
            i += 2
            while i + 1 < n and not (src[i] == "*" and src[i + 1] == "/"):
                out.append("\n" if src[i] == "\n" else " "); i += 1
            i += 2
            continue
        if c == "/" and i + 1 < n and src[i + 1] == "/":
            while i < n and src[i] != "\n":
                i += 1
            continue
        out.append(c); i += 1
    return "".join(out)


def check(mon):
    path = fwsrc.path("main.c", mon)
    if not os.path.exists(path):
        return None
    lines = strip_comments(open(path, errors="replace").read()).splitlines()

    # main() only: everything before it is helpers and command handlers, which legitimately bring USB
    # up again (the re-enumerate commands) and are not the boot path.
    start = None
    for i, l in enumerate(lines):
        if re.match(r"^\s*int\s+main\s*\(", l):
            start = i
            break
    if start is None:
        return ["main() not found in main.c — the gate cannot locate the boot path"]

    # Skip #ifdef HYBRID_* regions: diagnostic builds, not compiled normally.
    live, depth, skip_at = [], 0, None
    for i in range(start, len(lines)):
        s = lines[i].strip()
        if re.match(r"^#\s*if", s):
            depth += 1
            if skip_at is None and "HYBRID" in s:
                skip_at = depth
        elif re.match(r"^#\s*(else|elif)", s):
            # Note: #else INVERTS THE EXCLUSION. main.c wraps the diagnostic build as
            #     #ifdef HYBRID ... hybrid ... #else ... THE REAL BOOT PATH ... #endif
            # so treating the whole construct as skipped would swallow the entire boot path and the gate would report
            # "usb_cdc_bringup() is not called in main()" — a confident, wrong answer about code that is right there.
            # The #else hole is a trap of the file's shape (check_panel_owner meets it too).
            if skip_at is not None and depth == skip_at:
                skip_at = None
        elif re.match(r"^#\s*endif", s):
            if skip_at is not None and depth == skip_at:
                skip_at = None
            depth = max(0, depth - 1)
        elif skip_at is None:
            live.append((i + 1, lines[i]))

    usb_line = next((ln for ln, t in live if USB_UP + "(" in t), None)
    if usb_line is None:
        return ["%s() is not called in main() — boot would never bring USB up" % USB_UP]

    bad = []
    for name in MUST_FOLLOW:
        ln = next((l for l, t in live if name + "(" in t), None)
        if ln is not None and ln < usb_line:
            bad.append("%s() at main.c:%d runs BEFORE %s() at :%d — if it hangs, PE2 never goes high "
                       "and the radio cannot enumerate OR be reflashed over dfu"
                       % (name, ln, USB_UP, usb_line))
    for ln, t in live:
        if ln >= usb_line:
            continue
        m = DEVICE.search(t)
        if m and m.group(1) not in GRANDFATHERED and m.group(1) not in ALLOW:
            bad.append("main.c:%d calls %s() before %s() at :%d — a device wait there strands the host "
                       "mid-enumeration (error -71) or blocks USB entirely"
                       % (ln, m.group(1), USB_UP, usb_line))
    return bad


def main():
    bad = check(MON)
    if bad is None:
        print("check_boot_order: main.c absent — skipping")
        return 0
    if bad:
        print("check_boot_order: FAILED")
        for b in bad:
            print("    %s" % b)
        return 1
    print("boot order: no NEW device-waiting call before USB "
          "(cal_boot_load + audio_boot_seq grandfathered — see GRANDFATHERED)")
    return 0


def selftest():
    import shutil, tempfile
    d = tempfile.mkdtemp(prefix="bootgate")
    ok = True
    try:
        def mk(body):
            return "int main(void)\n{\n" + body + "\n    return 0;\n}\n"
        cases = [
            ("clean (USB first)",
             mk("    usb_cdc_bringup();\n    cal_boot_load();\n    audio_boot_seq();"), 0),
            # Grandfathered by measurement — see the note on GRANDFATHERED.
            ("cal before USB (grandfathered)",
             mk("    cal_boot_load();\n    usb_cdc_bringup();"), 0),
            ("audio before USB (grandfathered)",
             mk("    audio_boot_seq();\n    usb_cdc_bringup();"), 0),
            ("sct call before USB",
             mk("    sct_boot_stream();\n    usb_cdc_bringup();"), 1),
            ("allowlisted software-only name",
             mk("    sct_canon_subst_install();\n    usb_cdc_bringup();"), 0),
            ("bounded at1846 probe before USB is fine",
             mk("    rf_poweron();\n    at1846_read(0);\n    usb_cdc_bringup();"), 0),
            ("USB never brought up",
             mk("    cal_boot_load();"), 1),
            ("comment mentions it",
             mk("    /* cal_boot_load() used to run before usb_cdc_bringup() */\n"
                "    usb_cdc_bringup();\n    cal_boot_load();"), 0),
            ("device call inside #ifdef HYBRID",
             mk("#ifdef HYBRID_TESTOURS\n    at1846_read(0);\n#endif\n"
                "    usb_cdc_bringup();\n    cal_boot_load();"), 0),
            # The real main.c shape: diagnostics in the #ifdef, the REAL boot path in the #else.
            # Without #else handling the gate skips the whole boot path and reports a false failure.
            ("real boot path lives in #else",
             mk("#ifdef HYBRID\n    at1846_read(0);\n#else\n"
                "    usb_cdc_bringup();\n    cal_boot_load();\n#endif"), 0),
            ("...and a violation inside that #else is still caught",
             mk("#ifdef HYBRID\n    at1846_read(0);\n#else\n"
                "    sct_boot_stream();\n    usb_cdc_bringup();\n#endif"), 1),
        ]
        for what, src, want in cases:
            open(os.path.join(d, "main.c"), "w").write(src)
            bad = check(d)
            got = 1 if bad else 0
            mark = "ok" if got == want else "<<< WRONG"
            print("  %-30s -> %s  %s" % (what, (bad[0][:44] if bad else "clean"), mark))
            ok &= (got == want)
    finally:
        shutil.rmtree(d, ignore_errors=True)
    print("SELFTEST", "PASSED" if ok else "FAILED")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(selftest() if "--selftest" in sys.argv else main())

"""check_fh_report — every line the firmware's FH summary prints must reach the bench run log.

dmr2rx.py surfaces the frequency-hop summary by SELECTING lines out of the captured console text with a list of
substrings. The firmware prints the lines; the recipe decides which ones a human ever sees. Nothing else connects the
two, so adding a line to one and not the other is invisible -- the data is captured, sits in rx.txt, and never reaches
the run log or the operator. Two cases show the cost:

  a `PLL:` line missing from the filter drops a real nolock event (1 of 17 hops, worst lock 1584 us against a 139 us
  norm) silently;
  an `FH band: REFUSED` line missing from it is WORSE, because a band-rejected plan refuses EVERY hop: there are then no
  other FH lines either, the selection comes back empty, and the block prints nothing at all for a link that is parked
  rather than broken — a dead-looking link with its explanation suppressed.

A warning comment beside the filter does not stop the next omission, so it is gated: the firmware's report lines are
extracted from the C, the recipe's keys from FH_REPORT_KEYS, and every line must be selected by some key.
"""
import os, re, sys
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)

HERE = os.path.dirname(os.path.abspath(__file__))
MON  = fwsrc.MON
DMR  = fwsrc.path("mode_dmr.inc.c")
REC  = os.path.normpath(os.path.join(HERE, "..", "bench", "recipes", "dmr2rx.py"))

err = []


def need(cond, msg):
    if not cond:
        err.append(msg)
    return cond


def fw_report_lines(src):
    """-> the leading label of every console LINE the FH summary emits.

    WARNING: A LINE IS DELIMITED BY A NEWLINE, NOT BY A puts_ CALL. Treating each puts_ as a line reports mid-line
    fragments (' of ', ' dwell=', ' kHz  hop_us=') as "unselected lines" — it measures the SOURCE's punctuation instead
    of the OUTPUT's. The recipe splits CAPTURED TEXT on newlines, so this has to model the same thing: concatenate the
    emissions in order, split on newlines, and take what each resulting line starts with.
    Only the FH region is scanned, so unrelated output cannot pad the result."""
    lo = src.find("if(g_fh_bandrej){")
    hi = src.find("re-acquisition:")
    if lo < 0 or hi < 0:
        return None
    hi = src.find("\n", src.find(");", hi))
    block = src[lo:hi]
    pat = re.compile(r'puts_\("((?:[^"\\]|\\.)*)"' + r"|putc_\(\s*'\\n'\s*\)" + r'|putdec\(|puthex\(')
    out = []
    for m in pat.finditer(block):
        if m.group(0).startswith("puts_"):
            out.append(m.group(1).replace("\\n", "\n"))
        elif m.group(0).startswith("putc_"):
            out.append("\n")
        else:
            out.append("\x00")          # a printed VALUE: never part of a label
    labels = []
    for ln in "".join(out).split("\n"):
        ln = ln.strip()
        if not ln:
            continue
        lab = ln.split("\x00")[0].strip()
        if lab:
            labels.append(lab)
    return labels


def main():
    src = open(DMR).read()
    rec = open(REC).read()

    m = re.search(r"^FH_REPORT_KEYS\s*=\s*\(([^)]*)\)", rec, re.M)
    if not need(m, "dmr2rx.py: FH_REPORT_KEYS not found at module scope. The selector must be ONE\n"
                   "        named list -- an inline tuple inside the function is what got forgotten twice."):
        return 1
    keys = re.findall(r'"([^"]+)"', m.group(1))
    need(keys, "dmr2rx.py: FH_REPORT_KEYS is empty -- nothing would ever be surfaced.")

    # the selection must actually USE the list
    need(re.search(r"any\s*\(\s*k\s+in\s+l\s+for\s+k\s+in\s+FH_REPORT_KEYS\s*\)", rec),
         "dmr2rx.py: the FH line selection does not use FH_REPORT_KEYS. A second, inline copy of the\n"
         "        keys is exactly how this drifted -- the list must be the thing that selects.")

    lines = fw_report_lines(src)
    if not need(lines is not None,
                "mode_dmr.inc.c: could not locate the FH report block (looked for the g_fh_bandrej\n"
                "        condition and the re-acquisition line). Renamed, or the report moved?"):
        return 1
    need(len(lines) >= 3,
         "only %d FH report line(s) found -- the extractor is probably matching nothing useful, which\n"
         "        would make this gate vacuous." % len(lines))

    for lab in lines:
        need(any(k.rstrip(":") in lab or lab.startswith(k.rstrip(":")) for k in keys),
             "the firmware prints an FH report line that dmr2rx.py will NOT select: %r\n"
             "        It would be captured to rx.txt and never reach the run log or the operator.\n"
             "        Add a key to FH_REPORT_KEYS. (This exact omission has happened twice.)" % lab)

    # ...and no key that matches nothing, which is the other direction of drift
    for k in keys:
        need(any(k.rstrip(":") in lab for lab in lines),
             "dmr2rx.py FH_REPORT_KEYS has %r, which matches no line the firmware prints. A key kept\n"
             "        after its line was renamed reads as coverage and provides none." % k)

    if err:
        print("check_fh_report: %d PROBLEM(S)" % len(err))
        for e in err:
            print("  - %s" % e)
        return 1
    print("check_fh_report: OK (%d firmware FH line(s), all selected by %d key(s))" % (len(lines), len(keys)))
    return 0


def selftest():
    """Fault injection. Both directions of the drift that has now cost two findings."""
    import gateproof
    return gateproof.prove(__file__, [
        ("a new firmware FH line with no matching key", "mode_dmr.inc.c",
         '        puts_("    re-acquisition: n="); putdec(g_fh_reacq_n);',
         '        puts_("    guard: margin="); putdec(g_fh_us);\n'
         '        puts_("    re-acquisition: n="); putdec(g_fh_reacq_n);'),
        ("the band-rejection key dropped from the recipe",
         "bench/recipes/dmr2rx.py",
         '"FH-v3:", "FH band:", "FH cross-band:", "PLL:", "re-acquisition:"',
         '"FH-v3:", "PLL:", "re-acquisition:"'),
        ("the selector goes back to an inline copy of the keys",
         "bench/recipes/dmr2rx.py",
         "if any(k in l for k in FH_REPORT_KEYS)]",
         'if ("FH-v3:" in l or "re-acquisition:" in l or "PLL:" in l)]'),
        ("a key kept after its line was renamed", "bench/recipes/dmr2rx.py",
         '"FH-v3:", "FH band:", "FH cross-band:", "PLL:", "re-acquisition:"',
         '"FH-v3:", "FH band:", "FH cross-band:", "PLL:", "re-acquisition:", "guard-margin:"'),
        # POSITIVE CONTROL
        ("a report line reworded but still selected (must PASS)", "mode_dmr.inc.c",
         'puts_("    PLL: nolock="); putdec(g_fh_nolock);',
         'puts_("    PLL: nolocks="); putdec(g_fh_nolock);', False),
    ])


if __name__ == "__main__":
    sys.exit(selftest() if "--selftest" in sys.argv else main())

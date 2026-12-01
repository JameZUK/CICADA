#!/usr/bin/env python3
"""check_counter_readers — every counter the firmware increments must have a firmware READER.

A counter that is incremented and never printed is evidence nobody can see: the number that would have ended a long
silent-RX investigation early was faithfully counted and never printed.

Note: A HOST TEST DOES NOT COUNT AS A READER. Several counters here are read only by a *host* harness,
which resets or asserts them and then exits. That is not the same as being visible: on a radio, at a
bench, with the operator asking why something did not work, an unreported counter is indistinguishable
from a counter that is zero. The reader has to be firmware — a console report, the screen, a fault
record — because that is where the question gets asked.

WHAT COUNTS AS A READ: any mention of the name in firmware that is not itself a write (`x++`,
`x += n`, `x = n`) and not the declaration. Being passed to putdec(), compared, returned, or copied
all qualify.

ALLOWLIST: entries are NOT approvals. Each records a counter deliberately left unreported and why —
the same convention check_enc_shadows uses for its recorded open defects.
"""
import os, re, sys, glob
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)

HERE = os.path.dirname(os.path.abspath(__file__))
MON  = fwsrc.MON
# name -> why it is deliberately not surfaced
ALLOW = {
    "g_menu_opens":     "UI bookkeeping with no diagnostic question behind it — nobody has ever "
                        "needed to know how many times the menu was opened, and `menu` has no report.",
    "g_hw_gen_invalidations":
                        "engine shadow-generation churn; meaningful only while debugging the engine "
                        "itself, and `hw dump` already prints the shadow state it derives from.",
    "g_inb_fields": "raw inbound field tally, superseded by the per-field counters `sct` reports.",
    "g_inb_fields_sd": "as g_inb_fields, for the sd path.",
    "g_inb_ambe_sd":   "as g_inb_fields, for the sd path.",
    "g_out_fields":    "outbound tally; `sct` reports the per-field sends that compose it.",
    "g_cd_pads":       "CHAN_D padding count — an implementation detail of the relay, not a "
                       "question an operator or a bench run asks.",
    "g_cd_req_hdrless": "as g_cd_pads.",
    "g_rx_echo_frames": "RX echo instrumentation from a sync investigation; kept because "
                        "the investigation may resume, reported by nothing because it is not a "
                        "standing measurement.",
    "g_rx_echo_nhit":  "as g_rx_echo_frames.",
    "g_rx_echo_nmiss": "as g_rx_echo_frames.",
    "g_mi_written":    "MI nibbles stamped per key-down (3 per crypt call). The OUTCOME is already "
                       "visible where it matters — the PI/MI is on air and the far end either "
                       "decrypts or does not, and check_nonce_freshness gates the property that "
                       "actually matters. A count of nibbles written answers no question an "
                       "operator or a bench run asks.",
}


def strip_comments(t):
    t = re.sub(r'/\*.*?\*/', '', t, flags=re.S)
    return re.sub(r'//[^\n]*', '', t)


def scan():
    srcs = fwsrc.glob("*.inc.c") + [fwsrc.path("main.c")]
    code = {}
    for p in srcs:
        if os.path.exists(p):
            code[os.path.basename(p)] = strip_comments(open(p, errors="replace").read())
    if not code:
        return None, ["no monitor sources found — refusing to pass vacuously"]

    inc = {}
    for f, t in code.items():
        for m in re.finditer(r'\b(g_[a-z0-9_]+)\s*(?:\+\+|\+=)', t):
            inc.setdefault(m.group(1), set()).add(f)

    bad = []
    for name in sorted(inc):
        reads = 0
        for f, t in code.items():
            for m in re.finditer(r'\b%s\b' % re.escape(name), t):
                tail = t[m.end():m.end() + 3]
                head = t[max(0, m.start() - 30):m.start()]
                if re.match(r'\s*(\+\+|\+=|=[^=])', tail):
                    continue                                   # a write
                if re.search(r'(static|uint\d+_t|unsigned|int|volatile)\s*$', head):
                    continue                                   # the declaration
                reads += 1
        if not reads and name not in ALLOW:
            bad.append("%s is incremented in %s and READ BY NOTHING in the firmware. On a radio an "
                       "unreported counter is indistinguishable from one that is zero — surface it "
                       "in the subsystem's report, or add it to ALLOW with the reason."
                       % (name, ", ".join(sorted(inc[name]))))
    return len(inc), bad


def main():
    n, bad = scan()
    if n is None:
        for b in bad: print("check_counter_readers FAILED: " + b)
        return 1
    if bad:
        print("check_counter_readers FAILED — write-only counter(s):")
        for b in bad: print("   " + b)
        return 1
    print("counter readers: %d counters, every one either reported by the firmware or allowlisted "
          "with a reason (%d allowed)" % (n, len(ALLOW)))
    return 0


def selftest():
    """Fault injection via the shared gateproof harness — a counter nobody can read."""
    import gateproof
    return gateproof.prove(__file__, [
        ("a NEW counter that nothing reports", "sct.inc.c", None,
         "\nstatic uint32_t g_zz_selftest_ctr;\nstatic void zz_bump(void){ g_zz_selftest_ctr++; }\n"),
        # POSITIVE CONTROL: the same counter WITH a reader must pass, or every new counter would
        #   have to be allowlisted and ALLOW would stop meaning "deliberately unreported".
        ("...the same counter, but printed", "sct.inc.c", None,
         "\nstatic uint32_t g_zz_selftest_ctr;\nstatic void zz_bump(void){ g_zz_selftest_ctr++; }\n"
         "static void zz_show(void){ putdec(g_zz_selftest_ctr); }\n", False),
    ])


if __name__ == "__main__":
    sys.exit(selftest() if "--selftest" in sys.argv else main())

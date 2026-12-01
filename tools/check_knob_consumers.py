#!/usr/bin/env python3
"""check_knob_consumers — every settable knob must actually DO something.

A knob whose implementation was deleted while the KNOB, its console command and its diagnostic print survived is a
control that LIES: `hw txhdrlate 1000` echoing "txhdrlate = 1000 ms" while nothing happens; `hw drain 1` printing
"(hw_rx_drain every slot...)" while nothing calls hw_rx_drain; a setter whose value no code reads. A knob that reports
success while doing nothing is the same failure class as a command SENT that is not a command that WORKED (R-C1).

WHAT COUNTS AS A CONSUMER. A knob is consumed when its value reaches behaviour. These do NOT count:
  * its own declaration;
  * the generated knobs_gen.h table row;
  * the console SETTER (an assignment fed by parse_num/parse_dec);
  * a pure DIAGNOSTIC line -- one that only prints (puts_/putdec/putc_). A knob read solely to be
    echoed back is precisely the lying-knob shape, so a print is not evidence of behaviour.

knob_inert_baseline.json lists the knobs known to have no consumer (a RATCHET: it may SHRINK,
never grow, like raw_write_baseline.json). Each entry states WHY. It is not an amnesty:
an entry is an OPEN DEFECT with the decision recorded next to it, so the set cannot grow silently and
cannot be forgotten. Fixing a knob means deleting its line here.
"""
import json, os, re, sys
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)

HERE = os.path.dirname(os.path.abspath(__file__))
MON  = fwsrc.MON
BASELINE = os.path.join(HERE, "knob_inert_baseline.json")

PRINTS = re.compile(r"\b(puts_|putdec|putc_|puthex|putdec32)\s*\(")
SETTER = re.compile(r"\bparse_(num|dec)\s*\(")


def strip_comments(t):
    t = re.sub(r"/\*.*?\*/", "", t, flags=re.S)
    t = re.sub(r"/\*.*$", "", t, flags=re.M)
    return re.sub(r"//.*", "", t)


def line_consumes(ln):
    """True if a source line READS the knob's value for a purpose (the caller has already matched the name).
    Note: a `static` line is a DECLARATION only if it has no body. A ONE-LINE static FUNCTION definition
    (`static void f(void){ if(g_k) ... }`) is a real consumer, and skipping it would report a live knob as inert. A gate
    that encodes the wrong invariant deletes good code."""
    if re.match(r"\s*static\b", ln) and "{" not in ln: return False   # declaration
    if SETTER.search(ln):                 return False   # console setter
    if PRINTS.search(ln):                 return False   # diagnostic echo only
    return True


def main():
    gen = fwsrc.path("knobs_gen.h")
    if not os.path.exists(gen):
        print("check_knob_consumers: knobs_gen.h missing — run `make knobs`"); return 1
    knobs = re.findall(r'\{\s*"([a-zA-Z_0-9]+)"\s*,\s*\(void\*\)&', open(gen).read())
    if not knobs:
        print("check_knob_consumers: parsed ZERO knobs from knobs_gen.h — the table format changed, "
              "and an empty knob list would make this gate vacuously pass"); return 1

    srcs = sorted(f for f in fwsrc.names() if f.endswith(".c"))
    lines = {}
    for f in srcs:
        lines[f] = strip_comments(open(fwsrc.path(f), errors="replace").read()).splitlines()

    inert = []
    for k in knobs:
        w = re.compile(r"\b%s\b" % re.escape(k))
        consumed = False
        for f, L in lines.items():
            for ln in L:
                if not w.search(ln):
                    continue
                if not line_consumes(ln):
                    continue
                consumed = True; break
            if consumed: break
        if not consumed:
            inert.append(k)

    base = json.load(open(BASELINE))
    known = set(base["inert"])
    undeclared = [k for k in inert if k not in known]
    stale      = [k for k in sorted(known) if k not in inert]
    if undeclared or stale:
        print("check_knob_consumers FAILED:")
        for k in undeclared:
            print("   INERT KNOB: %s is settable but NOTHING consumes its value — the console will "
                  "report success and the radio will do nothing. Wire it, delete it, or DECLARE it "
                  "with the reason in knob_inert_baseline.json." % k)
        for k in stale:
            print("   RATCHET: %s now HAS a consumer — delete it from knob_inert_baseline.json so the "
                  "list keeps meaning something and the count can only fall." % k)
        return 1

    print("knob consumers: %d knobs, %d inert — all baselined as OPEN DEFECTS, none new" 
          % (len(knobs), len(inert)))
    return 0




def selftest():
    """Fault injection via the shared gateproof harness — a knob whose implementation was deleted."""
    import gateproof
    # POSITIVE CONTROL, on the classifier itself: no knob today has the one-line-static-function shape, so a tree-based
    #   control would pass vacuously. Test the invariant directly instead: a one-line static function definition IS a
    #   consumer, a bodiless static is not.
    cls = [("static void f(void){ if(g_k) g(); }", True,  "a one-line static FUNCTION is a consumer"),
           ("static uint8_t g_k = 0;",             False, "a bodiless static is a declaration"),
           ("    if(g_k) do_it();",                True,  "an ordinary read is a consumer")]
    bad = [why for ln, want, why in cls if line_consumes(ln) != want]
    for why in bad:
        print("  CLASSIFIER WRONG: " + why)
    if bad:
        return 1
    return gateproof.prove(__file__, [
        # THE defect: the TX/RX architecture retirement deleted implementations while the KNOB, its
        # console setter and its diagnostic print survived — a control that echoes a value and does
        # nothing. Deleting a live knob's ONE consumer reproduces exactly that state.
        ("a live knob's only consumer deleted", "panel.inc.c",
         "if(!g_km_on) return;", "return;"),
        # (g_hpi_delay has the shape: one consumer, a setter and a print.)
        ("...and the same for one in another unit", "sct.inc.c",
         "for(volatile uint32_t i=0;i<g_hpi_delay;i++) mon_nop();", "mon_nop();"),
    ])


if __name__ == "__main__":
    sys.exit(selftest() if "--selftest" in sys.argv else main())

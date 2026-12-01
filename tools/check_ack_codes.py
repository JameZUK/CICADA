#!/usr/bin/env python3
"""check_ack_codes — gate: the FIRMWARE's benign-ACK set must match the SHARED legend.

WHY. capture_legend.json is the single source of truth (R-S1) and its own _doc says "Do NOT hardcode lookups in any
tool". The firmware cannot read JSON at runtime, so it necessarily carries the benign set as literals — a SECOND COPY,
and second copies drift. This gate turns that copy into a checked mirror instead of an independent table, exactly as
check_rf_init.py does for g_rf_init.

WHAT IT PROTECTS. CT3258 Table 1-20 defines codes 0x00..0x0f, and three of them are NOT failures: 0x00 (no error), 0x01
(reset-ready) and 0x0a (far-end send complete — the spec says outright it "does not indicate an error condition").
Counting ANY nonzero code as a NAK makes every `sct boot 0` produce a phantom NAK in g_sct_naks — the very metric read
as "the commands were accepted". An abridged 2..7 table omits both benign codes and propagates the error into the tools.

Order-only prerequisite of the build, for the same reason as knobscheck/rfinitcheck: a check nobody runs
is not a check. Skips cleanly (rc=0) if the legend is absent, so a partial checkout still builds.
"""
import json
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
LEGEND = os.path.join(HERE, "capture_legend.json")
SCT = fwsrc.path("sct.inc.c")


def main():
    if not os.path.exists(LEGEND):
        print("check_ack_codes: legend absent — skipping")
        return 0
    if not os.path.exists(SCT):
        print("check_ack_codes: sct.inc.c absent — skipping")
        return 0

    tbl = json.load(open(LEGEND)).get("sct_ack_codes")
    if not tbl:
        print("check_ack_codes: legend has no sct_ack_codes — skipping")
        return 0
    want = {int(k, 16) for k, v in tbl.items() if v.get("benign")}

    src = open(SCT, errors="replace").read()
    # THE ONE classifier: sct_17_classify() is the only place the set lives (a waiting drain that carries its own benign
    # set as well as handing the frame to sct_inbound_ctrl counts every waited NAK twice):
    #     if(type == 0x40u) return code == 0u ? S17_ACK_OK : (code == 0x01u || code == 0x0Au) ? S17_ACK_INFO : S17_ACK_NAK;
    m = re.search(r"if\s*\(\s*type\s*==\s*0x40u?\s*\)\s*return\s+code\s*==\s*0u?\s*\?\s*S17_ACK_OK\s*:\s*"
                  r"\(([^)]*)\)\s*\?\s*S17_ACK_INFO\s*:\s*S17_ACK_NAK", src)
    if not m:
        print("check_ack_codes: FAILED — could not find the TYPE-0x40 benign set in sct_17_classify().")
        print("  The gate must be re-anchored rather than deleted; a silently-skipped gate is no gate.")
        return 1
    got = {0} | {int(x, 16) for x in re.findall(r"code\s*==\s*(0x[0-9a-fA-F]{2})", m.group(1))}
    # ...and the waiting drain must ASK that classifier rather than keep a second copy
    wd = _fn_body(src, "sct_wait_drain_f")
    if wd is None or "sct_17_classify(type, f[1]) == S17_ACK_NAK" not in wd or re.search(r"g_sct_naks\s*\+\+", wd):
        print("check_ack_codes: FAILED — sct_wait_drain_f() classifies 0x17 itself (or counts NAKs) instead of asking")
        print("  sct_17_classify(): a second benign set / a second count is how every waited NAK got counted twice.")
        return 1

    if got == want:
        print("ack codes match the legend: benign = %s (%d failure codes enforced)"
              % (sorted("0x%02x" % c for c in sorted(want)), len(tbl) - len(want)))
        return realign_check(src) or readable_check(src)

    print("check_ack_codes: MISMATCH between sct.inc.c and capture_legend.json")
    print("  legend benign  : %s" % sorted("0x%02x" % c for c in sorted(want)))
    print("  firmware benign: %s" % sorted("0x%02x" % c for c in sorted(got)))
    for c in sorted(want - got):
        print("    0x%02x is BENIGN in the legend but the firmware counts it as a NAK -> phantom NAKs"
              % c)
    for c in sorted(got - want):
        print("    0x%02x is treated benign by the firmware but is a FAILURE in the legend -> HIDDEN NAKs"
              % c)
    print("  Fix the firmware to mirror the legend (the legend is the single source of truth).")
    return 1




def readable_check(src):
    """the SECOND legend mirror in sct.inc.c: g_sct_readable[16] (the fields sct_query() may read) must equal the
    legend's sct_fields with 'Y' in rw (CT3258 Table 1-5), compared as SETS of field ids; sct_query() must refuse before
    it sends anything; and the console must say REFUSED. Querying write-only 0x19 / 0x1a WEDGES the SCT."""
    sf = json.load(open(LEGEND)).get("sct_fields", {})
    want = {int(k, 16) for k, v in sf.items() if k.startswith("0x") and "Y" in v.get("rw", "")}
    m = re.search(r"static\s+const\s+uint8_t\s+g_sct_readable\s*\[\s*16\s*\]\s*=\s*\{([^}]*)\}", src)
    if not want:
        print("check_ack_codes: FAILED — the legend's sct_fields carry no rw codes (the readable set would be empty)"); return 1
    if not m:
        print("check_ack_codes: FAILED — g_sct_readable[16] not found in sct.inc.c (the readable-field mirror)"); return 1
    bytes_ = [int(x, 16) for x in re.findall(r"0x([0-9a-fA-F]{1,2})u?", m.group(1))]
    if len(bytes_) != 16:
        print("check_ack_codes: FAILED — g_sct_readable has %d bytes, not 16" % len(bytes_)); return 1
    got = {i * 8 + b for i, v in enumerate(bytes_) for b in range(8) if (v >> b) & 1}
    if got != want:
        print("check_ack_codes: MISMATCH — g_sct_readable vs the legend's readable (rw 'Y') SCT fields")
        for f in sorted(got - want):
            print("    0x%02x is READABLE in the firmware but WRITE-only (or absent) in the legend -> the query can wedge the SCT" % f)
        for f in sorted(want - got):
            print("    0x%02x is readable in the legend but the firmware refuses it" % f)
        print("  Regenerate the mirror from capture_legend.json (the legend is the single source of truth).")
        return 1
    body = _fn_body(src, "sct_query")
    refuse = "if(fid > 0x7Fu || !((g_sct_readable[fid >> 3] >> (fid & 7u)) & 1u)) return -2;"
    if body is None or refuse not in body or body.find(refuse) > body.find("g_echo_watch"):
        print("check_ack_codes: FAILED — sct_query() must refuse a non-readable field (return -2) BEFORE it sends anything"); return 1
    if 'if (n == -2){ puts_("REFUSED: write-only' not in src:
        print("check_ack_codes: FAILED — `sct query` must print REFUSED for a write-only field (n == -2), not 'no reply'"); return 1
    print("readable SCT fields match the legend: %d readable (rw 'Y'), every other field refused before it is sent" % len(want))
    return 0


def _fn_body(src, name):
    """The body of `static ... name(...) {` up to its closing brace at column 0, or None."""
    m = re.search(r"^static[^\n;]*\b%s\([^)]*\)\s*\{" % re.escape(name), src, re.M)
    if not m:
        return None
    end = re.search(r"^\}", src[m.end():], re.M)
    return src[m.end(): m.end() + end.start()] if end else None


def realign_check(src):
    """STOCK'S ODD-BYTE REALIGN (ACK 0x0f -> one 0x00 byte). Without it one slipped byte leaves the HPI permanently
    misaligned: every packet 0x0f, the chip still 'answering', no reload, a 0.97 s E-0202 loop until power-cycled.
    Three things must hold:
      1. sct_ack_realign() arms on 0x0F and nothing else (the legend's 'odd byte error');
      2. it is called by THE classifier, sct_inbound_ctrl (every reader routes 0x17 there);
      3. the frame writer sends exactly one 0x00, in its own CS pulse, BEFORE asserting CS for the frame."""
    bad = []
    m = re.search(r"static void sct_ack_realign\(uint8_t ec\)\s*\{(.*?)\n\}", src, re.S)
    if not m or not re.search(r"if\s*\(\s*ec\s*==\s*0x0Fu?\s*\)\s*g_sct_realign_due\s*=\s*1u?\s*;", m.group(1)):
        bad.append("sct_ack_realign() must set g_sct_realign_due on ec == 0x0F (odd byte error) only")
    calls = len(re.findall(r"^\s*(?:fault_note\([^;]*;\s*)?sct_ack_realign\(\s*ec\s*\)\s*;", src, re.M))
    # PER CLASSIFIER, NOT A COUNT. "at least 2 sites" standing for "both classifiers call it" passes when a third site
    # (a 0x0F arriving as an SCT self-report) exists and the waiting drain's call is deleted. So require the call INSIDE
    # each named classifier.
    for fn in ("sct_inbound_ctrl",):
        body = _fn_body(src, fn)
        if body is None:
            bad.append("%s() not found — the realign check cannot see that classifier" % fn)
        elif not re.search(r"\bsct_ack_realign\(\s*ec\s*\)\s*;", body):
            bad.append("%s() no longer calls sct_ack_realign(ec) — that classifier lost the odd-byte realign" % fn)
        else:
            # PER CASE: a 0x0F arrives as a NAK of a command (TYPE 0x40) OR as a self-report; both must realign.
            for case in ("S17_ACK_NAK", "S17_RPT_INFO"):
                c = re.search(r"case\s+%s\s*:(.*?)\bbreak\s*;" % case, body, re.S)
                if not c or not re.search(r"\bsct_ack_realign\(\s*ec\s*\)\s*;", c.group(1)):
                    bad.append("%s(): case %s no longer calls sct_ack_realign(ec)" % (fn, case))
    w = re.search(r"if\s*\(\s*g_sct_realign_due\s*\)\s*\{(.*?)\}\s*GD_BRR\s*=\s*HPI_CS;\s*/\*\s*assert CS for the frame",
                  src, re.S)
    if not w:
        bad.append("the frame writer no longer pads BEFORE asserting CS for the frame")
    else:
        body = w.group(1)
        if len(re.findall(r"hpi_wb_raw\(\s*0x00u?\s*\)", body)) != 1 or "HPI_CS" not in body:
            bad.append("the realign must write exactly ONE 0x00 byte inside its own CS pulse (stock hpi_realign(0))")
    if bad:
        print("check_ack_codes: FAILED — odd-byte realign:")
        for b in bad: print("  " + b)
        return 1
    print("odd-byte realign present: 0x0F -> one 0x00 pad at the next frame boundary (%d classifier sites)" % calls)
    return 0


def selftest():
    """Fault injection via the shared gateproof harness — the firmware's benign set vs the legend."""
    import gateproof
    return gateproof.prove(__file__, [
        ("firmware drops 0x0A — send-complete scored as a NAK", "sct.inc.c",
         "(code == 0x01u || code == 0x0Au) ? S17_ACK_INFO",
         "(code == 0x01u) ? S17_ACK_INFO"),
        ("firmware ADDS a code the legend calls a failure", "sct.inc.c",
         "(code == 0x01u || code == 0x0Au) ? S17_ACK_INFO",
         "(code == 0x01u || code == 0x0Au || code == 0x0Du) ? S17_ACK_INFO"),
        ("the waiting drain keeps its own 0x17 classifier again", "sct.inc.c",
         "if(sct_17_classify(type, f[1]) == S17_ACK_NAK){ has17 = 1; ec = f[1]; }",
         "if(f[1]!=0 && f[1]!=0x01 && f[1]!=0x0A){ has17 = 1; ec = f[1]; g_sct_naks++; }"),
        # --- stock's odd-byte realign ---
        ("realign armed on the wrong code", "sct.inc.c",
         "    if(ec == 0x0Fu) g_sct_realign_due = 1u;", "    if(ec == 0x0Eu) g_sct_realign_due = 1u;"),
        ("the classifier's NAK case stops calling the realign", "sct.inc.c",
         "            sct_ack_realign(ec);", ""),   # the first call is the S17_ACK_NAK case's (code anchor, no comment)
        ("the pad byte removed from the frame writer", "sct.inc.c",
         "GD_BRR = HPI_CS; hpi_data_out(); hpi_wb_raw(0x00u); GD_BSRR = HPI_CS;",
         "GD_BRR = HPI_CS; hpi_data_out(); GD_BSRR = HPI_CS;"),
        ("TWO pad bytes (re-slips the stream the other way)", "sct.inc.c",
         "GD_BRR = HPI_CS; hpi_data_out(); hpi_wb_raw(0x00u); GD_BSRR = HPI_CS;",
         "GD_BRR = HPI_CS; hpi_data_out(); hpi_wb_raw(0x00u); hpi_wb_raw(0x00u); GD_BSRR = HPI_CS;"),
        # --- the readable-field mirror ---
        ("PROCESS_MODE 0x1a made readable (it wedges the SCT)", "sct.inc.c",
         "g_sct_readable[16] = { 0x20u, 0x01u, 0x00u, 0x59u,", "g_sct_readable[16] = { 0x20u, 0x01u, 0x00u, 0x5du,"),
        ("SQ_LEVEL 0x6c dropped (stock reads it)", "sct.inc.c",
         "0x00u, 0x34u, 0xc0u, 0x60u };", "0x00u, 0x24u, 0xc0u, 0x60u };"),
        ("sct_query stops refusing", "sct.inc.c",
         "    if(fid > 0x7Fu || !((g_sct_readable[fid >> 3] >> (fid & 7u)) & 1u)) return -2;   /* write-only: never sent */\n", ""),
        ("the console prints 'no reply' for a refusal", "sct.inc.c",
         '            if (n == -2){ puts_("REFUSED: write-only (CT3258 Table 1-5)\\n"); continue; }', ""),
        # POSITIVE CONTROL: the gate compares SETS, not source text. Reordering the tests is a
        #   legitimate edit and must not fire, or the gate would freeze the formatting too.
        ("...the same set, written in a different order", "sct.inc.c",
         "(code == 0x01u || code == 0x0Au) ? S17_ACK_INFO",
         "(code == 0x0Au || code == 0x01u) ? S17_ACK_INFO", False),
    ])


if __name__ == "__main__":
    sys.exit(selftest() if "--selftest" in sys.argv else main())

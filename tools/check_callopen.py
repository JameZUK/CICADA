#!/usr/bin/env python3
"""Fail the build if the DMR call-open burst group drifts from STOCK's documented sequence.

A DMR receiver sets a call up from a CRC-valid **Voice LC Header** and rejects a bad one. With the headers missing, a
third-party decoder reports `VLC ok=0 bad=0` — no `| VLC` line AT ALL, so not a header that failed CRC: no header seen —
and a stock radio would not open the call. A working transmitter (the golden fixture) shows THREE consecutive VLC bursts
then voice.

STOCK'S SEQUENCE, RE'd from its key-down trace:

    t=66150 / 66192 / 66252 / 66312   0x43 fp = 01, 01, 01, 11   (+42, +60, +60 ms)

FOUR bursts: three `0x01` fillers, then `0x11`, the Voice LC header. Stock sends NO PI/keyid burst at all when there is
no encryption; a `0x1f` keyid:alg burst left outside the COND_ENC guard (in the slot stock fills with its third filler)
makes a plain call `01, 01, 1f, 11` — a deviation from stock with no stated reason, which R-R1 forbids outright.

WHAT THIS GATE PINS, and it is deliberately about STRUCTURE, not a byte count:
  RULE 1 the PLAIN call-open is exactly HEADER, HEADER, HEADER, VOICE — stock's 01,01,01,11.
  RULE 2 BOTH PI bursts (HW_K_PI_HDR and HW_K_PI_EMB) are reachable ONLY under COND_ENC. A PI burst
         on a plain call is the specific defect this rule exists for.
  RULE 3 the group still ENDS on the Voice LC header. It is the burst that opens the call; anything
         after it is not a call-open step.
  RULE 4 the PI header's byte 0 bit 5 follows the call type: stock keeps it only on an INDIVIDUAL call — 0x25 private,
         0x05 group. hw_build_pi_hdr (tx_sched.inc.c) must take it from the aired LC's FLCO (0x03 Unit-to-Unit), never
         a constant 0x20.

It reads the arm table by walking S_LC / S_IF steps in source order and evaluating the two arms
(enc / plain) the way run_table would, rather than grepping for a literal — an ordering defect is
invisible to a substring search, and `S_IF(cond, n)` means the COUNT matters as much as the steps.

Order-only prerequisite of `make` (callopencheck). `--selftest` proves it fires on each rule.
"""
import pathlib
import re
import os
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)
import sys
from pathlib import Path

SRC = pathlib.Path(fwsrc.path("mode_dmr.inc.c"))
TXS = pathlib.Path(fwsrc.path("tx_sched.inc.c"))
STEP = re.compile(r"^\s*S_(LC|IF)\(\s*([A-Z_0-9]+)\s*(?:,\s*(\d+)\s*)?\)", re.M)


def parse_group(text):
    """-> (plain_steps, enc_steps) as lists of HW_* names, evaluated as run_table would."""
    body = text.split("S_FIELD(F_WORKMODE, 0x02)", 1)
    if len(body) < 2:
        return None, None, "F_WORKMODE anchor not found"
    body = body[1].split(");", 1)[0]
    steps = [(m.group(1), m.group(2), int(m.group(3) or 0)) for m in STEP.finditer(body)]
    out = {}
    for enc in (0, 1):
        seq, i = [], 0
        while i < len(steps):
            kind, a, n = steps[i]
            if kind == "IF":
                holds = (a == "COND_ENC" and enc) or (a == "COND_PLAIN" and not enc)
                i += 1
                for k in range(n):
                    if i + k < len(steps) and holds and steps[i + k][0] == "LC":
                        seq.append(steps[i + k][1])
                i += n
                continue
            seq.append(a)
            i += 1
        out[enc] = seq
    return out[0], out[1], None


def check(text):
    plain, enc, err = parse_group(text)
    if err:
        return [err]
    bad = []
    want = ["HW_OP_HEADER", "HW_OP_HEADER", "HW_OP_HEADER", "HW_OP_VOICE"]
    if plain != want:
        bad.append("RULE 1: the PLAIN call-open is %s; stock's captured key-down is "
                   "01,01,01,11 = %s" % (plain, want))
    for pi in ("HW_K_PI_HDR", "HW_K_PI_EMB"):
        if pi in plain:
            bad.append("RULE 2: %s is sent on a PLAIN call — stock sends no PI/keyid burst when "
                       "there is no encryption" % pi)
    for name, seq in (("plain", plain), ("enc", enc)):
        if not seq or seq[-1] != "HW_OP_VOICE":
            bad.append("RULE 3: the %s call-open does not END on HW_OP_VOICE (got %s)"
                       % (name, seq[-1] if seq else "nothing"))
    return bad


def check_pi(text):
    """RULE 4 on tx_sched.inc.c's BUILT text (#if/#ifdef resolved, comments gone): byte 0 of the PI header."""
    sys.path.insert(0, str(Path(__file__).resolve().parent))
    import check_tx_pllpoll as _pp
    live = _pp.live_code(text)
    m = re.search(r"static int hw_build_pi_hdr\(uint8_t \*f\)\{(.*?)\n\}", live, re.S)
    if m is None:
        return ["RULE 4: hw_build_pi_hdr() not found in tx_sched.inc.c"]
    body = m.group(1)
    w = re.findall(r"f\[3\]\s*=([^;]*);", body)
    # the WHOLE right-hand side: `a | 0x20u | (ternary)` contains the ternary and would bring back the constant bit 5 on
    #   every group call
    if len(w) != 1 or re.sub(r"\s+", "", w[0]) != "(uint8_t)(a|(((lc[0]&0x3Fu)==0x03u)?0x20u:0x00u))" \
            or not re.search(r"dmr_get_lc\(lc\);[^}]*f\[3\]\s*=", body):
        return ["RULE 4: the PI header's byte 0 bit 5 is not taken from the aired LC's FLCO (0x03 = individual) — stock "
                "pi_header_build sets it only on an individual call (0x25 private / 0x05 group); got %s" % (w or "no f[3] write")]
    return []


PI_GOOD = '''static int hw_build_pi_hdr(uint8_t *f){
    uint8_t a = (uint8_t)(g_dmr_pi_alg & 7u), kid = (uint8_t)g_voice_key_slot;
      f[0]=0x43; f[1]=0x00; f[2]=10;
      { uint8_t lc[9]; dmr_get_lc(lc);
#ifndef PI_FAULT_ALG_BIT5_CONST   /* R-C3 */
        f[3]=(uint8_t)(a | (((lc[0] & 0x3Fu) == 0x03u) ? 0x20u : 0x00u));
#else
        f[3]=(uint8_t)(a | 0x20u);
#endif
      }
      f[4]=0x10; f[5]=kid;
    return 13;
}'''


GOOD = '''    S_FIELD(F_WORKMODE, 0x02),
    S_LC(HW_OP_HEADER),
    S_LC(HW_OP_HEADER),
    S_IF(COND_ENC, 2),
      S_LC(HW_K_PI_HDR),
      S_LC(HW_K_PI_EMB),
    S_IF(COND_PLAIN, 1),
      S_LC(HW_OP_HEADER),
    S_LC(HW_OP_VOICE)
);'''


def selftest():
    """Note: ASSERT WHICH RULES FIRE, NOT HOW MANY. Counting findings can mark a WORKING gate as broken: a step appended
    after the Voice LC header trips RULE 1 (the plain sequence no longer matches) AND RULE 3 on BOTH arms — three
    findings, not two. Counting also lets a case pass through the wrong rule entirely, which is its own known trap."""
    cases = [
        (GOOD, set(), "the shipped (stock-matching) group passes"),
        # the exact rule-2 defect: PI_EMB outside the guard, so only two fillers on a plain call
        (GOOD.replace("    S_IF(COND_ENC, 2),", "    S_IF(COND_ENC, 1),")
             .replace("      S_LC(HW_K_PI_EMB),\n    S_IF(COND_PLAIN, 1),\n      S_LC(HW_OP_HEADER),",
                      "    S_LC(HW_K_PI_EMB),"), {1, 2}, "PI bursts on a plain call trip RULE 1 and RULE 2"),
        (GOOD.replace("    S_IF(COND_PLAIN, 1),\n      S_LC(HW_OP_HEADER),\n", ""), {1},
         "a dropped third filler trips RULE 1 only"),
        (GOOD.replace("    S_LC(HW_OP_VOICE)\n", "    S_LC(HW_OP_VOICE),\n    S_LC(HW_OP_HEADER)\n"),
         {1, 3}, "a step AFTER the Voice LC header trips RULE 1 and RULE 3"),
    ]
    pi_cases = [
        (PI_GOOD, False, "RULE 4: the shipped PI byte 0 (bit 5 from the FLCO) passes"),
        (PI_GOOD.replace("#ifndef PI_FAULT_ALG_BIT5_CONST", "#ifdef PI_FAULT_ALG_BIT5_CONST"), True,
         "RULE 4: a constant 0x20 (always 'individual') is caught"),
        (PI_GOOD.replace("(uint8_t)(a | (((lc[0]", "(uint8_t)(a | 0x20u | (((lc[0]"), True,
         "RULE 4: bit 5 forced on beside the FLCO ternary is caught"),
        (PI_GOOD.replace("== 0x03u) ? 0x20u : 0x00u", "== 0x00u) ? 0x20u : 0x00u"), True,
         "RULE 4: bit 5 on a GROUP call (inverted) is caught"),
        (PI_GOOD.replace("f[3]=(uint8_t)(a | (((lc[0] & 0x3Fu) == 0x03u) ? 0x20u : 0x00u));",
                         "// f[3]=(uint8_t)(a | (((lc[0] & 0x3Fu) == 0x03u) ? 0x20u : 0x00u));\n        f[3]=(uint8_t)(a | 0x20u);"), True,
         "RULE 4: the right expression only in a comment is caught"),
    ]
    bad = 0
    for src, want, why in pi_cases:
        ok = bool(check_pi(src)) == want
        print("  %s  %s" % ("PASS" if ok else "FAIL", why))
        bad += 0 if ok else 1
    for src, want, why in cases:
        got = check(src)
        fired = {int(m.group(1)) for f in got if (m := re.match(r"RULE (\d)", f))}
        ok = fired == want
        print("  %s  %s" % ("PASS" if ok else "FAIL", why))
        if not ok:
            print("        expected rules %s, got %s: %s" % (sorted(want), sorted(fired), got))
            bad += 1
    print("  selftest: %d/%d" % (len(cases) + len(pi_cases) - bad, len(cases) + len(pi_cases)))
    return bad == 0


def main():
    if "--selftest" in sys.argv:
        return 0 if selftest() else 1
    bad = check(SRC.read_text(encoding="utf-8", errors="replace")) + check_pi(TXS.read_text(encoding="utf-8", errors="replace"))
    if bad:
        print("check_callopen: FAIL — the DMR call-open has drifted from stock")
        for b in bad:
            print("  " + b)
        print("  Stock's captured key-down: 0x43 fp = 01, 01, 01, 11")
        return 1
    print("check_callopen: PASS — plain call-open is stock's 01,01,01,11; PI bursts encrypted-only; PI bit 5 = individual call")
    return 0


if __name__ == "__main__":
    sys.exit(main())

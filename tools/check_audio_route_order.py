#!/usr/bin/env python3
"""check_audio_route_order.py — SELECT THE SPEAKER'S SOURCE BEFORE UN-GATING THE AMP.

WHY THIS EXISTS
---------------
The AIC3204's P1/R0x0C selects what feeds HPL: 0x04 = IN1L (the MICROPHONE bypass) and 0x08 = L-DAC
(the decoded audio). The SCT's own init parks it on 0x04. So enabling the audio amplifier before
codec_hp_route_dac() has run means the speaker comes up on the microphone and then jumps to the DAC —
audible as sidetone plus a click.

That inversion is easy to write directly underneath a comment explaining why it must not be done (two sites have had
it: audio_boot_seq's "AUDIO PATH" step and digital_rx_output_stage). A comment is not a mechanism; this is.

WHAT IT ENFORCES
----------------
In any function that calls codec_hp_route_dac(), no amplifier-enable may appear BEFORE that call.
Enables are counted whether written through mon.h's named HAL (pin_pa7_audio / pin_pe3_amp /
pin_pe4_amp2 / pin_pe0_led with any argument other than a literal 0) or as a raw ODR/BSRR set of
PA7 / PE0 / PE3 / PE4 — raw pokes are exactly what a HAL-only rule would miss.

Comments are stripped first: describing the bug must not trip the gate that guards it (the same
lesson check_boot_order.py records).

Order-only prerequisite of the build. Prove it: `--selftest` reintroduces the inversion.
"""
import os
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
MON = fwsrc.MON
FILES = ("audio.inc.c", "voice.inc.c", "engine.inc.c", "mode_dmr.inc.c", "main.c")
CALL = "codec_hp_route_dac()"

# amp enables. A named helper with a literal 0 is a DISABLE and is fine; anything else may enable.
HAL = re.compile(r"\b(pin_pa7_audio|pin_pe3_amp|pin_pe4_amp2|pin_pe0_led)\s*\(\s*([^)]*)\)")
# raw: GPIOA ODR/BSRR bit7, GPIOE ODR/BSRR bits 0/3/4  (0x40010810 = GPIOA_BSRR, 0x40011810 = GPIOE_BSRR)
RAW = re.compile(r"REG\(\s*0x4001(?:0810|080C)u?\s*\)\s*=[^;]*1u?\s*<<\s*7"
                 r"|REG\(\s*0x4001(?:1810|180C)u?\s*\)\s*=[^;]*1u?\s*<<\s*([034])\b")


def strip_comments(src):
    """Blank out comments, preserving length so offsets stay valid."""
    out = list(src)
    i, n = 0, len(src)
    while i < n:
        if src.startswith("/*", i):
            j = src.find("*/", i + 2)
            j = n if j < 0 else j + 2
            for k in range(i, j):
                if out[k] != "\n":
                    out[k] = " "
            i = j
        elif src.startswith("//", i):
            j = src.find("\n", i)
            j = n if j < 0 else j
            for k in range(i, j):
                out[k] = " "
            i = j
        else:
            i += 1
    return "".join(out)


def bodies(src):
    """Yield (name, body_text, body_offset) for each top-level function."""
    for m in re.finditer(r"^(?:static\s+)?[\w \t*]+?\b(\w+)\s*\([^;{]*\)\s*\{", src, re.M):
        start = src.index("{", m.start())
        depth, i = 0, start
        while i < len(src):
            if src[i] == "{":
                depth += 1
            elif src[i] == "}":
                depth -= 1
                if depth == 0:
                    break
            i += 1
        yield m.group(1), src[start:i], start


def enables_in(text):
    hits = []
    for m in HAL.finditer(text):
        if m.group(2).strip() != "0":
            hits.append((m.start(), m.group(0)))
    for m in RAW.finditer(text):
        hits.append((m.start(), " ".join(m.group(0).split())))
    return sorted(hits)


def check(root=MON, overrides=None):
    errs = []
    for fname in FILES:
        path = fwsrc.path(fname, root)
        if not os.path.exists(path):
            continue
        raw = (overrides or {}).get(fname)
        src = strip_comments(raw if raw is not None else open(path, encoding="utf-8", errors="replace").read())
        for name, body, _ in bodies(src):
            pos = body.find(CALL)
            if pos < 0 or name == "codec_hp_route_dac":
                continue
            early = [(o, t) for o, t in enables_in(body) if o < pos]
            for o, t in early:
                errs.append("%s: %s() enables the amp (`%s`) BEFORE codec_hp_route_dac().\n"
                            "      The SCT parks the codec on the IN1L MIC bypass, so the speaker comes\n"
                            "      up on the microphone and then jumps to the DAC — sidetone + a click.\n"
                            "      Move the route call above the enable; it goes over the SCT relay and\n"
                            "      does not depend on the amp pins." % (fname, name, t))
    return errs


def selftest():
    path = fwsrc.path("voice.inc.c")
    src = open(path, encoding="utf-8", errors="replace").read()
    anchor = "    (void)codec_hp_route_dac();\n"
    if anchor not in src:
        print("  SELFTEST BROKEN: anchor moved"); return 1
    # put the call back below the amp writes (the inversion)
    body = src.replace(anchor, "", 1)
    body = body.replace("    gpio_cfg(2,4,CFG_OUT_PP);  REG(0x40011014u)=(1u<<4);",
                        "    gpio_cfg(2,4,CFG_OUT_PP);  REG(0x40011014u)=(1u<<4);\n" + anchor.rstrip("\n"), 1)
    bad = 0
    caught = check(overrides={"voice.inc.c": body})
    print("  %-38s -> %s" % ("the pre-fix inversion is restored", "caught" if caught else "*** NOT CAUGHT ***"))
    bad += 0 if caught else 1
    # a raw poke must be caught too, not just the named HAL
    body2 = src.replace(anchor, "    REG(0x40010810u)=(1u<<7);\n" + anchor, 1)
    caught2 = check(overrides={"voice.inc.c": body2})
    print("  %-38s -> %s" % ("a RAW PA7 set before the route", "caught" if caught2 else "*** NOT CAUGHT ***"))
    bad += 0 if caught2 else 1
    errs = check()
    print("  %-38s -> %s" % ("unmutated tree", "clean" if not errs else "*** FAILS ***"))
    for e in errs:
        print("      " + e)
    return 1 if bad or errs else 0


def main():
    if "--selftest" in sys.argv:
        return selftest()
    errs = check()
    if errs:
        print("audio route/amp ordering is inverted:")
        for e in errs:
            print("  " + e)
        return 1
    print("audio route order: every caller of codec_hp_route_dac() selects the source before the amp.")
    return 0


if __name__ == "__main__":
    sys.exit(main())

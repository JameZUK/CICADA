#!/usr/bin/env python3
"""check_sct_types — refuse SCT packet TYPE bytes never actually observed.

An invented constant reads exactly like a researched one. A config send with packet type 0x08 and a comment calling it
"PROTOCOL_DATA_FRAME" — a name the comment invented: 0x08 appears in no vendor command-table row, in no stock sender,
and in ZERO of ~23000 framed packets across every stock and oracle capture — can sit unnoticed for weeks.

THE RULE: a type byte in a send must be one the legend records (capture_legend.json `sct_types`,
which carries what the vendor table documents and what the wire actually shows). Using an
un-recorded type is allowed ONLY where the code says so out loud -- the site must carry the word
UNATTESTED in a comment within a few lines. That keeps a deliberate unknown (the right value is genuinely not known yet)
distinguishable from an accident, which is the whole distinction this gate protects.

Fix a hit by one of:
  * use the type the captures show for that field, or
  * add the type to `sct_types` in capture_legend.json with conf+src, if you have RE'd it, or
  * mark the site UNATTESTED and say why it cannot be resolved yet.
"""
import json, os, re, sys
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)

HERE = os.path.dirname(os.path.abspath(__file__))
LEG  = os.path.join(HERE, "capture_legend.json")
MON  = fwsrc.MON
FILES = ["sct.inc.c", "voice.inc.c", "voice_paths.inc.c", "engine.inc.c", "mode_dmr.inc.c",
         "audio.inc.c", "rf.inc.c", "arm_table.inc.c"]
CTX = 14           # a marker may sit above a multi-line explanation block


def main():
    known = set()
    for k in (json.load(open(LEG)).get("sct_types") or {}):
        if k.startswith("0x"):
            known.add(int(k, 16))
    if not known:
        print("sct types: capture_legend.json has no sct_types table"); return 1

    bad = []
    for fn in FILES:
        path = fwsrc.path(fn)
        if not os.path.exists(path):
            continue
        lines = open(path).read().split("\n")
        for i, ln in enumerate(lines):
            for m in re.finditer(r'sct_send(?:_at|_raw)?\s*\(\s*(0[xX][0-9a-fA-F]+)\s*[uU]?\s*,', ln):
                ty = int(m.group(1), 16)
                if ty in known:
                    continue
                ctx = "\n".join(lines[max(0, i - CTX): i + 2])
                if "UNATTESTED" in ctx:
                    continue
                bad.append((fn, i + 1, ty, ln.strip()[:78]))
    if bad:
        print("sct types: packet TYPE not recorded in the legend and not marked UNATTESTED:")
        for fn, n, ty, txt in bad:
            print("   %s:%d  type 0x%02x   %s" % (fn, n, ty, txt))
        print("   known types: %s" % ", ".join("0x%02x" % t for t in sorted(known)))
        return 1
    print("sct types: every literal send type is legend-recorded or explicitly UNATTESTED (%d known)"
          % len(known))
    return 0




def selftest():
    """Fault injection via the shared gateproof harness — the invented 0x08 type, re-created."""
    import gateproof
    return gateproof.prove(__file__, [
        # 0x08 is the exact byte this gate was written for: named in a comment, in no capture.
        ("a send with the invented 0x08 type byte", "mode_dmr.inc.c", None,
         "\nstatic void zz_selftest_ty(void){ sct_send(0x08, 0, 0); }\n"),
        # POSITIVE CONTROL: the UNATTESTED escape hatch. If it rotted, an honestly-marked
        #   experiment would be blocked and the marker would stop being usable.
        ("...the same send, explicitly marked UNATTESTED", "mode_dmr.inc.c", None,
         "\n/* UNATTESTED: selftest probe, never sent on a radio */\n"
         "static void zz_selftest_ok(void){ sct_send(0x08, 0, 0); }\n", False),
    ])


if __name__ == "__main__":
    sys.exit(selftest() if "--selftest" in sys.argv else main())

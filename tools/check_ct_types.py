#!/usr/bin/env python3
"""Gate that every AESFH_CT_* control-message type is distinct — they select the per-type subkey.

The types live in TWO separate enums in control.h: the first one reads as a complete list, and the call-setup enum sits
~100 lines further down under its own heading. Reading the first and picking "the next free value" is the obvious
mistake (a TIMEREQ/TIMERESP pair added at 0x30/0x31, already CALL/CALL_ACK).

A collision is not cosmetic: the TYPE selects the per-type subkey AND is what a receiver checks to
decide how to parse a payload, so two types sharing a byte authenticate under the same key and can
be confused for one another by anything that does not also check the length.

The check is trivial; the value is that it runs on every build and cannot be forgotten.
"""
import re, sys, pathlib, collections

HDR = pathlib.Path(__file__).resolve().parents[1] / "crypto-core" / "control.h"
PAT = re.compile(r"\b(AESFH_CT_[A-Z0-9_]+)\s*=\s*(0x[0-9a-fA-F]+|\d+)")

def main() -> int:
    src = HDR.read_text(errors="replace")
    # strip comments so a value mentioned in prose cannot masquerade as a definition
    src = re.sub(r"/\*.*?\*/", " ", src, flags=re.S)
    src = re.sub(r"//.*?$", " ", src, flags=re.M)
    seen = collections.defaultdict(list)
    for m in PAT.finditer(src):
        seen[int(m.group(2), 0)].append(m.group(1))
    dupes = {v: n for v, n in seen.items() if len(n) > 1}
    if dupes:
        print("check_ct_types: FAIL — control-message TYPE values collide:")
        for v, names in sorted(dupes.items()):
            print("  0x%02X used by: %s" % (v, ", ".join(names)))
        print("\nThe TYPE selects the per-type subkey and drives payload parsing, so two types on one\n"
              "byte authenticate under the same key. Pick a free value — and note the types are\n"
              "declared in MORE THAN ONE enum in control.h, so read the whole file, not the first list.")
        return 1
    if len(seen) < 5:
        print("check_ct_types: FAIL — only %d type(s) found; the parse is broken, not the header." % len(seen))
        return 1
    print("check_ct_types: PASS — %d control-message types, all distinct" % len(seen))
    return 0



def selftest():
    """Fault injection via the shared gateproof harness — a type collision, re-created."""
    import gateproof
    return gateproof.prove(__file__, [
        # TIMEREQ written as 0x30, already CALL: the obvious-mistake collision.
        ("TIMEREQ collides with CALL", "../../crypto-core/control.h",
         "AESFH_CT_TIMEREQ      = 0x40,", "AESFH_CT_TIMEREQ      = 0x30,"),
        ("a collision INSIDE one enum, not across the two", "../../crypto-core/control.h",
         "AESFH_CT_PRESENCE_ACK = 0x02,", "AESFH_CT_PRESENCE_ACK = 0x01,"),
        # POSITIVE CONTROL: a genuinely free value must pass, or adding a type would be blocked.
        ("a new value that collides with nothing", "../../crypto-core/control.h",
         "AESFH_CT_TIMEREQ      = 0x40,", "AESFH_CT_TIMEREQ      = 0x7E,", False),   # not 0x50: that is PING
    ])


if __name__ == "__main__":
    sys.exit(selftest() if "--selftest" in sys.argv else main())

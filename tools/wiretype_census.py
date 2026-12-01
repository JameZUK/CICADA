"""wiretype_census.py — what wire TYPE does stock actually send each SCT field with, per the captures.

A static census of all 115 field-queue call sites in the D878 image pairs each field id with the nearest preceding
set-type argument, and concludes that stock hardcodes TYPE 0x00 for ~14 fields that hw_wire_type() sends as the MODE
type (0x05 in DMR). That scan alone is not enough to act on: the type is not cosmetic — stock's frame builder BRANCHES
on it (bit 0x40 = 5-byte relay form, bit 0x20 = truncated/query) — and a nearest-preceding-call heuristic misreads any
sender whose type is set in its CALLER or across a branch.

THIS TOOL DOES NOT RE-RUN THE SCAN. It reads stock's OWN WIRE — the decoded HPI-TX frames in the capture set — and
reports, per field, every type stock was OBSERVED to send it with. That turns an inference into a measurement for every
field that appears, and says NOT OBSERVED for every field that does not, rather than guessing.

Note: WHAT THIS CAN AND CANNOT SETTLE.
  · HPI-TX ONLY. HPI-RX frames are the SCT's replies and echo the type back; counting them would
    double every observation and could make a one-sided send look corroborated.
  · The captures are DMR-mode operations (a real TX key-down and a real RX call). So an observed
    type 0x05 IS the mode type here, and cannot be distinguished from "a field that follows the
    mode" without an analog capture. A field seen ONLY as 0x00 across a DMR operation is the
    load-bearing result: the firmware sends it 0x05 there, and stock does not.
  · A field absent from these captures is UNPROVEN, not disproven. Stock only sends what those
    operations needed.

THE CAPTURE SET IS THE COMPLETE STOCK HPI-TX POPULATION — VERIFIED, NOT ASSUMED. Two of the sources are canonical
extracts whose headers say `pre=5ms post=200ms`, which reads like a WINDOW onto a much larger stream (3.4 MB and 3.7 MB
of raw). If it were, every NOT OBSERVED verdict would be an artefact of the slice — the "compare the same window" trap
(R-M4), in the one place it would be invisible. So both raws were decoded IN FULL with `iocap_decode.py --flat` and
counted:
      the stock TX stream raw   83,680 records -> 404 HPI-TX  (extract also 404)
      the stock RX call raw     94,263 records -> 108 HPI-TX  (extract also 108)
The extracts are HPI-filtered, so they already hold EVERY HPI-TX frame in those streams; the ~178k other records are
GPIO/RF. And none of the ten unobserved fields appears anywhere in either full decode. The verdicts therefore stand
against the complete data, not against an excerpt.
  · Frames flagged TRUNC by the decoder are still counted: truncation affects the PAYLOAD tail, and
    the type/field bytes sit in the header before the cut.

Usage:  wiretype_census.py            # the table + the verdict against hw_wire_type()
        wiretype_census.py --selftest # parse/verdict logic against synthetic lines
"""
import os, re, sys, collections
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)
import private_ref   # a reference that is not distributed: required in the maintainer's tree, SKIPPED in a public one

HERE = os.path.dirname(os.path.abspath(__file__))
CAPS = private_ref.path("captures")
ROOT = os.path.dirname(CAPS)
ENG  = fwsrc.path("engine.inc.c")

LINE = re.compile(r"HPI-TX\s+len=\d+\s+type=([0-9a-fA-F]{2})\s+field=([0-9a-fA-F]{2})")

# The mode type these DMR captures were taken in. hw_sct_type() returns this in MODE_DMR, so it is
# what "the firmware sends the mode type" MEANS for this comparison. Named, not spelled inline, because a
# type that is neither this nor 0x00 is a THIRD case and must not be mistaken for agreement.
DMR_MODE_TYPE = 0x05

# THE CLAIM UNDER TEST. The static census — every field-queue call site paired with the nearest preceding set-type
# argument — says stock hardcodes type 0x00 for these, while hw_wire_type() sends them the mode type. It is an
# INFERENCE from a heuristic that misreads any sender whose type is set in its caller or across a branch, which is
# exactly why it must not be acted on alone. Listed here to be CHECKED against the wire, not to be believed.
CENSUS_CLAIMS_T00 = [0x01, 0x02, 0x05, 0x06, 0x0a, 0x12, 0x14, 0x15, 0x16, 0x2e, 0x3b, 0x73, 0x79]


def sources():
    """Every decoded capture file that carries HPI-TX lines."""
    out = []
    for dirpath, _dirs, files in os.walk(CAPS):
        for fn in files:
            if not fn.endswith((".seq", ".txt")):
                continue
            p = os.path.join(dirpath, fn)
            try:
                with open(p, errors="replace") as f:
                    if "HPI-TX" in f.read():
                        out.append(p)
            except OSError:
                pass
    return sorted(out)


def observe(paths):
    """-> field -> type -> [count, {source basenames}]"""
    seen = collections.defaultdict(lambda: collections.defaultdict(lambda: [0, set()]))
    skipped = 0            # HPI-TX lines the frame regex did not match — see the report
    for p in paths:
        with open(p, errors="replace") as f:
            for ln in f:
                m = LINE.search(ln)
                if not m:
                    if "HPI-TX" in ln:
                        skipped += 1
                    continue
                fld, ty = int(m.group(2), 16), int(m.group(1), 16)
                rec = seen[fld][ty]
                rec[0] += 1
                rec[1].add(os.path.basename(p))
    return seen, skipped


def ours():
    """-> the set of fields hw_wire_type() forces to type 0x00, read from the C (never retyped here)."""
    src = open(ENG).read()
    m = re.search(r"static uint8_t hw_wire_type\(uint8_t field\)\s*\{(.*?)\n\}", src, re.S)
    if not m:
        return None
    body = m.group(1)
    t00 = set()
    for mm in re.finditer(r"if\s*\(\s*field\s*==\s*(0x[0-9a-fA-F]+)u?\s*\)\s*return\s*0x00u?", body):
        t00.add(int(mm.group(1), 16))
    # Note: ONLY the case-run that actually RETURNS 0x00. Collecting every `case` before `default:` would record a
    # future `case 0x50u: return 0x40u;` inside the same switch as a t00 field — a fail-open in the direction of
    # "agreement with stock", the worst direction for a tool whose whole job is to find disagreements.
    sw = re.search(r"switch\s*\(field\).*?\{(.*?)default:", body, re.S)
    if sw:
        pend = []
        for tok in re.finditer(r"case\s+(0x[0-9a-fA-F]+)u?\s*:|return\s+([^;]+);", sw.group(1)):
            if tok.group(1) is not None:
                pend.append(int(tok.group(1), 16))
            else:
                if "0x00" in tok.group(2):
                    t00.update(pend)
                pend = []
    return t00


def main():
    paths = sources()
    if not paths:
        print("wiretype_census: no decoded captures with HPI-TX lines under %s" % CAPS)
        return 2
    seen, skipped = observe(paths)
    t00 = ours()
    if t00 is None:
        print("wiretype_census: could not parse hw_wire_type() from engine.inc.c")
        return 2

    print("wiretype_census — stock's OWN wire, %d capture file(s), HPI-TX only" % len(paths))
    for p in paths:
        print("   %s" % os.path.relpath(p, ROOT))
    total = sum(c[0] for f in seen for c in seen[f].values())
    print("   %d HPI-TX frames, %d distinct fields" % (total, len(seen)))
    # ⓘ NOT silent. The captures carry THREE HPI-TX shapes: per-frame lines (parsed), a `N HPI-TX f=xx`
    # tally footer, and a `totals:` summary. The latter two are correctly skipped — they carry no type
    # byte — but an unreported skip count would hide a genuine format change that dropped real frames.
    print("   %d HPI-TX line(s) skipped as non-frame (tally/summary/header)\n" % skipped)

    print("  field  types stock sent (count)          ours      verdict")
    print("  -----  ------------------------------    -------   ---------------------------------")
    agree = disagree = varies = other = 0
    for fld in sorted(seen):
        tys = seen[fld]
        desc = " ".join("%02x(%d)" % (t, tys[t][0]) for t in sorted(tys))
        we_t00 = fld in t00
        ourstr = "t00" if we_t00 else "mode"
        only = sorted(tys)[0] if len(tys) == 1 else None
        if len(tys) > 1:
            verdict = "VARIES on the wire — NOT a per-field constant"
            varies += 1
        elif only == 0x00:
            if we_t00:
                verdict = "t00 confirmed, we agree"; agree += 1
            else:
                verdict = "STOCK SENDS t00, WE SEND THE MODE TYPE"; disagree += 1
        elif only == DMR_MODE_TYPE:
            if we_t00:
                verdict = "STOCK SENDS %02x, WE FORCE t00" % only; disagree += 1
            else:
                verdict = "mode-type confirmed, we agree"; agree += 1
        else:
            # Note: NEITHER t00 NOR THE MODE TYPE. Testing only `0x00 in tys` would report a field stock sends as 0x40
            # or 0x62 as agreement with hw_sct_type()'s 0x05, which it plainly is not; the two cases seen are 0x00 (the
            # codec relay) and 0x1f.
            verdict = "⚠ NEITHER t00 NOR MODE (%02x) — a dedicated type, check its sender" % only
            other += 1
        print("   0x%02x  %-30s  %-7s   %s" % (fld, desc, ourstr, verdict))

    # ---- the census's claims, one line each, against what stock actually sent ----
    print("\n  STATIC-CENSUS CLAIMS (stock hardcodes t00) vs the wire:")
    conf = ref = unob = 0
    for fld in CENSUS_CLAIMS_T00:
        tys = seen.get(fld)
        if not tys:
            print("   0x%02x  NOT OBSERVED — unproven either way (stock never sent it in these ops)" % fld)
            unob += 1
        elif set(tys) == {0x00}:
            print("   0x%02x  ✅ CONFIRMED t00 on the wire (%d frames)" % (fld, tys[0x00][0]))
            conf += 1
        else:
            print("   0x%02x  REFUTED — stock sent %s, not t00" %
                  (fld, " ".join("%02x(%d)" % (t, tys[t][0]) for t in sorted(tys))))
            ref += 1
    print("  claims: confirmed=%d  REFUTED=%d  not-observed=%d" % (conf, ref, unob))

    unseen = sorted(f for f in t00 if f not in seen)
    print("\n  our t00 set NOT observed in any capture (unproven either way): %s"
          % (" ".join("0x%02x" % f for f in unseen) if unseen else "(none)"))
    print("  agree=%d  disagree=%d  varies=%d  dedicated-type=%d" % (agree, disagree, varies, other))

    # ── --check: FAIL the build when the firmware's map contradicts the measured wire ──────────────
    # `wiretypecheck` runs the comparison, not only the tool's parse traps: without it nothing in the build compares
    # hw_wire_type() against stock's own bus, so a wrong entry (what 0x79 would have been, had the static scan been
    # trusted) has no gate behind it.
    # Note: NOT-OBSERVED fields are NOT a failure: unproven is not the same as wrong. Only an
    # actual contradiction with an observed field fails.
    if "--check" in sys.argv:
        if disagree:
            print("\nwiretype_census: FAIL — %d field(s) where hw_wire_type() CONTRADICTS the\n"
                  "  measured stock wire (see the lines above). Either the map is wrong, or a\n"
                  "  new capture has changed what stock does. Do not 'fix' this by editing the\n"
                  "  expectation — re-read the census." % disagree)
            return 1
        print("wiretype_census: OK — %d field(s) agree with the wire, 0 contradictions" % agree)
    return 0


def selftest():
    """Parse + verdict logic against synthetic lines, including the traps."""
    import tempfile
    ok = True
    def ck(c, w):
        nonlocal ok
        print("  %s  %s" % ("ok  " if c else "FAIL", w))
        ok = ok and c
    with tempfile.TemporaryDirectory() as d:
        p = os.path.join(d, "t.seq")
        open(p, "w").write(
            "    +0.000  HPI-TX    len=8 type=00 field=02 84a9\n"
            "    +0.000  HPI-RX    len=7 type=05 field=02 84a9\n"        # RX must be IGNORED
            "    +0.000  HPI-TX    len=8 type=05 field=19 84a9\n"
            "    +0.000  HPI-TX    len=8 type=00 field=19 84a9\n"        # 0x19 VARIES
            "    +0.000  HPI-TX    len=7 type=00 field=3e 84a9  ⚠TRUNC stored=7 declared=8(-1)\n")
        seen, _sk = observe([p])
        ck(seen[0x02].keys() == {0x00}, "HPI-RX is ignored (0x02 stays t00-only despite an RX at 05)")
        ck(set(seen[0x19].keys()) == {0x00, 0x05}, "a field sent with two types is recorded as both")
        ck(seen[0x3e][0x00][0] == 1, "a ⚠TRUNC frame is still counted (type/field precede the cut)")
        ck(0x17 not in seen, "a field never sent is absent, not zero")
    t = ours()
    ck(t is not None and 0x08 in t and 0x10 in t, "hw_wire_type()'s t00 set parses (0x08, 0x10 present)")
    ck(t is not None and 0x19 not in t, "...and a mode-type field is not in it")

    # THE FAIL-OPEN THIS PARSER GUARDS AGAINST. Collecting every `case` before `default:` counts a case returning
    # something OTHER than 0x00 as a t00 field — an error biased toward agreement with stock, the worst direction for a
    # tool built to find disagreements.
    import tempfile as _tf
    with _tf.TemporaryDirectory() as d2:
        fake = os.path.join(d2, "engine.inc.c")
        open(fake, "w").write(
            "static uint8_t hw_wire_type(uint8_t field){\n"
            "    if(field == 0x10u) return 0x00u;\n"
            "    switch(field){\n"
            "        case 0x2au: case 0x70u: return 0x00u;\n"
            "        case 0x50u: return 0x40u;\n"        # must NOT be read as t00
            "        default: return hw_sct_type();\n"
            "    }\n}\n")
        global ENG
        real, ENG = ENG, fake
        t2 = ours()
        ENG = real
    ck(t2 == {0x10, 0x2a, 0x70},
       "a switch case returning 0x40 is NOT collected as t00 (got %s)" % sorted(t2))

    # THE CROSS-CHECK AGAINST REAL DATA. Two canonical captures carry the decoder's OWN per-field tally
    # ("N HPI-TX f=xx") alongside the per-frame lines. These counts must equal them — an independent answer produced by
    # a different tool from the same bytes. This catches a regex regression that silently drops frames, which a
    # self-consistent parser cannot notice.
    if not private_ref.find(CAPS, "the stock captures"):      # a public tree: the synthetic cases above alone
        print("selftest: %s" % ("PASS" if ok else "FAIL"))
        return 0 if ok else 1
    import re as _re
    checked = mism = 0
    for f in sources():
        want = {}
        for ln in open(f, errors="replace"):
            mm = _re.search(r"^\s*(\d+)\s+HPI-TX f=([0-9a-fA-F]{2})", ln)
            if mm:
                want[int(mm.group(2), 16)] = int(mm.group(1))
        if not want:
            continue
        got, _ = observe([f])
        for fld, n in want.items():
            checked += 1
            if sum(c[0] for c in got.get(fld, {}).values()) != n:
                mism += 1
    ck(checked >= 20 and mism == 0,
       "per-field counts match the decoder's own tally on real captures (%d compared, %d mismatch)"
       % (checked, mism))
    print("selftest: %s" % ("PASS" if ok else "FAIL"))
    return 0 if ok else 1


if __name__ == "__main__":
    if "--selftest" not in sys.argv:             # the selftest's synthetic cases run everywhere
        private_ref.need(CAPS, "the stock captures")
    sys.exit(selftest() if "--selftest" in sys.argv else main())

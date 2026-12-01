#!/usr/bin/env python3
"""check_field_len — gate SCT field on-wire lengths against the D878 stock table.

TWO CHECKS, because there are two ways to get this wrong:

  1. LEGEND vs BINARY. capture_legend.json's `sct_field_len` must equal the table stock actually
     uses (array of {id,len} pairs at flash 0x080de48a, consumed by sct_hpi_frame_build). Re-derived
     from d878uv_v400_stock_raw.bin on every build, so the legend cannot drift from the radio.

  2. FIRMWARE vs LEGEND. Every fixed-length S_RAW(...) entry in the DMR arm tables must send exactly
     that many bytes. A field whose byte count disagrees with stock's table is malformed at the
     source: the SCT reads the wrong number of payload bytes and everything after it in the packet
     shifts. That failure is silent -- it looks like a value bug, not a framing bug.

WHY A GATE AND NOT A NOTE: this is a table of hardware constants lifted from another binary, which
CLAUDE.md requires to ship with its own gate (the check_rf_init.py pattern), and the arm tables are
edited often.

EXCLUSIONS, all deliberate:
  * types with bit 0x20 (0x20 RELAY_READ, 0x23 QUERY) bypass the table -- payload is forced.
  * type 0x40 (codec relay) always carries exactly 5 payload bytes, checked separately here.
  * the `_dynamic` fields get a runtime adjust, so their table value is a floor; a fixed-length
    S_RAW for one of those is checked as ">= base" rather than "==".
"""
import json, os, re, sys
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)
import private_ref   # a reference that is not distributed: required in the maintainer's tree, SKIPPED in a public one

HERE = os.path.dirname(os.path.abspath(__file__))
BIN  = private_ref.D878_IMAGE
LEG  = os.path.join(HERE, "capture_legend.json")
ARM  = fwsrc.path("mode_dmr.inc.c")
TBL_FLASH, APP_BASE = 0x080de48a, 0x08004000       # {id,len} pairs; len is at +1


def from_binary():
    b = open(BIN, "rb").read()
    off = TBL_FLASH - APP_BASE
    ids = [b[off + f * 2] for f in range(0x80)]
    if ids != list(range(0x80)):
        bad = next(f for f in range(0x80) if ids[f] != f)
        raise SystemExit("field len: table SELF-CHECK failed at fid 0x%02x (id column reads 0x%02x).\n"
                         "           Wrong address or wrong binary -- refusing to trust the lengths."
                         % (bad, ids[bad]))
    return {f: b[off + 1 + f * 2] for f in range(0x80)}


def main():
    stock = from_binary()
    leg = json.load(open(LEG)).get("sct_field_len")
    if not leg:
        print("field len: capture_legend.json has no sct_field_len table"); return 1
    dyn = set(int(k, 16) for k in (leg.get("_dynamic") or {}) if k.startswith("0x"))

    bad = []
    for f in range(0x80):
        want, got = stock[f], leg.get("0x%02x" % f)
        if want == 0:
            if got is not None: bad.append((f, "absent", got))
        elif got != want:
            bad.append((f, want, got))
    if bad:
        print("field len: LEGEND DIFFERS from the D878 table:")
        for f, w, g in bad[:20]:
            print("   fid 0x%02x  stock=%-8s legend=%s" % (f, w, g))
        print("   regenerate sct_field_len in capture_legend.json from the image.")
        return 1

    src = open(ARM).read()
    prob, checked = [], 0
    for m in re.finditer(r'S_RAW\s*\(([^)]*)\)', src):
        parts = [p.strip() for p in m.group(1).split(',')]
        if len(parts) < 2:
            continue
        try:
            ty, fid = int(parts[0], 16), int(parts[1], 16)
        except ValueError:
            continue
        n = 1 + (len(parts) - 2)                       # field id + payload bytes
        if ty & 0x20:
            continue                                    # QUERY/relay types bypass the table
        checked += 1
        if ty == 0x40:
            if len(parts) - 2 != 5:
                prob.append("type 40 relay fid %02x: %d payload bytes, stock always sends 5"
                            % (fid, len(parts) - 2))
            continue
        want = stock.get(fid, 0)
        if want == 0:
            prob.append("fid %02x: not a field stock ever sends (table length 0)" % fid)
        elif fid in dyn:
            if n < want:
                prob.append("fid %02x: %d bytes, below stock's floor of %d (dynamic field)" % (fid, n, want))
        elif n != want:
            prob.append("fid %02x: we send %d bytes, stock sends %d" % (fid, n, want))
    if prob:
        print("field len: FIRMWARE arm tables disagree with stock (%s):" % os.path.basename(ARM))
        for p in prob:
            print("   " + p)
        return 1
    print("field len: legend matches the D878 table (%d fields); %d arm entries all match stock"
          % (len([k for k in leg if k.startswith('0x')]), checked))
    return 0




def selftest():
    """Fault injection via the shared gateproof harness — both halves: legend-vs-image, arm-vs-legend."""
    import gateproof
    return gateproof.prove(__file__, [
        ("an arm entry one byte SHORT of stock's length", "mode_dmr.inc.c",
         "S_RAW(0x05, 0x79, 0x41,0x40,0x42,0x44,0x08),",
         "S_RAW(0x05, 0x79, 0x41,0x40,0x42,0x44),"),
        ("an arm entry one byte LONG", "mode_dmr.inc.c",
         "S_RAW(0x00, 0x2d, 0x01),", "S_RAW(0x00, 0x2d, 0x01,0x00),"),
        # ★ 2026-09-17 RE-ANCHORED AS AN INSERTION. This injection used to MUTATE the entry's
        # S_RAW(0x40, 0x00, 0x01,0x12,...) line, and that line no longer exists: the DMR entry's
        # codec relays are engine fields now, so codec_relay_wr BUILDS the six-byte record
        # ({0,page,reg,val,0,0}, voice.inc.c:252) and a wrong payload length is unrepresentable on
        # that path. audit_gates caught the dead anchor — "SELFTEST BROKEN: anchor absent" — which
        # is the meta-gate doing exactly its job.
        # The LENGTH CHECK ITSELF IS KEPT AND STILL PROVEN, because nothing stops a future hand-
        # written raw relay from reappearing; deleting the check because today's callers are all
        # generated is how a guard quietly stops guarding. So the fault is now INSERTED rather than
        # edited in place — the gate must reject a malformed raw relay wherever it comes from.
        ("a type-0x40 codec relay with 4 payload bytes, not 5", "mode_dmr.inc.c", None,
         "\n/* zz_selftest: a hand-written raw codec relay, one payload byte short */\n"
         "static const arm_step zz_selftest_shortrelay[] = {\n"
         "    S_RAW(0x40, 0x00, 0x01,0x12,0x04,0x00),\n"
         "};\n"),
        ("the LEGEND edited away from the D878 image", "../../tools/capture_legend.json",
         '"sct_field_len"', '"sct_field_len_DISABLED"'),
        # ★ POSITIVE CONTROL: only the comment changes. A gate that fired here would freeze the
        #   table's formatting rather than its lengths.
        ("...a comment-only edit on a checked entry", "mode_dmr.inc.c",
         "/* CODEC_SELECT           */", "/* CODEC_SELECT (selftest)*/", False),
    ])


if __name__ == "__main__":
    private_ref.need(BIN)
    sys.exit(selftest() if "--selftest" in sys.argv else main())

#!/usr/bin/env python3
"""check_tx_keydown — the DMR keydown's AT1846S writes vs STOCK'S OWN CAPTURED KEY-DOWN.

The DMR channel ENTRY is verified against stock byte-for-byte (check_dmr_entry) and the RX ARM is verified
(check_rx_arm); this gate covers the keyed TX path. `digital_tx_at1846_fork()` is ~40 register writes that decide the
transmitted signal, so "is the keyed path stock-faithful?" needs a machine answer.

THE REFERENCE: a captured stock D878 key-down, anchored on tx_on, window -5 ms .. +60 ms, 36 RF-WR rows. AT1846S only;
the SCT arm happens before this window (the capture contains zero HPI rows), which is why this gate covers the RFIC and
not dmr_tx_arm.

Note: THE WINDOW IS THE WHOLE POINT OF THE DEVIATIONS BELOW. -5 ms does not reach stock's MODE ENTRY, so a register
stock sets at entry looks "extra" here when this firmware sets it at keydown. That is a DIFFERENCE IN WHERE, not in
WHAT, and it is declared as such rather than silently allowed. A reference that stops short does not report "I cannot
see this" — it PASSES (an entry capture that ends one record before an omission cannot catch it).

WHAT IS CHECKED, and what is deliberately NOT:
  + every register stock writes at keydown, the firmware writes too  (MISSING = fail)
  + with stock's value                                               (VALUE  = fail unless declared)
  + every register the firmware writes is one stock writes           (EXTRA  = fail unless declared)
  + stock's DIGITAL MAP — which the key-down runs just before this capture's -5 ms edge, and the digital receive runs
    too — IN ORDER, BOTH BANDS, BOTH CHIPS, against digital_rx_dsp_block (the whole function) and the fork's leading 31
    writes (map_check).
  - ORDER of the in-window writes is NOT checked. The writes carry conditionals (vhf?:, band splits) that a textual
    parse cannot sequence faithfully, and a gate that pretends to check order while guessing at branches is worse than
    one that says plainly which half it covers (R-C5).
"""
import re, sys, pathlib
import os
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)
import private_ref   # a reference that is not distributed: required in the maintainer's tree, SKIPPED in a public one

HERE = pathlib.Path(__file__).resolve().parents[1]
SEQ  = pathlib.Path(private_ref.path("captures/canonical/stock_tx_keydown.seq"))
RF   = pathlib.Path(fwsrc.path("rf.inc.c"))
FN   = "digital_tx_at1846_fork"

# Symbols the firmware's writes use instead of literals. Resolved from their own declarations in rf.inc.c so the gate
# cannot drift from the firmware by carrying a stale copy (P1) — if a default changes, this gate sees the new value and
# judges THAT.
SYMS = {"g_dmr_reg41": None, "g_dmr_reg44": None}

# reg -> (ours, why). A deviation costs a line and a sentence, which is the point.
DEVIATIONS = {
    # these four are written by stock's KEY itself, through the shared digital map ("freq -> map -> 0x0A/0x44/0x64"),
    # just BEFORE this capture's -5 ms edge (it opens on that map's 0x34) — not at mode entry. Their VALUES — both
    # bands, both chips — are checked against stock's map by map_check() below, since this window cannot see them.
    "13": "written by stock's key-down map at1846s_map_digital just before the -5 ms edge; value checked by map_check (chip arm).",
    "15": "as 0x13 — key-down map, before the window; value checked by map_check.",
    "32": "as 0x13 — key-down map, before the window; value checked by map_check (both bands).",
    "33": "as 0x13 — key-down map, before the window; per-band value checked by map_check (VHF 0x44DD / UHF 0x44D5).",
    "40": "DIGITAL ROUTE SELECT: bit0=1 = DC-coupled 'low-freq-audio' modulation (FM uses 0x30). ✅ RE-"
          "CONFIRMED in the same chan_setup branch as 0x58: stock's digital leg writes "
          "0x40=0x31, ours matches. Stock does it at ENTRY, we do it at KEYDOWN — a difference in WHERE.",
    "58": "✅ RESOLVED BY RE, not merely declared. Stock's chan_setup (D878 channel setup): "
          "if ((*(byte*)(active_channel+8) & 3) == 0) { 0x58=0x8085; 0x40=0x30; }  else { 0x58=0x80e5; "
          "0x40=0x31; } — i.e. 0x80E5 IS stock's DIGITAL value and is exactly what we write. Raised as a "
          "TX-audio-tone suspect because stock's key-down never writes 0x58 and this capture's -5 ms edge "
          "CANNOT show a mode-entry write. An absence in a truncated window proves nothing; only the "
          "binary could settle it, and it did. It remains listed here because stock writes it at ENTRY "
          "and we write it at KEYDOWN — a difference in WHERE.",
    "30": "TX_ON. Stock writes 0x30=0x4006 then 0x4046 to key; we do too — but from the ENGINE, as the "
          "managed field F_TXON (engine.inc.c), not from this fork. Keying is the engine's job and "
          "deliberately not the register table's, so it is absent HERE and present on the radio. "
          "(check_tx_precondition + keydowncheck cover the keying path itself.)",
    "59": "TX DEVIATION, LOAD-THEN-ZERO — and WE DO IT. Stock writes 0x0C50, then 0x64 and 0x4E, then "
          "the final value ~300 us later: the shape of a latch load. We match, unconditionally."
          "\n"
          "          ⛔ CORRECTION (mine, same day): this entry previously said the LOAD was 'behind "
          "g_dmr_devlatch which DEFAULTS 0' and called it a real difference from stock. FALSE — the knob "
          "was declared `= 1` and had been ON since 2026-08-22, adopted precisely BECAUSE it is what "
          "stock does. I read a comment describing the original A/B state instead of the declaration. "
          "The knob has since been removed entirely (R-S4: a lever with one correct position is not a "
          "knob, it is the implementation).\n"
          "          ⚠ Our final 0x59 is computed (rf_tx_dev59/g_dmr_txdev) so this gate cannot check "
          "that VALUE. The measured eye can, and does: RATIO 4.024 vs a fresh stock 4.023 at n=4.",
    "0a": "0x4381 is the BLOCK-A modulator preamble; stock's captured 0x0A writes in-window are the "
          "0x3B81/0x3BA1 pair, which we also make. Ours additionally seeds 0x4381 first.",
}

def stock():
    """reg -> ordered list of values stock writes in the key-down window."""
    out = {}
    for ln in SEQ.read_text().splitlines():
        m = re.match(r"\s*[-+][\d.]+\s+RF-WR\s+reg\s+([0-9a-f]{2})\s*=\s*([0-9a-f]{4})", ln)
        if m:
            out.setdefault(m.group(1).lower(), []).append(m.group(2).lower())
    if not out:
        print("check_tx_keydown: the reference capture parsed to NOTHING — its format changed. "
              "Fix the parser; a gate that reads an empty reference passes everything.")
        sys.exit(1)
    return out

def ours():
    src = RF.read_text()
    for s in SYMS:
        m = re.search(r"static\s+uint16_t\s+%s\s*=\s*(0x[0-9A-Fa-f]+)" % s, src)
        if m: SYMS[s] = int(m.group(1), 16)
    i = src.index("static void %s(" % FN)
    j = src.index("\nstatic ", i + 10)
    out, unresolved = {}, []
    for m in re.finditer(r"at1846_write\(\s*(0x[0-9A-Fa-f]{2})\s*,\s*([^;]+?)\)\s*;", src[i:j]):
        reg = "%02x" % int(m.group(1), 16)
        raw = m.group(2).strip()
        val = None
        if re.fullmatch(r"0x[0-9A-Fa-f]+u?", raw):
            val = int(raw.rstrip("uU"), 16)
        elif raw in SYMS and SYMS[raw] is not None:
            val = SYMS[raw]
        else:                                    # vhf?A:B — take the UHF leg (the bench runs 440 MHz)
            t = re.fullmatch(r"vhf\s*\?\s*(0x[0-9A-Fa-f]+)\s*:\s*(0x[0-9A-Fa-f]+)", raw)
            if t: val = int(t.group(2), 16)
        if val is None:
            # Note: VALUE UNKNOWN IS NOT "NOT WRITTEN". Dropping the write here would make reg 0x64 — which IS written,
            # via dmr_reg64_wire() — report as MISSING: a false alarm, and false alarms teach people to ignore a gate.
            # Record the register as written-with-unknown-value so MISSING cannot fire on it, and skip only the VALUE
            # check, loudly.
            unresolved.append((reg, raw))
            out.setdefault(reg, [])
            continue
        out.setdefault(reg, []).append("%04x" % val)
    return out, unresolved

MODE_DMR = pathlib.Path(fwsrc.path("mode_dmr.inc.c"))

def pm_fresh_violations():
    """every key arm that writes PROCESS_MODE=02 must FORGET its gate shadow first. Stock never skips the write;
    through the dirty-field gate, a key from an RX-promoted SCT (already PM=02) sends no PM and the SCT refuses every
    LC burst of the over."""
    txt = MODE_DMR.read_text()
    bad = []
    for m in re.finditer(r"ARM_TABLE\((\w+),(.*?)\n\);", txt, re.S):
        name, body = m.group(1), m.group(2)
        steps = [l.strip() for l in body.split("\n") if re.match(r"\s*S_[A-Z]+\s*\(", l)]
        for i, st in enumerate(steps):
            if re.match(r"S_FIELD\s*\(\s*F_PROCMODE\s*,\s*0x02\s*\)", st):
                if i == 0 or not re.match(r"S_CALL\s*\(\s*dmr_s_pm_fresh\s*\)", steps[i - 1]):
                    bad.append("PM-GATE %s: S_FIELD(F_PROCMODE, 0x02) is not immediately preceded by "
                               "S_CALL(dmr_s_pm_fresh) — the dirty-field gate can suppress the key's PROCESS_MODE "
                               "(stock always sends it)" % name)
    return bad

# STOCK'S DIGITAL MAP, IN FULL, BOTH LEGS, BOTH FUNCTIONS. ours() keeps only the UHF arm of `vhf ? A : B` (the bench
# runs 440), so the map is compared on its own: digital_rx_dsp_block and the fork's map against the stock function both
# transcribe. Stock's digital arm — what the key-down's "map" step AND the digital receive run:
#   0x13 = (AT1846N) ? 0xB100 : 0xA100;  band split at 300 MHz (30000000 in 10 Hz units).
# Each entry (reg, VHF value, UHF value); "chip" = the 0x13 chip branch, its pair = (AT1846S, AT1846N).
STOCK_ARM = [("0a", 0x4381, 0x4381), ("13", "chip", (0xA100, 0xB100)), ("15", 0x1100, 0x1100),
             ("32", 0x44D5, 0x44D5), ("33", 0x44DD, 0x44D5), ("34", 0x2392, 0x2398),
             ("35", 0x50A9, 0x50A9), ("36", 0x50A9, 0x50A9), ("3c", 0x1A32, 0x1A32), ("41", 0x4006, 0x4006),
             ("3a", 0x40C3, 0x40C3), ("3f", 0x28D0, 0x28D0), ("48", 0x203E, 0x203E), ("50", 0x010B, 0x010B),
             ("56", 0x0B02, 0x0B02), ("60", 0x101E, 0x101E), ("62", 0x0A10, 0x0A10), ("65", 0x2494, 0x2494),
             ("66", 0xEB2E, 0xEB2E), ("7f", 0x0001, 0x0001), ("07", 0x020C, 0x020C), ("08", 0x0214, 0x0214),
             ("09", 0x030C, 0x030C), ("0a", 0x0314, 0x0314), ("0b", 0x0324, 0x0324), ("0c", 0x0344, 0x0344),
             ("0d", 0x1344, 0x1344), ("0e", 0x1B44, 0x1B44), ("0f", 0x3F44, 0x3F44), ("12", 0xE0EB, 0xE0EB),
             ("7f", 0x0000, 0x0000)]
MAP_FUNCS = [("digital_rx_dsp_block_at", True), (FN, False)]   # the implementation (digital_rx_dsp_block wraps it)
                                                               # # (function, whole body = the arm exactly?)


def _writes(src, fn):
    i = src.index("static void %s(" % fn); j = src.index("\nstatic ", i + 10)
    body = re.sub(r"/\*.*?\*/", " ", src[i:j], flags=re.S)
    return [("%02x" % int(m.group(1), 16), m.group(2).strip())
            for m in re.finditer(r"at1846_write\(\s*(0x[0-9A-Fa-f]{2})\s*,\s*([^;]+?)\)\s*;", body)]


def map_check():
    src = RF.read_text()
    hx = lambda t: int(t.rstrip("uU"), 16)
    bad = []
    for fn, whole in MAP_FUNCS:
        w = _writes(src, fn)
        if (len(w) != len(STOCK_ARM)) if whole else (len(w) < len(STOCK_ARM)):
            bad.append("MAP %s: %d writes, stock at1846s_map_digital's digital arm is %d" % (fn, len(w), len(STOCK_ARM)))
        for k, ((reg, raw), (sreg, sv, su)) in enumerate(zip(w, STOCK_ARM)):
            if reg != sreg:
                bad.append("MAP %s write #%d is reg 0x%s, stock's is 0x%s (order or register differs from at1846s_map_digital)"
                           % (fn, k, reg, sreg)); break
            if sv == "chip":
                t = re.fullmatch(r"rf_chip_1846n\(\)\s*\?\s*(0x[0-9A-Fa-f]+u?)\s*:\s*(0x[0-9A-Fa-f]+u?)", raw)
                if not t or (hx(t.group(2)), hx(t.group(1))) != su:
                    bad.append("MAP %s reg 0x13: want `rf_chip_1846n() ? 0xB100u : 0xA100u` (stock's rf_is_1846n arm), "
                               "got `%s`" % (fn, raw))
                continue
            t = re.fullmatch(r"vhf\s*\?\s*(0x[0-9A-Fa-f]+u?)\s*:\s*(0x[0-9A-Fa-f]+u?)", raw)
            got = (hx(t.group(1)), hx(t.group(2))) if t else \
                  ((hx(raw), hx(raw)) if re.fullmatch(r"0x[0-9A-Fa-f]+u?", raw) else None)
            if got != (sv, su):
                bad.append("MAP %s reg 0x%s: ours %s, stock at1846s_map_digital VHF 0x%04X / UHF 0x%04X"
                           % (fn, reg, ("VHF 0x%04X / UHF 0x%04X" % got) if got else "`%s`" % raw, sv, su))
    return bad


def main():
    st, (ou, unres) = stock(), ours()
    bad = pm_fresh_violations() + map_check()
    for reg, vals in sorted(st.items()):
        if reg not in ou:
            # DEVIATIONS covers MISSING too: a register stock writes here that the firmware deliberately writes from
            # somewhere else (0x30 keying is the engine's F_TXON) is a declared difference in WHERE, and must be stated
            # rather than silently tolerated — or silently alarmed about.
            if reg not in DEVIATIONS:
                bad.append("MISSING reg 0x%s: stock writes %s at key-down and we never write it — the "
                           "keyed signal is not stock's" % (reg, "/".join(vals)))
            continue
        if not ou[reg]:
            continue                      # written, value not statically resolvable — noted, not judged
        for v in vals:
            if v not in ou[reg] and reg not in DEVIATIONS:
                bad.append("VALUE reg 0x%s: stock writes %s, ours writes %s — declare it in "
                           "check_tx_keydown.py WITH A REASON, or fix it"
                           % (reg, v, "/".join(ou[reg])))
                break
    for reg in sorted(ou):
        if reg not in st and reg not in DEVIATIONS:
            bad.append("EXTRA reg 0x%s = %s: stock's key-down does NOT write it. If stock sets it at "
                       "MODE ENTRY (outside this capture's -5 ms edge) say so in DEVIATIONS; if not, we "
                       "are poking the transmitter with something stock never sends"
                       % (reg, "/".join(ou[reg])))
    if unres:
        for reg, raw in unres:
            print("  note: reg 0x%s written from `%s` — not statically resolvable, NOT CHECKED" % (reg, raw))
    if bad:
        print("TX key-down gate FAILED (%d):" % len(bad))
        for b in bad: print("  " + b)
        return 1
    print("TX key-down gate: %d stock register(s) matched by value; %d declared deviation(s); "
          "%d write(s) not statically resolvable; stock's digital map at1846s_map_digital (%d writes) matched in order on "
          "digital_rx_dsp_block + the fork, both bands, both chips. ⚠ In-window ORDER is not checked (see the docstring)."
          % (len(st), len(DEVIATIONS), len(unres), len(STOCK_ARM)))
    return 0

def selftest():
    """Fault injection — the defects this gate exists to catch."""
    import gateproof
    from gateproof import fw, code_mutant          # code-anchored mutants (comments never anchor an injection)
    rf, md = fw("rf.inc.c"), fw("mode_dmr.inc.c")
    return gateproof.prove(__file__, [
        ("a stock key-down register DELETED from our fork", "rf.inc.c",
         "at1846_write(0x60,0x101E);", ""),
        # the map legs. Anchors carry text unique to ONE function (the fork writes `0x15,0x1100`, the RX block
        # `0x15, 0x1100`): with the same write in both, a mutant can land in digital_rx_dsp_block and report the fork's
        # check "NOT CAUGHT".
        ("the fork's VHF leg of 0x33 is wrong", "rf.inc.c",
         "at1846_write(0x32,0x44D5);\n    at1846_write(0x33, vhf?0x44DD:0x44D5);",
         "at1846_write(0x32,0x44D5);\n    at1846_write(0x33, vhf?0x44D5:0x44D5);"),
        ("the RX block's VHF leg of 0x34 is wrong", "rf.inc.c",
         rf, code_mutant(rf, r"at1846_write\(0x34, vhf\?0x2392:0x2398\);", "at1846_write(0x34, vhf?0x2398:0x2398);",
                         scope=r"static void digital_rx_dsp_block_at\s*\(")),
        ("the fork's 0x13 chip arms swapped", "rf.inc.c",
         rf, code_mutant(rf, r"rf_chip_1846n\(\) \? 0xB100u : 0xA100u", "rf_chip_1846n() ? 0xA100u : 0xB100u",
                         scope=r"static void digital_tx_at1846_fork\s*\(")),
        ("the fork's 0x15 changed (exempt from the window check)", "rf.inc.c",
         "at1846_write(0x15,0x1100);", "at1846_write(0x15,0x1000);"),
        ("the RX block's 0x41/0x3A order swapped", "rf.inc.c",
         "    at1846_write(0x41, 0x4006);\n    at1846_write(0x3A, 0x40C3);",
         "    at1846_write(0x3A, 0x40C3);\n    at1846_write(0x41, 0x4006);"),
        ("an RX block value changed", "rf.inc.c",
         "at1846_write(0x62, 0x0A10);", "at1846_write(0x62, 0x0A11);"),
        ("a stock key-down register's VALUE changed", "rf.inc.c",
         "at1846_write(0x65,0x2494);", "at1846_write(0x65,0x2495);"),
        ("a register stock never writes at key-down, ADDED", "rf.inc.c",
         "at1846_write(0x62,0x0A10);", "at1846_write(0x62,0x0A10); at1846_write(0x6D,0x1234);"),
        # POSITIVE CONTROL: the ANALOG fork is a DIFFERENT function and must not be swept in — this
        #   gate covers the DIGITAL key-down only, and a gate that fails on an unrelated path is a gate
        #   nobody can keep green.
        ("the PROCESS_MODE forget DROPPED from the voice TX arm", "mode_dmr.inc.c",
         md, code_mutant(md, r"ARM_TABLE\(dmr_tx_arm,[^;]*?(?P<x>S_CALL \(dmr_s_pm_fresh\),)\s*S_FIELD\(F_PROCMODE, 0x02\),", "")),
        ("...an edit to the ANALOG TX path", "rf.inc.c",
         "at1846_write(0x58, 0x8405);", "at1846_write(0x58, 0x8406);", False),
    ])

if __name__ == "__main__":
    private_ref.need(SEQ, private_ref.STOCK_CAPTURE)
    sys.exit(selftest() if "--selftest" in sys.argv else main())

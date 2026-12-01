#!/usr/bin/env python3
"""iodiff.py — compare two multi-bus captures (stock vs ours, or healthy vs VOID).

Both firmwares emit the same record format, so this compares them directly. It reports the AT1846S
register picture three ways, because "the sequences differ" is usually the wrong question:

  * FINAL VALUE per register — what the chip is actually left holding. This is what a post-hoc
    register snapshot can see.
  * TRANSIENTS — values written and then overwritten. A snapshot CANNOT see these; stock writes
    0x59=0x0c50 then 0x0000 at key-down, which is invisible to any post-hoc read.
  * ORDER — the write sequence, for registers whose effect depends on when they land.

  python3 iodiff.py stock.bin ours.bin [--label-a stock --label-b ours]
  python3 iodiff.py --anchor   stock.bin ours.bin   # register diff on the tx_on-aligned window
  python3 iodiff.py --timeline stock.bin ours.bin   # SIDE-BY-SIDE timeline: aligned on tx_on then by
                                                    # command order, Δt shown, ✗ marks only-one-side,
                                                    # names from the single legend (iocap_names)

Names/annotations come from the SINGLE legend capture_legend.json via iocap_names.py — never hardcode a
lookup here. When new RE understands a register/field/value, ADD it to the legend (SOP), not to a tool.
"""
import sys, re, subprocess, os, collections

HERE = os.path.dirname(os.path.abspath(__file__))
_ANCHOR_NAMES = False   # --timeline sets this so anchor_window decodes with iocap_decode --names

sys.path.insert(0, HERE)
try:
    import iocap_names as _names
except Exception:
    _names = None


def _is_tx_reg30(val):
    """Is this reg30 value a TX (tx_on)? Legend-driven so it covers BOTH plain-DMR (0x4046, bit6 set)
    AND encrypted-DMR (0x4096, bit6 CLEAR) — the bit6 test alone misses the encrypted key. Falls back
    to bit6 only if the legend is unavailable."""
    return _names.is_tx_on(val) if _names is not None else bool(val & 0x40)


# PER-UNIT VALUES ARE NOT FIRMWARE DIFFERENCES.
# The 868 and 878 are the same underlying architecture and run the same stock firmware, and this firmware has to work
# across all of them. What legitimately differs between two units is CALIBRATION, and `calref` establishes that each
# radio correctly drives ITS OWN factory cal (one unit 1506/1506, another's stock 1465/1465). Reporting those alongside
# real differences would bury the signal and invite chasing a "bug" that is a different radio's crystal.
# So these are reported SEPARATELY, with the reason. Everything else — register set, values, order,
# frames, GPIO — must match, and a difference there is the firmware's to fix.
# Note: PER-UNIT MEANS THE VALUE MAY DIFFER, NOT THAT THE REGISTER MAY BE ABSENT. A side that never
# writes 0x59 at all is still a finding: it is not applying cal, which is a firmware difference.
PER_UNIT = {
    "59": "TX deviation cal — per-band from NAND (cal[+6] + band offset, c_dev cal[+7]/[+8])",
}
PER_UNIT_ANALOG = {
    "dac0": "PA APC set-point — per-unit power cal",
    "dac1": "PA-bias regulator set-point — per-unit cal +0x00",
    "pwm":  "26 MHz reference varactor trim — per-unit crystal pull",
}

CLOCK_FIELDS = {"SCS": (0, 1), "AHBPSC": (4, 7), "APB1PSC": (8, 10), "APB2PSC": (11, 13),
                "PLLSEL": (16, 16), "PREDV0": (17, 17), "PLLMF[3:0]": (18, 21),
                "PLLMF[4]": (27, 27), "PLLMF[5]": (29, 29)}


def clock_guard(cfg_a, cfg_b, la, lb):
    """A cross-firmware diff is only meaningful if both sides share a timebase.

    Every field here feeds SYSCLK/AHB/APB, and therefore DWT, SysTick and the RF bit-bang rate. If any
    of them differs, the two timelines are not comparable in absolute time and neither are any
    durations derived from them — so this stops rather than quietly producing a plausible-looking diff.
    (Peripheral-only fields such as ADCPSC and USBDPSC are deliberately NOT checked: they differ between this firmware
    and stock and have no effect on timing.)"""
    if cfg_a is None or cfg_b is None:
        which = ", ".join(l for l, c in ((la, cfg_a), (lb, cfg_b)) if c is None)
        print("clock guard: SKIPPED — no RCU_CFG0 in %s (a streamed capture carries no header)."
              % which)
        print("  ⇒ REGISTER and ORDER comparisons below are unaffected. Any statement about absolute"
              " TIMING between the two sides is NOT guarded here and must be argued separately.")
        return
    bad = []
    for n, (lo, hi) in sorted(CLOCK_FIELDS.items()):
        m = (1 << (hi - lo + 1)) - 1
        va, vb = (cfg_a >> lo) & m, (cfg_b >> lo) & m
        if va != vb:
            bad.append((n, va, vb))
    if bad:
        print("\n*** CLOCK MISMATCH — REFUSING TO DIFF ***")
        print("    %s and %s are not on the same clock, so their timelines are not comparable." % (la, lb))
        for n, va, vb in bad:
            print("      %-12s %s=%#x  %s=%#x" % (n, la, va, lb, vb))
        sys.exit(3)
    print("clock guard: SYSCLK/AHB/APB fields identical -> timelines comparable")


def _is_ring(path):
    """A RING dump starts with a known magic; a STREAMED capture is records end to end with none.

    Note: a STREAMED capture (iocap_stream --raw) next to a RING dump: decoding both without --flat makes the stream
    side a 'no known ring magic' refusal with zero writes, and the diff would report every stock register as
    ONLY-monitor — worse than failing: a plausible-looking answer. Detect the format and pass the right flag.
    """
    try:
        with open(path, "rb") as f:
            head = f.read(4)
        return len(head) == 4 and (int.from_bytes(head, "little") >> 8) == 0xA11846
    except OSError:
        return False


def anchor_window(path, before=40, after=40):
    """Decoded lines around the KEY, not the whole capture.

    Note: WHY A WHOLE-CAPTURE DIFF IS THE WRONG SHAPE. A 170-SECOND stock capture (three key-downs plus idle, RX and
    menu traffic) against a 143-record monitor ring holding only the pre-key window gives twelve registers as ONLY-stock
    — every one of them stock doing something the other window simply did not cover, not a firmware difference. The fix
    is to stop comparing incomparable spans and align both sides on the one event they share.

    The anchor is the AT1846S tx_on write — reg 0x30 with bit 6 set. It is the key itself, it appears
    in both firmwares, and it is a transaction rather than a timestamp, so it needs no shared clock.
    """
    argv = ["python3", os.path.join(HERE, "iocap_decode.py")]
    if not _is_ring(path):
        argv.append("--flat")
    if _ANCHOR_NAMES:
        argv.append("--names")
    argv.append(path)
    out = subprocess.run(argv, capture_output=True, text=True).stdout
    lines = [l for l in out.splitlines() if re.match(r"\s*[-\d]+\.\d+\s+\d+\s+\S", l)]
    keys = [i for i, l in enumerate(lines)
            for m in [re.search(r"RF-WR\s+reg 30 = ([0-9a-f]{4})", l)]
            if m and _is_tx_reg30(int(m.group(1), 16))]
    if not keys:
        return None, 0
    k = keys[0]
    return lines[max(0, k - before):min(len(lines), k + after + 1)], len(keys)


def load(path):
    argv = ["python3", os.path.join(HERE, "iocap_decode.py")]
    if not _is_ring(path):
        argv.append("--flat")
    argv.append(path)
    out = subprocess.run(argv, capture_output=True, text=True).stdout
    if not out.strip():
        print("*** %s: decoded to NOTHING. If this is a streamed capture the --flat path failed; if a"
              " ring, the magic was refused. Refusing to diff an empty side. ***" % path)
        sys.exit(2)
    if "CANARY DAMAGE" in out:
        print("*** %s: CANARY DAMAGE — that capture is VOID, refusing to diff it ***" % path)
        sys.exit(2)
    wr = [(m.group(1), m.group(2)) for m in re.finditer(r"RF-WR\s+reg ([0-9a-f]{2}) = ([0-9a-f]{4})", out)]
    rd = [m.group(1) for m in re.finditer(r"RF-RD\s+reg ([0-9a-f]{2})", out)]
    hpi = len(re.findall(r"\bHPI\b", out))
    mc = re.search(r"CFG0=([0-9a-f]{8})", out)
    # None, NOT 0. A STREAMED capture has no header and therefore no RCU_CFG0 at all, and returning 0 would make the
    # clock guard read "absent" as "every field is zero" — refusing a good stock-vs-monitor diff with a MISMATCH table
    # that is really one missing header. Absent and different are not the same fact.
    return wr, rd, hpi, int(mc.group(1), 16) if mc else None


def anchor_main(a, b, la, lb, before, after):
    wa, na = anchor_window(a, before, after)
    wb, nb = anchor_window(b, before, after)
    for lbl, w, n in ((la, wa, na), (lb, wb, nb)):
        if w is None:
            print("*** %s: NO tx_on WRITE (reg 30 bit 6) — there is no key in that capture, so there"
                  " is nothing to anchor on. ***" % lbl)
            return 2
        print("%-10s %d key(s) in the capture; window = %d records around the first"
              % (lbl, n, len(w)))
    print()
    for lbl, w in ((la, wa), (lb, wb)):
        print("=== %s: the key window ===" % lbl)
        for l in w:
            print("   " + l.strip()[:112])
        print()
    # the register sequences, in order, as the thing to actually compare
    seq = lambda w: [ (m.group(1), m.group(2)) for l in w
                      for m in [re.search(r"RF-WR\s+reg ([0-9a-f]{2}) = ([0-9a-f]{4})", l)] if m ]
    sa, sb = seq(wa), seq(wb)
    print("=== AT1846S WRITE SEQUENCE in the key window ===")
    print("  %-28s %s" % (la, " ".join("%s=%s" % t for t in sa)))
    print("  %-28s %s" % (lb, " ".join("%s=%s" % t for t in sb)))
    only_a = [t for t in sa if t not in sb]
    only_b = [t for t in sb if t not in sa]
    print()
    print("  writes only in %-14s %s" % (la, " ".join("%s=%s" % t for t in only_a) or "-"))
    print("  writes only in %-14s %s" % (lb, " ".join("%s=%s" % t for t in only_b) or "-"))
    print()
    print("⇒ a register written by one side and not the other INSIDE this window is a real difference:")
    print("  both windows are anchored on the same event, so coverage cannot explain it.")
    return 0


# ── --timeline: SIDE-BY-SIDE, aligned by tx_on then by command ORDER ──────────────────────────────────────────────
# Two columns, stock | monitor, matched events on the same row so a difference in TIME (Δt) or ORDER
# (a row present on only one side) is visible at a glance. Alignment is difflib over a per-event KEY
# (bus + register/field/pin id — NOT the value or the timestamp), so the same write lines up even when
# its value or timing differs. Names come from the single legend via iocap_decode --names.
def _tl_parse(line):
    m = re.match(r"\s*(-?\d+\.\d+)\s+\d+\s+(\S+)\s+(.*?)\s*$", line)
    if not m:
        return None
    t, bus, det = float(m.group(1)), m.group(2), m.group(3).rstrip()
    if bus in ("RF-WR", "RF-RD"):
        r = re.search(r"reg ([0-9a-f]{2})", det); key = "%s:%s" % (bus, r.group(1) if r else "?")
    elif bus.startswith("HPI"):
        f = re.search(r"field=([0-9a-f]{2})", det); key = "%s:%s" % (bus, f.group(1) if f else "?")
    elif bus == "GPIO":
        g = re.search(r"([A-E]) mask=([0-9a-f]+).*?(SET|CLR)", det)
        key = "GPIO:%s%s%s" % (g.group(1), g.group(2), g.group(3)) if g else "GPIO"
    else:
        key = bus
    return [t, bus, det, key]


def _tl_rebase(events):
    """t=0 at the tx_on write (reg 30 bit 6), so both columns share the key as their origin."""
    z = 0.0
    for t, bus, det, _k in events:
        m = re.search(r"reg 30 = ([0-9a-f]{4})", det) if bus == "RF-WR" else None
        if m and (int(m.group(1), 16) & 0x40):
            z = t
            break
    return [[t - z, bus, det, k] for t, bus, det, k in events]


# Anchor candidates in priority order — works for ANY capture (TX or RX, analog / clear-DMR / enc-DMR).
# Each predicate takes a parsed event [t,bus,det,key] and says "this is the anchor". The timeline uses
# the highest-priority anchor PRESENT ON BOTH sides, so the two columns share one origin regardless of
# mode/direction. Falls back to the first record if nothing common is found.
_ANCHORS = [
    ("tx_on", lambda e: e[1] == "RF-WR" and (lambda m: bool(m) and _is_tx_reg30(int(m.group(1), 16)))
              (re.search(r"reg 30 = ([0-9a-f]{4})", e[2]))),
    ("CALL_START", lambda e: e[1] == "HPI-TX" and re.search(r"field=20\b", e[2]) is not None),
    ("CARRIER", lambda e: e[1].startswith("HPI") and re.search(r"field=19\b", e[2]) is not None),
    ("first-CHAN_D", lambda e: e[1].startswith("HPI") and re.search(r"field=01\b", e[2]) is not None),
]


def _decode_lines(path):
    argv = ["python3", os.path.join(HERE, "iocap_decode.py")]
    if not _is_ring(path):
        argv.append("--flat")
    argv.append("--names")
    argv.append(path)
    out = subprocess.run(argv, capture_output=True, text=True).stdout
    return [e for e in map(_tl_parse, out.splitlines()) if e]


def _pick_anchor(ea, eb):
    """(anchor_name, ia, ib) for the highest-priority anchor present on BOTH sides, or ('first',0,0)."""
    def first_idx(ev, pred):
        return next((i for i, e in enumerate(ev) if pred(e)), None)
    for name, pred in _ANCHORS:
        ia, ib = first_idx(ea, pred), first_idx(eb, pred)
        if ia is not None and ib is not None:
            return name, ia, ib
    return "first-record", 0, 0


def timeline_main(a, b, la, lb, before, after):
    import difflib
    global _ANCHOR_NAMES
    _ANCHOR_NAMES = True
    fa, fb = _decode_lines(a), _decode_lines(b)
    if not fa or not fb:
        print("*** one side decoded to nothing — cannot build a timeline. ***")
        return 1
    aname, ia, ib = _pick_anchor(fa, fb)
    za, zb = fa[ia][0], fb[ib][0]
    wa = fa[max(0, ia - before):ia + after + 1]
    wb = fb[max(0, ib - before):ib + after + 1]
    ea = [[t - za, bus, det, k] for t, bus, det, k in wa]
    eb = [[t - zb, bus, det, k] for t, bus, det, k in wb]
    ka, kb = [e[3] for e in ea], [e[3] for e in eb]
    W = 52

    def cell(e):
        return (" " * W) if e is None else ("%+8.3f %s" % (e[0], e[2]))[:W].ljust(W)

    print("TIMELINE — aligned on %s (t=0 ms), then by command order.  %s  |  %s" % (aname, la, lb))
    if aname == "first-record":
        print("  ⚠ no common semantic anchor (tx_on/CALL_START/CARRIER/CHAN_D) on both sides — aligned on"
              " the first record instead; absolute-time comparison only.")
    print("  Δ = %s_t − %s_t (ms).  ✗ = present on only one side (an ORDER/PRESENCE difference)." % (lb, la))
    print("-" * (W * 2 + 12))
    sm = difflib.SequenceMatcher(a=ka, b=kb, autojunk=False)
    ndiff = 0
    for tag, i1, i2, j1, j2 in sm.get_opcodes():
        if tag == "equal":
            for i, j in zip(range(i1, i2), range(j1, j2)):
                dt = eb[j][0] - ea[i][0]
                flag = ("  Δ%+.3f" % dt) if abs(dt) >= 0.05 else ""
                print("%s | %s%s" % (cell(ea[i]), cell(eb[j]), flag))
        else:  # replace/delete/insert -> events on only one side, in order
            for i in range(i1, i2):
                print("%s | %s   ✗only %s" % (cell(ea[i]), cell(None), la)); ndiff += 1
            for j in range(j1, j2):
                print("%s | %s   ✗only %s" % (cell(None), cell(eb[j]), lb)); ndiff += 1
    print("-" * (W * 2 + 12))
    print("anchor=%s   %s: %d records   %s: %d records   order/presence diffs: %d"
          % (aname, la, len(ea), lb, len(eb), ndiff))
    return 0


def main():
    if "--timeline" in sys.argv:
        av = [x for x in sys.argv[1:] if x != "--timeline"]
        a, b = av[0], av[1]
        la = av[av.index("--label-a") + 1] if "--label-a" in av else os.path.basename(a)
        lb = av[av.index("--label-b") + 1] if "--label-b" in av else os.path.basename(b)
        n = int(av[av.index("--window") + 1]) if "--window" in av else 40
        sys.exit(timeline_main(a, b, la, lb, n, n))
    if "--anchor" in sys.argv:
        av = [x for x in sys.argv[1:] if x != "--anchor"]
        a, b = av[0], av[1]
        la = av[av.index("--label-a") + 1] if "--label-a" in av else os.path.basename(a)
        lb = av[av.index("--label-b") + 1] if "--label-b" in av else os.path.basename(b)
        n = int(av[av.index("--window") + 1]) if "--window" in av else 40
        sys.exit(anchor_main(a, b, la, lb, n, n))
    if len(sys.argv) < 3:
        raise SystemExit(__doc__)
    a, b = sys.argv[1], sys.argv[2]
    la = sys.argv[sys.argv.index("--label-a") + 1] if "--label-a" in sys.argv else os.path.basename(a)
    lb = sys.argv[sys.argv.index("--label-b") + 1] if "--label-b" in sys.argv else os.path.basename(b)
    wa, ra, ha, ca = load(a); wb, rb, hb, cb = load(b)
    clock_guard(ca, cb, la, lb)
    print("%-28s RF-WR=%-4d RF-RD=%-4d HPI=%d" % (la, len(wa), len(ra), ha))
    print("%-28s RF-WR=%-4d RF-RD=%-4d HPI=%d" % (lb, len(wb), len(rb), hb))

    fa, fb = {}, {}
    sa, sb = collections.defaultdict(list), collections.defaultdict(list)
    for r, v in wa: fa[r] = v; sa[r].append(v)
    for r, v in wb: fb[r] = v; sb[r].append(v)

    print("\n=== FINAL VALUE per register (what a snapshot would see) ===")
    rows, perunit = 0, []
    for r in sorted(set(fa) | set(fb)):
        if fa.get(r) != fb.get(r):
            both = r in fa and r in fb
            if both and r.lower() in PER_UNIT:
                perunit.append((r, fa[r], fb[r]))
                continue
            print("  %s   %-8s %-8s  %s" % (r, fa.get(r, "-"), fb.get(r, "-"),
                  "ONLY-" + la if r not in fb else ("ONLY-" + lb if r not in fa else "DIFFERS")))
            rows += 1
    if not rows:
        print("  (identical, ignoring per-unit calibration)")
    print("\n=== per-unit CALIBRATION — expected to differ between radios, NOT a firmware bug ===")
    if perunit:
        for r, va, vb in perunit:
            print("  %s   %-8s %-8s  %s" % (r, va, vb, PER_UNIT[r.lower()]))
    else:
        print("  (none differed)")
    print("  ⚠ these are ignored on VALUE only. A side that never writes one AT ALL appears above as")
    print("    ONLY-<other>, because failing to apply cal IS a firmware difference.")

    print("\n=== TRANSIENTS — written then overwritten (a snapshot CANNOT see these) ===")
    rows = 0
    for lbl, seq in ((la, sa), (lb, sb)):
        for r, vs in sorted(seq.items()):
            if len(vs) > 1 and len(set(vs)) > 1:
                print("  %-12s reg %s : %s" % (lbl, r, " -> ".join(vs)))
                rows += 1
    if not rows: print("  (none)")

    print("\n=== registers written by one side only ===")
    only_a = sorted(set(fa) - set(fb)); only_b = sorted(set(fb) - set(fa))
    print("  only %-12s %s" % (la, " ".join(only_a) or "-"))
    print("  only %-12s %s" % (lb, " ".join(only_b) or "-"))
    print("\n⚠ A register present on one side only may simply be entry-once configuration that fell "
          "outside the other capture's window — check depth/wrap before calling it a difference.")


if __name__ == "__main__":
    main()

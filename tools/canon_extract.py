#!/usr/bin/env python3
"""canon_extract.py — extract a phase-anchored CANONICAL SEQUENCE from an iocap capture.

Stock's per-phase behaviour is needed as reproducible DATA files (not prose):
the ordered (time, bus, detail) events in a chosen window, plus a field/register multiset so two
captures can be diffed at the summary level. This is a thin extraction layer over iocap_decode — it
does NOT reinvent decoding, anchoring or the record format (that all lives in iocap_decode.py); it only
segments an already-decoded event list by phase and normalises it.

Anchors (the same tx_on event iodiff --anchor uses, so both tools agree):
  tx_on  : first RF-WR to reg 0x30 with bit6 (0x40) SET   — the key
  unkey  : first RF-WR to reg 0x30 with bit6 CLEAR *after* a tx_on — the un-key
  first  : the first event (t=0)                            — for 'entry' before any key
  none   : whole capture

Window is in MILLISECONDS relative to the anchor (--pre / --post). Time is real ms via the capture's
own clock (rings: iocap_decode.tick_hz; streams: 120 MHz, as _flat_main does). Optionally restrict to
--buses. Emits to stdout or --out.

Usage:
  canon_extract.py <capture> --anchor tx_on --pre 5 --post 200 [--buses RF-WR,HPI-TX,ANALOG] [--out f]
  canon_extract.py --selftest
"""
import sys, os, collections
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import iocap_decode as D


def load_events(path):
    """(events, hz, source-kind). events = [(t_ticks, seq, bus, det)]."""
    blob = open(path, "rb").read()
    # a stream has no ring magic; a ring does. Mirror iocap_decode's own dispatch.
    try:
        g, segs, base = D.parse(blob)
        ev = D.decode(D.records(blob, g, segs, base))
        return ev, D.tick_hz(g), "ring", 0
    except BaseException:
        recs, resync = D.flat_records(blob)
        return D.decode(recs), 120e6, "stream(resync=%d)" % resync, resync


def _reg30_bit6(det):
    # det for RF-WR is "reg 30 = 4046"
    p = det.split()
    return int(p[3], 16) if len(p) >= 4 and p[1] == "30" else None


def _anchor_times(ev, anchor):
    """ALL matching anchor times, in order — so a multi-key-down stream can pick the Nth."""
    if anchor == "first":
        return [ev[0][0]] if ev else []
    if anchor == "none":
        return [None]
    out, seen_key = [], False
    for t, seq, bus, det in ev:
        if bus != "RF-WR":
            continue
        v = _reg30_bit6(det)
        if v is None:
            continue
        if anchor == "tx_on" and (v & 0x40):
            out.append(t)
        elif anchor == "unkey":
            if v & 0x40:
                seen_key = True
            elif seen_key:
                out.append(t); seen_key = False
    return out


def find_anchor(ev, anchor, nth=0):
    ts = _anchor_times(ev, anchor)
    if anchor == "none":
        return None
    if not ts:
        return None
    if nth >= len(ts):
        raise SystemExit("anchor '%s' occurs %d time(s); --nth %d is out of range "
                         "(a multi-key-down stream has one per key)" % (anchor, len(ts), nth))
    return ts[nth]


def extract(ev, hz, anchor, pre_ms, post_ms, buses, nth=0, resync=0):
    # Note: A streamed capture with resync loss has a CORRUPTED absolute timeline: decode() unwraps the
    # 32-bit DWT stamp, but a dropped run makes the stamp appear to jump, inflating time across every
    # gap (a 180 s stock TX stream decoded to a 15,000 s span). Absolute-ms windowing is only valid on
    # a LOSSLESS ring, or within a single contiguous burst. Say so rather than emit plausible garbage.
    if resync and anchor not in ("none", "first") and (pre_ms or post_ms):
        n_anchor = len(_anchor_times(ev, anchor))
        sys.stderr.write("⚠ canon_extract: source lost %d packets to resync — its absolute timeline is "
                         "unreliable across gaps/DWT-wraps. This window (anchor=%s nth=%d of %d) is "
                         "trustworthy ONLY if it lies within one contiguous burst; for exact timing use "
                         "the frozen ring, not the stream.\n" % (resync, anchor, nth, n_anchor))
    t0 = find_anchor(ev, anchor, nth)
    if anchor != "none" and t0 is None:
        raise SystemExit("no anchor '%s' in capture (reg 0x30 bit6 event not found)" % anchor)
    out = []
    for t, seq, bus, det in ev:
        if buses and bus not in buses:
            continue
        if t0 is None:
            out.append((0.0, bus, det))
        else:
            dt = (t - t0) / hz * 1e3
            if -pre_ms <= dt <= post_ms:
                out.append((dt, bus, det))
    return out


def render(rows, meta):
    L = ["# canonical sequence  %s" % meta, "# %8s  %-9s %s" % ("t_ms", "bus", "detail")]
    for dt, bus, det in rows:
        L.append("%+10.3f  %-9s %s" % (dt, bus, det))
    # field/reg multiset summary for quick diffing
    ms = collections.Counter()
    for dt, bus, det in rows:
        if bus in ("RF-WR", "RF-RD"):
            ms["%s reg %s" % (bus, det.split()[1])] += 1
        elif bus in ("HPI-TX", "HPI-RX"):
            ms["%s f=%s" % (bus, det.split("field=")[1][:2])] += 1
        else:
            ms[bus] += 1
    L.append("\n# multiset (count  key):")
    for k, n in sorted(ms.items(), key=lambda x: (-x[1], x[0])):
        L.append("  %4d  %s" % (n, k))
    return "\n".join(L) + "\n"


def selftest():
    # synthetic event list: entry writes, a tx_on, a delta, an un-key.
    hz = 120e6
    def tk(ms): return int(ms / 1e3 * hz)
    ev = [
        (tk(0),  1, "RF-WR", "reg 05 = 0000"),   # entry
        (tk(1),  2, "RF-WR", "reg 30 = 4006"),   # not keyed
        (tk(10), 3, "RF-WR", "reg 30 = 4046"),   # tx_on  <- anchor
        (tk(11), 4, "HPI-TX", "len=8 type=00 field=1a 84a961..."),
        (tk(12), 5, "ANALOG", "dac0=1506 dac1=0 pwm=2259/4095 dacctl=0 t2ctl=0 apb1en=0"),
        (tk(500),6, "RF-WR", "reg 30 = 4006"),   # un-key
    ]
    kd = extract(ev, hz, "tx_on", 5, 200, None)
    assert kd[0][1] == "RF-WR" and abs(kd[0][0] - 0.0) < 1e-6, kd   # tx_on at dt=0
    assert any(b == "ANALOG" for _, b, _ in kd), "analog in key-down window"
    assert all(dt <= 200 for dt, _, _ in kd), "post window enforced"       # un-key at 490ms excluded
    uk = extract(ev, hz, "unkey", 5, 20, None)
    assert uk[0][2].endswith("4006") and abs(uk[0][0]) < 1e-6, uk         # un-key at dt=0
    en = extract(ev, hz, "none", 0, 0, {"RF-WR"})
    assert len(en) == 4 and all(b == "RF-WR" for _, b, _ in en), en      # bus filter
    # multi-key-down: two tx_on, --nth picks the second
    ev2 = ev + [(tk(1000), 7, "RF-WR", "reg 30 = 4046"), (tk(1001), 8, "HPI-TX", "len=8 type=00 field=99 x")]
    assert len(_anchor_times(ev2, "tx_on")) == 2, _anchor_times(ev2, "tx_on")
    kd1 = extract(ev2, hz, "tx_on", 5, 5, None, nth=1)
    assert any("field=99" in d for _, _, d in kd1), kd1                   # windowed on the 2nd key
    try:
        extract(ev2, hz, "tx_on", 1, 1, None, nth=9); assert False
    except SystemExit:
        pass                                                             # nth out of range errors
    # anchor-not-found is an error, not a silent empty
    try:
        extract([(0, 1, "GPIO", "x")], hz, "tx_on", 1, 1, None); assert False
    except SystemExit:
        pass
    print("PASS  canon_extract: tx_on/unkey anchors, window bounds, bus filter, missing-anchor error")


def main():
    if "--selftest" in sys.argv:
        return selftest()
    a = sys.argv[1]
    def opt(name, d): return sys.argv[sys.argv.index(name) + 1] if name in sys.argv else d
    anchor = opt("--anchor", "tx_on")
    nth = int(opt("--nth", "0"))
    pre = float(opt("--pre", "5")); post = float(opt("--post", "200"))
    buses = set(opt("--buses", "").split(",")) - {""} or None
    ev, hz, kind, resync = load_events(a)
    rows = extract(ev, hz, anchor, pre, post, buses, nth, resync)
    meta = "src=%s kind=%s anchor=%s nth=%d pre=%gms post=%gms buses=%s rows=%d" % (
        os.path.basename(a), kind, anchor, nth, pre, post, ",".join(sorted(buses)) if buses else "ALL", len(rows))
    txt = render(rows, meta)
    out = opt("--out", None)
    if out:
        open(out, "w").write(txt); print("wrote %s (%d rows)" % (out, len(rows)))
    else:
        sys.stdout.write(txt)


if __name__ == "__main__":
    main()

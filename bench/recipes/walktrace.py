"""walktrace — the per-over audio-gate INSTRUMENT. Judge the walkie post-over re-arm by a
TRACE, not the ear.

Why: a walkie ear test needs the radios UNPLUGGED to key by hand, which destroys the per-over record (the plog is
wiped or ambiguous, the console stream stops), so every such test is blind. This runs the EXACT walkie over + re-arm
on a PLUGGED radio via `dmr2 walkone` (software over, no unplug) and reads back what the ear cannot quantify:

  A (tx radio) runs `dmr2 walkone N secs` — it does N walkie-style overs (tx_key/sustain/unkey then the
  SAME post-over re-arm the walkie loop uses) and prints a settled READBACK snapshot after the cold
  entry (baseline) and after each over: the GPIO amp gate (PA7/PE0/PE3/PE4/PC4, chip truth), the
  AT1846S (demod-mute + RSSI, chip truth), the SCT plane via type-0x23 field query (19/3e/02/10/18/1a,
  AIC3204 can't be read, 0x6A is a stub
  on 07BA), and per-over relayed + devfail.

  A also arms `sct tape wrap`, so the SCT+codec WIRE sequence of the LAST over's re-arm is captured;
  this recipe dumps it and reuses _common.hpi_frames() (ONE reframer, R-S5) to extract the ordered
  codec 0x40 route (P1/R0x0C) and HPL (P1/R0x10) writes — the thing the shadow can only summarise.

  B (rx radio) listens throughout, so its rx-delivered across A's overs is the delivery side.

THE COMPARISON. Baseline (cold entry = the known-good gate state) vs each over. A field that DIFFERS after an over is
the re-arm's defect, MEASURED. The headline checks:
  · PA7=1 at idle (no carrier) after an over  -> amp on -> sidetone if the route is on the mic. Baseline
    should be PA7=0 (squelch-gated). This is the readable half of "amp stayed on + sidetone".
  · sct 3e must be 0c (relay-IN) and 19=02 after the re-arm, else RX cannot decode -> "no audio".
  · codec route shadow 0x08 = L-DAC (good), 0x04 = mic bypass (sidetone). The tape shows whether the
    re-arm actually re-wrote it.

Reuses existing capture (R-S5): `sct tape` + `_common.hpi_frames` for the wire, `iocap`/GPIO reads for the gate; no
new capture subsystem. The only firmware it needs is the thin `dmr2 walkone` driver.
Keys the PA into the standing dummy load: N x secs on A. VOID (exit 1) when an over did not key or relay, or the walk
was cut short.

Args: n=3  secs=4  base=440000  enc=0  rearm=cold (the only re-arm; any other value is refused)
"""
import os, re, sys, threading, time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import _common as C

RX_REQUIRED = True

# the walkone snapshot line and the tokens it carries (check_recipe_parsers proves this vs the firmware)
SNAP = re.compile(r"walkone snap=(\S+)\s+(.*)")


def _snap_fields(rest):
    """Parse the KEY=VAL tokens of one walkone snapshot into a flat dict (robust to added fields)."""
    d = {}
    for m in re.finditer(r"([A-Za-z0-9_]+)=((?:0x)?[0-9a-fA-F?]+)", rest):
        d[m.group(1)] = m.group(2)
    return d


def _parse_snaps(out):
    snaps = []
    for ln in (out or "").splitlines():
        m = SNAP.search(ln)
        if m:
            snaps.append((m.group(1), _snap_fields(m.group(2))))
    return snaps


def _tape_rearm(dump):
    """The codec route/HPL + SCT 3e/19 WRITES in the captured (last) re-arm, via the shared reframer."""
    frames = C.hpi_frames(dump)
    route, hpl, sct3e, sct19 = [], [], [], []
    for d, typ, fid, val, _idx in frames:
        if d != "O":
            continue
        if typ == 0x40 and fid == 0x00 and len(val) >= 6:      # codec relay: 00 PAGE REG VAL ..
            page, reg, v = val[0:2], val[2:4], val[4:6]
            if page == "01" and reg == "0c": route.append(v)
            if page == "01" and reg == "10": hpl.append(v)
        elif fid == 0x3e: sct3e.append(val[:2])
        elif fid == 0x19 and typ == 0x05: sct19.append(val[:2])
    return route, hpl, sct3e, sct19


def run(ctx, args):
    import benchctl as B

    n    = max(1, min(10, int(args.get("n", "3"))))
    secs = max(2, min(10, int(args.get("secs", "4"))))
    base = int(args.get("base", "440000"))
    enc  = args.get("enc", "0") not in ("0", "no", "off", "plain")
    # the light re-arm is retired: walkone refuses it, so `rearm=light` is refused here too
    if args.get("rearm", "cold") != "cold":
        ctx.log("⛔ walktrace: only rearm=cold exists (the light re-arm was retired)"); return 1
    rearm = "cold"
    tx, rx = B.TX_ID, B.RX_ID
    mode = "enc" if enc else "plain"

    ctx.log("walktrace: the per-over audio-gate INSTRUMENT — %d over(s) x %d s, %s, re-arm=%s, on %s"
            % (n, secs, mode, rearm, tx))
    ctx.log("  ⚠ KEYS THE PA into the standing dummy load. Reads back the gate the ear cannot.")
    if not C.hop_clear_verify(ctx, want=base):
        ctx.log("  ⛔ VOID: not on %d kHz even after `hop clear`." % base); return 1

    listen_s = n * secs + n * 3 + 20
    box = {}
    def _listen():
        box["rx"] = B.mon(rx, "dmr2 rx d%d %s" % (listen_s, mode), read_secs=listen_s + 30, idle_gap=20.0) or ""
    th = threading.Thread(target=_listen, daemon=True); th.start()
    time.sleep(6.0)                                   # let B arm (its entry is ~2 s) and settle

    # A drives the overs + prints the per-over snapshots; walkone arms `sct tape wrap` itself.
    out = B.mon(tx, "dmr2 walkone %d %d %s %s" % (n, secs, mode, rearm), read_secs=n * (secs + 4) + 30, idle_gap=6.0) or ""
    tape = B.mon(tx, "sct tape dump", read_secs=30, idle_gap=6.0) or ""
    th.join(timeout=listen_s + 40)
    rxo = box.get("rx", "") or ""

    snaps = _parse_snaps(out)
    if not snaps:
        ctx.log("  ⛔ walkone printed no snapshots — did it key? (raw first line: %r)"
                % (out.splitlines()[:1])); return 1
    # The overs must have KEYED (dmr_over's refusals still print every snapshot, so a run of unkeyed "overs" would
    # score "0 measured defect(s)"), and every requested over must have its own snapshot (an abort after 'cold').
    if not C.over_keyed(out):
        ctx.log("  ⛔ VOID: walkone's overs did not key (a refusal, or relayed=0) — nothing was measured"); return 1
    # ...and EVERY over relayed voice (relayed= is per key): over_keyed reads only the LAST relayed=, so one refused
    # over among keyed ones would be traced and scored as a measured over.
    unk = [tag for tag, d in snaps if tag != "cold" and not (d.get("relayed", "").isdigit() and int(d["relayed"]) > 0)]
    if unk:
        ctx.log("  ⛔ VOID: over snapshot(s) %s did not relay voice (relayed=0 or missing) — not measured" % ",".join(unk))
        return 1
    if sum(1 for tag, _ in snaps if tag != "cold") < n:
        ctx.log("  ⛔ VOID: %d over snapshot(s) for %d over(s) — the walk was cut short"
                % (sum(1 for tag, _ in snaps if tag != "cold"), n)); return 1

    # ── the gate trace: baseline vs each over (GPIO amp gate + codec write shadow — chip-readable) ─
    base_d = dict(snaps[0][1])
    ctx.log("  -- AUDIO-GATE TRACE (baseline 'cold' vs each over; PA7 is squelch-settled) --")
    WATCH = ["PA7", "PE3", "PE4", "PC4", "PE0", "demod-mute", "route", "hpl", "micl", "micr", "sq"]
    bad = 0
    over_snaps = []
    for tag, d in snaps:
        diffs = [k for k in WATCH if k in base_d and d.get(k) != base_d.get(k)]
        line = " ".join("%s=%s" % (k, d.get(k, "?")) for k in
                        ["PA7", "PE3", "PE4", "PC4", "route", "hpl", "sq", "relayed"])
        ctx.log("    %-6s %s%s" % (tag, line, ("   Δ vs cold: " + ",".join(diffs)) if diffs else ""))
        if tag != "cold":
            over_snaps.append(d)
            # the amp-gate defect, MEASURED: baseline idle is PA7=0 (squelch closed); an over that leaves
            # PA7=1 at idle is "amp stayed on" — the readable half of the sidetone/amp-on symptom.
            if d.get("PA7") == "1" and base_d.get("PA7") == "0":
                ctx.log("      ⛔ amp ON at idle after the over (PA7 1, baseline 0) — 'amp stayed on'."); bad += 1
            if d.get("route") == "0x04":
                ctx.log("      ⛔ codec route shadow on the MIC BYPASS (0x04) — sidetone if the amp is on."); bad += 1

    # ── the wire: what the LAST re-arm actually wrote to the codec route/HPL + SCT relay ───────────
    route, hpl, s3e, s19 = _tape_rearm(tape)
    ctx.log("  -- LAST RE-ARM WIRE (sct tape -> hpi_frames; the SCT plane, chip-written truth) --")
    ctx.log("    codec P1/R0x0C (route) writes: %s   P1/R0x10 (HPL) writes: %s"
            % (route or "(none — route NOT re-asserted)", hpl or "(none)"))
    ctx.log("    sct 3e (VOCODER_IO) writes: %s   sct 19 (CARRIER) writes: %s"
            % (s3e or "(none)", s19 or "(none)"))
    # SCT-plane defect from the WIRE (the reliable source): the re-arm must LEAVE 3e at 0c (relay-IN),
    # else RX cannot decode -> "no audio".
    if s3e and s3e[-1] != "0c":
        ctx.log("      ⛔ re-arm left VOCODER_IO at 3e=%s (want 0c relay-IN) — RX will not decode." % s3e[-1]); bad += 1
    if not route:
        ctx.log("      ⚠ the re-arm made NO P1/R0x0C write — it relies on a route the SCT may have re-parked"
                " on the mic bypass (the mic-bypass defect class). The GPIO/route-shadow trace above is the"
                " readable cross-check.")

    # ── B's delivery across A's overs ─────────────────────────────────────────────────────────────
    dlv = re.findall(r"rx-delivered=(\d+)\s+rx-decoded=", rxo)
    ctx.log("  -- PEER DELIVERY (B=%s listened through A's overs) --" % rx)
    ctx.log("    rx-delivered=%s (0 with overs keyed = B heard nothing; combine with A's 3e/19 above)"
            % (dlv[-1] if dlv else "?"))

    ctx.log("  ⇒ %d measured defect(s) across %d over(s). n=1 per over — re-run for spread."
            % (bad, len(snaps) - 1))
    return 0

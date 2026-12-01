"""paircap — HackRF + dsd-fme: is the over REAL DECODABLE DMR, or is the receiver deaf? Paired, per key.

Why: an RX-side verdict needs corroborating by an instrument that can tell real DMR from a carrier, and the TinySA
cannot. It is the bench's FREQUENCY AUTHORITY, but it only sees POWER. An unmodulated, mistuned or mis-framed carrier
reads ~72 dB peak-to-floor exactly like a good burst, and a receiver is CORRECTLY deaf to it. So "RF PRESENT +
delivered=0" does NOT establish an RX fault. This recipe settles it by handing the SAME key-down to a THIRD-PARTY
DECODER:

    ON-AIR  = dsd-fme recovers a call (TGT/SRC) from the HackRF capture -> the transmission was DMR
    STRICT  = ...AND a CRC-valid Voice LC Header -> a STOCK radio would OPEN this call
    LINK    = our receiver reports rx-delivered>0 on that same key-down

and the pairing rule that makes a null meaningful: A SILENT RECEIVER ONLY MEANS SOMETHING WHEN ON-AIR
PASSED IN THE SAME CELL. Otherwise the cell says nothing about the receiver at all.

ON-AIR is lenient on purpose, and STRICT is the one that matters (bench.py's own header records why): dsd-fme
reconstructs TGT/SRC from the embedded LC spread across a superframe even when the Voice LC HEADER failed CRC, so a
TX can "decode" off air while a stock radio would never open the call. A cell that is ON-AIR but STRICT FAIL is a TX
defect wearing a pass.

ONE CALL PATH, ONE DECODER. The call is `_common.clean_call`, the SAME primitive txburst, dmr2rx and every live
recipe key, so LINK here is directly comparable to `delivered` there. The decode is `bench.py file`, the SOP's
validated GNU-Radio->dsd-fme chain. Nothing is reimplemented here (R-S5).
Warning: this recipe deliberately does NOT drive `pair_capture.py`, which owns a SECOND copy of "arm the RX and key
the TX" that still fires the retired `voice dmr rxc2` / `voice dmr ber` family: it VOIDs with "transmitter did not
key" because the command no longer dispatches.

⚠ THE TOOLBOX BOUNDARY. hackrf_transfer, dsd-fme and numpy live ONLY in the toolbox; benchctl runs
outside it. So the radios are driven HERE (benchctl owns the lock, the ports and the PA-safe
teardown) and only capture + decode are delegated with `toolbox run`. Neither delegated step touches
a radio.

Keys the PA into the standing dummy load: (keys+1) x ~secs of PA-hot (the +1 is the prep cell). The toolchain
selftest runs FIRST and the run REFUSES a hardware verdict on a broken chain. Every setting changed for the run (APC
cap, txpat/patchk, `ptt enc`, roles) is restored afterwards.

Args: keys=3  secs=8  rxpad=14  plain=1  freq=440000  lna=24  vga=8  keep=0
      send=voice|ctl (ctl: each cell keys ONE control data call via ctlrx._ctl_one)  paylen=14 (ctl, HEX)
      defer=1                  — capture every cell first and run capqual + decode + the verdicts AFTER the last
                                 key. Inline decoding stretches the keying cadence to ~65 s; qualify keys every ~29 s,
                                 and a fault that shows only at that cadence is invisible to an inline paircap.
      gains=32:8,32:16,24:16   — sweep HackRF gain, one cell per pair (sets keys)
      ifo=250000               — park the carrier this far off DC (0 disables; see the code)
      via=service              — listen via the boot-armed BACKGROUND SERVICE (front-panel path), not
                                 the console `dmr2 rx`. The console path WORKS; the garbage-over failure is on the
                                 SERVICE path. With keys=N and NO re-prep between overs this reproduces
                                 the multi-over shared-state condition. Per over it
                                 logs kp (garbage discriminator) AND the TX keyed-PLL delta incl.
                                 NO-CARRIER (nocar>0 = the TX radiated no carrier this key = "failing
                                 TX / we captured noise"). Pair with codec=3 txpat=5 keep=1. cap=1 / rearm=1: see
                                 _service_over.
                                 Without codec (plain=1, the default) the service path runs PLAIN:
                                 RX `ptt enc 0` for the run (restored to 1 after), TX `dmr2 tx dN plain`
                                 — with txpat=5 that is the channel-only BER control for the kp loss.
      txapc=<hex>              — cap the TX's DAC0 APC (`rf apccap`) for the run, restored to ff after
                                 (RX-overload A/B: does a weaker TX lower our RX's error rate?).
                                 txapc=link resolves the MEASURED realistic-link level for the TX radio
                                 (benchlib.LINK_APC) — use it for any link-quality number; full power
                                 overloads the RX on this bench.
      txpat=5                  — key the KNOWN-PLAINTEXT decrypt-correctness fixture on the TX so the
                                 RX prints kp (`decrypt-correct: kp_ok`), the ONLY per-over metric
                                 that separates a garbage over (kp≈0) from a good one. On real voice
                                 the RX only prints `matched`, which is known-misleading. Reset
                                 to 0 after the cells. Use WITH codec=3. Per-cell kp lands in rx_call<n>.
      codec=3                  — key the ENCRYPTED v3 codec (advancing IV) instead of
                                 plain (v3 is the only codec). Provisions distinct roles (TX 0 / RX 1) on
                                 BOTH radios after prep. Implies plain=0. Unset => plain, unchanged.
                                 Note: dsd-fme reads the DMR FRAME layer (sync/BER/embedded LC), which v3
                                 does NOT encrypt — so ON-AIR/STRICT still split a clean-on-air over
                                 (=> RX extraction fault) from a garbage-on-air over (=> TX fault),
                                 even though the voice payload is unreadable off-air. Per-cell v3
                                 DECODE quality (kp) is in each rx_call<n>.txt (clean_call saves it).
"""
import os, re, subprocess, sys, time

# Note: benchctl loads a recipe BY PATH and does NOT put the recipe directory on sys.path: every recipe inserts it
# itself (txburst.py is the nearest sibling, and this is its convention). Importing _common without this raises
# ModuleNotFoundError on the first line of run(), i.e. AFTER preflight has already opened both radios.
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
if __name__ == "__main__":                       # the offline --selftest from the REPO layout (vbert.py's convention)
    _here = os.path.dirname(os.path.abspath(__file__))
    sys.path[1:1] = [os.path.dirname(_here), os.path.join(os.path.dirname(os.path.dirname(_here)), "tools")]
import _common as C

RX_REQUIRED = True

LAB  = C.HOME                              # the bench directory (benchctl.HOME): the HackRF tools run there
WORK = os.path.expanduser("~/captures/bench")   # the HackRF capture directory on the bench host (as oraclecap.WORK)
RATE = 4000000


def _tb(ctx, args, timeout, tag):
    """Run one command inside the toolbox. Returns (rc, output). Touches no radio."""
    p = subprocess.run(["toolbox", "run"] + args, cwd=LAB, timeout=timeout,
                       stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    out = p.stdout.decode("utf-8", "replace")
    if p.returncode != 0:
        ctx.log("  ⚠ %s exited rc=%d" % (tag, p.returncode))
    return p.returncode, out


# SERVICE-PATH over (via=service). The default via=console listens with `dmr2 rx`, which WORKS; the garbage-over
# failure lives on the BACKGROUND SERVICE path (svc-ticks). This keys the TX and reads the LISTENER's `dmr2 stat`
# DELTA (kp = garbage discriminator) plus the TRANSMITTER's keyed-PLL DELTA (nocar = TX-keyed-with-NO-carrier =
# 'failing TX / capturing noise', measured at the source). Reuses uirx's helpers verbatim (R-S1). Over-to-over state
# is NOT reset (keys=N shares one prep), which is the condition the failure needs and uirx's per-over re-prep
# structurally hides.
def _service_prep(ctx, freq):
    """HW into a known DMR state on BOTH radios (mirrors clean_call's prep hw), then ARM the LISTENER's
    background service via a brief dmr2 rx handback — NOT a sustained console listen."""
    for sid in (C.B.RX_ID, C.B.TX_ID):
        for c, rs in (("dash off", 8), ("rf full", 25), ("rf freq %d" % freq, 12), ("rf pwr low", 8), ("sct boot 0", 40)):
            C.B.mon(sid, c, read_secs=rs, idle_gap=(30 if c.startswith("sct") else 8))
    C.B.mon(C.B.RX_ID, "dmr2 rx d2", read_secs=25, idle_gap=6.0)   # enter+handback -> service armed (uirx rearm)


def _service_over(ctx, secs, cap=False, cell=0, rearm=False, plain=False):
    """One service-path over. TX keys; the LISTENER receives via its background service (no console
    listen). Returns a clean_call-shaped rec plus the diagnostics (kp_pct, svc-ticks, nocar).
    cap=True dumps the RX rxcap ring (delivered pre-decrypt sub-frames) to rxcap_cell<n>.txt for
    offline v3-acquire / clean-MI-window analysis (is the garbage a corrupt-MI-DELIVERY over?).
    rearm=True does a brief console `dmr2 rx d2` handback BEFORE the over (the A/B: over 1 is
    clean because it follows the prep's console handback, so if EVERY over gets one and they all decode
    densely, the console prologue, not the service takeover, is what maintains the SCT delivery)."""
    import uirx as U, re as _re
    if rearm:
        C.B.mon(C.B.RX_ID, "dmr2 rx d2", read_secs=25, idle_gap=6.0)   # console enter+handback, then the service takes the over
    _spre = U._stat(C.B.RX_ID)
    rxp  = U._nums(_spre)
    txp0 = U._txpllwd(C.B.TX_ID)
    def _svc_reenter(txt):     # per-call crypto re-arm fire counter; delta>0 => the re-arm fired this over
        m = _re.search(r"svc-reenter=(\d+)", txt); return int(m.group(1)) if m else None
    reenter_pre = _svc_reenter(_spre)
    if rxp.get("svc_state") not in ("ran", "0", None):
        ctx.log("      ⚠ service not running the RX loop (svc-state=%s) — this over cannot measure the "
                "front-panel path" % rxp.get("svc_state"))
    if cap:
        C.B.mon(C.B.RX_ID, "dmr2 rxcap 1", read_secs=6)   # arm the RX raw-capture ring before the over
    tx   = C.B.mon(C.B.TX_ID, "dmr2 tx d%d%s" % (secs, " plain" if plain else ""), read_secs=secs + 30, idle_gap=8.0) or ""
    _spost = U._stat(C.B.RX_ID)
    if cap:
        dump = C.B.mon(C.B.RX_ID, "dmr2 rxcap dump", read_secs=20, idle_gap=6.0) or ""
        C.B.mon(C.B.RX_ID, "dmr2 rxcap 0", read_secs=6)
        lines = [l for l in dump.splitlines() if l.startswith("RXCAP")]
        try:
            open(ctx.artifact("rxcap_cell%d.txt" % cell), "w").write("\n".join(lines) + "\n")
            ctx.log("      cap: wrote %d RXCAP records -> rxcap_cell%d.txt" % (len(lines), cell))
        except Exception as _e:
            ctx.log("      cap: could not save rxcap (%s)" % _e)
    rxq  = U._nums(_spost)
    txp1 = U._txpllwd(C.B.TX_ID)
    reenter_post = _svc_reenter(_spost)
    d_reenter = (reenter_post - reenter_pre) if (reenter_pre is not None and reenter_post is not None) else None
    m = U.RELAY.search(tx); relayed = int(m.group(1)) if m else None
    def kpd(k):
        if k in rxq and k not in rxp: return rxq[k]        # absent-in-pre = true 0 baseline (uirx._kpdelta)
        return U._delta(rxp, rxq, k)
    d_kp_ok, d_kp_sf = kpd("kp_ok") or 0, kpd("kp_sf") or 0
    kp_pct = (100.0 * d_kp_ok / d_kp_sf) if d_kp_sf else None
    return {
        "relayed": relayed,
        "sub_frames": U._delta(rxp, rxq, "delivered"),
        "svc_ticks": U._delta(rxp, rxq, "svc_ticks"),
        "svc_state": rxq.get("svc_state"),
        "slot": U._delta(rxp, rxq, "slot_found"),
        "kp_ok": d_kp_ok, "kp_sf": d_kp_sf, "kp_pct": kp_pct,
        "tx_nocar": txp1["nocar"] - txp0["nocar"],
        "tx_keyed": txp1["keyed"] - txp0["keyed"],
        "reenter": d_reenter,   # crypto re-arm fires this over? >0 fired (should decode clean), 0 gated out
    }


def run(ctx, args):
    keys  = max(1, min(12, int(args.get("keys", "3"))))
    secs  = max(3, min(30, int(args.get("secs", "8"))))
    rxpad = int(args.get("rxpad", "14"))
    freq  = int(args.get("freq", "440000"))
    # HackRF gain is a per-radio property. A radio absent from benchlib.GAIN falls back to the VISIBLE canon rather
    # than inheriting another unit's numbers, and both ends of the range can VOID for OPPOSITE reasons:
    #     -l24 -g8   -> buried UNDER the DC/LO artefact (offset +73/+0 Hz, RMS dev 115-139 vs the
    #                   golden fixture's 1702, carrier-on 100% across a window holding an 8 s key)
    #     -l40 -g40  -> CLIPPED 14.3%, ampmax railed at 128
    # `gains` sweeps candidate pairs, ONE cell each, so the usable pair is found in a single bench
    # cycle instead of one cycle per guess. The LNA is the clipping stage (benchlib) but it is also
    # the ANALOG stage that lifts signal above a DC artefact added at the ADC, so the sweep moves LNA
    # and VGA independently rather than scaling both.
    # Target, from benchlib: ampmax in AMPMAX_MIN..MAX (60-120), clip 0.000%, dc_guard_ok true.
    # The default gain is resolved PER RADIO, never a literal: benchlib.GAIN is the one place a unit's coupling lives,
    # and per-unit CALIBRATION keyed by serial is R-S3's carve-out. A hardcoded 24/8 is the bench CANON, and a radio
    # that couples hard enough clips on it.
    import benchlib as BL
    _lna, _vga = BL.gain_for(BL.tx_id())
    gains = args.get("gains", "")
    pairs = [tuple(g.split(":", 1)) for g in gains.split(",") if ":" in g] or \
            [(args.get("lna", _lna), args.get("vga", _vga))]
    if not gains:
        ctx.log("  HackRF gain l%s/g%s for %s (benchlib.GAIN, measured — not the bench canon)"
                % (pairs[0][0], pairs[0][1], BL.tx_id()))
    if gains:
        keys = len(pairs)
        ctx.log("  GAIN SWEEP: %d cell(s), one per pair: %s"
                % (keys, " ".join("l%s/g%s" % pr for pr in pairs)))
    plain = args.get("plain", "1") not in ("0", "no", "off")
    # v3 provisioning. When the intermittent total-failure overs are on the ENCRYPTED path and PLAIN decodes 8/8
    # off-air, the TX RF/modulation chain is exonerated. `codec=3` keys the v3 advancing-IV voice codec so the HackRF
    # (the independent third observer that breaks the swap-moves-both confound) can judge whether an ENCRYPTED TX is
    # clean on air (=> RX-side extraction fault) or garbage on air (=> TX-side). v3 is the only codec, so `codec=3`
    # means ENCRYPTED (+ roles); codec unset => plain. Encrypted implies plain=0.
    codec = int(args.get("codec", "0"))
    if codec:
        plain = False
    # txpat=5: the KNOWN-PLAINTEXT decrypt-correctness fixture (as uirx). The RX kp metric (`decrypt-correct: kp_ok`)
    # only prints when the TX sends this pattern; on REAL voice the only per-over decode counter is `decrypt:
    # matched`, which is known-misleading (matched stays high while byte3/4 are wrong). So to catch a GARBAGE over
    # unambiguously (kp≈0 vs ~40-70% clean) the TX must key txpat 5. Off-air is still normal encrypted DMR (dsd-fme
    # reads the frame layer regardless), so ON-AIR/STRICT is unaffected. Reset to 0 after the cells. Only meaningful
    # with codec set (kp is a v3 decode proof).
    txpat = int(args.get("txpat", "0"))
    # via=service: listen via the boot-armed BACKGROUND SERVICE (front-panel path) instead of the console `dmr2 rx`.
    # With keys=N and no re-prep between overs this reproduces the multi-over shared-state condition, and per over
    # reports kp (garbage?) + TX nocar (failing TX / noise?).
    via = args.get("via", "console")
    svc_cap = args.get("cap", "0") not in ("0", "no", "off")  # dump RX rxcap per over (via=service)
    svc_rearm = args.get("rearm", "0") not in ("0", "no", "off")  # A/B: console dmr2 rx handback before each over
    keep  = args.get("keep", "0") not in ("0", "no", "off")
    defer = args.get("defer", "0") not in ("0", "no", "off")   # decode after the run, not between overs
    capsecs = secs + 22          # clean_call arms the RX, waits 5 s, THEN keys for `secs`
    # send=ctl: capture a CONTROL DATA CALL instead of a voice over, through the same HackRF + capqual + dsd-fme chain,
    # so data and voice are measured by ONE instrument (carrier offset, deviation/eye, what a third-party decoder
    # recovers). The key is ctlrx._ctl_one (the one data-call send + delta-scored RX verdict), not a second copy. Data
    # calls can need far more TX power than voice at the same cap (0x2c: voice 98 %, data NOTHING); this is the
    # instrument that says what differs on the air.
    send   = args.get("send", "voice")
    paylen = args.get("paylen", "14")            # HEX, as `ctl send`
    if send not in ("voice", "ctl"):
        ctx.log("send= must be voice or ctl (got %r)" % send); return 1
    if send == "ctl":
        capsecs = 34             # _ctl_one: RX data-listen arm + 5 s settle + ~2.2 s key + un-key, inside this

    # Park the signal off DC. The HackRF is ZERO-IF: tuning it to 440.000 while the radio transmits on 440.000 puts the
    # wanted carrier exactly under the LO leakage (carrier offset +73 Hz and +0 Hz, RMS deviation 115-139 against the
    # golden fixture's 1702; the golden fixture itself sits at -6817 Hz, i.e. it decodes BECAUSE it was captured off
    # DC). `benchlib.dc_guard_ok` gates on exactly this ("carrier offset within 1000 Hz of DC").
    # Note: the sign is the trap. Tuning the receiver to f+ifo puts the signal at -ifo, while gr_demod selects +ifo, so
    # it locks onto the IQ-imbalance MIRROR IMAGE, 47.5 dB down (a low DC margin is the symptom).
    # gr_demod centres pass 1 AT --if-offset and reports `offset = ifo + mean(discriminator)`, so
    # --if-offset is where the signal sits IN BASEBAND. To park it at +ifo the LO goes to f - ifo.
    ifo = int(args.get("ifo", "250000"))
    lo_hz = freq * 1000 - ifo
    if ifo:
        ctx.log("  IF offset %+d Hz: HackRF LO -> %.3f MHz so the carrier lands at %+d Hz in "
                "baseband, clear of the LO leakage." % (ifo, lo_hz / 1e6, ifo))

    ctx.log("paircap: %d cell(s) x %d s (%s, RX via %s) at %d kHz — ON-AIR + STRICT + LINK from ONE key-down."
            % (keys, secs, "PLAIN" if plain else (("ENCRYPTED v%d" % codec) if codec else "ENCRYPTED"),
               "SERVICE (front-panel)" if via == "service" else "console", freq))
    ctx.log("  ⚠ KEYS THE PA into the standing dummy load.")

    # ── PATH GATE: the decoder must be trustworthy BEFORE any radio result is read from it ────────
    rc, out = _tb(ctx, ["python3", "bench.py", "selftest"], 600, "selftest")
    for ln in out.splitlines():
        if ln.strip():
            ctx.log("  " + ln.rstrip()[:400])
    if "toolchain TRUSTWORTHY" not in out:
        ctx.log("  ⛔ REFUSING: the golden-fixture selftest did not pass. A hardware verdict from a "
                "broken decode chain is worse than no verdict — it would blame a radio for the tool.")
        return 1

    os.makedirs(WORK, exist_ok=True)

    # ── PREP ONCE PER SESSION (clean_call's own contract: a per-call reload HANGS the SCT) ────────
    if via == "service":
        ctx.log("  service prep (hw + ARM the listener's background service; NO console listen):")
        _service_prep(ctx, freq)
        prep_rec = {"relayed": None, "sub_frames": None}
    else:
        ctx.log("  prep cell (state into a known DMR state; scored but NOT captured):")
        prep_rec = C.clean_call(ctx, secs=secs, rxpad=rxpad, plain=plain, prep=True)

    # provision v3 on BOTH radios AFTER prep: `sct boot 0` reloads the SCT baseband, not the monitor's g_voice_codec,
    # so the setting survives prep and rides every scored cell (prep=False). TX=role 0, RX=role 1: the two MUST differ
    # (mode_dmr `dmr2 role`, bit31 of IV_0) or they share keystream. Read the echo back (R-C1): a cell scored on the
    # wrong codec is not the measurement.
    # Note: mon/TX_ID/RX_ID live in benchctl (imported in _common as C.B), NOT benchlib, and using C.B's IDs
    # guarantees the SAME two radios clean_call keys are provisioned, even if benchlib.tx_id() ever diverged from
    # benchctl.TX_ID.
    if codec:
        for who, role in ((C.B.TX_ID, 0), (C.B.RX_ID, 1)):
            e2 = C.B.mon(who, "dmr2 role %s" % role, read_secs=6) or ""   # v3 is the only codec; only the role is set
            rm = re.search(r"dmr2 role = (\d)", e2)
            ok = bool(rm) and int(rm.group(1)) == role
            ctx.log("  v3 provision %s: role=%s  %s"
                    % (who, rm.group(1) if rm else "?",
                       "OK" if ok else "⚠ ECHO MISMATCH — this run's cells are VOID for v3"))
            if not ok:   # VOID means VOID: no cell is scored (possibly one IV_0 half on both)
                ctx.log("  ⛔ VOID: the v3 role on %s is not %d (`dmr2 role` refused or did not echo) — not scoring a run whose two "
                        "radios may share keystream" % (who, role))
                return 1

    # arm the known-plaintext fixture on the TX so the RX prints kp, the ONLY per-over metric that cleanly separates a
    # garbage over (kp≈0) from a good one. Reset after cells.
    if txpat:
        e = C.B.mon(C.B.TX_ID, "hw txpat %s" % txpat, read_secs=6) or ""
        C.B.mon(C.B.RX_ID, "dmr2 patchk 1", read_secs=6)          # arm the L6 kp check on the LISTENER (as uirx)
        ctx.log("  txpat %d on %s + patchk 1 on %s (RX kp = decrypt-correctness vs known plaintext): %s"
                % (txpat, C.B.TX_ID, C.B.RX_ID, "armed" if ("txpat" in e.lower() or "pat" in e.lower()) else e.strip()[:60]))

    # Plain on the service path (the channel-only BER control). The console path passes `plain` on its own
    # `dmr2 rx`; the SERVICE re-arms each call from the RX radio's g_enc_on, so a plain service run must switch that
    # off for the run (`ptt enc 0`, session-only, applied live) and put it back after. The TX keys `dmr2 tx dN plain`
    # (_service_over). With txpat=5 the RX kp then measures the CHANNEL with no crypto in the path: compare against a
    # codec=3 run to split channel BER from crypto.
    # `txapc=<hex>` caps the TX's DAC0 APC (`rf apccap`) for an RX-overload A/B: when the independent receiver sees
    # clean air while OUR RX drops ~7 % of plain sub-frames at very high bench RSSI, a saturating RX front end must
    # LOWER its error rate under a weaker TX. Echo-checked (R-C1), restored to ff after the cells, and a sticky knob in
    # benchctl so a killed run cannot leak it.
    ok_, txapc = C.txapc_cap(ctx, args.get("txapc"))      # one implementation (_common), shared with oraclecap
    if not ok_:
        return 1
    # An ENCRYPTED measurement on CLEAR radios is not a measurement: kp reads 0 % on radios left persisted enc=CLEAR
    # (e.g. by pairota), which reads as a firmware defect. Refuse to score.
    if not plain:
        bad = []
        for sid in (C.B.TX_ID, C.B.RX_ID):
            m = re.search(r"LIVE:.*?\benc=(\w+)", C.B.mon(sid, "cfg show", read_secs=8) or "")
            if not m or m.group(1) != "AES":
                bad.append("%s enc=%s" % (sid, m.group(1) if m else "?"))
        if bad:
            ctx.log("  ⛔ VOID: an ENCRYPTED run on radios that are not encrypting (%s) — kp would read 0 %% for the "
                    "wrong reason. Run `provision` (or `voice enc on` + `cfg save`) first." % ", ".join(bad))
            return 1
    svc_plain = (via == "service" and plain)
    if svc_plain:
        e = C.B.mon(C.B.RX_ID, "ptt enc 0", read_secs=6) or ""
        ctx.log("  service PLAIN: RX %s `ptt enc 0` -> %s" % (C.B.RX_ID, "OK" if "off (plain)" in e else
                "⚠ NO ECHO — cells may be scored ENCRYPTED: " + e.strip()[:60]))

    cells = []
    pending = []                                                # defer=1: cells captured, scored after the run
    def _score(i, iq, rec, relayed, link, lna, vga):
        """One cell's capqual + decode + paired verdict: inline (default) or after the run (defer=1)."""
        onair = strict = None
        contradicted = False
        info = ""
        if not os.path.exists(iq) or os.path.getsize(iq) < 10_000_000:
            ctx.log("  cell %d: ⚠ capture missing/short — ON-AIR is UNKNOWN for this cell, "
                    "so it says nothing about the receiver either." % (i + 1))
        else:
            # Capture health first: a decode verdict from an unhealthy capture is not evidence about a radio (it can
            # report "nothing decodable on air: a TX finding" for a cell whose receiver DELIVERED 136 frames).
            # `bench.py tx` applies both capqual guards on every keyed measurement; the `file` path does not, so
            # they are applied here.
            qrc, qout = _tb(ctx, ["python3", "bench.py", "capqual", iq,
                                  "--if-offset", str(ifo)], 900, "capqual")
            for ln in qout.splitlines():
                if ln.strip():
                    ctx.log("      " + ln.rstrip()[:400])   # 400, not 170: a shorter cut drops the RMS-deviation value
            if qrc != 0:
                ctx.log("      ⇒ capture VOID — this cell scores NEITHER end. The HackRF arm is the "
                        "thing to fix, not a radio.")
                cells.append((None, None, link, False))   # capqual refused: unusable, NOT a contradiction
                ctx.log("  cell %d/%d (l%s/g%s): relayed=%-5s delivered=%-5s | ON-AIR=void  LINK=%s"
                        % (i + 1, keys, lna, vga, relayed, rec.get("sub_frames"),
                           "yes" if link else "NO"))
                # A VOID cell must still honour keep=0: an early exit that skips the delete below leaks each
                # capqual-refused cell's ~0.4 GB IQ file (tens of GB a day, until preflight refuses for lack of disk).
                if not keep and os.path.exists(iq):
                    os.remove(iq)
                return
            rc, out = _tb(ctx, ["python3", "bench.py", "file", iq, "--rate", "4e6",
                                "--bw", "7000", "--sym", "4800",
                                "--if-offset", str(ifo)], 900, "decode")
            for ln in out.splitlines():
                if ln.strip():
                    ctx.log("      " + ln.rstrip()[:400])   # 400, not 170: a shorter cut drops the RMS-deviation value
            m = re.search(r"calls=(\d+)", out)
            if m:
                onair  = int(m.group(1)) > 0
                strict = "STRICT PASS" in out
            info = out
        if not keep and os.path.exists(iq):
            os.remove(iq)

        # ── THE PAIRED VERDICT ───────────────────────────────────────────────────────────────────
        if send == "ctl":
            # a data call is not a voice call: `calls=` is not its verdict. Report the RX outcome beside the
            # capture's own measurements (logged above), to be compared against a voice run.
            ctx.log("  cell %d/%d (l%s/g%s): CTL %s  | capture decode calls=%s (voice-call count; not the verdict)"
                    % (i + 1, keys, lna, vga, rec.get("ctl_tag"), "?" if onair is None else onair))
            cells.append((None, None, rec.get("sub_frames", 0) > 0, False))
            return
        if onair is None:
            tag = "NO RESULT (capture void) — scores NEITHER end"
        elif not onair and link:
            # "the air carried nothing decodable" and "our receiver decoded 136 frames of it" cannot both be true of
            # one key-down. When two independent paths contradict, the instrument is the suspect, never the radio the
            # other path just vindicated (txburst.py carries the same rule for its TinySA arm, R-P1).
            tag = ("⛔ INSTRUMENTS CONTRADICT — the capture DECODED NOTHING on a key-down our own "
                   "receiver delivered. VOID the capture arm, not the radio.")
            onair = None
            contradicted = True               # the decoder RAN and disagreed — not merely unusable
        elif not onair:
            tag = ("⛔ NOTHING DECODABLE ON AIR — a TX finding. The receiver result carries no "
                   "information, but the capture says the transmission was not recoverable DMR.")
        elif not strict and not link:
            # STRICT is reported, not used as the LINK verdict. Cells can fail STRICT IDENTICALLY and still deliver
            # 124 and 126 frames, and a property present on both the failing and the succeeding cells CANNOT be the
            # discriminator between them: that is the within-run control, sitting in the same table.
            # So a missing CRC-valid Voice LC Header is a REAL and PERSISTENT TX defect (a STOCK radio would not open
            # the call) and it is surfaced loudly below, but the LINK verdict turns on ON-AIR vs delivery, which is
            # the pair this tool exists to compare.
            tag = ("⛔ REAL NEGATIVE — a third-party decoder recovered the call from the air and OUR "
                   "receiver reported nothing. RX fault. (STRICT also fails here, but it fails on "
                   "delivering cells too, so it does not explain THIS cell.)")
        elif not strict and link:
            tag = ("✅ LINK OK — decodable DMR on air and the receiver got it.  ⚠ STRICT FAIL: no "
                   "CRC-valid Voice LC Header, so a STOCK radio would NOT open this call. Real TX "
                   "defect, but NOT what makes overs die — this cell delivered.")
        elif link:
            tag = "✅ PASS — decodable DMR on air AND the receiver reported it."
        else:
            tag = ("⛔ REAL NEGATIVE — a stock radio would have opened this call and OUR receiver "
                   "reported nothing. RX fault, established rather than assumed.")
        ctx.log("  cell %d/%d (l%s/g%s): relayed=%-5s delivered=%-5s | ON-AIR=%s STRICT=%s LINK=%s  %s"
                % (i + 1, keys, lna, vga, relayed, rec.get("sub_frames"),
                   "?" if onair is None else ("yes" if onair else "NO"),
                   "?" if strict is None else ("yes" if strict else "NO"),
                   "yes" if link else "NO", tag))
        cells.append((onair, strict, link, contradicted))

    # the deferred cells' IQs are deleted only by _score; a later cell that raises (a USB drop, a clean_call exception)
    # would leave every pending ~0.25-0.4 GB capture behind despite keep=0. The finally removes them.
    inflight = [None, None]          # (iq, cap) of the cell being captured: not yet in `pending`, not yet scored
    try:
        for i in range(keys):
            lna, vga = pairs[i] if gains else pairs[0]
            iq = "%s/paircap_%d_%d.iq" % (WORK, int(time.time()), i + 1)
            inflight[0] = iq
            cap = C.hackrf_rx(ctx, ["toolbox", "run", "hackrf_transfer", "-r", iq, "-f", str(lo_hz),
                 "-s", str(RATE), "-n", str(RATE * capsecs), "-l", lna, "-g", vga, "-a", "0"], capsecs + 30,
                cwd=LAB, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
            inflight[1] = cap
            # hackrf_transfer's own output is kept (R-C2): sent to DEVNULL, a device error (no board, USB busy, short
            # transfer) and a genuinely silent air read identically as "ampmax at the noise floor". On a VOID capture
            # the rc + its last lines are logged beside the verdict.
            time.sleep(2.0)                       # let the SDR settle before the RX arm starts

            if send == "ctl":
                import ctlrx as CR                # the ONE data-call send + delta-scored verdict
                sent_, tag_ = CR._ctl_one(ctx, i + 1, keys, paylen, min(C.B.RX_LISTEN_MAX_S, 18))
                rec = {"relayed": 1 if sent_ else 0, "sub_frames": 1 if tag_ == "DELIVERED" else 0, "ctl_tag": tag_}
            elif via == "service":
                rec = _service_over(ctx, secs, cap=svc_cap, cell=i + 1, rearm=svc_rearm, plain=plain)  # TX keys; listener via its service
            else:
                rec = C.clean_call(ctx, secs=secs, rxpad=rxpad, plain=plain, prep=False)

            try:
                hout = (cap.communicate(timeout=capsecs + 90)[0] or b"").decode("utf-8", "replace")
            except Exception:
                ctx.procs.kill(cap); hout = "(hackrf_transfer killed after timeout)"   # the process group + the in-container capture (benchctl.kill_proc)
            hlog = [l.strip() for l in hout.splitlines() if l.strip()]
            ctx.log("      hackrf_transfer rc=%s  %s" % (cap.returncode, " | ".join(hlog[-3:])[:220]))
            relayed = rec.get("relayed")
            link    = (rec.get("sub_frames") or 0) > 0
            if via == "service" and send != "ctl":
                kpp = rec.get("kp_pct")
                ctx.log("      service over: kp %s/%s=%s  svc-ticks Δ%s  deliv Δ%s  slot Δ%s  re-arm Δ%s  |  "
                        "TX keyed+%s NO-CARRIER+%s  %s"
                        % (rec.get("kp_ok"), rec.get("kp_sf"), ("%.1f%%" % kpp) if kpp is not None else "?",
                           rec.get("svc_ticks"), rec.get("sub_frames"), rec.get("slot"), rec.get("reenter"),
                           rec.get("tx_keyed"), rec.get("tx_nocar"),
                           "⛔ TX HAD NO CARRIER THIS KEY (failing TX — the over was noise)"
                           if (rec.get("tx_nocar") or 0) > 0 else "TX carrier OK this key"))
                if kpp is not None and kpp < 5.0 and (rec.get("reenter") or 0) > 0:
                    ctx.log("      ↳ ⚠ the crypto re-arm FIRED (re-arm Δ>0) yet kp≈0 — a clean g_vrx still "
                            "failed to decode: the fault is the v3 RE-ACQUIRE, not the re-arm gate.")
                elif kpp is not None and kpp < 5.0 and (rec.get("reenter") == 0):
                    ctx.log("      ↳ ⚠ the crypto re-arm did NOT fire (re-arm Δ0) — g_vrx kept the prior "
                            "over's session: the fault is the re-arm GATE (carrier_now/!call_active/cooldown).")

            if defer:
                pending.append((i, iq, rec, relayed, link, lna, vga))   # decode after the run: keeps the keying cadence
            else:
                pending.append((i, iq, rec, relayed, link, lna, vga))
                _score(*pending[0]); pending.pop(0)
            inflight[0] = inflight[1] = None

        if defer and pending:
            ctx.log("  defer=1: %d cell(s) captured at the keying cadence; scoring now" % len(pending))
            while pending:
                _score(*pending[0]); pending.pop(0)   # popped AFTER: a cell whose _score raised stays owed
    finally:
        if inflight[1] is not None and inflight[1].poll() is None:
            ctx.procs.kill(inflight[1])     # the capture of the cell that raised: killed (its group + the in-container capture), not left to teardown
        if not keep and inflight[0] and all(_c[1] != inflight[0] for _c in pending):
            pending.append((None, inflight[0]))
        if not keep:
            for _c in pending:
                try:
                    os.remove(_c[1])
                except OSError:
                    pass
            if pending:
                ctx.log("  ⚠ %d deferred cell(s) never scored (the run stopped early): their captures were removed (keep=0)" % len(pending))
    if txapc:
        C.txapc_restore(ctx)
    if svc_plain:   # restore the provisioned AES state (radios persist DMR+AES; `ptt enc` is session-only)
        e = C.B.mon(C.B.RX_ID, "ptt enc 1", read_secs=6) or ""
        ctx.log("  service PLAIN: RX restored `ptt enc 1` -> %s" % ("OK" if "ON (AES)" in e else "⚠ " + e.strip()[:60]))
    if txpat:
        C.B.mon(C.B.TX_ID, "hw txpat 0", read_secs=6)      # reset the fixture (as uirx.py does)
        C.B.mon(C.B.RX_ID, "dmr2 patchk 0", read_secs=6)   # and the listener's kp check

    # ── SUMMARY ───────────────────────────────────────────────────────────────────────────────────
    if send == "ctl":
        dl = sum(1 for c in cells if c[2])
        ctx.log("-- DONE --  send=ctl: %d/%d control messages DELIVERED; per-cell capture measurements above"
                % (dl, keys))
        return 0 if dl == keys else 1
    scored   = [c for c in cells if c[0] is not None]
    # ON-AIR is the link discriminator; STRICT is a property of the TRANSMISSION, reported apart.
    rxfault  = [c for c in scored if c[0] and not c[2]]          # decodable on air, receiver silent
    txfault  = [c for c in scored if not c[0]]                   # nothing decodable was on air
    good     = [c for c in scored if c[0] and c[2]]
    strictbad = [c for c in scored if c[0] and not c[1]]
    strictbad_ok = [c for c in strictbad if c[2]]                # ...that DELIVERED anyway
    ctx.log("-- DONE --")
    ctx.log("  prep cell: relayed=%s delivered=%s (not captured — context only)"
            % (prep_rec.get("relayed"), prep_rec.get("sub_frames")))
    ctx.log("  cells=%d scored=%d  PASS=%d  RX-fault=%d  TX-fault=%d  void=%d"
            % (keys, len(scored), len(good), len(rxfault), len(txfault), keys - len(scored)))
    if strictbad:
        ctx.log("  ⚠ STRICT FAILED on %d of %d scored cell(s): no CRC-valid Voice LC Header, so a "
                "STOCK radio would not open these calls. That is a REAL TX defect." % (len(strictbad), len(scored)))
        if strictbad_ok:
            ctx.log("    …but %d of those DELIVERED anyway, so STRICT is NOT the discriminator for "
                    "the dead overs. A property shared by the working and the failing cells cannot "
                    "explain the difference between them." % len(strictbad_ok))
    if not scored:
        ctx.log("  ⛔ NO VERDICT: every capture voided. This run says nothing about either end.")
        return 1
    contra = [c for c in cells if c[3]]
    if contra:
        ctx.log("  ⛔ %d cell(s) CONTRADICTED: the capture arm found nothing decodable on a key-down "
                "our own receiver delivered. Treat the HackRF arm as VOID for this run and fix it "
                "before it is allowed to judge either radio." % len(contra))
    if txfault and not rxfault:
        ctx.log("  ⇒ THE TRANSMITTER IS THE FAULT. On every scored cell the air carried nothing a "
                "stock radio would open, so 'the receiver was deaf' is REFUTED for these overs.")
    elif rxfault and not txfault:
        ctx.log("  ⇒ THE RECEIVER IS THE FAULT, and this is the first evidence today that can carry "
                "that claim: a third party opened the call from the air on the same key-down.")
    elif rxfault and txfault:
        ctx.log("  ⇒ BOTH ENDS FAIL, on different cells — %d TX, %d RX. That is consistent with the "
                "INTERMITTENCY the operator reported and means neither end alone explains it."
                % (len(txfault), len(rxfault)))
    if len(scored) < 3:
        ctx.log("  ⚠ n=%d. The standing rule is no verdict on n<3 — re-run with keys=3 or more "
                "before this is quoted as a result." % len(scored))
    return 0 if good and not rxfault and not txfault else 1


def _selftest():
    """The deferred cells' captures are removed by a finally around the key loop (keep=0), and the deferred
    scoring pops each cell before scoring it so that finally sees only the cells never scored."""
    src = open(os.path.abspath(__file__)).read().split("def _selftest", 1)[0]
    ok = re.search(r"\n    try:\n        for i in range\(keys\):", src) is not None
    ok &= re.search(r"\n\s+while pending:\n\s*_score\(\*pending\[0\]\); pending\.pop\(0\)", src) is not None
    ok &= "ctx.procs.kill(inflight[1])" in src and "pending.append((None, inflight[0]))" in src
    ok &= re.search(r"\n    finally:\n(?:        [^\n]*\n){0,6}?        if not keep:\n            for _c in pending:\n\s*try:\n\s*os\.remove\(_c\[1\]\)", src) is not None
    print("paircap selftest:", "PASS" if ok else "FAIL — the deferred-IQ cleanup is not in place")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(_selftest() if "--selftest" in sys.argv else 0)

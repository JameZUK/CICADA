"""sqcal — MEASURE the SCT's SQ inputs on OUR bench, so SQ detection can be turned back ON.

Why: a DMR entry that clears DMR_CALL_OPTION (0x79) Data[0] bit 6, "SQ detection enable", is a deliberate deviation
(with it SET the call did not open on this bench: delivery 0; clearing it restored 315). But the CT3258 spec §1.2.16
says NEW_EVENT 12/13 (carrier detected/lost) are emitted ONLY "if CT3258 is to do carrier detection (SQ)". Stock's
decrypting capture (clear audio, confirmed by ear) carries exactly those two events and nothing else, and the whole
audio-enable chain is keyed off event 12: amp gate on within 0.7 ms, then the HPL unmute ~80 ms later at the real call
start. With SQ off there is NO 12, the call-active transition never fires (trans=0, measured), HPL is never unmuted,
and the radio is SILENT while still delivering frames.

The stock-faithful fix is to turn SQ back ON and calibrate it for this RF path, not to invent a different trigger
(R-R6). SQ_LEVEL (0x6C) is the calibration command, and the firmware replays STOCK'S captured thresholds, values that
encode stock's antenna path.

WHAT IT MEASURES. SQ_LEVEL is both setter and reader (§1.2.70). The query reply is:
    0x6C | NB_RSSI(1) | WB_RSSI(1) | OOBE level(2) | Inband level(2)      real dBm = value - 137
Samples the RX radio with NO signal, then again while the TX radio transmits, and reports both.

WHAT SHIPS (13-byte SQ_LEVEL record), decoded against Table 1-151:
    GAIN_ADJUST 0x00 · EXT_LNA_GAINL 0x00 · Forced-RF-Gain 0x00 · OOBE_INTV 0x3c (60 x 1.333 ms)
    OOBE_HI_D 0x0f3c · OOBE_LO_D 0x0a8c · OOBE_HI_A 0x0f3c · OOBE_LO_A 0x0a8c
    (spec defaults are HI 0x4000 / LO 0x0400; stock's are far lower, i.e. tuned to stock's path.)
This is byte-identical to stock's record, 12/12, verified against the capture .raw (never the .txt, which truncates
this very record to 5 of 12 payload bytes):
        stock  14 84a961 000d 05 6c | 00 00 00 3c 0f 3c 0a 8c 0f 3c 0a 8c | 0044
        ours   S_RAW(0x05,0x6c,      0x00,0x00,0x00,0x3c,0x0f,0x3c,0x0a,0x8c,0x0f,0x3c,0x0a,0x8c)
So no threshold change is warranted by this recipe's output. EXT_LNA_GAINL matters especially: §1.2.70 makes it the
SCT's declaration of the EXTERNAL LNA GAIN BAND (00 = <6 dB, 01 = 6-12, 10 = 12-18, 11 = 18-24), which the SCT needs to
compute RSSI at all; a wrong belief about it invites a "fix" that would desynchronise the firmware from stock.
Note: the reference is a cold ENTRY capture. If stock writes 0x6c a SECOND time later (e.g. the per-unit cal block its
calibration derives), this capture cannot show it, and that remains the open question behind the dead measurement
block.

THIS RECIPE WRITES NO THRESHOLD. It measures and PROPOSES thresholds (its arms poke the SCT and the RFIC at runtime;
nothing is saved). Choosing the value is a separate, reviewed change: the never-guess rule applies to a squelch
threshold as much as to a register (R-R1).

Encrypted DMR into the bench dummy load, <=22 s.  Args: who_rx=rx|tx  secs=14  n=6  sq=1|0 (enable SQ, default 1)
      armed=1 (reset so boot re-arms DMR, then sample: the CORRECTED digital arm)
      analog=1 (boot the SCT analog and sample there: the (a)/(b) discriminator)
      bw25=1 (BANDWIDTH PROBE: in the DIGITAL personality force AT1846S reg 0x30 = 0x7026
             (25 kHz) for the sampling only, then restore. OOBE measures energy ABOVE 3 kHz, which
             12.5 kHz attenuates; this separates 'the estimator is dead' from 'there is nothing to
             measure in a narrowband channel'. DIAGNOSTIC ONLY: 25 kHz breaks DMR demod, and the
             original value is restored in a finally:.)
      setup=1|0 (stock's calibration setup + 2 s settle before sampling, default 1: the variable the cold probes
             never tested)
"""
import os, re, sys, time
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import benchctl as B

RX_REQUIRED = False

# BISECTION RECORD SETS. Each is a SUBSET of dmr_rx_enter (mode_dmr.inc.c), applied on top of the analog baseline to
# find which record stops the SCT's OOBE estimator. The bytes are copied from that table (itself gated against stock's
# capture by check_dmr_entry.py), so the provenance is "the shipped digital entry", not a fresh capture replay.
# Note: `diag raw` has uint8_t buf[12] and SILENTLY DROPS anything beyond it. A 0x70 record is field +
# 11 data = EXACTLY 12, i.e. it fits with nothing to spare, so every write is checked below against
# the "sent N bytes" the monitor echoes. pace_ms mirrors the S_DELAY(50) between the 0x70 blocks.
PROBE_SETS = {
    "mode": (0, [("05", "18 01 00 00"), ("05", "1a 82")]),
    # step 3: the detection / reporting fields, in dmr_rx_enter's own order. 0x79 is BACK on this
    # list -- its SQ bit is the known DELIVERY gate, but its effect on the 0x6c READBACK has never
    # been tested, and those are different questions. pace 100 ms because a 0x10 VOCODER_SEL CHANGE
    # costs the SCT a ~1.2 s vocoder reload (measured on the stock key sequence).
    "det":  (100, [("00", "2d 01"),
                   ("05", "79 41 40 42 44 08"),
                   ("00", "10 04"),
                   ("00", "10 10"),
                   ("05", "2f 01"),
                   ("05", "1d ff"),
                   ("05", "41 00 1d 00 00 00")]),
    # step 4: 0x79 ALONE. Prime suspect within 'det' — enabling SQ detection hands the carrier
    # decision to the SCT's own state machine, which is exactly the thing that would stop a
    # free-running OOBE readout. One record, so a positive result is unambiguous.
    "sq79": (0, [("05", "79 41 40 42 44 08")]),
    # step 5: binary split of what is left of 'det' after 0x79 was cleared.
    #   det_a = CODEC_SELECT + the VOCODER_SEL pair (a 0x10 CHANGE costs a ~1.2 s vocoder reload,
    #           so this group plausibly reloads the SCT's DSP out from under the estimator)
    #   det_b = the reporting / sync / modulator-output fields
    "det_a": (100, [("00", "2d 01"), ("00", "10 04"), ("00", "10 10")]),
    "det_b": (50,  [("05", "2f 01"), ("05", "1d ff"), ("05", "41 00 1d 00 00 00")]),
    # step 6: det_a froze the estimator, so the culprit is 2d, or the 0x10 pair, or their
    # combination. One record each resolves it: cs2d alone, then voc alone if needed.
    "cs2d": (0,   [("00", "2d 01")]),
    "voc":  (100, [("00", "10 04"), ("00", "10 10")]),
    "eq":   (50, [("00", "70 01 84 5c 3b e1 3f 62 84 57 3c 7b"),
                  ("00", "70 21 84 5c 3b e1 3f 62 84 57 3c 7b"),
                  ("00", "70 02 87 bd 39 79 42 67 87 e8 37 3e"),
                  ("00", "70 22 87 bd 39 79 42 67 87 e8 37 3e"),
                  ("00", "70 03 98 67 37 e6 3e c2 98 57 39 13"),
                  ("00", "70 23 98 67 37 e6 3e c2 98 57 39 13")]),
}
_RAW = []   # every raw reply, so a BAD READ is never decoded as a measurement


def _q6c(sid):
    """One `sct query 6c`, decoded. Returns (nb_dbm, wb_dbm, oobe, inband) or None."""
    out = B.mon(sid, "sct query 6c", read_secs=8) or ""
    m = re.search(r"fld 6c -> (\d+)B \[([0-9a-f ]+)\]", out)
    if not m:
        _RAW.append("NO MATCH: " + " ".join(out.split())[:90])
        return None
    _RAW.append("%sB [%s]" % (m.group(1), m.group(2)))
    b = [int(x, 16) for x in m.group(2).split()]
    if len(b) < 5:
        return None                      # short reply — not enough for RSSI + OOBE
    # byte0 echoes the field id on some replies; tolerate both shapes
    off = 1 if b[0] == 0x6c else 0
    if len(b) < off + 4:
        return None
    nb, wb = b[off], b[off + 1]
    oobe = (b[off + 2] << 8) | b[off + 3]
    inband = ((b[off + 4] << 8) | b[off + 5]) if len(b) >= off + 6 else None
    return (nb - 137, wb - 137, oobe, inband)


def _mon(ctx, sid, cmd, read_secs, idle_gap=None, tries=3, need=None):
    """B.mon with a retry on a FAILED HANDSHAKE, not on a bad answer.

    A console ping/pong handshake can fail ("!! SYNC FAILED (no pong) — bridge down or monitor hung") right after a
    successful `rf full`; idle_gap does not help because the failure is in the client's handshake, before any read.
    Every command this wraps is idempotent (rf full, rf freq, audio rx, a field write), so retrying cannot change what
    the radio ends up holding, and a flaky console handshake should not void a run the radio was able to answer.
    `need` is an optional substring the reply must contain to count as a real answer."""
    r = ""
    for t in range(1, tries + 1):
        kw = {"read_secs": read_secs}
        if idle_gap is not None:
            kw["idle_gap"] = idle_gap
        r = B.mon(sid, cmd, **kw) or ""
        bad = ("SYNC FAILED" in r) or (not r.strip()) or (need is not None and need not in r)
        if not bad:
            return r
        if t < tries:
            ctx.log("    (attempt %d/%d on %r: %s — retrying)"
                    % (t, tries, cmd, " ".join(r.split())[:40] or "no reply"))
            time.sleep(2.0)
    return r


def _sample(ctx, sid, n, label):
    rows = []
    for i in range(n):
        r = _q6c(sid)
        if r:
            rows.append(r)
            # Sanity-check the RSSI the way OOBE is sanity-checked. §1.2.70 fixes the scaling ("the real RSSI is this
            # value minus 137"), so a decoded value outside about -137..-20 dBm is not a weak reading, it is NOT A
            # READING (NB up to +41 dBm and WB up to +93 dBm would be a watt into a receiver front end). One reply, one
            # standard.
            bad = "" if (-137 <= r[0] <= -20 and -137 <= r[1] <= -20) else "   ⛔ RSSI OUT OF RANGE"
            ctx.log("    %-8s NB=%4d dBm  WB=%4d dBm  OOBE=%5d (0x%04x)  inband=%s%s"
                    % (label, r[0], r[1], r[2], r[2],
                       ("%d" % r[3]) if r[3] is not None else "-", bad))
        else:
            ctx.log("    %-8s (no/short reply)" % label)
        time.sleep(0.4)
    return rows


def run(ctx, args):
    rx = B.RX_ID if args.get("who_rx", "rx") == "rx" else B.TX_ID
    tx = B.TX_ID if rx == B.RX_ID else B.RX_ID
    secs = min(22, int(args.get("secs", "14")))
    n = int(args.get("n", "6"))

    _RAW.clear()
    # SQ must be ON to measure it: with SQ detection disabled (the bit cleared in DMR_CALL_OPTION) OOBE reads 0x7fff
    # and inband 0 in EVERY sample, quiet and loud: sentinels, not readings. The SCT does not appear to run its OOBE /
    # carrier estimator while SQ detection is disabled, so calibrating SQ requires enabling SQ first.
    # Done at RUNTIME through the diag poke surface, not by editing the entry table: this is an experiment, and it
    # must not become a shipped value by accident. Data[0] 0x01 -> 0x41 sets bit 6 ("SQ detection is done by
    # CT3258"); the other four bytes are the shipped ones, unchanged.
    # armed=1, the corrected digital arm: dmr2rx ends with dmr_drv_rx_leave(), which runs the leave table and clears
    # g_mode_armed, and there is no `dmr2 enter` to re-arm without a listen, so sampling after it compares "properly
    # entered ANALOG" with "nothing entered". This arm re-arms properly by RESETTING the MCU: on boot the monitor
    # arms the saved mode, which runs the real DMR entry into the SCT, which is also exactly the state a boot-armed
    # walkie runs in. An MCU reset does NOT reset the SCT or the AT1846S, so the entry is what puts the SCT into the
    # digital personality here.
    if args.get("armed", "0") == "1":
        ctx.log("── DIGITAL-ARMED arm: reset the RX so boot re-arms DMR, then sample ──")
        B.mon(rx, "reset", read_secs=4)
        # Poll, do not sleep a guessed interval: USB re-enumeration after a reset takes ~40 s on these units, and
        # waiting on the SIGNAL rather than on a delay is the difference between a result and a traceback.
        st = ""
        for _ in range(24):                    # up to ~120 s
            time.sleep(5.0)
            try:
                st = B.mon(rx, "dmr2 stat", read_secs=12) or ""
                # Require real stat output, not merely a non-empty string: "!! SYNC FAILED (no pong) — bridge down
                # or monitor hung" is non-empty, so accepting it would end the loop after one poll and score the arm
                # NOT-armed on a radio that had not finished re-enumerating. Same class as reading a failed device
                # read as a value.
                if "armed=" in st:
                    break
                if st:
                    ctx.log("    still coming back: %s" % " ".join(st.split())[:60])
                    st = ""
            except Exception as e:             # not enumerated yet — keep waiting
                st = ""
                ctx.log("    waiting for the RX to come back (%s)" % str(e)[:48])
        arm = "armed" if "armed=1" in st.replace(" ", "") else "NOT-armed"
        ctx.log("    after reset: %s  (%s)" % (arm, " ".join(st.split())[:70]))
        if arm != "armed":
            ctx.log("    ⚠ the radio did NOT come back armed — this arm cannot answer the question;")
            ctx.log("      it would repeat the very confound it exists to remove.")
            ctx.record(rx_required=False, kind="sqcal-armed-void", relayed=1, sub_frames=0,
                       rx_answered=True)
            return 1

    # The SQ poke must come AFTER the reset, not before it: the armed=1 reset re-runs the boot arm, whose
    # dmr_rx_enter table sets 0x79, silently undoing a poke made first, and the arm would be sampled with SQ in the
    # entry's state while labelled "armed with SQ on".
    if args.get("sq", "1") == "1":
        r = B.mon(rx, "diag raw 05 79 41 40 42 44 08", read_secs=8) or ""
        ctx.log("  SQ detection ON for the measurement: %s" % " ".join(r.split())[:70])
        time.sleep(1.0)
    else:
        # The shipped dmr_rx_enter sends 0x79 = 0x41, i.e. bit 6 SET, so sq=0 does not mean "SQ off": it means
        # "whatever the entry left", which is ON. Mislabelling the arm is exactly the confound the block above
        # exists to prevent.
        ctx.log("  SQ NOT poked — this arm runs with whatever dmr_rx_enter left (0x79=0x41, bit 6 SET)."
                " It is NOT an SQ-off arm.")

    # Stock's calibration setup. Stock's squelch calibration does NOT sample cold: it runs a setup step first, then
    # waits 2000 ms, and only then queries 0x6c 100 times. A probe that queries COLD (SQ on or off) reads the 0x7fff
    # sentinel every time, so "the SCT does not measure OOBE" and "it was never asked the way stock asks" are
    # indistinguishable, and they are opposite conclusions. The setup step:
    #     the 12-byte per-unit SQ_LEVEL cal block, with the LAST 8 bytes (all four OOBE thresholds) set to 0xFFFF
    #     CARRIER_READY = 0
    #     SQ_LEVEL sent (gain/interval kept, thresholds open)
    #     CARRIER_READY restored (per-unit; this firmware uses 0x00, which is what its own RX entry sends)
    # Note: `sct send`, NOT `diag raw`: diag raw's buffer is uint8_t[12] and a SQ_LEVEL record is 13
    # bytes (0x6c + 12), so diag raw would SILENTLY TRUNCATE the last threshold byte. sct send uses f[16].
    # NOTATION: `sct send` parses HEX (parse_num), so every byte below is hex (R-M5).
    if args.get("setup", "1") == "1":
        ctx.log("── stock's calibration SETUP (its factory-calibration entry) + its 2 s settle ──")
        for c in ("sct send 05 19 00",
                  "sct send 05 6c 00 00 00 3c ff ff ff ff ff ff ff ff",
                  "sct send 05 19 00"):
            r = B.mon(rx, c, read_secs=8) or ""
            ctx.log("    %-52s -> %s" % (c, " ".join(r.split())[:44]))
        time.sleep(2.0)                     # stock's 2000 ms settle
    else:
        ctx.log("  setup=0: sampling COLD, as every previous probe did (expect 0x7fff)")


    # The discriminator (analog=1): does the SCT compute OOBE in ANY mode? With stock's setup, SQ enabled and stock's
    # 2 s settle, OOBE can still read 0x7fff on every sample. Two causes remain with opposite consequences:
    #   (a) the OOBE estimator is an ANALOG/FM feature and simply does not run in a digital mode:
    #       then SQ-for-DMR is gated on something else and this whole calibration is the wrong path;
    #   (b) the SCT never computes it on these units/firmware: then the SQ calibration is dead and the mute needs a
    #       declared deviation.
    # `audio rx` boots the SCT in mode 0 (analog), the personality stock's factory calibration would
    # plausibly run under. Sampling 0x6c there separates (a) from (b) in one run.
    # Note: this RE-BOOTS the SCT into the analog personality; it is a diagnostic arm, not a mode that ships.
    if args.get("analog", "0") == "1":
        ctx.log("── ANALOG discriminator: booting the SCT analog (audio rx), then sampling 0x6c ──")
        for c, rs in (("rf full", 25), ("rf freq 440000", 12), ("audio rx", 30)):
            r = _mon(ctx, rx, c, rs, idle_gap=6.0) or ""
            ctx.log("    %-16s -> %s" % (c, " ".join(r.split())[:60]))
        time.sleep(2.0)
        an = _sample(ctx, rx, n, "analog")
        vals = sorted(set(r[2] for r in an)) if an else []
        ctx.log("  ANALOG OOBE distinct: %s" % (" ".join("0x%04x" % v for v in vals) or "(no reads)"))
        if len(vals) > 1:
            ctx.log("  ✅ OOBE VARIES IN ANALOG => the estimator is real but does not run in our")
            ctx.log("     digital mode. SQ-for-DMR is gated on something else; recalibrating OOBE")
            ctx.log("     for DMR is the WRONG path.")
        elif vals == [0x7fff]:
            ctx.log("  ⛔ 0x7fff IN ANALOG TOO => the SCT never produces an OOBE measurement on these")
            ctx.log("     units. The squelch level cannot be completed as specified; the mute needs a declared")
            ctx.log("     deviation instead.")
        # modeset=1, the bisection step, inside this same arm. The SCT-side analog/digital diff is structural: the
        # analog arm above leaves the SCT in its POWER-ON DEFAULT state and sends no config fields, while
        # dmr_rx_enter sends 27 records. So the question is which record stops the estimator. The prime suspects are
        # the MODE SETTERS at the tail of that table: 0x18 WORK_MODE = 01 and 0x1a PROCESS_MODE = 0x82.
        # Applying ONLY those two, to a radio that has JUST been shown to read real OOBE, with no
        # reboot in between, is the strongest available single-variable test: everything else about
        # the SCT state is literally unchanged from the baseline sample taken seconds earlier.
        #   OOBE -> 0x7fff  => the mode switch stops it. In DMR processing the SCT does 4FSK symbol
        #                      decoding, not FM discrimination, so there is no FM-demodulated signal
        #                      to measure: BY DESIGN, and true of stock too. That CLOSES the
        #                      dead-measurement line rather than fixing it.
        #   OOBE still varies => the estimator survives the mode switch; the culprit is one of the
        #                      other 25 records and the bisection continues.
        # Note: it leaves the SCT in a deliberately mixed state (analog boot + two digital mode fields). That
        # is fine for a diagnostic arm and the next run's armed=1 reset re-enters cleanly, but it is
        # NOT a state to draw any other conclusion from.
        probe = args.get("probe") or ("mode" if args.get("modeset") == "1" else None)
        if probe and len(vals) > 1:
            if probe not in PROBE_SETS:
                ctx.log("  ⛔ unknown probe %r — known: %s" % (probe, " ".join(sorted(PROBE_SETS))))
                return 1
            pace, recs = PROBE_SETS[probe]
            ctx.log("")
            ctx.log("── PROBE %r: applying ONLY these %d record(s) from dmr_rx_enter ──"
                    % (probe, len(recs)))
            for typ, payload in recs:
                # Explicit 0x on every token: diag raw parses with parse_num (hex by default), but a bare literal is
                # ambiguous to a reader AND to check_arg_notation, which fails the build on it. State the base at
                # every site (R-M5).
                cmd = "diag raw 0x%s %s" % (typ, " ".join("0x" + b for b in payload.split()))
                want = len(payload.split())
                # Note: `diag raw` ends in sct_wait_drain("diag",120,16,0), up to ~2 s of draining, so a
                # short read window returns EMPTY while the monitor is still busy, which the count
                # check below then reads as a truncated write. Wait for quiet, and allow ONE retry:
                # these are plain field writes and re-sending the same bytes is idempotent.
                r = _mon(ctx, rx, cmd, 20, idle_gap=3.0, need="sent")
                flat = " ".join(r.split())[:80]
                ctx.log("    %-46s -> %s" % (cmd, flat))
                # diag raw's buf[12] drops silently; a 0x70 record is exactly 12, so confirm the
                # monitor echoed the count we intended rather than a truncated one.
                m = re.search(r"sent (\d+) bytes", r)
                if not m or int(m.group(1)) != want:
                    ctx.log("    ⛔ sent %s bytes, wanted %d — TRUNCATED or not sent; aborting rather"
                            " than sampling a half-applied record."
                            % (m.group(1) if m else "?", want))
                    B.mon(rx, "audio rx 0", read_secs=8)
                    ctx.record(rx_required=False, kind="sqcal-probe-void", relayed=1,
                               sub_frames=0, rx_answered=True)
                    return 1
                if pace:
                    time.sleep(pace / 1000.0)
                if "NAK" in r.upper() or "FAIL" in r.upper():
                    ctx.log("    ⛔ the SCT rejected it — a sample now would answer a question we did"
                            " not ask.")
                    B.mon(rx, "audio rx 0", read_secs=8)
                    ctx.record(rx_required=False, kind="sqcal-modeset-void", relayed=1,
                               sub_frames=0, rx_answered=True)
                    return 1
            time.sleep(2.0)
            md = _sample(ctx, rx, n, "analog+" + probe)
            mvals = sorted(set(r[2] for r in md)) if md else []
            ctx.log("  AFTER MODESET OOBE distinct: %s"
                    % (" ".join("0x%04x" % v for v in mvals) or "(no reads)"))
            ctx.log("  (baseline moments earlier, same boot: %s)"
                    % " ".join("0x%04x" % v for v in vals))
            if mvals == [0x7fff]:
                ctx.log("  ⇒ THIS SET STOPS THE ESTIMATOR. The %r records are the cause (or contain"
                        " it) — bisect WITHIN them next." % probe)
            elif len(mvals) > 1:
                ctx.log("  ⇒ THE ESTIMATOR SURVIVES %r. Those records are eliminated; continue the"
                        " bisection over the rest of dmr_rx_enter." % probe)
            elif len(mvals) == 1 and len(md) > 1:
                # The third outcome: a readout FROZEN at a plausible value (e.g. 0x007d on all six samples and
                # inband 54207 on all six, after a baseline that varied every time). That is not the 0x7fff sentinel
                # and not a live reading: the estimator stopped updating. `mvals` counts DISTINCT values, so six
                # agreeing samples must be named as frozen, not as "1 reading ... not enough samples".
                ctx.log("  ⇒ FROZEN: %d samples, ONE distinct value (0x%04x); inband likewise."
                        % (len(md), mvals[0]))
                ctx.log("    The baseline varied every sample moments earlier on the same boot, so")
                ctx.log("    the %r set STOPS THE ESTIMATOR UPDATING. Note this is NOT the 0x7fff"
                        % probe)
                ctx.log("    sentinel the full digital entry produces — bisect WITHIN %r." % probe)
            else:
                ctx.log("  ⚠ inconclusive: %d sample(s), %d distinct — too few readings to call it."
                        % (len(md), len(mvals)))
        B.mon(rx, "audio rx 0", read_secs=8)
        ctx.record(rx_required=False, kind="sqcal-analog", relayed=1, sub_frames=0, rx_answered=True)
        return 0

    # The bandwidth probe, bw25=1.
    # OOBE is defined (§1.2.70) as the energy of the FM-demodulated signal ABOVE 3 kHz. The digital
    # entry sets AT1846S reg 0x30 = 0x4026, i.e. 30H[13] filter_band_sel = 30H[12] band_mode = 0 =
    # 12.5 kHz, which attenuates exactly that band. The analog entry uses 0x7026 = 25 kHz, and the
    # analog personality is the ONE configuration that reads real OOBE. So "digital reads the 0x7fff
    # sentinel" may be a BANDWIDTH CONSEQUENCE (equally true of stock) rather than a fault.
    # This arm changes ONE variable, reg 0x30, inside the digital personality and re-reads.
    #   OOBE becomes a real number  => sentinel is bandwidth, not fault; the "dead measurement block"
    #                                  line of investigation is VOID.
    #   OOBE stays 0x7fff           => genuinely dead, with bandwidth now eliminated.
    # Warning: 25 kHz BREAKS DMR DEMODULATION. This is a DIAGNOSTIC, never a candidate setting: the original
    # value is restored in a finally: so an exception or a failed sample cannot leave the radio wide.
    # The write is READ BACK before it is believed (R-C1).
    reg30_saved = None
    if args.get("bw25") == "1":
        r = B.mon(rx, "rf r 0x30", read_secs=8) or ""
        m = re.search(r"30\s*=\s*([0-9a-fA-F]{4})", r) or re.search(r"([0-9a-fA-F]{4})", r)
        reg30_saved = m.group(1) if m else None
        ctx.log("  bw25: reg 0x30 before = %s (expect 4026 = 12.5 kHz)" % (reg30_saved or "UNREADABLE"))
        if not reg30_saved:
            ctx.log("  ⛔ cannot read reg 0x30 — refusing to poke a register I cannot restore.")
            return 1
        B.mon(rx, "rf w 0x30 0x7026", read_secs=8)          # hex: `rf w` parses with parse_num
        r = B.mon(rx, "rf r 0x30", read_secs=8) or ""
        m = re.search(r"30\s*=\s*([0-9a-fA-F]{4})", r) or re.search(r"([0-9a-fA-F]{4})", r)
        now = m.group(1) if m else "?"
        ctx.log("  bw25: reg 0x30 after  = %s (want 7026 = 25 kHz)" % now)
        if (now or "").lower() != "7026":
            ctx.log("  ⛔ the write did NOT take — a sample now would answer a question we did not ask.")
            B.mon(rx, "rf w 0x30 0x%s" % reg30_saved, read_secs=8)
            return 1

    try:
        ctx.log("── QUIET: no signal on the air ──")
        quiet = _sample(ctx, rx, n, "quiet")
        if not quiet:
            ctx.log("✗ the RX answered no SQ_LEVEL query at all — `sct query 6c` is the primitive this")
            ctx.log("  recipe rests on; fix that before reading anything into a threshold.")
            return 1

        ctx.log("── SIGNAL: keying the TX for %d s (fire-and-forget), sampling the RX ──" % secs)
        B.mon(tx, "dmr2 tx d%d" % secs, read_secs=3, idle_gap=1.0)   # do not wait for it to finish
        time.sleep(2.0)                                             # let the carrier settle
        loud = _sample(ctx, rx, n, "signal")
        time.sleep(max(0, secs - (n * 0.4) - 2) + 3)                # let the TX finish before teardown
    finally:
        if reg30_saved:
            B.mon(rx, "rf w 0x30 0x%s" % reg30_saved, read_secs=8)
            r = B.mon(rx, "rf r 0x30", read_secs=8) or ""
            m = re.search(r"30\s*=\s*([0-9a-fA-F]{4})", r) or re.search(r"([0-9a-fA-F]{4})", r)
            back = m.group(1) if m else "?"
            ctx.log("  bw25: reg 0x30 restored = %s (was %s)%s"
                    % (back, reg30_saved,
                       "" if (back or "").lower() == reg30_saved.lower() else "   ⛔ RESTORE FAILED"))

    ctx.log("")
    ctx.log("  RAW replies (validate the READ before believing any decode):")
    for r in _RAW:
        ctx.log("    " + r)
    ctx.log("")
    if not loud:
        ctx.log("✗ no readings while the TX was up — cannot propose a threshold.")
        return 1

    # The decision rule: if the samples do not vary, STOP: no threshold is derivable and that is itself the finding.
    # Stock sorts 100 samples and takes one by rank, so feeding it identical sentinels would produce a confident,
    # meaningless threshold.
    allo = [r[2] for r in quiet] + [r[2] for r in loud]
    distinct = sorted(set(allo))
    ctx.log("  OOBE distinct values across ALL %d samples: %s"
            % (len(allo), " ".join("0x%04x" % v for v in distinct[:12])))
    if len(distinct) == 1:
        ctx.log("  ⛔ THE SAMPLES DO NOT VARY (every read = 0x%04x)." % distinct[0])
        if distinct[0] == 0x7fff:
            ctx.log("     0x7fff is STOCK'S OWN out-of-range sentinel — its search loop bounds are")
            ctx.log("     `while (uVar1 < 0x7fff)` and `if (0x7ffe < uVar1) return -1`. So the SCT is")
            ctx.log("     reporting NO OOBE MEASUREMENT, not a huge one.")
        ctx.log("     ⇒ NO THRESHOLD IS DERIVABLE. That is the finding, not a failure of the")
        ctx.log("       recipe. Do NOT sort these and pick a rank — stock's algorithm would return a")
        ctx.log("       confident, meaningless number.")
        ctx.record(rx_required=False, kind="sqcal-no-variation", relayed=1, sub_frames=0,
                   rx_answered=True)
        return 0

    qo = sorted(r[2] for r in quiet); lo_ = sorted(r[2] for r in loud)
    q_med, l_med = qo[len(qo) // 2], lo_[len(lo_) // 2]
    ctx.log("  OOBE quiet : min=%d med=%d max=%d" % (qo[0], q_med, qo[-1]))
    ctx.log("  OOBE signal: min=%d med=%d max=%d" % (lo_[0], l_med, lo_[-1]))
    ctx.log("  shipped now: OOBE_HI=0x0f3c (%d)  OOBE_LO=0x0a8c (%d)   [stock's, for STOCK's RF path]"
            % (0x0f3c, 0x0a8c))
    ctx.log("")
    if l_med >= q_med:
        ctx.log("⚠ OOBE did NOT fall when the signal arrived (signal med %d >= quiet med %d)." % (l_med, q_med))
        ctx.log("  Out-of-band energy is supposed to DROP on a real signal. Either the TX was not up")
        ctx.log("  during the sampling window, or OOBE is not discriminating on this bench — and in")
        ctx.log("  that case NO threshold works and SQ detection cannot be made to open. That is a")
        ctx.log("  finding, not a failure: it would justify keeping SQ off and gating the call some")
        ctx.log("  other way. Re-run with a longer secs= before concluding.")
        return 1
    mid = (q_med + l_med) // 2
    ctx.log("✅ OOBE discriminates: quiet %d -> signal %d (separation %d)." % (q_med, l_med, q_med - l_med))
    ctx.log("   A threshold pair between them, with the spec's hysteresis (HI > LO):")
    ctx.log("     OOBE_HI ~ 0x%04x (%d)   OOBE_LO ~ 0x%04x (%d)"
            % (min(0xffff, mid + (q_med - l_med) // 4), mid + (q_med - l_med) // 4,
               max(0, mid - (q_med - l_med) // 4), mid - (q_med - l_med) // 4))
    ctx.log("   ⚠ PROPOSED, NOT WRITTEN. n=%d per condition on ONE run; take a second run before" % n)
    ctx.log("   shipping a squelch threshold, and set the DIGITAL pair (HI_D/LO_D) for DMR.")
    return 0

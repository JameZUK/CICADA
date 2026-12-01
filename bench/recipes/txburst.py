"""txburst — MANY SHORT KEYS, each scored on its own: is the link INTERMITTENT, and does it fail SILENTLY?

Why: TX can be intermittent, and a multi-key test with short key-ups shows whether it is, and whether the fault
counter moves when it fails.

THE MEASUREMENT THAT MOTIVATES IT. Three back-to-back `dmr2rx plain` runs on one build, same pair, same 440.000,
minutes apart:

    run 1   TX relayed=169   RX delivered=0     <- nothing at all
    run 2   TX relayed=169   RX delivered=277
    run 3   TX relayed=169   RX delivered=276

1 in 3 overs delivered NOTHING, and `relayed` was identical in all three. The TX-side relay count cannot tell a good
over from a dead one, so a "TX is healthy, relayed=N" reading is consistent with an over nobody could hear. That is
why this recipe scores DELIVERY per key, not relay.

Note: the failure is silent. The fault rings raised NOTHING across those three runs; the dead over produced no E-code
at all. So "watch the error counter" is necessary but NOT sufficient: this recipe reads the fault ring per key AND
scores delivery per key, because "errors increase" and "silent miss" are different failure modes and the run has to
be able to tell them apart.

WHAT IT DOES. Preps ONCE (`clean_call(prep=True)` on key 1, `prep=False` after: a per-call SCT reload hangs the chip),
then keys N short overs, scoring each:

    per key:  relayed · rx-delivered · rx-decoded · slot-found · NEW faults on each radio (with codes)

PASS (exit 0) = every scored key delivered. The bar is every time and without fail, so k/N with k<N is a FAIL and the
run says so: a 90% link is a failing link here, not a good one.

Keys the PA. N x secs of PA-hot total (default 12 x 3 s = 36 s), into the standing dummy load.
tinysa=1 adds an INDEPENDENT PATH (R-P1): without it, every number in this run comes from the radios' own firmware,
one path, and the weakest one. The TinySA is the bench's FREQUENCY AUTHORITY and it can DISAGREE with the firmware,
which is the whole point: it splits a dead over into

    RF absent  + delivered 0  ->  TX FAULT: the radio never radiated
    RF present + delivered 0  ->  RX FAULT: it radiated and the receiver was deaf
    RF absent  + delivered >0 ->  the instruments CONTRADICT: the TinySA arm is VOID, not the radio

That third row is the reason the check is worth having: a path that cannot contradict the first one is not a second
path. Host-side max-hold across the whole call window (`sweepmax`, ONE copy, tinysa.py), so the key is caught wherever
in the window it lands.

Args: keys=12  secs=3  rxpad=10  plain=1  gap=2  tinysa=0|1  span=60000  rbw=1
      (plain=0 runs the encrypted arm)
"""
import os, re, sys, threading, time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import _common as C

RX_REQUIRED = True

FAULT_LINE = re.compile(r"\b(E-\d{4})\b")


def _faults(B, sid):
    """-> (count, [codes]) from the radio's ring. (None, []) if it did not answer — absence is not zero."""
    out = B.mon(sid, "fault", read_secs=10) or ""
    m = re.search(r"faults this session:\s*(\d+)", out)
    if not m:
        return None, []
    return int(m.group(1)), FAULT_LINE.findall(out)


def run(ctx, args):
    import benchctl as B

    keys  = max(1, min(40, int(args.get("keys", "12"))))
    secs  = max(1, min(10, int(args.get("secs", "3"))))
    rxpad = int(args.get("rxpad", "10"))
    gap   = int(args.get("gap", "2"))
    plain = args.get("plain", "1") not in ("0", "no", "off")
    use_sa = args.get("tinysa") in ("1", "yes", "on")
    # Note: span/rbw. A 300 kHz span at 30 kHz RBW resolves a DMR burst as ~one bin: the OBW integral has nothing to
    # integrate and the centroid lands wherever the noise leans (centre offsets of +-100 kHz on a carrier txcarrier.py
    # measures to ~1 kHz). 60000/1 is what txcarrier.py uses, and it is wide enough for presence too: a DMR carrier is
    # ~12.5 kHz wide and the worst offset measured on this bench is 3.8 kHz, both inside +-30 kHz.
    span   = int(args.get("span", "60000"))
    rbw    = int(args.get("rbw", "1"))
    khz    = int(args.get("khz", "440000"))

    sa = None
    if use_sa:
        try:
            sys.path.insert(0, B.HOME)      # the bench directory: tinysa.py is deployed there
            from tinysa import TinySA, sweepmax, centre_estimates, obw_from  # ONE copy — tools/tinysa.py
            import benchlib as BL
            tp = BL.tinysa_port()
            if not tp:
                ctx.log("  ⚠ TinySA NOT FOUND — continuing WITHOUT the independent path. Every number "
                        "below then comes from the radios' own firmware; say so in any conclusion.")
            else:
                sa = (TinySA(tp), sweepmax, centre_estimates)
                ctx.log("  TinySA on %s — independent RF-presence check ARMED at %d kHz (span %d Hz)."
                        % (tp, khz, span))
        except Exception as e:
            ctx.log("  ⚠ TinySA unavailable (%s) — continuing WITHOUT the independent path." % e)

    ctx.log("txburst: %d keys x %d s (%s), gap %d s — scoring DELIVERY per key, not relay."
            % (keys, secs, "PLAIN" if plain else "ENCRYPTED", gap))
    ctx.log("  ⚠ KEYS THE PA: ~%d s PA-hot total, into the standing dummy load." % (keys * secs))
    ctx.log("  the bar is EVERY key delivers. k/N with k<N is a FAIL.")

    base = {}
    for role, sid in (("tx", B.TX_ID), ("rx", B.RX_ID)):
        n, codes = _faults(B, sid)
        base[role] = n
        ctx.log("  baseline faults %s (%s): %s%s" % (role, sid, n,
                (" last codes " + ",".join(codes[:3])) if codes else ""))

    rows, delivered_ok, void = [], 0, 0
    tx_fault = rx_fault = contradiction = 0
    for i in range(keys):
        # ── the independent path: max-hold across the WHOLE call window, so the key is caught
        #    wherever in the window it lands (clean_call arms the RX first, then keys). ──────────
        sabox = {}
        sath = None
        if sa:
            dev, sweepmax, centre_estimates = sa
            win = secs + rxpad + 6
            def _sweep():
                try:
                    # Note: sweepmax returns (vals, sweeps), a TUPLE; passing it straight into centre_estimates throws
                    # on every key and reports RF UNKNOWN throughout.
                    vals, nsweeps = sweepmax(dev, khz * 1000, span, rbw, win)
                    sabox["sweeps"] = nsweeps
                    if not vals or not nsweeps:
                        sabox["err"] = "no sweep data (%s sweeps)" % nsweeps
                        return
                    sabox["vals"] = vals
                    sabox["est"] = centre_estimates(vals, khz * 1000, span)
                    sabox["obw"] = obw_from(vals, khz * 1000, span)
                except Exception as e:
                    sabox["err"] = str(e)
            sath = threading.Thread(target=_sweep, daemon=True)
            sath.start()

        rec = C.clean_call(ctx, secs=secs, rxpad=rxpad, plain=plain,
                           prep=(i == 0))

        rf = None
        if sath:
            sath.join(timeout=secs + rxpad + 30)
            if "err" in sabox:
                ctx.log("      ⚠ TinySA read failed this key (%s) — RF presence UNKNOWN, not absent."
                        % sabox["err"])
            elif "est" in sabox:
                # Threshold from the measured population, not a guess: the distribution is strongly BIMODAL, 7.6 and
                # 10.5 dB against 68-70 dB. A real 440.000 carrier into the standing dummy load reads ~69 dB
                # peak-to-floor; the misses read single digits. 30 dB sits in the empty middle of that gap, so neither
                # tail is near it (a >=10.0 dB threshold would call a 10.5 dB reading "RF PRESENT" on a 0.5 dB margin).
                cen, mid26, snr = sabox["est"]
                rf = (snr is not None and snr >= 30.0)
                # Note: "RF PRESENT" is NOT "a valid DMR signal was sent". An UNMODULATED carrier reads ~72 dB
                # peak-to-floor exactly like a good burst, and a receiver is CORRECTLY deaf to it; so is one 4 kHz
                # off frequency (a -3849 Hz TX offset has been measured on this bench; see txcarrier.py).
                # So record what distinguishes them, from the SAME trace:
                #   OBW  — a DMR 4FSK burst occupies several kHz; a bare carrier is a spike.
                #   offs — centre offset from 440.000; DMR's own symbol deviation is +-1944 Hz, so a
                #          few kHz of error puts the eye past its decision thresholds.
                # Compare these on DEAD vs DELIVERED overs: if they differ, the fault is TX-side after
                # all and "the receiver was deaf" is withdrawn.
                ob = sabox.get("obw") or {}
                # Note: the key is `obw99_hz` (what obw_from() returns). dict.get() fails SILENT by design, so a wrong
                # key would print OBW=? on every line while looking like a working measurement.
                obw = ob.get("obw99_hz") if isinstance(ob, dict) else None
                # The offset is only admissible when the two estimators agree (txcarrier.py's 1500 Hz rule, and
                # tinysa.py's own docstring: the -26 dB midpoint collapses to a confident +0 when the carrier does
                # not clear the floor by 26 dB). A number the instrument cannot corroborate is VOID here, not
                # reported: a wrong offset that looks right is worse than no offset.
                offs = None
                if cen:
                    c_off = cen - khz * 1000
                    if mid26 is None:
                        offs = c_off                      # estimator out of domain: centroid alone
                    elif abs(cen - mid26) <= 1500:
                        offs = c_off                      # both agree -> admissible
                    else:
                        sabox["offs_void"] = abs(cen - mid26)
                sabox["obw_hz"] = obw; sabox["offs"] = offs
                ctx.log("      TinySA: peak-to-floor %.1f dB over %d sweep(s) -> RF %s   "
                        "OBW=%s Hz  centre-offset=%s Hz"
                        % (snr if snr is not None else -1.0, sabox.get("sweeps", 0),
                           "PRESENT" if rf else "ABSENT",
                           ("%.0f" % obw) if obw else "?",
                           ("%+.0f" % offs) if offs is not None
                           else ("VOID(estimators disagree %.0f Hz)" % sabox["offs_void"]
                                 if "offs_void" in sabox else "?")))
        sub     = rec.get("sub_frames")
        relayed = rec.get("relayed")
        newf = {}
        for role, sid in (("tx", B.TX_ID), ("rx", B.RX_ID)):
            n, codes = _faults(B, sid)
            newf[role] = (None if (n is None or base[role] is None) else n - base[role], codes)
            if n is not None:
                base[role] = n
        if relayed in (None, 0):
            void += 1
            tag = "VOID (TX never relayed — says nothing about the RX)"
        elif sub:
            delivered_ok += 1
            tag = "ok"
            if rf is False:
                contradiction += 1
                tag = "ok ⛔ BUT the TinySA saw NO RF — the instruments CONTRADICT; VOID the SA arm"
        else:
            if rf is True:
                rx_fault += 1
                tag = "⛔ DEAD OVER — RF WAS ON AIR, the RECEIVER was deaf"
            elif rf is False:
                tx_fault += 1
                tag = "⛔ DEAD OVER — NO RF ON AIR: the TX never radiated"
            else:
                tag = "⛔ DEAD OVER (TX relayed, RX got NOTHING; RF presence unknown)"
        dtx, drx = newf["tx"][0], newf["rx"][0]
        ctx.log("  key %2d/%d: relayed=%-5s delivered=%-5s decoded=%-5s  faults tx+%s rx+%s  %s"
                % (i + 1, keys, relayed, sub, rec.get("measured", "").split("decoded=")[-1].split()[0]
                   if "decoded=" in (rec.get("measured") or "") else "?", dtx, drx, tag))
        for role in ("tx", "rx"):
            d, codes = newf[role]
            if d:
                ctx.log("      ⚠ %s raised %d new fault(s): %s" % (role.upper(), d, ",".join(codes[:4])))
        rows.append((i + 1, relayed, sub, dtx, drx, tag,
                     sabox.get("obw_hz"), sabox.get("offs")))
        if gap and i + 1 < keys:
            time.sleep(gap)

    scored = keys - void
    ctx.log("-- DONE --")
    ctx.log("  keys=%d  scored=%d  VOID(no TX)=%d  delivered=%d  DEAD OVERS=%d"
            % (keys, scored, void, delivered_ok, scored - delivered_ok))
    if sa:
        # The corroboration: is the CARRIER THE SAME SHAPE on the overs that died as on the ones that landed? If not,
        # "RX-side" is withdrawn.
        # Note: the two figures have DIFFERENT n. An offset can be VOID (estimators disagreed) on a key whose OBW is
        # fine, so one bucket count cannot label both.
        def _stat(sel):
            o = [r[6] for r in rows if sel(r) and r[6]]
            f = [r[7] for r in rows if sel(r) and r[7] is not None]
            return (sum(o)/len(o) if o else None, len(o),
                    sum(f)/len(f) if f else None, len(f))
        ok_o, ok_on, ok_f, ok_fn = _stat(lambda r: r[2])
        dd_o, dd_on, dd_f, dd_fn = _stat(lambda r: not r[2])
        ctx.log("  carrier SHAPE, delivered vs dead (the TX-vs-RX discriminator):")
        ctx.log("    delivered: OBW=%s Hz (n=%d)  centre-offset=%s Hz (n=%d)"
                % (("%.0f" % ok_o) if ok_o else "?", ok_on,
                   ("%+.0f" % ok_f) if ok_f is not None else "?", ok_fn))
        ctx.log("    DEAD     : OBW=%s Hz (n=%d)  centre-offset=%s Hz (n=%d)"
                % (("%.0f" % dd_o) if dd_o else "?", dd_on,
                   ("%+.0f" % dd_f) if dd_f is not None else "?", dd_fn))
        if ok_o and dd_o and ok_o > 0:
            if abs(dd_o - ok_o) / ok_o > 0.25 or (ok_f is not None and dd_f is not None and abs(dd_f - ok_f) > 1500):
                ctx.log("    ⛔ THE DEAD OVERS DO NOT LOOK LIKE THE GOOD ONES — the carrier differs in "
                        "shape or frequency, so this is NOT simply a deaf receiver. TX-side.")
            else:
                ctx.log("    ⇒ same shape, same frequency: the dead overs carried a NORMAL-LOOKING DMR "
                        "signal and the receiver still got nothing. That corroborates RX-side.")
                ctx.log("      ⚠ CORROBORATES, DOES NOT PROVE. OBW and centre frequency are necessary "
                        "conditions for a decodable burst, not sufficient ones — a correctly-shaped "
                        "carrier with wrong SYNC, wrong CC or a broken symbol eye reads identically "
                        "here. `benchctl run paircap` settles it: it hands the capture to dsd-fme, "
                        "which either recovers the call or does not.")
        ctx.log("  independent path (TinySA): dead overs with NO RF = %d (TX fault) · "
                "dead overs WITH RF = %d (RX fault) · contradictions = %d"
                % (tx_fault, rx_fault, contradiction))
        if contradiction:
            ctx.log("  ⛔ the TinySA arm CONTRADICTED the radios on %d key(s) — treat its verdict as VOID "
                    "for this run and fix the instrument before using it to blame either end."
                    % contradiction)
    if scored == 0:
        ctx.log("  ⛔ NO VERDICT: the TX never relayed on any key — this run says nothing about the RX.")
        return 1
    rate = 100.0 * delivered_ok / scored
    if delivered_ok == scored:
        ctx.log("  ✅ PASS: every scored key delivered (%d/%d)." % (delivered_ok, scored))
        return 0
    ctx.log("  ⛔ FAIL: %d/%d delivered (%.0f%%). INTERMITTENT — the bar is every key, without fail."
            % (delivered_ok, scored, rate))
    ctx.log("  ⚠ If the DEAD OVERS raised NO new faults, the failure is SILENT and the fault ring is")
    ctx.log("    the wrong instrument for it — say so rather than reporting a clean error count as health.")
    return 1

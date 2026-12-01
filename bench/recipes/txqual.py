"""txqual — is OUR TX's BITSTREAM as clean as a STOCK TX's, judged by the SAME receiver?

THE QUESTION: voice transmitted by this firmware sounds less clear at a receiver (stock or monitor) than voice
transmitted by a stock radio. Is that the bits or the audio?

Everything upstream of the audio is already excluded BY MEASUREMENT, which is why this test is the right one:
  · RF MODULATION — the 4FSK eye is indistinguishable from stock's: RATIO 4.024 (n=4) vs a fresh
    same-session stock key at 4.023, against a run-to-run spread of 0.116.
  · MIC LEVEL — the uncapped mic AGC is fixed and confirmed by ear.
  · MIC CAL — both radios read DIGI_MIC(0x68) cal == the 0x07d0 sent (measured, not assumed).
  · CODEC CLOCKS / PRB / SAMPLE RATE — g_codec_force_route defaults 0, so they are never written.
  · VOCODER MODE — 0x10 VOCODER_SEL=0x0c and 0x02 VOCODER_CMODE=0x18 match stock's captured TX.

So the degradation is either in the BITS we send or in the AUDIO we feed the vocoder, and those two
have completely different fixes. This separates them with ONE instrument:

    our bits arrive as cleanly as stock's  =>  the link is fine; the defect is the audio going INTO
                                               the vocoder (tonal character, not level).
    our bits arrive dirtier                =>  the defect is the payload path — frame cadence into
                                               the CHAN_D relay, not the microphone at all.

METHOD. One receiver (the RX monitor, console listen: the background service path is deaf in this configuration, so
the console path is the one that works). Three arms, ours FIRST and LAST so drift is detectable (R-P3): a control
that only runs first cannot expose run-order contamination.

    A1  OURS   our TX keys plain `dmr2 tx`, RX listening
    B   STOCK  a person keys the oracle on a PLAIN DMR channel, RX listening
    A2  OURS   again — the control LAST

Note: plain on both sides, deliberately. An encrypted oracle key is fine for an eye (4FSK levels are
payload-independent) but WRONG here: an encrypted stock call and a plain one do not present the same thing to the
receiver, so comparing them would compare two experiments.

Note: counters are read per arm (R-M1; see _delta for which are listen-scoped), and the duration-independent ratios
are reported alongside the raw counts because the oracle key is hand-timed and ours is not.

Note: an absent measurement is not a zero. If arm B delivers nothing, that is reported as UNKNOWN, not as
"stock is worse" — the oracle may simply not have keyed. Arm A1 is the positive control that proves
the receiver works, so "A1 delivered and B did not" means the ORACLE was silent, not that stock is bad.

Keys the PA into the standing dummy load on the TX radio for `secs`, twice (none with arm=stock). Exit 1 when a radio
is off channel, an arm is VOID, the control does not reproduce or arm B delivered nothing.

Args: secs=20  owin=70 (window for the oracle key)  base=440000  arm=all|stock (stock = arm B alone)
"""
import os, re, sys, threading, time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import _common as C

RX_REQUIRED = True

# Field names taken from wdgrx.py's parser, which check_recipe_parsers already validates against the
# firmware's real `dmr2 stat` output — one spelling, not a second guess at it.
def _nums(B, rx):
    st = B.mon(rx, "dmr2 stat", read_secs=30, idle_gap=6) or ""
    g = lambda k: (lambda m: int(m.group(1)) if m else None)(re.search(k + r"=(\d+)", st))
    e = lambda k: (lambda m: int(m.group(1)) if m else None)(re.search(re.escape(k) + r"=(\d+)", st))
    return {"dlv": g("rx-delivered"), "slot": g("slot-found"), "ev": g("rx-events"),
            "cdc": g("cd-calls"), "cdn": g("cd-notready"),
            "fec": e("01(fec)"), "dsync": e("04(dsync)"), "vsync": e("05(vsync)")}


def _delta(pre, post):
    """Per-arm counts.

    Note: `dmr2 rx` RESETS rx-delivered/slot-found/rx-events when it enters, although `dmr2 stat` announces
    "ABSOLUTE counters since boot". Subtracting pre from post therefore gives nonsense (an arm reading 398 -> 0
    reports MINUS 398 delivered frames, printed as a confident "-100% of stock's delivery").
    So for the listen-scoped counters the POST value IS the arm's own count; there is nothing to subtract.
    cd-calls/cd-notready are NOT reset by the listen, so those stay deltas (uint16, wrapping at 65536, as in wdgrx).
    A measurement whose sign is impossible must VOID the run, never feed a verdict (R-P1: an instrument that reads
    plausibly on an outcome that cannot happen is measuring nothing)."""
    d = {}
    for k in pre:
        a, b = pre.get(k), post.get(k)
        if a is None or b is None:
            d[k] = None
        elif k in ("cdc", "cdn"):
            d[k] = (b - a) & 0xFFFF
        else:
            d[k] = b                      # listen-scoped: post IS the count for this arm
    return d


def _report(ctx, label, d, secs):
    if d["dlv"] is None:
        ctx.log("  [%-8s] ⛔ counters UNREADABLE — no measurement, not a zero." % label); return None
    if d["dlv"] < 0 or d["cdc"] is None or d["cdc"] < 0:
        # IMPOSSIBLE-VALUE GUARD. Delivered frames cannot be negative; if one is, the counter moved in
        # a way this parse does not model (a reset, a wrap, a reboot) and EVERY number in this arm is
        # suspect. Void it loudly instead of letting a verdict divide by it.
        ctx.log("  [%-8s] ⛔ IMPOSSIBLE: delivered=%s cd-calls=%s. A negative count means the counter"
                % (label, d["dlv"], d["cdc"]))
        ctx.log("             was reset or wrapped mid-arm, so this arm measures NOTHING. VOID.")
        return None
    pct = (100.0 * d["cdn"] / d["cdc"]) if d["cdc"] else float("nan")
    rate = (d["dlv"] / float(secs)) if secs else float("nan")
    # Note: delivered/slot-found/rx-events are the LISTEN'S OWN counts (dmr2 rx resets them), so they print WITHOUT a
    # leading "+": a "+" would read as a delta and invite the pre/post misreading. cd-* below ARE deltas and say so.
    ctx.log("  [%-8s] delivered %d (%.1f/s over %ds)  slot-found %d  rx-events %d  [this listen]"
            % (label, d["dlv"], rate, secs, d["slot"], d["ev"]))
    ctx.log("             cd %d/%d notready=%.1f%%   fec %+s  dsync %+s  vsync %+s"
            % (d["cdn"], d["cdc"], pct, d["fec"], d["dsync"], d["vsync"]))
    return rate


def run(ctx, args):
    import benchctl as B

    secs = max(8, min(60, int(args.get("secs", "20"))))
    owin = max(30, min(180, int(args.get("owin", "70"))))
    base = int(args.get("base", "440000"))
    tx, rx = B.TX_ID, B.RX_ID

    ctx.log("txqual: is OUR bitstream as clean as STOCK's, at the SAME receiver?")
    ctx.log("  ⚠ KEYS THE PA into the standing dummy load on %s for %d s, twice." % (tx, secs))

    if not C.hop_clear_verify(ctx, want=base):
        ctx.log("  ⛔ VOID: a radio is not on %d kHz even after `hop clear` — it would hop off channel"
                " mid-test and read as a dirty link." % base)
        return 1

    for c, rs, gap in (("dash off", 8, 8), ("rf full", 25, 8),
                       ("rf freq %d" % base, 12, 8), ("sct boot 0", 60, 45)):
        for sid in (rx, tx):
            B.mon(sid, c, read_secs=rs, idle_gap=gap)

    res = {}

    def ours(label):
        pre = _nums(B, rx)
        box = {}
        def _tx():
            box["out"] = B.mon(tx, "dmr2 tx d%d plain" % secs, read_secs=secs + 30, idle_gap=3.0) or ""
        th = threading.Thread(target=_tx, daemon=True); th.start()
        time.sleep(1.0)
        B.mon(rx, "dmr2 rx d%d plain" % (secs + 4), read_secs=secs + 40, idle_gap=6.0)
        th.join(timeout=secs + 40)
        rel = re.search(r"relayed=(\d+)", box.get("out", "") or "")
        if not rel:
            # R-B5: an unkeyed window reads exactly like a dead link, so it is VOID, not a zero.
            ctx.log("  [%s] ⛔ VOID: the TX never reported `relayed=` — key not harness-confirmed." % label)
            res[label] = None; return
        post = _nums(B, rx)
        ctx.log("  [%s] TX relayed=%s (the TX RAN; `relayed` does not prove it RADIATED)" % (label, rel.group(1)))
        res[label] = _report(ctx, label, _delta(pre, post), secs)

    only = args.get("arm", "all")
    # arm=stock runs the oracle arm alone. The TX side is measured and reproducible (19.6, 19.9, 19.9 frames/s across
    # 3 arms, each run's closing control matching its opener), so the person keying the oracle need not sit through
    # ~4 minutes of prep and two keys before their window opens: with arm=stock the prompt lands seconds after launch.
    # The price: the positive control then runs in a DIFFERENT invocation from the stock arm, so a receiver that broke
    # in between would look like a silent oracle. Mitigated by quoting OURS_REF below rather than pretending an in-run
    # control happened, and a delivered=0 result is reported as UNKNOWN either way, never as "stock is worse".
    OURS_REF = 19.8                      # mean of A1/A2 over 2 full runs on one build
    if only != "stock":
        ctx.log("── A1) OURS — the positive control, FIRST ──")
        ours("A1-ours")

    ctx.log("── B) STOCK — the oracle, keyed BY THE OPERATOR, PLAIN DMR ──")
    ctx.log("  ─────────────────────────────────────────────────────────────────")
    ctx.log("   OPERATOR: KEY THE ORACLE NOW, ON A PLAIN (NOT ENCRYPTED) DMR CHANNEL @%d kHz." % base)
    ctx.log("       Hold it ~%d s — the same length our own key uses, so the two are comparable." % secs)
    ctx.log("       You have ~%d s. Talk into it normally; early or late is fine." % owin)
    ctx.log("  ─────────────────────────────────────────────────────────────────")
    pre = _nums(B, rx)
    B.mon(rx, "dmr2 rx d%d plain" % owin, read_secs=owin + 40, idle_gap=owin + 10)
    post = _nums(B, rx)
    res["B-stock"] = _report(ctx, "B-stock", _delta(pre, post), secs)

    if only != "stock":
        ctx.log("── A2) OURS — the control LAST (R-P3): it must reproduce A1 ──")
        ours("A2-ours")

    ctx.log("-- READ --")
    a1, st, a2 = res.get("A1-ours"), res.get("B-stock"), res.get("A2-ours")
    if only == "stock":
        if st is None or st <= 0:
            ctx.log("  STOCK UNKNOWN — arm B delivered nothing. NOT a statement that stock is worse:")
            ctx.log("    an absent measurement is not a zero. Either the oracle did not key, or it is")
            ctx.log("    on another channel / colour code / not plain DMR.")
            return 1
        ctx.log("  STOCK %.1f frames/s   vs OURS %.1f (n=3, separate runs — see OURS_REF)" % (st, OURS_REF))
        r = OURS_REF / st
        ctx.log("  ours/stock = %.2f" % r)
        ctx.log("  ⇒ %s" % ("OUR BITS ARRIVE AS CLEANLY AS STOCK'S — the link is not the defect; the "
                            "audio fed to the vocoder is." if r >= 0.9 else
                            "OUR BITS ARRIVE DIRTIER — the defect is the payload path, not the mic."))
        ctx.log("  ⚠ the control ran in a SEPARATE invocation (arm=stock); n=1 on the stock side.")
        return 0
    if a1 is None or a2 is None:
        ctx.log("  NO VERDICT: an OURS arm was void, so there is no baseline to compare against.")
        return 1
    if abs(a1 - a2) > max(1.0, 0.25 * max(a1, a2)):
        ctx.log("  ⚠ THE CONTROL DID NOT REPRODUCE: A1 %.1f/s vs A2 %.1f/s. Something drifted across the"
                " run, so the stock arm cannot be compared against either. Re-run." % (a1, a2))
        return 1
    ours_rate = (a1 + a2) / 2.0
    ctx.log("  OURS  %.1f frames/s (A1 %.1f, A2 %.1f — control reproduced)" % (ours_rate, a1, a2))
    if st is None or st <= 0:
        ctx.log("  STOCK UNKNOWN — arm B delivered nothing. A1/A2 prove the RECEIVER works, so this says")
        ctx.log("    the ORACLE did not key, or is on another channel / colour code / not plain DMR.")
        ctx.log("    It does NOT say stock is worse. Re-run arm B.")
        return 1
    ctx.log("  STOCK %.1f frames/s" % st)
    ratio = ours_rate / st if st else float("nan")
    ctx.log("  ours/stock = %.2f" % ratio)
    if ratio >= 0.9:
        ctx.log("  ⇒ OUR BITS ARRIVE AS CLEANLY AS STOCK'S at the same receiver. The link is NOT the")
        ctx.log("    defect, so the audio quality difference is in what we FEED THE VOCODER — tonal")
        ctx.log("    character of the mic path, not its level (level is already fixed and confirmed).")
    else:
        ctx.log("  ⇒ OUR BITS ARRIVE DIRTIER (%.0f%% of stock's delivery). The defect is in the PAYLOAD" % (100*ratio))
        ctx.log("    path — frame cadence into the CHAN_D relay — and not the microphone at all.")
    ctx.log("  ⚠ n=1 per arm; the stock key is HAND-TIMED so its rate carries the operator's timing.")
    return 0

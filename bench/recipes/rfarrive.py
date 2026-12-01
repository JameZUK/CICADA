"""rfarrive — does RF actually REACH the receiver while the BACKGROUND SERVICE drives it?

Counters measure the SCT or the firmware's own loop. This measures the layer BELOW both: the RFIC's own RSSI, sampled
WHILE the transmitter is keying, on a radio the service is driving. It separates two possibilities no counter can:

    RSSI RISES during the key   =>  RF arrives, the RFIC hears it, and the SCT still never syncs.
                                    The defect is at the SCT/demod layer. (And it makes the RFIC,
                                    the antenna path and the frequency innocent.)
    RSSI FLAT at the floor      =>  RF never reaches the receiver at all while the service drives.
                                    The defect is BELOW the SCT — RFIC state, rx_on, or the front
                                    end — and every SCT-level hypothesis has been aimed too high.

Note: not `rssi-peak`, although it exists and looks perfect for this. g_radio_rssi_peak is declared "max RSSI since
boot — did RF ARRIVE?" and NOTHING EVER RESETS IT (one write site, no reset). It can read 69 before and after a 14 s
over, not because RF was absent, but because 69 is a high-water mark left by earlier console listens, so any arrival
below that moves nothing. An instrument that reads the same whether or not the thing happened is measuring nothing
(R-P1). It is not used here, and it needs a per-window reset before anyone trusts it.

WHAT THIS DOES INSTEAD: g_radio_rssi is the LIVE value, refreshed every ~10 ms by the service tick
itself (mode_dmr.inc.c, the 10 ms poll block). `dmr2 stat` prints it. So: key the TX in a thread and
sample the RX's live RSSI repeatedly ACROSS the key. The samples are the measurement.

Note: the sampling perturbs, and the amount is stated rather than hidden: each `dmr2 stat` takes g_bus
briefly, so the service loses a few ticks per sample. It does NOT set g_radio_cmd_owns, so the
service keeps driving the radio throughout — this is not a console listen in disguise.

Note: a floor reading is only meaningful against a control. The recipe samples an IDLE window first
(no transmission) and the KEYED window second, so "flat" is judged against this radio's own floor
on this run, not against a remembered number.

Keys the PA into the standing dummy load for `secs`. Every setting it changes (PTT state, STE, sub-audio, split, APC
cap) is read first, refused if unreadable, and put back afterwards.

Args: secs=14  base=440000  every=2 (seconds between samples)
      mode=analog key=fm|carrier  the LISTENER on the analog channel (`ptt mode analog`+`ptt arm`); samples its
          AT1846S RSSI (`status` hi byte) + stock's squelch noise nibble (`audio sq`, 15 = nothing heard) instead of the
          DMR service's rssi. key=fm: the talker also goes analog and runs `hw atx` (= fm_over, the button's FM over);
          key=button: the same, but the talker keys with `ptt sim` (the FRONT-PANEL path -> radio_over -> fm_over);
          key=carrier: the talker stays DMR and keys a bare `rf tx <base> cal` carrier, the method that proves analog
          RX (RSSI 0x21 -> 0x6e). Both radios are returned to the DMR channel after.
          tape=1: arm `sct tape fault` (the SCT WIRE, wrap, frozen 400 B after the first E-02xx) on BOTH radios
          before the analog entry; after the DMR restore any radio whose tape FROZE has its wire + fault ring saved.
          Each radio's restore reply (`done (sct=0x..)` = the DMR boot result) is logged either way.
      txapc=<vlow|low|...>|link|<hex>  cap the TX APC for the key (rf apccap, restored after): RSSI vs TX level
      ste=off|55|259  (mode=analog) the TALKER's squelch-tail tone for this over (`audio ste`, restored after; default:
          leave it). Either way both radios' `audio ste` counters are read before and after and the DELTAS logged (R-M1):
          talker "TX tails sent", listener "RX tails detected" + "analog RX entries". ste=off is the control arm: a
          listener that counts a tail with the talker's tail OFF has a detector that fires on nothing.
      txtone=<off|100.0|D023N|D023I> rxtone=<..> sq=carrier|ctc expect=open|closed  (mode=analog, key=fm|button)
          the channel's sub-audio: the TALKER's TCDT (`chan tone tx`), the LISTENER's RCDT (`chan tone rx`) and Squelch mode
          (`chan sq`), set after the analog arm, read back from `audio ste` (VOID if not as asked) and PUT BACK after — they
          are fields of each radio's channel in use, so a run must leave them as it found them. The listener's tone `matches`
          is logged as a DELTA. expect= makes the verdict mechanical: the amp gate (PA7&PE3) must OPEN on the keyed samples
          (expect=open: tone matched) or NEVER open while the RFIC hears the carrier (expect=closed: a wrong tone/code/polarity,
          or no tone at a CTC/DCS squelch). Arms: carrier squelch first and last is the control (R-P3).
      txfreq=<kHz> lfreq=<kHz> expect=unheard  (mode=analog, key=fm|button) the FM Tx Freq SPLIT: the talker's channel
          TX set to txfreq (`chan txf`, read back from `chan`'s live line, put back after); the listener retuned to lfreq
          (`rf freq`, back to base after). expect=unheard: PASS only if the listener's RFIC did NOT hear the over (the split moved
          the TX off base) — and every txfreq arm also requires the talker to come back TUNED to its receive frequency after
          the over (stock's receive entry).
"""
import os, re, sys, threading, time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
try:
    import _common as C
except ImportError:                  # `--selftest` on the host: no benchctl there, and the parsers do not need it
    C = None

RX_REQUIRED = True


def _rssi(B, rx):
    """The LIVE RSSI the service last published, as an int, or None."""
    st = B.mon(rx, "dmr2 stat", read_secs=20, idle_gap=5) or ""
    m = re.search(r"rssi=([0-9a-fA-F]+)\s", st)
    return int(m.group(1), 16) if m else None




_RW = re.compile(r"([0-9A-Fa-f]{8}): ([0-9A-Fa-f]{8})")


def _odr_bit(B, rx, addr, bit):
    """One GPIO ODR bit via `rw` (a pure read: no bus, no state change), or None when the reply does not parse.
    The `ADDR: VALUE` reply for THIS address: the last 8-hex token of a short or garbled reply could be the command's
    own echo (`rw 0x4001080c`), whose bit 7 would then read as the amp gate."""
    for a, v in _RW.findall(B.mon(rx, "rw 0x%x" % addr, read_secs=4, idle_gap=1.5) or ""):
        if int(a, 16) == addr:
            return (int(v, 16) >> bit) & 1
    return None


def _rssi_an(B, rx):
    """Analog listener: (RSSI hi byte, squelch noise nibble, PA7, PE3) — the RFIC's own readings plus the AMP GATE the
    squelch drives, no DMR service involved. RF/squelch-level "heard" does not show the SPEAKER path opening (a strong
    carrier can be heard by the RFIC and nothing reach the speaker), so the gate pins are read too: PA7 = audio master
    enable (GPIOA ODR bit 7, squelch_poll -> stock_indicator_update), PE3 = HM8872 amp (GPIOE ODR bit 3). They are read
    BEFORE `audio sq`, which re-arms the gate CLOSED (g_sq_state=0); read after it, the pins would show the reset, not
    the gate's own decision."""
    st = B.mon(rx, "status", read_secs=6, idle_gap=2.0) or ""
    pa7 = _odr_bit(B, rx, 0x4001080C, 7)
    pe3 = _odr_bit(B, rx, 0x4001180C, 3)
    sq = B.mon(rx, "audio sq", read_secs=6, idle_gap=2.0) or ""
    m = re.search(r"\(hi=([0-9a-fA-F]{2})\)", st)
    n = re.search(r"0x21=(\d+)", sq)
    # BOTH readings or no sample: an unparsed `audio sq` as noise -1 would sit below any real reading, so one keyed-window
    # miss would score HEARD (`nk < ni`) and one idle-window miss would hide a real drop. (An unparsed pin is None and is
    # reported as '?', never as a closed gate.)
    return (int(m.group(1), 16), int(n.group(1)), pa7, pe3) if (m and n) else None


_STE_RX = re.compile(r"TX tails sent=(\d+).*?RX tails detected=(\d+).*?analog RX entries=(\d+)", re.S)


def _ptt_state(B, sid):
    """The radio's PTT state as `ptt` reports it: (PTT-key-TX on?, profile mode word for `ptt mode`), or None when the
    reply does not parse. The run must put back what it found, not leave PTT armed."""
    t = " ".join((B.mon(sid, "ptt", read_secs=10) or "").split())
    k = re.search(r"PTT-key-TX: (ON|OFF)", t)
    m = re.search(r"PROFILE \(applied by `ptt arm`\): freq=\S+ mode=(\S+)", t)
    if not k or not m:
        return None
    word = {"DMR": "dmr", "ANALOG-FM": "analog", "keep": "keep"}.get(m.group(1))
    return None if word is None else (k.group(1) == "ON", word)


_FMOVERS = re.compile(r"fm_over: overs=(\d+)")


def _fm_overs(B, sid, wait=6):
    """The talker's FM over count (`ptt stats`), the key witness for key=fm|button: a refused FM key
    (band / battery / a call owns AES) returns silently and `hw atx` still prints "done, un-keyed"; `ptt sim` always replies.
    Counted only when fm_over actually ran (g_txk_refused counts the refusals). None = unreadable."""
    m = _FMOVERS.search(B.mon(sid, "ptt stats", read_secs=wait, idle_gap=3.0) or "")
    return int(m.group(1)) if m else None


def _ste(B, sid):
    """The `audio ste` counters (tx_tails, rx_tails_detected, analog_rx_entries) + the setting line, or None."""
    out = B.mon(sid, "audio ste", read_secs=6, idle_gap=2.0) or ""
    m = _STE_RX.search(out)
    setting = next((l.strip() for l in out.splitlines() if l.startswith("STE")), "?")
    return ((int(m.group(1)), int(m.group(2)), int(m.group(3))), setting) if m else (None, setting)


def _ste_setting(line):
    """The `audio ste` SETTING token (off|55|259) from its setting/echo line, or None when it does not parse."""
    m = re.search(r"\b(OFF|55\.2|259\.2)\b", line or "")
    return {"OFF": "off", "55.2": "55", "259.2": "259"}[m.group(1)] if m else None


_SUB = re.compile(r"sub-audio: TX (\S+)\s+RX (\S+) \(detector (\S+)\)\s+sq=(carrier|CTC/DCS)\s+tone match=(\d+) matches=(\d+)")


def _sub(B, sid):
    """The `audio ste` sub-audio line: dict(tx, rx, det, sq, match, matches) or None when it does not parse."""
    return _sub_parse(B.mon(sid, "audio ste", read_secs=6, idle_gap=2.0) or "")


def _sub_parse(text):
    m = _SUB.search(text)
    if not m:
        return None
    return {"tx": m.group(1), "rx": m.group(2), "det": m.group(3), "sq": "ctc" if m.group(4) == "CTC/DCS" else "carrier",
            "match": int(m.group(5)), "matches": int(m.group(6))}


_LIVE = re.compile(r"live: rx=(\d+) tx=(\d+) tuned=(\d+)")


def _live_parse(text):
    """`chan`'s live split line -> (rx, tx, tuned) kHz, or None when it does not parse."""
    m = _LIVE.search(text or "")
    return (int(m.group(1)), int(m.group(2)), int(m.group(3))) if m else None


def _live(B, sid):
    return _live_parse(B.mon(sid, "chan", read_secs=6, idle_gap=2.0) or "")


def _sub_label(v):
    """A `chan tone` argument as `audio ste` prints it back (sa_label): off -> Off, d023n -> D023N, 100.0 stays."""
    v = (v or "").strip()
    return "Off" if v.lower() == "off" else (v.upper() if v[:1] in "dD" else v)


def _sample(B, ctx, rx, label, secs, every, fn=None):
    vals = []
    t_end = time.time() + secs
    while time.time() < t_end:
        v = (fn or _rssi)(B, rx)
        if v is not None:
            vals.append(v)
        time.sleep(max(0.0, every - 0.5))
    def _fmt(v):
        if not isinstance(v, tuple):
            return "%02x" % v
        g = "" if len(v) < 4 else "/g%s%s" % tuple("?" if x is None else x for x in v[2:4])   # gate PA7,PE3
        return "%02x/n%d%s" % (v[0], v[1], g)
    ctx.log("    %-6s samples: %s" % (label, " ".join(_fmt(v) for v in vals) or "(none)"))
    return vals


class _Void(Exception):
    """A precondition inside the run failed: skip to the restore, then report VOID (never a verdict)."""


def _analog(ctx, B, C, args, secs, base, every):
    key = args.get("key", "fm")
    void_msg = None
    tx, rx = B.TX_ID, B.RX_ID
    ctx.log("rfarrive mode=analog key=%s: does an ANALOG listener hear %s?"
            % (key, {"fm": "the FM over via hw atx (= fm_over)", "button": "the FRONT-PANEL FM over (ptt sim -> radio_over)"}
               .get(key, "a bare `rf tx` carrier (the 07-27 method)")))
    ctx.log("  ⚠ KEYS THE PA into the standing dummy load for ~%d s." % secs)
    if not C.hop_clear_verify(ctx, want=base):
        ctx.log("  ⛔ VOID: not on %d kHz even after `hop clear`." % base); return 1
    # The SCT WIRE, on BOTH radios, frozen on the fault. The AT1846S I2C tape (`rf tape`, which freezes at tx_on) on the
    # listener only, after the key, cannot show an SCT failure (one recurred on the TALKER, every record an SCT
    # reject/no-bank/restart-loop). `sct tape fault` records the HPI in wrap and freezes a short tail after the first
    # E-02xx, the only window that survives the SCT blob downloads either side of it.
    tape = args.get("tape", "0") not in ("0", "", "no")
    radios = (tx, rx) if key in ("fm", "button") else (rx,)
    # Every read-and-refuse comes before any change: the PTT state and the talker's STE are read (and an unreadable one
    # refused) before the tape is armed and before `ptt arm`; a refusal after them would return past the `finally` and
    # leave both radios armed in analog (PTT on) with the SCT tape running.
    # Each radio's PTT state is read BEFORE arming and put back after, so a radio whose front-panel keying was OFF
    # (`pttdisable`) does not come out of this run able to key.
    ptt0 = {sid: _ptt_state(B, sid) for sid in radios}
    for sid in radios:
        if ptt0[sid] is None:
            ctx.log("  ⛔ %s: `ptt` did not parse — not arming PTT on a radio this run cannot put back" % sid)
            return 1
    ste = args.get("ste")
    ste_was = None
    if ste and key in ("fm", "button"):
        # never change a setting the run cannot put back: restoring an unparseable prior would write a GUESSED 259,
        # which a later `cfg save` would persist as if it were chosen. Read it first; refuse.
        ste_was = _ste_setting(_ste(B, tx)[1])
        if ste_was is None:
            ctx.log("  ⛔ the talker's current `audio ste` did not parse — not changing a setting this run cannot restore")
            return 1
    # the channel's sub-audio: read BOTH radios' current values before any change (the same read-and-refuse)
    want_sub = {k: args.get(k) for k in ("txtone", "rxtone", "sq") if args.get(k)}
    expect = args.get("expect")
    if expect not in (None, "open", "closed", "unheard"):
        ctx.log("  ⛔ expect= is open|closed|unheard"); return 1
    # the FM split: read the talker's live split first (the same read-and-refuse)
    txfreq, lfreq = args.get("txfreq"), args.get("lfreq")
    live0 = None
    if txfreq or lfreq:
        if key not in ("fm", "button"):
            ctx.log("  ⛔ txfreq/lfreq need key=fm|button (the FM over keys the channel's Tx Freq)"); return 1
        live0 = _live(B, tx)
        if live0 is None:
            ctx.log("  ⛔ %s: `chan` live line did not parse — not changing a Tx Freq this run cannot put back" % tx); return 1
        ctx.log("  %s split before: rx %d tx %d tuned %d" % ((tx,) + live0))
    sub0 = {}
    if want_sub:
        if key not in ("fm", "button"):
            ctx.log("  ⛔ txtone/rxtone/sq need key=fm|button (the FM over sends the channel's TCDT)"); return 1
        if want_sub.get("sq") not in (None, "carrier", "ctc") or expect not in (None, "open", "closed"):
            ctx.log("  ⛔ sq= is carrier|ctc and expect= is open|closed"); return 1
        sub0 = {sid: _sub(B, sid) for sid in (tx, rx)}
        for sid in (tx, rx):
            if sub0[sid] is None:
                ctx.log("  ⛔ %s: `audio ste` sub-audio line did not parse — not changing a channel this run cannot put back" % sid)
                return 1
            ctx.log("  %s sub-audio before: TX %s RX %s sq=%s matches=%d" % (sid, sub0[sid]["tx"], sub0[sid]["rx"],
                                                                              sub0[sid]["sq"], sub0[sid]["matches"]))
    if tape:
        for sid in radios:
            ctx.log("  %s: %s" % (sid, (B.mon(sid, "sct tape fault", read_secs=6) or "").strip()[:90]))
    for sid in radios:
        B.mon(sid, "ptt mode analog", read_secs=4)
        out = B.mon(sid, "ptt arm", read_secs=30, idle_gap=6.0) or ""
        ctx.log("  %s: %s" % (sid, " / ".join(l.strip() for l in out.splitlines() if "channel entry" in l)[:110]))
    if ste_was is not None:
        out = (B.mon(tx, "audio ste %s" % ste, read_secs=6, idle_gap=2.0) or "").strip()
        ctx.log("  talker STE -> %s: %s" % (ste, out.splitlines()[-1] if out else "<no reply>"))
    split_ok = True
    if txfreq:
        ctx.log("  %s `chan txf %s` -> %s" % (tx, txfreq, " ".join((B.mon(tx, "chan txf %s" % txfreq, read_secs=6, idle_gap=2.0) or "").split())[-30:]))
        time.sleep(0.5)
        lv = _live(B, tx)
        split_ok = bool(lv and lv[1] == int(txfreq))
        ctx.log("  talker split now: %s  %s" % (lv and "rx %d tx %d tuned %d" % lv, "as asked" if split_ok else "⛔ NOT as asked (tx %s)" % txfreq))
    if lfreq and split_ok:
        out = " ".join((B.mon(rx, "rf freq %s" % lfreq, read_secs=20, idle_gap=4.0) or "").split())
        lv = _live(B, rx)
        split_ok = bool(lv and lv[0] == int(lfreq) and lv[2] == int(lfreq))
        ctx.log("  listener -> %s kHz: %s | live %s  %s" % (lfreq, out[-50:], lv, "ok" if split_ok else "⛔ NOT tuned"))
    sub_ok = True
    if want_sub:
        # AFTER the analog arm: the RX tone applies live to an analog receiver (rf_subaudio_live), and the TX tone at the key
        for sid, cmd in ((tx, "chan tone tx %s" % want_sub["txtone"]) if "txtone" in want_sub else (None, None),
                         (rx, "chan tone rx %s" % want_sub["rxtone"]) if "rxtone" in want_sub else (None, None),
                         (rx, "chan sq %s" % want_sub["sq"]) if "sq" in want_sub else (None, None)):
            if sid:
                ctx.log("  %s `%s` -> %s" % (sid, cmd, " ".join((B.mon(sid, cmd, read_secs=6, idle_gap=2.0) or "").split())[-40:]))
        time.sleep(1.0)                                          # the settings drain + the listener's receive re-entry
        st, sr = _sub(B, tx), _sub(B, rx)
        want_tx = _sub_label(want_sub.get("txtone")) if "txtone" in want_sub else sub0[tx]["tx"]
        want_rx = _sub_label(want_sub.get("rxtone")) if "rxtone" in want_sub else sub0[rx]["rx"]
        want_sq = want_sub.get("sq", sub0[rx]["sq"])
        sub_ok = bool(st and sr and st["tx"] == want_tx and sr["rx"] == want_rx and sr["det"] == want_rx and sr["sq"] == want_sq)
        ctx.log("  sub-audio now: talker TX %s · listener RX %s (detector %s) sq=%s  %s" % (
            st and st["tx"], sr and sr["rx"], sr and sr["det"], sr and sr["sq"],
            "as asked" if sub_ok else "⛔ NOT as asked (want TX %s RX %s sq=%s)" % (want_tx, want_rx, want_sq)))
    ste0 = {sid: _ste(B, sid) for sid in (tx, rx)}
    sm0 = _sub(B, rx) if want_sub else None
    for sid in (tx, rx):
        ctx.log("  %s %s  counters(tx-tails, rx-tails, rx-entries)=%s" % (sid, ste0[sid][1], ste0[sid][0]))
    try:
        if not sub_ok:
            raise _Void("the channel's sub-audio did not take")
        if not split_ok:
            raise _Void("the Tx Freq split / listener frequency did not take")
        ctx.log("  IDLE window (no transmission) — the analog listener's own floor, measured now:")
        idle = _sample(B, ctx, rx, "idle", secs, every, _rssi_an)
        box = {}
        fm0 = _fm_overs(B, tx) if key in ("fm", "button") else None
        cmd = {"fm": "hw atx %d d%d" % (base, secs), "button": "ptt sim %d" % (secs * 1000)}.get(
            key, "rf tx %d cal %d" % (base, secs))
        def _tx():
            box["out"] = B.mon(tx, cmd, read_secs=secs + 30, idle_gap=3.0) or ""
        th = threading.Thread(target=_tx, daemon=True); th.start()
        time.sleep(2.0)
        keyed = _sample(B, ctx, rx, "keyed", secs - 3, every, _rssi_an)
        th.join(timeout=secs + 40)
        if key in ("fm", "button"):                              # the barrier: answered only after the over ends
            fm1 = _fm_overs(B, tx, wait=secs + 30)
            box["fm_overs"] = (fm0, fm1)
        ctx.log("    TX `%s` -> %s" % (cmd, " | ".join(l.strip() for l in box.get("out", "").splitlines() if l.strip())[:160]))
        time.sleep(1.0)                                          # the 250 ms tail + the listener's 15-miss release
        ste1 = {sid: _ste(B, sid) for sid in (tx, rx)}
        for sid, role in ((tx, "talker"), (rx, "listener")):
            a, b = ste0[sid][0], ste1[sid][0]
            ctx.log("  STE %s %s: %s" % (role, sid, "delta tx-tails=%+d rx-tails=%+d rx-entries=%+d" % tuple(y - x for x, y in zip(a, b))
                                         if a and b else "counters unreadable (%s / %s)" % (a, b)))
        if txfreq:
            lv = _live(B, tx)
            box["back"] = bool(lv and live0 and lv[2] == lv[0])
            ctx.log("  talker after the over: %s  %s" % (lv and "rx %d tx %d tuned %d" % lv,
                    "back on its receive frequency" if box["back"] else "⛔ NOT back on its receive frequency"))
        if want_sub:
            sm1 = _sub(B, rx)
            box["matches"] = (sm1["matches"] - sm0["matches"]) if (sm0 and sm1) else None
            ctx.log("  listener %s tone matches delta: %s" % (rx, "unreadable" if box["matches"] is None else "%+d" % box["matches"]))
    except _Void as e:
        void_msg = str(e)
    finally:
        if txfreq and live0:
            B.mon(tx, "chan txf %d" % live0[1], read_secs=6, idle_gap=2.0)
            lv = _live(B, tx)
            ctx.log("  talker Tx Freq restored -> %d%s" % (live0[1], "" if (lv and lv[1] == live0[1]) else
                    "  ⚠ NOT CONFIRMED (%s) — set `chan txf %d` by hand" % (lv, live0[1])))
        if lfreq:
            B.mon(rx, "rf freq %d" % base, read_secs=20, idle_gap=4.0)
        for sid, k, arg, cmd in ((tx, "tx", "txtone", "chan tone tx %s"), (rx, "rx", "rxtone", "chan tone rx %s"),
                                 (rx, "sq", "sq", "chan sq %s")):
            if sub0 and arg in want_sub:                         # only what this run changed, back to what it found
                B.mon(sid, cmd % sub0[sid][k], read_secs=6, idle_gap=2.0)
        if sub0:
            time.sleep(1.0)
            back = {sid: _sub(B, sid) for sid in (tx, rx)}
            same = all(back[sid] and all(back[sid][k] == sub0[sid][k] for k in ("tx", "rx", "sq")) for sid in (tx, rx))
            ctx.log("  sub-audio restored -> %s" % ("as found" if same else "⚠ NOT CONFIRMED (%s) — set `chan tone`/`chan sq` by hand"
                                                     % {sid: back[sid] and (back[sid]["tx"], back[sid]["rx"], back[sid]["sq"]) for sid in (tx, rx)}))
        if ste_was is not None:
            B.mon(tx, "audio ste %s" % ste_was, read_secs=6, idle_gap=2.0)
            back = _ste_setting(_ste(B, tx)[1])          # the set echoes no value: read the setting line back
            ctx.log("  talker STE restored -> %s%s" % (ste_was, "" if back == ste_was else
                    "  ⚠ NOT CONFIRMED (reads %s) — set `audio ste %s` by hand" % (back, ste_was)))
        if key == "button":
            ctx.log("    talker %s" % ((B.mon(tx, "ptt stats", read_secs=secs + 30, idle_gap=3.0) or "").strip()[-90:]))
        for sid in radios:
            B.mon(sid, "ptt mode dmr", read_secs=4)
            out = B.mon(sid, "ptt arm", read_secs=40, idle_gap=8.0) or ""
            # the restore's own verdict: `done (sct=0x01|0x0a)` = the DMR boot came up; anything else
            # (or no `done`) = it did not.
            ctx.log("  %s restore: %s" % (sid, " / ".join(l.strip() for l in out.splitlines()
                                                          if "channel entry" in l)[:110] or "<no channel-entry line>"))
            key_on, word = ptt0[sid]
            B.mon(sid, "ptt mode %s" % word, read_secs=4)          # the profile the radio had, not ours
            if not key_on:
                B.mon(sid, "ptt off", read_secs=10)
            back = _ptt_state(B, sid)
            ctx.log("  %s PTT restored -> key-TX %s, profile mode %s%s" % (sid, "ON" if key_on else "OFF", word,
                    "" if back == ptt0[sid] else "  ⚠ NOT CONFIRMED (reads %s) — set it by hand" % (back,)))
        if tape:
            time.sleep(4.0)                                      # let the keep-armed arm (and any retry) run
            for sid in radios:
                st = (B.mon(sid, "sct tape stat", read_secs=6) or "").strip()
                ctx.log("  tape %s: %s" % (sid, st[:140]))
                if "FROZEN" in st:
                    dump = B.mon(sid, "sct tape dump 0 d3000", read_secs=180, idle_gap=40) or ""
                    open(ctx.artifact("scttape_%s.txt" % sid), "w").write(dump)
                    ring = B.mon(sid, "fault", read_secs=6, idle_gap=2.0) or ""
                    open(ctx.artifact("fault_%s.txt" % sid), "w").write(ring)
                    ctx.log("  tape %s: SAVED %d lines + the fault ring" % (sid, len(dump.splitlines())))
                B.mon(sid, "sct tape off", read_secs=4)
    ctx.log("-- READ --")
    if void_msg:
        ctx.log("  ⛔ VOID: %s — no result" % void_msg); return 1
    if not idle or not keyed:
        ctx.log("  ⛔ NO RESULT: a window produced no samples — the instrument, not the radio."); return 1
    # A REFUSAL is a reply too: no reply, or a reply that says the key did not happen, is VOID, not a NOT-HEARD blamed
    # on the listener. (`hw txlast` is not the witness here: only the DMR un-key advances it.)
    kout = box.get("out", "")
    # ...and the reply TEXT is not enough on the FM paths: the over's own counter must have moved
    if key in ("fm", "button"):
        f0, f1 = box.get("fm_overs", (None, None))
        if f0 is None or f1 is None or f1 - f0 < 1:
            ctx.log("  ⛔ VOID: the talker's FM over count did not move (%s -> %s) — the key was refused or never ran"
                    % (f0, f1)); return 1
    if not kout.strip() or re.search(r"REFUSED|refused|bad |NOT keyed|INTERLOCK|ENDED EARLY|NO carrier|not in analog mode|usage:", kout):
        ctx.log("  ⛔ VOID: the talker's key `%s` did not key (%s) — no result"
                % (cmd, " ".join(kout.split())[:120] or "no reply")); return 1
    ri, rk = max(v[0] for v in idle), max(v[0] for v in keyed)
    ni, nk = min(v[1] for v in idle), min(v[1] for v in keyed)
    ctx.log("  idle : RSSI max=%02x  noise min=%d   keyed: RSSI max=%02x  noise min=%d" % (ri, ni, rk, nk))
    heard = (rk - ri >= 8) or (nk < ni)
    ctx.log("  ⇒ %s" % ("HEARD: the analog listener's RFIC responds while the talker keys." if heard
                        else "NOT HEARD: RSSI and squelch noise unchanged while the talker keyed."))
    # The AMP GATE, the layer between "the RFIC hears it" and "the speaker plays it": PA7 AND PE3 both high = the MCU
    # opened the speaker path. Judged against the idle window (the control): a gate open at idle too is an open
    # squelch, and a gate that never opens while keyed is a dead speaker on a heard carrier.
    def _open(v):
        return None if v[2] is None or v[3] is None else (v[2] == 1 and v[3] == 1)
    gi = [_open(v) for v in idle]; gk = [_open(v) for v in keyed]
    ki, kk = [g for g in gi if g is not None], [g for g in gk if g is not None]
    ctx.log("  amp gate (PA7&PE3 open): idle %d/%d  keyed %d/%d" % (sum(ki), len(ki), sum(kk), len(kk)))
    if not kk:
        ctx.log("  ⇒ GATE UNREAD: no keyed sample parsed both pins — no gate verdict")
    elif heard and not any(kk):
        ctx.log("  ⇒ GATE NEVER OPENED while the RFIC heard the carrier: the MCU kept the speaker shut (squelch/STE/pin owner)")
    elif heard and all(kk):
        ctx.log("  ⇒ GATE OPEN on every keyed sample%s — the MCU side passes audio; a silent speaker is downstream"
                " (codec route / SCT analog passthrough / HPL)" % ("" if not any(ki) else ", ⚠ but also open at idle (squelch open)"))
    else:
        ctx.log("  ⇒ GATE MIXED while keyed — read the samples")
    if txfreq and not box.get("back"):
        ctx.log("  ⇒ ⛔ FAIL: the talker did not come back on its receive frequency after the split over"); return 1
    if expect == "unheard":
        good = not heard
        ctx.log("  ⇒ %s: expect=unheard — the listener on %s kHz %s the over (talker TX %s)" % (
            "PASS" if good else "⛔ FAIL", lfreq or base, "did NOT hear" if good else "HEARD", txfreq or "simplex"))
        return 0 if good else 1
    if expect:
        if not heard:
            ctx.log("  ⛔ VOID: the listener's RFIC did not hear the carrier — no sub-audio verdict"); return 1
        good, txt = _gate_verdict(idle, keyed, expect)
        m = box.get("matches")
        if good is None:
            ctx.log("  ⛔ VOID: %s" % txt); return 1
        ctx.log("  ⇒ %s: expect=%s, %s, tone matches %s" % ("PASS" if good else "⛔ FAIL", expect, txt,
                                                             "?" if m is None else "%+d" % m))
        return 0 if good else 1
    return 0 if heard else 1


def _gate_verdict(idle, keyed, expect):
    """The mechanical sub-audio verdict on the amp gate (PA7&PE3), judged ONLY on keyed samples that still heard
    the carrier at their LAST read. A sample is ~10 s of console reads (status, the two pins, `audio sq`): one that
    straddles the un-key reads RSSI high but a closed gate and noise 15, a closed gate for the right reason. The
    noise nibble is the RF squelch, independent of the tone, so the rule biases neither case. Samples are
    (rssi, noise, pa7, pe3). Returns (True|False|None=VOID, text)."""
    if not idle or not keyed:
        return None, "a window has no samples"
    ni = min(v[1] for v in idle)
    valid = [v for v in keyed if v[1] < ni and v[2] is not None and v[3] is not None]
    if not valid:
        return None, "no keyed sample still heard the carrier at its last read (noise < idle min %d)" % ni
    opened = [v[2] == 1 and v[3] == 1 for v in valid]
    good = all(opened) if expect == "open" else not any(opened)
    return good, "gate open %d/%d keyed samples that heard the carrier (%d straddled the un-key)" % (
        sum(opened), len(valid), len(keyed) - len(valid))


def run(ctx, args):
    import benchctl as B

    secs  = max(8, min(30, int(args.get("secs", "14"))))
    base  = int(args.get("base", "440000"))
    every = max(1, min(5, int(args.get("every", "2"))))
    tx, rx = B.TX_ID, B.RX_ID
    if args.get("mode") == "analog":
        return _analog(ctx, B, C, args, secs, base, every)

    ctx.log("rfarrive: does RF reach the receiver while the SERVICE drives? (the layer below the SCT)")
    ctx.log("  ⚠ KEYS THE PA into the standing dummy load for ~%d s." % secs)

    if not C.hop_clear_verify(ctx, want=base):
        ctx.log("  ⛔ VOID: not on %d kHz even after `hop clear`." % base)
        return 1

    st = B.mon(rx, "dmr2 stat", read_secs=25, idle_gap=6) or ""
    m_a, m_s = re.search(r"armed=(\d+)", st), re.search(r"svc-state=(\S+)", st)
    armed = m_a.group(1) if m_a else "?"
    state = m_s.group(1) if m_s else "?"
    ctx.log("  RX steady state: armed=%s svc-state=%s" % (armed, state))
    if armed != "1" or state != "ran":
        ctx.log("  ⛔ VOID: the RX is not armed-and-ticking, so this is not the service's steady state.")
        return 1

    # ── CONTROL FIRST: the floor, with nothing transmitting ────────────────────────────────────
    ctx.log("  IDLE window (no transmission) — this radio's own floor, measured now:")
    idle = _sample(B, ctx, rx, "idle", secs, every)

    apc = args.get("txapc")
    if apc:
        ok_, v = C.txapc_cap(ctx, apc, tx)     # the ONE helper: calibrated level name, `link`, or raw hex (echo-checked)
        if not (ok_ and v):   # never key uncapped on a failed cap request (see rearmrx)
            ctx.log("  ⛔ REFUSED: txapc=%s could not be applied to TX %s." % (apc, tx))
            return 1
    # ── THE MEASUREMENT: same sampling, while the TX keys ──────────────────────────────────────
    ctx.log("  KEYED window — TX keys while the SERVICE (not a console listen) drives the RX:")
    box = {}
    def _tx():
        box["out"] = B.mon(tx, "dmr2 tx d%d plain" % secs, read_secs=secs + 30, idle_gap=3.0) or ""
    th = threading.Thread(target=_tx, daemon=True)
    th.start()
    time.sleep(2.0)
    keyed = _sample(B, ctx, rx, "keyed", secs - 2, every)
    th.join(timeout=secs + 40)
    if apc:
        C.txapc_restore(ctx, tx)                 # the ONE restore (echo-checked)
    rel = re.search(r"relayed=(\d+)", box.get("out", "") or "")
    if not rel:
        ctx.log("  ⛔ VOID: the TX never reported `relayed=` (R-B5) — an unkeyed window would read")
        ctx.log("     as a flat floor for entirely the wrong reason.")
        return 1
    ctx.log("    TX relayed=%s (key confirmed; `relayed` proves the TX RAN, not that it RADIATED)"
            % rel.group(1))

    post = B.mon(rx, "dmr2 stat", read_secs=25, idle_gap=6) or ""
    dlv = (lambda m: m.group(1) if m else "?")(re.search(r"rx-delivered=(\d+)\s+rx-decoded=", post))
    slot = (lambda m: m.group(1) if m else "?")(re.search(r"slot-found=(\d+)", post))

    ctx.log("-- READ --")
    if not idle or not keyed:
        ctx.log("  ⛔ NO RESULT: a window produced no samples — the instrument, not the radio.")
        return 1
    imax, kmax = max(idle), max(keyed)
    imin, kmin = min(idle), min(keyed)
    ctx.log("  idle : min=%02x max=%02x  (n=%d)" % (imin, imax, len(idle)))
    ctx.log("  keyed: min=%02x max=%02x  (n=%d)" % (kmin, kmax, len(keyed)))
    ctx.log("  RX after: rx-delivered=%s slot-found=%s" % (dlv, slot))
    if kmax > imax:
        ctx.log("  ⇒ RF ARRIVES: the keyed window peaked %02x against an idle peak of %02x (+%d)."
                % (kmax, imax, kmax - imax))
        ctx.log("    The RFIC hears the transmitter while the SERVICE is driving. So the front end,")
        ctx.log("    the frequency and rx_on are all INNOCENT, and the defect is at the SCT/demod")
        ctx.log("    layer: the chip is fed RF and still never frame-syncs for this path.")
    elif kmax == imax:
        ctx.log("  ⇒ FLAT: the keyed window peaked %02x, exactly the idle peak. Either RF never" % kmax)
        ctx.log("    reaches the receiver while the service drives — which would put the defect BELOW")
        ctx.log("    the SCT, where nothing has looked — or the sampling missed the carrier. Re-run")
        ctx.log("    with every=1 before treating this as a result.")
    else:
        ctx.log("  ⇒ LOWER WHILE KEYED (%02x vs idle %02x) — that is not a receiver story at all;" % (kmax, imax))
        ctx.log("    suspect the instrument or a state change between the windows.")
    ctx.log("  ⚠ n=1, and the sampling costs the service a few ticks per read (stated, not hidden).")
    return 0


def _selftest():
    """The sub-audio parsers against the firmware's own `audio ste` line format (audio.inc.c) — and a garbled one refused."""
    ok = True
    line = "  sub-audio: TX D023N  RX 100.0 (detector 100.0)  sq=CTC/DCS  tone match=1 matches=12\n"
    got = _sub_parse("STE 55.2 Hz\n" + line)
    want = {"tx": "D023N", "rx": "100.0", "det": "100.0", "sq": "ctc", "match": 1, "matches": 12}
    ok &= got == want; print("  firmware line parses        -> %s  %s" % (got, "ok" if got == want else "WRONG"))
    got = _sub_parse(line.replace("sq=CTC/DCS", "sq=carrier").replace("RX 100.0 (detector 100.0)", "RX Off (detector Off)"))
    good = bool(got) and got["sq"] == "carrier" and got["rx"] == "Off"
    ok &= good; print("  carrier squelch, RX Off     -> %s  %s" % (got and (got["rx"], got["sq"]), "ok" if good else "WRONG"))
    for bad in (line.replace("matches=12", "matches="), line.replace("(detector", "(det"), ""):
        got = _sub_parse(bad)
        ok &= got is None; print("  garbled line refused        -> %s  %s" % (got, "ok" if got is None else "WRONG"))
    for a, b in (("off", "Off"), ("OFF", "Off"), ("d023n", "D023N"), ("D023I", "D023I"), ("100.0", "100.0")):
        ok &= _sub_label(a) == b; print("  label %-6s -> %-6s %s" % (a, _sub_label(a), "ok" if _sub_label(a) == b else "WRONG"))
    # the gate verdict: (rssi, noise, pa7, pe3) — idle floor noise 15
    idle = [(0x24, 15, 0, 0), (0x24, 15, 0, 0)]
    for name, keyed, exp, want in (
            ("open, last sample straddles un-key", [(0x7a, 5, 1, 1), (0x7a, 15, 0, 0)], "open", True),   # a real run's samples
            ("open but a heard sample shut",       [(0x7a, 5, 1, 1), (0x7a, 4, 0, 0)],  "open", False),
            ("closed, tone wrong, carrier heard",  [(0x7a, 5, 0, 0), (0x7a, 4, 0, 0)],  "closed", True),
            ("closed but the gate opened once",    [(0x7a, 5, 0, 0), (0x7a, 4, 1, 1)],  "closed", False),
            ("only PA7 high is not open",          [(0x7a, 5, 1, 0)],                    "open", False),
            ("no sample heard the carrier: VOID",  [(0x7a, 15, 0, 0)],                   "closed", None),
            ("an unread pin is not a sample",      [(0x7a, 5, None, 1)],                 "open", None)):
        got = _gate_verdict(idle, keyed, exp)[0]
        ok &= got is want; print("  gate %-34s -> %-5s %s" % (name, got, "ok" if got is want else "WRONG"))
    for name, text, want in (
            ("live split line",         "channel  * 7 UHF 440.000\n  live: rx=440000 tx=440500 tuned=440000\n", (440000, 440500, 440000)),
            ("simplex",                 "  live: rx=440000 tx=440000 tuned=440000", (440000, 440000, 440000)),
            ("no live line refused",    "channel  * 7 UHF 440.000\n  store: bank A", None),
            ("truncated line refused",  "  live: rx=440000 tx=", None)):
        got = _live_parse(text)
        ok &= got == want; print("  live %-24s -> %s %s" % (name, got, "ok" if got == want else "WRONG"))
    print("rfarrive selftest: %s" % ("PASS" if ok else "FAILED"))
    return 0 if ok else 1


if __name__ == "__main__":
    if "--selftest" in sys.argv:
        sys.exit(_selftest())

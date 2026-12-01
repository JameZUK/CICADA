"""uirx — does the FRONT-PANEL (background-service) RX path DECRYPT?

Warning: this recipe must never run `dmr2 rx` on the listener, and that is its entire point. `dmr2 rx` is the CONSOLE
listen, and its prologue arms the RX crypto context itself (dmr_rx_crypto_arm). Running it would exercise the console
path and say nothing about the button. Here the RX is left to radio_rx_service(), the background path a boot-armed /
front-panel radio actually runs, so the only thing that can arm the crypto is the service's own arm edge, which is
what is measured (via=console is the A/B arm that does use the console listen).

Why: if aesfh_voice_rx_start() is reached only from the console listen, the service (which drives dmr_rx_tick()
directly) reaches the AES decrypt with a g_vrx that was never started: seed = NULL (a BORROWED pointer into BSS),
local_slot = 0, comfort_run = 0. AES then cannot work from the button while every console-driven bench figure looks
fine (R-U1).

Note: counters are since-boot on this path. dmr_drv_rx_run resets the per-listen counters (g_pk_*, g_fh_*) in its
prologue; radio_rx_service does NOT, because those resets belong to a LISTEN and the service has no listen boundary.
So every number this recipe reports is a DELTA of two `dmr2 stat` reads taken either side of the over (R-M1). A raw
total here would be a since-boot figure printed under a per-run heading.

ARMS:  arm=real   (default) both ends on the provisioned seed: kp should track the CONSOLE path.
       arm=wrong  RX seed clobbered -> kp MUST collapse to chance. Run it: a pass means nothing
                  without a control that can fail, and `hop seed` also exercises the borrowed-
                  pointer reasoning (g_hseed is an ARRAY written in place, so g_vrx.seed stays
                  valid and the next build_session re-derives). The stored seed is restored after.

Keys the TX encrypted for `secs` (dummy load). Writes RAM state only: the fixed channel (`hop clear`, unless
prep=none), `voice enc on`, the test pattern / pattern check (both turned off after) and, for arm=wrong, the seed.
Exit 1 only when `dmr2 stat` does not report the service; the verdict line gives the result.

Args: [secs=14] [base=440000] [arm=real|wrong]
      [ctl=1]  the RX sends a control message (a time-sync request) and waits for the exchange to finish BEFORE
               the call: the field sequence that can leave the receiver PLAIN (encrypted voice played undecrypted).
               ctl=0 (default) is the control arm.
      [prep=none] configure nothing first (the pure boot-arm state)  [rearm=1] a 2 s console listen first
      [via=console] drive the listener by the console listen (the A/B)  [cap=1] dump the RX capture ring
      [swap=1] reverse the roles (does a failure follow the radio or the role?)
"""
import re
import benchctl as B

RX_REQUIRED = True
KEEP_TIMESYNC = True   # sends `rtc sync req` and needs the correction applied

KP      = re.compile(r"decrypt-correct:\s*kp_ok=(\d+)\s+of\s+(\d+)\s+sub-frames")
KPIR    = re.compile(r"kp-ber\s+ir=(\d+)")   # index-right = bytes 0-2 match = decrypt phase LOCKED (keystream cancelled)
DECRYPT = re.compile(r"decrypt:\s*matched=(\d+)\s+muted=(\d+)\s+of\s+(\d+)\s+synced=(\d+)\s+resyncs=(\d+)\s+desyncs=(\d+)")
SVC     = re.compile(r"svc-ticks=(\d+)\s+svc-state=(\S+)")
# The decrypt gate itself, as the firmware reports it. rx-crypt is g_arm_ctx.enc (what the ARMED
# receiver is actually doing); enc-cfg is g_enc_on (what was asked for). They can DISAGREE:
# g_arm_ctx.enc is written only by dmr_drv_enter(), so a setting changed after the arm does not reach
# the receiver. By ear a wrong key and no-decrypt-attempted are the same noise: this pair is the
# only thing that separates them.
CRYPT   = re.compile(r"rx-crypt=(AES|PLAIN)\b.*?enc-cfg=(on|off)")
RELAY   = re.compile(r"relayed=(\d+)")
# The delivery chain, so a VOID says WHERE it stopped instead of only THAT it stopped.
# slot-found -> the SCT frame-synced at all; cd-calls/cd-notready -> did the MCU get a CHAN_D read
# window (notready == the 15 ms HPI_RDY wait expiring); rx-delivered/decoded/reinjected -> the relay.
# sf_total==0 with relayed>0 means the transmitter aired an over the receive chain never handed up.
CHAIN   = {
    "slot_found":  re.compile(r"slot-found=(\d+)"),
    "cd_calls":    re.compile(r"cd-calls=(\d+)"),
    "cd_notready": re.compile(r"cd-notready=(\d+)"),
    "cd_nohdr":    re.compile(r"cd-nohdr=(\d+)"),
    "delivered":   re.compile(r"rx-delivered=(\d+)\s+rx-decoded="),
    "decoded":     re.compile(r"rx-decoded=(\d+)"),
    "reinjected":  re.compile(r"rx-reinjected=(\d+)"),
    "rssi_peak":   re.compile(r"rssi-peak=(\d+)"),
    "armed":       re.compile(r"armed=(\d+)"),
    "arm_ok":      re.compile(r"arm-ok=(\d+)"),
    "arm_miss":    re.compile(r"arm-miss=(\d+)"),
    "sct_silent":  re.compile(r"sct-silent=(\d+)"),
    "sq_peak":     re.compile(r"sq-peak=(\d+)"),
}
WRONG   = "deadbeef" * 8


def _stat(sid):
    return B.mon(sid, "dmr2 stat", read_secs=12) or ""


def _txpllwd(sid):
    """Read the TRANSMITTER's keyed-PLL state from `rf pllwd`, the ground-truth signal for
    whether the TX carrier locked this key. keyed = repairs made while KEYED; nocar = TX-keyed-with-no-
    carrier (the PLL unlocked while transmitting = an over nobody could decode); txpolls = polls from
    the TX loop (proves the keyed watchdog ran)."""
    o = B.mon(sid, "rf pllwd", read_secs=8) or ""
    def g(pat, d=0):
        m = re.search(pat, o); return int(m.group(1)) if m else d
    return {"reps": g(r"repairs=(\d+)"), "keyed": g(r"KEYED=(\d+)"),
            "nocar": g(r"NO CARRIER\s*=\s*(\d+)"), "txpolls": g(r"polls from the TX loop\s*=\s*(\d+)")}


def _nums(txt):
    """Pull the counters we compare. Absent -> None, so 'never printed' cannot read as zero."""
    out = {}
    m = KP.search(txt)
    if m:
        out["kp_ok"], out["kp_sf"] = int(m.group(1)), int(m.group(2))
    m = KPIR.search(txt)
    if m:
        out["kp_ir"] = int(m.group(1))
    m = DECRYPT.search(txt)
    if m:
        out["matched"], out["muted"], out["sf_total"] = int(m.group(1)), int(m.group(2)), int(m.group(3))
        out["synced"], out["resyncs"], out["desyncs"] = int(m.group(4)), int(m.group(5)), int(m.group(6))
    m = SVC.search(txt)
    if m:
        out["svc_ticks"], out["svc_state"] = int(m.group(1)), m.group(2)
    m = CRYPT.search(txt)
    if m:
        out["rx_crypt"], out["enc_cfg"] = m.group(1), m.group(2)
    for k, rx in CHAIN.items():
        m = rx.search(txt)
        if m:
            out[k] = int(m.group(1))
    return out


def _delta(a, b, k):
    if k not in a or k not in b:
        return None
    return b[k] - a[k]


def run(ctx, args):
    secs = min(int(args.get("secs", "14")), 20)
    base = args.get("base", "440000")
    arm  = args.get("arm", "real")
    prep = args.get("prep", "full")   # none = touch NOTHING first; test the pure boot-arm state
    rearm = args.get("rearm", "0")
    ctl = args.get("ctl", "0")           # 1 = a control over from the RX before the call (the field sequence)
    via  = args.get("via", "service")
    cap  = args.get("cap", "0") not in ("0", "no", "off")   # 1 = dump the RX rxcap ring as an artifact
                                                            # (rxcap_<over>.txt, replay_over format) for
                                                            # offline blind-acquire analysis
    swap = args.get("swap", "0") not in ("0", "no", "off")  # 1 = swap roles (RX-vs-TX isolation): the
                                                            # normal TX radio LISTENS and the normal RX radio
                                                            # TRANSMITS, so a residual failure that follows the
                                                            # RADIO (not the role) is distinguished from one
                                                            # that follows the role.
    tx_r = B.RX_ID if swap else B.TX_ID   # the transmitter this run
    rx_r = B.TX_ID if swap else B.RX_ID   # the listener under test (whose stat/rxcap we read)
    if swap:
        ctx.log("   swap=1: RX-vs-TX isolation — %s TRANSMITS, %s LISTENS (roles reversed)" % (tx_r, rx_r))
    if args.get("svcbus") is not None:   # the firmware knob `dmr2 svcbus` is retired
        ctx.log("   svcbus= is RETIRED: the RX service takes g_bus per tick; arg ignored")

    ctx.log("── FRONT-PANEL RX: the listener is driven by the BACKGROUND SERVICE, never `dmr2 rx` ──")
    ctx.log("   arm=%s  keydown=%ss  base=%s kHz  (AES, FH OFF -- the operator's scenario)" % (arm, secs, base))

    # AES without FH: fixed channel on both ends. `hop clear` is RAM-only and is what makes this the
    # no-FH arm; it is deliberate here rather than inherited.
    if prep == "none":
        ctx.log("   prep=none: NOTHING is configured first — the RX is left exactly as the boot arm left it")
    else:
        for sid in (tx_r, rx_r):
            B.mon(sid, "hop clear", read_secs=6)
            B.mon(sid, "rf freq %s" % base, read_secs=10)
            B.mon(sid, "voice enc on", read_secs=8)

    B.mon(tx_r, "hw txpat 5", read_secs=6)     # KNOWN plaintext PRE-crypt -> kp measures real decrypt
    B.mon(rx_r, "dmr2 patchk 1", read_secs=6)  # arm the L6 check on the listener

    # v3 is the only codec (no `codec=` provisioning). Roles are persisted by pairing, so nothing is re-set per run.

    if arm == "wrong":
        ctx.log("   CONTROL ARM: clobbering the RX seed -> kp MUST fall to chance")
        B.mon(rx_r, "hop seed %s" % WRONG, read_secs=8)

    if rearm == "1":
        # Force the ONE thing the console path does that the service does not: a DMR enter
        # IMMEDIATELY before listening. `dmr2 rx d2` enters, listens 2 s, then hands the radio back
        # to the service (was_armed hand-back). If the service hears the over AFTER this and not
        # before, the inherited arm state is the fault.
        ctx.log("   rearm=1: forcing a DMR enter via a 2 s console listen, then handing back")
        B.mon(rx_r, "dmr2 rx d2", read_secs=25, idle_gap=6.0)

    if ctl == "1":
        # The field sequence: the listener sends a CONTROL message first, as the time-sync slave does at every boot
        # and Auto Power every 2 min. A post-over re-arm that takes the data over's enc=0 context leaves the receiver
        # PLAIN, so the next encrypted call plays as ciphertext. ctl=0 is the control arm.
        ctx.log("   ctl=1: the RX sends a time-sync request (a control over) and the exchange is let finish first")
        B.mon(rx_r, "rtc sync req", read_secs=8)
        for _ in range(12):
            x = B.mon(rx_r, "ctl xch", read_secs=8) or ""
            if re.search(r"time-req\s+idle", x):
                break
        else:
            ctx.log("   ⚠ ctl=1: the time-sync request never went idle — the control over may still be in flight")
        ctx.log("   ctl=1: time-req %s" % ((re.search(r"time-req\s+(\S+)", x) or [None, "?"])[1]))

    # The service must actually own and be ticking the radio, or this measures nothing.
    pre_txt = _stat(rx_r)
    pre = _nums(pre_txt)
    # RAW, because chasing this with one regex at a time is slower than reading the page. The
    # instrument's own verdict is the weakest path; the bytes underneath it are the strongest (R-M4).
    io_p = ctx.artifact("rx_stat_pre.txt")
    open(io_p, "w").write(pre_txt)
    ctx.log("   --- RX `dmr2 stat` (raw, pre) ---")
    for _l in pre_txt.splitlines():
        if _l.strip():
            ctx.log("     | " + _l.rstrip()[:150])
    ctx.log("   --- end raw ---")
    ctx.log("   RX svc-ticks=%s svc-state=%s" % (pre.get("svc_ticks"), pre.get("svc_state")))
    if "svc_ticks" not in pre:
        ctx.log("   ⇒ VOID: `dmr2 stat` did not report the service at all")
        return 1
    ctx.log("   RX rx-crypt=%s (the ARMED receiver)  enc-cfg=%s (what was asked for)"
            % (pre.get("rx_crypt"), pre.get("enc_cfg")))
    if pre.get("rx_crypt") == "PLAIN" and pre.get("enc_cfg") == "on":
        ctx.log("   ⛔ THE ARMED RECEIVER IS IN PLAIN WHILE ENCRYPTION IS ENABLED.")
        ctx.log("      g_arm_ctx.enc is written ONLY by dmr_drv_enter(); nothing re-arms when the")
        ctx.log("      setting changes. So the receiver never ATTEMPTS a decrypt, which by ear is")
        ctx.log("      indistinguishable from a wrong key. TX is unaffected (PTT builds a fresh ctx")
        ctx.log("      per press), which is exactly the reported 'encrypted sound, not decrypted'.")
    if pre.get("svc_state") not in ("ran", "0"):
        ctx.log("   ⚠ service is not running the RX loop (svc-state=%s). A console command may own the "
                "radio, or the mode is not armed. This run cannot measure the front-panel path."
                % pre.get("svc_state"))

    # ── the over. TX keys; the RX is NOT given a console command for its duration. ──
    box = {}
    if via == "console":
        # The A/B: identical recipe, identical stat pages, ONE difference: the listener is driven by the CONSOLE
        # listen instead of the background service. Whatever differs between the two raw `dmr2 stat` dumps IS the
        # defect. Started first so it is already listening when the TX keys.
        import threading
        def _rx():
            box["rx"] = B.mon(rx_r, "dmr2 rx d%d" % (secs + 6), read_secs=secs + 30, idle_gap=8.0) or ""
        t = threading.Thread(target=_rx); t.start()
        ctx.log("   via=console: the CONSOLE listen is driving the RX (the A/B against the service)")
    if cap:
        # arm the RX raw-capture ring BEFORE the over so it records from the acquisition head
        B.mon(rx_r, "dmr2 rxcap 1", read_secs=6)
        ctx.log("   cap=1: RX rxcap ring armed — will dump the over for offline blind-acquire analysis")
    txp_pre = _txpllwd(tx_r) if cap else None   # TX keyed-PLL state before this key
    ctx.log("   TX keying %ss ENCRYPTED (dummy load)..." % secs)
    tx = B.mon(tx_r, "dmr2 tx d%d" % secs, read_secs=secs + 30, idle_gap=8.0) or ""
    if via == "console":
        t.join()
        # the console listen's OWN summary carries the per-listen SCT-field census (sctcmd/ctl-other/76(dmr-flc)/
        # ctl-other fids) that `dmr2 stat` does NOT print; dmr_drv_rx_run emits it at listen end. Save it so the
        # embedded-LC delivery cadence (0x76 DMR_FLC per-superframe vs a handful) is readable.
        open(ctx.artifact("rx_listen.txt"), "w").write(box.get("rx", ""))
        ctx.log("   via=console: wrote listen summary to artifact rx_listen.txt")
    m = RELAY.search(tx)
    relayed = int(m.group(1)) if m else None
    ctx.log("   TX relayed=%s" % relayed)
    if txp_pre is not None:
        txp = _txpllwd(tx_r)
        ctx.log("   TX(%s) rf-pllwd DELTA this key: repairs+%d keyed+%d NO-CARRIER+%d tx-loop-polls+%d"
                % (tx_r, txp["reps"] - txp_pre["reps"], txp["keyed"] - txp_pre["keyed"],
                   txp["nocar"] - txp_pre["nocar"], txp["txpolls"] - txp_pre["txpolls"]))

    if cap:
        # dump the ring (RXCAP session header + hex sub-frames = replay_over's input format). Read long:
        # 256 sub-frames is ~4.6 KB of text. Then disarm so it does not keep filling.
        dump = B.mon(rx_r, "dmr2 rxcap dump", read_secs=20, idle_gap=6.0) or ""
        B.mon(rx_r, "dmr2 rxcap 0", read_secs=6)
        cap_lines = [l for l in dump.splitlines() if l.startswith("RXCAP")]
        open(ctx.artifact("rxcap.txt"), "w").write("\n".join(cap_lines) + "\n")
        ctx.log("   cap: wrote %d RXCAP lines to artifact rxcap.txt" % len(cap_lines))

    post_txt = _stat(rx_r)
    post = _nums(post_txt)
    open(ctx.artifact("rx_stat_post.txt"), "w").write(post_txt)
    ctx.log("   --- RX `dmr2 stat` (raw, POST) ---")
    for _l in post_txt.splitlines():
        if _l.strip():
            ctx.log("     | " + _l.rstrip()[:150])
    ctx.log("   --- end raw ---")

    # ── DELTAS ONLY (see the banner) ──
    d_ticks = _delta(pre, post, "svc_ticks")
    # kp_* are boot-monotonic (reset only at boot). The firmware suppresses the `decrypt-correct:` line
    # while kp_sf==0, so on a FRESHLY-FLASHED radio the counter is ABSENT from the PRE stat — which is a
    # true 0, not "unknown". Treat absent-in-pre / present-in-post as a 0 baseline so a cold radio still
    # yields a clean per-over delta (without this, a first run after a flash VOIDs the kp metric).
    def _kpdelta(k):
        if k in post and k not in pre:
            return post[k]
        return _delta(pre, post, k)
    d_kp_ok, d_kp_sf = _kpdelta("kp_ok"), _kpdelta("kp_sf")
    d_match, d_mute, d_tot = (_delta(pre, post, "matched"), _delta(pre, post, "muted"),
                              _delta(pre, post, "sf_total"))
    d_desync = _delta(pre, post, "desyncs")

    ctx.log("── RESULT (all DELTAS across the over) ──")
    ctx.log("   svc-ticks +%s   (0 => the service never ran; the run is VOID)" % d_ticks)
    if d_kp_sf:
        pct = 100.0 * d_kp_ok / d_kp_sf
        ctx.log("   kp_ok %s of %s sub-frames = %.1f%%  (chance ~0.4%% per byte)" % (d_kp_ok, d_kp_sf, pct))
        # ── DECOMPOSED (kp_ok headline is diluted: kp_sf counts SCT filler/comfort/head-tail frames that
        #    were never encrypted voice). ir = bytes0-2 match = decrypt phase LOCKED (keystream cancelled).
        #    So: ir/kp_sf = how much of the delivered stream is real phase-locked voice; kp_ok/ir = of that
        #    locked voice, how much is byte-PERFECT (the residual is ordinary channel bit-error on b3/b4,
        #    NOT the cipher). On a clean channel with instant lock both -> ~100%. ──
        d_ir = _kpdelta("kp_ir")
        if d_ir:
            ir_rate = 100.0 * d_ir / d_kp_sf          # phase-locked voice as a fraction of delivered
            fidelity = 100.0 * d_kp_ok / d_ir         # of locked voice, fraction byte-perfect
            ctx.log("   ├ decode-locked %s of %s delivered = %.1f%% (rest = SCT filler/comfort/head-tail, never our voice)"
                    % (d_ir, d_kp_sf, ir_rate))
            ctx.log("   └ locked FIDELITY kp_ok/ir = %s/%s = %.1f%%  ← decrypt correctness on real voice (vs 0.4%% control)"
                    % (d_kp_ok, d_ir, fidelity))
    else:
        ctx.log("   kp: no sub-frames checked this over (kp_sf delta=%s) -- nothing was delivered, or "
                "patchk/txpat was not armed" % d_kp_sf)
        pct = None
    ctx.log("   decrypt: matched +%s  muted +%s  of +%s   desyncs +%s" % (d_match, d_mute, d_tot, d_desync))
    ctx.log("   chain:   " + "  ".join("%s+%s" % (k, _delta(pre, post, k)) for k in
            ("slot_found", "cd_calls", "cd_notready", "cd_nohdr", "delivered", "decoded", "reinjected")))
    ctx.log("   arm:     armed=%s  arm-ok=%s  arm-miss=%s  sct-silent=%s"
            % (post.get("armed"), post.get("arm_ok"), post.get("arm_miss"), post.get("sct_silent")))
    ctx.log("   rf:      rssi-peak %s->%s   sq-peak %s->%s"
            % (pre.get("rssi_peak"), post.get("rssi_peak"), pre.get("sq_peak"), post.get("sq_peak")))
    # name WHERE the chain stopped, so a VOID is a direction and not just an absence
    if d_tot == 0:
        sf = _delta(pre, post, "slot_found") or 0
        dl = _delta(pre, post, "delivered") or 0
        if sf == 0:
            ctx.log("   ⇒ the SCT never FRAME-SYNCED on the service path (slot-found +0) — the receiver")
            ctx.log("     never saw a DMR burst it could lock to. Not a crypto question at all.")
        elif dl == 0:
            ctx.log("   ⇒ frame-synced but NOTHING was DELIVERED to the MCU (rx-delivered +0) — the")
            ctx.log("     CHAN_D read window never produced a burst. Check cd-notready.")
        else:
            ctx.log("   ⇒ delivered but the decrypt was never FED (sf_total +0) — the relay reached the")
            ctx.log("     MCU and stopped before aesfh_voice_rx_frame.")

    verdict = "INCONCLUSIVE"
    if not d_ticks:
        verdict = "VOID (service never ticked)"
    elif pct is None:
        verdict = ("VOID (receiver armed PLAIN -- no decrypt attempted)"
                   if pre.get("rx_crypt") == "PLAIN" else "VOID (nothing delivered to check)")
    elif arm == "wrong":
        verdict = "CONTROL OK (collapsed to chance)" if pct < 5.0 else "CONTROL FAILED -- kp stayed high on a WRONG key"
    else:
        verdict = "DECRYPT ON THE FRONT-PANEL PATH" if pct > 20.0 else "STILL NOT DECRYPTING"
    ctx.log("   ⇒ %s" % verdict)

    # restore: the control arm must not leave the radio on a junk seed
    if arm == "wrong":
        B.mon(rx_r, "hop seed stored", read_secs=8)
    B.mon(tx_r, "hw txpat 0", read_secs=6)
    B.mon(rx_r, "dmr2 patchk 0", read_secs=6)

    ctx.record(rx_required=True, arm=arm, prep=prep, rearm=rearm, ctl=ctl, secs=secs, relayed=relayed, svc_ticks_delta=d_ticks,
               kp_ok=d_kp_ok, kp_sf=d_kp_sf, kp_pct=pct,
               rx_crypt=pre.get("rx_crypt"), enc_cfg=pre.get("enc_cfg"), matched=d_match, muted=d_mute,
               sf_total=d_tot, desyncs=d_desync, verdict=verdict)
    return 0

"""fhreboot — prove an FH-armed RX RE-JOINS an in-progress hop net ACROSS A LITERAL REBOOT.

fhrejoin shows an armed RX follows a hopping TX from cold. This closes what that proof leaves to equivalence: a
LITERAL reboot of the RX. A reboot adds exactly two facts over a fresh listen, and this MEASURES both:
  1. The RTC is BACKUP-DOMAIN and SURVIVES a soft reset (SYSRESETREQ / `.noinit`), so the rebooted radio
     keeps its net alignment. Proven directly: rtc ADVANCES across the reset (t1 >= t0, by ~the reboot
     duration) while `uptime` RESETS to ~0 — so it truly rebooted, not a console blip.
  2. The rebooted RX re-runs the cold-acquire path and FOLLOWS again: a full FH call after the reboot,
     NO hopclear, NO rtc re-align (the survived clock alone must carry the alignment).

Scope, and why the plan is re-set after the reboot: the runtime `hop range` is RAM and is cleared by the reboot; a
real deployment re-arms the plan from the persisted band plan (plan sync). To isolate RTC survival + re-acquire from
plan persistence, this RE-SETS the identical plan on the RX after the reboot but does NOT touch the RTC. So a PASS is
"given the plan, the survived clock re-joins"; arming the plan on boot is a separate question.

Writes the hop range on both radios and sets both RTCs to UTC; soft-resets the RX once. Keys the PA (encrypted/FH:
dummy load). PASS (exit 0) = the RTC survived, the uptime reset, and the RX delivered with hops>0 and nolock=0.

Args: secs=18 (TX hold; > 8 s dwell)  base=440000 (kHz)  step=25000 (Hz)  n=6  enc=1  rxpad=14
"""
import os, re, sys, threading, time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import benchctl as B

RX_REQUIRED = True

RTC     = re.compile(r"rtc\s*=\s*(\d+)\.(\d+)")
UPTIME  = re.compile(r"(\d+)\s*s")            # `uptime` prints "<n> s(econds) since boot"
HOPLINE = re.compile(r"hop\s+(LIST|RANGE)\s+N=(\d+)")
DELIV   = re.compile(r"rx-delivered=(\d+)\s+rx-decoded=(\d+)")
HOPS    = re.compile(r"hops=(\d+)")
NOLOCK  = re.compile(r"nolock=(\d+)\s+of\s+(\d+)")


def _grp(rx, s, n=1, d=-1):
    m = rx.search(s or "")
    return int(m.group(n)) if m else d


def _rtc_s(sid):
    m = RTC.search(B.mon(sid, "rtc", read_secs=6) or "")
    return int(m.group(1)) if m else -1


def _uptime_s(sid):
    m = UPTIME.search(B.mon(sid, "uptime", read_secs=6) or "")
    return int(m.group(1)) if m else -1


def _set_plan(sid, base, step, n, ctx):
    r = B.mon(sid, "hop range %s %s %s" % (base, step, n), read_secs=8) or ""
    h = B.mon(sid, "hop", read_secs=6) or ""
    m = HOPLINE.search(h)
    ctx.log("  %s hop: %s N=%s" % (sid, m.group(1) if m else "?", m.group(2) if m else "?"))
    return (m.group(1) if m else "?"), (int(m.group(2)) if m else 0)


def run(ctx, args):
    secs   = min(int(args.get("secs", "18")), 20)
    base   = args.get("base", "440000")
    step   = args.get("step", "25000")
    n      = args.get("n", "6")
    enc    = args.get("enc", "1")
    rxpad  = int(args.get("rxpad", "14"))

    # ── seeds must match, else different keys and the premise is void
    seeds = {}
    for sid in (B.TX_ID, B.RX_ID):
        import _common as C                       # the one seed check-value reader
        seeds[sid] = C.seed_id(B.mon(sid, "cfg show", read_secs=8))
        ctx.log("  %s seed=%s" % (sid, seeds[sid]))
    if None in seeds.values() or len(set(seeds.values())) != 1:
        ctx.log("  ⛔ seeds missing or differ — ABORT (run provision).")
        return 1
    ctx.log("  seeds MATCH.")

    # ── identical plan on both, and align the RTCs
    ctx.log("── set IDENTICAL hop range %s kHz +%s Hz x%s on both, align RTC ──" % (base, step, n))
    for sid in (B.TX_ID, B.RX_ID):
        _set_plan(sid, base, step, n, ctx)
    for sid in (B.TX_ID, B.RX_ID):
        B.rtc_set_utc(sid)          # real UTC on both, so no dummy clock is left behind after the run

    # ── (1) REBOOT the RX and PROVE the RTC survived while uptime reset ──────────────────────────────
    t0 = _rtc_s(B.RX_ID); u0 = _uptime_s(B.RX_ID)
    ctx.log("")
    ctx.log("── REBOOT the RX (soft reset) — RTC must survive, uptime must reset ──")
    ctx.log("  RX before reset: rtc=%s s  uptime=%s s" % (t0, u0))
    try:
        r = B.mon(B.RX_ID, "reset", read_secs=4)
        ctx.log("  RX `reset` -> %s" % (" ".join((r or "").split())[:60] or "(port dropped, expected)"))
    except Exception as e:
        ctx.log("  RX `reset` issued (console dropped, expected): %s" % e)

    # wait for re-enumeration (a rebooting radio disappears then reappears; catch the window)
    port = None
    t_wait = time.time()
    while time.time() - t_wait < 120:
        time.sleep(1.0)
        port = B.resolve(B.RX_ID)
        if port is not None:
            break
    if port is None:
        ctx.log("  ⛔ RX did not re-enumerate within 120 s after reset — ABORT.")
        return 1
    ctx.log("  RX re-enumerated after %.0f s -> %s" % (time.time() - t_wait, port))
    time.sleep(3.0)   # let the REPL settle after the boot banner

    t1 = _rtc_s(B.RX_ID); u1 = _uptime_s(B.RX_ID)
    ctx.log("  RX after reset:  rtc=%s s  uptime=%s s" % (t1, u1))
    dt = (t1 - t0) if (t0 >= 0 and t1 >= 0) else -1
    rtc_survived = (t0 >= 0 and t1 >= 0 and t1 >= t0 and dt < 120)   # advanced, not zeroed, by ~reboot time
    rebooted     = (u1 >= 0 and (u0 < 0 or u1 < u0) and u1 < 60)     # uptime reset to a small value
    ctx.log("  ⇒ RTC survived=%s (Δ=%ss across the reboot)   uptime reset=%s (%ss -> %ss)"
            % (rtc_survived, dt, rebooted, u0, u1))

    # ── re-arm the identical plan on the RX (RAM cleared by the reboot); DO NOT touch the RTC ──
    ctx.log("  re-arm RX plan (RAM lost on reboot; RTC left as-survived):")
    _set_plan(B.RX_ID, base, step, n, ctx)
    # re-confirm the survived RX clock still agrees with the (free-running) TX clock
    skew = abs(_rtc_s(B.TX_ID) - _rtc_s(B.RX_ID))
    ctx.log("  RTC skew after reboot = %d s (need < 8 s dwell; %s)" % (skew, "OK" if skew < 8 else "TOO HIGH"))

    # ── (2) FH call AFTER the reboot — NO hopclear, NO rtc re-align: the rebooted RX must re-join ──
    rxwin = min(B.RX_LISTEN_MAX_S, secs + rxpad)
    box = {}
    def _rx():
        box["rx"] = B.mon(B.RX_ID, "dmr2 rx d%d" % rxwin, read_secs=rxwin + 20, idle_gap=8.0) or ""
    ctx.log("")
    ctx.log("── FH voice call (enc=%s) AFTER the reboot, NO hopclear ──" % enc)
    ctx.log("  ⚠ KEYS THE PA (enc/FH → dummy load)")
    if enc == "1":
        B.mon(B.TX_ID, "voice enc on", read_secs=6); B.mon(B.RX_ID, "voice enc on", read_secs=6)
    th = threading.Thread(target=_rx, daemon=True); th.start()
    time.sleep(5.0)
    box["tx"] = B.mon(B.TX_ID, "dmr2 tx d%d" % secs, read_secs=secs + 30, idle_gap=3.0) or ""
    th.join(timeout=rxwin + 30)

    tx = box.get("tx", ""); rx = box.get("rx", "")
    st = B.mon(B.RX_ID, "dmr2 stat", read_secs=20) or ""
    txm = re.search(r"delivered=(\d+)\s+relayed=(\d+)\s+keyed=(\d+)ms", tx)
    ctx.log("  TX: %s" % (("delivered=%s relayed=%s keyed=%sms" % txm.groups()) if txm else "(no epilogue)"))
    dv = DELIV.search(st) or DELIV.search(rx)
    rxd = int(dv.group(1)) if dv else 0
    tx_hops = _grp(HOPS, tx, 1, 0); rx_hops = _grp(HOPS, rx, 1, 0)
    nl = NOLOCK.search(rx); rx_nolock = int(nl.group(1)) if nl else -1
    lockstep = "LOCKSTEP HELD" in rx
    ctx.log("  RX delivered=%d  TX hops=%d  RX hops=%d  RX PLL nolock=%s  lockstep=%s"
            % (rxd, tx_hops, rx_hops, rx_nolock, lockstep))

    rejoined = (rxd > 0) and (rx_hops > 0) and (rx_nolock == 0) and (skew < 8)
    ok = rtc_survived and rebooted and rejoined
    ctx.log("")
    ctx.log("  ⇒ %s — reboot rejoin: RTC survived=%s, rebooted=%s, re-joined=%s "
            "(delivered=%d, RX hops=%d, nolock=%s, lockstep=%s)."
            % ("PASS" if ok else "CHECK", rtc_survived, rebooted, rejoined,
               rxd, rx_hops, rx_nolock, lockstep))
    ctx.record(kind="fhreboot", relayed=(txm and int(txm.group(2))) or 0,
               sub_frames=rxd, rx_answered=(rxd > 0))
    return 0 if ok else 1

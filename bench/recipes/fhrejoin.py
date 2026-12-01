"""fhrejoin — prove an FH-armed RX FOLLOWS an FH-armed TX from COLD, with NO hopclear.

Why: a saved hop plan auto-arms on every flash/power-cycle, and an armed RX that cannot acquire a hopping TX leaves
`hopclear` (RAM, undone by the next power-cycle) as the only mitigation. The cold-acquisition path: fh_hop_tick lands
LOCKED on a possibly-distant channel when COLD (full re-cal via hop_tune, not the cal-free rf_hop_fast); a fresh RX
arm starts on the net's CURRENT time-locked channel; and a handback re-hops promptly (g_fh_last_ctr reset). This
recipe proves the RX follows WITHOUT hopclear.

Two radios are on the SAME sequence only with the SAME seed (provisioned), the SAME hop plan, and
agreeing RTCs (channel = f(seed, RTC, plan)). So this sets an IDENTICAL `hop range` on both and ALIGNS
their RTCs (the channel would otherwise differ even with a shared seed: auto-armed plans can differ, N=6 vs
N=8, and free-running clocks drift), then runs an FH voice call and asserts the RX delivered with NO
hopclear and PLL nolock=0 (the cal-safe cold hop landed locked). control=1 skews the RX clock past the dwell:
the negative control, which must NOT deliver.

Keys the PA (encrypted/FH: dummy load). Writes RAM hop plans and the RTCs (restored to UTC at teardown).

A call MUCH longer than the 8 s dwell is used on purpose: it forces ≥2 MID-CALL hops, so "following"
is unambiguous — if the RX did NOT follow, delivery would collapse after the first hop; if it did,
delivered stays high AND the RX's own FH block shows hops>0 with PLL nolock=0. (The RX FH block is
printed only when g_fh_hops>0, so an absent block == 0 hops == the RX never hopped.)

Args: secs=18 (TX hold; > dwell so mid-call hops occur; max 60)  base=440000 (kHz)  step=25000 (Hz)  n=6  enc=1  rxpad=14
      control=1 (the skewed-clock negative control)
      late=<s> a LATE JOINER: the RX clock starts skewed past the dwell (deaf to the over, like the control), the
           TX keys, and only `late` s INTO the over is the RX clock put right and its listen started, so the RX must
           FIND an over already in progress (Between overs: the dual-watch search). Use a plan with >=2 channels per
           band, else a wrong clock still picks the same channels. Logs acquire=<ms> from the clock fix.
      keys=<N> gap=<s> a KEY STRESS: no listen; the TX radio keys N short overs (secs each, max 15) with
           `gap` s idle between them (Between overs: the TX searches in the gaps), logging relayed= per key. Stops
           at the first relayed=0 (the SCT-death signature) so the key-armed `sct tape key` holds THAT arm.
      txoff=1 (needs hackrf=1) the TX is NEVER keyed: the RX listens and hops, the HackRF records the window. Any
           burst on air is an un-keyed radio radiating (e.g. 11 bursts on the RECEIVER's own channels at the head of
           each dwell, once in 6 controls). Run it with control=1 so the RX trail differs from the TX's idle trail.
           Verdict AIR-ONLY: bursts / distinct channels and which radio's trail they sit on; never a follow verdict.
           Refused with keys=/late=/reply= (each keys a radio); VOID if either radio's `hw txlast` seq moved
           across the window (a background time-sync over, which KEEP_TIMESYNC leaves running, radiates on the same air).
      txapc=<level> cap the TX's APC for the run through the ONE helper (_common.txapc_cap: vlow|low|mid|high|turbo =
           that radio's CALIBRATED level, `link`, or raw hex), restored after. Default: none (the radio's own power).
           The skew control at vlow asks whether the off-channel delivery is a close-range bench effect.
      hackrf=1 watch the TX ON AIR with the HackRF (independent of both radios): which channel every burst
           of the over really used (burst_timing.py channel mode over hacknch channels of hackstep Hz from hackbase kHz,
           default 440000/25000/32), logged as runs "kHz x bursts". The radios' trails are what they ASKED for; this
           is what the synthesiser DID. Keep secs <= 20 (4 Msps IQ).
           hackpower=1 also run tools/iqpower.py on that capture: the in-band power of what was aired on hackbase
           (on-time, median on-power, clip %). With hacknch=1 hackbase=145500 and a two-band plan vs a 145500-only plan
           at the same gain, it answers whether the leg re-banded MID-CALL radiates the power a plain VHF key does.
           hlna=/hvga= set the HackRF gain (default the per-radio decode gain); a power reading needs clip_pct 0.
      reply=<s> a REPLY: as soon as the call's listen ends, the RX radio keys a <s>-second over back and the TX
           radio (the original sender) listens for it. rxpad is cut so the RX's listen ends ~1 s after the un-key;
           the measured un-key -> reply gap is logged (Between overs holds an over's band FHB_HANG_MS = 2.2 s, so a
           gap past that exercises the search instead). Logs the sender's delivered= and acquire=.
      plan='<cmd>;<cmd>…' set the plan with these console commands on BOTH radios INSTEAD of `hop range`,
           e.g. a two-band plan: plan='plan clear;plan add 440000 25000 1;plan add 145500 25000 1'. The cross-band
           counters each radio prints ("FH cross-band:" / "FH band:") are logged.
"""
import os, re, sys, threading, time
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import benchctl as B

RX_REQUIRED = True
KEEP_TIMESYNC = True   # aligns the clocks over the air (align_time_ota): corrections must apply

RTC     = re.compile(r"rtc\s*=\s*(\d+)\.(\d+)")
HOPLINE = re.compile(r"hop\s+(LIST|RANGE)\s+N=(\d+)")
DELIV   = re.compile(r"rx-delivered=(\d+)\s+rx-decoded=(\d+)")
HOPS    = re.compile(r"hops=(\d+)")
NOLOCK  = re.compile(r"nolock=(\d+)\s+of\s+(\d+)")


def _grp(rx, s, n=1, d=-1):
    m = rx.search(s or "")
    return int(m.group(n)) if m else d


def txoff_keyed(seq0, seq1, ids):
    """Which radios keyed between two `hw txlast` seq reads -> ["<id> seq a->b", ...]. An UNREAD seq on either side
    is reported too (it cannot witness "nothing keyed"). Empty = the window is a clean un-keyed one."""
    out = []
    for sid in ids:
        a, b = seq0.get(sid), seq1.get(sid)
        if a is None or b is None:
            out.append("%s seq unread (%s->%s)" % (sid, a, b))
        elif b != a:
            out.append("%s seq %d->%d" % (sid, a, b))
    return out


def run(ctx, args):
    apc = args.get("txapc", "")
    if apc:
        import _common as C
        ok_, applied = C.txapc_cap(ctx, apc, B.TX_ID)
        if not ok_:
            ctx.log("  ⛔ txapc=%s did not apply — ABORT (the power would be unknown)." % apc)
            return 1
    try:
        return _run(ctx, args)
    finally:
        if apc:
            import _common as C; C.txapc_restore(ctx, B.TX_ID)   # the ONE restore (echo-checked)


def _run(ctx, args):
    secs   = min(int(args.get("secs", "18")), 60)   # > 8 s dwell → forces mid-call hops; ≤60 s keeps it a short over
    plan   = args.get("plan", "")                   # ';'-separated plan commands (replaces `hop range`)
    base   = args.get("base", "440000")
    step   = args.get("step", "25000")
    n      = args.get("n", "6")
    enc    = args.get("enc", "1")
    rxpad  = int(args.get("rxpad", "14"))
    # control=1 → the FAILING arm (R-P3): same seed + same plan, but the RX RTC is
    # SKEWED past the dwell so it computes a different time-locked channel and CANNOT follow. If the RX
    # still delivered in lockstep with the clocks disagreeing, the "PASS" arm would be measuring
    # something other than the shared-clock follow — this proves it is not.
    control = args.get("control", "0")
    txoff   = args.get("txoff", "0") not in ("0", "")       # the TX is never keyed (see Args)
    if txoff and args.get("hackrf", "0") in ("0", ""):
        ctx.log("  ⛔ txoff=1 needs hackrf=1 — an un-keyed window with no air capture measures nothing. ABORT.")
        return 1
    late    = int(args.get("late", "0"))           # s into the over before the RX clock is put right
    reply   = min(int(args.get("reply", "0")), 30)  # s of reply over from the RX radio after the call
    keys    = min(int(args.get("keys", "0")), 40)   # key stress (see Args)
    kgap    = int(args.get("gap", "4"))
    if txoff and (keys or late or reply):
        # txoff promises the TX is NEVER keyed, and these three key it (keys= runs its key stress and its own verdict,
        # late= keys `dmr2 tx` in its own branch and then reaches the txoff verdict "TX never keyed"): refused.
        ctx.log("  ⛔ txoff=1 cannot combine with keys=/late=/reply= — each of them keys a radio. ABORT.")
        return 1
    if reply:
        rxpad = 6                                   # listen starts 5 s before the key -> ends ~1 s after the un-key
    ids    = [B.TX_ID, B.RX_ID]

    # seeds must match — else different keys, and the whole premise is void
    seeds = {}
    for sid in ids:
        import _common as C                       # the ONE seed check-value reader
        seeds[sid] = C.seed_id(B.mon(sid, "cfg show", read_secs=8))
        ctx.log("  %s seed=%s" % (sid, seeds[sid]))
    if None in [s if s else None for s in seeds.values()] or len(set(seeds.values())) != 1:
        ctx.log("  ⛔ seeds missing or differ — ABORT (run provision).")
        return 1
    ctx.log("  seeds MATCH.")

    # ── identical hop plan on BOTH (the auto-armed plans differ; a shared sequence needs a shared set)
    cmds = [c.strip() for c in plan.split(";") if c.strip()] if plan else ["hop range %s %s %s" % (base, step, n)]
    ctx.log("── set an IDENTICAL hop plan on both: %s ──" % " ; ".join(cmds))
    for sid in ids:
        for c in cmds:
            r = B.mon(sid, c, read_secs=8) or ""
            ctx.log("  %s %s -> %s" % (sid, c, " ".join(r.split())[:90] or "(no reply)"))
        h = B.mon(sid, "hop", read_secs=6) or ""
        m = HOPLINE.search(h)
        ctx.log("  %s hop: %s N=%s" % (sid, m.group(1) if m else "?", m.group(2) if m else "?"))
    import _common as C
    if not C.link_check(ctx, B.TX_ID):           # run()'s txapc=link cap was looked up before the plan above was set
        ctx.log("  ⛔ txapc=link is not measured for this hop plan — ABORT (pass a calibrated level, txapc=vlow).")
        return 1

    # ── align RTCs on REAL UTC (free-running LSE/LSI drift, no stratum on bench), then MEASURE the residual skew.
    # Never a dummy epoch; the control's skew is undone at teardown (benchctl.restore_utc).
    # The control skew is 36, NOT 32: 32 s is exactly 4 dwells, so RX dwell k lines up with TX dwell k-4 and every chance
    # schedule collision S(k) == S(k-4) (p = 1/N per dwell, an HMAC mod N) overlaps a WHOLE TX dwell (~130 frames, right on
    # the max(50, relayed/4) bar). Half a dwell off, a collision overlaps ~4 s.
    # Note: that is variance only, not the cause of a failing control: one delivered 498 of 502 frames, a full dwell of
    # them on a channel the TX never used, which is not a collision. 36 s halves each chance overlap while doubling how
    # many there are (the expected chance delivery, ~relayed/N, is unchanged). That failing control is an open question.
    DWELL_S = 8              # firmware FH_DWELL_S (mode_dmr.inc.c); checked against the reported dwell= after the run
    SKEW_S = DWELL_S * 4 + DWELL_S // 2   # DECIMAL seconds, > dwell and half a dwell off a multiple of it
    for sid in ids:
        B.rtc_set_utc(sid, SKEW_S if ((control == "1" or late) and sid == B.RX_ID) else 0)
    if control != "1" and not late:
        # Align the way the product does: over the air from the master, not to the host's UTC alone. rtc_set_utc lands
        # at the host second + the command latency, and a remote RX behind SSH can end 2 s ahead, losing 2 s of every
        # 8 s dwell in Live (610 delivered vs ~1000). The time-sync policy steps after TS_CONFIRM agreeing estimates,
        # so ask a few times.
        import _common as C
        C.align_time_ota(ctx)
    if late:
        ctx.log("  LATE JOINER: RX RTC skewed +%d s until %d s into the over, then put right." % (SKEW_S, late))
    if control == "1":
        ctx.log("  ⚠ CONTROL: RX RTC skewed +%d s (> dwell) — the RX must FAIL to follow." % SKEW_S)
    rr = {}; t_rr = time.time()
    for sid in ids:
        m = RTC.search(B.mon(sid, "rtc", read_secs=6) or "")
        rr[sid] = (int(m.group(1)) if m else -1)
        ctx.log("  %s rtc=%s s" % (sid, rr[sid]))
    skew = abs(rr[B.TX_ID] - rr[B.RX_ID]) if -1 not in rr.values() else 999
    ctx.log("  RTC skew = %d s (need < 8 s dwell; %s)" % (skew, "OK" if skew < 8 else "TOO HIGH"))

    # ── the call — NO hopclear. The RX must follow the hopping TX from cold. ──
    rxwin = min(B.RX_LISTEN_MAX_S, secs + rxpad)
    box = {}
    def _rx():
        box["rx"] = B.mon(B.RX_ID, "dmr2 rx d%d" % rxwin, read_secs=rxwin + 20, idle_gap=8.0) or ""
    ctx.log("")
    ctx.log("── FH voice call (enc=%s), NO hopclear: RX must ACQUIRE the hopping TX from cold ──" % enc)
    ctx.log("  ⚠ KEYS THE PA (enc/FH → dummy load)")
    if enc == "1":
        B.mon(B.TX_ID, "voice enc on", read_secs=6); B.mon(B.RX_ID, "voice enc on", read_secs=6)
    if keys:
        ksecs = min(secs, 15); dead = 0
        for k in range(1, keys + 1):
            o = B.mon(B.TX_ID, "dmr2 tx d%d" % ksecs, read_secs=ksecs + 30, idle_gap=3.0) or ""
            m = re.search(r"delivered=(\d+)\s+relayed=(\d+)", o)
            rl = int(m.group(2)) if m else -1
            ctx.log("  key %d/%d: relayed=%s" % (k, keys, rl))
            ctx.record(kind="fhrejoin_key", relayed=max(rl, 0), sub_frames=0, rx_answered=False)
            if rl <= 0:
                dead = k; ctx.log("  ⛔ key %d relayed=%s — the SCT-death signature; stopping (tape holds this arm)" % (k, rl)); break
            time.sleep(float(kgap))
        ctx.log("  ⇒ KEYS %s — %d key(s)%s" % ("FAIL" if dead else "PASS", dead or keys,
                                               (", first relayed=0 at key %d" % dead) if dead else ", all relayed"))
        return 1 if dead else 0
    if late:
        rxwin = min(B.RX_LISTEN_MAX_S, max(5, secs - late) + rxpad)
        def _tx():
            box["tx"] = B.mon(B.TX_ID, "dmr2 tx d%d" % secs, read_secs=secs + 30, idle_gap=3.0) or ""
        tt = threading.Thread(target=_tx, daemon=True); tt.start()
        time.sleep(float(late))
        B.rtc_set_utc(B.RX_ID, 0)                                   # the RX joins NOW, mid-over
        m = RTC.search(B.mon(B.RX_ID, "rtc", read_secs=6) or ""); rr[B.RX_ID] = int(m.group(1)) if m else -1
        skew = (abs(rr[B.RX_ID] - rr[B.TX_ID] - int(round(time.time() - t_rr)))   # TX's clock read before the key
                if -1 not in rr.values() else 999)
        ctx.log("  RX clock put right %d s into the over; listening %d s" % (late, rxwin))
        _rx()
        tt.join(timeout=secs + 40)
    else:
        if txoff:
            # the witness that NOTHING keyed: both radios' `hw txlast` seq (it advances at every un-key, control and
            # data bursts included) read before the listen starts and after it ends, never during (a second connection on
            # the RX's port while `dmr2 rx` holds it). KEEP_TIMESYNC leaves background sync running, and its overs radiate.
            import _common as C
            box["seq0"] = {sid: C.txlast_seq(sid) for sid in ids}
        th = threading.Thread(target=_rx, daemon=True); th.start()
        time.sleep(5.0)
        _hcap = None
        if args.get("hackrf", "0") not in ("0", ""):                 # the air, not the radios' trails
            import subprocess as _sp, benchlib as BL
            _rate, _ifo = 4000000, 250000
            _hb = int(args.get("hackbase", "440000")); _hs = int(args.get("hackstep", "25000")); _hn = int(args.get("hacknch", "32"))
            _iq = ctx.artifact("tx_air.iq"); _lna, _vga = BL.gain_for(B.TX_ID); _lo = _hb * 1000 - _ifo
            # hlna=/hvga= override the per-radio gain: a POWER reading needs clip_pct 0 (the per-radio gain, set for
            # decoding, can clip 28 % at VHF, and the meter then reads nothing)
            _lna = int(args.get("hlna", _lna)); _vga = int(args.get("hvga", _vga))
            ctx.log("  HackRF: LO %.3f MHz, %d x %d Hz channels from %d kHz, %d s" % (_lo / 1e6, _hn, _hs, _hb, secs + 3))
            import _common as C                       # (C is otherwise imported only on the align path)
            _hcap = C.hackrf_rx(ctx, ["toolbox", "run", "hackrf_transfer", "-r", _iq, "-f", str(_lo), "-s", str(_rate),
                               "-n", str(_rate * (secs + 3)), "-l", str(_lna), "-g", str(_vga), "-a", "0"], secs + 33,
                              cwd=B.HOME, stdout=_sp.PIPE, stderr=_sp.STDOUT)
            time.sleep(1.0)
        if txoff:
            ctx.log("  txoff=1: the TX is NOT keyed — %d s of air with both radios un-keyed" % secs)
            time.sleep(float(secs)); box["tx"] = ""
        else:
            box["tx"] = B.mon(B.TX_ID, "dmr2 tx d%d" % secs, read_secs=secs + 30, idle_gap=3.0) or ""
        if _hcap is not None:
            try: _hcap.wait(timeout=60)
            except Exception: ctx.procs.kill(_hcap)   # kills the process group and the in-container capture
            _r = _sp.run(["toolbox", "run", "python3", "burst_timing.py", _iq, "--rate", "4e6", "--ifo", str(_ifo),
                          "--channels", str(_hs), "--nch", str(_hn)],
                         cwd=B.HOME, capture_output=True, text=True, timeout=900)
            runs = []
            for _ln in (_r.stdout or "").splitlines():
                _p = _ln.split()
                if len(_p) >= 5 and _p[0] == "CH":
                    k = _hb + int(_p[3]) * _hs // 1000
                    if runs and runs[-1][0] == k: runs[-1][1] += 1
                    else: runs.append([k, 1])
            ctx.log("  AIR bursts=%d distinct-channels=%d runs: %s" % (sum(n for _, n in runs), len(set(k for k, _ in runs)),
                    " ".join("%dx%d" % (k, n) for k, n in runs)[:600]))
            if not runs: ctx.log("  AIR (no bursts) " + " ".join(((_r.stdout or "") + (_r.stderr or "")).split())[:200])
            box["air"] = runs
            if args.get("hackpower", "0") not in ("0", ""):
                # the same capture through the ONE power meter (tools/iqpower.py): the in-band power of what the TX
                # aired on hackbase. Run a cross-band plan and a hackbase-only plan at the same HackRF gain and compare
                # on_db_med (relative; like with like). clip_pct must be 0 for a level.
                _q = _sp.run(["toolbox", "run", "python3", "iqpower.py", _iq, "--rate", "4e6", "--if-offset", str(_ifo),
                              "--skip", "1.0"], cwd=B.HOME, capture_output=True, text=True, timeout=900)
                _j = [l for l in (_q.stdout or "").splitlines() if l.startswith("IQPOWER")]
                ctx.log("  AIR POWER @%d kHz: %s" % (_hb, _j[0][8:] if _j else "(iqpower gave nothing) " +
                                                     " ".join(((_q.stdout or "") + (_q.stderr or "")).split())[:200]))
            try: os.remove(_iq)
            except OSError: pass
        t_unkey = time.time()
        th.join(timeout=rxwin + 30)
        if txoff:
            import _common as C
            box["seq1"] = {sid: C.txlast_seq(sid) for sid in ids}
        if reply:                                                   # the reply over, RX radio -> TX radio
            rbox = {}
            def _back():
                rbox["l"] = B.mon(B.TX_ID, "dmr2 rx d%d" % (reply + 12), read_secs=reply + 40, idle_gap=8.0) or ""
            tb = threading.Thread(target=_back, daemon=True); tb.start()
            time.sleep(1.0)                                         # the sender's listen view opens first
            gap = time.time() - t_unkey
            rbox["k"] = B.mon(B.RX_ID, "dmr2 tx d%d" % reply, read_secs=reply + 30, idle_gap=3.0) or ""
            tb.join(timeout=reply + 60)
            rk = re.search(r"relayed=(\d+)", rbox.get("k", "")); rl = rbox.get("l", "")
            rd = DELIV.search(rl); ra = re.search(r"acquire=(\d+|NEVER)", rl)
            for l in rl.splitlines():
                if "FH band-change:" in l or "FH-v3" in l or "PLL: nolock=" in l:
                    ctx.log("  SENDER %s" % " ".join(l.split())[:220])
            ctx.log("  REPLY: un-key -> reply key ~%.1f s (hang %.1f s); reply relayed=%s; sender delivered=%s acquire=%s ms"
                    % (gap, 2.2, rk.group(1) if rk else "?", rd.group(1) if rd else "0", ra.group(1) if ra else "?"))
            ctx.record(kind="fhrejoin_reply", relayed=int(rk.group(1)) if rk else 0,
                       sub_frames=int(rd.group(1)) if rd else 0, rx_answered=bool(rd and int(rd.group(1)) > 0))

    # the FH-v3 hop block (hops=/nolock=/LOCKSTEP) is printed in the `dmr2 rx` LISTEN EPILOGUE
    # (dmr_drv_rx_run), NOT in `dmr2 stat` — so parse the listen output box["rx"], not a fresh stat.
    tx = box.get("tx", ""); rx = box.get("rx", "")
    st = B.mon(B.RX_ID, "dmr2 stat", read_secs=20) or ""    # delivered counters live here (cumulative)
    txm = re.search(r"delivered=(\d+)\s+relayed=(\d+)\s+keyed=(\d+)ms", tx)
    ctx.log("  TX: %s" % (("delivered=%s relayed=%s keyed=%sms" % txm.groups()) if txm else "(no epilogue)"))
    dv = DELIV.search(st) or DELIV.search(rx)
    rxd = int(dv.group(1)) if dv else 0
    tx_hops = _grp(HOPS, tx, 1, 0); rx_hops = _grp(HOPS, rx, 1, 0)     # ← RX hops from the listen epilogue
    nl = NOLOCK.search(rx); rx_nolock = int(nl.group(1)) if nl else -1
    lockstep = "LOCKSTEP HELD" in rx
    for nm, txt in (("TX", tx), ("RX", rx)):                       # the band-crossing counters, when printed
        for l in txt.splitlines():
            if "acquire=" in l or "FH cross-band:" in l or "FH band:" in l or "FH-v3" in l or "PLL: nolock=" in l or "FH band-change:" in l or "delivered-on" in l or "PLL(TX):" in l or "decrypt:" in l or "acquire: pi_" in l or "call ended:" in l:
                # the DECRYPT verdict too: a failing control can deliver a whole call (498) including a full dwell on
                # a channel the TX never used. "delivered" cannot say whether those frames DECODED or were the SCT
                # clocking a dead channel in state 2; matched/muted can
                ctx.log("  %s %s" % (nm, " ".join(l.split())[:220]))
    ctx.log("  RX delivered=%d  TX hops=%d  RX hops=%d  RX PLL nolock=%s  lockstep=%s"
            % (rxd, tx_hops, rx_hops, rx_nolock, lockstep))

    # PASS requires the RX to have (a) received (delivered>0), (b) actually HOPPED mid-call (rx_hops>0
    # — else it never followed, it just camped on one channel), (c) with every hop LOCKED (nolock==0),
    # and (d) clocks within a dwell. On a call > dwell the RX MUST hop to keep delivering.
    followed = (rxd > 0) and (rx_hops > 0) and (rx_nolock == 0)
    ctx.log("")

    if txoff:
        # AIR-ONLY: nothing was keyed, so no follow verdict exists. Report where the air bursts sat against the RX's
        # own trail (its FH-v3 trail= line above): a burst on an RX channel with the TX silent is the receiver radiating.
        runs = box.get("air", [])
        keyed = txoff_keyed(box.get("seq0") or {}, box.get("seq1") or {}, ids)
        if keyed:
            # a radio keyed inside the window (a background time-sync over, a reply): its bursts are on the same air, so none
            # of them can be attributed to an UN-keyed radio radiating
            ctx.log("  ⛔ VOID (txoff) — a radio keyed inside the window: %s" % "; ".join(keyed))
            ctx.record(kind="fhrejoin_txoff", relayed=0, sub_frames=sum(n for _, n in runs), rx_answered=None)
            return 1
        _tr = re.search(r"FH-v3:[^\n]*trail=([0-9,]+)", rx)
        rx_ch = set(int(x) for x in _tr.group(1).split(",") if x) if _tr else set()
        on_rx = sum(n for k, n in runs if k in rx_ch)
        ctx.log("  ⇒ AIR-ONLY (txoff) — TX never keyed: %d burst(s) on air, %d on the RX's own trail channels %s%s"
                % (sum(n for _, n in runs), on_rx, sorted(rx_ch) or "(RX trail not printed)",
                   "" if runs else " — the un-keyed radios radiated nothing the burst detector sees"))
        ctx.record(kind="fhrejoin_txoff", relayed=0, sub_frames=sum(n for _, n in runs), rx_answered=None)
        return 0
    if control == "1":
        # Was the skew still there at the end? A background time sync (Auto Sync, default 10 min) can correct the RX's
        # deliberately wrong clock mid-run; then the RX legitimately follows and the control is void.
        re_ = {}
        for sid in ids:
            m = RTC.search(B.mon(sid, "rtc", read_secs=6) or ""); re_[sid] = int(m.group(1)) if m else -1
        end_skew = abs(re_[B.RX_ID] - re_[B.TX_ID]) if -1 not in re_.values() else 999
        ts = " ".join((B.mon(B.RX_ID, "rtc sync", read_secs=8) or "").split())[:260]
        ctx.log("  RTC skew at END = %d s (start %d s); RX rtc sync: %s" % (end_skew, skew, ts))
        if end_skew < 8:
            ctx.log("  ⇒ CONTROL VOID — the RX clock was CORRECTED during the run (time sync); it was entitled to follow.")
            return 1
        # the skew is half a dwell off a multiple of the dwell the FIRMWARE ran, not of a literal
        _dw = re.search(r"FH-v3[^\n]*dwell=(\d+)s", rx)
        if not _dw and "no hops fired" in rx:    # the dwell line is printed only once the RX has hopped
            ctx.log("  ⇒ CONTROL VOID — the RX never hopped (FH-v3: no hops fired): it was not running the schedule at all.")
            return 1
        if not _dw or int(_dw.group(1)) != DWELL_S:
            ctx.log("  ⇒ CONTROL VOID — the firmware's dwell (%s) is not the %d s this control's skew was built on."
                    % (_dw.group(1) + " s" if _dw else "unreported", DWELL_S))
            return 1
        # Note: DELIVERY is the discriminator, NOT lockstep. With the RX clock skewed it still hops on its OWN schedule
        # (nolock stays 0, rx_hops>0) and the firmware's `lockstep` flag is RSSI-based (now_dB within 20 of on_dB,
        # mode_dmr.inc.c): on a coupled bench it can read "held" on noise-vs-noise even when nothing decodes (delivered
        # 0 with lockstep True). So the control keys on DELIVERY: on the wrong channels the RX delivers ~0, versus ~215
        # in the passing arm. If it still DELIVERED with the clocks disagreeing, the follow would not depend on the
        # shared clock and the PASS arm would be measuring something else.
        # RELATIVE, not 50: a wrong clock still lands on the right channel by CHANCE ~1/N of the dwells (and Between
        # overs only ever watches two candidates), so a fixed 50 fails a correct firmware on a small hop set (2 channels
        # per band, skew 35 s, delivered 691 of 1002). Use >= 8 channels per band.
        rel = (txm and int(txm.group(2))) or 0
        # A CONTROL NEEDS A KEY AND A READING: an unread delivery count scored as 0, or an unread / zero relay count,
        # would let an empty window print "CONTROL PASS" (R-B5).
        if dv is None or not txm or rel <= 0:
            ctx.log("  ⇒ CONTROL VOID — %s: an empty window cannot show the RX failing to follow."
                    % ("the RX delivery count was not read" if dv is None else
                       "the TX printed no epilogue" if not txm else "the TX relayed nothing (no key)"))
            ctx.record(kind="fhrejoin_control", relayed=rel, sub_frames=(rxd if dv else None), rx_answered=None,
                       void=True)
            return 1
        ctl_ok = (rxd < max(50, rel // 4))
        ctx.log("  ⇒ CONTROL %s — RTC skew=%ds (> dwell), same seed+plan: RX %s follow "
                "(delivered=%d [want < max(50, relayed/4)], RX hops=%d, lockstep=%s [RSSI-based, ignore])."
                % ("PASS (correctly FAILED to follow — delivery collapsed)" if ctl_ok
                   else "FAIL (RX still delivered?!)",
                   skew, "did NOT" if ctl_ok else "STILL", rxd, rx_hops, lockstep))
        ctx.record(kind="fhrejoin_control", relayed=(txm and int(txm.group(2))) or 0,
                   sub_frames=rxd, rx_answered=(rxd > 0))
        return 0 if ctl_ok else 1

    ok = followed and (skew < 8)
    if rxd > 0 and rx_hops == 0:
        ctx.log("  ⚠ delivered=%d but RX hops=0 on a call > dwell — it camped, did not follow (or FH block absent)." % rxd)
    ctx.log("  ⇒ %s — FH-armed RX, NO hopclear: delivered=%d, RX hops=%d, PLL nolock=%s, lockstep=%s, skew=%ds."
            % ("PASS — FOLLOWED the hopping TX" if ok else "CHECK", rxd, rx_hops, rx_nolock, lockstep, skew))
    ctx.record(kind="fhrejoin", relayed=(txm and int(txm.group(2))) or 0,
               sub_frames=rxd, rx_answered=(rxd > 0))
    return 0 if ok else 1

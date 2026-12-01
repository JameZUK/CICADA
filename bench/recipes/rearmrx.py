"""rearmrx — does A DECODE an INCOMING call AFTER its OWN over + re-arm? The test the trace cannot do.

Why: `walktrace` measures A's TX + re-arm TRACE (PA7 + the codec-route write-SHADOW). Two things it cannot see:
  1. the route is a WRITE-SHADOW: an SCT re-park onto the mic bypass is invisible to it (a trace-clean build
     can still fail the ear); and
  2. it keys A and reads A's TRANSMIT; it never tests A RECEIVING after its own over, which is the
     actual "amp on, no voice" scenario.
This closes both with a REAL decode count, not a shadow: after A does one walkie over + re-arm, B transmits and A's
rx-delivered/rx-decoded DELTA is read: did A's re-armed SCT/relay actually receive and decrypt an incoming call?

  per round r (rearm = cold, the only re-arm):
    A: `dmr2 walkone 1 secs enc cold`   -> A keys one over, un-keys, runs the SAME post-over re-arm the
                                           walkie loop uses, then idles.
    A: `dmr2 stat`                      -> D0 = rx-delivered / rx-decoded baseline (counters are since-boot).
    B: `dmr2 tx secs enc`               -> B transmits an over; A is idle at the prompt, so A's background
                                           service (the front-panel/boot-armed product path) receives it.
    A: `dmr2 stat`                      -> D1; delta = D1 - D0 = what A received+decoded AFTER its own over.

VERDICT (exit 0 only on PASS): EVERY round must DECODE (rx-decoded, not delivered: R-C5) at least DECODE_OK after A's
own over + re-arm. A round with no reading or an unkeyed over is INCONCLUSIVE, never a pass; a round counts only
when BOTH overs keyed (_common.over_keyed).

via=button — THE FRONT-PANEL PATH, BOTH DIRECTIONS. A physical test can be flaky (a press sometimes not registered;
sometimes TX shows but the far radio only hisses), and every other mode here keys through the CONSOLE (`dmr2 walkone`
/ `dmr2 tx`), which is different code from the button. `ptt sim <ms>` holds the button down in software inside the
ONE PTT reader, so this drives exactly what a finger drives: idle-loop debounce, lockout, bus take, over, release,
post-over re-arm. A CONVERSATION:
    round r:  A presses (ptt sim) -> over+re-arm;  B presses -> A must DECODE it;
              B presses          -> over+re-arm;  A presses -> B must DECODE it.
Each direction is scored on the RECEIVER's rx-decoded delta right after that receiver's own over. Then a
RE-PRESS round: A presses, and a second press is queued while A's over+re-arm is still running; both
must key (`ptt stats`: keyed +2, ignored-by-lockout +0), which a lockout that drops the second press fails.
txapc=<vlow|low|...>|link|<hex> caps TX power on BOTH (link = benchlib.LINK_APC per radio); omitted = as-is.

Keys the PA into the standing dummy load: A keys n overs, B keys n overs. Refuses to key with equal v3 roles.
Args: n=3  secs=4  base=440000  enc=1  modes=cold (the light re-arm is retired: any other mode is refused)
      txapc=<vlow|low|...>|link|<hex> (both paths)  via=button  cap=1 (dump each leg's RX frames for host replay)
      (button mode; modes= is ignored there)
      fm=1 is RETIRED and refused: its listener reads were ~2 s console round-trips squeezed into a 4 s over, so they
         fell OUTSIDE the keyed window and scored a working FM link as "deaf". The FM instrument is
         `rfarrive mode=analog key=fm|button|carrier`, which samples ACROSS the key against an idle control.
"""
import os, re, sys, statistics

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
# NB: `_common` (and its `benchctl`) are imported INSIDE run() so `--selftest` runs on the dev box
# without the lab-only benchctl module.
if __name__ == "__main__":                       # the offline --selftest from the REPO layout reaches _common's
    _here = os.path.dirname(os.path.abspath(__file__))   # benchctl + tools as vbert's does (the bench host deploys flat)
    sys.path[1:1] = [os.path.dirname(_here), os.path.join(os.path.dirname(os.path.dirname(_here)), "tools")]

RX_REQUIRED = True

DELIV = re.compile(r"rx-delivered=(\d+)\s+rx-decoded=")
DECOD = re.compile(r"rx-decoded=(\d+)")
# DECODED (voice recovered) is the real "no voice" signal — NOT delivered (frames merely received).
# A post-over over that decodes >= DECODE_OK is producing voice; 0 is the "amp on, no voice" symptom.
DECODE_OK = 10
DELIVER_OK = 40        # A received the over at all (deaf-after-over would be ~0 delivered)


def _stat(mon, sid, tag=""):
    """Read rx-delivered / rx-decoded from `dmr2 stat`. Returns (delivered, decoded) or (None, None)."""
    out = mon(sid, "dmr2 stat", read_secs=12, idle_gap=6.0) or ""
    d = DELIV.search(out); c = DECOD.search(out)
    return (int(d.group(1)) if d else None, int(c.group(1)) if c else None)


def _median(xs):
    xs = [x for x in xs if x is not None]
    return statistics.median(xs) if xs else None


def _verdict(cold_dlv, cold_dec, light_dlv, light_dec):
    """Decide on DECODED (voice) primarily; DELIVERED only says A received at all. Returns (tag, reason).

    Keying on DELIVERED alone is the exact R-C5 trap that made v1 print PASS while decoded was 0 — A can
    RECEIVE an over and still recover no voice. The tag is the real state; the caller logs it verbatim."""
    cdl, ldl = _median(cold_dlv), _median(light_dlv)
    cdm, ldm = _median(cold_dec), _median(light_dec)
    if any(x is None for x in (cdl, ldl, cdm, ldm)):
        return "INCONCLUSIVE", "missing data (cold dlv=%s dec=%s / light dlv=%s dec=%s)" % (cold_dlv, cold_dec, light_dlv, light_dec)
    # neither mode decodes -> the post-over VOICE blocker is upstream of the re-arm (decode), not the re-arm
    if cdm < DECODE_OK and ldm < DECODE_OK:
        recv = "A RECEIVES (delivered cold=%.0f light=%.0f)" % (cdl, ldl) if (cdl >= DELIVER_OK or ldl >= DELIVER_OK) \
               else "A is DEAF (delivered cold=%.0f light=%.0f)" % (cdl, ldl)
        return "BLOCKED-UPSTREAM", ("neither re-arm DECODES after an over (cold decoded=%.0f light=%.0f); %s — "
            "the post-over 'no voice' blocker is DECODE (service decrypt), NOT the re-arm (cold==light)" % (cdm, ldm, recv))
    if ldm < DECODE_OK:
        return "DEFECT", "light decoded=%.0f < %d while cold=%.0f — the light re-arm BREAKS post-over decode" % (ldm, DECODE_OK, cdm)
    if cdm >= DECODE_OK and ldm < 0.5 * cdm:
        return "DEFECT", "light decoded %.0f < half of cold %.0f — the light re-arm DEGRADES post-over decode" % (ldm, cdm)
    return "PASS", "light decoded %.0f tracks cold %.0f — the light re-arm PRESERVES post-over VOICE" % (ldm, cdm)


def _verdict_cold(dlv, dec):
    """The cold-only verdict: A must DECODE the peer's over after its own over + re-arm, every round, on the DECODED
    count (R-C5). A round with no reading or an unkeyed over is INCONCLUSIVE, never a pass."""
    if not dec or any(x is None for x in dec) or any(x is None for x in (dlv or [None])):
        return "INCONCLUSIVE", "a round did not key or could not be read (delivered=%s decoded=%s)" % (dlv, dec)
    # EVERY round, as the docstring says: a median would let one deaf re-arm in three pass
    w = min(range(len(dec)), key=lambda i: dec[i])
    if dec[w] < DECODE_OK:
        recv = "A RECEIVES (delivered %.0f)" % dlv[w] if dlv[w] >= DELIVER_OK else "A is DEAF (delivered %.0f)" % dlv[w]
        return "DEFECT", "round %d: A decoded %.0f < %d after its own over + re-arm — %s (decoded per round %s)" % (
            w + 1, dec[w], DECODE_OK, recv, dec)
    return "PASS", "A decoded >= %d after its own over + re-arm on every round (worst %.0f, median %.0f), n=%d" % (
        DECODE_OK, dec[w], _median(dec), len(dec))


def _one_round(mon, A, B, secs, mode, rearm):
    """A does one over+re-arm, then B transmits while A idles; return A's (delivered, decoded) delta."""
    wo = mon(A, "dmr2 walkone 1 %d %s %s" % (secs, mode, rearm), read_secs=secs + 12, idle_gap=6.0) or ""
    # a refused arm is no round: walkone refuses the retired light re-arm (and any unknown word), and the round must
    # not key B anyway and report A's delta as a result
    # ...and NEITHER over counts unless it KEYED: dmr_over's refusals ("dmr over REFUSED: v3 role never assigned /
    # IV lease ...", likely with enc=1) must not be scored as a measured round
    import _common as C
    if not C.over_keyed(wo):
        return None, None
    d0, c0 = _stat(mon, A)
    bo = mon(B, "dmr2 tx %d %s" % (secs, mode), read_secs=secs + 12, idle_gap=6.0) or ""   # B transmits; A's service RXes
    if not C.over_keyed(bo):
        return None, None
    d1, c1 = _stat(mon, A)
    dd = (d1 - d0) if (d0 is not None and d1 is not None) else None
    cc = (c1 - c0) if (c0 is not None and c1 is not None) else None
    return dd, cc


PTTSTAT = re.compile(r"presses=(\d+) keyed=(\d+) ignored: lockout=(\d+) tx-active=(\d+)")


def _pttstats(mon, sid):
    out = mon(sid, "ptt stats", read_secs=6, idle_gap=3.0) or ""
    m = PTTSTAT.search(out)
    return tuple(int(x) for x in m.groups()) if m else None


def _pttstats_wait(mon, sid, secs):
    out = mon(sid, "ptt stats", read_secs=secs + 40, idle_gap=3.0) or ""
    m = PTTSTAT.search(out)
    return tuple(int(x) for x in m.groups()) if m else None


def _press(mon, sid, secs):
    """One front-panel press held for `secs`; returns only when the over AND its re-arm have FINISHED.

    Note: `ptt sim` returns at once (the over runs afterwards in the radio's idle loop), so waiting for console
    silence lets the next press and the stat reads land INSIDE the over, and both radios can transmit at once
    (0-delivered / 0 % rounds on a direction that reads 78-89 %). THE BARRIER: the console services a command only
    when its idle loop is free, so a `ptt stats` sent ~1 s after the press (by then the over is keyed and the loop is
    busy) is answered only after the over + re-arm complete. Its `keyed=` count also proves this press keyed.
    Returns keyed or None."""
    import time
    mon(sid, "ptt sim %d" % (secs * 1000), read_secs=1)
    time.sleep(1.0)
    out = mon(sid, "ptt stats", read_secs=secs + 40, idle_gap=3.0) or ""
    m = PTTSTAT.search(out)
    return int(m.group(2)) if m else None


KP_OK = 80.0          # button-mode pass bar: kp % on the receiver (link-level v3 measures ~98 %)




def overdelivered(dlv, secs):
    """The receiver took far more deliveries than one over can carry: a 4 s over delivers ~60 (~15/s); legs can take
    179 and 230 when the SCT keeps delivering a period-13 pattern with ev=0x10 for ~7-10 s after a call whose
    terminator it never saw, and kp falls to 25-32 % on a call that decoded whole."""
    return dlv is not None and dlv > 20 * secs


def _continues(rest):
    """The call is still running after an arm: a delivery or a non-terminator LC comes before the next arm
    or own key. Without this, an idle arm seconds after an over that ended with no terminator seen counts."""
    for k, v, _dt in rest:
        if k in ("A", "K", "U"):
            return False
        if k == "D" or (k == "L" and v != "02"):
            return True
    return False


def midcall_arms(timeline):
    """Count crypto arms that land INSIDE a live call, from the receiver's call-timeline.

    The segment is everything after the receiver's own last un-key (U); in this test that is exactly the
    peer's incoming call. An arm (A) is MID-CALL when the previous arm in that segment had already seen an LC
    burst (L) and a CHAN_D delivery (D): a call was running and got re-armed. That is the failure signature
    (`A L01 L00 D L11 L1f A+2358 D+264`). Setup arms straight after the receiver's own over
    (`U D A A`) have no L between them and are not counted. Returns (midcall, arms_in_segment).
    A terminator LC (`L02`) ENDS the call: an arm after it is a post-call idle arm, not a mid-call one (e.g.
    `L02+3300 A+5162`, 5 s after the call had ended, on legs that decoded 90-98 %). And the call must CONTINUE after
    the arm (a D or non-terminator L before the next A/K/U): the harm is a re-arm under a running call;
    `L1f+59 A+8461` <end> is an idle arm after an over whose L02 was missed.
    """
    import _common as C                       # the ONE timeline-token parse (C.TL_TOK); lazy, as run() imports it
    toks = C.TL_TOK.findall(timeline or "")
    last_u = max((i for i, t in enumerate(toks) if t[0] == "U"), default=-1)
    seg = toks[last_u + 1:]
    mid = arms = 0
    seen_a = saw_l = saw_d = False
    for i, (k, _v, _dt) in enumerate(seg):
        if k == "A":
            arms += 1
            if seen_a and saw_l and saw_d and _continues(seg[i + 1:]):
                mid += 1
            seen_a, saw_l, saw_d = True, False, False
        elif k == "L":
            if _v == "02":            # terminator: the call is over, the next arm starts nothing mid-call
                seen_a = saw_l = saw_d = False
            else:
                saw_l = True
        elif k == "D":
            saw_d = True
    return mid, arms


def _cap_both(ctx, C, apc, sids):
    """Cap BOTH radios at txapc= (the ONE helper, _common.txapc_cap) — every round keys each of them. Returns the capped
    set ({} when txapc= was not given) or None after REFUSING (any already-capped radio restored)."""
    capped = {}
    if apc:
        for sid in sids:
            ok_, v = C.txapc_cap(ctx, apc, sid)
            if not (ok_ and v):
                ctx.log("  ⛔ REFUSED: txapc=%s could not be applied to %s — it would key at FULL power and measure RX "
                        "overload." % (apc, sid))
                for s_ in capped: C.txapc_restore(ctx, s_)
                return None
            capped[sid] = v
    return capped


def _button(ctx, B, BL, C, args):
    import uirx as U
    if args.get("fm", "0") not in ("0", "", "no"):   # retired: see the docstring note
        ctx.log("  ⛔ fm=1 is RETIRED: use `benchctl run rfarrive mode=analog key=button`"); return 1
    n    = max(1, min(8, int(args.get("n", "3"))))
    secs = max(2, min(10, int(args.get("secs", "4"))))
    base = int(args.get("base", "440000"))
    A, Bp = B.TX_ID, B.RX_ID
    ctx.log("rearmrx via=button: a CONVERSATION on the FRONT-PANEL path (`ptt sim`), %d round(s), %d s overs" % (n, secs))
    ctx.log("  ⚠ KEYS THE PA on BOTH radios into the standing dummy load.")
    if not C.hop_clear_verify(ctx, want=base):
        ctx.log("  ⛔ VOID: not on %d kHz even after `hop clear`." % base); return 1
    # Refuse to key with equal v3 roles. IV_0 = role(bit31) | over: with one seed, equal roles let both radios draw
    # the SAME IV_0s, keystream reuse between them. Radios that lose their lease pages come back role 0/0;
    # `benchctl run provision` sets TX=0 / RX=1 and persists it.
    roles = {}
    for sid in (A, Bp):
        m = re.search(r"dmr2 role = (\d)", B.mon(sid, "dmr2 role", read_secs=8, idle_gap=3.0) or "")
        roles[sid] = m.group(1) if m else None
    if None in roles.values() or roles[A] == roles[Bp]:
        ctx.log("  ⛔ REFUSED: v3 roles %s — they must be read and DIFFER (run `benchctl run provision`)." % roles)
        return 1
    apc = args.get("txapc")
    # txapc=link MUST cover BOTH radios: every leg keys each of them. Skipping a radio with no LINK_APC silently keys
    # it at FULL power into the other, and 43-53 % kp then reads as a crypto regression when host replay shows the
    # correct key with 1-3 bit channel errors (RX overload). Refuse, as paircap does.
    capped = _cap_both(ctx, C, apc, (A, Bp))
    if capped is None:
        return 1
    unrestored = []
    cap = args.get("cap", "0") not in ("0", "", "no")   # dump the receiver's delivered frames per leg (host replay)
    for sid in (A, Bp):
        B.mon(sid, "ptt stats 0", read_secs=4)
        # the known-plaintext decrypt-correctness fixture (uirx/paircap): both radios transmit it, both check it
        B.mon(sid, "hw txpat 5", read_secs=6); B.mon(sid, "dmr2 patchk 1", read_secs=6)
    fails = []
    voids = []               # legs whose own press or whose peer's press did not key
    overdel = [0]            # legs that delivered far more than one over (see overdelivered())
    midcall_total = [0]      # mid-call crypto arms across every leg (the harm, counted from ground truth)
    try:
        for r in range(1, n + 1):
            for (tx, rx) in ((A, Bp), (Bp, A)):
                k_rx0 = _pttstats(B.mon, rx)
                tl_rx0 = C.txlast(rx)                    # the over's OWN witness (keyed= counts the press, not the over)
                k_rx = _press(B.mon, rx, secs)          # the RECEIVER transmits first: its own over + re-arm
                tl_rx1 = C.txlast(rx)
                # the leg measures a re-arm AFTER the receiver's own over: if that press did not key there was no
                #   re-arm to measure: VOID, never scored
                # ...and the press's over actually KEYED: g_fp_keyed counts before radio_over runs, so a refused over
                #   (role/lease, seed, clock, band) still reads keyed+1; `hw txlast`'s seq advances only at an un-key
                # ...but at EVERY un-key (a refused key, a background control burst): the same read must also show
                #   voice relayed and a PA-hot window (_common.voice_over_witnessed)
                if not (k_rx0 and k_rx is not None and k_rx == k_rx0[1] + 1
                        and C.voice_over_witnessed(tl_rx0, tl_rx1)):
                    ctx.log("    ⛔ VOID leg: %s's own press did not key (keyed %s -> %s) — no re-arm happened to score"
                            % (rx, k_rx0[1] if k_rx0 else "?", k_rx)); voids.append("round %d %s own press" % (r, rx)); continue
                p0 = U._nums(U._stat(rx))
                k_tx0 = _pttstats(B.mon, tx)
                if cap:
                    B.mon(rx, "dmr2 rxcap 1", read_secs=6)   # arm the RX raw ring: the delivered pre-decrypt frames
                tl_tx0 = C.txlast(tx)
                k_tx = _press(B.mon, tx, secs)          # the peer answers
                tl_tx1 = C.txlast(tx)
                if not (k_tx0 and k_tx is not None and k_tx == k_tx0[1] + 1
                        and C.voice_over_witnessed(tl_tx0, tl_tx1)):
                    # a transmitter that did not key is a VOID leg, not an RX decode FAIL
                    ctx.log("    ⛔ VOID leg: %s's press did not key (keyed %s -> %s) — this round cannot score RX"
                            % (tx, k_tx0[1] if k_tx0 else "?", k_tx))
                    if cap: B.mon(rx, "dmr2 rxcap 0", read_secs=6)
                    voids.append("round %d %s press" % (r, tx)); continue
                if cap:
                    dump = B.mon(rx, "dmr2 rxcap dump", read_secs=20, idle_gap=6.0) or ""
                    B.mon(rx, "dmr2 rxcap 0", read_secs=6)
                    lines = [l for l in dump.splitlines() if l.startswith("RXCAP")]
                    fn = "rxcap_r%d_%s_to_%s.txt" % (r, tx, rx)
                    open(ctx.artifact(fn), "w").write("\n".join(lines) + "\n")
                    ctx.log("      cap: %d RXCAP records -> %s" % (len(lines), fn))
                t1 = U._stat(rx)
                p1 = U._nums(t1)
                slot = U._delta(p0, p1, "slot_found"); dlv = U._delta(p0, p1, "delivered")
                kok = (p1.get("kp_ok", 0) - p0.get("kp_ok", 0)) if "kp_ok" in p1 else None
                ksf = (p1.get("kp_sf", 0) - p0.get("kp_sf", 0)) if "kp_sf" in p1 else None
                pct = (100.0 * kok / ksf) if (kok is not None and ksf) else None
                ok = pct is not None and pct >= KP_OK
                ctx.log("    [round %d] %s answered %s -> %s (right after ITS OWN over): slot-found +%s delivered +%s  "
                        "kp %s/%s = %s  %s" % (r, tx, rx, rx, slot, dlv, kok, ksf,
                        ("%.1f%%" % pct) if pct is not None else "?", "ok" if ok else "✗ NO VOICE"))
                if overdelivered(dlv, secs):
                    overdel[0] += 1
                    ctx.log("        ⚠ OVER-DELIVERY SHAPE: delivered +%s for a %d s over (one over is ~%d) — the SCT kept delivering "
                            "after the call%s" % (dlv, secs, 15 * secs,
                            ("; per-frame ev/rs in rxcap_r%d_%s_to_%s.txt" % (r, tx, rx)) if cap else " (run with cap=1 to keep the frames)"))
                # the TRANSMITTER's side of this over, on EVERY leg (a good leg is the control): its relay
                # (tx-relay) and its key-up / un-key timing (`hw txlast` — press->RF and un-key breakdown)
                for ln in (U._stat(tx) or "").splitlines():
                    if "tx-relay" in ln or "key-up split" in ln or "key-slot" in ln:
                        ctx.log("        tx %s %s" % (tx, ln.strip()[:300]))
                # the time-rotating key, per leg: the slot the TX keyed in (tx= above) against the one
                # this RX adopted from the PI key-ID (rx-adopted=, slot-adopts=) and its own clock (rx-local=)
                for ln in t1.splitlines():
                    if "key-slot" in ln: ctx.log("        rx %s %s" % (rx, ln.strip()[:300]))
                # the receiver's call-timeline on EVERY leg (logged only on a failure, the harm's rate on PASSING legs
                # would be unmeasurable): saved whole, and the mid-call arms counted.
                tl = next((ln for ln in t1.splitlines() if "call-timeline" in ln), "")
                open(ctx.artifact("timeline_r%d_%s_to_%s.txt" % (r, tx, rx)), "w").write(tl.strip() + "\n")
                mc, na = midcall_arms(tl)
                midcall_total[0] += mc
                ctx.log("        rx %s timeline: arms-this-call=%d mid-call-arms=%d%s" % (rx, na, mc,
                        "  ⚠ MID-CALL RE-ARM" if mc else ""))
                for ln in (B.mon(tx, "hw txlast", read_secs=8, idle_gap=3.0) or "").splitlines():
                    if re.match(r"\s*(PTT press|un-key|last TX)", ln): ctx.log("        tx %s %s" % (tx, ln.strip()[:230]))
                if not ok:   # the receiver's decrypt state for THIS call (per-call counters: read before it keys again)
                    for ln in t1.splitlines():
                        if re.match(r"\s*(pi-bursts|pi-seed-ctx|decrypt:|acquire:|mi_ehist|rx-crypt|lc77|call-timeline)", ln):
                            ctx.log("        %s" % ln.strip()[:400])
                    # the TRANSMITTER's side of the same over: what IV_0 it drew vs what its PI advertised
                    ctx.log("        tx %s: %s" % (tx, (B.mon(tx, "dmr2 role", read_secs=8, idle_gap=3.0) or "").strip()[:230]))
                    fails.append("round %d %s->%s kp=%s slot+%s" % (r, tx, rx,
                                 ("%.1f%%" % pct) if pct is not None else "?", slot))
        # the re-press: a second press queued while the first over + re-arm are still running
        s0 = _pttstats(B.mon, A)
        import time
        B.mon(A, "ptt sim %d" % (secs * 1000), read_secs=1)      # press 1 (keys ~immediately)
        time.sleep(1.0)
        B.mon(A, "ptt sim %d" % (secs * 1000), read_secs=1)      # press 2, queued: serviced when press 1's
        time.sleep(1.0)                                          # over + re-arm release the idle loop
        B.mon(A, "ptt stats", read_secs=secs + 40, idle_gap=3.0) # barrier: after press 1 completes
        time.sleep(1.0)
        s1 = _pttstats_wait(B.mon, A, secs)                      # barrier: after press 2 completes
        if s0 and s1:
            k, lk = s1[1] - s0[1], s1[2] - s0[2]
            ctx.log("    [re-press] 2 presses, the 2nd queued during the 1st over+re-arm: keyed +%d, ignored-by-lockout +%d  %s"
                    % (k, lk, "ok" if (k == 2 and lk == 0) else "✗"))
            if not (k == 2 and lk == 0):
                fails.append("re-press keyed +%d lockout-ignored +%d" % (k, lk))
        else:
            fails.append("re-press: `ptt stats` unreadable (an older build?)")
        for sid in (A, Bp):
            ctx.log("  %s %s" % (sid, (B.mon(sid, "ptt stats", read_secs=6, idle_gap=3.0) or "").strip()[:200]))
    finally:
        for sid in (A, Bp):
            B.mon(sid, "hw txpat 0", read_secs=6)       # reset the fixture (the mic path is the product)
            if sid in capped and not C.txapc_restore(ctx, sid):   # the ONE restore (echo-checked)
                unrestored.append(sid)
    # as the main path: a radio still capped is a failed teardown, never a PASS
    if unrestored:
        ctx.log("  ⛔ VOID: the APC cap did not restore on %s — the radio is left capped" % ",".join(unrestored)); return 1
    # the harm, counted from ground truth on every leg, independent of whether a leg happened to fail
    ctx.log("  ⇒ over-delivered legs: %d" % overdel[0])
    ctx.log("  ⇒ mid-call crypto re-arms across all legs: %d%s" % (midcall_total[0],
            "  (the harm: each one mutes the rest of that over under v3)" if midcall_total[0] else ""))
    if fails:
        ctx.log("  ⇒ FAIL (%d): %s" % (len(fails), "; ".join(fails)))
        return 1
    if voids:
        ctx.log("  ⇒ VOID (%d leg(s) where a press did not key): %s" % (len(voids), "; ".join(voids)))
        return 1
    ctx.log("  ⇒ PASS: every press keyed and every post-over reception decoded (n=%d rounds x 2 directions)" % n)
    return 0


def run(ctx, args):
    import benchctl as B
    import _common as C
    if args.get("via") == "button":
        import benchlib as BL
        return _button(ctx, B, BL, C, args)

    n     = max(1, min(8, int(args.get("n", "3"))))
    secs  = max(2, min(10, int(args.get("secs", "4"))))
    base  = int(args.get("base", "440000"))
    enc   = args.get("enc", "1") not in ("0", "no", "off", "plain")
    # the light re-arm is retired: cold only; `modes=light` is refused, not scored
    modes = [m for m in args.get("modes", "cold").split(",") if m == "cold"]
    if not modes:
        ctx.log("⛔ rearmrx: only modes=cold exists (the light re-arm was retired)"); return 1
    A, Bp = B.TX_ID, B.RX_ID           # A = under test (does the overs + re-arm); Bp = peer (the incoming call)
    mode = "enc" if enc else "plain"

    ctx.log("rearmrx: does A=%s DECODE B=%s's over AFTER A's own over+re-arm? %s, %d round(s)/mode, modes=%s"
            % (A, Bp, mode, n, ",".join(modes)))
    ctx.log("  ⚠ KEYS THE PA into the standing dummy load. Reads A's rx-delivered/decoded DELTA (a real")
    ctx.log("    count, not a shadow) — the 'amp on, no voice after TX' scenario the trace cannot reach.")
    if not C.hop_clear_verify(ctx, want=base):
        ctx.log("  ⛔ VOID: not on %d kHz even after `hop clear`." % base); return 1

    # txapc= on THIS path too: read only by via=button, `txapc=link` here would key both radios at full power,
    # silently, and the result would measure RX overload
    capped = _cap_both(ctx, C, args.get("txapc"), (A, Bp))
    if capped is None:
        return 1
    results = {}
    try:
        for rearm in modes:
            dlv_deltas, dec_deltas = [], []
            for r in range(1, n + 1):
                dd, cc = _one_round(B.mon, A, Bp, secs, mode, rearm)
                dlv_deltas.append(dd); dec_deltas.append(cc)
                ctx.log("    [%-5s over %d] A after its over: rx-delivered +%s  rx-decoded +%s"
                        % (rearm, r, dd if dd is not None else "?", cc if cc is not None else "?"))
            results[rearm] = (dlv_deltas, dec_deltas)
            ctx.log("    %-5s median: delivered=%s  decoded=%s"
                    % (rearm, _median(dlv_deltas), _median(dec_deltas)))
    finally:
        unrestored = [sid for sid in capped if not C.txapc_restore(ctx, sid)]   # the ONE restore (echo-checked)
    # a radio still capped after the run is a failed teardown, not a PASS (later recipes measure at it)
    if unrestored:
        ctx.log("  ⛔ VOID: the APC cap did not restore on %s — the radio is left capped" % ",".join(unrestored)); return 1

    # a verdict every run: the cold re-arm against the decode bar (rc 0 only on PASS)
    tag, reason = _verdict_cold(results["cold"][0], results["cold"][1])
    ctx.log("  ⇒ %s: %s" % (tag, reason))
    ctx.log("    (n=%d. DECODED is the voice signal; delivered only says A received. The light re-arm is retired.)" % n)
    return 0 if tag == "PASS" else 1


def _selftest():
    """R-C3/R-C5: the verdict keys on DECODED (voice), not delivered. It must classify each shape correctly,
    including real bench data with delivered ~50 but decoded 0, which is BLOCKED-UPSTREAM, NOT the 'PASS' a
    delivered-only check would print."""
    bad = 0
    cases = [
        # (name, cold_dlv, cold_dec, light_dlv, light_dec, want_tag)
        ("light preserves voice (both decode)",      [220,210,215],[110,100,105],[200,205,198],[95,100,98],        "PASS"),
        ("light DEAF-decode while cold decodes",     [220,210,215],[110,100,105],[200,205,198],[0,2,0],            "DEFECT"),
        ("light half of cold decode (degraded)",     [220,210,215],[110,100,105],[200,205,198],[40,35,38],         "DEFECT"),
        ("REAL capture: received but 0 decode",     [54,48,54],   [0,0,0],      [0,53,56],    [0,0,0],            "BLOCKED-UPSTREAM"),
        ("missing light data",                       [220,210,215],[110,100,105],[None,None,None],[None,None,None],"INCONCLUSIVE"),
    ]
    for name, dlv, dec, want in (("cold decodes after its over",      [220,210,215], [110,100,105], "PASS"),
                                 ("REAL capture: received, 0 decode",     [54,48,54],  [0,0,0],       "DEFECT"),
                                 ("one deaf round in three",           [220,0,215],   [110,0,105],   "DEFECT"),
                                 ("a refused / unkeyed round",         [220,None,215],[110,None,105], "INCONCLUSIVE"),
                                 ("no rounds at all",                  [],            [],            "INCONCLUSIVE")):
        tag, reason = _verdict_cold(dlv, dec)
        print("  cold %-40s -> %s  [%s]" % (name, "ok" if tag == want else "*** WRONG (%s) ***" % tag, reason))
        if tag != want:
            bad += 1
    for name, cd, cc, ld, lc, want in cases:
        tag, reason = _verdict(cd, cc, ld, lc)
        ok = (tag == want)
        print("  %-44s -> %s  [%s]" % (name, "ok" if ok else "*** WRONG (%s) ***" % tag, reason))
        if not ok:
            bad += 1
    # the mid-call counter, on the REAL failing timeline and on the shapes it must NOT count
    real = ("K+0 U+4253 A+10508 L01+117 L00+120 D+101 L11+198 L1f+59 L02+3300 A+18622 L01+159 L00+120 D+99 "
            "L11+200 L1f+59 K+16981 U+4376 A+138 K+14733 U+4376 D+36 A+70 A+10341 L01+180 L00+120 D+100 L11+198 "
            "L1f+59 A+2358 D+264 L11+197 L1f+59")                       # a real failing round's timeline
    for name, dlv, secs, want in (("REAL over-delivered leg A", 179, 4, True), ("REAL over-delivered leg B", 230, 4, True),
                                  ("4 s leg that decoded (67)", 67, 4, False), ("10 s leg under re-arm injection (129)", 129, 10, False),
                                  ("no reading", None, 4, False)):
        got = overdelivered(dlv, secs)
        print("  over-delivery %-48s -> %s" % (name, "ok" if got == want else "*** got %s want %s ***" % (got, want)))
        if got != want:
            bad += 1
    for name, tl, want in (
            ("REAL failing leg: one mid-call re-arm", real, 1),
            ("setup arms after own over, one clean call", "U+4376 D+36 A+70 A+10341 L01+180 D+100 L11+198", 0),
            ("arm with a delivery but no LC in between", "U+1 A+5 D+1 A+2 D+1", 0),
            ("REAL post-call arm after L02 (decoded 97.8 %)",
             "A+186 A+9200 A+4242 L01+117 L00+120 D+102 L11+197 L1f+59 L02+3300 A+5162", 0),
            ("REAL idle arm 8.5 s after an over, no L02 seen",
             "U+4272 D+38 A+69 A+6020 A+4241 L01+138 L00+120 D+99 L11+200 L1f+59 A+8461", 0),
            ("two mid-call re-arms", "U+1 A+5 L01+1 D+1 A+2 L11+1 D+1 A+3 D+1", 2),
            ("a mid-call arm BEFORE own un-key is not this call", "A+5 L01+1 D+1 A+2 U+1 A+9 L01+1 D+1", 0)):
        got = midcall_arms(tl)[0]
        print("  mid-call re-arm %-48s -> %s" % (name, "ok" if got == want else "*** got %d want %d ***" % (got, want)))
        if got != want:
            bad += 1
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(_selftest() if "--selftest" in sys.argv else 0)

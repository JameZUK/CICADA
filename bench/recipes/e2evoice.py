"""e2evoice — SCIENTIFIC end-to-end AES-FH voice test: enc TX (hopping) → RX self-sync DECRYPT.

WHAT IT PROVES. The charter's core: two radios sharing a root seed derive the per-PTT AES-256 key and
the hop channel from f(seed,time); one keys an ENCRYPTED, FREQUENCY-HOPPING voice call and the other
DECRYPTS it. The decrypt verdict is MACHINE-CHECKED, not by ear: the RX self-sync path
(aesfh_voice_rx_subframe, activated by g_dmr_minib=1) prints `decrypt: matched=.. muted=.. synced=..
desyncs=..` in the `dmr2 rx` listen epilogue. A working over = matched >> 0, synced=1, desyncs low.

TWO ARMS, the CONTROL runs so a pass is meaningful (R-P3):
  mode=real  (default) both radios share the seed → decrypt MUST lock (matched>0, synced=1).
  mode=ctrl  the RX is given a WRONG seed (temporary `hop seed`) → decrypt MUST FAIL (matched≈0,
             synced=0): proves `matched` measures real plaintext recovery, not just "the chain ran".
             The RX seed is RESTORED (re-provisioned) at the end.

Setup mirrors fhrejoin: identical hop plan + RTCs set to UTC on both (so the hopping RX follows), NO hopclear (an
armed RX follows). fh=off clears the hop plan instead, isolating decrypt-lock stability from hop-gap resyncs. Keys the
PA (encrypted/FH: dummy load). mode=ctrl sets the RX seed in RAM only (`hop seed`) and restores it with `hop seed
stored`. PASS (exit 0): real = delivered>0 and matched>0; ctrl = a keyed, delivered call that did NOT decrypt.

Args: mode=real|ctrl  secs=14 (TX hold)  base=440000 step=25000 n=6  rxpad=14  fh=on|off
"""
import os, re, sys, threading, time
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import benchctl as B

RX_REQUIRED = True

# metrics of the LAST run(), so an orchestrator (e2e_aesfh) can apply its own criterion without
# re-parsing the console. Populated at the end of run(); keys: mode, delivered, matched, muted, tot,
# synced, desyncs, hops, ok.
LAST = {}

RTC     = re.compile(r"rtc\s*=\s*(\d+)\.")
DELIV   = re.compile(r"rx-delivered=(\d+)\s+rx-decoded=(\d+)")
DECRYPT = re.compile(r"decrypt:\s*matched=(\d+)\s+muted=(\d+)\s+of\s+(\d+)\s+synced=(\d+)\s+resyncs=(\d+)\s+desyncs=(\d+)")
HOPS    = re.compile(r"hops=(\d+)")
PIMI    = re.compile(r"pi-mi[=\s]+([0-9a-fA-Fx]+)")


def _seed(sid):
    import _common as C                           # the one seed check-value reader
    return C.seed_id(B.mon(sid, "cfg show", read_secs=8))


def run(ctx, args):
    mode  = args.get("mode", "real")
    secs  = min(int(args.get("secs", "14")), 20)
    base, step, n = args.get("base", "440000"), args.get("step", "25000"), args.get("n", "6")
    rxpad = int(args.get("rxpad", "14"))
    if mode not in ("real", "ctrl"):
        ctx.log("mode must be real|ctrl"); return 1

    s_tx, s_rx = _seed(B.TX_ID), _seed(B.RX_ID)
    ctx.log("  seeds: TX=%s RX=%s" % (s_tx, s_rx))
    if not s_tx or not s_rx or s_tx != s_rx:
        ctx.log("  ⛔ seeds missing/differ — run provision who=both first."); return 1

    # FH on (default): identical hop plan on both (an armed RX follows). fh=off: hop clear +
    # fixed channel, which ISOLATES decrypt-lock stability from the hop-gap resyncs.
    fh = args.get("fh", "on")
    if fh == "off":
        for sid in (B.TX_ID, B.RX_ID):
            B.mon(sid, "hop clear", read_secs=6); B.mon(sid, "rf freq %s" % base, read_secs=10)
    else:
        for sid in (B.TX_ID, B.RX_ID):
            B.mon(sid, "hop range %s %s %s" % (base, step, n), read_secs=8)
    for sid in (B.TX_ID, B.RX_ID):
        B.rtc_set_utc(sid)          # real UTC on both (agreement is what matters; never a dummy epoch)
    rr = {sid: int((RTC.search(B.mon(sid, "rtc", read_secs=6) or "") or [0, "0"])[1] if RTC.search(B.mon(sid,"rtc",read_secs=4) or "") else 0) for sid in (B.TX_ID, B.RX_ID)}
    for sid in (B.TX_ID, B.RX_ID):
        B.mon(sid, "voice enc on", read_secs=6)

    restore_rx = False
    if mode == "ctrl":
        # give the RX a WRONG seed so decrypt cannot lock — the control. Restored at teardown.
        ctx.log("  ── CONTROL: setting a WRONG RX seed (decrypt must FAIL) ──")
        B.mon(B.RX_ID, "hop seed deadbeefdeadbeefdeadbeefdeadbeefdeadbeefdeadbeefdeadbeefdeadbeef", read_secs=8)
        restore_rx = True

    rxwin = min(B.RX_LISTEN_MAX_S, secs + rxpad)
    box = {}
    def _rx(): box["rx"] = B.mon(B.RX_ID, "dmr2 rx d%d" % rxwin, read_secs=rxwin + 20, idle_gap=8.0) or ""
    ctx.log("")
    ctx.log("── ENCRYPTED + FH voice call (%s), NO hopclear — RX must decrypt ──" % mode)
    ctx.log("  ⚠ KEYS THE PA (enc/FH → dummy load)")
    th = threading.Thread(target=_rx, daemon=True); th.start()
    time.sleep(5.0)
    box["tx"] = B.mon(B.TX_ID, "dmr2 tx d%d" % secs, read_secs=secs + 30, idle_gap=3.0) or ""
    th.join(timeout=rxwin + 30)

    rx = box.get("rx", ""); tx = box.get("tx", "")
    txm = re.search(r"delivered=(\d+)\s+relayed=(\d+)\s+keyed=(\d+)ms", tx)
    ctx.log("  TX: %s" % (("delivered=%s relayed=%s keyed=%sms" % txm.groups()) if txm else "(no epilogue)"))
    dv = DELIV.search(rx); rxd = int(dv.group(1)) if dv else 0
    dm = DECRYPT.search(rx)
    hops = int((HOPS.search(rx) or [0, "0"])[1]) if HOPS.search(rx) else 0
    if dm:
        matched, muted, tot, synced, resyncs, desyncs = (int(dm.group(i)) for i in range(1, 7))
    else:
        matched = muted = tot = synced = resyncs = desyncs = -1
    ctx.log("  RX delivered=%d  FH hops=%d" % (rxd, hops))
    ctx.log("  DECRYPT: matched=%d muted=%d of %d  synced=%d resyncs=%d desyncs=%d"
            % (matched, muted, tot, synced, resyncs, desyncs))
    # Dump the RAW decrypt epilogue (mi_ehist Hamming histogram, comfort, mi_bad) so the muting can be attributed:
    # emit-gate (per-subframe nibble mismatch) vs confirm desync (superframe).
    for ln in rx.splitlines():
        # also the `acquire:` attribution (pi_anchors/mi_rej/phase_rej/reslips/mi_win/gapskip), untruncated to 400
        # characters, so the under-FH recovery can be attributed to a mechanism (mi_rej vs phase_rej vs slow re-lock)
        if re.search(r"decrypt:|acquire:|mi_ehist|mi_bad|comfort|pi-mi|rekey|reslip", ln):
            ctx.log("    raw| %s" % ln.strip()[:400])

    if restore_rx:
        ctx.log("  ── restoring RX seed to the provisioned value (RAM; flash was untouched) ──")
        B.mon(B.RX_ID, "hop seed stored", read_secs=8)
        rs = _seed(B.RX_ID)
        ctx.log("  RX seed after restore=%s (TX=%s) %s" % (rs, s_tx, "OK" if rs == s_tx else "⚠ MISMATCH — run provision who=both"))

    if mode == "real":
        # Gate on recovered plaintext, not the call-END sync flag. `synced` is the INSTANTANEOUS lock state read AFTER
        # the call (the TX un-keys -> a final desync -> synced=0 ALWAYS), so gating PASS on synced==1 would fail every
        # working decrypt (an n=3 interleaved control/test: all arms matched>0, synced=0 in every one). matched>0
        # (real plaintext, control-verified by mode=ctrl) is the charter criterion, the same one e2e_aesfh uses. Lock
        # STABILITY (synced/desyncs/recovery%) is REPORTED, not gated: it is the separate self-sync limit (the RX
        # re-acquires slowly after a hop-induced desync, so recovery is ~35% under FH though the decrypt is correct).
        rec = (100.0 * matched / tot) if tot else 0.0
        ok = (rxd > 0) and (matched > 0)
        verdict = (("PASS — ENCRYPTED VOICE DECRYPTED end-to-end (matched=%d = %.0f%% recovered; "
                    "lock-stability synced=%d desyncs=%d REPORTED not gated — the self-sync limit)"
                    % (matched, rec, synced, desyncs))
                   if ok else "CHECK — NO plaintext recovered (matched=0): decrypt never acquired")
    else:  # ctrl
        # A control PASSES only on a call that ARRIVED: with no key (or nothing delivered) the decrypt epilogue still
        # reads matched=0 synced=0, and "control correctly FAILED to decrypt" would be printed for an empty window.
        keyed = bool(txm) and int(txm.group(2)) > 0
        if not keyed or rxd <= 0:
            ok = False
            verdict = ("VOID — control: %s, so 'failed to decrypt' proves nothing"
                       % ("the TX did not key (relayed=0 / no epilogue)" if not keyed else "nothing was delivered"))
        else:
            ok = (matched <= 0) and (synced == 0)     # a wrong seed MUST NOT decrypt
            verdict = "PASS — control correctly FAILED to decrypt (matched=0)" if ok else "CHECK — control DECRYPTED with a wrong seed (!!)"
    ctx.log("")
    ctx.log("  ⇒ %s" % verdict)
    LAST.clear()
    LAST.update(mode=mode, delivered=rxd, matched=matched, muted=muted, tot=tot,
                synced=synced, desyncs=desyncs, hops=hops, ok=ok)
    ctx.record(kind="e2evoice_%s" % mode, relayed=(txm and int(txm.group(2))) or 0,
               sub_frames=max(matched, 0), rx_answered=(rxd > 0))
    return 0 if ok else 1

"""sctrecover — revive a radio whose SCT bank has stopped answering. NON-KEYING, NO_PREFLIGHT.

Why: `PREFLIGHT ... SCT boot-0 bank did not answer` fails EVERY recipe, including the ones that could fix it, so the
moment a bank goes silent the whole harness is locked out, and the documented recovery ("bank cycle -> power cycle")
needs someone at the desk. A monitor `reset` re-runs audio_boot_seq(), which does sct_reset_stock() + a full
sct_boot_stream(0) blob download: strictly stronger than the bank cycle preflight already tried, and it needs nobody.

Note: a silent bank is a firmware bug, not degradation. "Bank did not answer" is a bank the firmware HUNG (or an
erased image), never heat or wear: the SCT is a digital MCU (R-P5). So this recipe REPORTS what it did and what came
back; it does not "retry until it works" and it never reflashes the SCT image on its own (sctflash with yes_erase=1
is a deliberate decision, not an automatic one).

ESCALATION, cheapest first, stopping at the first success:
  1. B.sct_reinit()    — the non-destructive bank cycle preflight already tries
  2. monitor `reset`   — full boot: SCT reset + blob re-download + AT1846S + codec, then re-probe
  3. report that a POWER CYCLE is the remaining step (and that an erased image needs sctflash)
PASS (exit 0) = every requested radio's SCT answers V2.01.07BA.

Args: who=tx|rx|both (default both)  force=1 (re-initialise even an answering bank)
      inject=pd6 [who=tx|rx, default tx] (the DEATH DRILL: pulse PD6 behind the driver and require the whole
                 capture chain — boot-armed tape, E-02xx, frozen tape, saved scttape file, re-arm, SCT back)
"""
import os, sys, time
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import benchctl as B
# Note: inside benchctl.py, `B` is benchlib (that module does `import benchlib as B`). In a RECIPE, `B` is
# benchctl. So the SCT helpers preflight calls as B.sct_version/B.sct_reinit live in BENCHLIB, and reaching them
# from here needs benchlib explicitly. Copying a call across that boundary without checking which `B` it means
# makes this recipe report healthy radios as dead.
import benchlib as BL

RX_REQUIRED = False
NO_PREFLIGHT = True          # the whole point: run when preflight would refuse


def probe(sid, ctx=None):
    """-> the SCT version string, or None if the bank did not answer.

    Not `sct boot 0` and a "V2." token hunt: `sct boot 0` answers "17 01: APP LOADED, SCT running" and carries NO
    version string, so that probe returns None for a perfectly healthy bank. BL.sct_version() is how preflight asks,
    so it is how this asks (R-S1)."""
    try:
        from mon_client import Mon
        port = B.resolve(sid)
        if port is None:
            if ctx:
                ctx.log("    %s is not enumerated" % sid)
            return None
        v = BL.sct_version(Mon(port))
    except Exception as ex:
        if ctx:
            ctx.log("    probe raised: %s" % ex)
        return None
    if ctx:
        ctx.log("    sct_version -> %s" % (v or "<no answer>"))
    return v


def reinit(sid, ctx=None):
    """The non-destructive bank cycle preflight uses. Again B's, not a reimplementation."""
    try:
        from mon_client import Mon
        port = B.resolve(sid)
        if port is None:
            return None
        v = BL.sct_reinit(Mon(port))
    except Exception as ex:
        if ctx:
            ctx.log("    reinit raised: %s" % ex)
        return None
    if ctx:
        ctx.log("    sct_reinit -> %s" % (v or "<no answer>"))
    return v


def wait_back(sid, ctx, t0, deadline=60):
    """Back from the reset sent at t0, and REALLY rebooted (_common.back_after_reset)."""
    import _common as C
    while time.time() - t0 < deadline:
        time.sleep(2)
        try:
            r = C.back_after_reset(sid, t0)
            if r:
                ctx.log("    back after %.0f s" % (time.time() - t0))
                return True
        except Exception:
            pass
    return False


def _drill_pd6(ctx, sid):
    """DEATH DRILL: prove the SCT-death capture END TO END on hardware. Kill the SCT by pulsing PD6, its reset line,
    low BEHIND the driver, let the firmware's own silent-SCT reload find and recover it, then require every link of
    the capture chain:
      1 the tape was ARMED by boot (nobody armed it here)      2 an SCT-class fault E-02xx was raised
      3 the tape FROZE on that fault                            4 the harness saved scttape-*.txt WITH records
      5 the tape was RE-ARMED for the next death                6 the SCT answers V2.01.07BA again
    This proves the INSTRUMENT, not the cause of a natural death: an injected reset is not a natural one.
    Note: a PD6 reset makes the SCT send NO frame (no 0x17 report; PD5 held with a stale word; it self-boots from its
    own flash ~15 s later). Stock's recovery is driven by the SCT's 0x17 REPORT, so steps 2-3 do not fire on this
    injection BY DESIGN: "NOT FROZEN" here is the correct result, not a broken capture. What this drill proves: 1
    (boot-armed), 5 (re-arm), 6 (recovery), and the post-pulse tape (what the SCT said)."""
    import glob, re as _re
    ok = True
    st = B.mon(sid, "sct tape stat", read_secs=10) or ""
    armed = "ARMED" in st and "fault-trigger armed" in st
    ctx.log("  1 tape before: %s -> %s" % (" ".join(st.split())[:90], "ARMED by boot" if armed else "⛔ NOT ARMED"))
    if not armed:
        return False                     # injecting with no capture would destroy evidence for nothing
    f0, _ = B.parse_faults(B.mon(sid, "fault", read_secs=10))
    ctx.log("  inject: PD6 low (SCT reset) behind the driver, then high")
    # `c/s D 6` are refused (PD6 is an owned control pin, mon.h): the deliberate pulse goes through raw `mw` on GPIOD
    # BSRR (0x40011410; bit 22 = BR6 = low, bit 6 = BS6 = high), the console's explicit escape.
    B.mon(sid, "mw 40011410 400000", read_secs=6)
    B.mon(sid, "mw 40011410 40", read_secs=6)
    # Observe first, before anything talks to the chip: the boot-armed tape records every HPI byte both ways, so
    # ~10 s after the pulse it shows directly whether the SCT announced itself (0x17/0x01 on PD5) and whether the idle
    # firmware read anything at all. Saved, then re-armed (the save helper's contract).
    time.sleep(10)
    ctx.log("  observe: whole HPI tape 10 s after the pulse, BEFORE any probe (what the SCT said, what we read)")
    B.save_sct_tape(sid, "post-pd6", ctx)
    # An IDLE radio does not notice its SCT die: detection needs SCT traffic (an idle radio can sit 73 s silent and
    # undetected). Send what a preflight, or any real use, sends, once, and let the firmware react.
    time.sleep(3)
    ctx.log("  SCT traffic (one probe, as a preflight would: idle cannot detect a death on its own)")
    probe(sid, ctx)
    frozen, t0 = "", time.time()
    while time.time() - t0 < 45:         # the service's silent-SCT detection + reload, measured in seconds
        time.sleep(3)
        st = B.mon(sid, "sct tape stat", read_secs=10) or ""
        if "FROZEN" in st:
            frozen = st
            break
    f1, last = B.parse_faults(B.mon(sid, "fault", read_secs=10))
    raised = f0 is not None and f1 is not None and f1 > f0
    ctx.log("  2 faults %s -> %s last=E-%s : %s" % (f0, f1, last, "E-02xx RAISED" if raised and last.startswith("02")
                                                    else "⛔ no SCT-class fault"))
    ok &= raised and last.startswith("02")
    ctx.log("  3 tape after %.0f s: %s" % (time.time() - t0, " ".join(frozen.split())[:100] if frozen else "⛔ NOT FROZEN"))
    ok &= bool(frozen)
    B.save_fault_ring(sid, "pd6drill")    # the harness path under test: ring + tape saved, tape re-armed
    files = glob.glob(os.path.join(ctx.dir, "scttape-%s-*-pd6drill.txt" % sid))
    recs = 0
    if files:
        recs = sum(1 for ln in open(files[0], errors="replace") if _re.match(r"\s*\d+\s+\d+\s+[IO]\s+[0-9a-fA-F]{2}", ln))
    ctx.log("  4 saved: %s (%d wire records)" % (os.path.basename(files[0]) if files else "⛔ NO scttape file", recs))
    ok &= recs > 0
    st = B.mon(sid, "sct tape stat", read_secs=10) or ""
    rearmed = "fault-trigger armed" in st and "FROZEN" not in st
    ctx.log("  5 re-armed: %s" % ("yes" if rearmed else "⛔ NO — " + " ".join(st.split())[:80]))
    ok &= rearmed
    v = probe(sid, ctx)
    ctx.log("  6 SCT after: %s" % (v or "⛔ silent"))
    ok &= v == "V2.01.07BA"
    return ok


def run(ctx, args):
    if args.get("inject") == "pd6":
        sid = {"tx": B.TX_ID, "rx": B.RX_ID}[args.get("who", "tx")]
        ctx.log("=== SCT DEATH DRILL on %s (injected — proves the capture, not the natural cause) ===" % sid)
        ok = _drill_pd6(ctx, sid)
        ctx.log("=> %s" % ("CAPTURE CHAIN PROVEN end to end" if ok else "CAPTURE CHAIN BROKEN (see the ⛔ above)"))
        return 0 if ok else 1
    who = args.get("who", "both")
    sids = {"tx": [B.TX_ID], "rx": [B.RX_ID], "both": [B.TX_ID, B.RX_ID]}[who]
    bad = []
    for sid in sids:
        ctx.log("=== %s ===" % sid)
        v = probe(sid, ctx)
        if v and args.get("force"):
            # force=1: "answering" is not "correctly configured". A bank can answer its version query perfectly while
            # holding WRONG CONFIG (e.g. OOBE thresholds left at 0xFFFF, SQ_LEVEL 0x6c reading a pegged 0x7fff, by a
            # `sq measure open` whose restore did not take: a bare 0x6c write is not stock's sequence; stock brackets
            # it with CARRIER_READY), and the version probe then says "nothing to do".
            # A monitor `reset` re-runs audio_boot_seq(): sct_reset_stock() + a full sct_boot_stream(0), which
            # restores the boot configuration wholesale. That is the safe way back to a known state, notably WITHOUT
            # sending a standalone field 0x19, which crashes the SCT (the crash is the feed MECHANISM, not the value).
            ctx.log("  step 0: SCT answers %s but force=1 — re-initialising anyway (answering is not "
                    "correctly configured)" % v)
        elif v:
            ctx.log("  step 0: SCT already answering — %s (nothing to do)" % v)
            if v != "V2.01.07BA":
                ctx.log("  ⚠ but it is NOT V2.01.07BA — measurements on this bank are not comparable")
                bad.append("%s on %s" % (v, sid))
            continue

        ctx.log("  step 1: bank silent. Non-destructive BANK CYCLE (B.sct_reinit — the same one")
        ctx.log("          preflight uses)…")
        v = reinit(sid, ctx)
        if v:
            ctx.log("  ✅ recovered by the bank cycle — %s" % v)
            continue

        ctx.log("  step 2: still silent. Monitor `reset` (re-runs audio_boot_seq: SCT reset + full")
        ctx.log("          blob re-download + AT1846S + codec)…")
        t_reset = time.time()
        try:
            B.mon(sid, "reset", read_secs=3)
        except Exception:
            pass
        if not wait_back(sid, ctx, t_reset):
            ctx.log("  ⛔ %s did not come back from reset within 60 s" % sid)
            bad.append("%s did not re-enumerate" % sid)
            continue
        v = probe(sid, ctx)
        if v:
            ctx.log("  ✅ recovered by the reset — %s" % v)
            if v != "V2.01.07BA":
                ctx.log("  ⚠ NOT V2.01.07BA")
                bad.append("%s on %s" % (v, sid))
            continue

        ctx.log("  ⛔ STILL SILENT after a reload and a full reset.")
        ctx.log("     Remaining, in order, and both are OPERATOR decisions:")
        ctx.log("       - POWER CYCLE the radio (the documented next step after a bank cycle)")
        ctx.log("       - if it boots but answers no field query, the SCT image is ERASED, not flaky:")
        ctx.log("         tools/sct_doflash.py <...V2_01_07BA...hex>, then `benchctl run sctflash who=<tx|rx>`"
                " probe=1 / image=<name> yes_erase=1 (%s)" % sid)
        bad.append("%s still silent" % sid)

    ctx.log("")
    if bad:
        ctx.log("── VERDICT: NOT RECOVERED ── %s" % "; ".join(bad))
        ctx.record(rx_required=False, radio=sids[0], action="sctrecover", relayed=1, verified=False,
                   note="; ".join(bad))
        return 1
    ctx.log("── VERDICT: OK ── every requested radio's SCT answers V2.01.07BA.")
    ctx.record(rx_required=False, radio=sids[0], action="sctrecover", relayed=1, verified=True,
               note="all banks answering")
    return 0

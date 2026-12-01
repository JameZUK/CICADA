"""earsetup — stage BOTH radios for a MANUAL AESFH ear test, then stop without keying.

Why: to key by hand and hear whether audio works end to end using FH and AES. This recipe does the SETUP and the
QUALIFICATION; the person at the bench supplies the PTT press and the ear. It never keys the PA.

Warning: AESFH is the restricted combination, dummy load only. Encrypted emissions and frequency hopping are what the
charter restricts (FCC Part 97 and equivalents); plain DMR on 70 cm is not. This recipe refuses to run unless
`loads=1` is passed, so that the confirmation that the bench is terminated is recorded in the run log rather than
assumed.

WHAT IT SETS, AND WHY EACH PIECE IS LOAD-BEARING
  * freq / mode / enc / seed come from `provision` and are only CHECKED here, not rewritten. The seed especially: AES
    is derived from a shared root seed, so two radios with DIFFERENT seeds key, transmit and receive perfectly and
    decode nothing, which looks exactly like a broken radio. The seed CRC is compared BETWEEN the two radios and both
    are printed.
  * the hop set is the one thing provision does not do. `fh_enabled()` in mode_dmr.inc.c is literally
    `hop_N() != 0`, so setting a range IS arming FH. It must be IDENTICAL on both ends for the same
    reason the seed must: the channel is derived, not signalled, so a mismatched set is a wrong key
    with extra steps. The readback is compared string-for-string and a mismatch is a REFUSAL.
  * `hop range` is bounds-checked in firmware: UHF 400000-480000 kHz, step 1000-1000000 Hz,
    count 1-2000, and one range may not cross the VHF/UHF divide because the calibration differs.
    A refusal is surfaced, not swallowed.
  * it clears each radio's fault ring, re-tunes to the base, and persists the band plan (`plan save`) so a power
    cycle does not silently drop FH.

WHAT IT DELIBERATELY DOES NOT DO
  * it does not start a listen loop on the RX. A console command holds g_bus for its whole span, which starves the
    service thread that drives the audio gate, i.e. the very thing an ear test is listening for. The RX is left
    BOOT-ARMED in background DMR RX, which is what a real radio does and what the ear test should hear.
  * it does not key, so it cannot prove TX sustains. TX sustain can be intermittent on a fresh radio and never
    recover on a stale one, so the prompt says plainly: if the first press produces nothing, reflash rather than
    pressing again.

fh=0, the bisect that matters. An autonomous dmr2rx A/B with NO HOP SET AT ALL can pass (relayed=337,
delivered=402, decoded=402), so the one variable between "autonomous works" and "manual is silent" is FH, and FH
ACQUISITION is the known weak point: the SCT needs a CONTIGUOUS window for its FIRST frame sync, and mid-call hopping
is separately proven. `fh=0` stages AES-only by CLEARING the hop set, so one manual press separates:
    audio with fh=0  -> the AES voice path reaches the SPEAKER; the fault is FH ACQUISITION.
    silent with fh=0 -> not FH at all; look at the background RX service and the audio gate
                        (PA7/unmute). dmr2rx measures COUNTERS and does not prove sound comes out, and a
                        console listen loop's bus starvation means it cannot even exercise the gate.

Exit 0 = READY (seed, plan content, live frequency and hop set agree on both); 1 = refused or NOT READY.

Args: loads=1 (REQUIRED — confirms dummy loads are fitted)
      [fh=1]  1 = arm frequency hopping (default), 0 = AES only, hop set CLEARED
      [base=440000] [step=25000] [count=8]   the hop set, in kHz / Hz / channels
"""
import re

import benchctl as B

RX_REQUIRED = False

SEEDCRC = re.compile(r"seed(?:crc)?\s*=?\s*(0x[0-9a-fA-F]+)")
LIVEFRQ = re.compile(r"LIVE:\s*freq=(\d+)kHz")
# Compare the plan CONTENT, not the digest and not the whole `plan show` line. The line STARTS with a save counter
# ("plan v0.5" vs "v0.4"), so identical plans read as different; and the firmware computes the digest as
#     aesfh_cfg_digest(dig, g_hseed, bp_version(), blob, bn)      (bandplan_store.inc.c)
# i.e. THE SAVE COUNTER IS AN INPUT TO THE DIGEST. That is correct for its real job (bandplan_wire advertises
# {version, digest} for anti-rollback, so the digest authenticates a specific VERSION of a plan), but it does not
# answer "do these two radios hold the same hopset", and it drifts further apart on every save, because this recipe
# saves on both ends each run (three runs with an IDENTICAL range gave six different digests). The content is in the
# same line. Making the versions agree is the plan SYNC protocol's job, not a precondition for an ear test.
PLANBODY = re.compile(r"(ranges=\d+\s+hopset\s+N=\d+.*?)\s+digest=", re.S)
PLANVER = re.compile(r"plan\s+(v\d+\.\d+)")
# the version and digest are read for the log only (they are not expected to match; see above)
PLANDIG = re.compile(r"digest=([0-9a-fA-F]+)")
HOPLINE = re.compile(r"range set:.*|hopset.*|N\s*=\s*\d+")


def _ask(sid, cmd, secs=20):
    return " ".join((B.mon(sid, cmd, read_secs=secs) or "").split())


def run(ctx, args):
    if str(args.get("loads", "")) != "1":
        ctx.log("⛔ REFUSED: AESFH (encrypted + frequency hopping) is restricted and must go into a")
        ctx.log("   DUMMY LOAD. Pass loads=1 to record that the bench is terminated: every antenna port on a")
        ctx.log("   dummy load, or attenuators into a receiver, so no encrypted or hopping emission is ever")
        ctx.log("   radiated (docs/bench/safety.md). Nothing was sent to either radio.")
        return 1

    fh = str(args.get("fh", "1")) != "0"
    base = int(args.get("base") or 440000)
    step = int(args.get("step") or 25000)
    count = int(args.get("count") or 8)
    ctx.log("earsetup: staging a MANUAL AESFH ear test. PA is never keyed by this recipe.")
    ctx.log("  operator confirmed DUMMY LOADS FITTED (loads=1)")
    if fh:
        ctx.log("  FH ARMED — hop set to apply on BOTH: base=%d kHz step=%d Hz count=%d" % (base, step, count))
    else:
        ctx.log("  FH OFF (fh=0) — AES ONLY, hop set CLEARED on both. This is the BISECT: it matches")
        ctx.log("    the configuration the autonomous dmr2rx A/B passes in, so a silent RX here is NOT")
        ctx.log("    about frequency hopping.")

    ok = True
    state = {}
    for nm, sid in (("TX", B.TX_ID), ("RX", B.RX_ID)):
        ctx.log("")
        ctx.log("--- %s (%s) ---" % (nm, sid))
        idl = _ask(sid, "id")
        ctx.log("  id : %s" % idl[:110])
        # Clear the fault ring before the test: a stale since-boot total on the radio's screen is indistinguishable
        # from a live fault (an "E-0302 X3" can sit on screen while every run reports +0 new and every re-tune PLL
        # LOCKED). Clearing re-baselines, so any fault seen during the ear test was RAISED BY THE TEST, which is the
        # only way an ear result can be qualified. benchctl's own preflight baseline is separate and unaffected.
        fc = _ask(sid, "fault clear", secs=20)
        ctx.log("  fault clr-> %s" % fc[:100])
        # Note: the SCT gate is not optional: V2.01.05 does not emit field 0x77 and the encrypted AMBE
        # relay is a NEWER baseband feature, so an ear test on the wrong bank is not comparable (R-B6).
        cfg = _ask(sid, "cfg")
        ctx.log("  cfg: %s" % cfg[:150])
        m = SEEDCRC.search(cfg)
        f = LIVEFRQ.search(cfg)
        state[nm] = {"seed": m.group(1).lower() if m else None,
                     "live": int(f.group(1)) if f else None}
        # Re-tune to the base before handing over: comparing the seed and the hop SET is not comparing the actual
        # tuning. RAM-resident hop residue can leave one radio LIVE on a hop channel (440075 kHz) while the other
        # sits on 440000, and for a COLD acquisition that matters: the RX has to catch the TX's FIRST burst, and the
        # SCT needs a contiguous window for that first frame sync. Two ends starting 75 kHz apart is a plausible
        # silent call all by itself.
        if not m:
            ctx.log("  ⚠ no seed CRC in `cfg` — cannot prove both ends share a root seed")
            ok = False

        if fh:
            r = _ask(sid, "hop range d%d d%d d%d" % (base, step, count), secs=25)
            ctx.log("  hop range -> %s" % r[:140])
            if "REFUSED" in r:
                ctx.log("  ⛔ the firmware REFUSED the range (bounds-checked). Fix the args.")
                ok = False
        else:
            r = _ask(sid, "hop clear", secs=25)
            ctx.log("  hop clear -> %s" % r[:140])
        # The retune must FOLLOW the hop-set change, not precede it. While a hop set is armed the idle service keeps
        # walking the schedule, so a tune made BEFORE `hop clear` is undone by the next hop tick (`rf freq 440000`
        # -> "tuned 440000", and two seconds later `cfg` reads LIVE 440025 on one radio and 440125 on the other).
        # Clear (or set) the hop first, then tune: then the tune is the last word.
        if base:
            rt = _ask(sid, "rf freq d%d" % base, secs=25)
            ctx.log("  rf freq   -> %s" % rt[:120])
            cfg2 = _ask(sid, "cfg")
            f2 = LIVEFRQ.search(cfg2)
            state[nm]["live"] = int(f2.group(1)) if f2 else None
            ctx.log("  live freq -> %s kHz" % state[nm]["live"])
        # Persist it. `hop range` writes the band plan in RAM only. Unplugging USB leaves the radio up on battery and
        # the set survives, but a POWER CYCLE would silently drop FH, and the next key would go out with encryption
        # ON and hopping OFF with nothing on screen or on the air to say so. `plan save` removes the failure mode.
        sv = _ask(sid, "plan save", secs=25)
        ctx.log("  plan save-> %s" % sv[:120])
        rb = _ask(sid, "hop", secs=25)
        ctx.log("  hop      -> %s" % rb[:140])
        pl = _ask(sid, "plan show", secs=25)
        ctx.log("  plan show-> %s" % pl[:140])
        state[nm]["hop"] = rb
        pb = PLANBODY.search(pl)
        pv = PLANVER.search(pl)
        pdg = PLANDIG.search(pl)
        state[nm]["plan"] = " ".join(pb.group(1).split()) if pb else None
        state[nm]["planver"] = pv.group(1) if pv else "?"
        state[nm]["plandig"] = pdg.group(1).lower() if pdg else "?"

    ctx.log("")
    ctx.log("-- CROSS-CHECKS (a mismatch here is a WRONG KEY, not a broken radio) --")
    st, sr = state.get("TX", {}).get("seed"), state.get("RX", {}).get("seed")
    if st and sr and st == sr:
        ctx.log("  ✅ root seed CRC matches on both: %s" % st)
    else:
        ctx.log("  ⛔ SEED MISMATCH  TX=%s RX=%s — AES will decode NOTHING. Run `provision`." % (st, sr))
        ok = False
    pt, pr = state.get("TX", {}).get("plan"), state.get("RX", {}).get("plan")
    if not fh:
        ctx.log("  · band-plan digest not compared (fh=0: the hop set is cleared, so the persisted"
                " plan does not participate in this test) — TX=%s RX=%s" % (pt, pr))
    elif pt and pt == pr:
        ctx.log("  ✅ persisted band-plan CONTENT identical on both: %s" % pt)
        ctx.log("     (versions TX=%s RX=%s, digests TX=%s RX=%s — these embed the save counter by"
                " design and are NOT expected to match; see bandplan_store.inc.c)"
                % (state.get("TX", {}).get("planver"), state.get("RX", {}).get("planver"),
                   state.get("TX", {}).get("plandig", "")[:8],
                   state.get("RX", {}).get("plandig", "")[:8]))
    else:
        ctx.log("  ⛔ BAND-PLAN CONTENT DIFFERS  TX=%s RX=%s — FH would be mismatched on a power"
                " cycle even if the live set matches now." % (pt, pr))
        ok = False
    lt, lr = state.get("TX", {}).get("live"), state.get("RX", {}).get("live")
    if lt and lr and lt == lr:
        ctx.log("  ✅ both radios LIVE on %d kHz (re-tuned to the base, not merely configured)" % lt)
    else:
        ctx.log("  ⛔ LIVE FREQUENCY DIFFERS  TX=%s RX=%s kHz. The ends start on different channels,"
                " so a COLD acquisition has to get lucky. This is hop residue in RAM." % (lt, lr))
        ok = False
    ht, hr = state.get("TX", {}).get("hop", ""), state.get("RX", {}).get("hop", "")
    if ht and ht == hr:
        ctx.log("  ✅ hop set identical on both")
    else:
        ctx.log("  ⛔ HOP SET DIFFERS — the channel is DERIVED, not signalled, so this behaves exactly")
        ctx.log("     like a wrong key. TX=%s" % ht[:60])
        ctx.log("                       RX=%s" % hr[:60])
        ok = False

    ctx.log("")
    if ok:
        ctx.log("-- READY. Over to the operator. --")
        ctx.log("  BIDIRECTIONAL: KEY EITHER RADIO, LISTEN ON THE OTHER. This")
        ctx.log("    recipe applies the SAME freq / seed / mode / hop state to BOTH in one loop, and")
        ctx.log("    both boot-arm into background DMR RX, so the link is symmetric. The 'tx'/'rx'")
        ctx.log("    names are only benchctl's labels for which port is which — they are NOT roles.")
        ctx.log("  1. Whichever radio you are NOT keying: leave it alone, just listen. It is already armed.")
        ctx.log("  2. On the one you ARE keying: press and HOLD PTT, speak, release. Keep it under the PA")
        ctx.log("     interlock (%d s, MP_PA_INTERLOCK_S)." % B.PA_INTERLOCK_S)
        ctx.log("     Then swap and key the other one — both directions are worth testing, because a")
        ctx.log("     link that works one way and not the other localises the fault to ONE radio.")
        if fh:
            ctx.log("  3. Expect on the RX: it unmutes and you hear decrypted voice. The screen's FH row")
            ctx.log("     should show RUN n while the call is up.")
        else:
            ctx.log("  3. FH is OFF and AES is ON — a straight encrypted DMR call on 440.000.")
            ctx.log("     AUDIO HERE => the AES voice path reaches the speaker, and the earlier silence")
            ctx.log("     was FH ACQUISITION. SILENT HERE => not FH; it is the background RX service or")
            ctx.log("     the audio gate (PA7/unmute), which dmr2rx's counters have never proven.")
        ctx.log("  ⚠ IF THE FIRST PRESS PRODUCES NOTHING, DO NOT JUST PRESS AGAIN — TX sustain")
        ctx.log("     is intermittent on a fresh radio and NEVER recovers on a stale one. Reflash both")
        ctx.log("     and retry, one press per flash, or the retry is measuring the wedged state.")
        ctx.log("  ⚠ ACQUISITION is the known weak point, not the hop itself: the SCT needs a")
        ctx.log("     CONTIGUOUS window for its FIRST frame sync, and the FH acquisition schedule ships")
        ctx.log("     INERT. Mid-call hopping is proven (17 time-locked hops per call). So a silent RX")
        ctx.log("     is most likely a FIRST-SYNC failure — a known gap, not a new fault.")
    else:
        ctx.log("-- NOT READY — fix the ⛔ items above before keying. --")
    ctx.record(rx_required=False, kind="earsetup", relayed=1, sub_frames=0, rx_answered=True,
               hop_base=base, hop_step=step, hop_count=count, ready=(1 if ok else 0))
    return 0 if ok else 1

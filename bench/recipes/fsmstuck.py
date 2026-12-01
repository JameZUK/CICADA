"""fsmstuck — is the SCT left in ACTIVE-DECODE (PM=0x02) instead of HUNT (0x82) once the
background service owns the radio? Read the chip, no flash, no hypothesis.

THE MECHANISM, from source (mode_dmr.inc.c), which this run either confirms or refutes:
    g_dmr_rxtrans is the RX call FSM: 0 = hunt, 1 = 40:18 sent awaiting SLOT_FOUND, 2 = active.
    0 -> 1   on NEW_EVENT 0x0c/0x10 (carrier)
    1 -> 0   on 0x0d/0x08/0x11, AND IT SENDS PM=0x82 HUNT
    -> 2     on SLOT_FOUND: PM=0x02 ACTIVE + WORK_MODE 0x03 + VOCODER_IO 0xa3 (deliver setup)
    AT STATE 2 THE TEARDOWN IS GUARDED OUT: the 0x0d arm is `else if (g_dmr_rxtrans == 1 ...)`,
    deliberately, so a transient sync loss cannot kill a live call. Nothing else returns state 2
    to 0, and nothing else sends PM=82.
Only TWO things restore it: rx_run's prologue (`g_dmr_rxtrans = 0`) and dmr_drv_rx_leave's table. The background
service calls neither; dmr_rx_state_reset(), which the service does call, does not touch g_dmr_rxtrans.

PREDICTION: after one call completes, the service's radio sits at trans=2 with the SCT in ACTIVE-DECODE RELAY, i.e.
NOT HUNTING. It therefore never syncs a new transmission, never asserts HPI_RDY, and chan_d_recv returns not-ready
every time: cd-notready 100.0% with slot-found +0 and rx-events +0. The console is immune because rx_run resets the
state AND enter() sends PM=0x82 every listen.

The measurement this explains (FH cleared and proven on channel, same radios minutes apart): the console delivered
243-244 on 6 of 6 cells; the service delivered +0 with cd-notready +1254/+1254 and +1260/+1260. FH, the stash, DMR
entry, g_bus ownership and a poisoning listen were ruled out.

WHAT THIS READS. `sct get 1a` asks the SCT for PROCESS_MODE — the chip's own answer, not our
shadow. Three states, one command:
    after a console listen + hand-back   expect 0x82 HUNT  (the console re-arms)
    in the service's steady state        expect 0x02       <- THE PREDICTION
    plus `dmr2 stat` trans alongside, so the MCU's belief and the chip's state are read together.

Reads only, apart from the one PA key (`secs`, plain, dummy load) that creates the completed call whose leftovers are
the whole point. VOID (exit 1) when a radio is off channel, the getter control fails or the console call does not
deliver; otherwise the READ line says CONFIRMED, REFUTED or NO RESULT (n=1: a direction-finder, not a verdict).

Args: secs=14  base=440000
"""
import os, re, sys, time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import _common as C

RX_REQUIRED = True


def _get(B, rx, fld):
    """`sct get <fld>` -> (value_after_the_field_id, raw_text).

    Note: parse by position. sct_show_reply prints `[type0xNN: f0 f1 f2 ...]` where f0 IS THE FIELD ID and f1 is its
    value. The last hex token on the line is not the value (it reads 0x01 for PROCESS_MODE, neither HUNT nor
    ACTIVE). Anchor on the field id that was asked for."""
    raw = B.mon(rx, "sct get 0x%02x" % fld, read_secs=20, idle_gap=6) or ""
    for ln in raw.splitlines():
        if "reply" not in ln:
            continue
        for body in re.findall(r"\[type0x[0-9a-fA-F]{2}:([^\]]*)\]", ln):
            toks = body.split()
            for i, t in enumerate(toks):
                if len(t) == 2 and int(t, 16) == fld and i + 1 < len(toks):
                    return toks[i + 1].lower(), " ".join(raw.split())
    return None, " ".join(raw.split())


def _pm(B, ctx, rx, when):
    """Read PROCESS_MODE from the CHIP and trans from the MCU, together."""
    val, raw = _get(B, rx, 0x1a)
    st  = B.mon(rx, "dmr2 stat", read_secs=25, idle_gap=6) or ""
    m = re.search(r"trans=(\d+)", st)
    trans = m.group(1) if m else "?"
    name = {"82": "HUNT", "02": "ACTIVE", "03": "?0x03", "00": "idle/0"}.get((val or ""), "")
    ctx.log("  %-28s PROCESS_MODE(chip)=0x%s %-7s  trans(MCU)=%s"
            % (when, (val or "??"), name, trans))
    ctx.log("        raw| " + raw[:150])
    return (val or ""), trans


def run(ctx, args):
    import benchctl as B

    secs = max(6, min(30, int(args.get("secs", "14"))))
    base = int(args.get("base", "440000"))
    rx   = B.RX_ID

    ctx.log("fsmstuck: is the SCT left in ACTIVE-DECODE instead of HUNT under the service?")
    ctx.log("  ⚠ KEYS THE PA once (%d s, dummy load) to create the completed call this is about." % secs)

    if not C.hop_clear_verify(ctx, want=base):
        ctx.log("  ⛔ VOID: a radio is not on %d kHz even after `hop clear`." % base)
        return 1

    # ── 0. PROVE THE GETTER ON A KNOWN FIELD FIRST. sct.inc.c's own docstring demands it: "a GET
    #      that cannot read something whose value we already know is not a GET". MOD_GAIN 0x2c is
    #      0x0dac on both bench radios, so the reply must carry 0d.
    mg, mgraw = _get(B, rx, 0x2c)
    ctx.log("  getter control: sct get 2c -> 0x%s   (MOD_GAIN, must be 0d — 0x0dac on both radios)"
            % (mg or "??"))
    ctx.log("        raw| " + mgraw[:150])
    if mg != "0d":
        ctx.log("  ⛔ VOID: the GET cannot read a field whose value we already know, so nothing it")
        ctx.log("     says about PROCESS_MODE means anything. Fix the instrument first.")
        return 1

    # ── 1. baseline: whatever the radio is sitting in right now ────────────────────────────────
    v0, t0 = _pm(B, ctx, rx, "BEFORE anything")

    # ── 2. one console call. This BOTH proves the link and creates the state under test: the
    #      listen promotes the FSM to trans=2 (SLOT_FOUND) and hands back without clearing it.
    ctx.log("  one console call (also the positive control — it must deliver):")
    rec = C.clean_call(ctx, secs=secs, rxpad=6, plain=True, prep=True)
    delivered = rec.get("sub_frames")
    ctx.log("    delivered=%s relayed=%s" % (delivered, rec.get("relayed")))
    if not delivered:
        ctx.log("  ⛔ VOID: the console call did not deliver, so nothing below describes a")
        ctx.log("     post-successful-call state. Fix the link before reading this.")
        return 1

    # ── 3. the read that matters: hand-back has happened, the service now owns the radio ───────
    v1, t1 = _pm(B, ctx, rx, "AFTER the call (service owns)")
    time.sleep(8.0)                      # let the service tick several windows
    v2, t2 = _pm(B, ctx, rx, "+8 s of service ticking")

    ctx.log("-- READ --")
    if v1 == "02" or v2 == "02":
        ctx.log("  ⇒ CONFIRMED: the chip is left in PROCESS_MODE 0x02 (ACTIVE-DECODE), NOT 0x82 (HUNT),")
        ctx.log("    with trans=%s/%s on the MCU side. It is not hunting, so it cannot sync a new call —" % (t1, t2))
        ctx.log("    which is exactly the measured cd-notready 100%, slot-found +0, rx-events +0.")
        ctx.log("    FIX: dmr_rx_state_reset() must clear g_dmr_rxtrans AND the service's takeover must")
        ctx.log("    return the SCT to HUNT, the way rx_run's prologue + enter() do for the console.")
    elif v1 == "82" or v2 == "82":
        ctx.log("  ⇒ REFUTED: the chip IS in HUNT (0x82) under the service, trans=%s/%s. Being left in" % (t1, t2))
        ctx.log("    active-decode is NOT the mechanism; the receiver is hunting and still hears nothing.")
    else:
        ctx.log("  ⇒ NO RESULT: PROCESS_MODE read back as 0x%s / 0x%s — neither HUNT nor ACTIVE." % (v1, v2))
        ctx.log("    The getter or the parse is wrong; fix the instrument before concluding anything.")
    ctx.log("  (baseline before the call was 0x%s, trans=%s)" % (v0, t0))
    ctx.log("  ⚠ n=1. A direction-finder for a firmware change, not a verdict.")
    return 0

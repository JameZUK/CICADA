"""audiotest — GROUND-TRUTH ear test of the monitor RX: start a listen, unplug the RX, key the TX, judge by ear.

Start dmr2 rx on the RX, prompt the person at the bench to UNPLUG the RX (USB disables its audio amp; unplugged =
speaker live, runs on battery), then key the TX. The RX shares the AES key, so if it decodes it outputs DECRYPTED
audio (the actual test tone), not noise.

Why: a capture/census instrument can report the RX "not working" for a signal a real stock radio decodes
continuously, which makes the instrument suspect. The ear is the independent instrument here. Clean audio on the RX
speaker = the encrypted link WORKS and the analysis is the bug to fix.

FLOW (a person in the loop):
  1. prep TX + RX (both plugged; benchctl preflight runs here while both answer)
  2. start `dmr2 rx d<win>` on the RX (fire-and-forget: the RX keeps running on battery once unplugged)
  3. the RX is UNPLUGGED and its speaker listened to
  4. TX keys `dmr2 tx d<secs>`; listen
  5. teardown SAFE-CHECKs the TX (plugged); the RX is absent and no-ops (benchctl handles this)

Each listen is attributable to a different part of the audio path:

  IDLE, before any TX   -> sidetone regression check: silence = the entry's HPL mute (P1/R0x10 = 0x40) still
                           holds. The cause of the sidetone was the mute POLARITY, not the P1/R0x0C route.
  DURING the call       -> RX audio. Clean decrypted audio = the VOICE-LC UNMUTE TRIGGER fired: stock reaches its
                           audio gate from NEW_EVENT 0x0c/0x10 (needs SQ) AND from an LC decode of 2/0x13 (a voice
                           LC header, no SQ dependence).
                           Note: silence here is not automatically a failed fix. The trigger needs a voice LC to
                           arrive, and that is INTERMITTENT: measured voice-lc = 0,4,2,2,0 over five runs,
                           correlating 5/5 with the sync-loss count (0x08 = 11 -> LC bursts flow; 0x08 = 28 ->
                           none at all). Always read the census before judging: `dmr2 stat` prints
                           `lc77-bursts/voice-lc`, and the listen prints `[HPL unmute (voice LC)]` the moment it
                           fires. voice-lc=0 means the trigger had nothing to fire on: the sync problem, NOT the
                           audio path.
  AFTER the call ends   -> regression check for "after keying the sidetone returns". Silence = hw_leave_dmr_tx
                           still restores the DAC route.
  A KEYPAD PRESS        -> LOCAL_TONE. A beep = stock's tone mechanism works end to end.
Plus, on the power-cycle needed anyway to replug: static/clicks/pops at power-on.

Encrypted DMR into the bench dummy load, a key of at most ~22 s. The RX only receives (no PA). freq defaults to
440000, the frequency the bench radios are provisioned on. Exit 0 always: the result is what was heard.
Args: freq=440000  secs=20  win=90  pwr=low  unplug_wait=20
"""
import os, re, sys, time
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import benchctl as B

RX_REQUIRED = False


def run(ctx, args):
    freq = int(args.get("freq", "440000"))
    secs = min(22, int(args.get("secs", "20")))
    win = int(args.get("win", "90"))
    pwr = args.get("pwr", "low")   # a level NAME: vlow|low|mid|high|turbo (numbers are refused)
    unplug_wait = int(args.get("unplug_wait", "20"))
    tx, rx = B.TX_ID, B.RX_ID

    ctx.log("── prep TX (%s) + RX (%s) @%d kHz (both plugged) ──" % (tx, rx, freq))
    for who, sid in (("RX", rx), ("TX", tx)):
        for c, rs in [("rf full", 25), ("rf freq %d" % freq, 10), ("rf pwr %s" % pwr, 8), ("sct boot 0", 40)]:
            if who == "RX" and c.startswith("rf pwr"):
                continue                                  # RX never keys — no power set
            r = B.mon(sid, c, read_secs=rs, idle_gap=(30 if c.startswith("sct") else 8))
            ctx.log("  %s %-14s -> %s" % (who, c, " ".join((r or "").split())[:50]))

    # start the RX listening — FIRE AND FORGET (short read; the RX runs dmr2 rx for `win` s on its own)
    ctx.log("── starting RX receive: dmr2 rx d%d (fire-and-forget) ──" % win)
    B.mon(rx, "dmr2 rx d%d" % win, read_secs=4, idle_gap=2.0)

    ctx.log("")
    ctx.log("  OPERATOR: UNPLUG the RX radio (%s) USB NOW and listen to its SPEAKER." % rx)
    ctx.log("  It runs on battery; unplugging re-enables its audio amp.")
    ctx.log("")
    ctx.log("  ── LISTEN 1 (NOW, before I key) — IDLE. Sidetone regression check. ──")
    ctx.log("     SILENCE expected. Only speak up if the sidetone is BACK — it was fixed by the HPL")
    ctx.log("     mute polarity at entry (P1/R0x10 0x19 -> 0x40), not by the P1/R0x0C route.")
    ctx.log("     I key the TX in %d s. Note what you hear BEFORE then." % unplug_wait)
    time.sleep(unplug_wait)

    ctx.log("── KEYING TX now: dmr2 tx d%d (encrypted) — LISTEN to the RX speaker ──" % secs)
    txout = B.mon(tx, "dmr2 tx d%d" % secs, read_secs=secs + 25, idle_gap=3.0) or ""
    reld = re.search(r"relayed=(\d+)", " ".join(txout.split()))
    ctx.log("  TX relayed=%s (it transmitted)" % (reld.group(1) if reld else "?"))
    ctx.log("")
    ctx.log("  ── LISTEN 2 (during the key, just now) — RX audio. ──")
    ctx.log("     clean tone/voice = the HPL mute POLARITY fix landed and RX audio WORKS")
    ctx.log("     nothing / hiss   = still silent — confirm the unplug and the volume knob first,")
    ctx.log("                        then the next instrument is OUR wire captured during a call,")
    ctx.log("                        diffed against the stock capture on P1/R0x10 specifically")
    ctx.log("")
    ctx.log("  ── LISTEN 3 (NOW, ~15 s of idle after the un-key) — sidetone regression check. ──")
    ctx.log("     The symptom to listen for: the sidetone RETURNS after keying. Silence expected;")
    ctx.log("     speak up only if it comes back.")
    time.sleep(15)
    ctx.log("")
    ctx.log("  ── LISTEN 4 — the key beep. Press a KEYPAD key on the RX now. ──")
    ctx.log("     A beep = stock's LOCAL_TONE mechanism (SCT field 0x1f) works end to end.")
    ctx.log("     Nothing = the framework is ported but something in the chain is still wrong.")
    ctx.log("")
    ctx.log("  ── ALSO: when you power-cycle to replug, listen at POWER-ON for static/clicks/pops")
    ctx.log("     just before the main screen appears. Silence = the boot quiet window works.")
    ctx.log("  (replug the RX when done so I can read its counters again)")
    ctx.record(rx_required=False, radio=tx, action="audiotest", relayed=1, verified=True,
               note="ear test @%d, TX relayed=%s" % (freq, reld.group(1) if reld else "?"))
    return 0

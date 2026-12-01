"""eardebrief — after a MANUAL ear test, read BOTH radios and say WHERE it failed. Non-keying.

A manual ear test produces one bit of evidence ("no audio") and that bit is consistent with at least five very
different faults. This recipe reads the counters both radios latched during the call and separates them, so the next
action is chosen rather than guessed.

Run this before any reflash or power cycle. Every counter below lives in RAM: a reflash reboots the MCU and a power
cycle clears it, and either destroys the only record of the attempt (the same discipline as R-B7: `.noinit` holds the
evidence).

THE DECISION TREE, and the counter that distinguishes each branch:
  A. PTT never reached the driver     -> TX keyed=0, relayed=0, and no PA-hot window.
  B. PA keyed but the relay never ran -> TX keyed>0, relayed=0. The intermittent TX sustain failure, NOT anything
                                         about AES or FH.
  C. TX relayed, RX saw nothing       -> TX relayed>0 but RX carrier=0. RF/coupling/termination, or
                                         the two ends are not on the same channel at all.
  D. RX saw carrier, never synced     -> RX carrier>0, slot-found=0, delivered=0. The predicted FH
                                         failure: the SCT needs a CONTIGUOUS window for its FIRST
                                         frame sync and the FH acquisition schedule ships inert.
  E. RX delivered+decoded, still mute -> delivered>0, decoded>0, but no sound. An AUDIO-GATE fault
                                         (PA7/unmute), i.e. the link worked and the speaker did not.
The FH counters are read on BOTH ends separately: `hop` reports slot/ctr, so a TX that hopped and an
RX that did not is its own diagnosis and is invisible in the audio result.

Non-keying: reads only. Nothing here touches the PA, the mode or the config.

Args: none
"""
import re

import benchctl as B

RX_REQUIRED = False

PROBES = ("hw txlast", "hw txstat", "dmr2 stat", "hop", "fault")      # `fault` lists every failed device write


def _i(pat, s):
    m = re.search(pat, s)
    return int(m.group(1)) if m else None


def run(ctx, args):
    ctx.log("eardebrief: reading what the last MANUAL call left behind. Nothing is keyed.")
    ctx.log("  ⚠ these counters are RAM-resident — this had to run before any reflash/power cycle.")
    box = {}
    for nm, sid in (("TX", B.TX_ID), ("RX", B.RX_ID)):
        ctx.log("")
        ctx.log("=== %s (%s) ===" % (nm, sid))
        blob = ""
        for cmd in PROBES:
            r = B.mon(sid, cmd, read_secs=25) or ""
            blob += "\n" + r
            for l in r.splitlines():
                t = " ".join(l.split())
                if t:
                    ctx.log("  %-10s %s" % (cmd if l is r.splitlines()[0] else "", t[:150]))
        box[nm] = blob

    tx, rx = box.get("TX", ""), box.get("RX", "")
    keyed   = _i(r"keyed=(\d+)", tx)
    relayed = _i(r"relayed=(\d+)", tx)
    edges   = _i(r"gated (\d+) RF_TIMING", tx)
    carrier = _i(r"0c\(carrier\)=(\d+)", rx)
    slotf   = _i(r"slot-found=(\d+)", rx)
    dlv     = _i(r"rx-delivered=(\d+)\s+rx-decoded=", rx)
    dec     = _i(r"rx-decoded=(\d+)", rx)
    txctr   = _i(r"ctr=(\d+)", tx)
    rxctr   = _i(r"ctr=(\d+)", rx)

    ctx.log("")
    ctx.log("-- VERDICT --")
    ctx.log("  TX: keyed=%s relayed=%s slot-gate-edges=%s hop-ctr=%s" % (keyed, relayed, edges, txctr))
    ctx.log("  RX: carrier=%s slot-found=%s delivered=%s decoded=%s hop-ctr=%s"
            % (carrier, slotf, dlv, dec, rxctr))
    ctx.log("")
    if not keyed:
        ctx.log("  A. THE PA NEVER KEYED — PTT did not reach the DMR driver. Not an AES or FH question.")
    elif not relayed:
        ctx.log("  B. KEYED BUT NEVER RELAYED — the intermittent TX sustain failure, and it")
        ctx.log("     is NOT about AES or FH. Reflash BOTH and take exactly one press per flash.")
    elif not carrier:
        ctx.log("  C. TX RELAYED, RX SAW NO CARRIER — RF path: termination, coupling, or the two ends")
        ctx.log("     are not actually on the same channel. Compare the hop counters above.")
    elif not slotf:
        ctx.log("  D. CARRIER BUT NO FRAME SYNC — the PREDICTED FH acquisition failure. The SCT needs a")
        ctx.log("     CONTIGUOUS window for its FIRST sync and the FH acquisition schedule ships INERT.")
        ctx.log("     ⇒ Re-test with FH OFF (`hop clear`) to separate acquisition from everything else:")
        ctx.log("       AES-only audio working would localise this to FH acquisition exactly.")
    elif not dlv:
        ctx.log("  D'. SYNCED BUT NOTHING DELIVERED — the SCT hands the MCU nothing after sync.")
    elif not dec:
        ctx.log("  E'. DELIVERED BUT NOT DECODED — decrypt path. Check both seeds match (earsetup does).")
    else:
        ctx.log("  E. THE LINK WORKED AND THE SPEAKER DID NOT — delivered=%s decoded=%s. This is an" % (dlv, dec))
        ctx.log("     AUDIO-GATE fault (PA7 / unmute), not radio, not crypto, not hopping.")
    ctx.record(rx_required=False, kind="eardebrief", relayed=(relayed or 1), sub_frames=0,
               rx_answered=True, tx_keyed=(keyed or 0), rx_delivered=(dlv or 0), rx_decoded=(dec or 0),
               rx_carrier=(carrier or 0), slot_found=(slotf or 0))
    return 0

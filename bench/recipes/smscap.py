"""smscap — capture STOCK's OWN data-call wire (an SMS) on the oracle, to ground the data-transport rebuild.

Why: the RE-faithful way to build the data transport is to read stock's actual data wire and transcribe it. What makes
a working multi-block data call modulate all of its blocks lies in stock's data-call FSM state at the SCT boundary,
which static RE cannot fully characterise. This captures exactly that wire.

WHAT IT CAPTURES. The oracle runs d878_app_iocap.bin (STREAM=1 TRIG=full, the proven stocktx image):
it streams every SCT<->MCU HPI record over USB. When stock sends OR receives an SMS (a DMR packet-data
call), the data-call wire appears:
  · HPI-TX field=0x43  — the MCU handing the SCT each burst it AIRS (the TX reference we want): the
    byte after the field is the FrameProperty (0x3d/0xbd preamble CSBK, 0x06 data header, 0x07 rate-1/2
    block, 0x02 terminator). Plus the setup fields around it: 0x18 WORK_MODE, 0x77 DMR_CC, 0x6f
    CALL_SLOT, 0x41 MODOUT_CONFIG, 0x1d REPORT_FIELD, 0x2f SYNC_MISS.
  · HPI-RX field=0x77  — if the oracle RECEIVES the SMS, the delivered blocks (same FrameProperty
    nibble) — the demodulated on-air block format a genuine stock TX produces.
Either direction is useful; the recipe dumps BOTH and the full field sequence so the wire can be read.

FLOW (passive: the recipe NEVER keys). Spawn iocap_stream.py streaming to a raw file; after it arms (a CPS session +
re-enumeration, ~arm s), PROMPT the person at the bench to send/receive the SMS on the oracle; keep recording `hold`
s; then decode with iocap_decode.py --flat and dump the data-call records. Writes nothing to a radio. Exit 1 when the
oracle cannot be identified, nothing streamed, or no data-call burst was seen.

Oracle state: flashed with d878_app_iocap.bin (STREAM=1 TRIG=full), powered up, on a channel where its SMS works
(DMR). The SMS is driven entirely on the oracle's own keypad/menu.

Args: hold=90 (capture window AFTER arm, s — time to compose+send the SMS)   arm=60 (arm window, s)
"""
import os, re, subprocess, sys, time
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import benchctl as B
import benchlib as BL

RX_REQUIRED = False
HOME   = B.HOME             # the bench directory: deploy.sh installs the iocap tools there
STREAM = os.path.join(HOME, "iocap_stream.py")
DECODE = os.path.join(HOME, "iocap_decode.py")
RECSZ  = 40         # a capture record is 40 bytes in every iocap image (iocap_stream/iocap_decode agree)

# iocap_decode --flat lines: "  <t> <seq>  HPI-TX  len=N type=XX field=XX <hex>"  (and HPI-RX)
REC = re.compile(r"(HPI-TX|HPI-RX)\s+len=(\d+)\s+type=([0-9a-f]{2})\s+field=([0-9a-f]{2})\s+([0-9a-f]+)")
# a data burst is field 0x43 (outbound) or 0x77 (inbound delivery); its FrameProperty is the byte
# after the first 0x43 marker in the payload — same derivation oraclecap uses.
FP_NAME = {0x3d: "preambleCSBK", 0xbd: "preambleCSBK", 0x06: "dataHeader",
           0x07: "rate1/2 BLOCK", 0x08: "rate3/4", 0x0a: "rate1", 0x02: "terminator"}
# the data-call SETUP fields worth naming when they cross the wire (HPI-TX)
FLD_NAME = {0x18: "WORK_MODE", 0x77: "DMR_CC", 0x6f: "CALL_SLOT", 0x41: "MODOUT_CONFIG",
            0x1d: "REPORT_FIELD", 0x2f: "SYNC_MISS", 0x43: "CHAN_D_BURST", 0x2c: "MOD_GAIN",
            0x39: "MODCAL", 0x19: "CARRIER_READY", 0x1a: "PROCESS_MODE", 0x0c: "VOCODER_SEL"}


def _fp(hx):
    """FrameProperty of a data burst: the byte after the first 0x43 marker in the payload."""
    b = bytes.fromhex(hx); i = b.find(0x43)
    return b[i + 1] if (0 <= i < len(b) - 1) else None


def run(ctx, args):
    hold = min(int(args.get("hold", "90")), 200)
    arm  = int(args.get("arm", "60"))

    dev, why = BL.oracle_dfu_dev([B.TX_ID, B.RX_ID])
    if not dev:
        ctx.log("  ⛔ cannot identify the oracle port: %s" % why); return 1
    ctx.log("  oracle on %s (by elimination against %s / %s)" % (dev, B.TX_ID, B.RX_ID))

    raw  = ctx.artifact("sms.raw")
    slog = ctx.artifact("stream.log")
    win  = arm + hold + 10
    ctx.log("  streaming the oracle %d s (arm ~%ds, then SEND THE SMS)…" % (win, arm))
    argv = ["toolbox", "run", "python3", STREAM, dev, "--raw", raw, "--quiet", "--secs", str(win)]
    _sf = open(slog, "w")
    sp = ctx.procs.spawn(argv, env=dict(os.environ), stdout=_sf, stderr=_sf)
    time.sleep(arm)                                    # arming: CPS session + re-enumeration

    ctx.log("")
    ctx.log("  ██  SEND (or RECEIVE) THE SMS ON THE ORACLE NOW — you have ~%ds.  ██" % hold)
    ctx.log("  ██  Compose + send a text message on the oracle's own keypad/menu.       ██")
    ctx.log("  ██  A short message = 1 block; a longer one exercises MULTIPLE blocks.    ██")
    ctx.log("")
    time.sleep(hold)

    try:
        sp.wait(timeout=win + 180)
    except Exception:
        ctx.procs.kill(sp)
    try:
        _sf.close()
    except Exception:
        pass
    for ln in open(slog, errors="replace").read().splitlines():
        if ln.strip():
            ctx.log("    stream: " + ln.strip()[:120])

    nrec = os.path.getsize(raw) // RECSZ if os.path.exists(raw) else 0
    ctx.log("  captured %d records total" % nrec)
    if nrec == 0:
        ctx.log("  ⇒ NOTHING streamed — the oracle never armed. See stream log above.")
        return 1

    # decode (a stream is headerless → --flat; plain first only to surface a clean REFUSED)
    txt = ""
    for extra in ([], ["--flat"]):
        r = subprocess.run(["python3", DECODE] + extra + [raw], capture_output=True, text=True, timeout=240)
        txt = (r.stdout or "") + (r.stderr or "")
        if "REFUSED" not in txt or extra:
            break
    open(ctx.artifact("sms.txt"), "w").write(txt)

    recs = [m.groups() for m in REC.finditer(txt)]
    tx43 = [r for r in recs if r[0] == "HPI-TX" and r[3] == "43"]
    rx77 = [r for r in recs if r[0] == "HPI-RX" and r[3] == "77"]
    # the setup fields the MCU sent (HPI-TX, not the 0x43 burst channel)
    setup = [(r[3], r[4]) for r in recs if r[0] == "HPI-TX" and r[3] != "43"]

    ctx.log("")
    ctx.log("  ── stock data-call wire (decoded -> sms.txt) ──")
    ctx.log("  HPI-TX 0x43 data bursts AIRED: %d    HPI-RX 0x77 deliveries: %d" % (len(tx43), len(rx77)))

    def _dump(label, rows):
        if not rows:
            return
        fps = [_fp(r[4]) for r in rows]
        seq = " ".join(("0x%02x" % f) if f is not None else "??" for f in fps)
        hist = {}
        for f in fps:
            if f is not None:
                hist[f] = hist.get(f, 0) + 1
        ctx.log("  %s FrameProperty seq: %s" % (label, seq))
        ctx.log("  %s histogram: %s" % (label,
                "  ".join("0x%02x(%s)=%d" % (k, FP_NAME.get(k, "?"), v) for k, v in sorted(hist.items()))))

    _dump("TX(0x43)", tx43)
    _dump("RX(0x77)", rx77)

    if setup:
        seen, order = set(), []
        for f, _hx in setup:
            if f not in seen:
                seen.add(f); order.append(f)
        ctx.log("  HPI-TX setup fields (first-seen order): %s"
                % " ".join("0x%s(%s)" % (f, FLD_NAME.get(int(f, 16), "?")) for f in order))

    got = len(tx43) + len(rx77)
    if got == 0:
        ctx.log("  ⇒ NO data-call bursts seen — was an SMS actually sent/received in the window? "
                "(voice/idle traffic is filtered out here.) Re-run and send during the prompt.")
        ctx.record(rx_required=False, kind="smscap", relayed=1, sub_frames=0, rx_answered=True)
        return 1
    ctx.log("  ⇒ captured stock's data-call wire — read sms.txt for the full byte sequence to transcribe.")
    ctx.record(rx_required=False, kind="smscap", relayed=1, sub_frames=got, rx_answered=True)
    return 0

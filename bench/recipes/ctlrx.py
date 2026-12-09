"""ctlrx — measure control/data-burst RECEPTION on an ACTIVELY-listening RX (the instrument ctlqual lacks).

Why: ctlqual reads the RX-side counters (rx-events / parked / lc77) from the radio's PASSIVE boot-armed service, and
those do NOT reflect reception (voice RX works by ear, yet the passive-state read shows rx-events +0). A null from an
instrument that cannot move is not evidence (R-P1). This recipe puts the RX in the ACTIVE listen loop (`dmr2 rx`),
the path proven to receive (delivered 341, n=3): its inbound reader chan_d_recv routes every 0x77/TYPE-0x30 burst to
lc77_note -> ctlb_rx_route77 -> the control stash, so a delivered data burst shows up as `parked`/`msgs` and any
carrier shows as rx-events.

TWO ARMS, and the FIRST one is the control (a test that cannot produce a pass is not a test):
  mode=voice  TX keys `dmr2 tx` while the RX listens. This is the KNOWN-GOOD input — it MUST move
              the RX counters (rx-delivered>0). If it does not, the bench/coupling/RX is the problem
              and the ctl arm's result is meaningless. Run this FIRST, every session.
  mode=arq    stock's confirmed-data ARQ: TX `ctl send <paylen> <RX dmrid>` (INDIVIDUAL), RX listens and
              must ACK; the TX resends every 7.5 s up to 5 attempts. Scored per message from DELTAS: ACKED
              (attempts = 1 + resends) / FAILED (5 attempts, no ACK), plus the RX's delivered + ACKs aired.
  mode=keyafter the "carrier, no call, then key" trigger: the RX radio sends a control message
              (`ctl send`), and `gaps=` seconds later the TX radio keys a voice over. Each over is scored by the
              TX radio's own SCT verdict on its LC writes (the RX radio's rx-decoded delta is CONTEXT only — it has just
              transmitted the message itself, and its receiver measured NOT delivering in the seconds after its own
              data over). The TX radio's HPI wire is taped FILL-ONCE (`sct tape`) from just before the message, across
              the message + the key: does the TX send PROCESS_MODE (05 1a 02) in its key, and does the SCT answer
              the LC writes (0x43) with `20 43 00` (accepted) or `05 17 01` (refused)? -> keyafter_<k>.tape.
              The fault tape is re-armed after each round (it is armed at boot).
  mode=turn   RECEIVE AFTER ITS OWN DATA OVER. The RX radio sends a group control message (`ctl send`: its own data
              over; its background RX service re-arms, the warm path), and the TX radio sends one `delays=` s after the
              RX's send STARTED. Scored per message by the RX's own `ctl` delta (_classify), and timed by the RADIO:
              `carrier-after-armed=` = ms from the RX's re-arm to the arriving carrier (negative = it arrived before the
              re-arm finished). Control: the same TX message with the RX idle (no send), FIRST and LAST.
              Why: with the joiner idle the link delivers 72/72 at APC 56-65, yet in a pairing (where the joiner has
              just aired its REPLY) the same-size plan advert can be lost; whether a radio delivers in the seconds after
              its own data over needs measuring.
  mode=recover DOES A STRONG OVER SPOIL THE NEXT, WEAKER ONE? Each round the TX keys a 1 s voice PRIMER at High or at Low
              (`rf pwr <lvl> ; dmr2 tx d1`: voice moves no `ctl` counter), then after `gaps=` s sends ONE data message
              fixed at Low (`ctl pwr low ; ctl send`); the RX's `ctl` delta scores that message only. Arms alternate ABBA
              (low-primer = the control); the voice control runs first and last. Why: in isolation every message is at
              one power and the link is 72/72 at 56-65; in a pairing the ladder sweeps the sender 40 -> 102 within
              seconds and a frame at 63 can be lost, which a receiver recovering from an overloading burst would do.
  mode=ctl    TX sends a control message (`ctl send`) while the same RX listens the same way. The
              question: does a data burst reach the RX's burst layer (parked>0) — and does it
              reassemble+authenticate (msgs>0 / ctl ok>0)?

Concurrency is dmr2rx's: a daemon thread blocks in `dmr2 rx dN` on the RX while the main thread keys
the TX; the RX counters are read after the listen returns (they persist). ENCRYPTED/CONTROL emissions
go into the dummy load.

Args: mode=voice|ctl|arq|keyafter|turn|recover (keyafter: gaps=<s,s,...> default 0.5,1,2,4,1,0.5; turn: delays=<s,...> default
      0.8,1.2,1.6,2,3,5, n per delay default 3, ctrl=4 idle-RX controls first and last; recover: gaps=<s,...> default 0.5,2,
      n per arm per gap default 8, primers=low,high (the ABBA arms: low/high = a 1 s VOICE primer at that power, data-low /
      data-high = ONE data message as the primer — a received DATA call first, as pairing's back-to-back frames; the RX `ctl`
      is read between primer and message, so each gets its own verdict; none = NO primer, the in-run control), regs=1 = read the RX's AT1846S banks 0+1 (`rf
      page0`/`rf page1`) and its SCT fields 0x18/0x1c/0x6c right after each primer call and at idle (before + after), and
      report the values that move after a call or separate lost from delivered, plus DEMOD_GAIN 0x1c per arm (0x0800 = 0 dB =
      the auto-cal not set); regs=sct = the SCT fields only (fast — the gap stays short);
  mode=stuck [n=2 cycles] [khz=440000] — which RADIO holds the state a High key leaves: per cycle the RX is read at idle,
      the TX keys High then Low, RX read, the SENDER alone retuned (`rf freq`), RX read, the RECEIVER alone retuned, RX read;
      each moved readout is reported STUCK- or CLEAN-like after each retune (back after the sender's = it emits; after the
      receiver's = the receiver holds it); steps=sender,receiver (default) | edge,receiver (edge = the receiver's rx_on edge
      ALONE, stock's 0x30 x006 -> x026); regson=tx = read the SENDER instead
      (right after its own over), with phases= reported per block — the state a phase left in it; Every round's gap is MEASURED
      (primer end -> message send) and reported per arm: the reads in between lengthen it, phases=none+low,none+low+high,none+low
      = blocks of arms IN SEQUENCE at the first gap with no retune between them (a state one phase leaves shows in the next),
      msgpwr=low|mid|... (the data message's fixed level, default low), hackrf=1 = record each 8-round chunk and score every Low message by the HackRF too
      (capqual-gated; lost-by-RX-but-HackRF-CLEAN = the RX's fault) and reads the SENDER per over — each message's carrier
      offset, RMS deviation, first-burst transient and on-air gap (gr_demod --overs), compared by arm and outcome, tape=1 = the RX's HPI wire taped FILL-ONCE across each
      round (primer call -> its end -> the gap -> the data call), saved per round as recover_tape_<k>_<outcome>.txt — a 1 s
      voice call FILLS it first (any other tape= is refused)
      (default voice — the instrument check)   secs=6 (voice hold)   paylen=14 (ctl
      payload bytes, HEX — `ctl send` parses hex; 14 = 20 B, max 20)   rxpad=12 (RX window over the TX)
      n=1 (ctl: messages to send, one listen each)   txapc=<vlow|low|...>|link|<hex> (ctl: cap the TX DAC0 APC, as
      paircap does; link = benchlib.LINK_APC for the TX radio; restored to ff afterwards)
      pwr=<vlow|low|mid|high|turbo> (ctl/arq: FIX the sender's data-burst level, `ctl pwr`, restored to auto after;
      a one-shot `ctl send` otherwise keys at LOW under Auto, and txapc= can only lower it; the arm logs the APC the sender
      KEYED, read back from its data-key history)

ctl mode SCORES WHOLE MESSAGES: passing on `parked>0` (any burst reaching the RX) would hide a message that lost one
data block (reasm got=4/5, never delivered) behind a PASS. A message counts only when the RX's `ctl rx ok` moves; a
failed one logs its reasm `seen=` block mask, so a loss that is always the same block (a TX-side defect) is told
apart from channel loss (which stock's ARQ covers).
"""
import math, os, re, sys, threading, time
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
try:
    import benchctl as B          # lab only; --selftest runs on the dev box without it
except ImportError:
    B = None

RX_REQUIRED = True

DELIV   = re.compile(r"rx-delivered=(\d+)\s+rx-decoded=(\d+)")
SYNC    = re.compile(r"slot-found=(\d+)\s+trans=(\d+)\s+rx-events=(\d+)\s+last-ev=0x([0-9a-fA-F]+)")
LC77    = re.compile(r"lc77-bursts=(\d+)\s+ok=(\d+)\s+rej=(\d+)\s+voice-lc=(\d+)")
CTL_OK  = re.compile(r"ctl:\s*rx ok=(\d+)")
TRAIN   = re.compile(r"last train:\s*key=(\d+)ms\s+bursts\(ms\)=((?:\s+\d+)+|\s+none)\s+unkey=(\d+)ms")
RDY43   = re.compile(r"sct-rdy43=(\d+)")
# `seen=` (the received-block mask) sits between got= and hdrs=; a pattern requiring got= then hdrs= directly would
# silently never match, and the block-loss line would never print.
REASM   = re.compile(r"reasm:\s*active=(\d+)\s+want=(\d+)\s+got=(\d+)\s+(?:seen=(0x[0-9a-fA-F]+)\s+)?"
                     r"hdrs=(\d+)\s+stray=(\d+)\s+overrun=(\d+)\s+badhdr=(\d+)")
# transport v2 (#146) replaced the reasm line: rows kept/refused, messages decoded/rebuilt, headers, rows held of k
ROWS2   = re.compile(r"rows: ok=(\d+) bad=(\d+) dup=(\d+) stray=(\d+) tail=(\d+) \| msgs: done=(\d+) rebuilt=(\d+) fail=(\d+) "
                      r"lost=(\d+) \| hdrs=(\d+) retry=(\d+) oldver=(\d+) held=(\d+)/(\d+)")
# the RX LISTEN's own epilogue: the demod/sync record of THIS listen (per-listen zeroed), where in the sync progression
# the SCT got to. Without it a NOTHING cannot say whether the SCT saw the carrier, a data sync, or nothing at all.
# Format = the dmr2 rx report in mode_dmr.inc.c.
DEMOD   = re.compile(r"rssi=([0-9a-fA-F]+).*?slot-found=(\d+)\s+slotf-byte=0x([0-9a-fA-F]{2}).*?"
                     r"rx-events=(\d+)\s+last=0x([0-9a-fA-F]+)\s+0c\(carrier\)=(\d+)\s+05\(vsync\)=(\d+)\s+"
                     r"04\(dsync\)=(\d+)\s+01\(fec\)=(\d+)\s+trans=(\d+)")
EVHIST  = re.compile(r"ev-hist:([^\n]*)")
# the ARQ counters (`ctl`, ctl_msg.inc.c) and the radio's own DMR id (`dmrid`, DECIMAL)
# The `arq:` line is read as key=value pairs, named, so a field the firmware inserts cannot shift one (a positional
# pattern stops matching whenever a field is added between two it names, and the initiator's resend/failed counts are
# then never recorded). The selftest builds its line from ctl_msg.inc.c's own puts_ sequence (_fw_arq_line, R-S1): a
# hand-written fixture can drift from the firmware and keep passing.
ARQLINE = re.compile(r"\barq:([^\n]*)")
ARQ_HEAD = ("sent", "acked", "resends", "failed", "pending", "left")   # before `resp:` — the SENDER's ARQ slot
ARQ_RESP = (("due", "due"), ("rtx", "tx"), ("rrx", "rx"), ("notours", "notours"), ("other", "other"))   # after it — RECEIVER
ARQ_K   = ARQ_HEAD + tuple(k for k, _ in ARQ_RESP)
KV      = re.compile(r"(?<![\w-])([A-Za-z][\w-]*)=(\d+)\b")
DMRID   = re.compile(r"src ID\s+(\d+)")
ARQT    = re.compile(r"arqtime:[^\n]*")


NOTOURS = re.compile(r"notours=(\d+)\s+msgs=")
BADHDR  = re.compile(r"badhdr=(\d+)")


def _txrx(stat, ct):
    """The sender's RECEIVE-side counters (all since boot — diff them): `dmr2 stat` sync + 0x77 LC deliveries,
    `ctl` burst park + reassembly + Responses. None where a line is absent."""
    sy = SYNC.search(stat or ""); lc = LC77.search(stat or ""); b = BURSTS.search(ct or "")
    no = NOTOURS.search(ct or ""); bh = BADHDR.search(ct or ""); a = _arq(ct)
    return {"slot": int(sy.group(1)) if sy else None, "rxev": int(sy.group(3)) if sy else None,
            "lc77": int(lc.group(1)) if lc else None, "lc77ok": int(lc.group(2)) if lc else None,
            "lc77rej": int(lc.group(3)) if lc else None, "parked": int(b.group(1)) if b else None,
            "notours": int(no.group(1)) if no else None, "badhdr": int(bh.group(1)) if bh else None,
            "resprx": a["rrx"] if a else None}


def _arq(ct):
    """`ctl` -> the ARQ counters as a dict (None if the line is absent or a required field is missing/renamed)."""
    m = ARQLINE.search(ct or "")
    if not m:
        return None
    head, sep, resp = m.group(1).partition("resp:")
    if not sep:
        return None
    h, r = dict(KV.findall(head)), dict(KV.findall(resp))
    try:
        out = {k: int(h[k]) for k in ARQ_HEAD}
        out.update({k: int(r[f]) for k, f in ARQ_RESP})
    except KeyError:
        return None
    return out


KEYHIST = re.compile(r"last data key:[^\n]*?history \(code dec/APC dec/type hex, oldest first, of (\d+) since boot\):([^\n]*)")


def _keyed(ct):
    """`ctl` -> (keys since boot, [(code, APC, type), ...] oldest first) from the sender's data-key history
    (ctl_msg.inc.c), or (None, []) when absent. Why: txapc= is a CAP, and a one-shot `ctl send` keys at LOW under Auto
    (ctlb_level_oneshot), so a capped arm can key at Low (0x41) and its result say nothing about the cap. The arm
    reports the APC the radio KEYED, read back from the radio."""
    m = KEYHIST.search(ct or "")
    if not m:
        return None, []
    out = []
    for t in m.group(2).split():
        f = t.split("/")
        if len(f) != 3:
            return None, []
        try:
            out.append((int(f[0]), int(f[1]), int(f[2], 16)))
        except ValueError:
            return None, []
    return int(m.group(1)), out


def _keyed_since(ct0, ct1):
    """The keys aired between two `ctl` reads -> [(code, APC, type)] (at most the history's depth), or None."""
    n0, _ = _keyed(ct0); n1, h1 = _keyed(ct1)
    if n0 is None or n1 is None or n1 < n0:
        return None
    k = n1 - n0
    return h1[len(h1) - k:] if k <= len(h1) else h1


def _fw_arq_line(src_path=None):
    """R-S1: the `ctl` arq line IN THE FIRMWARE'S OWN SHAPE, built from ctl_msg.inc.c's puts_/putdec sequence (every
    numeric field gets a distinct value) -> (line, {printed-key: value}). A hand-written fixture drifts; this cannot."""
    src_path = src_path or os.path.join(os.path.dirname(os.path.abspath(__file__)),
                                        "../../firmware/monitor/src/network/ctl_msg.inc.c")
    src = open(src_path).read()
    i = src.index('puts_("\\n  arq: sent=")'); j = src.index('puts_("\\n  arqtime', i)
    line, vals, n = "", {}, 11
    for tok in re.findall(r'puts_\("((?:[^"\\]|\\.)*)"\)', src[i:j]):
        tok = tok.replace("\\n", "\n")
        line += tok
        if tok.endswith("="):
            key = tok.split()[-1].rstrip("=")
            line += str(n); vals.setdefault(key, n); n += 1
    return line + "\n", vals


def _grp(rx, s, n=1, d=0):
    m = rx.search(s or "")
    return int(m.group(n)) if m else d


def _demod(rx):
    """The RX listen epilogue -> one line: RSSI, SLOT_FOUND (+ its BS/MS-sync byte), the NEW_EVENT census
    (carrier / voice-sync / data-sync / FEC) and ev-hist. Same line for the voice and ctl arms, so the two compare."""
    m = DEMOD.search(rx or "")
    if not m:
        return "(no listen epilogue)"
    ev = EVHIST.search(rx or "")
    return ("rssi=%s slot-found=%s slotf=0x%s ev=%s last=0x%s carrier=%s vsync=%s dsync=%s fec=%s trans=%s ev-hist:%s"
            % (m.groups() + ((ev.group(1).strip() or "-") if ev else "?",)))


def _set_apc(ctx, apc):
    """txapc= -> cap the TX APC through the ONE helper (_common.txapc_cap: calibrated level name, `link`, or raw hex).
    Returns the applied hex, "" for uncapped, or None on failure — so voice and ctl are compared at the same power."""
    if not apc:
        return ""
    import _common as C
    ok_, applied = C.txapc_cap(ctx, apc, B.TX_ID)
    return applied if ok_ and applied else None


def _rx_listen(rxcmd, rxwin, box):
    box["rx"] = B.mon(B.RX_ID, rxcmd, read_secs=rxwin + 20, idle_gap=8.0) or ""


def _voice(ctx, secs, rxpad, apc=None):
    """The instrument check: an active RX must MOVE on a sustained voice TX, or a ctl-arm null means nothing."""
    apc = _set_apc(ctx, apc)
    if apc is None:
        return 1
    try:
        return _voice_body(ctx, secs, rxpad)
    finally:
        if apc:
            import _common as C; C.txapc_restore(ctx, B.TX_ID)   # the ONE restore (echo-checked)


def _voice_body(ctx, secs, rxpad):
    rxwin = min(B.RX_LISTEN_MAX_S, secs + rxpad)
    box = {}
    ctx.log("")
    ctx.log("── RX listening (dmr2 rx d%d) while TX keys dmr2 tx d%d — VOICE, the instrument check ──" % (rxwin, secs))
    ctx.log("  ⚠ KEYS THE PA (encrypted/control -> dummy load, operator-confirmed via earsetup)")
    th = threading.Thread(target=_rx_listen, args=("dmr2 rx d%d" % rxwin, rxwin, box), daemon=True)
    th.start()
    time.sleep(5.0)                              # let the RX finish enter()/arm before the carrier
    box["tx"] = B.mon(B.TX_ID, "dmr2 tx d%d" % secs, read_secs=secs + 30, idle_gap=3.0) or ""
    m = re.search(r"delivered=(\d+)\s+relayed=(\d+)\s+keyed=(\d+)ms", box["tx"] or "")
    ctx.log("  TX voice: %s" % (("delivered=%s relayed=%s keyed=%sms" % m.groups()) if m else "(no epilogue)"))
    tx_ok = bool(m) and int(m.group(2)) > 0
    th.join(timeout=rxwin + 30)
    ctx.log("  RX listen  %s" % _demod(box.get("rx")))
    st1 = B.mon(B.RX_ID, "dmr2 stat", read_secs=20) or ""
    dv = DELIV.search(st1); sy = SYNC.search(st1); lc = LC77.search(st1)
    seq = re.search(r"lc77-seq \(type byte/len\):([^\n]*)", st1)
    ctx.log("")
    ctx.log("  RX (dmr2 stat, SINCE BOOT — context only) delivered=%s decoded=%s" % (dv.group(1) if dv else "?", dv.group(2) if dv else "?"))
    if seq: ctx.log("  RX lc77-seq%s" % seq.group(1).rstrip())
    ctx.log("  RX demod   slot-found=%s trans=%s rx-events=%s last-ev=0x%s" % (sy.groups() if sy else ("?",) * 4))
    ctx.log("  RX lc77    bursts=%s ok=%s rej=%s voice-lc=%s" % (lc.groups() if lc else ("?",) * 4))
    # judge from THIS LISTEN's own `rx-delivered=` (the dmr2 rx prologue zeroes it), never from `dmr2 stat`, whose
    # counters are SINCE BOOT (R-M1): a since-boot rx-events can carry earlier listens and pass "INSTRUMENT VALID
    # (delivered=0 rx-events=7)" on a voice over the RX never synced. The stat lines above stay as context only.
    delivered = _grp(DELIV, box.get("rx"), 1)
    good = tx_ok and delivered > 0
    ctx.log("")
    if not tx_ok:
        ctx.log("  ⇒ TX did NOT sustain (relayed=0) — INSTRUMENT CHECK INCONCLUSIVE, re-run.")
    elif good:
        ctx.log("  ⇒ ✅ INSTRUMENT VALID: this listen DELIVERED %d voice frames. "
                "A null in the ctl arm is now meaningful." % delivered)
    else:
        ctx.log("  ⇒ ⛔ the active RX did NOT move on a sustained voice TX — the RX/coupling is the "
                "problem, NOT the control transport. Fix this before trusting any ctl-arm null.")
    ctx.record(rx_required=True, kind="ctlrx-voice", relayed=1 if tx_ok else 0,
               sub_frames=delivered, rx_answered=bool(st1))
    return 0 if good else 1


CTL_REJ = re.compile(r"ctl:\s*rx ok=\d+\s+reject=(\d+)")
BURSTS  = re.compile(r"burst:\s*parked=(\d+)\s+drop=\d+\s+trunc=\d+\s+notours=\d+\s+msgs=(\d+)")


def _tape_key(path):
    """From a TX `sct tape dump`, the LAST key (outbound 05 18 02 = WORK_MODE TX) and its arm, which starts at
    the VOCODER_SEL (00 10 0c) before it: was PROCESS_MODE 02 sent INSIDE that arm, was the SCT already promoted to 02
    (an earlier 05 1a 02) before the arm began, and how did the SCT answer the LC writes (0x43) AFTER the key —
    accepted `20 43 00` or refused `05 17 01`. Frames are split at the 84 a9 61 magic (the SCT's length byte does
    not frame its own replies consistently: `20 43 00` carries length 1, `05 17 01` length 2)."""
    recs = []
    for line in open(path, errors="replace").read().replace("\r", "\n").splitlines():
        m = re.match(r"\s*(\d+)\s+(\d+)\s+([OI])\s+([0-9a-fA-F]{2})\s*$", line)
        if m: recs.append((m.group(3), int(m.group(4), 16)))
    seq, cur = [], None                  # interleaved frames in tape order: (dir, payload after magic+len)
    for d, v in recs:
        if cur is None or cur[0] != d or (v == 0x84 and len(cur[1]) >= 3):
            if cur is not None and len(cur[1]) > 5 and cur[1][:3] == [0x84, 0xa9, 0x61]: seq.append((cur[0], cur[1][5:]))
            cur = [d, []]
        cur[1].append(v)
    if cur is not None and len(cur[1]) > 5 and cur[1][:3] == [0x84, 0xa9, 0x61]: seq.append((cur[0], cur[1][5:]))
    keys = [k for k, (d, f) in enumerate(seq) if d == "O" and f[:3] == [0x05, 0x18, 0x02]]
    if not keys: return {"key": False}
    key = keys[-1]
    arm = next((k for k in range(key, -1, -1) if seq[k][0] == "O" and seq[k][1][:3] == [0x00, 0x10, 0x0c]), max(0, key - 30))
    pm_in_key = any(d == "O" and f[:3] == [0x05, 0x1a, 0x02] for d, f in seq[arm:key])
    promo_before = False
    for d, f in reversed(seq[:arm]):     # the last PROCESS_MODE written before the arm: 02 = already promoted
        if d == "O" and f[:2] == [0x05, 0x1a]: promo_before = (f[2:3] == [0x02]); break
    after = [f for d, f in seq[key:] if d == "I"]
    acc = sum(1 for f in after if f[:3] == [0x20, 0x43, 0x00]); ref = sum(1 for f in after if f[:3] == [0x05, 0x17, 0x01])
    return {"key": True, "pm_in_key": pm_in_key, "promo_before": promo_before, "lc_ok": acc, "lc_refused": ref}


def _keyafter(ctx, gaps, paylen):
    """RX sends a control message, the TX keys a voice over `gap` s later; score + tape each."""
    rows = []
    for k, gap in enumerate(gaps):
        d0 = _grp(DELIV, B.mon(B.RX_ID, "dmr2 stat", read_secs=30, idle_gap=4.0) or "", 2)
        B.mon(B.TX_ID, "sct tape", read_secs=4)   # FILL-ONCE from here: message -> any RX promotion -> the key (a wrap ring kept only the last 2.1 s)
        B.mon(B.RX_ID, "ctl send %s" % paylen, read_secs=5, idle_gap=1.5)
        time.sleep(gap)
        tx = B.mon(B.TX_ID, "dmr2 tx d2", read_secs=30, idle_gap=3.0) or ""
        dump = B.mon(B.TX_ID, "sct tape dump 0 d3000", read_secs=120, idle_gap=5.0) or ""   # the default dump is the FIRST 512 records only
        path = ctx.artifact("keyafter_%d.tape" % k); open(path, "w").write(dump)
        B.mon(B.TX_ID, "sct tape fault", read_secs=4)                 # back to the boot-armed fault tape
        d1 = _grp(DELIV, B.mon(B.RX_ID, "dmr2 stat", read_secs=30, idle_gap=4.0) or "", 2)
        t = _tape_key(path)
        m = re.search(r"relayed=(\d+)", tx)
        rows.append((gap, d1 - d0, t))
        ctx.log("  gap %4.1fs: RX decoded +%d  TX relayed=%s  key=%s PM-in-key=%s promoted-before=%s  LC accepted=%s refused=%s"
                % (gap, d1 - d0, m.group(1) if m else "?", t.get("key"), t.get("pm_in_key"), t.get("promo_before"),
                   t.get("lc_ok"), t.get("lc_refused")))
    bad = [r for r in rows if r[2].get("lc_refused")]
    ctx.log("")
    ctx.log("  ⇒ %d/%d keys REFUSED by the SCT (05 17 01) — %s" % (len(bad), len(rows),
            "the refused-key trigger REPRODUCED" if bad else "not reproduced at these gaps"))
    ctx.record(rx_required=True, kind="ctlrx-keyafter", relayed=len(rows), sub_frames=len(rows) - len(bad), rx_answered=True)
    return 0


CAA = re.compile(r"unkey->armed=(-?\d+) carrier-after-armed=(-?\d+|none)")


def _caa(ct):
    """`ctl` -> (unkey->armed ms, carrier-after-armed ms or None) — the RX radio's own timing of its last over's re-arm and
    the latest carrier after it (ctl_msg.inc.c). None, None when the line is absent."""
    m = CAA.search(ct or "")
    if not m:
        return None, None
    return int(m.group(1)), (None if m.group(2) == "none" else int(m.group(2)))


def _turn_one(ctx, delay, paylen):
    """ONE trial: the RX sends (unless delay is None = the idle control), the TX sends `delay` s after the RX's send started;
    -> (tag, detail, unkey->armed, carrier-after-armed) from the RX's own `ctl`."""
    c0 = _ctl_counts(B.mon(B.RX_ID, "ctl", read_secs=10) or "")
    box = {}
    def _rxsend():
        box["rx"] = B.mon(B.RX_ID, "ctl send %s" % paylen, read_secs=8, idle_gap=2.0) or ""
    th = None
    if delay is not None:
        th = threading.Thread(target=_rxsend, daemon=True); th.start(); time.sleep(delay)
    tx = B.mon(B.TX_ID, "ctl send %s" % paylen, read_secs=8, idle_gap=2.0) or ""
    if th:
        th.join(timeout=20)
    time.sleep(2.0)
    ct1 = B.mon(B.RX_ID, "ctl", read_secs=10) or ""
    tag, detail = _classify(c0, _ctl_counts(ct1))
    if "OK" not in tx:
        tag, detail = "TX-NOT-SENT", "the TX `ctl send` did not answer OK: %r" % " ".join(tx.split())[:60]
    if delay is not None and "OK" not in box.get("rx", ""):
        tag, detail = "RX-NOT-SENT", "the RX's own `ctl send` did not answer OK — no turnaround happened"
    ua, caa = _caa(ct1)
    return tag, detail, ua, caa


def _turn(ctx, delays, n, ctrl, paylen):
    """Receive after its own data over: see the module docstring (mode=turn)."""
    ctx.log("")
    ctx.log("── RX AFTER ITS OWN DATA OVER: RX `ctl send %s`, then TX `ctl send %s` at %s s after it; %d per delay; %d idle-RX "
            "controls first and last ──" % (paylen, paylen, ",".join("%g" % d for d in delays), n, ctrl))
    ctx.log("  ⚠ KEYS THE PA on BOTH radios (group control messages -> dummy load)")
    rows = []
    def arm(label, delay, k):
        tag, detail, ua, caa = _turn_one(ctx, delay, paylen)
        rows.append((label, delay, tag, caa))
        ctx.log("  %-8s %s  %-11s RX unkey->armed=%s ms  carrier-after-armed=%s ms  %s"
                % (label, ("delay %4.1fs" % delay) if delay is not None else "RX idle   ", tag,
                   ua if ua is not None else "?", caa if caa is not None else "none", detail))
    for k in range(ctrl): arm("ctrl-a", None, k)
    for d in delays:
        for k in range(n): arm("turn", d, k)
    for k in range(ctrl): arm("ctrl-z", None, k)
    ctx.log("")
    for lab in ("ctrl-a", "ctrl-z"):
        r = [x for x in rows if x[0] == lab]
        ctx.log("  ⇒ control %s (RX idle): %d/%d DELIVERED" % (lab[-1].upper(), sum(1 for x in r if x[2] == "DELIVERED"), len(r)))
    for d in delays:
        r = [x for x in rows if x[0] == "turn" and x[1] == d]
        cs = sorted(x[3] for x in r if x[3] is not None)
        ctx.log("  ⇒ delay %4.1fs: %d/%d DELIVERED   carrier-after-armed (ms, RX clock): %s   outcomes: %s"
                % (d, sum(1 for x in r if x[2] == "DELIVERED"), len(r), cs or "none",
                   ",".join(sorted({x[2] for x in r}))))
    ok = all(x[2] not in ("TX-NOT-SENT", "RX-NOT-SENT", "UNREAD") for x in rows)
    ctx.record(rx_required=True, kind="ctlrx-turn", relayed=len(rows), sub_frames=sum(1 for x in rows if x[2] == "DELIVERED"),
               rx_answered=True)
    return 0 if ok else 1


DSD_ANSI = re.compile(r"\x1b\[[0-9;]*m")
DSD_BLOCK = re.compile(r"\|\s*(R12C|R12U|R34C|R34U|R1C|R1U|R12|R34|DATA)\b")


def _dsd_msgs(txt, src=None):
    """dsd-fme text -> one record per DATA message, in air order: {src, blocks, crc_err, crc32_err}. A message starts at
    its `Data Header` line; its blocks are the following R12/R34/R1/DATA burst lines (`(CRC ERR)` = a bad block); a
    `CRC32 ERR` line marks the whole message bad; any other burst type (CSBK, voice LC) ends it. src filters by Source id."""
    out, cur = [], None
    for ln in DSD_ANSI.sub("", txt or "").splitlines():
        if "Data Header" in ln:
            m = re.search(r"Source:\s*(\d+)", ln)
            cur = {"src": int(m.group(1)) if m else None, "blocks": 0, "crc_err": 0, "crc32_err": False}
            out.append(cur)
            continue
        if cur is None:
            continue
        if DSD_BLOCK.search(ln):
            cur["blocks"] += 1
            if "CRC ERR" in ln:
                cur["crc_err"] += 1
        elif "CRC32 ERR" in ln:
            cur["crc32_err"] = True
        elif re.search(r"CSBK|VLC|TLC|Voice", ln):
            cur = None
    return [x for x in out if src is None or x["src"] == src]


def _dsd_verdict(m):
    """a _dsd_msgs record -> CLEAN / CORRUPT (a bad block or the CRC32) / NO-BLOCKS (header only)."""
    if m["crc_err"] or m["crc32_err"]:
        return "CORRUPT"
    return "CLEAN" if m["blocks"] else "NO-BLOCKS"


PAGE_HDR = re.compile(r"AT1846S bank ([01]) \(0x00-0x[37]F\)")
PAGE_ROW = re.compile(r"^[ \t]*([0-9a-fA-F]{2}):((?:[ \t]+[0-9a-fA-F]{4}){1,8})[ \t\r]*$", re.M)   # leading spaces OPTIONAL


def _page(txt):
    """`rf page0` / `rf page1` (rf.inc.c) -> {"b0:0x13": 0xA100, ...} for every register printed, bank-prefixed;
    {} when the dump is absent. Rows are `  NN: vvvv vvvv ...` (8 per row) under an `AT1846S bank N (...)` header."""
    out = {}
    for blk in re.split(r"(?=AT1846S bank [01] \()", txt or ""):
        h = PAGE_HDR.search(blk)
        if not h:
            continue
        for m in PAGE_ROW.finditer(blk):
            base = int(m.group(1), 16)
            for i, v in enumerate(m.group(2).split()):
                out["b%s:0x%02x" % (h.group(1), base + i)] = int(v, 16)
    return out


g_regs_rows = []   # (tag, snapshot, arm) per round of the current recover run


SCTQ = re.compile(r"fld ([0-9a-fA-F]{2}) -> (?:(\d+)B \[([0-9a-fA-F ]*)\]|(ACK/NAK, no echo|no reply|REFUSED[^\r\n]*))")
OFF7A_RE = re.compile(r"0x7a restaged=(\d+)")   # `hw acks` (engine.inc.c): times the 0x7a DMR_OFFSET power class was re-staged
SCT_READBACK = ("18", "1c", "6c")   # the RX-side SCT fields that answer `sct query` (measured at idle)


def _sctq(txt):
    """`sct query <fid>` lines (sct.inc.c) -> {"sct:0x18": 0x010000, ...}; a field that did not answer = -1 (kept: a field
    that STOPS answering after a call is itself a result). SQ_LEVEL 0x6c is split into its six bytes (NB, WB RSSI, OOBE x2,
    in-band x2) because two of them vary with the signal and four do not."""
    out = {}
    for m in SCTQ.finditer(txt or ""):
        fid = int(m.group(1), 16)
        if m.group(4):
            out["sct:0x%02x" % fid] = -1
            continue
        b = [int(x, 16) for x in m.group(3).split()]
        if fid == 0x6c and len(b) == 6:
            for i, nm in enumerate(("nb", "wb", "oobe0", "oobe1", "inb0", "inb1")):
                out["sct6c:%s" % nm] = b[i]
        else:
            v = 0
            for x in b:
                v = (v << 8) | x
            out["sct:0x%02x" % fid] = v
    return out


def _regs_read(sid, which="all"):
    """Both AT1846S banks (two one-hold dumps) + the RX-side SCT fields that answer a query, from `sid`, read right now.
    which="sct": the SCT fields only — three short reads, so the gap after the call stays short."""
    d = {} if which == "sct" else _page((B.mon(sid, "rf page0", read_secs=6, idle_gap=1.0) or "")
                                        + (B.mon(sid, "rf page1", read_secs=6, idle_gap=1.0) or ""))
    for f in SCT_READBACK:                         # ONE command each: the monitor does not split on ";" (con.py does)
        d.update(_sctq(B.mon(sid, "sct query %s" % f, read_secs=6, idle_gap=1.0) or ""))
    m = OFF7A_RE.search(B.mon(sid, "hw acks", read_secs=6, idle_gap=1.0) or "")   # the 0x7a power-class restages
    if m:
        d["hw:0x7a_restaged"] = int(m.group(1))
    return d


OVER_RE = re.compile(r"^OVER (\{.*\})[ \t\r]*$", re.M)
VOICE_MIN_S = 0.9   # an over this long is a `dmr2 tx d1` voice primer (~1.1 s on air); a 5-block `ctl send` is ~0.7 s


def _overs_read(txt):
    """gr_demod --overs output -> [over dict] in time order (gr_demod.over_stats)."""
    import json
    out = []
    for m in OVER_RE.finditer(txt or ""):
        try:
            out.append(json.loads(m.group(1)))
        except ValueError:
            pass
    return out


def _overs_to_rounds(ov, part):
    """The HackRF's overs (in time order) -> ([(message over, on-air gap s), ...] one per round of `part`, "") or
    (None, reason). Expected per arm: voice = primer + message, data-* = message + message, none = message alone; an over is
    a voice primer when it lasts >= VOICE_MIN_S. ANY other sequence — a missed over, an extra key (the RX answering, a
    time-sync ask) — withholds the whole chunk: an over attributed to the wrong round is a wrong number. The gap is from the
    end of the over before the message (its primer, or the previous round's message) to the message's start, on the air."""
    exp = []
    for (_, primer) in part:
        k = _arm(primer)[0]
        exp += (["V"] if k == "voice" else ["M"] if k == "data" else []) + ["M"]
    got = ["V" if (o["t1"] - o["t0"]) >= VOICE_MIN_S else "M" for o in ov]
    if got != exp:
        return None, "over sequence %s != expected %s" % ("".join(got) or "-", "".join(exp))
    out, i = [], 0
    for (_, primer) in part:
        i += 1 if _arm(primer)[0] in ("voice", "data") else 0
        out.append((ov[i], (ov[i]["t0"] - ov[i - 1]["t1"]) if i > 0 else None))
        i += 1
    return out, ""


def _overs_report(ctx, ovrows):
    """The SENDER per message over, by arm and outcome: carrier offset relative to its chunk's median message (cancels
    the HackRF's LO error), RMS deviation, first-burst transient, burst-to-burst spread, on-air gap. Mean +- standard error;
    one message's offset scatters ~38 Hz and its first burst ~126 Hz from the symbols alone (gr_demod.over_stats)."""
    if not ovrows:
        ctx.log("  ⇒ sender per over: NO chunk attributable — nothing to compare"); return
    med = {}
    for c in {r[0] for r in ovrows}:
        x = sorted(r[4]["off_hz"] for r in ovrows if r[0] == c)
        med[c] = x[len(x) // 2]
    def ms(v):
        if not v:
            return "-"
        m = sum(v) / len(v)
        se = (sum((a - m) ** 2 for a in v) / (len(v) - 1)) ** 0.5 / len(v) ** 0.5 if len(v) > 1 else float("nan")
        return "%+6.0f±%-3.0f" % (m, se)
    ctx.log("  ⇒ the SENDER per message over (HackRF; offset vs its chunk's median message, Hz):")
    ctx.log("    %-18s %-11s %3s  %-11s %-11s %-11s %-11s %s" % ("arm", "outcome", "n", "offset", "rms dev", "1st burst",
                                                             "burst sd", "on-air gap s"))
    for blk, arm in sorted({(str(r[1]), r[2]) for r in ovrows}):
        for good in (True, False):
            g = [r for r in ovrows if str(r[1]) == blk and r[2] == arm and (r[3] == "DELIVERED") == good]
            if not g:
                continue
            gaps = sorted(r[5] for r in g if r[5] is not None)
            ctx.log("    %-18s %-11s %3d  %-11s %-11s %-11s %-11s %s" % (
                ("%s %s" % (blk, arm))[-18:], "delivered" if good else "LOST", len(g), ms([r[4]["off_hz"] - med[r[0]] for r in g]),
                ms([r[4]["rms_hz"] for r in g]), ms([r[4]["first_hz"] for r in g]), ms([r[4]["burst_sd_hz"] for r in g]),
                ("%.2f-%.2f" % (gaps[0], gaps[-1])) if gaps else "-"))


def _snap_ok(d, which):
    """A snapshot PARSED: all 192 AT1846S registers (which="all") and an answer — data or a no-answer — from every SCT field."""
    if which != "sct" and sum(1 for k in d if k.startswith("b")) < 0x80 + 0x40:
        return False
    return all(("sct:0x%s" % f) in d or (f == "6c" and "sct6c:nb" in d) for f in SCT_READBACK)


def _regs_report(ctx, idle, rows, which="all"):
    """Which registers / SCT fields differ (a) after a received call vs idle, (b) between the rounds that LOST the message
    and those that delivered it. rows = [(tag, snapshot, arm)]; idle = [snapshot]. A value that already varies at idle
    (RSSI, noise) is reported as such, never as a finding; a finding needs EVERY lost value outside the delivered RANGE
    (set disjointness alone flags continuous status values on n=2). Then DEMOD_GAIN per arm."""
    snaps = idle + [r[1] for r in rows]
    empty = sum(1 for d in snaps if not _snap_ok(d, which))
    if empty or not idle or not rows:
        # FAIL CLOSED: if EVERY snapshot parsed EMPTY (e.g. the console strips the rows' leading spaces and a regex
        # required them) the comparison would report "none — every register matched"; an instrument that reads the
        # same on both outcomes measures nothing (R-P1). A short snapshot voids the comparison; it never passes as "none".
        ctx.log("  ⛔ readback VOID: %d of %d snapshot(s) did not parse (%s) — no comparison"
                % (empty, len(snaps), "every SCT field" if which == "sct" else "192 AT1846S registers + every SCT field"))
        return
    keys = sorted({k for d in snaps for k in d})
    iv = {k: {d[k] for d in idle if k in d} for k in keys}
    lost = [r[1] for r in rows if r[0] != "DELIVERED"]; good = [r[1] for r in rows if r[0] == "DELIVERED"]
    hits = 0
    ctx.log("  %s readback: %d idle snapshot(s), %d after a call (%d lost, %d delivered); values that move:" %
            ("SCT" if which == "sct" else "AT1846S + SCT", len(idle), len(rows), len(lost), len(good)))
    for k in keys:
        a = {d[k] for d in good if k in d}; b = {d[k] for d in lost if k in d}
        if not (a | b) - iv[k] and not (b - a and a - b):
            continue
        hits += 1
        f = lambda S: ",".join(("none" if x < 0 else "%04x" % x) for x in sorted(S)) or "-"
        out = bool(a) and bool(b) and all(x < min(a) or x > max(a) for x in b)
        ctx.log("    %-8s idle {%s}%s  delivered {%s}  lost {%s}%s" % (k, f(iv[k]), " (varies at idle)" if len(iv[k]) > 1 else "",
                f(a), f(b), "   <- SEPARATES: every lost value outside the delivered range (n lost=%d)" % len(lost) if out else ""))
    if not hits:
        ctx.log("    none — every register read after a call matched an idle value")
    # PER BLOCK (phases=): a value whose LAST block's readings all lie outside the FIRST block's range: the state one
    # phase left that the other did not have (with regson=tx: what a High key leaves in the sender)
    blks = []
    for r in rows:
        if len(r) > 3 and r[3] not in blks:
            blks.append(r[3])
    if len(blks) > 1:
        first = [r[1] for r in rows if r[3] == blks[0]]; last = [r[1] for r in rows if r[3] == blks[-1]]
        ctx.log("  per block, %s vs %s (%d vs %d snapshots): values whose %s readings all lie outside %s's range:"
                % (blks[0], blks[-1], len(first), len(last), blks[-1], blks[0]))
        hit = 0
        for k in keys:
            a = [d[k] for d in first if k in d]; b = [d[k] for d in last if k in d]
            if a and b and all(x < min(a) or x > max(a) for x in b):
                hit += 1
                mid = sorted({d[k] for r_ in rows if r_[3] not in (blks[0], blks[-1]) for d in [r_[1]] if k in d})
                f = lambda S: ",".join(("none" if x < 0 else "%04x" % x) for x in sorted(set(S))) or "-"
                ctx.log("    %-18s %s {%s}  ->  %s {%s}%s" % (k, blks[0], f(a), blks[-1], f(b),
                        ("   (between: {%s})" % f(mid)) if mid else ""))
        if not hit:
            ctx.log("    none — every value read in %s lies within %s's range" % (blks[-1], blks[0]))
    # DEMOD_GAIN 0x1c reads back the gain the SCT's AUTO calibration set (0 = auto is written, as stock): 0x0800 = 0 dB
    # is the not-yet-calibrated value; a voice call leaves it there 27/32, a data call leaves it ~+7 dB
    ctx.log("  DEMOD_GAIN 0x1c right after the primer (Q16.11, 0x0800 = 0 dB = auto-cal not set):")
    for arm in sorted({r[2] for r in rows}):
        x = [(r[0], r[1].get("sct:0x1c")) for r in rows if r[2] == arm]
        z = [t for t, g in x if g == 0x0800]
        c = [(t, g) for t, g in x if g not in (0x0800, None, -1)]
        db = sorted(20.0 * math.log10(g / 2048.0) for _, g in c)
        ctx.log("    %-9s 0 dB: %2d round(s), %d lost   calibrated: %2d, %d lost%s   unread: %d"
                % (arm, len(z), sum(t != "DELIVERED" for t in z), len(c), sum(t != "DELIVERED" for t, _ in c),
                   (" (median %+.1f dB)" % db[len(db) // 2]) if db else "", len(x) - len(z) - len(c)))


def _arm(primer):
    """A recover ARM -> (kind, power): 'low' / 'high' = a 1 s VOICE primer at that power (the original arms);
    'data-low' / 'data-high' = ONE data message at that power — a received DATA call first, as pairing's back-to-back frames;
    'none' = NO primer — the in-run CONTROL: the message alone, interleaved with the others so a drift over the run hits every
    arm alike (the 72/72 'nothing before it' baseline came from other runs at other times)."""
    if primer == "none":
        return ("none", None)
    return ("data", primer[5:]) if primer.startswith("data-") else ("voice", primer)


def _recover_one(ctx, primer, gap, paylen, tape=None, regs=False, msgpwr="low", regson="rx", blk=""):
    """ONE round: the arm's primer (_arm), `gap` s, then one data message at `msgpwr` -> (tag, detail, rel, eff_gap, ptag).
    After a DATA primer the RX `ctl` is read before the message, so the message's verdict is the delta from there (the primer's
    own header / parked bursts cannot leak into it) and the primer gets its own verdict `ptag`; a VOICE primer moves no `ctl`
    counter, so its message is scored from c0 with no read in the gap (the original timing). eff_gap = the MEASURED seconds from the primer's end to the message's send — every read in between
    (the `ctl` read, regs=) lengthens it, which is why it is measured and never taken from `gap`. tape=<artifact prefix>: the
    RX's HPI wire is taped FILL-ONCE from just before the primer and saved as <prefix>_<tag>.txt (_common.save_rx_tape, R-S5);
    the boot fault tape is put back after."""
    kind, pwr = _arm(primer)
    c0 = _ctl_counts(B.mon(B.RX_ID, "ctl", read_secs=10) or "")
    if tape:
        B.mon(B.RX_ID, "sct tape", read_secs=4)       # FILL-ONCE from here (keyafter's convention)
    if kind == "data":
        B.mon(B.TX_ID, "ctl pwr %s" % pwr, read_secs=6)
        v = B.mon(B.TX_ID, "ctl send %s" % paylen, read_secs=8, idle_gap=1.5) or ""
        t_end = time.time()
        B.mon(B.TX_ID, "ctl pwr %s" % msgpwr, read_secs=6)
    elif kind == "none":
        v, t_end = "", time.time()                 # no primer: the gap runs from the baseline read
    else:
        B.mon(B.TX_ID, "rf pwr %s" % pwr, read_secs=4, idle_gap=1.0)
        v = B.mon(B.TX_ID, "dmr2 tx d1", read_secs=12, idle_gap=0.6) or ""
        t_end = time.time()
    if kind == "data":
        time.sleep(1.5)                            # the primer's last burst reaches the RX's counters
        cm = _ctl_counts(B.mon(B.RX_ID, "ctl", read_secs=10) or "")
        ptag, _ = _classify(c0, cm)
    else:
        # a voice primer moves no `ctl` counter, so c0 is its message's baseline, and NO read lengthens its gap: this
        # is the original arm's timing exactly. With a mid read the voice arm's measured gap is 4.3 s and it goes 32/32
        # where the original timing loses ~1 in 6: the read must not be the difference.
        cm, ptag = c0, "NOTHING"
    # the RECEIVER's state right after the received call, or, regson=tx, the SENDER's right after its own over
    snap = _regs_read(B.TX_ID if regson == "tx" else B.RX_ID, regs) if regs else None
    time.sleep(gap)
    t_send = time.time()
    tx = B.mon(B.TX_ID, "ctl send %s" % paylen, read_secs=8, idle_gap=1.5) or ""
    time.sleep(2.0)
    tag, detail = _classify(cm, _ctl_counts(B.mon(B.RX_ID, "ctl", read_secs=10) or ""))
    if "OK" not in tx:
        tag, detail = "TX-NOT-SENT", "the TX `ctl send` did not answer OK"
    if kind == "data" and "OK" not in v:
        tag, detail = "TX-NOT-SENT", "the PRIMER `ctl send` did not answer OK"
    if tape:
        import _common as C
        C.save_rx_tape(ctx, "%s_%s.txt" % (tape, tag), label="(RX, primer %s, gap %gs -> %s)" % (primer, gap, tag), sid=B.RX_ID)
        B.mon(B.RX_ID, "sct tape fault", read_secs=4)  # back to the boot-armed fault tape
    if kind == "data":
        rel = "data primer %s" % ptag
    elif kind == "none":
        rel = "no primer"
    else:
        m = re.search(r"relayed=(\d+)", v)
        rel = "voice relayed=%s" % (m.group(1) if m else "?")
    if regs:
        g_regs_rows.append((tag, snap or {}, primer, blk))
    return tag, detail, rel, t_send - t_end, ptag


def _plan(gaps, n, primers, phases=None):
    """The recover plan -> (blocks, rounds). One block per gap (ABBA over the arms, n each: the original design), or
    with phases = [arms, ...] one block per PHASE, in sequence, at gaps[0] and with NO retune between them: a state one phase
    leaves (a High key's, say) is still there in the next, where between two runs the teardown + preflight retune clears it.
    blocks = [(label, gap, arms)]; rounds = [(label, gap, arm)]."""
    blocks = ([("phase %d" % (i + 1), gaps[0], tuple(a)) for i, a in enumerate(phases)] if phases
              else [("gap %gs" % g, g, tuple(primers)) for g in gaps])
    rounds = []
    for (lab, g, arms) in blocks:
        for k in range(n):
            rounds += [(lab, g, p) for p in (arms if k % 2 == 0 else tuple(reversed(arms)))]   # ABBA
    return blocks, rounds


STUCK_KEYS = ("b0:0x1b", "b0:0x1c", "b0:0x20", "b0:0x23", "b1:0x1c", "b1:0x1d", "sct:0x1c")   # the readouts that moved


def _stuck_table(steps):
    """[(step label, [snapshot, ...]), ...] (steps[0] = clean, steps[1] = right after the High key, then the retunes) -> report
    lines: each STUCK_KEYS readout per step, then per key whether it MOVED (every post-High value outside the clean range) and,
    for each later step, whether it reads STUCK-like or CLEAN-like — nearest of the two reference means. Nearest, not "inside the
    clean range": these readouts pack two bytes (RSSI in 0x1b's high byte), and one count of low-byte noise put a clean value
    "outside" a strict range (the selftest's own case)."""
    f = lambda v: "----" if v is None else ("none" if v < 0 else "%04x" % v)
    out = ["    %-22s " % "step" + " ".join("%-11s" % k for k in STUCK_KEYS)]
    for lab, snaps in steps:
        out.append("    %-22s " % lab + " ".join("%-11s" % "/".join(f(d.get(k)) for d in snaps) for k in STUCK_KEYS))
    vals = lambda k, snaps: [d[k] for d in snaps if k in d and d[k] >= 0]
    mean = lambda v: sum(v) / float(len(v))
    for k in STUCK_KEYS:
        c, s_ = vals(k, steps[0][1]), vals(k, steps[1][1])
        if not c or not s_:
            out.append("    %-10s UNREAD" % k); continue
        if not all(x < min(c) or x > max(c) for x in s_):
            out.append("    %-10s did not move after the High key" % k); continue
        cm, sm = mean(c), mean(s_)
        verdict = []
        for lab, snaps in steps[2:]:
            v = vals(k, snaps)
            verdict.append("%s: %s" % (lab, "UNREAD" if not v else ("CLEAN-like" if abs(mean(v) - cm) < abs(mean(v) - sm)
                                                                     else "STUCK-like")))
        out.append("    %-10s MOVED (clean %s -> %s)   %s" % (k, f(int(cm)), f(int(sm)), "   ".join(verdict)))
    return out


REG30_RE = re.compile(r"reg 30 = ([0-9a-fA-F]{4})")


def _rx_edge_vals(v):
    """Stock's RX-enable edge (0x30 = x006 -> x026, rx_on = bit 5) from the live 0x30 value -> (off, on),
    or None when the receiver is not on (rx_on clear) or the transmitter is (tx_on, bit 6 — never touched from here)."""
    if v is None or not (v & 0x0020) or (v & 0x0040):
        return None
    return (v & ~0x0020, v)


def _stuck(ctx, cycles, khz, steps=("sender", "receiver")):
    """WHICH RADIO holds the state a High key leaves. After a High phase the RECEIVER's idle readouts (RSSI b0 0x1b,
    status b0 0x1c bit 15, b1 0x1c/0x1d, b0 0x20/0x23) can sit outside their pre-High ranges with no carrier on: either
    the sender now EMITS something between overs, or the receiver holds a changed state. Per cycle: RX idle read (the
    clean reference) -> the TX keys High then Low (`rf pwr high ; dmr2 tx d1 ; rf pwr low ; dmr2 tx d1`) -> RX idle read ->
    the SENDER retuned alone (`rf freq <khz>`, the one channel setter) -> RX idle read -> the RECEIVER retuned alone -> RX
    idle read. A readout that comes back after the sender's retune = the sender emits; after the receiver's = the receiver
    holds it. Every read is two snapshots 3 s apart, at idle, >= 3 s after the last key or retune. KEYS THE PA.
    steps= (default sender,receiver) orders the actions after the High key: sender / receiver = that radio's `rf freq`;
    edge = ONLY the receiver's RX-enable edge (stock's, 0x30 rx_on off -> on; `rf w 30`, tx_on never set): is
    the state the RX chain's own (cleared by the edge alone) or something the full retune re-writes?"""
    ctx.log("")
    ctx.log("── STUCK: TX %s keys High then Low; RX %s read at idle; then each radio retuned ALONE (rf freq %d); %d cycle(s) ──"
            % (B.TX_ID, B.RX_ID, khz, cycles))
    ctx.log("  ⚠ KEYS THE PA (two 1 s voice overs per cycle -> dummy load)")
    def rd(lab):
        time.sleep(3.0)
        sn = []
        for _ in range(2):
            sn.append(_regs_read(B.RX_ID, "all")); time.sleep(3.0)
        bad = sum(1 for d in sn if not _snap_ok(d, "all"))
        if bad:
            ctx.log("  ⚠ %s: %d of 2 snapshot(s) did not parse — that step is UNREAD" % (lab, bad))
            sn = [d for d in sn if _snap_ok(d, "all")]
        return (lab, sn)
    def retune(sid, who):
        r = " ".join((B.mon(sid, "rf freq %d" % khz, read_secs=10, idle_gap=1.5) or "").split())
        ok = "LOCKED" in r
        ctx.log("  %s (%s) rf freq %d -> %s" % (who, sid, khz, "LOCKED" if ok else "⚠ " + r[:80]))
        return ok
    allsteps, keyed = [], 0
    seq = tuple(steps)
    try:
        for c in range(cycles):
            steps = [rd("c%d clean" % (c + 1))]
            for lvl in ("high", "low"):
                B.mon(B.TX_ID, "rf pwr %s" % lvl, read_secs=4, idle_gap=1.0)
                v = B.mon(B.TX_ID, "dmr2 tx d1", read_secs=12, idle_gap=0.6) or ""
                keyed += 1 if "relayed=" in v else 0
            steps.append(rd("c%d after High+Low" % (c + 1)))
            for st_ in seq:
                if st_ == "sender":
                    retune(B.TX_ID, "SENDER"); steps.append(rd("c%d sender retuned" % (c + 1)))
                elif st_ == "receiver":
                    retune(B.RX_ID, "RECEIVER"); steps.append(rd("c%d receiver retuned" % (c + 1)))
                elif st_ == "edge":
                    m = REG30_RE.search(B.mon(B.RX_ID, "rf r 0x30", read_secs=6, idle_gap=1.0) or "")
                    ev = _rx_edge_vals(int(m.group(1), 16) if m else None)
                    if ev is None:
                        ctx.log("  ⛔ RECEIVER 0x30 %s — no rx_on edge applied" % (("= %s (rx_on not set, or tx_on set)" % m.group(1))
                                                                                if m else "UNREAD"))
                    else:
                        r1 = B.mon(B.RX_ID, "rf w 0x30 0x%04x" % ev[0], read_secs=4, idle_gap=0.5) or ""
                        r2 = B.mon(B.RX_ID, "rf w 0x30 0x%04x" % ev[1], read_secs=4, idle_gap=0.5) or ""
                        m2 = REG30_RE.search(B.mon(B.RX_ID, "rf r 0x30", read_secs=6, idle_gap=1.0) or "")
                        ctx.log("  RECEIVER (%s) rx_on edge 0x30 %04x -> %04x -> %04x: %s, read back %s" % (
                            B.RX_ID, ev[1], ev[0], ev[1], "ok" if "ok" in r1 and "ok" in r2 else "⚠ " + " ".join((r1 + r2).split())[:60],
                            m2.group(1) if m2 else "UNREAD"))
                    steps.append(rd("c%d receiver rx_on edge" % (c + 1)))
            if any(not sn for _, sn in steps):
                ctx.log("  ⛔ cycle %d: a step is UNREAD — no verdict for it" % (c + 1))
            else:
                for ln in _stuck_table(steps):
                    ctx.log(ln)
            allsteps += steps
    finally:
        B.mon(B.TX_ID, "rf pwr low", read_secs=4, idle_gap=1.0)                   # the bench's standing Tx Power
    ctx.log("  sender keyed %d of %d voice overs" % (keyed, 2 * cycles))
    ctx.record(rx_required=True, kind="ctlrx-stuck", relayed=keyed, sub_frames=len(allsteps), rx_answered=bool(allsteps))
    return 0 if keyed == 2 * cycles and all(sn for _, sn in allsteps) else 1


def _blk(lab, g):
    """A block's display name: 'gap 0.5s' as it always printed, or 'phase 2 (gap 0.5s)'."""
    return ("gap %3.1fs" % g) if lab.startswith("gap") else "%s (gap %gs)" % (lab, g)


def _recover(ctx, gaps, n, paylen, hackrf=False, tape="0", msgpwr="low", regs=False, primers=("low", "high"), phases=None,
             regson="rx"):
    """A strong over before a Low data message: see the module docstring (mode=recover). hackrf=1: each chunk of rounds
    is recorded (oraclecap's capture + dsd-fme, capqual-gated, R-S5) and every Low message is scored by the HackRF too — so a
    message the RX lost while the HackRF decoded it clean is the RX's fault, and one the HackRF also saw corrupt is the air's."""
    if tape not in ("0", "1"):                   # the retired flag|lost tapes are refused, never ignored:
                                                 # FIRST, before any radio command (the `ctl pwr` below is restored only by the finally)
        ctx.log("  ⛔ tape=%s — 0|1 (tape=flag|lost were retired with their firmware triggers)" % tape); return 1
    import _common as C, benchlib as BL
    hi, lo = C.cal_apc(B.TX_ID, "high"), C.cal_apc(B.TX_ID, "low")
    ctx.log("")
    blocks, plan = _plan(gaps, n, primers, phases)
    arms_txt = " | ".join("+".join(a) for a in phases) + " (PHASES, in sequence)" if phases else "/".join(primers)
    fmt = ("── RECOVERY: TX %s, primer arms " + arms_txt + " (High = %s, Low = %s; data-* = one data message as the "
           "primer), then ONE data message at %s; RX %s; gaps %s s; %d per arm per block%s ──")
    ctx.log(fmt % (B.TX_ID, BL.apc_fmt(hi) if hi is not None else "?", BL.apc_fmt(lo) if lo is not None else "?", msgpwr,
                   B.RX_ID, ",".join("%g" % g for g in gaps), n, "; HackRF on" if hackrf else ""))
    ctx.log("  ⚠ KEYS THE PA (voice + control bursts -> dummy load)")
    # The try opens BEFORE `ctl pwr` is sent: its finally restores `ctl pwr auto` (and the standing `rf pwr low`), so
    # a refusal below (the reply without FIXED, the hackrf= DMR id unread) cannot leave the TX radio's control power
    # fixed at Low. _selftest drives both refusals through a fake bench.
    try:
        r = B.mon(B.TX_ID, "ctl pwr %s" % msgpwr, read_secs=6) or ""
        if "FIXED" not in r:
            ctx.log("  ⛔ could not fix the data message at %s — refusing to run" % msgpwr); return 1
        tx_id = None
        if hackrf:
            m = DMRID.search(B.mon(B.TX_ID, "dmrid", read_secs=8) or "")
            tx_id = int(m.group(1)) if m else None
            if tx_id is None:
                ctx.log("  ⛔ hackrf=1: could not read the TX's DMR id — no attribution possible"); return 1
        rows = []
        rlab = []                                      # the block label of each row (gap or phase)
        idle = []
        egaps = {}                                     # (block, arm) -> the MEASURED primer-end -> message-send seconds
        ovrows = []                                    # (chunk, gap, arm, tag, message over, on-air gap) — hackrf=1
        plost = []                                     # data primers the RX itself did not deliver
        del g_regs_rows[:]
        if regs:                                       # the idle baseline: two reads, a few seconds apart, no call
            for _ in range(2):
                idle.append(_regs_read(B.TX_ID if regson == "tx" else B.RX_ID, regs)); time.sleep(3.0)
        chunk = 8 if hackrf else len(plan)            # one HackRF capture (the IQ-size cap below) spans 8 rounds of ~15 s
        for c0 in range(0, len(plan), chunk):
            part = plan[c0:c0 + chunk]
            h = None
            if hackrf:
                import oraclecap as OC
                iq = ctx.artifact("recover_%d.iq" % (c0 // chunk))
                lna, vga = BL.gain_for(B.TX_ID)
                h = {"p": OC._hackrf_start(ctx, iq, min(150, 18 * len(part) + 10), lna, vga, khz=440000), "iq": iq}
                time.sleep(2.0)
            got = []
            for (lab, g, primer) in part:
                tag, detail, rel, eg, ptag = _recover_one(ctx, primer, g, paylen,
                                                          tape=("recover_tape_%02d" % len(rows + got)) if tape == "1" else None,
                                                          regs=regs, msgpwr=msgpwr, regson=regson, blk=lab)
                got.append((lab, g, primer, tag, detail, rel))
                egaps.setdefault((lab, primer), []).append(eg)
                if _arm(primer)[0] == "data" and ptag != "DELIVERED":
                    plost.append(primer)
            hv = [None] * len(part)
            if h:
                try:
                    h["p"].wait(timeout=200)
                except Exception:
                    ctx.procs.kill(h["p"])
                qual = OC.capqual(ctx, h["iq"])
                ovname = "gr_overs_%d.txt" % (c0 // chunk)
                msgs = _dsd_msgs(OC._hackrf_decode(ctx, h["iq"], overs=ovname), tx_id)
                try:
                    ovs = _overs_read(open(ctx.artifact(ovname)).read())
                except OSError:
                    ovs = []
                ovm, why = _overs_to_rounds(ovs, [x[1:] for x in part[:len(got)]])
                if ovm is None or not qual:
                    ctx.log("  HackRF chunk %d: per-over attribution WITHHELD — %s" % (c0 // chunk, why or "capqual FAIL"))
                    ovm = None
                try:
                    os.remove(h["iq"])
                except OSError:
                    pass
                import shutil
                try:
                    shutil.copy(ctx.artifact("hackrf_dsd.txt"), ctx.artifact("hackrf_dsd_%d.txt" % (c0 // chunk)))
                except OSError:
                    pass
                ctx.log("  HackRF chunk %d: capqual %s, %d data message(s) from %d decoded for %d round(s)%s"
                        % (c0 // chunk, "PASS" if qual else "FAIL (decode not believed)", len(msgs), tx_id, len(part),
                           "" if len(msgs) == len(part) else " — COUNT MISMATCH: per-round attribution withheld"))
                if qual and len(msgs) == len(part):
                    hv = [_dsd_verdict(x) for x in msgs]
            for k_, ((lab, g, primer, tag, detail, rel), v) in enumerate(zip(got, hv)):
                rows.append((g, primer, tag, v)); rlab.append(lab)
                ox = ""
                if h and ovm is not None:
                    o_, gap_ = ovm[k_]
                    ovrows.append((c0 // chunk, lab, primer, tag, o_, gap_))
                    ox = "  air: gap %s off %+.0f rms %.0f 1st %+.0f" % ("%.2fs" % gap_ if gap_ is not None else "-", o_["off_hz"],
                                                                        o_["rms_hz"], o_["first_hz"])
                ctx.log("  %s primer %-9s (%s) -> Low message %-11s%s %s%s"
                        % (_blk(lab, g), primer, rel, tag, ("  HackRF %-9s" % v) if hackrf else "", detail, ox))
    finally:
        B.mon(B.TX_ID, "rf pwr low", read_secs=4, idle_gap=1.0)                   # the bench's standing Tx Power
        r = B.mon(B.TX_ID, "ctl pwr auto", read_secs=6) or ""
        ctx.log("  %s rf pwr low; ctl pwr restored: %s" % (B.TX_ID, "auto" if "AUTO" in r else "⚠ " + " ".join(r.split())[:60]))
    ctx.log("")
    for (lab, g, arms) in blocks:
        for primer in arms:
            x = [r_[2] for l_, r_ in zip(rlab, rows) if l_ == lab and r_[1] == primer]
            e = sorted(egaps.get((lab, primer), [])) or [0.0]
            ctx.log("  ⇒ %s, primer %-9s: Low message DELIVERED %d/%d   outcomes: %-28s measured gap %.1f-%.1f s "
                    "(median %.1f)" % (_blk(lab, g), primer, sum(1 for t in x if t == "DELIVERED"), len(x),
                                       ",".join(sorted(set(x))), e[0], e[-1], e[len(e) // 2]))
    if plost:
        ctx.log("  ⚠ %d DATA primer(s) the RX did not deliver itself (%s) — those rounds' message followed a received but LOST "
                "call" % (len(plost), ",".join(plost)))
    if hackrf:
        _overs_report(ctx, ovrows)
        att = [(t, v) for (_, _, t, v) in rows if v is not None]
        lost = [(t, v) for (t, v) in att if t != "DELIVERED"]
        ctx.log("  ⇒ HackRF attribution (%d of %d rounds attributable): of %d messages the RX LOST, the HackRF decoded %d CLEAN "
                "(the RX's fault), %d CORRUPT (the air's), %d header-only; of %d the RX got, the HackRF saw %d corrupt"
                % (len(att), len(rows), len(lost), sum(1 for _, v in lost if v == "CLEAN"),
                   sum(1 for _, v in lost if v == "CORRUPT"), sum(1 for _, v in lost if v == "NO-BLOCKS"),
                   len(att) - len(lost), sum(1 for t, v in att if t == "DELIVERED" and v == "CORRUPT")))
    if regs:
        for _ in range(2):                         # ...and again at the end (R-P3), after the last call has aged
            time.sleep(5.0); idle.append(_regs_read(B.TX_ID if regson == "tx" else B.RX_ID, regs))
        _regs_report(ctx, idle, g_regs_rows, regs)
    ok = all(t not in ("TX-NOT-SENT", "UNREAD") for (_, _, t, _) in rows)
    ctx.record(rx_required=True, kind="ctlrx-recover", relayed=len(rows), sub_frames=sum(1 for r_ in rows if r_[2] == "DELIVERED"),
               rx_answered=True)
    return 0 if ok else 1


def _ctl_counts(ct):
    """RX `ctl` -> the cumulative counters a message moves: ok, reject, parked, msgs, hdrs, and the reasm state."""
    # an UNREAD `ctl` (a busy console after the listen) is None, not zeros: a zero baseline would turn the since-boot ok
    # count into a "delivered" delta (R-M1), and a zero after-read into negative deltas = "NOTHING".
    if not CTL_OK.search(ct or ""):
        return None
    b = BURSTS.search(ct or ""); r = REASM.search(ct or ""); r2 = None if r else ROWS2.search(ct or "")
    out = {"ok": _grp(CTL_OK, ct), "reject": _grp(CTL_REJ, ct),
           "parked": int(b.group(1)) if b else 0, "msgs": int(b.group(2)) if b else 0,
           "hdrs": int(r.group(5)) if r else 0,
           "want": r.group(2) if r else "?", "got": r.group(3) if r else "?", "seen": (r.group(4) if r else None)}
    if r2:   # v2: the message's k and the rows held of it; no block mask
        out.update(hdrs=int(r2.group(10)), want=r2.group(14), got=r2.group(13), seen=None)
    return out


def _classify(a, b):
    """ONE message's verdict from the DELTA of two `ctl` snapshots, never from the absolute reasm state, which keeps
    showing the LAST message that reached it (a stale 'block 2 lost' printed ten times over while the RX received
    nothing at all). Returns (tag, detail)."""
    if a is None or b is None:   # no reading is no verdict
        return "UNREAD", "the RX `ctl` %s read failed — no verdict" % ("baseline" if a is None else "after")
    d = {k: b[k] - a[k] for k in ("ok", "reject", "parked", "msgs", "hdrs")}
    if d["ok"] >= 1:
        return "DELIVERED", ""
    if d["msgs"] >= 1:
        return "REJECTED", "reassembled but not accepted (reject +%d) — corrupted bytes, CMAC failed" % d["reject"]
    if d["hdrs"] >= 1:
        return "INCOMPLETE", "header seen, blocks lost: want=%s got=%s seen=%s" % (b["want"], b["got"], b["seen"] or "?")
    if d["parked"] >= 1:
        return "NO-HEADER", "%d burst(s) parked but no data header — reassembly never started" % d["parked"]
    return "NOTHING", "the RX parked no burst at all for this message"


def _ctl_one(ctx, k, n, paylen, rxwin):
    """ONE control message: RX in data-RX, TX `ctl send`, then the RX verdict from counter DELTAS."""
    box = {}
    c0 = _ctl_counts(B.mon(B.RX_ID, "ctl", read_secs=10) or "")
    th = threading.Thread(target=_rx_listen, args=("dmr2 rx d%d data" % rxwin, rxwin, box), daemon=True)
    th.start()
    time.sleep(5.0)
    tx = B.mon(B.TX_ID, "ctl send %s" % paylen, read_secs=25, idle_gap=3.0) or ""
    sent = "OK" in tx
    ctt = B.mon(B.TX_ID, "ctl", read_secs=10) or ""
    tr = TRAIN.search(ctt)
    trs = "?"
    if tr:
        gaps = [] if "none" in tr.group(2) else [int(x) for x in tr.group(2).split()]
        trs = "%d bursts, %d slot-paced" % (len(gaps), sum(1 for g in gaps if 40 <= g <= 90))
    th.join(timeout=rxwin + 30)
    c1 = _ctl_counts(B.mon(B.RX_ID, "ctl", read_secs=10) or "")
    tag, detail = _classify(c0, c1)
    ctx.log("  [%2d/%d] TX %s (%s)   RX %-10s %s" % (k, n, "sent" if sent else "SEND FAILED", trs, tag, detail))
    ctx.log("         RX listen  %s" % _demod(box.get("rx")))
    return sent, tag


def _arq_one(ctx, k, n, paylen, rxid, rxwin):
    """ONE individual message under stock's ARQ. The RX listens (it ACKs from its listen loop); the TX's ARQ
    runs in its idle tick, so the recipe only POLLS its `ctl` until the slot clears."""
    box = {}
    r0 = _ctl_counts(B.mon(B.RX_ID, "ctl", read_secs=10) or ""); ra0 = _arq(B.mon(B.RX_ID, "ctl", read_secs=10) or "")
    tct0 = B.mon(B.TX_ID, "ctl", read_secs=10) or ""
    t0 = _arq(tct0)
    ts0 = _txrx(B.mon(B.TX_ID, "dmr2 stat", read_secs=20) or "", tct0)   # the SENDER's receive side, baseline
    if t0 is None or ra0 is None:
        ctx.log("  ⛔ `ctl` prints no arq: line — a build without ARQ"); return False, "NO-ARQ"
    if r0 is None:   # an unread RX baseline cannot be differenced
        ctx.log("  [%2d/%d] RX `ctl` baseline UNREAD — not sent, no verdict" % (k, n)); return False, "UNREAD"
    th = threading.Thread(target=_rx_listen, args=("dmr2 rx d%d data" % rxwin, rxwin, box), daemon=True)
    th.start()
    time.sleep(5.0)
    tx = B.mon(B.TX_ID, "ctl send %s %d" % (paylen, rxid), read_secs=25, idle_gap=3.0) or ""
    sent = "OK" in tx or "ARQ armed" in tx
    t1 = t0; tct1 = tct0; deadline = time.time() + 60.0   # 5 attempts x 7.5 s = 37.5 s + 5 overs (~1.5 s each) + re-arm, + margin
    polled = False
    while time.time() < deadline:
        time.sleep(3.0)
        txt = B.mon(B.TX_ID, "ctl", read_secs=10) or ""
        a = _arq(txt)
        # an UNPARSEABLE reply (the sender mid-resend, its console busy keying) is NOT "slot clear": falling back to the
        # baseline (pending=0) would end the wait at once and give false NONE rows.
        if a is None: continue
        t1, tct1, polled = a, txt, True
        if t1["pending"] == 0: break
    ts1 = _txrx(B.mon(B.TX_ID, "dmr2 stat", read_secs=20) or "", tct1)
    th.join(timeout=rxwin + 30)
    rct1 = B.mon(B.RX_ID, "ctl", read_secs=10) or ""
    # the RX after-read UNREAD is not "no ACK sent": treating it as the baseline would read every RX column +0
    r1 = _ctl_counts(rct1); ra1 = _arq(rct1)
    d = {key: t1[key] - t0[key] for key in ("sent", "acked", "resends", "failed")}
    rx_read = r1 is not None and ra1 is not None
    ok_d    = (r1["ok"] - r0["ok"]) if rx_read else "?"
    ack_tx  = (ra1["rtx"] - ra0["rtx"]) if rx_read else "?"
    ack_due = (ra1["due"] - ra0["due"]) if rx_read else "?"
    if not polled:         tag = "UNREAD"
    elif d["acked"] >= 1:  tag = "ACKED"
    elif d["failed"] >= 1: tag = "FAILED"
    elif t1["pending"]:    tag = "PENDING"
    else:                  tag = "NONE"
    ctx.log("  [%2d/%d] TX %s  ARQ %-7s attempts=%d  |  RX authenticated=%s ACK-owed=%s ACK-aired=%s  TX resp-rx=%d"
            % (k, n, "sent" if sent else "SEND FAILED", tag, 1 + d["resends"], ok_d, ack_due, ack_tx,
               t1["rrx"] - t0["rrx"]))
    ctx.log("         RX listen  %s" % _demod(box.get("rx")))
    # did the ACK reach the SENDER's baseband (slot/0x77 bursts move) and was it dropped in OUR code
    # (parked moves, resp-rx does not), or did nothing arrive at all?
    ctx.log("         TX receive during the wait: " + "  ".join(
        "%s=%s" % (key, ("%+d" % (ts1[key] - ts0[key])) if (ts0.get(key) is not None and ts1.get(key) is not None) else "?")
        for key in ("slot", "rxev", "lc77", "lc77ok", "lc77rej", "parked", "notours", "badhdr", "resprx")))
    # the timeline, each radio on its own clock: RX = ACK owed->keyed (+ the ACK over), TX = last over's
    # un-key->armed and where the latest carrier landed vs armed. ACK start ~ RX owed->key after the message end;
    # if that is shorter than TX un-key->armed (+ ~300 ms of ACK preambles), the ACK arrives while the sender re-arms.
    for who, txt in (("RX", rct1), ("TX", tct1)):
        m = ARQT.search(txt or "")
        ctx.log("         %s %s" % (who, m.group(0).strip() if m else "arqtime: (absent)"))
    return sent, tag


def _arq_arm(ctx, n, paylen, rxpad, apc):
    m = DMRID.search(B.mon(B.RX_ID, "dmrid", read_secs=8) or "")
    if not m:
        ctx.log("  ⛔ could not read the RX's DMR id (`dmrid`)"); return 1
    rxid = int(m.group(1))
    rxwin = min(B.RX_LISTEN_MAX_S, 60 + rxpad)
    ctx.log("")
    ctx.log("── %d INDIVIDUAL message(s) under stock ARQ: TX `ctl send %s %d` (RX dmrid, DECIMAL), RX `dmr2 rx d%d data`"
            % (n, paylen, rxid, rxwin))
    ctx.log("  ⚠ KEYS THE PA on BOTH radios (message + resends on TX, the ACK on RX)")
    apc = _set_apc(ctx, apc)
    if apc is None:
        return 1
    tags = {}; sent = 0
    try:
        for k in range(1, n + 1):
            s_, t_ = _arq_one(ctx, k, n, paylen, rxid, rxwin)
            sent += s_; tags[t_] = tags.get(t_, 0) + 1
    finally:
        if apc:
            import _common as C; C.txapc_restore(ctx, B.TX_ID)   # the ONE restore (echo-checked)
    ctx.log("")
    import benchlib as BL
    ctx.log("  ⇒ %d/%d messages ACKED under ARQ at TX APC %s   outcomes: %s"
            % (tags.get("ACKED", 0), n, BL.apc_fmt(apc) if apc else "uncapped", ", ".join("%s x%d" % kv for kv in sorted(tags.items()))))
    ctx.record(rx_required=True, kind="ctlrx-arq", relayed=sent, sub_frames=tags.get("ACKED", 0), rx_answered=True)
    return 0 if tags.get("ACKED", 0) == n else 1


def _ctl(ctx, n, paylen, rxpad, apc):
    rxwin = min(B.RX_LISTEN_MAX_S, 6 + rxpad)
    ctx.log("")
    ctx.log("── %d control message(s): TX `ctl send %s`, RX `dmr2 rx d%d data` for each — scored on WHOLE "
            "messages (RX `ctl rx ok` must move) ──" % (n, paylen, rxwin))
    ctx.log("  ⚠ KEYS THE PA (control bursts -> dummy load)")
    apc = _set_apc(ctx, apc)
    if apc is None:
        return 1
    sent = 0; tags = {}
    kc0 = B.mon(B.TX_ID, "ctl", read_secs=10) or ""      # the sender's key history, before
    try:
        for k in range(1, n + 1):
            s_, t_ = _ctl_one(ctx, k, n, paylen, rxwin)
            sent += s_
            if s_: tags[t_] = tags.get(t_, 0) + 1
    finally:
        if apc:
            import _common as C; C.txapc_restore(ctx, B.TX_ID)   # the ONE restore (echo-checked)
    ctx.log("")
    dlv = tags.get("DELIVERED", 0)
    import benchlib as BL
    ks = _keyed_since(kc0, B.mon(B.TX_ID, "ctl", read_secs=10) or "")   # ... and after
    if ks is None:
        ctx.log("  ⚠ the sender's data-key history did not read — the KEYED power of this arm is UNKNOWN (txapc= is only a cap)")
        keyed = "unknown"
    else:
        apcs = sorted({a for _, a, _t in ks})
        keyed = "/".join(BL.apc_fmt(a) for a in apcs) if apcs else "none"
        ctx.log("  sender KEYED (its data-key history, %d keys this arm): %s" % (len(ks), " ".join("%d/%s" % (a, "%02x" % t) for _, a, t in ks)))
    ctx.log("  ⇒ %d/%d messages DELIVERED (of %d sent) — sender KEYED APC %s (cap %s)"
            % (dlv, sent, n, keyed, BL.apc_fmt(apc) if apc else "none"))
    ctx.log("    outcomes: %s" % ", ".join("%s x%d" % (t, c) for t, c in sorted(tags.items())))
    ctx.record(rx_required=True, kind="ctlrx-ctl", relayed=sent, sub_frames=dlv, rx_answered=True)
    return 0 if (sent == n and dlv == n) else 1


def _arg_n(ctx, args, key, dflt, hi):
    """An integer argument clamped to 1..hi, LOUDLY. A silent clamp runs a smaller series than was asked and it reads as
    the series that was asked (e.g. n=24 running 12 per arm with only a header to say so; R-B2's lesson)."""
    want = int(args.get(key, dflt))
    got = max(1, min(hi, want))
    if got != want:
        ctx.log("  ⚠ %s=%d CLAMPED to %d (this recipe's cap) — the series below is %d, not %d" % (key, want, got, got, want))
    return got


def run(ctx, args):
    mode   = args.get("mode", "voice")
    secs   = _arg_n(ctx, args, "secs", "6", 20)
    paylen = args.get("paylen", "14")            # HEX — `ctl send` parses hex
    rxpad  = int(args.get("rxpad", "12"))
    n      = _arg_n(ctx, args, "n", "1", 30) if args.get("mode", "voice") in ("ctl", "arq") else 1
    apc    = args.get("txapc")
    if mode not in ("voice", "ctl", "arq", "keyafter", "turn", "recover", "stuck"):
        ctx.log("mode= must be voice or ctl (got %r)" % mode); return 1

    # seeds must match — a control message that cannot authenticate would read as a broken link
    seeds = {}
    for sid in (B.TX_ID, B.RX_ID):
        import _common as C                       # the ONE seed check-value reader
        seeds[sid] = C.seed_id(B.mon(sid, "cfg show", read_secs=8))
        ctx.log("  %s seed=%s" % (sid, seeds[sid]))
    if None in seeds.values() or len(set(seeds.values())) != 1:
        ctx.log("  ⛔ seeds missing or differ — ABORT (run `benchctl run provision who=both`).")
        return 1
    ctx.log("  seeds MATCH.")
    if mode == "voice": return _voice(ctx, secs, rxpad, apc)
    # pwr=<vlow|low|mid|high|turbo> FIXES the sender's data-burst level (`ctl pwr`, RAM only): ctlqual's and oraclecap's
    # convention (R-S5). Without it a one-shot `ctl send` keys at Low under Auto and txapc= can only LOWER that.
    pwr = args.get("pwr")
    if pwr and mode in ("ctl", "arq"):
        r = B.mon(B.TX_ID, "ctl pwr %s" % pwr, read_secs=6) or ""
        ctx.log("  %s ctl pwr %s -> %s" % (B.TX_ID, pwr, " ".join(r.split())[:90]))
        if "FIXED" not in r:
            ctx.log("  ⛔ could not fix the sender's data-burst level — refusing to run (a point at the wrong level is a wrong number)")
            B.mon(B.TX_ID, "ctl pwr auto", read_secs=6)
            return 1
        try:
            return _arq_arm(ctx, n, paylen, rxpad, apc) if mode == "arq" else _ctl(ctx, n, paylen, rxpad, apc)
        finally:
            r = B.mon(B.TX_ID, "ctl pwr auto", read_secs=6) or ""
            ctx.log("  %s ctl pwr restored: %s" % (B.TX_ID, "auto" if "AUTO" in r else "⚠ " + " ".join(r.split())[:60]))
    if mode == "arq":   return _arq_arm(ctx, n, paylen, rxpad, apc)
    if mode == "recover":
        gaps = [float(g) for g in args.get("gaps", "0.5,2").split(",")]
        phases = [tuple(ph.split("+")) for ph in args["phases"].split(",")] if args.get("phases") else None
        return _recover(ctx, gaps, _arg_n(ctx, args, "n", "8", 32), args.get("paylen", "14"), phases=phases,
                        regson="tx" if args.get("regson") == "tx" else "rx",
                        hackrf=args.get("hackrf", "0") == "1", tape=args.get("tape", "0"),
                        msgpwr=args.get("msgpwr", "low"), regs={"1": "all", "sct": "sct"}.get(args.get("regs", "0"), False),
                        primers=tuple(args.get("primers", "low,high").split(",")))
    if mode == "stuck":
        seq = tuple(args.get("steps", "sender,receiver").split(","))
        if any(x not in ("sender", "receiver", "edge") for x in seq):
            ctx.log("steps= takes sender / receiver / edge (got %r)" % (seq,)); return 1
        return _stuck(ctx, _arg_n(ctx, args, "n", "2", 6), int(args.get("khz", "440000")), seq)
    if mode == "turn":
        delays = [float(g) for g in args.get("delays", "0.8,1.2,1.6,2,3,5").split(",")]
        return _turn(ctx, delays, _arg_n(ctx, args, "n", "3", 10), _arg_n(ctx, args, "ctrl", "4", 10),
                     args.get("paylen", "14"))
    if mode == "keyafter":
        gaps = [float(g) for g in args.get("gaps", "0.5,1,2,4,1,0.5").split(",")]
        return _keyafter(ctx, gaps, args.get("paylen", "4"))
    return _ctl(ctx, n, paylen, rxpad, apc)


def _selftest():
    """R-C3/R-C5: the reasm parser must read the REAL firmware line (a captured block-loss) and the older seen-less
    format; a pattern without seen= matches neither with seen= present, and prints nothing."""
    real = "burst: parked=6 drop=0 trunc=0 notours=0 msgs=0 reasm: active=1 want=5 got=4 seen=0x001b hdrs=1 stray=0 overrun=0 badhdr=0"
    old  = "reasm: active=0 want=5 got=5 hdrs=2 stray=0 overrun=0 badhdr=0"
    bad = 0
    m = REASM.search(real)
    ok = bool(m) and m.group(2) == "5" and m.group(3) == "4" and m.group(4) == "0x001b" and m.group(5) == "1"
    print("  real reasm line (seen= present) -> %s" % ("ok" if ok else "*** WRONG ***")); bad += not ok
    m = REASM.search(old)
    ok = bool(m) and m.group(4) is None and m.group(5) == "2"
    print("  older line (no seen=)          -> %s" % ("ok" if ok else "*** WRONG ***")); bad += not ok
    # fault injection: the seen-less pattern MUST fail on the real line, or this test proves nothing
    legacy = re.compile(r"reasm:\s*active=(\d+)\s+want=(\d+)\s+got=(\d+)\s+hdrs=(\d+)")
    caught = legacy.search(real) is None
    print("  legacy pattern on the real line -> %s" % ("caught (no match)" if caught else "*** NOT CAUGHT ***")); bad += not caught
    # transport v2 (#146): the rows line gives hdrs and held/k — a v1-only parser would read hdrs 0 on every v2 radio
    v2 = ("ctl: rx ok=3 reject=0 noseed=0 burst: parked=6 drop=0 trunc=0 notours=0 msgs=2\n  rows: ok=9 bad=1 dup=0 stray=2 "
          "tail=1 | msgs: done=2 rebuilt=1 fail=0 lost=0 | hdrs=3 retry=1 oldver=0 held=2/5")
    c2 = _ctl_counts(v2)
    ok = bool(c2) and c2["hdrs"] == 3 and c2["want"] == "5" and c2["got"] == "2" and c2["seen"] is None
    print("  v2 rows line                    -> %s" % ("ok" if ok else "*** WRONG ***")); bad += not ok
    # the classifier works on DELTAS: a stale reasm state (the last message's) with nothing new must read NOTHING
    base = _ctl_counts("ctl: rx ok=3 reject=0 noseed=0 " + real)
    cases = [("nothing new (stale 'block 2 lost' state)", base, "NOTHING"),
             ("delivered", dict(base, ok=base["ok"] + 1, msgs=base["msgs"] + 1, hdrs=base["hdrs"] + 1), "DELIVERED"),
             ("reassembled, CMAC rejected", dict(base, reject=1, msgs=base["msgs"] + 1, hdrs=base["hdrs"] + 1), "REJECTED"),
             ("header, blocks lost", dict(base, hdrs=base["hdrs"] + 1, parked=base["parked"] + 5), "INCOMPLETE"),
             ("bursts, no header", dict(base, parked=base["parked"] + 3), "NO-HEADER")]
    # injection: an unread snapshot (either side) is UNREAD, never a delta from zeros
    ok = _ctl_counts("") is None and _classify(None, base)[0] == "UNREAD" and _classify(base, None)[0] == "UNREAD"
    print("  classify: %-40s -> %s" % ("an unread ctl read (either side)", "ok" if ok else "*** NOT UNREAD ***")); bad += not ok
    for name, after, want in cases:
        got_tag = _classify(base, after)[0]
        ok = got_tag == want
        print("  classify: %-40s -> %s" % (name, "ok" if ok else "*** %s (want %s) ***" % (got_tag, want))); bad += not ok
    # the listen-epilogue parser, on the firmware's real line shape (mode_dmr.inc.c dmr2 rx report)
    ep = ("  sct-naks=0 last-ec=0x00 polls=412 rssi=1a2b fa56=UNSEEN slot-found=3 slotf-byte=0xc4 BS-sync verified=1 "
          "invert=0 AT=0 TC=1 lcss=0 rx-events=17 last=0x04 0c(carrier)=2 05(vsync)=0 04(dsync)=9 01(fec)=1 trans=1 t0c=40ms\n"
          "  ev-hist: 0x04=9 0x0c=2\n")
    d = _demod(ep)
    ok = "rssi=1a2b" in d and "slot-found=3" in d and "slotf=0xc4" in d and "dsync=9" in d and "fec=1" in d \
         and "ev-hist:0x04=9 0x0c=2" in d
    print("  listen epilogue parse          -> %s" % ("ok" if ok else "*** WRONG: %s ***" % d)); bad += not ok
    # fault injection: a renamed census token (the firmware dropping the 04(dsync) label) MUST NOT parse
    caught = _demod(ep.replace("04(dsync)", "04(data)")) == "(no listen epilogue)"
    print("  renamed dsync token            -> %s" % ("caught" if caught else "*** NOT CAUGHT ***")); bad += not caught
    # R-M1 injection: the voice verdict reads the LISTEN's rx-delivered, so a listen that delivered 0 must read 0
    # even when a since-boot `dmr2 stat` would show thousands
    ok = _grp(DELIV, "\n  rx-delivered=0 rx-decoded=0 rx-reinjected=0 rx-dropped=0 listened=18000ms\n", 1) == 0 and \
         _grp(DELIV, "\n  rx-delivered=301 rx-decoded=299 rx-reinjected=0\n", 1) == 301
    print("  listen rx-delivered parse      -> %s" % ("ok" if ok else "*** WRONG ***")); bad += not ok
    # the ARQ line, BUILT FROM THE FIRMWARE SOURCE, not hand-written: a hand-written line can drift (no `lost=`) and pass
    # while the real line matches nothing. A source that cannot be read FAILS.
    try:
        fl, fv = _fw_arq_line()
    except (OSError, ValueError) as e:
        fl, fv = "", {}; print("  *** cannot build the firmware arq line: %s ***" % e)
    a = _arq("  tx: msgs=3 bursts=40\n" + fl)
    ok = (a is not None and bool(fv) and all(a[k] == fv[k] for k in ARQ_HEAD)
          and all(a[k] == fv[f] for k, f in ARQ_RESP))
    print("  arq line parse (firmware shape) -> %s" % ("ok" if ok else "*** WRONG: %r ***\n     line: %r" % (a, fl))); bad += not ok
    # the old positional pattern on the SAME line must fail: proves this fixture carries the field that broke it
    old = re.compile(r"arq:\s*sent=(\d+)\s+acked=(\d+)\s+resends=(\d+)\s+failed=(\d+)\s+pending=(\d+)\s+left=(\d+)"
                     r"(?:\s+[\w-]+=\d+)*\s+resp:\s*due=(\d+)\s+tx=(\d+)\s+rx=(\d+)\s+notours=(\d+)\s+other=(\d+)")
    caught = old.search(fl) is None
    print("  old positional pattern refused  -> %s" % ("caught" if caught else "*** NOT CAUGHT (fixture lacks lost=) ***")); bad += not caught
    caught = _arq(fl.replace("resends=", "resend=")) is None
    print("  renamed arq token               -> %s" % ("caught" if caught else "*** NOT CAUGHT ***")); bad += not caught
    caught = _arq(fl.replace(" rx=", " rxx=")) is None
    print("  renamed resp token              -> %s" % ("caught" if caught else "*** NOT CAUGHT ***")); bad += not caught
    # an async line landing mid-output does not shift a field: the arq line is read whole, by name
    a2 = _arq(">   [HPL mute (carrier lost 0x0d)]\n" + fl + "  arqtime: ack owed->key last=7 min=- max=9\n")
    ok = a2 is not None and a2 == a
    print("  arq line amid async lines       -> %s" % ("ok" if ok else "*** WRONG ***")); bad += not ok
    al = fl
    ok = DMRID.search("DMR call identity:\n  src ID  9098057\n  dest    9  (group/TG)\n").group(1) == "9098057"
    print("  dmrid parse (decimal)          -> %s" % ("ok" if ok else "*** WRONG ***")); bad += not ok
    st = "  slot-found=7 trans=2 rx-events=31 last-ev=0x0d\n  lc77-bursts=12 ok=10 rej=2 voice-lc=0\n"
    ct = "  burst: parked=9 drop=0 trunc=0 notours=3 msgs=2\n  reasm: active=0 want=2 got=2 seen=0x0003 hdrs=2 stray=0 overrun=0 badhdr=1\n" + al
    x = _txrx(st, ct)
    ok = (x["slot"], x["rxev"], x["lc77"], x["lc77ok"], x["lc77rej"], x["parked"], x["notours"], x["badhdr"], x["resprx"]) == (7, 31, 12, 10, 2, 9, 3, 1, fv.get("rx"))
    print("  sender receive-side parse      -> %s" % ("ok" if ok else "*** WRONG: %r ***" % x)); bad += not ok
    ok = _txrx("", "")["parked"] is None
    print("  absent lines read as unknown   -> %s" % ("ok" if ok else "*** WRONG ***")); bad += not ok
    ok = _grp(CTL_OK, "ctl: rx ok=4 reject=0") == 4
    print("  ctl rx ok parse                -> %s" % ("ok" if ok else "*** WRONG ***")); bad += not ok
    # the sender's data-key history (ctl_msg.inc.c's print) -> what it KEYED between two reads
    h0 = ("  last data key: level=1 (1..5=Very Low..Turbo, 0=voice setting, 128+e = pairing rung e/8 of Very Low) DAC APC=0x41(65)"
          "  history (code dec/APC dec/type hex, oldest first, of 19 since boot): 1/65/41 4/102/41 134/48/50\n  last train: key=9ms\n")
    h1 = h0.replace("of 19 since boot): 1/65/41 4/102/41 134/48/50", "of 22 since boot): 1/65/41 4/102/41 134/48/50 4/102/20 4/102/20 2/85/20")
    ks = _keyed_since(h0, h1)
    ok = ks == [(4, 102, 0x20), (4, 102, 0x20), (2, 85, 0x20)]
    print("  keyed-since parse              -> %s" % ("ok" if ok else "*** WRONG: %r ***" % ks)); bad += not ok
    ok = _keyed_since(h0, "") is None and _keyed_since(h1, h0) is None
    print("  unread/decreasing history      -> %s" % ("ok (None)" if ok else "*** WRONG ***")); bad += not ok
    caught = _keyed(h1.replace("APC dec/type hex", "type hex/APC dec"))[0] is None
    print("  reordered history header       -> %s" % ("caught" if caught else "*** NOT CAUGHT ***")); bad += not caught
    # the header text the parser keys on must be the FIRMWARE'S (R-S1): read it from ctl_msg.inc.c
    try:
        src = open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "../../firmware/monitor/src/network/ctl_msg.inc.c")).read()
        ok = "history (code dec/APC dec/type hex, oldest first, of " in src and "\\n  last data key: level=" in src
    except OSError:
        ok = False
    print("  history header = firmware's    -> %s" % ("ok" if ok else "*** FIRMWARE TEXT CHANGED / UNREAD ***")); bad += not ok
    # mode=turn's radio-clock timing: signed, `none`, absent; and the tokens are the firmware's (ctl_msg.inc.c)
    ok = (_caa("  arqtime: ack owed->key last=0 min=- max=0 over=0  | last over: unkey->armed=27 carrier-after-armed=-412\n")
          == (27, -412)) and _caa("| last over: unkey->armed=31 carrier-after-armed=none") == (31, None) and _caa("") == (None, None)
    print("  carrier-after-armed parse      -> %s" % ("ok" if ok else "*** WRONG ***")); bad += not ok
    try:
        src = open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "../../firmware/monitor/src/network/ctl_msg.inc.c")).read()
        ok = '"  | last over: unkey->armed="' in src and '" carrier-after-armed="' in src
    except OSError:
        ok = False
    print("  turn tokens = firmware's       -> %s" % ("ok" if ok else "*** FIRMWARE TEXT CHANGED / UNREAD ***")); bad += not ok
    # the dsd-fme parser on REAL lines (an advert's tries 1 and 3): one clean, one corrupt
    dsd = ("\x1b[33m Preamble CSBK - Individual Data - Source: 16194091 - Target: 16530509 \x1b[0m\n"
           " Slot 1 Data Header - Indiv - Confirmed Delivery - Response Requested - Source: 16194091 Target: 16530509 \n"
           "  SAP 04 [IP Based] - FMF 1 - BLOCKS 04 - PAD 04 - S 0 - NS 4 - FSN: [8] - Confirmed data single fragment 1; \n"
           "00:31:02 Sync: +DMR MS/DM MODE/MONO | Color Code=01 | R12C \n"
           "00:31:02 Sync: +DMR MS/DM MODE/MONO | Color Code=01 | R12C \n"
           "00:31:02 Sync: +DMR MS/DM MODE/MONO | Color Code=01 | R12C \n"
           "00:31:02 Sync: +DMR MS/DM MODE/MONO | Color Code=01 | R12C \n"
           " Preamble CSBK - Individual Data - Source: 16194091 - Target: 16530509 \n"
           " Slot 1 Data Header - Indiv - Confirmed Delivery - Response Requested - Source: 16194091 Target: 16530509 \n"
           "00:31:03 Sync: +DMR MS/DM MODE/MONO | Color Code=01 | R12C  (CRC ERR) \n"
           "00:31:03 Sync: +DMR MS/DM MODE/MONO | Color Code=01 | R12C  (CRC ERR) \n"
           "00:31:03 Sync: +DMR MS/DM MODE/MONO | Color Code=01 | R12C \n"
           " Slot 1 - Multi Block PDU Message CRC32 ERR\n"
           " Slot 1 Data Header - Group - Confirmed Delivery - Response Requested - Source: 16530509 Target: 9 \n"
           "00:31:03 Sync: +DMR MS/DM MODE/MONO | Color Code=01 | R12C \n")
    ms = _dsd_msgs(dsd, 16194091)
    ok = [(_dsd_verdict(x), x["blocks"], x["crc_err"]) for x in ms] == [("CLEAN", 4, 0), ("CORRUPT", 3, 2)]
    ok = ok and len(_dsd_msgs(dsd)) == 3 and _dsd_verdict(_dsd_msgs(dsd)[2]) == "CLEAN"
    print("  dsd per-message parse          -> %s" % ("ok" if ok else "*** WRONG: %r ***" % ms)); bad += not ok
    ok = _dsd_verdict({"blocks": 3, "crc_err": 0, "crc32_err": True}) == "CORRUPT" and \
         _dsd_verdict({"blocks": 0, "crc_err": 0, "crc32_err": False}) == "NO-BLOCKS"
    print("  dsd verdicts (CRC32, no blocks)-> %s" % ("ok" if ok else "*** WRONG ***")); bad += not ok
    # the AT1846S page dump, in rf.inc.c's print shape (8 per row, bank header), both banks in one text
    pg = ("AT1846S bank 0 (0x00-0x7F) (0x7F 0000):\n" + "".join("  %02x: " % r + " ".join("%04x" % (r + i) for i in range(8)) + "\n"
          for r in range(0, 0x80, 8)) + "AT1846S bank 1 (0x00-0x3F), page restored to 0 (0x7F now 0000):\n" +
          "".join("  %02x: " % r + " ".join("%04x" % (0x1000 + r + i) for i in range(8)) + "\n" for r in range(0, 0x40, 8)))
    d = _page(pg)
    ok = len(d) == 0x80 + 0x40 and d["b0:0x13"] == 0x13 and d["b0:0x7f"] == 0x7f and d["b1:0x12"] == 0x1012 and _page("") == {}
    print("  rf page0/page1 parse           -> %s" % ("ok" if ok else "*** WRONG (%d keys) ***" % len(d))); bad += not ok
    # the REAL console shape: rows with NO leading spaces, CRLF (a regex requiring the spaces parses 0)
    real = ("rf page0\r\nAT1846S bank 0 (0x00-0x7F) (0x7F 1846):\r\n00: 1846 003f 0c98 2b51 0fd0 8763 4208 048a\r\n"
            "08: 02a0 032c 4381 0200 826e 8289 2223 8824\r\n18: 5796 aaaa 0010 1c3c 2000 4009 000d 9af3\r\n")
    d = _page(real)
    ok = len(d) == 24 and d["b0:0x00"] == 0x1846 and d["b0:0x1b"] == 0x1c3c and d["b0:0x0f"] == 0x8824
    print("  rf page0 parse, REAL shape     -> %s" % ("ok" if ok else "*** WRONG (%d keys) ***" % len(d))); bad += not ok
    # ...and the report FAILS CLOSED on a snapshot that did not parse (it printed "none" on empty snapshots)
    class _C:
        def __init__(self): self.lines = []
        def log(self, m): self.lines.append(m)
    c = _C(); _regs_report(c, [{}], [("DELIVERED", {}, "low")])
    ok = any("VOID" in m for m in c.lines) and not any("none" in m for m in c.lines)
    print("  readback on empty snapshots    -> %s" % ("VOID (fails closed)" if ok else "*** PASSED AS 'none' ***")); bad += not ok
    # the SCT-only readback: a snapshot of the three fields is complete; one missing field voids it; a finding needs
    # every lost value OUTSIDE the delivered range; DEMOD_GAIN is tallied per arm, 0x0800 apart from calibrated
    sn = lambda g, nb: {"sct:0x18": 0x010000, "sct:0x1c": g, "sct6c:nb": nb}
    c = _C(); _regs_report(c, [sn(0x0800, 0x80)], [("DELIVERED", {"sct:0x18": 0x010000, "sct6c:nb": 0x90}, "low")], "sct")
    ok = any("VOID" in m for m in c.lines)
    print("  sct readback, a field missing  -> %s" % ("VOID (fails closed)" if ok else "*** PASSED ***")); bad += not ok
    c = _C(); _regs_report(c, [sn(0x0800, 0x80), sn(0x1222, 0x82)],
                           [("DELIVERED", sn(0x0800, 0x70), "low"), ("DELIVERED", sn(0x11af, 0x90), "data-low"),
                            ("NO-HEADER", sn(0x0800, 0x88), "low"), ("DELIVERED", sn(0x0800, 0x60), "low")], "sct")
    t = "\n".join(c.lines)
    ok = ("VOID" not in t and "sct6c:nb" in t and "SEPARATES" not in t and re.search(r"low +0 dB:  3 round\(s\), 1 lost", t)
          and re.search(r"data-low +0 dB:  0 round\(s\), 0 lost   calibrated:  1, 0 lost \(median \+6\.9 dB\)", t))
    print("  sct readback, range + DEMOD_GAIN -> %s" % ("ok" if ok else "*** WRONG ***\n" + t)); bad += not ok
    try:
        src = open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "../../firmware/monitor/src/radio/rf.inc.c")).read()
        ok = '"AT1846S bank 1 (0x00-0x3F), page restored to 0 (0x7F now "' in src and '"AT1846S bank 0 (0x00-0x7F) (0x7F "' in src
    except OSError:
        ok = False
    print("  page headers = firmware's      -> %s" % ("ok" if ok else "*** FIRMWARE TEXT CHANGED / UNREAD ***")); bad += not ok
    # `sct query` on the REAL replies (at idle), incl. the two no-answer shapes
    q = _sctq("  fld 18 -> 3B [01 00 00]\r\n  fld 1c -> 2B [08 00]\r\n  fld 42 -> ACK/NAK, no echo\r\n"
              "  fld 6c -> 6B [7a 41 1e 27 94 a0]\r\n  fld 1a -> no reply\r\n"
              "  fld 19 -> REFUSED: write-only (CT3258 Table 1-5)\r\n")   # the firmware's refusal shape
    ok = (q.get("sct:0x18") == 0x010000 and q.get("sct:0x1c") == 0x0800 and q.get("sct:0x42") == -1 and q.get("sct:0x1a") == -1
          and q.get("sct:0x19") == -1
          and q.get("sct6c:nb") == 0x7a and q.get("sct6c:inb1") == 0xa0 and "sct:0x6c" not in q)
    print("  sct query parse (real replies) -> %s" % ("ok" if ok else "*** WRONG: %r ***" % q)); bad += not ok
    # the HackRF's overs -> rounds: the REAL `OVER` line shape (gr_demod.py), the expected sequence per arm, and a chunk
    # with an extra key is WITHHELD, never shifted onto the wrong rounds
    ov = _overs_read('carrier offset +250012 Hz\nOVER {"t0": 2.1, "t1": 3.25, "bursts": 19, "off_hz": 31.0, "rms_hz": 1400.0, '
                     '"first_hz": 5.0, "burst_sd_hz": 120.0, "k": 0}\r\n'
                     'OVER {"t0": 3.75, "t1": 4.45, "bursts": 12, "off_hz": 12.0, "rms_hz": 1390.0, "first_hz": 90.0, '
                     '"burst_sd_hz": 130.0, "k": 1}\nOVER {"t0": 12.0, "t1": 12.7, "bursts": 12, "off_hz": 10.0, "rms_hz": 1395.0, '
                     '"first_hz": -40.0, "burst_sd_hz": 110.0, "k": 2}\n')
    m_, why = _overs_to_rounds(ov, [(0.5, "low"), (0.5, "none")])
    ok = (len(ov) == 3 and m_ is not None and m_[0][0]["k"] == 1 and abs(m_[0][1] - 0.5) < 1e-9 and m_[1][0]["k"] == 2
          and abs(m_[1][1] - 7.55) < 1e-9)
    m2, why2 = _overs_to_rounds(ov, [(0.5, "none"), (0.5, "none")])
    ok = ok and m2 is None and "VMM" in why2
    c = _C(); _overs_report(c, [(0, 0.5, "low", "DELIVERED", ov[1], 0.5), (0, 0.5, "none", "NO-HEADER", ov[2], 7.55)])
    ok = ok and any("LOST" in x and "none" in x for x in c.lines) and any("delivered" in x and "low" in x for x in c.lines)
    print("  HackRF overs -> rounds         -> %s" % ("ok" if ok else "*** WRONG: %r %r %r ***" % (m_, why2, c.lines))); bad += not ok
    # the per-block comparison: a value that moved out of phase 1's range by phase 3 is named; one inside it is not
    sb = lambda g, nb, r7: {"sct:0x18": 0x010000, "sct:0x1c": g, "sct6c:nb": nb, "hw:0x7a_restaged": r7}
    c = _C(); _regs_report(c, [sb(0x0800, 0x80, 3), sb(0x0800, 0x82, 3)],
                           [("DELIVERED", sb(0x0800, 0x70, 3), "low", "phase 1"), ("DELIVERED", sb(0x0800, 0x90, 3), "none", "phase 1"),
                            ("NO-HEADER", sb(0x0800, 0x88, 4), "high", "phase 2"),
                            ("DELIVERED", sb(0x0800, 0x80, 5), "low", "phase 3"), ("REJECTED", sb(0x0800, 0x75, 5), "none", "phase 3")],
                           "sct")
    t = "\n".join(c.lines)
    ok = (re.search(r"hw:0x7a_restaged +phase 1 \{0003\} +-> +phase 3 \{0005\} +\(between: \{0004\}\)", t) is not None
          and not re.search(r"sct6c:nb +phase 1", t))
    print("  readback per block (phases)    -> %s" % ("ok" if ok else "*** WRONG ***\n" + t)); bad += not ok
    ok = OFF7A_RE.search("hw ack-check: ON\r\n  0x7a restaged=7\r\n").group(1) == "7"
    print("  hw acks 0x7a restaged parse    -> %s" % ("ok" if ok else "*** WRONG ***")); bad += not ok
    # mode=stuck's verdict: a readout out of the clean range after the High key, back after the RECEIVER's retune
    sk = lambda r1b, r1c: {"b0:0x1b": r1b, "b0:0x1c": r1c, "b0:0x20": 0x800, "b0:0x23": 0x0602, "b1:0x1c": 4, "b1:0x1d": 0x15,
                           "sct:0x1c": 0x800}
    t = "\n".join(_stuck_table([("c1 clean", [sk(0x1c3d, 0x2000), sk(0x1d3c, 0x2000)]),
                                ("c1 after High+Low", [sk(0x203f, 0xa000), sk(0x2040, 0xa000)]),
                                ("c1 sender retuned", [sk(0x203f, 0xa000), sk(0x2040, 0xa000)]),
                                ("c1 receiver retuned", [sk(0x1c3c, 0x2000), sk(0x1d3d, 0x2000)])]))
    ok = (re.search(r"b0:0x1b +MOVED .*c1 sender retuned: STUCK-like +c1 receiver retuned: CLEAN-like", t) is not None
          and re.search(r"b0:0x1c +MOVED .*c1 sender retuned: STUCK-like +c1 receiver retuned: CLEAN-like", t) is not None
          and re.search(r"b0:0x20 +did not move", t) is not None)
    print("  stuck: which retune brings it back -> %s" % ("ok" if ok else "*** WRONG ***\n" + t)); bad += not ok
    # the rx_on edge is stock's x006 -> x026 and never touches a transmitter: 7026 -> (7006, 7026); RX off / TX on refused
    ok = (_rx_edge_vals(0x7026) == (0x7006, 0x7026) and _rx_edge_vals(0x4026) == (0x4006, 0x4026) and _rx_edge_vals(0x7006) is None
          and _rx_edge_vals(0x7066) is None and _rx_edge_vals(None) is None and REG30_RE.search("reg 30 = 7026\r\n").group(1) == "7026")
    print("  stuck: rx_on edge values       -> %s" % ("ok" if ok else "*** WRONG ***")); bad += not ok
    # the plan: per-gap blocks (ABBA), or PHASES in sequence at the first gap
    b1, p1 = _plan([0.5, 2.0], 2, ("low", "high"))
    b2, p2 = _plan([0.5], 2, ("x",), [("none", "low"), ("none", "low", "high"), ("none", "low")])
    ok = ([x[2] for x in p1] == ["low", "high", "high", "low"] * 2 and [x[1] for x in p1] == [0.5] * 4 + [2.0] * 4
          and [x[0] for x in p2] == ["phase 1"] * 4 + ["phase 2"] * 6 + ["phase 3"] * 4
          and [x[2] for x in p2][4:10] == ["none", "low", "high", "high", "low", "none"] and len(b2) == 3 and b2[1][2][2] == "high")
    print("  recover plan: gaps + phases    -> %s" % ("ok" if ok else "*** WRONG: %r ***" % p2)); bad += not ok
    # a clamp says so (n=24 running 12 per arm, silently, is the failure)
    c = _C(); a = _arg_n(c, {"n": "24"}, "n", "8", 12); b = _arg_n(c, {}, "n", "8", 12)
    ok = a == 12 and b == 8 and len(c.lines) == 1 and "CLAMPED to 12" in c.lines[0]
    print("  argument clamp is LOUD         -> %s" % ("ok" if ok else "*** SILENT / WRONG: %r ***" % c.lines)); bad += not ok
    # _recover must restore `ctl pwr auto` on EVERY exit after it fixed the message power: a refusal between the `ctl pwr
    # <msgpwr>` set and the try/finally that restores it (the hackrf= DMR id unread, or a `ctl pwr` reply without FIXED)
    # would leave the TX radio's control power stuck at Low. A fake bench records every command; both refusals must end
    # with `ctl pwr auto` sent AFTER `ctl pwr low`.
    import types
    for case, fixed, dmrid in (("hackrf= DMR id unread", True, ""), ("ctl pwr not confirmed", False, "dmrid 12345")):
        sent = []
        class _FB:
            TX_ID, RX_ID = "tx", "rx"
            @staticmethod
            def mon(sid, cmd, **kw):
                sent.append(cmd)
                if cmd.startswith("ctl pwr low"): return "ctl pwr FIXED low" if fixed else ""
                if cmd == "ctl pwr auto": return "ctl pwr AUTO"
                if cmd == "dmrid": return dmrid
                return ""
        fc = types.ModuleType("_common"); fc.cal_apc = lambda sid, lvl: 0x2a
        fb = types.ModuleType("benchlib"); fb.apc_fmt = lambda v: "0x%x" % v
        g = globals(); keep = (g.get("B"), sys.modules.get("_common"), sys.modules.get("benchlib"))
        g["B"] = _FB; sys.modules["_common"] = fc; sys.modules["benchlib"] = fb
        try:
            rc = _recover(_C(), [0.5], 1, "14", hackrf=True)
        except Exception as e:
            rc = "raised %r" % e
        finally:
            g["B"] = keep[0]
            for name, mod in (("_common", keep[1]), ("benchlib", keep[2])):
                if mod is None: sys.modules.pop(name, None)
                else: sys.modules[name] = mod
        ok = (rc == 1 and "ctl pwr low" in sent and "ctl pwr auto" in sent
              and sent.index("ctl pwr auto") > sent.index("ctl pwr low"))
        print("  refusal restores ctl pwr (%s) -> %s" % (case, "ok" if ok else "*** LEFT FIXED: rc=%r sent=%r ***" % (rc, sent)))
        bad += not ok
    print("SELFTEST %s" % ("PASSED" if not bad else "FAILED"))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(_selftest() if "--selftest" in sys.argv else 0)

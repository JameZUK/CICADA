"""pairota — OTA SPAKE2 pairing over the air: two radios derive the SAME root seed from a code.

Two things must be true for this to complete:
  1. CO-CHANNEL. Pairing happens on a FIXED channel (there is no shared seed/schedule yet), so if a hop plan is armed
     the two radios hop on different frequencies and nothing is heard (TX airs 2 offers, RX rx=0). The firmware parks
     the radio on the pairing channel for its window.
  2. RE-AIR THE OFFER. `pair auto` airs the OFFER once, at code-generation time, before the joiner can
     `pair join <code>`. The firmware `pair offer` command re-airs the SAME armed offer so a
     now-listening joiner catches it.

Flow:
  hopclear + rf freq base + enc off on both; baseline seedcrc.
  TX `pair auto` -> code (offer #1, wasted).  RX `pair join <code>` (opens the window).
  RX enters `dmr2 rx data` (the active loop that drives ctlm_deliver -> pair_rx_frame) and STAYS there.
  TX `pair offer` (re-air) -> RX catches it, airs the REPLY, loads the root (RX seed changes).
  TX then `dmr2 rx data` briefly to catch the REPLY and load the root too (TX seed changes).
  cfg save both; read seedcrc.

PASS = both seeds CHANGED from baseline AND MATCH (a real OTA-derived shared root). A PARTIAL result
(RX changed, TX did not) is reported explicitly, with the initiator's own wizard state saying why.

Keys the PA (pairing frames are PUBLIC SPAKE2 elements, cleartext control bursts) into the DUMMY LOAD.
Warning: SEED CHANGE: a successful pair OVERWRITES the provisioned seed with the OTA-derived one (still shared);
   re-run `provision` afterwards if the bench needs the known bench seed back.
Warning: PLAN: a successful pairing saves the initiator's channel plan on BOTH radios. So the initiator keeps its
   STORED plan and only the joiner gets a test one (mismatch_plans), so the plan the pairing saves on both is the
   radios' own; a case=ok run is REFUSED before any change when the two radios store different plans or the
   initiator none (net_refusal); and the verdict fails, loudly, unless both radios end, and survive the reboot, on the
   initiator's stored ranges. (Giving both radios a test plan would leave a 6-channel 440.000-440.125 test plan stored
   as every channel's base copy, every channel hopping it.)

Pairing settles the WHOLE net, not just the seed. The seed alone is never enough: the hop channel is
f(seed, time, RANGE), so two CORRECTLY PAIRED radios with different ranges land on different frequencies and NEITHER
CAN TELL (TX RANGE N=6 -> 440025, RX N=8 -> 440075, 50 kHz apart, silent; with Plan Advert off the mismatch warning
cannot even fire). So this recipe:
  * DELIBERATELY CREATES THE MISMATCH first (plans=mismatch, the default): the joiner gets an 8-channel
    test range (7 if the initiator's stored plan has 8) and the initiator keeps its STORED plan. A convergence
    test that starts from two identical plans proves nothing.
  * does NOT `hop clear` by default (hopclear=0): pairing PARKS the radio for its window, and a manual clear would mask
    whether the park works. `hopclear=1` is the CONTROL: if the run fails with hopclear=0 and passes with hopclear=1,
    the park is the problem.
  * checks the RENDEZVOUS: both radios must print the same channel and it must equal the one this run SET
    (`chan=`, default 440000).
  * checks CONVERGENCE: after pairing, `plan` on both must show the SAME version and hopset, and the
    initiator must report pair-handover>=1.
  * checks PERSISTENCE: `reset` both, then re-read `plan`: the pairing must survive a reboot, and the initiator saving
    while the joiner did not would silently hand mastership to the radio that was told to follow.

THE RADIOS FINISH BY THEMSELVES. Each proves it derived the same key (SPAKE2 key confirmation), the initiator hands
over the plan, and each SAVES only when that is done; there is no SAS answer. So this recipe does not answer; it WAITS
for both radios' wizard (`pair` -> `wizard: step=`) to reach DONE or FAIL, and the cases say which outcome is wanted:
  case=ok         both DONE; seeds changed and equal; the net checks below; survives a reboot.
  case=wrongcode  the joiner types a DIFFERENT code that collides on the 8-bit on-air session tag (computed here), so
                  the exchange runs and the initiator's KEY CONFIRMATION must refuse it: initiator FAIL MISMATCH,
                  joiner FAIL (it never gets a proof), both seeds/plans/roles unchanged, across a reboot. This is the
                  hardware proof of the check that replaced the SAS comparison.
  case=cancel     `pair cancel` on the INITIATOR the moment its wizard reaches the plan step (its console is free; the
                  joiner's is inside its listen): initiator FAIL CANCEL, joiner FAIL (it is never handed the plan —
                  the cancel also stops the handover, or the joiner would adopt it and save: a split pair), both
                  unchanged, across a reboot.

Args: case=ok|wrongcode|cancel  init=tx|rx (which radio starts)  path=console|panel (panel = `keys press` the wizard)
      finish=450 (s to wait for both wizards: the 300 s window + the finish)  txapc=<vlow|low|...>|link|<hex> (a PA-drive CAP, not the channel's power)
      pwr=<vlow|low|mid|high|turbo> (both radios' Tx Power for the run = the pairing ladder's ceiling; restored at
      teardown)  base=440000 (kHz)  beacon=150 (initiator budget, s; 0 = the MENU path, no beacon, idle menuwait=150 s)
      rxsecs=beacon+45  txsecs=12  hackrf=1 (either path: record the rendezvous channel, airings with UTC/length/dBFS
      + dsd-fme headers; hsecs=90 lna= vga=)  ts=keep|pause (keep = background time sync runs through the pairing,
      the default; pause = held for the run, RAM only)
      plans=mismatch|keep  hopclear=0|1  persist=1|0
      chan=440000 (the pairing CHANNEL, decimal kHz: the panel path sets it on the wizard's channel page, the console path
           with `pair chan`; the radios' announced rendezvous must equal it)
      from=dmr|fm (fm = both radios start in FM: the take-over switches them to DMR and gives FM back; path=panel only)
      fmwho=both|init|join (with from=fm: which radio starts in FM; isolates the initiator's TX from the joiner's RX)
      ccts=C,S (set Colour Code C / Time Slot S first: the take-over borrows Cc 1 / Slot 1 and must give these back)
      fhon=1 (hopping ENABLED for the run; the harness restores the radios' setting at teardown)
      (rxtape= is retired with its firmware trigger, and refused)
      tape=1 (#165: the JOINER's SCT wire, `sct tape rxbad` — frozen just after its first over with bursts but no
             header, or a damaged pairing frame — saved as joiner_tape.txt whatever the outcome; decode: tape_decode.py)
      skip=fh,enc,freq leave that prep step as the radio has it (fh = stored plan armed; enc = as found; freq = no
           `rf freq`): elimination, one prep step at a time, against a front-panel pairing done by hand
"""
import os, re, subprocess, sys, threading, time, hashlib

# The plan line carries the CHANNEL between the version and the role (`plan v8.1  ch 17 base slave T8 ...`); an older
# build prints `v(\d+)\.(\d+)\s+(MASTER|slave)` directly. Both shapes read. ONE line (no re.S), so check_recipe_parsers
# extracts it and pins it to plan_show.
PLAN_RE = re.compile(r"plan v(\d+)\.(\d+)(?:\s+ch\s+\d+\s+(?:own|base))?\s+(MASTER|slave).*?hopset N=(\d+)")
# one range line of `plan` (bandplan_store.inc.c plan_show): on/off, base kHz, top kHz, step Hz, count
RANGE_RE = re.compile(r"\[\d+\]\s+(ON|off)\s+(\d+)\.\.(\d+) kHz\s+@(\d+) Hz\s+x(\d+)")
HANDOVER_RE = re.compile(r"pair-handover=(\d+)")
RV_RE = re.compile(r"rendezvous\s+(\d+)\s*kHz")
PARKED_RE = re.compile(r"parked=(\d+)")
# one over of the receive log `pair` prints beneath the pairing (ctl_msg.inc.c rxo_put_over: lc slot hdr blk bulk ..., in
# that order): its header, data-block and key-blob-unit counts. Anchored on "OVER <secs>s lc=", so a count is only ever
# an over's: `ctl bulk`'s own " hdr=" (ctl_bulk.inc.c) is the decoy a per-key reader sums (the selftest's mutant). A
# looser pattern still reads today's output right — no other line prints hdr=, blk=, bulk= in order — so the anchor is
# insurance against a future line, not load-bearing now (check_recipe_parsers rows pin the over's field order).
RXLOG_OVER = re.compile(r"-[\d.]+ (?:\(open\) )?OVER [\d.]+s lc=\d+ slot=\d+ hdr=(\d+) blk=(\d+) bulk=(\d+)")


# The pairing channel is the radios' configured one (`chan=`, default 440000), shown on both radios; the check below
# compares the announced channel with the one this run SET (independent of the radios' own answer).
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
if __name__ == "__main__":                       # the offline --selftest from the REPO layout (paircap.py's convention)
    _here = os.path.dirname(os.path.abspath(__file__))
    sys.path[1:1] = [os.path.dirname(_here), os.path.join(os.path.dirname(os.path.dirname(_here)), "tools")]
import benchctl as B


# hackrf=1: THE PAIRING ON AIR. A joiner that never takes the initiator's pairing REPLY while it decodes its later
# messages leaves the radio counters unable to say whether the reply was AIRED, at what level, or how soon after the
# offer (a turnaround race reads exactly like a missed frame). The HackRF records the rendezvous channel for the
# exchange; iqpower's 20 ms trace is cut into AIRINGS (start UTC, length, dBFS: the two radios sit at different
# distances from it, so the level says who keyed), and dsd-fme decodes the data headers.
# Reuses oraclecap's capture/decode (R-S5). The IQ (~1 GB) is deleted after; the trace and the dsd text are kept.
def hrf_recorded(nbytes, secs, rate):
    """Pure (--selftest): did a capture of `secs` at `rate` complex 8-bit samples/s record at all? At least half the bytes it
    should hold (2 per sample). A HackRF that is not attached leaves an empty file, which dsd-fme then reports as
    "0 data lines" — an absent instrument read as an empty channel (2026-12-07: the join recording ran with no HackRF on
    the lab)."""
    return nbytes >= secs * rate  # 2 bytes/sample, half of them


def _hrf_begin(ctx, args, I, J):
    import benchlib as BL, oraclecap as OC
    rtc = B.mon(I, "rtc", read_secs=8) or ""
    m = re.search(r"(\d{9,})", rtc)
    if not m:
        ctx.log("  ⚠ hackrf=1: no RTC from %s — cannot compute the rendezvous channel; no capture" % I); return None
    khz = int(args.get("chan", "440000"))   # the pairing channel this run set
    secs = min(int(args.get("hsecs", "90")), 150)
    lna, vga = BL.gain_for(B.RX_ID)
    lna, vga = args.get("lna", lna), args.get("vga", vga)
    iq = ctx.artifact("pair_hackrf.iq")
    p = OC._hackrf_start(ctx, iq, secs, lna, vga, khz=khz)
    t0 = time.time()
    time.sleep(2.0)                      # the capture is running before the first offer
    if p.poll() is not None:             # it ended already: no device, or the device is busy
        out = (p.stdout.read() if p.stdout else b"") or b""
        ctx.log("  ⛔ HackRF capture ended at once (rc %s) — NO RECORDING: %s" % (p.returncode, " ".join(out.decode("utf-8", "replace").split())[:160]))
        return None
    return {"p": p, "iq": iq, "t0": t0, "secs": secs, "khz": khz}


def _hrf_drop(ctx, h):
    """A run that stops BEFORE the exchange stops its capture too, and deletes the IQ (~1 GB at 150 s): an early return
    must not leave a 1.2 GB pair_hackrf.iq of nothing in its run directory."""
    if not h:
        return
    ctx.procs.kill(h["p"])
    try:
        os.remove(h["iq"])
    except OSError:
        pass


def _hrf_end(ctx, h):
    if not h:
        return
    import oraclecap as OC
    try:
        h["p"].wait(timeout=h["secs"] + 30)
    except Exception:
        ctx.procs.kill(h["p"])   # kills the process group and the in-container capture
    skip = 1.0
    import oraclecap as OC
    nb = os.path.getsize(h["iq"]) if os.path.exists(h["iq"]) else 0
    if not hrf_recorded(nb, h["secs"], OC.RATE):
        out = (h["p"].stdout.read() if h["p"].stdout else b"") or b""
        ctx.log("  ⛔ HackRF recorded %d bytes of ~%d — VOID, no on-air evidence (no device?): %s"
                % (nb, 2 * h["secs"] * OC.RATE, " ".join(out.decode("utf-8", "replace").split())[:160]))
        try:
            os.remove(h["iq"])
        except OSError:
            pass
        return
    q = subprocess.run(["toolbox", "run", "python3", os.path.join(B.HOME, "iqpower.py"),
                        h["iq"], "--rate", "4e6", "--block", "0.02", "--skip", str(skip), "--trace"],
                       capture_output=True, text=True, timeout=900)
    trace = None
    for ln in (q.stdout or "").splitlines():
        if ln.startswith("IQPOWER"):
            ctx.log("  HackRF %s @%d kHz: %s" % (os.path.basename(h["iq"]), h["khz"], ln[8:300]))
        elif ln.startswith("TRACE"):
            trace = [float(v) for v in ln[6:].split()]
            open(ctx.artifact("pair_hackrf_trace.txt"), "w").write(ln[6:] + "\n")
    if trace:
        blk = 0.02
        floor = sorted(trace)[:max(1, len(trace) // 5)][-1]
        on = [v > floor + 10.0 for v in trace]
        segs, i = [], 0
        while i < len(on):                       # an airing = on-blocks with gaps <= 0.2 s (TDMA: 30 ms on / 30 off)
            if not on[i]:
                i += 1; continue
            j = i; last = i
            while j < len(on) and (on[j] or j - last <= 10):
                if on[j]: last = j
                j += 1
            segs.append((i, last))
            i = last + 1
        ctx.log("  HackRF AIRINGS (UTC start ±0.5 s, length, median dBFS — the level says which radio keyed):")
        for a, b in segs:
            vals = sorted(trace[a:b + 1])
            t = h["t0"] + skip + a * blk
            ctx.log("    %s.%03d  %5.2f s  %6.1f dBFS" % (time.strftime("%H:%M:%S", time.gmtime(t)),
                                                       int((t % 1) * 1000), (b - a + 1) * blk, vals[len(vals) // 2]))
        if not segs:
            ctx.log("    (none above floor+10 dB)")
    txt = OC._hackrf_decode(ctx, h["iq"])
    hdr = [ln.strip() for ln in txt.splitlines() if re.search(r"(?i)data|header|src|tgt|rate", ln)]
    ctx.log("  HackRF dsd-fme: %d data/header lines (hackrf_dsd.txt); first: %s" % (len(hdr), " | ".join(hdr[:6])[:300]))
    try:
        os.remove(h["iq"])
    except OSError:
        pass

RX_REQUIRED = True
# persists the radios' settings (`cfg save`), the time sync among them. ts=pause pauses it for the run (RAM only, so the
# `cfg save` cannot persist the pause): the A/B arm, because a joiner's unanswered time asks can ramp to High and the
# master's replies to Turbo IN THE MIDDLE of the pairing.
KEEP_TIMESYNC = lambda args: args.get("ts", "keep") != "pause"

WIZ_RE  = re.compile(r"wizard: step=(\w+)(?: why=(\w+))?.*?matched=(\d).*?plan=(\d)/(\d).*?badtag=(\d+)")
CODE    = re.compile(r"PAIRING CODE:\s*(\d{6})")
PWIRE   = re.compile(r"pair wire:\s*rx=(\d+)\s+refused=(\d+)\s+badframe=(\d+)\s+tx=(\d+)\s+txfail=(\d+)")


def _seed(sid):
    """The seed's check value from `cfg show` (`seedkcv=`, older builds `seedcrc=`). An EMPTY read is UNREAD, not a
    value: re-ask (3 tries). A None read during a USB blip, judged against the radio's real (matching) seed, would be a
    false FAIL of a pairing that succeeded."""
    import _common as C                           # the ONE seed check-value reader
    for _ in range(3):
        v = C.seed_id(B.mon(sid, "cfg show", read_secs=8))
        if v:
            return v
    return None


PQT = re.compile(r"pair pq last:\s*frame->whole=(\d+ms|-)(?:\s+pake=(\d+ms|-))?\s+kem=(\d+ms|-)\s+finish=(\d+ms|-)\s+done->air=(\d+ms|-)")


def pq_timeline(text):
    """Pure (--selftest): `pair`'s "pair pq last:" line (#138) -> {frame_whole, kem, finish, done_air: ms or None (a step
    the pairing never reached)}, or None from a build without the line. frame->whole ~ one airing = the blob came whole in
    its frame's own over; done->air = how long this radio's answer waited for the channel after its crypto finished."""
    m = PQT.search(text or "")
    if not m:
        return None
    return {k: (int(v[:-2]) if v not in ("-", None) else None)       # pake: absent before SPAKE2 moved onto the frame
            for k, v in zip(("frame_whole", "pake", "kem", "finish", "done_air"), m.groups())}


def rxlog_line(text):
    """Pure (--selftest): the receive log `pair` prints beneath the pairing -> one line for the run log, or None when the
    reply holds no log. The firmware restarts that log when a pairing starts and holds it 20 s after the pairing ends
    (pair_wire.inc.c rxo_reset / rxo_hold, #145): every over this radio received, with its header / block / key-blob
    unit counts, and every message with what became of it (type 50 = a pairing frame, its `PA` magic). The ring keeps
    the last 48 (RXO_N): "recorded" is the firmware's count, "listed" what is still in it. It is what tells a miss apart
    (#165): no over at all while the peer aired = it never reached this radio; overs with blocks but no 50:pair = it
    arrived and was not placed. joinota.parse_rxlog is the one parser of the header and the messages (R-S5)."""
    import joinota as JO                   # joinota imports this module at call time too: no import cycle at load
    r = JO.parse_rxlog(text)
    if r is None:
        return None
    hdr = blk = bulk = 0
    for m in RXLOG_OVER.finditer(text):
        hdr += int(m.group(1)); blk += int(m.group(2)); bulk += int(m.group(3))
    return ("%d recorded (%s) — listed: overs %d (hdr %d, blk %d, bulk %d), lost %d, own TX %d, messages %s"
            % (r["n"], r["state"], r["over"], hdr, blk, bulk, r["lost"], r["tx"],
               " ".join("%02x:%s" % m for m in r["msgs"]) or "none"))


def _pwire(sid):
    """`pair` counters + the POLICY's own verdict: phase / last action / fail / sasok / measured airtime. Those five are
    what tell "caught it but spake2 rejected the element" apart from "never arrived", indistinguishable from rx/refused
    alone (rx=1 with no root and no way to say why)."""
    return pwire_parse(B.mon(sid, "pair", read_secs=6) or "")


def pwire_parse(t):
    """The parse of one `pair` reply -> _pwire's dict, or None when it holds no `pair wire:` line. Split out so a caller
    that also keeps the reply (joinota saves it whole) reads `pair` once (R-M2) and parses it here (R-S5). dup= counts
    three things (pair_wire.inc.c): a repeat of a frame already held while its key blob is still arriving (PENDING), a
    stray CONFIRM, and an initiator's repeat REPLY — the reply's pair log says which."""
    m = PWIRE.search(t)
    if not m:
        return None
    d = dict(rx=int(m.group(1)), refused=int(m.group(2)), badframe=int(m.group(3)),
             tx=int(m.group(4)), txfail=int(m.group(5)))
    d["pqt"] = pq_timeline(t)
    # whole tokens (R-C5): a bare r"fail=" matched inside the earlier `txfail=`, and r"\bfail=" still matches inside
    # `switch-fail=` (a '-' is a word boundary) — both read before the policy's own fail=. A key starts after a space.
    for key, rx in (("air", r"(?<!\S)air=(\d+)ms"), ("fail", r"(?<!\S)fail=(\d+)"),
                    ("sasok", r"(?<!\S)sasok=(\d+)"), ("role", r"(?<!\S)role=(\d+)"), ("dup", r"(?<!\S)dup=(\d+)")):
        mm = re.search(rx, t)
        if mm:
            d[key] = int(mm.group(1))
    for key, rx in (("phase", r"(?<!\S)phase=(\w+)"), ("last", r"(?<!\S)last=(\w+)")):
        mm = re.search(rx, t)
        if mm:
            d[key] = mm.group(1)
    return d


CTL_BURST_RE = re.compile(r"burst:\s*parked=(\d+)\s+drop=(\d+)\s+trunc=(\d+)\s+notours=(\d+)\s+msgs=(\d+)")
CTL_REASM_RE = re.compile(r"reasm:.*?got=(\d+)(?:\s+seen=0x[0-9a-fA-F]+)?\s+hdrs=(\d+)")
CTL_ROWS2_RE = re.compile(r"rows: ok=(\d+)[^\n]*?\| hdrs=(\d+)")   # transport v2 (#146): rows kept, headers
SLOTF_RE     = re.compile(r"slot-found=(\d+)")


def _ctl(sid):
    """`ctl` burst+reasm counters. Note: ALL SINCE BOOT: g_cbstash_push_n and friends are incremented-only, never
    reset (ctl_burst_rx.inc.c). Always report a DELTA (R-M1)."""
    t = B.mon(sid, "ctl", read_secs=10) or ""
    b = CTL_BURST_RE.search(t); r = CTL_REASM_RE.search(t)
    d = dict(raw=t)
    if b:
        d.update(parked=int(b.group(1)), drop=int(b.group(2)), trunc=int(b.group(3)),
                 notours=int(b.group(4)), msgs=int(b.group(5)))
    if r:
        d.update(got=int(r.group(1)), hdrs=int(r.group(2)))
    else:
        r2 = CTL_ROWS2_RE.search(t)
        if r2:
            d.update(got=int(r2.group(1)), hdrs=int(r2.group(2)))
    return d


def _slotfound(sid):
    """`dmr2 stat` slot-found — g_ctl_7f, SINCE BOOT (mode_dmr.inc.c:2191 says so). Delta it.
    (rx-events beside it is the opposite: g_cd_ev_n is reset at every rx_run entry, so it covers
    only the LAST listen. Two counters, two scopes, one line — read them accordingly.)"""
    m = SLOTF_RE.search(B.mon(sid, "dmr2 stat", read_secs=20) or "")
    return int(m.group(1)) if m else None


def _delta(after, before, *keys):
    """after-before for since-boot counters, as a printable dict. Missing on either side -> '?'."""
    out = {}
    for k in keys:
        if isinstance(after, dict) and isinstance(before, dict) and k in after and k in before:
            out[k] = after[k] - before[k]
        else:
            out[k] = "?"
    return out


SYNC_RE = re.compile(r"adv tx=(\d+)/rx=(\d+)\s+chunk tx=(\d+)/rx=(\d+)\s+"
                     r"applied=(\d+)\s+rejected=(\d+)")


CTLN_RE = {k: re.compile(r) for k, r in (
    ("auth_ok", r"ctl: rx ok=(\d+)"), ("reject", r"\breject=(\d+)"),
    # rej_air (v1 only: the SCT flagged the last block) is read where v1 printed it, right after auth=; on a v2 radio it is
    # absent -> "?", never some other field's air=. len= is a message shorter than its header.
    ("rej_auth", r"\(auth=(\d+)"), ("rej_air", r"\(auth=\d+ air=(\d+)"), ("rej_len", r"\blen=(\d+)"),
    ("rej_replay", r"\breplay=(\d+)"), ("noseed", r"noseed=(\d+)"),
    ("msgs", r"\bmsgs=(\d+)"), ("hdrs", r"\bhdrs=(\d+)"), ("badhdr", r"badhdr=(\d+)"),
    # transport v2 (#146), each read inside its own section of the `rows:` line: rows kept / refused by their CRC, messages
    # rebuilt from parity rows / failed to decode / replaced part-built, a retry's headers, v1 headers from an old radio
    ("rows_ok", r"rows: ok=(\d+)"), ("rows_bad", r"rows: ok=\d+ bad=(\d+)"),
    ("rebuilt", r"\| msgs: done=\d+ rebuilt=(\d+)"), ("dec_fail", r"\| msgs: done=\d+ rebuilt=\d+ fail=(\d+)"),
    ("dec_lost", r"\| msgs: [^|\n]*?(?<![\w-])lost=(\d+)"), ("hdr_retry", r"\| hdrs=\d+ retry=(\d+)"),
    ("oldver", r"\| hdrs=[^|\n]*?(?<![\w-])oldver=(\d+)"),
    # S3 (#146), the `| shelf:` section: rows placed on the second slot (a shelved message, or the CONFIRM a joiner expects),
    # messages brought back from it, part-built messages put on it, rows of a message already delivered
    ("shelf_rows", r"\| shelf: rows=(\d+)"), ("shelf_back", r"\| shelf: [^|\n]*?(?<![\w-])back=(\d+)"),
    ("shelf_put", r"\| shelf: [^|\n]*?(?<![\w-])put=(\d+)"), ("rows_late", r"\| shelf: [^|\n]*?(?<![\w-])late=(\d+)"),
    # the arq/resp keys are read BY NAME INSIDE THEIR OWN LINE: adjacent patterns (`rx=N notours=`) break when a field
    # is inserted between them (`lost=`), and `\bother=` would match `sct-in43-other=` two lines earlier (a hyphen is
    # a \b), making resp_other an SCT counter. (?<![\w-]) = a whole key.
    ("resp_due", r"resp:[^\n]*?(?<![\w-])due=(\d+)"), ("resp_tx", r"resp:[^\n]*?(?<![\w-])tx=(\d+)"),
    ("resp_rx", r"resp:[^\n]*?(?<![\w-])rx=(\d+)"), ("resp_notours", r"resp:[^\n]*?(?<![\w-])notours=(\d+)"),
    ("resp_other", r"resp:[^\n]*?(?<![\w-])other=(\d+)"), ("arq_acked", r"\barq:[^\n]*?(?<![\w-])acked=(\d+)"),
    ("ack_withheld", r"resp:[^\n]*?(?<![\w-])withheld=(\d+)"), ("beacon_quieted", r"resp:[^\n]*?(?<![\w-])quieted=(\d+)"),
    # #168: ARQ tries whose ACK window held another keyer — on the `tx:` line, by name (rx-held= / burst-held= sit beside it)
    ("ack_held", r"\btx: [^\n]*?(?<![\w-])ack-held=(\d+)"))}


def _ctl_delta(a, b):
    """Two `ctl` snapshots -> 'key=+d ...' for the handover-relevant counters (all since boot: DELTAS)."""
    out = []
    for k, rx in CTLN_RE.items():
        m0, m1 = rx.search(a or ""), rx.search(b or "")
        out.append("%s=%s" % (k, ("%+d" % (int(m1.group(1)) - int(m0.group(1)))) if (m0 and m1) else "?"))
    return " ".join(out)


ROLE_RE = re.compile(r"dmr2 role = (\d)\b.*?assigned=(yes|NO)", re.S)


def _role(sid):
    """The v3 IV role as `dmr2 role` reports it ('0', '1', or '1?' when unassigned), read-only (no arg)."""
    m = ROLE_RE.search(B.mon(sid, "dmr2 role", read_secs=8) or "")
    return None if not m else (m.group(1) + ("" if m.group(2) == "yes" else "?"))


def _wiz(sid):
    """The radio's wizard as `pair` publishes it: step, why (FAIL only), matched, plan follows/done, badtag.
    A transient USB / remote-host enumeration drop mid-run is a missed POLL, not a result: None."""
    try:
        t = B.mon(sid, "pair", read_secs=6) or ""
    except B.BenchError:
        return None
    return _wiz_text(t)


def _wiz_text(t):
    """`pair`'s text -> the wizard dict _wiz returns (None when the line is absent) — the one parser of that line."""
    m = WIZ_RE.search(t or "")
    if not m:
        return None
    return dict(step=m.group(1), why=m.group(2) or "", matched=int(m.group(3)), plan=int(m.group(4)),
                plan_done=int(m.group(5)), badtag=int(m.group(6)))


def _session_byte(code):
    """The on-air session tag, computed INDEPENDENTLY of the radio: pair_session_from_code() = first byte of
    SHA-256("aesfh-pair-session" | code)."""
    return hashlib.sha256(b"aesfh-pair-session" + code.encode()).digest()[0]


def _colliding_code(code):
    """A different 6-digit code with the SAME 8-bit session tag — so the joiner's frames are accepted onto the
    initiator's exchange and only the KEY CONFIRMATION can tell the codes apart."""
    want = _session_byte(code); c = int(code)
    for i in range(1, 1000000):
        cand = "%06d" % ((c + i) % 1000000)
        if _session_byte(cand) == want:
            return cand
    return None


def _pshort(p):
    return "v%s N=%d" % (p["ver"], p["n"]) if p else "(no answer)"


def net_refusal(case, si, sj):
    """Pure (--selftest): may this run pair at all without changing the radios' net? si / sj = the initiator's /
    joiner's STORED plan (_plan after `plan load stored`). A successful pairing leaves the initiator's channel plan on
    BOTH radios (and saves it), so it is harmless only when the two already store the same ranges and the initiator
    stores one. -> None to go on, else why not. wrongcode / cancel persist nothing (_check_undone proves it) and are not
    refused."""
    if case != "ok":
        return None
    if not si or not sj:
        return "a radio's stored plan was not read — the pairing could replace it unseen"
    if not si["n"]:
        return "the initiator stores no plan (N=0): the pairing would hand the joiner an EMPTY one and save it"
    if si["ranges"] != sj["ranges"]:
        return ("the two radios store DIFFERENT plans (%s vs %s): a pairing replaces the joiner's with the initiator's and saves "
                "it. Give them one plan first (the master's `plan save` + `plan advert` + `plan push`), or run plans=keep"
                % (_pshort(si), _pshort(sj)))
    return None


def mismatch_plans(si):
    """Pure (--selftest): THE DELIBERATE MISMATCH, without touching the radios' net. -> (commands for the initiator,
    commands for the joiner). The initiator re-arms its own STORED plan (the plan the pairing must converge on and
    leave saved on both) and only the JOINER gets a test plan, of a different size, so convergence is still proved.
    Giving BOTH radios test plans (I: `hop range 440000 25000 6`, J: 8) would make the pairing save the initiator's
    6-channel test plan on both."""
    n = 7 if si["n"] == 8 else 8
    return ["plan load stored"], ["hop range 440000 25000 %d" % n]


def _same(a, b):
    """Two READ values agree: None (an unread `cfg show` / role) is never equal to anything (`None == None` would
    pass wrongcode/cancel on a radio that did not answer)."""
    return a is not None and b is not None and a == b


def seed_verdict(case, s0, sm):
    """The seed half of the verdict, pure (host-tested by --selftest). s0/sm = {I: crc, J: crc} before /
    after the finish. -> (verdict, tx_chg, rx_chg, match): VOID when any seed was not read; ok: both changed and equal;
    wrongcode/cancel: NEITHER changed."""
    ks = list(s0)                                  # insertion order: (initiator I, joiner J) — tx_chg is I's
    if any(s0.get(k) is None or sm.get(k) is None for k in ks):
        return "VOID", None, None, None
    I, J = ks[0], ks[1]
    tx_chg, rx_chg = s0[I] != sm[I], s0[J] != sm[J]
    match = sm[I] == sm[J]
    ok = (tx_chg and rx_chg and match) if case == "ok" else (not tx_chg and not rx_chg)
    return ("PASS" if ok else "FAIL"), tx_chg, rx_chg, match


def _check_undone(ctx, answer, persist, s0, stored0, role0):
    """reject / none: after the answer (reject) or a reboot (both), each radio must hold its PREVIOUS key, the
    STORED plan it had before the run, and its previous v3 role. The reboot is the decisive half for answer=none —
    nothing but the boot path (radio_cfg seed + role reconcile, stored plan) can give the old net back there."""
    good = True
    unread = []   # a value that was not READ makes the answer VOID, not FAIL (R-D6)
    def _rd(tag, *vals):
        if any(v is None for v in vals): unread.append(tag)
    if answer in ("wrongcode", "cancel"):     # the role is given back at once; the plan is proven by the reboot
        for sid in (B.TX_ID, B.RX_ID):
            r = _role(sid); _rd("%s role" % sid, r, role0[sid])
            if not _same(r, role0[sid]):
                ctx.log("  ⛔ %s role after case=%s %s, want %s" % (sid, answer, r, role0[sid])); good = False
    if answer == "reject":
        for sid in (B.TX_ID, B.RX_ID):
            p, r = _plan(sid), _role(sid); _rd("%s plan/role" % sid, p, stored0[sid], r, role0[sid])
            if not p or not stored0[sid] or p["ver"] != stored0[sid]["ver"] or p["n"] != stored0[sid]["n"]:
                ctx.log("  ⛔ %s plan after reject %s, want the stored %s" % (sid, _pshort(p), _pshort(stored0[sid]))); good = False
            if not _same(r, role0[sid]):
                ctx.log("  ⛔ %s role after reject %s, want %s" % (sid, r, role0[sid])); good = False
    if persist:
        ctx.log("  rebooting both: the previous key, plan and role must be what boots")
        import _common as C
        for sid in (B.TX_ID, B.RX_ID):   # the ONE reboot: waits for the port, re-pauses time sync + the run's APC cap
            C.reboot(sid, ctx, keep_fh=True)   # (keep_fh: the boot's own hop state is part of what is being checked)
        for sid in (B.TX_ID, B.RX_ID):
            sb, p, r = _seed(sid), _plan(sid), _role(sid); _rd("%s after reboot" % sid, sb, s0[sid], p, stored0[sid], r, role0[sid])
            ctx.log("  %s after reboot: seed %s (want %s) plan %s (want %s) role %s (want %s)"
                    % (sid, sb, s0[sid], _pshort(p), _pshort(stored0[sid]), r, role0[sid]))
            if not _same(sb, s0[sid]) or not p or not stored0[sid] or p["ver"] != stored0[sid]["ver"] \
                    or p["n"] != stored0[sid]["n"] or not _same(r, role0[sid]):
                good = False
    ctx.log("")
    if not good and unread:
        ctx.log("  ⇒ answer=%s VOID — not read: %s (no verdict, R-D6)" % (answer, ", ".join(unread)))
        return 1
    ctx.log("  ⇒ answer=%s %s" % (answer, "PASS — the previous key, plan and role came back."
                                       if good else "FAIL — see the ⛔ / want lines above."))
    return 0 if good else 1


def _plan(sid):
    """version / master? / hopset N / pair-handover AND the sync counters from `plan`.

    The sync counters matter: with only the version and pair-handover, a run that PUSHES and does not converge is
    unexplainable, because the send and the APPLY are different events with different failure modes. bpw_report()
    carries `chunk tx=/rx=` and `applied=/rejected=`, and they separate the three cases outright: chunk rx=0 (never
    arrived), rx>0 with applied=0 rejected=0 (arrived, never completed a plan), or rejected>0 (arrived, completed,
    and aesfh_cfg_accept REFUSED it)."""
    t = B.mon(sid, "plan", read_secs=10) or ""
    m = PLAN_RE.search(t)
    if not m:
        return None
    h = HANDOVER_RE.search(t)
    d = dict(ver="%s.%s" % (m.group(1), m.group(2)), master=(m.group(3) == "MASTER"),
             n=int(m.group(4)), handover=int(h.group(1)) if h else 0,
             ranges=tuple(RANGE_RE.findall(t)),       # WHAT the plan is, not only how many channels: the net check
             raw=" ".join(t.split())[:110])
    sy = SYNC_RE.search(t)
    if sy:
        d.update(adv_tx=int(sy.group(1)), adv_rx=int(sy.group(2)),
                 chunk_tx=int(sy.group(3)), chunk_rx=int(sy.group(4)),
                 applied=int(sy.group(5)), rejected=int(sy.group(6)))
    return d


# EVERY owner of the one keyer (ctl_xch.inc.c g_xch_name), so the background jobs a pairing HOLDS are read too.
# Matched up to WHITESPACE, not \b: "ping" would otherwise take the "ping-reply" line ('-' is a word boundary) and its
# counters.
XCH_OWNERS = ("pair-offer", "pair-reply", "ping-reply", "ping", "time-req", "time-resp", "pair-confirm", "call", "name-advert")
XCH_BACKGROUND = ("time-req", "time-resp", "ping", "ping-reply", "call", "name-advert")   # what a pairing holds
XCH_RE = re.compile(r"^\s*(" + "|".join(XCH_OWNERS) + r")(?=\s)(.*)$", re.M)


def _put_pwr_back(ctx, args, _mon=None):
    """Put each radio's run-start Tx Power back (pwr= ran) BEFORE the run's `cfg save`, which persists every live field.
    -> True when every radio confirmed. Pure over its seam (_mon) for --selftest."""
    _mon = _mon or B.mon; ok = True
    for sid, name in sorted((args.get("_pwr0") or {}).items()):
        r = " ".join((_mon(sid, "rf pwr %s" % name, read_secs=8) or "").split())
        good = pwr_set_ok(r, name); ok = ok and good
        ctx.log("  %s: Tx Power put back to %s before the save -> %s" % (sid, name, "OK" if good else "⛔ NOT CONFIRMED (%s)" % r[:60]))
    return ok


def pwr_names():
    """The firmware's level names (txpower.h PWR_NAME): the only values `rf pwr` takes."""
    return ("vlow", "low", "mid", "high", "turbo")


def pwr_set_ok(reply, name):
    """Pure (--selftest): did `rf pwr <name>` take? The firmware answers `TX power level=<name> -> APC=...`."""
    return bool(re.search(r"TX power level=%s\b" % re.escape(name), reply or ""))


LADDER = "FGEH"                                   # txpower.h PAIR_RUNG_8THS 6,7,5,8 eighths, printed 'A'+e8-1


def ladder_ok(lv):
    """Pure (host-tested by --selftest): is a `ctl xch` levels= string the pairing ladder? -> (ok, [sweep per airing]).
    Each airing is a rung letter E..H, then its sweep digit when the sweep is above 0; consecutive rungs follow the
    cycle's order from wherever the job started; a bare digit (a user level, 0-4) is never a rung."""
    toks = re.findall(r"([A-Z])([1-7]?)", lv)
    if not toks or "".join(a + b for a, b in toks) != lv:
        return False, []
    k0 = LADDER.find(toks[0][0])
    ok = k0 >= 0 and all(a == LADDER[(k0 + k) % len(LADDER)] for k, (a, _) in enumerate(toks))
    return ok, [int(b or 0) for _, b in toks]


def parse_xch(text):
    """Pure (host-tested by --selftest): `ctl xch` text -> {owner: {counter: int, "levels": str}} for every owner
    (counters SINCE BOOT: diff them)."""
    out = {}
    for m in XCH_RE.finditer(text or ""):
        out[m.group(1)] = {k: int(v) for k, v in re.findall(r"([a-z-]+)=(\d+)", m.group(2)) if k != "levels"}
        lv = re.search(r"levels=(\S+)", m.group(2))      # the job's airings in order, 0 = Very Low (a STRING:
        out[m.group(1)]["levels"] = lv.group(1) if lv else "?"   #   "01" read as an int would lose the Very Low)
    return out


def _xch(sid):
    """`ctl xch` of one radio, parsed (parse_xch)."""
    return parse_xch(B.mon(sid, "ctl xch", read_secs=6) or "")


def run(ctx, args):
    """txapc=<vlow|low|...>|link|<hex> caps BOTH radios' APC for the run (restored after), the ONE implementation
    (_common.txapc_cap). Pairing keys the pairing LADDER (fractions of Very Low): Very Low/Low OVERLOAD the peer side by
    side with stock's receive word (Very Low alone: 0/2), so the ladder is a SEARCH whose 8/8 rung is the measured Very
    Low; the per-airing rungs are logged and checked. The default (no txapc) is the product case and the one that
    matters."""
    import _common as C
    # pwr=<vlow|low|mid|high|turbo> sets BOTH radios' Tx Power for the run (`rf pwr`, RAM only; benchctl restores the
    # channel's saved power at teardown). It is the CHANNEL'S power, the ceiling the pairing ladder climbs to while
    # unanswered (txpower.h pair_win_tops). txapc= is NOT that: it caps the PA drive (`rf apccap`) and leaves the
    # channel's power, and so the ladder's ceiling, where it was (txapc=high gives no window above Low).
    # Warning: the run's own `cfg save` PERSISTS EVERY LIVE FIELD (chan_writeback(1)), the live power with them (High
    # saved into both radios' channel; benchctl's saved-power check catches it). So each radio's power is read FIRST
    # and put back before that save (_put_pwr_back, the run's put-back block).
    pw = args.get("pwr")
    if pw:
        if pw not in pwr_names():
            ctx.log("  ⛔ NOT RUN — pwr=%s is not a power level (%s)" % (pw, "|".join(pwr_names())))
            return 1
        args["_pwr0"] = {}
        for sid in (B.TX_ID, B.RX_ID):
            m0 = re.search(r"TX power level=(\w+)", B.mon(sid, "rf pwr", read_secs=8) or "")
            if not m0 or m0.group(1) not in pwr_names():
                ctx.log("  ⛔ NOT RUN — %s: its current Tx Power did not read (`rf pwr`), so it could not be put back" % sid)
                return 1
            args["_pwr0"][sid] = m0.group(1)
            r = " ".join((B.mon(sid, "rf pwr %s" % pw, read_secs=8) or "").split())
            if not pwr_set_ok(r, pw):
                ctx.log("  ⛔ NOT RUN — %s did not confirm Tx Power %s (%s)" % (sid, pw, r[:80] or "<no reply>"))
                return 1
            w = " ".join((B.mon(sid, "rf vlow", read_secs=8) or "").split())
            m = re.search(r"pairing windows \(tops, APC(?: dec)?\):([\d ]+)", w)   # R-M5: the label names its base since put_apc
            ctx.log("  pwr=%s on %s -> %s; pairing windows (APC tops, DECIMAL): %s" % (pw, sid, r[:60], m.group(1).strip() if m else "?"))
    capped = []
    for sid in (B.TX_ID, B.RX_ID):       # both transmit (offer + reply), each at its OWN measured level
        ok_, applied = C.txapc_cap(ctx, args.get("txapc"), sid)
        if not ok_:
            for s in capped:
                C.txapc_restore(ctx, s)
            return 1
        if applied:
            capped.append(sid)
    try:
        return _run(ctx, args)
    finally:
        for s in capped:
            C.txapc_restore(ctx, s)


def _keys(sid, keys):
    """Press front-panel keys through `keys press`, the SAME km_dispatch as the physical keypad. One command
    per key, spaced, so the menu's settings drain runs between them as it does between real presses."""
    for k in keys:
        B.mon(sid, "keys press %s" % k, read_secs=3)
        time.sleep(0.4)


# Find the row by what the glass says, not by counting: a fixed key path ("the third row of Security") opens whatever
# row has moved there (a row inserted above Pair Radios, opened and committed unchanged, reads like a pairing fault).
# So: open the group, step DOWN until the help pane shows Pair Radios' OWN help (menu.inc.c MI_SECURITY), press OK,
# and require `display text` to say the wizard owns the panel (view: pair).
PAIR_ROW_HELP = "Pair this radio"           # wrap-safe on the 26-column glass; no other Security row says it
# Note: compared CASE-INSENSITIVELY: `display text` prints the glass, and the glass is upper case (ui.inc.c folds a-z;
# the LCD font is 0x20-0x5F), so the row reads "PAIR THIS RADIO WITH". The selftest's fake glass folds case as the
# radio does.
WIZ_VIEW_RE = re.compile(r"view:\s*pair\b")


def open_wizard(sid, _keys_fn=None, _text=None, max_down=8):
    """-> None when the Pair Radios wizard is open on `sid`, else the reason it is not. Pure over its two seams."""
    _keys_fn = _keys_fn or _keys
    _text = _text or (lambda: B.mon(sid, "display text", read_secs=8) or "")
    _keys_fn(sid, ("GREEN", "3"))                              # Menu > 3 Security (a root digit opens its group)
    for _ in range(max_down + 1):
        if PAIR_ROW_HELP.upper() in _text().upper():   # the GLASS folds case (ui.inc.c: the font is 0x20-0x5F)
            break
        _keys_fn(sid, ("DOWN",))
    else:
        return "Security has no row whose help reads %r within %d DOWNs" % (PAIR_ROW_HELP, max_down)
    _keys_fn(sid, ("GREEN",))
    time.sleep(1.0)
    t = _text()
    return None if WIZ_VIEW_RE.search(t) else "OK on Pair Radios did not open the wizard (%s)" % (
        (re.search(r"view:[^\n]*", t) or [""])[0] or "no view line")


# THE TAKE-OVER. Pairing borrows the radio (DMR, Cc 1, Slot 1, hopping paused, on the configured pairing
# channel — and must give ALL of it back on every exit. These read it: `pair` (take=, takes/back/to-fm/switch-fail counters),
# `cfg show` (LIVE mode + cc) and `dmr2 ts` (the slot); `pair chan` reads/sets the channel (decimal kHz).
TAKE_RE = re.compile(r"take=(ON|off).*?takes=(\d+) back=(\d+) to-fm=(\d+) switch-fail=(\d+)", re.S)
CHAN_RE = re.compile(r"pairing channel (\d+) kHz")
LIVE_RE = re.compile(r"LIVE: freq=\d+kHz mode=(\S+) enc=\S+ cc=(\d+)")
TS_RE   = re.compile(r"TX time slot (\d)")
FREQS_RE = re.compile(r"LIVE: freq=(\d+)kHz.*?FLASH: freq=(\d+)kHz", re.S)
FHEN_RE  = re.compile(r"\bfh=(on|off)\b")


def _home(sid):
    """What the give-back must also restore: (LIVE kHz, FLASH kHz, FH enable 'on'|'off'), or None. The channel is read
    BEFORE the recipe's own retune below touches it, so a radio left on the pairing channel is seen, not repaired silently."""
    fm = FREQS_RE.search(B.mon(sid, "cfg show", read_secs=8) or "")
    hm = FHEN_RE.search(B.mon(sid, "hop", read_secs=6) or "")
    return (fm.group(1), fm.group(2), hm.group(1)) if fm and hm else None


def _take_counts(sid):
    m = TAKE_RE.search(B.mon(sid, "pair", read_secs=6) or "")
    return None if not m else {"on": m.group(1) == "ON", "takes": int(m.group(2)), "back": int(m.group(3)),
                               "to_fm": int(m.group(4)), "swfail": int(m.group(5))}


def _mcs(sid):
    """(mode, colour code, slot) as the radio has them LIVE, or None"""
    lm = LIVE_RE.search(B.mon(sid, "cfg show", read_secs=8) or "")
    tm = TS_RE.search(B.mon(sid, "dmr2 ts", read_secs=6) or "")
    return (lm.group(1), int(lm.group(2)), int(tm.group(1))) if lm and tm else None


def _pair_chan(sid, set_to=None):
    m = CHAN_RE.search(B.mon(sid, "pair chan" + ("" if set_to is None else " %s" % set_to), read_secs=6) or "")
    return m.group(1) if m else None


def _wiz_channel(sid, chan):
    """The wizard OPENS on the pairing channel: accept it, or type `chan` first when the radio has another (the value
    lives in RAM until a reboot, so a previous run's channel can still be there) — then PROVE the panel's SET reached the ONE
    setter (`pair chan` reads it back) before OK moves on."""
    have = _pair_chan(sid)
    if have is None:
        return                                            # an older build: the wizard opens on CHOOSE, no channel page
    if have != chan:
        _keys(sid, ("*",) + tuple(chan) + ("GREEN",))
        time.sleep(1.5)                                   # the settings drain applies ACT_PAIR_CHAN
    _keys(sid, ("GREEN",))


def _take_prep(ctx, sids, chan, panel, fm, ccts, fhon):
    """Set up what the take-over must borrow and give back. Returns (take0, mcs0): per radio the take counters + the values
    the give-back must restore, and the bench's own values (put back by _take_undo). (None, None) = refused, said why."""
    mcs0, take0 = {}, {}
    # A build without the take-over (no take= counters, no wizard channel page, no `pair chan`, no `dmr2 cc`) is an A/B
    # baseline, not a refusal: a regression A/B has to run the SAME recipe on both builds. So: detected from the build,
    # refused only when a take-over-only option is asked for, and every take-over check reported as NOT CHECKED (never
    # as passed).
    pre = [sid for sid in sids if _take_counts(sid) is None]
    if pre:
        if fm or ccts or fhon or not panel:
            ctx.log("  ⛔ %s: a build without the pairing take-over (no take= counters) — from=fm / ccts= / fhon= / the console `pair chan` need it"
                    % ",".join(pre)); return None, None
        for sid in sids:
            mcs0[sid] = _mcs(sid)
            take0[sid] = {"pre349": True, "home": _home(sid), "want": mcs0[sid]}
            if not mcs0[sid] or not take0[sid]["home"]:
                ctx.log("  ⛔ %s: mode/cc/slot or channel unreadable" % sid); return None, None
        ctx.log("  ⓘ older build on %s: no take-over exists, so none is checked (A/B baseline)" % ",".join(pre))
        return take0, mcs0
    for sid in sids:
        mcs0[sid] = _mcs(sid)
        if not mcs0[sid]:
            ctx.log("  ⛔ %s: mode/cc/slot unreadable (`cfg show` LIVE line, `dmr2 ts`)" % sid); return None, None
        if not panel and _pair_chan(sid, chan) != chan:
            ctx.log("  ⛔ %s: `pair chan %s` was not taken" % (sid, chan)); return None, None
        if ccts:
            B.mon(sid, "dmr2 cc %d" % ccts[0], read_secs=6); B.mon(sid, "dmr2 ts %d" % ccts[1], read_secs=6)
        if fhon:
            B.mon(sid, "hop on", read_secs=6)
            import _common as C
            if not C.link_check(ctx, sid):                    # a txapc=link cap was looked up before FH came on
                ctx.log("  ⛔ %s: txapc=link is not measured for its hop plan (pass a calibrated level, txapc=vlow)" % sid)
                return None, None
    if ccts:
        time.sleep(1.5)                                       # the menu setters apply on the next idle tick
    for sid in sids:
        if sid in fm:
            B.mon(sid, "hw mode analog", read_secs=20)
    for sid in sids:
        now = _mcs(sid); t = _take_counts(sid)
        if t is None:
            ctx.log("  ⛔ %s: `pair` has no take= counters (a build without the take-over?)" % sid); return None, None
        want = ("ANALOG-FM" if sid in fm else mcs0[sid][0],) + (tuple(ccts) if ccts else mcs0[sid][1:])
        ctx.log("  %s before pairing: mode=%s cc=%s slot=%s (bench: %s/%s/%s)  take %s" % ((sid,) + (now or ("?",) * 3) + mcs0[sid] + (t,)))
        if now != want:
            ctx.log("  ⛔ %s: the setup did not take (live %s, want %s)" % (sid, now, want)); return None, None
        t["want"] = want
        t["home"] = _home(sid)                                # channel (live + stored) and FH enable, as pairing finds them
        if not t["home"]:
            ctx.log("  ⛔ %s: channel / FH enable unreadable (`cfg show`, `hop`)" % sid); return None, None
        take0[sid] = t
    return take0, mcs0


def chan_given_back(h0, h1):
    """Pure (host-tested by --selftest): did the pairing give the CHANNEL and the FH enable back? h0/h1 = _home() before /
    after = (live kHz, stored kHz, 'on'|'off'). STORED must be unchanged (the pairing saves at DONE, and radio_cfg stores
    g_chan_khz, the selected channel); FH enable unchanged; LIVE is g_cur_khz — a hop channel while FH is armed — so it is
    compared only when hopping is off."""
    return bool(h0) and bool(h1) and h1[1] == h0[1] and h1[2] == h0[2] and (h0[2] == "on" or h1[0] == h0[0])


def _take_check(ctx, sids, take0, mcs0, fm, ccts, wait=120):
    """Every exit gives the radio back: both radios out of the take-over, the mode / colour code / slot they had before
    the pairing, and the counters say what happened (one take, one give-back, one way back to FM iff it came from FM). The
    joiner gives back when its linger ends (PAIR_LINGER_MS) and FM after a mode entry, so this WAITS, bounded."""
    if any(take0[sid].get("pre349") for sid in sids):
        ctx.log("  ⓘ take-over NOT CHECKED: an older build has none (the verdict below is the pairing's alone)")
        return True
    t_end = time.time() + wait; last = {}
    while time.time() < t_end:
        last = {sid: _take_counts(sid) for sid in sids}
        if all(v and not v["on"] for v in last.values()):
            break
        time.sleep(4.0)
    time.sleep(6.0 if fm else 1.0)                       # the deferred FM entry (settings_service) finishing
    ok = True
    for sid in sids:
        t0, t1, now, home = take0[sid], _take_counts(sid), _mcs(sid), _home(sid)
        d = {k: (t1[k] - t0[k]) if t1 else None for k in ("takes", "back", "to_fm", "swfail")}
        good = bool(t1) and not t1["on"] and d["takes"] >= 1 and d["back"] >= 1 and d["swfail"] == 0 \
            and d["to_fm"] == (1 if sid in fm else 0) and now == t0["want"] and chan_given_back(t0["home"], home)
        ctx.log("  %s %s take-over: live mode=%s cc=%s slot=%s (want %s)  takes +%s back +%s to-fm +%s switch-fail +%s"
                % ("✅" if good else "⛔", sid, *(now or ("?",) * 3), t0["want"], d["takes"], d["back"], d["to_fm"], d["swfail"]))
        ctx.log("     %s channel live=%s stored=%s kHz, FH %s  (before pairing: live=%s stored=%s, FH %s)"
                % (sid, *(home or ("?",) * 3), *t0["home"]))
        ok = ok and good
    ctx.log("  ⇒ take-over: %s" % ("the take-over gave everything back on both radios" if ok else "the take-over did NOT give everything back"))
    return ok


def _take_undo(ctx, sids, mcs0, fm, ccts):
    """put the bench's own colour code / slot / mode back (the persistence below saves what is live)"""
    for sid in sids:                                          # the MODE first: the Cc row is DMR-only (refused in FM)
        if sid in fm and mcs0[sid][0] == "DMR":
            B.mon(sid, "hw mode dmr", read_secs=20)
    for sid in sids:
        if ccts:
            B.mon(sid, "dmr2 cc %d" % mcs0[sid][1], read_secs=6); B.mon(sid, "dmr2 ts %d" % mcs0[sid][2], read_secs=6)
    if ccts or fm:
        time.sleep(1.5)
        ctx.log("  bench settings put back: %s" % {sid: _mcs(sid) for sid in sids})


def _run(ctx, args):
    base     = args.get("base", "440000")
    # the INITIATOR's total budget. It loops {air OFFER -> listen sized from the measured airtime}. Protocol v4 (#129):
    # an OFFER over carries the ML-KEM key (~13 s, measured 13.1 s on 2026-12-04) and the listen holds the joiner's two
    # REPLY airings with the ciphertext, so one iteration is ~50 s (the firmware's PAIR_BEACON_ITER_MAX_MS); a weak link
    # needs up to ~3 airings each way (S2b). 150 s buys three iterations, inside the firmware's 300 s window
    # (PAIR_WINDOW_MS). The firmware floors it at one whole iteration and does not cap it: RX has no limit (R-B2).
    beaconsecs = min(int(args.get("beacon", "150")), 300)
    # beacon=0 = THE MENU PATH. The menu's "Pairing" action and `pair auto` run the SAME
    # pair_cmd_auto(), and the menu's code entry and `pair join` the SAME pair_cmd_join() — the only
    # difference is that the menu never runs `pair beacon`. So "auto + join, no beacon" IS what a
    # button press does; the initiator just stays idle for the budget below.
    menu_path = beaconsecs == 0
    if menu_path:
        beaconsecs = int(args.get("menuwait", "150"))   # v4: as the beacon default above
    # the JOINER's listen must COVER the whole beacon — settle + budget + the tail of the last
    # iteration. Sized independently, it can end before the beacon does.
    rxsecs   = min(int(args.get("rxsecs", str(beaconsecs + 45))), 345)
    txsecs   = min(int(args.get("txsecs", "12")), 20)
    plans    = args.get("plans", "mismatch")
    hopclear = args.get("hopclear", "0") not in ("0", "no", "false")
    persist  = args.get("persist", "1") not in ("0", "no", "false")
    # skip=fh,enc,freq: leave the radio as it is for that prep step. A front-panel pairing done by hand can fail
    # (rx=0 both ways) while path=panel passes 8/8, and this recipe otherwise clears FH (preflight + below), tunes both
    # to `base` and switches encryption off first. skip= removes one step at a time (elimination): fh = re-arm the
    # STORED plan (`plan load stored`, as a boot does) instead of leaving FH cleared; enc = leave encryption as found;
    # freq = no `rf freq`. Use with plans=keep: a deliberate mismatch is a different experiment.
    skip     = {x for x in args.get("skip", "").split(",") if x}
    # the take-over: the channel, the mode, the colour code / slot pairing borrows, and hopping on
    chan     = args.get("chan", "440000")
    if not (chan.isdigit() and len(chan) == 6):
        ctx.log("  ⛔ chan=%s — six decimal kHz digits (e.g. 440000)" % chan); return 1
    from_fm  = args.get("from", "dmr") == "fm"
    if args.get("from", "dmr") not in ("dmr", "fm"):
        ctx.log("  ⛔ from=%s — dmr|fm" % args.get("from")); return 1
    ccts = None
    if args.get("ccts"):
        try: ccts = tuple(int(x) for x in args["ccts"].split(",")); assert len(ccts) == 2 and 0 <= ccts[0] <= 15 and ccts[1] in (1, 2)
        except Exception: ctx.log("  ⛔ ccts=%s — C,S (Cc 0-15, Slot 1|2)" % args["ccts"]); return 1
    fhon     = args.get("fhon", "0") == "1"
    if "rxtape" in args:                         # retired with `sct tape flag`: refused, never silently ignored
        ctx.log("  ⛔ rxtape= was retired with the firmware's `sct tape flag` trigger"); return 1
    if skip - {"fh", "enc", "freq"}:
        ctx.log("  ⛔ skip=%s — only fh, enc, freq" % ",".join(sorted(skip))); return 1
    # "Use with plans=keep" is checked, not a sentence: skip=fh re-arms the stored plan and the DEFAULT plans=mismatch
    # would then overwrite it with the test ranges below, so the step would be "skipped" in the log only.
    if "fh" in skip and plans != "keep":
        ctx.log("  ⛔ skip=fh needs plans=keep — plans=%s overwrites the re-armed stored plan" % plans); return 1
    # the radios finish by themselves; the CASE says which outcome is wanted (see the docstring).
    case     = args.get("case", "ok")
    if case not in ("ok", "wrongcode", "cancel"):
        ctx.log("  ⛔ case=%s — must be ok|wrongcode|cancel" % case); return 1
    if "answer" in args:
        ctx.log("  ⛔ answer= is gone (there is no SAS answer) — use case=ok|wrongcode|cancel"); return 1
    finish   = min(int(args.get("finish", "450")), 600)   # covers the 300 s window (v4, #129) + the 150 s finish
    # pairing is tested in both directions by triggering the wizard: init= picks the radio that STARTS (I) and the one
    # that JOINS (J); path=panel drives both through `keys press` (the SAME km_dispatch as the front-panel keys) instead
    # of `pair auto|join`. Log tags TX/RX below mean I/J.
    init     = args.get("init", "tx")
    if init not in ("tx", "rx"):
        ctx.log("  ⛔ init=%s — must be tx|rx" % init); return 1
    I, J     = (B.TX_ID, B.RX_ID) if init == "tx" else (B.RX_ID, B.TX_ID)
    panel    = args.get("path", "console") == "panel"
    if from_fm and not panel:
        ctx.log("  ⛔ from=fm needs path=panel (the console path's joiner runs a DMR listen of its own)"); return 1
    # fmwho= isolates the SIDE: with both radios starting in FM the initiator's transmit after the switch and the
    # joiner's receive after it are confounded (three runs all NOPEER).
    fmwho    = args.get("fmwho", "both")
    if fmwho not in ("both", "init", "join") or (fmwho != "both" and not from_fm):
        ctx.log("  ⛔ fmwho=%s — both|init|join, with from=fm" % fmwho); return 1
    fm       = set() if not from_fm else ({I, J} if fmwho == "both" else ({I} if fmwho == "init" else {J}))
    ctx.log("  initiator (starts) = %s, joiner = %s, path = %s" % (I, J, "PANEL (keys press)" if panel else "console"))

    # what "previous" means for reject/none: the STORED plan (`plan load` = what a boot arms) and the role.
    stored0 = {}; role0 = {}
    for sid in (I, J):
        B.mon(sid, "plan load stored", read_secs=10)  # `stored`: a runtime `plan load` keeps a NEWER live plan
        stored0[sid] = _plan(sid)
        role0[sid] = _role(sid)
        B.mon(sid, "hop clear", read_secs=6)    # `plan load` re-armed FH: back to the preflight's cleared state
    ctx.log("  stored plan before: TX %s / RX %s; v3 role TX=%s RX=%s"
            % (_pshort(stored0[I]), _pshort(stored0[J]), role0[I], role0[J]))
    why = net_refusal(case, stored0[I], stored0[J])   # before any channel / plan / power is touched
    if why:
        ctx.log("  ⛔ REFUSED: %s" % why); return 1

    # ── (1) CHANNEL. `hop clear` was the MANUAL workaround for the defect the firmware now fixes
    # (pairing parks itself), so it is OFF by default — leaving it in would mask whether the park
    # works. hopclear=1 is the CONTROL arm: if the run fails without it and passes with it, the park
    # is the problem and not the pairing.
    for sid in (I, J):
        if hopclear:
            B.mon(sid, "hop clear", read_secs=6)   # `hop clear` (two words): `hopclear` is a RECIPE, not a firmware command
        if "freq" not in skip:
            B.mon(sid, "rf freq %s" % base, read_secs=6)
    ctx.log("  hop clear: %s (0 = rely on the firmware's pairing park)" % ("YES (control arm)" if hopclear else "no"))
    if "fh" in skip:                                # FH as the radio has it: the stored plan, armed as at boot
        for sid in (I, J):
            B.mon(sid, "plan load stored", read_secs=10)
            ctx.log("  %s FH re-armed (skip=fh): %s" % (sid, " ".join((B.mon(sid, "hop", read_secs=6) or "").split())[:110]))
    if skip:
        ctx.log("  prep SKIPPED: %s — the radios are left as found for these" % ",".join(sorted(skip)))

    # ── (1b) DELIBERATELY MISMATCH THE PLANS. A convergence test that starts from two identical plans proves nothing.
    # Only the JOINER's is changed (mismatch_plans): the initiator hops its STORED plan, so the plan the pairing
    # converges on and saves on both is the radios' own.
    if plans == "mismatch":
        ci, cj = mismatch_plans(stored0[I])
        for c in ci:
            B.mon(I, c, read_secs=10)
        for c in cj:
            B.mon(J, c, read_secs=8)
        ctx.log("  plans MISMATCHED on purpose: TX keeps its stored %s, RX `%s`" % (_pshort(stored0[I]), cj[-1]))
    p0t, p0r = _plan(I), _plan(J)
    import ctlrx as _CX                                   # one ARQ-line parser (R-S5)
    tct0 = B.mon(I, "ctl", read_secs=10) or ""
    rct0 = B.mon(J, "ctl", read_secs=10) or ""
    arq0 = _CX._arq(tct0)
    ctx.log("  plan before: TX %s" % (p0t["raw"] if p0t else "(no answer)"))
    ctx.log("               RX %s" % (p0r["raw"] if p0r else "(no answer)"))
    if plans == "mismatch" and p0t and p0r and p0t["n"] == p0r["n"]:
        ctx.log("  ⛔ the plans did NOT end up different (both N=%d) — the convergence test below "
                "would pass trivially. Aborting rather than reporting a meaningless PASS." % p0t["n"])
        return 1
    # Pairing frames are cleartext control bursts; an encrypted voice arm has no business being set.
    # RECORD, THEN RESTORE: switching encryption off and then `cfg save` would leave every radio a pairota touched
    # PERSISTED enc=CLEAR, and every encrypted measurement after it (paircap plain=0 relies on the persisted state) would
    # read kp 0 % "after an OTA pairing".
    enc0 = {}
    for sid in (I, J):
        m = re.search(r"LIVE:.*?\benc=(\w+)", B.mon(sid, "cfg show", read_secs=8) or "")
        enc0[sid] = m.group(1) if m else "?"
        if "enc" not in skip:
            B.mon(sid, "voice enc off", read_secs=6)
    # say what RAN: a fixed "hopclear + rf freq + enc off" line on a skip= run where none of the three happened would be
    # a log that claims a prep it skipped (R-D6).
    did = [s for s, ran in (("hop clear", hopclear), ("rf freq %s" % base, "freq" not in skip),
                            ("enc off", "enc" not in skip)) if ran]
    ctx.log("  prep on both: %s; was enc TX=%s RX=%s"
            % (" + ".join(did) if did else "nothing (all skipped)", enc0[I], enc0[J]))

    s0 = {sid: _seed(sid) for sid in (I, J)}
    ctx.log("  baseline seed: TX=%s RX=%s" % (s0[I], s0[J]))

    # SNAPSHOT THE SINCE-BOOT COUNTERS so everything below can be reported as a PER-RUN DELTA (R-M1).
    # See the note above _delta(): reported raw, they can invent a catch that never happened.
    pw0 = {sid: _pwire(sid) for sid in (I, J)}
    ct0 = {sid: _ctl(sid) for sid in (I, J)}
    sf0 = {sid: _slotfound(sid) for sid in (I, J)}

    take0, mcs0 = _take_prep(ctx, (I, J), chan, panel, fm, ccts, fhon)
    if take0 is None:
        return 1
    xch0 = {sid: _xch(sid) for sid in (I, J)}   # the keyer's counters, for deltas
    hrf = None                                   # hackrf=1 (either path): the exchange on air
    # ── initiator draws the code (offer #1 airs here, wasted — RX not armed yet)
    # idle_gap=4.0, like `pair beacon` below. `pair auto` prints the rendezvous line at once and the code only after the
    # SPAKE2 scalar work (~2 s on the M4); the default idle gap can return between the two (a code at +2.007 s is 7 ms
    # inside it; one at +2.94 s is missed).
    if panel:
        # a KNOWN panel first: a previous run leaves the wizard's result on screen, where GREEN means TRY AGAIN (it
        # walks a joiner into STARTING). RED x4 reaches the main screen from any menu/wizard page; with the menu
        # closed RED only names itself. No pairing runs yet, so RED cannot be a CANCEL here.
        _keys(I, ("RED",) * 4); _keys(J, ("RED",) * 4)
        hrf = _hrf_begin(ctx, args, I, J) if args.get("hackrf", "0") == "1" else None
        # Menu > 3 Security > the Pair Radios row (found by its help text) > OK opens the wizard > 1 = start here
        why = open_wizard(I)
        if why:
            _keys(I, ("RED",) * 4)
            ctx.log("  ⛔ NOT RUN — %s: %s" % (I, why)); _hrf_drop(ctx, hrf); return 1
        _wiz_channel(I, chan)                    # the wizard opens on the pairing channel
        _keys(I, ("1",))
        code = None; t_c = time.time() + (30 if I in fm else 20)   # from FM the switch to DMR comes first
        while time.time() < t_c and not code:
            mc = re.search(r"code=(\d{6})", B.mon(I, "pair", read_secs=6) or "")
            code = mc.group(1) if mc else None
            if not code: time.sleep(1.0)
        if not code:
            ctx.log("  ⛔ the starting radio's wizard never showed a code (`pair` has no code=): %s" % _wiz(I)); _hrf_drop(ctx, hrf); return 1
        a = ""
        ctx.log("  PANEL: %s started from the wizard -> code %s" % (I, code))
    else:
        # hackrf=1 on the CONSOLE path too: console runs fail too (the joiner AWAIT_CONFIRM, the initiator CLOSED), and
        # on a failure the HackRF air capture comes before any theory.
        hrf = _hrf_begin(ctx, args, I, J) if args.get("hackrf", "0") == "1" else None
        a = B.mon(I, "pair auto", read_secs=10, idle_gap=4.0) or ""
        m = CODE.search(a)
        if not m:
            ctx.log("  ⛔ no PAIRING CODE from `pair auto`: %s" % " ".join(a.split())[:120]); _hrf_drop(ctx, hrf); return 1
        code = m.group(1)
        ctx.log("  TX pair auto -> code %s" % code)

    # tape=1 (#165): armed before the joiner joins, so the whole exchange is on its ring (joinota's helper, R-S5)
    taped = args.get("tape") == "1"
    if taped:
        import _common as C
        C.arm_rx_tape(ctx, J, "joiner")

    # ── joiner arms (opens the 60 s window). case=wrongcode types a DIFFERENT code on the same session tag.
    jcode = code
    if case == "wrongcode":
        jcode = _colliding_code(code)
        if not jcode:
            ctx.log("  ⛔ no colliding code found for %s" % code); _hrf_drop(ctx, hrf); return 1
        ctx.log("  case=wrongcode: joiner types %s (session tag 0x%02x, same as %s's) — only the key confirmation "
                "can tell them apart" % (jcode, _session_byte(jcode), code))
    if panel:
        # Menu > 3 Security > Pair Radios (by its help text) > 2 = join it > the six digits > GREEN
        why = open_wizard(J)
        if why:
            _keys(J, ("RED",) * 4)
            ctx.log("  ⛔ NOT RUN — %s: %s" % (J, why)); _hrf_drop(ctx, hrf); return 1
        _wiz_channel(J, chan)
        _keys(J, ("2",) + tuple(jcode) + ("GREEN",))
        j = ""
        ctx.log("  PANEL: %s joined from the wizard with %s -> %s" % (J, jcode, _wiz(J)))
    else:
        j = B.mon(J, "pair join %s" % jcode, read_secs=8) or ""
        ctx.log("  RX pair join %s -> %s" % (jcode, " ".join(j.split())[:70]))

    # ── RX actively listens for the (re-aired) offer; airs the REPLY + loads the root on catch. The PANEL path
    # does not: a person at a radio runs no bench listen; the background RX service is the receiver.
    box = {}
    def _rx():
        if not panel:
            box["rx"] = B.mon(J, "dmr2 rx d%d data" % rxsecs, read_secs=rxsecs + 20, idle_gap=8.0) or ""
    th = threading.Thread(target=_rx, daemon=True); th.start()
    time.sleep(6.0)   # let the RX settle into the receive loop

    # ── THE BEACON IS A FIRMWARE JOB (ctl_xch): `pair auto`, the SAME function the menu's Pairing
    # runs — already requested it with the pairing window as its budget; `pair beacon <secs>` only RESTARTS it
    # with a longer budget and RETURNS (a blocking console command would hold the bus the RX service needs to
    # catch the REPLY). Either way the offers go out in the background while the joiner's listen runs, and the
    # joiner's replies are its own ctl_xch job. `pair beacon <secs>` takes a DECIMAL arg (no `d` prefix).
    if panel:
        ctx.log("  PANEL: no console command — the wizard runs the pairing; waiting for both radios to finish")
    elif menu_path:
        ctx.log("  MENU PATH (beacon=0): no `pair beacon` — the initiator is left exactly as a button press "
                "leaves it for %ds" % beaconsecs)
        time.sleep(beaconsecs)
    else:
        ctx.log("  TX pair beacon %ds (joiner listens %ds) — the offer job restarted with this budget"
                % (beaconsecs, rxsecs))
        tb = B.mon(I, "pair beacon %d" % beaconsecs, read_secs=15, idle_gap=4.0) or ""
        for ln in tb.splitlines():
            if "BEACON" in ln or "no offer armed" in ln:
                ctx.log("    | %s" % ln.strip())
    if case == "cancel":
        # poll the INITIATOR until it reaches the plan step (keys agreed, handover running), then cancel it there
        t_c = time.time() + rxsecs; w = None
        while time.time() < t_c:
            w = _wiz(I)
            if w and w["step"] in ("PLAN", "DONE", "FAIL"):
                break
            time.sleep(1.5)
        ctx.log("  case=cancel: initiator wizard before cancel: %s" % w)
        if not w or w["step"] != "PLAN":
            ctx.log("  ⛔ the initiator never sat in the plan step (%s) — cancel would not test the undo" % (w and w["step"]))
            th.join(timeout=rxsecs + 40); return 1
        r = " ".join((B.mon(I, "pair cancel", read_secs=10) or "").split())
        ctx.log("  TX `pair cancel`: %s" % r[:100])
    th.join(timeout=rxsecs + 40)
    for tag, sid in (("TX", I), ("RX", J)):
        x1 = _xch(sid)
        for owner in ("pair-offer", "pair-reply", "pair-confirm"):
            d = _delta(x1.get(owner, {}), xch0[sid].get(owner, {}), "sent", "txfail", "deferred", "stopped", "finished")
            ctx.log("  %s xch %-10s THIS RUN: sent=%s txfail=%s deferred=%s stopped=%s finished=%s   last-air=%sms"
                    "   levels=%s" % (tag, owner, d["sent"], d["txfail"], d["deferred"], d["stopped"], d["finished"],
                                     x1.get(owner, {}).get("last-air", "?"), x1.get(owner, {}).get("levels", "?")))
        # the background jobs a pairing holds: sent / held this run. held > 0 = the hold FIRED (a job was due inside
        # the exchange and waited); held=? = a build without the hold.
        bg = {o: _delta(x1.get(o, {}), xch0[sid].get(o, {}), "sent", "held") for o in XCH_BACKGROUND}
        ctx.log("  %s xch background THIS RUN (sent/held): %s" % (tag, " ".join("%s=%s/%s" % (o, bg[o]["sent"], bg[o]["held"])
                                                                               for o in XCH_BACKGROUND)))
        # every pairing airing rides the pairing LADDER: fractions of the radio's own Very Low (txpower.h
        # PAIR_RUNG_8THS = 6,7,5,8 eighths, cycling), printed by the one keyer as E..H (5/8..8/8) per airing, and NEVER
        # a user level (a digit 0-4).
        # A short job (reply, confirm) CONTINUES round the ladder from the radio's own airing count (xch rung0), so it
        # may start on any rung; what must hold is: every airing a rung, and consecutive airings in the cycle's order.
        # The keyer prints a SWEEP digit after a rung above sweep 0 ("F5G5" = 6/8 and 7/8 of sweep 5's window): the
        # ladder climbs one power level per unanswered sweep, to the channel's power, and wraps (txpower.h).
        for owner in ("pair-offer", "pair-reply", "pair-confirm"):
            lv = x1.get(owner, {}).get("levels", "?")
            if lv not in ("?", "-"):
                good, sweeps = ladder_ok(lv)
                ctx.log("  %s %s levels %s -> %s" % (tag, owner, lv, ("OK (the pairing ladder; sweeps %s)" % sweeps)
                                                     if good else "⛔ NOT the pairing ladder (expected FGEH..., a digit = its sweep)"))

    pw_tx = _pwire(I); pw_rx = _pwire(J)
    d_pw = {}
    for tag, sid, after, before in (("TX", I, pw_tx, pw0[I]),
                                    ("RX", J, pw_rx, pw0[J])):
        d = _delta(after, before, "rx", "refused", "badframe", "tx", "txfail")
        d_pw[sid] = d
        st = {k: after.get(k, "?") for k in ("phase", "last", "air", "fail", "sasok", "role")} if after else {}
        ctx.log("  %s pair wire THIS RUN: rx=%s refused=%s badframe=%s tx=%s txfail=%s   state: %s"
                % (tag, d["rx"], d["refused"], d["badframe"], d["tx"], d["txfail"], st))
        # #138: this radio's own timeline of the hybrid half (ms; "-" = never reached) — the answer's wait for the channel
        q = (after or {}).get("pqt")
        ctx.log("  %s pq timeline: %s" % (tag, "frame->whole=%s pake=%s kem=%s finish=%s done->air=%s"
                                          % tuple("-" if q[k] is None else q[k]
                                                  for k in ("frame_whole", "pake", "kem", "finish", "done_air"))
                                          if q else "? (a build without `pair pq last:`)"))
    d_pw_tx = d_pw[I]; d_pw_rx = d_pw[J]

    # ── PASS-3 INSTRUMENT: did the OFFER reach the BURST layer, and did the receiver ever tune?
    # Note: EVERY COUNTER BELOW IS SINCE-BOOT, so every one is reported as a PER-RUN DELTA (R-M1). Raw, an initiator's
    # `rx=1 parked=6 msgs=1 got=5 hdrs=1` can be the PREVIOUS run's joiner reception on the same radio, with no reboot
    # between them (only `tx` moved, 12 -> 17, exactly +5), and read as "the initiator finally caught the reply".
    ct1 = _ctl(J); sf1 = _slotfound(J)
    ct_tx = _ctl(I); sf_tx = _slotfound(I)
    st1 = B.mon(J, "dmr2 stat", read_secs=20) or ""
    st_tx = B.mon(I, "dmr2 stat", read_secs=20) or ""
    EV = re.compile(r"rx-events=(\d+)")

    def _demod(tag, sid, st, sf_after, sf_before):
        # slot-found is SINCE BOOT -> delta. rx-events is RESET AT EVERY rx_run ENTRY, so it covers
        # only the LAST listen and must NOT be differenced. Two scopes, one line.
        d = ("%+d" % (sf_after - sf_before)) if (sf_after is not None and sf_before is not None) else "?"
        ev = EV.search(st)
        # khz: WHICH CHANNEL this radio was actually on. Assumed rather than read, this is a costly recurring error (an
        # MHz-only fault context makes a 150 kHz mismatch invisible). The initiator parking ZERO bursts while the joiner
        # beacons at it is only a receiver question IF they were co-channel.
        kz = re.search(r"khz=(\d+)", st)
        ctx.log("  %s demod   khz=%s   slot-found %s (this run)   rx-events=%s (LAST listen only)"
                % (tag, kz.group(1) if kz else "?", d, ev.group(1) if ev else "?"))
        # WHERE A BURST DIES between the SCT and the park: lc77-bursts = 0x77 bursts the SCT delivered,
        # ok = past stock's guards + the timeslot filter (then routed to the park), slotrej = the timeslot filter's discards.
        # Census of the LAST ARM only (it resets per arm) — a stage label, not a count to difference.
        lc = re.search(r"lc77-bursts=(\d+) ok=(\d+) rej=(\d+) voice-lc=(\d+) slotrej=(\d+) slot=(\d+)", st)
        if lc:
            ctx.log("  %s lc77     bursts=%s ok=%s rej=%s voice-lc=%s slotrej=%s slot=%s (last arm)" % ((tag,) + lc.groups()))

    def _bursts(tag, after, before):
        d = _delta(after, before, "parked", "drop", "trunc", "notours", "msgs", "got", "hdrs")
        ctx.log("  %s burst   parked=%s drop=%s trunc=%s msgs=%s   reasm got=%s hdrs=%s   (this run)"
                % (tag, d["parked"], d["drop"], d["trunc"], d["msgs"], d["got"], d["hdrs"]))
        return d

    _demod("RX", J, st1, sf1, sf0[J]);   d_rx = _bursts("RX", ct1, ct0[J])
    _demod("TX", I, st_tx, sf_tx, sf0[I]); d_tx = _bursts("TX", ct_tx, ct0[I])
    if d_tx["parked"] == 0:
        ctx.log("  ⛔ the INITIATOR parked ZERO bursts this run — its receiver heard nothing at all. "
                "Check `rf pllwd` below: if the entry retune did not lock, it was tuned to nothing.")

    # The retune caller tag (rf.inc.c). Each beacon iteration re-enters DMR, and a DMR entry RETUNES (to the pairing
    # rendezvous while parked). If that retune does not lock, the receiver listens to NOTHING and parks 0 bursts (e.g.
    # +4 faults, last=E-0303 "retune did not lock", on the initiator for 4 beacon iterations, one per entry). `rf
    # pllwd` names the FILE:LINE that asked.
    for tag, sid in (("TX", I), ("RX", J)):
        t = B.mon(sid, "rf pllwd", read_secs=10) or ""
        for ln in t.splitlines():
            ln = ln.strip()
            if "no-lock" in ln or "land" in ln or "checks=" in ln:
                ctx.log("  %s pllwd   %s" % (tag, " ".join(ln.split())[:150]))

    # the REASSEMBLED BYTES themselves (the rxbuf mirror). A pairing OFFER must start with the magic
    # 50 41 ('PA'); if it does, pair_frame_parse should pass — so a mismatch or a length <45 IS the bug.
    mrb = re.search(r"rxbuf\[(\d+)\]:\s*([0-9a-fA-F ]+)", ct1.get("raw", ""))
    if mrb:
        head = " ".join(mrb.group(2).split())
        ctx.log("  RX rxbuf[%s]: %s ...  (pairing magic would be `50 41`)" % (mrb.group(1), head))

    # THE FINISH: wait, bounded, until BOTH wizards are DONE or FAIL. Nothing is answered: the radios decide,
    # and the result is what they say.
    t_end = time.time() + finish
    wz = {}
    while time.time() < t_end:
        wz = {sid: _wiz(sid) for sid in (I, J)}
        if all(w and w["step"] in ("DONE", "FAIL") for w in wz.values()):
            break
        time.sleep(5.0)
    for tag, sid in (("TX", I), ("RX", J)):
        ctx.log("  %s wizard: %s" % (tag, wz.get(sid)))
    _hrf_end(ctx, hrf)
    want = {"ok": ("DONE", "DONE"), "wrongcode": ("FAIL", "FAIL"), "cancel": ("FAIL", "FAIL")}[case]
    ans_ok = True
    for (sid, wstep) in zip((I, J), want):
        w = wz.get(sid)
        if not w or w["step"] != wstep:
            ctx.log("  ⛔ %s wizard ended %s, want %s" % (sid, w and w["step"], wstep)); ans_ok = False
    if case == "wrongcode":
        w = wz.get(I)
        if not w or w["why"] != "MISMATCH" or w["badtag"] < 1:
            ctx.log("  ⛔ the initiator did not refuse the joiner's PROOF (why=%s badtag=%s) — the key confirmation "
                    "is not what stopped it" % (w and w["why"], w and w["badtag"])); ans_ok = False
        else:
            ctx.log("  ✅ the initiator's KEY CONFIRMATION refused the wrong code (why=MISMATCH, badtag=%d)" % w["badtag"])
    if case == "cancel" and wz.get(I) and wz[I]["why"] != "CANCEL":
        ctx.log("  ⛔ the initiator's failure is %s, want CANCEL" % wz[I]["why"]); ans_ok = False
    sm = {sid: _seed(sid) for sid in (I, J)}
    ctx.log("  after the finish: seed TX=%s RX=%s" % (sm[I], sm[J]))
    take_ok = _take_check(ctx, (I, J), take0, mcs0, fm, ccts)   # every exit gives the radio back
    _take_undo(ctx, (I, J), mcs0, fm, ccts)                     # ...and the run puts the bench's settings back
    answer = "confirm" if case == "ok" else case      # the undo checks below are shared with the reject/none cases

    # ── put back what this run changed, then persist and read back
    for sid in (I, J):
        if enc0.get(sid) == "AES":
            e = B.mon(sid, "voice enc on", read_secs=6) or ""
            ctx.log("  %s: encryption restored (was AES before pairing)" % sid)
    # The frequency too: pairing parks both radios on the RENDEZVOUS channel, and `cfg save` persists the LIVE
    # frequency, so a radio would boot on e.g. 440.675 instead of the bench's 440.000. Retune to `base` first, then
    # PROVE the persisted value below.
    # A freshly paired net has FH ARMED (the plan was handed over), so the hop tick re-lands the scheduled channel right
    # after `rf freq` and a save races it (a dwell edge between `rf freq` and `cfg save` persists a hop channel;
    # verify-and-retry alone persists 440100/440075/440025). So: pause hopping (`hop off`: the plan stays; it persists
    # only the FH enable, and `hop on` below restores it) around a per-radio retune+save, read it back and retry up to
    # 3x (each retry logged, so a radio that never settles still FAILS below), then `hop on` again so the net checks
    # below see the net the pairing produced.
    for sid in (I, J):
        B.mon(sid, "hop off", read_secs=6)
    _put_pwr_back(ctx, args)                      # before the save below, or the run's pwr= level is persisted
    freq_ok = True
    for sid in (I, J):
        got = None
        for attempt in range(3):
            B.mon(sid, "rf freq %s" % base, read_secs=6)
            B.mon(sid, "cfg save", read_secs=8)
            mf = re.search(r"FLASH:\s*freq=(\d+)kHz", B.mon(sid, "cfg show", read_secs=8) or "")
            got = mf.group(1) if mf else None
            if got == str(base):
                break
            ctx.log("  %s: persisted freq=%s after save (an FH dwell edge raced the save) — retry %d"
                    % (sid, got, attempt + 1))
        mf = re.search(r"(\d+)", got or "")
        if not mf or mf.group(1) != str(base):
            ctx.log("  ⛔ %s persisted freq=%s kHz, not base %s — the radio would boot off the bench channel"
                    % (sid, mf.group(1) if mf else "?", base))
            freq_ok = False
    # put back the FH enable each radio HAD, not `hop on` for both: assuming a paired net always hops would end every
    # run that started with FH off with it ON.
    for sid in (I, J):
        if take0[sid]["home"][2] == "on":
            B.mon(sid, "hop on", read_secs=6)
    if freq_ok:
        ctx.log("  persisted freq=%s kHz on both (restored from the rendezvous before saving)" % base)
    s1 = {sid: _seed(sid) for sid in (I, J)}
    ctx.log("  after: seed TX=%s RX=%s" % (s1[I], s1[J]))

    # ok: both changed and equal. wrongcode/cancel: NEITHER changed ("nothing was changed" is the claim).
    # one pure verdict; an unread seed is VOID (None == None must never read as "unchanged" -> PASS)
    sv, tx_chg, rx_chg, match = seed_verdict(case, {I: s0[I], J: s0[J]}, {I: sm[I], J: sm[J]})
    if sv == "VOID":
        ctx.log("  ⛔ VOID — a seed was not read (before TX=%s RX=%s, after TX=%s RX=%s): no verdict (R-D6)"
                % (s0[I], s0[J], sm[I], sm[J]))
    ok = sv == "PASS"
    want_live = sm if case == "ok" else s0
    for sid in (I, J):
        if not _same(s1[sid], want_live[sid]):
            ctx.log("  ⛔ %s live seed %s after case=%s, want %s" % (sid, s1[sid], case, want_live[sid])); ans_ok = False
    if ok and ans_ok:
        ctx.log("  case=%s: live key is the %s one on both" % (case, "paired" if case == "ok" else "PREVIOUS"))
    ctx.log("")
    if ok and case != "ok":
        ctx.log("  ⇒ case=%s: neither seed changed (TX %s, RX %s) — nothing was put in use or kept"
                % (case, s1[I], s1[J]))
    elif ok:
        ctx.log("  ⇒ PASS — OTA pairing COMPLETED: both seeds changed (TX %s->%s, RX %s->%s) and MATCH."
                % (s0[I], sm[I], s0[J], sm[J]))
    elif sv == "VOID":
        ctx.log("  ⇒ VOID — a seed was not read: no completion verdict (R-D6)")   # VOID, not FAIL
    elif rx_chg and not tx_chg:
        ctx.log("  ⇒ PARTIAL — RX loaded a new root (seed %s->%s) but TX did NOT: %s"
                % (s0[J], s1[J], partial_why(wz.get(I))))
    else:
        ctx.log("  ⇒ FAIL — no completion (TX changed=%s, RX changed=%s, match=%s). "
                "RX pairing-frame rx=%s THIS RUN." % (tx_chg, rx_chg, match, d_pw_rx["rx"]))
    # Note: DELTAS, not the since-boot totals: `relayed=5` for one run's offers is a fact; `relayed=20`
    # because the radio has not rebooted in four runs is not, and the run index would record it.
    # an unread counter is recorded as None (unknown), never as 0 (a measured "nothing")
    ctx.record(kind="pairota", relayed=(d_pw_tx["tx"] if d_pw_tx["tx"] != "?" else None),
               sub_frames=(d_pw_rx["rx"] if d_pw_rx["rx"] != "?" else None),
               rx_answered=(None if d_pw_rx["rx"] == "?" else d_pw_rx["rx"] > 0))

    # ══ THE REST OF THE NET: rendezvous, park, plan convergence, persistence ══════════════
    ctx.log("")
    ctx.log("-- did pairing settle the WHOLE net, or only the seed? --")
    net_ok = True; net_void = False   # an unread post-reboot check is VOID, not FAIL

    # (a) RENDEZVOUS — both radios must have announced the SAME date-derived channel, and it must
    #     match what this recipe computes INDEPENDENTLY. Re-using the radio's own answer would only
    #     ever agree with itself.
    if case != "ok":
        # a failed pairing: the net must be as it was STORED, and stay so across a reboot.
        return _check_undone(ctx, answer, persist, s0, stored0, role0) if (ok and ans_ok and freq_ok and take_ok) else 1
    rv_tx = RV_RE.search(a or ""); rv_rx = RV_RE.search(j or "")
    rvs = sorted({int(m.group(1)) for m in (rv_tx, rv_rx) if m})
    want_rv = int(chan)                    # the pairing channel this run SET (not the radios' own answer)
    if panel:
        ctx.log("  rendezvous: not read on the PANEL path (the radio prints it asynchronously); the park check below "
                "still proves both radios parked")
    elif not rvs:
        ctx.log("  rendezvous: NOT ANNOUNCED by either radio — the park/tune never ran."); net_ok = False
    elif len(rvs) > 1:
        ctx.log("  ⛔ rendezvous DISAGREES between radios: %s kHz" % rvs); net_ok = False
    elif want_rv is not None and rvs[0] != want_rv:
        ctx.log("  ⛔ rendezvous %d kHz != %d, the pairing channel this run set — the radios agree with each other "
                "but not with the operator's channel." % (rvs[0], want_rv)); net_ok = False
    else:
        ctx.log("  rendezvous: %d kHz on both (= the pairing channel this run set)" % rvs[0])

    # (b) THE PARK — did pairing actually stop the hopping?
    for tag, sid, name in (("TX", I, "initiator"), ("RX", J, "joiner")):
        txt = B.mon(sid, "pair", read_secs=6) or ""
        # #165: kept whole, read once (R-M2) — the pairing's own receive log is in it, held since the wizard ended: the one
        # record of what reached this radio's transport. Without it a miss could not say "never arrived" from "not placed".
        open(ctx.artifact("pair_%s.txt" % name), "w").write(txt)
        rl = rxlog_line(txt)
        ctx.log("  %s rx log: %s   (whole reply: pair_%s.txt)"
                % (tag, rl or "NOT IN THE REPLY (a build without the pairing's receive log, or a lost read)", name))
        mp = PARKED_RE.search(txt)
        ctx.log("  %s parked=%s" % (tag, mp.group(1) if mp else "(not reported)"))
        if not mp or int(mp.group(1)) == 0:
            ctx.log("    ⛔ %s never parked — it could hop away mid-exchange." % tag); net_ok = False

    if taped:                                  # saved whatever the outcome: the failed pairing is the one it is for
        C.save_rx_tape(ctx, "joiner_tape.txt", "joiner (sct tape rxbad)", sid=J)

    # THE HANDOVER RUNS UNDER STOCK'S ARQ: advert then chunks, individually to the joiner, each
    # ACKed or resent every 7.5 s (5 attempts). It is still in flight when pairing completes, so WAIT for the
    # initiator's ARQ slot and queue to drain (bounded) before judging convergence, and report what it took.
    if arq0 is not None:
        t_end = time.time() + 90.0; arq1 = arq0; qn = "?"
        while time.time() < t_end:
            txt = B.mon(I, "ctl", read_secs=10) or ""
            a1 = _CX._arq(txt)
            if a1 is None: time.sleep(3.0); continue      # mid-over: an unparseable poll is not "done"
            arq1 = a1; mq = re.search(r"\bq=(\d+)", txt); qn = int(mq.group(1)) if mq else 0
            if a1["pending"] == 0 and qn == 0: break
            time.sleep(3.0)
        mqf = re.search(r"qfull=(\d+)", txt or "")
        ctx.log("  handover ARQ (TX): sent=%+d acked=%+d resends=%+d failed=%+d  still-pending=%s queued=%s qfull=%s"
                % (arq1["sent"] - arq0["sent"], arq1["acked"] - arq0["acked"], arq1["resends"] - arq0["resends"],
                   arq1["failed"] - arq0["failed"], arq1["pending"], qn, mqf.group(1) if mqf else "?"))
    else:
        ctx.log("  handover ARQ: `ctl` prints no arq: line — a build without ARQ")
    # BOTH SIDES OF THE HANDOVER, captured NOW, before the persistence reboot below wipes every since-boot counter
    # (and with it a failed run's evidence). An advert that was ACKed but never reached the plan layer is either (a)
    # refused at the trust boundary AFTER the L2 ACK (auth: ok/reject/noseed) or (b) an ACK credited to the wrong
    # message (sender: resp rx vs acked).
    c1s = {}
    for tag, sid, c0 in (("TX", I, tct0), ("RX", J, rct0)):
        c1 = B.mon(sid, "ctl", read_secs=10) or ""
        c1s[tag] = c1
        ctx.log("  %s handover counters: %s" % (tag, _ctl_delta(c0, c1)))
        # every data over this radio keyed, as code/APC/type (the last 24): which message aired at which power (4-block
        # airings 20-40 dB above the ladder offers on the HackRF are time sync, 0x40/0x41 up to Turbo; the plan
        # advert/chunk key on the ladder)
        mk = re.search(r"last data key:[^\n]*", c1)
        ctx.log("  %s data keys: %s" % (tag, " ".join(mk.group(0).split())[:600] if mk else "<no `last data key` line>"))
    # a CMAC-REFUSED message on the joiner: log its bytes beside the advert the initiator signed, and diff.
    ra0 = re.search(r"\(auth=(\d+)", rct0 or ""); ra1 = re.search(r"\(auth=(\d+)", c1s["RX"])
    if ra0 and ra1 and int(ra1.group(1)) > int(ra0.group(1)):
        rj = re.search(r"rejbuf\[(\d+)\] (?:want|k)=(\d+) (?:seen=0x|par=)([0-9a-fA-F]+):([0-9a-fA-F ]*)", c1s["RX"])   # v1 | v2
        tb = re.search(r"txbuf\[(\d+)\]:([0-9a-fA-F ]*)", c1s["TX"])
        ctx.log("  ⛔ RX refused a message on the CMAC this run:")
        ctx.log("     RX rejbuf[%s] want=%s seen=0x%s: %s" % ((rj.groups()[:3] + (" ".join(rj.group(4).split()),)) if rj else ("?",) * 4))
        ctx.log("     TX txbuf [%s] (the advert it signed): %s" % ((tb.group(1), " ".join(tb.group(2).split())) if tb else ("?", "?")))
        if rj and tb:
            a = rj.group(4).split(); b = tb.group(2).split()
            diff = [i for i in range(min(len(a), len(b))) if a[i].lower() != b[i].lower()]
            ctx.log("     byte diff over the %d signed bytes: %s" % (len(b), ("positions %s (10-B block %s)" % (diff, sorted({i // 10 for i in diff}))) if diff else "NONE — identical bytes (then it is the key or the length, not corruption)"))

    # (c) CONVERGENCE — the joiner must have adopted the initiator's plan.
    p1t, p1r = _plan(I), _plan(J)
    for tag, a, b in (("TX", p1t, p0t), ("RX", p1r, p0r)):
        if a and b and "chunk_rx" in a and "chunk_rx" in b:
            ctx.log("  %s plan sync THIS RUN: adv tx=%+d/rx=%+d  chunk tx=%+d/rx=%+d  "
                    "applied=%+d rejected=%+d   (chunk rx=0 => the push never ARRIVED; rx>0 with "
                    "applied=0 => it arrived and was not APPLIED)"
                    % (tag, a["adv_tx"] - b["adv_tx"], a["adv_rx"] - b["adv_rx"],
                       a["chunk_tx"] - b["chunk_tx"], a["chunk_rx"] - b["chunk_rx"],
                       a["applied"] - b["applied"], a["rejected"] - b["rejected"]))
    ctx.log("  plan after:  TX %s" % (p1t["raw"] if p1t else "(no answer)"))
    ctx.log("               RX %s" % (p1r["raw"] if p1r else "(no answer)"))
    if not (p1t and p1r):
        ctx.log("  ⛔ a radio did not report its plan — no convergence verdict."); net_ok = False
    else:
        if p1t["n"] != p1r["n"] or p1t["ver"] != p1r["ver"]:
            ctx.log("  ⛔ plans did NOT converge: TX v%s N=%d vs RX v%s N=%d — this is the exact "
                    "silent split that cost a day." % (p1t["ver"], p1t["n"], p1r["ver"], p1r["n"]))
            net_ok = False
        else:
            ctx.log("  plans CONVERGED: both v%s, hopset N=%d" % (p1t["ver"], p1t["n"]))
        # ...ON THE RADIOS' OWN PLAN: the ranges both radios now hop (and the pairing saved) must be the initiator's
        # STORED ones from before the run. Anything else means the net was changed, and is said loudly.
        if not (p1t.get("ranges") == p1r.get("ranges") == stored0[I]["ranges"]):
            ctx.log("  ⛔ the pairing left a plan that is NOT the initiator's stored one (%s): the OPERATOR'S NET WAS CHANGED on "
                    "both radios — give it back with the master's `plan clear ; plan add ...` + `plan push` (a paired master's "
                    "edit is a draft that Send to Net saves, #111)" % _pshort(stored0[I])); net_ok = False
        else:
            ctx.log("  the converged plan IS the initiator's stored one (%d range(s)) — the operator's net is unchanged"
                    % len(p1t["ranges"]))
        if not p1t["master"]:
            ctx.log("  ⛔ the INITIATOR is not master — the operator's rule is initiator-wins."); net_ok = False
        if p1t["handover"] < 1:
            ctx.log("  ⛔ TX pair-handover=%d — the handover never ran." % p1t["handover"]); net_ok = False
        else:
            ctx.log("  initiator is MASTER and reports pair-handover=%d" % p1t["handover"])

    # (d) PERSISTENCE. A plan that converges and then forgets at the next power-on is not converged; and if only ONE
    #     side saved, mastership lands on the radio that was told to follow.
    if persist and net_ok:
        ctx.log("  rebooting both to prove the plan SURVIVES (operator: must retain state)...")
        import _common as C
        for sid in (I, J):               # the ONE reboot (a bare reset + sleep has no port wait and loses the
            C.reboot(sid, ctx, keep_fh=True)   # run's time-sync pause + APC cap)
        p2t, p2r = _plan(I), _plan(J)
        if not (p2t and p2r):
            # an UNREAD plan is not a plan that did not survive: VOID, not FAIL (R-D6)
            ctx.log("  ⛔ a radio's plan was not read after the reboot — persistence UNVERIFIED (VOID)."); net_void = True
        elif (p2t["ver"] != p1t["ver"] or p2r["ver"] != p1t["ver"] or p2t["n"] != p1t["n"] or p2r["n"] != p1t["n"]
              or not (p2t["ranges"] == p2r["ranges"] == stored0[I]["ranges"])):   # what survived is the radios' own plan
            ctx.log("  ⛔ the plan did NOT survive the reboot: TX v%s N=%d, RX v%s N=%d (was v%s N=%d)"
                    % (p2t["ver"], p2t["n"], p2r["ver"], p2r["n"], p1t["ver"], p1t["n"])); net_ok = False
        else:
            ctx.log("  plan SURVIVED the reboot on both: v%s N=%d" % (p2t["ver"], p2t["n"]))
        # the CONFIRMED key survives too (it persists only if something saves it)
        for sid in (I, J):
            sb = _seed(sid)
            if sb is None:
                ctx.log("  ⛔ %s seed not read after the reboot — UNVERIFIED (VOID)" % sid); net_void = True
            elif not _same(sb, sm[sid]):
                ctx.log("  ⛔ %s seed after reboot %s, want the paired %s" % (sid, sb, sm[sid])); net_ok = False
            else:
                ctx.log("  %s confirmed key SURVIVED the reboot (%s), role %s" % (sid, sb, _role(sid)))
    elif persist:
        ctx.log("  persistence NOT checked — an earlier net check already failed.")

    ctx.log("")
    ctx.log("  ⇒ net: %s" % ("FAIL — see the ⛔ lines above." if not net_ok else
                             "VOID — the reboot check was not read (no verdict, R-D6)" if net_void else
                             "PASS — pairing settled the seed AND the channel list."))
    return 0 if (ok and net_ok and not net_void and freq_ok and ans_ok and take_ok) else 1   # freq; the take-over


def partial_why(w):
    """WHY the initiator kept its old root while the joiner took the new one, from the initiator's OWN wizard, not
    assumed: "the initiator did not catch a REPLY" is wrong for an initiator that HAD the reply, sent 6 CONFIRMs and
    failed at the plan step."""
    if not w:
        return "the initiator's wizard was not read — no cause (R-D6)."
    if w.get("step") == "FAIL" and w.get("why") == "PLAN":
        return ("the initiator HAD the reply and confirmed, then failed at the PLAN step (wizard FAIL PLAN): its hop-plan "
                "handover exhausted the ARQ (5 tries, 7.5 s apart) without a valid ACK — see `handover ARQ (TX)` and "
                "the handover counters (rej_air = an ACK the SCT flagged). The joiner adopted the plan: a SPLIT pair.")
    if w.get("step") == "FAIL" and w.get("why") == "NOPEER":
        return ("the beacon aired offers and the joiner replied, but the initiator did not catch a REPLY in its warm "
                "listen windows (wizard FAIL NOPEER). Re-run, lengthen the beacon, or check the joiner stayed in "
                "`dmr2 rx data` the whole time.")
    return "initiator wizard step=%s why=%s." % (w.get("step"), w.get("why"))


def _re_split_kv(line):
    """selftest helper: a line -> [(text up to and incl. 'key=', its int value or None for the trailing text)]."""
    out, pos = [], 0
    for m in re.finditer(r"((?<![\w-])[A-Za-z][\w-]*=)(\d+)", line):
        out.append((line[pos:m.end(1)], int(m.group(2)))); pos = m.end(2)
    out.append((line[pos:], None))
    return out


def _kv_deltas(line):
    """selftest helper: the delta _selftest gives each key of `line` (first occurrence: +100+index)."""
    d = {}
    for i, (t, v) in enumerate(_re_split_kv(line)):
        if v is not None:
            d.setdefault(t.split()[-1].rstrip("=").split(":")[-1], 100 + i)
    return d


def _selftest():
    """seed_verdict + _same on the cases an inline compare gets wrong (unread seeds)."""
    ok = True
    a, b = "TX", "RX"
    for case, s0, sm, want in (("ok", {a: "1", b: "2"}, {a: "3", b: "3"}, "PASS"),
                               ("ok", {a: "1", b: "2"}, {a: "3", b: "4"}, "FAIL"),
                               ("ok", {a: "1", b: "2"}, {a: "1", b: "2"}, "FAIL"),
                               ("wrongcode", {a: "1", b: "2"}, {a: "1", b: "2"}, "PASS"),
                               ("wrongcode", {a: "1", b: "2"}, {a: "1", b: "5"}, "FAIL"),
                               ("cancel", {a: None, b: "2"}, {a: None, b: "2"}, "VOID"),     # the None == None pass
                               ("wrongcode", {a: "1", b: "2"}, {a: "1", b: None}, "VOID"),
                               ("ok", {a: "1", b: None}, {a: "3", b: "3"}, "VOID")):
        got = seed_verdict(case, s0, sm)[0]
        if got != want:
            print("  seed_verdict(%s, %s, %s) = %s, want %s" % (case, s0, sm, got, want)); ok = False
    ok &= seed_verdict("ok", {b: "2", a: "1"}, {b: "2", a: "3"}) == ("FAIL", False, True, False)   # order = (I, J)
    ok &= _same("a", "a") and not _same(None, None) and not _same("a", None) and not _same("a", "b")
    # chan_given_back: home restored (both FH states) passes; left on the pairing channel, a stored rendezvous, FH
    # flipped either way, or an unread side fails; a different LIVE hop channel with FH armed is NOT a failure.
    for h0, h1, want in ((("440000", "440000", "off"), ("440000", "440000", "off"), True),
                         (("440000", "440000", "on"),  ("440050", "440000", "on"),  True),    # armed: live = a hop channel
                         (("440000", "440000", "off"), ("441500", "440000", "off"), False),   # left on the pairing channel
                         (("440000", "440000", "off"), ("440000", "441500", "off"), False),   # the rendezvous was STORED
                         (("440000", "440000", "off"), ("440000", "440000", "on"),  False),   # FH turned on
                         (("440000", "440000", "on"),  ("440000", "440000", "off"), False),   # FH lost
                         (("440000", "440000", "off"), None, False), (None, ("440000", "440000", "off"), False)):
        if chan_given_back(h0, h1) != want:
            print("  chan_given_back(%s, %s) != %s" % (h0, h1, want)); ok = False
    # open_wizard finds Pair Radios by its help text, wherever the row sits, and refuses a menu that has none.
    # A fake panel: the Security rows in a given order, the help pane = the selected row's help, OK on Pair Radios opens it.
    def _panel(rows, opens=True):
        st = {"sel": None, "view": "none (tree)"}
        def keys(_sid, ks):
            for k in ks:
                if k == "3": st["sel"] = 0
                elif k == "DOWN" and st["sel"] is not None: st["sel"] = (st["sel"] + 1) % len(rows)
                elif k == "GREEN" and st["sel"] is not None and rows[st["sel"]][0] == "Pair Radios" and opens: st["view"] = "pair"
        def text():
            if st["sel"] is None: return "  view: none (tree) (menu closed)\n"
            # the glass as `display text` prints it: the panel cells FOLDED to upper case (the LCD font), the dump's own lines not
            return "|%s|\n|%s|\n  view: %s\n" % (rows[st["sel"]][0].upper(), rows[st["sel"]][1][:26].upper(), st["view"])
        return keys, text, st
    sec = [("Digi Encrypt", "AES-256 voice. Both radios"), ("Clear RX", "Encryption off: Stock lets"),
           ("Hop Conceal", "Burst FH: a frame a hop"), ("Garble Mute", "Mutes a call whose decrypt"),   # the row
           ("Pair Radios", "Pair this radio with"), ("Paired List", "Every paired radio: here")]
    pr = [r for r in sec if r[0] == "Pair Radios"]                 # B2: by NAME — a new Security row moved every index
    rest = [r for r in sec if r[0] != "Pair Radios"]
    for rows, want in ((sec, None),                                              # its place now (5th)
                       ([r for r in sec if r[0] not in ("Hop Conceal", "Garble Mute")], None),   # 3rd (an older menu)
                       (pr + rest, None),                                        # 1st
                       (pr + [("Wipe Keys", "ERASES keys + menu settings")], None),   # the Security page with Wipe Keys
                       (rest, "no row")):
        k, t, _st = _panel(rows)
        got = open_wizard("x", _keys_fn=k, _text=t)
        if (want is None) != (got is None) or (want and want not in (got or "")):
            print("  open_wizard on %s -> %r, want %r" % ([r[0] for r in rows], got, want)); ok = False
    k, t, _st = _panel(sec, opens=False)                     # the row is found but OK does not open it -> said, not assumed
    if "did not open" not in (open_wizard("x", _keys_fn=k, _text=t) or ""):
        print("  open_wizard: an OK that does not open the wizard must be reported"); ok = False
    # FAULT: the older blind path (GREEN 3 DOWN DOWN GREEN) on the current order lands on Hop Conceal — the panel says so
    k, t, st = _panel(sec); k("x", ("GREEN", "3") + ("DOWN",) * 2 + ("GREEN",))
    ok &= st["view"] != "pair"
    src = open(os.path.abspath(__file__)).read()
    ok &= src.count('"3", "DOWN", ' + '"DOWN", "GREEN"') == 0          # the blind path must not come back (spelled split)
    ok &= src.count("if s1[sid] " + "!= want_live[sid]") == 0 and src.count("r " + "!= role0[sid]") == 0   # spelled split: not self-matching
    # pwr=: the reply must name the level asked for (a refused / wrong level is NOT RUN)
    ok &= pwr_set_ok("TX power level=high -> APC=102 (bench cap 0xff)", "high") and not pwr_set_ok("TX power level=low -> APC=68", "high")
    ok &= not pwr_set_ok("usage: rf pwr [vlow|low|mid|high|turbo]", "high") and not pwr_set_ok("", "high")
    # the run-start power is put back before the save, per radio, and a radio that does not confirm fails the step
    class _L:
        def __init__(self): self.lines = []
        def log(self, m): self.lines.append(m)
    sent = []
    def _m(sid, cmd, read_secs=0): sent.append((sid, cmd)); return "TX power level=%s -> APC=1" % cmd.split()[-1] if sid != "bad" else "?"
    lg = _L()
    ok &= _put_pwr_back(lg, {"_pwr0": {"a": "low", "b": "mid"}}, _m) and sent == [("a", "rf pwr low"), ("b", "rf pwr mid")]
    ok &= not _put_pwr_back(lg, {"_pwr0": {"bad": "low"}}, _m) and _put_pwr_back(lg, {}, _m)
    i_call = src.find("    _put_pwr_back(" + "ctx, args)")           # the put-back call, spelled split (not self-matching)
    i_save = src.find('B.mon(sid, "cfg ' + 'save", read_secs=8)')     # the run's persisting save
    ok &= 0 < i_call < i_save
    # parse_xch reads EVERY owner, and "ping" does not take the "ping-reply" line (the \b fault: its counters overwrite ping's)
    px = parse_xch("ctl xch:\n  pair-offer sent=4 txfail=0 deferred=1 held=0 levels=FG\n  ping sent=1 held=3 levels=0\n"
                   "  ping-reply sent=2 held=0 levels=-\n  time-req sent=0 held=12 levels=-\n  pair-confirm sent=6 held=0 levels=F2G2\n")
    ok &= sorted(px) == ["pair-confirm", "pair-offer", "ping", "ping-reply", "time-req"]
    ok &= px["ping"]["held"] == 3 and px["ping"]["sent"] == 1 and px["ping-reply"]["sent"] == 2 and px["time-req"]["held"] == 12
    ok &= px["pair-confirm"]["levels"] == "F2G2" and px["pair-offer"]["deferred"] == 1 and parse_xch(None) == {}
    # the handover counters carry len= (a length reject: blocks lost / byte 8 hit), apart from air= and from rxlen-style fields
    c0 = "ctl: last paylen=40 rx ok=8 reject=3 (auth=0 air=1 len=2 replay=0 self=0) noseed=0 msgs=5 hdrs=8"   # paylen= is the decoy
    c1 = "ctl: last paylen=48 rx ok=8 reject=6 (auth=0 air=2 len=4 replay=0 self=0) noseed=0 msgs=7 hdrs=12"
    dl = _ctl_delta(c0, c1)
    ok &= "rej_len=+2" in dl and "rej_air=+1" in dl and "reject=+3" in dl
    # transport v2's `ctl` (#146, ctl_msg.inc.c): every v2 key reads its own field; the retired v1 keys read "?" (rej_air
    # must not take another line's air=, the decoy below), never a number
    v0 = ("ctl: rx ok=3 reject=1 (auth=1 len=0 replay=0 self=0 twin=0) dup=0 noseed=0 lastT=4\n  burst: parked=40 drop=0 "
          "trunc=0 notours=2 msgs=6\n  rows: ok=50 bad=4 dup=7 stray=1 tail=6 | msgs: done=6 rebuilt=2 fail=0 lost=1 | "
          "hdrs=9 retry=3 oldver=0 held=0/0 hdrflag=0 | shelf: rows=12 back=1 put=2 late=4\n  tx: lead-air=5 msgs=6 "
          "rx-held=40 burst-held=30 ack-held=3 sct-rdy43=9\n")
    v1 = v0.replace("ok=50 bad=4", "ok=61 bad=9").replace("rebuilt=2 fail=0 lost=1", "rebuilt=5 fail=1 lost=3") \
           .replace("hdrs=9 retry=3 oldver=0", "hdrs=14 retry=7 oldver=2").replace("lead-air=5", "lead-air=8") \
           .replace("rows=12 back=1 put=2 late=4", "rows=19 back=4 put=6 late=9") \
           .replace("rx-held=40 burst-held=30 ack-held=3", "rx-held=47 burst-held=36 ack-held=5")
    dv = dict(x.split("=") for x in _ctl_delta(v0, v1).split())
    wantv = {"rows_ok": "+11", "rows_bad": "+5", "rebuilt": "+3", "dec_fail": "+1", "dec_lost": "+2", "hdr_retry": "+4",
             "oldver": "+2", "hdrs": "+5", "rej_air": "?", "badhdr": "?",
             "shelf_rows": "+7", "shelf_back": "+3", "shelf_put": "+4", "rows_late": "+5", "ack_held": "+2"}
    for k, w in wantv.items():
        if dv.get(k) != w:
            print("  _ctl_delta (v2) %s = %s, want %s" % (k, dv.get(k), w)); ok = False
    # the arq/resp keys on the FIRMWARE'S OWN line (ctlrx._fw_arq_line builds it from ctl_msg.inc.c), with the decoy
    # that can fool resp_other (`sct-in43-other=` on the line before). Every key must read its own field, by name.
    ok &= "PLAN step" in partial_why({"step": "FAIL", "why": "PLAN"}) and "NOPEER" in partial_why({"step": "FAIL", "why": "NOPEER"})
    ok &= "not read" in partial_why(None) and "did not catch" not in partial_why({"step": "FAIL", "why": "PLAN"})
    import ctlrx as _CX
    fl, fv = _CX._fw_arq_line()
    pre = "  tx: msgs=1 sct-rdy43=52 sct-in43-other=900\n"
    b0 = pre + fl
    b1 = pre.replace("=900", "=950") + "".join(  # every numeric field +k so each key has a distinct, known delta
        (t + str(int(v) + 100 + i)) if v is not None else t
        for i, (t, v) in enumerate(_re_split_kv(fl)))
    dd = dict(x.split("=") for x in _ctl_delta(b0, b1).split())
    want = {"resp_due": "due", "resp_tx": "tx", "resp_rx": "rx", "resp_notours": "notours", "resp_other": "other",
            "arq_acked": "acked", "ack_withheld": "withheld", "beacon_quieted": "quieted"}
    deltas = _kv_deltas(fl)
    for k, f in want.items():
        if dd.get(k) != "%+d" % deltas[f]:
            print("  _ctl_delta %s = %s, want %+d (field %s=)" % (k, dd.get(k), deltas[f], f)); ok = False
    # pq_timeline (#138): every span, a "-" for a step never reached, and None from an older build's `pair`
    got = pq_timeline("pair pq: armed=0 trailer-bad=0\npair pq last: frame->whole=13540ms pake=2790ms kem=41ms finish=187ms done->air=15012ms\n")
    if got != dict(frame_whole=13540, pake=2790, kem=41, finish=187, done_air=15012):
        print("  pq_timeline (all reached) = %s" % got); ok = False
    got = pq_timeline("pair pq last: frame->whole=-  pake=- kem=- finish=- done->air=-\n")
    if got != dict(frame_whole=None, pake=None, kem=None, finish=None, done_air=None):
        print("  pq_timeline (none reached) = %s" % got); ok = False
    got = pq_timeline("pair pq last: frame->whole=9283ms kem=423ms finish=2804ms done->air=161ms\n")   # 7da157bd's line
    if got != dict(frame_whole=9283, pake=None, kem=423, finish=2804, done_air=161):
        print("  pq_timeline (7da157bd, no pake=) = %s" % got); ok = False
    if pq_timeline("pair pq: armed=0 trailer-bad=0 kem-bad=0 arena-refused=0\n") is not None:
        print("  pq_timeline read a timeline from a build without one"); ok = False
    # the ladder check reads the sweep digit, and still refuses a user level or a broken cycle
    ok &= ladder_ok("FGEH") == (True, [0, 0, 0, 0]) and ladder_ok("F5G5") == (True, [5, 5]) and ladder_ok("H1F2") == (True, [1, 2])
    ok &= ladder_ok("01")[0] is False and ladder_ok("FE")[0] is False and ladder_ok("F5E5")[0] is False and ladder_ok("F9")[0] is False
    # _plan reads the current plan line (and the older one), with its RANGES; the stub is the console.
    st1 = ("plan v8.1  ch 17 base  slave T8  ranges=2  hopset N=3520  VALID\n"
           "  [0] ON  400000..479960 kHz  @40000 Hz  x2000  UHF\n  [1] off 136000..173975 kHz  @25000 Hz  x1520  VHF\n"
           "  digest=0011223344556677  (must MATCH on every radio in the net)\n  pair-handover=2\n")
    keep_mon = B.mon
    try:
        for text, want in ((st1, ("8.1", False, 3520, 2)),
                           ("plan v55.3  ch 9 own  MASTER T55  ranges=1  hopset N=2000  VALID\n", ("55.3", True, 2000, 0)),
                           ("plan v2.0  slave  ranges=1  hopset N=6  VALID\n", ("2.0", False, 6, 0))):   # an older firmware's line
            B.mon = lambda sid, cmd, read_secs=12, idle_gap=None, _t=text: _t
            p = _plan("X")
            got = (p["ver"], p["master"], p["n"], len(p["ranges"])) if p else None
            if got != want:
                print("  _plan(%r) = %s, want %s" % (text.split("\n")[0], got, want)); ok = False
        B.mon = lambda sid, cmd, read_secs=12, idle_gap=None: st1
        p = _plan("X")
        if not (p and p["ranges"] == (("ON", "400000", "479960", "40000", "2000"), ("off", "136000", "173975", "25000", "1520"))):
            print("  _plan ranges = %s" % (p["ranges"] if p else "(no plan read)")); ok = False
    finally:
        B.mon = keep_mon
    # net_refusal: only a case=ok run between two radios storing the SAME, non-empty plan may pair
    u = ("ON", "400000", "479960", "40000", "2000"); v = ("ON", "136000", "173975", "25000", "1520")
    P = lambda n, r: dict(ver="8.1", n=n, ranges=r, master=False, handover=0)
    for case, si, sj, refused in (("ok", P(2000, (u,)), P(2000, (u,)), False),
                                  ("ok", P(2000, (u,)), P(3520, (u, v)), True),     # different nets: J's would be replaced
                                  ("ok", P(6, (("ON", "440000", "440125", "25000", "6"),)), P(2000, (u,)), True),
                                  ("ok", P(0, ()), P(0, ()), True),                 # nothing stored: an EMPTY plan saved on J
                                  ("ok", None, P(2000, (u,)), True), ("ok", P(2000, (u,)), None, True),
                                  ("wrongcode", P(2000, (u,)), P(3520, (u, v)), False), ("cancel", None, None, False)):
        if (net_refusal(case, si, sj) is not None) != refused:
            print("  net_refusal(%s, %s, %s) refused=%s, want %s" % (case, _pshort(si), _pshort(sj), not refused, refused)); ok = False
    # mismatch_plans: the INITIATOR's plan is never written (benchctl's own FH-write classifier) and the joiner's test plan
    # differs in size. R-C3: the check must REJECT the old behaviour (both written) and a same-size joiner plan.
    def _mm_ok(fn):
        for n in (2000, 8, 6, 3520):
            ci, cj = fn(P(n, (u,)))
            hr = [c for c in cj if c.split()[:2] == ["hop", "range"]]
            if any(B.is_fh_write(c) for c in ci) or "plan load stored" not in ci:
                return False
            if len(hr) != 1 or int(hr[0].split()[-1]) == n:
                return False
        return True
    if not _mm_ok(mismatch_plans):
        print("  mismatch_plans writes the initiator's plan, or gives the joiner none / one of the same size"); ok = False
    if _mm_ok(lambda si: (["hop range 440000 25000 6"], ["hop range 440000 25000 8"])):      # both written: refused
        print("  SELFTEST BROKEN: _mm_ok passed the 11-13 behaviour (the initiator's plan written)"); ok = False
    if _mm_ok(lambda si: (["plan load stored"], ["hop range 440000 25000 %d" % si["n"]])):   # no real mismatch
        print("  SELFTEST BROKEN: _mm_ok passed a same-size joiner plan"); ok = False
    # the HackRF capture recorded at all (2026-12-07: no HackRF on the lab, an empty file read as "0 data lines")
    if hrf_recorded(0, 150, 4000000) or not hrf_recorded(2 * 150 * 4000000, 150, 4000000) or hrf_recorded(1000, 150, 4000000):
        print("  hrf_recorded: an empty or near-empty capture must be refused, a full one accepted"); ok = False
    # rxlog_line (#165): the pairing's receive log summed over its OVER lines only; a reply without a log is None.
    # R-C3/R-C5: a summary reading " hdr=" anywhere (here `ctl bulk`'s real line), skipping the over still open, or
    # dropping the messages must FAIL _rl_ok — the first two are mutants below; the third was injected by hand.
    RL = ("pair wire: rx=1 refused=0 badframe=0 tx=4 txfail=0 dup=0 phase=IDLE last=ACCEPT fail=0\r\n"
          "  rows: ok=63 bad=1 dup=0 stray=56 tail=0 | msgs: done=11 | hdrs=11 retry=0\r\n"
          "bulk rx: armed=2 hdr=3 hdrflag=0 hdrbad=0 parked=197 dup=489 crcbad=8 tail=0 moved=0 lone=0 conflict=0 "
          "flag=0 span_ms=13600\r\n"                     # ctl_bulk.inc.c ctlb_bulk_show, as printed: the " hdr=" decoy
          "  -12.30 rx OFFER s=1a r=00 step=1 TAKE aux=0\r\n"
          "rx log: 5 entries, held (a pairing ended)\r\n"
          "  -40.12 OVER 15.80s lc=2 slot=3 hdr=1 blk=12 bulk=230 flag=0 drop=0 cc=0 cl=0\r\n"
          "  -38.40 MSG type=50 len=63 src=9c rows=8 par=1 -> pair hdr+0.32s\r\n"
          "  -30.00 LOST got=3/8 src=d2 seen=0007\r\n"
          "  -20.00 TX 1.53s type=50 bursts=12/12 key=40ms unkey=16ms rearm=32ms\r\n"
          "  -9.10 MSG type=40 len=38 src=d2 rows=5 par=0 -> refused hdr+0.20s\r\n"
          "  -1.20 (open) OVER 0.64s lc=1 slot=1 hdr=1 blk=4 bulk=0 flag=0 drop=0 cc=0 cl=0\r\n")
    RL_WANT = "5 recorded (held) — listed: overs 2 (hdr 2, blk 16, bulk 230), lost 1, own TX 1, messages 50:pair 40:refused"

    def _rl_ok(fn):
        return fn(RL) == RL_WANT and fn("pair wire: rx=0 tx=0\r\n") is None and fn("") is None
    if not _rl_ok(rxlog_line):
        print("  rxlog_line(%r) = %r, want %r" % ("...", rxlog_line(RL), RL_WANT)); ok = False
    def _rl_anywhere(t):                   # mutant: sums hdr=/blk=/bulk= from every line, not the overs alone
        import joinota as JO
        r = JO.parse_rxlog(t)
        if r is None:
            return None
        g = lambda k: sum(int(v) for v in re.findall(r" %s=(\d+)" % k, t))
        return ("%d recorded (%s) — listed: overs %d (hdr %d, blk %d, bulk %d), lost %d, own TX %d, messages %s"
                % (r["n"], r["state"], r["over"], g("hdr"), g("blk"), g("bulk"), r["lost"], r["tx"],
                   " ".join("%02x:%s" % m for m in r["msgs"]) or "none"))
    def _rl_no_open(t):                    # mutant: the over still being received is not counted
        return rxlog_line(re.sub(r"\(open\) OVER .*", "", t))
    for mut, what in ((_rl_anywhere, "sums hdr=/blk= outside the overs"), (_rl_no_open, "drops the open over")):
        if _rl_ok(mut):
            print("  SELFTEST BROKEN: _rl_ok passed a summary that %s" % what); ok = False
    # tape=1 (#165): the arm verdict is the firmware's own ARMED-ON-BAD-RECEIVE line — not another trigger's ARMED-ON-…,
    # not the echoed command, not an old build's "usage". R-C3/R-C5: a bare "ARMED" substring check must FAIL these.
    import _common as C
    TAPE_OK = "> sct tape rxbad\r\ntape ARMED-ON-BAD-RECEIVE (wrap; freezes 512 bytes after the next over ...)\r\n"
    TAPE_NO = ("> sct tape rxbad\r\ntape ARMED-ON-FAULT (wrap; freezes 512 bytes after the first SCT-class fault)\r\n",
               "> sct tape rxbad\r\nusage: sct tape on|off|stat|dump|key|fault|unkey\r\n", "", None)
    def _tape_ok(fn):
        return fn(TAPE_OK) and not any(fn(t) for t in TAPE_NO)
    if not _tape_ok(C.rx_tape_armed):
        print("  rx_tape_armed: must accept only `tape ARMED-ON-BAD-RECEIVE (`"); ok = False
    if _tape_ok(lambda t: "ARMED" in (t or "")):
        print("  SELFTEST BROKEN: _tape_ok passed a bare 'ARMED' substring check"); ok = False
    print("pairota selftest: %s" % ("PASS" if ok else "FAIL"))
    return 0 if ok else 1


if __name__ == "__main__" and "--selftest" in sys.argv:
    sys.exit(_selftest())

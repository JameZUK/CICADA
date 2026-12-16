"""Shared call primitive for recipes.

oracle_prefill.py stays the CALL primitive on purpose: it carries ~30 commands of hard-won prep
(sct boot 0, rf full, rf freq 440000 on BOTH radios, the RX knob set). Re-implementing that was
rejected as high-risk — a minimal loop that skipped it once scored 8/8 "VOID" purely because the RX
had never been tuned. What moves into recipes is the EXPERIMENT logic, which is where my bugs were.
"""
import os
import threading
import time, re, sys
import benchctl as B  # noqa: E402  (benchctl loads every recipe, so this is the running instance)

HOME = B.HOME                 # the bench directory (the site's lab.dir): oracle_prefill.py and captures/ live there
sys.path.insert(0, HOME)      # its flat tools (benchlib, mon_client, ...) resolve ahead of recipes/, as deployed
MEAS = re.compile(r"^\s{2}measured\s.*$", re.M)
# Accept both telemetries. The legacy aes_rx_run reports "sub-frames=N"; the clean `dmr2 rx` driver reports
# "rx-delivered=N", the same question ("did the receiver actually get voice?") in the new driver's words. Matching only
# the old spelling would score every call INVALID(missing:sub_frames), which reads identically to a dead receiver.
# rx-delivered is listed FIRST so a capture containing both prefers the clean driver's number.
# Anchored on the summary: a `dmr2 rx` capture also prints one "[call ended: PM=82 re-hunt rx-delivered=N
# rx-reinjected=M]" per SLOT_FOUND segment, and a false start prints rx-delivered=0 there BEFORE the summary, so a
# first-match "rx-delivered=(\d+)" would read that 0 and score healthy calls VOID. Only the summary line pairs it with
# rx-decoded=.
SUB = re.compile(r"rx-delivered=(\d+)\s+rx-decoded=|sub-frames=(\d+)")
RX_SUM = re.compile(r"rx-delivered=(\d+)\s+rx-decoded=(\d+)")
REL = re.compile(r"relayed=(\d+)")
TXLAST_SEQ = re.compile(r"last TX: seq=(\d+)")
# THE ONE "did this over key" witness for a dmr_over reply (`dmr2 walkone` / `dmr2 tx`): dmr_over's refusals print
# "dmr over REFUSED: ..." (no seed, clock, v3 role/lease, a call owns AES) and walkone still prints its snapshots, so a
# refusal regex of "RETIRED|unknown word|NOT keyed" alone would score those rounds as measured. The over zeroes
# g_dmr_rly at its key, so the LAST relayed= after a non-refused reply is this over's own relay count.
# THE ONE reader of the seed's check value (`cfg show`, `hop seed stored`). The firmware prints `seedkcv=` (one-way,
# SHA-256("aesfh-seed-kcv-v1" || seed)[0:4]) because a `seedcrc=` (crc32) is 32 LINEAR equations on the root seed in
# every run.log. Older builds print `seedcrc=`. The KIND is part of the value ("kcv:89abcdef" / "crc:40c10040"), so
# two radios on builds either side of the change never compare equal by accident: they read as "differ", which is
# the truth (the recipes then refuse rather than score a seed match they cannot see).
SEEDID = re.compile(r"seed(crc|kcv)=0x([0-9a-fA-F]+)")


def seed_id(text):
    m = SEEDID.search(text or "")
    return ("%s:%s" % (m.group(1), m.group(2).lower())) if m else None


# THE BENCH'S MEMBERS, for a recipe that drives more than the pair. The list is the one benchctl preflighted and will tear
# down (bench_ids(): the tx role, the rx role, then the site's other members), so a recipe never drives a radio the
# harness has not prepared and will not prove safe. A recipe that needs every member healthy declares ALL_MEMBERS.
def members():
    """Every monitor radio of this run, in order -> [serial]: members()[0] is the tx role, members()[1] the rx role."""
    return B.bench_serials()


def member(i):
    """members()[i] -> serial; BenchError when the bench has no member i."""
    m = members()
    if not isinstance(i, int) or not 0 <= i < len(m):
        raise B.BenchError("no member %r: this bench has %d (0 = tx, 1 = rx, 2.. the others)" % (i, len(m)))
    return m[i]


def by_tag(tag, ids=None):
    """A bench radio named as the run log tags it (tx, rx, m<i>) -> serial, or None for a name that is none of them: the
    one reader of a recipe's who=, so an unknown name is refused instead of read as one of the pair. `ids`: [(tag,
    serial)], default benchctl.bench_ids()."""
    return dict(B.bench_ids() if ids is None else ids).get(tag)


def member_tag(sid):
    """The name a run log gives a radio: tx, rx, or m<its member index> (the radio's serial when it is none of these)."""
    return {s: t for t, s in B.bench_ids()}.get(sid, sid)


def pairs(ids=None):
    """Every ORDERED (sender, receiver) pair of `ids` (default members()), sender by sender: n radios -> n*(n-1)
    directions, each radio sending to every other and receiving from every other."""
    ids = list(members() if ids is None else ids)
    return [(a, b) for a in ids for b in ids if a != b]


def dir_label(snd, rcv):
    """A direction's name in a run log and in an artifact's file name: the pair keeps tx2rx / rx2tx; a direction with any
    other member is <sender tag>-<receiver tag> (tx-m2, m2-rx)."""
    a, b = member_tag(snd), member_tag(rcv)
    return "%s2%s" % (a, b) if {a, b} == {"tx", "rx"} else "%s-%s" % (a, b)


OVER_REFUSED = re.compile(r"REFUSED|RETIRED|unknown word|NOT keyed|key REFUSED|usage:")


def over_keyed(text):
    """True only when the reply carries no refusal AND its last `relayed=` is > 0 (the over relayed voice)."""
    if not text or OVER_REFUSED.search(text):
        return False
    rl = REL.findall(text)
    return bool(rl) and int(rl[-1]) > 0
   # `hw txlast`'s OWN counter (as txcarrier.py tests it)


TXLAST_NONE = "no TX recorded since boot"   # `hw txlast` before the first un-key: the firmware's g_txlast_seq is still 0


def txlast_seq_of(text):
    """The ONE parse of `hw txlast`'s seq: the number; 0 for a radio that has not keyed since boot (the firmware's counter
    is 0 until its first un-key); None ONLY when the reply did not read. "Not keyed yet" must not read as None =
    unreadable, or the first over after a flash is scored VOID although the receiver got all of it (seq None -> 1,
    receiver 504 sub-frames)."""
    m = TXLAST_SEQ.search(text or "")
    if m:
        return int(m.group(1))
    return 0 if TXLAST_NONE in (text or "") else None


def txlast_seq(sid=None):
    """`hw txlast`'s seq (0 = no TX since boot), or None if it did not read. A txlast field describes THIS key only if this
    advanced across it."""
    return txlast_seq_of(B.mon(sid or B.TX_ID, "hw txlast", read_secs=15) or "")


TXLAST_KEYED = re.compile(r"keyed=(\d+) ms PA-hot")


def txlast(sid=None):
    """`hw txlast` as (seq, relayed, pa_hot_ms), each None when it did not read — ONE read, so the three describe one key."""
    t = B.mon(sid or B.TX_ID, "hw txlast", read_secs=15) or ""
    rl, kd = REL.search(t), TXLAST_KEYED.search(t)
    return (txlast_seq_of(t), int(rl.group(1)) if rl else None, int(kd.group(1)) if kd else None)


def voice_over_witnessed(before, after):
    """Did a VOICE over key between two txlast() reads? The seq advances at EVERY un-key (a refused
    key (band, battery, a latched PA trip) and every control/data burst too — so it alone is not the witness: the same read
    must also show voice relayed (a data burst publishes relayed=0) and a PA-hot window (a refused key publishes keyed=0)."""
    if not before or not after or before[0] is None or after[0] is None:
        return False
    return after[0] > before[0] and (after[1] or 0) > 0 and (after[2] or 0) > 0


def align_time_ota(ctx, slave=None, max_asks=12, settle=8.0):
    """Align the slave's clock to the master OVER THE AIR (the product path), not to the host's UTC alone, which lands
    at the host second + the command latency (a remote RX behind SSH: ~1-2 s, and an RX 2 s ahead loses 2 s of every
    8 s FH dwell). The policy steps only after TS_CONFIRM agreeing estimates, so ask until it has APPLIED a step and the
    next estimate is < 100 ms (bounded), then settle so the master's reply overs finish before the caller keys. No
    deadband: a pair already closer than 50 ms TRIMs from the first exchange (`trimmed=`, not `applied=`); that is in
    step too, and ends the asking.
    KEYS THE PA (both radios: request + reply). Returns (asks, applied, last_off_ms|None)."""
    slave = slave or B.RX_ID
    def _read():
        t = " ".join((B.mon(slave, "rtc sync", read_secs=8) or "").split())
        ap = re.search(r"applied=(\d+)", t); of = re.search(r"last:[^.]*?off=(-?\d+)", t)
        tr = re.search(r"trimmed=(\d+)", t)
        return (int(ap.group(1)) if ap else -1), (int(of.group(1)) if of else None), (int(tr.group(1)) if tr else -1)
    ap0, _, tr0 = _read(); ap, off, asks = ap0, None, 0
    for asks in range(1, max_asks + 1):
        B.mon(slave, "rtc sync req", read_secs=6); time.sleep(4.0)
        ap, off, tr = _read()
        if (ap > ap0 or tr > tr0) and off is not None and abs(off) < 100:
            break
    ctx.log("  time sync (OTA from the master): %d ask(s), applied +%d, last off=%s ms" % (asks, max(0, ap - ap0), off))
    time.sleep(settle)
    return asks, max(0, ap - ap0), off


CAL_LEVELS = ("vlow", "low", "mid", "high", "turbo")
_LEVELS_RE = re.compile(r"levels here(?: \(APC dec\))?: vlow=(\d+) low=(\d+) mid=(\d+) high=(\d+) turbo=(\d+)")   # R-M5: labelled since put_apc


def cal_apc(sid, level):
    """THAT radio's CALIBRATED APC for a named level, read from its own `rf pwr` table (decimal, factory cal +
    measured Very Low) -> int, or None if unreadable. The same name is the same POWER on every radio; the same raw APC
    number is not (one radio's Low = 59, another's Low = 35: different PAs)."""
    m = _LEVELS_RE.search(B.mon(sid, "rf pwr", read_secs=8) or "")
    return int(m.group(CAL_LEVELS.index(level) + 1)) if m else None


_RUN_APC = {}     # sid -> the APC cap txapc_cap applied for this run (a reboot re-applies it)
_RUN_LINK = {}    # sid -> the kHz ranges this run's `link` cap was looked up for (link_check re-reads them)


def tx_ranges_khz(sid):
    """What `sid` will transmit on AS IT IS SET UP NOW, read from the radio itself -> [(lo_khz, hi_khz),
    ...]: its hop ranges when it is hopping (`hop`: N > 0), else its tuned channel as one (khz, khz) (`dmr2 vbert show`:
    khz=). None = unreadable — never "the bench channel" (R-C5). Both commands are pure status reads."""
    import benchlib as BL
    r = BL.hop_ranges_khz(B.mon(sid, "hop", read_secs=8) or "")
    if r is None:
        return None
    if r:
        return r
    m = re.search(r"\bkhz=(\d+)\b", B.mon(sid, "dmr2 vbert show", read_secs=8) or "")
    return [(int(m.group(1)),) * 2] if m else None


# #111: on a paired plan master a console plan edit is a DRAFT — the radio hops on with the net's plan until `plan push`
# airs it. A bench test plan is set by hand on every radio and never sent, so after its edits each radio is told
# `plan local` (the held draft goes live there, unsaved, unsent; a radio holding no draft says so and changes nothing).
PLAN_EDIT_CMD = re.compile(r"^\s*(?:plan\s+(?:add|clear|del|on|off)|hop\s+band\s+(?:live|overs))\b")
PLAN_DRAFT_HELD = re.compile(r"DRAFT NOT SENT: draft-n=(\d+)")


def plan_local(ctx, sid, cmds):
    """The ONE way a recipe makes a hand-set test plan live on a radio that may be the net's master (#111). `cmds` are
    the console commands the recipe just ran there; if any edits the plan, `plan local` follows. Returns False when a
    draft is still held afterwards — the radio would hop a different plan from its peer, so the run is VOID."""
    if not any(PLAN_EDIT_CMD.match(c or "") for c in cmds):
        return True
    r = " ".join((B.mon(sid, "plan local", read_secs=10) or "").split())
    ctx.log("  %s plan local -> %s" % (sid, r[:90] or "(no reply)"))
    if PLAN_DRAFT_HELD.search(r) or not r:
        ctx.log("  ⛔ VOID: %s still holds its edit as an unsent draft (or did not answer) — it would hop a different"
                " plan from its peer (#111)" % sid)
        return False
    return True


def link_check(ctx, sid=None):
    """Call AFTER a recipe changes what a radio transmits on (hop on / plan load / hop clear / rf freq) while a
    `txapc=link` cap is in force: the cap was looked up for the frequencies the radio held THEN. -> True when no link cap is
    in force on `sid`, or the level is also measured on what it transmits on NOW; False (logged ⛔) otherwise — the caller
    stops, exactly as it does for a failed txapc_cap."""
    import benchlib as BL
    sid = sid or B.TX_ID
    if sid not in _RUN_LINK:
        return True
    now = tx_ranges_khz(sid)
    v, why = BL.link_apc_for(sid, now) if now is not None else (None, "its `hop` / tuned frequency did not read")
    if v is None:
        ctx.log("  ⛔ txapc=link no longer holds for %s: %s (the cap was looked up for %s kHz) — a link level is a "
                "number for the frequencies it was measured on" % (sid, why, ", ".join("%d..%d" % r for r in _RUN_LINK[sid])))
        return False
    _RUN_LINK[sid] = now
    return True


def txapc_cap(ctx, spec, sid=None):
    """Cap a radio's DAC0 APC (`rf apccap`) for a run — ONE implementation for every recipe (paircap, oraclecap,
    ctlqual, ctlrx, rfarrive, rearmrx, vbert). At Low and above the bench couples the radios hard enough to OVERLOAD a
    receiver's front end (data-dependent bit errors, dropped bursts).
    `spec` = a CALIBRATED level name (vlow|low|mid|high|turbo: that radio's own cal value, so both radios radiate the
    same power), "link" (benchlib.LINK_APC, a per-unit raw value), or a RAW hex APC. A raw number is NOT a power: the
    same number can mean 20-45 dB less from one radio than another (a PA that barely conducts below its cal range), and
    a "deaf receiver" read from that is a TX-power confound. Raw caps are for deliberate threshold sweeps of ONE radio
    and are logged as such. `sid` defaults to the TX radio. Echo-checked (R-C1).
    -> (ok, applied_hex_or_None). Pair with txapc_restore(ctx, sid)."""
    sid = sid or B.TX_ID
    if not spec:
        return True, None
    spec = str(spec).strip().lower()
    if spec != "link":
        _RUN_LINK.pop(sid, None)                               # a named or raw cap replaces a link cap: link_check has nothing to hold
    if spec in CAL_LEVELS:
        v = cal_apc(sid, spec)
        if v is None:
            ctx.log("  ⛔ txapc=%s: %s's calibrated level table did not read (`rf pwr`)" % (spec, sid))
            return False, None
        import benchlib as BL
        ctx.log("  txapc=%s -> APC %s for %s — its CALIBRATED %s" % (spec, BL.apc_fmt(v), sid, spec))
        spec = "%02x" % v
    elif spec != "link":
        import benchlib as BL
        ctx.log("  ⚠ txapc=%s is a RAW HEX APC = %s: not a calibrated power, not comparable between radios"
                % (spec, BL.apc_fmt(spec)))
    if spec == "link":
        import benchlib as BL
        # looked up FOR WHAT THIS RADIO TRANSMITS ON NOW, read from the radio: LINK_APC is measured on one fixed
        # channel, and applied to a stored hop plan it can sit on a radio's weak side (re-key BOTH 4 of 12 against 12
        # of 12 at its Very Low), which reads as a firmware fault. Unreadable or unmeasured = REFUSED, never assumed.
        rng = tx_ranges_khz(sid)
        if rng is None:
            ctx.log("  ⛔ txapc=link: %s's `hop` / tuned frequency did not read — a link level is a number for the "
                    "frequencies it was measured on; not assuming the bench channel" % sid)
            return False, None
        spec, why = BL.link_apc_for(sid, rng)
        if not spec:
            ctx.log("  ⛔ txapc=link: %s — measure it there (benchlib LINK_APC / LINK_APC_SPAN say how) or pass a calibrated "
                    "level (txapc=vlow)" % why)
            return False, None
        _RUN_LINK[sid] = rng
        # link is NOT a calibrated power and NOT equal between radios: it is each radio's measured bench NO-OVERLOAD
        # level (benchlib.LINK_APC), below its calibrated Very Low (e.g. 0x2c < VLO 56, 0x18 < VLO 29). Calibrated VLO
        # overloads this bench: vbert txapc=vlow 95.1 % vs 98.2 % at link (n=1).
        ctx.log("  txapc=link -> %s for %s on %s kHz (benchlib.LINK_APC: this radio's measured bench level there — RAW, "
                "NOT equal power between radios)" % (BL.apc_fmt(spec), sid, ", ".join("%d..%d" % r for r in rng)))
    import benchlib as BL
    # sent as an explicit `0x..` (benchlib.hexarg): "%02x" of 0xd0..0xdf reads "d0".."df", which the monitor parses as
    # DECIMAL (the `d` prefix), a cap of 0..15 instead (R-M5). The echo check below would then refuse it.
    e = B.mon(sid, "rf apccap %s" % BL.hexarg(int(str(spec), 16)), read_secs=6) or ""
    want = "cap=0x%02x" % (int(str(spec), 16) & 0xFF)          # firmware puthex prints LOWER-case
    ok = want in e.lower()
    ctx.log("  %s APC cap %s -> %s" % (sid, BL.apc_fmt(spec), ("OK (%s)" % want) if ok else "⚠ NO ECHO — the run is NOT the A/B: " + e.strip()[:60]))
    if ok:
        _RUN_APC[sid] = spec
    # return the ECHO's verdict: every caller's `if not ok_` refusal depends on it, or a cap that did not take would
    # key at the radio's full level, logged as capped.
    return ok, spec


def hackrf_rx(ctx, argv, bound_s, **kw):
    """Start a HackRF RECEIVE capture (`toolbox run hackrf_transfer -r ...`) that the run OWNS. A raw
    subprocess.Popen sits outside run.procs, so a signalled or crashed run leaves the capture running past teardown
    (the HackRF busy for the next run), a capture whose device stalls never exits, and killing the `toolbox run`
    client does not kill the process inside the container. So: an inner `timeout bound_s` bounds it inside the
    toolbox, in its own session so a kill takes the group, and it is registered in run.procs so teardown kills it.
    Bytes stdout, exactly as the callers read it."""
    import subprocess
    assert list(argv[:3]) == ["toolbox", "run", "hackrf_transfer"], argv[:3]
    # `-k 5`: a capture stalled past TERM (the case this bound exists for) is KILLed by the inner timeout
    full = ["toolbox", "run", "timeout", "-k", "5", str(int(bound_s))] + list(argv[2:])
    p = subprocess.Popen(full, start_new_session=True, **kw)
    # the in-container process's own pattern: benchctl.tag_inner (the ONE tagger, Procs.spawn uses it too)
    B.tag_inner(p, full)
    ctx.procs.live.append(p)
    return p


def txapc_restore(ctx, sid=None):
    sid = sid or B.TX_ID
    _RUN_APC.pop(sid, None)
    _RUN_LINK.pop(sid, None)                                   # no link cap in force any more: nothing for link_check to hold
    e = B.mon(sid, "rf apccap ff", read_secs=6) or ""
    ok = "cap=0xff" in e.lower()
    ctx.log("  %s APC cap restored to 0xff (255) -> %s" % (sid, "OK" if ok else "⚠ " + e.strip()[:60]))
    return ok   # the caller can tell: a radio left capped poisons every later recipe's measurement


def sct_tape_tally(path):
    """Reframe a `sct tape dump` into HPI frames and tally what the SCT actually said.

    Dump line format: `idx dt_us dir(O|I) hexbyte`. HPI framing, verified against the SCT's own
    records (e.g. 84a9610002301b0c = NEW_EVENT 0x1b value 0x0c):
        magic(84 a9 61) + len_hi + len_lo + type(1) + field(1) + value(len-1)   -> frame = 6 + len

    Note: this deliberately does NOT reuse tapefields.frames(): that slices the payload from the TYPE byte for
    `len` bytes, which DROPS the value of a len=2 NEW_EVENT (it grabs [type,field] and misses the code).

    -> {dir: {"frames": n, "slot": n, "deliv": n, "events": {code: count}}} for dir in "I","O".
    One copy, so that a second capture recipe cannot fork the framing logic.
    """
    from collections import Counter
    recs = []
    for line in open(path, errors="replace").read().replace("\r", "\n").splitlines():
        m = re.match(r"\s*(\d+)\s+(\d+)\s+([OI])\s+([0-9a-fA-F]{2})\s*$", line)
        if m:
            recs.append((m.group(3), int(m.group(4), 16)))
    out = {}
    for dr in ("I", "O"):
        b = [v for (d, v) in recs if d == dr]
        i = n = slot = deliv = 0
        ev = Counter()
        while i + 6 < len(b):
            if b[i] == 0x84 and b[i + 1] == 0xA9 and b[i + 2] == 0x61:
                ln = (b[i + 3] << 8) | b[i + 4]
                if 1 <= ln <= 64 and i + 6 + ln <= len(b):
                    typ = b[i + 5]; fid = b[i + 6]; val = b[i + 7:i + 6 + ln]
                    n += 1
                    if fid == 0x1B and val: ev[val[0]] += 1
                    if fid == 0x7F: slot += 1
                    if fid == 0x01 and typ == 0x20 and ln >= 20: deliv += 1
                    i += 6 + ln
                    continue
            i += 1
        out[dr] = {"frames": n, "slot": slot, "deliv": deliv, "events": dict(sorted(ev.items()))}
    return out


def sct_tape_report(t):
    """The one-line-per-direction rendering rxwire has always printed (kept byte-identical)."""
    lines = []
    for dr in ("I", "O"):
        d = t[dr]
        lines.append("%s frames=%d SLOT_FOUND(0x7f)=%d delivered_AMBE=%d NEW_EVENT=%s"
                     % ("INBOUND(SCT->MCU)" if dr == "I" else "outbound(MCU->SCT)",
                        d["frames"], d["slot"], d["deliv"],
                        dict((hex(k), v) for k, v in d["events"].items())))
    return "\n".join(lines)


def tape_dump_paged(sid, total, page=512):
    """ONE paged reader for `sct tape dump` (DECIMAL `d` args: parse_num is hex, R-M5): the pages JOINED WITH A
    NEWLINE. A page's console reply does not end in one, so without it the next page's `TAPE n=...` header lands on the
    last record's line (`2047 4 I 00TAPE n=2288 ...`): one record per page lost, and a frame across the boundary
    vanishes from every reframe (e.g. a call's LAST voice delivery, which puts the end 100 ms early). Stops at a page
    with no records. save_rx_tape and lcwire share it (R-S5). Pure apart from B.mon; selftest T36. -> (text, pages)."""
    out = []
    for off in range(0, total, page):
        pg = B.mon(sid, "sct tape dump d%d d%d" % (off, page), read_secs=120, idle_gap=12) or ""
        out.append(pg)
        if not re.search(r"^\s*\d+\s+\d+\s+[OI]\s+[0-9a-f]{2}", pg, re.M):
            break
    return "\n".join(out), len(out)


# `sct tape rxbad`'s own answer (sct.inc.c), at a line start: not the echoed command, not another trigger's ARMED-ON-…
RX_TAPE_ARMED = re.compile(r"(?m)^\s*tape ARMED-ON-BAD-RECEIVE \(")


def rx_tape_armed(text):
    """Pure (checked by pairota's selftest): did `sct tape rxbad` arm? True only for the firmware's ARMED-ON-BAD-RECEIVE line."""
    return bool(RX_TAPE_ARMED.search(text or ""))


def arm_rx_tape(ctx, sid, label):
    """Arm `sct tape rxbad` on radio `sid` (frozen just after its first over with bursts but no header, or a damaged
    pairing frame) and log whether it took. ONE implementation for joinota and pairota tape=1 (#145, #165); save it
    with save_rx_tape whatever the run's outcome. Returns True when armed."""
    t = B.mon(sid, "sct tape rxbad", read_secs=6) or ""
    ok = rx_tape_armed(t)
    ctx.log("  %s `sct tape rxbad`: %s" % (label, "ARMED" if ok else "⛔ not armed: " + " ".join(t.split())[:80]))
    return ok


def save_rx_tape(ctx, name, label="", sid=None):
    """Dump the RECEIVER's `sct tape rx` window to artifact <name> (paged 512 records, DECIMAL `d` args: parse_num
    is hex, R-M5), then turn the tape off. ONE implementation for qualify rxtape=, txtransport rxtape= (R-S5) and
    ctlrx tape=1 (sid = the radio taped; the stat line says what froze it)."""
    sid = sid or B.RX_ID
    stat = B.mon(sid, "sct tape stat", read_secs=12, idle_gap=5) or ""
    m = re.search(r"records=(\d+)", stat)
    total = int(m.group(1)) if m else 0
    lost = re.search(r"lost=(\d+)", stat)
    dump = stat + "\n" + tape_dump_paged(sid, total)[0]   # newline-joined pages (tape_dump_paged)
    open(ctx.artifact(name), "w").write(dump)
    B.mon(sid, "sct tape off", read_secs=8, idle_gap=4)
    frozen = re.search(r"\[FROZEN[^\]]*\]", stat)
    ctx.log("    rx tape%s: records=%d lost=%s%s -> %s" % (" " + label if label else "", total,
                                                          lost.group(1) if lost else "?",
                                                          (" " + frozen.group(0)) if frozen else "", name))
    return total


def prep_tx(sid, ctx, khz=440000):
    """Ready a radio to TRANSMIT on a known frequency. USE THIS — never `rf full` alone.

    Warning: `rf full` takes an OPTIONAL frequency and DEFAULTS TO 439000 (rf.inc.c: `parse_dec(argv[2], 439000u) :
    439000u`). `rf full` + `sct boot 0` and then a key, with no `rf freq`, leaves the TX on 439.000 while a boot-armed RX
    listens on 440.000: ONE MEGAHERTZ APART.

    MEASURED: after `rf full` the TX frequency words read 2697/edd1 (439000); after `rf freq 440000`
    they read 26ae/6f39 (440000), and the RX reads 26ae/6f39. A receiver asked to hear a transmitter 1 MHz away reads
    as a deaf boot-armed radio (rssi-peak 0x3c vs 0x79 when the prep tunes properly).

    `rf full` FOLLOWED BY `rf freq` is the only correct prep. One helper, one source, so this cannot be got wrong
    per-recipe again.
    """
    B.mon(sid, "rf full", read_secs=25, idle_gap=8)
    out = B.mon(sid, "rf freq %d" % khz, read_secs=12, idle_gap=5) or ""
    if ("%d" % khz) not in out:
        ctx.log("   ⚠ TX tune to %d kHz NOT CONFIRMED: %r — the carrier may be off-frequency and any"
                " reception result below is meaningless." % (khz, " ".join(out.split())[:60]))
    else:
        ctx.log("   tx tuned %d kHz" % khz)
    B.mon(sid, "sct boot 0", read_secs=60, idle_gap=40)
    return out


def parse_stat(out, keys=None):
    """The pure half of _stat, so it can be tested without a radio (see selftest below).
    `keys`: the keys the caller READS. `dmr2 stat` legitimately repeats keys nobody reads (hit/miss/steps/total/now on
    different lines), so refusing ANY repeated key would raise on a baseline before anything is keyed, and the zeros
    would read like a deaf radio. A repeat of a key the caller USES is still refused; keys=None keeps the all-keys
    behaviour."""
    body = []
    for ln in out.splitlines():
        if ln.strip().startswith("READ:"):
            break                                   # everything from here down is prose, not data
        body.append(ln)
    v, seen = {}, {}
    for tok in " ".join(body).split():
        if "=" not in tok:
            continue
        k, _, val = tok.partition("=")
        if not k:
            continue                                # a bare "=" used as a word in prose
        seen[k] = seen.get(k, 0) + 1
        try:
            v[k] = int(val.rstrip("ms"))
        except ValueError:
            v[k] = val
    dup = sorted(k for k, n in seen.items() if n > 1 and (keys is None or k in keys))
    if dup:
        raise RuntimeError(
            "dmr2 stat: key(s) %s appear more than once — the parse is AMBIGUOUS and a value "
            "would be silently wrong (the legend-collision guard).\nRaw:\n%s"
            % (", ".join(dup), out))
    return v


ID_BUILD = re.compile(r"^build [0-9a-f]{7,40}\*? \(", re.M)   # the `id` banner's first line (BUILD_VER, BUILD_DATE)
UPTIME = re.compile(r"uptime (\d+) s")


def back_after_reset(sid, t0):
    """The radio answers AND it really rebooted. A radio that IGNORED the reset answers `id` at once, so an answer is
    not proof (and a test on the build stamp's year would break with the year). So: the `id` banner matched by its own
    shape, then `uptime` no older than the time since the reset was sent (+5 s slack). Returns the `id` reply, or None
    (not back yet, or answered without having rebooted: the caller keeps waiting)."""
    r = B.mon(sid, "id", read_secs=6)
    if not (r and ID_BUILD.search(r)):
        return None
    m = UPTIME.search(B.mon(sid, "uptime", read_secs=4) or "")
    if not m or int(m.group(1)) > (time.time() - t0) + 5:
        return None
    return r


def reboot(sid, ctx, keep_fh=False):
    """Soft-reset and WAIT for the radio to come back on the USB bus — then put it back on the bench channel.

    The reboot re-arms the saved hop plan (the product config: FH on), while the other radio sits on the bench channel
    the preflight put it on, so a rebooted radio hops away and hears nothing (every post-reboot probe unanswered, which
    reads as overload). The fix lives here, for every caller (R-S5). keep_fh=True leaves the re-armed plan alone, for a
    test of the hopping boot itself. FH_PRE_ARMED keeps the PRE-run state (setdefault).

    Note: the sleep is load-bearing. A reset drops the USB device; measured re-enumeration is ~10 s. B.mon raises
    IMMEDIATELY when the port is not enumerated, so 30 retries with no delay burn through in under 2 seconds and
    declare a perfectly healthy radio dead (leaving the run rc=1 / safe=False). Retry counts are not timeouts."""
    import time
    t0 = time.time()
    B.mon(sid, "reset", read_secs=3)
    ctx.log("  %s: reset issued, waiting for re-enumeration (~10 s typical)" % sid)
    # only the RE-ENUMERATION poll may fail quietly (the port is gone mid-reset). The post-boot restores below must not
    # sit inside the same `except Exception: pass`, or "could not be put on the bench channel" is swallowed and the run
    # reports, 60 s later, that a radio which HAD come back "did not come back".
    r = None
    while r is None and time.time() - t0 < 60:
        time.sleep(2)
        try:
            r = back_after_reset(sid, t0) or None
        except Exception:
            r = None
    if r is None:
        raise B.BenchError("%s did not come back within 60 s of reset" % sid)
    ctx.log("  %s: back after %.0f s" % (sid, time.time() - t0))
    m = B.RadioMon(sid)       # each command re-finds the port and is sent once more if it never arrived
    if not keep_fh and not B.fh_clear_home(m, ctx.log, "post-reboot %s" % sid, sid):
        raise B.BenchError("%s came back but could not be put on the bench channel" % sid)
    # a reset clears the RUN's RAM-only state: the time-sync pause (`rtc sync pause`) and the APC cap (txapc=).
    # Without this the rebooted radio resumes background time sync mid-run and keys at its full level.
    if sid in B._TS_QUIET:
        t = " ".join((m.cmd("rtc sync pause", read_secs=8) or "").split())
        if "time sync PAUSED" not in t:
            raise B.BenchError("%s came back but would not re-pause time sync (%s)" % (sid, t[:60] or "<no reply>"))
        ctx.log("  %s: time sync re-paused after the reset" % sid)
    if sid in _RUN_APC:
        import benchlib as BL
        e = (m.cmd("rf apccap %s" % BL.hexarg(int(str(_RUN_APC[sid]), 16)), read_secs=6) or "").lower()
        if ("cap=0x%02x" % (int(str(_RUN_APC[sid]), 16) & 0xFF)) not in e:
            raise B.BenchError("%s came back but its run APC cap %s did not re-apply" % (sid, BL.apc_fmt(_RUN_APC[sid])))
        ctx.log("  %s: run APC cap %s re-applied after the reset" % (sid, BL.apc_fmt(_RUN_APC[sid])))
    return r


class HarnessCrash(RuntimeError):
    """The bench harness failed to run. NOT a radio state — never classify it as one."""


def one_call(run, env=None, secs=8, timeout=700, rx_required=True):
    """Drive ONE scored call and return a provenance-checked record.

    Everything runs under run.procs, so a timeout or teardown kills the process GROUP — the child
    that keys the PA cannot outlive the run (the failure that produced an unattended transmission).
    """
    # Delete the prior capture first. one_call reads captures/rx_measured.txt and `hw txlast`, and BOTH still hold the
    # PREVIOUS call's data if oracle_prefill exits early. The provenance gate (relayed>0 + an RX answer) is satisfied
    # by that stale data, so a FAILED call would be scored as a perfect duplicate of the one before it (a "call"
    # completing in 23 s, where real ones take ~5 min, with relayed and sub identical to its predecessor).
    # With the file removed, a failed prefill yields NO rx answer and the call is INVALID: an absent reading is not
    # a zero (R-M1).
    for _stale in ("rx_measured.txt", "tx_measured.txt"):
        _p = os.path.join(HOME, "captures", _stale)
        if os.path.exists(_p):
            try:
                os.remove(_p)
            except OSError:
                pass
    # the captures above are deleted, but `hw txlast` is the RADIO's: it still holds the previous key, so a prefill that
    # exits 0 without keying (montx: rx_required=False) would score the previous call's relayed. Baseline it.
    try:
        seq0 = txlast_seq()
    except Exception:
        seq0 = None
    e = dict(os.environ)
    e.update({"ENC": "1", "CAPTAG": "none", "SECS": str(secs)})
    # FAST trims the RX listener window and the inter-call settles — the waiting, not the keying. Off
    # unless a recipe asks for it, so the conservative timings stay the default.
    e.setdefault("FAST", os.environ.get("BENCH_FAST", "0"))
    # Tell the prefill whether the receiver matters for THIS measurement, so its RX health gate can
    # be advisory rather than fatal (see oracle_prefill). Provenance is unchanged: record() still
    # applies the same rx_required rule to whether the call may be scored at all.
    e["RX_OPTIONAL"] = "0" if rx_required else "1"
    e.update(env or {})
    rc, out = run.procs.run(["python3", os.path.join(HOME, "oracle_prefill.py")],
                            timeout=timeout, label="oracle_prefill", env=e)
    run.log("  env: %s" % " ".join("%s=%s" % kv for kv in sorted((env or {}).items())))
    log_path = run.artifact("call_%d.log" % (len(getattr(run, "_calls", [])) + 1))
    with open(log_path, "w") as f:
        f.write(out or "")

    # ── THE HARNESS ITSELF MUST BE PROVEN TO HAVE RUN ────────────────────────────
    # A prefill that dies on a Python exception still leaves behind everything the provenance gate looks at, so its
    # failure can be classified as a RADIO state (a prefill dying on a NameError before it keys leaves relayed=8 /
    # sub=None, which reads as SHORT and condemns a build as "CANNOT TRANSMIT"). A crash is NOT a measurement: refuse
    # it loudly, and let the recipe abort.
    _txt = (out or "").replace("\r", "\n")
    _crash = "Traceback (most recent call last)" in _txt
    if _crash or rc not in (0, None):
        _last = [l for l in _txt.strip().split("\n") if l.strip()][-1:] or ["(no output)"]
        run.log("  ⛔ HARNESS CRASH — oracle_prefill rc=%s%s" % (rc, ", traceback in output" if _crash else ""))
        run.log("     %s" % _last[0][:160])
        run.log("     This call is NOT a radio result and must not be classified. Log: %s" % log_path)
        raise HarnessCrash("oracle_prefill failed (rc=%s%s) — see %s"
                           % (rc, ", traceback" if _crash else "", log_path))

    meas = MEAS.search(_txt)
    meas = meas.group(0).strip() if meas else ""

    # RX side: read the harness's own capture file, and treat "no answer" as NO DATA, never as zero
    sub, rx_answered = None, False
    p = os.path.join(HOME, "captures", "rx_measured.txt")
    if os.path.exists(p):
        txt = open(p, errors="replace").read().replace("\r", "\n")
        m = SUB.search(txt)
        if m:
            sub, rx_answered = int(m.group(1) or m.group(2)), True

    relayed = None
    try:
        tl = B.mon(B.TX_ID, "hw txlast", read_secs=15) or ""
        m, sq = REL.search(tl), txlast_seq_of(tl)
        if m and sq is not None and seq0 is not None and sq > seq0:
            relayed = int(m.group(1))
        elif m:
            run.log("  ⚠ hw txlast did not advance across this call (seq %s -> %s): its relayed= is the PREVIOUS key's "
                    "— not counted" % (seq0, sq if sq is not None else "?"))
    except Exception as ex:
        run.log("  txlast unreadable: %s" % ex)

    rec = run.record(rx_required=rx_required,
                     rc=rc, relayed=relayed, sub_frames=sub, rx_answered=rx_answered,
                     measured=meas, env={k: v for k, v in (env or {}).items()}, log=os.path.basename(log_path))
    label = "INVALID(%s)" % rec["invalid_reason"] if not rec["valid"] else (
        ("tx-ok" if not rx_required else
         ("void" if sub == 0 else ("healthy" if (sub or 0) >= 300 else "other"))))
    rec["label"] = label
    run.log("  call: relayed=%s sub=%s -> %s" % (relayed, sub, label))
    return rec


def hpi_frames(dump):
    """Reframe an `sct tape dump` into HPI frames: [(dir, type, field, value_hex, tape_idx)].

    Frame = magic(84 a9 61) + len_hi + len_lo + type(1) + field(1) + value(len-1); whole frame = 6+len.
    ONE COPY: a second reframer is a second definition of what a frame IS (R-S1). Returned in wire order across both
    directions."""
    recs = []
    for ln in (dump or "").replace("\r", "\n").splitlines():
        m = re.match(r"\s*(\d+)\s+(\d+)\s+([OI])\s+([0-9a-fA-F]{2})\s*$", ln)
        if m:
            recs.append((m.group(3), int(m.group(4), 16)))
    out = []
    for d in ("O", "I"):
        idx = [k for k, (dd, _) in enumerate(recs) if dd == d]
        b = [recs[k][1] for k in idx]
        i = 0
        while i + 6 < len(b):
            if b[i] == 0x84 and b[i + 1] == 0xA9 and b[i + 2] == 0x61:
                ln_ = (b[i + 3] << 8) | b[i + 4]
                if 1 <= ln_ <= 64 and i + 6 + ln_ <= len(b):
                    out.append((d, b[i + 5], b[i + 6], bytes(b[i + 7:i + 6 + ln_]).hex(), idx[i]))
                    i += 6 + ln_
                    continue
            i += 1
    return sorted(out, key=lambda r: r[4])


def tape_frame_lines(dump):
    """A tape's frames as log lines, each at its WIRE time: [(ms, '<ms> ms <dir> <type>:<field> <value>')],
    ms = the sum of the dump's dt_us up to the frame's first byte (the tape's own clock, from its first record). A run of
    `I 01:01` frames is ONE line (vbert's rule). ONE formatter: vbert's tape log and txtransport rxtape= share it
    (R-S5); hpi_frames is the one reframer under it. Pure; selftest T35."""
    t, at = 0, {}
    for ln in (dump or "").replace("\r", "\n").splitlines():
        m = re.match(r"\s*(\d+)\s+(\d+)\s+([OI])\s+[0-9a-fA-F]{2}\s*$", ln)
        if m:
            t += int(m.group(2)); at[int(m.group(1))] = t
    out, last = [], None
    for d, ty, fld, val, idx in hpi_frames(dump):
        if d == "I" and ty == 0x01 and fld == 0x01:       # CHAN_D voice deliveries: one line per run of them
            if last == "dlv": continue
            last = "dlv"
        else:
            last = None
        ms = at.get(idx, 0) / 1000.0
        out.append((ms, "%8.1f ms %s %02x:%02x %s" % (ms, d, ty, fld, val[:24])))
    return out


# No E-0305 count from the fault-ring TEXT: the ring is BOUNDED, so once it is full a new E-0305 evicts an old one and the
# count does not rise, and a key with an unlocked PLL reads clean. Teardown reports every fault RAISED during the run by
# counter delta (FAULTS ... +N), E-0305 among them.


def hop_clear_verify(run, want=440000):
    """Clear FH on BOTH radios and PROVE they are on `want`, or return False. Call this FIRST in any
    recipe that measures at a fixed frequency.

    Why this exists beside the guard: clean_call DETECTS an off-channel radio and voids the cell, but detecting is not
    enough. A FLASH RELOADS THE SAVED PLAN AND RE-ARMS FH (the plan persists in RAM *and* FLASH), so the very next
    bench run after any flash is contaminated, and the guard turns a whole run into VOID cells instead of a
    measurement (a run launched straight after flashing, without a hopclear, read LIVE=440125, 440050, 440125, 440050
    across four cells: 5 of 6 cells VOID).
    Note: `hop clear` is RAM-ONLY (hopclear.py's own note). That is sufficient WITHIN a run (nothing reloads the flash
    plan mid-run), but it means every run after a flash must do this again, which is why it belongs in a helper every
    recipe can call.
    Returns True when both radios are proven on `want`."""
    ok = True
    for role, sid in (("tx", B.TX_ID), ("rx", B.RX_ID)):
        r = B.mon(sid, "hop clear", read_secs=8, idle_gap=5) or ""
        run.log("  %s hop clear -> %s" % (role, " ".join(r.split())[:70] or "(no reply)"))
    for role, sid in (("tx", B.TX_ID), ("rx", B.RX_ID)):
        B.mon(sid, "rf freq %d" % want, read_secs=12, idle_gap=5)
        cfg = B.mon(sid, "cfg show", read_secs=12, idle_gap=5) or ""
        m = re.search(r"LIVE:\s*freq=(\d+)kHz", cfg)
        live = int(m.group(1)) if m else None
        if live == want:
            run.log("  %s LIVE=%d kHz — on channel" % (role, live))
        else:
            run.log("  ⛔ %s STILL OFF CHANNEL after hop clear: LIVE=%s, wanted %d" % (role, live, want))
            ok = False
    return ok


# THE ONE PARSE of a `dmr2 stat` call-timeline token (sct.inc.c ctl_print): kind (letter, lowercase too: e = an SCT event
# outside a call), value (LC type / event code in hex; arm site, hop kind, events discarded and the key's wait for the
# dwell edge, W, in decimal — W up to 150, so three digits), +ms since the previous event. rearmrx (mid-call arms) and
# vbert (tl_onsets) both read through it.
TL_TOK = re.compile(r"\b([A-Za-z])([0-9a-f]{0,3})\+(\d+)")

CALL_PREKEY_S = 5.0   # clean_call: the receiver arms this long before the sender keys (enter()/arm before the carrier)
CALL_TAIL_S = 1.0     # ...and listens at least this long past the over's nominal end (the un-key, the call end)


def listen_covers_over(secs, rxwin):
    """Can a clean_call listen window of rxwin s contain a secs-s over keyed CALL_PREKEY_S after the arm? An rxpad of
    4 with secs=1 gives a 5 s window that closes as the sender keys: 'dead overs' the receiver never heard
    (listened=5014ms, carrier events 0). Pure; selftest T32."""
    return rxwin >= secs + CALL_PREKEY_S + CALL_TAIL_S


CLEAR_RX_STOCK = re.compile(r"Clear RX = (Stock|Always relay)")


def clear_rx_self_decodes(sid):
    """Does this receiver's SCT decode a CLEAR call itself (Security > Clear RX = Stock)? Then nothing is relayed to
    the MCU and a plain listen's rx-delivered reads 0 whether the call was heard or not (SLOT_FOUND + the audio gate
    open on every over, rx-delivered 0). -> True / False, or None when `dmr2 clearrx` did not read."""
    m = CLEAR_RX_STOCK.search(B.mon(sid, "dmr2 clearrx", read_secs=6) or "")
    return None if not m else m.group(1) == "Stock"


def clean_call(run, secs=8, rxpad=14, plain=False, prep=True, khz=440000):
    """One scored call on the CLEAN drivers — no oracle_prefill, no legacy prep.

    oracle_prefill is a LEGACY-PATH HARNESS: its prep configures the legacy engine and analog paths on both radios,
    and that pre-configuration fights dmr2's own arm table (dmr2rx relayed=176/rx-delivered=313 vs
    qualify-via-oracle_prefill sub=0, same pair, same build). So the scored call is driven directly on the drivers that
    ship.

    THE MODEL: `sct ensure` is a light re-init that TRUSTS the loaded flag. It is sufficient when the SCT is already in
    a good DMR state, and it does not recover a bad one. A previous call plus teardown leaves it bad, so a per-call
    `ensure` with nothing before it starts from that bad state (an ensure arm that FOLLOWS a boot arm in the same
    session delivers: relayed=55 / rx-delivered=197-200, twice).

    PREP ONCE PER SESSION, NOT PER CALL, which is also STOCK's model: channel entry happens once and every key after it
    is a field delta. `prep=True` (default) does the full prep; a caller running several calls should prep ONCE and
    then pass prep=False, which both fixes the failure and avoids the per-call reload that HANGS the SCT.

    Provenance is unchanged: relayed and rx-delivered both come from the drivers themselves, and a
    receiver that answers 0 is scored 0, never None: absence is not zero.
    """
    pl = " plain" if plain else ""
    rxwin = min(B.RX_LISTEN_MAX_S, secs + rxpad)
    if not listen_covers_over(secs, rxwin):
        run.log("  ⛔ the receiver's listen window (%d s) cannot contain the over: it arms %.0f s before the key, so it needs at "
                "least secs + %.0f s (secs=%d rxpad=%d) — the call is NOT scored." % (rxwin, CALL_PREKEY_S, CALL_PREKEY_S + CALL_TAIL_S,
                                                                                         secs, rxpad))
        rec = run.record(rx_required=True, relayed=None, sub_frames=None, rx_answered=False,
                         measured="VOID: listen window %d s < the over (secs=%d) + %.0f s" % (rxwin, secs, CALL_PREKEY_S + CALL_TAIL_S))
        rec["label"] = "INVALID(listen window)"
        return rec
    if plain and clear_rx_self_decodes(B.RX_ID) is not False:
        # a plain listen measures nothing when the receiver's SCT decodes the clear call itself (Clear RX = Stock)
        run.log("  ⛔ the receiver's Clear RX is Stock (or unreadable): its SCT decodes a CLEAR call itself and relays nothing, so "
                "rx-delivered reads 0 heard or not — the call is NOT scored. Measure encrypted (plain=0), or set the receiver's "
                "`dmr2 clearrx relay` for the run.")
        rec = run.record(rx_required=True, relayed=None, sub_frames=None, rx_answered=False,
                         measured="VOID: Clear RX = Stock — a clear call is self-decoded, rx-delivered cannot see it")
        rec["label"] = "INVALID(clear RX self-decodes)"
        return rec
    if prep:
        # ONCE per session by default (see the docstring). The fresh state comes from `rf full`, not from a second
        # reload: `rf full` IS an SCT reset (a new lifetime) and the RX service's generation guard reloads the chip by
        # itself (the 6.0 s boot_arm bus hold). A `sct boot 0` on top would FORCE A SECOND reload ~10 s later (3.8 s
        # more). `sct ensure 0` is load-once AND makes the chip confirm it is loaded (sct_answers()), so on a fresh
        # lifetime it still loads if the service has not.
        sct = "sct ensure 0"
        # `dash off` is capture hygiene. render_dashboard() runs from wait_key (REPL idle, ~6.7 Hz) and every 4th frame
        # calls sct_cfg_read(0x6C), a type-0x20 HPI query whose FIRST action is to DRAIN AND DISCARD the SCT's pending
        # inbound FIFO, in the GAPS BETWEEN calls. It is not the cause of a dead second call (with `dash off` on both
        # radios the result is identical, 284 / 1 / 0), but it IS asynchronous traffic that shifts an entry wire diff by
        # one frame and makes the entry comparison unreadable.
        for sid in (B.RX_ID, B.TX_ID):
            for c, rs in (("dash off", 8), ("rf full", 25), ("rf freq %d" % khz, 12), ("rf pwr low", 8), (sct, 40)):
                B.mon(sid, c, read_secs=rs, idle_gap=(30 if c.startswith("sct") else 8))

    # BOTH radios must actually be on the measurement frequency. With FH ARMED the background service hops them OFF
    # 440.000 and onto DIFFERENT channels:
    #     TX  LIVE: freq=440025 kHz     RX  LIVE: freq=440125 kHz     (FLASH says 440000 on both)
    # `rf freq 440000` in the prep above is overwritten by the next fh_hop_tick. gr_demod's channel filter is
    # +/-7 kHz around the declared centre and the TinySA span 60 kHz, so an off-channel hop reads as weak-or-absent RF
    # and a dead link. The hop plan persists in FLASH too, so a power-cycle does not clear it.
    # ASSERT IT, do not assume it: a fixed-frequency measurement against a hopping radio is VOID, and it must say so
    # rather than quietly producing a receiver verdict.
    # `khz`: the measurement frequency, default the bench's 440.000. A caller moves BOTH radios (prep tunes them, this
    # asserts them), e.g. to the stock oracle's channel for a same-frequency comparison.
    want = khz
    for role, sid in (("tx", B.TX_ID), ("rx", B.RX_ID)):
        cfg = B.mon(sid, "cfg show", read_secs=12, idle_gap=5) or ""
        m = re.search(r"LIVE:\s*freq=(\d+)kHz", cfg)
        live = int(m.group(1)) if m else None
        if live is None:
            # unproven is not proven: a radio whose `cfg show` does not answer (busy, wedged, mid-hop) must not produce
            # a receiver verdict nobody can place on a channel
            run.log("  ⛔ %s: could not read LIVE freq — cannot prove it is on %d kHz; the call is NOT scored." % (role, want))
            rec = run.record(rx_required=True, relayed=None, sub_frames=None, rx_answered=False,
                             measured="VOID: %s LIVE freq unreadable — channel unproven" % role)
            rec["label"] = "INVALID(channel unproven)"
            return rec
        elif live != want:
            run.log("  ⛔ %s IS NOT ON THE MEASUREMENT FREQUENCY: LIVE=%d kHz, wanted %d kHz."
                    % (role, live, want))
            run.log("     FH is hopping this radio. A fixed-frequency RF measurement is VOID —")
            run.log("     `benchctl run hopclear` (and check `cfg show` again) before measuring.")
            rec = run.record(rx_required=True, relayed=None, sub_frames=None, rx_answered=False,
                             measured="VOID: %s off-channel (LIVE=%d, want=%d) — FH hopping"
                                      % (role, live, want))
            rec["label"] = "INVALID(off-channel: FH)"
            return rec

    box = {}
    def _rx():
        box["rx"] = B.mon(B.RX_ID, "dmr2 rx d%d%s" % (rxwin, pl),
                          read_secs=rxwin + 25, idle_gap=10.0) or ""
    th = threading.Thread(target=_rx, daemon=True)
    th.start()
    time.sleep(CALL_PREKEY_S)       # let the RX finish enter()/arm before the carrier appears
    box["tx"] = B.mon(B.TX_ID, "dmr2 tx d%d%s" % (secs, pl),
                      read_secs=secs + 30, idle_gap=3.0) or ""
    th.join(timeout=rxwin + 30)

    def _n(pat, txt):
        m = re.search(pat, txt or "")
        return int(m.group(1)) if m else None
    relayed = _n(r"relayed=(\d+)", box.get("tx", ""))
    msum    = RX_SUM.search(box.get("rx", "") or "")     # the SUMMARY line, never a segment's (see RX_SUM)
    sub     = int(msum.group(1)) if msum else None
    dec     = int(msum.group(2)) if msum else None
    slot    = _n(r"slot-found=(\d+)", box.get("rx", ""))
    rx_answered = box.get("rx") is not None and sub is not None

    # Keep each call's raw replies: the RX prints its AT1846S arm regdump and its event census every call; without
    # them, "call 2 delivered 0" is a number with no evidence behind it and every hypothesis has to be re-run to test.
    # One file per call per side.
    try:
        n = len([f for f in os.listdir(run.dir) if f.startswith("rx_call")]) + 1
        open(os.path.join(run.dir, "rx_call%d.txt" % n), "w").write(box.get("rx", "") or "")
        open(os.path.join(run.dir, "tx_call%d.txt" % n), "w").write(box.get("tx", "") or "")
    except Exception:
        pass
    rec = run.record(rx_required=True, relayed=relayed, sub_frames=sub, rx_answered=rx_answered,
                     measured="clean relayed=%s delivered=%s decoded=%s slot-found=%s"
                              % (relayed, sub, dec, slot))
    rec["label"] = ("INVALID(%s)" % rec["invalid_reason"]) if not rec["valid"] else (
        "void" if sub == 0 else ("healthy" if (sub or 0) >= 100 else "other"))
    run.log("  clean call: relayed=%s rx-delivered=%s rx-decoded=%s slot-found=%s -> %s"
            % (relayed, sub, dec, slot, rec["label"]))
    return rec


def tape_state(run):
    """-> (frozen, canary_intact, seq) or (None, None, None) if the radio did not answer."""
    try:
        s = B.mon(B.TX_ID, "rf tape", read_secs=12) or ""
    except Exception as ex:
        run.log("  rf tape unreadable: %s" % ex)
        return None, None, None
    seq = re.search(r"seq=(\d+)", s)
    return ("frozen=1" in s), ("canary=intact" in s), (int(seq.group(1)) if seq else None)


def dump_tape(run, out_name):
    """Save the ring. Never deletes anything; the artifact dir is append-only."""
    s = B.mon(B.TX_ID, "rf tape dump", read_secs=25) or ""
    body = "".join(l.strip() for l in s.replace("\r", "\n").split("\n")
                   if re.fullmatch(r"[0-9a-fA-F]{8,}", l.strip()) and len(l.strip()) % 2 == 0)
    if not body:
        return None
    path = run.artifact(out_name)
    with open(path, "wb") as f:
        f.write(bytes.fromhex(body))
    run.log("  saved %s (%d bytes)" % (out_name, len(body) // 2))
    return path

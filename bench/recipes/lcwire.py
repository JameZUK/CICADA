"""lcwire — capture the HPI WIRE across a key-down and show the 0x43 LC bursts byte-for-byte.

Why this instrument: the PA is up before the group (source), the cadence matches stock at 46/59/60 ms, the SCT ACKs
every burst (sct-naks=0), and making the group byte-exact to stock's 01,01,01,11 does not change the air (still VLC
ok=0 with 20 calls decoded). Source reading and RF capture are both spent, so the instrument class changes: the HPI
wire is the one not yet used.

WHAT IT ANSWERS, which nothing else can. dsd-fme reports `VLC ok=0 AND bad=0` — no `| VLC` line at
all, so not a header that failed CRC: no header recognised. Two candidates remain and the wire tells
them apart:
    (a) the burst never reaches the SCT as {0x43, 0x11, 0x09, LC[9]}   -> visible HERE
    (b) it reaches the SCT correctly and the SCT does not put it on air -> the wire is CLEAN and the
        question moves to the SCT, which is a different investigation entirely
Either way the next step stops being a guess.

HOW: `sct tape key`, a triggered arm, because neither plain mode works here. Plain `sct tape` returns
records=3000/3000 lost=4216 and NO 0x43 burst, a VOID that reads exactly like a finding (only the `lost` counter tells
them apart): `dmr2 tx` runs the RX-ENTRY table FIRST and tx_key's TX arm second, so fill-once armed from the console
spends the whole tape on the entry and never reaches the call-open. `wrap` fails the other way: it keeps the LAST 3000
bytes, which is the un-key, and the voice relay evicts the LC group. The window needed is the TX ARM, neither the first
nor the last thing on the wire, so the tape arms at the instant the TX arm begins (tape_trig_fire(), fired from
dmr_drv_tx_key), as stock's oracle capture freezes on TRIG=key.
Note: read `lost` before reading the result. lost>0 means the tape filled and the run is VOID.

The dump is decoded with a stateless byte-pattern scan (see run()). Stock's decoded key sequence needs no run:
`[43 01 09 ...]`, fp = 01,01,01,11.

Keys the PA into the standing dummy load for `secs` (default 4, short on purpose: the tape only needs the arm, and a
longer key just fills it with voice traffic). Exit 1 when the dump parsed to nothing or no Voice LC header (0x11) is
on the wire.

Args: secs=4  plain=1
"""
import os, re, subprocess, sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import _common as C          # the shared bench conventions + the ONE paged tape reader (tape_dump_paged)

RX_REQUIRED = False          # this is a ONE-RADIO wire capture; the receiver is not measured


def run(ctx, args):
    import benchctl as B

    secs  = max(2, min(10, int(args.get("secs", "4"))))
    plain = args.get("plain", "1") not in ("0", "no", "off")
    tx    = B.TX_ID

    ctx.log("lcwire: HPI wire across ONE key-down — the 0x43 LC bursts, byte-for-byte.")
    ctx.log("  ⚠ KEYS THE PA into the standing dummy load for ~%d s." % secs)

    for cmd, rs, gap in (("dash off", 8, 8), ("rf full", 25, 8), ("rf freq 440000", 12, 8),
                         ("rf pwr low", 8, 8), ("sct boot 0", 60, 45)):
        B.mon(tx, cmd, read_secs=rs, idle_gap=gap)

    # ARM THE TAPE LAST, immediately before the key — fill-once, so the arm lands at the start.
    ctx.log("  arming `sct tape key` — recording starts at the TX ARM, not at this command")
    B.mon(tx, "sct tape key", read_secs=10, idle_gap=5)

    key = "dmr2 tx d%d%s" % (secs, " plain" if plain else "")
    ctx.log("  $ %s" % key)
    out = B.mon(tx, key, read_secs=secs + 40, idle_gap=4.0) or ""
    for ln in out.splitlines():
        if re.search(r"relayed=|keyed=|sct-naks=", ln):
            ctx.log("    " + ln.strip()[:150])

    # The arm profile, from the firmware's own instrument. `dmr2 stat` reports the WORST single field-echo wait
    # (arm-echo-polls: POLL ITERATIONS, not ms) and the per-step cost of the TX arm (txarm-steps, format
    # t<type>f<field>=<ms>, steps >=5 ms only). The HPI tape puts the whole pre-burst cost in ONE step, field 0x10
    # VOCODER_SEL, 207.8 ms of the 226.2 ms to the first burst, so this tells whether that time is the SCT taking that
    # long to echo, or the wait not returning on it.
    prof = B.mon(tx, "dmr2 stat", read_secs=25, idle_gap=6) or ""
    for ln in prof.splitlines():
        # match BOTH spellings: an older build prints arm-echo-ms, and a filter that silently matches nothing is
        # indistinguishable from a radio that said nothing.
        if re.search(r"arm-echo-(polls|ms)|txarm-steps|tx_key:|enter-steps", ln):
            ctx.log("    " + ln.strip()[:170])

    stat = B.mon(tx, "sct tape stat", read_secs=12, idle_gap=5) or ""
    for ln in stat.splitlines():
        if "tape" in ln or "LOST" in ln:
            ctx.log("    " + ln.strip()[:150])


    # The dump is paged at 512 records: `sct tape dump` defaults to n=512 and its header says so ("TAPE n=3000
    # lost=2022 [0..512]"); 3000 records need SIX pages, and reading one page as the whole tape misses the TX arm.
    # Note: `parse_num` is HEX by default (R-M5): `sct tape dump 0 512` asks for n=0x512=1298, not 512. Decimal needs
    # the `d` prefix.
    m = re.search(r"records=(\d+)", stat)
    total = int(m.group(1)) if m else 3000
    PAGE = 512
    dump, got = C.tape_dump_paged(tx, total, PAGE)       # the one paged reader (newline-joined pages, _common T36)
    if got < (total + PAGE - 1) // PAGE:
        ctx.log("    ⚠ page %d returned no records — the walk stopped there" % got)
    ctx.log("  tape: %d records requested in %d page(s)" % (total, (total + PAGE - 1)//PAGE))
    path = os.path.join(ctx.dir, "tape_keydown.txt")
    open(path, "w").write(dump)
    ctx.log("  tape saved: %s (%d bytes of console)" % (path, len(dump)))
    B.mon(tx, "sct tape off", read_secs=8, idle_gap=4)

    # ---- analyse with a stateless scan, not a re-framer ----------------------------------------
    # A re-framer walks `i += 5 + len` from each sync: it is STATEFUL, so one mis-parsed length desyncs every frame
    # after it AND IT CANNOT TELL (it can skip a 0x43 burst and still report a self-consistent histogram). A
    # stateless byte-pattern scan holds no state and cannot desync. The real frame layout is {sync, len_hi, len_lo,
    # TYPE, FIELD, ...}; a parser that omits the TYPE byte mis-labels the field.
    rows = []
    for ln in dump.replace("\r", "\n").split("\n"):
        m = re.match(r"\s*(\d+)\s+(\d+)\s+([OI])\s+([0-9a-fA-F]{2})\s*$", ln)
        if m:
            rows.append((int(m.group(1)), int(m.group(2)), m.group(3), int(m.group(4), 16)))
    if not rows:
        ctx.log("  ⛔ the dump parsed to ZERO records — the console read failed, not the radio.")
        return 1
    tms, acc = {}, 0
    for i, dt, _d, _b in rows:
        acc += dt if dt < 1000000 else 0      # the first record carries a huge dt; ignore it
        tms[i] = acc / 1000.0
    out = [(i, b) for i, _dt, d, b in rows if d == "O"]
    bs  = [b for _, b in out]

    # Positive containment, on the RAW bytes: WORK_MODE=0x02 is the last field of the TX arm and the LC group follows
    # it. Searching re-framed text for this anchor can report "window missed the TX arm" when the anchor is in the
    # window and only the parser lost it.
    anchor = any(bs[k] == 0x18 and bs[k+1] == 0x02 for k in range(len(bs)-1))
    ctx.log("  window check (raw scan): TX-arm anchor WORK_MODE 0x18=02 %s"
            % ("PRESENT" if anchor else "ABSENT — this run cannot answer the question"))

    ctx.log("-- THE 0x43 BURSTS ON THE WIRE (stateless scan) --")
    BURST = {0x01: "filler", 0x11: "VOICE LC HEADER", 0x02: "terminator",
             0x00: "PI header", 0x1f: "keyid:alg"}
    seen = []
    for k in range(len(bs) - 3):
        if bs[k] == 0x43 and bs[k+1] in BURST:
            seen.append(bs[k+1])
            ctx.log("    t=%8.1f ms  rec %5d  43 %02x len=%02x  %s"
                    % (tms.get(out[k][0], 0.0), out[k][0], bs[k+1], bs[k+2], BURST[bs[k+1]]))
    ctx.log("  sequence: %s" % (" ".join("%02x" % f for f in seen) or "(none)"))
    ctx.log("  STOCK, same capture shape (a stock encrypted key-down capture):")
    ctx.log("    encrypted  01 01 00 1f 11      plain (the stock key sequence)  01 01 01 11")
    if 0x11 not in seen:
        ctx.log("  ⛔ NO VOICE LC HEADER (0x11) ON THE WIRE — an MCU-side defect.")
        return 1
    ctx.log("  ✅ the Voice LC header IS on the wire. If it is not on the AIR, the MCU is exonerated")
    ctx.log("     and the question is the SCT's handling of this burst.")
    return 0

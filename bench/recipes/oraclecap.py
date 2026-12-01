"""oraclecap — capture what OUR TX AIRS on the stock oracle (STREAMED), to localise the block loss TX-vs-RX.

Why: the control transport can land the data HEADER but only 1 of 4 rate-1/2 blocks at the RX, deterministically
(n=4), and two monitors cannot answer the question that leaves: does the TRANSMITTER even AIR 4 blocks, or does its
SCT modulate only 1? The oracle (a stock D878 running the STREAMING iocap image, d878_app_iocap.bin, built STREAM=1
TRIG=full) is a second, independent receiving SCT. It STREAMS every SCT<->MCU record over USB; when it receives our
TX, the inbound field-0x77 / TYPE-0x30 deliveries appear, and counting those with FrameProperty 0x07 = data blocks a
stock receiver demodulated off the air. Same SCT firmware as our RX: if the oracle ALSO sees ~1 block the loss is on
the air (TX-SIDE); if 4, our monitor RX is the one dropping them.

Note: the image must be the stocktx one, built by build_sctcap_d878_iocap.py (STREAM=1 TRIG=full): it arms at
ARM_OFF=0x0700F000 exactly as iocap_stream.py expects, uses the 40-byte record format iocap_decode reads, and is the
image stocktx captures (931 records / 5 s). An inbound-ring image writes ring magic a11846aa, which iocap_decode
REFUSES; an image with no 0x0700F000 arm hook leaves iocap_stream.py's arm read finding nothing (`arm: FAILED`, 0
records).

INSTRUMENT VALIDATION FIRST (mode=voice): the oracle receives on its own codeplug channel (440.000 DMR CC1). A voice
TX is the known-good input: if the stream shows voice deliveries, the oracle IS receiving on our channel and a ctl
result is meaningful; if not, the empty stream is a channel/RX reason, not "the TX aired nothing". Run voice FIRST.

FLOW (mirrors stocktx): spawn iocap_stream.py streaming to a raw file for a window; after it arms
(a CPS session + re-enumeration, ~arm s), OUR TX sends; the stream keeps recording; then decode.
The recipe never keys the oracle; only our monitor TX does, and encrypted/control emissions go to the dummy
load. Nothing is written to the oracle.

Oracle state: must be flashed with d878_app_iocap.bin (STREAM=1 TRIG=full) and powered up in RX on
440 DMR CC1. Flash it with `benchctl run flash who=oracle bin=<...>/d878_app_iocap.bin` (oracle in
update/DFU mode; nothing to press after the transfer).

Args: mode=voice|ctl (default voice)   secs=6 (TX hold)   paylen=14 (ctl payload bytes, HEX)
      keys=1 gap=20 — (voice) key `keys` overs `gap` s apart inside ONE stream window, then count the oracle's
               per-over LC deliveries: FrameProperty 0x01 = the voice LC header (one per over), 0x00 = the PI header.
               The stock receiver's PI rate, at the cadence where our receiver loses it, is the control for PI loss.
      arm=60 (stream arming window, s)
      hackrf=1 (ctl only) — ALSO capture the same transmission on the HackRF and decode it with the
               validated chain (hackrf_transfer -> gr_demod.py -> dsd-fme -fs -Z), then print, per
               block, what was AIRED (HackRF) beside what the stock oracle RECEIVED, with each side's
               whole-message ETSI CRC-32 verdict. The oracle's flagged last block can be a CRC-32 failure whose bad
               octets sit in EARLIER blocks and REPEAT bit-for-bit; this says whether those bits were wrong on the air
               (TX) or went wrong in the receiver.
               hsecs=14 (capture length)  lna=/vga= (default benchlib.gain_for(TX))  keep=1 keeps the IQ
      txapc=<vlow|low|...>|link|<hex> — cap the TX's APC for the run (_common.txapc_cap, as paircap; restored after).
               the one-variable test of receiver OVERLOAD: a front end saturated at Low must corrupt
               LESS at the realistic-link level.
      txonly=1 THE TX TRUTH TEST: no receiver; who=tx|rx (default both) sends n=5 `ctl send <paylen>`, each
               HackRF-captured (lna=16 vga=10, capqual first) and scored bit-exact vs the sender's own txbuf + zero pad
               + the ETSI CRC-32. freq=440000 hsecs=10
      selftest=1 — no radio: proves the CRC-32 and the dsd-fme block parser on recorded vectors,
               including that a one-bit fault FAILS (R-C3).
      THE RECEIVER UNDER TEST: is one radio's poor reception of another the firmware or the unit?
      from=tx|rx — which bench radio SENDS (default tx). The other radio is the RECEIVER, and it is either:
      target=<role> — that radio is ON STOCK (the iocap stream image): it is the oracle, found by ITS USB port
               (stocktx.oracle_port), and benchctl skips its preflight (STOCK_TARGET). Scored: the CRC-32 of the
               blocks its stock SCT delivered.   — or, with from=rx and NO target —
               the receiver is our MONITOR: no stream; scored on its `ctl` counter DELTAS (msgs / ok / reject).
               Same message, same HackRF capture, same CRC-32 of the AIRED message ⇒ an A/B on the receiver only.
      oracle=1 — with from=rx: the receiver is the THIRD radio (the stock oracle, by elimination) instead of our monitor.
      freq=<kHz> — DECIMAL kHz the sender + HackRF tune (default 440000; the oracle stays on ITS channel,
               e.g. a stock channel of 436325).
      pwr=<lvl> — `ctl pwr <lvl>` on the sender for the run (restored to auto after; tsair used mid).
      The HackRF capture must pass `bench.py capqual` BEFORE any decode is read (the SOP; capqual() below,
      shared with ctlqual tsair).
"""
import os, re, subprocess, sys, time
if __name__ == "__main__":                       # the offline --selftest from the REPO layout (the bench host deploys flat)
    _here = os.path.dirname(os.path.abspath(__file__))
    sys.path[0:0] = [_here, os.path.dirname(_here), os.path.join(os.path.dirname(os.path.dirname(_here)), "tools")]
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import benchctl as B
import benchlib as BL

RX_REQUIRED = False
STOCK_TARGET = True          # target=tx|rx: that radio is on STOCK (the oracle) — benchctl skips ITS preflight
HOME   = B.HOME             # the bench directory: deploy.sh installs the iocap tools there
DECODE = os.path.join(HOME, "iocap_decode.py")
RECSZ  = 40         # a capture record is 40 bytes in every iocap image (iocap_stream/iocap_decode agree)

RX = re.compile(r"HPI-RX\s+len=(\d+)\s+type=([0-9a-f]{2})\s+field=([0-9a-f]{2})\s+([0-9a-f]+)")


def _decode(ctx, raw, tag):
    """Decode the streamed raw; return (text, list-of-field77-records). Tries plain then --flat."""
    for extra in ([], ["--flat"]):
        r = subprocess.run(["python3", DECODE] + extra + [raw], capture_output=True, text=True, timeout=180)
        txt = (r.stdout or "") + (r.stderr or "")
        if "REFUSED" not in txt or extra:
            break
    open(ctx.artifact("oracle_%s.txt" % tag), "w").write(txt)
    f77 = [m.groups() for m in RX.finditer(txt) if m.group(3) == "77"]
    return txt, f77


def _fp_hist(f77):
    """field-0x77 payload carries {cc, 0x43, FrameProperty, len, ..}: the byte after the first 0x43
    is the FrameProperty (0xBD preamble, 0x06 header, 0x07 block, 0x02 terminator)."""
    fps, hist = [], {}
    for _l, _t, _f, hx in f77:
        b = bytes.fromhex(hx); i = b.find(0x43)
        fp = b[i + 1] if (0 <= i < len(b) - 1) else None
        fps.append(fp)
        if fp is not None:
            hist[fp] = hist.get(fp, 0) + 1
    return fps, hist


# ── the DMR whole-message CRC-32, HackRF capture, and the per-block comparison ─────────────
LAB   = HOME
WORK  = os.path.expanduser("~/captures/bench")
RATE  = 4000000              # paircap's rate; gr_demod is told the same
IFO   = 250000               # park the carrier off the HackRF's DC/LO leakage (paircap, benchlib.dc_guard_ok)


def dmr_crc32_ok(payload):
    """ETSI TS 102 361-1 confirmed-data CRC-32 over the reassembled 10-octet payloads: octet PAIRS swapped,
    poly 0x04C11DB7, init 0, MSB-first, no final XOR, carried LITTLE-endian in the last 4 octets. Fitted
    on 14 all-clean oracle receptions: exactly this variant passes all 14, no other comes close."""
    if len(payload) < 6:
        return False
    return _dmr_crc32(payload[:-4]) == bytes(payload[-4:])


def _dmr_crc32(body):
    """The 4 CRC octets dmr_crc32_ok expects after `body` (the same variant; split out so the selftest can BUILD a message)."""
    u = bytearray(body)
    for i in range(0, len(u) - 1, 2):
        u[i], u[i + 1] = u[i + 1], u[i]
    c = 0
    for b in u:
        c ^= b << 24
        for _ in range(8):
            c = ((c << 1) ^ 0x04C11DB7) & 0xFFFFFFFF if c & 0x80000000 else (c << 1) & 0xFFFFFFFF
    return c.to_bytes(4, "little")


PDU = re.compile(r"DMR PDU Payload ((?:\[[0-9A-F]{2}\])+)")


def dsd_blocks(txt):
    """-> list of messages, each a list of 10-octet block payloads, from `dsd-fme -fs -Z` text. A 12-octet
    payload line is a data HEADER and starts a message; 10-octet lines after it are its rate-1/2 blocks."""
    return [blks for _hdr, blks in dsd_messages(txt)]


def dsd_messages(txt):
    """The same parse, keeping each message's 12-octet data HEADER (octets 2-4 destination, 5-7 source
    LLID, ETSI TS 102 361-1) so a capture with BOTH radios on the channel can say who sent what. One parser:
    dsd_blocks() is this minus the header."""
    msgs, cur, hdr_next = [], None, False
    for ln in re.sub(r"\x1b\[[0-9;]*m", "", txt).splitlines():
        if "Data Header" in ln:
            hdr_next = True; continue                   # the NEXT 12-octet payload is this header
        m = PDU.search(ln)
        if not m:
            continue
        b = bytes(int(x, 16) for x in re.findall(r"\[([0-9A-F]{2})\]", m.group(1)))
        if len(b) == 12:
            if hdr_next:
                cur = []; msgs.append((b, cur))
            else:
                cur = None                              # a terminator/LC payload ends the message
            hdr_next = False
        elif len(b) == 10 and cur is not None:
            cur.append(b)
    return [(h, blks) for h, blks in msgs if blks]


def oracle_blocks(raw):
    """-> list of messages from the oracle's raw stream: each {'fp': [FrameProperty..], 'blk': [10-octet
    payloads by DBSN]}. The decoded text truncates records to 12 bytes; the raw holds the whole burst."""
    sys.path.insert(0, HOME)
    import iocap_decode as D
    recs, _ = D.flat_records(open(raw, "rb").read())
    msgs, cur = [], None
    for _n, r in recs:
        tag = r[0]
        if not (6 <= tag <= 0x7F and r[1:4] == b"\x84\xa9\x61"):
            continue
        pkt = r[1:1 + min(tag, 35)]
        if len(pkt) <= 11 or pkt[6] != 0x77 or pkt[8] != 0x43:
            continue
        fp, body = pkt[9], bytes(pkt[11:11 + pkt[10]])
        if fp & 0x0F == 0x06:
            cur = {"fp": [], "blk": {}}; msgs.append(cur)
        elif fp & 0x0F == 0x07 and cur is not None and len(body) >= 12:
            cur["fp"].append(fp); cur["blk"][(body[0] >> 1) & 0x7F] = (fp, body[2:12])
    return msgs


def _hackrf_start(ctx, iq, secs, lna, vga, khz=440000):
    import _common as C                                  # the run-owned capture (hackrf_rx)
    lo_hz = khz * 1000 - IFO
    ctx.log("  HackRF: LO %.3f MHz (carrier at %+d Hz), %d s, l%s/g%s -> %s" % (lo_hz / 1e6, IFO, secs, lna, vga, iq))
    return C.hackrf_rx(ctx, ["toolbox", "run", "hackrf_transfer", "-r", iq, "-f", str(lo_hz), "-s", str(RATE),
                             "-n", str(RATE * secs), "-l", str(lna), "-g", str(vga), "-a", "0"], secs + 30,
                            cwd=LAB, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)


def _hackrf_decode(ctx, iq, overs=None):
    """IQ -> gr_demod WAV -> dsd-fme text. overs=<artifact name>: gr_demod also prints one `OVER {json}` per over
    (the sender's carrier offset / deviation per over, gr_demod.over_stats) and its whole output is kept as that artifact."""
    wav = iq[:-3] + ".wav"
    r1 = subprocess.run(["toolbox", "run", "python3", "gr_demod.py", iq, wav, "--rate", "4e6", "--bw", "7000",
                         "--sym", "4800", "--if-offset", str(IFO)] + (["--overs"] if overs else []),
                        cwd=LAB, capture_output=True, text=True, timeout=600)
    if overs:
        open(ctx.artifact(overs), "w").write((r1.stdout or "") + (r1.stderr or ""))
    for ln in ((r1.stdout or "") + (r1.stderr or "")).splitlines()[-3:]:
        ctx.log("    gr_demod: " + ln.strip()[:160])
    r2 = subprocess.run(["toolbox", "run", "dsd-fme", "-fs", "-Z", "-i", wav, "-o", "/dev/null"],
                        cwd=LAB, capture_output=True, text=True, timeout=600)
    txt = (r2.stdout or "") + (r2.stderr or "")
    open(ctx.artifact("hackrf_dsd.txt"), "w").write(txt)
    try:
        os.remove(wav)
    except OSError:
        pass
    return txt


def capqual(ctx, iq):
    """The HackRF SOP gate: `bench.py capqual` must pass on the IQ before ANY decode of it is believed (gain, IF
    offset, clip). -> True if it qualified. ONE implementation: ctlqual's tsair calls this too."""
    q = subprocess.run(["toolbox", "run", "python3", "bench.py", "capqual", iq, "--if-offset", str(IFO)],
                       cwd=LAB, capture_output=True, text=True, timeout=900)
    for ln in ((q.stdout or "") + (q.stderr or "")).splitlines():
        if any(k in ln for k in ("ampmax", "CAPQUAL", "VOID", "offset", "margin")):
            ctx.log("     " + ln.strip()[:300])
    return q.returncode == 0


def _compare(ctx, air, orc):
    """Per block: AIRED (HackRF) vs RECEIVED (oracle), and each side's CRC-32. The verdict this exists for."""
    if not air:
        ctx.log("  ⚠ HackRF decoded NO data message — no TX-side verdict this trial (see hackrf_dsd.txt).")
        return None
    if not orc:
        ctx.log("  ⚠ the oracle captured no data message — no RX-side comparison this trial.")
        return None
    a = air[-1]
    # Pair by content, not by position: a 60 s stream also holds the sender's BACKGROUND messages, and the last
    # message can be one of those (2 of 6 trials: block 0 '40 00 00 00…' against the ctl-send's '01 00 00 00…').
    # The oracle message sharing the most identical blocks with the aired one is the same transmission.
    o = max(orc, key=lambda m: sum(1 for k, (_fp, b) in m["blk"].items() if k < len(a) and b == a[k]))
    ctx.log("  oracle held %d message(s) in the stream; comparing the one that matches the aired message" % len(orc))
    n = max(len(a), len(o["blk"]))
    apl = b"".join(a) if len(a) == n else None
    opl = b"".join(o["blk"][k][1] for k in range(n)) if sorted(o["blk"]) == list(range(n)) else None
    a_ok = dmr_crc32_ok(apl) if apl else None
    o_ok = dmr_crc32_ok(opl) if opl else None
    ctx.log("  per block  AIRED (HackRF)            RECEIVED (stock oracle)      ")
    for k in range(n):
        ab = a[k] if k < len(a) else None
        ob = o["blk"].get(k)
        diff = ""
        if ab and ob:
            d = [i for i in range(10) if ab[i] != ob[1][i]]
            diff = ("  differs @%s xor %s" % (d, " ".join("%02x" % (ab[i] ^ ob[1][i]) for i in d))) if d else "  same"
        ctx.log("   blk%d  %s  %s fp=%s%s" % (k, ab.hex() if ab else "-" * 20, ob[1].hex() if ob else "-" * 20,
                                             ("%02x" % ob[0]) if ob else "--", diff))
    ctx.log("  CRC-32: AIRED %s   RECEIVED %s" % ({True: "PASS", False: "FAIL", None: "n/a"}[a_ok],
                                                  {True: "PASS", False: "FAIL", None: "n/a"}[o_ok]))
    if a_ok is True and o_ok is False:
        ctx.log("  ⇒ RX-SIDE: the air carried a CRC-good message; the stock receiver corrupted it.")
    elif a_ok is False:
        ctx.log("  ⇒ TX-SIDE (or HackRF SNR): the AIRED message already fails its CRC-32 — check the xor above.")
    elif a_ok and o_ok:
        ctx.log("  ⇒ clean both sides this trial.")
    return a_ok, o_ok


def _selftest(ctx):
    """R-C3: known-good vectors from real captures, and a fault that must FAIL."""
    good = bytes.fromhex("010000000100000014c0c1c2c3c4c5c6c7c8c9cacbcccdcecfd0d1d2d375abd53d6de910420000"
                         "00000000000000bf1d5c9a")                       # 3 clean receptions
    bad  = bytearray(good); bad[11] ^= 0x40                               # c2->82, the repeating flip
    dsd = ("Slot 1 Data Header - Group\n DMR PDU Payload [C3][49][00][00][09][8A][D3][49][85][28][54][AF]\n"
           " DMR PDU Payload [01][00][00][00][0B][00][00][00][14][C0]\n DMR PDU Payload [C1][C2][C3][C4][C5][C6][C7][C8][C9][CA]\n")
    _tx = bytes(range(1, 15))                                              # 14 octets -> 2 blocks: 14 + 2 pad + CRC
    _msg = _tx + bytes(2) + _dmr_crc32(_tx + bytes(2))
    _blk = lambda m: [m[i:i + 10] for i in range(0, len(m), 10)]
    ok = True
    for name, cond in (("CRC-32 passes a clean reception", dmr_crc32_ok(good)),
                       ("CRC-32 FAILS the repeating one-bit flip", not dmr_crc32_ok(bytes(bad))),
                       ("CRC-32 FAILS a truncated payload", not dmr_crc32_ok(good[:-1])),
                       ("dsd-fme parser: 1 message, 2 blocks", [len(m) for m in dsd_blocks(dsd)] == [2]),
                       ("dsd-fme parser: block 1 = c1..ca", dsd_blocks(dsd)[0][1] == bytes(range(0xc1, 0xcb))),
                       ("dsd-fme parser: a terminator LC ends the message; a stray block after it attaches to nothing",
                        [len(m) for m in dsd_blocks(dsd + " DMR PDU Payload [00][00][00][00][00][09][8A][D3][49][59][43][3E]\n"
                                                          " DMR PDU Payload [11][22][33][44][55][66][77][88][99][AA]\n")] == [2]),
                       ("txtruth: a message aired exactly as its txbuf (pad + CRC-32) is EXACT",
                        _txtruth_judge(_tx, _blk(_msg))[0]),
                       ("txtruth: one flipped payload bit is NOT exact",
                        not _txtruth_judge(_tx, _blk(bytes([_msg[0] ^ 1]) + _msg[1:]))[0]),
                       ("txtruth: an aired message SHORTER than the txbuf is not exact (and does not raise)",
                        not _txtruth_judge(_tx + _tx, _blk(_msg))[0]),
                       ("txtruth rc: a radio that aired every message WRONG fails the run",
                        _txtruth_rc({"a": {"exact": 0, "wrong": 3, "unseen": 0}}) == 1),
                       ("txtruth rc: exact and no wrong passes; one wrong fails",
                        _txtruth_rc({"a": {"exact": 3, "wrong": 0}}) == 0 and _txtruth_rc({"a": {"exact": 3, "wrong": 1}}) == 1)):
        ctx.log("  [%s] %s" % ("PASS" if cond else "FAIL", name)); ok = ok and cond
    ctx.log("  oraclecap selftest: %s" % ("PASS" if ok else "FAILED"))
    return 0 if ok else 1


def _src_id(sid):
    """The radio's DMR id (source LLID of its data headers), from `dmrid`; None if unreadable."""
    m = re.search(r"src ID\s+(\d+)", B.mon(sid, "dmrid", read_secs=6) or "")
    return int(m.group(1)) if m else None


def _ctl_counts(sid):
    """The receiving MONITOR's control-plane counters (`ctl`): {ok, reject, auth, parked, msgs} or None."""
    t = B.mon(sid, "ctl", read_secs=8) or ""
    a = re.search(r"rx ok=(\d+) reject=(\d+) \(auth=(\d+)", t)
    b = re.search(r"burst: parked=(\d+) drop=(\d+) trunc=(\d+) notours=(\d+) msgs=(\d+)", t)
    if not (a and b):
        return None
    return {"ok": int(a.group(1)), "reject": int(a.group(2)), "auth": int(a.group(3)),
            "parked": int(b.group(1)), "msgs": int(b.group(5))}


TXBUF = re.compile(r"txbuf\[(\d+)\]:((?: [0-9a-fA-F]{2})*)")


def _txtruth_judge(txb, blocks):
    """One aired message (its decoded 10-octet blocks) against the txbuf the radio handed the SCT -> (exact, crc_ok, bad_blocks).
    An aired message SHORTER than the txbuf (another message decoded, or blocks lost) is simply not exact; it must not
    raise on a negative pad length."""
    a = b"".join(blocks)
    pad_n = len(blocks) * 10 - 4 - len(txb)
    crc = dmr_crc32_ok(a)
    ok = pad_n >= 0 and a[:len(txb)] == txb and a[len(txb):len(blocks) * 10 - 4] == bytes(max(0, pad_n)) and crc
    bad = sorted({k // 10 for k in range(min(len(a), len(txb))) if a[k] != txb[k]})
    return ok, crc, bad


def _txtruth_rc(rows):
    """The run's verdict IS the TX truth: any message aired WRONG fails it, and a radio with no EXACT message
    proved nothing (a verdict that passes whenever every row has any outcome at all would pass an all-wrong radio)."""
    return 0 if all(v["exact"] > 0 and v["wrong"] == 0 for v in rows.values()) else 1


def _txtruth(ctx, args):
    """THE TX TRUTH TEST, with no receiver radio at all. Each bench radio in turn sends n control
    messages (`ctl send <paylen>`); the HackRF records each one (capqual first, the SOP), gr_demod + dsd-fme decode
    it, and the aired message is scored against what the sender MEANT: its own `ctl` txbuf (the message bytes it
    handed the SCT), zero padding, and the ETSI CRC-32 the SCT appended. exact = every aired octet as intended."""
    n = max(1, min(int(args.get("n", "5")), 20))
    paylen = args.get("paylen", "14")
    khz = int(args.get("freq", "440000"))
    hsecs = max(6, min(20, int(args.get("hsecs", "10"))))
    who = {"tx": [B.TX_ID], "rx": [B.RX_ID]}.get(args.get("who", ""), [B.TX_ID, B.RX_ID])
    rows = {}
    for snd in who:
        B.mon(snd, "rf freq %d" % khz, read_secs=12)
        lna = args.get("lna", "16"); vga = args.get("vga", "10")
        sid_ = _src_id(snd)
        t = rows[snd] = {"exact": 0, "wrong": 0, "crcbad": 0, "unseen": 0, "void": 0, "bad_blocks": {}}
        for i in range(n):
            os.makedirs(WORK, exist_ok=True)
            iq = "%s/txtruth_%d.iq" % (WORK, int(time.time()))
            cap = _hackrf_start(ctx, iq, hsecs, lna, vga, khz)
            time.sleep(2.0)
            B.mon(snd, "ctl send %s" % paylen, read_secs=25, idle_gap=3.0)
            m = TXBUF.search(B.mon(snd, "ctl", read_secs=8) or "")
            txb = bytes.fromhex(m.group(2).replace(" ", "")) if m else None
            try:
                cap.communicate(timeout=hsecs + 90)
            except Exception:
                ctx.procs.kill(cap)   # kills the process group and the in-container capture
            if not txb or not capqual(ctx, iq):
                t["void"] += 1
                ctx.log("    %s #%d: VOID (%s)" % (snd, i, "no txbuf" if not txb else "capture failed capqual"))
            else:
                air = [b for h, b in dsd_messages(_hackrf_decode(ctx, iq)) if sid_ is None or int.from_bytes(h[5:8], "big") == sid_]
                if not air:
                    t["unseen"] += 1
                    ctx.log("    %s #%d: not decoded on air" % (snd, i))
                else:
                    nb = len(air[-1])
                    ok, crc, bad = _txtruth_judge(txb, air[-1])
                    t["exact" if ok else "wrong"] += 1
                    if not crc:
                        t["crcbad"] += 1
                    for b_ in bad:
                        t["bad_blocks"][b_] = t["bad_blocks"].get(b_, 0) + 1
                    ctx.log("    %s #%d: %d-octet message, %d blocks aired — %s%s" % (snd, i, len(txb), nb,
                            "EXACT, CRC-32 ok" if ok else "⛔ DIFFERS", "" if ok else " (blocks %s, CRC-32 %s)" % (bad, "ok" if crc else "BAD")))
            try:
                os.remove(iq)
            except OSError:
                pass
        ctx.log("  %s TX: exact %d / wrong %d (CRC-32 bad %d) / not decoded %d / VOID %d of %d" %
                (snd, t["exact"], t["wrong"], t["crcbad"], t["unseen"], t["void"], n))
    ctx.record(rx_required=False, kind="oraclecap-txtruth", relayed=1,
               rows={k: {kk: vv for kk, vv in v.items()} for k, v in rows.items()})
    return _txtruth_rc(rows)


def run(ctx, args):
    if args.get("txonly", "0") == "1":
        return _txtruth(ctx, args)
    mode   = args.get("mode", "voice")
    secs   = min(int(args.get("secs", "6")), 20)
    paylen = args.get("paylen", "14")
    arm    = int(args.get("arm", "60"))
    if args.get("selftest", "0") not in ("0", ""):
        return _selftest(ctx)
    hackrf = args.get("hackrf", "0") not in ("0", "") and mode == "ctl"
    hsecs  = max(6, min(30, int(args.get("hsecs", "14"))))
    keep   = args.get("keep", "0") not in ("0", "")
    if mode not in ("voice", "ctl"):
        ctx.log("mode= must be voice or ctl (got %r)" % mode); return 1
    frm, target = args.get("from", "tx"), args.get("target", "")
    if frm not in ("tx", "rx") or target not in ("", "tx", "rx") or target == frm:
        ctx.log("from= must be tx|rx and target= (the radio on stock) must be the OTHER role (got from=%r target=%r)"
                % (frm, target)); return 1
    snd = B.TX_ID if frm == "tx" else B.RX_ID
    rcv = B.RX_ID if frm == "tx" else B.TX_ID
    # Receiver = a stock oracle (the default: the third radio, by elimination; or target=<role>, a bench radio on
    # stock, by ITS port) — or, with from=rx and no target, our MONITOR (scored on its counters, no stream).
    # oracle=1 — with from=rx: the receiver is the THIRD radio (the stock oracle, by elimination), NOT our monitor. The
    # transmitter-vs-receiver decider: does a different stock receiver take the sender's messages clean?
    third = args.get("oracle", "0") not in ("0", "")
    on_monitor = frm == "rx" and not target and not third
    if on_monitor and mode != "ctl":
        ctx.log("the MONITOR receiver is scored on control messages only — use mode=ctl"); return 1
    dev = None
    if target:
        import stocktx
        # a REMOTE target has no local port: stocktx.stream_start streams it on its own host.
        dev = "remote" if BL.remote_of(rcv) else stocktx.oracle_port(target)
        if not dev:
            ctx.log("  ⛔ target=%s (%s) is not enumerated as a GD32 VCP — is it on the stock iocap image and powered?"
                    % (target, rcv)); return 1
        ctx.log("  oracle = %s (%s, on STOCK) on %s; sender %s" % (target, rcv, dev, snd))
    elif not on_monitor:
        dev, why = BL.oracle_dfu_dev([B.TX_ID, B.RX_ID])
        if not dev:
            ctx.log("  ⛔ cannot identify the oracle port: %s" % why); return 1
        ctx.log("  oracle on %s (by elimination against %s / %s)" % (dev, B.TX_ID, B.RX_ID))
    else:
        ctx.log("  receiver = %s on OUR MONITOR (scored on its ctl counter deltas); sender %s" % (rcv, snd))

    import _common as C
    # txapc= caps the SENDER, which with from=rx is the RX radio, not TX_ID
    ok_, txapc = C.txapc_cap(ctx, args.get("txapc"), snd)
    if not ok_:
        return 1
    pwr = args.get("pwr")
    try:
        if pwr:
            r = " ".join((B.mon(snd, "ctl pwr %s" % pwr, read_secs=6) or "").split())
            ctx.log("  sender ctl pwr %s -> %s" % (pwr, r[:70]))
        return _run_capture(ctx, args, mode, secs, paylen, arm, hackrf, hsecs, keep, dev, snd, rcv, on_monitor)
    finally:
        if pwr:
            r = " ".join((B.mon(snd, "ctl pwr auto", read_secs=6) or "").split())
            ctx.log("  sender ctl pwr restored: %s" % ("auto" if "AUTO" in r else "⚠ " + r[:60]))
        if txapc:
            C.txapc_restore(ctx, snd)


def _run_capture(ctx, args, mode, secs, paylen, arm, hackrf, hsecs, keep, dev, snd, rcv, on_monitor):
    vkeys  = max(1, min(12, int(args.get("keys", "1"))))      # voice overs in one window
    vgap   = max(0, min(120, int(args.get("gap", "20"))))
    khz = int(args.get("freq", "440000"))         # DECIMAL kHz (R-M5: `rf freq` parses decimal too)
    r = B.mon(snd, "rf freq %d" % khz, read_secs=12) or ""
    ctx.log("  sender rf freq %d -> %s" % (khz, " ".join(r.split())[:70]))
    if "LOCKED" not in r:
        ctx.log("  ⛔ the sender did not lock on %d kHz — nothing below would be on the oracle's channel" % khz); return 1
    if on_monitor:
        # The receiving MONITOR must be on the same channel: with only the sender tuned, a receiver left on its home
        # 440000 scores parked +0 at 436325, a receiver that cannot hear, not a result.
        r = B.mon(rcv, "rf freq %d" % khz, read_secs=12) or ""
        ctx.log("  receiver rf freq %d -> %s" % (khz, " ".join(r.split())[:70]))
        if "LOCKED" not in r:
            ctx.log("  ⛔ the receiver did not lock on %d kHz" % khz); return 1

    sp = _sf = raw = slog = None
    c0 = c1 = None
    if on_monitor and not hackrf:
        ctx.log("  ⛔ the MONITOR receiver needs hackrf=1 — its counters are only scored against what AIRED"); return 1
    if not on_monitor:
        import stocktx
        win  = arm + secs + 10 + ((vkeys - 1) * (secs + vgap + 12) if mode == "voice" else 0)
        if not stocktx.stream_fits(ctx, win, "oraclecap %s keys=%d secs=%d gap=%d" % (mode, vkeys, secs, vgap)):
            return 1                                       # the later overs would never be streamed
        ctx.log("")
        ctx.log("  streaming the oracle %d s (arm ~%ds, then the sender keys)…" % (win, arm))
        tgt = args.get("target") or None
        sp = stocktx.stream_start(ctx, tgt, win, "oracle_%s" % mode, dev=None if dev == "remote" else dev)
        if sp is None:
            return 1
        raw = sp["raw"]
        time.sleep(arm)                                    # arming: CPS session + re-enumeration

    cap = iq = None
    if mode == "voice":
        ctx.log("── VOICE (instrument check): sender keys dmr2 tx d%d — dummy load ──" % secs)
        for k in range(vkeys):
            if k:
                time.sleep(vgap)
            r = B.mon(snd, "dmr2 tx d%d" % secs, read_secs=secs + 30, idle_gap=3.0) or ""
            m = re.search(r"relayed=(\d+)\s+keyed=(\d+)ms", r)
            ctx.log("  sender voice %d/%d: %s" % (k + 1, vkeys, ("relayed=%s keyed=%sms" % m.groups()) if m else "(no epilogue)"))
    else:
        if hackrf:
            _lna, _vga = BL.gain_for(snd)
            os.makedirs(WORK, exist_ok=True)
            iq = "%s/oraclecap_%d.iq" % (WORK, int(time.time()))
            cap = _hackrf_start(ctx, iq, hsecs, args.get("lna", _lna), args.get("vga", _vga), khz)
            time.sleep(2.0)                                  # let the SDR settle (paircap's figure)
        if on_monitor:
            # Same window (R-M4): the counters are read INSIDE the HackRF capture (after it starts, and again as soon
            # as it ends), so every message they count is one the capture could see. Read before the start and after
            # the decode, the window is ~33 s against a 14 s capture (msgs +3 for 1 aired).
            c0 = _ctl_counts(rcv)
            ctx.log("  receiver ctl before: %s" % c0)
            if c0 is None:
                ctx.log("  ⛔ cannot read the receiving monitor's ctl counters — no score possible"); ctx.procs.kill(cap); return 1
        ctx.log("── CTL (the test): sender sends `ctl send %s` — dummy load ──" % paylen)
        r = B.mon(snd, "ctl send %s" % paylen, read_secs=25, idle_gap=3.0) or ""
        ctx.log("  sender ctl send: %s" % (" ".join(r.split())[:100] or "(no answer)"))
        if cap is not None:
            try:
                hout = (cap.communicate(timeout=hsecs + 90)[0] or b"").decode("utf-8", "replace")
            except Exception:
                ctx.procs.kill(cap); hout = "(hackrf_transfer killed after timeout)"
            hl = [l.strip() for l in hout.splitlines() if l.strip()]
            ctx.log("  hackrf_transfer rc=%s  %s" % (cap.returncode, " | ".join(hl[-2:])[:200]))
        if on_monitor:
            c1 = _ctl_counts(rcv)
            ctx.log("  receiver ctl after:  %s" % c1)

    air = None
    if iq and os.path.exists(iq):
        ctx.log("")
        ctx.log("── AIRED (HackRF, SOP: capqual before any decode) ──")
        if capqual(ctx, iq):
            # Only the SENDER's messages: the receiver (or a background job) may air its own on the same channel.
            msgs = dsd_messages(_hackrf_decode(ctx, iq))
            sid_ = _src_id(snd)
            air = [b for h, b in msgs if sid_ is None or int.from_bytes(h[5:8], "big") == sid_]
            ctx.log("  HackRF: %d data message(s) on air, %d from the sender (src %s)" % (len(msgs), len(air), sid_))
        else:
            ctx.log("  => VOID capture — the AIRED side is unknown this trial; nothing below is a TX verdict")
        if not keep:
            try:
                os.remove(iq)
            except OSError:
                pass

    if on_monitor:
        if c1 is None:
            return 1
        d = {k: c1[k] - c0[k] for k in c0}
        good = None
        if air is None:
            ctx.log("  ⚠ AIRED side unknown (VOID capture) — this trial does not judge the receiver")
        else:
            good = sum(1 for a in air if dmr_crc32_ok(b"".join(a)))
            ctx.log("  AIRED by the sender in the window: %d message(s), CRC-32 good %d (blocks %s)"
                    % (len(air), good, [len(a) for a in air]))
        ctx.log("  RECEIVED (our monitor %s, same window): msgs %+d  ok %+d  reject %+d (auth %+d)  parked %+d"
                % (rcv, d["msgs"], d["ok"], d["reject"], d["auth"], d["parked"]))
        if good and d["parked"] == 0:
            ctx.log("  ⇒ ⛔ INVALID: the receiver parked NO burst — it was not listening on this channel (not a result)")
        elif good:
            ctx.log("  ⇒ monitor receiver: %d of %d CRC-good aired message(s) opened (ok), %d refused, %d never assembled"
                    % (min(d["ok"], good), good, d["reject"], max(0, good - d["ok"] - d["reject"])))
        elif good == 0:
            ctx.log("  ⇒ nothing CRC-good aired — this trial does not judge the receiver")
        ctx.record(rx_required=False, kind="oraclecap-ctl-monitor", relayed=1, sub_frames=good or 0,
                   rx_answered=bool(good) and d["ok"] >= 1)
        return 0

    stocktx.stream_finish(ctx, sp)
    nrec = os.path.getsize(raw) // RECSZ if os.path.exists(raw) else 0
    ctx.log("  captured %d records total" % nrec)
    if nrec == 0:
        ctx.log("  ⇒ NOTHING streamed — the oracle never armed (image not the stream build, or asleep). "
                "See stream log above.")
        return 1

    txt, f77 = _decode(ctx, raw, mode)
    ctx.log("  oracle field-0x77 (LC/data) deliveries: %d" % len(f77))
    if not f77:
        ctx.log("  ⇒ the oracle streamed records but NO 0x77 deliveries.")
        if mode == "voice":
            ctx.log("     VOICE arm: the oracle is not receiving the sender (channel/RX) — a ctl null would")
            ctx.log("     be meaningless. Fix reception before trusting the ctl arm.")
        return 1

    fps, hist = _fp_hist(f77)
    ctx.log("  oracle 0x77 FrameProperty sequence: %s"
            % " ".join(("0x%02x" % fp) if fp is not None else "??" for fp in fps))
    ctx.log("  FrameProperty histogram: %s"
            % "  ".join("0x%02x=%d" % (k, v) for k, v in sorted(hist.items())))
    n_hdr = hist.get(0x06, 0); n_blk = hist.get(0x07, 0)

    ctx.log("")
    if mode == "voice":
        # the voice LC HEADER is FrameProperty 0x01 (`43 01`); 0x11 is an embedded LC that can repeat within an over
        # (0x11=7 for 6 overs), so it is the wrong thing to count as "one per over".
        ctx.log("  per-over: voice headers (0x01)=%d  PI headers (0x00)=%d  for %d over(s) keyed"
                % (hist.get(0x01, 0), hist.get(0x00, 0), vkeys))
        ctx.log("  ⇒ ✅ oracle IS receiving the sender (%d 0x77 deliveries). A ctl result is now meaningful."
                % len(f77))
        ctx.record(rx_required=False, kind="oraclecap-voice", relayed=1, sub_frames=len(f77), rx_answered=True)
        return 0
    ctx.log("  ⇒ the ORACLE's stock SCT demodulated %d HEADER(s) and %d rate-1/2 BLOCK(s) off the air."
            % (n_hdr, n_blk))
    if air is not None:
        ctx.log("")
        ctx.log("── AIRED vs RECEIVED (HackRF decode vs the stock oracle, same transmission) ──")
        _compare(ctx, air, oracle_blocks(raw))
    if n_blk >= 4:
        ctx.log("     ⇒ the sender AIRS all 4 blocks — the loss is on OUR MONITOR's RX side.")
    elif n_blk <= 1:
        ctx.log("     ⇒ the sender airs only ~1 block (matches our monitor RX) — TX-SIDE: the transmitter's "
                "SCT is not modulating the later blocks.")
    else:
        ctx.log("     ⇒ partial (%d) — re-run; may be marginal RF rather than structural." % n_blk)
    ctx.record(rx_required=False, kind="oraclecap-ctl", relayed=1, sub_frames=n_blk, rx_answered=True)
    return 0


if __name__ == "__main__" and "--selftest" in sys.argv:
    # the pure-Python checks (CRC-32, the dsd-fme block parser, txtruth) run in the BUILD's recipe loop (R-C4) as well
    # as via `benchctl run oraclecap selftest=1`
    class _Ctx:
        log = staticmethod(print)
    sys.exit(_selftest(_Ctx()))

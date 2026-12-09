"""hrfsens — compare the two radios' RECEIVERS against ONE common source: the HackRF replaying a real DMR call.

Why: a sensitivity comparison that uses one radio as the other's transmitter is confounded by TX power: at the same
APC cap two radios' outputs can differ by 20–45 dB (one PA ~off below cap 0x18), so a "deaf" receiver can be a weak
transmitter. Matching their outputs on the TinySA does not work either (one clips it at its lowest caps, another
scatters ±15 dB per key). The clean experiment removes the radios' transmitters entirely: the HackRF loops ONE
recorded DMR call (iqreplay.py output) at a stepped TX gain, and BOTH radios listen to it AT THE SAME TIME
(`dmr2 rx d<secs>` on each, in parallel). Same signal, same instant, so any difference is the receivers (plus their
positions: swap the radios between two runs to cancel that).

PER STEP: HackRF -x <gain> for the listen window; each radio reports rx-delivered (SCT voice deliveries — counted
before any decryption, so the call's addressing/encryption cannot zero it) and its last published 0x1B (rssi=).
CONTROL first AND last (R-P3): a step with the HackRF OFF must deliver 0 on both. A run where NEITHER radio
delivers at the highest gain is VOID (the stimulus, not the receivers).

The HackRF runs under `timeout` INSIDE the toolbox, so it stops by itself: killing a toolbox wrapper can leave the
child transmitting.

Args: freq=440000 (DECIMAL kHz — the signal lands here; the HackRF LO is 250 kHz below, iqreplay's IF offset)
      gains=40,30,20,15,10,5,0 (HackRF TX VGA -x, dB)  amp=0 (HackRF RF amp, 0/1)  secs=10 (listen per step)
      file=captures/REF_d878_dmr_spec_replay.iq (iqreplay.py --seg 0 --devscale 0.81 of REF_d878_dmr.iq:
      a real DMR call at spec deviation; must exist in the bench directory)
      word1f=<hex> (optional): FRONT-END A/B instead of the DMR listen. Per step, with the HackRF on,
      each radio reads AT1846S RSSI (reg 0x1B, high byte) under its own receive 0x1F word, then under THIS word, then
      the receive word again (ABA, paired inside the step so HackRF drift cancels), and the receive word is restored.
      The question: does receiving with the TRANSMIT band word (UHF 0x9ea2: T/R gpio3 + PA branch in TX) cost
      sensitivity? Note: a `dmr2 rx` listen cannot answer it: its arm rewrites 0x1F to the receive word (forced 9ea2
      reads back 9af3 after the listen), which is why this mode never arms.
      record=tx atx=1 the TBST witness: the TX radio keys analog FM overs (`hw atx`, secs=6) with the HackRF
           recording each — control / `rf tbst <tbst_at> <tbst_len>` armed (default 1500 2000 ms) / control — and
           tools/fmtone.py reports the 1750 Hz tone on air per 100 ms; lna=16 vga=6 default; a clipped/weak capture is VOID. Radio returned to DMR after.
           fmaudio=1: DID THE FM OVER CARRY ANY AUDIO: bare carrier (`rf tx cal`) / FM over (mic) / TBST over / bare
           carrier, judged on fmtone's voice-band deviation; TBST is the positive control, the carriers the no-audio floor.
           sub=1: THE ON-AIR SUB-AUDIO: tones=off,100.0,D023N,D023I,off, one FM over each with the TX radio's
           channel TCDT set to it (`chan tone tx`, put back after); `fmtone.py --sub` reads the CTCSS Hz and the DCS readings
           (an independent decoder — our two radios share one encoder and one detector). Pass = every over as sent (CTCSS within
           0.15 Hz, DCS read LSB first) and N/I at opposite polarities; tone-off first and last is the control.
      record=tx|rx: RECORD that radio keying a clear `hw txpat 6` over at txapc=link (default) into
      captures/vbert_<serial>.iq (secs=20, lna=16 vga=6; VOID if clipped or ampmax < 30) — the common BERT source.
      oracle=1 (with gen=1): the stock receiver is the bench's ORACLE (third radio, stock D878 on the iocap stream
      image, its codeplug channel 440.000 DMR CC1) — scored beside both our monitors on the same playbacks.
      target=tx|rx (with gen=1, the control arm): that radio runs STOCK (d878_app_iocap.bin stream image) and is scored
      from its SCT stream (blocks by DBSN, oraclecap.oracle_blocks); freq= must be its stock channel. arm=60
      gen=1: the RX TRUTH TEST: a message generated from the ETSI definitions (tools/dmrgen.py; len=61 seed=308
      src=1193046; impairments dev= cfo= sync=ms|dm1|dm2), GATED through dsd-fme, played n=10 times per HackRF level,
      each radio's `ctl` rxbuf scored exact / wrong (which blocks) / not assembled; controls first + last.
      vbert=1: each step also zeroes and reads `dmr2 vbert` on BOTH receivers -> ok/sf + BER per radio, so one
      recording of one transmitter scores both receivers on the SAME bits (file=captures/vbert_<serial>.iq).
      pi=1: CALL-START PI DELIVERY from a STOCK transmitter. files=<a.iq,b.iq,..> (default the three
           stock D878 encrypted call starts captures/stockenc_seg0..2.iq, cut guard-0 so the VLC + PI header survive)
           are played ONE CALL PER PLAY, n= times each (default 3), at HackRF gain= (default 20; a comma list
           INTERLEAVES the levels play by play, e.g. gain=20,47 — a level A/B inside one run); every monitor
           listens per play and is scored per call from its `lc77-seq`: voice header (FrameProperty 0x01) seen? PI
           header (0x00) seen? oracle=1 also streams the stock ORACLE and scores its 0x77 sequence with the SAME
           per-over scorer (freq= must then be the oracle's channel, e.g. 436325; it arms ~60 s, the stream lasts 255 s).
           Control: one play with the HackRF OFF first AND last must show no call. The question it answers: does a
           receiver drop a stock radio's PI header the way it drops this firmware's?
The HackRF TRANSMITS (milliwatts at most, plain DMR on 70 cm); the record= arms key a bench radio (dummy load).
"""
import json, os, re, subprocess, sys, threading, time
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
try:
    import _common as C
except ImportError:                  # `--selftest` on the host: no benchctl there, and the pure scorers do not need it
    C = None

RX_REQUIRED = True
STOCK_TARGET = True          # gen=1 target=tx|rx: that radio is on STOCK (iocap stream image), benchctl skips ITS preflight
LAB = C.HOME if C else None   # the bench directory (benchctl.HOME): the HackRF tools and captures/; --selftest needs none
IF_OFFSET_HZ = 250_000           # iqreplay.py parks the signal +250 kHz in the file (HackRF LO/DC leakage off-channel)
DLV = re.compile(r"rx-delivered=(\d+)\s+rx-decoded=")     # the SUMMARY line, not a per-segment "call ended" line
RSSI = re.compile(r"\brssi=([0-9a-fA-F]{4})")


def _listen(sid, secs, box, plain=False):
    # a bare `dmr2 rx dN` listens ENCRYPTED by design (mode_dmr cmd_dmr2): fine for rx-delivered (counted before any
    # decryption), but a vbert score of a clear recording must listen `plain` (encrypted, it mutes 978/1008 frames).
    box[sid] = C.B.mon(sid, "dmr2 rx d%d%s" % (secs, " plain" if plain else ""), read_secs=secs + 35, idle_gap=12.0) or ""


def _step(ctx, sids, secs, gain, amp, path, lo_hz, vb=False):
    tx = None
    if vb:                                        # BER per receiver: counters zeroed per step (R-M1)
        for s in sids:
            C.B.mon(s, "dmr2 vbert reset", read_secs=6); C.B.mon(s, "dmr2 vbert on", read_secs=6)
    if gain is not None:
        argv = ["toolbox", "run", "timeout", str(secs + 8), "hackrf_transfer", "-t", path, "-f", str(lo_hz),
                "-s", "2000000", "-a", str(amp), "-x", str(gain), "-R", "-b", "1750000"]
        tx = ctx.procs.spawn(argv, env=dict(os.environ), stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        time.sleep(2.0)                           # the HackRF is radiating before the listens open
    box = {}
    th = [threading.Thread(target=_listen, args=(s, secs, box, vb), daemon=True) for s in sids]
    for t in th:
        t.start()
    for t in th:
        t.join(timeout=secs + 60)
    if tx is not None:
        try:
            tx.wait(timeout=30)
        except Exception:
            ctx.procs.kill(tx)
    out = {}
    for s in sids:
        t = box.get(s, "")
        d, r = DLV.search(t), RSSI.search(t)
        out[s] = (int(d.group(1)) if d else None, (int(r.group(1), 16) >> 8) if r else None)
        if vb:
            import vbert as VB
            out[s] = out[s] + (VB._show(s),)
    return out


def _vbfmt(v):
    """one receiver's vbert result for a step: ok/sf, carried BER (as vbert reports it) or '-'."""
    if not v or len(v) < 3 or not v[2]:
        return "%s / %s" % (v[0], v[1]) if v else "?"
    d = v[2]
    ok, pos = d.get("ok", 0), d.get("pos") or []
    # vbert's CARRIED-bit BER: positions wrong in > 25 % of frames are not carried by the channel (b5.0-2, b6.7) and
    # are left out, exactly as vbert.py's report does — the all-49 figure carries a ~4 % floor from them alone
    car = [e for e in pos if ok and e <= 0.25 * ok]
    ber = (sum(car) / float(ok * len(car))) if (ok and car) else None
    # the failures too, and where in the burst: unmatched (a frame that is not the pattern), of which the FIRST frame
    # of a burst (vbert slot: clean, bit-err, unmatched, muted x 3; slot 0's unmatched is index 2), and muted.
    # Absent on firmware without the per-slot line: the first-frame count is then left out, never printed as 0.
    sl = d.get("slot") or []
    first = (" first-of-burst %d" % sl[2]) if len(sl) == 12 else ""
    return "ok %d/%d unm %d%s mut %d BER %s rssi %s" % (d.get("ok", 0), d.get("sf", 0), d.get("unmatched", 0), first,
                                                        d.get("muted", 0), "%.2e" % ber if ber is not None else "-", v[1])


CTL_RXBUF = re.compile(r"rxbuf\[(\d+)\]:((?: [0-9a-fA-F]{2})*)")
CTL_REASM = re.compile(r"reasm: active=\d+ want=(\d+) got=(\d+) seen=0x([0-9a-f]+) flag=0x([0-9a-f]+) hdrs=(\d+)")
CTL_MSGS = re.compile(r"\bmsgs=(\d+)")
CTL_REJ = re.compile(r"\(auth=(\d+)(?: air=(\d+))?")   # v2 (#146) has no air= (rows are CRC-checked)
CTL_ROWS2 = re.compile(r"rows: ok=(\d+) bad=(\d+) dup=(\d+) stray=(\d+) tail=(\d+) \| msgs: done=(\d+) rebuilt=(\d+) fail=(\d+) "
                      r"lost=(\d+) \| hdrs=(\d+) retry=(\d+) oldver=(\d+) held=(\d+)/(\d+)")


def _ctl(sid):
    t = C.B.mon(sid, "ctl", read_secs=8) or ""
    rb, ra, ms = CTL_RXBUF.search(t), CTL_REASM.search(t), CTL_MSGS.search(t)
    r2, rj = CTL_ROWS2.search(t), CTL_REJ.search(t)
    return {"rx": bytes.fromhex(rb.group(2).replace(" ", "")) if rb else None,
            "flag": int(ra.group(4), 16) if ra else None,
            "hdrs": int(ra.group(5)) if ra else (int(r2.group(10)) if r2 else None),
            "msgs": int(ms.group(1)) if ms else None,
            "auth": int(rj.group(1)) if rj else None,     # the reject's class
            "air": int(rj.group(2)) if rj and rj.group(2) else None}


def _gen_msg(ctx, args, k):
    """One generated, dsd-fme-GATED message for step k: -> (iq path, the reassembled bytes it must give, dmrgen json)
    or None (logged, VOID). Each step's message differs (seed + k), so a stock stream can be attributed by content."""
    import json, random
    rnd = random.Random(int(args.get("seed", "308")) * 1000 + k)
    msg = bytes(rnd.randrange(256) for _ in range(int(args.get("len", "61"))))
    if msg[:2] == b"PA":
        msg = b"QA" + msg[2:]
    # WELL-FORMED BUT UNSIGNED: octet 8 is the control message's payload length (crypto-core control.h,
    # HDR 9 + plen + TAG 8 = the length), so the message reaches the CMAC check and is refused THERE, where the
    # auth/air classification lives. With a random octet 8 every message dies at the earlier format check and the
    # auth/air counters read 0/0 on clean and corrupt alike: an instrument blind to its case.
    if len(msg) >= 17:
        msg = msg[:8] + bytes([len(msg) - 17]) + msg[9:]
    path = os.path.join(LAB, "captures", "dmrgen_msg_%d.iq" % k)
    extra = []
    for a in ("dev", "cfo", "sync"):
        if args.get(a):
            extra += ["--" + a, args[a]]
    g = subprocess.run(["toolbox", "run", "python3", os.path.join(LAB, "dmrgen.py"), path, "--msg", msg.hex(),
                        "--src", str(int(args.get("src", "1193046"))), "--dst", "9", "--gap", "0.3"] + extra,
                       capture_output=True, text=True, timeout=300)
    m = re.search(r"DMRGEN (\{.*\})", g.stdout or "")
    if not m:
        ctx.log("  ⛔ dmrgen failed: %s" % ((g.stdout or "") + (g.stderr or ""))[-300:]); return None
    gen = json.loads(m.group(1))
    # the expected reassembled bytes: every rate-1/2 block's 10 data octets (payload octets 2..11), in order
    blocks = [bytes.fromhex(p_) for p_ in gen["payloads"]]
    nblk = (len(msg) + 4 + 9) // 10
    want = b"".join(b[2:] for b in blocks[5:5 + nblk])
    # ── THE GATE: an independent decoder must read back exactly what was generated
    wav = path[:-3] + ".wav"
    subprocess.run(["toolbox", "run", "python3", os.path.join(LAB, "gr_demod.py"), path, wav, "--rate", "2e6", "--bw", "7000",
                    "--sym", "4800", "--if-offset", str(IF_OFFSET_HZ)], cwd=LAB, capture_output=True, text=True, timeout=300)
    d = subprocess.run(["toolbox", "run", "dsd-fme", "-fs", "-Z", "-i", wav, "-o", "/dev/null"], cwd=LAB,
                       capture_output=True, text=True, timeout=300)
    pays = [x.replace("][", "").strip("[]").lower() for x in re.findall(r"DMR PDU Payload ((?:\[[0-9A-F]{2}\])+)", d.stdout + d.stderr)]
    # dsd-fme prints a rate-1/2 CONFIRMED block as its 10 data octets (no serial/CRC-9), every other burst as all 12
    nhdr = 5                                                           # 4 preambles + the data header
    expect = [p_ if i_ < nhdr or i_ >= nhdr + nblk else p_[4:] for i_, p_ in enumerate(gen["payloads"])]
    gated = [p_ for p_ in expect[1:] if p_ not in pays]                # the first preamble may go to dsd's lock-in
    ctx.log("  dmrgen msg %d: %d octets, %d bursts, %.2f s; dsd-fme gate %d/%d exact%s"
            % (k, len(msg), gen["bursts"], gen["seconds"], len(expect) - 1 - len(gated), len(expect) - 1,
               "" if not gated else "  ⛔ MISSING %s" % gated[:3]))
    if gated:
        ctx.log("  ⛔ VOID: the generator's signal does not decode exactly in dsd-fme — it is not a reference"); return None
    return path, want, gen


def _gen(ctx, args, sids, freq, gains, amp, stock=None):
    """THE RX TRUTH TEST. A message built from the ETSI definitions alone (tools/dmrgen.py), not a recording of any
    radio, is GATED through dsd-fme (every burst payload must decode exactly as generated), then played ONE MESSAGE
    PER PLAYBACK at each HackRF level; after each, every monitor's `ctl` says whether a message assembled and what
    bytes it holds. Scored against the generated bytes (message + pad + CRC-32): exact / wrong (which blocks) / not
    assembled, plus how a monitor refused it (auth/air). The payload is NOT a pairing frame, so no radio's pairing
    state or screen is touched.
    stock=<serial> (target=tx|rx, the control arm): that radio runs STOCK (the d878_app_iocap.bin stream image).
    Its SCT stream is recorded for the whole run and its delivered data blocks rebuilt by DBSN (oraclecap.oracle_blocks,
    one parser); each step carries a DIFFERENT message, so a stock reception is attributed to its step by content."""
    n = max(1, min(int(args.get("n", "10")), 50))
    plan = [None] + gains + [None]
    msgs = {}
    for si, gain in enumerate(plan):
        if gain is not None:
            r = _gen_msg(ctx, args, si)
            if r is None:
                return 1
            msgs[si] = r
    for s in sids:
        C.B.mon(s, "dmr2 rx d2", read_secs=25, idle_gap=6.0)          # arm the background RX service
    lo_hz = freq * 1000 - IF_OFFSET_HZ
    sh = None
    # the stock image's stream disarms itself after 255 s (iocap_stream: one-chunk arm window), so with a stock
    # receiver the OFF controls are SHORT (2 playback slots, still first AND last) and the run must fit in it.
    n_off = 2 if stock else n
    if stock:
        import stocktx
        arm = int(args.get("arm", "60"))
        est = (len(plan) - 2) * n * (4 + 8 * len(sids)) + 2 * n_off * (3 + 8 * len(sids))
        ctx.log("  stock window: ~%d s of plays after a %d s arm" % (est, arm))
        if not stocktx.stream_fits(ctx, arm + est, "hrfsens n=%d over %d steps" % (n, len(plan))):
            return 1                                   # refuse: a run that cannot be streamed is not run
        win = arm + 255                                # the image arms for at most 255 s anyway
        ctx.log("  STOCK receiver %s (target=%s): streaming its SCT %d s (arm ~%d s first)" % (stock, args.get("target") or "oracle", win, arm))
        sh = stocktx.stream_start(ctx, args.get("target") or None, win, "stock_rx")
        if sh is None:
            return 1
        time.sleep(arm)
    hdr = "".join(" %-30s" % ("%s exact/wrong/none auth/air" % s) for s in sids)
    ctx.log("    %-8s%s" % ("step", hdr))
    rows = []
    for si, gain in enumerate(plan):
        tally = {s: {"exact": 0, "wrong": 0, "none": 0, "bad_octets": {}, "auth": 0, "air": 0} for s in sids}
        want = msgs[si][1] if si in msgs else None
        for i in range(n if gain is not None else n_off):
            b0 = {s: _ctl(s) for s in sids}
            if gain is not None:
                tx = ctx.procs.spawn(["toolbox", "run", "timeout", "20", "hackrf_transfer", "-t", msgs[si][0], "-f", str(lo_hz),
                                      "-s", "2000000", "-a", str(amp), "-x", str(gain), "-b", "1750000"],
                                     env=dict(os.environ), stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
                try:
                    tx.wait(timeout=40)
                except Exception:
                    ctx.procs.kill(tx)
            else:
                time.sleep(2.0)
            time.sleep(1.0)
            for s in sids:
                a = _ctl(s)
                got = (a["msgs"] or 0) - (b0[s]["msgs"] or 0)
                for k in ("auth", "air"):                    # how the (CMAC-less) message was refused
                    if a[k] is not None and b0[s][k] is not None:
                        tally[s][k] += a[k] - b0[s][k]
                if got <= 0 or a["rx"] is None or want is None:
                    tally[s]["none" if got <= 0 or want is not None else "wrong"] += 1; continue
                rx = a["rx"][:len(want)]
                if rx == want:
                    tally[s]["exact"] += 1
                else:
                    tally[s]["wrong"] += 1
                    for k in range(len(want)):
                        if k >= len(rx) or rx[k] != want[k]:
                            tally[s]["bad_octets"][k] = tally[s]["bad_octets"].get(k, 0) + 1
        rows.append((gain, tally))
        f = lambda t: "%d/%d/%d a%d/r%d%s" % (t["exact"], t["wrong"], t["none"], t["auth"], t["air"],
                                      ("  blk " + ",".join(str(k) for k in sorted({o // 10 for o in t["bad_octets"]}))) if t["bad_octets"] else "")
        ctx.log("    %-8s%s" % ("OFF" if gain is None else "-x %d" % gain, "".join(" %-30s" % f(tally[s]) for s in sids)))
    leak = any(t[s]["exact"] + t[s]["wrong"] for g_, t in rows if g_ is None for s in sids)
    if sids:
        ctx.log("  control (HackRF OFF, first + last): %s" % ("⚠ a message ASSEMBLED with the HackRF off" if leak else "nothing assembled — OK"))
    stock_rows = None
    if sh is not None:
        import stocktx, oraclecap as OC
        nrec = stocktx.stream_finish(ctx, sh)
        got = OC.oracle_blocks(sh["raw"]) if nrec else []
        ctx.log("  STOCK %s: %d records streamed, %d data message(s) delivered by its SCT" % (stock, nrec, len(got)))
        stock_rows = {si: {"exact": 0, "wrong": 0, "bad_blocks": set(), "flag_last": 0} for si in msgs}
        stray = 0
        for m_ in got:
            blk = m_["blk"]
            best, score = None, -1
            for si, (_p, want, _g) in msgs.items():           # attribute by content: the step whose blocks match most
                sc = sum(1 for b_, (_fp, d_) in blk.items() if d_ == want[b_ * 10:b_ * 10 + 10])
                if sc > score:
                    best, score = si, sc
            if best is None or score == 0:
                stray += 1; continue
            want = msgs[best][1]
            nb = len(want) // 10
            rx = b"".join(blk[b_][1] if b_ in blk else b"\x00" * 10 for b_ in range(nb))
            r_ = stock_rows[best]
            if (nb - 1) in blk and blk[nb - 1][0] & 0x40:
                r_["flag_last"] += 1
            if rx == want:
                r_["exact"] += 1
            else:
                r_["wrong"] += 1
                r_["bad_blocks"] |= {b_ for b_ in range(nb) if rx[b_ * 10:b_ * 10 + 10] != want[b_ * 10:b_ * 10 + 10]}
        for si, gain in enumerate(plan):
            if si in stock_rows:
                r_ = stock_rows[si]
                ctx.log("    STOCK %-8s exact %d / wrong %d / none %d of %d  last-block-flagged %d%s"
                        % ("-x %d" % gain, r_["exact"], r_["wrong"], max(0, n - r_["exact"] - r_["wrong"]), n, r_["flag_last"],
                           ("  blk " + ",".join(map(str, sorted(r_["bad_blocks"])))) if r_["bad_blocks"] else ""))
        ctx.log("    STOCK stray (matching no generated message, e.g. during the OFF controls): %d" % stray)
    ctx.record(rx_required=False, kind="hrfsens-gen", relayed=1, n=n, stock=stock,
               msgs={si: v[1].hex() for si, v in msgs.items()},
               steps=[{"gain": g_, **{s: {k: v for k, v in t[s].items() if k != "bad_octets"} for s in sids}} for g_, t in rows],
               stock_steps=({str(k): {kk: (sorted(vv) if isinstance(vv, set) else vv) for kk, vv in v.items()}
                             for k, v in stock_rows.items()} if stock_rows else None))
    return 0


def _atx_over(ctx, sid, freq, secs, lna, vga, tag, kcmd, fm_args, prefix):
    """ONE analog over recorded by the HackRF and read by tools/fmtone.py: start the capture, key `kcmd`, wait, judge the
    capture's own quality FIRST, then run fmtone with `fm_args` and take its `prefix {json}` line. Returns (reply, fmtone
    dict or {}, ampmax, clip fraction); the IQ file is deleted (each is ~50 MB). Shared by the TBST/fmaudio arms
    and the sub-audio arm."""
    import eyesweep as ES
    out = ctx.artifact("atx_%s.iq" % tag.split()[0].replace("-", "_").replace(".", "_"))
    hf = ctx.procs.spawn(["toolbox", "run", "hackrf_transfer", "-r", out, "-f", str(freq * 1000 - IF_OFFSET_HZ),
                          "-l", str(lna), "-g", str(vga), "-s", "2000000", "-n", str(2000000 * (secs + 5))],
                         env=dict(os.environ), stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    time.sleep(2.0)
    r = " ".join((C.B.mon(sid, kcmd, read_secs=secs + 30, idle_gap=6.0) or "").split())
    try:
        hf.wait(timeout=secs + 20)
    except Exception:
        ctx.procs.kill(hf)
    amp, clip = ES._capqual(out)                       # the capture's own quality, BEFORE reading anything into it
    q = subprocess.run(["toolbox", "run", "python3", os.path.join(LAB, "fmtone.py"), out] + list(fm_args) +
                       ["--rate", "2e6", "--if-offset", str(IF_OFFSET_HZ), "--skip", "1.0"],
                       capture_output=True, text=True, timeout=600)
    j = [l for l in (q.stdout or "").splitlines() if l.startswith(prefix + " ")]
    ft = json.loads(j[0][len(prefix) + 1:]) if j else {}
    try: os.remove(out)
    except OSError: pass
    return r, ft, amp, clip


SUB_RE = re.compile(r"sub-audio: TX (\S+)\s")
STE_HZ = (55.2, 259.2)           # the No-Signal Ste tails: a short tail tone on a tone-OFF over is the STE, not a CTCSS


def _sub_verdict(want, ft):
    """One over's on-air sub-audio against what the radio was told to send. Returns (good, text).
    off   : no DCS reading, and no CTCSS tone unless it is an STE tail frequency;
    CTCSS : the tone within 0.15 Hz of nominal (the encoder writes nominal*10 in 0.1 Hz steps; stock DETECTS on a skewed list);
    DCS   : a reading of the code in the CONVENTIONAL order (LSB first), at the polarity reported (N vs I compared by the caller)."""
    hz, dcs = ft.get("ctcss"), (ft.get("dcs") or {}).get("readings") or []
    w = want.upper()
    if w == "OFF":
        ste = hz is not None and any(abs(hz - f) < 0.5 for f in STE_HZ)
        good = not dcs and (hz is None or ste)
        return good, "tone %s%s, dcs %s" % (hz, " (the STE tail)" if ste else "", dcs or "none")
    if w.startswith("D"):
        mine = [r_ for r_ in dcs if r_.startswith(w[1:4] + " ")]
        good = any(" lsb-first " in r_ for r_ in mine)
        return good, "dcs %s (all: %s)" % (mine or "NOT read", ", ".join(dcs) or "none")
    good = hz is not None and abs(hz - float(want)) <= 0.15
    return good, "tone %s Hz (dev %s Hz), want %s" % (None if hz is None else round(hz, 2),
                                                     None if ft.get("ctcss_dev_hz") is None else round(ft["ctcss_dev_hz"]), want)


def _atx_sub(ctx, args, freq):
    """record=tx atx=1 sub=1: THE ON-AIR SUB-AUDIO, read by an independent decoder. Our two radios share one
    encoder and one detector (subaudio.h), so a radio-to-radio match passes whatever the encoder does (a DCS word in the wrong
    bit order still opens a receiver with the same mistake). Per over the TX radio's channel TCDT is set (`chan tone tx`, read
    back from `audio ste`), the HackRF records the FM over (`hw atx`) and `fmtone.py --sub` reads the CTCSS tone (Hz) and every
    DCS reading. tones=off,100.0,D023N,D023I,off (default; tone OFF first AND last = the control, R-P3). Pass = every over as
    sent, and D<code>N / D<code>I read at OPPOSITE polarities. The TCDT the radio had is put back; the radio returns to DMR."""
    sid = C.B.TX_ID
    secs = max(4, min(int(args.get("secs", "6")), 20))
    lna, vga = args.get("lna", "16"), args.get("vga", "6")
    tones = [t for t in args.get("tones", "off,100.0,D023N,D023I,off").split(",") if t]
    if not C.hop_clear_verify(ctx, want=freq):
        ctx.log("  ⛔ VOID: not on %d kHz even after `hop clear`." % freq); return 1
    m = SUB_RE.search(C.B.mon(sid, "audio ste", read_secs=6, idle_gap=2.0) or "")
    if not m:
        ctx.log("  ⛔ `audio ste` sub-audio line did not parse — not changing a TCDT this run cannot put back"); return 1
    was = m.group(1)
    ok_, applied = C.txapc_cap(ctx, args.get("txapc", "link"), sid)
    if not ok_:
        return 1
    res = []
    try:
        ctx.log("  %s -> analog: %s" % (sid, " ".join((C.B.mon(sid, "hw mode analog", read_secs=40, idle_gap=8.0) or "").split())[:80]))
        C.B.mon(sid, "rf freq %d" % freq, read_secs=12)
        for i, want in enumerate(tones):
            C.B.mon(sid, "chan tone tx %s" % want, read_secs=6, idle_gap=2.0)
            time.sleep(0.5)                                   # the settings drain
            m = SUB_RE.search(C.B.mon(sid, "audio ste", read_secs=6, idle_gap=2.0) or "")
            now = m.group(1) if m else None
            if now is None or now.upper() != want.upper():
                ctx.log("    over %d %-6s ⛔ TCDT reads %s, not %s — VOID" % (i, want, now, want))
                res.append((want, None, "TCDT not set")); continue
            r, ft, amp, clip = _atx_over(ctx, sid, freq, secs, lna, vga, "sub%d-%s" % (i, want), "hw atx %d d%d" % (freq, secs),
                                         ["--sub"], "FMSUB")
            if not (clip == 0 and amp >= 30) or not ft or (ft.get("carrier_s") or 0) < 1.0:
                why = "clipped" if clip else ("too weak" if amp < 30 else "no carrier / no FMSUB line")
                ctx.log("    over %d %-6s ⛔ capture VOID (%s; ampmax %d clip %.3f%%) | %s" % (i, want, why, amp, clip * 100, r[:60]))
                res.append((want, None, why)); continue
            good, txt = _sub_verdict(want, ft)
            ctx.log("    over %d %-6s %s  carrier %.1f s | %s" % (i, want, "ok  " if good else "⛔ WRONG", ft["carrier_s"], txt))
            res.append((want, good, ft))
    finally:
        C.B.mon(sid, "chan tone tx %s" % was, read_secs=6, idle_gap=2.0)
        time.sleep(0.5)
        m = SUB_RE.search(C.B.mon(sid, "audio ste", read_secs=6, idle_gap=2.0) or "")
        ctx.log("  TCDT restored -> %s%s" % (was, "" if (m and m.group(1) == was) else "  ⚠ NOT CONFIRMED — set `chan tone tx %s` by hand" % was))
        ctx.log("  %s -> dmr: %s" % (sid, " ".join((C.B.mon(sid, "hw mode dmr", read_secs=40, idle_gap=8.0) or "").split())[:80]))
        if applied:
            C.txapc_restore(ctx, sid)
    void = [w for w, g, _ in res if g is None]
    bad = [w for w, g, _ in res if g is False]
    # N vs I: the same code must read at OPPOSITE polarities, or the invert bit does nothing on the air
    pol = {}
    for w, g, ft in res:
        if g and w.upper().startswith("D"):
            mine = [r_ for r_ in (ft.get("dcs") or {}).get("readings", []) if r_.startswith(w[1:4] + " lsb-first")]
            pol[w.upper()] = {r_[-1] for r_ in mine}
    for w in list(pol):
        if w.endswith("N") and (w[:-1] + "I") in pol:
            if pol[w] & pol[w[:-1] + "I"] or not pol[w] or not pol[w[:-1] + "I"]:
                bad.append("%s/%sI polarity (%s vs %s)" % (w, w[:-1], pol[w], pol[w[:-1] + "I"]))
            else:
                ctx.log("  %s reads at polarity %s, %sI at %s — the invert bit inverts on the air" % (
                    w, "".join(pol[w]), w[:-1], "".join(pol[w[:-1] + "I"])))
    if void:
        ctx.log("  ⛔ VOID: %d over(s) gave no usable capture (%s)" % (len(void), ", ".join(void)))
    ok = not void and not bad and len(res) == len(tones)
    ctx.log("  => %s" % ("SUB-AUDIO ON AIR AS SENT: every over read back by the independent decoder" if ok else
                         "⛔ NOT as sent: %s" % (", ".join(bad) or "void overs")))
    ctx.record(rx_required=False, kind="hrfsens-sub", relayed=1 if ok else 0,
               overs=[{"want": w, "good": g, "air": (ft if isinstance(ft, dict) else {"void": ft})} for w, g, ft in res])
    return 0 if ok else 1


def _atx_tbst(ctx, args, freq):
    """record=tx atx=1: the TBST witness. The TX radio keys ANALOG FM overs (`hw atx`, the button's fm_over) while
    the HackRF records each, and tools/fmtone.py reports which audio tone went on the air and when. Three overs, control
    FIRST and LAST (R-P3): no burst / `rf tbst <at> <len>` armed (the console twin of PF1 held) / no burst. Pass = the
    armed over carries the tone for ~len from ~at, and both controls carry none. The radio is put back in DMR after."""
    sid = C.B.TX_ID
    secs = max(4, min(int(args.get("secs", "6")), 20))
    at_ms, len_ms = int(args.get("tbst_at", "1500")), int(args.get("tbst_len", "2000"))
    lna, vga = args.get("lna", "16"), args.get("vga", "6")      # record=tx's link-level gain (lna0/vga4 read NO carrier)
    # a FIXED-FREQUENCY capture: the HackRF listens at `freq`, and a radio with FH armed (a flash or a teardown
    # re-arms the stored plan) keys on its hop channel, off the capture, read as "no carrier". The ONE helper every
    # fixed-frequency recipe calls first.
    if not C.hop_clear_verify(ctx, want=freq):
        ctx.log("  ⛔ VOID: not on %d kHz even after `hop clear`." % freq); return 1
    ok_, applied = C.txapc_cap(ctx, args.get("txapc", "link"), sid)
    if not ok_:
        return 1
    res = []
    try:
        ctx.log("  %s -> analog: %s" % (sid, " ".join((C.B.mon(sid, "hw mode analog", read_secs=40, idle_gap=8.0) or "").split())[:80]))
        C.B.mon(sid, "rf freq %d" % freq, read_secs=12)
        # fmaudio=1: did the FM over put ANY AUDIO on the air? Bare carriers (`rf tx cal`, no audio path at
        # all) first and last are the no-audio control; the plain over is the mic path (codec ADC-L -> SCT -> DAC-L -> VCO,
        # CT3258 Analog Setup §6); the TBST over is a KNOWN audio signal (the AT1846S tone engine) so a meter that reads
        # nothing on everything is caught. Verdict on fmtone's voice-band deviation (dev_rms_hz_med).
        fmaudio = args.get("fmaudio", "0") not in ("0", "", "no")
        arms = ((("carrier-first", None), ("FM over (mic)", False), ("TBST armed", True), ("carrier-last", None))
                if fmaudio else (("control-first", False), ("TBST armed", True), ("control-last", False)))
        for tag, armed in arms:
            if armed:
                ctx.log("    arm: %s" % " ".join((C.B.mon(sid, "rf tbst %d %d" % (at_ms, len_ms), read_secs=6) or "").split())[:120])
            kcmd = ("rf tx %d cal %d" % (freq, secs)) if armed is None else ("hw atx %d d%d" % (freq, secs))
            r, ft, amp, clip = _atx_over(ctx, sid, freq, secs, lna, vga, tag, kcmd, [], "FMTONE")
            st = " ".join((C.B.mon(sid, "rf tbst", read_secs=6) or "").split())
            ctx.log("    %-13s over: %s | %s | air: carrier %s blocks, 1750 Hz in %s blocks %s..%s s (median %s Hz)"
                    " | voice-band dev rms med %s p90 %s Hz" % (
                tag, r[:50], st[:70], ft.get("carrier_blocks"), ft.get("tone_blocks"), ft.get("tone_first_s"),
                ft.get("tone_last_s"), ft.get("tone_hz_med"),
                None if ft.get("dev_rms_hz_med") is None else round(ft["dev_rms_hz_med"]),
                None if ft.get("dev_rms_hz_p90") is None else round(ft["dev_rms_hz_p90"])))
            ctx.log("      capture: ampmax %d clip %.3f%% (l%s/g%s)%s" % (amp, clip * 100, lna, vga,
                    "" if (clip == 0 and amp >= 30) else "  ⛔ VOID capture (%s)" % ("clipped" if clip else "too weak")))
            ft["void"] = not (clip == 0 and amp >= 30)
            res.append((tag, armed, ft))
    finally:
        C.B.mon(sid, "rf tbst 0 0", read_secs=6)
        ctx.log("  %s -> dmr: %s" % (sid, " ".join((C.B.mon(sid, "hw mode dmr", read_secs=40, idle_gap=8.0) or "").split())[:80]))
        if applied:
            C.txapc_restore(ctx, sid)
    exp_blocks = len_ms / 100.0
    if fmaudio:
        return _fmaudio_verdict(ctx, res, exp_blocks)
    ok = len(res) == 3
    for tag, armed, ft in res:
        if ft.get("void"):
            ctx.log("  ⛔ %s: capture VOID (clip/weak) — re-run with other lna=/vga=" % tag); ok = False; continue
        if not ft.get("carrier_blocks"):
            ctx.log("  ⛔ %s: no carrier on air — VOID" % tag); ok = False; continue
        if armed:
            n = ft.get("tone_blocks") or 0
            first = ft.get("tone_first_s")
            good = n >= 0.7 * exp_blocks and n <= exp_blocks + 3
            ctx.log("  => %s: %s (%d tone blocks, want ~%d)" % (tag, "TONE ON AIR as armed" if good else "⛔ NOT as armed", n, exp_blocks))
            ok = ok and good
        else:
            good = (ft.get("tone_blocks") or 0) == 0
            ctx.log("  => %s: %s" % (tag, "no tone (control holds)" if good else "⛔ a tone with nothing armed"))
            ok = ok and good
    ctx.record(rx_required=False, kind="hrfsens-tbst", relayed=1 if ok else 0)
    return 0 if ok else 1


def _fmaudio_verdict(ctx, res, exp_blocks):
    """The fmaudio=1 verdict. The carriers bound the no-audio floor; TBST proves the meter reads real audio; the mic
    over is then judged against them. A mic over at the carrier floor = the transmitter put NO audio on the air (a
    silent TX sounds like a clean mute at a working receiver)."""
    d = {tag: ft for tag, _a, ft in res}
    need = ("carrier-first", "FM over (mic)", "TBST armed", "carrier-last")
    for tag in need:
        ft = d.get(tag)
        if ft is None or ft.get("void") or not ft.get("carrier_blocks") or ft.get("dev_rms_hz_med") is None:
            ctx.log("  ⛔ VOID: %s has no usable capture (clip/weak/no carrier)" % tag)
            ctx.record(rx_required=False, kind="hrfsens-fmaudio", relayed=0); return 1
    floor = max(d["carrier-first"]["dev_rms_hz_med"], d["carrier-last"]["dev_rms_hz_med"])
    tb, mic = d["TBST armed"], d["FM over (mic)"]
    tb_ok = (tb.get("tone_blocks") or 0) >= 0.7 * exp_blocks and tb["dev_rms_hz_p90"] > 3 * floor
    ctx.log("  no-audio floor (bare carriers): %.0f Hz rms   TBST p90 %.0f Hz (%s)   mic over med %.0f / p90 %.0f Hz"
            % (floor, tb["dev_rms_hz_p90"], "meter reads audio" if tb_ok else "⛔ meter did NOT see the tone",
               mic["dev_rms_hz_med"], mic["dev_rms_hz_p90"]))
    if not tb_ok:
        ctx.log("  ⛔ VOID: the positive control failed — no verdict on the mic over")
        ctx.record(rx_required=False, kind="hrfsens-fmaudio", relayed=0); return 1
    audio = mic["dev_rms_hz_p90"] > 3 * floor
    if floor > 150:   # fmtone's own bare-carrier selftest reads ~5 Hz: a high floor means the CONTROL carried audio too
        ctx.log("  ⚠ the bare-carrier floor is %.0f Hz — the `rf tx cal` control itself carries audio here, so a mic over AT the"
                " floor does not prove a dead path; read the numbers, not the verdict" % floor)
    ctx.log("  => %s" % ("AUDIO ON AIR: the FM over carries voice-band deviation above the bare-carrier floor" if audio else
                         "⛔ NO AUDIO ON AIR: the FM over's deviation sits at the bare-carrier floor — the TX audio path is dead"))
    ctx.record(rx_required=False, kind="hrfsens-fmaudio", relayed=1, floor=floor, mic_med=mic["dev_rms_hz_med"],
               mic_p90=mic["dev_rms_hz_p90"], tbst_p90=tb["dev_rms_hz_p90"], audio=audio)
    return 0 if audio else 1


def _record(ctx, args, freq):
    """record=tx|rx: capture THAT radio keying a clear vbert over (`hw txpat 6`, the known pattern) at its link
    level, in hrfsens's replay format (int8 IQ, 2 Msps, signal at +IF_OFFSET_HZ) -> captures/vbert_<serial>.iq.
    The SAME recording then drives BOTH receivers (vbert=1 file=...), so the bits and the source are common."""
    import eyesweep as ES
    sid = C.B.TX_ID if args.get("record") == "tx" else C.B.RX_ID
    secs = max(8, min(int(args.get("secs", "20")), 60))
    lna, vga = args.get("lna", "16"), args.get("vga", "6")
    out = os.path.join(LAB, "captures", "vbert_%s.iq" % sid)
    ok_, applied = C.txapc_cap(ctx, args.get("txapc", "link"), sid)
    if not ok_:
        return 1
    try:
        C.B.mon(sid, "rf freq %d" % freq, read_secs=12); C.B.mon(sid, "hw txpat 6", read_secs=6)
        n = 2000000 * (secs + 8)
        hf = ctx.procs.spawn(["toolbox", "run", "hackrf_transfer", "-r", out, "-f", str(freq * 1000 - IF_OFFSET_HZ),
                              "-l", str(lna), "-g", str(vga), "-s", "2000000", "-n", str(n)],
                             env=dict(os.environ), stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        time.sleep(2.0)
        C.B.mon(sid, "dmr2 tx d%d plain" % secs, read_secs=secs + 40, idle_gap=10.0)
        try:
            hf.wait(timeout=secs + 20)
        except Exception:
            ctx.procs.kill(hf)
    finally:
        C.B.mon(sid, "hw txpat 0", read_secs=6)
        if applied:
            C.txapc_restore(ctx, sid)
    amp, clip = ES._capqual(out)
    ctx.log("  recorded %s keying a txpat-6 over -> %s: ampmax %d clip %.3f%% (l%s/g%s)" % (sid, out, amp, clip * 100, lna, vga))
    if clip > 0 or amp < 30:
        ctx.log("  ⛔ VOID recording: %s — re-run with other lna=/vga=" % ("clipped" if clip > 0 else "too weak (ampmax < 30)"))
        return 1
    ctx.record(rx_required=False, kind="hrfsens-record", radio=sid, relayed=1, file=out, ampmax=amp)
    return 0


REG = re.compile(r"reg 1[bf] = ([0-9a-fA-F]{4})", re.I)


def _reg(sid, r):
    m = REG.search(C.B.mon(sid, "rf r %s" % r, read_secs=6) or "")
    return int(m.group(1), 16) if m else None


def _fe_ab(sid, word, n=3):
    """ABA: RSSI (0x1B high byte) under the radio's own 0x1F, then `word`, then its own again; own word restored."""
    own = _reg(sid, "1f")
    if own is None:
        return None
    a1 = [_reg(sid, "1b") for _ in range(n)]
    C.B.mon(sid, "rf w 1f 0x%x" % word, read_secs=6)
    got = _reg(sid, "1f")
    b = [_reg(sid, "1b") for _ in range(n)]
    C.B.mon(sid, "rf w 1f 0x%x" % own, read_secs=6)
    a2 = [_reg(sid, "1b") for _ in range(n)]
    med = lambda v: sorted(x >> 8 for x in v if x is not None)[len([x for x in v if x is not None]) // 2] \
        if any(x is not None for x in v) else None
    return {"own": own, "forced": got, "a1": med(a1), "b": med(b), "a2": med(a2)}


FE_HACKRF_S = 80   # covers one step's reads (2 radios x ~13 console calls, ~62 s measured); the step WAITS for it


def _fe_step(ctx, sids, gain, amp, path, lo_hz, word):
    """Note: the HackRF stops on its OWN `timeout` and the step waits for it: killing the toolbox wrapper does NOT stop
    hackrf_transfer (a killed step can keep radiating into the next two steps and the closing OFF control)."""
    tx = None
    if gain is not None:
        argv = ["toolbox", "run", "timeout", str(FE_HACKRF_S), "hackrf_transfer", "-t", path, "-f", str(lo_hz),
                "-s", "2000000", "-a", str(amp), "-x", str(gain), "-R", "-b", "1750000"]
        tx = ctx.procs.spawn(argv, env=dict(os.environ), stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        time.sleep(2.0)
    t0 = time.time()
    try:
        return {s: _fe_ab(s, word) for s in sids}
    finally:
        if tx is not None:
            if time.time() - t0 > FE_HACKRF_S - 5:
                ctx.log("  ⚠ the reads outlasted the HackRF window (%.0f s) — the last reads may be unlit" % (time.time() - t0))
            try:
                tx.wait(timeout=FE_HACKRF_S + 30)
            except Exception:
                ctx.procs.kill(tx)


def _run_fe(ctx, sids, gains, amp, path, lo_hz, word):
    ctx.log("=== hrfsens FRONT-END A/B: RSSI (0x1B hi) under own 0x1F | 0x1F=%04x | own again; HackRF amp %d ===" % (word, amp))
    ctx.log("    %-8s %-34s %-34s" % ("step", "%s own>forced>own (words)" % sids[0], "%s own>forced>own (words)" % sids[1]))
    rows = []
    fmt = lambda r: "?" if not r else "%s>%s>%s (%04x/%04x)" % (r["a1"], r["b"], r["a2"], r["own"], r["forced"] or 0)
    try:
        for g in [None] + gains + [None]:
            r = _fe_step(ctx, sids, g, amp, path, lo_hz, word)
            rows.append((g, r))
            ctx.log("    %-8s %-34s %-34s" % ("OFF" if g is None else "-x %d" % g, fmt(r[sids[0]]), fmt(r[sids[1]])))
    finally:
        for s in sids:
            C.B.mon(s, "ptt enc 1", read_secs=6)
    bad = [s for g, r in rows for s in sids     # bits 5:4 = the GPS power the chokepoint adds
           if not r[s] or r[s]["forced"] is None or (r[s]["forced"] & ~0x30) != (word & ~0x30)]
    if bad:
        ctx.log("  ⛔ VOID: the forced word did not read back on %s" % sorted(set(bad)))
    for s in sids:
        d = [r[s]["b"] - (r[s]["a1"] + r[s]["a2"]) / 2.0 for g, r in rows
             if g is not None and r[s] and None not in (r[s]["a1"], r[s]["b"], r[s]["a2"])]
        ctx.log("  %s: forced-minus-own RSSI per HackRF step = %s" % (s, ", ".join("%+.1f" % x for x in d) or "none"))
    ctx.record(rx_required=False, kind="hrfsens-fe", word1f="%04x" % word, relayed=0 if bad else 1,
               steps=[{"gain": g, **{s: r[s] for s in sids}} for g, r in rows])
    return 1 if bad else 0


LCSEQ = re.compile(r"lc77-seq \(type byte/len\):((?: 0x[0-9a-fA-F]{2}/\d+)*)")


def pi_overs(fps):
    """One receiver's 0x77 FrameProperty sequence -> one dict per over {hdr, pi, fps}. An over STARTS at a voice LC
    header (0x01) or at the first LC after a terminator (0x02) / at the start; the PI header is 0x00. An over seen only
    from its embedded LCs (0x11, 0x1f, no 0x01) is a call whose start was missed — kept, with hdr=False, never dropped."""
    overs, cur = [], None
    for fp in fps:
        if fp is None:
            continue
        # a REPEATED voice LC header (`01 01 00 ...`: ETSI allows several at call start) is the same over: a 0x01 starts
        # a new over only after the current one has moved past its headers (a PI, a voice LC, or a terminator).
        # Splitting on every 0x01 would score a header-only "over" with PI missing.
        if (cur is None or cur.get("ended") or
                (fp == 0x01 and any(x != 0x01 for x in cur["fps"]))):
            cur = {"hdr": False, "pi": False, "fps": []}; overs.append(cur)
        cur["fps"].append(fp)
        if fp == 0x01:
            cur["hdr"] = True
        elif fp == 0x00:
            cur["pi"] = True
        elif fp == 0x02:
            cur["ended"] = True
    return [{"hdr": o["hdr"], "pi": o["pi"], "fps": o["fps"]} for o in overs]


CARRIER = re.compile(r"0c\(carrier\)=(\d+)")
LCGEN_LAST = re.compile(r"lc77-census gen=\d+ \(LAST call")      # the census is not this listen's call


def _lcseq(txt):
    """the FrameProperty list from a `dmr2 rx` summary's `lc77-seq` line ([] when the line is absent = no LC at all).
    Note: gated on the listen's own carrier count. The LC census is NOT cleared on a listen that hears nothing (a
    listen with carrier 0 and rx-delivered 0 can still show the previous call's `lc77-seq`), so a silent listen
    reports the previous call. No carrier event in this listen => no call, whatever lc77-seq says.
    The carrier gate alone is not enough: a carrier inside the service's re-arm cooldown (or with call_active latched
    after a missed terminator) raises 0c without a call onset, so the census is still the LAST call's. The firmware
    SAYS which call it describes (`lc77-census gen=N (reset during this listen | LAST call ...)`); a LAST-call census
    is no call. Builds without that line keep the carrier gate."""
    c = CARRIER.search(txt or "")
    if not c or int(c.group(1)) == 0:
        return []
    if LCGEN_LAST.search(txt or ""):
        return []
    m = LCSEQ.search(txt or "")
    return [int(t.split("/")[0], 16) for t in m.group(1).split()] if m else []


def _pi_selftest():
    """R-C3: the scorer on stock's real sequences and on the faults it must see."""
    stock = [0x01, 0x00, 0x11, 0x1f, 0x02]                     # stock oracle, one over
    ours_bad = [0x01, 0x11, 0x1f]                              # a monitor's call with the PI missing
    cases = [
        ("stock over",               stock,                     [(True, True)]),
        ("PI missing",               ours_bad,                  [(True, False)]),
        ("two overs, 2nd lost PI",   stock + [0x01, 0x11, 0x1f, 0x02], [(True, True), (True, False)]),
        ("start missed (late entry)", [0x11, 0x1f, 0x02],       [(False, False)]),
        ("no terminator between",    [0x01, 0x00, 0x11, 0x1f, 0x01, 0x00, 0x11], [(True, True), (True, True)]),
        ("mid-call 0x11 repeat",     [0x01, 0x00, 0x11, 0x1f, 0x11, 0x02], [(True, True)]),
        ("repeated header",         [0x01, 0x01, 0x00, 0x11, 0x1f, 0x02], [(True, True)]),
        ("hdr x2, PI lost",         [0x01, 0x01, 0x11, 0x1f, 0x02],       [(True, False)]),
        ("nothing",                  [],                        []),
    ]
    bad = 0
    for name, fps, want in cases:
        got = [(o["hdr"], o["pi"]) for o in pi_overs(fps)]
        ok = got == want
        print("  %-28s %s" % (name, "ok" if ok else "WRONG got %s want %s" % (got, want))); bad += not ok
    lc = _lcseq("0c(carrier)=2 05(vsync)=0\nlc77-bursts=3 ok=3\n  lc77-seq (type byte/len): 0x01/12 0x11/12 0x1f/5\n")
    stale = _lcseq("0c(carrier)=0 05(vsync)=0\n  lc77-seq (type byte/len): 0x00/13 0x11/12\n")   # a silent listen
    # a carrier with NO call onset: the census is the last call's, no call, even though 0c > 0
    lastc = _lcseq("0c(carrier)=1\n  lc77-census gen=7 (LAST call - no call onset during this listen)\n"
                   "  lc77-seq (type byte/len): 0x01/12 0x00/13 0x11/12\n")
    thisc = _lcseq("0c(carrier)=1\n  lc77-census gen=8 (reset during this listen)\n  lc77-seq (type byte/len): 0x01/12 0x00/13\n")
    ok = lc == [0x01, 0x11, 0x1f] and _lcseq("0c(carrier)=1 no lc line") == [] and stale == [] and lastc == [] \
        and thisc == [0x01, 0x00]
    print("  %-28s %s" % ("lc77-seq parse", "ok" if ok else "WRONG %s" % lc)); bad += not ok
    # the on-air sub-audio verdict: what it must pass AND what it must refuse (R-C3)
    def d(*r_): return {"readings": list(r_), "windows": 9}
    for name, want, ft, exp in (
            ("sub off, nothing on air",     "off",   {"ctcss": None, "dcs": None},                       True),
            ("sub off, STE tail tone",      "off",   {"ctcss": 55.21, "dcs": None},                      True),
            ("sub off, a CTCSS tone",       "off",   {"ctcss": 100.0, "dcs": None},                      False),
            ("sub off, a DCS word",         "off",   {"ctcss": None, "dcs": d("023 lsb-first +")},       False),
            ("sub 100.0 read 99.99",        "100.0", {"ctcss": 99.99, "ctcss_dev_hz": 600, "dcs": None}, True),
            ("sub 100.0 read 100.2 (det)",  "100.0", {"ctcss": 100.2, "ctcss_dev_hz": 600, "dcs": None}, False),
            ("sub 100.0 no tone",           "100.0", {"ctcss": None, "dcs": None},                       False),
            ("sub D023N lsb-first",         "D023N", {"ctcss": None, "dcs": d("023 lsb-first +", "047 lsb-first -")}, True),
            ("sub D023N msb-first only",    "D023N", {"ctcss": None, "dcs": d("023 msb-first +")},       False),
            ("sub D023N only its twin",     "D023N", {"ctcss": None, "dcs": d("047 lsb-first -")},       False),
            ("sub D023N nothing",           "D023N", {"ctcss": None, "dcs": None},                       False)):
        got = _sub_verdict(want, ft)[0]
        print("  %-28s %s" % (name, "ok" if got == exp else "WRONG got %s" % got)); bad += got != exp
    # the vbert step line: failures and the first-of-burst count; no per-slot line -> no first-of-burst figure (never 0)
    _d = {"ok": 900, "sf": 1000, "unmatched": 80, "muted": 20, "pos": [1] * 49, "slot": [10, 280, 60, 3, 12, 300, 15, 9, 14, 320, 5, 8]}
    f_new = _vbfmt((1000, 64, _d)); f_old = _vbfmt((1000, 64, dict(_d, slot=[])))
    ok = "ok 900/1000 unm 80 first-of-burst 60 mut 20" in f_new and "rssi 64" in f_new \
        and "first-of-burst" not in f_old and "unm 80 mut 20" in f_old and _vbfmt((5, 40)) == "5 / 40" and _vbfmt(None) == "?"
    print("  %-28s %s" % ("vbert step line", "ok" if ok else "WRONG %r / %r" % (f_new, f_old))); bad += not ok
    for name, mut in (("slot 1's unmatched read as the first frame's", "first-of-burst 15" in f_new),
                      ("a missing per-slot line printed as 0 first-of-burst failures", "first-of-burst 0" in f_old)):
        print("  %-28s %s" % ("  mutant: " + name[:60], "caught" if not mut else "NOT CAUGHT")); bad += bool(mut)
    print("hrfsens selftest: %s" % ("PASS" if not bad else "FAILED"))
    return 1 if bad else 0


def _oracle_fps(ctx, raw):
    """the stock oracle's 0x77 FrameProperty sequence, from its raw stream (oraclecap's decoder + parser, R-S1)"""
    import oraclecap as OC
    _t, f77 = OC._decode(ctx, raw, "pi")
    return OC._fp_hist(f77)[0]


def _pi(ctx, args, freq, amp):
    """pi=1 (see the docstring). One play = one stock call; each monitor listens per play."""
    files = [os.path.join(LAB, f) for f in args.get("files", "captures/stockenc_seg0.iq,captures/stockenc_seg1.iq,"
                                                           "captures/stockenc_seg2.iq").split(",") if f]
    miss = [f for f in files if not os.path.exists(f)]
    if miss:
        ctx.log("⛔ replay file(s) missing: %s (cut them with iqreplay.py --guard 0)" % miss); return 1
    n = max(1, min(int(args.get("n", "3")), 20))
    pgains = [int(g) for g in str(args.get("gain", "20")).split(",") if g.strip()]
    oracle = args.get("oracle", "0") == "1"
    lsecs = int(args.get("secs", "14"))
    sids = (C.B.TX_ID, C.B.RX_ID)
    lo_hz = freq * 1000 - IF_OFFSET_HZ
    for s in sids:
        for c, rs in (("hop clear", 8), ("rf freq %d" % freq, 12)):
            C.B.mon(s, c, read_secs=rs)
    plays = [None] + [(f, g) for _ in range(n) for f in files for g in pgains] + [None]
    sh = None
    if oracle:
        import stocktx
        arm = int(args.get("arm", "60"))
        est = len(plays) * (lsecs + 14)
        ctx.log("  oracle stream: arm ~%d s, then %d plays (~%d s)" % (arm, len(plays), est))
        if not stocktx.stream_fits(ctx, arm + est, "hrfsens pi=1 %d plays" % len(plays)):
            return 1                                   # refuse: a run that cannot be streamed is not run
        sh = stocktx.stream_start(ctx, None, arm + 255, "stock_rx")
        if sh is None:
            return 1
        time.sleep(arm)
    ctx.log("=== hrfsens pi=1: %d plays at %d kHz, HackRF -x %s amp %d; per play: voice header / PI header per receiver ==="
            % (len(plays), freq, ",".join(map(str, pgains)), amp))
    rows = []
    for i, pl in enumerate(plays):
        f, gain = pl if pl is not None else (None, None)
        box = {}
        th = [threading.Thread(target=_listen, args=(s, lsecs, box), daemon=True) for s in sids]
        for t in th:
            t.start()
        time.sleep(4.0)                               # the listens are armed before the carrier
        if f is not None:
            tx = ctx.procs.spawn(["toolbox", "run", "timeout", "25", "hackrf_transfer", "-t", f, "-f", str(lo_hz),
                                  "-s", "2000000", "-a", str(amp), "-x", str(gain), "-b", "1750000"],
                                 env=dict(os.environ), stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            try:
                tx.wait(timeout=45)
            except Exception:
                ctx.procs.kill(tx)
        for t in th:
            t.join(timeout=lsecs + 60)
        r = {}
        for s in sids:
            txt = box.get(s, "")
            with open(ctx.artifact("pi_play%02d_%s.txt" % (i, s)), "w") as fh:   # the receiver's own words, per play
                fh.write(txt)
            ov = pi_overs(_lcseq(txt))
            r[s] = ov
        rows.append((pl, r))
        fmt = lambda ov: "no call" if not ov else " ".join("%s%s" % ("H" if o["hdr"] else "h-", "P" if o["pi"] else "p-") for o in ov)
        ctx.log("    play %2d %-24s %s" % (i, "OFF" if f is None else "%s -x%d" % (os.path.basename(f), gain),
                "   ".join("%s: %-10s [%s]" % (s, fmt(r[s]), " ".join("%02x" % x for o in r[s] for x in o["fps"]))
                           for s in sids)))
    tally = {}
    for s in sids:
        for g in pgains:                              # per LEVEL — the A/B when gain= is a list
            ov = [o for pl, r in rows if pl is not None and pl[1] == g for o in r[s]]
            tally["%s@%d" % (s, g)] = t = (sum(o["hdr"] for o in ov), sum(o["hdr"] and o["pi"] for o in ov), len(ov))
            ctx.log("  %s at -x %d: %d over(s) seen, voice header on %d, PI on %d of those" % (s, g, t[2], t[0], t[1]))
    leak = any(r[s] for pl, r in rows if pl is None for s in sids)
    ctx.log("  control (HackRF OFF, first + last): %s" % ("⚠ a call was seen with the HackRF off" if leak else "no call — OK"))
    orc = None
    if sh is not None:
        import stocktx
        nrec = stocktx.stream_finish(ctx, sh)
        ov = pi_overs(_oracle_fps(ctx, sh["raw"])) if nrec else []
        orc = (sum(o["hdr"] for o in ov), sum(o["hdr"] and o["pi"] for o in ov), len(ov))
        ctx.log("  STOCK oracle: %d records; %d over(s) seen, voice header on %d, PI on %d  (sequence: %s)"
                % (nrec, orc[2], orc[0], orc[1], " | ".join(" ".join("%02x" % x for x in o["fps"]) for o in ov)[:400]))
        ctx.log("    (%d stock calls played, %d per file)" % (n * len(files), n))
    ctx.record(rx_required=False, kind="hrfsens-pi", relayed=1, gain=pgains, n=n, files=[os.path.basename(f) for f in files],
               tally={s: dict(zip(("hdr", "pi", "overs"), v)) for s, v in tally.items()},
               oracle=(dict(zip(("hdr", "pi", "overs"), orc)) if orc else None))
    return 1 if leak else 0


# the replay path's per-radio verdict, for a caller (accept stage 3) that must judge ONE radio against the other:
# the return code is 1 only when NEITHER radio delivered, so a deaf unit beside a good reference returns 0.
# {"lowest": {serial: lowest delivering gain or None}, "leak": control delivered, "void": neither delivered}; None until set.
LAST = None


def run(ctx, args):
    global LAST
    LAST = None
    freq = int(args.get("freq", "440000"))
    gains = [int(g) for g in args.get("gains", "40,30,20,15,10,5,0").split(",") if g.strip()]
    amp = 1 if args.get("amp", "0") == "1" else 0
    secs = max(5, min(int(args.get("secs", "10")), 60))
    if args.get("record") == "tx" and args.get("atx", "0") not in ("0", "") and args.get("sub", "0") not in ("0", ""):
        return _atx_sub(ctx, args, freq)                      # the on-air CTCSS/DCS witness
    if args.get("record") == "tx" and args.get("atx", "0") not in ("0", ""):
        return _atx_tbst(ctx, args, freq)                     # the TBST on-air witness
    if args.get("record") in ("tx", "rx"):
        return _record(ctx, args, freq)
    if args.get("pi", "0") == "1":
        return _pi(ctx, args, freq, amp)                      # call-start PI delivery from a stock TX
    if args.get("gen", "0") == "1":
        tgt = args.get("target", "")
        stock = {"tx": C.B.TX_ID, "rx": C.B.RX_ID}.get(tgt)
        if tgt and not stock:
            ctx.log("⛔ target= must be tx|rx (the radio on the STOCK iocap stream image)"); return 1
        if args.get("oracle", "0") == "1" and not tgt:
            stock = "oracle"                         # the bench's THIRD radio, stock D878 on the iocap stream image
        sids = tuple(x for x in (C.B.TX_ID, C.B.RX_ID) if x != stock)
        for s in sids:
            for c, rs in (("hop clear", 8), ("rf freq %d" % freq, 12)):
                C.B.mon(s, c, read_secs=rs)
        return _gen(ctx, args, sids, freq, gains, amp, stock=stock)
    vb = args.get("vbert", "0") == "1"
    path = os.path.join(LAB, args.get("file", "captures/REF_d878_dmr_spec_replay.iq"))
    if not os.path.exists(path):
        ctx.log("⛔ replay file %s missing — make it with iqreplay.py (see the docstring)" % path); return 1
    sids = (C.B.TX_ID, C.B.RX_ID)
    lo_hz = freq * 1000 - IF_OFFSET_HZ
    for s in sids:
        for c, rs in (("hop clear", 8), ("rf freq %d" % freq, 12), ("ptt enc 0", 6)):
            C.B.mon(s, c, read_secs=rs)
    word1f = args.get("word1f", "")
    if word1f:
        return _run_fe(ctx, sids, gains, amp, path, lo_hz, int(word1f, 16))
    ctx.log("=== hrfsens: HackRF replays %s at %d kHz (LO %.3f MHz), amp %d; BOTH radios listen %d s per step ==="
            % (os.path.basename(path), freq, lo_hz / 1e6, amp, secs))
    ctx.log("    %-10s %-24s %-24s" % ("step", "%s dlv / rssi" % sids[0], "%s dlv / rssi" % sids[1]))
    plan = [None] + gains + [None]               # control (HackRF off) first and last
    rows = []
    try:
        for g in plan:
            r = _step(ctx, sids, secs, g, amp, path, lo_hz, vb)
            rows.append((g, r))
            ctx.log("    %-10s %-64s %-64s" % ("OFF" if g is None else "-x %d" % g,
                    _vbfmt(r[sids[0]]) if vb else "%s / %s" % r[sids[0]][:2],
                    _vbfmt(r[sids[1]]) if vb else "%s / %s" % r[sids[1]][:2]))
    finally:
        for s in sids:
            C.B.mon(s, "ptt enc 1", read_secs=6)
    ctl = [r for g, r in rows if g is None]
    leak = any((v[0] or 0) > 0 for r in ctl for v in r.values())
    top = rows[1][1] if len(rows) > 2 else {}
    void = not any((v[0] or 0) > 0 for v in top.values())
    ctx.log("  control (HackRF OFF, first + last): %s" % ("⚠ DELIVERED — something else is on channel" if leak else "0 on both — OK"))
    if void:
        ctx.log("  ⛔ VOID: neither radio delivered at the highest gain — the stimulus, not the receivers")
    LAST = {"lowest": {}, "leak": leak, "void": void}
    for s in sids:
        lowest = [g for g, r in rows if g is not None and (r[s][0] or 0) > 0]
        LAST["lowest"][s] = min(lowest) if lowest else None
        ctx.log("  %s: lowest HackRF gain still delivering = %s" % (s, ("-x %d" % min(lowest)) if lowest else "none"))
    if vb:
        for s in sids:
            C.B.mon(s, "dmr2 vbert off", read_secs=6)
    ctx.record(rx_required=False, kind="hrfsens", relayed=0 if void else 1,
               steps=[{"gain": g, **{s: {"dlv": r[s][0], "rssi": r[s][1],
                                         "vbert": (r[s][2] if vb and len(r[s]) > 2 else None)} for s in sids}}
                      for g, r in rows])
    return 1 if void else 0


if __name__ == "__main__":
    if "--selftest" in sys.argv:
        sys.exit(_pi_selftest())

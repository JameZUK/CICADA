"""montx — capture OUR key-down in the same record format as stock's, for a like-for-like diff.

The stock reference: stock's key is eight AT1846S writes over 1.7 ms, and the control pins move at -13.9 ms (PE3/PE4
audio off), -12.2 ms (PC4 RX front-end off), -12.0 ms (PE0/PA7 off), tx_on at 0, and PE6 antenna to TX at +107 ms
(after the key, not before). This captures ours at the same points. Transmits: three encrypted calls of `secs` each.

Why the ring and not the stream: `iocap_stream --monitor` holds the TX radio's serial port, and `oracle_prefill` needs
that same port to drive the call. The ring's window modes cover the span without contention:
    mode=key    record from arm, FREEZE at the AT1846S tx_on  -> everything BEFORE the key
    mode=voice  record NOTHING until tx_on, then capture forward -> tx_on and everything AFTER
    mode=unkey  freeze on the 0x30 write that clears tx_on      -> the un-key
143 records is ample for a sequence of eight writes and five edges. The ring is left in mode=key afterwards.

Like for like, with one declared difference: stock's capture was plain DMR (field 0x77, 0x2c=0x0dac on the wire); ours
is encrypted DMR, because plain ENC=0 TX is broken on this firmware and must never be scored. Encryption changes the
AMBE payload and the PI/LC frames; it does not change the AT1846S TX entry or the GPIO order, which is what this
compares.

Args: secs=8 (key-down length per call)
"""
import os, re, subprocess, sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import _common as C

HOME = C.HOME                # the bench directory: rftape_fetch.py and iocap_decode.py are deployed there
RX_REQUIRED = False          # this is a TX-side capture; the receiver is not the subject


def fetch(ctx, B, tag):
    txt = B.mon(B.TX_ID, "rf tape dump", read_secs=40, idle_gap=3.0) or ""
    tp = ctx.artifact("dump_%s.txt" % tag)
    open(tp, "w").write(txt)
    rp = ctx.artifact("ring_%s.bin" % tag)
    r = subprocess.run(["python3", os.path.join(HOME, "rftape_fetch.py"), "--from-text", tp, rp],
                       capture_output=True, text=True)
    if r.returncode != 0 or not os.path.exists(rp):
        ctx.log("    fetch failed: %s" % " ".join(((r.stdout or "") + (r.stderr or "")).split())[:150])
        return []
    d = subprocess.run(["python3", os.path.join(HOME, "iocap_decode.py"), rp],
                       capture_output=True, text=True)
    out = (d.stdout or "") + (d.stderr or "")
    open(ctx.artifact("decode_%s.txt" % tag), "w").write(out)
    return [ln for ln in (d.stdout or "").splitlines()
            if re.match(r"\s*\d+\.\d+\s+\d+\s+\S", ln)]


def phase(ctx, B, mode, secs, tag):
    ctx.log("── window %s (rf tape mode=%s) ──" % (tag, mode))
    B.mon(B.TX_ID, "rf tape clear", read_secs=12)
    B.mon(B.TX_ID, "rf tape mode %s" % mode, read_secs=12)   # NB: re-arms the ring itself
    B.mon(B.TX_ID, "rf tape on", read_secs=12)
    try:
        rec = C.one_call(ctx, secs=secs, rx_required=False)
        ctx.log("  call: relayed=%s valid=%s" % (rec.get("relayed"), rec.get("valid")))
    except C.HarnessCrash as e:
        ctx.log("  call harness crashed: %s" % e)
        rec = {}
    B.mon(B.TX_ID, "rf tape off", read_secs=12)
    st = " ".join((B.mon(B.TX_ID, "rf tape", read_secs=15) or "").split())
    ctx.log("  %s" % st[:150])
    lines = fetch(ctx, B, tag)
    ctx.log("  %d records" % len(lines))
    return lines, rec


def run(ctx, args):
    import benchctl as B
    secs = int(args.get("secs", "8"))

    before, r1 = phase(ctx, B, "key", secs, "before")
    keyi = [i for i, ln in enumerate(before)
            if re.search(r"RF-WR\s+reg 30 = ([0-9a-f]{4})", ln)
            and int(re.search(r"reg 30 = ([0-9a-f]{4})", ln).group(1), 16) & 0x40]
    ctx.log("")
    if before:
        ctx.log("  ── OUR LAST 14 RECORDS BEFORE/AT tx_on (stock: 8 writes over 1.7 ms) ──")
        for ln in before[-14:]:
            ctx.log("      " + ln.strip()[:112])
        gp = [ln for ln in before if " GPIO " in ln]
        ctx.log("  GPIO edges in the pre-key window: %d" % len(gp))
        for ln in gp[-8:]:
            ctx.log("      " + ln.strip()[:112])
    ctx.log("  tx_on writes seen: %d" % len(keyi))

    after, r2 = phase(ctx, B, "voice", secs, "after")
    # The un-key. Modes key and voice both anchor on the key, and neither reaches the end of an 8 s call (143
    # records is about 840 ms). A plain wrap window does not work either: after the call the idle poll (0x30 + 0x0d
    # every 100 ms) refills 143 records in about 7 s, evicting the un-key before the harness stops the tape. So
    # mode=unkey triggers instead: it freezes on the 0x30 write that clears tx_on, the mirror of stock's TRIG=key
    # for the falling edge, and does not depend on how fast the harness is.
    tail, r3 = phase(ctx, B, "unkey", secs, "unkey")
    if tail:
        ctx.log("")
        ctx.log("  ── THE UN-KEY (last records of the call) ──")
        for ln in tail[-18:]:
            ctx.log("      " + ln.strip()[:112])
        amp = [ln for ln in tail if "E mask=0008" in ln or "E mask=0010" in ln]
        ctx.log("  PE3/PE4 (audio amp) edges in the tail: %d" % len(amp))
        for ln in amp:
            ctx.log("      " + ln.strip()[:112])
        unk = [ln for ln in tail if re.search(r"RF-WR\s+reg 30 = ([0-9a-f]{4})", ln)
               and not (int(re.search(r"reg 30 = ([0-9a-f]{4})", ln).group(1), 16) & 0x40)]
        ctx.log("  window ends at the un-key: %s" % ("yes — " + unk[-1].strip()[:70] if unk else "NO — the trigger never fired"))
        if not amp:
            ctx.log("      ⚠ NO PE3/PE4 EDGE AT THE UN-KEY. Either the restore never ran — which would")
            ctx.log("        leave RX audio dead after every TX — or they were already at the restored")
            ctx.log("        level so the edge filter suppressed it. `rf tape` prints the suppressed")
            ctx.log("        re-assert count; a non-zero count distinguishes the two.")
    ctx.log("")
    if after:
        ctx.log("  ── OUR FIRST 14 RECORDS FROM tx_on ONWARD (stock: PE6 SET at +107 ms) ──")
        for ln in after[:14]:
            ctx.log("      " + ln.strip()[:112])
        pe6 = [ln for ln in after if "E mask=0040" in ln]
        ctx.log("  PE6 (antenna) edges after the key: %d" % len(pe6))
        for ln in pe6[:4]:
            ctx.log("      " + ln.strip()[:112])
        if not pe6:
            ctx.log("      ⚠ NO PE6 EDGE AFTER THE KEY. Stock switches the antenna 107 ms AFTER tx_on;")
            ctx.log("        if we never switch it here, either it was set BEFORE the key (see the")
            ctx.log("        pre-key window above) or it is not driven on this path at all.")

    B.mon(B.TX_ID, "rf tape mode key", read_secs=12)   # restore the default window
    ctx.record(rx_required=False, relayed=1, kind="montx",
               before_records=len(before), after_records=len(after), tail_records=len(tail),
               tx_on_seen=len(keyi), relayed_1=r1.get("relayed"), relayed_2=r2.get("relayed"))
    ctx.log("")
    ctx.log("⇒ both windows are in the run dir as decode_before.txt / decode_after.txt, in the SAME")
    ctx.log("  format as captures/stocktx — so iodiff.py compares them directly.")
    return 0

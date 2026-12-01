#!/usr/bin/env python3
"""iocap_stream.py — live capture from the radio: "Wireshark, but for all peripherals".

The device streams every capture record (40 bytes) out of stock's own CDC sender on EP 0x81 as it is
written to the ring. This is the HOST half.

Note: the host must HOLD THE PORT OPEN AND READ CONTINUOUSLY, started BEFORE the run — this tool's one critical job.
cdc_acm only submits IN URBs while the port is OPEN, so with no reader nothing drains the endpoint, and the device side
then looks perfect (ep1_mps=0x40, devstate=3 CONFIGURED, daddr EF set, txcalls == total, STAT_TX=VALID) except that
ep1r_pre is also VALID: the previous transfer was never collected.

Records are self-framing: each is RECSZ bytes and every producer emits whole records, but a USB resync after any gap
still needs an anchor, so the tick field's monotonicity is validated and the stream resynced on failure rather than
silently mis-parsed after a shift.

  python3 iocap_stream.py /dev/ttyACM0                 # live text view
  python3 iocap_stream.py /dev/ttyACM0 --pcap out.pcap # + PCAP for Wireshark
  python3 iocap_stream.py /dev/ttyACM0 --raw out.bin   # + raw records, for byte-comparison vs the ring
"""
import sys, os, time, struct, argparse, signal

# A run can be terminated by its harness (timeout, teardown, or simply "the call is over"). The raw
# file is buffered and only closed in a finally block, so a default SIGTERM would discard whatever had
# not been flushed — silently truncating the capture. Turn it into a clean loop exit instead.
_STOP = {"now": False}
def _on_term(_sig, _frm):
    _STOP["now"] = True

RECSZ = 40
TICK_OFF = 36
# Note: from ring magic B7 the DEVICE shifts the stamp right by 4, so a tick is 16 core cycles (the wrap period does not
# move: see iocap_decode.wrap_seconds). The stream carries records only — no header — so it cannot read the magic and
# must be TOLD. Default to the current builder's shift; --tick-shift overrides when replaying against an older image.
# Getting this wrong makes every printed time 16x off, the class of silent error the per-magic scaling in iocap_decode
# exists to prevent.
CORE_HZ = 120e6
TICK_SHIFT_DEFAULT = 4
TAG_AUX = 0x80
SUBS = {0x01: "RF-WR", 0x02: "RF-RD", 0x03: "HPI-TX", 0x04: "GPIO",
        0x05: "GPIOSNAP", 0x06: "STATS", 0x07: "ANALOG", 0x08: "TICK", 0x09: "NAND"}
DLT_USER0 = 147          # Wireshark's reserved private range; no dissector needed to view/filter


HPI_SYNC = b"\x84\xa9\x61"        # every HPI packet starts with it — a 24-bit framing anchor
GPIO_PORTS = {0x42, 0x43, 0x44, 0x46}
# Secondary only. The stamp wraps every 35.791 s, so no threshold can reject more than a fraction of
# random values; the structural tests below do the real work. 30 s leaves margin over the largest
# legitimate sparse gap seen on the bench.
MAX_GAP_TICKS = 3_600_000_000


def plausible(rec, prev_tick):
    """Is this 40-byte window a REAL record, or are we misaligned?

    Note: T2 MAKES THIS MATTER. With one record per packet a lost packet costs exactly one record and the byte stream
    stays aligned; packing 64 B per packet makes records STRADDLE packets, so a lost packet removes a non-multiple of
    RECSZ and everything after it is misframed. Rejecting only an all-zero record would let plausible-looking garbage
    through and report it as data.
    Two independent conditions, because either alone is weak:
      * the tag must be a known AUX sub-type or a legal HPI length;
      * the stamp must be within MAX_GAP_TICKS of the previous one, MODULO 2**32 so a genuine wrap
        (a decrease of ~2**32) still passes while a random 32-bit value almost never does.
    """
    tag = rec[0]
    # Note: STRUCTURE FIRST, AND IT IS WHAT ACTUALLY WORKS. The tick test alone lets garbage windows through (17 on one
    # real capture) — CPS-session residue sitting in the tty buffer at the two boundaries, whose random tags look like
    # legal HPI lengths and whose random stamps land inside the gap threshold. They decode as records with 8-10 s
    # "gaps", which is how a too-WEAK check masquerades as a too-tight one. Every record type carries structure; use it.
    if tag & 0x80:
        sub = tag & 0x7F
        if sub not in SUBS:
            return False
        if sub == 0x03 and rec[2:5] != HPI_SYNC:        # HPI-TX carries a whole packet
            return False
        if sub in (0x01, 0x02) and rec[1] > 0x7F:       # AT1846S registers are 7-bit
            return False
        if sub == 0x04 and rec[1] not in GPIO_PORTS:    # only A/C/E are hooked
            return False
    # Note: THE MINIMUM LEGAL HPI-RX LENGTH IS 6, NOT 1. A frame is sync(3) + len(2) + type(1) before a single payload
    # byte, so tags 1..5 cannot occur — a test like `tag >= 3` before checking the sync would let tags 1 and 2 through
    # with NO structural check at all, leaving only the tick test between garbage and the output (a misframed window
    # with tag 0x02 reaches the raw file that way).
    elif not (6 <= tag <= 0x7F):
        return False
    elif rec[1:4] != HPI_SYNC:                          # HPI-RX: the packet begins with the sync
        return False
    if prev_tick is not None:
        if ((struct.unpack_from("<I", rec, TICK_OFF)[0] - prev_tick) & 0xFFFFFFFF) > MAX_GAP_TICKS:
            return False
    return True


def decode(rec):
    """-> (bus, detail). Mirrors iocap_decode so stream and ring render identically."""
    tag = rec[0]
    if tag & TAG_AUX:
        sub = tag & 0x7F
        name = SUBS.get(sub, "AUX?")
        if sub == 0x01:
            return name, "reg %02x = %04x" % (rec[1], (rec[2] << 8) | rec[3])
        if sub == 0x02:
            return name, "reg %02x -> %04x" % (rec[1], (rec[2] << 8) | rec[3])
        if sub == 0x03:
            ln = rec[1]
            return name, "len=%d %s" % (ln, rec[2:2 + min(ln, 12)].hex())
        if sub == 0x09:
            a, n_ = struct.unpack_from("<2I", rec, 4)
            zone = ("factory cal" if 0x02F60000 <= a < 0x02F80000 else
                    "codeplug" if 0x02F00000 <= a < 0x02F60000 else "")
            return name, "read %08x len=%d %s" % (a, n_, zone)
        if sub == 0x08:
            return name, "TIMER%d  ms_count=%d" % (rec[1], struct.unpack_from("<I", rec, 4)[0])
        if sub == 0x0a:
            return name, "EXTI0 edge PD0=%d IDR=%04x" % (rec[1], struct.unpack_from("<I", rec, 4)[0] & 0xFFFF)
        if sub == 0x0b:
            a, b = struct.unpack_from("<2I", rec, 4)
            return name, "read port %02x IDR=%04x mask=%04x" % (rec[1], a & 0xFFFF, b & 0xFFFF)
        if sub == 0x07:
            q = struct.unpack_from("<8I", rec, 4)
            return name, ("dac0=%d dac1=%d pwm=%d/%d dacctl=%08x t2ctl=%08x apb1en=%08x"
                          % (q[0] & 0xFFF, q[1] & 0xFFF, q[2] & 0xFFFF, q[3] & 0xFFFF, q[4], q[5], q[6]))
        if sub == 0x06:
            # The counters arrive IN BAND, so a stream can report its own health even when the CPS read that would carry
            # them fails.
            q = struct.unpack_from("<8I", rec, 4)
            return name, ("seq=%d sent=%d busy=%d overrun=%d | notarm=%d expired=%d devstate=%d "
                          "empty=%d" % q)
        if sub == 0x04:
            port = {0x42: "A", 0x43: "B", 0x44: "C", 0x46: "E"}.get(rec[1], "p%02x" % rec[1])
            return name, "%s mask=%04x -> %s" % (port, (rec[2] << 8) | rec[3], "SET" if rec[4] else "CLR")
        return name, rec[1:8].hex()
    if tag == 0:
        return None, None
    return "HPI-RX", "len=%d %s" % (tag, rec[1:1 + min(tag, 12)].hex())


def stream_monitor(ns):
    """The MONITOR's transport: `#R <seq8> <40-byte record hex>` lines on the REPL.

    ONE TOOL, TWO TRANSPORTS — deliberately not a second script. Stock streams RAW records on its own
    CDC endpoint and has to be armed through the CPS redirect; the monitor has a text REPL, so it
    frames each record as a line. Everything downstream is identical because the RECORD is identical,
    which is the entire point of the format work: decode(), plausible() and the outputs below are
    shared, so a monitor capture and a stock capture cannot drift apart in the tooling.

    Loss is the device's to report, not ours to infer: the firmware counts records the writer lapped
    before they were sent, and the seq in each line makes a gap visible here as well.
    """
    import serial
    ser = serial.Serial(ns.port, 115200, timeout=0.2)
    ser.reset_input_buffer()                       # kill any residue from a previous session
    buf = _start_monitor_stream(ser)
    if buf is None:
        ser.close()
        print("⛔ NO STREAM: `rf tape stream on` sent %d times, no `#R` record came back within %.0f s each — "
              "the capture would be EMPTY. Check `rf tape` on the radio (frozen=1? off?)."
              % (START_TRIES, START_WAIT_S), file=sys.stderr)
        return 3
    raw = open(ns.raw, "wb") if ns.raw else None
    t0, n, bad, last_seq = time.time(), 0, 0, None
    gaps = 0
    try:
        while not _STOP["now"] and (not ns.secs or time.time() - t0 < ns.secs):
            buf += ser.read(4096) or b""
            while b"\n" in buf:
                line, buf = buf.split(b"\n", 1)
                line = line.strip()
                if not line.startswith(b"#R "):
                    continue                        # command echo, banners, anything else
                parts = line.split()
                if len(parts) != 3 or len(parts[2]) != RECSZ * 2:
                    bad += 1
                    continue
                try:
                    seq = int(parts[1], 16)
                    rec = bytes.fromhex(parts[2].decode())
                except ValueError:
                    bad += 1
                    continue
                if last_seq is not None and seq != last_seq + 1:
                    gaps += 1                       # the device also counts this; both are reported
                last_seq = seq
                n += 1
                if raw:
                    raw.write(rec)
                if not ns.quiet:
                    print("%8d  %s" % (seq, decode(rec)), flush=True)
            if raw:
                raw.flush()   # the .raw's size is what a recipe's self-test reads; buffered, it reads 0 on good runs
    finally:
        try:
            ser.write(b"\r\nrf tape stream off\r\n")
            ser.flush()
        except Exception:
            pass
        if raw:
            raw.close()
        ser.close()
    el = time.time() - t0
    print("\n%d records in %.1f s (%.0f rec/s) · %d malformed · %d sequence gaps"
          % (n, el, n / el if el else 0, bad, gaps), file=sys.stderr)
    if gaps:
        print("⚠ a gap means the writer lapped the reader — ask the device: `rf tape stream` prints "
              "its own LOST count, which is the authoritative number.", file=sys.stderr)
    return 0


# A stream START is a command, and a command SENT is not a command that WORKED (R-C1). Unchecked, a radio that does not
# answer (just re-enumerated, or its ring frozen) produces a zero-record "capture" that runs its whole window while
# someone keys into it.
START_TRIES, START_WAIT_S = 3, 3.0

def _start_monitor_stream(ser, tries=START_TRIES, wait_s=START_WAIT_S, clock=time.time):
    """Send `rf tape stream on` until a `#R` record line comes back; return the bytes read so far (the stream loop
    continues from them), or None when no record arrived after `tries` sends."""
    buf = b""
    for _ in range(tries):
        ser.write(b"\r\nrf tape stream on\r\n")
        t_end = clock() + wait_s
        while clock() < t_end:
            buf += ser.read(4096) or b""
            if b"\n#R " in b"\n" + buf:
                return buf
    return None


def _selftest():
    """Proves the start check both ways: a radio that streams passes; a silent one and a frozen one (echo, no records)
    FAIL."""
    class Fake:
        def __init__(self, replies): self.replies, self.writes = list(replies), 0
        def write(self, b): self.writes += 1
        def read(self, n): return self.replies.pop(0) if self.replies else b""
    t = [0.0]
    def clock(): t[0] += 0.5; return t[0]
    ok = Fake([b"rf tape stream on\r\niocap STREAM on\r\n", b"#R 00000001 " + b"00" * RECSZ + b"\r\n"])
    assert _start_monitor_stream(ok, clock=clock) is not None, "a streaming radio must pass"
    silent = Fake([])
    assert _start_monitor_stream(silent, clock=clock) is None, "a silent radio must FAIL"
    assert silent.writes == START_TRIES, "the start must be re-sent %d times" % START_TRIES
    frozen = Fake([b"iocap STREAM on\r\nstream=ON  sent=0  LOST=0\r\n"])
    assert _start_monitor_stream(frozen, clock=clock) is None, "echo without records (frozen ring) must FAIL"
    late = Fake([b""] * 7 + [b"#R 00000002 " + b"00" * RECSZ + b"\r\n"])
    assert _start_monitor_stream(late, clock=clock) is not None, "a radio that answers the re-send must pass"
    print("iocap_stream selftest: 4/4 (streaming ok, silent FAIL, frozen FAIL, late ok)")
    return 0


def main():
    if "--selftest" in sys.argv[1:]:
        return _selftest()
    ap = argparse.ArgumentParser()
    ap.add_argument("port")
    ap.add_argument("--pcap")
    ap.add_argument("--raw")
    ap.add_argument("--quiet", action="store_true")
    ap.add_argument("--arm-secs", type=int, default=0,
                    help="override the arm window (s). Diagnostic: if the accounted armed\n"
                         "window does not grow with this, the deadline is NOT what stops the drain.")
    ap.add_argument("--tick-shift", type=int, default=TICK_SHIFT_DEFAULT,
                    help="device stamp shift (K1). 4 from ring magic B7; 0 for older images.")
    ap.add_argument("--secs", type=float, default=0.0,
                    help="stop after N seconds (0 = until Ctrl-C). A bounded run is what lets this "
                         "be driven from a benchctl recipe without a hang.")
    ap.add_argument("--monitor", action="store_true",
                    help="OUR monitor's transport: read `#R` record lines off the REPL instead of "
                         "raw records off stock's CDC endpoint. Same records, same decoder.")
    ap.add_argument("--no-arm", action="store_true",
                    help="skip the arming read (device stays disarmed unless already armed)")
    ap.add_argument("--key-ms", type=int, default=0,
                    help="SP-1 software stock-PTT: key DURATION in ms (clamped [10,30000]). Posted BEFORE "
                         "arming; the oracle keys via its own PTT path after --key-delay-ms and AUTO-UN-KEYS "
                         "after --key-ms (anti-stuck-key: a DWT deadline clears PE5 directly).")
    ap.add_argument("--key-delay-ms", type=int, default=25000,
                    help="SP-1: delay before the software key fires (clamped [0,30000]). Sized to cover "
                         "arm + re-enumeration (~20-30s) so the device keys AFTER the stream is up.")
    ns = ap.parse_args()

    if ns.monitor:
        return stream_monitor(ns)

    import serial

    # SP-1 software stock-PTT (v2): post the KEY BEFORE arming, while the device is still in CPS mode.
    # The KEY read only SETS FLAGS (it does NOT key synchronously — a queue-send from the CPS handler
    # yields the scheduler and hangs the read), with a DELAY so the device keys AFTER the stream is up
    # (arm + re-enumeration take ~20-30s). The device keys autonomously and auto-un-keys after key_ms.
    if ns.key_ms > 0:
        try:
            sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))   # benchlib.py sits beside this file
            import benchlib as B
            dur = max(10, min(30000, ns.key_ms))
            # THE DELAY RIDES IN THE READ LENGTH, AND A READ OVER 255 BYTES IS SPLIT INTO CPS CHUNKS whose second lands
            # off the KEY offset (the redirect's "any other read" branch). The firmware's own clamp is 30 s but the
            # TRANSPORT ceiling is (255-1)*100 = 25400 ms (measured: a 30000 ms delay, len 301, posted "ok" and never
            # keyed on 6 of 6 reps).
            dly = max(0, min(25400, ns.key_delay_ms))
            if dly != ns.key_delay_ms:
                print("KEY delay %d ms exceeds the single-CPS-chunk ceiling — clamped to %d ms"
                      % (ns.key_delay_ms, dly), file=sys.stderr, flush=True)
            key_off = 0x0700E000 + (dur // 10)          # offset carries the DURATION (ms/10)
            key_len = (dly // 100) + 1                   # LENGTH carries the DELAY (ms/100 + 1)
            okk, _ = B.cps_read(ns.port, key_off, key_len, "/tmp/_key.bin", quiet=ns.quiet)
            print("KEY: dur=%d ms delay=%d ms via 0x%08x len=%d -> %s"
                  % (dur, dly, key_off, key_len, "ok" if okk else "FAILED"), file=sys.stderr, flush=True)
        except Exception as e:
            print("KEY post failed: %s" % e, file=sys.stderr, flush=True)

    # ARM the device. Streaming starts DISARMED at every boot — an always-on stream breaks USB enumeration (and needs a
    # bootloader recovery). The device arms only when the host reads the magic offset through the CPS redirect, i.e.
    # only when a reader is actually attached.
    if not ns.no_arm:
        # Arm through benchlib.cps_read: it refuses if anything holds the port (holding it here is
        # what made the handshake fail), retries the first-attempt failure, and waits out the END
        # re-enumeration so the open below lands on the LIVE device, not the dying one.
        try:
            sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))   # benchlib.py sits beside this file
            import benchlib as B
            # B8: the arm read LENGTH is the arm window IN SECONDS. Size it to this run so the
            # stream releases the endpoint by itself — an armed stream that outlives its reader
            # corrupts the next CPS handshake and can then only be cleared by a power cycle.
            # Note: +60, NOT +20. The ARM flag is set part-way through the CPS session, and the rest of that session
            # plus the re-enumeration wait runs ~28 s before streaming can even begin (measured: a 45 s window left only
            # ~17 s of a 25 s run actually armed, under-reporting delivery by a third for a reason that had nothing to
            # do with the transport). The window must cover arm -> end-of-stream, not just the stream.
            # THE ARM READ MUST FIT IN ONE CPS CHUNK. read_codeplug reads in blocks of at most 255 bytes, and the arm
            # length IS the read length. A longer request is split, the FIRST block lands on ARM_OFF and arms — and
            # every block after it lands on a DIFFERENT offset, which is the redirect's "any other read" branch: DISARM
            # AND FREEZE. An arm of 540 arms and instantly disarms itself, streams 0 records, and leaves the ring frozen
            # (measured: a 480 s rx window gave a 0-byte capture while a 45 s idle window, arm 105, one block, worked).
            arm_s = ns.arm_secs if ns.arm_secs else (max(90, int(ns.secs) + 60) if ns.secs else 300)
            if arm_s > 255:
                print("arm window %d s exceeds the 255-byte single-chunk limit — clamping to 255 "
                      "(a longer arm would DISARM ITSELF on the second CPS block)" % arm_s,
                      file=sys.stderr, flush=True)
                arm_s = 255
            ok, _out = B.cps_read(ns.port, 0x0700F000, arm_s, "/tmp/_arm.bin", quiet=ns.quiet)
            print("arm window: %d s" % arm_s, file=sys.stderr, flush=True)
            print("arm: %s" % ("ok" if ok else "FAILED"), file=sys.stderr, flush=True)
        except Exception as e:
            print("arm failed: %s" % e, file=sys.stderr)

    # Note: FLUSH ON OPEN. The arming CPS session leaves its reply bytes in the tty buffer, and those
    # bytes are what the framing check then has to reject one at a time. Discard them at the source.
    # OPEN AND HOLD the port — cdc_acm only polls an open port. Open only AFTER arming: a second opener during the CPS
    # handshake makes it fail. The re-enumeration wait lives in benchlib.cps_read — one implementation, every caller.
    ser = None
    for _ in range(60):
        try:
            ser = serial.Serial(ns.port, 921600, timeout=0.2)
            ser.reset_input_buffer()   # discard the arming CPS session's reply bytes
            break
        except Exception:
            time.sleep(0.5)
    if ser is None:
        raise SystemExit("port %s never appeared (device not enumerated?)" % ns.port)

    signal.signal(signal.SIGTERM, _on_term)
    signal.signal(signal.SIGINT, _on_term)
    pcap = open(ns.pcap, "wb") if ns.pcap else None
    if pcap:
        pcap.write(struct.pack("<IHHiIII", 0xa1b2c3d4, 2, 4, 0, 0, 0xffff, DLT_USER0))
    raw = open(ns.raw, "wb") if ns.raw else None
    nraw = 0

    buf = bytearray()
    n = dropped = resyncs = reopens = 0
    prev_tick = None      # T2's framing check needs a previous stamp; unset until the first record
    t0 = None
    print("listening on %s — holding the port OPEN (cdc_acm only polls an open port)" % ns.port,
          file=sys.stderr, flush=True)
    t_end = (time.time() + ns.secs) if ns.secs else None
    try:
        while not _STOP["now"]:
            if t_end and time.time() >= t_end:
                break
            try:
                d = ser.read(4096)
            except Exception as e:
                # A mid-stream re-enumeration must not end the capture. Reopen and keep going; the
                # records missed across the gap are the honest cost and are counted, not hidden.
                print("stream: port dropped (%s) — reopening" % str(e)[:60], file=sys.stderr, flush=True)
                try:
                    ser.close()
                except Exception:
                    pass
                ser, reopens = None, reopens + 1
                for _ in range(40):
                    time.sleep(0.5)
                    try:
                        ser = serial.Serial(ns.port, 921600, timeout=0.2); break
                    except Exception:
                        continue
                if ser is None:
                    print("stream: port did not come back — capture ENDS HERE, %d records" % n,
                          file=sys.stderr, flush=True)
                    break
                buf.clear()                      # framing is not preserved across the gap
                continue
            if d:
                buf += d
            while len(buf) >= RECSZ:
                rec = bytes(buf[:RECSZ])
                if not plausible(rec, prev_tick):   # misaligned: slide one byte and re-test
                    buf.pop(0); resyncs += 1; continue
                bus, detail = decode(rec)
                if bus is None:
                    buf.pop(0); resyncs += 1; continue
                del buf[:RECSZ]
                tick = struct.unpack_from("<I", rec, TICK_OFF)[0]
                prev_tick = tick
                if t0 is None:
                    t0 = tick
                ms = ((tick - t0) & 0xFFFFFFFF) / (CORE_HZ / (1 << ns.tick_shift)) * 1e3
                n += 1
                if raw:
                    raw.write(rec)
                    nraw += 1
                    if nraw % 256 == 0:
                        raw.flush()      # bounded loss if we are killed hard anyway
                if pcap:
                    sec = int(ms / 1000.0); usec = int((ms * 1000) % 1000000)
                    pcap.write(struct.pack("<IIII", sec, usec, RECSZ, RECSZ) + rec)
                if not ns.quiet:
                    print("%10.3f ms  %-7s %s" % (ms, bus, detail), flush=True)
    except KeyboardInterrupt:
        pass
    finally:
        for f in (pcap, raw):
            if f:
                f.close()
        # Note: ser can be None: the mid-stream reopen path sets it to None and breaks out when the port does not come
        # back. Calling .close() on that throws AttributeError and — worse — the break ENDS THE CAPTURE EARLY AND
        # SILENTLY (a 75 s TX capture collecting 4316 records where a 45 s idle one collects 20704). A capture that
        # stops early looks like a quiet radio.
        if ser is not None:
            try:
                ser.close()
            except Exception:
                pass
        print("\n%d records, %d resyncs, %d reopens" % (n, resyncs, reopens), file=sys.stderr)


if __name__ == "__main__":
    main()

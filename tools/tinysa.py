#!/usr/bin/env python3
"""tinysa.py — TinySA Ultra driver: occupied-bandwidth measurement of a keyed burst.

WHY THIS EXISTS
---------------
The HackRF IQ -> iq2wav_gated -> `scale-ref` deviation chain (a 99.5-percentile of demodulated phase after auto-offset
removal and gated blanking) can only validate itself: when it reports a discrete bimodality in DMR TX deviation (14/20
keys at 0.376-0.389 rad, 6/20 at 0.467-0.473, ratio 1.23x, no intermediate values), flat capture level and demod
contrast say it is probably not fabricating it — but that is the same instrument validating itself.

The TinySA measures OCCUPIED BANDWIDTH straight off the spectrum. Different hardware, different physics, none of this
project's code in the signal path. For an FM/4FSK carrier OBW ties to deviation through Carson's rule,
BW ~= 2*(dev + fm), so a 1.23x deviation step must show as an OBW step too. If it does, the bimodality is beyond
dispute; if OBW is flat while `scale-ref` splits, the demod chain is lying.

It also gives an ABSOLUTE reference: measure the firmware's TX and a STOCK DMR radio on the same instrument and setup,
and the "how far out of spec" number stops depending on any of this project's software. DMR at spec (+/-1944 Hz outer,
4800 sym/s) should occupy roughly 8.7 kHz.

Note: HONEST LIMITS -- do not oversell this:
  * OBW is a PROXY for deviation, not a measurement of it. It is sensitive to RBW and includes the
    symbol-rate contribution, so it will not yield +/-Hz directly. Use it for RATIOS and for
    ours-vs-stock comparison, not as an absolute deviation figure.
  * DMR is TDMA-bursted (~30 ms on/off). A single sweep aliases against the gating -- MAX HOLD across
    a whole key is mandatory, which is what this driver sets up.
  * It cannot decode. dsd-fme remains the oracle for calls/colour code.
  * Amplitude accuracy is not calibrated here; OBW only needs relative levels, which is why this is
    still useful without calibration.

WARNING: INPUT-POWER SAFETY -- READ BEFORE CONNECTING ANYTHING
  TinySA Ultra ABSOLUTE MAX input: +10 dBm. Above that the first mixer is destroyed.
  Best measurement level: -30 to -20 dBm. DC on the input also kills it -- use a DC block if the
  tap could carry bias.

  A D868 on UHF puts out ~+30 dBm at Low (pwr 0) and ~+37..+38.5 dBm at Turbo (pwr 3). So:

      pad        Low (+30)      Turbo (+38.5)
      15 dB      +15 dBm  XX    +23.5 dBm  XX      <- 15 dB is NOT ENOUGH, even at Low
      40 dB      -10 dBm  ok    -1.5 dBm   marginal
      60 dB      -30 dBm  ok    -21.5 dBm  ok      <- target

  NEVER connect the through-line. Either:
    (a) a SNIFFER STUB / small antenna near the dummy load -- typically -40..-60 dBm, zero damage
        risk, and OBW needs only RELATIVE levels so nothing is lost. This is the recommended setup
        and is almost certainly how the HackRF is already coupled; or
    (b) a DIRECTIONAL COUPLER (-20..-30 dB coupled port) PLUS >=30 dB of pads.

USAGE
  tinysa.py <port> arm    [--center 435125000] [--span 60000] [--rbw 1]
  tinysa.py <port> read   [--center 435125000] [--span 60000]
  tinysa.py <port> probe
  tinysa.py --selftest      the command layer returns at the prompt, not the port timeout (fake port + mutant)

  arm   configure span/RBW, enable max-hold, clear it, resume sweeping. Call BEFORE keying.
  read  pause, pull the trace, report OBW(99% power) and the -26 dB bandwidth. Call AFTER the key.
  probe identify the device and print its version (use this to find the right port first).

Protocol: USB CDC, text commands, prompt "ch> ". Commands used are the documented TinySA set:
  pause / resume / sweep <start> <stop> / rbw <kHz|auto> / calc <off|maxh> / data 2 (ACTUAL — see DATA_ACTUAL)
"""
import sys, time

try:
    import serial
except ImportError:          # only a real port needs it; --selftest runs in the build without pyserial
    serial = None


class TinySA:
    def __init__(self, port, baud=115200, timeout=2.0):
        if serial is None:
            sys.exit("pyserial required")
        self.s = serial.Serial(port, baud, timeout=timeout)
        time.sleep(0.2)
        self.s.reset_input_buffer()

    def read_prompt(self, limit_s):
        """Read until the `ch>` prompt (or limit_s). Not `self.s.read(4096)`: pyserial's read(n) BLOCKS until n bytes
        or the port timeout (2 s), and a TinySA reply is tens of bytes, so every command would cost 2 s — ten setup
        commands then push every sweep and screen capture AFTER a key that has already been fired, and the TinySA "sees
        no carrier" on an empty channel. Read only what is waiting, block for at most one byte, and stop at the
        prompt."""
        out, end = b"", time.time() + limit_s
        while time.time() < end:
            chunk = self.s.read(self.s.in_waiting or 1)
            if chunk:
                out += chunk
                if out.rstrip().endswith(b"ch>"):
                    break
        return out

    def cmd(self, c, settle=0.0):
        """Send a command and return its response with the echo and prompt stripped."""
        self.s.write((c + "\r\n").encode())
        self.s.flush()
        if settle:
            time.sleep(settle)
        out = self.read_prompt(3.0)
        txt = out.decode("utf-8", "replace")
        lines = [l for l in txt.splitlines() if l.strip() and not l.strip().startswith("ch>")]
        if lines and lines[0].strip() == c.strip():      # device echoes the command
            lines = lines[1:]
        return "\n".join(lines)

    def close(self):
        try: self.s.close()
        except Exception: pass


def arm(d, center, span, rbw):
    """Configure for a burst measurement and start accumulating max-hold."""
    start, stop = center - span // 2, center + span // 2
    d.cmd("pause")
    d.cmd(f"sweep {start} {stop}")
    d.cmd(f"rbw {rbw}")            # kHz; 1 kHz resolves an ~8.7 kHz DMR channel adequately
    d.cmd("calc off")              # clear any previous accumulation...
    d.cmd("calc maxh")             # ...then arm max-hold so the whole TDMA burst is captured
    d.cmd("resume")
    return dict(start=start, stop=stop, rbw=rbw)


def obw_from(vals, center, span):
    """Occupied-bandwidth maths on an already-captured trace (dBm per point)."""
    if not vals or len(vals) < 16:
        return dict(error=f"trace too short ({0 if not vals else len(vals)} points)")

    n = len(vals)
    start, stop = center - span // 2, center + span // 2
    hz_per_pt = (stop - start) / float(n - 1)

    # dBm -> linear power for the 99 % occupied-bandwidth integral
    lin = [10.0 ** (v / 10.0) for v in vals]
    total = sum(lin)
    if total <= 0:
        return dict(error="no power in trace")

    # 99 % OBW: trim 0.5 % of total power from each edge (ITU method)
    edge = total * 0.005
    acc = 0.0; lo = 0
    for i, p in enumerate(lin):
        acc += p
        if acc >= edge: lo = i; break
    acc = 0.0; hi = n - 1
    for i in range(n - 1, -1, -1):
        acc += lin[i]
        if acc >= edge: hi = i; break
    obw = (hi - lo) * hz_per_pt

    # -26 dB bandwidth, relative to the trace peak (the classic emission-mask figure)
    pk = max(vals); thr = pk - 26.0
    idx = [i for i, v in enumerate(vals) if v >= thr]
    bw26 = (idx[-1] - idx[0]) * hz_per_pt if len(idx) >= 2 else 0.0

    noise = sorted(vals)[: max(1, n // 10)]
    floor = sum(noise) / len(noise)
    return dict(points=n, peak_dbm=pk, floor_dbm=floor, snr_db=pk - floor,
                obw99_hz=obw, bw26_hz=bw26, hz_per_pt=hz_per_pt)



# WHICH TRACE `data` RETURNS. tinySA firmware main.c cmd_data:
#     static const uint8_t sel_conv[]={TRACE_TEMP, TRACE_STORED, TRACE_ACTUAL};  -> data 0=TEMP, 1=STORED, 2=ACTUAL
# `data 0` is the TEMP scratch buffer, not the measurement: on the bench it showed a key's carrier only in the FIRST
# trace and floor for the rest of an 8.5 s carrier the HackRF saw continuously (a no-key control read floor throughout).
# The live trace is ACTUAL = 2 (also what `scan ... outmask 2` returns).
# https://tinysa.org/wiki/pmwiki.php?n=Main.USBInterface
DATA_ACTUAL = 2
LAST_STATS = {}   # sweepmax's per-poll evidence for the last call: peaks[], distinct, short


def capture_png(d, path, w=480, h=320):
    """READ THE INSTRUMENT ITSELF: `capture` dumps the LCD as w*h RGB565 (the Ultra is 480x320); written as a PNG so
    what the TinySA is actually showing can be looked at, not inferred from a trace array. -> bytes read."""
    import struct, zlib
    d.s.reset_input_buffer()
    d.s.write(b"capture\r\n"); d.s.flush()
    want, buf, t_end = w * h * 2, b"", time.time() + 15
    while len(buf) < want + 64 and time.time() < t_end:       # read only what is waiting (read(n) blocks for n)
        chunk = d.s.read(d.s.in_waiting or 1)
        if chunk:
            buf += chunk
        if buf.rstrip().endswith(b"ch>") and len(buf) >= want:
            break
    i = buf.find(b"capture\r\n")
    px = buf[i + 9:] if i >= 0 else buf
    px = px[:want]
    if len(px) < want:
        return len(px)
    rows = []
    for y in range(h):
        row = bytearray(b"\x00")
        for x in range(w):
            v = struct.unpack_from(">H", px, (y * w + x) * 2)[0]          # big-endian RGB565 on the wire
            row += bytes(((v >> 8) & 0xF8, (v >> 3) & 0xFC, (v << 3) & 0xF8))
        rows.append(bytes(row))
    raw = zlib.compress(b"".join(rows), 6)
    def chunk(t, data):
        return struct.pack(">I", len(data)) + t + data + struct.pack(">I", zlib.crc32(t + data) & 0xFFFFFFFF)
    with open(path, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0))
                + chunk(b"IDAT", raw) + chunk(b"IEND", b""))
    time.sleep(0.3); d.s.reset_input_buffer()
    return len(px)


SCAN_POINTS = 450   # the Ultra's sweep points (the classic tinySA caps scan at 290)


def scan_cmd(d, start, stop):
    """One complete scan, measured data only. The scan takes seconds at 1 kHz RBW, so read until the prompt."""
    d.s.write(("scan %d %d %d 2\r\n" % (start, stop, SCAN_POINTS)).encode()); d.s.flush()
    out = d.read_prompt(30.0)
    lines = [l for l in out.decode("utf-8", "replace").splitlines() if l.strip() and not l.strip().startswith(("ch>", "scan "))]
    return "\n".join(lines)


def sweepmax(d, center, span, rbw, secs):
    """Poll the trace repeatedly for `secs` and keep a per-point MAX in Python.

    Does NOT rely on the device's `calc maxh`: arming max-hold, waiting for the key to finish, then reading gives noise
    on every run (peak -94..-127 dBm, OBW = the full span) while a strong carrier is visible on the screen — if
    `calc maxh` is not accumulating the way assumed, the read returns the CURRENT sweep, which after the key has ended
    is exactly noise. Accumulating host-side is unconditional: whatever the trace returns, the peak is kept across every
    sweep taken WHILE the radio is transmitting."""
    start, stop = center - span // 2, center + span // 2
    d.cmd("pause"); d.cmd(f"sweep {start} {stop}"); d.cmd(f"rbw {rbw}"); d.cmd("resume")
    best = None; sweeps = 0
    # per-poll evidence: each trace's peak, and whether it differs from the previous one. A run of IDENTICAL traces
    # means the TinySA is not sweeping (one stale trace re-read) — not "no carrier".
    LAST_STATS.clear(); LAST_STATS.update(peaks=[], distinct=0, short=0)
    # trace processing PERSISTS across scans ("a fresh scan does not reset this processing" — tinysa-mcp notes). Read
    # the mode the instrument is actually in before measuring, so a stale minh/aver can be seen, not assumed.
    LAST_STATS["calc_before"] = " ".join(d.cmd("trace").split())[:120]   # `calc` has no query form; `trace` reports the traces
    d.cmd("calc off")      # the host accumulates max itself: device-side minh/aver/maxh would distort every scan
    prev = None
    end = time.time() + secs
    while time.time() < end:
        # one SYNCHRONOUS scan per iteration (`scan start stop points outmask`; outmask 2 = measured/ACTUAL, one
        # "value 0.0" pair per line): the documented scripting primitive. Polling `data` while the screen sweeps returns
        # the carrier only in the first trace of every key, with either buffer (TEMP or ACTUAL).
        raw = scan_cmd(d, start, stop)
        vals = []
        for ln in raw.splitlines():
            tok = ln.split()
            if tok:
                try: vals.append(float(tok[0]))
                except ValueError: pass
        if len(vals) < 16:
            LAST_STATS["short"] += 1
            continue
        sweeps += 1
        LAST_STATS["peaks"].append(round(max(vals), 1))
        if sweeps <= 3:   # does the instrument STAY on the window that was set? read its own sweep range back
            LAST_STATS.setdefault("sweep_rb", []).append(" ".join(d.cmd("sweep", settle=0.05).split())[:40])
        if vals != prev:
            LAST_STATS["distinct"] += 1
        prev = vals
        if best is None or len(best) != len(vals):
            best = vals[:]
        else:
            best = [a if a > b else b for a, b in zip(best, vals)]
    return best, sweeps


def read(d, center, span):
    d.cmd("pause")
    raw = d.cmd("data %d" % DATA_ACTUAL, settle=0.4)
    vals = []
    for tok in raw.split():
        try: vals.append(float(tok))
        except ValueError: pass
    return obw_from(vals, center, span)


def _report(r):
    if r["snr_db"] < 10.0:
        print(f"** WEAK/ABSENT SIGNAL: peak-floor only {r['snr_db']:.1f} dB — no key in this window, "
              f"or level too low. OBW below is MEANINGLESS.")
    print(f"peak={r['peak_dbm']:.1f}dBm floor={r['floor_dbm']:.1f}dBm snr={r['snr_db']:.1f}dB "
          f"pts={r['points']} ({r['hz_per_pt']:.0f} Hz/pt)")
    print(f"OBW99={r['obw99_hz']:.0f} Hz   BW-26dB={r['bw26_hz']:.0f} Hz")


def selftest():
    """the command layer must return at the prompt, not at the port timeout. A fake port models pyserial exactly:
    read(n) blocks until n bytes or `timeout`. MUTANT: a `read(4096)` loop must be caught taking the timeout."""
    class FakePort:
        def __init__(self, reply, timeout=2.0):
            self.buf, self.timeout, self.t_slept = b"", timeout, 0.0
            self.reply = reply
        def write(self, b):
            self.buf += b.rstrip(b"\r\n") + b"\r\n" + self.reply + b"ch> "
        def flush(self): pass
        @property
        def in_waiting(self): return len(self.buf)
        def read(self, n):
            if n > len(self.buf):
                self.t_slept += self.timeout          # pyserial: blocks for the timeout when n bytes never arrive
            out, self.buf = self.buf[:n], self.buf[n:]
            return out
        def reset_input_buffer(self): self.buf = b""
    ok = True
    d = TinySA.__new__(TinySA)
    d.s = FakePort(b"usage: lna off|on\r\n")
    r = d.cmd("lna")
    good = r == "usage: lna off|on" and d.s.t_slept == 0.0
    print("  cmd: reply %r, blocked %.1f s  %s" % (r, d.s.t_slept, "ok" if good else "WRONG")); ok &= good
    d.s = FakePort(b"".join(b"%.6e 0.0\r\n" % (-120.0 + i) for i in range(SCAN_POINTS)))
    vals = [float(l.split()[0]) for l in scan_cmd(d, 1, 2).splitlines()]
    good = len(vals) == SCAN_POINTS and d.s.t_slept == 0.0
    print("  scan: %d points, blocked %.1f s  %s" % (len(vals), d.s.t_slept, "ok" if good else "WRONG")); ok &= good
    # MUTANT — the pre-fix loop (read(4096) per chunk) on the same fake must show the 2 s stall, or the fake proves nothing
    f = FakePort(b"usage: lna off|on\r\n"); f.write(b"lna")
    out = b""
    while True:
        ch = f.read(4096)
        out += ch
        if not ch or out.rstrip().endswith(b"ch>"):
            break
    good = f.t_slept >= 2.0
    print("  mutant read(4096): blocked %.1f s  %s" % (f.t_slept, "caught" if good else "NOT CAUGHT")); ok &= good
    print("SELFTEST " + ("PASSED" if ok else "FAILED"))
    return 0 if ok else 1


def main(argv):
    a = argv[1:]
    if a and a[0] == "--selftest":
        return selftest()
    if len(a) < 2 or a[0] in ("-h", "--help"):
        print(__doc__); return 2
    port, action = a[0], a[1]
    def opt(name, dflt):
        return type(dflt)(a[a.index(name) + 1]) if name in a else dflt
    center = opt("--center", 435125000)
    span   = opt("--span", 60000)
    rbw    = opt("--rbw", 1)

    d = TinySA(port)
    try:
        if action == "probe":
            print(d.cmd("version"))
            print(d.cmd("info"))
        elif action == "arm":
            cfg = arm(d, center, span, rbw)
            print(f"ARMED max-hold {cfg['start']}..{cfg['stop']} Hz rbw={cfg['rbw']}kHz — key now, then `read`")
        elif action == "sweepmax":
            secs = opt("--secs", 12)
            best, n = sweepmax(d, center, span, rbw, secs)
            r = obw_from(best, center, span) if best else dict(error="no sweeps returned")
            print(f"(host-side max over {n} sweeps in {secs}s)")
            if "error" not in r: _report(r)
            else: print("ERROR:", r["error"]); return 1
        elif action == "read":
            r = read(d, center, span)
            if "error" in r:
                print("ERROR:", r["error"]); return 1
            # Note: a burst that never arrived looks like a narrow, weak trace — say so rather than
            # reporting a meaningless bandwidth, the same discipline as ota_segment's health verdict.
            if r["snr_db"] < 10.0:
                print(f"** WEAK/ABSENT SIGNAL: peak-floor only {r['snr_db']:.1f} dB — "
                      f"no key in this window, or level too low. OBW below is MEANINGLESS.")
            print(f"peak={r['peak_dbm']:.1f}dBm floor={r['floor_dbm']:.1f}dBm snr={r['snr_db']:.1f}dB "
                  f"pts={r['points']} ({r['hz_per_pt']:.0f} Hz/pt)")
            print(f"OBW99={r['obw99_hz']:.0f} Hz   BW-26dB={r['bw26_hz']:.0f} Hz")
            print(f"  (DMR at spec ~= 8700 Hz by Carson; treat as a PROXY/ratio, not absolute deviation)")
        else:
            print(__doc__); return 2
    finally:
        d.close()
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))

def centre_estimates(vals, center, span):
    """-> (power_centroid_Hz, minus26dB_midpoint_Hz or None, snr_dB) for a swept trace.

    ONE copy, imported by tsacarrier.py and the txcarrier recipe — a duplicate would be a second source of truth for the
    bench's FREQUENCY AUTHORITY, the one number that must come from the TinySA and nowhere else.

    Note: THE -26 dB MIDPOINT IS ONLY MEANINGFUL WHEN THE CARRIER CLEARS THE FLOOR BY MORE THAN 26 dB.
    Below that, pk-26 sits at or under the noise floor, EVERY bin passes the threshold, i26 spans the
    whole sweep, and the "midpoint" collapses to the centre of the span — which is then reported as a
    confident offset of +0. That is not a conservative failure; it is a wrong number that looks right.

    MEASURED at 440.000: three readings voided by estimator disagreement, with -26dB returning exactly +0, +0, and
    +14365 while the centroid gave a sane +928 Hz (the recorded figure is +1059). All three were the same bug — a weak
    free-space-coupled carrier and an estimator used outside its domain.

    Outside that domain the estimator is not consulted at all: mid26 is None and the caller falls back
    to the centroid alone, which it already handles. This does NOT loosen the agreement guard — it
    stops feeding that guard a known-garbage input.
    """
    n = len(vals)
    start = center - span // 2
    hz = span / float(n - 1)
    lin = [10.0 ** (v / 10.0) for v in vals]
    floor = sum(sorted(vals)[: max(1, n // 10)]) / max(1, n // 10)
    thr = floor + 6.0
    idx = [i for i, v in enumerate(vals) if v >= thr]
    pk = max(vals)
    snr = pk - floor
    if len(idx) < 4:
        return None, None, snr
    num = sum(lin[i] * (start + i * hz) for i in idx)
    den = sum(lin[i] for i in idx)
    centroid = num / den
    mid26 = None
    if snr >= 29.0:                      # 26 dB + 3 dB margin so the threshold clears the mean floor
        t26 = pk - 26.0
        i26 = [i for i, v in enumerate(vals) if v >= t26]
        # Note: AND THE -26 dB REGION MUST LOOK LIKE A SIGNAL, NOT LIKE THE WHOLE SWEEP. mid26 is the
        # midpoint of the FIRST and LAST bin over threshold, so a single noise bin far from the
        # carrier drags it arbitrarily far. That is not hypothetical: at 440.000 with SNR 35.7 dB —
        # comfortably past the margin above — it returned +8753 Hz while the centroid gave +943, and
        # on a weaker sweep +14365 against +928. The cause is MAX-HOLD: the trace keeps the highest
        # value seen per bin, so the noise floor's excursions are much higher than its mean, and
        # pk-26 sits only (snr-26) dB above that mean — under 10 dB here. Noise crosses it easily.
        #
        # A real carrier's -26 dB occupied width is a small fraction of a 60 kHz span. If the region
        # covers more than a third of the sweep, the threshold is cutting noise rather than signal and
        # the midpoint means nothing, so it is not reported. This is a consistency check on the
        # estimator's OWN inputs — not a tolerance widened until the answer agreed.
        if len(i26) >= 2:
            width = (i26[-1] - i26[0]) * hz
            if width <= 0.33 * span:
                mid26 = start + (i26[0] + i26[-1]) / 2.0 * hz
    return centroid, mid26, snr

#!/usr/bin/env python3
"""mon_client.py — ROBUST monitor console client for the flaky socat bridge.

The problem it solves: raw sends over the tcp bridge frequently left residual bytes in the monitor's
line buffer, so the *next* command got garbled (prepended junk -> "? unknown", or an empty line ->
a help dump). This client SYNCHRONISES with ping/pong before every command: it flushes the line,
sends `ping`, and waits for `pong` — proving the console is at a clean prompt — and only then sends the
real command. That eliminates the garbling.

**BENCH STANDARD — use ONE persistent connection for a command sequence.** Each `mon_client.py`
invocation opens a NEW TCP connection; with the socat bridge, rapid per-command reconnects race
the serial side and garble ~50% of longer commands ("? unknown" / "SYNC FAILED"). Running a whole
sequence over a SINGLE persistent socket (via `--file <script>` or the import API + `cmd_retry`) is
reliable: zero garbling across long sequences. This is the standard bench method going forward.

Usage:
  mon_client.py <endpoint> --file <script.txt>               # STANDARD: persistent-connection script
  mon_client.py <endpoint> "<command>" [read_secs]           # one-shot (new connection each time)
  mon_client.py tcp:bench-host.example:5555 "id"
  mon_client.py tcp:bench-host.example:5555 --fire "audio rx"   # sync+send, don't wait (long cmds)

endpoint: /dev/ttyACMn, ssh:user@host:/dev/... (a radio on another host), or tcp:host:port. read_secs default 6. --fire = sync + send + return immediately
(for long-running commands like the 90s pump that you drive by ear after unplugging).

Importable:  from mon_client import Mon;  m=Mon("tcp:host:5555");  print(m.cmd("id"));  m.close()
"""
import re
import socket, sys, time

def _crc16(data):
    """CRC-16/CCITT-FALSE (poly 0x1021, init 0xFFFF) — matches the firmware's proto_flush()."""
    c = 0xFFFF
    for b in data:
        c ^= b << 8
        for _ in range(8):
            c = ((c << 1) ^ 0x1021) & 0xFFFF if (c & 0x8000) else (c << 1) & 0xFFFF
    return c

class _SerialSock:
    """Adapter so a pyserial Serial looks like a socket to Mon (sendall/recv/settimeout/close).
    recv raises socket.timeout on a read-timeout (matching socket semantics the drain/cmd loops expect)
    instead of returning b"" (serial's default). Used for direct /dev/ttyACM* access — no socat bridge.
    Requires pyserial (pip install pyserial)."""
    first_at = None                           # host time the last recv's FIRST byte arrived (the wire log's stamp)
    _t = time                                 # the clock (a selftest swaps in a fake one)

    def __init__(self, port, baud=115200):
        import serial as _serial
        self.ser = _serial.Serial(port, baud, timeout=0.4)
    def sendall(self, b): self.ser.write(b)
    def recv(self, n):
        # pyserial's read(n) returns at n bytes or at its WHOLE timeout, so a reply shorter than n came back 0.4 s after
        # the read began, and the wire log stamped it there: a lab port's first reply logged a median 0.402 s after its
        # command (a Pi radio's, through ssh: 0.009 s), which read as a 0.39 s clock skew between two radios that agreed
        # to 8 ms (#201). So the first byte is read alone (it returns when it arrives, and its time is kept for the log),
        # then the rest is collected up to the SAME deadline: what the caller gets, and when, is unchanged.
        T = self._t
        to = self.ser.timeout
        end = None if to is None else T.monotonic() + to
        r = self.ser.read(1)
        if not r: raise socket.timeout()      # mimic socket timeout so drain/cmd loops catch it
        self.first_at = T.time()
        r = bytes(r)
        while len(r) < n:
            k = self.ser.in_waiting
            if k:
                r += bytes(self.ser.read(min(k, n - len(r))))
            elif end is None or T.monotonic() < end:
                T.sleep(0.002)
            else:
                break
        return r
    def settimeout(self, t): self.ser.timeout = t
    def close(self):
        try: self.ser.close()
        except Exception: pass

def ssh_argv(host, connect_timeout=15):
    """The ONE ssh invocation for a remote radio: batch (never prompts), keep-alive so a dead link
    is noticed in ~15 s, and a shared ControlMaster so the harness's many short Mon() opens reuse one
    TCP/auth session instead of paying a full handshake each (benchlib's presence probe uses it too)."""
    import os
    return ["ssh", "-T", "-o", "BatchMode=yes", "-o", "ConnectTimeout=%d" % connect_timeout,
            "-o", "ServerAliveInterval=5", "-o", "ServerAliveCountMax=3",
            "-o", "ControlMaster=auto", "-o", "ControlPath=" + os.path.expanduser("~/.ssh/cm-mon-%r@%h:%p"),
            "-o", "ControlPersist=10m", host]


class _SshSock:
    """A radio on ANOTHER HOST — the same socket face as _SerialSock, over SSH.

    Endpoint `ssh:<user@host>:<device>` (e.g. ssh:user@radio-host.example:/dev/serial/by-id/...).
    Runs `mon_client.py --bridge <device>` on the remote host — a byte pump between its stdin/stdout
    and the serial port — so EVERY Mon behaviour (ping/pong sync, prompt detection, the partial
    flag) is this one implementation, not a remote copy (P1). Key + host options come from the
    environment benchlib sets (MON_SSH_KEY); a dead link reads as a closed socket (recv -> b""), which
    every Mon loop already treats as "no answer", never as a reply."""
    def __init__(self, spec):
        import subprocess
        host, dev = spec.split(":", 1)
        argv = ssh_argv(host) + ["python3", "-u", "mon_client.py", "--bridge", dev]
        self.p = subprocess.Popen(argv, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, bufsize=0)
        self.timeout = 0.4
        self.eof = False
    def sendall(self, b):
        try:
            self.p.stdin.write(b); self.p.stdin.flush()
        except (BrokenPipeError, OSError, ValueError):
            self.eof = True
    def recv(self, n):
        import os, select
        if self.eof:
            return b""
        r, _, _ = select.select([self.p.stdout], [], [], self.timeout)
        if not r:
            raise socket.timeout()
        d = os.read(self.p.stdout.fileno(), n)
        if not d:
            self.eof = True
        return d
    def settimeout(self, t): self.timeout = t
    def error(self):
        """The remote side's stderr (why the link died), once it has exited; "" while alive."""
        if self.p.poll() is None:
            return ""
        try: return self.p.stderr.read().decode("utf-8", "replace").strip()
        except Exception: return ""
    def __del__(self):
        # `Mon(port).cmd(...)` is used without close() all over the harness. For a serial port GC closes
        # the fd; here it must also end the bridge, or it keeps the remote port EXCLUSIVELY and the next
        # Mon's bridge is refused as busy.
        self.close()
    def close(self):
        if self.p.poll() is not None:
            return
        for f in (self.p.stdin,):
            try: f.close()            # EOF on the bridge's stdin -> it closes the port and exits
            except Exception: pass
        try: self.p.wait(timeout=5)
        except Exception:
            try: self.p.kill(); self.p.wait(timeout=3)
            except Exception: pass


def bridge(dev):
    """Remote half of the ssh: endpoint: pump bytes stdin -> serial and serial -> stdout until
    stdin closes. Opens the port EXCLUSIVELY so a second bridge (or a stray tool) cannot interleave
    with it — exclusivity is what benchctl's one lock assumes."""
    import os, select, serial as _serial
    ser = _serial.Serial(dev, 115200, timeout=0, exclusive=True)
    fi, fo, fs = sys.stdin.fileno(), sys.stdout.fileno(), ser.fileno()
    try:
        while True:
            r, _, _ = select.select([fi, fs], [], [])
            if fs in r:
                d = ser.read(4096)
                if d:
                    os.write(fo, d)
            if fi in r:
                d = os.read(fi, 4096)
                if not d:
                    return 0
                # ⚠ RE-PACE. The radio's CDC RX ring is 512 B, and a local writer (dfu_send) paces 256 B
                # chunks 12 ms apart to stay under it. The network coalesces those chunks, so a whole 2 KB
                # page can arrive here in one read; written at USB speed it overruns the ring and the stage
                # fails its CRC. Commands are far below 256 B and pass straight through.
                for o in range(0, len(d), 256):
                    if o:
                        time.sleep(0.012)
                    ser.write(d[o:o + 256])
    finally:
        ser.close()

class _WireLog:
    """THE RAW CONSOLE BYTES, BOTH DIRECTIONS, TIMESTAMPED — wraps any Mon socket.

    Replies have been dropped, truncated and mis-attributed (a stale `slot gate` line answering `id`;
    a `dmr2 rx` whose output never appeared while the reader collected 47 s of background events), and
    every reading of those runs was an inference from PARSED text. The parser cannot say whether the
    command bytes left the host, whether the radio echoed them, or what arrived when. This can.
    Enabled by MON_WIRELOG=<dir> (benchctl sets it to the run dir, so every run carries its own wire):
    appends `<UTC hh:mm:ss.mmm> <conn#> <endpoint> > or < <repr(bytes)>` to <dir>/wire.log. A chunk over
    512 B (a dfu page) is logged as its length + head, so an image transfer cannot bloat the run dir.
    A `<` line from a local port is stamped when its FIRST byte arrived (_SerialSock.first_at), not when the read returned
    (up to its 0.4 s timeout later, #201), so lines of two connections can sit out of time order by up to that much: sort
    by the stamp, never by the line order, when comparing radios."""
    _n = [0]

    def __init__(self, inner, endpoint, d):
        import os
        self.inner, self.ep = inner, endpoint
        _WireLog._n[0] += 1
        self.cid = "%d.%d" % (os.getpid(), _WireLog._n[0])
        self.path = os.path.join(d, "wire.log")
        self._eofs, self._eof_t = 0, ""     # a run of empty reads not yet written (see recv)
        self._w(".", b"OPEN")

    @staticmethod
    def _now():
        import datetime
        return datetime.datetime.utcnow().strftime("%H:%M:%S.%f")[:-3]

    def _eof_flush(self):
        """close a run of empty reads with ONE line saying how many more there were and until when."""
        if self._eofs > 1:
            self._line(self._eof_t, "<", "<EOF> x%d more (last %s)" % (self._eofs - 1, self._eof_t))
        self._eofs = 0

    @staticmethod
    def _at(t):
        import datetime
        return datetime.datetime.fromtimestamp(t, datetime.timezone.utc).strftime("%H:%M:%S.%f")[:-3]

    def _w(self, way, b, at=None):
        self._eof_flush()
        body = repr(bytes(b)) if len(b) <= 512 else "%d B %r..." % (len(b), bytes(b[:48]))
        self._line(self._now() if at is None else self._at(at), way, body)

    def _line(self, t, way, body):
        import os
        try:
            fd = os.open(self.path, os.O_WRONLY | os.O_APPEND | os.O_CREAT, 0o644)
            try: os.write(fd, ("%s %s %s %s %s\n" % (t, self.cid, self.ep, way, body)).encode())
            finally: os.close(fd)
        except OSError:
            pass          # a log that cannot be written must never break the console

    def sendall(self, b):
        self._w(">", b)
        return self.inner.sendall(b)

    def recv(self, n):
        d = self.inner.recv(n)       # socket.timeout propagates unlogged: silence is not an event
        if d:
            self._w("<", d, getattr(self.inner, "first_at", None))   # stamped when it ARRIVED where the port knows (#201)
            return d
        # AN EMPTY READ IS LOGGED ONCE PER RUN. A remote (ssh) endpoint whose pipe has closed returns b''
        # at once, and the caller's poll spins on it: a DFU flash through a remote host wrote 7,662,874 `<EOF>` lines
        # (890 MB, 99.97 % of its wire.log; a local flash: 1.3 MB) in the reboot window. The first EOF of a
        # run is written with its time; the rest are counted and written as one line when anything else happens.
        self._eofs += 1
        self._eof_t = self._now()
        if self._eofs == 1:
            self._line(self._eof_t, "<", repr(b"<EOF>"))
        return d

    def settimeout(self, t): return self.inner.settimeout(t)

    def close(self):
        self._w(".", b"CLOSE")
        return self.inner.close()

    def __getattr__(self, a):        # p (ssh), ser (serial) etc. stay reachable
        return getattr(self.inner, a)


# Event-trace lines emitted by `evt on` — out-of-band relative to any command reply.
_TRACE_LINE = re.compile(rb"#T [0-9a-fA-F]{8} [0-9a-fA-F]{4} [0-9a-fA-F]{4}\r?\n?")

# The monitor's prompt. ONE definition: cmd() ends a reply on it, and the selftest swaps it to prove the rule.
PROMPT = b"\r\n> "
# A REPLY THAT ANNOUNCES ITS OWN SILENCE. `dmr2 tx` opens with "... hold=<N>s" and then prints nothing
# until the over has ended: the TX relay loop does radio work only (R-U3), so it prints no progress '.' every second.
# A caller's short idle_gap (3 s in ~15 recipes) would fire mid-over without this: qualify read the banner, decided the
# reply was over, and lost relayed= (INVALID x3 on a healthy build).
# The prompt still ends every read; this only stops the idle FALLBACK firing inside a silence the radio announced.
# A LISTEN ANNOUNCES ITS LENGTH THE SAME WAY: `dmr2 rx dN` opens with "... listen=<N>s" and prints a '.' a second, but
# nothing while its own radio keys a background job's airing (a pairing REPLY carrying the ML-KEM ciphertext is ~13 s,
# #129). pairota's joiner read an 8 s idle_gap: it ended 27 s into a 195 s listen, every run read the joiner's job counters
# as "?" while it still listened, and the bench logged a USB re-send against a radio that was only busy (2026-12-05).
HOLD_ANNOUNCE = re.compile(rb"\b(?:hold|listen)=(\d+)s\r?\n")
HOLD_SPAN = 32               # bytes of the previous read searched again for an announce that straddles two reads
HOLD_MARGIN_S = 5.0          # the over's own tail after the hold: un-key, terminator wait, leave, re-arm (~0.5 s measured)
# EVERY COMMAND WAITS FOR THE RADIO'S BUS AFTER ITS ECHO. The REPL echoes the line, then dispatch() takes g_bus for the
# whole command (rtos.inc.c, the console thread), and t_service holds g_bus up to a second per pass through a call, 4 s
# with a carrier (tones.inc.c, tone_poll). So a command sent while its radio is in a call says nothing for up to ~4 s
# after its echo — and the idle fallback took that silence for the end of the reply. MEASURED (#153, wire.logs
# 2026-12-01..07): 12 of 3,279 `cfg show` replies ended at the echo, all on lab-attached radios, several with the RX
# service's "[audio-gate OPENED ...]" line after the echo (a call in progress); one of them scored a join that had
# worked as "the master's key did not read". So the fallback never fires before BUS_WAIT_S after the send (4 s + a margin; benchctl's own `cfg show` reads
# already waited 5). The prompt still ends every read at once; idle_gap=0 still means no fallback at all.
BUS_WAIT_S = 5.0
BUS_TEST_S = 1.0             # --selftest runs the bus-wait cases at this scale; their silences are FIXED fractions of it, so
                             # the injected fault (BUS_WAIT_S = 0) shortens the floor and NOT the silences it must survive
# THE CONSOLE LINE: main.c repl reads at most 95 characters (char line[96]). A longer line used to be
# RUN CUT (`chan set ... burst=1` lost its last key and said OK); the firmware refuses it whole now, and Mon refuses to send
# one at all (so a radio on an older build is never handed one). check_recipe_commands holds the same number, read from main.c.
LINE_MAX = 95

def reply_text(raw, command):
    """The TEXT a caller of Mon.cmd gets from the raw bytes of one command's reply — the ONE implementation (
    the recipe host tests feed their fake radios through it, so a parser is tested against what Mon really returns).
    Everything before our echo is dropped (not this command's output); every line is STRIPPED (leading and
    trailing blanks, a leading prompt); the echo, bare prompts and pongs are dropped.
    ⚠ LEADING WHITESPACE IS GONE: a parser of a column-aligned print must not anchor on it — `chan list`'s rows
    (" *13  DMR ENC ..." on the wire) arrive as "*13  DMR ENC ..."."""
    i = raw.find(command.encode()[:LINE_MAX] + b"\r\n")
    if i >= 0:
        raw = raw[i:]
    lines = []
    for ln in raw.decode("latin1").splitlines():
        t = ln.strip().lstrip("> ").strip()
        if t and t != command and t != ">" and "pong" not in t:
            lines.append(t)
    return "\n".join(lines)


class Mon:
    def __init__(self, endpoint, connect_timeout=6.0):
        if endpoint.startswith("/dev/"):
            self.s = _SerialSock(endpoint)        # direct serial (pyserial) — no socat bridge
        elif endpoint.startswith("ssh:"):
            self.s = _SshSock(endpoint[4:])       # a radio on another host (benchlib REMOTE)
        else:
            spec = endpoint[4:] if endpoint.startswith("tcp:") else endpoint
            host, port = spec.rsplit(":", 1)
            self.s = socket.create_connection((host, int(port)), timeout=connect_timeout)
            self.s.settimeout(0.4)
        import os as _os
        if _os.environ.get("MON_WIRELOG"):
            self.s = _WireLog(self.s, endpoint, _os.environ["MON_WIRELOG"])     # the raw wire
        # ── THE PROMPT IS A SYNC PROOF; DO NOT RE-ESTABLISH IT 47 TIMES A CALL ──────────────
        # cmd() completes by seeing the monitor's "> " prompt, which means the firmware finished the
        # command and is idle awaiting input — exactly the state sync() exists to establish. Yet every
        # cmd() called sync() first: two drain-until-quiet cycles plus a ping/pong, a FIXED ~2.2 s.
        # MEASURED (setcmd self-profile): 47 commands/call at ~2.23 s each = ~105 s of the
        # 142 s spent in setcmd, on a call that takes 326 s end to end. That is the bulk of the
        # "40 minutes for a simple test" the operator complained about, and none of it is radio work.
        # So: after a command that ENDED AT THE PROMPT, the next one skips the resync. Any other
        # ending (idle-gap fallback, read_secs ceiling, exception, garble) clears the flag and the
        # full sync runs again. Exclusivity is benchctl's job, so nothing else can desync the port
        # behind our back.
        self._at_prompt = False
        self.sync_count = 0        # how many full ping/pong resyncs this connection paid for
        self.cmd_count = 0

    def _drain(self, max_secs=0.8, quiet=0.12):
        """Drain pending bytes until the socket is QUIET (no data for `quiet` seconds), bounded by
        max_secs. Draining-until-quiet clears backlogs (stale ping/pong/prompts) reliably — a fixed
        tiny window left a backlog that desynced sync(); a truly unbounded loop hung on a streaming
        monitor. This does both: fast when idle, thorough when there's a backlog."""
        out = bytearray()
        end = time.time() + max_secs
        last = time.time()
        while time.time() < end:
            try:
                c = self.s.recv(4096)
            except (socket.timeout, BlockingIOError):
                if time.time() - last >= quiet:
                    break
                continue
            except Exception:
                break
            if c:
                out += c
                last = time.time()
            else:
                break
        return bytes(out)

    def sync(self, tries=10):
        """Flush + ping/pong until synchronised. Returns True if 'pong' seen."""
        self.sync_count += 1
        for _try_i in range(tries):
            self.s.sendall(b"\n")        # terminate any partial line (SINGLE \n: the monitor breaks on
                                         # \r OR \n, so \r\n would make a phantom empty line -> 2nd prompt
                                         # -> desync. One \n = one line = one prompt.)
            time.sleep(0.12)
            self._drain()                # clear pending output (bounded, drain-until-quiet)
            self.s.sendall(b"ping\n")
            # PATIENT, NOT SLOW. A FLAT 1.0 s per try would be the most expensive constant in the harness: a radio
            # whose foreground is holding the bus cannot answer inside 1 s (measured 3.8 s holds on a HEALTHY radio),
            # so a slow-but-alive console is INDISTINGUISHABLE from a dead one to status, preflight, dfu_send and
            # every recipe. It once declared two working radios dead; `benchctl run rescue`, which simply asks
            # without the gate and waits, got both to answer immediately.
            # A HEALTHY radio pongs in milliseconds, so growing the window costs it NOTHING: try 1
            # still returns as fast as it ever did. Only a struggling console pays, and for it the
            # extra seconds are the difference between a diagnosis and a false brick.
            end = time.time() + min(1.0 + 1.5 * _try_i, 6.0)
            buf = bytearray()
            while time.time() < end:
                try:
                    c = self.s.recv(4096)
                except socket.timeout:
                    continue
                except Exception:
                    return False
                if c:
                    buf += c
                    if b"pong" in buf:
                        time.sleep(0.1)
                        self._drain()    # consume trailing prompt
                        return True
        return False

    def cmd(self, command, read_secs=8.0, require_sync=True, idle_gap=1.5, _honour_hold=True):
        """Sync (ping/pong), send command, read until the monitor's '> ' PROMPT returns. Waiting for the
        prompt (not a short idle-gap) is robust to the mid-output PAUSES the firmware takes for blocking
        work (SCT drains, bit-bang buses, bridge latency) — those pauses used to trip a 0.3s idle-gap and
        return a PARTIAL reply, so the tail bled into the next command (the 'random garble'). read_secs =
        hard ceiling; idle_gap is now only a long fallback for commands that never return to the prompt
        (e.g. `hop auto`, armed react loops), and it never fires before BUS_WAIT_S after the send: the command may
        still be waiting for the radio's bus (idle_gap=0: no fallback)."""
        if len(command.encode()) > LINE_MAX:   # never hand the console a line it would cut (or refuse): split it
            return "!! COMMAND TOO LONG (%d > %d chars): NOT sent — split it" % (len(command.encode()), LINE_MAX)
        if require_sync and not self._at_prompt and not self.sync():
            return "!! SYNC FAILED (no pong) — bridge down or monitor hung"
        self._at_prompt = False        # pessimistic: only a prompt-terminated read may set it back
        self.cmd_count += 1
        self.s.sendall(command.encode() + b"\n")   # single \n (see sync)
        # A REPLY STARTS AT ITS OWN ECHO AND ENDS AT THE NEXT PROMPT. The REPL echoes every
        # command it reads; the RX service prints event lines whenever it likes. Measured (wire.log): a stale
        # "slot gate ..." line + prompt was taken as `id`'s whole reply, and a reply followed by "[call ended]"
        # read as partial. So: a prompt ends the read only once our echo has been seen, and everything BEFORE the
        # echo is somebody else's output — dropped, never attributed. (The firmware re-asserts "> " after
        # background output at an idle prompt, so the prompt is reliably last when the radio goes quiet.)
        echo = command.encode()[:LINE_MAX] + b"\r\n"
        def _done(b):
            i = b.find(echo)
            return i >= 0 and b.endswith(PROMPT) and len(b) > i + len(echo)
        # THE PROMPT STARTS A LINE. This was b.endswith(b"> "), and `sct send` prints
        # "sct send TYPE=0x23 [32 ]-> " and flushes BEFORE it waits on the SCT — so a read that paused there
        # (an SSH chunk, a USB packet) ended on "-> " and returned with no reply. benchlib.sct_version read
        # that as "SCT SILENT", the preflight bank-cycled a healthy SCT, and the re-init left the radio with no
        # bank loaded: an overnight soak lost 75 of 100 conversations to it (the reply was 62 ms from arriving). The
        # firmware's prompt is always "\r\n> ".
        buf = bytearray(); end = time.time() + read_secs; last = time.time()
        bus_until = last + BUS_WAIT_S   # before this the command may still be waiting for the radio's bus (BUS_WAIT_S)
        quiet_floor = 0.0            # the silence this reply announced (HOLD_ANNOUNCE), after its own echo
        while time.time() < end:
            try:
                c = self.s.recv(4096)
            except socket.timeout:
                if _done(buf):
                    self._at_prompt = True      # the monitor is idle at the prompt: next cmd may skip sync
                    break                       # PROMPT reached -> command complete (primary signal)
                if buf and idle_gap and (time.time() - last) >= max(idle_gap, quiet_floor) and time.time() >= bus_until:
                    break                       # fallback: long silence, no prompt (non-returning cmd)
                continue
            except Exception:
                break
            if not c:
                break
            buf += c
            # ⚠ THE EVENT TRACE STREAMS `#T ...` LINES OUT OF BAND on this same console. They are real
            # bytes on the wire but they are NOT part of THIS command's reply, and letting them reset
            # the idle timer means the timer can never expire — so every command runs to its full
            # read_secs ceiling instead of finishing at the first silence.
            # MEASURED: with the trace armed a call took ~11 min against ~5 min with it off,
            # which stretched the interval between the settle key and the measured key and degraded the
            # call (SHORT / partial vs 3/3 healthy). The trace appeared to CAUSE VOID; it was actually
            # starving the harness's own timing. The lines stay in `buf` — recipes parse them — they
            # simply no longer count as activity for the idle heuristic.
            if _TRACE_LINE.sub(b"", c).strip():
                last = time.time()
            if _honour_hold and not quiet_floor:
                i = buf.find(echo)
                mh = HOLD_ANNOUNCE.search(buf, max(i + len(echo), len(buf) - len(c) - HOLD_SPAN)) if i >= 0 else None
                if mh:
                    quiet_floor = int(mh.group(1)) + HOLD_MARGIN_S
            if _done(buf):
                # ⚠ THIS is the check that actually fires — it sees the prompt the moment its bytes
                # land, without waiting for a recv timeout. The copy in the `except socket.timeout`
                # branch below is the slow path and almost never runs. Set the flag in BOTH or the
                # sync fast path never engages: the first version of it only marked the timeout
                # branch, and mon_timing showed at_prompt=False and syncs=8/8 on 8 commands while
                # the bench profile came back byte-identical to baseline (142.5 s both).
                self._at_prompt = True
                break                           # PROMPT reached -> done (fast, pause-proof)
        self.last_prompt = _done(buf)            # did THIS reply (after its echo) end at the prompt? False = a PARTIAL
                                                 # read (idle fallback / read_secs): judge nothing on it
        self.last_raw = bytes(buf)     # the exact bytes of this reply — a caller that doubts
                                       # the parsed text can show what actually arrived (benchctl knob_check)
        return reply_text(bytes(buf), command)

    def abort(self, n=6, gap=0.35):
        """Break the monitor out of a long-running loop: BARE abort bytes, NO newline.

        Inside a console command, io_abort_requested() consumes ONE byte per call and returns true only
        for ESC/q/Q/^C/^D. Outside one (an over keyed from the prompt: the button, `ptt sim`, an echo
        answer) it reads nothing byte by byte: it ends the over only on a stop key found anywhere in the
        queue, taking that key and what was queued ahead of it, and leaves any other input for the prompt
        (#166). Two consequences that a plain `cmd("q")` gets wrong, both observed on the bench:
          - `cmd()` appends "\n". In a nested loop the 'q' aborts the INNER wait and the NEWLINE is
            then what the OUTER loop's abort check reads — it is not an abort char, so the outer loop
            keeps going. The newline actively defeats the abort.
          - Nested loops need one abort EACH. `dmr2 rx ... ptt` is an outer for(;;) around a listening
            chunk, so a single 'q' ends the chunk and the loop simply starts another.
        So: several bare ESCs, spaced, with no terminator. Safe to call when nothing is running —
        the REPL discards them.
        """
        for _ in range(n):
            try:
                self.s.sendall(b"\x1b")
            except Exception:
                return False
            time.sleep(gap)
        return True

    def fire(self, command):
        """Sync + send, do NOT wait — for long-running commands (e.g. the 90s pump) driven by ear."""
        if len(command.encode()) > LINE_MAX:   # as cmd(): a line the console would cut is never sent
            return False
        ok = self.sync()
        self.s.sendall(command.encode() + b"\n")   # single \n (see sync)
        return ok

    def close(self):
        try: self.s.close()
        except Exception: pass

    def cmd_retry(self, command, expect=None, tries=6, read_secs=8.0):
        """Send `command` on this persistent socket; retry on garble/sync-fail. If `expect` (substring),
        retry until the response contains it. Returns the last response. This is the reliable per-command
        primitive for bench scripts — use it on a SINGLE persistent Mon connection, not per-command
        reconnects (those race the socat bridge and garble ~50% of longer commands)."""
        last = ""
        for t in range(tries):
            last = self.cmd(command, read_secs)
            clean = bool(last) and "SYNC FAILED" not in last and "? unknown" not in last
            if expect is None:
                if clean:
                    return last
            elif expect in last:
                return last
            time.sleep(0.4)
        return last

    # ---- FRAMED machine mode (firmware `proto on`): the serial-review reliability path -----------------
    # Replies are STX(0x02)|STATUS(1)|LEN16LE|PAYLOAD|CRC16LE|ETX(0x03) — length-delimited + CRC'd, so there
    # is no "> " prompt to alias, no echo to strip, binary-safe, and truncation is detectable. This replaces
    # the four divergent timeout/prompt heuristics with one deterministic reader.
    def _read_frame(self, read_secs=8.0):
        """Read ONE framed reply. Skips any pre-STX bytes (command echo / stale prompt). Returns
        (status:int, payload:bytes). Raises TimeoutError if no complete, CRC-valid frame arrives in time."""
        end = time.time() + read_secs
        buf = bytearray()
        def pump():
            try: return self.s.recv(4096) or b""
            except (socket.timeout, BlockingIOError): return b""
            except Exception: return b""
        while time.time() < end:
            i = buf.find(b"\x02")                       # sync to STX (drop echo/junk before it)
            if i < 0:
                buf.clear(); buf += pump(); continue
            if i > 0:
                del buf[:i]
            while len(buf) < 4 and time.time() < end:   # STX + STATUS + LEN16
                buf += pump()
            if len(buf) < 4:
                break
            ln = buf[2] | (buf[3] << 8)
            need = 4 + ln + 3                           # + CRC16 + ETX
            while len(buf) < need and time.time() < end:
                buf += pump()
            if len(buf) < need:
                break
            status, payload = buf[1], bytes(buf[4:4+ln])
            crc_rx = buf[4+ln] | (buf[4+ln+1] << 8)
            if buf[4+ln+2] == 0x03 and crc_rx == _crc16(bytes(buf[1:4]) + payload):
                return status, payload                  # valid frame
            del buf[:1]                                  # bad frame: drop this STX, resync
        raise TimeoutError(f"mon_client: no complete frame within {read_secs:.1f}s")

    def proto_on(self, read_secs=6.0):
        """Enter framed mode. Firmware echoes 'proto on' (text) then emits the confirmation as the FIRST
        frame (_read_frame skips the echo). Use cmd_framed() afterwards. Returns the confirmation text."""
        self.sync()
        self.s.sendall(b"proto on\n")
        _st, pl = self._read_frame(read_secs)
        return pl.decode("latin1", "replace")

    def proto_off(self):
        """Leave framed mode. The 'proto off' reply comes back as TEXT (the new mode). Returns it."""
        self.s.sendall(b"proto off\n")
        time.sleep(0.1)
        return self._drain(max_secs=0.6).decode("latin1", "replace")

    def cmd_framed(self, command, read_secs=8.0):
        """Send one command in framed mode; return the payload as text. Binary-safe, CRC-verified, no
        prompt-scanning. Appends a marker if the firmware flagged truncation (reply exceeded PROTO_BUF)."""
        self.s.sendall(command.encode() + b"\n")
        st, pl = self._read_frame(read_secs)
        s = pl.decode("latin1", "replace")
        if st & 1:
            s += "\n[!! reply TRUNCATED at firmware PROTO_BUF — split the command]"
        return s

def run_script(endpoint, lines):
    """Run a command script over ONE persistent Mon connection (the STANDARD bench method).
    Format: '#'-lines = section headers (printed); blank lines skipped; `command >> expect` retries
    until the response contains `expect`; `command >> expect >> secs` sets read_secs; a bare command
    retries until clean. Returns None; prints each command + its response."""
    m = Mon(endpoint)
    try:
        for raw in lines:
            ln = raw.rstrip("\n")
            if not ln.strip():
                continue
            if ln.lstrip().startswith("#"):
                print(ln)
                continue
            parts = [p.strip() for p in ln.split(">>")]
            cmd = parts[0]
            expect = parts[1] if len(parts) > 1 and parts[1] else None
            secs  = float(parts[2]) if len(parts) > 2 and parts[2] else 8.0
            print(f"$ {cmd}")
            print(m.cmd_retry(cmd, expect=expect, read_secs=secs))
    finally:
        m.close()

def _selftest(old_framing=False, honour_hold=True):
    """The reply FRAMING, replayed from bytes captured on the wire (run wire.logs). Each case is a fake socket that
    hands Mon the radio's exact chunks. old_framing=True re-runs them under the older rule (any trailing prompt ends a
    reply; nothing before the echo is dropped) and MUST fail — that is
    the proof this test can see the fault (R-C3). Returns the number of failures."""
    class _Fake:
        def __init__(self, chunks): self.q = list(chunks)
        def sendall(self, b): pass
        def recv(self, n):
            if self.q:
                c = self.q.pop(0)
                if c is None: raise socket.timeout()
                if isinstance(c, float): time.sleep(c); raise socket.timeout()   # a timed silence on the wire
                return c
            raise socket.timeout()
        def settimeout(self, t): pass
        def close(self): pass
    def run(chunks, cmd="id", read_secs=1.5, idle_gap=0.6):
        m = Mon.__new__(Mon)
        m.s = _Fake(chunks); m._at_prompt = True; m.sync_count = 0; m.cmd_count = 0
        if old_framing:                      # the older reader, kept here only as the fault to inject
            m.s.sendall(b""); buf = bytearray()
            for c in chunks:
                if not isinstance(c, bytes): continue
                buf += c
                if buf.endswith(b"> "): break
            return ("\n".join(l.strip() for l in buf.decode("latin1").splitlines() if l.strip() and l.strip() != cmd),
                    buf.endswith(b"> "))
        r = m.cmd(cmd, read_secs=read_secs, idle_gap=idle_gap, _honour_hold=honour_hold)
        return r, m.last_prompt
    fails = 0
    def ck(cond, what):
        nonlocal fails
        print("  %s  %s" % ("ok  " if cond else "FAIL", what)); fails += 0 if cond else 1
    # 1) a pairota run: a stale background line + prompt arrived BEFORE id's echo
    r, p = run([b"  slot gate: 24 RF_TIMING edges gated\r\n> ", b"id\r\nbuild 8b6744fa (x)\r\nname R-1A2B\r\n> "])
    ck(p and "build 8b6744fa" in r and "slot gate" not in r, "a stale line+prompt before the echo is NOT id's reply")
    # 2) a ctlqual run: reply with a background line inside it, then "[call ended]" after its prompt
    r, p = run([b"id\r\n  [call-active: awaiting SLOT_FOUND]\r\nbuild 9cf02b1a (x)\r\n> ",
                b"  [call ended: PM=82 re-hunt  rx-delivered=0]\r\n", b"> "])
    ck(p and "build 9cf02b1a" in r, "background output after the prompt + the re-asserted prompt = a WHOLE reply")
    # 3) a flash run: the command was eaten — background lines and a prompt, but NO echo
    r, p = run([b"  [call ended: PM=82 re-hunt  rx-delivered=0]\r\n", b"  slot gate: 25 RF_TIMING edges gated\r\n> "])
    ck(not p, "no echo = the command never reached the REPL: PARTIAL, never a reply")
    # 4) a rearmrx run — the read paused right after "-> " (the firmware waits on the SCT
    #    there), and the trailing "> " of "->" was taken for the prompt: a healthy SCT reported SILENT.
    r, p = run([b"sct send 0x23 0x32\r\nsct send TYPE=0x23 [32 ]-> ", None,
                b"  reply: [type0x23: 32 0a 56 32 2e 30 31 2e 30 37 42 41]\r\n> "], cmd="sct send 0x23 0x32")
    ck(p and "32 0a 56 32 2e 30 31" in r, "\"-> \" mid-line is NOT the prompt: the version reply is read whole")
    # 5) the TEXT contract: lines are stripped, so `chan list`'s leading " *" / "  " columns are gone
    r, p = run([b"chan list\r\n  0   VHF 145.500  145.500  DMR  pwr=1\r\n *13  DMR ENC      440.000  DMR  pwr=1\r\n> "],
               cmd="chan list")
    ck(p and r == "0   VHF 145.500  145.500  DMR  pwr=1\n*13  DMR ENC      440.000  DMR  pwr=1",
       "reply lines are STRIPPED (a column parser must not anchor on leading blanks): %r" % r)
    # 6) a command longer than the console line is refused BEFORE it is sent (the radio would cut or refuse it)
    if not old_framing:
        m6 = Mon.__new__(Mon); sent6 = []
        m6.s = _Fake([b"x\r\n> "]); m6.s.sendall = sent6.append; m6._at_prompt = True; m6.sync_count = 0; m6.cmd_count = 0
        r6 = m6.cmd("chan set " + "x" * (LINE_MAX - 8), read_secs=0.5)
        ck(r6.startswith("!! COMMAND TOO LONG") and not sent6, "a %d-char command is NOT sent (%r)" % (LINE_MAX + 1, r6[:40]))
    # 7) a qualify run: `dmr2 tx` announces hold=<N>s, then the relay loop is SILENT for the over (R-U3).
    #   An idle gap shorter than the hold returned the banner alone: relayed= lost.
    if not old_framing:
        r, p = run([b"dmr2 tx d1\r\ndmr2 tx: clean DMR driver (commit-on-delivery). mode=ENCRYPTED hold=1s\r\n", 1.2,
                    b"  tx-relay (last over): deliveries=69 gaps>90ms=0\r\nlast TX: seq=6 slots=68 relayed=69 END=0\r\n> "],
                   cmd="dmr2 tx d1", read_secs=4.0, idle_gap=0.6)
        ck(p and "relayed=69" in r, "an over's announced hold= silence does NOT end the read: relayed= arrives")
        # the announce split across two reads ("... hold=" | "1s"): found, though each read searches only its own bytes
        # plus HOLD_SPAN of the one before (a whole-buffer search per read was O(n^2): an 11 MB `flash backup` reply cost
        # 157 s of host CPU in this loop, 0.16 s with the tail search)
        r, p = run([b"dmr2 tx d1\r\ndmr2 tx: clean DMR driver (commit-on-delivery). mode=ENCRYPTED hold=", b"1s\r\n", 1.2,
                    b"  tx-relay (last over): deliveries=69 gaps>90ms=0\r\nlast TX: seq=6 slots=68 relayed=69 END=0\r\n> "],
                   cmd="dmr2 tx d1", read_secs=4.0, idle_gap=0.6)
        ck(p and "relayed=69" in r, "an announce split across two reads is still honoured")
        # a pairota run (2026-12-05): the joiner's listen announces listen=<N>s, prints '.' a second, then goes silent
        # while its own radio airs the ~13 s pairing REPLY; the 8 s idle fallback cut the read there and the summary
        # (listened=) never reached the recipe
        r, p = run([b"dmr2 rx d1 data\r\ndmr2 rx: clean DMR driver (armed HUNT). mode=ENCRYPTED (symmetric decrypt) "
                    b"listen=1s\r\n", b".", 1.2, b"\r\n  rx-delivered=0 rx-decoded=0 listened=1001ms\r\n> "],
                   cmd="dmr2 rx d1 data", read_secs=4.0, idle_gap=0.6)
        ck(p and "listened=1001ms" in r, "a listen's announced listen= silence does NOT end the read: listened= arrives")
        # ...and the idle fallback still ends a reply that announced nothing (a non-returning command must not hang)
        r, p = run([b"hop auto\r\nhop auto: running\r\n", 1.2, b"late\r\n> "], cmd="hop auto", read_secs=4.0, idle_gap=0.6)
        ck(not p and "late" not in r, "no announcement: the idle fallback still ends the read (PARTIAL, as before)")
        # #153 (s_n136a join 2, 2026-12-07 23:49:37Z): the master echoed `cfg show`, then said nothing while dispatch
        # waited for g_bus behind its own call; the fallback cut the read at the echo and the join scored "key did not
        # read". The silences are fractions of BUS_TEST_S, the floor main sets for the selftest: each is twice idle_gap (so
        # the fallback WOULD fire) and 0.6 s short of the floor (a late sleep cannot reach it: the fake sleeps in one go).
        body = b"cfg: stored=VALID  loaded-at-boot=yes  store=nand sealed\r\n  LIVE: freq=440000kHz seedkcv=kcv:0123abcd\r\n> "
        r, p = run([b"cfg show\r\n", 0.4 * BUS_TEST_S, body], cmd="cfg show", read_secs=4.0, idle_gap=0.2)
        ck(p and "seedkcv=kcv:0123abcd" in r, "the echo, then a bus wait longer than idle_gap: the reply is read WHOLE")
        # a vbert run (2026-12-03 18:40:25Z): the RX service's own line landed between the echo and the wait
        r, p = run([b"cfg show\r\n  [audio-gate OPENED: PA7=1 (audio ENABLED) PE3=0 PE4=0 HPL=unmuted]\r\n",
                    0.4 * BUS_TEST_S, body], cmd="cfg show", read_secs=4.0, idle_gap=0.2)
        ck(p and "seedkcv=kcv:0123abcd" in r, "an event line after the echo, then the bus wait: still read WHOLE")
        # ...and a command that never returns is still ended by the fallback, once the bus wait is over
        r, p = run([b"hop auto\r\nhop auto: running\r\n", 0.4 * BUS_TEST_S, b"tick\r\n", 0.8 * BUS_TEST_S, b"late\r\n> "],
                   cmd="hop auto", read_secs=4.0, idle_gap=0.2)
        ck(not p and "tick" in r and "late" not in r, "a non-returning command: not cut inside the bus wait, cut after it")
    return fails


def _selftest_wirelog(old=False):
    """a closed remote pipe returns b'' at once and the reader spins: the wire log must record the first EOF, then
    ONE summary line, however many follow. old=True puts the older recv back (one line per EOF) and MUST fail (R-C3)."""
    import tempfile, os
    class _Inner:
        def __init__(self): self.left = 100000
        def recv(self, n):
            if self.left: self.left -= 1; return b""
            return b"x"
        def sendall(self, b): pass
        def close(self): pass
    fails = 0
    def ck(cond, what):
        nonlocal fails
        print("  %s  %s" % ("ok  " if cond else "FAIL", what)); fails += 0 if cond else 1
    with tempfile.TemporaryDirectory() as d:
        w = _WireLog(_Inner(), "ssh:test:/dev/x", d)
        if old:                                 # the older recv, kept here only as the fault to inject
            def recv(n, _w=w):
                dd = _w.inner.recv(n); _w._w("<", dd if dd else b"<EOF>"); return dd
            w.recv = recv
        for _ in range(100000): w.recv(1)
        got = w.recv(1)
        w.close()
        lines = open(os.path.join(d, "wire.log")).read().splitlines()
    ck(got == b"x", "data after the EOF run still reads")
    ck(len(lines) == 5, "100,000 empty reads -> %d line(s) in wire.log (exactly OPEN, first EOF, summary, data, CLOSE)" % len(lines))
    ck(any("x99999 more" in l for l in lines), "the summary line counts the rest (x99999 more)")
    return fails


def _selftest_serialstamp(old=False):
    """#201: a local port's reply is stamped when its first byte ARRIVED, not when pyserial's read gave up waiting for
    more, and the caller still gets the same bytes at the same instant. The fake port models pyserial's read(n): it
    returns at n bytes or at its whole timeout. old=True puts the older recv back (one read(n)) and MUST fail (R-C3)."""
    import tempfile, os
    clk = {"t": 1000.0}

    class _T:
        @staticmethod
        def monotonic(): return clk["t"]
        @staticmethod
        def time(): return clk["t"]
        @staticmethod
        def sleep(s): clk["t"] += s

    class _Port:                                 # 10 bytes land 10 ms after the read starts; nothing more
        timeout = 0.4
        def __init__(self): self.at, self.buf, self.fed = None, b"", False
        def _feed(self):
            if not self.fed and clk["t"] >= self.at: self.buf, self.fed = b"0123456789", True
        @property
        def in_waiting(self): self._feed(); return len(self.buf)
        def read(self, n):
            end = clk["t"] + self.timeout
            if self.at is None: self.at = clk["t"] + 0.010
            while len(self.buf) < n and clk["t"] < end:
                clk["t"] = min(end, max(clk["t"] + 0.001, self.at if not self.fed else end)); self._feed()
            out, self.buf = self.buf[:n], self.buf[n:]
            return out

    fails = 0
    def ck(cond, what):
        nonlocal fails
        print("  %s  %s" % ("ok  " if cond else "FAIL", what)); fails += 0 if cond else 1
    s = _SerialSock.__new__(_SerialSock); s.ser = _Port(); s._t = _T
    if old:                                      # the older recv, kept here only as the fault to inject
        def recv(n, _s=s):
            r = _s.ser.read(n)
            if not r: raise socket.timeout()
            return bytes(r)
        s.recv = recv
    keep = _WireLog._now
    _WireLog._now = staticmethod(lambda: _WireLog._at(clk["t"]))      # the log's own clock = the fake one
    try:
        with tempfile.TemporaryDirectory() as d:
            w = _WireLog(s, "/dev/ttyTEST", d)
            got = w.recv(4096); t_ret = clk["t"]
            w.close()
            lines = [l for l in open(os.path.join(d, "wire.log")).read().splitlines() if " < b'0123456789'" in l]
    finally:
        _WireLog._now = keep
    ck(got == b"0123456789", "the caller gets the reply's bytes")
    ck(abs(t_ret - 1000.4) < 0.003, "the caller gets them when it did before (the read's 0.4 s deadline)")
    ck(len(lines) == 1 and lines[0].startswith(_WireLog._at(1000.010)),
       "wire.log stamps the reply at its arrival (+10 ms), not at the deadline: %s" % (lines[0][:12] if lines else "no line"))
    return fails


def main(argv):
    if len(argv) == 2 and argv[1] == "--selftest":
        print("mon_client --selftest — reply framing, from wire-captured bytes:")
        global BUS_WAIT_S
        BUS_WAIT_S, keep_bus = BUS_TEST_S, BUS_WAIT_S     # the bus-wait cases at the test scale (BUS_TEST_S)
        try:
            return _selftest_main()
        finally:
            BUS_WAIT_S = keep_bus
    return _main(argv)


def _selftest_main():
        global PROMPT, HOLD_SPAN, BUS_WAIT_S
        f = _selftest()
        print(" fault injection (the older framing must FAIL):")
        g = _selftest(old_framing=True)
        print(" fault injection (a bare '> ' taken for the prompt must FAIL):")
        PROMPT, keep = b"> ", PROMPT
        try:
            h = _selftest()
        finally:
            PROMPT = keep
        print(" fault injection (an over's announced hold= ignored must FAIL):")
        hh = _selftest(honour_hold=False)
        print(" fault injection (no overlap with the previous read: a split announce is missed, must FAIL):")
        HOLD_SPAN, keep_span = 0, HOLD_SPAN
        try:
            hs = _selftest()
        finally:
            HOLD_SPAN = keep_span
        print(" fault injection (no bus wait: the fallback fires inside a command's wait for g_bus, must FAIL):")
        BUS_WAIT_S, keep_bw = 0.0, BUS_WAIT_S
        try:
            bw = _selftest()
        finally:
            BUS_WAIT_S = keep_bw
        # THE CONTRACT this reader now leans on: `dmr2 tx` and `dmr2 rx` announce their silence in exactly this shape.
        # Checked against the firmware source when it is beside us (the build); the lab copy has no source and SAYS so.
        # (This looked for mode_dmr.inc.c beside this file, where it has not been since the release layout moved the
        # firmware to monitor/src/radio/: the check skipped without a word on every build — found 2026-12-05.)
        import os
        src = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "monitor", "src", "radio", "mode_dmr.inc.c")
        if os.path.exists(src):
            text = open(src).read()
            for word, cmd in (("hold", "dmr2 tx"), ("listen", "dmr2 rx")):
                banner = 'puts_(" %s="); putdec(secs); puts_("s\\n");' % word
                if banner not in text or not HOLD_ANNOUNCE.search(b" %s=8s\r\n" % word.encode()):
                    print("  FAIL  mode_dmr.inc.c's `%s` no longer announces ' %s=<N>s' as HOLD_ANNOUNCE expects — every "
                          "read of it with a short idle_gap is cut again" % (cmd, word)); f += 1
                else:
                    print("  ok    `%s` announces ' %s=<N>s' (mode_dmr.inc.c) in the shape HOLD_ANNOUNCE matches" % (cmd, word))
        else:
            print("  --    firmware source not beside this copy (the lab's): the announce contract is checked by the build")
        print(" wire log: a dead remote pipe's EOF storm is one line, not millions:")
        w = _selftest_wirelog()
        print(" fault injection (the older logger, one line per EOF, must FAIL):")
        wo = _selftest_wirelog(old=True)
        print(" wire log: a local port's reply stamped at its arrival, delivered at the same instant (#201):")
        ss = _selftest_serialstamp()
        print(" fault injection (the older recv, one read(n) stamped at its timeout, must FAIL):")
        so = _selftest_serialstamp(old=True)
        if f == 0 and g > 0 and h > 0 and hh > 0 and hs > 0 and bw > 0 and w == 0 and wo > 0 and ss == 0 and so > 0:
            print("mon_client selftest: PASS (%d + %d + %d + %d + %d + %d + %d injected failure(s) detected)"
                  % (g, h, hh, hs, bw, wo, so))
            return 0
        print("mon_client selftest: FAILED (real %d+%d+%d failures, injections %s/%s/%s/%s/%s/%s/%s)" % (f, w, ss,
              "caught" if g else "NOT caught",
              "caught" if h else "NOT caught", "caught" if hh else "NOT caught", "caught" if hs else "NOT caught",
              "caught" if bw else "NOT caught", "caught" if wo else "NOT caught", "caught" if so else "NOT caught")); return 1


def _main(argv):
    if len(argv) == 3 and argv[1] == "--bridge":
        return bridge(argv[2])                   # remote half of an ssh: endpoint
    if len(argv) < 3:
        print(__doc__); return 2
    endpoint = argv[1]
    rest = argv[2:]
    fire = "--fire" in rest
    use_file = "--file" in rest
    proto = "--proto" in rest    # framed machine mode: proto on -> cmd_framed -> proto off (CRC-verified, binary-safe)
    args = [a for a in rest if a not in ("--fire", "--file", "--proto")]
    if use_file:
        # STANDARD bench mode: run a command script on ONE persistent connection (reliable; no
        # per-command reconnect garbling). `mon_client.py <endpoint> --file <script.txt>`.
        path = args[0]
        with open(path) as f:
            run_script(endpoint, f.readlines())
        return 0
    command = args[0]
    read_secs = float(args[1]) if len(args) > 1 else 6.0
    m = Mon(endpoint)
    try:
        if fire:
            ok = m.fire(command)
            print(f"[synced={ok}] fired: {command!r} (running on radio; not waiting)")
        elif proto:
            m.proto_on()                         # framed machine mode (CRC-verified, no prompt-scanning)
            print(m.cmd_framed(command, read_secs))
            m.proto_off()
        else:
            print(m.cmd(command, read_secs))
    finally:
        m.close()
    return 0

if __name__ == "__main__":
    sys.exit(main(sys.argv))

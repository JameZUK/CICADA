#!/usr/bin/env python3
"""test_cps_discipline.py — HOST tests for the CPS/port rules. No hardware, no radio, no bench lock.

These encode four failure modes, so they cannot come back silently:

  1. END IS UNCONDITIONAL. A read_codeplug that sends END only after a fully successful read leaves the
     radio in PC MODE after any failed read (the cause of "radio shows PC MODE" reports). PC mode
     also FREEZES the SCT conversation, so a stranded radio captures nothing while looking alive.
  2. A PARTIAL READ STILL REPORTS FAILURE. Fixing (1) must not turn a failed read into a silent
     success — the non-zero status and the message have to survive.
  3. cps_read REFUSES A BUSY PORT. Two openers on one tty make the handshake fail in a way that looks
     exactly like a dead radio ("no PROGRAM ACK").
  4. cps_read RETRIES. The first CPS attempt after the device re-enumerates fails routinely; one
     attempt is not evidence of anything.

Run: python3 test_cps_discipline.py     (exit 0 = all pass)
"""
import os, sys, types, tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(HERE, "..", "firmware", "tools"))   # the repo; on the lab read_codeplug.py sits beside it (HERE)

FAILS = []


def check(name, cond, detail=""):
    print(("PASS  " if cond else "FAIL  ") + name + (("  — " + detail) if detail and not cond else ""))
    if not cond:
        FAILS.append(name)


class FakeConn:
    """A radio that ACKs PROGRAM and then refuses to read — the exact shape that stranded it."""

    def __init__(self, fail_reads=True):
        self.written, self.fail_reads, self.closed = [], fail_reads, False

    def write(self, b):
        self.written.append(bytes(b))

    def read(self, n, timeout=0):
        last = self.written[-1] if self.written else b""
        if last == b"PROGRAM":
            return b"QX\x06"
        if last == b"\x02":                       # device-ID query
            return b"\x00D878UV\x00\x00\x00\x00\x00\x00\x00\x00"
        if last.startswith(b"R"):
            if self.fail_reads:
                return b""
            # A correctly framed reply: 57 + addr(4) + len(1) + data + cksum(1) + 06
            import struct as _s
            addr, ln = _s.unpack(">I", last[1:5])[0], last[5]
            data = bytes(ln)
            body = last[1:6] + data
            return b"\x57" + last[1:6] + data + bytes([sum(body) & 0xFF]) + b"\x06"
        return b"\x06"

    def close(self):
        self.closed = True

    def sent_end(self):
        return b"END" in self.written


def test_end_unconditional():
    import read_codeplug as RC
    conn = FakeConn(fail_reads=True)
    RC.Conn = lambda *a, **k: conn
    out = os.path.join(tempfile.mkdtemp(), "dump.bin")
    rc = RC.main(["read_codeplug.py", out, "/dev/null", "--start", "0x07000000", "--len", "0x40"])
    check("END is sent even when the read FAILS (radio cannot be stranded in PC mode)", conn.sent_end())
    check("a failed read still reports failure (non-zero status)", rc != 0, "rc=%r" % rc)
    check("the connection is closed on the failure path", conn.closed)


def test_end_on_success():
    import read_codeplug as RC
    conn = FakeConn(fail_reads=False)
    RC.Conn = lambda *a, **k: conn
    out = os.path.join(tempfile.mkdtemp(), "dump2.bin")
    rc = RC.main(["read_codeplug.py", out, "/dev/null", "--start", "0x07000000", "--len", "0x40"])
    check("END is sent on the success path too", conn.sent_end())
    check("a successful read reports success", rc == 0, "rc=%r" % rc)


def test_end_after_failed_handshake():
    """PROGRAM is written up to six times, so a radio can BE in PC mode when the ACK is missed."""
    import read_codeplug as RC

    class NoAck(FakeConn):
        def read(self, n, timeout=0):
            return b""                             # never ACKs anything

    conn = NoAck()
    RC.Conn = lambda *a, **k: conn
    out = os.path.join(tempfile.mkdtemp(), "dump3.bin")
    rc = RC.main(["read_codeplug.py", out, "/dev/null", "--start", "0x07000000", "--len", "0x40"])
    check("PROGRAM was actually written (so PC mode is possible)",
          any(w == b"PROGRAM" for w in conn.written))
    check("END is sent even when the HANDSHAKE fails (no ACK read)", conn.sent_end())
    check("a failed handshake reports failure", rc != 0, "rc=%r" % rc)


def test_busy_port_refused():
    import benchlib as B
    dev = os.path.join(tempfile.mkdtemp(), "ttyFAKE")
    open(dev, "w").close()
    fh = open(dev, "r")                            # hold it, as a second opener would
    try:
        pid = B.port_busy(dev)
        check("port_busy detects a held port", pid == os.getpid(), "got %r" % pid)
        try:
            B.cps_read(dev, 0, 16, "/tmp/_x.bin")
            check("cps_read REFUSES a busy port", False, "it did not refuse")
        except SystemExit as e:
            check("cps_read REFUSES a busy port", "REFUSING" in str(e), str(e))
    finally:
        fh.close()
    check("port_busy reports free once released", B.port_busy(dev) is None)


def test_cps_read_retries():
    import benchlib as B
    calls = []

    class R:
        returncode = 1
        stdout = "ERROR: read failed at 0x07000000 (0/96 done)"
        stderr = ""

    import subprocess as SP
    real_run, real_wait = SP.run, B.wait_reenumerate
    dev = os.path.join(tempfile.mkdtemp(), "ttyFREE")
    open(dev, "w").close()
    try:
        SP.run = lambda *a, **k: (calls.append(a), R())[1]
        B.wait_reenumerate = lambda *a, **k: True          # do not really sleep
        ok, _out = B.cps_read(dev, 0, 16, "/tmp/_y.bin", attempts=3, settle_s=0)
        check("cps_read retries the known first-attempt failure", len(calls) == 3, "%d attempts" % len(calls))
        check("cps_read reports failure after exhausting retries", ok is False)
    finally:
        SP.run, B.wait_reenumerate = real_run, real_wait


for t in (test_end_unconditional, test_end_on_success, test_end_after_failed_handshake,
          test_busy_port_refused, test_cps_read_retries):
    try:
        t()
    except Exception as e:
        import traceback
        traceback.print_exc()
        check(t.__name__, False, repr(e))

print()
if FAILS:
    print("FAILED: %d" % len(FAILS))
    sys.exit(1)
print("ALL CPS-DISCIPLINE TESTS PASSED")

#!/usr/bin/env python3
"""read_codeplug.py — dump AnyTone D868/D878 memory (codeplug / calibration) over the
NORMAL-mode CPS serial protocol. Read-only: it only sends PROGRAM/read/END, never writes.

A precautionary CPS backup / RE tool. NOTE: an app flash does NOT wipe the codeplug — flash_serial.py
and dfu write only the internal app region (0x08004000+), NOT the NAND codeplug/cal (0x02F60000), which
is PRESERVED (verified R2/R3). So this backup is optional, not a prerequisite for flashing. Works on a
local serial device or a `tcp:host:port` bridge (socat), same as flash_serial.py. Stdlib only.

CPS read protocol (reald/anytone, confirmed live on D868UV V102 / GD32 vcom 28e9:018a):
  PROGRAM            -> 51 58 06            ("QX" + ACK), radio shows "PC Mode"
  02                 -> ID<model>..<hwver>..06
  52 AAAAAAAA LL     -> 57 AAAAAAAA LL <data*LL> CS 06   (AAAA big-endian; CS = sum(addr+len+data)&0xff)
  END                -> 06                  (leave PC mode)

Default range = the factory VITAL/calibration area 0x02F00000..0x02FDFFFF (per vk7zja:
"read at least this critical area" — the irreplaceable per-radio alignment). Override with
--start/--len, or --full for the whole chip (1 Gbit = 128 MB on a D878UV, 2 Gbit = 256 MB on a UVII Plus). Stock CPS
answers one 255-B read per round trip: a D868UVE read averaged 13.5 KB/s,
16 MB in ~21 min, so a whole chip this way takes hours. Under our monitor use the `nandbackup` recipe instead.

Usage:
  read_codeplug.py <out.bin> <endpoint> [--start 0x02F00000] [--len 0xE0000] [--chunk 255]
  read_codeplug.py backup.bin tcp:host:5555
"""
import os, sys, time, struct
try: import select, termios
except ImportError: termios = None
try: import socket
except ImportError: socket = None

class Conn:
    def __init__(self, ep):
        if ep.startswith('tcp:') or (':' in ep and not ep.startswith('/')):
            spec = ep[4:] if ep.startswith('tcp:') else ep
            host, port = spec.rsplit(':', 1)
            self.sock = socket.create_connection((host, int(port)), timeout=6)
            self.sock.setblocking(False); self.fd = self.sock.fileno(); self.kind='tcp'
        else:
            if not termios: raise OSError("termios unavailable; use a tcp: endpoint")
            fd = os.open(ep, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
            a = termios.tcgetattr(fd); a[0]=a[1]=a[3]=0
            a[2] = (a[2] & ~termios.CSIZE & ~termios.PARENB & ~termios.CSTOPB) | termios.CS8 | termios.CLOCAL | termios.CREAD
            a[4]=a[5]=termios.B115200; termios.tcsetattr(fd, termios.TCSANOW, a)
            self.fd=fd; self.sock=None; self.kind='serial'
    def write(self, d):
        if self.kind=='tcp': self.sock.sendall(d)
        else:
            mv=memoryview(d)
            while mv: mv=mv[os.write(self.fd, mv):]
    def read(self, n, w=1.5):
        out=bytearray(); end=time.time()+w
        while len(out)<n and time.time()<end:
            r,_,_=select.select([self.fd],[],[],max(0.0,end-time.time()))
            if not r: continue
            try: c = self.sock.recv(n-len(out)) if self.kind=='tcp' else os.read(self.fd, n-len(out))
            except (BlockingIOError, InterruptedError): c=b''
            if c: out+=c
        return bytes(out)
    def close(self):
        try: (self.sock.close() if self.kind=='tcp' else os.close(self.fd))
        except Exception: pass

class HandshakeFailed(Exception):
    """PROGRAM was written but no ACK came back. The radio may STILL be in PC mode — send END."""


class ReadFailed(Exception):
    """A read that failed PART WAY — the session is open and MUST still be closed with END."""


def handshake(c):
    # Drain residual bytes first: over the socat TCP bridge, stale backlog from a prior
    # session can leave a 0x06 in the buffer that falsely satisfies the 0x06-ACK branch
    # below, making us send 0x02 before the radio is really in PC mode -> empty ID read.
    c.read(64, 0.6)
    for _ in range(6):
        c.write(b'PROGRAM'); r=c.read(3, 3.0)        # was 1.0s — too short for the flaky bridge
        if r[:2]==b'QX' or r[-1:]==b'\x06': break
        time.sleep(0.3)
    else:
        raise HandshakeFailed("no PROGRAM ACK — radio in normal mode + awake?")
    c.write(b'\x02'); d=c.read(16, 4.0)              # was 1.2s — ID reply is slow over the bridge
    model=''.join(chr(x) if 32<=x<127 else '' for x in d[1:8]).strip('.')
    print("  device: %s  (raw %s)" % (model, d.hex()))
    return d

def read_block(c, addr, ln):
    for _ in range(4):
        c.write(bytes([0x52])+struct.pack('>I',addr)+bytes([ln]))
        r=c.read(8+ln, 4.0)                                   # 57 + addr(4) + len(1) + data + cksum(1) + 06  (was 1.5s — too short for the flaky bridge)
        if len(r)==8+ln and r[0]==0x57 and r[1:5]==struct.pack('>I',addr) and r[5]==ln and r[-1]==0x06:
            data=r[6:6+ln]
            if (sum(r[1:6])+sum(data))&0xff == r[6+ln]:
                return data
        time.sleep(0.05)
    return None

def main(argv):
    a=[x for x in argv[1:] if not x.startswith('-')]; o=argv[1:]
    if len(a)<2: print(__doc__); return 2
    out, ep = a[0], a[1]
    def opt(n,d): return o[o.index(n)+1] if n in o else d
    start=int(opt('--start','0x02F00000'),0); length=int(opt('--len','0xE0000'),0)
    if '--full' in o: start, length = 0x00000000, 0x01000000
    chunk=int(opt('--chunk','255'),0); chunk=max(1,min(chunk,255))   # clamp BOTH ends: --chunk 0 -> ln=0 -> 'done' never advances -> infinite loop
    # Incremental write + --resume: the socat bridge is flaky and a 16 MB --full read can take
    # ~40 min, so write each block to disk as it arrives (flushed every 16 KB) and let a re-run
    # with --resume continue from where the file left off after a drop. Without this, a single
    # mid-stream drop lost the whole run (the old code only wrote the file on completion).
    resume = '--resume' in o and os.path.exists(out)
    have = os.path.getsize(out) if resume else 0
    if resume and have >= length:
        print("  %s already complete (%d B) — nothing to resume" % (out, have)); return 0
    if resume:
        print("  RESUME: %s has %d B, continuing from 0x%08x" % (out, have, start+have))
    c=Conn(ep)
    failure = None; f = None
    try:
        handshake(c)
        print("  dumping 0x%08x..0x%08x (%d bytes) in %d-byte reads -> %s" % (start,start+length,length,chunk,out))
        f=open(out,'r+b' if resume else 'wb'); f.seek(have); f.truncate(have)
        addr=start+have; done=have; t0=time.time(); last_flush=done
        while done<length:
            ln=min(chunk, length-done)
            data=read_block(c, addr, ln)
            if data is None:
                f.flush()
                # ⚠ raise, do NOT sys.exit: END runs in the finally below and MUST still be sent.
                raise ReadFailed("read failed at 0x%08x (%d/%d done, %d B saved — re-run with --resume)"
                                 % (addr, done, length, done))
            f.write(data); done+=len(data); addr+=ln
            if done-last_flush >= 16384 or done==length:
                f.flush(); last_flush=done
                pct=100*done//length; sys.stdout.write("\r    %d%%  %d/%d B  %.0f B/s   " %
                    (pct, done, length, done/max(0.001,time.time()-t0))); sys.stdout.flush()
        import hashlib
        full=open(out,'rb').read()
        print("\n  DONE: %d bytes -> %s  sha256=%s" % (len(full), out, hashlib.sha256(full).hexdigest()))
    except (ReadFailed, HandshakeFailed) as e:
        failure = str(e)
    finally:
        # END IS UNCONDITIONAL, AND IT COVERS THE HANDSHAKE TOO.
        # It used to sit on the success path only, so ANY failed read left the radio in PC MODE — that
        # was every "radio shows PC MODE" report. PC mode also FREEZES the SCT conversation, so a
        # stranded radio silently captures nothing while looking alive.
        # ⚠ A FAILED HANDSHAKE STRANDS IT TOO: handshake() writes PROGRAM up to six times, so the radio
        # can BE in PC mode even when we never read the ACK. So END is sent whenever a connection was
        # opened at all, not merely when the handshake was seen to succeed. Sending END to a radio that
        # is not in PC mode is harmless; leaving one stranded is not.
        if f is not None:
            try: f.flush(); f.close()
            except Exception: pass
        try:
            c.write(b'END'); c.read(1, 0.5)
        except Exception as _e:
            print("\n  WARNING: could not send END (%s) — radio may be left in PC MODE" % _e)
        c.close()
    if failure:
        # END has already been sent, so the radio is OUT of PC mode before we report. Same message and
        # same non-zero status as before; only the stranding is gone.
        print("\nERROR: %s" % failure, file=sys.stderr)
        return 1
    return 0

if __name__=='__main__': sys.exit(main(sys.argv))

#!/usr/bin/env python3
"""flash_serial.py — flash firmware to an AnyTone D868/D878 over the USB-serial BOOTLOADER
(boot the radio holding PTT + the top orange/blue button until the LED flashes red) — no ST-Link/SWD needed.

Our own clean-room implementation of the documented bootloader protocol (the protocol/format were
learned from reald/anytone-flash-tools, GPL-2.0, but this is independent code; a protocol/file-format
isn't copyrightable). Stdlib only (no pyserial); works on a local serial device OR a `tcp:host:port`
bridge (e.g. socat), matching monitor_console.py.

Protocol:
  1. send b'UPDATE'            -> 0x06
  2. send b'\\x02'             -> device id; bytes[1:7]=model, bytes[9:13]=hwvers (must match firmware)
  3. for each 32-byte block at <addr>:
       frame = 01 | addr(LE32) | <32 data> | sum16_LE(addr+data) | 06   ->  0x06   (retry up to 3x)
       addr += 32
  The check is a 16-bit SUM, NOT a signature -> the bootloader accepts UNSIGNED firmware.

Usage:
  flash_serial.py <firmware.bin> <endpoint> [--addr 0x08004000] [--model D878UV] [--hw V100] [-y]
  flash_serial.py <firmware.spi> <endpoint>            # parse the .spi/.CDI/.CDD trio for metadata
  flash_serial.py <firmware.bin> --dry-run             # build+verify the block stream, no hardware

⚠ INSTALL BEHAVIOUR — READ THIS BEFORE ADDING AN OPERATOR STEP. This header used to state that the
transfer only STAGES the image and needs a second PTT+PF1 boot to activate. On THIS bench that is not
what happens: MEASURED, a 936 KB image transferred and was verified running a minute later (iocap ring magic read
back through the CPS window) with nobody touching the radio; neither the oracle nor the monitor install needs any
intervention after the transfer. The
claim was inherited, not observed, and it cost a wrong operator instruction in `benchctl run flash`.
If a radio ever DOES come back on the old image, that is when to revisit the two-stage theory — with
a measurement, not with this paragraph. (The tool prints this at the end of
a successful transfer; it is repeated here because this header previously implied a direct write and
that cost a bench cycle. Entering UPDATE mode to *send* the image is the different button combo above:
PTT + the top orange/blue button, LED flashing red.)

SAFETY: replaces the stock APP only (writes 0x08004000+, the app region). The codeplug + factory cal
(NAND @0x02F00000+, incl. the irreplaceable cal @0x02F60000) are NOT touched — verified on the bench
(`voice calinit` reads valid NAND cal after a flash_serial.py install). The bootloader
(0x08000000-0x08003FFF) is never written -> always recoverable by flashing a stock .spi the same way.
Bench/authorized use only.
"""
import os, sys, time, struct
try:
    import select, termios
except ImportError:
    termios = None
try:
    import socket
except ImportError:
    socket = None

BLOCK = 32

# ---- transport (local serial via termios, or tcp:) -------------------------------------------
class Conn:
    def __init__(self, endpoint):
        self.endpoint = endpoint
        self._open()
    def _open(self):
        endpoint = self.endpoint
        if endpoint.startswith('tcp:') or (':' in endpoint and not endpoint.startswith('/')):
            spec = endpoint[4:] if endpoint.startswith('tcp:') else endpoint
            host, port = spec.rsplit(':', 1)
            self.sock = socket.create_connection((host, int(port)), timeout=5)
            self.fd = self.sock.fileno(); self.kind = 'tcp'
        else:
            if not termios:
                raise OSError("termios unavailable; use a tcp: endpoint")
            fd = os.open(endpoint, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
            a = termios.tcgetattr(fd)
            a[0] = a[1] = a[3] = 0                                    # iflag/oflag/lflag raw
            a[2] = (a[2] & ~termios.CSIZE & ~termios.PARENB & ~termios.CSTOPB) | termios.CS8 \
                   | termios.CLOCAL | termios.CREAD
            a[4] = a[5] = termios.B115200                            # baud (USB-CDC ignores it)
            termios.tcsetattr(fd, termios.TCSANOW, a)
            self.fd = fd; self.sock = None; self.kind = 'serial'
    def reconnect(self):
        try: self.close()
        except Exception: pass
        time.sleep(1.0); self._open()
    def write(self, data):
        if self.kind == 'tcp': self.sock.sendall(data)
        else:
            mv = memoryview(data)
            while mv: mv = mv[os.write(self.fd, mv):]
    def read_n(self, n, timeout=2.0):
        out = bytearray(); end = time.time() + timeout
        while len(out) < n and time.time() < end:
            r, _, _ = select.select([self.fd], [], [], max(0.0, end - time.time()))
            if not r: continue
            try:
                c = self.sock.recv(n - len(out)) if self.kind == 'tcp' else os.read(self.fd, n - len(out))
            except (BlockingIOError, InterruptedError):
                c = b''
            if c: out += c
        return bytes(out)
    def close(self):
        (self.sock.close() if self.kind == 'tcp' else os.close(self.fd))

# ---- firmware input --------------------------------------------------------------------------
def load(path, addr, model, hw):
    """Return (code, addr, model, hw). Accepts a .bin or a .spi (parses the .spi/.CDI/.CDD trio)."""
    if path.lower().endswith('.spi'):
        spi = open(path, 'rb').read()
        if len(spi) != 51 or spi[0:6] != b' \x00\x00\x00\x01\x00':
            sys.exit("ERROR: not a valid .spi header")
        model = spi[14:20].rstrip(b'\x00').decode('latin1')
        hw    = spi[22:26].rstrip(b'\x00').decode('latin1')
        cdi = open(path[:-3] + 'CDI', 'rb').read()
        addr = struct.unpack_from('<I', cdi, 256)[0]
        code = open(path[:-3] + 'CDD', 'rb').read()
    else:
        code = open(path, 'rb').read()
    if len(code) % BLOCK:
        code += b'\x00' * (BLOCK - len(code) % BLOCK)
    return code, addr, model, hw

def block_frame(addr, data32):
    cmd = bytes([0x01]) + struct.pack('<I', addr) + data32        # 1 + 4 + 32
    cks = sum(cmd[1:]) & 0xffff                                   # sum16 of addr+data
    return cmd + struct.pack('<H', cks) + bytes([0x06])           # + cksum16 + 0x06

# ---- flash -----------------------------------------------------------------------------------
BOOT_END = 0x08004000        # app base — NEVER write below this (bootloader is protected)

def handshake(conn):
    """Enter update mode. Two firmware generations:
       - newer (e.g. D868UVE V1.40): send 'PROGRAM' -> bare 0x06
       - older (reald 1.19-1.21):    send 'UPDATE'  -> 0x06
    Refuses to proceed if the radio is in NORMAL/PC mode (PROGRAM -> 'QX'+0x06)."""
    conn.read_n(4096, 0.3)   # drain stale bytes (bridge buffer / prior session) FIRST — else a leftover 0x06 fakes program-mode and flashing starts against a radio not in update mode
    conn.write(b'PROGRAM'); r = conn.read_n(3, 1.0)
    if r[:2] == b'QX':
        sys.exit("ERROR: radio is in NORMAL/PC mode (not update mode) — reboot holding "
                 "PTT + top orange/blue button until the LED flashes red")
    if r.endswith(b'\x06'):
        return 'program'
    conn.write(b'UPDATE'); r = conn.read_n(1, 1.0)
    if r == b'\x06':
        return 'update'
    sys.exit("ERROR: no update-mode handshake — hold PTT + top orange/blue button at power-on "
             "(LED flashes red); check cable/port")

def read_devid(conn):
    """Optional device-id. Older fw returns 'ID<model>..<hwver>..'; newer update mode is silent."""
    conn.write(b'\x02'); d = conn.read_n(16, 1.0)
    if not d: return None, None, d
    return (d[1:7].rstrip(b'\x00').decode('latin1','replace'),
            d[9:13].rstrip(b'\x00').decode('latin1','replace'), d)

def flash(conn, code, addr, model, hw, max_sessions=6):
    if addr < BOOT_END:
        sys.exit("ERROR: load addr 0x%08x is in the protected bootloader region (< 0x%08x)" % (addr, BOOT_END))
    nblocks = len(code) // BLOCK
    # Session loop: on a dropped link (broken pipe / CDC wedge) reconnect and RESTART from block 0.
    # Restart is safe — staging accumulates by address, so re-sending is idempotent.
    for session in range(max_sessions):
        try:
            mode = handshake(conn)
            dmodel, dhw, _ = read_devid(conn)
            if dmodel is None:
                print("  handshake=%s; no device-id returned (newer fw) — skipping model/hw check" % mode)
            else:
                print("  handshake=%s; device reports model=%r hwvers=%r" % (mode, dmodel, dhw))
                if model and dmodel and dmodel != model:
                    sys.exit("ERROR: radio model %r != firmware model %r (set --model)" % (dmodel, model))
                if hw and dhw and dhw != hw:
                    sys.exit("ERROR: radio hwvers %r != firmware hwvers %r (set --hw)" % (dhw, hw))
            print("  flashing %d bytes (%d blocks) at 0x%08x ...%s" %
                  (len(code), nblocks, addr, "" if session == 0 else "  (restart)"))
            for i in range(nblocks):
                a = addr + i * BLOCK
                if a < BOOT_END:
                    sys.exit("ERROR: block %d addr 0x%08x would hit the bootloader — aborted" % (i, a))
                frame = block_frame(a, code[i*BLOCK:(i+1)*BLOCK])
                for attempt in range(3):
                    conn.write(frame)
                    if conn.read_n(1) == b'\x06':
                        break
                else:
                    raise ConnectionError("block %d no ACK after 3 tries" % i)
                if i % 64 == 0 or i == nblocks - 1:
                    sys.stdout.write("\r    %d/%d blocks" % (i + 1, nblocks)); sys.stdout.flush()
            conn.write(b'\x18'); fin = conn.read_n(1, 3.0)      # finalize the transfer
            print("\n  finalize 0x18 -> %s" % ("ACK" if fin == b'\x06' else "(no 0x06: %r)" % fin))
            # Not the two-stage claim ("STAGED ... power ON holding PTT + PF1 ... a normal boot discards the staged
            # image"): a radio comes back by itself running the new image (see the header).
            print("  TRANSFER DONE. The radio installs the image and reboots on its own (no button needed);")
            print("  confirm the running build once it is back (monitor: `id`).")
            return
        except (BrokenPipeError, ConnectionError, ConnectionResetError, OSError) as e:
            if session == max_sessions - 1:
                sys.exit("\nERROR: link kept dropping (%s) — giving up after %d tries" % (e, max_sessions))
            print("\n  link dropped (%s) — reconnecting + restarting transfer (try %d/%d)..." %
                  (e, session + 2, max_sessions))
            conn.reconnect()

def probe(conn):
    """Read-only first-contact: update-mode handshake + optional device-id, NO blocks written."""
    mode = handshake(conn)
    print("  update-mode handshake OK (%s)" % mode)
    dmodel, dhw, raw = read_devid(conn)
    if dmodel is None:
        print("  device-id: not returned (newer fw, e.g. V1.40 — this is expected)")
    else:
        print("  raw device-id: %s" % raw.hex())
        print("  -> model=%r  hwvers=%r   (pass as --model / --hw when flashing)" % (dmodel, dhw))

def dry_run(code, addr):
    nblocks = len(code) // BLOCK
    f0 = block_frame(addr, code[0:BLOCK])
    print("DRY RUN: %d bytes -> %d blocks at 0x%08x" % (len(code), nblocks, addr))
    print("  first frame (%d B): %s" % (len(f0), f0.hex()))
    print("  cksum16(block0) = 0x%04x ; on-wire total = %d bytes" % (sum(f0[1:37]) & 0xffff, nblocks * 40))

# ---- EXTERNAL flash (icon / font / codeplug) : PC-mode 0x57 protocol ----------------------
# The bootloader/0x01-block path only reaches INTERNAL flash. External flash (addr < 0x08000000)
# is written in NORMAL/PC mode via 0x57 (reversed from AT_Flash_Utility, see write_flash.py).
# Icon .CDI is a MULTI-REGION map: repeating {name[..], addr:u32, len:u32, cdd_off:u32, 0x00010000}.
ICON_MARK  = 0x00010000
ICON_ADDR_MAX = 0x00800000       # safety: refuse any region at/above this (that'd be codeplug/cal)

def parse_icon_cdi(cdi_path):
    """Parse an icon .CDI + sibling .CDD -> [(flash_addr, data), ...]. Chain-validated (100% CDD)."""
    cdd_path = cdi_path[:-4] + '.CDD'
    if not os.path.exists(cdd_path): cdd_path = cdi_path[:-4] + '.cdd'
    cdi = open(cdi_path, 'rb').read(); cdd = open(cdd_path, 'rb').read()
    recs = {}
    for o in range(0, len(cdi) - 16):
        a, ln, coff, mark = struct.unpack_from('<IIII', cdi, o)
        if mark == ICON_MARK and a < 0x08000000 and 0 < ln <= 0x00200000 and coff + ln <= len(cdd):
            recs[(a, ln, coff)] = True
    chain, pos = [], 0
    for a, ln, coff in sorted(recs, key=lambda x: x[2]):
        if coff == pos: chain.append((a, cdd[coff:coff + ln])); pos = coff + ln
    if pos != len(cdd):
        sys.exit("ERROR: icon CDI chain covers 0x%x of 0x%x CDD bytes — refusing (parse mismatch)" % (pos, len(cdd)))
    for a, d in chain:
        if a + len(d) > ICON_ADDR_MAX:
            sys.exit("ERROR: region 0x%08x+0x%x exceeds icon area (0x%x) — refusing (would hit codeplug/cal)"
                     % (a, len(d), ICON_ADDR_MAX))
    return chain

def handshake_pc(conn):
    """NORMAL/PC-mode handshake for external flash: PROGRAM -> 'QX'+0x06 (radio normal-booted + awake)."""
    conn.write(b'PROGRAM'); r = conn.read_n(3, 1.0)
    if r[:2] == b'QX' and r.endswith(b'\x06'): return
    sys.exit("ERROR: no PROGRAM/QX06 (PC-mode) ACK — the radio must be NORMAL-booted (running fw), "
             "awake, and connected. (Icon flash uses PC mode, NOT the red bootloader update mode.)")

def write_ext_block(conn, addr, data):
    cmd = bytes([0x57]) + struct.pack('>I', addr) + bytes([len(data)]) + data  # 57 | addr(BE) | LL | data
    conn.write(cmd + bytes([sum(cmd[1:]) & 0xff, 0x06]))                       # ..| sum8(addr+len+data) | 06
    return conn.read_n(1, 1.5) == b'\x06'

def flash_icon(conn, regions, max_sessions=12, state_path=None):
    # The fw's 0x57 handler accepts ONLY 16-byte writes (LL=0x10), one at a time (no pipelining).
    # Flatten to 16B blocks; RESUME on a dropped link AND across process restarts (state file).
    # Resume-by-skip is safe: writes are idempotent (same data -> same address).
    blocks = []
    for addr, data in regions:
        if len(data) % 16: data += b'\xff' * (16 - len(data) % 16)
        for i in range(0, len(data), 16):
            blocks.append((addr + i, data[i:i+16]))
    total = len(blocks); done = 0
    sig = "%d:%08x:%08x" % (total, blocks[0][0], blocks[-1][0])
    if state_path and os.path.exists(state_path):
        try:
            p = open(state_path).read().split()
            if p and p[0] == sig: done = min(int(p[1]), total)
        except Exception: done = 0
        if done: print("  found saved progress -> resuming at block %d/%d" % (done, total))
    def save():
        if state_path:
            try: open(state_path, 'w').write("%s %d" % (sig, done))
            except Exception: pass
    for session in range(max_sessions):
        try:
            handshake_pc(conn)
            print("  external flash (icon/font): %d x 16B blocks, 0x%06x..0x%06x%s"
                  % (total, blocks[0][0], blocks[-1][0] + 16, "" if done == 0 else "  (resume @%d)" % done))
            while done < total:
                a, d = blocks[done]
                for _ in range(3):
                    if write_ext_block(conn, a, d): break
                else:
                    raise ConnectionError("no ACK at 0x%08x" % a)
                done += 1
                if done % 1024 == 0 or done == total:
                    save(); sys.stdout.write("\r    %d/%d blocks (%d KB)" % (done, total, done*16//1024)); sys.stdout.flush()
            conn.write(b'END'); conn.read_n(1, 0.6)
            if state_path and os.path.exists(state_path): os.remove(state_path)
            print("\n  ICON WRITE DONE (external flash). Power-cycle normally; icons/fonts should render.")
            return
        except (BrokenPipeError, ConnectionError, ConnectionResetError, OSError) as e:
            save()
            if session == max_sessions - 1:
                sys.exit("\nERROR: link kept dropping (%s) at %d/%d — progress SAVED, just re-run to resume" % (e, done, total))
            print("\n  link dropped (%s) at %d/%d — reconnecting + RESUMING..." % (e, done, total))
            conn.reconnect()

def main(argv):
    args = [a for a in argv[1:] if not a.startswith('-')]
    opts = argv[1:]
    if not args:
        print(__doc__); return 2
    if '--icon' in opts:                        # icon/external-flash: flash_serial.py --icon <file.CDI|.spi> <endpoint>
        f = args[0]
        cdi = f[:-4] + '.CDI' if f.lower().endswith('.spi') else f
        regions = parse_icon_cdi(cdi)
        total = sum(len(d) for _, d in regions)
        print("ICON: %s  (%d regions, %d bytes, external flash 0x%06x..0x%06x)" %
              (cdi, len(regions), total, regions[0][0], regions[-1][0] + len(regions[-1][1])))
        if '--dry-run' in opts:
            for a, d in regions: print("  0x%08x  %d bytes" % (a, len(d)))
            return 0
        endpoint = args[1] if len(args) > 1 else None
        if not endpoint: print("ERROR: need an endpoint"); return 2
        print("*** Writes the EXTERNAL flash icon/font region (NOT the app, NOT the codeplug/cal). ***")
        if '-y' not in opts and '--yes' not in opts:
            if input("Radio NORMAL-booted (running fw) + awake + connected? type 'icon': ").strip() != 'icon':
                print("aborted"); return 1
        conn = Conn(endpoint)
        state = opts[opts.index('--state') + 1] if '--state' in opts else '/tmp/icon_flash.state'
        try: flash_icon(conn, regions, state_path=state)
        finally: conn.close()
        return 0
    if '--probe' in opts:                       # read-only handshake: flash_serial.py --probe <endpoint>
        ep = args[0]
        print("PROBE (read-only): %s" % ep)
        conn = Conn(ep)
        try: probe(conn)
        finally: conn.close()
        return 0
    fw = args[0]; endpoint = args[1] if len(args) > 1 else None
    def opt(name, default=None):
        return opts[opts.index(name) + 1] if name in opts else default
    addr  = int(opt('--addr', '0x08004000'), 0)
    model = opt('--model', 'D878UV'); hw = opt('--hw', 'V100')
    code, addr, model, hw = load(fw, addr, model, hw)
    if '--dry-run' in opts:
        dry_run(code, addr); return 0
    if not endpoint:
        print("ERROR: need an endpoint (e.g. /dev/ttyACM0 or tcp:host:5555), or use --dry-run"); return 2
    print("Firmware: %s  (%d bytes @0x%08x, model=%s hw=%s)" % (fw, len(code), addr, model, hw))
    print("*** This REPLACES the stock APP only (0x08004000+). Codeplug + factory cal (NAND) are NOT touched. ***")
    print("*** Bootloader (0x08000000-0x08003FFF) is untouched -> always recoverable via a stock .spi. ***")
    if '-y' not in opts and '--yes' not in opts:
        if input("Radio in UPDATE mode (PTT+top button, LED red)? type 'flash': ").strip() != 'flash':
            print("aborted"); return 1
    conn = Conn(endpoint)
    try:
        flash(conn, code, addr, model, hw)
    finally:
        conn.close()
    return 0

if __name__ == '__main__':
    sys.exit(main(sys.argv))

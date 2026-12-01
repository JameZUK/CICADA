#!/usr/bin/env python3
"""Driver for the D868/878 interactive monitor — stdlib only (no pyserial needed).

Endpoints (local serial OR a UART bridged over the network):
  /dev/ttyUSB0            local serial device
  tcp:HOST:PORT           TCP socket (e.g. a remote `socat TCP-LISTEN:5555 /dev/ttyUSB0,...`)
  HOST:PORT               same as tcp: (when it doesn't start with '/')

Usage:
  monitor_console.py <endpoint> [baud]                interactive console
  monitor_console.py <endpoint> -c "md 0x40021000 8"  one-shot: send a command, print reply
  monitor_console.py <endpoint> --wake                send CR to lock the self-probing UART

Examples (remote ST-Link box exposes the radio's UART as TCP):
  python3 monitor_console.py tcp:lab-pi:5555 -c 'id'
  python3 monitor_console.py tcp:lab-pi:5555 -c 'ledscan E'   # then watch the radio
Default baud 115200 8N1 (baud only applies to local serial; the TCP bridge sets it).
"""
import os, sys, socket, select, time
try:
    import termios
except ImportError:
    termios = None

BAUDS = {}
if termios:
    BAUDS = {9600:termios.B9600, 19200:termios.B19200, 38400:termios.B38400,
             57600:termios.B57600, 115200:termios.B115200, 230400:termios.B230400}


class Conn:
    """Uniform read/write/fileno over a local serial fd or a TCP socket."""
    def __init__(self, endpoint, baud=115200):
        if endpoint.startswith('tcp:') or (':' in endpoint and not endpoint.startswith('/')):
            spec = endpoint[4:] if endpoint.startswith('tcp:') else endpoint
            host, port = spec.rsplit(':', 1)
            self.sock = socket.create_connection((host, int(port)), timeout=5)
            self.fd = self.sock.fileno()
            self.kind = 'tcp'
        else:
            if not termios:
                raise OSError("termios unavailable; use a tcp: endpoint")
            self.fd = _open_serial(endpoint, baud)
            self.sock = None
            self.kind = 'serial'

    def fileno(self):
        return self.fd

    def write(self, data):
        if self.kind == 'tcp':
            self.sock.sendall(data)
        else:
            os.write(self.fd, data)

    def read(self, n=4096):
        try:
            if self.kind == 'tcp':
                return self.sock.recv(n)
            return os.read(self.fd, n)
        except (BlockingIOError, InterruptedError):
            return b''

    def close(self):
        if self.kind == 'tcp':
            self.sock.close()
        else:
            os.close(self.fd)


def _open_serial(dev, baud):
    fd = os.open(dev, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
    a = termios.tcgetattr(fd)
    iflag, oflag, cflag, lflag, ispeed, ospeed, cc = a
    iflag = 0; oflag = 0; lflag = 0
    cflag = (cflag & ~termios.CSIZE & ~termios.PARENB & ~termios.CSTOPB) | termios.CS8
    cflag |= termios.CLOCAL | termios.CREAD
    spd = BAUDS.get(baud, termios.B115200)
    termios.tcsetattr(fd, termios.TCSANOW, [iflag, oflag, cflag, lflag, spd, spd, cc])
    return fd


def drain(conn, idle=0.25, total=3.0):
    """Read until `idle` seconds pass with no new bytes, or `total` elapsed."""
    out = bytearray(); last = time.time(); start = last
    while True:
        r, _, _ = select.select([conn.fileno()], [], [], idle)
        if r:
            chunk = conn.read(4096)
            if chunk:
                out += chunk; last = time.time(); continue
        if time.time() - last >= idle:
            break
        if time.time() - start >= total:
            break
    return bytes(out)


def cmd(conn, line, settle=0.05):
    conn.write((line.rstrip('\n') + '\r').encode())
    time.sleep(settle)
    # TX commands (voice dmr/dpmr tx, rf tx, rf txprobe, hop tx) run the sct_boot (~5-10s) +
    # the key-down (<=10s) = ~15-20s. The default drain (3s total, 0.25s idle) cuts them off
    # (the "bridge keeps dropping" — the later output "KEYING PA.../TX auto-off" is lost). Use a
    # longer drain (2s idle to bridge the sct_boot gaps, 30s total to cover the full TX) for them.
    ll = line.lower()
    if (' tx' in ll and ('voice' in ll or 'rf ' in ll or 'hop ' in ll or 'hw ' in ll)) or 'txprobe' in ll or 'txsct' in ll or 'txlisten' in ll:
        return drain(conn, idle=12.0, total=35.0)  # 12s idle bridges the sct_boot gap (5-10s no output); 35s total covers sct_boot + 10s TX
    return drain(conn)


# No "Gate B" sweep here: that bring-up probe (SCT boot mode x vocoder route, asking which combination streams raw
# AMBE (CHAN_D) to the host) drove the retired `voice dpmr` commands, so it could only report "-" for every combination,
# which reads as a hardware finding rather than a dead command. The answer is known: the CHAN_D tap is field 0x01.

def main():
    if len(sys.argv) < 2:
        print(__doc__); return 2
    endpoint = sys.argv[1]
    baud = 115200
    args = sys.argv[2:]
    if args and args[0].isdigit():
        baud = int(args[0]); args = args[1:]
    try:
        conn = Conn(endpoint, baud)
    except OSError as e:
        print(f"error: cannot open {endpoint}: {e}", file=sys.stderr); return 1
    try:
        if args and args[0] in ('-c', '--cmd'):
            sys.stdout.write(cmd(conn, args[1]).decode(errors='replace')); return 0
        if args and args[0] == '--wake':
            conn.write(b'\r'); sys.stdout.write(drain(conn).decode(errors='replace')); return 0
        conn.write(b'\r'); sys.stdout.write(drain(conn, idle=0.3).decode(errors='replace'))
        while True:
            try:
                line = input('monitor> ')
            except EOFError:
                break
            sys.stdout.write(cmd(conn, line).decode(errors='replace'))
    finally:
        conn.close()
    return 0


if __name__ == '__main__':
    sys.exit(main())

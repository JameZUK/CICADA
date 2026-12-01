#!/usr/bin/env python3
"""dfu_send.py — flash a monitor .bin to the radio via the monitor's `dfu` self-flash, over DIRECT
SERIAL (pyserial /dev/ttyACM*) — no socat/TCP bridge (the bridge was unreliable: binding failures,
connection-refused, desyncs). Uses mon_client's Mon (which has the _SerialSock direct-serial adapter).

Flow (matches firmware/monitor/src/platform/dfu.inc.c):
  1. `dfu recv <size> <crc32>`  -> radio replies "DFU-READY pages=N"
  2. stream the image in 2 KB pages; radio ACKs each ("ACK p"), giving flow control
  3. radio replies "DFU-STAGED size=.. crc=.. OK"  (staged into bank0 above the app — nothing overwritten yet)
  4. with --install (and only if staged OK), send `dfu go CONFIRM` -> radio copies staging over the
     app region and resets into the new firmware.

Staging is SAFE (bank0 free space above the app, never touches the running code). `--install` does the
risky copy; an interrupted copy is recoverable via button-DFU/SWD (bootloader untouched), not a hard brick.

DFU is capped at DFU_MAXIMG (monitor/dfu.inc.c) = the LINKED APP REGION (gd32f303_app.ld FLASH LENGTH; 476 KB,
0x08004000..0x0807B000). This is NOT the staging size and NOT a hardware limit (the GD32F303VGT6 has
1 MB): it keeps `dfu go`'s page-by-page copy from walking its destination THROUGH the 0x08080000 staging base and
erasing the source of its own copy (dfu.inc.c), and keeps the erase clear of the pages above the app
(the v3 IV lease 0x0807B000 and the NAND arm record 0x0807E800) — which is why those survive a firmware update.
flash_serial.py (USB-bootloader) is the backstop for anything larger. The RADIO enforces it too (`dfu recv`).

⚠ THIS VALUE IS NOT DUPLICATED HERE. It is parsed from monitor/dfu.inc.c at import (dfu_maximg()), per
the project's shared-table rule. A copy here drifted once: the firmware cut it 0x80000 -> 0x74000 and this file
kept saying 512 KB, so the host guard passed images the radio then rejected.

Usage:
  dfu_send.py /dev/ttyACM0 monitor/monitor.bin            # stage + verify only
  dfu_send.py /dev/ttyACM0 monitor/monitor.bin --install  # stage, verify, install
  (legacy tcp:host:port still accepted via Mon, but direct serial is the supported path)
"""
import socket, sys, time, zlib, os
# Reuse mon_client's proven-robust connection + sync (it lives in monitor/). A bare fresh socket over
# the socat bridge is the flaky part — Mon's thorough drain-until-quiet + ping/pong handshake fixes it.
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "monitor"))
from mon_client import Mon

PAGE = 2048

def dfu_maximg():
    """DFU_MAXIMG, read from the FIRMWARE rather than duplicated here (shared-table rule).

    Falls back to the current value with a loud note if dfu.inc.c cannot be found, so a partial checkout
    still runs -- but never silently, because a stale cap is exactly the bug this replaced."""
    import os, re
    here = os.path.dirname(os.path.abspath(__file__))
    for p in (os.path.join(here, "monitor", "dfu.inc.c"),                                # a flat bench deploy: <tools dir>/monitor/
              os.path.join(here, "..", "monitor", "src", "platform", "dfu.inc.c")):     # the repo: firmware/tools/
        try:
            m = re.search(r"#define\s+DFU_MAXIMG\s+(0x[0-9a-fA-F]+)", open(p).read())
            if m:
                return int(m.group(1), 16)
        except OSError:
            pass
    # no guessed fallback: a stale copy of this constant is the bug this function replaced (the lab ran
    # for months on a 512 KB cap). Without the file the host check is SKIPPED, loudly; the radio's `dfu recv` still refuses.
    print("WARNING: could not read DFU_MAXIMG from monitor/dfu.inc.c -- host size check SKIPPED (the radio's dfu recv enforces it)")
    return None

def connect(endpoint, timeout=6.0):
    ep = endpoint[4:] if endpoint.startswith("tcp:") else endpoint
    host, port = ep.rsplit(":", 1)
    s = socket.create_connection((host, int(port)), timeout=timeout)
    s.settimeout(0.4)
    _reset_resid()
    return s

# Persistent residual buffer: wait_for must NOT discard bytes that arrive AFTER its token — e.g. the
# monitor can emit "ACK 76\nDFU-STAGED ... OK\n" in one TCP read, and losing the tail would hang the
# next wait_for. All incoming \r is stripped so tokens match regardless of CRLF. Reset per connection.
_resid = b""
def _reset_resid():
    global _resid; _resid = b""

def drain(s, secs=0.5):
    global _resid
    end = time.time() + secs; buf = _resid; _resid = b""
    while time.time() < end:
        try: c = s.recv(4096)
        except socket.timeout: continue
        if c: buf += c.replace(b"\r", b""); end = time.time() + secs
    return buf.decode("latin1", "replace")

def wait_for(s, token, timeout=8.0):
    """read until `token` appears; keep any trailing bytes for the next call; raise on timeout."""
    global _resid
    end = time.time() + timeout
    tok = (token.encode() if isinstance(token, str) else token).replace(b"\r", b"")
    buf = _resid
    while True:
        idx = buf.find(tok)
        if idx >= 0:
            _resid = buf[idx + len(tok):]          # preserve the tail for the next wait_for
            return buf[:idx + len(tok)].decode("latin1", "replace")
        if time.time() >= end:
            _resid = buf                            # keep what we have for a possible retry
            raise TimeoutError(f"timeout waiting for {token!r}; got:\n{buf.decode('latin1','replace')[-400:]}")
        try: c = s.recv(4096)
        except socket.timeout: continue
        if c: buf += c.replace(b"\r", b"")

def main():
    if len(sys.argv) < 3:
        print(__doc__); sys.exit(1)
    endpoint, path = sys.argv[1], sys.argv[2]
    install = "--install" in sys.argv[3:]

    img = open(path, "rb").read()
    size = len(img); crc = zlib.crc32(img) & 0xFFFFFFFF
    npages = (size + PAGE - 1) // PAGE
    print(f"image {path}: {size} bytes, crc32={crc:08x}, {npages} pages")
    maximg = dfu_maximg()
    if maximg is not None and size > maximg:
        print(f"ERROR: image {size} B > DFU_MAXIMG 0x{maximg:x} ({maximg//1024} KB), the linked app region "
              f"0x08004000..0x{0x08004000+maximg:08x}. Past this, `dfu go`'s copy walks its destination "
              f"through the 0x08080000 staging base and erases its own source. "
              f"Use flash_serial.py (USB-bootloader) for larger images."); sys.exit(1)

    # Robust connection via mon_client's Mon: thorough drain of the fresh connection's backlog, then a
    # ping/pong sync proving the console is at a clean prompt. Then we stream the image over Mon's socket.
    m = Mon(endpoint)
    for _ in range(3): m._drain(1.0, 0.3)
    def sync(): return m.sync()
    if not sync():
        print("ERROR: could not sync the console (no pong) — bridge down or monitor hung"); sys.exit(1)
    s = m.s
    _reset_resid()      # dfu_send's wait_for/drain use their own residual — start clean after Mon's sync

    # FORCE TEXT MODE. `dfu` is structurally INCOMPATIBLE with `proto on`: framed mode
    # BUFFERS a command's whole reply (io.inc.c proto_putc -> g_proto_out) and only emits it as one
    # STX..ETX envelope when the command RETURNS. But dfu's handshake is a STREAM — the host must see
    # "DFU-READY" and each "ACK p" *while cmd_dfu is still running*. Under `proto on` none of it ships:
    # the radio prints DFU-READY into the buffer, waits ~10.8 s for image bytes the host cannot know to
    # send yet, times out, and only THEN flushes "DFU-READY...\nDFU-TIMEOUT\n" as a single frame. A
    # guaranteed deadlock, and it presents as the *radio* being broken.
    # This cost ~10 failed installs on one bench radio (framing left on by an earlier --proto session; `proto` is
    # RAM state that survives every reconnect and is only cleared by a reset). The radio was fine
    # throughout — the identical image staged and ACKed instantly once framing was off.
    s.sendall(b"proto off\n"); drain(s, 0.6); _reset_resid()

    print("-> dfu recv")
    # Send size + crc with an EXPLICIT "0x" prefix. The monitor's parse_num is hex-default BUT treats a
    # leading 'd' as a DECIMAL prefix (io.inc.c:97) — so a crc like 0xd322dad2 (starts with 'd') parsed
    # as decimal and FAILED, and since size+crc share one ok-flag the whole command was rejected ("usage").
    # "0x" forces hex unambiguously (parse_num:96). Terminate with a SINGLE '\n' (NOT '\r\n'): the REPL
    # breaks on the first terminator and would leave the 2nd char for cmd_dfu's raw read -> a stray 0x0a
    # prepended to the image, shifting every byte.
    # The "DFU is intermittent" flakiness was THIS timeout, and it is a real fix, not a
    # retry-harder workaround. `dfu recv` erases the staging bank BEFORE printing DFU-READY, and that
    # erase measures ~5.4 s against a 6.0 s budget — a 0.6 s margin, so any jitter (USB CDC scheduling,
    # a busier flash controller) loses the race. Worse, each retry re-issues `dfu recv`, restarting the
    # erase, so retrying made it LESS likely to land. 20 s gives ~4x headroom over the measured erase.
    for attempt in range(4):
        s.sendall(f"dfu recv 0x{size:x} 0x{crc:08x}\n".encode())
        try:
            wait_for(s, "DFU-READY", timeout=20.0); break
        except TimeoutError:
            if attempt == 3: raise
            print(f"   (dfu recv no reply, re-syncing #{attempt+1})"); sync(); drain(s, 0.3)

    # Pace each 2KB page in small sub-chunks: the monitor's USB CDC RX ring is only 512 B, so a single
    # 2KB sendall overruns it (the monitor drains 1 byte/loop but usb_cdc_poll copies whole 64B packets).
    # 256B sub-chunks + a short settle keep the ring from overflowing. (The stock bootloader that
    # flash_serial uses takes 40B blocks, so it never hit this.)
    SUB = 256
    print(f"-> streaming {npages} pages (paced {SUB}B)", end="", flush=True)
    for p in range(npages):
        chunk = img[p*PAGE:(p+1)*PAGE]           # last page may be short; radio pads to 2KB
        for off in range(0, len(chunk), SUB):
            s.sendall(chunk[off:off+SUB])
            time.sleep(0.012)                    # ~12ms: monitor drains 256B well within this
        try:
            wait_for(s, f"ACK {p}\n", timeout=10.0)  # per-page flow control
        except TimeoutError:                     # a lost ACK: clean abort, don't traceback + leak the socket
            print(f"\nNO ACK for page {p}/{npages} — aborting (radio left mid-'dfu recv'; power-cycle or reconnect).")
            s.close(); sys.exit(3)
        if p % 8 == 0: print(".", end="", flush=True)
    print(" done")

    out = wait_for(s, "DFU-STAGED", timeout=10.0)
    out += drain(s, 0.6)
    line = [l for l in out.splitlines() if "DFU-STAGED" in l]
    print("   " + (line[-1] if line else out.strip()[-200:]))
    if "OK" not in out:
        print("STAGING FAILED (CRC mismatch or short) — not installing."); s.close(); sys.exit(2)

    if not install:
        print("\nStaged + verified into bank1 (nothing overwritten). Re-run with --install to flash.")
        s.close(); return

    print("\n-> dfu go CONFIRM  (installing over the running app; do NOT power off)")
    s.sendall(b"dfu go CONFIRM\n")   # single \n
    try:
        print(drain(s, 3.0).strip())   # drain() already returns str (was double-.decode() -> AttributeError, silently swallowed = no install output shown)
    except Exception:
        pass
    print("Radio should be resetting into the new firmware. Reconnect to verify (`mon_client.py <ep> id`).")
    s.close()

if __name__ == "__main__":
    main()

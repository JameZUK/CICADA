#!/usr/bin/env python3
"""Package a raw firmware .bin into the AnyTone .spi/.CDI/.CDD trio so it can be flashed over
the USB-serial BOOTLOADER (boot the radio holding PF3+PTT) — a flash/recovery path that needs
NO ST-Link/SWD.

The file format + flashing protocol were reverse-engineered from reald/anytone-flash-tools
(GPL-2.0). We only generate the data files here (a file format isn't code); do the actual serial
transfer with that external tool (`flash_firmware.py our.spi /dev/ttyACM0`, run separately) or stock CPS.

Bootloader protocol (for reference): send b'UPDATE' -> 0x06; send 0x02 -> device ID (model[1:7],
hwvers[9:13]) which MUST match the .spi; then the .CDD is written at the .CDI start address in
32-byte blocks = 0x01 | addr(LE32) | 32 data | sum16(addr+data) | 0x06, ACK per block.
=> a plain 16-bit SUM checksum, NO signature: the bootloader accepts UNSIGNED firmware.

  Usage: make_spi.py <firmware.bin> [out_basename] [--model D878UV] [--hw V100] [--addr 0x08004000]
         make_spi.py --selftest     (the headers against the stock layout of both models; a truncated model must fail)

The model/hwvers MUST match what YOUR radio reports (read it: the 0x02 device-ID command, or copy
from your stock .spi). Defaults are the D878UV; set --model D868UV (etc.) for a 868.
MODELS: the AT-D878UV's stock .spi says `D878UV`, the AT-D878UVII Plus's says `D878UV2` (seven characters: the
seventh runs on into the two spaces after the model, so the field is 8 bytes; the .CDI name keeps the first six,
`D878UV_1G.bin`, in both). Both radios' bootloaders report `D878UV` / `V100` (the device ID carries six characters).
A model longer than its 8-byte field is refused, never cut short.
SAFETY: flashing replaces the stock app but does NOT wipe the codeplug/cal — it writes only the app
region (0x08004000+), NOT the NAND codeplug/cal (0x02F60000), which is preserved (verified R2/R3). The
bootloader (0x08000000-0x08003FFF) is never touched -> always recoverable by flashing a stock .spi.
"""
import sys, struct


def _field(mb, width):
    """The model as the stock .spi lays it out in a `width`-byte field: NUL-padded to the device ID's six characters, then
    spaces. A seventh or eighth character (the UVII Plus's `D878UV2`) takes the place of the first spaces."""
    return mb.ljust(6, b"\x00").ljust(width, b" ")


def headers(model, hw, addr, size):
    """(.spi, .CDI) bytes for an image of `size` bytes (a multiple of 32) loaded at `addr`."""
    mb = model.encode("ascii")
    if not 1 <= len(mb) <= 8:
        raise SystemExit("make_spi: --model %r does not fit the .spi's 8-byte model field" % model)
    h4 = hw.encode("ascii")
    if not 1 <= len(h4) <= 4:
        raise SystemExit("make_spi: --hw %r does not fit the 4-byte hwvers field" % hw)
    h4 = h4.ljust(4, b"\x00")

    spi  = bytearray(b"\x20\x00\x00\x00\x01\x00")     # [0:6]  magic
    spi += struct.pack("<I", size)                    # [6:10] filesize
    spi += b"\x00\x00\x00\x00"                         # [10:14]
    spi += _field(mb, 8) + h4                          # [14:22] model1 (6 + 2 spaces), [22:26] hwvers1
    spi += _field(mb, 16) + h4                         # [26:42] model2 (6 + 10 spaces), [42:46] hwvers2
    spi += b"    \x00"                                 # [46:51]
    if len(spi) != 51:                                 # real check, not assert (assert is stripped under python -O)
        raise SystemExit(f"make_spi: internal error — .spi header is {len(spi)} bytes, must be 51")

    cdi  = bytearray(mb.ljust(6, b"\x00")[:6] + b"_1G.bin\x00")   # [0:14] (six characters, as both stock .CDI files)
    cdi += b" " * 242                                  # [14:256]
    cdi += struct.pack("<I", addr)                     # [256:260] start address (LE; high byte must be 0x08)
    cdi += struct.pack("<I", size)                     # [260:264] filesize
    cdi += b"\x00\x00\x00\x00\x00\x00\x01\x00\x00\x00\x00\x00\x00\x00"   # [264:278]
    if len(cdi) != 278 or cdi[259] != 0x08:
        raise SystemExit("make_spi: internal error — .CDI is %d bytes / start address 0x%08x" % (len(cdi), addr))
    return bytes(spi), bytes(cdi)


def build(binpath, base, model, hw, addr):
    code = bytearray(open(binpath, "rb").read())
    if len(code) % 32:                       # bootloader writes whole 32-byte blocks
        code += b"\x00" * (32 - len(code) % 32)
    size = len(code)
    spi, cdi = headers(model, hw, addr, size)
    open(base + ".spi", "wb").write(spi)
    open(base + ".CDI", "wb").write(cdi)
    open(base + ".CDD", "wb").write(code)
    return size


# The stock headers, transcribed byte for byte from the vendor's V4.00 packages of both models (the size field written
# as SIZE). They are the independent half of the selftest: headers() must reproduce them, not its own construction.
STOCK_SPI = {
    "D878UV":  "200000000100" "SIZE" "00000000" "443837385556" "2020" "56313030"
               "443837385556" "20202020202020202020" "56313030" "2020202000",
    "D878UV2": "200000000100" "SIZE" "00000000" "443837385556" "3220" "56313030"
               "443837385556" "32202020202020202020" "56313030" "2020202000",
}
STOCK_CDI_HEAD = "443837385556" "5f31472e62696e00"     # "D878UV_1G.bin\0" — the same in both models' .CDI


def _truncating_headers(model, hw, addr, size):
    """FAULT (R-C3): the layout this tool had before — the model cut to six characters, so `D878UV2` came out `D878UV`."""
    return headers(model[:6], hw, addr, size)


def selftest():
    size, addr, fails = 0x0e3640, 0x08004000, []
    sz = struct.pack("<I", size).hex()
    for mk, fn in (("headers", headers), ("FAULT truncating", _truncating_headers)):
        bad = []
        for model, want in STOCK_SPI.items():
            spi, cdi = fn(model, "V100", addr, size)
            if spi.hex() != want.replace("SIZE", sz):
                bad.append("%s .spi differs from stock" % model)
            if (cdi[:14].hex() != STOCK_CDI_HEAD or cdi[14:256] != b" " * 242
                    or struct.unpack_from("<II", cdi, 256) != (addr, size)):
                bad.append("%s .CDI differs from stock" % model)
        if mk == "headers":
            fails += bad
        elif not bad:
            fails.append("the FAULT layout (model cut to 6) passed: the check cannot tell the models apart")
    for model, hw in (("D878UVIIPLUS", "V100"), ("D878UV", "V1000"), ("", "V100")):
        try:
            headers(model, hw, addr, size); fails.append("model %r / hw %r was accepted (must be refused)" % (model, hw))
        except SystemExit:
            pass
    for f in fails:
        print("make_spi selftest FAIL:", f)
    print("make_spi selftest: %s" % ("FAIL" if fails else
          "PASS (D878UV + D878UV2 headers = stock, a truncated model FAILS, oversize fields refused)"))
    return 1 if fails else 0


def main(argv):
    if "--selftest" in argv[1:]:
        return selftest()
    if len(argv) < 2:
        print(__doc__); return 2
    binpath = argv[1]
    base = None; model = "D878UV"; hw = "V100"; addr = 0x08004000
    rest = argv[2:]; i = 0
    while i < len(rest):
        a = rest[i]
        if   a == "--model": model = rest[i+1]; i += 2
        elif a == "--hw":    hw    = rest[i+1]; i += 2
        elif a == "--addr":  addr  = int(rest[i+1], 0); i += 2
        elif not a.startswith("--"): base = a; i += 1
        else: print("unknown arg:", a); return 2
    if base is None:
        base = binpath[:-4] if binpath.endswith(".bin") else binpath
    size = build(binpath, base, model, hw, addr)
    print("packaged %s -> %s.{spi,CDI,CDD}" % (binpath, base))
    print("  model=%s hwvers=%s start=0x%08x size=%d bytes (%d 32-byte blocks)" % (model, hw, addr, size, size // 32))
    print("  flash:  python3 flash_firmware.py %s.spi /dev/ttyACM0   (radio in PF3+PTT update mode)" % base)
    print("  NOTE: model/hwvers must match YOUR radio (read via the 0x02 device-ID cmd or your stock .spi).")
    return 0

if __name__ == "__main__":
    sys.exit(main(sys.argv))

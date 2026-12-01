#!/usr/bin/env python3
"""ppm2png — convert uirender's PPM screen dumps to PNG, with optional nearest-neighbour scaling.

WHY IT EXISTS. uirender.c emits PPM because a PPM writer is ten lines of C and a PNG writer is not.
This does the rest with the standard library only (zlib), so generating the README's screenshots
needs no image dependency on any machine.

SCALING IS NEAREST-NEIGHBOUR ON PURPOSE. The panel is 160x128 and its 5x7 font is legible only at
1:1; any smoothing would invent pixels the radio does not draw, which is precisely the drift these
renders exist to avoid. Integer scaling keeps every output pixel a copy of a real one.

Usage: ppm2png.py <in.ppm> <out.png> [scale]
"""
import sys, zlib, struct

def read_ppm(path):
    with open(path, "rb") as f:
        data = f.read()
    # header: P6 <ws> W <ws> H <ws> MAX <single ws> then binary
    fields, i = [], 2
    while len(fields) < 3:
        while i < len(data) and data[i:i+1].isspace(): i += 1
        if data[i:i+1] == b"#":
            while data[i:i+1] not in (b"\n", b""): i += 1
            continue
        j = i
        while j < len(data) and not data[j:j+1].isspace(): j += 1
        fields.append(int(data[i:j])); i = j
    i += 1                                   # exactly one whitespace byte after MAXVAL
    w, h, _ = fields
    px = data[i:i + w * h * 3]
    if len(px) != w * h * 3:
        raise SystemExit("%s: truncated (%d of %d bytes)" % (path, len(px), w * h * 3))
    return w, h, px

def write_png(path, w, h, px, scale=1):
    raw = bytearray()
    for y in range(h):
        row = px[y * w * 3:(y + 1) * w * 3]
        if scale > 1:
            row = b"".join(row[x*3:x*3+3] * scale for x in range(w))
        for _ in range(scale):
            raw.append(0)                    # filter type 0 (None) per scanline
            raw += row
    def chunk(tag, body):
        return (struct.pack(">I", len(body)) + tag + body
                + struct.pack(">I", zlib.crc32(tag + body) & 0xFFFFFFFF))
    out = b"\x89PNG\r\n\x1a\n"
    out += chunk(b"IHDR", struct.pack(">IIBBBBB", w * scale, h * scale, 8, 2, 0, 0, 0))
    out += chunk(b"IDAT", zlib.compress(bytes(raw), 9))
    out += chunk(b"IEND", b"")
    with open(path, "wb") as f:
        f.write(out)

if __name__ == "__main__":
    if len(sys.argv) < 3:
        raise SystemExit(__doc__.strip().splitlines()[-1])
    scale = int(sys.argv[3]) if len(sys.argv) > 3 else 1
    w, h, px = read_ppm(sys.argv[1])
    write_png(sys.argv[2], w, h, px, scale)
    print("%s -> %s (%dx%d, scale %d)" % (sys.argv[1], sys.argv[2], w, h, scale))

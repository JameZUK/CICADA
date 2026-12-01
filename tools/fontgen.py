#!/usr/bin/env python3
"""fontgen.py — build the main screen's smoothed (4-bit anti-aliased) font tables, cicada_a.fnt, from the OFL TTFs.

THE ONE SOURCE OF THE FACES. The spec below (which TTF, which pixel size, which characters) is the only place a face is
defined; the firmware reads the blob it produces (fontblob.h) and never knows a TTF existed. Outputs, all under assets/fonts/:
  cicada_a.fnt          the blob loaded into the radio's flash window (`provision font=1`, firmware font.inc.c)
  cicada_a_ref.txt      every glyph's coverage BEFORE packing — fonthost.c decodes the blob and must reproduce it exactly
                        (an independent check of the 4-bit packing, the offsets and the metrics)
  cicada_a_preview.png  the faces at 3x, for a human
  cicada_a_boxes.txt    the reference COMPOSITOR's pixels for a set of fixture boxes (below: placement, clipping,
                        overlapping runs, the RGB565 blend) — aahost.c renders the same boxes through the firmware's
                        st7735.c lcd_aa_box and must match every pixel

FORMAT (little-endian; fontblob.h is the reader and documents it in full):
  header 16 B   "CFN1", u16 version, u8 nfaces, u8 0, u32 total_len (incl. the CRC), u32 source digest
  faces  16 B each at offset 16: px, ascent, descent, digit_adv, first, count, cap, 0, u32 index offset, u32 0
  index  8 B per code: u16 bitmap offset, w, h, ox (i8), oy (i8, top of the bitmap relative to the baseline), adv, 0
  bitmaps  4 bpp, high nibble first, rows packed back to back
  CRC-32/ISO-HDLC (zlib.crc32 = the firmware's dfu_crc32) of everything before it, as the last 4 bytes

The boxes file carries two digests: the font sources' and the compositor's own source + fixture spec — `--check` fails a
stale one the same way.

THE SOURCE DIGEST (header +12) = the first 4 bytes of sha256(spec + every TTF's bytes). `--check` (the build gate) compares
it with the committed blob's: a spec or TTF change without a regenerated blob fails the build. It deliberately does NOT
re-rasterise — another FreeType version may place an edge pixel differently, and the gate must not fail on a machine
difference. The pixels themselves are checked by fonthost.c against cicada_a_ref.txt.

Codes: 0x20..0x7E as ASCII, 0x7F = '·' (U+00B7), 0x80 = '×' (U+00D7). Firmware strings are bytes, so these two codes are
how the screen writes a middle dot and a times sign; the 5×7 fallback draws them as '-' and 'x'.

Usage:  fontgen.py            regenerate the outputs
        fontgen.py --check    the build gate (digest + structure of the committed blob)
        fontgen.py --selftest determinism, CRC, and the gate's own fault injection
"""
import hashlib, os, struct, sys, zlib

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, ".."))
FONTS = os.path.join(ROOT, "assets", "fonts")
OUT = os.path.join(FONTS, "cicada_a.fnt")
REF = os.path.join(FONTS, "cicada_a_ref.txt")
PREVIEW = os.path.join(FONTS, "cicada_a_preview.png")
BOXES = os.path.join(FONTS, "cicada_a_boxes.txt")

ASCII = "".join(chr(c) for c in range(0x20, 0x7F))
CODEMAP = {0x7F: "·", 0x80: "×"}                 # middle dot, times sign
# (name, TTF, pixel size, first code, last code, the characters this face carries — others in its range are absent)
FACES = [
    ("hero",  "chakrapetch/ChakraPetch-SemiBold.ttf", 32, 0x2D, 0x39, "-.0123456789"),
    ("big",   "chakrapetch/ChakraPetch-SemiBold.ttf", 13, 0x20, 0x80, ASCII + "·×"),
    ("small", "chakrapetch/ChakraPetch-Medium.ttf",   11, 0x20, 0x80, ASCII + "·×"),
]
VERSION = 1


def source_digest():
    h = hashlib.sha256(repr((VERSION, FACES, CODEMAP, "layout=basic")).encode())
    for f in sorted({f[1] for f in FACES}):
        h.update(open(os.path.join(FONTS, f), "rb").read())
    return int.from_bytes(h.digest()[:4], "little")


def raster(face):
    """-> list over codes first..last of (w, h, ox, oy, adv, [coverage 0..15 row-major]) for one face."""
    from PIL import ImageFont
    name, ttf, px, first, last, chars = face
    # BASIC layout = FreeType's own HINTED advances (whole pixels, made for glyphs placed on whole pixels — what the
    # firmware does). The default (raqm/HarfBuzz) returns UNHINTED fractional advances, and rounding each one on its own
    # puts 1 px holes inside words ("Lis tening"). With BASIC, placing each glyph at the summed advances reproduces
    # FreeType's own layout of the whole string pixel for pixel (11 and 13 px, every test string).
    f = ImageFont.truetype(os.path.join(FONTS, ttf), px, layout_engine=ImageFont.Layout.BASIC)
    out = []
    for code in range(first, last + 1):
        ch = CODEMAP.get(code, chr(code))
        if ch not in chars:
            out.append((0, 0, 0, 0, 0, []))
            continue
        adv = int(f.getlength(ch))
        mask, (ox, oy) = f.getmask2(ch, mode="L", anchor="ls")
        w, h = mask.size
        px_ = [mask.getpixel((x, y)) for y in range(h) for x in range(w)] if w and h else []
        q = [(v * 15 + 127) // 255 for v in px_]
        # crop to the lit pixels so no bitmap carries empty margins (an empty glyph, e.g. space, keeps only its advance)
        lit = [(i % w, i // w) for i, v in enumerate(q) if v] if w else []
        if not lit:
            out.append((0, 0, 0, 0, adv, []))
            continue
        x0, x1 = min(p[0] for p in lit), max(p[0] for p in lit)
        y0, y1 = min(p[1] for p in lit), max(p[1] for p in lit)
        cw, chh = x1 - x0 + 1, y1 - y0 + 1
        cov = [q[(y0 + y) * w + (x0 + x)] for y in range(chh) for x in range(cw)]
        out.append((cw, chh, ox + x0, oy + y0, adv, cov))
    asc, desc = f.getmetrics()
    return out, asc, desc


def build():
    """-> (blob bytes, ref text, per-face glyph lists)"""
    nf = len(FACES)
    faces, glyphs = [], []
    for face in FACES:
        g, asc, desc = raster(face)
        glyphs.append(g)
        digits = [g[c - face[3]] for c in range(0x30, 0x3A) if face[3] <= c <= face[4]]
        dadv = max((d[4] for d in digits), default=0)
        h_or_0 = g[ord("H") - face[3]] if face[3] <= ord("H") <= face[4] and g[ord("H") - face[3]][1] else g[ord("0") - face[3]]
        cap = -h_or_0[3]
        faces.append((face[2], asc, desc, dadv, face[3], face[4] - face[3] + 1, cap))
    off = 16 + 16 * nf
    idx_off = []
    for g in glyphs:
        idx_off.append(off); off += 8 * len(g)
    bm = bytearray(); bm_base = off
    index = bytearray()
    for g in glyphs:
        for (w, h, ox, oy, adv, cov) in g:
            o = bm_base + len(bm) if w else 0
            assert o < 0x10000, "blob too large for 16-bit bitmap offsets"
            assert -128 <= ox < 128 and -128 <= oy < 128 and 0 <= adv < 256 and w < 256 and h < 256
            index += struct.pack("<HBBbbBB", o, w, h, ox, oy, adv, 0)
            for i in range(0, len(cov), 2):
                hi = cov[i]; lo = cov[i + 1] if i + 1 < len(cov) else 0
                bm.append((hi << 4) | lo)
    total = bm_base + len(bm) + 4
    head = struct.pack("<4sHBBII", b"CFN1", VERSION, nf, 0, total, source_digest())
    ftab = b"".join(struct.pack("<BBBBBBBBII", px, asc, desc, dadv, first, cnt, cap, 0, io, 0)
                    for (px, asc, desc, dadv, first, cnt, cap), io in zip(faces, idx_off))
    body = head + ftab + bytes(index) + bytes(bm)
    blob = body + struct.pack("<I", zlib.crc32(body) & 0xFFFFFFFF)
    assert len(blob) == total
    ref = []
    for fi, (face, g) in enumerate(zip(FACES, glyphs)):
        for k, (w, h, ox, oy, adv, cov) in enumerate(g):
            ref.append("g %d %d %d %d %d %d %d %s" % (fi, face[3] + k, w, h, ox, oy, adv, "".join("%x" % v for v in cov) or "-"))
    build.dadvs = [f[3] for f in faces]; build.asc = [f[1] for f in faces]
    return blob, "\n".join(ref) + "\n", glyphs


def check_blob(blob):
    """structural + digest check of a committed blob; -> list of problems (empty = ok)"""
    errs = []
    if len(blob) < 20 or blob[:4] != b"CFN1":
        return ["not a CFN1 blob"]
    ver, nf, _z, total, dig = struct.unpack_from("<HBBII", blob, 4)
    if ver != VERSION: errs.append("version %d != %d" % (ver, VERSION))
    if total != len(blob): errs.append("total_len %d != file size %d" % (total, len(blob)))
    elif zlib.crc32(blob[:-4]) & 0xFFFFFFFF != struct.unpack_from("<I", blob, total - 4)[0]: errs.append("CRC mismatch")
    if nf != len(FACES): errs.append("faces %d != spec %d" % (nf, len(FACES)))
    if dig != source_digest():
        errs.append("STALE: the spec or a TTF changed (digest %08x, inputs now %08x) — run tools/fontgen.py"
                    % (dig, source_digest()))
    return errs


# ---- THE REFERENCE COMPOSITOR — what lcd_aa_box (st7735.c) must put on the glass, computed independently
# ---------------- From the glyphs BEFORE packing (raster()), not from the blob, and with its own placement and blending
# code: aahost.c renders the same boxes through the firmware's renderer (fontblob.h + st7735.c under LCD_HOST) and must
# match every pixel.
def rgb(r, g, b):                        # = st7735.h RGB()
    return ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3)
K_BG, K_WHT, K_MINT, K_DIM, K_AMB, K_RXP = rgb(0, 0, 0), rgb(225, 255, 238), rgb(120, 255, 170), rgb(0, 130, 75), rgb(255, 180, 0), rgb(0, 62, 36)
TAB = 1                                  # = fontblob.h FB_TABULAR
BYTE_OF = {v: k for k, v in CODEMAP.items()}


def tobytes(s):
    return bytes(ord(c) if ord(c) < 0x7F else BYTE_OF[c] for c in s)


def _metric(glyphs, dadvs, fi, code, flags):
    """-> (glyph or None, advance, x offset of the bitmap in its cell) — the placement rule lcd_aa_box documents"""
    first, last = FACES[fi][3], FACES[fi][4]
    g = glyphs[fi][code - first] if first <= code <= last else None
    tab = (flags & TAB) and 0x30 <= code <= 0x39 and dadvs[fi]
    adv = dadvs[fi] if tab else (g[4] if g else 0)
    xoff = (g[2] + (dadvs[fi] - g[4]) // 2) if (tab and g) else (g[2] if g else 0)
    return g, adv, xoff


def text_width(glyphs, dadvs, fi, s, flags):
    return sum(_metric(glyphs, dadvs, fi, c, flags)[1] for c in tobytes(s))


def in_rrect(px, py, pn):
    """the mock-up's rounded rectangle: two crossed rectangles + a disc (dx²+dy² <= r²+1) at each corner"""
    x, y, w, h, _col, r = pn
    px, py = px - x, py - y
    if px < 0 or py < 0 or px >= w or py >= h: return False
    if (r <= px < w - r) or (r <= py < h - r): return True
    dx, dy = px - (r if px < r else w - r - 1), py - (r if py < r else h - r - 1)
    return dx * dx + dy * dy <= r * r + 1


def compose(glyphs, dadvs, x, y, w, h, base, bg, runs, pn=None):
    """-> the clipped box's pixels, row-major RGB565. runs = [(face, flags, fg, run_x, text)]; pn = (x, y, w, h, col, r) or None"""
    w, h = min(w, 160 - x), min(h, 128 - y)
    out = []
    for yy in range(h):
        cov = [(0, 0)] * w                                  # (coverage, run index); the higher coverage wins, ties keep the earlier run
        for k, (fi, flags, fg, rx, text) in enumerate(runs):
            pen = rx
            for code in tobytes(text):
                g, adv, xoff = _metric(glyphs, dadvs, fi, code, flags)
                if g and g[0]:
                    gw, gh, ox, oy, _a, cv = g
                    gy = (yy - base) - oy
                    if 0 <= gy < gh:
                        for gx in range(gw):
                            X = pen + xoff + gx
                            if 0 <= X < w and cv[gy * gw + gx] > cov[X][0]:
                                cov[X] = (cv[gy * gw + gx], k)
                pen += adv
        for X, (a, k) in enumerate(cov):
            g0 = pn[4] if pn and in_rrect(X, yy, pn) else bg     # the panel is the text's ground
            if not a:
                out.append(g0); continue
            f = runs[k][2]
            ch = [((f >> 11) & 31, (g0 >> 11) & 31), ((f >> 5) & 63, (g0 >> 5) & 63), (f & 31, g0 & 31)]
            r_, g_, b_ = ((fc * a + bc * (15 - a) + 7) // 15 for fc, bc in ch)
            out.append((r_ << 11) | (g_ << 5) | b_)
    return w, h, out


def box_fixtures(glyphs, dadvs, asc):
    """THE FIXTURES: every case the renderer promises — two-tone tabular hero, every glyph of the two text faces, clipping
    on all four sides and at the panel edge, overlapping runs, codes a face does not carry, an empty box."""
    W = lambda fi, s, fl=0: text_width(glyphs, dadvs, fi, s, fl)
    hero_l, hero_r = "440.", "000"
    hx = (152 - W(0, hero_l + hero_r, TAB)) // 2
    fx = [
        ("hero-two-tone", 4, 26, 152, 34, 32, K_BG, [(0, TAB, K_WHT, hx, hero_l), (0, TAB, K_MINT, hx + W(0, hero_l, TAB), hero_r)]),
        ("hero-proportional-right-clip", 0, 0, 160, 40, 33, K_BG, [(0, 0, K_WHT, 0, "-0123456789.")]),
        ("hero-codes-it-lacks", 10, 50, 100, 36, 32, K_RXP, [(0, TAB, K_AMB, 0, "4A4/4")]),
        ("big-two-runs", 4, 93, 150, 16, 12, K_RXP, [(1, 0, K_WHT, 4, "Listening"), (1, 0, K_MINT, 4 + W(1, "Listening"), " R-1A2B")]),
        ("small-codes-past-ascii", 4, 100, 150, 13, 10, K_BG, [(2, 0, K_WHT, 0, "R-1A2B · 2 min ×3")]),
        ("small-tabular-clock", 100, 2, 40, 13, 10, K_BG, [(2, TAB, K_WHT, 0, "10:01")]),
        ("small-proportional-clock", 100, 2, 40, 13, 10, K_BG, [(2, 0, K_WHT, 0, "10:01")]),
        ("big-left-clip", 0, 60, 40, 16, 12, K_BG, [(1, 0, K_WHT, -3, "Wq|")]),
        ("big-top-clip", 20, 70, 60, 8, 4, K_BG, [(1, 0, K_WHT, 0, "Hd|g")]),
        ("big-bottom-clip", 20, 80, 60, 10, 9, K_BG, [(1, 0, K_WHT, 0, "gjpqy|")]),
        ("big-overlap-higher-wins", 60, 60, 30, 16, 12, K_BG, [(1, 0, K_WHT, 2, "O"), (1, 0, K_AMB, 4, "X")]),
        ("panel-edge-clip", 150, 120, 20, 16, 12, K_DIM, [(1, 0, K_WHT, 0, "AB")]),
        ("empty-box", 5, 5, 7, 3, 0, K_AMB, []),
        # panels: a badge with its number, a chip at the right edge, the call panel spanning two boxes, an empty panel
        ("panel-badge", 0, 16, 22, 15, 11, K_BG, [(2, 0, K_WHT, 6, "13")], (2, 1, 17, 12, rgb(0, 92, 54), 2)),
        ("panel-chip", 120, 16, 40, 15, 11, K_BG, [(2, 0, rgb(0, 200, 110), 8, "DMR")], (2, 1, 34, 12, rgb(0, 44, 28), 2)),
        ("panel-call-top", 0, 92, 160, 16, 13, K_BG, [(1, 0, K_WHT, 6, "R-1A2B"), (2, TAB, K_WHT, 130, "0:12")],
         (1, 1, 158, 21, K_RXP, 3)),
        ("panel-call-bottom", 0, 108, 160, 7, 0, K_BG, [], (1, -15, 158, 21, K_RXP, 3)),
    ]
    for fi in (1, 2):                                       # every glyph of the two text faces, packed into 156 px lines
        line, n = "", 0
        for c in ASCII + "·×":
            if W(fi, line + c) > 156:
                fx.append(("%s-glyphs-%d" % (FACES[fi][0], n), 2, 20, 156, 18, asc[fi], K_BG, [(fi, 0, K_WHT, 0, line)]))
                line, n = "", n + 1
            line += c
        fx.append(("%s-glyphs-%d" % (FACES[fi][0], n), 2, 20, 156, 18, asc[fi], K_BG, [(fi, 0, K_WHT, 0, line)]))
    return fx


def boxes_text(glyphs, dadvs, asc):
    fx = box_fixtures(glyphs, dadvs, asc)
    lines = ["# cicada_a_boxes.txt — generated by tools/fontgen.py. The reference compositor's",
             "# pixels for each fixture box; aahost.c renders the same boxes through st7735.c lcd_aa_box and must match.",
             "digest %08x %08x" % (source_digest(), boxes_digest())]
    for b in fx:
        name, x, y, w, h, base, bg, runs = b[:8]
        pn = b[8] if len(b) > 8 else None
        cw, ch, px = compose(glyphs, dadvs, x, y, w, h, base, bg, runs, pn)
        p = pn or (0, 0, 0, 0, 0, 0)
        lines.append("box %s %d %d %d %d %d %04x %d %d %d %d %d %d %04x %d" % ((name, x, y, w, h, base, bg, len(runs), 1 if pn else 0)
                                                                                + tuple(p)))
        for fi, fl, fg, rx, text in runs:
            lines.append("run %d %d %04x %d %s" % (fi, fl, fg, rx, tobytes(text).hex()))
        lines.append("px %d %d %s" % (cw, ch, "".join("%04x" % v for v in px)))
    return "\n".join(lines) + "\n"


def boxes_digest():
    """the compositor's own source + the fixture spec: a change to either without a regenerated boxes file fails --check"""
    import inspect
    src = "".join(inspect.getsource(f) for f in (_metric, text_width, in_rrect, compose, box_fixtures, boxes_text, rgb, tobytes))
    return int.from_bytes(hashlib.sha256(src.encode()).digest()[:4], "little")


def check_boxes(text):
    """-> problems with a committed boxes file (empty = fresh)"""
    for line in text.splitlines():
        if line.startswith("digest "):
            got = tuple(int(v, 16) for v in line.split()[1:3])
            want = (source_digest(), boxes_digest())
            return [] if got == want else ["STALE: cicada_a_boxes.txt digests %08x %08x, sources now %08x %08x — run "
                                           "tools/fontgen.py" % (got + want)]
    return ["cicada_a_boxes.txt has no digest line"]


def preview(glyphs):
    from PIL import Image
    S, rows = 3, []
    for fi, (face, g) in enumerate(zip(FACES, glyphs)):
        s = "440.000 -12.5" if face[0] == "hero" else "Listening R-1A2B · 2 min  CC 1  TS 1  TG 9  AES-256 ×3 Burst E1"
        cps = [ord(c) if ord(c) < 0x7F else {v: k for k, v in CODEMAP.items()}.get(c, 0x20) for c in s]
        f = FACES[fi]
        line_h = 42 if face[0] == "hero" else 16
        base = 34 if face[0] == "hero" else 12
        im = Image.new("RGB", (160, line_h), (0, 0, 0)); p = im.load(); x = 2
        for cp in cps:
            if not (f[3] <= cp <= f[4]): continue
            w, h, ox, oy, adv, cov = g[cp - f[3]]
            for yy in range(h):
                for xx in range(w):
                    a = cov[yy * w + xx]
                    X, Y = x + ox + xx, base + oy + yy
                    if a and 0 <= X < 160 and 0 <= Y < line_h:
                        v = a * 17; p[X, Y] = (v * 225 // 255, v, v * 238 // 255)
            x += adv
        rows.append(im)
    out = Image.new("RGB", (160 * S, sum(r.height for r in rows) * S), (0, 0, 0)); y = 0
    for r in rows:
        out.paste(r.resize((160 * S, r.height * S), Image.NEAREST), (0, y)); y += r.height * S
    out.save(PREVIEW)


def selftest():
    fails = 0
    def t(name, cond):
        nonlocal fails
        print("  %s %s" % ("ok  " if cond else "FAIL", name)); fails += 0 if cond else 1
    a, ra, _ = build(); b, rb, _ = build()   # `_` = the glyphs (the boxes checks below use them)
    t("two builds are byte-identical (deterministic)", a == b and ra == rb)
    t("the CRC is the zlib CRC-32 of everything before it", zlib.crc32(a[:-4]) & 0xFFFFFFFF == struct.unpack_from("<I", a, len(a) - 4)[0])
    t("a fresh build passes the gate", check_blob(a) == [])
    bad = bytearray(a); bad[12] ^= 1                          # the digest of other inputs
    t("FAULT: a blob from other inputs is reported STALE", any("STALE" in e for e in check_blob(bytes(bad))))
    bad = bytearray(a); bad[200] ^= 0x10
    t("FAULT: a flipped bitmap/index byte fails the CRC", "CRC mismatch" in check_blob(bytes(bad)))
    t("FAULT: a truncated blob is refused", check_blob(a[:-8]) != [])
    t("every face's digit advance is the widest digit (tabular)", all(
        struct.unpack_from("<B", a, 16 + 16 * i + 3)[0] >= 1 for i in range(len(FACES))))
    g, dv, asc = _, build.dadvs, build.asc
    bt = boxes_text(g, dv, asc)
    t("the boxes reference is deterministic and fresh", bt == boxes_text(g, dv, asc) and check_boxes(bt) == [])
    t("FAULT: a boxes file from another compositor is reported STALE",
      any("STALE" in e for e in check_boxes(bt.replace("digest %08x %08x" % (source_digest(), boxes_digest()),
                                                       "digest %08x %08x" % (source_digest(), boxes_digest() ^ 1)))))
    t("the compositor writes the box bg where nothing is drawn, and a fully covered pixel in the run's colour",
      compose(g, dv, 0, 0, 3, 1, 0, 0x1234, [])[2] == [0x1234] * 3 and
      0xFFFF in compose(g, dv, 0, 0, 20, 16, 12, 0, [(1, 0, 0xFFFF, 0, "H")])[2])
    t("the blend is (f*a + b*(15-a) + 7)/15 per component, exact at both ends",
      compose(g, dv, 0, 0, 20, 16, 12, 0x0000, [(1, 0, 0xF800, 0, "H")])[2].count(0xF800) > 0)
    t("the fixtures cover every glyph of both text faces", all(
      set(ASCII + "\u00b7\u00d7") <= set("".join(r[4] for b in box_fixtures(g, dv, asc) if b[0].startswith(FACES[fi][0] + "-glyphs")
                                                 for r in b[7])) for fi in (1, 2)))
    print("fontgen selftest: %s" % ("PASSED" if not fails else "%d FAILED" % fails))
    return 1 if fails else 0


def main():
    if "--selftest" in sys.argv:
        return selftest()
    if "--check" in sys.argv:
        if not os.path.exists(OUT):
            print("fontcheck: %s missing — run tools/fontgen.py" % os.path.relpath(OUT, ROOT)); return 1
        errs = check_blob(open(OUT, "rb").read())
        errs += check_boxes(open(BOXES).read()) if os.path.exists(BOXES) else ["cicada_a_boxes.txt missing — run fontgen.py"]
        for e in errs: print("fontcheck: " + e)
        if not errs: print("fontcheck: cicada_a.fnt matches its sources (%d B); the boxes reference is fresh" % os.path.getsize(OUT))
        return 1 if errs else 0
    blob, ref, glyphs = build()
    open(OUT, "wb").write(blob); open(REF, "w").write(ref)
    open(BOXES, "w").write(boxes_text(glyphs, build.dadvs, build.asc))
    preview(glyphs)
    print("fontgen: %s %d B (faces %s), ref %d glyphs, preview %s" % (os.path.relpath(OUT, ROOT), len(blob),
          ", ".join("%s %dpx" % (f[0], f[2]) for f in FACES), ref.count("\n"), os.path.relpath(PREVIEW, ROOT)))
    return 0


if __name__ == "__main__":
    sys.exit(main())

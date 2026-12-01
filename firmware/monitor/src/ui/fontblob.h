/* fontblob.h — the reader of the main screen's smoothed font tables. Pure: no I/O, no libc, no RAM of its own.
 *
 * The tables are generated on the host by fontgen.py (the one place a face is defined) from the OFL TTFs in
 * assets/fonts/, and loaded into the radio's flash window by `provision font=1` (font.inc.c). The firmware draws from
 * them where they sit (memory-mapped flash) and never holds a copy in RAM.
 *
 * FORMAT (little-endian):
 *   [0..3]   "CFN1"            [4..5] version (FB_VERSION)   [6] nfaces   [7] 0
 *   [8..11]  total_len — every byte of the blob including the trailing CRC
 *   [12..15] source digest (fontgen's stale-blob gate; the firmware ignores it)
 *   faces at 16, FB_FACE_BYTES each: px, ascent, descent, digit_adv, first, count, cap, 0, u32 index offset, u32 0
 *   index at the face's offset, FB_GLYPH_BYTES per code first..first+count-1:
 *            u16 bitmap offset (from the blob start; 0 = no bitmap), w, h, ox (i8), oy (i8), adv, 0
 *            the bitmap's top-left sits at (pen + ox, baseline + oy); adv is a hinted whole-pixel advance
 *   bitmaps  4 bpp coverage (0 = background .. 15 = full), high nibble first, rows packed back to back (no row padding)
 *   last 4 B CRC-32/ISO-HDLC of everything before them (the firmware's dfu_crc32, zlib.crc32 on the host)
 *
 * The includer provides fb_crc32(const uint8_t *p, uint32_t n) — one CRC in the image, as nvstore.h does.
 * fb_check() validates everything a lookup will later trust (CRC, every face, every index entry, every bitmap's
 * extent), so a blob that passes cannot send a lookup out of bounds; a blob that fails is absent (the 5x7 fallback
 * draws), never a wrong glyph. The lookups below still range-check their own arguments. Checked by fonthost. */
#ifndef FONTBLOB_H
#define FONTBLOB_H
#include <stdint.h>

#define FB_VERSION      1u
#define FB_HDR_BYTES    16u
#define FB_FACE_BYTES   16u
#define FB_GLYPH_BYTES  8u
enum { FB_HERO = 0, FB_BIG = 1, FB_SMALL = 2, FB_NFACES = 3 };
/* the two codes past ASCII the screen writes (fontgen CODEMAP): a middle dot and a times sign */
#define FB_CH_DOT   0x7Fu
#define FB_CH_TIMES 0x80u

/* fb_check's verdicts — `font` prints the name, so a refusal says why the screen fell back */
enum { FB_OK = 0, FB_ERASED, FB_MAGIC, FB_VER, FB_LEN, FB_CRC, FB_FACES, FB_INDEX, FB_BITMAP, FB__N };

static inline uint32_t fb_u16(const uint8_t *p){ return (uint32_t)p[0] | ((uint32_t)p[1] << 8); }
static inline uint32_t fb_u32(const uint8_t *p){ return fb_u16(p) | (fb_u16(p + 2) << 16); }

/* FB_NO_CHECK: a unit that only draws from a blob the store has already checked (st7735.c) leaves out the checker,
 * its CRC hook and its names — the one checker lives with the store (font.inc.c), which latches the verdict. */
#ifndef FB_NO_CHECK
static const char *const FB_WHY[FB__N] = { "ok", "erased", "bad magic", "version", "length", "CRC", "faces", "index", "bitmap" };
static uint32_t fb_crc32(const uint8_t *p, uint32_t n);   /* the includer's */

/* the whole blob, or the reason it is refused. `room` = bytes that may be read at b (the flash window's size). */
static inline int fb_check(const uint8_t *b, uint32_t room){
    if(room < FB_HDR_BYTES + 4u) return FB_LEN;
    if(fb_u32(b) == 0xFFFFFFFFu) return FB_ERASED;
    if(!(b[0] == 'C' && b[1] == 'F' && b[2] == 'N' && b[3] == '1')) return FB_MAGIC;
    if(fb_u16(b + 4) != FB_VERSION) return FB_VER;
    const uint32_t n = fb_u32(b + 8), nf = b[6];
    if(n < FB_HDR_BYTES + 4u || n > room) return FB_LEN;
    if(fb_crc32(b, n - 4u) != fb_u32(b + n - 4u)) return FB_CRC;
    if(nf < FB_NFACES || FB_HDR_BYTES + nf * FB_FACE_BYTES > n - 4u) return FB_FACES;
    for(uint32_t f = 0; f < nf; f++){
        const uint8_t *fc = b + FB_HDR_BYTES + f * FB_FACE_BYTES;
        const uint32_t cnt = fc[5], io = fb_u32(fc + 8);
        if(!cnt || (uint32_t)fc[4] + cnt > 0x100u) return FB_FACES;
        if(io < FB_HDR_BYTES + nf * FB_FACE_BYTES || io + cnt * FB_GLYPH_BYTES > n - 4u) return FB_INDEX;
        for(uint32_t k = 0; k < cnt; k++){
            const uint8_t *g = b + io + k * FB_GLYPH_BYTES;
            const uint32_t bo = fb_u16(g), px = (uint32_t)g[2] * g[3];
            if(!px) continue;                                     /* no bitmap: an advance only (space) or absent */
            if(bo < io || bo + (px + 1u) / 2u > n - 4u) return FB_BITMAP;
        }
    }
    return FB_OK;
}
#endif /* FB_NO_CHECK */
/* the face record, or 0 */
static inline const uint8_t *fb_face(const uint8_t *b, unsigned face){
    return face < b[6] ? b + FB_HDR_BYTES + face * FB_FACE_BYTES : 0;
}
static inline unsigned fb_ascent(const uint8_t *fc){ return fc[1]; }
static inline unsigned fb_descent(const uint8_t *fc){ return fc[2]; }
static inline unsigned fb_digit_adv(const uint8_t *fc){ return fc[3]; }
static inline unsigned fb_cap(const uint8_t *fc){ return fc[6]; }
/* the glyph's index entry, or 0 = this face does not carry the code */
static inline const uint8_t *fb_glyph(const uint8_t *b, const uint8_t *fc, uint8_t ch){
    if(!fc || ch < fc[4] || (unsigned)ch >= (unsigned)fc[4] + fc[5]) return 0;
    return b + fb_u32(fc + 8) + (uint32_t)(ch - fc[4]) * FB_GLYPH_BYTES;
}
static inline unsigned fb_gw(const uint8_t *g){ return g[2]; }
static inline unsigned fb_gh(const uint8_t *g){ return g[3]; }
static inline int      fb_gox(const uint8_t *g){ return (int8_t)g[4]; }
static inline int      fb_goy(const uint8_t *g){ return (int8_t)g[5]; }
static inline unsigned fb_gadv(const uint8_t *g){ return g[6]; }
/* coverage 0..15 of bitmap pixel (x, y); 0 outside the bitmap */
static inline unsigned fb_px(const uint8_t *b, const uint8_t *g, unsigned x, unsigned y){
    const unsigned w = g[2], h = g[3];
    if(x >= w || y >= h || !fb_u16(g)) return 0;
    const uint32_t i = y * w + x;
    const uint8_t v = b[fb_u16(g) + i / 2u];
    return (i & 1u) ? (v & 0x0Fu) : (v >> 4);
}
/* FB_TABULAR: every digit takes the face's widest digit advance, its bitmap centred in that cell — a live number
 * (the frequency, the clock, a call timer) keeps its width as its digits change, so it never shifts sideways. */
#define FB_TABULAR 1u
static inline unsigned fb_adv(const uint8_t *fc, const uint8_t *g, uint8_t ch, unsigned flags){
    if((flags & FB_TABULAR) && ch >= '0' && ch <= '9' && fc[3]) return fc[3];
    return g ? g[6] : 0u;
}
/* the x offset at which a glyph's cell starts its bitmap: ox, or (tabular digit) centred in the digit cell */
static inline int fb_xoff(const uint8_t *fc, const uint8_t *g, uint8_t ch, unsigned flags){
    if((flags & FB_TABULAR) && ch >= '0' && ch <= '9' && fc[3]) return fb_gox(g) + ((int)fc[3] - (int)g[6]) / 2;
    return fb_gox(g);
}
/* the advance width of n bytes of s (n = 0xFFFF: to the NUL) */
static inline unsigned fb_width(const uint8_t *b, const uint8_t *fc, const char *s, unsigned n, unsigned flags){
    unsigned w = 0;
    for(unsigned i = 0; i < n && s[i]; i++) w += fb_adv(fc, fb_glyph(b, fc, (uint8_t)s[i]), (uint8_t)s[i], flags);
    return w;
}
#endif

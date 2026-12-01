/* fonthost.c — host proof of fontblob.h, the reader of the main screen's font tables.
 *
 * Two independent paths (R-P3). fontgen.py packs the glyphs and also writes cicada_a_ref.txt — every glyph's coverage
 * before packing. This test decodes the committed blob through fontblob.h and must reproduce that reference exactly:
 * the nibble order, the row packing, the index offsets and every metric are checked by a reader that shares no code
 * with the writer. It then proves every refusal fb_check promises (each one yields the 5x7 fallback, never a wrong
 * glyph) and the tabular-digit rule a live frequency depends on.
 * Mutants (Makefile FONT_MUTS, applied to a copy of fontblob.h with sed) must each make this test fail. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#ifndef FB_SRC
#define FB_SRC "fontblob.h"
#endif
#include FB_SRC

/* CRC-32/ISO-HDLC, the same algorithm as the firmware's dfu_crc32 and zlib.crc32 */
static uint32_t fb_crc32(const uint8_t *p, uint32_t n){
    uint32_t c = 0xFFFFFFFFu;
    for(uint32_t i = 0; i < n; i++){ c ^= p[i]; for(int k = 0; k < 8; k++) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u))); }
    return ~c;
}
static void put32(uint8_t *p, uint32_t v){ p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }
static void reseal(uint8_t *b, uint32_t n){ put32(b + n - 4u, fb_crc32(b, n - 4u)); }   /* a corruption the CRC cannot see */

static int g_fail = 0;
static void check(const char *name, int ok){ printf("  %s %s\n", ok ? "ok  " : "FAIL", name); if(!ok) g_fail++; }

static uint8_t *slurp(const char *path, uint32_t *n){
    FILE *f = fopen(path, "rb"); if(!f){ printf("fonthost: cannot open %s\n", path); exit(2); }
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *b = malloc((size_t)sz + 1u); if(fread(b, 1, (size_t)sz, f) != (size_t)sz){ exit(2); } fclose(f);
    b[sz] = 0; *n = (uint32_t)sz; return b;
}

int main(void){
    uint32_t n, rn;
    uint8_t *b = slurp("../../assets/fonts/cicada_a.fnt", &n);
    char *ref = (char *)slurp("../../assets/fonts/cicada_a_ref.txt", &rn);
    const uint32_t ROOM = 32768u;                                /* the flash window: reads stop there */
    uint8_t *w = malloc(ROOM); memset(w, 0xFF, ROOM); memcpy(w, b, n);

    printf("fonthost: %u B blob\n", (unsigned)n);
    check("the committed blob passes fb_check", fb_check(w, ROOM) == FB_OK);
    check("it carries the three faces the screen draws", w[6] >= FB_NFACES);

    /* every glyph decoded through fontblob.h == fontgen's coverage before packing */
    unsigned glyphs = 0, bad = 0;
    for(char *line = strtok(ref, "\n"); line; line = strtok(0, "\n")){
        unsigned fi, code, gw, gh, adv; int ox, oy; char hex[2048];
        if(sscanf(line, "g %u %u %u %u %d %d %u %2047s", &fi, &code, &gw, &gh, &ox, &oy, &adv, hex) != 8){ bad++; continue; }
        const uint8_t *fc = fb_face(w, fi), *g = fb_glyph(w, fc, (uint8_t)code);
        glyphs++;
        if(!g || fb_gw(g) != gw || fb_gh(g) != gh || fb_gadv(g) != adv || (gw && (fb_gox(g) != ox || fb_goy(g) != oy))){ bad++; continue; }
        for(unsigned i = 0; i < gw * gh; i++){
            char c = hex[i]; unsigned want = (unsigned)(c <= '9' ? c - '0' : c - 'a' + 10);
            if(fb_px(w, g, i % gw, i / gw) != want){ bad++; break; }
        }
    }
    printf("  (%u glyphs compared)\n", glyphs);
    check("every glyph's metrics and every coverage pixel equal fontgen's reference", glyphs > 200u && bad == 0u);

    /* a live number keeps its width: tabular digits */
    const uint8_t *hero = fb_face(w, FB_HERO), *small = fb_face(w, FB_SMALL);
    unsigned w1 = fb_width(w, hero, "111.111", 0xFFFF, FB_TABULAR), w8 = fb_width(w, hero, "888.888", 0xFFFF, FB_TABULAR);
    check("tabular: \"111.111\" and \"888.888\" are the same width on the hero face", w1 == w8 && w1 > 0u);
    unsigned c1 = fb_width(w, small, "10:01", 0xFFFF, FB_TABULAR), c8 = fb_width(w, small, "18:58", 0xFFFF, FB_TABULAR);
    check("tabular: a clock keeps its width on the small face", c1 == c8);
    { unsigned mx = 0; for(char d = '0'; d <= '9'; d++){ unsigned a = fb_gadv(fb_glyph(w, hero, (uint8_t)d)); if(a > mx) mx = a; }
      check("the face's digit advance is its widest digit", fb_digit_adv(hero) == mx); }
    check("the hero frequency fits the panel with margin (<= 152 px)", fb_width(w, hero, "440.000", 0xFFFF, FB_TABULAR) <= 152u);
    check("a code the face does not carry has no glyph", fb_glyph(w, hero, 'A') == 0 && fb_glyph(w, small, 0x81) == 0);

    /* every refusal fb_check promises — each one is the fallback, never a wrong glyph */
    uint8_t *m = malloc(ROOM);
#define MUT(stmt, want, name) do { memcpy(m, w, ROOM); stmt; check(name, fb_check(m, ROOM) == (want)); } while(0)
    MUT(memset(m, 0xFF, ROOM), FB_ERASED, "an erased window reads as ERASED");
    MUT(m[0] = 'X', FB_MAGIC, "a bad magic is refused");
    MUT(m[4] = 9, FB_VER, "another format version is refused");
    MUT(put32(m + 8, ROOM + 4u), FB_LEN, "a length past the window is refused (no read beyond it)");
    MUT(m[n / 2u] ^= 0x10u, FB_CRC, "one flipped byte fails the CRC");
    MUT((m[6] = 1, reseal(m, n)), FB_FACES, "too few faces (CRC resealed) is refused");
    MUT((put32(m + 16 + 8, n), reseal(m, n)), FB_INDEX, "an index past the blob (CRC resealed) is refused");
    { /* the first glyph with a bitmap on the small face: point its bitmap past the end */
      const uint8_t *fc = fb_face(w, FB_SMALL); uint32_t io = fb_u32(fc + 8), k = 0;
      while(k < fc[5] && (w[io + k * 8u + 2] == 0u || w[io + k * 8u + 3] == 0u)) k++;
      MUT((m[io + k * 8u] = (uint8_t)(n - 6u), m[io + k * 8u + 1] = (uint8_t)((n - 6u) >> 8), reseal(m, n)), FB_BITMAP,
          "a bitmap running past the blob (CRC resealed) is refused"); }
    MUT((void)0, FB_OK, "the control: an untouched copy still passes");
    check("a window smaller than the blob is refused", fb_check(w, n - 1u) == FB_LEN);

    printf("fonthost: %s\n", g_fail ? "FAILED" : "PASSED");
    return g_fail ? 1 : 0;
}

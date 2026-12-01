/* aahost.c — host proof of the main screen's smoothed text renderer, st7735.c lcd_aa_box.
 *
 * Two independent paths (R-P3). fontgen.py has its own compositor (placement, clipping, max-coverage, the RGB565 blend),
 * working from the glyphs before packing, and writes its pixels for a set of fixture boxes to cicada_a_boxes.txt. This
 * program runs the firmware's renderer — the real st7735.c, reading the committed blob through fontblob.h — against the
 * shared panel emulator (lcdemu.h) and must reproduce every pixel of every box. It also proves, from the emulator's own
 * command stream: one window per box, exactly w*h pixels (none outside, none short), nothing outside the box touched.
 * The fallback (no tables) is proven against the shipped 5x7 renderers it replaces: a fallback box must be pixel-identical
 * to lcd_text (and the hero face to lcd_text2x) at the same place.
 * Mutants (Makefile AA_MUTS, sed on a copy of st7735.c) must each make this test fail. */
#define _POSIX_C_SOURCE 200809L   /* strtok_r */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include "lcdemu.h"
#ifndef ST_SRC
#define ST_SRC "st7735.c"
#endif
#include ST_SRC

static int g_fail = 0;
static void check(const char *name, int ok){ printf("  %s %s\n", ok ? "ok  " : "FAIL", name); if(!ok) g_fail++; }

static uint8_t *slurp(const char *path, uint32_t *n){
    FILE *f = fopen(path, "rb"); if(!f){ printf("aahost: cannot open %s\n", path); exit(2); }
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *b = malloc((size_t)sz + 1u); if(fread(b, 1, (size_t)sz, f) != (size_t)sz) exit(2); fclose(f);
    b[sz] = 0; *n = (uint32_t)sz; return b;
}
static void fb_fill(uint16_t v){ for(int y = 0; y < FB_H; y++) for(int x = 0; x < FB_W; x++) g_fb[y][x] = v; }
#define SENTINEL 0x1234u

/* one box through the firmware renderer; returns 1 if the stream, the box and the outside are all as promised */
static int render_ok(const uint8_t *blob, int x, int y, int w, int h, int base, uint16_t bg, const lcd_panel *pn,
                     const lcd_run *r, unsigned nr, int cw, int ch, const uint16_t *want, unsigned *bad_px){
    fb_fill(SENTINEL); g_asserts = 0;
    const uint32_t win0 = g_lcd_win, px0 = g_lcd_px;
    lcd_aa_box(blob, (uint16_t)x, (uint16_t)y, (uint16_t)w, (uint16_t)h, base, bg, pn, r, nr);
    int ok = g_asserts == 0 && g_lcd_win - win0 == 1u && g_lcd_px - px0 == (uint32_t)(cw * ch)
          && w_cx == w_x0 && w_cy == w_y1 + 1;                       /* the stream ended exactly at the window's end */
    unsigned bad = 0;
    for(int yy = 0; yy < FB_H; yy++) for(int xx = 0; xx < FB_W; xx++){
        const int in = xx >= x && xx < x + cw && yy >= y && yy < y + ch;
        const uint16_t got = g_fb[yy][xx];
        if(in ? (want && got != want[(yy - y) * cw + (xx - x)]) : got != SENTINEL) bad++;
    }
    *bad_px = bad;
    return ok && !bad;
}

int main(void){
    uint32_t n, bn;
    uint8_t *b = slurp("../../assets/fonts/cicada_a.fnt", &n);
    char *bx = (char *)slurp("../../assets/fonts/cicada_a_boxes.txt", &bn);
    uint8_t *win = malloc(32768u); memset(win, 0xFF, 32768u); memcpy(win, b, n);   /* the flash window, as font.inc.c maps it */
    printf("aahost: %u B blob\n", (unsigned)n);

    /* ---- every fixture box == fontgen's compositor, pixel for pixel ---- */
    unsigned boxes = 0, bad_boxes = 0;
    char *save = 0;
    for(char *line = strtok_r(bx, "\n", &save); line; line = strtok_r(0, "\n", &save)){
        char name[64]; int x, y, w, h, base, nr, pf, ppx, ppy, ppw, pph, ppr; unsigned bg, pcol;
        if(strncmp(line, "box ", 4) != 0) continue;
        if(sscanf(line, "box %63s %d %d %d %d %d %x %d %d %d %d %d %d %x %d", name, &x, &y, &w, &h, &base, &bg, &nr,
                  &pf, &ppx, &ppy, &ppw, &pph, &pcol, &ppr) != 15 || nr < 0 || nr > 16){ bad_boxes++; continue; }
        const lcd_panel pnl = { (int16_t)ppx, (int16_t)ppy, (uint16_t)ppw, (uint16_t)pph, (uint16_t)pcol, (uint8_t)ppr };
        lcd_run r[16]; static char txt[16][256];
        int okp = 1;
        for(int k = 0; k < nr; k++){
            char *rl = strtok_r(0, "\n", &save); unsigned face, fl, fg; int rx; char hex[512];
            if(!rl || sscanf(rl, "run %u %u %x %d %511s", &face, &fl, &fg, &rx, hex) != 5){ okp = 0; break; }
            size_t L = strlen(hex) / 2u; if(L > 255u){ okp = 0; break; }
            for(size_t i = 0; i < L; i++){ unsigned v; sscanf(hex + 2 * i, "%2x", &v); txt[k][i] = (char)v; }
            txt[k][L] = 0;
            r[k] = (lcd_run){ txt[k], (int16_t)rx, (uint16_t)fg, (uint8_t)face, (uint8_t)fl };
        }
        char *pl = okp ? strtok_r(0, "\n", &save) : 0; int cw, ch, used = 0;
        if(!pl || sscanf(pl, "px %d %d %n", &cw, &ch, &used) != 2 || (int)strlen(pl + used) != cw * ch * 4){ bad_boxes++; printf("  FAIL %s: unparsable\n", name); continue; }
        uint16_t *want = malloc(sizeof(uint16_t) * (size_t)(cw * ch));
        for(int i = 0; i < cw * ch; i++){ unsigned v; sscanf(pl + used + 4 * i, "%4x", &v); want[i] = (uint16_t)v; }
        unsigned badpx = 0;
        boxes++;
        if(!render_ok(win, x, y, w, h, base, (uint16_t)bg, pf ? &pnl : 0, r, (unsigned)nr, cw, ch, want, &badpx)){
            bad_boxes++; printf("  FAIL box %s: %u px differ (asserts=%u)\n", name, badpx, g_asserts);
        }
        free(want);
    }
    printf("  (%u fixture boxes)\n", boxes);
    check("every fixture box equals fontgen's compositor, one window, exactly w*h pixels, nothing outside touched",
          boxes >= 20u && bad_boxes == 0u);
    {   /* the panel rule itself, at its corners: the mock-up's rrect(0,0,10,8,r=3) */
        const lcd_panel p = { 0, 0, 10, 8, 0, 3 };
        check("a rounded panel: corners cut, edges and centre inside, outside is outside",
              !lcd_in_rrect(0, 0, &p) && !lcd_in_rrect(9, 7, &p) && lcd_in_rrect(3, 0, &p) && lcd_in_rrect(0, 3, &p)
              && lcd_in_rrect(5, 4, &p) && lcd_in_rrect(1, 1, &p) && !lcd_in_rrect(10, 4, &p) && !lcd_in_rrect(-1, 4, &p)); }

    /* ---- the fallback: no tables = the 5x7 renderers this replaces, pixel for pixel ---- */
    const char *strs[] = { "Listening R-1A2B", "CC 1  TS 1  TG 9", "440.000", "abc xyz 0-9 []", "Burst E1 \x7f UHF \x80\x33" };
    const char *as57[] = { "Listening R-1A2B", "CC 1  TS 1  TG 9", "440.000", "abc xyz 0-9 []", "Burst E1 - UHF X3" };
    unsigned fb_bad = 0;
    for(unsigned i = 0; i < sizeof strs / sizeof *strs; i++){
        const int L = (int)strlen(strs[i]);
        static uint16_t ref[FB_H][FB_W];
        fb_fill(SENTINEL); lcd_text(4, 30, as57[i], 0xFFE0u, 0x0010u); memcpy(ref, g_fb, sizeof ref);
        lcd_run r = { strs[i], 0, 0xFFE0u, FB_BIG, 0 }; unsigned badpx = 0;
        if(!render_ok(0, 4, 30, 6 * L, 8, 7, 0x0010u, 0, &r, 1, 6 * L, 8, 0, &badpx) || memcmp(ref, g_fb, sizeof ref)) fb_bad++;
        if(lcd_aa_width(0, FB_SMALL, strs[i], FB_TABULAR) != 6u * (unsigned)L) fb_bad++;
    }
    check("fallback (no tables): a 1x box == lcd_text at the same place, '\\x7f'/'\\x80' drawn as '-'/'X', width 6/char", fb_bad == 0);
    {   static uint16_t ref[FB_H][FB_W]; unsigned badpx = 0;
        fb_fill(SENTINEL); lcd_text2x(10, 40, "440.000", 0xFFFFu, 0x0000u); memcpy(ref, g_fb, sizeof ref);
        lcd_run r = { "440.000", 0, 0xFFFFu, FB_HERO, FB_TABULAR };
        int ok = render_ok(0, 10, 40, 84, 16, 14, 0x0000u, 0, &r, 1, 84, 16, 0, &badpx) && !memcmp(ref, g_fb, sizeof ref);
        check("fallback hero: a 2x box == lcd_text2x, width 12/char", ok && lcd_aa_width(0, FB_HERO, "440.000", 0) == 84u); }

    /* ---- the measure is the blob's own (fb_width), tabular on the hero ---- */
    check("width with tables = fb_width (tabular hero: 111.111 == 888.888)",
          lcd_aa_width(win, FB_HERO, "111.111", FB_TABULAR) == lcd_aa_width(win, FB_HERO, "888.888", FB_TABULAR)
          && lcd_aa_width(win, FB_BIG, "Listening", 0) == fb_width(win, fb_face(win, FB_BIG), "Listening", 0xFFFFu, 0));

    /* ---- refusals: off the panel = nothing on the bus; more than 16 runs = nothing ---- */
    {   const uint32_t w0 = g_lcd_win; lcd_run r = { "A", 0, 0xFFFFu, FB_BIG, 0 };
        lcd_aa_box(win, 160, 0, 10, 10, 8, 0, 0, &r, 1); lcd_aa_box(win, 0, 128, 10, 10, 8, 0, 0, &r, 1);
        lcd_aa_box(win, 0, 0, 0, 10, 8, 0, 0, &r, 1); lcd_aa_box(win, 0, 0, 10, 10, 8, 0, 0, &r, 17);
        check("a box off the panel, of zero width, or with > 16 runs opens no window", g_lcd_win == w0); }

    printf("aahost: %s\n", g_fail ? "FAILED" : "PASSED");
    return g_fail ? 1 : 0;
}

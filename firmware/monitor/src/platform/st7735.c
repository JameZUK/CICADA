/* ST7735S 128x160 over bit-banged 8080 parallel bus. See st7735.h for the pinout.
 *
 * Callers: the GUI painters (ui.inc.c and the screens), on the UI thread; the console's `display` commands.
 * The bus is bit-banged, so a long draw holds the calling thread; painters must not run inside a radio loop
 * (R-U3). Port writes go through BSRR so a draw can never clobber the RF control pins sharing GPIOE/GPIOB. */
#include "st7735.h"
#define FB_NO_CHECK            /* this unit only draws; the store (font.inc.c) checks and latches the blob */
#include "fontblob.h"

/* ── Host-render seam (LCD_HOST) ──────────────────────────────────────────────────────────────────
 * Everything from here to gpio_out() is the 8080 bus. Under -DLCD_HOST it is replaced by two extern
 * hooks, so uirender.c can run the real drawing code (the real 5x7 font, the real lcd_text glyph
 * loop, the real lcd_fill_rect clipping) against a framebuffer instead of PE7..PE14.
 *
 * Why a seam and not a copy: the README shows pictures of the screens. A hand-drawn mockup, or a
 * renderer with its own copy of the font, is a second source of truth for what the radio looks like,
 * and can only drift. This is the same trick settings_store.inc.c uses (PREFS_BANK_PTR / PREFS_WRITE):
 * two named hooks, and the logic under test is the shipped logic.
 * The host consumes the ST7735 command stream (CASET/RASET/RAMWR), not pixels, so the emulation is
 * checked by construction: a wrong window or a short pixel run shows up as a misplaced glyph. */
#ifdef LCD_HOST
void lcd_host_cmd(uint8_t c);
void lcd_host_dat(uint8_t d);
#define cmd(c) lcd_host_cmd((uint8_t)(c))
#define dat(d) lcd_host_dat((uint8_t)(d))
#define px_begin() ((void)0)
#define px(d) lcd_host_dat((uint8_t)(d))
#else
#define REG(a) (*(volatile uint32_t*)(a))
#define RCU_APB2EN REG(0x40021018u)
#define GPIOB_CRL  REG(0x40010C00u)
#define GPIOB_CRH  REG(0x40010C04u)
#define GPIOB_BSRR REG(0x40010C10u)
#define GPIOB_BRR  REG(0x40010C14u)
#define GPIOE_CRL  REG(0x40011800u)
#define GPIOE_CRH  REG(0x40011804u)
#define GPIOE_BSRR REG(0x40011810u)

/* control lines on GPIOB */
#define DC  (1u<<10)   /* PB10 RS/DC: 0=cmd 1=data */
#define RST (1u<<11)   /* PB11 reset (active low)  */
#define CS  (1u<<12)   /* PB12 /CS                 */
#define WR  (1u<<13)   /* PB13 /WR (latch low->high)*/
#define BL  (1u<<0)    /* PB0  backlight            */
#define DATA_MASK 0x7F80u  /* PE7..PE14 */

static void dly(volatile uint32_t n){ while(n--) __asm__ volatile("nop"); }
static void dly_ms(uint32_t ms){ while(ms--) dly(15000u); }   /* ~120 MHz rough */

/* The data bus is driven through BSRR, atomically, and touches only PE7..PE14. Do not use a read-modify-write
 * of GPIOE_ODR: port E also carries PE3/PE4 (LED + receive gate), PE5 (PA enable) and PE6 (antenna switch),
 * driven from the RX service thread, which preempts the painting thread, so a pin set between the read and the
 * write would be silently put back. One BSRR store sets the 1 bits and resets the 0 bits of the byte in a
 * single bus cycle and cannot clobber any other pin. It is also one store instead of a load + a store. */
static void bus(uint8_t b){ GPIOE_BSRR = ((uint32_t)(uint8_t)~b << (7u + 16u)) | ((uint32_t)b << 7); }
static void wr8(uint8_t b){ bus(b); GPIOB_BRR=WR; __asm__ volatile("nop;nop"); GPIOB_BSRR=WR; }
static void cmd(uint8_t c){ GPIOB_BRR=DC;  wr8(c); }
static void dat(uint8_t d){ GPIOB_BSRR=DC; wr8(d); }
/* pixel stream: after RAMWR, DC stays high for the whole run; set it once, not per byte */
static void px_begin(void){ GPIOB_BSRR=DC; }
#define px(d) wr8((uint8_t)(d))

static void gpio_out(void){
    /* the CR words are shared (GPIOB: the AT1846S bus, I2C; GPIOE: PE1-PE6 incl. the PA enable):
     * one masked section, PRIMASK save/restore so it nests (mon.h mon_irq_save has the same form). */
    uint32_t pm; __asm__ volatile("mrs %0, primask\n\tcpsid i" : "=r"(pm) :: "memory");
    RCU_APB2EN |= (1u<<3)|(1u<<6)|1u;                          /* GPIOB, GPIOE, AFIO clocks */
    /* PB0,10,11,12,13 -> output PP 50MHz (nibble 0x3) */
    GPIOB_CRL = (GPIOB_CRL & ~0xFu) | 0x3u;                    /* PB0 */
    GPIOB_CRH = (GPIOB_CRH & ~0x00FFFF00u) | 0x00333300u;      /* PB10,11,12,13 */
    /* PE7 (CRL[31:28]) + PE8..PE14 (CRH) -> output PP */
    GPIOE_CRL = (GPIOE_CRL & ~0xF0000000u) | 0x30000000u;      /* PE7 */
    GPIOE_CRH = (GPIOE_CRH & ~0x0FFFFFFFu) | 0x03333333u;      /* PE8..PE14 */
    __asm__ volatile("msr primask, %0" :: "r"(pm) : "memory");
    GPIOB_BSRR = CS | WR | DC;                                 /* idle high */
}

#endif /* LCD_HOST */

/* Panel traffic counters. set_window() is the one chokepoint every pixel write passes, so these are exact:
 * pixels sent, windows opened, and whole-screen clears. Since boot: read twice and report the delta
 * (`display text` prints them) (R-M1). */
uint32_t g_lcd_px = 0, g_lcd_win = 0, g_lcd_full = 0;
static void set_window(uint16_t x, uint16_t y, uint16_t w, uint16_t h){
    g_lcd_px += (uint32_t)w * h; g_lcd_win++;
    cmd(0x2A); dat(0); dat((uint8_t)x); dat(0); dat((uint8_t)(x+w-1));
    cmd(0x2B); dat(0); dat((uint8_t)y); dat(0); dat((uint8_t)(y+h-1));
    cmd(0x2C);
}

void lcd_init(void){
#ifdef LCD_HOST
    lcd_fill(RGB(0,0,0));            /* the host framebuffer needs no panel bring-up */
}
#else
    gpio_out();
    GPIOB_BSRR = BL;                     /* backlight on */
    GPIOB_BRR  = CS;                     /* assert /CS for the whole session */
    GPIOB_BRR  = RST; dly_ms(20); GPIOB_BSRR = RST; dly_ms(120);   /* hardware reset */
    cmd(0x01); dly_ms(120);             /* SWRESET */
    cmd(0x11); dly_ms(120);             /* SLPOUT  */
    cmd(0x3A); dat(0x05);               /* COLMOD = RGB565 */
    cmd(0x36); dat(0xA8);               /* MADCTL = MV|MY|BGR -> landscape 160x128 (90 CCW; if upside-down use 0x68) */
    cmd(0x29);                          /* DISPON */
    lcd_fill(RGB(0,0,0));
}
#endif /* LCD_HOST */

void lcd_fill_rect(uint16_t x, uint16_t y, uint16_t w, uint16_t h, uint16_t color){
    if(x>=LCD_W||y>=LCD_H) return;
    if(x+w>LCD_W) w=LCD_W-x;
    if(y+h>LCD_H) h=LCD_H-y;
    set_window(x,y,w,h); px_begin();
    uint8_t hi=(uint8_t)(color>>8), lo=(uint8_t)color;
    for(uint32_t i=0;i<(uint32_t)w*h;i++){ px(hi); px(lo); }
}
void lcd_fill(uint16_t color){ g_lcd_full++; lcd_fill_rect(0,0,LCD_W,LCD_H,color); }

/* A streamed window: open it once, then push w*h pixels in row-major order. For a widget whose every pixel
 * is computed (the hop graph), this writes each pixel once at its final colour: no background-then-foreground
 * pass, so nothing on the glass goes dark and comes back (no flicker). The caller must push exactly w*h
 * pixels; the window is the panel's, and a short stream leaves it expecting more. */
void lcd_stream_begin(uint16_t x, uint16_t y, uint16_t w, uint16_t h){ set_window(x, y, w, h); px_begin(); }
void lcd_stream_px(uint16_t c){ px(c >> 8); px(c); }

/* The icon primitive. One window, one pixel stream, the same row-major order lcd_text uses, so a
 * sprite costs w*h pixel writes and nothing else. A sprite that would cross the panel edge is not clipped
 * but refused whole: half an icon is a wrong fact, and every caller places icons at fixed positions, so a
 * refusal is a layout bug that shows up as a missing icon in `make screens` rather than a cropped one. */
void lcd_sprite(uint16_t x, uint16_t y, uint8_t w, uint8_t h, const uint16_t *rows, uint16_t fg, uint16_t bg){
    if(!w || !h || w > 16u || h > 16u || x + w > LCD_W || y + h > LCD_H) return;
    set_window(x, y, w, h); px_begin();
    for(uint8_t r = 0; r < h; r++)
        for(uint8_t c = 0; c < w; c++){
            uint16_t v = ((rows[r] >> (w - 1u - c)) & 1u) ? fg : bg;
            px(v >> 8); px(v);
        }
}

/* Compact 5x7 font, ASCII 0x20..0x5F (space..'_'), 5 column-bytes each (bit0=top row). */
static const uint8_t font[][5] = {
 {0,0,0,0,0},{0,0,0x5F,0,0},{0,7,0,7,0},{0x14,0x7F,0x14,0x7F,0x14},{0x24,0x2A,0x7F,0x2A,0x12},
 {0x23,0x13,8,0x64,0x62},{0x36,0x49,0x55,0x22,0x50},{0,5,3,0,0},{0,0x1C,0x22,0x41,0},{0,0x41,0x22,0x1C,0},
 {0x14,8,0x3E,8,0x14},{8,8,0x3E,8,8},{0,0x50,0x30,0,0},{8,8,8,8,8},{0,0x60,0x60,0,0},{0x20,0x10,8,4,2},
 {0x3E,0x51,0x49,0x45,0x3E},{0,0x42,0x7F,0x40,0},{0x42,0x61,0x51,0x49,0x46},{0x21,0x41,0x45,0x4B,0x31},{0x18,0x14,0x12,0x7F,0x10},
 {0x27,0x45,0x45,0x45,0x39},{0x3C,0x4A,0x49,0x49,0x30},{1,0x71,9,5,3},{0x36,0x49,0x49,0x49,0x36},{6,0x49,0x49,0x29,0x1E},
 {0,0x36,0x36,0,0},{0,0x56,0x36,0,0},{8,0x14,0x22,0x41,0},{0x14,0x14,0x14,0x14,0x14},{0,0x41,0x22,0x14,8},
 {2,1,0x51,9,6},{0x32,0x49,0x79,0x41,0x3E},{0x7E,0x11,0x11,0x11,0x7E},{0x7F,0x49,0x49,0x49,0x36},{0x3E,0x41,0x41,0x41,0x22},
 {0x7F,0x41,0x41,0x22,0x1C},{0x7F,0x49,0x49,0x49,0x41},{0x7F,9,9,9,1},{0x3E,0x41,0x49,0x49,0x7A},{0x7F,8,8,8,0x7F},
 {0,0x41,0x7F,0x41,0},{0x20,0x40,0x41,0x3F,1},{0x7F,8,0x14,0x22,0x41},{0x7F,0x40,0x40,0x40,0x40},{0x7F,2,0x0C,2,0x7F},
 {0x7F,4,8,0x10,0x7F},{0x3E,0x41,0x41,0x41,0x3E},{0x7F,9,9,9,6},{0x3E,0x41,0x51,0x21,0x5E},{0x7F,9,0x19,0x29,0x46},
 {0x46,0x49,0x49,0x49,0x31},{1,1,0x7F,1,1},{0x3F,0x40,0x40,0x40,0x3F},{0x1F,0x20,0x40,0x20,0x1F},{0x3F,0x40,0x38,0x40,0x3F},
 {0x63,0x14,8,0x14,0x63},{7,8,0x70,8,7},{0x61,0x51,0x49,0x45,0x43},{0,0x7F,0x41,0x41,0},{2,4,8,0x10,0x20},
 {0,0x41,0x41,0x7F,0},{4,2,1,2,4},{0x40,0x40,0x40,0x40,0x40}
};
/* The font is uppercase-only, so lowercase is folded here, the one place every direct LCD text call passes
 * (the cell grid, ui_cell_set in ui.inc.c, folds case the same way). Without the fold a lowercase letter
 * would render as a space. */
static char lcd_glyph(char c)
{
    if(c >= 'a' && c <= 'z') return (char)(c - 32);
    return (c < 0x20 || c > 0x5F) ? 0x20 : c;
}
/* One window per run, not per character. A run of n glyphs that fits on the line goes out as a single 6n x 8
 * window streamed row by row: the same pixels in the same places, without 11 command bytes per glyph.
 * Line wrap: continue at x=0 on the next text line. */
void lcd_text(uint16_t x, uint16_t y, const char *s, uint16_t fg, uint16_t bg){
    while(*s){
        unsigned n = 0;
        while(s[n] && x + (n + 1u) * 6u <= LCD_W) n++;            /* the glyphs that fit from x */
        if(!n){ x = 0; y += 8; continue; }                          /* nothing fits: wrap */
        set_window(x, y, (uint16_t)(n * 6u), 8); px_begin();
        for(int row=0; row<8; row++){
            for(unsigned k=0; k<n; k++){
                const uint8_t *g=font[lcd_glyph(s[k])-0x20];
                for(int col=0; col<6; col++){
                    uint16_t v = (col<5 && (g[col]&(1<<row))) ? fg : bg;
                    px(v>>8); px(v);
                }
            }
        }
        s += n; x = (uint16_t)(x + n * 6u);                         /* a remainder wraps via !n above */
    }
}

/* 2x-scaled text (12x16 cell) for the big frequency readout. Each 5x7 glyph pixel -> a 2x2 block. */
void lcd_text2x(uint16_t x, uint16_t y, const char *s, uint16_t fg, uint16_t bg){
    for(; *s; s++){
        const uint8_t *g=font[lcd_glyph(*s)-0x20];
        set_window(x,y,12,16); px_begin();
        for(int oy=0; oy<16; oy++){
            int row = oy>>1;
            for(int ox=0; ox<12; ox++){
                int col = ox>>1;
                uint16_t v = (col<5 && (g[col]&(1<<row))) ? fg : bg;
                px(v>>8); px(v);
            }
        }
        x += 12; if(x+12u>LCD_W){ x=0; y+=16; }
    }
}

/* ── Smoothed text: one window per box, every pixel written once at its final colour ─────────────────────────────────────
 * lcd_aa_box draws a w x h box: its background plus any number of text runs (each its own colour, face and x), from the
 * 4-bit coverage tables fontgen.py makes (fontblob.h reads them). The box goes out as ONE window streamed row by row: for
 * every row a coverage buffer is built from every glyph of every run that crosses it, then each pixel is blended once
 * (`(f*a + b*(15-a) + 7)/15` per RGB565 component) and sent. Nothing is drawn twice, so a repaint cannot blink (the
 * flicker gate) whatever changed inside the box.
 * Where two runs' glyphs overlap, the higher coverage wins (the earlier run on a tie): the box is composited, not layered.
 * A glyph pixel outside the box is dropped (that is the box's clip); a box that runs off the panel is clipped to it.
 * A box may carry one rounded panel (lcd_panel): inside it the ground is the panel's colour, and text blends onto that,
 * so a badge, a chip or the call panel and the words on it are still one window, every pixel written once.
 * blob == 0 (no tables in flash, or a refused blob) = the 5x7 fallback through the same loop: the 5x7 font as coverage 0/15,
 * caps folded as lcd_text does, 2x for the hero face. Its glyph rows sit 7 (14) px above the baseline, so a fallback box
 * drawn at (x, y) with base 7 is pixel-identical to lcd_text at (x, y) — aahost.c proves exactly that.
 * The reference for the smoothed path is fontgen.py's own compositor (an independent implementation working from the
 * glyphs before packing); aahost.c renders its fixtures through this code under LCD_HOST and must match byte for byte. */
static uint16_t aa_blend(uint16_t f, uint16_t b, unsigned a){
    if(a >= 15u) return f;
    if(!a) return b;
    const unsigned r = ((f >> 11) * a + (b >> 11) * (15u - a) + 7u) / 15u;
    const unsigned g = (((f >> 5) & 63u) * a + ((b >> 5) & 63u) * (15u - a) + 7u) / 15u;
    const unsigned l = ((f & 31u) * a + (b & 31u) * (15u - a) + 7u) / 15u;
    return (uint16_t)((r << 11) | (g << 5) | l);
}
/* the 5x7 fallback's glyph for byte c: the two codes past ASCII as '-' and 'X', the rest folded as lcd_text */
static const uint8_t *aa_glyph57(uint8_t c){
    if(c == FB_CH_DOT) c = '-';
    else if(c == FB_CH_TIMES) c = 'X';
    return font[lcd_glyph((char)c) - 0x20];
}
static unsigned aa_scale(uint8_t face){ return face == FB_HERO ? 2u : 1u; }

/* one run's contribution to the coverage row `ry` (baseline-relative: 0 = the baseline row) */
static void aa_run_row(const uint8_t *blob, const lcd_run *r, unsigned k, int ry, uint8_t *cov, unsigned w){
    int pen = r->x;
    if(!blob){
        const unsigned s = aa_scale(r->face);
        const int gy = ry + 7 * (int)s;                           /* the glyph's top row is 7s above the baseline */
        for(const char *p = r->s; *p; p++, pen += 6 * (int)s){
            if(gy < 0 || gy >= 7 * (int)s) continue;
            const uint8_t *g = aa_glyph57((uint8_t)*p);
            for(unsigned gx = 0; gx < 5u * s; gx++){
                const int X = pen + (int)gx;
                if(X < 0 || X >= (int)w || !(g[gx / s] & (1u << (unsigned)(gy / (int)s)))) continue;
                if(15u > (cov[X] & 15u)) cov[X] = (uint8_t)(15u | (k << 4));
            }
        }
        return;
    }
    const uint8_t *fc = fb_face(blob, r->face);
    if(!fc) return;
    for(const char *p = r->s; *p; p++){
        const uint8_t ch = (uint8_t)*p, *g = fb_glyph(blob, fc, ch);
        if(g){
            const int gy = ry - fb_goy(g), x0 = pen + fb_xoff(fc, g, ch, r->flags);
            if(gy >= 0 && gy < (int)fb_gh(g))
                for(unsigned gx = 0; gx < fb_gw(g); gx++){
                    const int X = x0 + (int)gx;
                    if(X < 0 || X >= (int)w) continue;
                    const unsigned a = fb_px(blob, g, gx, (unsigned)gy);
                    if(a > (cov[X] & 15u)) cov[X] = (uint8_t)(a | (k << 4));
                }
        }
        pen += (int)fb_adv(fc, g, ch, r->flags);
    }
}

/* the mock-up's rounded rectangle: the two crossed rectangles, and a disc of radius r at each corner (dx²+dy² <= r²+1) */
int lcd_in_rrect(int x, int y, const lcd_panel *p){
    const int px = x - p->x, py = y - p->y, w = p->w, h = p->h, r = p->r;
    if(px < 0 || py < 0 || px >= w || py >= h) return 0;
    if((px >= r && px < w - r) || (py >= r && py < h - r)) return 1;
    const int dx = px - (px < r ? r : w - r - 1), dy = py - (py < r ? r : h - r - 1);
    return dx * dx + dy * dy <= r * r + 1;
}
void lcd_aa_box(const uint8_t *blob, uint16_t x, uint16_t y, uint16_t w, uint16_t h, int base, uint16_t bg,
                const lcd_panel *pn, const lcd_run *r, unsigned nr){
    if(x >= LCD_W || y >= LCD_H || !w || !h || nr > 16u) return;
    if(x + w > LCD_W) w = (uint16_t)(LCD_W - x);
    if(y + h > LCD_H) h = (uint16_t)(LCD_H - y);
    uint8_t cov[LCD_W];
    set_window(x, y, w, h); px_begin();
    for(unsigned yy = 0; yy < h; yy++){
        for(unsigned i = 0; i < w; i++) cov[i] = 0;
        for(unsigned k = 0; k < nr; k++) aa_run_row(blob, &r[k], k, (int)yy - base, cov, w);
        for(unsigned i = 0; i < w; i++){
            const unsigned a = cov[i] & 15u;
            const uint16_t b = (pn && lcd_in_rrect((int)i, (int)yy, pn)) ? pn->col : bg;   /* the panel is the text's ground */
            const uint16_t v = a ? aa_blend(r[cov[i] >> 4].fg, b, a) : b;
            px(v >> 8); px(v);
        }
    }
}
/* the advance width the box will give s on this face: the layout's measure, the same with or without tables */
unsigned lcd_aa_width(const uint8_t *blob, uint8_t face, const char *s, unsigned flags){
    if(!blob){ unsigned n = 0; while(s[n]) n++; return n * 6u * aa_scale(face); }
    const uint8_t *fc = fb_face(blob, face);
    return fc ? fb_width(blob, fc, s, 0xFFFFu, flags) : 0u;
}

/* Boot banner. Rows are reserved (non-overlapping) so main() can fill dynamic status in-place:
 *   y0-14  header bar          y18  subtitle          y38  RF chip status (main)
 *   y58    RF bring-up bisect (main)   y74  USB regs (main)   y92  console-lock status (main) */
#ifndef BUILD_VER
#define BUILD_VER "?"
#endif
#ifndef BUILD_DATE
#define BUILD_DATE "?"
#endif
/* The boot screen is ui.inc.c's scrolling boot console (ui_boot_begin() paints the banner, then each init
 * step is logged). Do not add a second boot-screen painter here: a non-static function is invisible to
 * -Wunused-function, and a stale one would wipe that log. */

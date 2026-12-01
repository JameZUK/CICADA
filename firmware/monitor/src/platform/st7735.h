/* ST7735S 128x160 RGB565 over the bit-banged 8080 parallel bus (the stock pinout):
 * data = PE7..PE14, RS/DC = PB10, RESET = PB11, /CS = PB12, /WR = PB13, backlight = PB0.
 * Minimal: init + solid fills + a tiny 5x7 text font, so the monitor shows a real boot
 * screen instead of a bare white backlight. */
#ifndef ST7735_H
#define ST7735_H
#include <stdint.h>

#define LCD_W 160u        /* landscape (radio orientation): 160 wide x 128 tall */
#define LCD_H 128u
/* RGB565 helpers */
/* panel takes RGB565 directly (confirmed from a hardware photo: yellow rendered yellow) */
#define RGB(r,g,b) (uint16_t)(((r&0xF8)<<8)|((g&0xFC)<<3)|((b)>>3))

void lcd_init(void);                                   /* GPIO + ST7735 init sequence + backlight on */
extern uint32_t g_lcd_px, g_lcd_win, g_lcd_full;   /* panel traffic since boot (st7735.c) */
void lcd_fill(uint16_t color);                         /* whole screen */
void lcd_fill_rect(uint16_t x, uint16_t y, uint16_t w, uint16_t h, uint16_t color);
void lcd_stream_begin(uint16_t x, uint16_t y, uint16_t w, uint16_t h);   /* window for w*h lcd_stream_px() */
void lcd_stream_px(uint16_t color);
void lcd_text(uint16_t x, uint16_t y, const char *s, uint16_t fg, uint16_t bg); /* 5x7 font, 6x8 cell */
void lcd_text2x(uint16_t x, uint16_t y, const char *s, uint16_t fg, uint16_t bg); /* 2x scaled: 12x16 cell */
/* a 1-bit sprite, w<=16 x h<=16: rows[r] bit (w-1-c) set = fg, clear = bg. Off-panel = drawn nothing. */
void lcd_sprite(uint16_t x, uint16_t y, uint8_t w, uint8_t h, const uint16_t *rows, uint16_t fg, uint16_t bg);
/* smoothed text (st7735.c lcd_aa_box): one text run of a box — its bytes, pen x relative to the box (may be negative,
 * then clipped), colour, face (fontblob.h FB_HERO/FB_BIG/FB_SMALL) and flags (FB_TABULAR). */
typedef struct { const char *s; int16_t x; uint16_t fg; uint8_t face; uint8_t flags; } lcd_run;
/* a rounded panel behind a box's text: x, y relative to the box (it may extend past it — a panel spanning two boxes is
 * the same rectangle given to both), its colour and corner radius. The mock-up's rrect: two crossed rectangles + 4 corner discs. */
typedef struct { int16_t x, y; uint16_t w, h; uint16_t col; uint8_t r; } lcd_panel;
int lcd_in_rrect(int x, int y, const lcd_panel *p);   /* is box pixel (x, y) inside the panel? */
/* A w x h box at (x, y): bg (+ the panel, if pn) + up to 16 runs, baseline `base` rows below the box top, every pixel written
 * once (one window). blob = the font tables (font.inc.c font_blob()), or 0 = the 5x7 fallback (2x for FB_HERO). */
void lcd_aa_box(const uint8_t *blob, uint16_t x, uint16_t y, uint16_t w, uint16_t h, int base, uint16_t bg,
                const lcd_panel *pn, const lcd_run *r, unsigned nr);
unsigned lcd_aa_width(const uint8_t *blob, uint8_t face, const char *s, unsigned flags);   /* the advance the box gives s */

#endif

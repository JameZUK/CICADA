/* splash.inc.c — the CICADA boot splash.
 *
 * What it is: a hexagonal badge containing a hop grid — time on X, channel on Y, one block per time slot — with one
 * block in amber: a hop that is not on the published set. It is literally a picture of what this firmware does.
 * Below it the CICADA wordmark, then a 16-cell strip. Interface: splash_draw(). It never waits on a device, so it does
 * not engage the boot-order rule (check_boot_order.py) the way an SCT or codec call would.
 *
 * The strip is not decoration: filled = 1, empty = 0, MSB first, 16 bits = 0x0CE5 = 3301 (Cicada 3301). If you
 * restyle it, preserve the bit pattern — splashhost.c asserts it.
 *
 * Port notes: the brand's driver-agnostic `cicada_splash.h` was used as a reference, not dropped in:
 *   - it declared `extern cicada_fill_rect` for the caller to supply; this calls lcd_fill_rect (st7735.h) directly,
 *     so there is no second implementation of a primitive this tree owns;
 *   - it used `#ifdef CICADA_SPLASH_IMPL` single-header packaging; this tree is one amalgamation translation unit,
 *     so this is a plain `.inc.c`;
 *   - its RGB565 literals go through the existing RGB() macro, verified identical: RGB(0x3D,0xFB,0xA4)=0x3FD4,
 *     RGB(0x1F,0x6B,0x45)=0x1B48, RGB(0x14,0x38,0x2A)=0x11C5, RGB(0xFF,0xB0,0x1F)=0xFD83;
 *   - its int16_t coords pass through lcd_fill_rect's uint16_t params: every coordinate here is a non-negative
 *     compile-time constant inside 160x128, and splashhost.c proves no draw leaves the panel, so the narrowing
 *     cannot wrap.
 * Note: that header also states the panel is SPI. It is not — this one is a bit-banged 8080 parallel bus
 * (st7735.h). The design still holds (axis-aligned rects, no framebuffer) but the cost model differs, so do not
 * carry SPI reasoning forward.
 *
 * Why no framebuffer: a full 160x128 RGB565 framebuffer is 40,960 B against the GD32's 96 KB SRAM, which already
 * carries the DMR stack. Every element here is an axis-aligned rect drawn straight to the panel. The wordmark
 * blitter run-lengths each 1bpp row, so a horizontal bar is one fill_rect instead of twelve. A 6x8 cell takes
 * ~24 us, i.e. ~0.5 us/px, so the full-screen clear dominates at ~10 ms and the whole splash lands near 15 ms.
 *
 * Palette: green carries 6 bits in RGB565 against 5 for red and blue, so a green-dominant palette resolves cleanly.
 * Warning: amber is mostly red — 32 levels only. Use it hard on/off, never faded or animated through intermediate
 * values, or it bands visibly. */

#define SPL_BG    RGB(0x00,0x00,0x00)
#define SPL_PHOS  RGB(0x3D,0xFB,0xA4)   /* 0x3FD4 phosphor green — primary */
#define SPL_DIM   RGB(0x1F,0x6B,0x45)   /* 0x1B48 dim green — secondary    */
#define SPL_RAIL  RGB(0x14,0x38,0x2A)   /* 0x11C5 channel rails            */
#define SPL_AMBER RGB(0xFF,0xB0,0x1F)   /* 0xFD83 covert hop — the only non-green element */

/* Hex badge. The diagonals run at exactly 2:1 — 2 px of x per 1 px of y — which is what makes the
 * staircase uniform and reads as intentional pixel art rather than a botched line. Moving a vertex
 * without preserving that ratio produces a lumpy edge. */
#define SPL_HEX_L    46
#define SPL_HEX_R   113
#define SPL_HEX_TOP   6
#define SPL_HEX_SH   23                 /* shoulders — verticals begin */
#define SPL_HEX_HIP  41                 /* hips — verticals end        */
#define SPL_HEX_BOT  58

#define SPL_GRID_X   56
#define SPL_GRID_Y   21
#define SPL_GRID_W   48
#define SPL_RAILS     6
#define SPL_ROW_PITCH 5
#define SPL_SLOTS     8
#define SPL_COL_PITCH 6
#define SPL_BLK_W     4
#define SPL_BLK_H     3
#define SPL_COVERT    5                 /* which slot is the amber hop */

#define SPL_WM_X     27
#define SPL_WM_Y     65
#define SPL_WM_W    105
#define SPL_WM_H     21
#define SPL_WM_STRIDE 14

#define SPL_STRIP_X  33
#define SPL_STRIP_Y  97
#define SPL_STRIP_PIT 6
#define SPL_STRIP_SZ  4
#define SPL_STRIP_BITS 0x0CE5u          /* = 3301 */

#define SPL_DESIG_X  29
#define SPL_DESIG_Y 107

/* Channel row per time slot, 0..4 top to bottom. Static art; wiring this to the live hopset would turn the badge
 * into a status widget. Keep any real period prime — that is the whole point of the name: 13/17-year broods emerge
 * on primes so predators cannot synchronise to them. */
static const uint8_t g_spl_hop[SPL_SLOTS] = { 2, 4, 0, 3, 1, 4, 2, 0 };

/* CICADA wordmark, 105x21, 1bpp row-major, MSB first, 14 B/row = 294 B. Stored 1bpp deliberately:
 * it is two colours, so RGB565 would cost 4,410 B for no gain. The letterforms are geometry on a
 * 5x7 cell grid with 3-unit strokes and chamfered corners — there is no font dependency anywhere in
 * the identity, and splashhost.c renders this table to ASCII so the shapes are checked, not assumed. */
static const uint8_t g_spl_wordmark[SPL_WM_H * SPL_WM_STRIDE] = {
    0x1F,0xFE,0x3F,0xFF,0x81,0xFF,0xE0,0x7F,0xC0,0xFF,0xF0,0x07,0xFC,0x00,
    0x1F,0xFE,0x3F,0xFF,0x81,0xFF,0xE0,0x7F,0xC0,0xFF,0xF0,0x07,0xFC,0x00,
    0x1F,0xFE,0x3F,0xFF,0x81,0xFF,0xE0,0x7F,0xC0,0xFF,0xF0,0x07,0xFC,0x00,
    0xE0,0x00,0x00,0xE0,0x0E,0x00,0x03,0x80,0x38,0xE0,0x0E,0x38,0x03,0x80,
    0xE0,0x00,0x00,0xE0,0x0E,0x00,0x03,0x80,0x38,0xE0,0x0E,0x38,0x03,0x80,
    0xE0,0x00,0x00,0xE0,0x0E,0x00,0x03,0x80,0x38,0xE0,0x0E,0x38,0x03,0x80,
    0xE0,0x00,0x00,0xE0,0x0E,0x00,0x03,0x80,0x38,0xE0,0x0E,0x38,0x03,0x80,
    0xE0,0x00,0x00,0xE0,0x0E,0x00,0x03,0x80,0x38,0xE0,0x0E,0x38,0x03,0x80,
    0xE0,0x00,0x00,0xE0,0x0E,0x00,0x03,0x80,0x38,0xE0,0x0E,0x38,0x03,0x80,
    0xE0,0x00,0x00,0xE0,0x0E,0x00,0x03,0xFF,0xF8,0xE0,0x0E,0x3F,0xFF,0x80,
    0xE0,0x00,0x00,0xE0,0x0E,0x00,0x03,0xFF,0xF8,0xE0,0x0E,0x3F,0xFF,0x80,
    0xE0,0x00,0x00,0xE0,0x0E,0x00,0x03,0xFF,0xF8,0xE0,0x0E,0x3F,0xFF,0x80,
    0xE0,0x00,0x00,0xE0,0x0E,0x00,0x03,0x80,0x38,0xE0,0x0E,0x38,0x03,0x80,
    0xE0,0x00,0x00,0xE0,0x0E,0x00,0x03,0x80,0x38,0xE0,0x0E,0x38,0x03,0x80,
    0xE0,0x00,0x00,0xE0,0x0E,0x00,0x03,0x80,0x38,0xE0,0x0E,0x38,0x03,0x80,
    0xE0,0x00,0x00,0xE0,0x0E,0x00,0x03,0x80,0x38,0xE0,0x0E,0x38,0x03,0x80,
    0xE0,0x00,0x00,0xE0,0x0E,0x00,0x03,0x80,0x38,0xE0,0x0E,0x38,0x03,0x80,
    0xE0,0x00,0x00,0xE0,0x0E,0x00,0x03,0x80,0x38,0xE0,0x0E,0x38,0x03,0x80,
    0x1F,0xFE,0x3F,0xFF,0x81,0xFF,0xE3,0x80,0x38,0xFF,0xF0,0x38,0x03,0x80,
    0x1F,0xFE,0x3F,0xFF,0x81,0xFF,0xE3,0x80,0x38,0xFF,0xF0,0x38,0x03,0x80,
    0x1F,0xFE,0x3F,0xFF,0x81,0xFF,0xE3,0x80,0x38,0xFF,0xF0,0x38,0x03,0x80,
};

/* Background, channel rails, hex outline.
 * Order matters: the rails go down before the hex. The bottom rail (y=46) has its endpoints exactly on the hex
 * diagonal — at y=46 the diagonal sits at x=56..57 and x=102..103, which is precisely where the 56..103 rail starts
 * and ends. Draw the hex first and the dark rail punches a visible 2 px notch through the bright outline on each
 * side. splashhost.c pins this. */
static void splash_frame(void)
{
    int y, d;
    lcd_fill_rect(0, 0, LCD_W, LCD_H, SPL_BG);

    for (y = 0; y < SPL_RAILS; y++)
        lcd_fill_rect(SPL_GRID_X, (uint16_t)(SPL_GRID_Y + y * SPL_ROW_PITCH),
                      SPL_GRID_W, 1, SPL_RAIL);

    for (y = SPL_HEX_TOP; y <= SPL_HEX_SH; y++) {           /* upper diagonals */
        d = (SPL_HEX_SH - y) * 2;
        lcd_fill_rect((uint16_t)(SPL_HEX_L + d),     (uint16_t)y, 2, 1, SPL_PHOS);
        lcd_fill_rect((uint16_t)(SPL_HEX_R - d - 1), (uint16_t)y, 2, 1, SPL_PHOS);
    }
    for (y = SPL_HEX_HIP; y <= SPL_HEX_BOT; y++) {          /* lower diagonals */
        d = (y - SPL_HEX_HIP) * 2;
        lcd_fill_rect((uint16_t)(SPL_HEX_L + d),     (uint16_t)y, 2, 1, SPL_PHOS);
        lcd_fill_rect((uint16_t)(SPL_HEX_R - d - 1), (uint16_t)y, 2, 1, SPL_PHOS);
    }
    d = SPL_HEX_HIP - SPL_HEX_SH + 1;                       /* the two verticals */
    lcd_fill_rect(SPL_HEX_L, SPL_HEX_SH, 1, (uint16_t)d, SPL_PHOS);
    lcd_fill_rect(SPL_HEX_R, SPL_HEX_SH, 1, (uint16_t)d, SPL_PHOS);
}

static void splash_hopset(void)          /* the green hops — every slot but the covert one */
{
    int i;
    for (i = 0; i < SPL_SLOTS; i++) {
        if (i == SPL_COVERT) continue;
        lcd_fill_rect((uint16_t)(SPL_GRID_X + 1 + i * SPL_COL_PITCH),
                      (uint16_t)(SPL_GRID_Y + 1 + g_spl_hop[i] * SPL_ROW_PITCH),
                      SPL_BLK_W, SPL_BLK_H, SPL_PHOS);
    }
}

/* Drawn last, on purpose. The amber block lands after everything else, so bus latency alone gives an "acquiring" beat
 * at boot — no animation code, no timer, no delay that could stall the boot path. Do not fold this into
 * splash_hopset(). */
static void splash_covert(void)
{
    lcd_fill_rect((uint16_t)(SPL_GRID_X + 1 + SPL_COVERT * SPL_COL_PITCH),
                  (uint16_t)(SPL_GRID_Y + 1 + g_spl_hop[SPL_COVERT] * SPL_ROW_PITCH),
                  SPL_BLK_W, SPL_BLK_H, SPL_AMBER);
}

/* Run-length each 1bpp row so a horizontal bar becomes one fill_rect rather than twelve. */
static void splash_wordmark(void)
{
    int row, col, run;
    for (row = 0; row < SPL_WM_H; row++) {
        const uint8_t *p = &g_spl_wordmark[row * SPL_WM_STRIDE];
        col = 0;
        while (col < SPL_WM_W) {
            if (!(p[col >> 3] & (0x80u >> (col & 7)))) { col++; continue; }
            run = 0;
            while (col + run < SPL_WM_W && (p[(col + run) >> 3] & (0x80u >> ((col + run) & 7)))) run++;
            lcd_fill_rect((uint16_t)(SPL_WM_X + col), (uint16_t)(SPL_WM_Y + row),
                          (uint16_t)run, 1, SPL_PHOS);
            col += run;
        }
    }
}

/* The 16-bit strip. A 1 is a filled 4x4 block; a 0 is a hollow 4x4 outline. */
static void splash_strip(void)
{
    int i;
    for (i = 0; i < 16; i++) {
        uint16_t x = (uint16_t)(SPL_STRIP_X + i * SPL_STRIP_PIT);
        if (SPL_STRIP_BITS & (0x8000u >> i)) {
            lcd_fill_rect(x, SPL_STRIP_Y, SPL_STRIP_SZ, SPL_STRIP_SZ, SPL_PHOS);
        } else {
            lcd_fill_rect(x,                        SPL_STRIP_Y,     4, 1, SPL_DIM);
            lcd_fill_rect(x,                        SPL_STRIP_Y + 3, 4, 1, SPL_DIM);
            lcd_fill_rect(x,                        SPL_STRIP_Y + 1, 1, 2, SPL_DIM);
            lcd_fill_rect((uint16_t)(x + 3),        SPL_STRIP_Y + 1, 1, 2, SPL_DIM);
        }
    }
}

/* The designator uses the existing 5x7 text routine rather than baking a second font in for one string. lcd_text
 * paints its own background, which is correct here because the plate is black. */
static void splash_designator(void)
{
    lcd_text(SPL_DESIG_X, SPL_DESIG_Y, "AT-D878 / AES-256", SPL_DIM, SPL_BG);
}

/* Claims the panel. This is a full-screen takeover, so the cell shadow in ui.inc.c is stale the moment it draws:
 * without ui_foreign() the next ui_flush() would repaint only its dirty cells and leave splash pixels stranded under
 * the live screen forever. check_panel_owner.py enforces this; the six leaf helpers are allow-listed against this one
 * claiming caller. */
static void splash_draw(void)
{
    ui_foreign();
    splash_frame();
    splash_hopset();
    splash_wordmark();
    splash_strip();
    splash_designator();
    splash_covert();          /* last — see the note on splash_covert() */
}

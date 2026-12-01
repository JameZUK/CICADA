/* splashhost — host self-check of splash.inc.c (the CICADA boot splash).
 *
 * Every failure mode here is silent on a radio: a coordinate one pixel out writes off-panel (lcd_fill_rect takes uint16_t,
 * so a negative would wrap to ~65535), a wrong draw order eats a notch out of the hex, and a mistyped byte in the wordmark
 * table produces letters nobody checked. So "zero out-of-bounds" is proven here against this port, not trusted from the
 * source the splash came from. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define LCD_W 160u
#define LCD_H 128u
#define RGB(r,g,b) (uint16_t)((((r)&0xF8)<<8)|(((g)&0xFC)<<3)|((b)>>3))

static uint16_t fb[LCD_H][LCD_W];
static unsigned g_calls, g_oob;
static unsigned g_order[LCD_H][LCD_W];      /* draw sequence number per pixel */

static void lcd_fill_rect(uint16_t x, uint16_t y, uint16_t w, uint16_t h, uint16_t c)
{
    g_calls++;
    if (x >= LCD_W || y >= LCD_H || (unsigned)x + w > LCD_W || (unsigned)y + h > LCD_H) {
        g_oob++;
        printf("  OOB call #%u: x=%u y=%u w=%u h=%u\n", g_calls, x, y, w, h);
        return;
    }
    for (uint16_t j = 0; j < h; j++)
        for (uint16_t i = 0; i < w; i++) { fb[y+j][x+i] = c; g_order[y+j][x+i] = g_calls; }
}
static char g_text[64]; static uint16_t g_text_x, g_text_y;
static void lcd_text(uint16_t x, uint16_t y, const char *s, uint16_t fg, uint16_t bg)
{ (void)fg; (void)bg; g_text_x=x; g_text_y=y; snprintf(g_text,sizeof g_text,"%s",s); g_calls++; }

/* ui.inc.c owns the cell shadow; a full-screen takeover must claim it or its pixels are stranded under the live screen.
 * A counting stub, so the claim is asserted here too, not just gated statically by check_panel_owner.py. */
static unsigned g_foreign;
static void ui_foreign(void) { g_foreign++; }

#include "splash.inc.c"

static int fails;
#define CK(c, ...) do{ if(!(c)){ printf("  FAIL %s:%d ",__func__,__LINE__); \
                                 printf(__VA_ARGS__); printf("\n"); fails++; } }while(0)

int main(void)
{
    memset(fb,0,sizeof fb); memset(g_order,0,sizeof g_order);
    splash_draw();

    printf("splashhost: %u fill_rect/text calls\n", g_calls);
    CK(g_oob == 0, "%u OUT-OF-BOUNDS draws — our lcd_fill_rect takes uint16_t, a negative wraps", g_oob);
    CK(g_foreign == 1, "splash_draw must claim the panel with ui_foreign() exactly once, got %u", g_foreign);

    /* 1. the hidden payload must still be 3301 */
    unsigned bits = 0;
    for (int i = 0; i < 16; i++) {
        int x = SPL_STRIP_X + i*SPL_STRIP_PIT, y = SPL_STRIP_Y;
        int filled = (fb[y+1][x+1] == SPL_PHOS);      /* interior pixel: set only for a full block */
        bits = (bits << 1) | (unsigned)filled;
    }
    CK(bits == 0x0CE5u, "strip reads 0x%04X, want 0x0CE5 (=3301)", bits);
    CK(bits == 3301u,   "strip decimal %u, want 3301", bits);

    /* 2. Draw order. At y=46 the bottom rail's endpoints sit exactly on the hex diagonal. If the hex were drawn first, the
     *    dark rail would overwrite it and leave a 2px notch. */
    CK(fb[46][56] == SPL_PHOS, "hex notched at left endpoint (y=46,x=56): got 0x%04X, want phosphor 0x%04X",
       fb[46][56], SPL_PHOS);
    CK(fb[46][103] == SPL_PHOS, "hex notched at right endpoint (y=46,x=103): got 0x%04X", fb[46][103]);
    CK(g_order[46][56] > g_order[46][60], "hex must be drawn AFTER the rail it crosses");

    /* 3. exactly ONE amber region, and it is the LAST thing drawn */
    unsigned amber = 0, amber_last = 0, max_order = 0;
    for (unsigned y = 0; y < LCD_H; y++) for (unsigned x = 0; x < LCD_W; x++) {
        if (g_order[y][x] > max_order) max_order = g_order[y][x];
        if (fb[y][x] == SPL_AMBER) { amber++; if (g_order[y][x] > amber_last) amber_last = g_order[y][x]; }
    }
    CK(amber == SPL_BLK_W*SPL_BLK_H, "amber pixels %u, want %u (exactly one block)", amber, SPL_BLK_W*SPL_BLK_H);
    /* Compare against g_calls, not max_order. lcd_text bumps the call counter but writes no pixels into g_order, so
     * max_order is blind to the designator — moving splash_covert() before splash_designator() would pass a max_order
     * check. */
    CK(amber_last == g_calls, "amber must be the LAST of all %u draws; its index is %u", g_calls, amber_last);
    (void)max_order;

    /* 4. the designator goes through the EXISTING text routine, at the documented spot */
    CK(strcmp(g_text,"AT-D878 / AES-256")==0, "designator text is '%s'", g_text);
    CK(g_text_x==SPL_DESIG_X && g_text_y==SPL_DESIG_Y, "designator at (%u,%u)", g_text_x, g_text_y);

    /* 5. hop blocks: 7 green + 1 amber = 8 slots, none outside the grid */
    unsigned green_blocks = 0;
    for (int i = 0; i < SPL_SLOTS; i++) {
        int x = SPL_GRID_X + 1 + i*SPL_COL_PITCH, y = SPL_GRID_Y + 1 + g_spl_hop[i]*SPL_ROW_PITCH;
        CK(x >= SPL_GRID_X && x + SPL_BLK_W <= SPL_GRID_X + SPL_GRID_W, "slot %d escapes the grid", i);
        if (fb[y][x] == SPL_PHOS) green_blocks++;
    }
    CK(green_blocks == SPL_SLOTS-1, "green hop blocks %u, want %u", green_blocks, SPL_SLOTS-1);

    /* 6. The wordmark is rendered, not trusted. Printed so the letterforms are read by a human once and pinned by the
     *    pixel-count assertion thereafter. */
    printf("\n  wordmark as drawn (%dx%d):\n", SPL_WM_W, SPL_WM_H);
    unsigned wm_px = 0;
    for (int r = 0; r < SPL_WM_H; r++) {
        printf("    ");
        for (int c = 0; c < SPL_WM_W; c++) {
            int on = (fb[SPL_WM_Y+r][SPL_WM_X+c] == SPL_PHOS);
            wm_px += (unsigned)on;
            putchar(on ? '#' : '.');
        }
        putchar('\n');
    }
    printf("  wordmark lit pixels: %u\n", wm_px);
    /* 855 is measured from this table, not chosen. Its job is to detect a change to the bitmap; the letterforms
     * themselves were read from the ASCII dump above (C-I-C-A-D-A). If this trips, look at the dump before adjusting
     * the number. */
    CK(wm_px == 855, "wordmark lit pixels %u, want 855 — the table changed", wm_px);

    if (fails) { printf("\nsplashhost: %d FAILED\n", fails); return 1; }
    printf("\nsplashhost: all checks passed\n");
    return 0;
}

/* lcdemu.h — the host panel emulator: the ST7735 command stream (CASET 0x2A / RASET 0x2B / RAMWR 0x2C) into a
 * framebuffer, for every host program that runs the real st7735.c under -DLCD_HOST (uirender.c, aahost.c).
 * One emulator (P1): a second copy would be a second opinion of what the panel does.
 * Include it once per program, before st7735.c (it defines lcd_host_cmd / lcd_host_dat, which st7735.c declares). */
#ifndef LCDEMU_H
#define LCDEMU_H
#include <stdint.h>
#include <string.h>

/* ── the panel emulator ─────────────────────────────────────────────────────────────────────────── */
#define FB_W 160
#define FB_H 128
static uint16_t g_fb[FB_H][FB_W];
static unsigned g_asserts;
/* Flicker, measured. A pixel flickers when a repaint moves it away from its value and back again (A -> B -> A): on the
 * glass it blinks, although the before and after frames are identical. While g_trk is set, every write that differs from
 * the snapshot marks the pixel; at trk_end() a marked pixel that ends equal to its snapshot is a transient. A painter that
 * writes each pixel once at its final colour scores 0; blank-then-redraw scores roughly the area it blanked. */
static uint16_t g_snap[FB_H][FB_W];
static uint8_t  g_dev[FB_H][FB_W];
static int      g_trk;

/* ST7735 address-window state, exactly as the controller keeps it */
static int w_x0, w_x1, w_y0, w_y1, w_cx, w_cy;
static int g_have_hi; static uint8_t g_hi;
static int g_state;                     /* 0=idle 1=CASET 2=RASET 3=RAMWR */
static uint8_t g_args[4]; static int g_narg;

void lcd_host_cmd(uint8_t c)
{
    g_narg = 0; g_have_hi = 0;
    switch (c) {
    case 0x2A: g_state = 1; break;                      /* column address set */
    case 0x2B: g_state = 2; break;                      /* row address set    */
    case 0x2C: g_state = 3; w_cx = w_x0; w_cy = w_y0; break;  /* memory write  */
    default:   g_state = 0; break;                      /* init commands: ignored */
    }
}

void lcd_host_dat(uint8_t d)
{
    if (g_state == 1 || g_state == 2) {                 /* 4 bytes: x0hi x0lo x1hi x1lo */
        if (g_narg < 4) g_args[g_narg++] = d;
        if (g_narg == 4) {
            int a = (g_args[0] << 8) | g_args[1], b = (g_args[2] << 8) | g_args[3];
            if (g_state == 1) { w_x0 = a; w_x1 = b; } else { w_y0 = a; w_y1 = b; }
            g_narg = 0;
        }
        return;
    }
    if (g_state != 3) return;
    if (!g_have_hi) { g_hi = d; g_have_hi = 1; return; }
    g_have_hi = 0;
    {   uint16_t px = (uint16_t)((g_hi << 8) | d);
        /* the emulator asserts rather than clipping: a pixel outside the addressed window means the firmware's own window
         * arithmetic is wrong, and silently absorbing it would make the renderer lie about what it is evidence for. */
        if (w_cx < 0 || w_cx >= FB_W || w_cy < 0 || w_cy >= FB_H ||
            w_cx < w_x0 || w_cx > w_x1 || w_cy < w_y0 || w_cy > w_y1) g_asserts++;
        else { if (g_trk && px != g_snap[w_cy][w_cx]) g_dev[w_cy][w_cx] = 1; g_fb[w_cy][w_cx] = px; }
        if (++w_cx > w_x1) { w_cx = w_x0; w_cy++; }     /* the controller's own wrap */
    }
}

#endif

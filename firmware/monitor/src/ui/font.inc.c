/* MON-TU-GUARD */
#ifndef MON_UNIT_DFU
#error "font.inc.c must be #included AFTER dfu.inc.c — fb_crc32 is dfu_crc32, the image's one CRC (mcuflash + io come earlier still)"
#endif
#define MON_UNIT_FONT 1
/* font.inc.c — amalgamation unit (not compiled separately): the main screen's font tables in the top of MCU flash.
 *
 * What it holds: cicada_a.fnt — the smoothed (4 bpp) faces the main screen draws (fontgen.py makes it from the OFL
 * TTFs, fontblob.h reads it, st7735.c lcd_aa_box draws from it). The firmware draws straight from the window
 * (memory-mapped flash) and never copies it to RAM. Interface: font_blob() for the painter, cmd_font for the console.
 *
 * Where: the linker's _font_base 0x080F8000, _font_size 32 KB = the last 8 x 4 KB sectors of bank 1. DFU staging is
 * 0x08080000 + at most DFU_MAXIMG 0x77000 = 0x080F7000, and `dfu recv` erases only the staged span, so a self-flash
 * never touches it. The linker reserves the window and this unit reads those symbols, never a copy; check_flash_map.py
 * rule 11 proves it is whole sectors, clear of the largest DFU staging span and inside the part.
 * Note: flashing the stock firmware (and possibly the serial bootloader — its erase extent is not known) wipes it: the
 * screen then draws the 5x7 fallback until `provision font=1` loads it again. Absent tables are a look, never a fault.
 *
 * The verdict is latched, never recomputed per frame: fb_check (CRC over the blob, every face, index and bitmap
 * extent) runs once, lazily, on the first font_blob() call (the painter, on the console thread) and again at
 * `font commit`. Writes (`font erase`, `font w`) set FONT_LOADING, so a half-written window is never drawn from.
 * Every command here and the painter run on the console thread, so a write and a draw never interleave.
 *
 * Writes go through the one internal-flash chokepoint (mcuflash.inc.c: ramfunc_flash_erase1 / ramfunc_flash_program,
 * IRQs off around each call, the app-base floor unchanged), and every address is checked against the window first: no
 * font command can reach anything outside 0x080F8000..0x080FFFFF. An erase stops interrupts for one sector at a time,
 * so it is refused while the PA is live or a call is up (the relay would lose its frames). */
#include "fontblob.h"

extern const uint8_t _font_base[], _font_size[];   /* gd32f303_app.ld — the one definition of the window (P1) */
#define FONT_BASE ((uint32_t)_font_base)            /* 0x080F8000 */
#define FONT_SIZE ((uint32_t)_font_size)            /* 32 KB = 8 bank-1 sectors */
#define FONT_SECT 0x1000u          /* the bank-1 erase unit (4 KB — a 2 KB step would erase each sector twice) */
#define FONT_W_MAX 40u             /* `font w` carries <= 40 B (80 hex digits): the line stays inside the console's 95 */
enum { FONT_UNCHECKED = 0xFFu, FONT_LOADING = 0xFEu };
static uint8_t g_font_st = FONT_UNCHECKED;     /* FONT_UNCHECKED, FONT_LOADING, or fb_check's verdict (FB_OK..) */

static uint32_t fb_crc32(const uint8_t *p, uint32_t n){ return dfu_crc32(p, n); }   /* fontblob.h's: the image's one CRC */
static int radio_rx_call_active(void);   /* fwd: mode_dmr.inc.c (included later) */

/* the one reader the painter uses: the blob, or 0 = draw the 5x7 fallback */
static const uint8_t *font_blob(void){
    if(g_font_st == FONT_UNCHECKED) g_font_st = (uint8_t)fb_check((const uint8_t *)FONT_BASE, FONT_SIZE);
    return g_font_st == FB_OK ? (const uint8_t *)FONT_BASE : 0;
}
static const char *font_why(void){
    return g_font_st == FONT_LOADING ? "loading (written since the last commit)" :
           g_font_st == FONT_UNCHECKED ? "not checked yet" : g_font_st < FB__N ? FB_WHY[g_font_st] : "?";
}
static int font_busy_refused(void){
    if(tick_pause_refused()) return 1;                       /* the PA is live */
    if(g_tx_active || radio_rx_call_active()){ puts_("refused: a call is up — an IRQ-off flash erase/program drops its frames.\n"); return 1; }
    return 0;
}
static void font_status(void){
    const uint8_t *b = font_blob(), *w = (const uint8_t *)FONT_BASE;
    puts_("font: "); puts_(b ? "OK" : "ABSENT"); puts_(" ("); puts_(font_why()); puts_(") window "); puthex32(FONT_BASE);
    puts_(" +"); puthex32(FONT_SIZE);
    if(b){
        const uint32_t n = fb_u32(b + 8);
        puts_(" len="); putdec(n); puts_(" crc="); puthex32(fb_u32(b + n - 4u)); puts_(" faces");
        for(unsigned f = 0; f < b[6] && f < 4u; f++){ puts_(f ? "/" : " "); putdec(fb_face(b, f)[0]); }
        puts_("px\n");
    } else {
        puts_(fb_u32(w) == 0xFFFFFFFFu ? " (blank)" : "");
        puts_("\n  the main screen draws the 5x7 fallback; load: benchctl run provision font=1\n");
    }
}

static void cmd_font(int argc, char *argv[]){
    if(argc < 2){ font_status(); return; }
    if(streq(argv[1], "erase")){
        if(font_busy_refused()) return;
        g_font_st = FONT_LOADING;
        for(uint32_t a = FONT_BASE; a < FONT_BASE + FONT_SIZE; a += FONT_SECT){
            wdt_kick_now();
            { uint32_t ipm = mon_irq_save(); ramfunc_flash_erase1(a); mon_irq_restore(ipm); }
        }
        uint32_t bad = 0;
        for(uint32_t a = FONT_BASE; a < FONT_BASE + FONT_SIZE; a += 4u) if(*(const volatile uint32_t *)a != 0xFFFFFFFFu) bad++;
        puts_(bad ? "font erase: FAILED — words not blank=" : "font erase: OK — 8 sectors blank (verified)");
        if(bad) putdec(bad);
        putc_('\n');
        return;
    }
    if(streq(argv[1], "w")){                                   /* font w <offset hex> <data hex, <= 80 digits> */
        int ok = 1; uint8_t buf[FONT_W_MAX];
        if(argc != 4){ puts_("usage: font w <offset, hex> <hex bytes, a multiple of 4, <= 40>\n"); return; }
        const uint32_t off = parse_num(argv[2], &ok);
        const int n = parse_hexbuf(argv[3], buf, (int)FONT_W_MAX);
        if(!ok || n <= 0 || (n & 3) || (off & 3u) || off >= FONT_SIZE || (uint32_t)n > FONT_SIZE - off){
            puts_("font w: refused — the offset and length must be 4-aligned and inside the 32 KB window, data hex <= 40 B\n");
            return;
        }
        for(int i = 0; i < n; i += 4)
            if(*(const volatile uint32_t *)(FONT_BASE + off + (uint32_t)i) != 0xFFFFFFFFu){
                puts_("font w: refused — the target is not erased (`font erase` first)\n"); return;
            }
        if(font_busy_refused()) return;
        g_font_st = FONT_LOADING;
        uint32_t word[FONT_W_MAX / 4u];
        for(int i = 0; i < n / 4; i++)
            word[i] = (uint32_t)buf[4*i] | ((uint32_t)buf[4*i+1] << 8) | ((uint32_t)buf[4*i+2] << 16) | ((uint32_t)buf[4*i+3] << 24);
        { uint32_t ipm = mon_irq_save(); ramfunc_flash_program(FONT_BASE + off, word, n / 4); mon_irq_restore(ipm); }
        for(int i = 0; i < n / 4; i++)
            if(*(const volatile uint32_t *)(FONT_BASE + off + 4u * (uint32_t)i) != word[i]){
                puts_("font w: FAILED — read-back differs at +"); puthex32(off + 4u * (uint32_t)i); putc_('\n'); return;
            }
        puts_("font w: OK +"); puthex32(off); puts_(" n="); putdec((uint32_t)n); putc_('\n');
        return;
    }
    if(streq(argv[1], "commit")){
        g_font_st = (uint8_t)fb_check((const uint8_t *)FONT_BASE, FONT_SIZE);
        puts_("font commit: "); puts_(g_font_st == FB_OK ? "OK — " : "REFUSED — "); puts_(font_why()); putc_('\n');
        font_status();
        return;
    }
    puts_("usage: font | font erase | font w <off> <hex> | font commit\n");
}

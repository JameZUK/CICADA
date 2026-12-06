/* ui.inc.c — the display, and the only thing that draws on it.
 *
 * This module owns the panel: nothing else calls lcd_* directly; everything goes through ui_* (a full-screen view or
 * a tool that paints claims the panel first — ui_foreign / ui_borrow). With more than one drawer and no owner,
 * whoever scribbled last would win and the dashboard would repaint over the rest. Painting happens on the UI thread
 * (t_ui); the radio loops never paint (R-U3), and the renderer only reads state the radio publishes (R-U2).
 *
 * Geometry: 160x128 landscape, 5x7 font in a 6x8 cell => a 26 x 16 character grid (the text of record). Designing
 * against that grid rather than pixels is what makes the layout stable and the updates cheap. The main screen and the
 * menu draw smoothed faces over it from the font tables (fontblob.h) when they are loaded.
 * Note: the 5x7 font is uppercase-only (ASCII 0x20..0x5F); the cell grid folds lowercase to uppercase.
 *
 * Why it is fast:
 *   1. A shadow grid + dirty cells. Measured cost per cell is ~96 byte-writes on the bit-banged bus ~= 24 us, so a
 *      full 416-cell repaint is ~10 ms but a typical 30-cell delta is ~0.7 ms. The panel is not the bottleneck;
 *      repainting unchanged pixels would be.
 *   2. The render never blocks on a slow source. Callers hand in a filled ui_state; anything expensive is sampled on
 *      its own cadence and cached. Rendering reads RAM.
 *
 * Separation of concerns: this file renders, it does not gather. It deliberately does not reach into g_cur_khz /
 * g_mode / the other globals — the caller (ui_tick.inc.c) fills a ui_state. That keeps it placeable early in the
 * amalgamation and testable by inspection (uirender.c renders the real painters on the host). */

#define UI_COLS 26u          /* 160 / 6 */
#define UI_ROWS 16u          /* 128 / 8 */
#define UI_CW   6u
#define UI_CH   8u

/* ---- palette: a green phosphor ramp, with alert colours reserved for danger only -------------
 * State is carried by brightness within the ramp; hue changes only for things that are unsafe or wrong (PA keyed, a
 * NAK, a VOID). If everything is coloured, nothing is. Two hues are for status icons only, by kind: teal = security
 * (encryption, hopping), blue = data activity (bursts, waiting for a reply). Values and labels stay in the green
 * ramp, red stays danger, amber stays warning. */
#include "ui_palette.h"   /* the colour indices — one source, shared with the host tests */
#include "fontblob.h"    /* the face names (FB_HERO/FB_BIG/FB_SMALL) + FB_TABULAR the main screen draws with */
static const uint8_t *font_blob(void);   /* font.inc.c (later in the amalgamation): the tables, or 0 = the 5x7 font */
/* Screen motion, the user's choice (Display > Screen FX). Motion is nearly free here — an unchanged frame costs no
 * panel writes, so a moving element is a handful of cells, not a repaint — but it is a taste call.
 *   OFF   nothing moves; every element repaints only when its value changes.
 *   LIVE  motion only where it carries information: the hop marker steps as the radio actually hops, and CLEAR /
 *         a hard fault blinks because it wants attention. The default.
 *   FULL  the above plus atmosphere — a blinking header cursor.
 * Note: nothing here may gate a fact. A blink changes how a fact is drawn, never whether it is shown: at OFF the
 * user must still see CLEAR and the fault code, just not flashing. */
enum { UI_FX_OFF = 0, UI_FX_LIVE = 1, UI_FX_FULL = 2 };
static uint8_t g_ui_fx = UI_FX_LIVE;

static const uint16_t g_ui_pal[UI_NPAL] = {
    RGB(  0,  0,  0),   /* BG   black                                   */
    RGB(  0,110, 60),   /* DIM  labels, chrome                          */
    RGB(  0,180, 90),   /* MID  normal values                           */
    RGB(120,255,170),   /* HI   the value you are actually looking at   */
    RGB(255, 60, 40),   /* RED  DANGER: PA keyed, hard fault            */
    RGB(255,180,  0),   /* AMB  WARN: NAK, VOID, degraded               */
    RGB(220,255,235),   /* WHT  header text                             */
    RGB(  0,140, 80),   /* BAR  unlit bargraph track — readable on its own  */
    RGB(  0,255,130),   /* LIT  lit bargraph segment — bright against BAR   */
    RGB(  0, 70, 40),   /* HDR  header bar background                   */
    RGB( 73,214,200),   /* TEAL security icons (encryption, hopping) */
    RGB( 90,168,255),   /* BLUE data-activity icons (burst in/out, waiting) */
};

typedef struct { uint8_t ch; uint8_t attr; } ui_cell;   /* attr = fg<<4 | bg */
static ui_cell g_ui_want[UI_ROWS][UI_COLS];   /* what should be on screen */
static ui_cell g_ui_have[UI_ROWS][UI_COLS];   /* what is actually on it */
static uint8_t g_ui_dirty[UI_ROWS];           /* per-row "something changed" */
/* Reserved rows. A pixel widget owns its rows; if the grid also owned those cells it would paint background over the
 * widget on the next diff. The grid skips any reserved row entirely, so the two renderers cannot fight for the same
 * pixels. Boot reserves nothing (the console uses the whole screen). */
static uint16_t g_ui_reserved = 0;
static uint8_t g_ui_ready = 0;
static uint32_t g_ui_n_home = 0, g_ui_n_sb = 0, g_ui_n_inval = 0;   /* repaints since boot */

#define UI_ATTR(fg,bg) ((uint8_t)(((fg)<<4)|(bg)))

static void ui_cell_set(unsigned r, unsigned c, char ch, uint8_t fg, uint8_t bg){
    if(r>=UI_ROWS || c>=UI_COLS) return;
    if(ch < 0x20 || ch > 0x5F) ch = (char)(ch>='a'&&ch<='z' ? ch-32 : 0x20);  /* fold case; font is UC */
    ui_cell *w = &g_ui_want[r][c];
    uint8_t a = UI_ATTR(fg,bg);
    if(w->ch != (uint8_t)ch || w->attr != a){ w->ch=(uint8_t)ch; w->attr=a; g_ui_dirty[r]=1; }
}

static void ui_puts(unsigned r, unsigned c, const char *s, uint8_t fg, uint8_t bg){
    for(; *s && c < UI_COLS; s++, c++) ui_cell_set(r, c, *s, fg, bg);
}
/* right-align into [c0,c1) — for the [ OK ] tags and numeric columns */
static void ui_puts_r(unsigned r, unsigned c0, unsigned c1, const char *s, uint8_t fg, uint8_t bg){
    unsigned n=0; while(s[n]) n++;
    unsigned c = (c1 > n && c1-n > c0) ? c1-n : c0;
    ui_puts(r, c, s, fg, bg);
}
static void ui_row_fill(unsigned r, char ch, uint8_t fg, uint8_t bg){
    for(unsigned c=0;c<UI_COLS;c++) ui_cell_set(r,c,ch,fg,bg);
}

#include "ui_softkeys.h"   /* the soft-key bar — one implementation, shared with menurenderhost */
#include "chanrec.h"      /* cs_no_of_slot: a channel's number, the console's too */
#include "subaudio.h"     /* sa_label: the main screen's FM tones, in the menu's own words ("67.0", "D023N") */

/* ═══ The icon catalogue — each glyph (ui_sprites.h), its label, its normal colour, what it means ═══ */
#include "ui_sprites.h"
#include "txpower.h"    /* the TX power level names (PWR_NAME) for the home screen's power label */
#include "ui_status.h"   /* the status bar's decisions (pure; host-tested by uistatushost.c) */
typedef struct { const ui_sprite *s; const char *label; uint8_t col; const char *means; } ui_icon_def;
static const ui_icon_def g_ui_status_icons[] = {
    { &SPR_SYNC,    "SYNC", UI_HI,   "time synced to the net (amber + blinking when not)" },
    { &SPR_MASTER,  "MSTR", UI_HI,   "this radio is the net master (time + plan)" },
    { &SPR_LOCK,    "ENC",  UI_TEAL, "encryption on" },
    { &SPR_UNLOCK,  "CLR",  UI_AMB,  "encryption off: voice in the clear" },
    { &SPR_HOP,     "HOP",  UI_TEAL, "frequency hopping on (dim when off)" },
    { &SPR_GPS,     "GPS",  UI_HI,   "GPS fix (amber + blinking while searching)" },
    { &SPR_DATA_TX, "DTX",  UI_BLUE, "a control/data burst going out" },
    { &SPR_DATA_RX, "DRX",  UI_BLUE, "a control/data burst coming in" },
    { &SPR_WAIT,    "WAIT", UI_BLUE, "asked a paired radio, no reply yet" },
    { &SPR_BT,      "BT",   UI_BLUE, "Bluetooth headset connected (grey: on, nobody connected)" },
    { &SPR_FAULT,   "FLT",  UI_AMB,  "a fault since boot (System > Faults)" },
    { &SPR_TX,      "TX",   UI_RED,  "transmitting" },
};
static const ui_icon_def g_ui_group_icons[] = {
    /* the tree's order (menu.inc.c MI_MAIN): Quick, Channel, Security / Hopping, Audio, Display / Tools, Keys,
     * System. */
    { &SPR_CHANNEL, "QUICK", UI_HI, "1" }, { &SPR_CHANLIST, "CHAN", UI_HI, "2" }, { &SPR_SECURITY, "SEC", UI_HI, "3" },
    { &SPR_HOPPING, "HOP", UI_HI, "4" },   { &SPR_AUDIO, "AUDIO", UI_HI, "5" },   { &SPR_DISPLAY, "DISP", UI_HI, "6" },
    { &SPR_TOOLS, "TOOLS", UI_HI, "7" },   { &SPR_KEYFUNC, "KEYS", UI_HI, "8" },  { &SPR_SYSTEM, "SYS", UI_HI, "9" },
};
static void ui_icon(uint16_t x, uint16_t y, const ui_sprite *sp, uint8_t col){
    lcd_sprite(x, y, sp->w, sp->h, sp->r, g_ui_pal[col], g_ui_pal[UI_BG]);
}

/* The whole set on one screen — what `dash icons` shows on the radio and `make screens` renders as
 * icons.png, so the art is reviewed on the real panel and on the host from the same code. Raw pixels:
 * the caller has claimed the panel with ui_foreign(), so the cell grid repaints in full afterwards. */
static void ui_icon_sheet(void){
    lcd_fill(g_ui_pal[UI_BG]);
    lcd_fill_rect(0, 0, LCD_W, 10, g_ui_pal[UI_HDR]);
    lcd_text(2, 1, "CICADA ICONS", g_ui_pal[UI_WHT], g_ui_pal[UI_HDR]);
    for(unsigned i = 0; i < sizeof g_ui_status_icons / sizeof g_ui_status_icons[0]; i++){
        const ui_icon_def *d = &g_ui_status_icons[i];
        uint16_t x = (uint16_t)(2u + (i % 4u) * 40u), y = (uint16_t)(14u + (i / 4u) * 15u);
        ui_icon(x, y, d->s, d->col);
        lcd_text((uint16_t)(x + 14u), (uint16_t)(y + 2u), d->label, g_ui_pal[UI_MID], g_ui_pal[UI_BG]);
    }
    lcd_fill_rect(2, 60, LCD_W - 4u, 1, g_ui_pal[UI_DIM]);
    for(unsigned i = 0; i < sizeof g_ui_group_icons / sizeof g_ui_group_icons[0]; i++){
        const ui_icon_def *d = &g_ui_group_icons[i];
        uint16_t x = (uint16_t)(1u + (i % 5u) * 32u), y = (uint16_t)(64u + (i / 5u) * 30u);
        ui_icon((uint16_t)(x + 7u), y, d->s, d->col);
        unsigned n = 0; while(d->label[n]) n++;                     /* centred under its icon */
        lcd_text((uint16_t)(x + (32u - n * 6u) / 2u), (uint16_t)(y + 18u), d->label, g_ui_pal[UI_MID], g_ui_pal[UI_BG]);
    }
}

static void ui_clear(void){
    for(unsigned r=0;r<UI_ROWS;r++) ui_row_fill(r,' ',UI_MID,UI_BG);
}

/* ---- flush: only changed cells, batched into runs of identical attr ---------------------------
 * lcd_text() does one set_window per character either way, so batching saves the per-call overhead
 * and the loop, not the pixel pushes. The win that matters is skipping unchanged cells entirely. */
static void ui_flush(void){
    if(!g_ui_ready) return;
    char run[UI_COLS+1];
    for(unsigned r=0;r<UI_ROWS;r++){
        if(!g_ui_dirty[r]) continue;
        g_ui_dirty[r]=0;
        if(g_ui_reserved & (uint16_t)(1u<<r)) continue;   /* a pixel widget owns this row */
        unsigned c=0;
        while(c<UI_COLS){
            if(g_ui_want[r][c].ch==g_ui_have[r][c].ch && g_ui_want[r][c].attr==g_ui_have[r][c].attr){ c++; continue; }
            uint8_t a = g_ui_want[r][c].attr;
            unsigned n=0, c0=c;
            while(c<UI_COLS && g_ui_want[r][c].attr==a &&
                  !(g_ui_want[r][c].ch==g_ui_have[r][c].ch && g_ui_want[r][c].attr==g_ui_have[r][c].attr)){
                run[n++] = (char)g_ui_want[r][c].ch;
                g_ui_have[r][c] = g_ui_want[r][c];
                c++;
            }
            run[n]=0;
            lcd_text((uint16_t)(c0*UI_CW), (uint16_t)(r*UI_CH), run,
                     g_ui_pal[(a>>4)&0x0F], g_ui_pal[a&0x0F]);
        }
    }
}

/* ---- small formatters (freestanding: no libc) ------------------------------------------------ */
static char *ui_u32(char *p, uint32_t v){            /* -> one past the last digit */
    char t[12]; int n=0;
    if(!v) t[n++]='0';
    while(v){ t[n++]=(char)('0'+(v%10u)); v/=10u; }
    while(n) *p++ = t[--n];
    *p=0; return p;
}
static char *ui_pad(char *p, uint32_t v, unsigned width){   /* right-aligned, space-padded */
    char t[12]; int n=0;
    if(!v) t[n++]='0';
    while(v){ t[n++]=(char)('0'+(v%10u)); v/=10u; }
    for(unsigned k=(unsigned)n;k<width;k++) *p++=' ';
    while(n) *p++ = t[--n];
    *p=0; return p;
}

/* kHz -> "439.875", 3 dp, zero-padded. One definition, for the big frequency widget, `hw dump`'s freq line in
 * misc_cmds.inc.c and the menu's frequency rows. It lives here because ui.inc.c is the earliest of those units and
 * already owns ui_u32/ui_pad. */
static char *ui_khz(char *p, uint32_t khz){
    uint32_t f = khz % 1000u;
    p = ui_u32(p, khz / 1000u); *p++ = '.';
    *p++ = (char)('0' + (f / 100u));
    *p++ = (char)('0' + ((f / 10u) % 10u));
    *p++ = (char)('0' + (f % 10u));
    return p;
}

/* =============================== BOOT CONSOLE ==================================================
 * A scrolling init log with per-step timings. The timings are not decoration — audio_boot_seq takes ~5 s, and
 * per-step numbers make a regression in boot cost visible on every boot.
 *
 * Usage is two calls, so a step cannot silently forget to report:
 *     ui_boot_step("SCT RESET");      ... do the work ...      ui_boot_done(ok);
 * ui_boot_done stamps the elapsed ms and the [ OK ] / [FAIL] tag on the SAME line, then scrolls. */
#define UI_BOOT_TOP  2u          /* rows 0..1 are the banner */
static uint8_t  g_ui_boot_row = UI_BOOT_TOP;
static uint32_t g_ui_boot_t0  = 0;      /* DWT at the current step's start */
static uint32_t g_ui_boot_tot = 0;      /* accumulated ms */
static uint8_t  g_ui_boot_on  = 0;
/* The open step's row. ui_boot_step writes a label and leaves the row for ui_boot_done to finish, so anything that
 * writes between the two lands on top of the label. It is tracked rather than assumed because a scroll can move it —
 * see ui_boot_scroll. */
static uint8_t  g_ui_boot_step_row = UI_BOOT_TOP;
static uint8_t  g_ui_boot_open = 0;

/* ── Boot errors only ──────────────────────────────────────────────────────────────────────────
 * A clean boot has nothing worth remembering, and every non-error fact a full boot log would carry is live state the
 * About page reads directly — the baseband version, the clock source, the AT1846S id, the GPS and BT vectors, the
 * fault totals. Storing prose about them would be storing a stale copy of the truth (and ~400 B of .bss).
 *
 * What is kept, and why it is only 18 bytes: the `what` argument of every ui_boot_step/ui_boot_note call site is a
 * string literal, so it already lives in flash and a 4-byte pointer to it is the whole record. Note: the value
 * argument is not safe to store the same way — main.c passes `held`, a stack buffer — which is why this keeps
 * labels only and pushes the detail into the fault ring.
 *
 * The detail goes where failures already go: a failed step also raises fault_note(E_BOOT_STEP), so it lands in the
 * 16-deep fault ring with its uptime and radio state, appears in `fault`, and counts toward the About page's FAULTS
 * row — no parallel failure store (R-C2). This array is just the boot-time index into it.
 *
 * Limit: an error-only record cannot distinguish "the step passed" from "the step never ran". That class is covered
 * by check_rtc_wiring.py and check_unit_wiring.py, which fail the build when a boot call site disappears. */
/* devcheck.inc.c is included after this file (it must precede the device drivers, not the display), so the failure
 * chokepoint is reached by forward declaration. Not fault_note(E_BOOT_STEP, ...) directly: the E_* codes are an
 * enum in devcheck.inc.c, and raising one from here would need a second copy of 0x0801 in this file — two sources of
 * truth for a code, which check_fault_codes.py exists to stop. A named helper crosses the boundary instead. */
static void boot_step_failed(const char *what);

#define BOOT_ERR_MAX 3u
static const char *g_boot_err[BOOT_ERR_MAX];   /* 12 B — flash literals, never copies */
static uint8_t     g_boot_err_n;               /*  1 B — how many are held             */
static uint8_t     g_boot_err_tot;             /*  1 B — how many occurred, incl. overflow */
static const char *g_boot_step_label;          /*  4 B — the step ui_boot_done will complete */

/* ── The fault ring — storage here, writes in devcheck.inc.c ──────────────────────────────
 * The ring's storage lives beside the boot-error ring above because both are display-surfaced: the boot-error ring
 * is drawn by about_paint_bootlog(), the fault ring by about_paint_faultlog() (both below), and About's FAULTS row
 * (about.inc.c) reads the totals. ui.inc.c is the earliest module, so declaring the ring here is what lets those
 * painters stay in ui.inc.c (uirender.c then renders the real painter, not a copy). Every write stays in
 * devcheck.inc.c (fault_note() + the reset-surviving event log); it is included after this unit, so its writers see
 * these declarations. Field provenance is at the writer: `code` is an E_* and `st` is fault_state(), both in
 * devcheck.inc.c. */
typedef struct {
    uint32_t ms;          /* uptime ms when it happened                                   */
    const char *fn;       /* caller file (codec writes only; 0 elsewhere)                 */
    uint16_t ln;          /* caller line                                                  */
    uint8_t  st;          /* radio state at the moment of failure — devcheck.inc.c fault_state() */
    uint16_t code;        /* E_* — devcheck.inc.c                                         */
    uint8_t  a, b;        /* context: CODEC page/reg · SCT type/field · RF reg/—          */
    uint8_t  ec;          /* device errcode, or 0xFF for "no reply"                       */
} fault_rec_t;
#define FAULT_RING 16                    /* last N kept in full; the totals below never wrap */
static fault_rec_t g_fault[FAULT_RING];
static uint8_t     g_fault_w   = 0;      /* write index into g_fault (mod FAULT_RING) — written in devcheck.inc.c */
static uint32_t    g_fault_tot = 0;      /* total faults this session (never wraps) — surfaced on the live screen */
static uint16_t    g_fault_last = 0;     /* the most recent code, for a quick glance (About FAULTS row) */

static void boot_err_add(const char *what)
{
    if (g_boot_err_tot < 255u) g_boot_err_tot++;
    if (g_boot_err_n < BOOT_ERR_MAX) g_boot_err[g_boot_err_n++] = what ? what : "?";
    /* the detail — uptime, radio state, the E-code — is the fault ring's job, not this array's */
    boot_step_failed(what);
}

static void splash_draw(void);   /* splash.inc.c — the boot badge, and About's Logo view */

/* `verbose` = show the per-step boot console. Otherwise the CICADA splash owns the screen for the whole boot and
 * every ui_boot_* below becomes a no-op via the g_ui_boot_on guard they already have — so the diagnostics are not
 * rerouted or duplicated, they are simply not drawn. Chosen at power-on by whether the MENU key is held (main.c). */
static void ui_boot_begin(const char *build, const char *sn, int verbose){
    lcd_init();
    /* Draw no splash before the full first paint forced below: every cell is marked dirty, so anything drawn here
     * would be repainted over within milliseconds. The splash path returns before the flush instead. */
    g_ui_ready = 1;
    for(unsigned r=0;r<UI_ROWS;r++) for(unsigned c=0;c<UI_COLS;c++){
        g_ui_have[r][c].ch = 0xFF; g_ui_have[r][c].attr = 0xFF;   /* force a full first paint */
    }
    if(!verbose){
        /* Splash path. No lcd_fill, no banner, no ui_flush — the splash is the boot screen and must survive until
         * the main UI takes over. Every cell is already marked dirty above, so that first real paint replaces the
         * art wholesale rather than leaving fragments of it under the live screen. splash_draw() also calls
         * ui_foreign(), which tells the cell shadow the panel was clobbered by something that does not go through
         * it. g_ui_boot_on stays 0, so ui_boot_step/note/done/end all return immediately. */
        splash_draw();
        g_ui_boot_on = 0;
        return;
    }
    lcd_fill(g_ui_pal[UI_BG]);
    ui_clear();
    ui_row_fill(0,' ',UI_WHT,UI_HDR);
    ui_puts(0, 1, "CICADA", UI_WHT, UI_HDR);
    ui_puts_r(0, 8, UI_COLS-1, build, UI_WHT, UI_HDR);   /* from col 8: "<hash> FAULT" (14) fits */
    ui_puts(1, 1, sn, UI_DIM, UI_BG);
    g_ui_boot_row = UI_BOOT_TOP; g_ui_boot_tot = 0; g_ui_boot_on = 1;
    ui_flush();
}

static void ui_boot_scroll(void){
    if(g_ui_boot_row < UI_ROWS) return;
    for(unsigned r=UI_BOOT_TOP; r+1<UI_ROWS; r++)
        for(unsigned c=0;c<UI_COLS;c++){
            ui_cell *s=&g_ui_want[r+1][c];
            ui_cell_set(r,c,(char)s->ch,(uint8_t)((s->attr>>4)&0x0F),(uint8_t)(s->attr&0x0F));
        }
    ui_row_fill(UI_ROWS-1,' ',UI_MID,UI_BG);
    g_ui_boot_row = UI_ROWS-1;
    /* the open step's label moved up with everything else, so its remembered row must follow */
    if(g_ui_boot_open && g_ui_boot_step_row > UI_BOOT_TOP) g_ui_boot_step_row--;
}

/* Boot-step timings, recorded whether or not the console is on screen, so "did this build change boot timing?" can
 * be answered without a hand on the radio: `audio bootstate` prints them. at_ms = DWT ms at the step's end (DWT runs
 * from rf_poweron's first rf_msdelay, i.e. ~reset). */
#define BOOT_TM_MAX 16   /* 12 steps today; each slot costs 8 B of .bss against the 8K MSP floor */
static const char *g_boot_tm_lbl[BOOT_TM_MAX];
static uint16_t    g_boot_tm_ms[BOOT_TM_MAX], g_boot_tm_at[BOOT_TM_MAX];
static uint8_t     g_boot_tm_n;
static uint32_t    g_boot_tm_t0;
static void ui_boot_step(const char *what){
    g_boot_step_label = what;           /* remembered so ui_boot_done can name a failure */
    g_boot_tm_t0 = DWT_CYCCNT;
    if(!g_ui_boot_on) return;
    ui_boot_scroll();
    ui_puts(g_ui_boot_row, 1, what, UI_MID, UI_BG);
    g_ui_boot_step_row = g_ui_boot_row; g_ui_boot_open = 1;
    g_ui_boot_t0 = DWT_CYCCNT;
    ui_flush();
}

static void ui_boot_done(int ok){
    /* Recorded whether or not the console is on screen. The live boot log only paints when MENU was held at
     * power-on; a failure has to be readable afterwards, when holding a key is no longer an option. Errors only — a
     * step that passed is not worth a byte. */
    if (!ok) boot_err_add(g_boot_step_label);
    if (g_boot_tm_n < BOOT_TM_MAX){
        uint32_t now = DWT_CYCCNT, d = (now - g_boot_tm_t0) / CYCLES_PER_MS, at = now / CYCLES_PER_MS;
        g_boot_tm_lbl[g_boot_tm_n] = g_boot_step_label;
        g_boot_tm_ms[g_boot_tm_n]  = (uint16_t)(d  > 0xFFFFu ? 0xFFFFu : d);
        g_boot_tm_at[g_boot_tm_n]  = (uint16_t)(at > 0xFFFFu ? 0xFFFFu : at);
        g_boot_tm_n++;
    }
    if(!g_ui_boot_on) return;
    uint32_t ms = (DWT_CYCCNT - g_ui_boot_t0) / CYCLES_PER_MS;
    g_ui_boot_tot += ms;
    char b[10]; char *p = ui_pad(b, ms, 4); *p++='M'; *p++='S'; *p=0;
    /* completes the step's row, which is not necessarily the current one — a note may have moved on */
    ui_puts_r(g_ui_boot_step_row, 14, 20, b, UI_DIM, UI_BG);
    ui_puts(g_ui_boot_step_row, 20, ok ? "[ OK ]" : "[FAIL]",
            ok ? UI_MID : UI_RED, UI_BG);
    if(g_ui_boot_row == g_ui_boot_step_row) g_ui_boot_row++;
    g_ui_boot_open = 0;
    ui_flush();
}

/* A step that reports a value rather than pass/fail (e.g. the SCT version it actually loaded).
 * `fg` because some notes are a verdict: the AT1846S is probed before the panel exists, so its
 * result can only ever arrive as a note, and a dead RFIC must be as red as a failed step. */
static void ui_boot_note(const char *what, const char *val, uint8_t fg){
    if (fg == UI_RED) boot_err_add(what);
    if(!g_ui_boot_on) return;
    /* A note must not land on an open step's row. ui_boot_step leaves its row for ui_boot_done, so a note called
     * between the two would overwrite the label from column 1 (step "CLOCK + GPS" then note "RTC" renders as
     * "RTCCK + GPS", and the step's own [ OK ] appears alone on the next row). Handled here rather than at the
     * callers so any in-step note is fine; uirender.c renders the boot screen to show it. */
    if(g_ui_boot_open && g_ui_boot_row == g_ui_boot_step_row) g_ui_boot_row++;
    ui_boot_scroll();
    ui_puts(g_ui_boot_row, 1, what, UI_DIM, UI_BG);
    ui_puts_r(g_ui_boot_row, 10, UI_COLS-1, val, fg, UI_BG);
    g_ui_boot_row++;
    ui_flush();
}

static void ui_boot_end(void){
    if(!g_ui_boot_on) return;
    ui_boot_scroll();
    char b[12]; char *p=ui_pad(b,g_ui_boot_tot,5); *p++='M'; *p++='S'; *p=0;
    ui_puts(g_ui_boot_row, 1, "TOTAL", UI_DIM, UI_BG);
    ui_puts_r(g_ui_boot_row, 12, 20, b, UI_HI, UI_BG);
    g_ui_boot_row++;
    ui_flush();
    g_ui_boot_on = 0;
}

/* =============================== NOTIFY (the one overlay path) =================================
 * Severity picks the destination. INFO goes to the persistent bottom status line (the main screen shows it as a
 * toast); WARN/ERR get a centre banner for a few seconds. One call site for every message in the firmware:
 *     ui_notify(UI_INFO, "RX DECODED 284");
 *     ui_notify(UI_ERR,  "PA KEYED");
 *
 * No save/restore, by design. ui_main() rewrites the whole want grid every frame and the flush only pushes cells
 * that actually changed — so a banner is simply drawn on top of want after the layout, and when it expires
 * ui_main's normal output wins the next diff. The "restore the pixels underneath" problem that makes overlays
 * fragile does not exist here. */
enum { UI_INFO=0, UI_WARN, UI_ERR };
/* ui_tick() gathers and calls ui_main(). It is defined in ui_tick.inc.c, after mode_dmr.inc.c, because the RX
 * counters live there — this file renders and must not reach into them. Declared here so every caller (the idle
 * repaint, `dash`, the listen loop) uses the one entry point. */
static void ui_tick(void);
#define UI_MSG_MAX 26
static char     g_ui_msg[UI_MSG_MAX+1];      /* the last UI_INFO notice (`display text` status:)   */
/* The main screen shows a UI_INFO notice as a toast on its idle line — UI_TOAST_MS, then "Listening" and who was
 * heard last come back. A permanent notice row would duplicate what the mode chip and AES-256 already say. Timed
 * like the banner (DWT, cleared once expired). */
#define UI_TOAST_MS 2500u
static uint32_t g_ui_msg_t0 = 0;
static uint8_t  g_ui_msg_up = 0;              /* the toast is showing */
static char     g_ui_ban[UI_MSG_MAX+1];      /* the transient centre banner  */
static uint8_t  g_ui_ban_lvl = UI_INFO;
static uint32_t g_ui_ban_t0  = 0;
static uint16_t g_ui_ban_ms  = 0;

static void ui_str_copy(char *d, const char *s){
    unsigned i=0; for(; s[i] && i<UI_MSG_MAX; i++) d[i]=s[i]; d[i]=0;
}
/* A device-failure report must not touch the device. Set while fault_note() is reporting, so the banner still
 * appears but sounds no tone. Without it there is a self-sustaining loop:
 *   fault_note -> ui_notify(UI_WARN) -> tone_notify -> tone_start -> hw_unmute -> hw_out_refresh
 *   -> hw_touch(F_HPL)+hw_touch(F_HPR) = two forced codec writes -> one gets no reply -> fault_note...
 * Each report would generate two more chances to fail, most often at a key-down, when the forced pair lands in the
 * TX key's converge and the SCT is busiest. The user still sees every fault; it just makes no more of them. */
static uint8_t g_ui_notify_silent = 0;

static void ui_notify(uint8_t level, const char *text){
    /* any thread posts, t_ui reads: the copy is a few dozen bytes under PRIMASK so the panel never draws half a line */
    uint32_t pm = mon_irq_save();
    if(level == UI_INFO){ ui_str_copy(g_ui_msg, text); g_ui_msg_t0 = DWT_CYCCNT; g_ui_msg_up = 1; mon_irq_restore(pm); return; }
    ui_str_copy(g_ui_ban, text);
    g_ui_ban_lvl = level; g_ui_ban_t0 = DWT_CYCCNT;
    g_ui_ban_ms  = (level == UI_ERR) ? 4000u : 2500u;
    mon_irq_restore(pm);
    /* The banner has a sound. This is the right chokepoint: everything that wants the user's attention already comes
     * through here, including devfail_note()'s UI_WARN, so hooking it once covers every future caller. UI_INFO returns
     * above and stays silent — the volume-knob readout uses it, and a beep per click of the knob would be
     * intolerable. Request only: ui_notify is called from inside device-failure handling, i.e. already mid-HPI
     * transaction, so it must never touch the SCT itself. tone_poll() plays it later. */
    if(!g_ui_notify_silent){ if(level == UI_ERR) tone_error(); else tone_notify(); }
}

/* =============================== THE MAIN SCREEN ====================================
 * Big frequency, signal bars, mode/CC/enc, then the telemetry that earns its space. 26x16 grid; the pixel widgets
 * keep their own last-value shadow, so they repaint only when they change. */
typedef struct {
    uint32_t khz;
    const char *mode;       /* "DMR" / "ANALOG" / "OFF"                       */
    const char *chan;       /* channel name, may be 0                         */
    uint8_t  chan_no;       /* the channel's number (slot + 1, as the Channels list); 0 = none */
    uint8_t  enc, cc, tx;   /* encryption armed, colour code, PA keyed        */
    uint8_t  rx_call;       /* a call is being received right now (radio-published)  */
    uint8_t  armed;         /* 1 = the hardware is in `mode`; 0 = saved setting only */
    uint8_t  rx_bar;        /* 0..13 lit segments — RSSI                      */
    uint8_t  af_bar;        /* 0..13 lit segments — TX audio level            */
    uint8_t  af_pct;        /* 0..100, the same level as a number             */
    int16_t  rssi_rel;      /* dB above this radio's RSSI cal anchor (stock's S-meter unit) — not dBm */
    uint8_t  sig_bars;      /* the S-meter's bars (stock gate + thresholds + hold; ui_tick) */
    uint32_t dlv, dec;      /* delivered / decoded this call                  */
    uint8_t  muted_pct;
    ui_status sb;           /* status-bar facts the board does not carry (sync, data, GPS, clock) */
    const char *rid;        /* radio identity — which radio this is, may be 0 */
    /* The big board's three zones. Gathered by ui_tick.inc.c, which is the last state unit and can read
     * mode_dmr/phonebook directly — the same route st.khz and st.enc already take. */
    uint8_t  hop_on;        /* a hop set is configured                        */
    uint16_t hop_n;         /* channels in the set (16-bit: a 2000-channel plan) */
    uint16_t hop_idx;       /* the one that is live right now                 */
    uint32_t hop_hops;      /* hops this call (ui_tick baselines it at the call's start) — a count */
    uint8_t  hop_poor;        /* hop channels judged poor so far (ui_hopq_class); line 2 says so */
    /* Burst FH on the board: 0 none, 1 set + armed (between calls the radio is on the 8 s rendezvous, so the CH n/N
     * and dwell bar are true), 2 live (this call hops every hop_every bursts: CH n/N and the dwell would describe the
     * rendezvous, not the air), 3 set but not running (encryption off, no plan, or pairing) */
    uint8_t  hop_burst, hop_every;
    /* a burst channel's board: rows 2-3 = the big frequency (khz, held 250 ms by ui_tick so it reads) + the hop strip
     * beside it; row 5 = BURST En + this channel's bands + READY / n HOPS/S. */
    uint8_t  hop_rate;        /* burst retunes per second, measured (ui_hoprate_step); 0 = not hopping now */
    const char *hop_bands;    /* hb_label of this channel's selected bands: "UHF" / "VHF" / "U+V" */
    uint8_t  hop_bs_n;        /* strip ticks, oldest first (<= UI_BS_MAX); in a call the last burst hops, else the listening channel */
    uint8_t  hop_bs_x[16];    /* each tick's x inside the hop ribbon, 0..UI_RIB_W-1 (ui_bs_x) — burst: the last hops; else the channel on air */
    uint8_t  hop_bs_edge_n;   /* band dividers in the strip (a two-band hopset: 1), each an x like hop_bs_x */
    uint8_t  hop_bs_edge[3];
    uint16_t tx_secs, rx_secs;/* how long this over / this received call has run */
    uint32_t tg;              /* the talk group an over goes to (a radio ID when grp == 0) */
    /* the call row: who an over goes to (DMR) or how the channel sounds (FM). Each is the value the menu shows (the
     * settings layer's getter, gathered once in ui_tick) — never a second copy of a channel field. */
    uint8_t  ts;              /* DMR TX time slot, 1 or 2 */
    uint8_t  grp;             /* Call Type: 1 Group (tg is a talk group), 0 Private (tg is a radio ID) */
    uint8_t  fm_narrow;       /* FM Band width: 1 Narrow, 0 Wide */
    uint8_t  sq_tone;         /* FM Squelch mode: 1 CTC/DCS, 0 Carrier */
    uint16_t tx_tone, rx_tone;/* FM TCDT / RCDT — subaudio.h encoding (0 Off) */
    uint32_t tx_khz;          /* FM Tx Freq (= khz when simplex) */
    const char *peer;       /* pb_who: in a received call its caller, else who was heard last — a name,
                             * else "ID <dmr id>", else "Radio <idx>" (pb_label); 0 = nobody ("Unknown radio") */
    uint8_t  peer_heard;    /* it has been heard this boot: peer_age_s is real (the idle line's "<name> · 2 min") */
    uint32_t peer_age_s;    /* seconds since it was last heard                 */
    uint32_t naks;
    uint32_t faults;        /* project-wide fault count (devcheck.inc.c) — 0 is the only good value */
    uint16_t fault_code;    /* the most recent E-xxxx, so the screen shows WHAT not just how many */
    /* the current power mode and the Auto level, on the home screen at all times — g_tx_pl is the level the next over
     * keys at; under Auto it is the level the loop chose. */
    uint8_t  pwr_lvl;       /* 0..4 = txpower.h PWR_VLOW..PWR_TURBO                                      */
    uint8_t  pwr_auto;      /* Tx Power = Auto (g_ap_on): pwr_lvl is what Auto has detected, not a setting */
} ui_state;

/* The main screen's text rows, named once — each fact has one row:
 *   0-1 status bar · 2-3 big frequency / hop graph / burst strip · CHAN number + name + mode/RX-TX · CALL CC/TS/TG or
 *   FM width + tones · HOP the hop state (FM: a split Tx Freq) · SEC SECURE/CLEAR + hops · METER · BAND (3 rows, the
 *   activity band, and the WARN/ERR banner over it) · NET · FAULT + power · MSG · 15 the soft keys.
 * The channel number and name each have their own place, and the time slot, talk group and the FM details (band
 * width, tones, a split Tx Freq) are all shown.
 * Note: contract — vbert.py reads the hop row of `display text` at UI_R_HOP; its selftest reads the number from this
 * define. */
#define UI_R_CHAN    2u     /* the text of record for each box of the main screen (rows 0-1: the status bar) */
#define UI_R_HERO    3u     /* the live frequency */
#define UI_R_CALL    5u     /* line 1: CC/TS/TG + AES-256/Clear, or FM width + tones */
#define UI_R_HOP     6u     /* line 2: hopping / burst / split — vbert reads it here (the `rows:` line says so) */
#define UI_R_SEC     UI_R_CALL   /* security shares line 1 (AES-256 / Clear at its right) */
#define UI_R_BAND    9u     /* the activity line (9-11 = the menu's WARN/ERR banner rows, ui_banner_overlay) */
#define UI_CHAN_NAME_MAX 12u   /* the name field's width: ui_tick asserts chanrec.h's CS_NAME_LEN fits it */

/* The layout carries its structure in the activity band's background colour and the status bar (no ruled zones). */
#define UI_BAR_SEG 13u      /* the meters' resolution (ui_tick: rx_bar / af_bar 0..13) */
static char     g_ui_freq_last[16] = {0};   /* the hero as last drawn — `display text` prints it as big: (vbert reads it) */
/* each main-screen box's last signature (ui_main's home_* draw a box only when it changes); 0 = draw it */
enum { HS_CHAN, HS_HERO, HS_RIB, HS_L1, HS_L2, HS_ACT, HS_MTR, HS_SK, HS_N };
static uint32_t g_home_sig[HS_N];

/* The one way back from a foreign screen. ui_main pushes only the cells whose content changed, so any pixels written
 * behind its back stay on the glass: the shadow believes they are already its own and never repaints them — boot
 * console text under the live screen, or the leftovers of a command that paints raw (`audio diag` / `loopback` /
 * `bootstate` / `micscan`, dmr2's 2x RX telemetry). One full clear + shadow reset settles it, and costs nothing
 * afterwards because it only runs on the transition. Any new full-screen command must claim the panel with
 * ui_foreign().
 * The reservation is a parameter: a full-screen taker that reserves nothing (the menu) must not have rows skipped by
 * ui_flush, so the caller says what it owns. */
static void ui_invalidate_r(uint16_t reserve){
    if(!g_ui_ready) return;
    g_ui_boot_on = 0;                            /* whatever drew, the boot log is over */
    g_ui_n_inval++;
    g_ui_reserved = 0;                           /* the clear must reach every row, including 2-3 */
    ui_clear();
    lcd_fill(g_ui_pal[UI_BG]);
    for(unsigned r=0;r<UI_ROWS;r++) for(unsigned c=0;c<UI_COLS;c++){
        g_ui_have[r][c].ch = 0xFF; g_ui_have[r][c].attr = 0xFF;   /* force a full repaint */
    }
    g_ui_reserved = reserve;
    g_ui_freq_last[0] = 0;
}
/* ui_main's own claim: rows 0-1 are the status bar (pixels, ui_statusbar) and the pixel widgets own their rows, so the
 * cell grid must not paint over them. */
static uint32_t g_ui_sb_sig = 0;          /* the status bar repaints only when what it shows changes */
static ui_status g_ui_sb_last;            /* the last status the bar was drawn from (`display text`) */
/* The main screen's claim: the whole panel (rows 0-1 are the status bar's pixels, the rest the boxes'). Every box's
 * signature is dropped, so the next frame draws each one in full onto the cleared glass. */
static void ui_invalidate(void){ g_ui_sb_sig = 0;
#ifndef UI_FAULT_HOME_NOT_INVALIDATED     /* R-C3: uirender's flicker gate (fresh vs incremental, back from the menu) FAILS */
    for(unsigned i = 0; i < HS_N; i++) g_home_sig[i] = 0;
#endif
    ui_invalidate_r((uint16_t)((1u<<0)|(1u<<1)|(1u<<2)|(1u<<3))); }

/* The claim a command stakes before it paints the panel itself. Marking on the way in rather than
 * cleaning up on the way OUT is deliberate: these handlers have early returns, and a repaint that
 * depends on reaching the end of a function is a repaint that will eventually be skipped. ui_main
 * consumes the flag on its next frame, so the cost is one branch per tick and nothing else. */
static uint8_t g_ui_foreign = 0;
static void ui_foreign(void){ g_ui_foreign = 1; }

/* Blink phase — frame-counted, not clock-derived, for two reasons. It must be stable for the screenshot gate
 * (uirender's DWT_CYCCNT is a self-incrementing stub, so a clock-derived phase would shift whenever an unrelated read
 * was added upstream and silently change the committed PNGs), and a frame counter is what "twice a second" actually
 * means to a 20 Hz repaint.
 * Note: blink alternates colour, never visibility. Hiding a fact for half a second is not emphasis, it is a fact you
 * cannot rely on reading — so CLEAR and a fault code are always on the glass at every Screen Fx level, and only their
 * colour pulses. */
static uint16_t g_ui_frames = 0;
static int ui_blink(void){ return g_ui_fx != UI_FX_OFF && ((g_ui_frames / 10u) & 1u); }

/* ═══ The status bar — rows 0-1 (y 0..15) as pixels ═══════════════════════════════════════════
 * Left: signal bars, then ui_sb_left() (encryption, hopping, time). Right: the UTC clock, and before it
 * ui_sb_right() (TX, data, fault, GPS — only those with news). Centre: the radio's name, when it fits.
 * What to show is decided in ui_status.h; this only places pixels, and repaints only on a change. */
#define UI_SB_H    15u
#define UI_SB_IY    2u     /* icon top (12 px icons in a 15 px strip) */
#define UI_SB_STEP 13u
/* four bars, 2 px wide, rising, in a 12x10 box whose top is `iy` — the status bar's and Who's Here's */
static void ui_sb_sig(uint16_t x, uint16_t iy, uint8_t bars){
    for(unsigned i = 0; i < 4u; i++){
        uint16_t h = (uint16_t)(3u + i * 2u);
        lcd_fill_rect((uint16_t)(x + i * 3u), (uint16_t)(iy + 10u - h), 2, h,
                      g_ui_pal[i < bars ? UI_WHT : UI_DIM]);
    }
}
static void ui_statusbar(const ui_status *st){
    ui_sb_icon L[UI_SB_LEFT_MAX], R[UI_SB_RIGHT_MAX];
    unsigned nl = ui_sb_left(st, L), nr = ui_sb_right(st, R), i;
    uint8_t ph = (uint8_t)ui_blink(), bars = st->sig_bars;   /* stock's gated + held S-meter (ui_tick) */
    /* signature: everything drawn, including the pulse phase of any pulsing icon */
    uint32_t sig = 0x9E3779B9u ^ bars;
    for(i = 0; i < nl; i++) sig = sig * 31u + (uint32_t)(uintptr_t)L[i].s + (ph ? L[i].alt : L[i].col);
    for(i = 0; i < nr; i++) sig = sig * 37u + (uint32_t)(uintptr_t)R[i].s + (ph ? R[i].alt : R[i].col);
    for(i = 0; st->clock[i]; i++) sig = sig * 41u + (uint8_t)st->clock[i];
    const uint8_t *fb = font_blob();                                    /* smoothed, or 5x7 with no tables */
    sig = sig * 47u + (fb ? 1u : 2u);
    if(st->name) for(i = 0; st->name[i]; i++) sig = sig * 43u + (uint8_t)st->name[i];
    if(!sig) sig = 1u;
    if(sig == g_ui_sb_sig) return;                                      /* nothing changed: no writes */
    int first = (g_ui_sb_sig == 0u);                                    /* a fresh claim: the strip is bare */
    g_ui_sb_sig = sig;
    g_ui_n_sb++;

    /* Drawn in place — no blank-then-redraw. Filling the whole 160x15 strip with background and drawing every
     * element over it, on every change (a blink phase, a signal bar, the clock's minute), would flash the entire bar
     * to black for the length of the repaint. Instead every pixel is written once, at its final colour: each element
     * paints its own box (sprites and text carry their background), its unused rows above/below are filled, and only
     * the x-gaps between elements are filled with background. A pixel rewritten with the colour it already has does
     * not change on the glass, so nothing that did not change can be seen to flicker. */
    struct { uint16_t x0, x1; } el[2u + UI_SB_LEFT_MAX + UI_SB_RIGHT_MAX + 1u]; unsigned ne = 0;
    #define SB_EL(a, b) do { el[ne].x0 = (uint16_t)(a); el[ne].x1 = (uint16_t)(b); ne++; } while(0)
    #define SB_VPAD(x, w, y0, h) do { if((y0) > 0u) lcd_fill_rect((x), 0, (w), (y0), g_ui_pal[UI_BG]); \
        if((y0) + (h) < UI_SB_H) lcd_fill_rect((x), (uint16_t)((y0) + (h)), (w), (uint16_t)(UI_SB_H - (y0) - (h)), g_ui_pal[UI_BG]); } while(0)
    if(first){ lcd_fill_rect(0, 0, 16u, UI_SB_H, g_ui_pal[UI_BG]);      /* the signal box's spare pixels */
               lcd_fill_rect(0, UI_SB_H, LCD_W, 1, g_ui_pal[UI_HDR]); } /* the rule under the bar */
    ui_sb_sig(2, UI_SB_IY, bars); SB_EL(0u, 16u);                       /* bars: fixed size, WHT or DIM */
    uint16_t lx = 16u;
    for(i = 0; i < nl; i++, lx = (uint16_t)(lx + UI_SB_STEP)){
        ui_icon(lx, UI_SB_IY, L[i].s, ph ? L[i].alt : L[i].col);
        SB_VPAD(lx, L[i].s->w, UI_SB_IY, L[i].s->h); SB_EL(lx, lx + L[i].s->w);
    }
    /* the clock in the small face, tabular (a minute ticking over never moves it), ending at x 157; its box is the
     * strip's full height, so nothing above or below it needs filling. The 5x7 font when there are no tables — same
     * place. */
    const unsigned cwid = lcd_aa_width(fb, FB_SMALL, st->clock, FB_TABULAR);
    uint16_t cx = (uint16_t)(LCD_W - 3u - cwid);
    { const lcd_run cr = { st->clock, 1, g_ui_pal[UI_MID], FB_SMALL, FB_TABULAR };
      lcd_aa_box(fb, cx, 0, (uint16_t)(LCD_W - cx), UI_SB_H, 11, g_ui_pal[UI_BG], 0, &cr, 1); SB_EL(cx, LCD_W); }
    uint16_t rx = (uint16_t)(cx - 2u);
    for(i = 0; i < nr; i++){ rx = (uint16_t)(rx - UI_SB_STEP); ui_icon(rx, UI_SB_IY, R[i].s, ph ? R[i].alt : R[i].col);
                             SB_VPAD(rx, R[i].s->w, UI_SB_IY, R[i].s->h); SB_EL(rx, rx + R[i].s->w); }
    if(st->name){
        /* Centre. The whole name if it fits; else its tail, the part that tells two similarly named radios apart; else
         * nothing — a 2-letter stub is noise, not identity. Measured in pixels of the face it is drawn in (the small
         * face, or 5x7): one box spans the gap, name centred. */
        const unsigned room = (rx > lx + 6u) ? (unsigned)(rx - lx - 6u) : 0u;
        unsigned len = 0; while(st->name[len]) len++;
        const char *nm = st->name;
        if(lcd_aa_width(fb, FB_SMALL, nm, 0) > room){ nm = len >= 4u ? st->name + (len - 4u) : st->name;
                                                      if(lcd_aa_width(fb, FB_SMALL, nm, 0) > room) nm = 0; }
        if(nm && rx > lx){ const unsigned nw = lcd_aa_width(fb, FB_SMALL, nm, 0), bw = (unsigned)(rx - lx);
                           const lcd_run nr_ = { nm, (int16_t)((int)(bw - nw) / 2), g_ui_pal[UI_WHT], FB_SMALL, 0 };
                           lcd_aa_box(fb, lx, 0, (uint16_t)bw, UI_SB_H, 11, g_ui_pal[UI_BG], 0, &nr_, 1); SB_EL(lx, rx); }
    }
    /* the x-gaps between elements, full strip height: background, the only fill left */
    for(unsigned a = 0; a + 1u < ne; a++) for(unsigned c = a + 1u; c < ne; c++)
        if(el[c].x0 < el[a].x0){ uint16_t t0 = el[a].x0, t1 = el[a].x1; el[a] = el[c]; el[c].x0 = t0; el[c].x1 = t1; }
    { uint16_t x = 0;
      for(i = 0; i < ne; i++){ if(el[i].x0 > x) lcd_fill_rect(x, 0, (uint16_t)(el[i].x0 - x), UI_SB_H, g_ui_pal[UI_BG]);
                               if(el[i].x1 > x) x = el[i].x1; }
      if(x < LCD_W) lcd_fill_rect(x, 0, (uint16_t)(LCD_W - x), UI_SB_H, g_ui_pal[UI_BG]); }
    #undef SB_EL
    #undef SB_VPAD
}

/* One source per fact (see the call in ui_main): the bar's facts that the board also shows come from
 * ui_state; s->sb supplies only what the board does not carry. Used by ui_main and by the menu's bar. */
static void ui_sb_from(const ui_state *s, ui_status *b){
    *b = s->sb;
    b->rssi_rel = s->rssi_rel; b->sig_bars = s->sig_bars; b->tx = s->tx; b->enc = s->enc; b->hop = s->hop_on;
    b->fault = (uint8_t)(s->faults ? 1u : 0u); b->name = s->rid;
    b->pwr = (uint8_t)(s->pwr_lvl <= PWR_TURBO ? s->pwr_lvl + 1u : 0u); b->pwr_auto = s->pwr_auto;
}

/* ═══ The menu keeps the status bar ═══════════════════════════════════════════════════
 * The menu tree is a full-screen owner like ui_main, but it does not hide the radio: rows 0-1 stay the status bar (a
 * call arriving, a TX, a fault are still on the glass while you are in Settings). The menu claims the panel reserving
 * rows 0-1; ui_tick keeps the bar current (ui_menu_bar) while the tree is up, and the menu redraws the last one after
 * its own claim. Full-screen views (Logo, Hop View...) take the whole panel and show no bar. */
/* The WARN/ERR banner, as cells over the activity band (UI_R_BAND, 3 rows) — one drawer, called by both owners of the
 * panel: the dashboard (ui_main) and the menu tree (menu_paint_now, before its flush). ui_tick returns early while the
 * menu holds the panel, so a banner drawn by ui_main only would expire unseen in a menu (a "NO DRIVER: x" notice
 * exists so the user sees it). Returns 1 while a banner is up. */
static int ui_banner_overlay(void){
    if(g_ui_ban_ms && ((DWT_CYCCNT - g_ui_ban_t0)/CYCLES_PER_MS) < g_ui_ban_ms){
        uint8_t fg = (g_ui_ban_lvl==UI_ERR) ? UI_RED : UI_AMB;
        for(unsigned r=UI_R_BAND;r<=UI_R_BAND+2u;r++) ui_row_fill(r,' ',fg,UI_BG);   /* over the activity band */
        ui_row_fill(UI_R_BAND,'=',fg,UI_BG);
        ui_row_fill(UI_R_BAND+2u,'=',fg,UI_BG);
        ui_puts(UI_R_BAND+1u, 2, g_ui_ban, fg, UI_BG);
        return 1;
    }
    g_ui_ban_ms = 0;                              /* expired (or none) */
    return 0;
}
static void ui_menu_claim(void){ ui_invalidate_r((uint16_t)((1u<<0)|(1u<<1))); g_ui_sb_sig = 0; }
static void ui_menu_bar(const ui_state *s){
    ui_status b;
    if(!g_ui_ready) return;
    g_ui_frames++;                                 /* the blink phase runs in the menu too */
    ui_sb_from(s, &b); ui_statusbar(&b); g_ui_sb_last = b;
}
static void ui_menu_bar_again(void){ if(g_ui_ready) ui_statusbar(&g_ui_sb_last); }   /* free if unchanged */
/* Did someone paint the panel behind the cell grid's back since the last owner looked? Consumed by the
 * owner that is about to draw — ui_main, or the menu tree coming back from a full-screen view. */
static int ui_take_foreign(void){ int f = g_ui_foreign; g_ui_foreign = 0; return f; }
/* the root's 3x3 grid, pixel half: the nine group icons (menu_render.inc.c draws the cells under them —
 * digit, caption, the selected cell's background — and calls this after its flush). */
static void ui_grid_xy(unsigned i, const ui_sprite *sp, uint16_t *x, uint16_t *y){
    unsigned z = i % 3u;
    *x = (uint16_t)(UI_SK_ZONE_C0(z) * UI_CW + (UI_SK_ZONE_W(z) * UI_CW - sp->w) / 2u);
    *y = (uint16_t)((UI_GRID_ROW0 + (i / 3u) * UI_GRID_BAND) * UI_CH + 7u);
}
static void ui_grid_icons(uint8_t sel){
    if(!g_ui_ready) return;
    for(unsigned i = 0; i < sizeof g_ui_group_icons / sizeof g_ui_group_icons[0]; i++){
        const ui_icon_def *d = &g_ui_group_icons[i]; uint16_t x, y;
        ui_grid_xy(i, d->s, &x, &y);
        lcd_sprite(x, y, d->s->w, d->s->h, d->s->r, g_ui_pal[i == sel ? UI_HI : UI_MID], g_ui_pal[i == sel ? UI_HDR : UI_BG]);
    }
}
/* Leaving the root: the icons are pixels the cell shadow knows nothing about, and a page whose cells are blank where
 * an icon sat would never repaint them — so blank the icon boxes before that page's flush (the flush then paints
 * every cell that differs; the rest really are blank). */
static void ui_grid_erase(void){
    if(!g_ui_ready) return;
    for(unsigned i = 0; i < sizeof g_ui_group_icons / sizeof g_ui_group_icons[0]; i++){
        const ui_sprite *sp = g_ui_group_icons[i].s; uint16_t x, y;
        ui_grid_xy(i, sp, &x, &y);
        lcd_fill_rect(x, y, sp->w, sp->h, g_ui_pal[UI_BG]);
    }
}

/* ═══ The main screen ══════════════════════════════════════════════════════════════════════════════════
 * The live frequency is the hero (hopping too, two-tone: MHz white, kHz mint); mixed case; CC/TS/TG as text; Tx power
 * is a status-bar badge; "last heard" on the idle line; the decode % only when it is degraded (< 90 %, amber); faults
 * only when there are any. Smoothed type from the font tables in flash (font.inc.c, lcd_aa_box); with no tables the
 * same layout draws in the 5x7 font (2x for the hero), so the screen never depends on the tables being loaded.
 *
 * Every pixel belongs to exactly one box, and a box is redrawn — once, every pixel at its final colour — only when what
 * it shows changes (its signature). Top to bottom (pixel rows):
 *   0-15 status bar · 16-30 channel (number badge, name, mode chip) · 31-60 the hero · 61-65 the hop ribbon · 66-78 line 1
 *   (CC/TS/TG + AES-256/Clear, or FM width + tones) · 79-91 line 2 (hopping / burst / split) · 92-107 the activity line ·
 *   108-114 its meter · 115 rule · 116-127 the soft keys.
 * A text line is 13 rows with its baseline 10 down: the small face reaches 10 above the baseline ('|') and 3 below (fontgen
 * measures it), so nothing a line can hold is clipped by its own box.
 * The cell grid stays the text of record: each box writes its words into its UI_R_* row (g_ui_want = g_ui_have, raw
 * bytes, mixed case), so `display text` prints what the glass shows and vbert reads the hop row. The cells are never
 * flushed to the panel while this screen owns it — the boxes are. */

/* the main screen's colours — the approved mock-up's own (RGB565). The menu keeps g_ui_pal; nothing here is a cell attribute. */
#define HC_BG      RGB(  0,  0,  0)
#define HC_RULE    RGB(  0, 70, 40)
#define HC_DIM     RGB(  0,130, 75)
#define HC_MID     RGB(  0,200,110)
#define HC_HI      RGB(120,255,170)
#define HC_WHT     RGB(225,255,238)
#define HC_TEAL    RGB( 73,214,200)
#define HC_TEALDK  RGB(  0, 64, 58)
#define HC_AMB     RGB(255,180,  0)
#define HC_AMBDK   RGB( 72, 46,  0)
#define HC_RED     RGB(255, 60, 40)
#define HC_REDDK   RGB( 92, 12,  6)
#define HC_BLUE    RGB( 90,168,255)
#define HC_RXBG    RGB(  0, 62, 36)
#define HC_RXLIT   RGB(  0,255,130)
#define HC_RXTRK   RGB(  0,100, 58)
#define HC_TXBG    RGB(120, 16,  8)
#define HC_TXLIT   RGB(255,150,110)
#define HC_TXTRK   RGB(170, 50, 36)
#define HC_BADGE   RGB(  0, 92, 54)
#define HC_CHIP    RGB(  0, 44, 28)
#define HC_BADGEFM RGB( 20, 60,120)
#define HC_CHIPFM  RGB( 12, 34, 70)
#define MON_UNIT_UIAA 1   /* the smoothed-text primitives are here: menu_render.inc.c draws its pages with them */

/* the boxes (pixel rows) — every row of the panel is in exactly one */
#define HY_CHAN  16u
#define HH_CHAN  15u
#define HY_HERO  31u
#define HH_HERO  30u
#define HB_HERO  26      /* the hero's baseline in its box: digits 22 tall, rows 35-56 */
#define HY_RIB   61u
#define HH_RIB    5u
#define HY_L1    66u
#define HY_L2    79u
#define HH_LN    13u
#define HB_LN    10      /* a text line's baseline in its box */
#define HY_ACT   92u
#define HH_ACT   16u
#define HY_MTR  108u
#define HH_MTR    7u
#define HY_SKR  115u     /* the soft keys' rule */
#define HY_SK   116u
#define HH_SK    12u
#define UI_RIB_X0  4u    /* the hop ribbon: the channel's hop set edge to edge, x 4..155 */
#define UI_RIB_W 152u
static const lcd_panel HP_CALL = { 1, 1, 158, 21, 0, 3 };   /* the activity panel, y 93..113 (its colour is the state's) */


static uint32_t h_mix(uint32_t h, uint32_t v){ h ^= v; return h * 0x01000193u; }
static uint32_t h_str(uint32_t h, const char *s){ while(*s) h = h_mix(h, (uint8_t)*s++); return h_mix(h, 0x100u); }

/* one row of text runs, laid out left to right (or right-aligned), with the strings it points at */
typedef struct { lcd_run r[10]; uint8_t right[10]; unsigned n; int x; char buf[96]; unsigned bl; const uint8_t *fb; } hrow;
static void hr_init(hrow *h, const uint8_t *fb, int x){ h->n = 0; h->x = x; h->bl = 0; h->fb = fb; }
static const char *hr_keep(hrow *h, const char *s){
    char *d = h->buf + h->bl; unsigned k = 0;
    while(s[k] && h->bl + k + 1u < sizeof h->buf){ d[k] = s[k]; k++; }
    d[k] = 0; h->bl += k + 1u; return d;
}
/* add s at the pen (left) and move the pen; returns its width */
static unsigned hr_add(hrow *h, uint8_t face, uint8_t flags, uint16_t fg, const char *s){
    if(h->n >= 10u) return 0;
    const char *k = hr_keep(h, s); unsigned w = lcd_aa_width(h->fb, face, k, flags);
    h->r[h->n] = (lcd_run){ k, (int16_t)h->x, fg, face, flags }; h->right[h->n++] = 0; h->x += (int)w; return w;
}
/* add s so that it ends at x1 (right-aligned) */
static void hr_add_r(hrow *h, uint8_t face, uint8_t flags, uint16_t fg, const char *s, int x1){
    if(h->n >= 10u) return;
    const char *k = hr_keep(h, s); unsigned w = lcd_aa_width(h->fb, face, k, flags);
    h->r[h->n] = (lcd_run){ k, (int16_t)(x1 - (int)w), fg, face, flags }; h->right[h->n++] = 1;
}
static uint32_t hr_sig(const hrow *h, uint32_t seed){
    uint32_t s = h_mix(seed, h->fb ? 0x5EEDu : 0x5Au);         /* the tables arriving or going redraws everything */
    for(unsigned i = 0; i < h->n; i++){
        s = h_str(s, h->r[i].s);
        s = h_mix(s, (uint32_t)(uint16_t)h->r[i].x | ((uint32_t)h->r[i].fg << 16));
        s = h_mix(s, (uint32_t)h->r[i].face | ((uint32_t)h->r[i].flags << 8));
    }
    return s ? s : 1u;
}
/* Draw a row as one box — or, when its right-aligned runs would come within 4 px of the left ones (a long TG or peer
 * name, the 5x7 fallback), as two boxes split 4 px before the right runs. The right runs carry the state (AES-256 /
 * Clear, the timer, the rate, the fault chip) and are never cut; the left text is clipped at the split. Every pixel is
 * still written once. A caller narrows its own content first where it can (line 1's separators, the idle line's
 * "Listening"). */
static void hr_draw(const hrow *h, uint16_t y, uint16_t hh, int base, uint16_t bg, const lcd_panel *pn){
    int rx0 = (int)LCD_W;
    for(unsigned i = 0; i < h->n; i++) if(h->right[i] && h->r[i].x < rx0) rx0 = h->r[i].x;
    if(rx0 >= h->x + 4 || rx0 >= (int)LCD_W){ lcd_aa_box(h->fb, 0, y, LCD_W, hh, base, bg, pn, h->r, h->n); return; }
    const int sp = rx0 - 4 < 1 ? 1 : rx0 - 4;
    lcd_run L[10], R[10]; unsigned nl = 0, nr = 0;
    for(unsigned i = 0; i < h->n; i++){
        if(!h->right[i]) L[nl++] = h->r[i];
        else { R[nr] = h->r[i]; R[nr].x = (int16_t)(h->r[i].x - sp); nr++; }
    }
    lcd_panel pr; if(pn){ pr = *pn; pr.x = (int16_t)(pn->x - sp); }
    lcd_aa_box(h->fb, 0, y, (uint16_t)sp, hh, base, bg, pn, L, nl);
    lcd_aa_box(h->fb, (uint16_t)sp, y, (uint16_t)(LCD_W - (unsigned)sp), hh, base, bg, pn ? &pr : 0, R, nr);
}
/* the text of record: row r = the left runs from col 0, the right runs right-aligned (raw bytes; ui_cell_set would fold case) */
static void ui_rec(unsigned row, const hrow *h){
    char l[UI_COLS + 1], rt[UI_COLS + 1]; unsigned nl = 0, nr = 0;
    for(unsigned i = 0; i < h->n; i++){
        const char *s = h->r[i].s;
        if(h->right[i]) while(*s && nr < UI_COLS) rt[nr++] = *s++;
        else            while(*s && nl < UI_COLS) l[nl++] = *s++;
    }
    for(unsigned c = 0; c < UI_COLS; c++){
        char ch = ' ';
        if(c < nl) ch = l[c];
        else if(nr && c >= UI_COLS - nr && UI_COLS - nr > nl) ch = rt[c - (UI_COLS - nr)];
        g_ui_want[row][c].ch = g_ui_have[row][c].ch = (uint8_t)ch;
        g_ui_want[row][c].attr = g_ui_have[row][c].attr = UI_ATTR(UI_MID, UI_BG);
    }
    g_ui_dirty[row] = 0;
}
/* one RGB565 colour between a and b, num/den of the way (the ribbon's recency ramp) */
static uint16_t hc_mix(uint16_t a, uint16_t b, unsigned num, unsigned den){
    unsigned r = ((a >> 11) * (den - num) + (b >> 11) * num) / den;
    unsigned g = (((a >> 5) & 63u) * (den - num) + ((b >> 5) & 63u) * num) / den;
    unsigned l = ((a & 31u) * (den - num) + (b & 31u) * num) / den;
    return (uint16_t)((r << 11) | (g << 5) | l);
}

/* A title that fits the room between the badge and the chip (fit = 1, the menu's page titles): BIG; else SMALL, the
 * rule a menu value too wide for BIG follows (mr_val_face), so a long breadcrumb ("System>Time & GPS") shows whole;
 * else only the breadcrumb's tail, the page's own name after the last '>' (BIG if that fits, else SMALL). Nothing
 * runs under the chip. Sets *face, returns the text to draw. */
static const char *home_title_fit(const uint8_t *fb, const char *name, unsigned room, uint8_t *face){
    *face = FB_BIG;
    if(lcd_aa_width(fb, FB_BIG, name, 0) <= room) return name;
    *face = FB_SMALL;
    if(lcd_aa_width(fb, FB_SMALL, name, 0) <= room) return name;
    const char *t = name;
    for(const char *q = name; *q; q++) if(*q == '>') t = q + 1;
    *face = lcd_aa_width(fb, FB_BIG, t, 0) <= room ? FB_BIG : FB_SMALL;
    return t;
}
/* ── The title row (y 16-30): a number in a badge, a name (BIG), a chip at the right. One drawer for the main screen's
 * channel row (home_chan) and the menu's page titles (menu_render.inc.c mr_title): num = 0 draws no badge (a
 * radio-wide page). fit = 1 (the menu) fits a long name to its room (home_title_fit); the main screen passes 0 and
 * always draws BIG. *sigp is the caller's box signature: unchanged content writes nothing to the panel. ── */
__attribute__((noinline)) static void home_title_row(const uint8_t *fb, const char *num, const char *name, const char *md, uint16_t badge, uint16_t chip,
                                       uint16_t chipfg, int fit, uint32_t *sigp){
    const unsigned nw = num ? lcd_aa_width(fb, FB_SMALL, num, 0) : 0u, bw = !num ? 0u : nw + 7u < 15u ? 15u : nw + 7u;
    const unsigned mw = lcd_aa_width(fb, FB_SMALL, md, 0), cw = mw + 8u;
    const uint16_t ax1 = num ? (uint16_t)(bw + 5u) : 2u, cx0 = (uint16_t)(LCD_W - (cw + 4u));
    uint8_t nf = FB_BIG; const char *shown = name;   /* the glass's text; the record below keeps the whole name */
    if(fit && cx0 > ax1 + 2u) shown = home_title_fit(fb, name, (unsigned)(cx0 - ax1) - 2u, &nf);   /* the name starts 2 px in */
    hrow a, b, c;
    hr_init(&a, fb, (int)(2u + (bw - nw) / 2u)); if(num) hr_add(&a, FB_SMALL, 0, HC_WHT, num);
    hr_init(&b, fb, 2); hr_add(&b, nf, 0, HC_WHT, shown);
    hr_init(&c, fb, (int)(2u + (cw - mw) / 2u)); hr_add(&c, FB_SMALL, 0, chipfg, md);
    const uint32_t sig = hr_sig(&c, hr_sig(&b, hr_sig(&a, badge ^ ((uint32_t)chip << 16) ^ (num ? 0u : 0x80000000u))));
    if(sig == *sigp) return;
    *sigp = sig; g_ui_n_home++;
    const lcd_panel pa = { 2, 1, (uint16_t)bw, 12, badge, 2 }, pc = { 2, 1, (uint16_t)cw, 12, chip, 2 };
    lcd_aa_box(fb, 0, HY_CHAN, ax1, HH_CHAN, 11, HC_BG, num ? &pa : 0, a.r, a.n);
    lcd_aa_box(fb, ax1, HY_CHAN, (uint16_t)(cx0 - ax1), HH_CHAN, nf == FB_BIG ? 12 : 11, HC_BG, 0, b.r, b.n);   /* SMALL on the chip's baseline */
    lcd_aa_box(fb, cx0, HY_CHAN, (uint16_t)(LCD_W - cx0), HH_CHAN, 11, HC_BG, &pc, c.r, c.n);
    { hrow t; hr_init(&t, 0, 0); if(num){ hr_add(&t, 0, 0, 0, num); hr_add(&t, 0, 0, 0, " "); } hr_add(&t, 0, 0, 0, name);
      hr_add_r(&t, 0, 0, 0, md, 0); ui_rec(UI_R_CHAN, &t); }
}
/* ── the channel row: its number in a badge, its name, its mode in a chip (FM: blue) ── */
static void home_chan(const uint8_t *fb, const ui_state *s, int fm){
    char num[4]; const char *md;
    if(s->chan_no){ char *p = ui_u32(num, s->chan_no); *p = 0; } else { num[0] = '-'; num[1] = '-'; num[2] = 0; }
    md = !s->armed ? "Idle" : fm ? "FM" : (s->mode && s->mode[0] == 'D') ? "DMR" : "Off";
    home_title_row(fb, num, s->chan ? s->chan : "", md, fm ? HC_BADGEFM : HC_BADGE, fm ? HC_CHIPFM : HC_CHIP,
                   !s->armed ? HC_AMB : fm ? HC_BLUE : HC_MID, 0, &g_home_sig[HS_CHAN]);
}
/* ── The hero: the live frequency, two-tone (MHz white, ".kHz" mint), tabular so it never shifts as digits change ── */
static void home_hero(const uint8_t *fb, const ui_state *s){
    char f[16]; char *p = ui_khz(f, s->khz); *p = 0;
    unsigned i = 0; while(f[i] && f[i] != '.') i++;
    char a[12], b[8]; unsigned k;
    for(k = 0; k < i && k < 11u; k++) a[k] = f[k];
    a[k] = 0;
    for(k = 0; f[i + k] && k < 7u; k++) b[k] = f[i + k];
    b[k] = 0;
    const unsigned wa = lcd_aa_width(fb, FB_HERO, a, FB_TABULAR), wb = lcd_aa_width(fb, FB_HERO, b, FB_TABULAR);
    hrow h; hr_init(&h, fb, (int)((LCD_W - wa - wb) / 2u));
    hr_add(&h, FB_HERO, FB_TABULAR, HC_WHT, a); hr_add(&h, FB_HERO, FB_TABULAR, HC_HI, b);
    for(k = 0; k < sizeof g_ui_freq_last - 1u && f[k]; k++) g_ui_freq_last[k] = f[k];   /* `display text` big: (vbert reads it) */
    g_ui_freq_last[k] = 0;
    const uint32_t sig = hr_sig(&h, 0x4E40u);
    if(sig == g_home_sig[HS_HERO]) return;
    g_home_sig[HS_HERO] = sig; g_ui_n_home++;
    lcd_aa_box(fb, 0, HY_HERO, LCD_W, HH_HERO, HB_HERO, HC_BG, 0, h.r, h.n);
    { hrow t; hr_init(&t, 0, 0); hr_add(&t, 0, 0, 0, f); ui_rec(UI_R_HERO, &t); }
}
/* ── The hop ribbon: the channel's hop set edge to edge (dim track; a two-band set has a break at the band edge);
 * the channel on air as a bright tick — in a burst call the last 16 hops, newest brightest. Nothing on a channel
 * that does not hop. ── */
static void home_ribbon(const ui_state *s){
    const unsigned n = s->hop_on ? (s->hop_bs_n > 16u ? 16u : s->hop_bs_n) : 0u, ne = s->hop_on ? (s->hop_bs_edge_n > 3u ? 3u : s->hop_bs_edge_n) : 0u;
    const int live = s->hop_burst == 2u;
    uint32_t sig = h_mix(0xB1Bu, (uint32_t)s->hop_on | ((uint32_t)live << 1) | (n << 2) | (ne << 8));
    for(unsigned i = 0; i < n; i++) sig = h_mix(sig, s->hop_bs_x[i]);
    for(unsigned i = 0; i < ne; i++) sig = h_mix(sig, 0x100u + s->hop_bs_edge[i]);
    if(!sig) sig = 1u;
    if(sig == g_home_sig[HS_RIB]) return;
    g_home_sig[HS_RIB] = sig; g_ui_n_home++;
    lcd_stream_begin(0, HY_RIB, LCD_W, HH_RIB);
    for(unsigned yy = 0; yy < HH_RIB; yy++)
        for(unsigned x = 0; x < LCD_W; x++){
            uint16_t c = HC_BG;
            if(s->hop_on && x >= UI_RIB_X0 && x < UI_RIB_X0 + UI_RIB_W){
                const unsigned rx = x - UI_RIB_X0;
                if(yy >= 1u && yy <= 3u){ c = HC_TEALDK; for(unsigned e = 0; e < ne; e++) if(s->hop_bs_edge[e] == rx) c = HC_BG; }
                for(unsigned k = n; k-- > 0; ){                     /* newest wins */
                    const unsigned w = live ? 2u : 3u, t0 = s->hop_bs_x[k] > 0u && !live ? s->hop_bs_x[k] - 1u : s->hop_bs_x[k];
                    if(rx < t0 || rx >= t0 + w) continue;
                    c = live ? hc_mix(HC_TEALDK, HC_TEAL, 35u * n + 65u * (k + 1u), 100u * n) : HC_TEAL;
                    break;
                }
            }
            lcd_stream_px(c);
        }
}
/* ── line 1: who an over goes to and whether it is secure (DMR), or how the FM channel sounds ── */
static void home_line1(const uint8_t *fb, const ui_state *s, int fm){
    hrow h; char v[12]; char *p;
    hr_init(&h, fb, 4);
    if(!fm){
        const char *sec = s->enc ? "AES-256" : "Clear";
        const int sx = 156 - (int)lcd_aa_width(fb, FB_SMALL, sec, 0);
        for(unsigned narrow = 0; narrow < 2u; narrow++){        /* three spaces between the pairs; one when that would collide */
            hr_init(&h, fb, 4);
            hr_add(&h, FB_SMALL, 0, HC_DIM, "CC "); p = ui_u32(v, s->cc); *p = 0; hr_add(&h, FB_SMALL, 0, HC_WHT, v);
            hr_add(&h, FB_SMALL, 0, HC_DIM, narrow ? " TS " : "   TS "); hr_add(&h, FB_SMALL, 0, HC_WHT, s->ts == 2u ? "2" : "1");
            hr_add(&h, FB_SMALL, 0, HC_DIM, s->grp ? (narrow ? " TG " : "   TG ") : (narrow ? " PC " : "   PC "));
            p = ui_u32(v, s->tg); *p = 0; hr_add(&h, FB_SMALL, 0, HC_WHT, v);
            if(h.x + 6 <= sx) break;
        }
        if(s->enc) hr_add_r(&h, FB_SMALL, 0, HC_TEAL, sec, 156);
        else       hr_add_r(&h, FB_SMALL, 0, ui_blink() ? HC_WHT : HC_AMB, sec, 156);   /* never understated: the colour pulses */
    } else {
        char l[8];
        hr_add(&h, FB_SMALL, 0, HC_WHT, s->fm_narrow ? "Narrow" : "Wide");
        if(s->tx_tone){ hr_add(&h, FB_SMALL, 0, HC_DIM, "  T "); sa_label(l, s->tx_tone); hr_add(&h, FB_SMALL, 0, HC_WHT, l); }
        if(s->rx_tone){ hr_add(&h, FB_SMALL, 0, HC_DIM, s->sq_tone ? "  SQ " : "  R "); sa_label(l, s->rx_tone); hr_add(&h, FB_SMALL, 0, HC_WHT, l); }
    }
    const uint32_t sig = hr_sig(&h, 0x11u);
    if(sig == g_home_sig[HS_L1]) return;
    g_home_sig[HS_L1] = sig; g_ui_n_home++;
    hr_draw(&h, HY_L1, HH_LN, HB_LN, HC_BG, 0);
    ui_rec(UI_R_CALL, &h);
}
/* ── line 2: what the channel is doing with its hop set — burst, 8 s hopping — or an FM split's Tx frequency ── */
static void home_line2(const uint8_t *fb, const ui_state *s, int fm){
    hrow h; char v[24]; char *p; const char *t;
    hr_init(&h, fb, 4);
    if(s->hop_on && s->hop_burst){
        p = v; t = "Burst"; while(*t) *p++ = *t++;
        if(s->hop_burst != 3u){ *p++ = ' '; *p++ = 'E'; p = ui_u32(p, s->hop_every); }   /* cannot run: no interval, "Off" at the right */
        if(s->hop_bands && s->hop_bands[0]){ *p++ = ' '; *p++ = (char)FB_CH_DOT; *p++ = ' '; for(t = s->hop_bands; *t; ) *p++ = *t++; }
        *p = 0;
        hr_add(&h, FB_SMALL, 0, s->hop_burst == 3u ? HC_DIM : HC_TEAL, v);
        if(s->hop_burst == 2u && s->hop_rate){ p = ui_u32(v, s->hop_rate); t = " hops/s"; while(*t) *p++ = *t++; *p = 0;
                                               hr_add_r(&h, FB_SMALL, 0, HC_HI, v, 156); }
        else hr_add_r(&h, FB_SMALL, 0, s->hop_burst == 3u ? HC_DIM : HC_TEAL,
                      s->hop_burst == 2u ? "Live" : s->hop_burst == 1u ? "Ready" : "Off", 156);
    } else if(s->hop_on){
        p = v; t = "Hopping"; while(*t) *p++ = *t++;
        if(s->hop_bands && s->hop_bands[0]){ *p++ = ' '; *p++ = (char)FB_CH_DOT; *p++ = ' '; for(t = s->hop_bands; *t; ) *p++ = *t++; }
        *p = 0;
        hr_add(&h, FB_SMALL, 0, HC_TEAL, v);
        if(s->hop_poor){ p = ui_u32(v, s->hop_poor); t = " poor"; while(*t) *p++ = *t++; *p = 0; hr_add_r(&h, FB_SMALL, 0, HC_AMB, v, 156); }
        else { p = ui_u32(v, (uint32_t)s->hop_idx + 1u); *p++ = '/'; p = ui_u32(p, s->hop_n); *p = 0;   /* "1314/2000": fits U+V */
               hr_add_r(&h, FB_SMALL, FB_TABULAR, HC_DIM, v, 156); }
    } else if(fm && s->tx_khz && s->tx_khz != s->khz){
        p = v; t = "Tx "; while(*t) *p++ = *t++; p = ui_khz(p, s->tx_khz); *p = 0;
        hr_add(&h, FB_SMALL, 0, HC_AMB, v);                  /* a split: TX is not where the hero says */
        hr_add_r(&h, FB_SMALL, 0, HC_DIM, "Split", 156);
    }
    const uint32_t sig = hr_sig(&h, 0x22u);
    if(sig == g_home_sig[HS_L2]) return;
    g_home_sig[HS_L2] = sig; g_ui_n_home++;
    hr_draw(&h, HY_L2, HH_LN, HB_LN, HC_BG, 0);
    ui_rec(UI_R_HOP, &h);
}
/* "1:05" — a call's elapsed time */
static void home_timer(char *t, uint16_t secs){
    char *p = ui_u32(t, secs / 60u); *p++ = ':'; *p++ = (char)('0' + (secs % 60u) / 10u); *p++ = (char)('0' + secs % 10u); *p = 0;
}
/* ── The activity line: who is talking — a red panel while this radio transmits, a green one while a call arrives,
 * else the idle line ("Listening" and who was last heard, or a fault chip, or a message); a WARN/ERR banner takes it
 * while it is up ── */
static void home_activity(const uint8_t *fb, const ui_state *s, int ban_up){
    hrow h; char t[8], v[32]; lcd_panel pn = HP_CALL; int panel = 1; int base = 13;
    hr_init(&h, fb, 6);
    if(ban_up){
        const int err = g_ui_ban_lvl == UI_ERR;
        pn.col = err ? HC_REDDK : HC_AMBDK;
        const unsigned w = lcd_aa_width(fb, FB_SMALL, g_ui_ban, 0);
        h.x = w < LCD_W ? (int)((LCD_W - w) / 2u) : 2;
        hr_add(&h, FB_SMALL, 0, err ? HC_RED : HC_AMB, g_ui_ban);
    } else if(s->tx){
        pn.col = HC_TXBG; home_timer(t, s->tx_secs);
        hr_add(&h, FB_BIG, 0, HC_WHT, "Transmitting");
        hr_add_r(&h, FB_SMALL, FB_TABULAR, HC_WHT, t, 154);
    } else if(s->rx_call){
        pn.col = HC_RXBG; home_timer(t, s->rx_secs);
        hr_add(&h, FB_BIG, 0, HC_WHT, s->peer ? s->peer : "Unknown radio");
        hr_add_r(&h, FB_SMALL, FB_TABULAR, HC_WHT, t, 154);
        if(s->muted_pct > 10u){                              /* degraded only: the decode %, amber, before the timer */
            char *p = ui_u32(v, (uint32_t)(100u - s->muted_pct)); *p++ = '%'; *p = 0;
            hr_add_r(&h, FB_SMALL, FB_TABULAR, HC_AMB, v, 154 - 6 - (int)lcd_aa_width(fb, FB_SMALL, t, FB_TABULAR));
        }
    } else {
        panel = 0; base = 14; h.x = 4;
        /* what the idle line says on its left: a message, else whether the radio listens. When it would collide with
         * who was heard last, "Listening" yields (the channel chip already says DMR vs Idle); "Not listening" and a
         * message keep their place and the last-heard yields instead. The fault chip, on the right, is never dropped
         * (hr_draw cuts the left at it). */
        const int msg = g_ui_msg_up && g_ui_msg[0];      /* a notice, while its toast lasts (ui_main expires it) */
        const char *lt = msg ? g_ui_msg : s->armed ? "Listening" : "Not listening";
        const uint16_t lc = msg ? HC_MID : s->armed ? HC_DIM : HC_AMB;
        if(s->faults){
            hr_add(&h, FB_SMALL, 0, lc, lt);
            static const char H[] = "0123456789ABCDEF"; char *p = v;
            *p++ = 'E'; *p++ = '-'; *p++ = H[(s->fault_code >> 12) & 15u]; *p++ = H[(s->fault_code >> 8) & 15u];
            *p++ = H[(s->fault_code >> 4) & 15u]; *p++ = H[s->fault_code & 15u]; *p++ = ' '; *p++ = (char)FB_CH_TIMES;
            p = ui_u32(p, s->faults); *p = 0;
            const unsigned w = lcd_aa_width(fb, FB_SMALL, v, 0) + 8u;
            pn = (lcd_panel){ (int16_t)(156 - (int)w), 4, (uint16_t)w, 13, HC_AMBDK, 2 }; panel = 1;
            hr_add_r(&h, FB_SMALL, 0, ui_blink() ? HC_WHT : HC_AMB, v, 152);
        } else if(!s->peer || !s->peer_heard){      /* nobody has been heard this boot: say nothing about it */
            hr_add(&h, FB_SMALL, 0, lc, lt);
        } else {                                  /* who was heard last, and how long ago */
            char *p = v; const char *q = s->peer; while(*q && p < v + 16) *p++ = *q++;
            const uint32_t a = s->peer_age_s;
            *p++ = ' '; *p++ = (char)FB_CH_DOT; *p++ = ' ';
            if(a < 60u){ q = "now"; while(*q) *p++ = *q++; }
            else if(a < 3600u){ p = ui_u32(p, a / 60u); q = " min"; while(*q) *p++ = *q++; }
            else { p = ui_u32(p, a / 3600u); *p++ = ' '; *p++ = 'h'; }
            *p = 0;
            const int fits = 4 + (int)lcd_aa_width(fb, FB_SMALL, lt, 0) + 6 <= 156 - (int)lcd_aa_width(fb, FB_SMALL, v, 0);
            if(fits || (s->armed && !msg)){ if(fits) hr_add(&h, FB_SMALL, 0, lc, lt); hr_add_r(&h, FB_SMALL, 0, HC_DIM, v, 156); }
            else hr_add(&h, FB_SMALL, 0, lc, lt);
        }
    }
    const uint32_t sig = hr_sig(&h, h_mix(0x33u, panel ? (uint32_t)pn.col | ((uint32_t)(uint16_t)pn.x << 16) : 0u) ^ (uint32_t)base);
    if(sig == g_home_sig[HS_ACT]) return;
    g_home_sig[HS_ACT] = sig; g_ui_n_home++;
    hr_draw(&h, HY_ACT, HH_ACT, base, HC_BG, panel ? &pn : 0);
    ui_rec(UI_R_BAND, &h);
}
/* ── the meter under the activity line: the RX level while a call arrives, the audio level while transmitting
 * (37 segments) ── */
static void home_meter(const ui_state *s, int ban_up){
    const int tx = !ban_up && s->tx, rx = !ban_up && !s->tx && s->rx_call;
    const uint16_t pcol = ban_up ? (g_ui_ban_lvl == UI_ERR ? HC_REDDK : HC_AMBDK) : tx ? HC_TXBG : rx ? HC_RXBG : 0u;
    const int panel = ban_up || tx || rx;
    const unsigned nseg = (153u - 6u + 1u) / 4u;
    const unsigned lvl = tx ? s->af_bar : rx ? s->rx_bar : 0u, on = (lvl * nseg + UI_BAR_SEG / 2u) / UI_BAR_SEG;
    const uint32_t sig = h_mix(h_mix(0x44u, (uint32_t)panel | ((uint32_t)tx << 1) | ((uint32_t)rx << 2) | ((uint32_t)pcol << 8)), on) | 1u;
    if(sig == g_home_sig[HS_MTR]) return;
    g_home_sig[HS_MTR] = sig; g_ui_n_home++;
    const lcd_panel pn = { HP_CALL.x, (int16_t)((int)HY_ACT + HP_CALL.y - (int)HY_MTR), HP_CALL.w, HP_CALL.h, pcol, HP_CALL.r };
    lcd_stream_begin(0, HY_MTR, LCD_W, HH_MTR);
    for(unsigned yy = 0; yy < HH_MTR; yy++)
        for(unsigned x = 0; x < LCD_W; x++){
            uint16_t c = (panel && lcd_in_rrect((int)x, (int)yy, &pn)) ? pcol : HC_BG;
            if((tx || rx) && yy >= 1u && yy <= 3u && x >= 6u && x <= 153u && ((x - 6u) & 3u) != 3u)
                c = ((x - 6u) / 4u < on) ? (tx ? HC_TXLIT : HC_RXLIT) : (tx ? HC_TXTRK : HC_RXTRK);
            lcd_stream_px(c);
        }
}
/* ── the soft keys: GREEN opens the menu; UP/DOWN step the channel (km_dispatch) — drawn arrows, not "^ V CH" ── */
static const ui_sprite SPR_UPDN = { 5, 12, { 0, 0, 0x04, 0x0E, 0x1F, 0, 0x1F, 0x0E, 0x04, 0, 0, 0 } };
static void home_softkeys(const uint8_t *fb){
    const unsigned wm = lcd_aa_width(fb, FB_SMALL, "Menu", 0), wc = lcd_aa_width(fb, FB_SMALL, "Channel", 0);
    const uint16_t x0 = (uint16_t)(80u - (wc + 14u) / 2u);
    hrow a, b; hr_init(&a, fb, (int)(22u - wm / 2u)); hr_add(&a, FB_SMALL, 0, HC_MID, "Menu");
    hr_init(&b, fb, 4); hr_add(&b, FB_SMALL, 0, HC_MID, "Channel");
    const uint32_t sig = hr_sig(&b, hr_sig(&a, 0x55u));
    if(sig == g_home_sig[HS_SK]) return;
    g_home_sig[HS_SK] = sig; g_ui_n_home++;
    lcd_fill_rect(0, HY_SKR, LCD_W, 1, HC_RULE);
    lcd_aa_box(fb, 0, HY_SK, x0, HH_SK, 9, HC_BG, 0, a.r, a.n);
    lcd_sprite(x0, HY_SK, SPR_UPDN.w, SPR_UPDN.h, SPR_UPDN.r, HC_MID, HC_BG);
    lcd_aa_box(fb, (uint16_t)(x0 + 5u), HY_SK, (uint16_t)(LCD_W - x0 - 5u), HH_SK, 9, HC_BG, 0, b.r, b.n);
    { hrow t; hr_init(&t, 0, 0); hr_add(&t, 0, 0, 0, "Menu       ^v Channel"); ui_rec(UI_SK_ROW, &t); }
}

static uint8_t g_ui_main_entered = 0;
/* Not inlined, for the panel thread's stack: inlined into ui_tick, every home painter's hrow scratch would be summed
 * into one 1,280 B frame (home_chan alone holds four hrows, 1,096 B); called, the painters' frames overlap. */
#define UI_NOINLINE __attribute__((noinline))
UI_NOINLINE static void ui_main(const ui_state *s){
    if(!g_ui_ready) return;
    if(!g_ui_main_entered){ g_ui_main_entered = 1; ui_invalidate(); }
    if(ui_take_foreign()) ui_invalidate();
    g_ui_frames++;                                 /* the blink phase; see ui_blink() */
    const uint8_t *fb = font_blob();
    const int fm = (s->mode && s->mode[0] == 'A' && s->mode[1] == 'N');
    /* a WARN/ERR notice takes the activity line while it is up, then expires (as ui_banner_overlay does in the menu) */
    const int ban_up = g_ui_ban_ms && ((DWT_CYCCNT - g_ui_ban_t0) / CYCLES_PER_MS) < g_ui_ban_ms;
    if(!ban_up) g_ui_ban_ms = 0;
#ifndef UI_FAULT_TOAST_STICKY      /* R-C3: uirender's toast check (the idle line returns to Listening) FAILS */
    if(g_ui_msg_up && ((DWT_CYCCNT - g_ui_msg_t0) / CYCLES_PER_MS) >= UI_TOAST_MS) g_ui_msg_up = 0;
#endif
    home_chan(fb, s, fm);
    home_hero(fb, s);
    home_ribbon(s);
    home_line1(fb, s, fm);
    home_line2(fb, s, fm);
    home_activity(fb, s, ban_up);
    home_meter(s, ban_up);
    home_softkeys(fb);
    /* rows 0-1, the status bar: one source per fact — what this screen shows comes from ui_state here, s->sb supplies
     * only what the board does not carry (time sync, data, GPS, battery, the clock) */
    { ui_status b; ui_sb_from(s, &b);
      ui_statusbar(&b);
      g_ui_sb_last = b; }
}

/* ── The two full-screen views About offers ───────────────────────────────────────────────
 * They live here, not in about.inc.c, for two reasons that agree: ui.inc.c is the only thing that draws on the
 * panel, and these two need nothing from the late subsystems about.inc.c exists to reach — only the palette, the
 * retained log, and splash_draw(). Keeping them here also lets uirender.c render the real painter instead of a copy,
 * which is the point of generating the README's screenshots from the firmware rather than drawing them.
 * Both claim the panel (ui_foreign, directly or via splash_draw) so the cell shadow knows its pixels are gone and
 * repaints in full when the view is dismissed. */
static void about_paint_logo(void) { splash_draw(); }   /* one logo implementation, the splash's */

static void about_paint_bootlog(void)
{
    ui_foreign();
    lcd_fill(g_ui_pal[UI_BG]);
    lcd_fill_rect(0, 0, LCD_W, 8, g_ui_pal[UI_HDR]);
    lcd_text(0, 0, "BOOT ERRORS", g_ui_pal[UI_WHT], g_ui_pal[UI_HDR]);
    if (!g_boot_err_tot) {
        /* the normal case, and it costs nothing to store */
        lcd_text(0, 24, "NONE - CLEAN BOOT", g_ui_pal[UI_HI], g_ui_pal[UI_BG]);
        lcd_text(0, 40, "SEE ABOUT FOR LIVE STATE", g_ui_pal[UI_DIM], g_ui_pal[UI_BG]);
        return;
    }
    for (unsigned r = 0; r < g_boot_err_n && r < BOOT_ERR_MAX; r++)
        lcd_text(0, (uint16_t)(20u + r * 10u), g_boot_err[r], g_ui_pal[UI_RED], g_ui_pal[UI_BG]);
    /* say so when more happened than was kept — a truncated list that looks complete is a lie */
    if (g_boot_err_tot > g_boot_err_n)
        lcd_text(0, (uint16_t)(20u + BOOT_ERR_MAX * 10u), "...MORE - SEE `FAULT`",
                 g_ui_pal[UI_AMB], g_ui_pal[UI_BG]);
    lcd_text(0, 110, "DETAIL: `FAULT` ON SERIAL", g_ui_pal[UI_DIM], g_ui_pal[UI_BG]);
}

/* The timestamped fault log, on the radio. The About > Faults INFO row shows only the count and the most-recent code;
 * this paints the g_fault ring (devcheck.inc.c) newest-first — one line per fault: E-code, context a/b, errcode (or
 * NR = no reply), and the uptime-ms it happened. Same mode-on-top-of-the-menu shape as the boot log; any key returns.
 * Rows are bounded to what fits; a "...MORE" line is shown (not hidden) when the ring holds more than the screen. */
#define FAULTLOG_ROWS 9
static void about_paint_faultlog(void)
{
    ui_foreign();
    lcd_fill(g_ui_pal[UI_BG]);
    lcd_fill_rect(0, 0, LCD_W, 8, g_ui_pal[UI_HDR]);
    lcd_text(0, 0, "FAULT LOG", g_ui_pal[UI_WHT], g_ui_pal[UI_HDR]);
    if (!g_fault_tot) {
        lcd_text(0, 24, "NONE - ALL CHECKS OK", g_ui_pal[UI_HI], g_ui_pal[UI_BG]);
        lcd_text(0, 40, "EVERY CHECKED OP SUCCEEDED", g_ui_pal[UI_DIM], g_ui_pal[UI_BG]);
        return;
    }
    static const char H[] = "0123456789ABCDEF";
    unsigned shown = 0;
    for (int n = 0; n < FAULT_RING && shown < FAULTLOG_ROWS; n++) {
        int i = (g_fault_w - 1 - n + 2 * FAULT_RING) % FAULT_RING;
        const fault_rec_t *e = &g_fault[i];
        if (!e->code) continue;
        char row[28], *q = row;
        *q++ = 'E'; *q++ = '-';
        *q++ = H[(e->code >> 12) & 0xF]; *q++ = H[(e->code >> 8) & 0xF];
        *q++ = H[(e->code >> 4)  & 0xF]; *q++ = H[e->code & 0xF];
        *q++ = ' ';
        *q++ = H[(e->a >> 4) & 0xF]; *q++ = H[e->a & 0xF];
        *q++ = '/';
        *q++ = H[(e->b >> 4) & 0xF]; *q++ = H[e->b & 0xF];
        *q++ = ' ';
        if (e->ec == 0xFF) { *q++ = 'N'; *q++ = 'R'; }
        else { *q++ = H[(e->ec >> 4) & 0xF]; *q++ = H[e->ec & 0xF]; }
        *q++ = ' ';
        q = ui_u32(q, e->ms); *q++ = 'M'; *q++ = 'S';   /* the LCD font is 0x20-0x5F (uppercase only) — lowercase renders blank */
        *q = 0;
        lcd_text(0, (uint16_t)(20u + shown * 10u), row, g_ui_pal[UI_RED], g_ui_pal[UI_BG]);
        shown++;
    }
    /* a truncated list that looks complete is a lie — say when the ring holds more than the screen shows */
    if (g_fault_tot > shown)
        lcd_text(0, (uint16_t)(20u + FAULTLOG_ROWS * 10u), "...MORE - `FAULT` ON SERIAL",
                 g_ui_pal[UI_AMB], g_ui_pal[UI_BG]);
}

/* Radio Check — its record is included here, beside its painter, for the reason the fault ring is: uirender.c renders
 * the real painter from fixtures, and ping_wire.inc.c — which fills it — is not in that host. */
#include "radiocheck.h"   /* the record, once — pingtshost includes the same header (P1) */

/* The Pair Radios wizard — one guided, self-explanatory screen per step. Two kinds of state, owned in two places
 * (R-U2):
 *   - the radio's (pairwiz.h, filled by pair_wire.inc.c): where the exchange is, why it failed, who answered;
 *   - the panel's own (g_pwui, below): which page the user is on before anything was asked of the radio — the
 *     start/join choice and the digits being typed. Nothing on those two pages touches the radio.
 * menu_render.inc.c routes the keys and decides when to paint; this only draws. full=0 redraws only the countdown
 * (in place, no fill — the no-flicker rule). */
#include "pairwiz.h"
static pairwiz_ui g_pwui;
static void pair_wiz_get(pair_wiz_view *v);      /* pair_wire.inc.c (later) */

/* the user-facing sentence for each failure (pairwiz.h PWZF_*); two lines of <= 25 chars */
static void pairwiz_fail_text(uint8_t why, uint8_t role, const char **a, const char **b)
{
    *b = "";
    switch (why) {
    case PWZF_CANCEL:    *a = "Pairing was cancelled."; break;
    case PWZF_NOPEER:    if (role) { *a = "No radio was found"; *b = "showing that code."; }
                         else      { *a = "No radio joined in time."; } break;
    case PWZF_OTHERCODE: *a = "A radio is pairing with"; *b = "a different code."; break;
    case PWZF_MISMATCH:  *a = "The code didn't match."; *b = "Check it and try again."; break;
    case PWZF_LOST:      *a = "The other radio stopped"; *b = "answering."; break;
    case PWZF_LOCKED:    *a = "Too many wrong codes."; *b = "Wait 5 minutes."; break;
    case PWZF_NOCLOCK:   *a = "The clock is not set, so"; *b = "the hop plan can't go."; break;
    case PWZF_PLAN:      if (role) { *a = "This radio refused the"; *b = "hop plan: update both."; }
                         else      { *a = "The hop plan was not"; *b = "taken by the other radio."; } break;
    case PWZF_MODE:      *a = "Could not switch to DMR"; *b = "for the pairing."; break;   /* it switches itself */
    case PWZF_UNDECIDED: *a = "Another pairing is"; *b = "undecided: finish it."; break;
    case PWZF_DMRID:     if (role) { *a = "This radio's DMR ID"; *b = "can't join: change it."; }
                         else      { *a = "That radio's DMR ID"; *b = "can't join: change it."; } break;
    case PWZF_NETFULL:   *a = "The net could not take"; *b = "another radio."; break;
    case PWZF_OLDVER:    *a = "The other radio runs an"; *b = "older version: update."; break;
    case PWZF_NOTMASTER: *a = "Only the net's master"; *b = "can invite a radio."; break;
    case PWZF_NONET:     *a = "This radio's net is not"; *b = "ready to invite yet."; break;
    default:             *a = "Could not start."; break;
    }
}
static void pairwiz_line(uint16_t y, const char *t, uint8_t col)
{ lcd_text(0, y, t, g_ui_pal[col], g_ui_pal[UI_BG]); }
/* soft keys, raw (a view owns the panel): the same zones as ui_softkeys; "" leaves a zone blank */
static void pairwiz_keys(const char *green, const char *red)
{
    unsigned gw = 0, rw = 0;
    while (green[gw]) gw++;
    while (red[rw]) rw++;
    lcd_fill_rect(0, 120, LCD_W, 8, g_ui_pal[UI_BG]);
    if (gw) lcd_text((uint16_t)((UI_SK_GREEN_C0 + (UI_SK_GREEN_W - gw) / 2u) * UI_CW), 120, green, g_ui_pal[UI_HI], g_ui_pal[UI_BG]);
    if (rw) lcd_text((uint16_t)((UI_SK_RED_C0 + (UI_SK_RED_W - rw) / 2u) * UI_CW), 120, red, g_ui_pal[UI_RED], g_ui_pal[UI_BG]);
}
static void pairwiz_head(const char *t)
{
    lcd_fill(g_ui_pal[UI_BG]);
    lcd_fill_rect(0, 0, LCD_W, 8, g_ui_pal[UI_HDR]);
    lcd_text(0, 0, t, g_ui_pal[UI_WHT], g_ui_pal[UI_HDR]);
}
/* "Waiting  52 s" — the one field that changes without a step change; fixed width so it overwrites itself */
static void pairwiz_left(uint16_t y, const char *what, uint32_t left_ms)
{
    char row[UI_COLS + 1], *q = row; const char *t = what;
    while (*t) *q++ = *t++;
    *q++ = ' '; *q++ = ' ';
    q = ui_u32(q, (left_ms + 999u) / 1000u);
    *q++ = ' '; *q++ = 's';
    while (q < row + 20) *q++ = ' ';
    *q = 0;
    pairwiz_line(y, row, UI_DIM);
}
static void pairwiz_who(char *out, const pair_wiz_view *v)   /* a name, or "radio 1234567" */
{
    char *q = out; const char *t;
    if (v->name[0]) { for (t = v->name; *t; ) *q++ = *t++; }
    else { for (t = "radio "; *t; ) *q++ = *t++; q = ui_u32(q, v->peer); }
    *q = 0;
}
/* "440.000" — the pairing channel as the user reads it off the other radio (kHz in, MHz with 3 decimals out) */
static char *pairwiz_khz(char *q, uint32_t khz)
{
    uint32_t f = khz % 1000u;
    q = ui_u32(q, khz / 1000u); *q++ = '.';
    *q++ = (char)('0' + f / 100u); *q++ = (char)('0' + (f / 10u) % 10u); *q++ = (char)('0' + f % 10u);
    *q = 0; return q;
}
/* what the pairing borrows, shown on the screens it runs under ("On 440.000 DMR Cc1 S1") */
static void pairwiz_on(uint16_t y, const pair_wiz_view *v)
{
    char w[UI_COLS + 1], *q = w; const char *t = "On ";
    while (*t) *q++ = *t++;
    q = pairwiz_khz(q, v->ch_khz);
    for (t = " DMR Cc1 S1"; *t; ) *q++ = *t++;
    *q = 0;
    pairwiz_line(y, w, UI_DIM);
}
/* the other radio's key arriving (#129 S4): "Receiving key  45%", blank until the first unit is parked. Painted on the
 * partial repaint too (it moves while the page stands), padded so a shorter figure leaves nothing behind. */
static void pairwiz_keybar(uint16_t y, uint8_t pct)
{
    char row[UI_COLS + 1], *q = row; const char *t = "Receiving key ";
    if (pct) {
        while (*t) *q++ = *t++;
        if (pct < 100u) *q++ = ' ';
        if (pct < 10u)  *q++ = ' ';
        q = ui_u32(q, pct);
        *q++ = '%';
    }
    while (q < row + 20) *q++ = ' ';
    *q = 0;
    pairwiz_line(y, row, pct >= 100u ? UI_HI : UI_WHT);
}
static void pairwiz_paint(int full)
{
    pair_wiz_view v;
    char w[UI_COLS + 1], *q;
    pair_wiz_get(&v);
    ui_foreign();
    /* the pairing channel, first — shown and editable, the same on both radios by the users' own reading; and what the
     * pairing will borrow, said before it borrows it. */
    if (g_pwui.page == PWUI_CHANNEL) {
        char w[UI_COLS + 1], *q;
        if (!full) return;
        pairwiz_head("PAIR RADIOS");
        pairwiz_line(16, "Pairing channel - set the", UI_WHT);
        pairwiz_line(26, "SAME on both radios:", UI_WHT);
        q = pairwiz_khz(w, v.ch_khz); { const char *t = " MHz"; while (*t) *q++ = *t++; } *q = 0;
        lcd_text2x(14, 40, w, g_ui_pal[UI_HI], g_ui_pal[UI_BG]);
        if (g_pwui.asked && v.ch_refused != g_pwui.ref0) pairwiz_line(60, "Not allowed on this radio", UI_RED);
        pairwiz_line(72, "For the pairing it uses", UI_DIM);
        pairwiz_line(82, "DMR, Cc 1, Slot 1 and no", UI_DIM);
        pairwiz_line(92, "hopping - all put back.", UI_DIM);
        pairwiz_line(106, "* change the channel", UI_DIM);
        pairwiz_keys("OK", "EXIT");
        return;
    }
    if (g_pwui.page == PWUI_CHEDIT) {
        unsigned i; char w[UI_COLS + 1], *q = w;
        for (i = 0; i < 6u; i++) { *q++ = i < g_pwui.n ? g_pwui.dig[i] : '_'; if (i == 2u) *q++ = '.'; }
        *q = 0;
        if (full) {
            pairwiz_head("PAIRING CHANNEL");
            pairwiz_line(16, "Type it in kHz, 6 digits", UI_WHT);
            pairwiz_line(26, "(e.g. 440000 = 440.000):", UI_WHT);
            pairwiz_line(80, "* deletes a digit", UI_DIM);
        }
        lcd_text2x(32, 46, w, g_ui_pal[UI_HI], g_ui_pal[UI_BG]);
        pairwiz_keys(g_pwui.n == 6u ? "SET" : "", "BACK");
        return;
    }
    if (g_pwui.page == PWUI_CHOOSE) {
        if (!full) return;
        pairwiz_head("PAIR RADIOS");
        pairwiz_line(16, "Is the other radio", UI_WHT);
        pairwiz_line(26, "already showing a code?", UI_WHT);
        lcd_text(0, 44, g_pwui.sel == 0 ? "> 1 No  - start here" : "  1 No  - start here",
                 g_ui_pal[g_pwui.sel == 0 ? UI_HI : UI_DIM], g_ui_pal[UI_BG]);
        lcd_text(0, 56, g_pwui.sel == 1 ? "> 2 Yes - join it" : "  2 Yes - join it",
                 g_ui_pal[g_pwui.sel == 1 ? UI_HI : UI_DIM], g_ui_pal[UI_BG]);
        if (v.can_invite)                         /* the net's master: bring another radio into this net */
            lcd_text(0, 68, g_pwui.sel == 2 ? "> 3 Invite to my net" : "  3 Invite to my net",
                     g_ui_pal[g_pwui.sel == 2 ? UI_HI : UI_DIM], g_ui_pal[UI_BG]);
        /* side by side the receiver overloads: pair at 2 to 3 metres */
        pairwiz_line(80, "Keep the radios 2-3 m", UI_DIM);
        pairwiz_line(90, "apart while pairing.", UI_DIM);
        pairwiz_keys("OK", "EXIT");
        return;
    }
    if (g_pwui.page == PWUI_ENTER) {
        unsigned i;
        q = w;
        for (i = 0; i < 6u; i++) { *q++ = i < g_pwui.n ? g_pwui.dig[i] : '_'; if (i == 2u) *q++ = ' '; }
        *q = 0;
        if (full) {
            pairwiz_head("JOIN");
            pairwiz_line(16, "Type the code shown on", UI_WHT);
            pairwiz_line(26, "the other radio:", UI_WHT);
            pairwiz_line(80, "* deletes a digit", UI_DIM);
        }
        lcd_text2x(32, 46, w, g_ui_pal[UI_HI], g_ui_pal[UI_BG]);
        pairwiz_keys(g_pwui.n == 6u ? "JOIN" : "", "BACK");
        return;
    }
    /* PWUI_FOLLOW — the radio's step. Until this radio's request has been applied it still shows its last exchange. */
    if (v.gen == g_pwui.gen_req) {
        if (!full) return;
        pairwiz_head("PAIR RADIOS");
        pairwiz_line(40, "Setting up the radio...", UI_DIM);   /* from FM this is the switch to DMR */
        pairwiz_keys("", "");
        return;
    }
    switch (v.step) {
    case PWZ_OFFER:
        if (full) {
            pairwiz_head(v.join ? "INVITE CODE" : "YOUR CODE");
            q = w; { unsigned i; for (i = 0; v.code[i] && i < 6u; i++) { *q++ = v.code[i]; if (i == 2u) *q++ = ' '; } } *q = 0;
            lcd_text2x(32, 14, w, g_ui_pal[UI_HI], g_ui_pal[UI_BG]);
            pairwiz_line(40, "On the other radio:", UI_WHT);
            pairwiz_line(50, "Menu > Security >", UI_WHT);
            pairwiz_line(60, "Pair Radios > OK > 2 Yes,", UI_WHT);   /* the wizard opens on the channel first */
            pairwiz_line(70, "and type this code.", UI_WHT);
            pairwiz_keys("", "CANCEL");
        }
        pairwiz_keybar(81, v.key_pct);              /* the joiner's reply carries its key: the share in so far */
        pairwiz_left(92, "Waiting", v.left_ms);
        if (full) pairwiz_on(104, &v);
        return;
    case PWZ_LISTEN:
        if (full) {
            pairwiz_head("JOINING");
            pairwiz_line(20, "Looking for the radio", UI_WHT);
            q = w; { const char *t = "showing "; while (*t) *q++ = *t++; }
            { unsigned i; for (i = 0; i < g_pwui.n && i < 6u; i++) { *q++ = g_pwui.dig[i]; if (i == 2u) *q++ = ' '; } }
            *q = 0;
            pairwiz_line(30, w, UI_WHT);
            pairwiz_keys("", "CANCEL");
        }
        pairwiz_keybar(42, v.key_pct);              /* the offer carries the initiator's key: the share in so far */
        pairwiz_left(54, "Searching", v.left_ms);
        if (full) pairwiz_on(70, &v);
        return;
    case PWZ_CONFIRM: case PWZ_PLAN:
        if (full) {
            pairwiz_head("CONNECTING");
            q = w; { const char *t = "+ Found "; while (*t) *q++ = *t++; } pairwiz_who(q, &v);
            pairwiz_line(20, w, UI_HI);
            pairwiz_line(34, v.matched ? "+ Codes match" : "  Checking the code...", v.matched ? UI_HI : UI_DIM);
            if (v.matched && !v.plan_follows && v.role == 0) pairwiz_line(48, "  No hop plan to share", UI_DIM);
            else pairwiz_line(48, v.plan_done ? "+ Hop plan shared" : "  Sharing hop plan...", v.plan_done ? UI_HI : UI_DIM);
            pairwiz_keys("", "CANCEL");
        }
        pairwiz_left(72, "Time left", v.left_ms);
        return;
    case PWZ_DONE:
        if (!full) return;
        pairwiz_head(v.join ? (v.role ? "JOINED" : "INVITED") : "PAIRED");
        q = w; { const char *t = v.join ? (v.role ? "Joined " : "Added to the net: ") : "Paired with "; while (*t) *q++ = *t++; }
        if (v.join && v.role) { const char *t = "the net of "; while (*t) *q++ = *t++; }
        pairwiz_who(q, &v);
        pairwiz_line(20, w, UI_HI);
        if (v.join) { q = w; { const char *t = "Member "; while (*t) *q++ = *t++; } q = ui_u32(q, v.idx); *q = 0;
                      pairwiz_line(28, w, UI_DIM); }
        if (v.save_failed) {                     /* in use, but a reboot brings back the old key */
            pairwiz_line(36, "In use, but NOT saved.", UI_RED);
            pairwiz_line(46, "A restart brings back", UI_RED);
            pairwiz_line(56, "the old key. Pair again.", UI_RED);
        } else {
            pairwiz_line(36, "Saved. Encrypted calls", UI_WHT);
            pairwiz_line(46, "and hopping now use", UI_WHT);
            pairwiz_line(56, "the new key.", UI_WHT);
        }
        if (!v.plan_follows) pairwiz_line(72, "No hop plan was shared.", UI_DIM);
        pairwiz_keys("DONE", "");
        return;
    case PWZ_FAIL: {
        const char *a, *b;
        if (!full) return;
        pairwiz_fail_text(v.fail, v.role, &a, &b);
        pairwiz_head("NOT PAIRED");
        pairwiz_line(20, a, UI_RED);
        pairwiz_line(30, b, UI_RED);
        pairwiz_line(50, "Nothing was changed.", UI_WHT);
        pairwiz_keys("TRY AGAIN", "EXIT");
        return; }
    default:
        if (!full) return;
        pairwiz_head("PAIR RADIOS");
        pairwiz_keys("", "EXIT");
        return;
    }
}

/* ═══ Radio Check — talk, and hear yourself played back ═══════
 * One screen for the range test and Who's Here. A card says what is happening now; under it the roster, three rows
 * at a time, each radio with its signal bars and its last result:
 *     ^97 v98   it held 97 % of your over, and 98 % of its echo came back        (a range test: PTT here, then listen)
 *     LOW       the lowest power that reached it                                 (# = the silent check: a power ramp)
 *     waiting / next / playing / no reply / no voice / off / busy / none kept / here / gone / no report (played back,
 *     unscored)
 * Keys: PTT talk (the over is an ordinary call; on release the radio asks for the echo) · GREEN Replay (the
 * highlighted radio, else every radio in turn) · # Silent check · UP/DOWN move the highlight · RED Back, or Stop
 * while a test runs.
 * Drawn in the main screen's language (the smoothed faces, hrow / hr_draw, a signature per region so an unchanged
 * region costs no panel writes); the status bar is left to ui_tick, which keeps it live while this view is up.
 * R-U2: the painter is handed a ui_rc_t — the gatherer (ui_tick.inc.c rc_gather) fills it from what the radio
 * publishes, and uirender.c draws the same painter from fixtures. Each sub-painter holds one hrow and is not inlined
 * (the panel thread's stack). */
#define UI_RC_ROWS 3u
enum { RC_K_RESULT = 0, RC_K_WAIT, RC_K_NEXT, RC_K_PLAY, RC_K_NOREPLY, RC_K_NOVOICE, RC_K_HERE, RC_K_OFF, RC_K_BUSY,
       RC_K_NOKEPT, RC_K_LEVEL, RC_K_GONE,
       RC_K_NORPT,     /* it played you back, and no copy of its report arrived: heard, not scored */
       RC_K__N };
enum { RC_S_READY = 0, RC_S_TALK, RC_S_ASK, RC_S_ECHO, RC_S_DONE, RC_S_SILENT, RC_S_FAILED };
typedef struct { char name[PNG_NAME + 1u]; uint8_t kind, bars, up, dn; } ui_rc_row;   /* RESULT: up / dn in %; LEVEL: up = the level */
typedef struct {
    uint8_t state;                      /* RC_S_* */
    uint8_t silent, replay;             /* which test the state belongs to: the silent check / a replay request */
    uint8_t nrow, sel;                  /* rows shown; the highlighted one (0xFF none) */
    uint8_t answered, expect;           /* k of N */
    uint8_t pct;                        /* the card's bar 0-100 (TALK: of 5 s; ECHO: of the echo); 0xFF none */
    uint8_t talk_ds;                    /* TALK: tenths of a second so far */
    uint8_t lvl;                        /* SILENT: the level being tried */
    uint8_t can_replay;
    char    who[PNG_NAME + 1u];         /* ECHO: who is playing; DONE: the radio the card explains (who_kind != RESULT) */
    uint8_t who_pct, who_kind;
    ui_rc_row row[UI_RC_ROWS];
} ui_rc_t;

#define UI_RC_NA 0xFFu                  /* a percentage with nothing to divide by: drawn "--", never "0" */
static uint32_t g_rc_sig[7];            /* title, card top, card low, three rows, soft keys: what each region last drew */
static char *rc_pct_s(char *q, uint8_t p){ if(p == UI_RC_NA){ *q++ = '-'; *q++ = '-'; *q = 0; return q; } q = ui_u32(q, p); *q = 0; return q; }
/* A full repaint blanks the text of record too. The glass is cleared by the fill; the record (g_ui_have, what `display
 * text` prints as what is on the glass) must not keep the rows this screen does not write, or a previous page's rows
 * stay under the card. Its own frame: an hrow is not small. */
UI_NOINLINE static void rc_rec_blank(void){
#ifndef UI_FAULT_RC_RECORD_STALE          /* R-C3: the record keeps the last screen's rows -> menurenderhost / uirender FAIL */
    hrow e; hr_init(&e, 0, 0); for(unsigned r = 2u; r < UI_ROWS; r++) ui_rec(r, &e);
#endif
}
static int rc_dirty(unsigned slot, const hrow *h, uint32_t seed){
    const uint32_t s = hr_sig(h, seed);
    if(s == g_rc_sig[slot]) return 0;
    g_rc_sig[slot] = s; return 1;
}
static char *rc_cat(char *q, const char *s){ while(*s) *q++ = *s++; *q = 0; return q; }
/* add s centred on cx */
static void hr_add_c(hrow *h, uint8_t face, uint16_t fg, const char *s, int cx){
    h->x = cx - (int)lcd_aa_width(h->fb, face, s, 0) / 2; (void)hr_add(h, face, 0, fg, s);
}
static void rc_arrow(int x, int y, int up, uint16_t col){
    for(int i = 0; i < 3; i++) lcd_fill_rect((uint16_t)(x + 2 - i), (uint16_t)(up ? y + i : y + 6 - i), (uint16_t)(1 + 2 * i), 1, col);
    lcd_fill_rect((uint16_t)(x + 2), (uint16_t)(up ? y + 3 : y), 1, 4, col);
}
UI_NOINLINE static void rc_title(const uint8_t *fb, const char *chip, uint16_t cfg, uint16_t ccol){
    hrow h; hr_init(&h, fb, 3); (void)hr_add(&h, FB_BIG, 0, HC_WHT, "Radio Check");
    const int cw = (int)lcd_aa_width(fb, FB_SMALL, chip, 0) + 10, cx = (int)LCD_W - 2 - cw;
    h.x = cx + 5; (void)hr_add(&h, FB_SMALL, 0, cfg, chip);
    if(!rc_dirty(0, &h, ccol)) return;
    { const lcd_panel p = { (int16_t)cx, 2, (uint16_t)cw, 12, ccol, 3 };
      lcd_fill_rect(0, 15, LCD_W, 1, HC_RULE);
      hr_draw(&h, 16, 15, 12, HC_BG, &p); }
    hr_init(&h, 0, 0); (void)hr_add(&h, 0, 0, 0, "Radio Check  "); (void)hr_add(&h, 0, 0, 0, chip); ui_rec(2, &h);
}
/* the card: a big line, then a small one — or (legend) the two lines that say what a row's two figures mean */
UI_NOINLINE static void rc_card(const uint8_t *fb, const char *big, const char *small, uint16_t col, uint16_t fg, uint16_t sfg,
                                int pct, uint16_t bon, int legend){
    hrow h;
    hr_init(&h, fb, 0); hr_add_c(&h, FB_BIG, fg, big, (int)LCD_W / 2);
    if(rc_dirty(1, &h, col)){ const lcd_panel p = { 2, 0, (uint16_t)(LCD_W - 4u), 41, col, 5 }; hr_draw(&h, 32, 18, 14, HC_BG, &p); ui_rec(4, &h); }
    hr_init(&h, fb, 0);
    if(legend){ h.x = 34; (void)hr_add(&h, FB_SMALL, 0, HC_HI, "% they heard of you"); }
    else hr_add_c(&h, FB_SMALL, sfg, small, (int)LCD_W / 2);
    if(!rc_dirty(2, &h, (uint32_t)col ^ ((uint32_t)(pct + 1) << 16) ^ (legend ? 0x80000000u : 0u))) return;
    { const lcd_panel p = { 2, -18, (uint16_t)(LCD_W - 4u), 41, col, 5 }; hr_draw(&h, 50, 23, legend ? 8 : 9, HC_BG, &p); }
    ui_rec(6, &h);
    if(legend){
        const lcd_run r = { "% you heard of them", 0, HC_HI, FB_SMALL, 0 };
        lcd_aa_box(fb, 34, 60, 120, 11, 8, col, 0, &r, 1);
        rc_arrow(24, 52, 1, HC_MID); rc_arrow(24, 62, 0, HC_MID);
    } else if(pct >= 0){
        const uint16_t w = (uint16_t)(LCD_W - 28u), f = (uint16_t)((uint32_t)w * (uint32_t)(pct > 100 ? 100 : pct) / 100u);
        lcd_fill_rect(14, 65, w, 4, HC_BG);
        if(f) lcd_fill_rect(14, 65, f, 4, bon);
    }
}
UI_NOINLINE static void rc_row(const uint8_t *fb, unsigned i, const ui_rc_row *r, int sel){
    static const char *const KT[RC_K__N] = { "", "waiting", "next", "playing", "no reply", "no voice", "here", "off", "busy",
                                             "none kept", "", "gone", "no report" };
    const uint16_t y = (uint16_t)(75u + 13u * i);
    hrow h; char a[5], b[5];
    hr_init(&h, fb, 20);
    if(!r){ if(rc_dirty(3u + i, &h, 0x77u)){ lcd_fill_rect(0, y, LCD_W, 13, HC_BG); hr_init(&h, 0, 0); ui_rec(9u + 2u * i, &h); } return; }
    const uint8_t k = r->kind < RC_K__N ? r->kind : RC_K_GONE;
    const char *t = k == RC_K_LEVEL ? png_lvl_ui(r->up) : KT[k];
    (void)hr_add(&h, FB_SMALL, 0, (k == RC_K_NOREPLY || k == RC_K_GONE) ? HC_DIM : HC_WHT, r->name);
    if(k == RC_K_RESULT){
        (void)rc_pct_s(a, r->up); (void)rc_pct_s(b, r->dn);
        h.x = 107; (void)hr_add(&h, FB_SMALL, 0, HC_HI, a); h.x = 136; (void)hr_add(&h, FB_SMALL, 0, HC_HI, b);
    } else hr_add_r(&h, FB_SMALL, 0, (k == RC_K_NEXT || k == RC_K_PLAY) ? HC_TEAL : k == RC_K_LEVEL ? HC_HI
                                     : (k == RC_K_WAIT || k == RC_K_HERE || k == RC_K_GONE) ? HC_DIM : HC_AMB, t, 156);
    if(!rc_dirty(3u + i, &h, (uint32_t)r->bars | (sel ? 0x100u : 0u) | ((uint32_t)k << 12))) return;
    { const lcd_panel p = { 1, 0, (uint16_t)(LCD_W - 2u), 13, HC_RXBG, 3 }; hr_draw(&h, y, 13, 9, HC_BG, sel ? &p : 0); }
    for(unsigned n = 0; n < 4u; n++){ const uint16_t bh = (uint16_t)(3u + 2u * n);
        lcd_fill_rect((uint16_t)(4u + 3u * n), (uint16_t)(y + 10u - bh), 2, bh, n < r->bars ? HC_HI : HC_RULE); }
    if(k == RC_K_RESULT){ rc_arrow(100, (int)y + 3, 1, HC_MID); rc_arrow(129, (int)y + 3, 0, HC_MID); }
    /* the text of record: the name, then what the row says */
    hr_init(&h, 0, 0); (void)hr_add(&h, 0, 0, 0, sel ? ">" : " "); (void)hr_add(&h, 0, 0, 0, r->name); (void)hr_add(&h, 0, 0, 0, "  ");
    if(k == RC_K_RESULT){ (void)hr_add(&h, 0, 0, 0, "^"); (void)hr_add(&h, 0, 0, 0, a); (void)hr_add(&h, 0, 0, 0, " v"); (void)hr_add(&h, 0, 0, 0, b); }
    else (void)hr_add(&h, 0, 0, 0, t);
    ui_rec(9u + 2u * i, &h);
}
UI_NOINLINE static void rc_softkeys(const uint8_t *fb, const char *l, int ldim, const char *c, const char *r){
    hrow h; hr_init(&h, fb, 0);
    if(l) hr_add_c(&h, FB_SMALL, ldim ? HC_DIM : HC_MID, l, 27);
    if(c) hr_add_c(&h, FB_SMALL, HC_DIM, c, 80);
    if(r) hr_add_c(&h, FB_SMALL, HC_MID, r, 133);
    if(!rc_dirty(6, &h, 0x51u)) return;
    lcd_fill_rect(0, HY_SKR, LCD_W, 1, HC_RULE);
    hr_draw(&h, HY_SK, HH_SK, 9, HC_BG, 0);
    hr_init(&h, 0, 0);
    if(l){ (void)hr_add(&h, 0, 0, 0, l); (void)hr_add(&h, 0, 0, 0, "   "); }
    if(c){ (void)hr_add(&h, 0, 0, 0, c); (void)hr_add(&h, 0, 0, 0, "   "); }
    if(r) (void)hr_add(&h, 0, 0, 0, r);
    ui_rec(UI_SK_ROW, &h);
}
UI_NOINLINE static void ui_paint_rc(const ui_rc_t *v, int full){
    const uint8_t *fb = font_blob();
    char big[32], chip[12], *q; const char *small = "";
    uint16_t col = HC_RULE, fg = HC_WHT, sfg = HC_HI, cfg = HC_HI, ccol = HC_RULE, bon = HC_TEAL;
    int pct = -1, legend = 0, busy = 0;
    ui_foreign();
    if(full){ lcd_fill_rect(0, 15, LCD_W, (uint16_t)(LCD_H - 15u), HC_BG); for(unsigned i = 0; i < 7u; i++) g_rc_sig[i] = 0; g_ui_sb_sig = 0;
              rc_rec_blank(); }
    big[0] = chip[0] = 0;
    switch(v->state){
    case RC_S_TALK:
        q = rc_cat(big, "Talking  "); q = ui_u32(q, v->talk_ds / 10u); *q++ = '.'; q = ui_u32(q, v->talk_ds % 10u); rc_cat(q, " s");
        small = "the first 5 s come back"; col = HC_REDDK; bon = HC_RED; pct = v->pct; rc_cat(chip, "TALK"); cfg = HC_WHT; ccol = HC_RED; busy = 2;
        break;
    case RC_S_ASK:
        if(v->replay) rc_cat(big, "Asking for a replay");
        else { q = rc_cat(big, "Asking "); q = ui_u32(q, v->expect); rc_cat(q, v->expect == 1u ? " radio" : " radios"); }
        small = "they answer one at a time"; col = HC_AMBDK; fg = sfg = HC_AMB; rc_cat(chip, v->replay ? "REPLAY" : "ASKING"); cfg = HC_BG; ccol = HC_AMB; busy = 1;
        break;
    case RC_S_ECHO:
        q = rc_cat(big, v->who);
        if(v->who_pct == UI_RC_NA) rc_cat(q, " answered");          /* no over of ours to measure it against */
        else { q = rc_cat(q, " heard "); q = ui_u32(q, v->who_pct); rc_cat(q, " %"); }
        small = "playing you back"; col = HC_TEALDK; pct = v->pct;
        q = rc_cat(chip, "ECHO "); q = ui_u32(q, (uint32_t)v->answered); *q++ = '/'; *ui_u32(q, v->expect) = 0; cfg = HC_BG; ccol = HC_TEAL; busy = 1;
        break;
    case RC_S_SILENT:
        q = rc_cat(big, "Silent check  "); rc_cat(q, png_lvl_ui(v->lvl));
        small = "no voice: the power steps up"; col = HC_AMBDK; fg = sfg = HC_AMB; rc_cat(chip, "SILENT"); cfg = HC_BG; ccol = HC_AMB; busy = 1;
        break;
    case RC_S_FAILED:
        rc_cat(big, "Not sent"); small = "not paired, or the key was refused"; col = HC_REDDK; rc_cat(chip, "FAILED"); cfg = HC_WHT; ccol = HC_RED;
        break;
    case RC_S_DONE:
        q = ui_u32(chip, v->answered); q = rc_cat(q, " OF "); *ui_u32(q, v->expect) = 0;
        if(!v->answered){ rc_cat(big, "No reply"); small = "no paired radio answered"; col = HC_AMBDK; fg = sfg = HC_AMB; cfg = HC_BG; ccol = HC_AMB; }
        else if(v->who_kind != RC_K_RESULT && v->who[0]){
            q = rc_cat(big, v->who);
            rc_cat(q, v->who_kind == RC_K_NOVOICE ? ": no voice" : v->who_kind == RC_K_OFF ? ": replies off"
                    : v->who_kind == RC_K_BUSY ? ": busy" : v->who_kind == RC_K_NORPT ? ": no report" : ": none kept");
            small = v->who_kind == RC_K_NOVOICE ? "it got the request, not you" : v->who_kind == RC_K_OFF ? "its Range Replies is off"
                  : v->who_kind == RC_K_BUSY ? "try again in a moment" : v->who_kind == RC_K_NORPT ? "played you back, unscored"
                  : "talk first, then Replay";
            col = HC_AMBDK; fg = sfg = HC_AMB; cfg = HC_BG; ccol = HC_AMB;
        } else {
            q = ui_u32(big, v->answered); q = rc_cat(q, " of "); q = ui_u32(q, v->expect); rc_cat(q, " answered");
            if(v->silent) small = "the lowest power that reached"; else legend = 1;
        }
        break;
    default:
        rc_cat(big, "Hold PTT and talk"); small = "each radio plays you back"; rc_cat(chip, "READY");
        break;
    }
    rc_title(fb, chip, cfg, ccol);
    rc_card(fb, big, small, col, fg, sfg, pct, bon, legend);
    for(unsigned i = 0; i < UI_RC_ROWS; i++) rc_row(fb, i, i < v->nrow ? &v->row[i] : 0, v->sel == i);
    if(busy == 2) rc_softkeys(fb, 0, 0, 0, 0);
    else if(busy) rc_softkeys(fb, 0, 0, 0, "Stop");
    else rc_softkeys(fb, "Replay", !v->can_replay, "# Silent", "Back");
}

/* ═══ Tools — read-only views over what the radio already publishes (R-U2); Who's Here is part of Radio Check ═════
 * Each paints its chrome once (`full`) and then only overwrites its own fixed-width fields, so a live
 * refresh never clears the panel (no flicker). Data comes in a struct the gatherer (ui_tick.inc.c) fills,
 * so uirender draws the same painters from fixtures. */
static void ui_view_chrome(const char *title){
    ui_foreign();
    lcd_fill(g_ui_pal[UI_BG]);
    lcd_fill_rect(0, 0, LCD_W, 8, g_ui_pal[UI_HDR]);
    lcd_text(0, 0, title, g_ui_pal[UI_WHT], g_ui_pal[UI_HDR]);
}
/* a fixed-width field: `s` left-aligned and padded with spaces to `w` cells, so old text is overwritten */
static void ui_field(uint16_t x, uint16_t y, unsigned w, const char *s, uint8_t fg, uint8_t bg){
    char b[UI_COLS + 1]; unsigned i = 0;
    if(w > UI_COLS) w = UI_COLS;
    for(; i < w && s && s[i]; i++) b[i] = s[i];
    for(; i < w; i++) b[i] = ' ';
    b[w] = 0;
    lcd_text(x, y, b, g_ui_pal[fg], g_ui_pal[bg]);
}

/* ── Channels: the memory channels in slot order — Quick > Channel and Chan Set > Channels. A row: the
 * channel number, '*' on the one in use, its name, its Rx frequency and D(MR)/F(M). The cursor row is marked '>' and bright.
 * UP/DOWN move the cursor, GREEN uses the channel under it, RED goes back. Editing is Chan Set's (it edits the channel in use). */
#define UI_CHL_ROWS 8u
typedef struct { const char *name; uint32_t khz; uint8_t slot, fm, inuse; } ui_chl_row;
/* rows = ONLY the visible window (rows[0] is the `top`-th channel); n = channels stored, cur = the cursor's index in that order */
typedef struct { const ui_chl_row *rows; unsigned nvis, n, top, cur; } ui_chl_t;
static void ui_paint_chanlist(const ui_chl_t *c, int full){
    char b[UI_COLS + 1]; char *p; unsigned r;
    if(full){
        ui_view_chrome("CHANNELS");
        lcd_text((uint16_t)((UI_SK_GREEN_C0 + (UI_SK_GREEN_W - 3u) / 2u) * UI_CW), 120, "USE", g_ui_pal[UI_HI], g_ui_pal[UI_BG]);
        lcd_text((uint16_t)((UI_SK_CENTRE_C0 + (UI_SK_CENTRE_W - 3u) / 2u) * UI_CW), 120, "^ V", g_ui_pal[UI_DIM], g_ui_pal[UI_BG]);
        lcd_text((uint16_t)((UI_SK_RED_C0 + (UI_SK_RED_W - 4u) / 2u) * UI_CW), 120, "BACK", g_ui_pal[UI_MID], g_ui_pal[UI_BG]);
    }
    p = b; p = ui_u32(p, c->n); { const char *t = " OF 64"; while(*t) *p++ = *t++; } *p = 0;
    { unsigned n = 0; while(b[n]) n++;
      lcd_fill_rect(66, 0, (uint16_t)(LCD_W - 66u), 8, g_ui_pal[UI_HDR]);
      lcd_text((uint16_t)(LCD_W - n * UI_CW), 0, b, g_ui_pal[UI_WHT], g_ui_pal[UI_HDR]); }
    for(r = 0; r < UI_CHL_ROWS; r++){
        uint16_t y = (uint16_t)(12u + r * 13u);
        if(r >= c->nvis){ lcd_fill_rect(0, y, LCD_W, 12, g_ui_pal[UI_BG]); continue; }
        const ui_chl_row *e = &c->rows[r];
        const int sel = (c->top + r == c->cur);
        uint8_t fg = sel ? UI_HI : UI_MID;
        p = b; *p++ = sel ? '>' : ' ';
        { unsigned n = (unsigned)cs_no_of_slot(e->slot);   /* chanrec.h, the one conversion */ *p++ = n >= 10u ? (char)('0' + n / 10u) : ' '; *p++ = (char)('0' + n % 10u); }
        *p++ = e->inuse ? '*' : ' '; *p = 0;
        ui_field(0, (uint16_t)(y + 2u), 4, b, e->inuse ? UI_AMB : fg, UI_BG);
        ui_field(4u * UI_CW, (uint16_t)(y + 2u), 12, e->name, fg, UI_BG);
        p = ui_khz(b, e->khz); *p = 0;
        ui_field(17u * UI_CW, (uint16_t)(y + 2u), 8, b, fg, UI_BG);
        ui_field(25u * UI_CW, (uint16_t)(y + 2u), 1, e->fm ? "F" : "D", e->fm ? UI_AMB : UI_MID, UI_BG);
    }
}

/* ── Signal meter (Tools > Signal Meter). The received signal in dB above this radio's cal anchor — the same
 * radio_rssi_rel() the status bar's bars and `rf cal` use, never a second conversion. Not dBm: the anchor is per-unit
 * and unmapped to absolute power, and the screen says so. The bar runs 0..UI_SIG_SPAN dB; a white tick holds the peak
 * since the view opened. */
#define UI_SIG_X0    4u
#define UI_SIG_W   152u
typedef struct { int16_t rel, peak; uint8_t rx_call; uint32_t khz; const char *mode; } ui_sig_t;
static uint16_t ui_sig_x(int16_t v){
    if(v <= 0) return 0u;
    if(v >= UI_SIG_SPAN) return UI_SIG_W;
    return (uint16_t)(((uint32_t)v * UI_SIG_W) / (uint32_t)UI_SIG_SPAN);
}
static char *ui_sdb(char *p, int16_t v){ *p++ = v < 0 ? '-' : '+'; p = ui_u32(p, (uint32_t)(v < 0 ? -v : v)); *p = 0; return p; }
static void ui_paint_signal(const ui_sig_t *g, int full){
    char b[UI_COLS + 1]; char *p;
    if(full){
        ui_view_chrome("SIGNAL METER");
        lcd_text(0, 48, "DB ABOVE THIS RADIO'S CAL", g_ui_pal[UI_DIM], g_ui_pal[UI_BG]);
        for(int t = 0; t <= UI_SIG_SPAN; t += 20){                  /* scale ticks every 20 dB */
            uint16_t x = (uint16_t)(UI_SIG_X0 + ui_sig_x((int16_t)t) - (t ? 1u : 0u));
            lcd_fill_rect(x, 78, 1, 3, g_ui_pal[UI_DIM]);
        }
        lcd_text(UI_SIG_X0, 82, "0", g_ui_pal[UI_DIM], g_ui_pal[UI_BG]);
        lcd_text((uint16_t)(UI_SIG_X0 + UI_SIG_W - 2u * UI_CW), 82, "80", g_ui_pal[UI_DIM], g_ui_pal[UI_BG]);
        lcd_text((uint16_t)((UI_SK_RED_C0 + (UI_SK_RED_W - 4u) / 2u) * UI_CW), 120, "BACK", g_ui_pal[UI_MID], g_ui_pal[UI_BG]);
    }
    p = ui_sdb(b, g->rel); { const char *t = " DB"; while(*t) *p++ = *t++; } *p = 0;
    { char w[9]; unsigned i = 0; for(; b[i] && i < 8u; i++) w[i] = b[i]; for(; i < 8u; i++) w[i] = ' '; w[8] = 0;
      lcd_text2x(8, 20, w, g_ui_pal[UI_HI], g_ui_pal[UI_BG]); }
    ui_sb_sig(130, 22, ui_sig_bars(g->rel));
    {   uint16_t lit = ui_sig_x(g->rel), pk = ui_sig_x(g->peak);
        lcd_fill_rect(UI_SIG_X0, 62, lit, 14, g_ui_pal[UI_LIT]);
        if(lit < UI_SIG_W) lcd_fill_rect((uint16_t)(UI_SIG_X0 + lit), 62, (uint16_t)(UI_SIG_W - lit), 14, g_ui_pal[UI_BAR]);
        if(pk) lcd_fill_rect((uint16_t)(UI_SIG_X0 + pk - 1u), 60, 2, 18, g_ui_pal[UI_WHT]); }
    p = b; { const char *t = "PEAK "; while(*t) *p++ = *t++; } p = ui_sdb(p, g->peak);
    { const char *t = " DB"; while(*t) *p++ = *t++; } *p = 0;
    ui_field(0, 94, UI_COLS, b, UI_MID, UI_BG);
    p = b; p = ui_khz(p, g->khz); *p++ = ' '; { const char *t = g->mode ? g->mode : ""; while(*t && (p - b) < 16) *p++ = *t++; } *p = 0;
    ui_field(0, 106, 17, b, UI_DIM, UI_BG);
    ui_field(18u * UI_CW, 106, 8, g->rx_call ? "IN CALL" : "NO CALL", g->rx_call ? UI_HI : UI_DIM, UI_BG);
}

/* ═══ FM Radio — Tools > FM Radio. The frequency large, the volume, and whether the tuner ACKed. ═══ */
/* The gatherer (ui_tick.inc.c fmradio_paint) fills this from the tuner's own status. */
typedef struct {
    uint16_t f10k;          /* 10 kHz units, 8750..10800 */
    uint8_t  vol;           /* knob level 0..15 (0 = gate closed) */
    int8_t   nak;           /* last tune's NAKs; -1 = not tuned */
    uint8_t  scan, callmute, st_ok, rssi, station, stereo;
} ui_fm_t;
static void ui_paint_fmradio(const ui_fm_t *f, int full){
    char b[UI_COLS + 1]; char *p;
    if(full){
        ui_view_chrome("FM RADIO");
        lcd_text(0, 62, "UP/DOWN 50KHZ  GREEN SCAN", g_ui_pal[UI_DIM], g_ui_pal[UI_BG]);
        lcd_text((uint16_t)((UI_SK_RED_C0 + (UI_SK_RED_W - 4u) / 2u) * UI_CW), 120, "BACK", g_ui_pal[UI_MID], g_ui_pal[UI_BG]);
    }
    p = ui_u32(b, f->f10k / 100u); *p++ = '.'; *p++ = (char)('0' + (f->f10k % 100u) / 10u); *p++ = (char)('0' + f->f10k % 10u); *p = 0;
    { char w[8]; unsigned i = 0; for(; b[i] && i < 7u; i++) w[i] = b[i]; for(; i < 7u; i++) w[i] = ' '; w[7] = 0;
      lcd_text2x(8, 24, w, g_ui_pal[UI_HI], g_ui_pal[UI_BG]); }
    lcd_text(120, 32, "MHZ", g_ui_pal[UI_MID], g_ui_pal[UI_BG]);
    /* the tuner's signal: a 12-segment bar (x 4..76 px) over RSSI 0..60 dBuV, and the number beside it.
     * Note: ui_field's x is in pixels, its width in cells. */
    { unsigned segs = f->st_ok ? (f->rssi >= 60u ? 12u : f->rssi / 5u) : 0u;
      for(unsigned k = 0; k < 12u; k++)
          lcd_fill_rect((uint16_t)(4u + k * 6u), 46, 4, 8, g_ui_pal[k < segs ? (f->station ? UI_HI : UI_MID) : UI_DIM]);
      p = b; { const char *t = "RSSI "; while(*t) *p++ = *t++; } p = ui_u32(p, f->st_ok ? f->rssi : 0u); *p = 0;
      ui_field(82, 46, 13, b, UI_MID, UI_BG); }
    p = b; { const char *t = "VOL "; while(*t) *p++ = *t++; } p = ui_u32(p, f->vol); *p = 0;
    ui_field(0, 82, 7, b, f->vol ? UI_MID : UI_AMB, UI_BG);
    ui_field(48, 82, 18, f->stereo ? "STEREO" : (f->station ? "MONO" : ""), UI_MID, UI_BG);
    ui_field(0, 96, UI_COLS,
             f->nak > 0 ? "NO TUNER - NAK" : f->nak < 0 ? "NOT TUNED" : f->callmute ? "PAUSED - CALL" :
             f->scan ? "SCANNING..." : f->vol == 0u ? "VOLUME AT 0" : f->station ? "STATION" : "NO STATION",
             f->nak != 0 ? UI_AMB : (f->station && !f->scan ? UI_HI : UI_MID), UI_BG);
}

/* ═══ Hop View — Hopping > Hop View, full screen ═════════════════
 * Every channel of the set as a bar: height = how much evidence (voice frames heard on it), colour = the verdict (dark
 * none yet / green clean / amber poor — ui_hopq_class). A white mark under the live channel, a caret under the cursor,
 * and the cursor channel's own numbers in the box. Upcoming hops are never drawn.
 * Data comes in a struct the gatherer fills (ui_tick.inc.c), so uirender draws the same painter from fixtures. */
typedef struct {
    uint32_t n;                         /* channels in the set (bars drawn for up to UI_HV_MAX) */
    uint32_t live, cursor;              /* channel indices */
    uint32_t lo_khz, hi_khz, hops;
    uint32_t (*khz_of)(uint32_t idx);   /* a channel's frequency (the gatherer's hop_freq_hz/1000) */
    int      (*q_of)(uint32_t idx, uint16_t *frames, uint16_t *dec);   /* -1 = not tracked */
} ui_hopview_t;
#define UI_HV_X0   4u
#define UI_HV_W  152u
#define UI_HV_TOP 12u
#define UI_HV_H   30u
static uint16_t ui_hv_x(const ui_hopview_t *h, uint32_t khz){
    uint32_t span = h->hi_khz > h->lo_khz ? h->hi_khz - h->lo_khz : 0u;
    if(!span) return (uint16_t)(UI_HV_X0 + UI_HV_W / 2u);
    if(khz <= h->lo_khz) return UI_HV_X0;
    if(khz >= h->hi_khz) return (uint16_t)(UI_HV_X0 + UI_HV_W - 1u);
    return (uint16_t)(UI_HV_X0 + ((khz - h->lo_khz) * (UI_HV_W - 1u)) / span);
}
static void ui_hv_text_k(char *p, uint32_t khz){ p = ui_khz(p, khz); *p = 0; }
/* Chrome once, then only what moved, each pixel written once (a whole-panel fill per refresh would blink the view
 * twice a second). `full` (the view was opened, or the hop set changed) draws the chrome; a refresh rewrites:
 *   · each bar column whose composite changed, as one 1x30 streamed window (no clear underneath);
 *   · the live/cursor marker band, only when either moved, streamed once;
 *   · the text lines as fixed-width fields (padding overwrites the old text in the same pass).
 * One bar per pixel column, defined: a large set puts many channels in one of the 152 columns (bp_total can be
 * thousands). A column shows the tallest evidence among its channels, in the worst verdict among them
 * (poor > clean > none), so a poor channel is never hidden behind a clean neighbour (draw order must not decide). */
static uint8_t  g_ui_hv_col[UI_HV_W];   /* the column last drawn: height (bits 0-4) | class+1 (bits 5-6); 0 = never */
static uint32_t g_ui_hv_mk = 0xFFFFFFFFu;   /* last live | cursor x drawn */
static void ui_paint_hopview(const ui_hopview_t *h, int full)
{
    char b[28]; char *p; uint32_t i, maxf = 1u, nclean = 0, npoor = 0, nnew = 0; uint16_t fr, dc;
    static uint32_t set_sig;
    uint32_t ss = h->n ^ (h->lo_khz << 7) ^ (h->hi_khz << 13);
    if(ss != set_sig){ set_sig = ss; full = 1; }
    if(full){
        ui_foreign();
        lcd_fill(g_ui_pal[UI_BG]);
        lcd_fill_rect(0, 0, LCD_W, 8, g_ui_pal[UI_HDR]);
        lcd_text(0, 0, "HOP VIEW", g_ui_pal[UI_WHT], g_ui_pal[UI_HDR]);
        for(i = 0; i < UI_HV_W; i++) g_ui_hv_col[i] = 0u;
        g_ui_hv_mk = 0xFFFFFFFFu;
        if(!h->n){ lcd_text(0, 40, "NO HOP SET ARMED", g_ui_pal[UI_AMB], g_ui_pal[UI_BG]);
                   lcd_text(0, 56, "HOPPING > HOPPING TO ARM", g_ui_pal[UI_DIM], g_ui_pal[UI_BG]); }
        else {
            lcd_fill_rect(UI_HV_X0, UI_HV_TOP - 2u, UI_HV_W, 1, g_ui_pal[UI_DIM]);
            ui_hv_text_k(b, h->lo_khz); lcd_text(0, 52, b, g_ui_pal[UI_DIM], g_ui_pal[UI_BG]);
            ui_hv_text_k(b, h->hi_khz); { unsigned n = 0; while(b[n]) n++; lcd_text((uint16_t)(LCD_W - n * UI_CW), 52, b, g_ui_pal[UI_DIM], g_ui_pal[UI_BG]); }
            lcd_fill_rect(0, 92, LCD_W, 22, g_ui_pal[UI_HDR]);       /* the cursor channel's box */
            /* soft keys, raw (a view owns the panel): the same three zones as ui_softkeys */
            lcd_text((uint16_t)((UI_SK_CENTRE_C0 + (UI_SK_CENTRE_W - 8u) / 2u) * UI_CW), 120, "^ V MOVE", g_ui_pal[UI_DIM], g_ui_pal[UI_BG]);
            lcd_text((uint16_t)((UI_SK_RED_C0 + (UI_SK_RED_W - 4u) / 2u) * UI_CW), 120, "BACK", g_ui_pal[UI_MID], g_ui_pal[UI_BG]);
        }
    }
    if(!h->n) return;
    /* the header's channel counter, right-aligned in a fixed 10-cell field (header bar colour) */
    p = b; *p++='C'; *p++='H'; *p++=' '; p = ui_u32(p, h->live + 1u); *p++='/'; p = ui_u32(p, h->n); *p = 0;
    { char f[11]; unsigned n = 0, k; while(b[n]) n++; if(n > 10u) n = 10u;
      for(k = 0; k < 10u - n; k++) f[k] = ' ';
      for(unsigned j = 0; j < n; j++) f[k + j] = b[j];
      f[10] = 0; lcd_text((uint16_t)(LCD_W - 10u * UI_CW), 0, f, g_ui_pal[UI_WHT], g_ui_pal[UI_HDR]); }
    /* the bars: one composite per column (see above), drawn only where it changed */
    for(i = 0; i < h->n; i++) if(h->q_of(i, &fr, &dc) == 0 && fr > maxf) maxf = fr;
    { uint8_t ch[UI_HV_W], cc[UI_HV_W];
      for(i = 0; i < UI_HV_W; i++){ ch[i] = 0u; cc[i] = 0u; }        /* cc: 0 none, 1 new, 2 clean, 3 poor */
      for(i = 0; i < h->n; i++){
          unsigned x = (unsigned)(ui_hv_x(h, h->khz_of(i)) - UI_HV_X0), bh = 2u; uint8_t k = 1u;
          if(h->q_of(i, &fr, &dc) == 0){
              uint8_t c = ui_hopq_class(fr, dc);
              if(c == 2u){ k = 3u; npoor++; } else if(c == 1u){ k = 2u; nclean++; } else nnew++;
              if(fr) bh = (uint16_t)(2u + ((uint32_t)fr * (UI_HV_H - 2u)) / maxf);
          } else nnew++;
          if(x >= UI_HV_W) continue;
          if(bh > ch[x]) ch[x] = (uint8_t)bh;
          if(k > cc[x]) cc[x] = k;
      }
      static const uint8_t CCOL[4] = { UI_BG, UI_HDR, UI_BAR, UI_AMB };
      for(i = 0; i < UI_HV_W; i++){
          uint8_t code = (uint8_t)(ch[i] | (cc[i] << 5));
          if(code == g_ui_hv_col[i]) continue;                      /* this column did not change */
          g_ui_hv_col[i] = code;
          lcd_stream_begin((uint16_t)(UI_HV_X0 + i), UI_HV_TOP, 1, UI_HV_H);
          for(unsigned y = 0; y < UI_HV_H; y++) lcd_stream_px(g_ui_pal[y >= UI_HV_H - ch[i] ? CCOL[cc[i]] : UI_BG]);
      } }
    /* the live mark (2 rows) and the cursor caret (3 rows) under the bars: one 160x6 band, when either moved */
    { uint16_t lx = ui_hv_x(h, h->khz_of(h->live)), cx = ui_hv_x(h, h->khz_of(h->cursor));
      uint32_t mk = ((uint32_t)lx << 16) | cx;
      if(mk != g_ui_hv_mk){
          g_ui_hv_mk = mk;
          uint16_t l0 = (uint16_t)(lx ? lx - 1u : lx), c3 = (uint16_t)(cx ? cx - 1u : cx), c5 = (uint16_t)(cx > 1u ? cx - 2u : 0u);
          lcd_stream_begin(0, UI_HV_TOP + UI_HV_H + 1u, LCD_W, 6u);
          for(unsigned y = 0; y < 6u; y++) for(uint16_t x = 0; x < LCD_W; x++){
              uint8_t c = UI_BG;
              if((y == 0u || y == 1u) && x >= l0 && x < l0 + 3u) c = UI_WHT;      /* the live channel */
              else if(y == 3u && x == cx) c = UI_HI;                             /* the caret */
              else if(y == 4u && x >= c3 && x < c3 + 3u) c = UI_HI;
              else if(y == 5u && x >= c5 && x < c5 + 5u) c = UI_HI;
              lcd_stream_px(g_ui_pal[c]);
          }
      } }
    p = b; { const char *t = "LIVE "; while(*t) *p++ = *t++; } p = ui_khz(p, h->khz_of(h->live));
    { const char *t = "  HOPS "; while(*t) *p++ = *t++; } p = ui_u32(p, h->hops); *p = 0;
    ui_field(0, 66, UI_COLS, b, UI_MID, UI_BG);
    p = b; { const char *t = "CLEAN "; while(*t) *p++ = *t++; } p = ui_u32(p, nclean);
    { const char *t = " POOR "; while(*t) *p++ = *t++; } p = ui_u32(p, npoor);
    { const char *t = " NEW "; while(*t) *p++ = *t++; } p = ui_u32(p, nnew); *p = 0;
    ui_field(0, 78, UI_COLS, b, npoor ? UI_AMB : UI_DIM, UI_BG);
    p = b; *p++='C'; *p++='H'; *p++=' '; p = ui_u32(p, h->cursor + 1u); *p++=' '; *p++=' '; p = ui_khz(p, h->khz_of(h->cursor)); *p = 0;
    ui_field(2, 94, UI_COLS - 1u, b, UI_WHT, UI_HDR);
    if(h->q_of(h->cursor, &fr, &dc) < 0){ ui_field(2, 104, UI_COLS - 1u, "NOT TRACKED", UI_DIM, UI_HDR); }
    else {
        uint8_t c = ui_hopq_class(fr, dc);
        p = b;
        if(!fr){ const char *t = "NOT YET USED"; while(*t) *p++ = *t++; }
        else { p = ui_u32(p, fr); { const char *t = " FRAMES "; while(*t) *p++ = *t++; }
               p = ui_u32(p, (uint32_t)dc * 100u / fr); *p++ = '%';
               { const char *t = c == 2u ? " POOR" : c == 1u ? " CLEAN" : " FEW"; while(*t) *p++ = *t++; } }
        *p = 0;
        ui_field(2, 104, UI_COLS - 1u, b, c == 2u ? UI_AMB : UI_MID, UI_HDR);
    }
}

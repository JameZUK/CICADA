/* uirender.c — render the radio's actual screens to PPM, on the host.
 *
 * Why: the docs need pictures of what the firmware puts on the panel. A hand-drawn mockup, or a renderer carrying its own
 * copy of the font and layout, is a second source of truth for what the radio looks like — it can only drift, and a
 * drifted picture is a stale annotation with better production values. So the pictures are generated from the shipped
 * code or not at all.
 *
 * How it stays honest: nothing here draws. It runs the real st7735.c — the real 5x7 font, the real lcd_text glyph loop,
 * the real lcd_fill_rect clipping — and the real ui.inc.c / splash.inc.c / menu stack, and consumes the ST7735 command
 * stream those produce (CASET 0x2A / RASET 0x2B / RAMWR 0x2C). It is a tiny panel emulator, not a re-implementation. A
 * wrong window or a short pixel run therefore shows up as a misplaced glyph rather than being quietly absorbed, and the
 * emulator asserts on a write outside the addressed window.
 *
 * What is necessarily not real: the content. ui_main() takes a caller-filled ui_state by design (see ui.inc.c's header:
 * "callers hand in a filled ui_state"), so the values below are a plausible operating snapshot, chosen to exercise the
 * widgets — bars part-lit, encryption armed, a fault pending. The layout, font, colours and widget behaviour are the
 * firmware's own. Radio names in the fixtures are neutral placeholders (R-1A2B, R-3C4D, R-5E6F).
 *
 * It also runs the flicker gate (incremental repaints = a fresh paint, no transient pixels) and the menu row-fit check.
 * Each emit() names its screen as a string literal: check_screens_fresh.py derives its list from those literals.
 *
 * Run: make screens   ->  PPM via this, then PNG via tools/ppm2png.py -> assets/screens/
 */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>

#include "lcdemu.h"   /* the panel emulator, shared with aahost.c */

/* ── the four symbols ui.inc.c needs that live elsewhere in the amalgamation ─────────────────────── */
static uint32_t g_fake_cyc = 0;
#define DWT_CYCCNT     (g_fake_cyc += 60000u)   /* a monotonic cycle counter: 1 ms per read */
#define CYCLES_PER_MS  60000u
static void tone_error(void)  { }
static void tone_notify(void) { }
static int  streq(const char *a, const char *b) { return strcmp(a, b) == 0; }
/* devcheck.inc.c is not linked into this host renderer (it drags the codec/SCT device-check spine), but ui.inc.c's
 * boot_err_add() calls boot_step_failed() — devcheck's bump of the boot-fault count — so a stub stands in. The fault ring
 * itself (fault_rec_t, g_fault[], g_fault_w, g_fault_tot) is declared in ui.inc.c and arrives with the include below;
 * about_paint_faultlog() renders it and this file's main() fills a few rows so the screenshot shows a populated log. */
static unsigned g_boot_faults;
static void boot_step_failed(const char *what) { (void)what; g_boot_faults++; }
/* settings.inc.c's Radio Name control reaches radio_id.inc.c, which is a flash unit this host does not want. The renders
 * never edit the name, so a fixed pair is enough — and it is honest: the screen shows whatever rid_get_name() returns,
 * which on a real radio is the persisted name. */
static void rid_get_name(char *out, unsigned n) { snprintf(out, n, "CICADA-01"); }
static int  rid_set_name(const char *n) { (void)n; return 1; }
/* settings_store.inc.c's, which pulls in the whole flash stack. Not an empty stub: the shadow's defaults render as
 * `RADIO SET 0` and `VOICE FUNC 0%` in the submenu summaries, and a legitimate state is not the same as a representative
 * one. It seeds the same plausible operating snapshot the About and FH stubs use. Defined below the includes because it
 * needs menu_set(). */
static void settings_sync_from_radio(void);

/* ── the live-value providers the menu's INFO rows read ─────────────────────────────────────────
 * These live in mode_dmr.inc.c and phonebook.inc.c, units that would drag the RFIC and the burst transport into a host
 * build. The values are a plausible operating snapshot, like the ui_state the main screen is rendered from — chosen so the
 * rows show what they look like with real content. 17 hops per call is a figure measured on hardware, so the screenshot
 * shows a state the radios have actually been in. */
static int      fh_enabled(void)  { return 1; }
static int      fh_shown(void)    { return 1; }   /* the scenes' DMR state */
static uint32_t fh_channels(void) { return 16u; }
static uint32_t fh_hops(void)     { return 17u; }
/* the screenshots render a healthy radio, so no band refusals. The BAND SPLIT row is exercised by menurenderhost, which
 * can set it. */
static uint32_t fh_bandrej(void)  { return 0u; }
static uint32_t fh_last_khz(void) { return 439875u; }
static unsigned pb_count(void)    { return 3u; }
static unsigned pb_present(void)  { return 2u; }
static const char *pb_recent_name(void) { return "CICADA-02"; }
/* the shared band plan. Like the FH stubs above, these are a state the radios can really be in rather than invented
 * filler: the three shipped presets (VHF 145.0-145.5 x40, UHF 433.0-434.0 x80, UHF 440.0-442.0 x160) with two enabled =
 * 240 channels, a radio that is MASTER at term 1, and a fixed digest so the screenshot is deterministic — a digest that
 * moved every run would make every regenerated screenshot a diff, and `make screens` is checked into the repo. The Time
 * row fixture is what the formatter shows when following a peer named R-5E6F, two hops from the master. */
static void bp_menu_set(char *out)    { const char *v = "2R X 240CH"; while(*v) *out++ = *v++; *out = 0; }
static void bp_menu_role(char *out)   { const char *v = "MASTER T1";  while(*v) *out++ = *v++; *out = 0; }
static void ts_menu_status(char *out) { const char *v = "SYNC R2 R-5E6";  while(*v) *out++ = *v++; *out = 0; }
static void bp_menu_digest(char *out) { const char *v = "7A3F91C4";   while(*v) *out++ = *v++; *out = 0; }

#include "st7735.c"
/* the font tables, as the radio reads them from its flash window: the committed blob (assets/fonts/cicada_a.fnt), loaded
 * once by main(); 0 = no tables, which the fallback scenes set to render the 5x7 layout the radio shows before
 * `provision font=1`. */
static uint8_t g_host_fontbuf[32768];
static const uint8_t *g_host_font;
static const uint8_t *font_blob(void){ return g_host_font; }
static void host_font_load(void){
    FILE *f = fopen("../../assets/fonts/cicada_a.fnt", "rb");
    if (!f) { printf("uirender FAIL: cannot open ../../assets/fonts/cicada_a.fnt\n"); exit(1); }
    memset(g_host_fontbuf, 0xFF, sizeof g_host_fontbuf);
    size_t n = fread(g_host_fontbuf, 1, sizeof g_host_fontbuf, f); fclose(f);
    if (n < 64u || memcmp(g_host_fontbuf, "CFN1", 4)) { printf("uirender FAIL: cicada_a.fnt is not a CFN1 blob\n"); exit(1); }
    g_host_font = g_host_fontbuf;
}
static inline uint32_t mon_irq_save(void) { return 0u; }          /* ui_notify copies under PRIMASK on the radio */
static inline void mon_irq_restore(uint32_t pm) { (void)pm; }
#include "ui.inc.c"
#include "splash.inc.c"
#include "menu.inc.c"
#include "chan_name_stub.h"   /* the channel name seam */
#include "settings.inc.c"
/* the rows whose values come from rf/sct/rtc_hop. This harness proves the renderer routes each row to the right provider,
 * so a fixed plausible value per accessor is the right fidelity — the real ones live in units a host build does not
 * include. */
static uint32_t g_h_khz = 439875u; static int g_h_rtc = 1; static uint32_t g_h_secs = 27312u;
static int         rtc_running(void)     { return g_h_rtc; }
static uint32_t    rtc_read(void)        { return g_h_secs; }

static uint32_t g_ui_offthread;                    /* the painters' thread check: one thread on the host */
static int ui_panel_mine(void) { return 1; }
#include "menu_render.inc.c"

/* menu_paint_now dispatches to every full-screen view; the live ones are painted by ui_tick.inc.c, which this harness does
 * not include (it renders them through their ui_paint_* painters directly). The wizard's key handler repaints through
 * menu_paint_now, so they need a definition — never called by these scenes. */
static void hopview_paint(void) {}
static void rc_paint(void) {}                           /* the scene below paints it through ui_paint_rc directly */
static int  rc_key(const char *name) { (void)name; return 0; }
static void signal_paint(void)  {}
static void fmradio_paint(void) {}
static void chanlist_paint(void) {}   /* the scene below paints it through ui_paint_chanlist directly */
/* the radio's published pairing state — a fixture per screen (pair_wire.inc.c fills it on the radio) */
static pair_wiz_view g_ur_pw;
static void pair_wiz_get(pair_wiz_view *v) { *v = g_ur_pw; }
static void reset_panel(void);   /* below */
/* one wizard screen: the panel's page + the radio's state, drawn by the real painter */
static void pw_shot(uint8_t page, uint8_t step, uint8_t fail, uint8_t role)
{
    reset_panel();
    memset(&g_pwui, 0, sizeof g_pwui); memset(&g_ur_pw, 0, sizeof g_ur_pw);
    g_pwui.page = page;
    g_ur_pw.step = step; g_ur_pw.fail = fail; g_ur_pw.role = role; g_ur_pw.gen = 7u; g_pwui.gen_req = 6u;
    g_ur_pw.peer = 0x105E6Fu; memcpy(g_ur_pw.name, "R-5E6F", 7);
    memcpy(g_ur_pw.code, "481920", 7);
    g_ur_pw.left_ms = 52000u;
    g_ur_pw.ch_khz = 440000u;   /* the pairing channel the screens show (the default) */
    g_menu_view = MV_PAIR;
}

/* The snapshot the stub above promises. Values match the rest of the harness: CICADA-01 on 439.875, provisioned with a DMR
 * id, encryption armed — a radio mid-deployment rather than out of the box. Each fixture is drained as it is set: the
 * command queue holds SETQ_N-1 = 7, and an 8th would be refused as "queue full" (the hop scene would draw Freq Hop off).
 * Only the shadow matters here. */
static void fx(uint8_t id, uint32_t v) { set_cmd c; (void)menu_set(id, v); while (settings_cmd_pop(&c)) {} }
static void settings_sync_from_radio(void)
{
    fx(SET_RADIO_ID, 1000001u);
    fx(SET_BACKLIGHT, 2u);      /* "30S" */
    fx(SET_SQUELCH, 5u);
    fx(SET_TX_POWER, 2u);      /* "High Power" */
    fx(SET_ENCRYPT, 1u);
    fx(SET_COLOUR_CODE, 1u);
    fx(SET_MIC_GAIN, 3u);      /* the Radio page's Mic Level: the stock level 3 */
    fx(SET_ANA_MIC, 4u);       /* a different FM level, so the FM shot shows Mic Level following the mode */
    fx(SET_MIC_GATE, 1u);      /* the radio's default (On): the fixture starts every setting at 0, which would show it Off */
    fx(SET_ENH_SOUND, 1u);     /* the radio's default (Mic Enhance, sct.inc.c ENH_SOUND_DEFAULT): 0 would show Normal */
    fx(SET_FH_EN, 1u); fx(SET_FH_MODE, 1u);   /* Freq Hop on; the Hopping row: Slow (a menu open syncs it from the radio) */
    fx(SET_FREQ, 439875u);  /* the channel, as the main screen shows */
    /* the radio's defaults for the rows the Display, Keys & PTT, Time & GPS and Hopping > Advanced pages show (each one's
     * initialiser in the firmware); 0 would show them all Off */
    fx(SET_SCREEN_FX, 1u);                         /* Live (ui.inc.c g_ui_fx) */
    fx(SET_PTT_BUSY, 1u);                          /* Busy Hold On (panel.inc.c g_ptt_busy) */
    fx(SET_TALK_PERMIT, 1u);                       /* After Hold (panel.inc.c g_talk_permit) */
    fx(SET_TIME_SYNC, 1u);                         /* On (timesync_wire.inc.c g_ts_on) */
    fx(SET_AUTO_SYNC, 2u);                         /* 10 Min (timesync_wire.inc.c TS_AUTO_DEFAULT) */
    fx(SET_GPS, 1u);                               /* On (rf.inc.c g_gps_on) */
    fx(SET_RX_NIBGUARD, 1u);                       /* Garble Mute On (mode_dmr.inc.c g_rx_nibguard) */
    fx(SET_TX_LEADIN, TXLEAD_FULL);                /* TX Lead-in Full (rtc_hop.inc.c g_tx_leadin) */
}

/* ── the About page's values. about.inc.c reads sct.inc.c, devcheck, radio_id, rtc_hop, gps and bt directly, which is why
 * it is the last unit in the firmware and why a host render cannot include it. A plausible snapshot, like the ui_state the
 * main screen is drawn from — and deliberately one with a fault pending and the baseband read, because those are the rows
 * worth seeing populated. */
static unsigned plan_menu_count(void){ return 3u; }   /* the Hop Plan page's Range row: plan_menu.inc.c on target */
static int plan_menu_unsent(void){ return 0; }   /* the Send to Net row's "Not sent" (#111): plan_menu.inc.c on target */
static const char *about_info(uint8_t id, char *buf)
{
    char *p = buf;
    switch (id) {
    case INF_AB_BUILD:  return "CA990328";
    case INF_AB_DATE:   return "2026-09-07";
    case INF_AB_SCT:    return "V2.01.07BA";
    case INF_AB_RADIO:  return "CICADA-01";
    case INF_AB_DMRID:  return "1000001";
    case INF_AB_UPTIME: return "02:14:07";
    case INF_AB_CLOCK:  return "LSE FINE";
    case INF_AB_FAULTS: return "E-0701 X1";
    case INF_AB_RF:     return "1846 OK";
    case INF_AB_LINKS:  return "GPS+ BT-";
    case INF_AB_MEM:    return "3412B MSP";
    default: (void)p; return "";
    }
}

/* ── output ──────────────────────────────────────────────────────────────────────────────────────── */
/* counted, not asserted: a hardcoded count would report a new scene as produced while its PNG never was. */
static unsigned g_emitted;

static void emit(const char *name)
{
    g_emitted++;
    char path[256];
    snprintf(path, sizeof path, "%s/%s.ppm", getenv("OUTDIR") ? getenv("OUTDIR") : ".", name);
    FILE *f = fopen(path, "wb");
    if (!f) { fprintf(stderr, "cannot write %s\n", path); exit(1); }
    fprintf(f, "P6\n%d %d\n255\n", FB_W, FB_H);
    for (int y = 0; y < FB_H; y++)
        for (int x = 0; x < FB_W; x++) {
            uint16_t p = g_fb[y][x];                    /* RGB565 -> 8:8:8, replicating high bits */
            int r = (p >> 11) & 0x1F, g = (p >> 5) & 0x3F, b = p & 0x1F;
            fputc((r << 3) | (r >> 2), f);
            fputc((g << 2) | (g >> 4), f);
            fputc((b << 3) | (b >> 2), f);
        }
    fclose(f);
    printf("  %-14s -> %s\n", name, path);
}

static void trk_begin(void){ memcpy(g_snap, g_fb, sizeof g_fb); memset(g_dev, 0, sizeof g_dev); g_trk = 1; }
static unsigned trk_end(void){
    unsigned n = 0; g_trk = 0;
    for (int y = 0; y < FB_H; y++) for (int x = 0; x < FB_W; x++) if (g_dev[y][x] && g_fb[y][x] == g_snap[y][x]) n++;
    return n;
}

/* Hop View fixtures */
static uint32_t rd_hv_khz(uint32_t i){ return 433000u + i * 125u / 10u; }
static int rd_hv_q(uint32_t i, uint16_t *fr, uint16_t *dc){
    if (i >= 80u) return -1;
    if (i >= 70u) { *fr = 0; *dc = 0; return 0; }
    *fr = (uint16_t)(40u + (i * 37u) % 90u);
    *dc = (i == 22u || i == 23u || i == 61u) ? (uint16_t)(*fr * 6u / 10u) : (uint16_t)(*fr - (i % 3u));
    return 0;
}
static int rd_hv_q2(uint32_t i, uint16_t *fr, uint16_t *dc){      /* later evidence: more frames, 40 turned poor */
    int r = rd_hv_q(i, fr, dc);
    if (r == 0 && i < 70u) { *fr = (uint16_t)(*fr + 15u); if (i == 40u) *dc = (uint16_t)(*fr / 2u); else *dc = (uint16_t)(*dc + 15u); }
    return r;
}
static void reset_panel(void)
{
    memset(g_fb, 0, sizeof g_fb);
    memset(g_ui_want, 0, sizeof g_ui_want);
    memset(g_ui_have, 0, sizeof g_ui_have);
    memset(g_ui_dirty, 0, sizeof g_ui_dirty);
    g_ui_ready = 0; g_ui_reserved = 0; g_ui_foreign = 0; g_ui_main_entered = 0;
    g_ui_freq_last[0] = 0;
    g_ui_msg[0] = g_ui_ban[0] = 0;
    g_ui_ban_ms = 0;                  /* a banner's timer too: one scene's warning must not draw its box into the next */
    g_ui_boot_row = UI_BOOT_TOP; g_ui_boot_on = 0; g_ui_boot_tot = 0;
    g_ui_boot_step_row = UI_BOOT_TOP; g_ui_boot_open = 0;

    g_boot_err_n = 0; g_boot_err_tot = 0;
    lcd_init();
}

/* Walk the menu tree by label, the way an operator would: step down to the named row, then OK if it descends. Navigating
 * by label rather than by index means a scene keeps pointing at the page it names when the tree is reordered, instead of
 * silently capturing a different one. Returns 0 if a label is not found, so a stale path fails the render rather than
 * emitting a plausible screenshot of the wrong page. */
static int menu_nav(const char *const *path, unsigned depth)
{
    reset_panel();
    ui_boot_begin("994a1f71", "CICADA-01", 0);
    ui_boot_end();
    menu_init(&g_menu); menu_open(&g_menu, 1000u); menu_screen_enter();
    for (unsigned k = 0; k < depth; k++) {
        unsigned n = menu_cur_page(&g_menu)->n, i;
        for (i = 0; i < n && strcmp(menu_cur_item(&g_menu)->label, path[k]); i++)
            menu_key_press(&g_menu, MK_DOWN, 1100u + i);
        if (strcmp(menu_cur_item(&g_menu)->label, path[k])) {
            printf("FAIL: menu_nav could not find \"%s\"\n", path[k]);
            return 0;
        }
        if (menu_cur_item(&g_menu)->type == MI_SUBMENU) menu_key_press(&g_menu, MK_OK, 1200u);
    }
    menu_paint_now();
    return 1;
}


/* a row fits when its label, MR_GAP and the value — in the face menu_render's mr_val_face gives it — end by MR_VAL_X1 */
static int mr_row_fits(const uint8_t *fb, unsigned wl, const char *v)
{
    return 6 + (int)wl + MR_GAP + (int)lcd_aa_width(fb, mr_val_face(fb, wl, v), v, 0) <= MR_VAL_X1;
}

/* one Radio Check scene: the status bar ui_tick keeps live on the radio (transmitting / receiving as given), then the screen */
static void rd_rc_scene(const ui_rc_t *v, uint8_t tx, uint8_t data)
{
    ui_status st = { .sig_bars = 3, .tx = tx, .enc = 1, .hop = 1, .sync = UI_SYNC_OK, .data = data,
                     .gps = UI_GPS_FIX, .batt = 4, .pwr = 2, .clock = "13:57" };
    reset_panel(); ui_boot_begin("994a1f71", "CICADA-01", 0); ui_boot_end();
    lcd_fill(HC_BG); g_ui_sb_sig = 0; ui_statusbar(&st);
    /* The text of record follows the glass. The screen is opened from the Tools page, whose rows are still in the record; a
     * full repaint must leave none of them (else `>RADIO CHECK` and ` HOP VIEW` would sit under the card). Planted here in
     * every row below the status bar; after the paint the rows this screen never writes must be blank. */
    for (unsigned r = 2u; r < UI_ROWS; r++) for (unsigned c = 0; c < UI_COLS; c++) g_ui_have[r][c].ch = (uint8_t)'#';
    ui_paint_rc(v, 1);
    { static const uint8_t UNWRITTEN[] = { 3, 5, 7, 8, 10, 12, 14 };
      for (unsigned k = 0; k < sizeof UNWRITTEN; k++) for (unsigned c = 0; c < UI_COLS; c++)
          if (g_ui_have[UNWRITTEN[k]][c].ch != (uint8_t)' ') {
              printf("uirender FAIL: Radio Check left the last screen's text in record row %u (col %u = '%c')\n",
                     (unsigned)UNWRITTEN[k], c, g_ui_have[UNWRITTEN[k]][c].ch); exit(1); }
      { int any = 0; for (unsigned c = 0; c < UI_COLS; c++) any |= g_ui_have[2][c].ch == (uint8_t)'R';
        if (!any) { printf("uirender FAIL: Radio Check wrote no title into record row 2\n"); exit(1); } } }
}

int main(void)
{
    printf("uirender: the radio's own draw code, 160x128 RGB565\n");
    host_font_load();

    /* lowercase must fold, not blank: an lcd_text that mapped every byte outside the uppercase font to a space would show
     * `R- 5e6` for a radio named `R-5e6f`. Same pixels for "d" and "D", and not the pixels of a space — or the build
     * fails. */
    {   uint16_t a[8][6], b[8][6], sp[8][6]; int diff = 0, blank = 1;
        reset_panel(); lcd_text(0, 0, "d", 0xFFFF, 0x0000);
        for (int y = 0; y < 8; y++) for (int x = 0; x < 6; x++) a[y][x] = g_fb[y][x];
        reset_panel(); lcd_text(0, 0, "D", 0xFFFF, 0x0000);
        for (int y = 0; y < 8; y++) for (int x = 0; x < 6; x++) b[y][x] = g_fb[y][x];
        reset_panel(); lcd_text(0, 0, " ", 0xFFFF, 0x0000);
        for (int y = 0; y < 8; y++) for (int x = 0; x < 6; x++) sp[y][x] = g_fb[y][x];
        for (int y = 0; y < 8; y++) for (int x = 0; x < 6; x++) { if (a[y][x] != b[y][x]) diff = 1; if (a[y][x] != sp[y][x]) blank = 0; }
        if (diff || blank) { printf("uirender FAIL: lcd_text(\"d\") is not drawn as \"D\" (%s)\n", blank ? "blank" : "different"); return 1; }
        printf("  lowercase folds: lcd_text \"d\" == \"D\" (#264)\n"); }

    /* 1. CICADA SPLASH — the quiet boot path (no key held) */
    reset_panel();
    ui_boot_begin("a4679a75", "CICADA-01", 0);
    emit("splash");

    /* 2. BOOT LOG — the verbose path, what holding MENU at power-on shows. The step names and the notes are main.c's own, in
     *    main.c's order. */
    reset_panel();
    ui_boot_begin("994a1f71", "CICADA-01", 1);
    ui_boot_note("KEY HELD", "MENU", UI_HI);
    ui_boot_step("CAL LOAD");    ui_boot_done(1);
    ui_boot_note("AT1846S", "1846 OK", UI_HI);
    ui_boot_step("USB CDC");     ui_boot_done(1);
    ui_boot_step("CHAN + CFG");  ui_boot_done(1);
    ui_boot_step("CLOCK + GPS");
    ui_boot_note("RTC", "LSE 32768", UI_HI);
    ui_boot_done(1);
    emit("bootlog");

    /* 3. THE MAIN SCREEN: one scene per state. Content is a plausible snapshot (see the header); the layout, the type, the
     *    colours and every widget are the firmware's own. */
    {   ui_state s;
#define MAIN_BEGIN() do { reset_panel(); ui_boot_begin("994a1f71", "CICADA-01", 0); ui_boot_end(); memset(&s, 0, sizeof s); \
        s.mode = "DMR"; s.armed = 1; s.enc = 1; s.cc = 1; s.ts = 1; s.grp = 1; s.tg = 9; s.rid = "CICADA-01"; \
        s.pwr_lvl = 3; s.pwr_auto = 0; \
        s.sb = (ui_status){ .sync = UI_SYNC_OK, .data = UI_DATA_IDLE, .gps = UI_GPS_SEARCH, .batt = 4, .clock = "13:57" }; } while (0)
        /* (a) a fixed encrypted channel, idle: who was heard last, and how long ago */
        MAIN_BEGIN(); s.khz = 440000; s.chan = "UHF 440"; s.chan_no = 13;
        s.peer = "CICADA-02"; s.peer_heard = 1; s.peer_age_s = 130;
        ui_main(&s); emit("main");
        /* (b) receiving a burst-FH call: the live frequency (held 250 ms), the last 16 hops on the ribbon, the measured rate */
        MAIN_BEGIN(); s.khz = 417480; s.chan = "BFH UHF"; s.chan_no = 14; s.rx_call = 1; s.rx_secs = 12; s.rx_bar = 9;
        s.rssi_rel = 40; s.sig_bars = ui_sig_bars(40); s.peer = "CICADA-02"; s.peer_heard = 1;
        s.hop_on = 1; s.hop_n = 2000; s.hop_idx = 1034; s.hop_burst = 2; s.hop_every = 1; s.hop_bands = "UHF"; s.hop_rate = 17;
        { static const uint16_t idx[16] = { 51, 1712, 388, 1290, 905, 1977, 233, 1530, 640, 1101, 1850, 12, 777, 1403, 260, 1303 };
          for (unsigned k = 0; k < 16u; k++) s.hop_bs_x[k] = (uint8_t)ui_bs_x(idx[k], 2000, UI_RIB_W);
          s.hop_bs_n = 16; }
        ui_main(&s); emit("main_burst_live");
        /* (c) transmitting on 8 s FH: the red panel, the audio meter, where the radio is in its set */
        MAIN_BEGIN(); s.khz = 452560; s.chan = "FH UHF"; s.chan_no = 15; s.tx = 1; s.tx_secs = 5; s.af_bar = 7; s.af_pct = 55;
        s.hop_on = 1; s.hop_n = 2000; s.hop_idx = 1313; s.hop_bands = "UHF";
        s.hop_bs_n = 1; s.hop_bs_x[0] = (uint8_t)ui_bs_x(1313, 2000, UI_RIB_W);
        s.sb.sync = UI_SYNC_MASTER;
        { ui_state idle = s; idle.tx = 0; idle.af_bar = 0; ui_main(&idle); }       /* settled, then the key-up transition */
        ui_main(&s); emit("main_tx");
        /* (d) a burst-FH channel between calls: the rendezvous it listens on, READY */
        MAIN_BEGIN(); s.khz = 461840; s.chan = "BFH UHF"; s.chan_no = 14;
        s.hop_on = 1; s.hop_n = 2000; s.hop_idx = 1546; s.hop_burst = 1; s.hop_every = 1; s.hop_bands = "UHF";
        s.hop_bs_n = 1; s.hop_bs_x[0] = (uint8_t)ui_bs_x(1546, 2000, UI_RIB_W);
        s.peer = "CICADA-02"; s.peer_heard = 1; s.peer_age_s = 40;
        ui_main(&s); emit("main_burst");
        /* (e) a burst call on a Both channel (U+V): the band break on the ribbon; a degraded call shows its decode %, amber */
        MAIN_BEGIN(); s.khz = 151225; s.chan = "BFH U+V"; s.chan_no = 16; s.rx_call = 1; s.rx_secs = 11; s.rx_bar = 8; s.muted_pct = 18;
        s.rssi_rel = 34; s.sig_bars = ui_sig_bars(34); s.peer = "CICADA-02"; s.peer_heard = 1;
        s.hop_on = 1; s.hop_n = 3520; s.hop_idx = 2609; s.hop_burst = 2; s.hop_every = 1; s.hop_bands = "U+V"; s.hop_rate = 16;
        { static const uint16_t idx[16] = { 1210, 403, 1688, 2901, 3450, 2100, 2533, 3301, 2140, 3377, 2802, 2055, 3199, 2466, 2990, 2609 };
          for (unsigned k = 0; k < 16u; k++) s.hop_bs_x[k] = (uint8_t)ui_bs_x(idx[k], 3520, UI_RIB_W);
          s.hop_bs_n = 16; s.hop_bs_edge_n = 1; s.hop_bs_edge[0] = (uint8_t)ui_bs_x(2000, 3520, UI_RIB_W); }
        ui_main(&s); emit("main_burst_both");
        /* (f) a DMR channel with encryption OFF: Clear, amber, pulsing — never understated */
        MAIN_BEGIN(); s.khz = 440000; s.chan = "DMR CLEAR"; s.chan_no = 12; s.enc = 0; s.pwr_lvl = 1;
        s.sb.sync = UI_SYNC_NONE; s.sb.batt = 1; s.sb.batt_low = 1; s.sb.gps = UI_GPS_OFF; s.sb.clock[0] = 0;
        { const char *c = "--:--"; for (unsigned k = 0; k < 6u; k++) s.sb.clock[k] = c[k]; }
        ui_main(&s); emit("main_clear");
        /* (g) an FM channel: the mode chip blue, width + tones on line 1, a split Tx frequency on line 2 */
        MAIN_BEGIN(); s.mode = "ANALOG-FM"; s.enc = 0; s.khz = 446006; s.tx_khz = 446506; s.chan = "FM TEST"; s.chan_no = 11;
        s.fm_narrow = 1; s.tx_tone = (uint16_t)(SA_CTC0 + 1u); s.rx_tone = (uint16_t)(SA_DCSN0 + 19u); s.sq_tone = 0; s.pwr_lvl = 1;
        ui_main(&s); emit("main_fm");
        /* (h) a fault present: its code in an amber chip (only while there is one) */
        MAIN_BEGIN(); s.khz = 440000; s.chan = "UHF 440"; s.chan_no = 13; s.faults = 3; s.fault_code = 0x0302;
        ui_main(&s); emit("main_fault");
        /* (i) a message in place of Listening; Tx Power = Auto: the level Auto chose, teal */
        MAIN_BEGIN(); s.khz = 440000; s.chan = "UHF 440"; s.chan_no = 13; s.pwr_lvl = 2; s.pwr_auto = 1; s.sb.batt = 3;
        ui_notify(UI_INFO, "DMR AES armed");
        ui_main(&s); emit("main_toast");
        /* the notice is a toast: shown now, gone after UI_TOAST_MS — the idle line says Listening again (the text of record,
         * row UI_R_BAND). A notice that never expires would leave "DMR AES armed" on the screen for ever. */
        {   char now[UI_COLS + 1], later[UI_COLS + 1]; unsigned c;
            for(c = 0; c < UI_COLS; c++) now[c] = (char)g_ui_want[UI_R_BAND][c].ch;
            now[UI_COLS] = 0;
            g_fake_cyc += (UI_TOAST_MS + 10u) * CYCLES_PER_MS; ui_main(&s);
            for(c = 0; c < UI_COLS; c++) later[c] = (char)g_ui_want[UI_R_BAND][c].ch;
            later[UI_COLS] = 0;
            if(strncmp(now, "DMR AES armed", 13) || strncmp(later, "Listening", 9)){
                printf("uirender FAIL: the notice is not a toast — idle line \"%s\" then \"%s\" after %u ms\n", now, later, UI_TOAST_MS);
                return 1; } }
        /* (k) receiving from a radio whose name is not known yet: the caller by its DMR ID (pb_label), never a guess */
        MAIN_BEGIN(); s.khz = 440000; s.chan = "UHF 440"; s.chan_no = 13; s.rx_call = 1; s.rx_secs = 7; s.rx_bar = 9;
        s.rssi_rel = 40; s.sig_bars = ui_sig_bars(40); s.peer = "ID 1000002"; s.peer_heard = 1;
        ui_main(&s); emit("main_rx_id");
        /* (l) idle, the last radio heard has no name yet: its DMR ID and how long ago */
        MAIN_BEGIN(); s.khz = 440000; s.chan = "UHF 440"; s.chan_no = 13; s.peer = "ID 1000002"; s.peer_heard = 1; s.peer_age_s = 130;
        ui_main(&s); emit("main_heard_id");
        /* (m) the first boot of hybrid firmware removed a key stored by older firmware (#129 S3c): the warning banner;
         * the radio is keyless after it, and every press of PTT says NO KEY: PAIR FIRST */
        MAIN_BEGIN(); s.khz = 440000; s.chan = "UHF 440"; s.chan_no = 13;
        ui_notify(UI_WARN, "OLD KEY REMOVED - PAIR");
        ui_main(&s); emit("main_oldkey");
        /* (j) no font tables (a stock flash wiped the window, or before `provision font=1`): the same layout in the 5x7 font */
        g_host_font = 0;
        MAIN_BEGIN(); s.khz = 440000; s.chan = "UHF 440"; s.chan_no = 13; s.peer = "CICADA-02"; s.peer_heard = 1; s.peer_age_s = 130;
        ui_main(&s); emit("main_fallback");
        g_host_font = g_host_fontbuf;
#undef MAIN_BEGIN
    }

    /* 5. MENU — the real tree from menu.inc.c, rendered by the real menu_render.inc.c. menu_open() puts it at the root; the
     *    nav below is the operator's own key sequence. */
    reset_panel();
    ui_boot_begin("994a1f71", "CICADA-01", 0);
    ui_boot_end();
    menu_init(&g_menu);
    menu_open(&g_menu, 1000u);
    /* menu_screen_enter(), not a bare menu_render(). It is the real entry point and it does the ui_invalidate_r(0) that
     * claims the panel. Rendering without it leaves the splash's raw pixels showing through under the menu — not a
     * rendering artefact but exactly the hazard ui.inc.c documents ("any pixels written behind its back stay on the
     * glass"). */
    menu_screen_enter();
    emit("menu");

    /* 6. MENU, one level in — the QUICK page (group 1): four links to the Channel page's rows, in DMR. */
    menu_key_press(&g_menu, MK_OK,   1200u);
    menu_paint_now();                       /* what the real key path calls after a consumed press */
    emit("menu_sub");
    /* 6b. the same page in FM: the DMR links (Encryption, Hopping) are hidden, not dimmed */
    g_menu_host_fm = 1; fx(SET_MODE, 1u); menu_paint_now();   /* and the Mode row says FM */
    emit("menu_radio_fm");
    g_menu_host_fm = 0; fx(SET_MODE, 0u);

    /* 6c. CHANNEL — the channel in use's own rows: the list, Name, Mode..Tx Power, Encryption, its Hopping and Hop Plan, the
     *     DMR rows (the FM rows hidden), New, Delete. (File name kept: README embeds it.) */
    {   static const char *const P[] = { "Channel" };
        if (!menu_nav(P, 1u)) return 1;
        emit("menu_chanset");
        /* 6d. the same page in FM with the channel's sub-audio set: Tx Tone a CTCSS tone, Rx Tone a DCS code, Squelch Type
         *     CTC/DCS (the DMR rows read DMR ONLY), and a Tx Freq split (a repeater +5 MHz) */
        g_menu_host_fm = 1; fx(SET_MODE, 1u); fx(SET_TX_TONE, SA_CTC0 + 13u); fx(SET_RX_TONE, SA_DCSN0 + 023u); fx(SET_SQ_MODE, 1u);
        fx(SET_TX_FREQ, 445000u);
        menu_paint_now();
        emit("menu_chanset_fm");
        g_menu_host_fm = 0; fx(SET_MODE, 0u); fx(SET_TX_TONE, SA_OFF); fx(SET_RX_TONE, SA_OFF); fx(SET_SQ_MODE, 0u);
        fx(SET_TX_FREQ, 0u);
    }

    /* 7. HOPPING (all channels) — Plan Master (read-only), Take Master, Plan Advert, Advanced. */
    {   static const char *const P[] = { "Hopping" };
        if (!menu_nav(P, 1u)) return 1;
        emit("menu_hop");
    }
    /* 7b. HOP PLAN — the plan's ranges, edited on the radio: range 2 of 3 (the host's plan_menu_count) on UHF, 25 kHz x 40
     *     channels, in use; then Add / Delete / Send to Net, and the plan summary */
    {   static const char *const P[] = { "Channel", "Hop Plan" };   /* a channel's plan is on its Channel page */
        fx(SET_PLAN_SEL, 2u); fx(SET_PLAN_BASE, 440000u); fx(SET_PLAN_STEP, 3u); fx(SET_PLAN_COUNT, 40u); fx(SET_PLAN_ON, 1u);
        if (!menu_nav(P, 2u)) return 1;
        emit("menu_plan");
    }

    /* 8. SYSTEM > STATUS — the live read-outs (hopping, last hop, the roster). (File name kept: README embeds it.) */
    {   static const char *const P[] = { "System", "Status" };
        if (!menu_nav(P, 2u)) return 1;
        emit("menu_devinfo");
    }

    /* 9. ABOUT — versions, identity, health. The baseband row shows what was read from SCT field 0x32; the firmware never
     *    hardcodes it, because that row is how an operator checks the one precondition (V2.01.07BA) that invalidates a
     *    measurement when it is wrong. */
    {   static const char *const P[] = { "System", "About" };
        if (!menu_nav(P, 2u)) return 1;
        emit("menu_about");
    }

    /* Keys & PTT > Side Keys: five keys x Short/Long, at the stock defaults (PF1 Volt, PF2 Monitor) */
    {   static const char *const P[] = { "Keys", "Side Keys" };
        fx(SET_KEY_PF1S, kf_default(KFK_PF1, 0)); fx(SET_KEY_PF2S, kf_default(KFK_PF2, 0));   /* the radio seeds these from g_kf_idx */
        if (!menu_nav(P, 2u)) return 1;
        emit("menu_keyfunc");
    }

    /* SECURITY — pairing and the keys (Pair Radios, Wipe Keys). (File name kept: README embeds it.) */
    {   static const char *const P[] = { "Security" };
        if (!menu_nav(P, 1u)) return 1;
        emit("menu_encrypt");
    }

    /* AUDIO in FM — Mic Level DMR and Mic Level FM, Squelch Level and Squelch Tail (FM rows, shown in FM) */
    {   static const char *const P[] = { "Audio" };
        g_menu_host_fm = 1; fx(SET_MODE, 1u);
        if (!menu_nav(P, 1u)) return 1;
        emit("menu_voice_fm");
        g_menu_host_fm = 0; fx(SET_MODE, 0u);
    }

    /* The remaining top-level pages and two sub-pages, as the user guide shows them: Display, Tools, Keys & PTT, System,
     * System > Time & GPS and Hopping > Advanced. */
    {   static const char *const P[] = { "Display" };
        if (!menu_nav(P, 1u)) return 1;
        emit("menu_display");
    }
    {   static const char *const P[] = { "Tools" };
        if (!menu_nav(P, 1u)) return 1;
        emit("menu_tools");
    }
    {   static const char *const P[] = { "Keys" };
        if (!menu_nav(P, 1u)) return 1;
        emit("menu_keys");
    }
    {   static const char *const P[] = { "System" };
        if (!menu_nav(P, 1u)) return 1;
        emit("menu_system");
    }
    {   static const char *const P[] = { "System", "Time & GPS" };
        if (!menu_nav(P, 2u)) return 1;
        emit("menu_timegps");
    }
    {   static const char *const P[] = { "Hopping", "Advanced" };
        if (!menu_nav(P, 2u)) return 1;
        emit("menu_hop_adv");
    }

    /* The smoothed menu's other states — an edit in progress, the `#` help card, an armed confirm (a row that erases), "Saved"
     * in the title after a store-on-change write, and the whole page with no font tables (the 5x7 fallback in the same
     * boxes). */
    {   static const char *const P[] = { "Channel", "Tx Power" };
        if (!menu_nav(P, 2u)) return 1;
        menu_key_press(&g_menu, MK_OK, 1300u); menu_paint_now();
        if (!g_menu.editing) { printf("FAIL: OK on Tx Power did not start an edit\n"); return 1; }
        emit("menu_edit");
        menu_key_press(&g_menu, MK_BACK, 1400u);
    }
    {   static const char *const P[] = { "Channel", "Encryption" };
        if (!menu_nav(P, 2u)) return 1;
        g_mr_help_card = 1u; menu_paint_now();   /* what menu_key_route("#") does (its full router pulls in the views this host lacks) */
        if (!g_mr_help_card) { printf("FAIL: # did not raise the help card\n"); return 1; }
        emit("menu_help");
        g_mr_help_card = 0u;
    }
    {   static const char *const P[] = { "Security", "Wipe Keys" };
        if (!menu_nav(P, 2u)) return 1;
        menu_key_press(&g_menu, MK_OK, 1300u); menu_paint_now();
        if (!g_menu.confirming) { printf("FAIL: OK on Wipe Keys did not arm its confirm\n"); return 1; }
        emit("menu_confirm");
        menu_key_press(&g_menu, MK_BACK, 1400u);
    }
    {   static const char *const P[] = { "Audio" };
        if (!menu_nav(P, 1u)) return 1;
        g_menu_ms = 5000u; g_mr_saved_ms = 5000u; menu_paint_now();
        emit("menu_saved");
        g_mr_saved_ms = 0u;
    }
    {   static const char *const P[] = { "Channel" };
        const uint8_t *keep = g_host_font; g_host_font = 0;
        if (!menu_nav(P, 1u)) return 1;
        emit("menu_fallback");
        g_host_font = keep;
    }
    /* The row-fit check — every label/option pair fits its row with MR_GAP between them, the value in BIG or (crowded) SMALL
     * (mr_row_fits): no row clips. How many fall back to SMALL is reported. Proven on a pair that cannot fit at all, which
     * must be refused, or the check is a comment (R-C3). */
    {   const uint8_t *fb = g_host_font; unsigned bad = 0, rows = 0, small = 0;
        if (mr_row_fits(fb, lcd_aa_width(fb, FB_BIG, "Tx Power", 0), "Very Low Power Level")) {
            printf("FAIL: the row-fit check passes \"Tx Power  Very Low Power Level\" — it cannot fit (R-C3)\n"); return 1; }
        for (unsigned pi = 0; pi < sizeof MENU_TREE / sizeof MENU_TREE[0]; pi++)
            for (unsigned ii = 0; ii < MENU_TREE[pi].n; ii++) {
                const menu_item *it = mi_res(&MENU_TREE[pi].items[ii]);
                if ((it->type != MI_ENUM && it->type != MI_BOOL) || !it->opts) continue;
                const unsigned wl = lcd_aa_width(fb, FB_BIG, it->label, 0);
                for (unsigned v = 0; v < it->nopt; v++, rows++) {
                    if (!mr_row_fits(fb, wl, it->opts[v])) {
                        printf("FAIL: %s > \"%s\" / \"%s\" does not fit its row even in SMALL (%u + %u px)\n", MENU_TREE[pi].title,
                               it->label, it->opts[v], wl, lcd_aa_width(fb, FB_SMALL, it->opts[v], 0)); bad++; }
                    else if (mr_val_face(fb, wl, it->opts[v]) != FB_BIG) small++;
                }
            }
        if (bad) return 1;
        printf("  row fit: %u label/option pairs fit (%u with the value in SMALL), %d px between; an impossible row refused\n",
               rows, small, MR_GAP);
    }

    /* 11-17. The Pair Radios wizard, screen by screen: a guided process with a screen of its own and a 6-digit code. Each
     * picture is the real painter (ui.inc.c pairwiz_paint) over a fixture of the state the radio publishes (pairwiz.h). */
    pw_shot(PWUI_CHANNEL, PWZ_IDLE, 0, 0);    pairwiz_paint(1); emit("pair_channel");     /* the pairing channel, first */
    pw_shot(PWUI_CHANNEL, PWZ_IDLE, 0, 0);    g_pwui.asked = 1u; g_ur_pw.ch_refused = 1u;
                                              pairwiz_paint(1); emit("pair_channel_refused"); /* a channel this radio may not use */
    pw_shot(PWUI_CHEDIT, PWZ_IDLE, 0, 0);     memcpy(g_pwui.dig, "4415", 5); g_pwui.n = 4;
                                              pairwiz_paint(1); emit("pair_channel_edit"); /* typing a channel */
    pw_shot(PWUI_CHOOSE, PWZ_IDLE, 0, 0);     pairwiz_paint(1); emit("pair_choose");      /* which radio starts */
    pw_shot(PWUI_ENTER, PWZ_IDLE, 0, 1);      memcpy(g_pwui.dig, "4819", 5); g_pwui.n = 4;
                                              pairwiz_paint(1); emit("pair_enter");       /* typing the code */
    pw_shot(PWUI_FOLLOW, PWZ_OFFER, 0, 0);    pairwiz_paint(1); emit("pair_code");        /* the code to read out */
    pw_shot(PWUI_FOLLOW, PWZ_OFFER, 0, 0);    g_ur_pw.key_pct = 45u;
                                              pairwiz_paint(1); emit("pair_code_key");    /* the reply's key arriving */
    pw_shot(PWUI_FOLLOW, PWZ_LISTEN, 0, 1);   memcpy(g_pwui.dig, "481920", 7); g_pwui.n = 6;
                                              pairwiz_paint(1); emit("pair_listening");   /* the joiner looking */
    pw_shot(PWUI_FOLLOW, PWZ_LISTEN, 0, 1);   memcpy(g_pwui.dig, "481920", 7); g_pwui.n = 6; g_ur_pw.key_pct = 100u;
                                              pairwiz_paint(1); emit("pair_listening_key"); /* the offer's key in whole */
    pw_shot(PWUI_FOLLOW, PWZ_PLAN, 0, 0);     g_ur_pw.found = 1; g_ur_pw.matched = 1; g_ur_pw.plan_follows = 1;
                                              pairwiz_paint(1); emit("pair_connecting");  /* proofs done, plan going */
    pw_shot(PWUI_FOLLOW, PWZ_DONE, 0, 0);     g_ur_pw.found = 1; g_ur_pw.matched = 1; g_ur_pw.plan_follows = 1; g_ur_pw.plan_done = 1;
                                              pairwiz_paint(1); emit("pair_done");
    pw_shot(PWUI_FOLLOW, PWZ_DONE, 0, 0);     g_ur_pw.found = 1; g_ur_pw.matched = 1; g_ur_pw.plan_follows = 1; g_ur_pw.plan_done = 1;
                                              g_ur_pw.save_failed = 1;   /* in use, the write did not verify */
                                              pairwiz_paint(1); emit("pair_done_unsaved");
    pw_shot(PWUI_FOLLOW, PWZ_FAIL, PWZF_MISMATCH, 1); pairwiz_paint(1); emit("pair_fail");  /* a wrong code */

    /* 10. BOOT ERRORS, as About > Boot Errors shows them. Errors only are kept — a clean boot costs nothing, and every
     *     non-error fact lives on the About page above. Rendered populated, because an empty screen shows nothing about the
     *     layout; the clean case reads "NONE - CLEAN BOOT", which is what a healthy radio shows. */
    reset_panel();
    ui_boot_begin("994a1f71", "CICADA-01", 0);         /* the quiet path: splash, no live console... */
    ui_boot_step("CAL LOAD");    ui_boot_done(1);
    ui_boot_note("AT1846S", "FFFF", UI_RED);           /* a note whose colour is a verdict */
    ui_boot_step("USB CDC");     ui_boot_done(1);
    ui_boot_step("CHAN + CFG");  ui_boot_done(1);
    ui_boot_step("CLOCK + GPS"); ui_boot_done(0);      /* ...and a step that failed */
    about_paint_bootlog();                             /* the record is kept regardless */
    emit("about_bootlog");

    /* 11. FAULT LOG, as About > Fault Log shows it: the timestamped ring, newest first, the history the About page's single
     *     FAULTS count cannot show. Rendered populated for the same reason the boot log above is — an empty ring reads "NONE
     *     - ALL CHECKS OK" and shows nothing of the layout. The three fixtures are real E_* codes, one per device kind, with
     *     the a/b context the struct documents (SCT type/field · codec page/reg · RF reg/—), written oldest→newest so the
     *     newest-first render matches the on-radio order. This writes the stub ring directly because devcheck.inc.c (which
     *     owns fault_note) is not linked into the host. */
    g_fault[0] = (fault_rec_t){ .ms = 1240u,  .code = 0x0102, .a = 0x01, .b = 0x0c, .ec = 0xFF }; /* codec, no reply */
    g_fault[1] = (fault_rec_t){ .ms = 8730u,  .code = 0x0201, .a = 0x40, .b = 0x30, .ec = 0x0d }; /* SCT field NAK    */
    g_fault[2] = (fault_rec_t){ .ms = 15020u, .code = 0x0302, .a = 0x00, .b = 0x00, .ec = 0x00 }; /* RF PLL unlocked  */
    g_fault_w   = 3;
    g_fault_tot = 3;
    about_paint_faultlog();
    emit("about_faultlog");

    /* 12. RADIO CHECK (Tools > Radio Check): talk, and hear yourself played back. The painter is the radio's own
     *     (ui_paint_rc); on the radio the fields come from rc_gather (ui_tick.inc.c). Five states — illustrative fixtures,
     *     not measurements. The status bar is ui_tick's on the radio. */
    {   static const ui_rc_t READY = { .state = RC_S_READY, .nrow = 3, .sel = 0xFF, .pct = 0xFF, .who_kind = RC_K_RESULT,
            .row = { { "R-5E6F", RC_K_HERE, 4, 0, 0 }, { "R-1A2B", RC_K_HERE, 3, 0, 0 }, { "R-3C4D", RC_K_GONE, 0, 0, 0 } } };
        static const ui_rc_t TALK = { .state = RC_S_TALK, .nrow = 3, .sel = 0xFF, .pct = 63, .talk_ds = 32, .who_kind = RC_K_RESULT,
            .row = { { "R-5E6F", RC_K_HERE, 4, 0, 0 }, { "R-1A2B", RC_K_HERE, 3, 0, 0 }, { "R-3C4D", RC_K_GONE, 0, 0, 0 } } };
        static const ui_rc_t ECHO = { .state = RC_S_ECHO, .nrow = 3, .sel = 0xFF, .answered = 2, .expect = 3, .pct = 70,
            .who = "R-1A2B", .who_pct = 88, .who_kind = RC_K_RESULT,
            .row = { { "R-5E6F", RC_K_RESULT, 4, 97, 98 }, { "R-1A2B", RC_K_PLAY, 3, 0, 0 }, { "R-3C4D", RC_K_WAIT, 2, 0, 0 } } };
        static const ui_rc_t DONE = { .state = RC_S_DONE, .nrow = 3, .sel = 0, .answered = 2, .expect = 3, .pct = 0xFF,
            .can_replay = 1, .who_kind = RC_K_RESULT,
            .row = { { "R-5E6F", RC_K_RESULT, 4, 97, 98 }, { "R-1A2B", RC_K_RESULT, 3, 88, 93 }, { "R-3C4D", RC_K_NOREPLY, 0, 0, 0 } } };
        /* both copies of R-3C4D's report lost, its echo heard: "no report", never "no reply" */
        static const ui_rc_t NORPT = { .state = RC_S_DONE, .nrow = 2, .sel = 0xFF, .answered = 2, .expect = 2, .pct = 0xFF,
            .can_replay = 1, .who = "R-3C4D", .who_kind = RC_K_NORPT,
            .row = { { "R-5E6F", RC_K_RESULT, 4, 97, 98 }, { "R-3C4D", RC_K_NORPT, 3, 0, 0 } } };
        /* (each name spelled out at its emit: check_screens_fresh reads the literals) */
        rd_rc_scene(&READY, 0, UI_DATA_IDLE); emit("radio_check_ready");
        rd_rc_scene(&TALK,  1, UI_DATA_IDLE); emit("radio_check_talk");
        rd_rc_scene(&ECHO,  0, UI_DATA_RX);   emit("radio_check_echo");
        rd_rc_scene(&DONE,  0, UI_DATA_IDLE); emit("radio_check");
        rd_rc_scene(&NORPT, 0, UI_DATA_IDLE); emit("radio_check_norpt");
    }

    /* 13b. HOP VIEW, Menu > Tools > Hop View — illustrative fixtures, not measurements: 80 channels, three poor (22, 23,
     *      61), the top ten not yet used, cursor on a poor one. */
    reset_panel();
    {   ui_hopview_t h;
        h.n = 80; h.live = 7; h.cursor = 22; h.lo_khz = 433000; h.hi_khz = 433987; h.hops = 142;
        h.khz_of = rd_hv_khz; h.q_of = rd_hv_q;
        ui_paint_hopview(&h, 1);
    }
    emit("hop_view");

    /* 13c. SIGNAL, Menu > Tools — an illustrative fixture, not a measurement. */

    /* 13d. CHANNELS (Quick > Channel / Channel > Channels) — illustrative fixture: a list of channels, the cursor on the 7th
     *      row, '*' on the channel in use (UHF 440.000). */
    reset_panel();
    {   static const ui_chl_row R[] = {
            { "VHF 145.500", 145500, 0, 1, 0 }, { "VHF 145.000", 145000, 1, 0, 0 }, { "VHF 144.000", 144000, 2, 0, 0 },
            { "VHF 136.000", 136000, 3, 0, 0 }, { "VHF 174.000", 174000, 4, 0, 0 }, { "UHF 433.000", 433000, 5, 0, 0 },
            { "UHF 430.000", 430000, 6, 0, 0 }, { "UHF 440.000", 440000, 7, 0, 1 },
        };
        ui_chl_t c = { R, 8, 12, 0, 6 };
        ui_paint_chanlist(&c, 1);
    }
    emit("channels");
    reset_panel();
    {   ui_sig_t g = { 42, 58, 1, 440000, "DMR" };
        ui_paint_signal(&g, 1);
    }
    emit("signal");
    reset_panel();
    { ui_fm_t f = { 10050u, 11u, 0, 0, 0, 1, 38u, 1, 1 }; ui_paint_fmradio(&f, 1); }   /* FM Radio: a station, stereo */
    emit("fm_radio");
    reset_panel();
    { ui_fm_t f = { 10050u, 11u, 2, 0, 0, 0, 0u, 0, 0 }; ui_paint_fmradio(&f, 1); }    /* the tuner did not answer: the view must say so */
    emit("fm_radio_nak");

    /* 13. THE ICON SET — every status and menu-group icon, as `dash icons` shows it on the radio. */
    reset_panel();
    ui_icon_sheet();
    emit("icons");

    /* ═══ THE FLICKER GATE — incremental repaints, no screenshot emitted ═══════════════════════════════════════
     * For each widget that repaints in place: (1) every incremental repaint has zero transient pixels, and (2) the
     * incremental result is byte-identical to the same state painted fresh. Then the detector is proven on its own bad
     * input: a blank-then-redraw of the status bar must score transients. */
    {   unsigned fails = 0, tr, worst = 0; static uint16_t inc[FB_H][FB_W];
        ui_state a; memset(&a, 0, sizeof a);
        a.khz = 433000; a.mode = "DMR"; a.chan = "BENCH 1"; a.chan_no = 8; a.ts = 1; a.grp = 1; a.enc = 1; a.cc = 1; a.armed = 1;
        a.rid = "CICADA-01"; a.rssi_rel = 40; a.faults = 1; a.fault_code = 0x0701;
        a.hop_on = 1; a.hop_n = 80; a.hop_idx = 3; a.hop_bs_n = 1; a.hop_bs_x[0] = (uint8_t)ui_bs_x(3, 80, UI_RIB_W);
        a.rx_call = 1; a.rx_secs = 4; a.peer = "CICADA-02"; a.peer_heard = 1;   /* the RX meter moves during a call */
        a.sb = (ui_status){ .sync = UI_SYNC_NONE, .data = UI_DATA_RX, .gps = UI_GPS_SEARCH, .clock = "07:35" };
        ui_state b = a;
        b.rx_bar = 9; b.rssi_rel = -5; b.faults = 0; b.fault_code = 0; b.hop_idx = 4; b.hop_bs_x[0] = (uint8_t)ui_bs_x(4, 80, UI_RIB_W);
        b.rx_call = 0; b.peer_age_s = 75;                                        /* the call ended: the idle line again */
        b.sb = (ui_status){ .sync = UI_SYNC_OK, .data = UI_DATA_IDLE, .gps = UI_GPS_FIX, .clock = "07:36" };
        /* (1) main screen: settle on A, then 25 frames (two blink phases) of A, then B — each tracked */
        reset_panel(); ui_boot_begin("994a1f71", "CICADA-01", 0); ui_boot_end();
        ui_main(&a);
        for (int k = 0; k < 25; k++) { a.rx_bar = (uint8_t)((k * 5) % 14); trk_begin(); ui_main(&a); tr = trk_end(); if (tr > worst) worst = tr; }
        /* checkpoint 1: after the moving-bar frames, before the state change (a change of the RSSI digits dirties row 7, which
         * forces a full bar redraw and would hide a broken delta) */
        {   uint16_t f1 = g_ui_frames; static uint16_t mid[FB_H][FB_W]; memcpy(mid, g_fb, sizeof g_fb);
            reset_panel(); ui_boot_begin("994a1f71", "CICADA-01", 0); ui_boot_end();
            g_ui_frames = (uint16_t)(f1 - 1u); ui_main(&a);
            if (memcmp(mid, g_fb, sizeof g_fb)) { printf("FLICKER FAIL: main screen after the moving-bar frames != fresh\n"); fails++; }
            memcpy(g_fb, mid, sizeof g_fb);                     /* the panel is the incremental one again */
            /* the firmware's shadows now describe the fresh paint, which is pixel-identical — continue */
        }
        trk_begin(); ui_main(&b); tr = trk_end(); if (tr > worst) worst = tr;
        uint16_t fr = g_ui_frames;
        memcpy(inc, g_fb, sizeof g_fb);
        reset_panel(); ui_boot_begin("994a1f71", "CICADA-01", 0); ui_boot_end();
        g_ui_frames = (uint16_t)(fr - 1u); ui_main(&b);              /* the same blink phase, painted fresh */
        if (worst) { printf("FLICKER FAIL: main screen incremental repaint left %u transient pixel(s)\n", worst); fails++; }
        if (memcmp(inc, g_fb, sizeof g_fb)) {
            int x0 = FB_W, x1 = -1, y0 = FB_H, y1 = -1; unsigned nd = 0;
            for (int y = 0; y < FB_H; y++) for (int x = 0; x < FB_W; x++) if (inc[y][x] != g_fb[y][x]) {
                nd++; if (x < x0) x0 = x; if (x > x1) x1 = x; if (y < y0) y0 = y; if (y > y1) y1 = y; }
            printf("FLICKER FAIL: main screen incremental != fresh: %u px in x %d..%d y %d..%d\n", nd, x0, x1, y0, y1); fails++; }
        /* (2) Hop View: full, then a refresh with the live channel and cursor moved and new evidence */
        {   ui_hopview_t h; h.n = 80; h.live = 7; h.cursor = 22; h.lo_khz = 433000; h.hi_khz = 433987; h.hops = 142;
            h.khz_of = rd_hv_khz; h.q_of = rd_hv_q;
            reset_panel(); ui_paint_hopview(&h, 1);
            h.live = 40; h.cursor = 61; h.hops = 151; h.q_of = rd_hv_q2;
            trk_begin(); ui_paint_hopview(&h, 0); tr = trk_end();
            memcpy(inc, g_fb, sizeof g_fb);
            reset_panel(); ui_paint_hopview(&h, 1);
            if (tr) { printf("FLICKER FAIL: Hop View refresh left %u transient pixel(s)\n", tr); fails++; }
            if (memcmp(inc, g_fb, sizeof g_fb)) { printf("FLICKER FAIL: Hop View refresh != fresh\n"); fails++; }
        }
        /* (2b) BURST FH: slow FH -> a burst channel between calls -> a burst call (strip ticks moved, the held frequency
         *      changed), each incremental = the same state painted fresh; then back from the menu (ui_invalidate, as the
         *      menu's exit does) must repaint the strip too — a strip whose cache survives the invalidate stays blank until
         *      the next hop (UI_FAULT_HOME_NOT_INVALIDATED must fail here) */
        {   ui_state c = a, d = a;
            c.hop_burst = 1; c.hop_every = 1; c.hop_bands = "UHF"; c.hop_bs_n = 1; c.hop_bs_x[0] = 20; c.khz = 441360;
            d.hop_burst = 2; d.hop_every = 1; d.hop_bands = "UHF"; d.hop_rate = 17; d.khz = 452120; d.hop_bs_n = 5;
            d.hop_bs_x[0] = 3; d.hop_bs_x[1] = 47; d.hop_bs_x[2] = 11; d.hop_bs_x[3] = 30; d.hop_bs_x[4] = 52;
            d.hop_bs_edge_n = 1; d.hop_bs_edge[0] = 28;
            reset_panel(); ui_boot_begin("994a1f71", "CICADA-01", 0); ui_boot_end();
            ui_main(&a); ui_main(&c);
            trk_begin(); ui_main(&d); tr = trk_end();
            if (tr) { printf("FLICKER FAIL: burst ribbon incremental repaint left %u transient pixel(s)\n", tr); fails++; }
            uint16_t fd = g_ui_frames; memcpy(inc, g_fb, sizeof g_fb);
            reset_panel(); ui_boot_begin("994a1f71", "CICADA-01", 0); ui_boot_end();
            g_ui_frames = (uint16_t)(fd - 1u); ui_main(&d);
            if (memcmp(inc, g_fb, sizeof g_fb)) { printf("FLICKER FAIL: slow FH -> burst READY -> burst LIVE != fresh\n"); fails++; }
            static uint16_t fresh_d[FB_H][FB_W]; memcpy(fresh_d, g_fb, sizeof g_fb);
            ui_invalidate(); g_ui_frames = (uint16_t)(fd - 1u); ui_main(&d);      /* back from the menu: the glass was cleared */
            if (memcmp(fresh_d, g_fb, sizeof g_fb)) { printf("FLICKER FAIL: burst screen back from the menu != fresh (a box stayed blank)\n"); fails++; }
        }
        /* (2c) the tables arriving (`font commit`) or going (`font erase`): every box redraws in the new face — the screen
         *      after the change must equal it painted fresh in that face, with no transients, both ways */
        {   ui_state e = b; uint16_t fe;
            reset_panel(); ui_boot_begin("994a1f71", "CICADA-01", 0); ui_boot_end();
            g_host_font = 0; ui_main(&e);
            g_host_font = g_host_fontbuf; trk_begin(); ui_main(&e); tr = trk_end();
            if (tr) { printf("FLICKER FAIL: the tables arriving left %u transient pixel(s)\n", tr); fails++; }
            fe = g_ui_frames; memcpy(inc, g_fb, sizeof g_fb);
            reset_panel(); ui_boot_begin("994a1f71", "CICADA-01", 0); ui_boot_end(); g_ui_frames = (uint16_t)(fe - 1u); ui_main(&e);
            if (memcmp(inc, g_fb, sizeof g_fb)) { printf("FLICKER FAIL: the screen after the tables arrived != fresh\n"); fails++; }
            g_host_font = 0; ui_main(&e); fe = g_ui_frames; memcpy(inc, g_fb, sizeof g_fb);
            reset_panel(); ui_boot_begin("994a1f71", "CICADA-01", 0); ui_boot_end(); g_ui_frames = (uint16_t)(fe - 1u); ui_main(&e);
            if (memcmp(inc, g_fb, sizeof g_fb)) { printf("FLICKER FAIL: the screen after the tables went != the 5x7 layout fresh\n"); fails++; }
            g_host_font = g_host_fontbuf;
        }
        /* (3) the detector, proven: the old status bar (blank the strip, then redraw) must score */
        reset_panel(); ui_boot_begin("994a1f71", "CICADA-01", 0); ui_boot_end(); ui_main(&a);
        trk_begin(); lcd_fill_rect(0, 0, LCD_W, UI_SB_H, g_ui_pal[UI_BG]); g_ui_sb_sig = 0; ui_main(&a); tr = trk_end();
        if (!tr) { printf("FLICKER GATE BROKEN: a blank-then-redraw scored 0 transients\n"); fails++; }
        else printf("flicker gate: incremental repaints 0 transients (main x26 incl. a moving RX meter, Hop View, burst ribbon + back from the menu, tables arriving + going), = fresh; injected blank-redraw scored %u\n", tr);
        if (fails) return 1;
    }

    if (g_asserts) {
        printf("\n%u pixel(s) written OUTSIDE the addressed window — the firmware's window\n"
               "arithmetic disagrees with the ST7735's. The renders are NOT trustworthy.\n", g_asserts);
        return 1;
    }
    printf("\nOK — every pixel landed inside its addressed window (%u screens)\n", g_emitted);
    return 0;
}

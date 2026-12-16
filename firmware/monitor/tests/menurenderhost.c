/* menurenderhost — host self-check of the menu renderer, and the paint-cost measurement.
 *
 * Two jobs. It proves the renderer's layout contract (which rows it owns, that values are right, and that each soft-key
 * label sits in the zone over its key), and it measures the repaint cost of every real interaction by counting changed
 * cells between two frames.
 *
 * What is and is not under test: the cell layer here is a faithful mirror of ui.inc.c's (bounds clamp + case fold), not the
 * real one — ui.inc.c cannot be compiled standalone on a host. The real ui_flush() is shipped code and is not re-tested
 * here. What this measures is the input to that diff: how many cells actually change, which is what the cost is
 * proportional to. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* ---- the cell layer, mirroring ui.inc.c ------------------------------------------------------ */
#define UI_COLS 26u
#define UI_ROWS 16u
enum { UI_BG=0, UI_DIM, UI_MID, UI_HI, UI_RED, UI_AMB, UI_WHT, UI_BAR, UI_LIT, UI_HDR, UI_NPAL };
#define UI_ATTR(fg,bg) ((uint8_t)(((fg)<<4)|(bg)))
typedef struct { uint8_t ch, attr; } ui_cell;
static ui_cell g_grid[UI_ROWS][UI_COLS];
static uint8_t g_written[UI_ROWS];              /* which rows the renderer touched this frame */
static unsigned g_oob;                          /* out-of-bounds writes attempted */

static void ui_cell_set(unsigned r, unsigned c, char ch, uint8_t fg, uint8_t bg){
    if(r>=UI_ROWS || c>=UI_COLS){ g_oob++; return; }
    if(ch < 0x20 || ch > 0x5F) ch = (char)(ch>='a'&&ch<='z' ? ch-32 : 0x20);
    g_grid[r][c].ch=(uint8_t)ch; g_grid[r][c].attr=UI_ATTR(fg,bg); g_written[r]=1;
}
static void ui_puts(unsigned r, unsigned c, const char *s, uint8_t fg, uint8_t bg){
    for(; *s && c < UI_COLS; s++, c++) ui_cell_set(r, c, *s, fg, bg);
}
static void ui_puts_r(unsigned r, unsigned c0, unsigned c1, const char *s, uint8_t fg, uint8_t bg){
    unsigned n=0; while(s[n]) n++;
    unsigned c = (c1 > n && c1-n > c0) ? c1-n : c0;
    ui_puts(r, c, s, fg, bg);
}
static void ui_row_fill(unsigned r, char ch, uint8_t fg, uint8_t bg){
    for(unsigned c=0;c<UI_COLS;c++) ui_cell_set(r,c,ch,fg,bg);
}
static char *ui_u32(char *p, uint32_t v){
    char t[12]; int n=0;
    if(!v){ *p++='0'; return p; }
    while(v){ t[n++]=(char)('0'+(v%10u)); v/=10u; }
    while(n) *p++=t[--n];
    return p;
}
/* the real soft-key bar, not a mirror of it — the layout is the thing under test. */
#include "ui_softkeys.h"

/* Mirrors ui.inc.c's ui_khz — this harness has its own cell grid and does not include ui.inc.c. A mirror, so keep it
 * identical: the firmware's is the definition. */
static char *ui_khz(char *p, uint32_t khz){
    uint32_t f = khz % 1000u;
    p = ui_u32(p, khz / 1000u); *p++ = '.';
    *p++ = (char)('0' + (f / 100u));
    *p++ = (char)('0' + ((f / 10u) % 10u));
    *p++ = (char)('0' + (f % 10u));
    return p;
}

/* stubs for the integration layer appended to menu_render.inc.c — deliberately provided here rather than #ifdef'd out of
 * the firmware, so the shipped file carries no test-only conditionals. */
static int streq(const char*a,const char*b){ return strcmp(a,b)==0; }
static unsigned g_flush_n, g_invalidate_n, g_foreign_n; static uint16_t g_last_reserve=0xFFFF;
static void ui_flush(void){ g_flush_n++; }
static int  ui_banner_overlay(void){ return 0; }   /* the real one is in ui.inc.c */
static void ui_invalidate_r(uint16_t r){ g_invalidate_n++; g_last_reserve=r; }
static void ui_foreign(void){ g_foreign_n++; }
/* the menu's pixel half (status bar, grid icons), recorded so the order can be asserted */
static int g_foreign_flag; static unsigned g_claim_n, g_bar_n, g_icons_n; static int g_icons_sel = -1;
static int  ui_take_foreign(void){ int f = g_foreign_flag; g_foreign_flag = 0; return f; }
static void ui_menu_claim(void){ g_claim_n++; ui_invalidate_r((uint16_t)3u); }
static void ui_menu_bar_again(void){ g_bar_n++; }
static void ui_grid_icons(uint8_t sel){ g_icons_n++; g_icons_sel = sel; }
static unsigned g_erase_n; static void ui_grid_erase(void){ g_erase_n++; }

#ifndef MENU_SRC                     /* the Makefile's MENU_TREE_MUTS swap in a mutated tree */
#define MENU_SRC "menu.inc.c"
#endif
#include MENU_SRC
/* radio_id.inc.c owns the radio name and its flash write; these tests do not include it */
static char g_rid_name_stub[24] = "RADIO";
static void rid_get_name(char *out, unsigned max)
{ unsigned i=0; if(!max) return; while(g_rid_name_stub[i] && i+1<max){ out[i]=g_rid_name_stub[i]; i++; } out[i]=0; }
/* Deliberately permissive. The real radio_id.inc.c also refuses an empty name (defence in depth), but a stub that
 * re-implements the guard under test hides it: removing settings.inc.c's refusal would change nothing, because the stub
 * refused anyway. The stub accepts what it is given so the layer being tested is the one that decides. */
static int rid_set_name(const char *s)
{ if(!s) return 1; unsigned i=0; while(s[i] && i<23u){ g_rid_name_stub[i]=s[i]; i++; } g_rid_name_stub[i]=0; return 1; }

/* settings_store.inc.c is not included here (it needs radio_cfg + radio_id + settings_apply). Counting stub: the point of
 * the seed is that opening the menu re-derives the shadow from the radio, so this test proves the call happens on every
 * open — settingsstorehost.c proves what the real function then computes. */
static unsigned g_sync_calls;
static void settings_sync_from_radio(void) { g_sync_calls++; }

#include "chan_name_stub.h"   /* the channel name seam */
#include "settings.inc.c"
/* the INFO rows' live-value providers, which live in mode_dmr.inc.c and phonebook.inc.c. Deliberately controllable rather
 * than fixed: t_info_rows_report_state below drives them, because the one thing worth testing here is that "configured"
 * and "actually running" render differently — that distinction is the whole point of the FH row (see mr_info). */
static int      g_fh_en = 1, g_fh_n = 16, g_fh_dw = 8, g_fh_hp = 0;
static uint32_t g_fh_khz = 0;
static unsigned g_pb_n = 0, g_pb_here = 0;
static const char *g_pb_recent = 0;
static int      g_fh_dmr = 1;      /* the radio is in DMR (fh_shown's mode half) */
static int      fh_enabled(void)  { return g_fh_en; }
static int      fh_shown(void)    { return g_fh_en && g_fh_dmr; }   /* mode_dmr.inc.c's: configured AND in DMR */
static uint32_t fh_channels(void) { return (uint32_t)g_fh_n; }
static uint32_t fh_hops(void)     { return (uint32_t)g_fh_hp; }
/* settable, not a constant 0: the BAND SPLIT row is a state the renderer can enter, and a stub that could never be
 * non-zero would make that row untestable. */
static int g_fh_brej = 0;
static uint32_t fh_bandrej(void)  { return (uint32_t)g_fh_brej; }
static uint32_t fh_last_khz(void) { return g_fh_khz; }
static unsigned pb_count(void)    { return g_pb_n; }
static unsigned pb_present(void)  { return g_pb_here; }
static const char *pb_recent_name(void) { return g_pb_recent; }

/* the shared band plan. Settable, like the FH stubs above, because this test exercises the renderer: what matters is that
 * a plan with ranges and one with none render differently, and that the digest column holds 8 characters without spilling
 * into the label. */
static const char *g_bp_set = "2R X 240CH", *g_bp_role = "MASTER T1", *g_bp_dig = "7A3F91C4";
static void bp_menu_set(char *o)    { const char *v = g_bp_set;  while(*v) *o++ = *v++; *o = 0; }
static void bp_menu_role(char *o)   { const char *v = g_bp_role; while(*v) *o++ = *v++; *o = 0; }
static const char *g_ts_state = "SYNC R2 R-5E6";   /* fixture: the Time row */
static void ts_menu_status(char *o) { const char *v = g_ts_state; while(*v) *o++ = *v++; *o = 0; }
static void bp_menu_digest(char *o) { const char *v = g_bp_dig;  while(*v) *o++ = *v++; *o = 0; }

/* About. This test exercises the menu renderer, not the About page's data sources (which live across
 * sct/devcheck/rtc_hop/gps/bt) nor its full-screen views (which write raw pixels, and this harness has a cell grid rather
 * than a framebuffer — uirender.c is what renders those). A fixed string per row is enough to prove the rows route to the
 * right provider. */
static const char *about_info(uint8_t id, char *buf) { (void)buf; return id ? "ABOUT" : ""; }
static unsigned g_view_logo, g_view_blog, g_view_flog;
static void about_paint_logo(void)    { g_view_logo++; }
static void about_paint_bootlog(void) { g_view_blog++; }
static void about_paint_faultlog(void){ g_view_flog++; }
/* Hop View lives in ui_tick.inc.c (not linked here): count what the menu asks of it */
static unsigned g_hv_paints, g_hv_steps; static int g_hv_last_d;
static void hopview_paint(void){ g_hv_paints++; }
static void hopview_step(int d){ g_hv_steps++; g_hv_last_d = d; }
static void hopview_open(void){ }
/* the Tools views' stubs (ui_tick.inc.c): record what the router asked of each live view */
static unsigned g_rc_keys, g_rc_paints, g_sig_paints; static int g_rc_claims = 1;   /* the Radio Check screen (ui_tick.inc.c) */
static void rc_open(void){ }
static int  rc_key(const char *name){ (void)name; g_rc_keys++; return g_rc_claims; }   /* 1 = the screen's own key; 0 = not (RED, idle) */
static void rc_paint(void){ g_rc_paints++; }
static void signal_open(void){ }
static void signal_paint(void){ g_sig_paints++; }
/* the Channels list stubs (ui_tick.inc.c): what the router asks of it */
static unsigned g_chl_steps, g_chl_paints, g_chl_uses; static int g_chl_last_d;
static void chanlist_open(void){ }
static void chanlist_step(int d){ g_chl_steps++; g_chl_last_d = d; }
static void chanlist_paint(void){ g_chl_paints++; }
static void chanlist_use(void){ g_chl_uses++; }
/* FM Radio stubs: count steps, paints and — the property that matters — every close (RDA off) */
static unsigned g_fm_steps, g_fm_paints, g_fm_closes; static int g_fm_last_d;
static void fmradio_open(void){ }
static void fmradio_step(int d){ g_fm_steps++; g_fm_last_d = d; }
static void fmradio_paint(void){ g_fm_paints++; }
static void fmradio_close(void){ g_fm_closes++; }
static unsigned g_fm_scans; static void fmradio_scan(void){ g_fm_scans++; }   /* GREEN in the FM view */
static void fmradio_poll(void){ }
/* the Pair Radios wizard — the radio's published state is stubbed with state (the test plays the radio's steps), the
 * painter is counted (full repaints vs in-place updates), and the panel's own page state is the real one. */
#include "pairwiz.h"
static pair_wiz_view g_pw_host; static unsigned g_pw_full, g_pw_part;
static void pair_wiz_get(pair_wiz_view *v){ *v = g_pw_host; }
static pairwiz_ui g_pwui;
static void pairwiz_paint(int full){ if (full) g_pw_full++; else g_pw_part++; }
static int  fmradio_scanning(void){ return 0; }
static unsigned plan_menu_count(void){ return 3u; }   /* the Hop Plan page's Range row ("2 of 3"): plan_menu.inc.c on target */
static int plan_menu_unsent(void){ return 0; }   /* the Send to Net row's "Not sent" (#111): plan_menu.inc.c on target */

/* the rows whose values come from rf/sct/rtc_hop. This harness proves the renderer routes each row to the right provider,
 * so a fixed plausible value per accessor is the right fidelity — the real ones live in units a host build does not
 * include. */
static uint32_t g_h_khz = 439875u; static int g_h_rtc = 1; static uint32_t g_h_secs = 27312u;
static int         rtc_running(void)     { return g_h_rtc; }
static uint32_t    rtc_read(void)        { return g_h_secs; }

/* keyfunc_run.inc.c's seams: the battery reading (adc.inc.c), what the radio holds now (settings_store read-back —
 * settable, so a key can be tested stepping from a chosen value), the live mode, and the notice line. */
#define UI_MSG_MAX 26
enum { UI_INFO = 0, UI_WARN, UI_ERR };
static volatile uint16_t g_batt_cv;
static uint32_t g_kfh_now[SET__COUNT]; static uint8_t g_kfh_have[SET__COUNT];
static int  radio_mode_is_fm(void) { return g_menu_host_fm; }
static char g_note[UI_MSG_MAX + 8]; static unsigned g_notes;
static void ui_notify(int lvl, const char *m) { (void)lvl; strncpy(g_note, m, sizeof g_note - 1); g_notes++; }

#ifndef MENU_RENDER_SRC                    /* the Makefile compiles sed mutants of the unit through this */
#define MENU_RENDER_SRC "menu_render.inc.c"
#endif
static uint32_t g_ui_offthread;                    /* the painters' thread check: one thread on the host */
static int ui_panel_mine(void) { return 1; }
#include MENU_RENDER_SRC
static int settings_read_one(uint8_t id, uint32_t *out)
{ if (id >= SET__COUNT || !g_kfh_have[id]) return 0; *out = g_kfh_now[id]; return 1; }
#ifndef KEYFUNC_RUN_SRC                    /* the Makefile compiles sed mutants of the unit through this */
#define KEYFUNC_RUN_SRC "keyfunc_run.inc.c"
#endif
#include KEYFUNC_RUN_SRC

static int fails;
#define CK(c, ...) do{ if(!(c)){ printf("  FAIL %s:%d ", __func__, __LINE__); \
                                 printf(__VA_ARGS__); printf("\n"); fails++; } }while(0)

static ui_cell g_prev[UI_ROWS][UI_COLS];
static void frame_begin(void){ memcpy(g_prev,g_grid,sizeof g_grid); memset(g_written,0,sizeof g_written); }
static unsigned frame_changed(void){
    unsigned n=0;
    for(unsigned r=0;r<UI_ROWS;r++) for(unsigned c=0;c<UI_COLS;c++)
        if(g_grid[r][c].ch!=g_prev[r][c].ch || g_grid[r][c].attr!=g_prev[r][c].attr) n++;
    return n;
}
/* row text, for readable assertions */
static const char *rowtext(unsigned r){
    static char b[UI_COLS+1]; unsigned c, e;
    for(c=0;c<UI_COLS;c++) b[c]=(char)g_grid[r][c].ch;
    b[UI_COLS]=0;
    for(e=UI_COLS; e>0 && b[e-1]==' '; e--) ;    /* trim */
    b[e]=0; return b;
}
static int rowhas(unsigned r, const char *needle){ return strstr(rowtext(r), needle) != 0; }
/* an item row by its label (col 1 on, after the selection marker) — never by position: inserting a row shifts every
 * hard-coded MR_ITEM_ROW0+k and fails checks that are about values, not order. Returns UI_ROWS when absent. */
static unsigned itemrow(const char *label){
    size_t n = strlen(label);
    for (unsigned r = MR_ITEM_ROW0; r < MR_ITEM_ROW0 + MENU_ROWS && r < UI_ROWS; r++)
        if (strncmp(rowtext(r) + 1, label, n) == 0) return r;
    return UI_ROWS;
}
/* what one soft-key zone says — the label must be inside the zone over its key, not merely on the row (a whole-row strstr
 * passes a BACK label sitting over the centre key). */
enum { SK_GREEN = 0, SK_CENTRE, SK_RED };
static const char *skzone(int z){
    static char ring[3][UI_COLS + 1]; static unsigned k;   /* one buffer per call: two zones in one message */
    char *b = ring[k++ % 3u];
    unsigned c0 = z == SK_GREEN ? UI_SK_GREEN_C0 : z == SK_CENTRE ? UI_SK_CENTRE_C0 : UI_SK_RED_C0;
    unsigned w  = z == SK_GREEN ? UI_SK_GREEN_W  : z == SK_CENTRE ? UI_SK_CENTRE_W  : UI_SK_RED_W;
    for (unsigned i = 0; i < w; i++) b[i] = (char)g_grid[UI_SK_ROW][c0 + i].ch;
    b[w] = 0; return b;
}
static int skhas(int z, const char *label){ return strstr(skzone(z), label) != 0; }
/* find a rendered row by its label: indexing item rows by position breaks every time the tree grows. Returns UI_ROWS if
 * absent.
 * descend a labelled path from the root; selects the final item without opening it */
static void nav_path2(menu_ui *m, const char *a, const char *b, const char *c){
    const char *p[3] = { a, b, c };
    for (unsigned k = 0; k < 3u && p[k]; k++) {
        unsigned n = menu_cur_page(m)->n, i;
        for (i = 0; i < n && strcmp(menu_cur_item(m)->label, p[k]); i++) menu_key_press(m, MK_DOWN, 0);
        if (menu_cur_item(m)->type == MI_SUBMENU) menu_key_press(m, MK_OK, 0);
    }
}
static unsigned rowfind(const char *needle){
    /* the area under the title: the list's six rows, or a card's label, help lines and prompt (record rows 3-14) */
    for (unsigned r = MR_ITEM_ROW0; r < UI_SK_ROW && r < UI_ROWS; r++)
        if (rowhas(r, needle)) return r;
    return UI_ROWS;
}

static unsigned r_last_grid_row(void){ return UI_GRID_ROW0 + 3u * UI_GRID_BAND - 1u; }

/* ---- 1. the layout contract ------------------------------------------------------------------ */
static void t_layout(void)
{
    menu_ui m; settings_init(); menu_init(&m);
    memset(g_grid,0,sizeof g_grid); g_oob=0;
    menu_open(&m, 0); memset(g_written,0,sizeof g_written);
    menu_render(&m);

    CK(g_oob == 0, "renderer wrote %u cells out of bounds", g_oob);
    CK(g_written[MR_TITLE_ROW], "title row not drawn");
    /* rows 0-1 are the status bar — the tree must never write them (it reserves them) */
    CK(!g_written[0] && !g_written[1], "★ the tree wrote the status bar's rows (0:%u 1:%u)", g_written[0], g_written[1]);
    CK(MR_TITLE_ROW == 2u && MR_ITEM_ROW0 == 3u && MR_ITEM_ROW0 + MENU_ROWS <= UI_SK_ROW - 1u, "row plan");
    /* the root is the 3x3 grid: the title names the selected group in full, each cell carries its digit (top-left of its
     * zone) and its caption (the band's last row), and the columns are the key zones */
    CK(rowhas(MR_TITLE_ROW, "MENU") && rowhas(MR_TITLE_ROW, "QUICK"), "root title = %s", rowtext(MR_TITLE_ROW));
    for (unsigned i = 0; i < MENU_TREE[PG_MAIN].n; i++) {
        unsigned z = i % 3u, r0 = UI_GRID_ROW0 + (i / 3u) * UI_GRID_BAND, c0 = UI_SK_ZONE_C0(z), w = UI_SK_ZONE_W(z);
        const char *l = MENU_TREE[PG_MAIN].items[i].label; unsigned n = 0, c, found = 0;
        while (l[n]) n++;
        CK(n <= w, "caption %s is wider than its zone (%u > %u)", l, n, w);
        CK(g_grid[r0][c0].ch == (uint8_t)('1' + i), "cell %u: digit %c expected at r%u c%u, got %c", i, '1' + i, r0, c0, g_grid[r0][c0].ch);
        for (c = c0; c + n <= c0 + w && !found; c++) {     /* the caption lies inside its own zone */
            unsigned k; for (k = 0; k < n; k++) { char e = l[k]; if (e >= 'a' && e <= 'z') e = (char)(e - 32);
                if (g_grid[r0 + UI_GRID_BAND - 1u][c + k].ch != (uint8_t)e) break; }
            found = (k == n); }
        CK(found, "cell %u: caption %s not under its zone on row %u: %s", i, l, r0 + UI_GRID_BAND - 1u, rowtext(r0 + UI_GRID_BAND - 1u));
        CK(((g_grid[r0][c0 + 1u].attr) & 0xF) == (i == 0u ? UI_HDR : UI_BG), "cell %u: only the SELECTED cell is lit", i);
    }
    CK(r_last_grid_row() == UI_SK_ROW - 1u, "the grid fills down to the row above the soft keys");
    /* the soft keys are the bottom row — directly over the keys */
    CK(UI_SK_ROW == UI_ROWS-1u, "soft-key bar must be the bottom row (over the keys)");
    CK(g_written[UI_SK_ROW], "soft-key row not drawn");
    CK(skhas(SK_GREEN, "OPEN") && skhas(SK_RED, "EXIT"), "root keys: green=[%s] red=[%s]", skzone(SK_GREEN), skzone(SK_RED));
    /* a group page: items from row 3, rows 13-14 cleared (the grid's last band must not survive) */
    menu_key_press(&m, MK_OK, 0); memset(g_written,0,sizeof g_written); menu_render(&m);
    CK(!g_written[0] && !g_written[1], "★ a page wrote the status bar's rows");
    for (unsigned i = 0; i < MENU_ROWS; i++)
        CK(g_written[MR_ITEM_ROW0 + i], "item row %u not drawn", i);
    CK(g_written[UI_SK_ROW - 2u] && g_written[UI_SK_ROW - 1u], "rows 13-14 not cleared");
    CK(skhas(SK_RED, "BACK"), "below the root RED is BACK: [%s]", skzone(SK_RED));
    { char want[8]; char *q = want; *q++='1'; *q++='/';      /* derived from the tree, never hardcoded */
      q = ui_u32(q, menu_cur_page(&m)->n); *q=0;
      CK(rowhas(MR_TITLE_ROW, want), "position indicator %s missing: %s", want, rowtext(MR_TITLE_ROW)); }

    /* a closed menu writes nothing at all */
    menu_close(&m); memset(g_written,0,sizeof g_written);
    menu_render(&m);
    for (unsigned r=0;r<UI_ROWS;r++) CK(!g_written[r], "closed menu wrote row %u", r);
}

/* ---- 2. what the rows actually say ----------------------------------------------------------- */
static void t_content(void)
{
    menu_ui m; settings_init(); menu_init(&m);
    g_menu_host_fm = 1;                                      /* Squelch (the number probed below) is an FM row */
    menu_open(&m, 0);
    menu_render(&m);
    /* a digit opens its group at the root (menu_digit) — 1 is the Quick page */
    CK(menu_digit(&m, 1u) && menu_cur_page(&m) == &MENU_TREE[PG_QUICK], "★ digit 1 at the root opens Radio, on %s", menu_cur_page(&m)->title);
    menu_render(&m);
    CK(rowhas(MR_TITLE_ROW, "QUICK") && !rowhas(MR_TITLE_ROW, "MENU>"), "title = %s (★ #43 S2 no crumb when BACK returns to the root)", rowtext(MR_TITLE_ROW));
    CK(!skhas(SK_CENTRE, "BACK") && !skhas(SK_GREEN, "BACK"), "★ BACK must sit over the RED key only: [%s]", rowtext(UI_SK_ROW));
    { unsigned tx = rowfind("TX POWER");                     /* an enum */
      CK(tx < UI_ROWS, "Tx Power is on screen");
      if (tx < UI_ROWS) CK(rowhas(tx, "VERY LOW"), "enum must render its LABEL, got %s", rowtext(tx)); }   /* short names */
    menu_key_press(&m, MK_BACK, 0); (void)menu_digit(&m, 5u);   /* Squelch Level's one home: Audio (an FM row) */
    menu_render(&m);
    { unsigned sq = rowfind("SQUELCH LEVEL");                /* a number */
      CK(sq < UI_ROWS, "Squelch is on screen");
      if (sq < UI_ROWS) CK(rowhas(sq, "0"), "number must render, got %s", rowtext(sq)); }

    /* edit mode: brackets + the AMB hue, and the hint changes */
    { unsigned n = menu_cur_page(&m)->n, i;                  /* select Squelch by label */
      for (i = 0; i < n && strcmp(menu_cur_item(&m)->label, "Squelch Level"); i++)
          menu_key_press(&m, MK_DOWN, 0); }
    menu_key_press(&m, MK_OK, 0);                            /* edit    */
    menu_key_press(&m, MK_UP, 0);                            /* -> 1    */
    menu_render(&m);
    { unsigned sq = rowfind("SQUELCH LEVEL");
      CK(rowhas(sq, "[1]"), "edit must bracket the uncommitted value, got %s", rowtext(sq));
      CK(skhas(SK_GREEN, "SAVE") && skhas(SK_RED, "CANCEL"), "edit keys: [%s]", rowtext(UI_SK_ROW));
      /* the bracketed value must carry the warn hue — it is not the radio's state yet */
      { int amb = 0;
        for (unsigned c=0;c<UI_COLS;c++) if (((g_grid[sq][c].attr>>4)&0xF) == UI_AMB) amb=1;
        CK(amb, "an uncommitted value must be AMB"); } }

    {   /* a TEXT row shows its text (not "0") */
        menu_ui m2; char keep[24]; memcpy(keep, g_rid_name_stub, sizeof keep);
        settings_init(); menu_init(&m2); menu_open(&m2, 0);
        CK(menu_digit(&m2, 9u) && menu_cur_page(&m2) == &MENU_TREE[PG_SYSTEM], "digit 9 opens System");
        strcpy(g_rid_name_stub, "KILO-7"); menu_render(&m2);
        unsigned rn = rowfind("RADIO NAME");
        CK(rn < UI_ROWS && rowhas(rn, "KILO-7"), "★ Radio Name must show the name, got %s", rn < UI_ROWS ? rowtext(rn) : "(absent)");
        memcpy(g_rid_name_stub, keep, sizeof keep); menu_render(&m); }

    /* an ACTION shows no value and its own hint */
    settings_init(); menu_init(&m); menu_open(&m,0);
    { const char *path[] = { "System", "Time & GPS", "Sync Now" };   /* a confirm-gated row (Tools > Radio Check opens a screen and has no confirm) */
      for (unsigned k = 0; k < sizeof path / sizeof path[0]; k++) {
          unsigned n = menu_cur_page(&m)->n, i;
          for (i = 0; i < n && strcmp(menu_cur_item(&m)->label, path[k]); i++)
              menu_key_press(&m, MK_DOWN, 0);
          if (menu_cur_item(&m)->type == MI_SUBMENU) menu_key_press(&m, MK_OK, 0);
      } }
    menu_render(&m);
    /* Sync Now keys the PA, so it is confirm-gated and the hint must say ARM, not RUN. The hint line's whole job is to tell
     * the truth about what OK does right now; "RUN" on a row that only arms would be a hint that lies. */
    CK(skhas(SK_GREEN, "ARM"), "confirm-gated action: green must say ARM, got [%s]", skzone(SK_GREEN));
    CK(rowfind("SYNC NOW") < UI_ROWS, "Sync Now is on screen");

    /* Armed: the operator must see it, or the confirm is just a second keypress. Both the prompt and the hint change, and
     * the hint must name the escape. */
    menu_key_press(&m, MK_OK, 0);
    menu_render(&m);
    CK(rowfind("PRESS OK AGAIN TO RUN") < UI_ROWS, "★ the armed prompt is on screen");
    CK(skhas(SK_GREEN, "CONFIRM"), "armed: green = [%s]", skzone(SK_GREEN));
    CK(skhas(SK_RED, "CANCEL"), "★ the armed bar must name the way out, over the RED key: [%s]", skzone(SK_RED));
    CK(((g_grid[UI_SK_ROW][UI_SK_GREEN_C0 + 1u].attr >> 4) & 0xF) == UI_RED, "★ CONFIRM fires a transmitter: it must be RED");

    /* Cancelled: both must go away again, or a stale prompt tells the operator they are still armed when they are not —
     * which is worse than never showing it. */
    menu_key_press(&m, MK_DOWN, 0);
    menu_render(&m);
    CK(rowfind("PRESS OK AGAIN TO RUN") >= UI_ROWS, "★ the armed prompt clears on cancel");
}


/* The other mode's rows are not on the glass — and the Quick page's links draw their home rows (the Channel row names the
 * channel in use). */
static void t_mode_row_render(void)
{
    menu_ui m; settings_init(); menu_init(&m);
    g_menu_host_fm = 1; menu_open(&m, 0);
    CK(menu_digit(&m, 1u) && menu_cur_page(&m) == &MENU_TREE[PG_QUICK], "1 opens Quick");
    menu_render(&m);
    CK(rowfind("ENCRYPTION") >= UI_ROWS && rowfind("HOPPING") >= UI_ROWS, "★ FM: the DMR links are not drawn");
    CK(rowfind("DMR ONLY") >= UI_ROWS, "★ no DMR ONLY row anywhere");
    { unsigned r = itemrow("CHANNEL");   /* the Channel row names the channel in use (a link draws its home row) */
      CK(r < UI_ROWS && rowhas(r, "UHF 440.000"), "★ the Channel link shows the channel's name, got %s", r < UI_ROWS ? rowtext(r) : "(absent)"); }
    CK(rowhas(MR_TITLE_ROW, "1/2"), "★ FM: Quick counts its 2 shown rows: %s", rowtext(MR_TITLE_ROW));
    g_menu_host_fm = 0; menu_render(&m);
    { unsigned r = rowfind("ENCRYPTION");
      CK(r < UI_ROWS && !rowhas(r, "ONLY"), "★ DMR: Encryption is drawn, live, got %s", r < UI_ROWS ? rowtext(r) : "(absent)"); }
    CK(rowhas(MR_TITLE_ROW, "1/4"), "★ DMR: Quick counts 4: %s", rowtext(MR_TITLE_ROW));
}

/* Every row's help fits the space its page leaves (the same first/last the paint computes, the real wrap): a hint cut
 * mid-sentence ("3 is normal, as on a") reads as broken. A page with no room shows no help at all — fine. */
static void t_help_fits(void)
{
    /* Every row's help fits the `#` card whole, on every page — the card is how help is reached (the pane under a short list
     * shows it only when it fits whole). Pages of 8+ rows are checked too: there the card is the only way to see help. */
    unsigned checked = 0;
    for (unsigned pi = 0; pi < PG__COUNT; pi++) {
        const menu_page *pg = &MENU_TREE[pi];
        for (unsigned ii = 0; ii < pg->n; ii++) {
            const char *h = pg->items[ii].help;
            if (!h) continue;
            checked++;
            CK(mr_help_ex(h, 0u, MR_CARD_HELP_ROWS, 0), "★ %s > %s: help does not fit the card's %u rows: \"%s\"", pg->title,
               pg->items[ii].label, MR_CARD_HELP_ROWS, h);
        }
    }
    CK(checked >= 20u, "the check must actually see the help strings (saw %u)", checked);
}

/* ---- 3. scrolling: rows follow `top`, and never read past the page -------------------------- */
static void t_scroll(void)
{
    menu_ui m; settings_init(); menu_init(&m);
    menu_open(&m, 0);
    nav_path2(&m, "Channel", 0, 0);
    m.st[m.sp-1].top = 2; m.st[m.sp-1].sel = 3;
    g_oob = 0; menu_render(&m);
    CK(g_oob == 0, "scrolled render wrote out of bounds");
    /* derived from the tree: row 0 shows item[top], and item[sel] carries the marker */
    { const menu_item *it2 = &MENU_TREE[PG_CHANNEL].items[2];
      const menu_item *it3 = &MENU_TREE[PG_CHANNEL].items[3];
      char u[24]; unsigned k=0; const char *l=it2->label;
      while(*l && k<sizeof u-1){ char c=*l++; u[k++]=(c>='a'&&c<='z')?(char)(c-32):c; } u[k]=0;
      CK(rowhas(MR_ITEM_ROW0, u), "top=2 should start at %s, got %s", u, rowtext(MR_ITEM_ROW0));
      k=0; l=it3->label; u[k++]='>';
      while(*l && k<sizeof u-1){ char c=*l++; u[k++]=(c>='a'&&c<='z')?(char)(c-32):c; } u[k]=0;
      CK(rowhas(MR_ITEM_ROW0+1u, u), "selection at idx 3 should be %s, got %s", u, rowtext(MR_ITEM_ROW0+1u)); }
    /* rows past the end of the page must be blank, never stale or out of range. The first blank row is derived (page
     * length - top), never hardcoded. */
    for (unsigned i = (unsigned)MENU_TREE[PG_CHANNEL].n - 2u; i < MENU_ROWS; i++)
        CK(rowtext(MR_ITEM_ROW0+i)[0] == 0, "row %u past the page should be blank, got %s",
           i, rowtext(MR_ITEM_ROW0+i));
}

/* ---- 4. paint cost — the number the responsiveness argument rests on ---------------------------- */
static void t_paint_cost(void)
{
    menu_ui m; settings_init(); menu_init(&m);
    unsigned c_open, c_move, c_edit, c_step, c_descend, c_idle;

    memset(g_grid,0,sizeof g_grid);
    /* Each measurement must measure what it claims: a positional walk that a tree change moves would record "enter edit"
     * as 0 cells (not on an editable row at all). Each block below is self-contained: it puts the cursor where it needs it
     * before frame_begin(), so the frame captures only the action. */
    menu_open(&m, 0);
    frame_begin(); menu_render(&m);                           c_open    = frame_changed();
    frame_begin(); menu_render(&m);                           c_idle    = frame_changed();

    frame_begin(); menu_key_press(&m,MK_DOWN,0); menu_render(&m);  c_move = frame_changed();

    menu_close(&m); menu_open(&m, 0); menu_render(&m);
    nav_path2(&m, "System", 0, 0);                          /* selected, not opened */
    menu_render(&m);
    frame_begin(); menu_key_press(&m,MK_OK,0); menu_render(&m);    c_descend = frame_changed();

    menu_close(&m); menu_open(&m, 0);
    g_menu_host_fm = 1;                             /* Squelch is an FM row */
    nav_path2(&m, "Audio", "Squelch Level", 0);   /* on an editable number (its one home) */
    menu_render(&m);
    CK(!strcmp(menu_cur_item(&m)->label, "Squelch Level"), "paint-cost precondition: on Squelch, got %s",
       menu_cur_item(&m)->label);
    frame_begin(); menu_key_press(&m,MK_OK,0); menu_render(&m);    c_edit = frame_changed();
    CK(m.editing, "paint-cost precondition: editing");
    frame_begin(); menu_key_press(&m,MK_UP,0); menu_render(&m);    c_step = frame_changed();

    CK(c_idle == 0, "★ an unchanged frame must cost ZERO cells, got %u", c_idle);
    CK(c_move  < c_open, "moving the cursor (%u) must cost less than opening (%u)", c_move, c_open);
    CK(c_step  < c_move, "stepping a value (%u) must cost less than moving (%u)", c_step, c_move);
    CK(c_open  <= UI_ROWS*UI_COLS, "open cost %u exceeds the screen", c_open);

    printf("\n  ── PAINT COST (changed cells; %u bus writes each: 11 set_window + 96 pixel) ──\n",
           11u + 96u);
    { struct { const char *what; unsigned cells; } R[] = {
        {"idle frame (no input)", c_idle}, {"step a value",  c_step},
        {"move the cursor",       c_move}, {"enter edit",    c_edit},
        {"descend a page",     c_descend}, {"open the menu", c_open} };
      for (unsigned i=0;i<sizeof R/sizeof R[0];i++)
        printf("    %-22s %4u cells  %7u writes\n", R[i].what, R[i].cells, R[i].cells*107u);
      printf("    %-22s %4u cells  %7u writes   (worst case: every cell)\n",
             "FULL SCREEN", UI_ROWS*UI_COLS, UI_ROWS*UI_COLS*107u); }
    printf("  ⚠ ns-per-bus-write is the ONE unknown and is NOT measured here — it needs a radio.\n");
}

/* ── 5. the integration layer: live in the image and owning the keypad — the riskiest code in the unit. -Wunused-function
 * on menu_key_route / menu_tick_1ms is a lost-wiring signal (R-C6), not test scoping. */
static void t_key_routing(void)
{
    g_menu_ready = 0; settings_init();
    g_flush_n = g_invalidate_n = g_foreign_n = 0; g_last_reserve = 0xFFFF;
    g_sync_calls = 0;

    /* CLOSED: every key except GREEN must FALL THROUGH so the channel stepper still works */
    const char *pass[] = { "UP", "DOWN", "RED", "1", "9", "*", "#", "P1", "P2" };
    for (unsigned i = 0; i < sizeof pass / sizeof pass[0]; i++)
        CK(menu_key_route(pass[i]) == 0, "closed: %s must fall through to the old handler", pass[i]);
    CK(!menu_is_open(&g_menu), "still closed");
    CK(g_invalidate_n == 0, "nothing should have taken the screen");

    /* GREEN opens it — and reserves exactly rows 0-1 (the status bar stays). Not ui_main's rows 2-3 — that reservation would
     * skip the title and an item row, which never paint. */
    CK(menu_key_route("GREEN") == 1, "GREEN opens the menu");
    CK(menu_is_open(&g_menu), "open");
    CK(g_invalidate_n == 1, "took the screen once, got %u", g_invalidate_n);
    CK(g_last_reserve == 0x0003u, "★ must reserve rows 0-1 only, got 0x%04x", g_last_reserve);
    CK(g_flush_n >= 1, "painted");
    /* the pixel half, in order: claim -> cells -> flush -> grid icons -> status bar */
    CK(g_claim_n == 1u && g_icons_n == 1u && g_icons_sel == 0 && g_bar_n >= 1u,
       "open: claim %u icons %u (sel %d) bar %u", g_claim_n, g_icons_n, g_icons_sel, g_bar_n);
    menu_paint_now();
    CK(g_icons_n == 1u, "★ an unchanged grid must not redraw its icons (%u)", g_icons_n);
    CK(menu_key_route("DOWN") == 1 && g_icons_n == 2u && g_icons_sel == 1, "icons follow the selection");
    CK(menu_key_route("UP") == 1 && g_icons_sel == 0, "and back");
    /* leaving the root blanks the icons ONCE (they are pixels no cell repaints); returning redraws them */
    {   unsigned e0 = g_erase_n, i0 = g_icons_n;
        CK(menu_key_route("GREEN") == 1 && g_menu.sp == 2u, "into Call");
        CK(g_erase_n == e0 + 1u, "★ leaving the root must erase the grid's icons (%u->%u)", e0, g_erase_n);
        menu_paint_now();
        CK(g_erase_n == e0 + 1u, "and only once (%u)", g_erase_n);
        CK(menu_key_route("RED") == 1 && g_icons_n == i0 + 1u && g_icons_sel == 0, "back on the grid: icons redrawn"); }
    /* back from something that painted behind the grid (a full-screen view): the tree must claim again */
    {   unsigned c0 = g_claim_n, i0 = g_icons_n;
        g_foreign_flag = 1; menu_paint_now();
        CK(g_claim_n == c0 + 1u && g_icons_n == i0 + 1u, "★ a foreign paint must be followed by a re-claim (claims %u->%u, icons %u->%u)",
           c0, g_claim_n, i0, g_icons_n); }
    /* The shadow must be re-derived from the radio on every open. settings_init() zeroes it, so a menu that opens without
     * this call displays defaults, and menu.inc.c seeds the editor from what is displayed — opening TX Power on a radio
     * running High would start at Low and a confirming keypress would silently downgrade it. */
    CK(g_sync_calls >= 2, "open must re-seed the shadow (lazy_init + screen_enter), got %u", g_sync_calls);

    /* Open: the nav keys are consumed, everything the menu has no use for still falls through. 1..9 jump to that row and are
     * therefore consumed (falling through would only reach panel.inc.c's unbound-key path). `0` is not a row, so it still
     * falls through. */
    CK(menu_key_route("DOWN") == 1, "DOWN consumed while open");
    CK(menu_key_route("UP")   == 1, "UP consumed while open");
    CK(menu_key_route("P1")   == 0, "P1 must still fall through while open");
    CK(menu_key_route("0")    == 0, "0 is not a row — must still fall through");
    /* The wire, not the engine. menuhost.c asserts menu_backspace() works by calling it directly; this asserts the route
     * from '*', without which the editor has no way to fix a typo on the radio. */
    CK(menu_key_route("*")    == 0, "* falls through when nothing is being typed");
    {   /* at the root a digit opens its group (the grid is laid out like the keypad) */
        CK(menu_key_route("9") == 1, "a digit at the root is consumed");
        CK(g_menu.sp == 2u && menu_cur_page(&g_menu) == &MENU_TREE[PG_SYSTEM], "★ 9 must open System, sp=%u", g_menu.sp);
        CK(menu_key_route("RED") == 1 && g_menu.sp == 1u && g_menu.st[0].sel == 8u, "RED returns to the grid on 9");
        CK(menu_key_route("1") == 1 && menu_cur_page(&g_menu) == &MENU_TREE[PG_QUICK], "1 opens Radio");
        /* below the root a digit only selects (a row may be an action or an edit); a digit numbers the shown rows (the Quick
         * page hides its DMR links in FM) */
        const menu_page *qp = menu_cur_page(&g_menu); unsigned n = mv_n(qp);
        char d[2]; d[0] = (char)('0' + n); d[1] = 0;
        CK(n >= 2u && n <= 8u, "Quick must show 2..8 rows for this probe, got %u", n);
        CK(menu_key_route(d) == 1 && g_menu.sp == 2u && g_menu.st[1].sel == (uint8_t)mv_item(qp, n - 1u),
           "digit %s must select shown row %u and stay, got sel %u sp %u", d, n - 1u, g_menu.st[1].sel, g_menu.sp);
        CK(menu_key_route("1") == 1 && g_menu.st[1].sel == 0u, "digit 1 selects the FIRST row");
        /* out of range is consumed and ignored, never a silent fall-through mid-menu */
        CK(menu_key_route("9") == 1 && g_menu.st[1].sel == 0u, "an out-of-range digit is consumed and moves nothing");
        CK(menu_key_route("RED") == 1 && g_menu.sp == 1u, "back to the grid");
        CK(menu_key_route("1") == 1 && menu_key_route("RED") == 1, "1 opens, RED backs out");
        CK(g_menu.st[0].sel == 0u, "grid cursor on 1");
    }

    /* descend with GREEN, back out with RED, and RED at the root gives the screen back */
    CK(menu_key_route("GREEN") == 1, "GREEN descends");
    CK(g_menu.sp == 2, "descended, sp=%u", g_menu.sp);
    CK(menu_key_route("RED") == 1, "RED backs out");
    CK(g_menu.sp == 1, "back at root, sp=%u", g_menu.sp);
    g_foreign_n = 0;
    CK(menu_key_route("RED") == 1, "RED at root closes");
    CK(!menu_is_open(&g_menu), "closed");
    CK(g_foreign_n == 1, "★ must hand the screen back via ui_foreign, got %u", g_foreign_n);

    /* and once closed, UP/DOWN fall through again — the channel stepper is restored */
    CK(menu_key_route("UP") == 0, "UP falls through again once closed");
}

/* Hop View's key contract: UP/DOWN stay in the view (cursor, + activity for the 15 s exit); any other key dismisses it like
 * every view; and it repaints on the tick because its data is live. */
static void t_hopview_keys(void)
{
    g_menu_ready = 0; settings_init();
    menu_key_route("GREEN");                                  /* open the menu */
    g_menu_view = MV_HOPVIEW; g_hv_steps = 0; g_hv_paints = 0;
    g_menu.t_key_ms = 0; g_menu_ms = 5000u;
    CK(menu_key_route("UP") == 1 && g_hv_steps == 1 && g_hv_last_d == 1, "hop view: UP moves the cursor +1");
    CK(g_menu_view == MV_HOPVIEW, "hop view: UP keeps the view open");
    CK(g_menu.t_key_ms == g_menu_ms, "hop view: a cursor key counts as activity (no 15 s exit while reading)");
    CK(menu_key_route("DOWN") == 1 && g_hv_steps == 2 && g_hv_last_d == -1, "hop view: DOWN moves the cursor -1");
    { unsigned p0 = g_hv_paints; for (unsigned i = 0; i < 1000u; i++) menu_tick_1ms();
      CK(g_hv_paints >= p0 + 2u, "hop view: live data repaints on the tick (2 Hz), got %u", g_hv_paints - p0); }
    CK(menu_key_route("RED") == 1 && g_menu_view == MV_TREE && g_hv_steps == 2, "hop view: RED dismisses (no cursor move)");
    g_menu_view = MV_HOPVIEW;
    CK(menu_key_route("GREEN") == 1 && g_menu_view == MV_TREE, "hop view: GREEN dismisses too");
    menu_key_route("RED"); menu_key_route("RED");             /* close the menu */
}

/* the Tools views: each repaints at its own rate; a live view holds the menu open past the 15 s inactivity exit, while a
 * static view (the logo) still times out. Radio Check keeps its keys: every key goes to the screen first, and only one it
 * does not claim — RED with nothing running — closes it. */
static void t_tools_keys(void)
{
    g_menu_ready = 0; settings_init();
    menu_key_route("GREEN");
    g_menu_view = MV_RADIOCHECK; g_rc_keys = 0; g_rc_paints = 0; g_rc_claims = 1; g_menu.t_key_ms = 0; g_menu_ms = 5000u;
    CK(menu_key_route("DOWN") == 1 && menu_key_route("UP") == 1 && g_rc_keys == 2 && g_menu_view == MV_RADIOCHECK,
       "radio check: UP/DOWN are the screen's (the highlight), the view stays");
    CK(menu_key_route("GREEN") == 1 && menu_key_route("#") == 1 && g_rc_keys == 4 && g_menu_view == MV_RADIOCHECK,
       "★ #78 GREEN (Replay) and # (Silent check) go to the screen and do NOT close it (keys=%u view=%u)", g_rc_keys, g_menu_view);
    CK(menu_key_route("RED") == 1 && g_rc_keys == 5 && g_menu_view == MV_RADIOCHECK, "★ #78 RED the screen claims (Stop, a test running) does NOT close it");
    { unsigned p0 = g_rc_paints; for (unsigned i = 0; i < 1000u; i++) menu_tick_1ms();
      CK(g_rc_paints >= p0 + 5u && g_rc_paints <= p0 + 6u, "radio check: live, repaints at 5 Hz, got %u in 1 s", g_rc_paints - p0); }
    { for (unsigned i = 0; i < 30000u; i++) menu_tick_1ms();
      CK(menu_is_open(&g_menu) && g_menu_view == MV_RADIOCHECK, "★ radio check: a watched view survives 30 s (no 15 s exit)"); }
    g_rc_claims = 0;
    CK(menu_key_route("RED") == 1 && g_menu_view == MV_TREE, "radio check: RED with nothing running dismisses, as every view");
    g_rc_claims = 1;
    g_menu_view = MV_SIGNAL; g_sig_paints = 0;
    { for (unsigned i = 0; i < 1000u; i++) menu_tick_1ms();
      CK(g_sig_paints >= 5u && g_sig_paints <= 6u, "signal: a meter repaints at 5 Hz, got %u in 1 s", g_sig_paints); }
    { for (unsigned i = 0; i < 30000u; i++) menu_tick_1ms();
      CK(menu_is_open(&g_menu) && g_menu_view == MV_SIGNAL, "★ signal: a watched meter survives 30 s"); }
    CK(menu_key_route("UP") == 1 && g_menu_view == MV_TREE, "signal: any key (even UP) dismisses — it has no cursor");
    /* FM Radio: UP/DOWN tune (view stays), it is held open while listened to, and every way out powers the tuner off — a
     * dismissing key and menu_screen_leave (PTT, the inactivity exit's path). */
    g_menu_view = MV_FMRADIO; g_fm_steps = g_fm_closes = 0;
    CK(menu_key_route("UP") == 1 && g_fm_steps == 1 && g_fm_last_d == 1 && g_menu_view == MV_FMRADIO, "fm: UP tunes up, view stays");
    CK(menu_key_route("DOWN") == 1 && g_fm_steps == 2 && g_fm_last_d == -1, "fm: DOWN tunes down");
    { for (unsigned i = 0; i < 30000u; i++) menu_tick_1ms();
      CK(menu_is_open(&g_menu) && g_menu_view == MV_FMRADIO && g_fm_closes == 0, "★ fm: a playing radio survives 30 s, tuner still on"); }
    CK(menu_key_route("RED") == 1 && g_menu_view == MV_TREE && g_fm_closes == 1, "★ fm: RED dismisses AND powers the tuner off");
    /* the Channels list: UP/DOWN move its cursor (view stays), GREEN uses the channel under it and returns to the page, RED
     * goes back without choosing. Mutant-proven (Makefile MENURENDER_MUTS: GREEN not routed, UP/DOWN not routed). */
    g_menu_view = MV_CHANLIST; g_chl_steps = g_chl_uses = 0;
    CK(menu_key_route("DOWN") == 1 && g_chl_steps == 1 && g_chl_last_d == -1 && g_menu_view == MV_CHANLIST, "chanlist: DOWN moves the cursor");
    CK(menu_key_route("UP") == 1 && g_chl_steps == 2 && g_chl_last_d == 1, "chanlist: UP moves it back");
    CK(menu_key_route("GREEN") == 1 && g_chl_uses == 1 && g_menu_view == MV_TREE, "★ chanlist: GREEN uses the channel and returns");
    g_menu_view = MV_CHANLIST;
    CK(menu_key_route("RED") == 1 && g_chl_uses == 1 && g_menu_view == MV_TREE, "★ chanlist: RED goes back WITHOUT choosing");
    g_menu_view = MV_FMRADIO; menu_screen_leave();
    CK(g_menu_view == MV_TREE && g_fm_closes == 2, "★ fm: leaving the screen any other way powers it off too");
    g_menu_view = MV_SIGNAL; menu_screen_leave();
    CK(g_fm_closes == 2, "control: leaving a non-FM view does not touch the tuner");
    /* the control: a static view still closes on the inactivity exit */
    g_menu_view = MV_LOGO; g_menu.t_key_ms = g_menu_ms;
    { for (unsigned i = 0; i < 16000u; i++) menu_tick_1ms();
      CK(!menu_is_open(&g_menu), "control: the logo (static) still times out at 15 s"); }
}

static void t_tick(void)
{
    uint32_t t0;
    g_menu_ready = 0; settings_init();
    g_flush_n = g_invalidate_n = g_foreign_n = 0;

    /* the tick must count ms even while closed, and must NOT paint */
    uint32_t before = g_menu_ms;
    for (unsigned i = 0; i < 100; i++) menu_tick_1ms();
    CK(g_menu_ms == before + 100u, "tick must count ms, got %u", g_menu_ms - before);
    CK(g_flush_n == 0, "an uninitialised menu must never paint from the tick");

    /* Closed but ready — the case the guard's second half exists for. With g_menu_ready = 0, `if (!g_menu_ready) return;`
     * fires first and `!menu_is_open()` is never reached, so deleting it would pass. A test can pass via the wrong check
     * (R-C5). */
    menu_key_route("GREEN");                 /* initialises AND opens */
    menu_key_route("RED");                   /* close it — g_menu_ready stays 1 */
    CK(!menu_is_open(&g_menu) && g_menu_ready, "precondition: closed but ready");
    g_flush_n = 0;
    for (unsigned i = 0; i < 200; i++) menu_tick_1ms();
    CK(g_flush_n == 0, "★ a closed-but-ready menu must not paint: %u flush(es)", g_flush_n);

    menu_key_route("GREEN");
    t0 = g_menu_ms;
    g_flush_n = 0;
    for (unsigned i = 0; i < 100; i++) menu_tick_1ms();      /* 100 ms at 20 Hz -> ~2 paints */
    CK(g_flush_n >= 1 && g_flush_n <= 3, "20 Hz repaint expected ~2 in 100 ms, got %u", g_flush_n);
    CK(menu_is_open(&g_menu), "still open well inside the timeout");

    /* the inactivity timeout must close it and hand the screen back. Bounded: an unbounded `while (g_menu_ms - t0 < ...)`
     * hangs forever the moment an injected fault stops the ms counter, and a test that can hang wedges the injection
     * harness. */
    g_foreign_n = 0;
    for (unsigned guard = 0; guard < MENU_EXIT_MS * 2u + 100u; guard++) {
        if (g_menu_ms - t0 >= MENU_EXIT_MS + 2u) break;
        menu_tick_1ms();
    }
    CK(g_menu_ms - t0 >= MENU_EXIT_MS + 2u, "the ms counter must advance — it did not");
    CK(!menu_is_open(&g_menu), "★ inactivity timeout must close the menu — the operator's way out");
    CK(g_foreign_n == 1, "and hand the screen back, got %u", g_foreign_n);

    /* a keypress must postpone the timeout */
    g_menu_ready = 0; menu_key_route("GREEN");
    for (unsigned i = 0; i < MENU_EXIT_MS - 100u; i++) menu_tick_1ms();
    CK(menu_is_open(&g_menu), "precondition: still open just before the timeout");
    menu_key_route("DOWN");                                   /* activity */
    for (unsigned i = 0; i < 200u; i++) menu_tick_1ms();
    CK(menu_is_open(&g_menu), "★ a keypress must reset the inactivity timer");
}

/* Navigate to a page by label, the way t_content does. */
static void goto_page(menu_ui *m, const char *const *path, unsigned depth)
{
    for (unsigned k = 0; k < depth; k++) {
        unsigned n = menu_cur_page(m)->n, i;
        for (i = 0; i < n && strcmp(menu_cur_item(m)->label, path[k]); i++)
            menu_key_press(m, MK_DOWN, 0);
        if (menu_cur_item(m)->type == MI_SUBMENU) menu_key_press(m, MK_OK, 0);
    }
}

/* The point of the FH row is that "configured" and "running" read differently. A screen that says the same thing for both
 * cannot show a hop schedule that agrees perfectly between two radios while being driven by a stopped clock. So the test
 * drives the three states and asserts the row text actually changes — the one property a person cannot verify by reading
 * the code. */
static void t_info_rows_report_state(void)
{
    static const char *const P[] = { "System", "Status" };   /* the live rows are System > Status */
    menu_ui m; settings_init(); menu_init(&m);
    menu_open(&m, 0);
    goto_page(&m, P, 2);
    menu_render(&m);
    CK(rowhas(MR_TITLE_ROW, "SYSTEM>STATUS"), "title = %s", rowtext(MR_TITLE_ROW));

    g_fh_en = 0; g_fh_hp = 0; menu_render(&m);
    CK(rowhas(itemrow("HOPPING"), "OFF"), "no hop set should read OFF, got %s", rowtext(itemrow("HOPPING")));

    g_fh_en = 1; g_fh_hp = 0; menu_render(&m);
    CK(rowhas(itemrow("HOPPING"), "ARMED"), "configured-but-never-hopped should read ARMED, got %s",
       rowtext(itemrow("HOPPING")));
    CK(!rowhas(itemrow("HOPPING"), "RUN"), "ARMED must NOT claim RUN: %s", rowtext(itemrow("HOPPING")));

    g_fh_en = 1; g_fh_hp = 17; menu_render(&m);
    CK(rowhas(itemrow("HOPPING"), "RUN 17"), "17 hops should read RUN 17, got %s", rowtext(itemrow("HOPPING")));
    /* an FM channel with its Freq Hop flag on does not hop: OFF, not RUN */
    g_fh_dmr = 0; menu_render(&m);
    CK(rowhas(itemrow("HOPPING"), "OFF"), "★ an FM channel must read OFF whatever its Freq Hop flag, got %s", rowtext(itemrow("HOPPING")));
    g_fh_dmr = 1;

    /* BAND SPLIT — a plan holding a VHF range and a UHF range. Every hop that would cross the divide is refused (wrong PA
     * calibration the other side), so the operator must see why the link feels dead rather than a state that merely looks
     * un-started. The first case is the one that matters: a two-band plan refuses roughly half its hops, so hops>0 and
     * refusals>0 is the normal cross-band case. A row that only flagged "refused and never hopped" would almost never
     * appear. */
    g_fh_en = 1; g_fh_hp = 9; g_fh_brej = 8; menu_render(&m);
    CK(rowhas(itemrow("HOPPING"), "BAND SPLIT"),
       "hops AND refusals together (the normal cross-band case) must read BAND SPLIT, got %s",
       rowtext(itemrow("HOPPING")));
    CK(!rowhas(itemrow("HOPPING"), "RUN"),
       "BAND SPLIT must not also claim RUN — the plan is not running as configured: %s",
       rowtext(itemrow("HOPPING")));

    g_fh_en = 1; g_fh_hp = 0; g_fh_brej = 12; menu_render(&m);
    CK(rowhas(itemrow("HOPPING"), "BAND SPLIT"),
       "every hop refused must read BAND SPLIT, not ARMED, got %s", rowtext(itemrow("HOPPING")));
    CK(!rowhas(itemrow("HOPPING"), "ARMED"),
       "ARMED must not stand in for a state that has been actively REFUSED: %s",
       rowtext(itemrow("HOPPING")));

    /* the row must go back to normal once the refusals are gone — a latched warning is its own defect */
    g_fh_brej = 0; g_fh_hp = 17; menu_render(&m);
    CK(rowhas(itemrow("HOPPING"), "RUN 17"), "no refusals -> RUN again, got %s", rowtext(itemrow("HOPPING")));

    /* the FH enable is a value row on the Hopping page (Freq Hop On/Off); this page carries only the status. The last hop
     * ("Last Hop") is a measure — it must show the real number. (FH_DWELL_S is a compile-time constant: no dwell row.) */
    g_fh_dw = 8; g_fh_n = 16; g_fh_khz = 439875u; menu_render(&m);
    CK(rowhas(itemrow("LAST HOP"), "439.875"),   "last-hop row = %s", rowtext(itemrow("LAST HOP")));
    g_fh_khz = 0; menu_render(&m);
    CK(rowhas(itemrow("LAST HOP"), "-"), "no hop yet should read '-', got %s", rowtext(itemrow("LAST HOP")));
}

/* the roster rows. An empty roster must not render as a name — "-" is the honest answer. */
static void t_contact_rows(void)
{
    static const char *const P[] = { "System", "Status" };   /* the roster rows are status: System > Status */
    menu_ui m; settings_init(); menu_init(&m);
    menu_open(&m, 0);
    goto_page(&m, P, 2);
    menu_render(&m);
    CK(rowhas(MR_TITLE_ROW, "SYSTEM>STATUS"), "title = %s", rowtext(MR_TITLE_ROW));

    /* The obvious assertion here is vacuous: checking only that the row contains "-" passes even when the bug is present,
     * because the placeholder name the fault injection substitutes — "CICADA-02" — contains a hyphen. The probe must
     * discriminate: assert no name is rendered, not merely that a dash appears somewhere in the row (R-C5). */
    g_pb_n = 0; g_pb_here = 0; g_pb_recent = 0; menu_render(&m);
    CK(rowhas(itemrow("LAST HEARD"), "-"), "empty roster should read '-', got %s", rowtext(itemrow("LAST HEARD")));
    CK(!rowhas(itemrow("LAST HEARD"), "CICADA"), "empty roster must render NO name, got %s", rowtext(itemrow("LAST HEARD")));
    CK(!rowhas(itemrow("LAST HEARD"), "0"), "empty roster must not render a digit either, got %s",
       rowtext(itemrow("LAST HEARD")));
    CK(rowhas(itemrow("PAIRED"), "0 - 0 HERE"), "empty count row = %s", rowtext(itemrow("PAIRED")));

    g_pb_n = 3; g_pb_here = 2; g_pb_recent = "CICADA-02"; menu_render(&m);
    CK(rowhas(itemrow("LAST HEARD"), "CICADA-02"), "recent name row = %s", rowtext(itemrow("LAST HEARD")));
    CK(rowhas(itemrow("PAIRED"), "3 - 2 HERE"), "count row = %s", rowtext(itemrow("PAIRED")));
}

/* Typing through the real key route keeps time. A router that never stamped the clock on a digit would (1) run the multi-tap
 * window from the last nav key, so a letter settles before its second tap ("22" typed AA, not B), and (2) not count typing
 * as activity — the 15 s exit would cancel a half-typed edit. */
static void t_typing_clock(void)
{
    static void (*const tick)(void) = menu_tick_1ms;
    g_menu_ready = 0; settings_init();
    if (menu_is_open(&g_menu)) menu_close(&g_menu);
    CK(menu_key_route("GREEN") == 1 && menu_is_open(&g_menu), "opens");
    CK(menu_key_route("9") == 1 && menu_cur_page(&g_menu) == &MENU_TREE[PG_SYSTEM], "9 -> System");
    CK(menu_key_route("1") == 1 && menu_key_route("GREEN") == 1 && g_menu.editing == 2, "Radio Name: text edit");
    while (g_menu.txt.len) (void)menu_key_route("*");                 /* start from an empty name */
    for (unsigned i = 0; i < 2000u; i++) tick();                       /* 2 s since the last nav key */
    CK(menu_key_route("2") == 1, "first tap");
    tick();                                                            /* one ms later — well inside 800 ms */
    CK(menu_key_route("2") == 1, "second tap");
    CK(g_menu.txt.len == 1u && g_menu.txt.buf[0] == 'B',
       "★ two quick taps of 2 must type ONE 'B', got len %u '%s'", g_menu.txt.len, g_menu.txt.buf);
    for (unsigned k = 0; k < 3u; k++) {                                /* 3 x 10 s of slow typing = 30 s > 15 s exit */
        for (unsigned i = 0; i < 10000u; i++) tick();
        CK(menu_is_open(&g_menu) && g_menu.editing == 2, "★ typing is activity: still editing after %u x 10 s", k + 1u);
        (void)menu_key_route("3");
    }
    CK(menu_key_route("RED") == 1, "cancel the edit");
    while (menu_is_open(&g_menu)) (void)menu_key_route("RED");
}

/* the last command the panel queued (the settings queue is real here: settings.inc.c) */
static int last_q(uint8_t *id, uint32_t *val)
{ if (g_set.head == g_set.tail) return 0; { uint8_t t = (uint8_t)((g_set.tail + SETQ_N - 1u) % SETQ_N);
  *id = g_set.q[t].id; *val = g_set.q[t].val; } return 1; }
static void t_pairwiz(void)
{
    static void (*const tick)(void) = menu_tick_1ms;
    uint8_t id; uint32_t val;
    g_menu_ready = 0; settings_init(); memset(&g_pw_host, 0, sizeof g_pw_host);
    if (menu_is_open(&g_menu)) menu_close(&g_menu);
    /* OPEN — as the drain does for the "Pair Radios" row */
    (void)menu_key_route("GREEN");                       /* the menu is up */
    g_pw_host.ch_khz = 440000u;
    pairwiz_open(); g_pw_full = 0; tick();
    CK(g_menu_view == MV_PAIR && g_pwui.page == PWUI_CHANNEL && g_pw_full >= 1u, "★ #349 the wizard opens on the pairing CHANNEL page, drawn");
    for (unsigned i = 0; i < 30000u; i++) tick();        /* 30 s > the 15 s inactivity exit */
    CK(g_menu_view == MV_PAIR && menu_is_open(&g_menu), "★ the wizard is not closed by the inactivity exit");
    { unsigned f0 = g_pw_full; for (unsigned i = 0; i < 200u; i++) tick();
      CK(g_pw_full == f0, "★ #349 an unchanged channel page is not repainted (%u repaints)", g_pw_full - f0); }
    /* the channel: * edits it; SET only with six digits, and it asks the radio (ACT_PAIR_CHAN) — the page then shows what the
     * radio publishes, repainted once when that changes; RED backs out with nothing asked */
    (void)menu_key_route("*"); CK(g_pwui.page == PWUI_CHEDIT && g_pwui.n == 0, "★ #349 * opens the channel entry");
    { const char *d = "441"; for (; *d; d++) { char k[2] = { *d, 0 }; (void)menu_key_route(k); } }
    { uint8_t t0 = g_set.tail; (void)menu_key_route("GREEN");
      CK(g_pwui.page == PWUI_CHEDIT && g_set.tail == t0, "★ #349 SET with 3 digits asks nothing (n=%u)", g_pwui.n); }
    { unsigned p0 = g_pw_part, f0 = g_pw_full; (void)menu_key_route("5");
      CK(g_pw_part == p0 + 1u && g_pw_full == f0, "★ #349 a channel digit redraws in place (#257)"); }
    (void)menu_key_route("0"); (void)menu_key_route("0");
    (void)menu_key_route("GREEN");
    CK(last_q(&id, &val) && id == ACT_PAIR_CHAN && val == 441500u && g_pwui.page == PWUI_CHANNEL && g_pwui.asked,
       "★ #349 SET queues ACT_PAIR_CHAN with the typed kHz (id %u val %u page %u)", id, val, g_pwui.page);
    g_pw_host.ch_khz = 441500u;                          /* the drain applied it: the radio publishes the new channel */
    { unsigned f0 = g_pw_full; tick(); CK(g_pw_full == f0 + 1u, "★ #349 the radio's new channel repaints the page (%u)", g_pw_full - f0);
      tick(); CK(g_pw_full == f0 + 1u, "★ #349 ...once"); }
    g_pw_host.ch_refused++;                              /* a later SET refused (not this radio's band): the page must say so */
    { unsigned f0 = g_pw_full; tick(); CK(g_pw_full == f0 + 1u, "★ #349 a refusal repaints the page (its red line)"); }
    (void)menu_key_route("*"); (void)menu_key_route("4");
    { uint8_t t0 = g_set.tail; (void)menu_key_route("RED");
      CK(g_pwui.page == PWUI_CHANNEL && g_set.tail == t0, "★ #349 RED leaves the entry, asking nothing"); }
    { uint8_t h0 = g_set.head, t0 = g_set.tail;
      CK(menu_key_route("9") == 1 && menu_key_route("UP") == 1, "stray keys are consumed...");
      CK(g_pwui.page == PWUI_CHANNEL && g_set.head == h0 && g_set.tail == t0, "★ ...and change nothing, ask the radio nothing"); }
    (void)menu_key_route("GREEN"); CK(g_pwui.page == PWUI_CHOOSE, "★ #349 OK on the channel goes on to the choice");
    /* JOIN: type the code; JOIN only once all six digits are in */
    (void)menu_key_route("DOWN"); CK(g_pwui.sel == 1, "DOWN moves to Join");
    (void)menu_key_route("GREEN"); CK(g_pwui.page == PWUI_ENTER && g_pwui.n == 0, "GREEN opens the code entry");
    (void)menu_key_route("4"); (void)menu_key_route("8"); (void)menu_key_route("2");
    { uint8_t t0 = g_set.tail; (void)menu_key_route("GREEN");
      CK(g_pwui.page == PWUI_ENTER && g_set.tail == t0, "★ JOIN with 3 digits does nothing (n=%u)", g_pwui.n); }
    (void)menu_key_route("*"); CK(g_pwui.n == 2 && g_pwui.dig[1] == '8', "* deletes the last digit");
    { const char *more = "29135"; for (; *more; more++) { char k[2] = { *more, 0 }; (void)menu_key_route(k); } }
    CK(g_pwui.n == 6 && memcmp(g_pwui.dig, "482913", 6) == 0, "six digits, and a seventh is ignored (%s)", g_pwui.dig);
    { unsigned p0 = g_pw_part, f0 = g_pw_full; (void)menu_key_route("1");
      CK(g_pw_part == p0 + 1u && g_pw_full == f0, "★ a digit key redraws in place, never the whole screen (#257)"); }
    (void)menu_key_route("GREEN");
    CK(last_q(&id, &val) && id == ACT_PAIR_JOIN && val == 482913u && g_pwui.page == PWUI_FOLLOW,
       "★ JOIN queues ACT_PAIR_JOIN with the typed code (id %u val %u)", id, val);
    /* the radio takes it: the step change repaints; RED is CANCEL while it runs (and does not close) */
    g_pw_host.gen++; g_pw_host.step = PWZ_LISTEN; g_pw_host.role = 1;
    { unsigned f0 = g_pw_full; tick(); CK(g_pw_full > f0, "★ a radio step change repaints the wizard in full"); }
    (void)menu_key_route("RED");
    CK(last_q(&id, &val) && id == ACT_PAIR_CANCEL && g_menu_view == MV_PAIR, "★ RED while running = CANCEL, the wizard stays");
    /* a failure offers TRY AGAIN (back to the choice) or EXIT */
    g_pw_host.gen++; g_pw_host.step = PWZ_FAIL; g_pw_host.fail = PWZF_CANCEL; tick();
    (void)menu_key_route("GREEN"); CK(g_pwui.page == PWUI_CHOOSE, "TRY AGAIN goes back to the choice");
    /* START: one press, the action is queued, the page follows */
    g_pwui.sel = 0; (void)menu_key_route("GREEN");
    CK(last_q(&id, &val) && id == ACT_PAIR_START && g_pwui.page == PWUI_FOLLOW, "★ START queues ACT_PAIR_START");
    g_pw_host.gen++; g_pw_host.step = PWZ_DONE; tick();
    (void)menu_key_route("GREEN");
    CK(!menu_is_open(&g_menu) && g_menu_view == MV_TREE, "DONE: GREEN closes the wizard and the menu");
    /* a pairing started ELSEWHERE (the console, a bench run) brings the wizard up, following it */
    g_pw_host.gen++; g_pw_host.step = PWZ_OFFER; g_pw_host.role = 0; tick();
    CK(menu_is_open(&g_menu) && g_menu_view == MV_PAIR && g_pwui.page == PWUI_FOLLOW,
       "★ a console-started pairing raises the wizard on the panel (R-U1)");
    g_pw_host.gen++; g_pw_host.step = PWZ_FAIL; tick();
    (void)menu_key_route("RED"); CK(!menu_is_open(&g_menu), "FAIL: RED exits");
    /* RED on "Setting up the radio..." (the start was asked for, the radio has not moved yet — from FM, the switch to DMR)
     * cancels the held start before closing: closing alone would leave it to start behind a closed wizard */
    (void)menu_key_route("GREEN"); pairwiz_open(); (void)menu_key_route("GREEN");   /* CHANNEL -> CHOOSE */
    g_pwui.sel = 0; (void)menu_key_route("GREEN");                                  /* START asked */
    CK(g_pwui.page == PWUI_FOLLOW && g_pwui.gen_req == g_pw_host.gen, "the start is asked, the radio has not moved");
    (void)menu_key_route("RED");
    CK(last_q(&id, &val) && id == ACT_PAIR_CANCEL && !menu_is_open(&g_menu), "★ #349 RED while setting up must CANCEL, then close (id %u)", id);
}

/* a view set behind the painter's back (About > Logo / Boot log, set by the settings drain after the key handler painted the
 * tree) is drawn on the next tick — not left invisible until a key dismisses it. */
static void t_view_drawn(void)
{
    g_menu_ready = 0; settings_init();
    if (menu_is_open(&g_menu)) menu_close(&g_menu);
    menu_key_route("GREEN");
    unsigned l0 = g_view_logo, b0 = g_view_blog;
    g_menu_view = MV_LOGO; menu_tick_1ms();
    CK(g_view_logo == l0 + 1u, "★ U4 a view set by the drain is painted on the next tick (logo %u)", g_view_logo - l0);
    for (unsigned i = 0; i < 2000u; i++) menu_tick_1ms();
    CK(g_view_logo == l0 + 1u, "★ ...and only once: a static view is not repainted (logo %u)", g_view_logo - l0);
    g_menu_view = MV_BOOTLOG; menu_tick_1ms();
    CK(g_view_blog == b0 + 1u, "★ U4 the boot log is drawn too (%u)", g_view_blog - b0);
    g_menu_view = MV_TREE; menu_close(&g_menu);
}

/* the menu clock is wall time: a pass that took 7 ms advances it 7, so the 15 s exit is 15 s of real time (~2143 passes
 * here, not 15000) and the 20 Hz repaint still lands about every 50 ms of real time. */
static void t_wall_clock(void)
{
    g_menu_ready = 0; settings_init();
    if (menu_is_open(&g_menu)) menu_close(&g_menu);
    g_menu_view = MV_TREE;
    menu_key_route("GREEN");
    g_menu_host_step = 7u; g_flush_n = 0;
    uint32_t m0 = g_menu_ms;
    for (unsigned i = 0; i < 100u; i++) menu_tick_1ms();                  /* 700 ms of wall time */
    CK(g_menu_ms - m0 == 700u, "★ U12 100 passes of 7 ms advance the clock 700 ms, got %u", g_menu_ms - m0);
    CK(g_flush_n >= 12u && g_flush_n <= 16u, "★ U12 a 20 Hz repaint over 700 ms is ~14 paints, got %u", g_flush_n);
    unsigned i = 0;
    while (menu_is_open(&g_menu) && i < 20000u) { menu_tick_1ms(); i++; }
    CK(!menu_is_open(&g_menu) && i < 2300u, "★ U12 the 15 s exit fires after 15 s of WALL time (%u passes of 7 ms)", i);
    g_menu_host_step = 1u;
}

/* Key Func — what each bound function does, through the real menu + settings queue (R-U1: a key is the menu's own function,
 * so the queue must hold exactly what the row would have queued), and the press rules end to end. */
static int kfq(uint8_t *kind, uint8_t *id, uint32_t *val)   /* pop the one queued command; 0 = none */
{ set_cmd c; if (!settings_cmd_pop(&c)) return 0; *kind = c.kind; *id = c.id; *val = c.val; return 1; }
static void kf_reset(void)
{
    g_menu_ready = 0; settings_init(); menu_lazy_init(); g_menu_view = MV_TREE;
    memset(g_kfh_have, 0, sizeof g_kfh_have); memset(g_kf_st, 0, sizeof g_kf_st);
    g_kf_swallow = 0; g_kf_monitor = 0; g_note[0] = 0; g_notes = 0; g_menu_host_fm = 0;
    for (int k = 0; k < KFK__N; k++) { g_kf_idx[k][0] = kf_default(k, 0); g_kf_idx[k][1] = kf_default(k, 1); }
}
static void kfh_set(uint8_t id, uint32_t v) { g_kfh_now[id] = v; g_kfh_have[id] = 1; }
/* a queued-but-deferred change (settings_apply's settings_pending) */
static uint32_t g_kfh_pend[SET__COUNT]; static uint8_t g_kfh_pending[SET__COUNT];
static int settings_pending(uint8_t id, uint32_t *out)
{ if (id >= SET__COUNT || !g_kfh_pending[id]) return 0; *out = g_kfh_pend[id]; return 1; }
static void t_keyfunc(void)
{
    uint8_t kind, id; uint32_t v;
    kf_reset(); g_batt_cv = 848u;
    kf_run(KFK_PF1, KF_VOLT, KF_EV_SHORT);
    CK(strcmp(g_note, "PF1 BATTERY 8.48V") == 0, "Volt names the key and the voltage, got '%s'", g_note);
    CK(!kfq(&kind, &id, &v), "Volt queues nothing");
    kf_reset(); kfh_set(SET_TX_POWER, 1u);
    kf_run(KFK_TOP, KF_TXPWR, KF_EV_SHORT);
    CK(kfq(&kind, &id, &v) && kind == SETQ_SET && id == SET_TX_POWER && v == 2u, "Tx Power steps from the RADIO's level (1 -> 2)");
    CK(strcmp(g_note, "TOP TX POWER Middle") == 0, "Tx Power shows the menu's own label, got '%s'", g_note);
    kf_reset(); kfh_set(SET_TX_POWER, 5u);
    kf_run(KFK_TOP, KF_TXPWR, KF_EV_SHORT);
    CK(kfq(&kind, &id, &v) && id == SET_TX_POWER && v == 0u, "Tx Power wraps past the last option (Auto -> Very Low), got %u", v);
    kf_reset(); kfh_set(SET_SQUELCH, 9u);
    kf_run(KFK_P1, KF_SQL, KF_EV_LONG);
    CK(kfq(&kind, &id, &v) && id == SET_SQUELCH && v == 0u && strcmp(g_note, "P1 SQL 0") == 0, "Sq Level wraps 9 -> 0, got %u '%s'", v, g_note);
    kf_reset(); kfh_set(SET_MODE, 0u);
    kf_run(KFK_P2, KF_CHTYPE, KF_EV_SHORT);
    CK(kfq(&kind, &id, &v) && id == SET_MODE && v == 1u && strcmp(g_note, "P2 MODE FM") == 0, "Switch ChType DMR -> FM ('%s')", g_note);
    /* the second press inside a call: FM is queued (deferred), the radio still in DMR -> the press goes back to DMR */
    kf_reset(); kfh_set(SET_MODE, 0u); g_kfh_pend[SET_MODE] = 1u; g_kfh_pending[SET_MODE] = 1;
    kf_run(KFK_P2, KF_CHTYPE, KF_EV_SHORT);
    CK(kfq(&kind, &id, &v) && id == SET_MODE && v == 0u && strcmp(g_note, "P2 MODE DMR") == 0,
       "★ #361 M3 Switch ChType toggles from the PENDING mode (FM queued -> DMR), got %u '%s'", v, g_note);
    g_kfh_pending[SET_MODE] = 0;
    kf_reset(); kfh_set(SET_ENCRYPT, 1u);
    kf_run(KFK_PF2, KF_ENC, KF_EV_SHORT);
    CK(kfq(&kind, &id, &v) && id == SET_ENCRYPT && v == 0u, "Digi Encrypt toggles the radio's state (on -> off)");
    kf_reset(); kfh_set(SET_FH_EN, 0u);
    kf_run(KFK_PF2, KF_FH, KF_EV_LONG);
    CK(kfq(&kind, &id, &v) && id == SET_FH_EN && v == 1u, "Freq Hop toggles the menu's value row (off -> on)");
    /* the two views open the menu first (the views live inside it), then queue the menu's own action */
    kf_reset();
    CK(!menu_is_open(&g_menu), "precondition: menu closed");
    kf_run(KFK_TOP, KF_FMRADIO, KF_EV_SHORT);
    CK(menu_is_open(&g_menu) && kfq(&kind, &id, &v) && kind == SETQ_ACTION && id == ACT_FMRADIO, "FM Radio opens the menu + queues ACT_FMRADIO");
    kf_reset(); kf_run(KFK_TOP, KF_RCHECK, KF_EV_SHORT);
    CK(menu_is_open(&g_menu) && kfq(&kind, &id, &v) && kind == SETQ_ACTION && id == ACT_RADIO_CHECK, "Radio Check queues ACT_RADIO_CHECK");
    /* Monitor: FM only, held */
    kf_reset(); g_menu_host_fm = 1;
    kf_run(KFK_PF2, KF_MONITOR, KF_EV_MOM_DOWN);
    CK(g_kf_monitor != 0u, "Monitor down opens the FM gate");
    kf_run(KFK_PF2, KF_MONITOR, KF_EV_MOM_UP);
    CK(g_kf_monitor == 0u, "Monitor up closes it");
    /* rebound while held: the release still closes the gate (by key, not by the binding at the release) */
    kf_reset(); g_menu_host_fm = 1;
    g_kf_idx[KFK_PF2][0] = 0u;
    { int mi = -1; for (int i = 0; i < KF_NSHORT_DIRECT; i++) if (KF_LIST_SHORT_DIRECT[i] == KF_MONITOR) mi = i;
      CK(mi >= 0, "Monitor is in the Short list"); g_kf_idx[KFK_PF2][0] = (uint8_t)mi; }
    kf_poll(1u << KFK_PF2, 100u);
    CK(g_kf_monitor != 0u, "PF2 bound to Monitor: the press opens the gate");
    CK(KF_LIST_SHORT_DIRECT[1] == KF_VOLT, "index 1 is Volt");
    g_kf_idx[KFK_PF2][0] = 1u;                                   /* rebound to Volt while held */
    kf_poll(0u, 200u);
    CK(g_kf_monitor == 0u, "★ #361 M5 a Monitor key rebound while held still closes the gate on release");
    /* a second key holding Monitor keeps it open until IT is released */
    kf_reset(); g_menu_host_fm = 1;
    kf_run(KFK_PF1, KF_MONITOR, KF_EV_MOM_DOWN); kf_run(KFK_PF2, KF_MONITOR, KF_EV_MOM_DOWN);
    kf_run(KFK_PF1, KF_MONITOR, KF_EV_MOM_UP);
    CK(g_kf_monitor != 0u, "★ #361 M5 PF2 still holds the gate after PF1's release");
    kf_run(KFK_PF2, KF_MONITOR, KF_EV_MOM_UP);
    CK(g_kf_monitor == 0u, "and PF2's release closes it");
    kf_reset(); g_menu_host_fm = 0;
    kf_run(KFK_PF2, KF_MONITOR, KF_EV_MOM_DOWN);
    CK(g_kf_monitor == 0u && strcmp(g_note, "PF2 MONITOR FM ONLY") == 0, "Monitor in DMR says FM ONLY, opens nothing ('%s')", g_note);
    /* the press rules, end to end through kf_press_edge + kf_poll (10 ms polls, as km_poll) */
    kf_reset(); g_batt_cv = 848u;
    CK(kf_press_edge("SIDE1", 1) == 1, "SIDE1 is a Key Func key");
    CK(kf_press_edge("GREEN", 1) == 0 && kf_press_edge("5", 1) == 0, "other keys are not (km_dispatch keeps them)");
    kf_poll(1u << KFK_PF1, 1000u); kf_poll(1u << KFK_PF1, 1100u);
    CK(g_notes == 0, "nothing happens while a short press is held");
    kf_poll(0u, 1150u);
    CK(strcmp(g_note, "PF1 BATTERY 8.48V") == 0, "PF1 default (Volt) fires on release ('%s')", g_note);
    kf_reset();
    kf_press_edge("SIDE1", 0);                                   /* a press on a DARK screen */
    kf_poll(1u << KFK_PF1, 1000u); kf_poll(0u, 1100u);
    CK(g_notes == 0 && !g_kf_swallow, "★ a wake press only wakes (and the swallow clears on release)");
    kf_reset();
    for (uint32_t t = 0; t <= 2500u; t += 10u) kf_poll(1u << KFK_PF1, 5000u + t);
    kf_poll(0u, 7600u);
    CK(g_notes == 0, "PF1 held 2.5 s with Long=Off: no Volt (stock: the long press swallows the short)");
    kf_reset(); g_kf_idx[KFK_P1][1] = 1u;                         /* P1 Long = Volt (KF_LIST_LONG[1]) */
    for (uint32_t t = 0; t <= 2500u; t += 10u) kf_poll(1u << KFK_P1, 5000u + t);
    CK(g_notes == 1u && strncmp(g_note, "P1 BATTERY", 10) == 0, "P1 Long fires while held, once ('%s', %u)", g_note, g_notes);
    kf_poll(0u, 7600u);
    CK(g_notes == 1u, "and the release adds nothing");
    /* a key the open menu consumes is the menu's: a view up swallows the press */
    kf_reset(); menu_open_for_key(); g_menu_view = MV_SIGNAL;
    kf_press_edge("TOP", 1);
    CK(g_menu_view == MV_TREE && (g_kf_swallow & (1u << KFK_TOP)), "★ TOP on an open view dismisses it and is swallowed");
    kf_poll(1u << KFK_TOP, 100u); kf_poll(0u, 200u);
    CK(!kfq(&kind, &id, &v), "and its Key Func does not also run");
    /* an armed action: a Key Func key cancels the arm and is swallowed; so does `*` */
    kf_reset(); g_batt_cv = 848u; menu_open_for_key(); g_menu.confirming = 1u;
    kf_press_edge("SIDE1", 1);
    CK(!g_menu.confirming && (g_kf_swallow & (1u << KFK_PF1)), "★ #361 M4 PF1 cancels an armed action and is swallowed");
    kf_poll(1u << KFK_PF1, 100u); kf_poll(0u, 200u);
    CK(g_notes == 0, "★ #361 M4 and its Volt does not also run ('%s')", g_note);
    g_menu.confirming = 1u;
    CK(menu_key_route("*") == 1 && !g_menu.confirming, "★ #361 M4 `*` cancels an armed action");
    g_menu.confirming = 0u;
}

/* The knob inside the menu (menuknob.h): open, a detent is the menu's — the channel-up way moves down the list and up a
 * value under an edit; closed, the menu takes nothing (and a detent it held is dropped, never the channel's).
 * Mutant-proven: MR_FAULT_KNOB_DIR_ONE_WAY. (The ISR's route is settingsstorehost t_chan_knob_menu.) */
static void t_knob(void)
{
    g_menu_ready = 0; settings_init(); g_menu_host_fm = 0;
    if (menu_is_open(&g_menu)) menu_close(&g_menu);
    g_menu_view = MV_TREE; g_menu_host_step = 1u;
    menu_tick_1ms();
    CK(!g_menu_knob_on, "closed: the knob is the channel's");
    menu_key_route("GREEN"); menu_key_route("2"); menu_tick_1ms();
    CK(g_menu_knob_on, "★ open: the knob is the menu's");
    CK(!strcmp(menu_cur_item(&g_menu)->label, "Channel"), "precondition: on Channel, got %s", menu_cur_item(&g_menu)->label);
    g_menu_knob_up++; menu_tick_1ms();
    CK(!strcmp(menu_cur_item(&g_menu)->label, "Name"), "★ a channel-up detent moves DOWN the list, got %s", menu_cur_item(&g_menu)->label);
    g_menu_knob_dn++; menu_tick_1ms();
    CK(!strcmp(menu_cur_item(&g_menu)->label, "Channel"), "★ the other way moves UP, got %s", menu_cur_item(&g_menu)->label);
    { unsigned i; for (i = 0; i < 20u && strcmp(menu_cur_item(&g_menu)->label, "Tx Power"); i++) menu_key_route("DOWN"); }
    menu_key_route("GREEN");
    CK(g_menu.editing == 1u, "precondition: editing Tx Power");
    { const uint32_t v0 = g_menu.edit_val;
      g_menu_knob_up++; menu_tick_1ms();
      CK(g_menu.edit_val == menu_step(menu_cur_item(&g_menu), v0, +1), "★ under an edit the channel-up detent raises the value (%u -> %u)",
         v0, g_menu.edit_val); }
    menu_key_route("RED");                                    /* cancel the edit */
    menu_key_route("RED_HOLD");
    CK(!menu_is_open(&g_menu), "closed again");
    g_menu_knob_up += 3u; menu_tick_1ms();
    CK(!menu_is_open(&g_menu) && !g_menu_knob_on, "★ detents with the menu closed open nothing and are not the menu's");
}

/* Hold RED: RED_HOLD once per hold at MR_RED_HOLD_MS, and it closes the menu from any depth, cancelling an edit (never
 * committing it). Mutant-proven: MR_FAULT_RED_HOLD_REPEATS. */
static void t_red_hold(void)
{
    (void)mr_red_hold(0, 0u);
    CK(!mr_red_hold(1, 1000u), "the press starts the clock");
    CK(!mr_red_hold(1, 1000u + MR_RED_HOLD_MS - 1u), "★ held just under the time: not yet");
    CK(mr_red_hold(1, 1000u + MR_RED_HOLD_MS), "★ held the full time: RED_HOLD");
    CK(!mr_red_hold(1, 1000u + MR_RED_HOLD_MS + 50u) && !mr_red_hold(1, 9000u), "★ ONCE per hold, however long it is held");
    CK(!mr_red_hold(0, 9100u), "released");
    CK(!mr_red_hold(1, 9200u) && mr_red_hold(1, 9200u + MR_RED_HOLD_MS), "a new hold fires again");
    (void)mr_red_hold(0, 20000u);
    g_menu_ready = 0; settings_init(); g_menu_host_fm = 0;
    if (menu_is_open(&g_menu)) menu_close(&g_menu);
    g_menu_view = MV_TREE;
    menu_key_route("GREEN"); menu_key_route("2");
    { unsigned i; for (i = 0; i < 20u && strcmp(menu_cur_item(&g_menu)->label, "Colour Code"); i++) menu_key_route("DOWN"); }
    menu_key_route("GREEN"); menu_key_route("UP");
    { set_cmd c; while (settings_cmd_pop(&c)) { }
      CK(menu_key_route("RED_HOLD") == 1 && !menu_is_open(&g_menu), "★ RED_HOLD closes the menu from an edit two levels down");
      CK(settings_cmd_pop(&c) == 0, "★ ...and the edit is CANCELLED, not committed"); }
}

/* The cards: `#` shows the selected row's help whole, any key takes it down (and does nothing else); an armed confirm is a
 * card with the prompt, in place of the list. */
static void t_cards(void)
{
    g_menu_ready = 0; settings_init(); g_menu_host_fm = 0;
    if (menu_is_open(&g_menu)) menu_close(&g_menu);
    g_menu_view = MV_TREE;
    menu_key_route("GREEN");                                      /* System > Time & GPS > Sync Now: a confirm-gated row */
    { const char *path[] = { "System", "Time & GPS", "Sync Now" };
      for (unsigned k = 0; k < sizeof path / sizeof path[0]; k++) {
          unsigned n = menu_cur_page(&g_menu)->n, i;
          for (i = 0; i < n && strcmp(menu_cur_item(&g_menu)->label, path[k]); i++) menu_key_route("DOWN");
          if (menu_cur_item(&g_menu)->type == MI_SUBMENU) menu_key_route("GREEN");
      } }
    CK(!strcmp(menu_cur_item(&g_menu)->label, "Sync Now"), "precondition: on Sync Now, got %s", menu_cur_item(&g_menu)->label);
    CK(menu_key_route("#") == 1 && g_mr_help_card, "★ # raises the help card");
    menu_render(&g_menu);
    CK(rowfind("TRANSMITS") < UI_ROWS && rowfind("AUTO SYNC") >= UI_ROWS, "★ the card shows the help in place of the list");
    { const uint8_t sel = g_menu.st[g_menu.sp-1].sel;
      CK(menu_key_route("DOWN") == 1 && !g_mr_help_card && g_menu.st[g_menu.sp-1].sel == sel, "★ any key takes it down, and only that"); }
    menu_key_route("GREEN");                                       /* arm */
    menu_render(&g_menu);
    CK(g_menu.confirming && rowfind("PRESS OK AGAIN TO RUN") < UI_ROWS && rowfind("AUTO SYNC") >= UI_ROWS,
       "★ the armed confirm is a card: the prompt, not the list");
    menu_key_route("RED");
    menu_render(&g_menu);
    CK(!g_menu.confirming && rowfind("AUTO SYNC") < UI_ROWS, "cancelled: the list is back");
    menu_key_route("RED_HOLD");
}

/* "Saved": store-on-change wrote an edit — the row under the list says so for MR_SAVED_MS. */
static void t_saved(void)
{
    g_menu_ready = 0; settings_init(); g_menu_host_fm = 0;
    if (menu_is_open(&g_menu)) menu_close(&g_menu);
    g_menu_view = MV_TREE; g_menu_host_step = 1u;
    menu_key_route("GREEN"); menu_key_route("6"); menu_tick_1ms();
    menu_render(&g_menu);
    CK(!rowhas(MR_TITLE_ROW, "SAVED"), "no save yet: no note (★ #43 S2 in the title's chip)");
    g_setap_autosaves++; menu_tick_1ms(); menu_render(&g_menu);
    CK(rowhas(MR_TITLE_ROW, "SAVED"), "★ a store-on-change save shows Saved: [%s]", rowtext(MR_TITLE_ROW));
    g_menu_host_step = 100u; for (unsigned i = 0; i < 20u; i++) menu_tick_1ms();
    menu_render(&g_menu);
    CK(!rowhas(MR_TITLE_ROW, "SAVED"), "★ ...for a moment only");
    g_menu_host_step = 1u; menu_key_route("RED_HOLD");
}

/* A value never runs into its label — every shown row of every page, in both modes, at the longest values the fixtures
 * reach (a 16-letter Radio Name; text values are cut at 13): the label, then a blank, then the value. A label that runs
 * into its value ("CHANNEL LIST8 UHF 440.000") is the Makefile's MENU_TREE_MUTS mutant, which must fail it. */
static void t_value_gap(void)
{
    unsigned rows = 0; char keep[sizeof g_rid_name_stub]; memcpy(keep, g_rid_name_stub, sizeof keep);
    strcpy(g_rid_name_stub, "ABCDEFGHIJKLMNOP");             /* a 16-letter Radio Name: 10 + 1 + 16 > 26 columns without the clip */
    for (unsigned fm = 0; fm < 2u; fm++)
        for (unsigned pi = 1; pi < PG__COUNT; pi++) {
            menu_ui m; settings_init(); menu_init(&m); g_menu_host_fm = fm; menu_open(&m, 0);
            m.sp = 2; m.st[1].page = (uint8_t)pi; m.st[1].sel = 0; m.st[1].top = 0;
            const menu_page *pg = &MENU_TREE[pi];
            for (unsigned top = 0; top < mv_n(pg); top += MENU_ROWS) {
                m.st[1].top = (uint8_t)top; menu_render(&m);
                for (unsigned k = 0; k < MENU_ROWS && top + k < mv_n(pg); k++) {
                    const menu_item *it = mi_res(&pg->items[mv_item(pg, top + k)]);
                    const char *t = rowtext(MR_ITEM_ROW0 + k); unsigned ll = (unsigned)strlen(it->label);
                    rows++;
                    CK(strlen(t) <= 1u + ll || t[1u + ll] == ' ', "★ %s > %s: the value runs into the label: [%s]", pg->title, it->label, t);
                }
            }
        }
    g_menu_host_fm = 0; memcpy(g_rid_name_stub, keep, sizeof keep);
    CK(rows >= 100u, "the check saw the rows (%u)", rows);
}

int main(void)
{
    t_mode_row_render();
    t_help_fits();
    t_layout(); t_content(); t_scroll(); t_paint_cost(); t_key_routing(); t_hopview_keys(); t_tools_keys(); t_tick();
    t_keyfunc(); t_info_rows_report_state(); t_contact_rows(); t_typing_clock(); t_pairwiz(); t_view_drawn(); t_wall_clock();
    t_knob(); t_red_hold(); t_cards(); t_saved(); t_value_gap();
    if (fails) { printf("menurenderhost: %d FAILED\n", fails); return 1; }
    printf("\nmenurenderhost: all checks passed\n");
    return 0;
}

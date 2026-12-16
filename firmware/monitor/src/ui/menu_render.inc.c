/* menu_render.inc.c — draws the menu into the existing character-cell grid (ui.inc.c), plus the full-screen views
 * (logo, boot/fault log, Hop View, Channels, Signal, FM Radio, Radio Check, the Pair Radios wizard).
 *
 * Note: must be included after ui.inc.c (it uses ui_puts/ui_row_fill/ui_u32 and the palette) and after menu.inc.c
 * (it reads the tree and the engine state). It runs on the UI thread (t_ui) and only paints and reads published
 * state (R-U2, R-U3).
 *
 * ── No second painter, and no dirty tracking here
 * ui.inc.c already holds `g_ui_want` / `g_ui_have` (26x16 cells, char+attr), per-row dirty flags, and a `ui_flush()`
 * that repaints only cells that actually differ, batched into runs of identical attribute — a finer diff than a
 * per-row scheme here would be. So this file only declares what the screen should say: it writes cells and
 * returns; the caller calls ui_flush(). Cost is proportional to what changed, not to what is displayed, and the menu
 * adds no framebuffer RAM.
 *
 * ── Row ownership (the rule that stops two renderers fighting for pixels)
 *   rows 0-1   the status bar (pixels, ui.inc.c — reserved from the cell flush)
 *   row 2      title bar
 *   rows 3..   items (MENU_ROWS of them, from MR_ITEM_ROW0)
 *   ── at the root, rows 3..14 are instead a 3x3 grid of the nine groups (three bands of four rows, the columns over
 *      the three keys); the icons are pixels drawn after the flush (ui_grid_icons).
 *   row 15     the soft-key bar (ui_softkeys) — each label over its key: GREEN left, rocker centre, RED right.
 *   ui_notify() only stores g_ui_msg, which ui_main draws on its row 14; nothing else writes row 15. Leaving the
 *   menu calls ui_foreign(), so ui_main clears the whole glass on its next frame. With two writers to one row,
 *   whichever ran last would win.
 *
 * ── Colour
 * State is carried by brightness within the green ramp (DIM label -> MID value -> HI selection); hue changes only
 * for things that are unsafe or wrong. An edit in progress is AMB because an uncommitted value on screen is not yet
 * the radio's state — the one place here that earns a hue. */
#define MON_UNIT_MENURENDER 1

#ifndef MON_UNIT_MENU
#error "menu_render.inc.c must be included AFTER menu.inc.c"
#endif

#define MR_TITLE_ROW 2u          /* rows 0-1 are the status bar */
#define MR_ITEM_ROW0 3u          /* items occupy rows 3 .. 3+MENU_ROWS-1 */
#define MR_RESERVE   ((uint16_t)((1u<<0)|(1u<<1)))   /* the status bar's rows, kept from the cell flush */
#define MR_VAL_END   (UI_COLS - 1u)   /* values right-align to here, leaving col 25 for the marker */

/* Render a value into `buf` (>= 14 bytes). Returns buf. Enumerated values use their label; numbers
 * are formatted; a submenu shows a chevron; INFO and ACTION show nothing. */
/* Live values for MI_INFO rows. Everything below lives in units the amalgamation includes after this one, so it is
 * reached by forward declaration — the same way ctl_msg.inc.c reaches call_wire.inc.c. Only functions cross units
 * here, which is why the FH state arrives as accessors rather than as the g_fh_* statics themselves. */
static int      fh_enabled(void);
static int      fh_shown(void);     /* mode_dmr.inc.c: configured and in DMR — what the screens call hopping */
static uint32_t fh_channels(void);
static uint32_t fh_hops(void);
static uint32_t fh_bandrej(void);   /* hops refused for crossing the VHF/UHF divide */
static uint32_t fh_last_khz(void);
static unsigned pb_count(void);
static unsigned pb_present(void);
static const char *pb_recent_name(void);
/* One declaration for the whole About page. about.inc.c is included last so it can read every subsystem it reports
 * on directly; the alternative was a dozen accessors existing only to cross an include boundary. The two painters
 * are full-screen views, not rows. */
static const char *about_info(uint8_t id, char *buf);
static unsigned plan_menu_count(void);   /* plan_menu.inc.c: ranges in the plan (the Range row's "2 of 3") */
static int plan_menu_unsent(void);       /* plan_menu.inc.c: the Hop Plan page holds edits not yet sent to the net (#111) */
/* Live radio state: these live in units the amalgamation includes later (rf, sct, rtc_hop), so they arrive as
 * accessors — the same crossing the FH and phonebook rows use, and the reason this file declares functions rather
 * than reaching for the g_* statics directly. */
static int         rtc_running(void);      /* rtc_hop.inc.c — backup domain on AND set up  */
static uint32_t    rtc_read(void);         /* rtc_hop.inc.c — seconds                      */

/* ── shared formatters. mr_2d lives here, the earlier of the two units that need it; about.inc.c calls it. */
static char *mr_2d(char *p, uint32_t v)
{ *p++ = (char)('0' + (v / 10u) % 10u); *p++ = (char)('0' + v % 10u); return p; }

/* kHz formatting is ui_khz() in ui.inc.c — one definition for the widget, the console and these rows. */
static void about_paint_logo(void);
static void about_paint_bootlog(void);
static void about_paint_faultlog(void);
static void rc_paint(void);               /* the Radio Check screen — ui_tick.inc.c (included later) */
static void rc_open(void);
static int  rc_key(const char *name);

/* The full-screen views. The menu is a grid renderer; the logo and the boot log are neither, so they are a mode on
 * top of it rather than a page inside it. Any key returns — there is nothing to navigate, and a view you cannot
 * leave is worse than no view. settings_apply.inc.c sets this when the corresponding MI_ACTION is confirmed (it is
 * included later, so it can assign it). */
enum { MV_TREE = 0, MV_LOGO, MV_BOOTLOG, MV_FAULTLOG, MV_RADIOCHECK, MV_HOPVIEW, MV_SIGNAL, MV_FMRADIO, MV_PAIR,
       MV_CHANLIST };
/* The Pair Radios wizard: its painter + the panel's page state are in ui.inc.c (pairwiz_paint, g_pwui); the
 * exchange's state is pair_wire.inc.c's (pair_wiz_get, later) — only functions cross. */
#include "pairwiz.h"
static void pairwiz_open(void);
/* Hop View lives in ui_tick.inc.c (it gathers fh_q, a later unit); only functions cross units */
static void hopview_open(void);
static void hopview_paint(void);
static void hopview_step(int d);
static void chanlist_open(void);      /* the Channels list — ui_tick.inc.c (included later) */
static void chanlist_step(int d);
static void chanlist_paint(void);
static void chanlist_use(void);
static void signal_open(void);
static void signal_paint(void);
static void fmradio_open(void);       /* ui_tick.inc.c: tunes the RDA5802N via rda_tune (the console's own) */
static void fmradio_step(int d);
static void fmradio_paint(void);
static void fmradio_close(void);      /* powers the RDA off: broadcast must never outlive its view */
static void fmradio_scan(void);       /* GREEN: scan up to the next station / stop */
static void fmradio_poll(void);       /* 50 ms: tuner status (meter), scan step, call-mute, knob volume */
static int  fmradio_scanning(void);   /* 1 while a scan runs (poll faster) */
static uint8_t g_menu_view;

/* One INFO row's value. buf is the caller's 14-byte scratch, so every string here stays <= 13.
 * Note: the FH row reports two different kinds of fact and labels them as such:
 *     "OFF"    no hop set is configured — a call would not hop at all
 *     "ARMED"  configured, but this radio has not hopped yet (nothing measured)
 *     "RUN n"  n hops have actually happened — the only one of the three that is evidence
 * "ARMED" deliberately does not say ON: saying ON for a thing that has never run can hide a stopped clock behind a
 * schedule that looks perfect. */
/* fwd: bandplan_store.inc.c, same TU, included later — see the INF_PLAN_* cases below. */
static void bp_menu_set(char *out);
static void bp_menu_role(char *out);
static void ts_menu_status(char *out);   /* timesync_wire.inc.c (included later): the Time row */
static void bp_menu_digest(char *out);

static const char *mr_info(const menu_item *it, char *buf)
{
    char *p = buf;
    switch (it->id) {
    case INF_FH_STATE:
#ifndef MR_FAULT_FM_HOPS   /* R-C3: menurenderhost t_info_rows_report_state FAILS (an FM channel reads RUN) */
        if (!fh_shown()) return "OFF";   /* an FM channel does not hop, whatever its Freq Hop flag */
#else
        if (!fh_enabled()) return "OFF";
#endif
        /* "BAND SPLIT" — the plan spans VHF and UHF, so every hop that would cross the divide is refused (rf_hop_fast
         * declines rather than retuning through the wrong filter, front end and PA calibration). Checked before the
         * hop count on purpose: a two-band plan refuses roughly half its hops, so hops>0 and refusals>0 together is
         * the normal cross-band case, not an edge. "ARMED" must not stand in for a state that has been actively
         * refused. The counts are on the console (`dmr2 stat` -> FH band:); the screen carries the fact. */
        if (fh_bandrej())  return "BAND SPLIT";
        if (!fh_hops())    return "ARMED";
        *p++='R'; *p++='U'; *p++='N'; *p++=' '; p = ui_u32(p, fh_hops()); *p = 0;
        return buf;
    case INF_FH_LAST:
        if (!fh_last_khz()) return "-";
        p = ui_khz(p, fh_last_khz()); *p = 0;
        return buf;
    /* the shared band plan. The formatters live in bandplan_store.inc.c, beside the data — this file is included
     * earlier and deliberately does not reach into g_bp/g_ms. */
    case INF_PLAN_SET:    bp_menu_set(buf);    return buf;
    case INF_PLAN_ROLE:   bp_menu_role(buf);   return buf;
    case INF_TS_STATE:    ts_menu_status(buf); return buf;   /* the same line `rtc sync` prints */
    case INF_PLAN_DIGEST: bp_menu_digest(buf); return buf;
    case INF_PB_COUNT:                                   /* "3 - 2 HERE" known, and here right now */
        /* the capacity is deliberately not shown. AESFH_PB_MAX lives in crypto-core/control.h, which
         * menurenderhost.c does not include, and a roster nowhere near full does not make "/32" worth a
         * second forward declaration. */
        p = ui_u32(p, pb_count());
        *p++=' '; *p++='-'; *p++=' ';
        p = ui_u32(p, pb_present()); *p++=' '; *p++='H'; *p++='E'; *p++='R'; *p++='E'; *p = 0;
        return buf;
    case INF_PB_RECENT: {
        const char *n = pb_recent_name();
        return n ? n : "-";
    }

    /* Not read from anywhere — AES-256 is the only cipher this firmware has, so the honest thing is
     * to name it. If a second one ever exists this becomes a read, not a second constant. */
    case INF_ENC_TYPE: return "AES-256";
    case INF_TIME_NOW: {
        /* Says "NOT SET" rather than 00:00:00: a stopped RTC must not hide behind a plausible-looking time. UTC,
         * per the rule (R-M6) — the radio converts once at display and there is no local zone anywhere. */
        uint32_t t;
        if (!rtc_running()) return "NOT SET";
        t = rtc_read() % 86400u;
        p = mr_2d(p, t / 3600u);       *p++ = ':';
        p = mr_2d(p, (t / 60u) % 60u); *p++ = ':';
        p = mr_2d(p, t % 60u);         *p = 0;
        return buf;
    }
    default:
        /* About rows are answered by about.inc.c — see the note on about_info. */
        if (it->id >= INF_AB_BUILD && it->id < INF__END) return about_info(it->id, buf);
        return "";
    }
}

static const char *mr_value(const menu_item *it, uint32_t v, char *buf)
{
    const char *lbl;
    char *p;
    /* A submenu with a summary id shows it; the chevron is drawn separately by the paint loop so
     * the affordance survives. Without an id it is just the chevron, as before. */
    if (it->type == MI_SUBMENU) return it->id ? mr_info(it, buf) : ">";
    if (it->type == MI_INFO)    return mr_info(it, buf);
    /* the Channel row names the channel in use, e.g. "14 BFH UHF" (the list it opens is where it changes) */
    if (it->type == MI_ACTION)  { if (it->id == ACT_CHAN_LIST) { menu_get_text(TXT_CHAN_LABEL, buf, 16u); return buf; }
                                  if (it->id == ACT_PLAN_PUSH && plan_menu_unsent()) return "Not sent";   /* #111: a draft waits */
                                  return ""; }
    /* A text row shows its text: the paint loop only fetches a value for BOOL/ENUM/U32, so a text item arrives here
     * as v = 0 and would print as a number. The name comes from the same getter the editor seeds from
     * (menu_get_text), clipped to the row. */
    if (it->type == MI_TEXT)    { menu_get_text(it->id, buf, 14u); return buf[0] ? buf : "-"; }
    lbl = menu_value_label(it, v);
    if (lbl) return lbl;
    /* frequencies print as the main screen does (440.000); the Range row reads "2 of 3" */
    if ((it->id == SET_FREQ || it->id == SET_TX_FREQ || it->id == SET_PLAN_BASE) && v >= 1000u) { p = ui_khz(buf, v); *p = 0; return buf; }
    if (it->id == SET_PLAN_SEL) { p = ui_u32(buf, v); p[0] = ' '; p[1] = 'o'; p[2] = 'f'; p[3] = ' '; p = ui_u32(p + 4, plan_menu_count()); *p = 0; return buf; }
    if (it->id == SET_TX_TONE || it->id == SET_RX_TONE) return sa_label(buf, sa_valid(v));   /* 67.0 / D023N / Off */
    p = ui_u32(buf, v); *p = 0;
    return buf;
}

/* Greedy word-wrap of one help string into `rows` rows starting at `row`, dim, one column in.
 * Breaks on a SPACE when a line overflows; a word longer than the line is hard-split rather than
 * dropped, because silently losing text is worse than an ugly break. Anything past the last row is
 * not shown — the pane is a hint, never the only place a fact lives. */
/* Returns 1 when the whole string was shown: menurenderhost t_help_fits holds every row's help to it. `draw` 0 =
 * measure only: does `s` fit `rows` rows? (one wrap rule for the pane, the card and the test) */
/* One line of the wrap into b (UI_COLS bytes): what is left after it. The record (mr_help_ex) and the smoothed card
 * (mr_aa_card) both walk the help with this, so the glass and the text of record break the same words. */
static const char *mr_wrap_line(const char *s, char *b)
{
    unsigned n = 0, brk = 0, i;
    while (s[n] && n < UI_COLS - 2u) { if (s[n] == ' ') brk = n; n++; }
    if (s[n] && brk) n = brk;                        /* overflowed mid-word: back up to the space */
    for (i = 0; i < n; i++) b[i] = s[i];
    b[n] = 0;
    s += n;
    while (*s == ' ') s++;
    return s;
}
static int mr_help_ex(const char *s, unsigned row, unsigned rows, int draw)
{
    unsigned end = row + rows;
    while (*s && row < end) {
        char b[UI_COLS];
        s = mr_wrap_line(s, b);
        if (draw) ui_puts(row, 1, b, UI_DIM, UI_BG);
        row++;
    }
    return *s == 0;
}
#define mr_help(s, row, rows) mr_help_ex((s), (row), (rows), 1)
/* the card's help: six lines (record rows 4-9; SMALL lines of 10 px on the glass), the prompt on row 10 */
#define MR_CARD_HELP_ROWS 6u

/* The cards — a page-sized panel in place of the list, for the two things that must not be missed or cut short: the
 * armed confirm of an action that transmits or erases (a one-line prompt in the help pane has no room on a page of
 * 8+ rows), and the `#` help card (help on any page). The confirm's wording is the text of record the bench and
 * menurenderhost read: "PRESS OK AGAIN TO RUN". */
#include "menuknob.h"
static uint8_t  g_mr_help_card;                 /* `#` raised it; any key lowers it */
static uint32_t g_mr_saved_ms, g_mr_saved_seen; /* the "Saved" note: when it last fired, and the save count it has shown */
static uint32_t g_menu_ms;                      /* (a tentative declaration: defined with the integration state below) */
#define MR_SAVED_MS 1500u
static uint32_t g_setap_autosaves;              /* settings_apply.inc.c's store-on-change count (a tentative declaration: the
                                                 * TU defines it later; a host without the apply layer gets this one) */
#define MR_CARD_NONE   "Nothing more to say about this row."
#define MR_CARD_PROMPT "PRESS OK AGAIN TO RUN"
static int mr_card(const menu_ui *m)
{
    const menu_item *it = menu_cur_item(m);
    unsigned r;
    if (!m->confirming && !g_mr_help_card) return 0;
    for (r = MR_ITEM_ROW0; r < UI_SK_ROW; r++) ui_row_fill(r, ' ', UI_MID, UI_BG);
    ui_puts(MR_ITEM_ROW0, 1, it->label ? it->label : "", m->confirming ? UI_RED : UI_HI, UI_BG);
    (void)mr_help(it->help ? it->help : MR_CARD_NONE, MR_ITEM_ROW0 + 1u, MR_CARD_HELP_ROWS);
    if (m->confirming) {
        ui_puts(MR_ITEM_ROW0 + MR_CARD_HELP_ROWS + 1u, 1, MR_CARD_PROMPT, UI_RED, UI_BG);
        ui_softkeys("CONFIRM", "", "CANCEL", UI_RED);
    } else ui_softkeys("", "", "BACK", UI_HI);
    return 1;
}

/* The root: nine groups on a 3x3 grid laid out like keys 1-9 (a digit opens its group — menu_digit). This draws the
 * cells: the digit top-left, the caption on the band's last row, and the selected cell's background; the icon
 * between them is pixels (ui_grid_icons, after the flush). The columns are the soft-key zones, so the grid also lines
 * up with the three keys under the glass. */
static void mr_root(const menu_ui *m)
{
    const menu_page *pg = menu_cur_page(m);
    unsigned sel = m->st[0].sel, i, r, c;
    ui_row_fill(MR_TITLE_ROW, ' ', UI_WHT, UI_HDR);
    ui_puts(MR_TITLE_ROW, 1, pg->title, UI_WHT, UI_HDR);
    if (sel < pg->n && pg->items[sel].type == MI_SUBMENU)          /* the selected group's full name */
        ui_puts_r(MR_TITLE_ROW, 1, MR_VAL_END + 1u, MENU_TREE[pg->items[sel].sub].title, UI_WHT, UI_HDR);
    for (r = MR_ITEM_ROW0; r < UI_SK_ROW; r++) ui_row_fill(r, ' ', UI_MID, UI_BG);
    for (i = 0; i < pg->n && i < 9u; i++) {
        unsigned c0 = UI_SK_ZONE_C0(i % 3u), w = UI_SK_ZONE_W(i % 3u);
        unsigned r0 = UI_GRID_ROW0 + (i / 3u) * UI_GRID_BAND;
        uint8_t bg = (i == sel) ? UI_HDR : UI_BG;
        for (r = r0; r < r0 + UI_GRID_BAND; r++) for (c = c0; c < c0 + w; c++) ui_cell_set(r, c, ' ', UI_MID, bg);
        ui_cell_set(r0, c0, (char)('1' + i), i == sel ? UI_MID : UI_DIM, bg);
        ui_sk_zone_bg(r0 + UI_GRID_BAND - 1u, c0, w, pg->items[i].label, i == sel ? UI_HI : UI_MID, bg);
    }
    ui_softkeys("OPEN", "^ V", "EXIT", UI_HI);     /* RED at the root closes the menu */
}

/* ═══ The page, built once ═══════════════════════════════════════════════════════════════════════
 * A page's title, rows and soft keys are each computed by one builder below, and both renderers read them: the text
 * of record (menu_render, cells — what menurenderhost, `display text` and the bench read) and the smoothed painter
 * (mr_aa_page, the glass). A second copy of "what this row says" would be two answers, one of them unmeasured (P1). */
typedef struct { const char *label; const char *val; uint8_t sel, ed, live, sub, info, chan; } mr_row;
/* the pages that ARE the channel in use (the Channel page and its Hop Plan): their title carries the channel's badge */
static int mr_page_is_chan(const menu_ui *m) { unsigned p = m->st[m->sp-1].page; return p == PG_CHANNEL || p == PG_PLAN; }
/* a row whose home is the Channel page edits the channel in use — on Quick (a page of links) it gets the teal stripe */
static int mr_row_is_chan(const menu_item *it) { const menu_page *c = &MENU_TREE[PG_CHANNEL]; return it >= c->items && it < c->items + c->n; }
static void mr_row_of(const menu_ui *m, const menu_page *pg, unsigned idx, mr_row *o, char *buf)
{
    const menu_item *it = mi_res(&pg->items[idx]);   /* a link draws its home row */
    const int sel = (idx == m->st[m->sp-1].sel), ed = sel && m->editing;
    const uint32_t v = ed ? m->edit_val
                          : ((it->type == MI_BOOL || it->type == MI_ENUM || it->type == MI_U32) ? menu_get(menu_row_id(it)) : 0u);
    o->label = it->label; o->sel = (uint8_t)sel; o->ed = (uint8_t)ed;
    o->live = (uint8_t)(menu_row_sel(pg, idx) || it->type == MI_INFO);   /* MASTER ONLY rows dim */
    o->sub = (uint8_t)(it->type != MI_SUBMENU ? 0u : it->id ? 2u : 1u);   /* 2 = summary + chevron, 1 = chevron */
    o->info = (uint8_t)(it->type == MI_INFO);
    o->chan = (uint8_t)(m->st[m->sp-1].page == PG_QUICK && mr_row_is_chan(it));
    /* while typing, show what is typed: the tail of the scratch, cursor last */
    if (ed && m->editing == 2 && it->type == MI_TEXT) {
        unsigned L = m->txt.len, k = L > 11u ? L - 11u : 0u, n = 0;
        while (k < L) buf[n++] = m->txt.buf[k++];
        buf[n++] = '_'; buf[n] = 0; o->val = buf;
    } else if (!o->live) { const char *d = MENU_PLAN_DEAD(it->id); o->val = d ? d : "-"; }   /* MASTER ONLY / - */
    else if (ed && (it->id == SET_FREQ || it->id == SET_TX_FREQ || it->id == SET_PLAN_BASE)) { char *q = ui_u32(buf, v); *q = 0; o->val = buf; }
    else o->val = mr_value(it, v, buf);
}
/* the title: a per-channel page carries the channel's number (the badge) and the Channel page its name; the right
 * shows "Saved" for a moment after store-on-change wrote an edit, else where the cursor is ("3/9", among the shown
 * rows) */
typedef struct { char num[4]; const char *name; char right[12]; char crumb[28]; uint8_t fm, chan; } mr_title;
static void mr_title_of(const menu_ui *m, mr_title *t)
{
    const menu_page *pg = menu_cur_page(m);
    t->num[0] = 0; t->name = pg->title; t->fm = (uint8_t)(menu_mode_now() == MR_FM); t->chan = 0;
    if (m->sp == 1u) {                       /* the root: "Menu", and the selected group at the right */
        const unsigned sel = m->st[0].sel; const char *g = sel < pg->n ? pg->items[sel].label : ""; unsigned i = 0;
        while (g[i] && i < sizeof t->right - 1u) { t->right[i] = g[i]; i++; }
        t->right[i] = 0; return;
    }
    if (mr_page_is_chan(m)) {
        t->chan = 1;
        int n = chan_cur_no(); char *q = n > 0 ? ui_u32(t->num, (uint32_t)n) : t->num; *q = 0;
        if (!t->num[0]) { t->num[0] = '-'; t->num[1] = '-'; t->num[2] = 0; }
        if (m->st[m->sp-1].page == PG_CHANNEL) t->name = chan_cur_name();
    }
    else if (m->sp > 2u) {                       /* breadcrumb: two levels down, the parent says what BACK returns to */
        const char *par = MENU_TREE[m->st[m->sp-2].page].title; unsigned i = 0, k = 0;
        while (par[k] && i < sizeof t->crumb - 2u) t->crumb[i++] = par[k++];
        t->crumb[i++] = '>'; k = 0;
        while (pg->title[k] && i < sizeof t->crumb - 1u) t->crumb[i++] = pg->title[k++];
        t->crumb[i] = 0; t->name = t->crumb;
    }
    if (g_mr_saved_ms && g_menu_ms - g_mr_saved_ms < MR_SAVED_MS) { const char *v = "Saved"; unsigned i = 0; while ((t->right[i] = v[i]) != 0) i++; }
    else { char *q = ui_u32(t->right, (uint32_t)mv_pos(pg, m->st[m->sp-1].sel) + 1u); *q++ = '/'; q = ui_u32(q, (uint32_t)mv_n(pg)); *q = 0; }
}
/* the soft keys: what each key does right now (while armed, any other key cancels, so RED says CANCEL and GREEN is
 * red because it fires a transmitter); the centre adds "#?" when the selected row has help */
typedef struct { const char *l, *c, *r; uint8_t red; } mr_keys;
static void mr_keys_of(const menu_ui *m, mr_keys *k)
{
    if (m->sp == 1u) { k->l = "OPEN"; k->c = "^ V"; k->r = "EXIT"; k->red = 0; return; }   /* RED at the root closes the menu */
    const menu_item *it = menu_cur_item(m);
    const int help = !m->editing && !m->confirming && !g_mr_help_card && it->help;
    k->c = help ? "^ V #?" : "^ V"; k->r = "BACK"; k->red = 0;
    if (m->confirming || g_mr_help_card) {
        if (m->confirming) { k->l = "CONFIRM"; k->c = ""; k->r = "CANCEL"; k->red = 1; }
        else               { k->l = ""; k->c = ""; k->r = "BACK"; }
    }
    else if (m->editing)            { k->l = "SAVE"; k->r = "CANCEL"; }
    else if (it->type == MI_SUBMENU)  k->l = "OPEN";
    else if (it->type == MI_ACTION)   k->l = it->confirm ? "ARM" : it->id == ACT_CHAN_LIST ? "OPEN" : "RUN";
    else if (it->type == MI_INFO || !menu_row_live(it)) k->l = "";
    else                              k->l = "EDIT";
}

/* Fill the cell grid for the current menu state. Caller flushes. Safe to call when closed: it
 * writes nothing, so a closed menu leaves whatever the main screen put there. */
static void menu_render(const menu_ui *m)
{
    const menu_page *pg;
    char buf[17];   /* the Channel row's "64 " + a 12-character name + NUL = 16 */
    unsigned i, r;
    uint8_t fg_l, fg_v;

    if (!menu_is_open(m)) return;
    pg = menu_cur_page(m);
    if (m->sp == 1u) { mr_root(m); return; }

    /* ── the title, the rows and the soft keys, each from its one builder (mr_title_of / mr_row_of / mr_keys_of) */
    {
        mr_title t; mr_title_of(m, &t);
        ui_row_fill(MR_TITLE_ROW, ' ', UI_WHT, UI_BG);
        { unsigned c = 0;
          if (t.num[0]) { ui_puts(MR_TITLE_ROW, 0, t.num, UI_WHT, UI_BG); while (t.num[c]) c++; c++; }
          ui_puts(MR_TITLE_ROW, c, t.name, UI_WHT, UI_BG); }
        ui_puts_r(MR_TITLE_ROW, 0, UI_COLS, t.right, UI_MID, UI_BG);
    }
    for (r = MR_ITEM_ROW0; r < UI_SK_ROW; r++) ui_row_fill(r, ' ', UI_MID, UI_BG);

    /* A card in place of the list: the armed confirm (a one-line prompt in the help pane has no room on a page of 8+
     * rows) and the `#` help card. */
    if (!mr_card(m)) {
        /* ── items: the shown rows (the other mode's are hidden), from the window's top */
        unsigned idx = mv_item(pg, m->st[m->sp-1].top);
        for (i = 0; i < MENU_ROWS; i++, idx++) {
            while (idx < pg->n && !menu_row_shown(&pg->items[idx])) idx++;
            if (idx >= pg->n) break;                       /* past the end: blank rows */
            mr_row w; mr_row_of(m, pg, idx, &w, buf);
            r = MR_ITEM_ROW0 + i;
            fg_l = w.sel ? UI_HI : UI_DIM;
            fg_v = w.ed  ? UI_AMB : (w.sel ? UI_HI : UI_MID);
            if (!w.live) { fg_l = UI_DIM; fg_v = UI_DIM; }
            ui_puts(r, 0, w.sel ? ">" : " ", fg_l, UI_BG);
            ui_puts(r, 1, w.label, fg_l, UI_BG);
            if (w.sub == 2u) {                         /* summary, a space, then the chevron at col 25 */
                ui_puts_r(r, 1, MR_VAL_END - 1u, w.val, fg_v, UI_BG);
                ui_puts(r, MR_VAL_END, ">", fg_l, UI_BG);
            } else if (w.ed) {                         /* brackets say "not committed yet" */
                char b2[16]; unsigned n = 0;
                b2[n++] = '[';
                while (w.val[n-1u] && n < sizeof b2 - 2u) { b2[n] = w.val[n-1u]; n++; }
                b2[n++] = ']'; b2[n] = 0;
                ui_puts_r(r, 1, MR_VAL_END + 1u, b2, fg_v, UI_BG);
            } else ui_puts_r(r, 1, MR_VAL_END + 1u, w.val, fg_v, UI_BG);
        }
        /* there is no help pane under the list: six BIG rows fill the list area, so help is the `#` card, and the
         * soft keys say "#?" when the selected row has some (mr_keys_of). */
    }
    { mr_keys k; mr_keys_of(m, &k); ui_softkeys(k.l, k.c, k.r, k.red ? UI_RED : UI_HI); }
}

/* ═══ Integration: keypad -> engine -> screen ══════════════════════════════════════════════════
 * Everything above this line is pure and host-tested; everything below touches the live UI and the live keypad, and
 * is the part a radio has to qualify.
 *
 * The menu is additive: it intercepts keys only while it is open. Closed, UP/DOWN still step the channel and every
 * other key behaves as it always did — the only binding it adds is GREEN, which opens it.
 *
 * And it cannot trap the user. Three ways out: RED backs out a page at a time and closes at the root, the 15 s
 * inactivity timeout closes it on its own, and the console is untouched. */

static menu_ui  g_menu;
static int ui_menu_open(void){ return menu_is_open(&g_menu); }   /* SETAP_MENU_OPEN: a view is the open menu's */
static uint32_t g_menu_ms;        /* ms since boot — real ms (advanced by the wall clock in menu_tick_1ms) */
static uint32_t g_menu_prev;      /* g_menu_ms before this tick's advance (MR_EVERY's crossing test) */
static uint32_t g_menu_wall;      /* the wall clock at the last advance */
/* The one clock the tick advances by: the firmware's uptime ms (kernel.inc.c); a host test has none and keeps the
 * old one-per-call so its timing arithmetic still reads as milliseconds. */
#if defined(MON_UNIT_IO)
#define MENU_WALL_MS() (g_boot_ms)
#else
static uint32_t g_menu_host_step = 1u;    /* host only: wall ms per tick (menurenderhost t_wall_clock sets it) */
#define MENU_WALL_MS() (g_menu_wall + g_menu_host_step)
#endif
/* "a multiple of `per` ms was crossed this tick" — what `g_menu_ms % per == 0` meant while every tick was 1 ms */
#define MR_EVERY(per) ((g_menu_ms / (per)) != (g_menu_prev / (per)))
static uint8_t  g_menu_ready;
static uint32_t g_menu_opens, g_menu_keys;

/* settings_store.inc.c is included later in the amalgamation; a forward-declared function is the
 * only way to reach it from here (a static cannot be extern-ed). */
static void settings_sync_from_radio(void);

static void menu_lazy_init(void)
{
    if (g_menu_ready) return;
    /* settings_init() zeroes the shadow and lifts MI_U32 entries to their tree floor, so it must then be seeded from
     * the radio: otherwise the menu displays defaults rather than actual state — and menu.inc.c seeds the editor from
     * that, so opening TX Power on a radio running High would start at the default and a confirming keypress would
     * silently change it. */
    menu_init(&g_menu); settings_init(); settings_sync_from_radio();
    g_menu_ready = 1;
}

#ifdef MON_UNIT_UIAA
/* ═══ The smoothed page — the glass, from the same builders as the record ══════════════════════════════
 * Anatomy (the main screen's own bands):
 *   y  0-15  the status bar (ui_statusbar, unchanged)
 *   y 16-30  the title: home_title_row — the main screen's channel row on a per-channel page (badge, name), the page name on a
 *            radio-wide one; at the right "3/9" or "Saved"
 *   y 31-114 six rows of 14 px: label BIG at x 6, value BIG right-aligned to x 150, a submenu's chevron at 151-155; the selected
 *            row on a rounded dark-green panel; a Quick row that edits the channel has a 2 px teal stripe; x 156-159 the scroll bar
 *   y 115    the rule;  y 116-127 the soft keys (SMALL; the up/down arrows a sprite, "#?" when the row has help)
 * Every box carries a signature (g_mr_sig): a box whose content has not changed writes nothing to the panel, so an
 * idle menu costs no panel time. With no font tables (a wiped window) lcd_aa_box draws the same boxes in 5x7. */
#define MR_Y_ROW0   31u
#define MR_H_ROW    14u
#define MR_B_ROW    11          /* a row's baseline in its box: BIG caps rise 10 px above it, descenders 3 below */
#define MR_VAL_X1   150
#define MR_SEL_BG   HC_RXBG
enum { MRS_TITLE = 0, MRS_ROW0, MRS_BAR = MRS_ROW0 + MENU_ROWS, MRS_SK, MRS_CARD, MRS_GRID0, MRS_N = MRS_GRID0 + 9 };
static uint32_t g_mr_sig[MRS_N];
static uint8_t  g_mr_mode;      /* what the glass holds since the last claim: 0 nothing, 1 the root's cells, 2 a smoothed page */
static uint8_t  g_mr_ban;       /* a WARN/ERR banner (cells) was over the page on the last paint */
static uint8_t  g_mr_root_last = 0xFFu;   /* the last paint was the root (1) or a page (0): the boxes differ, so a change redraws all */
static uint32_t g_mr_aa_boxes;  /* boxes actually drawn (`display text` menu-boxes=): idle = no change */
static void mr_aa_forget(void) { for (unsigned i = 0; i < MRS_N; i++) g_mr_sig[i] = 0; }

/* the record is already on the glass: rows 2-15 written by menu_render are marked painted, so no 5x7 flush draws over the boxes */
static void mr_rec_commit(void)
{
    for (unsigned r = MR_TITLE_ROW; r < UI_ROWS; r++) {
        for (unsigned c = 0; c < UI_COLS; c++) g_ui_have[r][c] = g_ui_want[r][c];
        g_ui_dirty[r] = 0;
    }
}

/* The face a value is drawn in: BIG when it leaves MR_GAP px after the label, else SMALL — a peer's name, a master's
 * term, the channel label ("64 " + a 12-character name), and stock's own long option names (Side Keys' "Digi
 * Encrypt" / "Radio Check", which the console and settingshost hold equal to KF_NAME). uirender's row-fit check holds
 * every label/option pair to fit one way or the other (mr_row_fits): no row clips. */
#define MR_GAP 10
static uint8_t mr_val_face(const uint8_t *fb, unsigned wl, const char *v)
{
    return (6 + (int)wl + MR_GAP + (int)lcd_aa_width(fb, FB_BIG, v, 0) <= MR_VAL_X1) ? FB_BIG : FB_SMALL;
}
/* (mr_row_fits — the rule uirender's row-fit check applies — lives in uirender.c, its one caller) */
UI_NOINLINE static void mr_aa_row(const uint8_t *fb, unsigned slot, const mr_row *w)
{
    const uint16_t y = (uint16_t)(MR_Y_ROW0 + slot * MR_H_ROW);
    hrow h; hr_init(&h, fb, 6);
    if (w) {
        const uint16_t fl = !w->live ? HC_DIM : w->sel ? HC_WHT : w->info ? HC_DIM : HC_MID;
        const uint16_t fv = !w->live ? HC_DIM : w->ed ? HC_AMB : (w->info && !w->sel) ? HC_MID : HC_HI;
        char b2[20];
        const unsigned wl = hr_add(&h, FB_BIG, 0, fl, w->label ? w->label : "");
        if (w->sub == 1u) hr_add_r(&h, FB_SMALL, 0, fl, ">", MR_VAL_X1 + 5);
        else {
            const char *v = w->val;
            if (w->ed) { unsigned n = 0; b2[n++] = '['; while (*v && n < sizeof b2 - 2u) b2[n++] = *v++; b2[n++] = ']'; b2[n] = 0; v = b2; }
            hr_add_r(&h, mr_val_face(fb, wl, v), 0, fv, v, MR_VAL_X1);
            if (w->sub == 2u) hr_add_r(&h, FB_SMALL, 0, fl, ">", MR_VAL_X1 + 5);
        }
    }
    const uint32_t sig = hr_sig(&h, h_mix(0x3E20u + slot, w ? ((uint32_t)w->sel | ((uint32_t)w->chan << 1)) : 0xFFu));
    if (sig == g_mr_sig[MRS_ROW0 + slot]) return;
    g_mr_sig[MRS_ROW0 + slot] = sig; g_mr_sig[MRS_BAR] = 0; g_mr_aa_boxes++;   /* a row box spans the bar's x: redraw the bar too */
    static const lcd_panel pn = { 2, 0, 152, 14, MR_SEL_BG, 3 };
    hr_draw(&h, y, MR_H_ROW, MR_B_ROW, HC_BG, (w && w->sel) ? &pn : 0);
    if (w && w->chan) lcd_fill_rect(0, (uint16_t)(y + 2u), 2, 10, HC_TEAL);   /* a Quick row that edits the channel in use */
}

UI_NOINLINE static void mr_aa_bar(const menu_ui *m, const menu_page *pg, int card)
{
    const unsigned n = mv_n(pg), top = m->st[m->sp-1].top;
    const uint32_t sig = h_mix(h_mix(0xBA2u, card ? 0u : n), card ? 0u : top);
    if (sig == g_mr_sig[MRS_BAR]) return;
    g_mr_sig[MRS_BAR] = sig; g_mr_aa_boxes++;
    const uint16_t H = (uint16_t)(MENU_ROWS * MR_H_ROW);
    lcd_fill_rect(156, MR_Y_ROW0, 4, H, HC_BG);
    if (card || n <= MENU_ROWS) return;                       /* everything fits: no bar */
    const uint16_t th = (uint16_t)((H * MENU_ROWS) / n < 6u ? 6u : (H * MENU_ROWS) / n);
    const uint16_t ty = (uint16_t)(MR_Y_ROW0 + ((H - th) * top) / (n - MENU_ROWS));
    lcd_fill_rect(157, MR_Y_ROW0, 2, H, HC_RULE);
    lcd_fill_rect(157, ty, 2, th, HC_MID);
}

UI_NOINLINE static void mr_aa_card(const uint8_t *fb, const menu_ui *m)
{
    const menu_item *it = menu_cur_item(m);
    const char *s = it->help ? it->help : MR_CARD_NONE;
    hrow l; hr_init(&l, fb, 6); hr_add(&l, FB_BIG, 0, m->confirming ? HC_RED : HC_HI, it->label ? it->label : "");
    uint32_t sig = hr_sig(&l, h_mix(0xCA2Du, (uint32_t)m->confirming));
    sig = h_str(sig, s);
    if (sig == g_mr_sig[MRS_CARD]) return;
    g_mr_sig[MRS_CARD] = sig; g_mr_aa_boxes++;
    for (unsigned i = 0; i < MENU_ROWS; i++) g_mr_sig[MRS_ROW0 + i] = 0;     /* the list repaints when the card goes */
    lcd_aa_box(fb, 0, MR_Y_ROW0, 156, MR_H_ROW, MR_B_ROW, HC_BG, 0, l.r, l.n);
    uint16_t y = (uint16_t)(MR_Y_ROW0 + MR_H_ROW);
    for (unsigned k = 0; k < MR_CARD_HELP_ROWS; k++, y = (uint16_t)(y + 10u)) {
        char b[UI_COLS]; hrow h; hr_init(&h, fb, 6);
        if (*s) { s = mr_wrap_line(s, b); hr_add(&h, FB_SMALL, 0, HC_MID, b); }
        lcd_aa_box(fb, 0, y, 156, 10, 8, HC_BG, 0, h.r, h.n);
    }
    hrow pr; hr_init(&pr, fb, 6); if (m->confirming) hr_add(&pr, FB_SMALL, 0, HC_RED, MR_CARD_PROMPT);
    lcd_aa_box(fb, 0, y, 156, (uint16_t)(MR_Y_ROW0 + MENU_ROWS * MR_H_ROW - y), 10, HC_BG, 0, pr.r, pr.n);
}

UI_NOINLINE static void mr_aa_keys(const uint8_t *fb, const menu_ui *m)
{
    mr_keys k; mr_keys_of(m, &k);
    const int arrows = k.c && k.c[0], help = arrows && k.c[1] && k.c[2] && k.c[3];   /* "^ V #?" */
    hrow h; hr_init(&h, fb, 0);
    const unsigned wl = lcd_aa_width(fb, FB_SMALL, k.l, 0), wr = lcd_aa_width(fb, FB_SMALL, k.r, 0);
    h.x = 27 - (int)(wl / 2u); hr_add(&h, FB_SMALL, 0, k.red ? HC_RED : HC_MID, k.l);
    if (help) { h.x = 85; hr_add(&h, FB_SMALL, 0, HC_DIM, "#?"); }
    h.x = 129 - (int)(wr / 2u); hr_add(&h, FB_SMALL, 0, HC_MID, k.r);
    const uint32_t sig = hr_sig(&h, h_mix(0x5C3u, (uint32_t)arrows));
    if (sig == g_mr_sig[MRS_SK]) return;
    g_mr_sig[MRS_SK] = sig; g_mr_aa_boxes++;
    lcd_fill_rect(0, HY_SKR, LCD_W, 1, HC_RULE);
    lcd_aa_box(fb, 0, HY_SK, LCD_W, HH_SK, 9, HC_BG, 0, h.r, h.n);
    if (arrows) lcd_sprite(76, HY_SK, SPR_UPDN.w, SPR_UPDN.h, SPR_UPDN.r, HC_MID, HC_BG);
}

/* The root: nine groups on a 3x3 grid laid out like keys 1-9, each column over its soft key — the group's icon over
 * "1 Quick" (digit dim, name bright); the selected cell on the rounded panel. Three bands of 28 px fill y 31-114. */
UI_NOINLINE static void mr_aa_root(const uint8_t *fb, const menu_ui *m)
{
    const menu_page *pg = menu_cur_page(m);
    const unsigned sel = m->st[0].sel;
    for (unsigned i = 0; i < 9u; i++) {
        const unsigned z = i % 3u;
        const uint16_t x0 = (uint16_t)(UI_SK_ZONE_C0(z) * UI_CW), w = (uint16_t)(UI_SK_ZONE_W(z) * UI_CW);
        const uint16_t y0 = (uint16_t)(MR_Y_ROW0 + (i / 3u) * 28u);
        const int s = (i == sel), have = i < pg->n;
        char d[2] = { (char)('1' + i), 0 };
        const char *cap = have ? pg->items[i].label : "";
        hrow t, c; hr_init(&t, fb, 4); hr_init(&c, fb, 0);
        if (have) {                              /* the digit in the corner (the key that opens it), the name centred under the icon */
            const unsigned wc = lcd_aa_width(fb, FB_SMALL, cap, 0);
            hr_add(&t, FB_SMALL, 0, s ? HC_HI : HC_DIM, d);
            c.x = (int)w > (int)wc ? (int)((w - wc) / 2u) : 0; hr_add(&c, FB_SMALL, 0, s ? HC_WHT : HC_MID, cap);
        }
        const uint32_t sig = hr_sig(&c, hr_sig(&t, h_mix(0x6A1Du + i, (uint32_t)s)));
        if (sig == g_mr_sig[MRS_GRID0 + i]) continue;
        g_mr_sig[MRS_GRID0 + i] = sig; g_mr_aa_boxes++;
        /* one rounded panel over two boxes: the top box holds its top corners, the bottom box its bottom ones */
        const lcd_panel pt = { 1, 1, (uint16_t)(w - 2u), 40, MR_SEL_BG, 4 }, pb = { 1, -17, (uint16_t)(w - 2u), 26, MR_SEL_BG, 4 };
        lcd_aa_box(fb, x0, y0, w, 18u, 9, HC_BG, s ? &pt : 0, t.r, t.n);
        lcd_aa_box(fb, x0, (uint16_t)(y0 + 18u), w, 10u, 8, HC_BG, s ? &pb : 0, c.r, c.n);
        if (have && i < sizeof g_ui_group_icons / sizeof g_ui_group_icons[0]) {
            const ui_sprite *sp = g_ui_group_icons[i].s;
            lcd_sprite((uint16_t)(x0 + (w - sp->w) / 2u), (uint16_t)(y0 + 2u), sp->w, sp->h, sp->r, s ? HC_HI : HC_MID, s ? MR_SEL_BG : HC_BG);
        }
    }
}

/* the whole page onto the glass (menu_render has written its record) */
static void mr_aa_page(const menu_ui *m)
{
    const uint8_t *fb = font_blob();
    const menu_page *pg = menu_cur_page(m);
    mr_title t; mr_title_of(m, &t);
    const int fmc = t.fm && t.chan;          /* FM blue on the channel's own pages only: a radio-wide page is no channel's */
    const int saved = t.right[0] == 'S' && t.right[1] == 'a';
    home_title_row(fb, t.num[0] ? t.num : 0, t.name, t.right, fmc ? HC_BADGEFM : HC_BADGE, fmc ? HC_CHIPFM : HC_CHIP,
                   saved ? HC_HI : HC_MID, 1, &g_mr_sig[MRS_TITLE]);
    if (g_mr_root_last != (uint8_t)(m->sp == 1u)) {   /* the root's cells and a page's rows are different boxes: redraw them all */
        for (unsigned i = MRS_ROW0; i < MRS_N; i++) g_mr_sig[i] = 0;
        g_mr_root_last = (uint8_t)(m->sp == 1u);
    }
    if (m->sp == 1u) { mr_aa_root(fb, m); mr_aa_bar(m, pg, 1); mr_aa_keys(fb, m); return; }
    const int card = m->confirming || g_mr_help_card;
    if (card) mr_aa_card(fb, m);
    else {
        char buf[17];
        unsigned idx = mv_item(pg, m->st[m->sp-1].top);
        g_mr_sig[MRS_CARD] = 0;
        for (unsigned i = 0; i < MENU_ROWS; i++, idx++) {
            while (idx < pg->n && !menu_row_shown(&pg->items[idx])) idx++;
            if (idx >= pg->n) { mr_aa_row(fb, i, 0); continue; }
            mr_row w; mr_row_of(m, pg, idx, &w, buf); mr_aa_row(fb, i, &w);
        }
    }
    mr_aa_bar(m, pg, card);
    mr_aa_keys(fb, m);
}
#endif /* MON_UNIT_UIAA */

/* the selection the root's icons were last drawn for; 0xFF = draw them on the next root frame */
static uint8_t g_mr_grid_drawn = 0xFFu;
/* Take the panel for the tree: everything but the status bar's rows, which ui_tick keeps current. */
static void mr_claim(void) { ui_menu_claim(); g_mr_grid_drawn = 0xFFu;
#ifdef MON_UNIT_UIAA
    mr_aa_forget(); g_mr_mode = 0u; g_mr_ban = 0u; g_mr_root_last = 0xFFu;   /* the cleared glass holds no box */
#endif
}

static uint8_t g_mr_view_drawn = 0xFFu;   /* the view the last paint drew */
/* another thread (the console's Radio Check) asks for the view to be redrawn: the panel thread does it next tick */
static void menu_view_repaint(void) { g_mr_view_drawn = 0xFFu; }
static void menu_paint_now(void)
{
    if (!ui_panel_mine()) { g_ui_offthread++; return; }   /* only the panel thread paints (ui_panel_mine) */
    g_mr_view_drawn = (uint8_t)g_menu_view;
    /* A view owns the panel while it is up: it writes raw pixels, so the cell grid must not be flushed over the top of
     * it. ui_foreign() (called by both painters) is what makes the tree repaint in full when the view is dismissed. */
    if (g_menu_view != MV_TREE) {
        if (g_menu_view == MV_LOGO) about_paint_logo();
        else if (g_menu_view == MV_FAULTLOG) about_paint_faultlog();
        else if (g_menu_view == MV_RADIOCHECK) rc_paint();
        else if (g_menu_view == MV_HOPVIEW) hopview_paint();
        else if (g_menu_view == MV_SIGNAL)  signal_paint();
        else if (g_menu_view == MV_FMRADIO) fmradio_paint();
        else if (g_menu_view == MV_PAIR)    pairwiz_paint(1);
        else if (g_menu_view == MV_CHANLIST) chanlist_paint();
        else about_paint_bootlog();
        return;
    }
    /* Back from a full-screen view (or anything else that painted behind the grid's back): the shadow still believes
     * the tree's cells are on the glass, so claim the panel again or they never repaint. ui_foreign() is set by every
     * such painter. */
    if (ui_take_foreign()) mr_claim();
#ifdef MON_UNIT_UIAA
    /* The menu is smoothed — the root's grid and every page; full-screen views (About's logo, Hop View, ...) keep
     * their own painters and come back through ui_foreign -> mr_claim. */
    {   /* the root is smoothed too (its grid of icons + captions, mr_aa_root) */
        if (g_mr_mode != 2u) { mr_claim(); g_mr_mode = 2u; }
        menu_render(&g_menu);                 /* the text of record */
        mr_rec_commit();                      /* ... which the boxes below put on the glass: no 5x7 flush over them */
        mr_aa_page(&g_menu);
        {   /* a WARN/ERR notice shows in the menu too (cells over the rows; rows redrawn when it goes) */
            int ban = ui_banner_overlay();
            if (ban) ui_flush(); else if (g_mr_ban) mr_aa_forget();
            g_mr_ban = (uint8_t)ban;
        }
        ui_menu_bar_again();
        return;
    }
#endif
    if (g_menu.sp != 1u && g_mr_grid_drawn != 0xFFu) { ui_grid_erase(); g_mr_grid_drawn = 0xFFu; }   /* left the root */
    menu_render(&g_menu); (void)ui_banner_overlay(); ui_flush();   /* a notice is seen in the menu too */
    /* Pixels go on last (the flush repaints any changed cell, including the blank ones an icon sits on).
     * A selection change repaints the old and new cells' backgrounds, so the icons follow it. */
    if (g_menu.sp == 1u) {
        uint8_t s = g_menu.st[0].sel;
        if (s != g_mr_grid_drawn) { ui_grid_icons(s); g_mr_grid_drawn = s; }
    }
    ui_menu_bar_again();
}

/* Taking the screen: everything but rows 0-1 (the status bar stays). */
/* Re-seed on every open, not just the first: `sql`/`bl`/`vol` on the console move the radio
 * behind the menu's back, and a stale shadow is what the editor would start from. */
static void menu_screen_enter(void)
{ settings_sync_from_radio(); (void)ui_take_foreign(); mr_claim(); menu_paint_now(); g_menu_opens++; }
/* Giving it back: ui_main repaints itself (and re-reserves rows 2-3) on its next frame. */
static void menu_screen_leave(void) { if (g_menu_view == MV_FMRADIO) fmradio_close(); g_menu_view = MV_TREE; g_mr_help_card = 0u; ui_foreign(); }

/* Does a menu view own the panel right now? — the enforcement of "a view owns the panel while it is up": ui_tick(),
 * the one renderer, checks this, or the dashboard would repaint straight over an open menu. The two painters run at
 * different rates (the dashboard's idle repaint ~33 Hz, menu_tick() the tree ~20 Hz), so without the check they
 * alternate on one panel — it looks like flicker rather than a dead menu. The guard belongs in the one renderer, not
 * at its call sites (the RX service render, the heartbeat, `dash`).
 * Both view kinds count: the tree (menu_is_open) and the full-screen views (g_menu_view), which write raw pixels and
 * so are even less tolerant of a cell-grid flush over the top. The dashboard's cell shadow goes stale while the menu
 * holds the panel; menu_screen_leave()'s ui_foreign() repairs it, so dismissing the menu still repaints in full. */
static int menu_owns_panel(void) { return menu_is_open(&g_menu) || g_menu_view != MV_TREE; }
/* the tree (not a full-screen view) is up — the one case ui_tick still draws: the status bar. */
static int menu_tree_up(void) { return menu_is_open(&g_menu) && g_menu_view == MV_TREE; }

/* The wizard's keys. The two panel-only pages (choose, type the code) touch nothing; every request to the radio goes
 * through the settings queue like any menu action (ACT_PAIR_START / ACT_PAIR_JOIN / ACT_PAIR_CANCEL), which runs the
 * same pair_cmd_* as the console. A page change repaints in full, a digit only redraws itself. */
static uint32_t g_pwui_seen;                 /* the radio's gen last acted on by menu_tick_1ms */
static void pairwiz_open(void)
{
    /* the wizard opens on the pairing channel (shown + editable) */
    g_pwui.page = PWUI_CHANNEL; g_pwui.sel = 0; g_pwui.n = 0; g_pwui.dig[0] = 0; g_pwui.asked = 0u;
    { pair_wiz_view v; pair_wiz_get(&v); g_pwui.ch_drawn = v.ch_khz; g_pwui.ref_drawn = v.ch_refused; }   /* what the open draws */
    g_menu_view = MV_PAIR;
}
static void pairwiz_close(void) { menu_close(&g_menu); menu_screen_leave(); }
static void pairwiz_key(const char *name)
{
    pair_wiz_view v;
    uint8_t page0 = g_pwui.page, sel0 = g_pwui.sel;
    int green = streq(name, "GREEN"), red = streq(name, "RED");
    int dig = (name[0] >= '0' && name[0] <= '9' && name[1] == 0) ? name[0] - '0' : -1;
    pair_wiz_get(&v);
    switch (g_pwui.page) {
    case PWUI_CHANNEL:                         /* OK = this channel; * = change it */
        if (green) { g_pwui.page = PWUI_CHOOSE; g_pwui.sel = 0; }
        else if (name[0] == '*' && name[1] == 0) { g_pwui.page = PWUI_CHEDIT; g_pwui.n = 0; g_pwui.dig[0] = 0; }
        else if (red) { pairwiz_close(); return; }
        break;
    case PWUI_CHEDIT:                          /* six kHz digits; SET asks the radio (it may refuse: not its band) */
        if (dig >= 0) { if (g_pwui.n < 6u) { g_pwui.dig[g_pwui.n++] = name[0]; g_pwui.dig[g_pwui.n] = 0; } }
        else if (name[0] == '*' && name[1] == 0) { if (g_pwui.n) g_pwui.dig[--g_pwui.n] = 0; }
        else if (green && g_pwui.n == 6u) {
            uint32_t khz = 0; unsigned i;
            for (i = 0; i < 6u; i++) khz = khz * 10u + (uint32_t)(g_pwui.dig[i] - '0');
            g_pwui.ref0 = v.ch_refused; g_pwui.asked = 1u;
            if (menu_action_arg(ACT_PAIR_CHAN, khz)) { g_pwui.page = PWUI_CHANNEL; g_pwui.n = 0; g_pwui.dig[0] = 0; }
        }
        else if (red) { g_pwui.page = PWUI_CHANNEL; g_pwui.n = 0; g_pwui.dig[0] = 0; }
        break;
    case PWUI_CHOOSE: {
        const uint8_t nsel = v.can_invite ? 3u : 2u;   /* 3 Invite to my net: the net's master only */
        if (streq(name, "UP")) g_pwui.sel = (uint8_t)((g_pwui.sel + nsel - 1u) % nsel);
        else if (streq(name, "DOWN")) g_pwui.sel = (uint8_t)((g_pwui.sel + 1u) % nsel);
        else if (dig == 1 || (green && g_pwui.sel == 0)) {
            g_pwui.gen_req = v.gen;
            if (menu_action(ACT_PAIR_START)) g_pwui.page = PWUI_FOLLOW;     /* a full queue: stay, the press is refused */
        }
        else if (nsel == 3u && (dig == 3 || (green && g_pwui.sel == 2))) {   /* the same pair_cmd_invite as `pair invite` */
            g_pwui.gen_req = v.gen;
            if (menu_action(ACT_PAIR_INVITE)) g_pwui.page = PWUI_FOLLOW;
        }
        else if (dig == 2 || (green && g_pwui.sel == 1)) { g_pwui.page = PWUI_ENTER; g_pwui.n = 0; g_pwui.dig[0] = 0; }
        else if (red) { pairwiz_close(); return; }
        break; }
    case PWUI_ENTER:
        if (dig >= 0) { if (g_pwui.n < 6u) { g_pwui.dig[g_pwui.n++] = name[0]; g_pwui.dig[g_pwui.n] = 0; } }
        else if (name[0] == '*' && name[1] == 0) { if (g_pwui.n) g_pwui.dig[--g_pwui.n] = 0; }
        else if (green && g_pwui.n == 6u) {
            uint32_t code = 0; unsigned i;
            for (i = 0; i < 6u; i++) code = code * 10u + (uint32_t)(g_pwui.dig[i] - '0');
            g_pwui.gen_req = v.gen;
            if (menu_action_arg(ACT_PAIR_JOIN, code)) g_pwui.page = PWUI_FOLLOW;
        }
        else if (red) { g_pwui.page = PWUI_CHOOSE; g_pwui.n = 0; g_pwui.dig[0] = 0; }
        break;
    default:                                   /* PWUI_FOLLOW: the radio's step decides what the keys mean */
        /* not started yet — which from FM is the switch to DMR: RED cancels that too (nothing is armed; the radio
         * goes back), then closes; with nothing waiting, the cancel just says so */
        if (v.gen == g_pwui.gen_req) { if (red) { (void)menu_action(ACT_PAIR_CANCEL); pairwiz_close(); return; } break; }
        if (v.step >= PWZ_OFFER && v.step <= PWZ_PLAN) { if (red) (void)menu_action(ACT_PAIR_CANCEL); }
        else if (v.step == PWZ_FAIL) {
            if (green) { g_pwui.page = PWUI_CHOOSE; g_pwui.n = 0; g_pwui.dig[0] = 0; }
            else if (red) { pairwiz_close(); return; }
        }
        else if (green || red) { pairwiz_close(); return; }     /* DONE (or nothing): either key leaves */
        break;
    }
    if (g_pwui.page != page0 || g_pwui.sel != sel0) menu_paint_now();
    else if (g_pwui.page == PWUI_ENTER || g_pwui.page == PWUI_CHEDIT) pairwiz_paint(0);
}

/* A Key Func key that opens a full-screen view (FM Radio, Radio Check): the views live inside the menu (its keys
 * dismiss them, its tick paints them), so the menu is opened first — the same move the pairing follow makes above.
 * A view already up is left for the action to replace (FM Radio closes its tuner first, as every dismissal does). */
static void menu_open_for_key(void)
{
    menu_lazy_init();
    if (!menu_is_open(&g_menu)) { (void)menu_key_press(&g_menu, MK_MENU, g_menu_ms); menu_screen_enter(); }
    else if (g_menu_view == MV_FMRADIO) fmradio_close();
}

/* Map a front-panel key name to a menu key. Returns 1 if the menu consumed the press. */
static int menu_key_route(const char *name)
{
    menu_key k;
    menu_lazy_init();

    /* The Pair Radios wizard owns every key while it is up — digits (the code), `*` (delete), UP/DOWN (the choice),
     * GREEN/RED (the soft keys). Ahead of everything: no key may fall through and dismiss a pairing. */
    if (menu_is_open(&g_menu) && g_menu_view == MV_PAIR) {
        g_menu.t_key_ms = g_menu_ms; g_menu_keys++;
        pairwiz_key(name);
        return 1;
    }
    if (!menu_is_open(&g_menu)) {
        if (!streq(name, "GREEN")) return 0;      /* closed: only GREEN opens it */
        (void)menu_key_press(&g_menu, MK_MENU, g_menu_ms);
        menu_screen_enter();
        g_menu_keys++;
        return 1;
    }
    /* Hold RED = straight back to the main screen, from any depth or view (the press itself went back one level a
     * second earlier; km_poll sends RED_HOLD once, at MR_RED_HOLD_MS). An edit is cancelled, never committed. */
    if (streq(name, "RED_HOLD")) {
        if (g_menu.editing) g_menu.n_cancel++;
        menu_close(&g_menu); menu_screen_leave(); g_menu_keys++; return 1;
    }
    /* the `#` help card is up: any key takes it down, and does nothing else */
    if (g_mr_help_card) { g_mr_help_card = 0u; g_menu.t_key_ms = g_menu_ms; g_menu_keys++; menu_paint_now(); return 1; }
    /* `#` = the selected row's help, on any page */
    if (streq(name, "#") && g_menu_view == MV_TREE && g_menu.sp > 1u && !g_menu.editing && !g_menu.confirming) {
        g_mr_help_card = 1u; g_menu.t_key_ms = g_menu_ms; g_menu_keys++; menu_paint_now(); return 1;
    }
    /* Digits go to the number under edit, and only there. Outside an edit they fall through to whatever the rest of
     * the firmware does with a digit — the menu does not claim keys it has no use for. */
    /* A digit or `*` is a keypress: stamp the clock first. menu_digit() reads the time from t_key_ms, so the
     * multi-tap window is measured from the previous letter, and typing a name or a Radio ID counts as activity (the
     * 15 s exit does not cancel the edit mid-entry). */
    g_menu.t_key_ms = g_menu_ms;
    if (name[0] >= '0' && name[0] <= '9' && name[1] == 0) {
        if (menu_digit(&g_menu, (uint8_t)(name[0] - '0'))) { g_menu_keys++; menu_paint_now(); return 1; }
        return 0;
    }
    /* '*' is backspace while text is being edited (menu_backspace returns 0 otherwise), so it still falls through
     * everywhere else — the same contract the digits keep. The key must be routed here: an engine function proven
     * only by calling it directly from a test is a missing wire on the radio. */
    /* While an action is armed, every key but OK cancels it and is consumed. The keys the map below does not know — a
     * Key Func side key (SIDE1/SIDE2/TOP/P1/P2), `*` — would otherwise fall through with the arm still set, so a side
     * key's own function and then GREEN would run Reset Settings / Wipe Keys on what looked like a fresh press. (A
     * digit cancels in menu_digit; RED/UP/DOWN in menu_key_press; GREEN is the confirm itself.) */
    if (g_menu.confirming && g_menu_view == MV_TREE && !streq(name, "GREEN")) {
        g_menu.confirming = 0u; g_menu.n_cancel++; g_menu_keys++; menu_paint_now(); return 1;
    }
    if (name[0] == '*' && name[1] == 0) {
        if (menu_backspace(&g_menu)) { g_menu_keys++; menu_paint_now(); return 1; }
        return 0;
    }
    /* A view swallows the next key and dismisses itself — including GREEN and RED, which is why this sits ahead of
     * the key mapping rather than inside it. Hop View keeps UP/DOWN for its cursor (and that counts as activity, so
     * the menu's 15 s exit does not close a view someone is reading); any other key dismisses it like every other
     * view. Radio Check keeps its keys (UP/DOWN the highlight, GREEN Replay, # the silent check, RED Stop while a
     * test runs): only RED with nothing running falls through to the dismissal below, and no other key closes it. */
    if (g_menu_view == MV_RADIOCHECK && rc_key(name)) { g_menu.t_key_ms = g_menu_ms; g_menu_keys++; menu_paint_now(); return 1; }
    if ((g_menu_view == MV_HOPVIEW || g_menu_view == MV_FMRADIO || g_menu_view == MV_CHANLIST)
        && (streq(name, "UP") || streq(name, "DOWN"))) {
        int d = streq(name, "UP") ? 1 : -1;
        if (g_menu_view == MV_HOPVIEW) hopview_step(d);
        else if (g_menu_view == MV_CHANLIST) chanlist_step(d);               /* the cursor */
        else fmradio_step(d);                                                 /* UP/DOWN tune ±50 kHz (stock) */
        g_menu.t_key_ms = g_menu_ms; g_menu_keys++; menu_paint_now(); return 1;
    }
    /* GREEN = use the channel under the cursor (the same chan_select as the knob, via ACT_CHAN_SELECT) and back to
     * the page */
    if (g_menu_view == MV_CHANLIST && streq(name, "GREEN")) {
        chanlist_use(); g_menu_view = MV_TREE; g_menu.t_key_ms = g_menu_ms; g_menu_keys++; menu_paint_now(); return 1;
    }
    if (g_menu_view == MV_FMRADIO && streq(name, "GREEN")) {                    /* GREEN = scan (again = stop) */
        fmradio_scan(); g_menu.t_key_ms = g_menu_ms; g_menu_keys++; menu_paint_now(); return 1;
    }
    if (g_menu_view != MV_TREE) { if (g_menu_view == MV_FMRADIO) fmradio_close(); g_menu_view = MV_TREE; g_menu_keys++; menu_paint_now(); return 1; }
    if      (streq(name, "GREEN")) k = MK_OK;
    else if (streq(name, "RED"))   k = MK_BACK;
    else if (streq(name, "UP"))    k = MK_UP;
    else if (streq(name, "DOWN"))  k = MK_DOWN;
    else return 0;                                /* anything else falls through, as before */

    (void)menu_key_press(&g_menu, k, g_menu_ms);
    g_menu_keys++;
    if (menu_is_open(&g_menu)) menu_paint_now(); else menu_screen_leave();
    return 1;
}

/* One knob detent inside the menu, as the key it stands for (menuknob.h). dir +1 = the way that raises the channel
 * number: DOWN the list, and UP a value under an edit (the same as channel up). Through menu_key_route — the keys'
 * own path — so every view (Channels list, Hop View, the wizard) treats a detent exactly as its UP/DOWN key. */
static void mr_knob_step(int dir)
{
#ifndef MR_FAULT_KNOB_DIR_ONE_WAY   /* R-C3: menurenderhost t_knob FAILS (a value under edit steps the opposite way to the list) */
    if (g_menu_view == MV_TREE && g_menu.editing == 1u) { (void)menu_key_route(dir > 0 ? "UP" : "DOWN"); return; }
#endif
    (void)menu_key_route(dir > 0 ? "DOWN" : "UP");
}
/* Hold RED: km_poll calls this every poll with RED's debounced level; 1 once per hold, at MR_RED_HOLD_MS */
#define MR_RED_HOLD_MS 1000u
static int mr_red_hold(int held, uint32_t now_ms)
{
    static uint32_t t0; static uint8_t fired;
    if (!held) { t0 = 0u; fired = 0u; return 0; }
    if (!t0) { t0 = now_ms ? now_ms : 1u; return 0; }
#ifndef MR_FAULT_RED_HOLD_REPEATS   /* R-C3: menurenderhost t_red_hold FAILS (one hold sends RED_HOLD again every poll) */
    if (fired) return 0;
#endif
    if (now_ms - t0 < MR_RED_HOLD_MS) return 0;
    fired = 1u; return 1;
}

/* From the 1 ms idle tick. Repaint at 20 Hz — the same rate km_poll scans the keypad, and far
 * faster than a finger. An unchanged frame costs no panel writes (measured: 0 cells), so this is
 * a 416-cell compare and nothing else. */
static void menu_tick_1ms(void)
{
    /* Advance by real time: the idle loop calls this once a pass, not once a millisecond — under RTOS load it would
     * run slow, and it stops while a console command blocks — so a per-call count would stretch the 15 s exit, the
     * 800 ms multi-tap window, roster ages and the call FSM's timers (all read g_menu_ms). */
    { uint32_t now = MENU_WALL_MS(), d = now - g_menu_wall;
      g_menu_wall = now; g_menu_prev = g_menu_ms; g_menu_ms += d ? d : 1u; }
    /* The radio moved the pairing on: show it. Whoever started it — this wizard, the console's `pair auto|join`, a
     * bench run — the panel follows the exchange (R-U1: one pairing, seen the same way). A step change repaints the
     * wizard in full; a pairing that starts while the wizard is closed (or on another page) brings it up. */
    { pair_wiz_view v; pair_wiz_get(&v);
      if (v.gen != g_pwui_seen) {
          g_pwui_seen = v.gen;
          if (v.step != PWZ_IDLE) {
              if (g_menu_view != MV_PAIR || g_pwui.page != PWUI_FOLLOW) {
                  menu_lazy_init();
                  if (!menu_is_open(&g_menu)) { (void)menu_key_press(&g_menu, MK_MENU, g_menu_ms); menu_screen_enter(); }
                  else if (g_menu_view == MV_FMRADIO) fmradio_close();
                  g_pwui.page = PWUI_FOLLOW; g_pwui.gen_req = v.gen - 1u;   /* not "our request pending": it is already live */
                  g_menu_view = MV_PAIR;
              }
              menu_paint_now();
          }
      } }
    /* `!g_menu_ready` is unreachable-defensive: g_menu is zero-initialised, so is_open is false until lazy-init has
     * run (removing it changes nothing under fault injection). The is_open half is live and is tested. */
    /* the knob's route (menuknob.h): publish whether the menu owns it, then take what it queued for the menu */
    { static uint32_t seen_up, seen_dn;
      const uint8_t open = (uint8_t)(g_menu_ready && menu_is_open(&g_menu));
      const uint32_t up = g_menu_knob_up, dn = g_menu_knob_dn;
      int n = (int)(up - seen_up) - (int)(dn - seen_dn);
      seen_up = up; seen_dn = dn; g_menu_knob_on = open;
      if (open) for (; n != 0; n += (n > 0) ? -1 : 1) mr_knob_step(n > 0 ? 1 : -1); }   /* closed: dropped, never the channel's */
    if (!g_menu_ready || !menu_is_open(&g_menu)) return;
    /* "Saved": store-on-change wrote an edit since this last looked */
    if (g_setap_autosaves != g_mr_saved_seen) { g_mr_saved_seen = g_setap_autosaves; g_mr_saved_ms = g_menu_ms ? g_menu_ms : 1u; menu_paint_now(); }
    /* the channel changed under an open edit: drop it now, not at the commit */
    if (menu_edit_drop_stale(&g_menu)) menu_paint_now();
    /* A live view is being watched, not abandoned: the 15 s inactivity exit would close a signal meter while the user
     * walks with it. The live views hold the menu open; any key leaves. */
    if (g_menu_view == MV_HOPVIEW || g_menu_view == MV_RADIOCHECK || g_menu_view == MV_SIGNAL || g_menu_view == MV_FMRADIO
        || g_menu_view == MV_PAIR) g_menu.t_key_ms = g_menu_ms;         /* a pairing waits for its steps */
    if (menu_tick(&g_menu, g_menu_ms)) { menu_screen_leave(); return; }   /* inactivity exit */
    /* A view that changed is drawn once. About > Logo / Boot log / Fault log are set by the settings drain, which runs
     * after the key handler painted the tree — and a static view is never repainted below — so without this the next
     * key would dismiss a screen nobody saw. */
    if ((uint8_t)g_menu_view != g_mr_view_drawn) menu_paint_now();
    /* the channel page shows the radio's channel: a SET lands at the next settings drain (or is refused), after the key
     * painted — redraw when what the radio publishes differs from what the page drew */
    if (g_menu_view == MV_PAIR && g_pwui.page == PWUI_CHANNEL) {
        pair_wiz_view cv; pair_wiz_get(&cv);
        if (cv.ch_khz != g_pwui.ch_drawn || cv.ch_refused != g_pwui.ref_drawn) {
            g_pwui.ch_drawn = cv.ch_khz; g_pwui.ref_drawn = cv.ch_refused; menu_paint_now(); }
    }
    /* a view is static — repainting the logo 20x/s would be pure bus traffic */
    if (g_menu_view == MV_TREE && MR_EVERY(50u)) menu_paint_now();
    if (g_menu_view == MV_HOPVIEW && MR_EVERY(500u)) menu_paint_now();   /* live data, 2 Hz */
    if (g_menu_view == MV_RADIOCHECK && MR_EVERY(200u)) menu_paint_now(); /* live: the talk timer, the echo's bar */
    if (g_menu_view == MV_CHANLIST && MR_EVERY(500u)) menu_paint_now();  /* the '*' follows the knob */
    if (g_menu_view == MV_SIGNAL && MR_EVERY(200u)) menu_paint_now();    /* a meter, 5 Hz */
    /* tuner status + scan: 20 Hz playing, 100 Hz scanning — a scan step is gated on the tuner's own STC flag, so at
     * 50 ms every 50 kHz step would cost 50 ms (~20 s a lap). */
    if (g_menu_view == MV_FMRADIO && MR_EVERY((fmradio_scanning() ? 10u : 50u))) fmradio_poll();
    if (g_menu_view == MV_FMRADIO && MR_EVERY(200u)) menu_paint_now();   /* a meter, 5 Hz */
    if (g_menu_view == MV_PAIR && MR_EVERY(500u)) pairwiz_paint(0);      /* the countdown, in place */
}

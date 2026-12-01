/* ui_softkeys.h — the soft-key bar. Header-only so the one implementation is compiled into the firmware (via
 * ui.inc.c) and into menurenderhost.c, which tests it against its cell-grid mirror instead of keeping a copy.
 * Needs, from its includer: UI_ROWS, ui_cell_set(), ui_row_fill(), UI_BG/UI_DIM/UI_MID.
 *
 * The keys under the glass are GREEN (left), the up/down rocker (centre) and RED (right), so the bar is three equal
 * zones, each label centred in the zone above its key: cols 0-8 · 9-16 · 17-25. Every screen that names its keys
 * draws them here. A zone left empty ("" or 0) is drawn empty — a key with nothing to do says nothing, never a stale
 * label. */
#ifndef UI_SOFTKEYS_H
#define UI_SOFTKEYS_H
#define UI_SK_ROW (UI_ROWS - 1u)
/* zone bounds — also what menurenderhost asserts the layout against */
#define UI_SK_GREEN_C0  0u
#define UI_SK_GREEN_W   9u
#define UI_SK_CENTRE_C0 9u
#define UI_SK_CENTRE_W  8u
#define UI_SK_RED_C0   17u
#define UI_SK_RED_W     9u
/* zone z (0 green, 1 centre, 2 red) — the menu root's 3x3 grid uses the same three columns, so each grid column sits
 * over its key too */
#define UI_SK_ZONE_C0(z) ((z) == 0u ? UI_SK_GREEN_C0 : (z) == 1u ? UI_SK_CENTRE_C0 : UI_SK_RED_C0)
#define UI_SK_ZONE_W(z)  ((z) == 1u ? UI_SK_CENTRE_W : UI_SK_GREEN_W)
/* the menu root's grid: three bands of four cell rows (digit, icon x2, caption) from row 3 to row 14 */
#define UI_GRID_ROW0  3u
#define UI_GRID_BAND  4u
static void ui_sk_zone_bg(unsigned row, unsigned c0, unsigned w, const char *t, uint8_t fg, uint8_t bg){
    unsigned n = 0; if(t) while(t[n] && n < w) n++;
    unsigned c = c0 + (w - n) / 2u;
    for(unsigned i = 0; i < n; i++) ui_cell_set(row, c + i, t[i], fg, bg);
}
static void ui_sk_zone(unsigned row, unsigned c0, unsigned w, const char *t, uint8_t fg){
    ui_sk_zone_bg(row, c0, w, t, fg, UI_BG);
}
static void ui_softkeys(const char *green, const char *centre, const char *red, uint8_t green_fg){
    ui_row_fill(UI_SK_ROW, ' ', UI_DIM, UI_BG);
    ui_sk_zone(UI_SK_ROW, UI_SK_GREEN_C0,  UI_SK_GREEN_W,  green,  green_fg);
    ui_sk_zone(UI_SK_ROW, UI_SK_CENTRE_C0, UI_SK_CENTRE_W, centre, UI_DIM);
    ui_sk_zone(UI_SK_ROW, UI_SK_RED_C0,    UI_SK_RED_W,    red,    UI_MID);
}

#endif

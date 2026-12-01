/* ui_palette.h — the screen's colour indices. The RGB values live in ui.inc.c (g_ui_pal); this header holds only the
 * enum, so a host test that reasons about colours uses the same names the firmware does, not a copy. */
#ifndef UI_PALETTE_H
#define UI_PALETTE_H
enum { UI_BG=0, UI_DIM, UI_MID, UI_HI, UI_RED, UI_AMB, UI_WHT, UI_BAR, UI_LIT, UI_HDR, UI_TEAL, UI_BLUE, UI_NPAL };
#endif

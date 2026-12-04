/* radiocheck.h — the Radio Check record: what the last authenticated PING learned, as the
 * Menu > Encrypt > Radio Check screen shows it. Filled by ping_wire.inc.c, painted by ui.inc.c.
 *
 * One definition that the firmware (via ui.inc.c), uirender.c (via ui.inc.c) and pingtshost.c (directly) all
 * include: a host test that copied these declarations would be a second, drifting source (P1). Statics by design:
 * this is included into exactly one translation unit per program (the monitor is one amalgamation TU).
 *
 * One row per paired radio that answered: name, reply time, and the two signal strengths (we = this radio's RSSI of
 * its PONG, they = its RSSI of this radio's PING). Names are stored uppercase because the font covers 0x20-0x5F only;
 * a lowercase name would render blank. */
#ifndef RADIOCHECK_H
#define RADIOCHECK_H
#include <stdint.h>
#include "txpower.h"   /* the level count + order */
/* One row per radio that answered — as many as the roster can name (AESFH_PB_MAX, control.h: a RAM limit, 8 B a row): the
 * ramp stops when every present radio has answered, and Auto Power's weakest-peer rule reads every row. The name is the
 * roster's, looked up when shown (png_name). */
#ifndef PNG_FAULT_FOUR_ROWS            /* fault injection (R-C3): the rows of a net of two to four -> pingtshost FAILS */
#define PNG_MAX_REPLY 32u
#else
#define PNG_MAX_REPLY 4u
#endif
#define PNG_NAME      10u
#define ECHO_MAX_ROW  4u               /* range-test rows (reports): RAM, 24 B each; a turn is ~11 s of airtime per radio */
typedef struct { uint16_t idx; uint16_t rtt_ms; int8_t we, they; uint8_t level; } png_reply_t;
enum { PNG_ST_NEVER = 0, PNG_ST_WAITING, PNG_ST_DONE, PNG_ST_FAILED };
static png_reply_t g_png_rep[PNG_MAX_REPLY];
static uint8_t     g_png_nrep;       /* rows filled = the radios heard this check (each once, at its lowest level) */
static uint8_t     g_png_state;
static uint8_t     g_png_step;       /* the ramp step being tried: 0..4 (= the level under AUTO) */
static uint8_t     g_png_lvl;        /* the level actually sent for that step (the data-burst power policy) */
/* indexed by level 0..4 (txpower.h); callers index through png_lvl_ui() so a bad byte cannot overrun */
static const char *const PNG_LVL_UI[PWR_LEVELS] = { "VLO", "LOW", "MID", "HI", "TRB" };
static inline const char *png_lvl_ui(uint8_t lvl) { return PNG_LVL_UI[lvl < PWR_LEVELS ? lvl : PWR_TURBO]; }

/* The range test's record: one row per radio that reported to the last "talk and hear yourself" request.
 * Filled by echo_wire.inc.c on the console thread; read by the Radio Check screen's gatherer (R-U2: the radio publishes,
 * the screen reads). status = control.h AESFH_ECHO_ST_*; frames = voice sub-frames of this radio's over that the other
 * radio holds; back = voice sub-frames of its echo that arrived here; we / they = the report's signal both ways, dB
 * above each radio's cal anchor.
 * Status ECHO_ROW_NORPT (a value no report can carry): the radio's echo was heard and no copy of its report was — a row
 * made from the echo alone (frames 0, we / they 0: nothing was measured).
 * (Unused in a program that only draws: the host renderer is handed a view struct, not these.) */
#define ECHO_ROW_NORPT AESFH_ECHO_ST_N
typedef struct { uint16_t idx; uint8_t status, frames, back, echoed; int8_t we, they; uint32_t rpt_tk;
                 char name[PNG_NAME + 1u]; } echo_row_t;
enum { ECHO_ST_NEVER = 0, ECHO_ST_WAITING, ECHO_ST_DONE, ECHO_ST_FAILED };
__attribute__((unused)) static echo_row_t g_echo_row[ECHO_MAX_ROW];
__attribute__((unused)) static uint8_t    g_echo_nrow, g_echo_state;
__attribute__((unused)) static uint8_t    g_echo_flags, g_echo_expect;   /* what was asked (AESFH_ECHO_F_*), of how many radios */
__attribute__((unused)) static uint16_t   g_echo_sent_sf;                /* voice sub-frames of the over the request followed */
__attribute__((unused)) static uint8_t    g_rc_mode;                     /* the Radio Check screen's last test: 0 none, 1 the range test (echo), 2 the silent check */
#endif

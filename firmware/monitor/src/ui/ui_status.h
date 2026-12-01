/* ui_status.h — the status bar's decisions. Pure: no device, no globals, no drawing.
 *
 * The radio publishes, the GUI reads (R-U2): ui_tick.inc.c gathers the published state into a ui_status; these
 * functions decide which icon shows, in what colour, and whether it pulses; ui.inc.c draws the pixels. Kept apart so
 * uistatushost.c can test the decisions against the approved legend, with mutants that must fail.
 *
 * The legend: green = good, amber = needs attention, blue = data activity, teal = security, red = transmitting. A
 * pulse alternates colour and never hides the icon — the rule from ui_blink(): "a blink changes how a fact is drawn,
 * never whether it is shown". An icon that only exists to say "nothing is happening" (data idle, no fault, GPS off)
 * is absent, so the bar shows what is going on.
 *
 * The battery (the stock D878 gauge, batt.h) is always shown once read. Bluetooth is last (furthest from the clock)
 * and only while the module is on: grey = on, nobody connected; blue = a headset connected; grey/white pulse =
 * starting. Off or not fitted = absent. With every other right-hand icon lit the bar is full (UI_SB_RIGHT_MAX), and
 * Bluetooth is the one that yields: six would run into the left-hand icons (5 x 13 px + the clock leaves the left
 * group exactly its 55 px). */
#ifndef UI_STATUS_H
#define UI_STATUS_H
#include <stdint.h>
#include "ui_palette.h"
#include "ui_sprites.h"

enum { UI_SYNC_OFF = 0, UI_SYNC_NONE, UI_SYNC_OK, UI_SYNC_MASTER };   /* Time Sync off · not synced · synced · master */
enum { UI_DATA_IDLE = 0, UI_DATA_TX, UI_DATA_RX, UI_DATA_WAIT };      /* control/data burst activity */
enum { UI_GPS_OFF = 0, UI_GPS_SEARCH, UI_GPS_FIX };
enum { UI_BT_NONE = 0, UI_BT_ON, UI_BT_CONN, UI_BT_STARTING };   /* = bt_ui_state() */

typedef struct {
    int16_t     rssi_rel;   /* dB above this radio's cal anchor (radio_rssi_rel) — the bar count derives from it */
    uint8_t     sig_bars;   /* the S-meter's bars 0..4: stock's gate + thresholds + hold (ui_smeter_step) */
    uint8_t     tx;         /* PA keyed */
    uint8_t     enc;        /* encryption armed */
    uint8_t     hop;        /* frequency hopping enabled */
    uint8_t     sync;       /* UI_SYNC_* */
    uint8_t     data;       /* UI_DATA_* */
    uint8_t     fault;      /* a fault since boot */
    uint8_t     gps;        /* UI_GPS_* */
    uint8_t     batt;       /* 0 = no reading yet (hidden); 1..4 = stock level 0..3, +1 */
    uint8_t     batt_low;   /* below 6.01 V (stock latch): the icon pulses red */
    uint8_t     bt;         /* UI_BT_* */
    uint8_t     pwr;        /* the Tx power badge: 0 = none, 1..5 = txpower.h PWR_VLOW..PWR_TURBO + 1 */
    uint8_t     pwr_auto;   /* Tx Power = Auto: the badge is the level Auto chose, drawn TEAL */
    const char *name;       /* which radio this is */
    char        clock[6];   /* "HH:MM" UTC, or "--:--" when the RTC is not running */
} ui_status;

typedef struct { const ui_sprite *s; uint8_t col, alt; } ui_sb_icon;   /* alt != col: pulse between the two */
#define UI_SB_LEFT_MAX  3u
#define UI_SB_RIGHT_MAX 5u

/* The stock firmware's S-meter (D878 v4.00). Three rules:
 *  1. Thresholds: bars = how many of anchor+0, +5, +10, +15 the raw 0x1B byte reaches (0..4). The anchor is the
 *     per-unit NAND cal (+0x10 UHF / +0x30 VHF), so `rel` = raw - anchor is exactly stock's comparison.
 *  2. Gate: bars are computed only while receiving — analog: squelch open or monitor; DMR: a receive flag set, or
 *     monitor. Otherwise 0 bars. That is why stock never shows the idle floor (one test radio idles at +31, which
 *     un-gated would be 4 bars). The writer of stock's DMR flag was not identified; it is mapped to the receive
 *     predicate radio_rx_call_active() (DMR delivery / analog squelch open) — inferred.
 *  3. Hold: a rise shows at once; a fall needs 20 consecutive lower samples. */
static uint8_t ui_sig_bars(int16_t rel){
    uint8_t b = 0;
    while(b < 4u && rel >= (int16_t)(5 * b)) b++;
    return b;
}
/* The hold is counted in samples, and stock samples every ~10 ms: its meter runs once per pass of a task loop that
 * sleeps 2 ticks (5 ms each) and reads 0x1B raw (AT1846S 0x1B >> 8, no averaging). So stock's 20-sample fall-hold is
 * ~0.2 s, and against DMR's 30 ms-on / 30 ms-off slot a 10 ms sampler sees a "high" every few samples — 20
 * consecutive lows never happen in a call. Stepping once per 30 ms UI tick would alias with the slot (the bars
 * oscillate in TDMA), so the meter is stepped where 0x1B is read (radio_rssi_publish, mode_dmr.inc.c — ~10 ms in a
 * call, as stock). The hold length is the S-Meter setting (Display menu; console `dash smeter`): */
enum { UI_SMETER_STOCK = 0, UI_SMETER_SLOW, UI_SMETER_RAW, UI_SMETER_N };
static const uint8_t g_ui_smeter_hold[UI_SMETER_N] = {
    20u,     /* Stock: 20 lower samples, as stock — ~0.2 s at ~10 ms */
    100u,    /* Slow:  ~1 s — steadier (CICADA's) */
    1u,      /* Raw:   no hold — every sample shown (diagnostic) */
};
typedef struct { uint8_t shown, low_n; } ui_smeter;
static uint8_t ui_smeter_step(ui_smeter *m, int16_t rel, int receiving, uint8_t hold){
    uint8_t b;
    if(!receiving){ m->shown = 0; m->low_n = 0; return 0; }
    b = ui_sig_bars(rel);
    if(b < m->shown){ if(++m->low_n >= hold){ m->low_n = 0; m->shown = b; } }
    else { m->low_n = 0; m->shown = b; }
    return m->shown;
}
/* the same rise-at-once / fall-after-`hold`-lower-samples rule on the dB value, for the main screen's RX bar. Not
 * gated: the RX bar shows the floor too. */
typedef struct { int16_t shown; uint8_t low_n; } ui_relhold;
static int16_t ui_relhold_step(ui_relhold *h, int16_t rel, uint8_t hold){
    if(rel < h->shown){ if(++h->low_n >= hold){ h->low_n = 0; h->shown = rel; } }
    else { h->low_n = 0; h->shown = rel; }
    return h->shown;
}
/* The signal scale's full span in dB above the cal anchor — the Signal Meter's bar AND the main screen's RX bar. */
#define UI_SIG_SPAN 80
/* the main screen's RX bar, `segs` segments, from the same rel value as the bars and the "+30" printed beside it. Do
 * not scale the raw 0x1B byte here: a second scale shows a near-full bar beside "+30" and 2 bars. */
static uint8_t ui_rx_bar(int16_t rel, unsigned segs){
    if(rel <= 0) return 0u;
    if(rel >= UI_SIG_SPAN) return (uint8_t)segs;
    return (uint8_t)(((unsigned)rel * segs) / (unsigned)UI_SIG_SPAN);
}

/* LEFT, after the signal bars: encryption, hopping, time — the radio's standing posture, always shown. */
static unsigned ui_sb_left(const ui_status *st, ui_sb_icon out[UI_SB_LEFT_MAX]){
    unsigned n = 0;
    if (st->enc) out[n++] = (ui_sb_icon){ &SPR_LOCK,   UI_TEAL, UI_TEAL };
    else         out[n++] = (ui_sb_icon){ &SPR_UNLOCK, UI_AMB,  UI_WHT  };   /* CLEAR: never understated */
    out[n++] = (ui_sb_icon){ &SPR_HOP, st->hop ? UI_TEAL : UI_DIM, st->hop ? UI_TEAL : UI_DIM };
    switch (st->sync) {
    case UI_SYNC_MASTER: out[n++] = (ui_sb_icon){ &SPR_MASTER, UI_HI,  UI_HI  }; break;
    case UI_SYNC_OK:     out[n++] = (ui_sb_icon){ &SPR_SYNC,   UI_HI,  UI_HI  }; break;
    case UI_SYNC_NONE:   out[n++] = (ui_sb_icon){ &SPR_SYNC,   UI_AMB, UI_WHT }; break;
    default:             out[n++] = (ui_sb_icon){ &SPR_SYNC,   UI_DIM, UI_DIM }; break;   /* Time Sync off */
    }
    return n;
}

/* RIGHT, before the clock: the Tx power badge nearest the clock (always, once known), then the battery, then most
 * urgent first: TX, data activity, fault, GPS, Bluetooth. Each only when it has news; GPS and Bluetooth yield when the
 * bar is full. */
static unsigned ui_sb_right(const ui_status *st, ui_sb_icon out[UI_SB_RIGHT_MAX]){
    unsigned n = 0;
    /* the level's letter cut out of a badge: Very Low / Low green, Mid bright green, High white, Turbo amber (the most
     * power this radio will air); under Auto the same letter in teal — the level Auto chose, which the home screen
     * must show at all times, so Auto is shown by colour, never as a bare 'A'. */
    if (st->pwr >= 1u && st->pwr <= 5u) {
        static const ui_sprite *const P[5] = { &SPR_PWR_VLOW, &SPR_PWR_LOW, &SPR_PWR_MID, &SPR_PWR_HIGH, &SPR_PWR_TURBO };
        static const uint8_t C[5] = { UI_MID, UI_MID, UI_HI, UI_WHT, UI_AMB };
        const uint8_t c = st->pwr_auto ? UI_TEAL : C[st->pwr - 1u];
        out[n++] = (ui_sb_icon){ P[st->pwr - 1u], c, c };
    }
    /* battery next (always there once read): green at the top two levels, amber at level 1, red at 0; LOW (stock's
     * < 6.01 V latch) pulses red/white — a pulse never hides it. */
    if (st->batt >= 1u && st->batt <= 4u) {
        static const ui_sprite *const B[4] = { &SPR_BATT0, &SPR_BATT1, &SPR_BATT2, &SPR_BATT3 };
        uint8_t l = (uint8_t)(st->batt - 1u);
        uint8_t c = l >= 2u ? UI_HI : (l == 1u ? UI_AMB : UI_RED);
        out[n++] = st->batt_low ? (ui_sb_icon){ B[l], UI_RED, UI_WHT } : (ui_sb_icon){ B[l], c, c };
    }
    if (st->tx) out[n++] = (ui_sb_icon){ &SPR_TX, UI_RED, UI_RED };
    switch (st->data) {
    case UI_DATA_TX:   out[n++] = (ui_sb_icon){ &SPR_DATA_TX, UI_BLUE, UI_BLUE }; break;
    case UI_DATA_RX:   out[n++] = (ui_sb_icon){ &SPR_DATA_RX, UI_BLUE, UI_BLUE }; break;
    case UI_DATA_WAIT: out[n++] = (ui_sb_icon){ &SPR_WAIT,    UI_BLUE, UI_WHT  }; break;
    default: break;
    }
    if (st->fault) out[n++] = (ui_sb_icon){ &SPR_FAULT, UI_AMB, UI_AMB };
    if (n < UI_SB_RIGHT_MAX) {                          /* the badge takes a place: GPS yields on a full bar too */
        if (st->gps == UI_GPS_FIX)         out[n++] = (ui_sb_icon){ &SPR_GPS, UI_HI,  UI_HI  };
        else if (st->gps == UI_GPS_SEARCH) out[n++] = (ui_sb_icon){ &SPR_GPS, UI_AMB, UI_WHT };
    }
    if (n < UI_SB_RIGHT_MAX) switch (st->bt) {          /* last: it yields when the bar is full */
    case UI_BT_CONN:     out[n++] = (ui_sb_icon){ &SPR_BT, UI_BLUE, UI_BLUE }; break;
    case UI_BT_ON:       out[n++] = (ui_sb_icon){ &SPR_BT, UI_MID,  UI_MID  }; break;
    case UI_BT_STARTING: out[n++] = (ui_sb_icon){ &SPR_BT, UI_MID,  UI_WHT  }; break;
    default: break;
    }
    return n;
}
/* Hop-channel quality, for the hop graph's strip and Hop View: 0 = not enough evidence (fewer than UI_HOPQ_MIN
 * deliveries — drawn as unused, never as clean), 1 = clean, 2 = POOR (under 70 % of delivered frames decoded).
 * Note: provisional — 70 % and 10 are UI choices, not stock values (stock has no hopping); revisit with field data.
 * Pure, so uistatushost pins it. */
#define UI_HOPQ_MIN 10u
static uint8_t ui_hopq_class(uint16_t dlv, uint16_t dec){
    if (dlv < UI_HOPQ_MIN) return 0u;
    return (uint8_t)((uint32_t)dec * 10u < (uint32_t)dlv * 7u ? 2u : 1u);
}

/* The burst-FH screen's three decisions (a big frequency + a hop strip). Pure, so uistatushost pins them.
 *
 * The hop rate: burst retunes per second, measured — the change in the radio's published hop count over each full
 * second of a live call (R-U2: the radio counts, the GUI reads). Not live = 0 (the screen says READY): a rate carried
 * over from the last call would claim hopping that is not happening. The first second of a call reads 0 until it has
 * been measured. */
typedef struct { uint32_t t0, h0; uint8_t rate, live; } ui_hoprate;
static uint8_t ui_hoprate_step(ui_hoprate *r, uint32_t now_ms, uint32_t hops, int live){
    if (!live) { r->live = 0u; r->rate = 0u; return 0u; }
    if (!r->live) { r->live = 1u; r->rate = 0u; r->t0 = now_ms; r->h0 = hops; return 0u; }
    const uint32_t dt = now_ms - r->t0;
    if (dt >= 1000u) {
        const uint32_t v = (uint32_t)(((uint64_t)(hops - r->h0) * 1000u) / dt);
        r->rate = (uint8_t)(v > 255u ? 255u : v); r->t0 = now_ms; r->h0 = hops;
    }
    return r->rate;
}
/* The big frequency, held: a burst call changes channel every 60-360 ms, faster than an eye reads digits, so the
 * number on the glass takes a fresh value at most every `hold_ms` (250: four readable values a second). Between calls
 * the rendezvous moves every 8 s, so the hold is invisible there. 0 kHz = nothing shown yet: take the first value at
 * once. */
typedef struct { uint32_t t0, khz; } ui_khzhold;
static uint32_t ui_khzhold_step(ui_khzhold *h, uint32_t now_ms, uint32_t khz, uint32_t hold_ms){
    if (!h->khz || (uint32_t)(now_ms - h->t0) >= hold_ms) { h->khz = khz; h->t0 = now_ms; }
    return h->khz;
}
/* The strip: hop index `idx` of `n` -> x in 0..w-1, first channel at the left edge, last at the right. By index, not
 * frequency, so a two-band hopset (VHF then UHF) fills the strip with no 200-400 MHz gap. An index past the set clamps
 * to the right edge; a one-channel set sits in the middle. */
static uint16_t ui_bs_x(uint32_t idx, uint32_t n, uint16_t w){
    if (w == 0u) return 0u;
    if (n <= 1u) return (uint16_t)(w / 2u);
    if (idx >= n) idx = n - 1u;
    return (uint16_t)(((uint64_t)idx * (uint32_t)(w - 1u)) / (n - 1u));
}
#endif

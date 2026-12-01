/* uistatushost — host self-check of the status bar's decisions (ui_status.h).
 * Proves the legend: green good, amber attention, blue data, teal security, red TX; that a pulse alternates colour and never
 * hides a fact (the ui_blink rule); and that the right side shows only news. `make` also builds it with
 * -DUI_SB_MUTANT=1..14 — each mutant is one way the legend could regress, and each must fail this test (R-C3). */
#include <stdio.h>
#include <string.h>
#include "ui_status.h"
#include "batt.h"   /* the battery gauge decisions */

/* the burst-screen helpers, called through these so mutants 10-12 can replace one with its broken form */
#if defined(UI_SB_MUTANT) && UI_SB_MUTANT == 10        /* the rate keeps the last call's value between calls */
static uint8_t T_RATE(ui_hoprate *r, uint32_t t, uint32_t h, int live){ if (!live) { r->live = 0u; return r->rate; } return ui_hoprate_step(r, t, h, live); }
#else
#define T_RATE ui_hoprate_step
#endif
#if defined(UI_SB_MUTANT) && UI_SB_MUTANT == 11        /* no hold: every hop changes the digits */
static uint32_t T_HOLD(ui_khzhold *h, uint32_t t, uint32_t k, uint32_t ms){ (void)ms; h->khz = k; h->t0 = t; return k; }
#else
#define T_HOLD ui_khzhold_step
#endif
#if defined(UI_SB_MUTANT) && UI_SB_MUTANT == 12        /* the strip maps onto w, not w-1: the last channel lands outside it */
static uint16_t T_BSX(uint32_t i, uint32_t n, uint16_t w){ if (n <= 1u) return (uint16_t)(w / 2u); return (uint16_t)(((uint64_t)i * w) / (n - 1u)); }
#else
#define T_BSX ui_bs_x
#endif

#ifdef UI_SB_MUTANT       /* fault injection only — the shipped header carries no test conditionals */
static unsigned mut_left(const ui_status *st, ui_sb_icon out[UI_SB_LEFT_MAX]){
    unsigned n = ui_sb_left(st, out);
#if UI_SB_MUTANT == 1                               /* CLEAR drawn as a closed lock */
    if (!st->enc) out[0] = (ui_sb_icon){ &SPR_LOCK, UI_TEAL, UI_TEAL };
#elif UI_SB_MUTANT == 2                             /* a pulse that HIDES the icon */
    for (unsigned i = 0; i < n; i++) if (out[i].alt != out[i].col) out[i].alt = UI_BG;
#endif
    return n; }
static unsigned mut_right(const ui_status *st, ui_sb_icon out[UI_SB_RIGHT_MAX]){
    unsigned n = ui_sb_right(st, out);
#if UI_SB_MUTANT == 5                               /* LOW battery drawn steady (no pulse) */
    for (unsigned i = 0; i < n; i++) if (out[i].col == UI_RED) out[i].alt = UI_RED;
#endif
#if UI_SB_MUTANT == 8                               /* a connected headset drawn like "on" */
    for (unsigned i = 0; i < n; i++) if (out[i].s == &SPR_BT) out[i].col = out[i].alt = UI_MID;
#endif
#if UI_SB_MUTANT == 9                               /* Bluetooth pushes GPS off a full bar instead of yielding */
    if (n == UI_SB_RIGHT_MAX && st->bt) out[n - 1] = (ui_sb_icon){ &SPR_BT, UI_MID, UI_MID };
#endif
#if UI_SB_MUTANT == 13                              /* Auto drawn in the level's own colour: Auto looks like a fixed level */
    if (st->pwr && st->pwr_auto) { static const uint8_t C[5] = { UI_MID, UI_MID, UI_HI, UI_WHT, UI_AMB }; out[0].col = out[0].alt = C[st->pwr - 1u]; }
#endif
#if UI_SB_MUTANT == 14                              /* the badge dropped */
    if (st->pwr && n) { for (unsigned i = 1; i < n; i++) out[i - 1] = out[i]; n--; }
#endif
#if UI_SB_MUTANT == 3                               /* "nothing happening" still drawn */
    if (st->data == UI_DATA_IDLE && n < UI_SB_RIGHT_MAX) out[n++] = (ui_sb_icon){ &SPR_DATA_TX, UI_DIM, UI_DIM };
#endif
    return n; }
static uint8_t mut_lvl(uint8_t level, uint16_t cv){
#if UI_SB_MUTANT == 6                               /* level rises WITHOUT the +0.10 V hysteresis */
    if (level < 3u && cv >= g_batt_thr[level]) return (uint8_t)(level + 1u);
#endif
    return batt_level_step(level, cv); }
static uint8_t mut_low(uint8_t low, uint16_t cv){
#if UI_SB_MUTANT == 7                               /* the low latch ignores its 609 clearing band */
    return (uint8_t)(cv < BATT_LOW_CV); (void)low;
#endif
    return batt_low_step(low, cv); }
static uint8_t mut_hopq(uint16_t dlv, uint16_t dec){
#if UI_SB_MUTANT == 4                               /* too little evidence judged CLEAN */
    if (dlv < UI_HOPQ_MIN) return 1u;
#endif
    return ui_hopq_class(dlv, dec); }
#define ui_sb_left  mut_left
#define ui_sb_right mut_right
#define ui_hopq_class mut_hopq
#define batt_level_step mut_lvl
#define batt_low_step mut_low
#endif

static int fails;
#define CK(c, m) do { int x_ = (c); printf("  [%s] %s\n", x_ ? "PASS" : "FAIL", m); if (!x_) fails++; } while (0)

static ui_status base(void){
    ui_status s; memset(&s, 0, sizeof s); s.enc = 1; s.hop = 1; s.sync = UI_SYNC_OK; s.name = "R-5E6F"; return s;
}
static int has(const ui_sb_icon *v, unsigned n, const ui_sprite *sp){ for (unsigned i = 0; i < n; i++) if (v[i].s == sp) return 1; return 0; }
static int pulses_never_hide(const ui_sb_icon *v, unsigned n){
    for (unsigned i = 0; i < n; i++) if (v[i].alt == UI_BG || v[i].col == UI_BG) return 0;
    return 1;
}

int main(void){
    printf("=== uistatushost: status-bar decisions (#248) ===\n");
    ui_sb_icon L[UI_SB_LEFT_MAX], R[UI_SB_RIGHT_MAX]; unsigned nl, nr; ui_status s;

    s = base(); nl = ui_sb_left(&s, L);
    CK(nl == 3 && L[0].s == &SPR_LOCK && L[0].col == UI_TEAL, "encrypted: a TEAL closed lock leads the left side");
    s.enc = 0; nl = ui_sb_left(&s, L);
    CK(L[0].s == &SPR_UNLOCK && L[0].col == UI_AMB && L[0].alt != L[0].col, "CLEAR: an open lock, AMBER, pulsing");
    CK(!has(L, nl, &SPR_LOCK), "CLEAR never shows a closed lock");
    s = base(); s.hop = 0; nl = ui_sb_left(&s, L);
    CK(L[1].s == &SPR_HOP && L[1].col == UI_DIM, "hopping off: the hop icon stays, DIM");
    s = base(); s.sync = UI_SYNC_MASTER; nl = ui_sb_left(&s, L);  CK(L[2].s == &SPR_MASTER, "time master: the crown");
    s.sync = UI_SYNC_NONE; nl = ui_sb_left(&s, L);  CK(L[2].s == &SPR_SYNC && L[2].col == UI_AMB && L[2].alt != UI_AMB, "not synced: AMBER, pulsing");
    s.sync = UI_SYNC_OFF;  nl = ui_sb_left(&s, L);  CK(L[2].col == UI_DIM, "Time Sync off: DIM");

    s = base(); nr = ui_sb_right(&s, R);
    CK(nr == 0, "nothing happening: the right side is EMPTY (the bar shows news, not absences)");
    s.tx = 1; s.data = UI_DATA_WAIT; s.fault = 1; s.gps = UI_GPS_SEARCH; nr = ui_sb_right(&s, R);
    CK(nr == 4 && R[0].s == &SPR_TX && R[0].col == UI_RED, "everything at once fits, TX RED first");
    CK(has(R, nr, &SPR_WAIT) && has(R, nr, &SPR_FAULT) && has(R, nr, &SPR_GPS), "wait, fault and GPS all shown");
    s = base(); s.data = UI_DATA_TX; nr = ui_sb_right(&s, R); CK(nr == 1 && R[0].s == &SPR_DATA_TX && R[0].col == UI_BLUE, "a burst going out: blue up-arrow");
    s.data = UI_DATA_RX; nr = ui_sb_right(&s, R);             CK(nr == 1 && R[0].s == &SPR_DATA_RX && R[0].col == UI_BLUE, "a burst coming in: blue down-arrow");
    s.data = UI_DATA_WAIT; nr = ui_sb_right(&s, R);           CK(nr == 1 && R[0].s == &SPR_WAIT && R[0].alt != R[0].col, "waiting for a reply: blue hourglass, pulsing");
    s = base(); s.gps = UI_GPS_FIX; nr = ui_sb_right(&s, R);  CK(nr == 1 && R[0].s == &SPR_GPS && R[0].col == UI_HI, "GPS fix: green pin");
    s.gps = UI_GPS_SEARCH; nr = ui_sb_right(&s, R);           CK(R[0].col == UI_AMB && R[0].alt != UI_AMB, "GPS searching: amber, pulsing");
    s.gps = UI_GPS_OFF; nr = ui_sb_right(&s, R);              CK(nr == 0, "GPS off: no pin at all");

    { int ok = 1;                                  /* every reachable state: no pulse hides its icon */
      for (int e = 0; e < 2; e++) for (int sy = 0; sy < 4; sy++) for (int d = 0; d < 4; d++) for (int g = 0; g < 3; g++) {
          s = base(); s.enc = (uint8_t)e; s.sync = (uint8_t)sy; s.data = (uint8_t)d; s.gps = (uint8_t)g; s.tx = 1; s.fault = 1;
          nl = ui_sb_left(&s, L); nr = ui_sb_right(&s, R);
          if (!pulses_never_hide(L, nl) || !pulses_never_hide(R, nr) || nl > UI_SB_LEFT_MAX || nr > UI_SB_RIGHT_MAX) ok = 0; }
      CK(ok, "★ in all 96 states a pulse only changes colour — no icon ever blinks to nothing"); }

    /* the stock S-meter: bars = thresholds anchor+0/5/10/15 met; 0 unless receiving; 20-sample hold */
    CK(ui_sig_bars(-1) == 0 && ui_sig_bars(0) == 1 && ui_sig_bars(4) == 1 && ui_sig_bars(5) == 2 &&
       ui_sig_bars(10) == 3 && ui_sig_bars(14) == 3 && ui_sig_bars(15) == 4 && ui_sig_bars(80) == 4,
       "★ #253 stock thresholds: anchor+0/+5/+10/+15 -> 1/2/3/4 bars, below the anchor 0");
    { ui_smeter m = {0, 0};
      CK(ui_smeter_step(&m, 31, 0, 20u) == 0, "★ #253 NOT receiving: 0 bars even at R-5E6F's idle floor (+31)");
      CK(ui_smeter_step(&m, 31, 1, 20u) == 4, "receiving at +31: 4 bars at once (a rise shows immediately)");
      { unsigned k, held = 1; for (k = 0; k < 19u; k++) if (ui_smeter_step(&m, 6, 1, 20u) != 4) held = 0;
        CK(held, "★ #253 a fall is HELD for 19 lower samples");
        CK(ui_smeter_step(&m, 6, 1, 20u) == 2, "★ #253 ... and drops on the 20th (to 2 bars at +6)"); }
      (void)ui_smeter_step(&m, 31, 1, 20u); (void)ui_smeter_step(&m, 6, 1, 20u);
      CK(ui_smeter_step(&m, 31, 1, 20u) == 4 && m.low_n == 0, "an equal/higher sample resets the hold count");
      CK(ui_smeter_step(&m, 31, 0, 20u) == 0, "★ #253 the call ends: bars clear at once"); }
    /* the hold length is the S-Meter setting; and DMR's 30 ms on / 30 ms off slot, sampled every 10 ms as the stock firmware
     * does, must not drop the bars (an oscillating meter) under Stock — while Raw shows every sample. */
    { ui_smeter m = {0, 0}; unsigned k, steady = 1, moved = 0;
      for (k = 0; k < 600u; k++) { int16_t rel = ((k / 3u) & 1u) ? 2 : 31;   /* 3 samples on, 3 off */
                                   if (ui_smeter_step(&m, rel, 1, g_ui_smeter_hold[UI_SMETER_STOCK]) != 4) steady = 0; }
      CK(steady, "★ #273 Stock: a TDMA call sampled at ~10 ms holds 4 bars steady");
      ui_smeter r = {0, 0};
      for (k = 0; k < 60u; k++) { int16_t rel = ((k / 3u) & 1u) ? 2 : 31;
                                  if (ui_smeter_step(&r, rel, 1, g_ui_smeter_hold[UI_SMETER_RAW]) != 4) moved = 1; }
      CK(moved, "★ #273 Raw: no hold — the off-slot samples show");
      CK(g_ui_smeter_hold[UI_SMETER_STOCK] == 20u, "★ #273 Stock hold is stock's 20 samples (its hold counter > 0x13)");
      ui_relhold h = {0, 0};
      for (k = 0; k < 600u; k++) (void)ui_relhold_step(&h, ((k / 3u) & 1u) ? 2 : 31, 20u);
      CK(h.shown == 31, "★ #273 the RX bar's held value stays at the slot peak under Stock"); }
    /* the main screen's RX bar is on the same dB scale as the bars and the "+NN" beside it */
    CK(ui_rx_bar(9, 13) <= 1, "★ #264 the idle floor (+9) is at most one RX-bar segment");
    CK(ui_rx_bar(30, 13) < 13 / 2u + 1u, "★ #264 +30 is under half the RX bar, as 2 bars is");
    CK(ui_rx_bar(-5, 13) == 0 && ui_rx_bar(UI_SIG_SPAN, 13) == 13 && ui_rx_bar(200, 13) == 13, "RX bar clamps at 0 and full span");
    { unsigned prev = 0, mono = 1; for (int v = -10; v <= 120; v++) { unsigned x = ui_rx_bar((int16_t)v, 13); if (x < prev) mono = 0; prev = x; }
      CK(mono, "RX bar never falls as the signal rises"); }
    { int mono = 1; for (int v = -20; v < 120; v++) if (ui_sig_bars((int16_t)(v + 1)) < ui_sig_bars((int16_t)v)) mono = 0;
      CK(mono, "bars never fall as the signal rises"); }

    /* hop-channel quality */
    CK(ui_hopq_class(0, 0) == 0 && ui_hopq_class(9, 9) == 0, "under 10 deliveries is NOT judged (unused, never 'clean')");
    CK(ui_hopq_class(10, 10) == 1 && ui_hopq_class(100, 70) == 1, "70 % or more decoded is clean");
    CK(ui_hopq_class(100, 69) == 2 && ui_hopq_class(40, 3) == 2, "under 70 % decoded is POOR");
    CK(ui_hopq_class(65535, 65535) == 1, "saturated counters do not overflow the comparison");

    /* battery — the stock D878 gauge (batt.h) and its icon */
    CK(batt_level_init(640) == 0 && batt_level_init(700) == 2 && batt_level_init(800) == 3,
       "★ #275 boot level = how many of 6.45/6.85/7.45 V the reading reaches");
    CK(batt_level_step(1, 690) == 1 && batt_level_step(1, 695) == 2, "★ #275 a level RISES only at threshold + 0.10 V");
    CK(batt_level_step(2, 685) == 2 && batt_level_step(2, 684) == 1, "★ #275 ... and FALLS just below the lower threshold");
    CK(batt_level_step(3, 650) == 2, "★ #275 one step per reading, never a jump");
    CK(batt_low_step(0, 600) == 1 && batt_low_step(1, 605) == 1 && batt_low_step(1, 610) == 0,
       "★ #275 low battery < 6.01 V, held until > 6.09 V (stock's band)");
    s = base(); s.batt = 4; nr = ui_sb_right(&s, R);
    CK(nr >= 1 && R[0].s == &SPR_BATT3 && R[0].col == UI_HI && R[0].alt == UI_HI, "★ #275 full battery: 3 bars, green, nearest the clock");
    s = base(); s.batt = 2; nr = ui_sb_right(&s, R);
    CK(nr >= 1 && R[0].s == &SPR_BATT1 && R[0].col == UI_AMB, "★ #275 level 1: amber");
    s = base(); s.batt = 1; s.batt_low = 1; nr = ui_sb_right(&s, R);
    CK(nr >= 1 && R[0].s == &SPR_BATT0 && R[0].col == UI_RED && R[0].alt != UI_RED && R[0].alt != UI_BG,
       "★ #275 LOW: empty battery pulsing red/white — never hidden");
    s = base(); s.batt = 0; nr = ui_sb_right(&s, R);
    CK(nr == 0 || (R[0].s != &SPR_BATT0 && R[0].s != &SPR_BATT1 && R[0].s != &SPR_BATT2 && R[0].s != &SPR_BATT3),
       "★ #275 no reading yet: no battery icon (it would assert a level nothing measured)");

    /* Bluetooth: absent when off, grey when on, blue when a headset is connected, grey/white while starting; last on the
     * right, and on a full bar it is the one that yields. */
    s = base(); s.bt = UI_BT_NONE; nr = ui_sb_right(&s, R); CK(!has(R, nr, &SPR_BT), "★ #276 Bluetooth off / not fitted: no icon");
    s = base(); s.bt = UI_BT_ON;   nr = ui_sb_right(&s, R); CK(nr == 1 && R[0].s == &SPR_BT && R[0].col == UI_MID && R[0].alt == UI_MID, "★ #276 on, nobody connected: grey");
    s = base(); s.bt = UI_BT_CONN; nr = ui_sb_right(&s, R); CK(nr == 1 && R[0].s == &SPR_BT && R[0].col == UI_BLUE, "★ #276 headset connected: blue");
    s = base(); s.bt = UI_BT_STARTING; nr = ui_sb_right(&s, R); CK(nr == 1 && R[0].alt != R[0].col && R[0].alt != UI_BG, "★ #276 starting: pulses, never hidden");
    s = base(); s.batt = 4; s.tx = 1; s.data = UI_DATA_WAIT; s.fault = 1; s.gps = UI_GPS_FIX; s.bt = UI_BT_CONN; nr = ui_sb_right(&s, R);
    CK(nr == UI_SB_RIGHT_MAX && has(R, nr, &SPR_GPS) && !has(R, nr, &SPR_BT), "★ #276 a full bar: Bluetooth yields, GPS stays");
    s.gps = UI_GPS_OFF; nr = ui_sb_right(&s, R);
    CK(nr == UI_SB_RIGHT_MAX && R[nr - 1].s == &SPR_BT, "★ #276 ... and takes the last place once there is room");

    /* the Tx power badge: nearest the clock, always once known, the level's letter in its colour; under Auto the same letter
     * in teal (the level Auto chose, at all times) */
    { static const ui_sprite *const P[5] = { &SPR_PWR_VLOW, &SPR_PWR_LOW, &SPR_PWR_MID, &SPR_PWR_HIGH, &SPR_PWR_TURBO };
      static const uint8_t C[5] = { UI_MID, UI_MID, UI_HI, UI_WHT, UI_AMB };
      int ok = 1;
      for (unsigned l = 1; l <= 5u; l++) {
          s = base(); s.pwr = (uint8_t)l; s.batt = 4; nr = ui_sb_right(&s, R);
          if (!(nr == 2 && R[0].s == P[l - 1u] && R[0].col == C[l - 1u] && R[0].alt == R[0].col)) ok = 0;
          s.pwr_auto = 1; nr = ui_sb_right(&s, R);
          if (!(nr == 2 && R[0].s == P[l - 1u] && R[0].col == UI_TEAL && R[0].alt == UI_TEAL)) ok = 0;
      }
      CK(ok, "★ #448 every level: its own letter nearest the clock, in its colour, steady; Auto = the same letter in TEAL");
      s = base(); s.pwr = 0; nr = ui_sb_right(&s, R);
      CK(nr == 0, "★ #448 power not yet known: no badge (never a guessed one)");
      s = base(); s.pwr = 4; s.batt = 4; s.tx = 1; s.data = UI_DATA_WAIT; s.fault = 1; s.gps = UI_GPS_FIX; s.bt = UI_BT_CONN; nr = ui_sb_right(&s, R);
      CK(nr == UI_SB_RIGHT_MAX && R[0].s == &SPR_PWR_HIGH && has(R, nr, &SPR_TX) && has(R, nr, &SPR_FAULT) && !has(R, nr, &SPR_GPS)
         && !has(R, nr, &SPR_BT), "★ #448 a full bar keeps the badge, TX and the fault; GPS and Bluetooth yield"); }

    /* the burst-FH screen: hop rate, the held frequency, the strip */
    { ui_hoprate r; memset(&r, 0, sizeof r);
      CK(T_RATE(&r, 1000, 0, 0) == 0, "★ #437 not live: rate 0 (READY)");
      CK(T_RATE(&r, 1000, 5, 1) == 0 && T_RATE(&r, 1900, 20, 1) == 0, "★ #437 the first second of a call reads 0 (not yet measured)");
      CK(T_RATE(&r, 2000, 22, 1) == 17, "★ #437 17 retunes in 1.000 s = 17 HOPS/S (E1)");
      CK(T_RATE(&r, 2500, 30, 1) == 17, "the rate holds between measurements");
      CK(T_RATE(&r, 3000, 30, 1) == 8, "★ #437 8 in the next second = 8 (E2), measured, not assumed");
      CK(T_RATE(&r, 3100, 30, 0) == 0, "★ #437 the call ends: rate 0 at once — never the last call's value");
      CK(T_RATE(&r, 4000, 0, 1) == 0 && T_RATE(&r, 5000, 16, 1) == 16, "a new call measures afresh from its own count");
      memset(&r, 0, sizeof r); (void)T_RATE(&r, 0xFFFFFF00u, 0xFFFFFFF0u, 1);
      CK(T_RATE(&r, 0xFFFFFF00u + 1000u, 0xFFFFFFF0u + 17u, 1) == 17, "the rate survives a ms and a count wrap"); }
    { ui_khzhold h; memset(&h, 0, sizeof h);
      CK(T_HOLD(&h, 100, 452120, 250) == 452120, "★ #437 the first frequency shows at once");
      CK(T_HOLD(&h, 160, 431040, 250) == 452120 && T_HOLD(&h, 340, 401280, 250) == 452120, "★ #437 hops inside 250 ms do not change the digits");
      CK(T_HOLD(&h, 350, 466600, 250) == 466600, "★ #437 ...the next one after 250 ms does (four readable values a second)"); }
    CK(T_BSX(0, 2000, 60) == 0 && T_BSX(1999, 2000, 60) == 59, "★ #437 strip: first channel at the left edge, last at the right");
    CK(T_BSX(5000, 2000, 60) == 59, "★ #437 an index past the set clamps to the right edge (never outside the strip)");
    CK(T_BSX(0, 1, 60) == 30 && T_BSX(7, 0, 60) == 30, "a one-channel (or empty) set sits in the middle");
    CK(T_BSX(1519, 3520, 60) == 25 && T_BSX(1520, 3520, 60) == 25, "★ #437 two bands by INDEX: VHF's 1520 then UHF's 2000, no gap between");

    printf("\n%s (%d failures)\n", fails ? "UISTATUSHOST FAILED" : "UISTATUSHOST OK", fails);
    return fails ? 1 : 0;
}

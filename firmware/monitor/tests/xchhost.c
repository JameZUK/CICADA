/* xchhost — host self-check of ctl_xch.inc.c, the one keyer for control exchanges.
 *
 * The engine's contract, each property pinned against the real source (included below) on a simulated k_ticks clock:
 *   · a request keys nothing — only xch_service() keys, one over per call, inside ctlb_key_begin/end;
 *   · the first airing waits `delay_ms`; the next waits `gap` after the airing ends; `tries` bounds it;
 *   · `stop` retires a job before it keys — also while it is waiting out a gap;
 *   · PTT overrides: a refused key bracket (keyed PA / received call) defers, never keys over it;
 *   · power: an explicit level stays put; XCH_PWR_POLICY ramps one level per airing (ctlb_level_for);
 *   · a new request replaces the owner's job (the stock firmware's one send slot); tries 0 cancels;
 *   · a build of 0 bytes retires the job without keying;
 *   · `sent` sees each airing's result before the next gap is sized (so a measured gap is current).
 * Every check here has been fault-injected against ctl_xch.inc.c (see the Makefile note). */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define MON_HOST_BUILD 1
static volatile uint32_t k_ticks = 5000u;
static volatile int      k_started = 1;
static uint32_t g_menu_ms = 0u;
static uint32_t g_dmr_id = 1234u;
static void puts_(const char *s) { (void)s; }
static void putdec(uint32_t v)   { (void)v; }

#define CTLB_MAX_MSG 64u
#define MON_UNIT_CTLBURSTTX 1
static int      g_busy;                    /* 1 = a keyed PA / a call being received */
static unsigned g_depth, g_unbracketed, g_tx, g_tx_len;
static uint8_t  g_tx_lvl, g_tx_first;
static uint32_t g_tx_start[16], g_tx_end[16];
static uint32_t g_air = 1000u;
static uint8_t g_mode;                      /* the firmware's bracket defers outside DMR */
static int  ctlb_key_begin(void) { if (g_busy || g_mode != 2u) return 0; g_depth++; return 1; }
static void ctlb_key_end(void)   { g_depth--; }
#include "txpower.h"
static uint8_t ctlb_level_for(uint8_t step) { return pwr_ramp_level(0u, step); }   /* the one rule, AUTO */
/* the engine's one send takes the over-power code (0 / level+1 / PL1_PAIR|e8); the stub keeps g_tx_lvl as the level for a
 * level code (so every level check reads unchanged) and the raw code for a pairing rung */
static int ctlb_tx_message_pl1(const uint8_t *m, unsigned l, uint32_t d, uint32_t s, int g, uint8_t pl1)
{ uint8_t pl = (pl1 & PL1_PAIR_F) ? pl1 : (uint8_t)(pl1 - 1u);
  (void)d; (void)s; (void)g;
  if (!g_depth) g_unbracketed++;
  if (g_tx < 16u) g_tx_start[g_tx] = k_ticks;
  k_ticks += g_air;
  if (g_tx < 16u) g_tx_end[g_tx] = k_ticks;
  g_tx++; g_tx_len = l; g_tx_lvl = pl; g_tx_first = m[0];
  return 1; }

/* the channel-activity record ctl_xch reads for background jobs (rf/sct/mode_dmr in firmware) */
static volatile uint8_t  g_tx_active;
static volatile uint32_t g_pahot_seq;
static uint32_t          g_radio_dlv_ms;
static int               g_rx_call;
static int radio_rx_call_active(void) { return g_rx_call; }
static uint16_t          g_cd_0d_n;           /* the 0x0d end-of-call count (voice.inc.c in firmware) */
enum { MODE_OFF = 0, MODE_ANALOG, MODE_DMR, MODE_DPMR };   /* sct.inc.c's personality */
static int g_host_pairing;                 /* pair_wire's pair_low_power(): a pairing exchange is running */
static int pair_low_power(void) { return g_host_pairing; }
/* the engine's bulk send (#129): counted and forwarded to the send above */
static unsigned g_host_bulk_tx; static const struct ctlb_bulk_tail *g_host_bulk_last;
static int ctlb_tx_message_bulk(const uint8_t *m, unsigned l, uint32_t d, uint32_t s, int g, uint8_t pl1,
                                const struct ctlb_bulk_tail *bt)
{ g_host_bulk_tx++; g_host_bulk_last = bt; return ctlb_tx_message_pl1(m, l, d, s, g, pl1); }
static int ctlb_tx_frame(const uint8_t *m, unsigned l, uint32_t d, uint32_t s, int g, uint8_t pl1,
                         const struct ctlb_bulk_tail *bt, uint8_t ns, uint8_t air)
{ (void)ns; (void)air; return bt ? ctlb_tx_message_bulk(m, l, d, s, g, pl1, bt) : ctlb_tx_message_pl1(m, l, d, s, g, pl1); }
#ifndef XCH_SRC
#define XCH_SRC "ctl_xch.inc.c"
#endif
#include XCH_SRC

static int fails;
#define CK(c, ...) do{ if(!(c)){ printf("  FAIL %s:%d ", __func__, __LINE__); \
                                 printf(__VA_ARGS__); printf("\n"); fails++; } }while(0)

static uint8_t  g_tag = 0xA1u;
static unsigned g_built, g_sent_cb;
static int      g_stop_now;
static uint32_t g_gap_ms = 3000u, g_sent_air_seen, g_gap_saw_air;
static uint16_t g_last_try = 0xFFFFu;
static unsigned b_msg(uint8_t *m, uint8_t lvl, uint16_t t) { (void)lvl; g_last_try = t; g_built++; m[0] = g_tag; m[1] = 0x55u; return 10u; }
static unsigned b_nil(uint8_t *m, uint8_t lvl, uint16_t t) { (void)m; (void)lvl; (void)t; g_built++; return 0u; }
static int      s_stop(void) { return g_stop_now; }
static uint32_t gap(void) { g_gap_saw_air = g_sent_air_seen; return g_gap_ms; }
static void     sent(int ok, uint32_t air, uint8_t lvl) { (void)ok; (void)lvl; g_sent_cb++; g_sent_air_seen = air; }

static void reset(void)
{ memset(g_xch, 0, sizeof g_xch); memset(g_xch_st, 0, sizeof g_xch_st);
  memset((void *)g_xch_req_pend, 0, sizeof g_xch_req_pend);
  g_busy = 0; g_depth = 0; g_unbracketed = 0; g_tx = 0; g_built = 0; g_sent_cb = 0; g_stop_now = 0;
  g_gap_ms = 3000u; g_air = 1000u; g_tag = 0xA1u; g_sent_air_seen = 0; g_gap_saw_air = 0;
  g_tx_active = 0; g_rx_call = 0; g_radio_dlv_ms = 0; k_started = 1; g_xch_busy_at = k_ticks; g_cd_0d_n = 7u; g_mode = MODE_DMR;
  g_host_pairing = 0; }
static xch_spec spec(uint16_t tries, uint8_t pwr)
{ xch_spec s; memset(&s, 0, sizeof s);
  s.build = b_msg; s.stop = s_stop; s.gap = gap; s.sent = sent; s.dst = 9u; s.group = 1u; s.pwr = pwr; s.tries = tries;
  return s; }
static void run_for(uint32_t ms)
{ uint32_t end = k_ticks + ms; while ((int32_t)(k_ticks - end) < 0) { xch_service(); k_ticks += 10u; } }

static void t_request_keys_nothing(void)
{
    xch_spec s = spec(1u, 0u);
    reset();
    xch_request(XCH_PAIR_OFFER, &s);
    CK(g_tx == 0 && g_built == 0, "a request must key nothing and build nothing");
    CK(xch_busy(XCH_PAIR_OFFER), "a pending request counts as busy");
    CK(g_xch_crit_depth == 0, "the mailbox critical section is balanced");
    xch_service();
    CK(g_tx == 1 && g_tx_len == 10u && g_tx_first == 0xA1u, "the service airs the built bytes (tx=%u)", g_tx);
    CK(g_unbracketed == 0 && g_depth == 0, "keyed inside ctlb_key_begin/end, balanced");
    CK(!xch_busy(XCH_PAIR_OFFER) && g_xch_st[0].finished == 1, "a one-shot finishes");
}

static void t_delay_gap_tries(void)
{
    xch_spec s = spec(3u, 0u);
    uint32_t t0;
    reset();
    s.delay_ms = 2000u;
    xch_request(XCH_PAIR_OFFER, &s);
    t0 = k_ticks;
    run_for(20000u);
    CK(g_tx == 3, "exactly `tries` airings, got %u", g_tx);
    CK(g_last_try == 2u, "the builder is told which try it builds (last = %u)", g_last_try);
    CK(g_tx_start[0] - t0 >= 2000u, "the first airing waits delay_ms (%u)", g_tx_start[0] - t0);
    CK(g_tx_start[1] - g_tx_end[0] >= 3000u && g_tx_start[1] - g_tx_end[0] < 3100u,
       "the gap runs from the END of the airing (%u)", g_tx_start[1] - g_tx_end[0]);
    CK(g_sent_cb == 3, "sent() once per airing");
    CK(g_gap_saw_air == g_air, "★ the gap is sized AFTER sent() saw this airing (saw %u)", g_gap_saw_air);
}

static void t_stop(void)
{
    xch_spec s = spec(10u, 0u);
    reset();
    xch_request(XCH_PAIR_OFFER, &s);
    run_for(100u);
    CK(g_tx == 1, "first airing");
    g_stop_now = 1;                               /* the exchange completed during the gap */
    run_for(30000u);
    CK(g_tx == 1, "★ stop retires the job while it waits — no further airing (tx=%u)", g_tx);
    CK(g_xch_st[0].stopped == 1 && !xch_busy(XCH_PAIR_OFFER), "counted as stopped");
}

static void t_ptt_defers(void)
{
    xch_spec s = spec(1u, 0u);
    reset();
    g_busy = 1;
    xch_request(XCH_PAIR_REPLY, &s);
    run_for(500u);
    CK(g_tx == 0, "★ a refused key bracket must DEFER, never key (tx=%u)", g_tx);
    CK(g_xch_st[XCH_PAIR_REPLY].deferred > 0, "counted as deferred");
    CK(xch_busy(XCH_PAIR_REPLY), "and the job is still there");
    g_busy = 0;
    run_for(100u);
    CK(g_tx == 1, "aired once the bracket is free");
}

static void t_power(void)
{
    xch_spec s = spec(6u, XCH_PWR_POLICY);
    uint8_t lv[6]; unsigned i = 0;
    reset();
    g_gap_ms = 100u;
    xch_request(XCH_PAIR_OFFER, &s);
    while (g_tx < 6u && i < 100000u) { unsigned before = g_tx; xch_service(); if (g_tx != before) lv[g_tx - 1u] = g_tx_lvl; k_ticks += 10u; i++; }
    CK(g_tx == 6, "six airings");
    CK(lv[0] == PWR_VLOW && lv[1] == PWR_LOW && lv[2] == PWR_MID && lv[3] == PWR_HIGH && lv[4] == PWR_TURBO
       && lv[5] == PWR_TURBO,
       "★ #243 POLICY ramps Very Low first, one level per airing, capped at Turbo (%u %u %u %u %u %u)",
       lv[0], lv[1], lv[2], lv[3], lv[4], lv[5]);
    reset();
    s = spec(3u, PWR_MID); g_gap_ms = 100u;
    xch_request(XCH_PAIR_OFFER, &s);
    run_for(5000u);
    CK(g_tx == 3 && g_tx_lvl == PWR_MID, "★ an EXPLICIT level stays put (last lvl %u)", g_tx_lvl);
    /* XCH_PWR_UPTO(max): Very Low first, one level up per airing, never above max (pairing = UPTO(Low)) */
    { uint8_t lu[4]; i = 0;
      reset();
      s = spec(4u, XCH_PWR_UPTO(PWR_LOW)); g_gap_ms = 100u;
      xch_request(XCH_PAIR_OFFER, &s);
      while (g_tx < 4u && i < 100000u) { unsigned before = g_tx; xch_service(); if (g_tx != before) lu[g_tx - 1u] = g_tx_lvl; k_ticks += 10u; i++; }
      CK(g_tx == 4 && lu[0] == PWR_VLOW && lu[1] == PWR_LOW && lu[2] == PWR_LOW && lu[3] == PWR_LOW,
         "★ #243 UPTO(Low) = Very Low, then Low, never above (%u %u %u %u)", lu[0], lu[1], lu[2], lu[3]);
      { const xch_stat *st = &g_xch_st[XCH_PAIR_OFFER];   /* the report's per-airing history matches */
        CK(st->nhist == 4u && st->hist[0] == PWR_VLOW && st->hist[1] == PWR_LOW && st->hist[3] == PWR_LOW,
           "★ #233 the job's level history records the ramp (n=%u: %u %u ...)", st->nhist, st->hist[0], st->hist[1]); }
      CK(xch_level(XCH_PWR_UPTO(PWR_HIGH), 2u) == PWR_MID && xch_level(XCH_PWR_UPTO(PWR_HIGH), 9u) == PWR_HIGH
         && xch_level(XCH_PWR_UPTO(7u), 9u) == PWR_TURBO && xch_level(9u, 0u) == PWR_TURBO,
         "★ #243 xch_level: UPTO climbs to its cap; an out-of-range cap or level clamps to Turbo"); }
    /* XCH_PWR_PAIR (every pairing frame): each airing keys the next rung of the pairing ladder — a fraction of Very Low,
     * never a user level — and the report's history shows the rungs (E..H). */
    { uint8_t lp[6]; i = 0;
      reset();
      s = spec(6u, XCH_PWR_PAIR); g_gap_ms = 100u;
      xch_request(XCH_PAIR_OFFER, &s);
      while (g_tx < 6u && i < 100000u) { unsigned before = g_tx; xch_service(); if (g_tx != before) lp[g_tx - 1u] = g_tx_lvl; k_ticks += 10u; i++; }
      { int ok = g_tx == 6; unsigned k;
        for (k = 0; ok && k < 6u; k++) ok = lp[k] == pair_pl1((uint16_t)k) && (lp[k] & PL1_PAIR_F);
        CK(ok, "★ #305 PAIR: every airing keys the ladder rung for its try (%02x %02x %02x %02x %02x %02x)",
           lp[0], lp[1], lp[2], lp[3], lp[4], lp[5]); }
      { const xch_stat *st = &g_xch_st[XCH_PAIR_OFFER];
        CK(st->nhist == 6u && st->hist[0] == pair_pl1(0) && st->hist[3] == pair_pl1(3),
           "★ #305 the history records the rung codes (%02x %02x ...)", st->hist[0], st->hist[1]); }
      CK(xch_level(XCH_PWR_PAIR, 3u) == PWR_VLOW, "★ #305 a rung reports the Very Low class to build/sent"); }
}

/* The pairing ladder climbs while unanswered, then starts again (txpower.h). Window 0 = the base ladder (fractions of Very
 * Low); each further sweep of PAIR_RUNGS airings moves the top one level up, to the channel's power, and wraps. With
 * nothing above Very Low it is exactly the base ladder. Numbers: a cal where Very Low = Low = 42, Mid 70, High 98. */
static void t_pair_climb(void)
{
    static const uint8_t L[PWR_LEVELS] = { 42u, 42u, 70u, 98u, 125u };
    uint8_t t[PWR_LEVELS + 1u]; unsigned n, k; int ok;
    n = pair_win_tops(t, L, 42u);
    CK(n == 1u && t[0] == 42u, "★ #464 channel at Low (= Very Low): ONE window, no climb (n=%u)", n);
    for (ok = 1, k = 0; k < 80u; k++) ok = ok && pair_win_apc(t, n, pair_pl1((uint16_t)k)) == pair_apc(42u, pair_rung_8ths((uint16_t)k));
    CK(ok, "★ #464 ...and every airing keys exactly the #305 rung");
    n = pair_win_tops(t, L, 98u);
    CK(n == 3u && t[0] == 42u && t[1] == 70u && t[2] == 98u, "★ #464 channel at High: windows 42 70 98 (n=%u: %u %u %u)", n, t[0], t[1], t[2]);
    { uint8_t a3 = pair_win_apc(t, n, pair_pl1(3u)), a7 = pair_win_apc(t, n, pair_pl1(7u)), a11 = pair_win_apc(t, n, pair_pl1(11u)),
              a12 = pair_win_apc(t, n, pair_pl1(12u)), a6 = pair_win_apc(t, n, pair_pl1(6u));
      CK(a3 == 42u && a7 == 70u && a11 == 98u, "★ #464 each sweep's top rung is its window's top (%u %u %u)", a3, a7, a11);
      CK(a6 == 43u && a6 > 42u, "★ #464 sweep 1 keys ABOVE Very Low (5/8 of 70 = %u)", a6);
      CK(a12 == pair_apc(42u, 6u), "★ #464 after the top it starts again at window 0 (%u)", a12); }
    for (ok = 1, k = 0; k < 80u; k++) ok = ok && pair_win_apc(t, n, pair_pl1((uint16_t)k)) <= 98u;
    CK(ok, "★ #464 never above the channel's power");
    n = pair_win_tops(t, L, 56u);
    CK(n == 2u && t[1] == 56u, "★ #464 a power between levels is the last top (bench txapc=link 56: n=%u top %u)", n, t[n - 1u]);
    n = pair_win_tops(t, L, 30u);
    CK(n == 1u && t[0] == 42u, "★ #464 a power under Very Low leaves the #305 ladder as it was (n=%u)", n);
    { static const uint8_t M[PWR_LEVELS] = { 29u, 35u, 35u, 60u, 80u };   /* a measured Very Low under Low */
      n = pair_win_tops(t, M, 35u);
      CK(n == 2u && t[0] == 29u && t[1] == 35u, "★ #464 measured Very Low 29, channel Low 35: climbs to Low (n=%u)", n); }
    CK(pl1_pair_sweep(pair_pl1((uint16_t)(PAIR_RUNGS * PAIR_SWEEPS))) == 0u && pl1_pair_sweep(pair_pl1(4u)) == 1u
       && pl1_pair_e8(pair_pl1(4u)) == 6u && (pair_pl1(4u) & PL1_PAIR_F), "★ #464 the sweep rides bits 4..6 beside e8 and wraps");
    CK(pair_win_apc(t, 0u, pair_pl1(0u)) == 0u, "★ #464 no windows -> the PA stays off");
}

static void t_replace_cancel_nil(void)
{
    xch_spec s = spec(5u, 0u);
    reset();
    xch_request(XCH_PAIR_OFFER, &s);
    run_for(100u);
    CK(g_tx == 1, "first airing");
    g_tag = 0xB2u; s.tries = 1u;
    xch_request(XCH_PAIR_OFFER, &s);              /* a new request REPLACES the job */
    run_for(100u);
    CK(g_tx == 2 && g_tx_first == 0xB2u, "the replacement airs at once (tx=%u)", g_tx);
    run_for(20000u);
    CK(g_tx == 2, "and the old job's remaining tries are gone (tx=%u)", g_tx);
    reset();
    s = spec(5u, 0u);
    xch_request(XCH_PAIR_OFFER, &s);
    run_for(100u);                                /* live, one airing made */
    xch_cancel(XCH_PAIR_OFFER);
    CK(!xch_busy(XCH_PAIR_OFFER), "★ a PENDING cancel already reads not-busy (it replaces the live job)");
    run_for(20000u);
    CK(g_tx == 1 && !xch_busy(XCH_PAIR_OFFER), "★ tries 0 CANCELS — no airing after it (tx=%u)", g_tx);
    reset();
    s = spec(5u, 0u); s.build = b_nil;
    xch_request(XCH_PAIR_OFFER, &s);
    run_for(1000u);
    CK(g_tx == 0 && g_built == 1 && g_xch_st[0].buildnil == 1 && g_depth == 0,
       "a 0-byte build retires the job, keys nothing, releases the bracket");
}

static void t_one_over_per_tick(void)
{
    xch_spec a = spec(1u, 0u), b = spec(1u, 0u);
    reset();
    xch_request(XCH_PAIR_OFFER, &a);
    xch_request(XCH_PAIR_REPLY, &b);
    xch_service();
    CK(g_tx == 1, "★ ONE over per tick, so the other idle services get the thread back (tx=%u)", g_tx);
    xch_service();
    CK(g_tx == 2, "the second job airs on the next tick");
}

/* Background jobs: a job with quiet_ms airs only after the channel has been quiet that long; any activity (a key-down
 * seen as an un-key, a keyed PA, a received call, a delivery stamp) restarts the quiet; a waiting background job does not
 * hold up a foreground one; before the kernel runs, never. */
static void t_background(void)
{
    xch_spec bg = spec(1u, 0u), fg = spec(1u, 0u);
    uint32_t t0;
    reset();
    bg.quiet_ms = 5000u;
    xch_request(XCH_TIMEREQ, &bg);
    run_for(3000u);
    CK(g_tx == 0 && g_xch_st[XCH_TIMEREQ].waited > 0, "★ not quiet long enough -> waits (tx=%u)", g_tx);
    g_pahot_seq++;                                  /* an over ended (seen as an un-key) */
    t0 = k_ticks;
    run_for(4000u);
    CK(g_tx == 0, "★ an un-key RESTARTS the quiet (tx=%u)", g_tx);
    run_for(1500u);
    CK(g_tx == 1 && g_tx_start[0] - t0 >= 5000u, "aired once quiet 5 s after the un-key (%u ms)", g_tx_start[0] - t0);
    /* a received call, and a delivery stamp, each restart it; a keyed PA holds it at 0 */
    reset(); bg.quiet_ms = 2000u;
    xch_request(XCH_TIMEREQ, &bg);
    g_rx_call = 1; run_for(5000u); g_rx_call = 0;
    CK(g_tx == 0, "★ a received call keeps a background job waiting");
    run_for(1500u);
    g_radio_dlv_ms = k_ticks;                       /* a delivery, stamped by the RX thread (no call up now) */
    run_for(1500u);
    CK(g_tx == 0, "★ a later delivery stamp restarts the quiet");
    run_for(1000u);
    CK(g_tx == 1, "then it airs");
    reset(); bg.quiet_ms = 2000u;
    xch_request(XCH_TIMEREQ, &bg);
    run_for(1000u);
    g_radio_dlv_ms = k_ticks + 500u;                /* published between our reads: AHEAD of now */
    run_for(20u);
    CK(g_tx == 0, "★ a stamp ahead of now is activity, not a wrapped quiet (tx=%u)", g_tx);
    reset(); bg.quiet_ms = 1000u;
    xch_request(XCH_TIMEREQ, &bg);
    g_tx_active = 1; run_for(5000u); g_tx_active = 0;
    CK(g_tx == 0, "★ a keyed PA (PTT) holds it");
    /* a waiting background job does not block a foreground one */
    reset(); bg.quiet_ms = 60000u; g_pahot_seq++;
    xch_request(XCH_PAIR_OFFER, &bg);               /* slot 0: checked FIRST, so a wrong `return` would block */
    xch_request(XCH_TIMERESP, &fg);                 /* slot 5: the foreground job behind it */
    run_for(500u);
    CK(g_tx == 1 && xch_busy(XCH_PAIR_OFFER) && !xch_busy(XCH_TIMERESP),
       "★ the foreground job goes; the background one ahead of it keeps waiting (tx=%u)", g_tx);
    /* before the kernel: no common clock -> never quiet */
    reset(); k_started = 0; bg.quiet_ms = 10u;
    g_xch_busy_at = 0u; g_menu_ms = 1000000u;       /* pre-kernel clock: without the guard, "quiet" = 1000 s */
    xch_request(XCH_TIMEREQ, &bg);
    run_for(5000u);
    CK(g_tx == 0, "★ pre-kernel, a background job never airs");
    k_started = 1; g_menu_ms = 0u;
}

/* a reply (after_eoc) waits for the asker's end of call: a 0x0d after the request, never before it */
static void t_after_eoc(void)
{
    xch_spec s = spec(1u, 0u);
    reset();
    s.after_eoc = 1u;
    xch_request(XCH_PONG, &s);
    run_for(3000u);
    CK(g_tx == 0 && g_xch_st[XCH_PONG].eoc_wait > 0, "★ no 0x0d since the request: the reply must WAIT (tx=%u)", g_tx);
    g_cd_0d_n++;                                    /* the asker's carrier is gone */
    run_for(100u);
    CK(g_tx == 1, "★ the end of call releases the reply (tx=%u)", g_tx);
    /* ...but a reply whose end of call never comes is dropped, not aired at some unrelated later 0x0d */
    reset();
    s.after_eoc = 1u;
    xch_request(XCH_PONG, &s);
    run_for(XCH_EOC_MAX_MS + 2000u);
    CK(g_tx == 0 && g_xch_st[XCH_PONG].eoc_expired == 1u, "★ #316 C9 no end of call within the bound: DROPPED (expired=%u)",
       g_xch_st[XCH_PONG].eoc_expired);
    g_cd_0d_n++; run_for(500u);
    CK(g_tx == 0, "★ #316 C9 a much later, unrelated 0x0d airs nothing stale (tx=%u)", g_tx);
    reset();                                        /* a job without after_eoc is untouched by it */
    xch_request(XCH_PONG, &s);
    s.after_eoc = 0u; xch_request(XCH_PING, &s);
    run_for(500u);
    CK(g_tx == 1, "only the after_eoc job waits (tx=%u)", g_tx);
}

static void t_outside_dmr(void)
{   /* a job asked for outside DMR is closed (refused) — it must never wait and key on the return to DMR */
    xch_spec s = spec(3u, 0u);
    reset();
    g_mode = MODE_ANALOG;
    xch_request(XCH_PAIR_OFFER, &s);
    run_for(500u);
    CK(g_tx == 0, "nothing keys in ANALOG (tx=%u)", g_tx);
    CK(!xch_busy(XCH_PAIR_OFFER) && g_xch_st[XCH_PAIR_OFFER].mode_closed == 1, "★ the job is closed, counted (mode_closed=%u)",
       (unsigned)g_xch_st[XCH_PAIR_OFFER].mode_closed);
    CK(g_sent_cb == 1, "the owner hears the refusal through sent()");
    g_mode = MODE_DMR;
    run_for(20000u);
    CK(g_tx == 0, "★ nothing keys after the switch back to DMR (tx=%u)", g_tx);
    /* a background job (quiet wait) is closed at once in FM too — not after the channel has been quiet */
    reset(); s = spec(3u, 0u); s.quiet_ms = 5000u;
    g_mode = MODE_ANALOG;
    xch_request(XCH_PAIR_OFFER, &s);
    run_for(500u);
    CK(!xch_busy(XCH_PAIR_OFFER) && g_xch_st[XCH_PAIR_OFFER].mode_closed == 1,
       "★ C19-8 a background job in FM waited for quiet instead of closing (mode_closed=%u)", (unsigned)g_xch_st[XCH_PAIR_OFFER].mode_closed);
    g_mode = MODE_DMR;
}

/* a pairing in progress holds every other control exchange; its own frames still key, and the held job goes when the
 * pairing ends */
static void t_pairing_holds(void)
{
    xch_spec ts = spec(1u, 0u), po = spec(1u, XCH_PWR_PAIR), rc = spec(1u, 0u);
    reset();
    g_host_pairing = 1;
    xch_request(XCH_TIMEREQ, &ts);
    xch_request(XCH_PING, &rc);
    xch_request(XCH_PAIR_OFFER, &po);
    run_for(5000u);
    CK(g_tx == 1 && g_xch_st[XCH_PAIR_OFFER].sent == 1, "★ #464 the pairing's own frame keys (tx=%u)", g_tx);
    CK(g_xch_st[XCH_TIMEREQ].held > 0 && g_xch_st[XCH_TIMEREQ].sent == 0, "★ #464 a time ask is HELD through the pairing (held=%u sent=%u)",
       g_xch_st[XCH_TIMEREQ].held, g_xch_st[XCH_TIMEREQ].sent);
    CK(g_xch_st[XCH_PING].held > 0 && g_xch_st[XCH_PING].sent == 0, "★ #464 a Radio Check is HELD through the pairing");
    g_host_pairing = 0;
    run_for(5000u);
    CK(g_xch_st[XCH_TIMEREQ].sent == 1 && g_xch_st[XCH_PING].sent == 1, "★ #464 both go once the pairing ends (time %u, ping %u)",
       g_xch_st[XCH_TIMEREQ].sent, g_xch_st[XCH_PING].sent);
}

/* #129: a job's bulk hook is asked at EACH airing; a tail goes to the bulk send, none (0) to the plain one */
static const struct ctlb_bulk_tail *g_hook_ret; static unsigned g_hook_calls;
static const struct ctlb_bulk_tail *hook(void) { g_hook_calls++; return g_hook_ret; }
static void t_bulk_hook(void)
{
    static const int marker = 7;                  /* any address stands in for a tail: the engine never reads it */
    xch_spec s = spec(3u, 0u);
    reset(); g_host_bulk_tx = 0u; g_host_bulk_last = 0; g_hook_calls = 0u;
    g_hook_ret = (const struct ctlb_bulk_tail *)(const void *)&marker;
    s.bulk = hook;
    xch_request(XCH_PAIR_OFFER, &s);
    run_for(20000u);
    CK(g_tx == 3 && g_hook_calls == 3u, "the hook is asked at every airing (%u of %u)", g_hook_calls, g_tx);
    CK(g_host_bulk_tx == 3u && g_host_bulk_last == g_hook_ret, "★ each airing went out with the job's tail (%u)", g_host_bulk_tx);
    reset(); g_host_bulk_tx = 0u; g_hook_ret = 0;
    s = spec(2u, 0u); s.bulk = hook;
    xch_request(XCH_PAIR_OFFER, &s);
    run_for(20000u);
    CK(g_tx == 2 && g_host_bulk_tx == 0u, "a hook that returns 0 airs the message alone (%u bulk)", g_host_bulk_tx);
    reset(); g_host_bulk_tx = 0u;
    s = spec(1u, 0u);
    xch_request(XCH_PAIR_OFFER, &s);
    run_for(20000u);
    CK(g_tx == 1 && g_host_bulk_tx == 0u, "no hook: the plain send");
}

int main(void)
{
    t_request_keys_nothing(); t_delay_gap_tries(); t_stop(); t_ptt_defers(); t_power(); t_pair_climb();
    t_replace_cancel_nil(); t_one_over_per_tick(); t_background(); t_after_eoc(); t_outside_dmr(); t_pairing_holds(); t_bulk_hook();
    if (fails) { printf("xchhost: %d FAILED\n", fails); return 1; }
    printf("xchhost: all checks passed (%u owners)\n", (unsigned)XCH__N);
    return 0;
}

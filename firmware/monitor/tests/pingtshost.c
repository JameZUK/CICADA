/* pingtshost — host self-check of Radio Check (ping_wire.inc.c), time sync (timesync_wire.inc.c), Auto Power and the range
 * test (echo_wire.inc.c) on the real control-exchange engine (ctl_xch.inc.c) with the real crypto (crypto-core control.c).
 *
 * The service logic — the ramp, the stop, the close, the give-up and the replies — is otherwise exercised only on the
 * bench. Each property below is behaviour the bench relies on, pinned so a refactor cannot change it silently:
 *   RADIO CHECK  a request keys nothing; the PING goes at Low and carries its level; no answer -> the next level
 *                PNG_STEP_MS after the previous one started; an authentic PONG stops the ramp and closes DONE; no answer
 *                at all -> four PINGs (Low..Turbo), then DONE; the responder answers once, at the PING's level, after its
 *                idx stagger, echoing the nonce; PTT defers.
 *   TIME SYNC    the TIMEREQ ramps Low..Turbo TS_REPLY_WAIT_MS after each airing, then gives up (noreply); a verified
 *                TIMERESP stops it at once; the responder answers once, stamping how long it held the request (NTP T2-T1).
 * Messages that go "on the air" are decoded here with the real checkers, so the test sees what a peer sees. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "control.h"

#define MON_HOST_BUILD 1
static volatile uint32_t k_ticks = 100000u;
static volatile int      k_started = 1;
static uint32_t g_menu_ms = 0u;
static uint32_t g_dmr_id = 1234u, g_dmr_tg = 9u;
static void puts_(const char *s) { (void)s; }
static void puts_base(const char *s) { (void)s; }   /* stub: kernel.inc.c prints a file name without its path */
static void putdec(uint32_t v)   { (void)v; }
static void putc_(char c)        { (void)c; }
static int  streq(const char *a, const char *b) { return strcmp(a, b) == 0; }
#define UI_MSG_MAX 26
enum { UI_INFO = 0, UI_WARN };
static unsigned g_notes;
static void ui_notify(int l, const char *s) { (void)l; (void)s; g_notes++; }
static char *ui_u32(char *p, uint32_t v){ char t[12]; int n=0; if(!v){*p++='0';return p;}
    while(v){t[n++]=(char)('0'+(v%10u));v/=10u;} while(n)*p++=t[--n]; return p; }
enum { MV_NONE = 0, MV_RADIOCHECK = 7 };
static uint8_t g_menu_view;
static void menu_paint_now(void) { }
static void menu_view_repaint(void) { }   /* the console's repaint request */

/* ── the transport under the engine: record every over, and advance the clock by its airtime ── */
#define CTLB_MAX_MSG 120u
#define MON_UNIT_CTLBURSTTX 1
static int      g_busy;
static unsigned g_tx, g_depth, g_unbracketed;
static uint8_t  g_air_msg[16][CTLB_MAX_MSG]; static unsigned g_air_len[16]; static uint8_t g_air_lvl[16];
static uint32_t g_air_start[16]; static uint32_t g_air_last;   /* every airing's start, beyond the 16 kept */
static unsigned g_keyfail;              /* the next N keyings fail (ctlb_tx_message_pl1 returns 0) */
static uint32_t g_airtime = 1300u;         /* the fast-path airing measured on the bench */
static int  ctlb_key_begin(void) { if (g_busy) return 0; g_depth++; return 1; }
static void ctlb_key_end(void)   { g_depth--; }
#include "txpower.h"
static uint8_t ctlb_level_for(uint8_t step) { return pwr_ramp_level(0u, step); }   /* the one rule, AUTO */
/* the engine sends an over-power code; a level code is stored back as the level so the checks read unchanged */
static int ctlb_tx_message_pl1(const uint8_t *m, unsigned l, uint32_t d, uint32_t s, int g, uint8_t pl1)
{ uint8_t pl = (pl1 & PL1_PAIR_F) ? pl1 : (uint8_t)(pl1 - 1u);
  (void)d; (void)s; (void)g;
  if (!g_depth) g_unbracketed++;
  if (g_keyfail) { g_keyfail--; return 0; }
  g_air_last = k_ticks;
  if (g_tx < 16u) { memcpy(g_air_msg[g_tx], m, l); g_air_len[g_tx] = l; g_air_lvl[g_tx] = pl; g_air_start[g_tx] = k_ticks; }
  g_tx++; k_ticks += g_airtime; return 1; }
/* the channel-activity record ctl_xch reads for background jobs (rf/sct/mode_dmr in firmware) */
static volatile uint8_t  g_tx_active;
static volatile uint32_t g_pahot_seq;
static uint32_t          g_radio_dlv_ms;
static int               g_rx_call;
static int radio_rx_call_active(void) { return g_rx_call; }
static uint16_t g_cd_0d_tick;   /* stub: every read is a new 0x0d count, so a reply's end-of-call wait (after_eoc) is
                                  * always satisfied here — xchhost tests that rule itself */
#define g_cd_0d_n (g_cd_0d_tick++)
static uint16_t ctlb_msg_eoc0d(void) { return 0u; }   /* stub: the request's stamped baseline (ctl_burst_rx in firmware) */
enum { MODE_OFF = 0, MODE_ANALOG, MODE_DMR, MODE_DPMR };   /* sct.inc.c's personality */
static uint8_t g_mode = MODE_DMR;
static int pair_low_power(void) { return 0; }   /* no pairing here: the keyer's hold never engages */
/* the engine's bulk send (#129): counted and forwarded to the send above */
static unsigned g_host_bulk_tx; static const struct ctlb_bulk_tail *g_host_bulk_last;
static int ctlb_tx_message_bulk(const uint8_t *m, unsigned l, uint32_t d, uint32_t s, int g, uint8_t pl1,
                                const struct ctlb_bulk_tail *bt)
{ g_host_bulk_tx++; g_host_bulk_last = bt; return ctlb_tx_message_pl1(m, l, d, s, g, pl1); }
static int ctlb_tx_frame(const uint8_t *m, unsigned l, uint32_t d, uint32_t s, int g, uint8_t pl1,
                         const struct ctlb_bulk_tail *bt, uint8_t ns, uint8_t air)
{ (void)ns; (void)air; return bt ? ctlb_tx_message_bulk(m, l, d, s, g, pl1, bt) : ctlb_tx_message_pl1(m, l, d, s, g, pl1); }
#include "ctl_xch.inc.c"

/* ── the trust boundary's surface (ctl_msg.inc.c), with a real seed ── */
static uint8_t  g_hseed[32];
/* rtc_hop.inc.c ckey(): the channel key (aesfh_chan_key(root, key_net())). This host is one channel, so the key it seals and
 * opens under is the root itself — the per-channel derivation is crypto-core's (test_interop) and its wiring is
 * check_hop_slot's. */
static const uint8_t *ckey(void){ return g_hseed; }
static uint16_t g_my_idx = 1;
static int      g_seed = 1;
static uint32_t g_seq = 1000u;
static uint16_t g_ctlm_rssi = 0x4000u;
static int      ctlm_seed_present(void) { return g_seed; }
static uint32_t g_ctl_seq;   /* ctl_seq.inc.c's last minted counter, read by ctl_msg */
static uint32_t ctl_next_seq(void) { g_ctl_seq = ++g_seq; return g_seq; }
static uint32_t ctl_seq_last(void) { return g_ctl_seq; }   /* ctl_seq.inc.c */
static uint32_t ctrl_epoch(void)   { return 0u; }
static uint32_t g_nonce = 0x1111u;
static uint32_t gen_tx_nonce(void) { return g_nonce += 0x101u; }
static int16_t  rssi_raw_rel(uint16_t raw) { (void)raw; return 40; }   /* dB above the cal anchor */
/* the roster (phonebook.inc.c): how many radios are present, and their names */
static aesfh_pb_t g_pb; static int g_pb_ready = 0; static unsigned g_present = 1u;
static unsigned pb_present(void) { return g_present; }
/* one past the highest index in the roster (phonebook.inc.c's, over the same g_pb) */
static uint32_t pb_idx_end(void)
{ uint32_t e = 0u; if (g_pb_ready) for (uint16_t i = 0; i < g_pb.n; i++) if ((uint32_t)g_pb.e[i].idx + 1u > e) e = g_pb.e[i].idx + 1u; return e; }
/* how strongly we hear the net (phonebook.inc.c pb_heard_rel), stubbed with state: in the window by default */
static int16_t  g_heard = 50;
static int16_t  pb_heard_rel(void) { return g_heard; }

/* Auto Power's surface (rf.inc.c / main.c / mode_dmr.inc.c / settings.inc.c), stubbed with state */
static uint8_t  g_tx_pl = PWR_LOW, g_ap_on;
static volatile uint8_t g_pttp_pl = 0xFFu;
static uint8_t  g_mode_armed = 1;         /* the RX service's gate (mode_dmr.inc.c): 0 = cannot receive */
enum { SET_AUTO_SYNC = 18, SET_TX_POWER = 3, SET_TIME_SYNC = 11 };   /* distinct stub ids */
static unsigned g_menu_set_n; static uint32_t g_menu_set_v; static uint8_t g_menu_set_id;   /* + which setting */
static int      menu_set(uint8_t id, uint32_t v) { g_menu_set_id = id; g_menu_set_n++; g_menu_set_v = v; return 1; }
static uint32_t parse_dec(const char *s, uint32_t def) { (void)s; return def; }
/* Auto Power's clock evidence: rtc_plausible() (rtc_hop.inc.c) and the net-skew mark (ctl_msg.inc.c), with state */
static int      g_clock_bad;          /* our clock reads before the build */
static int      rtc_plausible(void) { return !g_clock_bad; }
static int      g_skew_recent;        /* an authentic out-of-window message arrived recently */
static uint32_t g_skew_asked_ms;      /* the window Auto asked about (must be AP_SKEW_HOLD_MS) */
static int      ctlm_clock_skew_recent(uint32_t ms) { g_skew_asked_ms = ms; return g_skew_recent; }
/* the clock's hour (phonebook.inc.c pb_hour_now: aesfh_pb_hour(rtc_read()) when the clock is plausible, else 0), stubbed
 * with state: the hour arithmetic is crypto-core's (test_control pbhour/pbexpect), the stamp + store settingsstorehost's */
static uint16_t g_hour_now = 8000u;
static uint16_t pb_hour_now(void) { return g_hour_now; }
#include "radiocheck.h"
#ifndef PW_SRC
#define PW_SRC "ping_wire.inc.c"
#endif
#include PW_SRC

/* ── the range test (echo_rec.h + echo_wire.inc.c) — the capture ring, the scheduled press and the caller note it uses,
 *    with state (mode_dmr.inc.c / panel.inc.c / phonebook.inc.c / main.c in the firmware) ── */
#define RXCAP_SF 256
static uint32_t g_txlast_relayed = 84u;     /* engine.inc.c: bursts relayed by the last over (84 x 3 = 252 sub-frames) */
static uint8_t  g_rxcap_on; static uint16_t g_rxcap_n;
static uint8_t  g_rxcap[RXCAP_SF * 9]; static uint8_t g_rxcap_ev[RXCAP_SF];
static void rxcap_put(const uint8_t *f, unsigned n, uint8_t ev, uint8_t rs)
{ (void)rs; for (unsigned co = 0; co + 9u <= n && g_rxcap_n < RXCAP_SF; co += 9u) {
      memcpy(&g_rxcap[g_rxcap_n * 9u], f + co, 9); g_rxcap_ev[g_rxcap_n++] = ev; } }
#include "echo_rec.h"
#include "bfh.h"
#define PTT_SIM_N 8u
static volatile uint32_t g_ptt_sim_at[PTT_SIM_N], g_ptt_sim_until[PTT_SIM_N];
static volatile uint8_t  g_ptt_sim_n, g_ptt_down, g_ptt_lockout;
static volatile int      g_ptt_key_tx = 1;
static uint32_t          g_boot_ms = 777u;
static volatile uint32_t g_pb_caller, g_pb_caller_ms;
#define PB_CALLER_LEAD_MS 2000u
#define MP_DEC_BAD 0xFFFFFFFFu
static int g_chan_busy;                  /* the busy hold's evidence (main.c ptt_chan_busy) */
#include "echo_wire.inc.c"
static int ptt_chan_busy(void) { return g_chan_busy; }

/* ── time sync's surface: the RTC (a simulated ms clock), the call phase, the policy (REAL) ── */
static uint32_t g_rtc_ms = 5000000u;       /* our epoch clock in ms */
static uint32_t rtc_read(void) { return g_rtc_ms / 1000u; }
static uint32_t rtc_read_ms(void) { return g_rtc_ms; }
static int      rtc_fine(uint32_t *s, uint16_t *ms) { *s = g_rtc_ms / 1000u; *ms = (uint16_t)(g_rtc_ms % 1000u); return 1; }
static int      g_adj_fails;          /* the fine clock refuses the step */
static int      rtc_adjust_ms(int32_t off) { if (g_adj_fails) return 0; g_rtc_ms = (uint32_t)((int32_t)g_rtc_ms + off); return 1; }
enum { CALL_ST_IDLE = 0 };
/* the plan master (bandplan_store.inc.c) and GPS's last set (gps_nmea.inc.c), stubbed with state */
static uint32_t g_gps_set_ms;
static int      g_master;                 /* 1 = this radio is the plan master */
static uint16_t g_master_idx = 0xFFFFu;   /* who we believe the master is */
static int      bp_is_master(void)  { return g_master; }
/* `rtc sync auto` goes through the menu's setter (settings.inc.c) — stubbed above, with Auto Power's */
static uint16_t bp_master_idx(void) { return g_master_idx; }   /* in the firmware this is a DMR ID (16 bits) */
/* the roster map (phonebook.inc.c): base 0 = identity, so the tests that set g_master_idx = roster idx still hold; the
 * identity-space tests set a real map (DMR ID = 50000 + idx) where conflating the two spaces fails. */
static uint32_t g_pb_dmr_base; static int g_pb_unknown;
static uint32_t pb_dmrid_for_idx(uint16_t idx) { return g_pb_unknown ? 0u : g_pb_dmr_base + idx; }
/* who we are (phonebook.inc.c pb_me), the one identity writer (pb_learn), and the encrypted-send gate's reason
 * (ctl_msg.inc.c ctlm_enc_why_idx) — stubbed with state: every pb_learn call is recorded as it was made */
static const char *g_me_name = "R-1A2B"; static const uint32_t g_me_id = 1000001u;
static void pb_me(aesfh_ident *me)
{ uint8_t n = 0; while (g_me_name[n] && n < AESFH_PB_NAME) { me->name[n] = g_me_name[n]; n++; } me->len = n; me->dmr_id = g_me_id; }
static unsigned g_learn_n; static uint16_t g_learn_idx; static aesfh_ident g_learn;
static void pb_learn(uint16_t idx, uint32_t id, const char *name, uint8_t len)
{ g_learn_n++; g_learn_idx = idx; g_learn.dmr_id = id; g_learn.len = len; memcpy(g_learn.name, name, len); }
enum { CTLM_ENC_OK = 0, CTLM_ENC_NOCLOCK = 2 };
static int g_enc_why;                      /* CTLM_ENC_OK = this radio could send encrypted */
static int ctlm_enc_why_idx(uint16_t idx) { (void)idx; return g_enc_why; }
static struct { uint8_t phase; } g_call;
#include "timesync_policy.inc.c"
/* the burst trace lives in mode_dmr.inc.c: a fixed span lets the stage stamps be exercised */
static uint32_t g_hb_first, g_hb_last; static uint8_t g_hb_n;
static uint32_t g_hb_gap, g_hb_hdr;
static uint32_t ctl_msg_hdr_tick(void) { return g_hb_hdr; }   /* stub: when the delivered message's header arrived */
static uint32_t ctl_pump_gap(void) { return g_hb_gap; }
static const char *con_sec_top(uint32_t *tk) { *tk = 333u; return "arq"; }
static char g_hb_cmd[16] = "rtc sync";
static uint32_t con_bus_wait_at(const char **cmd) { *cmd = g_hb_cmd; return 77u; }
static uint32_t con_bus_wait(const char **who, uint16_t *line) { *who = "x.inc.c"; *line = 42u; return 321u; }
static uint32_t ctl_pump_gap_tk(unsigned th) { return th == 1u ? g_hb_gap - 5u : (th == 0u ? 5u : 0u); }
static int ctl_msg_bursts(uint32_t *f, uint32_t *l, uint8_t *n){ if(!g_hb_n) return 0; *f=g_hb_first; *l=g_hb_last; *n=g_hb_n; return 1; }
/* the trust boundary's out-of-window mark + the sender's authenticated counter (ctl_msg.inc.c), and rtc_set */
static uint8_t  g_ctlm_last_oow;
static uint32_t g_ctlm_last_ctr;
static unsigned g_rtc_set_n;
static int      g_rtc_set_fails;      /* the RTC refuses the write (E-0701) */
static int      rtc_set(uint32_t sec) { g_rtc_set_n++; if (g_rtc_set_fails) return 0; g_rtc_ms = sec * 1000u; return 1; }
#ifndef TSW_SRC
#define TSW_SRC "timesync_wire.inc.c"
#endif
#include TSW_SRC

static int fails;
#define CK(c, ...) do{ if(!(c)){ printf("  FAIL %s:%d ", __func__, __LINE__); \
                                 printf(__VA_ARGS__); printf("\n"); fails++; } }while(0)

/* the console thread's idle tick, as main.c runs it, for `ms` (10 ms steps; an airing advances the clock) */
static void run_for(uint32_t ms)
{ uint32_t end = k_ticks + ms;
  while ((int32_t)(k_ticks - end) < 0) { xch_service(); png_service(); tsw_service(); k_ticks += 10u; g_rtc_ms += 10u; } }

static void reset(void)
{
    memset(g_xch, 0, sizeof g_xch); memset(g_xch_st, 0, sizeof g_xch_st);
    memset((void *)g_xch_req_pend, 0, sizeof g_xch_req_pend);
    g_tx = 0; g_busy = 0; g_keyfail = 0; g_ts_txfail = 0; g_depth = 0; g_unbracketed = 0; g_seed = 1; g_present = 1u; g_hour_now = 8000u;
    g_png_state = PNG_ST_NEVER; g_png_nrep = 0;
    g_ap_on = 0; g_png_auto = 0; g_tx_pl = PWR_LOW; g_pttp_pl = 0xFFu; g_heard = 50;
    g_ts_awaiting = 0; g_ts_last_valid = 0; g_ts_reqs = g_ts_retries = g_ts_noreply = g_ts_resps = g_ts_served = 0; g_ts_giveups = 0;
    g_pb_dmr_base = 0; g_pb_unknown = 0; g_learn_n = 0; memset(&g_learn, 0, sizeof g_learn); g_enc_why = CTLM_ENC_OK;
    g_master = 0; g_master_idx = 0xFFFFu; g_gps_set_ms = 0; ts_init(&g_ts); g_ts_ready = 1; g_ts_applied = 0;
    g_hb_hdr = 0; g_ts_anch_burst = g_ts_anch_fallback = 0;
    g_ctlm_last_oow = 0; g_ctlm_last_ctr = 0; g_rtc_set_n = 0; g_clock_bad = 0; g_skew_recent = 0;
    g_ts_coarse = g_ts_oow_served = g_ts_oow_ratelim = 0; g_ts_oow_tk_set = 0; g_ts_oow_ctr_set = 0; g_ts_oow_replay = 0; g_ts_fg_joined = 0;
    memset(&g_tsst_ask, 0, sizeof g_tsst_ask); memset(&g_tsst_srv, 0, sizeof g_tsst_srv); g_hb_n = 0;
    g_ts_bg_armed = 0; g_ts_bg_periodic = 0; g_ts_bg_sent = 0; g_ts_auto = TS_AUTO_DEFAULT; g_mode_armed = 1;   /* no background unless a test asks */
    g_ts_paused = 0;   /* a bench pause never outlives its test (the radio's own boot clears it too: RAM) */
    for (unsigned i = 0; i < 32u; i++) g_hseed[i] = (uint8_t)(0x30u + i);
}

/* decode a PING that went on the air: its nonce and carried level (as a peer's aesfh_ping_check sees it) */
static int air_ping(unsigned i, uint32_t *nonce, uint8_t *lvl)
{ return aesfh_ping_check(g_air_msg[i], g_air_len[i], g_hseed, AESFH_PB_MAX, 0u, 1, nonce, lvl, 0); }

static void t_ping_ramp_and_answer(void)
{
    uint32_t n0 = 0, n1 = 0; uint8_t l0 = 9, l1 = 9;
    uint8_t pong[AESFH_CTRL_MAX]; size_t pn;
    reset();
    CK(png_request() == 1, "a Radio Check is accepted");
    CK(g_tx == 0, "★ requesting keys NOTHING (menu/console only request)");
    run_for(100u);
    CK(g_tx == 1, "the first PING airs on the next tick (tx=%u)", g_tx);
    CK(air_ping(0, &n0, &l0) == g_my_idx && l0 == 0u && g_air_lvl[0] == 0u,
       "★ it goes at LOW and CARRIES Low (carried %u, keyed %u)", l0, g_air_lvl[0]);
    run_for(PNG_STEP_MS + 500u);
    CK(g_tx == 2, "no answer -> the next level (tx=%u)", g_tx);
    CK(air_ping(1, &n1, &l1) >= 0 && l1 == 1u && g_air_lvl[1] == 1u, "★ step 2 at MID, carried and keyed (%u/%u)", l1, g_air_lvl[1]);
    CK(n1 != n0, "★ a FRESH nonce per step (a late PONG cannot cross steps)");
    CK(g_air_start[1] - g_air_start[0] >= PNG_STEP_MS && g_air_start[1] - g_air_start[0] < PNG_STEP_MS + 50u,
       "★ the next step starts PNG_STEP_MS after the previous one STARTED (%u)", g_air_start[1] - g_air_start[0]);
    /* a paired peer (idx 2) answers the Mid PING at Mid */
    pn = aesfh_pong(pong, g_hseed, 2u, 77u, 0u, n1, -70, 1u);
    CK(png_rx_ctl(AESFH_CT_PONG, 2u, pong, (unsigned)pn) == 1 && g_png_nrep == 1, "the PONG is credited");
    run_for(100u);
    /* #115 (operator 2026-12-02 "Present count, wait to last turn"): every PRESENT radio answered -> no further step,
     * but the check stays open to the end of the step's window, where a member not heard yet answers in its turn */
    CK(g_png_state == PNG_ST_WAITING && g_tx == 2,
       "★ #115 all present heard: no further step, but still listening to the window's end (state %u, tx=%u)", g_png_state, g_tx);
    { uint32_t late0 = g_png_late;                                 /* a since-boot counter: compare its change */
      pn = aesfh_pong(pong, g_hseed, 3u, 79u, 0u, n1, -72, 1u);    /* a member the roster has not heard (idx 3) */
      CK(png_rx_ctl(AESFH_CT_PONG, 3u, pong, (unsigned)pn) == 1 && g_png_nrep == 2 && g_png_late == late0,
         "★ #115 a member not yet heard is credited in its turn, not counted late (nrep=%u late +%u)", g_png_nrep, g_png_late - late0); }
    run_for(PNG_STEP_MS);
    CK(g_png_state == PNG_ST_DONE, "★ #115 closed at the step window's end (state %u)", g_png_state);
    run_for(30000u);
    CK(g_png_state == PNG_ST_DONE, "★ all heard -> DONE (state %u)", g_png_state);
    CK(g_tx == 2, "★ and the ramp STOPS — no High/Turbo PING (tx=%u)", g_tx);
    CK(g_png_rep[0].level == 1u && g_png_rep[0].idx == 2u, "reported at the level it answered");
    CK(g_unbracketed == 0 && g_depth == 0, "every over inside the key bracket");
    /* a PONG echoing the OLD step's nonce is refused */
    reset(); (void)png_request(); run_for(100u);
    pn = aesfh_pong(pong, g_hseed, 2u, 78u, 0u, n0 ^ 0x5u, -70, 0u);
    (void)png_rx_ctl(AESFH_CT_PONG, 2u, pong, (unsigned)pn);
    CK(g_png_nrep == 0, "★ a PONG with the wrong echo is NOT credited");
}

static void t_ping_exhausts(void)
{
    uint8_t l; uint32_t n;
    reset();
    (void)png_request();
    run_for((AESFH_PING_LEVELS + 1u) * PNG_STEP_MS);
    CK(g_tx == AESFH_PING_LEVELS, "★ no answer -> exactly %u PINGs (tx=%u)", AESFH_PING_LEVELS, g_tx);
    CK(air_ping(0, &n, &l) >= 0 && l == PWR_VLOW, "★ #243 the first at VERY LOW (%u)", l);
    CK(air_ping(AESFH_PING_LEVELS - 1u, &n, &l) >= 0 && l == PWR_TURBO, "the last at TURBO (%u)", l);
    CK(g_png_state == PNG_ST_DONE && g_png_nrep == 0, "then DONE, NO REPLY");
    CK(png_request() == 1, "and a new check can start");
    /* the job is retired without airing (its build returned nothing / a stop): no sent() callback comes */
    reset();
    CK(png_request() == 1, "C10 setup: accepted");
    xch_cancel(XCH_PING);
    run_for(100u);
    CK(g_png_state == PNG_ST_FAILED && g_tx == 0, "★ #337 C10 a check whose PING never aired is stuck (state %u)", g_png_state);
    CK(png_request() == 1, "★ #337 C10 ...and a new check is refused as BUSY");
    /* not paired -> refused, nothing keyed */
    reset(); g_seed = 0;
    CK(png_request() == 0 && g_png_state == PNG_ST_FAILED, "★ no seed -> refused");
    run_for(20000u);
    CK(g_tx == 0, "and nothing keyed");
}

static void t_ping_responder(void)
{
    uint8_t ping[AESFH_CTRL_MAX]; size_t pn;
    uint32_t t_rx, echo = 0; int8_t rssi = 0; uint8_t lvl = 9;
    reset();
    g_my_idx = 3;                                      /* stagger = (3 % 4) * PNG_STAGGER_MS */
    pn = aesfh_ping(ping, g_hseed, 2u, 55u, 0u, 0xCAFEF00Du, 2u);   /* peer 2 pings us at HIGH */
    CK(png_rx_ctl(AESFH_CT_PING, 2u, ping, (unsigned)pn) == 1, "the PING is taken");
    CK(g_tx == 0, "★ the RX fork keys NOTHING — it requests the PONG");
    t_rx = k_ticks;
    run_for(10000u);
    CK(g_tx == 1, "exactly one PONG (tx=%u)", g_tx);
    CK(g_air_start[0] - t_rx >= 3u * PNG_STAGGER_MS, "★ after its idx stagger (%u ms)", g_air_start[0] - t_rx);
    CK(aesfh_pong_check(g_air_msg[0], g_air_len[0], g_hseed, AESFH_PB_MAX, 0u, 1, 0xCAFEF00Du, &rssi, &lvl, 0) == 3,
       "★ it echoes the nonce and authenticates as us");
    CK(lvl == 2u && g_air_lvl[0] == 2u, "★ answered AT THE PING'S LEVEL (carried %u keyed %u)", lvl, g_air_lvl[0]);
    (void)echo;
    /* PTT overrides: the PONG waits for the bracket */
    reset(); g_busy = 1;
    (void)png_rx_ctl(AESFH_CT_PING, 2u, ping, (unsigned)pn);
    run_for(10000u);
    CK(g_tx == 0 && g_xch_st[XCH_PONG].deferred > 0, "★ a keyed PA / received call DEFERS the PONG");
    g_busy = 0; run_for(100u);
    CK(g_tx == 1, "then it goes");
    g_my_idx = 1;
}

static void t_time_ramp_and_giveup(void)
{
    reset();
    CK(tsw_request(0) == 1 && g_tx == 0, "★ `rtc sync req` keys NOTHING itself");
    run_for(30000u);
    CK(g_tx == PWR_LEVELS, "★ #243 no reply -> five TIMEREQs, Very Low..Turbo (tx=%u)", g_tx);
    CK(g_air_lvl[0] == PWR_VLOW && g_air_lvl[1] == PWR_LOW && g_air_lvl[2] == PWR_MID && g_air_lvl[3] == PWR_HIGH
       && g_air_lvl[4] == PWR_TURBO,
       "one level up per try (%u %u %u %u %u)", g_air_lvl[0], g_air_lvl[1], g_air_lvl[2], g_air_lvl[3], g_air_lvl[4]);
    { uint32_t n = 0; uint8_t lv = 9;              /* each request carries the level it was keyed at */
      (void)aesfh_time_req_check(g_air_msg[2], g_air_len[2], g_hseed, AESFH_PB_MAX, 0u, 1, &n, &lv, 0, 0);
      CK(lv == g_air_lvl[2], "★ #243 try 3 says it was keyed at level %u (aired at %u)", lv, g_air_lvl[2]); }
    CK(g_air_start[1] - (g_air_start[0] + g_airtime) >= TS_REPLY_WAIT_MS
       && g_air_start[1] - (g_air_start[0] + g_airtime) < TS_REPLY_WAIT_MS + 50u,
       "each re-ask TS_REPLY_WAIT_MS after the airing ENDS (%u)", g_air_start[1] - (g_air_start[0] + g_airtime));
    CK(g_ts_reqs == 1 && g_ts_retries == PWR_LEVELS - 1u && g_ts_noreply == 1 && !g_ts_awaiting,
       "★ then it GIVES UP (reqs=%u retries=%u noreply=%u)", g_ts_reqs, g_ts_retries, g_ts_noreply);
    /* each try carries a FRESH nonce: the checker accepts try k only with try k's nonce */
    { uint32_t n0 = 0, n1 = 0;
      (void)aesfh_time_req_check(g_air_msg[0], g_air_len[0], g_hseed, AESFH_PB_MAX, 0u, 1, &n0, 0, 0, 0);
      (void)aesfh_time_req_check(g_air_msg[1], g_air_len[1], g_hseed, AESFH_PB_MAX, 0u, 1, &n1, 0, 0, 0);
      CK(n0 && n1 && n0 != n1, "★ a fresh nonce per try"); }
}

static void t_time_reply_stops_it(void)
{
    uint8_t resp[AESFH_CTRL_MAX]; size_t rn; uint32_t n0 = 0;
    reset();
    (void)tsw_request(0);
    run_for(500u);
    CK(g_tx == 1, "first TIMEREQ");
    (void)aesfh_time_req_check(g_air_msg[0], g_air_len[0], g_hseed, AESFH_PB_MAX, 0u, 1, &n0, 0, 0, 0);
    rn = aesfh_time_resp(resp, g_hseed, 2u, 91u, 0u, n0, g_rtc_ms / 1000u, (uint16_t)(g_rtc_ms % 1000u),
                         AESFH_STRATUM_NONE, 0u, 5u, 0u, 0);
    CK(tsw_rx_ctl(AESFH_CT_TIMERESP, 2u, resp, (unsigned)rn) == 1 && g_ts_resps == 1 && !g_ts_awaiting,
       "the verified reply is taken");
    run_for(30000u);
    CK(g_tx == 1, "★ a reply STOPS the ramp — no re-ask (tx=%u)", g_tx);
    CK(g_xch_st[XCH_TIMEREQ].stopped == 1, "★ by the job's STOP (the reply), not a refused build");
    CK(g_ts_noreply == 0, "and it is not counted as no-reply");
}

static void t_time_responder(void)
{
    uint8_t req[AESFH_CTRL_MAX]; size_t qn;
    uint32_t es = 0; uint16_t fr = 0, hold = 0; uint8_t st = 0;
    reset();
    qn = aesfh_time_req(req, g_hseed, 2u, 44u, 0u, 0xABCD1234u, PWR_MID, 0);
    g_busy = 1;                                        /* held: a call is up for 300 ms */
    CK(tsw_rx_ctl(AESFH_CT_TIMEREQ, 2u, req, (unsigned)qn) == 1 && g_tx == 0, "★ the RX fork keys nothing");
    run_for(300u);
    g_busy = 0;
    run_for(3000u);
    CK(g_tx == 1 && g_ts_served == 1, "exactly one TIMERESP (tx=%u served=%u)", g_tx, g_ts_served);
    CK(g_air_lvl[0] == PWR_MID, "★ #243 the TIMERESP is keyed at the REQUEST's level (Mid), not Auto's first (%u)",
       g_air_lvl[0]);
    CK(aesfh_time_resp_check(g_air_msg[0], g_air_len[0], g_hseed, AESFH_PB_MAX, 0u, 1, 0xABCD1234u,
                             &es, &fr, &st, NULL, &hold, NULL, 0, 0) == g_my_idx, "★ it echoes the request's nonce");
    CK(hold >= 300u && hold < 400u, "★ it reports how long it HELD the request (%u ms)", hold);
}

/* On the wire: the master answers as the authority, a slave follows it (and only it), the master follows nobody, and the
 * status row — the menu's `Time` — says which. Replies are built with the real crypto. */
static uint32_t ask_once(void)                   /* one TIMEREQ on the air; returns its nonce */
{
    uint32_t n0 = 0; unsigned before = g_tx;
    (void)tsw_request(0);
    run_for(500u);
    (void)aesfh_time_req_check(g_air_msg[before], g_air_len[before], g_hseed, AESFH_PB_MAX, 0u, 1, &n0, 0, 0, 0);
    return n0;
}
static void answer(uint32_t nonce, uint16_t from, int32_t their_minus_ours_ms, uint8_t rank, uint8_t flags)
{
    uint8_t r[AESFH_CTRL_MAX]; size_t rn; uint32_t t = (uint32_t)((int32_t)g_rtc_ms + their_minus_ours_ms);
    rn = aesfh_time_resp(r, g_hseed, from, ++g_seq, 0u, nonce, t / 1000u, (uint16_t)(t % 1000u), rank, flags, 0u, 0u, 0);
    (void)tsw_rx_ctl(AESFH_CT_TIMERESP, from, r, (unsigned)rn);
}
/* the RTT bound is on the network round trip: the responder's hold is removed first (NTP), so a slow responder is not
 * mistaken for a slow path. Control: the same raw round trip without a hold is still refused. */
static void answer_hold(uint32_t nonce, uint16_t from, int32_t d_ms, uint8_t rank, uint8_t flags, uint16_t hold)
{
    uint8_t r[AESFH_CTRL_MAX]; size_t rn; uint32_t t = (uint32_t)((int32_t)g_rtc_ms + d_ms);
    rn = aesfh_time_resp(r, g_hseed, from, ++g_seq, 0u, nonce, t / 1000u, (uint16_t)(t % 1000u), rank, flags, hold, 0u, 0);
    (void)tsw_rx_ctl(AESFH_CT_TIMERESP, from, r, (unsigned)rn);
}
/* `last:` is not refreshed by a lost reply — its age and the asks since must say so */
static void t_last_age(void)
{
    uint32_t n;
    reset();
    CK(tsw_last_asks_since() == 0 && !g_ts_last_valid, "no estimate, no asks: nothing stale");
    n = ask_once(); answer(n, 2u, 0, 1u, 0u);
    CK(g_ts_last_valid && tsw_last_asks_since() == 0, "★ a fresh reply: 0 asks since (%u)", tsw_last_asks_since());
    CK((xch_now() - g_ts_last_at_ms) < 1000u, "its age starts near 0");
    run_for(60000u);
    (void)ask_once();                                  /* this one is never answered */
    run_for(30000u);
    CK(tsw_last_asks_since() == 1, "★ an UNANSWERED later ask marks `last:` stale (%u)", tsw_last_asks_since());
    CK((xch_now() - g_ts_last_at_ms) >= 90000u, "★ and its age grows past the lost ask (%u ms)", xch_now() - g_ts_last_at_ms);
}

/* the per-stage stamps split each leg into on-air span vs delivery latency, on this radio's own clock */
static void t_stages(void)
{
    uint32_t n, t0, b0;
    reset();
    n = ask_once(); t0 = g_ts_t0_tk;
    run_for(1500u);
    b0 = xch_now();                                    /* the reply's bursts: 4 of them, 180 ms span */
    g_hb_first = b0; g_hb_last = b0 + 180u; g_hb_n = 4u; g_hb_gap = 345u;
    run_for(400u);                                     /* delivered 220 ms after its last burst */
    answer(n, 2u, 0, 1u, 0u);
    CK(g_tsst_ask.valid && g_tsst_ask.nb == 4u, "★ the asker records the REPLY's burst trace (n=%u)", g_tsst_ask.nb);
    CK(g_tsst_ask.key == t0 && g_tsst_ask.bfirst - g_tsst_ask.key == b0 - t0, "★ key->reply1st is measured from T0 (%u)",
       g_tsst_ask.bfirst - g_tsst_ask.key);
    CK(g_tsst_ask.blast - g_tsst_ask.bfirst == 180u, "reply span (%u)", g_tsst_ask.blast - g_tsst_ask.bfirst);
    CK(g_tsst_ask.ptk[0] == 5u && g_tsst_ask.ptk[1] == 340u && g_tsst_ask.ptk[2] == 0u,
       "★ and who had the CPU in it: console/service/idle %u/%u/%u", g_tsst_ask.ptk[0], g_tsst_ask.ptk[1], g_tsst_ask.ptk[2]);
    CK(g_tsst_ask.ctk == 333u && g_tsst_ask.csec && g_tsst_ask.csec[0] == 'a', "★ and which console call took it (%u)", g_tsst_ask.ctk);
    CK(g_tsst_ask.bw == 321u && g_tsst_ask.bline == 42u, "★ and the console's longest bus wait in it (%u @%u)", g_tsst_ask.bw, g_tsst_ask.bline);
    g_hb_cmd[0] = 0;                                  /* the kernel clears its buffer at the next pump… */
    CK(g_tsst_ask.bat == 77u && g_tsst_ask.bcmd[0] == 'r', "★ and when it started + its command, COPIED (%u '%s')", g_tsst_ask.bat, g_tsst_ask.bcmd);
    CK(g_tsst_ask.pgap == 345u, "★ the delivering pump's gap is recorded (%u)", g_tsst_ask.pgap);
    CK(g_tsst_ask.done - g_tsst_ask.blast == 220u, "★ last burst -> T3 is the delivery latency (%u)", g_tsst_ask.done - g_tsst_ask.blast);
    {   /* the responder side: request bursts, T1, a 300 ms hold, T2 */
        uint8_t req[AESFH_CTRL_MAX]; size_t qn; uint32_t r0;
        reset();
        uint32_t r0_rtc = g_rtc_ms;                    /* the request's header lands now (2 blocks follow) */
        r0 = xch_now(); g_hb_first = r0; g_hb_last = r0 + 120u; g_hb_n = 3u; g_hb_hdr = r0;
        run_for(200u);
        qn = aesfh_time_req(req, g_hseed, 2u, 45u, 0u, 0x1111u, PWR_MID, 0);
        g_busy = 1;
        (void)tsw_rx_ctl(AESFH_CT_TIMEREQ, 2u, req, (unsigned)qn);
        run_for(300u); g_busy = 0; run_for(3000u);
        CK(g_tsst_srv.valid && g_tsst_srv.nb == 3u && g_tsst_srv.blast - g_tsst_srv.bfirst == 120u,
           "★ the responder records the REQUEST's burst trace (n=%u)", g_tsst_srv.nb);
        CK(g_tsst_srv.done - g_tsst_srv.blast == 80u, "★ last burst -> T1 (%u)", g_tsst_srv.done - g_tsst_srv.blast);
        CK(g_ts_resp_rx_ms == r0_rtc, "★ #246 the responder's T1 is the request's header arrival, not its delivery (%d ms off)",
           (int)(g_ts_resp_rx_ms - r0_rtc));
        CK(g_tsst_srv.key && g_tsst_srv.key - g_tsst_srv.done >= 300u && g_tsst_srv.key - g_tsst_srv.done < 400u,
           "★ T1->T2 on the monotonic clock agrees with the held request (%u)", g_tsst_srv.key - g_tsst_srv.done);
    }
}

/* a reply delivered late is timed at its arrival. Symmetric 900 ms legs, responder 2000 ms ahead; the reply's header lands
 * at t0+1800 but the asker only gets to it 450 ms after its last burst. Stamped at delivery the estimate is off by ~half the
 * delay; stamped at the header burst it is exact. Control: no trace -> the delivery stamp. */
static void late_reply(int traced, int32_t *off)
{
    uint32_t n, srv, b_last, hdr;
    reset();
    n = ask_once();                                   /* T0 is stamped where the job KEYS, somewhere inside ask_once */
    run_for(900u - (g_rtc_ms - g_ts_t0_ms));          /* T0 + 900: the request has now arrived */
    srv = g_rtc_ms + 2000u;                           /* the responder answers at once (hold 0), clock 2000 ms ahead */
    run_for(900u);                                    /* the reply's header arrives NOW (t0 + 1800) */
    hdr = xch_now(); b_last = hdr + 300u;             /* header + 5 blocks, one per 60 ms frame */
    run_for(300u + 450u);                             /* last block, then 450 ms before the asker delivers */
    /* the trace also holds a stray burst after the reply (the peer's ARQ ACK, 1 of 6 on hardware) — it must not move T3 */
    g_hb_first = hdr; g_hb_last = b_last + 240u; g_hb_n = 7u;
    if (traced) g_hb_hdr = hdr;
    { uint8_t r[AESFH_CTRL_MAX]; size_t rn;
      rn = aesfh_time_resp(r, g_hseed, 2u, ++g_seq, 0u, n, srv / 1000u, (uint16_t)(srv % 1000u), 1u, 0u, 0u, 0u, 0);
      (void)tsw_rx_ctl(AESFH_CT_TIMERESP, 2u, r, (unsigned)rn); }
    *off = g_ts_last_off;
}
static void t_arrival_stamp(void)
{
    int32_t off;
    late_reply(1, &off);
    CK(off >= 1990 && off <= 2010, "★ a reply delivered 450 ms late is timed at its arrival: off=%d (want 2000)", (int)off);
    CK(g_ts_anch_burst == 1 && g_ts_anch_fallback == 0, "…and counted as a burst stamp (%u/%u)", g_ts_anch_burst, g_ts_anch_fallback);
    late_reply(0, &off);
    CK(off < 1900, "(control: no trace -> the delivery stamp, biased by the late delivery: off=%d)", (int)off);
    CK(g_ts_anch_fallback == 1, "…and counted as a fallback (%u)", g_ts_anch_fallback);
}

static void t_rtt_hold(void)
{
    uint32_t n;
    reset(); g_master_idx = 2u;
    n = ask_once(); run_for(2600u); g_ts_bg_armed = 0;     /* raw round trip ~2.5 s on the asker's clock */
    answer_hold(n, 2u, 90000, 1u, AESFH_TSF_MASTER, 800u);  /* of which the master HELD 800 ms */
    CK(g_ts.n[TS_REJ_RTT] == 0 && g_ts.n[TS_CONFIRMING] == 1,
       "★ a 2.5 s round trip with an 800 ms hold is a 1.7 s path: CONFIRMING, not REJ rtt (rtt-rej=%u)", g_ts.n[TS_REJ_RTT]);
    reset(); g_master_idx = 2u;
    n = ask_once(); run_for(2600u); g_ts_bg_armed = 0;
    answer_hold(n, 2u, 90000, 1u, AESFH_TSF_MASTER, 0u);    /* control: same raw rtt, no hold */
    CK(g_ts_last_rtt > TS_RTT_MAX_MS, "(the test really made a round trip over the limit: %u ms)", g_ts_last_rtt);
    CK(g_ts.n[TS_REJ_RTT] == 1, "…control: the same round trip with NO hold is still refused (rtt-rej=%u)", g_ts.n[TS_REJ_RTT]);
}

/* A radio whose clock is wrong gets its time back — and nothing else moves */
static void t_wrong_clock(void)
{
    uint8_t req[AESFH_CTRL_MAX]; size_t qn; uint32_t base;
    /* (a) the pseudonym epoch is the SENDER's, from its authenticated counter — not our clock's hour */
    reset(); g_master = 1;
    qn = aesfh_time_req(req, g_hseed, 2u, 44u, 5u, 0x5151u, PWR_MID, 0);          /* minted in the sender's hour 5 */
    g_ctlm_last_ctr = 5u * 3600u * AESFH_CTR_PER_SEC + 9u;
    (void)tsw_rx_ctl(AESFH_CT_TIMEREQ, 2u, req, (unsigned)qn); run_for(3000u);
    CK(g_ts_served == 1u && g_ts_badresp == 0u, "★ #281 a request is resolved in the SENDER's epoch (served=%u bad=%u)",
       g_ts_served, g_ts_badresp);
    reset(); g_master = 1;
    g_ctlm_last_ctr = 0u;                                                      /* control: our own hour (0) */
    (void)tsw_rx_ctl(AESFH_CT_TIMEREQ, 2u, req, (unsigned)qn); run_for(3000u);
    CK(g_ts_served == 0u && g_ts_badresp == 1u, "  control: judged in OUR hour it is refused (served=%u)", g_ts_served);
    /* (b) an out-of-window request is answered — at most once per TS_OOW_SERVE_MS (a replay cannot drive the PA) */
    reset(); g_master = 1; g_ctlm_last_oow = 1u;
    qn = aesfh_time_req(req, g_hseed, 2u, 44u, 0u, 0x6161u, PWR_MID, 0);
    (void)tsw_rx_ctl(AESFH_CT_TIMEREQ, 2u, req, (unsigned)qn); run_for(3000u);
    (void)tsw_rx_ctl(AESFH_CT_TIMEREQ, 2u, req, (unsigned)qn); run_for(3000u);
    CK(g_ts_served == 1u && g_ts_oow_served == 1u && g_ts_oow_replay == 1u,
       "★ #281/#316 C6 out of window: ONE answer, the replay held back (served=%u replay=%u)", g_ts_served, g_ts_oow_replay);
    CK(g_learn_n == 0u, "★ #38 S2 an out-of-window request (served without the replay high-water) learns NO identity (learned %u)", g_learn_n);
    g_ctlm_last_ctr += 3u;                                     /* a FRESH request inside the hold-off: rate-limited */
    (void)tsw_rx_ctl(AESFH_CT_TIMEREQ, 2u, req, (unsigned)qn); run_for(3000u);
    CK(g_ts_served == 1u && g_ts_oow_ratelim == 1u,
       "★ #281 a fresh out-of-window request inside TS_OOW_SERVE_MS is held back too (served=%u held=%u)", g_ts_served, g_ts_oow_ratelim);
    g_ctlm_last_ctr -= 3u;                                     /* back to the first request's counter */
    run_for(TS_OOW_SERVE_MS);
    (void)tsw_rx_ctl(AESFH_CT_TIMEREQ, 2u, req, (unsigned)qn); run_for(3000u);
    CK(g_ts_served == 1u && g_ts_oow_replay == 2u,
       "★ #316 C6 the SAME request (same counter) after the hold-off is a REPLAY: not answered (served=%u replay=%u)",
       g_ts_served, g_ts_oow_replay);
    g_ctlm_last_ctr += 7u;                                     /* a lost clock asks again: a FRESH counter */
    (void)tsw_rx_ctl(AESFH_CT_TIMEREQ, 2u, req, (unsigned)qn); run_for(3000u);
    CK(g_ts_served == 2u, "★ #281 ...and a FRESH request is answered again once the hold-off has passed (served=%u)", g_ts_served);
    /* a second foreground ask while the first is still being aired joins it (no restart at Very Low) */
    reset(); (void)tsw_request(0);
    { unsigned w = 0; while (!g_ts_job_aired && w++ < 50u) run_for(100u); }   /* "being aired": let it key first */
    { unsigned tx0 = g_tx; (void)tsw_request(0);
      CK(g_ts_job_aired && g_ts_fg_joined == 1u && g_tx == tx0, "★ #337 C2-3 a foreground ask during an exchange joins it (joined=%u)", g_ts_fg_joined); }
    /* ...but a background ask that has not aired yet (still in its quiet wait) is replaced, not joined */
    reset(); (void)tsw_request_q(TS_BG_QUIET_MS);
    { unsigned aired = g_ts_job_aired; (void)tsw_request(0);
      CK(!aired && g_ts_fg_joined == 0u, "★ #337 C3-2 Sync Now does not wait behind an un-aired background ask (aired=%u joined=%u)",
         aired, g_ts_fg_joined); }
    reset(); g_master = 1; g_ctlm_last_oow = 1u; g_ctlm_last_ctr = 1000u; qn = aesfh_time_req(req, g_hseed, 2u, 44u, 0u, 0x6161u, PWR_MID, 0);
    (void)tsw_rx_ctl(AESFH_CT_TIMEREQ, 2u, req, (unsigned)qn); run_for(3000u);
    g_ctlm_last_ctr += 7u; run_for(TS_OOW_SERVE_MS); (void)tsw_rx_ctl(AESFH_CT_TIMEREQ, 2u, req, (unsigned)qn); run_for(3000u);
    /* an older captured request (A, after B) replayed past the hold-off: below the high-water -> not answered */
    g_ctlm_last_ctr -= 5u; run_for(TS_OOW_SERVE_MS);
    (void)tsw_rx_ctl(AESFH_CT_TIMEREQ, 2u, req, (unsigned)qn); run_for(3000u);
    CK(g_ts_served == 2u && g_ts_oow_replay == 1u,
       "★ #337 C2-1 alternating two captured requests (A,B,A) does not buy a reply every hold-off (served=%u replay=%u)",
       g_ts_served, g_ts_oow_replay);
    /* the asker's ramp inside the hold-off: the next try at a higher level is answered; the same level is held */
    reset(); g_master = 1; g_ctlm_last_oow = 1u; g_ctlm_last_ctr = 1000u;
    qn = aesfh_time_req(req, g_hseed, 2u, 44u, 0u, 0x6161u, PWR_VLOW, 0);
    (void)tsw_rx_ctl(AESFH_CT_TIMEREQ, 2u, req, (unsigned)qn); run_for(3000u);
    g_ctlm_last_ctr += 2u; (void)tsw_rx_ctl(AESFH_CT_TIMEREQ, 2u, req, (unsigned)qn); run_for(3000u);   /* same level: held */
    { unsigned held = g_ts_oow_ratelim;
      g_ctlm_last_ctr += 2u; qn = aesfh_time_req(req, g_hseed, 2u, 44u, 0u, 0x6161u, PWR_LOW, 0);
      (void)tsw_rx_ctl(AESFH_CT_TIMEREQ, 2u, req, (unsigned)qn); run_for(3000u);
      CK(held == 1u && g_ts_served == 2u, "★ #337 C3-5 the ramp's next level is answered inside the hold-off (held=%u served=%u)",
         held, g_ts_served); }
    /* a radio that lost its backup domain asks with a counter below the mark: held as a replay while the mark is young,
     * answered once it has aged (it would otherwise be locked out until this radio rebooted) */
    reset(); g_master = 1; g_ctlm_last_oow = 1u; g_ctlm_last_ctr = 1000u; qn = aesfh_time_req(req, g_hseed, 2u, 44u, 0u, 0x6161u, PWR_MID, 0);
    (void)tsw_rx_ctl(AESFH_CT_TIMEREQ, 2u, req, (unsigned)qn); run_for(3000u);
    g_ctlm_last_ctr = 40u; run_for(TS_OOW_SERVE_MS);                     /* the lost clock's low counter, mark still young */
    (void)tsw_rx_ctl(AESFH_CT_TIMEREQ, 2u, req, (unsigned)qn); run_for(3000u);
    CK(g_ts_served == 1u && g_ts_oow_replay == 1u, "★ #337 C3-1 a lower counter while the mark is young is held (served=%u replay=%u held=%u oows=%u)",
       g_ts_served, g_ts_oow_replay, g_ts_oow_ratelim, g_ts_oow_served);
    g_ctlm_last_ctr = 42u; run_for(TS_OOW_HW_AGE_MS);
    (void)tsw_rx_ctl(AESFH_CT_TIMEREQ, 2u, req, (unsigned)qn); run_for(3000u);
    CK(g_ts_served == 2u, "★ #337 C3-1 ...and answered once the mark has aged: a lost-clock radio is not locked out (served=%u)", g_ts_served);
    /* (b2) the sender mints its pseudonym in its counter's hour, not its clock's (a clock set back keeps a later counter) */
    reset(); g_seq = 7u * 3600u * AESFH_CTR_PER_SEC;          /* counter in hour 7; ctrl_epoch() (the clock's hour) is 0 */
    { unsigned before = g_tx; uint32_t n7 = 0, n0 = 0;
      (void)tsw_request(0); run_for(500u);
      int ok7 = aesfh_time_req_check(g_air_msg[before], g_air_len[before], g_hseed, AESFH_PB_MAX, 7u, 1, &n7, 0, 0, 0) >= 0;
      int ok0 = aesfh_time_req_check(g_air_msg[before], g_air_len[before], g_hseed, AESFH_PB_MAX, 0u, 1, &n0, 0, 0, 0) >= 0;
      CK(ok7 && !ok0, "★ #281 the request's pseudonym is in the COUNTER's hour (7: %d, clock's 0: %d)", ok7, ok0); }
    g_seq = 1000u;
    /* (c) an unsynced slave 200 000 s behind its master: one authenticated reply sets the clock */
    reset(); g_master_idx = 2u; base = g_rtc_ms;
    answer(ask_once(), 2u, 200000000, 1u, AESFH_TSF_MASTER); g_ts_bg_armed = 0;
    CK(g_ts_coarse == 1u && g_rtc_set_n == 1u && g_ts.n[TS_ACCEPT_COARSE] == 1u,
       "★ #281 an UNSYNCED slave takes a coarse SET from its master (coarse=%u)", g_ts_coarse);
    CK((int32_t)(g_rtc_ms - base) > 199990000 && (int32_t)(g_rtc_ms - base) < 200010000,
       "★ #281 ...to the master's time, within 10 s (moved %d ms)", (int)(g_rtc_ms - base));
    CK(g_ts_applied == 0u && tsw_rank() == TS_STRATUM_NONE, "  ...claiming no rank: the fine sync earns it");
    /* (c2) the same set, but the RTC refuses the write: nothing is recorded as set, nothing as unapplied */
    reset(); g_master_idx = 2u; base = g_rtc_ms; g_rtc_set_fails = 1;
    { uint32_t sub0 = g_ts_subsec, cf0 = g_ts_coarse_failed;
      answer(ask_once(), 2u, 200000000, 1u, AESFH_TSF_MASTER); g_ts_bg_armed = 0; g_rtc_set_fails = 0;
      CK(g_rtc_set_n == 1u && g_ts_coarse == 0u && g_ts_coarse_failed == cf0 + 1u && g_ts_subsec == sub0 &&
         g_ts.n[TS_ACCEPT_COARSE] == 0u && !g_ts.have_set,
         "★ #337 C4-2 a REFUSED coarse set left a trace (coarse=%u failed=+%u unapplied=+%u accept=%u have_set=%u)",
         g_ts_coarse, g_ts_coarse_failed - cf0, g_ts_subsec - sub0, g_ts.n[TS_ACCEPT_COARSE], (unsigned)g_ts.have_set); }
    /* (c3) the same set with Time Sync off: no set, no trace, and not counted as an RTC failure */
    reset(); g_master_idx = 2u; base = g_rtc_ms; g_ts_on = 0;
    { uint32_t cf0 = g_ts_coarse_failed, n0 = g_rtc_set_n;
      answer(ask_once(), 2u, 200000000, 1u, AESFH_TSF_MASTER); g_ts_bg_armed = 0; g_ts_on = 1;
      CK(g_rtc_set_n == n0 && g_ts_coarse == 0u && g_ts_coarse_failed == cf0 && g_ts.n[TS_ACCEPT_COARSE] == 0u
         && !g_ts.have_set && g_ts.sync_peer == 0xFFFFu,
         "★ #337 C6-1 a coarse set with Time Sync OFF left a trace (sets=+%u coarse=%u failed=+%u accept=%u have_set=%u)",
         g_rtc_set_n - n0, g_ts_coarse, g_ts_coarse_failed - cf0, g_ts.n[TS_ACCEPT_COARSE], (unsigned)g_ts.have_set); }
    /* (c4) the same set while a bench run has time sync paused: exactly as Off — the pause gates like the setting */
    reset(); g_master_idx = 2u; base = g_rtc_ms; g_ts_paused = 1;
    { uint32_t cf0 = g_ts_coarse_failed, n0 = g_rtc_set_n;
      answer(ask_once(), 2u, 200000000, 1u, AESFH_TSF_MASTER); g_ts_bg_armed = 0; g_ts_paused = 0;
      CK(g_rtc_set_n == n0 && g_ts_coarse == 0u && g_ts_coarse_failed == cf0 && g_ts.n[TS_ACCEPT_COARSE] == 0u
         && !g_ts.have_set && g_ts.sync_peer == 0xFFFFu,
         "★ #392 a coarse set while PAUSED stepped the clock or left a trace (sets=+%u coarse=%u failed=+%u accept=%u)",
         g_rtc_set_n - n0, g_ts_coarse, g_ts_coarse_failed - cf0, g_ts.n[TS_ACCEPT_COARSE]); }
    /* ...and a refused set is paced like a give-up (the no-reply backoff), not re-asked at the confirm rate */
    reset(); g_master_idx = 2u; g_rtc_set_fails = 1;
    { uint8_t gu0 = g_ts_giveups;
      answer(ask_once(), 2u, 200000000, 1u, AESFH_TSF_MASTER); g_rtc_set_fails = 0;
      CK(g_ts_giveups == (uint8_t)(gu0 + 1u), "★ #337 C5-3 a refused coarse set is not counted as a give-up (giveups %u -> %u)",
         gu0, g_ts_giveups); g_ts_bg_armed = 0; }
    /* ...and the undo keeps what the decision dropped for a clock that cannot be right: a radio that was synced, whose clock
     * went bad, must not get its rank back because the set failed */
    reset(); g_master_idx = 2u; g_rtc_set_fails = 1; g_clock_bad = 1;
    g_ts.synced = 1; g_ts.stratum = 2; g_ts.synced_ms = xch_now();
    answer(ask_once(), 2u, 200000000, 1u, AESFH_TSF_MASTER); g_ts_bg_armed = 0; g_rtc_set_fails = 0; g_clock_bad = 0;
    CK(!g_ts.synced && g_ts.stratum == TS_STRATUM_NONE,
       "★ #337 C5-2 a refused set gave a bad-clock radio its rank back (synced=%u stratum=%u)", (unsigned)g_ts.synced, (unsigned)g_ts.stratum);
    /* (d) a synced slave refuses the same jump */
    reset(); g_master_idx = 2u;
    for (int i = 0; i < 3; i++) { answer(ask_once(), 2u, 90000, 1u, AESFH_TSF_MASTER); g_ts_bg_armed = 0; run_for(61000u); }
    base = g_rtc_ms;
    answer(ask_once(), 2u, 200000000, 1u, AESFH_TSF_MASTER);
    CK(g_ts.n[TS_REJ_BOUND] == 1u && g_ts_coarse == 0u && (int32_t)(g_rtc_ms - base) < 10000,
       "★ #281 a SYNCED slave still REFUSES a >24 h jump (bound=%u coarse=%u)", g_ts.n[TS_REJ_BOUND], g_ts_coarse);
    /* (e) the hardware case: synced at boot, then its own clock wiped (reads before the build) -> it takes the set */
    g_clock_bad = 1; base = g_rtc_ms;
    answer(ask_once(), 2u, 200000000, 1u, AESFH_TSF_MASTER);
    CK(g_ts_coarse == 1u && (int32_t)(g_rtc_ms - base) > 199990000,
       "★ #281 a synced slave whose OWN clock is implausible takes the master's set (coarse=%u)", g_ts_coarse);
}

/* There is no deadband, on the wire either. A follower a few tens of ms off its master takes the estimate from the one
 * exchange that measured it — counted (`rtc sync` trimmed=), with no "TIME STEPPED" notice (it is routine: once per sync),
 * no step rate-limit taken, and the next ask a whole Auto Sync period away. (Measured without it: a follower read 32 / 49 /
 * 30 ms on three exchanges and was never corrected.) The non-firing cases leave the clock where it is and read IN-STEP (the
 * rank it measured stands): Time Sync Off, a bench pause, a clock that refuses the step, a call being received. At and
 * beyond TS_TRIM_MS one estimate moves nothing (the confirm series). */
static void t_trim(void)
{
    char st[16]; uint32_t base, notes, n; int32_t moved;
    for (int d = -30; d <= 30; d += 60) {                       /* behind and ahead */
        reset(); g_master_idx = 2u; g_ts_trimmed = 0;
        n = ask_once(); base = g_rtc_ms; notes = g_notes;
        answer(n, 2u, d, 1u, AESFH_TSF_MASTER);
        moved = (int32_t)(g_rtc_ms - base);
        CK(g_ts_last_action == (uint8_t)TS_TRIM && moved == g_ts_last_off && moved != 0 && (moved < 0) == (d < 0)
           && g_ts_trimmed == 1u && g_ts_applied == 0u,
           "★ #85 a follower %d ms off takes the estimate at once (verdict %s, clock moved %d ms, estimate %d, trimmed=%u applied=%u)",
           d, g_ts_last_action < (uint8_t)TS__N ? tsw_action_name((ts_action)g_ts_last_action) : "-", (int)moved, (int)g_ts_last_off,
           g_ts_trimmed, g_ts_applied);
        CK(g_notes == notes, "  ...with no notice on the screen (%u)", g_notes - notes);
        CK(tsw_rank() == 2u && g_ts.n[TS_TRIM] == 1u && g_ts.n[TS_INSTEP] == 0u && !g_ts.have_set && g_ts.sync_peer == 2u,
           "  ...rank 2 behind its master, counted as TRIM, no step rate-limit taken (rank %u trim=%u have_set=%u)",
           tsw_rank(), g_ts.n[TS_TRIM], (unsigned)g_ts.have_set);
        CK(g_ts_bg_armed && g_ts_bg_periodic && (int32_t)(g_ts_bg_due - xch_now()) == (int32_t)TS_AUTO_MS[TS_AUTO_DEFAULT],
           "  ...the next ask is one Auto Sync period away (%d ms)", (int)(g_ts_bg_due - xch_now()));
        g_ts_bg_armed = 0; run_for(3000u);                      /* the exchange job closes (the row reads SYNCING until it has) */
        ts_menu_status(st);
        CK(strncmp(st, "SYNC R2 ", 8) == 0, "  ...and the Time row says who it follows (%s)", st);
    }
    /* the non-firing cases: nothing moves, the verdict is IN-STEP, the rank stands, nothing is warned or counted as unapplied */
    for (int arm = 0; arm < 4; arm++) {
        static const char *const W[4] = { "rtc refused", "time sync off", "paused", "receiving a call" };
        uint32_t sub0;
        reset(); g_master_idx = 2u; g_ts_trimmed = 0; sub0 = g_ts_subsec;
        if (arm == 0) g_adj_fails = 1; else if (arm == 1) g_ts_on = 0; else if (arm == 2) g_ts_paused = 1; else g_rx_call = 1;
        n = ask_once(); base = g_rtc_ms; notes = g_notes;
        answer(n, 2u, 30, 1u, AESFH_TSF_MASTER);
        moved = (int32_t)(g_rtc_ms - base);
        g_adj_fails = 0; g_ts_on = 1; g_ts_paused = 0; g_rx_call = 0;
        CK(moved == 0 && g_ts_trimmed == 0u && g_ts_applied == 0u && g_ts_last_action == (uint8_t)TS_INSTEP
           && g_ts.n[TS_TRIM] == 0u && g_ts.n[TS_INSTEP] == 1u && g_ts_subsec == sub0 && g_notes == notes && tsw_rank() == 2u,
           "★ #85 (%s) the 30 ms is NOT applied: clock moved %d, verdict %s, trim=%u instep=%u unapplied+%u notes+%u rank %u",
           W[arm], (int)moved, g_ts_last_action < (uint8_t)TS__N ? tsw_action_name((ts_action)g_ts_last_action) : "-",
           g_ts.n[TS_TRIM], g_ts.n[TS_INSTEP], g_ts_subsec - sub0, g_notes - notes, tsw_rank());
    }
    /* at the bound and beyond, one estimate moves nothing */
    reset(); g_master_idx = 2u; g_ts_trimmed = 0;
    n = ask_once(); base = g_rtc_ms;
    answer(n, 2u, 60, 1u, AESFH_TSF_MASTER);
    CK((int32_t)(g_rtc_ms - base) == 0 && g_ts_last_action == (uint8_t)TS_CONFIRMING && g_ts_trimmed == 0u && g_ts_last_off >= TS_TRIM_MS,
       "★ #85 a 60 ms offset is not a trim: one estimate (%d ms) moves nothing (verdict %s)", (int)g_ts_last_off,
       g_ts_last_action < (uint8_t)TS__N ? tsw_action_name((ts_action)g_ts_last_action) : "-");
}

static void t_net_authority(void)
{
    char st[16]; uint8_t rank = 0, fl = 0; uint8_t req[AESFH_CTRL_MAX]; size_t qn; uint32_t base;
    /* the master answers at rank 1 (hand-set) with the MASTER flag */
    reset(); g_master = 1;
    qn = aesfh_time_req(req, g_hseed, 2u, 44u, 0u, 0x1234u, PWR_MID, 0);
    (void)tsw_rx_ctl(AESFH_CT_TIMEREQ, 2u, req, (unsigned)qn);
    run_for(3000u);
    CK(g_tx == 1 && aesfh_time_resp_check(g_air_msg[0], g_air_len[0], g_hseed, AESFH_PB_MAX, 0u, 1, 0x1234u,
                                          0, 0, &rank, &fl, 0, NULL, 0, 0) >= 0
       && rank == 1u && fl == AESFH_TSF_MASTER, "★ the master answers at RANK 1 with the MASTER flag (rank %u flags %u)", rank, fl);
    ts_menu_status(st);
    CK(strcmp(st, "MASTER") == 0, "and its Time row says MASTER (%s)", st);
    /* a slave follows its master: 3 agreeing replies 90 s ahead -> the clock steps, rank 2, status names it */
    reset(); g_master_idx = 2u; base = g_rtc_ms;
    /* the scheduler is kept out of this test (it is t_scheduler's subject): its asks would spend host time on
     * airings, and this check infers the step from the clock */
    for (int i = 0; i < 3; i++) { answer(ask_once(), 2u, 90000, 1u, AESFH_TSF_MASTER); g_ts_bg_armed = 0; run_for(61000u); }
    CK(g_ts_applied == 1u && (int32_t)(g_rtc_ms - base) > 90000 + 3 * 61000,
       "★ a slave FOLLOWS a hand-set master (one step, +90 s) (applied=%u)", g_ts_applied);
    CK(tsw_rank() == 2u, "and becomes rank 2 behind it (a relay) (%u)", tsw_rank());
    ts_menu_status(st);
    CK(strncmp(st, "SYNC R2 ", 8) == 0, "★ the Time row says who it follows (%s)", st);
    /* the same three agreeing replies, but the step does not land (the fine clock refuses it / Time Sync is off): the radio
     * must not come out of it synced at rank 2 — it would serve that rank in every TIMERESP — nor rate-limited as if it had
     * stepped. */
    for (int arm = 0; arm < 3; arm++) {   /* arm 2: a bench run's pause, which must gate exactly as Off */
      uint32_t sub0;
      reset(); g_master_idx = 2u; base = g_rtc_ms; sub0 = g_ts_subsec;
      if (arm == 0) g_adj_fails = 1; else if (arm == 1) g_ts_on = 0; else g_ts_paused = 1;
      for (int i = 0; i < 3; i++) { answer(ask_once(), 2u, 90000, 1u, AESFH_TSF_MASTER); g_ts_bg_armed = 0; run_for(61000u); }
      g_adj_fails = 0; g_ts_on = 1; g_ts_paused = 0;
      CK(g_ts_applied == 0u && tsw_rank() == TS_STRATUM_NONE && !g_ts.synced && !g_ts.have_set && g_ts.n[TS_ACCEPT] == 0u
         && g_ts.sync_peer == 0xFFFFu,
         "★ #337 C6-1 (%s) an UNAPPLIED fine step left a trace (applied=%u rank=%u synced=%u have_set=%u accept=%u peer=%u)",
         arm == 2 ? "paused" : arm ? "time sync off" : "rtc refused", g_ts_applied, tsw_rank(), (unsigned)g_ts.synced, (unsigned)g_ts.have_set,
         g_ts.n[TS_ACCEPT], (unsigned)g_ts.sync_peer);
      CK(arm ? g_ts_subsec == sub0 : g_ts_subsec == sub0 + 1u, "★ #337 C6-1 (%s) UNAPPLIED counted %u", arm == 2 ? "paused" : arm ? "off" : "rtc",
         g_ts_subsec - sub0);
    }
    /* the same exchanges while a plain voice over is being received (no call FSM): defer, never step */
    reset(); g_master_idx = 2u; base = g_rtc_ms; g_rx_call = 1;
    for (int i = 0; i < 3; i++) { answer(ask_once(), 2u, 90000, 1u, AESFH_TSF_MASTER); g_ts_bg_armed = 0; run_for(61000u); }
    CK(g_ts_applied == 0u && g_ts.n[TS_DEFER] >= 1u,
       "★ #337 C2-2 a slave RECEIVING an over (call FSM idle) defers the step (applied=%u defer=%u)", g_ts_applied, g_ts.n[TS_DEFER]);
    g_rx_call = 0;
    /* a rival claiming master is not this slave's master -> refused */
    reset(); g_master_idx = 2u;
    answer(ask_once(), 5u, 90000, 1u, AESFH_TSF_MASTER);
    CK(g_ts.n[TS_REJ_CHAIN] == 1u, "★ a rival master (not ours) is REFUSED");
    /* the master is known by its DMR ID (mastership's space); replies name the sender by roster idx */
    reset(); g_pb_dmr_base = 50000u; g_master_idx = (uint16_t)(50000u + 2u);
    answer(ask_once(), 2u, 90000, 1u, AESFH_TSF_MASTER);
    CK(g_ts.n[TS_REJ_CHAIN] == 0u && g_ts.n[TS_CONFIRMING] == 1u,
       "★ #298 the master, known by DMR ID, replying from roster idx 2 IS on the chain (chain-rej=%u)", g_ts.n[TS_REJ_CHAIN]);
    reset(); g_pb_dmr_base = 50000u; g_master_idx = (uint16_t)(50000u + 2u);
    answer(ask_once(), 5u, 90000, 1u, AESFH_TSF_MASTER);
    CK(g_ts.n[TS_REJ_CHAIN] == 1u, "★ #298 …and a rival (roster idx 5, another DMR ID) is still REFUSED");
    reset(); g_pb_unknown = 1; g_master_idx = (uint16_t)(50000u + 2u);
    answer(ask_once(), 2u, 90000, 1u, AESFH_TSF_MASTER);
    CK(g_ts.n[TS_REJ_CHAIN] == 0u, "★ #298 a replier the roster cannot map yet: its MASTER flag decides, as with no master known");
    reset(); g_pb_unknown = 1; g_master_idx = (uint16_t)(50000u + 2u);
    answer(ask_once(), 2u, 90000, TS_STRATUM_NONE, 0u);
    CK(g_ts.n[TS_REJ_CHAIN] == 1u, "★ #298 …but an unmappable replier WITHOUT the flag (and no rank) is refused");
    /* the master asks (e.g. an operator's Sync Now) -> it takes nobody's time */
    reset(); g_master = 1; g_master_idx = 1u;
    answer(ask_once(), 2u, 90000, 2u, 0u);
    CK(g_ts.n[TS_REJ_SELF_MASTER] == 1u && g_ts_applied == 0, "★ the master takes time from NOBODY");
    /* the GPS rule, through the firmware's predicate */
    reset(); g_master_idx = 2u;
    CK(tsw_gps_may_set() == 0, "★ a paired slave with no word from the chain may NOT follow its own GPS");
    answer(ask_once(), 2u, 40, 0u, AESFH_TSF_MASTER | AESFH_TSF_GPS);
    CK(tsw_gps_may_set() == 1, "★ once the MASTER says it is on GPS, it may");
    g_seed = 0;
    CK(tsw_gps_may_set() == 1, "an unpaired radio always may");
}

/* The background scheduler: a slave keeps itself in step with no operator — at boot, after pairing, and periodically; paced
 * by each decision; every scheduled ask a background job (waits for a quiet channel). */
static void t_scheduler(void)
{
    uint32_t n, t_ans;
    /* boot: armed -> one background ask once the channel is quiet */
    reset(); g_master_idx = 2u; g_ts_bg_armed = 1; g_ts_bg_due = k_ticks;
    g_pahot_seq++;                                         /* an over just ended: the quiet starts now */
    run_for(4000u);
    CK(g_tx == 0, "★ the boot sync waits for a QUIET channel (tx=%u)", g_tx);
    run_for(2000u);
    CK(g_tx == 1 && g_ts_bg_sent == 1, "★ …then asks by itself — no operator (tx=%u sent=%u)", g_tx, g_ts_bg_sent);
    /* CONFIRMING -> the next ask ~15 s later, again in the background */
    n = 0; (void)aesfh_time_req_check(g_air_msg[0], g_air_len[0], g_hseed, AESFH_PB_MAX, 0u, 1, &n, 0, 0, 0);
    answer(n, 2u, 90000, 1u, AESFH_TSF_MASTER); t_ans = k_ticks;
    run_for(TS_BG_CONFIRM_MS + TS_BG_QUIET_MS + 3000u);
    CK(g_tx >= 2 && g_air_start[1] - t_ans >= TS_BG_CONFIRM_MS && g_air_start[1] - t_ans < TS_BG_CONFIRM_MS + TS_BG_QUIET_MS + 100u,
       "★ CONFIRMING -> asks again after %u s (%u ms)",
       TS_BG_CONFIRM_MS / 1000u, g_air_start[1] - t_ans);
    /* two more agreeing answers -> ACCEPT: the clock steps, and the next ask waits for the Auto Sync period */
    for (int i = 0; i < 2; i++) {
        unsigned k = g_tx - 1u;
        n = 0; (void)aesfh_time_req_check(g_air_msg[k], g_air_len[k], g_hseed, AESFH_PB_MAX, 0u, 1, &n, 0, 0, 0);
        answer(n, 2u, 90000, 1u, AESFH_TSF_MASTER);
        if (i == 0) run_for(TS_BG_CONFIRM_MS + TS_BG_QUIET_MS + 3000u);
    }
    CK(g_ts_applied == 1u, "★ the background alone converged the clock (applied=%u)", g_ts_applied);
    n = g_tx; run_for(TS_AUTO_MS[TS_AUTO_DEFAULT] - 60000u);
    CK(g_tx == n, "★ in step -> quiet until the Auto Sync period (tx %u -> %u)", n, g_tx);
    run_for(60000u + TS_BG_QUIET_MS + 3000u);
    CK(g_tx >= n + 1u && g_air_start[n] - g_air_start[0] > TS_AUTO_MS[TS_AUTO_DEFAULT],
       "…then the periodic re-check (tx %u -> %u)", n, g_tx);
    /* Auto Sync Off: in step -> nothing more is scheduled */
    reset(); g_master_idx = 2u; g_ts_auto = 0u;
    (void)tsw_request(0); run_for(500u);
    n = 0; (void)aesfh_time_req_check(g_air_msg[0], g_air_len[0], g_hseed, AESFH_PB_MAX, 0u, 1, &n, 0, 0, 0);
    answer(n, 2u, 20, 1u, AESFH_TSF_MASTER);   /* one reply; whatever it decides, Auto Sync OFF must schedule nothing after it */
    run_for(3600000u);
    CK(g_tx == 1 && !g_ts_bg_armed, "★ Auto Sync OFF: in step and nothing periodic (tx=%u)", g_tx);
    /* the menu changes Auto Sync while a periodic re-check is already armed under the old period */
    reset(); g_master_idx = 2u;
    tsw_bg_after(TS_ACCEPT);                                    /* in step: the re-check is armed for the default period */
    g_ts_auto = 0u; tsw_auto_changed();                         /* the menu: Auto Sync Off */
    run_for(2u * 3600000u);
    CK(g_tx == 0 && !g_ts_bg_armed, "★ #297 Auto Sync Off CANCELS the re-check already armed (tx=%u)", g_tx);
    /* Off -> 5 min must resume asking (re-timing only an armed re-check would not) */
    { uint32_t t_on = k_ticks;
      g_ts_auto = 1u; tsw_auto_changed();
      run_for(TS_AUTO_MS[1] + TS_BG_QUIET_MS + 3000u);
      CK(g_tx >= 1 && g_air_start[0] - t_on >= TS_AUTO_MS[1],
         "★ #297 Auto Sync Off -> 5 min RESUMES the periodic re-check (tx=%u, first ask +%u ms)", g_tx, g_tx ? g_air_start[0] - t_on : 0u); }
    reset(); g_master_idx = 2u; g_ts_auto = 4u;                 /* 60 min */
    tsw_bg_after(TS_ACCEPT);
    run_for(60000u);
    { uint32_t t_chg = k_ticks;
      g_ts_auto = 1u; tsw_auto_changed();                       /* the menu: 5 min */
      run_for(TS_AUTO_MS[1] + TS_BG_QUIET_MS + 3000u);
      CK(g_tx >= 1 && g_air_start[0] - t_chg >= TS_AUTO_MS[1] && g_air_start[0] - t_chg < TS_AUTO_MS[1] + TS_BG_QUIET_MS + 3000u,
         "★ #297 60 -> 5 min re-times the armed re-check from the change (tx=%u, first ask +%u ms)",
         g_tx, g_tx ? g_air_start[0] - t_chg : 0u); }
    reset(); g_master_idx = 2u; g_ts_bg_armed = 1; g_ts_bg_due = k_ticks;   /* a non-periodic ask (boot / convergence) */
    g_ts_auto = 0u; tsw_auto_changed();
    run_for(TS_BG_QUIET_MS + 3000u);
    CK(g_tx >= 1, "★ #297 Auto Sync Off leaves a boot/convergence ask alone — Off is not 'never sync' (tx=%u)", g_tx);
    /* an un-armed radio (boot arm not done) cannot receive a reply -> it does not ask yet */
    reset(); g_master_idx = 2u; g_mode_armed = 0; g_ts_bg_armed = 1; g_ts_bg_due = k_ticks;
    run_for(30000u);
    CK(g_tx == 0, "★ not DMR-armed yet -> no background ask (tx=%u)", g_tx);
    g_mode_armed = 1; run_for(TS_BG_QUIET_MS + 2000u);
    CK(g_tx >= 1, "…and it asks once the radio is armed (tx=%u)", g_tx);
    /* the master never asks; Time Sync Off never asks */
    reset(); g_master = 1; g_ts_bg_armed = 1; g_ts_bg_due = k_ticks;
    run_for(60000u);
    CK(g_tx == 0, "★ the MASTER never asks (tx=%u)", g_tx);
    reset(); g_master_idx = 2u; g_ts_on = 0; g_ts_bg_armed = 1; g_ts_bg_due = k_ticks;
    run_for(60000u);
    CK(g_tx == 0, "★ Time Sync OFF: no background ask (tx=%u)", g_tx);
    g_ts_on = 1;
    /* The bench pause is not the setting. `rtc sync pause` blocks the background ask like Off but leaves g_ts_on — the value
     * prefs_save stores — On; `resume` lets it go; `rtc sync on|off` is the menu's Time Sync, via its setter. */
    { char a0[] = "rtc", a1[] = "sync", ap[] = "pause", ar[] = "resume", aon[] = "on", aoff[] = "off";
      char *avp[] = { a0, a1, ap }, *avr[] = { a0, a1, ar }, *avon[] = { a0, a1, aon }, *avoff[] = { a0, a1, aoff };
      reset(); g_master_idx = 2u; g_ts_bg_armed = 1; g_ts_bg_due = k_ticks;
      tsw_cmd(3, avp);
      CK(g_ts_on == 1 && g_ts_paused == 1, "★ #392 `rtc sync pause` changed the operator's Time Sync (on=%u paused=%u)",
         g_ts_on, g_ts_paused);
      run_for(60000u);
      CK(g_tx == 0, "★ #392 PAUSED: no background ask (tx=%u)", g_tx);
      tsw_cmd(3, avr);
      run_for(TS_BG_QUIET_MS + 2000u);
      CK(g_ts_paused == 0 && g_tx >= 1, "★ #392 RESUMED: the background ask goes out (paused=%u tx=%u)", g_ts_paused, g_tx);
      g_menu_set_n = 0; tsw_cmd(3, avoff);
      CK(g_menu_set_n == 1 && g_menu_set_id == SET_TIME_SYNC && g_menu_set_v == 0u && g_ts_on == 1,
         "★ #392 `rtc sync off` must go through the menu's setter, not write g_ts_on (sets=%u id=%u v=%u on=%u)",
         g_menu_set_n, g_menu_set_id, (unsigned)g_menu_set_v, g_ts_on);
      g_menu_set_n = 0; tsw_cmd(3, avon);
      CK(g_menu_set_n == 1 && g_menu_set_id == SET_TIME_SYNC && g_menu_set_v == 1u,
         "★ #392 `rtc sync on` must go through the menu's setter (sets=%u id=%u v=%u)", g_menu_set_n, g_menu_set_id,
         (unsigned)g_menu_set_v);
      g_ts_on = 1; }
    /* no reply at all -> the ramp gives up -> back off, then try again */
    reset(); g_master_idx = 2u; g_ts_bg_armed = 1; g_ts_bg_due = k_ticks;
    run_for(40000u);
    CK(g_tx == PWR_LEVELS && g_ts_noreply == 1, "the first ask ramps Very Low..Turbo and gives up (tx=%u)", g_tx);
    run_for(TS_BG_BACKOFF_MS - 40000u);
    CK(g_tx == PWR_LEVELS, "★ …backs off (no ask inside %u s)", TS_BG_BACKOFF_MS / 1000u);
    run_for(40000u);
    CK(g_tx > PWR_LEVELS, "…then tries again (tx=%u)", g_tx);
    /* a background ask whose key is refused must not end background sync: the next ask comes after the give-up backoff
     * (returning with g_ts_bg_armed already 0 would mean no ask ever again) */
    reset(); g_master_idx = 2u; g_ts_bg_armed = 1; g_ts_bg_due = k_ticks; g_keyfail = 1u;
    run_for(5000u);
    CK(g_ts_txfail == 1u && g_tx == 0, "★ #314 C5 the refused key is counted (txfail=%u tx=%u)", g_ts_txfail, g_tx);
    CK(g_ts_bg_armed, "★ #314 C5 …and the next background ask is still scheduled");
    run_for(TS_BG_BACKOFF_MS + TS_BG_QUIET_MS + 6000u);
    CK(g_tx >= 1, "★ #314 C5 …and it goes (tx=%u)", g_tx);
    /* a master that never answers: each give-up doubles the wait, held at the cap — not Turbo every 2 min */
    { uint32_t want = 2u * TS_BG_BACKOFF_MS; unsigned k, guard;
      for (k = 0; k < 6u; k++) {
          uint32_t nr = g_ts_noreply, t_gu; unsigned before;
          for (guard = 0; g_ts_noreply == nr && guard < 120u; guard++) run_for(1000u);   /* this ramp gives up */
          CK(g_ts_noreply == nr + 1u, "★ #307 ramp %u gives up (noreply=%u)", k + 2u, g_ts_noreply);
          t_gu = k_ticks; before = g_tx;
          run_for(want - 2000u);
          CK(g_tx == before, "★ #307 give-up %u: no ask inside %u s (tx %u -> %u)", k + 2u, want / 1000u, before, g_tx);
          run_for(TS_BG_QUIET_MS + 6000u);
          CK(g_tx > before && g_air_last - t_gu >= want, "★ #307 …then the next ramp, %u ms after the give-up",
             g_air_last - t_gu);
          if (want < TS_BG_BACKOFF_MAX_MS) want <<= 1;
      }
      CK(want == TS_BG_BACKOFF_MAX_MS && TS_BG_BACKOFF_MAX_MS <= 32u * 60000u,
         "★ #307 the backoff is held at %u min", TS_BG_BACKOFF_MAX_MS / 60000u); }
    /* ...and the first reply puts it back to the base backoff */
    reset(); g_master_idx = 2u; g_ts_giveups = 4u;
    { uint32_t n = 0;
      (void)tsw_request(0); run_for(500u);
      (void)aesfh_time_req_check(g_air_msg[0], g_air_len[0], g_hseed, AESFH_PB_MAX, 0u, 1, &n, 0, 0, 0);
      answer(n, 2u, 20, 1u, AESFH_TSF_MASTER);
      CK(g_ts_giveups == 0, "★ #307 a reply resets the give-up count (giveups=%u)", g_ts_giveups); }
    g_ts_giveups = 3u; tsw_sync_soon();
    CK(g_ts_giveups == 0, "★ #307 a new pairing resets it too");
    /* pairing: the joiner syncs to its new master straight away */
    reset(); g_master_idx = 2u;
    tsw_sync_soon(); run_for(TS_BG_QUIET_MS + 2000u);
    CK(g_tx >= 1, "★ right after pairing the joiner asks its new master (tx=%u)", g_tx);
    /* the console twin goes through the menu's setter */
    { char a0[] = "rtc", a1[] = "sync", a2[] = "auto", a3[] = "30"; char *av[] = { a0, a1, a2, a3 };
      g_menu_set_n = 0; tsw_cmd(4, av);
      CK(g_menu_set_n == 0, "(host parse_dec returns its default: the value is refused, not guessed)"); }
}

/* Auto Power: one PING at the current voice level per probe (not a ramp), as a background job; the peer's report drives the
 * law; the result moves both power shadows; no reply retries sooner; a fixed level ends it. */
static void ap_pong_for(unsigned i, int8_t they)
{ uint32_t n = 0; uint8_t l = 9; uint8_t pong[AESFH_CTRL_MAX]; size_t pn;
  CK(air_ping(i, &n, &l) >= 0, "airing %u is a PING", i);
  pn = aesfh_pong(pong, g_hseed, 2u, (uint32_t)(900u + i), 0u, n, they, l);
  (void)png_rx_ctl(AESFH_CT_PONG, 2u, pong, (unsigned)pn); }
/* run the idle tick until the next airing (bounded) — a probe's reply must land inside its window */
static void run_to_air(uint32_t max_ms)
{ unsigned t0 = g_tx; uint32_t end = k_ticks + max_ms;
  while (g_tx == t0 && (int32_t)(k_ticks - end) < 0) { xch_service(); png_service(); tsw_service(); k_ticks += 10u; g_rtc_ms += 10u; } }
static void t_autopower(void)
{
    uint32_t n; uint8_t l;
    reset();
    run_for(AP_PERIOD_MS * 2u);
    CK(g_tx == 0, "★ Auto off -> no probe ever (tx=%u)", g_tx);
    g_tx_pl = ap_set(PWR_SET_AUTO); g_pttp_pl = g_tx_pl;          /* settings_apply's case, as written */
    CK(g_ap_on == 1 && g_tx_pl == PWR_VLOW, "★ #461 Auto starts the loop at VERY LOW, not the level it replaced (%u)", g_tx_pl);
    run_for(AP_FIRST_MS + AP_QUIET_MS + 500u);
    CK(g_tx == 1, "★ the first probe airs after AP_FIRST_MS + the quiet wait (tx=%u)", g_tx);
    CK(air_ping(0, &n, &l) >= 0 && l == PWR_VLOW && g_air_lvl[0] == PWR_VLOW, "★ at the VOICE level, carried + keyed (%u/%u)", l, g_air_lvl[0]);
    /* thin margin (+20 < PC_LO_DB) -> up one, on both shadows, silently except the level notice */
    ap_pong_for(0, 20); run_for(100u);
    CK(g_png_state == PNG_ST_DONE && !g_png_auto, "the probe closes on the reply");
    CK(g_tx_pl == PWR_LOW && g_pttp_pl == PWR_LOW, "★ thin -> up to LOW on both shadows (%u/%u)", g_tx_pl, g_pttp_pl);
    { uint32_t a0 = k_ticks;
      run_for(PNG_STEP_MS);
      CK(g_tx == 1, "★ ONE airing per probe — not the Radio Check ramp (tx=%u)", g_tx);
      run_to_air(AP_PERIOD_MS + AP_QUIET_MS);
      CK(g_tx == 2 && k_ticks - a0 < AP_PERIOD_MS, "★ #461 the level just MOVED -> the next probe comes after AP_RETRY_MS (tx=%u, %u ms)",
         g_tx, (unsigned)(k_ticks - a0)); }
    /* in the window with no room below -> hold; three too-loud -> down one */
    ap_pong_for(g_tx - 1u, 50); run_for(100u);
    CK(g_tx_pl == PWR_LOW, "★ in the window (no predicted margin one level down) -> hold (%u)", g_tx_pl);
    for (unsigned k = 0; k < PC_SETTLE; k++) {
        run_to_air(AP_PERIOD_MS + AP_QUIET_MS); ap_pong_for(g_tx - 1u, 95); run_for(100u);
        if (k + 1u < PC_SETTLE) CK(g_tx_pl == PWR_LOW, "★ never down on one loud sample (k=%u lvl=%u)", k, g_tx_pl);
    }
    CK(g_tx_pl == PWR_VLOW, "★ PC_SETTLE loud samples -> down one (%u)", g_tx_pl);
    /* a no-reply is held once (not evidence) and retried soon; a second goes back to the last-known-good (LOW) */
    { unsigned t0 = g_tx; uint32_t a0;
      run_to_air(AP_PERIOD_MS + AP_QUIET_MS); CK(g_tx == t0 + 1u, "probe (tx=%u)", g_tx);
      a0 = k_ticks;                                /* (just after the airing: g_air_start holds only 16) */
      run_for(PNG_STEP_MS + 200u);
      CK(g_tx_pl == PWR_VLOW, "★ #461 ONE no-reply HOLDS the level (%u)", g_tx_pl);
      run_to_air(AP_RETRY_MS + AP_QUIET_MS + 200u);
      CK(g_tx == t0 + 2u && k_ticks - a0 < AP_PERIOD_MS,
         "★ and retries after AP_RETRY_MS, not the full period (tx=%u)", g_tx);
      run_for(PNG_STEP_MS + 200u);
      CK(g_tx_pl == PWR_LOW, "★ #461 a SECOND no-reply goes back to last-known-good LOW (%u)", g_tx_pl); }
    /* a manual Radio Check while a probe runs is BUSY; PTT / a received call defers the probe */
    run_to_air(AP_PERIOD_MS + AP_QUIET_MS);
    CK(png_request() == 0, "★ one check at a time: Radio Check is BUSY during a probe");
    ap_pong_for(g_tx - 1u, 50); run_for(PNG_STEP_MS + 200u);
    { unsigned t0 = g_tx; g_rx_call = 1; g_ap_due = xch_now();
      run_for(AP_QUIET_MS * 4u);
      CK(g_tx == t0, "★ a received call holds the background probe (tx=%u)", g_tx);
      g_rx_call = 0; run_for(AP_QUIET_MS + 500u);
      CK(g_tx == t0 + 1u, "then it goes once quiet (tx=%u)", g_tx); run_for(PNG_STEP_MS + 200u); }
    /* a fixed level ends Auto: no more probes, and the level is the one chosen */
    g_tx_pl = ap_set(PWR_HIGH); g_pttp_pl = g_tx_pl;
    { unsigned t0 = g_tx; run_for(AP_PERIOD_MS * 2u);
      CK(!g_ap_on && g_tx == t0 && g_tx_pl == PWR_HIGH, "★ fixed HIGH ends Auto (on=%u tx=%u lvl=%u)", g_ap_on, g_tx - t0, g_tx_pl); }
    g_tx_pl = ap_set(PWR_SET_AUTO); g_pttp_pl = g_tx_pl;
    CK(g_ap_on && g_tx_pl == PWR_VLOW, "★ #461 Auto back on after a fixed HIGH starts at VERY LOW again (%u)", g_tx_pl);
    CK(g_unbracketed == 0 && g_depth == 0, "every probe inside the key bracket");
}

/* A silent channel never climbs. The peer in FM, on another channel or switched off answers nothing; with nobody heard,
 * no-replies are no evidence and the level stays put — and the probes back off (30 -> 60 -> 120 s) instead of keying every
 * 30 s for ever. The control: the same no-replies while the peer is heard, thin (a weak path), do climb. */
static void t_autopower_silent(void)
{
    unsigned i, t0; uint32_t gaps[4] = {0}, last = 0;
    reset(); g_heard = AESFH_PC_HEARD_NONE;
    g_tx_pl = ap_set(PWR_SET_AUTO); g_pttp_pl = g_tx_pl;
    for (i = 0; i < 8u; i++) {
        t0 = g_tx; run_to_air(AP_PERIOD_MS + AP_QUIET_MS + 1000u);
        if (g_tx != t0 + 1u) break;
        if (i >= 1u && i <= 4u) gaps[i - 1u] = k_ticks - last;
        last = k_ticks; run_for(PNG_STEP_MS + 200u);
    }
    CK(i == 8u && g_tx_pl == PWR_VLOW, "★ #461 8 no-replies with NOBODY heard: still VERY LOW (probes %u, lvl %u)", i, g_tx_pl);
    CK(gaps[0] < gaps[1] && gaps[1] < gaps[2] && gaps[2] <= AP_PERIOD_MS + AP_QUIET_MS + PNG_STEP_MS + 1000u,
       "★ #461 ...and the probes back off (gaps %u %u %u %u ms)", (unsigned)gaps[0], (unsigned)gaps[1], (unsigned)gaps[2], (unsigned)gaps[3]);
    reset(); g_heard = 20;                                     /* control: we hear the peer thin */
    g_tx_pl = ap_set(PWR_SET_AUTO); g_pttp_pl = g_tx_pl;
    for (i = 0; i < 8u; i++) { t0 = g_tx; run_to_air(AP_PERIOD_MS + AP_QUIET_MS + 1000u); if (g_tx != t0 + 1u) break; run_for(PNG_STEP_MS + 200u); }
    CK(g_tx_pl == PWR_TURBO, "★ #461 control: the same no-replies with the peer heard THIN climb to TURBO (%u)", g_tx_pl);
}

/* A missing reply is only signal evidence when the clocks agree: our clock implausible -> no probe at all; a no-reply while
 * the net's clocks disagree -> level held (not up); a real reply still drives the law; with no clock evidence a no-reply
 * still steps up (the control arm). */
static void t_autopower_clock(void)
{
    reset();
    g_tx_pl = ap_set(PWR_SET_AUTO); g_pttp_pl = g_tx_pl;
    /* control arm first: no clock evidence, the peer heard — a confirmed no-reply climbs (one alone is held) */
    run_for(AP_FIRST_MS + AP_QUIET_MS + 500u); CK(g_tx == 1, "probe 1 aired (tx=%u)", g_tx);
    run_for(PNG_STEP_MS + 200u);
    CK(g_tx_pl == PWR_VLOW && g_ap_held_skew == 0, "★ #461 control: ONE no-reply holds (%u)", g_tx_pl);
    run_to_air(AP_RETRY_MS + AP_QUIET_MS + 200u); CK(g_tx == 2, "probe 2 aired (tx=%u)", g_tx);
    run_for(PNG_STEP_MS + 200u);
    CK(g_tx_pl == PWR_LOW && g_ap_held_skew == 0, "★ control: a confirmed no-reply, clocks fine -> UP to LOW (%u)", g_tx_pl);
    /* (2) clocks known to disagree: the no-reply is not fed to the law */
    g_skew_recent = 1;
    { unsigned t0 = g_tx, h0 = g_ap_held_skew;
      /* two no-replies in a row: the next probe backs off to 2 x AP_RETRY_MS */
      run_to_air(2u * AP_RETRY_MS + AP_QUIET_MS + 200u); CK(g_tx == t0 + 1u, "probe 3 aired after the backed-off retry (tx=%u)", g_tx);
      run_for(PNG_STEP_MS + 200u);
      CK(g_tx_pl == PWR_LOW && g_pttp_pl == PWR_LOW, "★ no reply while the clocks DISAGREE -> level HELD at LOW (%u)", g_tx_pl);
      CK(g_ap_held_skew == h0 + 1u, "★ ...and counted as held-skew (%u)", g_ap_held_skew);
      CK(g_skew_asked_ms == AP_SKEW_HOLD_MS, "★ ...judged over AP_SKEW_HOLD_MS (%u)", g_skew_asked_ms);
      run_to_air(AP_RETRY_MS + AP_QUIET_MS + 200u);
      CK(g_tx == t0 + 2u, "★ ...and it retries after AP_RETRY_MS (tx=%u)", g_tx); }
    /* a real reply still drives the law even with the mark set (the peer heard us — signal evidence) */
    ap_pong_for(g_tx - 1u, 20); run_for(100u);
    CK(g_png_state == PNG_ST_DONE && g_tx_pl == PWR_MID,
       "★ a REAL (thin) reply still drives the law with the mark set -> up to MID (%u)", g_tx_pl);
    /* (1) our clock implausible: no probe goes out, the level is untouched */
    g_skew_recent = 0; g_clock_bad = 1;
    { unsigned t0 = g_tx, c0 = g_ap_held_clock; uint8_t lv = g_tx_pl;
      run_for(AP_PERIOD_MS * 3u);
      CK(g_tx == t0, "★ our clock implausible -> NO probe airs (tx +%u)", g_tx - t0);
      CK(g_ap_held_clock > c0 && g_tx_pl == lv, "★ ...counted held-clock (%u), level unchanged (%u)", g_ap_held_clock - c0, g_tx_pl);
      g_clock_bad = 0; run_for(AP_RETRY_MS + AP_QUIET_MS + 500u);
      CK(g_tx == t0 + 1u, "★ clock fixed -> probing resumes (tx +%u)", g_tx - t0); run_for(PNG_STEP_MS + 200u); }
}

/* outside DMR nothing is queued: a Radio Check, an Auto Power probe and a time ask all refuse at request time, and the
 * foreground ones say why on screen */
static void t_dmr_only(void)
{
    reset(); g_mode = MODE_ANALOG;
    { unsigned n0 = g_notes;
      CK(png_request() == 0 && g_png_state == PNG_ST_FAILED && !xch_busy(XCH_PING) && g_notes == n0 + 1u,
         "★ C19-3 a Radio Check in ANALOG was queued (or said nothing)"); }
    CK(ap_request() == 0 && !xch_busy(XCH_PING), "★ C19-3 an Auto Power probe in ANALOG was queued");
    { unsigned n0 = g_notes;
      CK(tsw_request_q(0u) == 0 && !g_ts_awaiting && !xch_busy(XCH_TIMEREQ) && g_notes == n0 + 1u,
         "★ C19-3/C19-5 a foreground time ask in ANALOG was queued (or said nothing)");
      n0 = g_notes;
      CK(tsw_request_q(5000u) == 0 && !g_ts_awaiting && g_notes == n0, "★ C19-3 a background time ask in ANALOG (quiet, no banner)"); }
    g_mode = MODE_DMR;
}

/* Identity rides the time sync: each side learns the other's DMR ID + name from an authenticated, encrypted tail — and a
 * radio whose encryption is not ready (a lost clock: why it is asking) sends the plain format, which is still served. */
static void t_identity(void)
{
    static const aesfh_ident PEER_ID = { 1000002u, 6, "R-3C4D" };
    uint8_t req[AESFH_CTRL_MAX], r[AESFH_CTRL_MAX]; size_t qn, rn; aesfh_ident who; uint32_t n0 = 0;
    /* responder: an ask with the peer's identity -> learned; our reply carries ours, encrypted */
    reset();
    qn = aesfh_time_req(req, g_hseed, 2u, 44u, 0u, 0x5150u, PWR_MID, &PEER_ID);
    CK(tsw_rx_ctl(AESFH_CT_TIMEREQ, 2u, req, (unsigned)qn) == 1 && g_learn_n == 1 && g_learn_idx == 2u
       && g_learn.dmr_id == 1000002u && g_learn.len == 6 && !memcmp(g_learn.name, "R-3C4D", 6),
       "★ the RESPONDER learns the asker's DMR ID + name from its ask (learn=%u idx=%u id=%u)", g_learn_n, g_learn_idx, g_learn.dmr_id);
    run_for(3000u);
    memset(&who, 0, sizeof who);
    CK(g_tx == 1 && (g_air_msg[0][1] & AESFH_CF_ENC)
       && aesfh_time_resp_check(g_air_msg[0], g_air_len[0], g_hseed, AESFH_PB_MAX, 0u, 1, 0x5150u,
                                NULL, NULL, NULL, NULL, NULL, NULL, 0, &who) == g_my_idx
       && who.dmr_id == g_me_id && who.len == 6 && !memcmp(who.name, "R-1A2B", 6),
       "★ its REPLY carries OUR identity, encrypted (tx=%u id=%u)", g_tx, who.dmr_id);
    /* asker: our ask carries ours, encrypted; the reply's identity is learned */
    reset();
    (void)tsw_request(0);
    run_for(500u);
    memset(&who, 0, sizeof who);
    CK(g_tx == 1 && (g_air_msg[0][1] & AESFH_CF_ENC)
       && aesfh_time_req_check(g_air_msg[0], g_air_len[0], g_hseed, AESFH_PB_MAX, 0u, 1, &n0, 0, 0, &who) == g_my_idx
       && who.dmr_id == g_me_id && who.len == 6, "★ our ASK carries our identity, encrypted (id=%u)", who.dmr_id);
    rn = aesfh_time_resp(r, g_hseed, 2u, ++g_seq, 0u, n0, g_rtc_ms / 1000u, (uint16_t)(g_rtc_ms % 1000u),
                         AESFH_STRATUM_NONE, 0u, 0u, 0u, &PEER_ID);
    CK(tsw_rx_ctl(AESFH_CT_TIMERESP, 2u, r, (unsigned)rn) == 1 && g_ts_resps == 1 && g_learn_n == 1 && g_learn_idx == 2u
       && g_learn.dmr_id == 1000002u && !memcmp(g_learn.name, "R-3C4D", 6),
       "★ the ASKER learns the responder's identity from its reply (learn=%u)", g_learn_n);
    /* a lost clock: the ask goes plain and tail-less — the older format, which a peer still verifies */
    reset(); g_enc_why = CTLM_ENC_NOCLOCK;
    (void)tsw_request(0);
    run_for(500u);
    memset(&who, 0x5A, sizeof who);
    CK(g_tx == 1 && !(g_air_msg[0][1] & AESFH_CF_ENC) && g_air_len[0] == AESFH_CTRL_HDR + 13u + AESFH_CTRL_TAG
       && aesfh_time_req_check(g_air_msg[0], g_air_len[0], g_hseed, AESFH_PB_MAX, 0u, 1, &n0, 0, 0, &who) == g_my_idx
       && who.dmr_id == 0 && who.len == 0,
       "★ a radio that cannot encrypt (lost clock) asks in the OLD plain format, no name (enc=%u len=%u)",
       (unsigned)(g_air_msg[0][1] & AESFH_CF_ENC), g_air_len[0]);
    /* an older peer's plain ask is still served; it names nobody */
    reset();
    qn = aesfh_time_req(req, g_hseed, 2u, 45u, 0u, 0x5151u, PWR_MID, 0);
    CK(tsw_rx_ctl(AESFH_CT_TIMEREQ, 2u, req, (unsigned)qn) == 1 && g_learn.dmr_id == 0 && g_learn.len == 0,
       "a tail-less ask (older firmware) is served and learns no identity");
    run_for(3000u);
    CK(g_tx == 1 && g_ts_served == 1, "...and answered (tx=%u served=%u)", g_tx, g_ts_served);
}

/* ══ the range test (echo_rec.h, echo_wire.inc.c) ═══════════════════════════════════════════════════════════════════════ */
static void echo_run(uint32_t ms)      /* the console thread's idle tick for `ms`: the keyer, then the range test's service */
{ uint32_t end = k_ticks + ms;
  while ((int32_t)(k_ticks - end) < 0) { xch_service(); echo_service(); k_ticks += 10u; g_boot_ms += 10u; g_menu_ms += 10u; } }
static void echo_reset(void)
{
    reset(); g_my_idx = 1; g_pttp_pl = PWR_MID; g_mode = MODE_DMR; g_tx_active = 0;
    g_rxcap_on = 0; g_rxcap_n = 0; memset(g_rxcap, 0, sizeof g_rxcap); memset(g_rxcap_ev, 0, sizeof g_rxcap_ev);
    g_echo_rec_n = 0; g_echo_rec_vn = 0; g_echo_rec_seq = 0; g_echo_rec_t0 = g_echo_rec_last = g_echo_rec_m0 = 0; g_echo_tx = 0; g_echo_tx_sf = 0;
    g_ptt_sim_n = 0; g_ptt_down = 0; g_ptt_lockout = 0; g_ptt_key_tx = 1; g_pb_caller = 0; g_pb_caller_ms = 0; g_chan_busy = 0;
    g_echo_b = ECHO_B_IDLE; g_echo_b_st = 0; g_echo_end_have = 0; g_echo_kept = 0; g_echo_rec_id = 0; g_echo_rec_id_seq = 0xFFFFu;
    g_echo_b_aired = g_echo_b_okn = 0; g_echo_rec_used = 0xFFFFu; g_echo_req_tk = 0;
    g_echo_replies = 1u; g_echo_replies_ovr = BFH_OVR_NONE; g_echo_state = ECHO_ST_NEVER; g_echo_nrow = 0;
    g_echo_reqs = g_echo_reqs_tx = g_echo_reqs_rx = g_echo_rpts_tx = g_echo_rpts_ok = g_echo_played = g_echo_unkeyed = 0;
    g_echo_bad = g_echo_late = g_echo_txfail = g_echo_dropped = g_echo_gaveup = g_echo_heldback = g_echo_notme = 0;
    g_pb_ready = 0; aesfh_pb_init(&g_pb);
}
/* `deliveries` vocoder feeds of 3 sub-frames, 60 ms apart: decoded voice (every sub-frame has voice bits), or silence */
static void echo_feed(unsigned deliveries, uint8_t tag, int voice)
{
    uint8_t d[27];
    for (unsigned k = 0; k < deliveries; k++) {
        for (unsigned i = 0; i < 27u; i++) d[i] = voice ? (uint8_t)(tag + k + i) : 0u;
        if (voice) { d[0] |= 0x10u; d[9] |= 0x10u; d[18] |= 0x10u; }
        echo_rec_put(d, 27u, k_ticks, g_menu_ms, 0x40u);
        k_ticks += 60u; g_menu_ms += 60u; g_boot_ms += 60u;
    }
}
static size_t echo_mk_req(uint8_t *m, uint16_t from, uint32_t nonce, uint8_t flags, uint8_t target)
{ static uint32_t ctr = 7000u; return aesfh_echo_req(m, g_hseed, from, ++ctr, 0u, nonce, flags, target); }
static int echo_air_rpt(unsigned i, uint32_t nonce, uint8_t *st, uint8_t *fr, int8_t *rs)
{ return aesfh_echo_rpt_check(g_air_msg[i], g_air_len[i], g_hseed, AESFH_PB_MAX, 0u, 1, nonce, st, fr, rs, 0); }
/* the over the scheduled press keys: the relay speaks until the fill releases the press (as mode_dmr.inc.c's relay does) */
static unsigned echo_play_over(void)
{
    uint8_t in[27], rel = 0; unsigned n = 0;
    g_tx_active = 1;
    while (!rel && n < 200u) { memset(in, 0xA5, sizeof in); echo_tx_fill(in, 27, &rel); n++; k_ticks += 60u; g_boot_ms += 60u; g_menu_ms += 60u; }
    if (rel) g_ptt_sim_n = 0u;
    g_tx_active = 0;
    return n;
}
/* a request from peer 2 for its last over, answered through to the report: returns the report's status (0xFF = none aired;
 * 0xFE = aired, but not ECHO_RPT_COPIES copies of our report of this nonce all saying the same) */
static uint8_t echo_ask(uint32_t nonce, uint8_t flags, uint8_t target, uint8_t *frames)
{
    uint8_t req[AESFH_CTRL_MAX], st = 0xFFu, fr = 0; int8_t rs = 0; unsigned tx0 = g_tx;
    size_t n = echo_mk_req(req, 2u, nonce, flags, target);
    (void)echo_rx_ctl(AESFH_CT_ECHO_REQ, 2u, req, (unsigned)n);
    echo_run(3000u + g_airtime + ECHO_RPT_GAP_MS + ECHO_RPT_LEAD_MS);   /* the second copy and the lead after it */
    if (g_tx == tx0) return 0xFFu;
    if (g_tx != tx0 + ECHO_RPT_COPIES || tx0 + ECHO_RPT_COPIES > 16u) st = 0xFEu;
    else for (unsigned c = 0; c < ECHO_RPT_COPIES; c++) {
        uint8_t s1 = 0, f1 = 0; int8_t r1 = 0;
        if (echo_air_rpt(tx0 + c, nonce, &s1, &f1, &r1) != (int)g_my_idx || (c && (s1 != st || f1 != fr))) { st = 0xFEu; break; }
        st = s1; fr = f1; rs = r1;
    }
    (void)rs;
    if (frames) *frames = fr;
    return st;
}
/* run the console thread until `n` airings have gone (or `ms` passes) */
static void echo_run_until_tx(unsigned n, uint32_t ms)
{ uint32_t end = k_ticks + ms; while (g_tx < n && (int32_t)(k_ticks - end) < 0) echo_run(10u); }

static void t_echo_record(void)
{
    uint16_t seq0; uint8_t first;
    echo_reset();
    echo_feed(10u, 0x20u, 1);
    CK(g_echo_rec_n == 30u && echo_rec_voiced() == 30u, "a received call is recorded (n=%u voiced=%u)", g_echo_rec_n, echo_rec_voiced());
    seq0 = g_echo_rec_seq; first = g_rxcap[1];
    echo_feed(2u, 0u, 0);
    CK(g_echo_rec_n == 36u, "silence INSIDE a call is kept — the echo has the gap where it happened (n=%u)", g_echo_rec_n);
    CK(echo_rec_voiced() == 30u, "★ ...and is NOT counted as heard (voiced=%u)", echo_rec_voiced());
    /* a fade: 1.5 s of silence inside the call, then voice again — one recording, with the gap where it happened */
    echo_feed(23u, 0u, 0); echo_feed(2u, 0x70u, 1);
    CK(g_echo_rec_seq == seq0 && g_echo_rec_n == 36u + 69u + 6u && echo_rec_voiced() == 36u && g_echo_rec_vn == g_echo_rec_n,
       "★ a 1.5 s fade does not end the recording: the voice after it is the same call (seq %u n=%u voiced=%u)", g_echo_rec_seq, g_echo_rec_n, echo_rec_voiced());
    echo_feed(3u, 0u, 0);
    CK(g_echo_rec_n == 120u && g_echo_rec_vn == 111u, "silence after the last voice is kept but NOT spoken (n=%u speaks=%u)", g_echo_rec_n, g_echo_rec_vn);
    k_ticks += ECHO_REC_GAP_MS;
    echo_feed(5u, 0u, 0);
    CK(g_echo_rec_seq == seq0 && g_echo_rec_n == 120u, "★ a call that could not be decoded does NOT replace the recording");
    k_ticks += ECHO_REC_GAP_MS;
    echo_feed(4u, 0x80u, 1);
    CK(g_echo_rec_seq == (uint16_t)(seq0 + 1u) && g_echo_rec_n == 12u && g_rxcap[1] != first,
       "★ the next call's voice starts the ring again (seq %u n=%u)", g_echo_rec_seq, g_echo_rec_n);
    echo_feed(100u, 0x11u, 1);
    CK(g_echo_rec_n == 256u && echo_rec_voiced() == 255u, "a long call keeps its first 256 sub-frames; the report's byte saturates");
    { uint16_t n0 = g_rxcap_n, sq = g_echo_rec_seq;
      g_rxcap_on = 1u; k_ticks += ECHO_REC_GAP_MS; echo_feed(3u, 0x55u, 1);
      CK(g_rxcap_n == n0 && g_echo_rec_seq == sq, "a bench capture OWNS the ring: the product writes nothing");
      g_rxcap_on = 0u; }
    /* the transmit fill: the recording's 49 voice bits in place of the microphone's, then silence and the release */
    echo_reset(); echo_feed(2u, 0x30u, 1); echo_feed(4u, 0u, 0);      /* 6 voice sub-frames, then 12 of silence */
    CK(g_echo_rec_n == 18u && g_echo_rec_vn == 6u, "the recording ends in silence (n=%u speaks=%u)", g_echo_rec_n, g_echo_rec_vn);
    { uint8_t in[27], rel = 0; unsigned p = 0;
      echo_tx_arm();
      for (unsigned d = 0; d < 3u; d++) {
          memset(in, 0xA5, sizeof in); echo_tx_fill(in, 27, &rel);
          for (unsigned sf = 0; sf < 3u; sf++, p++) {
              const uint8_t *o = in + sf * 9u, *c = &g_rxcap[p * 9u];
              if (p < 6u) CK(!memcmp(o, c, 6) && (o[6] & 0x80u) == (c[6] & 0x80u) && (o[6] & 0x7Fu) == 0x25u && o[7] == 0xA5u && o[8] == 0xA5u,
                             "sub-frame %u speaks the recording's 49 bits and leaves the relay's own bits alone", p);
              else CK(!(o[0] | o[1] | o[2] | o[3] | o[4] | o[5] | (o[6] & 0x80u)), "★ after the recording: SILENCE, never the microphone (sub-frame %u)", p);
          }
      }
      CK(rel == 1u && g_echo_tx_sf == 6u, "★ the fill releases the press at the LAST VOICE: trailing silence is not air time (sf=%u)", g_echo_tx_sf); }
}

static void t_echo_answer(void)
{
    uint8_t st, fr = 0, req[AESFH_CTRL_MAX]; size_t n; int8_t rs = 0;
    /* firing: record -> request -> report (OK, the count, at the channel's level) -> one press -> the echo */
    echo_reset(); echo_feed(20u, 0x40u, 1);
    n = echo_mk_req(req, 2u, 0xABCD0001u, AESFH_ECHO_F_LAST, AESFH_ECHO_ALL);
    CK(echo_rx_ctl(AESFH_CT_ECHO_REQ, 2u, req, (unsigned)n) == 1 && g_tx == 0, "★ the request is taken; the RX fork keys NOTHING");
    echo_run_until_tx(1u, 3000u);
    CK(g_tx == 1 && echo_air_rpt(0, 0xABCD0001u, &st, &fr, &rs) == 1, "the report, echoing the nonce, authenticating as us (tx=%u)", g_tx);
    CK(st == AESFH_ECHO_ST_OK && fr == 60u && rs == 40, "it says OK, 60 sub-frames, the asker's signal (st=%u fr=%u rs=%d)", st, fr, rs);
    CK(g_air_lvl[0] == PWR_MID, "★ at the CHANNEL'S OWN level, not the data ramp's (%u)", g_air_lvl[0]);
    /* a second copy, and no echo until it has gone */
    echo_run(ECHO_RPT_GAP_MS - 50u);
    CK(g_tx == 1 && g_ptt_sim_n == 0u && g_echo_b == ECHO_B_RPT, "★ #87 after the first copy: NO press yet, the second copy is still to go (tx=%u b=%u)", g_tx, g_echo_b);
    echo_run_until_tx(2u, 2000u);
    { uint8_t s2 = 0, f2 = 0; int8_t r2 = 0;
      CK(g_tx == ECHO_RPT_COPIES && echo_air_rpt(1, 0xABCD0001u, &s2, &f2, &r2) == 1 && s2 == st && f2 == fr,
         "★ #87 the second copy: the same report of the same nonce (tx=%u st=%u fr=%u)", g_tx, s2, f2);
      CK(g_air_start[1] - g_air_start[0] >= ECHO_RPT_GAP_MS, "★ #87 ...ECHO_RPT_GAP_MS after the first (%u ms)", g_air_start[1] - g_air_start[0]); }
    echo_run(ECHO_RPT_LEAD_MS + 200u);                 /* the lead after the LAST copy (the recording stays fresh for the asks below) */
    CK(g_ptt_sim_n == 1u && g_echo_tx == 1u && g_echo_b == ECHO_B_PRESS, "★ then ONE scheduled press that speaks the recording");
    CK(g_ptt_sim_until[0] - g_ptt_sim_at[0] == 60u * ECHO_SF_MS + ECHO_KEY_PAD_MS, "its length is the recording's plus the key pad");
    CK(echo_play_over() == 21u, "the relay plays 20 deliveries of recording, and the 21st releases the press");
    echo_run(100u);
    CK(g_echo_b == ECHO_B_IDLE && g_echo_played == 1u && !g_echo_tx && g_tx == ECHO_RPT_COPIES, "the answer is closed: one report (two copies), one echo");
    /* asked again too soon -> BUSY, no key; after the gap -> answered again */
    st = echo_ask(0xABCD0002u, AESFH_ECHO_F_LAST, AESFH_ECHO_ALL, 0);
    CK(st == AESFH_ECHO_ST_BUSY && g_ptt_sim_n == 0u, "★ a request inside ECHO_GAP_MS of an echo is answered BUSY and keys nothing (st=%u)", st);
    echo_run(ECHO_GAP_MS);
    st = echo_ask(0xABCD0003u, AESFH_ECHO_F_LAST, AESFH_ECHO_ALL, 0);
    CK(st == AESFH_ECHO_ST_OK && g_ptt_sim_n == 1u, "after the gap the same recording is echoed again (st=%u)", st);
    (void)echo_play_over(); echo_run(100u);
    /* REPLAY: what the last echo played, however old; nothing kept -> NOSTORE */
    k_ticks += 60000u;
    st = echo_ask(0xABCD0004u, AESFH_ECHO_F_REPLAY, AESFH_ECHO_ALL, 0);
    CK(st == AESFH_ECHO_ST_OK, "Replay plays the kept recording again, however old (st=%u)", st);
    (void)echo_play_over(); echo_run(100u);
    echo_reset(); echo_feed(20u, 0x40u, 1);
    st = echo_ask(0xABCD0005u, AESFH_ECHO_F_REPLAY, AESFH_ECHO_ALL, 0);
    CK(st == AESFH_ECHO_ST_NOSTORE && g_ptt_sim_n == 0u, "★ Replay with nothing echoed yet says NOSTORE and keys nothing (st=%u)", st);

    /* ── the non-firing cases: each says why, and none schedules a press ── */
    echo_reset(); echo_feed(20u, 0x40u, 1); g_echo_replies_ovr = 0u;
    st = echo_ask(0xABCD0010u, AESFH_ECHO_F_LAST, AESFH_ECHO_ALL, &fr);
    CK(st == AESFH_ECHO_ST_OFF && fr == 0u, "★ Range Test Replies off: the report says OFF (st=%u)", st);
    echo_run(30000u);
    CK(g_ptt_sim_n == 0u && !g_echo_tx && g_tx == ECHO_RPT_COPIES && g_echo_b == ECHO_B_IDLE, "★ ...and NO echo follows a report that said no (sent twice too)");

    echo_reset(); echo_feed(20u, 0x40u, 1); g_ptt_down = 1u;
    st = echo_ask(0xABCD0011u, AESFH_ECHO_F_LAST, AESFH_ECHO_ALL, 0);
    CK(st == AESFH_ECHO_ST_BUSY && g_ptt_sim_n == 0u, "★ the operator here is keying: BUSY, no key (st=%u)", st);

    echo_reset(); echo_feed(20u, 0x40u, 1); k_ticks += ECHO_FRESH_MS + 1000u;
    st = echo_ask(0xABCD0012u, AESFH_ECHO_F_LAST, AESFH_ECHO_ALL, 0);
    CK(st == AESFH_ECHO_ST_NOVOICE && g_ptt_sim_n == 0u, "★ an old call is not \"your last over\": NOVOICE (st=%u)", st);

    echo_reset();
    st = echo_ask(0xABCD0013u, AESFH_ECHO_F_LAST, AESFH_ECHO_ALL, 0);
    CK(st == AESFH_ECHO_ST_NOVOICE, "nothing recorded: the request got through, the voice did not (st=%u)", st);

    /* another radio's voice is never echoed to the asker as its own */
    echo_reset();
    { aesfh_pb_entry *e = aesfh_pb_seen(&g_pb, 2u, 40, g_menu_ms); if (e) e->dmr_id = 2002u; g_pb_ready = 1; }
    g_pb_caller = 3003u; g_pb_caller_ms = g_menu_ms;
    echo_feed(20u, 0x40u, 1); echo_service();
    st = echo_ask(0xABCD0014u, AESFH_ECHO_F_LAST, AESFH_ECHO_ALL, 0);
    CK(st == AESFH_ECHO_ST_NOVOICE && g_ptt_sim_n == 0u, "★ the last call here was ANOTHER radio's: NOVOICE (st=%u)", st);
    echo_reset();
    { aesfh_pb_entry *e = aesfh_pb_seen(&g_pb, 2u, 40, g_menu_ms); if (e) e->dmr_id = 2002u; g_pb_ready = 1; }
    g_pb_caller = 2002u; g_pb_caller_ms = g_menu_ms;
    echo_feed(20u, 0x40u, 1); echo_service();
    st = echo_ask(0xABCD0015u, AESFH_ECHO_F_LAST, AESFH_ECHO_ALL, 0);
    CK(st == AESFH_ECHO_ST_OK, "...and the asker's own is (st=%u)", st);

    /* addressed to another radio: silence. Addressed to this one: answered */
    echo_reset(); echo_feed(20u, 0x40u, 1);
    st = echo_ask(0xABCD0016u, AESFH_ECHO_F_LAST, 7u, 0);
    CK(st == 0xFFu && g_echo_notme == 1u && g_ptt_sim_n == 0u, "★ a request for radio 7 is not ours: no report, no key (st=%u)", st);
    st = echo_ask(0xABCD0017u, AESFH_ECHO_F_LAST, 1u, 0);
    CK(st == AESFH_ECHO_ST_OK, "a request for THIS radio is answered (st=%u)", st);

    /* one request at a time: a second while answering is dropped, and the report still echoes the FIRST nonce */
    echo_reset(); echo_feed(20u, 0x40u, 1);
    n = echo_mk_req(req, 2u, 0xAAAA0001u, AESFH_ECHO_F_LAST, AESFH_ECHO_ALL); (void)echo_rx_ctl(AESFH_CT_ECHO_REQ, 2u, req, (unsigned)n);
    n = echo_mk_req(req, 2u, 0xAAAA0002u, AESFH_ECHO_F_LAST, AESFH_ECHO_ALL); (void)echo_rx_ctl(AESFH_CT_ECHO_REQ, 2u, req, (unsigned)n);
    echo_run(3000u);
    CK(g_tx == ECHO_RPT_COPIES && echo_air_rpt(0, 0xAAAA0001u, &st, &fr, &rs) == 1 && echo_air_rpt(1, 0xAAAA0001u, &st, &fr, &rs) == 1
       && g_echo_dropped == 1u,
       "★ a second request while answering is dropped: one report, for the FIRST (tx=%u dropped=%u)", g_tx, g_echo_dropped);

    /* the channel in use: the echo waits, then goes; never cleared -> given up */
    echo_reset(); echo_feed(20u, 0x40u, 1); g_chan_busy = 1;
    st = echo_ask(0xABCD0018u, AESFH_ECHO_F_LAST, AESFH_ECHO_ALL, 0);
    echo_run(5000u);
    CK(st == AESFH_ECHO_ST_OK && g_ptt_sim_n == 0u && g_echo_b == ECHO_B_WAIT, "★ the channel is in use: NO press is scheduled into it");
    g_chan_busy = 0; echo_run(200u);
    CK(g_ptt_sim_n == 1u && g_echo_tx == 1u, "it clears: the press goes");
    echo_press_back();                                 /* the busy hold met traffic at the key (main.c ptt_busy_gate) */
    CK(g_ptt_sim_n == 0u && !g_echo_tx && g_echo_b == ECHO_B_WAIT && g_echo_heldback == 1u, "a press taken back at the key: released, waiting again");
    echo_run(ECHO_HOLD_RETRY_MS + 100u);
    CK(g_ptt_sim_n == 1u, "...and tried again once clear");
    (void)echo_play_over(); echo_run(100u);
    echo_reset(); echo_feed(20u, 0x40u, 1); g_chan_busy = 1;
    (void)echo_ask(0xABCD0019u, AESFH_ECHO_F_LAST, AESFH_ECHO_ALL, 0);
    echo_run(ECHO_CLEAR_MAX_MS + 2000u);
    CK(g_ptt_sim_n == 0u && g_echo_b == ECHO_B_IDLE && g_echo_gaveup == 1u, "a channel that never clears: the echo is given up, not keyed");

    /* turns: the asker takes no slot; a present radio with a lower index does */
    echo_reset(); echo_feed(20u, 0x40u, 1);
    (void)aesfh_pb_seen(&g_pb, 0u, 40, g_menu_ms); (void)aesfh_pb_seen(&g_pb, 5u, 40, g_menu_ms); g_pb_ready = 1;
    { uint32_t t0 = k_ticks;
      n = aesfh_echo_req(req, g_hseed, 0u, 9001u, 0u, 0xBBBB0001u, AESFH_ECHO_F_LAST, AESFH_ECHO_ALL);
      (void)echo_rx_ctl(AESFH_CT_ECHO_REQ, 0u, req, (unsigned)n);
      echo_run(3000u);
      CK(g_tx >= 1 && g_air_start[0] - t0 < 1000u, "★ the ASKER takes no turn: radio 1 answers radio 0 at once (%u ms)", g_tx ? g_air_start[0] - t0 : 0u); }
    echo_reset(); echo_feed(20u, 0x40u, 1); g_my_idx = 6;
    (void)aesfh_pb_seen(&g_pb, 0u, 40, g_menu_ms); (void)aesfh_pb_seen(&g_pb, 5u, 40, g_menu_ms); g_pb_ready = 1;
    { uint32_t t0 = k_ticks;
      n = aesfh_echo_req(req, g_hseed, 0u, 9002u, 0u, 0xBBBB0002u, AESFH_ECHO_F_LAST, AESFH_ECHO_ALL);
      (void)echo_rx_ctl(AESFH_CT_ECHO_REQ, 0u, req, (unsigned)n);
      echo_run(ECHO_SLOT_MS + 3000u);
      CK(g_tx >= 1 && g_air_start[0] - t0 >= ECHO_SLOT_MS, "radio 6 waits one turn for radio 5 (%u ms)", g_tx ? g_air_start[0] - t0 : 0u); }
    g_my_idx = 1;
}

static void t_echo_ask(void)
{
    uint8_t rpt[AESFH_CTRL_MAX], fl = 0, tg = 0; uint32_t nonce = 0; size_t n;
    echo_reset(); g_mode = MODE_ANALOG;
    CK(echo_request(AESFH_ECHO_F_LAST, AESFH_ECHO_ALL) == 0 && g_echo_state == ECHO_ST_FAILED, "★ not DMR: refused, nothing queued");
    echo_run(3000u); CK(g_tx == 0, "...and nothing aired");
    echo_reset(); g_seed = 0;
    CK(echo_request(AESFH_ECHO_F_LAST, AESFH_ECHO_ALL) == 0, "not paired: refused");
    echo_reset();
    CK(echo_request(AESFH_ECHO_F_LAST, AESFH_ECHO_ALL) == 1 && g_tx == 0, "asking REQUESTS a job; it keys nothing itself");
    CK(echo_request(AESFH_ECHO_F_REPLAY, AESFH_ECHO_ALL) == 0, "one range test at a time");
    echo_run(2000u);
    CK(g_tx == 1 && aesfh_echo_req_check(g_air_msg[0], g_air_len[0], g_hseed, AESFH_PB_MAX, 0u, 1, &nonce, &fl, &tg, 0) == 1,
       "one request on the air, authenticating as us (tx=%u)", g_tx);
    CK(nonce == g_echo_nonce && fl == AESFH_ECHO_F_LAST && tg == AESFH_ECHO_ALL && g_air_lvl[0] == PWR_MID, "it carries the nonce, \"my last over\", everyone — at the channel's level");
    CK(g_echo_sent_sf == 252u, "what they could have held is noted: the over's sub-frames (%u)", g_echo_sent_sf);
    /* a report for another request is refused; ours is noted */
    n = aesfh_echo_rpt(rpt, g_hseed, 2u, 8001u, 0u, g_echo_nonce ^ 1u, AESFH_ECHO_ST_OK, 60u, 33);
    (void)echo_rx_ctl(AESFH_CT_ECHO_RPT, 2u, rpt, (unsigned)n);
    CK(g_echo_nrow == 0u && g_echo_bad == 1u, "★ a report echoing another nonce is refused");
    n = aesfh_echo_rpt(rpt, g_hseed, 2u, 8002u, 0u, g_echo_nonce, AESFH_ECHO_ST_OK, 60u, 33);
    (void)echo_rx_ctl(AESFH_CT_ECHO_RPT, 2u, rpt, (unsigned)n);
    CK(g_echo_nrow == 1u && g_echo_row[0].idx == 2u && g_echo_row[0].frames == 60u && g_echo_row[0].they == 33 && g_echo_row[0].we == 40,
       "the report is a row: who, how much of us it holds, both signals");
    echo_run(200u);
    CK(g_echo_state == ECHO_ST_WAITING && !g_echo_row[0].echoed, "its echo has not arrived yet");
    echo_feed(18u, 0x60u, 1);                          /* the echo, as this radio receives it: 54 sub-frames */
    echo_run(ECHO_REC_GAP_MS + 200u);
    CK(g_echo_row[0].echoed == 1u && g_echo_row[0].back == 54u, "★ the echo is scored by what arrived (back=%u)", g_echo_row[0].back);
    CK(g_echo_state == ECHO_ST_DONE, "everyone expected has reported and echoed: DONE");
    /* a replay follows no over: the figure of the test it replays stands. The last thing keyed before it is a control burst
     * (relayed = 0) — taking that would make every replay read "heard 0 %". */
    { const uint32_t rel0 = g_txlast_relayed; g_txlast_relayed = 0u;
      CK(echo_request(AESFH_ECHO_F_REPLAY, AESFH_ECHO_ALL) == 1 && g_echo_sent_sf == 252u,
         "★ a replay keeps what its talk sent (%u sub-frames), not the control burst's 0", g_echo_sent_sf);
      echo_stop(); echo_run(3000u);
      g_txlast_relayed = 30u;
      CK(echo_request(AESFH_ECHO_F_LAST, AESFH_ECHO_ALL) == 1 && g_echo_sent_sf == 90u,
         "...and the next talk sets it afresh (%u)", g_echo_sent_sf);
      echo_stop(); echo_run(3000u); g_txlast_relayed = rel0; }
    /* both copies of a report lost, its echo heard: the talker's own row, "no report" — never "no reply" */
    echo_reset();
    { aesfh_pb_entry *e = aesfh_pb_seen(&g_pb, 2u, 40, g_menu_ms); if (e) e->dmr_id = 2002u; g_pb_ready = 1; }
    (void)echo_request(AESFH_ECHO_F_LAST, AESFH_ECHO_ALL); echo_run(2000u);
    CK(g_echo_state == ECHO_ST_WAITING && g_echo_expect == 1u && g_echo_nrow == 0u, "#87 asked one radio; no report arrives");
    g_pb_caller = 2002u; g_pb_caller_ms = g_menu_ms;
    echo_feed(18u, 0x60u, 1);                          /* radio 2's echo: 54 sub-frames, its LC names 2002 */
    echo_run(ECHO_REC_GAP_MS + 200u);
    CK(g_echo_nrow == 1u && g_echo_row[0].idx == 2u && g_echo_row[0].status == ECHO_ROW_NORPT && g_echo_row[0].echoed
       && g_echo_row[0].back == 54u && g_echo_row[0].frames == 0u,
       "★ #87 the echo makes radio 2 a row of its own: NO REPORT, heard back 54 (rows=%u st=%u back=%u)",
       g_echo_nrow, g_echo_nrow ? g_echo_row[0].status : 0u, g_echo_nrow ? g_echo_row[0].back : 0u);
    CK(g_echo_state == ECHO_ST_DONE, "#87 ...and the test closes on it, not at the deadline");
    /* an echo is matched to its talker: radio 3's echo does not score radio 2's waiting report */
    echo_reset();
    { aesfh_pb_entry *e = aesfh_pb_seen(&g_pb, 2u, 40, g_menu_ms); if (e) e->dmr_id = 2002u;
      e = aesfh_pb_seen(&g_pb, 3u, 40, g_menu_ms); if (e) e->dmr_id = 3003u; g_pb_ready = 1; }
    (void)echo_request(AESFH_ECHO_F_LAST, AESFH_ECHO_ALL); echo_run(2000u);
    n = aesfh_echo_rpt(rpt, g_hseed, 2u, 8101u, 0u, g_echo_nonce, AESFH_ECHO_ST_OK, 60u, 33);
    (void)echo_rx_ctl(AESFH_CT_ECHO_RPT, 2u, rpt, (unsigned)n);
    n = aesfh_echo_rpt(rpt, g_hseed, 3u, 8102u, 0u, g_echo_nonce, AESFH_ECHO_ST_OK, 70u, 31);
    (void)echo_rx_ctl(AESFH_CT_ECHO_RPT, 3u, rpt, (unsigned)n);
    n = aesfh_echo_rpt(rpt, g_hseed, 3u, 8103u, 0u, g_echo_nonce, AESFH_ECHO_ST_OK, 70u, 31);   /* its second copy */
    (void)echo_rx_ctl(AESFH_CT_ECHO_RPT, 3u, rpt, (unsigned)n);
    CK(g_echo_nrow == 2u && g_echo_rpts_ok == 3u, "#87 two radios' reports; radio 3's second copy is a duplicate row, dropped (rows=%u ok=%u)", g_echo_nrow, g_echo_rpts_ok);
    g_pb_caller = 3003u; g_pb_caller_ms = g_menu_ms;   /* radio 2's echo never came; radio 3's does */
    echo_feed(20u, 0x61u, 1);
    echo_run(ECHO_REC_GAP_MS + 200u);
    CK(!g_echo_row[0].echoed && g_echo_row[1].echoed && g_echo_row[1].back == 60u,
       "★ #87 radio 3's echo scores RADIO 3's report, not the oldest waiting one (row2 echoed=%u row3 echoed=%u back=%u)",
       g_echo_row[0].echoed, g_echo_row[1].echoed, g_echo_row[1].back);
    echo_stop(); echo_run(1000u);
    /* nobody answers: closed at the deadline, no rows */
    echo_reset(); (void)echo_request(AESFH_ECHO_F_LAST, AESFH_ECHO_ALL);
    echo_run(2000u + ECHO_SLOT_MS + ECHO_CLOSE_PAD_MS + 1000u);
    CK(g_echo_state == ECHO_ST_DONE && g_echo_nrow == 0u, "nobody answered: closed at the deadline with no rows");
    /* a report after the close is late, not a row */
    n = aesfh_echo_rpt(rpt, g_hseed, 2u, 8003u, 0u, g_echo_nonce, AESFH_ECHO_ST_OK, 60u, 33);
    (void)echo_rx_ctl(AESFH_CT_ECHO_RPT, 2u, rpt, (unsigned)n);
    CK(g_echo_nrow == 0u && g_echo_late == 1u, "a report after the close is counted late");
}

/* ── A two-radio net puts the same bytes on the air as it did before the N-radio control plane ──────────────────────────
 * Two radios, net indices 0 and 1 (in a net of two the index is the v3 role, nidhost). Each in turn runs a Radio Check
 * (its PING, the other's PONG), asks the time (its TIMEREQ, the master's TIMERESP) and asks for a range test (its ECHO_REQ,
 * the other's two ECHO_RPT copies). Every message aired is hashed in order — counters, nonces, clock fields, pseudonyms
 * and tags. The digest was recorded on the two-radio control plane: anything that changes what a net of two puts on the
 * air (its index, its counters, the replies' timing — the TIMERESP carries the responder's clock at its key) moves it. */
#include "sha256.h"
static const uint8_t TWO_RADIO_WIRE_SHA[32] = {
    0x29, 0x49, 0xe7, 0x8c, 0x58, 0x1d, 0x04, 0x9f, 0xf8, 0xb2, 0x94, 0x1e, 0x36, 0x5a, 0x29, 0xfe,
    0x17, 0xe3, 0xe9, 0x13, 0xa9, 0xbb, 0x0e, 0x58, 0x51, 0x0a, 0xf5, 0xcc, 0x0d, 0xb5, 0x30, 0x01 };
static void wire_hash(sha256_ctx *h, unsigned *nmsg)
{ for (unsigned i = 0; i < g_tx && i < 16u; i++) { sha256_update(h, g_air_msg[i], g_air_len[i]); (*nmsg)++; } }
static void wire_reset(uint32_t salt)
{ reset(); g_seq = 3000u + salt; g_nonce = 0x5150u + salt; k_ticks = 300000u; g_rtc_ms = 7000000u; g_boot_ms = 777u; g_menu_ms = 0u; }
static void t_two_radio_wire(void)
{
    sha256_ctx h; uint8_t d[32]; unsigned nmsg = 0;
    sha256_init(&h);
    for (unsigned a = 0; a < 2u; a++) {
        const uint16_t asker = (uint16_t)a, peer = (uint16_t)(1u - a);
        /* Radio Check: the asker's PING, the peer's PONG after its stagger */
        wire_reset(a);
        g_my_idx = asker; CK(png_request() == 1, "2-radio wire: the Radio Check starts"); run_for(100u);
        g_my_idx = peer;  (void)png_rx_ctl(AESFH_CT_PING, asker, g_air_msg[0], g_air_len[0]); run_for(5000u);
        g_my_idx = asker; (void)png_rx_ctl(AESFH_CT_PONG, peer, g_air_msg[1], g_air_len[1]); run_for(PNG_STEP_MS);   /* #115: closes at the window's end */
        CK(g_tx == 2u && g_png_nrep == 1u && g_png_rep[0].idx == peer && g_png_state == PNG_ST_DONE,
           "2-radio wire: PING + PONG, the peer credited (asker %u: tx=%u nrep=%u)", asker, g_tx, g_png_nrep);
        wire_hash(&h, &nmsg);
        /* time sync: the asker is the slave, the peer the plan master (the one radio a net of two asks) */
        wire_reset(10u + a);
        g_my_idx = asker; g_master = 0; CK(tsw_request(0) == 1, "2-radio wire: the time ask starts"); run_for(500u);
        g_my_idx = peer;  g_master = 1; (void)tsw_rx_ctl(AESFH_CT_TIMEREQ, asker, g_air_msg[0], g_air_len[0]); run_for(3000u);
        g_my_idx = asker; g_master = 0; (void)tsw_rx_ctl(AESFH_CT_TIMERESP, peer, g_air_msg[1], g_air_len[1]);
        CK(g_tx == 2u && g_ts_resps == 1u, "2-radio wire: TIMEREQ + the master's TIMERESP, taken (asker %u: tx=%u resps=%u)",
           asker, g_tx, g_ts_resps);
        wire_hash(&h, &nmsg);
        /* the range test: the asker's request, the peer's two report copies */
        echo_reset(); g_seq = 3020u + a; g_nonce = 0x5170u + a; g_master = 0;
        g_my_idx = asker; CK(echo_request(AESFH_ECHO_F_LAST, AESFH_ECHO_ALL) == 1, "2-radio wire: the range test starts");
        echo_run(2000u);
        g_my_idx = peer; echo_feed(20u, 0x40u, 1);
        (void)echo_rx_ctl(AESFH_CT_ECHO_REQ, asker, g_air_msg[0], g_air_len[0]);
        echo_run(3000u + g_airtime + ECHO_RPT_GAP_MS);
        CK(g_tx == 1u + ECHO_RPT_COPIES, "2-radio wire: ECHO_REQ + %u report copies (asker %u: tx=%u)", ECHO_RPT_COPIES, asker, g_tx);
        wire_hash(&h, &nmsg);
    }
    g_my_idx = 1; g_master = 0;
    sha256_final(&h, d);
    CK(nmsg == 14u, "2-radio wire: 14 messages hashed (%u)", nmsg);
    if (memcmp(d, TWO_RADIO_WIRE_SHA, 32) != 0) {
        printf("  2-radio wire digest:"); for (unsigned i = 0; i < 32u; i++) printf(" 0x%02x,", d[i]); printf("\n");
        CK(0, "★ a two-radio net's control messages are not byte-identical to the two-radio control plane's");
    }
}

/* ── A net of more than two ─────────────────────────────────────────────────────────────────────────────────────────────
 * The roster names radios 0..`n-1` (present). */
static void net_of(unsigned n)
{ aesfh_pb_init(&g_pb); g_pb_ready = 1; for (unsigned i = 0; i < n; i++) (void)aesfh_pb_seen(&g_pb, (uint16_t)i, 40, g_menu_ms); }
static void net_done(void) { aesfh_pb_init(&g_pb); g_pb_ready = 0; g_my_idx = 1; g_master = 0; g_master_idx = 0xFFFFu; g_ts_badresp = 0; }
/* this radio as a ranked relay (synced to its master, rank 2) */
static void ranked(void) { g_ts.synced = 1; g_ts.stratum = 2u; g_ts.synced_ms = xch_now(); }
static void t_n_radios(void)
{
    uint8_t m[AESFH_CTRL_MAX]; size_t n;
    /* RADIO CHECK, six responders (indices 0..5) to a PING from index 7: each answers in its own turn, a PONG over apart */
    { uint32_t at[6]; int ok = 1;
      for (unsigned i = 0; i < 6u; i++) {
          reset(); net_of(8u); g_my_idx = (uint16_t)i;
          n = aesfh_ping(m, g_hseed, 7u, 60u + i, 0u, 0x7777u, 1u);
          (void)png_rx_ctl(AESFH_CT_PING, 7u, m, (unsigned)n);
          { const uint32_t t0 = k_ticks; run_for(6u * PNG_STAGGER_MS + 3000u); at[i] = g_tx ? g_air_start[0] - t0 : 0xFFFFFFFFu; }
          if (g_tx != 1u) ok = 0; }
      for (unsigned i = 0; i < 6u; i++) for (unsigned j = 0; j < 6u; j++)
          if (i != j && (at[i] > at[j] ? at[i] - at[j] : at[j] - at[i]) < 1500u) ok = 0;
      CK(ok, "★ N radios: six responders answer a PING in six distinct turns, a PONG over apart (%u %u %u %u %u %u ms)",
         at[0], at[1], at[2], at[3], at[4], at[5]); }
    /* ...and the asker's step window reaches the last of them: with radios 0..6 known, the next PING waits for turn 6 */
    reset(); net_of(7u); g_my_idx = 0; g_present = 6u;
    (void)png_request(); run_for(100u);
    { const uint32_t t1 = g_air_start[0]; run_for(PNG_RTT_MS + 6u * PNG_STAGGER_MS + PNG_MARGIN_MS + 2000u);
      CK(g_tx == 2u && g_air_start[1] - t1 >= PNG_RTT_MS + 6u * PNG_STAGGER_MS,
         "★ N radios: the next step waits for the last turn of the radios it knows (%u ms)", g_tx > 1u ? g_air_start[1] - t1 : 0u); }
    /* ...and every one of six present radios is credited: the ramp stops on the sixth, not the fourth; Auto Power's
     * weakest peer is read from all six */
    reset(); net_of(7u); g_my_idx = 0; g_present = 6u;
    (void)png_request(); run_for(100u);
    { uint32_t nonce = 0; uint8_t lv = 0; (void)air_ping(0, &nonce, &lv);
      for (unsigned i = 1; i <= 6u; i++) {
          n = aesfh_pong(m, g_hseed, (uint16_t)i, 90u + i, 0u, nonce, (int8_t)(i == 6u ? -20 : 30), 0u);
          (void)png_rx_ctl(AESFH_CT_PONG, (uint16_t)i, m, (unsigned)n);
          if (i == 4u) { run_for(100u); CK(g_png_state == PNG_ST_WAITING, "★ N radios: four of six answered: still waiting (state %u)", g_png_state); } }
      run_for(100u);
      CK(g_png_nrep == 6u && g_png_state == PNG_ST_WAITING && g_tx == 1u,
         "★ N radios: all six present credited: no further step, still open to the last turn (#115; rows %u state %u tx %u)",
         g_png_nrep, g_png_state, g_tx);
      run_for(PNG_RTT_MS + 6u * PNG_STAGGER_MS + PNG_MARGIN_MS);
      CK(g_png_nrep == 6u && g_png_state == PNG_ST_DONE && g_tx == 1u, "★ N radios: all six credited, then DONE at the window's end (rows %u state %u tx %u)",
         g_png_nrep, g_png_state, g_tx);
      { int8_t w = 127; for (unsigned i = 0; i < g_png_nrep; i++) if (g_png_rep[i].they < w) w = g_png_rep[i].they;
        CK(w == -20, "★ N radios: the weakest report (the sixth radio's) is among the rows Auto Power reads (%d)", w); } }

    /* #116 (operator 2026-12-02 "Keep ramping for unheard", "Store last-heard time"): the check waits for every member
     * PRESENT or HEARD WITHIN A DAY by the clock. Radios 0..2: this radio is 0, radio 1 present, radio 2 not present
     * (this radio rebooted) but heard 3 h ago. Radio 1 answers the first step; radio 2's first PING is lost — the ramp
     * must go on to the next step for it (17:52Z on the bench: a member 4 whose Very Low PING arrived damaged got none). */
    { struct { const char *what; uint16_t heard_ago; uint16_t clock; int other_answers; unsigned want_of; unsigned want_tx; } C[] = {
          { "heard 3 h ago, its first PING lost: the ramp goes on to the next step", 3u, 8000u, 0, 2u, 2u },
          { "heard 25 h ago: not waited for, no further step", 25u, 8000u, 0, 1u, 1u },
          { "no clock: a stored hour is not used, no further step", 3u, 0u, 0, 1u, 1u },
          { "★ a reply from a radio nobody waited for does not stand in for the missing one (a set, not a count)", 3u, 8000u, 1, 2u, 2u } };
      for (unsigned c = 0; c < sizeof C / sizeof C[0]; c++) {
          uint32_t nonce = 0; uint8_t lv = 0;
          reset(); net_of(3u); g_my_idx = 0; g_hour_now = C[c].clock;
          { aesfh_pb_entry *e = aesfh_pb_find(&g_pb, 2u); e->present = 0; e->heard_h = (uint16_t)(8000u - C[c].heard_ago); }
          (void)png_request(); run_for(100u);
          CK(g_png_target == C[c].want_of, "#116 %s: of=%u (want %u)", C[c].what, g_png_target, C[c].want_of);
          (void)air_ping(0, &nonce, &lv);
          n = aesfh_pong(m, g_hseed, 1u, 120u + c, 0u, nonce, 30, lv); (void)png_rx_ctl(AESFH_CT_PONG, 1u, m, (unsigned)n);
          if (C[c].other_answers) { n = aesfh_pong(m, g_hseed, 9u, 130u + c, 0u, nonce, 30, lv); (void)png_rx_ctl(AESFH_CT_PONG, 9u, m, (unsigned)n); }
          run_for(PNG_RTT_MS + 2u * PNG_STAGGER_MS + PNG_MARGIN_MS + 7000u);   /* past the first step's window */
          CK(g_tx == C[c].want_tx, "★ #116 %s (PINGs aired %u, want %u)", C[c].what, g_tx, C[c].want_tx);
          if (C[c].want_tx == 2u) {               /* radio 2 answers the second step: all heard, no third */
              uint32_t n2 = 0; uint8_t l2 = 0; (void)air_ping(1, &n2, &l2);
              n = aesfh_pong(m, g_hseed, 2u, 140u + c, 0u, n2, 30, l2); (void)png_rx_ctl(AESFH_CT_PONG, 2u, m, (unsigned)n);
              run_for(30000u);
              CK(g_tx == 2u && g_png_state == PNG_ST_DONE, "#116 %s: radio 2 answers the second step -> DONE, no third (tx %u state %u)",
                 C[c].what, g_tx, g_png_state);
          } else
              CK(g_png_state == PNG_ST_DONE, "#116 %s: DONE at the window's end (state %u)", C[c].what, g_png_state);
      } }

    /* TIME SYNC. Five radios (0..4), the master is index 0; index 3 asks. The master answers first, the others in index
     * order after it, a reply over apart */
    { uint32_t at[5]; int ok = 1; const uint16_t who[4] = { 0u, 1u, 2u, 4u };
      for (unsigned k = 0; k < 4u; k++) {
          reset(); net_of(5u); g_my_idx = who[k]; g_master = (who[k] == 0u); if (!g_master) ranked();
          n = aesfh_time_req(m, g_hseed, 3u, 70u + k, 0u, 0x3333u, PWR_LOW, 0);
          (void)tsw_rx_ctl(AESFH_CT_TIMEREQ, 3u, m, (unsigned)n);
          { const uint32_t t0 = k_ticks; run_for(5u * TS_TURN_MS + 3000u); at[k] = g_tx ? g_air_start[0] - t0 : 0xFFFFFFFFu; }
          if (g_tx != 1u) ok = 0; }
      CK(ok && at[0] < 500u, "★ N radios: the master answers a time ask at once (%u ms)", at[0]);
      for (unsigned i = 0; i < 4u; i++) for (unsigned j = i + 1u; j < 4u; j++)
          if ((at[i] > at[j] ? at[i] - at[j] : at[j] - at[i]) < 1500u) ok = 0;
      CK(ok && at[1] < at[2] && at[2] < at[3], "★ N radios: the others answer in turns after it, by index (%u %u %u %u ms)", at[0], at[1], at[2], at[3]); }
    /* the master asks: the first other radio answers at once, the next a turn later */
    { uint32_t a1 = 0, a2 = 0;
      g_pb_dmr_base = 50000u;
      reset(); g_pb_dmr_base = 50000u; net_of(4u); g_my_idx = 1u; ranked(); g_master_idx = (uint16_t)50000u;   /* index 0 is the master */
      n = aesfh_time_req(m, g_hseed, 0u, 80u, 0u, 0x4444u, PWR_LOW, 0); (void)tsw_rx_ctl(AESFH_CT_TIMEREQ, 0u, m, (unsigned)n);
      { const uint32_t t0 = k_ticks; run_for(3u * TS_TURN_MS + 3000u); a1 = g_tx ? g_air_start[0] - t0 : 0xFFFFFFFFu; }
      reset(); g_pb_dmr_base = 50000u; net_of(4u); g_my_idx = 2u; ranked(); g_master_idx = (uint16_t)50000u;
      n = aesfh_time_req(m, g_hseed, 0u, 81u, 0u, 0x4445u, PWR_LOW, 0); (void)tsw_rx_ctl(AESFH_CT_TIMEREQ, 0u, m, (unsigned)n);
      { const uint32_t t0 = k_ticks; run_for(3u * TS_TURN_MS + 3000u); a2 = g_tx ? g_air_start[0] - t0 : 0xFFFFFFFFu; }
      CK(a1 < 500u && a2 >= TS_TURN_MS && a2 < 2u * TS_TURN_MS + 500u,
         "★ N radios: the master asked — index 1 answers at once, index 2 one turn later (%u / %u ms)", a1, a2);
      g_pb_dmr_base = 0u; }
    /* a radio with no time authority does not answer in a net of more than two (it answers in a net of two: t_time_responder) */
    reset(); net_of(5u); g_my_idx = 2u; g_ts_noauth = 0;
    n = aesfh_time_req(m, g_hseed, 3u, 90u, 0u, 0x5555u, PWR_LOW, 0); (void)tsw_rx_ctl(AESFH_CT_TIMEREQ, 3u, m, (unsigned)n);
    run_for(5u * TS_TURN_MS + 3000u);
    CK(g_tx == 0u && g_ts_noauth == 1u, "★ N radios: an unsynced radio stays silent (tx=%u noauth=%u)", g_tx, g_ts_noauth);
    /* a better reply heard first: this radio's own is dropped before it keys; a worse one does not stop it */
    reset(); net_of(5u); g_my_idx = 2u; ranked(); g_ts_quieted = 0;
    n = aesfh_time_req(m, g_hseed, 3u, 91u, 0u, 0x6666u, PWR_LOW, 0); (void)tsw_rx_ctl(AESFH_CT_TIMEREQ, 3u, m, (unsigned)n);
    run_for(500u);
    n = aesfh_time_resp(m, g_hseed, 4u, 92u, 0u, 0x6666u, g_rtc_ms / 1000u, 0u, TS_STRATUM_NONE, 0u, 0u, 0u, 0);
    (void)tsw_rx_ctl(AESFH_CT_TIMERESP, 4u, m, (unsigned)n);
    CK(g_ts_quieted == 0u && xch_busy(XCH_TIMERESP), "(control) a worse reply heard (no authority) does not drop this radio's");
    n = aesfh_time_resp(m, g_hseed, 0u, 93u, 0u, 0x6666u, g_rtc_ms / 1000u, 0u, 1u, AESFH_TSF_MASTER, 0u, 0u, 0);
    (void)tsw_rx_ctl(AESFH_CT_TIMERESP, 0u, m, (unsigned)n);
    run_for(5u * TS_TURN_MS + 3000u);
    CK(g_ts_quieted == 1u && g_tx == 0u, "★ N radios: the master's reply heard first — this radio's is dropped, never keyed (quieted=%u tx=%u)",
       g_ts_quieted, g_tx);
    /* the asker waits for the last turn: in a net of five, TS_REPLY_WAIT_MS + 4 turns after its airing */
    reset(); net_of(5u); g_my_idx = 3u;
    (void)tsw_request(0); run_for(TS_REPLY_WAIT_MS + 4u * TS_TURN_MS + g_airtime + 2000u);
    CK(g_tx >= 2u && g_air_start[1] - (g_air_start[0] + g_airtime) >= TS_REPLY_WAIT_MS + 4u * TS_TURN_MS,
       "★ N radios: the asker waits for the last turn before it asks again (%u ms)", g_tx >= 2u ? g_air_start[1] - (g_air_start[0] + g_airtime) : 0u);
    net_done();

    /* THE RANGE TEST's one-byte target: a member with index 256 does not answer a request for radio 0 */
    echo_reset(); echo_feed(20u, 0x40u, 1); g_my_idx = 256u;
    { uint8_t st = echo_ask(0xABCD0099u, AESFH_ECHO_F_LAST, 0u, 0);
      CK(st == 0xFFu && g_echo_notme == 1u, "★ N radios: index 256 does not answer a range test addressed to radio 0 (st=%u)", st); }
    g_my_idx = 1;
}

int main(void)
{
    t_two_radio_wire(); t_n_radios();
    t_ping_ramp_and_answer(); t_ping_exhausts(); t_ping_responder();
    t_echo_record(); t_echo_answer(); t_echo_ask();
    t_time_ramp_and_giveup(); t_time_reply_stops_it(); t_time_responder(); t_trim(); t_wrong_clock(); t_net_authority(); t_scheduler(); t_rtt_hold(); t_autopower(); t_autopower_silent(); t_autopower_clock(); t_last_age(); t_stages(); t_arrival_stamp(); t_dmr_only(); t_identity();
    if (fails) { printf("pingtshost: %d FAILED\n", fails); return 1; }
    printf("pingtshost: all checks passed (Radio Check %u levels, %u ms steps; time sync %u ms re-ask)\n",
           AESFH_PING_LEVELS, PNG_STEP_MS, TS_REPLY_WAIT_MS);
    return 0;
}

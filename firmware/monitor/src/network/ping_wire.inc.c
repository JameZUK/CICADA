/* ping_wire.inc.c — Radio Check: an authenticated, power-ramped PING -> PONG over the control bursts ===========
 *
 * A range check on the radio itself: start at a low power level and wait for a response; if nothing is received, ramp
 * the power up until there is one. The PING carries the TX power it was sent at, so the PONG goes back at the same
 * level. The ramp stops when every radio it waits for has been heard.
 *
 * ── What it does
 * Radio Check (menu) or `ctl ping` (console) steps Very Low -> Low -> Middle -> High -> Turbo (Very Low below the
 * radio's own four stock levels, per-unit calibrated). At each step it sends one PING keyed at that level and carrying
 * it; every paired radio that hears it answers with a PONG keyed at the same level, echoing the nonce and the level.
 * The ramp stops as soon as every radio it waits for has answered — each one present in the roster now, or heard within
 * a day by the clock (#116; at least one reply when it waits for nobody) — or after Turbo. Each radio is reported once,
 * at the lowest level it answered — a link-margin
 * reading, not just "reachable". A fresh nonce per step means a late PONG from a lower step can never be credited to
 * a higher one.
 *
 * ── Why not stock's "Radio Check" CSBK
 * Stock DMR Radio Check is a plaintext CSBK that any radio answers. Here only a paired radio may answer and
 * nobody may forge an answer: both messages are CMAC'd under the root seed (crypto-core aesfh_ping/aesfh_pong),
 * the PONG must echo the PING's nonce, and a level > Turbo is refused — test_ping.c proves each, by injection.
 *
 * ── Shape (mirrors timesync_wire.inc.c) — both messages are ctl_xch jobs
 *   png_request()  the one implementation; the menu action and `ctl ping` both call it (R-U1). It validates and
 *                  requests the PING job (up to five airings, one level up each — XCH_PWR_POLICY — stopped as
 *                  soon as every present radio has answered). It keys nothing itself.
 *   png_rx_ctl()   dispatched from ctlm_deliver() after authentication, on the console thread only; it never
 *                  transmits: a PING only requests the PONG job (at the PING's level, after the stagger).
 *   png_service()  console-thread idle tick. Keys nothing: it only closes a check — at the end of the step's window
 *                  once every radio it waits for answered (no further step; a member not heard yet still answers in its
 *                  turn, #115), or the last step's window over. The PA is keyed by xch_service(), inside
 *                  ctlb_key_begin/end.
 *
 * ── Constraints found on the bench — keep them
 *   · Every over is inside ctlb_key_begin/end. Keying bare cost bus-unowned writes, full 2 s RX re-entries behind the
 *     over, and a sender deaf ~3 s after every PING -> every PONG lost (R-R7: the fast path, 32 ms re-arm, is only
 *     what you get when the bus is held).
 *   · Time is xch_now() (k_ticks), not g_menu_ms, which runs slow under RTOS load.
 *   · No printed line may contain "pong": mon_client drops such lines (check_recipe_parsers gates it).
 *   · On the bench full power overloads the receiver (control messages 6/10 at full vs 10/10 at the link level) —
 *     the ramp is also what makes a check at close range honest.
 *
 * ── Timing, for any number of radios
 * Every radio that hears a PING answers in its own TURN: its PONG goes out turn x PNG_STAGGER_MS after the PING was
 * delivered (and after the asker's end of call), turn = its net index (mod PNG_TURNS). One PONG over is ~1.5 s, so
 * turns never overlap; every responder computes its turn alone and identically, and two members never share an index,
 * so no two answer at once — whatever the number of responders, while the net has handed out at most PNG_TURNS indices
 * under its key (granted densely from 0, never reused). In a net of two: index 0 at once, index 1 after 2 s.
 * A step's window is the round trip (~2.2 s, measured) plus the last turn any radio this one knows of can take (its
 * roster's highest index) plus a margin — never shorter than PNG_STEP_MS, the window of a net of up to four. The time
 * shown is this step's PING start -> PONG authenticated. Unconfirmed group sends: a lost PING or PONG is what the next
 * level is for. */
#define MON_UNIT_PINGWIRE 1
#include "registry.h"   /* AESFH_REG_IDX_END: the net's index space (crypto-core) */

#define PNG_STAGGER_MS 2000u    /* one turn: > one PONG over (~1.5 s: key 0.15 + 12 bursts 0.72 + unkey 0.66) */
#define PNG_RTT_MS     2200u    /* PING + PONG round trip, measured */
#define PNG_MARGIN_MS   800u
#define PNG_STEP_MS    9000u    /* the shortest window: PNG_RTT_MS + 3 turns + PNG_MARGIN_MS (a net of up to four) */
#define PNG_TURNS      AESFH_PB_MAX   /* turns cycle over the roster's capacity: an asker credits at most that many */
_Static_assert(PNG_MAX_REPLY == AESFH_PB_MAX || PNG_MAX_REPLY == 4u, "a Radio Check credits as many radios as the roster names");

/* This radio's answering turn, as a delay after the PING (see Timing). */
static uint32_t png_turn_ms(void)
{
#ifndef PNG_FAULT_TURN_MOD4            /* fault injection (R-C3): the four turns of a net of two to four -> pingtshost FAILS */
    return (uint32_t)(g_my_idx % PNG_TURNS) * PNG_STAGGER_MS;
#else
    return (uint32_t)(g_my_idx % 4u) * PNG_STAGGER_MS;
#endif
}
/* A step's window: the round trip plus the last turn of any radio this one knows (see Timing). */
static uint32_t png_step_ms(void)
{
    uint32_t end = pb_idx_end(), w;
    if (end < (uint32_t)g_my_idx + 1u) end = (uint32_t)g_my_idx + 1u;
    if (end > PNG_TURNS) end = PNG_TURNS;
    w = PNG_RTT_MS + (end - 1u) * PNG_STAGGER_MS + PNG_MARGIN_MS;
#ifdef PNG_FAULT_STEP_FIXED            /* fault injection (R-C3): the window of a net of up to four, always */
    w = 0u;
#endif
    return w > PNG_STEP_MS ? w : PNG_STEP_MS;
}

static uint8_t  g_png_target;           /* how many radios must answer before the ramp stops    */
static uint32_t g_png_nonce, g_png_t0, g_png_deadline, g_png_step_ms = PNG_STEP_MS;   /* this step's window */
static uint8_t  g_png_pong_level;       /* the queued PONG is keyed at this level (the PING's)   */
static uint32_t g_png_pong_echo;
static int8_t   g_png_pong_rssi;
static uint32_t g_png_reqs, g_png_pings_tx, g_png_pings_rx, g_png_pongs_tx, g_png_pongs_ok,
                g_png_bad, g_png_txfail, g_png_late;
static uint8_t  g_png_auto;             /* the running check is an Auto Power probe: one level, silent, feeds the law */

static uint32_t png_now(void) { return xch_now(); }   /* the one exchange clock */

/* The RSSI a PONG carries and a report prints: dB above the receiving radio's own cal anchor (the one conversion,
 * mode_dmr.inc.c rssi_raw_rel) — not dBm. */
static int8_t png_rel8(uint16_t raw)
{ int16_t d = rssi_raw_rel(raw); return (int8_t)(d < -128 ? -128 : d > 127 ? 127 : d); }

/* The PING — built at send time: a fresh nonce per step (a late PONG cannot cross steps), the step's start time, and
 * the level it is actually sent at, which the PING carries so the reply mirrors it (the data-burst policy picks it —
 * AUTO ramps one level per step, a fixed `ctl pwr` holds every step there). */
static uint32_t g_png_pings_at_req;     /* g_png_pings_tx when this check was requested */
static unsigned png_build_ping(uint8_t *m, uint8_t level, uint16_t try_n)
{
    size_t n;
    if (g_png_state != PNG_ST_WAITING) return 0u;
    g_png_step  = (uint8_t)try_n;
    g_png_lvl   = level;
    g_png_nonce = gen_tx_nonce();
    g_png_t0    = png_now();
    g_png_step_ms = png_step_ms();
    n = aesfh_ping(m, ckey(), g_my_idx, ctl_next_seq(), ctrl_epoch(), g_png_nonce, level);
    return (unsigned)n;
}
static void png_ping_sent(int ok, uint32_t air_ms, uint8_t level)
{
    (void)air_ms; (void)level;
    if (!ok) {
        g_png_txfail++; g_png_state = PNG_ST_FAILED;
        xch_cancel(XCH_PING);
        if (!g_png_auto) ui_notify(UI_WARN, "RADIO CHECK: TX REFUSED");   /* a probe retries quietly (ap_service) */
    } else {
        g_png_pings_tx++;
        g_png_deadline = g_png_t0 + g_png_step_ms;
    }
    if (g_menu_view == MV_RADIOCHECK) menu_view_repaint();   /* show the level being tried — a request: t_ui repaints */
}
/* Who a check waits for (#116, operator 2026-12-02 "Keep ramping for unheard", "Store last-heard time"): every roster
 * member present now, or heard within AESFH_PB_RECENT_H hours by the clock (crypto-core aesfh_pb_expected; the hour is
 * stored, so a reboot keeps it — phonebook.inc.c). Returns how many; *missing = how many of them have not answered this
 * check. A set, not a count: a reply from a radio nobody expected must not stand in for one that is missing. */
static unsigned png_expected(unsigned *missing)
{
    unsigned want = 0u, miss = 0u;
    const uint16_t now_h = pb_hour_now();
    if (g_pb_ready)
        for (uint16_t i = 0; i < g_pb.n; i++) {
            const aesfh_pb_entry *e = &g_pb.e[i];
            unsigned k = 0u;
            if (e->idx == g_my_idx || !aesfh_pb_expected(e, now_h, AESFH_PB_RECENT_H)) continue;
            want++;
            while (k < g_png_nrep && g_png_rep[k].idx != e->idx) k++;
            if (k == g_png_nrep) miss++;
        }
    if (missing) *missing = miss;
    return want;
}
/* Every radio the check waits for has answered (none expected: any one reply). An Auto Power probe measures its present
 * peers: their count. */
static int png_all_answered(void)
{
    unsigned miss = 0u, want;
    if (g_png_auto) return g_png_nrep >= g_png_target;
#ifdef PNG_FAULT_COUNT_TARGET          /* R-C3: any replies up to the count stop the ramp -> pingtshost FAILS */
    return g_png_nrep >= g_png_target;
#endif
    want = png_expected(&miss);
    return want ? miss == 0u : g_png_nrep >= 1u;
}
/* "until all heard": the ramp stops as soon as every radio the check waits for answered — or the check ended. */
static int png_ping_stop(void) { return g_png_state != PNG_ST_WAITING || png_all_answered(); }
/* The next step starts a window after this one started (png_step_ms): the engine's gap runs from the end of an airing,
 * so subtract the airing. */
static uint32_t png_ping_gap(void)
{ uint32_t spent = png_now() - g_png_t0; return spent < g_png_step_ms ? g_png_step_ms - spent : 0u; }
static void png_ping_job(void)
{
    xch_spec s;
    unsigned i; uint8_t *p = (uint8_t *)&s;
    for (i = 0; i < sizeof s; i++) p[i] = 0;
    s.build = png_build_ping; s.stop = png_ping_stop; s.gap = png_ping_gap; s.sent = png_ping_sent;
    s.dst = g_dmr_tg; s.group = 1u; s.pwr = XCH_PWR_POLICY;
    s.tries = (uint16_t)AESFH_PING_LEVELS;
    xch_request(XCH_PING, &s);
}

/* The PONG — echoes the PING's nonce, reports how this radio heard it, and goes out at the level the PING says it was
 * sent at (an explicit level, bypassing the policy). A newer PING replaces an unsent answer. */
static unsigned png_build_pong(uint8_t *m, uint8_t level, uint16_t try_n)
{
    (void)try_n;
    return (unsigned)aesfh_pong(m, ckey(), g_my_idx, ctl_next_seq(), ctrl_epoch(), g_png_pong_echo,
                                g_png_pong_rssi, level);
}
static void png_pong_sent(int ok, uint32_t air_ms, uint8_t level)
{ (void)air_ms; (void)level; if (ok) g_png_pongs_tx++; else g_png_txfail++; }

/* Arm a Radio Check (the whole ramp). Returns 0 (and says why on screen) if it cannot run.
 * Warning: keys the PA — up to five times (AESFH_PING_LEVELS), via the xch PING job. */
static int png_request(void)
{
    if (!ctlm_seed_present()) { g_png_state = PNG_ST_FAILED; ui_notify(UI_WARN, "RADIO CHECK: NOT PAIRED"); return 0; }
#ifndef PNG_FAULT_QUEUES_OUTSIDE_DMR     /* R-C3 */
    if (g_mode != MODE_DMR) { g_png_state = PNG_ST_FAILED; ui_notify(UI_WARN, "RADIO CHECK: DMR ONLY"); return 0; }
#endif
    if (g_png_state == PNG_ST_WAITING || xch_busy(XCH_PING)) { ui_notify(UI_WARN, "RADIO CHECK: BUSY"); return 0; }
    g_png_nrep = 0;
    g_png_step = 0;                                   /* the first step (AUTO: Very Low) */
    g_png_lvl  = ctlb_level_for(0);                   /* shown before the first PING goes out */
    g_png_pings_at_req = g_png_pings_tx;              /* the close waits for this check's first PING */
    /* `of=`: how many it waits for (#116: present, or heard within a day) — at least one */
    { unsigned n = png_expected(0); g_png_target = (uint8_t)(n ? (n < PNG_MAX_REPLY ? n : PNG_MAX_REPLY) : 1u); }
    g_png_state = PNG_ST_WAITING;
    png_ping_job();
    g_png_reqs++;
    return 1;
}

/* Give up a running check (the Radio Check screen's Stop): no further step is aired; what has answered stays shown. */
static void png_stop(void)
{
    if (g_png_state != PNG_ST_WAITING || g_png_auto) return;
    xch_cancel(XCH_PING); g_png_state = PNG_ST_DONE;
}

/* Copy a roster name for the screen: bounded (a 16-char name is not NUL-terminated), uppercased (the font
 * is 0x20-0x5F), and the index when the peer has not advertised a name — an honest number, not a guess. */
static void png_name(char *d, uint16_t idx)
{
    aesfh_pb_entry *e = g_pb_ready ? aesfh_pb_find(&g_pb, idx) : 0;
    unsigned i = 0;
    if (e && e->named && e->name[0]) {
        for (; i < PNG_NAME && i < AESFH_PB_NAME && e->name[i]; i++) {
            char c = e->name[i];
            if (c >= 'a' && c <= 'z') c = (char)(c - 32);
            d[i] = (c < 0x20 || c > 0x5F) ? '?' : c;
        }
    } else {
        char *q = d; *q++ = 'I'; *q++ = 'D'; q = ui_u32(q, idx); i = (unsigned)(q - d);
    }
    d[i] = 0;
}

/* Dispatched from ctlm_deliver() once authenticated. Returns 1 if the type was ours. Never transmits. */
static int png_rx_ctl(uint8_t type, uint16_t from_idx, const uint8_t *msg, unsigned mlen)
{
    (void)from_idx;   /* the sender is re-derived from the authenticated pseudonym, as timesync does */
    if (type != AESFH_CT_PING && type != AESFH_CT_PONG) return 0;
    int8_t rssi = png_rel8(g_ctlm_rssi);

    if (type == AESFH_CT_PING) {
        uint32_t nonce = 0; uint8_t lvl = 0;
        if (aesfh_ping_check(msg, mlen, ckey(), AESFH_REG_IDX_END, ctrl_epoch(), 1, &nonce, &lvl, 0) < 0) { g_png_bad++; return 1; }
        g_png_pings_rx++;
        g_png_pong_echo  = nonce;                     /* from the verified payload */
        g_png_pong_level = lvl;                       /* answer at the level it was asked at */
        g_png_pong_rssi  = rssi;
        { xch_spec s; unsigned i; uint8_t *p = (uint8_t *)&s;   /* a request (the console thread — ctlm_deliver runs nowhere else; queued, not keyed here) */
          for (i = 0; i < sizeof s; i++) p[i] = 0;
          s.build = png_build_pong; s.sent = png_pong_sent;
          s.dst = g_dmr_tg; s.group = 1u; s.pwr = lvl > PWR_TURBO ? PWR_TURBO : lvl; s.tries = 1u;
          s.delay_ms = png_turn_ms();                 /* this radio's turn (see Timing) */
          s.after_eoc = 1u;                      /* answer at the asker's end of call (as stock) */
          s.eoc_have = 1u; s.eoc_base = ctlb_msg_eoc0d();   /* the PING's own arrival baseline */
          xch_request(XCH_PONG, &s); }                /* a newer PING replaces an unsent answer */
        return 1;
    }

    /* PONG */
    { int8_t they = 0; uint8_t lvl = 0;
      int peer;
      if (g_png_state != PNG_ST_WAITING) { g_png_late++; return 1; }      /* unsolicited, or after the ramp */
      peer = aesfh_pong_check(msg, mlen, ckey(), AESFH_REG_IDX_END, ctrl_epoch(), 1, g_png_nonce, &they, &lvl, 0);
      if (peer < 0) { g_png_bad++; return 1; }        /* bad MAC, an earlier step's nonce, unknown sender */
      g_png_pongs_ok++;
      for (unsigned i = 0; i < g_png_nrep; i++) if (g_png_rep[i].idx == (uint16_t)peer) return 1;   /* kept at its lowest level */
      if (g_png_nrep >= PNG_MAX_REPLY) return 1;
      { png_reply_t *r = &g_png_rep[g_png_nrep];
        uint32_t rtt = png_now() - g_png_t0;
        r->idx = (uint16_t)peer;
        r->rtt_ms = (uint16_t)(rtt > 65535u ? 65535u : rtt);
        r->we = rssi; r->they = they;
        r->level = lvl;
        g_png_nrep++; }
      return 1; }
}

/* ══ Auto Power: a background Radio Check probe feeds the law ════════════════════════════════════════════════════
 * Tx Power = Auto (the sixth Tx Power option, PWR_SET_AUTO) runs a closed loop on the voice level: every AP_PERIOD_MS,
 * once the channel has been quiet AP_QUIET_MS (a background xch job, so PTT and a received call always win), one PING
 * goes out at the current voice level (not a ramp); every present peer answers at that level and reports how strongly
 * it heard this radio ("they", dB above its cal anchor). aesfh_pc_update() — the law, crypto-core — turns that into
 * the next level:  thin (< PC_LO_DB) or no reply -> up / back to last-known-good;  in the window -> hold;  too loud
 * (> PC_HI_DB) PC_SETTLE times running -> down one. With several peers the weakest report decides (every one must hear
 * this radio). Auto is a Tx Power option, a check every 2 min when quiet, voice only (data bursts keep their own
 * per-message ramp). A fixed level from the menu, `rf pwr` or `ptt pwr` turns Auto off.
 * The probe reuses the Radio Check's job, nonce and PONG path — no second exchange (R-S5); while it runs a manual
 * Radio Check reports BUSY (one check at a time), and it is invisible on screen except for a level change. */
/* Auto Power window, in dB above the peer's cal anchor (the RSSI a Radio Check reports as "they").
 * PC_LO_DB: measured (one radio pair, n=5 pings) — replies start failing at +16..+20 (APC 44-48), clean 5/5 from +37
 *   (APC 52); +35 keeps ~15-19 dB over the edge.
 * PC_HI_DB: above it a level is wasteful (or, with errors, overload). The overload edge was not reachable at that
 *   geometry (TURBO +87 still clean) — this bound is chosen so the window (45 dB) is wider than the largest level step
 *   (VLO->LOW 39 dB), so the loop cannot hunt between two levels. Unmeasured edge.
 * PC_SETTLE: consecutive above-window exchanges before one step down (never on one sample). */
#define PC_LO_DB  35
#define PC_HI_DB  80
#define PC_SETTLE 3
/* The seek-down pair (control.h). PC_DSTEP_DB: the dB one level is assumed to be worth until the loop has measured
 *   it — just above the largest measured adjacent step above Very Low (LOW->MID 12 dB; MID->HIGH 3, HIGH->TURBO 2;
 *   VLO->LOW is larger on some units — 41 dB on one — and is then tried once, measured and kept). PC_HYST_DB: the
 *   margin above PC_LO_DB a down-step must keep — over the +-3.5 dB scatter one fixed link reads across probes (they
 *   +46..+53 on 5 checks). */
#define PC_DSTEP_DB 15
#define PC_HYST_DB  6
static aesfh_pc_t g_pc; static int g_pc_init=0;   /* 1 once the auto-power loop state g_pc has been initialised */
/* The one init: the loop starts at Very Low (txpower.h: "Auto + pairing start at it") with nothing learned */
static void ap_pc_init(void)
{ aesfh_pc_init(&g_pc, (int8_t)PWR_VLOW, (int8_t)PWR_TURBO, (int8_t)PWR_VLOW, PC_LO_DB, PC_HI_DB, PC_DSTEP_DB, PC_HYST_DB, PC_SETTLE);
  g_pc_init = 1; }
#define AP_PERIOD_MS  120000u  /* a check every 2 min when quiet                                            */
#define AP_RETRY_MS    30000u  /* no reply / could not air: try again sooner — the law has just moved up    */
#define AP_FIRST_MS    10000u  /* the first probe after Auto is chosen (or after boot)                      */
#define AP_QUIET_MS     5000u  /* background: the channel quiet this long first (= TS_BG_QUIET_MS's role)   */
/* A missing reply is only signal evidence when the clocks agree. Every control message is judged fresh against the
 * receiver's clock, so when two radios' clocks are > AESFH_CTR_FRESH_S apart the peer silently drops this radio's PING
 * (and this radio would drop its PONG) at any power. With a clock years off (a stock-firmware flash can leave one so),
 * Auto would read every probe as "no reply" and climb to TURBO — into the bench receiver's known overload — chasing a
 * clock fault. So Auto holds its level, and says so, when:
 *   (1) this radio's clock is implausible (rtc_plausible(): earlier than this firmware's build) — no probe goes out at
 *       all, every peer would refuse it;
 *   (2) a no-reply probe closes while the net's clocks are known to disagree — an authentic message arrived out of the
 *       window within AP_SKEW_HOLD_MS (ctlm_clock_skew_recent, ctl_msg.inc.c). Time sync fixes the clock (the coarse
 *       set); Auto resumes on its own once the mark ages out.
 * A no-reply with no such evidence still steps up: weak signal and a dead peer are the common cases.
 * Note: a CMAC failure on a reply is not treated as clock evidence — it is as likely to be bit errors (a weak signal).
 * AP_SKEW_HOLD_MS: chosen, not measured — five probe periods, so one skewed beacon/time-sync ask holds a few probes
 * rather than one; a skewed peer keeps sending (time-sync asks, beacons), so the mark is refreshed while the fault persists. */
#define AP_SKEW_HOLD_MS (5u * AP_PERIOD_MS)
static uint32_t g_ap_held_clock, g_ap_held_skew;   /* since boot: probes withheld (own clock) / no-replies not counted */
static uint32_t g_ap_due;               /* xch_now() at/after which the next probe may be requested */
static uint32_t g_ap_checks, g_ap_ok, g_ap_none, g_ap_up, g_ap_down;   /* since boot: report DELTAS (R-M1) */
static int8_t   g_ap_last_they = -128;  /* the weakest peer report of the last OK probe, dB above its anchor */

/* Tx Power's Auto half, called only by settings_apply's SET_TX_POWER case (menu, `txpwr`, prefs at boot, a channel change),
 * which writes both shadows (g_tx_pl, and g_pttp_pl the PTT path reads) from the level returned here: 0..4 fixed (Auto off),
 * 5 Auto. Auto turned on starts the loop at Very Low (ap_pc_init); Auto already on (an Auto channel to another) keeps it.
 * Starting at the current level would leave the loop at High or Turbo after a High or Turbo channel, beside a peer at a
 * lower level. */
static uint8_t ap_set(uint32_t val)
{
    if (val >= PWR_SET_AUTO) {
        if (!g_ap_on) {
#ifndef AP_FAULT_STARTS_AT_CURRENT       /* R-C3: Auto inherits the fixed level it replaced -> pingtshost FAILS */
            ap_pc_init();
#else
            aesfh_pc_init(&g_pc, (int8_t)PWR_VLOW, (int8_t)PWR_TURBO, (int8_t)(g_tx_pl > PWR_TURBO ? PWR_TURBO : g_tx_pl),
                          PC_LO_DB, PC_HI_DB, PC_DSTEP_DB, PC_HYST_DB, PC_SETTLE); g_pc_init = 1;
#endif
            g_ap_due = xch_now() + AP_FIRST_MS;
        }
        g_ap_on = 1;
        return (uint8_t)g_pc.idx;
    }
    g_ap_on = 0;
    return (uint8_t)(val > PWR_TURBO ? PWR_TURBO : val);
}

/* Request one probe at the current level. Keys nothing itself (the PING is the xch job). 0 = could not start. */
static int ap_request(void)
{
    xch_spec s; unsigned i; uint8_t *p = (uint8_t *)&s;
    if (!ctlm_seed_present() || g_png_state == PNG_ST_WAITING || xch_busy(XCH_PING)) return 0;
#ifndef PNG_FAULT_QUEUES_OUTSIDE_DMR     /* R-C3 */
    if (g_mode != MODE_DMR) return 0;
#endif
    g_png_nrep = 0; g_png_step = 0;
    g_png_lvl  = (uint8_t)(g_tx_pl > PWR_TURBO ? PWR_TURBO : g_tx_pl);
    g_png_pings_at_req = g_png_pings_tx;
    { unsigned n = pb_present(); g_png_target = (uint8_t)(n ? (n < PNG_MAX_REPLY ? n : PNG_MAX_REPLY) : 1u); }
    g_png_state = PNG_ST_WAITING; g_png_auto = 1;
    for (i = 0; i < sizeof s; i++) p[i] = 0;
    s.build = png_build_ping; s.stop = png_ping_stop; s.sent = png_ping_sent;
    s.dst = g_dmr_tg; s.group = 1u; s.pwr = g_png_lvl;     /* explicit: the voice level under test, not the ramp */
    s.tries = 1u; s.quiet_ms = AP_QUIET_MS;
    xch_request(XCH_PING, &s);
    g_ap_checks++;
    return 1;
}

/* The probe closed (all heard, or its window ran out): feed the law, move the voice level, schedule the next. */
static void ap_finish(void)
{
    int o = g_png_nrep ? AESFH_PC_OK : AESFH_PC_NONE;
    int8_t they = 127;
    uint8_t was = g_tx_pl;
    for (unsigned i = 0; i < g_png_nrep; i++) if (g_png_rep[i].they < they) they = g_png_rep[i].they;
    g_png_state = PNG_ST_DONE; g_png_auto = 0;
    if (o == AESFH_PC_OK) { g_ap_ok++; g_ap_last_they = they; } else g_ap_none++;
    if (o == AESFH_PC_NONE && ctlm_clock_skew_recent(AP_SKEW_HOLD_MS)) {   /* (2): a clock fault, not a signal */
        g_ap_held_skew++;
        if (g_ap_on) ui_notify(UI_WARN, "AUTO PWR HELD: CLOCKS DIFFER");
        g_ap_due = xch_now() + AP_RETRY_MS;
        return; }
    if (g_ap_on) {                                  /* Auto may have been switched off while it ran */
        /* `heard` = how strongly this radio hears the net (the weakest present peer's last authenticated message) — the
         * law's only evidence for which way an unanswered probe points (control.h) */
        int idx = aesfh_pc_update(&g_pc, o, (int16_t)(o == AESFH_PC_OK ? they : 0), pb_heard_rel());
        g_tx_pl = (uint8_t)idx; g_pttp_pl = g_tx_pl;
        if (g_tx_pl > was) g_ap_up++; else if (g_tx_pl < was) g_ap_down++;
        if (g_tx_pl != was) {
            static const char *const N[PWR_LEVELS] = { "VERY LOW", "LOW", "MID", "HIGH", "TURBO" };
            char b[UI_MSG_MAX + 1]; char *q = b; const char *t = "AUTO PWR: ";
            while (*t) *q++ = *t++;
            t = N[g_tx_pl < PWR_LEVELS ? g_tx_pl : PWR_TURBO]; while (*t) *q++ = *t++;
            *q = 0; ui_notify(UI_INFO, b);
        }
    }
    /* the next probe: soon while the loop is moving (a down-step being settled, a level just changed — so a seek-down
     * settles in ~1.5 min, not 6), and on a no-reply run backing off 30 -> 60 -> 120 s (a silent channel is not probed
     * every 30 s for ever); the steady period otherwise. */
    { uint32_t d = AP_PERIOD_MS;
      if (o != AESFH_PC_OK) { unsigned k = g_pc.none_run > 1u ? g_pc.none_run - 1u : 0u; d = AP_RETRY_MS << (k > 2u ? 2u : k); }
      else if (g_pc.down_run || g_tx_pl != was) d = AP_RETRY_MS;
      g_ap_due = xch_now() + (d < AP_PERIOD_MS ? d : AP_PERIOD_MS); }
}

/* Console-thread idle tick (from png_service): request the next probe when it is due. Keys nothing. */
static void ap_service(void)
{
    if (g_png_auto && g_png_state == PNG_ST_FAILED) { g_png_auto = 0; g_ap_none++; g_ap_due = xch_now() + AP_RETRY_MS; }
    if (!g_ap_on || !k_started || !g_mode_armed || !ctlm_seed_present()) return;
    if (g_png_state == PNG_ST_WAITING || xch_busy(XCH_PING) || (int32_t)(xch_now() - g_ap_due) < 0) return;
    if (!rtc_plausible()) { g_ap_held_clock++; g_ap_due = xch_now() + AP_RETRY_MS; return; }   /* (1) */
    if (!ap_request()) g_ap_due = xch_now() + AP_RETRY_MS;
}

static void png_finish(void)
{
    if (g_png_auto) { ap_finish(); return; }   /* a probe closes silently into the law */
    char b[UI_MSG_MAX + 1]; char *q = b; const char *pre = "RADIO CHECK: ";
    g_png_state = PNG_ST_DONE;
    while (*pre) *q++ = *pre++;
    if (!g_png_nrep) { const char *t = "NO REPLY"; while (*t) *q++ = *t++; }
    else { q = ui_u32(q, g_png_nrep); { const char *t = " REPLIED"; while (*t) *q++ = *t++; } }
    *q = 0;
    ui_notify(g_png_nrep ? UI_INFO : UI_WARN, b);
    if (g_menu_view == MV_RADIOCHECK) menu_view_repaint();   /* a repaint request (this is the console thread) */
}

/* Console-thread idle tick. Keys nothing: the PING and PONG are xch jobs. This only closes a check — at the end of
 * the step's window once every radio it waits for answered (png_all_answered), or when the last step's window is over. */
static void png_service(void)
{
    ap_service();                                   /* the Auto Power probe scheduler */
    if (g_png_state != PNG_ST_WAITING) return;
    if (png_all_answered()) {
        /* Every radio the check waits for answered (#116: present, or heard within a day): no further step
         * (png_ping_stop) — but the check stays open to the end of this step's window, the last turn of every member this
         * radio knows (png_step_ms: the roster's and the registry's), so a member not heard yet (just joined, or a new DMR
         * ID) is still credited in its own turn (#115; operator 2026-12-02: "Present count, wait to last turn"). An Auto
         * Power probe closes at once: it only feeds the law, and its peer is the one it measures. */
        if (xch_busy(XCH_PING)) xch_cancel(XCH_PING);
#ifndef PNG_FAULT_CLOSE_AT_TARGET   /* R-C3: pingtshost t_ping_ramp_and_answer FAILS (the late member is not credited) */
        if (!g_png_auto && (int32_t)(png_now() - g_png_deadline) < 0) return;
#endif
        png_finish(); return;
    }
    if (!xch_busy(XCH_PING) && g_png_pings_tx != g_png_pings_at_req
        && (int32_t)(png_now() - g_png_deadline) >= 0) png_finish();
    /* The PING job is gone and never aired one (xch retired it: its build returned nothing, or a stop) — no sent()
     * callback came, so neither close above can ever fire and the check would sit WAITING, refusing every new request
     * (and Auto Power's probe) as BUSY until a reboot. Closed as FAILED, the way a refused key is. */
    else if (!xch_busy(XCH_PING) && g_png_pings_tx == g_png_pings_at_req) {
        g_png_state = PNG_ST_FAILED; g_png_txfail++;
        if (!g_png_auto) ui_notify(UI_WARN, "RADIO CHECK: NOT SENT");
    }
}

/* The heard map: one character per net index 0.. up to the highest this radio knows — '1' answered, '.' did not, 'm' this
 * radio — so who did not answer reads at a glance in a net of any size. */
static void png_heard_map(void)
{
    uint32_t end = pb_idx_end();
    if (end < (uint32_t)g_my_idx + 1u) end = (uint32_t)g_my_idx + 1u;
    for (unsigned i = 0; i < g_png_nrep; i++) if ((uint32_t)g_png_rep[i].idx + 1u > end) end = (uint32_t)g_png_rep[i].idx + 1u;
    puts_("  heard 0.."); putdec(end - 1u); puts_(": ");
    for (uint32_t x = 0; x < end; x++) {
        char c = (x == g_my_idx) ? 'm' : '.';
        for (unsigned i = 0; i < g_png_nrep; i++) if (g_png_rep[i].idx == x) c = '1';
        putc_(c);
        if (x >= 255u && x + 1u < end) { puts_("..."); break; }   /* a line, not a page */
    }
    putc_('\n');
}
static void png_putsdb(int8_t v) { int t = v; putc_(t < 0 ? '-' : '+'); if (t < 0) t = -t; putdec((uint32_t)t); }

/* `ctl ping` — a subcommand of `ctl` (plain `ping` is the host-link sync).
 * Note: no "pong" in any printed text: mon_client drops every reply line containing it (measured). */
static void png_cmd(int argc, char *argv[])
{
    const char *s = argc > 2 ? argv[2] : "";
    if (!streq(s, "show")) {
        puts_("ctl ping: power-ramped Radio Check (LOW..TRB) — KEYS THE PA\n");
        puts_(png_request() ? "  armed (runs from the idle loop; `ctl ping show` until DONE, <= 36 s)\n"
                            : (g_mode != MODE_DMR ? "  REFUSED — Radio Check needs DMR mode\n"
                                                  : "  REFUSED (no seed, or a check is already running)\n"));
        return;
    }
    puts_("radio check: ");
    puts_(g_png_state == PNG_ST_WAITING ? "WAITING" : g_png_state == PNG_ST_DONE ? "DONE"
        : g_png_state == PNG_ST_FAILED ? "FAILED" : "never run");
    puts_("  replies="); putdec((uint32_t)g_png_nrep);
    puts_(" of="); putdec((uint32_t)g_png_target);
    puts_(" step="); puts_(png_lvl_ui(g_png_lvl));
    puts_(" window_ms="); putdec(g_png_step_ms); puts_("\n");
    png_heard_map();
    for (unsigned i = 0; i < g_png_nrep; i++) {
        char nm[PNG_NAME + 1u]; png_name(nm, g_png_rep[i].idx);
        puts_("  idx=");  putdec(g_png_rep[i].idx);
        puts_(" name="); puts_(nm);
        puts_(" rtt_ms="); putdec(g_png_rep[i].rtt_ms);
        puts_(" we_rel="); png_putsdb(g_png_rep[i].we);     /* dB above this radio's cal anchor */
        puts_(" they_rel="); png_putsdb(g_png_rep[i].they); /*   ...and above the peer's cal anchor (from the PONG) */
        puts_(" level="); puts_(png_lvl_ui(g_png_rep[i].level));
        puts_("\n");
    }
    puts_("  reqs=");     putdec((uint32_t)g_png_reqs);
    puts_(" pings_tx="); putdec((uint32_t)g_png_pings_tx);
    puts_(" pings_rx="); putdec((uint32_t)g_png_pings_rx);
    puts_(" replies_tx="); putdec((uint32_t)g_png_pongs_tx);
    puts_(" replies_ok="); putdec((uint32_t)g_png_pongs_ok);
    puts_(" bad=");      putdec((uint32_t)g_png_bad);
    puts_(" late=");     putdec((uint32_t)g_png_late);
    puts_(" txfail=");   putdec((uint32_t)g_png_txfail); puts_("\n");
}

/* `txpwr` — the Auto Power console. `txpwr auto` / `txpwr fixed <level>` go through the menu's setter
 * (menu_set -> settings_apply -> ap_set), the same path as the Tx Power row (R-U1). `check` brings the next probe
 * forward (keys the PA, as a background job). There is no `sim`: the law's bench is crypto-core test_control (every
 * rule + mutants). */
static void cmd_txpwr(int argc, char *argv[])
{
    const char *s = argc>1 ? argv[1] : "status";
    if(!g_pc_init) ap_pc_init();
    if (streq(s,"auto")){
        puts_(menu_set(SET_TX_POWER, PWR_SET_AUTO) ? "Tx Power = Auto (applies on the next idle tick; `cfg save` persists)\n" : "REFUSED\n");
        return;
    } else if (streq(s,"fixed") && argc>2){
        uint8_t v = pwr_parse(argv[2]);
        if(v==0xFFu){ puts_("usage: txpwr fixed <vlow|low|mid|high|turbo>\n"); return; }
        puts_(menu_set(SET_TX_POWER, v) ? "Tx Power fixed (Auto off)\n" : "REFUSED\n");
        return;
    } else if (streq(s,"check")){
        if(!g_ap_on){ puts_("Auto is off — `txpwr auto` first\n"); return; }
        g_ap_due = xch_now(); puts_("probe due now (background: waits for a quiet channel) — KEYS THE PA\n");
        return;
    }
    puts_("txpwr: "); puts_(g_ap_on ? "AUTO" : "fixed");
    puts_("  voice level="); puts_(PWR_NAME[g_tx_pl < PWR_LEVELS ? g_tx_pl : PWR_TURBO]);
    puts_(" lkg="); if(g_pc.lkg<0) puts_("-"); else putdec((uint32_t)g_pc.lkg);   /* the window/settle are constants (source) */
    puts_(" none-run="); putdec(g_pc.none_run);
    puts_(" steps="); for(int i=0;i<PWR_TURBO;i++){ if(i) putc_(','); if(g_pc.step[i]==AESFH_PC_STEP_UNKNOWN) putc_('?'); else putdec((uint32_t)g_pc.step[i]); }
    { int16_t h = pb_heard_rel(); puts_(" heard="); if(h==AESFH_PC_HEARD_NONE) puts_("-"); else png_putsdb((int8_t)(h<-127?-127:h>127?127:h)); }
    putc_('\n');
    puts_("  probes="); putdec(g_ap_checks); puts_(" ok="); putdec(g_ap_ok); puts_(" noreply="); putdec(g_ap_none);
    puts_(" up="); putdec(g_ap_up); puts_(" down="); putdec(g_ap_down);
    puts_(" held-clock="); putdec(g_ap_held_clock); puts_(" held-skew="); putdec(g_ap_held_skew);
    puts_(" last-they="); if(g_ap_last_they==-128) puts_("-"); else { png_putsdb(g_ap_last_they); puts_("dB"); }
    if(g_ap_on){ int32_t d=(int32_t)(g_ap_due - xch_now()); puts_(" next-in="); putdec((uint32_t)(d>0?d:0)/1000u); puts_("s"); }
    puts_("  (since boot)\n");
}

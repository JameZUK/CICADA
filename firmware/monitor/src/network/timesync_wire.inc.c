/* timesync_wire.inc.c — the glue for over-the-air time sync =======================================
 *
 * timesync_policy.inc.c decides when a correction may be applied; control.h/.c carry the wire format (aesfh_time_req /
 * aesfh_time_resp / aesfh_time_resp_check, types 0x40 / 0x41 — 0x30-0x32 are CALL/CALL_ACK/CALL_END). This unit
 * connects them: the TIMEREQ / TIMERESP ctl_xch jobs, the receive handler, the background scheduler, the menu's status
 * line and `rtc sync`. Console thread (ctlm_deliver, the idle tick, the console); it keys nothing itself.
 *
 * ── Sub-second resolution
 * The RTC's own prescaler countdown (RTC_DIV) holds the fraction of the second at ~30 us and is readable: rtc_read_ms()
 * reads it and rtc_adjust_ms() applies corrections at that resolution (rtc_fine.inc.c), so measurement and actuation are
 * finer than TS_TRIM_MS and finer than the FH skew budget (~0.8 s) — with no GPS and no extra hardware. A driver that
 * read only rtc_read()'s whole seconds would quantise every measurement to 1 s and make every correction under a second
 * unapplyable; that is a limit of such a driver, never of the hardware (the datasheet says the divider is readable).
 * GPS remains valuable — it is the only source of absolute time (TS_STRATUM_GPS), which nothing here invents — but it
 * is not what stands between this and a useful correction.
 *
 * Note: applying a correction moves the FH schedule. rtc_hop.inc.c derives the hop slot from rtc_read(), so a step
 * during a call would move the channel under it — which is precisely why ts_decide() takes `in_call` and answers
 * TS_DEFER (tsw_in_call). */
#define MON_UNIT_TSWIRE 1

static ts_state g_ts;
static uint8_t  g_ts_on = 1;          /* menu Time Sync: accept corrections from peers            */
/* A bench run's pause is not the user's setting. g_ts_on is the menu's Time Sync (SET_TIME_SYNC), and prefs_save seeds
 * from it (settings_sync_from_radio), so a pause written there would be persisted by the next auto-save (every console
 * setter arms one) — and from the next reboot neither radio would sync, their clocks would drift apart (2.76 s measured)
 * and FH would lose ~31 % of every 8 s dwell. So the pause is its own flag: the settings store never reads it, and every
 * boot clears it (RAM). tsw_enabled() is the gate — the user's setting and not paused. */
static uint8_t  g_ts_paused;          /* `rtc sync pause|resume`: a bench run's hold. RAM only, never saved       */
static int tsw_enabled(void) { return g_ts_on && !g_ts_paused; }
/* menu Auto Sync: the background period once converged (index into TS_AUTO_MS). Default 10 min. */
#define TS_AUTO_N        5u
#define TS_AUTO_DEFAULT  2u
static const uint32_t TS_AUTO_MS[TS_AUTO_N] = { 0u, 300000u, 600000u, 1800000u, 3600000u };
static uint8_t  g_ts_auto = TS_AUTO_DEFAULT;
static uint8_t  g_ts_ready;
static uint32_t g_ts_req_nonce, g_ts_t0_ms;
static uint8_t  g_ts_awaiting;
static uint32_t g_ts_reqs, g_ts_resps, g_ts_served, g_ts_applied, g_ts_subsec, g_ts_txfail, g_ts_badresp;
/* a net of more than two: replies dropped for a better one heard first, and asks not answered (no time authority) */
static uint32_t g_ts_quieted, g_ts_noauth;
static uint32_t g_ts_trimmed;   /* small remainders (< TS_TRIM_MS) applied at once: the routine correction, one per sync */
/* a radio whose clock is wrong (not just off): coarse sets taken, and out-of-window requests answered / held back */
static uint32_t g_ts_coarse_failed;   /* a coarse set the RTC refused (E-0701) — not a set, not an UNAPPLIED fine step */
static uint32_t g_ts_coarse, g_ts_oow_served, g_ts_oow_ratelim, g_ts_oow_tk; static uint8_t g_ts_oow_tk_set;
/* The out-of-window requests answered, by their authenticated counter: a high-water. A lost clock asks again with a fresh
 * counter every time (its counter is its clock x2/s), so a counter at or below the mark is a replay. The rate limit alone
 * would still let one captured request make this radio key every TS_OOW_SERVE_MS, at the level the request names, and
 * with only the last counter remembered two captured requests replayed alternately (A, B, A …) would each pass. A
 * sender's counter is monotonic and BKP-persisted (ctl_next_seq), so a real ask only rises. One mark, not one per sender:
 * tsw_rx_ctl's from_idx is not MAC-covered (see there). Exact for a two-radio net; in a larger one a second lost-clock
 * asker with a lower counter waits until its counter passes the mark. */
static uint32_t g_ts_oow_ctr, g_ts_oow_replay; static uint8_t g_ts_oow_ctr_set;
/* ...but a mark that never ages would lock out the radio it exists for. An asker that lost its backup domain lost its
 * clock and its BKP counter floor (ctl_seq.inc.c): its counter restarts from a near-zero clock, below the mark, so every
 * ask would be refused as a replay until this radio rebooted. The mark holds for TS_OOW_HW_AGE_MS; past that a lower
 * counter is answered (and becomes the mark). Cost: a captured request buys one reply per 10 min instead of none — still
 * behind the TS_OOW_SERVE_MS rate limit, and still only an authentic message. */
static uint32_t g_ts_oow_ctr_tk;
static uint8_t  g_ts_oow_lvl;          /* the level of the last out-of-window ask answered */
static uint8_t  g_ts_job_aired;        /* the current TIMEREQ job has keyed at least once (see tsw_request) */
#define TS_OOW_HW_AGE_MS 600000u
static int64_t  g_ts_coarse_off_s;     /* the last beyond-the-bound offset, in SECONDS (`last: off=` is int32 ms and wraps) */
#define TS_OOW_SERVE_MS 30000u   /* an out-of-window TIMEREQ (a replay can be one) is answered at most this often */
/* The pseudonym epoch is the sender's, read from its authenticated counter (= its clock x AESFH_CTR_PER_SEC,
 * ctl_msg.inc.c), not from this radio's clock: a radio with a wrong clock would resolve every peer in the wrong hour and
 * refuse it. It also closes the 1.5-2 h gap where a skew passed the 2 h freshness window but missed the +-1 h pseudonym
 * guard. */
static uint32_t tsw_epoch_of(uint32_t ctr) { return (ctr / AESFH_CTR_PER_SEC) / 3600u; }
static uint32_t tsw_msg_epoch(void) { return tsw_epoch_of(g_ctlm_last_ctr); }
/* And the sender mints it from the same counter. The counter is monotonic (max(prev+1, clock x 2)), so after a clock is
 * set back it keeps the old, later value while ctrl_epoch() follows the clock: a slave set back years mid-session would
 * mint its pseudonym in the old hour while its counter stayed in the present, and the master would count bad replies.
 * Deriving the pseudonym epoch from the counter on both sides makes them agree by construction, whatever the clocks are
 * doing. */
/* a verified TIMEREQ is owed an answer: the XCH_TIMERESP job sends it */
/* The request ramps: no reply within TS_REPLY_WAIT_MS -> ask again one power level up (the data-burst policy,
 * ctlb_level_for), Very Low..Turbo, then give up (g_ts_noreply). A fresh nonce per try, so a late reply to an earlier
 * try is refused as a wrong echo rather than mis-timed.
 * The reply mirrors the request: TIMEREQ carries the level it was keyed at and the TIMERESP is keyed at that level, the
 * way a Radio Check PONG mirrors its PING. Otherwise a far radio whose request needed High would be answered at the
 * responder's first Auto level (Very Low), every time, and never sync. */
#define TS_REPLY_WAIT_MS 4000u
/* ── Replies in a net of more than two, without a storm
 * Every radio that hears a TIMEREQ could answer it, at the asker's end of call: N-1 replies keyed at once. Instead each
 * answers in its TURN, TS_TURN_MS (one reply over, ~1.4 s with the identity tail, + margin) apart:
 *   the plan master first (turn 0) — the one radio every asker follows;
 *   any other radio after it, in net-index order: its position = its index - (the asker's index is below it); turn =
 *   1 + position mod TS_TURNS, or position mod TS_TURNS when the asker is the master (it does not answer itself).
 *   Distinct while the net has handed out at most TS_TURNS indices under its key (indices are granted densely from 0,
 *   never reused); in a net of two the one responder always has turn 0, as before.
 * A radio waiting for its turn that hears another reply to the same request (its echo) from a rank as good as its own
 * or better drops its own (g_ts_quieted): in a net that hears its master, the master's reply is the only one aired.
 * A radio with no time authority (TS_STRATUM_NONE) does not answer at all in a net of more than two — the asker's policy
 * would refuse it, and the first reply ends the asker's wait. In a net of two it still answers (the master's own ask).
 * The asker waits for the last turn it can expect: TS_REPLY_WAIT_MS, plus (its roster's index span - 1) turns in a net
 * of more than two. */
#define TS_TURN_MS 2000u
#define TS_TURNS   AESFH_PB_MAX       /* turns cycle over the roster's capacity, as Radio Check's (ping_wire.inc.c) */
static uint8_t  g_ts_step;            /* the try being waited on: 0 = first (Very Low under AUTO) */
static uint32_t g_ts_sent_tick;       /* xch_now() when that try went out */
static uint32_t g_ts_retries, g_ts_noreply;
/* The NTP hold: the responder stamps when a verified TIMEREQ is delivered and reports, in its TIMERESP, how long it
 * held it before stamping the reply. The asker keeps its last estimate both ways — NTP's (used) and Cristian's (the
 * control arm: their difference is the asymmetry the hold removed). */
static uint32_t g_ts_resp_rx_ms;
static int32_t  g_ts_last_off, g_ts_last_off_cristian;
static uint32_t g_ts_last_rtt, g_ts_last_hold;
/* The two airings the round trip is made of: this radio's (this try's TIMEREQ, measured by ctl_xch) and the responder's
 * (its last TIMERESP airing, reported in the reply). g_ts_resp_air = what this radio measured answering. */
static uint32_t g_ts_req_air, g_ts_resp_air, g_ts_last_air_req, g_ts_last_air_resp;
static int32_t  g_ts_last_excess;
static uint8_t  g_ts_last_valid;
/* When the last estimate was taken (xch_now(): monotonic ms, unlike tsw_now_ms which a step moves) and the ask count
 * at that moment — a lost reply leaves `last:` untouched, so without its age it reads as fresh. */
static uint32_t g_ts_last_at_ms, g_ts_last_at_reqs, g_ts_last_at_retries;
/* asks (first tries) made since the last estimate — nonzero = a later ask went unanswered, so `last:` is stale */
/* Per-stage stamps, both roles, on this radio's monotonic clock (xch_now / the burst trace's k_ticks), so every figure is
 * a duration and the two radios' numbers can be laid side by side. NTP assumes the outbound and return legs are equal
 * once `hold` is removed; measured, rtt-hold ran ~380 ms longer one way round than the other. These say where: on air
 * (the burst spans), in each receiver's delivery (last burst -> stamp), or in the responder's hold.
 *   asker:     req key (T0) .. reply's first burst .. reply's last burst .. T3 (reply delivered)
 *   responder: request's first .. last burst .. T1 (request delivered) .. T2 (reply built = keyed) .. reply aired */
static int ctl_msg_bursts(uint32_t *first, uint32_t *last, uint8_t *n);   /* mode_dmr.inc.c */
static uint32_t ctl_pump_gap(void);   /* ctl_burst_rx.inc.c: the delivering pump's gap since the pump before it */
static uint32_t ctl_pump_gap_tk(unsigned th);   /* ctl_burst_rx.inc.c: per-thread ticks in that gap (0 console 1 service 2 idle) */
static const char *con_sec_top(uint32_t *tk);   /* kernel.inc.c: the console section that took the last pump gap */
static uint32_t con_bus_wait(const char **who, uint16_t *line);   /* kernel.inc.c: the console's longest g_bus wait in it */
static uint32_t con_bus_wait_at(const char **cmd);   /* kernel.inc.c: when that wait started (k_ticks) + its command line */
typedef struct { uint32_t key, bfirst, blast, done; uint32_t air, pgap, ptk[3], ctk, bw, bat; const char *csec, *bwho; char bcmd[16]; uint16_t bline; uint8_t nb, valid; } ts_stage_t;
static ts_stage_t g_tsst_ask;           /* this radio as the asker: key=T0, done=T3, air=its request's airing */
static ts_stage_t g_tsst_srv;           /* this radio as the responder: done=T1, key=T2, air=its reply's airing */
static uint32_t   g_ts_t0_tk;           /* T0 on the monotonic clock */
static void ts_stage_bursts(ts_stage_t *s)
{ s->nb = 0; s->bfirst = s->blast = 0; (void)ctl_msg_bursts(&s->bfirst, &s->blast, &s->nb); s->pgap = ctl_pump_gap();
  for (unsigned k = 0; k < 3u; k++) s->ptk[k] = ctl_pump_gap_tk(k);
  s->csec = con_sec_top(&s->ctk); s->bw = con_bus_wait(&s->bwho, &s->bline); { const char *c = 0; unsigned i = 0;   /* copy it: the kernel's buffer is cleared at the next pump */
    s->bat = con_bus_wait_at(&c);
    if (c) for (; i < sizeof s->bcmd - 1u && c[i]; i++) s->bcmd[i] = c[i];
    s->bcmd[i] = 0; } }
static uint32_t tsw_last_asks_since(void) { return g_ts_last_valid ? g_ts_reqs - g_ts_last_at_reqs : g_ts_reqs; }
static uint32_t g_ts_resp_echo;
static uint8_t  g_ts_resp_turn;       /* the queued reply's turn (TS_TURN_MS) */
/* the last authenticated reply: who, at what rank, which flags, and what the policy decided */
static uint16_t g_ts_last_peer = 0xFFFFu;
static uint8_t  g_ts_last_rank = TS_STRATUM_NONE, g_ts_last_flags, g_ts_last_action = 0xFFu;

/* mastership, from bandplan_store.inc.c (included later): the time authority is the plan master. */
static int      bp_is_master(void);
static uint16_t bp_master_idx(void);
static uint32_t pb_dmrid_for_idx(uint16_t idx);   /* phonebook.inc.c (included earlier): roster idx -> DMR ID, 0 = unknown */

/* Two identity spaces. A control message names its sender by roster index (g_my_idx — the MAC resolves the pseudonym to
 * it); mastership names the master by its DMR ID truncated to 16 bits (ms_init(..., rid_dmr_id()) — bp_master_idx()
 * returns g_ms.master_id). Comparing the two as one number works only by accident (with no master known the claimant
 * flag decides, and an empty plan's master=0 happens to equal roster idx 0); once a slave learns its master from a plan
 * push it would refuse every reply as `REJ not-master-chain`. This returns the chain's master in the responder's space:
 * `peer` when the roster maps it to the master's DMR ID; TS_IDX_NONE (the claimant flag decides) when it cannot be
 * mapped; else an index that is never `peer`. */
static uint16_t tsw_chain_master(uint16_t peer)
{
    uint16_t m = bp_master_idx();
    uint32_t d;
    if (m == 0xFFFFu) return 0xFFFFu;
    d = pb_dmrid_for_idx(peer);
    if (!d) return 0xFFFFu;
    return ((uint16_t)d == m) ? peer : (uint16_t)(peer + 1u);   /* a known, different radio: never `peer`; relay rule only */
}
/* the master's source: GPS set the clock within the rank's TTL (gps_nmea.inc.c stamps g_gps_set_ms) */
static int tsw_gps_fresh(void) { return g_gps_set_ms && (uint32_t)(k_ticks - g_gps_set_ms) < TS_RANK_TTL_MS; }
static uint8_t tsw_rank(void)  { return ts_self_rank(&g_ts, bp_is_master(), tsw_gps_fresh(), xch_now()); }
/* the GPS rule, for gps_service's rtc_set: a slave follows its own GPS only if the master's chain is on GPS */
static int tsw_gps_may_set(void) { return ts_gps_may_set(&g_ts, ctlm_seed_present(), bp_is_master(), xch_now()); }

static void tsw_init(void)
{
    if (g_ts_ready) return;
    ts_init(&g_ts);
    g_ts.stratum = TS_STRATUM_NONE;   /* no authority until a better source appears (GPS) */
    g_ts_ready = 1;
}

/* This radio's clock in ms of epoch. rtc_read_ms() reads the prescaler's own countdown (RTC_DIV), so the resolution is
 * ~30 us; it falls back to whole seconds by itself if the fine clock is unavailable, so this stays correct either way;
 * `rtc` says which is in force and g_rtc_fine_refused counts the fallbacks.
 * Note: wraps modulo 2^32 (~49.7 days). That is safe here because every use differences two of them and a difference
 * of wrapped values is exact modulo 2^32. Not a timestamp to store or print. g_menu_ms is ms-since-boot and is not
 * comparable with a peer's epoch. */
static uint32_t tsw_now_ms(void) { return rtc_read_ms(); }

/* T1 and T3 are when the message arrived, not when a thread got to it. NTP needs the two legs to be alike: request key
 * (T0) -> its arrival (T1), reply key (T2) -> its arrival (T3). Stamped at delivery — whenever the thread that pumps
 * control messages next runs — they are not: measured (n=5 per build, both roles), the responder delivered 33-38 ms
 * after the request's last burst every time, but the asker delivered its reply 440-460 ms after the last burst whenever
 * the exchange carried an ARQ ACK — its console thread was waiting on g_bus (con-buswait 436-634 ms) while the RX service
 * held it for the live call. The return leg ran ~415 ms long, so every estimate carried a ~200 ms bias. Whatever the
 * waiter is, the radio already recorded when the bursts arrived, so that is the stamp.
 * Anchor = the message's own header burst, as the RX service routed it (ctl_burst_rx.inc.c stamps every parked burst and
 * keeps the tick of the header that starts the message). Not the burst trace's last arrival minus blocks x 60 ms: the
 * trace also holds other messages' bursts (the peer's ARQ ACK), and one landing after the reply moves T3 ~100 ms. Not the
 * last burst alone: the request is 4 blocks and the reply 5, a 60 ms leg difference.
 * Converted to the RTC by its age on the monotonic clock (both ms). No header stamp (0, or older than a delivery can be)
 * -> the delivery time, and counted. */
#define TS_ANCHOR_MAX_AGE  3000u     /* a trace older than this is not this message's (a delivery is ~0.04-0.5 s late) */
static uint32_t ctl_msg_hdr_tick(void);  /* ctl_burst_rx.inc.c: when the delivered message's header arrived */
static uint32_t g_ts_anch_burst, g_ts_anch_fallback;
static uint32_t tsw_arrival_ms(void)
{
    uint32_t hdr = ctl_msg_hdr_tick(), age;
    if (hdr && (age = xch_now() - hdr) < TS_ANCHOR_MAX_AGE) { g_ts_anch_burst++; return tsw_now_ms() - age; }
    g_ts_anch_fallback++;
    return tsw_now_ms();
}

/* The TIMEREQ and the TIMERESP are ctl_xch jobs, keyed on the console thread inside ctlb_key_begin/end. `rtc sync req`
 * (and the background sync, below) only request; the engine is the one place that checks a length and keys.
 *
 * The TIMEREQ — one try per level (XCH_PWR_POLICY: AUTO = Very Low..Turbo; a fixed `ctl pwr` holds every try there),
 * TS_REPLY_WAIT_MS after each airing ends, until the reply is taken (g_ts_awaiting drops) or Turbo gets no answer.
 * Built at send time: a fresh nonce per try (a late reply to an earlier try is refused as a wrong echo rather than
 * mis-timed) and T0 stamped just before the key. */
/* Who this radio is rides the ask and the reply — encrypted, so only while an encrypted send is possible. A radio that
 * cannot (no clock: it is asking because it lost its time) sends the plain, tail-less message, which every peer parses. */
static const aesfh_ident *tsw_me(aesfh_ident *me)
{
#ifndef TSW_FAULT_IDENT_UNREADY          /* R-C3: identity even when encryption is not ready -> pingtshost FAILS */
    if (ctlm_enc_why_idx(g_my_idx) != CTLM_ENC_OK) return 0;
#endif
    pb_me(me);
    return me;
}
static unsigned tsw_build_req(uint8_t *m, uint8_t level, uint16_t try_n)
{
    aesfh_ident me;
    if (!g_ts_awaiting) return 0u;
    g_ts_step      = (uint8_t)try_n;
    g_ts_req_nonce = gen_tx_nonce();   /* the same conditioned CSPRNG the voice path uses */
    g_ts_t0_ms     = tsw_now_ms();
    g_ts_t0_tk     = xch_now();          /* T0 on the monotonic clock */
    { uint32_t ctr;
      const aesfh_ident *id = tsw_me(&me);                       /* before the counter is minted */
      ctr = ctl_next_seq();
      return (unsigned)aesfh_time_req(m, ckey(), g_my_idx, ctr, tsw_epoch_of(ctr), g_ts_req_nonce,
                                      level, id); }              /* the reply is keyed at it */
}
static void tsw_bg_after(ts_action a);   /* below: a refused key reschedules like a give-up */
static void tsw_req_sent(int ok, uint32_t air_ms, uint8_t level)
{
    (void)level;
    g_ts_req_air = ok ? air_ms : 0u;        /* this try's airing: one leg of the round trip */
    /* Could not key: stop this ramp — and schedule the next ask as a give-up would. The background ask has already
     * cleared g_ts_bg_armed when it fired, so returning without re-arming would stop background sync for good (until a
     * pairing or a reboot) after one refused key. */
    if (!ok) { g_ts_txfail++; g_ts_awaiting = 0; xch_cancel(XCH_TIMEREQ); tsw_bg_after(TS__N); return; }
    g_ts_sent_tick = xch_now(); g_ts_job_aired = 1u;
    if (g_ts_step == 0u) g_ts_reqs++; else g_ts_retries++;
}
static int      tsw_req_stop(void) { return !g_ts_awaiting; }         /* the reply was taken (or the ask gave up) */
static uint32_t tsw_net_end(void);     /* below: one past the highest net index this radio knows (at least its own + 1) */
static uint32_t tsw_req_gap(void)
{
    const uint32_t end = tsw_net_end();
#ifdef TSW_FAULT_FIXED_WAIT            /* R-C3: the asker waits a net of two's time, whatever the net -> pingtshost FAILS */
    return TS_REPLY_WAIT_MS;
#endif
    return TS_REPLY_WAIT_MS + (end > 2u ? ((end < TS_TURNS + 1u ? end : TS_TURNS + 1u) - 1u) * TS_TURN_MS : 0u);
}

/* The TIMERESP — this radio's clock, read at send time (the honest T2), and how long it held the request (NTP). */
static unsigned tsw_build_resp(uint8_t *m, uint8_t level, uint16_t try_n)
{
    uint32_t rs, held; uint16_t rms; aesfh_ident me;
    (void)level; (void)try_n;
    /* the wire format carries the sub-second (frac); without a fine clock it is 0 */
    if (!rtc_fine(&rs, &rms)) { rs = rtc_read(); rms = 0u; }
    /* NTP's T2 - T1: the same clock, the same ms-of-epoch wrap, so the difference is exact */
    held = (rs * 1000u + rms) - g_ts_resp_rx_ms;
    g_tsst_srv.key = xch_now();          /* T2 on the monotonic clock (cross-checks `hold`) */
    /* this radio's rank (master 1 / master-on-GPS 0 / relay r+1 / 255) and who it is (master? chain on GPS?) —
     * the asker follows only the master's chain, and a relay passes on what its chain said about GPS. */
    const aesfh_ident *id = tsw_me(&me);                         /* before the counter is minted */
    uint32_t ctr = ctl_next_seq();                               /* one counter: on the wire and the pseudonym's hour */
    return (unsigned)aesfh_time_resp(m, ckey(), g_my_idx, ctr, tsw_epoch_of(ctr), g_ts_resp_echo,
                                     rs, rms, tsw_rank(),
                                     ts_self_flags(&g_ts, bp_is_master(), tsw_gps_fresh(), xch_now()),
                                     (uint16_t)(held > 0xFFFFu ? 0xFFFFu : held),
                                     (uint16_t)(g_ts_resp_air > 0xFFFFu ? 0xFFFFu : g_ts_resp_air),
                                     id);
}
static void tsw_resp_sent(int ok, uint32_t air_ms, uint8_t level)
{ (void)level; if (ok) { g_ts_served++; g_ts_resp_air = air_ms; g_tsst_srv.air = air_ms; } else g_ts_txfail++; }   /* the next reply reports it */

/* Ask the net for the time. Keys nothing here — requests the TIMEREQ job. quiet_ms 0 = foreground (asked for: Sync
 * Now / `rtc sync req`); >0 = background (the scheduler: only once the channel is quiet). */
static int tsw_request_q(uint32_t quiet_ms)
{
    xch_spec s;
    unsigned i; uint8_t *p = (uint8_t *)&s;
    tsw_init();
    if (!ctlm_seed_present()) { g_ts_txfail++; return 0; }
    /* a TIMEREQ is a DMR control burst: not queued outside DMR. A foreground ask (Sync Now, `rtc sync req`) says why on
     * screen */
#ifndef TSW_FAULT_QUEUES_OUTSIDE_DMR     /* R-C3 */
    if (g_mode != MODE_DMR) { if (!quiet_ms) ui_notify(UI_WARN, "TIME SYNC: DMR ONLY"); return 0; }
#endif
    for (i = 0; i < sizeof s; i++) p[i] = 0;
    s.build = tsw_build_req; s.stop = tsw_req_stop; s.gap = tsw_req_gap; s.sent = tsw_req_sent;
    s.dst = g_dmr_tg; s.group = 1u; s.pwr = XCH_PWR_POLICY; s.tries = (uint16_t)PWR_LEVELS;   /* Very Low..Turbo */
    s.quiet_ms = quiet_ms;
    g_ts_awaiting = 1;                 /* before the first airing: the job's stop reads it */
    g_ts_job_aired = 0;
    xch_request(XCH_TIMEREQ, &s);
    return 1;
}
/* A foreground ask (`rtc sync req`, Sync Now) joins an exchange already being aired: xch_request would replace the job
 * (try 0 = Very Low, a new nonce), and a reply in flight for the abandoned higher-level try would then be refused as a
 * wrong echo — a ~15 s ask cadence on a link that needs Mid would never get past the bottom of the ramp.
 * ...but only an exchange that has aired: a background ask is a quiet-channel job (TS_BG_QUIET_MS) that may not have
 * keyed yet, and joining it would make Sync Now wait behind that quiet wait. Nothing is in flight for a job that has
 * not aired, so a foreground ask replaces it (quiet 0). */
static uint32_t g_ts_fg_joined;
static int tsw_request(uint16_t peer_idx)
{
    (void)peer_idx;                    /* TIMEREQ is not addressed — any peer may answer */
    if (g_ts_awaiting && xch_busy(XCH_TIMEREQ) && g_ts_job_aired) { g_ts_fg_joined++; return 1; }   /* still waiting for its reply */
    return tsw_request_q(0u);
}

/* ══ The background scheduler — the net keeps itself in step, autonomously ═══════════════════════════════════════
 * Sync at boot, right after pairing, and periodically — in the background, automatically, with PTT overriding. A
 * slave paces itself from each decision:
 *   CONFIRMING / DEFER / RATELIMIT -> again in TS_BG_CONFIRM_MS (a step needs 3 agreeing exchanges)
 *   ACCEPT / TRIM / INSTEP (in step) -> again after the Auto Sync period (menu; Off = not periodically)
 *   a refusal                       -> back off TS_BG_BACKOFF_MS
 *   no reply (the ramp gave up)     -> back off TS_BG_BACKOFF_MS, doubling per consecutive give-up up to
 *                                      TS_BG_BACKOFF_MAX_MS; any reply (or pairing) resets it
 * Every scheduled exchange is a background job (quiet TS_BG_QUIET_MS): it waits for a quiet channel, and a
 * key-down or a received call restarts that wait. The master never asks; Time Sync Off stops it.
 * A foreground ask (Sync Now / `rtc sync req`) feeds the same pacing, so it runs on to convergence by itself. */
#define TS_BG_QUIET_MS    5000u
#define TS_BG_CONFIRM_MS  15000u
#define TS_BG_BACKOFF_MS  120000u
/* A slave whose master never answers must not ramp to Turbo every ~2 min forever (five overs Very Low..Turbo every
 * ~150 s, all day — at close range those Turbo overs have dropped a bench radio's USB). A give-up is evidence the master
 * is absent (off, out of range, not paired), and asking harder sooner cannot change that: the backoff doubles per
 * consecutive give-up, 2 -> 4 -> 8 -> 16 -> 32 min (then held), and the first reply of any kind — or a new pairing —
 * puts it back to 2 min. The stock firmware has no time sync, so there is no stock value: this is NTP's own shape (the
 * poll interval grows while the server is unreachable). */
#define TS_BG_BACKOFF_MAX_MS (TS_BG_BACKOFF_MS << 4)
static uint8_t  g_ts_giveups;          /* consecutive ramps with no reply (reset by any reply) */
static uint8_t  g_ts_bg_armed = 1;     /* a background exchange is scheduled — armed at boot */
static uint32_t g_ts_bg_due;           /* xch_now() at/after which it may be requested */
static uint32_t g_ts_bg_sent;          /* background exchanges requested (counted, `rtc sync`) */
/* the first background ask after boot: when (k_ticks) — to see whether it races the boot arm */
static uint32_t g_ts_bg_first_ms;
/* the armed ask is the periodic Auto Sync re-check (not boot / convergence / backoff / after-pairing): only that one is
 * the menu's to cancel or re-time when Auto Sync changes (tsw_auto_changed). */
static uint8_t  g_ts_bg_periodic;
static void tsw_bg_in(uint32_t ms) { g_ts_bg_due = xch_now() + ms; g_ts_bg_armed = 1; g_ts_bg_periodic = 0; }
/* pairing just completed on the joiner: sync to the new master now (pair_wire.inc.c) */
static void tsw_sync_soon(void) { g_ts_giveups = 0; tsw_bg_in(0u); }
/* the no-reply backoff for the n-th consecutive give-up (n >= 1): doubling, held at the cap */
static uint32_t tsw_noreply_backoff(uint8_t n)
{
    uint32_t ms = TS_BG_BACKOFF_MS;
    while (n > 1u && ms < TS_BG_BACKOFF_MAX_MS) { ms <<= 1; n--; }
    return ms;
}
static void tsw_bg_after(ts_action a)
{
    if (a == TS__N) {                  /* no reply: the ramp gave up */
        if (g_ts_giveups < 0xFFu) g_ts_giveups++;
        tsw_bg_in(tsw_noreply_backoff(g_ts_giveups));
        return;
    }
    g_ts_giveups = 0;                  /* the master answered (whatever it decided) */
    switch (a) {
    case TS_CONFIRMING: case TS_DEFER: case TS_RATELIMIT: tsw_bg_in(TS_BG_CONFIRM_MS); break;
    case TS_ACCEPT_COARSE: tsw_bg_in(TS_BG_CONFIRM_MS); break;   /* the fine sync follows at once */
    case TS_ACCEPT: case TS_TRIM: case TS_INSTEP:
        if (TS_AUTO_MS[g_ts_auto < TS_AUTO_N ? g_ts_auto : TS_AUTO_DEFAULT]) {
            tsw_bg_in(TS_AUTO_MS[g_ts_auto < TS_AUTO_N ? g_ts_auto : TS_AUTO_DEFAULT]); g_ts_bg_periodic = 1;
        } else g_ts_bg_armed = 0;      /* Auto Sync Off: in step, and nothing more is scheduled */
        break;
    default: tsw_bg_in(TS_BG_BACKOFF_MS); break;
    }
}

/* The menu changed Auto Sync (settings_apply, on a change only). Read only when the next re-check is scheduled, a
 * re-check already armed under the old period would still fire: Auto Sync Off would send one more background ask (with
 * its power ramp) up to an hour later, and 60 -> 5 min would still wait the hour. Off cancels the periodic re-check; a
 * new period re-times it from now. Boot / convergence / backoff / after-pairing asks are not periodic and are left
 * alone — Off means "no periodic re-checks", not "never sync" (the ACCEPT branch above). */
static void tsw_auto_changed(void)
{
    uint32_t ms = TS_AUTO_MS[g_ts_auto < TS_AUTO_N ? g_ts_auto : TS_AUTO_DEFAULT];
    if (g_ts_bg_armed && !g_ts_bg_periodic) return;           /* boot / convergence / backoff ask pending: its own */
    if (ms) { tsw_bg_in(ms); g_ts_bg_periodic = 1; }          /* re-time it — or arm it: Off -> on must resume */
    else    { g_ts_bg_armed = 0; g_ts_bg_periodic = 0; }
}

/* Dispatched from ctlm_deliver() once the message is authenticated. Returns 1 if it was ours. */
/* "In a call" for the step/set decision: ts_decide's contract is a call up in either direction, and g_call.phase only
 * moves for CALL/CALL_ACK signalling — a plain PTT over, sent or received, leaves it idle, so a foreground ACCEPT (or a
 * coarse set) could otherwise move the hop slot and the time-rotating key under a received voice over. */
static int tsw_in_call(void){ return g_call.phase != CALL_ST_IDLE || g_tx_active || radio_rx_call_active(); }
/* One past the highest net index this radio knows: its roster's, and its own. */
static uint32_t pb_idx_end(void);   /* phonebook.inc.c */
static uint32_t tsw_net_end(void)
{ uint32_t e = pb_idx_end(); return e > (uint32_t)g_my_idx + 1u ? e : (uint32_t)g_my_idx + 1u; }
/* This radio's turn to answer `asker` (see TS_TURN_MS), and whether it answers at all: 0xFF = it does not. */
static uint8_t tsw_turn(uint16_t asker)
{
    uint32_t pos;
    if (bp_is_master()) return 0u;
    if (tsw_net_end() <= 2u) return 0u;                    /* a net of two: the one responder, at once (as before) */
#ifndef TSW_FAULT_NOAUTH_ANSWERS       /* R-C3: a radio with no time authority answers in a net of any size -> pingtshost FAILS */
    if (tsw_rank() >= TS_STRATUM_NONE) return 0xFFu;
#endif
    pos = ((uint32_t)g_my_idx - (asker < g_my_idx ? 1u : 0u)) % TS_TURNS;
#ifdef TSW_FAULT_ONE_TURN              /* R-C3: every responder answers at once -> pingtshost FAILS */
    pos = 0u;
#endif
    return (uint8_t)(tsw_chain_master(asker) == asker ? pos : 1u + pos);   /* the master asked: it takes no turn */
}
static int tsw_rx_ctl(uint8_t type, uint16_t from_idx, const uint8_t *msg, unsigned mlen)
{
    /* from_idx is deliberately unused, and that is the safer design rather than an oversight.
     * A TIMEREQ gets this radio's clock whoever asked — the asker's policy decides whether it is worth
     * listening to. A TIMERESP's responder is re-derived from the authenticated payload by
     * aesfh_time_resp_check(), so trusting a caller-supplied index here would be accepting an
     * identity the MAC never covered. */
    (void)from_idx;
    if (type != AESFH_CT_TIMEREQ && type != AESFH_CT_TIMERESP) return 0;
    tsw_init();

    if (type == AESFH_CT_TIMEREQ) {
        /* Answer with this radio's clock, in its turn (tsw_turn). In a net of two it answers even at TS_STRATUM_NONE and
         * says so in the stratum field — the asker's policy decides whether it is worth listening to (rule 1: strictly
         * better only); in a larger net such a reply would only end the asker's wait for a better one. */
        uint32_t echo = 0; uint8_t lvl = 0; int asker; aesfh_ident who;
        /* The echo is read from the verified payload. `msg` is the whole frame (header | payload | 8 B CMAC tag), so
         * its last 4 bytes are the tail of the tag, not the nonce — and the wire is little-endian.
         * crypto-core/test_timesync round-trips request -> check -> response -> check, and keeps the tail echo as a
         * refused case. */
        asker = aesfh_time_req_check(msg, mlen, ckey(), AESFH_REG_IDX_END, tsw_msg_epoch(), 1, &echo, &lvl, 0, &who);
        if (asker < 0) {
            g_ts_badresp++; return 1;
        }
        if (g_ctlm_last_oow) {                           /* out of this radio's window: a lost clock asking, or a replay */
            if (g_ts_oow_ctr_set && g_ctlm_last_ctr <= g_ts_oow_ctr && (uint32_t)(xch_now() - g_ts_oow_ctr_tk) < TS_OOW_HW_AGE_MS) { g_ts_oow_replay++; return 1; }   /* a replay (the high-water, above) */
            /* The hold-off must not defeat the asker's ramp. A lost clock asks Very Low..Turbo a few seconds apart with
             * rising counters, and the reply mirrors the request's level: when its Very Low try reached this radio but
             * the Very Low reply did not reach it, the Low try arrives inside TS_OOW_SERVE_MS and would be held — so the
             * ramp would never buy a reply it could hear. A try at a higher level than the one last answered is the
             * ramp's next step and is served; at most PWR_LEVELS replies per hold-off, each still a fresh authentic
             * counter. */
            if (g_ts_oow_tk_set && (uint32_t)(xch_now() - g_ts_oow_tk) < TS_OOW_SERVE_MS && lvl <= g_ts_oow_lvl) { g_ts_oow_ratelim++; return 1; }
            g_ts_oow_tk = xch_now(); g_ts_oow_tk_set = 1; g_ts_oow_served++; g_ts_oow_lvl = lvl;
            g_ts_oow_ctr = g_ctlm_last_ctr; g_ts_oow_ctr_set = 1; g_ts_oow_ctr_tk = xch_now();
        }
        /* Queued, not sent here: keyed from ctlm_deliver it would have no g_bus (a bus-less over costs bus-unowned
         * writes, full 2 s RX re-entries behind it and a deaf sender). The XCH_TIMERESP job sends it inside
         * ctlb_key_begin/end, reading the clock at send time, which is also the more honest timestamp. */
#ifndef TSW_FAULT_NO_LEARN               /* R-C3: the asker's identity dropped -> pingtshost FAILS */
        /* ...but not from an out-of-window request: it is served without the replay high-water (a lost clock must be
         * able to sync, ctl_msg.inc.c), so it may be a replayed capture — learning from it would rewrite that radio's
         * name / DMR ID to its own older values (private calls to the stale ID) until its next in-window message. */
        if (!g_ctlm_last_oow) pb_learn((uint16_t)asker, who.dmr_id, who.name, who.len);   /* who asked (in window: not a replay) */
#endif
        { const uint8_t turn = tsw_turn((uint16_t)asker);
          if (turn == 0xFFu) { g_ts_noauth++; return 1; }  /* no time authority to offer a net of more than two */
          g_ts_resp_turn = turn; }
        g_ts_resp_echo = echo;
        g_ts_resp_rx_ms = tsw_arrival_ms();              /* NTP's T1 — when the request arrived */
        ts_stage_bursts(&g_tsst_srv); g_tsst_srv.done = xch_now(); g_tsst_srv.key = 0; g_tsst_srv.air = 0;   /* the responder's stages */
        g_tsst_srv.valid = 1;
        { xch_spec rs; unsigned i; uint8_t *p = (uint8_t *)&rs;   /* request it (the console thread — ctlm_deliver runs nowhere else; queued, not keyed here) */
          for (i = 0; i < sizeof rs; i++) p[i] = 0;
          rs.build = tsw_build_resp; rs.sent = tsw_resp_sent;
          rs.dst = g_dmr_tg; rs.group = 1u; rs.pwr = lvl; rs.tries = 1u;   /* explicit: the request's level (mirrored) */
          rs.after_eoc = 1u;                     /* answer at the asker's end of call (as stock) */
          rs.eoc_have = 1u; rs.eoc_base = ctlb_msg_eoc0d();  /* the TIMEREQ's own arrival baseline */
          rs.delay_ms = (uint32_t)g_ts_resp_turn * TS_TURN_MS;   /* this radio's turn (TS_TURN_MS) */
          xch_request(XCH_TIMERESP, &rs); }
        return 1;
    }

    /* TIMERESP */
    {
        uint32_t epoch_s = 0, hw = 0, rtt = 0, t1;
        uint16_t frac = 0;
        uint8_t  strat = TS_STRATUM_NONE;
        uint16_t hold = 0;                               /* the responder's hold, ms */
        uint16_t rair = 0;                               /* the responder's reply airing, ms (0 = unknown) */
        uint8_t  flags = 0;                              /* responder: master? chain on GPS? */
        int      peer;
        aesfh_ident who;                                 /* the responder's identity, if its reply carried one */
        int32_t  off;
        ts_action a;
        /* Another radio's reply to the request this radio is waiting to answer, from a rank as good or better: this
         * radio's reply would add nothing — dropped before it keys (see TS_TURN_MS). Read with the request's own echo;
         * the CMAC and the echo make it that request's reply. */
        if (xch_busy(XCH_TIMERESP)
            && aesfh_time_resp_check(msg, mlen, ckey(), AESFH_REG_IDX_END, tsw_msg_epoch(), 1, g_ts_resp_echo,
                                     0, 0, &strat, 0, 0, 0, 0, 0) >= 0
#ifndef TSW_FAULT_NO_QUIET             /* R-C3: a reply is aired after a better one was heard -> pingtshost FAILS */
            && strat <= tsw_rank()
#else
            && 0
#endif
            ) { xch_cancel(XCH_TIMERESP); g_ts_quieted++; return 1; }
        if (!g_ts_awaiting) { g_ts_badresp++; return 1; }   /* unsolicited: this radio asked nobody */
        /* the responder is the index its authenticated header names, any in the net's space (its pseudonym is checked for
         * that index alone: 3 HMACs whatever the net's size) */
        peer = aesfh_time_resp_check(msg, mlen, ckey(), AESFH_REG_IDX_END, tsw_msg_epoch(), 1,
                                     g_ts_req_nonce, &epoch_s, &frac, &strat, &flags, &hold, &rair, &hw, &who);
        if (peer < 0) {
            g_ts_badresp++; return 1;                        /* bad MAC, wrong echo, or replay */
        }
#ifndef TSW_FAULT_NO_LEARN
        pb_learn((uint16_t)peer, who.dmr_id, who.name, who.len);   /* who answered */
#endif
        g_ts_awaiting = 0; g_ts_resps++;
        t1  = tsw_arrival_ms();                          /* NTP's T3 — when the reply arrived (see above) */
        /* NTP, not Cristian: remove the responder's hold from the round trip. Cristian's figure is kept
         * beside it — the control arm, so every exchange measures the asymmetry it would have carried. */
        g_ts_last_off_cristian = ts_offset(g_ts_t0_ms, t1, (int64_t)epoch_s * 1000 + (int64_t)frac, &rtt);
        off = ts_offset_hold(g_ts_t0_ms, t1, (int64_t)epoch_s * 1000 + (int64_t)frac, hold, &rtt);
        g_ts_last_off = off; g_ts_last_rtt = rtt; g_ts_last_hold = hold; g_ts_last_valid = 1;
        g_ts_last_at_ms = xch_now(); g_ts_last_at_reqs = g_ts_reqs; g_ts_last_at_retries = g_ts_retries;
        ts_stage_bursts(&g_tsst_ask); g_tsst_ask.key = g_ts_t0_tk; g_tsst_ask.done = g_ts_last_at_ms;   /* the asker's stages */
        g_tsst_ask.air = g_ts_req_air; g_tsst_ask.valid = 1;
        /* The net rules first (the master takes time from nobody; a slave follows only the master's chain — the
         * responder index is the one the MAC resolved, never a caller-supplied one), then the rank rules. in_call: a
         * step must not move the hop channel under a live call. */
        g_ts_last_peer = (uint16_t)peer; g_ts_last_rank = strat; g_ts_last_flags = flags;
        /* The RTT bound applies to the network round trip, hold removed (clamped: a hold longer than the rtt is
         * impossible), judged against the two airings that make it up, not a fixed 2000 ms — see ts_rtt_excess() for
         * the measurement and the reasoning (1822 ms of round trip was two ~1.2 s airings). */
        g_ts_last_air_req = g_ts_req_air; g_ts_last_air_resp = rair;
        g_ts_last_excess = ts_rtt_excess(rtt - (hold < rtt ? hold : rtt), g_ts_req_air, rair);
        /* a clock that is simply wrong (beyond the 24 h bound — and beyond `off`'s int32 ms) is a set, not a step */
        { int64_t off_s = (int64_t)epoch_s - (int64_t)rtc_read();
          ts_state pre = g_ts;                    /* a set that does not land must leave no trace in the policy */
          uint8_t giveups_pre = g_ts_giveups;     /* tsw_bg_after(ACCEPT_COARSE) resets it before the set is tried */
          ts_action ca = ts_decide_coarse(&g_ts, off_s, strat, flags, (uint16_t)peer,
                                          bp_is_master(), tsw_chain_master((uint16_t)peer), tsw_in_call(),
                                          !rtc_plausible(), xch_now());
          if (ca != TS__N) {
              g_ts_last_action = (uint8_t)ca; g_ts_coarse_off_s = off_s;
              tsw_bg_after(ca);
              if (ca == TS_ACCEPT_COARSE) {
                  uint32_t lead_ms = (uint32_t)frac + (rtt - (hold < rtt ? hold : rtt)) / 2u;   /* the master's ms + half the path */
                  /* Time Sync Off is a set that does not land too: the ACCEPT's have_set / last_set_ms / sync_peer are
                   * undone as for a refused write */
                  if (tsw_enabled() && rtc_set(epoch_s + lead_ms / 1000u)) {   /* counted + announced only when it landed */
                      g_ts_coarse++;
                      ui_notify(UI_INFO, "TIME SET FROM MASTER");
                  } else {
                      /* Undo: the policy has already counted ACCEPT_COARSE and set have_set / last_set_ms (a 60 s rate
                       * limit on the next fine accept) and sync_peer; a set that never happened must not be reported as
                       * the fine clock going away (UNAPPLIED). Undo it and count it on its own.
                       * Undo only what the ACCEPT wrote: restoring the whole of `pre` would also bring back the
                       * synced/stratum that ts_decide_coarse correctly dropped for a clock that cannot be right, and the
                       * radio would then advertise a real rank in every TIMERESP it served (a slave could coarse-set
                       * from it). */
                      g_ts.agree = pre.agree; g_ts.have_set = pre.have_set; g_ts.last_set_ms = pre.last_set_ms;
                      g_ts.sync_peer = pre.sync_peer; g_ts.n[TS_ACCEPT_COARSE] = pre.n[TS_ACCEPT_COARSE];
                      g_ts_last_action = (uint8_t)TS__N;
                      if (!tsw_enabled()) { g_ts_giveups = giveups_pre; return 1; }   /* Off/paused: not a fault */
                      g_ts_coarse_failed++; ui_notify(UI_WARN, "TIME SET FAILED - RTC");
                      /* and it is paced like a give-up (the no-reply backoff), not re-asked at the ACCEPT's confirm
                       * rate: an RTC that refuses writes would re-decide ACCEPT_COARSE every 15-19 s — a full power ramp
                       * + the master's reply each time, forever. */
                      g_ts_giveups = giveups_pre; tsw_bg_after(TS__N);
                  }
              }
              return 1;
          } }
        { ts_state fpre = g_ts;                          /* what an ACCEPT that does not land must give back */
          uint8_t  fgu  = g_ts_giveups;
        a = ts_decide_net(&g_ts, off, g_ts_last_excess, strat, flags, (uint16_t)peer,
                          bp_is_master(), tsw_chain_master((uint16_t)peer), tsw_in_call(), xch_now());
        g_ts_last_action = (uint8_t)a;
        tsw_bg_after(a);                                 /* pace the next exchange from this one */
        /* The small remainder is applied — there is no deadband (timesync_policy.inc.c TS_TRIM_MS). Where it cannot be
         * (Time Sync Off, a bench pause, no fine clock) the radio is exactly where an estimate of 0 leaves it: in step —
         * the rank ts_decide gave stands, it measured that — and nothing moved; the verdict and its counter say so.
         * Routine, once per Auto Sync period: counted (`rtc sync` trimmed=), no notice on the screen. */
        if (a == TS_TRIM) {
            if (tsw_enabled() && rtc_adjust_ms(off)) g_ts_trimmed++;
            else { g_ts.n[TS_TRIM]--; g_ts.n[TS_INSTEP]++; g_ts_last_action = (uint8_t)TS_INSTEP; }
            return 1;
        }
        if (a != TS_ACCEPT) return 1;
        /* An ACCEPT is a step that happened. ts_decide has already set synced + stratum (so this radio would serve rank
         * r+1 in every TIMERESP — a slave could take time from a clock that never moved), have_set + last_set_ms (a 60 s
         * rate limit on the retry) and sync_peer — before the actuator ran. Two ways it does not run: Time Sync is Off (a
         * Sync Now with the menu at Off), or the fine clock refuses the step. Give back exactly what the ACCEPT wrote
         * (the evidence series and the chain stamp stay: they were observations, not a step). */
        if (!tsw_enabled() || !rtc_adjust_ms(off)) {
            g_ts.stratum = fpre.stratum; g_ts.synced = fpre.synced; g_ts.synced_ms = fpre.synced_ms;
            g_ts.have_set = fpre.have_set; g_ts.last_set_ms = fpre.last_set_ms; g_ts.sync_peer = fpre.sync_peer;
            g_ts.agree = fpre.agree; g_ts.n[TS_ACCEPT] = fpre.n[TS_ACCEPT];
            g_ts_last_action = (uint8_t)TS__N;
            if (!tsw_enabled()) return 1;                /* Off/paused: not a fault, and nothing is scheduled while Off */
            g_ts_subsec++; ui_notify(UI_WARN, "TS UNAPPLIED - NO FINE RTC");
            g_ts_giveups = fgu; tsw_bg_after(TS__N);     /* paced like a give-up (the coarse set's rule) */
            return 1;
        } }

        /* The actuator matches the decision: rtc_adjust_ms() folds the whole seconds into the hardware counter and keeps
         * the remainder as the bounded software residue the hardware cannot express. g_ts_subsec counts corrections the
         * clock could not take at all — it must read 0 whenever `rtc` says [FINE], and a rise means the fine clock went
         * away. */
        g_ts_applied++;
        ui_notify(UI_INFO, "TIME STEPPED");
        return 1;
    }
}

/* Console-thread idle tick. Keys nothing (the TIMEREQ/TIMERESP are xch jobs): it only gives up — the
 * last try (Turbo) got no reply within TS_REPLY_WAIT_MS. */
static void tsw_service(void)
{
    if (g_ts_awaiting && !xch_busy(XCH_TIMEREQ) && (uint32_t)(xch_now() - g_ts_sent_tick) >= TS_REPLY_WAIT_MS)
        { g_ts_awaiting = 0; g_ts_noreply++; tsw_bg_after(TS__N); }   /* no reply -> back off */
    /* the scheduled background exchange, when it is due and this radio should ask */
    /* Note: g_mode_armed: an un-armed radio cannot receive the reply (the RX service refuses to tick it), so asking
     * before the boot arm completes can only waste a transmission (measured: after a reboot the first background ask
     * ramped Low..Turbo with no reply reaching the slave). */
    if (g_ts_bg_armed && tsw_enabled() && k_started && g_mode_armed && ctlm_seed_present() && !bp_is_master()
        && !g_ts_awaiting && !xch_busy(XCH_TIMEREQ) && (int32_t)(xch_now() - g_ts_bg_due) >= 0) {
        g_ts_bg_armed = 0;
        if (tsw_request_q(TS_BG_QUIET_MS)) { if (!g_ts_bg_sent) g_ts_bg_first_ms = k_ticks; g_ts_bg_sent++; }
    }
}

/* The time status — one formatter for the menu's `Time` row and `rtc sync` (R-U1). <= 13 chars (the menu
 * value column): MASTER / MASTER GPS / SYNCING / SYNC R<n> <name> / NOT SYNCED. The name is the roster's (the
 * font is 0x20-0x5F, so uppercased), else ID<idx> — an honest number, never a guess. */
static void ts_menu_status(char *out)
{
    char *p = out; const char *t;
    uint8_t r = tsw_rank();
    if (bp_is_master()) t = tsw_gps_fresh() ? "MASTER GPS" : "MASTER";
    else if (g_ts_awaiting || xch_busy(XCH_TIMEREQ)) t = "SYNCING";
    else if (r == TS_STRATUM_NONE) t = "NOT SYNCED";
    else {
        aesfh_pb_entry *e = (g_pb_ready && g_ts.sync_peer != 0xFFFFu) ? aesfh_pb_find(&g_pb, g_ts.sync_peer) : 0;
        unsigned i;
        *p++ = 'S'; *p++ = 'Y'; *p++ = 'N'; *p++ = 'C'; *p++ = ' '; *p++ = 'R'; p = ui_u32(p, r); *p++ = ' ';
        if (e && e->named && e->name[0]) {
            for (i = 0; i < 5u && i < AESFH_PB_NAME && e->name[i]; i++) {
                char c = e->name[i];
                if (c >= 'a' && c <= 'z') c = (char)(c - 32);
                *p++ = (c < 0x20 || c > 0x5F) ? '?' : c;
            }
        } else if (g_ts.sync_peer != 0xFFFFu) { *p++ = 'I'; *p++ = 'D'; p = ui_u32(p, g_ts.sync_peer); }
        *p = 0;
        return;
    }
    while (*t) *p++ = *t++;
    *p = 0;
}

static const char *tsw_action_name(ts_action a)
{
    switch (a) {
    case TS_ACCEPT:      return "ACCEPT";
    case TS_DEFER:       return "DEFER(call up)";
    case TS_CONFIRMING:  return "CONFIRMING";
    case TS_INSTEP:      return "IN-STEP";
    case TS_TRIM:        return "TRIM";
    case TS_REJ_STRATUM: return "REJ stratum";
    case TS_REJ_RTT:     return "REJ rtt";
    case TS_REJ_BOUND:   return "REJ bound";
    case TS_RATELIMIT:   return "RATELIMIT";
    case TS_REJ_SELF_MASTER: return "REJ we-are-master";
    case TS_REJ_CHAIN:   return "REJ not-master-chain";
    case TS_ACCEPT_COARSE: return "COARSE-SET";
    case TS__N:          break;
    }
    return "?";
}

/* `rtc sync ...` — a subcommand of the existing `rtc`, not a rival command. */
static void tsw_cmd(int argc, char *argv[])
{
    const char *s = argc > 2 ? argv[2] : "";
    tsw_init();
    if (streq(s, "req")) {
        puts_("rtc sync: asking — KEYS THE PA\n");
        puts_(tsw_request(0) ? "  queued (Very Low first, one level up per unanswered try; `rtc sync` / `ctl xch`)\n"
                             : (g_mode != MODE_DMR ? "  REFUSED — time sync needs DMR mode\n" : "  FAILED (no seed)\n"));
    } else if (streq(s, "auto")) {
        /* the same setting as the menu's Auto Sync — through the menu's setter, so the shadow, the
         * persistence and the live value cannot disagree (R-U1). Minutes, decimal: 0 5 10 30 60. */
        static const uint16_t MIN[TS_AUTO_N] = { 0u, 5u, 10u, 30u, 60u };
        uint32_t m = argc > 3 ? parse_dec(argv[3], 0xFFFFFFFFu) : 0xFFFFFFFFu; unsigned k;
        for (k = 0; k < TS_AUTO_N; k++) if (m == MIN[k]) break;
        if (k == TS_AUTO_N) { puts_("usage: rtc sync auto 0|5|10|30|60   (minutes; 0 = off)\n"); return; }
        puts_(menu_set(SET_AUTO_SYNC, k) ? "auto sync set (applies on the next idle tick)\n"
                                          : "auto sync REFUSED by the menu's bounds\n");
    } else if (streq(s, "on") || streq(s, "off")) {
        /* the same setting as the menu's Time Sync, through the menu's setter like `auto` above (R-U1): queued and saved
         * like any setting. A bench run's hold is the separate RAM-only `pause`, which is never saved. */
        int on = streq(s, "on");
        puts_(menu_set(SET_TIME_SYNC, on ? 1u : 0u)
              ? (on ? "time sync ON (the menu's Time Sync: applies on the next idle tick, saved)\n"
                    : "time sync OFF (the menu's Time Sync: applies on the next idle tick, saved)\n")
              : "time sync REFUSED by the menu's bounds\n");
    } else if (streq(s, "pause"))  { g_ts_paused = 1u; puts_("time sync PAUSED (RAM only, never saved; `rtc sync resume`)\n"); }
    else if (streq(s, "resume")) { g_ts_paused = 0u; puts_("time sync RESUMED\n"); }
    else {
        { char st[16]; ts_menu_status(st);                 /* the same line the menu's `Time` row shows */
          puts_("time: "); puts_(st); puts_("   rank="); putdec(tsw_rank());
          puts_(bp_is_master() ? "  (the net's time authority: the plan master)"
                               : "  (follows the plan master's chain)");
          puts_("\n"); }
        { static const char *const AN[TS_AUTO_N] = { "off", "5 min", "10 min", "30 min", "60 min" };
          puts_("  auto sync: "); puts_(AN[g_ts_auto < TS_AUTO_N ? g_ts_auto : TS_AUTO_DEFAULT]);
          puts_("   background sent="); putdec(g_ts_bg_sent);
          if (g_ts_bg_sent) { puts_(" (first at "); putdec(g_ts_bg_first_ms); puts_(" ms)"); }
          if (bp_is_master()) puts_("   (the master never asks)");
          else if (!g_ts_bg_armed) puts_("   next: none scheduled");
          else { int32_t d = (int32_t)(g_ts_bg_due - xch_now());
                 puts_("   next in "); putdec((uint32_t)(d > 0 ? d : 0) / 1000u); puts_(" s (waits for a quiet channel)"); }
          puts_("\n"); }
        puts_("time sync: "); puts_(g_ts_on ? "on" : "off");
        if (g_ts_paused) puts_(" (PAUSED by a bench run: RAM only, `rtc sync resume`)");
        puts_("  stratum="); putdec(g_ts.stratum);
        puts_(" agree=");    putdec(g_ts.agree);
        puts_("\n  reqs=");  putdec((int)g_ts_reqs);
        puts_(" resps=");    putdec((int)g_ts_resps);
        puts_(" served=");   putdec((int)g_ts_served);
        puts_(" quieted=");  putdec(g_ts_quieted);     /* own replies dropped: a better one to the same ask was heard */
        puts_(" noauth=");   putdec(g_ts_noauth);      /* asks not answered: no time authority, net of more than two */
        puts_(" bad=");      putdec((int)g_ts_badresp);
        puts_(" txfail=");   putdec((int)g_ts_txfail);
        puts_(" retries=");  putdec(g_ts_retries);     /* re-asks one level up */
        puts_(" noreply=");  putdec(g_ts_noreply);     /* gave up after Turbo */
        puts_(" joined=");   putdec(g_ts_fg_joined);   /* foreground asks that joined an exchange in flight */
        puts_(" giveups=");  putdec(g_ts_giveups);     /* consecutive — sets the no-reply backoff */
        if (g_ts_last_valid) {                           /* the last estimate, both ways */
            puts_("\n  last: off="); if (g_ts_last_off < 0) { putc_('-'); putdec((uint32_t)-g_ts_last_off); } else putdec((uint32_t)g_ts_last_off);
            puts_("ms (cristian ");
            if (g_ts_last_off_cristian < 0) { putc_('-'); putdec((uint32_t)-g_ts_last_off_cristian); } else putdec((uint32_t)g_ts_last_off_cristian);
            puts_("ms) rtt="); putdec(g_ts_last_rtt); puts_("ms hold="); putdec(g_ts_last_hold); puts_("ms");
            /* the airings the round trip is judged against, and how far it exceeded them (>0 = REJ rtt) */
            puts_(" air req/resp="); putdec(g_ts_last_air_req); puts_("/"); putdec(g_ts_last_air_resp);
            puts_("ms excess="); if (g_ts_last_excess < 0) { putc_('-'); putdec((uint32_t)-g_ts_last_excess); } else putdec((uint32_t)g_ts_last_excess);
            puts_("ms");
            /* who answered, at what rank, and what the net rules made of it */
            puts_("\n  from idx="); putdec(g_ts_last_peer); puts_(" rank="); putdec(g_ts_last_rank);
            puts_((g_ts_last_flags & AESFH_TSF_MASTER) ? " MASTER" : "");
            puts_((g_ts_last_flags & AESFH_TSF_GPS) ? " GPS" : "");
            puts_(" -> "); puts_(g_ts_last_action < (uint8_t)TS__N ? tsw_action_name((ts_action)g_ts_last_action) : "-");
            /* how old this is, and how many asks since went unanswered (it is not refreshed by a lost reply) */
            puts_("\n  last is "); putdec((xch_now() - g_ts_last_at_ms) / 1000u); puts_(" s old; asks since=");
            putdec(tsw_last_asks_since()); puts_(" re-asks since="); putdec(g_ts_retries - g_ts_last_at_retries);
            if (tsw_last_asks_since()) puts_("  Warning: a later ask got NO reply — this estimate is stale");
            if (g_tsst_ask.valid && g_tsst_ask.nb) {   /* where the asker's round trip went (ms, monotonic) */
                puts_("\n  stages-ask: req-air="); putdec(g_tsst_ask.air);
                puts_(" key->reply1st="); putdec(g_tsst_ask.bfirst - g_tsst_ask.key);
                puts_(" reply-span="); putdec(g_tsst_ask.blast - g_tsst_ask.bfirst); puts_(" n="); putdec(g_tsst_ask.nb);
                puts_(" last->T3="); putdec(g_tsst_ask.done - g_tsst_ask.blast);
                puts_(" pump-gap="); putdec(g_tsst_ask.pgap);
                puts_(" gap-tk="); putdec(g_tsst_ask.ptk[0]); putc_('/'); putdec(g_tsst_ask.ptk[1]); putc_('/'); putdec(g_tsst_ask.ptk[2]);
                puts_(" con-top="); puts_(g_tsst_ask.csec ? g_tsst_ask.csec : "-"); putc_(':'); putdec(g_tsst_ask.ctk);
                puts_(" con-buswait="); putdec(g_tsst_ask.bw); putc_('@'); puts_base(g_tsst_ask.bwho ? g_tsst_ask.bwho : "-"); putc_(':'); putdec(g_tsst_ask.bline);
                if (g_tsst_ask.bw) { puts_(" from-key="); putdec(g_tsst_ask.bat - g_tsst_ask.key);
                                     puts_(" cmd='"); puts_(g_tsst_ask.bcmd); putc_('\''); }
                puts_(" rtt-tk="); putdec(g_tsst_ask.done - g_tsst_ask.key);
            }
        } else puts_("\n  last: none (no reply since boot)");
        if (g_tsst_srv.valid && g_tsst_srv.nb) {   /* the last request this radio answered (ms, monotonic) */
            puts_("\n  stages-srv: req-span="); putdec(g_tsst_srv.blast - g_tsst_srv.bfirst); puts_(" n="); putdec(g_tsst_srv.nb);
            puts_(" last->T1="); putdec(g_tsst_srv.done - g_tsst_srv.blast);
            puts_(" pump-gap="); putdec(g_tsst_srv.pgap);
                puts_(" gap-tk="); putdec(g_tsst_srv.ptk[0]); putc_('/'); putdec(g_tsst_srv.ptk[1]); putc_('/'); putdec(g_tsst_srv.ptk[2]);
                puts_(" con-top="); puts_(g_tsst_srv.csec ? g_tsst_srv.csec : "-"); putc_(':'); putdec(g_tsst_srv.ctk);
                puts_(" con-buswait="); putdec(g_tsst_srv.bw); putc_('@'); puts_base(g_tsst_srv.bwho ? g_tsst_srv.bwho : "-"); putc_(':'); putdec(g_tsst_srv.bline);
            puts_(" T1->T2="); if (g_tsst_srv.key) putdec(g_tsst_srv.key - g_tsst_srv.done); else puts_("-");
            puts_(" reply-air="); putdec(g_tsst_srv.air);
        }
        puts_("\n  applied="); putdec((int)g_ts_applied);
        puts_(" UNAPPLIED(no fine rtc)="); putdec((int)g_ts_subsec);
        puts_(" coarse-set="); putdec((int)g_ts_coarse);
        puts_(" coarse-failed="); putdec((int)g_ts_coarse_failed);             /* the RTC refused the set */
        if (g_ts_coarse_off_s) { puts_(" (last beyond-bound offset "); if (g_ts_coarse_off_s < 0) putc_('-');
                                 putdec((int)((g_ts_coarse_off_s < 0 ? -g_ts_coarse_off_s : g_ts_coarse_off_s) / 86400)); puts_(" days)"); }
        puts_(" oow-served="); putdec((int)g_ts_oow_served); puts_(" oow-held="); putdec((int)g_ts_oow_ratelim);
        puts_(" oow-replay="); putdec((int)g_ts_oow_replay);
        puts_(" trimmed="); putdec((int)g_ts_trimmed);                       /* small remainders applied at once */
        /* how T1/T3 were stamped: at the header burst's arrival, or (no usable trace) at delivery */
        puts_("\n  arrival stamps: burst="); putdec(g_ts_anch_burst); puts_(" delivery-fallback="); putdec(g_ts_anch_fallback);
        puts_("\n  decisions:");
        for (unsigned i = 0; i < (unsigned)TS__N; i++) {
            if (!g_ts.n[i]) continue;
            puts_(" "); puts_(tsw_action_name((ts_action)i)); puts_("="); putdec((int)g_ts.n[i]);
        }
        /* Report the actual resolution, read live: a radio whose fine clock is unavailable really is capped at a
         * second, and says so. */
        { uint32_t s_; uint16_t ms_;
          if (rtc_fine(&s_, &ms_))
              puts_("\n  resolution: SUB-SECOND (RTC_DIV live) — corrections apply to the millisecond\n");
          else
              puts_("\n  \xe2\x9a\xa0 NO FINE CLOCK on this radio (`rtc` says psc=0 / WHOLE SECONDS ONLY):\n"
                    "     corrections under 1 s cannot be applied and are counted UNAPPLIED above.\n"); }
        puts_("  usage: rtc sync | rtc sync req | rtc sync on|off (the menu's Time Sync, saved) | rtc sync pause|resume (RAM only)\n"
              "         | rtc sync auto 0|5|10|30|60   (req KEYS THE PA)\n");
    }
}

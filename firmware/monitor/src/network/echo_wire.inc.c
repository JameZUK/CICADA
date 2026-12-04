/* echo_wire.inc.c — Radio Check, talk and hear yourself: ECHO_REQ -> ECHO_RPT + the echo (a voice over) ==============
 *
 * A range test. From the Radio Check screen the talker keys an ordinary call; after the talker releases PTT the radio
 * sends a request that asks the other radios to record that call and play it back if the channel is clear, or to replay
 * what they kept. Every radio in range answers, in turn; answering is on by default; the echo goes out at the answering
 * radio's own channel power.
 *
 * ── What happens (A asks, B answers)
 *   A talks — an ordinary call. Every radio keeps the start of the last call it received (echo_rec.h: 5.1 s, in the ring).
 *   A sends ECHO_REQ (authenticated, a fresh nonce; "my last over", or "replay what you kept").
 *   B decides (echo_decide) and, in its turn, sends ECHO_RPT — what it will do, how many sub-frames of A's voice it holds,
 *     how strong A was — twice (ECHO_RPT_COPIES), and then, if the answer was OK, keys one over whose speech is the
 *     recording.
 *   A notes each report (the first copy that authenticates; the second is a duplicate row and is dropped), and scores each
 *     echo by how much of it arrived (its own recording of it), matched to the radio that talked.
 *
 * ── Why every report is sent twice
 *   A report is one control message, and one damaged data block loses all of it. On a weak hopping channel about 1 control
 *   message in 25-50 arrives corrupted while the echo that follows is still heard, so a single report was lost about one
 *   exchange in five and the asker said "no reply" for a radio that had just played it back. A second copy
 *   ECHO_RPT_GAP_MS later costs ~1.3 s of the turn. There is no ACK (nothing tells B the first arrived), and the copies
 *   need not be byte-identical: each is built at send time with its own sequence number, so the asker's replay check
 *   passes it and its row check drops it. A refusal is sent twice as well (the asker should learn "replies off" as surely
 *   as "OK"). When both copies are lost but the echo is heard, the asker gives that radio a row of its own —
 *   ECHO_ROW_NORPT, "no report" — instead of "no reply": it played the asker back; there is no report to score it against.
 *
 * ── Shape (ping_wire.inc.c's) — every transmission here is somebody else's keyer
 *   echo_request()  the one implementation of asking; the console (`ctl echo go|replay`) and the Radio Check screen call it
 *                   (R-U1). It validates and requests the ECHO_REQ job (ctl_xch). It keys nothing itself.
 *   echo_rx_ctl()   from ctlm_deliver() after authentication, on the console thread. It never transmits: a request only
 *                   queues the report job (at this radio's turn, after the asker's end of call).
 *   echo_service()  console-thread idle tick. It keys nothing either: when the report has gone and the channel is clear it
 *                   schedules a press (panel.inc.c g_ptt_sim_* — the reader every PTT consumer uses), so the echo is keyed
 *                   by the front-panel path itself: the busy hold, the PA interlock, the channel's power, its encryption
 *                   and its hopping are the user's own, not a second transmit path (P1).
 *
 * ── What keeps an echo off the air (each a counted, reported outcome — the requester is told which)
 *   · Range Test Replies off            -> report OFF, no key
 *   · this radio's user is keying       -> report BUSY, no key      · asked again within ECHO_GAP_MS of an echo -> BUSY
 *   · no recording of the asker's over  -> report NOVOICE (the request got through; the voice did not)
 *   · nothing kept to replay            -> report NOSTORE
 *   · already answering a request       -> the new one is dropped (no report: this radio is about to key)
 *   · the channel is in use             -> the echo waits (echo_service asks ptt_chan_busy, the busy hold's own evidence), and
 *                                          a press that still meets a busy channel at the key is taken back silently
 *                                          (echo_press_back, from the busy hold) — forced: Keys & PTT > Busy Hold off does not
 *                                          let an echo key over traffic. Given up after ECHO_CLEAR_MAX_MS.
 *   · not DMR, the PTT poll off, a lockout -> no press is scheduled
 *
 * ── Turns. Several radios answer one request. Each waits (its rank among the present roster radios other than the asker,
 *   by net index) x ECHO_SLOT_MS before its report; its echo follows its report. Radios whose rosters agree get distinct
 *   slots; where they do not, the forced busy hold is what keeps one echo from keying over another. The asker waits for
 *   every present radio's turn; it keeps a row for the first ECHO_MAX_ROW reports (radiocheck.h).
 *
 * ── Who is asked. The request's target is one byte: a net index 0..254, or AESFH_ECHO_ALL (255) = every radio, each in
 *   its turn. A WIRE-FIELD LIMIT, kept rather than widened under a new message version: a radio is addressed alone by
 *   index only up to 254; a member with a higher index (a net that has handed out more than 255 indices under its key)
 *   answers a request to all, never one addressed to the low byte of its index.
 *
 * ── Clocks. Exchange timers are xch_now() (ping_wire's rule); the recording's are k_ticks (the receive service stamps it). */
#define MON_UNIT_ECHOWIRE 1
#ifndef MON_UNIT_PINGWIRE
#error "echo_wire.inc.c must be included AFTER ping_wire.inc.c (png_rel8, png_name, the xch engine)"
#endif

#define ECHO_SLOT_MS      11000u   /* one answering radio's turn: two report copies ~1.5 s each + the gap 0.6 + lead 0.6 +
                                    * key ~0.35 + echo <= 5.12 s + un-key ~0.25 = ~9.9 s, + guard. A report that still meets
                                    * the last echo waits (the keyer's stand-off). */
#define ECHO_RPT_COPIES       2u   /* every report airs this many times (xch tries); the echo is keyed after the last         */
#define ECHO_RPT_GAP_MS     600u   /* quiet between the copies: the asker is back in receive ~275 ms after this radio's last
                                    * frame (the figure ECHO_RPT_LEAD_MS rests on) */
#define ECHO_FRESH_MS     15000u   /* "my last over": its last sub-frame arrived no longer ago than this when asked       */
#define ECHO_GAP_MS        2000u   /* a request this soon after an echo ends is answered BUSY (stops a looping asker). Must
                                    * stay short: the asker's screen says DONE ~2 s after the echo and a request takes ~1.5 s
                                    * to air, so a person pressing Replay at DONE arrives ~4.5 s after the echo. 2 s no person
                                    * can beat (the request's own airtime nearly fills it); a machine asking back to back
                                    * still is. */
#define ECHO_RPT_LEAD_MS    600u   /* report aired -> echo keyed: the asker is back in receive ~275 ms after the last frame */
#define ECHO_CLEAR_MAX_MS 20000u   /* an echo the channel never cleared for is given up                                    */
#define ECHO_KEY_PAD_MS    1500u   /* the press outlasts the recording by this (press -> RF latency); the relay releases it
                                    * the moment the recording has played, so this only bounds a press that never keyed   */
#define ECHO_HOLD_RETRY_MS  300u   /* a press taken back at a busy channel: look again after this                          */
#define ECHO_CLOSE_PAD_MS  4000u   /* the asker's wait beyond the turns it expects                                         */

enum { ECHO_B_IDLE = 0, ECHO_B_RPT, ECHO_B_WAIT, ECHO_B_PRESS };

/* ---- the answering side (B) ---- */
static uint8_t  g_echo_b, g_echo_b_st, g_echo_b_frames, g_echo_b_aired, g_echo_b_okn;   /* copies aired / aired OK */
static int8_t   g_echo_b_rssi;
static uint32_t g_echo_b_nonce, g_echo_b_due, g_echo_b_giveup, g_echo_b_t;
static uint32_t g_echo_end_tk;          /* xch_now() the last echo ended; with g_echo_end_have */
static uint8_t  g_echo_end_have;
static uint8_t  g_echo_kept;            /* an echo has been played from recording g_echo_kept_seq: what Replay plays again */
static uint16_t g_echo_kept_seq;
static uint32_t g_echo_rec_id;          /* the recorded call's talker (DMR ID) once its LC named one; with g_echo_rec_id_seq */
static uint16_t g_echo_rec_id_seq;
static uint8_t  g_echo_replies = 1u;                 /* Range Test Replies (the setting; default On)              */
static uint8_t  g_echo_replies_ovr = BFH_OVR_NONE;   /* `ctl echo replies on|off|default`, RAM only; NONE = the setting */
/* ---- the asking side (A): the record (rows, state, what was asked) is radiocheck.h's — the screen reads it ---- */
static uint32_t g_echo_nonce, g_echo_deadline;
static uint8_t  g_echo_target;
static uint32_t g_echo_req_tk;          /* k_ticks the request aired: a recording before it is not an echo of it */
static uint16_t g_echo_rec_used;        /* the recording (g_echo_rec_seq) already scored or set aside: each counts once */
/* ---- since boot: report DELTAS (R-M1) ---- */
static uint32_t g_echo_reqs, g_echo_reqs_tx, g_echo_reqs_rx, g_echo_rpts_tx, g_echo_rpts_ok, g_echo_played, g_echo_unkeyed,
                g_echo_bad, g_echo_late, g_echo_txfail, g_echo_dropped, g_echo_gaveup, g_echo_heldback, g_echo_notme;

static int ptt_chan_busy(void);   /* main.c (after every unit): the busy hold's own evidence that the channel is in use */

static int echo_replies_on(void) { return bfh_flag_of(g_echo_replies, g_echo_replies_ovr); }
/* The level a request and a report go out at: the channel's own voice level — an explicit level, so the data-burst ramp
 * policy does not move it. */
static uint8_t echo_level(void) { return (uint8_t)(g_pttp_pl > PWR_TURBO ? PWR_TURBO : g_pttp_pl); }

/* This radio's turn among the radios that will answer `requester`: the present roster radios other than it, in net-index
 * order. */
static unsigned echo_rank(uint16_t requester)
{
    unsigned r = 0;
    if (!g_pb_ready) return 0u;
    for (uint16_t i = 0; i < g_pb.n; i++) {
        const aesfh_pb_entry *e = &g_pb.e[i];
#ifndef ECHO_FAULT_RANK_COUNTS_ASKER   /* R-C3: the asker takes a turn it will never use -> pingtshost FAILS */
        if (e->idx == requester) continue;
#endif
        if (e->present && e->idx < g_my_idx) r++;
    }
    return r;
}

/* What this radio will do with a request (AESFH_ECHO_ST_*). Pure of side effects: it reads state, schedules nothing. */
static uint8_t echo_decide(uint8_t flags, uint16_t requester, uint32_t now)
{
#ifndef ECHO_FAULT_ANSWERS_WHEN_OFF    /* R-C3: Range Test Replies off still echoes -> pingtshost FAILS */
    if (!echo_replies_on()) return AESFH_ECHO_ST_OFF;
#endif
#ifndef ECHO_FAULT_KEYS_OVER_OPERATOR  /* R-C3 */
    if (g_ptt_down || g_tx_active) return AESFH_ECHO_ST_BUSY;
#endif
#ifndef ECHO_FAULT_NO_GAP              /* R-C3 */
    if (g_echo_end_have && (uint32_t)(now - g_echo_end_tk) < ECHO_GAP_MS) return AESFH_ECHO_ST_BUSY;
#endif
    if (flags & AESFH_ECHO_F_REPLAY)
        return (g_echo_rec_n && g_echo_kept && g_echo_kept_seq == g_echo_rec_seq) ? AESFH_ECHO_ST_OK : AESFH_ECHO_ST_NOSTORE;
#ifndef ECHO_FAULT_STALE_RECORDING     /* R-C3: an hour-old call is echoed as "your last over" -> pingtshost FAILS */
    if (!g_echo_rec_n || (uint32_t)(k_ticks - g_echo_rec_last) > ECHO_FRESH_MS) return AESFH_ECHO_ST_NOVOICE;
#else
    if (!g_echo_rec_n) return AESFH_ECHO_ST_NOVOICE;
#endif
#ifndef ECHO_FAULT_ANYONES_VOICE       /* R-C3: another radio's over is echoed to the asker as its own -> pingtshost FAILS */
    { const aesfh_pb_entry *e = g_pb_ready ? aesfh_pb_find(&g_pb, requester) : 0;
      const uint32_t talker = (g_echo_rec_id_seq == g_echo_rec_seq) ? g_echo_rec_id : 0u;
      if (talker && e && e->dmr_id && e->dmr_id != talker) return AESFH_ECHO_ST_NOVOICE; }
#else
    (void)requester;
#endif
    return AESFH_ECHO_ST_OK;
}

/* The report — built at send time; echoes the request's nonce. */
static unsigned echo_build_rpt(uint8_t *m, uint8_t level, uint16_t try_n)
{
    (void)level; (void)try_n;
    return (unsigned)aesfh_echo_rpt(m, ckey(), g_my_idx, ctl_next_seq(), ctrl_epoch(), g_echo_b_nonce, g_echo_b_st,
                                    g_echo_b_frames, g_echo_b_rssi);
}
static uint32_t echo_rpt_gap(void) { return ECHO_RPT_GAP_MS; }
/* Called after each copy. The answer moves on only after the last one (or once the engine has closed the job outside DMR):
 * an echo scheduled after the first would key into the second copy's slot. */
static void echo_rpt_sent(int ok, uint32_t air_ms, uint8_t level)
{
    (void)air_ms; (void)level;
    if (g_echo_b != ECHO_B_RPT) return;
    if (ok) { g_echo_rpts_tx++; g_echo_b_okn++; }
#ifndef ECHO_FAULT_ECHO_AFTER_FIRST_COPY   /* R-C3: the echo is scheduled after copy 1, into copy 2's slot -> pingtshost FAILS */
    if (++g_echo_b_aired < ECHO_RPT_COPIES && g_mode == MODE_DMR) return;   /* the next copy follows, ECHO_RPT_GAP_MS on */
#endif
    if (!g_echo_b_okn) { g_echo_txfail++; g_echo_b = ECHO_B_IDLE; return; }
#ifndef ECHO_FAULT_ECHOES_A_REFUSAL    /* R-C3: a report that said no is followed by a key -> pingtshost FAILS */
    if (g_echo_b_st != AESFH_ECHO_ST_OK) { g_echo_b = ECHO_B_IDLE; return; }
#endif
    g_echo_b_due    = xch_now() + ECHO_RPT_LEAD_MS;
    g_echo_b_giveup = g_echo_b_due + ECHO_CLEAR_MAX_MS;
    g_echo_b        = ECHO_B_WAIT;
}

/* The request — one airing at the channel's level. */
static unsigned echo_build_req(uint8_t *m, uint8_t level, uint16_t try_n)
{
    (void)level; (void)try_n;
    if (g_echo_state != ECHO_ST_WAITING) return 0u;
    return (unsigned)aesfh_echo_req(m, ckey(), g_my_idx, ctl_next_seq(), ctrl_epoch(), g_echo_nonce, g_echo_flags,
                                    g_echo_target);
}
static void echo_req_sent(int ok, uint32_t air_ms, uint8_t level)
{
    (void)air_ms; (void)level;
    if (g_echo_state != ECHO_ST_WAITING) return;
    if (!ok) { g_echo_txfail++; g_echo_state = ECHO_ST_FAILED; ui_notify(UI_WARN, "Range test: TX refused"); return; }
    g_echo_reqs_tx++; g_echo_req_tk = k_ticks;
    g_echo_deadline = xch_now() + (uint32_t)g_echo_expect * ECHO_SLOT_MS + ECHO_CLOSE_PAD_MS;
}

/* Ask for an echo: flags = AESFH_ECHO_F_LAST (my last over) or AESFH_ECHO_F_REPLAY (what you kept); target = a net index, or
 * AESFH_ECHO_ALL (every radio, each in its turn). Returns 0 (and says why on screen) if it cannot run.
 * Warning: keys the PA — once here (the request, an xch job), and on each answering radio twice (its report, its echo). */
static int echo_request(uint8_t flags, uint8_t target)
{
    xch_spec s; unsigned i; uint8_t *p = (uint8_t *)&s;
    if (!ctlm_seed_present()) { g_echo_state = ECHO_ST_FAILED; ui_notify(UI_WARN, "Range test: not paired"); return 0; }
#ifndef ECHO_FAULT_QUEUES_OUTSIDE_DMR  /* R-C3 */
    if (g_mode != MODE_DMR) { g_echo_state = ECHO_ST_FAILED; ui_notify(UI_WARN, "Range test: DMR only"); return 0; }
#endif
    if (g_echo_state == ECHO_ST_WAITING || xch_busy(XCH_ECHO_REQ)) { ui_notify(UI_WARN, "Range test: busy"); return 0; }
    g_echo_nrow = 0; g_echo_flags = flags; g_echo_target = target;
    g_echo_rec_used = g_echo_rec_seq; g_echo_req_tk = k_ticks;   /* the call before the request is not an echo of it */
    /* how much of the over they could have held: its voice sub-frames (3 a relayed burst), capped at the ring's 5.1 s.
     * A replay follows no over: the figure of the test it replays stands. The last thing this radio keyed before a replay
     * is a control burst (relayed = 0), so recomputing it would make every replay read "heard 0 %". */
#ifndef ECHO_FAULT_REPLAY_RESETS_SENT  /* R-C3: a replay recomputes it from the last key -> pingtshost FAILS */
    if (!(flags & AESFH_ECHO_F_REPLAY))
#endif
    { const uint32_t sf = g_txlast_relayed * 3u; g_echo_sent_sf = (uint16_t)(sf > RXCAP_SF ? RXCAP_SF : sf); }
    g_echo_nonce = gen_tx_nonce();
    /* every present radio's turn is waited for (the deadline), not only as many as there are rows */
    { unsigned n = (target == AESFH_ECHO_ALL) ? pb_present() : 1u;
      g_echo_expect = (uint8_t)(n ? (n < 255u ? n : 255u) : 1u); }
    g_echo_deadline = xch_now() + 60000u;             /* until the request has aired (echo_req_sent sets the real one) */
    g_echo_state = ECHO_ST_WAITING;
    for (i = 0; i < sizeof s; i++) p[i] = 0;
    s.build = echo_build_req; s.sent = echo_req_sent;
    s.dst = g_dmr_tg; s.group = 1u; s.pwr = echo_level(); s.tries = 1u;
    xch_request(XCH_ECHO_REQ, &s);
    g_echo_reqs++;
    return 1;
}

/* Give up a range test this radio asked for (the screen's Stop): an unsent request is cancelled, later reports are late. The
 * radios that already heard the request still answer — nothing here can call that back. */
static void echo_stop(void)
{
    if (g_echo_state != ECHO_ST_WAITING) return;
    xch_cancel(XCH_ECHO_REQ); g_echo_state = ECHO_ST_DONE;
}

/* Dispatched from ctlm_deliver() once authenticated. Returns 1 if the type was ours. Never transmits. */
static int echo_rx_ctl(uint8_t type, uint16_t from_idx, const uint8_t *msg, unsigned mlen)
{
    (void)from_idx;   /* the sender is re-derived from the authenticated pseudonym, as the PING's is */
    if (type != AESFH_CT_ECHO_REQ && type != AESFH_CT_ECHO_RPT) return 0;

    if (type == AESFH_CT_ECHO_REQ) {
        uint32_t nonce = 0; uint8_t flags = 0, target = 0; int peer; xch_spec s; unsigned i; uint8_t *p = (uint8_t *)&s;
        peer = aesfh_echo_req_check(msg, mlen, ckey(), AESFH_REG_IDX_END, ctrl_epoch(), 1, &nonce, &flags, &target, 0);
        if (peer < 0) { g_echo_bad++; return 1; }
        g_echo_reqs_rx++;
#ifndef ECHO_FAULT_ANSWERS_FOR_OTHERS  /* R-C3: a request addressed to one radio is answered by all -> pingtshost FAILS */
#ifndef ECHO_FAULT_TARGET_LOW_BYTE     /* R-C3: index 256 answers a request for radio 0 -> pingtshost FAILS */
        if (target != AESFH_ECHO_ALL && (g_my_idx >= AESFH_ECHO_ALL || target != g_my_idx)) { g_echo_notme++; return 1; }
#else
        if (target != AESFH_ECHO_ALL && target != (uint8_t)g_my_idx) { g_echo_notme++; return 1; }
#endif
#endif
#ifndef ECHO_FAULT_SECOND_REQUEST_REPLACES   /* R-C3 */
        if (g_echo_b != ECHO_B_IDLE) { g_echo_dropped++; return 1; }   /* already answering one: about to key, or keying */
#endif
        g_echo_b_nonce  = nonce;
        g_echo_b_rssi   = png_rel8(g_ctlm_rssi);                     /* the request's own in-slot signal */
        g_echo_b_st     = echo_decide(flags, (uint16_t)peer, xch_now());
        g_echo_b_frames = (g_echo_b_st == AESFH_ECHO_ST_OK) ? echo_rec_voiced() : 0u;
        g_echo_b_t      = xch_now();
        g_echo_b_aired  = g_echo_b_okn = 0u;
        for (i = 0; i < sizeof s; i++) p[i] = 0;
        s.build = echo_build_rpt; s.sent = echo_rpt_sent; s.gap = echo_rpt_gap;
#ifndef ECHO_FAULT_ONE_REPORT_COPY     /* R-C3: the report airs once again -> pingtshost FAILS */
        s.tries = ECHO_RPT_COPIES;
#else
        s.tries = 1u;
#endif
        s.dst = g_dmr_tg; s.group = 1u; s.pwr = echo_level();
        s.delay_ms = (target == AESFH_ECHO_ALL ? (uint32_t)echo_rank((uint16_t)peer) : 0u) * ECHO_SLOT_MS;   /* my turn */
        s.after_eoc = 1u; s.eoc_have = 1u; s.eoc_base = ctlb_msg_eoc0d();   /* after the asker's end of call */
        g_echo_b = ECHO_B_RPT;
        xch_request(XCH_ECHO_RPT, &s);
        if (g_echo_b_st == AESFH_ECHO_ST_OK) {             /* this radio is about to key by itself: say why, and for whom */
            char b[UI_MSG_MAX + 1], nm[PNG_NAME + 1u], *q = b; const char *t = "Range test: ";
            png_name(nm, (uint16_t)peer);
            while (*t) *q++ = *t++;
            for (t = nm; *t && q < b + UI_MSG_MAX; ) *q++ = *t++;
            *q = 0; ui_notify(UI_INFO, b);
        }
        return 1;
    }

    /* ECHO_RPT */
    { uint8_t st = 0, fr = 0; int8_t they = 0; int peer;
      if (g_echo_state != ECHO_ST_WAITING) { g_echo_late++; return 1; }        /* unsolicited, or after the close */
      peer = aesfh_echo_rpt_check(msg, mlen, ckey(), AESFH_REG_IDX_END, ctrl_epoch(), 1, g_echo_nonce, &st, &fr, &they, 0);
      if (peer < 0) { g_echo_bad++; return 1; }          /* bad MAC, another request's nonce, unknown sender, bad status */
      g_echo_rpts_ok++;
      for (unsigned i = 0; i < g_echo_nrow; i++) if (g_echo_row[i].idx == (uint16_t)peer) return 1;
      if (g_echo_nrow >= ECHO_MAX_ROW) return 1;
      { echo_row_t *r = &g_echo_row[g_echo_nrow];
        r->idx = (uint16_t)peer; r->status = st; r->frames = fr; r->they = they; r->we = png_rel8(g_ctlm_rssi);
        r->back = 0u; r->echoed = 0u; r->rpt_tk = k_ticks;
        png_name(r->name, (uint16_t)peer);
        g_echo_nrow++; }
      return 1; }
}

/* The echo's over has ended (or its press never keyed): close this radio's answer. */
static void echo_over_end(void)
{
    g_echo_tx = 0u;
    if (g_echo_tx_sf) { g_echo_played++; g_echo_kept = 1u; g_echo_kept_seq = g_echo_rec_seq; }
    else g_echo_unkeyed++;
    g_echo_end_tk = xch_now(); g_echo_end_have = 1u;
    g_echo_b = ECHO_B_IDLE;
}
/* From the busy hold (main.c ptt_busy_gate): the echo's press met a busy channel at the key. Taken back with no tone and no
 * notice — nobody at this radio pressed anything — and tried again when the channel clears. */
static void echo_press_back(void)
{
    g_ptt_sim_n = 0u; g_echo_tx = 0u; g_echo_heldback++;
    g_echo_b_due = xch_now() + ECHO_HOLD_RETRY_MS; g_echo_b = ECHO_B_WAIT;
}

/* Console-thread idle tick. Keys nothing: it names the recording's talker, schedules / closes this radio's echo press, and
 * scores and closes a range test this radio asked for. */
static void echo_service(void)
{
    const uint32_t now = xch_now();
    /* the recording's talker, while its call is still arriving (a later LC must not rename an older recording) */
    if (g_echo_rec_n && g_echo_rec_id_seq != g_echo_rec_seq && (uint32_t)(k_ticks - g_echo_rec_last) < ECHO_REC_GAP_MS) {
        const uint32_t c = g_pb_caller, cm = g_pb_caller_ms;
        if (c && (int32_t)(cm - (g_echo_rec_m0 - PB_CALLER_LEAD_MS)) >= 0) { g_echo_rec_id = c; g_echo_rec_id_seq = g_echo_rec_seq; }
    }

    if (g_echo_b == ECHO_B_RPT) {                         /* a report job that was dropped (no end of call, not DMR) never calls back */
        if (!xch_busy(XCH_ECHO_RPT) && (uint32_t)(now - g_echo_b_t) > XCH_EOC_MAX_MS + 2000u) { g_echo_gaveup++; g_echo_b = ECHO_B_IDLE; }
    } else if (g_echo_b == ECHO_B_WAIT) {
        if ((int32_t)(now - g_echo_b_giveup) >= 0 || g_mode != MODE_DMR || !g_echo_rec_n) { g_echo_gaveup++; g_echo_b = ECHO_B_IDLE; }
        else if ((int32_t)(now - g_echo_b_due) >= 0 && !g_tx_active && !g_ptt_down && !g_ptt_sim_n && g_ptt_key_tx
                 && !g_ptt_lockout
#ifndef ECHO_FAULT_KEYS_OVER_TRAFFIC   /* R-C3: the echo is scheduled into a call -> pingtshost FAILS */
                 && !ptt_chan_busy()
#endif
                 ) {
            const uint32_t dur = (uint32_t)g_echo_rec_vn * ECHO_SF_MS + ECHO_KEY_PAD_MS;
            echo_tx_arm();                                            /* this key speaks the recording */
            g_ptt_sim_at[0] = g_boot_ms; g_ptt_sim_until[0] = g_boot_ms + dur;
            g_ptt_sim_n = 1u;                                         /* published LAST (panel.inc.c) */
            g_echo_b_t = now; g_echo_b = ECHO_B_PRESS;
        }
    } else if (g_echo_b == ECHO_B_PRESS) {
        if (!g_tx_active && !g_ptt_sim_n) echo_over_end();           /* the over ran inside the PTT poll and has returned */
    }

    if (g_echo_state != ECHO_ST_WAITING) return;
    /* An echo heard: a call recorded here since the request, now ended. It is matched to the radio that talked — the
     * call's own source, g_echo_rec_id, once its LC named one (above): that radio's waiting report row takes it; a talker in
     * the roster with no row at all — both copies of its report lost — gets a row of its own, ECHO_ROW_NORPT ("no report":
     * it played the asker back, there is nothing to score it against); a talker not named, or not in the roster, takes the
     * oldest waiting report (reports and echoes taken to arrive in turn). Each recording counts once. */
    if (g_echo_rec_n && g_echo_rec_used != g_echo_rec_seq && (uint32_t)(k_ticks - g_echo_rec_last) > ECHO_REC_GAP_MS
        && (int32_t)(g_echo_rec_t0 - g_echo_req_tk) >= 0) {
        const uint32_t who = (g_echo_rec_id_seq == g_echo_rec_seq) ? g_echo_rec_id : 0u;
        const aesfh_pb_entry *te = 0;
        echo_row_t *m = 0;
        if (who && g_pb_ready) for (uint16_t i = 0; i < g_pb.n && !te; i++) if (g_pb.e[i].dmr_id == who) te = &g_pb.e[i];
        for (unsigned i = 0; i < g_echo_nrow && !m; i++) {
            echo_row_t *r = &g_echo_row[i];
            if (r->status != AESFH_ECHO_ST_OK || r->echoed || (int32_t)(g_echo_rec_t0 - r->rpt_tk) < 0) continue;
#ifndef ECHO_FAULT_OLDEST_TAKES_ECHO   /* R-C3: another radio's echo scores the oldest waiting report -> pingtshost FAILS */
            if (te && r->idx != te->idx) continue;
#endif
            m = r;
        }
        if (m) { m->back = echo_rec_voiced(); m->echoed = 1u; }
#ifndef ECHO_FAULT_NORPT_UNSEEN        /* R-C3: an echo with no report row is ignored (the screen says "no reply") -> pingtshost FAILS */
        else if (te && g_echo_nrow < ECHO_MAX_ROW) {
            unsigned have = 0;
            for (unsigned i = 0; i < g_echo_nrow; i++) if (g_echo_row[i].idx == te->idx) have = 1u;
            if (!have) {
                echo_row_t *r = &g_echo_row[g_echo_nrow++];
                r->idx = te->idx; r->status = ECHO_ROW_NORPT; r->frames = 0u; r->they = 0; r->we = 0;   /* nothing measured */
                r->back = echo_rec_voiced(); r->echoed = 1u; r->rpt_tk = k_ticks;
                png_name(r->name, te->idx);
            }
        }
#endif
        g_echo_rec_used = g_echo_rec_seq;
    }
    { unsigned done = 0;
      for (unsigned i = 0; i < g_echo_nrow; i++) if (g_echo_row[i].status != AESFH_ECHO_ST_OK || g_echo_row[i].echoed) done++;
      if ((g_echo_nrow >= g_echo_expect && done >= g_echo_nrow) || (int32_t)(now - g_echo_deadline) >= 0)
          g_echo_state = ECHO_ST_DONE; }
}

static const char *echo_st_name(uint8_t st)
{
    static const char *const n[AESFH_ECHO_ST_N + 1u] = { "ok", "novoice", "off", "nostore", "busy", "no-report" };   /* + ECHO_ROW_NORPT */
    return st <= AESFH_ECHO_ST_N ? n[st] : "?";
}

/* `ctl echo` — a subcommand of `ctl`.   ctl echo                  the last range test, this radio's answering state, counters
 *                                       ctl echo go [idx]         ask for an echo of my last over (every radio / one) — keys the PA
 *                                       ctl echo replay [idx]     ask for the kept recording again — keys the PA
 *                                       ctl echo replies on|off|default   this radio answers requests (bench override, RAM) */
static void echo_cmd(int argc, char *argv[])
{
    const char *s = argc > 2 ? argv[2] : "";
    if (streq(s, "go") || streq(s, "replay")) {
        uint8_t target = AESFH_ECHO_ALL;
        if (argc > 3) { uint32_t v = parse_dec(argv[3], MP_DEC_BAD);
                        if (v >= AESFH_ECHO_ALL) { puts_("ctl echo: REFUSED — one radio: index 0..254, decimal\n"); return; }
                        target = (uint8_t)v; }
        puts_("ctl echo: range test — KEYS THE PA (this request; each answering radio then keys its report and its echo)\n");
        puts_(echo_request(streq(s, "go") ? AESFH_ECHO_F_LAST : AESFH_ECHO_F_REPLAY, target)
              ? "  requested (`ctl echo` until DONE)\n" : "  REFUSED (not paired, not DMR, or a range test is already running)\n");
        return;
    }
    if (streq(s, "replies") && argc > 3) {
        if (streq(argv[3], "on")) g_echo_replies_ovr = 1u; else if (streq(argv[3], "off")) g_echo_replies_ovr = 0u;
        else if (streq(argv[3], "default")) g_echo_replies_ovr = BFH_OVR_NONE;
        else { puts_("usage: ctl echo replies on|off|default\n"); return; }
    }
    puts_("range test: ");
    puts_(g_echo_state == ECHO_ST_WAITING ? "WAITING" : g_echo_state == ECHO_ST_DONE ? "DONE"
        : g_echo_state == ECHO_ST_FAILED ? "FAILED" : "never run");
    puts_("  reports="); putdec((uint32_t)g_echo_nrow); puts_(" of="); putdec((uint32_t)g_echo_expect);
    puts_(" asked="); puts_(g_echo_flags & AESFH_ECHO_F_REPLAY ? "replay" : "last"); puts_("\n");
    for (unsigned i = 0; i < g_echo_nrow; i++) {
        const echo_row_t *r = &g_echo_row[i];
        puts_("  idx="); putdec(r->idx); puts_(" name="); puts_(r->name);
        puts_(" status="); puts_(echo_st_name(r->status));
        puts_(" frames="); putdec(r->frames);                 /* voice sub-frames of this radio's over it holds */
        puts_(" echoed="); putdec(r->echoed);
        puts_(" back="); putdec(r->back);                     /* voice sub-frames of its echo that arrived here */
        puts_(" we_rel="); png_putsdb(r->we); puts_(" they_rel="); png_putsdb(r->they);
        puts_("\n");
    }
    puts_("  answering: ");
    puts_(g_echo_b == ECHO_B_RPT ? "report" : g_echo_b == ECHO_B_WAIT ? "waiting-clear" : g_echo_b == ECHO_B_PRESS ? "echo" : "idle");
    puts_(" last-status="); puts_(echo_st_name(g_echo_b_st)); puts_(" last-frames="); putdec(g_echo_b_frames);
    puts_(" replies="); puts_(echo_replies_on() ? "on" : "off");
    if (g_echo_replies_ovr != BFH_OVR_NONE) puts_(" (BENCH OVERRIDE)");   /* benchctl's teardown reads this (_DIAG_OFF) */
    puts_("\n");
    puts_("  recording: n="); putdec(g_echo_rec_n); puts_(" speaks="); putdec(g_echo_rec_vn); puts_(" voiced="); putdec(echo_rec_voiced());
    puts_(" seq="); putdec(g_echo_rec_seq);
    puts_(" age_ms="); putdec(g_echo_rec_n ? (uint32_t)(k_ticks - g_echo_rec_last) : 0u);
    puts_(" talker="); putdec(g_echo_rec_id_seq == g_echo_rec_seq ? g_echo_rec_id : 0u);
    puts_(" kept="); putdec((uint32_t)(g_echo_kept && g_echo_kept_seq == g_echo_rec_seq));
    puts_(" tx-sf="); putdec(g_echo_tx_sf); puts_("\n");
    puts_("  reqs="); putdec(g_echo_reqs); puts_(" reqs_tx="); putdec(g_echo_reqs_tx); puts_(" reqs_rx="); putdec(g_echo_reqs_rx);
    puts_(" reports_tx="); putdec(g_echo_rpts_tx); puts_(" reports_ok="); putdec(g_echo_rpts_ok);
    puts_(" echoes="); putdec(g_echo_played); puts_(" unkeyed="); putdec(g_echo_unkeyed);
    puts_(" bad="); putdec(g_echo_bad); puts_(" late="); putdec(g_echo_late); puts_(" txfail="); putdec(g_echo_txfail);
    puts_(" dropped="); putdec(g_echo_dropped); puts_(" gaveup="); putdec(g_echo_gaveup);
    puts_(" heldback="); putdec(g_echo_heldback); puts_(" notme="); putdec(g_echo_notme); puts_("\n");
}

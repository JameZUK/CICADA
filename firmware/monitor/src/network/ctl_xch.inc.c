/* ctl_xch.inc.c — the one place a control exchange keys the PA.
 *
 * Note: must be included after ctl_burst_tx.inc.c (ctlb_key_begin/end, ctlb_tx_message_pl1, ctlb_level_for)
 *   and before its clients (pair_wire, ping_wire, timesync_wire and the other owners below).
 *
 * ── Why one engine. Pairing, Radio Check, time sync, calls and the name advert share one keyer. Separate keyers each
 *   got a different part wrong:
 *   · one keyed the PA from a context documented "no bus", so a button press keyed bare (SCT wedges, full 2 s
 *     re-arms);
 *   · one keyed from radio_rx_service, the RTOS service thread with a 2 KB stack, which must never run the data-call
 *     TX chain (it has rebooted the radio), with no standoff for a keyed PA or a call being received — and then
 *     forced a full cold re-entry;
 *   · one aired the pairing OFFER exactly once, at code-draw time, before the joiner could possibly have typed the
 *     code in — so pairing from the button could not complete over the air (R-U1: the console had a repeat, `pair
 *     beacon`, and the button did not).
 * So: one engine on the console thread (6 KB stack, the idle tick — where the ARQ and the band-plan keyer
 *   already run), and every over it keys is bracketed by ctlb_key_begin/end. Anything else — the RX fork,
 *   a menu action, a console command — only requests a job.
 *
 * ── A job (one slot per owner; a new request replaces the owner's job, like stock's one send slot)
 *   build   the bytes, built at send time (a fresh nonce, an NTP stamp) at the level being sent at, told which
 *           try this is (0 = first); 0 bytes = retire
 *   stop    1 = the exchange is complete — retire before keying (checked every tick, so it also ends a wait)
 *   gap     ms of quiet after an airing ends before the next one starts (a listen; may be measured)
 *   sent    the result of each airing: ok, how long it took to air, the level it went out at
 *   pwr     0..4 = an explicit level (Very Low..Turbo, txpower.h), XCH_PWR_POLICY = ctlb_level_for(try), or
 *           XCH_PWR_UPTO(max) = Very Low on the first try, one level up per try, never above `max`, bypassing
 *           the policy, or XCH_PWR_PAIR = the pairing ladder (txpower.h: fractions of Very Low)
 *   tries   how many airings at most (1 = one-shot)
 *   quiet   0 = foreground (a person asked: air as soon as the bracket is free). >0 = background (autonomous time
 *           sync, Auto Power): air only once the channel has been quiet — no keyed PA, no call being received — for
 *           this many ms. PTT always wins: a key-down or a received call restarts the quiet, and the key bracket
 *           still stands off a live one.
 *
 * ── Threads. A request may come from any thread (pair_rx_frame runs on the RX service). It is copied into
 *   a per-owner mailbox under PRIMASK and absorbed by xch_service() on the console thread, so every field
 *   of a live job is owned by exactly one thread.
 *
 * ── One clock: xch_now() — k_ticks once the kernel runs (g_menu_ms runs slow under RTOS load and stops
 *   while a console command blocks), g_menu_ms only before it starts. Every exchange timer uses it. */
#define MON_UNIT_CTLXCH 1
#include "txpower.h"   /* the five levels */
#ifdef AESFH_PING_LEVELS   /* the firmware always has control.h; a host test that stubs the wire may not */
_Static_assert(PWR_LEVELS == AESFH_PING_LEVELS, "the level byte on the wire (control.h) must count the same levels");
#endif

#ifndef MON_UNIT_CTLBURSTTX
#error "ctl_xch.inc.c must be included AFTER ctl_burst_tx.inc.c"
#endif

static uint32_t xch_now(void) { return k_started ? k_ticks : g_menu_ms; }
static int pair_low_power(void);   /* pair_wire.inc.c (later): a pairing exchange — or the joiner's linger — is running */

/* One slot per owner. Order is priority within a tick (one over per tick): the owners are independent, so it
 * only decides which of two due jobs goes first. */
enum { XCH_PAIR_OFFER = 0, XCH_PAIR_REPLY, XCH_PING, XCH_PONG, XCH_TIMEREQ, XCH_TIMERESP,
       XCH_PAIR_CONFIRM,   /* the initiator's key-confirmation proof. Appended: the indices above keep their priority */
       XCH_CALL,           /* CALL / CALL_ACK / CALL_END (call_wire.inc.c) */
       XCH_NAME,           /* the NAME_ADVERT (phonebook.inc.c): pairing's last step, `pb advert` */
       XCH_ECHO_REQ, XCH_ECHO_RPT,   /* the range test's request and report (echo_wire.inc.c); the echo itself is a voice over */
       XCH__N };
/* Note: no "pong" in any printed text — mon_client drops such lines (ping_wire.inc.c); the PONG owner prints as
 * "ping-reply". */
static const char *const g_xch_name[XCH__N] = { "pair-offer", "pair-reply", "ping", "ping-reply",
                                                "time-req", "time-resp", "pair-confirm", "call", "name-advert",
                                                "echo-req", "echo-report" };

#define XCH_PWR_POLICY 0xFFu
#define XCH_PWR_UPTO_F 0x80u                          /* flag: ramp from Very Low, capped at the low bits */
#define XCH_PWR_UPTO(max) ((uint8_t)(XCH_PWR_UPTO_F | (max)))
#define XCH_PWR_PAIR 0xFEu                            /* the pairing ladder (txpower.h): fractions of Very Low */
/* The level to key try `try_n` at, for a job's `pwr` (see the spec above). One function: the engine and the
 * host tests both ask it. */
static uint8_t xch_level(uint8_t pwr, uint16_t try_n)
{
    uint8_t t = (uint8_t)(try_n > 255u ? 255u : try_n);
    if (pwr == XCH_PWR_POLICY) return ctlb_level_for(t);
    if (pwr == XCH_PWR_PAIR) return PWR_VLOW;        /* the class a rung reports as; the APC is xch_pl1's */
    if (pwr & XCH_PWR_UPTO_F) {
        uint8_t max = (uint8_t)(pwr & 0x7Fu);
        if (max > PWR_TURBO) max = PWR_TURBO;
        return (uint8_t)(t > max - PWR_VLOW ? max : PWR_VLOW + t);
    }
    return (uint8_t)(pwr > PWR_TURBO ? PWR_TURBO : pwr);
}

/* the over-power code (engine_ctx.pl1) for try `try_n`: the pairing ladder for XCH_PWR_PAIR, else level+1 */
static uint8_t xch_pl1(uint8_t pwr, uint16_t try_n)
{
#ifndef XCH_FAULT_PAIR_AS_LEVEL                     /* R-C3: pairing keyed at Very Low itself -> xchhost FAILS */
    if (pwr == XCH_PWR_PAIR) return pair_pl1(try_n);
#endif
    return (uint8_t)(xch_level(pwr, try_n) + 1u);
}

typedef unsigned (*xch_build_fn)(uint8_t *msg, uint8_t level, uint16_t try_n);   /* try_n: 0 = first airing */
typedef int      (*xch_stop_fn)(void);
typedef uint32_t (*xch_gap_fn)(void);
typedef void     (*xch_sent_fn)(int ok, uint32_t air_ms, uint8_t level);

typedef struct {
    xch_build_fn build;
    xch_stop_fn  stop;        /* may be 0 */
    xch_gap_fn   gap;         /* may be 0 when tries == 1 */
    xch_sent_fn  sent;        /* may be 0 */
    uint32_t     dst;
    uint8_t      group;
    uint8_t      pwr;         /* 0..4, XCH_PWR_POLICY, or XCH_PWR_UPTO(max) */
    uint16_t     tries;       /* airings at most; 0 = cancel the owner's job */
    uint32_t     delay_ms;    /* first airing no sooner than this after the request is absorbed */
    uint8_t      rung0;       /* XCH_PWR_PAIR only: the ladder rung of the first airing (a radio's successive short
                               * pairing jobs continue round the ladder instead of re-airing its first two rungs) */
    uint32_t     quiet_ms;    /* 0 = foreground; >0 = background: only after the channel is quiet this long */
    uint8_t      eoc_have;    /* eoc_base is the request's own end-of-call baseline (stamped at its arrival) */
    uint16_t     eoc_base;
    uint8_t      after_eoc;   /* a reply: air only after the asker's end of call (a 0x0d after the request) — the stock
                               * firmware's rule, as for the ARQ ACK. A reply aired the instant the request reassembled
                               * lands ~0.3 s after the asker un-keyed, inside its re-arm: measured 0/5 PONGs taken by
                               * one radio (5/5 by another), and the same PONGs delayed 2 s: 5/5. TIMERESP likewise:
                               * 13/13 aired CRC-intact on the HackRF, 0 assembled. */
    const struct ctlb_bulk_tail *(*bulk)(void);   /* may be 0: a blob aired after the message in the same over, asked
                               * for at each airing (#129: the hybrid pairing's ML-KEM key or ciphertext); 0 back = none */
    uint8_t      pns;         /* 0: each airing a new message (a fresh N(S)). Else the message's fixed identity (#146 S3:
                               * a pairing frame, CTLB_NS_PAIR | its kind): every airing, of this job and of later jobs of
                               * the same frame, adds rows to one message at the receiver */
    uint8_t     *air;         /* with pns: the frame's airing counter, owned by the requester (a session's), advanced per
                               * airing — each airing carries the next fresh parity rows */
} xch_spec;

#define XCH_EOC_MAX_MS 30000u   /* a reply waits this long for its asker's end of call, then is dropped */
typedef struct {
    xch_spec s;
    uint8_t  active;
    uint16_t done;            /* airings made so far (the ramp's step) */
    uint32_t due;             /* xch_now() at/after which the next airing may start */
    uint16_t eoc_0d;          /* g_cd_0d_n when the request was absorbed (after_eoc waits for it to move) */
} xch_job;

typedef struct {
    uint32_t queued, sent, txfail, deferred, stopped, finished, buildnil;
    uint32_t waited;          /* ticks a background job was due but the channel was not quiet long enough */
    uint32_t eoc_wait;        /* ticks a reply was due but the asker's call had not ended yet (after_eoc) */
    uint32_t eoc_expired;     /* replies dropped: the asker's end of call never came within XCH_EOC_MAX_MS */
    uint32_t mode_closed;     /* jobs closed (refused) because the radio was not in DMR */
    uint32_t held;            /* ticks a job was due but a pairing in progress held it (not a pairing owner) */
    uint32_t last_air_ms;
    uint8_t  last_level;
    /* the last airing: when (k_ticks), how quiet the channel had been, and what made it busy last and how
     * long before this send that ended — the question "why did the boot ask go out when it did?" */
    uint32_t last_send_tk, last_send_quiet, last_busy_age;
    uint8_t  last_busy_why;
    /* the level of each airing of the current / last job, in order (the first XCH_HIST_N): a ramp is a
     * sequence, and last_level alone cannot tell "Very Low then Low" from "Low twice". Reset when a job starts. */
#define XCH_HIST_N 8u
    uint8_t  hist[XCH_HIST_N], nhist;
} xch_stat;
/* Why the channel was busy. The quiet gate combines four conditions; these say which one held it (a boot-time time
 * request that went unanswered ~1 in 5 reboots, regardless of power, coincided with the two longest quiet-gate waits).
 * Bits: 1 = this radio is keyed (g_tx_active), 2 = a call is being received, 4 = the PA was hot since the last look
 * (an over ended), 8 = the RX thread stamped a newer delivery.
 * g_xch_busy_tk = xch_now() at the latest busy observation; ticks counted per reason while a check ran busy. */
static uint8_t  g_xch_busy_why;
static uint32_t g_xch_busy_tk, g_xch_why_n[4];

/* The builder's buffer is sized for the largest control message the crypto layer can write (AESFH_CTRL_MAX, 81 B),
 * not only for what the transport can carry (CTLB_MAX_MSG, 76 B): a builder writes first and the engine refuses an
 * oversize result after (buildnil). */
#if defined(AESFH_CTRL_MAX)
#define XCH_BUF (AESFH_CTRL_MAX > CTLB_MAX_MSG ? AESFH_CTRL_MAX : CTLB_MAX_MSG)
#elif defined(MON_HOST_BUILD)
#define XCH_BUF CTLB_MAX_MSG         /* a host test without control.h: its builders are its own */
#else
#error "ctl_xch.inc.c needs control.h (AESFH_CTRL_MAX) — its clients build crypto-layer messages"
#endif

static xch_job  g_xch[XCH__N];
static xch_stat g_xch_st[XCH__N];
static xch_spec g_xch_req[XCH__N];
static volatile uint8_t g_xch_req_pend[XCH__N];

/* PRIMASK save/restore, never bare cpsid/cpsie, so a masked caller nests (flash.inc.c's idiom). */
#if !defined(MON_HOST_BUILD)
static uint32_t xch_crit_enter(void)
{ uint32_t pm; __asm__ volatile("mrs %0, primask\n\tcpsid i" : "=r"(pm) :: "memory"); return pm; }
static void xch_crit_exit(uint32_t pm)
{ __asm__ volatile("msr primask, %0" :: "r"(pm) : "memory"); }
#else
static uint32_t g_xch_crit_depth;             /* host: one thread; count the sections so a test can see them */
static uint32_t xch_crit_enter(void) { g_xch_crit_depth++; return 0u; }
static void     xch_crit_exit(uint32_t pm) { (void)pm; g_xch_crit_depth--; }
#endif

/* Request (or with tries == 0, cancel) the owner's job. Any thread. Nothing keys here. */
static void xch_request(uint8_t owner, const xch_spec *s)
{
    uint32_t pm;
    if (owner >= XCH__N || !s) return;
    pm = xch_crit_enter();
    g_xch_req[owner] = *s;
    g_xch_req_pend[owner] = 1u;
    xch_crit_exit(pm);
}
static void xch_cancel(uint8_t owner)
{ xch_spec s; unsigned i; uint8_t *p = (uint8_t *)&s; for (i = 0; i < sizeof s; i++) p[i] = 0; xch_request(owner, &s); }

/* 1 while the owner has a job queued or live. A pending request decides it, because it will replace the job:
 * a pending cancel (tries 0) is not busy even while the old job is still marked active. */
static int xch_busy(uint8_t owner)
{
    if (owner >= XCH__N) return 0;
    if (g_xch_req_pend[owner]) return g_xch_req[owner].tries && g_xch_req[owner].build;
    return g_xch[owner].active;
}

static void xch_absorb(uint8_t o, uint32_t now)
{
    uint32_t pm;
    if (!g_xch_req_pend[o]) return;
    pm = xch_crit_enter();
    g_xch[o].s = g_xch_req[o];
    g_xch_req_pend[o] = 0u;
    xch_crit_exit(pm);
    g_xch[o].done   = 0u;
    g_xch[o].due    = now + g_xch[o].s.delay_ms;
    g_xch[o].eoc_0d = g_xch[o].s.eoc_have ? g_xch[o].s.eoc_base : g_cd_0d_n;   /* absorbing late must not eat the 0x0d */
    g_xch[o].active = (uint8_t)(g_xch[o].s.tries && g_xch[o].s.build);
    if (g_xch[o].active) { g_xch_st[o].queued++; g_xch_st[o].nhist = 0u; }   /* a new job's ramp */
}

/* How long the channel has been quiet, for background jobs. Built from the radio's own records, not from this
 * tick's sampling alone (the idle tick does not run during a console command, so it can miss a whole over): the
 * PA-hot stopwatch's un-key sequence (g_pahot_seq, ++ on every un-key — rf.inc.c), the keyed PA itself
 * (g_tx_active), the RX call predicate (radio_rx_call_active: DMR delivery or analog squelch), and the last DMR
 * delivery stamp (g_radio_dlv_ms). A changed un-key sequence is timed from when this tick saw it — later than the
 * true un-key, so the quiet is under-, never over-stated.
 * Before the kernel runs there is no common clock (delivery stamps are k_ticks): never quiet. */
static uint32_t g_xch_busy_at;           /* xch_now() of the last channel activity seen */
static uint32_t g_xch_pahot_seen;        /* g_pahot_seq at that time */
static uint32_t xch_quiet_ms(void)
{
    uint32_t now = xch_now();
    if (!k_started) return 0u;
    { uint8_t why = 0;                                          /* which condition (see g_xch_busy_why) */
      if (g_tx_active)                     why |= 1u;
      if (radio_rx_call_active())          why |= 2u;
      if (g_pahot_seq != g_xch_pahot_seen) why |= 4u;
      if (why) {
          g_xch_pahot_seen = g_pahot_seq;
          g_xch_busy_at = now;
      }
      if (g_radio_dlv_ms && (int32_t)(g_radio_dlv_ms - g_xch_busy_at) > 0) { g_xch_busy_at = g_radio_dlv_ms; why |= 8u; }
      if (why) {
          g_xch_busy_why = why; g_xch_busy_tk = now;
          for (unsigned b = 0; b < 4u; b++) if (why & (1u << b)) g_xch_why_n[b]++;
      } }
    /* a stamp ahead of now (the RX thread published between the two reads) is activity now, never a
     * wrapped, enormous quiet (xchhost t_background tests the wrap) */
    if ((int32_t)(now - g_xch_busy_at) < 0) return 0u;
    return now - g_xch_busy_at;
}

/* Console thread only (the idle tick; a console wait may pump it). At most one over per call. */
static void xch_service(void)
{
    uint8_t  msg[XCH_BUF];
    uint32_t now = xch_now();
    unsigned o;
    uint32_t quiet = xch_quiet_ms();             /* every tick, so the activity record never goes stale */
    for (o = 0; o < XCH__N; o++) xch_absorb((uint8_t)o, now);
    for (o = 0; o < XCH__N; o++) {
        xch_job  *j = &g_xch[o];
        xch_stat *st = &g_xch_st[o];
        uint8_t   lvl, pl1;
        unsigned  n;
        uint32_t  t0, air;
        int       ok;
        if (!j->active) continue;
        if (j->s.stop && j->s.stop()) { j->active = 0; st->stopped++; continue; }
        if ((int32_t)(now - j->due) < 0) continue;
        /* Ahead of the end-of-call and quiet waits: behind them a background job in FM would close only after 5 s of
         * FM quiet, and key on the return to DMR if FM never went that quiet.
         * Outside DMR the job is closed as refused (its sent(0) says so on screen), not deferred: the key bracket
         * defers outside DMR, and nothing expires an xch job on a mode change — a Radio Check pressed in FM would hold
         * the check screen WAITING for good and key its whole ramp, unbidden, hours later on the return to DMR */
#if !defined(XCH_FAULT_DEFERS_OUTSIDE_DMR) && !defined(XCH_FAULT_CLOSE_LATE)     /* R-C3 */
        if (g_mode != MODE_DMR) {
            j->active = 0; st->mode_closed++;
            if (j->s.sent) j->s.sent(0, 0u, xch_level(j->s.pwr, j->done));
            continue; }
#endif
        /* A pairing holds every other control exchange. While an exchange runs — or the joiner lingers for the plan's
         * last ACKs (pair_low_power) — only the pairing's own frames key: time sync, Radio Check / Auto Power and their
         * replies, a call's control and the name advert wait, queued and due, and go when it ends (the joiner's
         * post-pairing ask, after the linger). Measured with time sync running: 2 of 7 pairings completed, every
         * failure with time-sync asks/replies (ramping to Turbo) inside the exchange; with it paused, 2 of 3. A held
         * reply still ages against its asker's end of call (XCH_EOC_MAX_MS, below), so a stale one is dropped. */
#ifndef XCH_FAULT_PAIRING_NO_HOLD          /* R-C3: control traffic keys through a pairing -> xchhost t_pairing_holds FAILS */
        if (pair_low_power() && o != XCH_PAIR_OFFER && o != XCH_PAIR_REPLY && o != XCH_PAIR_CONFIRM) { st->held++; continue; }
#endif
        /* a reply answers at the asker's end of call, as stock and the ARQ ACK do — no timeout, like them: an
         * end never seen means no reply, and the asker's own retry recovers */
        if (j->s.after_eoc && g_cd_0d_n == j->eoc_0d) {
            /* ...but not forever. With no bound, the job would wait for any later 0x0d — a carrier lost minutes on,
             * from someone else's call — and then air a reply its asker had long stopped waiting for (the asker's
             * own retry already recovered, as above). A request's end of call follows it within an over. */
            if ((uint32_t)(now - j->due) > XCH_EOC_MAX_MS) { j->active = 0; st->eoc_expired++; continue; }
            st->eoc_wait++; continue;
        }
        /* a background job waits for a quiet channel; it does not hold up a foreground job behind it */
        if (j->s.quiet_ms && quiet < j->s.quiet_ms) { st->waited++; continue; }
#ifdef XCH_FAULT_CLOSE_LATE     /* R-C3: the mode closure moved back behind the waits */
        if (g_mode != MODE_DMR) { j->active = 0; st->mode_closed++; if (j->s.sent) j->s.sent(0, 0u, xch_level(j->s.pwr, j->done)); continue; }
#endif
        /* PTT overrides: a keyed PA or a call being received wins; the job waits for the next tick. */
        if (!ctlb_key_begin()) { st->deferred++; return; }
        lvl = xch_level(j->s.pwr, j->done);
        n = j->s.build(msg, lvl, j->done);
        if (!n || n > CTLB_MAX_MSG) { ctlb_key_end(); j->active = 0; st->buildnil++; continue; }
        t0 = xch_now();
        pl1 = xch_pl1(j->s.pwr, (uint16_t)(j->s.rung0 + j->done));
        {   const struct ctlb_bulk_tail *bt = 0;
#ifndef XCH_FAULT_BULK_IGNORED          /* R-C3: the job's bulk tail never airs -> xchhost FAILS */
            if (j->s.bulk) bt = j->s.bulk();
#endif
#ifndef XCH_FAULT_PAIR_NEW_IDENTITY     /* R-C3: a fixed-identity job airs as a new message each time -> pairwirehost t_s3_identity FAILS */
            if (j->s.pns)
                ok = ctlb_tx_frame(msg, n, j->s.dst, g_dmr_id, j->s.group, pl1, bt, j->s.pns,
                                   j->s.air ? (*j->s.air)++ : (uint8_t)j->done);
            else
#endif
            ok = bt ? ctlb_tx_message_bulk(msg, n, j->s.dst, g_dmr_id, j->s.group, pl1, bt)
                    : ctlb_tx_message_pl1(msg, n, j->s.dst, g_dmr_id, j->s.group, pl1); }
        air = xch_now() - t0;
        ctlb_key_end();
        /* the history keeps what was keyed: a level, or the pairing rung's code (PL1_PAIR|e8, printed E..H) */
        st->last_level = (pl1 & PL1_PAIR_F) ? pl1 : lvl; st->last_air_ms = air;
        if (st->nhist < XCH_HIST_N) st->hist[st->nhist++] = st->last_level;   /* the ramp, airing by airing */
        st->last_send_tk = t0; st->last_send_quiet = quiet;       /* the last airing's context */
        st->last_busy_why = g_xch_busy_why; st->last_busy_age = t0 - g_xch_busy_tk;
        if (ok) st->sent++; else st->txfail++;
        j->done++;
        /* sent before the gap: a gap sized from the measured airtime must see this airing's measurement
         * (pairwirehost t_tx checks the first listen is not sized from the 5000 ms fallback). */
        if (j->s.sent) j->s.sent(ok, air, lvl);
        if (j->done >= j->s.tries) { j->active = 0; st->finished++; }
        else j->due = xch_now() + (j->s.gap ? j->s.gap() : 0u);
        return;                                  /* one over per tick: the other services get the thread back */
    }
}

/* `ctl xch` — every owner's job and counters in one place. */
static void xch_report(void)
{
    unsigned o;
    uint32_t now = xch_now();
    puts_("xch (one keyer for every control exchange; PTT/RX-call defers): channel quiet ");
    putdec(xch_quiet_ms()); puts_(" ms\n");
    for (o = 0; o < XCH__N; o++) {
        const xch_stat *st = &g_xch_st[o];
        const xch_job  *j  = &g_xch[o];
        puts_("  "); puts_(g_xch_name[o]);
        puts_(j->active ? " LIVE" : (g_xch_req_pend[o] ? " QUEUED" : " idle"));
        if (j->active) {
            puts_(" aired="); putdec(j->done); puts_("/"); putdec(j->s.tries);
            puts_(" next-in=");
            putdec((int32_t)(j->due - now) > 0 ? (j->due - now) : 0u); puts_("ms");
        }
        puts_(" queued=");   putdec(st->queued);
        puts_(" sent=");     putdec(st->sent);
        puts_(" txfail=");   putdec(st->txfail);
        puts_(" deferred="); putdec(st->deferred);
        puts_(" stopped=");  putdec(st->stopped);
        puts_(" finished="); putdec(st->finished);
        puts_(" buildnil="); putdec(st->buildnil);
        puts_(" waited=");   putdec(st->waited);           /* background: due, channel not quiet yet */
        puts_(" held=");     putdec(st->held);             /* due, but a pairing in progress held it */
        puts_(" eoc-wait=");  putdec(st->eoc_wait);         /* a reply: due, the asker's call not ended yet */
        puts_(" eoc-expired="); putdec(st->eoc_expired);   /* dropped: that end of call never came */
        puts_(" mode-closed="); putdec(st->mode_closed);   /* refused: asked for outside DMR */
        puts_(" last-air="); putdec(st->last_air_ms); puts_("ms lvl="); putdec(st->last_level);   /* ≥128 = a pairing rung code */
        { char lv[2u * XCH_HIST_N + 1u]; unsigned k, o = 0; /* this job's airings, in order (0=Very Low) */
          for (k = 0; k < st->nhist; k++) {               /* a pairing rung e8/8 prints as 'A'+e8-1 (E..H) */
              uint8_t h = st->hist[k];
              if (h & PL1_PAIR_F) {
                  lv[o++] = (char)('A' + (pl1_pair_e8(h) ? pl1_pair_e8(h) - 1u : 0u));
                  if (pl1_pair_sweep(h)) lv[o++] = (char)('0' + pl1_pair_sweep(h));   /* the sweep above window 0 */
              } else lv[o++] = (char)('0' + (h > 9u ? 9u : h));
          }
          lv[o] = 0; puts_(" levels="); puts_(st->nhist ? lv : "-"); }
        if (st->sent || st->txfail) {                     /* the last airing's context */
            puts_("\n      last send at tk="); putdec(st->last_send_tk); puts_(" quiet="); putdec(st->last_send_quiet);
            puts_("ms  last busy why="); putdec(st->last_busy_why); puts_(" ended "); putdec(st->last_busy_age);
            puts_("ms before");
        }
        puts_("\n");
    }
    /* busy ticks by reason: 1 keyed, 2 call being received, 4 PA was hot (an over ended), 8 newer delivery */
    puts_("  busy by reason (ticks): keyed="); putdec(g_xch_why_n[0]); puts_(" rx-call="); putdec(g_xch_why_n[1]);
    puts_(" pa-hot="); putdec(g_xch_why_n[2]); puts_(" delivery="); putdec(g_xch_why_n[3]);
    puts_("  last why="); putdec(g_xch_busy_why); puts_(" at tk="); putdec(g_xch_busy_tk);
    puts_("  now tk="); putdec(xch_now()); puts_("\n");
}

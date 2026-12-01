/* timesync_policy.inc.c — when a time correction may be applied. The policy half of over-the-air time sync (the wire
 * half — TIMEREQ/TIMERESP 0x40/0x41, sent as ctl_xch jobs — is timesync_wire.inc.c). Pure, and what tshost proves.
 *
 * Why a policy unit at all. The estimator is simple and the tolerance is ~0.8 s (skew law: agreement = 1 - skew/DWELL,
 * DWELL 8 s), so precision is not the problem. The problem is applying a correction at the wrong moment, from the
 * wrong peer, or without evidence — and each of those is a rule below. */
#define MON_UNIT_TIMESYNC 1

#define TS_STRATUM_GPS      0u        /* GPS-disciplined                                              */
#define TS_STRATUM_NONE     255u      /* hand-set / cold boot: no authority at all                   */
#define TS_RTT_MAX_MS       2000u     /* fallback only: the bound when no airing is known yet         */
#define TS_STEP_MAX_MS      86400000  /* 24 h: beyond this it is a bad parse or a confused peer      */
/* There is no deadband: an offset is corrected however small it is. Burst hopping takes a call's rendezvous channel from
 * each radio's own clock (bfh_khz), so a standing offset costs bursts at 8 s edges inside a rendezvous visit: a follower
 * left at 30-49 ms from its master read 98.94-99.21 % in one direction where a pair fresh from a boot sync read 99.40 %
 * both ways. What a correction leaves behind is one estimate's scatter (+-20 ms, n=6), less than those offsets.
 * So an offset below TS_TRIM_MS is applied, from the one estimate that measured it (TS_TRIM). It needs no confirm series:
 * that exists to refuse an estimate biased by a stalled delivery (up to ~330 ms), and a correction under TS_TRIM_MS
 * cannot move the clock further than a deadband would have let it sit. At and above TS_TRIM_MS: three agreeing
 * estimates. Never under a call (the load-bearing rule in ts_decide) — then, and for an exact 0, the verdict is
 * TS_INSTEP and nothing moves. The firmware's own mechanism: the stock firmware has no over-the-air time sync. */
#define TS_TRIM_MS          50        /* a correction smaller than this is applied from one estimate (no confirm series) */
#define TS_AGREE_MS         1000      /* two corrections this close count as the SAME series         */
#define TS_RATE_MS          60000u    /* at most one applied step per minute                          */
#define TS_CONFIRM          3u        /* consecutive agreeing corrections before the first step      */

typedef enum {
    TS_ACCEPT = 0,      /* apply it */
    TS_DEFER,           /* valid, but a call is up — the hop channel must not move under it */
    TS_CONFIRMING,      /* valid, still gathering evidence */
    TS_INSTEP,          /* in step with the chain and nothing moved: a call is up, or the estimate is exactly 0 */
    TS_REJ_STRATUM,     /* peer is no better than us */
    TS_REJ_RTT,         /* round trip too long to trust */
    TS_REJ_BOUND,       /* implausible step */
    TS_RATELIMIT,       /* too soon after the last applied step */
    TS_REJ_SELF_MASTER, /* this radio is the net's master: the authority takes time from nobody */
    TS_REJ_CHAIN,       /* the responder is not on the master's chain (not the master, not a relay) */
    TS_ACCEPT_COARSE,   /* an unsynced radio whole-second sets its clock from the chain (off > TS_STEP_MAX_MS) */
    TS_TRIM,            /* in step, and the small remainder (< TS_TRIM_MS) applied at once from this one estimate */
    TS__N
} ts_action;

/* The master is the net's time authority. Consistency beats absolute accuracy: the hop schedule and the rotating key
 * only need every radio in the net to agree, so the net follows one authority — the plan master (one master for plan
 * and time; grant/reclaim's term settles who) — even when its clock is wrong. Rank is the `stratum` byte the wire
 * already carries:
 *   0 master with a recent GPS fix · 1 master, hand-set · r+1 a slave synced from rank r (relay) · 255 unsynced.
 * A slave's rank expires after TS_RANK_TTL_MS without a refresh, so nobody relays stale time. */
#define TS_RANK_MASTER_GPS  0u
#define TS_RANK_MASTER      1u
#define TS_RANK_TTL_MS      1800000u  /* 30 min: a synced rank not refreshed in this long is unsynced again */

typedef struct {
    uint8_t  stratum;        /* ours */
    uint8_t  agree;          /* consecutive agreeing corrections */
    int32_t  last_off_ms;
    uint32_t last_set_ms;
    uint8_t  have_set;
    uint32_t n[TS__N];       /* one counter per ts_action — a rejection nobody can see is not a rejection */
    /* the synced rank's freshness, and what the chain said about its root */
    uint8_t  synced;         /* stratum holds a rank earned from the chain (ACCEPT, TRIM or INSTEP) */
    uint32_t synced_ms;      /* when it was last earned/refreshed */
    uint8_t  chain_gps;      /* the master's chain is rooted on GPS (TIMERESP flag), as last heard */
    uint32_t chain_ms;       /* when that was heard */
    uint16_t sync_peer;      /* who this radio last synced from (for the status row) */
} ts_state;

static void ts_init(ts_state *s)
{
    s->stratum = TS_STRATUM_NONE; s->agree = 0; s->last_off_ms = 0;
    s->last_set_ms = 0; s->have_set = 0;
    for (unsigned i = 0; i < (unsigned)TS__N; i++) s->n[i] = 0;
    s->synced = 0; s->synced_ms = 0; s->chain_gps = 0; s->chain_ms = 0; s->sync_peer = 0xFFFFu;
}

static int32_t ts_abs(int32_t v) { return v < 0 ? -v : v; }

/* Cristian's algorithm over the existing nonce round trip. t0/t1 are this radio's clock either side of the
 * exchange; srv_ms is the peer's time at its send. The symmetric-path assumption costs up to rtt/2; the firmware
 * uses ts_offset_hold (below), which removes the known asymmetry. */
static int32_t ts_offset(uint32_t t0_ms, uint32_t t1_ms, int64_t srv_ms, uint32_t *rtt_out)
{
    uint32_t rtt = (uint32_t)(t1_ms - t0_ms);          /* unsigned: survives a wrap */
    if (rtt_out) *rtt_out = rtt;
    return (int32_t)((srv_ms + (int64_t)(rtt / 2u)) - (int64_t)t1_ms);
}
/* NTP's formula — the one the firmware uses. ts_offset() above is Cristian's: it assumes the request's half of the
 * round trip equals the reply's, and here they are not — the responder holds the request (delivered -> an idle tick ->
 * key-up -> stamped) and that hold sits only in the reply's half. Cristian's estimate therefore carries +hold/2 of
 * bias: measured on hardware as a steady >250 ms residual that fired a second correction a minute after the first. The
 * responder reports its hold (TIMERESP hold_ms, = NTP's T2 - T1) and the asker removes it: offset = srv + (rtt - hold)/2
 * - t1. A hold larger than the round trip is impossible for a real exchange; it is clamped to the rtt (the estimate
 * then reads srv - t1). */
static int32_t ts_offset_hold(uint32_t t0_ms, uint32_t t1_ms, int64_t srv_ms, uint32_t hold_ms, uint32_t *rtt_out)
{
    uint32_t rtt = (uint32_t)(t1_ms - t0_ms);          /* unsigned: survives a wrap */
    if (rtt_out) *rtt_out = rtt;
    if (hold_ms > rtt) hold_ms = rtt;
    return (int32_t)((srv_ms + (int64_t)((rtt - hold_ms) / 2u)) - (int64_t)t1_ms);
}

/* One decision. `in_call` must be true whenever a call is up in either direction.
 * Order is deliberate: validity first (is this correction worth anything?), then the small remainder
 * (in step: trimmed at once), then evidence, then timing. A rejected message must never count as evidence. */
/* How much of the round trip is unexplained — the thing the RTT rule exists to bound.
 *
 * On half-duplex DMR data a round trip is not tens of ms: each leg is a whole airing (key-up, 4-5 confirmed blocks,
 * unkey). Measured: rtt 2194 ms, hold 372 ms, so 1822 ms of "network" round trip — against TIMEREQ airings of
 * 1200-1240 ms and TIMERESP airings of 1262-1300 ms, with the NTP offset landing at -17 ms. The round trip is the two
 * transmissions, which are known time, not path uncertainty; a fixed `rtt - hold > 2000` rule sat only 170 ms above the
 * normal value and refused 6 of 9 good exchanges from a remote slave while catching nothing a bad one would do.
 *
 * NTP's error is half the difference of the two legs, not half their sum. Each leg is (stamp -> delivery), and
 * each stamp sits just before an airing while each delivery lands before that airing's unkey, so a leg is at
 * most its own airing — unless something stalled it (a delivery held up on one side), and a one-sided stall is
 * exactly what biases the offset. So the round trip must be no longer than twice the shorter airing:
 *      excess = (rtt - hold) - 2 * min(air_req, air_resp)      refused when > 0
 * which also charges the airing asymmetry itself. Measured margin: 1822 - 2*1240 = -658 ms (the fixed rule: 170).
 * A stall beyond that margin is refused; one inside it biases the offset by at most ~330 ms, inside the 0.8 s
 * budget — and TS_CONFIRM still requires three agreeing corrections, which random stalls do not produce.
 * No airing known (the responder's first reply since boot reports 0): the absolute bound TS_RTT_MAX_MS. */
static int32_t ts_rtt_excess(uint32_t rtt_net_ms, uint32_t air_req_ms, uint32_t air_resp_ms)
{
    if (air_req_ms && air_resp_ms) {
        uint32_t m = air_req_ms < air_resp_ms ? air_req_ms : air_resp_ms;
        return (int32_t)rtt_net_ms - (int32_t)(2u * m);
    }
    return (int32_t)rtt_net_ms - (int32_t)TS_RTT_MAX_MS;
}

static ts_action ts_decide(ts_state *s, int32_t off_ms, int32_t rtt_excess_ms,
                           uint8_t peer_stratum, int in_call, uint32_t now_ms)
{
    ts_action a;
    /* an expired synced rank is no rank: compare the peer against "unsynced", not a stale claim */
    if (s->synced && (uint32_t)(now_ms - s->synced_ms) >= TS_RANK_TTL_MS) { s->synced = 0; s->stratum = TS_STRATUM_NONE; }
    /* (1) Strictly better only. With rule (3) — a reference never adjusts from a client — this makes
     * the relation a strict order, so correction loops are impossible by construction. A peer at
     * TS_STRATUM_NONE can never qualify: it has no time to give. */
    if (peer_stratum >= s->stratum)          { a = TS_REJ_STRATUM; goto out; }
    if (rtt_excess_ms > 0)                   { a = TS_REJ_RTT;     goto out; }   /* ts_rtt_excess */
    if (ts_abs(off_ms) > TS_STEP_MAX_MS)     { a = TS_REJ_BOUND;   goto out; }
    /* Already close to a better source is being synced to it: a slave that is already close earns a rank too, or it
     * would stay 255 forever and could never relay. */
    if (ts_abs(off_ms) < TS_TRIM_MS)         { s->agree = 0;
                                               s->stratum = (uint8_t)(peer_stratum < 254u ? peer_stratum + 1u : TS_STRATUM_NONE);
                                               s->synced = 1u; s->synced_ms = now_ms;
                                               /* no deadband: the remainder is applied — but never under a call (the
                                                * hop channel is a step function of this clock: the rule below) */
                                               a = (off_ms == 0 || in_call) ? TS_INSTEP : TS_TRIM; goto out; }

    /* evidence: consecutive corrections must agree, or this is a fresh series, not a third vote */
    s->agree = (s->agree && ts_abs(off_ms - s->last_off_ms) <= TS_AGREE_MS)
             ? (uint8_t)(s->agree + 1u) : 1u;
    s->last_off_ms = off_ms;

    /* The load-bearing rule. The hop channel is a step function of the RTC, so stepping mid-call
     * moves this radio's channel and not the far end's — a "fix" that de-syncs the pair it is meant
     * to join. Evidence still accumulates, so the moment the call ends the correction is ready. */
    if (in_call)                             { a = TS_DEFER;      goto out; }
    if (s->have_set && (uint32_t)(now_ms - s->last_set_ms) < TS_RATE_MS)
                                             { a = TS_RATELIMIT;  goto out; }
    if (s->agree < TS_CONFIRM)               { a = TS_CONFIRMING; goto out; }

    s->agree = 0; s->have_set = 1; s->last_set_ms = now_ms;
    s->stratum = (uint8_t)(peer_stratum < 254u ? peer_stratum + 1u : TS_STRATUM_NONE);
    s->synced = 1u; s->synced_ms = now_ms;            /* the rank is fresh from now */
    a = TS_ACCEPT;
out:
    s->n[(unsigned)a]++;
    return a;
}

/* ══ The net rules, in front of ts_decide ═════════════════════════════════════════════════════════════════
 * ts_decide keeps the rank rules (strictly better, RTT, bound, the trim, confirm, in-call, rate). These add who:
 *   (a) the master takes time from nobody — it is the authority; two radios both claiming master is the
 *       mastership term's problem (grant/reclaim), not time's;
 *   (b) a slave follows only the master's chain: the responder is its known master (the plan's master_id), or
 *       claims master (TSF bit0) when it knows of none yet, or is a relay (a synced slave: rank >= 2).
 * `we_master` comes from the mastership FSM. `master_idx` is the master in the responder's identity space (roster
 * index, like peer_idx) — the FSM names the master by DMR ID, so the caller maps it (tsw_chain_master);
 * 0xFFFF = no master known, or not mappable yet (then the claimant flag decides). */
#define TS_IDX_NONE 0xFFFFu
static int ts_on_chain(uint16_t master_idx, uint16_t peer_idx, uint8_t peer_flags, uint8_t peer_rank)
{
    if (master_idx != TS_IDX_NONE && peer_idx == master_idx) return 1;          /* the master itself */
    if (master_idx == TS_IDX_NONE && (peer_flags & 0x01u))    return 1;          /* a claimant, none known */
    return peer_rank >= 2u && peer_rank != TS_STRATUM_NONE;                     /* a relay on the chain */
}
static ts_action ts_decide_net(ts_state *s, int32_t off_ms, int32_t rtt_excess_ms, uint8_t peer_rank,
                               uint8_t peer_flags, uint16_t peer_idx, int we_master, uint16_t master_idx,
                               int in_call, uint32_t now_ms)
{
    ts_action a;
    if (we_master)                                              { a = TS_REJ_SELF_MASTER; s->n[(unsigned)a]++; return a; }
    if (!ts_on_chain(master_idx, peer_idx, peer_flags, peer_rank)) { a = TS_REJ_CHAIN;   s->n[(unsigned)a]++; return a; }
    s->chain_gps = (uint8_t)((peer_flags & 0x02u) ? 1u : 0u);   /* what the chain says about its root */
    s->chain_ms  = now_ms;
    a = ts_decide(s, off_ms, rtt_excess_ms, peer_rank, in_call, now_ms);
    if (a == TS_ACCEPT || a == TS_TRIM || a == TS_INSTEP) s->sync_peer = peer_idx;
    return a;
}

/* This radio's rank, live: the master's is fixed by its source; a slave's is what it earned, while fresh. */
static uint8_t ts_self_rank(ts_state *s, int we_master, int gps_fresh, uint32_t now_ms)
{
    if (we_master) return gps_fresh ? TS_RANK_MASTER_GPS : TS_RANK_MASTER;
    if (s->synced && (uint32_t)(now_ms - s->synced_ms) < TS_RANK_TTL_MS) return s->stratum;
    return TS_STRATUM_NONE;
}
/* The TIMERESP flags this radio sends: bit0 it is the master; bit1 its chain's root is on GPS (its own, if master). */
static uint8_t ts_self_flags(ts_state *s, int we_master, int gps_fresh, uint32_t now_ms)
{
    uint8_t f = 0;
    if (we_master) { f |= 0x01u; if (gps_fresh) f |= 0x02u; }
    else if (s->chain_gps && (uint32_t)(now_ms - s->chain_ms) < TS_RANK_TTL_MS) f |= 0x02u;
    return f;
}
/* The GPS rule: a slave's own GPS may set the clock only if the master's chain is on GPS (as last heard, while
 * fresh) — otherwise it would pull that slave off the net's time. The master and an unpaired radio may. */
static int ts_gps_may_set(ts_state *s, int paired, int we_master, uint32_t now_ms)
{
    if (!paired || we_master) return 1;
    return s->chain_gps && (uint32_t)(now_ms - s->chain_ms) < TS_RANK_TTL_MS;
}

/* ══ The coarse set — a clock that is simply wrong, by more than ts_decide will ever step ═══════════════════════════
 * TS_STEP_MAX_MS (24 h) is right for a radio that has time: a step that big from a peer is a bad parse or a confused
 * peer. It is wrong for a radio that has none: a stock-firmware flash can leave the RTC years off (one radio read 2020,
 * 6.4 years off); its v3 key cannot match the net's, and no correction could ever be applied — every one is beyond the
 * bound (and cannot even be represented: ts_decide's offset is int32 ms, ±24.8 days). So, when — and only when — this
 * radio is unsynced (stratum NONE: no rank earned since boot), a reply from the master's chain that disagrees by more
 * than the bound is taken as a whole-second set, not a correction. The fine sync that follows (ts_decide, 3 agreeing
 * exchanges) then earns the rank and the millisecond. A synced radio keeps the bound exactly: it still refuses
 * (REJ_BOUND). Returns TS__N when the offset is inside the bound — "not a coarse case, use ts_decide_net". */
#define TS_COARSE_MIN_S  ((int64_t)(TS_STEP_MAX_MS / 1000))
/* `clock_bad` = this radio's clock reads before this firmware was built (rtc_plausible). A rank earned before the clock
 * was wiped defends nothing (a radio synced at boot would otherwise refuse the master's time as REJ_BOUND after a
 * mid-session wipe), so a bad clock drops the rank first. A plausible clock keeps the bound exactly as before. */
static ts_action ts_decide_coarse(ts_state *s, int64_t off_s, uint8_t peer_rank, uint8_t peer_flags, uint16_t peer_idx,
                                  int we_master, uint16_t master_idx, int in_call, int clock_bad, uint32_t now_ms)
{
    ts_action a;
    if (off_s <= TS_COARSE_MIN_S && off_s >= -TS_COARSE_MIN_S) return TS__N;
    if (s->synced && (uint32_t)(now_ms - s->synced_ms) >= TS_RANK_TTL_MS) { s->synced = 0; s->stratum = TS_STRATUM_NONE; }
    if (clock_bad && !we_master)                                 { s->synced = 0; s->stratum = TS_STRATUM_NONE; }
    if (we_master)                                               a = TS_REJ_SELF_MASTER;
    else if (!ts_on_chain(master_idx, peer_idx, peer_flags, peer_rank)) a = TS_REJ_CHAIN;
    else if (s->stratum != TS_STRATUM_NONE)                      a = TS_REJ_BOUND;     /* synced: the bound stands */
    else if (peer_rank >= s->stratum)                            a = TS_REJ_STRATUM;   /* the chain must have time */
    else if (in_call)                                            a = TS_DEFER;         /* never move the hop channel mid-call */
    else { a = TS_ACCEPT_COARSE; s->agree = 0; s->have_set = 1; s->last_set_ms = now_ms; s->sync_peer = peer_idx; }
    s->n[(unsigned)a]++;
    return a;
}

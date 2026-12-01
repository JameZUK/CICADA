/* tshost — host self-check of timesync_policy.inc.c, the time-sync policy. No hardware.
 *
 * The estimator is trivially accurate; what can be wrong is when a correction is applied, from whom, and on how much
 * evidence. So this tests the rules, hardest first: that correction loops are impossible, and that the clock never steps
 * mid-call — the hop channel is a step function of the RTC, so a mid-call step de-syncs the very pair it is fixing.
 */
#include <stdio.h>
#include <stdint.h>
#include <string.h>

#ifndef TS_SRC
#define TS_SRC "timesync_policy.inc.c"
#endif
#include TS_SRC

static int fails = 0;
static void ck(int c, const char *w)
{ if (c) printf("  ok    %s\n", w); else { printf("  FAIL  %s\n", w); fails++; } }

/* drive n valid, agreeing corrections; return the last action */
static ts_action drive(ts_state *s, int n, int32_t off, uint8_t peer, int in_call, uint32_t t0)
{
    ts_action a = TS_CONFIRMING;
    for (int i = 0; i < n; i++) a = ts_decide(s, off, 0, peer, in_call, t0 + (uint32_t)i * 100000u);
    return a;
}

int main(void)
{
    printf("tshost — time-sync decision policy\n\n");

    printf("ESTIMATOR (Cristian over the existing nonce round trip):\n");
    { uint32_t rtt = 0;
      int32_t off = ts_offset(1000u, 1100u, 5000, &rtt);
      ck(rtt == 100u && off == 3950, "offset = T_srv + rtt/2 - t1, rtt measured");
      off = ts_offset(0xFFFFFFF0u, 0x00000014u, 0, &rtt);
      ck(rtt == 36u, "round trip survives a uint32 millisecond wrap"); (void)off; }
    printf("\n★ #225 ESTIMATOR THE FIRMWARE USES (NTP: the responder's hold removed from the round trip):\n");
    { uint32_t rtt = 0;
      /* request 900 ms, responder holds 700 ms, reply 900 ms; the peer's clock is +5000 at its stamp */
      int32_t off = ts_offset_hold(1000u, 3500u, (int64_t)2600 + 5000, 700u, &rtt);
      ck(rtt == 2500u && off == 5000, "offset = T_srv + (rtt - hold)/2 - t1 is EXACT for an asymmetric exchange");
      ck(ts_offset(1000u, 3500u, (int64_t)2600 + 5000, &rtt) == 5350, "(Cristian carries +hold/2 = +350 ms there)");
      off = ts_offset_hold(0xFFFFFFF0u, 0x00000014u, 0, 10u, &rtt);
      ck(rtt == 36u, "the hold form survives the millisecond wrap too"); (void)off; }

    printf("\nSTRATUM — the rule that makes loops impossible:\n");
    { ts_state s; ts_init(&s);
      ck(s.stratum == TS_STRATUM_NONE, "a cold radio starts UNSYNCED (255), claiming no authority");
      ck(ts_decide(&s, 5000, 0, TS_STRATUM_NONE, 0, 1000u) == TS_REJ_STRATUM,
         "an UNSYNCED peer is refused — it has no time to give");
      ts_init(&s);
      ck(drive(&s, 3, 5000, TS_STRATUM_GPS, 0, 1000u) == TS_ACCEPT, "a GPS peer (stratum 0) is accepted");
      ck(s.stratum == 1u, "accepting from stratum 0 makes us stratum 1");
      /* asked inside the rank's TTL: the loop property is about a synced radio, so it is tested while synced (refusing
       * once a rank has expired would be wrong). */
      ck(ts_decide(&s, 5000, 0, 1u, 0, 900000u) == TS_REJ_STRATUM,
         "we now REFUSE a stratum-1 peer — equal is not better, so A<-B<-A cannot form");
      ck(ts_decide(&s, 5000, 0, 2u, 0, 900000u) == TS_REJ_STRATUM, "and refuse a WORSE peer"); }

    printf("\n⛔ THE LOAD-BEARING RULE — never step the clock mid-call:\n");
    { ts_state s; ts_init(&s);
      int stepped = 0;
      for (int i = 0; i < 500; i++)
          if (ts_decide(&s, 5000, 0, TS_STRATUM_GPS, 1, 1000u + (uint32_t)i * 100000u) == TS_ACCEPT) stepped++;
      ck(stepped == 0, "500 in-call decisions -> 0 steps (a mid-call step de-syncs the pair)");
      ck(s.agree >= TS_CONFIRM, "evidence still accumulated while deferring");
      ck(ts_decide(&s, 5000, 0, TS_STRATUM_GPS, 0, 60000000u) == TS_ACCEPT,
         "and it applies immediately once the call ends"); }

    printf("\nEVIDENCE — one message must not move the clock:\n");
    { ts_state s; ts_init(&s);
      ck(ts_decide(&s, 5000, 0, TS_STRATUM_GPS, 0, 1000u)   == TS_CONFIRMING, "1st correction: confirming");
      ck(ts_decide(&s, 5000, 0, TS_STRATUM_GPS, 0, 200000u) == TS_CONFIRMING, "2nd: still confirming");
      ck(ts_decide(&s, 5000, 0, TS_STRATUM_GPS, 0, 400000u) == TS_ACCEPT,     "3rd agreeing: accepted");
      ts_init(&s);
      ts_decide(&s, 5000,  0, TS_STRATUM_GPS, 0, 1000u);
      ts_decide(&s, 90000, 0, TS_STRATUM_GPS, 0, 200000u);          /* wildly different */
      ck(ts_decide(&s, 90000, 0, TS_STRATUM_GPS, 0, 400000u) == TS_CONFIRMING,
         "DISAGREEING offsets restart the series — three votes must be three votes for the SAME thing"); }

    printf("\nBOUNDS:\n");
    { ts_state s; ts_init(&s);
      /* there is no deadband: small offsets (30 / 32 / 49 ms) are applied, not left uncorrected */
      ck(ts_decide(&s, 30, 0, TS_STRATUM_GPS, 0, 1000u) == TS_TRIM && !s.have_set && s.agree == 0u,
         "★ #85 a 30 ms offset is APPLIED at once, from the one estimate (no confirm series, no step rate-limit taken)");
      ts_init(&s);
      ck(ts_decide(&s, TS_TRIM_MS - 1, 0, TS_STRATUM_GPS, 0, 1000u) == TS_TRIM, "★ #85 49 ms: applied");
      ts_init(&s);
      ck(ts_decide(&s, -(TS_TRIM_MS - 1), 0, TS_STRATUM_GPS, 0, 1000u) == TS_TRIM, "…in either direction");
      ts_init(&s);
      ck(ts_decide(&s, 1, 0, TS_STRATUM_GPS, 0, 1000u) == TS_TRIM && ts_decide(&s, -1, 0, TS_STRATUM_GPS, 0, 2000u) == TS_TRIM,
         "★ #85 down to 1 ms, and again a second later: no floor, and a trim is not rate-limited");
      ts_init(&s);
      ck(ts_decide(&s, 0, 0, TS_STRATUM_GPS, 0, 1000u) == TS_INSTEP && s.synced, "an estimate of exactly 0: in step, nothing to apply");
      ts_init(&s);
      ck(ts_decide(&s, 30, 0, TS_STRATUM_GPS, 1, 1000u) == TS_INSTEP && s.synced && s.stratum == 1u,
         "★ #85 the NON-FIRING case: a call is up -> in step (the rank is earned) and NOTHING is applied — the hop channel must not move");
      ts_init(&s);
      ck(ts_decide(&s, 30, 0, TS_STRATUM_NONE, 0, 1000u) == TS_REJ_STRATUM && ts_decide(&s, 30, 1, TS_STRATUM_GPS, 0, 1000u) == TS_REJ_RTT,
         "a small offset from a peer with no time, or over a stalled round trip, is still REFUSED — validity comes first");
      ts_init(&s);
      ck(ts_decide(&s, TS_TRIM_MS, 0, TS_STRATUM_GPS, 0, 1000u) == TS_CONFIRMING && ts_decide(&s, TS_TRIM_MS, 0, TS_STRATUM_GPS, 0, 2000u) == TS_CONFIRMING,
         "★ #85 AT the bound a correction is not a trim: it starts the confirm series (one estimate does not apply it)");
      { ts_state r; ts_init(&r);                       /* a trim does not spend the big step's rate limit, nor its evidence */
        (void)ts_decide(&r, 5000, 0, TS_STRATUM_GPS, 0, 1000u); (void)ts_decide(&r, 5000, 0, TS_STRATUM_GPS, 0, 2000u);
        ck(ts_decide(&r, 5000, 0, TS_STRATUM_GPS, 0, 3000u) == TS_ACCEPT, "three agreeing 5 s corrections step the clock");
        r.stratum = TS_STRATUM_NONE;
        ck(ts_decide(&r, 12, 0, TS_STRATUM_GPS, 0, 4000u) == TS_TRIM,
           "★ #85 the step's own remainder (12 ms, 1 s later) is trimmed at once — the rate limit is for steps"); }
      ts_init(&s);
      ck(ts_decide(&s, 156, 0, TS_STRATUM_GPS, 0, 1000u) == TS_CONFIRMING,
         "★ #246 the 156 ms the slave sat at on HW is now a real offset: it starts the confirm series");
      ts_init(&s);
      ck(ts_decide(&s, -TS_TRIM_MS, 0, TS_STRATUM_GPS, 0, 1000u) == TS_CONFIRMING, "at the bound (behind): the confirm series");
      ts_init(&s);
      ck(ts_decide(&s, TS_STEP_MAX_MS + 1000, 0, TS_STRATUM_GPS, 0, 1000u) == TS_REJ_BOUND,
         "an implausible step (>24 h) is refused, not applied");
      ts_init(&s);
      ck(ts_decide(&s, 5000, 1, TS_STRATUM_GPS, 0, 1000u) == TS_REJ_RTT,
         "a round trip with ANY unexplained excess is refused"); }

    printf("\n★ #245 THE ROUND TRIP IS JUDGED AGAINST ITS TWO AIRINGS, not a fixed 2000 ms:\n");
    { /* measured on hardware: rtt 2194, hold 372 -> 1822 ms; TIMEREQ air 1240, TIMERESP air 1262 */
      ck(ts_rtt_excess(1822u, 1240u, 1262u) == 1822 - 2480, "the measured remote-slave exchange: excess -658 ms (accepted)");
      ck(ts_rtt_excess(1822u, 0u, 0u) == 1822 - (int32_t)TS_RTT_MAX_MS, "no airing known -> the old absolute bound");
      ck(ts_rtt_excess(1822u, 1240u, 0u) == 1822 - (int32_t)TS_RTT_MAX_MS, "only one airing known -> the old bound too");
      ck(ts_rtt_excess(2211u - 382u, 1240u, 1262u) < 0, "f023e031's 2211/382 exchange is inside its airings");
      /* injection: a one-sided stall — the reply's delivery held up 700 ms beyond the -658 margin */
      ck(ts_rtt_excess(1822u + 700u, 1240u, 1262u) > 0, "★ a 700 ms one-sided stall is REFUSED (it would bias the offset ~350 ms)");
      /* injection: airing asymmetry is charged — a reply airing far longer than the request's */
      ck(ts_rtt_excess(2400u, 1000u, 1700u) > 0, "★ asymmetric airings (1000 vs 1700) cannot hide behind the longer one");
      ck(ts_rtt_excess(2000u, 1000u, 1000u) == 0, "exactly twice the shorter airing is the boundary (accepted, not > 0)");
      ts_state s; ts_init(&s);
      ck(ts_decide(&s, 5000, ts_rtt_excess(1822u + 700u, 1240u, 1262u), TS_STRATUM_GPS, 0, 1000u) == TS_REJ_RTT,
         "and ts_decide refuses on it"); }

    printf("\nRATE LIMIT:\n");
    { ts_state s; ts_init(&s);
      ck(drive(&s, 3, 5000, TS_STRATUM_GPS, 0, 1000u) == TS_ACCEPT, "first step applied");
      ts_state t = s; t.stratum = TS_STRATUM_NONE;                    /* re-qualify the peer */
      ck(ts_decide(&t, 5000, 0, TS_STRATUM_GPS, 0, t.last_set_ms + 1000u) == TS_RATELIMIT,
         "a second step 1 s later is rate-limited (a chatty peer cannot keep moving the clock)"); }

    printf("\nOBSERVABILITY:\n");
    { ts_state s; ts_init(&s);
      ts_decide(&s, 5000, 0, TS_STRATUM_NONE, 0, 1000u);            /* -> REJ_STRATUM */
      ts_decide(&s, 30,   0, TS_STRATUM_GPS,  0, 1000u);            /* -> TRIM        */
      ts_decide(&s, 30,   0, TS_STRATUM_GPS,  1, 2000u);            /* -> INSTEP (a call is up) */
      ck(s.n[TS_REJ_STRATUM] == 1u && s.n[TS_TRIM] == 1u && s.n[TS_INSTEP] == 1u,
         "every outcome is COUNTED — a rejection nobody can see is not a rejection"); }

    /* ═══ the net: the master is the time authority ═══════════════════════════════════════════════════════ */
    printf("\n#232 THE MASTER IS THE AUTHORITY:\n");
    { ts_state s; ts_init(&s);
      ck(ts_decide_net(&s, 5000, 0, TS_RANK_MASTER, 0x01u, 7u, 1, 3u, 0, 1000u) == TS_REJ_SELF_MASTER,
         "★ the MASTER takes time from nobody (even a peer claiming master: that is the term's problem)");
      ck(ts_self_rank(&s, 1, 0, 1000u) == TS_RANK_MASTER && ts_self_rank(&s, 1, 1, 1000u) == TS_RANK_MASTER_GPS,
         "the master's rank is its source: 1 hand-set, 0 on GPS"); }
    { ts_state s; ts_init(&s); ts_action a = TS_CONFIRMING;
      for (int i = 0; i < 3; i++) a = ts_decide_net(&s, 90000, 0, TS_RANK_MASTER, 0x01u, 3u, 0, 3u, 0, 1000u + (uint32_t)i * 15000u);
      ck(a == TS_ACCEPT, "★ a slave FOLLOWS a hand-set master (rank 1) — 3 agreeing exchanges -> ACCEPT");
      ck(ts_self_rank(&s, 0, 0, 40000u) == 2u && s.sync_peer == 3u, "and becomes rank 2 behind it (a relay)");
      ck(ts_self_flags(&s, 0, 0, 40000u) == 0u, "a relay of a hand-set chain claims neither master nor GPS"); }
    { ts_state s; ts_init(&s);
      ck(ts_decide_net(&s, 90000, 0, TS_RANK_MASTER, 0x01u, 9u, 0, 3u, 0, 1000u) == TS_REJ_CHAIN,
         "★ a slave REFUSES a rank-1 claimant that is not ITS master (a rival master, split brain)");
      ck(ts_decide_net(&s, 90000, 0, TS_RANK_MASTER, 0x01u, 9u, 0, TS_IDX_NONE, 0, 1000u) == TS_CONFIRMING,
         "…but follows a claimant when it knows of NO master yet");
      ck(ts_decide_net(&s, 90000, 0, TS_STRATUM_NONE, 0x00u, 5u, 0, 3u, 0, 1000u) == TS_REJ_CHAIN,
         "an UNSYNCED non-master is not on the chain"); }
    { ts_state s; ts_init(&s); ts_action a = TS_CONFIRMING;
      for (int i = 0; i < 3; i++) a = ts_decide_net(&s, 90000, 0, 2u, 0x00u, 5u, 0, 3u, 0, 1000u + (uint32_t)i * 15000u);
      ck(a == TS_ACCEPT && ts_self_rank(&s, 0, 0, 40000u) == 3u, "★ RELAY: a slave follows a rank-2 relay and becomes rank 3");
      ck(ts_decide_net(&s, 90000, 0, 3u, 0x00u, 6u, 0, 3u, 0, 50000u) == TS_REJ_STRATUM,
         "and refuses an equal-rank relay (no loops between relays)"); }
    printf("\n#232 CLOSE IS SYNC; A RANK EXPIRES:\n");
    { ts_state s; ts_init(&s);
      ck(ts_decide_net(&s, 20, 0, TS_RANK_MASTER, 0x01u, 3u, 0, 3u, 1, 1000u) == TS_INSTEP && s.sync_peer == 3u,
         "already close to the master, a call up: in step (nothing applied), and the row names who it follows");
      ts_init(&s);
      ck(ts_decide_net(&s, 20, 0, TS_RANK_MASTER, 0x01u, 3u, 0, 3u, 0, 1000u) == TS_TRIM && s.sync_peer == 3u,
         "★ #85 already close to the master: the 20 ms is trimmed");
      ck(ts_self_rank(&s, 0, 0, 1000u) == 2u, "★ …which SYNCS us (rank 2) — else a close slave could never relay");
      ck(ts_self_rank(&s, 0, 0, 1000u + TS_RANK_TTL_MS - 1u) == 2u, "fresh until the TTL");
      ck(ts_self_rank(&s, 0, 0, 1000u + TS_RANK_TTL_MS) == TS_STRATUM_NONE, "★ unsynced once the TTL passes (no stale relaying)");
      ck(ts_decide_net(&s, 5000, 0, 3u, 0x00u, 6u, 0, 3u, 0, 1000u + TS_RANK_TTL_MS + 5u) == TS_CONFIRMING,
         "an expired rank no longer refuses a rank-3 relay"); }
    printf("\n#232 GPS ONLY IF THE MASTER IS ON GPS:\n");
    { ts_state s; ts_init(&s);
      ck(ts_gps_may_set(&s, 0, 0, 1000u) == 1, "an UNPAIRED radio may use its own GPS");
      ck(ts_gps_may_set(&s, 1, 1, 1000u) == 1, "the MASTER may use its own GPS");
      ck(ts_gps_may_set(&s, 1, 0, 1000u) == 0, "★ a slave with no word from the chain may NOT");
      (void)ts_decide_net(&s, 40, 0, TS_RANK_MASTER, 0x01u, 3u, 0, 3u, 0, 2000u);   /* hand-set master */
      ck(ts_gps_may_set(&s, 1, 0, 2000u) == 0, "★ a slave of a HAND-SET master may NOT (it would leave the net)");
      (void)ts_decide_net(&s, 40, 0, TS_RANK_MASTER_GPS, 0x03u, 3u, 0, 3u, 0, 3000u); /* GPS master */
      ck(ts_gps_may_set(&s, 1, 0, 3000u) == 1, "★ a slave of a GPS master MAY");
      ck(ts_self_flags(&s, 0, 0, 3000u) == 0x02u, "and relays 'chain on GPS' onward");
      ck(ts_gps_may_set(&s, 1, 0, 3000u + TS_RANK_TTL_MS) == 0, "until that news is stale"); }
    { ts_state s; ts_init(&s);
      (void)ts_decide_net(&s, 1, 1u, 0u, 0u, 0u, 1, 0u, 0, 0u);
      (void)ts_decide_net(&s, 1, 1u, TS_STRATUM_NONE, 0u, 5u, 0, 3u, 0, 0u);
      ck(s.n[TS_REJ_SELF_MASTER] == 1u && s.n[TS_REJ_CHAIN] == 1u, "the new refusals are COUNTED too"); }

    printf("\n★ #281 THE COARSE SET (a WRONG clock, beyond the 24 h bound):\n");
    { ts_state s; ts_action a; int64_t far = 200000000;   /* 6.3 years, in seconds */
      ts_init(&s);
      a = ts_decide_coarse(&s, far, 1u, 0x01u, 2u, 0, 2u, 0, 0, 1000u);
      ck(a == TS_ACCEPT_COARSE, "an UNSYNCED slave takes a coarse SET from its master's chain");
      ck(s.stratum == TS_STRATUM_NONE && !s.synced, "...without claiming a rank (the fine sync earns it)");
      ts_init(&s);
      ck(ts_decide_coarse(&s, 3600, 1u, 0x01u, 2u, 0, 2u, 0, 0, 1000u) == TS__N,
         "an offset INSIDE the bound is not a coarse case (ts_decide_net handles it)");
      ck(ts_decide_coarse(&s, -far, 1u, 0x01u, 2u, 0, 2u, 0, 0, 1000u) == TS_ACCEPT_COARSE, "either sign");
      ts_init(&s); s.stratum = 2u; s.synced = 1u; s.synced_ms = 1000u;
      ck(ts_decide_coarse(&s, far, 1u, 0x01u, 2u, 0, 2u, 0, 0, 2000u) == TS_REJ_BOUND,
         "★ a SYNCED radio still refuses a >24 h jump (#97's guard stands)");
      ts_init(&s); s.stratum = 2u; s.synced = 1u; s.synced_ms = 1000u;
      ck(ts_decide_coarse(&s, far, 1u, 0x01u, 2u, 0, 2u, 0, 1, 2000u) == TS_ACCEPT_COARSE,
         "★ ...but a synced radio whose OWN clock reads before its build has no time to defend: it takes the set");
      ts_init(&s);
      ck(ts_decide_coarse(&s, far, 1u, 0x01u, 2u, 1, 2u, 0, 0, 1000u) == TS_REJ_SELF_MASTER, "the master takes time from nobody");
      ts_init(&s);
      ck(ts_decide_coarse(&s, far, 1u, 0x01u, 5u, 0, 2u, 0, 0, 1000u) == TS_REJ_CHAIN, "not from a rival off the chain");
      ts_init(&s);
      ck(ts_decide_coarse(&s, far, TS_STRATUM_NONE, 0x00u, 2u, 0, 2u, 0, 0, 1000u) == TS_REJ_STRATUM,
         "not from a peer that has no time either");
      ts_init(&s);
      ck(ts_decide_coarse(&s, far, 1u, 0x01u, 2u, 0, 2u, 1, 0, 1000u) == TS_DEFER, "★ never mid-call"); }

    printf("\n%s\n", fails ? "TSHOST FAILED"
           : "tshost: policy — loops impossible, never steps mid-call, evidence required, bounded, counted");
    return fails ? 1 : 0;
}

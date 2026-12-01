/* callfsmhost — host self-check of the private-call state machine (call_fsm.inc.c).
 *
 * Proves the transition table, the glare rule, the stale-nonce guards and every timeout, with no hardware. Each guard is
 * tested with an input that is valid for every earlier check, so a test cannot pass via the wrong rejection (R-C5). */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "control.h"

#ifndef CALLFSM_SRC                       /* the Makefile compiles sed mutants through this */
#define CALLFSM_SRC "call_fsm.inc.c"
#endif
#include CALLFSM_SRC

static int fails;
#define CK(c, ...) do{ if(!(c)){ printf("  FAIL %s:%d ", __func__, __LINE__); \
                                 printf(__VA_ARGS__); printf("\n"); fails++; } }while(0)

#define A_LOW  1u      /* the lower idx — wins glare  */
#define B_HIGH 5u      /* the higher idx — yields     */
#define N_CALL 0xC0FFEEu
#define N_SESS 0x5E5510u

static aesfh_call_t mk(uint16_t to, uint32_t cn, uint32_t sn, uint8_t fl)
{ aesfh_call_t c; memset(&c,0,sizeof c); c.to_idx=to; c.call_nonce=cn; c.sess_nonce=sn; c.flags=fl; return c; }

/* ── outbound: place -> ACCEPT -> active -> local hangup */
static void t_outbound_accept(void)
{
    call_fsm s; call_fsm_init(&s, A_LOW);
    uint16_t a = call_place(&s, 1000, B_HIGH, N_CALL, N_SESS, AESFH_CALL_VOICE);
    CK(a == CALL_DO_SEND_CALL, "place act=0x%x", a);
    CK(s.phase == CALL_ST_OUT_RING, "phase=%d", s.phase);
    CK(call_busy(&s), "busy should be true while ringing");

    a = call_rx_ack(&s, 2000, N_CALL, AESFH_CALL_ACCEPT, B_HIGH);
    CK(a == CALL_DO_VOICE_START, "ack act=0x%x", a);
    CK(s.phase == CALL_ST_ACTIVE, "phase=%d", s.phase);

    a = call_hangup(&s, 3000);
    CK(a == (CALL_DO_SEND_END | CALL_DO_VOICE_STOP), "hangup act=0x%x", a);
    CK(s.phase == CALL_ST_IDLE && s.last_end == CALL_END_LOCAL, "end phase=%d why=%d", s.phase, s.last_end);
    CK(!call_busy(&s), "idle must not be busy");
}

/* ── outbound refused: REJECT and BUSY both return to idle, with distinguishable causes */
static void t_outbound_refused(void)
{
    call_fsm s; uint16_t a;
    call_fsm_init(&s, A_LOW);
    call_place(&s, 0, B_HIGH, N_CALL, N_SESS, AESFH_CALL_VOICE);
    a = call_rx_ack(&s, 10, N_CALL, AESFH_CALL_REJECT, B_HIGH);
    CK(a == CALL_DO_RING_STOP, "reject act=0x%x", a);
    CK(s.phase == CALL_ST_IDLE && s.last_end == CALL_END_REJECTED, "reject why=%d", s.last_end);

    call_fsm_init(&s, A_LOW);
    call_place(&s, 0, B_HIGH, N_CALL, N_SESS, AESFH_CALL_VOICE);
    call_rx_ack(&s, 10, N_CALL, AESFH_CALL_BUSY, B_HIGH);
    CK(s.phase == CALL_ST_IDLE && s.last_end == CALL_END_BUSY, "busy why=%d", s.last_end);
}

/* ── inbound: ring -> answer / decline */
static void t_inbound(void)
{
    call_fsm s; aesfh_call_t c = mk(B_HIGH, N_CALL, N_SESS, AESFH_CALL_VOICE); uint16_t a;

    call_fsm_init(&s, B_HIGH);
    a = call_rx_call(&s, 100, &c, A_LOW);
    CK(a == CALL_DO_RING_START, "ring act=0x%x", a);
    CK(s.phase == CALL_ST_IN_RING && s.peer_idx == A_LOW, "phase=%d peer=%u", s.phase, s.peer_idx);
    CK(s.sess_nonce == N_SESS, "session nonce must be adopted from the CALL");
    a = call_answer_local(&s, 200, 1);
    CK(a == (CALL_DO_SEND_ACCEPT | CALL_DO_RING_STOP | CALL_DO_VOICE_START), "answer act=0x%x", a);
    CK(s.phase == CALL_ST_ACTIVE && s.reply_nonce == N_CALL, "reply echo=%08x", s.reply_nonce);

    call_fsm_init(&s, B_HIGH);
    call_rx_call(&s, 100, &c, A_LOW);
    a = call_answer_local(&s, 200, 0);
    CK(a == (CALL_DO_SEND_REJECT | CALL_DO_RING_STOP), "decline act=0x%x", a);
    CK(s.phase == CALL_ST_IDLE && s.reply_status == AESFH_CALL_REJECT, "decline st=%d", s.reply_status);
}

/* ── a second caller while ACTIVE gets BUSY and the live call is UNDISTURBED */
static void t_busy_preserves_call(void)
{
    call_fsm s; aesfh_call_t c2 = mk(B_HIGH, 0xAAAAu, 0xBBBBu, AESFH_CALL_VOICE); uint16_t a;
    call_fsm_init(&s, B_HIGH);
    call_rx_call(&s, 0, &(aesfh_call_t){ .to_idx=B_HIGH, .call_nonce=N_CALL, .sess_nonce=N_SESS }, A_LOW);
    call_answer_local(&s, 10, 1);
    CK(s.phase == CALL_ST_ACTIVE, "precondition");

    a = call_rx_call(&s, 20, &c2, 9u);                       /* a THIRD radio dials in */
    CK(a == CALL_DO_SEND_BUSY, "busy act=0x%x", a);
    CK(s.reply_nonce == 0xAAAAu, "BUSY must echo the INTRUDER's nonce, not ours");
    CK(s.reply_to == 9u, "★ #303 BUSY goes to the INTRUDER (9), not the live peer: reply_to=%u", s.reply_to);
    CK(s.phase == CALL_ST_ACTIVE, "the live call must survive: phase=%d", s.phase);
    CK(s.peer_idx == A_LOW && s.call_nonce == N_CALL, "live call identity must be untouched");
}

/* ── GLARE: symmetric, and independent of which CALL arrives first */
static void t_glare(void)
{
    call_fsm lo, hi; aesfh_call_t from_hi = mk(A_LOW, 0x1111u, 0x2222u, AESFH_CALL_VOICE);
    aesfh_call_t from_lo = mk(B_HIGH, N_CALL, N_SESS, AESFH_CALL_VOICE);
    uint16_t a;

    call_fsm_init(&lo, A_LOW);  call_place(&lo, 0, B_HIGH, N_CALL, N_SESS, AESFH_CALL_VOICE);
    call_fsm_init(&hi, B_HIGH); call_place(&hi, 0, A_LOW, 0x1111u, 0x2222u, AESFH_CALL_VOICE);

    a = call_rx_call(&lo, 5, &from_hi, B_HIGH);              /* lower idx: WINS */
    CK(a == CALL_DO_SEND_BUSY, "lo act=0x%x", a);
    CK(lo.phase == CALL_ST_OUT_RING, "winner keeps its outbound: phase=%d", lo.phase);
    CK(lo.call_nonce == N_CALL, "winner keeps ITS nonce");
    CK(lo.reply_nonce == 0x1111u, "BUSY echoes the loser's nonce");
    CK(lo.reply_to == B_HIGH, "★ #303 glare BUSY goes to the loser");
    CK(lo.n_glare_won == 1 && lo.n_glare_yield == 0, "counters");

    a = call_rx_call(&hi, 5, &from_lo, A_LOW);               /* higher idx: YIELDS */
    CK(a == (CALL_DO_SEND_END | CALL_DO_RING_START), "hi act=0x%x", a);
    CK(hi.phase == CALL_ST_IN_RING, "loser rings for the winner: phase=%d", hi.phase);
    CK(hi.call_nonce == N_CALL, "loser adopts the WINNER's call nonce");
    CK(hi.reply_nonce == 0x1111u, "its END cancels ITS OWN call");
    CK(hi.n_glare_yield == 1 && hi.n_glare_won == 0, "counters");

    /* and the pair converges: the winner's call completes */
    a = call_answer_local(&hi, 50, 1);
    CK(hi.phase == CALL_ST_ACTIVE, "loser answers");
    a = call_rx_ack(&lo, 60, N_CALL, AESFH_CALL_ACCEPT, B_HIGH);
    CK(a == CALL_DO_VOICE_START && lo.phase == CALL_ST_ACTIVE, "winner goes active");
    CK(lo.sess_nonce == hi.sess_nonce, "both sides on the SAME voice session %08x/%08x",
       lo.sess_nonce, hi.sess_nonce);
}

/* ── stale-nonce guards. Each input is valid for EVERY earlier check (right phase, right peer);
 * ONLY the nonce is wrong, so the guard under test is the one that must reject it. */
static void t_stale_guards(void)
{
    call_fsm s; uint16_t a;

    call_fsm_init(&s, A_LOW);
    call_place(&s, 0, B_HIGH, N_CALL, N_SESS, AESFH_CALL_VOICE);
    a = call_rx_ack(&s, 10, N_CALL ^ 1u, AESFH_CALL_ACCEPT, B_HIGH);   /* right phase+peer */
    CK(a == 0 && s.phase == CALL_ST_OUT_RING, "stale ACK must not connect: act=0x%x phase=%d", a, s.phase);
    CK(s.n_stale_ack == 1, "counted");

    /* an ACK from the RIGHT nonce but the WRONG peer is also refused */
    a = call_rx_ack(&s, 11, N_CALL, AESFH_CALL_ACCEPT, 9u);
    CK(a == 0 && s.phase == CALL_ST_OUT_RING, "wrong-peer ACK: act=0x%x", a);

    /* An ACK must not answer a call for the operator. While IN_RING, an ACCEPT from the right peer echoing the right nonce
     * is valid for every other check — only the phase check can refuse it. Without that check a replayed ACK auto-answers
     * an incoming call, opening the mic unbidden. */
    call_fsm_init(&s, B_HIGH);
    call_rx_call(&s, 0, &(aesfh_call_t){ .to_idx=B_HIGH, .call_nonce=N_CALL, .sess_nonce=N_SESS }, A_LOW);
    CK(s.phase == CALL_ST_IN_RING, "precondition");
    a = call_rx_ack(&s, 10, N_CALL, AESFH_CALL_ACCEPT, A_LOW);
    CK(a == 0, "an ACK while ringing must do nothing: act=0x%x", a);
    CK(s.phase == CALL_ST_IN_RING, "the operator must still have to answer: phase=%d", s.phase);

    /* likewise while ACTIVE: a duplicate ACK must not restart the voice session */
    call_answer_local(&s, 20, 1);
    CK(s.phase == CALL_ST_ACTIVE, "precondition");
    a = call_rx_ack(&s, 30, N_CALL, AESFH_CALL_ACCEPT, A_LOW);
    CK(a == 0, "a duplicate ACK while active must do nothing: act=0x%x", a);

    /* stale END must not tear down a live call */
    call_fsm_init(&s, A_LOW);
    call_place(&s, 0, B_HIGH, N_CALL, N_SESS, AESFH_CALL_VOICE);
    call_rx_ack(&s, 10, N_CALL, AESFH_CALL_ACCEPT, B_HIGH);
    CK(s.phase == CALL_ST_ACTIVE, "precondition");
    a = call_rx_end(&s, 20, N_CALL ^ 1u, B_HIGH);                      /* right phase+peer */
    CK(a == 0 && s.phase == CALL_ST_ACTIVE, "stale END must NOT end the call: act=0x%x phase=%d", a, s.phase);
    CK(s.n_stale_end == 1, "counted");
    a = call_rx_end(&s, 21, N_CALL, 9u);                               /* right nonce, wrong peer */
    CK(a == 0 && s.phase == CALL_ST_ACTIVE, "wrong-peer END must not end the call");
    a = call_rx_end(&s, 22, N_CALL, B_HIGH);                           /* the genuine one */
    CK(a == CALL_DO_VOICE_STOP && s.phase == CALL_ST_IDLE, "genuine END: act=0x%x phase=%d", a, s.phase);
    CK(s.last_end == CALL_END_REMOTE, "why=%d", s.last_end);
}

/* ── timeouts, including the ordering that makes the caller give up first */
static void t_timeouts(void)
{
    call_fsm s; uint16_t a;
    CK(CALL_RING_MS < CALL_INRING_MS, "caller must time out BEFORE the callee stops ringing");

    call_fsm_init(&s, A_LOW);
    call_place(&s, 1000, B_HIGH, N_CALL, N_SESS, AESFH_CALL_VOICE);
    CK(call_tick(&s, 1000 + CALL_RING_MS - 1) == 0, "must not fire early");
    a = call_tick(&s, 1000 + CALL_RING_MS);
    CK(a == CALL_DO_SEND_END, "out-ring timeout act=0x%x", a);
    CK(s.phase == CALL_ST_IDLE && s.last_end == CALL_END_TIMEOUT, "why=%d", s.last_end);
    CK(s.reply_nonce == N_CALL, "the END must echo the abandoned call");
    CK(s.reply_to == B_HIGH, "★ #303 the timeout END goes to the callee even though call_to_idle zeroed peer_idx: reply_to=%u", s.reply_to);

    call_fsm_init(&s, B_HIGH);
    call_rx_call(&s, 0, &(aesfh_call_t){ .to_idx=B_HIGH, .call_nonce=N_CALL }, A_LOW);
    CK(call_tick(&s, CALL_INRING_MS - 1) == 0, "must not fire early");
    a = call_tick(&s, CALL_INRING_MS);
    CK(a == (CALL_DO_SEND_END | CALL_DO_RING_STOP), "in-ring timeout act=0x%x", a);

    /* ACTIVE with no voice -> a CALL_END was lost. Voice activity must postpone it. */
    call_fsm_init(&s, A_LOW);
    call_place(&s, 0, B_HIGH, N_CALL, N_SESS, AESFH_CALL_VOICE);
    call_rx_ack(&s, 0, N_CALL, AESFH_CALL_ACCEPT, B_HIGH);
    call_voice_seen(&s, CALL_IDLE_MS - 1);
    CK(call_tick(&s, CALL_IDLE_MS + 10) == 0, "voice activity must postpone the idle teardown");
    a = call_tick(&s, (CALL_IDLE_MS - 1) + CALL_IDLE_MS);
    CK(a == (CALL_DO_SEND_END | CALL_DO_VOICE_STOP), "idle teardown act=0x%x", a);
    CK(s.phase == CALL_ST_IDLE, "phase=%d", s.phase);
}

/* ── refusals that protect the caller from itself */
static void t_local_refusals(void)
{
    call_fsm s; call_fsm_init(&s, A_LOW);
    CK(call_place(&s, 0, A_LOW, N_CALL, N_SESS, 0) == 0, "must refuse to dial ourselves");
    CK(s.n_selfcall == 1 && s.phase == CALL_ST_IDLE, "self-call counted, still idle");

    CK(call_answer_local(&s, 0, 1) == 0, "answering with nothing ringing is a no-op");
    CK(call_hangup(&s, 0) == 0, "hanging up while idle is a no-op");

    call_place(&s, 0, B_HIGH, N_CALL, N_SESS, 0);
    CK(call_place(&s, 0, 9u, 1u, 2u, 0) == 0, "must refuse a second outbound while ringing");
    CK(s.peer_idx == B_HIGH, "the first call must be untouched");

    /* a CALL claiming to come from US is a spoofed loopback */
    call_fsm_init(&s, A_LOW);
    CK(call_rx_call(&s, 0, &(aesfh_call_t){ .to_idx=A_LOW, .call_nonce=1u }, A_LOW) == 0,
       "must refuse a CALL from our own idx");
    CK(s.n_selfcall == 1 && s.phase == CALL_ST_IDLE, "counted, still idle");
}

/* ── wrap safety: every timer comparison must survive the 32-bit millisecond rollover */
static void t_wrap(void)
{
    call_fsm s; call_fsm_init(&s, A_LOW);
    uint32_t near = 0xFFFFFF00u;                 /* 256 ms before wrap */
    call_place(&s, near, B_HIGH, N_CALL, N_SESS, 0);
    /* The hazard is here: `now_ms` has not wrapped yet, but `t_state + RING_MS` has. The unsafe idiom
     * `now >= t_state + RING` then compares a huge number against a small one and fires ~30 s early. Both-sides-wrapped
     * cases pass under either idiom, so they prove nothing. */
    CK(call_tick(&s, near + 0x10u) == 0, "must NOT fire 16 ms in, with t_state+RING wrapped but now not");
    CK(s.phase == CALL_ST_OUT_RING, "still ringing");
    CK(call_tick(&s, near + CALL_RING_MS - 1) == 0, "no early fire across the wrap");
    CK(call_tick(&s, near + CALL_RING_MS) == CALL_DO_SEND_END, "must fire across the wrap");

    /* every timer, not just the first — each has its own comparison and its own chance to be wrong. */
    call_fsm_init(&s, B_HIGH);
    call_rx_call(&s, near, &(aesfh_call_t){ .to_idx=B_HIGH, .call_nonce=N_CALL }, A_LOW);
    CK(call_tick(&s, near + 0x10u) == 0, "in-ring: must not fire early across the wrap");
    CK(call_tick(&s, near + CALL_INRING_MS) == (CALL_DO_SEND_END | CALL_DO_RING_STOP),
       "in-ring: must fire across the wrap");

    call_fsm_init(&s, A_LOW);
    call_place(&s, near, B_HIGH, N_CALL, N_SESS, 0);
    call_rx_ack(&s, near, N_CALL, AESFH_CALL_ACCEPT, B_HIGH);
    CK(s.phase == CALL_ST_ACTIVE, "precondition");
    CK(call_tick(&s, near + 0x10u) == 0, "idle: must not fire early across the wrap");
    CK(call_tick(&s, near + CALL_IDLE_MS) == (CALL_DO_SEND_END | CALL_DO_VOICE_STOP),
       "idle: must fire across the wrap");
}

/* hang-up and local reject are addressed to the peer even though call_to_idle has already zeroed peer_idx */
static void t_reply_to(void)
{
    call_fsm s;
    call_fsm_init(&s, B_HIGH);
    call_rx_call(&s, 0, &(aesfh_call_t){ .to_idx=B_HIGH, .call_nonce=N_CALL, .sess_nonce=N_SESS }, A_LOW);
    CK(call_answer_local(&s, 5, 0) == (CALL_DO_SEND_REJECT | CALL_DO_RING_STOP), "local reject");
    CK(s.peer_idx == 0 && s.reply_to == A_LOW, "★ REJECT goes to the caller after idling: reply_to=%u", s.reply_to);
    call_fsm_init(&s, A_LOW);
    call_place(&s, 0, B_HIGH, N_CALL, N_SESS, AESFH_CALL_VOICE);
    call_rx_ack(&s, 10, N_CALL, AESFH_CALL_ACCEPT, B_HIGH);
    CK(call_hangup(&s, 20) & CALL_DO_SEND_END, "hang up");
    CK(s.peer_idx == 0 && s.reply_to == B_HIGH, "★ the hang-up END goes to the peer: reply_to=%u", s.reply_to);
}

int main(void)
{
    t_outbound_accept(); t_outbound_refused(); t_inbound(); t_busy_preserves_call();
    t_glare(); t_stale_guards(); t_timeouts(); t_local_refusals(); t_wrap(); t_reply_to();
    if (fails) { printf("callfsmhost: %d FAILED\n", fails); return 1; }
    printf("callfsmhost: all checks passed\n");
    return 0;
}

/* call_fsm.inc.c — the private-call state machine.
 *
 * The call setup layer is control.h's CALL / CALL_ACK / CALL_END with aesfh_call_request/answer/end/open, each
 * authenticated under a per-type subkey with replay protection; call_accept.inc.c decides whose voice this radio
 * opens for once a call is up. This unit answers the question in between: what state is this radio in, and which
 * transitions are legal?
 *
 * Without it, "ringing" and "in a call" do not exist as concepts — every CALL is just a message, a second CALL
 * cannot be refused as BUSY, a lost CALL_END leaves the radio wedged in a call forever, and two radios that dial
 * each other at the same moment (glare) both wait for an answer that neither will send.
 *
 * ── Why this is a pure decision function
 * It sends nothing and touches no device. Each entry point returns a bitmask of actions for the
 * caller (call_wire.inc.c) to perform, exactly like gps_disc_step / ts_decide / pair_offer. That keeps it
 * host-testable (callfsmhost.c) and keeps the GUI->Radio boundary intact: the FSM never reaches for the bus or the
 * panel. A mask, not a single action, because real transitions genuinely need two things at once —
 * answering a call both sends the accept and starts the voice session.
 *
 * ── Glare (both radios dial each other at the same instant)
 * Resolved by a rule that is symmetric, deterministic and arrival-order independent: the lower idx
 * wins. Its outbound call stands and it refuses the inbound as BUSY; the higher-idx radio abandons
 * its own outbound and rings for the inbound instead. Exactly one side yields, and each side decides
 * from the idx comparison alone — so it does not matter whose CALL lands first.
 *
 * ── The stale-nonce guards are security, not tidiness
 * call_nonce is the identity of a call. A CALL_ACK or CALL_END that does not echo the nonce of the
 * call actually in progress is ignored. Without that, a replayed-but-authentic END from a previous
 * call would tear down the current one — an authenticated denial of service. (aesfh_call_open's
 * replay window makes that hard, not impossible, across a counter reset.) */
#define MON_UNIT_CALLFSM 1

/* Timeouts. The caller gives up first (RING < INRING) so that in the normal no-answer case the
 * caller's CALL_END arrives while the callee is still ringing, and the callee stops because it was
 * told to rather than because its own timer expired. Two timers that fire together would race. */
#define CALL_RING_MS    30000u   /* outbound: no CALL_ACK -> give up          */
#define CALL_INRING_MS  35000u   /* inbound: the user never answered          */
#define CALL_IDLE_MS    60000u   /* active but no voice -> a CALL_END was lost */

typedef enum {
    CALL_ST_IDLE = 0,
    CALL_ST_OUT_RING,     /* this radio placed a call, awaiting CALL_ACK */
    CALL_ST_IN_RING,      /* a call is ringing here, awaiting the user */
    CALL_ST_ACTIVE        /* voice session up */
} call_phase;

/* Action bits. A transition returns every action it requires, together. */
#define CALL_DO_SEND_CALL    0x0001u
#define CALL_DO_SEND_ACCEPT  0x0002u
#define CALL_DO_SEND_REJECT  0x0004u
#define CALL_DO_SEND_BUSY    0x0008u
#define CALL_DO_SEND_END     0x0010u
#define CALL_DO_RING_START   0x0020u   /* UI: begin ringing */
#define CALL_DO_RING_STOP    0x0040u   /* UI: stop ringing  */
#define CALL_DO_VOICE_START  0x0080u   /* open the voice session on sess_nonce */
#define CALL_DO_VOICE_STOP   0x0100u

/* Why a call ended — surfaced to the UI, and counted. */
typedef enum {
    CALL_END_NONE = 0, CALL_END_LOCAL, CALL_END_REMOTE, CALL_END_REJECTED,
    CALL_END_BUSY, CALL_END_TIMEOUT, CALL_END_YIELDED
} call_endcause;

typedef struct {
    call_phase phase;
    uint16_t   my_idx;
    uint16_t   peer_idx;      /* the far end of the current call        */
    uint32_t   call_nonce;    /* the identity of the current call       */
    uint32_t   sess_nonce;    /* voice session nonce                    */
    uint8_t    flags;         /* AESFH_CALL_VOICE / AESFH_CALL_PRIVATE  */
    uint8_t    outbound;      /* 1 iff this radio placed it             */
    /* The nonce to echo in the next emitted ACK/END. Set on the transition that needs it, so the
     * caller never has to guess which call a reply belongs to. */
    uint32_t   reply_nonce;
    /* Who the next ACK/END goes to — staged with reply_nonce. peer_idx cannot be used: call_to_idle() zeroes it before
     * call_do() sends, so every hang-up, local reject and timeout END/REJECT would go to roster idx 0 (the wrong radio, or
     * the group), and a BUSY to an intruder would go to the current call's peer. */
    uint16_t   reply_to;
    uint8_t    reply_status;  /* AESFH_CALL_ACCEPT / REJECT / BUSY      */
    uint32_t   t_state_ms;    /* when the current phase was entered     */
    uint32_t   t_voice_ms;    /* last voice activity while ACTIVE       */
    call_endcause last_end;
    uint32_t   n_placed, n_answered, n_rejected, n_busy_out, n_glare_won, n_glare_yield;
    uint32_t   n_stale_ack, n_stale_end, n_selfcall, n_timeout;
} call_fsm;

static void call_fsm_init(call_fsm *s, uint16_t my_idx)
{
    s->phase = CALL_ST_IDLE; s->my_idx = my_idx; s->peer_idx = 0;
    s->call_nonce = 0; s->sess_nonce = 0; s->flags = 0; s->outbound = 0;
    s->reply_nonce = 0; s->reply_to = 0; s->reply_status = 0; s->t_state_ms = 0; s->t_voice_ms = 0;
    s->last_end = CALL_END_NONE;
    s->n_placed = s->n_answered = s->n_rejected = s->n_busy_out = 0;
    s->n_glare_won = s->n_glare_yield = 0;
    s->n_stale_ack = s->n_stale_end = s->n_selfcall = s->n_timeout = 0;
}

/* True whenever a call occupies this radio — ringing counts. This is the predicate gps_disc_step()
 * and ts_decide() take as `in_call`: the clock must not be stepped while a call is being set up any
 * more than while one is running, because the hop schedule is derived from it. */
__attribute__((unused))  /* host-tested API (callfsmhost.c), unused in the image: the live in-call guard is tsw_in_call() in timesync_wire.inc.c, which also counts a keyed or received over. Not dead. */ static int call_busy(const call_fsm *s) { return s->phase != CALL_ST_IDLE; }

static void call_to_idle(call_fsm *s, uint32_t now_ms, call_endcause why)
{
    s->phase = CALL_ST_IDLE; s->t_state_ms = now_ms; s->last_end = why;
    s->peer_idx = 0; s->call_nonce = 0; s->sess_nonce = 0; s->flags = 0; s->outbound = 0;
}

/* ── Local: place a call. Returns the action mask; 0 means refused (busy, or self-call). */
static uint16_t call_place(call_fsm *s, uint32_t now_ms, uint16_t to_idx,
                           uint32_t call_nonce, uint32_t sess_nonce, uint8_t flags)
{
    if (s->phase != CALL_ST_IDLE) return 0;
    if (to_idx == s->my_idx) { s->n_selfcall++; return 0; }   /* never dial itself */
    s->phase = CALL_ST_OUT_RING; s->peer_idx = to_idx; s->outbound = 1;
    s->call_nonce = call_nonce; s->sess_nonce = sess_nonce; s->flags = flags;
    s->t_state_ms = now_ms; s->n_placed++;
    return CALL_DO_SEND_CALL;
}

/* ── Local: the user answered (accept=1) or declined (accept=0) a ringing call. */
static uint16_t call_answer_local(call_fsm *s, uint32_t now_ms, int accept)
{
    if (s->phase != CALL_ST_IN_RING) return 0;
    s->reply_nonce = s->call_nonce; s->reply_to = s->peer_idx;
    if (accept) {
        s->reply_status = AESFH_CALL_ACCEPT;
        s->phase = CALL_ST_ACTIVE; s->t_state_ms = now_ms; s->t_voice_ms = now_ms;
        s->n_answered++;
        return CALL_DO_SEND_ACCEPT | CALL_DO_RING_STOP | CALL_DO_VOICE_START;
    }
    s->reply_status = AESFH_CALL_REJECT;
    s->n_rejected++;
    call_to_idle(s, now_ms, CALL_END_LOCAL);
    return CALL_DO_SEND_REJECT | CALL_DO_RING_STOP;
}

/* ── Local: hang up. Legal from any non-idle phase — cancelling a ring is a hangup too. */
static uint16_t call_hangup(call_fsm *s, uint32_t now_ms)
{
    uint16_t act;
    if (s->phase == CALL_ST_IDLE) return 0;
    s->reply_nonce = s->call_nonce; s->reply_to = s->peer_idx;
    act = CALL_DO_SEND_END;
    if (s->phase == CALL_ST_ACTIVE)  act |= CALL_DO_VOICE_STOP;
    if (s->phase == CALL_ST_IN_RING) act |= CALL_DO_RING_STOP;
    call_to_idle(s, now_ms, CALL_END_LOCAL);
    return act;
}

/* ── Remote: a CALL arrived (already MAC-verified and addressed to this radio by aesfh_call_open). */
static uint16_t call_rx_call(call_fsm *s, uint32_t now_ms, const aesfh_call_t *c, uint16_t from_idx)
{
    if (from_idx == s->my_idx) { s->n_selfcall++; return 0; }  /* spoofed loopback */

    /* Glare: this radio is calling the very radio now calling it. Lower idx wins, decided from the idx
     * comparison alone so arrival order cannot change the outcome. */
    if (s->phase == CALL_ST_OUT_RING && from_idx == s->peer_idx) {
        if (s->my_idx < from_idx) {                 /* this radio wins: its outbound stands */
            s->n_glare_won++;
            s->reply_nonce = c->call_nonce; s->reply_to = from_idx; s->reply_status = AESFH_CALL_BUSY;
            return CALL_DO_SEND_BUSY;
        }
        /* this radio yields: abandon its call, ring for theirs */
        s->n_glare_yield++;
        s->reply_nonce = s->call_nonce; s->reply_to = s->peer_idx;             /* END cancels this radio's call... */
        s->phase = CALL_ST_IN_RING; s->outbound = 0;
        s->call_nonce = c->call_nonce; s->sess_nonce = c->sess_nonce; s->flags = c->flags;
        s->peer_idx = from_idx; s->t_state_ms = now_ms;
        s->last_end = CALL_END_YIELDED;
        return CALL_DO_SEND_END | CALL_DO_RING_START;
    }

    if (s->phase != CALL_ST_IDLE) {                 /* occupied by someone else */
        s->n_busy_out++;
        s->reply_nonce = c->call_nonce; s->reply_to = from_idx; s->reply_status = AESFH_CALL_BUSY;
        return CALL_DO_SEND_BUSY;                   /* the existing call is undisturbed */
    }

    s->phase = CALL_ST_IN_RING; s->outbound = 0; s->peer_idx = from_idx;
    s->call_nonce = c->call_nonce; s->sess_nonce = c->sess_nonce; s->flags = c->flags;
    s->t_state_ms = now_ms;
    return CALL_DO_RING_START;
}

/* ── Remote: a CALL_ACK arrived. Only meaningful for an outbound call still ringing, and
 * only if it echoes that call's nonce. */
static uint16_t call_rx_ack(call_fsm *s, uint32_t now_ms, uint32_t echo_nonce, uint8_t status,
                            uint16_t from_idx)
{
    if (s->phase != CALL_ST_OUT_RING || from_idx != s->peer_idx) { s->n_stale_ack++; return 0; }
    if (echo_nonce != s->call_nonce)                              { s->n_stale_ack++; return 0; }
    if (status == AESFH_CALL_ACCEPT) {
        s->phase = CALL_ST_ACTIVE; s->t_state_ms = now_ms; s->t_voice_ms = now_ms;
        return CALL_DO_VOICE_START;
    }
    call_to_idle(s, now_ms, status == AESFH_CALL_BUSY ? CALL_END_BUSY : CALL_END_REJECTED);
    return CALL_DO_RING_STOP;
}

/* ── Remote: a CALL_END arrived. Accepted only from the peer this radio is engaged with, echoing the nonce
 * of the call actually in progress — otherwise an authentic-but-stale END would end a live call. */
static uint16_t call_rx_end(call_fsm *s, uint32_t now_ms, uint32_t echo_nonce, uint16_t from_idx)
{
    uint16_t act;
    if (s->phase == CALL_ST_IDLE || from_idx != s->peer_idx) { s->n_stale_end++; return 0; }
    if (echo_nonce != s->call_nonce)                         { s->n_stale_end++; return 0; }
    act = (s->phase == CALL_ST_ACTIVE)  ? CALL_DO_VOICE_STOP :
          (s->phase == CALL_ST_IN_RING) ? CALL_DO_RING_STOP  : 0u;
    call_to_idle(s, now_ms, CALL_END_REMOTE);
    return act;
}

/* Voice traffic seen on the active session — feeds the lost-CALL_END guard below. */
static void call_voice_seen(call_fsm *s, uint32_t now_ms)
{
    if (s->phase == CALL_ST_ACTIVE) s->t_voice_ms = now_ms;
}

/* ── Time: called from the service tick. Signed comparison so it is wrap-safe. */
static uint16_t call_tick(call_fsm *s, uint32_t now_ms)
{
    if (s->phase == CALL_ST_OUT_RING) {
        if ((int32_t)(now_ms - s->t_state_ms) >= (int32_t)CALL_RING_MS) {
            s->n_timeout++; s->reply_nonce = s->call_nonce; s->reply_to = s->peer_idx;
            call_to_idle(s, now_ms, CALL_END_TIMEOUT);
            return CALL_DO_SEND_END;                 /* tell the far end to stop ringing */
        }
    } else if (s->phase == CALL_ST_IN_RING) {
        if ((int32_t)(now_ms - s->t_state_ms) >= (int32_t)CALL_INRING_MS) {
            s->n_timeout++; s->reply_nonce = s->call_nonce; s->reply_to = s->peer_idx;
            call_to_idle(s, now_ms, CALL_END_TIMEOUT);
            return CALL_DO_SEND_END | CALL_DO_RING_STOP;
        }
    } else if (s->phase == CALL_ST_ACTIVE) {
        if ((int32_t)(now_ms - s->t_voice_ms) >= (int32_t)CALL_IDLE_MS) {
            s->n_timeout++; s->reply_nonce = s->call_nonce; s->reply_to = s->peer_idx;
            call_to_idle(s, now_ms, CALL_END_TIMEOUT);
            return CALL_DO_SEND_END | CALL_DO_VOICE_STOP;
        }
    }
    return 0;
}

/* call_wire.inc.c — the glue that makes private calls real ==========================================
 *
 * The pieces of a private call:
 *   control.h  — CALL / CALL_ACK / CALL_END on the air, authenticated per-type with replay
 *                protection and an encrypted payload (outsiders cannot see who is calling whom)
 *   ctl_msg    — the trust boundary that opens an authenticated control message
 *   call_fsm   — which transitions are legal, as a pure decision function
 *   call_accept— whose voice this radio opens for once a call is up
 * This unit connects them.
 *
 * ── The shape: the FSM decides, this performs ───────────────────────────────────────────────────
 * call_fsm returns a bitmask of actions and touches no device — that is what keeps it host-testable
 * and keeps the GUI->Radio boundary intact. Everything that actually emits, rings or opens audio
 * lives here, in one place, so there is exactly one performer of a given action.
 *
 * Note: performing a mask can key the PA. CALL / ACCEPT / REJECT / BUSY / END all go on the air as an XCH_CALL job of
 * the one control keyer (ctl_xch.inc.c), which keys on the console thread; call_do itself only requests the send. It
 * runs on t_service (call_service) or the console thread (call_rx_ctl, `call`), never from an ISR or the 1 ms tick.
 *
 * ── VOICE_START / VOICE_STOP: why this does not key on sess_nonce ─────────────────────────────
 * call_fsm's own comment says "open the voice session on sess_nonce". Doing that literally would reuse a keystream:
 * sess_nonce is fixed for the whole call, and (seed, slot, nonce) is the entire session input — so keying every over of
 * a call with it is one AES-CTR keystream reused across every over: a two-time pad, and exactly what the TX key-down
 * chokepoint (voice_keyup_fresh, voice.inc.c) exists to make impossible. That chokepoint draws a fresh CSPRNG nonce
 * per key-down and RX learns it from the in-band MI channel, so a per-call fixed nonce is not needed for either end to
 * decode.
 *
 * So sess_nonce is the call's identity, not key material. What VOICE_START actually does is arm encrypted voice for
 * the call: a private call is AES by definition (AESFH_CALL_PRIVATE), so both encryption shadows are forced on for its
 * duration and restored when it ends. The TX path is untouched and still keys fresh per PTT.
 *
 * Note: both shadows, always. g_enc_on is the live flag (the button reads it); the console walkie (cmd_dmr2) reads
 * g_pttp_enc. Setting only one is the defect check_menu_setters.py exists to catch — the screen says encrypted while
 * PTT transmits in the clear.
 *
 * Not done here: nothing opens the vocoder or routes audio. Arming encryption is not the same as cutting voice
 * through, and a call still needs PTT to transmit. */
#define MON_UNIT_CALLWIRE 1

static call_fsm g_call;
static call_cfg g_call_cfg;
static uint8_t  g_call_ready;          /* init deferred: my_idx/dmr_id are not known at boot */
static uint8_t  g_call_voice;          /* the FSM says voice should be up (see "Not done here" above) */
static uint32_t g_call_tx_fail, g_call_acts, g_call_rx_ctl_n;
/* The encryption state to put back when the call ends. g_pttp_enc is TRI-state (0xFF = keep), so
 * it is saved verbatim rather than coerced to 0/1 — restoring 0 where it was 'keep' would silently
 * change what a later PTT does. */
static uint8_t  g_call_enc_save, g_call_pttp_save, g_call_enc_held;
/* The call FSM's one clock = g_boot_ms (SysTick, never stops). Not g_menu_ms, which advances only when the panel idle
 * tick runs — frozen for the whole of a console over or listen, then jumping by the real elapsed time: call_own_over()
 * would stamp the frozen key-time value at unkey, the next call_service would see >60 s of "silence" and hang the call
 * up, so a long over or a walkie session would end the private call it was part of. */
static uint32_t call_now(void) { return g_boot_ms; }
/* the other owner of g_enc_on/g_pttp_enc (`dmr2 rx`, mode_dmr.inc.c) nests through these two */
static int  call_enc_owned(void) { return g_call_enc_held != 0u; }
static void call_enc_adopt_saved(uint8_t enc, uint8_t pttp) { if (g_call_enc_held) { g_call_enc_save = enc; g_call_pttp_save = pttp; } }
static void call_enc_saved(uint8_t *enc, uint8_t *pttp) { *enc = g_call_enc_save; *pttp = g_call_pttp_save; }
/* The one user encryption setter — menu SET_ENCRYPT, `voice enc on|off`, `ptt enc` (R-U1). While a call owns the pair
 * (VOICE_START forced AES) the choice becomes what the call restores at VOICE_STOP and the live AES stays; writing
 * g_enc_on directly would let `voice enc off` mid-call key plain inside a call and then be undone.
 * The outer owner holds the user's value. A listen takes the pair only when no call owns it (mode_dmr `call_owned0`),
 * so when both hold, the listen is the outer one: the call's save is the listen's token (what VOICE_STOP must hand back
 * to the listen) and the user's value is the listen's save. Checking the call first would show the listen's token as
 * the setting, and a change written into the call's save would make VOICE_STOP put the user's value under a listen
 * that is still running. */
static void enc_set_operator(uint8_t enc)
{
    enc = enc ? 1u : 0u;
    k_mutex_lock(&g_call_mx);     /* a VOICE_START/STOP or a listen end landing between the test and the write */
    if (g_listen_enc_held) { g_listen_enc_save = enc; g_listen_pttp_save = enc; }   /* the listen restores it */
    else if (call_enc_owned()) call_enc_adopt_saved(enc, enc);
    else { g_enc_on = enc; g_pttp_enc = enc; }
    k_mutex_unlock(&g_call_mx);
}
/* The user's choice — what the menu shows and what a save persists: the call's forced AES is not a setting, and
 * neither is a `dmr2 rx` listen's plain/enc token. The outer owner first (the listen, when both hold). */
static uint8_t enc_operator(void)
{
    if (g_listen_enc_held) return g_listen_enc_save;
    if (call_enc_owned()) return g_call_enc_save;
    return g_enc_on;
}
/* RX cut-through observability: how the accept decision actually lands on real air. */
static uint32_t g_call_lc_n, g_call_lc_bad, g_call_lc_v[4], g_call_vseen;
static uint32_t g_call_addr_priv, g_call_addr_group;  /* how each control over was addressed */

static void call_tg_follow(uint32_t tg);
/* One thread at a time in the FSM. The kernel is preemptive: g_call is stepped by call_service on t_service, by
 * call_rx_ctl from the console/idle thread's ctlm_deliver, by the RX LC hook and by the console `call` verbs — two of
 * them could interleave inside one transition (phase written by one, peer/nonce by the other). The step functions are
 * pure and short, so each runs inside the same PRIMASK section call_wire already uses (xch_crit_enter).
 * And the action is part of the step: call_do reads its operands (peer_idx, call/sess/reply nonces) from g_call, so a
 * second thread's step landing between the step and the action would send the first transition's message with the
 * second's nonce/peer, and g_call_from_rx (set by call_rx_ctl around its step) would leak into call_service's timeout
 * reply. Step + action run under g_call_mx (recursive; never held across g_bus: call_do takes no bus, so the order
 * g_bus -> g_call_mx has no reverse). The PRIMASK section stays for CALL_TOUCH, which the RX LC hook uses. */
static k_mutex g_call_mx;
#define CALL_STEP(expr) do { k_mutex_lock(&g_call_mx); { uint32_t cs_pm_ = xch_crit_enter(); uint16_t cs_act_ = (uint16_t)(expr); \
                             xch_crit_exit(cs_pm_); call_do(cs_act_); } k_mutex_unlock(&g_call_mx); } while (0)
#define CALL_TOUCH(stmt) do { uint32_t cs_pm_ = xch_crit_enter(); stmt; xch_crit_exit(cs_pm_); } while (0)

/* The one release of a call's forced AES (VOICE_STOP and the FSM's re-init). g_call_ready is cleared by `call me` and by
 * a v3 role/idx change (v3lease_idx_sync), and call_wire_init then re-inits the FSM to IDLE with no VOICE_STOP — without
 * this, AES would stay forced with no call, the menu would show the saved choice (off), and every later user change
 * would go into g_call_enc_save, never to the radio. */
static void call_voice_release(void)
{
    /* Put back exactly what was found — including 0xFF ("keep"). Guarded so a repeated STOP cannot overwrite the saved
     * state with the values forced here. */
    if (g_call_enc_held) { g_enc_on = g_call_enc_save; g_pttp_enc = g_call_pttp_save; g_call_enc_held = 0; }
    g_call_voice = 0;
}
/* This radio's own over is call activity. Fed only by RX voice LCs, the FSM's CALL_IDLE_MS "a CALL_END was lost" timeout
 * would hang up a talker doing the talking (or one over longer than 60 s) — and the next over would key plain
 * (VOICE_STOP restores the user's choice). dmr_over calls this at key and at unkey. */
static void call_own_over(void)
{
    if (g_call_ready && g_call.phase == CALL_ST_ACTIVE) CALL_TOUCH(call_voice_seen(&g_call, call_now()));
}

static void call_do(uint16_t act);   /* below: the re-init's own hang-up performs its action */
static void call_wire_init(void)
{
    if (g_call_ready) return;
    /* One thread re-inits. t_service (call_service) and the console (call_rx_ctl, `call`) both reach here when
     * g_call_ready is cleared: the second's late call_fsm_init would wipe the first's ring / ACTIVE call (a held AES with
     * no call). The whole body runs under g_call_mx (recursive; nothing below takes g_bus), re-tested inside. */
#ifndef CALL_FAULT_REINIT_UNLOCKED     /* R-C3 */
    k_mutex_lock(&g_call_mx);
    if (g_call_ready) { k_mutex_unlock(&g_call_mx); return; }
#endif
    /* A re-init mid-call hangs up first. `call me` and every v3 role write (v3lease_idx_sync) clear g_call_ready, and the
     * re-init is immediate: going to IDLE with no CALL_END sent and no notice, the peer would keep an ACTIVE call (and its
     * forced AES) until its 60 s idle timeout, and this radio's AES would drop silently.
     * The FSM is zeroed .bss before the first init, so phase is IDLE there and this does nothing at boot. */
    if (g_call.phase != CALL_ST_IDLE) {
#ifndef CALL_FAULT_REINIT_SILENT     /* R-C3 */
        ui_notify(UI_WARN, "CALL ENDED: identity changed");
        CALL_STEP(call_hangup(&g_call, call_now()));
#endif
    }
    call_voice_release();    /* a re-init is the end of any call the old FSM held */
    CALL_TOUCH(call_fsm_init(&g_call, g_my_idx));
    call_cfg_init(&g_call_cfg, rid_dmr_id());
    g_call_ready = 1;
    /* The accept list follows the talkgroup. call_cfg_init leaves ntg = 0 and call_tg_add() is the only thing that
     * raises it; call_accept's group branch loops `i < ntg`, so with an empty list every group call falls through to
     * `monitor ? MONITOR : REJECT`. The TX talkgroup (g_dmr_tg, set in the menu) and the RX accept list must be
     * connected, or group calls are rejected while this radio transmits on the same talkgroup.
     * Note: the verdict does not gate audio (see call_rx_lc), so an empty list would show only as REJECTs in `call` —
     * until the day the cut-through is switched on, when "no group audio" would be blamed on the cut-through change. */
    call_tg_follow(g_dmr_tg);
#ifndef CALL_FAULT_REINIT_UNLOCKED
    k_mutex_unlock(&g_call_mx);
#endif
}

/* The accept list follows the configured talkgroup: what is transmitted on is what is listened to,
 * which is what selecting a talkgroup means on a DMR radio. Rebuilt rather than appended so the
 * list cannot accumulate every talkgroup ever tried; counters are untouched
 * because they are evidence and a reconfiguration is not a reason to lose it. */
static void call_tg_follow(uint32_t tg)
{
    if (!g_call_ready) return;
    g_call_cfg.ntg = 0;
    (void)call_tg_add(&g_call_cfg, tg);
}
/* The whole identity, from the one place it changes in RAM (rid_save_dmr, the menu Radio ID): the accept list's own ID
 * and its talkgroup follow it — otherwise after a console `dmrid 1234 99` group calls on TG 99 and private calls to 1234
 * would come out CALL_REJECT. */
static void bandplan_identity_follow(void);   /* bandplan_store.inc.c: mastership's self id follows too */
static void call_identity_follow(void)
{
    bandplan_identity_follow();
    if (!g_call_ready) return;
    g_call_cfg.my_id = rid_dmr_id() & 0x00FFFFFFu;
    call_tg_follow(g_dmr_tg);
}

/* Emit one authenticated call message — as a request to the one control keyer (XCH_CALL, one airing, built at send time
 * inside ctlb_key_begin/end). call_do runs on whatever thread stepped the FSM — the idle tick's ctlm_deliver ("No bus" —
 * main.c), or call_service on t_service, the RTOS service thread the data-call TX chain must never run on (it has
 * rebooted the radio) — so it must not key the PA itself. A reply to a received message answers at the asker's end of
 * call, as PONG and TIMERESP do. Returns 1 when queued; a refusal at build or on the air is counted (g_call_tx_fail) —
 * a call that failed to send and a call nobody answered look identical to the user otherwise.
 * The sender's index travels with the message: a hang-up queued by a re-init runs after the caller changed g_my_idx
 * (`call me`, a v3 role write), so reading g_my_idx at send time would send the CALL_END under the new index and the
 * peer would drop it as a stale END (from_idx != peer_idx). */
static struct { uint8_t kind, status; uint16_t to_idx, from_idx; uint32_t nonce, sess; } g_call_txq;   /* PRIMASK-copied */
static uint8_t g_call_from_rx;           /* 1 while call_do runs for a received message (call_rx_ctl) */
static unsigned call_build(uint8_t *msg, uint8_t level, uint16_t try_n)
{
    size_t mlen = 0; uint8_t kind, status; uint16_t to, from; uint32_t nonce, sess, pm;
    (void)level; (void)try_n;
    pm = xch_crit_enter();
    kind = g_call_txq.kind; status = g_call_txq.status; to = g_call_txq.to_idx; from = g_call_txq.from_idx;
    nonce = g_call_txq.nonce; sess = g_call_txq.sess;
    xch_crit_exit(pm);
    if (!ctlm_enc_ready_idx(from)) { g_call_tx_fail++; return 0u; }    /* the index being sealed */
    switch (kind) {
    case AESFH_CT_CALL:
        mlen = aesfh_call_request(msg, ckey(), from, ctl_next_seq(), to, nonce, sess,
                                  (uint8_t)(AESFH_CALL_VOICE | AESFH_CALL_PRIVATE));
        break;
    case AESFH_CT_CALL_ACK:
        mlen = aesfh_call_answer(msg, ckey(), from, ctl_next_seq(), nonce, status);
        break;
    case AESFH_CT_CALL_END:
        mlen = aesfh_call_end(msg, ckey(), from, ctl_next_seq(), nonce);
        break;
    default: break;
    }
    if (!mlen || mlen > CTLB_MAX_MSG) { g_call_tx_fail++; return 0u; }
    return (unsigned)mlen;
}
static void call_sent(int ok, uint32_t air_ms, uint8_t level) { (void)air_ms; (void)level; if (!ok) g_call_tx_fail++; }
static int call_emit(uint8_t kind, uint16_t to_idx, uint32_t nonce, uint32_t sess, uint8_t status)
{
    xch_spec s; unsigned i; uint8_t *p = (uint8_t *)&s; uint32_t pm;
    if (!ctlm_enc_ready_idx(g_call.my_idx)) { g_call_tx_fail++; return 0; }   /* refused now, not after a queue (the FSM's index) */
    pm = xch_crit_enter();
    g_call_txq.kind = kind; g_call_txq.status = status; g_call_txq.to_idx = to_idx;
#ifndef CALL_FAULT_FROM_LIVE_IDX     /* R-C3 */
    g_call_txq.from_idx = g_call.my_idx;   /* the index this call's FSM was opened under (call_fsm_init) */
#else
    g_call_txq.from_idx = g_my_idx;
#endif
    g_call_txq.nonce = nonce; g_call_txq.sess = sess;
    xch_crit_exit(pm);
    for (i = 0; i < sizeof s; i++) p[i] = 0;
    s.build = call_build; s.sent = call_sent; s.tries = 1u;
    s.pwr = ctlb_level_oneshot();        /* the level ctlb_tx_message keyed at: Low under AUTO, or the fixed level */
    /* Addressing. The FSM addresses peers by net index; the air addresses them by 24-bit DMR ID. The phonebook maps the
     * two, from the peer's own authenticated statement, so an outgoing control over can be sent unit-to-unit instead of
     * broadcast to the talkgroup.
     * Note: the fallback is not decoration. A cold roster returns 0 and the message goes group, to g_dmr_tg. Anything
     * else would make call setup depend on having already heard the peer advertise, i.e. a radio that has just booted
     * could not answer a call. Both paths are counted so a bench can tell which one a measurement actually used. */
    { uint32_t peer = pb_dmrid_for_idx(to_idx);
      if (peer) { s.dst = peer;     s.group = 0u; g_call_addr_priv++; }
      else      { s.dst = g_dmr_tg; s.group = 1u; g_call_addr_group++; } }
    if (g_call_from_rx) { s.after_eoc = 1u; s.eoc_have = 1u; s.eoc_base = ctlb_msg_eoc0d(); }
    xch_request(XCH_CALL, &s);           /* one slot: a newer call message replaces an unsent one (stock's one send slot) */
    return 1;
}

/* Perform an action mask. Order matters: stop before start, and send before changing state (the reply nonce/status
 * the FSM staged belongs to the transition being left). */
static void call_do(uint16_t act)
{
    char b[UI_MSG_MAX + 1];
    if (!act) return;
    g_call_acts++;

    if (act & CALL_DO_SEND_CALL)
        call_emit(AESFH_CT_CALL, g_call.peer_idx, g_call.call_nonce, g_call.sess_nonce, 0);
    if (act & CALL_DO_SEND_ACCEPT)
        call_emit(AESFH_CT_CALL_ACK, g_call.reply_to, g_call.reply_nonce, 0, AESFH_CALL_ACCEPT);
    if (act & CALL_DO_SEND_REJECT)
        call_emit(AESFH_CT_CALL_ACK, g_call.reply_to, g_call.reply_nonce, 0, AESFH_CALL_REJECT);
    if (act & CALL_DO_SEND_BUSY)
        call_emit(AESFH_CT_CALL_ACK, g_call.reply_to, g_call.reply_nonce, 0, AESFH_CALL_BUSY);
    if (act & CALL_DO_SEND_END)
        call_emit(AESFH_CT_CALL_END, g_call.reply_to, g_call.reply_nonce, 0, 0);

    if (act & CALL_DO_RING_STOP)  ui_notify(UI_INFO, "RING STOP");
    if (act & CALL_DO_VOICE_STOP) {
        call_voice_release();            /* the one release (above) */
        ui_notify(UI_INFO, "CALL VOICE OFF");
    }
    if (act & CALL_DO_RING_START) {
        char *q = b; const char *p = "RINGING idx ";
        while (*p) *q++ = *p++;
        q = ui_u32(q, g_call.peer_idx); *q = 0;
        ui_notify(UI_WARN, b);          /* WARN: it wants the user, not just informs them */
    }
    if (act & CALL_DO_VOICE_START) {
        /* Arm encrypted voice for the call. Not keyed on sess_nonce — see the header: that would be one keystream
         * for every over of the call. TX still keys fresh per PTT through voice_keyup_fresh(); this only says the
         * call is AES. */
        if (!g_call_enc_held) { g_call_enc_save = g_enc_on; g_call_pttp_save = g_pttp_enc;
                                g_call_enc_held = 1; }
        g_enc_on   = 1u;                 /* the live flag                                   */
        g_pttp_enc = 1u;                 /* Note: and the PTT shadow: the console walkie reads this one (the button
                                          * reads g_enc_on); setting only one lets the screen and a PTT path disagree
                                          * on encryption. */
        g_call_voice = 1;
        ui_notify(UI_INFO, "CALL VOICE AES ON");
    }
}

/* Called from ctlm_deliver() once a message is authenticated. Returns 1 if it was a call message
 * (so the generic "CTL RX" notice is not also emitted for it). */
static int call_rx_ctl(uint8_t type, uint16_t from_idx, const uint8_t *msg, unsigned mlen)
{
    aesfh_call_t c;
    uint8_t  t = 0;
    uint32_t hw = 0;
    if (type != AESFH_CT_CALL && type != AESFH_CT_CALL_ACK && type != AESFH_CT_CALL_END) return 0;
    call_wire_init();
    g_call_rx_ctl_n++;
    /* Opened a second time here, deliberately. ctlm_open proved the outer message authentic;
     * aesfh_call_open is what parses this type's payload and enforces that a CALL is addressed to
     * this radio. Cheap, and it keeps the call layer's own admission rule inside the call layer. */
    if (!aesfh_call_open(msg, mlen, ckey(), g_my_idx, &t, &c, &hw)) return 1;
    k_mutex_lock(&g_call_mx);            /* g_call_from_rx belongs to this step only */
    g_call_from_rx = 1;                  /* replies wait for the asker's end of call */
    switch (t) {
    case AESFH_CT_CALL:     CALL_STEP(call_rx_call(&g_call, call_now(), &c, from_idx)); break;
    /* The ACK's verdict is c.status (aesfh_call_open puts pl[2] there). c.flags is a CALL's field and is 0 here — and
     * 0 == AESFH_CALL_ACCEPT, so reading it would put the caller into an ACTIVE call with AES forced on every REJECT and BUSY */
    case AESFH_CT_CALL_ACK: CALL_STEP(call_rx_ack (&g_call, call_now(), c.call_nonce, c.status, from_idx)); break;
    case AESFH_CT_CALL_END: CALL_STEP(call_rx_end (&g_call, call_now(), c.call_nonce, from_idx)); break;
    default: break;
    }
    g_call_from_rx = 0;
    k_mutex_unlock(&g_call_mx);
    return 1;
}

/* Timeouts. Rate-limited to ~10/s: the shortest timer here is 30 s, so a 1 ms cadence would be
 * 30,000 pointless calls per ring. Runs on t_service — call_do only requests a send (XCH_CALL); the
 * console thread's xch_service keys it. */
static void call_service(void)
{
    static uint32_t last_ms;
    /* A cleared g_call_ready (v3lease_idx_sync on every role write, `call me`) is re-inited here, at once. Waiting for the
     * next call message or `call` command (both call call_wire_init lazily), the FSM would not be ticked, its idle
     * timeout could not end the call, and a call's forced AES would stay on with no call at all. */
    if (!g_call_ready) { call_wire_init(); return; }
    if ((uint32_t)(call_now() - last_ms) < 100u) return;
    last_ms = call_now();
    CALL_STEP(call_tick(&g_call, call_now()));
}

/* ── RX cut-through: run the accept decision on every voice LC ───────────────────────────────────
 * Called from lc77_note() (sct.inc.c) on every LC burst that passes stock's slot filter. b[1] is the burst's data type
 * and the LC is b[3..11]: the frame -> LC step is call_lc_from_burst (call_accept.inc.c), tested by callhost on
 * captured lc77 bursts.
 *
 * Note: RX hot path — pure comparisons only. No bus, no device, no allocation.
 *
 * What this deliberately does not do: it does not gate audio. The RX unmute path has three stock triggers and took a
 * long investigation to get working; a wrong mute added here would be indistinguishable from RX being broken again.
 * So the verdict is computed, counted and surfaced in `call` — and the existing unmute is left exactly as it is.
 * Switching the gate on is a one-line change to be made with a radio on the bench, once the counters show the
 * verdicts are right on real air. */
static void call_rx_lc(const uint8_t *b, int n)
{
    call_lc l;
    call_verdict v;
    int r;
    /* The talker first, before the call machine's own readiness: the voice key is derived for it, whatever the accept
     * decision below says (it does not gate audio), and a call machine re-initialising must not leave the receiver
     * without its key. */
    { const uint32_t t = call_lc_talker(b, n);
      if (t) { tal_src(b[1], call_now()); dmr_rx_talker(t); } }   /* talker-at-lock, and the receive key's sender */
    if (!g_call_ready) return;
    r = call_lc_from_burst(b, n, &l);
    if (r == 0) return;                          /* PI / data / short: not an LC burst, not a bad one */
    if (r < 0) { g_call_lc_bad++; return; }
    g_call_lc_n++;
    v = call_accept(&g_call_cfg, &l);
    g_call_lc_v[(unsigned)v]++;
    /* Voice heard during an active call: feed the FSM so its 60 s "a CALL_END was lost" timeout
     * measures silence, not merely elapsed time. Without this a good long call hangs up on itself. */
    if (v != CALL_REJECT && g_call.phase == CALL_ST_ACTIVE) {
        CALL_TOUCH(call_voice_seen(&g_call, call_now()));
        g_call_vseen++;
    }
    /* Name the caller. The LC carries a 24-bit DMR ID and nothing else; the phonebook turns that into the friendly name
     * its owner asserted over the authenticated control channel (pb_label: the name, else "ID <n>" — an honest number
     * beats a name belonging to somebody else). Every LC notes it (two stores) and the main screen's receive panel shows
     * it for the whole call; there is no separate one-off notice. */
    if (v != CALL_REJECT && l.src) pb_note_caller(l.src);
}

static const char *call_phase_name(call_phase p)
{
    switch (p) {
    case CALL_ST_IDLE:     return "IDLE";
    case CALL_ST_OUT_RING: return "OUT-RING";
    case CALL_ST_IN_RING:  return "IN-RING";
    case CALL_ST_ACTIVE:   return "ACTIVE";
    }
    return "?";
}

static void v3lease_idx_sync(void);   /* v3lease_store.inc.c: idx = the v3 role */
static void cmd_call(int argc, char *argv[])
{
    const char *s = argc > 1 ? argv[1] : "";
    call_wire_init();
    /* `call me role` gives the index back to this radio's own (the boot value: the net index it holds — granted, or in
     * a net of two its v3 role): a bench override (`call me 0x11`) otherwise outlives the run. */
    if (streq(s, "me") && argc > 2 && streq(argv[2], "role")) {
        v3lease_idx_sync(); call_wire_init();
        puts_("my idx="); putdec(g_my_idx); puts_(" (the net index)\n");
    }
    else if (streq(s, "me") && argc > 2) {                  /* kept from the old `call` command */
        int o = 1; uint32_t v = parse_num(argv[2], &o);     /* HEX by default (parse_num) */
        /* Refuse an index no receiver accepts. A receiver takes a sender's index from the authenticated header and
         * checks its pseudonym for that index (aesfh_pseudonym_of), over the net's index space 0..AESFH_REG_IDX_END-1;
         * 0xFFFE and 0xFFFF are sentinels (0xFFFF = any radio). An index outside it authenticates on the transport and
         * is refused as "unknown sender" at every layer above, with nothing saying why. */
        if (o && v >= AESFH_REG_IDX_END) {
            puts_("REFUSED: idx "); putdec(v); puts_(" is outside the net's index space (0.."); putdec(AESFH_REG_IDX_END - 1u);
            puts_(") — no receiver accepts it, so this radio would be unreachable\n");
        } else if (o) { k_mutex_lock(&g_call_mx);
                 /* the same index is not an identity change (as in v3lease_idx_sync): it would hang up a live call */
                 if ((uint16_t)v != g_my_idx) { g_my_idx = (uint16_t)v; g_call_ready = 0; }
                 k_mutex_unlock(&g_call_mx); call_wire_init();
                 puts_("my idx="); putdec(v); putc_('\n');
                 /* say what it costs: encrypted control (CALL, NAME, CFG) is refused off this radio's own index */
                 if (!v3lease_assigned() || v != nid_my_idx(v3lease_role()))
                     puts_("  Warning: not this radio's net index: encrypted control (calls, names, plan) is REFUSED until `call me role`\n"); }
        else puts_("usage: call me <idx hex>\n");
    }
    else if (streq(s, "answer")) { CALL_STEP(call_answer_local(&g_call, call_now(), 1)); }
    else if (streq(s, "reject")) { CALL_STEP(call_answer_local(&g_call, call_now(), 0)); }
    else if (streq(s, "end"))    { CALL_STEP(call_hangup(&g_call, call_now())); }
    else if (streq(s, "to") && argc > 2) {
        int o = 1; uint32_t idx = parse_num(argv[2], &o);      /* HEX by default (parse_num) */
        /* a net index (as `call me`), and not this radio's own */
        if (!o || idx >= AESFH_REG_IDX_END || idx == g_my_idx) { puts_("call to: REFUSED — a peer's net index (hex, < "); puthex(AESFH_REG_IDX_END, 4);
                                                                 puts_(", not our own) — NOT keyed\n"); return; }
        if (!ctlm_seed_present()) { puts_("no seed — `pair` first\n"); return; }
        puts_("call: placing — KEYS THE PA\n");
        /* nonces from the hop counter + uptime: distinct per call, which is all the FSM needs
         * (they are call IDENTITY, not key material). */
        CALL_STEP(call_place(&g_call, call_now(), (uint16_t)idx,
                           g_hop_ctr ^ call_now(), g_hop_ctr + g_boot_ms / 1000u,
                           (uint8_t)(AESFH_CALL_VOICE | AESFH_CALL_PRIVATE)));
    }
    else {
        puts_("call: "); puts_(call_phase_name(g_call.phase));
        puts_("  me="); putdec(g_my_idx);           /* an override is visible */
        puts_("  peer="); putdec(g_call.peer_idx);
    { uint32_t d = pb_dmrid_for_idx(g_call.peer_idx);
      puts_("  peer-dmrid="); if (d) putdec(d); else puts_("UNKNOWN(group fallback)");
      puts_("\n  addressed: private="); putdec(g_call_addr_priv);
      puts_(" group=");                 putdec(g_call_addr_group); }
        puts_(" voice="); puts_(g_call_voice ? "on" : "off");
        puts_("\n  placed=");   putdec((int)g_call.n_placed);
        puts_(" answered=");    putdec((int)g_call.n_answered);
        puts_(" rejected=");    putdec((int)g_call.n_rejected);
        puts_(" busy=");        putdec((int)g_call.n_busy_out);
        puts_("\n  glare won="); putdec((int)g_call.n_glare_won);
        puts_(" yielded=");     putdec((int)g_call.n_glare_yield);
        puts_(" timeout=");     putdec((int)g_call.n_timeout);
        puts_("\n  stale ack="); putdec((int)g_call.n_stale_ack);
        puts_(" stale end=");   putdec((int)g_call.n_stale_end);
        puts_(" selfcall=");    putdec((int)g_call.n_selfcall);
        puts_("\n  rx lc=");    putdec((int)g_call_lc_n);
        puts_(" bad=");         putdec((int)g_call_lc_bad);
        puts_(" rej=");         putdec((int)g_call_lc_v[CALL_REJECT]);
        puts_(" grp=");         putdec((int)g_call_lc_v[CALL_ACC_GROUP]);
        puts_(" priv=");        putdec((int)g_call_lc_v[CALL_ACC_PRIVATE]);
        puts_(" mon=");         putdec((int)g_call_lc_v[CALL_ACC_MONITOR]);
        puts_(" vseen=");       putdec((int)g_call_vseen);
        puts_("\n  ctl rx=");   putdec((int)g_call_rx_ctl_n);
        puts_(" acts=");        putdec((int)g_call_acts);
        puts_(" txfail=");      putdec((int)g_call_tx_fail);
        puts_("\n  usage: call | call me <idx hex>|role | call to <idx> | call answer | call reject | call end"
              "   (to/answer/reject/end KEY THE PA)\n"
              "  \xe2\x9a\xa0 AES is armed for a call; the vocoder cut-through is still not wired\n");
    }
}

/* pair_wire.inc.c — carries SPAKE2 pairing elements over the control-burst transport, and runs the pairing exchange
 * (the wizard, the park and take-over, confirm/undo).
 *
 * Note: must be included after pair_policy.inc.c (the window/attempt rules + the frame codec),
 *   ctl_burst_tx.inc.c (emission), ctl_msg.inc.c (so the RX fork sits in one place) and ctl_xch.inc.c (every pairing
 *   frame is keyed there). Console thread; pair_rx_frame runs from ctlm_deliver and only requests xch jobs.
 *
 * ── Pairing shares the transport and bypasses the trust boundary — by design
 * Every other control message is opened by aesfh_ctrl_open, which authenticates under the shared
 * root. A pairing frame cannot be: the root is the thing pairing exists to establish, so there is
 * nothing to authenticate under yet. The SPAKE2 elements are public and go in the clear; that is
 * correct PAKE usage, not a shortcut (pair_policy.inc.c states the same).
 *
 * So the policy is the only control. SPAKE2 gives an attacker at most one password guess per active
 * interaction, so a 6-digit code is sound only while the radio refuses to keep answering: closed by
 * default, user-opened, time-boxed, attempt-limited, locked out on abuse. Every inbound frame
 * goes through pair_offer() before a single crypto operation runs.
 *
 * ── How RX tells the two apart
 * Both arrive as reassembled bytes. A pairing frame is exactly PAIR_FRAME_LEN and carries magic 'P''A', a
 * version, a kind and a 4-byte SHA-256 checksum — pair_frame_parse() rejects anything else outright.
 * So the fork is: try pair_frame_parse first; if it declines, hand the bytes to the authenticated
 * path. A control message cannot masquerade as a pairing frame (it would have to collide with the
 * magic and the checksum), and a pairing frame is never fed to aesfh_ctrl_open.
 *
 * Note: the length is fixed, not the delivered length. The transport delivers whole blocks, so a
 * 61-byte frame (v2) arrives padded. pair_frame_parse requires len == PAIR_FRAME_LEN exactly, so
 * it is called with the frame length, never with what the transport handed up. Passing the delivered
 * length would reject every real frame. */
#define MON_UNIT_PAIRWIRE 1
#include "pairwiz.h"     /* the wizard status this unit publishes */

#ifndef MON_UNIT_PAIRPOL
#error "pair_wire.inc.c must be included AFTER pair_policy.inc.c"
#endif
#if !defined(MON_HOST_BUILD)
static pair_pend g_pend;                          /* confirm-or-undo state (pair_decide, near the end) */
#endif
/* The finish acts on the pend through these two (firmware: defined at the end of this file; pairwirehost
 * defines its own before including it, so the test sees every commit and undo the wizard makes). */
static int  pair_pending(void);
static int  pair_decide(int yes);
#ifndef MON_UNIT_CTLXCH
#error "pair_wire.inc.c must be included AFTER ctl_xch.inc.c (every pairing frame is keyed there)"
#endif

static pair_state g_pairst;
static uint32_t g_pw_rx, g_pw_refused, g_pw_tx, g_pw_txfail, g_pw_badframe;
static uint32_t g_pw_dup;   /* the joiner's REPLY heard again after this initiator already loaded from it */
/* Note: 0xFF, not 0: PAIR_ACCEPT is 0, so a zero-initialised "last action" would read as ACCEPT on a radio
 * that has never received a single frame. A sentinel outside the enum makes "nothing arrived" say so. */
#define PAIR_ACTION_NONE 0xFFu
static uint8_t  g_pw_last_action = PAIR_ACTION_NONE;

static void pair_wire_init(void) { pair_pol_init(&g_pairst); }

/* forward: the interactive flow lives at the bottom of this file, the RX fork above it */
static int  pair_complete(const uint8_t peer[PAIR_ELEM_LEN], const uint8_t *peer_tag);
static void pair_confirm_start(void);
/* fwd: bandplan_wire.inc.c, same TU, included later. Only functions cross units
 * here, and pairing has no business reaching into the plan's state — it names an intent. */
static int  bpw_pair_master_push(uint32_t peer);   /* 1 = a plan handover was started */
static int  bpw_pair_handover_state(void);         /* 0 none / 1 running / 2 delivered / 3 failed */
static int  bpw_pair_handover_noclock(void);       /* it failed because the clock is not set */
static void bpw_pair_handover_abort(void);         /* a failed/cancelled pairing stops the handover it started */
static void bpw_pair_refused_clear(void);          /* the handover refusal ends with the pairing */
static void tsw_sync_soon(void);   /* fwd: timesync_wire.inc.c (included later) — the joiner syncs to its new master */

/* Pairing parks the radio — it must not hop while it pairs.
 * Pairing is the one operation that cannot use the hop sequence, by definition: the sequence is derived from the root
 * seed and pairing is what establishes that seed. A radio with an FH range armed that hopped through a pairing window
 * would wander off mid-exchange using its own range and its own pre-pairing seed; two radios doing that pair only if
 * they happen to coincide.
 * Note: a deadline, not a flag. A flag that leaks leaves the radio permanently un-hopping, and a park that outlives
 * pairing is indistinguishable from FH being broken. The window is the policy's own PAIR_WINDOW_MS plus a margin, so
 * even if every clear below were deleted the radio resumes hopping on its own. pair_complete() clears it anyway.
 * Parking alone stops the radios drifting apart; the common channel is the pairing channel below. */
/* The pairing channel — shown and editable, a fixed default (440.000 MHz), the same on both radios by the users' own
 * reading. Pairing cannot use the hop sequence, so the two radios must meet on a channel they can both name without
 * sharing anything yet. A channel computed from the date was rejected: two radios whose clocks sit on different days —
 * a new radio whose RTC was never set, or any two near midnight — would compute different channels and miss each other
 * silently, with nothing on the glass saying which channel either was on.
 * Warning: this is not a secret and must never be treated as one. The firmware is plaintext and unsigned; the channel
 * is on the screen. It buys rendezvous, not secrecy. The security is SPAKE2 with the 6-digit code, which is designed
 * to be safe on a channel the attacker knows. Do not let a later change lean on this for confidentiality. */
#define PAIR_CH_DEFAULT_KHZ 440000u   /* the default pairing channel — inside the calibrated UHF window */
static uint32_t g_pair_ch_khz = PAIR_CH_DEFAULT_KHZ;   /* the pairing channel the next exchange uses (RAM: default each boot) */
static uint32_t g_pair_park_ch;                        /* the channel the current park is on (0 = not parked) — frozen at arm */
/* the channel a parked radio is on: net_active_khz (rtc_hop.inc.c) answers it while pair_hop_parked() */
static uint32_t pair_park_channel(void) { return g_pair_park_ch ? g_pair_park_ch : g_pair_ch_khz; }

/* Pairing takes the radio over for the exchange — and gives all of it back.
 * The exchange runs in DMR, on Colour Code 1, Time Slot 1, with hopping paused (the park, above), on the pairing
 * channel — whatever the radio was set to — and when it ends, by any exit (done, fail, cancel, timeout, the joiner's
 * linger running out, the user leaving DMR), the mode, channel, colour code and slot come back. Without it a radio in
 * FM would refuse, and two radios on different Cc or slots would simply never hear each other.
 * The rules, and why each is one:
 *   · One snapshot, taken once (pair_take_begin). A re-pair inside the joiner's linger is already taken over:
 *     snapshotting again would record Cc 1 as "the user's" and give that back (the same rule as the park's home channel).
 *   · One give-back (pair_give_back), and it lives inside pair_park_clear — the park's one end — so no exit path can
 *     miss it. The keyed-over hold in pair_park_clear holds the give-back with it (the over keyed on Cc 1 finishes on
 *     Cc 1).
 *   · A save during the take-over stores the user's values, not the borrowed ones (pair_keep_*): the pairing itself
 *     saves the key mid-take-over (pair_decide -> radio_cfg_store_key), and store-on-change can fire too — either would
 *     persist DMR / Cc 1 / Slot 1 over the user's settings for good.
 *   · A user change during the take-over is what comes back (pair_*_set_operator): the menu's Cc / Time Slot write the
 *     snapshot while it is held, as a private call does for encryption — a menu edit is never reverted. */
#define PAIR_TAKE_CC 1u               /* Colour Code 1 for the exchange */
#define PAIR_TAKE_TS 1u               /* ...and Time Slot 1 */
typedef struct { uint8_t on, mode, cc, ts; } pair_take_t;
static pair_take_t g_ptake;
static uint32_t g_ptake_n, g_ptake_back, g_ptake_to_fm, g_ptake_switch_fail;   /* `pair` prints them */
static struct { uint8_t pend, role; uint32_t code, t0; } g_pair_start;   /* a start held for the switch to DMR (pair_start_via_dmr) */
static uint8_t pair_keep_mode(void) { return g_ptake.on ? g_ptake.mode : g_mode; }
static uint8_t pair_keep_cc(void)   { return (uint8_t)((g_ptake.on ? g_ptake.cc : g_dmr_cc) & 0x0Fu); }
static uint8_t pair_keep_ts(void)   { return g_ptake.on ? g_ptake.ts : g_dmr_ts; }
/* the menu's Cc, through the take-over: both shadows (`ptt arm` re-applies g_pttp_cc; check_menu_setters reads this body) */
static void pair_cc_set_operator(uint8_t cc)
{
    cc &= 0x0Fu;
    if (g_ptake.on) g_ptake.cc = cc; else g_dmr_cc = cc;
    g_pttp_cc = cc;
}
static void pair_ts_set_operator(uint8_t ts) { ts = (uint8_t)(ts == 2u ? 2u : 1u); if (g_ptake.on) g_ptake.ts = ts; else g_dmr_ts = ts; }
static void pair_rx_follow(void);   /* below: re-arm the DMR receive when its colour code moved (not under a call) */
static void settings_defer(uint8_t id, uint32_t v);   /* settings_apply.inc.c (later): a mode change, performed by settings_service */
static int  settings_mode_settled(void);              /* settings_apply.inc.c (later): no mode change queued or running */
static void pair_take_begin(void)
{
    if (g_ptake.on) return;                                  /* one snapshot (a re-pair inside the linger keeps it) */
    g_ptake.mode = g_mode; g_ptake.cc = (uint8_t)(g_dmr_cc & 0x0Fu); g_ptake.ts = g_dmr_ts;
    g_ptake.on = 1u; g_ptake_n++;
}
/* the exchange's own settings: called by the park when it tunes the pairing channel (DMR by then) */
static void pair_take_apply(void)
{
#ifndef PAIR_FAULT_TAKE_KEEPS_CC         /* R-C3: pairwirehost t_take_over FAILS */
    g_dmr_cc = PAIR_TAKE_CC;
#endif
#ifndef PAIR_FAULT_TAKE_KEEPS_TS         /* R-C3 */
    g_dmr_ts = PAIR_TAKE_TS;
#endif
}
static void pair_give_back(void)
{
    if (!g_ptake.on) return;
#ifndef PAIR_FAULT_GIVEBACK_KEEPS_TAKE   /* R-C3: pairwirehost t_take_over FAILS */
    g_dmr_cc = g_ptake.cc; g_dmr_ts = g_ptake.ts;
#endif
    g_ptake.on = 0u; g_ptake_back++;
    /* it came from FM and is in (or still on its way into) the DMR the pairing asked for: back to FM, through the same
     * deferred mode change as the menu's Mode row (settings_service -> hw_set_mode; the FM entry tunes the user's channel).
     * The request overwrites a switch to DMR that has not run yet (it becomes a no-op: already FM) and follows one that is
     * running. Out of DMR and settled = the user chose a mode themselves, and that choice stands. */
#ifndef PAIR_FAULT_GIVEBACK_STAYS_DMR    /* R-C3 */
    if (g_ptake.mode == MODE_ANALOG && (g_mode == MODE_DMR || !settings_mode_settled())) {
        settings_defer(SET_MODE, 1u); g_ptake_to_fm++; return; }
#endif
    if (g_mode == MODE_DMR) pair_rx_follow();               /* the colour code moved back: the receiver follows it now */
}

#define PAIR_PARK_MARGIN_MS 5000u
static uint32_t g_pair_park_until = 0u;   /* xch_now() deadline; 0 = not parked */
static uint32_t g_pair_parks     = 0u;    /* how many times the radio parked (reported by `pair`) */
static uint32_t g_pair_park_khz  = 0u;    /* the frequency to put back when the park ends */
static void pair_park_arm(uint32_t now_ms)
{
    g_pair_park_until = now_ms + PAIR_WINDOW_MS + PAIR_PARK_MARGIN_MS;
    if (!g_pair_park_until) g_pair_park_until = 1u;   /* 0 means "not parked" — never land on it */
    g_pair_parks++;
    /* and meet on the shared channel. Saved first: pairing is a detour, not a channel change, and a radio left on the
     * pairing channel after pairing would be stranded off its own.
     * ...once. A pairing started while a park is still in force (a re-pair inside the joiner's linger, or the initiator's
     * finish window) is already on the pairing channel: saving g_cur_khz there would make it "home", and the expiry would
     * leave the radio on it for good. g_pair_park_khz is non-zero exactly while a park is held (pair_park_clear zeroes
     * it), so the first save — the real home — stands. */
#ifndef PAIRW_FAULT_PARK_RESAVE
    if (!g_pair_park_khz)
#endif
        g_pair_park_khz = g_cur_khz;
    pair_take_begin();                 /* the snapshot of what comes back (once) — before anything is borrowed */
    { uint32_t rv = g_pair_ch_khz;     /* the user's pairing channel */
      g_pair_park_ch = rv;             /* frozen for this park: an edit mid-exchange cannot move the radio off its peer */
      puts_("pair: rendezvous "); putdec(rv); puts_(" kHz (the pairing channel) — DMR Cc ");
      putdec(PAIR_TAKE_CC); puts_(" Slot "); putdec(PAIR_TAKE_TS); puts_(", hopping paused until it ends\n");
      pair_take_apply();               /* Cc 1 / Slot 1 for the exchange */
      /* The park takes the bus itself. It is reached from the menu (settings_drain, which holds no bus) and from the RX
       * fork (the idle tick), not only from a console command — a bare rf_tune here would be a bus-less AT1846S write
       * from the button. g_bus is re-entrant: a console caller already holding it is unaffected.
       * ...and the band's receive map, as the restore does: the pairing channel may be in the other band, and a VHF home
       * parked with the VHF 0x33/0x34 DSP block would listen for the offer on the wrong one. */
      k_mutex_lock(&g_bus); { const uint32_t from = g_cur_khz; (void)rf_tune(rv);
#ifndef PAIR_FAULT_ARM_NO_BANDMAP     /* R-C3 */
      dmr_rx_band_landed(from);
#endif
      } k_mutex_unlock(&g_bus); }
    /* the receive follows Cc 1 now: the joiner listens for the offer from here, and an arm still on the user's colour
     * code would hear the carrier and decode nothing until the onset re-arm (dmr_rx_arm_stale) caught it a beacon later */
#ifndef PAIR_FAULT_TAKE_NO_REARM     /* R-C3: pairwirehost t_take_over FAILS */
    pair_rx_follow();
#endif
}
static void pair_park_clear(void)
{
    /* No restore under a keyed over. The expiry is reached from fh_hop_tick inside the keyed relay loop, and rf_tune
     * holds no drive: an over keyed after a pairing (the initiator stays parked to the window's end, the joiner lingers)
     * would be re-tuned — possibly across bands — with PE5/PE6 up and DAC0 at the over's APC, then air the rest of the
     * over from an RX-configured chip. While keyed the park is expired now and held; the first pass after the un-key
     * restores it (pair_hop_parked).
     * The out-of-DMR drop comes first: an FM over keyed while the park is cleared (a cancel) would take the keyed branch
     * below and leave the park pending, to restore the DMR home over whatever channel the radio next entered DMR on. */
#ifndef PAIR_FAULT_PARK_RETUNES_OFF_DMR     /* R-C3 */
    if (g_mode != MODE_DMR) { g_pair_park_until = 0u; g_pair_park_khz = 0u; g_pair_park_ch = 0u; pair_give_back(); return; }
#endif
#ifndef PAIR_FAULT_RESTORE_KEYED     /* R-C3 */
    if (g_tx_active && g_pair_park_until) { uint32_t n = xch_now(); g_pair_park_until = n ? n : 1u; return; }   /* the give-back holds too */
#endif
    g_pair_park_until = 0u; g_pair_park_ch = 0u;
    /* Out of DMR the park's home is not this unit's to restore (handled above: the mode entry has tuned the radio for its
     * own mode, and restoring the DMR home would put an FM receiver there with another band's analog profile).
     * Home first, always — also for a radio going back to FM: the variable and the synthesizer must agree in the window
     * before settings_service performs the mode change (the FM entry then tunes the user's channel itself). */
    if (g_pair_park_khz) { k_mutex_lock(&g_bus); { const uint32_t from = g_cur_khz; (void)rf_tune(g_pair_park_khz);
#ifndef PAIR_FAULT_RESTORE_NO_BANDMAP     /* R-C3 */
                           dmr_rx_band_landed(from);
#endif
                           } k_mutex_unlock(&g_bus);
                           g_pair_park_khz = 0u; g_pair_park_restored++; }   /* callers re-read g_cur_khz */
#ifndef PAIR_FAULT_PARK_NO_GIVEBACK     /* R-C3: pairwirehost t_take_over FAILS */
    pair_give_back();                   /* the one give-back: Cc, slot, and (from FM) the mode */
#endif
}
/* Called from fh_hop_tick (mode_dmr.inc.c, included earlier — hence the fwd decl there). */
static int pair_hop_parked(void)
{
    if (!g_pair_park_until) return 0;
    if ((int32_t)(xch_now() - g_pair_park_until) >= 0) {
        if (g_tx_active) return 1;             /* the keyed over stays where it keyed; restored after the un-key */
        pair_park_clear(); return 0;           /* expired: also restores */
    }
    return 1;
}
/* The same question for the panel, read-only: pair_hop_parked() performs an expired park's restore (rf_tune under g_bus,
 * then pair_give_back's re-arm) — radio work, which the UI thread must never do (R-U2, R-U3); ui_gather reaches this via
 * bfh_enabled(). The radio's own callers still run the restore. */
static int pair_hop_parked_peek(void)
{
    return g_pair_park_until && (g_tx_active || (int32_t)(xch_now() - g_pair_park_until) < 0);
}
/* The net the channel key is for (rtc_hop.inc.c ckey): while a pairing has parked the radio, the pairing channel (Cc 1
 * — what both radios share whatever their own channels); otherwise the channel's (hop_net). Read-only. */
static uint32_t key_net(void){
    /* R-C3: check_hop_slot pins it (else the proofs / plan handover would go under each radio's own channel's key) */
    if (pair_hop_parked_peek()) return (pair_park_channel() << 4) | (uint32_t)PAIR_TAKE_CC;
    return hop_net();
}
static uint8_t  g_pair_have_code;
static uint32_t g_pair_session;
/* Beacon-while-listening convergence state. The transport delivers the SPAKE2 offer byte-exact and the joiner derives
 * the root, but a single REPLY can be missed by an initiator whose receiver is cold after airing. So the initiator
 * beacons (air offer -> warm listen -> repeat) and the joiner re-replies idempotently to each repeat offer on the same
 * session, so the beaconing initiator eventually catches one. */
static uint8_t  g_pair_init_loaded;               /* the initiator loaded a root from a REPLY (beacon stop) */
static uint8_t  g_pair_replied;                   /* the joiner has aired a REPLY for g_pair_reply_session */
static uint32_t g_pair_reply_session;             /* the session it replied to */
static uint8_t  g_pair_reply_elem[PAIR_ELEM_LEN]; /* the joiner's REPLY element, for the idempotent re-reply */
static uint8_t  g_pair_reply_tag[PAIR_TAG_LEN];   /* ...and its key-confirmation proof ('B') */

/* ══ Key confirmation — the radios check the code themselves ═════════════════════════════════════════════════════
 * SPAKE2 alone gives each side a key; it does not tell either side that the other derived the same one. A mistyped
 * code that slipped past the 8-bit session tag (1 in 256), or an impostor guessing the code, would leave the two radios
 * on different keys, silently. So each side proves it holds the key (RFC 9382's key confirmation, with this project's
 * labels): tag = HMAC-SHA256(root, label|who|session|flags), first 16 bytes. The joiner's proof rides its REPLY; the
 * initiator checks it before it loads anything, so a wrong code fails there, cleanly, with nothing changed and one
 * guess spent. The initiator's proof rides the CONFIRM frame (and, implicitly, every message it seals under the new
 * root — pair_peer_proved).
 * The root is already bound to the transcript (spake2_finish salts its HKDF with T_A|T_B), so the tag need not repeat
 * the elements. It reveals nothing about the root: it is a MAC under it, of a public string.
 * Distinct labels per side, so one side's proof can never be reflected back as the other's.
 * And the frame's flags byte (the role byte; on the CONFIRM bit0 = "a hop plan follows"): covered only by the unkeyed
 * pair_sum, anyone on the air could flip it and recompute the sum — 0->1 would leave the joiner waiting for a plan that
 * never came (it undoes) while the initiator saved, a silent split; 1->0 would make the joiner save before the plan
 * arrived. Label v2: a v1 build's proofs do not verify here, which fails a mixed-build pairing at the REPLY check,
 * cleanly, with nothing changed. The joiner's 'B' proof covers 0 (its REPLY's role byte carries nothing). */
#define PAIR_KC_INITIATOR 'A'
#define PAIR_KC_JOINER    'B'
static void pair_kc_tag(uint8_t out[PAIR_TAG_LEN], const uint8_t root[32], uint8_t who, uint32_t session, uint8_t flags)
{
    static const char L[] = "AESFH/pair/kc/v2";
    uint8_t m[sizeof L - 1u + 6u], h[32];
    unsigned i, k = 0;
    for (i = 0; i < sizeof L - 1u; i++) m[k++] = (uint8_t)L[i];
    m[k++] = who;
    m[k++] = (uint8_t)session; m[k++] = (uint8_t)(session >> 8); m[k++] = (uint8_t)(session >> 16); m[k++] = (uint8_t)(session >> 24);
#ifdef PAIR_FAULT_KC_NO_FLAGS             /* R-C3: the flags are not bound -> pairwirehost FAILS */
    (void)flags; m[k++] = 0u;
#else
    m[k++] = flags;
#endif
    hmac_sha256(root, 32u, m, k, h);
    for (i = 0; i < PAIR_TAG_LEN; i++) out[i] = h[i];
    aesfh_wipe(h, sizeof h);
}
/* constant-time: the compare must not say how many leading bytes matched */
static int pair_tag_eq(const uint8_t *a, const uint8_t *b)
{
    uint8_t d = 0;
    for (unsigned i = 0; i < PAIR_TAG_LEN; i++) d |= (uint8_t)(a[i] ^ b[i]);
#ifdef PAIR_FAULT_TAG_ANY                 /* R-C3: accept any proof -> pairwirehost t_kc FAILS */
    d = 0;
#endif
    return d == 0;
}

/* ══ The wizard's state — what this radio publishes about the exchange (pairwiz.h; R-U2: the radio owns it, the panel
 * reads it). Every RX-side event only records (found / matched / plan_done); every decision — commit, undo, give up —
 * is taken by pair_service() on the console thread, so a flash write never runs on the RX service thread and never
 * mid-call. ═════════════════════════════════════════════════════════════════════════════════════════════════════ */
/* how long the finish may take once the keys are agreed: the plan handover is up to 3 messages under stock's ARQ,
 * 5 tries x 7.5 s each (ctl_burst_tx.inc.c), so 112.5 s worst case — plus margin. */
#define PAIR_FINISH_MS   150000u
/* the joiner stays on the pairing channel this long after it has saved: the plan's last chunk still owes the initiator
 * an ACK, which goes at the end of the call — and an ACK aired on the joiner's new hop channel is never heard. */
#define PAIR_LINGER_MS    20000u
/* the joiner re-airs its REPLY this often while it waits for the initiator's proof: each repeat makes the initiator
 * re-air its CONFIRM, so a lost CONFIRM costs one period, not the pairing. */
#define PAIR_REREPLY_MS   12000u
/* With no plan to hand over, the initiator's only evidence that the joiner has its CONFIRM is the joiner falling
 * silent: a joiner still waiting re-airs its REPLY every PAIR_REREPLY_MS, and each repeat re-airs the CONFIRM
 * (pair_rx_frame). So the initiator saves only after a full re-reply period (+ margin for one airing) with no repeat.
 * Saving as soon as its two CONFIRM airings were done would, if both were lost, leave the joiner re-replying to an
 * initiator that had already finished (no longer in PWZ_PLAN, so no re-CONFIRM); the joiner would time out and undo:
 * a split pair. */
#define PAIR_CONF_QUIET_MS (PAIR_REREPLY_MS + 3000u)
static uint32_t g_pwz_conf_t;            /* xch_now() of the last CONFIRM job start (initiator) */
static pair_wiz_view g_pwz;
static uint32_t g_pwz_deadline;          /* xch_now() at which the current step gives up */
static uint32_t g_pwz_sess_rej0;         /* SESSION refusals when this attempt began (a radio on another code) */
static uint32_t g_pwz_next_rereply;      /* xch_now() for the joiner's next REPLY repeat */
static uint8_t  g_pair_root[32];         /* the key this exchange derived — checks the peer's proof; wiped at the end */
static uint8_t  g_pair_conf_flags;       /* the CONFIRM's role byte: bit0 = a hop plan follows */
static uint32_t g_pwz_badtag, g_pwz_done, g_pwz_failed;   /* proofs refused; pairings finished either way */
/* the joiner has verified the initiator's CONFIRM — the only thing that says whether a plan follows. Any other proof
 * (a sealed message: the plan's advert, or the master's time reply) shows the peer holds the key but not what is still
 * coming, so the joiner neither saves on it nor stops re-replying. */
static uint8_t  g_pwz_conf_seen;
static uint8_t g_pwz_plan_refused;      /* the joiner refused the handed-over plan (pair_plan_refused) */
static const char *pb_name_for_dmrid(uint32_t dmr_id);   /* phonebook.inc.c (included earlier): NULL = unknown */

static int  pwz_active(void) { return g_pwz.step >= PWZ_OFFER && g_pwz.step <= PWZ_PLAN; }
/* Pairing traffic stays on the ladder while the exchange runs and while a joiner that saved still lingers on the pairing
 * channel — its last ACKs for the plan are sent there, after its wizard already says DONE. Keyed by pwz_active() alone,
 * those ACKs climbed Very Low..Turbo, the initiator heard none (overloaded side by side), gave up on the handover and
 * undid — a split pair. No side effect (pair_hop_parked clears). */
/* the joiner's linger: DONE, still parked on the rendezvous for the initiator's late plan ACKs (one predicate, two readers) */
static int  pwz_lingering(void)
{
    return g_pwz.step == PWZ_DONE && g_pwz.role == 1 && g_pair_park_until && (int32_t)(g_pair_park_until - xch_now()) > 0;
}
static int  pair_low_power(void)
{
    if (pwz_active()) return 1;
#ifndef PAIRW_FAULT_LINGER_NOT_LOW           /* R-C3: the joiner's lingering ACKs back on the normal ramp -> pairwirehost FAILS */
    if (pwz_lingering()) return 1;
#endif
    return 0;
}
/* A mode change is refused while the pairing's outcome is being decided. Once the two radios are in CONFIRM / PLAN — or
 * the joiner lingers for the plan's late ACKs — each side's save depends on hearing the other, and out of DMR neither
 * hears: a joiner that left before the CONFIRM would undo while a no-plan initiator read the silence as "CONFIRM
 * received" and saved (a two-generals split, which can only shrink, never close). So the radio stays in DMR until it is
 * decided ("PAIRING IN PROGRESS"); Cancel stays available and is the way out. OFFER/LISTEN has nothing loaded: leaving
 * still ends it. Every user path that leaves DMR asks this first (hw_set_mode, `ptt arm`, `audio rx`, `hw arx`). A
 * retune is refused in the same phases: pair_retune_refused, below. */
static uint32_t g_pair_mode_refused;
static int  pair_deciding(void) { return g_pwz.step == PWZ_CONFIRM || g_pwz.step == PWZ_PLAN || pwz_lingering(); }
static int  pair_mode_change_refused(uint8_t mode)
{
    if (mode == MODE_DMR || g_mode != MODE_DMR) return 0;          /* not leaving DMR */
#ifndef PAIRW_FAULT_MODE_CHANGE_ALLOWED      /* R-C3 */
    if (!pair_deciding()) return 0;
#else
    return 0;
#endif
    g_pair_mode_refused++;
    puts_("REFUSED: pairing in progress — the radio stays in DMR until it is decided (`pair cancel` to stop it)\n");
    ui_notify(UI_WARN, "PAIRING IN PROGRESS");
    return 1;
}
/* A retune is refused for the same reason, in the same phases. The channel knob, the menu's Frequency row, `rf freq` and
 * `ptt arm`'s profile frequency would otherwise move a radio off the channel its peer is on while each side's save
 * depends on hearing the other — the same split by a different door.
 * khz = the target (0 = a channel change whose frequency is not one number, e.g. a hop-range preset). Re-asserting the
 * channel the radio is already on is no retune. Askers: radio_set_channel_khz and chan_select (channels.inc.c — the
 * knob, the menu, `chan`), `ptt arm` (main.c). */
static uint32_t g_pair_retune_refused;
static int  pair_retune_refused(uint32_t khz)
{
    if (khz && khz == g_cur_khz) return 0;                          /* not moving */
#ifndef PAIRW_FAULT_RETUNE_ALLOWED           /* R-C3 */
    if (!pair_deciding()) return 0;
#else
    return 0;
#endif
    g_pair_retune_refused++;
    puts_("REFUSED: pairing in progress — the radio stays on this channel until it is decided (`pair cancel` to stop it)\n");
    ui_notify(UI_WARN, "PAIRING IN PROGRESS");
    return 1;
}
/* This joiner is being enrolled into `src`'s net. While a joiner's exchange runs, the plan its pairing peer hands over is
 * the new net's plan — it must be adopted whatever version this radio last held (bandplan_wire.inc.c). Otherwise a
 * split pairing that left a joiner at v23.0 would make the retry fail forever: the retry's initiator bumps itself to
 * v23.0 again (bp_force_master: term+1 from its own term), and the joiner sees "same version, different digest", flags
 * PLAN MISMATCH and drops the chunk. Same for any joiner that was once master of another net at a higher term. Only the
 * peer, and only while the exchange runs (not the linger: its plan has arrived). */
static int  pair_joining_from(uint32_t src)
{
    return g_pwz.role == 1u && pwz_active() && g_pwz.peer != 0u && src == g_pwz.peer;
}
static void pwz_set(uint8_t step, uint8_t fail) { g_pwz.step = step; g_pwz.fail = fail; g_pwz.gen++; }
static void pwz_begin(uint8_t step, uint8_t role)
{
    uint32_t gen = g_pwz.gen;
    { unsigned i; uint8_t *p = (uint8_t *)&g_pwz; for (i = 0; i < sizeof g_pwz; i++) p[i] = 0; }
    g_pwz.gen = gen; g_pwz.role = role; g_pwz_conf_seen = 0; g_pwz_plan_refused = 0;
    g_pwz_deadline = xch_now() + PAIR_WINDOW_MS;
    g_pwz_sess_rej0 = g_pairst.n[PAIR_REJ_SESSION];
    pwz_set(step, PWZF_NONE);
}
/* A refusal before a wizard runs is shown through the wizard (its FAIL screen), and only when none is live: a refusal
 * that returned before pwz_begin would leave the panel on "Starting..." (gen never moved). A helper, so the refusal
 * blocks stay brace-free for the gates that read them. */
static void pwz_refuse(uint8_t step, uint8_t role, uint8_t why)
{
    if (pwz_active()) return;
    /* nor over a joiner's linger: pwz_begin zeroes its DONE state, and pair_low_power() reads that state to keep the
     * lingering plan ACKs on the ladder — they would climb the full ramp (a split-pair cause) */
#ifndef PAIRW_FAULT_REFUSE_ENDS_LINGER     /* R-C3 */
    if (pair_low_power()) return;
#endif
    pwz_begin(step, role); pwz_set(PWZ_FAIL, why);
}
static void pwz_peer(uint32_t id)
{
    const char *n = id ? pb_name_for_dmrid(id) : 0;
    unsigned i = 0;
    g_pwz.peer = id;
    if (n) for (; n[i] && i < PWZ_NAME_MAX; i++) g_pwz.name[i] = n[i];
    g_pwz.name[i] = 0;
}

/* Measure how long a pairing frame takes to air — the beacon's listen is derived from it, never guessed. A fixed 2500 ms
 * listen against a frame that takes ≈4-5 s to air cannot contain one (and the header is the first thing on the air), so
 * the initiator misses every REPLY head and its reassembler reports `hdrs=0 got=0 parked=0` — which reads as a dead
 * receiver and is really a stopwatch. So the transmitter times itself here, and pair_listen_ms() sizes the listen from
 * the measurement. */
static uint32_t g_pair_air_ms;          /* ms the last pairing frame took to air (measured, per frame) */

/* Pairing keys nothing itself. The frames it airs are ctl_xch jobs, built at send time and keyed by xch_service() on
 * the console thread inside ctlb_key_begin/end — the menu, the console and the RX fork only request them (ctl_xch.inc.c
 * gives the reasons).
 * Power: pairing is done with the radios side by side, so more power only overloads the peer. Every pairing over rides
 * the pairing ladder — fractions of this radio's own Very Low, cycling per airing (txpower.h): Very Low and Low
 * overloaded the peer side by side once stock's receive band word was restored after every unkey (measured). It
 * bypasses the policy — `ctl pwr` does not move it. */
#define PAIR_PWR XCH_PWR_PAIR
/* The measured airtime comes from the engine's own stopwatch (k_ticks — no DWT span, so no 35.8 s wrap to hold). */
/* this radio's pairing airings so far (reset when it arms): the next short job (a reply, a confirm) starts its
 * pairing-ladder rungs here, so across repeated offers the replies sweep every rung, not just the first two. */
static uint8_t g_pair_rung_n;
/* where this radio's pairing ladder stands: a reply/confirm job (rung0), an ACK (+ its repeat) and a handover send
 * (+ its step) all continue from here, so each climbs only while it goes unanswered (txpower.h pair_pl1's sweeps). */
static uint8_t pair_rung_base(void) { return g_pair_rung_n; }
/* The peer answered: hold the window that was heard. Pull the count back to the start of the sweep the last airing was
 * in, so the next job keys there (not one window louder) and climbs again only if it goes unanswered. */
static void pair_answered(void)
{
#ifndef PAIRW_FAULT_ANSWER_KEEPS_CLIMBING      /* R-C3: an answer leaves the count climbing -> pairwirehost FAILS */
    if (g_pair_rung_n) g_pair_rung_n = (uint8_t)(((unsigned)(g_pair_rung_n - 1u) / PAIR_RUNGS) * PAIR_RUNGS);
#endif
}
static void pair_sent(int ok, uint32_t air_ms, uint8_t level)
{
    (void)level;
#ifndef PAIRW_FAULT_RUNG_RESTARTS            /* R-C3: every reply re-airs the first two rungs -> pairwirehost FAILS */
    g_pair_rung_n++;
#endif
    g_pair_air_ms = air_ms;
    if (ok) g_pw_tx++; else g_pw_txfail++;
}

/* The listen that must follow every offer — the offer job's gap. It has to contain, end to end: this radio's own
 * receiver re-arm after the offer, the joiner's turnaround, one whole reply, and a spare re-airing — the
 * joiner airs its reply PAIR_RB_AIRS times, PAIR_RB_GAP_MS apart, so a missed first airing still lands.
 * Each of the first three costs at most one airing, hence 4x + two gaps.
 * Note: not a guessed constant: every term is either measured (g_pair_air_ms, pair_sent above) or is the
 * joiner's own reply gap. The 5000 ms fallback is only reachable before anything has aired.
 * The upper clamp stops a slow airing stretching a listen past a large part of the pairing window
 * (PAIR_WINDOW_MS). */
#define PAIR_BEACON_ITER_MAX_MS 30000u   /* offer + listen */
#define PAIR_BEACON_LISTEN_MIN_MS 8000u  /* below this a listen cannot hold a reply at any airtime */
/* The joiner's reply airings. One per offer is one too few (the initiator could still be re-arming from its own
 * offer); twelve jam the joiner's own receiver for ~58 s through the handover. Two: the first for an initiator
 * already listening, the second for one still re-arming. The gap runs from the end of an airing (the engine's one
 * meaning of "gap"); one airing outlasts 1500 ms, so a gap from the start would put the two back to back. */
#define PAIR_RB_AIRS     2u
#define PAIR_RB_GAP_MS  1500u
static uint32_t pair_air_est(void) { return g_pair_air_ms ? g_pair_air_ms : 5000u; }
static uint32_t pair_listen_ms(void)
{
    uint32_t air  = pair_air_est();
    uint32_t want = air * 4u + PAIR_RB_GAP_MS * 2u;
    uint32_t room = (air + PAIR_BEACON_LISTEN_MIN_MS < PAIR_BEACON_ITER_MAX_MS)
                  ? (PAIR_BEACON_ITER_MAX_MS - air) : PAIR_BEACON_LISTEN_MIN_MS;
    if (want > room) want = room;
    if (want < PAIR_BEACON_LISTEN_MIN_MS) want = PAIR_BEACON_LISTEN_MIN_MS;
    return want;
}
static uint32_t pair_reply_gap(void) { return PAIR_RB_GAP_MS; }

/* The offer — the initiator's armed element, built at send time. 0 (retire) once nothing is armed. */
static unsigned pair_build_offer(uint8_t *m, uint8_t level, uint16_t try_n)
{
    (void)level; (void)try_n;
    if (g_pake_role != 0 || !g_pair_have_code) return 0u;
    return (unsigned)pair_frame_build(m, PAIR_KIND_OFFER, g_pair_session, 0u, g_pake.T, 0);
}
/* The reply — the joiner's stored element. Idempotent (same session, same T_B, same K), so airing it again
 * commits nothing new; it only gives the initiator another clean chance to catch it. */
static unsigned pair_build_reply(uint8_t *m, uint8_t level, uint16_t try_n)
{
    (void)level; (void)try_n;
    if (!g_pair_replied) return 0u;
    return (unsigned)pair_frame_build(m, PAIR_KIND_REPLY, g_pair_reply_session, 1u, g_pair_reply_elem, g_pair_reply_tag);
}

/* The offer beacon — one shape for the menu and the console (R-U1): {air OFFER -> listen sized from the measured
 * airtime} until a root loads or the budget ends. Every listen here is preceded by the offer that provokes the reply it
 * waits for (the joiner re-replies idempotently to each repeat — pair_rx_frame's BUSY branch); a listen with nobody
 * talking (an offer on one command and a listen on the next, or a listen shorter than one airing) catches nothing.
 * The receive is the RX service's, in the background — the job only keys; nothing here listens. */
static uint32_t g_pair_offer_end;            /* xch_now() at which the beacon's budget runs out */
static int pair_offer_stop(void)
{
    if (g_pair_init_loaded) return 1;                    /* caught the REPLY: done */
    if (g_pake_role != 0 || !g_pair_have_code) return 1; /* nothing armed any more (a failure, a new pairing) */
    /* never key an offer that cannot be listened behind (fault-injected on t_beacon): the offer only exists to provoke
     * the reply the listen after it catches. */
    return (int32_t)(g_pair_offer_end - xch_now()) < (int32_t)(pair_air_est() + PAIR_BEACON_LISTEN_MIN_MS);
}
static void pair_offer_start(uint32_t budget_ms)
{
    xch_spec s;
    unsigned i; uint8_t *p = (uint8_t *)&s;
    uint32_t park;
    for (i = 0; i < sizeof s; i++) p[i] = 0;
    s.build = pair_build_offer; s.stop = pair_offer_stop; s.gap = pair_listen_ms; s.sent = pair_sent;
    s.dst = g_dmr_tg; s.group = 1u; s.pwr = PAIR_PWR;
    s.tries = 0xFFFFu;                                   /* bounded by the budget (stop), not a count */
    g_pair_init_loaded = 0;                              /* a fresh convergence for this beacon */
    g_pair_offer_end = xch_now() + budget_ms;
    /* The park must cover the whole beacon. Expiring mid-beacon it would restore the saved frequency and walk the
     * initiator off the pairing channel while the joiner was still replying at it — a partial that looks like a link
     * problem and is really a timer. Still a deadline, never permanent. */
    park = g_pair_offer_end + PAIR_PARK_MARGIN_MS;
    if (g_pair_park_until && (int32_t)(park - g_pair_park_until) > 0) g_pair_park_until = park ? park : 1u;
    xch_request(XCH_PAIR_OFFER, &s);
}
/* The joiner's reply — PAIR_RB_AIRS airings, requested from the RX fork, keyed on the console thread. The engine's
 * standoff means the first one waits for the offer's call to end (ctlb_key_begin refuses while a call is being
 * received) — the same turnaround the ARQ's ACK makes. */
static void pair_reply_start(void)
{
    xch_spec s;
    unsigned i; uint8_t *p = (uint8_t *)&s;
    for (i = 0; i < sizeof s; i++) p[i] = 0;
    s.build = pair_build_reply; s.gap = pair_reply_gap; s.sent = pair_sent;
    s.dst = g_dmr_tg; s.group = 1u; s.pwr = PAIR_PWR;
    s.rung0 = g_pair_rung_n;                             /* continue round the pairing ladder */
    s.tries = (uint16_t)PAIR_RB_AIRS;
    xch_request(XCH_PAIR_REPLY, &s);
}

/* ── The RX fork. Returns 1 if these bytes were a pairing frame (handled or refused — either way the
 * authenticated path must not see them), 0 to pass them on to aesfh_ctrl_open.
 *
 * Note: returns 1 even when the policy refuses. A refused pairing frame is still a pairing frame; handing
 * it to the authenticated path would just produce a spurious CMAC rejection and muddy that counter. */
static int pair_rx_frame(const uint8_t *buf, unsigned len, uint32_t now_ms)
{
    uint8_t kind, role, elem[PAIR_ELEM_LEN], tag[PAIR_TAG_LEN];
    uint32_t session;
    pair_action a;

    if (len < PAIR_FRAME_LEN) return 0;                    /* too short to be one */
    if (!pair_frame_parse(buf, PAIR_FRAME_LEN, &kind, &session, &role, elem, tag)) return 0;

    g_pw_rx++;
    /* The initiator's proof. Not a guess at the code (it carries no element and runs no SPAKE2), so it does not go
     * through the attempt policy: it is checked against the key this exchange derived, on this radio's own session,
     * while it waits for it — anything else is a stray and is dropped. A proof that does not verify is counted, never
     * acted on: this radio's REPLY proof already convinced the initiator, so a bad one here is not the initiator. */
    if (kind == PAIR_KIND_CONFIRM) {
        if (g_pwz.role == 1 && (g_pwz.step == PWZ_CONFIRM || g_pwz.step == PWZ_PLAN) && session == g_pair_reply_session) {
            uint8_t want[PAIR_TAG_LEN];
            pair_kc_tag(want, g_pair_root, PAIR_KC_INITIATOR, session, role);   /* over the flags it carries */
            if (pair_tag_eq(want, tag)) {
                if (!g_pwz_conf_seen) { g_pwz_conf_seen = 1; g_pwz.matched = 1; g_pwz.plan_follows = (uint8_t)(role & 1u); g_pwz.gen++; pair_answered(); }
            } else g_pwz_badtag++;
        } else g_pw_dup++;
        return 1;
    }
    a = pair_offer(&g_pairst, now_ms, session);            /* policy first, crypto after */
    g_pw_last_action = (uint8_t)a;
    /* Re-reply to a repeat offer. Once this joiner has replied and completed, it is AWAIT_CONFIRM, so pair_offer
     * returns BUSY for the same session's repeat offers — each one means the initiator has not caught the REPLY yet, so
     * request the reply airings again (the xch job). Gated to BUSY on this session, so a genuinely new/foreign exchange
     * still refuses. */
    if (a == PAIR_REJ_BUSY && kind == PAIR_KIND_OFFER && g_pair_replied
        && session == g_pair_reply_session) {
        pair_reply_start();
        return 1;
    }
    /* The initiator's mirror of that: the joiner airs its REPLY twice (PAIR_RB_AIRS), and an initiator that already
     * loaded from the first is AWAIT_CONFIRM, so the second reads BUSY. It is the same, idempotent frame on this
     * session — a duplicate, not a refusal (counted as such, never shown as "PAIR REFUSED: BUSY" after a pairing that
     * worked). */
    if (a == PAIR_REJ_BUSY && kind == PAIR_KIND_REPLY && g_pair_init_loaded && session == g_pair_session) {
        g_pw_dup++;
        /* a repeat REPLY while finishing means the joiner has not had this radio's proof yet: air the CONFIRM again */
        if (g_pwz.role == 0 && g_pwz.step == PWZ_PLAN && !xch_busy(XCH_PAIR_CONFIRM)) pair_confirm_start();
        return 1;
    }
    if (a != PAIR_ACCEPT) {
        g_pw_refused++;
        { char b[UI_MSG_MAX + 1]; char *q = b; const char *m =
              (a == PAIR_REJ_CLOSED)  ? "PAIR REFUSED: CLOSED"  :
              (a == PAIR_REJ_EXPIRED) ? "PAIR REFUSED: EXPIRED" :
              (a == PAIR_REJ_LOCKED)  ? "PAIR REFUSED: LOCKED"  :
              (a == PAIR_REJ_SESSION) ? "PAIR REFUSED: SESSION" : "PAIR REFUSED: BUSY";
          while (*m) { *q++ = *m++; }
          *q = 0; ui_notify(UI_WARN, b); }
        return 1;
    }
    /* Accepted — drive the exchange. Defined below; declared here because the RX fork sits above
     * the interactive flow in this file. */
    if (!g_pair_have_code) {                       /* window open with no code armed: cannot proceed */
        g_pw_badframe++; ui_notify(UI_WARN, "PAIR NO CODE"); return 1;
    }
    /* the frame's kind must be the one this radio's role expects — an OFFER heard by an initiator (two radios both
     * started) or a REPLY heard by a joiner is not this exchange's next step. Dropped, not a spent guess. */
    if ((kind == PAIR_KIND_OFFER) != (g_pake_role == 1)) { g_pw_badframe++; return 1; }
    if (kind == PAIR_KIND_OFFER) {
        /* This radio is the joiner. Capture its element for the reply, complete with theirs (the peer element is here
         * now) — which also computes its proof — then request the reply airings: the xch job keys them on the console
         * thread. */
        { unsigned i; for (i = 0; i < PAIR_ELEM_LEN; i++) g_pair_reply_elem[i] = g_pake.T[i]; }
        g_pair_reply_session = g_pair_session;
        if (pair_complete(elem, 0)) { g_pair_replied = 1; pair_reply_start(); }
    } else {                                       /* PAIR_KIND_REPLY: this radio is the initiator */
        if (pair_complete(elem, tag)) { g_pair_init_loaded = 1; pair_answered(); }   /* caught it and it proved the key — the beacon ends */
    }
    return 1;
}

/* ═══ The interactive flow ═════════════════════════════════════════════════════════════════════
 * `pair auto`          initiator: draw a 6-digit code, show it, open the window, air an OFFER
 * `pair join <code>`   joiner:    type the code shown on the initiator
 * `pair confirm`       both:      confirm a pairing awaiting its answer (the wizard decides by itself)
 *
 * ── The session is derived from the code, not exchanged
 * pair_offer() binds an exchange to a session id so two pairings happening nearby cannot cross. The
 * joiner cannot learn that id from the air before it needs it — checking a session carried in the
 * frame would let any frame claim any session and defeat the binding. Both sides already share one
 * secret at this point: the 6-digit code. So session = SHA-256("aesfh-pair-session"|code), truncated,
 * which both compute independently, with no extra exchange and nothing to spoof. A radio pairing on
 * a different code lands on a different session and is refused as PAIR_REJ_SESSION.
 * Warning: only 8 bits of it go on the air. The id rides every OFFER/REPLY in the clear, and the code is only 10^6
 * values: with 32 bits an eavesdropper could hash every code in well under a second and recover the code from one
 * offer — turning SPAKE2's online-guessing bound (PAIR_MAX_ATTEMPTS per window) into a certain, silent
 * man-in-the-middle. 8 bits leave ~3,906 codes consistent with what was heard, so an attacker still has 5 guesses in
 * ~3,906 per window; two nearby pairings on different codes collide 1 in 256, and the collision is caught by key
 * confirmation. (Standard PAKE trade: never publish a verifier of the password; any deterministic tag wide enough to
 * be unique is wide enough to brute-force.)
 *
 * ── Why the crypto is not duplicated here
 * spake2_start / spake2_finish / pair_loaded already exist and are wired to `pair pw` / `pair fin`.
 * This drives those. A second SPAKE2 call path would be a second thing to get wrong, and the
 * hand-driven commands stay available as the fallback when the air is not cooperating. */

#define PAIR_CODE_DIGITS 6u
static uint8_t  g_pair_code[PAIR_CODE_DIGITS + 1];   /* ASCII, NUL-terminated — SPAKE2's password */
static uint8_t  g_pair_is_initiator;

static uint32_t pair_session_from_code(const uint8_t *code, unsigned n)
{
    static const char TAG[] = "aesfh-pair-session";
    uint8_t buf[32], h[32];
    unsigned i, k = 0;
    for (i = 0; i < sizeof TAG - 1u && k < sizeof buf; i++) buf[k++] = (uint8_t)TAG[i];
    for (i = 0; i < n && k < sizeof buf; i++) buf[k++] = code[i];
    sha256(buf, k, h);
    return (uint32_t)h[0];                 /* 8 bits only — see the header above */
}

static void pair_code_str(uint32_t code, uint8_t out[PAIR_CODE_DIGITS + 1])
{
    unsigned i;
    for (i = PAIR_CODE_DIGITS; i-- > 0; ) { out[i] = (uint8_t)('0' + (code % 10u)); code /= 10u; }
    out[PAIR_CODE_DIGITS] = 0;
}

/* Arm one side. role 0 = initiator (A), 1 = joiner (B). Returns 1 on success. */
static int pair_arm(uint32_t code, int role, uint32_t now_ms)
{
    uint8_t x[32];
    if (!gen_scalar32(x)) return 0;                     /* a weak draw never becomes a pairing key */
    pair_code_str(code, g_pair_code);
    g_pair_session = pair_session_from_code(g_pair_code, PAIR_CODE_DIGITS);
    if (!pair_open_window(&g_pairst, now_ms, g_pair_session)) { aesfh_wipe(x, sizeof x); return 0; }   /* refused: locked out */
    pair_park_arm(now_ms);          /* stop hopping for the window — see pair_park_arm() */
    spake2_start(&g_pake, role, g_pair_code, (size_t)PAIR_CODE_DIGITS, x);
    aesfh_wipe(x, sizeof x);                             /* the scalar lives in g_pake; no stack copy */
    g_pake_role = role;
    g_pair_rung_n = 0u;                                  /* a new pairing starts at the ladder's first rung */
    g_pair_have_code = 1; g_pair_is_initiator = (uint8_t)(role == 0);
    g_pair_init_loaded = 0; g_pair_replied = 0;   /* fresh beacon-convergence state per pairing */
    xch_cancel(XCH_PAIR_REPLY);                    /* no stale reply airings into a new pairing */
    return 1;
}

/* The initiator's CONFIRM — PAIR_RB_AIRS airings of its proof, like the joiner's reply (and re-requested by every
 * repeat REPLY, pair_rx_frame). Keyed on the console thread by ctl_xch. */
static uint32_t pair_confirm_gap(void) { return PAIR_RB_GAP_MS; }
static unsigned pair_build_confirm(uint8_t *m, uint8_t level, uint16_t try_n)
{
    static const uint8_t ZERO[PAIR_ELEM_LEN];
    uint8_t tag[PAIR_TAG_LEN]; unsigned n;
    (void)level; (void)try_n;
    if (g_pwz.role != 0 || g_pwz.step != PWZ_PLAN) return 0u;     /* the exchange ended: nothing to prove */
    pair_kc_tag(tag, g_pair_root, PAIR_KC_INITIATOR, g_pair_session, g_pair_conf_flags);
    n = (unsigned)pair_frame_build(m, PAIR_KIND_CONFIRM, g_pair_session, g_pair_conf_flags, ZERO, tag);
    aesfh_wipe(tag, sizeof tag);
    return n;
}
static void pair_confirm_start(void)
{
    xch_spec s;
    unsigned i; uint8_t *p = (uint8_t *)&s;
    for (i = 0; i < sizeof s; i++) p[i] = 0;
    s.build = pair_build_confirm; s.gap = pair_confirm_gap; s.sent = pair_sent;
    s.dst = g_dmr_tg; s.group = 1u; s.pwr = PAIR_PWR;
    /* The CONFIRM continues the ladder, like the REPLY. Each repeat REPLY means the joiner has not had this proof, so the
     * CONFIRM it re-airs must be one rung on — and every PAIR_RUNGS airings one window louder. Without rung0 every CONFIRM
     * keys rungs 0-1 of window 0, pinning the proof at the bottom while the rest of the exchange climbs past it: measured
     * at High, the joiner decoded no CONFIRM at all, never became proven, and re-replied every PAIR_REREPLY_MS — each
     * re-reply re-airing the same two quiet rungs. */
#ifndef PAIRW_FAULT_CONFIRM_RESTARTS     /* R-C3: every CONFIRM re-airs the ladder's first two rungs -> pairwirehost FAILS */
    s.rung0 = g_pair_rung_n;
#endif
    s.tries = (uint16_t)PAIR_RB_AIRS;
    xch_request(XCH_PAIR_CONFIRM, &s);
    g_pwz_conf_t = xch_now();            /* the no-plan save waits a quiet re-reply period from here */
}

/* Stop everything this radio is doing for the exchange (it does not touch the pend — the finish does). */
static void pair_stop_all(void)
{
    xch_cancel(XCH_PAIR_OFFER); xch_cancel(XCH_PAIR_REPLY); xch_cancel(XCH_PAIR_CONFIRM);
    g_pake_role = -1; g_pair_have_code = 0; g_pair_replied = 0;
    if (g_pairst.phase == PAIR_OPEN) g_pairst.phase = PAIR_IDLE;          /* close the window: no more offers taken */
    aesfh_wipe(g_pair_root, sizeof g_pair_root);
    aesfh_wipe(g_pair_reply_tag, sizeof g_pair_reply_tag);
    aesfh_wipe(&g_pake, sizeof g_pake);   /* the SPAKE2 secret scalar must not outlive the pairing in RAM */
#ifndef PAIRW_FAULT_REFUSAL_OUTLIVES   /* R-C3: the refusal survives the pairing -> pairwirehost FAILS */
    bpw_pair_refused_clear();             /* the handover refusal ends with the pairing */
#endif
    aesfh_wipe(g_pwz.code, sizeof g_pwz.code);                            /* a finished pairing shows no code */
    aesfh_wipe(g_pair_code, sizeof g_pair_code);   /* the SPAKE2 password itself */
    /* ...and an armed `pair pub` scalar: a finished or cancelled wizard must not leave it armed for a later `pair x` */
#ifndef PAIRW_FAULT_FINISH_KEEPS_KEX     /* R-C3 */
    if (g_kex_have) { aesfh_wipe(g_kex_priv, sizeof g_kex_priv); g_kex_have = 0; }
#endif
}

/* The one finish. ok=1: this radio saves (pair_decide(1) — key, role, the deferred plan). ok=0: whatever the exchange
 * put in use comes back out (pair_decide(0)), so "nothing was changed" is true. Then the park: a joiner that saved
 * lingers on the pairing channel (the plan's last ACK is still owed), anything else goes home now. */
static void pwz_finish(int ok, uint8_t fail)
{
    /* a pairing that did not succeed must not keep handing the plan over under the key it is about to give back: the
     * joiner would open it, adopt it and save — a split pair (one side paired, the other undone). */
#ifndef PAIR_FAULT_NO_HO_ABORT            /* R-C3: keep handing the plan over after a cancel -> pairwirehost FAILS */
    if (!ok && g_pwz.role == 0) bpw_pair_handover_abort();
#endif
    if (pair_pending()) (void)pair_decide(ok);
    else if (g_pairst.phase == PAIR_AWAIT_CONFIRM) (void)pair_confirm(&g_pairst, ok);   /* close the policy's state */
    pair_stop_all();
    /* the joiner's linger is for ACKs it can still air: out of DMR nothing airs and nothing expires the park
     * (pair_hop_parked runs only from DMR paths), so a save out of DMR must not re-arm a park the next DMR entry would
     * restore over the channel the user chose */
#ifndef PAIRW_FAULT_LINGER_OFF_DMR     /* R-C3 */
    if (ok && g_pwz.role == 1 && g_pair_park_until && g_mode == MODE_DMR) {
#else
    if (ok && g_pwz.role == 1 && g_pair_park_until) {
#endif
        g_pair_park_until = xch_now() + PAIR_LINGER_MS;
        if (!g_pair_park_until) g_pair_park_until = 1u;
    } else pair_park_clear();
    if (ok) g_pwz_done++; else g_pwz_failed++;
    g_pwz.left_ms = 0;
    pwz_set(ok ? PWZ_DONE : PWZ_FAIL, ok ? PWZF_NONE : fail);
}

/* A failed exchange before anything was loaded: one guess spent (the policy may now lock out), nothing to undo. */
static void pair_fail_attempt(uint8_t fail)
{
    pair_result(&g_pairst, xch_now(), 0);                /* a failed attempt counts toward the limit */
    pwz_finish(0, g_pairst.phase == PAIR_LOCKED ? PWZF_LOCKED : fail);
}

/* Complete the exchange from a peer element. peer_tag = the joiner's proof (this radio is the initiator), or 0 (it is
 * the joiner: it computes its own proof for the reply). Returns 1 when this radio holds the new root, in use but unsaved. */
static int pair_complete(const uint8_t peer[PAIR_ELEM_LEN], const uint8_t *peer_tag)
{
    uint8_t root[32];
    int initiator = (g_pake_role == 0);
    if (g_pake_role < 0) return 0;
    if (spake2_finish(root, &g_pake, g_pake_role, peer) != 0) {   /* a malformed element */
        pair_fail_attempt(PWZF_MISMATCH);
        return 0;
    }
    if (initiator) {
        /* Check the joiner's proof before loading anything. A different code gives a different root, so the tag cannot
         * verify: the wrong code is caught here, nothing is put in use, and one guess is spent. */
        uint8_t want[PAIR_TAG_LEN];
        pair_kc_tag(want, root, PAIR_KC_JOINER, g_pair_session, 0u);
        if (!peer_tag || !pair_tag_eq(want, peer_tag)) {
            g_pwz_badtag++;
            aesfh_wipe(root, sizeof root);
            pair_fail_attempt(PWZF_MISMATCH);
            return 0;
        }
    } else {
        pair_kc_tag(g_pair_reply_tag, root, PAIR_KC_JOINER, g_pair_session, 0u);   /* this radio's proof, for every REPLY */
    }
    pair_result(&g_pairst, xch_now(), 1);
    { unsigned i; for (i = 0; i < 32u; i++) g_pair_root[i] = root[i]; }
    pair_loaded(root);                                   /* g_hseed = root, in use; the pend keeps the previous one */
    /* Pairing assigns the v3 role: initiator 0, joiner 1 — the same asymmetry as the master below. Without it two freshly
     * paired radios both sit at the default 0 and draw the same v3 IV_0 sequence; dmr_over refuses an encrypted v3 over
     * until a role is assigned. A failed write is already a fault (E-0602) inside v3lease_set_role. (An undo puts the
     * previous role back: pair_decide.)
     * Immediately after the root goes in use (pair_loaded has already snapshotted the previous role for an undo): set
     * after the plan push, whose bandplan_save (a flash erase) leaves a window, a preempting t_service could seal CFG /
     * NAME adverts under the new key with the old index — possibly the peer's. */
    v3lease_set_role((uint8_t)(initiator ? 0u : 1u));
    aesfh_wipe(root, sizeof root);
    /* the initiator completes on the joiner's REPLY and the joiner on the initiator's OFFER, both inside
     * pair_rx_frame <- ctlm_deliver, so g_ctlb_rx.src is the other radio's DMR id. */
    pwz_peer(g_ctlb_rx.src);
    g_pwz.found = 1;
    /* The seed is only half the net. The hop channel is f(seed, time, range), so pairing must also settle the range or
     * two correctly-paired radios hop apart and neither can tell (measured: 440025 vs 440075). The initiator is master;
     * the handover is addressed to the joiner and runs under ARQ. It is a step of the pairing: PAIRED means it arrived. */
    if (initiator) {
        g_pwz.matched = 1;                               /* its proof verified above */
        g_pwz.plan_follows = (uint8_t)(bpw_pair_master_push(g_ctlb_rx.src) ? 1u : 0u);
        g_pair_conf_flags = g_pwz.plan_follows;
    }
    /* the joiner now belongs to the initiator's net, whose master is the time authority: sync to it now
     * (a background exchange — it waits for the channel to go quiet, i.e. for the pairing's own traffic). */
    if (!initiator) tsw_sync_soon();
    /* Do not unpark here. The seed is valid now, but the exchange is not over: pairing is over when the peer holds the
     * root too — and the joiner still owes the initiator a REPLY at this point. A joiner that unparked here would air its
     * replies on the channel derived from the brand-new seed (measured: 275 kHz away) while the initiator listened on the
     * pairing channel — "the initiator is deaf", with a receiver that was fine. net_active_khz() routes the reply to the
     * pairing channel only while parked.
     * Nothing leaks: the park is a deadline (PAIR_WINDOW_MS + margin) and pair_hop_parked() clears+restores on expiry.
     * The failure path above still clears immediately — a failed exchange owes the peer nothing.
     * And the park covers the whole finish — the proofs and the plan handover are exchanged on the pairing channel too,
     * and both radios still need it after the window that armed it has closed. Still a deadline. */
    g_pair_park_until = xch_now() + PAIR_FINISH_MS + PAIR_PARK_MARGIN_MS;
    if (!g_pair_park_until) g_pair_park_until = 1u;
    g_pwz_deadline = xch_now() + PAIR_FINISH_MS;
    g_pake_role = -1;
    if (initiator) { pwz_set(PWZ_PLAN, PWZF_NONE); pair_confirm_start(); }
    else           { g_pwz_next_rereply = xch_now() + PAIR_REREPLY_MS; pwz_set(PWZ_CONFIRM, PWZF_NONE); }
    return 1;
}

/* RX-side evidence, recorded only (pair_service decides). */
static void pair_peer_proved(uint32_t src)
{
    if (g_pwz.role != 1 || g_pwz.step != PWZ_CONFIRM || g_pwz.matched) return;
    if (g_pwz.peer && src != g_pwz.peer) return;          /* another radio of the new net cannot exist yet */
    g_pwz.matched = 1; g_pwz.gen++;      /* proven — but not "a plan follows": only the CONFIRM says that */
}
/* the joiner refused the initiator's plan (bandplan_wire.inc.c withheld its ACK): nothing more can come, so it fails
 * now instead of waiting out PAIR_FINISH_MS — the initiator's ARQ is giving up on the same evidence. */
static void pair_plan_refused(void)
{
    if (g_pwz.role != 1 || (g_pwz.step != PWZ_CONFIRM && g_pwz.step != PWZ_PLAN)) return;
#ifndef PAIR_FAULT_REFUSAL_IGNORED         /* R-C3: the joiner waits out the deadline after a refusal -> pairwirehost FAILS */
    g_pwz_plan_refused = 1u;
#endif
    g_pwz.gen++;
}
/* the joiner adopted the initiator's plan (bandplan_wire.inc.c, after its own digest + anti-rollback checks) */
static void pair_plan_arrived(int saved)
{
    if (g_pwz.role != 1 || (g_pwz.step != PWZ_CONFIRM && g_pwz.step != PWZ_PLAN)) return;
    g_pwz.matched = 1; g_pwz.plan_follows = 1; g_pwz.plan_done = 1; g_pwz.gen++;   /* it opened under the new root */
    if (!saved) g_pwz.save_failed = 1u;     /* the DONE screen says "in use, not saved" for the plan too */
}

/* The wizard's clock — from the console thread's idle tick, beside xch_service(). Every give-up and every commit is
 * decided here. A commit or an undo writes flash (IRQs off ~30 ms a page), so neither runs while the radio is keyed or
 * receiving — the same rule as a menu Save; it runs on the first quiet pass. */
/* The save already decided. Leaving DMR ends a live wizard with an undo — except one whose peer has committed: a joiner
 * holding the plan it ACKed (the initiator saved on that ACK) or a CONFIRM with no plan to follow, and an initiator whose
 * handover was ACKed (the joiner adopted it). Undoing those would split the pair. The no-plan initiator is undone —
 * nothing tells it the CONFIRM arrived. */
static int pwz_save_decided(void)
{
#ifndef PAIRW_FAULT_MODE_UNDOES_DECIDED     /* R-C3 */
    if (g_pwz.role == 1)
        return !g_pwz_plan_refused && (g_pwz.plan_done || (g_pwz_conf_seen && !g_pwz.plan_follows));
    return g_pwz.step == PWZ_PLAN && g_pwz.plan_follows && bpw_pair_handover_state() == 2;
#else
    return 0;
#endif
}
/* Out of DMR: end the wizard. OFFER/LISTEN has nothing loaded and writes no flash, so it ends on the next unkeyed pass
 * (an FM squelch held open must not keep it alive). A decision that may write flash still waits for a quiet pass. */
static void pwz_leave_dmr(void)
{
    if (g_tx_active) return;
#ifndef PAIRW_FAULT_OFFER_WAITS_QUIET     /* R-C3 */
    if (g_pwz.step == PWZ_OFFER || g_pwz.step == PWZ_LISTEN) { pwz_finish(0, PWZF_MODE); return; }
#endif
    if (radio_rx_call_active()) return;
    if (pwz_save_decided()) { if (g_pwz.role == 0) g_pwz.plan_done = 1u; pwz_finish(1, PWZF_NONE); }
    /* a handover that had already failed says why, as in DMR — not "needs DMR" */
#ifndef PAIRW_FAULT_HO_FAIL_AS_MODE     /* R-C3 */
    else if (g_pwz.role == 0 && g_pwz.step == PWZ_PLAN && g_pwz.plan_follows && bpw_pair_handover_state() == 3)
#ifndef PAIRW_FAULT_NOCLOCK_AS_PLAN     /* R-C3 */
        pwz_finish(0, bpw_pair_handover_noclock() ? PWZF_NOCLOCK : PWZF_PLAN);
#else
        pwz_finish(0, PWZF_PLAN);
#endif
#endif
    else pwz_finish(0, PWZF_MODE);
}
static void pair_start_service(void);   /* below: the held FM->DMR start */
static void pair_service(void)
{
    /* a start waiting for the switch to DMR (runs in any mode) — first, before the step clock is read: a start it runs
     * sets a fresh deadline, and a stale one read before it would judge the brand-new offer timed out (NOPEER) on the
     * same pass (pairwirehost t_take_fm checks it) */
    pair_start_service();
    uint32_t now = xch_now();
    int32_t left = (int32_t)(g_pwz_deadline - now);
    if (!pwz_active()) return;
    g_pwz.left_ms = left > 0 ? (uint32_t)left : 0u;
    /* A pairing is a DMR exchange: out of DMR this radio neither sends (the exchange engine closes its jobs unsent) nor
     * hears. The no-plan initiator's "CONFIRM done + a quiet re-reply period" would then pass with nothing aired and it
     * would save, while the joiner — never sent the CONFIRM — timed out and undid: a split pair. Leaving DMR ends the
     * wizard, undone, on both (pwz_leave_dmr keeps a save already decided). */
#ifndef PAIRW_FAULT_WIZ_SURVIVES_MODE     /* R-C3 */
    if (g_mode != MODE_DMR) { pwz_leave_dmr(); return; }
#endif
    switch (g_pwz.step) {
    case PWZ_OFFER: case PWZ_LISTEN:
        if (left <= 0)
            pwz_finish(0, (g_pwz.role == 1 && g_pairst.n[PAIR_REJ_SESSION] != g_pwz_sess_rej0) ? PWZF_OTHERCODE : PWZF_NOPEER);
        break;
    case PWZ_CONFIRM:                                    /* the joiner, waiting for the initiator's CONFIRM */
        if (g_pwz_plan_refused) {                        /* the plan came and this radio refused it */
            if (!g_tx_active && !radio_rx_call_active()) pwz_finish(0, PWZF_PLAN);
            break;
        }
        if (g_pwz.plan_done || (g_pwz_conf_seen && !g_pwz.plan_follows)) {   /* nothing more is coming: save */
            if (!g_tx_active && !radio_rx_call_active()) pwz_finish(1, PWZF_NONE);
            break;
        }
        if (g_pwz_conf_seen) { g_pwz_deadline = now + PAIR_FINISH_MS; pwz_set(PWZ_PLAN, PWZF_NONE); break; }
        if (left <= 0) { if (!g_tx_active && !radio_rx_call_active()) pwz_finish(0, PWZF_LOST); break; }
        if ((int32_t)(now - g_pwz_next_rereply) >= 0 && !xch_busy(XCH_PAIR_REPLY)) {
            pair_reply_start(); g_pwz_next_rereply = now + PAIR_REREPLY_MS;
        }
        break;
    case PWZ_PLAN:
        if (g_tx_active || radio_rx_call_active()) break;   /* a decision may write flash: not mid-call */
        if (g_pwz.role == 0) {
            int h = g_pwz.plan_follows ? bpw_pair_handover_state()
                  : (xch_busy(XCH_PAIR_CONFIRM) || (uint32_t)(now - g_pwz_conf_t) < PAIR_CONF_QUIET_MS) ? 1 : 2;   /* the no-plan quiet period */
#ifdef PAIR_FAULT_NOPLAN_NO_QUIET         /* R-C3: save the moment the CONFIRM airings end -> pairwirehost t_wizard FAILS */
            if (!g_pwz.plan_follows) h = xch_busy(XCH_PAIR_CONFIRM) ? 1 : 2;
#endif
#ifdef PAIR_FAULT_COMMIT_EARLY            /* R-C3: commit without waiting for the plan -> pairwirehost t_wizard FAILS */
            h = 2;
#endif
            if (h == 2)      { g_pwz.plan_done = (uint8_t)g_pwz.plan_follows; pwz_finish(1, PWZF_NONE); }
            else if (h == 3) pwz_finish(0, bpw_pair_handover_noclock() ? PWZF_NOCLOCK : PWZF_PLAN);
            else if (left <= 0) pwz_finish(0, PWZF_LOST);
        } else {
            if (g_pwz.plan_done) pwz_finish(1, PWZF_NONE);
            else if (g_pwz_plan_refused) pwz_finish(0, PWZF_PLAN);   /* refused here: fail now, undo */
            else if (left <= 0) pwz_finish(0, PWZF_LOST);
        }
        break;
    default: break;
    }
}

/* the published view (pairwiz.h) — what the panel paints */
static uint16_t g_pair_ch_refused;   /* pairing-channel settings refused (pair_chan_set, below) — the panel says it was not taken */
static void pair_wiz_get(pair_wiz_view *v)
{
    *v = g_pwz;
    v->ch_khz = pair_park_channel();   /* the channel this exchange is on, else the one the next will use */
    v->ch_refused = g_pair_ch_refused;
}

/* The pairing counters answer the first questions at a bench ("did anything arrive at all?", "was it refused, or
 * malformed?"); a counter nobody prints is indistinguishable from zero. */
static void pair_wire_report(void)
{
    puts_("pair wire: rx=");   putdec(g_pw_rx);
    puts_(" refused=");        putdec(g_pw_refused);
    puts_(" badframe=");       putdec(g_pw_badframe);
    puts_(" tx=");             putdec(g_pw_tx);
    puts_(" txfail=");         putdec(g_pw_txfail);
    puts_(" dup=");            putdec(g_pw_dup);      /* a repeat of the REPLY already completed from */
    /* the hop park. "parked N times" answers the question a failed pairing raises first — did the radio actually stop
     * hopping for it, or did it walk off the channel mid-exchange? */
    puts_(" parked=");         putdec(g_pair_parks);
    puts_(g_pair_park_until ? " (PARKED NOW)" : "");
    /* the pairing channel and the take-over: whether the radio is borrowed now, what comes back, and how often it has been */
    puts_(" chan=");           putdec(g_pair_ch_khz);
    puts_(" take=");           puts_(g_ptake.on ? "ON" : "off");
    if (g_ptake.on) { puts_("(back:"); puts_(g_ptake.mode == MODE_ANALOG ? "FM" : "DMR"); puts_(" cc="); putdec(g_ptake.cc);
                      puts_(" ts="); putdec(g_ptake.ts); puts_(")"); }
    puts_(g_pair_start.pend ? " SWITCHING-TO-DMR" : "");
    puts_(" takes=");          putdec(g_ptake_n); puts_(" back="); putdec(g_ptake_back);
    puts_(" to-fm=");          putdec(g_ptake_to_fm); puts_(" switch-fail="); putdec(g_ptake_switch_fail);
    /* the measured cost of airing one pairing frame. It is what pair_listen_ms() sizes the beacon's listen from, so a
     * bench that sees the initiator miss replies can tell a too-short window from a genuinely dead receiver without
     * guessing at either. */
    puts_(" air=");            putdec(g_pair_air_ms); puts_("ms");
    /* The policy's own verdict. With only rx/refused/tx, a radio that caught the reply (the whole message reassembled)
     * and still did not load a root cannot say which of these happened:
     *   · spake2_finish rejected the peer element (wrong code, corrupted element)  -> fail++
     *   · the frame was an OFFER on this radio's own session and took the re-reply branch -> last=BUSY
     *   · the window had moved on                                                   -> last=EXPIRED
     * Three different bugs, one indistinguishable symptom; n_fail/n_commit and the last action say which. */
    puts_(" phase=");
    puts_(g_pairst.phase == PAIR_IDLE      ? "IDLE"      :
          g_pairst.phase == PAIR_OPEN      ? "OPEN"      :
          g_pairst.phase == PAIR_AWAIT_CONFIRM ? "AWAIT_CONFIRM" : "LOCKED");
    puts_(" last=");
    if (g_pw_last_action == PAIR_ACTION_NONE) puts_("none");   /* no frame has ever reached the fork */
    else { pair_action a = (pair_action)g_pw_last_action;
           puts_(a == PAIR_ACCEPT      ? "ACCEPT"  : a == PAIR_REJ_CLOSED ? "CLOSED" :
                 a == PAIR_REJ_EXPIRED ? "EXPIRED" : a == PAIR_REJ_LOCKED ? "LOCKED" :
                 a == PAIR_REJ_SESSION ? "SESSION" : "BUSY"); }
    /* n_fail = a failed attempt (pair_result: a wrong code or a malformed element) or a finish that did not commit. */
    puts_(" fail=");           putdec(g_pairst.n_fail);
    /* Note: n_commit counts finishes that committed (pair_confirm), not roots loaded: a radio that has loaded a root and
     * is still finishing reads commit=0. The root load is evidenced by the seedcrc, not by this counter. */
    puts_(" sasok=");          putdec(g_pairst.n_commit);
    puts_(" role=");           putdec((uint32_t)(g_pake_role < 0 ? 9 : g_pake_role));  /* 9 = none armed */
    /* the beacon runs in the background, so its state is read here, not from a command's output */
    puts_(" offer-job=");      puts_(xch_busy(XCH_PAIR_OFFER) ? "LIVE" : "idle");
    puts_(" reply-job=");      puts_(xch_busy(XCH_PAIR_REPLY) ? "LIVE" : "idle");
    puts_(g_pair_init_loaded ? " ROOT LOADED" : "");
    /* the wizard's step, as the panel shows it (pairwiz.h) */
    { static const char *const ST[] = { "IDLE", "OFFER", "LISTEN", "CONFIRM", "PLAN", "DONE", "FAIL" };
      static const char *const FL[PWZF__N] = { "", "CANCEL", "NOPEER", "OTHERCODE", "MISMATCH", "LOST", "LOCKED",
                                               "NOCLOCK", "NOSTART", "PLAN", "MODE", "UNDECIDED" };
      puts_("\n  wizard: step="); puts_(g_pwz.step <= PWZ_FAIL ? ST[g_pwz.step] : "?");
      if (g_pwz.step == PWZ_FAIL) { puts_(" why="); puts_(g_pwz.fail < PWZF__N ? FL[g_pwz.fail] : "?"); }
      puts_(" role="); puts_(g_pwz.role ? "joiner" : "initiator");
      puts_(" found="); putdec(g_pwz.found); puts_(" matched="); putdec(g_pwz.matched);
      puts_(" plan="); putdec(g_pwz.plan_follows); puts_("/"); putdec(g_pwz.plan_done);
      puts_(" peer="); putdec(g_pwz.peer); puts_(" left="); putdec(g_pwz.left_ms / 1000u); puts_("s");
      puts_(" badtag="); putdec(g_pwz_badtag); puts_(" done="); putdec(g_pwz_done); puts_(" failed="); putdec(g_pwz_failed);
      puts_(" mode-refused="); putdec(g_pair_mode_refused);   /* mode changes refused mid-pairing */
      puts_(" retune-refused="); putdec(g_pair_retune_refused);   /* retunes refused mid-pairing */
      puts_(" confirm-job="); puts_(xch_busy(XCH_PAIR_CONFIRM) ? "LIVE" : "idle");
      puts_(" arq-aborted="); putdec(g_ctlb_arq_aborted); puts_(" held="); putdec(g_ctlb_arq_held);
      if (g_pwz.step == PWZ_OFFER) { puts_(" code="); puts_(g_pwz.code); } }   /* the code the screen shows (bench reads it) */
#if !defined(MON_HOST_BUILD)
    if (g_pend.pending) puts_(" AWAITING-CONFIRM");          /* in use, not saved: `pair confirm|reject` */
    puts_(" confirmed="); putdec(g_pend.n_confirm); puts_(" undone="); putdec(g_pend.n_undo);
#endif
    puts_("\n");
}

/* ══ A pairing started outside DMR switches to DMR first, then starts ═════════════════════════════════════════════════
 * The mode change is a device transition: it runs where taking g_bus is legal (settings_service), through the same
 * deferral the menu's Mode row uses — never from here (the menu reaches pair_cmd_* from settings_drain, which holds no
 * bus). The start is held and run by pair_service on the console thread once the radio is in DMR and the change has
 * finished. The snapshot is taken at the request, so what comes back is FM. A switch that does not happen (refused,
 * failed, or not done in PAIR_SWITCH_MS) fails the start through the wizard (PWZF_MODE) and gives back what it
 * borrowed — nothing, by then. */
#define PAIR_SWITCH_MS 10000u   /* a cold DMR entry is ~2 s; five times that is "it is not coming" */
static void pair_cmd_auto(void);
static void pair_cmd_join(uint32_t code);
static void pair_start_via_dmr(uint8_t role, uint32_t code)
{
    if (g_pair_start.pend) { puts_("pairing: already switching to DMR for a pairing\n"); return; }
    pair_take_begin();                                  /* the mode that comes back is this one (FM) */
    g_pair_start.pend = 1u; g_pair_start.role = role; g_pair_start.code = code; g_pair_start.t0 = xch_now();
    settings_defer(SET_MODE, 0u);                       /* the Mode row's value: 0 = DMR */
    puts_("pairing: switching to DMR for the exchange (FM comes back afterwards)\n");
}
static void pair_start_drop(void) { g_pair_start.pend = 0u; g_pair_start.role = 0u; g_pair_start.code = 0u; }
static void pair_start_service(void)
{
    if (!g_pair_start.pend) return;
    if (g_mode == MODE_DMR && settings_mode_settled()) {
        uint8_t role = g_pair_start.role; uint32_t code = g_pair_start.code;
        pair_start_drop();
        if (role) pair_cmd_join(code); else pair_cmd_auto();
        return;
    }
#ifndef PAIR_FAULT_SWITCH_NEVER_FAILS     /* R-C3: pairwirehost t_take_fm FAILS */
    if ((g_mode != MODE_DMR && settings_mode_settled()) || (uint32_t)(xch_now() - g_pair_start.t0) >= PAIR_SWITCH_MS) {
        uint8_t role = g_pair_start.role;
        pair_start_drop(); g_ptake_switch_fail++;
        pair_give_back();
        pwz_begin(role ? PWZ_LISTEN : PWZ_OFFER, role); pwz_set(PWZ_FAIL, PWZF_MODE);
        ui_notify(UI_WARN, "PAIRING: NO DMR"); puts_("pairing: the switch to DMR did not happen — not started\n");
    }
#endif
}
/* The pairing channel — `pair chan [kHz]` and the wizard's channel page, one setter (R-U1). Refused when this radio may not
 * transmit there (bp_band_of: band + region + its own calibration — the hop plan's own test) and while a pairing runs (the
 * park froze its channel; changing the value under it would show one channel and use another). */
static int pair_chan_set(uint32_t khz)
{
    if (pwz_active() || g_pair_start.pend || g_pair_park_until) {
        g_pair_ch_refused++; ui_notify(UI_WARN, "PAIRING IN PROGRESS"); puts_("pair chan: a pairing is running — not changed\n"); return 0; }
#ifndef PAIR_FAULT_CHAN_ANY_BAND     /* R-C3: pairwirehost t_pair_channel FAILS */
    if (!bp_band_of(khz)) { g_pair_ch_refused++; ui_notify(UI_WARN, "CHANNEL NOT ALLOWED"); puts_("pair chan: not a channel this radio may transmit on — not changed\n"); return 0; }
#endif
    g_pair_ch_khz = khz;
    return 1;
}
static void pair_cmd_chan(int has_arg, uint32_t khz)
{
    if (has_arg && !pair_chan_set(khz)) return;
    puts_("pairing channel "); putdec(g_pair_ch_khz); puts_(" kHz — DMR Cc "); putdec(PAIR_TAKE_CC); puts_(" Slot ");
    putdec(PAIR_TAKE_TS); puts_(" for the exchange; set the SAME channel on both radios (`pair chan <kHz>`, decimal)\n");
}

/* ── the three console entry points, called from cmd_pair (crypto_cmds.inc.c) ─────────────────── */
static void pair_cmd_auto(void)
{
    uint8_t rnd[32]; uint32_t code = 0;
    /* Not while a manual pairing (pw/fin, pub/x) is undecided: a failed wizard's pair_decide(0) would undo it silently (a
     * split pair nobody decided), and a successful one would confirm it on the user's behalf. Nor over an armed manual
     * exchange (`pair pw a|b` sent, `pair fin` not yet, or an armed `pair pub`): pair_arm would overwrite g_pake and the
     * peer would finish with this radio's published element. The refusal reaches the panel too. */
    if (pwz_active() || pair_pending() || (g_pake_role >= 0 && !g_pair_have_code) || g_kex_have) {
        /* through the wizard when none is live (else the panel sits on "Starting..."); a live wizard is left alone */
#ifndef PAIRW_FAULT_UNDECIDED_SILENT     /* R-C3 */
        pwz_refuse(PWZ_OFFER, 0, PWZF_UNDECIDED);
#endif
        ui_notify(UI_WARN, "PAIRING UNDECIDED");
        puts_("a pairing is already running or undecided — `pair confirm`, `pair reject` or `pair cancel` first\n"); return; }
    /* DMR only: every pairing over is a control burst (refused outside DMR), and a wizard armed in FM would park the FM
     * receiver on the pairing channel and time out saying nothing. Out of DMR the pairing switches the radio to DMR first
     * and starts once it is there (pair_start_service); the give-back puts FM back. Never armed outside DMR. */
#ifndef PAIRW_FAULT_ARMS_OUTSIDE_DMR     /* R-C3 */
    if (g_mode != MODE_DMR) { pair_start_via_dmr(0u, 0u); return; }
#endif
    pwz_begin(PWZ_OFFER, 0);                            /* the panel follows from here (and shows any refusal) */
    int picked = gen_scalar32(rnd) && pair_code_pick(rnd, 32u, &code);   /* (gen_scalar32 prints why) */
    aesfh_wipe(rnd, sizeof rnd);                        /* the draw the code was picked from */
    if (!picked) {
        puts_("entropy draw failed — retry\n"); pwz_set(PWZ_FAIL, PWZF_NOSTART); return; }
    if (!pair_arm(code, 0, xch_now())) {
        puts_("pairing refused (locked out, or the entropy draw failed)\n");
        pwz_set(PWZ_FAIL, g_pairst.phase == PAIR_LOCKED ? PWZF_LOCKED : PWZF_NOSTART); return; }
    { unsigned i; for (i = 0; i < PAIR_CODE_DIGITS; i++) g_pwz.code[i] = (char)g_pair_code[i]; g_pwz.code[i] = 0; }
    g_pwz.gen++;
    puts_("PAIRING CODE: "); puts_((const char*)g_pair_code);
    puts_("\n  read it to the other operator, who runs:  pair join ");
    puts_((const char*)g_pair_code);
    puts_("\n  beaconing the offer (KEYS THE PA) until the peer replies or the window closes (`ctl xch`)\n");
    /* The menu and the console both run this, so both beacon. One airing at the instant the code is drawn — before the
     * joiner could possibly have typed it in — pairs nothing from the menu (measured: initiator tx=1, joiner rx=0). The
     * budget is the pairing window: a REPLY after it would be refused as EXPIRED anyway. */
    pair_offer_start(PAIR_WINDOW_MS);
}

/* `pair offer` — restart the beacon now on the current armed offer (same code, same session, same committed element
 * g_pake.T; re-arming would change T and the joiner's session). It is the beacon, not a single inline airing. */
static void pair_cmd_reoffer(void)
{
    if (g_pake_role != 0 || !g_pair_have_code) {
        puts_("no offer armed — run `pair auto` on this radio first\n");
        return;
    }
    puts_("offer beacon restarted (KEYS THE PA)\n");
    pair_offer_start(PAIR_WINDOW_MS);
}

/* `pair beacon <secs>` — the same beacon with a longer budget (the console's policy; R-U1). It does not block: the repl
 * holds g_bus for a whole command, so a blocking wait here would starve the RX service — the very receiver that must
 * catch the REPLY. It requests the job and returns; watch it with `pair` / `ctl xch`. The RX service listens between
 * offers. */
static void pair_cmd_beacon(uint32_t secs)
{
    if (g_pake_role != 0 || !g_pair_have_code) {
        puts_("no offer armed — run `pair auto` on this radio first\n");
        return;
    }
    /* the floor is one whole iteration: an offer plus a listen that can hold a reply */
    if (secs < (PAIR_BEACON_ITER_MAX_MS / 1000u)) secs = PAIR_BEACON_ITER_MAX_MS / 1000u;
    pair_offer_start(secs * 1000u);
    puts_("pairing BEACON (KEYS THE PA): {air OFFER -> listen "); putdec(pair_listen_ms());
    puts_(" ms} for up to "); putdec(secs); puts_("s, in the background — `pair` shows ROOT LOADED\n");
}

static void pair_cmd_join(uint32_t code)
{
    /* The joiner does not key here: it arms and listens. The first emission on this side is the
     * REPLY, and only after an OFFER has been accepted by the policy. */
    /* Not while a manual pairing is undecided, nor over an armed manual exchange — as pair_cmd_auto. */
    if (pwz_active() || pair_pending() || (g_pake_role >= 0 && !g_pair_have_code) || g_kex_have) {
        /* through the wizard when none is live; a live wizard is left alone */
#ifndef PAIRW_FAULT_UNDECIDED_SILENT_JOIN     /* R-C3 */
        pwz_refuse(PWZ_LISTEN, 1, PWZF_UNDECIDED);
#endif
        ui_notify(UI_WARN, "PAIRING UNDECIDED");
        puts_("a pairing is already running or undecided — `pair confirm`, `pair reject` or `pair cancel` first\n"); return; }
#ifndef PAIRW_FAULT_ARMS_OUTSIDE_DMR     /* R-C3 */
    if (g_mode != MODE_DMR) { pair_start_via_dmr(1u, code); return; }   /* switch to DMR first */
#endif
    pwz_begin(PWZ_LISTEN, 1);                           /* the panel follows from here */
    if (!pair_arm(code, 1, xch_now())) {
        puts_("pairing refused (locked out — wait it out)\n");
        pwz_set(PWZ_FAIL, g_pairst.phase == PAIR_LOCKED ? PWZF_LOCKED : PWZF_NOSTART); return; }
    puts_("listening for the offer ("); putdec(PAIR_WINDOW_MS / 1000u); puts_(" s window)\n");
}

/* `pair cancel` and the wizard's CANCEL — one function (R-U1). Anything the exchange put in use comes back out. */
static void pair_cmd_cancel(void)
{
    /* a start still waiting for the switch to DMR: nothing was armed — drop it and give the radio back (a switch to DMR
     * still queued becomes a no-op; one already done or running is followed by the way back to FM) */
#ifndef PAIR_FAULT_CANCEL_MISSES_SWITCH     /* R-C3: pairwirehost t_take_fm FAILS */
    if (g_pair_start.pend) { pair_start_drop(); pair_give_back(); puts_("pairing cancelled before it started — the radio goes back as it was\n"); return; }
#endif
    if (!pwz_active()) {
        /* An armed manual SPAKE2 (`pair pw` with no `pair fin`) is a pairing too: the refusals name `pair cancel` as the
         * way out. Disarmed here: the scalar is wiped, nothing was put in use. */
#ifndef PAIRW_FAULT_MANUAL_UNCANCELLABLE     /* R-C3 */
        /* an armed `pair pub` scalar is wiped by a cancel too: it must not outlive the operation that was cancelled, or a
         * later `pair x` would use it with a public key the peer may never have had */
        int had_kex = 0;
#ifndef PAIRW_FAULT_CANCEL_KEEPS_KEX     /* R-C3 */
        if (g_kex_have) { aesfh_wipe(g_kex_priv, sizeof g_kex_priv); g_kex_have = 0; had_kex = 1; }
#endif
        /* An undecided manual pairing (`pair fin` / `pair x` done, root in use) is undone here too — the refusals name
         * `pair cancel` as the way out and the front panel's CANCEL is this function. Checked first: with a `pw` also armed
         * the disarm below would report "nothing was changed" while the `x` root stayed in use. */
#ifndef PAIRW_FAULT_CANCEL_KEEPS_PENDING     /* R-C3 */
        if (pair_pending()) {
            if (g_pake_role >= 0 && !g_pair_have_code) { g_pake_role = -1; aesfh_wipe(&g_pake, sizeof g_pake); }
            (void)pair_decide(0); puts_("pairing undone — the previous key, role and plan are back\n"); return;
        }
#endif
        if (g_pake_role >= 0 && !g_pair_have_code) {
            g_pake_role = -1; aesfh_wipe(&g_pake, sizeof g_pake);
            puts_("manual pairing disarmed — nothing was changed\n"); return;
        }
        if (had_kex) { puts_("manual key exchange disarmed (the `pair pub` scalar is wiped) — nothing was changed\n"); return; }
#endif
        puts_("no pairing running\n"); return;
    }
    pwz_finish(0, PWZF_CANCEL);
    puts_("pairing cancelled — nothing was changed\n");
}

#if !defined(MON_HOST_BUILD)
/* Confirm or undo — the radio half of pair_pend (pair_policy.inc.c). The one place a pairing answer is acted on. The
 * over-the-air pairing answers it itself (pwz_finish: both radios proved the key and the plan arrived -> 1; anything
 * else -> 0); `pair confirm|reject` remain for the hand-driven pw/fin and pub/x pairings, which have no key confirmation
 * and still need the users to compare the SAS. Firmware only — pairwirehost defines its own pair_decide/pair_pending
 * and stubs pair_loaded. */
static int     radio_cfg_store_key(const uint8_t *seed, uint8_t raw_role);   /* radio_cfg.inc.c (later) */
static uint8_t v3lease_role_raw(void);                                      /* v3lease_store.inc.c (later) */
static int     v3lease_put_role(uint8_t raw);
static int     bandplan_save(void);                                         /* bandplan_store.inc.c (later) */
static void    bpw_pair_snapshot(void);                                     /* bandplan_wire.inc.c (later) */
static void    bpw_pair_restore(void);
static void    bpw_pair_restore_drop(void);
/* The DMR receive follows a colour code moved outside an arm (the take-over and its give-back). The warm tail (R-R7,
 * dmr_drv_rearm), under g_bus, never under a call being received and never on a chip that lost its DMR front (the RX
 * service re-enters that one itself). Anything that cannot re-arm now is caught at the next onset: dmr_rx_arm_stale
 * compares the colour code (arm_table.inc.c). */
static void pair_rx_follow(void)
{
    if (g_mode != MODE_DMR || g_tx_active || !g_mode_armed || radio_rx_busy()) return;
    k_mutex_lock(&g_bus);
    if (g_mode == MODE_DMR && !g_tx_active && g_mode_armed && sct_in_dmr_valid()
        && dmr_rx_arm_stale((uint8_t)(g_enc_on ? 1u : 0u))) { engine_ctx rc = dmr_rx_ctx(g_cur_khz); dmr_drv_rearm(&rc); }
    k_mutex_unlock(&g_bus);
}
/* Called by pair_loaded() before the new root replaces g_hseed: remember what to give back on a reject. */
static void pair_hold(const uint8_t sas[4])
{
    pair_pend_begin(&g_pend, g_hseed, v3lease_role_raw(), sas);
    bpw_pair_snapshot();                         /* the plan + mastership a reject gives back */
    ctl_seq_key_pending();                       /* an exhausted counter restarts here, before any new-root message */
}
static int  pair_pending(void) { return g_pend.pending; }
/* yes=1 CONFIRM: the live key + its role go to flash, and a deferred plan save is done.
 * yes=0 REJECT: the previous key and role come back, and the pre-pairing plan + mastership are restored from RAM. */
static int pair_decide(int yes)
{
    int owed = 0, r = pair_pend_answer(&g_pend, yes, &owed);
    if (!r) { puts_("nothing awaiting confirmation\n"); return 0; }
    (void)pair_confirm(&g_pairst, yes);          /* the OTA counters (sasok / fail); phase back to IDLE */
    if (r == 1) {
        bpw_pair_restore_drop();                 /* confirmed: the snapshot is not needed */
        int kok = radio_cfg_store_key(g_hseed, v3lease_role_raw());
        ctl_seq_key_decided(1, kok);             /* the floor comes down only once the new key is stored (ctl_seq.inc.c) */
        int pok = owed ? bandplan_save() : 1;
        g_pwz.save_failed = (uint8_t)((kok && pok) ? 0u : 1u);   /* the wizard's DONE screen says it too */
        /* the last step: a new net's roster (the old net's indexes are other radios), then each radio announces its name +
         * DMR ID once both are back on the net's channel — after the joiner's linger on the pairing channel (pwz_finish) */
        pb_pair_confirmed(PAIR_LINGER_MS + PAIR_PARK_MARGIN_MS, g_pair_is_initiator);   /* the joiner announces second */
        if (kok && pok) {
            puts_("pairing CONFIRMED — key"); puts_(owed ? " + hop plan" : ""); puts_(" saved\n");
            ui_notify(UI_INFO, "PAIRED - SAVED");
        } else {                                 /* say so: in use now, but a reboot brings back the old one */
            puts_("pairing CONFIRMED and in use — but the "); puts_(!kok ? "key" : "hop plan");
            puts_(" did NOT save (E-0401): a reboot brings back the previous one. Re-pair, or `cfg save` and check.\n");
            ui_notify(UI_WARN, "PAIR SAVE FAILED");
        }
    } else {
        for (unsigned i = 0; i < 32u; i++) g_hseed[i] = g_pend.prev_seed[i];
        ctl_seq_key_decided(0, 0);               /* the old key's counter back with it */
        int rok = v3lease_put_role(g_pend.prev_role);
        /* the pre-pairing plan + mastership from RAM (the stored record may be blank or old, which would leave an
         * initiator master at term+1 and a joiner on the peer's plan) */
        bpw_pair_restore();
        puts_("pairing UNDONE — previous key + role + hop plan");
        puts_(rok ? " back\n" : " back, but the ROLE write did NOT verify (E-0602)\n");
        ui_notify(UI_WARN, "PAIR UNDONE");
    }
    aesfh_wipe(g_pend.prev_seed, sizeof g_pend.prev_seed);
    return r;
}
/* The wizard answers its own pairing. While pwz_active() a hand `pair confirm|reject` would save (or undo) the key
 * mid-exchange but skip pwz_finish — so the initiator's plan handover would keep running under a key a reject had just
 * given back (the joiner adopts + saves it: a split pair), the ARQ exclusivity would never be released, and the wizard
 * would later "finish" a decision already taken. `pair cancel` is the console's way out. */
static int  pair_cmd_wizard_owns(void)
{
    if (!pwz_active()) return 0;
    puts_("the over-the-air pairing answers itself — `pair cancel` to stop it\n");
    return 1;
}
static void pair_cmd_confirm(void) { if (!pair_cmd_wizard_owns()) (void)pair_decide(1); }
static void pair_cmd_reject(void)  { if (!pair_cmd_wizard_owns()) (void)pair_decide(0); }
#endif

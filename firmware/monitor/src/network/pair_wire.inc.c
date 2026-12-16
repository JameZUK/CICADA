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
 * 63-byte frame (v3) arrives padded. pair_frame_parse requires len == PAIR_FRAME_LEN exactly, so
 * it is called with the frame length, never with what the transport handed up. Passing the delivered
 * length would reject every real frame. A v2 radio's frame is recognised as one (pair_frame_old), refused and said.
 *
 * ── Joining an existing net (PAIR_VER 3)
 * The same exchange, the same six-digit code, with one difference of purpose: the net's MASTER invites (`pair invite`,
 * the wizard's "Invite to my net"), and the joiner receives the net's EXISTING root instead of both radios deriving a
 * new one. The inviter's OFFER carries PAIR_F_JOIN. The joiner's REPLY proof binds both DMR IDs (as in every v3 pairing).
 * The inviter checks the proof, admits the joiner to the member registry — stored before anything grants the index
 * (net_reg.inc.c nreg_admit) — and its CONFIRM carries the root and the member index wrapped under the exchange's key:
 * aesfh_join_wrap, KEK = HKDF(K_pake, "AESFH/join/v1" | session), associated data = label, side, session, the CONFIRM's
 * flags and the joiner's DMR ID. 34 bytes of ciphertext fill the element and the two ext bytes, the 16-byte SIV the tag:
 * the index is encrypted and authenticated with the root, in the one frame that carries it, so there is no separate
 * grant to lose, and a changed index (or flags, or a wrap made for another joiner) does not open.
 * The inviter changes NOTHING of its own: no new root, no role, no mastership seizure, no counter restart, no undo state.
 * It hands its plan over (bpw_join_push: no new term) once its CONFIRM has aired, and after the joiner's linger sends the
 * net its registry with the new member. The joiner adopts the root, role 1, the granted index and its own DMR ID frozen
 * (nid_join_commit: the identity before the key), and the plan.
 * A joiner the registry refuses (a DMR ID already in the net, its low 16 bits clashing with a member's, reserved, the net
 * full) gets a CONFIRM with PAIR_CF_REFUSED and the reason in ext, under the inviter's proof: it fails saying why.
 *
 * ── The hybrid pairing (PAIR_VER 4, #129)
 * SPAKE2 alone falls to whoever can take discrete logarithms on edwards25519: a RECORDED pairing would give up the code
 * and the root. v4 adds ML-KEM-1024 to the same three frames — the OFFER's over carries the initiator's encapsulation
 * key, the REPLY's the joiner's ciphertext (both as bulk blobs after the frame: pair_pq, below) — and the exchange's key
 * is aesfh_pair_root_v4 over both SPAKE2 elements, H(ek), H(ct), the SPAKE2 key and the ML-KEM secret. A join's wrap is
 * keyed by both secrets (aesfh_join_wrap2). Recovering the root from a recording needs SPAKE2 AND ML-KEM-1024 broken. */
#include "mlkem1024.h"   /* ML-KEM-1024 (crypto-core, the vendored pqm4 code) */
#include "pqpair.h"      /* the hybrid root (crypto-core) */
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
static uint32_t g_pw_ho_restart;   /* a join's plan handover stopped by such a repeat, to restart after the CONFIRM (#143) */
static uint32_t g_pw_oldver;   /* frames from a radio of an earlier pairing version: refused (and said) */
/* A v3 frame airs in as many confirmed data blocks as a v2 one did: the two ext bytes cost no airtime. */
_Static_assert((PAIR_FRAME_LEN + CTLB_CRC_LEN + CTLB_CONF_PAY - 1u) / CTLB_CONF_PAY
               == (PAIR_V2_FRAME_LEN + CTLB_CRC_LEN + CTLB_CONF_PAY - 1u) / CTLB_CONF_PAY,
               "the v3 pairing frame must air in the v2 frame's number of blocks");
/* This exchange as a JOIN (the top of this file): the inviter invited (pair_cmd_invite), or the joiner heard an OFFER
 * with PAIR_F_JOIN. Set at the arm / the offer, cleared with the exchange (pair_stop_all). */
static uint8_t  g_pair_join;
/* The two DMR IDs the proofs bind: [0] the initiator's, [1] the joiner's — this radio's own latched at the arm, the
 * other's from the frame that completed the exchange (the burst's source). */
static uint32_t g_pair_ids[2];
static uint8_t  g_pair_wrap[AESFH_JOIN_LEN];   /* inviter: the CONFIRM's join wrap (deterministic: every airing alike) */
static uint8_t  g_pair_conf_ext[PAIR_EXT_LEN]; /* inviter: a refusal's reason (ext[0]) */
static uint8_t  g_pair_refusing;               /* inviter: the joiner was refused (the reason); its CONFIRM says so */
static uint8_t  g_pwz_refused;                 /* joiner: the inviter's proven refusal (the reason) */
static uint16_t g_pair_join_idx;               /* the member index this join granted (inviter) / received (joiner) */
static uint8_t  g_pair_ho;                     /* inviter: this exchange's plan handover was started (a join's, or a pairing's) */
static volatile uint8_t g_pair_rereply;        /* inviter: the joiner re-replied mid-PLAN (RX thread sets; pair_service acts, #143/#165) */
static uint32_t g_pwz_oldver0;                 /* g_pw_oldver when this attempt began */
static uint16_t g_pwz_ctlold0;                 /* the transport's oldver= when it began (a v1 radio's frames never reach here) */
static uint8_t  pair_flag_join(void) { return (uint8_t)(g_pair_join ? PAIR_F_JOIN : 0u); }
/* Note: 0xFF, not 0: PAIR_ACCEPT is 0, so a zero-initialised "last action" would read as ACCEPT on a radio
 * that has never received a single frame. A sentinel outside the enum makes "nothing arrived" say so. */
#define PAIR_ACTION_NONE 0xFFu
static uint8_t  g_pw_last_action = PAIR_ACTION_NONE;

static void pair_wire_init(void) { pair_pol_init(&g_pairst); }

/* forward: the interactive flow lives at the bottom of this file, the RX fork above it */
static int  pair_complete(const uint8_t peer[PAIR_ELEM_LEN], const uint8_t *peer_tag, uint32_t src);
static void pq_try(void);                          /* the hybrid half's completion (below pair_rx_frame) */
static void pair_fail_attempt(uint8_t fail);
static void pair_confirm_start(void);
/* fwd: bandplan_wire.inc.c, same TU, included later. Only functions cross units
 * here, and pairing has no business reaching into the plan's state — it names an intent. */
static int  bpw_pair_master_push(uint32_t peer);   /* 1 = a plan handover was started */
static int  bpw_pair_handover_state(void);         /* 0 none / 1 running / 2 delivered / 3 failed */
static int  bpw_pair_handover_noclock(void);       /* it failed because the clock is not set */
static void bpw_pair_handover_abort(void);         /* a failed/cancelled pairing stops the handover it started */
static void bpw_pair_handover_new(void);           /* a new pairing starts with no handover outcome (#141) */
static void bpw_pair_refused_clear(void);          /* the handover refusal ends with the pairing */
static void tsw_sync_soon(void);   /* fwd: timesync_wire.inc.c (included later) — the joiner syncs to its new master */
static int  bpw_join_push(uint32_t peer);          /* bandplan_wire.inc.c: a join's plan handover (no new term) */
static int  bp_is_master(void);                    /* bandplan_store.inc.c: mastership (the inviter is the master) */
static int  bp_plan_ready(void);                   /* bandplan_store.inc.c: no plan, or one with a version to hand over */
/* net_reg.inc.c (later): the member registry */
static int  nreg_invite_why(void);
static int  nreg_admit(uint32_t dmr_id, uint16_t *idx);
static int  nreg_pair_check(uint32_t init_id, uint32_t join_id);
static void nreg_bcast_soon(uint32_t delay_ms, uint8_t tries, uint32_t joiner);
static int  nid_member(uint16_t *idx, uint32_t *dmr_id, int *granted);   /* net_ident.inc.c (later) */
static void nid_join_live(uint16_t idx, const uint8_t root[32]);       /* net_ident.inc.c (later): the granted index in use */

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

/* ══ The hybrid half: ML-KEM-1024 blobs riding the OFFER and the REPLY (#129) ═════════════════════════════════════
 * The initiator draws an ML-KEM-1024 key pair when it arms and airs its encapsulation key after every OFFER frame, in the
 * same over (ctl_burst.inc.c BULK; xch_spec.bulk); the joiner encapsulates to it and airs the ciphertext after every
 * REPLY. Each blob is 1,568 bytes + the first 16 bytes of its own H (SHA3-256, ML-KEM's hash): a blob a CRC-16 let a
 * wrong unit into is collected again instead of spending a guess on a key confirmation that cannot pass. The receive
 * park keeps every unit across airings (the OFFER beacon's repeats, the REPLY's repeats), and the frame waits for its
 * blob: the exchange completes in pq_try — on the console thread, from pair_rx_frame when the blob is already whole, else
 * from pair_service — never on the RX thread, and with ML-KEM's ~3.4 KB of stack on the console's 6 KB.
 * Memory: the session lives in the pairing arena (rf.inc.c: the RF tape's buffer), claimed at arm, wiped and freed at the
 * end (pair_stop_all). The initiator's blob is its own dk from byte 1536 — ek || H(ek), the trailer already in place —
 * so the key pair is one buffer and nothing is copied. The decapsulation key is wiped the moment it has been used. */
#define PAIR_PQ_BLOB     (AESFH_MLKEM_EK + 16u)   /* 1,584: ek or ct, + its trailer */
#define PAIR_PQ_SESS_EK  0xE0u                    /* the blobs' CRC-16 session bytes: the pairing session's, by kind, */
#define PAIR_PQ_SESS_CT  0xC7u                    /* so a unit of one blob (or of another pairing's) never parks in the other */
typedef struct {
    spake2_ctx pake;                              /* the SPAKE2 side (its secret scalar): wiped with the arena */
    ctlb_bulk_park park;                          /* the peer's blob: ct (initiator) or ek (joiner) */
    union {
        uint8_t dk[AESFH_MLKEM_DK];               /* initiator: dk_pke | ek | H(ek) | z — its blob is dk + 1536 */
        uint8_t tx[PAIR_PQ_BLOB];                 /* joiner: ct || H(ct)[0..15] */
    } u;
    uint8_t  k[32], ss[AESFH_MLKEM_SS];           /* the SPAKE2 key and the ML-KEM secret: a join's wrap is keyed by both */
    uint8_t  ekh[32], cth[32];                    /* H(ek), H(ct): the transcript the root is salted with */
    uint8_t  elem[PAIR_ELEM_LEN], tag[PAIR_TAG_LEN];   /* the peer's frame, waiting for its blob */
    uint32_t src;                                 /* ...and who sent it (the DMR ID both proofs bind) */
    uint8_t  pending, kem;                        /* a frame waits / ss, ekh and cth are set */
    uint8_t  k_set;                               /* k is set: SPAKE2 finished on the frame, ahead of its blob (#138) */
    ctlb_bulk_tail tail;                          /* what this radio airs after its OFFER / REPLY frame */
    uint8_t  par[CTLB_BULK_PARB];                 /* ...and its blob's parity units (#160), made when the blob is */
} pair_pq;
_Static_assert(sizeof(pair_pq) <= RFTAPE_SZ, "the hybrid pairing's session fits the pairing arena");
_Static_assert(PAIR_PQ_BLOB <= CTLB_BULK_MAX && AESFH_MLKEM_CT == AESFH_MLKEM_EK, "one blob size for ek and ct");
_Static_assert(AESFH_MLKEM_DK_HEK_OFF == AESFH_MLKEM_DK_EK_OFF + AESFH_MLKEM_EK
               && AESFH_MLKEM_DK_EK_OFF + PAIR_PQ_BLOB <= AESFH_MLKEM_DK, "dk + 1536 is ek || H(ek): the initiator's blob");
static pair_pq *g_pq;                             /* the session, while a pairing is armed (in the arena), else 0 */
/* The last pairing's timeline on this radio (#138), in k_ticks (1 ms): the peer's frame taken, the blob behind it whole,
 * ML-KEM (the joiner's encapsulation, the initiator's decapsulation) and the finish (SPAKE2, the root, the proof) timed,
 * and this radio's answer — the joiner's REPLY, the initiator's CONFIRM — on the air. Outside the arena so `pair` still
 * reads it after the session is wiped; cleared at arm. It answers "why did the answer go out when it did": a blob made
 * whole only by a repeat airing, crypto that took longer than the peer's gap, or a channel that kept this radio off it
 * (`ctl xch` says why). */
static struct { uint32_t frame_tk, whole_tk, pake_ms, kem_ms, fin_ms, done_tk, air1_tk; } g_pqt;
static void pqt_put(uint32_t from, uint32_t to)     /* a span of g_pqt, or "-" when either end was never reached */
{ if (from && to && (int32_t)(to - from) >= 0) { putdec(to - from); puts_("ms"); } else puts_("-"); }
static int g_pake_role = -1;                      /* the SPAKE2 side armed (g_pq->pake): 0 initiator, 1 joiner, -1 none */
static uint32_t g_pq_trailer_bad;                 /* whole blobs whose trailer did not match: collected again */
static uint32_t g_pq_rebuilt, g_pq_rebuilt_units; /* blobs completed from parity units, and the data units that took (#160) */
static uint32_t g_pq_kembad;                      /* an ek that failed FIPS 203's check, or a dk that did (never ours) */
static uint32_t g_pq_arena_refused;               /* pairings refused because the arena was held (the RF tape) */
static uint8_t pair_pq_sess(uint8_t kind) { return (uint8_t)((uint8_t)g_pair_session ^ kind); }
/* the blob's trailer: the first 16 bytes of H over the 1,568 before it (public data: no constant time needed) */
static int pq_trailer_ok(const uint8_t *b)
{
    uint8_t h[32]; unsigned i, d = 0u;
    aesfh_mlkem_h(h, b, AESFH_MLKEM_EK);
    for (i = 0; i < 16u; i++) d |= (unsigned)(h[i] ^ b[AESFH_MLKEM_EK + i]);
#ifdef PAIRW_FAULT_PQ_NO_TRAILER      /* R-C3: a blob with a wrong unit is used -> pairwirehost t_pq FAILS */
    d = 0u;
#endif
    return d == 0u;
}
/* (re)arm the receive park for the peer's blob — every unit from now on; the old ones are dropped */
static void pq_park_arm(uint8_t sess)
{
    ctlb_bulk_disarm();
    aesfh_wipe(&g_pq->park, sizeof g_pq->park);
    g_pq->park.len = (uint16_t)PAIR_PQ_BLOB; g_pq->park.sess = sess;
    g_bulk_rx.park = &g_pq->park;                 /* last: the RX thread parks from here on */
}
/* The session's end: the park off, the arena wiped and freed (the key pair, the secrets, the blobs). */
static void pq_end(void)
{
    if (!g_pq) return;
    ctlb_bulk_disarm();
    g_pq = 0;
    arena_release(ARENA_PAIR);
}
/* Arm one side's half (pair_arm). The initiator draws its key pair now — its OFFER's first airing carries ek — and arms
 * the park for the ct; the joiner arms the park for the ek. 0 = refused (the arena is held, or an entropy draw failed). */
static int pq_arm(int role)
{
    pair_pq *q;
    pq_end();                                     /* a session left over (none should be): gone first */
    aesfh_wipe(&g_pqt, sizeof g_pqt);             /* a new pairing's timeline */
    q = (pair_pq *)arena_claim(ARENA_PAIR, (unsigned)sizeof(pair_pq));
    if (!q) {
        g_pq_arena_refused++;
        puts_("pairing refused: its memory is the RF tape's, which is recording or streaming — stop `rf tape` first\n");
        return 0;
    }
    g_pq = q;                                     /* (arena_claim wiped it) */
    if (role == 0) {
        uint8_t d[32], z[32];
        int ok = gen_scalar32(d) && gen_scalar32(z);   /* (gen_scalar32 prints why) */
        if (ok) aesfh_mlkem_keygen(q->u.dk + AESFH_MLKEM_DK_EK_OFF, q->u.dk, d, z);   /* ek is written in place (mlkem1024.h) */
        aesfh_wipe(d, sizeof d); aesfh_wipe(z, sizeof z);
        if (!ok) { pq_end(); return 0; }
        q->tail.data = q->u.dk + AESFH_MLKEM_DK_EK_OFF;
        q->tail.len  = PAIR_PQ_BLOB;
        q->tail.sess = pair_pq_sess(PAIR_PQ_SESS_EK);
#ifndef PAIRW_FAULT_PQ_NO_PAR
        if (ctlb_bulk_par_make(q->tail.data, PAIR_PQ_BLOB, q->par) == 0) q->tail.par = q->par;   /* else refused at TX */
#endif
        pq_park_arm(pair_pq_sess(PAIR_PQ_SESS_CT));
    } else {
        pq_park_arm(pair_pq_sess(PAIR_PQ_SESS_EK));
    }
    return 1;
}
/* the xch jobs' bulk hooks: the blob each airing carries after its frame (asked at every airing; 0 = none yet) */
static const struct ctlb_bulk_tail *pair_offer_bulk(void)
{
    return (g_pq && g_pake_role == 0 && g_pair_have_code) ? &g_pq->tail : 0;   /* while the dk is held: until decaps */
}
static const struct ctlb_bulk_tail *pair_reply_bulk(void)
{
#ifdef PAIRW_FAULT_PQ_REPLY_NO_CT     /* R-C3: the REPLY airs without its ciphertext -> pairwirehost t_pq FAILS */
    return 0;
#endif
    return (g_pq && g_pq->kem && g_pair_replied) ? &g_pq->tail : 0;
}

/* ══ Key confirmation — the radios check the code themselves ═════════════════════════════════════════════════════
 * SPAKE2 alone gives each side a key; it does not tell either side that the other derived the same one. A mistyped
 * code that slipped past the 8-bit session tag (1 in 256), or an impostor guessing the code, would leave the two radios
 * on different keys, silently. So each side proves it holds the key (RFC 9382's key confirmation, with this project's
 * labels): tag = HMAC-SHA256(root, label|who|session|flags), first 16 bytes. The joiner's proof rides its REPLY; the
 * initiator checks it before it loads anything, so a wrong code fails there, cleanly, with nothing changed and one
 * guess spent. The initiator's proof rides the CONFIRM frame (and, implicitly, every message it seals under the new
 * root — pair_peer_proved).
 * The root is already bound to the transcript (aesfh_pair_root_v4 salts its HKDF with T_A|T_B|H(ek)|H(ct)), so the tag
 * need not repeat the elements or the ML-KEM messages: a substituted ek or ct gives the two radios different keys, and
 * the proof fails like a wrong code. It reveals nothing about the root: it is a MAC under it, of a public string.
 * Distinct labels per side, so one side's proof can never be reflected back as the other's.
 * And the frame's flags byte (the role byte; on the CONFIRM bit0 = "a hop plan follows"): covered only by the unkeyed
 * pair_sum, anyone on the air could flip it and recompute the sum — 0->1 would leave the joiner waiting for a plan that
 * never came (it undoes) while the initiator saved, a silent split; 1->0 would make the joiner save before the plan
 * arrived.
 * Label v3, and the two DMR IDs: a proof covers the initiator's and the joiner's DMR IDs (the burst source each side heard
 * the other on, and its own). They are the registry's first members (a new net) and the one a join admits, so a source
 * rewritten on the air fails the proof instead of naming a member. The ext bytes are covered too (a refusal's reason).
 * The joiner's 'B' proof covers PAIR_F_JOIN (pair_flag_join): an invitation is answered as one. Earlier labels do not
 * verify here — but an earlier radio is refused before that, by its frame's version (pair_frame_old). */
#define PAIR_KC_INITIATOR 'A'
#define PAIR_KC_JOINER    'B'
static void pair_kc_tag(uint8_t out[PAIR_TAG_LEN], const uint8_t root[32], uint8_t who, uint32_t session, uint8_t flags,
                        const uint8_t *ext, uint32_t init_id, uint32_t join_id)
{
    static const char L[] = "AESFH/pair/kc/v3";
    uint8_t m[sizeof L - 1u + 6u + PAIR_EXT_LEN + 6u], h[32];
    unsigned i, k = 0;
    for (i = 0; i < sizeof L - 1u; i++) m[k++] = (uint8_t)L[i];
    m[k++] = who;
    m[k++] = (uint8_t)session; m[k++] = (uint8_t)(session >> 8); m[k++] = (uint8_t)(session >> 16); m[k++] = (uint8_t)(session >> 24);
#ifdef PAIR_FAULT_KC_NO_FLAGS             /* R-C3: the flags are not bound -> pairwirehost FAILS */
    (void)flags; m[k++] = 0u;
#else
    m[k++] = flags;
#endif
    for (i = 0; i < PAIR_EXT_LEN; i++) m[k++] = ext ? ext[i] : 0u;
#ifdef PAIR_FAULT_KC_NO_IDS               /* R-C3: the DMR IDs are not bound -> pairwirehost t_join FAILS */
    init_id = 0u; join_id = 0u;
#endif
    m[k++] = (uint8_t)(init_id >> 16); m[k++] = (uint8_t)(init_id >> 8); m[k++] = (uint8_t)init_id;
    m[k++] = (uint8_t)(join_id >> 16); m[k++] = (uint8_t)(join_id >> 8); m[k++] = (uint8_t)join_id;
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
static uint32_t g_pwz_conf_t;            /* xch_now() at the end of the last CONFIRM airing, or its request (initiator; pair_sent) */
static pair_wiz_view g_pwz;
/* The pairing frames this radio took or aired, in order, and what it did with each (#143) — `pair` prints them. The
 * counters say how many; this says which, beside the wizard's step and the session, so a CONFIRM the joiner set aside as a
 * stray (wrong step or session) is told apart from one it never heard (HW 2026-12-06 17:05Z: the joiner counted 3 frames
 * as duplicates and the counters could not say what they were). Written from the RX thread (frames) and the console
 * thread (airings): the slot is claimed with IRQs off. 16 x 8 B. */
enum { PLOG_TAKEN = 1, PLOG_REFUSED, PLOG_PENDING, PLOG_REREPLY, PLOG_REPLYDUP, PLOG_CONF_OK, PLOG_CONF_BAD, PLOG_CONF_STRAY,
       PLOG_BADFRAME, PLOG_TX };
typedef struct { uint16_t t; uint8_t ev, kind, step, sess, aux, rsess; } pair_plog;   /* t: xch_now() / 64 ms */
#define PAIR_PLOG_N 16u
static pair_plog g_pair_plog[PAIR_PLOG_N];
static uint16_t  g_pair_plog_n;          /* entries written since this pairing armed; the newest is at (n - 1) % N */
static void pair_plog_add(uint8_t ev, uint8_t kind, uint32_t sess, uint8_t aux)
{
    uint32_t pm = mon_irq_save();
    pair_plog *e = &g_pair_plog[g_pair_plog_n % PAIR_PLOG_N];
    g_pair_plog_n++;
    e->t = (uint16_t)(xch_now() >> 6); e->ev = ev; e->kind = kind; e->step = (uint8_t)g_pwz.step;
    e->sess = (uint8_t)sess; e->aux = aux; e->rsess = (uint8_t)g_pair_reply_session;
    mon_irq_restore(pm);
}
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
static void pwz_set(uint8_t step, uint8_t fail)
{
    g_pwz.step = step; g_pwz.fail = fail; g_pwz.gen++;
    if (step == PWZ_FAIL || step == PWZ_DONE) rxo_hold();   /* the receive log keeps the exchange: 20 s more, then holds */
}
/* #146 S3: each pairing frame keeps ONE identity on the air (CTLB_NS_PAIR | its kind) across all its airings and jobs;
 * these count its airings in this session (reset by pair_arm), so each airing carries the next rows of the codeword —
 * fresh parity for CTLB_V2_AIRS airings, then the cycle again (a repeat fills a row lost the first time) */
static uint8_t g_pair_air[PAIR_KIND_CONFIRM + 1u];
static uint32_t g_pair_reply_end;        /* xch_now() at the end of this joiner's last REPLY airing (#149) */
static void pwz_begin(uint8_t step, uint8_t role)
{
    uint32_t gen = g_pwz.gen;
    { unsigned i; uint8_t *p = (uint8_t *)&g_pwz; for (i = 0; i < sizeof g_pwz; i++) p[i] = 0; }
    g_pwz.gen = gen; g_pwz.role = role; g_pwz_conf_seen = 0; g_pwz_plan_refused = 0;
    g_pwz_deadline = xch_now() + PAIR_WINDOW_MS;
    g_pwz_sess_rej0 = g_pairst.n[PAIR_REJ_SESSION];
    g_pwz_oldver0 = g_pw_oldver;
    g_pwz_ctlold0 = g_ctlb_rx.n_oldver;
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
/* A pairing message under ARQ (the plan handover) was ACKed at ladder position `pos` (ctl_burst_tx): the peer heard that
 * rung. Hold the count there, so the next confirmed send, this radio's ACKs and any re-air start from the rung that was
 * heard (#165), not from the start of its window — inside one window the rungs go down as well as up (6/8, 7/8, 5/8, 8/8). */
static void pair_heard_at(uint8_t pos)
{
#ifndef PAIRW_FAULT_HEARD_NOT_HELD       /* R-C3: the heard rung is dropped -> pairwirehost t_answer_holds FAILS */
    g_pair_rung_n = pos;
#else
    (void)pos;
#endif
}
static void pair_sent(int ok, uint32_t air_ms, uint8_t level)
{
    (void)level;
    /* The two waits that follow an airing run from its END (#129). An airing is keyed synchronously on the console thread
     * (xch_service), so nothing polls while it is on the air, and a v4 OFFER / REPLY airing is ~13 s of frame + blob: a
     * wait counted from the job's request would already have passed. The joiner's next REPLY repeat waits a whole
     * re-reply period after its last airing (counted from the job's start it keyed again at once, leaving the initiator
     * no gap for its CONFIRM); the initiator's no-plan quiet period runs from its last CONFIRM airing (counted from the
     * request, a CONFIRM that waited out a ~13 s REPLY saved before the joiner's repeat could arrive — a split pair). */
#ifndef PAIRW_FAULT_REREPLY_FROM_START     /* R-C3: pairwirehost t_pq FAILS */
    if (g_pwz.role == 1 && g_pwz.step == PWZ_CONFIRM) g_pwz_next_rereply = xch_now() + PAIR_REREPLY_MS;
#endif
#ifndef PAIRW_FAULT_CONFQUIET_FROM_REQUEST   /* R-C3: pairwirehost t_pq FAILS */
    if (g_pwz.role == 0 && g_pwz.step == PWZ_PLAN) g_pwz_conf_t = xch_now();
#endif
#ifndef PAIRW_FAULT_RUNG_RESTARTS            /* R-C3: every reply re-airs the first two rungs -> pairwirehost FAILS */
    g_pair_rung_n++;
#endif
    g_pair_air_ms = air_ms;
    if (ok) g_pw_tx++; else g_pw_txfail++;
    /* the first airing after the exchange completed is this radio's answer (the beacon stopped at completion): stamp
     * where it STARTED — the engine calls this at the airing's end */
#ifndef PAIRW_FAULT_PQT_AIR_END              /* R-C3: stamped at the airing's end -> pairwirehost t_pq FAILS */
    if (g_pqt.done_tk && !g_pqt.air1_tk) g_pqt.air1_tk = (k_ticks - air_ms) ? (k_ticks - air_ms) : 1u;
#else
    if (g_pqt.done_tk && !g_pqt.air1_tk) g_pqt.air1_tk = k_ticks;
#endif
}
/* each job's airing, logged by what it aired (#143's pair log): the level, and bit 7 when the airing failed */
static void pair_sent_log(uint8_t kind, int ok, uint32_t air_ms, uint8_t level)
{
    pair_plog_add(PLOG_TX, kind, g_pwz.role == 1 ? g_pair_reply_session : g_pair_session, (uint8_t)((level & 0x7Fu) | (ok ? 0u : 0x80u)));
    pair_sent(ok, air_ms, level);
}
static void pair_sent_offer(int ok, uint32_t air_ms, uint8_t level)   { pair_sent_log(PAIR_KIND_OFFER, ok, air_ms, level); }
static void pair_sent_reply(int ok, uint32_t air_ms, uint8_t level)   { g_pair_reply_end = xch_now(); pair_sent_log(PAIR_KIND_REPLY, ok, air_ms, level); }
static void pair_sent_confirm(int ok, uint32_t air_ms, uint8_t level) { pair_sent_log(PAIR_KIND_CONFIRM, ok, air_ms, level); }

/* The listen that must follow every offer — the offer job's gap. It has to contain, end to end: this radio's own
 * receiver re-arm after the offer, the joiner's turnaround, one whole reply, and a spare re-airing — the
 * joiner airs its reply PAIR_RB_AIRS times, PAIR_RB_GAP_MS apart, so a missed first airing still lands.
 * Each of the first three costs at most one airing, hence 4x + two gaps.
 * Note: not a guessed constant: every term is either measured (g_pair_air_ms, pair_sent above) or is the
 * joiner's own reply gap. The 5000 ms fallback is only reachable before anything has aired.
 * The upper clamp stops a slow airing stretching a listen past a large part of the pairing window
 * (PAIR_WINDOW_MS). */
/* v4 (#129): an OFFER over carries the ML-KEM key (~13 s), and the joiner's two REPLY airings carry the ciphertext (~13 s
 * each), so an iteration must hold an offer, the turnaround and both replies: 13 + 2 x 13 + gaps ~ 42 s. 30 s did not. */
#define PAIR_BEACON_ITER_MAX_MS 50000u   /* offer + listen */
#define PAIR_BEACON_LISTEN_MIN_MS 8000u  /* below this a listen cannot hold a reply at any airtime */
/* The joiner's reply airings. One per offer is one too few (the initiator could still be re-arming from its own
 * offer); twelve jam the joiner's own receiver for ~58 s through the handover. Two: the first for an initiator
 * already listening, the second for one still re-arming. The gap runs from the end of an airing (the engine's one
 * meaning of "gap"); one airing outlasts it, so a gap from the start would put the two back to back.
 * The gap is also the initiator's window to answer (#138): a CONFIRM that starts arriving inside it holds the second
 * REPLY (the key bracket stands off a data over still arriving) and then stops it (pair_reply_stop) — one ~13.6 s v4
 * airing saved. So it must hold the initiator's worst path to its CONFIRM's first data burst: the bracket's RX-transaction
 * hold after the REPLY (up to CTLB_RXHOLD_MAX_MS, waiting for its end of call) — which runs alongside the crypto still to
 * do once the ct is whole (ML-KEM's decapsulation, ~0.4 s; SPAKE2's ~2.8 s is done earlier, on the frame: pq_try) — then
 * the key-up (~170 ms) and the five preambles ahead of the header (300 ms): 2.47 s; +0.53 s margin. 1500 ms (v3's)
 * left no room: on 144fd5b5 the initiator answered after the second REPLY in 6 of 6 pairings (its CONFIRM held through
 * it, deferred 1216-1669 ticks); on 7da157bd, with SPAKE2 still after the blob, the CONFIRM went out 3.4 s after it.
 * The CONFIRM's own re-air uses the same gap. */
#define PAIR_RB_AIRS     2u
#define PAIR_RB_GAP_MS  (CTLB_RXHOLD_MAX_MS + 1000u)
/* how long a joiner past its deadline still waits after its last REPLY airing for the CONFIRM answering it (#149): the
 * initiator's worst path to the CONFIRM's first data burst (PAIR_RB_GAP_MS, above), and a second for that over to read as
 * a call being received — from then radio_rx_call_active() holds the verdict until the over ends */
#define PAIR_ANSWER_MS  (PAIR_RB_GAP_MS + 1000u)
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
    if (g_pake_role != 0 || !g_pair_have_code || !g_pq) return 0u;
    return (unsigned)pair_frame_build(m, PAIR_KIND_OFFER, g_pair_session, pair_flag_join(), g_pq->pake.T, 0);
}
/* The reply — the joiner's stored element. Idempotent (same session, same T_B, same K), so airing it again
 * commits nothing new; it only gives the initiator another clean chance to catch it. */
static unsigned pair_build_reply(uint8_t *m, uint8_t level, uint16_t try_n)
{
    (void)level; (void)try_n;
    if (!g_pair_replied) return 0u;
    return (unsigned)pair_frame_build(m, PAIR_KIND_REPLY, g_pair_reply_session, (uint8_t)(1u | pair_flag_join()),
                                      g_pair_reply_elem, g_pair_reply_tag);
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
    s.build = pair_build_offer; s.stop = pair_offer_stop; s.gap = pair_listen_ms; s.sent = pair_sent_offer;
    s.bulk = pair_offer_bulk;                            /* ek after every OFFER frame (#129) */
    s.dst = g_dmr_tg; s.group = 1u; s.pwr = PAIR_PWR;
    s.pns = (uint8_t)(CTLB_NS_PAIR | PAIR_KIND_OFFER); s.air = &g_pair_air[PAIR_KIND_OFFER];   /* one identity (#146 S3) */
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
 * standoff means the first one waits for the offer's over to end (ctlb_key_begin holds while its data bursts are still
 * arriving, the bulk segments' included — #138) — the same turnaround the ARQ's ACK makes. It stops once this joiner
 * has the initiator's CONFIRM: the second airing is for an initiator that missed the first, and a CONFIRM says it did
 * not — a v4 REPLY airing is ~13 s, which would hold the plan handover behind it. */
static int pair_reply_stop(void)
{
#ifndef PAIRW_FAULT_REPLY_AFTER_CONFIRM      /* R-C3: pairwirehost t_reply_stops FAILS */
    return g_pwz_conf_seen;
#else
    return 0;
#endif
}
static void pair_reply_start(void)
{
    xch_spec s;
    unsigned i; uint8_t *p = (uint8_t *)&s;
    for (i = 0; i < sizeof s; i++) p[i] = 0;
    s.build = pair_build_reply; s.stop = pair_reply_stop; s.gap = pair_reply_gap; s.sent = pair_sent_reply;
    s.bulk = pair_reply_bulk;                            /* ct after every REPLY frame (#129) */
    s.dst = g_dmr_tg; s.group = 1u; s.pwr = PAIR_PWR;
    s.pns = (uint8_t)(CTLB_NS_PAIR | PAIR_KIND_REPLY); s.air = &g_pair_air[PAIR_KIND_REPLY];   /* one identity (#146 S3) */
    s.rung0 = g_pair_rung_n;                             /* continue round the pairing ladder */
    s.tries = (uint16_t)PAIR_RB_AIRS;
    xch_request(XCH_PAIR_REPLY, &s);
}

/* ── The RX fork. Returns 1 if these bytes were a pairing frame (handled or refused — either way the
 * authenticated path must not see them), 0 to pass them on to aesfh_ctrl_open.
 *
 * Note: returns 1 even when the policy refuses. A refused pairing frame is still a pairing frame; handing
 * it to the authenticated path would just produce a spurious CMAC rejection and muddy that counter. */
/* The joiner's check of the initiator's CONFIRM (pair_rx_frame). 1 = authentic. What it carries is acted on the first
 * time only (a repeat is the same bytes): a new net's plan-follows bit, a refusal's reason, or — a join — the net's root
 * and this radio's member index, opened from the wrap and the root put in use (unsaved, like any pairing's, until the
 * plan has arrived). A CONFIRM of the other kind (a join's wrap to a pairing joiner, or the reverse) is not this
 * exchange's and is refused. */
static int pair_confirm_check(uint8_t flags, const uint8_t *elem, const uint8_t *tag, const uint8_t *ext)
{
    uint8_t want[PAIR_TAG_LEN];
    if (((flags & PAIR_CF_JOIN) != 0u) != (g_pair_join != 0u)) return 0;
    if ((flags & PAIR_CF_REFUSED) || !g_pair_join) {          /* the initiator's proof: a new net, or a refusal */
        pair_kc_tag(want, g_pair_root, PAIR_KC_INITIATOR, g_pair_reply_session, flags, ext, g_pair_ids[0], g_pair_ids[1]);
        if (!pair_tag_eq(want, tag)) return 0;
        if (!g_pwz_conf_seen) {
            if (flags & PAIR_CF_REFUSED) g_pwz_refused = (uint8_t)(ext[0] ? ext[0] : 0xFFu);
            else g_pwz.plan_follows = (uint8_t)(flags & PAIR_CF_PLAN);
        }
        return 1;
    }
    /* a join: elem + ext + tag are the wrap of the net's root and this radio's index (the top of this file) */
    uint8_t in[AESFH_JOIN_LEN], root[32]; uint16_t idx = 0u; unsigned i;
    for (i = 0; i < PAIR_ELEM_LEN; i++) in[i] = elem[i];
    for (i = 0; i < PAIR_EXT_LEN; i++)  in[PAIR_ELEM_LEN + i] = ext[i];
    for (i = 0; i < PAIR_TAG_LEN; i++)  in[PAIR_ELEM_LEN + PAIR_EXT_LEN + i] = tag[i];
    if (!g_pq || !aesfh_join_unwrap2(root, &idx, in, g_pq->k, g_pq->ss, g_pair_reply_session, flags, g_pair_ids[1])) return 0;
    if (!g_pwz_conf_seen) {
        g_pair_join_idx = idx; g_pwz.idx = idx;
        g_pwz.plan_follows = (uint8_t)(flags & PAIR_CF_PLAN);
        pair_loaded(root);                                     /* the net's root in use; the pend keeps the previous key */
        v3lease_set_role(1u);                                  /* a joiner, as in any pairing (pair_complete) */
        /* and this radio's index for it: the plan and the clock come over under the root before anything is stored, and
         * the role's index (1) is another member's — two senders on one index would share control keystream */
#ifndef PAIRW_FAULT_JOIN_IDX_NOT_LIVE     /* R-C3: pairwirehost t_join_joiner FAILS */
        nid_join_live(idx, root);
#endif
        tsw_sync_soon();                                       /* the net's master is the time authority */
    }
    aesfh_wipe(root, sizeof root);
    return 1;
}

static int pair_rx_frame(const uint8_t *buf, unsigned len, uint32_t now_ms)
{
    uint8_t kind, role, elem[PAIR_ELEM_LEN], tag[PAIR_TAG_LEN], ext[PAIR_EXT_LEN];
    uint32_t session;
    pair_action a;

    if (len < PAIR_FRAME_LEN || !pair_frame_parse(buf, PAIR_FRAME_LEN, &kind, &session, &role, elem, tag, ext)) {
        /* A radio of the previous pairing version. Its frame is a pairing frame all the same (never the authenticated
         * path's), and radios of different versions cannot pair: refused, counted, and said — on the screen now, and by
         * the wizard when it gives up (PWZF_OLDVER), instead of "no radio answered". */
#ifndef PAIRW_FAULT_OLDVER_SILENT     /* R-C3: pairwirehost t_oldver FAILS */
        if (pair_frame_old(buf, len)) { g_pw_oldver++; ui_notify(UI_WARN, "PAIR REFUSED: OLD VERSION"); return 1; }
#endif
        /* the magic arrived but the frame did not parse: a pairing frame damaged on the air (#145). Logged as such, and the
         * `sct tape rxbad` trigger (sct.inc.c); it still goes on to the trust boundary, which refuses it. */
#ifndef PAIRW_FAULT_CORRUPT_UNSEEN    /* R-C3: pairwirehost t_corrupt FAILS */
        if (len >= 2u && buf[0] == PAIR_MAGIC0 && buf[1] == PAIR_MAGIC1) {
            pair_plog_add(PLOG_BADFRAME, 0u, 0u, 4u); tape_note_rxbad(); }
#endif
        return 0;
    }

    g_pw_rx++;
    /* The initiator's proof. Not a guess at the code (it carries no element and runs no SPAKE2), so it does not go
     * through the attempt policy: it is checked against the key this exchange derived, on this radio's own session,
     * while it waits for it — anything else is a stray and is dropped. A proof that does not verify is counted, never
     * acted on: this radio's REPLY proof already convinced the initiator, so a bad one here is not the initiator. */
    if (kind == PAIR_KIND_CONFIRM) {
        if (g_pwz.role == 1 && (g_pwz.step == PWZ_CONFIRM || g_pwz.step == PWZ_PLAN) && session == g_pair_reply_session) {
            if (pair_confirm_check(role, elem, tag, ext)) {
                pair_plog_add(PLOG_CONF_OK, kind, session, role);
                if (!g_pwz_conf_seen) { g_pwz_conf_seen = 1; g_pwz.matched = 1; g_pwz.gen++; pair_answered(); }
            } else { g_pwz_badtag++; pair_plog_add(PLOG_CONF_BAD, kind, session, role); }
        } else { g_pw_dup++; pair_plog_add(PLOG_CONF_STRAY, kind, session, (uint8_t)g_pwz.role); }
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
        pair_plog_add(PLOG_REREPLY, kind, session, (uint8_t)a);
        pair_reply_start();
        return 1;
    }
    /* The initiator's mirror of that: the joiner airs its REPLY twice (PAIR_RB_AIRS), and an initiator that already
     * loaded from the first is AWAIT_CONFIRM, so the second reads BUSY. It is the same, idempotent frame on this
     * session — a duplicate, not a refusal (counted as such, never shown as "PAIR REFUSED: BUSY" after a pairing that
     * worked). */
    if (a == PAIR_REJ_BUSY && kind == PAIR_KIND_REPLY && g_pair_init_loaded && session == g_pair_session) {
        g_pw_dup++;
        pair_plog_add(PLOG_REPLYDUP, kind, session, (uint8_t)a);
        /* A repeat REPLY says none of the handover's tries so far reached the joiner. A join's joiner opens the plan's
         * messages with the root its CONFIRM carries, so its tries went unopened (#143); a pairing's joiner holds the root
         * from its own REPLY and takes any authentic message as the proof, so a try that reached it would have stopped its
         * re-replies — its tries went to a joiner that was airing its REPLY, or did not hear them (#165). Either way they
         * were spent. Recorded here; the PLAN step (the console thread, where the handover is keyed) stops the handover and
         * starts it again after the CONFIRM's re-air. */
#ifndef PAIRW_FAULT_PAIRING_HO_RUNS_ON   /* R-C3: a pairing's handover is left spending its tries -> pairwirehost t_wizard FAILS */
        if (g_pwz.role == 0 && g_pwz.step == PWZ_PLAN) g_pair_rereply = 1u;
#else
        if (g_pwz.role == 0 && g_pwz.step == PWZ_PLAN && g_pair_join) g_pair_rereply = 1u;
#endif
        /* a repeat REPLY while finishing means the joiner has not had this radio's proof yet: air the CONFIRM again */
        if (g_pwz.role == 0 && g_pwz.step == PWZ_PLAN && !xch_busy(XCH_PAIR_CONFIRM)) pair_confirm_start();
        return 1;
    }
    if (a != PAIR_ACCEPT) {
        g_pw_refused++;
        pair_plog_add(PLOG_REFUSED, kind, session, (uint8_t)a);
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
        g_pw_badframe++; pair_plog_add(PLOG_BADFRAME, kind, session, 1u); ui_notify(UI_WARN, "PAIR NO CODE"); return 1;
    }
    /* the frame's kind must be the one this radio's role expects — an OFFER heard by an initiator (two radios both
     * started) or a REPLY heard by a joiner is not this exchange's next step. Dropped, not a spent guess. */
    if ((kind == PAIR_KIND_OFFER) != (g_pake_role == 1)) { g_pw_badframe++; pair_plog_add(PLOG_BADFRAME, kind, session, 2u); return 1; }
    if (!g_pq) { g_pw_badframe++; pair_plog_add(PLOG_BADFRAME, kind, session, 3u); return 1; }   /* cannot happen (pair_arm) */
    /* The frame waits for its blob (pq_try): the ML-KEM half arrives after it in the same over, and over repeat airings.
     * The first accepted frame is the one completed; a repeat while it waits is the same idempotent frame. */
    if (g_pq->pending) { g_pw_dup++; pair_plog_add(PLOG_PENDING, kind, session, 0u); pq_try(); return 1; }
    pair_plog_add(PLOG_TAKEN, kind, session, 0u);
    if (kind == PAIR_KIND_OFFER) {
        /* This radio is the joiner. An OFFER with PAIR_F_JOIN is an invitation into the inviter's net (the top of this
         * file). Its own element goes in the reply; the exchange completes once the initiator's ek is whole. */
        g_pair_join = (uint8_t)((role & PAIR_F_JOIN) ? 1u : 0u);
        if (g_pair_join && !g_pwz.join) { g_pwz.join = 1u; g_pwz.gen++; }
        { unsigned i; for (i = 0; i < PAIR_ELEM_LEN; i++) g_pair_reply_elem[i] = g_pq->pake.T[i]; }
        g_pair_reply_session = g_pair_session;
    }
    { unsigned i;
      for (i = 0; i < PAIR_ELEM_LEN; i++) g_pq->elem[i] = elem[i];
      for (i = 0; i < PAIR_TAG_LEN; i++)  g_pq->tag[i]  = tag[i]; }
    g_pq->src = g_ctlb_rx.src;                     /* the sender, now: later deliveries move g_ctlb_rx */
    /* a newly accepted frame gets its own SPAKE2 key (pq_try). Defensive: today a frame is only accepted on a fresh session
     * (a failed attempt ends it: pair_fail_attempt -> pwz_finish), so k_set is already 0 here */
    g_pq->k_set = 0u; aesfh_wipe(g_pq->k, sizeof g_pq->k);
    g_pq->pending = 1u;
    g_pqt.frame_tk = k_ticks ? k_ticks : 1u;
    pq_try();                                      /* complete now if its blob is already whole (a repeat airing) */
    return 1;
}

/* Complete the exchange once the peer's blob is whole — from pair_rx_frame (the frame came after its blob: a repeat) and
 * from every pair_service pass (the blob came after its frame: the usual case). Console thread. Nothing until the blob
 * is whole; a whole blob whose trailer fails is collected again (counted); then ML-KEM (the joiner encapsulates to the
 * ek, the initiator decapsulates the ct and wipes its dk) and pair_complete, as v3 completed on the frame itself. */
static void pq_try(void)
{
    pair_pq *q = g_pq;
    const uint8_t *blob;
    int role = g_pake_role;
    if (!q || !q->pending || role < 0) return;
    /* SPAKE2 first, on the frame alone, while its blob is still arriving (#138): it needs only the peer's element, and it
     * is the slow half — two scalar multiplications, measured 2.8 s on this MCU (7da157bd, `pair pq last:` finish=2795-
     * 2804 ms, with ML-KEM 394-423 ms). Run after the blob, it put ~3.2 s of computing between the peer's last burst and
     * this radio's answer: longer than the joiner's re-air gap, so the initiator's CONFIRM could never stop the second
     * ~13.6 s REPLY. A malformed element is caught here, as it was at the finish: one guess spent, nothing kept. */
#ifndef PAIRW_FAULT_PAKE_AFTER_BLOB   /* R-C3: SPAKE2 waits for the blob again -> pairwirehost t_pq FAILS */
    if (!q->k_set) {
#else
    if (!q->k_set && ctlb_bulk_data_whole(&q->park)) {
#endif
        const uint32_t t0 = k_ticks;
        if (spake2_finish(q->k, &q->pake, role, q->elem) != 0) {   /* a malformed element */
            q->pending = 0u;
            pair_fail_attempt(PWZF_MISMATCH);
            return;
        }
        q->k_set = 1u;
        g_pqt.pake_ms = k_ticks - t0;
    }
#ifndef PAIRW_FAULT_PQ_PARTIAL        /* R-C3: a part blob is used -> pairwirehost t_pq FAILS */
    /* whole as aired, or rebuilt from its parity units once any 198 of the 230 are parked (#160): the park is disarmed
     * first, so the RX thread cannot place a unit between the decoder's passes; a rebuild that fails its trailer is
     * collected again below, exactly as a wrong unit in a whole blob is */
    if (!ctlb_bulk_data_whole(&q->park)) {
        int n;
        if (ctlb_bulk_have(&q->park) < CTLB_BULK_NUNITS(PAIR_PQ_BLOB)) return;
        ctlb_bulk_disarm();
        if ((n = ctlb_bulk_rebuild(&q->park)) < 0) { pq_park_arm(q->park.sess); return; }   /* (cannot: counted above) */
        g_pq_rebuilt++; g_pq_rebuilt_units += (uint32_t)n;
    }
#endif
    /* the park holds the blob in order, unit u at u * 8: the bytes of the WHOLE unit array (not of its first 8-byte row,
     * which the KEM's 1,568-byte reads would overrun as far as C is concerned) */
    blob = (const uint8_t *)(const void *)q->park.unit;
    if (!pq_trailer_ok(blob)) {                    /* a CRC-16 let a wrong unit in (or a wrong blob was aired): again */
        g_pq_trailer_bad++;
        pq_park_arm(q->park.sess);
        return;
    }
    g_pqt.whole_tk = k_ticks ? k_ticks : 1u;
    if (role == 1) {                               /* the joiner: encapsulate to the initiator's ek */
        uint8_t m[32]; int bad;
        if (!gen_scalar32(m)) return;              /* a weak draw: the next pass tries again (gen_scalar32 prints why) */
        bad = aesfh_mlkem_encaps(q->u.tx, q->ss, blob, m) != 0;   /* refused when ek fails FIPS 203's modulus check */
        aesfh_wipe(m, sizeof m);
        if (bad) {                                 /* not an honest key: the frame is not answered, and costs a guess */
            g_pq_kembad++; q->pending = 0u;
            pair_fail_attempt(PWZF_MISMATCH);
            return;
        }
        aesfh_mlkem_h(q->ekh, blob, AESFH_MLKEM_EK);
        aesfh_mlkem_h(q->cth, q->u.tx, AESFH_MLKEM_CT);
        { unsigned i; for (i = 0; i < 16u; i++) q->u.tx[AESFH_MLKEM_CT + i] = q->cth[i]; }   /* the ct blob's trailer */
        q->tail.data = q->u.tx; q->tail.len = PAIR_PQ_BLOB; q->tail.sess = pair_pq_sess(PAIR_PQ_SESS_CT);
#ifndef PAIRW_FAULT_PQ_NO_PAR
        if (ctlb_bulk_par_make(q->tail.data, PAIR_PQ_BLOB, q->par) == 0) q->tail.par = q->par;   /* else refused at TX */
#endif
    } else {                                       /* the initiator: decapsulate the joiner's ct */
        unsigned i;
        int bad = aesfh_mlkem_decaps(q->ss, blob, q->u.dk) != 0;   /* refused only for a dk failing its own check */
        for (i = 0; i < 32u; i++) q->ekh[i] = q->u.dk[AESFH_MLKEM_DK_HEK_OFF + i];
        aesfh_mlkem_h(q->cth, blob, AESFH_MLKEM_CT);
        aesfh_wipe(q->u.dk, sizeof q->u.dk);       /* the decapsulation key is spent */
        if (bad) { g_pq_kembad++; q->pending = 0u; pair_fail_attempt(PWZF_MISMATCH); return; }
    }
    g_pqt.kem_ms = k_ticks - g_pqt.whole_tk;       /* (the joiner's draw of m included: a health-tested read, ~µs) */
    ctlb_bulk_disarm();                            /* the blob is in: nothing more is parked */
    q->pending = 0u; q->kem = 1u;
    {   const uint32_t t0 = k_ticks;
        int ok;
        if (role == 1) {
            if ((ok = pair_complete(q->elem, 0, q->src)) != 0) { g_pair_replied = 1; pair_reply_start(); }
        } else {
            if ((ok = pair_complete(q->elem, q->tag, q->src)) != 0) { g_pair_init_loaded = 1; pair_answered(); }   /* proven — the beacon ends */
        }
        g_pqt.fin_ms = k_ticks - t0;
        if (ok) g_pqt.done_tk = k_ticks ? k_ticks : 1u;   /* the answer's clock starts: its first airing stamps air1_tk */
    }
}

/* ═══ The interactive flow ═════════════════════════════════════════════════════════════════════
 * `pair auto`          initiator: draw a 6-digit code, show it, open the window, air an OFFER
 * `pair join <code>`   joiner:    type the code shown on the initiator
 * `pair cancel`        both:      stop it; anything it put in use comes back out (the wizard decides everything else)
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
 * ── One SPAKE2 call path
 * spake2_start / spake2_finish (crypto-core) and pair_loaded (crypto_cmds.inc.c) are driven from here only. The
 * hand-driven `pair pw` / `pair fin` that also drove them were retired with the hybrid pairing (#129): they could only
 * make a SPAKE2-only root. */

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
    /* a new session (#146 S3): its frames' airings count from 0, and no part-built frame of the last session may take its
     * rows — a frame's transport identity is its sender, kind and length; only the session byte inside it differs */
    { unsigned i; for (i = 0; i < sizeof g_pair_air; i++) g_pair_air[i] = 0u; }
#ifndef PAIRW_FAULT_KEEPS_OLD_FRAME      /* R-C3: the last session's part-built frame survives -> pairwirehost t_s3_session FAILS */
    ctlb_rx_drop_pair(&g_ctlb_rx);
#endif
    pair_code_str(code, g_pair_code);
    g_pair_session = pair_session_from_code(g_pair_code, PAIR_CODE_DIGITS);
    /* the hybrid half first (its blobs' CRC sessions come from the session): the arena, and the initiator's key pair */
    if (!pq_arm(role)) { aesfh_wipe(x, sizeof x); return 0; }
    if (!pair_open_window(&g_pairst, now_ms, g_pair_session)) { aesfh_wipe(x, sizeof x); pq_end(); return 0; }   /* refused: locked out */
    pair_park_arm(now_ms);          /* stop hopping for the window — see pair_park_arm() */
    spake2_start(&g_pq->pake, role, g_pair_code, (size_t)PAIR_CODE_DIGITS, x);
    aesfh_wipe(x, sizeof x);                             /* the scalar lives in the session (the arena); no stack copy */
    g_pake_role = role;
    g_pair_rung_n = 0u;                                  /* a new pairing starts at the ladder's first rung */
    g_pair_have_code = 1; g_pair_is_initiator = (uint8_t)(role == 0);
    g_pair_init_loaded = 0; g_pair_replied = 0;   /* fresh beacon-convergence state per pairing */
    g_pair_rereply = 0u;                      /* ...and no re-reply carried over from an earlier exchange (#143) */
    g_pair_plog_n = 0u;                            /* the pair log shows this exchange only */
    rxo_reset();                                   /* ...and so does the receive log beneath it (#145) */
#ifndef PAIRW_FAULT_HO_STALE           /* R-C3 (#141): the last pairing's handover outcome decides this one -> pairwirehost FAILS */
    bpw_pair_handover_new();                       /* ...and no handover outcome: a previous join's "delivered" is not this one's */
#endif
    /* a pairing (not a join) until the invite or the joiner's offer says otherwise; this radio's DMR ID is the one its
     * proof binds (the other's comes with the frame that completes the exchange) */
    g_pair_join = 0u; g_pair_ids[0] = g_pair_ids[1] = 0u; g_pair_ids[role ? 1 : 0] = rid_dmr_id() & 0x00FFFFFFu;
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
    /* a join: the wrap is the proof (its SIV is a MAC under the exchange's key) — elem, ext, tag in the wrap's order */
    if ((g_pair_conf_flags & PAIR_CF_JOIN) && !(g_pair_conf_flags & PAIR_CF_REFUSED))
        return (unsigned)pair_frame_build_x(m, PAIR_KIND_CONFIRM, g_pair_session, g_pair_conf_flags, g_pair_wrap,
                                            g_pair_wrap + PAIR_ELEM_LEN + PAIR_EXT_LEN, g_pair_wrap + PAIR_ELEM_LEN);
    pair_kc_tag(tag, g_pair_root, PAIR_KC_INITIATOR, g_pair_session, g_pair_conf_flags, g_pair_conf_ext, g_pair_ids[0], g_pair_ids[1]);
    n = (unsigned)pair_frame_build_x(m, PAIR_KIND_CONFIRM, g_pair_session, g_pair_conf_flags, ZERO, tag, g_pair_conf_ext);
    aesfh_wipe(tag, sizeof tag);
    return n;
}
static void pair_confirm_start(void)
{
    xch_spec s;
    unsigned i; uint8_t *p = (uint8_t *)&s;
    for (i = 0; i < sizeof s; i++) p[i] = 0;
    s.build = pair_build_confirm; s.gap = pair_confirm_gap; s.sent = pair_sent_confirm;
    s.dst = g_dmr_tg; s.group = 1u; s.pwr = PAIR_PWR;
    /* one identity across every re-air (#146 S3): a joiner adds each airing's rows — fresh parity — to those it holds */
    s.pns = (uint8_t)(CTLB_NS_PAIR | PAIR_KIND_CONFIRM); s.air = &g_pair_air[PAIR_KIND_CONFIRM];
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
#ifndef PAIRW_FAULT_PQ_OUTLIVES       /* R-C3: the key pair / secrets outlive the pairing in the arena -> pairwirehost t_pq FAILS */
    pq_end();                             /* the session: the park off, the arena (the SPAKE2 scalar, dk, ss, k, the blobs) wiped */
#endif
#ifndef PAIRW_FAULT_REFUSAL_OUTLIVES   /* R-C3: the refusal survives the pairing -> pairwirehost FAILS */
    bpw_pair_refused_clear();             /* the handover refusal ends with the pairing */
#endif
    aesfh_wipe(g_pwz.code, sizeof g_pwz.code);                            /* a finished pairing shows no code */
    aesfh_wipe(g_pair_code, sizeof g_pair_code);   /* the SPAKE2 password itself */
    aesfh_wipe(g_pair_wrap, sizeof g_pair_wrap);   /* the wrapped root: of no use without the exchange's key, gone anyway */
    g_pair_join = 0u; g_pair_refusing = 0u; g_pwz_refused = 0u; g_pair_ho = 0u; g_pair_rereply = 0u;
    g_pair_conf_ext[0] = g_pair_conf_ext[1] = 0u; g_pair_ids[0] = g_pair_ids[1] = 0u;
}

/* The one finish. ok=1: this radio saves (pair_decide(1) — key, role, the deferred plan). ok=0: whatever the exchange
 * put in use comes back out (pair_decide(0)), so "nothing was changed" is true. Then the park: a joiner that saved
 * lingers on the pairing channel (the plan's last ACK is still owed), anything else goes home now. */
static void pwz_finish(int ok, uint8_t fail)
{
    ctlb_rx_expect_peer(0u, 0u, 0u);              /* #165: the wizard no longer waits on its peer */
    /* a pairing that did not succeed must not keep handing the plan over under the key it is about to give back: the
     * joiner would open it, adopt it and save — a split pair (one side paired, the other undone). */
#ifndef PAIR_FAULT_NO_HO_ABORT            /* R-C3: keep handing the plan over after a cancel -> pairwirehost FAILS */
    if (!ok && g_pwz.role == 0) bpw_pair_handover_abort();
#endif
    if (pair_pending()) (void)pair_decide(ok);
    else if (g_pairst.phase == PAIR_AWAIT_CONFIRM) (void)pair_confirm(&g_pairst, ok);   /* close the policy's state */
    /* An inviter whose joiner is in: the whole net learns the new member (and a member that may be granted mastership
     * later has it) — once the joiner's linger is over and both radios are back on the net's channel. The joiner itself
     * is sent it under the ARQ too (#155): g_pair_ids[1], the REPLY's source, as the handover addressed it. */
#ifndef PAIRW_FAULT_JOIN_NO_BCAST     /* R-C3: pairwirehost t_join FAILS */
    if (ok && g_pwz.role == 0 && g_pair_join) nreg_bcast_soon(PAIR_LINGER_MS + PAIR_PARK_MARGIN_MS, 0u,
#ifndef PAIRW_FAULT_JOIN_BCAST_NO_JOINER   /* R-C3: pairwirehost t_join FAILS */
                                                              g_pair_ids[1]
#else
                                                              0u
#endif
                                                              );
#endif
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

/* Complete the exchange from a peer element, once the hybrid half is in (pq_try: g_pq->ss, ekh, cth). peer_tag = the
 * joiner's proof (this radio is the initiator), or 0 (it is the joiner: it computes its own proof for the reply). src =
 * the frame's sender. Returns 1 when the exchange's key is agreed: a pairing's root is in use (unsaved), an inviter has
 * admitted (or refused) the joiner, a joiner of a net waits for the root in the CONFIRM. */
static int pair_complete(const uint8_t peer[PAIR_ELEM_LEN], const uint8_t *peer_tag, uint32_t src)
{
    uint8_t root[32];                                    /* the exchange's key: a pairing's new root, or a join's */
    int initiator = (g_pake_role == 0);
    pair_pq *q = g_pq;
    if (g_pake_role < 0 || !q || !q->kem || !q->k_set) return 0;   /* SPAKE2 (q->k) ran on the frame (pq_try) */
    /* v4: the exchange's key binds both SPAKE2 elements (T_A the initiator's), H(ek), H(ct), and both secrets. */
#ifndef PAIRW_FAULT_PQ_ROOT_IGNORES_KEM   /* R-C3: the root is SPAKE2's alone (a recording breaks it) -> pairwirehost t_pq FAILS */
    aesfh_pair_root_v4(root, initiator ? q->pake.T : peer, initiator ? peer : q->pake.T, q->ekh, q->cth, q->k, q->ss);
#else
    { unsigned i; for (i = 0; i < 32u; i++) root[i] = q->k[i]; }
#endif
    if (!g_pair_join) { aesfh_wipe(q->k, sizeof q->k); aesfh_wipe(q->ss, sizeof q->ss); }   /* only a join's wrap needs them */
    /* The other radio's DMR ID: the source of the frame that completed the exchange (the joiner's REPLY, the initiator's
     * OFFER — recorded when it was delivered, pair_rx_frame). Both proofs bind it with this radio's own. */
    g_pair_ids[initiator ? 1 : 0] = src & 0x00FFFFFFu;
    if (initiator) {
        /* Check the joiner's proof before anything is decided. A different code gives a different key, so the tag cannot
         * verify: the wrong code is caught here, nothing is put in use or admitted, and one guess is spent. */
        uint8_t want[PAIR_TAG_LEN];
        pair_kc_tag(want, root, PAIR_KC_JOINER, g_pair_session, pair_flag_join(), 0, g_pair_ids[0], g_pair_ids[1]);
        if (!peer_tag || !pair_tag_eq(want, peer_tag)) {
            g_pwz_badtag++;
            aesfh_wipe(root, sizeof root);
            pair_fail_attempt(PWZF_MISMATCH);
            return 0;
        }
    } else {
        pair_kc_tag(g_pair_reply_tag, root, PAIR_KC_JOINER, g_pair_session, pair_flag_join(), 0, g_pair_ids[0], g_pair_ids[1]);
    }
    pair_result(&g_pairst, xch_now(), 1);
    { unsigned i; for (i = 0; i < 32u; i++) g_pair_root[i] = root[i]; }   /* checks the CONFIRM; wiped at the end */
    pwz_peer(src);
    g_pwz.found = 1;
    if (initiator) {
        /* Who may be in the net: a new net's two radios (pairing), or the joiner against the registry (a join: admitted
         * and STORED here, before the CONFIRM that grants its index can air). A refusal is not a wrong code — the proof
         * verified — so it spends no guess: the CONFIRM says it, under this radio's proof, and nothing is put in use. */
        uint16_t idx = 0u;
        const int e = g_pair_join ? nreg_admit(g_pair_ids[1], &idx) : nreg_pair_check(g_pair_ids[0], g_pair_ids[1]);
        g_pwz.matched = 1;                               /* its proof verified above */
#ifdef PAIRW_FAULT_REFUSAL_IGNORED    /* R-C3: the registry's refusal is not acted on -> pairwirehost t_join FAILS */
        if (0) {
#else
        if (e != AESFH_REG_OK) {
#endif
            g_pair_refusing = (uint8_t)(e ? e : 0xFF); g_pair_conf_ext[0] = g_pair_refusing; g_pair_conf_ext[1] = 0u;
            g_pair_conf_flags = (uint8_t)(PAIR_CF_REFUSED | (g_pair_join ? PAIR_CF_JOIN : 0u));
            g_pwz.plan_follows = 0u;
            puts_("pair: the joiner (DMR ID "); putdec(g_pair_ids[1]); puts_(") is REFUSED — registry reason ");
            putdec((uint32_t)g_pair_refusing); puts_(" (1 reserved/oversize ID, 2 already a member, 3 low 16 bits clash, 4/5 full, 16 not stored)\n");
        } else if (g_pair_join) {
            /* The inviter changes nothing of its own: no root (the net's is handed over, wrapped), no role, no mastership
             * seizure, no counter restart, no undo state. */
            g_pair_join_idx = idx; g_pwz.idx = idx;
            g_pwz.plan_follows = (uint8_t)(bp_plan_ready() > 0 ? 1u : 0u);   /* handed over once the CONFIRM has aired */
            g_pair_conf_flags = (uint8_t)(PAIR_CF_JOIN | (g_pwz.plan_follows ? PAIR_CF_PLAN : 0u));
            if (aesfh_join_wrap2(g_pair_wrap, q->k, q->ss, g_pair_session, g_pair_conf_flags, g_pair_ids[1], g_hseed, idx) != 0) {
                /* unreachable: the registry admitted a 24-bit ID; refused all the same rather than airing nothing */
                g_pair_refusing = AESFH_REG_E_ID; g_pair_conf_ext[0] = g_pair_refusing;
                g_pair_conf_flags = (uint8_t)(PAIR_CF_REFUSED | PAIR_CF_JOIN); g_pwz.plan_follows = 0u;
            } else { puts_("pair: invited DMR ID "); putdec(g_pair_ids[1]); puts_(" as member "); putdec(idx); puts_(" (stored)\n"); }
        }
    }
    /* A pairing (a new net), not refused: the new root goes in use (pair_loaded: unsaved, the pend keeps the previous key),
     * with its role. A joiner of a net loads nothing yet: the root, its index and the time sync come with the CONFIRM
     * (pair_confirm_check). */
#ifndef PAIR_FAULT_JOIN_REROOTS       /* R-C3: the inviter is treated like a pairing's initiator -> pairwirehost t_join FAILS */
    if (!g_pair_join && !g_pair_refusing) {
#else
    if (!g_pair_refusing && (initiator || !g_pair_join)) {
#endif
        pair_loaded(root);
        /* Pairing assigns the v3 role: initiator 0, joiner 1 — the same asymmetry as the master below. Without it two
         * freshly paired radios both sit at the default 0 and draw the same v3 IV_0 sequence; dmr_over refuses an
         * encrypted v3 over until a role is assigned. A failed write is already a fault (E-0602) inside v3lease_set_role.
         * (An undo puts the previous role back: pair_decide.)
         * Immediately after the root goes in use (pair_loaded has already snapshotted the previous role for an undo): set
         * after the plan push, whose bandplan_save (a flash erase) leaves a window, a preempting t_service could seal CFG /
         * NAME adverts under the new key with the old index — possibly the peer's. */
        v3lease_set_role((uint8_t)(initiator ? 0u : 1u));
        if (initiator) {
            /* The seed is only half the net. The hop channel is f(seed, time, range), so pairing must also settle the
             * range or two correctly-paired radios hop apart and neither can tell (measured: 440025 vs 440075). The
             * initiator is master; the handover is addressed to the joiner and runs under ARQ. It is a step of the
             * pairing: PAIRED means it arrived. */
            g_pwz.plan_follows = (uint8_t)(bpw_pair_master_push(src) ? 1u : 0u);
            g_pair_ho = g_pwz.plan_follows;           /* started: a repeat REPLY restarts it (pair_service, #165) */
            g_pair_conf_flags = g_pwz.plan_follows;
        } else {
            /* the joiner now belongs to the initiator's net, whose master is the time authority: sync to it now
             * (a background exchange — it waits for the channel to go quiet, i.e. for the pairing's own traffic) */
            tsw_sync_soon();
        }
    }
    aesfh_wipe(root, sizeof root);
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

/* An authentic control message proves the pairing's peer holds the exchange's root (ctl_msg.inc.c ctlm_deliver: it ends
 * the reply beacon; pair_peer_proved) — when the key in use IS that root. A pairing's joiner puts it in use at
 * pair_complete. A join's joiner holds no root of the inviter's net until the CONFIRM's wrap opens: until then an
 * authentic message is under its previous key, from its previous net, and says nothing about the inviter; and after it,
 * the CONFIRM was the proof. 1 = a message proves the peer. */
static int pair_msg_proves(void)
{
#ifndef PAIRW_FAULT_JOIN_PROVED_BY_MSG    /* R-C3: pairwirehost t_join_joiner FAILS */
    if (g_pair_join && g_pwz.role == 1 && !g_pwz_conf_seen) return 0;
#endif
    return 1;
}
/* RX-side evidence, recorded only (pair_service decides). */
static void pair_peer_proved(uint32_t src)
{
    if (g_pwz.role != 1 || g_pwz.step != PWZ_CONFIRM || g_pwz.matched || !pair_msg_proves()) return;
    if (g_pwz.peer && src != g_pwz.peer) return;          /* a pairing's: another radio of the new net cannot exist yet */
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
/* A registry refusal (AESFH_REG_E_*, or the inviter's own store) as the wizard's reason: the joiner's DMR ID is the
 * problem (in the net already, its low 16 bits taken, reserved) — change it — or the net cannot take another member. */
static uint8_t pair_refusal_fail(uint8_t why)
{
    return (why == AESFH_REG_E_ID || why == AESFH_REG_E_DUP || why == AESFH_REG_E_LOW16) ? PWZF_DMRID : PWZF_NETFULL;
}
/* The save already decided. Leaving DMR ends a live wizard with an undo — except one whose peer has committed: a joiner
 * holding the plan it ACKed (the initiator saved on that ACK) or a CONFIRM with no plan to follow, and an initiator whose
 * handover was ACKed (the joiner adopted it). Undoing those would split the pair. The no-plan initiator is undone —
 * nothing tells it the CONFIRM arrived. */
static int pwz_save_decided(void)
{
#ifndef PAIRW_FAULT_MODE_UNDOES_DECIDED     /* R-C3 */
    if (g_pwz.role == 1)
        return !g_pwz_plan_refused && !g_pwz_refused && (g_pwz.plan_done || (g_pwz_conf_seen && !g_pwz.plan_follows));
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
    /* #165: the joiner waits on its peer — for the CONFIRM, then the plan handover: rows of the peer's messages whose header
     * was lost are placed by their CRC (ctlb_rx_expect_peer). Addressed to this radio, as the handover is. */
#ifndef PAIRW_FAULT_NO_PEER_EXPECT        /* R-C3: no peer expectation -> pairwirehost t_peer_expect FAILS */
    if (g_pwz.role == 1u && g_pwz.peer && (g_pwz.step == PWZ_CONFIRM || g_pwz.step == PWZ_PLAN))
        ctlb_rx_expect_peer(g_pwz.peer, g_dmr_id, now);
#endif
    /* A pairing is a DMR exchange: out of DMR this radio neither sends (the exchange engine closes its jobs unsent) nor
     * hears. The no-plan initiator's "CONFIRM done + a quiet re-reply period" would then pass with nothing aired and it
     * would save, while the joiner — never sent the CONFIRM — timed out and undid: a split pair. Leaving DMR ends the
     * wizard, undone, on both (pwz_leave_dmr keeps a save already decided). */
#ifndef PAIRW_FAULT_WIZ_SURVIVES_MODE     /* R-C3 */
    if (g_mode != MODE_DMR) { pwz_leave_dmr(); return; }
#endif
    switch (g_pwz.step) {
    case PWZ_OFFER: case PWZ_LISTEN:
        pq_try();                                        /* a frame waiting for its blob (#129): complete it once it is whole */
        if (g_pwz.step != PWZ_OFFER && g_pwz.step != PWZ_LISTEN) break;   /* it completed (or failed) just now */
        if (left <= 0)
            pwz_finish(0,
#ifndef PAIRW_FAULT_OLDVER_SILENT
                       (g_pw_oldver != g_pwz_oldver0                 /* a radio of the previous pairing version was heard */
#ifndef PAIRW_FAULT_CTL_OLDVER_SILENT     /* R-C3: pairwirehost t_oldver FAILS */
                        || g_ctlb_rx.n_oldver != g_pwz_ctlold0       /* ...or of the previous transport (v1.2.0): #146 S4 */
#endif
                       ) ? PWZF_OLDVER :
#endif
                       (g_pwz.role == 1 && g_pairst.n[PAIR_REJ_SESSION] != g_pwz_sess_rej0) ? PWZF_OTHERCODE : PWZF_NOPEER);
        break;
    case PWZ_CONFIRM:                                    /* the joiner, waiting for the initiator's CONFIRM */
        if (g_pwz_refused) {                             /* the inviter refused this radio (its proof verified): why */
            if (!g_tx_active && !radio_rx_call_active()) pwz_finish(0, pair_refusal_fail(g_pwz_refused));
            break;
        }
        if (g_pwz_plan_refused) {                        /* the plan came and this radio refused it */
            if (!g_tx_active && !radio_rx_call_active()) pwz_finish(0, PWZF_PLAN);
            break;
        }
        if (g_pwz.plan_done || (g_pwz_conf_seen && !g_pwz.plan_follows)) {   /* nothing more is coming: save */
            if (!g_tx_active && !radio_rx_call_active()) pwz_finish(1, PWZF_NONE);
            break;
        }
        if (g_pwz_conf_seen) { g_pwz_deadline = now + PAIR_FINISH_MS; pwz_set(PWZ_PLAN, PWZF_NONE); break; }
        /* #146 S3: the CONFIRM this joiner waits for has a known identity (the initiator, its kind, its length), so its rows
         * are placed by their CRC even from an airing whose header was lost (2026-12-07: 5 of 6 headers lost, rows arrived) */
#ifndef PAIRW_FAULT_NO_EXPECT             /* R-C3: no expectation -> a header-lost CONFIRM is never rebuilt -> pairwirehost t_s3_expect FAILS */
        if (g_pwz.peer) ctlb_rx_expect(&g_ctlb_rx, g_pwz.peer, (uint8_t)(CTLB_NS_PAIR | PAIR_KIND_CONFIRM),
                                       (PAIR_FRAME_LEN + CTLB_BULK_UNIT - 1u) / CTLB_BULK_UNIT, now);
#endif
        /* #149: not while its last REPLY can still be answered — the job still airing, or the initiator's answer window
         * (PAIR_RB_GAP_MS, its worst path to the CONFIRM's first burst) since that airing ended. Without it the deadline that
         * passed during the last REPLY fired at its unkey, and the CONFIRM answering it arrived 0.3 s later, whole, a stray. */
        if (left <= 0) {
#ifndef PAIRW_FAULT_LOST_AT_UNKEY        /* R-C3: give up at the deadline whatever is in flight -> pairwirehost t_s3_answer FAILS */
            if (xch_busy(XCH_PAIR_REPLY) || (uint32_t)(now - g_pair_reply_end) < PAIR_ANSWER_MS) break;
#endif
            if (!g_tx_active && !radio_rx_call_active()) pwz_finish(0, PWZF_LOST);
            break;
        }
        if ((int32_t)(now - g_pwz_next_rereply) >= 0 && !xch_busy(XCH_PAIR_REPLY)) {
            pair_reply_start(); g_pwz_next_rereply = now + PAIR_REREPLY_MS;
        }
        break;
    case PWZ_PLAN:
        if (g_tx_active || radio_rx_call_active()) break;   /* a decision may write flash: not mid-call */
        if (g_pwz.role == 0) {
            /* A joiner that re-replied (pair_rx_frame) had none of the handover's tries: a join's could not open them
             * (rej_auth), a pairing's did not hear them (airing its REPLY, or under the rung that reaches it). Stop the
             * handover; it starts again below, fresh, once the CONFIRM's re-air is done. First in the pass, before the
             * verdict is read: a handover whose tries ran out meanwhile (3) is restarted, not failed. A delivered one (2) is
             * left alone — its ACKs came from a joiner holding the root.
             * (#165, HW 2026-12-09/10, re-keys started by the weaker sender: 3 of 4 failures spent their only try at the rung that
             * reaches the joiner while it aired its repeat REPLY; the CONFIRM's re-air then got through, and the one try left
             * was under that rung. A pairing's handover used to run on here, on the reasoning that its joiner holds the root.)
             * (#143, HW 2026-12-06 15:25Z/15:47Z, a join over a path that had passed: one lost CONFIRM failed it. A v4 REPLY carries the
             * 1.5 KB ciphertext, ~13.6 s, so a re-reply cycle — 12 s quiet, that airing, then the CONFIRM — ran past the ARQ's
             * 5 x 7.5 s: FAIL PLAN, with the CONFIRM re-air still queued behind the joiner's REPLY.) The step's deadline is
             * NOT moved: the restart still finishes inside PAIR_FINISH_MS, which is also how long both radios stay parked on
             * the pairing channel — a later deadline would hand the plan over after the park, off the channel. One re-reply
             * cycle is ~30-40 s, so the finish holds two or three. */
            if (g_pair_rereply) {
                g_pair_rereply = 0u;
#ifndef PAIRW_FAULT_HO_RUNS_ON     /* R-C3: the handover keeps spending tries the joiner never had -> pairwirehost t_join_master + t_wizard FAIL */
                if (g_pair_ho && bpw_pair_handover_state() != 2) { bpw_pair_handover_abort(); g_pair_ho = 0u; g_pw_ho_restart++; }
#endif
            }
            /* A join hands its plan over once its CONFIRM has aired: the joiner opens the plan's messages with the root that
             * CONFIRM carries. A lost CONFIRM: the joiner re-replies, which stops the handover (pair_rx_frame, #143) and airs
             * the CONFIRM again; the handover starts again here, fresh, once that airing is done. A pairing's handover
             * started with its completion (bpw_pair_master_push: the new term) and is restarted here the same way (#165).
             * No new term either way: this radio is the master already (bpw_join_push). */
            if (!g_pair_refusing && g_pwz.plan_follows && !g_pair_ho && !xch_busy(XCH_PAIR_CONFIRM)) {
                g_pair_ho = 1u;
                if (!bpw_join_push(g_pwz.peer)) { pwz_finish(0, PWZF_PLAN); break; }
            }
            int h = g_pwz.plan_follows ? bpw_pair_handover_state()
                  : (xch_busy(XCH_PAIR_CONFIRM) || (uint32_t)(now - g_pwz_conf_t) < PAIR_CONF_QUIET_MS) ? 1 : 2;   /* the no-plan quiet period */
#ifdef PAIR_FAULT_NOPLAN_NO_QUIET         /* R-C3: save the moment the CONFIRM airings end -> pairwirehost t_wizard FAILS */
            if (!g_pwz.plan_follows) h = xch_busy(XCH_PAIR_CONFIRM) ? 1 : 2;
#endif
#ifdef PAIR_FAULT_COMMIT_EARLY            /* R-C3: commit without waiting for the plan -> pairwirehost t_wizard FAILS */
            h = 2;
#endif
            /* a refusal is finished, undone (nothing was in use), once its CONFIRM has had its quiet period */
            if (h == 2 && g_pair_refusing) pwz_finish(0, pair_refusal_fail(g_pair_refusing));
            else if (h == 2) { g_pwz.plan_done = (uint8_t)g_pwz.plan_follows; pwz_finish(1, PWZF_NONE); }
            else if (h == 3) pwz_finish(0, bpw_pair_handover_noclock() ? PWZF_NOCLOCK : PWZF_PLAN);
            else if (left <= 0) pwz_finish(0, PWZF_LOST);
        } else {
            if (g_pwz_refused) pwz_finish(0, pair_refusal_fail(g_pwz_refused));
            else if (g_pwz.plan_done) pwz_finish(1, PWZF_NONE);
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
    /* the wizard offers "Invite to my net" on a radio that holds a net key and is its master (RAM reads only: the
     * panel's thread); pair_cmd_invite still checks everything else and says why when it refuses */
    v->can_invite = (uint8_t)(nid_member(0, 0, 0) && bp_is_master());
    /* the key transfer's progress: a RAM read of the park the RX thread fills (a session ending meanwhile wipes it to
     * len 0, so the count reads 0 — never past the bitmap). 1 % from the first unit, so "arriving" never reads as 0. */
    {
        pair_pq *q = g_pq;
        unsigned have = q ? ctlb_bulk_have(&q->park) : 0u, all = CTLB_BULK_NUNITS(PAIR_PQ_BLOB);
        unsigned pct = have >= all ? 100u : have * 100u / all;
        v->key_pct = (uint8_t)(have && !pct ? 1u : pct);
    }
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
    puts_(" ho-restart=");     putdec(g_pw_ho_restart);   /* join handovers restarted after a lost CONFIRM (#143) */
    puts_(" oldver=");         putdec(g_pw_oldver);   /* frames from a radio of the previous pairing version, refused */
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
                                               "NOCLOCK", "NOSTART", "PLAN", "MODE", "UNDECIDED",
                                               "DMRID", "NETFULL", "OLDVER", "NOTMASTER", "NONET" };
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
      if (g_pwz.join) { puts_(" join=1 idx="); putdec(g_pwz.idx); }   /* a join: the member index granted / received */
      puts_(" arq-aborted="); putdec(g_ctlb_arq_aborted); puts_(" held="); putdec(g_ctlb_arq_held);
      if (g_pwz.step == PWZ_OFFER) { puts_(" code="); puts_(g_pwz.code); } }   /* the code the screen shows (bench reads it) */
#if !defined(MON_HOST_BUILD)
    if (g_pend.pending) puts_(" AWAITING-CONFIRM");          /* in use, not saved: the wizard decides (or `pair cancel`) */
    puts_(" confirmed="); putdec(g_pend.n_confirm); puts_(" undone="); putdec(g_pend.n_undo);
#endif
    puts_("\n");
    /* the hybrid half (#129): how much of the peer's blob is parked, whether a frame waits for it, and what went wrong —
     * a whole blob whose trailer failed (collected again), a key that failed FIPS 203's check, a start refused because the
     * RF tape held the memory. A pairing stuck at "blob=190/198 waiting" is a weak link; one at 0/198 is no blob at all.
     * blob= counts parity units too (#160): any 198 of the 230 complete it, so it can read past 198 while units stream
     * in; rebuilt=N/+u = N blobs completed from parity, u data units rebuilt in all. */
    puts_("pair pq: armed="); putdec(g_pq ? 1 : 0);
    if (g_pq) { puts_(" blob="); putdec(ctlb_bulk_have(&g_pq->park)); puts_("/"); putdec(CTLB_BULK_NUNITS(PAIR_PQ_BLOB));
                puts_(g_pq->pending ? " waiting" : ""); puts_(g_pq->kem ? " kem-done" : ""); }
    puts_(" trailer-bad="); putdec(g_pq_trailer_bad);
    puts_(" rebuilt=");     putdec(g_pq_rebuilt); puts_("/+"); putdec(g_pq_rebuilt_units);
    puts_(" kem-bad=");     putdec(g_pq_kembad);
    puts_(" arena-refused="); putdec(g_pq_arena_refused);
    puts_("\n");
    /* the last pairing's timeline (g_pqt): "-" for a step it never reached. frame->whole near one airing (~13 s) = the
     * blob came whole in the frame's own over; more = a repeat airing filled it. pake = SPAKE2 on the frame, while the
     * blob arrives; kem + finish = what is left after the blob (the answer's own latency). done->air = how long this
     * radio's answer waited for the channel after the crypto finished. */
    puts_("pair pq last: frame->whole="); pqt_put(g_pqt.frame_tk, g_pqt.whole_tk);
    puts_(" pake=");                     if (g_pqt.pake_ms) { putdec(g_pqt.pake_ms); puts_("ms"); } else puts_("-");   /* SPAKE2, on the frame */
    puts_(" kem=");                      if (g_pqt.whole_tk) { putdec(g_pqt.kem_ms); puts_("ms"); } else puts_("-");
    puts_(" finish=");                   if (g_pqt.whole_tk) { putdec(g_pqt.fin_ms); puts_("ms"); } else puts_("-");
    puts_(" done->air=");                pqt_put(g_pqt.done_tk, g_pqt.air1_tk);
    puts_("\n");
    /* the pair log (#143), oldest first: how long ago (s), rx/tx, the frame, its session byte (s=) and the session this
     * radio replied on (r=), the wizard's step then (1 OFFER 2 LISTEN 3 CONFIRM 4 PLAN 5 DONE 6 FAIL), what was done, aux
     * (refused/re-reply: the policy's action; CONFIRM: the role byte, a stray's: this radio's role; tx: the level, +128 failed;
     * badframe: 1 no code armed, 2 the wrong kind for this role, 3 no session, 4 damaged on the air — magic intact, parse failed) */
    {
        static const char *const ev[] = { "?", "taken", "refused", "pending", "rereply", "replydup", "conf-ok", "conf-bad",
                                          "conf-STRAY", "badframe", "aired" };
        unsigned n = g_pair_plog_n < PAIR_PLOG_N ? g_pair_plog_n : PAIR_PLOG_N, i;
        uint16_t now = (uint16_t)(xch_now() >> 6);
        puts_("pair log: "); putdec((int)g_pair_plog_n); puts_(" events\n");
        for (i = 0; i < n; i++) {
            const pair_plog *e = &g_pair_plog[(uint16_t)(g_pair_plog_n - n + i) % PAIR_PLOG_N];
            uint32_t age = (uint32_t)(uint16_t)(now - e->t) * 64u;
            puts_("  -"); putdec((int)(age / 1000u)); putc_('.'); putdec((int)(age % 1000u / 100u));
            puts_(e->ev == PLOG_TX ? " tx " : " rx ");
            puts_(e->kind == PAIR_KIND_OFFER ? "OFFER" : e->kind == PAIR_KIND_REPLY ? "REPLY" : e->kind == PAIR_KIND_CONFIRM ? "CONFIRM" : "?");
            puts_(" s="); puthex(e->sess, 2); puts_(" r="); puthex(e->rsess, 2);
            puts_(" step="); putdec(e->step); putc_(' '); puts_(e->ev < sizeof ev / sizeof ev[0] ? ev[e->ev] : "?");
            puts_(" aux="); putdec(e->aux); putc_('\n');
        }
    }
    rxo_print();                                    /* the transport beneath it: every over and message (#145) */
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
static void pair_cmd_invite(void);
/* role: 0 = start a pairing (`pair auto`), 1 = join one (`pair join`), 2 = invite into this radio's net (`pair invite`) */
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
        if (role == 1u) pair_cmd_join(code); else if (role == 2u) pair_cmd_invite(); else pair_cmd_auto();
        return;
    }
#ifndef PAIR_FAULT_SWITCH_NEVER_FAILS     /* R-C3: pairwirehost t_take_fm FAILS */
    if ((g_mode != MODE_DMR && settings_mode_settled()) || (uint32_t)(xch_now() - g_pair_start.t0) >= PAIR_SWITCH_MS) {
        uint8_t role = g_pair_start.role;
        pair_start_drop(); g_ptake_switch_fail++;
        pair_give_back();
        pwz_begin(role == 1u ? PWZ_LISTEN : PWZ_OFFER, (uint8_t)(role == 1u)); pwz_set(PWZ_FAIL, PWZF_MODE);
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

/* ── the console entry points, called from cmd_pair (crypto_cmds.inc.c) and the wizard (settings_apply.inc.c) ── */
/* Why an invite cannot start, as the wizard says it (0 = it can): the net's registry (net_reg.inc.c nreg_invite_why:
 * a stored key in use, mastership, a registry that can check the joiner, room), then the plan this radio hands over (it
 * must have a version: the joiner adopts only a newer one than nothing) and the encrypted handover's own needs (a set
 * clock). Said on the console with the reason. */
static const char *nreg_why_text(int w);                 /* net_reg.inc.c (later) */
static uint8_t     nreg_invite_pwzf(int w);
static uint8_t pair_invite_refusal(void)
{
    const int w = nreg_invite_why();
    if (w) {
        puts_("pair invite: REFUSED — "); puts_(nreg_why_text(w)); puts_(" (`plan net`)\n");
        return nreg_invite_pwzf(w);
    }
    if (bp_plan_ready() < 0) { puts_("pair invite: REFUSED — the hop plan has no version to hand over: `plan save` it first\n"); return PWZF_NONET; }
    if (bp_plan_ready() > 0 && ctlm_enc_why() != CTLM_ENC_OK) {
        puts_("pair invite: REFUSED — the plan handover is encrypted and cannot be sealed now (`ctl`: clock / role)\n");
        return (uint8_t)(ctlm_enc_why() == CTLM_ENC_NOCLOCK ? PWZF_NOCLOCK : PWZF_NONET);
    }
    return PWZF_NONE;
}
/* `pair auto` / the wizard's "start here" (join = 0) and `pair invite` / the wizard's "Invite to my net" (join = 1): one
 * start (R-U1). An invite is a pairing whose OFFER says JOIN (the top of this file). */
static void pair_start_offer(int join)
{
    uint8_t rnd[32]; uint32_t code = 0;
    /* Not while a pairing runs or is undecided (its key in use, unsaved): a second start would arm over it. The refusal
     * reaches the panel too. */
    if (pwz_active() || pair_pending()) {
        /* through the wizard when none is live (else the panel sits on "Starting..."); a live wizard is left alone */
#ifndef PAIRW_FAULT_UNDECIDED_SILENT     /* R-C3 */
        pwz_refuse(PWZ_OFFER, 0, PWZF_UNDECIDED);
#endif
        ui_notify(UI_WARN, "PAIRING UNDECIDED");
        puts_("a pairing is already running or undecided — `pair cancel` first\n"); return; }
    /* An invite only from a radio that can grant: refused before anything is borrowed, through the wizard. */
    if (join) {
        const uint8_t why = pair_invite_refusal();
#ifndef PAIRW_FAULT_INVITE_UNCHECKED     /* R-C3: pairwirehost t_invite FAILS */
        if (why) { pwz_refuse(PWZ_OFFER, 0, why); ui_notify(UI_WARN, "CANNOT INVITE"); return; }
#else
        (void)why;
#endif
    }
    /* DMR only: every pairing over is a control burst (refused outside DMR), and a wizard armed in FM would park the FM
     * receiver on the pairing channel and time out saying nothing. Out of DMR the pairing switches the radio to DMR first
     * and starts once it is there (pair_start_service); the give-back puts FM back. Never armed outside DMR. */
#ifndef PAIRW_FAULT_ARMS_OUTSIDE_DMR     /* R-C3 */
    if (g_mode != MODE_DMR) { pair_start_via_dmr(join ? 2u : 0u, 0u); return; }
#endif
    pwz_begin(PWZ_OFFER, 0);                            /* the panel follows from here (and shows any refusal) */
    g_pwz.join = (uint8_t)(join ? 1u : 0u);
    int picked = gen_scalar32(rnd) && pair_code_pick(rnd, 32u, &code);   /* (gen_scalar32 prints why) */
    aesfh_wipe(rnd, sizeof rnd);                        /* the draw the code was picked from */
    if (!picked) {
        puts_("entropy draw failed — retry\n"); pwz_set(PWZ_FAIL, PWZF_NOSTART); return; }
    if (!pair_arm(code, 0, xch_now())) {
        puts_("pairing refused (locked out, or the entropy draw failed)\n");
        pwz_set(PWZ_FAIL, g_pairst.phase == PAIR_LOCKED ? PWZF_LOCKED : PWZF_NOSTART); return; }
    g_pair_join = (uint8_t)(join ? 1u : 0u);            /* (pair_arm cleared it) the OFFER says JOIN */
    { unsigned i; for (i = 0; i < PAIR_CODE_DIGITS; i++) g_pwz.code[i] = (char)g_pair_code[i]; g_pwz.code[i] = 0; }
    g_pwz.gen++;
    puts_(join ? "INVITE CODE: " : "PAIRING CODE: "); puts_((const char*)g_pair_code);
    if (join) puts_("\n  the joiner receives THIS net's key and the next member index; this radio changes nothing");
    puts_("\n  read it to the other operator, who runs:  pair join ");
    puts_((const char*)g_pair_code);
    puts_("\n  beaconing the offer (KEYS THE PA) until the peer replies or the window closes (`ctl xch`)\n");
    /* The menu and the console both run this, so both beacon. One airing at the instant the code is drawn — before the
     * joiner could possibly have typed it in — pairs nothing from the menu (measured: initiator tx=1, joiner rx=0). The
     * budget is the pairing window: a REPLY after it would be refused as EXPIRED anyway. */
    pair_offer_start(PAIR_WINDOW_MS);
}

static void pair_cmd_auto(void)   { pair_start_offer(0); }
static void pair_cmd_invite(void) { pair_start_offer(1); }

/* `pair offer` — restart the beacon now on the current armed offer (same code, same session, same committed element
 * SPAKE2 element; re-arming would change it and the joiner's session). It is the beacon, not a single inline airing. */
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
    /* Not while a pairing runs or is undecided — as pair_start_offer. */
    if (pwz_active() || pair_pending()) {
        /* through the wizard when none is live; a live wizard is left alone */
#ifndef PAIRW_FAULT_UNDECIDED_SILENT_JOIN     /* R-C3 */
        pwz_refuse(PWZ_LISTEN, 1, PWZF_UNDECIDED);
#endif
        ui_notify(UI_WARN, "PAIRING UNDECIDED");
        puts_("a pairing is already running or undecided — `pair cancel` first\n"); return; }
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
        puts_("no pairing running\n"); return;
    }
    pwz_finish(0, PWZF_CANCEL);
    puts_("pairing cancelled — nothing was changed\n");
}

#if !defined(MON_HOST_BUILD)
/* Confirm or undo — the radio half of pair_pend (pair_policy.inc.c). The one place a pairing answer is acted on. The
 * pairing answers it itself (pwz_finish: both radios proved the key and the plan arrived -> 1; anything else -> 0) —
 * the hand-driven pw/fin pairing and its `pair confirm|reject` were retired with the hybrid pairing (#129). Firmware
 * only — pairwirehost defines its own pair_decide/pair_pending and stubs pair_loaded. */
static int     radio_cfg_store_key(const uint8_t *seed, uint8_t raw_role);   /* radio_cfg.inc.c (later) */
static uint8_t v3lease_role_raw(void);                                      /* v3lease_store.inc.c (later) */
static int     v3lease_put_role(uint8_t raw);
static int     bandplan_save(void);                                         /* bandplan_store.inc.c (later) */
static void    bpw_pair_snapshot(void);                                     /* bandplan_wire.inc.c (later) */
static void    bpw_pair_restore(void);
static void    bpw_pair_restore_drop(void);
static int     nid_join_commit(uint16_t idx, uint32_t dmr_id, const uint8_t seed[32], uint8_t raw_role);   /* net_ident.inc.c */
static int     nreg_new_net(uint32_t init_id, uint32_t join_id);                                        /* net_reg.inc.c */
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
static int  bpw_pair_plan_commit(void);   /* bandplan_wire.inc.c (later): the deferred plan save, where it was filed */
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
        /* A joiner of a net stores the identity the net granted it (its index, its DMR ID frozen) BEFORE the key, bound to
         * the key: a power cut between leaves the previous key and its identity, never the net's key with a wrong index
         * (net_ident.inc.c nid_join_commit). A pairing stores the key, and the new net's registry after it. */
        int kok = (g_pwz.role == 1 && g_pair_join) ? nid_join_commit(g_pair_join_idx, g_pair_ids[1], g_hseed, v3lease_role_raw())
                                                   : radio_cfg_store_key(g_hseed, v3lease_role_raw());
        ctl_seq_key_decided(1, kok);             /* the floor comes down only once the new key is stored (ctl_seq.inc.c) */
        if (kok && !g_pair_join && g_pair_ids[0] && g_pair_ids[1]) (void)nreg_new_net(g_pair_ids[0], g_pair_ids[1]);
        int pok = owed ? bpw_pair_plan_commit() : 1;   /* #114: the plan where it was filed (bandplan_wire.inc.c) */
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
#endif

/* settings_apply.inc.c — the radio side of the menu: drains the command queue and applies it.
 *
 * Interface: settings_drain() (the console thread's idle loop: variable writes only), settings_service() (the
 * deferred device work, where taking g_bus is legal), settings_apply_one() (one command; prefs_load replays through
 * it), settings_save_request() (the one save request: menu, store-on-change, `cfg save`).
 *
 * Note: must be included late — after every driver whose state it writes (rf, rtc_hop, panel, radio_id).
 *
 * No device writes happen in the drain, deliberately: every setting lands in a variable that existing code already
 * consumes at its own natural point — `g_hop_mode` where the hop is scheduled, `g_dmr_id` when an LC is built. So the
 * drain never touches the AT1846S, the SCT or the codec, and cannot collide with the service thread or stall the 1 ms
 * tick — a keypress can never wedge the radio. ⚠ ONE EXCEPTION, 2026-12-13 (#179): a change to the hop set (Freq Hop,
 * a channel's plan) takes `g_bus` around its few stores and nothing else, because the dwell tick reads the set under
 * that lock in two steps and a write between them tuned the radio to 0 kHz. It may wait out the service's hold of the
 * bus; it cannot deadlock (the drain holds no other lock) and it cannot starve the service (the span is a few stores,
 * never a device call). check_bandplan PART 3 enforces it. A setting whose apply is a device call
 * records intent (settings_defer) and settings_service() performs it.
 *
 * Two settings have two shadows, and missing the second is a security defect: radio_cfg_load() mirrors enc and power
 * (and Cc) into a PTT profile so a front-panel press keys the same thing the radio came up in, and the walkie path
 * reads `g_pttp_enc`, not `g_enc_on`. Writing only the live variable would let Digi Encrypt read On in the menu while
 * PTT transmits in the clear. Both shadows are written here, exactly as radio_cfg_load does (check_enc_shadows.py).
 *
 * An unimplemented setting is visible, never silent: SETAP_UNIMPL -> "NO DRIVER: <name>" exists so a setting with no
 * driver can never be mistaken for "applied".
 *
 * Note: `g_enc_on` is AES voice encryption (declared in sct.inc.c, "1 = AES voice-encryption mode selected"), not the
 * rotary encoder — that is `g_enc_isr` / `g_enc_up` / `g_enc_dn` in channels.inc.c. Check the declaration, not a
 * name-shaped guess. */
#define MON_UNIT_SETAPPLY 1
#include "txpower.h"   /* the Tx Power level range */

#ifndef MON_UNIT_SETTINGS
#error "settings_apply.inc.c must be included AFTER settings.inc.c"
#endif

/* settings_store.inc.c is included after this file (it needs settings_apply_one); settings_save_all() writes every
 * store. A Save asked for mid-call waits for the call to end (see ACT_SAVE). The busy test is a seam only so the host
 * checks can drive it; the firmware's is the radio's own state. */
#ifndef SETAP_RADIO_BUSY
#define SETAP_RADIO_BUSY() (g_tx_active || radio_rx_call_active())
#endif
/* is the menu still up? (menu_render.inc.c ui_menu_open; a host harness defines its own) */
#ifndef SETAP_MENU_OPEN
static int ui_menu_open(void);
#define SETAP_MENU_OPEN() ui_menu_open()
#endif
static uint8_t  g_setap_save_held = 0u;
static uint8_t  g_setap_save_held_key = 0u;   /* the held save was the console's provisioning `cfg save` (live key) */
static uint32_t g_setap_save_late = 0u;   /* saves that ran after a call because one was asked during it */
static int  settings_save_all(int live_key);
/* the two wipes the System page offers — the same functions `cfg wipe` uses (R-U1) — and the restart */
static int  prefs_wipe(void);        /* settings_store.inc.c */
static int  radio_cfg_wipe(void);    /* radio_cfg.inc.c */
#ifndef SETAP_REBOOT
#define SETAP_REBOOT() cmd_reset()   /* panel.inc.c: un-key, flush the console, soft reset — the console's `reset` */
#endif
/* The one save request — the menu's Save and the console's `cfg save` (R-U1). Returns 1 saved (every store read
 * back), 0 held until the call ends (a save is IRQ-off flash work and must not run mid-call), -1 a store failed its
 * readback (E-0402-class fault already noted by the store).
 * live_key: 1 = the console's explicit provisioning `cfg save` — the live key is persisted (that is how
 * `hop seed <s>; cfg save` provisions a radio); 0 = store-on-change / the menu — the key as stored (a
 * `hop seed <test>` is never persisted behind the user's back). A request held for a call keeps its flag. */
static uint32_t g_setap_save_failed;   /* saves whose readback failed */
static int settings_save_request(int live_key)
{
    if (SETAP_RADIO_BUSY()) { g_setap_save_held = 1u; if (live_key) g_setap_save_held_key = 1u; return 0; }
    if (settings_save_all(live_key)) return 1;
    g_setap_save_failed++;                 /* counted here, so the console's `cfg save` is counted too */
    return -1;
}

enum { SETAP_OK = 0, SETAP_UNIMPL, SETAP_BAD };

/* Store on change, as stock: a value the drain applies is marked; once the menu has been quiet for SETAP_AUTOSAVE_MS
 * the drain makes the one save request (settings_save_request, the same as `cfg save`), so a run of UP/DOWN edits is
 * one flash write, not one per press. Held while a call is up. Only persistable ids and channel fields mark it: an
 * action must not cost a write.
 * Note: the clock is the firmware's uptime ms; a host test has none and sets g_setap_host_ms. */
#define SETAP_AUTOSAVE_MS 2000u
#if defined(MON_UNIT_IO)
#define SETAP_NOW_MS() (g_boot_ms)
#else
static uint32_t g_setap_host_ms;
#define SETAP_NOW_MS() (g_setap_host_ms)
#endif
static uint8_t  g_setap_autosave;        /* a persistable value changed and is not saved yet */
static uint32_t g_setap_autosave_ms;     /* when the last such change was applied */
static uint32_t g_setap_autosaves;       /* saves made by store-on-change (shown by `cfg show`) */
static int settings_persistable(uint8_t id);   /* fwd: settings_store.inc.c, included later */
/* A field of the channel in use (channels.inc.c): selecting a channel sets all of these, and changing one changes that
 * channel — the store-on-change below writes it back. Mode and Frequency are fields too (Channel Type, Rx Freq).
 * Everything else is radio-wide, as stock's Radio Set. */
static int set_is_chan_field(uint8_t id)
{
    switch (id) {
    case SET_MODE: case SET_FREQ: case SET_TX_POWER: case SET_ENCRYPT: case SET_COLOUR_CODE: case SET_TALKGROUP:
    case SET_CALL_TYPE: case SET_DMR_TS: case SET_BANDWIDTH:
    case SET_TX_TONE: case SET_RX_TONE: case SET_SQ_MODE: return 1;   /* the channel's sub-audio */
    case SET_TX_FREQ: return 1;                                         /* the channel's FM split */
    case SET_BURST_FH: return 1;                                        /* the channel's Burst FH */
    case SET_FH_EN: return 1;                                           /* the channel's Freq Hop */
    case SET_FH_MODE: return 1;                                         /* the Hopping row: both of the above */
    default: return 0;
    }
}
static int chan_select(int slot);   /* fwd: channels.inc.c (the knob, the menu, the Channels list and `chan <n>`) */
static int chan_new(void);          /* fwd: channels.inc.c */
static int chan_del(int slot);      /* fwd: channels.inc.c */
static int chan_cur_slot(void);     /* fwd: channels.inc.c — the channel in use */
static void chan_edit_mark(uint8_t id);   /* fwd: channels.inc.c — a user edit (written back by the save) */
static void chanlist_open(void);    /* fwd: ui_tick.inc.c — the Channels list view */

/* fwd: bandplan_store.inc.c, same TU, included later. A FUNCTION because only functions cross units
 * here — and because this file names intents, it does not reach into another unit's state. */
static int bp_force_master(void);
static int  plan_menu_apply(uint8_t id, uint32_t v);   /* plan_menu.inc.c (later): 1 = applied */
static void plan_menu_service(void);                   /* its save once the edits have settled */
static int bandplan_save(void);         /* fwd: bandplan_store.inc.c */
static void bpw_set_auto(uint8_t on);   /* fwd: bandplan_wire.inc.c, same TU, included later */
/* A menu Take Master is saved, like a granted (bpw), paired or periodic-assert mastership: the menu has no `plan
 * save`, so a seized term in RAM only would come back after a reboot as a slave at the old term, refusing the plan the
 * rest of the net follows from this radio. Held mid-call (a flash write), as the menu Save and the FH store. */
static uint8_t  g_bp_save_pending = 0u;

/* ── The deferred-apply path ──────────────────────────────────────────────────────────────────────
 * settings_drain() runs from the console thread's idle loop (wait_key) and performs variable writes only. That is
 * the invariant that keeps a keypress from stalling the tick or contending with the service thread for g_bus — a
 * console command that holds the bus for its whole span starves the service. (A hop-set write takes the bus for its
 * stores alone — see the header, #179.)
 *
 * So a setting whose apply is a device call records intent here, and settings_service() performs it where device
 * work is legal: in the foreground loop when single-threaded and in the RTOS service thread (which already holds the
 * bus) when not. The channel knob is a client of it, not a second instance: the encoder ISR only accumulates
 * g_chan_pending, chan_service() (console thread, beside this drain) turns detents into chan_select(), which records
 * the channel's mode / frequency / band width as deferrals here — and this service performs them.
 *
 * Last-writer-wins per id: a knob spun across several ticks collapses to the final value, which is what you want for
 * volume and what the pending flag (rather than a queue) gives for free. */
static uint32_t g_setap_defer_val[SET__COUNT];
/* The device transition settings_service is performing right now (SET_MODE / SET_FREQ / SET_BANDWIDTH, 0 = none).
 * The service clears a deferral's pending flag before it runs the work, so without this, for the whole entry (a cold
 * mode entry is ~2 s) the console thread's autosave would see nothing pending and could write flash mid-entry — IRQs
 * off under the entry's SCT waits, and radio_cfg storing the mode/channel the entry is still changing. Set before the
 * flag clears (no window). */
static volatile uint8_t g_setap_inflight;
static uint8_t  g_setap_defer_pend[SET__COUNT];
/* the value a deferred change will apply (keyfunc_run's kf_now reads it before the applied state) */
static int settings_pending(uint8_t id, uint32_t *out)
{ if (id >= SET__COUNT || !g_setap_defer_pend[id]) return 0; *out = g_setap_defer_val[id]; return 1; }
/* No mode change queued and none being performed — pairing's FM->DMR start waits on it, and its give-back asks it
 * whether a switch it requested is still on the way (pair_wire.inc.c pair_start_service / pair_give_back) */
static int settings_mode_settled(void) { return !g_setap_defer_pend[SET_MODE] && g_setap_inflight != SET_MODE; }
static uint32_t g_setap_deferred, g_setap_serviced;

/* Drop every outstanding deferral.
 * Test support — not load-bearing in the firmware: these are file-scope statics, so they are already zero at reset;
 * no boot path needs clearing and none calls this. It exists so settingsstorehost.c can model a power cycle in the
 * middle of a running process (deleting its body fails no test). If a caller ever appears in the firmware, it needs
 * a test of its own. */
static void settings_defer_clear(void)
{
    unsigned i;
    for (i = 0; i < SET__COUNT; i++) { g_setap_defer_pend[i] = 0u; g_setap_defer_val[i] = 0u; }
}

static void settings_defer(uint8_t id, uint32_t v)
{
    if (id == SET_NONE || id >= SET__COUNT) return;
    g_setap_defer_val[id]  = v;
    g_setap_defer_pend[id] = 1u;
    g_setap_deferred++;
}

static uint32_t g_setap_ok, g_setap_unimpl, g_setap_bad, g_setap_act;
/* A view belongs to the open menu. The view actions (Channels, Hop View, Who's Here, Signal, FM Radio, About, Radio
 * Check's result) are queued by the menu or a Key Func (which opens the menu first) and applied by the drain on the
 * console thread — which an over or a long console command can hold. Applied after the menu has closed, a view would
 * set g_menu_view on a closed menu: the main screen would stop painting, and FM Radio would start its receiver
 * (unmuted, not call-muted) behind it. So a late view is not opened, and counted (`cfg show`: views-dropped=). Radio
 * Check's ping is still sent: only its screen is the menu's. */
static uint32_t g_setap_view_dropped;
static int setap_view(void){
    if (!SETAP_MENU_OPEN()) { g_setap_view_dropped++; return 0; }   /* R-C3: settingsapplyhost t_view_after_close (SETAP_MUTS) FAILS */
    return 1;
}
static uint8_t  g_setap_last_unimpl;

/* Backlight enum index -> the ms value g_bl_timeout_ms actually holds. 0 = never blank. */
static uint32_t setap_bl_ms(uint32_t idx)
{
    switch (idx) { case 0: return 0u; case 1: return 10000u; case 2: return 30000u; default: return 60000u; }
}

static const char *setap_name(uint8_t id)
{
    const menu_item *it = set_bounds(id);
    return it ? it->label : "?";
}

static int settings_apply_one(const set_cmd *c)
{
    if (c->kind == SETQ_ACTION) {
        g_setap_act++;
        switch (c->id) {
        /* Not mid-call: a save is IRQ-off flash work, and SysTick, the RX service and USB all stall behind it. While
         * a call is up (keyed, or receiving) the save is held and runs at the first idle drain after it — said on the
         * glass. */
        case ACT_SAVE:
            { int r = settings_save_request(0);                    /* every store; the one request; the key as stored */
              if (r == 0)      ui_notify(UI_INFO, "SAVE AFTER CALL");
              else if (r < 0) ui_notify(UI_WARN, "SAVE FAILED"); }   /* counted in settings_save_request */
            return SETAP_OK;
        /* Draws + shows the code and requests the offer beacon — the same pair_cmd_auto() as `pair auto`. It does not
         * key here (this runs in settings_drain, which holds no bus): ctl_xch keys the offers. */
        case ACT_PAIR_START: pair_cmd_auto();  return SETAP_OK;
        /* The Pair Radios wizard (menu_render.inc.c owns its screens). Opening keys nothing; JOIN arms and listens
         * (no emission until an offer is accepted); CANCEL undoes whatever the exchange put in use. The same
         * pair_cmd_join / pair_cmd_cancel as `pair join` / `pair cancel` (R-U1). */
        case ACT_PAIR_WIZARD: pairwiz_open();  return SETAP_OK;
        case ACT_PAIR_JOIN:
            if (c->val >= 1000000u) return SETAP_BAD;   /* not a 6-digit code */
            pair_cmd_join(c->val); return SETAP_OK;
        case ACT_PAIR_CANCEL: pair_cmd_cancel(); return SETAP_OK;
        /* the wizard's "Invite to my net" (offered on the net's master only) — the same pair_cmd_invite as `pair invite`
         * (R-U1): it refuses, through the wizard, what the console refuses */
        case ACT_PAIR_INVITE: pair_cmd_invite(); return SETAP_OK;
        /* the wizard's channel page — the same pair_chan_set as `pair chan <kHz>` (R-U1); it says on the glass why a
         * channel was refused (not this radio's band, or a pairing running) */
        case ACT_PAIR_CHAN:   return pair_chan_set(c->val) ? SETAP_OK : SETAP_BAD;
        /* The Channels page and the Quick page's Channel row — the same chan_select / chan_new / chan_del as the knob
         * and `chan <n|new|del>` (R-U1). Select's value is the slot; Delete is the channel in use's. chan_select says
         * on the glass why it refused. */
        case ACT_CHAN_SELECT: return chan_select((int)c->val) ? SETAP_OK : SETAP_BAD;
        case ACT_CHAN_NEW:    return chan_new() >= 0 ? SETAP_OK : SETAP_BAD;
        case ACT_CHAN_DEL:    return chan_del(chan_cur_slot()) ? SETAP_OK : SETAP_BAD;   /* Chan Set edits the channel in use */
        case ACT_CHAN_LIST:   if (setap_view()) chanlist_open(); return SETAP_OK;   /* display only; GREEN in it queues ACT_CHAN_SELECT */
        /* the Hop Plan page: plan_menu.inc.c owns the rules (master only, not mid-pairing, a refusal said) */
        case ACT_PLAN_ADD: case ACT_PLAN_DEL: case ACT_PLAN_PUSH:
                              return plan_menu_apply(c->id, c->val) ? SETAP_OK : SETAP_BAD;
        /* Seize band-plan mastership. Confirm-gated in the tree. Neither transmits nor keys — bp_force_master() in
         * bandplan_store.inc.c owns the mechanism; this only names the intent. SETAP_BAD when the term has saturated,
         * so the menu counts a refusal rather than reporting a success that did not happen. */
        case ACT_PLAN_FORCE:
            /* the console's `plan force` refusal, on the button too (R-U1): Take Master mid-pairing would seize a
             * term the reject then undoes (a menu OK that did not happen) or the confirm would save a joiner as
             * master */
#ifndef SETAP_FAULT_FORCE_WHILE_PAIRING     /* R-C3 */
            if (pair_pending() || pwz_active()) return SETAP_BAD;
#endif
            if (!bp_force_master()) return SETAP_BAD;
            g_bp_save_pending = 1u;     /* saved by the drain, below (held mid-call) */
            return SETAP_OK;
        /* Display only. Neither of these touches a device, keys anything, or writes flash — they set the menu's
         * view mode and the next key dismisses it. They are MI_ACTIONs rather than INFO rows because they take over
         * the whole panel, which a row cannot. */
        case ACT_ABOUT_LOGO:    if (setap_view()) g_menu_view = MV_LOGO;    return SETAP_OK;
        case ACT_ABOUT_BOOTLOG: if (setap_view()) g_menu_view = MV_BOOTLOG; return SETAP_OK;
        case ACT_ABOUT_FAULTLOG: if (setap_view()) g_menu_view = MV_FAULTLOG; return SETAP_OK;
        /* Radio Check. The screen opens and keys nothing: the user talks (PTT, an ordinary over) and the radio then
         * asks for the echo, or # for the silent check. png_request() only arms (png_service keys the PA from the idle
         * tick); the three requests below are the screen's keys, each calling the function the console calls
         * (echo_request = `ctl echo go|replay`, png_request = `ctl ping`, R-U1). The view is the menu's policy, so it
         * is set here and not inside the shared implementation; shown even on refusal: it says NOT SENT and why. */
        case ACT_RADIO_CHECK: if (setap_view()) rc_open(); return SETAP_OK;
        case ACT_RC_ECHO:   g_rc_mode = 1u; return echo_request((uint8_t)(c->val & 0xFFu), (uint8_t)(c->val >> 8)) ? SETAP_OK : SETAP_BAD;
        case ACT_RC_SILENT: g_rc_mode = 2u; return png_request() ? SETAP_OK : SETAP_BAD;
        case ACT_RC_STOP:   echo_stop(); png_stop(); return SETAP_OK;
        /* Sync Now: the same tsw_request() as `rtc sync req` (R-U1). It only requests the TIMEREQ job — ctl_xch keys
         * it from the idle tick; the Time row shows the outcome. */
        case ACT_SYNC_NOW:   return tsw_request(0) ? SETAP_OK : SETAP_BAD;
        /* Hop View: display only. Its console twin is `hop quality` — the same fh_q() counts (R-U1). */
        case ACT_HOP_VIEW:   if (setap_view()) hopview_open(); return SETAP_OK;
        /* Signal: display only — the radio_rssi_rel() `rf cal` prints (R-U1). */
        case ACT_SIGNAL:     if (setap_view()) signal_open();  return SETAP_OK;
        case ACT_FMRADIO:    if (setap_view()) fmradio_open(); return SETAP_OK;
        /* Reset / wipe. Both erase flash with IRQs off, so neither runs during a call (the rule `cfg wipe` keeps) —
         * refused and said. A wipe that did not verify is said and does not restart: the old settings (or the seed)
         * would load at the next boot, and the user must know that. */
        case ACT_RESET_SETTINGS:
        case ACT_WIPE_KEYS: {
            const int keys = (c->id == ACT_WIPE_KEYS);
            if (SETAP_RADIO_BUSY()) { ui_notify(UI_WARN, "BUSY - AFTER THE CALL"); return SETAP_BAD; }
            if (!(keys ? radio_cfg_wipe() : prefs_wipe())) { ui_notify(UI_WARN, keys ? "WIPE FAILED" : "RESET FAILED"); return SETAP_BAD; }
            ui_notify(UI_INFO, keys ? "KEYS WIPED" : "SETTINGS RESET");
            SETAP_REBOOT();
            return SETAP_OK; }
        default:             g_setap_last_unimpl = c->id; return SETAP_UNIMPL;
        }
    }
    switch (c->id) {
    /* the one DMR ID setter (radio_id.inc.c rid_set_dmr_id, as `dmrid`): it re-points the accept list's own ID too. A
     * refusal puts the menu's value back to the ID in use and says why. */
    case SET_RADIO_ID: { const int r = rid_set_dmr_id(c->val);
                         if (r > 0) return SETAP_OK;
                         g_set.val[SET_RADIO_ID] = g_dmr_id & 0x00FFFFFFu;
                         ui_notify(UI_WARN, r == 0 ? "ID FROZEN: IN A NET" : "ID: NOT IN A CALL");
                         return SETAP_BAD; }
    /* the level is a variable; writing 0x48/0x49 now is device work -> deferred (the live apply, as `rf sql`, R-U1) */
    case SET_SQUELCH:   g_sql_lvl       = (uint8_t)c->val; settings_defer(SET_SQUELCH, c->val); return SETAP_OK;
    case SET_BACKLIGHT: g_bl_timeout_ms = setap_bl_ms(c->val);    return SETAP_OK;
    case SET_BEEP:      g_tone_on       = (uint8_t)(c->val ? 1u : 0u); return SETAP_OK;
    /* A display preference: one variable, no device work, so it applies straight from the drain. */
    case SET_SCREEN_FX: g_ui_fx = (uint8_t)(c->val > UI_FX_FULL ? UI_FX_LIVE : c->val);
                                                                  return SETAP_OK;
    /* Both shadows. See the note above: the PTT path reads the g_pttp_* copy. */
    case SET_TX_POWER:  g_tx_pl  = ap_set(c->val);   /* 0..4 fixed; 5 = Auto (the loop owns the level) */
                        g_pttp_pl = g_tx_pl;                      return SETAP_OK;
    /* A private call owns the pair (call_wire.inc.c VOICE_START, AES by definition) and puts back what it saved at
     * VOICE_STOP — so a change made mid-call written to the live flag would be silently reverted when the call ended.
     * While a call owns it, the user's choice becomes what the call restores; the live AES stays. */
    case SET_ENCRYPT:   enc_set_operator((uint8_t)(c->val ? 1u : 0u));  return SETAP_OK;   /* the one setter */
    /* Explicit, not fall-through: check_menu_setters requires a case per control, so a NEW control
     * added to the tree and forgotten here fails the build instead of silently doing nothing. */
    /* These three are read where they are used — the LC builder and the arm table — so a variable
     * write is the whole apply, exactly like g_sql_lvl. They take effect on the next transmission. */
    /* Both shadows, as Tx Power: `ptt arm` re-applies g_pttp_cc, so a menu Cc that left the profile copy behind
     * would be reverted by the next arm. Through the pairing take-over: while a pairing borrows the radio (Cc 1 /
     * Slot 1) the user's choice is what comes back (pair_wire.inc.c pair_*_set_operator), not a write the give-back
     * would silently revert; otherwise the live value. */
    case SET_COLOUR_CODE: pair_cc_set_operator((uint8_t)(c->val & 0x0Fu)); return SETAP_OK;   /* both shadows */
    case SET_DMR_TS:      pair_ts_set_operator((uint8_t)(c->val ? 2u : 1u)); return SETAP_OK;   /* at the next key */
    case SET_STE:         g_ste     = (uint8_t)(c->val < 3u ? c->val : 2u); return SETAP_OK;
    /* Freq Hop as a value row: the same fh_set_enabled as `hop on|off` (R-U1); a channel field: the drain marks the
     * channel in use and the store-on-change writes it back (held through a call). */
    /* Mode and Frequency are device transitions: the drain records intent, settings_service performs it (bus held)
     * through the same functions as `hw mode` and `rf freq` (R-U1). A frequency this radio may not transmit on
     * (bp_band_of: band + region + its own calibration, the hop plan's own test) is refused here and said on the
     * glass. */
    case SET_MODE:        if (c->val > 1u) return SETAP_BAD;
                          settings_defer(SET_MODE, c->val);           return SETAP_OK;
    case SET_FREQ:
                          /* R-C3: settingsapplyhost t_mode_freq FAILS when this refusal is removed (Makefile SETAP_MUTS) */
                          if (!bp_band_of(c->val)) { g_set.val[SET_FREQ] = g_chan_khz; ui_notify(UI_WARN, "FREQ NOT ALLOWED"); return SETAP_BAD; }
                          settings_defer(SET_FREQ, c->val);           return SETAP_OK;
    /* Tx Freq: a variable write — the next FM key reads it (cs_tx_of) — held as the offset from the channel's receive
     * frequency, as stock stores it. Refused outside this radio's TX bands: the key's own gate (bp_band_of), said. */
    case SET_TX_FREQ: {
        uint32_t rx = g_chan_khz ? g_chan_khz : g_cur_khz;
        /* a Frequency change not yet performed (deferred to the service, or being performed) is the receive frequency
         * the split is taken from: otherwise `chan set rx=145500 tx=145100` on a 446.000 channel would store
         * tx = rx - 300900 (the offset from the old rx), wrapped negative. The menu reaches it too: Frequency then
         * Tx Freq inside one service tick. */
#ifndef SETAP_FAULT_TXF_STALE_RX   /* R-C3: settingsstorehost t_chan_getset FAILS (the FM round trip) */
        if (g_setap_defer_pend[SET_FREQ] || g_setap_inflight == SET_FREQ) rx = g_setap_defer_val[SET_FREQ];
#endif
        /* R-C3: settingsapplyhost t_txfreq FAILS when this refusal is removed, or the offset is not taken (Makefile SETAP_MUTS) */
        if (!bp_band_of(c->val)) { g_set.val[SET_TX_FREQ] = cs_tx_of(rx, g_chan_khz, g_chan_txoff_khz); ui_notify(UI_WARN, "TX FREQ NOT ALLOWED"); return SETAP_BAD; }
        g_chan_txoff_khz = (int32_t)c->val - (int32_t)rx;
        return SETAP_OK; }
    case SET_FH_EN:       fh_set_enabled(c->val ? 1u : 0u); return SETAP_OK;
    /* ...and the RX accept list follows it. Setting a talkgroup you transmit on but do not listen to is not a
     * talkgroup setting. */
    case SET_TALKGROUP:   g_dmr_tg  = c->val & 0x00FFFFFFu;
                          call_tg_follow(g_dmr_tg);                return SETAP_OK;
    case SET_CALL_TYPE:   g_dmr_grp = (uint8_t)(c->val ? 1u : 0u); return SETAP_OK;  /* 1 = group */
    /* Auto-advert. A variable write only; bpw_service() reads it on the next idle tick. */
    case SET_PLAN_ADVERT: bpw_set_auto(c->val ? 1u : 0u);       return SETAP_OK;
    case SET_ROGER:       g_roger_mode = (uint8_t)(c->val & 3u);    return SETAP_OK;  /* bit0 mine | bit1 theirs */
    /* A device-call setting. Recorded, not applied: hw_set_volume() goes through the engine and can take g_bus, which
     * this drain must never do. settings_service() calls it. */
    case SET_VOLUME:      settings_defer(SET_VOLUME, c->val);       return SETAP_OK;
    /* a device call too (codec relays via the engine, takes g_bus): deferred like SET_VOLUME. */
    case SET_MIC_GAIN:    settings_defer(SET_MIC_GAIN, c->val);     return SETAP_OK;
    /* stock's AnaMic Level: a variable write — the analog key (0x44, 0x64) and the RX entry after every over (0x44)
     * read it, as stock does, so it takes effect from the next over. 1..5 = 0..4. */
    /* stock's Band width: the variable now (the next key reads it); an FM radio re-enters receive -> deferred */
    case SET_BANDWIDTH:   if (c->val > 1u) return SETAP_BAD;                  /* 0 Wide (default), 1 Narrow — see OPT_BW */
                          g_ana_wide = (uint8_t)(c->val == 0u); settings_defer(SET_BANDWIDTH, c->val); return SETAP_OK;
    /* The channel's sub-audio (subaudio.h values). TCDT is read at the next key (rf_ana_subaudio_tx) and Squelch mode
     * by the next poll — variable writes. RCDT is the receive entry's (before the map, as stock), so an FM radio
     * re-runs that entry: deferred, like Band width, and never under a call. */
    case SET_TX_TONE:     if (c->val > SA_MAX) return SETAP_BAD;  g_sa_tx = (uint16_t)c->val;      return SETAP_OK;
    case SET_RX_TONE:     if (c->val > SA_MAX) return SETAP_BAD;  g_sa_rx = (uint16_t)c->val;
                          settings_defer(SET_RX_TONE, c->val);                                       return SETAP_OK;
    case SET_SQ_MODE:     if (c->val > 1u) return SETAP_BAD;      g_sa_sq_tone = (uint8_t)c->val;  return SETAP_OK;
    /* The channel's Burst FH (CS_F_BFH encoding: 0 Off, 1..BFH_EVERY_N). A variable write: the burst engine reads it
     * at every relay / delivery (bfh_enabled, bfh_every), so it takes effect at once — mid-call too, as `hop burst`.
     * The bench override (g_bfh_ovr) is not touched: it is the bench's, and `hop burst chan` / a boot drops it. */
    case SET_BURST_FH:    if (c->val > BFH_EVERY_N) return SETAP_BAD; g_bfh_set = (uint8_t)c->val;  return SETAP_OK;
    /* The Hopping row: 0 Off (the burst interval is kept, so Off and back restores it — as Key Func's Freq Hop),
     * 1 Slow (Freq Hop on, Burst FH off), 2..5 Burst every BFH_EVERY[v-2]. The same two writes as SET_FH_EN and
     * SET_BURST_FH; the channel write-back takes both fields (chan_field_bits: CHF_FH | CHF_BFH). */
    case SET_FH_MODE:     if (c->val > BFH_EVERY_N + 1u) return SETAP_BAD;
                          if (c->val) g_bfh_set = (uint8_t)(c->val - 1u);
                          fh_set_enabled(c->val ? 1u : 0u); return SETAP_OK;
    /* The Hop Plan page's rows: views of the band plan — plan_menu.inc.c edits it through the console's plan_edit */
    case SET_PLAN_SEL: case SET_PLAN_BASE: case SET_PLAN_STEP: case SET_PLAN_COUNT: case SET_PLAN_ON: case SET_FH_BAND:
                          return plan_menu_apply(c->id, c->val) ? SETAP_OK : SETAP_BAD;
    /* stock's TX Timer: a variable write — the next key arms the TOT with it (hw_apply -> hw_tot_arm) */
    case SET_TOT:         if (c->val > 8u) return SETAP_BAD;
                          g_hw_tot_ms = c->val * 30000u;            return SETAP_OK;
    case SET_ANA_MIC:     if (c->val < 1u || c->val > 5u) return SETAP_BAD;
                          g_ana_mic = (uint8_t)(c->val - 1u);       return SETAP_OK;
    /* A variable write, so it belongs in the drain, not the deferred path. */
    case SET_TIME_SYNC: g_ts_on = (uint8_t)(c->val ? 1u : 0u);     return SETAP_OK;
    /* The flag is a variable (the next 0x1F write carries it); re-sending 0x1F now is device work -> deferred. */
    case SET_GPS:       g_gps_on = (uint8_t)(c->val ? 1u : 0u); settings_defer(SET_GPS, c->val); return SETAP_OK;
    case SET_BT:        bt_set_want((uint8_t)(c->val ? 1u : 0u));  return SETAP_OK;   /* bt_service does the work */
    /* SET_FH_BAND is a Hop Plan row (with the plan's rows, above): the channel's plan carries it */
    case SET_SMETER:    g_smeter_mode = (uint8_t)(c->val < UI_SMETER_N ? c->val : UI_SMETER_STOCK); return SETAP_OK;
    case SET_AUTO_SYNC: {
        uint8_t a = (uint8_t)(c->val < TS_AUTO_N ? c->val : TS_AUTO_DEFAULT);
        if (a != g_ts_auto) { g_ts_auto = a; tsw_auto_changed(); }   /* an armed re-check follows the new period */
        return SETAP_OK; }
    /* Key Func: a variable write — panel.inc.c reads g_kf_idx at the next press. An index outside the row's own list
     * is refused (a stored record cannot bind a key to a function its row does not offer). */
    case SET_KEY_PF1S: case SET_KEY_PF1L: case SET_KEY_PF2S: case SET_KEY_PF2L: case SET_KEY_TOPS: case SET_KEY_TOPL:
    case SET_KEY_P1S:  case SET_KEY_P1L:  case SET_KEY_P2S:  case SET_KEY_P2L: {
        int k, sl;
        if (!menu_kf_of(c->id, &k, &sl) || c->val >= kf_nopt(k, sl)) return SETAP_BAD;
        g_kf_idx[k][sl] = (uint8_t)c->val;                      return SETAP_OK; }
    /* Clear RX — a variable write; the RX re-arms to it at the next call (the re-arm compares g_rx_arm_relay). (Its
     * slot was SET_PAIR_CODE, retired: the wizard joins through ACT_PAIR_JOIN.) */
    case SET_CLEAR_RX:  if (c->val > 1u) return SETAP_BAD;
                        g_rx_clear_stock = (uint8_t)c->val;      return SETAP_OK;
    /* Hop Conceal — a variable write; the burst-FH receive engine reads it at each delivery (bfh_rx_on_delivery). */
    case SET_BFH_CONCEAL: if (c->val > 1u) return SETAP_BAD;
                        g_bfh_conceal = (uint8_t)c->val;         return SETAP_OK;
    /* Garble Mute / Busy Hold — variable writes, live at once: the receive path reads g_rx_nibguard at each delivery,
     * the PTT poll reads g_ptt_busy at each press (each through bfh_flag_of with its bench override). */
    case SET_RX_NIBGUARD: if (c->val > 1u) return SETAP_BAD;
                        g_rx_nibguard = (uint8_t)c->val;         return SETAP_OK;
    case SET_PTT_BUSY:  if (c->val > 1u) return SETAP_BAD;
                        g_ptt_busy = (uint8_t)c->val;            return SETAP_OK;
    /* Range Replies — a variable write, live at once: echo_decide reads it at each request. The stored 0 is On. */
    case SET_ECHO_REPLIES: if (c->val > 1u) return SETAP_BAD;
#ifndef SETAP_FAULT_ECHO_REPLIES_INVERTED   /* R-C3: settingsapplyhost t_echo_replies FAILS with it */
                        g_echo_replies = (uint8_t)(c->val == 0u); return SETAP_OK;
#else
                        g_echo_replies = (uint8_t)(c->val != 0u); return SETAP_OK;
#endif
    /* Talk Permit (each press) — a variable write, live at once */
    case SET_TALK_PERMIT: if (c->val > 2u) return SETAP_BAD;
                        g_talk_permit = (uint8_t)c->val;         return SETAP_OK;
    /* TX Lead-in — a variable write, read by slotgate_arm at each key (txlead_hold_of, with its bench override) */
    case SET_TX_LEADIN: if (c->val >= TXLEAD_N) return SETAP_BAD;
                        g_tx_leadin = (uint8_t)c->val;           return SETAP_OK;
    /* Enhance Sound — a device call (six baseband blocks under g_bus, ~300 ms): deferred like SET_MIC_GAIN; the
     * service sends it, and never under a call. Mic Gate — a variable write: every digital arm's mic stage reads it
     * (micgate_stage_locked), so it lands with the next over. */
    case SET_ENH_SOUND: if (c->val >= ENH_SOUND_N) return SETAP_BAD;
                        settings_defer(SET_ENH_SOUND, c->val);   return SETAP_OK;
    case SET_MIC_GATE:  if (c->val > 1u) return SETAP_BAD;
                        g_micgate_on = (uint8_t)c->val;          return SETAP_OK;
    /* Audio > Vocoder — a variable write: every 0x02 record reads it on its way out (the next key) */
    case SET_VOCODER:  if (c->val >= VOC_OPT_N) return SETAP_BAD;
                        g_voc_opt = (uint8_t)c->val;            return SETAP_OK;
    default:            g_setap_last_unimpl = c->id;              return SETAP_UNIMPL;
    }
}

/* Perform the deferred device work. Note: called only where taking g_bus is legal — the foreground loop when
 * single-threaded, and the RTOS service thread when not. Never from the 1 ms tick, and never from an ISR.
 * engine.inc.c is included before this file, so hw_set_volume is in scope. */
static void settings_service(void)
{
    unsigned i;
    /* Freq Hop went off: back to the channel (not left on the last hop channel). Not under a call: the over owns the
     * tune until it ends. */
    if (g_chan_retune && !SETAP_RADIO_BUSY()) {
        g_chan_retune = 0u;
        if (g_chan_khz && g_mode != MODE_ANALOG && !hop_N()) (void)radio_set_channel_khz(g_chan_khz, 1);
    }
    for (i = 1; i < SET__COUNT; i++) {
        uint32_t v;
        if (!g_setap_defer_pend[i]) continue;
        /* a mode change, a retune or an Enhance Sound change (six blocks, ~300 ms of bus) never lands under a call —
         * it stays pending and runs when the call ends */
        if ((i == SET_MODE || i == SET_FREQ || i == SET_BANDWIDTH || i == SET_RX_TONE || i == SET_ENH_SOUND) && SETAP_RADIO_BUSY()) continue;
        if (i == SET_MODE || i == SET_FREQ || i == SET_BANDWIDTH) g_setap_inflight = (uint8_t)i;
        g_setap_defer_pend[i] = 0u;
        v = g_setap_defer_val[i];
        g_setap_serviced++;
        switch (i) {
        case SET_VOLUME: hw_set_volume((uint8_t)(v > 100u ? 100u : v)); break;
        case SET_MIC_GAIN: hw_mic_gain_apply((uint8_t)(v > 5u ? 5u : v)); break;
        case SET_ENH_SOUND: enh_sound_set((uint8_t)v); break;                      /* the one writer (mode_dmr.inc.c) */
        case SET_GPS:      rf_gps_power_apply((uint8_t)(v ? 1u : 0u)); break;      /* reg 0x1F GPIO2 */
        case SET_SQUELCH:  rf_squelch_live(); break;                                /* the one live apply */
        case SET_BANDWIDTH: rf_bandwidth_live(); break;                             /* the one live apply */
        case SET_RX_TONE:   rf_subaudio_live(); break;                              /* the receive entry again */
        /* The same hw_set_mode as `hw mode analog|dmr` (pairing refusal included, -4). FM enters on the CHANNEL, not
         * on whatever hop channel DMR last landed on (the analog entry tunes g_cur_khz). */
        case SET_MODE: {
            int r;
            /* the Mode row committed with the mode the radio is already in is no change: hw_set_mode would run the
             * full cold entry anyway (~2 s deaf, the demod-front reload) — R-R7, the fast path everywhere. `hw mode`
             * (console) still re-enters on request; this is the menu's policy, not the entry's. */
            if ((v ? MODE_ANALOG : MODE_DMR) == g_mode) break;
            { uint32_t was_khz = g_cur_khz;
            if (v && g_chan_khz) g_cur_khz = g_chan_khz;
            r = hw_set_mode(v ? MODE_ANALOG : MODE_DMR);
            /* a refused entry (-4, pairing) tuned nothing: g_cur_khz is where the radio still is (the hop channel or
             * the pairing park), not the FM channel it was about to enter on */
            if (r == -4) g_cur_khz = was_khz; }
            if (r == -4)    ui_notify(UI_WARN, "PAIRING: MODE KEPT");
            else if (r < 0) ui_notify(UI_WARN, "MODE CHANGE FAILED");
            break; }
        case SET_FREQ:     if (!radio_set_channel_khz(v, 0)) ui_notify(UI_WARN, "FREQ NO LOCK"); break;
        default: g_setap_last_unimpl = (uint8_t)i; break;
        }
        g_setap_inflight = 0u;   /* the transition is done (hw_set_mode / the retune returned): the save may run */
    }
}

/* Called from the console thread's idle loop. Bounded: drains at most the whole queue once, and each apply is a
 * variable write, so the worst case is a handful of stores. */
static void settings_drain(void)
{
    set_cmd c;
    if (g_setap_save_held && !SETAP_RADIO_BUSY()) {
        int live_key = g_setap_save_held_key;
        g_setap_save_held = 0u; g_setap_save_held_key = 0u; g_setap_save_late++;
        if (!settings_save_all(live_key)) { g_setap_save_failed++; ui_notify(UI_WARN, "SAVE FAILED"); }
    }
    /* store on change, once the edits have settled (2 s with no further change) — and not before a pending mode
     * change / retune has been performed: the save stores the live mode and channel */
    if (g_setap_autosave && (uint32_t)(SETAP_NOW_MS() - g_setap_autosave_ms) >= SETAP_AUTOSAVE_MS
        && !g_setap_defer_pend[SET_MODE] && !g_setap_defer_pend[SET_FREQ] && !g_setap_inflight) {
        int r = settings_save_request(0);      /* 0 = held: flushed after the call (above) */
        g_setap_autosave = 0u;
        if (r > 0) g_setap_autosaves++;
        else if (r < 0) ui_notify(UI_WARN, "SAVE FAILED");
    }
    plan_menu_service();                                                                       /* the Hop Plan's save */
    settext_apply();                                                                           /* a menu name edit */
    if (g_bp_save_pending && !SETAP_RADIO_BUSY()) { g_bp_save_pending = 0u;
        if (!bandplan_save()) ui_notify(UI_WARN, "FH MASTER NOT SAVED"); }
    /* Unreachable-defensive: settings_cmd_pop advances head modularly toward tail, so no in-range state spins, and
     * removing this guard changes nothing under fault injection — kept as cheap belt-and-braces, recorded so it is
     * not mistaken for a live check. */
    unsigned guard = SETQ_N + 1u;
    while (guard-- && settings_cmd_pop(&c)) {
        int r = settings_apply_one(&c);
        settings_applied();
        if (r == SETAP_OK) {
            g_setap_ok++;
            /* R-C3: settingsapplyhost t_autosave FAILS when this mark is lost (Makefile SETAP_MUTS) */
#ifndef SETAP_FAULT_CHAN_EDIT_UNMARKED   /* R-C3: settingsstorehost t_chan_edit_writeback FAILS when the edit is not marked */
            if (c.kind == SETQ_SET && set_is_chan_field(c.id)) chan_edit_mark(c.id);   /* the channel in use takes it */
#endif
            if (c.kind == SETQ_SET && (settings_persistable(c.id) || set_is_chan_field(c.id))) {
                g_setap_autosave = 1u; g_setap_autosave_ms = SETAP_NOW_MS(); }   /* stored by radio_cfg / channel */
            continue; }
        if (r == SETAP_BAD) { g_setap_bad++; continue; }
        g_setap_unimpl++;
        /* the user must see that the change did not reach the radio */
        { char b[UI_MSG_MAX + 1]; char *p = b; const char *n = setap_name(c.id);
          const char *pre = "NO DRIVER: ";
          while (*pre && (p - b) < UI_MSG_MAX) *p++ = *pre++;
          while (*n   && (p - b) < UI_MSG_MAX) *p++ = *n++;
          *p = 0; ui_notify(UI_WARN, b); }
    }
}

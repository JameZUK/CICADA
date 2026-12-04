/* settingsapplyhost — host self-check of the radio side of the menu (settings_apply.inc.c).
 *
 * Why this exists: check_menu_setters.py gates that a `case` exists per control and that both PTT shadows are assigned — but
 * a static gate cannot prove the drain actually applies the value, bounds it, counts refusals, or leaves the radio alone for
 * an unimplemented setting. This is that proof.
 *
 * The security case is the point: Digi Encrypt must reach both g_enc_on and g_pttp_enc, because the walkie path reads the
 * g_pttp_ copy. One shadow written = the screen says On while the front panel transmits in the clear. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* ---- the firmware globals this layer writes, stubbed ---------------------------------------- */
static uint32_t g_dmr_id;
static uint8_t  g_sql_lvl;
static uint8_t  g_tx_pl, g_pttp_pl;
#include "txpower.h"
static uint8_t  g_ap_on;           /* ping_wire.inc.c's Auto Power, stubbed (the level is not this test's subject: the real loop starts at Very Low — pingtshost) */
static uint8_t  ap_set(uint32_t v) { if (v >= PWR_SET_AUTO) { g_ap_on = 1u; return g_tx_pl; }
                                     g_ap_on = 0u; return (uint8_t)(v > PWR_TURBO ? PWR_TURBO : v); }
static uint8_t  g_enc_on, g_pttp_enc;
/* stubs: call_wire.inc.c in firmware — a private call that owns the pair and restores its saved value */
static int g_host_call_owns; static uint8_t g_host_call_save_enc = 0xEEu, g_host_call_save_pttp = 0xEEu;
static int  call_enc_owned(void) { return g_host_call_owns; }
static void call_enc_adopt_saved(uint8_t enc, uint8_t pttp) { if (g_host_call_owns) { g_host_call_save_enc = enc; g_host_call_save_pttp = pttp; } }
/* the real setter/getter bodies (call_wire.inc.c), over the stubbed ownership */
static void enc_set_operator(uint8_t enc) { enc = enc ? 1u : 0u; if (call_enc_owned()) call_enc_adopt_saved(enc, enc); else { g_enc_on = enc; g_pttp_enc = enc; } }
static uint8_t enc_operator(void) { return call_enc_owned() ? g_host_call_save_enc : g_enc_on; }
static uint8_t  g_fh_enabled = 1;   /* stub: the channel's Freq Hop (lives in rtc_hop; a channel field) */
static int  radio_cfg_save(void);
static void fh_set_enabled(uint8_t on){ g_fh_enabled = on ? 1u : 0u; radio_cfg_save(); }   /* stub: the one FH enable (rtc_hop) */
static int      radio_cfg_save(void) { return 1; }   /* stub: ACT_FH_TOGGLE persists via it (lives in radio_cfg) */
static uint8_t  g_tone_on;
static uint32_t g_bl_timeout_ms;
static uint8_t  g_dmr_cc; static uint32_t g_dmr_tg; static uint8_t g_dmr_grp;
static uint8_t  g_pttp_cc = 0xFFu;   /* the PTT profile copy of the colour code */
static uint8_t  g_roger_mode;
#include "ui_status.h"   /* UI_SMETER_* — the one definition */
static uint8_t  g_smeter_mode;
static uint8_t  g_bt_want;   /* the Bluetooth setting — a real variable so the round trip proves something */
static void     bt_set_want(uint8_t on){ g_bt_want = on ? 1u : 0u; }
#include "fhband.h"
static uint8_t  g_dmr_ts = 1, g_ste = 2;   /* Time Slot / Squelch Tail — real variables for the round trip */
/* the Take Master action. Stubbed: this harness exercises the apply dispatch, not the mastership FSM — mastershiphost.c owns
 * that and proves it in full. Returning 1 keeps the dispatch path exercised without duplicating the FSM's own coverage. */
static int bp_force_master(void){ return 1; }
static int pair_pending(void){ return 0; }   /* the Take Master refusal */
static int pwz_active(void){ return 0; }
static unsigned g_bp_saves; static int bandplan_save(void){ g_bp_saves++; return 1; }   /* counted */
/* the Hop Plan page lives in plan_menu.inc.c (planmenuhost tests its rules); here only the routing: every SET_PLAN_* row and
 * ACT_PLAN_* action reaches it with its value, its verdict is settings_apply_one's, and settings_drain runs its save */
static unsigned g_pm_calls, g_pm_services; static uint8_t g_pm_last_id; static uint32_t g_pm_last_v; static int g_pm_ret = 1;
static int  plan_menu_apply(uint8_t id, uint32_t v){ g_pm_calls++; g_pm_last_id = id; g_pm_last_v = v; return g_pm_ret; }
static void plan_menu_service(void){ g_pm_services++; }
/* the auto-advert setting. A real variable, not a constant stub: settingsstorehost round-trips this value through prefs, so
 * a stub that ignored the write would make the persistence test pass while proving nothing. */
static uint8_t  g_bpw_auto_stub;
static void     bpw_set_auto(uint8_t on){ g_bpw_auto_stub = on ? 1u : 0u; }
static uint32_t bpw_get_auto(void){ return g_bpw_auto_stub; }
/* Screen Fx — a display preference applied straight from the drain. ui.inc.c owns it on the radio; this harness proves the
 * apply, so a plain variable is the right fidelity. */
enum { UI_FX_OFF = 0, UI_FX_LIVE = 1, UI_FX_FULL = 2 };
static uint8_t g_ui_fx = UI_FX_LIVE;

/* the RX accept list follows the configured talkgroup (call_wire.inc.c). These harnesses exercise the settings stack, not
 * the call plane, so a counting stub is the right fidelity — what matters here is that SET_TALKGROUP actually calls it. */
static unsigned g_tg_follow_n; static uint32_t g_tg_follow_last;
static void call_tg_follow(uint32_t tg) { g_tg_follow_n++; g_tg_follow_last = tg; }
static unsigned g_id_follow_n; static void call_identity_follow(void) { g_id_follow_n++; }   /* stub (call_wire) */
/* the one DMR ID setter (radio_id.inc.c rid_set_dmr_id; nidhost runs the real one with the freeze): the same contract —
 * masked to 24 bits, the accept list follows, 1 set / 0 frozen / -1 a call is up; g_rid_refuse makes it refuse */
static int g_rid_refuse = 1;
static int rid_set_dmr_id(uint32_t id)
{ id &= 0x00FFFFFFu; if (id == g_dmr_id) return 1; if (g_rid_refuse <= 0) return g_rid_refuse;
  g_dmr_id = id; call_identity_follow(); return 1; }

static unsigned g_saves;
/* ACT_SAVE calls settings_save_all(), not radio_cfg_save() — radio_cfg_save writes RC_CFG only, so Radio ID / Talkgroup /
 * Call Type (owned by RID_CFG) would be reported saved and lost at power-off. This layer only owes 'the drain invokes the
 * save chokepoint exactly once'; that it then reaches all three stores is proven against the real function in
 * settingsstorehost.c, not by a stub here re-implementing it. */
static int  g_host_save_ok = 1;
static int  g_save_live_key = -1;   /* the flag the last settings_save_all got */
static int  settings_save_all(int live_key) { g_saves++; g_save_live_key = live_key; return g_host_save_ok; }
/* the pairing entry points live in pair_wire.inc.c, which this test does not include */
static unsigned g_pair_auto, g_pair_join; static uint32_t g_pair_join_code;
static void pair_cmd_auto(void){ g_pair_auto++; }
static unsigned g_png_req; static int g_png_ok = 1;
static int  png_request(void){ g_png_req++; return g_png_ok; }   /* stub: Radio Check lives in ping_wire.inc.c */
static unsigned g_tsw_req; static int g_tsw_ok = 1;
static int  tsw_request(uint16_t p){ (void)p; g_tsw_req++; return g_tsw_ok; }   /* stub: timesync_wire.inc.c */
static unsigned g_hv_open; static void hopview_open(void){ g_hv_open++; }   /* stub: ui_tick.inc.c */
static unsigned g_sig_open;                                                 /* stub */
/* the Radio Check screen (ui_tick.inc.c rc_open) and the three requests its keys queue (echo_wire.inc.c / ping_wire.inc.c) */
static unsigned g_rc_open; static void rc_open(void){ g_rc_open++; }
static uint8_t  g_rc_mode;
static unsigned g_echo_req; static int g_echo_ok = 1; static uint8_t g_echo_req_flags, g_echo_req_target;
static int  echo_request(uint8_t flags, uint8_t target){ g_echo_req++; g_echo_req_flags = flags; g_echo_req_target = target; return g_echo_ok; }
static unsigned g_echo_stops, g_png_stops;
static void echo_stop(void){ g_echo_stops++; }
static void png_stop(void){ g_png_stops++; }
static uint8_t  g_echo_replies = 1u;                                        /* Keys & PTT > Range Replies (stored 0 = On) */
static void signal_open(void){ g_sig_open++; }
static unsigned g_fm_open; static void fmradio_open(void){ g_fm_open++; }   /* stub: ui_tick.inc.c */
static void pair_cmd_join(uint32_t c){ g_pair_join++; g_pair_join_code=c; }
/* the wizard's other two actions */
static unsigned g_pwiz_open, g_pair_cancel;
static void pairwiz_open(void){ g_pwiz_open++; }
static void pair_cmd_cancel(void){ g_pair_cancel++; }
static unsigned g_pair_invite; static void pair_cmd_invite(void){ g_pair_invite++; }   /* the wizard's Invite to my net */

#define UI_MSG_MAX 26
enum { UI_INFO = 0, UI_WARN };
static unsigned g_warns; static char g_last_warn[UI_MSG_MAX + 1];
static void ui_notify(int lvl, const char *s)
{ if (lvl == UI_WARN) { g_warns++; unsigned i=0; while (s[i] && i < UI_MSG_MAX) { g_last_warn[i]=s[i]; i++; } g_last_warn[i]=0; } }

/* the deferred-apply device call. Counting stubs so the tests can assert the invariant that matters: settings_drain() must
 * never reach the device, only settings_service() may. */
static uint8_t  g_vol_pct_stub = 80; static unsigned g_hw_vol_calls;
static void    hw_set_volume(uint8_t p){ g_vol_pct_stub = p; g_hw_vol_calls++; }
static uint8_t  g_mic_gain_lvl = 3;                     /* engine stub (level 1..5) */
static uint8_t  g_ana_mic = 2u;
static uint32_t g_hw_tot_ms;
static uint8_t  g_rx_clear_stock;   /* arm_table.inc.c stub: Clear RX (0 Always relay, 1 Stock) */
static uint8_t  g_ana_wide = 1u;                        /* rf.inc.c stub: Band width (1 Wide) */
static unsigned g_bw_live_calls;                        /* rf_bandwidth_live stub: counts the live applies */
static void     rf_bandwidth_live(void) { g_bw_live_calls++; }
static uint16_t g_sa_tx, g_sa_rx;                       /* rf.inc.c stub: the channel's TCDT / RCDT (subaudio.h values) */
static uint8_t  g_sa_sq_tone;                           /* its Squelch mode */
static uint8_t  g_bfh_set;                              /* rtc_hop.inc.c stub: the channel's Burst FH (bfh.h encoding) */
static uint8_t  g_bfh_conceal = 0u;                     /* rtc_hop.inc.c stub: Hop Conceal, the setting (default Off) */
static uint8_t  g_bfh_conceal_ovr = 0xFFu;              /* rtc_hop.inc.c stub: the bench override (BFH_OVR_NONE = none) */
static uint8_t  g_rx_nibguard = 1u, g_rx_nibguard_ovr = 0xFFu;   /* mode_dmr.inc.c stubs: Garble Mute + its bench override */
static uint8_t  g_ptt_busy = 1u, g_ptt_busy_ovr = 0xFFu;         /* panel.inc.c stubs: Busy Hold + its bench override */
static uint8_t  g_talk_permit = 1u, g_talk_permit_ovr = 0xFFu;   /* panel.inc.c stubs: Talk Permit + its bench override */
static uint8_t  g_tx_leadin = 1u, g_tx_leadin_ovr = 0xFFu;       /* rtc_hop.inc.c stubs: TX Lead-in (default Full) + its bench override */
static uint8_t  g_bfh_clpark = 1u, g_bfh_clpark_ovr = 0xFFu;     /* rtc_hop.inc.c stubs: Carrier Park + its bench override */
static uint32_t g_fh_last_ctr;                          /* mode_dmr.inc.c stub: the slow-FH dwell latch (0xFFFFFFFF = re-land) */
static unsigned g_sa_live_calls;                        /* rf_subaudio_live stub: counts the live RCDT applies */
static void     rf_subaudio_live(void) { g_sa_live_calls++; }
static unsigned g_hw_mic_calls;
static void    hw_mic_gain_apply(uint8_t l){ if(l >= 1u && l <= 5u) g_mic_gain_lvl = l; g_hw_mic_calls++; }
static uint8_t  g_enh_sound;                            /* sct.inc.c stub: the Enhance Sound profile in force (0 Normal) */
static uint8_t  g_voc_opt;                             /* sct.inc.c stub: the Audio > Vocoder setting (0 Stock) */
static unsigned g_enh_calls;                            /* enh_sound_set stub (mode_dmr.inc.c): counts the applies */
static void     enh_sound_set(uint8_t p){ g_enh_calls++; if(p < 4u) g_enh_sound = p; }
static uint8_t  g_micgate_on = 1u, g_micgate_ovr = 0xFFu;   /* audio.inc.c stubs: Mic Gate (default On) + the bench's register override */
static uint8_t  micgate_reg(void){ return g_micgate_ovr != 0xFFu ? g_micgate_ovr : (g_micgate_on ? 0x56u : 0u); }

/* timesync_wire.inc.c is not part of this host test; the menu's Time Sync control writes this flag. A plain variable is the
 * whole driver, so the stub is the real thing here. */
static uint8_t g_ts_on = 1;
/* Auto Sync (timesync_wire.inc.c) */
#define TS_AUTO_N        5u
#define TS_AUTO_DEFAULT  2u
static uint8_t g_ts_auto = TS_AUTO_DEFAULT;
static unsigned g_tsw_auto_chg;
static void tsw_auto_changed(void) { g_tsw_auto_chg++; }   /* stub: timesync_wire.inc.c */
/* rf.inc.c's GPS power: the flag is a variable; the 0x1F re-send is the device call (counted). */
static uint8_t  g_gps_on = 1u; static unsigned g_hw_gps_calls; static uint8_t g_hw_gps_last = 0xFFu;
static void    rf_gps_power_apply(uint8_t on){ g_gps_on = on ? 1u : 0u; g_hw_gps_last = on; g_hw_gps_calls++; }
/* rf.inc.c's live squelch apply (writes 0x48/0x49): counted — the drain must never reach it, the service must */
static unsigned g_hw_sql_calls; static uint8_t g_hw_sql_last = 0xFFu;
static void    rf_squelch_live(void){ g_hw_sql_calls++; g_hw_sql_last = g_sql_lvl; }

#include "settingshost_chan_stubs.h"   /* the radio seams */
#include "menu.inc.c"
/* radio_id.inc.c owns the radio name and its flash write; these tests do not include it */
static char g_rid_name_stub[24] = "RADIO";
static void rid_get_name(char *out, unsigned max)
{ unsigned i=0; if(!max) return; while(g_rid_name_stub[i] && i+1<max){ out[i]=g_rid_name_stub[i]; i++; } out[i]=0; }
/* Deliberately permissive. The real radio_id.inc.c also refuses an empty name (defence in depth), but a stub that
 * re-implements the guard under test hides it: removing settings.inc.c's refusal would change nothing, because the stub
 * refused anyway. The stub accepts what it is given so the layer being tested is the one that decides. */
static int rid_set_name(const char *s)
{ if(!s) return 1; unsigned i=0; while(s[i] && i<23u){ g_rid_name_stub[i]=s[i]; i++; } g_rid_name_stub[i]=0; return 1; }

#include "settings.inc.c"
/* the menu's full-screen view mode, owned by menu_render.inc.c. This test compiles settings_apply without the renderer, and
 * the two About actions only set this — they touch no device, key nothing and write no flash, which is why they are safe to
 * stub away here. */
enum { MV_TREE = 0, MV_LOGO, MV_BOOTLOG, MV_FAULTLOG, MV_RADIOCHECK };   /* mirror menu_render.inc.c */
static uint8_t g_menu_view;
static int g_busy_stub;                              /* a call is up (keyed or receiving) */
#define SETAP_RADIO_BUSY() (g_busy_stub)
static int g_menu_open_stub = 1;                     /* the menu is still up (menu_render.inc.c ui_menu_open) */
#define SETAP_MENU_OPEN() (g_menu_open_stub)

/* stub: settings_store.inc.c's list (a subset is enough) — the FH enable and the pairing code are not persisted */
static int  settings_persistable(uint8_t id) { return id == SET_SQUELCH || id == SET_BEEP || id == SET_MIC_GAIN; }
/* the two wipes + the restart, counted; each wipe's verdict settable (a failed erase must not restart) */
static unsigned g_prefs_wipes, g_rc_wipes, g_reboots; static int g_wipe_ok = 1;
static int  prefs_wipe(void)     { g_prefs_wipes++; return g_wipe_ok; }
static int  radio_cfg_wipe(void) { g_rc_wipes++;    return g_wipe_ok; }
#define SETAP_REBOOT() (g_reboots++)
#ifndef SETAP_SRC                                    /* the Makefile's mutants substitute a sed'd copy */
#define SETAP_SRC "settings_apply.inc.c"
#endif
#include SETAP_SRC

static int fails;
#define CK(c, ...) do{ if(!(c)){ printf("  FAIL %s:%d ", __func__, __LINE__); \
                                 printf(__VA_ARGS__); printf("\n"); fails++; } }while(0)

static void reset(void)
{ settings_init(); g_dmr_id=0; g_sql_lvl=0; g_tx_pl=g_pttp_pl=0; g_enc_on=g_pttp_enc=0;
  g_tone_on=0; g_bl_timeout_ms=0; g_saves=0; g_warns=0; g_last_warn[0]=0;
  g_setap_ok=g_setap_unimpl=g_setap_bad=g_setap_act=0; g_setap_last_unimpl=0;
  g_setap_deferred=g_setap_serviced=0; settings_defer_clear();
  g_setap_autosave=0; g_setap_autosaves=0; g_setap_host_ms=0; g_setap_save_held=0;   /* per-test, not cumulative */
  g_menu_open_stub=1; g_setap_view_dropped=0; }

/* 1. the dual shadows — the security case */
static void t_dual_shadow(void)
{
    reset();
    CK(menu_set(SET_ENCRYPT, 1u) == 1, "queued");
    settings_drain();
    CK(g_enc_on == 1u,   "live encryption flag set");
    CK(g_pttp_enc == 1u, "★ THE PTT PROFILE MUST ALSO BE SET — the walkie path reads g_pttp_enc. "
                         "One shadow only = screen says On, PTT transmits IN THE CLEAR.");
    CK(g_setap_ok == 1, "counted applied, got %u", g_setap_ok);

    /* and back off again — a stale PTT profile is the same defect in reverse */
    CK(menu_set(SET_ENCRYPT, 0u) == 1, "queued off");
    settings_drain();
    CK(g_enc_on == 0u && g_pttp_enc == 0u, "both cleared (%u/%u)", g_enc_on, g_pttp_enc);

    /* a change while a call owns the pair: the live AES stays, and the operator's choice becomes what the call restores at
     * VOICE_STOP (written live, it would be reverted when the call ended) */
    g_enc_on = g_pttp_enc = 1u; g_host_call_owns = 1;
    CK(menu_set(SET_ENCRYPT, 0u) == 1, "queued (call owns)");
    settings_drain();
    CK(g_enc_on == 1u && g_pttp_enc == 1u && g_host_call_save_enc == 0u && g_host_call_save_pttp == 0u,
       "★ #337 D3-6 owned: live kept (%u/%u), the call will restore the new choice (%u/%u)",
       g_enc_on, g_pttp_enc, g_host_call_save_enc, g_host_call_save_pttp);
    g_host_call_owns = 0; g_enc_on = g_pttp_enc = 0u;

    /* The wire: assert the call, not just the variable. An engine that is proven but never connected (call_tg_add reachable
     * from a host test and from nowhere in the firmware) leaves the RX accept list empty, so every group call is rejected
     * while the operator happily transmits on a talkgroup. */
    { unsigned before = g_tg_follow_n;
      CK(menu_set(SET_TALKGROUP, 3100u) == 1, "queued TG");
      settings_drain();
      CK(g_dmr_tg == 3100u, "live talkgroup set, got %u", (unsigned)g_dmr_tg);
      CK(g_tg_follow_n == before + 1u,
         "★ SET_TALKGROUP MUST re-point the RX accept list, not just the TX destination — "
         "call_tg_follow calls %u, wanted %u", g_tg_follow_n, before + 1u);
      CK(g_tg_follow_last == 3100u, "and with the NEW talkgroup, got %u", g_tg_follow_last); }
    /* the accept list's own ID follows the menu Radio ID (or private calls to the new ID are rejected) */
    { unsigned before = g_id_follow_n;
      CK(menu_set(SET_RADIO_ID, 1234567u) == 1, "queued Radio ID");
      settings_drain();
      CK(g_id_follow_n == before + 1u, "★ #337 U4-6 SET_RADIO_ID did not re-point the accept list's own ID (%u calls)",
         g_id_follow_n - before); }
    /* the setter refuses (frozen in a net, or a call is up): the ID in use stays, the menu shows it again, and says why */
    for (int why = 0; why >= -1; why--) {
        g_dmr_id = 2300001u; g_set.val[SET_RADIO_ID] = 2300001u; g_rid_refuse = why; const unsigned w0 = g_warns;
        CK(menu_set(SET_RADIO_ID, 1234567u) == 1, "queued Radio ID (to be refused)");
        settings_drain();
        CK(g_dmr_id == 2300001u && g_set.val[SET_RADIO_ID] == 2300001u,
           "★ a refused Radio ID leaves the ID in use and the menu shows it (%u / %u)", g_dmr_id, g_set.val[SET_RADIO_ID]);
        CK(g_warns == w0 + 1u && !strcmp(g_last_warn, why == 0 ? "ID FROZEN: IN A NET" : "ID: NOT IN A CALL"),
           "★ ...and says why (%s)", g_last_warn);
    }
    g_rid_refuse = 1;

    reset();
    CK(menu_set(SET_TX_POWER, 3u) == 1, "queued");
    settings_drain();
    CK(g_tx_pl == 3u && g_pttp_pl == 3u, "★ tx power must reach both shadows (%u/%u)",
       g_tx_pl, g_pttp_pl);
    /* Auto: the loop takes over at the current level (both shadows unchanged); a fixed level ends it */
    CK(menu_set(SET_TX_POWER, PWR_SET_AUTO) == 1, "Auto queued");
    settings_drain();
    CK(g_ap_on == 1u && g_tx_pl == 3u && g_pttp_pl == 3u, "★ Auto keeps the level it starts from (%u %u/%u)",
       g_ap_on, g_tx_pl, g_pttp_pl);
    CK(menu_set(SET_TX_POWER, 1u) == 1, "fixed Low queued");
    settings_drain();
    CK(g_ap_on == 0u && g_tx_pl == 1u && g_pttp_pl == 1u, "★ a fixed level ends Auto (%u %u/%u)", g_ap_on, g_tx_pl, g_pttp_pl);
}

/* 2. every implemented setting actually lands */
static void t_applies(void)
{
    reset();
    menu_set(SET_RADIO_ID, 1234567u); settings_drain();
    CK(g_dmr_id == 1234567u, "radio id, got %u", g_dmr_id);

    menu_set(SET_SQUELCH, 7u); settings_drain();
    CK(g_sql_lvl == 7u, "squelch, got %u", g_sql_lvl);

    menu_set(SET_BEEP, 1u); settings_drain();
    CK(g_tone_on == 1u, "beep on");
    menu_set(SET_BEEP, 0u); settings_drain();
    CK(g_tone_on == 0u, "beep off");

    /* roger beep — a separate enable from the key beep, or turning clicks off would silence the end-of-over cue too. */
    menu_set(SET_ROGER, 1u); settings_drain();
    CK(g_roger_mode == 1u && g_tone_on == 0u, "★ roger is independent of beep (roger=%u beep=%u)",
       g_roger_mode, g_tone_on);
    menu_set(SET_ROGER, 0u); settings_drain();
    CK(g_roger_mode == 0u, "roger off");
    /* The mode is a bitmask, not a boolean. An apply of `val ? 1 : 0` maps both "Their Over" (2) and "Both" (3) onto
     * 1 = My Over — the operator selects Their Over, the menu shows Their Over, and the radio beeps at the wrong end of the
     * conversation. Such code passes every assertion above, so this is the one that pins it. */
    menu_set(SET_ROGER, 2u); settings_drain();
    CK(g_roger_mode == 2u, "★ Their Over survives apply as 2, not collapsed to 1 (got %u)", g_roger_mode);
    menu_set(SET_ROGER, 3u); settings_drain();
    CK(g_roger_mode == 3u, "★ Both survives apply as 3 (got %u)", g_roger_mode);

    /* backlight: the enum index must map to real milliseconds, not be stored raw */
    const uint32_t want[] = { 0u, 10000u, 30000u, 60000u };
    for (uint32_t i = 0; i < 4u; i++) {
        menu_set(SET_BACKLIGHT, i); settings_drain();
        CK(g_bl_timeout_ms == want[i], "backlight[%u] = %u ms, want %u",
           i, g_bl_timeout_ms, want[i]);
    }
    /* the radio ID must be masked to 24 bits — a wider value must not corrupt the LC */
    reset();
    g_set.val[SET_RADIO_ID] = 0;
    (void)setq_push(SETQ_SET, SET_RADIO_ID, 0xFFFFFFFFu);   /* bypass menu_set's range check */
    settings_drain();
    CK(g_dmr_id == 0x00FFFFFFu, "★ radio id must be masked to 24 bits, got 0x%08x", g_dmr_id);

    /* the colour code must be masked to 4 bits. menu_set's range check (0..15) makes this unreachable from the menu, but the
     * apply layer is also the path a console or CPS writer would use, and a stray value in g_dmr_cc corrupts every LC
     * built. */
    reset();
    (void)setq_push(SETQ_SET, SET_COLOUR_CODE, 0xFFu);
    settings_drain();
    CK(g_dmr_cc == 0x0Fu, "★ colour code must be masked to 4 bits, got 0x%02x", g_dmr_cc);
    CK(g_pttp_cc == 0x0Fu, "★ #337 U6-5 the colour code must reach the PTT profile too (`ptt arm` re-applies it), got 0x%02x", g_pttp_cc);
    reset();
    (void)setq_push(SETQ_SET, SET_TALKGROUP, 0xFFFFFFFFu);
    settings_drain();
    CK(g_dmr_tg == 0x00FFFFFFu, "★ talkgroup must be masked to 24 bits, got 0x%08x", g_dmr_tg);
}

/* 3. the Save action */
static void t_save(void)
{
    reset();
    CK(menu_action(ACT_SAVE) == 1, "queued");
    CK(g_saves == 0, "must NOT write flash until the drain runs");
    settings_drain();
    CK(g_saves == 1, "exactly one flash write, got %u", g_saves);
    CK(g_setap_ok == 1 && g_setap_unimpl == 0, "counted as applied");
}

/* 4. an unimplemented setting must be visible and must touch nothing */
static void t_unimpl_is_loud(void)
{
    reset();
    /* Every control in the tree is implemented, so there is no real id left to test "is loud" with. The property still
     * worth pinning protects the future: a control added to the tree and forgotten in settings_apply falls to `default:` and
     * must be reported loudly. So the drain is fed an id the tree does not know — which is precisely the path a forgotten
     * case takes. menu_set() cannot be used here: it validates against the tree and would refuse the id at the chokepoint,
     * so the drain would never see it. */
    CK(setq_push(SETQ_SET, (uint8_t)SET__COUNT, 1u) == 1, "queued an unknown id");
    settings_drain();
    CK(g_setap_unimpl == 1, "counted unimplemented, got %u", g_setap_unimpl);
    CK(g_setap_ok == 0, "must NOT count as applied");
    CK(g_warns == 1, "★ the operator must SEE it, got %u warning(s)", g_warns);
    CK(strstr(g_last_warn, "NO DRIVER") != 0, "warning text = %s", g_last_warn);
    /* and nothing else moved */
    CK(g_dmr_id==0 && g_sql_lvl==0 && g_tx_pl==0 && g_enc_on==0 && g_tone_on==0 && g_saves==0,
       "an unimplemented setting must touch no driver state");

    reset();
    menu_action(ACT_SAVE); settings_drain();
    CK(g_setap_unimpl == 0 && g_setap_ok == 1, "an implemented action is NOT reported NO DRIVER");
    CK(g_warns == 0, "and does not warn");
}

/* 5. the drain is bounded and order-preserving */
static void t_drain(void)
{
    reset();
    CK(g_setap_ok == 0, "clean");
    settings_drain();
    CK(g_setap_ok == 0 && g_warns == 0, "draining an empty queue does nothing");

    for (unsigned i = 0; i < SETQ_N - 1u; i++) menu_set(SET_SQUELCH, i % 10u);
    settings_drain();
    CK(g_setap_ok == SETQ_N - 1u, "drained all %u, got %u", SETQ_N - 1u, g_setap_ok);
    CK(g_sql_lvl == (SETQ_N - 2u) % 10u, "★ the LAST queued value must win, got %u", g_sql_lvl);
    CK(settings_cmd_pop(&(set_cmd){0}) == 0, "queue empty after the drain");

    /* a corrupt ring must not spin forever: head/tail desync, drain must still return */
    reset();
    g_set.head = 0; g_set.tail = SETQ_N - 1u;
    for (unsigned i = 0; i < SETQ_N; i++) { g_set.q[i].kind = SETQ_SET; g_set.q[i].id = SET_SQUELCH; }
    settings_drain();                       /* the guard bounds this; if it hangs, the test hangs */
    CK(1, "drain returned on a desynced ring");
}

/* Radio Check: the menu action opens the screen and keys nothing. The screen's keys queue three requests, each run once from
 * the drain through the one implementation the console also calls (echo_request = `ctl echo go|replay`, png_request =
 * `ctl ping`), a refusal counted as one. */
static void t_radio_check(void)
{
    reset(); g_png_req = g_echo_req = g_rc_open = 0; g_png_ok = g_echo_ok = 1; g_rc_mode = 0;
    CK(menu_action(ACT_RADIO_CHECK) == 1, "queued");
    CK(g_rc_open == 0, "must NOT open until the drain");
    settings_drain();
    CK(g_rc_open == 1, "★ Radio Check opens its screen exactly once, got %u", g_rc_open);
    CK(g_png_req == 0 && g_echo_req == 0, "★ ...and opening it KEYS NOTHING (ping %u echo %u)", g_png_req, g_echo_req);
    CK(g_setap_unimpl == 0, "and is not reported NO DRIVER");
    /* the range test's request: the queued value IS flags | target << 8 */
    CK(menu_action_arg(ACT_RC_ECHO, 0x02u | (7u << 8)) == 1, "an echo request is queued");
    CK(g_echo_req == 0, "must NOT run until the drain");
    settings_drain();
    CK(g_echo_req == 1 && g_echo_req_flags == 0x02u && g_echo_req_target == 7u && g_rc_mode == 1u,
       "★ ACT_RC_ECHO runs echo_request once with the flags and the radio it was given (n=%u flags=%u target=%u mode=%u)",
       g_echo_req, g_echo_req_flags, g_echo_req_target, g_rc_mode);
    g_echo_ok = 0; g_setap_bad = 0; (void)menu_action_arg(ACT_RC_ECHO, 0x01u | (0xFFu << 8)); settings_drain();
    CK(g_echo_req == 2 && g_echo_req_target == 0xFFu && g_setap_bad >= 1, "★ a REFUSED request is counted as a refusal (bad=%u)", g_setap_bad);
    g_echo_ok = 1;
    /* the silent check: the ping power ramp */
    CK(menu_action(ACT_RC_SILENT) == 1 && g_png_req == 0, "the silent check is queued");
    settings_drain();
    CK(g_png_req == 1 && g_rc_mode == 2u, "★ ACT_RC_SILENT runs png_request exactly once (n=%u mode=%u)", g_png_req, g_rc_mode);
    g_png_ok = 0; g_setap_bad = 0; (void)menu_action(ACT_RC_SILENT); settings_drain();
    CK(g_png_req == 2 && g_setap_bad >= 1, "a refused silent check is counted as a refusal");
    g_png_ok = 1;
    /* Stop gives up whichever test is running */
    g_echo_stops = g_png_stops = 0; (void)menu_action(ACT_RC_STOP); settings_drain();
    CK(g_echo_stops == 1 && g_png_stops == 1 && g_echo_req == 2 && g_png_req == 2, "★ Stop stops both tests and asks for nothing");
}
/* Keys & PTT > Range Replies: the stored value 0 is On (every saved bank already holds 0 in this slot). A variable write. */
static void t_echo_replies(void)
{
    reset(); g_echo_replies = 1u;
    CK(menu_set(SET_ECHO_REPLIES, 1u) == 1, "Off is queued"); settings_drain();
    CK(g_echo_replies == 0u, "★ the value 1 is OFF: this radio stops answering range tests (%u)", g_echo_replies);
    (void)menu_set(SET_ECHO_REPLIES, 0u); settings_drain();
    CK(g_echo_replies == 1u, "★ the value 0 — what every saved bank holds — is ON (%u)", g_echo_replies);
    g_setap_bad = 0; (void)menu_set(SET_ECHO_REPLIES, 2u); settings_drain();
    CK(g_echo_replies == 1u, "an out-of-range value changes nothing");
}

/* Hop View: the menu action opens the view once, from the drain, keys nothing, and is not NO DRIVER */
static void t_hop_view(void)
{
    reset(); g_hv_open = 0; g_png_req = 0;
    CK(menu_action(ACT_HOP_VIEW) == 1, "hop view: queued");
    CK(g_hv_open == 0, "hop view: must NOT open until the drain");
    settings_drain();
    CK(g_hv_open == 1, "★ hop view: opened exactly once, got %u", g_hv_open);
    CK(g_png_req == 0, "hop view: keys nothing (no Radio Check side effect)");
    CK(g_setap_unimpl == 0, "hop view: is not reported NO DRIVER");
}

/* a view action applied after the menu closed opens nothing (it would freeze the main screen; FM Radio would start its
 * receiver behind it), and is counted; Radio Check still sends its ping — only its screen is the menu's. Open menu: all open. */
static void t_view_after_close(void)
{
    reset(); g_hv_open = g_rc_open = g_sig_open = g_fm_open = 0; g_png_req = 0; g_png_ok = 1; g_menu_view = MV_TREE; g_chl_open_n = 0;
    CK(menu_action(ACT_HOP_VIEW) && menu_action(ACT_SIGNAL) && menu_action(ACT_FMRADIO)
       && menu_action(ACT_CHAN_LIST) && menu_action(ACT_ABOUT_LOGO) && menu_action(ACT_RADIO_CHECK), "all six queued");
    g_menu_open_stub = 0;                                 /* the menu closed before the drain ran */
    settings_drain();
    CK(g_hv_open == 0 && g_rc_open == 0 && g_sig_open == 0 && g_fm_open == 0 && g_chl_open_n == 0 && g_menu_view == MV_TREE,
       "★ #38 M2 nothing opens on a closed menu (hop %u radio-check %u sig %u fm %u chan %u view %u)",
       g_hv_open, g_rc_open, g_sig_open, g_fm_open, g_chl_open_n, g_menu_view);
    CK(g_png_req == 0, "★ #78 Radio Check is a screen now: with the menu closed it sends nothing either");
    CK(g_setap_view_dropped == 6u, "★ #38 M2 each dropped view is counted (%u)", g_setap_view_dropped);
    reset(); g_hv_open = g_fm_open = 0; g_menu_view = MV_TREE;
    CK(menu_action(ACT_HOP_VIEW) && menu_action(ACT_ABOUT_LOGO), "queued with the menu up");
    settings_drain();
    CK(g_hv_open == 1 && g_menu_view == MV_LOGO && g_setap_view_dropped == 0u, "an open menu opens them as before");
}

/* Signal and FM Radio open their view once, from the drain, key nothing, and are not NO DRIVER (Who's Here is part of the
 * Radio Check screen: t_radio_check) */
static void t_tools_views(void)
{
    reset(); g_sig_open = g_fm_open = 0; g_png_req = 0;
    CK(menu_action(ACT_SIGNAL) == 1 && menu_action(ACT_FMRADIO) == 1, "tools: both queued");
    CK(g_sig_open == 0 && g_fm_open == 0, "tools: nothing opens before the drain");
    settings_drain();
    CK(g_sig_open == 1 && g_fm_open == 1, "★ tools: each opened exactly once (signal %u, fm %u)", g_sig_open, g_fm_open);
    CK(g_png_req == 0, "tools: key nothing");
    CK(g_setap_unimpl == 0, "tools: not reported NO DRIVER");
}

/* Auto Sync: the menu value reaches the live period (the scheduler reads g_ts_auto), and an out-of-range value falls back
 * to the default rather than indexing past the table. */
static void t_auto_sync(void)
{
    reset(); g_ts_auto = TS_AUTO_DEFAULT;
    CK(menu_set(SET_AUTO_SYNC, 4u) == 1, "queued");
    CK(g_ts_auto == TS_AUTO_DEFAULT, "must NOT change until the drain");
    settings_drain();
    CK(g_ts_auto == 4u, "★ Auto Sync 60 min reaches the scheduler (got %u)", g_ts_auto);
    CK(menu_set(SET_AUTO_SYNC, 0u) == 1, "Off is a legal value"); settings_drain();
    CK(g_ts_auto == 0u, "★ Off reaches it too");
    CK(menu_set(SET_AUTO_SYNC, 9u) == 0, "★ an out-of-range value is refused at the chokepoint");
    /* a change re-times the scheduler's armed re-check; re-applying the same value must not (it would push it back) */
    g_tsw_auto_chg = 0;
    menu_set(SET_AUTO_SYNC, 2u); settings_drain();
    CK(g_tsw_auto_chg == 1u, "★ #297 a changed Auto Sync tells the scheduler once (got %u)", g_tsw_auto_chg);
    menu_set(SET_AUTO_SYNC, 2u); settings_drain();
    CK(g_tsw_auto_chg == 1u, "★ #297 the SAME value does not re-time the re-check (got %u)", g_tsw_auto_chg);
}

/* GPS: default On; the menu value reaches the flag at the drain (so the next 0x1F write carries it), and the 0x1F re-send —
 * a device call — happens once, in the service, never in the drain. */
static void t_gps(void)
{
    reset(); g_gps_on = 1u; g_hw_gps_calls = 0; g_hw_gps_last = 0xFFu;
    CK(menu_set(SET_GPS, 0u) == 1, "GPS Off is settable");
    CK(g_gps_on == 1u, "must NOT change until the drain");
    settings_drain();
    CK(g_gps_on == 0u, "★ GPS Off reaches the 0x1F flag at the drain");
    CK(g_hw_gps_calls == 0, "★★ settings_drain() MUST NOT re-send 0x1F (1 ms tick, g_bus), got %u", g_hw_gps_calls);
    settings_service();
    CK(g_hw_gps_calls == 1 && g_hw_gps_last == 0u, "★ the service re-sends 0x1F once, Off (n=%u)", g_hw_gps_calls);
    CK(menu_set(SET_GPS, 1u) == 1, "On"); settings_drain(); settings_service();
    CK(g_gps_on == 1u && g_hw_gps_calls == 2 && g_hw_gps_last == 1u, "★ and On again");
    CK(menu_set(SET_GPS, 2u) == 0, "★ a BOOL takes 0/1 only");
}

/* Squelch: the level reaches g_sql_lvl at the drain, and the live 0x48/0x49 write happens now — once, in the service (bus
 * held), never in the drain — through the same rf_squelch_live() `rf sql` calls. */
static void t_sql_live(void)
{
    reset(); g_hw_sql_calls = 0; g_hw_sql_last = 0xFFu;
    CK(menu_set(SET_SQUELCH, 6u) == 1, "Squelch 6 is settable");
    settings_drain();
    CK(g_sql_lvl == 6u, "★ the level reaches g_sql_lvl at the drain (got %u)", g_sql_lvl);
    CK(g_hw_sql_calls == 0, "★★ settings_drain() MUST NOT write 0x48/0x49 (1 ms tick, g_bus), got %u", g_hw_sql_calls);
    settings_service();
    CK(g_hw_sql_calls == 1 && g_hw_sql_last == 6u, "★ #337 U17-2 the service applies squelch NOW, once, at 6 (n=%u last=%u)",
       g_hw_sql_calls, g_hw_sql_last);
    settings_service();
    CK(g_hw_sql_calls == 1, "★ applied once, not on every service pass (n=%u)", g_hw_sql_calls);
}

/* Bluetooth: the menu value reaches the want at the drain; the module work is bt_service's, never the drain's. */
static void t_bt(void)
{
    reset(); g_bt_want = 0u;
    CK(menu_set(SET_BT, 1u) == 1, "Bluetooth On is settable");
    CK(g_bt_want == 0u, "must NOT change until the drain");
    settings_drain();
    CK(g_bt_want == 1u, "★ Bluetooth On reaches the want at the drain");
    CK(menu_set(SET_BT, 0u) == 1, "Off"); settings_drain();
    CK(g_bt_want == 0u, "★ and Off again");
    CK(menu_set(SET_BT, 2u) == 0, "★ a BOOL takes 0/1 only");
}

/* Sync Now: the menu action runs the one implementation (tsw_request — `rtc sync req` calls it too), once, from the drain;
 * a refusal (no seed) is counted as a refusal. */
static void t_sync_now(void)
{
    reset(); g_tsw_req = 0; g_tsw_ok = 1;
    CK(menu_action(ACT_SYNC_NOW) == 1, "queued");
    CK(g_tsw_req == 0, "must NOT run until the drain");
    settings_drain();
    CK(g_tsw_req == 1, "★ Sync Now runs tsw_request exactly once, got %u", g_tsw_req);
    CK(g_setap_unimpl == 0, "and is not reported NO DRIVER");
    reset(); g_tsw_req = 0; g_tsw_ok = 0;
    menu_action(ACT_SYNC_NOW); settings_drain();
    CK(g_tsw_req == 1 && g_setap_bad >= 1, "★ a refused Sync Now is counted as a refusal (bad=%u)", g_setap_bad);
    g_tsw_ok = 1;
}

/* the pairing controls: the action keys the PA, the value does not */
static void t_pairing(void)
{
    reset(); g_pair_auto=g_pair_join=0; g_pair_join_code=0;
    CK(menu_action(ACT_PAIR_START) == 1, "queued");
    CK(g_pair_auto == 0, "must NOT run until the drain");
    settings_drain();
    CK(g_pair_auto == 1, "★ Pairing runs pair_cmd_auto exactly once, got %u", g_pair_auto);
    CK(g_setap_unimpl == 0, "and is no longer reported NO DRIVER");

    /* the wizard's JOIN carries the code in the action: the drain joins with exactly that code, keys nothing, and refuses
     * anything that is not 6 digits */
    reset(); g_pair_auto=g_pair_join=0;
    CK(menu_action_arg(ACT_PAIR_JOIN, 123456u) == 1, "a join is queued");
    settings_drain();
    CK(g_pair_join == 1 && g_pair_join_code == 123456u,
       "★ the wizard's JOIN joins with its code (n=%u code=%u)", g_pair_join, g_pair_join_code);
    CK(g_pair_auto == 0, "★ joining must NOT key the PA");
    reset(); g_pair_join=0; { unsigned bad0 = g_setap_bad;
    CK(menu_action_arg(ACT_PAIR_JOIN, 1000000u) == 1, "queued (the drain is the validator)");
    settings_drain();
    CK(g_pair_join == 0 && g_setap_bad == bad0 + 1u, "★ 7 digits is refused at the drain, never joined (bad +%u)", g_setap_bad - bad0); }
    CK(menu_set(SET_CLEAR_RX, 123456u) == 0, "★ #360 a pairing code through the old SET_PAIR_CODE slot is refused");
    reset(); g_pwiz_open = g_pair_cancel = 0;
    menu_action(ACT_PAIR_WIZARD); menu_action(ACT_PAIR_CANCEL); settings_drain();
    CK(g_pwiz_open == 1 && g_pair_cancel == 1 && g_pair_auto == 0, "open + cancel run their one function each, and key nothing");
}

/* ── Mic Gain is a device call — the drain defers it, only the service applies it ───────────────────────────────────── */
static void t_deferred_mic_gain(void)
{
    reset(); g_hw_mic_calls = 0; g_mic_gain_lvl = 3;
    CK(menu_set(SET_MIC_GAIN, 5u) == 1, "Mic Gain 5 must be settable (range 1..5)");
    CK(menu_set(SET_MIC_GAIN, 6u) == 0, "Mic Gain 6 must be REFUSED (stock has 5 levels)");
    settings_drain();
    CK(g_hw_mic_calls == 0, "★★ settings_drain() MUST NOT call hw_mic_gain_apply (1 ms tick, g_bus), got %u", g_hw_mic_calls);
    settings_service();
    CK(g_hw_mic_calls == 1, "settings_service() must apply Mic Gain exactly once, got %u", g_hw_mic_calls);
    CK(g_mic_gain_lvl == 5, "Mic Gain applied as %u, want 5", g_mic_gain_lvl);
}

/* ── Enhance Sound is a device call (six baseband blocks under g_bus): the drain defers it, only the service applies it, and
 * never under a call. Mic Gate is a variable write, live at once (every digital arm's mic stage reads it). ── */
static void t_enh_sound(void)
{
    reset(); g_enh_calls = 0u; g_enh_sound = 0u; g_busy_stub = 0; g_micgate_on = 1u; g_micgate_ovr = 0xFFu;
    CK(menu_set(SET_ENH_SOUND, 2u) == 1, "Enhance Sound 2 (Indoor) settable");
    CK(menu_set(SET_ENH_SOUND, ENH_SOUND_N) == 0, "★ a 5th Enhance Sound value is REFUSED by the menu (stock has 4)");
    settings_drain();
    CK(g_enh_calls == 0u && g_enh_sound == 0u, "★★ settings_drain() MUST NOT send the profile (1 ms tick, g_bus) — calls %u", g_enh_calls);
    settings_service();
    CK(g_enh_calls == 1u && g_enh_sound == 2u, "★ the service applies it exactly once: calls %u profile %u", g_enh_calls, g_enh_sound);
    { set_cmd c = { SETQ_SET, SET_ENH_SOUND, ENH_SOUND_N };
      CK(settings_apply_one(&c) == SETAP_BAD, "★★ the apply refuses a value past the list (a replayed bank's bad value)");
      settings_service(); CK(g_enh_calls == 1u, "...and nothing is sent for it, calls %u", g_enh_calls); }
    /* never under a call: pending while busy, sent when the call ends */
    g_busy_stub = 1;
    CK(menu_set(SET_ENH_SOUND, 3u) == 1, "Enhance Sound 3 settable mid-call"); settings_drain(); settings_service();
    CK(g_enh_calls == 1u && g_enh_sound == 2u, "★★ a profile must not be sent under a call (300 ms on the bus): calls %u profile %u", g_enh_calls, g_enh_sound);
    g_busy_stub = 0; settings_service();
    CK(g_enh_calls == 2u && g_enh_sound == 3u, "★ ...and is when the call ends: calls %u profile %u", g_enh_calls, g_enh_sound);
    /* Mic Gate */
    CK(menu_set(SET_MIC_GATE, 0u) == 1, "Mic Gate Off settable"); settings_drain();
    CK(g_micgate_on == 0u, "★ Mic Gate Off is the variable at once (the next arm's mic stage reads it), got %u", g_micgate_on);
    CK(menu_set(SET_MIC_GATE, 1u) == 1, "Mic Gate On settable"); settings_drain();
    CK(g_micgate_on == 1u, "★ Mic Gate On, got %u", g_micgate_on);
    CK(menu_set(SET_MIC_GATE, 2u) == 0, "★ Mic Gate has two values");
    g_enh_sound = 0u;
}

/* ── Audio > Vocoder (voc_opt.h): the row writes a variable, live at once and refused past its list; the bit function
 * changes only noise suppression (bit 3) and the vocoder's AGC (bit 0) of a VOCODER_CMODE byte — never the relay bit — and
 * value 0 is the stock byte unchanged. ── */
static void t_vocoder(void)
{
    reset(); g_voc_opt = 0u;
    for (uint32_t v = 0u; v < VOC_OPT_N; v++) {
        CK(menu_set(SET_VOCODER, v) == 1, "Vocoder test %u settable", v); settings_drain();
        CK(g_voc_opt == v, "★ Vocoder test %u is the variable at once, got %u", v, g_voc_opt);
    }
    CK(menu_set(SET_VOCODER, VOC_OPT_N) == 0, "★ a value past the list is REFUSED");
    { set_cmd c = { SETQ_SET, SET_VOCODER, VOC_OPT_N };
      CK(settings_apply_one(&c) == SETAP_BAD && g_voc_opt == VOC_OPT_N - 1u, "★★ the apply refuses it too and keeps the value"); }
    CK(voc_cmode(0u, 0x18u) == 0x18u && voc_cmode(0u, 0x08u) == 0x08u, "★★ Stock leaves stock's two bytes as they are");
    CK(voc_cmode(1u, 0x18u) == 0x10u && voc_cmode(1u, 0x08u) == 0x00u, "★★ No NS clears bit 3 and ONLY bit 3 (the relay bit stays): %02x %02x", voc_cmode(1u, 0x18u), voc_cmode(1u, 0x08u));
    CK(voc_cmode(2u, 0x18u) == 0x19u && voc_cmode(2u, 0x08u) == 0x09u, "★★ AGC sets bit 0 and ONLY bit 0: %02x %02x", voc_cmode(2u, 0x18u), voc_cmode(2u, 0x08u));
    CK(voc_cmode(3u, 0x18u) == 0x11u && voc_cmode(3u, 0x08u) == 0x01u, "★★ both: %02x %02x", voc_cmode(3u, 0x18u), voc_cmode(3u, 0x08u));
    CK(voc_cmode(VOC_OPT_N, 0x18u) == 0x18u && voc_cmode(0xFFu, 0x08u) == 0x08u, "★ a value past the list changes nothing");
    for (unsigned v = 0; v < 256u; v++) for (unsigned t = 0; t < VOC_OPT_N; t++)
        if ((voc_cmode((uint8_t)t, (uint8_t)v) ^ v) & 0xF6u) { CK(0, "★★ test %u changed a bit other than 3 / 0 of %02x", t, v); t = VOC_OPT_N; v = 256u; }
    g_voc_opt = 0u;
}

/* ── AnaMic Level is a variable write (the next analog key and RX entry read it), menu 1..5 = the stock 0..4 ── */
static void t_ana_mic(void)
{
    reset(); g_ana_mic = 2u; g_hw_mic_calls = 0;
    CK(menu_set(SET_ANA_MIC, 5u) == 1, "AnaMic 5 must be settable (range 1..5)");
    CK(menu_set(SET_ANA_MIC, 0u) == 0 && menu_set(SET_ANA_MIC, 6u) == 0, "AnaMic 0 and 6 must be REFUSED (stock has 5 levels)");
    settings_drain();
    CK(g_ana_mic == 4u, "★ AnaMic 5 -> stock index 4 (0x44 = 0x0CFF), got %u", g_ana_mic);
    CK(menu_set(SET_ANA_MIC, 1u) == 1, "AnaMic 1 settable"); settings_drain();
    CK(g_ana_mic == 0u, "★ AnaMic 1 -> stock index 0 (0x44 = 0x07FF), got %u", g_ana_mic);
    settings_service();
    CK(g_hw_mic_calls == 0, "★ and it never touches the DigiMic (codec) level");
}

/* Reset Settings / Wipe Keys: each runs its wipe (Reset never touches the seed), restarts only on a verified wipe, and
 * neither runs during a call. */
static void t_reset_wipe(void)
{
    reset(); g_prefs_wipes = g_rc_wipes = g_reboots = 0; g_wipe_ok = 1; g_busy_stub = 0;
    CK(menu_action(ACT_RESET_SETTINGS) == 1, "Reset Settings queued"); settings_drain();
    CK(g_prefs_wipes == 1u && g_rc_wipes == 0u && g_reboots == 1u, "★ Reset = prefs wipe ONLY (seed kept) + restart: p=%u rc=%u rb=%u",
       g_prefs_wipes, g_rc_wipes, g_reboots);
    reset(); g_prefs_wipes = g_rc_wipes = g_reboots = 0;
    menu_action(ACT_WIPE_KEYS); settings_drain();
    CK(g_rc_wipes == 1u && g_reboots == 1u, "★ Wipe Keys = cfg wipe + restart: rc=%u rb=%u", g_rc_wipes, g_reboots);
    reset(); g_prefs_wipes = g_rc_wipes = g_reboots = 0; g_busy_stub = 1; g_warns = 0;
    menu_action(ACT_WIPE_KEYS); menu_action(ACT_RESET_SETTINGS); settings_drain();
    CK(g_rc_wipes == 0u && g_prefs_wipes == 0u && g_reboots == 0u && g_warns == 2u, "★★ during a call neither wipes (IRQ-off erases), both said");
    g_busy_stub = 0;
    reset(); g_prefs_wipes = g_rc_wipes = g_reboots = 0; g_wipe_ok = 0; g_warns = 0;
    menu_action(ACT_WIPE_KEYS); settings_drain();
    CK(g_rc_wipes == 1u && g_reboots == 0u && g_warns == 1u && strcmp(g_last_warn, "WIPE FAILED") == 0,
       "★★ an unverified wipe must NOT restart (the seed may still load) and must say so: rb=%u '%s'", g_reboots, g_last_warn);
    g_wipe_ok = 1;
}

/* Key Func: a menu row binds the key it names (id -> key, slot), takes effect as a variable write, and a value outside the
 * row's own list is refused at apply (a replayed bank cannot bind a function its row does not offer). */
static void t_keyfunc(void)
{
    reset();
    for (int k = 0; k < KFK__N; k++) { g_kf_idx[k][0] = kf_default(k, 0); g_kf_idx[k][1] = kf_default(k, 1); }
    CK(menu_set(SET_KEY_P2L, 3u) == 1, "P2 Long settable"); settings_drain();
    CK(g_kf_idx[KFK_P2][1] == 3u && kf_bound(KFK_P2, 1) == KF_CHTYPE, "★ P2 Long -> key P2 slot long = Switch ChType, got %u", g_kf_idx[KFK_P2][1]);
    CK(menu_set(SET_KEY_TOPS, 5u) == 1, "Top Short settable"); settings_drain();
    CK(g_kf_idx[KFK_TOP][0] == 5u && kf_bound(KFK_TOP, 0) == KF_MONITOR, "★ Top Short -> Monitor, got %u", g_kf_idx[KFK_TOP][0]);
    CK(g_kf_idx[KFK_PF1][0] == 1u && g_kf_idx[KFK_PF2][0] == 5u, "the other keys are untouched");
    { set_cmd c; c.kind = SETQ_SET; c.id = SET_KEY_PF1L; c.val = KF_NLONG; uint8_t was = g_kf_idx[KFK_PF1][1];
      CK(settings_apply_one(&c) == SETAP_BAD && g_kf_idx[KFK_PF1][1] == was, "★★ an index past the row's list is REFUSED at apply"); }
    { set_cmd c; c.kind = SETQ_SET; c.id = SET_KEY_TOPS; c.val = KF_NSHORT; uint8_t was = g_kf_idx[KFK_TOP][0];
      CK(settings_apply_one(&c) == SETAP_BAD && g_kf_idx[KFK_TOP][0] == was, "★★ TOP's Short list is the shorter one (no TBST) — its end is refused"); }
    { set_cmd c; c.kind = SETQ_SET; c.id = SET_KEY_PF2S; c.val = KF_NSHORT; 
      CK(settings_apply_one(&c) == SETAP_OK && kf_bound(KFK_PF2, 0) == KF_SQL, "PF2's Short list is the direct one (its last entry is valid)"); }
}

/* ── Band width — the variable now, the live re-entry deferred to the service, never under a call ── */
static void t_bandwidth(void)
{
    reset(); g_ana_wide = 1u; g_bw_live_calls = 0u;
    CK(menu_get(SET_BANDWIDTH) == 0u, "★ Band width's 0 is Wide (what every build has transmitted), shadow %u", menu_get(SET_BANDWIDTH));
    CK(menu_set(SET_BANDWIDTH, 1u) == 1, "Narrow settable"); settings_drain();
    CK(g_ana_wide == 0u, "★ Narrow -> g_ana_wide 0, got %u", g_ana_wide);
    CK(g_bw_live_calls == 0u, "★★ the drain must NOT re-enter receive (1 ms tick, g_bus) — got %u", g_bw_live_calls);
    settings_service();
    CK(g_bw_live_calls == 1u, "★ the service applies it live exactly once, got %u", g_bw_live_calls);
    CK(menu_set(SET_BANDWIDTH, 2u) == 0, "★ a third width is REFUSED");
    /* an old prefs bank: saved before Band width existed, its slot holds 0 — replayed, it must come back Wide, not Narrow */
    { set_cmd c; c.kind = SETQ_SET; c.id = SET_BANDWIDTH; c.val = 0u; g_ana_wide = 0u;
      CK(settings_apply_one(&c) == SETAP_OK && g_ana_wide == 1u, "★★ a pre-stage bank's 0 must replay as WIDE, got wide=%u", g_ana_wide); }
}

/* ── the channel's sub-audio. RCDT is the receive entry's: the service re-enters receive, once, never the drain and never
 * under a call. TCDT (read at the key) and Squelch mode (read by the poll) are variable writes. ── */
static void t_subaudio(void)
{
    reset(); g_sa_tx = g_sa_rx = SA_OFF; g_sa_sq_tone = 0u; g_sa_live_calls = 0u; g_busy_stub = 0;
    CK(menu_set(SET_TX_TONE, SA_CTC0 + 13u) == 1, "TCDT 100.0 settable"); settings_drain(); settings_service();
    CK(g_sa_tx == SA_CTC0 + 13u, "★ TCDT -> g_sa_tx, got %u", g_sa_tx);
    CK(g_sa_live_calls == 0u, "★ TCDT is read at the key: no receive re-entry, got %u", g_sa_live_calls);
    CK(menu_set(SET_RX_TONE, SA_DCSI0 + 0754u) == 1, "RCDT D754I settable"); settings_drain();
    CK(g_sa_rx == SA_DCSI0 + 0754u, "★ RCDT -> g_sa_rx, got %u", g_sa_rx);
    CK(g_sa_live_calls == 0u, "★★ the drain must NOT re-enter receive (1 ms tick, g_bus) — got %u", g_sa_live_calls);
    settings_service();
    CK(g_sa_live_calls == 1u, "★ the service re-enters receive exactly once, got %u", g_sa_live_calls);
    /* never under a call: pending while busy, applied when the call ends */
    g_sa_live_calls = 0u; g_busy_stub = 1;
    CK(menu_set(SET_RX_TONE, SA_CTC0 + 1u) == 1, "RCDT 67.0 settable mid-call"); settings_drain(); settings_service();
    CK(g_sa_live_calls == 0u, "★★ RCDT must not re-enter receive under a call, got %u", g_sa_live_calls);
    g_busy_stub = 0; settings_service();
    CK(g_sa_live_calls == 1u, "★ ...and does when the call ends, got %u", g_sa_live_calls);
    CK(menu_set(SET_SQ_MODE, 1u) == 1, "Squelch mode CTC/DCS settable"); settings_drain();
    CK(g_sa_sq_tone == 1u, "★ Squelch mode -> g_sa_sq_tone, got %u", g_sa_sq_tone);
    CK(menu_set(SET_SQ_MODE, 2u) == 0, "★ a third squelch mode is REFUSED (stock 2-4 need optional signalling)");
    CK(menu_set(SET_TX_TONE, SA_MAX + 1u) == 0 && menu_set(SET_RX_TONE, SA_MAX + 1u) == 0, "★ past D777I is REFUSED");
    { set_cmd c; c.kind = SETQ_SET; c.id = SET_RX_TONE; c.val = SA_MAX + 1u;
      CK(settings_apply_one(&c) == SETAP_BAD, "★ the apply refuses an out-of-range tone even past the menu bound"); }
}

/* ── Tx Freq: the offset from the channel's receive frequency (as the stock firmware keeps it), band-gated like a key ── */
static void t_txfreq(void)
{
    reset(); g_chan_khz = g_cur_khz = 440000u; g_chan_txoff_khz = 0; g_setch_n = 0; g_warns = 0;
    CK(menu_set(SET_TX_FREQ, 445000u) == 1, "Tx Freq 445.000 settable"); settings_drain();
    CK(g_chan_txoff_khz == 5000, "★ Tx Freq is held as the OFFSET from Frequency (+5000 kHz), got %d", (int)g_chan_txoff_khz);
    CK(g_setch_n == 0u, "★ a Tx Freq edit retunes NOTHING (the key reads it), got %u retunes", g_setch_n);
    CK(cs_tx_of(440000u, g_chan_khz, g_chan_txoff_khz) == 445000u, "★ the channel keys 445.000");
    CK(cs_tx_of(441000u, g_chan_khz, g_chan_txoff_khz) == 441000u, "★ a frequency that is not the channel's keys where it is told");
    /* as in the stock firmware: an Rx Freq edit keeps the offset — the TX moves with it */
    CK(menu_set(SET_FREQ, 446000u) == 1, "Frequency 446.000 settable"); settings_drain(); settings_service();
    CK(g_chan_khz == 446000u && g_chan_txoff_khz == 5000, "★ Frequency moved, the offset stayed (rx %u off %d)", g_chan_khz, (int)g_chan_txoff_khz);
    CK(cs_tx_of(g_chan_khz, g_chan_khz, g_chan_txoff_khz) == 451000u, "★ ...so the TX moved with it to 451.000, got %u",
       cs_tx_of(g_chan_khz, g_chan_khz, g_chan_txoff_khz));
    /* a TX this radio may not transmit on is refused, said, and changes nothing (the stock firmware refuses that key) */
    CK(menu_set(SET_TX_FREQ, 300000u) == 1, "300.000 queues (in the row's range)"); settings_drain();
    CK(g_chan_txoff_khz == 5000 && g_warns == 1u, "★★ an out-of-band Tx Freq is REFUSED and said (off %d warns %u)", (int)g_chan_txoff_khz, g_warns);
    CK(g_set.val[SET_TX_FREQ] == 451000u, "★ the row falls back to the TX in use, got %u", g_set.val[SET_TX_FREQ]);
    /* back to simplex: Tx Freq = Frequency */
    CK(menu_set(SET_TX_FREQ, 446000u) == 1, "Tx = Rx settable"); settings_drain();
    CK(g_chan_txoff_khz == 0 && cs_tx_of(446000u, g_chan_khz, 0) == 446000u, "★ Tx Freq = Frequency is simplex, off %d", (int)g_chan_txoff_khz);
    CK(set_is_chan_field(SET_TX_FREQ), "★ Tx Freq is a CHANNEL field (written back to the record, never prefs)");
}

/* ── TX Timer = the stock index x 30 s into the one TOT; ships Off (R-B2) ── */
static void t_tot(void)
{
    reset(); g_hw_tot_ms = 0u;
    CK(menu_get(SET_TOT) == 0u, "★ TX Timer ships Off (R-B2), shadow %u", menu_get(SET_TOT));
    CK(menu_set(SET_TOT, 4u) == 1, "120S settable"); settings_drain();
    CK(g_hw_tot_ms == 120000u, "★ 120S -> 120000 ms, got %u", g_hw_tot_ms);
    CK(menu_set(SET_TOT, 9u) == 0, "★ past 240S REFUSED (9 options)");
    CK(menu_set(SET_TOT, 0u) == 1, "Off settable"); settings_drain();
    CK(g_hw_tot_ms == 0u, "★ Off -> 0 (disabled), got %u", g_hw_tot_ms);
}

/* ── Clear RX: Always relay (0, the default) / Stock (1) into the one variable the RX arm's COND_RXRELAY reads ── */
static void t_clear_rx(void)
{
    reset(); g_rx_clear_stock = 0u;
    CK(menu_get(SET_CLEAR_RX) == 0u, "★ Clear RX ships Always relay, shadow %u", menu_get(SET_CLEAR_RX));
    CK(menu_set(SET_CLEAR_RX, 1u) == 1, "Stock settable"); settings_drain();
    CK(g_rx_clear_stock == 1u, "★ Stock -> g_rx_clear_stock 1, got %u", g_rx_clear_stock);
    CK(menu_set(SET_CLEAR_RX, 2u) == 0, "★ a third value REFUSED (2 options)");
    { set_cmd c = { SETQ_SET, SET_CLEAR_RX, 2u }; CK(settings_apply_one(&c) == SETAP_BAD && g_rx_clear_stock == 1u, "★ the drain refuses 2 and keeps Stock"); }
    CK(menu_set(SET_CLEAR_RX, 0u) == 1, "Always relay settable"); settings_drain();
    CK(g_rx_clear_stock == 0u, "★ Always relay -> 0, got %u", g_rx_clear_stock);
}

/* ── the volume knob owns the level — the menu has no Volume row, so the chokepoint refuses it ──────────
 * (The deferral mechanism Mic Gain uses is proven by t_deferred_mic_gain.) */
static void t_volume_is_the_knobs(void)
{
    reset(); g_hw_vol_calls = 0;
    CK(menu_set(SET_VOLUME, 55u) == 0, "★ U10 a menu volume is refused: the knob is the one control");
    settings_drain(); settings_service();
    CK(g_hw_vol_calls == 0, "★ ...and nothing reaches the device, got %u", g_hw_vol_calls);
}

/* ── a Save asked for mid-call is held (no IRQ-off flash writes under a call), then runs once at the first idle drain ── */
static void t_save_held_in_call(void)
{
    reset(); g_busy_stub = 1;
    CK(menu_action(ACT_SAVE) == 1, "queued");
    settings_drain();
    CK(g_saves == 0, "★ U13 a save during a call must NOT write flash, got %u", g_saves);
    settings_drain();
    CK(g_saves == 0, "★ ...not while the call stays up either, got %u", g_saves);
    g_busy_stub = 0; settings_drain();
    CK(g_saves == 1, "★ U13 the held save runs exactly once when the call ends, got %u", g_saves);
    settings_drain();
    CK(g_saves == 1, "★ ...and only once, got %u", g_saves);
    CK(g_save_live_key == 0, "★ #361 M1 the menu Save persisted the LIVE key (flag %d) — a `hop seed <test>` would be stored", g_save_live_key);
    /* the console's provisioning `cfg save` persists the live key — at once, and when held for a call */
    reset(); g_save_live_key = -1;
    CK(settings_save_request(1) == 1 && g_save_live_key == 1, "★ #361 M1 `cfg save` did not persist the live key (flag %d)", g_save_live_key);
    reset(); g_busy_stub = 1; g_save_live_key = -1;
    CK(settings_save_request(1) == 0, "held");
    g_busy_stub = 0; settings_drain();
    CK(g_saves == 1 && g_save_live_key == 1, "★ #361 M1 a `cfg save` held for a call lost its live key (saves %u flag %d)", g_saves, g_save_live_key);
    reset(); g_busy_stub = 1; g_save_live_key = -1;
    menu_action(ACT_SAVE); settings_drain(); g_busy_stub = 0; settings_drain();
    CK(g_save_live_key == 0, "★ #361 M1 a menu Save held for a call came back as a live-key save (flag %d)", g_save_live_key);
    /* a save whose stores do not read back is said on the glass, now and when held */
    reset(); g_host_save_ok = 0; g_warns = 0;
    menu_action(ACT_SAVE); settings_drain();
    CK(g_warns == 1 && strcmp(g_last_warn, "SAVE FAILED") == 0, "★ #337 U7 a failed Save was silent (warns %u '%s')", g_warns, g_last_warn);
    reset(); g_busy_stub = 1; g_warns = 0;
    menu_action(ACT_SAVE); settings_drain(); g_busy_stub = 0; settings_drain();
    CK(g_warns == 1, "★ #337 U7 a failed HELD Save was silent (warns %u)", g_warns);
    g_host_save_ok = 1;
}

/* the menu's Take Master is persisted (the menu has no `plan save`) — and held while a call is up */
static void t_take_master_saved(void)
{
    reset(); g_bp_saves = 0; g_busy_stub = 1;
    CK(menu_action(ACT_PLAN_FORCE) == 1, "queued");
    settings_drain(); settings_drain();
    CK(g_bp_saves == 0, "★ #337 U6-4 Take Master wrote flash during a call (%u)", g_bp_saves);
    g_busy_stub = 0; settings_drain();
    CK(g_bp_saves == 1, "★ #337 U6-4 the menu's Take Master was never saved (%u) — a reboot is a slave at the old term", g_bp_saves);
    settings_drain();
    CK(g_bp_saves == 1, "★ ...and saved once (%u)", g_bp_saves);
}

/* Store on change: a persistable change is saved once, 2 s after the last change, through the one save request; held
 * during a call; a non-persistable change (the FH enable, which radio_cfg stores itself) costs no write. */
static void t_autosave(void)
{
    reset(); g_setap_host_ms = 1000u;
    CK(menu_set(SET_SQUELCH, 5u) == 1, "queued"); settings_drain();
    CK(g_saves == 0 && g_setap_autosave == 1u, "★ a change is MARKED, not saved at once (saves %u)", g_saves);
    g_setap_host_ms = 2000u; menu_set(SET_BEEP, 1u); settings_drain();          /* a second edit re-arms the quiet time */
    g_setap_host_ms = 3500u; settings_drain();
    CK(g_saves == 0, "★ not before 2 s of quiet after the LAST change (saves %u)", g_saves);
    g_setap_host_ms = 4000u; settings_drain();
    CK(g_saves == 1 && g_setap_autosaves == 1u, "★ #351 the changes were never stored (saves %u)", g_saves);
    g_setap_host_ms = 9000u; settings_drain();
    CK(g_saves == 1, "★ ...and stored ONCE (saves %u)", g_saves);

    reset(); g_setap_host_ms = 100u; menu_set(SET_MIC_GAIN, 4u); settings_drain();
    g_busy_stub = 1; g_setap_host_ms = 5000u; settings_drain();
    CK(g_saves == 0, "★ a store-on-change during a call must NOT write flash (saves %u)", g_saves);
    g_busy_stub = 0; settings_drain();
    CK(g_saves == 1, "★ ...it runs when the call ends (saves %u)", g_saves);

    reset(); g_setap_host_ms = 100u; { const unsigned m0 = g_chan_marks; menu_set(SET_FH_EN, 0u); settings_drain();
    CK(g_fh_enabled == 0u, "★ #351 Freq Hop Off reached fh_set_enabled");
    g_setap_host_ms = 9000u; settings_drain();
    /* Freq Hop is a channel field: the edit marks the channel in use and the store-on-change writes it back */
    CK(g_saves == 1 && g_chan_marks == m0 + 1u, "★ Stage 2 Freq Hop is the channel's: the edit marks it and is stored once (saves %u marks +%u)",
       g_saves, g_chan_marks - m0); }
    menu_set(SET_FH_EN, 1u); settings_drain();
    CK(g_fh_enabled == 1u, "Freq Hop On reached fh_set_enabled");
}

/* Mode and Frequency reach the one implementation (hw_set_mode / radio_set_channel_khz) from the service, never under a
 * call; an out-of-band channel is refused and said; FH off returns to the channel; the save waits for the device work it
 * stores. */
static void t_mode_freq(void)
{
    reset(); g_setch_n = 0; g_hwmode_n = 0; g_hwmode_ret = 0; g_hop_n_stub = 0; g_busy_stub = 0; g_warns = 0;
    CK(menu_set(SET_FREQ, 145500u) == 1, "queued"); settings_drain();
    CK(g_setch_n == 0, "★ the drain must NOT tune (device work is the service's)");
    settings_service();
    CK(g_setch_n == 1 && g_setch_last == 145500u && g_setch_tune == 0, "★ Frequency reached radio_set_channel_khz(145500, menu) (n %u last %u)",
       g_setch_n, g_setch_last);

    reset(); g_setch_n = 0; g_warns = 0; g_chan_khz = 440000u;
    menu_set(SET_FREQ, 200000u); settings_drain(); settings_service();
    CK(g_setch_n == 0, "★ an out-of-band channel (200 MHz) must never be tuned");
    CK(g_warns == 1 && strcmp(g_last_warn, "FREQ NOT ALLOWED") == 0, "★ ...and the refusal is SAID (warns %u '%s')", g_warns, g_last_warn);
    CK(g_set.val[SET_FREQ] == 440000u, "★ the shadow falls back to the channel in use, got %u", g_set.val[SET_FREQ]);

    reset(); g_setch_n = 0; g_busy_stub = 1;
    menu_set(SET_FREQ, 439000u); settings_drain(); settings_service(); settings_service();
    CK(g_setch_n == 0, "★ a retune never lands under a call");
    g_busy_stub = 0; settings_service();
    CK(g_setch_n == 1 && g_setch_last == 439000u, "★ ...it runs when the call ends (n %u)", g_setch_n);

    reset(); g_hwmode_n = 0; g_chan_khz = 145500u; g_cur_khz = 440050u; g_mode = MODE_DMR;
    menu_set(SET_MODE, 1u); settings_drain(); settings_service();
    CK(g_hwmode_n == 1 && g_hwmode_last == MODE_ANALOG, "★ Mode FM reached hw_set_mode(ANALOG) (n %u)", g_hwmode_n);
    CK(g_cur_khz == 145500u, "★ FM enters on the CHANNEL, not the last hop channel, got %u", g_cur_khz);
    /* the Mode row committed with the current mode is no change: no hw_set_mode (it would run a full ~2 s cold entry) */
    reset(); g_hwmode_n = 0; g_mode = MODE_DMR;
    menu_set(SET_MODE, 0u); settings_drain(); settings_service();
    CK(g_hwmode_n == 0, "★ #361 M2 an unchanged Mode commit (DMR -> DMR) ran hw_set_mode (n %u) = a full cold entry", g_hwmode_n);
    reset(); g_hwmode_n = 0; g_hwmode_ret = -4; g_warns = 0; g_mode = MODE_ANALOG;   /* a real change (FM -> DMR) to refuse */
    menu_set(SET_MODE, 0u); settings_drain(); settings_service();
    CK(g_warns == 1 && strcmp(g_last_warn, "PAIRING: MODE KEPT") == 0, "★ a pairing refusal is SAID (warns %u '%s')", g_warns, g_last_warn);
    /* DMR -> FM refused: the entry tuned nothing, so g_cur_khz stays where the radio is (here, a hop channel) */
    reset(); g_hwmode_n = 0; g_hwmode_ret = -4; g_warns = 0; g_mode = MODE_DMR; g_chan_khz = 145500u; g_cur_khz = 440050u;
    menu_set(SET_MODE, 1u); settings_drain(); settings_service();
    CK(g_hwmode_n == 1 && g_cur_khz == 440050u, "★ #361 S5 a refused FM entry left g_cur_khz %u (the radio is still on 440050)", g_cur_khz);
    g_hwmode_ret = 0;

    /* Freq Hop OFF -> back to the channel; with a plan still running (another path turned FH back on) -> left alone */
    reset(); g_setch_n = 0; g_chan_khz = 433000u; g_mode = MODE_DMR; g_hop_n_stub = 0; g_chan_retune = 1u;
    settings_service();
    CK(g_setch_n == 1 && g_setch_last == 433000u && g_setch_tune == 1, "★ FH off returns to the channel (n %u last %u)", g_setch_n, g_setch_last);
    CK(g_chan_retune == 0u, "the request is consumed");
    g_setch_n = 0; g_hop_n_stub = 6; g_chan_retune = 1u; settings_service();
    CK(g_setch_n == 0, "★ with a plan running the hop owns the tune");
    g_hop_n_stub = 0;

    /* the save waits for the device work it stores (radio_cfg saves the LIVE mode) */
    reset(); g_setap_host_ms = 100u; g_busy_stub = 0;
    menu_set(SET_MODE, 1u); settings_drain();
    g_setap_host_ms = 5000u; settings_drain();
    CK(g_saves == 0, "★ #351 saved BEFORE the mode change was performed (saves %u)", g_saves);
    settings_service(); settings_drain();
    CK(g_saves == 1, "★ ...and saved once it was (saves %u)", g_saves);
    /* the console thread's drain runs while the entry is in flight (its pending flag already cleared) */
    reset(); g_setap_host_ms = 100u; g_busy_stub = 0; g_mode = MODE_DMR;
    menu_set(SET_MODE, 1u); settings_drain();
    g_setap_host_ms = 5000u;
    g_hwmode_during = settings_drain;                 /* 5 s after the change, mid-entry */
    settings_service();
    g_hwmode_during = 0;
    CK(g_saves == 0, "★ #361 M11 the autosave wrote flash INSIDE the mode entry (saves %u)", g_saves);
    settings_drain();
    CK(g_saves == 1 && g_mode == MODE_ANALOG, "★ #361 M11 ...it saves once the entry has returned, the NEW mode (saves %u)", g_saves);
}


/* the Channels page and the Quick page's Channel row reach the one channel implementation (chan_select / chan_new / chan_del,
 * the same as the knob and `chan`), with the slot as the action's value; a refused select is counted, not OK; and an edit of
 * a channel field arms the store-on-change even though prefs no longer stores it (the channel does). */
static void t_chan_actions(void)
{
    reset(); g_chsel_n = g_chnew_n = g_chdel_n = 0; g_chsel_ret = 1;
    CK(menu_action_arg(ACT_CHAN_SELECT, 5u) == 1, "queued"); settings_drain();
    CK(g_chsel_n == 1u && g_chsel_last == 5 && g_setap_bad == 0u, "★ Channel select reached chan_select(5) (n %u, last %d)", g_chsel_n, g_chsel_last);
    g_chsel_ret = 0; menu_action_arg(ACT_CHAN_SELECT, 9u); settings_drain();
    CK(g_chsel_last == 9 && g_setap_bad == 1u, "★ a refused select counts as refused, not OK (bad %u)", g_setap_bad);
    g_chsel_ret = 1;
    menu_action(ACT_CHAN_NEW); menu_action(ACT_CHAN_DEL); settings_drain();
    CK(g_chnew_n == 1u && g_chdel_n == 1u && g_chdel_last == 7, "★ New / Delete reached chan_new / chan_del(the channel IN USE, 7)");
    g_chl_open_n = 0; menu_action(ACT_CHAN_LIST); settings_drain();
    CK(g_chl_open_n == 1u, "★ the Channel row opens the Channels list");
    reset(); g_setap_host_ms = 100u;
    CK(!settings_persistable(SET_COLOUR_CODE), "precondition: this harness's prefs does not store Cc");
    menu_set(SET_COLOUR_CODE, 4u); settings_drain();
    CK(g_setap_autosave == 1u, "★ a channel-field edit arms the store-on-change (the channel is written back by the save)");
}

/* the Hop Plan page: each row and action is handed to plan_menu_apply with its id and value (never handled here), a refusal
 * there counts as refused, and every drain pass gives the page its save */
static void t_plan_routing(void)
{
    static const uint8_t  rows[] = { SET_PLAN_SEL, SET_PLAN_BASE, SET_PLAN_STEP, SET_PLAN_COUNT, SET_PLAN_ON };
    static const uint32_t vals[] = { 2u,           433000u,       3u,            80u,            1u };   /* each in its row's range */
    for (unsigned k = 0; k < sizeof rows; k++) {
        reset(); g_pm_calls = 0; g_pm_ret = 1;
        CK(menu_set(rows[k], vals[k]), "precondition: row %u accepts %u", k, vals[k]); settings_drain();
        CK(g_pm_calls == 1u && g_pm_last_id == rows[k] && g_pm_last_v == vals[k] && g_setap_bad == 0u,
           "★ Hop Plan row %u reached plan_menu_apply(id %u, v 0x%x) (calls %u, bad %u)", k, g_pm_last_id, g_pm_last_v,
           g_pm_calls, g_setap_bad);
    }
    static const uint8_t acts[] = { ACT_PLAN_ADD, ACT_PLAN_DEL, ACT_PLAN_PUSH };
    for (unsigned k = 0; k < sizeof acts; k++) {
        reset(); g_pm_calls = 0; g_pm_ret = 1;
        menu_action(acts[k]); settings_drain();
        CK(g_pm_calls == 1u && g_pm_last_id == acts[k] && g_setap_bad == 0u, "★ Hop Plan action %u reached plan_menu_apply", k);
    }
    reset(); g_pm_ret = 0; menu_action(ACT_PLAN_ADD); settings_drain();
    CK(g_setap_bad == 1u, "★ a refused Hop Plan edit counts as refused, not OK (bad %u)", g_setap_bad);
    g_pm_ret = 1;
    reset(); g_pm_services = 0; settings_drain(); settings_drain();
    CK(g_pm_services == 2u, "★ every drain pass runs the Hop Plan's save (plan_menu_service), got %u", g_pm_services);
    reset(); g_setap_host_ms = 100u; menu_set(SET_PLAN_BASE, 440000u); settings_drain();
    CK(!settings_persistable(SET_PLAN_BASE), "★ a Hop Plan row is never a pref (the plan stores itself)");
    CK(g_setap_autosave == 0u, "★ a Hop Plan edit does not arm the prefs store-on-change (a wasted NAND write)");
}

int main(void)
{
    t_mode_freq();
    t_autosave();
    t_take_master_saved();
    t_pairing(); t_radio_check(); t_hop_view(); t_tools_views(); t_view_after_close(); t_sync_now(); t_auto_sync(); t_gps(); t_sql_live(); t_bt(); t_dual_shadow(); t_applies(); t_save(); t_unimpl_is_loud(); t_drain();
    t_volume_is_the_knobs();
    t_save_held_in_call();
    t_deferred_mic_gain();
    t_enh_sound();
    t_vocoder();
    t_echo_replies();
    t_ana_mic();
    t_tot();
    t_clear_rx();
    t_bandwidth(); t_subaudio(); t_txfreq(); t_keyfunc(); t_reset_wipe();
    
    t_chan_actions();
    t_plan_routing();
    if (fails) { printf("settingsapplyhost: %d FAILED\n", fails); return 1; }
    printf("settingsapplyhost: all checks passed\n");
    return 0;
}

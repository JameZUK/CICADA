/* settingsstorehost — host self-check of settings_store.inc.c: the persistence of the menu shadow, the boot replay, and the
 * one save chokepoint, over the real NAND store and its chip model. It also proves the units stored through it: the memory
 * channels (channels.inc.c), the per-channel hop plans (bandplan_chan.inc.c) and the roster (phonebook.inc.c).
 *
 * Why this exists: this unit decides what survives a power cut, and every one of its failure modes is silent on a radio: a
 * record picked wrongly loses settings, a replay of the wrong id re-pairs at every boot, an out-of-range stored value applies
 * a setting the control cannot show. None of that is visible by reading.
 *
 * The one seam is the NAND settings store's nvs_get / nvs_put / nvs_del — the firmware binds them to the chip (flash.inc.c);
 * this test binds the same three names to the real store (nvstore.h) over the chip model (nandsim.h). A save, a reboot (a
 * rescan of the chip), a power cut at a chip operation and a refused write are therefore the store's own behaviour.
 * nvstorehost proves the store itself at every operation; what is proven here is the settings units on top of it. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* ---- firmware globals this layer reads/writes, stubbed --------------------------------------- */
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
static uint8_t  g_fh_enabled = 1;   /* stub: the channel's Freq Hop (lives in rtc_hop, not included here; a channel field) */
static int  radio_cfg_save(void);
static void fh_set_enabled(uint8_t on){ g_fh_enabled = on ? 1u : 0u; radio_cfg_save(); }   /* stub: the one FH enable (rtc_hop) */
/* radio_cfg.inc.c's retired radio-wide FH switch: the stored fh_dis (the migration's input) and its one writer, the clear */
static uint8_t g_fh_legacy_off; static uint8_t g_host_fh_dis; static unsigned g_host_fh_clears; static int g_host_fh_store_ok = 1;
static int radio_cfg_store_fh(uint8_t en){ g_host_fh_clears++; if (g_host_fh_store_ok) g_host_fh_dis = en ? 0u : 1u; return g_host_fh_store_ok; }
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
/* the auto-advert setting. A real variable, not a constant stub: this test round-trips the value through prefs, so a stub
 * that ignored the write would make the persistence test pass while proving nothing. */
static uint8_t  g_bpw_auto_stub;
static void     bpw_set_auto(uint8_t on){ g_bpw_auto_stub = on ? 1u : 0u; }
static uint32_t bpw_get_auto(void){ return g_bpw_auto_stub; }
/* Screen Fx. ui.inc.c owns these on the radio; this harness exercises the settings stack (apply + read-back + persistence),
 * not the display, so the level is just a variable here — which is exactly what it is there too. */
enum { UI_FX_OFF = 0, UI_FX_LIVE = 1, UI_FX_FULL = 2 };
static uint8_t  g_ui_fx = UI_FX_LIVE;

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

static unsigned g_pair_auto, g_pair_join; static uint32_t g_pair_join_code;
static void pair_cmd_auto(void){ g_pair_auto++; }
static int  png_request(void){ return 1; }   /* stub: Radio Check lives in ping_wire.inc.c */
static int  tsw_request(uint16_t p){ (void)p; return 1; }   /* stub: Sync Now lives in timesync_wire.inc.c */
static void hopview_open(void){ }                          /* stub: Hop View lives in ui_tick.inc.c */
/* the Radio Check screen and its three requests (ui_tick.inc.c / echo_wire.inc.c / ping_wire.inc.c) — this test saves and
 * loads settings; what the requests do is settingsapplyhost's */
static void rc_open(void){ }
static uint8_t g_rc_mode;
static int  echo_request(uint8_t flags, uint8_t target){ (void)flags; (void)target; return 1; }
static void echo_stop(void){ }
static void png_stop(void){ }
static void chanlist_open(void){ }                         /* ui_tick.inc.c: the Channels view */
static int  bandplan_save(void){ return 1; }               /* settings_drain (driven here) reaches it: bandplan_store.inc.c */
static int  plan_menu_apply(uint8_t id, uint32_t v){ (void)id; (void)v; return 1; }   /* plan_menu.inc.c (planmenuhost) */
static void plan_menu_service(void){ }
static int  plan_menu_read(uint8_t id, uint32_t *out){ (void)id; (void)out; return 0; }
static void signal_open(void){ }
static void fmradio_open(void){ }   /* stub: ui_tick.inc.c */
static void pair_cmd_join(uint32_t c){ g_pair_join++; g_pair_join_code=c; }
/* the wizard's other two actions */
static unsigned g_pwiz_open, g_pair_cancel;
static void pairwiz_open(void){ g_pwiz_open++; }
static void pair_cmd_cancel(void){ g_pair_cancel++; }
static unsigned g_pair_invite; static void pair_cmd_invite(void){ g_pair_invite++; }   /* the wizard's Invite to my net */

#define UI_MSG_MAX 26
enum { UI_INFO = 0, UI_WARN };
static void ui_notify(int lvl, const char *s) { (void)lvl; (void)s; }

/* the other two stores settings_save_all must reach */
static unsigned g_rc_saves, g_rid_saves;
static int  g_host_rc_ok = 1;   /* the radio_cfg store's readback verdict */
static unsigned g_rc_live_saves;
static int  radio_cfg_save(void) { g_rc_live_saves++; return g_host_rc_ok; }   /* the provisioning (live key) save */
static int  radio_cfg_save_settings(void) { g_rc_saves++; return g_host_rc_ok; }   /* what settings_save_all reaches */
/* settings_apply's Reset/Wipe rows: the cfg wipe and the restart are not this test's subject (settingsapplyhost t_reset_wipe
 * is) — stubbed; prefs_wipe is the real one (settings_store.inc.c, below). */
static int  radio_cfg_wipe(void) { return 1; }
#define SETAP_REBOOT() ((void)0)
static int  rid_write_cfg(const char *n) { (void)n; g_rid_saves++; return 1; }

/* console output: prefs_show_line, and `chan get`, whose line t_chan_getset reads back (a ring the tests reset) */
static char g_hout[1024]; static unsigned g_hout_n;
static void hout_reset(void) { g_hout_n = 0; g_hout[0] = 0; }
static void putc_(char c) { if (g_hout_n + 1 < sizeof g_hout) { g_hout[g_hout_n++] = c; g_hout[g_hout_n] = 0; } }
static void puts_(const char *s) { while (*s) putc_(*s++); }
static void putdec(uint32_t v) { char b[11]; int n = 0; do { b[n++] = (char)('0' + v % 10u); v /= 10u; } while (v); while (n) putc_(b[--n]); }


/* the deferred-apply device call. Counting stubs so the tests can assert the invariant that matters: settings_drain() must
 * never reach the device, only settings_service() may. */
static uint8_t  g_vol_pct_stub = 80; static unsigned g_hw_vol_calls;
static void    hw_set_volume(uint8_t p){ g_vol_pct_stub = p; g_hw_vol_calls++; }
static uint8_t hw_get_volume(void){ return g_vol_pct_stub; }
static uint8_t  g_mic_gain_lvl = 3;                     /* engine stub (level 1..5) */
static uint8_t  g_ana_mic = 2u;
static uint32_t g_hw_tot_ms;
static uint8_t  g_rx_clear_stock;                       /* arm_table.inc.c stub: Clear RX */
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
static int      g_hop_mode;                             /* rtc_hop.inc.c stub: 1 = the plan is the hopset (bpc_select arms it) */
static uint8_t  g_bfh_ovr = 0xFFu;                      /* rtc_hop.inc.c stub: the bench override (BFH_OVR_NONE = none) */
static unsigned g_sa_live_calls;                        /* rf_subaudio_live stub: counts the live RCDT applies */
static void     rf_subaudio_live(void) { g_sa_live_calls++; }
static unsigned g_hw_mic_calls;
static void    hw_mic_gain_apply(uint8_t l){ if(l >= 1u && l <= 5u) g_mic_gain_lvl = l; g_hw_mic_calls++; }
static uint8_t  g_enh_sound;                            /* sct.inc.c stub: the Enhance Sound profile in force (0 Normal) */
static uint8_t  g_voc_opt;                             /* sct.inc.c stub: the Audio > Vocoder setting (0 Stock) */
static uint8_t  g_echo_replies = 1u;                   /* echo_wire.inc.c stub: Keys & PTT > Range Replies (stored 0 = On) */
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
static void tsw_auto_changed(void) {}   /* stub: timesync_wire.inc.c (the scheduler is not under test here) */
/* rf.inc.c's GPS power: the flag is a variable; the 0x1F re-send is the device call (counted). */
static uint8_t  g_gps_on = 1u; static unsigned g_hw_gps_calls; static uint8_t g_hw_gps_last = 0xFFu;
static void    rf_gps_power_apply(uint8_t on){ g_gps_on = on ? 1u : 0u; g_hw_gps_last = on; g_hw_gps_calls++; }
static void    rf_squelch_live(void){ }   /* rf.inc.c live squelch apply (settingsapplyhost counts it; nothing here reads it) */

#define SETTINGSHOST_REAL_CHANNELS 1    /* this test includes the real channels.inc.c (below), not the counting stubs */
/* ...and the real band-plan model: the plan store below validates every channel's plan with it, and the channel select's
 * band check is its bp_band_of (the stubs' copy stands down). Region 0, every MHz calibrated. */
#define SETTINGSHOST_REAL_PLAN 1
#include "variant.h"
static radio_variant_t g_host_var = { 0u, 1u, 0u, 0u, 0u, 1u };
#define BP_VARIANT() (&g_host_var)
#include "bandplan.inc.c"
#include "hopbands.h"
#include "settingshost_chan_stubs.h"   /* the radio seams */
#include "menu.inc.c"
/* radio_id.inc.c owns the name; permissive stub (see the note in settingsapplyhost.c) */
static char g_rid_name_stub[24] = "RADIO";
static void rid_get_name(char *out, unsigned max)
{ unsigned i=0; if(!max) return; while(g_rid_name_stub[i] && i+1<max){ out[i]=g_rid_name_stub[i]; i++; } out[i]=0; }
static int rid_set_name(const char *s)
{ if(!s) return 1; unsigned i=0; while(s[i] && i<23u){ g_rid_name_stub[i]=s[i]; i++; } g_rid_name_stub[i]=0; return 1; }

#include "settings.inc.c"
/* the menu's full-screen view mode, owned by menu_render.inc.c. This test compiles settings_apply without the renderer, and
 * the two About actions only set this — they touch no device, key nothing and write no flash, which is why they are safe to
 * stub away here. */
enum { MV_TREE = 0, MV_LOGO, MV_BOOTLOG, MV_FAULTLOG, MV_RADIOCHECK };   /* mirror menu_render.inc.c */
static uint8_t g_menu_view;
#define SETAP_RADIO_BUSY() (0)                       /* no call in these tests */
#define SETAP_MENU_OPEN() (1)                        /* the menu is up (settingsapplyhost proves the closed case) */

#include "settings_apply.inc.c"

#include "nvhost_seam.h"   /* the one seam (+ the CRC): the NAND settings store over the chip model — shared with radiocfghost */

/* The plan store — the radio's record + a plan per channel — over the same chip model (channels.inc.c, below, selects,
 * copies and drops through it) */
#include "chanrec.h"
static unsigned g_boot_notes; static void ui_boot_note(const char *w, const char *v, uint8_t fg) { (void)w; (void)v; (void)fg; g_boot_notes++; }
/* #179: the hop set changes under g_bus (re-entrant on the radio): a depth and a count of takes here, so a test can see
 * the span was taken — and closed (depth back to 0) — around a hop-set change */
typedef struct { int n; unsigned takes; } k_mutex;
static k_mutex g_bus;
static void k_mutex_lock(k_mutex *m)   { m->n++; m->takes++; }
static void k_mutex_unlock(k_mutex *m) { m->n--; }
#include "bandplan_chan.inc.c"

#include "settings_store.inc.c"

/* ── the memory channels: the real channels.inc.c, over the same NAND store ──────────────────────────────────────────────
 * The channels are 8 objects of the store (and the selected slot one more): nvstorehost owns the power-cut proof of the store
 * itself. What is proven here is the channel model on top of it: the migration keeps the operator's values, a select applies
 * every field through the menu's own apply and defers the device work, an edit is written back to the channel in use by the
 * one save (and on leaving it), a pairing's borrowed values are never written, and a reboot restores the channel over
 * radio_cfg's copy. */
#define MON_HOST_BUILD 1
static uint32_t mon_irq_save(void) { return 0u; }
static void     mon_irq_restore(uint32_t p) { (void)p; }
static int g_host_retune_refused, g_host_mode_refused;           /* pairing's refusals (pair_wire.inc.c) */
static int pair_retune_refused(uint32_t khz) { (void)khz; return g_host_retune_refused; }
static int pair_mode_change_refused(uint8_t m) { (void)m; return g_host_mode_refused; }
static uint8_t  g_rf_ready = 1u, g_tx_active;
static uint32_t g_pttp_khz; static uint8_t g_pttp_mode;
static int radio_rx_call_active(void) { return 0; }
static void cfg_in_pu(int port, int pin) { (void)port; (void)pin; }
static unsigned g_host_bl_act;                                   /* the knob wakes the screen (panel.inc.c bl_activity) */
static void bl_activity(void) { g_host_bl_act++; }
static int streq(const char *a, const char *b) { while (*a && *a == *b) { a++; b++; } return *a == *b; }
#include "monparse.h"
static uint32_t parse_dec(const char *s, uint32_t d) { return mp_parse_dec(s, d); }
/* chan_select's plan hand-over (plan_menu.inc.c; its own behaviour is planmenuhost t_leave): the plan slot each one runs
 * against, and in which order — the unsaved edit must be saved into the slot being left, before bpc_select replaces it */
static unsigned g_pml_n, g_pme_n, g_pm_seq; static int g_pml_slot = -1, g_pme_slot = -1; static unsigned g_pml_at, g_pme_at;
static void plan_menu_leave(void)   { g_pml_n++; g_pml_slot = g_bpc_slot; g_pml_at = ++g_pm_seq; }
static void plan_menu_entered(void) { g_pme_n++; g_pme_slot = g_bpc_slot; g_pme_at = ++g_pm_seq; }
#include "channels.inc.c"

static int fails;
#define CK(c, ...) do{ if(!(c)){ printf("  FAIL %s:%d ", __func__, __LINE__); \
                                 printf(__VA_ARGS__); printf("\n"); fails++; } }while(0)

static void radio_zero(void)
{ g_dmr_id=0; g_sql_lvl=0; g_tx_pl=g_pttp_pl=0; g_enc_on=g_pttp_enc=0; g_tone_on=0;
  g_bl_timeout_ms=0; g_dmr_cc=0; g_dmr_tg=0; g_dmr_grp=0; g_roger_mode=0; }
static void reset_all(void)
{ hnv_blank(); settings_init(); radio_zero(); settings_defer_clear(); g_rc_saves=g_rid_saves=0;
  g_nvs_refuse=0; g_pair_auto=g_pair_join=0; g_pair_join_code=0;
  g_prefs_saves=0; g_prefs_loaded=0; g_prefs_rejected=0; g_prefs_savefail=0; }

/* A value that is valid for a control but different from what is there now. Derived from the tree, never hardcoded —
 * positional/hardcoded expectations break whenever the tree changes. */
static int pick_other(uint8_t id, uint32_t cur, uint32_t *out)
{
    const menu_item *it = set_bounds(id);
    if (!it) return 0;
    if (it->type == MI_BOOL || it->type == MI_ENUM) {
        for (uint32_t v = 0; v < it->nopt; v++) if (v != cur) { *out = v; return 1; }
        return 0;
    }
    if (it->type == MI_U32) {
        if (mi_hi(it) != cur) { *out = mi_hi(it); return 1; }
        if (mi_lo(it) != cur) { *out = mi_lo(it); return 1; }
    }
    return 0;
}

/* ── 1. the store (one NAND object) ───────────────────────────────────────────────────────────────────────────────── */
static void t_store_pick(void)
{
    reset_all();
    prefs_cfg_t p;
    CK(!prefs_stored(&p), "an erased store holds no prefs");
    prefs_load();
    CK(g_prefs_loaded == 0, "an erased store must not report a load");
    g_sql_lvl = 3;
    CK(prefs_save() == 1 && prefs_stored(&p) && p.val[SET_SQUELCH] == 3u, "a save is stored");
    uint32_t pr0 = host_progs();
    CK(prefs_save() == 1 && host_progs() == pr0, "★ #423 S3 an UNCHANGED save writes nothing (no wear): %u programs", host_progs() - pr0);
    g_sql_lvl = 5;
    CK(prefs_save() == 1 && host_progs() == pr0 + 1u, "a changed save is one page program, got %u", host_progs() - pr0);
    hnv_reboot(); radio_zero(); settings_init();
    prefs_load();
    CK(g_prefs_loaded == 1 && g_sql_lvl == 5, "★ after a reboot the NEWEST save loads (got %u)", g_sql_lvl);
}

/* ── 2. the power-cut case: a save cut mid-program leaves the previous record (at the chip, through the real store) */
static void t_torn_write(void)
{
    reset_all();
    g_sql_lvl = 3; CK(prefs_save() == 1, "the good copy");
    g_sql_lvl = 6; g_sim_cut = 0;                      /* the power fails on the next chip operation: this save's program */
    CK(prefs_save() == 0 && g_prefs_savefail == 1, "★ a save cut mid-program is a FAILED save, never 'saved' (fails %u)", g_prefs_savefail);
    hnv_reboot(); radio_zero(); settings_init();
    prefs_load();
    CK(g_prefs_loaded == 1 && g_sql_lvl == 3, "★ after the cut + reboot the PREVIOUS save loads (got %u)", g_sql_lvl);
    g_sql_lvl = 6; CK(prefs_save() == 1, "...and the next save lands");
    hnv_reboot(); radio_zero(); settings_init(); prefs_load();
    CK(g_sql_lvl == 6, "...and survives a reboot (got %u)", g_sql_lvl);
    CK(!g_sim_dblprog, "★ no page was programmed twice (the torn one is skipped, never reprogrammed)");
}

/* ── 3. round trip through flash, derived from the tree ───────────────────────────────────────── */
static void t_roundtrip(void)
{
    reset_all();
    uint32_t want[SET__COUNT]; unsigned covered = 0;
    for (unsigned i = 1; i < SET__COUNT; i++) {
        want[i] = 0;
        if (!settings_persistable((uint8_t)i)) continue;
        uint32_t cur = 0, v;
        (void)settings_read_one((uint8_t)i, &cur);
        if (!pick_other((uint8_t)i, cur, &v)) continue;
        want[i] = v; covered++;
        set_cmd c = { SETQ_SET, (uint8_t)i, v };
        settings_apply_one(&c);                     /* put the radio in that state */
        settings_service();                         /* ...including any deferred device call:
                                                     * apply_one only records those, exactly as the
                                                     * 1 ms drain does. The real loop runs both. */
    }
    CK(covered >= 8, "the tree should give at least 8 persistable controls, got %u", covered);

    prefs_save();                                   /* seeds from the radio, then writes */
    radio_zero(); settings_init(); settings_defer_clear();   /* simulate a power cycle */
    prefs_load();
    CK(g_prefs_loaded == 1, "a valid bank must report a load");

    for (unsigned i = 1; i < SET__COUNT; i++) {
        if (!settings_persistable((uint8_t)i) || !want[i]) continue;
        uint32_t got = 0;
        CK(settings_read_one((uint8_t)i, &got), "id %u must be readable", i);
        CK(got == want[i], "★ id %u lost across the reboot: want %u got %u", i, want[i], got);
        CK(g_set.val[i] == want[i], "id %u shadow not restored", i);
    }
    /* the security shadow: encryption must come back on BOTH copies or PTT keys in the clear */
    /* unconditional: `if (g_enc_on) CK(...)` would skip itself whenever the round trip landed on Off — a check that could not
     * fail on exactly the run it mattered. The round trip moves both away from radio_zero()'s 0, so assert that. */
    CK(g_enc_on != 0u && g_tx_pl != 0u, "precondition: the round trip restored Encrypt and Tx Power to non-zero values");
    CK(g_pttp_enc == g_enc_on, "★ g_pttp_enc must track g_enc_on across a restore");
    CK(g_pttp_pl  == g_tx_pl,  "★ g_pttp_pl must track g_tx_pl across a restore");
}

/* GPS Off survives a reboot. The generic round trip skips a wanted 0 and GPS's non-default is 0, so it is asserted by hand:
 * the flag comes back at load (variable write) and the 0x1F re-send is staged for the service. */
static void t_gps_persists(void)
{
    reset_all(); g_gps_on = 1u; g_hw_gps_calls = 0;
    set_cmd c = { SETQ_SET, SET_GPS, 0u };
    settings_apply_one(&c); settings_service();
    CK(g_gps_on == 0u, "GPS Off applied");
    prefs_save();
    g_gps_on = 1u; settings_init(); settings_defer_clear(); g_hw_gps_calls = 0;   /* power cycle: boot default On */
    prefs_load();
    CK(g_gps_on == 0u, "★ GPS Off must come back at load (got %u)", g_gps_on);
    CK(g_hw_gps_calls == 0, "★ prefs_load performs variable writes only (boot never waits on a device)");
    settings_service();
    CK(g_hw_gps_calls == 1 && g_hw_gps_last == 0u, "★ the replay stages exactly one 0x1F re-send, Off (n=%u)", g_hw_gps_calls);
}

/* Bluetooth On survives a reboot (its non-default is 1, but assert it by hand like GPS: the want comes back at load as a
 * variable write — the module is powered later by bt_service, never by the load). */
static void t_bt_persists(void)
{
    reset_all(); g_bt_want = 0u;
    set_cmd c = { SETQ_SET, SET_BT, 1u };
    settings_apply_one(&c);
    CK(g_bt_want == 1u, "Bluetooth On applied");
    prefs_save();
    g_bt_want = 0u; settings_init(); settings_defer_clear();      /* power cycle: boot default Off */
    prefs_load();
    CK(g_bt_want == 1u, "★ Bluetooth On must come back at load (got %u)", g_bt_want);
    CK(settings_persistable(SET_BT), "★ #276 the Bluetooth setting persists");
}

/* ── 4. what must never be replayed ───────────────────────────────────────────────────────────────── */
static void t_no_replay_of_side_effects(void)
{
    reset_all();
    CK(settings_persistable(SET_CLEAR_RX), "★ #360 Clear RX persists (the retired SET_PAIR_CODE slot)");
    CK(!settings_persistable(SET_RADIO_NAME), "SET_RADIO_NAME is text — RID_CFG owns it");
    /* Time Sync has a driver (g_ts_on), so it is persistable. The point is that every id is classified deliberately. */
    CK(settings_persistable(SET_TIME_SYNC), "SET_TIME_SYNC is wired (#97) and must persist");
    CK(settings_persistable(SET_AUTO_SYNC), "★ #232 Auto Sync persists (an operator policy about unprompted TX)");
    CK(settings_persistable(SET_GPS), "★ #236 GPS power persists (an operator choice; replay stages the 0x1F re-send)");

    /* Fault injection: hand-craft a bank that does carry a pairing code, as a firmware with a wrong persistable table would
     * have written. Loading it must not join. */
    prefs_cfg_t c; memset(&c, 0, sizeof c);
    c.magic = PREFS_MAGIC; c.ver = PREFS_VER;
    /* the old pairing-code slot is SET_CLEAR_RX: a bank that carries a 6-digit code there (a firmware with a wrong
     * persistable table) must be refused as out of range — never a join, never a garbage Clear RX value. */
    g_rx_clear_stock = 0u;
    { unsigned rej0 = g_prefs_rejected;
    c.val[SET_CLEAR_RX] = 123456u;
    c.crc = prefs_crc(&c);
    hnv_inject(NVO_PREFS, PREFS_VER, &c, sizeof c);

    prefs_load();
    CK(g_pair_join == 0, "★★ prefs_load must NEVER join from a bank (got %u calls)", g_pair_join);
    CK(g_pair_auto == 0, "no pairing action from a load");
    CK(g_prefs_rejected > rej0 && g_rx_clear_stock == 0u, "★ #360 the 6-digit value in the Clear RX slot is refused, "
       "Clear RX stays Always relay (rejected +%u, stock=%u)", g_prefs_rejected - rej0, g_rx_clear_stock); }
    /* ...and a bank holding Stock (1) restores Stock */
    reset_all(); g_rx_clear_stock = 0u;
    memset(&c, 0, sizeof c); c.magic = PREFS_MAGIC; c.ver = PREFS_VER;
    c.val[SET_CLEAR_RX] = 1u; c.crc = prefs_crc(&c);
    hnv_inject(NVO_PREFS, PREFS_VER, &c, sizeof c);
    prefs_load();   /* applies each value directly (settings_apply_one) */
    CK(g_rx_clear_stock == 1u, "★ #360 a saved Stock restores Stock, got %u", g_rx_clear_stock);
}

/* ── 5. the stock load-time clamp: an out-of-range stored value is refused, not applied ─────────── */
static void t_range_clamp(void)
{
    reset_all();
    prefs_cfg_t c; memset(&c, 0, sizeof c);
    c.magic = PREFS_MAGIC; c.ver = PREFS_VER;
    const menu_item *it = set_bounds(SET_TX_POWER);
    CK(it && (it->type == MI_ENUM || it->type == MI_BOOL), "TX Power should be an enum");
    if (it) c.val[SET_TX_POWER] = it->nopt + 7u;    /* impossible for this control */
    c.crc = prefs_crc(&c);
    hnv_inject(NVO_PREFS, PREFS_VER, &c, sizeof c);

    g_tx_pl = 1; g_pttp_pl = 1;
    prefs_load();
    CK(g_tx_pl == 1, "★ an out-of-range stored value must be REFUSED, not applied (got %u)", g_tx_pl);
    CK(g_prefs_rejected > 0, "and it must be counted, not silently dropped");
}

/* ── One format: a bank written by an older firmware (v6..v9) is refused and counted — never half-read — and the radio keeps
 * its own state (no legacy readers); the S-Meter round-trips in the current format. ───────────────────────────────── */
static void t_old_versions_refused(void)
{
    static const uint32_t old[] = { 6u, 7u, 8u, 9u };
    for (unsigned i = 0; i < sizeof old / sizeof old[0]; i++) {
        reset_all();
        prefs_cfg_t c; memset(&c, 0, sizeof c);
        c.magic = PREFS_MAGIC; c.ver = old[i];
        c.val[SET_GPS] = 0u; c.val[SET_ROGER] = 3u;
        c.crc = prefs_crc(&c);                    /* a self-consistent bank — refused for its VERSION alone */
        hnv_inject(NVO_PREFS, c.ver, &c, sizeof c);   /* as the firmware of that version wrote it */
        g_gps_on = 1u; g_roger_mode = 0u;
        { prefs_cfg_t t; CK(!prefs_stored(&t), "★ #273 a v%u record is refused (one format, no legacy readers)", old[i]); }
        prefs_load();
        CK(g_gps_on == 1u && g_roger_mode == 0u, "★ #273 nothing from a refused v%u bank is applied", old[i]);
    }
    reset_all();
    prefs_cfg_t c; memset(&c, 0, sizeof c);
    c.magic = PREFS_MAGIC; c.ver = PREFS_VER; c.val[SET_SMETER] = UI_SMETER_SLOW; c.crc = prefs_crc(&c);
    hnv_inject(NVO_PREFS, PREFS_VER, &c, sizeof c);
    g_smeter_mode = UI_SMETER_STOCK; prefs_load();
    CK(g_smeter_mode == UI_SMETER_SLOW, "★ #273 a current bank restores the S-Meter (got %u)", g_smeter_mode);
}

/* ── 6. a wrong magic / version / CRC must degrade to defaults, never load garbage ────────────── */
static void t_reject_bad_headers(void)
{
    struct { const char *what; uint32_t magic, ver; int break_crc; } bad[] = {
        { "wrong magic",   0xDEADBEEFu, PREFS_VER, 0 },
        { "wrong version", PREFS_MAGIC, PREFS_VER + 1u, 0 },
        { "bad crc",       PREFS_MAGIC, PREFS_VER, 1 },
    };
    for (unsigned k = 0; k < sizeof bad / sizeof bad[0]; k++) {
        reset_all();
        prefs_cfg_t c; memset(&c, 0, sizeof c);
        c.magic = bad[k].magic; c.ver = bad[k].ver;
        c.val[SET_SQUELCH] = 2;
        c.crc = prefs_crc(&c);
        if (bad[k].break_crc) c.crc ^= 0xFFu;
        hnv_inject(NVO_PREFS, PREFS_VER, &c, sizeof c);   /* the store returns it: only the record's own check refuses */
        g_sql_lvl = 9;
        prefs_load();
        { prefs_cfg_t t; CK(!prefs_stored(&t), "%s must not be selectable", bad[k].what); }
        CK(g_sql_lvl == 9, "%s must leave the radio alone (got %u)", bad[k].what, g_sql_lvl);
        CK(g_prefs_loaded == 0, "%s must not report a load", bad[k].what);
    }
}

/* ── 7. the save chokepoint reaches all three stores ──────────────────────────────────────────────── */
static void t_save_all(void)
{
    reset_all(); g_rc_live_saves = 0;
    settings_save_all(0);
    CK(g_prefs_saves == 1, "settings_save_all must write the prefs store, got %u", g_prefs_saves);
    CK(g_rc_saves   == 1 && g_rc_live_saves == 0, "★ ...and RC_CFG with the key AS STORED (#361 M1), got settings %u live %u", g_rc_saves, g_rc_live_saves);
    reset_all(); g_rc_live_saves = 0;
    settings_save_all(1);
    CK(g_rc_live_saves == 1 && g_rc_saves == 0, "★ #361 M1 the provisioning save must write the LIVE key, got live %u settings %u", g_rc_live_saves, g_rc_saves);
    CK(g_rid_saves  == 1, "★★ ...and RID_CFG. Before 2026-09-06 ACT_SAVE called radio_cfg_save() "
                          "alone, so Radio ID / Talkgroup / Call Type were reported saved and LOST "
                          "at power-off. got %u", g_rid_saves);
    /* a save that does not read back is reported, not counted as saved */
    reset_all();
    CK(settings_save_all(0) == 1, "U7 control: a clean save reports success");
    g_sql_lvl = 7; g_nvs_refuse = 1;                 /* the store refuses this write (an un-armed radio, a failed program) */
    CK(prefs_save() == 0 && g_prefs_savefail == 1, "★ #337 U7 a REFUSED prefs write reported success (fails %u)", g_prefs_savefail);
    g_host_rc_ok = 0;
    CK(settings_save_all(0) == 0 && settings_save_all(1) == 0, "★ #337 U7 settings_save_all reported success with a failed radio_cfg store");
    g_host_rc_ok = 1;
}

/* ── 8. a save from a radio whose menu was never opened must not write zeroes ─────────────────── */
static void t_save_without_menu(void)
{
    reset_all();
    g_sql_lvl = 4; g_dmr_cc = 7; g_roger_mode = 3;   /* 3 = Both: a value a boolean could not hold; set from the console, menu never opened */
    /* deliberately do NOT call settings_sync_from_radio(): prefs_save must do it itself */
    prefs_save();
    radio_zero(); settings_init();
    prefs_load();
    CK(g_sql_lvl == 4, "★ `cfg save` with an unopened menu must persist the REAL squelch, got %u", g_sql_lvl);
    CK(g_dmr_cc  == 7, "★ ...and colour code, got %u", g_dmr_cc);
    CK(g_roger_mode == 3, "★ ...and roger — the FULL mode, not squashed to a bool, got %u", g_roger_mode);
}

/* ── 9. the backlight enum inverse must round-trip its four representable values ──────────────── */
static void t_backlight_inverse(void)
{
    for (uint32_t idx = 0; idx < 4; idx++)
        CK(setap_bl_idx(setap_bl_ms(idx)) == idx,
           "★ setap_bl_idx must invert setap_bl_ms for idx %u (ms=%u -> %u)",
           idx, setap_bl_ms(idx), setap_bl_idx(setap_bl_ms(idx)));
    /* a console-set value the enum cannot name maps to the nearest, never to "Always" */
    CK(setap_bl_idx(20000u) != 0u, "20 s must not read back as 'Always' (0 = never blank)");
}

/* ── 11. a wipe must leave NO record that loads, or the settings come straight back ───────────────────────────────────── */
static void t_wipe(void)
{
    reset_all();
    g_sql_lvl = 5; g_enc_on = 1; g_pttp_enc = 1;
    prefs_save();
    prefs_cfg_t t;
    CK(prefs_stored(&t), "stored before the wipe");
    CK(prefs_wipe() == 1, "a clean wipe reports success");
    CK(!prefs_stored(&t), "★ after a wipe no prefs record may load — `cfg wipe` was asked to destroy it");
    hnv_reboot(); radio_zero(); settings_init();
    prefs_load();
    CK(g_prefs_loaded == 0, "a wiped store must not report a load (also after a reboot: the deletion is stored)");
    CK(g_enc_on == 0, "★★ Encrypt must NOT come back after a wipe — `cfg wipe` erases the seed's key, so a "
                      "restored Encrypt=On is a handed-on radio claiming crypto it cannot do");
    CK(g_sql_lvl == 0, "squelch must not come back after a wipe");
    CK(prefs_wipe() == 1 && host_progs() == host_progs(), "wiping an empty store is no write and reports success");
    /* the wipe's verdict: a refused delete leaves the record loadable, and the wipe must say it failed */
    reset_all(); g_sql_lvl = 5; prefs_save();
    g_nvs_refuse = 1;
    CK(prefs_wipe() == 0 && prefs_stored(&t),
       "★ #337 U4-1 a wipe that left the record loadable reported success — `cfg wipe` says erased, the settings come back");
}

/* ── a save that lands before the service must persist the chosen value ───────────────────────────
 * The round-trip test cannot see this scenario: it services between apply and save, so the device already holds the new
 * value and read_one gets the right answer either way. The real system does not service in between: the queue is FIFO, so
 * the change and ACT_SAVE drain in the same pass and settings_service() runs earlier in the tick than settings_drain(). The
 * save therefore always lands while the deferral is still pending and the device still holds the old value. */
static void t_save_lands_before_service(void)
{
    reset_all();
    g_mic_gain_lvl = 3; g_hw_mic_calls = 0;     /* Mic Gain is deferred (the knob owns the volume) */

    set_cmd c = { SETQ_SET, SET_MIC_GAIN, 5u };
    settings_apply_one(&c);                 /* the drain DEFERS: device untouched */
    CK(g_hw_mic_calls == 0, "apply must defer, not call the device");
    CK(g_mic_gain_lvl == 3, "the device still holds the old value at this point");

    prefs_save();                           /* ...and the save lands right here, before any service */

    radio_zero(); settings_init(); settings_defer_clear(); g_mic_gain_lvl = 3;
    prefs_load();
    settings_service();
    CK(g_mic_gain_lvl == 5, "★★ a save landing before settings_service() must persist the CHOSEN "
                            "mic gain (5), not the device's stale one. got %u", g_mic_gain_lvl);
}

/* a private call forces AES; a Save (or the menu value) between its overs is the operator's choice, not that */
static void t_enc_save_in_call(void)
{
    reset_all(); g_enc_on = 0; g_pttp_enc = 0;
    g_host_call_owns = 1; g_host_call_save_enc = 0; g_enc_on = 1; g_pttp_enc = 1;   /* VOICE_START: AES forced, plain saved */
    uint32_t v = 9u;
    CK(settings_read_one(SET_ENCRYPT, &v) && v == 0u,
       "★ #337 D4-2 a Save during a private call reads the call's forced AES (%u), not the operator's plain", (unsigned)v);
    g_host_call_owns = 0; g_enc_on = 0; g_pttp_enc = 0;
}

/* a healthy radio's shadow seed rejects nothing: SET_VOLUME (no menu row) is not "out of range" */
static void t_sync_rowless_not_rejected(void)
{
    reset_all();
    g_dmr_id = 2300001u; g_dmr_tg = 1u;                          /* a provisioned radio (the host's zero ID / TG are not) */
    unsigned r0 = g_prefs_rejected;
    settings_sync_from_radio(); settings_sync_from_radio();
    CK(g_prefs_rejected == r0, "★ #361 M6 two shadow seeds on a healthy radio count %u out-of-range (want 0)", g_prefs_rejected - r0);
}


/* ── the memory channels ──────────────────────────────────────────────────────────────────────────────────────────────── */
static void chan_host_reset(void)
{
    hnv_blank();                                   /* the store (prefs, the slot and the channels alike) */
    g_chan_used = 0u; g_cs_scanned = 0; g_chan_idx = 0; g_chan_name[0] = 0;
    g_cs_writes = g_cs_putfail = g_cs_migrated = 0; g_chan_dirty = 0; g_chan_dirty_ms = 0; g_chan_held_noted = 0;
    g_host_retune_refused = g_host_mode_refused = 0; g_host_takeover = 0;
    g_setch_n = 0; g_setch_last = 0; g_hwmode_n = 0; g_hwmode_ret = 0; g_hop_n_stub = 0;
    g_pml_n = g_pme_n = g_pm_seq = g_pml_at = g_pme_at = 0u; g_pml_slot = g_pme_slot = -1;
}
/* the radio as radio_cfg / RID_CFG / prefs leave it at boot: the migration's input */
static void radio_as_loaded(uint32_t khz, uint8_t mode)
{
    g_chan_khz = g_cur_khz = khz; g_mode = mode;
    g_enc_on = g_pttp_enc = 1u; g_dmr_cc = g_pttp_cc = 3u; g_dmr_ts = 2u; g_dmr_tg = 1234u; g_dmr_grp = 1u;
    g_ana_wide = 0u; g_tx_pl = g_pttp_pl = 2u; g_ap_on = 0u;
}
/* main()'s order: chan_boot, (radio_cfg_load, rid_load,) prefs_load, chan_boot_apply */
static void boot_channels(void)
{
    hnv_reboot(); g_cs_scanned = 0; g_chan_used = 0u; g_chan_idx = 0;   /* a power cycle: the store re-scanned from the chip */
    settings_init(); settings_defer_clear();
    chan_boot(); prefs_load(); chan_boot_apply();
}
static void settle_slot(void) { g_setap_host_ms += 2100u; chan_tick_1ms(); }   /* 2.1 s of (host) clock: the debounce persists the slot */
static int rec(int slot, cs_rec *r) { memset(r, 0, sizeof *r); return chan_get(slot, r); }

static void t_chan_migrate(void)
{
    reset_all(); chan_host_reset(); radio_as_loaded(440000u, MODE_DMR);
    CK(settings_persistable(SET_COLOUR_CODE) && settings_persistable(SET_BANDWIDTH),
       "★ an EMPTY store: prefs still replays the channel fields (they are the migration's input)");
    boot_channels();
    CK(chan_count() == (unsigned)CH_NDEFAULTS && g_cs_migrated == 1u, "the defaults migrated (live %u, migrated %u)", chan_count(), g_cs_migrated);
    for (int i = 0; i < CH_NDEFAULTS; i++) {
        cs_rec r; CK(rec(i, &r), "slot %d stored", i);
        CK(r.rx_khz == CH_DEFAULTS[i].khz && r.tx_khz == r.rx_khz, "slot %d frequency (simplex)", i);
        CK(r.type == 0u && cs_cc_of(&r) == 3u && r.tg == 1234u && r.power == 2u
           && r.flags == (CS_F_TS2 | CS_F_GROUP | CS_F_ENC | CS_F_NARROW),
           "★ slot %d lost the operator's values: type %u cc %u tg %u pwr %u flags %02x", i, r.type, cs_cc_of(&r), r.tg, r.power, r.flags);
        CK(strncmp(r.name, CH_DEFAULTS[i].name, CS_NAME_LEN) == 0, "slot %d named", i);
    }
    CK(g_chan_idx == 7 && strcmp(chan_cur_name(), "UHF 440.000") == 0, "★ the channel on the radio's frequency is selected (%d %s)",
       g_chan_idx, chan_cur_name());
    CK(!settings_persistable(SET_COLOUR_CODE) && !settings_persistable(SET_TX_POWER) && !settings_persistable(SET_ENCRYPT)
       && !settings_persistable(SET_TALKGROUP) && !settings_persistable(SET_CALL_TYPE) && !settings_persistable(SET_DMR_TS)
       && !settings_persistable(SET_BANDWIDTH), "★ ONE store per field: once the channels hold them, prefs does not");
    CK(settings_persistable(SET_SQUELCH) && settings_persistable(SET_MIC_GAIN), "radio-wide settings stay in prefs");
    CK(!settings_persistable(SET_MODE) && !settings_persistable(SET_FREQ), "Mode / Frequency were never prefs");
    CK(g_dmr_cc == 3u && g_dmr_ts == 2u && g_enc_on == 1u && g_ana_wide == 0u && g_chan_khz == 440000u && g_mode == MODE_DMR,
       "the migration moves nothing: the radio already IS the channel");
    CK(g_setch_n == 1u && g_setch_last == 440000u && g_setch_tune == 1, "the boot tunes the channel (the tune chan_boot made)");
    boot_channels();
    CK(g_cs_migrated == 1u && chan_count() == (unsigned)CH_NDEFAULTS, "★ a second boot does not migrate again");

    /* a frequency that is none of the defaults becomes its own channel, named by it; an FM radio's channels are FM */
    reset_all(); chan_host_reset(); radio_as_loaded(438500u, MODE_ANALOG);
    boot_channels();
    cs_rec r;
    CK(chan_count() == (unsigned)(CH_NDEFAULTS + 1) && g_chan_idx == CH_NDEFAULTS && rec(CH_NDEFAULTS, &r)
       && r.rx_khz == 438500u && r.type == 1u && strncmp(r.name, "438.500", CS_NAME_LEN) == 0,
       "★ an off-list frequency is kept as slot %d (live %u, idx %d, %s)", CH_NDEFAULTS, chan_count(), g_chan_idx, r.name);
    settle_slot();
    CK(chan_state_stored() == CH_NDEFAULTS, "the selected slot persisted after the debounce");
    rec(7, &r); r.type = 0u; (void)chan_put(7, &r);      /* the FM radio's channels migrated as FM: make 440 a DMR channel */
    CK(chan_select(7), "select the DMR 440"); settings_service(); settle_slot();
    CK(chan_state_stored() == 7, "...and the DMR 440 is the stored selection");
}


/* #114: the channel a net's plan is filed on — chan_slot_for_net over the REAL store: the preferred channel when it is of
 * that net, else the lowest-numbered DMR channel of it, else the preferred one */
static void t_chan_slot_for_net(void)
{
    reset_all(); chan_host_reset(); radio_as_loaded(440000u, MODE_DMR); boot_channels();   /* the defaults, slot 7 = 440.000 */
    cs_rec r; const uint32_t n440_cc = (440000u << 4);
    CK(rec(7, &r) && r.rx_khz == 440000u, "setup: slot 7 is 440.000");
    const uint32_t n7 = n440_cc | cs_cc_of(&r);
    CK(chan_slot_for_net(n7, 0) == 7, "★ #114 the lowest channel of the net, when the one in use is not (%d)", chan_slot_for_net(n7, 0));
    rec(7, &r); (void)chan_put(12, &r);                                 /* a second 440.000 channel of the same Cc, slot 12 */
    CK(chan_slot_for_net(n7, 12) == 12, "★ #114 the channel in use, when it is of the net (%d)", chan_slot_for_net(n7, 12));
    CK(chan_slot_for_net(n7, 0) == 7, "#114 the LOWEST of two channels of the net (%d)", chan_slot_for_net(n7, 0));
    CK(chan_slot_for_net(n7 ^ 0x1u, 2) == 2, "#114 another Cc is another net: the channel in use (%d)", chan_slot_for_net(n7 ^ 0x1u, 2));
    rec(7, &r); r.type = 1u; (void)chan_put(7, &r); (void)chan_put(12, &r);   /* FM channels are not a DMR net's */
    CK(chan_slot_for_net(n7, 0) == 0, "★ #114 an FM channel of the frequency is not filed on (%d)", chan_slot_for_net(n7, 0));
}

static void t_chan_select(void)
{
    reset_all(); chan_host_reset(); radio_as_loaded(440000u, MODE_DMR); boot_channels();
    cs_rec r; rec(0, &r); r.type = 1u; cs_set_cc(&r, 5u); r.power = 1u; r.flags = CS_F_NARROW; (void)chan_put(0, &r);   /* VHF 145.500: FM narrow */
    uint32_t next0 = g_cs_writes; g_hwmode_n = 0; g_setch_n = 0; settings_defer_clear();
    CK(chan_select(0) == 1 && g_chan_idx == 0 && strcmp(chan_cur_name(), "VHF 145.500") == 0, "selected");
    CK(g_dmr_cc == 5u && g_tx_pl == 1u && g_enc_on == 0u && g_dmr_ts == 1u && g_dmr_grp == 0u,
       "★ the variable fields apply AT ONCE, through the menu's apply (cc %u pwr %u enc %u ts %u grp %u)", g_dmr_cc, g_tx_pl, g_enc_on, g_dmr_ts, g_dmr_grp);
    CK(g_ana_wide == 0u && !settings_pending(SET_BANDWIDTH, &(uint32_t){0}), "★ entering FM: Narrow is set for the entry, no extra re-entry");
    uint32_t v = 9;
    CK(settings_pending(SET_MODE, &v) && v == 1u && g_chan_khz == 145500u && g_hwmode_n == 0u,
       "★ the mode change is DEFERRED to the settings service (the device work needs the bus)");
    settings_service();
    CK(g_hwmode_n == 1u && g_hwmode_last == MODE_ANALOG && g_cur_khz == 145500u && g_setch_n == 0u,
       "★ ONE analog entry, on the new channel (modes %u, cur %u, retunes %u)", g_hwmode_n, g_cur_khz, g_setch_n);
    CK(chan_select(7) == 1, "back to the DMR 440");
    CK(settings_pending(SET_MODE, &v) && v == 0u && settings_pending(SET_FREQ, &v) && v == 440000u, "into DMR: the mode, then the retune");
    settings_service();
    CK(g_mode == MODE_DMR && g_setch_last == 440000u && g_dmr_cc == 3u && g_enc_on == 1u && g_dmr_ts == 2u, "DMR 440 restored");
    CK(g_cs_writes == next0, "★ selecting writes nothing when nothing changed (entries %u -> %u)", next0, g_cs_writes);
    /* same mode, another frequency: only the retune is deferred */
    g_setch_n = 0; CK(chan_select(8) == 1 && settings_pending(SET_FREQ, &v) && v == 446000u && !settings_pending(SET_MODE, &v), "DMR->DMR");
    settings_service(); CK(g_setch_n == 1u && g_setch_last == 446000u, "the one retune");
    /* the knob: detents become selects of the next LIVE slot, wrapping */
    chan_request_step(+1); chan_request_step(+1); chan_service(); settings_service();
    CK(g_chan_idx == 10, "★ two detents from slot 8 land on slot 10 (got %d)", g_chan_idx);
    chan_request_step(+1); chan_service(); CK(g_chan_idx == 0, "★ the knob wraps to the first live slot (got %d)", g_chan_idx);
    chan_request_step(-1); chan_service(); CK(g_chan_idx == 10, "...and back (got %d)", g_chan_idx);
}

/* The knob is the stock decode: one step per PC8 edge. A simulated half-step encoder (2 transitions a detent, as measured: 16
 * transitions over ~7 detents) drives the ISR's own decision (chan_enc_isr_body) with the EXTI pending word + the IDR each
 * edge would give. Every click must be one step, both ways, through PC9 chatter and PC8 bounce. */
static uint32_t knob_pins;                         /* bit0 = PC8, bit1 = PC9 (the IDR's bits 8/9 >> 8) */
static void knob_pin(unsigned pin, unsigned lvl)   /* move one pin; raise its EXTI pending bit as the hardware would */
{
    if ((((knob_pins >> pin) & 1u)) == lvl) return;
    knob_pins = (knob_pins & ~(1u << pin)) | (lvl << pin);
    chan_enc_isr_body(1u << (8u + pin), knob_pins << 8);
}
static void knob_click(int dir, int pc9_chatter, int pc8_bounce)   /* one detent: rest 00 <-> 11 (half-step) */
{
    unsigned to = (knob_pins & 1u) ? 0u : 1u;                       /* both pins end at this level */
    unsigned first = dir > 0 ? 0u : 1u, second = 1u - first;        /* +1: PC8 leads (00 -> 01 -> 11); -1: PC9 leads */
    if (pc8_bounce && first == 0u) { knob_pin(0, to); knob_pin(0, 1u - to); }   /* contact bounce on the leading PC8 edge */
    knob_pin(first, to);
    if (pc9_chatter) { knob_pin(1, 1u - ((knob_pins >> 1) & 1u)); knob_pin(1, 1u - ((knob_pins >> 1) & 1u)); }
    knob_pin(second, to);
    if (pc9_chatter) { knob_pin(1, 1u - to); knob_pin(1, to); }     /* chatter AT the detent, after the click */
}
/* The knob's route (menuknob.h): with the menu open a detent is the menu's — it never changes the channel — and with it
 * closed it is the channel's. Mutant-proven: CHAN_FAULT_KNOB_IGNORES_MENU. */
static void t_chan_knob_menu(void)
{
    knob_pins = 0u; g_chan_pending = 0; g_enc_up = g_enc_dn = 0u; g_menu_knob_up = g_menu_knob_dn = 0u;
    g_menu_knob_on = 1u;
    for (int i = 0; i < 3; i++) knob_click(+1, 0, 0);
    knob_click(-1, 0, 0);
    CK(g_chan_pending == 0 && g_menu_knob_up == 3u && g_menu_knob_dn == 1u,
       "★ menu open: 3 up + 1 down go to the MENU, not the channel (pending %d, menu up %u down %u)", g_chan_pending, g_menu_knob_up, g_menu_knob_dn);
    g_menu_knob_on = 0u;
    knob_click(+1, 0, 0);
    CK(g_chan_pending == 1 && g_menu_knob_up == 3u, "★ menu closed: the knob steps the channel again (pending %d)", g_chan_pending);
    g_chan_pending = 0; g_enc_up = g_enc_dn = 0u; g_menu_knob_up = g_menu_knob_dn = 0u;
}

static void t_chan_knob(void)
{
    knob_pins = 0u; g_chan_pending = 0; g_enc_up = g_enc_dn = g_enc_isr = 0u; g_host_bl_act = 0u;
    for (int i = 0; i < 5; i++) knob_click(+1, 0, 0);
    CK(g_chan_pending == 5 && g_enc_up == 5u && g_enc_dn == 0u, "★ 5 clicks CW = 5 steps up (pending %d, up %u, down %u)", g_chan_pending, g_enc_up, g_enc_dn);
    CK(g_host_bl_act >= 5u, "★ turning the knob wakes the screen (%u)", g_host_bl_act);
    g_chan_pending = 0; g_enc_up = g_enc_dn = 0u;
    for (int i = 0; i < 3; i++) knob_click(-1, 0, 0);
    CK(g_chan_pending == -3 && g_enc_dn == 3u && g_enc_up == 0u, "★ 3 clicks CCW = 3 steps down (pending %d, up %u, down %u)", g_chan_pending, g_enc_up, g_enc_dn);
    g_chan_pending = 0; g_enc_up = g_enc_dn = 0u;
    for (int i = 0; i < 4; i++) knob_click(+1, 1, 0);
    CK(g_chan_pending == 4, "★ PC9 chatter is ignored: 4 clicks = 4 steps (pending %d)", g_chan_pending);
    g_chan_pending = 0; g_enc_up = g_enc_dn = 0u;
    for (int i = 0; i < 4; i++) knob_click(+1, 0, 1);
    CK(g_chan_pending == 4, "★ PC8 bounce nets out: 4 clicks = 4 steps (pending %d, up %u, down %u)", g_chan_pending, g_enc_up, g_enc_dn);
    /* end to end: the knob's steps are the UP/DOWN keys' — chan_service applies them on the console thread */
    reset_all(); chan_host_reset(); radio_as_loaded(440000u, MODE_DMR); boot_channels(); settle_slot();
    CK(chan_select(8) == 1, "on slot 8"); settings_service();
    g_chan_pending = 0; knob_pins = 0u;
    knob_click(+1, 0, 0); chan_service(); settings_service();
    CK(g_chan_idx == 9, "★ one click from slot 8 = the next live slot, 9 (got %d)", g_chan_idx);
    knob_click(-1, 0, 0); chan_service(); settings_service();
    CK(g_chan_idx == 8, "★ one click back = slot 8 (got %d)", g_chan_idx);
}

static void t_chan_edit_writeback(void)
{
    reset_all(); chan_host_reset(); radio_as_loaded(440000u, MODE_DMR); boot_channels(); settle_slot();
    uint32_t n0 = g_cs_writes; cs_rec r;
    menu_set(SET_COLOUR_CODE, 9u); menu_set(SET_FREQ, 446500u); settings_drain(); settings_service();   /* the operator's path */
    CK(settings_save_all(0) == 1, "the one save");
    CK(rec(7, &r) && cs_cc_of(&r) == 9u && r.rx_khz == 446500u && g_cs_writes == n0 + 1u,
       "★ the edit changed THE CHANNEL IN USE (cc %u rx %u, entries %u -> %u)", cs_cc_of(&r), r.rx_khz, n0, g_cs_writes);
    CK(strncmp(r.name, "UHF 440.000", CS_NAME_LEN) == 0, "its name is kept");
    CK(rec(8, &r) && cs_cc_of(&r) == 3u, "no other channel changed");
    CK(settings_save_all(0) == 1 && g_cs_writes == n0 + 1u, "★ an unchanged channel is not rewritten by the next save");
    /* power cycle: radio_cfg still says Cc 3 / 440.000; the channel must win */
    radio_as_loaded(440000u, MODE_DMR); boot_channels();
    CK(g_chan_idx == 7 && g_dmr_cc == 9u && g_chan_khz == 446500u && g_cur_khz == 446500u && g_setch_last == 446500u,
       "★ the reboot restores the channel over radio_cfg's copy (idx %d cc %u khz %u)", g_chan_idx, g_dmr_cc, g_chan_khz);
}

/* The channel's sub-audio: prefs never holds it (no id past PREFS_N_IDS is persistable — checked before the store is live,
 * the one window where set_is_chan_field alone would still say "persist"), an operator edit is stored in the channel in use,
 * selecting a channel applies its own tones, and a reboot restores them. */
static void t_chan_subaudio(void)
{
    reset_all(); chan_host_reset();
    CK(!chan_store_live(), "precondition: no channel store yet (the pre-migration window)");
    for (unsigned i = PREFS_N_IDS; i < SET__COUNT; i++)
        CK(!settings_persistable((uint8_t)i), "★★ id %u is past the prefs bank: never persistable, even before migration", i);
    radio_as_loaded(440000u, MODE_DMR); boot_channels(); settle_slot();
    cs_rec r;
    menu_set(SET_TX_TONE, SA_CTC0 + 13u); menu_set(SET_RX_TONE, SA_DCSN0 + 023u); menu_set(SET_SQ_MODE, 1u);
    settings_drain(); settings_service();
    CK(settings_save_all(0) == 1 && rec(7, &r) && r.tx_tone == SA_CTC0 + 13u && r.rx_tone == SA_DCSN0 + 023u && (r.flags & CS_F_SQTONE),
       "★ the operator's TCDT / RCDT / Squelch mode are stored in the channel in use (tx %u rx %u flags %02x)", r.tx_tone, r.rx_tone, r.flags);
    CK(rec(8, &r) && r.tx_tone == SA_OFF && r.rx_tone == SA_OFF && !(r.flags & CS_F_SQTONE), "no other channel changed");
    CK(chan_select(8) == 1 && g_sa_tx == SA_OFF && g_sa_rx == SA_OFF && g_sa_sq_tone == 0u,
       "★ another channel brings its own sub-audio (none): tx %u rx %u sq %u", g_sa_tx, g_sa_rx, g_sa_sq_tone);
    CK(chan_select(7) == 1 && g_sa_tx == SA_CTC0 + 13u && g_sa_rx == SA_DCSN0 + 023u && g_sa_sq_tone == 1u, "★ ...and back to slot 7's");
    g_sa_tx = g_sa_rx = SA_OFF; g_sa_sq_tone = 0u;
    radio_as_loaded(440000u, MODE_DMR); boot_channels();
    CK(g_sa_tx == SA_CTC0 + 13u && g_sa_rx == SA_DCSN0 + 023u && g_sa_sq_tone == 1u,
       "★ a reboot restores the channel's sub-audio (tx %u rx %u sq %u)", g_sa_tx, g_sa_rx, g_sa_sq_tone);
}

/* the FM Tx Freq split: stored absolute in tx_khz, applied as the offset, carried by a receive edit */
static void t_chan_txfreq(void)
{
    reset_all(); chan_host_reset(); radio_as_loaded(440000u, MODE_DMR); boot_channels(); settle_slot();
    cs_rec r;
    CK(rec(7, &r) && r.tx_khz == r.rx_khz && g_chan_txoff_khz == 0, "precondition: the migrated channel is simplex (tx %u rx %u)", r.tx_khz, r.rx_khz);
    menu_set(SET_TX_FREQ, 445000u); settings_drain();
    CK(settings_save_all(0) == 1 && rec(7, &r) && r.rx_khz == 440000u && r.tx_khz == 445000u,
       "★ the operator's Tx Freq is stored in the channel in use (rx %u tx %u)", r.rx_khz, r.tx_khz);
    CK(rec(8, &r) && r.tx_khz == r.rx_khz, "no other channel changed");
    menu_set(SET_FREQ, 441000u); settings_drain(); settings_service();
    CK(settings_save_all(0) == 1 && rec(7, &r) && r.rx_khz == 441000u && r.tx_khz == 446000u,
       "★★ a Frequency edit carries the split (stock: the offset is stored) — rx %u tx %u", r.rx_khz, r.tx_khz);
    CK(chan_select(8) == 1 && g_chan_txoff_khz == 0, "★ another channel brings its own TX (simplex): off %d", (int)g_chan_txoff_khz);
    CK(chan_select(7) == 1 && g_chan_txoff_khz == 5000 && cs_tx_of(g_chan_khz, g_chan_khz, g_chan_txoff_khz) == 446000u,
       "★ ...and back to slot 7's split (off %d)", (int)g_chan_txoff_khz);
    g_chan_txoff_khz = 0;
    radio_as_loaded(441000u, MODE_DMR); boot_channels();
    CK(g_chan_txoff_khz == 5000, "★ a reboot restores the channel's split (off %d)", (int)g_chan_txoff_khz);
    { uint32_t v = 0; CK(settings_read_one(SET_TX_FREQ, &v) && v == 446000u, "★ the Tx Freq row reads RX + the offset, got %u", v); }
    CK(!settings_persistable(SET_TX_FREQ), "★ Tx Freq is never a prefs value (the channel holds it)");
}

/* The channel's Burst FH (Chan Set > Burst FH, `chan burst`): stored in the channel in use's CS_F_BFH bits and nowhere else,
 * applied at once, brought by every channel select and every boot; a record that predates the field reads Off; the bench
 * override (`hop burst`, g_bfh_ovr) is never read back into a channel; never a prefs value; each option's label names its
 * interval.
 * `chan get` / `chan set`: one key=value line, decimal, the menu's own values — what `get` prints is what `set` takes, and
 * `set` is the menu's setter (menu_set: its bounds, its refusals). Mutants CHAN_FAULT_SET_IGNORES_VALUE / CHAN_FAULT_GET_TS_IS_CALL. */
static unsigned getset_tokens(char *line, char *tok[], unsigned max)   /* "chan N k=v ... name=..." -> the k=v tokens before name= */
{
    unsigned n = 0; char *p = line;
    while (*p && *p != ' ') p++;                                     /* "chan" */
    while (*p == ' ') p++;
    while (*p && *p != ' ') p++;                                     /* N */
    while (*p) {
        while (*p == ' ') *p++ = 0;
        if (!*p || !strncmp(p, "name=", 5)) break;
        if (n < max) tok[n++] = p;
        while (*p && *p != ' ') p++;
    }
    return n;
}
/* the one save persists the selected slot: `chan <n>` + `cfg save` + reboot = <n>.
 * The knob's debounce runs on the clock, not on how often the idle loop calls it: no number of passes inside 2 s saves the
 * slot, 2 s of clock does, and a held save is counted once */
static void t_chan_debounce_ms(void)
{
    reset_all(); chan_host_reset();
    radio_as_loaded(440000u, MODE_DMR); boot_channels(); settle_slot();
    CK(chan_state_stored() == 7, "control: the boot selection (7) is stored");
    CK(chan_select(4), "select slot 4"); settings_service();
    for (int i = 0; i < 5000; i++) chan_tick_1ms();            /* a busy idle loop: many passes, no time passing */
    CK(chan_state_stored() == 7, "★ 5000 ticks inside the same ms do NOT persist the selection (got %d)", chan_state_stored());
    g_setap_host_ms += 1999u; chan_tick_1ms();
    CK(chan_state_stored() == 7, "1.999 s after the change: not yet (got %d)", chan_state_stored());
    g_setap_host_ms += 1u; chan_tick_1ms();
    CK(chan_state_stored() == 4 && g_chan_dirty == 0, "★ exactly 2 s after the change: stored (got %d, dirty %d)", chan_state_stored(), g_chan_dirty);
    CK(chan_select(5), "select slot 5"); settings_service();
    g_tx_active = 1; const uint32_t h0 = g_chan_save_held;
    g_setap_host_ms += 3000u; for (int i = 0; i < 50; i++) chan_tick_1ms();
    CK(chan_state_stored() == 4 && g_chan_save_held == h0 + 1u, "mid-call the settled save is held, counted ONCE (held +%u)", g_chan_save_held - h0);
    g_tx_active = 0; chan_tick_1ms();
    CK(chan_state_stored() == 5 && g_chan_dirty == 0, "after the call it is stored (got %d)", chan_state_stored());
}

static void t_chan_save_slot(void)
{
    reset_all(); chan_host_reset();
    radio_as_loaded(440000u, MODE_DMR); boot_channels(); settle_slot();
    CK(chan_state_stored() == 7, "control: the boot selection (7) is stored, got %d", chan_state_stored());
    CK(chan_select(3), "select slot 3"); settings_service();
    CK(chan_state_stored() == 7, "control: before the save the debounce has not stored slot 3 (got %d)", chan_state_stored());
    CK(settings_save_all(0) == 1 && chan_state_stored() == 3 && g_chan_dirty == 0,
       "★ the one save stores the selected slot now (stored %d, dirty %d)", chan_state_stored(), g_chan_dirty);
    const unsigned n0 = g_cs_writes;
    CK(settings_save_all(0) == 1 && chan_state_stored() == 3 && g_cs_writes == n0, "a second save with nothing changed is clean");
}

static void t_chan_getset(void)
{
    reset_all(); chan_host_reset();
    radio_as_loaded(440000u, MODE_DMR); boot_channels(); settle_slot();
    { char *a[] = { "chan", "8" }; cmd_chan(2, a); settings_drain(); }   /* the screen's number: slot 7 */
    char *s1[] = { "chan", "set", "rx=440000", "tx=440000", "type=0", "pwr=2", "cc=5", "ts=1", "call=0", "tg=1234", "enc=1", "bw=0",
                   "sq=0", "ttone=0", "rtone=0", "burst=1" };
    hout_reset(); cmd_chan(16, s1); settings_drain();
    CK(strstr(g_hout, "chan set: OK") != 0, "★ `chan set` takes every key (got [%s])", g_hout);
    CK(settings_save_all(0) == 1 && chan_writeback(1) == 1, "the save writes the channel back");
    hout_reset(); { char *a[] = { "chan", "get", "8" }; cmd_chan(3, a); }
    CK(strcmp(g_hout, "chan 8 rx=440000 tx=440000 type=0 pwr=2 cc=5 ts=1 call=0 tg=1234 enc=1 bw=0 sq=0 ttone=0 rtone=0 burst=1 "
                      "fh=1 name=UHF 440.000\n") == 0, "★★ `chan get` prints the stored record as the keys `set` took: [%s]", g_hout);
    /* an FM channel with a split, narrow, tones: get -> set onto another slot -> get prints the same keys */
    { char *a[] = { "chan", "9" }; cmd_chan(2, a); settings_drain(); }   /* slot 8 */
    char *s2[] = { "chan", "set", "rx=145500", "tx=145100", "type=1", "pwr=0", "cc=1", "ts=0", "call=1", "tg=9", "enc=0", "bw=1",
                   "sq=1", "ttone=12", "rtone=13", "burst=0" };
    hout_reset(); cmd_chan(16, s2); settings_drain();
    CK(strstr(g_hout, "chan set: OK") != 0 && settings_save_all(0) == 1 && chan_writeback(1) == 1, "the FM channel is set and saved [%s]", g_hout);
    char l8[512]; hout_reset(); { char *a[] = { "chan", "get", "9" }; cmd_chan(3, a); } strcpy(l8, g_hout);
    char *t8[20]; const unsigned n8 = getset_tokens(l8, t8, 20);
    /* every pair of keys holds DIFFERENT values somewhere in these two vectors (slot 7: ts=1 call=0; slot 8: ts=0 call=1), so a
     * get or set that swaps two keys cannot pass by coincidence (R-C5: the easy case passes anything) */
    CK(n8 == CHK_N && strcmp(t8[1], "tx=145100") == 0 && strcmp(t8[5], "ts=0") == 0 && strcmp(t8[6], "call=1") == 0
       && strcmp(t8[9], "bw=1") == 0 && strcmp(t8[11], "ttone=12") == 0 && strcmp(t8[12], "rtone=13") == 0,
       "★ slot 8 reads back as set (%u keys, %s %s %s)", n8, n8 > 1 ? t8[1] : "-", n8 > 9 ? t8[9] : "-", n8 > 11 ? t8[11] : "-");
    { char *a[] = { "chan", "10" }; cmd_chan(2, a); settings_drain(); }   /* slot 9 */
    char *s3[2 + 20] = { "chan", "set" }; for (unsigned i = 0; i < n8; i++) s3[2 + i] = t8[i];
    hout_reset(); cmd_chan((int)(2 + n8), s3); settings_drain();
    CK(strstr(g_hout, "chan set: OK") != 0 && settings_save_all(0) == 1 && chan_writeback(1) == 1, "slot 8's line is accepted on slot 9 [%s]", g_hout);
    char l9[512]; hout_reset(); { char *a[] = { "chan", "get", "10" }; cmd_chan(3, a); } strcpy(l9, g_hout);
    char *t9[20]; const unsigned n9 = getset_tokens(l9, t9, 20);
    unsigned same = (n9 == n8); for (unsigned i = 0; same && i < n9; i++) same = strcmp(t8[i], t9[i]) == 0;
    CK(same, "★★ ROUND TRIP: slot 9 (set from slot 8's get line) gets back the same keys");
    /* refusals: out of the menu's bounds, an unknown key, not a number — the first one stops it, named, and nothing changes */
    cs_rec before, after; CK(rec(9, &before), "slot 9 stored");
    char *r1[] = { "chan", "set", "cc=16" };  hout_reset(); cmd_chan(3, r1); settings_drain();
    CK(strstr(g_hout, "REFUSED cc=16") != 0, "★ cc=16 is outside the menu's range and refused by name [%s]", g_hout);
    char *r2[] = { "chan", "set", "zz=1" };   hout_reset(); cmd_chan(3, r2);
    CK(strstr(g_hout, "REFUSED zz=1") != 0, "★ an unknown key is refused [%s]", g_hout);
    char *r3[] = { "chan", "set", "cc=x" };   hout_reset(); cmd_chan(3, r3);
    CK(strstr(g_hout, "REFUSED cc=x") != 0, "★ a value that is not a number is refused [%s]", g_hout);
    char *r4[] = { "chan", "set", "tgx=5" };  hout_reset(); cmd_chan(3, r4);
    CK(strstr(g_hout, "REFUSED tgx=5") != 0, "★ a key that only STARTS with a real key is refused [%s]", g_hout);
    CK(settings_save_all(0) == 1 && rec(9, &after) && memcmp(&before, &after, sizeof before) == 0, "★ a refused `chan set` changed nothing");
    /* a simplex record with tx 0 (an older record) reads as its effective TX, so its line is one `set` takes */
    { cs_rec z; CK(rec(10, &z), "slot 10 exists"); z.tx_khz = 0u; CK(chan_put(10, &z), "store a tx-0 record");
      hout_reset(); { char *a[] = { "chan", "get", "11" }; cmd_chan(3, a); }   /* slot 10 */
      char want[32]; snprintf(want, sizeof want, " tx=%u ", (unsigned)z.rx_khz);
      CK(strstr(g_hout, want) != 0, "★ a tx-0 record prints tx = its rx (%s): [%s]", want, g_hout); }
    hout_reset(); { char *a[] = { "chan", "get", "61" }; cmd_chan(3, a); }   /* slot 60 */
    CK(strstr(g_hout, "no such channel") != 0, "`chan get` of an empty slot says so [%s]", g_hout);
}

/* Hop Conceal: a radio-wide prefs setting, default Off; a value write, live at once; a reboot restores it; the bench override
 * (`hop burst conceal on|off`, g_bfh_conceal_ovr) is never read into the shadow or saved. The non-default value (On) is the
 * one carried through the save and the reboot. */
static void t_bfh_conceal(void)
{
    reset_all(); g_bfh_conceal = 0u; g_bfh_conceal_ovr = BFH_OVR_NONE;
    CK(SET_BFH_CONCEAL < PREFS_N_IDS && settings_persistable(SET_BFH_CONCEAL), "★ #473 Hop Conceal is a stored prefs id");
    { uint32_t v = 9u; CK(settings_read_one(SET_BFH_CONCEAL, &v) && v == 0u, "★ the default reads Off (0), got %u", v); }
    CK(menu_set(SET_BFH_CONCEAL, 1u) == 1, "the row takes On");
    settings_drain();
    CK(g_bfh_conceal == 1u, "★ On is live at once (the engine reads g_bfh_conceal), got %u", g_bfh_conceal);
    CK(prefs_save() == 1, "saved");
    g_bfh_conceal = 0u; hnv_reboot(); radio_zero(); settings_init(); prefs_load();
    CK(g_bfh_conceal == 1u, "★★ On survives a reboot, got %u", g_bfh_conceal);
    g_bfh_conceal_ovr = 0u;                                   /* a bench run: `hop burst conceal off` over the operator's On */
    CK(bfh_conceal_of(g_bfh_conceal, g_bfh_conceal_ovr) == 0u, "the override is what the engine runs");
    { uint32_t v = 9u; CK(settings_read_one(SET_BFH_CONCEAL, &v) && v == 1u, "★★ the row reads the SETTING under an override, got %u", v); }
    CK(prefs_save() == 1, "saved under the override");
    g_bfh_conceal_ovr = BFH_OVR_NONE; g_bfh_conceal = 0u; hnv_reboot(); radio_zero(); settings_init(); prefs_load();
    CK(g_bfh_conceal == 1u, "★★ a save under a bench override stored the setting (On), not the override, got %u", g_bfh_conceal);
    CK(menu_set(SET_BFH_CONCEAL, 2u) == 0, "★ a value past Off/On is refused");
    CK(bfh_conceal_of(1u, BFH_OVR_NONE) == 1u && bfh_conceal_of(0u, BFH_OVR_NONE) == 0u &&
       bfh_conceal_of(1u, 0u) == 0u && bfh_conceal_of(0u, 1u) == 1u, "★ the resolver: the override wins, else the setting");
    g_bfh_conceal = 0u;
}

/* Garble Mute + Busy Hold: radio-wide prefs settings, default On; a value write, live at once; a reboot
 * restores it; the bench override (`dmr2 nibguard` / `ptt busy`) is never read into the shadow or saved. */
static void t_b2_switches(void)
{
    struct { int id; uint8_t *set, *ovr; const char *name; } T[] = {
        { SET_RX_NIBGUARD, &g_rx_nibguard, &g_rx_nibguard_ovr, "Garble Mute" },
        { SET_PTT_BUSY,    &g_ptt_busy,    &g_ptt_busy_ovr,    "Busy Hold" },
    };
    for (unsigned i = 0; i < sizeof T / sizeof T[0]; i++) {
        reset_all(); *T[i].set = 1u; *T[i].ovr = BFH_OVR_NONE;
        CK(T[i].id < (int)PREFS_N_IDS && settings_persistable(T[i].id), "★ B2 %s is a stored prefs id", T[i].name);
        { uint32_t v = 9u; CK(settings_read_one(T[i].id, &v) && v == 1u, "★ %s: the default reads On (1), got %u", T[i].name, v); }
        CK(menu_set(T[i].id, 0u) == 1, "%s: the row takes Off", T[i].name);
        settings_drain();
        CK(*T[i].set == 0u, "★ %s: Off is live at once, got %u", T[i].name, *T[i].set);
        CK(prefs_save() == 1, "%s: saved", T[i].name);
        *T[i].set = 1u; hnv_reboot(); radio_zero(); settings_init(); prefs_load();
        CK(*T[i].set == 0u, "★★ %s: Off survives a reboot, got %u", T[i].name, *T[i].set);
        *T[i].ovr = 1u;                                       /* a bench run forcing it on over the operator's Off */
        { uint32_t v = 9u; CK(settings_read_one(T[i].id, &v) && v == 0u, "★★ %s: the row reads the SETTING under an override, got %u",
                              T[i].name, v); }
        CK(prefs_save() == 1, "%s: saved under the override", T[i].name);
        *T[i].ovr = BFH_OVR_NONE; *T[i].set = 1u; hnv_reboot(); radio_zero(); settings_init(); prefs_load();
        CK(*T[i].set == 0u, "★★ %s: a save under a bench override stored the setting (Off), got %u", T[i].name, *T[i].set);
        CK(menu_set(T[i].id, 2u) == 0, "★ %s: a value past Off/On is refused", T[i].name);
        *T[i].set = 1u;
    }
}

/* Hopping > Carrier Park, RETIRED 2026-12-14 (#70): its id keeps its prefs slot (the layout and PREFS_VER unchanged)
 * but has no row, no read and is not stored. A record saved before the retirement carries the hand radios' On (1)
 * there: it must load exactly as one holding 0 — nothing applied for it, nothing counted against it — and the next
 * save must write 0, so no firmware can ever read an old choice back. */
static void t_clpark_retired(void)
{
    prefs_cfg_t c, t; unsigned r[2], u[2];
    reset_all();
    CK(SET_BFH_CLPARK < PREFS_N_IDS, "the retired id keeps its slot inside the record");
    CK(!settings_persistable(SET_BFH_CLPARK), "★ #70 Carrier Park is retired: not a stored prefs id");
    CK(menu_set(SET_BFH_CLPARK, 0u) == 0 && menu_set(SET_BFH_CLPARK, 1u) == 0, "★ #70 Carrier Park has no row: menu_set refuses it");
    { uint32_t v = 9u; CK(!settings_read_one(SET_BFH_CLPARK, &v), "★ #70 Carrier Park has no read"); }
    for (unsigned k = 0; k < 2u; k++) {          /* k = the value an old record holds in the retired slot */
        reset_all();
        memset(&c, 0, sizeof c); c.magic = PREFS_MAGIC; c.ver = PREFS_VER;
        c.val[SET_PTT_BUSY] = 0u; c.val[SET_BFH_CLPARK] = k; c.crc = prefs_crc(&c);
        hnv_inject(NVO_PREFS, PREFS_VER, &c, sizeof c);
        g_ptt_busy = 1u; g_setap_unimpl = 0u;
        prefs_load();
        r[k] = g_prefs_rejected; u[k] = g_setap_unimpl;
        CK(g_prefs_loaded == 1u && g_ptt_busy == 0u, "the record loads (Busy Hold Off applied), slot = %u", k);
    }
    CK(r[1] == r[0] && u[1] == u[0], "★★ #70 an old record's Carrier Park On loads exactly as 0 (rejected %u vs %u, "
       "unimplemented %u vs %u)", r[1], r[0], u[1], u[0]);
    CK(prefs_save() == 1 && prefs_stored(&t) && t.val[SET_BFH_CLPARK] == 0u,
       "★★ #70 the next save writes 0 in the retired slot, got %u", t.val[SET_BFH_CLPARK]);
}

/* TX Lead-in — a radio-wide prefs setting (bfh.h: 0 Off, 1 Full = default), and the resolver of whether an over holds its
 * carrier (txlead_hold_of): the setting only on a channel that hops; the bench override alone, on any channel. Each value
 * persists, a reboot restores it, the override (`hw slotgate hold|gate`) is never the stored value, a value past the list is
 * refused. */
static void t_tx_leadin(void)
{
    reset_all(); g_tx_leadin = TXLEAD_FULL; g_tx_leadin_ovr = BFH_OVR_NONE;
    CK(SET_TX_LEADIN < PREFS_N_IDS && settings_persistable(SET_TX_LEADIN), "★ #67 TX Lead-in is a stored prefs id");
    { uint32_t v = 9u; CK(settings_read_one(SET_TX_LEADIN, &v) && v == TXLEAD_FULL, "★ TX Lead-in: the default reads Full (1), got %u", v); }
    for (uint32_t want = 0u; want < TXLEAD_N; want++) {
        CK(menu_set(SET_TX_LEADIN, want) == 1, "TX Lead-in takes %u", want);
        settings_drain();
        CK(g_tx_leadin == want, "★ TX Lead-in %u live at once, got %u", want, g_tx_leadin);
        CK(prefs_save() == 1, "saved %u", want);
        g_tx_leadin = 9u; hnv_reboot(); radio_zero(); settings_init(); prefs_load();
        CK(g_tx_leadin == want, "★★ TX Lead-in %u survives a reboot, got %u", want, g_tx_leadin);
    }
    CK(menu_set(SET_TX_LEADIN, TXLEAD_N) == 0, "★ TX Lead-in refuses a value past the list (%u)", TXLEAD_N);
    /* the bench override is never the stored value */
    CK(menu_set(SET_TX_LEADIN, TXLEAD_OFF) == 1, "TX Lead-in takes Off"); settings_drain();
    g_tx_leadin_ovr = 1u;                                     /* a bench run: `hw slotgate hold` over the operator's Off */
    { uint32_t v = 9u; CK(settings_read_one(SET_TX_LEADIN, &v) && v == TXLEAD_OFF, "★★ TX Lead-in reads the SETTING under an override, got %u", v); }
    CK(prefs_save() == 1, "saved under the override");
    g_tx_leadin_ovr = BFH_OVR_NONE; g_tx_leadin = 9u; hnv_reboot(); radio_zero(); settings_init(); prefs_load();
    CK(g_tx_leadin == TXLEAD_OFF, "★★ a save under `hw slotgate hold` stored the setting (Off), got %u", g_tx_leadin);
    /* the resolver: setting x override x "this channel hops" */
    CK(txlead_hold_of(TXLEAD_FULL, BFH_OVR_NONE, 1) == 1u, "★★ Full on a hopping channel holds the carrier");
    CK(txlead_hold_of(TXLEAD_FULL, BFH_OVR_NONE, 0) == 0u, "★★ Full on a FIXED channel keeps stock's gating (operator: FH modes only)");
    CK(txlead_hold_of(TXLEAD_OFF,  BFH_OVR_NONE, 1) == 0u, "★★ Off on a hopping channel keeps stock's gating");
    CK(txlead_hold_of(TXLEAD_OFF,  BFH_OVR_NONE, 0) == 0u, "Off on a fixed channel: stock's gating");
    CK(txlead_hold_of(TXLEAD_OFF,  1u, 0) == 1u, "★★ the bench's `hold` forces it on a fixed channel under a setting of Off (the A/B's arm)");
    CK(txlead_hold_of(TXLEAD_FULL, 0u, 1) == 0u, "★★ the bench's `gate` forces stock's gating on a hopping channel under Full (the control arm)");
    CK(txlead_hold_of(TXLEAD_N,    BFH_OVR_NONE, 1) == 0u && txlead_hold_of(0xFFu, BFH_OVR_NONE, 1) == 0u,
       "★ a value past the list reads as stock's gating, never as a hold");
    g_tx_leadin = TXLEAD_FULL;
}

/* Enhance Sound (0 Normal = default / 1 Mic Enhance / 2 Indoor / 3 Outdoor) and Mic Gate (default On) — radio-wide prefs
 * settings. Enhance Sound is deferred (a baseband send): a save before the service must store the chosen profile, and a
 * reboot replays it through the service. Mic Gate is a variable; the bench's `mic gate <hex>` register override is never the
 * stored value. */
static void t_enh_sound(void)
{
    reset_all(); g_enh_sound = 0u; g_enh_calls = 0u;
    CK(SET_ENH_SOUND < PREFS_N_IDS && settings_persistable(SET_ENH_SOUND), "★ #72 Enhance Sound is a stored prefs id");
    { uint32_t v = 9u; CK(settings_read_one(SET_ENH_SOUND, &v) && v == 0u, "★ Enhance Sound: with nothing pending the read is the profile in force (this stub holds 0), got %u", v); }
    for (uint32_t want = 0u; want < ENH_SOUND_N; want++) {
        uint32_t other = (want + 1u) % ENH_SOUND_N;
        g_enh_sound = (uint8_t)other;
        CK(menu_set(SET_ENH_SOUND, want) == 1, "Enhance Sound takes %u", want);
        settings_drain();
        CK(g_enh_sound == other, "the drain defers (the device still holds %u), got %u", other, g_enh_sound);
        { uint32_t v = 9u; CK(settings_read_one(SET_ENH_SOUND, &v) && v == want, "★★ a pending change is the answer (%u), got %u", want, v); }
        CK(prefs_save() == 1, "saved %u before the service ran", want);
        g_enh_sound = (uint8_t)other; hnv_reboot(); radio_zero(); settings_init(); settings_defer_clear(); prefs_load();
        settings_service();
        CK(g_enh_sound == want, "★★ Enhance Sound %u survives a reboot (the replay reaches the service), got %u", want, g_enh_sound);
    }
    CK(menu_set(SET_ENH_SOUND, ENH_SOUND_N) == 0, "★ Enhance Sound refuses a value past the list (%u)", ENH_SOUND_N);
    g_enh_sound = 0u;
}
static void t_mic_gate(void)
{
    reset_all(); g_micgate_on = 1u; g_micgate_ovr = 0xFFu;
    CK(SET_MIC_GATE < PREFS_N_IDS && settings_persistable(SET_MIC_GATE), "★ #72 Mic Gate is a stored prefs id");
    CK((unsigned)SET_MIC_GATE == (unsigned)SET_ENH_SOUND + 1u && (unsigned)SET_MIC_GATE + 2u == PREFS_N_IDS,
       "★ #72 Enhance Sound and Mic Gate are adjacent prefs ids, the two before the last (#77 appended Vocoder after them)");
    { uint32_t v = 9u; CK(settings_read_one(SET_MIC_GATE, &v) && v == 1u, "★ Mic Gate: the default reads On (1), got %u", v); }
    for (uint32_t want = 0u; want < 2u; want++) {
        CK(menu_set(SET_MIC_GATE, want) == 1, "Mic Gate takes %u", want);
        settings_drain();
        CK(g_micgate_on == want, "★ Mic Gate %u live at once, got %u", want, g_micgate_on);
        CK(prefs_save() == 1, "saved %u", want);
        g_micgate_on = 9u; hnv_reboot(); radio_zero(); settings_init(); prefs_load();
        CK(g_micgate_on == want, "★★ Mic Gate %u survives a reboot, got %u", want, g_micgate_on);
    }
    CK(menu_set(SET_MIC_GATE, 2u) == 0, "★ Mic Gate refuses a third value");
    /* the bench's register override is never the stored value */
    CK(menu_set(SET_MIC_GATE, 1u) == 1, "Mic Gate takes On"); settings_drain();
    g_micgate_ovr = 0x00u;                                    /* a bench run: `mic gate 0` over the operator's On */
    { uint32_t v = 9u; CK(settings_read_one(SET_MIC_GATE, &v) && v == 1u, "★★ Mic Gate reads the SETTING under the bench override, got %u", v); }
    CK(prefs_save() == 1, "saved under the override");
    g_micgate_ovr = 0xFFu; g_micgate_on = 9u; hnv_reboot(); radio_zero(); settings_init(); prefs_load();
    CK(g_micgate_on == 1u, "★★ a save under `mic gate 0` stored the setting (On), got %u", g_micgate_on);
    g_micgate_on = 1u;
}

/* Keys & PTT > Range Replies lives in the slot SET_FH_BAND held. Band Change went to the plan and prefs has written 0 there
 * ever since, so every bank saved by an older build already holds this setting's default: 0 = On. No layout change, no
 * PREFS_VER bump. PREFS_FAULT_ECHO_NOT_STORED must fail it. */
static void t_echo_replies_stored(void)
{
    reset_all(); g_echo_replies = 1u;
    CK((unsigned)SET_ECHO_REPLIES == 22u && SET_ECHO_REPLIES < PREFS_N_IDS && settings_persistable(SET_ECHO_REPLIES),
       "★★ #78 Range Replies is a stored prefs id in slot 22 (it is %u)", (unsigned)SET_ECHO_REPLIES);
    CK((unsigned)SET_FH_BAND >= PREFS_N_IDS && !settings_persistable(SET_FH_BAND), "★ Band Change is past the stored ids (the plan stores it)");
    { uint32_t v = 9u; CK(settings_read_one(SET_ECHO_REPLIES, &v) && v == 0u, "with nothing saved the read is On (0), got %u", v); }
    CK(prefs_save() == 1, "a bank saved with the default (0 in the slot, as every older bank has)");
    g_echo_replies = 0u; hnv_reboot(); radio_zero(); settings_init(); settings_defer_clear(); prefs_load(); settings_service();
    CK(g_echo_replies == 1u, "★★ a saved 0 loads as ON, got %u", g_echo_replies);
    CK(menu_set(SET_ECHO_REPLIES, 1u) == 1, "Off is taken"); settings_drain();
    CK(g_echo_replies == 0u, "★ Off is live at once, got %u", g_echo_replies);
    { uint32_t v = 9u; CK(settings_read_one(SET_ECHO_REPLIES, &v) && v == 1u, "the menu reads it back (Off = 1), got %u", v); }
    CK(prefs_save() == 1, "saved Off");
    g_echo_replies = 1u; hnv_reboot(); radio_zero(); settings_init(); settings_defer_clear(); prefs_load(); settings_service();
    CK(g_echo_replies == 0u, "★★ Off survives a reboot, got %u", g_echo_replies);
    CK(menu_set(SET_ECHO_REPLIES, 2u) == 0, "a value past Off is refused");
    (void)menu_set(SET_ECHO_REPLIES, 0u); settings_drain(); g_echo_replies = 1u;
}
/* Audio > Vocoder is a stored setting: inside the prefs layout as its last id, persistable, every value survives a reboot, and
 * the default a radio with nothing saved reads is Stock (0). PREFS_FAULT_VOC_NOT_STORED must fail it. */
static void t_vocoder_stored(void)
{
    reset_all(); g_voc_opt = 0u;
    CK(SET_VOCODER < PREFS_N_IDS && settings_persistable(SET_VOCODER), "★★ #77 Vocoder is a stored prefs id");
    CK((unsigned)SET_VOCODER + 1u == PREFS_N_IDS && (unsigned)SET_MIC_GATE + 2u == PREFS_N_IDS,
       "★ #77 Vocoder is the LAST prefs id, straight after Mic Gate (the layout moved by exactly one slot)");
    { uint32_t v = 9u; CK(settings_read_one(SET_VOCODER, &v) && v == 0u, "★ Vocoder: with nothing saved the read is Stock (0), got %u", v); }
    for (uint32_t want = 0u; want < VOC_OPT_N; want++) {
        CK(menu_set(SET_VOCODER, want) == 1, "Vocoder takes %u", want); settings_drain();
        CK(g_voc_opt == want, "★ Vocoder %u live at once, got %u", want, g_voc_opt);
        { uint32_t v = 9u; CK(settings_read_one(SET_VOCODER, &v) && v == want, "the menu reads it back (%u), got %u", want, v); }
        CK(prefs_save() == 1, "saved %u", want);
        g_voc_opt = 9u; hnv_reboot(); radio_zero(); settings_init(); settings_defer_clear(); prefs_load(); settings_service();
        CK(g_voc_opt == want, "★★ Vocoder %u survives a reboot, got %u", want, g_voc_opt);
    }
    CK(menu_set(SET_VOCODER, VOC_OPT_N) == 0, "★ Vocoder refuses a value past the list (%u)", VOC_OPT_N);
    g_voc_opt = 0u;
}

/* Talk Permit — a 3-valued radio-wide prefs setting (0 Off, 1 After Hold = default, 2 Every Key): each value persists, a
 * reboot restores it, the bench override (`ptt permit`) is never the stored value, and 3 is refused. */
static void t_talk_permit(void)
{
    reset_all(); g_talk_permit = 1u; g_talk_permit_ovr = BFH_OVR_NONE;
    CK(SET_TALK_PERMIT < PREFS_N_IDS && settings_persistable(SET_TALK_PERMIT), "★ B3 Talk Permit is a stored prefs id");
    { uint32_t v = 9u; CK(settings_read_one(SET_TALK_PERMIT, &v) && v == 1u, "★ Talk Permit: the default reads After Hold (1), got %u", v); }
    for (uint32_t want = 0u; want <= 2u; want++) {
        CK(menu_set(SET_TALK_PERMIT, want) == 1, "Talk Permit takes %u", want);
        settings_drain();
        CK(g_talk_permit == want, "★ Talk Permit %u live at once, got %u", want, g_talk_permit);
        CK(prefs_save() == 1, "saved %u", want);
        g_talk_permit = 9u; hnv_reboot(); radio_zero(); settings_init(); prefs_load();
        CK(g_talk_permit == want, "★★ Talk Permit %u survives a reboot, got %u", want, g_talk_permit);
    }
    g_talk_permit_ovr = 0u;                                   /* a bench run: `ptt permit off` over the operator's Every Key */
    CK(bfh_value_of(g_talk_permit, g_talk_permit_ovr) == 0u, "the override is what the press runs");
    { uint32_t v = 9u; CK(settings_read_one(SET_TALK_PERMIT, &v) && v == 2u, "★★ Talk Permit reads the SETTING under an override, got %u", v); }
    CK(bfh_value_of(2u, BFH_OVR_NONE) == 2u && bfh_value_of(1u, 2u) == 2u, "★ bfh_value_of: the override wins, values are NOT normalised");
    g_talk_permit_ovr = BFH_OVR_NONE;
    CK(menu_set(SET_TALK_PERMIT, 3u) == 0, "★ Talk Permit refuses 3");
    g_talk_permit = 1u;
}

static void t_chan_burstfh(void)
{
    reset_all(); chan_host_reset(); g_bfh_set = 0u; g_bfh_ovr = BFH_OVR_NONE;
    radio_as_loaded(440000u, MODE_DMR); boot_channels(); settle_slot();
    cs_rec r;
    CK(rec(7, &r) && cs_bfh_of(&r) == 0u && g_bfh_set == 0u, "precondition: a migrated (pre-#403) channel reads Off (flags %02x)", r.flags);
    const uint8_t keep = (uint8_t)(r.flags & ~CS_F_BFH_MASK);
    CK(menu_set(SET_BURST_FH, 1u) == 1, "the row takes Every 1");
    settings_drain();
    CK(g_bfh_set == 1u, "★ the value is live at once (the engine reads g_bfh_set), got %u", g_bfh_set);
    CK(settings_save_all(0) == 1 && rec(7, &r) && cs_bfh_of(&r) == 1u, "★ Burst FH is stored in the channel in use (flags %02x)", r.flags);
    CK((uint8_t)(r.flags & ~CS_F_BFH_MASK) == keep, "★ the other channel flags are kept (%02x vs %02x)", r.flags & ~CS_F_BFH_MASK, keep);
    CK(rec(8, &r) && cs_bfh_of(&r) == 0u, "no other channel changed");
    CK(menu_set(SET_BURST_FH, BFH_EVERY_N + 1u) == 0 && g_bfh_set == 1u, "★ a value past the interval list is refused (set %u)", g_bfh_set);
    CK(chan_select(8) == 1 && g_bfh_set == 0u, "★ another channel brings its own Burst FH (Off), got %u", g_bfh_set);
    CK(chan_select(7) == 1 && g_bfh_set == 1u, "★ ...and back to slot 7's (Every 1), got %u", g_bfh_set);
    /* the bench override: a run's `hop burst off` must never become the channel's setting, by an edit save or by `cfg save` */
    g_bfh_ovr = 0u;
    { uint32_t v = 9u; CK(settings_read_one(SET_BURST_FH, &v) && v == 1u, "★★ the row reads the CHANNEL's value under a bench override, got %u", v); }
    menu_set(SET_COLOUR_CODE, 4u); settings_drain();
    CK(settings_save_all(0) == 1 && chan_writeback(1) == 1 && rec(7, &r) && cs_bfh_of(&r) == 1u,
       "★★ a save under a bench override stores the channel's Burst FH, not the override (flags %02x)", r.flags);
    g_bfh_ovr = BFH_OVR_NONE;
    /* `chan burst` takes the row's path (R-U1): the same menu_set, the same refusals */
    { char *a[] = { "chan", "burst", "6" }; cmd_chan(3, a); settings_drain(); }
    CK(g_bfh_set == (uint8_t)bfh_enc_of_every(6u) && g_bfh_set == BFH_EVERY_N, "★ `chan burst 6` sets Every 6, got %u", g_bfh_set);
    { char *a[] = { "chan", "burst", "4" }; cmd_chan(3, a); settings_drain(); }
    CK(g_bfh_set == BFH_EVERY_N, "★ `chan burst 4` (not an interval) is refused, got %u", g_bfh_set);
    { char *a[] = { "chan", "burst", "off" }; cmd_chan(3, a); settings_drain(); }
    CK(g_bfh_set == 0u, "★ `chan burst off`, got %u", g_bfh_set);
    { char *a[] = { "chan", "burst", "2" }; cmd_chan(3, a); settings_drain(); }
    CK(settings_save_all(0) == 1 && rec(7, &r) && cs_bfh_of(&r) == bfh_enc_of_every(2u), "`chan burst 2` is stored (flags %02x)", r.flags);
    /* a power cycle restores it */
    g_bfh_set = 0u;
    radio_as_loaded(440000u, MODE_DMR); boot_channels();
    CK(g_bfh_set == bfh_enc_of_every(2u), "★ a reboot restores the channel's Burst FH, got %u", g_bfh_set);
    CK(!settings_persistable(SET_BURST_FH), "★ Burst FH is never a prefs value (the channel holds it)");
    /* the encoding: 5..7 in the record's three bits read Off; each label names its interval */
    { cs_rec x; memset(&x, 0, sizeof x);
      for (uint32_t v = 0; v < 8u; v++) { x.flags = (uint8_t)(v << CS_F_BFH_SHIFT);
          CK(cs_bfh_of(&x) == (v <= BFH_EVERY_N ? v : 0u), "record bits %u read %u", v, cs_bfh_of(&x)); } }
    CK(strcmp(OPT_BFH[0], "Off") == 0, "option 0 is Off");
    for (unsigned i = 1; i <= BFH_EVERY_N; i++) {
        char want[16]; snprintf(want, sizeof want, "Every %u", (unsigned)BFH_EVERY[i - 1u]);
        CK(strcmp(OPT_BFH[i], want) == 0, "★ option %u is \"%s\", its interval says \"%s\"", i, OPT_BFH[i], want);
    }
    g_bfh_set = 0u;
}

/* The channel's Freq Hop: a channel field like Burst FH — live at once, stored in the channel in use (the cc byte's bit 5,
 * beside the Colour Code and the retired Hop Bands bit it must never disturb), brought by each channel, restored at boot,
 * `chan get/set fh=`, never prefs; and the upgrade: a radio whose radio-wide switch was Off comes up with every channel
 * Off, once. */
static void t_chan_fh(void)
{
    reset_all(); chan_host_reset(); g_fh_legacy_off = 0u; g_host_fh_dis = 0u; g_host_fh_clears = 0u; g_fh_enabled = 1u;
    radio_as_loaded(440000u, MODE_DMR); boot_channels(); settle_slot();
    cs_rec r;
    CK(rec(7, &r) && cs_fh_of(&r) == 1u && g_fh_enabled == 1u && g_host_fh_clears == 0u,
       "precondition: a migrated channel reads On, and an On radio migrates nothing (clears %u)", g_host_fh_clears);
    const uint32_t cc0 = cs_cc_of(&r); const uint8_t fl0 = r.flags;
    CK(menu_set(SET_FH_EN, 0u) == 1, "the row takes Off"); settings_drain();
    CK(g_fh_enabled == 0u, "★ the value is live at once (hop_N reads g_fh_enabled), got %u", g_fh_enabled);
    CK(settings_save_all(0) == 1 && rec(7, &r) && cs_fh_of(&r) == 0u, "★ Freq Hop is stored in the channel in use (cc_hb %02x)", r.cc_hb);
    CK(cs_cc_of(&r) == cc0 && r.flags == fl0, "★ the Colour Code and the flags are kept (cc %u vs %u)", cs_cc_of(&r), cc0);
    CK(rec(8, &r) && cs_fh_of(&r) == 1u, "no other channel changed");
    menu_set(SET_COLOUR_CODE, 9u); settings_drain();
    CK(settings_save_all(0) == 1 && rec(7, &r) && cs_cc_of(&r) == 9u && cs_fh_of(&r) == 0u,
       "★★ a Colour Code edit keeps Freq Hop, and the reverse (cc %u, fh %u)", cs_cc_of(&r), cs_fh_of(&r));
    { cs_rec x; memset(&x, 0, sizeof x); cs_set_cc(&x, 15u); cs_set_hb(&x, HB_BOTH); cs_set_fh(&x, 0u); cs_set_cc(&x, 2u); cs_set_hb(&x, HB_OWN);
      CK(cs_fh_of(&x) == 0u && cs_cc_of(&x) == 2u && cs_hb_of(&x) == HB_OWN, "★ the cc byte's three fields never disturb each other (%02x)", x.cc_hb);
      cs_set_fh(&x, 1u); CK(cs_fh_of(&x) == 1u && x.cc_hb == 0x02u, "★ cs_set_fh touches only bit 5 (%02x)", x.cc_hb); }
    CK(chan_select(8) == 1 && g_fh_enabled == 1u, "★ another channel brings its own Freq Hop (On), got %u", g_fh_enabled);
    CK(chan_select(7) == 1 && g_fh_enabled == 0u, "★ ...and back to slot 7's (Off), got %u", g_fh_enabled);
    hout_reset(); { char *a[] = { "chan", "get", "8" }; cmd_chan(3, a); }   /* slot 7 = channel 8 */
    CK(strstr(g_hout, " burst=0 fh=0 name=") != 0, "★ `chan get` prints fh=0 after burst [%s]", g_hout);
    { char *a[] = { "chan", "set", "fh=1" }; hout_reset(); cmd_chan(3, a); settings_drain(); }
    CK(strstr(g_hout, "chan set: OK") != 0 && g_fh_enabled == 1u, "★ `chan set fh=1` = On [%s] %u", g_hout, g_fh_enabled);
    CK(settings_save_all(0) == 1, "saved");
    hout_reset(); { char *a[] = { "chan", "get", "8" }; cmd_chan(3, a); }
    CK(strstr(g_hout, " burst=0 fh=1 name=") != 0, "★ ...and `chan get` prints fh=1 beside burst=0 — the two keys are two fields [%s]", g_hout);
    { char *a[] = { "chan", "set", "fh=0" }; cmd_chan(3, a); settings_drain(); }
    CK(settings_save_all(0) == 1 && rec(7, &r) && cs_fh_of(&r) == 0u, "`chan set fh=0` is stored (cc_hb %02x)", r.cc_hb);
    g_fh_enabled = 1u;
    radio_as_loaded(440000u, MODE_DMR); boot_channels();
    CK(g_fh_enabled == 0u, "★ a reboot restores the channel's Freq Hop (Off), got %u", g_fh_enabled);
    CK(!settings_persistable(SET_FH_EN), "★ Freq Hop is never a prefs value (the channel holds it)");
    /* the upgrade: the radio-wide switch was OFF -> every channel Off, once, and the switch cleared */
    reset_all(); chan_host_reset(); g_fh_enabled = 1u; radio_as_loaded(440000u, MODE_DMR); boot_channels(); settle_slot();
    unsigned on = 0; for (int i = 0; i < 64; i++) if (chan_used(i) && rec(i, &r) && cs_fh_of(&r)) on++;
    CK(on == chan_count() && on > 1u, "precondition: every channel On before the upgrade (%u of %u)", on, chan_count());
    g_host_fh_dis = 1u; g_fh_legacy_off = g_host_fh_dis; g_host_fh_clears = 0u;                          /* radio_cfg_load's read */
    boot_channels();
    on = 0; for (int i = 0; i < 64; i++) if (chan_used(i) && rec(i, &r) && cs_fh_of(&r)) on++;
    CK(on == 0u && g_fh_enabled == 0u, "★ a radio whose FH switch was Off comes up with EVERY channel Off (%u still On)", on);
    CK(g_host_fh_clears == 1u && g_host_fh_dis == 0u && g_fh_legacy_off == 0u, "★ ...and the old switch is cleared, once (clears %u)", g_host_fh_clears);
    CK(chan_select(8) == 1 && menu_set(SET_FH_EN, 1u) == 1, "the operator turns one channel back On"); settings_drain();
    CK(settings_save_all(0) == 1, "saved");
    g_fh_legacy_off = g_host_fh_dis; boot_channels();                                                     /* the next boot */
    CK(rec(8, &r) && cs_fh_of(&r) == 1u && g_host_fh_clears == 1u, "★ the migration runs ONCE: the next boot keeps the operator's On");
    /* a clear that fails keeps the switch: the next boot finishes the job (and the channels stay Off meanwhile) */
    reset_all(); chan_host_reset(); g_fh_enabled = 1u; radio_as_loaded(440000u, MODE_DMR); boot_channels(); settle_slot();
    g_host_fh_dis = 1u; g_fh_legacy_off = 1u; g_host_fh_store_ok = 0; boot_channels();
    CK(g_fh_legacy_off == 1u && g_host_fh_dis == 1u && rec(7, &r) && !cs_fh_of(&r), "★ a failed clear keeps the switch for the next boot");
    g_host_fh_store_ok = 1; g_fh_legacy_off = g_host_fh_dis; boot_channels();
    CK(g_fh_legacy_off == 0u && g_host_fh_dis == 0u, "...which finishes it");
    g_fh_enabled = 1u;
}

/* A hop plan per channel — the real plan store (bandplan_chan.inc.c) under the real channels.inc.c, over the chip model.
 * What a radio upgraded from the one-plan firmware hops, channel by channel (the base copy, cut by the record's stored Hop
 * Bands bit — the set it hopped before); a channel's own plan surviving selects, `chan new`'s copy, `chan del`'s drop and a
 * reboot; a refused record; mastership in the radio's record with the base kept. (bandplan_save / the console are
 * bandplan_store.inc.c's: check_bandplan.) */
static void v1_base(uint16_t term, uint16_t seq, uint8_t is_master, int uhf_only)   /* the one-plan firmware's NVO_BPS */
{
    bps_cfg_t c; memset(&c, 0, sizeof c);
    c.magic = BPS_MAGIC; c.ver = 1u; c.term = term; c.seq = seq; c.is_master = is_master;
    if (!uhf_only) c.r[c.n++] = (bp_range_t){ 145000u, 12500u, 8u, 1u, 0u };
    c.r[c.n++] = (bp_range_t){ 440000u, 12500u, 6u, 1u, 0u };
    c.r[c.n++] = (bp_range_t){ 446000u, 12500u, 4u, 0u, 0u };              /* switched off by the operator */
    c.crc = bps_crc(&c);
    hnv_inject(NVO_BPS, BPS_VER, &c, sizeof c);
}
static void t_plan_v1_upgrade(void)
{
    reset_all(); chan_host_reset(); radio_as_loaded(440000u, MODE_DMR); g_hop_mode = 0;
    v1_base(5u, 3u, 1u, 0); boot_channels();
    bps_cfg_t f;
    CK(bps_read(&f) && f.ms_term == 5u && f.is_master == 1u, "★ a v1 record's mastership reads as its term (ms_term %u)", f.ms_term);
    CK(g_bpc_slot == 7 && !g_bpc_own, "the channel in use (slot 7, UHF 440.000) hops the BASE copy (slot %d own %u)", g_bpc_slot, g_bpc_own);
    CK(g_bp_term == 5u && g_bp_seq == 3u, "★ ...under the one plan's version, so a synced peer agrees (v%u.%u)", g_bp_term, g_bp_seq);
    CK(g_bp.n == 2 && g_bp.r[0].base_kHz == 440000u && g_bp.r[1].base_kHz == 446000u && !g_bp.r[1].on && bp_total() == 6u,
       "★ a UHF channel (Own band) copies the plan's UHF ranges, the switched-off one still off (n %u N %u)", g_bp.n, bp_total());
    CK(g_hop_mode == 1, "★ the plan is armed as the hopset, as a stored plan always was");
    CK(bps_write_ms(7u, 0u) && bps_read(&f) && f.ver == BPS_REC_V2 && f.ms_term == 7u && f.is_master == 0u,
       "mastership is written into the radio's record (v%u, term %u)", f.ver, f.ms_term);
    CK(f.term == 5u && f.seq == 3u && f.n == 3u && f.r[0].base_kHz == 145000u && f.r[2].base_kHz == 446000u && !f.r[2].on,
       "★ ...and the BASE kept exactly as the upgrade found it (v%u.%u n %u)", f.term, f.seq, f.n);
    { const uint32_t pr = host_progs(); CK(bps_write_ms(7u, 0u) && host_progs() == pr, "★ an unchanged mastership costs no write"); }
}
static void t_plan_base_copy(void)
{
    reset_all(); chan_host_reset(); radio_as_loaded(440000u, MODE_DMR);
    v1_base(5u, 3u, 0u, 0); boot_channels();
    CK(chan_select(0) == 1 && !g_bpc_own && g_bp.n == 1 && g_bp.r[0].base_kHz == 145000u && bp_total() == 8u,
       "★ a VHF channel (Own band) copies the VHF range only (n %u base %u)", g_bp.n, g_bp.r[0].base_kHz);
    cs_rec r;
    CK(rec(5, &r), "slot 5 (UHF 433.000)"); cs_set_hb(&r, HB_BOTH); CK(chan_put(5, &r), "a pre-Stage-1 record with Hop Bands = Both");
    CK(chan_select(5) == 1 && g_bp.n == 3 && bp_total() == 14u && g_bp_term == 5u,
       "★ a channel that hopped Both copies every range (n %u N %u)", g_bp.n, bp_total());
    v1_base(5u, 3u, 0u, 1);                             /* now a UHF-only plan: the Own-band fallback */
    CK(chan_select(0) == 1 && g_bp.n == 2 && g_bp.r[0].base_kHz == 440000u && bp_total() == 6u,
       "★ a VHF channel on a UHF-only plan copies the UHF ranges — the fallback it always hopped (n %u)", g_bp.n);
    hnv_inject(NVO_BPS, 0u, 0, 0u);                     /* no radio record at all (a fresh radio) */
    CK(chan_select(7) == 1 && g_bp.n == 0 && bp_total() == 0u && g_bp_term == 0u && g_bp_seq == 0u,
       "★ no base = an empty plan, v0.0 — nothing hops, as on a fresh radio (n %u)", g_bp.n);
}
/* A channel switch hands the Hop Plan page's pending edit to the channel being left: chan_select runs plan_menu_leave() while
 * g_bpc_slot is still the old slot (so the save writes its plan), then bpc_select, then plan_menu_entered() against the new
 * slot (the page re-reads its rows). Without it the edit would be carried onto the new channel's plan.
 * Mutant: CHAN_FAULT_PLAN_EDIT_CARRIED. */
static void t_plan_edit_left(void)
{
    reset_all(); chan_host_reset(); radio_as_loaded(440000u, MODE_DMR);
    v1_base(5u, 3u, 1u, 0); boot_channels(); settle_slot();
    const int was = g_bpc_slot;
    g_pml_n = g_pme_n = g_pm_seq = 0u;
    CK(chan_select(8) == 1, "switch to slot 8");
    CK(g_pml_n == 1u && g_pml_slot == was, "★ the pending plan edit is handed to the channel LEFT (leave x%u, slot %d, want %d)",
       g_pml_n, g_pml_slot, was);
    CK(g_pme_n == 1u && g_pme_slot == 8 && g_pml_at < g_pme_at, "★ ...before the new plan is loaded, and the page re-reads it after "
       "(entered x%u slot %d; order %u < %u)", g_pme_n, g_pme_slot, g_pml_at, g_pme_at);
    g_pml_n = g_pme_n = 0u;
    CK(chan_select(8) == 1 && g_pml_n == 1u && g_pml_slot == 8, "★ re-selecting the SAME channel saves its edit too (bpc_select "
       "reloads the stored plan) (leave x%u slot %d)", g_pml_n, g_pml_slot);
}

/* `cfg wipe` / Wipe Keys take the hop plans too: the radio's plan record (mastership + base) and every channel's own plan, in
 * any store group. Otherwise they survive the wipe and the fresh default channels hop the old owner's plans.
 * Mutant: BPC_FAULT_WIPE_KEEPS. */
static void t_plan_wipe(void)
{
    reset_all(); chan_host_reset(); radio_as_loaded(440000u, MODE_DMR);
    v1_base(5u, 3u, 1u, 0); boot_channels();
    bandplan_t p = g_bp; bandplan_t x; uint16_t t, q; bps_cfg_t f;
    CK(bpc_put(7, &p, 6u, 1u) && bpc_put(40, &p, 6u, 2u), "own plans stored for slots 7 and 40 (two store groups)");
    CK(bpc_get(7, &x, &t, &q) && bpc_get(40, &x, &t, &q) && bps_read(&f), "...read back, with the radio's record");
    CK(bpc_store_wipe() == 1, "★ the plan wipe reports success");
    CK(!bpc_get(7, &x, &t, &q) && !bpc_get(40, &x, &t, &q), "★ every channel's own plan is gone");
    CK(!bps_read(&f), "★ ...and the radio's record (mastership + the base plan)");
    CK(bpc_store_wipe() == 1, "★ a second wipe of an empty store is still success (nothing to delete)");
    memset(&g_bp, 0, sizeof g_bp); g_bp_term = g_bp_seq = 0u;
    boot_channels();
    CK(!g_bpc_own && g_bp.n == 0 && bp_total() == 0u, "★ after the wipe no channel hops an old plan (own %u n %u)", g_bpc_own, g_bp.n);
}

static void t_plan_per_channel(void)
{
    reset_all(); chan_host_reset(); radio_as_loaded(440000u, MODE_DMR);
    v1_base(5u, 3u, 1u, 0); boot_channels(); settle_slot();
    /* slot 7's own plan: a range added, the 440 one switched off, saved under a newer version (what bandplan_save writes) */
    bp_range_t a = { 433000u, 25000u, 3u, 1u, 0u };
    CK(bp_ed_add(&g_bp, &a) == BP_OK && bp_ed_on(&g_bp, 0u, 0) == BP_OK && bp_ed_on(&g_bp, 1u, 1) == BP_OK,
       "edit slot 7's plan: 433 added, 440 switched off, 446 on");
    g_bp_term = 6u; g_bp_seq = 0u;
    CK(bpc_put(g_bpc_slot, &g_bp, g_bp_term, g_bp_seq), "store it as slot 7's own");
    const unsigned tk0 = g_bus.takes;
    CK(chan_select(8) == 1 && !g_bpc_own && g_bp_term == 5u && g_bp.n == 2 && g_bp.r[0].base_kHz == 440000u && g_bp.r[0].on,
       "★ another channel hops ITS plan, the base copy (own %u v%u.%u)", g_bpc_own, g_bp_term, g_bp_seq);
    CK(g_bus.n == 0 && g_bus.takes > tk0, "★ #179 a channel select installs its plan under g_bus and lets it go (depth %d, takes +%u)",
       g_bus.n, g_bus.takes - tk0);
    CK(chan_select(7) == 1 && g_bpc_own && g_bp_term == 6u && g_bp_seq == 0u && g_bp.n == 3 && g_bp.r[2].base_kHz == 433000u,
       "★ ...and back: slot 7's OWN plan and version (own %u v%u.%u n %u)", g_bpc_own, g_bp_term, g_bp_seq, g_bp.n);
    CK(!g_bp.r[0].on && g_bp.r[1].on && g_bp.r[2].on && bp_total() == 7u, "★ the switched-off range comes back OFF (N %u)", bp_total());
    /* `chan new` = a copy of the channel in use AS STORED — its plan too */
    int sl = chan_new();
    CK(sl == 11 && g_bpc_slot == 11 && g_bpc_own && g_bp.n == 3 && g_bp_term == 6u, "★ chan new copies the plan of the channel in use (slot %d own %u)", sl, g_bpc_own);
    CK(chan_select(8) == 1 && chan_del(11) == 1, "delete the copy");
    { bandplan_t x; uint16_t t, q; CK(!bpc_get(11, &x, &t, &q), "★ chan del drops the channel's plan"); }
    sl = chan_new();                                    /* from slot 8 (the base copy): no plan of its own */
    CK(sl == 11 && !g_bpc_own && g_bp_term == 5u && g_bp.n == 2, "★ a copy of a base-copy channel hops the base copy (own %u v%u)", g_bpc_own, g_bp_term);
    /* a reboot restores the channel in use's own plan */
    CK(chan_select(7) == 1, "back to slot 7"); settle_slot();
    memset(&g_bp, 0, sizeof g_bp); g_bp_term = g_bp_seq = 0u;
    boot_channels();
    CK(g_chan_idx == 7 && g_bpc_own && g_bp.n == 3 && g_bp_term == 6u && bp_total() == 7u, "★ a reboot restores the channel's OWN plan (own %u n %u)", g_bpc_own, g_bp.n);
    /* a record another build wrote, with a range this one refuses: refused whole, the base copy instead, and said */
    bandplan_t bad = g_bp; bad.r[1].base_kHz = 60000u;
    CK(bpc_put(8, &bad, 9u, 9u), "a refused range stored as slot 8's own");
    const uint32_t rj = g_bps_rejected;
    CK(chan_select(8) == 1 && !g_bpc_own && g_bp_term == 5u && g_bp.n == 2 && g_bps_rejected == rj + 1u,
       "★ a refused own plan is refused WHOLE — the base copy instead, counted (own %u v%u rejected +%u)", g_bpc_own, g_bp_term, g_bps_rejected - rj);
    /* Band Change is stored with the channel's plan (the n byte's bit 7): per channel, back after a reboot */
    CK(chan_select(7) == 1 && g_bpc_own, "slot 7 again");
    g_bp.flags = BP_F_OVERS; CK(bpc_put(7, &g_bp, g_bp_term, g_bp_seq), "slot 7's plan saved Per Over");
    CK(chan_select(8) == 1 && g_bp.flags == 0u, "★ another channel's plan is Live — the setting is the channel's (flags %u)", g_bp.flags);
    CK(chan_select(7) == 1 && (g_bp.flags & BP_F_OVERS) && g_bp.n == 3, "★ ...and slot 7 comes back Per Over, ranges intact (flags %u n %u)", g_bp.flags, g_bp.n);
    settle_slot(); memset(&g_bp, 0, sizeof g_bp); g_bp_term = g_bp_seq = 0u;
    boot_channels();
    CK(g_chan_idx == 7 && (g_bp.flags & BP_F_OVERS) && g_bp.n == 3, "★ a reboot restores the channel's Per Over (flags %u)", g_bp.flags);
    { bandplan_t x; uint16_t t, q; uint8_t rec[BPC_REC]; bpc_enc(rec, &g_bp, 6u, 0u);
      CK(rec[4] == (0x80u | 3u), "★ the record's n byte carries it in bit 7 (0x%02x)", rec[4]);
      rec[4] = 3u; bpc_dec(rec, &x, &t, &q);
      CK(x.n == 3 && x.flags == 0u, "★ a record an older build wrote (bit 7 clear) reads Live (n %u flags %u)", x.n, x.flags); }
    g_bp.flags = 0u; CK(bpc_put(7, &g_bp, g_bp_term, g_bp_seq), "slot 7 back to Live");
    /* a plan record lives in its slot's group: slot 7's neighbours are untouched by its writes */
    { bandplan_t x; uint16_t t, q; CK(!bpc_get(6, &x, &t, &q) && bpc_get(7, &x, &t, &q) && bpc_get(8, &x, &t, &q), "slots 6/7/8 share a group, each its own"); }
    CK(bpc_put(8, 0, 0u, 0u), "drop slot 8's");
    { bandplan_t x; uint16_t t, q; CK(bpc_get(7, &x, &t, &q) && x.n == 3 && t == 6u, "★ dropping one keeps its group-mates' plans"); }
}

/* `ptt arm` applies the PTT profile: a profile frequency of 0 / mode 0xFF = "keep" (the radio as it is). Whatever it would
 * tune and enter must be the channel in use — after boot and after a channel change (a copy taken at boot would go stale on
 * the first change). */
static uint32_t pttp_arm_khz(void) { return g_pttp_khz ? g_pttp_khz : g_cur_khz; }     /* main.c `ptt arm`: no freq = no retune */
static uint8_t  pttp_arm_mode(void) { return g_pttp_mode == 0xFFu ? g_mode : g_pttp_mode; }
static void t_chan_ptt_profile(void)
{
    reset_all(); chan_host_reset(); g_pttp_khz = 0u; g_pttp_mode = 0xFFu;                 /* main.c's defaults */
    radio_as_loaded(440000u, MODE_DMR); boot_channels(); settle_slot();
    CK(pttp_arm_khz() == g_chan_khz && pttp_arm_mode() == g_mode, "after boot `ptt arm` arms the channel (%u vs %u)",
       pttp_arm_khz(), g_chan_khz);
    CK(chan_select(8) == 1, "select slot 8"); settings_service();                       /* the retune is deferred to the service */
    CK(g_chan_khz == 446000u && g_cur_khz == 446000u, "precondition: slot 8 is another frequency, tuned (%u)", g_chan_khz);
    CK(pttp_arm_khz() == g_chan_khz, "★ after a channel change `ptt arm` arms THAT channel, not the boot one (%u vs %u)",
       pttp_arm_khz(), g_chan_khz);
    menu_set(SET_FREQ, 441000u); settings_drain(); settings_service();
    CK(pttp_arm_khz() == g_chan_khz && g_chan_khz == 441000u, "★ ...and after a Frequency edit (%u vs %u)", pttp_arm_khz(), g_chan_khz);
}

static void t_chan_leave_writeback(void)
{
    reset_all(); chan_host_reset(); radio_as_loaded(440000u, MODE_DMR); boot_channels();
    menu_set(SET_COLOUR_CODE, 11u); settings_drain();                         /* edited, NOT saved yet */
    cs_rec r;
    CK(chan_select(5) == 1 && g_dmr_cc == 3u, "the new channel's Cc applies");
    CK(rec(7, &r) && cs_cc_of(&r) == 11u, "★ the channel being LEFT keeps its unsaved edit (cc %u)", cs_cc_of(&r));
    CK(chan_select(7) == 1 && g_dmr_cc == 11u, "★ ...and comes back with it");
}

static void t_chan_takeover(void)
{
    reset_all(); chan_host_reset(); radio_as_loaded(440000u, MODE_DMR); boot_channels();
    uint32_t n0 = g_cs_writes; cs_rec r;
    g_host_takeover = 1; g_host_keep_cc = 3u; g_host_keep_ts = 2u; g_host_keep_mode = MODE_DMR;   /* the operator's values */
    g_dmr_cc = 1u; g_dmr_ts = 1u;                                                                  /* pairing borrowed Cc1 / Slot 1 */
    CK(settings_save_all(0) == 1, "save during the take-over");
    CK(rec(7, &r) && cs_cc_of(&r) == 3u && (r.flags & CS_F_TS2) && g_cs_writes == n0,
       "★ a pairing's borrowed Cc / slot is NEVER written to the channel (cc %u flags %02x)", cs_cc_of(&r), r.flags);
    menu_set(SET_TALKGROUP, 777u); settings_drain();               /* the operator edits a field DURING the take-over */
    CK(settings_save_all(0) == 1 && rec(7, &r) && r.tg == 777u && cs_cc_of(&r) == 3u && (r.flags & CS_F_TS2),
       "★ ...the operator's edit is stored, the borrowed Cc / slot are not (tg %u cc %u)", r.tg, cs_cc_of(&r));
    CK(settings_save_all(1) == 1 && rec(7, &r) && cs_cc_of(&r) == 3u && (r.flags & CS_F_TS2),
       "★ even `cfg save` (every field) stores the OPERATOR's Cc / slot, not the borrowed ones (cc %u)", cs_cc_of(&r));
    g_host_takeover = 0;
}

/* The bench / console change the radio, not the channel (a bench teardown's `rf freq 440000` while slot 8 (446.000) was in
 * use must not be written into slot 8 at the next channel switch). A direct setter (rf freq = radio_set_channel_khz, hw
 * mode, a power prep) marks nothing; only the menu's drain does; `cfg save` writes all. */
static void t_chan_bench_not_written(void)
{
    reset_all(); chan_host_reset(); radio_as_loaded(440000u, MODE_DMR); boot_channels();
    uint32_t n0 = g_cs_writes; cs_rec r;
    CK(chan_select(8) == 1, "slot 8"); settings_service();
    (void)radio_set_channel_khz(440000u, 1); pair_cc_set_operator(5u);   /* `rf freq 440000` + a console Cc, NOT through the menu */
    CK(chan_select(5) == 1, "switch away");
    CK(rec(8, &r) && r.rx_khz == 446000u && cs_cc_of(&r) == 3u && g_cs_writes == n0,
       "★ leaving the channel did NOT store the bench's retune / Cc (rx %u cc %u entries %u -> %u)", r.rx_khz, cs_cc_of(&r), n0, g_cs_writes);
    pair_cc_set_operator(6u);
    CK(settings_save_all(0) == 1 && rec(5, &r) && cs_cc_of(&r) == 3u && g_cs_writes == n0, "★ nor did a menu-style save with no edit");
    CK(settings_save_all(1) == 1 && rec(5, &r) && cs_cc_of(&r) == 6u && g_cs_writes == n0 + 1u,
       "★ `cfg save` = remember the CURRENT settings: every field is stored (cc %u)", cs_cc_of(&r));
}

static void t_chan_new_del_name(void)
{
    reset_all(); chan_host_reset(); radio_as_loaded(440000u, MODE_DMR); boot_channels();
    cs_rec a, b;
    int s = chan_new();
    CK(s == CH_NDEFAULTS && g_chan_idx == s && strcmp(chan_cur_name(), "CH 12") == 0, "★ new = the first free slot, selected, named (%d %s)", s, chan_cur_name());
    CK(rec(s, &a) && rec(7, &b) && a.rx_khz == b.rx_khz && a.cc_hb == b.cc_hb && a.flags == b.flags && a.tg == b.tg,
       "★ new = a copy of the channel in use");
    CK(chan_del(s) == 1 && !rec(s, &a) && g_chan_idx == 0, "★ deleting the channel in use selects the next (idx %d)", g_chan_idx);
    CK(chan_del(40) == 0, "an empty slot is not a channel");
    for (int i = 1; i < CH_NDEFAULTS; i++) CK(chan_del(i) == 1, "delete %d", i);
    CK(chan_count() == 1u && chan_del(0) == 0 && chan_count() == 1u, "★ the LAST channel cannot be deleted");
    CK(chan_set_name("Base Camp") == 1 && strcmp(chan_cur_name(), "Base Camp") == 0 && rec(0, &a) && strncmp(a.name, "Base Camp", CS_NAME_LEN) == 0,
       "rename the channel in use");
    CK(chan_set_name("") == 0, "an empty name is refused");
    CK(chan_set_name("A NAME LONGER THAN TWELVE") == 1 && strlen(chan_cur_name()) == CS_NAME_LEN, "a long name is cut to %u", CS_NAME_LEN);
    /* fill to 64, the 65th is refused */
    for (unsigned k = 0; k < CS_SLOTS && chan_count() < CS_SLOTS; k++) CK(chan_new() >= 0, "new");   /* bounded: a stale used map must FAIL, not hang */
    CK(chan_new() == -1 && g_cs_putfail == 0u, "★ 64 channels, the 65th is refused (fails %u)", g_cs_putfail);
}

static void t_chan_refusals(void)
{
    reset_all(); chan_host_reset(); radio_as_loaded(440000u, MODE_DMR); boot_channels();
    uint32_t v; cs_rec r;
    g_host_retune_refused = 1;
    CK(chan_select(0) == 0 && g_chan_idx == 7 && !settings_pending(SET_FREQ, &v) && g_dmr_cc == 3u,
       "★ a pairing being decided refuses the select, with NOTHING changed");
    g_host_retune_refused = 0;
    rec(0, &r); r.type = 1u; (void)chan_put(0, &r); g_host_mode_refused = 1;
    CK(chan_select(0) == 0 && g_chan_idx == 7, "★ ...and refuses leaving DMR");
    g_host_mode_refused = 0;
    rec(1, &r); r.rx_khz = r.tx_khz = 300000u; (void)chan_put(1, &r);
    CK(chan_select(1) == 0 && g_chan_idx == 7 && g_chan_khz == 440000u, "★ a channel outside this radio's bands is refused");
}

static void t_chan_wipe_and_wear(void)
{
    reset_all(); chan_host_reset(); radio_as_loaded(440000u, MODE_DMR); boot_channels();
    for (uint32_t i = 0; i < 300u; i++) {                 /* ~3 compactions of the 102-entry bank */
        menu_set(SET_COLOUR_CODE, i % 15u + 1u); settings_drain();
        CK(settings_save_all(0) == 1, "save %u", i);
    }
    cs_rec r;
    CK(rec(7, &r) && cs_cc_of(&r) == 299u % 15u + 1u && chan_count() == (unsigned)CH_NDEFAULTS && g_cs_putfail == 0u && g_hnv.compactions >= 3u,
       "★ 300 edits through compactions: the last edit stands, every channel kept (cc %u live %u compactions %u)", cs_cc_of(&r), chan_count(), g_hnv.compactions);
    CK(chan_store_wipe() == 1 && chan_count() == 0u, "★ the wipe deletes every channel");
    radio_as_loaded(440000u, MODE_DMR); boot_channels();
    CK(g_cs_migrated == 2u && chan_count() == (unsigned)CH_NDEFAULTS, "★ the next boot migrates fresh channels");
}

static void t_chan_console(void)
{
    reset_all(); chan_host_reset(); radio_as_loaded(440000u, MODE_DMR); boot_channels();
    /* the console's numbers are the screen's: channel n = slot n-1 (chanrec.h cs_no_of_slot / cs_slot_of_no) */
    char *a1[] = { "chan", "6" };            cmd_chan(2, a1); CK(g_chan_idx == 5, "★ #474 `chan 6` selects the screen's channel 6 = slot 5 (got slot %d)", g_chan_idx);
    char *z0[] = { "chan", "0" };            cmd_chan(2, z0); CK(g_chan_idx == 5, "★ #474 `chan 0` is not a channel (stays on slot 5, got %d)", g_chan_idx);
    char *z1[] = { "chan", "65" };           cmd_chan(2, z1); CK(g_chan_idx == 5, "★ #474 `chan 65` is past the last channel (got %d)", g_chan_idx);
    hout_reset(); char *a2[] = { "chan", "new" }; cmd_chan(2, a2); CK(g_chan_idx == CH_NDEFAULTS, "`chan new`");
    { char want[32]; snprintf(want, sizeof want, "new channel %u\n", (unsigned)CH_NDEFAULTS + 1u);
      CK(strstr(g_hout, want) != 0, "★ #474 `chan new` prints the new channel's NUMBER (%s): [%s]", want, g_hout); }
    char *a3[] = { "chan", "name", "Hill", "Top" }; cmd_chan(4, a3); CK(strcmp(chan_cur_name(), "Hill Top") == 0, "`chan name` keeps spaces");
    char *a4[] = { "chan", "del", "12" };    cmd_chan(3, a4); CK(chan_count() == (unsigned)CH_NDEFAULTS, "★ #474 `chan del 12` deletes the channel `chan new` made (slot 11)");
    char *a4z[] = { "chan", "del", "0" };    hout_reset(); cmd_chan(3, a4z); CK(strstr(g_hout, "REFUSED") != 0 && chan_count() == (unsigned)CH_NDEFAULTS, "★ #474 `chan del 0` is refused [%s]", g_hout);
    hout_reset(); char *a5[] = { "chan", "list" }; cmd_chan(2, a5);
    CK(strncmp(g_hout, "  1   ", 6) == 0 || strncmp(g_hout, " *1   ", 6) == 0, "★ #474 `chan list` numbers the first channel 1: [%.40s]", g_hout);
    char *a6[] = { "chan" };                 cmd_chan(1, a6);
    char *a7[] = { "chan", "64" };           cmd_chan(2, a7); CK(g_chan_idx != 63, "an empty slot (channel 64) is not selected");
}

/* ── The roster: the real phonebook.inc.c (store object NVO_PB) over the same NAND store, its NAME_ADVERT aired through the
 * real one keyer (ctl_xch.inc.c) and decoded with the real crypto — what is proven: a peer's asserted ID + name survive a
 * reboot (named, not present, not heard this boot); presence alone writes nothing; a changed name is saved once, 2 s later
 * and never mid-call; a DMR ID moved to another index unbinds the old one; a confirmed pairing clears the roster and the
 * store and queues a background advert after the linger (2 airings), `pb advert` a foreground one; the advert carries our
 * identity; the one label reads name / "ID n" / "Radio n"; and the main screen names the caller of a received call, else who
 * was heard last. */
#include "control.h"
#define MON_UNIT_IO       1
#define MON_UNIT_RADIO_ID 1
static volatile uint32_t k_ticks = 100000u;
static volatile int      k_started = 1;
static uint32_t g_menu_ms = 5000u;
static uint32_t g_boot_ms = 5000u;
static uint32_t g_pahot_seq, g_radio_dlv_ms;
static uint16_t g_cd_0d_tick;
#define g_cd_0d_n (g_cd_0d_tick++)
#define CTLB_MAX_MSG 120u
#define MON_UNIT_CTLBURSTTX 1
static unsigned g_pbtx; static uint8_t g_pbair[CTLB_MAX_MSG]; static unsigned g_pbair_len;
static int  ctlb_key_begin(void) { return 1; }
static void ctlb_key_end(void)   { }
static uint8_t ctlb_level_for(uint8_t step) { return pwr_ramp_level(0u, step); }
static int ctlb_tx_message_pl1(const uint8_t *m, unsigned l, uint32_t d, uint32_t src, int g, uint8_t pl1)
{ (void)d; (void)src; (void)g; (void)pl1; memcpy(g_pbair, m, l); g_pbair_len = l; g_pbtx++; k_ticks += 1300u; return 1; }
static int pair_low_power(void) { return 0; }   /* no pairing here: the keyer's hold never engages */
/* the engine's bulk send (#129): counted and forwarded to the send above */
static unsigned g_host_bulk_tx; static const struct ctlb_bulk_tail *g_host_bulk_last;
static int ctlb_tx_message_bulk(const uint8_t *m, unsigned l, uint32_t d, uint32_t s, int g, uint8_t pl1,
                                const struct ctlb_bulk_tail *bt)
{ g_host_bulk_tx++; g_host_bulk_last = bt; return ctlb_tx_message_pl1(m, l, d, s, g, pl1); }
static int ctlb_tx_frame(const uint8_t *m, unsigned l, uint32_t d, uint32_t s, int g, uint8_t pl1,
                         const struct ctlb_bulk_tail *bt, uint8_t ns, uint8_t air)
{ (void)ns; (void)air; return bt ? ctlb_tx_message_bulk(m, l, d, s, g, pl1, bt) : ctlb_tx_message_pl1(m, l, d, s, g, pl1); }
#include "ctl_xch.inc.c"
static uint8_t  g_hseed[32];
/* rtc_hop.inc.c ckey(): the channel key (aesfh_chan_key(root, key_net())). This host is one channel, so the key it seals and
 * opens under is the root itself — the per-channel derivation is crypto-core's (test_interop) and its wiring is
 * check_hop_slot's. */
static const uint8_t *ckey(void){ return g_hseed; }
static uint16_t g_my_idx = 1u;
static uint32_t g_hseq = 1000u;
static uint32_t ctl_next_seq(void) { return ++g_hseq; }
static int      g_pb_host_enc = 1;
static int      ctlm_seed_present(void) { return 1; }
static int      ctlm_enc_ready(void) { return g_pb_host_enc; }
static uint32_t rid_dmr_id(void) { return 1000001u; }
static int16_t  rssi_raw_rel(uint16_t r) { (void)r; return 0; }
static char *ui_u32(char *p, uint32_t v){ char t[12]; int n=0; if(!v){*p++='0';return p;}
    while(v){t[n++]=(char)('0'+(v%10u));v/=10u;} while(n)*p++=t[--n]; return p; }
/* the clock (rtc_hop.inc.c), with state: plausible, and an hour the test moves (#116's heard hours) */
#define PBH_T(h) (AESFH_PB_HOUR_EPOCH + (uint32_t)(h) * 3600u + 60u)
static uint32_t g_host_utc = PBH_T(8000u);
static int      g_host_clock_ok = 1;
static uint32_t rtc_read(void) { return g_host_utc; }
static int      rtc_plausible(void) { return g_host_clock_ok; }
#ifndef PB_SRC
#define PB_SRC "phonebook.inc.c"
#endif
#include PB_SRC

static void pb_host_reboot(void) { g_pb_ready = 0; g_pb_dirty = 0; g_pbh_dirty = 0; g_pb_caller = 0; hnv_reboot(); }   /* RAM gone, the chip kept */
static void pb_host_settle(void) { g_boot_ms += PB_SAVE_DEBOUNCE_MS + 1u; g_menu_ms += PB_SAVE_DEBOUNCE_MS + 1u; pb_service(); }
static const char *pb_host_label(uint16_t idx) { static char b[32]; char *q = pb_label(b, aesfh_pb_find(&g_pb, idx), 0); *q = 0; return b; }
static void t_pb_store(void)
{
    hnv_blank(); g_pb_ready = 0; g_pb_saves = g_pb_loaded = 0; g_tx_active = 0; g_pbh_dirty = 0; g_host_utc = PBH_T(8000u); g_host_clock_ok = 1;
    pb_note_heard(2u, 0x4000u); pb_learn(2u, 1000002u, "R-3C4D", 6);
    pb_note_heard(3u, 0x4000u); pb_learn(3u, 1000003u, "Hilltop", 7);
    pb_note_heard(4u, 0x4000u);                              /* present, nothing asserted: not stored */
    CK(g_pb_dirty && g_pb_saves == 0u, "★ a learned name is not written at once (the 2 s settle)");
    g_tx_active = 1; pb_host_settle();
    CK(g_pb_saves == 0u && g_pb_dirty, "★ never mid-call: a keyed PA holds the save");
    g_tx_active = 0; pb_host_settle();
    CK(g_pb_saves == 1u && !g_pb_dirty && g_pb_save_fail == 0u, "the settled roster is saved once (saves=%u)", g_pb_saves);
    { const uint32_t p0 = host_progs(), s0 = g_pb_saves;
      for (unsigned i = 0; i < 50u; i++) { pb_note_heard(2u, 0x4000u); pb_note_heard(3u, 0x4000u); pb_learn(2u, 1000002u, "R-3C4D", 6); pb_host_settle(); }
      CK(g_pb_saves == s0 && host_progs() == p0, "★ presence + the SAME identity again write NOTHING (saves +%u, programs +%u)",
         g_pb_saves - s0, host_progs() - p0); }
    pb_host_reboot();
    pb_init();
    { aesfh_pb_entry *a = aesfh_pb_find(&g_pb, 2u), *b = aesfh_pb_find(&g_pb, 3u), *u = aesfh_pb_find(&g_pb, 4u);
      CK(g_pb_loaded == 2u && a && b && a->dmr_id == 1000002u && !strcmp(pb_host_label(2u), "R-3C4D") && !strcmp(pb_host_label(3u), "Hilltop")
         && !a->present && !a->last_heard,
         "★ after a reboot both names are back — named, NOT present, not heard this boot (loaded=%u)", g_pb_loaded);
      CK(u && !u->named && !u->dmr_id && !u->present && u->heard_h == 8000u,
         "★ #116 the unasserted peer comes back only by its heard hour: unnamed, no ID, not present (%p)", (void *)u);
      CK(!(g_pb_air & 1u) && pb_name_for_dmrid(1000002u) && !strcmp(pb_name_for_dmrid(1000002u), "R-3C4D"),
         "a stored name labels a call from its DMR ID, marked as from the store"); }
    pb_learn(3u, 1000003u, "Ridge", 5);                      /* a rename: one save */
    pb_host_settle();
    pb_host_reboot(); pb_init();
    CK(!strcmp(pb_host_label(3u), "Ridge"), "★ a RENAME is saved and survives a reboot (%s)", pb_host_label(3u));
    pb_learn(7u, 1000002u, "R-3C4D", 6);                     /* that radio re-paired into another index */
    { const aesfh_pb_entry *o = aesfh_pb_find(&g_pb, 2u);
      CK(o && o->dmr_id == 0u && aesfh_pb_find_dmrid(&g_pb, 1000002u) == aesfh_pb_find(&g_pb, 7u),
         "★ a DMR ID is one radio: the index that held it before is unbound"); }
    pb_learn(9u, 0u, "", 0);
    CK(!aesfh_pb_find(&g_pb, 9u), "an empty identity (an older peer's tail-less message) learns nothing");
    for (uint16_t i = 20u; i < 20u + PB_STORE_N + 4u; i++) { g_menu_ms += 10u; pb_learn(i, 3000000u + i, "Peer", 4); }
    g_host_utc += 26u * 3600u;                               /* a day on: the heard hours of 2..4 no longer bring them back */
    pb_host_settle(); pb_host_reboot(); pb_init();
    CK(g_pb.n == PB_STORE_N && aesfh_pb_find(&g_pb, 20u + PB_STORE_N + 3u) && !aesfh_pb_find(&g_pb, 2u),
       "★ more named peers than fit: the %u most recently heard are kept (n=%u)", PB_STORE_N, g_pb.n);
}
/* #116 (operator 2026-12-02 "Keep ramping for unheard", "Store last-heard time"): the UTC hour a peer was last heard is
 * stamped on every authenticated message, stored once an hour at most (2 s settled, never mid-call), comes back after a
 * reboot (so a Radio Check still expects a member it has not heard since), is forgotten after a day, needs a clock, and a
 * new pairing clears it. */
static void t_pb_heard_hours(void)
{
    aesfh_pb_entry *e;
    hnv_blank(); g_pb_ready = 0; g_tx_active = 0; g_pbh_dirty = 0; g_host_clock_ok = 1; g_host_utc = PBH_T(8000u);
    g_pbh_saves = g_pbh_loaded = 0;
    pb_note_heard(5u, 0x4000u);                              /* heard, never named */
    e = aesfh_pb_find(&g_pb, 5u);
    CK(e && e->heard_h == 8000u && g_pbh_dirty && g_pbh_saves == 0u,
       "★ #116 a heard peer is stamped with the clock's hour; the store waits for the 2 s settle (h=%u)", e ? e->heard_h : 0u);
    g_tx_active = 1; pb_host_settle();
    CK(g_pbh_saves == 0u && g_pbh_dirty, "★ #116 never mid-call: a keyed PA holds the save");
    g_tx_active = 0; pb_host_settle();
    CK(g_pbh_saves == 1u && !g_pbh_dirty && g_pbh_save_fail == 0u, "#116 the hour is saved once settled (saves=%u)", g_pbh_saves);
    { const uint32_t p0 = host_progs(), s0 = g_pbh_saves;
      for (unsigned i = 0; i < 50u; i++) { g_host_utc += 60u; pb_note_heard(5u, 0x4000u); pb_host_settle(); }   /* 50 min */
      CK(g_pbh_saves == s0 && host_progs() == p0, "★ #116 heard again within the hour: NOTHING written (saves +%u, programs +%u)",
         g_pbh_saves - s0, host_progs() - p0);
      g_host_utc += 3600u; pb_note_heard(5u, 0x4000u); pb_host_settle();
      CK(g_pbh_saves == s0 + 1u, "★ #116 the next hour: one save (saves +%u)", g_pbh_saves - s0); }
    pb_host_reboot(); pb_init();
    e = aesfh_pb_find(&g_pb, 5u);
    CK(e && !e->present && !e->named && e->heard_h == 8001u && g_pbh_loaded == 1u && aesfh_pb_expected(e, pb_hour_now(), AESFH_PB_RECENT_H),
       "★ #116 after a reboot the peer is back by its hour: not present, but a Radio Check expects it (h=%u)", e ? e->heard_h : 0u);
    g_host_utc += 25u * 3600u; pb_host_reboot(); pb_init();
    CK(!aesfh_pb_find(&g_pb, 5u), "★ #116 a peer last heard over a day ago is not loaded");
    hnv_blank(); g_pb_ready = 0; g_pbh_dirty = 0; g_host_clock_ok = 0;
    pb_note_heard(6u, 0x4000u);
    e = aesfh_pb_find(&g_pb, 6u);
    CK(e && e->heard_h == 0u && !g_pbh_dirty, "#116 no clock: no hour stamped, nothing to store");
    g_host_clock_ok = 1;
    pb_note_heard(7u, 0x4000u); pb_host_settle();
    pb_clear(); pb_host_settle(); pb_host_reboot(); pb_init();
    CK(!aesfh_pb_find(&g_pb, 7u), "★ #116 a new pairing (pb_clear) takes the heard hours out of the store too");
}
static void t_pb_label_and_caller(void)
{
    hnv_blank(); g_pb_ready = 0; pb_init();
    pb_note_heard(2u, 0x4000u); pb_learn(2u, 1000002u, "R-3C4D", 6);
    pb_note_heard(5u, 0x4000u);
    { char b[32]; char *q;
      q = pb_label(b, 0, 1000002u); *q = 0; CK(!strcmp(b, "R-3C4D"), "label: a known caller by name (%s)", b);
      q = pb_label(b, 0, 2399999u); *q = 0; CK(!strcmp(b, "ID 2399999"), "★ label: an unknown caller by its DMR ID (%s)", b);
      q = pb_label(b, aesfh_pb_find(&g_pb, 5u), 0); *q = 0; CK(!strcmp(b, "Radio 5"), "label: unnamed and no ID -> its net index (%s)", b); }
    uint8_t heard = 9; uint32_t age = 0;
    g_menu_ms += 1000u; pb_note_caller(2399999u);
    const uint32_t call_m0 = g_menu_ms;
    g_menu_ms += 3000u;
    CK(!strcmp(pb_who(call_m0, &heard, &age) ? pb_who(call_m0, &heard, &age) : "", "ID 2399999"),
       "★ in a call: the panel names THIS call's caller, by ID when unnamed");
    CK(pb_who(g_menu_ms, &heard, &age) == 0, "a call whose LC has not arrived yet names nobody (\"Unknown radio\")");
    g_menu_ms += 120000u;
    { const char *w = pb_who(0u, &heard, &age);
      CK(w && !strcmp(w, "ID 2399999") && heard && age >= 120u && age <= 125u,
         "★ idle: the last heard is the last CALLER, with its age (%s, %u s)", w ? w : "-", age); }
    pb_note_heard(2u, 0x4000u);
    { const char *w = pb_who(0u, &heard, &age);
      CK(w && !strcmp(w, "R-3C4D") && age == 0u, "idle: a radio heard since on the control channel is newer (%s)", w ? w : "-"); }
}
static void t_pb_pair_and_advert(void)
{
    hnv_blank(); g_pb_ready = 0; pb_init();
    memset(g_xch, 0, sizeof g_xch); memset(g_xch_st, 0, sizeof g_xch_st); memset((void *)g_xch_req_pend, 0, sizeof g_xch_req_pend);
    for (unsigned i = 0; i < 32u; i++) g_hseed[i] = (uint8_t)(0x40u + i);
    g_mode = MODE_DMR; g_tx_active = 0; g_pbtx = 0;
    pb_note_heard(2u, 0x4000u); pb_learn(2u, 1000002u, "R-3C4D", 6); pb_host_settle();
    /* the joiner first, so the initiator's request below is the one left standing for the checks after it */
    pb_pair_confirmed(25000u, 0);
    { uint32_t jd = g_xch_req[XCH_NAME].delay_ms;
      pb_pair_confirmed(25000u, 1);
      uint32_t id = g_xch_req[XCH_NAME].delay_ms;
      /* both radios confirm within ~1 s: the joiner's 2 airings must start after the initiator's 2 (2 x ~1 s + gap + quiet) */
      CK(id == 25000u && jd >= id + 2u * 1000u + PB_ADVERT_GAP_MS + PB_PAIR_QUIET_MS,
         "★ #460 the two sides do not announce at the same instant: initiator after %u ms, joiner after %u ms "
         "(HW: both aired, neither heard)", id, jd); }
    CK(g_pb.n == 0u && g_pb_dirty, "★ a confirmed pairing clears the roster (a new net's indexes are other radios)");
    pb_host_settle(); pb_host_reboot(); pb_init();
    CK(g_pb.n == 0u, "★ ...and the store: the old net's names do not come back at the next boot (n=%u)", g_pb.n);
    CK(xch_busy(XCH_NAME) && g_xch_req[XCH_NAME].quiet_ms > 0u && g_xch_req[XCH_NAME].tries == 2u && g_xch_req[XCH_NAME].delay_ms == 25000u,
       "★ pairing's last step: a BACKGROUND advert, 2 airings, after the linger (quiet=%u tries=%u delay=%u)",
       g_xch_req[XCH_NAME].quiet_ms, g_xch_req[XCH_NAME].tries, g_xch_req[XCH_NAME].delay_ms);
    char *a[] = { "pb", "advert" }; cmd_pb(2, a);
    CK(xch_busy(XCH_NAME) && g_xch_req[XCH_NAME].quiet_ms == 0u && g_xch_req[XCH_NAME].tries == 1u && g_pbtx == 0u,
       "★ `pb advert` REQUESTS a FOREGROUND job — it keys nothing itself");
    xch_service();
    { uint16_t ai = 0; uint32_t aid = 0; char an[AESFH_PB_NAME]; uint8_t al = 0; char nm[AESFH_PB_NAME + 1]; rid_get_name(nm, sizeof nm);
      CK(g_pbtx == 1u && aesfh_name_open(g_pbair, g_pbair_len, g_hseed, &ai, &aid, an, &al, NULL) == 1 && ai == g_my_idx
         && aid == 1000001u && al == strlen(nm) && !memcmp(an, nm, al) && g_pb_adv_tx == 1u,
         "★ the one keyer airs it: our idx + DMR ID + name, opened with the net root (tx=%u)", g_pbtx); }
    g_pb_host_enc = 0; cmd_pb(2, a); xch_service();
    CK(g_pbtx == 1u && g_xch_st[XCH_NAME].buildnil == 1u, "★ no encrypted send possible (clock/role/counter): nothing aired");
    g_pb_host_enc = 1;
}

/* the joiner waits for the initiator: the joiner's held advert is released by hearing the initiator's — re-timed to
 * PB_JOIN_AFTER_HEARD_MS (past the initiator's second airing), once; the stagger stays the timeout; the initiator never
 * waits. Driven through the real pb_rx_ctl with a real advert opened by the real crypto. */
static void t_pb_join_waits_for_initiator(void)
{
    hnv_blank(); g_pb_ready = 0; pb_init();
    memset(g_xch, 0, sizeof g_xch); memset(g_xch_st, 0, sizeof g_xch_st); memset((void *)g_xch_req_pend, 0, sizeof g_xch_req_pend);
    for (unsigned i = 0; i < 32u; i++) g_hseed[i] = (uint8_t)(0x40u + i);
    g_mode = MODE_DMR; g_tx_active = 0; g_pbtx = 0;
    const uint16_t peer = (uint16_t)(g_my_idx ^ 1u);
    uint8_t m[96]; const size_t ml = aesfh_name_advert(m, g_hseed, peer, 7u, 1000002u, "INIT", 4u);
    pb_pair_confirmed(25000u, 0);                                              /* the JOINER */
    CK(g_pb_join_wait == 1u && g_xch_req[XCH_NAME].delay_ms == 25000u + PB_PAIR_STAGGER_MS,
       "★ #460 the joiner's advert is held, with the stagger as its timeout (wait=%u delay=%u)", g_pb_join_wait, g_xch_req[XCH_NAME].delay_ms);
    const uint32_t e0 = g_pb_join_early;
    CK(ml > 0u && pb_rx_ctl(AESFH_CT_NAME, peer, m, (unsigned)ml) == 1 && g_pb_adv_rx > 0u, "the initiator's advert is accepted");
    CK(g_pb_join_wait == 0u && g_pb_join_early == e0 + 1u && g_xch_req[XCH_NAME].delay_ms == PB_JOIN_AFTER_HEARD_MS
       && g_xch_req[XCH_NAME].tries == 2u && g_xch_req[XCH_NAME].quiet_ms > 0u,
       "★★ #460 HEARING the initiator releases ours %u ms later (got wait=%u delay=%u tries=%u)", PB_JOIN_AFTER_HEARD_MS,
       g_pb_join_wait, g_xch_req[XCH_NAME].delay_ms, g_xch_req[XCH_NAME].tries);
    CK(PB_JOIN_AFTER_HEARD_MS > PB_ADVERT_GAP_MS + 1000u, "★ ...past the initiator's second airing (gap %u + ~1 s)", PB_ADVERT_GAP_MS);
    { uint8_t m2[96]; const size_t l2 = aesfh_name_advert(m2, g_hseed, peer, 8u, 1000002u, "INIT", 4u);
      g_xch_req[XCH_NAME].delay_ms = 1u;                                     /* a marker: a second release would overwrite it */
      (void)pb_rx_ctl(AESFH_CT_NAME, peer, m2, (unsigned)l2);
      CK(g_pb_join_early == e0 + 1u && g_xch_req[XCH_NAME].delay_ms == 1u, "★ the initiator's SECOND airing releases nothing more"); }
    pb_pair_confirmed(25000u, 1);                                              /* the INITIATOR */
    { uint8_t m3[96]; const size_t l3 = aesfh_name_advert(m3, g_hseed, peer, 9u, 1000002u, "JOIN", 4u);
      (void)pb_rx_ctl(AESFH_CT_NAME, peer, m3, (unsigned)l3);
      CK(g_pb_join_wait == 0u && g_xch_req[XCH_NAME].delay_ms == 25000u, "★ the initiator never waits: the joiner's advert leaves its job (delay %u)",
         g_xch_req[XCH_NAME].delay_ms); }
    pb_pair_confirmed(25000u, 0);
    char *a[] = { "pb", "advert" }; cmd_pb(2, a);
    CK(g_pb_join_wait == 0u, "★ a console `pb advert` replaces the held job and drops the wait");
}

int main(void)
{
    t_store_pick(); t_torn_write(); t_roundtrip(); t_gps_persists(); t_bt_persists(); t_no_replay_of_side_effects();
    t_range_clamp(); t_old_versions_refused(); t_reject_bad_headers(); t_save_all(); t_save_without_menu();
    t_backlight_inverse(); t_wipe();
    t_save_lands_before_service();
    t_enc_save_in_call();
    t_sync_rowless_not_rejected();
    t_bfh_conceal();
    t_b2_switches(); t_clpark_retired();
    t_talk_permit();
    t_tx_leadin();
    t_enh_sound(); t_mic_gate();
    t_vocoder_stored();
    t_echo_replies_stored();
    t_chan_migrate(); t_chan_slot_for_net(); t_chan_select(); t_chan_edit_writeback(); t_chan_subaudio(); t_chan_txfreq(); t_chan_burstfh(); t_chan_fh(); t_plan_v1_upgrade(); t_plan_edit_left(); t_plan_base_copy(); t_plan_per_channel(); t_plan_wipe(); t_chan_getset(); t_chan_save_slot(); t_chan_debounce_ms(); t_chan_ptt_profile(); t_chan_leave_writeback(); t_chan_takeover(); t_chan_knob(); t_chan_knob_menu();
    t_chan_new_del_name(); t_chan_refusals(); t_chan_wipe_and_wear(); t_chan_console(); t_chan_bench_not_written();
    t_pb_store(); t_pb_heard_hours(); t_pb_label_and_caller(); t_pb_pair_and_advert(); t_pb_join_waits_for_initiator();
    CK(g_bus.n == 0, "★ #179 every g_bus span closed (depth %d)", g_bus.n);
    if (fails) { printf("settingsstorehost: %d FAILED\n", fails); return 1; }
    printf("settingsstorehost: all checks passed\n");
    return 0;
}

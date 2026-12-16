/* settings_store.inc.c — persistence for the menu shadow, and the one save chokepoint.
 *
 * Interface: settings_read_one() (the inverse of settings_apply_one: what is this setting right now?),
 * settings_sync_from_radio() (seed the shadow from the radio, on every menu open), prefs_load() at boot,
 * prefs_wipe() (`cfg wipe`), settings_save_all() (the one save: Menu Save, store-on-change, `cfg save`),
 * prefs_show_line() (`cfg show`). A save writes NAND.
 *
 * Why the shadow is seeded from the radio: settings_init() zeroes g_set.val[] and lifts MI_U32 entries to their tree
 * floor, so an unseeded menu would display a setting's default, not its actual value — and menu.inc.c seeds the
 * editor from menu_get(id), so opening "TX Power" on a radio running High Power would start the editor at the
 * default and a confirming keypress would silently change it. Every save also seeds first (prefs_save).
 *
 * Why one save chokepoint: every store (prefs, radio_cfg, radio_id, the channel record) must be written by every
 * save, or settings that were applied, shown and "saved" are lost at power-off.
 *
 * The medium: the prefs are one object (NVO_PREFS) of the NAND settings store (nvstore.h, bound in flash.inc.c): a
 * power-loss-safe append log in a region of stock's NAND. The store keeps the previous entry readable until the new
 * one has read back — proven at every chip operation by nvstorehost. The record's own magic / version / CRC check
 * and stock's load-time range clamp stay: a store entry is untrusted input.
 *
 * How stock does it: everything persists to the external SPI-NAND and nothing to backup registers (no reference to
 * the GD32 BKP block at 0x40006C00), as a dual-bank A/B swap, the two banks 0x20000 apart: erase the inactive bank,
 * program it in chunks, then a commit stamp (55 55 AA AA at bank+0x1FFFC) written last, so a torn write leaves the
 * old bank still stamped. The NAND store gives the same guarantee. This also copies stock's load-time range clamp: a
 * stored value out of its control's range is refused, never applied.
 *
 * The NAND writer (flash.inc.c fl_nand_prog_page / fl_nand_erase_block) is confined to the settings-store region
 * (nvregion.h), refused on an un-armed radio (no verified backup), and the chip is locked except inside one
 * operation: the same chip holds the irreplaceable per-radio factory calibration (0x02F60000 / 0x02F80000) and a
 * bad-block table in block 0 that the cal read path remaps through. The internal-flash pages that once held these
 * prefs are retired, erased once by nv_retired_erase_step (check_flash_map proves nothing defines them). */
#define MON_UNIT_SETSTORE 1
#include "txpower.h"   /* the Tx Power level range */
#ifndef MON_UNIT_SETAPPLY
#error "settings_store.inc.c must be included AFTER settings_apply.inc.c"
#endif

/* The one hardware seam is the store's nvs_get / nvs_put / nvs_del (flash.inc.c). settingsstorehost.c binds the same
 * three names to nvstore.h over the NAND chip model (nandsim.h), so this unit's save / load / wipe run there against
 * the real store, power cuts included. */
#define PREFS_MAGIC  0x46455250u          /* "PREF" little-endian: P=50 R=52 E=45 F=46 */
/* PREFS_VER: one format, no legacy readers. The record embeds val[PREFS_N_IDS] verbatim, so a new radio-wide setting
 * grows the struct and moves the crc field; the version is bumped with it, so an older record is refused on purpose
 * (counted in g_prefs_rejected) rather than by a CRC that happens to miss — the two look identical on the glass, and
 * only the first is a decision. A refused record needs no migration: the shadow is a cache of live radio state, not
 * the system of record, so the radio starts from its own state + defaults (settings_sync_from_radio), and a radio's
 * non-default menu fields are re-set after the flash. A migration would be more code, an untested path, and a second
 * way for the two representations to disagree.
 *
 * Rule for an id appended ahead of its stage: prefs_save writes 0 for an id that is not yet persistable, so every
 * record saved before the stage that wires it holds 0 there — and replay applies it the moment the id becomes
 * persistable. Its value 0 must therefore be its default (SET_TOT 0 = Off; SET_BANDWIDTH 0 = Wide, options ordered
 * for it) or out of range (SET_ANA_MIC 1..5: refused, counted). settingsapplyhost t_bandwidth proves the Band width
 * case. */
#define PREFS_VER    20u
/* The record holds the first PREFS_N_IDS settings, not SET__COUNT. Ids past it are channel fields (persisted in the
 * channel record, chanrec.h) or views (the Hop Plan page, the Hopping row), never prefs: settings_persistable refuses
 * every id >= PREFS_N_IDS, and settingsstorehost proves it. So a channel field or a view may append past it without
 * moving the layout; a radio-wide setting must go below PREFS_N_IDS with a PREFS_VER bump. */
#define PREFS_N_IDS  ((unsigned)SET_VOCODER + 1u)   /* the last radio-wide id */

typedef struct {
    uint32_t magic, ver;
    uint32_t val[PREFS_N_IDS];            /* the menu shadow's prefs ids, verbatim — no per-setting fields */
    uint32_t crc;
} prefs_cfg_t;                            /* 4 + 4 + 50*4 + 4 = 212 B — one NAND store object (nvstore.h NV_MAX 264) */

/* The tripwire promised above. Update the numbers together, deliberately. */
_Static_assert(PREFS_N_IDS == 50u, "PREFS_N_IDS changed: prefs_cfg_t's layout moved. Bump PREFS_VER "
                                   "and update this assert, having decided what old banks should do.");
/* SET__COUNT counts every id, the channel fields and views past PREFS_N_IDS included; none of those is ever stored by
 * number, so renumbering them moves no stored value. SET_ECHO_REPLIES sits in the layout slot SET_FH_BAND once held
 * (it had held 0 since Band Change moved to the plan); SET_FH_BAND is past PREFS_N_IDS. */
_Static_assert(SET__COUNT == 62, "SET__COUNT changed: an id past PREFS_N_IDS must be a CHANNEL field (never persistable); "
                                 "a radio-wide setting belongs below it, with a PREFS_VER bump.");

static uint32_t bpw_get_auto(void);   /* fwd: bandplan_wire.inc.c, same TU, included later */

static uint32_t g_prefs_saves, g_prefs_loaded, g_prefs_rejected, g_prefs_savefail;

/* ── the inverse of settings_apply_one: what is this setting right now? ─────────────────────────
 * Every case here mirrors one in settings_apply.inc.c. check_menu_setters.py requires the pair, so
 * a new control cannot be added with an apply and no read (the stale-shadow defect, in miniature). */

/* Inverse of setap_bl_ms. Note: not total — `bl <sec>` on the console can set a timeout the 4-entry
 * enum cannot name (BL_DEFAULT_S is 20 s, between "10S" and "30S"). Such a value maps to the
 * nearest representable, ties to the longer — the screen then names a timeout the radio is close
 * to, rather than one it is not. An exact-only inverse would report "Always" for 20 s, which is
 * simply false. */
static uint32_t setap_bl_idx(uint32_t ms)
{
    if (ms == 0u)      return 0u;         /* Always */
    if (ms <  20000u)  return 1u;         /* 10S */
    if (ms <= 45000u)  return 2u;         /* 30S — 20 s ties here, rounding to the longer */
    return 3u;                            /* 60S */
}

static int settings_read_one(uint8_t id, uint32_t *out)
{
    switch (id) {
    case SET_RADIO_ID:    *out = g_dmr_id & 0x00FFFFFFu;        return 1;
    case SET_SQUELCH:     *out = g_sql_lvl;                     return 1;
    case SET_BACKLIGHT:   *out = setap_bl_idx(g_bl_timeout_ms); return 1;
    case SET_BEEP:        *out = g_tone_on  ? 1u : 0u;          return 1;
    case SET_TX_POWER:    *out = g_ap_on ? PWR_SET_AUTO : (g_tx_pl > PWR_TURBO ? PWR_TURBO : g_tx_pl);   return 1;
    case SET_ENCRYPT:     *out = enc_operator() ? 1u : 0u;      return 1;   /* the user's, not the call's forced AES */
    case SET_COLOUR_CODE: *out = pair_keep_cc();                return 1;   /* the user's, not pairing's Cc 1 */
    case SET_TALKGROUP:   *out = g_dmr_tg & 0x00FFFFFFu;        return 1;
    case SET_CALL_TYPE:   *out = g_dmr_grp ? 1u : 0u;           return 1;
    case SET_PLAN_ADVERT: *out = bpw_get_auto();               return 1;
    case SET_ROGER:       *out = (uint32_t)g_roger_mode;        return 1;
    /* A pending deferral is the answer, not the device. If settings_service() has not run yet, the chosen value
     * lives in the defer table and the device still holds the old one. Reading the device here would make `cfg save`
     * immediately after a menu change persist the old volume — and that is not a rare race: the queue is FIFO, so
     * SET_VOLUME and ACT_SAVE drain in the same pass, always before the service runs. settingsstorehost's round-trip
     * test covers it. */
    case SET_VOLUME:      *out = g_setap_defer_pend[SET_VOLUME]
                                 ? g_setap_defer_val[SET_VOLUME] : hw_get_volume();
                          return 1;
    /* same rule as SET_VOLUME: a pending deferral is the answer, not the device. */
    case SET_MIC_GAIN:    *out = g_setap_defer_pend[SET_MIC_GAIN]
                                 ? g_setap_defer_val[SET_MIC_GAIN] : (uint32_t)g_mic_gain_lvl;
                          return 1;
    /* Enhance Sound: deferred like Mic Gain (a change held for a call is still the answer). Mic Gate: the setting,
     * never the bench's `mic gate <hex>` register override. */
    case SET_ENH_SOUND:   *out = g_setap_defer_pend[SET_ENH_SOUND]
                                 ? g_setap_defer_val[SET_ENH_SOUND] : (uint32_t)g_enh_sound;
                          return 1;
    case SET_VOCODER:    *out = g_voc_opt;                     return 1;   /* the stored setting */
#ifndef PREFS_FAULT_MICGATE_READS_OVERRIDE   /* R-C3: settingsstorehost t_mic_gate FAILS with it */
    case SET_MIC_GATE:    *out = g_micgate_on ? 1u : 0u;         return 1;
#else
    case SET_MIC_GATE:    *out = micgate_reg() ? 1u : 0u;        return 1;
#endif
    /* Explicit refusals, not a silent default — the intent lives in the code. */
    case SET_TIME_SYNC:   *out = g_ts_on ? 1u : 0u;              return 1;
    case SET_AUTO_SYNC:   *out = g_ts_auto;                      return 1;
    case SET_GPS:         *out = g_gps_on ? 1u : 0u;             return 1;
    case SET_SCREEN_FX:   *out = g_ui_fx;                        return 1;
    case SET_SMETER:      *out = g_smeter_mode;                  return 1;
    case SET_BT:          *out = g_bt_want;                      return 1;
    case SET_DMR_TS:      *out = (pair_keep_ts() == 2u) ? 1u : 0u; return 1;   /* the user's slot */
    case SET_STE:         *out = g_ste;                          return 1;
    case SET_FH_EN:       *out = g_fh_enabled ? 1u : 0u;         return 1;   /* the FH master enable */
    case SET_BANDWIDTH:   *out = g_ana_wide ? 0u : 1u;            return 1;   /* 0 Wide (default), 1 Narrow */
    case SET_TOT:         *out = (g_hw_tot_ms % 30000u == 0u && g_hw_tot_ms <= 240000u) ? g_hw_tot_ms / 30000u : 0u; return 1;
    case SET_ANA_MIC:     *out = (uint32_t)(g_ana_mic < 5u ? g_ana_mic : 2u) + 1u; return 1;   /* shown 1..5 */
    case SET_MODE:        *out = (pair_keep_mode() == MODE_ANALOG) ? 1u : 0u; return 1;
    case SET_FREQ:        *out = g_chan_khz ? g_chan_khz : g_cur_khz; return 1; /* the channel, not a hop */
    case SET_KEY_PF1S: case SET_KEY_PF1L: case SET_KEY_PF2S: case SET_KEY_PF2L: case SET_KEY_TOPS: case SET_KEY_TOPL:
    case SET_KEY_P1S:  case SET_KEY_P1L:  case SET_KEY_P2S:  case SET_KEY_P2L: {   /* Key Func */
        int k, sl; if (!menu_kf_of(id, &k, &sl)) return 0;
        *out = g_kf_idx[k][sl];                                  return 1; }
    case SET_CLEAR_RX:    *out = g_rx_clear_stock ? 1u : 0u;     return 1;   /* (the retired SET_PAIR_CODE slot) */
    /* the user's setting, never the live value: a bench run's `hop burst conceal` override (bfh_conceal_of) must
     * not be read into the shadow and saved. */
#ifndef PREFS_FAULT_CONCEAL_READS_LIVE   /* R-C3: settingsstorehost t_bfh_conceal FAILS with it */
    case SET_BFH_CONCEAL: *out = g_bfh_conceal ? 1u : 0u;        return 1;
#else
    case SET_BFH_CONCEAL: *out = bfh_conceal_of(g_bfh_conceal, g_bfh_conceal_ovr); return 1;
#endif
    /* the settings, never the live value: a bench run's `dmr2 nibguard` / `ptt busy` override must not be saved. */
    case SET_ECHO_REPLIES: *out = g_echo_replies ? 0u : 1u;      return 1;   /* the setting (0 = On) */
#ifndef PREFS_FAULT_SWITCH_READS_LIVE    /* R-C3: settingsstorehost t_b2_switches FAILS with it */
    case SET_RX_NIBGUARD: *out = g_rx_nibguard ? 1u : 0u;        return 1;
    case SET_PTT_BUSY:    *out = g_ptt_busy ? 1u : 0u;           return 1;
    case SET_TALK_PERMIT: *out = g_talk_permit;                  return 1;
    case SET_TX_LEADIN:   *out = g_tx_leadin;                    return 1;   /* the setting, not `hw slotgate` */
#else
    case SET_RX_NIBGUARD: *out = bfh_flag_of(g_rx_nibguard, g_rx_nibguard_ovr); return 1;
    case SET_PTT_BUSY:    *out = bfh_flag_of(g_ptt_busy, g_ptt_busy_ovr);       return 1;
    case SET_TALK_PERMIT: *out = bfh_value_of(g_talk_permit, g_talk_permit_ovr); return 1;
    case SET_TX_LEADIN:   *out = bfh_value_of(g_tx_leadin, g_tx_leadin_ovr);     return 1;
#endif
    case SET_TX_TONE:     *out = g_sa_tx;                        return 1;   /* the channel's TCDT */
    case SET_RX_TONE:     *out = g_sa_rx;                        return 1;   /* the channel's RCDT */
    case SET_SQ_MODE:     *out = g_sa_sq_tone;                   return 1;   /* 0 Carrier, 1 CTC/DCS */
#ifndef PREFS_FAULT_BFH_READS_OVERRIDE   /* R-C3: settingsstorehost t_chan_burstfh FAILS when the bench override is read (and stored) */
    case SET_BURST_FH:    *out = g_bfh_set;                      return 1;   /* the channel's, not the override */
#else
    case SET_BURST_FH:    *out = bfh_cur_of(g_bfh_set, g_bfh_ovr); return 1;
#endif
    case SET_FH_MODE:     *out = g_fh_enabled ? 1u + (uint32_t)g_bfh_set : 0u; return 1;   /* Off / Slow / Burst N */
    case SET_PLAN_SEL: case SET_PLAN_BASE: case SET_PLAN_STEP: case SET_PLAN_COUNT: case SET_PLAN_ON: case SET_FH_BAND:
                          return plan_menu_read(id, out);                     /* the Hop Plan page: the plan as it is */
    case SET_TX_FREQ:     *out = cs_tx_of(g_chan_khz ? g_chan_khz : g_cur_khz, g_chan_khz, g_chan_txoff_khz); return 1;
    case SET_RADIO_NAME:  return 0;       /* MI_TEXT: menu_get_text/rid_get_name own it */
    default:              return 0;
    }
}

/* Which settings may be written to the store and replayed at boot. The bar is not "does it have a value" but "is
 * replaying it at power-on harmless" — an action such as a pairing join has a value and must never be replayed.
 * The channel owns Tx Power, Encrypt, Colour Code, Talk Group, Call Type, Time Slot and Band width once the channel
 * store holds channels (channels.inc.c); until it does — the one boot that migrates them into it — prefs still
 * replays them, so the migration copies the user's values; after it, they are written to the channel by the one
 * save (settings_save_all -> chan_writeback) and nowhere else. One store per field (P1). */
static int chan_store_live(void);   /* fwd: channels.inc.c, included later */
static int chan_writeback(int all);   /* fwd: channels.inc.c — the user's edits (all = `cfg save`: every field) */
static int chan_state_flush(void);     /* fwd: channels.inc.c — the selected slot */
static int settings_persistable(uint8_t id)
{
#ifndef PREFS_FAULT_TONES_IN_PREFS   /* R-C3: settingsstorehost t_chan_subaudio FAILS without it (pre-migration window) */
    if (id >= PREFS_N_IDS) return 0;   /* past the record's layout: a channel-record field (see PREFS_N_IDS) */
#endif
#ifndef PREFS_FAULT_CHAN_FIELDS_IN_PREFS   /* R-C3: per-channel ids persist in prefs again -> settingsstorehost FAILS */
    /* Mode and Frequency were never prefs (radio_cfg held them until the store; now the channel does): a replay of their
     * zero would retune the boot to 0 kHz */
    if (set_is_chan_field(id)) return id != SET_MODE && id != SET_FREQ && !chan_store_live();
#endif
    switch (id) {
    case SET_RADIO_ID: case SET_SQUELCH: case SET_TX_POWER:  case SET_BEEP:
    case SET_BACKLIGHT: case SET_ENCRYPT: case SET_COLOUR_CODE:
    /* Auto-advert persists: it is a policy about whether this radio may transmit unprompted, and a policy that
     * silently reverts on every reboot is worse than none — the user would believe it was still on. */
    case SET_PLAN_ADVERT:
    case SET_TALKGROUP: case SET_CALL_TYPE: case SET_ROGER:
        return 1;
    case SET_VOLUME:     return 0;        /* the knob owns it: a replayed value is undone by its first poll */
    case SET_TIME_SYNC:  return 1;        /* replayed: it has a driver */
    case SET_AUTO_SYNC:  return 1;        /* a policy about unprompted TX — must not revert */
    case SET_GPS:        return 1;        /* replay stages the 0x1F re-send (settings_service) */
    case SET_SCREEN_FX:  return 1;        /* a display preference — replaying it is inert */
    case SET_SMETER:     return 1;        /* a display preference — replaying it is inert */
    case SET_BT:         return 1;        /* replay sets the want; bt_service powers the module after its probe */
    case SET_FH_BAND:    return 0;        /* not a pref: the channel's plan carries it (past PREFS_N_IDS) */
    case SET_DMR_TS:     return 1;        /* a net setting, like Cc: must not revert on reboot */
    case SET_STE:        return 1;        /* a preference — replaying it is a variable write */
    case SET_MIC_GAIN:   return 1;        /* an audio preference; replay stages it */
#ifndef PREFS_FAULT_ENH_NOT_STORED       /* R-C3: settingsstorehost t_enh_sound / t_mic_gate FAIL with it */
    case SET_ENH_SOUND: case SET_MIC_GATE:
                         return 1;        /* audio preferences; replay defers the profile send / writes the variable */
#endif
#ifndef PREFS_FAULT_VOC_NOT_STORED       /* R-C3: settingsstorehost t_vocoder_stored FAILS with it */
    case SET_VOCODER:    return 1;        /* an audio preference; replay is a variable write (the next key sends it) */
#endif
    case SET_ANA_MIC:    return 1;        /* an audio preference; replay is a variable write */
    case SET_BANDWIDTH:  return 1;        /* a net setting, like Cc: must not revert on reboot */
    case SET_TOT:        return 1;        /* a safety limit — must not revert on reboot */
    case SET_KEY_PF1S: case SET_KEY_PF1L: case SET_KEY_PF2S: case SET_KEY_PF2L: case SET_KEY_TOPS: case SET_KEY_TOPL:
    case SET_KEY_P1S:  case SET_KEY_P1L:  case SET_KEY_P2S:  case SET_KEY_P2L:
                         return 1;        /* key bindings — replaying them is a variable write */
    case SET_FH_EN:      return 0;        /* a channel field: the channel record holds it (cc byte bit 5) — one store */
    case SET_MODE:       return 0;        /* radio_cfg's mode owns it (store-on-change calls radio_cfg_save_settings) */
    case SET_FREQ:       return 0;        /* radio_cfg's khz owns it (= g_chan_khz) */
    case SET_RADIO_NAME: return 0;        /* text — RID_CFG owns it */
    case SET_CLEAR_RX:   return 1;        /* a user choice; replay is a variable write (re-arm at the next call) */
#ifndef PREFS_FAULT_CONCEAL_NOT_STORED   /* R-C3: settingsstorehost t_bfh_conceal FAILS with it */
    case SET_BFH_CONCEAL: return 1;       /* a user choice (Security > Hop Conceal); replay is a variable write */
#endif
#ifndef PREFS_FAULT_ECHO_NOT_STORED      /* R-C3: settingsstorehost t_echo_replies FAILS with it */
    case SET_ECHO_REPLIES: return 1;      /* a user choice (Keys & PTT > Range Replies); replay is a variable write */
#endif
#ifndef PREFS_FAULT_SWITCH_NOT_STORED    /* R-C3: settingsstorehost t_b2_switches FAILS with it */
    case SET_RX_NIBGUARD: case SET_PTT_BUSY: case SET_TALK_PERMIT: case SET_TX_LEADIN:
                          return 1;   /* user choices; replay is a variable write */
#endif
    /* SET_BFH_CLPARK (Hopping > Carrier Park) was retired 2026-12-14 (#70): not stored, so the default's 0 below */
#ifdef PREFS_FAULT_RETIRED_STORED        /* R-C3: settingsstorehost t_clpark_retired FAILS with it */
    case SET_BFH_CLPARK: return 1;
#endif
    case SET_PLAN_SEL: case SET_PLAN_BASE: case SET_PLAN_STEP: case SET_PLAN_COUNT: case SET_PLAN_ON:
                         return 0;        /* views of the band plan: it stores itself (NVO_BPS) */
    case SET_FH_MODE:    return 0;        /* a view of the channel's Freq Hop + Burst FH */
    case SET_TX_FREQ:
    case SET_TX_TONE: case SET_RX_TONE: case SET_SQ_MODE:
    case SET_BURST_FH:
                         return 0;        /* channel fields: the channel record holds them (and the guard above) */
    default:             return 0;
    }
}

/* Seed the shadow from what the radio is actually doing. Called on every menu open, so a value
 * changed from the console (`sql`, `bl`, `vol`) is never displayed stale — and, more importantly,
 * never becomes the editor's starting point. Out-of-range values are left at the tree default and
 * counted rather than clamped: the control genuinely cannot represent them. */
static void settings_sync_from_radio(void)
{
    unsigned i;
    for (i = 1; i < SET__COUNT; i++) {
        uint32_t v;
        const menu_item *it;
        if (!settings_read_one((uint8_t)i, &v)) continue;
        it = set_bounds((uint8_t)i);
        /* a setting with no menu row (SET_VOLUME: the knob owns it) has no control to misrepresent, so there is
         * nothing to reject: its shadow takes the radio's value (otherwise every menu open would count it
         * out-of-range, and that counter would never read 0 on a healthy radio). */
#ifndef PREFS_FAULT_ROWLESS_REJECTED     /* R-C3: count the row-less read as out-of-range again -> settingsstorehost FAILS */
        if (!it)                       { g_set.val[i] = v; continue; }
#endif
        if (it && set_in_range(it, v)) g_set.val[i] = v;
        else                           g_prefs_rejected++;
    }
}

/* ── the store (one NAND object) ──────────────────────────────────────────────────────────────────── */
static uint32_t prefs_crc(const prefs_cfg_t *p)
{ return dfu_crc32((const uint8_t*)p, (uint32_t)((const uint8_t*)&p->crc - (const uint8_t*)p)); }

static int prefs_valid(const prefs_cfg_t *p)
#ifndef PREFS_FAULT_NO_CRC               /* R-C3: a record with a bad CRC accepted -> settingsstorehost FAILS */
{ return p->magic == PREFS_MAGIC && p->ver == PREFS_VER && prefs_crc(p) == p->crc; }
#else
{ return p->magic == PREFS_MAGIC && p->ver == PREFS_VER; }
#endif

/* The stored record into *out: 1 = present AND valid (magic, this version, its CRC); 0 = none, or not this build's. */
static int prefs_stored(prefs_cfg_t *out)
{
    return nvs_get(NVO_PREFS, PREFS_VER, out, sizeof *out) && prefs_valid(out);
}

static int prefs_save(void)   /* 1 = the record reads back what was written */
{
    prefs_cfg_t c;
    /* Seed first, always. g_set.val[] is only populated by menu edits, and settings_init() zeroes it on first menu
     * open — so a `cfg save` from the console on a radio whose menu was never opened would otherwise write zeroes
     * over every setting. Syncing here makes the save correct from every caller. Cheap: a few variable reads. */
    settings_sync_from_radio();
    unsigned i;
    for (i = 0; i < sizeof c; i++) ((uint8_t*)&c)[i] = 0;   /* no uninitialised padding into the store */
    c.magic = PREFS_MAGIC; c.ver = PREFS_VER;
    for (i = 0; i < PREFS_N_IDS; i++)
        c.val[i] = settings_persistable((uint8_t)i) ? g_set.val[i] : 0u;
    c.crc = prefs_crc(&c);
    g_prefs_saves++;
    /* a torn or refused write is a failed save, never "saved": the store reads every entry back (nv_put), and a
     * failure keeps the previous record the stored one. An unchanged record is no write at all (no wear). */
    if (!nvs_put(NVO_PREFS, PREFS_VER, &c, sizeof c)) { g_prefs_savefail++; return 0; }
    return 1;
}

/* Restore at boot. A missing or corrupt record leaves whatever settings_sync_from_radio() seeded, so a first boot on
 * an empty store behaves as a radio with no saved settings. */
static void prefs_load(void)
{
    prefs_cfg_t pr; const prefs_cfg_t *p = &pr;
    unsigned i;
    if (!prefs_stored(&pr)) return;
    for (i = 1; i < PREFS_N_IDS; i++) {
        const menu_item *it;
        set_cmd c;
        uint32_t v = p->val[i];
        if (!settings_persistable((uint8_t)i)) continue;
        it = set_bounds((uint8_t)i);
        if (!it || !set_in_range(it, v)) { g_prefs_rejected++; continue; }  /* stock's clamp */
        g_set.val[i] = v;
        c.kind = SETQ_SET; c.id = (uint8_t)i; c.val = v;
        settings_apply_one(&c);        /* variable writes only — safe before any device is up */
    }
    g_prefs_loaded = 1;
}

/* Delete the record. Reached from `cfg wipe`, whose promise is "defaults apply next boot": a radio handed on must
 * not keep the previous owner's settings (Encrypt=On with the seed zeroed). */
static int prefs_wipe(void)   /* 1 only when no record still loads */
{
    prefs_cfg_t c;
    const int ok = nvs_del(NVO_PREFS);
    g_prefs_loaded = 0;
#ifdef PREFS_FAULT_WIPE_NO_VERDICT       /* R-C3: a wipe that did not land reads as wiped -> settingsstorehost FAILS */
    (void)ok; (void)c;
    return 1;
#else
    return ok && !prefs_stored(&c);      /* a refused / failed delete leaves the record: the wipe did NOT happen */
#endif
}

/* The one save chokepoint. Menu `Save`, store-on-change and console `cfg save` all land here, so the stores can never
 * drift apart. Adding a store means adding a line here, not remembering to call it from two places. */
static int settings_save_all(int live_key)   /* 1 only when every store reads back */
{
    int ok = prefs_save();                 /* the menu shadow                                  */
    /* freq / mode / enc / cc / power — the key as stored, unless this is the console's provisioning `cfg save` */
    ok &= live_key ? radio_cfg_save() : radio_cfg_save_settings();
    ok &= rid_write_cfg((const char*)0);   /* name kept; writes the dmr_id/tg/grp shadows       */
#ifndef CHAN_FAULT_NO_SAVE_WRITEBACK   /* R-C3: settingsstorehost t_chan_edit_writeback FAILS without it */
    ok &= chan_writeback(live_key);        /* the channel in use: the user's edits; `cfg save` = every field */
#endif
#ifndef CHAN_FAULT_SAVE_NO_SLOT   /* R-C3: settingsstorehost t_chan_save_slot FAILS without it */
    ok &= chan_state_flush();              /* the selected slot as well */
#endif
    return ok;
}

/* One line appended to `cfg show` (radio_cfg.inc.c forward-declares this) — the bench needs to see that a save
 * actually reached the store. */
static void prefs_show_line(void)
{
    prefs_cfg_t p;
    puts_("  PREFS: ");
    if (!prefs_stored(&p)) { puts_("none/invalid (defaults in use)\n"); return; }
    puts_("stored (nand)");
    puts_(" loaded-at-boot="); puts_(g_prefs_loaded ? "yes" : "no");
    puts_(" saves="); putdec(g_prefs_saves); puts_(" readback-failed="); putdec(g_prefs_savefail);
    puts_(" out-of-range="); putdec(g_prefs_rejected);
    /* the apply counters: "I changed it in the menu and nothing happened" is a real bench question and these are
     * its answer: `ok` counts an apply that reached a driver, `deferred` one that went to settings_service() for
     * device work, `text` the MI_TEXT chokepoint. */
    puts_("\n  APPLY: ok="); putdec(g_setap_ok);
    puts_(" deferred=");      putdec(g_setap_deferred);
    puts_(" auto-saves="); putdec(g_setap_autosaves); if (g_setap_autosave) puts_("(one PENDING)");
    puts_(" saves-after-call="); putdec(g_setap_save_late); if (g_setap_save_held) puts_("(one HELD)");
    puts_(" save-failed="); putdec(g_setap_save_failed);
    puts_(" text=");          putdec(g_settext_ok);
    puts_(" unimpl=");        putdec(g_setap_unimpl);
    if(g_setap_view_dropped){ puts_(" views-dropped="); putdec(g_setap_view_dropped); }   /* after the menu closed */
    puts_("\n");
}

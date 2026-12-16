/* channels.inc.c — amalgamation unit (#included by main.c after settings_store.inc.c, before ui_tick.inc.c): memory
 * channels — 64 editable channel records, selected by the knob, the menu and the console — plus the channel-knob
 * (rotary encoder PC8/PC9) decode and the selected-slot persistence.
 *
 * The store: the channels and the selected slot are objects of the NAND settings store (nvstore.h, bound in
 * flash.inc.c): 8 objects CHAN0..7 of 8 slots each (a used-slot map + 8 records, 260 B) and CH (the slot). The
 * record format is in chanrec.h. An empty store gets the default channels below (chan_migrate).
 *
 * The model (stock's memory-channel model): a channel carries stock's Chan Set fields — Channel Type (DMR/FM), Rx
 * Freq, Tx Freq, Tx Power, Band width, Colour Code, Time Slot, Talk Group, Call Type, Digi Encrypt, the CTC/DCS tones,
 * Freq Hop / Burst FH and a Name. Selecting one applies all of them; changing any of those settings changes the
 * channel in use, which the one save (settings_save_all: store-on-change, the menu, `cfg save`) writes back.
 * Everything else (Squelch, Mic Level, keys, display...) is radio-wide, as in stock's Radio Set.
 *
 * One store per field (P1). Once the channel store holds records, the per-channel fields are no longer replayed from
 * prefs (settings_persistable). radio_cfg (the seed's record) and RID_CFG still carry khz/mode/enc/cc/pl and tg/grp
 * in their layouts, but the selected channel is applied after them at boot and wins; they are the one-time migration
 * input (chan_migrate) and nothing reads them as the channel afterwards.
 *
 * Threads: the console thread is the store's only writer (chan_service, the settings drain, `chan`); the EXTI encoder
 * ISR only queues steps (g_chan_pending, or the menu's counters while it is open).
 *
 * Dependencies (earlier amalgamation units): rf_tune / rf_ana_rx_entry / bp_band_of (rf, bandplan), the settings
 * chokepoint (settings.inc.c, settings_apply.inc.c, settings_store.inc.c), pairing's refusals (pair_wire.inc.c), the
 * RAM-resident FMC primitives (mcuflash.inc.c), dfu_crc32, lcd + DSH helpers, cfg_in_pu. Included after all of
 * those. */
#include "chanrec.h"

/* ===================== the store: 8 NAND objects of 8 slots =====================
 * A group object = a used-slot map + 8 records. g_chan_used mirrors every group's map (read once at boot, kept by every write),
 * so "which slots hold a channel" never touches the NAND. A record is read from its group's object each time (one page load,
 * ~0.3 ms — the Channels list reads its visible rows each 30 ms UI tick); no RAM copy is kept: the MSP floor needs the RAM.
 * The console thread is the store's only writer, and its only reader after boot. */
#define CHG_PER     8u
#define CHG_VER     1u
typedef struct { uint32_t used; cs_rec r[CHG_PER]; } chan_grp_t;            /* 4 + 8*32 = 260 B */
_Static_assert(CS_SLOTS == NVO_NCHAN * CHG_PER, "the 64 slots are the 8 CHAN objects");
_Static_assert(sizeof(chan_grp_t) <= NV_MAX, "a channel group is one store object");
static uint64_t g_chan_used = 0u;           /* bit s: slot s holds a record                             */
static uint8_t  g_cs_scanned = 0u;
static int      g_chan_idx = 0;             /* the channel in use (slot 0..63)                         */
static char     g_chan_name[CS_NAME_LEN + 1];   /* its name, for the screen                           */
static uint32_t g_cs_writes = 0u, g_cs_putfail = 0u, g_cs_migrated = 0u;

/* group gi into *g; a group not stored (or not readable, or not this build's format) is EMPTY */
static void chan_grp(uint32_t gi, chan_grp_t *g){
    if(!nvs_get(NVO_CHAN0 + gi, CHG_VER, g, sizeof *g)) for(unsigned i = 0; i < sizeof *g; i++) ((uint8_t *)g)[i] = 0;
    g->used &= (1u << CHG_PER) - 1u;
}
/* store group gi (an empty one is deleted); the used map follows a write that committed, and only then */
static int chan_grp_put(uint32_t gi, const chan_grp_t *g){
    const int ok = g->used ? nvs_put(NVO_CHAN0 + gi, CHG_VER, g, sizeof *g) : nvs_del(NVO_CHAN0 + gi);
#ifndef CHAN_FAULT_USED_STALE   /* R-C3: settingsstorehost t_chan_new_del_name FAILS when the used map does not follow the write */
    if(ok) g_chan_used = (g_chan_used & ~((uint64_t)0xFFu << (gi * CHG_PER))) | ((uint64_t)g->used << (gi * CHG_PER));
#endif
    return ok;
}
static void chan_store_scan(void){
    chan_grp_t g;
    g_chan_used = 0u;
    for(uint32_t gi = 0; gi < NVO_NCHAN; gi++){ chan_grp(gi, &g); g_chan_used |= (uint64_t)g.used << (gi * CHG_PER); }
    g_cs_scanned = 1u;
}
static int chan_used(int s){ return s >= 0 && s < (int)CS_SLOTS && ((g_chan_used >> s) & 1u); }
static unsigned chan_count(void){ unsigned n = 0; for(int s = 0; s < (int)CS_SLOTS; s++) n += (unsigned)chan_used(s); return n; }
/* 1 = the store holds channels (settings_store.inc.c: the per-channel ids stop replaying from prefs once it does) */
static int chan_store_live(void){ if(!g_cs_scanned) chan_store_scan(); return g_chan_used != 0u; }
static int chan_get(int slot, cs_rec *r){
    if(!chan_used(slot)) return 0;
    chan_grp_t g; chan_grp((uint32_t)slot / CHG_PER, &g);
    if(!((g.used >> ((uint32_t)slot % CHG_PER)) & 1u)) return 0;   /* the store no longer holds it (unreadable since the scan) */
    *r = g.r[(uint32_t)slot % CHG_PER];
    return 1;
}
/* The channel a plan for channel net `net` belongs to on this radio — net = (Rx kHz << 4) | Colour Code, hop_net()'s
 * identity (the one a channel's key and plan adverts are tied to): `prefer` when it is a DMR channel of that net, else
 * the lowest-numbered DMR channel of it, else `prefer` (no channel of it here). A joiner files the net's plan by it
 * (bandplan_wire.inc.c, #114; operator 2026-12-02 "Same freq + CC channel"). */
static int chan_slot_for_net(uint32_t net, int prefer){
    cs_rec r;
#ifndef CHAN_FAULT_NET_PREFER_ONLY   /* R-C3: bpwrxhost t_join_files_by_net FAILS (the plan stays on the channel in use) */
    if(chan_get(prefer, &r) && !r.type && ((r.rx_khz << 4) | cs_cc_of(&r)) == net) return prefer;
    for(int s = 0; s < (int)CS_SLOTS; s++)
        if(chan_get(s, &r) && !r.type && ((r.rx_khz << 4) | cs_cc_of(&r)) == net) return s;
#else
    (void)r; (void)net;
#endif
    return prefer;
}
/* write (r) or delete (r = 0) one slot: its group read, changed, stored. 1 = committed and read back. */
static int chan_slot_put(int slot, const cs_rec *r){
    if(slot < 0 || slot >= (int)CS_SLOTS) return 0;
    const uint32_t gi = (uint32_t)slot / CHG_PER, k = (uint32_t)slot % CHG_PER;
    chan_grp_t g; chan_grp(gi, &g);
    if(r){ g.r[k] = *r; g.used |= 1u << k; }
    else { for(unsigned i = 0; i < sizeof g.r[k]; i++) ((uint8_t *)&g.r[k])[i] = 0; g.used &= ~(1u << k); }
    g_cs_writes++;
    const int ok = chan_grp_put(gi, &g);
    if(!ok) g_cs_putfail++;                 /* E-0403 noted by the store (b = the group's object id) */
    return ok;
}
static int chan_put(int slot, const cs_rec *r){ return chan_slot_put(slot, r); }
static void chan_name_cache(void){
    cs_rec r; unsigned i = 0;
    if(chan_get(g_chan_idx, &r)) for(; i < CS_NAME_LEN && r.name[i]; i++) g_chan_name[i] = r.name[i];
    g_chan_name[i] = 0;
}
static const char *chan_cur_name(void){ return g_chan_name; }   /* ui_tick.inc.c: the main screen's channel line */
static int chan_cur_slot(void){ return g_chan_idx; }            /* the menu's Delete (settings_apply.inc.c) and the list's '*' */
/* a channel's number (glass + console) = cs_no_of_slot (chanrec.h, the one conversion) */
static int chan_cur_no(void){ return chan_used(g_chan_idx) ? (int)cs_no_of_slot(g_chan_idx) : 0; }   /* 0 = none */

/* ===================== the migration's defaults — the bench channels ===================== */
/* Bench-only / dummy-load test frequencies on every AT1846S band (encryption / FH are restricted on amateur bands —
 * FCC Part 97; bench into a dummy load only, per the project charter). Keep the order: a stored slot names the same
 * channel. */
static const struct { const char *name; uint32_t khz; } CH_DEFAULTS[] = {
    { "VHF 145.500", 145500 }, { "VHF 145.000", 145000 }, { "VHF 144.000", 144000 }, { "VHF 136.000", 136000 },
    { "VHF 174.000", 174000 }, { "UHF 433.000", 433000 }, { "UHF 430.000", 430000 }, { "UHF 440.000", 440000 },
    { "UHF 446.000", 446000 }, { "UHF 400.000", 400000 }, { "UHF 470.000", 470000 },
};
#define CH_NDEFAULTS ((int)(sizeof CH_DEFAULTS / sizeof CH_DEFAULTS[0]))

/* ===================== the selected slot — store object NVO_CH =====================
 * ver 2 = a channel-store slot. */
#define CH_MAGIC    0x4E414843u          /* "CHAN" (LE) */
#define CH_VER      2u
typedef struct { uint32_t magic, ver, idx, crc; } ch_cfg_t;   /* 16 B = 4 words, no pad */
static uint32_t ch_cfg_crc(const ch_cfg_t *c){
    return dfu_crc32((const uint8_t*)c, (uint32_t)((const uint8_t*)&c->crc - (const uint8_t*)c));
}
static int chan_state_stored(void){   /* the stored slot, or -1 */
    ch_cfg_t f;
    if(nvs_get(NVO_CH, CH_VER, &f, sizeof f) && f.magic==CH_MAGIC && f.ver==CH_VER && ch_cfg_crc(&f)==f.crc && f.idx < CS_SLOTS) return (int)f.idx;
    return -1;
}
static uint32_t g_chan_save_failed = 0u;   /* saves that did not commit (`chan` prints it) */
static void chan_state_save(int idx){
    ch_cfg_t c; c.magic=CH_MAGIC; c.ver=CH_VER; c.idx=(uint32_t)idx; c.crc=ch_cfg_crc(&c);
    /* read it back (R-C2): the store does (nv_put), and a failure is counted here and captured there (E-0403) */
    if(!nvs_put(NVO_CH, CH_VER, &c, sizeof c)) g_chan_save_failed++;
}
/* Debounced persist: mark dirty on a channel change; write only after the slot is stable 2 s, so spinning the knob
 * does not wear the store. ~1 write per settled change. 2 s of real time (the uptime ms, SETAP_NOW_MS: g_boot_ms,
 * the SysTick count) — not a count of tick passes, which drop every millisecond the console is busy and leave the
 * settle unbounded. The one save (`cfg save`, the menu) writes it at once (chan_state_flush); this is the knob /
 * list / `chan <n>` path with no save after it. */
static int      g_chan_dirty = 0;
static uint32_t g_chan_dirty_ms = 0;   /* SETAP_NOW_MS() when the selection last changed */
static uint8_t  g_chan_held_noted = 0; /* this settled change was counted as held past a call */
#ifdef CHAN_FAULT_DEBOUNCE_COUNTS_PASSES
static uint32_t g_chan_stable_ms = 0;  /* R-C3: a per-pass counter -> settingsstorehost t_chan_debounce_ms FAILS */
#endif
#define CH_PERSIST_DEBOUNCE_MS 2000u
static void chan_mark_dirty(void){ g_chan_dirty = 1; g_chan_dirty_ms = SETAP_NOW_MS(); g_chan_held_noted = 0;
#ifdef CHAN_FAULT_DEBOUNCE_COUNTS_PASSES
    g_chan_stable_ms = 0;
#endif
}

/* ===================== the channel in use, as a record =====================
 * The live value of a per-channel setting: a deferral the settings service has not performed yet is the answer (the
 * SET_VOLUME rule, settings_store.inc.c), else the user's value — pairing's take-over reads back the user's Cc /
 * slot / mode (pair_keep_*), not the ones it borrowed. One reader for the record, the menu and prefs (R-U1). */
static uint32_t chan_live(uint8_t id){ uint32_t v = 0; if(settings_pending(id, &v)) return v; (void)settings_read_one(id, &v); return v; }
/* Which fields the user edited — the only ones a save or a channel switch writes back. The settings drain marks a
 * field when it applies a user SETQ_SET of it (the menu, and the console's menu_set paths); nothing else does: the
 * bench's `rf freq` / `hw mode` / power prep, pairing's take-over and hop retunes change the radio, never the
 * record (written back whole, a bench teardown's `rf freq 440000` would land in the channel in use at the next
 * switch). `cfg save` (an explicit "remember the current settings") still writes every field (chan_writeback(1)).
 * One bit per field: */
#define CHF_FREQ   0x001u
#define CHF_MODE   0x002u
#define CHF_POWER  0x004u
#define CHF_CC     0x008u
#define CHF_TG     0x010u
#define CHF_TS     0x020u
#define CHF_GROUP  0x040u
#define CHF_ENC    0x080u
#define CHF_BW     0x100u
#define CHF_TXT    0x200u                       /* TCDT */
#define CHF_RXT    0x400u                       /* RCDT */
#define CHF_SQM    0x800u                       /* Squelch mode */
#define CHF_TXF    0x1000u                      /* Tx Freq (the FM split) */
#define CHF_BFH    0x2000u                      /* Burst FH */
/* 0x4000 was Hop Bands (retired: a channel's own plan is its bands, bandplan_chan.inc.c); the record's bit 4 is kept
 * as stored — the base copy's input — and no edit writes it. */
#define CHF_FH     0x4000u   /* Freq Hop (the cc byte's bit 5) */
#define CHF_ALL    0x7FFFu
static uint16_t g_chan_edits;                   /* fields edited since the channel in use was last written / selected */
static uint16_t chan_field_bit(uint8_t id){
    switch(id){
    case SET_FREQ: return CHF_FREQ;   case SET_MODE: return CHF_MODE;       case SET_TX_POWER: return CHF_POWER;
    case SET_COLOUR_CODE: return CHF_CC; case SET_TALKGROUP: return CHF_TG; case SET_DMR_TS: return CHF_TS;
    case SET_CALL_TYPE: return CHF_GROUP; case SET_ENCRYPT: return CHF_ENC; case SET_BANDWIDTH: return CHF_BW;
    case SET_TX_TONE: return CHF_TXT;     case SET_RX_TONE: return CHF_RXT;  case SET_SQ_MODE: return CHF_SQM;
    case SET_TX_FREQ: return CHF_TXF;     case SET_BURST_FH: return CHF_BFH;   case SET_FH_EN: return CHF_FH;
    case SET_FH_MODE: return CHF_FH | CHF_BFH;                             /* the Hopping row writes both */
    default: return 0u;
    }
}
static void chan_edit_mark(uint8_t id){ g_chan_edits |= chan_field_bit(id); }   /* settings_apply.inc.c settings_drain */
/* The record the channel in use would store: the stored one (its name, tones and every field not in `fields`) with the
 * `fields` taken from the radio's live values. */
static void chan_rec_live(cs_rec *r, uint16_t fields){
    cs_rec cur;
    if(!chan_get(g_chan_idx, &cur)) for(unsigned i = 0; i < sizeof cur; i++) ((uint8_t *)&cur)[i] = 0;
    *r = cur;                                       /* keeps the name and every field not in `fields` */
    /* the TX is stored absolute (tx_khz) but lives as the offset (g_chan_txoff_khz): rx + offset, so a receive edit
     * carries the split with it (stock: Rx Freq keeps the offset) and a Tx Freq edit moves only the TX */
    if(fields & (CHF_FREQ | CHF_TXF)){
        r->rx_khz = chan_live(SET_FREQ);
#ifndef CHAN_FAULT_TXF_NOT_WRITTEN   /* R-C3: settingsstorehost t_chan_txfreq FAILS without it (the split is never stored) */
        r->tx_khz = (uint32_t)((int32_t)r->rx_khz + g_chan_txoff_khz);
#else
        r->tx_khz = r->rx_khz;
#endif
    }
    if(fields & CHF_MODE)  r->type  = (uint8_t)(chan_live(SET_MODE) ? 1u : 0u);
    if(fields & CHF_POWER) r->power = (uint8_t)chan_live(SET_TX_POWER);
    if(fields & CHF_CC)    cs_set_cc(r, chan_live(SET_COLOUR_CODE));                  /* low nibble only */
    if(fields & CHF_TG)    r->tg    = chan_live(SET_TALKGROUP) & 0x00FFFFFFu;
    if(fields & CHF_TS)    r->flags = (uint8_t)((r->flags & ~CS_F_TS2)    | (chan_live(SET_DMR_TS) == 1u ? CS_F_TS2 : 0u));
    if(fields & CHF_GROUP) r->flags = (uint8_t)((r->flags & ~CS_F_GROUP)  | (chan_live(SET_CALL_TYPE) ? CS_F_GROUP : 0u));
    if(fields & CHF_ENC)   r->flags = (uint8_t)((r->flags & ~CS_F_ENC)    | (chan_live(SET_ENCRYPT) ? CS_F_ENC : 0u));
    if(fields & CHF_BW)    r->flags = (uint8_t)((r->flags & ~CS_F_NARROW) | (chan_live(SET_BANDWIDTH) == 1u ? CS_F_NARROW : 0u));
#ifndef CHAN_FAULT_TONES_NOT_WRITTEN   /* R-C3: settingsstorehost t_chan_subaudio FAILS without it */
    if(fields & CHF_TXT)   r->tx_tone = sa_valid(chan_live(SET_TX_TONE));
    if(fields & CHF_RXT)   r->rx_tone = sa_valid(chan_live(SET_RX_TONE));
    if(fields & CHF_SQM)   r->flags = (uint8_t)((r->flags & ~CS_F_SQTONE) | (chan_live(SET_SQ_MODE) ? CS_F_SQTONE : 0u));
#endif
#ifndef CHAN_FAULT_BFH_NOT_WRITTEN   /* R-C3: settingsstorehost t_chan_burstfh FAILS without it */
    if(fields & CHF_BFH)   r->flags = (uint8_t)((r->flags & ~CS_F_BFH_MASK) | ((cs_bfh_valid(chan_live(SET_BURST_FH)) << CS_F_BFH_SHIFT) & CS_F_BFH_MASK));
#endif
#ifndef CHAN_FAULT_FH_NOT_WRITTEN    /* R-C3: settingsstorehost t_chan_fh FAILS without it */
    if(fields & CHF_FH)    cs_set_fh(r, chan_live(SET_FH_EN));                         /* the cc byte's bit 5 */
#endif
}
/* The write-back. Store the user's edits to the channel in use (only the fields edited — g_chan_edits — or every
 * field when `all`: `cfg save`); no write when nothing changed. Called by the one save (settings_save_all) and
 * before a channel switch. 1 = stored or unchanged. A store with no record for the slot (a just-wiped store) has
 * nothing to update: the next boot's migration takes the live values. */
static int chan_writeback(int all){
#ifdef CHAN_FAULT_WRITEBACK_ALL   /* R-C3: write the whole live state back again -> settingsstorehost t_chan_bench_not_written FAILS */
    all = 1;
#endif
    const uint16_t fields = all ? (uint16_t)CHF_ALL : g_chan_edits;
    if(!chan_store_live() || !fields) return 1;
    cs_rec now, was;
    if(!chan_get(g_chan_idx, &was)) return 1;
    chan_rec_live(&now, fields);
    const uint8_t *a = (const uint8_t *)&now, *b = (const uint8_t *)&was;
    unsigned i = 0; while(i < sizeof now && a[i] == b[i]) i++;
    if(i == sizeof now){ g_chan_edits = 0u; return 1; }
    if(!chan_put(g_chan_idx, &now)) return 0;       /* the edits stay marked: the next save retries them */
    g_chan_edits = 0u;
    return 1;
}
/* radio_cfg.inc.c's wipe: the channels go with the seed and the menu settings (a radio handed on must not keep the old
 * owner's Encrypt=On channels). 1 = neither bank still loads. The next boot migrates fresh channels from the defaults. */
static int chan_store_wipe(void){
    int ok = nvs_del(NVO_CH);
    for(uint32_t gi = 0; gi < NVO_NCHAN; gi++) ok &= nvs_del(NVO_CHAN0 + gi);
    chan_store_scan();
    return ok && !g_chan_used;
}

/* The one channel setter — `rf freq` (console), a channel select and the menu's Frequency row all land here (R-U1),
 * so the stored channel (g_chan_khz) and the tune cannot disagree. FM takes stock's whole analog receive entry, DMR
 * the retune + the band's receive map on a DSP-split crossing. tune_now = 0 (the menu): while a hop plan is running
 * in DMR the hop owns the tune — the channel is stored and becomes the tune when Freq Hop goes off (g_chan_retune).
 * tune_now = 1 (console): tune at once. Returns 1 = locked (or stored under a running hop), 0 = no lock, -1 =
 * refused (a pairing is being decided, pair_retune_refused): nothing stored, nothing tuned. Band policy is the
 * caller's. Caller holds g_bus.
 * DMR: the retune, then the destination band's receive map when it crossed the 300 MHz DSP split
 * (dmr_rx_band_landed — the rule the cal span's restore, the console sweep and the pairing park follow). Stock's
 * receive entry runs the map on every channel entry, digital included (rf.inc.c digital_rx_at1846_fork). A bare
 * retune keeps the other band's 0x33/0x34 words, and every later comparator reads the band from g_cur_khz, which the
 * retune has already moved — so nothing would put it right until the next full arm: a UHF call after a VHF run
 * decoded ~83 % instead of ~99 % (n=4). */
#if !defined(MON_HOST_BUILD)   /* the host tests count calls to it through settingshost_chan_stubs.h's stub */
static int radio_set_channel_khz(uint32_t khz, int tune_now){
    if(pair_retune_refused(khz)) return -1;
    g_chan_khz = khz;
    if(!tune_now && g_mode != MODE_ANALOG && hop_N()){
        /* the channel's frequency (and its net — frequency + colour code) picks the hopset (the channel's own plan),
         * and the hop owns the tune, so nothing else moves the radio onto it: without this the radio would stay on
         * the old band until the next 8 s dwell edge, deaf to its new net. Invalidating the landing makes the next FH
         * tick re-land on the new set at once (a same-band channel re-lands where it already is). */
#ifndef CHAN_FAULT_FREQ_NO_RELAND   /* fault injection (R-C3): no re-land; check_bandplan fails */
        g_fh_last_ctr = 0xFFFFFFFFu;
#endif
        return 1;
    }
    if(g_mode == MODE_ANALOG){ rf_ana_rx_entry(khz); return rf_pll_locked(); }
    const uint32_t from = g_cur_khz;
    const int lk = rf_tune(khz);
    dmr_rx_band_landed(from);
    return lk;
}
#endif

/* One field through the menu's own apply (settings_apply_one, R-U1); its shadow follows on success. */
static int chan_apply_field(uint8_t id, uint32_t v){
    set_cmd c; c.kind = SETQ_SET; c.id = id; c.val = v;
    if(settings_apply_one(&c) != SETAP_OK) return 0;
    g_set.val[id] = v;
    return 1;
}
/* The one channel select — the knob, the menu (ACT_CHAN_SELECT), the Channels list and `chan <n>`. Refused, with
 * nothing changed, mid-call (the mode/retune rule, settings_service), outside this radio's bands, or while a pairing
 * is being decided (its refusals, asked first). The channel being left is written back, then every field is applied
 * through the menu's apply: the variables now, the device transitions (mode, frequency, band width) as the settings
 * service's deferrals — mode before frequency (id order), so a switch to FM is one analog entry on the new channel.
 * 1 = applied. */
static int chan_select(int slot){
    cs_rec r;
    if(!chan_get(slot, &r)) return 0;
    if(SETAP_RADIO_BUSY()){ ui_notify(UI_WARN, "BUSY - AFTER THE CALL"); return 0; }
    if(!bp_band_of(r.rx_khz)){ ui_notify(UI_WARN, "CHANNEL NOT ALLOWED"); return 0; }
    const uint32_t cur_fm = chan_live(SET_MODE), want_fm = r.type ? 1u : 0u;
    if(pair_retune_refused(r.rx_khz)) return 0;
    if(want_fm && !cur_fm && pair_mode_change_refused(MODE_ANALOG)) return 0;
#ifndef CHAN_FAULT_NO_LEAVE_WRITEBACK   /* R-C3: settingsstorehost t_chan_leave_writeback FAILS without it */
    if(slot != g_chan_idx && !chan_writeback(0)) ui_notify(UI_WARN, "CHANNEL NOT SAVED");
#endif
    g_chan_idx = slot; chan_name_cache();
    g_chan_gen++;                                    /* an open menu edit was the old channel's: menu_edit_drop_stale */
    g_chan_edits = 0u;                               /* the edits belonged to the channel left (written, or said) */
    chan_mark_dirty();                               /* debounce: persist the slot once it settles (2 s, real time) */
    (void)chan_apply_field(SET_TX_POWER,    r.power);
    (void)chan_apply_field(SET_COLOUR_CODE, cs_cc_of(&r));
    (void)chan_apply_field(SET_DMR_TS,      (r.flags & CS_F_TS2) ? 1u : 0u);
    (void)chan_apply_field(SET_TALKGROUP,   r.tg ? r.tg : DMR_ID_MIN);
    (void)chan_apply_field(SET_CALL_TYPE,   (r.flags & CS_F_GROUP) ? 1u : 0u);
    (void)chan_apply_field(SET_ENCRYPT,     (r.flags & CS_F_ENC) ? 1u : 0u);
#ifndef CHAN_FAULT_PLAN_NOT_SELECTED   /* R-C3: settingsstorehost t_plan_per_channel FAILS without it */
    /* the channel's own hop plan (or its base copy) becomes the hopset — variable writes + NAND reads, before the
     * deferred retune below re-lands the hop (radio_set_channel_khz). Unsaved RAM plan edits belonged to the channel
     * left, so they are saved into its slot first (plan_menu_leave), not carried onto this one. */
#ifndef CHAN_FAULT_PLAN_EDIT_CARRIED   /* R-C3: settingsstorehost t_plan_edit_left FAILS */
    plan_menu_leave();
#endif
    if(bpc_select(slot, r.rx_khz, cs_hb_of(&r)) < 0) ui_notify(UI_WARN, "FH PLAN REFUSED");
    plan_menu_entered();
#endif
#ifndef CHAN_FAULT_BFH_NOT_APPLIED   /* R-C3: settingsstorehost t_chan_burstfh FAILS without it */
    (void)chan_apply_field(SET_BURST_FH,    cs_bfh_of(&r));   /* a variable (the burst engine reads it) */
#endif
#ifndef CHAN_FAULT_FH_NOT_APPLIED    /* R-C3: settingsstorehost t_chan_fh FAILS without it */
    (void)chan_apply_field(SET_FH_EN,       cs_fh_of(&r));    /* a variable; Off retunes home */
#endif
    /* Band width: only an FM radio staying in FM needs its live re-entry (rf_bandwidth_live, deferred); entering FM,
     * the mode entry reads g_ana_wide, and in DMR it is inert until then — so those set the variable and shadow only
     * (no wasted entry). */
    const uint32_t narrow = (r.flags & CS_F_NARROW) ? 1u : 0u;
    if(narrow != chan_live(SET_BANDWIDTH)){
        if(want_fm && cur_fm) (void)chan_apply_field(SET_BANDWIDTH, narrow);
        else { g_ana_wide = (uint8_t)(narrow == 0u); g_set.val[SET_BANDWIDTH] = narrow; }
    }
    /* The sub-audio. TCDT and Squelch mode are variables (read at the key / by the poll). RCDT is the receive entry's:
     * only an FM radio staying on the same FM frequency needs its live re-entry; a mode entry or a retune runs the
     * entry anyway (it reads g_sa_rx), and DMR is inert until then — the Band width pattern, no wasted entry. */
#ifndef CHAN_FAULT_TXOFF_NOT_APPLIED   /* R-C3: settingsstorehost t_chan_txfreq FAILS without it */
    /* the split: a variable (the next FM key reads it) — the record's TX as an offset from its RX; 0 = simplex */
    g_chan_txoff_khz = r.tx_khz ? (int32_t)r.tx_khz - (int32_t)r.rx_khz : 0;
    g_set.val[SET_TX_FREQ] = r.tx_khz ? r.tx_khz : r.rx_khz;
#endif
#ifndef CHAN_FAULT_TONES_NOT_APPLIED   /* R-C3: settingsstorehost t_chan_subaudio FAILS without it */
    (void)chan_apply_field(SET_TX_TONE, sa_valid(r.tx_tone));
    (void)chan_apply_field(SET_SQ_MODE, (r.flags & CS_F_SQTONE) ? 1u : 0u);
    {   const uint16_t rxt = sa_valid(r.rx_tone);
        if(rxt != g_sa_rx){
            if(want_fm && cur_fm && r.rx_khz == g_chan_khz) (void)chan_apply_field(SET_RX_TONE, rxt);
            else { g_sa_rx = rxt; g_set.val[SET_RX_TONE] = rxt; }
        }
    }
#endif
    if(want_fm != cur_fm){
        g_chan_khz = r.rx_khz; g_set.val[SET_FREQ] = r.rx_khz;   /* the mode entry tunes the channel */
        (void)chan_apply_field(SET_MODE, want_fm);
        if(!want_fm) (void)chan_apply_field(SET_FREQ, r.rx_khz);  /* into DMR: retune after the entry */
    } else if(r.rx_khz != g_chan_khz){
        (void)chan_apply_field(SET_FREQ, r.rx_khz);
    }
    return 1;
}
/* Print one channel (console). */
static void chan_show_rec(int slot, const cs_rec *r){
    puts_(slot == g_chan_idx ? " *" : "  "); putdec(cs_no_of_slot(slot)); puts_(cs_no_of_slot(slot) < 10u ? "   " : "  ");
    for(unsigned i = 0; i < CS_NAME_LEN; i++) putc_(i < CS_NAME_LEN && r->name[i] ? r->name[i] : ' ');
    putc_(' '); putdec(r->rx_khz / 1000u); putc_('.');
    { uint32_t f = r->rx_khz % 1000u; putc_('0'+(char)(f/100)); putc_('0'+(char)((f/10)%10)); putc_('0'+(char)(f%10)); }
    puts_(r->type ? "  FM " : "  DMR"); puts_("  pwr="); putdec(r->power);
    if(r->type){ char t[8];
                 puts_((r->flags & CS_F_NARROW) ? " Narrow" : " Wide");
                 if(r->tx_khz && r->tx_khz != r->rx_khz){   /* the split, as the Tx Freq row shows it */
                     uint32_t f = r->tx_khz % 1000u; puts_(" tx="); putdec(r->tx_khz / 1000u); putc_('.');
                     putc_('0'+(char)(f/100)); putc_('0'+(char)((f/10)%10)); putc_('0'+(char)(f%10)); }
                 puts_(" T"); puts_(sa_label(t, sa_valid(r->tx_tone))); puts_(" R"); puts_(sa_label(t, sa_valid(r->rx_tone)));
                 puts_((r->flags & CS_F_SQTONE) ? " sq=CTC/DCS" : " sq=carrier"); }
    else { puts_(" Cc"); putdec(cs_cc_of(r)); puts_(" TS"); putdec((r->flags & CS_F_TS2) ? 2u : 1u);
           puts_((r->flags & CS_F_GROUP) ? " TG " : " PC "); putdec(r->tg); puts_((r->flags & CS_F_ENC) ? " ENC" : " clear");
           if(cs_bfh_of(r)){ puts_(" bfh="); putdec(BFH_EVERY[cs_bfh_of(r) - 1u]); }   /* Burst FH every N */
           if(!cs_fh_of(r)) puts_(" fh=off"); }                                          /* On is the default: unsaid */
    putc_('\n');
}
#if !defined(MON_HOST_BUILD)   /* its one caller is `cfg show` (radio_cfg.inc.c), which the host builds do not compile */
/* `cfg show`'s FLASH freq / mode / enc / cc / pwr = the channel in use, read from the store — that record is what the
 * radio boots with (chan_boot_apply wins). radio_cfg's own copies of those fields are migration input only and follow
 * the live state at a settings save, not at a channel switch, and the bench tools read FLASH as "what the radio boots
 * with". Prints the five fields (+ the slot) and returns 1; 0 = no live store / no record for the slot -> the caller
 * prints radio_cfg's. Gate: check_flash_map. pwr = the menu's Tx Power index (5 = Auto), as `chan list` prints it. */
static int chan_flash_show(void){
    cs_rec r;
    if(!chan_store_live() || !chan_get(g_chan_idx, &r)) return 0;
    puts_("freq="); putdec(r.rx_khz); puts_("kHz mode="); puts_(mon_mode_name(r.type ? MODE_ANALOG : MODE_DMR));
    puts_(" enc="); puts_((r.flags & CS_F_ENC) ? "AES" : "CLEAR");
    puts_(" cc="); putdec(cs_cc_of(&r));
    puts_(" pwr="); putdec(r.power);
    puts_(" chan="); putdec(cs_no_of_slot(g_chan_idx));   /* the screen's number */
    return 1;
}
#endif
/* The next live slot from the channel in use, in direction dir (+1/-1), wrapping. -1 = none other. */
static int chan_next(int dir){
    for(int k = 1; k < (int)CS_SLOTS; k++){
        int s = (g_chan_idx + dir * k + (int)CS_SLOTS * 2) % (int)CS_SLOTS;
        if(chan_used(s)) return s;
    }
    return -1;
}
static void chan_step(int dir){ int s = chan_next(dir); if(s >= 0) (void)chan_select(s); }

/* ===================== encoder decode (PC8/PC9 quadrature) — stock's, exactly =====================
 * Stock (D878 v400):
 *   init: PC8 input pull-up (mode 0x48); EXTI line 8 <- port C; EXTI_Init line 0x100, mode interrupt, trigger 0x10 =
 *         rising and falling; NVIC IRQ 0x17 (EXTI5_9). PC9 is not an interrupt source — stock's line 9 is PA9, a
 *         different input.
 *   ISR:  line 8 pending -> read PC9 and PC8; flag "equal" = (PC9 == PC8), flag "differ" = !that; clear line 8.
 *   act:  one key event per flag (0x12 "equal", 0x11 "differ").
 * One step per PC8 edge, its direction = PC9's level against PC8's at that edge; a PC9 edge does nothing. Direction:
 * "differ" = +1 (the gray sequence 00,01,11,10 counted +1). The steps queue in g_chan_pending (±8, as the UP/DOWN
 * keys' do) for chan_service on the console thread.
 * Do not go back to walking the full gray sequence on both lines and stepping every 2 transitions: each step then
 * depends on every transition being seen, in order, and one lost or merged transition (an edge serviced after the
 * other pin had also moved, or chatter at a detent) shifts the phase or costs the click. Note: this adopts stock's
 * mechanism (R-R1) without a measured root cause — `chan` prints enc-isr and the steps each way, so an in-hand turn
 * can be counted afterwards (plug the USB in without rebooting). Host test: settingsstorehost t_chan_knob + three
 * mutants. */
static volatile int8_t g_chan_pending = 0;   /* the EXTI ISR writes it; chan_service takes it */
#include "menuknob.h"                       /* in the menu a detent is the menu's */
static volatile uint32_t g_enc_isr = 0;      /* line-8 ISR entries = PC8 edges seen — proves the vector, like g_slotgate_isr */
static volatile uint32_t g_enc_up = 0, g_enc_dn = 0;   /* steps queued each way since boot (R-M1: read twice, report the delta) */
/* One PC8 edge -> one step (stock's ISR). Pure: settingsstorehost drives it with pin levels. */
static void chan_enc_edge(unsigned pc8, unsigned pc9){
#ifndef CHAN_FAULT_ENC_DIR_FLIPPED   /* R-C3: settingsstorehost t_chan_knob FAILS when the direction is inverted */
    const int up = ((pc8 ^ pc9) & 1u) != 0u;
#else
    const int up = ((pc8 ^ pc9) & 1u) == 0u;
#endif
    if(up){ g_enc_up++; } else { g_enc_dn++; }
#ifndef CHAN_FAULT_KNOB_IGNORES_MENU   /* R-C3: settingsstorehost t_chan_knob_menu FAILS (a detent in the menu changes the channel) */
    if(g_menu_knob_on){ if(up) g_menu_knob_up++; else g_menu_knob_dn++; return; }
#endif
    if(up){ if(g_chan_pending <  8) g_chan_pending++; }
    else  { if(g_chan_pending > -8) g_chan_pending--; }
}
/* The ISR's decision from the EXTI pending word and GPIOC's IDR: a line-8 (PC8) edge — rising OR falling — is a step;
 * nothing else is. Split from the vector so the host test runs the code the ISR runs. */
static void chan_enc_isr_body(uint32_t pend, uint32_t idr){
#ifndef CHAN_FAULT_ENC_PC9_STEPS     /* R-C3: a PC9 edge stepping too = two steps a click (the old decode's two-line trigger) */
    if(!(pend & (1u<<8))) return;
#else
    if(!(pend & (3u<<8))) return;
#endif
#ifdef CHAN_FAULT_ENC_RISING_ONLY    /* R-C3: the common "count rising A" decode = one step per two clicks */
    if(!((idr >> 8) & 1u)) return;
#endif
    g_enc_isr++;
    if(!g_rf_ready) return;          /* need RF up to tune on a change (unchanged) */
    bl_activity();                   /* turning the knob is user activity: it wakes the screen */
    chan_enc_edge((idr >> 8) & 1u, (idr >> 9) & 1u);
}
#if !defined(MON_HOST_BUILD)   /* the GPIO / EXTI / NVIC half; the host build stubs chan_enc_exti_init (below) */
#define AFIO_EXTISS2  REG(0x40010010u)       /* EXTI line source select, lines 8..11 */
/* Lines 5..9 share one vector; only line 8 is enabled (as stock), so only line 8 can be pending from here. Cleared
 * first (write-1-to-clear) so an edge arriving during the handler is not lost; other lines are left untouched. */
void EXTI5_9_IRQHandler(void){
    const uint32_t pend = EXTI_PD & (1u<<8);
    if(pend){ EXTI_PD = pend; chan_enc_isr_body(pend, REG(0x40011008u)); }   /* GPIOC IDR: PC8 and PC9 in one read */
}
static void chan_enc_exti_init(void){
    static uint8_t done = 0;
    if(done) return;
    RCU_APB2EN |= (1u<<0);                                        /* AFIO clock — required for EXTISS */
    AFIO_EXTISS2 = (AFIO_EXTISS2 & ~0xFu) | 0x2u;                 /* EXTI line 8 <- port C (as stock) */
    EXTI_RTEN |= (1u<<8); EXTI_FTEN |= (1u<<8);                   /* stock trigger 0x10: BOTH edges of PC8 */
    EXTI_PD    = (1u<<8);                                         /* discard anything latched while configuring */
    /* Without this the line is configured, vectored and NVIC-enabled but still masked at the EXTI (`chan` would read
     * enc-isr=0 after a turn — the counter that proves the vector, not the behaviour). */
    EXTI_INTEN |= (1u<<8);
    /* Priority 0x80 — BELOW the slot gate's 0x40 on purpose: a channel knob has no business delaying DMR slot timing. */
    REG(0xE000E400u + 23u) = 0x80u;
    NVIC_ISER0 = (1u << 23);                                      /* EXTI5_9 = IRQ 23 (stock NVIC 0x17) */
    done = 1;
}
#else
static void chan_enc_exti_init(void){ }
#endif

/* A channel step requested from a thread that does not hold the bus (the UP/DOWN keys): queued exactly as an encoder
 * detent is, under PRIMASK because the EXTI encoder ISR writes the same counter. */
static void chan_request_step(int dir){
    uint32_t pm = mon_irq_save();                    /* mon.h's PRIMASK save (a no-op on host) */
    if(dir > 0 && g_chan_pending <  8) g_chan_pending++;
    if(dir < 0 && g_chan_pending > -8) g_chan_pending--;
    mon_irq_restore(pm);
}
/* Apply the detents the fast poll accumulated. Console thread (main.c's idle tick, beside settings_drain): a select
 * is variable writes + deferrals — settings_service performs the retune with the bus held — and the channel store
 * must have one writer. The consumer takes the count atomically too: `g_chan_pending--` would be a read-modify-write
 * the EXTI encoder ISR could land inside, losing (or re-applying) a detent. */
static void chan_service(void){
    uint32_t pm = mon_irq_save();
    int n = g_chan_pending; g_chan_pending = 0;
    mon_irq_restore(pm);
    for(; n > 0; n--) chan_step(+1);
    for(; n < 0; n++) chan_step(-1);
}
/* 1 ms tick: drive the debounced persist of the selected slot. Not mid-call: the save is a NAND page program
 * (interrupts on; ~1-2 ms of console-thread time, a compaction ~30 ms), and the console thread drives the over's
 * keyer and the control pump — a save has no reason to compete. A settled change made during a call persists when
 * the call ends — the same hold the menu Save has (SETAP_RADIO_BUSY, settings_apply.inc.c). */
static int radio_rx_call_active(void);   /* fwd: mode_dmr.inc.c */
static uint32_t g_chan_save_held = 0u;   /* settled saves deferred past a call (`chan` prints it) */
static void chan_tick_1ms(void){
    if(!g_chan_dirty) return;
#ifndef CHAN_FAULT_DEBOUNCE_COUNTS_PASSES
    if((uint32_t)(SETAP_NOW_MS() - g_chan_dirty_ms) < CH_PERSIST_DEBOUNCE_MS) return;   /* 2 s of real time */
#else
    if(g_chan_stable_ms < CH_PERSIST_DEBOUNCE_MS){ ++g_chan_stable_ms; return; }
#endif
    if(g_tx_active || radio_rx_call_active()){ if(!g_chan_held_noted){ g_chan_save_held++; g_chan_held_noted = 1; } return; }
    chan_state_save(g_chan_idx); g_chan_dirty = 0;
}
/* The one save persists the selected slot too: otherwise `chan <n>`, `cfg save`, reboot could come back on the
 * previous channel. settings_save_all calls this (the save is held mid-call by its caller, as the tick holds); an
 * unchanged slot writes nothing (nvs_put). 1 = stored, or nothing to store. */
static int chan_state_flush(void){
    if(!g_chan_dirty) return 1;
    const uint32_t f = g_chan_save_failed;
    chan_state_save(g_chan_idx); g_chan_dirty = 0;
    return g_chan_save_failed == f;
}

/* ===================== migration + boot =====================
 * The one-time migration (a store with no channels: first boot of this build, or after `cfg wipe`). The 11 default
 * channels each take the radio's current per-channel settings — restored just before from radio_cfg / RID_CFG /
 * prefs, the stores that held them until now — so nothing the user set is lost. The channel on the radio's own
 * frequency is selected; a frequency that is none of them becomes slot 11, named by its frequency. */
static void chan_migrate(void){
    cs_rec base;
    for(unsigned i = 0; i < sizeof base; i++) ((uint8_t *)&base)[i] = 0;
#ifndef CHAN_FAULT_MIGRATE_ZERO   /* R-C3: settingsstorehost t_chan_migrate FAILS (defaults lose the values) */
    { int keep = g_chan_idx; g_chan_idx = (int)CS_SLOTS - 1; chan_rec_live(&base, CHF_ALL); g_chan_idx = keep; }   /* live values, no name */
#else
    base.rx_khz = g_chan_khz;
#endif
    int sel = -1;
    for(int i = 0; i < CH_NDEFAULTS; i++){
        cs_rec r = base;
        r.rx_khz = r.tx_khz = CH_DEFAULTS[i].khz;
        for(unsigned k = 0; k < CS_NAME_LEN; k++) r.name[k] = 0;
        for(unsigned k = 0; k < CS_NAME_LEN && CH_DEFAULTS[i].name[k]; k++) r.name[k] = CH_DEFAULTS[i].name[k];
        (void)chan_put(i, &r);
        if(CH_DEFAULTS[i].khz == base.rx_khz) sel = i;
    }
    if(sel < 0 && base.rx_khz && bp_band_of(base.rx_khz)){
        cs_rec r = base; char *n = r.name; uint32_t f = base.rx_khz;
        for(unsigned k = 0; k < CS_NAME_LEN; k++) n[k] = 0;
        { char d[8]; int m = 0; uint32_t mhz = f / 1000u; do { d[m++] = (char)('0' + mhz % 10u); mhz /= 10u; } while(mhz && m < 4);
          int p = 0; while(m) n[p++] = d[--m];
          n[p++] = '.'; n[p++] = (char)('0' + (f % 1000u) / 100u); n[p++] = (char)('0' + (f % 100u) / 10u); n[p++] = (char)('0' + f % 10u); }
        sel = CH_NDEFAULTS;
        (void)chan_put(sel, &r);
    }
    g_chan_idx = sel >= 0 ? sel : 7;                /* 7 = UHF 440.000, the bench channel */
    chan_mark_dirty();
    g_cs_migrated++;
}
/* The radio-wide FH switch is retired into every channel. A radio that had it off (radio_cfg's fh_dis, read at boot
 * into g_fh_legacy_off) comes up with every channel's Freq Hop off — what it did before — once: the stored switch is
 * then cleared (radio_cfg_store_fh), and no save writes it again (rc_cfg_fill). A radio that had it on changes
 * nothing: every older record reads On. A failed write keeps the switch, so the next boot finishes the job. */
static uint32_t g_cs_fh_migrated = 0u;
static void chan_fh_migrate(void){
    if(!g_fh_legacy_off) return;
    cs_rec r; int ok = 1;
    for(int s = 0; s < (int)CS_SLOTS; s++)
        if(chan_used(s) && chan_get(s, &r) && cs_fh_of(&r)){ cs_set_fh(&r, 0u); if(!chan_put(s, &r)) ok = 0; }
    if(ok && radio_cfg_store_fh(1u)) g_fh_legacy_off = 0u;
    g_cs_fh_migrated++;
}
/* Boot, step 1 (with the other stores' loads): scan the store, take the stored slot, arm the knob. NAND READS only. */
static void chan_boot(void){
    chan_store_scan();
    { int s = chan_state_stored(); if(chan_used(s)) g_chan_idx = s; }
    cfg_in_pu(2,8); cfg_in_pu(2,9);                  /* PC8/PC9 encoder inputs (idempotent) */
    chan_enc_exti_init();                            /* take the edge, as stock does — after the pins are inputs */
}
/* Boot, step 2 — after radio_cfg_load, rid_load and prefs_load (main.c), so the channel wins over each of their copies:
 * migrate if the store is empty, then make the selected channel the radio's state (variable writes, as those loads are)
 * and tune the RFIC to it, as chan_boot always did. Not into the PTT profile's frequency / mode (see below). */
static void chan_boot_apply(void){
    if(!g_chan_used) chan_migrate();
#ifndef CHAN_FAULT_FH_NO_MIGRATE   /* R-C3: settingsstorehost t_chan_fh FAILS (a radio whose FH was Off comes up hopping) */
    chan_fh_migrate();
#endif
    if(!chan_used(g_chan_idx)){ int s = 0; while(s < (int)CS_SLOTS && !chan_used(s)) s++; g_chan_idx = s < (int)CS_SLOTS ? s : 0; }
    chan_name_cache();
    cs_rec r;
    if(!chan_get(g_chan_idx, &r)){                   /* nothing could be stored (flash failure, captured): keep the loads' state */
        (void)bpc_select(g_chan_idx, g_chan_khz, HB_OWN);   /* ...and a plan to hop: the slot's own, or the base copy */
        return;
    }
    g_mode = r.type ? MODE_ANALOG : MODE_DMR;
    g_chan_khz = g_cur_khz = r.rx_khz;
#ifndef CHAN_FAULT_BOOT_KEEPS_LOADS   /* R-C3: settingsstorehost t_chan_edit_writeback FAILS when radio_cfg's copy wins at boot */
    (void)chan_apply_field(SET_TX_POWER,    r.power);
    (void)chan_apply_field(SET_COLOUR_CODE, cs_cc_of(&r));
    (void)chan_apply_field(SET_DMR_TS,      (r.flags & CS_F_TS2) ? 1u : 0u);
    (void)chan_apply_field(SET_TALKGROUP,   r.tg ? r.tg : DMR_ID_MIN);
    (void)chan_apply_field(SET_CALL_TYPE,   (r.flags & CS_F_GROUP) ? 1u : 0u);
    (void)chan_apply_field(SET_ENCRYPT,     (r.flags & CS_F_ENC) ? 1u : 0u);
#endif
    g_ana_wide = (r.flags & CS_F_NARROW) ? 0u : 1u;   /* the boot entry reads it (no live re-entry at boot) */
#ifndef CHAN_FAULT_BOOT_NO_BFH   /* R-C3: settingsstorehost t_chan_burstfh FAILS without it */
    g_bfh_set = (uint8_t)cs_bfh_of(&r);              /* the first encrypted call reads it */
#endif
#ifndef CHAN_FAULT_BOOT_NO_FH    /* R-C3: settingsstorehost t_chan_fh FAILS without it */
    k_mutex_lock(&g_bus);                            /* the hop set changes under g_bus (#179); a no-op before the kernel */
    g_fh_enabled = (uint8_t)cs_fh_of(&r);            /* the channel's Freq Hop */
    k_mutex_unlock(&g_bus);
#endif
#ifndef CHAN_FAULT_BOOT_NO_PLAN   /* R-C3: settingsstorehost t_plan_per_channel FAILS without it */
    /* the selected channel's hop plan (its own, or the base copy) — bandplan_load(1) restored mastership only */
    if(bpc_select(g_chan_idx, r.rx_khz, cs_hb_of(&r)) < 0) ui_boot_note("FH PLAN", "REFUSED", UI_RED);
#endif
#ifndef CHAN_FAULT_BOOT_NO_TONES   /* R-C3: settingsstorehost t_chan_subaudio FAILS without it */
    g_sa_tx = sa_valid(r.tx_tone); g_sa_rx = sa_valid(r.rx_tone);   /* the boot entry / first key read them */
    g_sa_sq_tone = (r.flags & CS_F_SQTONE) ? 1u : 0u;
#endif
#ifndef CHAN_FAULT_BOOT_NO_TXOFF   /* R-C3: settingsstorehost t_chan_txfreq FAILS without it */
    g_chan_txoff_khz = r.tx_khz ? (int32_t)r.tx_khz - (int32_t)r.rx_khz : 0;   /* the first FM key reads it */
#endif
    /* The PTT profile's frequency and mode are not copied here: a copy taken once at boot goes stale on the first
     * channel change or Frequency edit, and `ptt arm` would then tune it (the front-panel over keys g_cur_khz, so the
     * button would transmit there). The profile stays "keep" (0 / 0xFF, main.c) = the channel in use; `ptt freq` /
     * `ptt mode` still set an explicit bench override. (Cc / power / encryption are not copies: their setters keep
     * both shadows.) */
#ifdef CHAN_FAULT_BOOT_PTTP_MIRROR   /* R-C3: the boot copy back -> settingsstorehost t_chan_ptt_profile FAILS */
    g_pttp_khz = r.rx_khz; g_pttp_mode = g_mode;
#endif
    if(g_rf_ready) (void)radio_set_channel_khz(g_chan_khz, 1);
}

/* ===================== new / delete / name — the Channels page and `chan new|del|name` ===================== */
/* A new channel = a copy of the channel in use, in the first free slot, named "CH <n>", and selected. -1 = full. */
static int chan_new(void){
    int s = 0; while(s < (int)CS_SLOTS && chan_used(s)) s++;
    if(s >= (int)CS_SLOTS){ ui_notify(UI_WARN, "CHANNELS FULL"); return -1; }
    if(!chan_writeback(0)) ui_notify(UI_WARN, "CHANNEL NOT SAVED");
    cs_rec r; chan_rec_live(&r, 0u);                 /* the channel in use as stored (edits just written) */
    for(unsigned k = 0; k < CS_NAME_LEN; k++) r.name[k] = 0;
    { unsigned n = (unsigned)s + 1u, p = 0; r.name[p++] = 'C'; r.name[p++] = 'H'; r.name[p++] = ' ';
      if(n >= 10u){ r.name[p++] = (char)('0' + n / 10u); }
      r.name[p++] = (char)('0' + n % 10u); }
    if(!chan_put(s, &r)) return -1;
#ifndef CHAN_FAULT_NEW_NO_PLAN   /* R-C3: settingsstorehost t_plan_per_channel FAILS (the new slot keeps a deleted channel's plan) */
    if(!bpc_copy(g_chan_idx, s)) ui_notify(UI_WARN, "FH PLAN NOT COPIED");   /* ...and its hop plan, as stored */
#endif
    (void)chan_select(s);
    return s;
}
/* Delete a channel. The last one cannot go; deleting the channel in use first selects the next one. 1 = deleted. */
static int chan_del(int slot){
    if(!chan_used(slot)) return 0;
    if(chan_count() <= 1u){ ui_notify(UI_WARN, "LAST CHANNEL"); return 0; }
    if(slot == g_chan_idx){ int n = chan_next(+1); if(n < 0 || !chan_select(n)) return 0; }
    if(!chan_slot_put(slot, 0)) return 0;
    /* ...and its hop plan. A drop that fails leaves a record a later `chan new` there overwrites (bpc_copy). */
    (void)bpc_put(slot, 0, 0u, 0u);
    return 1;
}
/* Rename the channel in use (the menu's Name row and `chan name`). An empty name is a refusal, as Radio Name's. */
static int chan_set_name(const char *s){
    if(!s || !s[0]) return 0;
    if(!chan_writeback(0)) return 0;
    cs_rec r; if(!chan_get(g_chan_idx, &r)) return 0;
    for(unsigned k = 0; k < CS_NAME_LEN; k++) r.name[k] = 0;
    for(unsigned k = 0; k < CS_NAME_LEN && s[k]; k++) r.name[k] = s[k];
    if(!chan_put(g_chan_idx, &r)) return 0;
    chan_name_cache();
    return 1;
}

/* ===================== command ===================== */
/* A channel as key=value. `chan get <n>` prints one line in exactly the form `chan set` takes, so a tool round-trips
 * a channel knowing only the key names — never the record layout. Every value is decimal and is the menu's own value
 * (kHz, the option index, the subaudio code): rx tx (kHz) type (0 DMR 1 FM) pwr (Tx Power index) cc ts (0 TS1 1 TS2)
 * call (0 private 1 group) tg enc (0/1) bw (0 wide 1 narrow) sq (0 carrier 1 CTC/DCS) ttone rtone (subaudio.h) burst
 * (0 Off, 1..4 = every 1/2/3/6) fh (the channel's Freq Hop, 0 Off 1 On). `chan set` puts each through menu_set — the
 * menu's Chan Set path and its bounds (R-U1), drained after each key as the idle loop does between key presses — on
 * the channel in use (`chan <n>` first, or `chan new`); the first refusal stops it and is named. `chan get` prints
 * the stored record (`cfg save` writes the edits back); name= is last and is set with `chan name`. The encodings are
 * chan_rec_live's (above): one mapping, read here, written there. A channel's bands are its own plan (`plan show` /
 * `plan add` on it). */
static const char    CHK[][6]  = { "rx", "tx", "type", "pwr", "cc", "ts", "call", "tg", "enc", "bw", "sq", "ttone", "rtone", "burst",
                                   "fh" };
static const uint8_t CHK_ID[]  = { SET_FREQ, SET_TX_FREQ, SET_MODE, SET_TX_POWER, SET_COLOUR_CODE, SET_DMR_TS, SET_CALL_TYPE,
                                   SET_TALKGROUP, SET_ENCRYPT, SET_BANDWIDTH, SET_SQ_MODE, SET_TX_TONE, SET_RX_TONE, SET_BURST_FH,
                                   SET_FH_EN };   /* fh = the channel's Freq Hop: 0 Off, 1 On */
#define CHK_N (sizeof CHK_ID)
_Static_assert(sizeof CHK / sizeof CHK[0] == CHK_N, "one id per key");
static uint32_t chk_val(const cs_rec *r, unsigned k){
    const uint32_t f = r->flags;
    switch(k){
    case 0: return r->rx_khz;   case 2: return r->type;   case 3: return r->power;   case 4: return cs_cc_of(r);
#ifndef CHAN_FAULT_GET_TX_ZERO   /* R-C3: a legacy simplex record (tx 0) printed as tx=0, which `set` refuses -> t_chan_getset FAILS */
    case 1: return r->tx_khz ? r->tx_khz : r->rx_khz;   /* the effective TX, as chan_boot reads it (0 = simplex) */
#else
    case 1: return r->tx_khz;
#endif
#ifndef CHAN_FAULT_GET_TS_IS_CALL   /* R-C3: `get` prints the call type as the time slot -> settingsstorehost t_chan_getset FAILS */
    case 5: return (f & CS_F_TS2) ? 1u : 0u;
#else
    case 5: return (f & CS_F_GROUP) ? 1u : 0u;
#endif
    case 6: return (f & CS_F_GROUP) ? 1u : 0u;    case 7: return r->tg;
    case 8: return (f & CS_F_ENC) ? 1u : 0u;      case 9: return (f & CS_F_NARROW) ? 1u : 0u;   case 10: return (f & CS_F_SQTONE) ? 1u : 0u;
    case 11: return r->tx_tone; case 12: return r->rx_tone; case 13: return cs_bfh_of(r);
#ifndef CHAN_FAULT_GET_FH_IS_BFH   /* R-C3: `get` prints Burst FH as fh -> settingsstorehost t_chan_fh FAILS */
    default: return cs_fh_of(r);    /* 14 fh */
#else
    default: return cs_bfh_of(r) ? 1u : 0u;
#endif
    }
}
static void cmd_chan(int argc, char *argv[]){
    if(argc>1 && streq(argv[1],"list")){
        cs_rec r; for(int i = 0; i < (int)CS_SLOTS; i++) if(chan_get(i, &r)) chan_show_rec(i, &r);
        return;
    }
    if(argc>1 && streq(argv[1],"new")){ int s = chan_new(); puts_(s >= 0 ? "new channel " : "chan new: REFUSED (full or not saved)\n");
                                        if(s >= 0){ putdec(cs_no_of_slot(s)); putc_('\n'); } return; }
    if(argc>2 && streq(argv[1],"del")){
        const int sl = cs_slot_of_no(parse_dec(argv[2], MP_DEC_BAD));   /* the screen's number */
        puts_(sl >= 0 && chan_del(sl) ? "deleted\n" : "chan del: REFUSED (no such channel, or the last one)\n"); return; }
    /* the channel in use's sub-audio — through menu_set, as the TCDT / RCDT / Squelch mode rows (R-U1) */
    if(argc>3 && streq(argv[1],"tone") && (streq(argv[2],"tx") || streq(argv[2],"rx"))){
        const int32_t v = sa_parse(argv[3]);
        if(v < 0){ puts_("chan tone: not a tone (off | 67.0 | D023N | D023I)\n"); return; }
        puts_(menu_set(streq(argv[2],"tx") ? SET_TX_TONE : SET_RX_TONE, (uint32_t)v) ? "tone set\n" : "chan tone: REFUSED\n");
        return; }
    /* the channel in use's FM Tx Freq (DECIMAL kHz, as `rf freq`) — through menu_set, as the Tx Freq row (R-U1). The
     * channel's own Frequency = simplex. */
    if(argc>2 && streq(argv[1],"txf")){
        uint32_t k = parse_dec(argv[2], MP_DEC_BAD);
        puts_(k != MP_DEC_BAD && menu_set(SET_TX_FREQ, k) ? "tx freq set\n" : "chan txf: REFUSED (kHz, 136000..480000)\n"); return; }
    if(argc>2 && streq(argv[1],"sq") && (streq(argv[2],"carrier") || streq(argv[2],"ctc"))){
        puts_(menu_set(SET_SQ_MODE, streq(argv[2],"ctc") ? 1u : 0u) ? "squelch mode set\n" : "chan sq: REFUSED\n"); return; }
    /* the channel in use's Burst FH — through menu_set, as the Burst FH row (R-U1). `hop burst` is the bench
     * override. */
    if(argc>2 && streq(argv[1],"burst")){
        const int off = streq(argv[2],"off");
        const uint32_t v = off ? 0u : bfh_enc_of_every(parse_dec(argv[2], 0));
        if(!off && !v){ puts_("chan burst: off | 1 | 2 | 3 | 6   (hop every N bursts on an encrypted call)\n"); return; }
        puts_(menu_set(SET_BURST_FH, v) ? "burst FH set\n" : "chan burst: REFUSED\n"); return; }
    if(argc>2 && streq(argv[1],"get")){
        cs_rec r; const int sl = cs_slot_of_no(parse_dec(argv[2], MP_DEC_BAD));   /* the screen's number */
        if(sl < 0 || !chan_get(sl, &r)){ puts_("chan get: no such channel\n"); return; }
        puts_("chan "); putdec(cs_no_of_slot(sl));
        for(unsigned k = 0; k < CHK_N; k++){ putc_(' '); puts_(CHK[k]); putc_('='); putdec(chk_val(&r, k)); }
        puts_(" name="); for(unsigned k = 0; k < CS_NAME_LEN && r.name[k]; k++) putc_(r.name[k]);
        putc_('\n'); return; }
    if(argc>2 && streq(argv[1],"set")){
        for(int a = 2; a < argc; a++){
            const char *t = argv[a]; unsigned k = 0, i = 0;
            for(; k < CHK_N; k++){ i = 0; while(CHK[k][i] && t[i] == CHK[k][i]) i++; if(!CHK[k][i] && t[i] == '=') break; }
#ifdef CHAN_FAULT_SET_IGNORES_VALUE   /* R-C3: every key writes 0 -> settingsstorehost t_chan_getset FAILS */
            const uint32_t v = k < CHK_N ? 0u : MP_DEC_BAD;
#else
            const uint32_t v = k < CHK_N ? parse_dec(t + i + 1, MP_DEC_BAD) : MP_DEC_BAD;
#endif
            if(v == MP_DEC_BAD || !menu_set(CHK_ID[k], v)){ puts_("chan set: REFUSED "); puts_(t); putc_('\n'); return; }
            settings_drain();   /* as between two key presses: the queue (SETQ_N 8) is drained by this thread's idle loop, which a
                                 * command does not reach — without it the 8th key would be refused as "queue full" */
        }
        puts_("chan set: OK\n"); return; }
    if(argc>2 && streq(argv[1],"name")){
        /* the rest of the line is the name (spaces kept), cut to CS_NAME_LEN */
        char nm[CS_NAME_LEN + 1]; unsigned p = 0;
        for(int a = 2; a < argc && p < CS_NAME_LEN; a++){
            if(a > 2 && p < CS_NAME_LEN) nm[p++] = ' ';
            for(const char *q = argv[a]; *q && p < CS_NAME_LEN; q++) nm[p++] = *q;
        }
        nm[p] = 0;
        puts_(chan_set_name(nm) ? "renamed\n" : "chan name: REFUSED\n"); return; }
    if(argc>1){
        /* decimal, as `chan list` prints it (R-M5); the screen's number (slot + 1). */
        uint32_t n=parse_dec(argv[1],MP_DEC_BAD);
        const int sl = cs_slot_of_no(n);
        cs_rec r;
        if(sl >= 0 && chan_get(sl, &r)){ if(chan_select(sl)){ puts_("CH "); chan_show_rec(sl, &r); } else puts_("chan: REFUSED (busy, band or pairing — on the glass)\n"); return; }
        puts_("chan: no channel "); putdec(n); puts_(" (`chan list`)\n"); return;
    }
    { cs_rec r; puts_("channel "); if(chan_get(g_chan_idx, &r)) chan_show_rec(g_chan_idx, &r); else puts_("(none)\n"); }
    /* the live split (the record above is what the last save stored): the receive frequency, the TX an FM key on it
     * would use (cs_tx_of, the over's own rule) and where the radio is tuned now — rfarrive's txfreq= read-back */
    puts_("  live: rx="); putdec(g_chan_khz); puts_(" tx="); putdec(cs_tx_of(g_chan_khz, g_chan_khz, g_chan_txoff_khz));
    puts_(" tuned="); putdec(g_cur_khz); putc_('\n');
    /* the store: how full, and any write that did not commit (the NAND store's own state: `nv`) */
    puts_("  store: nand live="); putdec(chan_count()); puts_("/64");
    puts_(" writes="); putdec(g_cs_writes); puts_(" write-failed="); putdec(g_cs_putfail);
    puts_(" migrated="); putdec(g_cs_migrated); puts_(" fh-migrated="); putdec(g_cs_fh_migrated); putc_('\n');
    /* Prove the vector: g_enc_isr counts ISR entries (PC8 edges), independent of the steps they made. Stock's decode
     * is one step per PC8 edge, so up+down = enc-isr while RF is up. */
    puts_("  enc-isr="); putdec(g_enc_isr);
    puts_(" steps up="); putdec(g_enc_up); puts_(" down="); putdec(g_enc_dn);
    puts_(" to-menu="); putdec(g_menu_knob_up + g_menu_knob_dn);   /* detents the open menu took */
    puts_(" saves-after-call="); putdec(g_chan_save_held); if(g_chan_dirty) puts_("(one PENDING)");
    puts_(" save-failed="); putdec(g_chan_save_failed);
    puts_("  (PC8 edges since boot, one step each = stock; 0 after turning the knob = the interrupt is NOT firing)\n");
    puts_("  chan <n>|list|new|del|name|get|set|tone|sq|txf|burst — see `help`\n");   /* the usage lives in cmd_help */
}

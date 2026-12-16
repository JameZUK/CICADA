/* bandplan_chan.inc.c — the plan store: the radio's record (NVO_BPS: mastership + the base plan) and a plan per channel
 * (NVO_PLAN0.., three channels an object). Each channel has its own hop plan, bands and modes. Storage only — no
 * mastership rules, no wire, no console — so settingsstorehost runs it, with the real channels.inc.c, over the NAND chip
 * model.
 *
 * What a channel hops. Its own record when it has one (a save of its plan, an adoption from the net, `chan new`'s copy);
 * otherwise the base copy: the radio's base plan — the one radio-wide plan every channel hopped before per-channel plans,
 * as it was stored — cut to the bands the channel hopped then (hopbands.h hb_sel over the record's Hop Bands bit and its
 * frequency's band: own band, falling back to every band when the plan has none in it; Both = every band). So nothing
 * changes at the upgrade, two radios that were in sync agree on every channel's plan without a word on the air, and the
 * first edit of a channel's plan makes it the channel's own. Hop Bands itself is retired: the record's bit is read here,
 * as the copy's input, and nowhere else.
 * The version travels with the plan, per channel: (term, seq). Mastership's term is the radio's (bandplan_store.inc.c
 * g_ms) — an edit is issued under it (plan_save_bumped), so the one master's edit of any channel out-ranks every older one.
 * Needs, from the TU: g_bp + bp_check + bp_range_bandbit + bp_total + BP_BANDS_ALL (bandplan.inc.c), hb_sel (hopbands.h),
 * fhb_band (fhband.h), g_hop_mode (rtc_hop.inc.c), nvs_get / nvs_put / nvs_del + nv_put32 / nv_get32 (flash.inc.c, nvstore.h),
 * dfu_crc32, NVO_* (nvobj.h), CS_SLOTS (chanrec.h). */

/* ---- the radio's record (NVO_BPS) ---- */
#define BPS_MAGIC  0x4E4C5042u      /* "BPLN" little-endian: B=42 P=50 L=4C N=4E */
#define BPS_VER    1u               /* the store object's format version — unchanged */
#define BPS_REC_V2 2u               /* the record's own `ver`: 1 = the one plan (its term was mastership's too); 2 = per channel */
typedef struct {
    uint32_t magic, ver;
    uint16_t term, seq;             /* the base plan's version (a v1 record: the one plan's, (term<<16)|seq — ms_version) */
    uint8_t  n, is_master;
    uint16_t ms_term;               /* mastership's term. A v1 record had _pad[2] = 0 here: read as `term` */
    bp_range_t r[BP_MAX_RANGES];
    uint32_t crc;
} bps_cfg_t;                        /* 4+4+4 +4 + 8*12 + 4 = 116 B, v1's layout */
_Static_assert(sizeof(bps_cfg_t) == 116u, "NVO_BPS keeps v1's 116-byte layout, so a v1 record still reads");

static uint32_t g_bps_saves = 0, g_bps_loaded = 0, g_bps_rejected = 0, g_bps_savefail = 0, g_bps_kept_live = 0;   /* savefail: read-back mismatch; kept_live: a load kept the newer live plan */

static uint32_t bps_crc(const bps_cfg_t *c){
    return dfu_crc32((const uint8_t*)c, (uint32_t)((const uint8_t*)&c->crc - (const uint8_t*)c));
}
/* 1 = a readable record (a v1 one normalised: ms_term = term). Its ranges are not validated here — the base copy is (bpc_select). */
static int bps_read(bps_cfg_t *f){
    if(!nvs_get(NVO_BPS, BPS_VER, f, sizeof *f) || f->magic != BPS_MAGIC || (f->ver != 1u && f->ver != BPS_REC_V2)
       || bps_crc(f) != f->crc || f->n > BP_MAX_RANGES) return 0;
#ifndef BPC_FAULT_V1_MS_ZERO        /* R-C3: settingsstorehost t_plan_v1_upgrade FAILS (an upgraded master reads term 0) */
    if(f->ver == 1u) f->ms_term = f->term;
#endif
    return 1;
}
/* Mastership into the radio's record. The base is kept as stored (a radio with none gets an empty one): only the upgrade wrote it.
 * The store writes nothing when the record is already exactly so (nv_put). */
static int bps_write_ms(uint16_t ms_term, uint8_t is_master){
    bps_cfg_t c;
    if(!bps_read(&c)){ for(unsigned i = 0; i < sizeof c; i++) ((uint8_t *)&c)[i] = 0; c.magic = BPS_MAGIC; }
    c.ver = BPS_REC_V2; c.ms_term = ms_term; c.is_master = is_master ? 1u : 0u;
    c.crc = bps_crc(&c);
    return nvs_put(NVO_BPS, BPS_VER, &c, sizeof c);
}

/* The wipe takes the plans too (radio_cfg_wipe — `cfg wipe` / Wipe Keys): the radio's record (mastership + the base plan),
 * every channel's own plan and the net's member registry (net_reg.inc.c). A wipe that left them would let a wiped radio's
 * re-migrated default channels hop the old owner's plans under the old mastership term. 1 = every object gone (an absent
 * one is nothing to delete — nvs_del). */
static int bpc_store_wipe(void){
    int ok = 1;
#ifndef BPC_FAULT_WIPE_KEEPS        /* R-C3: settingsstorehost t_plan_wipe FAILS */
    ok &= nvs_del(NVO_BPS);
    for(uint32_t gi = 0; gi < NVO_NPLAN; gi++) ok &= nvs_del(NVO_PLAN0 + gi);
    ok &= nvs_del(NVO_REG);
#endif
    return ok;
}

/* ---- a plan per channel (NVO_PLAN0 + slot / 3) ---- */
#define BPC_PER  3u                                 /* channels a store object */
#define BPC_REC  (5u + BP_MAX_RANGES * 10u)         /* term 2, seq 2, n 1 (bit 7 = BP_F_OVERS), then 8 x {base_kHz 4, step_Hz 4, count|on<<15 2} = 85 */
_Static_assert(BP_MAX_RANGES < 0x80u, "the n byte's bit 7 is the plan's Between-Overs flag");
#define BPC_VER  1u
typedef struct { uint8_t used; uint8_t p[BPC_PER][BPC_REC]; } bpc_grp_t;   /* used: bit k = slot gi*3+k has its own plan; 256 B */
_Static_assert(sizeof(bpc_grp_t) <= NV_MAX, "three channels' plans are one store object");
_Static_assert(NVO_NPLAN * BPC_PER >= CS_SLOTS, "every channel slot has a plan record");
_Static_assert(BP_COUNT_MAX < 0x8000u, "a range's count shares its 16 bits with the on flag");

static uint16_t g_bp_term = 0, g_bp_seq = 0;   /* the version of the plan in g_bp — the selected channel's, (term<<16)|seq */
static int      g_bpc_slot = 0;                /* the channel whose plan g_bp is (chan_boot_apply / chan_select)          */
static uint32_t g_bpc_khz;                     /* ...its frequency and stored Hop Bands as selected: a runtime `plan load`  */
static uint8_t  g_bpc_hb, g_bpc_own;           /*    re-derives its base copy from them; own = it hops its own record       */

static void bpc_grp(uint32_t gi, bpc_grp_t *g){
    if(!nvs_get(NVO_PLAN0 + gi, BPC_VER, g, sizeof *g)) for(unsigned i = 0; i < sizeof *g; i++) ((uint8_t *)g)[i] = 0;
}
static void bpc_enc(uint8_t *p, const bandplan_t *bp, uint16_t term, uint16_t seq){
    p[0] = (uint8_t)term; p[1] = (uint8_t)(term >> 8); p[2] = (uint8_t)seq; p[3] = (uint8_t)(seq >> 8);
#ifndef BPC_FAULT_FLAG_DROPPED      /* R-C3: settingsstorehost t_plan_flags FAILS (a channel's Per Over comes back Live) */
    p[4] = (uint8_t)(bp->n | ((bp->flags & BP_F_OVERS) ? 0x80u : 0u));   /* a record from an older build reads Live */
#else
    p[4] = bp->n;
#endif
    for(unsigned i = 0; i < BP_MAX_RANGES; i++){
        uint8_t *q = p + 5u + 10u * i; const bp_range_t *r = &bp->r[i]; const int in = i < bp->n;
        nv_put32(q, in ? r->base_kHz : 0u); nv_put32(q + 4u, in ? r->step_Hz : 0u);
#ifndef BPC_FAULT_ON_DROPPED        /* R-C3: settingsstorehost t_plan_per_channel FAILS (a switched-off range comes back on) */
        const uint32_t c = in ? ((uint32_t)r->count | (r->on ? 0x8000u : 0u)) : 0u;
#else
        const uint32_t c = in ? ((uint32_t)r->count | 0x8000u) : 0u;
#endif
        q[8] = (uint8_t)c; q[9] = (uint8_t)(c >> 8);
    }
}
static void bpc_dec(const uint8_t *p, bandplan_t *bp, uint16_t *term, uint16_t *seq){
    *term = (uint16_t)(p[0] | (p[1] << 8)); *seq = (uint16_t)(p[2] | (p[3] << 8));
    bp->n = (uint8_t)(p[4] & 0x7Fu); bp->flags = (uint8_t)((p[4] & 0x80u) ? BP_F_OVERS : 0u);   /* bit 7 = BP_F_OVERS */
    for(unsigned i = 0; i < BP_MAX_RANGES; i++){
        const uint8_t *q = p + 5u + 10u * i; const uint32_t c = (uint32_t)q[8] | ((uint32_t)q[9] << 8);
        bp->r[i].base_kHz = nv_get32(q); bp->r[i].step_Hz = nv_get32(q + 4u);
        bp->r[i].count = (uint16_t)(c & 0x7FFFu); bp->r[i].on = (uint8_t)(c >> 15); bp->r[i]._pad = 0u;
    }
}
/* The slot's own plan. 1 = it has one (decoded, NOT yet validated). */
static int bpc_get(int slot, bandplan_t *bp, uint16_t *term, uint16_t *seq){
    if(slot < 0 || slot >= (int)CS_SLOTS) return 0;
    bpc_grp_t g; bpc_grp((uint32_t)slot / BPC_PER, &g);
    const unsigned k = (unsigned)slot % BPC_PER;
    if(!(g.used & (1u << k))) return 0;
    bpc_dec(g.p[k], bp, term, seq);
    return 1;
}
/* Write the slot's own plan (bp = 0: drop it — the slot then hops the base copy). 1 = stored. */
static int bpc_put(int slot, const bandplan_t *bp, uint16_t term, uint16_t seq){
    if(slot < 0 || slot >= (int)CS_SLOTS) return 0;
    bpc_grp_t g; const uint32_t gi = (uint32_t)slot / BPC_PER; const unsigned k = (unsigned)slot % BPC_PER;
    bpc_grp(gi, &g);
    if(bp){ bpc_enc(g.p[k], bp, term, seq); g.used |= (uint8_t)(1u << k); }
    else {
        if(!(g.used & (1u << k))) return 1;          /* nothing of its own: nothing to write */
        g.used &= (uint8_t)~(1u << k); for(unsigned i = 0; i < BPC_REC; i++) g.p[k][i] = 0;
    }
    return g.used ? nvs_put(NVO_PLAN0 + gi, BPC_VER, &g, sizeof g) : nvs_del(NVO_PLAN0 + gi);
}
/* `chan new` — a copy of the channel in use as stored: its own plan, or (it has none) none — the copy hops the base copy too. */
static int bpc_copy(int from, int to){
    bandplan_t c; uint16_t t, s;
    return bpc_get(from, &c, &t, &s) ? bpc_put(to, &c, t, s) : bpc_put(to, 0, 0u, 0u);
}
/* The base copy for a channel on `khz` whose stored Hop Bands is `hb`: the base plan's ranges in the bands it hopped (above).
 * Disabled ranges in those bands come too (the user switched them off; they stay off). No base = an empty plan, v0.0. */
static void bpc_base(uint32_t khz, uint32_t hb, bandplan_t *bp, uint16_t *term, uint16_t *seq){
    bps_cfg_t f; uint32_t present = 0u, m, i;
    for(i = 0; i < sizeof *bp; i++) ((uint8_t *)bp)[i] = 0;
    *term = 0u; *seq = 0u;
    if(!bps_read(&f)) return;
    for(i = 0; i < f.n; i++) if(f.r[i].on) present |= bp_range_bandbit(&f.r[i]);
#ifndef BPC_FAULT_BASE_UNFILTERED   /* R-C3: settingsstorehost t_plan_base_copy FAILS (a UHF channel copies the VHF range too) */
    m = hb_sel(hb, fhb_band(khz), present);
#else
    (void)hb; (void)khz; m = BP_BANDS_ALL;
#endif
    if(!m) m = BP_BANDS_ALL;                         /* no range switched on: copy them all (all off — nothing hops either way) */
    for(i = 0; i < f.n; i++) if(bp_range_bandbit(&f.r[i]) & m) bp->r[bp->n++] = f.r[i];
    *term = f.term; *seq = f.seq;
}
/* A candidate plan, validated before it goes anywhere near g_bp: a record written by another build may hold a range this
 * one refuses — refused whole, and counted. */
static int bpc_ok(const bandplan_t *c){
    uint32_t which = 0;
    if(bp_check_of(c, &which) != BP_OK){ g_bps_rejected++; return 0; }
    return 1;
}
/* The channel's plan into g_bp, with its version: its own record, else the base copy, else (both refused) nothing — the
 * radio then does not hop on it, and `plan show` says so. 1 = its own, 0 = the base copy, -1 = a stored plan was refused.
 * Callers: chan_boot_apply, chan_select (channels.inc.c) and a runtime `plan load` (bandplan_store.inc.c). Variable writes and
 * NAND reads only. */
static int bpc_select(int slot, uint32_t khz, uint32_t hb){
    bandplan_t c; uint16_t t, s; int rc = 0, own = 0;
    g_bpc_slot = slot; g_bpc_khz = khz; g_bpc_hb = (uint8_t)hb; g_bpc_own = 0u;
    if(bpc_get(slot, &c, &t, &s)){
        if(bpc_ok(&c)){ own = 1; rc = 1; }
        else rc = -1;
    }
    if(!own){
        bpc_base(khz, hb, &c, &t, &s);
        if(!bpc_ok(&c)){ for(unsigned i = 0; i < sizeof c; i++) ((uint8_t *)&c)[i] = 0; t = 0u; s = 0u; rc = -1; }
    }
    /* the chosen plan becomes the hopset in one step, under g_bus (#179): a channel select runs on the console's idle
     * loop (settings_drain), off the bus, while the service's dwell tick reads the set. The NAND reads above stay outside. */
    k_mutex_lock(&g_bus);
    g_bp = c; g_bp_term = t; g_bp_seq = s; g_bpc_own = own ? 1u : 0u;
    if(bp_total()) g_hop_mode = 1;                   /* a stored plan IS the hopset (bandplan_load's rule, as it always was) */
    k_mutex_unlock(&g_bus);
    return rc;
}

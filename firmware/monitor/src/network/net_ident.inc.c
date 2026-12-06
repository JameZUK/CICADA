/* net_ident.inc.c — this radio's identity in the net whose key it holds: its member index and its frozen DMR ID.
 *
 * Why it exists. The voice key is derived for the talker's DMR ID (crypto-core voice_session.h): a transmitter keys
 * with the SRC of its own LC, a receiver with the talker the LC names. The net knows a member by that ID, so while this
 * radio holds a net key its DMR ID is FROZEN: the one setter (rid_set_dmr_id: the menu's Radio ID and the console's
 * `dmrid`) refuses another value, and an encrypted over whose LC would carry another ID is refused before the PA
 * (nid_tx_why, dmr_over). Clearing the key (`cfg wipe`) lifts it.
 *
 * Where it is stored. Its own object of the NAND settings store (NVO_NID), never a field of the radio record (NVO_RC):
 * an earlier build does not know NVO_NID, reads past it and drops it at its next compaction, while the radio record,
 * and the seed in it, stays in the format every earlier build reads. A radio record of a new version would read as
 * absent to an earlier build, whose next save would replace it without the seed. nidhost proves the round trip on the
 * chip model. Not sealed: it holds no key material (the DMR ID is on the air; the seed's check value is printed by
 * `cfg show`), so writing it needs no entropy at boot.
 *
 * Bound to the stored key. The record carries the check value of the seed it belongs to (seed_kcv). Its index is
 * either DERIVED from the role stored with the key (in a net of two the member index is the v3 role, initiator 0, joiner
 * 1) or GRANTED by the net (NID_F_GRANTED: a join's grant, or `cfg idx` on the bench) — any index 0..AESFH_REG_IDX_END-1,
 * independent of the role. A derived record is derived again whenever the stored key, or the role stored with it, is
 * not its own; a granted one is kept for as long as its key is stored. DMR ID = the frozen one when the key is the same,
 * else the one in use now. That is also the migration of a radio paired before this record existed, and of one that
 * ran an earlier build since.
 *
 * The control plane seals and routes by this index (g_my_idx, nid_my_idx): a granted index while the key in use is the
 * key it was granted under; otherwise the role (a derived identity's index is the role; a test key or an unconfirmed
 * pairing runs on the role). Every member's index is distinct, so (type, index, counter) — the CTR block of an encrypted
 * control payload — is distinct across the net.
 *
 * A radio that JOINS a net (pair_wire.inc.c, PAIR_VER 3) is granted its index by the net's master, in the CONFIRM that
 * carries the net's root. From the moment that root is in use (unsaved, while the net's plan comes over) the index is in
 * force for it (nid_join_live: in RAM, bound to the root's check value). The join's commit (nid_join_commit) writes the
 * granted record, bound to the NEW key's check value, BEFORE the key itself: a power cut between the two leaves the
 * previous key (or none), whose identity is derived as before and ignores the record; after both, the key and its
 * granted index are in force together. Never the net's key with the role's index, which is another member's.
 * NID_F_REG says this key had a member registry on this radio (net_reg.inc.c): one that is later missing was lost, and
 * is rebuilt with indices skipped rather than handed out again. It is kept by every write of the same key's record.
 *
 * Who: boot (nid_boot, once the menu prefs have restored the DMR ID), the key stores (radio_cfg.inc.c: nid_key_stored),
 * a grant (nid_grant: `cfg idx`; nid_join_live and nid_join_commit: a join), the wipe (nid_wipe), the setter
 * (nid_id_change_ok), the pre-key check (nid_tx_why), `cfg show` (nid_show), the registry's note (nid_note_registry,
 * net_reg.inc.c) and the reads of this radio's identity (nid_member). The console thread or boot; never a radio loop. */
#include "registry.h"           /* AESFH_REG_IDX_END: the net's index space (crypto-core) */
#define NID_MAGIC 0x4449454Eu       /* "NEID" little-endian */
#define NID_VER   1u                /* the only format read */
#define NID_F_GRANTED 0x0001u       /* flags: the index was granted by the net, not derived from the role */
#define NID_F_REG     0x0002u       /* flags: this key had a member registry on this radio (net_reg.inc.c) */
typedef struct {
    uint32_t magic, ver;
    uint16_t idx;                   /* this radio's member index: derived (the v3 role) or granted (NID_F_GRANTED) */
    uint16_t flags;                 /* NID_F_*; a record written before grants existed has 0 here: derived */
    uint32_t dmr_id;                /* the frozen DMR ID: the SRC of this radio's LC, the sender its voice key is for */
    uint32_t kcv;                   /* seed_kcv of the stored key this identity belongs to */
    uint32_t crc;
} nid_rec_t;                        /* 24 B */
#ifndef NID_FAULT_IN_RC             /* fault injection (R-C3): the identity in the radio record's object (nidhost) */
#define NID_OBJ NVO_NID
#else
#define NID_OBJ NVO_RC
#endif
_Static_assert(NVO_NID < NV_NOBJ, "the net identity has an object of the settings store");

/* The identity in force: valid = a stored key holds it (and so the DMR ID is frozen). RAM, derived at boot and at
 * every key store. Counted: derivations (a migration or a new key), records that did not save, refused ID changes. */
static struct { uint32_t dmr_id, kcv; uint16_t idx; uint8_t valid, granted, reg; } g_nid;
static uint32_t g_nid_derived, g_nid_savefail, g_nid_refused;
/* A join's grant for the root in use before it is stored (nid_join_live): idx while seed_kcv_live() == kcv. */
static struct { uint32_t kcv; uint16_t idx; uint8_t set; } g_nid_join;

static uint32_t nid_crc(const nid_rec_t *r){
    return dfu_crc32((const uint8_t *)r, (uint32_t)((const uint8_t *)&r->crc - (const uint8_t *)r));
}
/* One record, written whole: the identity of the key whose check value is kcv. 1 = stored. Every writer comes here. */
static int nid_put(uint16_t idx, uint16_t flags, uint32_t dmr_id, uint32_t kcv){
    nid_rec_t r;
    for(unsigned i = 0; i < sizeof r; i++) ((uint8_t *)&r)[i] = 0u;
    r.magic = NID_MAGIC; r.ver = NID_VER; r.idx = idx; r.flags = flags; r.dmr_id = dmr_id & 0x00FFFFFFu; r.kcv = kcv;
    r.crc = nid_crc(&r);
    if(nvs_put(NID_OBJ, NID_VER, &r, sizeof r)) return 1;
    g_nid_savefail++;
    return 0;
}
/* The stored record: 1 when present and well-formed (untrusted input: magic, version, CRC). */
static int nid_stored(nid_rec_t *r){
    return nvs_get(NID_OBJ, NID_VER, r, sizeof *r) && r->magic == NID_MAGIC && r->ver == NID_VER && nid_crc(r) == r->crc;
}

/* Derive the identity from the stored key (see the top of this file). 1 = a stored key holds one. */
static int nid_sync(void){
    rc_cfg_t f;
    if(!rc_cfg_stored(&f) || !rc_seed_ok(&f)){ aesfh_wipe(&f, sizeof f); g_nid.valid = 0; return 0; }
    const uint32_t kcv = seed_kcv(f.seed);
    /* the role stored with the key; a record saved before roles were stored has none: the live role then */
    const uint16_t idx = (uint16_t)(((f.seed_role & 0x80u) ? f.seed_role : v3lease_role_raw()) & 1u);
    aesfh_wipe(&f, sizeof f);
    nid_rec_t r;
    const int have = nid_stored(&r);
#ifndef NID_FAULT_NO_KCV            /* fault injection (R-C3): a record of another key is taken as this key's (nidhost) */
    const int same_key = have && r.kcv == kcv;
#else
    const int same_key = have;
#endif
    /* a granted index stays with its key whatever the role; a derived one follows the role */
#ifndef NID_FAULT_GRANT_LOST        /* fault injection (R-C3): a granted index falls back to the role (nreghost) */
    const int granted = same_key && (r.flags & NID_F_GRANTED);
#else
    const int granted = 0;
#endif
    g_nid.reg = (uint8_t)(same_key && (r.flags & NID_F_REG));   /* the same key keeps the note that it had a registry */
    if(same_key && (r.idx == idx || granted)){
        g_nid.idx = r.idx; g_nid.dmr_id = r.dmr_id; g_nid.kcv = kcv; g_nid.granted = (uint8_t)(granted != 0);
        g_nid.valid = 1; return 1; }
    /* the same key keeps its frozen ID; a new key (or none recorded) freezes the ID in use now */
    g_nid.idx = idx; g_nid.dmr_id = same_key ? r.dmr_id : (rid_dmr_id() & 0x00FFFFFFu); g_nid.kcv = kcv; g_nid.valid = 1;
    g_nid.granted = 0;
    g_nid_derived++;
    (void)nid_put(g_nid.idx, g_nid.reg ? NID_F_REG : 0u, g_nid.dmr_id, kcv);   /* in force for this boot; a failure retries */
    return 1;
}

/* This radio's control-plane index: a granted index while the key in use is the one it was granted under; else the
 * role (a derived identity's index is the role). Checked against the key IN USE, not the stored one: a re-pairing puts
 * its new root in use before it is stored, and sealing that net's messages under an index granted by another net could
 * collide with a member of the new one. */
static uint16_t nid_my_idx(uint16_t role){
    if(!(g_nid.valid && g_nid.granted) && !g_nid_join.set) return role;   /* nothing granted: no check value to take */
    const uint32_t live = seed_kcv_live();
#ifndef NID_FAULT_GRANT_ANY_KEY     /* fault injection (R-C3): a granted index used under any key in use (nidhost) */
    if(g_nid.valid && g_nid.granted && live == g_nid.kcv) return g_nid.idx;
#else
    if(g_nid.valid && g_nid.granted) return g_nid.idx;
#endif
#ifndef NID_FAULT_JOIN_ROLE_IDX     /* fault injection (R-C3): a joined root in use under the role's index (nreghost) */
    if(g_nid_join.set && live == g_nid_join.kcv) return g_nid_join.idx;   /* a join's root, not yet stored */
#endif
    return role;
}

/* A member index granted by the net for the stored key: a join's grant, or `cfg idx` (bench provisioning). The index
 * must be unique in the net: its (type, index, counter) blocks are this radio's alone, and the replay windows every
 * member keeps are per index. 1 = stored and in force; 0 = refused (no stored key; an index outside 0..AESFH_REG_IDX_END-1,
 * where 0xFFFE/0xFFFF are sentinels) or not stored (in force for nothing: the previous identity stays). */
static int nid_grant(uint16_t idx){
    if(idx >= AESFH_REG_IDX_END || !nid_sync()) return 0;
    if(!nid_put(idx, (uint16_t)(NID_F_GRANTED | (g_nid.reg ? NID_F_REG : 0u)), g_nid.dmr_id, g_nid.kcv)) return 0;
    g_nid.idx = idx; g_nid.granted = 1;
    v3lease_idx_sync();
    return 1;
}

/* A join's root is in use (pair_wire.inc.c pair_confirm_check, after pair_loaded): the index the master granted is this
 * radio's for that root from now on — the net's plan and its clock come over under it, before anything is stored. In RAM,
 * bound to the root's check value: a reject puts the previous key back and with it the previous index. */
static void nid_join_live(uint16_t idx, const uint8_t root[32]){
    if(idx >= AESFH_REG_IDX_END) return;
    g_nid_join.kcv = seed_kcv(root); g_nid_join.idx = idx; g_nid_join.set = 1u;
    v3lease_idx_sync();
}
/* The joiner's commit of a join (pair_wire.inc.c pair_decide): the granted identity first, bound to the new key (the
 * record nid_grant writes, for the key about to be stored), then the key and its role. 1 = both stored. A failure of the
 * first writes nothing more: the joined key stays in use for this boot under its granted index (nid_join_live), and the
 * next boot brings back what was stored (see the top of this file). */
static int radio_cfg_store_key(const uint8_t *seed, uint8_t raw_role);   /* radio_cfg.inc.c (earlier) */
static int nid_join_commit(uint16_t idx, uint32_t dmr_id, const uint8_t seed[32], uint8_t raw_role){
    if(idx >= AESFH_REG_IDX_END) return 0;
#ifndef NID_FAULT_JOIN_KEY_FIRST    /* fault injection (R-C3): the key, then nid_grant (nreghost: a cut between FAILS) */
    if(!nid_put(idx, NID_F_GRANTED, dmr_id, seed_kcv(seed))) return 0;
    return radio_cfg_store_key(seed, raw_role);
#else
    (void)dmr_id;
    if(!radio_cfg_store_key(seed, raw_role)) return 0;
    return nid_grant(idx);
#endif
}
/* A member registry was stored for the key in force (net_reg.inc.c): note it in the identity, once. */
static void nid_note_registry(void){
    if(!g_nid.valid || g_nid.reg) return;
    if(nid_put(g_nid.idx, (uint16_t)((g_nid.granted ? NID_F_GRANTED : 0u) | NID_F_REG), g_nid.dmr_id, g_nid.kcv)) g_nid.reg = 1u;
}
/* This radio's identity in its net: 1 = a stored key holds one, with *idx its member index, *dmr_id its frozen DMR ID
 * and *granted = the index was granted (a join, `cfg idx`), not derived from the role. */
static int nid_member(uint16_t *idx, uint32_t *dmr_id, int *granted){
    if(!g_nid.valid) return 0;
    if(idx) *idx = g_nid.idx;
    if(dmr_id) *dmr_id = g_nid.dmr_id;
    if(granted) *granted = g_nid.granted ? 1 : 0;
    return 1;
}

/* Boot, after prefs_load (the menu's Radio ID is restored) and radio_cfg_role_reconcile. */
static void nid_boot(void){
    const uint32_t d0 = g_nid_derived;
    if(nid_sync() && g_nid_derived != d0){
        puts_("boot: net identity set from the stored key: idx="); putdec(g_nid.idx);
        puts_(" DMR ID "); putdec(g_nid.dmr_id); puts_(" (frozen while the key is held)\n");
    }
    v3lease_idx_sync();
}
/* A key, or the role stored with it, was written (radio_cfg.inc.c): the identity follows the stored key. */
static void nid_key_stored(void){ (void)nid_sync(); v3lease_idx_sync(); }
/* `cfg wipe`: no key, no identity, no freeze. 1 = the record is gone (or was never there). */
static int nid_wipe(void){ g_nid.valid = 0; g_nid_join.set = 0u; return nvs_del(NID_OBJ); }

/* The freeze, for the one setter (radio_id.inc.c rid_set_dmr_id): 1 = this radio's DMR ID may become `id`. */
static int nid_id_change_ok(uint32_t id){
#ifndef NID_FAULT_FREEZE_BYPASSED   /* fault injection (R-C3): the setter is never refused (nidhost) */
    if(g_nid.valid && (id & 0x00FFFFFFu) != g_nid.dmr_id){ g_nid_refused++; return 0; }
#else
    (void)id;
#endif
    return 1;
}
static uint32_t nid_frozen_id(void){ return g_nid.dmr_id; }   /* `dmrid`'s refusal says which ID stays */
/* The pre-key check of an encrypted over (dmr_over), on the SRC its LC will carry: 0 = key it; 1 = no ID to key with
 * (0, or above 24 bits); 2 = this radio holds a net key and that SRC is not its frozen ID (changed outside this build,
 * or two stores that disagree). A receiver keys with what the LC says, so the over would still open, but the net knows
 * this radio by the frozen ID: refused and said, never silent. */
static int nid_tx_why(uint32_t src){
    if(src == 0u || src > 0x00FFFFFFu) return 1;
    if(g_nid.valid && src != g_nid.dmr_id) return 2;
    return 0;
}

/* `cfg show`'s NET line. */
static void nid_show(void){
    puts_("  NET: ");
    if(!g_nid.valid) puts_("none (no stored key: the DMR ID is not frozen)");
    else { puts_("idx="); putdec(g_nid.idx); puts_(g_nid.granted ? " (granted)" : " (the role)");
           puts_(" dmrid="); putdec(g_nid.dmr_id);
           puts_(" (frozen while this key is held; `cfg wipe` lifts it)"); }
    puts_(" derived="); putdec(g_nid_derived); puts_(" save-fails="); putdec(g_nid_savefail);
    puts_(" refused="); putdec(g_nid_refused); puts_("\n");
    if(g_nid.valid && (rid_dmr_id() & 0x00FFFFFFu) != g_nid.dmr_id){
        puts_("  Warning: the DMR ID in use ("); putdec(rid_dmr_id() & 0x00FFFFFFu);
        puts_(") is not the frozen one: encrypted TX is refused until `dmrid "); putdec(g_nid.dmr_id); puts_("`\n");
    }
}

/* `cfg idx [<n>]` — the member index in force, or a granted one for the stored key (bench provisioning of a net of more
 * than two before a join; the join calls the same nid_grant). DECIMAL. Refused: mid-call (a new index re-initialises
 * the call state machine: it would end the call, as `cfg wipe` is refused for), an index outside 0..AESFH_REG_IDX_END-1,
 * one the roster has heard from another DMR ID (indices are one per radio), no stored key. */
static uint32_t pb_dmrid_for_idx(uint16_t idx);   /* phonebook.inc.c: the DMR ID heard under a net index, 0 = unknown */
static void nid_cfg_idx(int argc, char *argv[]){
    if(argc < 3){
        puts_("cfg idx: "); putdec(g_my_idx); puts_(g_nid.valid && g_nid.granted ? " (granted)\n" : " (the role)\n"); return; }
    if(rid_busy()){ puts_("cfg idx: refused — a call is up\n"); return; }
    const uint32_t v = parse_dec(argv[2], MP_DEC_BAD);
    if(v >= AESFH_REG_IDX_END){ puts_("cfg idx: REFUSED — 0..65533, decimal\n"); return; }
    { const uint32_t d = pb_dmrid_for_idx((uint16_t)v);
      if(d && d != (rid_dmr_id() & 0x00FFFFFFu)){
          puts_("cfg idx: REFUSED — heard from DMR ID "); putdec(d); puts_("\n"); return; } }
    if(!nid_grant((uint16_t)v)){
        puts_(g_nid.valid ? "cfg idx: FAILED — not saved (`nv`)\n" : "cfg idx: REFUSED — no stored key\n");
        return; }
    puts_("cfg idx: "); putdec(v); puts_(" (granted)\n");
}

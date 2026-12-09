/* net_reg.inc.c — the net's member registry on this radio: which DMR ID holds which member index, which index the next
 * joiner gets, and how the registry moves between the radios of the net.
 *
 * What it is. crypto-core registry.c owns the rules (grow-only, one index per DMR ID, no DMR ID twice, no two IDs
 * sharing their low 16 bits, 0 / 0xFFFF reserved, merge = union or a reported conflict) and the encoding. This unit is
 * the firmware's instance: one registry, of the key this radio holds, stored as its own object of the NAND settings
 * store (NVO_REG) beside the hop plan's records, and the glue that moves it.
 *
 * Why every member holds it. The master assigns indices, and any member can become master (a grant, a forced
 * takeover). So the registry travels with mastership: the master sends it to the whole net after every join and in
 * front of every mastership grant (bandplan_wire.inc.c, AESFH_CT_CFG_REG pages), and every member merges what it hears.
 * A forced takeover cannot ask the old master what it granted since this radio last heard, so it skips the next
 * NREG_SKIP indices (nreg_force_skip) instead of handing one out twice.
 *
 * The rules that make a join safe, and where each is kept:
 *   · write-ahead: a joiner's index is in the stored registry BEFORE the CONFIRM that grants it can air
 *     (nreg_admit). A power cut after that leaves the index used, never free: a retry gets the next one.
 *   · a DMR ID is never admitted twice, not even one whose join failed: the voice key of every over is derived from the
 *     sender's DMR ID (voice key v2), so two radios on one ID under one key would share keystream. A member that was
 *     wiped and joins again does so under a new DMR ID.
 *   · a merge that disagrees is reported, never resolved: which radio keeps an identity is the operator's decision.
 *
 * Bound to the key. The record carries the check value of the key it belongs to; a registry of another key is not this
 * key's. With none stored for the key in force it is rebuilt from what this radio knows (nreg_rebuild):
 *   · a radio with a granted index (a join, `cfg idx`): itself at that index (the master's next send fills in the rest);
 *   · a radio of a pair made before registries existed: itself at its role, the other radio at the other role with its
 *     DMR ID from the roster, next = 2. Until the roster knows the other radio's DMR ID the registry cannot check a
 *     joiner against it, so invites are refused (NREG_W_PEER) until it does;
 *   · a key that HAD a registry on this radio (net_ident.inc.c NID_F_REG) lost it: rebuilt as above and NREG_SKIP
 *     indices skipped, so none it may have granted is handed out again.
 * And before an index is granted, the roster's members (phonebook.inc.c: every radio heard under the key, with the DMR ID
 * it announced) are taken in, and `next` rises past every index the roster has heard (nreg_take_roster): a net whose
 * members were given indices by hand (`cfg idx`) has members no registry recorded, and their indices and IDs are taken.
 *
 * The control plane's turns (a Radio Check's answers, time-sync replies) go by index; the last turn is one past the
 * highest index this radio knows of, the roster's and the registry's members' (nreg_idx_end, phonebook.inc.c
 * pb_idx_end). Not `next`: indices skipped or granted to a join that failed are held by no radio.
 *
 * Who: pair_wire.inc.c (the invite's checks, the admit, a new net's and a joiner's registry at the confirm),
 * bandplan_store.inc.c (a forced takeover, `plan net`), bandplan_wire.inc.c (the pages, the broadcast). The console
 * thread; the store is never written while a call is up (nreg_service holds a merged registry until it is not). */
#define MON_UNIT_NETREG 1
#include "pairwiz.h"     /* an invite's refusal, as the wizard says it */

#define NREG_MAGIC   0x4745524Eu                          /* "NREG" little-endian */
#define NREG_VER     1u
#define NREG_SER_MAX AESFH_REG_SER_LEN(AESFH_REG_MAX)     /* 164 */
#define NREG_RF_PEER 0x0001u                              /* the other member of a migrated pair is not known yet */
typedef struct {
    uint32_t magic, ver;
    uint32_t kcv;                   /* seed_kcv of the key this registry belongs to */
    uint16_t len;                   /* bytes of ser in use */
    uint16_t flags;                 /* NREG_RF_* */
    uint8_t  ser[NREG_SER_MAX];     /* aesfh_reg_serialise */
    uint32_t crc;
} nreg_rec_t;                       /* 184 B */
_Static_assert(sizeof(nreg_rec_t) <= NV_MAX, "the member registry is one object of the settings store");
_Static_assert(NVO_REG < NV_NOBJ, "the member registry has an object of the settings store");

/* A forced takeover's skip. The joins the old master could have made that this radio has not heard of: each one is a
 * person at the master typing a code (a minute or more), and the master sends its registry to the net after every one.
 * 16 covers a long silence; it costs 16 of the 65,534 indices. */
#define NREG_SKIP    16u
/* The send after a join: twice, NREG_BCAST_GAP_MS apart (a group send is unacknowledged). */
#define NREG_BCAST_TRIES   2u
#define NREG_BCAST_GAP_MS  8000u
/* Members per page: a page is the registry encoding of up to 11 members (4 + 5 x 11 = 59 B), what one control message
 * carries (bandplan_wire.inc.c asserts it against the transport). */
#define NREG_PAGE_N  11u

/* Why an invite cannot start (nreg_invite_why). */
enum { NREG_W_OK = 0, NREG_W_NOKEY, NREG_W_LIVEKEY, NREG_W_NOTMASTER, NREG_W_PEER, NREG_W_SELF, NREG_W_FULL };
/* Admission refusals beyond the registry's own (AESFH_REG_E_*): the joiner is refused with one of these. */
#define NREG_E_SAVE  0x10u          /* the registry with the new member did not store: no index is granted */
#define NREG_E_NONE  0x11u          /* no registry to admit against */

static aesfh_reg_t g_nreg;          /* the registry of the key g_nreg_kcv */
static uint32_t g_nreg_kcv;
static uint8_t  g_nreg_have;        /* g_nreg is loaded or rebuilt for g_nreg_kcv */
static uint8_t  g_nreg_peer;        /* NREG_RF_PEER is set: g_nreg_peer_idx's DMR ID is not known */
static uint16_t g_nreg_peer_idx;
static uint8_t  g_nreg_dirty;       /* merged, not stored yet */
static uint32_t g_nreg_bcast_at;    /* g_menu_ms of the next send of the registry */
static uint8_t  g_nreg_bcast_n;     /* sends still owed */
static uint32_t g_nreg_bcast_to;    /* a join's new member (its DMR ID), sent the registry under the ARQ as well; 0 = none */
static uint32_t g_nreg_admits, g_nreg_refused, g_nreg_saves, g_nreg_savefail, g_nreg_rebuilt, g_nreg_lost, g_nreg_skips;
static uint32_t g_nreg_pg_tx, g_nreg_pg_rx, g_nreg_pg_bad, g_nreg_merged, g_nreg_conflicts, g_nreg_pg_full;
static uint32_t g_nreg_pg_txj;      /* pages given to the ARQ for a joiner (g_nreg_bcast_to) */
static uint32_t g_nreg_roster_rej;  /* roster members the registry's rules refused (nreg_take_roster) */
static aesfh_reg_conflict g_nreg_conf;   /* the last conflict a merge reported (`plan net` shows it) */

static uint32_t nreg_crc(const nreg_rec_t *r){
    return dfu_crc32((const uint8_t *)r, (uint32_t)((const uint8_t *)&r->crc - (const uint8_t *)r));
}
/* Store `r` as the registry of the key in force. 1 = stored (read back by the store); the identity notes that this key
 * has a registry (NID_F_REG), so a later loss of it is known. */
static int nreg_store(const aesfh_reg_t *r){
    nreg_rec_t rec;
    for(unsigned i = 0; i < sizeof rec; i++) ((uint8_t *)&rec)[i] = 0u;
    rec.magic = NREG_MAGIC; rec.ver = NREG_VER; rec.kcv = g_nreg_kcv;
    rec.flags = (uint16_t)(g_nreg_peer ? NREG_RF_PEER : 0u);
    rec.len = (uint16_t)aesfh_reg_serialise(r, rec.ser, sizeof rec.ser);
    rec.crc = nreg_crc(&rec);
    if(!rec.len || !nvs_put(NVO_REG, NREG_VER, &rec, sizeof rec)){ g_nreg_savefail++; return 0; }
    g_nreg_saves++; g_nreg_dirty = 0u;
    nid_note_registry();
    return 1;
}
/* A migrated pair's other member, from the roster once it knows it (its NAME advert or a time-sync tail). 1 = filled
 * (store = 1: and stored). */
static int nreg_fill_peer(int store){
    if(!g_nreg_peer) return 0;
    const uint32_t id = pb_dmrid_for_idx(g_nreg_peer_idx) & 0x00FFFFFFu;
    if(!id || aesfh_reg_put(&g_nreg, g_nreg_peer_idx, id) != AESFH_REG_OK) return 0;
    g_nreg_peer = 0u;
    if(store) (void)nreg_store(&g_nreg);
    return 1;
}
/* No registry stored for the key in force: rebuild one from what this radio knows (see the top of this file). */
static void nreg_rebuild(void){
    const int had = g_nid.reg != 0u;                       /* before this rebuild's own store sets it */
    aesfh_reg_init(&g_nreg); g_nreg_peer = 0u; g_nreg_rebuilt++;
    (void)aesfh_reg_put(&g_nreg, g_nid.idx, g_nid.dmr_id);   /* a reserved own ID is left out: nreg_invite_why refuses */
    if(!g_nid.granted && g_nid.idx < 2u){
        /* a pair: the other radio holds the other role's index */
        g_nreg_peer_idx = (uint16_t)(1u - g_nid.idx); g_nreg_peer = 1u;
        if(g_nreg.next < 2u) aesfh_reg_skip(&g_nreg, (uint16_t)(2u - g_nreg.next));
        (void)nreg_fill_peer(0);
    }
#ifndef NREG_FAULT_LOST_NO_SKIP     /* fault injection (R-C3): a lost registry hands its indices out again (nreghost) */
    if(had){ aesfh_reg_skip(&g_nreg, NREG_SKIP); g_nreg_lost++; }
#endif
    (void)nreg_store(&g_nreg);
}
/* The registry of the stored key, loaded or rebuilt once per key. 1 = there is one (g_nreg_peer may still be set). */
static int nreg_ready(void){
    if(!g_nid.valid){ g_nreg_have = 0u; return 0; }
    if(g_nreg_have && g_nreg_kcv == g_nid.kcv){ (void)nreg_fill_peer(1); return 1; }
    g_nreg_kcv = g_nid.kcv; g_nreg_have = 1u; g_nreg_dirty = 0u;
    nreg_rec_t rec;
    if(nvs_get(NVO_REG, NREG_VER, &rec, sizeof rec) && rec.magic == NREG_MAGIC && rec.ver == NREG_VER && nreg_crc(&rec) == rec.crc
       && rec.kcv == g_nid.kcv && rec.len <= sizeof rec.ser){
        aesfh_reg_t t;                                     /* decoded aside: a refused record leaves nothing half-read */
        if(aesfh_reg_deserialise(&t, rec.ser, rec.len) == rec.len){
            g_nreg = t;
            g_nreg_peer = (uint8_t)((rec.flags & NREG_RF_PEER) && !g_nid.granted && g_nid.idx < 2u);
            g_nreg_peer_idx = (uint16_t)(1u - (g_nid.idx & 1u));
            if(g_nreg_peer && aesfh_reg_id(&g_nreg, g_nreg_peer_idx)) g_nreg_peer = 0u;
            (void)nreg_fill_peer(1);
            return 1;
        }
    }
    nreg_rebuild();
    return 1;
}
/* One past the highest member index of the registry in RAM, 0 = none (phonebook.inc.c pb_idx_end: the last turn).
 * RAM only: it is read on paths that may not write the store. nreg_service loads the registry at the first quiet tick. */
static uint32_t nreg_idx_end(void){
    if(!g_nreg_have || !g_nid.valid || g_nreg_kcv != g_nid.kcv || !g_nreg.n) return 0u;
    return (uint32_t)g_nreg.idx[g_nreg.n - 1u] + 1u;     /* indices are strictly increasing */
}
/* The roster's members into a registry about to grant an index (see the top of this file): a member with a DMR ID the
 * registry's rules accept is put at its index (one they refuse is counted: `plan net` roster-rej=), and `next` rises past
 * every index the roster has heard, its DMR ID known or not. */
static void nreg_take_roster(aesfh_reg_t *t){
    uint16_t idx; uint32_t id;
    for(unsigned i = 0; pb_entry_at(i, &idx, &id); i++){
        id &= 0x00FFFFFFu;
        if(!id || aesfh_reg_id(t, idx) == id) continue;
        if(aesfh_reg_put(t, idx, id) != AESFH_REG_OK) g_nreg_roster_rej++;
    }
    const uint32_t end = pb_idx_end();
    if(end > t->next && end <= AESFH_REG_IDX_END) aesfh_reg_skip(t, (uint16_t)(end - t->next));
}
/* The key in force changed (a pairing's or a join's confirm, a wipe): the next use loads or rebuilds for it. */
static void nreg_key_changed(void){ g_nreg_have = 0u; g_nreg_bcast_n = 0u; g_nreg_bcast_to = 0u; }

/* May this radio invite another into its net? NREG_W_OK, or why not. The key in use must be the stored one (the root is
 * read by radio_cfg.inc.c, its owner): a test key, or a pairing not answered yet, is not the net the registry is for. */
static int nreg_invite_why(void){
    if(!g_nid.valid) return NREG_W_NOKEY;
    if(radio_cfg_stored_seed_differs()) return NREG_W_LIVEKEY;
#ifndef NREG_FAULT_INVITE_ANY       /* fault injection (R-C3): a radio that is not the master invites (nreghost) */
    if(!bp_is_master()) return NREG_W_NOTMASTER;
#endif
    if(!nreg_ready()) return NREG_W_NOKEY;
    if(g_nreg_peer) return NREG_W_PEER;
    if(aesfh_reg_find(&g_nreg, g_nid.dmr_id) != (int)g_nid.idx) return NREG_W_SELF;   /* its own ID cannot be a member */
    if(g_nreg.n >= AESFH_REG_MAX || g_nreg.next >= AESFH_REG_IDX_END) return NREG_W_FULL;
    return NREG_W_OK;
}
/* Admit a joiner: the rules, the next index, and the registry STORED with it — before the CONFIRM that grants the index
 * can air. AESFH_REG_OK with *idx, or the refusal (an AESFH_REG_E_* or NREG_E_*). Nothing changes on a refusal. */
static int nreg_admit(uint32_t dmr_id, uint16_t *idx){
    if(!nreg_ready() || g_nreg_peer){ g_nreg_refused++; return NREG_E_NONE; }
    aesfh_reg_t t = g_nreg;
#ifndef NREG_FAULT_ROSTER_IGNORED   /* fault injection (R-C3): an index the roster has heard is granted again (nreghost) */
    nreg_take_roster(&t);
#endif
    int e = aesfh_reg_add(&t, dmr_id, idx);
    if(e != AESFH_REG_OK){ g_nreg_refused++; return e; }
#ifndef NREG_FAULT_GRANT_UNSAVED    /* fault injection (R-C3): the index is granted before it is stored (nreghost) */
    if(!nreg_store(&t)){ g_nreg_refused++; return NREG_E_SAVE; }
#endif
    g_nreg = t; g_nreg_admits++;
    return AESFH_REG_OK;
}
/* The two radios of a new net (a pairing, not a join): may they be one? AESFH_REG_OK or the registry's refusal. */
static int nreg_pair_check(uint32_t init_id, uint32_t join_id){
    aesfh_reg_t t; int e;
    aesfh_reg_init(&t);
    e = aesfh_reg_put(&t, 0u, init_id);
    return e != AESFH_REG_OK ? e : aesfh_reg_put(&t, 1u, join_id);
}
/* A new net's registry, at its pairing's confirm, once the new key is stored (g_nid is its identity): initiator 0,
 * joiner 1. 1 = stored. */
static int nreg_new_net(uint32_t init_id, uint32_t join_id){
    nreg_key_changed();
    if(!g_nid.valid) return 0;
    g_nreg_kcv = g_nid.kcv; g_nreg_have = 1u; g_nreg_peer = 0u;
    aesfh_reg_init(&g_nreg);
    if(aesfh_reg_put(&g_nreg, 0u, init_id) != AESFH_REG_OK || aesfh_reg_put(&g_nreg, 1u, join_id) != AESFH_REG_OK){
        g_nreg_have = 0u; return 0; }                       /* refused at the exchange (nreg_pair_check); rebuilt if met */
    return nreg_store(&g_nreg);
}
/* A forced takeover: skip what the old master may have granted unheard, stored before this radio can grant anything. */
static void nreg_force_skip(void){
    if(!nreg_ready()) return;
#ifndef NREG_FAULT_FORCE_NO_SKIP    /* fault injection (R-C3): a takeover grants the old master's next index again (nreghost) */
    aesfh_reg_skip(&g_nreg, NREG_SKIP);
#endif
    g_nreg_skips++;
    (void)nreg_store(&g_nreg);
}

/* Page `pg` of the registry, encoded (registry.h) into out: bytes, or 0 when there is no such page. A page is a registry
 * of its own (its members and the whole registry's next), so a receiver merges each page as it comes, in any order. */
static unsigned nreg_page(uint8_t *out, unsigned max, unsigned pg){
    aesfh_reg_t s; unsigned i, first = pg * NREG_PAGE_N;
    if(!nreg_ready() || first >= g_nreg.n) return 0u;
    aesfh_reg_init(&s);
    for(i = first; i < g_nreg.n && i < first + NREG_PAGE_N; i++) (void)aesfh_reg_put(&s, g_nreg.idx[i], g_nreg.id[i]);
    if(g_nreg.next > s.next) s.next = g_nreg.next;
    return (unsigned)aesfh_reg_serialise(&s, out, max);
}
/* A page heard from the net (an authenticated CFG_REG). Merged into this radio's registry: a member it did not know is
 * added and `next` only rises; a page that disagrees (one index, two DMR IDs; one DMR ID, two indices; a low-16 clash)
 * is a CONFLICT — counted, shown and on the screen, and nothing of it is merged. 1 = merged (or nothing new). */
static int nreg_rx_page(const uint8_t *p, unsigned n){
    aesfh_reg_t pg, t; aesfh_reg_conflict c;
    if(!nreg_ready()) return 0;                            /* no key held: not this radio's net */
    if(!aesfh_reg_deserialise(&pg, p, n)){ g_nreg_pg_bad++; return 0; }
    g_nreg_pg_rx++;
    t = g_nreg;
    const int e = aesfh_reg_merge(&t, &pg, &c);
#ifdef NREG_FAULT_CONFLICT_SILENT   /* fault injection (R-C3): a conflict is not reported (bpwrxhost) */
    if(e == AESFH_REG_E_CONFLICT) return 0;
#endif
    if(e == AESFH_REG_E_CONFLICT){ g_nreg_conflicts++; g_nreg_conf = c; ui_notify(UI_WARN, "NET MEMBER CONFLICT"); return 0; }
    if(e != AESFH_REG_OK){ g_nreg_pg_full++; return 0; }
    if(t.n != g_nreg.n || t.next != g_nreg.next){
        g_nreg = t; g_nreg_merged++; g_nreg_dirty = 1u;
        if(g_nreg_peer && aesfh_reg_id(&g_nreg, g_nreg_peer_idx)) g_nreg_peer = 0u;
    }
    return 1;
}
/* The console thread's idle tick (bandplan_wire.inc.c bpw_service, never under a call): a merged registry is stored. */
static void nreg_service(void){
    if(g_nid.valid && (!g_nreg_have || g_nreg_kcv != g_nid.kcv)) (void)nreg_ready();   /* loaded once per key */
    if(g_nreg_dirty && g_nreg_have && g_nid.valid && g_nreg_kcv == g_nid.kcv) (void)nreg_store(&g_nreg);
}
/* Send the registry to the net `delay_ms` from now (g_menu_ms), `tries` times (0 = NREG_BCAST_TRIES, a join's).
 * `joiner` (a join's new member, its DMR ID; 0 = none) is also sent it individually, under the ARQ, with the first try
 * (#155): the group tries are unacknowledged, and the joiner is the one radio that must have it. A joiner still owed one
 * is kept when a later send is asked for without one. (Retracted 2026-12-08: "the joiner is sure to be airing its own
 * first messages then" — inferred, never observed; the miss that suggested it was a joiner hopping off the bench
 * master's channel; bandplan_wire.inc.c bpw_service.) */
static void nreg_bcast_soon(uint32_t delay_ms, uint8_t tries, uint32_t joiner){
    g_nreg_bcast_at = g_menu_ms + delay_ms; g_nreg_bcast_n = (uint8_t)(tries ? tries : NREG_BCAST_TRIES);
    if(joiner) g_nreg_bcast_to = joiner;
}
static int  nreg_bcast_due(uint32_t now_ms){
    return g_nreg_bcast_n && (int32_t)(now_ms - g_nreg_bcast_at) >= 0;
}
static void nreg_bcast_done(uint32_t now_ms){
    if(g_nreg_bcast_n) g_nreg_bcast_n--;
    g_nreg_bcast_at = now_ms + NREG_BCAST_GAP_MS;
}

/* An invite's refusal as the wizard's reason (pairwiz.h). */
static uint8_t nreg_invite_pwzf(int w){
    return (uint8_t)(w == NREG_W_NOTMASTER ? PWZF_NOTMASTER : w == NREG_W_FULL ? PWZF_NETFULL : PWZF_NONET);
}
/* `plan net` */
static const char *nreg_why_text(int w){
    switch(w){
    case NREG_W_NOKEY:     return "this radio holds no stored net key";
    case NREG_W_LIVEKEY:   return "the key in use is not the stored one (a test key, or a pairing not finished)";
    case NREG_W_NOTMASTER: return "only the net's master invites (this radio is not master)";
    case NREG_W_PEER:      return "the other member's DMR ID is not known yet (its name has not been heard)";
    case NREG_W_SELF:      return "this radio's own DMR ID cannot be a member (reserved low 16 bits)";
    case NREG_W_FULL:      return "the registry is full";
    default:               return "ready";
    }
}
static void nreg_show(void){
    if(!nreg_ready()){ puts_("net: no stored key — no member registry\n"); return; }
    puts_("net: members="); putdec(g_nreg.n); puts_(" next="); putdec(g_nreg.next);
    puts_(" kcv="); puthex32(g_nreg_kcv);
    puts_(g_nreg_peer ? " PEER-UNKNOWN" : "");
    puts_(" invite: "); puts_(nreg_why_text(nreg_invite_why())); puts_("\n");
    for(unsigned i = 0; i < g_nreg.n; i++){
        puts_("  ["); putdec(g_nreg.idx[i]); puts_("] "); putdec(g_nreg.id[i]);
        { const char *nm = pb_name_for_dmrid(g_nreg.id[i]); if(nm){ puts_(" "); puts_(nm); } }
        puts_(g_nreg.idx[i] == g_nid.idx && g_nreg.id[i] == g_nid.dmr_id ? " (this radio)" : "");
        puts_("\n");
    }
    puts_("  admits="); putdec(g_nreg_admits); puts_(" refused="); putdec(g_nreg_refused);
    puts_(" saves="); putdec(g_nreg_saves); puts_(" savefail="); putdec(g_nreg_savefail);
    puts_(" rebuilt="); putdec(g_nreg_rebuilt); puts_(" lost="); putdec(g_nreg_lost); puts_(" skips="); putdec(g_nreg_skips);
    puts_(" roster-rej="); putdec(g_nreg_roster_rej);
    puts_("\n  pages tx="); putdec(g_nreg_pg_tx); puts_("/rx="); putdec(g_nreg_pg_rx); puts_(" bad="); putdec(g_nreg_pg_bad);
    puts_(" to-joiner="); putdec(g_nreg_pg_txj); puts_(g_nreg_bcast_to ? " (owed)" : "");
    puts_(" merged="); putdec(g_nreg_merged); puts_(" full="); putdec(g_nreg_pg_full); puts_(" conflicts="); putdec(g_nreg_conflicts);
    if(g_nreg_conflicts){
        puts_("\n  Warning: last conflict: ");
        puts_(g_nreg_conf.kind == AESFH_REG_C_IDX ? "one index, two DMR IDs" :
              g_nreg_conf.kind == AESFH_REG_C_ID  ? "one DMR ID, two indices" : "two DMR IDs share their low 16 bits");
        puts_(" — here ["); putdec(g_nreg_conf.idx_a); puts_("] "); putdec(g_nreg_conf.id_a);
        puts_(", heard ["); putdec(g_nreg_conf.idx_b); puts_("] "); putdec(g_nreg_conf.id_b);
        puts_(" (nothing merged: decide which radio keeps it)");
    }
    puts_(g_nreg_bcast_n ? "  SEND PENDING" : "");
    puts_("\n");
}

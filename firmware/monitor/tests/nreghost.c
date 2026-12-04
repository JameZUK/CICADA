/* nreghost — the net's member registry (net_reg.inc.c) and a join's commit (net_ident.inc.c nid_join_commit), proven
 * against the real NAND settings store (nvstore.h) on the chip model (nandsim.h), with the real radio record
 * (radio_cfg.inc.c), the real DMR ID setter (radio_id.inc.c) and crypto-core's registry rules (registry.c).
 *
 * What it proves:
 *   migrate:     a pair made before registries existed gets {its role: its DMR ID, the other role: the peer's DMR ID from
 *                the roster}, next = 2; until the roster knows the peer an invite is refused (it could not check a joiner
 *                against that member), and the registry is stored once it does;
 *   admit:       the registry's rules at admission (a DMR ID twice, a low-16 clash, reserved 0 / 0xFFFF), and a DMR ID
 *                whose join did not complete is never admitted again;
 *   writeahead:  an admitted index is STORED before it is granted: a power cut after the grant, then a retry, gets a NEW
 *                index; a store that fails grants nothing;
 *   takeover:    a forced takeover skips NREG_SKIP indices, stored; a registry that existed for the key and was lost is
 *                rebuilt with the skip, and a first migration is not;
 *   invite:      only the master invites, with the stored key in use;
 *   roster:      members given indices by hand (`cfg idx`, so no registry recorded them) are taken in before a grant:
 *                the joiner gets an index past every one the roster has heard, and a member's DMR ID is refused to it;
 *                the last turn (pb_idx_end) counts the registry's members;
 *   commit:      a joiner's commit writes the granted identity before the key: a power cut between leaves the previous key
 *                with its own identity, and after both the key holds its granted index whatever role is stored with it;
 *   live:        from the moment a join's root is in use (unsaved) this radio's index is the granted one, not the role's;
 *                the previous key back in use brings back its own;
 *   newnet:      a new net's registry at a pairing's confirm.
 * Fault injection (R-C3, the Makefile): each fault below must FAIL, in the check that guards it. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "kdf.h"          /* aesfh_wipe (crypto-core) */
#include "sha256.h"       /* seed_kcv */
#include "monparse.h"     /* the console's number parsing (radio_id.inc.c's `dmrid`) */
#include "registry.h"     /* the registry's rules (crypto-core) */

static int fails;
#define CK(c, ...) do{ if(!(c)){ fails++; printf("  FAIL %s ", g_where); printf(__VA_ARGS__); printf("\n"); } \
                       else if(g_verbose){ printf("  ok   %s ", g_where); printf(__VA_ARGS__); printf("\n"); } }while(0)
static const char *g_where = ""; static int g_verbose;

/* ── the console, the fault ring, the screen ────────────────────────────────────────────────────────────────────────── */
static void puts_(const char *s) { if (g_verbose > 1) fputs(s, stdout); }
static void putdec(uint32_t v) { if (g_verbose > 1) printf("%u", v); }
static void puthex32(uint32_t v) { (void)v; }
static void __attribute__((unused)) puthex(uint32_t v, int n) { (void)v; (void)n; }
static void __attribute__((unused)) putc_(char c) { (void)c; }
enum { E_NAND_WRITE = 0x0403 };
static void fault_note(uint16_t code, uint8_t sub, uint8_t a, uint8_t b) { (void)code; (void)sub; (void)a; (void)b; }
enum { UI_INFO = 0, UI_WARN };
static unsigned g_warns;
static void ui_notify(int lvl, const char *s) { (void)s; if (lvl == UI_WARN) g_warns++; }

/* ── the store: the one seam; the seal as the identity (nidhost does the same: the seal is not the question) ────────── */
#include "nvhost_seam.h"
static int nvs_get_sealed(uint32_t id, uint32_t ver, void *dst, uint32_t n) { return nvs_get(id, ver, dst, n); }
static int nvs_put_sealed(uint32_t id, uint32_t ver, const void *src, uint32_t n) { return nvs_put(id, ver, src, n); }
static int nvk_kek_clear(void) { return 1; }

/* ── the radio state radio_cfg reads and writes ─────────────────────────────────────────────────────────────────────── */
#include "txpower.h"
enum { MODE_OFF = 0, MODE_ANALOG = 1, MODE_DMR = 2 };
static uint32_t g_cur_khz = 440000u, g_chan_khz = 440000u;
static uint8_t  g_mode = MODE_DMR, g_enc_on = 1u, g_dmr_cc = 1u, g_pttp_cc, g_pttp_enc, g_pttp_pl, g_tx_pl = 1u, g_fh_legacy_off, g_vlow_apc;
static uint8_t  g_hseed[32];
static struct { int pending; } g_pend;
static const uint8_t *pair_pend_seed_to_persist(const void *p, const uint8_t *live) { (void)p; return live; }
static uint8_t pair_pend_role_to_persist(const void *p, uint8_t raw) { (void)p; return raw; }
static uint8_t pair_keep_mode(void) { return g_mode; }
static uint8_t pair_keep_cc(void) { return g_dmr_cc; }
static int enc_operator(void) { return g_enc_on; }
static void ctl_seq_key_saved(void) { }
static void ctl_seq_key_replaced(void) { }
static const char *mon_mode_name(uint8_t m) { return m == MODE_DMR ? "DMR" : "ANALOG"; }
static uint8_t g_role_raw = 3u;                              /* the v3 lease role: bit0 role, bit1 assigned */
static uint8_t v3lease_role_raw(void) { return g_role_raw; }
static int     chan_flash_show(void) { return 0; }
static int     v3lease_put_role(uint8_t raw) { g_role_raw = raw; return 1; }
#include "radio_cfg.inc.c"
static void prefs_show_line(void) { }
static int  prefs_wipe(void) { return 1; }
static int  chan_store_wipe(void) { return 1; }
static int  bpc_store_wipe(void) { return nvs_del(NVO_REG); }   /* bandplan_chan.inc.c's wipe takes the registry */

/* ── radio_id.inc.c: the DMR ID and its one setter ─────────────────────────────────────────────────────────────────── */
#define MON_UNIT_CMD_SYS 1
#define MON_UNIT_IO 1
#define MON_UNIT_PANEL 1
#define MON_UNIT_VOICE 1
static uint32_t host_reg(uint32_t a) { return a == 0x1FFFF7E4u ? 0x11223344u : a == 0x1FFFF7E8u ? 0x55667788u : 0x99AABBCCu; }
#define REG(a) host_reg(a)
static uint8_t g_fl_jedec_ok, g_fl_jedec[3];
#define DMR_ID_MIN 1u
#define DMR_ID_MAX 16776415u
static volatile uint8_t g_tx_active;
static int g_rx_call; static int radio_rx_call_active(void) { return g_rx_call; }
static void call_identity_follow(void) { }
static uint8_t g_dmr_lc_priv = 1u;
static int prefs_save(void) { return 1; }
static int streq(const char *a, const char *b) { while (*a && *a == *b) { a++; b++; } return *a == *b; }
static int is_sp(char c) { return mp_is_sp(c); }
static uint32_t parse_num(const char *s, int *ok) { return mp_parse_num(s, ok); }
static void dmr_build_lc(uint8_t *lc);
static void dmr_get_lc(uint8_t *lc) { dmr_build_lc(lc); }
#include "radio_id.inc.c"
static uint32_t parse_dec(const char *s, uint32_t def) { return mp_parse_dec(s, def); }   /* `cfg idx` */
static uint16_t g_my_idx = 0xFFFFu;
static uint16_t nid_my_idx(uint16_t role);
static void v3lease_idx_sync(void) { g_my_idx = nid_my_idx((uint16_t)(g_role_raw & 1u)); }
#include "net_ident.inc.c"

/* ── what net_reg.inc.c asks of the rest of the radio: the roster's peer, mastership, the console clock ─────────────── */
static uint32_t g_pb_peer_idx = 0xFFFFu, g_pb_peer_id;      /* the roster knows the peer at this index (0 = not yet) */
static uint32_t pb_dmrid_for_idx(uint16_t idx) { return idx == g_pb_peer_idx ? g_pb_peer_id : 0u; }
/* the roster's other entries (phonebook.inc.c): radios heard under the key, by index, with the DMR ID they announced */
static struct { uint16_t idx; uint32_t id; } g_roster[4]; static unsigned g_roster_n;
static int pb_entry_at(unsigned i, uint16_t *idx, uint32_t *id)
{
    if (i < g_roster_n) { *idx = g_roster[i].idx; *id = g_roster[i].id; return 1; }
    if (i == g_roster_n && g_pb_peer_idx != 0xFFFFu) { *idx = (uint16_t)g_pb_peer_idx; *id = g_pb_peer_id; return 1; }
    return 0;
}
static uint32_t nreg_idx_end(void);
static uint32_t pb_idx_end(void)                             /* phonebook.inc.c's: the roster's end and the registry's */
{
    uint32_t e = nreg_idx_end(); uint16_t x; uint32_t d;
    for (unsigned i = 0; pb_entry_at(i, &x, &d); i++) if ((uint32_t)x + 1u > e) e = (uint32_t)x + 1u;
    return e;
}
static const char *pb_name_for_dmrid(uint32_t id) { (void)id; return 0; }
static int g_host_master = 1; static int bp_is_master(void) { return g_host_master; }
static uint32_t g_menu_ms;
#include "net_reg.inc.c"

static const uint8_t SEED_A[32] = { 0x21, 0x32, 0x43, 0x54, 0x65, 0x76, 0x87, 0x98, 0xA9, 0xBA, 0xCB, 0xDC, 0xED, 0xFE, 0x0F, 0x10,
                                    0x2F, 0x3E, 0x4D, 0x5C, 0x6B, 0x7A, 0x89, 0x98, 0xA7, 0xB6, 0xC5, 0xD4, 0xE3, 0xF2, 0x01, 0x12 };
static const uint8_t SEED_B[32] = { 0x90, 0x81, 0x72, 0x63, 0x54, 0x45, 0x36, 0x27, 0x18, 0x09, 0xFA, 0xEB, 0xDC, 0xCD, 0xBE, 0xAF,
                                    0x13, 0x24, 0x35, 0x46, 0x57, 0x68, 0x79, 0x8A, 0x9B, 0xAC, 0xBD, 0xCE, 0xDF, 0xE0, 0xF1, 0x02 };
#define ID_A 2310101u               /* synthetic DMR IDs: low 16 bits all distinct */
#define ID_B 2310202u
#define ID_C 2310303u
#define ID_D 2310404u
#define ID_J 2310505u

/* a radio of a pair (role raw: bit0 role, bit1 assigned) holding `seed`, booted on this build: identity derived */
static void pair_radio(const uint8_t seed[32], uint8_t role_raw, uint32_t id)
{
    hnv_blank(); memcpy(g_hseed, seed, 32); g_role_raw = role_raw; g_dmr_id = id;
    g_nid.valid = 0; g_nreg_have = 0u; g_pb_peer_idx = 0xFFFFu; g_pb_peer_id = 0u; g_host_master = 1; g_roster_n = 0u;
    g_nid_join.set = 0u;
    CK(radio_cfg_save(), "the radio record with its key saved");
    g_nid.valid = 0; nid_boot();
}
/* a power cut: RAM gone (the identity and the registry), the chip kept; then the boot's loads */
static void power_cut(void) { g_nvs_cut = -1; hnv_reboot(); g_nid.valid = 0; g_nreg_have = 0u; g_nreg_dirty = 0u; nid_boot(); }
static int raw_has(uint32_t id)
{
    int have = 0;
    hnv_ready();
    if (g_hnv.active < 0) return 0;
    for (uint32_t p = 1; p < NV_PPB; p++) {
        const uint8_t *e = g_sim[g_hnv.active].data[p];
        const uint32_t tag = nv_get32(e);
        if ((tag >> 16) == NV_ENT_MARK && ((tag >> 8) & 0xFFu) == id) have = nv_get32(e + 4) != 0u;
    }
    return have;
}

static void t_migrate(void)
{
    g_where = "migrate:";
    pair_radio(SEED_A, 2u, ID_A);                         /* role 0 (the old initiator, the master) */
    CK(nreg_ready() && g_nreg_peer && g_nreg.n == 1u && aesfh_reg_id(&g_nreg, 0u) == ID_A && g_nreg.next == 2u,
       "a pair's registry before the roster knows the peer: itself at 0, next 2 (n %u next %u)", g_nreg.n, g_nreg.next);
    CK(nreg_invite_why() == NREG_W_PEER, "★ an invite is refused while a member's DMR ID is unknown (it could not be checked)");
    { uint16_t i; CK(nreg_admit(ID_C, &i) == NREG_E_NONE && g_nreg.n == 1u, "★ ...and nothing is admitted"); }
    g_pb_peer_idx = 1u; g_pb_peer_id = ID_B;             /* the peer's name advert arrives */
    CK(nreg_ready() && !g_nreg_peer && aesfh_reg_id(&g_nreg, 1u) == ID_B && g_nreg.next == 2u, "the roster's peer fills index 1");
    CK(nreg_invite_why() == NREG_W_OK, "the master may invite now");
    power_cut(); g_pb_peer_idx = 0xFFFFu;                 /* the roster's knowledge is not needed again */
    { const uint32_t r0 = g_nreg_rebuilt;
      CK(nreg_ready() && g_nreg.n == 2u && aesfh_reg_id(&g_nreg, 1u) == ID_B && g_nreg.next == 2u && !g_nreg_peer && g_nreg_rebuilt == r0,
         "★ it was STORED: the next boot loads {0: A, 1: B}, next 2"); }
    /* the other side of the pair */
    pair_radio(SEED_A, 3u, ID_B); g_pb_peer_idx = 0u; g_pb_peer_id = ID_A;
    CK(nreg_ready() && aesfh_reg_id(&g_nreg, 0u) == ID_A && aesfh_reg_id(&g_nreg, 1u) == ID_B && g_nreg.next == 2u && !g_nreg_lost,
       "role 1: {0: the peer, 1: itself}, next 2 — a first migration skips nothing");
    /* no stored key: no registry */
    hnv_blank(); g_nid.valid = 0; g_nreg_have = 0u; nid_boot();
    CK(!nreg_ready() && nreg_invite_why() == NREG_W_NOKEY, "no stored key: no registry, no invite");
}

static void t_admit(void)
{
    uint16_t i = 0xFFFFu;
    g_where = "admit:";
    pair_radio(SEED_A, 2u, ID_A); g_pb_peer_idx = 1u; g_pb_peer_id = ID_B; (void)nreg_ready();
    CK(nreg_admit(ID_A, &i) == AESFH_REG_E_DUP, "★ a DMR ID already in the net is refused");
    CK(nreg_admit((ID_B & 0xFFFFu) | 0x100000u, &i) == AESFH_REG_E_LOW16, "★ a DMR ID whose low 16 bits are a member's is refused");
    CK(nreg_admit(0x230000u, &i) == AESFH_REG_E_ID && nreg_admit(0x23FFFFu, &i) == AESFH_REG_E_ID && nreg_admit(0u, &i) == AESFH_REG_E_ID,
       "★ the reserved low 16 bits 0 / 0xFFFF (and 0) are refused");
    CK(g_nreg.n == 2u && g_nreg.next == 2u, "refusals change nothing (n %u next %u)", g_nreg.n, g_nreg.next);
    CK(nreg_admit(ID_C, &i) == AESFH_REG_OK && i == 2u, "a new DMR ID gets the next index (%u)", i);
    /* the join of ID_C then fails (its CONFIRM lost, the joiner gave up): the ID is spent in this net */
    CK(nreg_admit(ID_C, &i) == AESFH_REG_E_DUP, "★ KEYSTREAM: a DMR ID whose join did not complete is never admitted again");
}

static void t_writeahead(void)
{
    uint16_t i = 0xFFFFu, j = 0xFFFFu;
    g_where = "writeahead:";
    pair_radio(SEED_A, 2u, ID_A); g_pb_peer_idx = 1u; g_pb_peer_id = ID_B; (void)nreg_ready();
    CK(nreg_admit(ID_C, &i) == AESFH_REG_OK && i == 2u, "ID C granted index 2");
    power_cut();                                         /* right after the grant aired */
    CK(nreg_ready() && g_nreg.next == 3u && aesfh_reg_id(&g_nreg, 2u) == ID_C, "★ the grant was stored before it aired (next %u)", g_nreg.next);
    CK(nreg_admit(ID_D, &j) == AESFH_REG_OK && j == 3u, "★ a retry after the cut hands out a NEW index (%u, not %u)", j, i);
    /* a store that fails grants nothing */
    { const uint16_t n0 = g_nreg.n, x0 = g_nreg.next; g_nvs_refuse = 1;
      CK(nreg_admit(ID_J, &j) == NREG_E_SAVE && g_nreg.n == n0 && g_nreg.next == x0, "★ an admit whose store failed grants nothing"); }
}

static void t_takeover(void)
{
    g_where = "takeover:";
    pair_radio(SEED_A, 3u, ID_B); g_pb_peer_idx = 0u; g_pb_peer_id = ID_A; (void)nreg_ready();
    nreg_force_skip();
    CK(g_nreg.next == 2u + NREG_SKIP, "★ a forced takeover skips %u indices (next %u)", NREG_SKIP, g_nreg.next);
    power_cut();
    CK(nreg_ready() && g_nreg.next == 2u + NREG_SKIP, "...stored before it can grant (next %u after a cut)", g_nreg.next);
    /* a registry the key had, lost (an older build's compaction, a damaged store) */
    CK(g_nid.reg, "the identity notes that this key has a registry");
    CK(nvs_del(NVO_REG) && !raw_has(NVO_REG), "(the registry object lost)");
    power_cut();
    CK(nreg_ready() && g_nreg.next >= 2u + NREG_SKIP && g_nreg_lost == 1u,
       "★ a LOST registry is rebuilt with the skip (next %u): nothing it may have granted is handed out again", g_nreg.next);
}

static void t_invite(void)
{
    g_where = "invite:";
    pair_radio(SEED_A, 2u, ID_A); g_pb_peer_idx = 1u; g_pb_peer_id = ID_B;
    CK(nreg_invite_why() == NREG_W_OK, "the master with its stored key may invite");
    g_host_master = 0;
    CK(nreg_invite_why() == NREG_W_NOTMASTER, "★ a radio that is not the net's master may not invite");
    g_host_master = 1;
    memcpy(g_hseed, SEED_B, 32);
    CK(nreg_invite_why() == NREG_W_LIVEKEY, "★ nor with a key in use that is not its stored one");
    memcpy(g_hseed, SEED_A, 32);
}

static void t_commit(void)
{
    g_where = "commit:";
    /* a radio of another net (key A, role 1) joins the net of key B as member 5; the power is cut after the commit's FIRST
     * write (every later write is lost). The commit writes the identity first: the previous key and its own identity come
     * back. (Written the other way round — NID_FAULT_JOIN_KEY_FIRST: the key, then nid_grant — the net's key would come
     * back with its role as the index, another member's.) */
    pair_radio(SEED_A, 3u, ID_J);
    memcpy(g_hseed, SEED_B, 32); g_role_raw = 3u;          /* the net's root in use, unsaved (pair_loaded) */
    g_nvs_cut = 1;
    (void)nid_join_commit(5u, ID_J, SEED_B, g_role_raw);
    g_nvs_cut = -1; power_cut();
    { memset(g_hseed, 0, 32); g_rc_loaded = 0; radio_cfg_load(); g_nid.valid = 0; nid_boot();
      const int net_key = !memcmp(g_hseed, SEED_B, 32);
      CK(!net_key || (g_nid.idx == 5u && g_nid.granted),
         "★ a cut inside the commit never boots the net's key with another index (net key %d idx %u)", net_key, g_nid.idx);
      CK(net_key || (g_nid.valid && g_nid.kcv == seed_kcv(SEED_A) && g_nid.idx == 1u && !g_nid.granted),
         "★ ...it is the PREVIOUS key with its own identity (idx %u): nothing half-joined", g_nid.idx); }
    /* the commit itself, then a cut */
    pair_radio(SEED_A, 3u, ID_J);
    memcpy(g_hseed, SEED_B, 32); g_role_raw = 3u;
    CK(nid_join_commit(5u, ID_J, SEED_B, g_role_raw), "the join's commit stores both");
    power_cut();
    { memset(g_hseed, 0, 32); g_rc_loaded = 0; radio_cfg_load(); g_nid.valid = 0; nid_boot();
      CK(!memcmp(g_hseed, SEED_B, 32) && g_nid.valid && g_nid.idx == 5u && g_nid.dmr_id == ID_J && g_nid.granted && g_my_idx == 5u,
         "★ after the commit: the net's key with its GRANTED index 5 and the frozen ID (idx %u id %u my %u)", g_nid.idx, g_nid.dmr_id,
         g_my_idx); }
    CK(rid_set_dmr_id(ID_D) == 0 && g_dmr_id == ID_J, "★ the joined radio's DMR ID is frozen");
    /* the same key saved again with its role (`cfg save`): the index stays the grant */
    CK(radio_cfg_save() && g_nid.idx == 5u, "★ a later save of the same key keeps the granted index (idx %u)", g_nid.idx);
    /* the joined radio's registry: itself at its index, until the master's pages fill it in */
    g_nreg_have = 0u;
    CK(nreg_ready() && g_nreg.n == 1u && aesfh_reg_id(&g_nreg, 5u) == ID_J && g_nreg.next == 6u && !g_nreg_peer,
       "a joined radio's registry: itself at 5, next 6 (n %u next %u)", g_nreg.n, g_nreg.next);
}

/* A net provisioned by hand: members at indices the registry never granted (`cfg idx`), heard by the master's roster. */
static void t_roster(void)
{
    uint16_t i = 0xFFFFu;
    g_where = "roster:";
    pair_radio(SEED_A, 2u, ID_A); g_pb_peer_idx = 1u; g_pb_peer_id = ID_B; (void)nreg_ready();
    g_roster[0].idx = 4u; g_roster[0].id = ID_C; g_roster[1].idx = 6u; g_roster[1].id = 0u; g_roster_n = 2u;   /* 6: no ID yet */
    CK(nreg_admit(ID_C, &i) == AESFH_REG_E_DUP, "★ a DMR ID the roster knows at another index is refused to a joiner");
    CK(nreg_admit(ID_D, &i) == AESFH_REG_OK && i == 7u, "★ the joiner's index is past every index the roster has heard (%u)", i);
    CK(aesfh_reg_id(&g_nreg, 4u) == ID_C && aesfh_reg_id(&g_nreg, 7u) == ID_D && g_nreg.next == 8u,
       "the roster's member is in the registry the grant stored (next %u)", g_nreg.next);
    g_roster_n = 0u; g_pb_peer_idx = 0xFFFFu;
    CK(pb_idx_end() == 8u, "the last turn counts the registry's members, heard or not (%u)", pb_idx_end());
}

/* A join's root in use before it is stored (pair_wire.inc.c pair_confirm_check): its granted index, never the role's. */
static void t_live(void)
{
    g_where = "live:";
    pair_radio(SEED_A, 3u, ID_J);                           /* a radio of another net, role 1, index 1 */
    CK(g_my_idx == 1u, "before: the index of its own net (%u)", g_my_idx);
    memcpy(g_hseed, SEED_B, 32); g_role_raw = 3u;            /* the join's root in use (pair_loaded), the joiner's role */
    nid_join_live(5u, SEED_B);
    CK(g_my_idx == 5u, "★ the joined root in use, unsaved: the granted index (%u), not the role's (1: another member's)", g_my_idx);
    memcpy(g_hseed, SEED_A, 32); v3lease_idx_sync();         /* a reject: the previous key back */
    CK(g_my_idx == 1u, "★ the previous key back in use: its own index again (%u)", g_my_idx);
    CK(radio_cfg_wipe() && (memcpy(g_hseed, SEED_B, 32), v3lease_idx_sync(), g_my_idx == 1u),
       "`cfg wipe` forgets the pending grant (%u)", g_my_idx);
}

static void t_newnet(void)
{
    g_where = "newnet:";
    pair_radio(SEED_B, 2u, ID_A);
    CK(nreg_new_net(ID_A, ID_B) && g_nreg.n == 2u && aesfh_reg_id(&g_nreg, 1u) == ID_B && g_nreg.next == 2u,
       "a new net's registry: {0: initiator, 1: joiner}");
    power_cut();
    CK(nreg_ready() && g_nreg.n == 2u && g_nreg.next == 2u, "stored");
    CK(nreg_pair_check(ID_A, (ID_A & 0xFFFFu) | 0x100000u) == AESFH_REG_E_LOW16 && nreg_pair_check(ID_A, ID_A) == AESFH_REG_E_DUP,
       "★ two radios that cannot share a net (one ID, or one low-16) are refused as a pair");
    CK(radio_cfg_wipe() && !raw_has(NVO_REG) && !raw_has(NVO_NID), "`cfg wipe` takes the registry and the identity");
}

int main(int argc, char **argv)
{
    (void)argc; (void)argv;
    g_verbose = getenv("NREGHOST_V") ? atoi(getenv("NREGHOST_V")) : 0;
    rid_load();
    t_migrate(); t_admit(); t_writeahead(); t_takeover(); t_invite(); t_roster(); t_commit(); t_live(); t_newnet();
    if (fails) { printf("nreghost: %d FAILED\n", fails); return 1; }
    printf("nreghost: all checks passed\n");
    return 0;
}

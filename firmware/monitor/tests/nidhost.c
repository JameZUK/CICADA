/* nidhost — the net identity (net_ident.inc.c) and the DMR ID freeze, host-proven against the real NAND settings store
 * (nvstore.h) on the chip model (nandsim.h), with the real radio record (radio_cfg.inc.c), the real DMR ID setter and LC
 * builder (radio_id.inc.c) and the receiver's own LC parse (call_accept.inc.c).
 *
 * What it proves, in one process (`nidhost`):
 *   migrate:  a radio paired before the record existed (a stored key, no identity) gets index = the role stored with the
 *             key and frozen ID = the DMR ID in use, written once; a second boot reads it and writes nothing;
 *   freeze:   with a net key held, the one setter refuses any other DMR ID (the menu's and `dmrid`'s path), accepts the
 *             frozen one, and `dmrid` writes nothing when refused; `cfg wipe` lifts the freeze;
 *   follow:   a new key (a pairing confirm) derives a new identity; the same key with a new role keeps its frozen ID;
 *   kcv:      a record left by another key is not taken for this key's;
 *   txkey:    the voice key's sender (dmr_lc_src) is the SRC the receiver parses from the LC this radio builds, and
 *             an encrypted over is refused when it is not the frozen ID.
 * And across two builds (the Makefile runs the steps): `nidhost down1` provisions a radio on this build;
 * `nidhost_old down2 <mode>` is the previous release's store (36 objects: NVO_NID unknown) running the radio record's
 * load and saves — it must find the seed, keep it through its saves and its compaction (which drops NVO_NID), or
 * re-pair; `nidhost down3 <mode>` boots this build again and checks the identity is right for the key it finds.
 * Fault injection (R-C3, the Makefile): NID_FAULT_IN_RC (the downgrade loses the seed), NID_FAULT_NO_KCV (a re-pair on
 * the old build leaves a stale identity), NID_FAULT_FREEZE_BYPASSED (freeze), RID_FAULT_TX_SRC_IS_DST (txkey) must each
 * FAIL, in their own check. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "kdf.h"          /* aesfh_wipe (crypto-core) */
#include "sha256.h"       /* seed_kcv */
#include "monparse.h"     /* the console's number parsing (radio_id.inc.c's `dmrid`) */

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
static void __attribute__((unused)) ui_notify(int lvl, const char *s) { (void)lvl; (void)s; }

/* ── the store: the one seam; the seal as the identity (radiocfghost does the same: the seal is not the question) ──── */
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
#ifdef NIDHOST_OLD
/* the previous release: there is no net identity at all */
static void nid_key_stored(void) { }
static int  nid_wipe(void) { return 1; }
static void nid_show(void) { }
#endif
#include "radio_cfg.inc.c"
static void prefs_show_line(void) { }
static int  prefs_wipe(void) { return 1; }
static int  chan_store_wipe(void) { return 1; }
static int  bpc_store_wipe(void) { return 1; }

#ifndef NIDHOST_OLD
/* ── radio_id.inc.c: the DMR ID, its one setter, the LC builder ─────────────────────────────────────────────────────── */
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
static unsigned g_follow_n; static void call_identity_follow(void) { g_follow_n++; }
static uint8_t g_dmr_lc_priv = 1u;
static int prefs_save(void) { return 1; }
static int streq(const char *a, const char *b) { while (*a && *a == *b) { a++; b++; } return *a == *b; }
static int is_sp(char c) { return mp_is_sp(c); }
static uint32_t parse_num(const char *s, int *ok) { return mp_parse_num(s, ok); }
static uint32_t parse_dec(const char *s, uint32_t def) { return mp_parse_dec(s, def); }   /* `cfg idx` */
static void dmr_build_lc(uint8_t *lc);
static void dmr_get_lc(uint8_t *lc) { dmr_build_lc(lc); }   /* voice.inc.c's: the dynamic body (g_dmr_lc_dynamic = 1) */
#include "radio_id.inc.c"
/* ── the index sync (v3lease_store.inc.c): g_my_idx from the identity ───────────────────────────────────────────────── */
static uint16_t g_my_idx = 0xFFFFu;
static uint16_t nid_my_idx(uint16_t role);
static void v3lease_idx_sync(void) { g_my_idx = nid_my_idx((uint16_t)(g_role_raw & 1u)); }
#include "net_ident.inc.c"
#include "call_accept.inc.c"
/* the roster (phonebook.inc.c) as `cfg idx` asks it: index 9 has been heard from another radio */
static uint32_t pb_dmrid_for_idx(uint16_t idx) { return idx == 9u ? 2310909u : 0u; }
#endif

static const uint8_t SEED_A[32] = { 0x21, 0x32, 0x43, 0x54, 0x65, 0x76, 0x87, 0x98, 0xA9, 0xBA, 0xCB, 0xDC, 0xED, 0xFE, 0x0F, 0x10,
                                    0x2F, 0x3E, 0x4D, 0x5C, 0x6B, 0x7A, 0x89, 0x98, 0xA7, 0xB6, 0xC5, 0xD4, 0xE3, 0xF2, 0x01, 0x12 };
static const uint8_t SEED_B[32] = { 0x90, 0x81, 0x72, 0x63, 0x54, 0x45, 0x36, 0x27, 0x18, 0x09, 0xFA, 0xEB, 0xDC, 0xCD, 0xBE, 0xAF,
                                    0x13, 0x24, 0x35, 0x46, 0x57, 0x68, 0x79, 0x8A, 0x9B, 0xAC, 0xBD, 0xCE, 0xDF, 0xE0, 0xF1, 0x02 };
#define ID_A 2310101u               /* synthetic DMR IDs */
#define ID_B 2310202u

/* ── the chip image between builds ───────────────────────────────────────────────────────────────────────────────────── */
static void img_save(const char *p) { FILE *f = fopen(p, "wb"); if (!f || fwrite(g_sim, sizeof g_sim, 1, f) != 1) { printf("  FAIL cannot write %s\n", p); exit(2); } fclose(f); }
static void img_load(const char *p) { FILE *f = fopen(p, "rb"); if (!f || fread(g_sim, sizeof g_sim, 1, f) != 1) { printf("  FAIL cannot read %s\n", p); exit(2); } fclose(f); hnv_reboot(); }
/* the boot's loads: the radio record (seed, role) and the RAM state a reboot loses */
static int boot_seed(uint8_t out[32]) { memset(g_hseed, 0, 32); g_rc_loaded = 0; radio_cfg_load(); memcpy(out, g_hseed, 32); return g_rc_loaded; }
/* the active bank's newest entry for object `id` holds a value (read raw, whatever this build's store knows: an object
 * it does not know is still on the chip until a compaction drops it) */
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

#ifndef NIDHOST_OLD
static void provision(const uint8_t seed[32], uint8_t role_raw, uint32_t id)
{
    memcpy(g_hseed, seed, 32); g_role_raw = role_raw; g_dmr_id = id;
    g_nid.valid = 0;
    CK(radio_cfg_save(), "provision: the radio record with its key saved");
}
/* a radio paired before the identity existed: its record, no identity object */
static void provision_old_style(const uint8_t seed[32], uint8_t role_raw, uint32_t id)
{
    rc_cfg_t c; memcpy(g_hseed, seed, 32); g_role_raw = role_raw; g_dmr_id = id;
    rc_cfg_fill(&c, 1); CK(rc_cfg_write(&c), "an earlier build's radio record"); aesfh_wipe(&c, sizeof c);
    g_nid.valid = 0; hnv_reboot();
}

static void t_migrate(void)
{
    g_where = "migrate:";
    for (uint8_t role = 0; role < 2u; role++) {
        hnv_blank(); provision_old_style(SEED_A, (uint8_t)(2u | role), ID_A);
        CK(!raw_has(NVO_NID), "no identity before the first boot of this build");
        nid_boot();
        CK(g_nid.valid && g_nid.idx == role && g_nid.dmr_id == ID_A, "index = the stored role (%u), frozen ID = the one in use (%u)",
           g_nid.idx, g_nid.dmr_id);
        CK(g_my_idx == role, "g_my_idx comes from it (%u)", g_my_idx);
        CK(raw_has(NVO_NID) && g_nid_derived == 1u, "written once");
        const uint32_t progs = host_progs(); g_nid.valid = 0; hnv_reboot(); g_nid_derived = 0;
        nid_boot();
        CK(g_nid.valid && g_nid.idx == role && g_nid.dmr_id == ID_A && host_progs() == progs && g_nid_derived == 0u,
           "a second boot reads it and writes nothing");
    }
    hnv_blank(); g_nid.valid = 0;
    nid_boot();
    CK(!g_nid.valid && g_my_idx == (g_role_raw & 1u), "no stored key: no identity, the index is the role");
}

static void t_freeze(void)
{
    g_where = "freeze:";
    hnv_blank(); provision(SEED_A, 3u, ID_A);
    CK(g_nid.valid && g_nid.dmr_id == ID_A, "a stored key holds the identity (frozen %u)", g_nid.dmr_id);
    CK(rid_set_dmr_id(ID_B) == 0 && g_dmr_id == ID_A, "the one setter refuses another DMR ID (the menu's path) — ID %u", g_dmr_id);
    { const uint32_t progs = host_progs();
      CK(dmrid_persist(ID_B, 9u, 1) < 0 && g_dmr_id == ID_A && host_progs() == progs, "`dmrid` is refused and writes nothing"); }
    CK(rid_set_dmr_id(ID_A) == 1 && g_dmr_id == ID_A, "the frozen ID itself is accepted");
    CK(dmrid_persist(ID_A, 77u, 0) == 1 && g_dmr_tg == 77u, "`dmrid <frozen> <dest>` still sets the destination");
    g_rx_call = 1; CK(rid_set_dmr_id(ID_A + 5u) != 1 && g_dmr_id == ID_A, "...and nothing changes it mid-call"); g_rx_call = 0;
    CK(radio_cfg_wipe(), "`cfg wipe`");
    CK(!g_nid.valid && !raw_has(NVO_NID), "...deletes the identity");
    CK(rid_set_dmr_id(ID_B) == 1 && g_dmr_id == ID_B, "the freeze is lifted: the ID may change (now %u)", g_dmr_id);
    g_rx_call = 1; CK(rid_set_dmr_id(ID_A) == -1 && g_dmr_id == ID_B, "a change mid-call is refused even with no net"); g_rx_call = 0;
}

static void t_follow(void)
{
    g_where = "follow:";
    hnv_blank(); provision(SEED_A, 3u, ID_A);
    /* a pairing confirm: a new key and role, the ID in use now */
    g_nid_refused = 0;
    g_dmr_id = ID_A; memcpy(g_hseed, SEED_B, 32); g_role_raw = 2u;
    CK(radio_cfg_store_key(SEED_B, 2u), "a new key stored (pairing confirm)");
    CK(g_nid.valid && g_nid.idx == 0u && g_nid.kcv == seed_kcv(SEED_B) && g_nid.dmr_id == ID_A, "a new identity for the new key, index 0");
    /* the same key with another role (`dmr2 role 1; cfg save`): the index follows, the frozen ID stays */
    g_role_raw = 3u;
    CK(radio_cfg_save(), "the same key saved with role 1");
    CK(g_nid.valid && g_nid.idx == 1u && g_nid.dmr_id == ID_A && g_my_idx == 1u, "index follows the role (%u), the frozen ID stays", g_nid.idx);
    /* the settings save keeps the stored key: the identity is untouched */
    { const uint32_t d0 = g_nid_derived; CK(radio_cfg_save_settings() && g_nid_derived == d0, "a settings save leaves the identity alone"); }
}

static void t_kcv(void)
{
    g_where = "kcv:";
    hnv_blank(); provision(SEED_A, 3u, ID_A);
    /* the record is replaced by one written for another key, with another ID */
    nid_rec_t r; memset(&r, 0, sizeof r); r.magic = NID_MAGIC; r.ver = NID_VER; r.idx = 1u; r.dmr_id = ID_B;
    r.kcv = seed_kcv(SEED_B); r.crc = nid_crc(&r);
    hnv_inject(NID_OBJ, NID_VER, &r, sizeof r);
    g_dmr_id = ID_A; g_nid.valid = 0; nid_boot();
    CK(g_nid.valid && g_nid.dmr_id == ID_A && g_nid.kcv == seed_kcv(SEED_A), "another key's identity is not this key's: derived again (ID %u)", g_nid.dmr_id);
    /* a damaged record is derived again too */
    r.crc ^= 1u; hnv_inject(NID_OBJ, NID_VER, &r, sizeof r);
    g_nid.valid = 0; nid_boot();
    CK(g_nid.valid && g_nid.dmr_id == ID_A, "a record that fails its CRC is not trusted");
}

/* A granted member index (a join, `cfg idx`): kept with its key across reboots and role changes, used only while that
 * key is the one in use, replaced by a derived one when the key changes; refused outside the index space and with no
 * stored key. */
static void t_grant(void)
{
    g_where = "grant:";
    hnv_blank(); provision(SEED_A, 3u, ID_A);
    CK(g_nid.valid && !g_nid.granted && g_nid.idx == 1u && g_my_idx == 1u, "setup: a derived identity, index = the role (1)");
    CK(nid_grant(7u) == 1 && g_nid.idx == 7u && g_nid.granted && g_my_idx == 7u, "★ a granted index (7) is this radio's index (%u)", g_my_idx);
    CK(g_nid.dmr_id == ID_A, "...and the frozen ID stays");
    g_nid.valid = 0; hnv_reboot(); g_my_idx = 0xFFFFu; nid_boot();
    CK(g_nid.valid && g_nid.granted && g_nid.idx == 7u && g_my_idx == 7u, "★ it survives a reboot (%u)", g_my_idx);
    g_role_raw = 2u; CK(radio_cfg_save(), "the same key saved with another role (0)");
    CK(g_nid.granted && g_nid.idx == 7u && g_my_idx == 7u, "★ a granted index stays with its key whatever the role (%u)", g_my_idx);
    /* a test key in use (`hop seed`, or a re-pairing before its key is stored): the role, not another net's index */
    memcpy(g_hseed, SEED_B, 32); v3lease_idx_sync();
    CK(g_my_idx == 0u, "★ under another key in use the index is the role, not the granted one (%u)", g_my_idx);
    CK(radio_cfg_seed_stored() == 1 && g_my_idx == 7u, "★ ...and the granted one again when the stored key is put back (`hop seed stored`) (%u)", g_my_idx);
    /* a new key stored (a pairing confirm): a derived identity again */
    memcpy(g_hseed, SEED_B, 32); g_role_raw = 3u;
    CK(radio_cfg_store_key(SEED_B, 3u) && !g_nid.granted && g_nid.idx == 1u && g_my_idx == 1u,
       "★ a new key: derived from its role again (%u), the grant was the old key's", g_nid.idx);
    /* refusals */
    CK(nid_grant(AESFH_REG_IDX_END) == 0 && nid_grant(0xFFFFu) == 0 && !g_nid.granted, "an index outside the net's space is refused");
    { char a0[] = "cfg", a1[] = "idx", a2[] = "9", *av[] = { a0, a1, a2 };
      nid_cfg_idx(3, av); CK(!g_nid.granted && g_my_idx == 1u, "`cfg idx 9`: refused, the roster heard 9 from another radio"); }
    { char a0[] = "cfg", a1[] = "idx", a2[] = "12", *av[] = { a0, a1, a2 };
      g_rx_call = 1; nid_cfg_idx(3, av); g_rx_call = 0;
      CK(!g_nid.granted && g_my_idx == 1u, "`cfg idx 12` mid-call: refused (a new index would end the call)");
      nid_cfg_idx(3, av); CK(g_nid.granted && g_nid.idx == 12u && g_my_idx == 12u, "`cfg idx 12` grants it (%u)", g_my_idx); }
    CK(radio_cfg_wipe() && !g_nid.valid, "`cfg wipe`");
    CK(nid_grant(3u) == 0 && !g_nid.valid, "no stored key: nothing to grant an index for");
}

static void t_txkey(void)
{
    g_where = "txkey:";
    hnv_blank(); provision(SEED_A, 3u, ID_A);
    g_dmr_tg = 9u; g_dmr_grp = 1u;
    { uint8_t lc[9], b[12]; dmr_get_lc(lc);
      b[0] = 0x43u; b[1] = 0x01u; b[2] = 0x09u; memcpy(b + 3, lc, 9);   /* the voice LC header burst it airs */
      CK(dmr_lc_src() == ID_A && call_lc_talker(b, 12) == ID_A,
         "the key's sender (%u) is the talker a receiver parses from the LC this radio builds (%u)", dmr_lc_src(), call_lc_talker(b, 12));
      b[1] = 0x11u; CK(call_lc_talker(b, 12) == dmr_lc_src(), "...in the embedded LC too"); }
    CK(nid_tx_why(dmr_lc_src()) == 0, "an encrypted over keys (its sender is the frozen ID)");
    g_dmr_id = ID_B;   /* the ID changed outside the setter (an earlier build, two stores that disagree) */
    CK(nid_tx_why(dmr_lc_src()) == 2, "an encrypted over is refused when its sender is not the frozen ID");
    CK(nid_tx_why(0u) == 1 && nid_tx_why(0x1000000u) == 1, "no ID (0, or above 24 bits): refused");
    g_dmr_id = ID_A;
}
#endif

int main(int argc, char **argv)
{
    const char *step = argc > 1 ? argv[1] : "unit", *img = argc > 2 ? argv[2] : "/tmp/nidhost.img", *mode = argc > 3 ? argv[3] : "";
    g_verbose = getenv("NIDHOST_V") ? atoi(getenv("NIDHOST_V")) : 0;
#ifndef NIDHOST_OLD
    rid_load();   /* as boot does before the stores: the identity shadows resolved (else rid_dmr_id() loads them later) */
#endif
#ifdef NIDHOST_OLD
    if (!strcmp(step, "down2")) {
        g_where = "downgrade (old build):";
        img_load(img);
        uint8_t s[32];
        CK(boot_seed(s) && !memcmp(s, SEED_A, 32), "the previous release finds the stored seed");
        if (!strcmp(mode, "compact")) {
            /* menu edits until the store compacts twice: each one rewrites the radio record (store-on-change) */
            const uint32_t c0 = g_hnv.compactions; int n = 0;
            while (g_hnv.compactions < c0 + 2u && n < 400) { g_tx_pl = (uint8_t)(n++ & 3u); CK(radio_cfg_save_settings(), "a settings save"); }
            CK(g_hnv.compactions >= c0 + 2u, "the store compacted (%u)", g_hnv.compactions - c0);
            CK(!raw_has(36u), "its compaction dropped the object it does not know");
            hnv_reboot(); CK(boot_seed(s) && !memcmp(s, SEED_A, 32), "the seed survives its saves and compactions");
        } else if (!strcmp(mode, "repair")) {
            memcpy(g_hseed, SEED_B, 32); g_role_raw = 2u;
            CK(radio_cfg_store_key(SEED_B, 2u), "the previous release pairs again (a new key, role 0)");
            hnv_reboot(); CK(boot_seed(s) && !memcmp(s, SEED_B, 32), "...and finds its new key");
        } else {
            g_tx_pl = 2u; CK(radio_cfg_save_settings(), "one settings save");
            hnv_reboot(); CK(boot_seed(s) && !memcmp(s, SEED_A, 32), "the seed survives its save");
        }
        img_save(img);
    } else { printf("nidhost_old: unknown step %s\n", step); return 2; }
#else
    if (!strcmp(step, "unit")) {
        t_migrate(); t_freeze(); t_follow(); t_kcv(); t_grant(); t_txkey();
    } else if (!strcmp(step, "down1")) {
        g_where = "downgrade (this build):";
        hnv_blank(); provision(SEED_A, 3u, ID_A);
        CK(g_nid.valid && raw_has(NVO_NID), "provisioned on this build: the key and its identity stored");
        img_save(img);
    } else if (!strcmp(step, "down3")) {
        g_where = "downgrade (back on this build):";
        img_load(img);
        g_dmr_id = (argc > 4) ? (uint32_t)atoi(argv[4]) : ID_A;   /* the DMR ID the radio comes back with */
        uint8_t s[32]; g_nid.valid = 0; g_role_raw = 3u;
        const int have = boot_seed(s);
        if (!strcmp(mode, "repair")) {
            CK(have && !memcmp(s, SEED_B, 32), "the key the previous release paired");
            g_role_raw = 2u; nid_boot();
            CK(g_nid.valid && g_nid.kcv == seed_kcv(SEED_B) && g_nid.idx == 0u && g_nid.dmr_id == g_dmr_id,
               "an identity for THAT key: index 0, the ID in use (%u), not the old key's", g_nid.dmr_id);
        } else {
            CK(have && !memcmp(s, SEED_A, 32), "the stored seed is the one provisioned");
            nid_boot();
            CK(g_nid.valid && g_nid.kcv == seed_kcv(SEED_A) && g_nid.idx == 1u, "the identity is the key's (index %u)", g_nid.idx);
            if (!strcmp(mode, "compact"))
                CK(g_nid.dmr_id == g_dmr_id && raw_has(NVO_NID), "dropped by the old store: derived again with the ID in use (%u)", g_nid.dmr_id);
            else if (g_dmr_id == ID_A)
                CK(g_nid.dmr_id == ID_A && nid_tx_why(dmr_lc_src()) == 0, "kept as stored; encrypted TX keys");
            else
                CK(g_nid.dmr_id == ID_A && nid_tx_why(dmr_lc_src()) == 2 && rid_set_dmr_id(ID_A) == 1,
                   "the ID changed under the old build: the frozen one stays, encrypted TX is refused until it is set back");
        }
    } else { printf("nidhost: unknown step %s\n", step); return 2; }
#endif
    if (fails) { printf("nidhost %s %s: %d FAILED\n", step, mode, fails); return 1; }
    printf("nidhost %s %s: all checks passed\n", step, mode);
    return 0;
}

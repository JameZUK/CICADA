/* radiocfghost — radio_cfg.inc.c's rewrites of the stored radio record, host-proven against the real NAND settings store
 * (nvstore.h) on the chip model (nandsim.h), through the harnesses' one seam (nvhost_seam.h).
 *
 * Why it exists: the settings save (store-on-change, 2 s after any menu edit) and the partial rewrite (a pairing confirm, an
 * FH change) keep the stored seed by opening the stored record first. The store answers "not there" both for an object it
 * does not hold and for one whose page fails its read, so without a check one NAND read error + any menu edit would write
 * the record with have_seed = 0, and the pairing key would be gone at the next boot.
 *
 * What it proves: the settings save keeps the stored seed, not a live test seed; an absent record is written without a
 * seed (nothing to lose); a record the store holds but cannot read is not rewritten by either path — the save says 0, the
 * refusal is counted and captured (E-0403 sub 0xA8) — and the seed is still there for the next boot once the page reads
 * again; a record of another version is replaced as before (not a read error).
 * Stubbed: the seal (the record is stored in the clear here — nvs_get_sealed / nvs_put_sealed are flash.inc.c's, and the
 * seal is not the question), pairing's accessors, the console, the fault ring (counted). Mutant-proven (Makefile):
 * RC_FAULT_OVERWRITE_UNREADABLE, and (#129, the first boot after the hybrid pairing) RC_FAULT_PREHYBRID_LOADED /
 * RC_FAULT_PREHYBRID_STILL_SEALED: a key stored by pre-hybrid firmware is never used, the seal key is forgotten (so no
 * sealed copy of it opens again), the record keeps its settings without the key, and the net identity goes with it. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "kdf.h"          /* aesfh_wipe (crypto-core) */
#include "sha256.h"       /* seed_kcv */

static int fails;
#define CK(c, ...) do{ if(!(c)){ fails++; printf("  FAIL %s:%d ", __func__, __LINE__); printf(__VA_ARGS__); printf("\n"); } }while(0)

/* ── the console and the fault ring ─────────────────────────────────────────────────────────────────────────────────── */
static void puts_(const char *s) { (void)s; }
enum { UI_INFO = 0, UI_WARN };
static unsigned g_notes; static void ui_notify(uint8_t l, const char *t) { (void)t; if (l == UI_WARN) g_notes++; }
static void putdec(uint32_t v) { (void)v; }
static void puthex32(uint32_t v) { (void)v; }
enum { E_NAND_WRITE = 0x0403 };   /* devcheck.inc.c's code */
static unsigned g_fault_n; static uint8_t g_fault_sub;
static void fault_note(uint16_t code, uint8_t sub, uint8_t a, uint8_t b) { (void)a; (void)b; if (code == E_NAND_WRITE) { g_fault_n++; g_fault_sub = sub; } }

/* ── the store: the one seam, and the seal as the identity ──────────────────────────────────────────────────────────── */
#include "nvhost_seam.h"
static int nvs_get_sealed(uint32_t id, uint32_t ver, void *dst, uint32_t n) { return nvs_get(id, ver, dst, n); }
static int nvs_put_sealed(uint32_t id, uint32_t ver, const void *src, uint32_t n) { return nvs_put(id, ver, src, n); }
static unsigned g_kek_clears;   /* `cfg wipe`'s crypto-erase (flash.inc.c): counted, and its verdict */
static int  nvk_kek_clear(void) { g_kek_clears++; return 1; }

/* ── the radio state radio_cfg reads and writes ─────────────────────────────────────────────────────────────────────── */
#include "txpower.h"
enum { MODE_OFF = 0, MODE_ANALOG = 1, MODE_DMR = 2 };
static uint32_t g_cur_khz, g_chan_khz;
static uint8_t  g_mode, g_enc_on, g_dmr_cc, g_pttp_cc, g_pttp_enc, g_pttp_pl, g_tx_pl, g_fh_legacy_off, g_vlow_apc;
static uint8_t  g_hseed[32];
static struct { int pending; } g_pend;
static const uint8_t *pair_pend_seed_to_persist(const void *p, const uint8_t *live) { (void)p; return live; }
static uint8_t pair_pend_role_to_persist(const void *p, uint8_t raw) { (void)p; return raw; }
static uint8_t pair_keep_mode(void) { return g_mode; }
static uint8_t pair_keep_cc(void) { return g_dmr_cc; }
static int enc_operator(void) { return g_enc_on; }
static unsigned g_key_saved, g_key_replaced;
static void ctl_seq_key_saved(void) { g_key_saved++; }
static void ctl_seq_key_replaced(void) { g_key_replaced++; }
static const char *mon_mode_name(uint8_t m) { return m == MODE_DMR ? "DMR" : "ANALOG"; }
static uint8_t v3lease_role_raw(void) { return 1u; }
static int     chan_flash_show(void) { return 0; }
static int     v3lease_put_role(uint8_t raw) { (void)raw; return 1; }
#include "radio_cfg.inc.c"
/* the later units radio_cfg.inc.c forward-declares (`cfg show` / `cfg wipe`; not the question here) */
static void prefs_show_line(void) { }
static int  prefs_wipe(void) { return 1; }
static int  chan_store_wipe(void) { return 1; }
static int  bpc_store_wipe(void) { return 1; }   /* bandplan_chan.inc.c's; settingsstorehost proves it (t_plan_wipe) */
/* net_ident.inc.c's (the net identity follows the stored key): nidhost runs the real ones over this same record */
static void nid_key_stored(void) { }
static void v3lease_idx_sync(void) { }   /* v3lease_store.inc.c's: g_my_idx for the key in use (nidhost runs the real rule) */
static unsigned g_nid_wipes; static int nid_wipe(void) { g_nid_wipes++; return 1; }
static void nid_show(void) { }

static const uint8_t SEED_A[32] = { 0xA1, 0xA2, 0xA3, 0xA4, 0xA5, 0xA6, 0xA7, 0xA8, 0xA9, 0xAA, 0xAB, 0xAC, 0xAD, 0xAE, 0xAF, 0xB0,
                                    0xB1, 0xB2, 0xB3, 0xB4, 0xB5, 0xB6, 0xB7, 0xB8, 0xB9, 0xBA, 0xBB, 0xBC, 0xBD, 0xBE, 0xBF, 0xC0 };
static void reset(void)
{
    hnv_blank(); g_nvs_refuse = 0;
    g_cur_khz = g_chan_khz = 440000u; g_mode = MODE_DMR; g_enc_on = 1u; g_dmr_cc = 3u; g_tx_pl = 1u; g_vlow_apc = 0u;
    memcpy(g_hseed, SEED_A, 32); g_pend.pending = 0; g_rc_savefail = g_rc_unreadable = 0u; g_fault_n = 0u; g_fault_sub = 0u;
    g_rc_prehybrid = 0u; g_kek_clears = g_nid_wipes = g_notes = 0u;
}
/* the stored record as the next boot would read it (the store rescanned: RAM gone, the chip kept) */
static int stored_seed(uint8_t out[32], int *have)
{
    rc_cfg_t f; hnv_reboot();
    if (!rc_cfg_stored(&f)) return 0;
    *have = f.have_seed != 0u; memcpy(out, f.seed, 32); return 1;
}

/* the settings save keeps the stored seed, not a live test seed; nothing stored = no seed written */
static void t_keeps_stored(void)
{
    reset();
    CK(radio_cfg_save(), "provision: the full save stores seed A");
    memset(g_hseed, 0x5A, 32);                                   /* `hop seed <test>`: a live test seed */
    g_tx_pl = 3u;                                                /* then a menu edit -> store-on-change */
    CK(radio_cfg_save_settings(), "the settings save");
    uint8_t s[32]; int have = 0;
    CK(stored_seed(s, &have) && have && !memcmp(s, SEED_A, 32), "★ the settings save keeps the STORED seed (have %d)", have);
    reset(); hnv_blank();
    CK(radio_cfg_save_settings(), "nothing stored: the settings save writes the record");
    CK(stored_seed(s, &have) && !have, "★ ...without a seed (nothing stored, nothing to lose)");
}

/* a record the store holds but cannot read is not rewritten — by the settings save or the partial rewrite */
static void t_unreadable(void)
{
    reset();
    CK(radio_cfg_save(), "provision: seed A stored");
    hnv_make_unreadable(NVO_RC);                                 /* one NAND read error on its page */
    const uint32_t progs = host_progs();
    g_tx_pl = 3u;
    CK(!radio_cfg_save_settings(), "★ the settings save over an unreadable record is REFUSED (returns 0)");
    CK(host_progs() == progs, "★ ...and writes NOTHING (chip programs %u -> %u)", progs, host_progs());
    CK(g_rc_unreadable == 1u && g_rc_savefail == 1u && g_fault_n == 1u && g_fault_sub == 0xA8u,
       "★ ...counted and captured: refused %u savefail %u E-0403 x%u sub 0x%02X", g_rc_unreadable, g_rc_savefail, g_fault_n, g_fault_sub);
    CK(!radio_cfg_store_fields(1, 0, 0xFFu) && host_progs() == progs, "★ the partial rewrite (an FH change) is refused too");
    /* the page reads again (a transient error, or the next boot): the seed was never lost */
    g_sim[g_hnv.active].flag[g_hnv.pg[NVO_RC]] = 0u;
    uint8_t s[32]; int have = 0;
    CK(stored_seed(s, &have) && have && !memcmp(s, SEED_A, 32), "★ the stored seed is still there once the page reads (have %d)", have);
}

/* not a read error: a record of another version is replaced as before (the store answers absent for it) */
static void t_other_version(void)
{
    reset();
    rc_cfg_t old; memset(&old, 0, sizeof old); old.magic = RC_MAGIC; old.ver = RC_VER - 1u; old.have_seed = 1u;
    hnv_inject(NVO_RC, RC_VER - 1u, &old, sizeof old);
    CK(!nvs_unreadable(NVO_RC), "a record of another version is not a read error");
    CK(radio_cfg_save_settings(), "★ the settings save replaces a record of another version (as before)");
    rc_cfg_t f; hnv_reboot();
    CK(rc_cfg_stored(&f) && f.ver == RC_VER, "★ ...with this build's record");
}

/* #129: the first boot of the hybrid-pairing firmware removes a key stored by firmware before it (have_seed 1): its root
 * may have come from a SPAKE2-only pairing. Never loaded; crypto-erased (the seal key forgotten); the record written back
 * with its settings and without the key or its role; the net identity wiped; said. A hybrid-era key (2) loads as before,
 * and every writer here stores 2. */
static void t_prehybrid(void)
{
    rc_cfg_t old, f; uint8_t z = 0u; unsigned i;
    reset();
    memset(&old, 0, sizeof old); old.magic = RC_MAGIC; old.ver = RC_VER; old.khz = 145500u; old.mode = MODE_DMR; old.enc = 1u;
    old.cc = 7u; old.pl = 2u; old.vlow = 0x44u; old.seed_role = 0x81u; old.have_seed = RC_SEED_OLD; memcpy(old.seed, SEED_A, 32);
    old.crc = rc_cfg_crc(&old);
    hnv_inject(NVO_RC, RC_VER, &old, sizeof old);
    memset(g_hseed, 0, 32); g_dmr_cc = 0u; g_tx_pl = 0u; g_vlow_apc = 0u;
    hnv_reboot(); radio_cfg_load();
    CK(memcmp(g_hseed, SEED_A, 32) != 0, "★ a key stored by pre-hybrid firmware is NOT loaded");
    CK(g_kek_clears == 1u && g_nid_wipes == 1u && g_rc_prehybrid == 1u && g_notes == 1u,
       "★ ...it is crypto-erased (seal key forgotten %u), the net identity wiped (%u), and said (removed %u, notices %u)",
       g_kek_clears, g_nid_wipes, g_rc_prehybrid, g_notes);
    CK(g_dmr_cc == 7u && g_tx_pl == 2u && g_vlow_apc == 0x44u, "★ the record's settings still load (cc %u pl %u vlow 0x%02X)",
       g_dmr_cc, g_tx_pl, g_vlow_apc);
    hnv_reboot();
    CK(rc_cfg_stored(&f) && f.have_seed == RC_SEED_NONE && f.seed_role == 0u && f.cc == 7u && f.pl == 2u && f.khz == 145500u
       && f.vlow == 0x44u, "★ the record is written back: no key, no role, its settings kept (have_seed %u role 0x%02X)",
       f.have_seed, f.seed_role);
    for (i = 0; i < 32u; i++) z |= f.seed[i];
    CK(z == 0u, "★ ...and the key's bytes are zeros");
    g_kek_clears = g_nid_wipes = 0u; g_rc_prehybrid = 0u; radio_cfg_load();
    CK(g_kek_clears == 0u && g_nid_wipes == 0u && g_rc_prehybrid == 0u, "the next boot has nothing left to remove");
    /* a hybrid-era key: written as such by every writer, and loaded */
    reset();
    CK(radio_cfg_save(), "`cfg save` stores seed A");
    hnv_reboot();
    CK(rc_cfg_stored(&f) && f.have_seed == RC_SEED_HYBRID, "★ this firmware stores a key as hybrid-era (have_seed %u)", f.have_seed);
    memset(g_hseed, 0, 32); radio_cfg_load();
    CK(!memcmp(g_hseed, SEED_A, 32) && g_kek_clears == 0u && g_rc_prehybrid == 0u, "★ a hybrid-era key loads; nothing is removed");
    g_tx_pl = 3u; CK(radio_cfg_save_settings(), "a menu edit's settings save");
    hnv_reboot();
    CK(rc_cfg_stored(&f) && f.have_seed == RC_SEED_HYBRID && !memcmp(f.seed, SEED_A, 32), "★ the settings save keeps it hybrid-era");
    reset(); hnv_blank();
    CK(radio_cfg_store_key(SEED_A, 1u), "a pairing's confirm stores the key");
    hnv_reboot();
    CK(rc_cfg_stored(&f) && f.have_seed == RC_SEED_HYBRID, "★ a pairing's confirm stores it hybrid-era (have_seed %u)", f.have_seed);
}

int main(void)
{
    t_keeps_stored(); t_unreadable(); t_other_version(); t_prehybrid();
    if (fails) { printf("radiocfghost: %d FAILED\n", fails); return 1; }
    printf("radiocfghost: all checks passed\n");
    return 0;
}

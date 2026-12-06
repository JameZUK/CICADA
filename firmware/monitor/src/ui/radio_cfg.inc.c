/* radio_cfg.inc.c — persistent radio configuration: everything needed to configure the radio to TX and RX on the
 * mode it was last used on (Analog, DMR, AES / CLEAR), remembered across reboots, so a radio can be picked up and
 * used without re-provisioning over serial.
 *
 * Interface: radio_cfg_load() at boot (then radio_cfg_role_reconcile() after v3lease_load); radio_cfg_save() (`cfg
 * save`, provisioning), radio_cfg_save_settings() (the menu's store-on-change), radio_cfg_store_key() (a pairing
 * confirm), radio_cfg_store_fh() (the FH migration), radio_cfg_wipe() (`cfg wipe`), radio_cfg_show() (`cfg show`).
 * Every save is a NAND write.
 *
 * The record is on the NAND, sealed: object NVO_RC of the NAND settings store, stored only as AES-256-CTR + CMAC
 * under keys from the seal key in the arm record (internal flash, never on the NAND) and this MCU's UID (flash.inc.c
 * nvs_put_sealed / nvs_get_sealed). `cfg wipe` forgets the seal key, which makes every sealed copy left in the
 * store's banks unreadable (a crypto-erase), and deletes the object. The internal-flash pages that once held the
 * record in plaintext are retired; nv_retired_erase_step erases them (they held the plaintext seed) once.
 *
 * The magic/version/CRC check stays on the opened record: a store entry is untrusted input too, and a blank or other
 * record degrades to defaults instead of loading garbage. */

/* settings_store.inc.c is included after this file; `cfg show` reports its bank state so a bench
 * run can prove a save actually reached flash and which A/B bank is live. */
static void prefs_show_line(void);
static int  prefs_wipe(void);   /* returns the readback verdict */

/* A power cut mid-save is nvstore.h's to survive: the previous entry stays the newest valid one until the new one
 * reads back (proven by nvstorehost at every chip operation). */
#define RC_MAGIC    0x47464352u          /* "RCFG" little-endian: R=52 C=43 F=46 G=47 */
/* Version 3: `pl` counts Very Low..Turbo as 0..4, `vlow` is this radio's Very Low APC (0 = derived) and `seed_role`
 * is the v3 IV role stored with the seed. */
#define RC_VER      3u                   /* the only format read */

typedef struct {
    uint32_t magic, ver;
    uint32_t khz;            /* channel frequency in kHz                                   */
    uint8_t  mode;           /* MODE_ANALOG / MODE_DMR — what it was last on               */
    uint8_t  enc;            /* 1 = AES voice, 0 = CLEAR                                    */
    uint8_t  cc;             /* DMR colour code (low nibble)                                */
    uint8_t  pl;             /* TX power level 0..4 (Very Low/Low/Mid/High/Turbo, txpower.h) */
    uint8_t  seed_role;      /* the v3 IV role that belongs to this seed: 0x80 | raw (bit0 role, bit1 assigned).
                              * Boot puts the lease role back to it, so a pairing never confirmed (power-off)
                              * cannot leave the old key under the new role. */
    uint8_t  have_seed;      /* RC_SEED_*: 0 none, 1 stored by pre-hybrid firmware, 2 hybrid-era */
    uint8_t  fh_dis;         /* FH master enable, inverse: 0=enabled (erased default) 1=off — migration input */
    uint8_t  vlow;           /* this radio's measured Very Low APC; 0 = unmeasured (= Low) */
    uint8_t  seed[32];       /* AES-256 root seed, plaintext here: every holder wipes it     */
    uint32_t crc;
} rc_cfg_t;                  /* 4+4+4 +8 +32 +4 = 56 B = 14 words */

/* have_seed (#129, the hybrid pairing). Every firmware before it wrote 1, and its root may have come from a SPAKE2-only
 * pairing, which a recording of the exchange gives up to whoever can take discrete logarithms — so a 1 is removed at the
 * first boot of this firmware (radio_cfg_prehybrid_erase) and never used. This firmware writes 2. Older firmware reads any
 * nonzero value as a key, so a downgrade keeps working with the key it finds. */
#define RC_SEED_NONE   0u
#define RC_SEED_OLD    1u
#define RC_SEED_HYBRID 2u
static int rc_seed_ok(const rc_cfg_t *f){ return f->have_seed == RC_SEED_HYBRID; }   /* the one test every reader uses */

static uint32_t rc_cfg_crc(const rc_cfg_t *c){
    return dfu_crc32((const uint8_t*)c, (uint32_t)((const uint8_t*)&c->crc - (const uint8_t*)c));
}

/* Load at boot. No record, a wrong magic, another version or a bad CRC all leave the compiled-in defaults
 * untouched — a first boot on an empty store comes up on the compiled-in defaults. */
static uint8_t g_rc_loaded = 0;
/* One validity test for every reader: magic, this build's version, CRC. */
static int rc_cfg_ok(const rc_cfg_t *f){
    return f->magic == RC_MAGIC && f->ver == RC_VER && rc_cfg_crc(f) == f->crc;
}
/* The stored record, opened (decrypted + its tag checked) into the caller's *out: 1, or 0 when none is stored, the
 * seal key is gone, or the record is not this build's. *out holds the plaintext seed: every caller wipes it. */
static int rc_cfg_stored(rc_cfg_t *out){
    if(nvs_get_sealed(NVO_RC, RC_VER, out, sizeof *out) && rc_cfg_ok(out)) return 1;
    aesfh_wipe(out, sizeof *out);
    return 0;
}
/* The one writer: sealed into the store, read back by it. 1 = committed; a failure is counted and captured (E-0403). */
static uint32_t g_rc_savefail = 0;
/* A save that would overwrite a record it could not read is refused. The settings save and the partial rewrite keep
 * the stored seed by opening the stored record first. The store answers the same "not there" for an object it does
 * not hold and for one whose page fails its read, so without this one NAND read error + any menu edit 2 s later
 * would write the record with have_seed = 0 — and the pairing key would be gone at the next boot. So: the record is
 * there and cannot be read -> nothing is written, counted here and captured (E-0403 sub 0xA8), and the stored record
 * waits for a read that works (the next save, the next boot). A record of another version, or one this radio cannot
 * open (no seal key), is not a read error: it is replaced. */
static uint32_t g_rc_unreadable = 0;
static int rc_cfg_refuse_unreadable(void){
#ifndef RC_FAULT_OVERWRITE_UNREADABLE   /* R-C3: radiocfghost t_unreadable FAILS */
    if(nvs_unreadable(NVO_RC)){ g_rc_unreadable++; g_rc_savefail++; fault_note(E_NAND_WRITE, 0xA8, (uint8_t)NVO_RC, 0); return 1; }
#endif
    return 0;
}
static int rc_cfg_write(const rc_cfg_t *c){
    if(nvs_put_sealed(NVO_RC, RC_VER, c, sizeof *c)) return 1;
    g_rc_savefail++;
    return 0;
}
/* `hop seed stored` — put back the saved root seed, as boot does, and nothing else. A test that gives the receiver
 * a wrong seed (the decrypt control arm) restores the real key this way; a seed hard-coded in the bench tools would
 * be the wrong key once OTA pairing has replaced it. Returns 1 when a stored seed was loaded, 0 when none is stored
 * (RAM left unchanged). */
static void v3lease_idx_sync(void);              /* v3lease_store.inc.c (later): g_my_idx for the key in use */
static int radio_cfg_seed_stored(void){
    rc_cfg_t f;
    if(!rc_cfg_stored(&f)) return 0;
    const int have = rc_seed_ok(&f);
    if(have){ for(int i=0;i<32;i++) g_hseed[i] = f.seed[i]; ctl_seq_key_replaced(); }   /* so is its counter */
    aesfh_wipe(&f, sizeof f);
    /* ...and the net index: a granted one is this radio's only under the key it was granted under (net_ident.inc.c
     * nid_my_idx), and this is that key back in use */
    if(have) v3lease_idx_sync();
    return have;
}
/* The seed's check value is one-way. CRC-32 is affine over GF(2), so a printed crc32(seed) would be 32 linear
 * equations on the root seed, combinable with any other linear leak. A key check value is the standard construction
 * (the KCV printed beside a symmetric key): the first 4 bytes of SHA-256("aesfh-seed-kcv-v1" || seed). Still 32
 * bits — enough for "do both radios hold the same seed" — but recoverable only by a 2^256 search. Printed as
 * `seedkcv=`, a name distinct from `seedcrc=` on purpose: a value that changed meaning must not be compared with an
 * old one as if it were the same thing. */
static uint32_t seed_kcv(const uint8_t seed[32]){
    static const char dom[] = "aesfh-seed-kcv-v1";
    uint8_t h[32]; sha256_ctx c;
    sha256_init(&c); sha256_update(&c, dom, sizeof dom - 1u); sha256_update(&c, seed, 32u); sha256_final(&c, h);
    uint32_t v = ((uint32_t)h[0] << 24) | ((uint32_t)h[1] << 16) | ((uint32_t)h[2] << 8) | (uint32_t)h[3];
    aesfh_wipe(&c, sizeof c); aesfh_wipe(h, sizeof h);
    return v;
}
/* The check value of the key IN USE (g_hseed): which key that is, not the key — the net identity (net_ident.inc.c
 * nid_my_idx) holds a granted index only under the key it was granted for. Here, with the key's own unit. */
static uint32_t seed_kcv_live(void){ return seed_kcv(g_hseed); }
/* `hop seed stored`'s reply — here, beside the loader. benchctl's teardown checks for "seed restored from flash". */
static void radio_cfg_seed_stored_cmd(void){
    if(radio_cfg_seed_stored()){ puts_("seed restored from flash  seedkcv="); puthex32(seed_kcv(g_hseed)); puts_("\n"); }
    else puts_("no stored seed — RAM seed unchanged\n");
}
/* #129: a key stored by pre-hybrid firmware (have_seed 1) is removed at boot, before anything reads it (radio_cfg_load
 * runs ahead of nid_boot, which reads the record too). Crypto-erased: the seal key is forgotten (only NVO_RC is sealed), so
 * no sealed copy of the old record in any bank of the store opens again; then the record is written back — the settings
 * kept, the key and its role gone — under a fresh seal key; and the net identity that belonged to that key (its granted
 * index, its frozen DMR ID) goes with it. The IV lease is kept, as Wipe Keys keeps it: a counter, not a key, and keeping it
 * is what stops an IV being reused. The member registry is left as `cfg wipe` leaves it: bound to the vanished key's check
 * value, it is never used under another key. Said on the boot console, on the screen and in `cfg show` — not a fault
 * (it is the upgrade doing what it says). The radio comes up with no key: pair again. */
static int     nid_wipe(void);
static uint8_t g_rc_prehybrid;   /* 1 = this boot removed a pre-hybrid key; 2 = it tried and a write did not complete */
static void radio_cfg_prehybrid_erase(const rc_cfg_t *f){
    rc_cfg_t c = *f;
    int ok = 1;
    c.have_seed = RC_SEED_NONE; c.seed_role = 0u;
    aesfh_wipe(c.seed, sizeof c.seed);
    c.crc = rc_cfg_crc(&c);
#ifndef RC_FAULT_PREHYBRID_STILL_SEALED   /* R-C3: the old record's sealed copies left openable -> radiocfghost FAILS */
    ok &= nvk_kek_clear();
#endif
    ok &= rc_cfg_write(&c);
    ok &= nid_wipe();
    aesfh_wipe(&c, sizeof c);
    g_rc_prehybrid = (uint8_t)(ok ? 1u : 2u);
    puts_(ok ? "boot: a key from before the hybrid pairing (#129) was REMOVED — pair the radios again\n"
             : "boot: removing a key from before the hybrid pairing did NOT complete (a store write failed) — it is not used; "
               "pair the radios again\n");
    ui_notify(UI_WARN, "OLD KEY REMOVED - PAIR");
}
static void radio_cfg_load(void){
    rc_cfg_t fr; const rc_cfg_t *f = &fr;
    if(!rc_cfg_stored(&fr)) return;
    const uint8_t pl = f->pl;
    if(f->khz) { g_cur_khz = f->khz; g_chan_khz = f->khz; }   /* the boot's first guess only:
     * the channel store is the channel; this copy (and mode/enc/cc/pl below) is the migration input, and
     * chan_boot_apply() overrides it from the record in use. */
    if(f->mode == MODE_ANALOG || f->mode == MODE_DMR) g_mode = f->mode;
    g_enc_on  = f->enc ? 1u : 0u;
    g_dmr_cc  = (uint8_t)(f->cc & 0x0fu);
    g_tx_pl   = (pl <= PWR_TURBO) ? pl : g_tx_pl;
    /* mirror into the PTT profile so a front-panel press keys what the radio came up in (Cc/enc/power only) */
    g_pttp_cc = (uint8_t)(f->cc & 0x0fu);
    g_pttp_enc = f->enc ? 1u : 0u; g_pttp_pl = (pl <= PWR_TURBO) ? pl : g_pttp_pl;
    /* Not the frequency or the mode: the channel in use owns them, and a copy taken at boot would go stale on the
     * first channel change, so `ptt arm` would retune the radio off its channel (channels.inc.c chan_boot_apply).
     * They stay "keep" (main.c) = the channel in use. Cc / encryption / power are not stale copies: their setters
     * keep both shadows. */
    g_vlow_apc = f->vlow;
#ifndef RC_FAULT_PREHYBRID_LOADED   /* R-C3: a pre-hybrid key loaded and used -> radiocfghost t_prehybrid FAILS */
    if(f->have_seed == RC_SEED_OLD) radio_cfg_prehybrid_erase(f);    /* removed, never loaded */
    else
#endif
    if(f->have_seed){ for(int i=0;i<32;i++) g_hseed[i] = f->seed[i]; ctl_seq_key_replaced(); }   /* so is its counter */
    /* the radio-wide FH switch is retired into each channel: its stored value is the migration's input
     * (channels.inc.c chan_fh_migrate turns every channel off once if it was Off), and the channel in use sets
     * g_fh_enabled */
    g_fh_legacy_off = f->fh_dis ? 1u : 0u;
    g_rc_loaded = 1;
    aesfh_wipe(&fr, sizeof fr);
}

static uint8_t v3lease_role_raw(void);          /* v3lease_store.inc.c (later) */
static void    nid_key_stored(void);            /* net_ident.inc.c (later): the net identity follows the stored key */
static int     nid_wipe(void);
static void    nid_show(void);
static int     chan_flash_show(void);           /* channels.inc.c (later): `cfg show` FLASH channel fields */
static int     v3lease_put_role(uint8_t raw);
/* The live record, built once: with the key (a save) or without it (an fh-only change on a radio that has no stored
 * record — falling back to radio_cfg_save would persist the live seed, after a `cfg wipe` too). */
static void rc_cfg_fill(rc_cfg_t *c, int with_key){
    for(unsigned i=0;i<sizeof *c;i++) ((uint8_t*)c)[i] = 0;    /* no uninitialised padding into flash */
    c->magic = RC_MAGIC; c->ver = RC_VER;
    /* the channel, not the live tune: g_cur_khz is a hop channel while hopping (store-on-change saves mid-hop) */
    c->khz  = with_key ? (g_chan_khz ? g_chan_khz : g_cur_khz) : 0u;   /* no key: no frequency either */
    c->mode = pair_keep_mode();   /* a save during pairing's take-over stores the user's mode */
    c->enc  = enc_operator() ? 1u : 0u;   /* not a private call's forced AES (a Save between its overs) */
    c->cc   = pair_keep_cc();     /* ...and the user's colour code, not the exchange's Cc 1 */
    c->pl   = g_tx_pl;
    c->vlow = g_vlow_apc;
    c->fh_dis = 0u;   /* the channel holds Freq Hop. 0 = nothing to migrate (only chan_fh_migrate clears a 1) */
    if(with_key){
        c->seed_role = (uint8_t)(0x80u | (pair_pend_role_to_persist(&g_pend, v3lease_role_raw()) & 3u));
        c->have_seed = RC_SEED_HYBRID;
        const uint8_t *sd = pair_pend_seed_to_persist(&g_pend, g_hseed); for(int i=0;i<32;i++) c->seed[i] = sd[i];
    }
    c->crc = rc_cfg_crc(c);
}
static int radio_cfg_save(void){   /* returns the write's readback verdict */
    rc_cfg_t c;
    /* While a pairing awaits its SAS answer, a save (menu Save, `cfg save`, `hop on|off`) writes the previous key
     * and role — only the pairing's confirm (pair_decide) may persist the new one (pair_policy.inc.c, pair_pend). The one builder is
     * rc_cfg_fill. */
    rc_cfg_fill(&c, 1);
    int ok = rc_cfg_write(&c);
    /* the key in use is now stored (not the previous one a pending pairing persists): its floor may land */
    if(ok){ uint8_t d = 0; for(int i=0;i<32;i++) d |= (uint8_t)(c.seed[i] ^ g_hseed[i]); if(!d) ctl_seq_key_saved(); }
    aesfh_wipe(&c, sizeof c);
    if(ok) nid_key_stored();   /* the key and its role were (re)written: the net identity follows them */
    return ok;
}

/* The settings save keeps the stored key. Store-on-change (2 s after any menu edit) and the menu's Save reach
 * radio_cfg through settings_save_all; if that wrote the full live record, `hop seed <test>` followed by any menu
 * change would persist the test seed (and its role) 2 s later. So the settings save writes the live settings with
 * the key exactly as stored (seed + role; none stored = none written). A key is persisted only by a pairing confirm
 * (radio_cfg_store_key) and the explicit `cfg save` (provisioning: settings_save_request(1) -> settings_save_all(1)
 * -> radio_cfg_save). Note: `cfg save` must not be routed here, or provisioning stops persisting a new seed.
 * Gate: check_flash_map. */
static int radio_cfg_save_settings(void){
    rc_cfg_t c, fr;
    rc_cfg_fill(&c, 1);
    const rc_cfg_t *f = rc_cfg_stored(&fr) ? &fr : 0;   /* opened from the store into fr (wiped below) */
    if(!f && rc_cfg_refuse_unreadable()){ aesfh_wipe(&c, sizeof c); aesfh_wipe(&fr, sizeof fr); return 0; }
    c.have_seed = 0u; c.seed_role = 0u;
    for(int i=0;i<32;i++) c.seed[i] = 0u;
    if(f && rc_seed_ok(f)){
        c.have_seed = RC_SEED_HYBRID;
        for(int i=0;i<32;i++) c.seed[i] = f->seed[i];
        c.seed_role = f->seed_role;
    }
    c.crc = rc_cfg_crc(&c);
    int ok = rc_cfg_write(&c);
    aesfh_wipe(&c, sizeof c); aesfh_wipe(&fr, sizeof fr);
    return ok;
}

/* The one partial rewrite: write only `fh_dis` (0/1, or -1 = keep), `seed` (0 = keep the stored one) and `raw_role`
 * (0xFF = keep) into the stored record, leaving every other stored field as it is. A confirm must not persist the
 * live frequency: the joiner can still be parked on the pairing rendezvous when the user answers. No stored record:
 * the live fields without the key or the frequency, then the change. Returns the write's readback verdict, so
 * "pairing CONFIRMED — key saved" is printed only when the key landed. */
static int radio_cfg_store_fields(int fh_dis, const uint8_t *seed, uint8_t raw_role){
    rc_cfg_t fr; const rc_cfg_t *f = rc_cfg_stored(&fr) ? &fr : 0;
    /* Nothing stored: the live fields without the frequency, then the change. A full live record here would include
     * the frequency, and a confirm runs while the joiner can still be parked on the pairing rendezvous: the next
     * boot would come up there. */
    if(!f){                                       /* the live fields without the key, then the change */
        if(rc_cfg_refuse_unreadable()){ aesfh_wipe(&fr, sizeof fr); return 0; }   /* stored but unreadable */
        rc_cfg_t c; rc_cfg_fill(&c, 0);
        if(seed){ c.have_seed = RC_SEED_HYBRID; for(int i=0;i<32;i++) c.seed[i] = seed[i]; }
        if(raw_role != 0xFFu) c.seed_role = (uint8_t)(0x80u | (raw_role & 3u));
        if(fh_dis >= 0) c.fh_dis = (uint8_t)(fh_dis ? 1u : 0u);
        c.crc = rc_cfg_crc(&c);
        int ok = rc_cfg_write(&c);
        aesfh_wipe(&c, sizeof c);
        if(ok && (seed || raw_role != 0xFFu)) nid_key_stored();   /* a key or its role: the net identity follows */
        return ok;
    }
    rc_cfg_t c = *f;
    aesfh_wipe(&fr, sizeof fr);
    if(raw_role != 0xFFu) c.seed_role = (uint8_t)(0x80u | (raw_role & 3u));
    if(seed){ c.have_seed = RC_SEED_HYBRID; for(int i=0;i<32;i++) c.seed[i] = seed[i]; }
    if(fh_dis >= 0) c.fh_dis = (uint8_t)(fh_dis ? 1u : 0u);
    c.crc = rc_cfg_crc(&c);
    int ok = rc_cfg_write(&c);
    aesfh_wipe(&c, sizeof c);
    if(ok && (seed || raw_role != 0xFFu)) nid_key_stored();       /* a key or its role: the net identity follows */
    return ok;
}
static int radio_cfg_store_key(const uint8_t *seed, uint8_t raw_role){ return radio_cfg_store_fields(-1, seed, raw_role); }
/* A stored seed that is not the one in use (a hand-set `hop seed <hex>`): a role saved "beside the stored key" would
 * belong to a key that is not live, and the next boot would put that key back with the hand-set seed's role — the
 * same role as its paired peer (one (idx, counter) CTR block under the net key for both radios). */
static int radio_cfg_stored_seed_differs(void){
    rc_cfg_t f;
    if(!rc_cfg_stored(&f)) return 0;
    uint8_t d = 0; for(int i=0;i<32;i++) d |= (uint8_t)(f.seed[i] ^ g_hseed[i]);
    const int differs = rc_seed_ok(&f) && d != 0;
    aesfh_wipe(&f, sizeof f);
    return differs;
}
/* Its one caller is the migration's clear (channels.inc.c chan_fh_migrate): Freq Hop is the channel's. It persists
 * only fh_dis — a full live save would persist a test seed (`hop seed <test>`) and, with FH armed, the current hop
 * channel as the radio's frequency. */
static int radio_cfg_store_fh(uint8_t enabled){ return radio_cfg_store_fields(enabled ? 0 : 1, 0, 0xFFu); }
/* Boot, after v3lease_load: the IV role must be the one stored with the seed. They differ only when a pairing
 * changed the role (written at once — the lease log is append-only) and was never confirmed before power-off: the
 * seed came back as the previous one, so the role must too, or both radios of the old pair can share an IV_0 half. */
static void radio_cfg_role_reconcile(void){
    rc_cfg_t f;
    if(!rc_cfg_stored(&f)) return;
    const uint8_t sr = f.seed_role;
    aesfh_wipe(&f, sizeof f);
    if(!(sr & 0x80u)) return;                                          /* no role stored with this key */
    uint8_t want = (uint8_t)(sr & 3u);
    if(want == v3lease_role_raw()) return;
    puts_(v3lease_put_role(want) ? "boot: v3 role restored to the stored key's (an unconfirmed pairing was abandoned)\n"
                                 : "boot: v3 role restore FAILED (E-0602)\n");
}

static int chan_store_wipe(void);   /* fwd: channels.inc.c (included later) */
static int bpc_store_wipe(void);    /* fwd: bandplan_chan.inc.c (included later) */
static int radio_cfg_wipe(void){
    /* The seal key first: with it gone, no sealed copy of the seed left in any bank of the store can be opened (the
     * crypto-erase); then the object is deleted. Each step's verdict is returned: a wipe whose key did not erase
     * leaves the seed recoverable, and `cfg wipe` must not print "seed zeroed" then. */
    int ok = nvk_kek_clear();
    ok &= nvs_del(NVO_RC);
    /* ...and the menu store: `cfg wipe` promises "defaults apply next boot", and a radio handed on must not keep the
     * previous owner's Squelch/Beep/Roger/Backlight/enc/power/cc (Encrypt=On with the seed zeroed). */
    ok &= prefs_wipe();
    /* ...and the channels, for the same reason: a channel carries Encrypt, Cc, the talk group and the frequencies the
     * previous owner set. The next boot migrates fresh channels from the defaults. */
    ok &= chan_store_wipe();
    /* ...and the hop plans: the radio's plan record (mastership + base) and every channel's own plan, or the fresh
     * channels above inherit the old owner's plans. */
    ok &= bpc_store_wipe();
    /* ...and the net identity: no key, no frozen DMR ID */
    ok &= nid_wipe();
    return ok;
}

/* `cfg` is control.inc.c's command (the AESFH hop config, `cfg digest`); these are wired in as `cfg save` /
 * `cfg wipe` / `cfg show` beside it (control.inc.c forward-declares them; this file is included later). */
static void radio_cfg_show(int argc, char *argv[]){
    (void)argc; (void)argv;
    rc_cfg_t fr; const rc_cfg_t *f = &fr;
    const int valid = rc_cfg_stored(&fr);   /* the one validity test; opened from the NAND store */
    puts_("cfg: stored="); puts_(valid ? "VALID" : "none/invalid");
    puts_("  loaded-at-boot="); puts_(g_rc_loaded ? "yes" : "no");
    if(g_rc_prehybrid) puts_(g_rc_prehybrid == 1u ? "  pre-hybrid-key=REMOVED-AT-BOOT" : "  pre-hybrid-key=REMOVAL-INCOMPLETE");
    puts_("  store=nand sealed");
    if(g_rc_savefail){ puts_(" save-fails="); putdec(g_rc_savefail); }
    if(g_rc_unreadable){ puts_(" refused-unreadable="); putdec(g_rc_unreadable); }
    puts_("\n");
    /* The seed fingerprint, not the seed: a test needs to prove the 32-byte root seed survived the reboot
     * byte-for-byte without exposing key material — the one-way seed_kcv() above (`seedkcv=`). */
    puts_("  LIVE: freq="); putdec(g_cur_khz); puts_("kHz mode=");
    puts_(mon_mode_name(g_mode));
    puts_(" enc="); puts_(g_enc_on ? "AES" : "CLEAR");
    puts_(" cc="); putdec(g_dmr_cc);
    puts_(" pwr="); puts_(PWR_NAME[g_tx_pl <= PWR_TURBO ? g_tx_pl : PWR_TURBO]);
    puts_(" vlow="); putdec(g_vlow_apc);
    puts_(" role="); putdec(v3lease_role_raw() & 1u); puts_((v3lease_role_raw() & 2u) ? "" : "(unassigned)");
    puts_(" seedkcv="); puthex32(seed_kcv(g_hseed)); puts_("\n");
    if(valid){
        /* the channel fields come from the channel in use (what boots, chan_flash_show); radio_cfg's copies only when
         * there is no channel store (they are migration input, and go stale at every channel switch). */
        puts_("  FLASH: ");
        const int from_chan = chan_flash_show();
        if(!from_chan){
            puts_("freq="); putdec(f->khz); puts_("kHz mode=");
            puts_(mon_mode_name(f->mode));
            puts_(" enc="); puts_(f->enc ? "AES" : "CLEAR");
            puts_(" cc="); putdec(f->cc);
        }
        puts_(" ver="); putdec(f->ver);
        if(!from_chan){ puts_(" pwr="); putdec(f->pl); }
        puts_(" vlow="); putdec(f->vlow);
        puts_(" role="); if(f->seed_role & 0x80u) putdec(f->seed_role & 3u); else puts_("-");
        puts_(" seed="); puts_(rc_seed_ok(f) ? "STORED (sealed)" : f->have_seed ? "pre-hybrid (not used)" : "absent");
        if(rc_seed_ok(f)){ puts_(" seedkcv="); puthex32(seed_kcv(f->seed)); }
        puts_("\n");
    }
    aesfh_wipe(&fr, sizeof fr);
    nid_show();
    prefs_show_line();
    puts_("  `cfg save` = remember the CURRENT settings   `cfg wipe` = erase (forgets the seal key)\n");
}

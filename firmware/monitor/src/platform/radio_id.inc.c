/* MON-TU-GUARD */  /* the include order in main.c is load-bearing; this makes a wrong order a compile error instead of a confusing one. */
#ifndef MON_UNIT_CMD_SYS
#error "radio_id.inc.c must be #included AFTER cmd_sys.inc.c"
#endif
#ifndef MON_UNIT_IO
#error "radio_id.inc.c must be #included AFTER io.inc.c"
#endif
#ifndef MON_UNIT_PANEL
#error "radio_id.inc.c must be #included AFTER panel.inc.c"
#endif
#ifndef MON_UNIT_VOICE
#error "radio_id.inc.c must be #included AFTER voice.inc.c"
#endif
#define MON_UNIT_RADIO_ID 1
/* radio_id.inc.c — amalgamation unit (#included by main.c after dfu.inc.c: uses dfu_crc32). Per-radio identity so
 * two flashed radios are distinguishable on the bench and on the host:
 *
 *   - Immutable hardware ID = the GD32 96-bit unique device ID (0x1FFFF7E4/E8/EC). A 32-bit mix of it
 *     (rid_uid_tag) also drives the USB iSerialNumber (see usb_cdc.c build_serial), so the host's
 *     /dev/serial/by-id symlink is unique per radio: usb-CICADA_D868_Monitor_<uidtag>-if00. Renaming does
 *     not change it, which is what host tooling wants.
 *
 *   - User name (mutable, persistent) = a friendly single-word label ([A-Za-z0-9_-]). Shown in `id`, `name`,
 *     and on the dashboard. Survives reboot and `dfu` self-flash.
 *
 *   - DMR call identity (source ID, default destination, group/private): the source of every call's Full LC.
 *
 * The identity lives in the NAND settings store (object NVO_RID, flash.inc.c nvs_*), as stock keeps its settings
 * on the NAND. The record format below is validated (magic + version + CRC) as untrusted input; a store write is
 * read back by nvstore.h itself. Writers: rid_write_cfg() only (the menu's name edit, `name`, `dmrid`), refused
 * while a call is up. Console thread or the menu's save path; never inside a radio loop. */
#define RID_MAGIC     0x49444152u          /* "RADI" (LE) */
#define RID_VER       2u                   /* v2 = name + DMR call identity (dmr_id/dmr_tg/dmr_grp); the only format read */
#define RID_NAME_MAX  23                    /* max name chars; buffer holds 24 incl NUL */

/* 48 B = 12 words. dmr_* sit between name and crc, so crc covers them. The monitor does not read the stock codeplug format,
 * so this record is the monitor's own per-radio DMR ID store; it survives reboot + dfu self-flash. */
typedef struct { uint32_t magic, ver; char name[24];
                 uint32_t dmr_id, dmr_tg; uint8_t dmr_grp, _pad[3];
                 uint32_t crc; } rid_cfg_t;
static char     g_radio_name[24] = "";     /* RAM shadow of the active name ("" until rid_load()) */
static uint32_t g_dmr_id  = 0;             /* this radio's 24-bit DMR source ID (0 => UID-derived default, set by rid_load) */
static uint32_t g_dmr_tg  = 9u;            /* default destination: talkgroup (group call) or radio ID (private) */
static uint8_t  g_dmr_grp = 1u;            /* 1=group call (FLCO 0x00), 0=private call (FLCO 0x03) */

/* 32-bit fingerprint mixing all three words of the 96-bit UID. Warning: must match build_serial() in
 * usb_cdc.c so `id`/`name` show the same tag the host sees in by-id. */
/* Which board this is, from the NAND part (see fl_jedec_latch in flash.inc.c for why that is the discriminator).
 * Identity only: nothing in this firmware branches on it; the RF code of the two stock images is identical. */
static const char *rid_board(void)
{
    if (!g_fl_jedec_ok) return "unread (no NAND access yet)";
    if (g_fl_jedec[1]==0x98 && g_fl_jedec[2]==0xEB) return "AT-D878UVII Plus (NAND 98/EB, 2 Gbit)";
    if (g_fl_jedec[1]==0x98 && g_fl_jedec[2]==0xC2) return "AT-D878UV (NAND 98/C2, 1 Gbit)";
    return "unknown (NAND id not recognised: `flash id`)";
}
static uint32_t rid_uid_tag(void){ return REG(0x1FFFF7E4u) ^ REG(0x1FFFF7E8u) ^ REG(0x1FFFF7ECu); }

static void rid_default_name(char *out){   /* "R-xxxx" from the low 16 bits of the UID tag */
    uint32_t t = rid_uid_tag();
    out[0]='R'; out[1]='-';
    for(int i=0;i<4;i++){ uint32_t nib=(t>>((3-i)*4))&0xFu; out[2+i]=(char)(nib<10?'0'+nib:'a'+(nib-10)); }
    out[6]=0;
}
static uint32_t rid_default_dmr_id(void){   /* unique-per-radio 24-bit DMR ID from the UID tag (never 0) */
    uint32_t d = rid_uid_tag() & 0x00FFFFFFu;
    if(d > DMR_ID_MAX) d &= 0x007FFFFFu;     /* into the menu's range (in-range defaults are unchanged) */
    return d ? d : 1u;
}
static uint32_t rid_cfg_crc(const rid_cfg_t *c){   /* crc over everything before the crc field */
    return dfu_crc32((const uint8_t*)c, (uint32_t)((const uint8_t*)&c->crc - (const uint8_t*)c));
}
static void rid_load(void){                /* load persisted name + DMR identity, else derive UID defaults */
    rid_cfg_t f;
    const int have = nvs_get(NVO_RID, RID_VER, &f, sizeof f) && f.magic == RID_MAGIC && f.ver == RID_VER && rid_cfg_crc(&f) == f.crc;
    if(have && f.name[0]){ int i=0; for(; i<RID_NAME_MAX && f.name[i]; i++) g_radio_name[i]=f.name[i]; g_radio_name[i]=0; }
    else rid_default_name(g_radio_name);
    if(have){ g_dmr_id=f.dmr_id & 0x00FFFFFFu; g_dmr_tg=f.dmr_tg & 0x00FFFFFFu; g_dmr_grp=f.dmr_grp?1:0; if(!g_dmr_id) g_dmr_id=rid_default_dmr_id(); }
    else { g_dmr_id=rid_default_dmr_id(); g_dmr_tg=9u; g_dmr_grp=1u; }
}
static const char *rid_name(void){ if(!g_radio_name[0]) rid_load(); return g_radio_name; }   /* lazy-init safe on any boot path */
/* accessor, not the variable: control.inc.c is included before this file, so it cannot see
 * g_dmr_id directly (a static cannot be extern-ed). A forward-declared function can. */
static uint32_t rid_dmr_id(void){ if(!g_radio_name[0]) rid_load(); return g_dmr_id; }

/* ── the menu's text chokepoint lands here (settings.inc.c forward-declares both) ────────────────
 * Note: the menu's limit is 16, not RID_NAME_MAX (23). A name longer than AESFH_PB_NAME is silently
 * truncated the moment it is advertised over the air, so the menu enforces the limit that actually
 * survives. A longer one can be set from the console when it is meant to stay local-only. */
static void rid_get_name(char *out, unsigned max)
{
    const char *n = rid_name();
    unsigned i = 0;
    if (max == 0u) return;
    while (n[i] && i + 1u < max) { out[i] = n[i]; i++; }
    out[i] = 0;
}
static int rid_write_cfg(const char *name);    /* defined just below: the single writer */
static int radio_rx_call_active(void);          /* fwd: mode_dmr.inc.c (included later) */
/* The identity is not written mid-call, and a write that failed is said. A write takes tens of ms (a hole in the CHAN_D relay
 * and the RX service, the same reason the menu Save waits for the call). Both the menu (here) and `name` (cmd_name) refuse
 * while a call is up, and say so. */
static int rid_busy(void) { return g_tx_active || radio_rx_call_active(); }
static int rid_set_name(const char *s)
{
    if (!s || !s[0]) return 0;                 /* an empty name is a refusal, never a wipe */
    if (rid_busy()) { ui_notify(UI_WARN, "NAME: NOT IN A CALL"); return 0; }
    if (!rid_write_cfg(s)) { ui_notify(UI_WARN, "NAME NOT SAVED"); return 0; }   /* E-0403 noted by the writer */
    return 1;
}

/* Single writer for the whole v2 config: name (NULL/empty => keep current g_radio_name) + the
 * current g_dmr_* shadows. Both `name` and `dmrid` route through here so neither clobbers the other. */
static int rid_write_cfg(const char *name){
    rid_cfg_t c; c.magic=RID_MAGIC; c.ver=RID_VER;
    const char *src = (name && name[0]) ? name : (g_radio_name[0] ? g_radio_name : (const char*)0);
    int i=0;
    if(src){ for(; src[i] && i<RID_NAME_MAX; i++){ char ch=src[i];
        if(!((ch>='0'&&ch<='9')||(ch>='A'&&ch<='Z')||(ch>='a'&&ch<='z')||ch=='-'||ch=='_')) ch='_';  /* by-id/USB-safe */
        c.name[i]=ch; } }
    if(i==0){ rid_default_name(c.name); while(c.name[i]) i++; }    /* never persist an empty name */
    for(; i<24; i++) c.name[i]=0;
    c.dmr_id=g_dmr_id & 0x00FFFFFFu; c.dmr_tg=g_dmr_tg & 0x00FFFFFFu; c.dmr_grp=g_dmr_grp?1:0;
    c._pad[0]=c._pad[1]=c._pad[2]=0;
    c.crc = rid_cfg_crc(&c);
    /* read it back (nvstore.h's nv_put reads every entry back); a failed write leaves the live identity alone: the previous
     * record stays the stored one, and E-0403 is noted by the store. */
    if(!nvs_put(NVO_RID, RID_VER, &c, sizeof c)) return 0;
    rid_load();
    return 1;
}
static int rid_save(const char *name){      /* persist a new name (keeps DMR identity); 1=ok, 0=rejected(empty) */
    if(!name || !name[0]) return 0;
    return rid_write_cfg(name);
}
static void call_identity_follow(void);   /* call_wire.inc.c: the RX accept list follows the identity */
static int  nid_id_change_ok(uint32_t id);   /* net_ident.inc.c (later): the DMR ID is frozen while a net key is held */
/* THE ONE DMR ID SETTER. The menu's Radio ID (settings_apply.inc.c SET_RADIO_ID, which also replays the stored menu
 * prefs at boot) and the console's `dmrid` (rid_save_dmr) set this radio's DMR ID here and nowhere else (R-U1). 0 (or
 * above 24 bits, masked to 0) is the UID-derived default. Refused while a call is up (an over's LCs and its voice key
 * must name one ID) and while this radio holds a net key and the value is not the frozen ID (net_ident.inc.c: the net
 * knows it by that ID). 1 = set (or unchanged), 0 = refused: frozen, -1 = refused: a call is up. RAM: the callers save. */
static int rid_set_dmr_id(uint32_t id){
    id &= 0x00FFFFFFu; if(!id) id = rid_default_dmr_id();
    if(id == g_dmr_id) return 1;
    if(!nid_id_change_ok(id)) return 0;
    if(rid_busy()) return -1;
    g_dmr_id = id;
    call_identity_follow();
    return 1;
}
/* persist the DMR call identity (keeps the name). 1 = saved, 0 = the write did not verify, -1 = the ID was refused by
 * the setter (nothing changed, nothing written). */
static int rid_save_dmr(uint32_t id, uint32_t tg, int grp){
    if(rid_set_dmr_id(id) <= 0) return -1;
    g_dmr_tg = tg & 0x00FFFFFFu; g_dmr_grp = (uint8_t)(grp?1:0);
    call_identity_follow();
    return rid_write_cfg((const char*)0);
}
/* Build the 9-byte ETSI TS 102 361-1 Full LC PDU from this radio's persistent DMR identity — the payload
 * the SCT wants over HPI field 0x43 (subtype 0x01 header / 0x11 voice / 0x02 terminator). The SCT does all
 * FEC + embedded-LC spreading + CC insertion; the firmware only supplies these 9 info bytes. On-air big-endian
 * order. Declared early in voice.inc.c (forward). */
static void dmr_build_lc(uint8_t *lc){
    if(!g_dmr_id) rid_load();                       /* ensure identity shadows are populated */
    lc[0] = g_dmr_grp ? 0x00u : 0x03u;              /* FLCO: 0x00 Group Voice / 0x03 Unit-to-Unit (private) */
    /* Privacy is advertised in the LC. Read off a stock AES-256 call on the air (dsd-fme -Z):
     *     stock LC  [00][10][40][BC][61][4E][BC][61][4E]   FLCO=00 FID=10 SVC=40
     * FID 0x10 = the DMRA feature set (dsd-fme echoes it as "DMRA Compatible AES-256");
     * ServiceOptions bit 6 (0x40) = privacy. Stock repeats that LC in the embedded signalling every
     * superframe (`DMR LE SB ALG ID: 25; KEY ID: 01; AES256` in every superframe), so a receiver is
     * told the call is encrypted continuously, not once. Without it every burst announces a plain
     * `Group Call`, and the PI header alone (`hw pi 1`) changes nothing on air.
     * Note: not the PF bit. Byte 0 bit 7 is the ETSI Protect Flag and the obvious candidate, but stock
     * leaves it 0, as this code does. Values are stock's transmitted bytes, not the spec's prose. */
    lc[1] = g_dmr_lc_priv ? 0x10u : 0x00u;          /* FID: 0x10 = DMRA (stock, encrypted call) */
    lc[2] = g_dmr_lc_priv ? 0x40u : 0x00u;          /* ServiceOptions bit6 = PRIVACY (stock) */
    lc[3] = (uint8_t)(g_dmr_tg >> 16); lc[4] = (uint8_t)(g_dmr_tg >> 8); lc[5] = (uint8_t)g_dmr_tg;  /* DEST 24-bit */
    lc[6] = (uint8_t)(g_dmr_id >> 16); lc[7] = (uint8_t)(g_dmr_id >> 8); lc[8] = (uint8_t)g_dmr_id;  /* SRC 24-bit */
}
/* The SRC of the LC this radio airs (bytes 6..8 of dmr_get_lc's body, voice.inc.c): the one DMR ID its voice key is
 * derived for (voice_keyup) and checked against the frozen one (dmr_over). Read back from the LC builder itself, so the
 * sender in the key and the talker every receiver reads off the air are one value from one place, whichever body the
 * LC has. nidhost checks it against the receiver's own parse of the burst (call_lc_talker). */
static uint32_t dmr_lc_src(void){
    uint8_t lc[9]; dmr_get_lc(lc);
#ifndef RID_FAULT_TX_SRC_IS_DST     /* fault injection (R-C3): the key's sender read from the DEST field (nidhost) */
    return ((uint32_t)lc[6] << 16) | ((uint32_t)lc[7] << 8) | (uint32_t)lc[8];
#else
    return ((uint32_t)lc[3] << 16) | ((uint32_t)lc[4] << 8) | (uint32_t)lc[5];
#endif
}
/* There is no whole-record clear: `name default` and `dmrid default` each reset one field, writing the computed
 * UID default into it and keeping the rest (rid_save / rid_save_dmr, through the single writer rid_write_cfg).
 * A whole-record erase as the implementation of a per-field "default" would silently destroy the other field.
 * A genuine factory reset, if ever wanted, gets its own name and a warning. */
static void rid_print_id(void){
    puts_("  name  "); puts_(rid_name()); putc_('\n');
    puts_("  dmrid "); putdec(g_dmr_id); puts_(g_dmr_grp?"  -> TG":"  -> priv "); putdec(g_dmr_tg);
    puts_(g_dmr_grp?" (group)\n":" (private)\n");
    puts_("  uid   "); puthex(REG(0x1FFFF7ECu),8); puthex(REG(0x1FFFF7E8u),8); puthex(REG(0x1FFFF7E4u),8); putc_('\n');
    puts_("  by-id CICADA_D868_Monitor_"); puthex(rid_uid_tag(),8); puts_("   (host /dev/serial/by-id)\n");
}
static void cmd_name(int argc, char *argv[]){
    rid_name();                            /* ensure name + DMR shadows are loaded before any save */
    if(argc<2){
        puts_("radio identity:\n"); rid_print_id();
        puts_("usage: name <label> | name default\n");
        puts_("  <label> = single word [A-Za-z0-9_-], persists across reboot + dfu self-flash.\n");
        puts_("  the USB by-id serial is the fixed UID tag (independent of the name).\n");
        return;
    }
    if(rid_busy()){ puts_("name: refused — a call is up; try after the call\n"); return; }   /* not mid-call */
    if(streq(argv[1],"default")||streq(argv[1],"clear")){
        /* Selective: reset only the name, keep the DMR identity (they share one record).
         * The defaults are deterministic functions of the UID (rid_default_name / rid_default_dmr_id),
         * so there is no need to know whether a field was persisted or derived: write the computed
         * default into the field being reset. rid_save() -> rid_write_cfg(name) re-writes the record
         * with the new name and the current g_dmr_* shadows, so the identity survives.
         * Note: the record then exists holding the default rather than being absent; observably the
         *   same, because rid_load() derives exactly these values when the record is missing. */
        { char dn[24]; rid_default_name(dn);
          /* the save's verdict, as `name <label>` reports it */
          if(!rid_save(dn)){ puts_("  Warning: NOT persisted (E-0403)\n"); return; } }
        puts_("name reset to default (DMR identity kept):\n"); rid_print_id(); return;
    }
    if(rid_save(argv[1])){ puts_("name set: "); puts_(rid_name());
        puts_("  (persisted; console/display update now — USB serial is UID-fixed, unchanged)\n"); }
    /* a rejected name and a write that did not verify are different answers */
    else if(!argv[1][0]) puts_("name rejected (empty)\n");
    else puts_("name NOT saved (E-0403): the stored name is unchanged\n");   /* the store keeps the previous record */
}
/* DMR IDs are conventionally decimal: parse decimal by default, hex only with an explicit 0x prefix
 * (parse_num is hex-default monitor-wide, which would silently mangle a bare decimal DMR ID). */
static uint32_t parse_dmrid(const char *s, int *ok){
    uint32_t v=0; int any=0;
    if(s[0]=='0' && (s[1]=='x' || s[1]=='X')){ v = parse_num(s, ok); any = *ok; }   /* explicit hex */
    else while(*s && !is_sp(*s)){ char c=*s++; if(c<'0'||c>'9'){ *ok=0; return 0; } v=v*10u+(uint32_t)(c-'0'); any=1;
        if(v > 0x00FFFFFFu){ *ok=0; return 0; } }   /* a DMR ID is 24 bits: 16777216 must not mask to 0 = the default */
    /* the menu's range (menu.inc.c DMR_ID_MIN..MAX), for both spellings: a value the menu shadow cannot hold reverts at boot */
    if(any && (v < DMR_ID_MIN || v > DMR_ID_MAX)){ *ok=0; return 0; }
    *ok=any; return v;
}
/* `dmrid` — set/show this radio's persistent 24-bit DMR call identity (source ID + default destination +
 * group/private). Stored in the same DFU-surviving record as the name. Every DMR call's Full LC needs a
 * source ID; the monitor does not use the stock codeplug (preserved but a different format), so this is where it lives. */
static int  prefs_save(void);   /* settings_store.inc.c (later in the amalgamation) */
/* The DMR identity has two stores, and the console writes both. RID_CFG (here) and the menu prefs (SET_RADIO_ID /
 * SET_TALKGROUP / SET_CALL_TYPE are persistable) are both replayed at boot, prefs last (main.c: a value set in the menu
 * wins), so writing only RID_CFG would make `dmrid 1234` revert at the next reboot to whatever the menu last saved.
 * prefs_save() re-reads the live g_dmr_* first, so both agree. */
static uint32_t nid_frozen_id(void);   /* net_ident.inc.c (later): the frozen DMR ID */
/* 1 = set and saved, 0 = set but not saved (said), -1 = refused by the setter: nothing changed (said) */
static int dmrid_persist(uint32_t id, uint32_t tg, int grp){
    int ok = rid_save_dmr(id, tg, grp);
    if(ok < 0){ puts_("dmrid: REFUSED — this radio holds a net key, so its DMR ID stays "); putdec(nid_frozen_id());
                puts_(" (`cfg wipe` lifts the freeze; then pair again) — unchanged\n"); return -1; }
    /* a failed ID write does not touch the prefs copy: that copy (replayed last at boot) brings the previous ID back,
     * so "NOT persisted" is true. */
    int pok = ok ? prefs_save() : 0;
    /* a failed write leaves the stored record (name and ID) unchanged */
    if(!ok) puts_("  Warning: NOT persisted (E-0403): in use until a restart, which brings back the stored ID\n");   /* the store keeps the previous record */
    /* the prefs copy is replayed last at boot: an ID write that verified with a prefs write that did not still reverts
     * the ID at the next reboot, so a failed prefs write fails the persist too. */
    else if(!pok) puts_("  Warning: the ID saved but the menu prefs copy did not (E-0403): the next boot replays the OLD ID\n");
    return ok && pok;
}
static void cmd_dmrid(int argc, char *argv[]){
    rid_name();                            /* ensure shadows loaded */
    if(argc<2){
        puts_("DMR call identity:\n");
        puts_("  src ID  "); putdec(g_dmr_id); putc_('\n');
        puts_("  dest    "); putdec(g_dmr_tg); puts_(g_dmr_grp?"  (group/TG)\n":"  (private)\n");
        puts_("usage: dmrid <srcID> [destID] [g|p]   (decimal or 0xhex; persists across reboot + dfu)\n");
        puts_("       dmrid default                  (reset to UID-derived unique ID)\n");
        return;
    }
    /* not mid-call (the `name` rule, rid_busy) */
    if(rid_busy()){ puts_("dmrid: refused — a call is up; try after the call\n"); return; }
    if(streq(argv[1],"default")||streq(argv[1],"clear")){
        /* Selective: reset only the DMR identity, keep the name. See the note on
         * `name default`. rid_save_dmr() -> rid_write_cfg(NULL) keeps g_radio_name. The values are
         * rid_load()'s own no-record defaults: UID-derived id, TG 9, group call. */
        if(dmrid_persist(rid_default_dmr_id(), 9u, 1) < 0) return;
        puts_("DMR id reset to default (radio name kept):\n"); rid_print_id(); return;
    }
    int o=1; uint32_t id=parse_dmrid(argv[1],&o);
    if(!o){ puts_("bad srcID (decimal, or 0xhex; 1..16776415)\n"); return; }
    uint32_t tg=g_dmr_tg; int grp=g_dmr_grp;
    if(argc>2){ uint32_t v=parse_dmrid(argv[2],&o); if(!o){ puts_("bad destID (decimal, or 0xhex; 1..16776415)\n"); return; } tg=v; }   /* a bad destID is refused, not ignored */
    if(argc>3){ char x=argv[3][0];   /* only g/p (or 1/0): any other token is refused */
        if(argv[3][1] || !(x=='g'||x=='G'||x=='1'||x=='p'||x=='P'||x=='0')){ puts_("bad call type (g = group, p = private) — unchanged\n"); return; }
        grp=(x=='g'||x=='G'||x=='1'); }
    if(dmrid_persist(id,tg,grp) < 0) return;
    puts_("DMR id set: src="); putdec(g_dmr_id); puts_(" dest="); putdec(g_dmr_tg);
    puts_(grp?" (group)\n":" (private)\n");
}

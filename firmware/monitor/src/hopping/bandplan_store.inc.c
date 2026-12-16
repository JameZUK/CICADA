/* bandplan_store.inc.c — the rules for loading and saving the FH band plan, mastership, and the `plan` console command.
 *
 * Split on purpose, following settings.inc.c / settings_store.inc.c: bandplan.inc.c is the model —
 * pure arithmetic and validation, included early (rtc_hop.inc.c presents it as the hopset) and
 * provable on host by bandplanhost.c because it touches no device. This file holds the rules (what a load and a save
 * mean, mastership, the console) and is included late. The records themselves — the radio's (bps_cfg_t: mastership +
 * the base plan) and a plan per channel, their CRC and the store counters — are bandplan_chan.inc.c's.
 *
 * Storage: the plan is an object of the NAND settings store (nvstore.h, bound in flash.inc.c), and a failed save keeps
 * the previous stored plan (the store's append log). The old internal flash page 0x0807A800 is erased once
 * (nv_retired_erase_step) and never read; check_flash_map.py keeps the internal-flash map non-overlapping.
 *
 * A save is a deliberate action, never a timer. A stored record that does not validate restores nothing (the CRC covers
 * the whole record), so a bad record is a safe and obvious failure — the radio hops nothing it did not validate and the
 * digest says so — never a half-valid plan. Console thread; `plan save` is refused while a call is up or a pairing is
 * undecided. */

/* One source of truth. term and is_master live in the FSM (mastership.inc.c) and nowhere else — mastership is the
 * radio's. The plan's version is the channel's: (g_bp_term, g_bp_seq), bandplan_chan.inc.c, swapped with the plan on a
 * channel select. An edit is issued under mastership's term (plan_save_bumped: the one master's edit of any channel
 * out-ranks every older one), and a Take Master / grant / reclaim re-issues the selected channel's plan under the new
 * term. The packed (term<<16)|seq exists only where it is needed — the digest and the wire — and is always computed,
 * never stored. */
/* fwd: bandplan_wire.inc.c, same TU, included later — the `plan advert|push` commands below drive
 * it, and it drives bp_serialise_of()/bp_version() from here. Functions only, per the amalgamation. */
static int  bpw_advert(void);
static int  bpw_net_request(void);           /* `plan push` = the Hop Plan page's Send to Net: one request, one sender */
static void bpw_report(void);
static void bpw_grant_arm(uint16_t to_id);   /* arm a CFG_GRANT; bpw_service sends it */
static void nreg_force_skip(void);           /* net_reg.inc.c (later): a takeover skips what the old master may have granted */
static void nreg_show(void);                 /* net_reg.inc.c: `plan net` */
static void nreg_bcast_soon(uint32_t delay_ms, uint8_t tries, uint32_t joiner);

static ms_state g_ms;
static uint32_t bp_version(void){ return ms_version(g_bp_term, g_bp_seq); }   /* the selected channel's plan */
/* The bytes two radios' digests cover: the channel's net (hop_net: frequency + colour code) and its plan. A plan can
 * therefore only be adopted — or compared — by a radio on the same channel net (bpw_deserialise checks the net first). */
static uint32_t bp_blob_of(const bandplan_t *p, uint8_t *out, uint32_t max){
    if(max < 4u) return 0u;
    nv_put32(out, hop_net());
    return 4u + bp_serialise_of(p, out + 4u, max - 4u);
}
static uint32_t bp_blob(uint8_t *out, uint32_t max){ return bp_blob_of(&g_bp, out, max); }   /* the live plan's */

/* Load. Two records: the radio's (mastership; NVO_BPS) and the selected channel's plan (bpc_select: its own record, else
 * the base copy — validated, refused whole). A first boot on erased flash: no record = no plan, nobody master.
 * The ID mastership names this radio by follows the DMR ID (call_identity_follow, call_wire.inc.c). */
static void bandplan_identity_follow(void){ ms_set_self(&g_ms, (uint16_t)rid_dmr_id()); }
/* The terms this radio has heard survive a reload: they are not this plan's version (the reload restores that), only what
 * the net has seen — reset, the next Take Master would re-use a version the slave already holds with a different plan
 * (both raise FH PLAN MISMATCH, neither adopts). Zero at boot, so a cold start is unchanged. */
static void bps_ms_restore(const bps_cfg_t *f){
    const uint16_t heard0 = ms_term_seen(&g_ms);
    ms_init(&g_ms, (uint16_t)rid_dmr_id(), f->ms_term, f->is_master);
#ifndef BPS_FAULT_RELOAD_FORGETS_HEARD     /* R-C3 */
    if (heard0 > g_ms.term_heard) g_ms.term_heard = heard0;
#endif
}
/* boot: 1 = at boot (mastership only — the channel's plan follows in chan_boot_apply); 0 = runtime `plan load` (a newer
 * live plan is kept); 2 = `plan load stored`, the bench teardown's undo: the saved record replaces the live plan, version
 * included — a run's `plan force` raises the term without saving, and keeping the newer live plan would leave every later
 * teardown unable to hand back the saved radio. */
static void bandplan_load(int boot)
{
    bps_cfg_t f; const int have = bps_read(&f);
    /* Mastership is initialised on every boot, not only a stored record's: g_ms left all-zero would read as "radio 0 is
     * master" (not 0xFFFF "none known"), and a handover addressed to id 0 would be taken as this radio's. At boot only:
     * at runtime only a record that actually loads moves mastership. */
#ifndef BPS_FAULT_RUNTIME_DEMOTES     /* R-C3 */
    if(boot == 1)
#endif
    ms_init(&g_ms, (uint16_t)rid_dmr_id(), 0u, 0u);
    if(boot == 1){ if(have){ ms_init(&g_ms, (uint16_t)rid_dmr_id(), f.ms_term, f.is_master); g_bps_loaded++; } return; }
    const bandplan_t live = g_bp; const uint16_t lt = g_bp_term, ls = g_bp_seq; const int hm = g_hop_mode;
    (void)bpc_select(g_bpc_slot, g_bpc_khz, g_bpc_hb);
    /* A runtime `plan load` never moves a plan backwards: a newer live plan (a `plan force`, or a granted term whose save
     * failed, that the slaves already adopted) is kept whole, version included — one version naming two plans raises a
     * mismatch nothing resolves. A same-version record restores the stored ranges (a bench RAM edit) without
     * re-initialising mastership (a handover / grant in flight keeps its state); only an older live version is
     * replaced, and mastership with it. */
#ifndef BPS_FAULT_RUNTIME_TERM_BACK     /* R-C3 */
    if(boot == 0){
        const uint32_t was = ((uint32_t)lt << 16) | ls, stored = bp_version();
        if(was > stored){ k_mutex_lock(&g_bus); g_bp = live; g_bp_term = lt; g_bp_seq = ls; g_hop_mode = hm; k_mutex_unlock(&g_bus);
                          g_bps_kept_live++; return; }   /* the hop set changes under g_bus (#179) */
        if(was == stored){ g_bps_loaded++; return; }
    }
#endif
    if(have) bps_ms_restore(&f);
    g_bps_loaded++;
}

/* Save — the selected channel's plan (its own record from now on) and mastership (the radio's record). Validates first: a
 * plan that would be refused on the next boot must not reach the store. */
static int bandplan_save(void)
{
    /* A pairing awaiting its answer persists nothing: the plan its handover installed is saved on confirm
     * (pair_decide) and replaced by this stored one on reject. Reports success — the wire callers' adoption did
     * happen, in RAM, which is what they act on; the console's `plan save` refuses before here. */
    if(pair_pend_defer_plan(&g_pend)) return 1;
    uint32_t which = 0;
    if(bp_check(&which) != BP_OK) return 0;
    /* A torn or refused write is a failed save, not a silent one: the store reads each entry back (nv_put) and, on a
     * failure, keeps the previous stored one (E-0403 noted by the store).
     * R-C3: check_bandplan pins both writes (a save that skipped mastership would forget a Take Master at reboot). */
    if(!bpc_put(g_bpc_slot, &g_bp, g_bp_term, g_bp_seq) || !bps_write_ms(g_ms.term, g_ms.is_master)){ g_bps_savefail++; return 0; }
    g_bpc_own = 1u;
    g_bps_saves++;
    return 1;
}

/* The menu's Take Master action. A function, not direct access to g_ms, because only functions cross units in this
 * amalgamation and because settings_apply.inc.c has no business reaching into the FSM's state — it names an intent,
 * this file owns the mechanism. Does not transmit and does not key: it bumps this radio's term locally and the peer
 * learns from the next advert. Not persisted here either — `plan save` is the deliberate write, as everywhere else. */
/* The time authority is the plan master (one master for both). timesync_wire.inc.c is included earlier, so it reaches
 * mastership through these two functions, forward-declared there — never g_ms itself. */
static int      bp_is_master(void)  { return g_ms.is_master ? 1 : 0; }
static uint16_t bp_master_idx(void) { return g_ms.master_id; }          /* 0xFFFF = no master known */

/* The plan a join hands over (pair_wire.inc.c): 0 = no plan (nothing to hand over), 1 = a plan with a version, -1 = a plan
 * whose version is 0.0 — never issued, so the joiner, which adopts only a plan newer than none, would refuse it. */
static int bp_plan_ready(void)
{
    if (!bp_total()) return 0;
    return bp_version() ? 1 : -1;
}

static int bp_force_master(void)
{
    if (ms_force(&g_ms) != MS_BECAME_MASTER) return 0;
    g_bp_term = g_ms.term;   /* the selected channel's plan is re-issued under the new term */
    /* A new term starts at seq 0, and that is load-bearing rather than tidy. version is
     * (term<<16)|seq compared with a plain `>`, so if seq carried over, a radio that seized
     * mastership at term T with seq 9000 would out-rank a peer's genuinely newer (T,5) plan and
     * refuse it — the anti-rollback inverted by the very act that was supposed to hand over
     * authority. Resetting here keeps "any newer term beats any older one" true unconditionally. */
    g_bp_seq = 0u;
    /* The member registry travels with mastership, but a seizure cannot ask the old master what it granted since this
     * radio last heard its registry: the indices it may have handed out are skipped, stored before this radio can grant
     * any (net_reg.inc.c). Also on a pairing's own seizure (bpw_pair_master_push), where it skips in the net being left. */
    nreg_force_skip();
    return 1;
}

/* ---- what the menu shows. Defined here, beside the data, and forward-declared by
 * menu_render.inc.c — which is included earlier and must not reach into g_bp/g_ms itself. That is
 * the GUI<->radio boundary kept everywhere: the radio publishes status, the GUI draws it. Each writes a short
 * NUL-terminated string into a caller-supplied buffer. */
static void bp_menu_set(char *out)                       /* "3R X 280CH" */
{
    char *p = out; uint32_t on = 0, i;
    for(i = 0; i < g_bp.n && i < BP_MAX_RANGES; i++) if(g_bp.r[i].on) on++;
    p = ui_u32(p, on); *p++='R'; *p++=' '; *p++='X'; *p++=' ';
    p = ui_u32(p, bp_total()); *p++='C'; *p++='H'; *p = 0;
}
static void bp_menu_role(char *out)                      /* "MASTER T3" / "SLAVE T3" */
{
    char *p = out; const char *r = g_ms.is_master ? "MASTER" : "SLAVE";
    while(*r) *p++ = *r++;
    *p++=' '; *p++='T'; p = ui_u32(p, g_ms.term); *p = 0;
}
/* Note: four bytes, not eight — the menu's value column cannot hold 16 hex characters. Four is ample for
 * a person comparing two screens (a collision is 1 in 4 billion) and is not enough to be treated
 * as an authenticator; `plan show` prints the full eight. Said here because an abbreviated digest
 * described as "the digest" invites exactly that mistake. */
static uint32_t g_bp_digest_runs = 0;   /* real digest computations behind the menu row (`plan show`) */
/* The plan ID is computed on the console thread and only read by the menu (R-U2: the radio publishes, the GUI reads).
 * Computed inside the menu paint it overflows t_ui's stack (2560 B, 460 B free): ui_tick -> menu_paint_now -> mr_info ->
 * aesfh_cfg_digest (848 B) -> hkdf_sha256 -> hmac3 -> sha256 block = ~2.6 KB by the compiler's own -fstack-usage —
 * scrolling the Hop Plan page to the Plan ID row soft-reset the radio. This runs from the console idle loop, beside
 * bpw_service (main.c: the thread sized for the deep chains).
 * Cached on its inputs: recomputed only when the seed, the version or the plan bytes change (keyed by their CRCs, cheap
 * next to HKDF + AES + CMAC), and the inputs are looked at no more than every 250 ms. */
static volatile uint32_t g_bp_dig_pub;    /* the digest's first 4 bytes, dig[0] in the top byte — one word, so a read is never torn */
static volatile uint8_t  g_bp_dig_have;   /* 0 until the first computation (the row shows "-") */
static void bp_menu_digest_service(uint32_t now_ms)
{
    static uint32_t k_ver = 0xFFFFFFFFu, k_blob, k_seed, last_ms; static uint8_t ran;
    if(ran && (uint32_t)(now_ms - last_ms) < 250u) return;
    ran = 1u; last_ms = now_ms;
    uint8_t blob[128]; uint32_t bn = bp_blob(blob, sizeof blob);
    const uint8_t *key = ckey();   /* the channel's key */
    uint32_t ver = bp_version(), cb = dfu_crc32(blob, bn), cs = dfu_crc32(key, 32);
    if(g_bp_dig_have && ver == k_ver && cb == k_blob && cs == k_seed) return;
    uint8_t dig[8]; aesfh_cfg_digest(dig, key, ver, blob, bn);
    k_ver = ver; k_blob = cb; k_seed = cs; g_bp_digest_runs++;
    g_bp_dig_pub = ((uint32_t)dig[0] << 24) | ((uint32_t)dig[1] << 16) | ((uint32_t)dig[2] << 8) | dig[3];
    g_bp_dig_have = 1u;
}
static void bp_menu_digest(char *out)                    /* "A1B2C3D4" — t_ui: a read of what the service published */
{
    static const char HEX[] = "0123456789ABCDEF";
    if(!g_bp_dig_have){ out[0] = '-'; out[1] = 0; return; }
    const uint32_t d = g_bp_dig_pub;
    for(int i = 7; i >= 0; i--) *out++ = HEX[(d >> (4 * i)) & 0xFu];
    *out = 0;
}

#include "plan_edit.inc.c"   /* plan_edit() + plan_save_bumped() + the draft (#111): the console's and the Hop Plan page's one edit and save */

/* ---- `plan` — inspect and edit the band plan ------------------------------------------------- */
/* one line per range of a plan: the live plan's as `  [i] ON ...`, a held draft's (#111) as `  draft i: ON ...` — no
 * brackets, so no parser of the live lines (pairota RANGE_RE is unanchored) can read a draft range as a live one */
static void plan_show_ranges(const bandplan_t *p, int draft)
{
    for(uint32_t i = 0; i < p->n && i < BP_MAX_RANGES; i++){
        uint32_t top = p->r[i].base_kHz*1000u + (uint32_t)(p->r[i].count-1u)*p->r[i].step_Hz;
        int re = bp_range_check(&p->r[i]);
        if(draft){ puts_("  draft "); putdec(i); puts_(": "); } else { puts_("  ["); putdec(i); puts_("] "); }
        puts_(p->r[i].on ? "ON  " : "off ");
        putdec(p->r[i].base_kHz); puts_(".."); putdec(top/1000u); puts_(" kHz  @");
        putdec(p->r[i].step_Hz); puts_(" Hz  x"); putdec(p->r[i].count);
        puts_(bp_band_of(p->r[i].base_kHz) == 1 ? "  VHF" : "  UHF");
        if(re != BP_OK){ puts_("  Warning: "); puts_(bp_why(re)); }
        putc_('\n');
    }
}
static void plan_show(void)
{
    uint32_t which = 0; int e = bp_check(&which);
    puts_("plan v"); putdec(g_bp_term); puts_("."); putdec(g_bp_seq);
    /* whose plan: the channel in use (its number, as the screen shows it), and whether it is the channel's own or the
     * base copy (bandplan_chan.inc.c) */
    puts_("  ch "); putdec(cs_no_of_slot(g_bpc_slot)); puts_(g_bpc_own ? " own" : " base");
    puts_(g_ms.is_master ? "  MASTER T" : "  slave T"); putdec(g_ms.term);
    if(!g_ms.is_master && g_ms.master_id != 0xFFFFu){ puts_(" (master="); putdec(g_ms.master_id); puts_(")"); }
    if(g_ms.ho_pending){ puts_(" HANDOVER->"); putdec(g_ms.ho_to); }
    puts_("  ranges="); putdec(g_bp.n);
    puts_("  hopset N="); putdec(bp_total());
    puts_("  "); puts_(e == BP_OK ? "VALID" : "INVALID");
    if(e != BP_OK){ puts_(" (slot "); putdec(which); puts_(": "); puts_(bp_why(e)); puts_(")"); }
    puts_(g_bp.flags & BP_F_OVERS ? "  band=overs" : "  band=live");   /* the plan's Band Change (in its digest) — last, so
                                                                       * the recipes' `ranges= hopset N=` parsers read on unchanged */
    putc_('\n');
    plan_show_ranges(&g_bp, 0);
    /* Say it at configure time, not after a call. Every range is individually legal — the straddle check only forbids
     * one range crossing the divide — so a plan spanning both bands is one the editor accepts, and the per-range
     * VHF/UHF labels above are the ingredients, not the conclusion. */
    { if(bp_spans_bands())
          puts_("  Note: THIS PLAN SPANS VHF AND UHF. A hop between the bands re-bands in the gap between\n"
                "    bursts, mid-over included; Band Change (Live / Per Over) decides whether an over\n"
                "    follows it.\n"); }
    /* The digest is what two radios compare. Printing it here is the whole point: a person can read it off both
     * radios and see agreement, without either needing to hear the other. */
    { uint8_t blob[128]; uint32_t bn = bp_blob(blob, sizeof blob);
      uint8_t dig[8]; aesfh_cfg_digest(dig, ckey(), bp_version(), blob, bn);   /* the channel's key */
      puts_("  digest="); phn(dig, 8); puts_("  (must MATCH on every radio in the net)  menu-row computes="); putdec(g_bp_digest_runs); puts_("\n"); }
    /* The store's own health. `loaded=0` on a radio a plan was saved to is the only way to tell
     * "the plan never came back from flash" from "the plan came back and is the default anyway" —
     * on the glass those look identical, and one is a persistence bug. `rejected` counts a stored
     * record this build refused (older build, different band windows): the radio is not hopping
     * what was saved, and nothing else would say so. */
    bpw_report();                    /* the sync health — owned by bandplan_wire.inc.c */
    puts_("  store: saves="); putdec(g_bps_saves);
    puts_(" loaded="); putdec(g_bps_loaded);
    puts_(" rejected="); putdec(g_bps_rejected);
    puts_(" savefail="); putdec(g_bps_savefail);      /* a save whose read-back did not match */
    puts_("  store=nand  drafts-sent="); putdec(g_bp_drafts_sent); putc_('\n');
    /* LAST, and in tokens of its own (no `ranges=` / `digest=` / `[i]`): every parser of the lines above reads the
     * live plan, the one the radio hops, exactly as before (#111) */
    if(plan_draft_held()){
        const bandplan_t *d = &g_bp_draft.bp;
        uint32_t on = 0u; for(uint32_t i = 0; i < d->n && i < BP_MAX_RANGES; i++) if(d->r[i].on) on += d->r[i].count;
        puts_("  DRAFT NOT SENT: draft-n="); putdec(d->n); puts_(" draft-N="); putdec(on);
        puts_(d->flags & BP_F_OVERS ? " band=overs" : " band=live");
        puts_(" — this radio hops the plan above until `plan push` (Send to Net) airs the draft; then it switches\n");
        plan_show_ranges(d, 1);
    }
    puts_("  plan show|load|add <base_kHz> <step_Hz> <count>|on <i>|off <i>|del <i>|clear|local|save|push|net [send]\n");
}

static void cmd_plan(int argc, char *argv[])
{
    const char *s = argc > 1 ? argv[1] : "show";
    if(streq(s, "show") || streq(s, "")){ plan_show(); return; }
    /* every plan edit waits for the pairing's answer too (as load/save do): an edit between the handover and
     * the pairing's confirm (pair_decide) would be saved under the handover's version — one version, two plans */
#ifndef BPS_FAULT_EDIT_WHILE_PENDING     /* R-C3 */
    if((streq(s,"add") || streq(s,"on") || streq(s,"off") || streq(s,"del") || streq(s,"clear") || streq(s,"force") ||
        streq(s,"grant")) && (pair_pending() || pwz_active())){
        puts_("plan: REFUSED — a pairing is undecided (it finishes by itself, or `pair cancel`)\n"); return;
    }
#endif
    /* `plan load`: re-read the STORED plan exactly as a boot does (bandplan_load: validated, arms the hopset). A bench
     * run installs RAM-only plans (`hop range`, `hop clear`); its teardown uses this to restore the radio as it was
     * saved instead of whatever the last recipe left in RAM. */
    if(streq(s, "load")){
        /* not while a pairing awaits its answer (as `plan save`): the handover's plan would be replaced by the old
         * stored ranges and the pairing's confirm would then save those under the handover's version */
        if(g_pend.pending){ puts_("plan load: REFUSED — a pairing is undecided (it finishes by itself, or `pair cancel`)\n"); return; }
        uint32_t l = g_bps_loaded, r = g_bps_rejected, kl = g_bps_kept_live;
        if(plan_draft_drop()) puts_("the unsent DRAFT is dropped\n");   /* the radio goes back to what it stored (#111) */
        bandplan_load(argc > 2 && streq(argv[2], "stored") ? 2 : 0);   /* `plan load stored` = the teardown's undo */
        puts_(g_bps_kept_live != kl ? "kept the live plan — it is NEWER than the stored one (the stored record is older)\n" :
              g_bps_loaded != l ? "plan loaded from flash\n" : g_bps_rejected != r ?
              "REFUSED: the stored plan is invalid — RAM plan unchanged\n" :
              "no stored plan (blank/old page) — RAM plan unchanged\n");
        plan_show(); return;
    }

    if(streq(s, "add") && argc > 4){
        bp_range_t r;
        uint32_t b = parse_dec(argv[2],0), st = parse_dec(argv[3],0), n = parse_dec(argv[4],0);
        if(n > 0xFFFFu){ puts_("REFUSED: "); puts_(bp_why(BP_E_COUNT)); putc_('\n'); return; }
        r.base_kHz = b; r.step_Hz = st; r.count = (uint16_t)n; r.on = 1u; r._pad = 0u;
        int e = plan_edit(PLAN_ED_ADD, 0u, &r);   /* the one edit (the menu's Hop Plan page calls it too) */
        if(e != BP_OK){ puts_("REFUSED: "); puts_(bp_why(e)); putc_('\n'); return; }
        puts_("added as slot "); putdec(plan_shown()->n - 1u); putc_('\n'); plan_show(); return;
    }
    if((streq(s,"on") || streq(s,"off") || streq(s,"del")) && argc > 2){
        uint32_t i = parse_dec(argv[2],MP_DEC_BAD);   /* a bad token is no slot, not slot 0 */
        if(i == MP_DEC_BAD || i >= plan_shown()->n){ puts_("no such slot (decimal slot number)\n"); return; }
        (void)plan_edit(streq(s,"del") ? PLAN_ED_DEL : streq(s,"on") ? PLAN_ED_ON : PLAN_ED_OFF, i, 0);   /* the one edit */
        plan_show(); return;
    }
    if(streq(s,"clear")){
        /* the one edit too: on a master in a net it clears the draft, and the radio hops on (#111) */
        (void)plan_edit(PLAN_ED_CLEAR, 0u, 0);
        if(!plan_draft_held()){ puts_("plan cleared (hop back to LIST mode)\n"); return; }
        puts_("plan cleared in the DRAFT — this radio hops on until `plan push`\n"); plan_show(); return;
    }
    /* `plan local` — the bench's: this radio hops the held draft now, unsaved and unsent (plan_draft_local); the net is
     * not told. Not while a pairing is undecided (its confirm saves the plan the handover installed). */
    if(streq(s,"local")){
        if(pair_pending() || pwz_active()){ puts_("plan local: REFUSED — a pairing is undecided\n"); return; }
        puts_(plan_draft_local() ? "the DRAFT is live on THIS radio only — unsaved, unsent; `plan load stored` undoes it\n"
                                 : "no draft held — the plan shown is already the live one\n");
        plan_show(); return;
    }
    /* ---- mastership: the console surface (the menu's Take Master is bp_force_master; the over-the-air grant is
     * bandplan_wire's). It also lets the bench exercise the FSM directly. */
    /* `plan net` — the net's member registry (net_reg.inc.c): who holds which index, the next one, whether this radio may
     * invite; `plan net send` sends it to the net now (KEYS THE PA, from bpw_service) */
    if(streq(s, "net")){
        if(argc > 2 && streq(argv[2], "send")){ nreg_bcast_soon(0u, 1u, 0u); puts_("net: the registry goes to the net on the next quiet pass (KEYS THE PA)\n"); }
        nreg_show(); return;
    }
    if(streq(s, "master")){
        puts_("id="); putdec(g_ms.self_id);
        puts_("  term="); putdec(g_ms.term);
        puts_(g_ms.is_master ? "  MASTER\n" : "  slave\n");
        puts_("  plan force   — SEIZE mastership without the current master's consent\n"
              "  plan grant <id> — hand mastership to <id> (master only)\n");
        return;
    }
    if(streq(s, "force")){
        /* Note: the escape hatch for an unavailable master, and deliberately not a timeout: the protocol
         * cannot tell "master off" from "master out of range", so an automatic version would depose a
         * healthy master that is merely distant. It bumps the term, so a returning old master steps
         * down by itself. Physical access already allows `cfg wipe`, so this grants nothing new. */
        /* The same seizure as the menu's Take Master (R-U1): bp_force_master resets seq to 0 with the new term —
         * ms_force alone would keep the old seq, the inverted anti-rollback that function's comment describes. */
        if(!bp_force_master()){ puts_("REFUSED (term saturated)\n"); return; }
        puts_("FORCED: this radio is now MASTER at term "); putdec(g_ms.term);
        puts_("\n  Note: if the old master is alive it will step down when it hears this term.\n"
              "  `plan save` to persist, and check the digest matches on every radio.\n");
        return;
    }
    if(streq(s, "grant") && argc > 2){
        uint32_t to = parse_dec(argv[2],MP_DEC_BAD);
        /* a bad token must not grant (and transmit CFG_GRANT) to id 0 */
        /* The same id space as mastership: each radio's ms self_id is the low 16 bits of its 24-bit DMR ID
         * (ms_init((uint16_t)rid_dmr_id()) above; the advert/grant wire carries 16). Take the DMR ID and map it the way
         * that radio maps itself, so a radio with an ordinary 24-bit DMR ID can be granted; 0 and 0xFFFF (the "no master
         * known" sentinel) are refused. Note: two radios whose IDs share the low 16 bits are one mastership identity —
         * a limit of the 16-bit wire. */
        if(to == MP_DEC_BAD || to > 0x00FFFFFFu || (uint16_t)to == 0u || (uint16_t)to == 0xFFFFu){
            puts_("plan grant: bad id (its DMR ID, decimal; low 16 bits must not be 0 or 65535) — nothing sent\n"); return; }
        /* not to itself: nobody answers it, ms_tick reclaims at term+2 — a 30 s handover to nowhere */
        if((uint16_t)to == g_ms.self_id){ puts_("plan grant: REFUSED — that is this radio's own ID — nothing sent\n"); return; }
        if(ms_grant(&g_ms, (uint16_t)to, k_ticks) != MS_NOTHING){
            puts_("REFUSED (not master, or term saturated)\n"); return;
        }
        /* Note: this radio stays master. The grant is a promise, not a resignation — demotion happens when the
         * successor is heard asserting the new term (ms_on_advert). bpw_grant_arm() queues a CFG_GRANT{to, term+1}
         * which bpw_service transmits (like the pairing handover). The successor's ms_on_grant adopts term+1 and
         * asserts it; if it never does, bpw_service's ms_tick reclaims at term+2 — so there is never a moment with no
         * master. `plan` shows grant tx/rx + reclaim counts. */
        bpw_grant_arm((uint16_t)to);
        puts_("granted to "); putdec(to); puts_(" — sending CFG_GRANT; still MASTER until it asserts term ");
        putdec((uint32_t)ms_term_seen(&g_ms) + 1u); puts_(" (or we reclaim at ");   /* the terms actually used: seen+1 / seen+2 */
        putdec((uint32_t)ms_term_seen(&g_ms) + 2u); puts_(")\n");
        return;
    }
    /* ---- sharing the plan over the paired link. Note: user-triggered, not automatic, and that is a deliberate
     * decision. A control burst is a transmission: making the radio advertise on a timer would have it key unprompted,
     * which is a charter question (encrypted/FH emissions are dummy-load actions) and not something to change as a side
     * effect of config sync. */
    if(streq(s, "advert")){
        if(!bpw_advert()){ puts_("advert FAILED (no seed, or the burst path refused)\n"); return; }
        puts_("advert sent: v"); putdec(g_bp_term); puts_("."); putdec(g_bp_seq);
        puts_(" + digest. A peer with an OLDER plan will push us theirs; an older peer gets ours.\n");
        return;
    }
    if(streq(s, "push")){
        /* The Hop Plan page's Send to Net, not a second sender (R-U1). A peer takes chunks only for the version an advert
         * announced, so chunks sent alone were authenticated and dropped by every peer (bench, 2026-12-03: 5 whole chunks
         * heard by two members, none applied). bpw_service sends the advert, then the chunks, inside the keying bracket. */
        if(!bpw_net_request()){ puts_("push REFUSED: no seed (pair first)\n"); return; }
        puts_("plan send requested: the advert, then the chunks, to the net (as Send to Net). The screen says PLAN SENT\n"
              "  or PLAN: SEND FAILED; `plan` counts adv tx and chunk tx. A peer applies it only if the version is NEWER\n"
              "  than its own and the digest verifies — a stale or tampered plan is refused, not merged.\n");
        return;
    }
    if(streq(s, "save")){
        if(g_pend.pending){ puts_("plan NOT saved: a pairing is undecided (it finishes by itself, or `pair cancel`)\n"); return; }
        /* not mid-call: saves stay off the call path */
        if(rid_busy()){ puts_("plan NOT saved: a call is up; try after the call\n"); return; }   /* a NAND program (IRQs on) */
        /* a held draft is saved by its Send to Net, under the version it is sent with (#111); a save of the live plan now
         * would bump that version and leave the draft an edit of a plan the net no longer has */
        if(plan_draft_held()){ puts_("plan NOT saved: the edits are a DRAFT for the net — `plan push` sends AND saves them\n"); return; }
        /* the bump, the save and its undo are plan_save_bumped() (above): the menu's Hop Plan page saves through it too */
        const uint32_t sf0 = g_bps_savefail;   /* a refusal vs a failed write (the previous plan stays stored) */
        const int sv = plan_save_bumped();
        if(sv == PLAN_SAVE_SAT){ puts_("REFUSED: version saturated\n"); return; }
        if(sv != PLAN_SAVE_OK){
            /* A failed write is not a refusal: on the NAND store a write that did not read back leaves the previous entry
             * the newest valid one, so the old plan stays. */
#ifndef BPS_FAULT_SAVEFAIL_AS_REFUSAL     /* R-C3 */
            if(g_bps_savefail != sf0){ puts_("plan SAVE FAILED — the NAND store did not take it (E-0403): the PREVIOUS stored plan "
                                             "stays; `plan save` again (see `nv`)\n"); return; }
#endif
            uint32_t w = 0; int e = bp_check(&w);
            puts_("REFUSED, nothing written: slot "); putdec(w); puts_(" "); puts_(bp_why(e)); putc_('\n');
            return;
        }
        puts_("plan saved (nand), v"); putdec(g_bp_term); puts_(".");
        putdec(g_bp_seq); puts_(" — share it with `plan show`'s digest\n");
        return;
    }
    plan_show();
}

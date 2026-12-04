/* ===================== v3lease_store.inc.c — the v3 over counter, persisted =====================
 * Why this exists. The v3 codec keys every superframe from K_sf = HKDF(seed, slot, IV_sf) with
 * IV_0 = role(bit31) | over(bits30:12). A RAM `over` counter would restart at 0 on every boot, so the first over
 * after a power cycle would use exactly the keystream of the previous boot's first over (slot is 0 on the front
 * panel) — a two-time pad. The role bit (which keeps the two radios' IV halves apart) is persisted for the same
 * reason: in RAM it would reset to 0 on both radios.
 *
 * What it is. The firmware half of crypto-core/iv_lease.c: that module owns the log format, the lease
 * policy and the power-loss argument (test_iv_lease proves no over index is ever handed out twice across
 * 3000 reboots and a power loss at every word write). This file only binds its three storage calls to
 * internal flash, through the RAM-resident FMC primitives (mcuflash.inc.c), IRQs off per operation.
 *
 * Cost. One 2-word program (~tens of us) every AESFH_OVERCTR_LEASE (16) overs; one 2 KB page erase
 * (~30 ms, IRQs off) every ~4080 overs, when the active page fills and the log moves to the other page.
 * At most 15 over indices are skipped per reboot, of 2^19.
 *
 * Warning: `cfg wipe` deliberately does not touch these pages. The bench re-provisions the same root seed after a
 * wipe; a counter reset there would re-open exactly the reuse this file closes. The counter is one
 * monotonic sequence for the life of the flash, across seeds and roles.
 *
 * Addresses: two 2 KB bank0 pages directly above bandplan_store (0x0807A800) — inside the linker's
 * reserved config window (_cfg_pages_used, raised to 16K for them) and proven non-overlapping by
 * check_flash_map.py, which discovers these #defines on its own. */

#define V3L_A_ADDR 0x0807B000u
#define V3L_B_ADDR 0x0807B800u
#define V3L_WORDS  512u                      /* 2 KB page / 4 */

static const uint32_t *v3l_page(void *ctx, int pg){
    (void)ctx; return (const uint32_t*)(pg ? V3L_B_ADDR : V3L_A_ADDR);
}
static int v3l_erase(void *ctx, int pg){
    (void)ctx;
    uint32_t a = pg ? V3L_B_ADDR : V3L_A_ADDR;
    { uint32_t ipm = mon_irq_save();   /* PRIMASK saved and put back, not forced on */
    ramfunc_flash_erase1(a);
      mon_irq_restore(ipm); }
    const uint32_t *p = (const uint32_t*)a;  /* verify: an erase that did not happen must not pass */
    for(uint32_t i = 0; i < V3L_WORDS; i++) if(p[i] != 0xFFFFFFFFu) return 0;
    return 1;
}
static int v3l_program(void *ctx, int pg, uint32_t word, const uint32_t *v, int n){
    (void)ctx;
    uint32_t a = (pg ? V3L_B_ADDR : V3L_A_ADDR) + word * 4u;
    if(word + (uint32_t)n > V3L_WORDS) return 0;
    { uint32_t ipm = mon_irq_save();   /* PRIMASK saved and put back, not forced on */
    ramfunc_flash_program(a, v, n);
      mon_irq_restore(ipm); }
    for(int i = 0; i < n; i++) if(((const uint32_t*)a)[i] != v[i]) return 0;
    return 1;
}
static const aesfh_lease_io g_v3l_io = { v3l_page, v3l_erase, v3l_program, 0, V3L_WORDS };

static aesfh_overctr g_v3ctr;                /* runtime counter + persisted role (not a knob) */
static uint32_t g_v3l_fail = 0;              /* takes/role writes whose lease did NOT verify */

/* Boot: resume above every over a previous boot may have used, and restore the role. Flash READ only —
 * no device, no wait (R-B8). */
/* This radio's control-plane index = its net identity's member index (net_ident.inc.c nid_my_idx), which in a net of
 * two is its v3 role; while the live role is not the identity's (a test key, an unconfirmed pairing), the role. With one
 * fixed index every radio would send as the same sender: one
 * shared replay slot per type, identical pseudonyms, the same CTR block for the same type in the same half-second
 * (keystream reuse in the encrypted control types), and a selective call from the peer refused as its own loopback
 * (call_fsm). The role is already unique per pair (initiator 0 / joiner 1), assigned by pairing and stored with the key,
 * so the index follows it everywhere the role is set. `call me` still overrides it in RAM for bench tests.
 * The call FSM re-inits (and hangs up a live call) only when the index moves: a role re-put with the same bit
 * (`hop seed`, `dmr2 role <same>`) must not end a call with a false "identity changed".
 * Under the call FSM's lock: a role write on the console between a t_service re-init's call_fsm_init (old idx) and its
 * g_call_ready = 1 would have its clear overwritten, and the FSM would keep the stale index. */
static uint16_t nid_my_idx(uint16_t role);   /* net_ident.inc.c (later): the net identity's index, while it is the role */
static void v3lease_idx_sync(void){ k_mutex_lock(&g_call_mx); uint16_t n = nid_my_idx((uint16_t)(g_v3ctr.role & 1u)); if(n != g_my_idx){ g_my_idx = n; g_call_ready = 0; } k_mutex_unlock(&g_call_mx); }
static void v3lease_load(void){
    aesfh_overctr_boot(&g_v3ctr, &g_v3l_io);
    v3lease_idx_sync();
}

/* The next over index for IV_0. A lease that did not persist is a FAULT, never silent: this over is still
 * unique within the boot, but uniqueness across the NEXT reboot is no longer guaranteed. */
static uint32_t v3lease_take(void){
    uint32_t o;
    if(!aesfh_overctr_take(&g_v3ctr, &g_v3l_io, &o)){
        g_v3l_fail++;
        fault_note(E_IV_LEASE, (uint8_t)(o >> 16), (uint8_t)(o >> 8), (uint8_t)o);
    }
    return o;
}
static uint8_t v3lease_role(void){ return (uint8_t)(g_v3ctr.role & 1u); }
/* Was the role assigned (pairing or `dmr2 role`), or is it the 0 an empty log defaults to? Two radios that both
 * default to 0 draw the same IV_0 sequence — keystream shared between them. */
static int v3lease_assigned(void){ return (g_v3ctr.role & AESFH_ROLE_SET) != 0; }
/* The pre-key check for an encrypted v3 over (dmr_over, before the PA): 0 = safe to key; 1 = the role
 * was never assigned; 2 = no lease could be persisted (the key-down's draw would not be reboot-unique).
 * On 0 the lease is reserved, so the draw inside voice_keyup_fresh needs no flash write and cannot fail.
 * Two indices: the slot-parity rule in v3_next_iv0 (v3slot.h) can take a second one for the same over (the first wasted
 * when its LSB is not this key's slot LSB). With one reserved, that second take could need a flash commit inside the
 * key — and a failed commit would key anyway on an index above the persisted mark (a reboot in the same 30 s slot would
 * draw it again: same seed, slot and IV_0). Two reserved, neither draw can write or fail; gated (check_nonce_freshness
 * rule 5). */
#define V3LEASE_PER_OVER 2u
static int v3lease_ready(void){
    if(!v3lease_assigned()) return 1;
    if(!aesfh_overctr_reserve_n(&g_v3ctr, &g_v3l_io, V3LEASE_PER_OVER)){
        g_v3l_fail++;
        fault_note(E_IV_LEASE, 0xFE, (uint8_t)(g_v3ctr.over >> 8), (uint8_t)g_v3ctr.over);
        return 2;
    }
    return 0;
}
/* A failed role write un-assigns the role in RAM — at the primitive, so every caller is covered (boot reconcile,
 * pairing assign + undo, `pair fin`, `dmr2 role`, `hop seed`). aesfh_overctr_put_role changes c->role only on
 * success, so a failed write would leave the previous role "assigned" beside a key it was never assigned with — possibly
 * the peer's own role: both radios would then draw the same IV_0 half and send as the same idx, a two-time pad that the
 * pre-key check passes. Un-assigned, encrypted TX and encrypted control are refused until a role is set again. */
static void v3lease_unassign_ram(void);
static int v3lease_set_role(uint8_t role){
    if(aesfh_overctr_set_role(&g_v3ctr, &g_v3l_io, role)){ v3lease_idx_sync(); return 1; }
    g_v3l_fail++;
    fault_note(E_IV_LEASE, 0xFF, role, 0);
    v3lease_unassign_ram();               /* un-assign on failure (above) */
    return 0;
}
/* A role un-assign whose flash write failed still takes the role out of use for this boot: a RAM role left "assigned"
 * would let encrypted TX on the hand-set seed pass the pre-key check — a two-time pad. The stored record is untouched
 * (the hand-set seed is RAM-only too: a reboot brings back the stored seed with its role). */
static void v3lease_unassign_ram(void){ g_v3ctr.role = (uint8_t)(g_v3ctr.role & ~AESFH_ROLE_SET); }
/* the role exactly as stored (bit0 role, bit1 assigned) — what an undone pairing must give back with its key */
static uint8_t v3lease_role_raw(void){ return g_v3ctr.role; }
static int v3lease_put_role(uint8_t raw){
    if(aesfh_overctr_put_role(&g_v3ctr, &g_v3l_io, raw)){ v3lease_idx_sync(); return 1; }
    g_v3l_fail++;
    fault_note(E_IV_LEASE, 0xFF, raw, 0);
    v3lease_unassign_ram();               /* (see v3lease_set_role) */
    return 0;
}
static void v3lease_show(void){
    puts_(" over="); putdec(g_v3ctr.over); puts_(" lease-hi="); putdec(g_v3ctr.hi);
    puts_(" lease-fail="); putdec(g_v3l_fail);
}

/* planmenuhost — the menu's Hop Plan page (plan_menu.inc.c), host-proven against the real plan edits.
 *
 * Built from the real menu engine (menu.inc.c — its MENU_PLAN_DEAD reaches plan_menu_dead, as main.c wires it), the real
 * plan (bandplan.inc.c), the real one edit + one save (plan_edit.inc.c: what `plan add|on|off|del|save` call too) and the
 * page itself. Stubbed: the NAND save, the over-the-air push, the clock, "a call is up", "a pairing is undecided".
 *
 * What it proves: only the plan master edits (a slave's rows read MASTER ONLY and an edit changes nothing); a refused edit
 * is said and the rows go back to the plan; the rows show the selected range and follow add / delete; a lone master's run
 * of edits is saved once, after it has been quiet 2 s, never under a call, retried while the store is busy; and the page
 * never writes the menu through menu_set (that would queue its own resync back into itself, for ever).
 * #111: a master in a net (a seed) edits a DRAFT — the radio hops on, nothing is saved, the Send to Net row reads "Not
 * sent"; Send to Net requests the send without saving; the airing's install (plan_draft_issue/_install, what bpw_service
 * calls) switches, re-lands and saves under the issued version; a draft whose plan was replaced, or whose channel is left,
 * is dropped and said.
 * Mutant-proven (Makefile): PLANM_FAULT_SLAVE_EDITS, PLANM_FAULT_EDIT_UNSAVED, PLANM_FAULT_RESYNC_QUEUES,
 * PLANM_FAULT_LEAVE_NO_SAVE, PLANE_FAULT_NO_DRAFT, PLANE_FAULT_DRAFT_OUTLIVES_PLAN, PLANM_FAULT_LEAVE_KEEPS_DRAFT,
 * PLANM_FAULT_STALE_SILENT. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static int fails;
#define CK(c, ...) do{ if(!(c)){ fails++; printf("  FAIL %s:%d ", __func__, __LINE__); \
                                 printf(__VA_ARGS__); printf("\n"); } }while(0)

/* ── the menu engine (ids, tree, dead rows) ─────────────────────────────────────────────────────────────────────── */
static const char *plan_menu_dead(uint8_t id);
#define MENU_PLAN_DEAD(id) plan_menu_dead(id)
#include "menu.inc.c"
static uint32_t g_val[SET__COUNT];
static unsigned g_menu_set_n;
static uint32_t menu_get(uint8_t id) { return id < SET__COUNT ? g_val[id] : 0u; }
static int  menu_set(uint8_t id, uint32_t v) { g_menu_set_n++; if (id < SET__COUNT) g_val[id] = v; return 1; }
static int  menu_action(uint8_t id) { (void)id; return 1; }
static int  menu_mode_now(void) { return MR_DMR; }
static void menu_get_text(uint8_t id, char *out, unsigned max) { (void)id; if (max) out[0] = 0; }
static int  menu_set_text(uint8_t id, const char *s) { (void)id; (void)s; return 1; }

/* ── the plan (real) ────────────────────────────────────────────────────────────────────────────────────────────── */
#include "variant.h"
static radio_variant_t g_test_var = { 0u, 1u, 0u, 0u, 0u, 1u };
#define BP_VARIANT() (&g_test_var)
#define BP_CAL_OK(k) (1)
#include "bandplan.inc.c"

/* ── plan_edit.inc.c's world: the hop counter, the pairing, the store ───────────────────────────────────────────── */
static int      g_hop_mode;
static uint32_t g_hop_ctr;
static uint32_t g_fh_last_ctr;   /* the service's landing guard (mode_dmr.inc.c): an edit must invalidate it */
static struct { int pending; } g_pend;
static int  g_rid_busy; static int rid_busy(void) { return g_rid_busy; }
#define MS_TERM_MAX 0xFFFFu
static struct { uint16_t term; } g_ms;
static uint16_t g_bp_seq, g_bp_term;   /* the channel's plan version (bandplan_chan.inc.c); g_ms.term is mastership's */
static uint32_t g_bps_savefail;
static unsigned g_saves; static int g_save_ok = 1;
static bandplan_t g_stored;                                   /* what the last save wrote */
static int bandplan_save(void) { g_saves++; if (!g_save_ok) { g_bps_savefail++; return 0; } g_stored = g_bp; return 1; }
/* #111: who drafts — the plan master (mastership.inc.c), with a net to send to (a seed: ctl_msg.inc.c), on a channel */
static int g_master = 1; static int bp_is_master(void) { return g_master; }
static int g_seed = 0;   /* 0 = a lone master (edits land live); bpw_net_request refuses with no seed too */
static int ctlm_seed_present(void) { return g_seed; }
static int16_t g_bpc_slot = 3;   /* the channel whose plan g_bp is (bandplan_chan.inc.c) */
/* #179: the hop set changes under g_bus (re-entrant on the radio): a depth and a count of takes here, so a test can see
 * the span was taken — and closed (depth back to 0) — around a hop-set change */
typedef struct { int n; unsigned takes; } k_mutex;
static k_mutex g_bus;
static void k_mutex_lock(k_mutex *m)   { m->n++; m->takes++; }
static void k_mutex_unlock(k_mutex *m) { m->n--; }
#include "plan_edit.inc.c"

/* ── plan_menu.inc.c's world ────────────────────────────────────────────────────────────────────────────────────── */
static uint32_t g_now;   static int g_busy, g_refused;
#define PLAN_MENU_NOW_MS()      (g_now)
#define PLAN_MENU_BUSY()        (g_busy)
#define PLAN_MENU_REFUSED()     (g_refused)
#ifndef PLANM_FAULT_RESYNC_QUEUES   /* R-C3: the page resyncing through menu_set (the queue) -> t_no_loop FAILS */
#define PLAN_MENU_SHADOW(id, v) (g_val[(id)] = (v))
#else
#define PLAN_MENU_SHADOW(id, v) ((void)menu_set((id), (v)))
#endif
/* the page requests the send (bpw_service keys it, in the bracket); a page that keyed the push itself (bpw_push_of in
 * the firmware) would run from settings_drain without the bus — this fake keyer counts it so t_push can refuse it */
static unsigned g_pushes; static unsigned g_net_req; static uint16_t g_req_seq;
static __attribute__((unused)) int page_keys_push(void) { g_pushes++; return 1; }
/* bpw_net_request refuses with no seed (it would key unannounced at the next pairing) */
static int bpw_net_request(void) { if (!g_seed) return 0; g_net_req++; g_req_seq = g_bp_seq; return 1; }
#ifdef PLANM_FAULT_PUSH_DIRECT      /* R-C3: the page keys the push itself -> t_push FAILS */
#define PLAN_MENU_NET_SEND() page_keys_push()
#endif
enum { UI_INFO = 0, UI_WARN, UI_ERR };   /* ui.inc.c's levels */
static char g_note[48]; static unsigned g_notes;
static void ui_notify(uint8_t lvl, const char *s) { (void)lvl; g_notes++; strncpy(g_note, s, sizeof g_note - 1); }
static uint32_t g_chan_khz, g_cur_khz = 145500u;
/* the Band Change row: the band rule's modes (fhband.h, pure); "two bands" is the plan's own (bp_bands_on, real) */
#include "fhband.h"
#include "plan_menu.inc.c"

static const bp_range_t R433 = { 433000u, 12500u, 80u, 1u, 0u };
static const bp_range_t R440 = { 440000u, 25000u, 40u, 1u, 0u };
static const bp_range_t R145 = { 145000u, 12500u, 20u, 1u, 0u };
static void reset(unsigned n)
{
    memset(&g_bp, 0, sizeof g_bp); memset(g_val, 0, sizeof g_val); memset(&g_stored, 0, sizeof g_stored);
    const bp_range_t *r[3] = { &R433, &R440, &R145 };
    for (unsigned k = 0; k < n; k++) (void)bp_ed_add(&g_bp, r[k]);
    g_pm_sel = 0; g_pm_dirty = 0; g_pm_dirty_ms = 0;
    g_hop_mode = 0; g_hop_ctr = 1234u; g_fh_last_ctr = 7u; g_pend.pending = 0; g_rid_busy = 0; g_ms.term = 3u; g_bp_term = 3u; g_bp_seq = 10u;
    g_bps_savefail = 0; g_saves = 0; g_save_ok = 1; g_now = 1000u; g_busy = g_refused = 0;
    g_master = 1; g_pushes = 0; g_net_req = 0; g_req_seq = 0; g_seed = 0; g_notes = 0; g_note[0] = 0; g_chan_khz = 0u; g_cur_khz = 145500u;
    g_menu_set_n = 0; memset(&g_bp_draft, 0, sizeof g_bp_draft); g_bp_drafts_sent = 0u; g_bpc_slot = 3;
}
static int noted(const char *s) { return g_notes && !strcmp(g_note, s); }

/* only the master edits; a slave's rows are dead and its edits change nothing */
static void t_slave(void)
{
    reset(1); g_master = 0;
    CK(plan_menu_dead(SET_PLAN_BASE) && !strcmp(plan_menu_dead(SET_PLAN_BASE), "MASTER ONLY"), "★ a slave's Start row is dead: MASTER ONLY");
    CK(plan_menu_dead(ACT_PLAN_ADD) && plan_menu_dead(ACT_PLAN_PUSH), "★ and its Add / Send to Net");
    CK(plan_menu_dead(SET_FH_EN) == 0, "a row that is not the plan's is never dead here");
    g_val[SET_PLAN_BASE] = 434000u;                                     /* what the menu wrote before the apply */
    CK(plan_menu_apply(SET_PLAN_BASE, 434000u) == 0, "★ a slave's edit is refused");
    CK(g_bp.r[0].base_kHz == 433000u && !g_pm_dirty, "★ and changes nothing (base %u)", g_bp.r[0].base_kHz);
    CK(noted("PLAN: MASTER ONLY"), "★ and says why (%s)", g_note);
    CK(g_val[SET_PLAN_BASE] == 433000u, "★ and the row goes back to the plan (%u)", g_val[SET_PLAN_BASE]);
    CK(plan_menu_apply(ACT_PLAN_ADD, 0u) == 0 && g_bp.n == 1u, "★ a slave cannot add a range");
}

/* an undecided pairing refuses an edit (the console's rule), but looking is allowed */
static void t_pairing(void)
{
    reset(2); g_refused = 1;
    CK(plan_menu_apply(SET_PLAN_COUNT, 50u) == 0 && g_bp.r[0].count == 80u, "★ no edit while a pairing is undecided");
    CK(noted("PLAN: PAIRING UNDECIDED"), "★ and it says so (%s)", g_note);
    CK(plan_menu_apply(SET_PLAN_SEL, 2u) == 1 && g_pm_sel == 1u, "★ selecting a range is still allowed");
}

/* no ranges: only Add is live; Add makes a 1-channel range on the channel in use, selects it, arms the hopset */
static void t_empty_add(void)
{
    reset(0);
    CK(plan_menu_dead(SET_PLAN_BASE) && !strcmp(plan_menu_dead(SET_PLAN_BASE), "-"), "no ranges: the rows are dead");
    CK(plan_menu_dead(ACT_PLAN_ADD) == 0, "★ but Add is live");
    g_chan_khz = 440125u;
    CK(plan_menu_apply(ACT_PLAN_ADD, 0u) == 1 && g_bp.n == 1u, "★ Add adds a range");
    CK(g_bp.r[0].base_kHz == 440125u && g_bp.r[0].count == 1u && g_bp.r[0].step_Hz == 25000u && g_bp.r[0].on,
       "★ one channel, on the channel in use, in use");
    CK(g_hop_mode == 1 && g_hop_ctr == 0u, "★ the hopset is armed and the counter reset (mode %d ctr %u)", g_hop_mode, g_hop_ctr);
    CK(g_fh_last_ctr == 0xFFFFFFFFu, "★ #38 F5 the edit invalidates the landing — the next tick re-lands on the new set (%u)", g_fh_last_ctr);
    CK(g_val[SET_PLAN_BASE] == 440125u && g_val[SET_PLAN_SEL] == 1u, "the rows show it");
    reset(2); g_chan_khz = 0u; g_cur_khz = 441000u;
    CK(plan_menu_apply(ACT_PLAN_ADD, 0u) == 1 && g_pm_sel == 2u && g_val[SET_PLAN_SEL] == 3u && g_val[SET_PLAN_BASE] == 441000u,
       "★ with no channel, the frequency in use; and the new range is SELECTED (sel %u)", g_pm_sel);
    reset(3); for (unsigned k = 3; k < BP_MAX_RANGES; k++) { bp_range_t r = R440; r.base_kHz += k * 1000u; (void)bp_ed_add(&g_bp, &r); }
    CK(plan_menu_apply(ACT_PLAN_ADD, 0u) == 0 && noted("PLAN: FULL (8 RANGES)"), "a full plan says so (%s)", g_note);
}

/* the rows show the SELECTED range; the selection stops at either end; an edit lands on the range shown */
static void t_select(void)
{
    reset(3);
    CK(plan_menu_apply(SET_PLAN_SEL, 2u) == 1, "select 2");
    CK(g_val[SET_PLAN_BASE] == 440000u && g_val[SET_PLAN_COUNT] == 40u && g_val[SET_PLAN_STEP] == 3u,
       "★ the rows show range 2 (base %u count %u step %u)", g_val[SET_PLAN_BASE], g_val[SET_PLAN_COUNT], g_val[SET_PLAN_STEP]);
    CK(plan_menu_apply(SET_PLAN_SEL, 8u) == 1 && g_pm_sel == 2u && g_val[SET_PLAN_SEL] == 3u, "★ past the end it stops at the last");
    CK(plan_menu_apply(SET_PLAN_COUNT, 30u) == 1 && g_bp.r[2].count == 30u && g_bp.r[0].count == 80u && g_bp.r[1].count == 40u,
       "★ an edit lands on the range shown, and only there");
    uint32_t v = 0;
    CK(plan_menu_read(SET_PLAN_SEL, &v) && v == 3u, "read: the selection, 1-based");
    CK(plan_menu_count() == 3u, "the Range row's \"of N\" is the plan's range count");
}

/* a refused edit is said, changes nothing, and the row goes back */
static void t_refused(void)
{
    reset(1);
    g_val[SET_PLAN_COUNT] = 2000u;
    CK(plan_menu_apply(SET_PLAN_BASE, 479900u) == 0, "★ an end off the band is refused (479.900 MHz + 80 x 12.5 kHz)");
    CK(g_bp.r[0].base_kHz == 433000u && !g_pm_dirty && g_saves == 0u, "★ and nothing changes or is saved");
    CK(noted("PLAN: END OFF THE BAND"), "★ and it says why (%s)", g_note);
    CK(g_val[SET_PLAN_BASE] == 433000u && g_val[SET_PLAN_COUNT] == 80u, "★ and every row goes back to the plan");
    CK(plan_menu_apply(SET_PLAN_BASE, 300000u) == 0 && g_bp.r[0].base_kHz == 433000u && noted("PLAN: START OFF THE BAND"),
       "a start between the bands is refused too (%s)", g_note);
}

/* the Step row: a choice from the list; Other (a step not listed) changes nothing */
static void t_step(void)
{
    reset(1);
    CK(plan_menu_apply(SET_PLAN_STEP, 0u) == 1 && g_bp.r[0].step_Hz == 6250u, "★ step 6.25 kHz");
    CK(plan_menu_apply(SET_PLAN_STEP, PLAN_STEP_OTHER) == 1 && g_bp.r[0].step_Hz == 6250u, "★ Other changes nothing");
    g_bp.r[0].step_Hz = 15000u; uint32_t v = 0;
    CK(plan_menu_read(SET_PLAN_STEP, &v) && v == PLAN_STEP_OTHER, "★ a step not in the list reads as Other (%u)", v);
    CK(!strcmp(OPT_PLSTEP[1], "12.5 kHz") && PLAN_STEP_HZ[1] == 12500u, "the labels name the steps");
}

/* In Use and Delete */
static void t_on_delete(void)
{
    reset(3);
    const unsigned tk0 = g_bus.takes;
    CK(plan_menu_apply(SET_PLAN_ON, 0u) == 1 && g_bp.r[0].on == 0u && g_bp.n == 3u, "★ In Use off keeps the range, unhopped");
    CK(g_bus.n == 0 && g_bus.takes > tk0, "★ #179 a live edit took g_bus and let it go (depth %d, takes +%u)", g_bus.n, g_bus.takes - tk0);
    (void)plan_menu_apply(SET_PLAN_SEL, 3u);
    CK(plan_menu_apply(ACT_PLAN_DEL, 0u) == 1 && g_bp.n == 2u && g_bp.r[1].base_kHz == 440000u, "★ Delete removes the range shown");
    CK(g_val[SET_PLAN_SEL] == 2u && g_val[SET_PLAN_BASE] == 440000u, "★ and the rows move to the range now last");
    (void)plan_menu_apply(ACT_PLAN_DEL, 0u); (void)plan_menu_apply(ACT_PLAN_DEL, 0u);
    CK(g_bp.n == 0u && plan_menu_dead(ACT_PLAN_DEL), "the last range deleted: Delete is dead");
}

/* saved on change: one save, once quiet 2 s; never under a call; a busy store is retried; a failed save is said */
static void t_saved(void)
{
    reset(1);
    (void)plan_menu_apply(SET_PLAN_COUNT, 60u); g_now += 500u; (void)plan_menu_apply(SET_PLAN_COUNT, 70u);
    plan_menu_service(); g_now += 1999u; plan_menu_service();
    CK(g_saves == 0u, "★ not saved while the edits are still coming (saves %u)", g_saves);
    g_now += 1u; plan_menu_service();
    CK(g_saves == 1u && g_stored.r[0].count == 70u, "★ saved once, 2 s after the LAST edit, with the last value");
    CK(g_bp_seq == 11u, "★ one version bump for the run of edits (seq %u)", g_bp_seq);
    plan_menu_service(); g_now += 5000u; plan_menu_service();
    CK(g_saves == 1u, "and nothing more to save");

    reset(1); (void)plan_menu_apply(SET_PLAN_COUNT, 60u); g_now += 3000u; g_busy = 1; plan_menu_service();
    CK(g_saves == 0u, "★ not saved under a call (a NAND program stays off the call path)");
    g_busy = 0; g_pend.pending = 1; plan_menu_service();
    CK(g_saves == 0u && g_pm_dirty, "★ a pairing awaiting its answer holds the save, and it stays owed");
    g_pend.pending = 0; g_rid_busy = 1; plan_menu_service();
    CK(g_saves == 0u && g_pm_dirty, "★ a busy store holds it too");
    g_rid_busy = 0; plan_menu_service();
    CK(g_saves == 1u && !g_pm_dirty, "★ and it is saved once they clear");

    reset(1); (void)plan_menu_apply(SET_PLAN_COUNT, 60u); g_now += 3000u; g_save_ok = 0; plan_menu_service();
    CK(noted("PLAN NOT SAVED") && !g_pm_dirty && g_bp_seq == 10u, "★ a failed save is said, and its bump undone (seq %u)", g_bp_seq);
}

/* Band Change is the plan's: a VHF+UHF plan's master sets it on this page; it is saved with the plan (one debounced save, a
 * version bump — so Send to Net carries it); a one-band plan's row is dead (ONE BAND); a slave's is MASTER ONLY */
static void t_band(void)
{
    reset(1);
    CK(plan_menu_dead(SET_FH_BAND) && !strcmp(plan_menu_dead(SET_FH_BAND), "ONE BAND"), "★ a one-band plan's Band Change is dead: ONE BAND");
    g_val[SET_FH_BAND] = FHB_MODE_OVERS;
    CK(plan_menu_apply(SET_FH_BAND, FHB_MODE_OVERS) == 0 && g_bp.flags == 0u && !g_pm_dirty, "★ ...and refused (flags %u)", g_bp.flags);
    CK(g_val[SET_FH_BAND] == FHB_MODE_LIVE, "★ ...and the row goes back to the plan's Live (%u)", g_val[SET_FH_BAND]);

    reset(3);   /* 433 + 440 UHF, 145 VHF */
    CK(plan_menu_dead(SET_FH_BAND) == 0, "★ a VHF+UHF plan's Band Change is live");
    uint32_t v = 9u; CK(plan_menu_read(SET_FH_BAND, &v) && v == FHB_MODE_LIVE, "it reads the plan: Live (%u)", v);
    CK(plan_menu_apply(SET_FH_BAND, FHB_MODE_OVERS) == 1 && (g_bp.flags & BP_F_OVERS), "★ Per Over sets the PLAN's flag (flags %u)", g_bp.flags);
    CK(g_hop_ctr == 1234u && g_fh_last_ctr == 7u, "★ the hopset's shape is unchanged: no counter reset, no re-land (ctr %u)", g_hop_ctr);
    CK(plan_menu_read(SET_FH_BAND, &v) && v == FHB_MODE_OVERS && g_val[SET_FH_BAND] == FHB_MODE_OVERS, "the row shows Per Over");
    g_now += PLAN_MENU_SAVE_MS; plan_menu_service();
    CK(g_saves == 1u && (g_stored.flags & BP_F_OVERS) && g_bp_seq == 11u,
       "★ saved WITH the plan, one version bump (saves %u seq %u) — so Send to Net carries it", g_saves, g_bp_seq);
    CK(plan_menu_apply(SET_FH_BAND, FHB_MODE_LIVE) == 1 && g_bp.flags == 0u, "★ and back to Live");
    CK(plan_menu_apply(SET_PLAN_COUNT, 50u) == 1 && g_bp.flags == 0u, "a range edit leaves the flag as it is");

    reset(3); g_master = 0;
    CK(plan_menu_dead(SET_FH_BAND) && !strcmp(plan_menu_dead(SET_FH_BAND), "MASTER ONLY"), "★ a slave's Band Change: MASTER ONLY");
    CK(plan_menu_apply(SET_FH_BAND, FHB_MODE_OVERS) == 0 && g_bp.flags == 0u, "★ ...and its edit changes nothing");
}

/* a channel switch: the page's pending edit is saved now into the plan being left (not debounced, not carried onto the next
 * channel's plan by the settled save), a save that cannot run is said, and the page then shows the first range of the plan
 * it has. chan_select's call order is settingsstorehost t_plan_edit_left. Mutant: PLANM_FAULT_LEAVE_NO_SAVE. */
static void t_leave(void)
{
    reset(2);
    (void)plan_menu_apply(SET_PLAN_COUNT, 60u); g_now += 500u;          /* an edit, not yet settled */
    plan_menu_leave();                                                   /* chan_select: the channel is being left */
    CK(g_saves == 1u && g_stored.r[0].count == 60u && g_bp_seq == 11u && !g_pm_dirty,
       "★ the pending edit is saved NOW, into the plan being left (saves %u count %u seq %u)", g_saves, g_stored.r[0].count, g_bp_seq);
    memset(&g_bp, 0, sizeof g_bp); (void)bp_ed_add(&g_bp, &R145); g_bp_seq = 4u;   /* bpc_select: the next channel's plan */
    g_now += 5000u; plan_menu_service();
    CK(g_saves == 1u && g_bp_seq == 4u, "★ nothing is carried onto the next channel's plan (saves %u seq %u)", g_saves, g_bp_seq);
    plan_menu_leave();
    CK(g_saves == 1u, "nothing pending: leaving saves nothing");
    reset(1); (void)plan_menu_apply(SET_PLAN_COUNT, 60u); g_save_ok = 0; plan_menu_leave();
    CK(noted("PLAN NOT SAVED") && !g_pm_dirty && g_bp_seq == 10u, "★ a save that cannot run on leaving is said (seq %u)", g_bp_seq);
    reset(3); g_pm_sel = 2u; plan_menu_entered();
    CK(g_pm_sel == 0u && g_val[SET_PLAN_SEL] == 1u && g_val[SET_PLAN_BASE] == R433.base_kHz && g_val[SET_PLAN_COUNT] == R433.count,
       "★ the page shows the first range of the plan it now has (sel %u base %u)", g_val[SET_PLAN_SEL], g_val[SET_PLAN_BASE]);
}

/* the plan's version is the channel's, mastership's term the radio's: an edit of a channel last versioned under an older
 * term is issued under the radio's (v5.0 beats anything term 3 issued); equal terms bump seq as before; a refused save
 * undoes the term move as well as the bump. */
static void t_edit_term(void)
{
    reset(1); g_ms.term = 5u;                                      /* the master took over (term 5) since this plan's edit (v3.10) */
    (void)plan_menu_apply(SET_PLAN_COUNT, 60u); g_now += 3000u; plan_menu_service();
    CK(g_saves == 1u && g_bp_term == 5u && g_bp_seq == 0u, "★ the edit is issued under the radio's term: v%u.%u (want 5.0)", g_bp_term, g_bp_seq);
    (void)plan_menu_apply(SET_PLAN_COUNT, 61u); g_now += 3000u; plan_menu_service();
    CK(g_saves == 2u && g_bp_term == 5u && g_bp_seq == 1u, "★ ...and the next one bumps seq under it: v%u.%u (want 5.1)", g_bp_term, g_bp_seq);
    reset(1); g_ms.term = 5u; g_save_ok = 0;
    (void)plan_menu_apply(SET_PLAN_COUNT, 60u); g_now += 3000u; plan_menu_service();
    CK(g_bp_term == 3u && g_bp_seq == 10u && g_ms.term == 5u, "★ a refused save undoes the term move too: v%u.%u ms %u", g_bp_term, g_bp_seq, g_ms.term);
}

/* Send to Net: requests the send and never keys; a master in a net sends its DRAFT and nothing is saved before the airing
 * (t_draft); a lone master's unsaved edit is saved first, and one that cannot be saved is not sent; not mid-call */
static void t_push(void)
{
    reset(1); g_seed = 1;
    CK(plan_menu_apply(ACT_PLAN_PUSH, 0u) == 1 && g_net_req == 1u, "★ Send to Net asks the plan service to send (requests %u)", g_net_req);
    CK(g_pushes == 0u, "★ and never keys itself — it runs from settings_drain: no bus, no bracket (%u direct pushes)", g_pushes);
    CK(g_saves == 0u && g_req_seq == 10u, "with no edit, nothing is saved first (saves %u, seq at the request %u)", g_saves, g_req_seq);
    CK(noted("PLAN: SENDING"), "and says so");
    reset(1); (void)plan_menu_apply(SET_PLAN_COUNT, 60u); g_seed = 1;   /* a lone master's edit, then a seed (paired since) */
    CK(plan_menu_apply(ACT_PLAN_PUSH, 0u) == 1 && g_saves == 1u && g_req_seq == 11u && !g_pm_dirty,
       "★ a pending live edit is saved before the request (saves %u, seq at the request %u)", g_saves, g_req_seq);
    reset(1); g_busy = 1;
    CK(plan_menu_apply(ACT_PLAN_PUSH, 0u) == 0 && g_net_req == 0u && noted("PLAN: AFTER THE CALL"), "★ not during a call");
    reset(1); (void)plan_menu_apply(SET_PLAN_COUNT, 60u); g_save_ok = 0;
    CK(plan_menu_apply(ACT_PLAN_PUSH, 0u) == 0 && g_net_req == 0u, "★ an edit that cannot be saved is not sent");
    reset(1); g_seed = 0;
    CK(plan_menu_apply(ACT_PLAN_PUSH, 0u) == 0 && g_net_req == 0u && noted("PLAN: NOT PAIRED"), "★ refused, and said, with no seed");
}

/* #111 — a master in a net edits a DRAFT: the radio keeps hopping the plan its slaves have, nothing is saved, the page
 * shows the draft and Send to Net reads "Not sent"; Send to Net requests the send without saving; the airing's install
 * (what bpw_service calls after a successful airing: plan_draft_issue, then plan_draft_install) switches, re-lands and saves
 * under the version the advert carried. Mutant: PLANE_FAULT_NO_DRAFT (the edit hops at once). */
static void t_draft(void)
{
    reset(2); g_seed = 1;
    CK(plan_menu_apply(SET_PLAN_COUNT, 60u) == 1, "a net master's edit is accepted");
    CK(g_bp.r[0].count == 80u, "★ the LIVE plan is unchanged: the radio hops on with its slaves (count %u)", g_bp.r[0].count);
    CK(plan_shown()->r[0].count == 60u && plan_menu_unsent(), "★ the edit is held as a draft, and Send to Net reads Not sent");
    CK(g_hop_ctr == 1234u && g_fh_last_ctr == 7u, "★ no re-land: the hopset did not change (ctr %u land %u)", g_hop_ctr, g_fh_last_ctr);
    uint32_t v = 0u; CK(plan_menu_read(SET_PLAN_COUNT, &v) && v == 60u, "★ the row shows the draft (%u)", v);
    g_now += 5000u; plan_menu_service();
    CK(g_saves == 0u && !g_pm_dirty && g_bp_seq == 10u, "★ nothing is saved while it waits (saves %u seq %u)", g_saves, g_bp_seq);
    CK(plan_menu_apply(ACT_PLAN_ADD, 0u) == 1 && plan_shown()->n == 3u && g_bp.n == 2u && g_pm_sel == 2u,
       "★ an add grows the draft, not the live plan (draft %u live %u sel %u)", plan_shown()->n, g_bp.n, g_pm_sel);
    CK(plan_menu_count() == 3u, "the Range row counts the draft's ranges (%u)", plan_menu_count());
    CK(plan_menu_apply(ACT_PLAN_PUSH, 0u) == 1 && g_net_req == 1u && g_saves == 0u && g_bp_seq == 10u,
       "★ Send to Net requests the send and saves NOTHING before the airing (req %u saves %u seq %u)", g_net_req, g_saves, g_bp_seq);

    /* bpw_service: the version is asked before the air, the install comes after it */
    uint16_t t = 0u, sq = 0u, ms = 0u;
    g_pend.pending = 1;
    CK(plan_draft_issue(&t, &sq, &ms) == PLAN_SAVE_PENDING, "★ not while a pairing awaits its answer (the send stays due)");
    g_pend.pending = 0;
    CK(plan_draft_issue(&t, &sq, &ms) == PLAN_SAVE_OK && t == 3u && sq == 11u, "★ the draft is issued as v%u.%u (want 3.11)", t, sq);
    CK(g_bp_seq == 10u && plan_menu_unsent(), "asking the version changes nothing");
    const unsigned tk0 = g_bus.takes;
    CK(plan_draft_install(t, sq, ms) == PLAN_SAVE_OK, "the install after the airing succeeds");
    CK(g_bus.n == 0 && g_bus.takes > tk0, "★ #179 the install took g_bus and let it go (depth %d, takes +%u)", g_bus.n, g_bus.takes - tk0);
    CK(g_bp.r[0].count == 60u && g_bp.n == 3u && g_bp_term == 3u && g_bp_seq == 11u,
       "★ the master switches to the draft under the sent version (count %u n %u v%u.%u)", g_bp.r[0].count, g_bp.n, g_bp_term, g_bp_seq);
    CK(g_saves == 1u && g_stored.r[0].count == 60u && g_stored.n == 3u, "★ and stores it (saves %u)", g_saves);
    CK(g_hop_ctr == 0u && g_fh_last_ctr == 0xFFFFFFFFu, "★ and re-lands on the new set (ctr %u land %x)", g_hop_ctr, g_fh_last_ctr);
    CK(!plan_menu_unsent() && plan_shown() == &g_bp && g_bp_drafts_sent == 1u, "★ the draft is gone: Send to Net is plain again");
    CK(plan_draft_install(t, sq, ms) == PLAN_SAVE_INVALID && g_saves == 1u, "★ a second install has nothing to install");

    reset(1); g_seed = 1; (void)plan_menu_apply(SET_PLAN_COUNT, 60u); g_save_ok = 0;
    CK(plan_draft_issue(&t, &sq, &ms) == PLAN_SAVE_OK && plan_draft_install(t, sq, ms) == PLAN_SAVE_FAIL,
       "a save that fails after the airing is reported");
    CK(g_bp.r[0].count == 60u && g_bp_seq == 11u,
       "★ ...but never rolled back: the slaves have it, so the master hops it too (count %u seq %u)", g_bp.r[0].count, g_bp_seq);

    reset(1);   /* a lone master (no seed): no net to send to, so the edit lands live as before */
    CK(plan_menu_apply(SET_PLAN_COUNT, 60u) == 1 && g_bp.r[0].count == 60u && !plan_menu_unsent() && g_pm_dirty,
       "★ a lone master's edit lands live and is saved on settling");
    reset(1); g_seed = 1; g_master = 0;
    CK(plan_menu_apply(SET_PLAN_COUNT, 60u) == 0 && g_bp_draft.on == 0u, "★ a slave holds no draft either");
}

/* a draft whose plan was replaced under it — an adopted plan, mastership lost, another channel — is dropped, said, and the
 * page shows the plan in use again. Mutants: PLANE_FAULT_DRAFT_OUTLIVES_PLAN, PLANM_FAULT_STALE_SILENT. */
static void t_draft_stale(void)
{
    reset(2); g_seed = 1; (void)plan_menu_apply(SET_PLAN_COUNT, 60u);
    g_bp_seq = 12u;                                                     /* a newer plan arrived and was adopted */
    CK(!plan_menu_unsent() && plan_shown() == &g_bp, "★ a draft of a replaced plan is no longer held");
    uint16_t t, sq, ms;
    CK(plan_draft_issue(&t, &sq, &ms) == PLAN_SAVE_INVALID, "★ and cannot be sent");
    g_notes = 0; plan_menu_service();
    CK(noted("PLAN NOT SENT: DROPPED") && g_bp_draft.on == 0u, "★ the page drops it and says so (%s)", g_note);
    CK(g_val[SET_PLAN_COUNT] == 80u, "★ the rows show the plan in use again (%u)", g_val[SET_PLAN_COUNT]);
    g_notes = 0; plan_menu_service();
    CK(g_notes == 0u, "said once");

    reset(2); g_seed = 1; (void)plan_menu_apply(SET_PLAN_COUNT, 60u); g_master = 0;   /* stepped down */
    CK(!plan_menu_unsent(), "★ a radio that is no longer master holds no draft");
    reset(2); g_seed = 1; (void)plan_menu_apply(SET_PLAN_COUNT, 60u); g_bpc_slot = 5;   /* another channel's plan is live */
    CK(!plan_menu_unsent(), "★ a draft is of ITS channel's plan only");
}

/* the channel is left with a draft unsent: it goes with the channel, said; nothing is saved into the plan being left.
 * Mutant: PLANM_FAULT_LEAVE_KEEPS_DRAFT. */
static void t_draft_leave(void)
{
    reset(2); g_seed = 1; (void)plan_menu_apply(SET_PLAN_COUNT, 60u);
    plan_menu_leave();
    CK(noted("PLAN NOT SENT: DROPPED") && g_bp_draft.on == 0u, "★ leaving the channel drops the unsent draft, and says so (%s)", g_note);
    CK(g_saves == 0u && g_bp.r[0].count == 80u && g_bp_seq == 10u, "★ nothing is saved into the plan being left (saves %u)", g_saves);
    CK(!plan_menu_unsent(), "★ and it does not come back with the channel");
}

/* the page never writes the menu through menu_set: that queues an apply which would come back to the page, for ever */
static void t_no_loop(void)
{
    reset(3); g_menu_set_n = 0;
    (void)plan_menu_apply(SET_PLAN_SEL, 2u); (void)plan_menu_apply(SET_PLAN_COUNT, 0u); (void)plan_menu_apply(ACT_PLAN_ADD, 0u);
    (void)plan_menu_apply(ACT_PLAN_DEL, 0u); g_now += 3000u; plan_menu_service();
    CK(g_menu_set_n == 0u, "★ the page wrote the menu through menu_set %u times (each one re-queues an apply)", g_menu_set_n);
}

/* the page's rows exist in the tree, in the order the page assumes (the dead-row test reads the id ranges) */
static void t_tree(void)
{
    CK(SET_PLAN_BASE == SET_PLAN_SEL + 1 && SET_PLAN_STEP == SET_PLAN_SEL + 2 && SET_PLAN_COUNT == SET_PLAN_SEL + 3 &&
       SET_PLAN_ON == SET_PLAN_SEL + 4, "the five row ids are contiguous (plan_menu_dead's range)");
    CK(ACT_PLAN_DEL == ACT_PLAN_ADD + 1 && ACT_PLAN_PUSH == ACT_PLAN_ADD + 2, "the three action ids are contiguous");
    unsigned n = 0;
    for (unsigned i = 0; i < sizeof MI_PLAN / sizeof MI_PLAN[0]; i++) {
        const uint8_t id = MI_PLAN[i].id;
        if (MI_PLAN[i].type != MI_INFO) { n++; CK((id >= SET_PLAN_SEL && id <= SET_PLAN_ON) || (id >= ACT_PLAN_ADD && id <= ACT_PLAN_PUSH) ||
                                                 id == SET_FH_BAND, "row %s belongs to the page", MI_PLAN[i].label); }
    }
    CK(n == 9u, "nine rows that edit — ★ #43 S1b Band Change is the plan's (got %u)", n);
}

/* `plan local` (the console's, for the bench): the held draft goes live HERE — unsaved, unsent, the version unchanged, the
 * hopper re-landed; with no draft it does nothing. Mutant PLANE_FAULT_LOCAL_NO_RELAND. */
static void t_draft_local(void)
{
    reset(2); g_seed = 1;
    CK(plan_draft_local() == 0 && g_bp.r[0].count == 80u, "no draft: `plan local` changes nothing");
    (void)plan_menu_apply(SET_PLAN_COUNT, 60u);
    CK(plan_menu_unsent(), "the edit is a draft");
    const unsigned tk0 = g_bus.takes;
    CK(plan_draft_local() == 1, "`plan local` takes the draft");
    CK(g_bus.n == 0 && g_bus.takes > tk0, "★ #179 `plan local` took g_bus and let it go (depth %d, takes +%u)", g_bus.n, g_bus.takes - tk0);
    CK(g_bp.r[0].count == 60u && !plan_menu_unsent() && plan_shown() == &g_bp, "★ the draft is live on this radio (count %u)", g_bp.r[0].count);
    CK(g_bp_term == 3u && g_bp_seq == 10u && g_saves == 0u && g_net_req == 0u && g_bp_drafts_sent == 0u,
       "★ unsaved, unsent, the version unchanged (v%u.%u saves %u req %u)", g_bp_term, g_bp_seq, g_saves, g_net_req);
    CK(g_hop_ctr == 0u && g_fh_last_ctr == 0xFFFFFFFFu && g_hop_mode == 1, "★ re-landed on the new set (ctr %u land %x)", g_hop_ctr, g_fh_last_ctr);
    reset(2); g_seed = 1; (void)plan_edit(PLAN_ED_CLEAR, 0u, 0); g_hop_mode = 1;
    CK(plan_draft_local() == 1 && g_bp.n == 0u && g_hop_mode == 0, "★ a cleared draft goes live as LIST mode (mode %d)", g_hop_mode);
}

int main(void)
{
    t_tree(); t_slave(); t_pairing(); t_empty_add(); t_select(); t_refused(); t_step(); t_on_delete(); t_saved(); t_edit_term(); t_push(); t_leave(); t_band();
    t_draft(); t_draft_stale(); t_draft_leave(); t_draft_local();
    t_no_loop();
    CK(g_bus.n == 0, "★ #179 every g_bus span closed (depth %d)", g_bus.n);
    if (fails) { printf("planmenuhost: %d FAILED\n", fails); return 1; }
    printf("planmenuhost: all checks passed\n");
    return 0;
}

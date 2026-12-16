/* plan_menu.inc.c — the Hop Plan page: the FH ranges, edited from the radio (Hopping > Hop Plan, menu.inc.c
 * MI_PLAN). The plan's ranges (start, step, channels, in use) can be edited from the console (`plan
 * add|on|off|del|save|push`); this page lets the menu say where to hop, not only turn FH on.
 *
 * One implementation (R-U1): every edit goes through plan_edit() (plan_edit.inc.c: bp_ed_* on the live plan + the
 * hop counter reset) and every save through plan_save_bumped() (the version bump `plan save` makes) — the console's
 * own functions. Send to Net is a request to bpw_service, the keyer `plan push` uses. This file adds only the page:
 * which range the rows show, what each row means, and when the edits are saved. Its entry points run from
 * settings_drain() (no bus, no bracket).
 *
 * The rules the console does not need (the console is the developer's; this is the user's path):
 *   * Only the plan master edits. A slave's edit would fork the net (two plans, one version). Its rows read
 *     MASTER ONLY.
 *   * Not while a pairing is undecided — the console's own refusal, here on the button too.
 *   * Saved on change, like every other menu setting: once the edits have been quiet PLAN_MENU_SAVE_MS, one
 *     plan_save_bumped() (one version bump for a run of edits, not one per keypress). Not under a call (a NAND
 *     write).
 *   * A refused edit is said, and the rows go back to the plan as it is (the range checker names the reason).
 *
 * Note: included after bandplan_store.inc.c (plan_edit, plan_save_bumped, bp_is_master) and bandplan_wire.inc.c
 * (bpw_net_request). */
#define MON_UNIT_PLANMENU 1

#define PLAN_MENU_SAVE_MS 2000u
#ifndef PLAN_MENU_NOW_MS
#define PLAN_MENU_NOW_MS() (g_boot_ms)
#endif
#ifndef PLAN_MENU_BUSY
#define PLAN_MENU_BUSY() (g_tx_active || radio_rx_call_active())
#endif
#ifndef PLAN_MENU_REFUSED
#define PLAN_MENU_REFUSED() (pair_pending() || pwz_active())
#endif

/* the Step row's choices (menu.inc.c OPT_PLSTEP, same order); the last is "Other": a step not in the list (`plan add` takes
 * any 1 kHz .. 1 MHz) — shown as Other, and choosing Other changes nothing */
static const uint32_t PLAN_STEP_HZ[] = { 6250u, 12500u, 20000u, 25000u, 30000u, 40000u, 50000u, 100000u };
#define PLAN_STEP_N   (sizeof PLAN_STEP_HZ / sizeof PLAN_STEP_HZ[0])
#define PLAN_STEP_OTHER PLAN_STEP_N
_Static_assert(PLAN_STEP_N + 1u == sizeof OPT_PLSTEP / sizeof OPT_PLSTEP[0], "one Step option per PLAN_STEP_HZ entry, then Other");

static uint8_t  g_pm_sel;          /* the range the rows show, 0-based */
static uint8_t  g_pm_dirty;        /* edited since the last save */
static uint32_t g_pm_dirty_ms;     /* when the last edit landed */

/* The page shows and edits plan_shown() (plan_edit.inc.c): on a master in a net that is its unsent draft (#111), else
 * the live plan. */
static unsigned pm_sel(void) { const unsigned n = plan_shown()->n; return (g_pm_sel < n) ? g_pm_sel : (n ? n - 1u : 0u); }

/* the reason a refusal gives, in the notice line's 26 columns (bp_why is the console's longer sentence) */
static const char *pm_short(int e)
{
    switch (e) {
    case BP_E_STEP:     return "PLAN: BAD STEP";
    case BP_E_COUNT:    return "PLAN: 1..2000 CHANNELS";
    case BP_E_BAND:     return "PLAN: START OFF THE BAND";
    case BP_E_TOP:      return "PLAN: END OFF THE BAND";
    case BP_E_STRADDLE: return "PLAN: CROSSES VHF/UHF";
    case BP_E_OVERFLOW: return "PLAN: TOO WIDE";
    case BP_E_CAL:      return "PLAN: NOT CALIBRATED";
    case BP_E_FULL:     return "PLAN: FULL (8 RANGES)";
    default:            return "PLAN: NO SUCH RANGE";
    }
}

/* ── what a row shows now (settings_read_one asks; the menu shadow follows) ───────────────────────────────────── */
static int plan_menu_read(uint8_t id, uint32_t *out)
{
    const unsigned i = pm_sel();
    const bandplan_t *p = plan_shown();
    if (id == SET_PLAN_SEL) { *out = i + 1u; return 1; }
    if (id == SET_FH_BAND)  { *out = (p->flags & BP_F_OVERS) ? FHB_MODE_OVERS : FHB_MODE_LIVE; return 1; }
    if (i >= p->n) return 0;                                /* no ranges: the rows are dead (plan_menu_dead) */
    switch (id) {
    case SET_PLAN_BASE:  *out = p->r[i].base_kHz;          return 1;
    case SET_PLAN_COUNT: *out = p->r[i].count;             return 1;
    case SET_PLAN_ON:    *out = p->r[i].on ? 1u : 0u;      return 1;
    case SET_PLAN_STEP: { unsigned k = 0;
        while (k < PLAN_STEP_N && PLAN_STEP_HZ[k] != p->r[i].step_Hz) k++;
        *out = k;                                           return 1; }   /* PLAN_STEP_N = "Other" */
    default: return 0;
    }
}

/* the menu's copy of every row, from the plan as it is now — after a selection, an add, a delete, or a refusal.
 * Note: the shadow, not menu_set(): menu_set queues an apply, which would come straight back here (settings_drain ->
 * settings_apply_one -> plan_menu_apply -> pm_resync -> menu_set ...) — five re-queued edits on every drain pass,
 * for ever. A refused apply restores its own shadow the same way (settings_apply.inc.c SET_FREQ); a menu open
 * re-reads every row through settings_sync_from_radio -> plan_menu_read. */
#ifndef PLAN_MENU_SHADOW
#define PLAN_MENU_SHADOW(id, v) (g_set.val[(id)] = (v))
#endif
/* Send to Net only requests the send: this page runs from settings_drain() (no bus, no bracket), so bpw_service keys
 * it (check_ctl_keyers rule 7). A seam so planmenuhost can inject the defect it guards against, a direct push. */
#ifndef PLAN_MENU_NET_SEND
#define PLAN_MENU_NET_SEND() bpw_net_request()
#endif
static void pm_resync(void)
{
    static const uint8_t ids[] = { SET_PLAN_SEL, SET_PLAN_BASE, SET_PLAN_STEP, SET_PLAN_COUNT, SET_PLAN_ON, SET_FH_BAND };
    for (unsigned k = 0; k < sizeof ids; k++) { uint32_t v; if (plan_menu_read(ids[k], &v)) PLAN_MENU_SHADOW(ids[k], v); }
}

/* Why a row cannot be used right now, or 0 when it can (menu.inc.c MENU_PLAN_DEAD: the row is shown dim with this text in
 * place of its value, and the cursor steps over it — the menu's one mechanism for a control that would do nothing). */
static const char *plan_menu_dead(uint8_t id)
{
    if (!((id >= SET_PLAN_SEL && id <= SET_PLAN_ON) || (id >= ACT_PLAN_ADD && id <= ACT_PLAN_PUSH) || id == SET_FH_BAND)) return 0;   /* not a plan row */
#ifndef PLANM_FAULT_SLAVE_EDITS     /* R-C3: planmenuhost t_slave FAILS */
    if (!bp_is_master()) return "MASTER ONLY";
#endif
#ifndef PLANM_FAULT_BAND_ONE_BAND   /* R-C3: planmenuhost t_band FAILS (a one-band plan offers a setting that does nothing) */
    /* only a VHF+UHF plan has a band to change — asked of the plan's switched-on ranges, the thing this page edits.
     * Not fh_two_bands() (the live hopset's per-band count): that can read "one-band" for a VHF+UHF plan just after a
     * boot and just after a push, which would show a master ONE BAND on a two-band plan. */
    if (id == SET_FH_BAND && bp_bands_on_of(plan_shown()) != BP_BANDS_ALL) return "ONE BAND";
#endif
    if (plan_shown()->n == 0u && id != ACT_PLAN_ADD) return "-";
    return 0;
}

/* ── an edit from the page (settings_apply_one hands every SET_PLAN_* / ACT_PLAN_* here). Returns 1 applied, 0 refused. ── */
static int plan_menu_apply(uint8_t id, uint32_t v)
{
    const unsigned i = pm_sel();
    int e = BP_OK;
    if (id == SET_PLAN_SEL) {                               /* looking is always allowed; past either end it stops there */
        const unsigned n = plan_shown()->n;
        if (!n) { pm_resync(); return 0; }
        g_pm_sel = (uint8_t)((v < 1u ? 1u : v > n ? n : v) - 1u); pm_resync(); return 1;
    }
    if (plan_menu_dead(id) || PLAN_MENU_REFUSED()) {
        ui_notify(UI_WARN, PLAN_MENU_REFUSED() ? "PLAN: PAIRING UNDECIDED" : "PLAN: MASTER ONLY");
        pm_resync(); return 0;
    }
    switch (id) {
    case SET_PLAN_BASE: case SET_PLAN_STEP: case SET_PLAN_COUNT: {
        bp_range_t r = plan_shown()->r[i];
        if (id == SET_PLAN_BASE)  r.base_kHz = v;
        if (id == SET_PLAN_COUNT) r.count = (uint16_t)(v > 0xFFFFu ? 0u : v);
        if (id == SET_PLAN_STEP) { if (v >= PLAN_STEP_N) { pm_resync(); return 1; } r.step_Hz = PLAN_STEP_HZ[v]; }   /* Other: no change */
        e = plan_edit(PLAN_ED_SET, i, &r); break; }
    case SET_PLAN_ON:   e = plan_edit(v ? PLAN_ED_ON : PLAN_ED_OFF, i, 0); break;
    case SET_FH_BAND:   e = plan_edit(PLAN_ED_FLAGS, v == FHB_MODE_OVERS ? BP_F_OVERS : 0u, 0); break;
    case ACT_PLAN_ADD: {
        /* a new 1-channel range on the channel in use, 25 kHz — the user moves it from there */
        bp_range_t r = { g_chan_khz ? g_chan_khz : g_cur_khz, 25000u, 1u, 1u, 0u };
        e = plan_edit(PLAN_ED_ADD, 0, &r);
        if (e == BP_OK) g_pm_sel = (uint8_t)(plan_shown()->n - 1u);
        break; }
    case ACT_PLAN_DEL:  e = plan_edit(PLAN_ED_DEL, i, 0); break;
    case ACT_PLAN_PUSH: {
        if (PLAN_MENU_BUSY()) { ui_notify(UI_WARN, "PLAN: AFTER THE CALL"); return 0; }
        if (g_pm_dirty) { int s = plan_save_bumped(); if (s != PLAN_SAVE_OK) { ui_notify(UI_WARN, "PLAN NOT SAVED"); return 0; }
                          g_pm_dirty = 0u; }   /* the version a peer is sent is the version stored */
        /* Requested, never keyed here: this runs from settings_drain() — no bus, no bracket. A direct push (bpw_push_of) from
         * here can lose the SCT mid-push and deliver the chunks with no advert (dropped by the peer). bpw_service sends
         * advert + chunks in the bracket and says PLAN SENT / SEND FAILED. */
        if (!PLAN_MENU_NET_SEND()) { ui_notify(UI_WARN, "PLAN: NOT PAIRED"); return 0; }
        ui_notify(UI_INFO, "PLAN: SENDING"); return 1; }
    default: return 0;
    }
    if (e != BP_OK) { ui_notify(UI_WARN, pm_short(e)); pm_resync(); return 0; }
    /* an edit of the live plan is saved once the edits settle (plan_menu_service); a draft is saved by its Send to Net,
     * under the version it is sent with (#111) — a save now would bump the version the draft was taken from */
    if (!plan_draft_held()) {
#ifndef PLANM_FAULT_EDIT_UNSAVED    /* R-C3: planmenuhost t_saved FAILS */
        g_pm_dirty = 1u; g_pm_dirty_ms = PLAN_MENU_NOW_MS();
#endif
    }
    pm_resync();
    return 1;
}

/* ── the save, once the edits have settled (settings_drain calls this every pass) ──────────────────────────────────────── */
static void plan_menu_service(void)
{
    /* a draft whose plan was replaced under it — an adopted plan, a new term, mastership or the net gone — is no longer an
     * edit of the plan the net hops (#111): dropped, said, and the rows show the plan in use again */
#ifndef PLANM_FAULT_STALE_SILENT    /* R-C3: planmenuhost t_draft_stale FAILS (the draft vanishes unsaid) */
    if (g_bp_draft.on && !plan_draft_held()) { g_bp_draft.on = 0u; ui_notify(UI_WARN, "PLAN NOT SENT: DROPPED"); pm_resync(); }
#endif
    if (!g_pm_dirty || (uint32_t)(PLAN_MENU_NOW_MS() - g_pm_dirty_ms) < PLAN_MENU_SAVE_MS || PLAN_MENU_BUSY()) return;
    int s = plan_save_bumped();
    if (s == PLAN_SAVE_OK) { g_pm_dirty = 0u; return; }
    if (s == PLAN_SAVE_BUSY || s == PLAN_SAVE_PENDING) return;   /* try again on a later pass */
    g_pm_dirty = 0u; ui_notify(UI_WARN, "PLAN NOT SAVED");
}

/* The channel's plan is being left — chan_select calls this before bpc_select replaces g_bp (and the slot a save
 * writes). Its unsaved page edits are saved now, into its slot. Otherwise g_pm_dirty would survive the switch and the
 * settled save above would write the new channel's untouched plan as "the edit" (seq+1, a spurious version), while
 * the old channel's edits were lost; re-selecting the same channel would lose them too (bpc_select reloads the
 * stored plan). Not debounced (the plan is about to be replaced), and not refused under a call: chan_select refuses
 * a switch mid-call first. A save that cannot run is said, and the edits are dropped with it — they belonged to the
 * channel left (chan_select's own "CHANNEL NOT SAVED" convention). */
static void plan_menu_leave(void)
{
    /* an unsent draft (#111) is an edit of the channel being left: it goes with it, and is said */
#ifndef PLANM_FAULT_LEAVE_KEEPS_DRAFT   /* R-C3: planmenuhost t_draft_leave FAILS (the draft comes back with the channel) */
    if (plan_draft_drop()) ui_notify(UI_WARN, "PLAN NOT SENT: DROPPED");
#endif
    if (!g_pm_dirty) return;
#ifndef PLANM_FAULT_LEAVE_NO_SAVE   /* R-C3: planmenuhost t_leave FAILS */
    const int s = plan_save_bumped();
#else
    const int s = PLAN_SAVE_OK;
#endif
    g_pm_dirty = 0u;
    if (s != PLAN_SAVE_OK) ui_notify(UI_WARN, "PLAN NOT SAVED");
}
/* ...and after bpc_select: the page shows the plan the radio now has — the first range, its rows re-read (an open
 * Hop Plan page would keep the old channel's ranges). Variable writes only (PLAN_MENU_SHADOW), so any chan_select
 * caller may run it. */
static void plan_menu_entered(void) { g_pm_sel = 0u; pm_resync(); }

static unsigned plan_menu_count(void) { return plan_shown()->n; }   /* the Range row's "2 of 3" (menu_render.inc.c) */
/* the Send to Net row's "Not sent" (menu_render.inc.c): edits held for the net (#111). Read by the painter: a read of
 * what the console thread set, no side effect. */
static int plan_menu_unsent(void) { return plan_draft_held(); }

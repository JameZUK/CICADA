/* plan_edit.inc.c — the one edit and the one save of the band plan, and the draft a master in a net edits (#111).
 *
 * Callers: cmd_plan (the console) and plan_menu.inc.c (the menu's Hop Plan page), through plan_edit() and
 * plan_save_bumped() and nothing else (R-U1); bpw_service (bandplan_wire.inc.c) sends a held draft and then installs it
 * (plan_next_version, plan_draft_install). #included by bandplan_store.inc.c (one nested level, like ctl_seq.inc.c in
 * rtc_hop.inc.c); it is a file of its own so planmenuhost can test the Hop Plan page against the real edit and save rather
 * than a copy of them. A save programs NAND, so it is refused while a call is up.
 *
 * Needs, from the TU: g_bp + bp_ed_* + bp_check_of (bandplan.inc.c), g_hop_mode / g_hop_ctr / g_fh_last_ctr
 * (rtc_hop.inc.c), g_pend (pairing), rid_busy(), g_bp_term + g_bp_seq + g_bpc_slot (bandplan_chan.inc.c) + g_ms +
 * MS_TERM_MAX (mastership.inc.c), bp_is_master() + bandplan_save() + g_bps_savefail (bandplan_store.inc.c, declared before
 * the #include), ctlm_seed_present() (ctl_msg.inc.c). */
#define MON_UNIT_PLANEDIT 1

/* ── #111: on a master in a net, an edit is a DRAFT until Send to Net (operator 2026-12-10: "Edit waits for Send") ──
 * The hopper follows g_bp. Edited in place, a master hopped onto its new set at the next tick, and the Send to Net that
 * followed aired there — off the channels its slaves were still on, so none of them heard it and the net split (ctlqual
 * plan on 5ce2583f and d9163e11 alike: the master LIVE on 440.125 MHz, the slave on 440.000, applied 0). So a master
 * with a net (a seed) edits a copy: the radio keeps hopping the net's plan, the Hop Plan page says "Not sent", and Send to
 * Net (bpw_service) airs the copy — on the hop set the slaves are on — under the version its save will carry, and only
 * after that airing installs it here (plan_draft_install). A slave adopts on receipt, as for every push; one that missed
 * it comes back by Invite. A radio with no net (no seed) strands nobody: its edits apply at once, as they always did.
 * The draft is RAM. A reboot, a channel change (plan_menu_leave) or `plan load` drops it, and so does any change to the
 * plan it was taken from (an adopted plan, a new term): it would no longer be an edit of the plan the net hops. */
static struct {
    bandplan_t bp;                 /* the edited copy */
    int16_t    slot;               /* the channel whose plan it was taken from (g_bpc_slot) */
    uint16_t   term, seq;          /* ...and that plan's version then */
    uint8_t    on;
} g_bp_draft;
static uint32_t g_bp_drafts_sent;  /* drafts installed after their airing (`plan`) */

/* 1 = an edit here waits for Send to Net: a master with a net to send it to */
static int plan_drafts(void)
{
#ifndef PLANE_FAULT_NO_DRAFT       /* R-C3: planmenuhost t_draft FAILS (a master in a net hops its edit at once — #111) */
    return bp_is_master() && ctlm_seed_present();
#else
    return 0;
#endif
}
/* the draft still edits the plan in use: still drafting, the same channel, the same version it was taken from */
static int plan_draft_held(void)
{
    return g_bp_draft.on && plan_drafts() && g_bp_draft.slot == g_bpc_slot
#ifndef PLANE_FAULT_DRAFT_OUTLIVES_PLAN   /* R-C3: planmenuhost t_draft_stale FAILS (a draft of a replaced plan is sent) */
           && g_bp_draft.term == g_bp_term && g_bp_draft.seq == g_bp_seq
#endif
           ;
}
/* the plan the editor shows and edits: the draft while one is held, else the live plan */
static const bandplan_t *plan_shown(void) { return plan_draft_held() ? &g_bp_draft.bp : &g_bp; }
/* drop the draft — a channel change, `plan load`. 1 = a held draft was dropped (the caller says so). */
static int plan_draft_drop(void) { const int had = plan_draft_held(); g_bp_draft.on = 0u; return had; }

/* the live hopset changed shape: a stale counter indexes the wrong channel, and the landing guard would hold the old set's
 * channel until the next dwell edge (up to 8 s) */
static void plan_reland(void)
{
    g_hop_ctr = 0;
#ifndef PLANE_FAULT_EDIT_NO_RELAND  /* R-C3: planmenuhost t_on_delete + t_draft FAIL (no re-land after an edit or an install) */
    g_fh_last_ctr = 0xFFFFFFFFu;    /* re-land on the new set at the next service tick */
#endif
}

/* The one edit — the console's `plan add|on|off|del|clear`, `hop band` and the Hop Plan page. bp_ed_* (bandplan.inc.c,
 * host-proven) changes the plan: the draft on a master in a net (above), else the live plan, where a change resets the
 * hop counter and re-lands (plan_reland), an add arms the hopset and a clear goes back to LIST mode. Nothing is saved here:
 * `plan save`, or the page's save-on-change, calls plan_save_bumped(); a draft is saved by its Send to Net. The PLAN_ED_*
 * ops are declared in bandplan.inc.c (`hop band` in rtc_hop.inc.c names one). */
/* the op on one plan (the draft, or the live plan under g_bus): bp_ed_*'s code */
static int plan_ed_apply(bandplan_t *p, int op, unsigned i, const bp_range_t *r)
{
    if(op == PLAN_ED_FLAGS){ p->flags = (uint8_t)(i & BP_F_KNOWN); return BP_OK; }   /* the plan's policy bits (Band Change) */
    return op == PLAN_ED_ADD ? bp_ed_add(p, r) : op == PLAN_ED_SET ? bp_ed_set(p, i, r)
         : op == PLAN_ED_DEL ? bp_ed_del(p, i) : op == PLAN_ED_CLEAR ? bp_ed_clear(p) : bp_ed_on(p, i, op == PLAN_ED_ON);
}
static int plan_edit(int op, unsigned i, const bp_range_t *r)
{
    if(plan_drafts()){
        if(!plan_draft_held()){   /* the first edit since the last send: a copy of the plan the net hops */
            g_bp_draft.bp = g_bp; g_bp_draft.slot = (int16_t)g_bpc_slot;
            g_bp_draft.term = g_bp_term; g_bp_draft.seq = g_bp_seq; g_bp_draft.on = 0u;
        }
        const int e = plan_ed_apply(&g_bp_draft.bp, op, i, r);
        if(e == BP_OK) g_bp_draft.on = 1u;                 /* held: the radio hops on, unchanged, until Send to Net */
        return e;
    }
    /* the live plan is the hop set: it changes under g_bus (#179) — the Hop Plan page edits from the UI's settings drain,
     * off the bus, while the service's dwell tick reads the set */
    k_mutex_lock(&g_bus);
    const int e = plan_ed_apply(&g_bp, op, i, r);
    if(e == BP_OK && op != PLAN_ED_FLAGS){                 /* FLAGS: the hopset keeps its shape — counter and landing stay */
        if(op == PLAN_ED_ADD)   g_hop_mode = 1;
        if(op == PLAN_ED_CLEAR) g_hop_mode = 0;            /* `plan clear` hops back to LIST mode, as it always has */
        plan_reland();
    }
    k_mutex_unlock(&g_bus);
    return e;
}
/* The one save of an edited plan — `plan save` and the page's save-on-change. Refused while a pairing awaits its
 * answer, or while a call is up (a NAND program stays off the call path).
 * Note: every edit bumps seq — otherwise a peer with the same version number and different content would never learn
 * it disagrees, the silent divergence the version exists to stop. The term is mastership's: an edit moves it only to
 * the radio's own newer term (below).
 * Note: a refused save restores the saved words rather than decrementing: `g_bp_version--` is wrong once seq wraps
 * (seq 0xFFFF -> 0 makes the word (term|0), and -- then gives ((term-1)|0xFFFF), demoting the term).
 * Note: the wrap itself matters: seq going 0xFFFF -> 0 would make the version decrease, so a peer's anti-rollback would
 * refuse the newer plan forever. The save carries into the term instead, which keeps "newer is numerically greater"
 * true. */
enum { PLAN_SAVE_OK = 1, PLAN_SAVE_INVALID = 0, PLAN_SAVE_FAIL = -1, PLAN_SAVE_PENDING = -2, PLAN_SAVE_BUSY = -3,
       PLAN_SAVE_SAT = -4 };
/* The version the next save issues, and whether it may run — computed without touching anything, so a draft's Send to
 * Net can air exactly the version it then stores (#111). PLAN_SAVE_OK, or PENDING / BUSY / SAT. */
static int plan_next_version(uint16_t *term, uint16_t *seq, uint16_t *ms)
{
    if(g_pend.pending) return PLAN_SAVE_PENDING;
    if(rid_busy()) return PLAN_SAVE_BUSY;
    /* The edit is issued under the newest term this radio holds. The plan's version is the channel's, and mastership's
     * term the radio's: a channel last versioned under an older term (the master took over since) starts that term at
     * seq 0 — strictly newer than anything the old term issued, so the one master's edit of any channel wins. Equal
     * terms bump seq. */
    const uint16_t t = g_ms.term > g_bp_term ? g_ms.term : g_bp_term;
    *ms = g_ms.term;
#ifndef PLANE_FAULT_EDIT_UNDER_OLD_TERM   /* R-C3: planmenuhost t_edit_term FAILS (the edit stays under the old term) */
    if(t != g_bp_term){ *term = t; *seq = 0u; return PLAN_SAVE_OK; }
#endif
    if(g_bp_seq == 0xFFFFu){
        if(t >= MS_TERM_MAX) return PLAN_SAVE_SAT;
        *term = (uint16_t)(t + 1u); *seq = 0u;
        if(*ms < *term) *ms = *term;                       /* the carry is a term this radio now holds */
        return PLAN_SAVE_OK;
    }
    *term = g_bp_term; *seq = (uint16_t)(g_bp_seq + 1u);
    return PLAN_SAVE_OK;
}
static int plan_save_bumped(void)
{
    uint16_t t, q, m;
    const int v = plan_next_version(&t, &q, &m);
    if(v != PLAN_SAVE_OK) return v;
    const uint16_t was_seq = g_bp_seq, was_term = g_bp_term, was_ms = g_ms.term;
    const uint32_t sf = g_bps_savefail;
    g_bp_term = t; g_bp_seq = q; g_ms.term = m;
    if(bandplan_save()) return PLAN_SAVE_OK;
    g_bp_seq = was_seq; g_bp_term = was_term; g_ms.term = was_ms;   /* the bump is not real if the save was refused */
    return g_bps_savefail != sf ? PLAN_SAVE_FAIL : PLAN_SAVE_INVALID;
}

/* Send to Net, for a held draft: may it go, and under which version? The save's refusals and the whole-plan check, asked
 * BEFORE anything airs — a plan this radio could not then store must not reach the net. PLAN_SAVE_OK and the version
 * (plan_next_version's), or the refusal (INVALID = the draft fails bp_check). */
static int plan_draft_issue(uint16_t *term, uint16_t *seq, uint16_t *ms)
{
    if(!plan_draft_held()) return PLAN_SAVE_INVALID;
    if(bp_check_of(&g_bp_draft.bp, 0) != BP_OK) return PLAN_SAVE_INVALID;
    return plan_next_version(term, seq, ms);
}
/* `plan local` — the console's, for the bench only: THIS radio hops the held draft now, in RAM, unsaved and unsent, under
 * the version it had — what every console edit did before #111. The net is not told: a bench gives every radio the same
 * test plan by hand (`plan clear; plan add …; plan local` on each — txtransport, fhrejoin plan=, dmr2rx pre=), and
 * `plan load stored` or a reboot gives the stored plan back. The Hop Plan page has no way to it: on the operator's path a
 * master leaves the net's plan only through Send to Net. 1 = a held draft went live here; 0 = none was held (the edit
 * already was). */
static int plan_draft_local(void)
{
    if(!plan_draft_held()) return 0;
    k_mutex_lock(&g_bus);             /* the hop set changes under g_bus (#179) */
    g_bp = g_bp_draft.bp; g_bp_draft.on = 0u;
#ifndef PLANE_FAULT_LOCAL_NO_RELAND   /* R-C3: planmenuhost t_draft_local FAILS (the radio keeps the old set's counter) */
    g_hop_mode = g_bp.n ? 1 : 0;      /* as the live edits it replaces: an add arms the hopset, a clear goes to LIST mode */
    plan_reland();
#endif
    k_mutex_unlock(&g_bus);
    return 1;
}
/* ...and after its airing, the master switches to what it sent: the draft becomes the live plan under the version that
 * was aired, the hopper re-lands on it, and it is saved. Never rolled back on a failed save — the net hops it now, and
 * going back would strand the slaves exactly as #111 did; the caller says so and `plan save` retries. */
static int plan_draft_install(uint16_t term, uint16_t seq, uint16_t ms)
{
    if(!plan_draft_held()) return PLAN_SAVE_INVALID;       /* the plan changed under the airing: nothing to install */
    const uint32_t sf = g_bps_savefail;
    /* #179: the install and its re-land are ONE step under g_bus. Send to Net calls this from the console's idle loop
     * (bpw_service), right after bpw_key_end() handed the bus to the service; installed off the bus, the service's dwell
     * tick read N from the old plan and the channel from the new one, and landed on 0 kHz (E-0303 on the master, 2 of 6
     * plan runs, 2026-12-12). The save stays outside: a NAND program must not stall the RX service. */
    k_mutex_lock(&g_bus);
    g_bp = g_bp_draft.bp; g_bp_term = term; g_bp_seq = seq; g_ms.term = ms;
    g_bp_draft.on = 0u; g_bp_drafts_sent++;
    if(g_bp.n) g_hop_mode = 1;
    plan_reland();
    k_mutex_unlock(&g_bus);
    if(bandplan_save()) return PLAN_SAVE_OK;
    return g_bps_savefail != sf ? PLAN_SAVE_FAIL : PLAN_SAVE_INVALID;
}

/* plan_edit.inc.c — the one edit and the one save of the live band plan.
 *
 * Callers: cmd_plan (the console) and plan_menu.inc.c (the menu's Hop Plan page), through plan_edit() and
 * plan_save_bumped() and nothing else (R-U1). #included by bandplan_store.inc.c (one nested level, like ctl_seq.inc.c
 * in rtc_hop.inc.c); it is a file of its own so planmenuhost can test the Hop Plan page against the real edit and save
 * rather than a copy of them. A save programs NAND, so it is refused while a call is up.
 *
 * Needs, from the TU: g_bp + bp_ed_* (bandplan.inc.c), g_hop_mode / g_hop_ctr / g_fh_last_ctr (rtc_hop.inc.c), g_pend
 * (pairing), rid_busy(), g_bp_term + g_bp_seq (bandplan_chan.inc.c) + g_ms + MS_TERM_MAX (mastership.inc.c),
 * bandplan_save() + g_bps_savefail (bandplan_store.inc.c, declared before the #include). */
#define MON_UNIT_PLANEDIT 1

/* The one edit of the live plan — the console's `plan add|on|off|del` and the Hop Plan page. bp_ed_* (bandplan.inc.c,
 * host-proven) changes the plan; a change resets the hop counter (the hopset changed shape: a stale counter indexes the
 * wrong channel) and an add arms the hopset. Nothing is saved here: `plan save`, or the page's save-on-change, calls
 * plan_save_bumped(). The PLAN_ED_* ops are declared in bandplan.inc.c (`hop band` in rtc_hop.inc.c names one). */
static int plan_edit(int op, unsigned i, const bp_range_t *r)
{
    /* the plan's policy bits (Band Change): the hopset keeps its shape, so the hop counter and landing stay as they
     * are */
    if(op == PLAN_ED_FLAGS){ g_bp.flags = (uint8_t)(i & BP_F_KNOWN); return BP_OK; }
    const int e = op == PLAN_ED_ADD ? bp_ed_add(&g_bp, r) : op == PLAN_ED_SET ? bp_ed_set(&g_bp, i, r)
                : op == PLAN_ED_DEL ? bp_ed_del(&g_bp, i) : bp_ed_on(&g_bp, i, op == PLAN_ED_ON);
    if(e != BP_OK) return e;
    if(op == PLAN_ED_ADD) g_hop_mode = 1;
    g_hop_ctr = 0;
#ifndef PLANE_FAULT_EDIT_NO_RELAND  /* R-C3: planmenuhost FAILS */
    g_fh_last_ctr = 0xFFFFFFFFu;    /* re-land on the new set at the next service tick; otherwise the landing guard
                                     * holds the old set's channel until the next dwell edge (up to 8 s) */
#endif
    return BP_OK;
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
static int plan_save_bumped(void)
{
    if(g_pend.pending) return PLAN_SAVE_PENDING;
    if(rid_busy()) return PLAN_SAVE_BUSY;
    const uint16_t was_seq = g_bp_seq, was_term = g_bp_term, was_ms = g_ms.term;
    const uint32_t sf = g_bps_savefail;
    /* The edit is issued under the newest term this radio holds. The plan's version is the channel's, and mastership's
     * term the radio's: a channel last versioned under an older term (the master took over since) starts that term at
     * seq 0 — strictly newer than anything the old term issued, so the one master's edit of any channel wins. Equal
     * terms bump seq. */
    const uint16_t t = g_ms.term > g_bp_term ? g_ms.term : g_bp_term;
#ifndef PLANE_FAULT_EDIT_UNDER_OLD_TERM   /* R-C3: settingsstorehost t_plan_edit_term FAILS (the edit stays under the old term) */
    if(t != g_bp_term){ g_bp_term = t; g_bp_seq = 0u; }
    else
#endif
    if(g_bp_seq == 0xFFFFu){
        if(t >= MS_TERM_MAX) return PLAN_SAVE_SAT;
        g_bp_term = (uint16_t)(t + 1u); g_bp_seq = 0u;
        if(g_ms.term < g_bp_term) g_ms.term = g_bp_term;   /* the carry is a term this radio now holds */
    } else g_bp_seq++;
    if(bandplan_save()) return PLAN_SAVE_OK;
    g_bp_seq = was_seq; g_bp_term = was_term; g_ms.term = was_ms;   /* the bump is not real if the save was refused */
    return g_bps_savefail != sf ? PLAN_SAVE_FAIL : PLAN_SAVE_INVALID;
}

/* mastership.inc.c — who may edit the shared band plan. Pure state machine: no devices, no I/O, no
 * flash — so mastershiphost.c can prove it completely, which matters because every failure here is
 * silent on hardware (a net with two masters, or none, looks exactly like a net that is fine until
 * someone tries to change the plan).
 *
 * The requirement: only one radio can be the master at a time, and a slave becomes the master only if the
 * master agrees (a grant), or by a confirmed forced takeover from the menu (ms_force).
 *
 * The term is the whole mechanism. It increments on every mastership change; higher term always
 * wins; a radio hearing a higher term steps down. That single rule gives deterministic convergence
 * without anyone deciding anything, and it costs no crypto work: the plan's version is
 * (term<<16)|seq, so aesfh_cfg_accept()'s existing new_version>cur_version rule already means
 * "higher term wins; within a term, later edit wins".
 *
 * Why demotion waits for the successor to assert. A grant can be lost. Demote on sending it and a
 * lost grant leaves zero masters — unrecoverable without a human. Demote on hearing the successor
 * advertise and a lost grant leaves the old master still in charge, which is merely stale. So the
 * grant marks a handover pending, and if the successor never asserts, the old master re-asserts at
 * term+2. Self-healing beats unrecoverable, and transient-two-masters (resolved by the term) beats
 * permanent-zero-masters (resolved by nothing).
 *
 * Note: the term saturates, it does not wrap. The version comparison is a plain `>`, so a wrapped term
 * would let an old master out-rank a new one — the anti-rollback would be inverted, which is worse than
 * any limit. At 0xFFFF further changes are refused and said out loud. 65535 mastership changes is not a
 * reachable number in service; a silent inversion would be a real defect. */

#define MS_TERM_MAX 0xFFFFu
#define MS_HANDOVER_MS 30000u     /* how long a granting master waits for its successor to assert.
                                   * Generous on purpose: the successor may be mid-call, and the cost
                                   * of waiting is a stale master, while the cost of giving up early
                                   * is a term burned on every retry. */

typedef struct {
    uint16_t self_id;             /* this radio's net index                                     */
    uint16_t term;                /* mastership epoch — higher always wins                      */
    uint16_t master_id;           /* who we believe is master (== self_id when we are)          */
    uint8_t  is_master;
    uint8_t  ho_pending;          /* we granted and are waiting for the successor to assert     */
    uint16_t ho_to;               /* the successor we granted to                                */
    uint32_t ho_deadline_ms;
    uint16_t term_heard;          /* the highest term an advert has shown this radio. The term itself is adopted only with
                                   * its plan (bandplan_wire undoes the advert's raise), so `term` can sit below a term
                                   * already obeyed; the staleness test and a forced takeover read this */
} ms_state;

/* the term this radio has seen, whether or not its plan has arrived yet */
static uint16_t ms_term_seen(const ms_state *m){ return m->term_heard > m->term ? m->term_heard : m->term; }

/* What a caller must DO after an event — returned rather than performed, so the FSM stays pure. */
enum { MS_NOTHING = 0,
       MS_ADVERTISE,              /* our state changed: advertise it                            */
       MS_STEPPED_DOWN,           /* we were master and are not any more                        */
       MS_BECAME_MASTER,
       MS_REFUSED };              /* the event was rejected (stale term, or term saturated)     */

static void ms_init(ms_state *m, uint16_t self_id, uint16_t term, uint8_t is_master)
{
    m->self_id = self_id; m->term = term;
    m->is_master = is_master ? 1u : 0u;
    m->master_id = is_master ? self_id : 0xFFFFu;   /* 0xFFFF = "no master known" */
    m->ho_pending = 0u; m->ho_to = 0u; m->ho_deadline_ms = 0u;
    m->term_heard = term;
}

/* This radio's ID changed (menu Radio ID, `dmrid`): mastership names radios by it, so a stale self_id would make this radio
 * refuse a handover addressed to its new id, accept one for its old id, and — while master — advertise the old id as
 * master. Term and role are kept; a master names itself by the new id. */
static void ms_set_self(ms_state *m, uint16_t self_id)
{
#ifndef MS_FAULT_SELF_KEEPS_OLD     /* R-C3: the id does not follow -> mastershiphost t_self_follows FAILS */
    if (m->is_master) m->master_id = self_id;
    m->self_id = self_id;
#else
    (void)m; (void)self_id;
#endif
}

/* ---- an advert arrived: {term, master_id} ------------------------------------------------------
 * The ONE rule that resolves split brain. Note it also handles the same-term-different-master case,
 * which "cannot happen" but must still be deterministic if it does: the LOWER id wins, so both sides
 * reach the same answer without another round trip. A rule that only works when the impossible does
 * not happen is not a rule. */
static int ms_on_advert(ms_state *m, uint16_t term, uint16_t master_id, uint32_t now_ms)
{
    (void)now_ms;
    /* stale against the term heard, not only the one held: a demoted radio keeps its old term until the new plan lands,
     * and a third radio's advert at that old term would re-set master_id (even to itself — master_id == self with
     * is_master 0) and send time sync to the wrong authority */
#ifndef MS_FAULT_STALE_VS_HELD_TERM     /* R-C3 */
    if(term < ms_term_seen(m)) return MS_REFUSED;            /* stale — anti-rollback */
#else
    if(term < m->term) return MS_REFUSED;
#endif

    /* an advert naming no master (0xFFFF — every slave boots with that) is no opinion on who is master: a higher term
     * naming nobody would demote a live master and leave the net with zero (the banner's unrecoverable case). Its term
     * is still heard. */
#ifndef MS_FAULT_NOBODY_DEMOTES     /* R-C3 */
    if(master_id == 0xFFFFu){ if(term > m->term_heard) m->term_heard = term; return MS_NOTHING; }
#endif
    if(term == m->term){
        if(master_id == m->master_id) return MS_NOTHING;     /* agreement; nothing to do */
        /* ...and a same-term advert naming this radio while it is not master is ignored, never taken as master_id == self
         * with is_master 0 (time sync would then ask itself and refuse every reply) */
#ifndef MS_FAULT_SELF_ADVERT_TAKEN     /* R-C3: its own mutant (one macro per rule) */
        if(!m->is_master && master_id == m->self_id) return MS_NOTHING;
#endif
        if(!m->is_master) { m->master_id = master_id; return MS_NOTHING; }
        /* Same term, two masters. Deterministic tiebreak, evaluated identically on both radios. */
        if(master_id < m->self_id){
            m->is_master = 0u; m->master_id = master_id; m->ho_pending = 0u;
            return MS_STEPPED_DOWN;
        }
        return MS_ADVERTISE;                                 /* we outrank them: re-assert */
    }

    /* Strictly higher term: adopt it and step down, whoever we thought we were. */
    { int was = m->is_master;
      m->term = term; m->master_id = master_id; if(term > m->term_heard) m->term_heard = term;
      m->is_master = (master_id == m->self_id) ? 1u : 0u;
      m->ho_pending = 0u;                                    /* any handover we started is moot */
      if(was && !m->is_master) return MS_STEPPED_DOWN;
      if(!was && m->is_master) return MS_BECAME_MASTER;
      return MS_NOTHING; }
}

/* ---- the master consents to a request -------------------------------------------------------- */
static int ms_grant(ms_state *m, uint16_t to_id, uint32_t now_ms)
{
    if(!m->is_master) return MS_REFUSED;                     /* only the master may grant */
    /* saturated — see the banner. On the term seen: the grant mints seen+1, which would wrap to 0 */
#ifndef MS_FAULT_GRANT_SAT_HELD
    if(ms_term_seen(m) >= MS_TERM_MAX) return MS_REFUSED;
#else
    if(m->term >= MS_TERM_MAX) return MS_REFUSED;
#endif
    /* Note: this radio stays master here. The grant is a promise, not a resignation: demotion happens when the
     * successor is heard asserting term+1 (ms_on_advert above), or is abandoned by ms_tick. */
    m->ho_pending = 1u; m->ho_to = to_id;
    m->ho_deadline_ms = now_ms + MS_HANDOVER_MS;
    return MS_NOTHING;
}

/* ---- a grant addressed to this radio arrived -------------------------------------------------- */
/* The grant/reclaim handover sub-protocol. ms_on_grant fires when a CFG_GRANT (AESFH_CT_CFG_GRANT) addressed to this
 * radio arrives (bandplan_wire.inc.c bpw_rx); ms_tick (below) fires from bpw_service and reclaims at term+2 if the
 * successor never asserts. The polite, targeted handover (`plan grant <id>`) rides on top of the advert/force model, not
 * instead of it — a granted successor still asserts via CFG_ADVERT (ms_on_advert demotes the old master). */
static int ms_on_grant(ms_state *m, uint16_t to_id, uint16_t new_term, uint32_t now_ms)
{
    (void)now_ms;
    if(to_id != m->self_id) return MS_NOTHING;               /* somebody else's handover */
    /* the same grant again (the granter airs BPW_GRANT_TRIES builds until it hears the assert): this radio already holds
     * it — re-assert, never "refused" (that would warn on a handover that worked, and a lost advert would leave the
     * granter to reclaim at seen+2) */
#ifndef MS_FAULT_DUP_GRANT_REFUSED     /* R-C3 */
    if(new_term == m->term && m->is_master && m->master_id == m->self_id) return MS_ADVERTISE;
#endif
    /* stale against the term heard (a demoted radio's term is held back until its plan lands): a grant at T+1 after a
     * forced T+1 elsewhere would make two masters at T+1 */
#ifndef MS_FAULT_GRANT_VS_HELD_TERM     /* R-C3 */
    if(new_term <= ms_term_seen(m)) return MS_REFUSED;       /* stale or replayed */
#else
    if(new_term <= m->term) return MS_REFUSED;
#endif
    m->term = new_term; m->term_heard = new_term; m->is_master = 1u; m->master_id = m->self_id; m->ho_pending = 0u;
    return MS_BECAME_MASTER;                                 /* caller must ADVERTISE: that assert
                                                              * is what demotes the old master */
}

/* ---- time passes ------------------------------------------------------------------------------
 * The half that makes a lost grant survivable: if the successor never asserted, take the mastership
 * back at term+2 (not +1 — the successor may have adopted +1 and be unheard, so +2 out-ranks both). */
static int ms_tick(ms_state *m, uint32_t now_ms)
{
    if(!m->ho_pending) return MS_NOTHING;
    if((int32_t)(now_ms - m->ho_deadline_ms) < 0) return MS_NOTHING;
    m->ho_pending = 0u;
#ifndef MS_FAULT_RECLAIM_FROM_HELD     /* R-C3: the reclaim's seen+2 pinned */
    { const uint16_t t = ms_term_seen(m);                    /* above every term heard */
#else
    { const uint16_t t = m->term;
#endif
      if(t + 2u > MS_TERM_MAX){ m->term = MS_TERM_MAX; return MS_REFUSED; }
      m->term = (uint16_t)(t + 2u); m->term_heard = m->term; }
    m->is_master = 1u; m->master_id = m->self_id;
    return MS_ADVERTISE;
}

/* ---- the user forces a takeover ---------------------------------------------------------------
 * The escape hatch for an unavailable master, and DELIBERATELY not a timeout: the protocol cannot
 * distinguish "master off" from "master out of range", so an automatic version would depose a
 * healthy master that is merely distant. Physical access already allows `cfg wipe`, so a confirmed
 * menu action grants an attacker nothing new. */
static int ms_force(ms_state *m)
{
    /* above every term heard: from the held term alone (kept low until the plan lands), a takeover would seize a term at
     * or below the master's and be undone by its next advert or lose the same-term tiebreak */
#ifndef MS_FAULT_FORCE_FROM_HELD_TERM     /* R-C3 */
    const uint16_t t = ms_term_seen(m);
#else
    const uint16_t t = m->term;
#endif
    if(t >= MS_TERM_MAX) return MS_REFUSED;
    m->term = (uint16_t)(t + 1u); m->term_heard = m->term; m->is_master = 1u; m->master_id = m->self_id; m->ho_pending = 0u;
    return MS_BECAME_MASTER;
}

/* The plan's shared-config version: (term<<16)|seq. See the banner — this is what lets
 * aesfh_cfg_accept()'s existing rule do the term comparison with no second code path.
 * A pure packer of the plan's own (term, seq): the plan's version is the channel's (bandplan_chan.inc.c), not
 * mastership's term — the one place that knows how the two combine stays here. */
static uint32_t ms_version(uint16_t term, uint16_t seq){ return ((uint32_t)term << 16) | seq; }

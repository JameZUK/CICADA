/* mastershiphost — host self-check of the band-plan mastership FSM.
 *
 * Why on host: every failure this prevents is silent on hardware. A net with two masters, or none, behaves exactly like a
 * healthy one until somebody tries to change the plan — and by then the two radios are hopping different sets and the
 * symptom is "the link is dead". The FSM is pure logic, so it can be proven completely without a radio; that is the whole
 * reason it was written as pure logic.
 *
 * Each case is a scenario that actually happens: a grant that never arrives, a forced takeover while the old master is
 * alive, a replayed grant. */
#include <stdio.h>
#include <stdint.h>
#include <string.h>

static int fails;
#define CK(c, ...) do{ if(!(c)){ fails++; printf("  FAIL %s:%d ", __func__, __LINE__); \
                                 printf(__VA_ARGS__); printf("\n"); } }while(0)

#include "mastership.inc.c"

#define A_ID 1u
#define B_ID 2u

/* Deliver A's advert to B and B's to A — the only way state crosses in reality. */
static void advert(ms_state *from, ms_state *to, uint32_t t)
{ (void)ms_on_advert(to, from->term, from->master_id, t); }

/* ── 1. consented handover: the happy path, end to end ───────────────────────────────────────── */
static void t_handover(void)
{
    ms_state A, B; ms_init(&A, A_ID, 5, 1); ms_init(&B, B_ID, 5, 0);
    B.master_id = A_ID;

    CK(ms_grant(&A, B_ID, 1000) == MS_NOTHING, "grant accepted");
    /* A must still be master here. If it resigned on sending, a lost grant would leave the net with no master and no way
     * back. */
    CK(A.is_master && A.ho_pending, "★ the granting master stays master until the successor asserts");

    CK(ms_on_grant(&B, B_ID, (uint16_t)(A.term + 1u), 1100) == MS_BECAME_MASTER, "B takes it");
    CK(B.term == 6 && B.is_master, "B is master at term 6");
    /* the granter's next try (BPW_GRANT_TRIES) arrives before it heard our assert: re-assert, not refused */
    CK(ms_on_grant(&B, B_ID, 6, 1150) == MS_ADVERTISE && B.term == 6 && B.is_master,
       "★ C18-4 a repeated grant we already hold must re-assert (not MS_REFUSED)");

    advert(&B, &A, 1200);                       /* B's assert is what demotes A */
    CK(!A.is_master && A.term == 6 && A.master_id == B_ID,
       "★ A stepped down on hearing the successor assert (master=%u term=%u)", A.master_id, A.term);
    CK(!A.ho_pending, "the handover is complete, not still pending");
}

/* ── 2. the lost grant — the failure that must never produce zero masters ────────────────────── */
static void t_lost_grant(void)
{
    ms_state A, B; ms_init(&A, A_ID, 5, 1); ms_init(&B, B_ID, 5, 0);
    (void)ms_grant(&A, B_ID, 1000);
    /* B never receives it: no ms_on_grant call at all. */
    CK(ms_tick(&A, 1000 + MS_HANDOVER_MS - 1u) == MS_NOTHING, "A waits out the deadline");
    CK(A.is_master, "★ A is STILL master while waiting — never a moment with none");

    CK(ms_tick(&A, 1000 + MS_HANDOVER_MS) == MS_ADVERTISE, "A re-asserts at the deadline");
    CK(A.is_master && A.term == 7,
       "★ A re-asserts at term+2 (=7), not +1: the successor may have adopted 6 unheard. got %u", A.term);
    CK(!A.ho_pending, "the abandoned handover is cleared");

    /* And if B DID adopt 6 and only its advert was lost, A's 7 still out-ranks it. */
    ms_state B2; ms_init(&B2, B_ID, 6, 1);
    advert(&A, &B2, 2000);
    CK(!B2.is_master && B2.term == 7, "★ a successor stuck at term 6 yields to A's 7");
}

/* ── 3. split brain — a forced takeover while the old master is alive ──────────────────────── */
static void t_split_brain(void)
{
    ms_state A, B; ms_init(&A, A_ID, 5, 1); ms_init(&B, B_ID, 5, 0);
    B.master_id = A_ID;

    CK(ms_force(&B) == MS_BECAME_MASTER, "B forces a takeover (operator, confirmed)");
    CK(B.term == 6 && B.is_master, "B is master at 6");
    CK(A.is_master, "A does not know yet — two masters exist right now, by construction");

    advert(&B, &A, 3000);                      /* they meet again */
    CK(!A.is_master && A.term == 6, "★ the higher term resolves it with nobody deciding");

    /* Convergence must be stable: A's next advert must not flip B back. */
    advert(&A, &B, 3100);
    CK(B.is_master && B.term == 6, "★ convergence is stable — A's advert does not depose B");
}

/* ── 4. same term, two masters: must still be deterministic, and both sides must AGREE ───────── */
static void t_same_term_tiebreak(void)
{
    ms_state A, B; ms_init(&A, A_ID, 9, 1); ms_init(&B, B_ID, 9, 1);
    advert(&B, &A, 4000);      /* A hears B (id 2) */
    advert(&A, &B, 4001);      /* B hears A (id 1) */
    /* Exactly one survivor, and both must name the same one. A tiebreak that each side evaluates differently is worse than
     * none: it oscillates instead of converging. */
    CK(A.is_master != B.is_master, "★ exactly one master survives (A=%u B=%u)", A.is_master, B.is_master);
    CK(A.is_master && !B.is_master, "the LOWER id wins deterministically");
    CK(A.master_id == A_ID && B.master_id == A_ID, "★ both radios name the SAME master");
}

/* ── 5. anti-rollback: stale adverts and replayed grants must be refused ─────────────────────── */
static void t_rollback(void)
{
    ms_state B; ms_init(&B, B_ID, 10, 0); B.master_id = A_ID;
    CK(ms_on_advert(&B, 9, A_ID, 5000) == MS_REFUSED, "★ a stale term is refused");
    CK(B.term == 10, "and changes nothing");

    ms_state C; ms_init(&C, B_ID, 6, 0); C.master_id = A_ID;   /* a non-master at 6 (a master at 6 re-asserts) */
    CK(ms_on_grant(&C, B_ID, 6, 5100) == MS_REFUSED && !C.is_master, "★ a REPLAYED grant at our own term is refused");
    CK(ms_on_grant(&C, B_ID, 5, 5100) == MS_REFUSED, "★ a grant at an older term is refused");
    /* Somebody else's grant must not make us master. */
    ms_state D; ms_init(&D, B_ID, 5, 0);
    CK(ms_on_grant(&D, 77u, 6, 5200) == MS_NOTHING && !D.is_master,
       "★ a grant addressed to another radio must not promote us");
}

/* ── 6. only a master may grant; term saturates rather than wrapping ─────────────────────────── */
static void t_guards(void)
{
    ms_state S; ms_init(&S, B_ID, 5, 0);
    CK(ms_grant(&S, A_ID, 6000) == MS_REFUSED, "a slave cannot grant mastership");

    /* Saturation, not wrap. version is (term<<16)|seq compared with a plain `>`, so a wrapped term would let an old master
     * out-rank a new one — the anti-rollback inverted. Refuse instead. */
    ms_state M; ms_init(&M, A_ID, MS_TERM_MAX, 1);
    CK(ms_force(&M) == MS_REFUSED && M.term == MS_TERM_MAX, "★ force refuses at term max, no wrap");
    CK(ms_grant(&M, B_ID, 7000) == MS_REFUSED, "★ grant refuses at term max");
    ms_state N; ms_init(&N, A_ID, (uint16_t)(MS_TERM_MAX - 1u), 1);
    (void)ms_grant(&N, B_ID, 7000);
    CK(ms_tick(&N, 7000 + MS_HANDOVER_MS) == MS_REFUSED && N.term == MS_TERM_MAX,
       "★ the +2 re-assert clamps instead of wrapping");
}

/* ── 7. the version packing the crypto relies on ─────────────────────────────────────────────── */
static void t_version(void)
{
    ms_state M; ms_init(&M, A_ID, 3, 1);
    CK(ms_version(M.term, 7) == 0x00030007u, "version = (term<<16)|seq");
    /* The property aesfh_cfg_accept() depends on: a higher term always compares greater, even against a much later seq in
     * the older term. Without this the existing new>cur rule would not implement "higher term wins" and mastership would
     * need its own comparison path. */
    ms_state Older; ms_init(&Older, A_ID, 3, 1);
    ms_state Newer; ms_init(&Newer, A_ID, 4, 1);
    CK(ms_version(Newer.term, 0) > ms_version(Older.term, 0xFFFFu),
       "★ term 4 seq 0 must out-rank term 3 seq 65535 — the whole reason the packing works");
}

/* ── 8. the coupling between mastership and the config version ───────────────────────────────
 * version = (term<<16)|seq, and aesfh_cfg_accept() compares it with a plain `>`. That makes the two mechanisms share one
 * number, which is what lets the existing anti-rollback implement "higher term wins" for free — and it is also where they
 * can poison each other. */
static void t_term_bump_must_not_outrank_a_newer_plan(void)
{
    /* A radio has been editing for a long time: term 3, seq 9000. */
    ms_state A; ms_init(&A, A_ID, 3, 0);
    uint16_t a_seq = 9000;

    /* It seizes mastership. bp_force_master() bumps the term and resets seq — this asserts why. */
    CK(ms_force(&A) == MS_BECAME_MASTER, "A takes mastership");
    a_seq = 0;                                   /* what bp_force_master() does */
    CK(A.term == 4, "term is 4");

    /* A peer has a genuinely newer plan at the new term. */
    uint32_t theirs = ms_version(A.term, 5);         /* (4,5) — same term, later edit */
    uint32_t ours   = ms_version(A.term, a_seq);     /* (4,0) */
    CK(theirs > ours,
       "★ the peer's (4,5) must out-rank our (4,0) so their plan is ACCEPTED, got 0x%08X vs 0x%08X",
       theirs, ours);

    /* And the fault it prevents: had seq carried over, ours would be (4,9000) — out-ranking the peer's (4,5), so the radio
     * that just took charge would refuse the newer plan. The anti-rollback inverted by the very act meant to hand over
     * authority, and silent: both radios keep running. */
    uint32_t ours_if_seq_kept = ms_version(A.term, 9000);
    CK(ours_if_seq_kept > theirs,
       "★ (the fault being prevented is real: (4,9000) would out-rank (4,5))");
}

/* ── 9. the self id follows a DMR-ID change: a grant to the new id is ours, to the old id is not, a master names itself
 * by the new id ──────────────────────────────────────────────────────────────────────────────── */
static void t_self_follows(void)
{
    ms_state S; ms_init(&S, A_ID, 5, 0);
    ms_set_self(&S, B_ID);
    CK(ms_on_grant(&S, A_ID, 6, 0) == MS_NOTHING && !S.is_master, "★ C7-1 a grant to the OLD id was taken as ours");
    CK(ms_on_grant(&S, B_ID, 6, 0) == MS_BECAME_MASTER || S.is_master, "★ C7-1 a grant to the NEW id was refused");
    ms_state M; ms_init(&M, A_ID, 5, 1);
    ms_set_self(&M, B_ID);
    CK(M.is_master && M.master_id == B_ID && M.term == 5, "★ C7-1 a master kept advertising its old id (%u)", M.master_id);
}

/* ── 10. a demoted radio holds its old term until the plan lands (bandplan_wire undoes the advert's raise). The term it has
 * heard still rules: an advert below it is stale, and a takeover goes above it ──────────────────────────────────────── */
#define C_ID 3u
static void t_term_heard_rules(void)
{
    ms_state A; ms_init(&A, A_ID, 5, 1);
    CK(ms_on_advert(&A, 6, B_ID, 0) == MS_STEPPED_DOWN, "A steps down to B's term 6");
    A.term = 5;                                     /* bandplan_wire's undo: the plan for term 6 has not arrived */
    CK(ms_on_advert(&A, 5, A_ID, 0) == MS_REFUSED && A.master_id == B_ID,
       "★ C15-1 a third radio's term-5 advert (master=A) re-set master_id to %u (want B=%u)", A.master_id, B_ID);
    CK(ms_on_advert(&A, 5, C_ID, 0) == MS_REFUSED && A.master_id == B_ID,
       "★ K15-2 a stale term-5 advert moved the time authority to %u", A.master_id);
    CK(ms_force(&A) == MS_BECAME_MASTER && A.term == 7,
       "★ K15-1 Take Master seized term %u — at or below the master's 6 it is undone by B's next advert", A.term);
    CK(ms_on_advert(&A, 6, B_ID, 0) == MS_REFUSED && A.is_master, "★ K15-1 B's term-6 advert deposed the forced master");
}

/* ── 11. a grant is stale against the heard term; an advert naming nobody never demotes; an advert naming us at our own term
 * never makes master_id == self with is_master 0 ──────────────────────────────────────────────────────────────────────── */
static void t_grant_and_nobody(void)
{
    ms_state S; ms_init(&S, B_ID, 5, 0); S.master_id = A_ID;
    S.term_heard = 6;                              /* a forced takeover at 6 heard, its plan not yet here */
    CK(ms_on_grant(&S, B_ID, 6, 0) == MS_REFUSED && !S.is_master, "★ C16-4 a grant at the heard term 6 made a second master");
    ms_state M; ms_init(&M, A_ID, 5, 1);
    CK(ms_on_advert(&M, 6, 0xFFFFu, 0) == MS_NOTHING && M.is_master && M.master_id == A_ID,
       "★ C16-5 a higher-term advert naming NOBODY demoted the master (zero masters)");
    ms_state J; ms_init(&J, B_ID, 5, 0); J.master_id = A_ID;
    (void)ms_on_advert(&J, 5, B_ID, 0);
    CK(J.master_id == A_ID, "★ C16-5 a same-term advert naming us set master_id to self (%u) with is_master 0", J.master_id);
    /* a master whose heard term is above its held one reclaims at seen+2, and a grant at the ceiling of the seen term is
     * refused (it would mint seen+1 = 0) */
    ms_state R; ms_init(&R, A_ID, 5, 1); R.term_heard = 8;
    CK(ms_grant(&R, B_ID, 0) == MS_NOTHING && R.ho_pending, "C17-4 setup: the grant was refused");
    CK(ms_tick(&R, MS_HANDOVER_MS + 1u) == MS_ADVERTISE && R.term == 10 && R.is_master,
       "★ C17-4 the reclaim took term %u (want seen 8 + 2 = 10)", R.term);
    ms_state Z; ms_init(&Z, A_ID, 5, 1); Z.term_heard = MS_TERM_MAX;
    CK(ms_grant(&Z, B_ID, 0) == MS_REFUSED, "★ C17-6 a grant with the SEEN term saturated was accepted");
}

int main(void)
{
    t_self_follows(); t_term_heard_rules(); t_grant_and_nobody();
    t_handover(); t_lost_grant(); t_split_brain(); t_same_term_tiebreak();
    t_rollback(); t_guards(); t_version(); t_term_bump_must_not_outrank_a_newer_plan();
    if(fails){ printf("mastershiphost: %d FAILED\n", fails); return 1; }
    printf("mastershiphost: all checks passed\n");
    return 0;
}

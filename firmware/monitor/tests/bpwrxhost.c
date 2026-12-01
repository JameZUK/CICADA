/* bpwrxhost — host self-check of the band-plan handover's receive decisions (bandplan_wire.inc.c bpw_rx_ctl).
 *
 * Why: check_bandplan_wire.py pins the handler's shape with regexes, and bandplanwirehost tests the format through a copy
 * of the deserialiser. Neither runs bpw_rx_ctl, so a decision that is wrong only for some version ordering would pass
 * both: "a refused pairing plan is not ACKed" must hold when the initiator's version beats the joiner's — the normal case,
 * because the initiator always bumps its term (bp_force_master) before it advertises.
 * This includes the real bandplan.inc.c, mastership.inc.c and bandplan_wire.inc.c with the real control crypto
 * (crypto-core control.c); only the transport, the pairing FSM's two hooks, flash and the UI are stubbed, and the stubs
 * only record what the handler asked for. */
#include <stdio.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include "control.h"

static int fails;
#define CK(c, ...) do{ if(!(c)){ fails++; printf("  FAIL %s:%d ", __func__, __LINE__); \
                                 printf(__VA_ARGS__); printf("\n"); } }while(0)

#include "variant.h"
static radio_variant_t g_test_var = { 0u, 1u, 0u, 0u, 0u, 1u };
#define BP_VARIANT() (&g_test_var)
#include "bandplan.inc.c"
#include "mastership.inc.c"

/* ---- what bandplan_store.inc.c provides on target (the store itself is flash + console) ---- */
static ms_state g_ms;
static uint16_t g_bp_seq = 0, g_bp_term = 0;   /* the selected channel's plan version (bandplan_chan.inc.c) */
static uint32_t bp_version(void){ return ms_version(g_bp_term, g_bp_seq); }
static int g_saves;
static int bandplan_save(void){ g_saves++; return 1; }
static int bp_is_master(void){ return g_ms.is_master ? 1 : 0; }
static int bp_force_master(void){ (void)ms_force(&g_ms); g_bp_term = g_ms.term; g_bp_seq = 0u; return 1; }   /* the store's */

/* ---- the transport and the rest of the TU, stubbed: they record, they decide nothing ---- */
static uint8_t  g_hseed[32];
/* rtc_hop.inc.c ckey(): the channel key (aesfh_chan_key(root, key_net())). This host is one channel, so the key it seals
 * and opens under is the root itself — the per-channel derivation is crypto-core's (test_interop) and its wiring is
 * check_hop_slot's. */
static const uint8_t *ckey(void){ return g_hseed; }
static uint32_t g_host_net = (440000u << 4) | 1u;   /* voice.inc.c hop_net(): the selected channel's net (kHz << 4 | Cc) */
static uint32_t hop_net(void){ return g_host_net; }
/* bandplan_store.inc.c bp_blob: the channel net (LE), then bp_serialise — the bytes the digest covers */
static uint32_t bp_blob(uint8_t *out, uint32_t max){
    if(max < 4u) return 0u;
    const uint32_t net = hop_net(); out[0] = (uint8_t)net; out[1] = (uint8_t)(net >> 8); out[2] = (uint8_t)(net >> 16); out[3] = (uint8_t)(net >> 24);
    return 4u + bp_serialise(out + 4u, max - 4u);
}
static uint32_t g_dmr_tg = 1, g_dmr_id = 0x100;
static uint32_t k_ticks, g_menu_ms;
static int      g_hop_mode;
static uint32_t g_fh_last_ctr;   /* the service's landing guard (mode_dmr.inc.c): an adoption must invalidate it */
static struct { uint32_t src; } g_ctlb_rx;
#define CTLB_UPTO_POLICY 0u
static int g_refuse_calls, g_plan_refused, g_plan_arrived;
static void ctlb_resp_refuse(void){ g_refuse_calls++; }
static int g_capture; static void air_capture(const uint8_t *m, unsigned n);
static int  ctlb_send_arq_upto(const uint8_t *m, unsigned n, uint32_t to, uint8_t upto){ (void)to;(void)upto; if (g_capture) air_capture(m, n); return 1; }
static int  ctlb_tx_message(const uint8_t *m, unsigned n, uint32_t tg, uint32_t id, int g){ (void)m;(void)n;(void)tg;(void)id;(void)g; return 1; }
static int  ctlb_key_begin(void){ return 1; }
static void ctlb_key_end(void){}
static uint32_t g_joining_src;                           /* 0 = not in a pairing as joiner */
static int  pair_joining_from(uint32_t src){ return g_joining_src && src == g_joining_src; }
static void pair_plan_refused(void){ g_plan_refused++; }
static void pair_plan_arrived(int saved){ (void)saved; g_plan_arrived++; }
enum { UI_INFO, UI_WARN };
static void ui_notify(int lvl, const char *s){ (void)lvl; (void)s; }
/* the rest of the surface bandplan_wire.inc.c touches (the send side, `plan show`, the service) — present so it compiles;
 * the receive decisions under test read none of it. Two constants are ctl_burst*.inc.c's own values, copied: the target's
 * _Static_assert on them is checked by the firmware build, not here. */
#define CTLB_ARQ_QN    2u
#define CTLB_MAX_MSG   76u
#define CTLB_UPTO_PAIR 0xFEu
static uint16_t g_my_idx = 1;
static uint32_t g_seq_minted; static int g_seq_out_after = -1;   /* exhausted once this many are minted */
static uint32_t g_ctl_seq; static uint32_t ctl_next_seq(void){ g_seq_minted++; return ++g_ctl_seq; }
static uint32_t ctl_seq_last(void){ return g_ctl_seq; }   /* ctl_seq.inc.c */
static int  ctl_seq_exhausted(void){ return g_seq_out_after >= 0 && g_seq_minted >= (uint32_t)g_seq_out_after; }
static uint8_t  g_ctlm_txbuf[CTLB_MAX_MSG]; static uint8_t g_ctlm_txlen;
static int  ctlm_enc_ready(void){ return 1; }
static int  ctlm_enc_ready_idx(uint16_t idx){ (void)idx; return 1; }   /* stub */
enum { CTLM_ENC_OK = 0, CTLM_ENC_NOSEED, CTLM_ENC_NOCLOCK, CTLM_ENC_NOROLE, CTLM_ENC_CTR_OUT };   /* ctl_msg.inc.c's */
static int  ctlm_enc_why(void){ return CTLM_ENC_OK; }
static int  ctlm_seed_present(void){ return 1; }
static uint32_t g_ctlb_arq_failed; static uint8_t g_ctlb_arq_qn; static uint8_t g_ctlb_arq_excl;
static struct { uint8_t active; } g_ctlb_arq;
static unsigned g_arq_aborts;
static void ctlb_arq_abort(void){ g_arq_aborts++; g_ctlb_arq.active = 0; g_ctlb_arq_qn = 0; }
static void puts_(const char *s){ (void)s; } static void putdec(uint32_t v){ (void)v; } static void putc_(char c){ (void)c; }
static volatile uint8_t g_tx_active; static int radio_rx_call_active(void){ return 0; }
static uint8_t g_radio_cmd_owns;
static uint32_t g_host_rid;                                   /* the radio's id today (set_side follows it) */
static uint32_t rid_dmr_id(void){ return g_host_rid; }
#include "bandplan_wire.inc.c"

/* ---- the air: what the initiator's real bpw_advert_to/bpw_push_to emit, captured at the transport ---- */
static uint8_t  g_air[4][AESFH_CTRL_MAX]; static unsigned g_air_len[4], g_air_n;
/* (the stub above returns 1; the capture lives in the macro-free wrapper below so the stub stays a stub) */
#define INIT_ID 0x200u
static void air_capture(const uint8_t *m, unsigned n){ if (g_air_n < 4u){ memcpy(g_air[g_air_n], m, n); g_air_len[g_air_n++] = n; } }

typedef struct { int term; int seq; int master; } side_t;
static void set_side(side_t s, uint16_t self, int bad_range)
{
    memset(&g_bp, 0, sizeof g_bp);
    /* six ranges = 60 B = two chunks, so a resent last chunk is not a whole new handover (it is what the sticky refusal is
     * for); r[0] at 60 MHz is a range no band takes */
    g_bp.n = 6;
    for (unsigned i = 0; i < 6u; i++) g_bp.r[i] = (bp_range_t){ 430000u + 1000u * i, 12500u, 40u, 1u, 0u };
    if (bad_range) g_bp.r[0].base_kHz = 60000u;
    ms_init(&g_ms, self, (uint16_t)s.term, (uint8_t)s.master); g_bp_seq = (uint16_t)s.seq; g_bp_term = (uint16_t)s.term; g_host_rid = self;
}
/* Initiator: its own plan (bad_range = a range this build refuses, i.e. what another build's plan looks like), then the
 * pairing's bp_force_master() — term+1, seq 0 — exactly as bpw_pair_master_push runs it, then advert + push. */
static uint8_t g_init_flags;   /* the initiator plan's flags (Band Change) */
static void initiator_airs(int term, int bad_range)
{
    side_t s = { term, 7, 0 }; set_side(s, INIT_ID & 0xFFFFu, bad_range); g_bp.flags = g_init_flags;
    (void)bp_force_master();
    g_air_n = 0; g_capture = 1;
    CK(bpw_advert_to(0x100u) == 1, "advert not built");
    CK(bpw_push_to(0x100u) == 1, "push not built");
    g_capture = 0;
}
static void joiner_hears(side_t j, int joining)
{
    set_side(j, 0x100u, 0);
    bp_range_t keep = g_bp.r[0];
    g_refuse_calls = g_plan_refused = g_plan_arrived = 0; g_saves = 0;
    g_bpw_pair_adopt = 0; g_bpw_pair_refused = 0; g_bpw_have = 0;
    g_joining_src = joining ? INIT_ID : 0u; g_ctlb_rx.src = INIT_ID;
    for (unsigned i = 0; i < g_air_n; i++)
        (void)bpw_rx_ctl(i == 0 ? AESFH_CT_CFG_ADVERT : AESFH_CT_CFG_CHUNK, 2u, g_air[i], g_air_len[i]);
    (void)keep;
}
static int plan_is(uint32_t base){ return g_bp.n == 6 && g_bp.r[0].base_kHz == base; }

/* the hard case: the initiator's version is newer (it always is after bp_force_master unless the joiner's term is higher).
 * A plan the joiner refuses must take back its ACK and fail the pairing at once. */
static void t_refused_newer_initiator(void)
{
    initiator_airs(3, 1);
    CK(g_air_n == 3u, "expected advert + 2 chunks, got %u messages", g_air_n);
    side_t j = { 2, 40, 1 };                 /* joiner term 2 < initiator 3+1 */
    joiner_hears(j, 1);
    CK(g_refuse_calls >= 1, "★ C1 refused handover from a NEWER initiator was ACKed (refuse=%d)", g_refuse_calls);
    CK(g_plan_refused == 1, "★ C1 the joiner did not fail the pairing at once (plan_refused=%d)", g_plan_refused);
    CK(plan_is(430000u) && g_plan_arrived == 0, "the refused plan was taken");
    /* the initiator resends the last chunk (ARQ): still withheld */
    int before = g_refuse_calls;
    (void)bpw_rx_ctl(AESFH_CT_CFG_CHUNK, 2u, g_air[g_air_n - 1u], g_air_len[g_air_n - 1u]);
    CK(g_refuse_calls == before + 1, "★ the resent chunk after a refusal is not withheld (sticky)");
    /* the resend usually arrives as a replay (same bytes), which ctlm_deliver withholds by asking this */
    CK(bpw_pair_withholds(AESFH_CT_CFG_CHUNK) && bpw_pair_withholds(AESFH_CT_CFG_ADVERT),
       "★ C4 a refused handover's replayed chunk/advert is not withheld");
    CK(!bpw_pair_withholds(AESFH_CT_PRESENCE), "C4 a refused handover withholds an unrelated type's replay");
}
/* the other order (joiner's term >= initiator's): must keep working */
static void t_refused_older_initiator(void)
{
    initiator_airs(3, 1);
    side_t j = { 9, 0, 1 };
    joiner_hears(j, 1);
    CK(g_refuse_calls >= 1 && g_plan_refused == 1, "refused handover from an OLDER initiator: refuse=%d plan_refused=%d",
       g_refuse_calls, g_plan_refused);
}
/* ordinary plan sync (not a pairing): a refused plan is still "got it, no thanks" — ACKed, nothing failed */
static void t_refused_not_pairing(void)
{
    initiator_airs(3, 1);
    side_t j = { 2, 40, 0 };
    joiner_hears(j, 0);
    CK(g_refuse_calls == 0 && g_plan_refused == 0, "plan sync refusal touched the ACK/pairing: refuse=%d plan_refused=%d",
       g_refuse_calls, g_plan_refused);
    CK(plan_is(430000u), "the refused plan was taken");
}
/* the good handover, both version orders: adopted, and the joiner follows the initiator */
static void t_good(int jterm)
{
    initiator_airs(3, 0);
    side_t j = { jterm, 40, 1 };
    joiner_hears(j, 1);
    CK(!bpw_pair_withholds(AESFH_CT_CFG_CHUNK), "C4 an ADOPTED handover's replay is withheld (its ACK is owed)");
    CK(g_refuse_calls == 0 && g_plan_arrived == 1 && plan_is(430000u), "good handover (joiner term %d) not adopted: "
       "refuse=%d arrived=%d", jterm, g_refuse_calls, g_plan_arrived);
    CK(!g_ms.is_master && g_ms.master_id == (INIT_ID & 0xFFFFu), "joiner (term %d) does not follow the initiator: "
       "is_master=%u master=%04x", jterm, g_ms.is_master, g_ms.master_id);
    /* the new net's next mastership change is heard, whatever the joiner's old net had reached */
    CK(ms_on_advert(&g_ms, (uint16_t)(g_ms.term + 1u), (uint16_t)(INIT_ID & 0xFFFFu), 0) != MS_REFUSED,
       "★ C16-1 the joiner (old term %d) refuses its new net's advert at term %u", jterm, (unsigned)(g_ms.term + 1u));
}

/* Band Change travels with the plan — through the real advert + push + bpw_rx_ctl + bpw_deserialise (the wire's host copy
 * is format-only): a Per-Over plan arrives Per Over, its 61 B still two chunks, and the joiner's own Live gives way */
static void t_flags_carried(void)
{
    g_init_flags = BP_F_OVERS; initiator_airs(3, 0); g_init_flags = 0u;
    CK(g_air_n == 3u, "advert + two chunks aired (%u)", g_air_n);
    side_t j = { 2, 40, 1 };
    joiner_hears(j, 1);
    CK(g_plan_arrived == 1 && plan_is(430000u) && (g_bp.flags & BP_F_OVERS),
       "★ the joiner adopts the plan AS Per Over (arrived %d flags %u n %u)", g_plan_arrived, g_bp.flags, g_bp.n);
    initiator_airs(3, 0);
    joiner_hears(j, 1);
    CK(g_plan_arrived == 1 && plan_is(430000u) && g_bp.flags == 0u, "★ ...and a Live plan arrives Live (flags %u)", g_bp.flags);
}

/* an undone pairing gives back the plan and mastership it changed — from RAM, so a radio with no stored record
 * (bandplan_load's early return) is restored too */
static void t_undo_restores(void)
{
    side_t s = { 3, 7, 0 }; set_side(s, INIT_ID & 0xFFFFu, 0);
    g_hop_mode = 0;
    bpw_pair_snapshot();
    (void)bp_force_master();                                   /* the initiator's handover: term 4, master, seq 0 */
    CK(g_ms.term == 4 && g_ms.is_master, "C7 setup: force_master did not move the term");
    bpw_pair_restore();
    CK(g_ms.term == 3 && !g_ms.is_master && g_bp_seq == 7, "★ #337 C7 undo left the INITIATOR at term %u master=%u seq %u",
       g_ms.term, g_ms.is_master, g_bp_seq);
    /* the joiner: adopts the peer's plan (and hop mode), then the pairing is rejected */
    initiator_airs(3, 0);
    side_t j = { 2, 40, 1 }; set_side(j, 0x100u, 0); g_bp.r[0].base_kHz = 445000u; g_hop_mode = 0; g_fh_last_ctr = 7u;
    bpw_pair_snapshot();
    g_joining_src = INIT_ID; g_ctlb_rx.src = INIT_ID; g_bpw_have = 0;
    for (unsigned i = 0; i < g_air_n; i++)
        (void)bpw_rx_ctl(i == 0 ? AESFH_CT_CFG_ADVERT : AESFH_CT_CFG_CHUNK, 2u, g_air[i], g_air_len[i]);
    CK(plan_is(430000u) && g_hop_mode == 1, "C7 setup: the joiner did not adopt");
    CK(g_fh_last_ctr == 0xFFFFFFFFu, "★ #38 F5 the adoption invalidates the landing — the next tick re-lands on the new set (%u)", g_fh_last_ctr);
    bpw_pair_restore();
    CK(plan_is(445000u) && g_ms.term == 2 && g_ms.is_master && g_bp_seq == 40 && g_hop_mode == 0,
       "★ #337 C7 undo left the JOINER on the peer's plan/term (base %u term %u master %u hop %d)",
       g_bp.r[0].base_kHz, g_ms.term, g_ms.is_master, g_hop_mode);
    /* a Radio ID change while the pairing was undecided is not rolled back with the snapshot */
    set_side(s, 0x200u, 0); bpw_pair_snapshot();
    g_host_rid = 0x2222u; ms_set_self(&g_ms, 0x2222u);
    bpw_pair_restore();
    CK(g_ms.self_id == 0x2222u && (!g_ms.is_master || g_ms.master_id == 0x2222u),
       "★ #337 K16-5 the undo rolled our id back to %04x (master %04x)", g_ms.self_id, g_ms.master_id);
    /* a restore with nothing held changes nothing */
    g_bp.r[0].base_kHz = 446000u; bpw_pair_restore();
    CK(g_bp.r[0].base_kHz == 446000u, "C7 a second restore re-applied an old snapshot");
}

/* a handover the ARQ gave up on (state 3) is aborted: its queued chunks must not keep airing under the new root after the
 * initiator undid the pairing. Shape: the advert's ACKs lost, the ARQ fails it with 2 chunks still queued. */
static void t_failed_handover_aborts(void)
{
    g_bpw_ho = 1; g_bpw_pair_due = 0; g_bpw_ho_fail0 = g_ctlb_arq_failed;
    g_ctlb_arq.active = 1; g_ctlb_arq_qn = 2; g_arq_aborts = 0;
    g_ctlb_arq_failed++;                                        /* the advert's 5 tries went unACKed */
    CK(bpw_pair_handover_state() == 3, "C4-1 a given-up handover does not read failed (%d)", g_bpw_ho);
    bpw_pair_handover_abort();                                  /* pwz_finish(0) on the initiator */
    CK(g_arq_aborts == 1 && !g_ctlb_arq.active && g_ctlb_arq_qn == 0,
       "★ C4-1 a FAILED handover kept its queued chunks (aborts=%u active=%u qn=%u) — they air after the undo",
       g_arq_aborts, g_ctlb_arq.active, g_ctlb_arq_qn);
    /* a running one aborts too; a delivered/none one has nothing to abort */
    g_bpw_ho = 1; g_ctlb_arq.active = 1; g_arq_aborts = 0; bpw_pair_handover_abort();
    CK(g_arq_aborts == 1, "C4-1 a RUNNING handover was not aborted");
    g_bpw_ho = 2; g_arq_aborts = 0; bpw_pair_handover_abort();
    CK(g_arq_aborts == 0 && g_bpw_ho == 0, "C4-1 a DELIVERED handover aborted the ARQ (%u)", g_arq_aborts);
}

/* while a handover runs (ho = 1) the ARQ is its own: other individual senders are refused, and released when the
 * handover's verdict lands (delivered / failed / aborted) */
static void t_handover_owns_arq(void)
{
    g_ctlb_arq_excl = 0;
    bpw_ho_set(1);
    CK(g_ctlb_arq_excl == 1, "★ #337 C5-4 a running handover does not claim the ARQ (excl=%u)", g_ctlb_arq_excl);
    g_bpw_pair_due = 0; g_bpw_ho_fail0 = g_ctlb_arq_failed; g_ctlb_arq_failed++;
    CK(bpw_pair_handover_state() == 3 && g_ctlb_arq_excl == 0, "★ #337 C5-4 a failed handover keeps the ARQ (excl=%u)", g_ctlb_arq_excl);
    bpw_ho_set(1); bpw_pair_handover_abort();
    CK(g_ctlb_arq_excl == 0, "★ #337 C5-4 an aborted handover keeps the ARQ (excl=%u)", g_ctlb_arq_excl);
}

/* a third radio's ordinary advert (older than ours, not our pairing peer) lands between the pairing advert and its chunks:
 * the refusal must still be withheld — the expected blob is still the pairing's */
static void t_third_advert(void)
{
    initiator_airs(3, 1);                    /* a plan this joiner refuses */
    side_t j = { 2, 40, 1 };
    set_side(j, 0x100u, 0);
    g_refuse_calls = g_plan_refused = g_plan_arrived = 0; g_saves = 0;
    g_bpw_pair_adopt = 0; g_bpw_pair_refused = 0; g_bpw_have = 0;
    g_joining_src = INIT_ID; g_ctlb_rx.src = INIT_ID;
    (void)bpw_rx_ctl(AESFH_CT_CFG_ADVERT, 2u, g_air[0], g_air_len[0]);
    {   /* the third radio's advert: our own (older) plan, re-sealed and aired as if from 0x300 */
        uint8_t keep[4][AESFH_CTRL_MAX]; unsigned kl[4], kn = g_air_n, i;
        for (i = 0; i < kn; i++) { memcpy(keep[i], g_air[i], kl[i] = g_air_len[i]); }
        uint32_t v = g_bpw_ver; uint8_t tot = g_bpw_total, dg[8]; uint32_t ours = g_bpw_ours; uint16_t am = g_bpw_adopt_master;
        memcpy(dg, g_bpw_dig, 8);
        side_t t3 = { 1, 1, 0 }; set_side(t3, 0x300u, 0);
        g_air_n = 0; g_capture = 1; (void)bpw_advert_to(0x100u); g_capture = 0;
        set_side(j, 0x100u, 0);              /* back to the joiner, with the pairing's expectation intact */
        g_bpw_ver = v; g_bpw_total = tot; g_bpw_ours = ours; g_bpw_adopt_master = am; memcpy(g_bpw_dig, dg, 8);
        g_ctlb_rx.src = 0x300u;
        (void)bpw_rx_ctl(AESFH_CT_CFG_ADVERT, 3u, g_air[0], g_air_len[0]);
        g_ctlb_rx.src = INIT_ID;
        for (i = 0; i < kn; i++) { memcpy(g_air[i], keep[i], kl[i]); g_air_len[i] = kl[i]; } g_air_n = kn;
    }
    for (unsigned i = 1; i < g_air_n; i++) (void)bpw_rx_ctl(AESFH_CT_CFG_CHUNK, 2u, g_air[i], g_air_len[i]);
    CK(g_refuse_calls >= 1 && g_plan_refused == 1,
       "★ #337 F6-6 a third radio's advert mid-handover un-flagged the pairing: the refused plan was ACKed (refuse=%d plan_refused=%d)",
       g_refuse_calls, g_plan_refused);
}

/* a handover starts with the ARQ empty: a message already under ARQ (a `ctl send`) is aborted, so its ACK or give-up
 * cannot decide the pairing and its queue slots cannot refuse the handover's chunks */
static void t_handover_starts_clear(void)
{
    g_ctlb_arq.active = 1; g_ctlb_arq_qn = 2; g_arq_aborts = 0;
    CK(bpw_pair_master_push(0x1234u) == 1, "C6-3 the handover did not start (no plan?)");
    CK(g_arq_aborts == 1 && !g_ctlb_arq.active && g_ctlb_arq_qn == 0 && g_ctlb_arq_excl == 1,
       "★ #337 C6-3 the handover started on an occupied ARQ (aborts=%u active=%u qn=%u)", g_arq_aborts, g_ctlb_arq.active, g_ctlb_arq_qn);
    bpw_pair_handover_abort();
}

/* the counter running out mid-push: the chunk after it is never sealed (one CTR block, not two) */
static void t_push_rechecks_counter(void)
{
    side_t s = { 3, 7, 1 }; set_side(s, INIT_ID & 0xFFFFu, 0);
    uint32_t c0 = g_bpw_chunk_tx;
    g_seq_minted = 0; g_seq_out_after = 1;
    CK(bpw_push_to(0x100u) == 0, "★ K5-2 a push reported success after its counter ran out");
    CK(g_bpw_chunk_tx - c0 == 1u, "★ K5-2 %u chunks sealed; the counter ran out after the first",
       (unsigned)(g_bpw_chunk_tx - c0));
    g_seq_out_after = -1;
}

/* a slave whose own seq is above the master's must not out-rank the master's newer-term plan on the advert alone: after
 * hearing it, the slave's version stays below the master's (so its advert asks for the push), and the chunks then install
 * the master's plan and term. */
static void t_advert_term_not_ahead_of_plan(void)
{
    side_t m = { 4, 1, 1 }; set_side(m, INIT_ID & 0xFFFFu, 0);
    g_bp.r[5].base_kHz = 470000u;               /* the master's edit: a plan the slave does not have */
    const uint32_t mver = bp_version();
    g_air_n = 0; g_capture = 1;
    CK(bpw_advert_to(0x100u) == 1, "advert not built"); CK(bpw_push_to(0x100u) == 1, "push not built");
    g_capture = 0;
    side_t sl = { 3, 20, 0 }; set_side(sl, 0x100u, 0);
    g_bpw_pair_adopt = 0; g_bpw_pair_refused = 0; g_bpw_have = 0; g_joining_src = 0u; g_ctlb_rx.src = INIT_ID;
    g_bpw_push_due = 0;
    (void)bpw_rx_ctl(AESFH_CT_CFG_ADVERT, 2u, g_air[0], g_air_len[0]);
    CK(bp_version() < mver, "★ C14-1 the advert alone lifted the slave to v%u.%u, above the master's v%u.%u — its stale plan "
       "would be pushed over the master's", (unsigned)(bp_version() >> 16), (unsigned)(bp_version() & 0xFFFF),
       (unsigned)(mver >> 16), (unsigned)(mver & 0xFFFF));
    CK(!g_ms.is_master && g_ms.master_id == (INIT_ID & 0xFFFFu), "C14-1 the advert's demotion / master id was lost");
    /* the plan's version is the channel's (g_bp_term), so the advert's term cannot lift it — but the undo still holds
     * mastership's term back until the plan arrives: an edit here is issued under the radio's term (plan_save_bumped), and
     * a slave that took term 4 from the advert alone would issue (4,0) for a plan it never received — the version the
     * master's own edit holds: one version, two plans, an FH PLAN MISMATCH nothing resolves. */
    CK(g_ms.term == 3u && g_ms.term_heard == 4u, "★ C14-1 the advert alone moved the slave's mastership term to %u (want 3, heard 4)",
       g_ms.term);
    for (unsigned i = 1; i < g_air_n; i++) (void)bpw_rx_ctl(AESFH_CT_CFG_CHUNK, 2u, g_air[i], g_air_len[i]);
    CK(bp_version() == mver && g_bp.r[5].base_kHz == 470000u,
       "C14-1 the chunks did not install the master's plan and version (v%u.%u)",
       (unsigned)(bp_version() >> 16), (unsigned)(bp_version() & 0xFFFF));
    CK(g_ms.term == 4u, "★ C14-1 / Stage 1 ...and the term arrives WITH the plan (mastership term %u, want 4)", g_ms.term);
}

/* a `plan force` between the advert and the last chunk: the older blob must not set the forced term back */
static void t_complete_rechecks_version(void)
{
    side_t m = { 4, 30, 1 }; set_side(m, INIT_ID & 0xFFFFu, 0);   /* a same-term edit (4.30) in flight to a 4.20 slave */
    g_air_n = 0; g_capture = 1;
    CK(bpw_advert_to(0x100u) == 1, "advert not built"); CK(bpw_push_to(0x100u) == 1, "push not built");
    g_capture = 0;
    side_t sl = { 4, 20, 0 }; set_side(sl, 0x100u, 0);
    g_bpw_pair_adopt = 0; g_bpw_pair_refused = 0; g_bpw_have = 0; g_joining_src = 0u; g_ctlb_rx.src = INIT_ID;
    (void)bpw_rx_ctl(AESFH_CT_CFG_ADVERT, 2u, g_air[0], g_air_len[0]);
    (void)bp_force_master();                     /* the operator forces while the chunks are in flight: 5.0 > 4.30 */
    const uint32_t forced = bp_version();
    for (unsigned i = 1; i < g_air_n; i++) (void)bpw_rx_ctl(AESFH_CT_CFG_CHUNK, 2u, g_air[i], g_air_len[i]);
    CK(bp_version() == forced && g_ms.is_master,
       "★ C14-2 the in-flight older plan (v4.30) replaced the forced v%u.%u — the term went backwards",
       (unsigned)(forced >> 16), (unsigned)(forced & 0xFFFF));
}

/* A plan belongs to a channel net. Another channel's advert (a chance overlap of two hopping nets) is left alone — no
 * mastership, no push, no mismatch — and a blob for another net is refused whole; a pairing handover is the one exception
 * (the joiner is enrolled into the initiator's net, whatever channel it has selected). And mastership is read from the
 * advert's own field: a master whose selected channel's plan is older than its term still demotes a stale peer. */
static void t_other_net(void)
{
    const uint32_t mine = g_host_net;
    initiator_airs(3, 0);                         /* aired on net `mine` */
    side_t j = { 2, 40, 0 };
    g_host_net = mine + 16u;                      /* the joiner is on ANOTHER channel (25 kHz up, same Cc) */
    const uint32_t on0 = g_bpw_othernet, ap0 = g_bpw_applied;
    g_bpw_push_due = 0; g_bpw_mismatch = 0;
    joiner_hears(j, 0);                           /* not a pairing: an ordinary advert + push from another net */
    CK(g_bpw_othernet > on0 && g_bpw_applied == ap0 && g_bp_term == 2u && g_bp_seq == 40u && g_ms.master_id == 0xFFFFu,
       "★ another channel's advert + plan are left alone (other-net +%u, applied +%u, v%u.%u)",
       g_bpw_othernet - on0, g_bpw_applied - ap0, g_bp_term, g_bp_seq);
    CK(g_ms.term == 2u && !g_bpw_push_due && !g_bpw_mismatch, "★ ...no mastership, push or mismatch from it (term %u)", g_ms.term);
    joiner_hears(j, 1);                           /* the same airing as a PAIRING handover: enrolled whatever its channel */
    CK(plan_is(430000u) && g_plan_arrived == 1 && g_bp_term == 4u && g_bp_seq == 0u,
       "★ a pairing handover is taken across channels (arrived %d, v%u.%u)", g_plan_arrived, g_bp_term, g_bp_seq);
    g_host_net = mine;
    /* mastership's own field: the master's plan for this channel is v3.7, its term 9 — a slave at term 4 follows the TERM */
    side_t m = { 3, 7, 1 }; set_side(m, INIT_ID & 0xFFFFu, 0); g_ms.term = 9u; g_ms.term_heard = 9u;
    g_air_n = 0; g_capture = 1; CK(bpw_advert_to(0x100u) == 1, "advert built"); g_capture = 0;   /* individual: the ARQ path captures */
    side_t sl = { 4, 1, 1 }; set_side(sl, 0x100u, 0); g_joining_src = 0u; g_ctlb_rx.src = INIT_ID;
    (void)bpw_rx_ctl(AESFH_CT_CFG_ADVERT, 2u, g_air[0], g_air_len[0]);
    CK(!g_ms.is_master && g_ms.master_id == (INIT_ID & 0xFFFFu), "★ a stale master steps down for the advert's MASTERSHIP term (master %u id %x)",
       g_ms.is_master, g_ms.master_id);
    CK(g_bp_term == 4u && g_bp_seq == 1u, "★ ...and its own plan's version is not touched by it (v%u.%u)", g_bp_term, g_bp_seq);
}

int main(void)
{
    for (unsigned i = 0; i < 32; i++) g_hseed[i] = (uint8_t)(0x5A ^ i);
    t_refused_newer_initiator();
    t_refused_older_initiator();
    t_refused_not_pairing();
    t_good(2);
    t_good(9);
    t_flags_carried();
    t_undo_restores();
    t_failed_handover_aborts(); t_handover_owns_arq(); t_handover_starts_clear(); t_third_advert(); t_push_rechecks_counter(); t_advert_term_not_ahead_of_plan(); t_complete_rechecks_version(); t_other_net();
    printf("bpwrxhost: %s (%d failure%s)\n", fails ? "FAIL" : "PASS", fails, fails == 1 ? "" : "s");
    return fails ? 1 : 0;
}

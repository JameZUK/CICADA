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
/* #114: the per-channel store (bandplan_chan.inc.c), the channel lookup (channels.inc.c) and the take's own Cc
 * (pair_wire.inc.c), recorded — the filing decision is bandplan_wire's, tested here; the lookup's rule is channels.inc.c's
 * (settingsstorehost proves it), mirrored below over a table */
static int      g_bpc_slot = 0;
static uint32_t g_bps_savefail, g_bps_saves;
static int      g_put_slot = -1, g_put_n; static uint16_t g_put_term, g_put_seq;
static int bpc_put(int slot, const bandplan_t *bp, uint16_t term, uint16_t seq)
{ (void)bp; g_put_slot = slot; g_put_n++; g_put_term = term; g_put_seq = seq; return 1; }
/* the radio's mastership record (bandplan_chan.inc.c), recorded: #119 proves a step-down reaches it */
static int g_ms_writes; static uint16_t g_ms_wr_term; static uint8_t g_ms_wr_master;
static int bps_write_ms(uint16_t t, uint8_t m){ g_ms_writes++; g_ms_wr_term = t; g_ms_wr_master = m; return 1; }
/* the channel's frequency and own Cc are hop_net()'s (g_host_net), as on target outside a pairing; during a take the radio's
 * Cc is the exchange's (g_host_net's) and pair_keep_cc() gives the channel's own (g_host_take_cc, when set) */
#define g_chan_khz (g_host_net >> 4)
static uint8_t  g_host_take_cc;                 /* 0 = not in a take; else the channel's own Cc while the take has Cc 1 */
static uint32_t g_host_net;                     /* (defined below, with hop_net) */
static uint8_t  pair_keep_cc(void){ return g_host_take_cc ? g_host_take_cc : (uint8_t)(g_host_net & 0x0Fu); }
typedef struct { uint8_t pending, plan_owed; } pair_pend;
static pair_pend g_pend;
static int pair_pend_defer_plan(pair_pend *p){ if (!p->pending) return 0; p->plan_owed = 1; return 1; }
static uint32_t g_host_chan_net[8]; static int g_host_nchan;   /* slot -> its net; 0 = no channel */
static int chan_slot_for_net(uint32_t net, int prefer)
{
    if (prefer >= 0 && prefer < g_host_nchan && g_host_chan_net[prefer] == net) return prefer;
    for (int s = 0; s < g_host_nchan; s++) if (g_host_chan_net[s] == net) return s;
    return prefer;
}

/* ---- the transport and the rest of the TU, stubbed: they record, they decide nothing ---- */
static uint8_t  g_hseed[32];
/* rtc_hop.inc.c ckey(): the channel key (aesfh_chan_key(root, key_net())). This host is one channel, so the key it seals
 * and opens under is the root itself — the per-channel derivation is crypto-core's (test_interop) and its wiring is
 * check_hop_slot's. */
static const uint8_t *ckey(void){ return g_hseed; }
static uint32_t g_host_net = (440000u << 4) | 1u;   /* voice.inc.c hop_net(): the selected channel's net (kHz << 4 | Cc) */
static uint32_t hop_net(void){ return g_host_net; }
/* bandplan_store.inc.c bp_blob_of: the channel net (LE), then bp_serialise_of — the bytes the digest covers; of a given plan
 * (the live one, or a master's draft on its Send to Net, #111) */
static uint32_t bp_blob_of(const bandplan_t *p, uint8_t *out, uint32_t max){
    if(max < 4u) return 0u;
    const uint32_t net = hop_net(); out[0] = (uint8_t)net; out[1] = (uint8_t)(net >> 8); out[2] = (uint8_t)(net >> 16); out[3] = (uint8_t)(net >> 24);
    return 4u + bp_serialise_of(p, out + 4u, max - 4u);
}
static uint32_t bp_blob(uint8_t *out, uint32_t max){ return bp_blob_of(&g_bp, out, max); }
static uint32_t g_dmr_tg = 1, g_dmr_id = 0x100;
static uint32_t k_ticks, g_menu_ms;
static int      g_hop_mode;
static uint32_t g_fh_last_ctr;   /* the service's landing guard (mode_dmr.inc.c): an adoption must invalidate it */
static struct { uint32_t src; } g_ctlb_rx;
#define CTLB_UPTO_POLICY 0u
static int g_refuse_calls, g_plan_refused, g_plan_arrived;
static void ctlb_resp_refuse(void){ g_refuse_calls++; }
static int g_capture; static void air_capture(const uint8_t *m, unsigned n);
static uint32_t g_arq_to; static unsigned g_arq_n; static uint8_t g_arq_type;   /* the last individual send (#155) */
static int  ctlb_send_arq_upto(const uint8_t *m, unsigned n, uint32_t to, uint8_t upto){ (void)upto; g_arq_to = to; g_arq_n++; g_arq_type = m[0];
    if (g_capture) air_capture(m, n); return 1; }
/* the group sends (the registry's pages, a grant) are recorded by type, in order */
static uint8_t g_grp_type[16]; static unsigned g_grp_n; static uint8_t g_grp_msg[4][AESFH_CTRL_MAX]; static unsigned g_grp_len[4];
static int g_grp_fail;   /* 1 = the group send fails (no airing) */
static int  ctlb_tx_message(const uint8_t *m, unsigned n, uint32_t tg, uint32_t id, int g){ (void)tg;(void)id;(void)g;
    if (g_grp_fail) return 0;
    if (g_grp_n < 4u) { memcpy(g_grp_msg[g_grp_n], m, n); g_grp_len[g_grp_n] = n; }
    if (g_grp_n < 16u) g_grp_type[g_grp_n] = m[0];
    g_grp_n++; return 1; }
/* a one-shot message aired twice (#176, ctl_burst_tx.inc.c: same N(S), the second airing fresh parity — ctlbursttxhost proves
 * the airings): recorded as ONE group send, marked twice, so the send order reads as before */
static uint8_t g_grp_twice[16];
static int  ctlb_tx_message_twice(const uint8_t *m, unsigned n, uint32_t tg, uint32_t id, int g){
    const unsigned i = g_grp_n; const int r = ctlb_tx_message(m, n, tg, id, g);
    if (r && i < 16u) g_grp_twice[i] = 1u; return r; }
static int  ctlb_key_begin(void){ return 1; }
static void ctlb_key_end(void){}
static uint32_t g_joining_src;                           /* 0 = not in a pairing as joiner */
static int  pair_joining_from(uint32_t src){ return g_joining_src && src == g_joining_src; }
static void pair_plan_refused(void){ g_plan_refused++; }
static void pair_plan_arrived(int saved){ (void)saved; g_plan_arrived++; }
enum { UI_INFO, UI_WARN };
static unsigned g_warns_n; static void ui_notify(int lvl, const char *s){ (void)s; if (lvl == UI_WARN) g_warns_n++; }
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
/* ---- the member registry (net_reg.inc.c, real) over a one-object store; the identity it belongs to, as net_ident's ---- */
#include "registry.h"
#define NV_MAX  264u
#define NV_NOBJ 38u
#define NVO_REG 37u
static struct { uint32_t dmr_id, kcv; uint16_t idx; uint8_t valid, granted, reg; } g_nid;
static void nid_note_registry(void){ g_nid.reg = 1u; }
static uint8_t g_store[300]; static uint32_t g_store_len; static unsigned g_store_puts;
static int nvs_get(uint32_t id, uint32_t ver, void *d, uint32_t n){ (void)ver; if (id != NVO_REG || g_store_len != n) return 0; memcpy(d, g_store, n); return 1; }
static int nvs_put(uint32_t id, uint32_t ver, const void *src, uint32_t n){ (void)ver; if (id != NVO_REG || n > sizeof g_store) return 0; memcpy(g_store, src, n); g_store_len = n; g_store_puts++; return 1; }
static uint32_t dfu_crc32(const uint8_t *d, uint32_t n){ uint32_t c = 0x811C9DC5u; while (n--) c = (c ^ *d++) * 16777619u; return c; }
static uint32_t pb_dmrid_for_idx(uint16_t idx){ (void)idx; return 0u; }
static int pb_entry_at(unsigned i, uint16_t *idx, uint32_t *id){ (void)i; (void)idx; (void)id; return 0; }   /* an empty roster */
static uint32_t pb_idx_end(void){ return 0u; }
static const char *pb_name_for_dmrid(uint32_t id){ (void)id; return 0; }
static void puthex32(uint32_t v){ (void)v; }
static uint32_t seed_kcv(const uint8_t s[32]){ return dfu_crc32(s, 32u); }
static int radio_cfg_stored_seed_differs(void){ return 0; }   /* radio_cfg.inc.c: the key in use is the stored one */
#include "net_reg.inc.c"
/* #179: the hop set changes under g_bus (re-entrant on the radio): a depth and a count of takes here, so a test can see
 * the span was taken — and closed (depth back to 0) — around a hop-set change */
typedef struct { int n; unsigned takes; } k_mutex;
static k_mutex g_bus;
static void k_mutex_lock(k_mutex *m)   { m->n++; m->takes++; }
static void k_mutex_unlock(k_mutex *m) { m->n--; }
/* the one edit + the draft (plan_edit.inc.c, real — #111): Send to Net airs a held draft and installs it after the airing */
static uint32_t g_hop_ctr;
static int g_rid_busy; static int rid_busy(void){ return g_rid_busy; }
#include "plan_edit.inc.c"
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
    const unsigned tk0 = g_bus.takes;
    for (unsigned i = 0; i < g_air_n; i++)
        (void)bpw_rx_ctl(i == 0 ? AESFH_CT_CFG_ADVERT : AESFH_CT_CFG_CHUNK, 2u, g_air[i], g_air_len[i]);
    CK(plan_is(430000u) && g_hop_mode == 1, "C7 setup: the joiner did not adopt");
    CK(g_bus.n == 0 && g_bus.takes > tk0, "★ #179 the adoption took g_bus and let it go (depth %d, takes +%u)", g_bus.n, g_bus.takes - tk0);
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
    /* #141 a new pairing starts with no outcome: the last one's "delivered" (and a no-clock reason) cleared, nothing
     * aborted for it; one left running is stopped */
    g_bpw_ho = 2; g_bpw_ho_noclock = 1; g_arq_aborts = 0; bpw_pair_handover_new();
    CK(bpw_pair_handover_state() == 0 && g_bpw_ho_noclock == 0 && g_arq_aborts == 0,
       "★ #141 a new pairing kept the last handover's outcome (state %d noclock %u aborts %u)",
       bpw_pair_handover_state(), g_bpw_ho_noclock, g_arq_aborts);
    g_bpw_ho = 1; g_ctlb_arq.active = 1; g_arq_aborts = 0; bpw_pair_handover_new();
    CK(g_arq_aborts == 1 && g_bpw_ho == 0, "#141 a handover left running is not stopped by a new pairing (aborts %u)", g_arq_aborts);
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


/* ══ The member registry on the air, and a join's plan handover ══════════════════════════════════════════════════════ */
#define ID_A 0x2311A1u
#define ID_B 0x2311B2u
#define ID_C 0x2311C3u
#define ID_D 0x2311D4u
static void reg_as(uint16_t my_idx, uint32_t my_id, const uint32_t *ids, unsigned n, uint16_t next)
{
    memset(&g_nid, 0, sizeof g_nid); g_nid.valid = 1u; g_nid.kcv = seed_kcv(g_hseed); g_nid.idx = my_idx; g_nid.dmr_id = my_id;
    aesfh_reg_init(&g_nreg);
    for (unsigned i = 0; i < n; i++) (void)aesfh_reg_put(&g_nreg, (uint16_t)i, ids[i]);
    if (next > g_nreg.next) g_nreg.next = next;
    g_nreg_kcv = g_nid.kcv; g_nreg_have = 1u; g_nreg_peer = 0u; g_nreg_dirty = 0u; g_nreg_conflicts = 0u; g_nreg_merged = 0u;
}
/* a member hears the master's pages through the real bpw_rx_ctl: a new member is merged; a page that disagrees is a
 * conflict, reported and merged NOT AT ALL */
static void t_reg_wire(void)
{
    static const uint32_t M3[] = { ID_A, ID_B, ID_C };
    reg_as(0u, ID_A, M3, 3u, 3u);
    g_grp_n = 0u;
    CK(bpw_reg_send() == 1 && g_grp_n == 1u && g_grp_type[0] == AESFH_CT_CFG_REG, "the master's registry is one CFG_REG page (%u sent)", g_grp_n);
    uint8_t page[AESFH_CTRL_MAX]; unsigned plen = g_grp_len[0]; memcpy(page, g_grp_msg[0], plen);
    { static const uint32_t M2[] = { ID_A, ID_B }; reg_as(1u, ID_B, M2, 2u, 2u); }
    (void)bpw_rx_ctl(AESFH_CT_CFG_REG, 0u, page, plen);
    CK(g_nreg.n == 3u && aesfh_reg_id(&g_nreg, 2u) == ID_C && g_nreg.next == 3u && g_nreg_dirty == 1u,
       "★ a member merges the new member from the master's page (n %u next %u)", g_nreg.n, g_nreg.next);
    { unsigned p0 = g_store_puts; g_tx_active = 0; nreg_service();
      CK(g_store_puts == p0 + 1u && !g_nreg_dirty, "★ ...and stores it on the next quiet pass"); }
    { static const uint32_t MX[] = { ID_A, ID_B, ID_D }; reg_as(1u, ID_B, MX, 3u, 3u); }   /* another master gave 2 to D */
    { unsigned w0 = g_warns_n;
      (void)bpw_rx_ctl(AESFH_CT_CFG_REG, 0u, page, plen);
      CK(g_nreg_conflicts == 1u && g_nreg_conf.kind == AESFH_REG_C_IDX && aesfh_reg_id(&g_nreg, 2u) == ID_D && g_nreg.n == 3u
         && g_warns_n == w0 + 1u && !g_nreg_dirty,
         "★ two masters' registries that disagree: REPORTED (conflicts %u, on the screen) and nothing merged (idx 2 = %06x)",
         g_nreg_conflicts, aesfh_reg_id(&g_nreg, 2u)); }
    /* a net of 13: two pages, each merged as it comes, in any order */
    { uint32_t big[13]; for (unsigned i = 0; i < 13u; i++) big[i] = 0x231000u + 0x101u * (i + 1u);
      reg_as(0u, big[0], big, 13u, 13u); g_grp_n = 0u;
      CK(bpw_reg_send() == 1 && g_grp_n == 2u, "13 members: two pages (%u)", g_grp_n);
      uint8_t p2[2][AESFH_CTRL_MAX]; unsigned l2[2] = { g_grp_len[0], g_grp_len[1] }; memcpy(p2[0], g_grp_msg[0], l2[0]); memcpy(p2[1], g_grp_msg[1], l2[1]);
      reg_as(1u, big[1], big, 2u, 2u);
      (void)bpw_rx_ctl(AESFH_CT_CFG_REG, 0u, p2[1], l2[1]); (void)bpw_rx_ctl(AESFH_CT_CFG_REG, 0u, p2[0], l2[0]);
      CK(g_nreg.n == 13u && g_nreg.next == 13u && aesfh_reg_id(&g_nreg, 12u) == big[12], "★ both pages merged, last first (n %u)", g_nreg.n); }
}
/* the registry travels with mastership: every grant airing sends it FIRST */
static void t_grant_carries_registry(void)
{
    static const uint32_t M3[] = { ID_A, ID_B, ID_C };
    side_t s = { 3, 1, 1 }; set_side(s, (uint16_t)ID_A, 0);
    reg_as(0u, ID_A, M3, 3u, 3u);
    CK(ms_grant(&g_ms, (uint16_t)ID_B, k_ticks) == MS_NOTHING, "grant set up");
    bpw_grant_arm((uint16_t)ID_B); g_bpw_pair_next = 0u; g_grp_n = 0u;
    bpw_service(g_menu_ms);
    CK(g_grp_n == 2u && g_grp_type[0] == AESFH_CT_CFG_REG && g_grp_type[1] == AESFH_CT_CFG_GRANT,
       "★ a grant airs the registry first, then the grant (%u sent: %02x %02x)", g_grp_n, g_grp_type[0], g_grp_type[1]);
    g_bpw_grant_due = 0u; g_ms.ho_pending = 0u;
}
/* a join's plan handover: the master's plan, to the joiner, WITHOUT a new term or a save; the joiner adopts it and the
 * master's term */
static void t_join_push(void)
{
    side_t s = { 5, 9, 1 }; set_side(s, INIT_ID & 0xFFFFu, 0);
    const int saves0 = g_saves; const uint16_t term0 = g_ms.term; const uint32_t ver0 = bp_version();
    CK(bpw_join_push(0x100u) == 1, "the join's handover starts");
    CK(g_ms.term == term0 && g_ms.is_master && bp_version() == ver0 && g_saves == saves0,
       "★ the inviter's handover seizes nothing: term %u (was %u), version %08x (was %08x), saves +%d",
       g_ms.term, term0, bp_version(), ver0, g_saves - saves0);
    CK(g_bpw_pair_due == 1u && g_bpw_pair_peer == 0x100u && g_bpw_ho == 1u, "addressed to the joiner, under the handover's ARQ");
    g_air_n = 0; g_capture = 1; g_bpw_pair_next = 0u; bpw_service(g_menu_ms); g_capture = 0;
    CK(g_air_n == 3u, "advert + two chunks to the joiner (%u)", g_air_n);
    side_t j = { 1, 2, 0 }; joiner_hears(j, 1);
    CK(g_plan_arrived == 1 && plan_is(430000u) && g_ms.term == 5u && !g_ms.is_master && g_ms.master_id == (INIT_ID & 0xFFFFu),
       "★ the joiner adopts the master's plan at its term, as a slave of it (term %u master %04x)", g_ms.term, g_ms.master_id);
    bpw_pair_handover_abort();
}
/* the send after a join goes to the group when due, with or without a hop plan */
static void t_reg_bcast(void)
{
    static const uint32_t M2[] = { ID_A, ID_B };
    reg_as(0u, ID_A, M2, 2u, 2u);
    memset(&g_bp, 0, sizeof g_bp);                       /* no hop plan at all */
    g_bpw_ho = 0u; g_bpw_pair_due = 0u; g_bpw_grant_due = 0u;
    nreg_bcast_soon(1000u, 0u, 0x2310AAu); g_grp_n = 0u; g_arq_n = 0u; g_arq_to = 0u;
    bpw_service(g_menu_ms);
    CK(g_grp_n == 0u && g_arq_n == 0u, "not before it is due");
    g_menu_ms += 1000u; bpw_service(g_menu_ms);
    CK(g_grp_n == 1u && g_grp_type[0] == AESFH_CT_CFG_REG, "★ due: the registry goes to the net, with no hop plan (%u)", g_grp_n);
    CK(g_arq_n == 1u && g_arq_to == 0x2310AAu && g_arq_type == AESFH_CT_CFG_REG && g_nreg_bcast_to == 0u,
       "★ #155 ...and to the joiner itself, under the ARQ, once (sends %u to %06x)", g_arq_n, g_arq_to);
    g_menu_ms += NREG_BCAST_GAP_MS; bpw_service(g_menu_ms); bpw_service(g_menu_ms + NREG_BCAST_GAP_MS);
    CK(g_grp_n == NREG_BCAST_TRIES && g_arq_n == 1u, "twice in all to the net, once to the joiner (%u, %u)", g_grp_n, g_arq_n);
    /* `plan net send`: the net only — no joiner named, none sent under the ARQ */
    nreg_bcast_soon(0u, 1u, 0u); g_grp_n = 0u; g_arq_n = 0u; bpw_service(g_menu_ms + 2u * NREG_BCAST_GAP_MS);
    CK(g_grp_n == 1u && g_arq_n == 0u, "#155 a send with no joiner: the net only (%u, %u)", g_grp_n, g_arq_n);
}


/* #114 (operator 2026-12-02 "Same freq + CC channel"): a pairing's plan is filed on the joiner's channel of the
 * advertiser's frequency + colour code — the channel's OWN Cc, which the advert carries through the pairing take (the
 * take sets the exchange's Cc 1: hop_net() here, g_host_net) — while the channel in use keeps the plan it hopped. */
static void t_join_files_by_net(void)
{
    const uint32_t master_net = (440000u << 4) | 2u;     /* the master's channel: 440.000 MHz, Cc 2 */
    side_t j = { 2, 40, 1 };
    /* the joiner: in use slot 0 = 145.500 Cc 1; slot 3 = 440.000 Cc 1 (the take's Cc: a decoy); slot 5 = 440.000 Cc 2 */
    g_host_nchan = 6; for (int i = 0; i < 8; i++) g_host_chan_net[i] = 0u;
    g_host_chan_net[0] = (145500u << 4) | 1u; g_host_chan_net[3] = (440000u << 4) | 1u; g_host_chan_net[5] = master_net;
    g_bpc_slot = 0; g_pend.pending = 0; g_put_n = 0; g_put_slot = -1;
    { uint32_t fo0 = g_bpw_filed_other;
      g_host_take_cc = 2u; initiator_airs(3, 0); g_host_take_cc = 0u;
      const uint16_t it = g_bp_term, is = g_bp_seq;            /* the initiator's (bp_force_master) version */
      joiner_hears(j, 1);
      CK(g_put_n == 1 && g_put_slot == 5 && g_put_term == it && g_put_seq == is,
         "★ #114 the net's plan filed on the joiner's 440.000 Cc 2 channel (slot %d, %u.%u; want 5, %u.%u)", g_put_slot,
         g_put_term, g_put_seq, it, is);
      CK(g_saves == 0 && g_bp_term == 2u && g_bp_seq == 40u && g_bpw_filed_other == fo0 + 1u,
         "★ #114 the channel in use keeps its own plan (saves %d, live %u.%u, filed-other +%u)", g_saves, g_bp_term, g_bp_seq,
         g_bpw_filed_other - fo0);
      CK(g_plan_arrived == 1, "#114 the wizard still hears the plan arrived"); }
    /* the channel in use IS of the master's net: filed there, as before */
    g_host_chan_net[0] = master_net; g_put_n = 0;
    g_host_take_cc = 2u; initiator_airs(3, 0); g_host_take_cc = 0u; joiner_hears(j, 1);
    CK(g_saves == 1 && g_put_n == 0, "#114 the channel in use of the master's net takes it (saves %d puts %d)", g_saves, g_put_n);
    /* no channel of that net here: the channel in use, as before */
    g_host_chan_net[0] = (145500u << 4) | 1u; g_host_chan_net[5] = 0u; g_put_n = 0;
    g_host_take_cc = 2u; initiator_airs(3, 0); g_host_take_cc = 0u; joiner_hears(j, 1);
    CK(g_saves == 1 && g_put_n == 0, "#114 no channel of the net: the channel in use (saves %d puts %d)", g_saves, g_put_n);
    /* a pairing awaiting its decision: held, committed by the confirm, dropped by an undo */
    g_host_chan_net[5] = master_net; g_put_n = 0; g_pend.pending = 1; g_pend.plan_owed = 0;
    g_host_take_cc = 2u; initiator_airs(3, 0); g_host_take_cc = 0u; joiner_hears(j, 1);
    CK(g_put_n == 0 && g_bpw_filed.held && g_pend.plan_owed, "★ #114 pending: held, not written (puts %d held %u owed %u)",
       g_put_n, g_bpw_filed.held, g_pend.plan_owed);
    CK(bpw_pair_plan_commit() == 1 && g_put_n == 1 && g_put_slot == 5 && !g_bpw_filed.held && g_saves == 0,
       "★ #114 the confirm files it on slot 5 (puts %d slot %d saves %d)", g_put_n, g_put_slot, g_saves);
    g_put_n = 0; g_host_take_cc = 2u; initiator_airs(3, 0); g_host_take_cc = 0u; joiner_hears(j, 1);
    bpw_pair_restore();
    CK(!g_bpw_filed.held && bpw_pair_plan_commit() == 1 && g_put_n == 0 && g_saves == 1,
       "★ #114 an undo drops the held plan (held %u puts %d)", g_bpw_filed.held, g_put_n);
    g_pend.pending = 0; g_host_nchan = 0; g_bpc_slot = 0;
}

/* ══ Mastership handover faults found on hardware 2026-12-03 (#118-#120) ═════════════════════════════════════════════ */
/* the grant a master airs to `to`, captured at the transport (the registry page goes first) */
static unsigned grant_airs(uint16_t to, uint8_t *out)
{
    static const uint32_t M3[] = { ID_A, ID_B, ID_C };
    side_t s = { 3, 1, 1 }; set_side(s, (uint16_t)ID_A, 0);
    reg_as(0u, ID_A, M3, 3u, 3u);
    CK(ms_grant(&g_ms, to, k_ticks) == MS_NOTHING, "grant set up");
    bpw_grant_arm(to); g_bpw_pair_next = 0u; g_grp_n = 0u;
    bpw_service(g_menu_ms);
    unsigned n = 0;
    for (unsigned i = 0; i < g_grp_n && i < 4u; i++)
        if (g_grp_type[i] == AESFH_CT_CFG_GRANT) { memcpy(out, g_grp_msg[i], g_grp_len[i]); n = g_grp_len[i]; }
    g_bpw_grant_due = 0u; g_ms.ho_pending = 0u;
    CK(n != 0u, "the grant was aired");
    return n;
}
/* #118: a radio with no plan on its channel refuses a grant to it (it could never assert), and says so; with a plan it
 * takes it (the non-firing case) */
static void t_grant_needs_plan(void)
{
    uint8_t g[AESFH_CTRL_MAX]; const unsigned gl = grant_airs((uint16_t)ID_B, g);
    g_pend.pending = 0;
    side_t b = { 3, 1, 0 }; set_side(b, (uint16_t)ID_B, 0);            /* a plan of six ranges */
    uint32_t np0 = g_bpw_grant_noplan;
    (void)bpw_rx_ctl(AESFH_CT_CFG_GRANT, 0u, g, gl);
    CK(g_ms.is_master && g_bpw_grant_noplan == np0, "#118 with a plan the grant is taken (master %u, noplan +%u)",
       g_ms.is_master, g_bpw_grant_noplan - np0);
    set_side(b, (uint16_t)ID_B, 0); memset(&g_bp, 0, sizeof g_bp);   /* the same radio with no plan on its channel */
    const unsigned w0 = g_warns_n; const int s0 = g_saves;
    (void)bpw_rx_ctl(AESFH_CT_CFG_GRANT, 0u, g, gl);
    CK(!g_ms.is_master && g_ms.term == 3u && g_saves == s0,
       "★ #118 a grant to a radio with no plan is refused: master %u term %u saves +%d", g_ms.is_master, g_ms.term, g_saves - s0);
    CK(g_bpw_grant_noplan == np0 + 1u && g_warns_n == w0 + 1u, "★ #118 ...and said (noplan +%u, warnings +%u)",
       g_bpw_grant_noplan - np0, g_warns_n - w0);
    /* a grant to ANOTHER radio is no business of a planless one: no refusal counted */
    set_side(b, (uint16_t)ID_C, 0); memset(&g_bp, 0, sizeof g_bp);
    (void)bpw_rx_ctl(AESFH_CT_CFG_GRANT, 0u, g, gl);
    CK(g_bpw_grant_noplan == np0 + 1u, "#118 a grant to another radio is not refused here (noplan +%u)", g_bpw_grant_noplan - np0);
}
/* the advert a master at `term` airs (captured), naming `master` as the net's master */
static void advert_airs(int term, uint16_t master)
{
    side_t m = { term, 1, 1 }; set_side(m, INIT_ID & 0xFFFFu, 0);
    g_ms.master_id = master; g_ms.is_master = (master == (INIT_ID & 0xFFFFu)) ? 1u : 0u;
    g_bp.r[5].base_kHz = 470000u;                                     /* an edit the hearer does not have */
    g_air_n = 0; g_capture = 1;
    CK(bpw_advert_to(0x100u) == 1, "advert built"); CK(bpw_push_to(0x100u) == 1, "push built");
    g_capture = 0;
}
static void hearer(int term, int seq, int master)
{
    side_t h = { term, seq, master }; set_side(h, 0x100u, 0);
    g_bpw_pair_adopt = 0; g_bpw_pair_refused = 0; g_bpw_have = 0; g_joining_src = 0u; g_ctlb_rx.src = INIT_ID;
    g_bpw_push_due = 0; g_pend.pending = 0;
    g_bpw_adv_seen_ver = 0u; g_bpw_adv_seen_dig = 0u;   /* a hearer that has judged no advert yet (#175) */
}
/* #119: a master that hears a higher term steps down AND saves it at once — what a reload (or a reboot) reads back is a
 * slave, before the new master's plan has arrived */
static void t_stepdown_saved(void)
{
    advert_airs(4, INIT_ID & 0xFFFFu);
    hearer(3, 5, 1); g_ms_writes = 0;
    (void)bpw_rx_ctl(AESFH_CT_CFG_ADVERT, 2u, g_air[0], g_air_len[0]);
    CK(!g_ms.is_master, "the advert demotes (RAM)");
    CK(g_ms_writes == 1 && g_ms_wr_master == 0u && g_ms_wr_term == 3u,
       "★ #119 the step-down is saved at once: writes %d, saved master %u term %u (want 1, 0, 3 — the term held)",
       g_ms_writes, g_ms_wr_master, g_ms_wr_term);
    ms_init(&g_ms, 0x100u, g_ms_wr_term, g_ms_wr_master);              /* the teardown's `plan load stored` / a reboot */
    CK(!g_ms.is_master, "★ #119 a reload before the plan arrives brings it back a SLAVE (master %u)", g_ms.is_master);
    /* not firing: a slave hearing the same advert has nothing to save; a pairing awaiting its answer saves nothing */
    hearer(3, 5, 0); g_ms_writes = 0;
    (void)bpw_rx_ctl(AESFH_CT_CFG_ADVERT, 2u, g_air[0], g_air_len[0]);
    CK(g_ms_writes == 0, "#119 a slave's advert writes nothing (writes %d)", g_ms_writes);
    hearer(3, 5, 1); g_ms_writes = 0; g_pend.pending = 1;
    (void)bpw_rx_ctl(AESFH_CT_CFG_ADVERT, 2u, g_air[0], g_air_len[0]);
    CK(!g_ms.is_master && g_ms_writes == 0, "#119 a pending pairing persists nothing (writes %d)", g_ms_writes);
    g_pend.pending = 0;
}
/* #120: a radio that is master when another master's higher-term plan completes (its step-down lost: the advert missed,
 * or a reload before #119) is demoted by the adoption — never saved master at the other's term */
static void t_adopt_demotes(void)
{
    advert_airs(4, INIT_ID & 0xFFFFu);
    hearer(3, 20, 1);
    (void)bpw_rx_ctl(AESFH_CT_CFG_ADVERT, 2u, g_air[0], g_air_len[0]);   /* expects the blob (and demotes) */
    ms_init(&g_ms, 0x100u, 3u, 1u);                                     /* ...then the step-down is lost: master again */
    for (unsigned i = 1; i < g_air_n; i++) (void)bpw_rx_ctl(AESFH_CT_CFG_CHUNK, 2u, g_air[i], g_air_len[i]);
    CK(g_bp_term == 4u && g_ms.term == 4u, "the T4 plan was adopted (plan %u, term %u)", g_bp_term, g_ms.term);
    CK(!g_ms.is_master && g_ms.master_id == (INIT_ID & 0xFFFFu),
       "★ #120 adopting another master's higher-term plan demotes (master %u, id %04x) — not two masters at T4",
       g_ms.is_master, g_ms.master_id);
    /* not firing: a plan whose advert names THIS radio as master, and one naming nobody, leave a master master */
    advert_airs(4, 0x100u);
    hearer(3, 20, 1);
    (void)bpw_rx_ctl(AESFH_CT_CFG_ADVERT, 2u, g_air[0], g_air_len[0]);
    for (unsigned i = 1; i < g_air_n; i++) (void)bpw_rx_ctl(AESFH_CT_CFG_CHUNK, 2u, g_air[i], g_air_len[i]);
    CK(g_ms.is_master && g_ms.term == 4u, "#120 a plan naming this radio master leaves it master (master %u term %u)",
       g_ms.is_master, g_ms.term);
    advert_airs(4, 0xFFFFu);
    hearer(3, 20, 1);
    (void)bpw_rx_ctl(AESFH_CT_CFG_ADVERT, 2u, g_air[0], g_air_len[0]);
    for (unsigned i = 1; i < g_air_n; i++) (void)bpw_rx_ctl(AESFH_CT_CFG_CHUNK, 2u, g_air[i], g_air_len[i]);
    CK(g_ms.is_master, "#120 a plan naming no master demotes no one (master %u)", g_ms.is_master);
}

/* #111: Send to Net from a master in a net airs its DRAFT on the plan the slaves hop — under the version it then saves —
 * and only after that airing does the master switch; a slave hearing it adopts the draft. A failed airing switches nothing
 * and keeps the draft. A channel with no plan yet: its first plan is a draft too, and the empty-plan return still sends it.
 * Mutants: BPW_FAULT_DRAFT_NOT_INSTALLED, BPW_FAULT_FIRST_DRAFT_STUCK. */
static void send_ready(void)
{
    g_bpw_net_due = 0u; g_bpw_ho = 0; g_bpw_pair_due = 0; g_bpw_grant_due = 0; g_bpw_adv_due = 0; g_pend.pending = 0;
    g_grp_n = 0u; g_grp_fail = 0; g_saves = 0; g_warns_n = 0; g_bpc_slot = 0;
    memset(&g_bp_draft, 0, sizeof g_bp_draft); g_bp_drafts_sent = 0u;
}
static void t_send_draft(void)
{
    side_t m = { 3, 10, 1 };
    send_ready(); set_side(m, INIT_ID & 0xFFFFu, 0);
    CK(plan_edit(PLAN_ED_DEL, 5u, 0) == BP_OK, "the master deletes a range");
    CK(g_bp.n == 6u && plan_draft_held() && plan_shown()->n == 5u, "★ #111 it is a draft: the live plan keeps 6 ranges (%u)", g_bp.n);
    CK(bpw_net_request() == 1, "Send to Net requested");
    const unsigned tk0 = g_bus.takes;
    bpw_service(g_menu_ms);
    CK(g_bus.n == 0 && g_bus.takes > tk0, "★ #179 Send to Net's install took g_bus and let it go (depth %d, takes +%u)", g_bus.n, g_bus.takes - tk0);
    CK(g_grp_n == 3u && g_grp_type[0] == AESFH_CT_CFG_ADVERT && g_grp_type[1] == AESFH_CT_CFG_CHUNK && g_grp_type[2] == AESFH_CT_CFG_CHUNK,
       "★ #111 the draft aired: advert + 2 chunks (%u sends)", g_grp_n);
    CK(g_bp.n == 5u && g_bp_term == 3u && g_bp_seq == 11u && !plan_draft_held() && g_bp_drafts_sent == 1u,
       "★ #111 ...and only then the master switched to it, as v%u.%u (want 3.11, n %u)", g_bp_term, g_bp_seq, g_bp.n);
    CK(g_saves == 1 && g_hop_ctr == 0u && g_fh_last_ctr == 0xFFFFFFFFu && g_bpw_net_due == 0u, "★ #111 saved once and re-landed (saves %d)", g_saves);
    /* the slave, still on the plan the master hopped until the airing, hears it */
    unsigned n = g_grp_n; uint8_t msg[3][AESFH_CTRL_MAX]; unsigned len[3];
    for (unsigned i = 0; i < n && i < 3u; i++) { memcpy(msg[i], g_grp_msg[i], g_grp_len[i]); len[i] = g_grp_len[i]; }
    hearer(3, 10, 0);
    for (unsigned i = 0; i < n && i < 3u; i++) (void)bpw_rx_ctl(i == 0 ? AESFH_CT_CFG_ADVERT : AESFH_CT_CFG_CHUNK, 2u, msg[i], len[i]);
    CK(g_bp.n == 5u && g_bp_term == 3u && g_bp_seq == 11u,
       "★ #111 the slave adopts the draft at the version it aired under (n %u v%u.%u)", g_bp.n, g_bp_term, g_bp_seq);

    /* not firing: an airing that fails switches nothing, keeps the draft, and says so */
    send_ready(); set_side(m, INIT_ID & 0xFFFFu, 0);
    (void)plan_edit(PLAN_ED_DEL, 5u, 0); (void)bpw_net_request(); g_grp_fail = 1; bpw_service(g_menu_ms);
    CK(g_bp.n == 6u && g_bp_seq == 10u && plan_draft_held() && g_saves == 0 && g_warns_n == 1u,
       "★ #111 a failed airing leaves the master on the net's plan, the draft held (n %u seq %u saves %d warns %u)",
       g_bp.n, g_bp_seq, g_saves, g_warns_n);

    /* a pairing awaiting its answer: the send waits, still due, nothing aired */
    send_ready(); set_side(m, INIT_ID & 0xFFFFu, 0);
    (void)plan_edit(PLAN_ED_DEL, 5u, 0); (void)bpw_net_request(); g_pend.pending = 1; bpw_service(g_menu_ms);
    CK(g_grp_n == 0u && g_bpw_net_due && plan_draft_held() && g_bp.n == 6u, "#111 a pending pairing holds the send (still due)");
    g_pend.pending = 0;

    /* the first plan of a channel that has none: a draft, and the empty-plan return still sends it */
    send_ready(); set_side(m, INIT_ID & 0xFFFFu, 0); memset(&g_bp, 0, sizeof g_bp);
    const bp_range_t r = { 440000u, 25000u, 40u, 1u, 0u };
    CK(plan_edit(PLAN_ED_ADD, 0u, &r) == BP_OK && g_bp.n == 0u && plan_draft_held(), "the first plan is a draft");
    (void)bpw_net_request(); bpw_service(g_menu_ms);
    CK(g_grp_n >= 2u && g_bp.n == 1u && g_bp.r[0].base_kHz == 440000u && g_hop_mode == 1,
       "★ #111 the first plan of an empty channel is sent and installed (sends %u, n %u, hop %d)", g_grp_n, g_bp.n, g_hop_mode);
}

/* #175: a Send to Net's first chunk names its own plan, so a member that lost the advert's over still adopts the plan from
 * the chunks — through the advert's own handler (the net check included). The advert-and-chunks case is unchanged, and an
 * individual push (ARQ: a peer's older advert, the pairing handover) stays advert-first: its chunks alone are still dropped.
 * Mutants: BPW_FAULT_CHUNK_UNNAMED (the receiver ignores the announcement — what a v1.3.0 member does: it still adopts
 * with the advert, and loses the plan without it), BPW_FAULT_NAMED_ON_ARQ (an individual push's chunks change too),
 * BPW_FAULT_NAMED_AFTER_ADVERT (a chunk re-runs the handler for a blob whose advert was heard), BPW_FAULT_SEEN_BEFORE_NET
 * (another net's advert counts as this blob's). */
static void t_chunk_names_its_plan(void)
{
    side_t m = { 3, 10, 1 };
    uint8_t msg[3][AESFH_CTRL_MAX]; unsigned len[3], n;
    /* the master sends its live plan to the net: advert + chunks, the first chunk carrying the announcement */
    send_ready(); set_side(m, INIT_ID & 0xFFFFu, 0); g_bp.r[5].base_kHz = 470000u;   /* an edit the slaves do not have */
    CK(bpw_net_request() == 1, "Send to Net requested"); bpw_service(g_menu_ms);
    n = g_grp_n;
    CK(n == 3u && g_grp_type[0] == AESFH_CT_CFG_ADVERT && g_grp_type[1] == AESFH_CT_CFG_CHUNK && g_grp_type[2] == AESFH_CT_CFG_CHUNK,
       "#175 a 6-range plan is still advert + 2 chunks to the net (%u sends)", n);
    for (unsigned i = 0; i < n && i < 3u; i++) { memcpy(msg[i], g_grp_msg[i], g_grp_len[i]); len[i] = g_grp_len[i]; }

    /* firing: the advert's over lost — the chunks alone */
    hearer(3, 9, 0); g_bpw_ver = 0u; g_bpw_total = 0u;
    uint32_t named0 = g_bpw_named, adv0 = g_bpw_adv_rx;
    for (unsigned i = 1; i < n; i++) (void)bpw_rx_ctl(AESFH_CT_CFG_CHUNK, 2u, msg[i], len[i]);
    CK(g_bp_term == 3u && g_bp_seq == 10u && g_bp.r[5].base_kHz == 470000u,
       "★ #175 a member that lost the advert adopts the plan from the chunks (v%u.%u, r5 %u)", g_bp_term, g_bp_seq, g_bp.r[5].base_kHz);
    CK(g_bpw_named == named0 + 1u && g_bpw_adv_rx == adv0, "★ #175 named +%u (want +1), adverts +%u (want +0)",
       g_bpw_named - named0, g_bpw_adv_rx - adv0);
    CK(!g_ms.is_master && g_ms.master_id == (INIT_ID & 0xFFFFu), "#175 ...and follows the master the chunk named (master %04x)", g_ms.master_id);

    /* not firing: the advert heard — the chunk need not name anything */
    hearer(3, 9, 0); g_bpw_ver = 0u; g_bpw_total = 0u; named0 = g_bpw_named;
    for (unsigned i = 0; i < n; i++) (void)bpw_rx_ctl(i == 0 ? AESFH_CT_CFG_ADVERT : AESFH_CT_CFG_CHUNK, 2u, msg[i], len[i]);
    CK(g_bp_seq == 10u && g_bp.r[5].base_kHz == 470000u && g_bpw_named == named0,
       "#175 with its advert the plan is adopted as before, nothing named (seq %u, named +%u)", g_bp_seq, g_bpw_named - named0);
    /* not firing: a member that already holds the plan hears the advert (which names no blob for it) and its chunks — the
     * advert's handler has judged this blob, the chunk does not run it again */
    g_bpw_ver = 0u; g_bpw_total = 0u; g_bpw_have = 0; named0 = g_bpw_named; adv0 = g_bpw_adv_rx;
    for (unsigned i = 0; i < n; i++) (void)bpw_rx_ctl(i == 0 ? AESFH_CT_CFG_ADVERT : AESFH_CT_CFG_CHUNK, 2u, msg[i], len[i]);
    CK(g_bp_seq == 10u && g_bpw_adv_rx == adv0 + 1u && g_bpw_named == named0,
       "★ #175 a member holding the plan: its advert heard, the chunk named nothing (seq %u, adverts +%u, named +%u)",
       g_bp_seq, g_bpw_adv_rx - adv0, g_bpw_named - named0);

    /* the announcement is the advert's: another channel's plan, named by its chunk, is left alone */
    hearer(3, 9, 0); g_bpw_ver = 0u; g_bpw_total = 0u;
    const uint32_t net_keep = g_host_net; uint32_t other0 = g_bpw_othernet; g_host_net = (446000u << 4) | 1u;
    for (unsigned i = 1; i < n; i++) (void)bpw_rx_ctl(AESFH_CT_CFG_CHUNK, 2u, msg[i], len[i]);
    g_host_net = net_keep;
    CK(g_bp_seq == 9u && g_bp.r[5].base_kHz != 470000u && g_bpw_othernet == other0 + 1u,
       "★ #175 a chunk naming another channel's plan is not taken (seq %u, other-net +%u)", g_bp_seq, g_bpw_othernet - other0);

    /* another net's advert for a blob of the same version (two nets' versions can be equal) does not stand in for this net's
     * lost one: here the strongest case, the very same advert heard while on another channel net, then the chunks alone */
    hearer(3, 9, 0); g_bpw_ver = 0u; g_bpw_total = 0u; other0 = g_bpw_othernet; named0 = g_bpw_named;
    g_host_net = (446000u << 4) | 1u;
    (void)bpw_rx_ctl(AESFH_CT_CFG_ADVERT, 2u, msg[0], len[0]);
    g_host_net = net_keep;
    for (unsigned i = 1; i < n; i++) (void)bpw_rx_ctl(AESFH_CT_CFG_CHUNK, 2u, msg[i], len[i]);
    CK(g_bpw_othernet == other0 + 1u && g_bpw_named == named0 + 1u && g_bp_seq == 10u,
       "★ #175 another net's advert of the same version left this net's chunk to name its plan (other-net +%u, named +%u, seq %u)",
       g_bpw_othernet - other0, g_bpw_named - named0, g_bp_seq);

    /* an individual push (ARQ, advert first and resent until ACKed) is unchanged: its chunks alone name nothing */
    set_side(m, INIT_ID & 0xFFFFu, 0); g_bp.r[5].base_kHz = 470000u;
    g_air_n = 0; g_capture = 1; CK(bpw_push_to(0x100u) == 1, "individual push built"); g_capture = 0;
    hearer(3, 9, 0); g_bpw_ver = 0u; g_bpw_total = 0u; named0 = g_bpw_named;
    for (unsigned i = 0; i < g_air_n; i++) (void)bpw_rx_ctl(AESFH_CT_CFG_CHUNK, 2u, g_air[i], g_air_len[i]);
    CK(g_bp_seq == 9u && g_bpw_named == named0,
       "★ #175 an individual push's chunks changed: they named a plan with no advert (seq %u, named +%u)", g_bp_seq, g_bpw_named - named0);
}

/* #176: a Send to Net's chunks are aired twice (ctlb_tx_message_twice), its advert once; an individual push (ARQ) is not.
 * Mutant: BPW_FAULT_CHUNK_ONCE. */
static void t_chunk_aired_twice(void)
{
    side_t m = { 3, 10, 1 };
    send_ready(); set_side(m, INIT_ID & 0xFFFFu, 0); g_bp.r[5].base_kHz = 470000u;
    g_grp_n = 0u; memset(g_grp_twice, 0, sizeof g_grp_twice);
    CK(bpw_net_request() == 1, "Send to Net requested"); bpw_service(g_menu_ms);
    unsigned twice = 0u, chunks = 0u; int advert_once = 1;
    for (unsigned i = 0; i < g_grp_n && i < 16u; i++) {
        if (g_grp_type[i] == AESFH_CT_CFG_CHUNK) { chunks++; twice += g_grp_twice[i]; }
        if (g_grp_type[i] == AESFH_CT_CFG_ADVERT && g_grp_twice[i]) advert_once = 0;
    }
    CK(chunks == 2u && twice == chunks, "★ #176 every Send to Net chunk aired twice (%u of %u)", twice, chunks);
    CK(advert_once, "#176 the advert is aired once");
    const unsigned arq0 = g_arq_n, grp0 = g_grp_n;
    set_side(m, INIT_ID & 0xFFFFu, 0);
    CK(bpw_push_to(0x100u) == 1 && g_grp_n == grp0 && g_arq_n > arq0,
       "#176 an individual push stays ARQ, nothing on the group send (%u ARQ sends, %u group)", g_arq_n - arq0, g_grp_n - grp0);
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
    t_reg_wire(); t_grant_carries_registry(); t_join_push(); t_reg_bcast();
    t_join_files_by_net();
    t_grant_needs_plan(); t_stepdown_saved(); t_adopt_demotes();
    t_send_draft();
    t_chunk_names_its_plan();
    t_chunk_aired_twice();
    CK(g_bus.n == 0, "★ #179 every g_bus span closed (depth %d)", g_bus.n);
    printf("bpwrxhost: %s (%d failure%s)\n", fails ? "FAIL" : "PASS", fails, fails == 1 ? "" : "s");
    return fails ? 1 : 0;
}

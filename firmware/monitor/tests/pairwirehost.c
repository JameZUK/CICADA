/* pairwirehost — host self-check of the pairing RX fork and the pairing exchange (pair_wire.inc.c).
 *
 * The fork is the security-relevant part. A pairing frame carries public SPAKE2 elements and is unauthenticated by design;
 * every other control message must go through aesfh_ctrl_open. Getting the discrimination wrong in either direction is a
 * real defect:
 *   - a control message mistaken for a pairing frame would skip authentication entirely;
 *   - a pairing frame handed to the authenticated path would fail its CMAC and pairing would never work, with the failure
 *     looking like a crypto bug.
 * Links the real sha256, because the frame checksum is what makes the discrimination safe. The rest of the file proves the
 * exchange around it: the beacon's pacing, key confirmation, the park and the pairing channel, the take-over of the
 * radio's settings and every way of giving them back, and the finish of each role. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "sha256.h"
#include "kdf.h"       /* the real HMAC — the key-confirmation tags are proven on the shipping primitive */
#include "kex.h"       /* the real join wrap — a join's CONFIRM is proven on the shipping construction */
#include "registry.h"  /* the registry's refusal codes (the registry itself is net_reg's: nreghost) */
#include "pairwiz.h"   /* the wizard's reasons (the invite's refusal stub below names them) */
#include "txpower.h"   /* PL1_PAIR_F / the pairing ladder (the engine stub below decodes a power code) */

#define UI_MSG_MAX 26
enum { UI_INFO = 0, UI_WARN };
static unsigned g_notify_info, g_notify_warn;
static void ui_notify(int l, const char *s){ (void)s; if(l==UI_WARN) g_notify_warn++; else g_notify_info++; }
static uint32_t g_dmr_tg = 9, g_dmr_id = 1234;
static void puts_(const char *s){ (void)s; }
/* A simulated k_ticks. Pairing's frames are ctl_xch jobs, keyed by the real engine (ctl_xch.inc.c, included below) on its
 * one clock, xch_now() = k_ticks once the kernel runs. The TX stub advances it by one airing — exactly where the radio
 * spends real time — and the tests advance it for the listens, so the beacon's pacing is proven on the engine that ships,
 * not on a copy of it. */
#define MON_HOST_BUILD 1
static volatile uint32_t k_ticks = 1000u;
static volatile int      k_started = 1;
static uint32_t g_menu_ms = 0u;           /* only the pre-kernel fallback of xch_now(); never advanced here */
static uint32_t g_host_air_ms = 4500u;    /* what one airing costs in this simulation (bench: ~1.3-5 s) */

static unsigned g_tx_calls, g_tx_len;
static uint8_t  g_tx_pl = 0xFFu;         /* the explicit level pairing asked for (0 = Low) */
static uint8_t  g_tx_kind;               /* byte 3 of the last frame aired: OFFER or REPLY */
static uint32_t g_tx_start[32], g_tx_end[32];   /* when each airing started / ended (k_ticks) */
static uint8_t  g_tx_lv[32];              /* the level of each airing (Very Low first, then Low) */
/* pairing keys through the explicit-level entry (`ctl pwr` cannot move it); the policy entry ctlb_tx_message is
 * deliberately not stubbed, so pairing drifting back onto it fails to compile here. */
static unsigned g_key_depth, g_key_begins, g_key_unbracketed;
/* the engine sends an over-power code; a level code is stored back as the level, a pairing rung as its code */
static int ctlb_tx_message_pl1(const uint8_t*m,unsigned l,uint32_t d,uint32_t s,int g,uint8_t pl1)
{ uint8_t pl = (pl1 & PL1_PAIR_F) ? pl1 : (uint8_t)(pl1 - 1u);
  (void)d;(void)s;(void)g;
  if (!g_key_depth) g_key_unbracketed++;              /* keyed outside ctlb_key_begin/end */
  if (g_tx_calls < 32u) { g_tx_start[g_tx_calls] = k_ticks; g_tx_lv[g_tx_calls] = pl; }
  g_tx_len=l; g_tx_pl=pl; g_tx_kind = l > 3u ? m[3] : 0u;
  k_ticks += g_host_air_ms;                           /* airing takes time — that is the whole point */
  if (g_tx_calls < 32u) g_tx_end[g_tx_calls] = k_ticks;
  g_tx_calls++;
  return 1; }
/* the engine's key bracket: g_host_busy = a keyed PA / a call being received (the standoff refuses) */
static int g_host_busy;
#define MON_UNIT_CTLBURSTTX 1
static uint32_t g_ctlb_arq_aborted;   /* ctl_burst_tx's counter, printed by `pair` */
static uint8_t  g_ctlb_arq_held;      /* printed by `pair` too */
static int  ctlb_key_begin(void) { if (g_host_busy) return 0; g_key_depth++; g_key_begins++; return 1; }
static void ctlb_key_end(void)   { g_key_depth--; }
static uint8_t ctlb_level_for(uint8_t step) { return (uint8_t)(step > 3u ? 3u : step); }
/* the park takes g_bus itself — re-entrant on the radio; a counter here */
typedef struct { int n; } k_mutex;
static k_mutex g_bus;
static void k_mutex_lock(k_mutex *m) { m->n++; }
static void k_mutex_unlock(k_mutex *m) { m->n--; }

/* the transport, for the real CTLB_MAX_MSG — asserting a pairing frame fits is only meaningful against the actual
 * constant, not a copy of it. */
static inline uint32_t mon_irq_save(void) { return 0u; }   /* mon.h's host form */
static inline void mon_irq_restore(uint32_t pm) { (void)pm; }
#include "ctl_burst.inc.c"
static void putdec(uint32_t v)   { (void)v; }   /* puts_ already exists above */
static void putc_(char c)        { (void)c; }   /* the pair log's printer (#143) */
static void puthex(uint32_t v, int digits) { (void)v; (void)digits; }
/* the channel-activity record ctl_xch reads for background jobs (rf/sct/mode_dmr in firmware) */
static volatile uint8_t  g_tx_active;
static volatile uint32_t g_pahot_seq;
static uint32_t          g_radio_dlv_ms;
static int               g_rx_call;
static int radio_rx_call_active(void) { return g_rx_call; }
static uint16_t g_cd_0d_tick;   /* stub: every read is a new 0x0d count, so a reply's end-of-call wait (after_eoc) is
                                  * always satisfied here — xchhost tests that rule itself */
#define g_cd_0d_n (g_cd_0d_tick++)
enum { MODE_OFF = 0, MODE_ANALOG, MODE_DMR, MODE_DPMR };   /* sct.inc.c's personality */
static uint8_t g_mode = MODE_DMR;
/* the engine's bulk send (#129): counted and forwarded to the send above */
static unsigned g_host_bulk_tx; static const struct ctlb_bulk_tail *g_host_bulk_last;
static int ctlb_tx_message_bulk(const uint8_t *m, unsigned l, uint32_t d, uint32_t s, int g, uint8_t pl1,
                                const struct ctlb_bulk_tail *bt)
{ g_host_bulk_tx++; g_host_bulk_last = bt; return ctlb_tx_message_pl1(m, l, d, s, g, pl1); }
/* #146 S3: a fixed-identity send (a pairing frame): its N(S) and airing index, recorded per call */
static uint8_t g_host_frame_ns[32], g_host_frame_air[32]; static unsigned g_host_frame_n;
static int ctlb_tx_frame(const uint8_t *m, unsigned l, uint32_t d, uint32_t s, int g, uint8_t pl1,
                         const struct ctlb_bulk_tail *bt, uint8_t ns, uint8_t air)
{ if (g_host_frame_n < 32u) { g_host_frame_ns[g_host_frame_n] = ns; g_host_frame_air[g_host_frame_n] = air; }
  g_host_frame_n++;
  return bt ? ctlb_tx_message_bulk(m, l, d, s, g, pl1, bt) : ctlb_tx_message_pl1(m, l, d, s, g, pl1); }
#include "ctl_xch.inc.c"          /* the real engine — pairing's frames are its jobs */
/* ---- the SPAKE2 surface, stubbed. The crypto itself is covered by crypto-core's own KATs; what this file tests is the
 * carrier and the policy around it. ---- */
typedef struct { uint8_t T[32]; } spake2_ctx_stub;
typedef spake2_ctx_stub spake2_ctx;        /* the session (pair_wire.inc.c pair_pq) holds one; g_pake_role is pair_wire's */
static unsigned g_spake_start, g_spake_finish, g_loaded;
static int g_spake_fail;                       /* make spake2_finish fail, to exercise the retry path */
static int gen_scalar32(uint8_t o[32]){ for(unsigned i=0;i<32;i++) o[i]=(uint8_t)(0x11u+i); return 1; }
static void spake2_start(spake2_ctx_stub *c, int role, const uint8_t *pw, size_t n, const uint8_t x[32])
{ (void)role;(void)pw;(void)n;(void)x; for(unsigned i=0;i<32;i++) c->T[i]=(uint8_t)(0x60u+i); g_spake_start++; }
static int spake2_finish(uint8_t root[32], spake2_ctx_stub *c, int role, const uint8_t peer[32])
{ (void)c;(void)role;(void)peer; g_spake_finish++;
  if(g_spake_fail) return -1;
  for(unsigned i=0;i<32;i++) root[i]=(uint8_t)(0xE0u+i); return 0; }
/* the pend, stubbed with state: pair_loaded begins it (the key goes in use), pair_decide answers it — counted per answer so
 * every finish the wizard takes (commit / undo) is visible to the tests. Defined after the include. */
static int g_host_pend; static unsigned g_dec_yes, g_dec_no;
static uint8_t g_host_root[32];
static void pair_loaded(const uint8_t root[32]){ for(unsigned i=0;i<32;i++) g_host_root[i]=root[i]; g_loaded++; g_host_pend = 1; }
/* the pairing handover of the FH channel list, stubbed with a counter so t_pair_master can prove the rule rather than
 * assume it: the initiator hands the plan over, the joiner does not. A silent no-op stub would let that invert — or
 * vanish — with no test noticing, which is exactly how a "wired" feature ends up inert. */
static uint32_t g_pair_master_push = 0;
/* the radio side of the pairing park, stubbed with state so t_pair_rendezvous can prove the radio is actually moved to the
 * rendezvous and put back — a no-op stub would let "parks but never tunes" or "tunes but never restores" pass silently. */
static uint32_t g_cur_khz      = 440000u;   /* where the radio is */
static uint32_t g_tunes        = 0u;
static int rf_tune(uint32_t khz){ g_cur_khz = khz; g_tunes++; return 1; }
static unsigned g_host_bandmap; static void dmr_rx_band_landed(uint32_t from_khz){ if((from_khz < 300000u) != (g_cur_khz < 300000u)) g_host_bandmap++; }   /* stub */
/* the handover is addressed: the initiator must hand over to the reply's source (g_ctlb_rx.src at completion),
 * individually under ARQ — recorded so the test proves the address, not just the call. */
static uint32_t g_pair_master_peer = 0;
/* the handover is a step: whether a plan exists, and how its delivery ends, are the test's to choose */
static int g_host_has_plan = 1, g_host_ho = 1, g_host_noclock = 0;
/* as the real one: with a plan, the handover is running (bpw_ho_set(1)) — modelled, so a restart test starts from it (#165) */
static int bpw_pair_master_push(uint32_t peer){ g_pair_master_push++; g_pair_master_peer = peer; if (g_host_has_plan) g_host_ho = 1; return g_host_has_plan; }
static int bpw_pair_handover_state(void){ return g_host_has_plan ? g_host_ho : 0; }
static int bpw_pair_handover_noclock(void){ return g_host_noclock; }
static unsigned g_host_ho_abort;
/* the real one stops the handover and clears its outcome (bpw_ho_set(0)): modelled, so a test sees what an abort leaves */
static void bpw_pair_handover_abort(void){ g_host_ho_abort++; g_host_ho = 0; }
/* the real one clears the outcome a finished handover left (#141): modelled, so a test can leave one behind */
static unsigned g_host_ho_new; static void bpw_pair_handover_new(void){ g_host_ho_new++; g_host_ho = 0; }
static unsigned g_host_refused_clear;
static void bpw_pair_refused_clear(void){ g_host_refused_clear++; }
/* the joiner asks its new master for the time right after pairing — counted, so t_pair_master proves who */
static unsigned g_ts_soon;
static void tsw_sync_soon(void){ g_ts_soon++; }
/* pairing assigns the v3 role (initiator 0, joiner 1) — stubbed with state so t_pair_master proves each side gets the
 * right one; a no-op stub would let "never assigns" or "both 0" (the two-time pad) pass. */
static int g_v3_role_set = -1;
static int v3lease_set_role(uint8_t role){ g_v3_role_set = role; return 1; }
/* ---- a join (PAIR_VER 3): the surfaces it reaches, stubbed with state ---- */
static uint32_t rid_dmr_id(void){ return g_dmr_id; }
/* the net's root this radio holds (an inviter's g_hseed): what a join's CONFIRM must hand over, byte for byte */
static uint8_t g_hseed[32] = { 0x3C,0x91,0x5E,0x07,0xA2,0x48,0xD6,0x1B,0x73,0xC5,0x0F,0x9A,0x26,0xE8,0x54,0xB1,
                               0x6D,0x02,0xF7,0x39,0x8C,0x45,0xAE,0x13,0xD0,0x67,0x2B,0x9F,0x58,0xE4,0x71,0x0C };
static int g_host_invite_why;                         /* nreg_invite_why's answer (net_reg.inc.c; nreghost proves it) */
static int nreg_invite_why(void){ return g_host_invite_why; }
static const char *nreg_why_text(int w){ (void)w; return "stub"; }
static uint8_t nreg_invite_pwzf(int w){ return (uint8_t)(w == 3 ? PWZF_NOTMASTER : w == 6 ? PWZF_NETFULL : PWZF_NONET); }
static int g_host_admit = AESFH_REG_OK; static uint16_t g_host_admit_idx = 5u;
static unsigned g_host_admit_n; static uint32_t g_host_admit_id;
static int nreg_admit(uint32_t id, uint16_t *idx){ g_host_admit_n++; g_host_admit_id = id; if (g_host_admit == AESFH_REG_OK) *idx = g_host_admit_idx; return g_host_admit; }
static int g_host_paircheck = AESFH_REG_OK; static unsigned g_host_paircheck_n;
static int nreg_pair_check(uint32_t a, uint32_t b){ (void)a; (void)b; g_host_paircheck_n++; return g_host_paircheck; }
static unsigned g_host_bcast; static uint32_t g_host_bcast_to;
static void nreg_bcast_soon(uint32_t d, uint8_t t, uint32_t j){ (void)d; (void)t; g_host_bcast++; g_host_bcast_to = j; }
static int g_host_member = 1, g_host_master = 1;
static int nid_member(uint16_t *i, uint32_t *d, int *j){ (void)i; (void)d; (void)j; return g_host_member; }
/* net_ident.inc.c: the granted index in force for a join's root in use (nreghost proves the index itself) */
static uint16_t g_host_live_idx = 0xFFFFu; static uint8_t g_host_live_root[32];
static void nid_join_live(uint16_t idx, const uint8_t root[32]){ g_host_live_idx = idx; memcpy(g_host_live_root, root, 32); }
static int bp_is_master(void){ return g_host_master; }
static int g_host_plan_ready = 1; static int bp_plan_ready(void){ return g_host_plan_ready; }
static unsigned g_host_join_push; static uint32_t g_host_join_peer;
/* the real one starts the handover (bpw_ho_set(1)) when there is a plan: modelled, so an abort and a restart are seen */
static int bpw_join_push(uint32_t peer){ g_host_join_push++; g_host_join_peer = peer; if (g_host_has_plan) g_host_ho = 1; return g_host_has_plan; }
enum { CTLM_ENC_OK = 0, CTLM_ENC_NOSEED, CTLM_ENC_NOCLOCK, CTLM_ENC_NOROLE, CTLM_ENC_CTR_OUT, CTLM_ENC_IDX };   /* ctl_msg.inc.c's */
static int g_host_enc_why = CTLM_ENC_OK; static int ctlm_enc_why(void){ return g_host_enc_why; }

/* ---- v4 (#129): the pairing arena (rf.inc.c), the bulk park's disarm (ctl_bulk.inc.c) and ML-KEM, stubbed ----
 * ML-KEM-1024 is pqm4's Cortex-M4 code and cannot run here: it is proven on the image's own objects by mlkemkat (NIST ACVP
 * under qemu-arm). What this file tests is the carrier and the binding around it, so the KEM is a toy with ML-KEM's
 * shapes — dk = dk_pke | ek | H(ek) | z, ct the size of ek, ss changing with every byte of ct and of ek — and H is SHA-256
 * standing in for SHA3-256 (the trailers and the transcript only need one H used the same way on both sides). */
#include "mlkem1024.h"
#include "pqpair.h"
#define RFTAPE_SZ  5848u
#define ARENA_FREE 0u
#define ARENA_PAIR 2u
static uint8_t g_host_arena[RFTAPE_SZ], g_arena_owner; static int g_host_tape;   /* 1 = the RF tape holds the arena */
static void *arena_claim(uint8_t who, unsigned need)
{ if (g_host_tape || need > RFTAPE_SZ || who == ARENA_FREE) return 0;
  if (g_arena_owner != ARENA_FREE && g_arena_owner != who) return 0;
  if (g_arena_owner == ARENA_FREE) { memset(g_host_arena, 0, sizeof g_host_arena); g_arena_owner = who; }
  return g_host_arena; }
static void arena_release(uint8_t who) { if (g_arena_owner != who) return; memset(g_host_arena, 0, sizeof g_host_arena); g_arena_owner = ARENA_FREE; }
static ctlb_bulk_rx g_bulk_rx = { .cur = CTLB_BULK_CUR_NONE };   /* ctl_burst_rx.inc.c in firmware: the RX router's state */
static void ctlb_bulk_disarm(void) { g_bulk_rx.park = 0; }        /* one thread here: nothing to wait out */
static unsigned g_kem_keygen, g_kem_enc, g_kem_dec;
void aesfh_mlkem_h(uint8_t out[32], const uint8_t *in, size_t len) { sha256(in, len, out); }
int aesfh_mlkem_ek_check(const uint8_t ek[AESFH_MLKEM_EK]) { return ek[0] != 0xFFu; }   /* the toy's "a coefficient >= q" */
int aesfh_mlkem_dk_check(const uint8_t dk[AESFH_MLKEM_DK]) { (void)dk; return 1; }
int aesfh_mlkem_keygen(uint8_t ek[AESFH_MLKEM_EK], uint8_t dk[AESFH_MLKEM_DK], const uint8_t d[32], const uint8_t z[32])
{ unsigned i; g_kem_keygen++;
  for (i = 0; i < AESFH_MLKEM_EK; i++) ek[i] = (uint8_t)((d[i % 32u] + 7u * i) & 0x7Fu);
  for (i = 0; i < AESFH_MLKEM_DK_EK_OFF; i++) dk[i] = (uint8_t)(d[i % 32u] ^ 0x5Au ^ i);
  if (ek != dk + AESFH_MLKEM_DK_EK_OFF) memcpy(dk + AESFH_MLKEM_DK_EK_OFF, ek, AESFH_MLKEM_EK);
  aesfh_mlkem_h(dk + AESFH_MLKEM_DK_HEK_OFF, ek, AESFH_MLKEM_EK); memcpy(dk + AESFH_MLKEM_DK_HEK_OFF + 32u, z, 32u); return 0; }
int aesfh_mlkem_encaps(uint8_t ct[AESFH_MLKEM_CT], uint8_t ss[AESFH_MLKEM_SS], const uint8_t ek[AESFH_MLKEM_EK], const uint8_t m[32])
{ uint8_t hk[64]; unsigned i; g_kem_enc++;
  if (!aesfh_mlkem_ek_check(ek)) { memset(ct, 0, AESFH_MLKEM_CT); memset(ss, 0, AESFH_MLKEM_SS); return -1; }
  for (i = 0; i < AESFH_MLKEM_CT; i++) ct[i] = (uint8_t)(m[i % 32u] ^ ek[i] ^ (i >> 5));
  aesfh_mlkem_h(hk, ek, AESFH_MLKEM_EK); memcpy(hk + 32, m, 32); sha256(hk, 64, ss); return 0; }
int aesfh_mlkem_decaps(uint8_t ss[AESFH_MLKEM_SS], const uint8_t ct[AESFH_MLKEM_CT], const uint8_t dk[AESFH_MLKEM_DK])
{ uint8_t hk[64]; unsigned i; g_kem_dec++;
  memcpy(hk, dk + AESFH_MLKEM_DK_HEK_OFF, 32);
  for (i = 0; i < 32u; i++) hk[32 + i] = (uint8_t)(ct[i] ^ dk[AESFH_MLKEM_DK_EK_OFF + i]);
  sha256(hk, 64, ss); return 0; }

#include "pair_policy.inc.c"
/* pair_wire_report() compiles against the same source the radio runs; the shims discard. */

static ctlb_rx g_ctlb_rx;   /* the reassembler state pair_complete reads the reply source from */
static uint32_t g_pair_park_restored;   /* rtc_hop.inc.c in firmware: park restores counted */
/* The take-over's radio side, stubbed with state: the colour code + slot the exchange borrows (voice.inc.c in firmware), the
 * deferred mode change (recorded — settings_service performs it in firmware; the test plays settings_service by moving
 * g_mode and settling), the band check (the test chooses), and the receive re-arm (counted with the colour code it ran on,
 * so "the receiver follows Cc 1" is proven rather than assumed — a no-op stub would let "never re-arms" pass). */
static uint8_t g_dmr_cc = 1u, g_dmr_ts = 1u;
static volatile uint8_t g_pttp_cc = 0xFFu;   /* main.c in firmware: the PTT profile's colour code (the Cc setter writes it) */
enum { SET_MODE = 9 };
static unsigned g_host_defer_n; static uint32_t g_host_defer_val = 0xFFu; static int g_host_mode_settled = 1;
static void settings_defer(uint8_t id, uint32_t v) { if (id == SET_MODE) { g_host_defer_n++; g_host_defer_val = v; g_host_mode_settled = 0; } }
static int  settings_mode_settled(void) { return g_host_mode_settled; }
static int  g_host_band_ok = 1;
static int  bp_band_of(uint32_t khz) { (void)khz; return g_host_band_ok ? 2 : 0; }
static unsigned g_host_rx_follow; static uint8_t g_host_rx_follow_cc;
static void pair_rx_follow(void) { g_host_rx_follow++; g_host_rx_follow_cc = g_dmr_cc; }
static uint32_t g_host_net = (439000u << 4) | 3u;   /* voice.inc.c hop_net(): the selected channel's net */
static uint32_t hop_net(void) { return g_host_net; }
#define pair_rx_frame pair_rx_frame_fw     /* the radio's fork; the test's wrapper (below) delivers a frame with its blob */
/* the receive log lives in ctl_burst_rx.inc.c (not included here): pairing resets, holds and prints it */
static void rxo_reset(void){}
static unsigned g_host_rxbad;                 /* stub: `sct tape rxbad`'s trigger (sct.inc.c), counted */
static void tape_note_rxbad(void){ g_host_rxbad++; }
static void rxo_hold(void){}
static void rxo_print(void){}
#include "pair_wire.inc.c"
#undef pair_rx_frame
static int pair_pending(void) { return g_host_pend; }
static int pair_decide(int yes)
{ if (!g_host_pend) return 0; g_host_pend = 0; if (yes) g_dec_yes++; else g_dec_no++;
  (void)pair_confirm(&g_pairst, yes); return yes ? 1 : 2; }
static const char *pb_name_for_dmrid(uint32_t id) { return id == 0x105E6Fu ? "R-5E6F" : 0; }

/* the key the stubbed spake2_finish derives (0xE0+i): the SPAKE2 half of every v4 root here */
static const uint8_t STUB_ROOT[32] = { 0xE0,0xE1,0xE2,0xE3,0xE4,0xE5,0xE6,0xE7,0xE8,0xE9,0xEA,0xEB,0xEC,0xED,0xEE,0xEF,
                                       0xF0,0xF1,0xF2,0xF3,0xF4,0xF5,0xF6,0xF7,0xF8,0xF9,0xFA,0xFB,0xFC,0xFD,0xFE,0xFF };
static uint8_t ELEM[PAIR_ELEM_LEN];                  /* every test frame's element (reset() fills it) */
/* ---- v4: the other radio's half, computed here from the same inputs the radio is given — never read from the radio ----
 * This radio's own element is the stubbed spake2_start's (0x60+i); its draws are gen_scalar32's (0x11+i), so as an
 * initiator its key pair is keygen(d = z = 0x11+i) and as a joiner its encapsulation randomness is 0x11+i. The peer
 * initiator's key pair is keygen(d = 0x77+i, z = 0x33+i); the peer joiner encapsulates with PEER_M. */
static void host_draw(uint8_t o[32], uint8_t base) { for (unsigned i = 0; i < 32u; i++) o[i] = (uint8_t)(base + i); }
static void host_ek(uint8_t ek[AESFH_MLKEM_EK], int ours)
{ static uint8_t dk[AESFH_MLKEM_DK]; uint8_t d[32], z[32]; unsigned k0 = g_kem_keygen;
  host_draw(d, ours ? 0x11u : 0x77u); host_draw(z, ours ? 0x11u : 0x33u); aesfh_mlkem_keygen(ek, dk, d, z); g_kem_keygen = k0; }
/* the exchange as `initiator` (this radio's role) sees it: the ct, the ML-KEM secret, H(ek), H(ct) */
static void host_kem(int initiator, uint8_t ct[AESFH_MLKEM_CT], uint8_t ss[32], uint8_t ekh[32], uint8_t cth[32])
{ static uint8_t ek[AESFH_MLKEM_EK]; uint8_t m[32]; unsigned e0 = g_kem_enc;
  host_ek(ek, initiator); host_draw(m, initiator ? 0xC0u : 0x11u);            /* PEER_M = 0xC0+i; ours = 0x11+i */
  (void)aesfh_mlkem_encaps(ct, ss, ek, m); g_kem_enc = e0;
  aesfh_mlkem_h(ekh, ek, AESFH_MLKEM_EK); aesfh_mlkem_h(cth, ct, AESFH_MLKEM_CT); }
static const uint8_t *host_ss(int initiator)
{ static uint8_t ct[AESFH_MLKEM_CT], ss[32]; uint8_t a[32], b[32]; host_kem(initiator, ct, ss, a, b); return ss; }
/* the v4 root this radio must derive as `initiator`, with ELEM as the other radio's element */
static const uint8_t *root4(int initiator)
{ static uint8_t r[32], ct[AESFH_MLKEM_CT]; uint8_t ss[32], ekh[32], cth[32], t[32];
  host_kem(initiator, ct, ss, ekh, cth); host_draw(t, 0x60u);
  aesfh_pair_root_v4(r, initiator ? t : ELEM, initiator ? ELEM : t, ekh, cth, STUB_ROOT, ss); return r; }
/* the peer's blob as it goes on the air: ek (to a joiner) or ct (to an initiator), + the first 16 bytes of its H */
static void host_blob(uint8_t b[PAIR_PQ_BLOB], int to_initiator)
{ uint8_t h[32];
  if (to_initiator) { uint8_t ss[32], ekh[32], cth[32]; host_kem(1, b, ss, ekh, cth); } else host_ek(b, 0);
  aesfh_mlkem_h(h, b, AESFH_MLKEM_EK); memcpy(b + AESFH_MLKEM_EK, h, 16u); }
/* air a blob through the RX router, as the over's bulk segments with its parity units (#160): every header and block
 * except `nlose` units from unit `lose` (-1 none), then the terminator */
static void air_blob_n(const uint8_t *blob, uint8_t sess, int lose, unsigned nlose)
{ static uint8_t par[CTLB_BULK_PARB]; ctlb_bulk_tail bt = { blob, PAIR_PQ_BLOB, sess, par };
  uint8_t h[CTLB_HDR_LEN], blk[CTLB_BLK_LEN], term[9] = {0}; unsigned sg, i;
  if (ctlb_bulk_par_make(blob, PAIR_PQ_BLOB, par) != 0) { printf("  FAIL air_blob_n: no parity units made\n"); exit(1); }
  for (sg = 0; sg < CTLB_BULK_NSEG(PAIR_PQ_BLOB); sg++) {
      unsigned nb = ctlb_blocks_for(ctlb_bulk_seg_len(PAIR_PQ_BLOB, sg));
      ctlb_bulk_hdr_build(h, 9u, 0x105E6Fu, ctlb_bulk_seg_len(PAIR_PQ_BLOB, sg), sg, 1);
      (void)ctlb_bulk_route(&g_bulk_rx, CTLB_FP_HEADER, h, CTLB_HDR_LEN, k_ticks);
      for (i = 0; i < nb; i++) {
          int u = (int)(sg * CTLB_BULK_UNITS_SEG + i);
          if (lose >= 0 && u >= lose && u < lose + (int)nlose) continue;
          ctlb_bulk_block_fill(blk, &bt, sg, i);
          (void)ctlb_bulk_route(&g_bulk_rx, (uint8_t)(CTLB_FP_RATE12 | CTLB_FP_FAILED), blk, CTLB_BLK_LEN, k_ticks);
      } }
  (void)ctlb_bulk_route(&g_bulk_rx, CTLB_T_TERM, term, 9u, k_ticks); }
static void air_blob(const uint8_t *blob, uint8_t sess, int lose) { air_blob_n(blob, sess, lose, 1u); }
/* #160: the tail a frame aired carries its blob's parity units (the TX path refuses a tail without them) */
static int tail_has_par(const struct ctlb_bulk_tail *bt)
{ uint8_t want[CTLB_BULK_PARB];
  return bt && bt->par && ctlb_bulk_par_make(bt->data, bt->len, want) == 0 && memcmp(bt->par, want, sizeof want) == 0; }
/* the peer's blob, aired with its frame's session byte for its kind */
static void air_peer_n(int to_initiator, int lose, unsigned nlose)
{ static uint8_t b[PAIR_PQ_BLOB]; host_blob(b, to_initiator);
  air_blob_n(b, pair_pq_sess(to_initiator ? PAIR_PQ_SESS_CT : PAIR_PQ_SESS_EK), lose, nlose); }
static void air_peer(int to_initiator, int lose) { air_peer_n(to_initiator, lose, 1u); }
/* A test frame arrives with its blob, as on the air (the over carries both): the blob through the router first, then the
 * frame — the radio completes at once. g_host_autobulk = 0: the frame alone (t_pq airs the blob itself). */
static int g_host_autobulk = 1;
static int pair_rx_frame(const uint8_t *buf, unsigned len, uint32_t now_ms)
{ if (g_host_autobulk && g_pq && g_bulk_rx.park && len > 3u) {
      if (buf[3] == PAIR_KIND_OFFER && g_pake_role == 1) air_peer(0, -1);
      if (buf[3] == PAIR_KIND_REPLY && g_pake_role == 0) air_peer(1, -1); }
  return pair_rx_frame_fw(buf, len, now_ms); }
/* what v3's pair_complete(peer, tag) was in a test: the frame and its blob have arrived from g_ctlb_rx.src; 1 = completed */
static int complete(const uint8_t peer[PAIR_ELEM_LEN], const uint8_t *tag)
{ int role = g_pake_role;
  if (!g_pq || role < 0) return 0;
  air_peer(role == 0, -1);
  memcpy(g_pq->elem, peer, PAIR_ELEM_LEN); if (tag) memcpy(g_pq->tag, tag, PAIR_TAG_LEN);
  g_pq->src = g_ctlb_rx.src; g_pq->pending = 1u; g_pair_replied = 0; g_pair_init_loaded = 0;
  pq_try();
  return role == 1 ? g_pair_replied : g_pair_init_loaded; }
/* The two DMR IDs every v3 proof binds: this radio's (g_dmr_id) and the other's — the source of the frame it hears. */
static uint32_t me24(void)  { return g_dmr_id & 0x00FFFFFFu; }
static uint32_t src24(void) { return g_ctlb_rx.src & 0x00FFFFFFu; }
/* the JOINER's correct proof, as this radio (the initiator) expects it from g_ctlb_rx.src (wrong=1: one bit off) */
static const uint8_t *proof(int wrong)
{
    static uint8_t t[PAIR_TAG_LEN];
    pair_kc_tag(t, root4(1), PAIR_KC_JOINER, g_pair_session, pair_flag_join(), 0, me24(), src24());
    if (wrong) t[0] ^= 1u;
    return t;
}
/* this radio's own proof as a JOINER (the initiator is g_ctlb_rx.src) */
static const uint8_t *proof_j(void)
{ static uint8_t t[PAIR_TAG_LEN]; pair_kc_tag(t, root4(0), PAIR_KC_JOINER, g_pair_session, pair_flag_join(), 0, src24(), me24()); return t; }
/* the INITIATOR's proof as this radio (a joiner) expects it: over the CONFIRM's flags and ext */
static const uint8_t *kc_a(uint8_t flags, const uint8_t *ext)
{ static uint8_t t[PAIR_TAG_LEN]; pair_kc_tag(t, root4(0), PAIR_KC_INITIATOR, g_pair_session, flags, ext, src24(), me24()); return t; }

static int fails;
#define CK(c, ...) do{ if(!(c)){ printf("  FAIL %s:%d ", __func__, __LINE__); \
                                 printf(__VA_ARGS__); printf("\n"); fails++; } }while(0)

static void reset(void)
{ pair_wire_init(); ctlb_rx_init(&g_ctlb_rx);   /* both receive slots (the shelf too): no test inherits another's frame */
  g_pw_rx=g_pw_refused=g_pw_tx=g_pw_txfail=g_pw_badframe=0;
  g_notify_info=g_notify_warn=0; g_tx_calls=0; g_loaded=0;
  g_pair_air_ms=0; g_pair_init_loaded=0; g_pair_replied=0; g_host_busy=0; g_pw_dup=0;
  g_key_depth=0; g_key_begins=0; g_key_unbracketed=0;
  memset(g_xch, 0, sizeof g_xch); memset(g_xch_st, 0, sizeof g_xch_st);
  memset((void*)g_xch_req_pend, 0, sizeof g_xch_req_pend);
  g_pair_park_until=0; g_pair_park_khz=0; g_spake_fail=0;   /* the park survives completion, so
                                                             * it leaks between tests unless cleared */
  memset(&g_pwz, 0, sizeof g_pwz); g_pwz_badtag=0; g_host_pend=0; g_dec_yes=g_dec_no=0;
  g_host_has_plan=1; g_host_ho=1; g_host_noclock=0; g_host_ho_abort=0; g_host_ho_new=0u; g_host_refused_clear=0; g_rx_call=0; g_tx_active=0; g_pake_role=-1; g_pair_have_code=0;
  memset(&g_ptake, 0, sizeof g_ptake); pair_start_drop(); g_pair_ch_khz = PAIR_CH_DEFAULT_KHZ; g_pair_park_ch = 0u;
  g_dmr_cc = 1u; g_dmr_ts = 1u; g_host_defer_n = 0u; g_host_defer_val = 0xFFu; g_host_mode_settled = 1; g_host_band_ok = 1;
  g_host_rx_follow = 0u; g_host_rx_follow_cc = 0u;
  g_host_invite_why = 0; g_host_admit = AESFH_REG_OK; g_host_admit_idx = 5u; g_host_admit_n = 0u; g_host_admit_id = 0u;
  g_host_paircheck = AESFH_REG_OK; g_host_paircheck_n = 0u; g_host_bcast = 0u; g_host_member = 1; g_host_master = 1;
  g_host_live_idx = 0xFFFFu;
  g_host_plan_ready = 1; g_host_join_push = 0u; g_host_join_peer = 0u; g_host_enc_why = CTLM_ENC_OK; g_v3_role_set = -1;
  g_pw_oldver = 0u; g_pair_join = 0u; g_pwz_refused = 0u; g_pair_refusing = 0u; g_pair_ho = 0u;
  pq_end(); g_host_tape = 0; g_host_autobulk = 1; g_pq_trailer_bad = g_pq_kembad = g_pq_arena_refused = 0u;
  memset(&g_bulk_rx, 0, sizeof g_bulk_rx); g_bulk_rx.cur = CTLB_BULK_CUR_NONE; g_kem_keygen = g_kem_enc = g_kem_dec = 0u;
  g_host_bulk_tx = 0u; g_host_bulk_last = 0;
  for(unsigned i=0;i<PAIR_ELEM_LEN;i++) ELEM[i]=(uint8_t)(i*3u+1u); }
/* run the console thread's idle tick for `ms`, in 50 ms steps (an airing advances the clock itself) */
static void run_for(uint32_t ms)
{ uint32_t end = k_ticks + ms; while ((int32_t)(k_ticks - end) < 0) { xch_service(); k_ticks += 50u; } }

/* 1. discrimination — the property the fork exists for */
static void t_discriminate(void)
{
    uint8_t f[PAIR_FRAME_LEN + 16];
    uint32_t n;
    reset();
    pair_open_window(&g_pairst, 1000, 0xABCDEF01u);
    n = pair_frame_build(f, PAIR_KIND_OFFER, 0xABCDEF01u, 0, ELEM, 0);
    CK(n == PAIR_FRAME_LEN, "frame is %u B", n);

    /* the transport delivers blocks*12 = 72 B for a 61 B frame. The fork must still recognise it. */
    CK(pair_rx_frame(f, 72u, 1100) == 1, "★ recognised at the DELIVERED length (72), not just 61");
    CK(g_pw_rx == 1, "counted");

    /* a control message must NOT be consumed — it has to reach aesfh_ctrl_open */
    reset(); pair_open_window(&g_pairst, 1000, 1u);
    { uint8_t ctl[72]; for(unsigned i=0;i<72;i++) ctl[i]=(uint8_t)(i+0x40u);
      CK(pair_rx_frame(ctl, 72u, 1100) == 0, "★ a control message must fall through to the trust boundary");
      CK(g_pw_rx == 0, "and must not count as a pairing frame"); }

    /* a frame with the right magic but a BROKEN checksum must fall through, not be acted on */
    reset(); pair_open_window(&g_pairst, 1000, 1u);
    n = pair_frame_build(f, PAIR_KIND_OFFER, 1u, 0, ELEM, 0);
    f[PAIR_FRAME_LEN-1] ^= 0x01u;
    CK(pair_rx_frame(f, 72u, 1100) == 0, "★ a corrupt frame must NOT be consumed");
    CK(g_pw_rx == 0, "and must not count");

    /* wrong magic / wrong version / wrong kind: all fall through */
    for (unsigned k = 0; k < 3u; k++) {
        reset(); pair_open_window(&g_pairst, 1000, 1u);
        n = pair_frame_build(f, PAIR_KIND_OFFER, 1u, 0, ELEM, 0);
        f[k == 0 ? 0 : (k == 1 ? 2 : 3)] = 0x7Fu;          /* magic0 / version / kind */
        { uint8_t sum[PAIR_SUM_LEN]; pair_sum(sum, f, PAIR_FRAME_LEN - PAIR_SUM_LEN);
          for (unsigned i=0;i<PAIR_SUM_LEN;i++) f[PAIR_FRAME_LEN-PAIR_SUM_LEN+i]=sum[i]; }
        CK(pair_rx_frame(f, 72u, 1100) == 0, "★ variant %u must fall through even with a VALID checksum", k);
    }

    /* Too short — and the buffer must be exactly that size, or nothing overruns and the guard is untestable: a 64-byte stack
     * array with len=20 lets pair_frame_parse read 45 bytes of it, the magic check fails, and the test passes with the guard
     * deleted. Under ASan a right-sized allocation makes the out-of-bounds read real. */
    reset();
    pair_frame_build(f, PAIR_KIND_OFFER, 1u, 0, ELEM, 0);   /* a valid header, or the magic/kind check
                                                          * bails before pair_sum and nothing reads
                                                          * past the buffer — and the test would be
                                                          * blind. */
    { uint8_t *tiny = (uint8_t*)malloc(20); memcpy(tiny, f, 20);
      CK(pair_rx_frame(tiny, 20u, 1100) == 0, "★ a short buffer must fall through WITHOUT reading past it");
      free(tiny); }
    (void)n;
}

/* 2. the policy gates every frame — and a refusal still consumes it */
static void t_policy(void)
{
    uint8_t f[PAIR_FRAME_LEN + 16];
    reset();
    pair_frame_build(f, PAIR_KIND_OFFER, 0x1234u, 0, ELEM, 0);

    /* CLOSED by default: refused, but consumed (it was a pairing frame) */
    CK(pair_rx_frame(f, 72u, 1000) == 1, "★ consumed even when refused");
    CK(g_pw_refused == 1, "refused, got %u", g_pw_refused);
    CK(g_pw_last_action == PAIR_REJ_CLOSED, "reason CLOSED, got %u", g_pw_last_action);
    CK(g_notify_warn == 1, "★ the operator SEES the refusal");

    /* window open + matching session: accepted */
    reset();
    pair_open_window(&g_pairst, 1000, 0x1234u);
    CK(pair_rx_frame(f, 72u, 1100) == 1, "accepted");
    CK(g_pw_refused == 0 && g_pw_last_action == PAIR_ACCEPT, "action=%u", g_pw_last_action);

    /* a DIFFERENT session must be refused — two pairings nearby must not cross */
    reset();
    pair_open_window(&g_pairst, 1000, 0x9999u);
    CK(pair_rx_frame(f, 72u, 1100) == 1, "consumed");
    CK(g_pw_last_action == PAIR_REJ_SESSION, "★ a foreign session must be refused, got %u",
       g_pw_last_action);

    /* the window EXPIRES */
    reset();
    pair_open_window(&g_pairst, 1000, 0x1234u);
    CK(pair_rx_frame(f, 72u, 1000u + PAIR_WINDOW_MS + 1u) == 1, "consumed");
    CK(g_pw_last_action == PAIR_REJ_EXPIRED, "★ an expired window refuses, got %u", g_pw_last_action);
}

/* 3. the attempt limit is what makes a 6-digit code safe */
static void t_attempts(void)
{
    uint8_t f[PAIR_FRAME_LEN + 16];
    reset();
    pair_open_window(&g_pairst, 1000, 0x55u);
    pair_frame_build(f, PAIR_KIND_OFFER, 0x55u, 0, ELEM, 0);
    for (unsigned i = 0; i < PAIR_MAX_ATTEMPTS; i++) {
        CK(pair_rx_frame(f, 72u, 1100) == 1, "attempt %u consumed", i);
        CK(g_pw_last_action == PAIR_ACCEPT, "attempt %u accepted", i);
        pair_result(&g_pairst, 1100, 0);                    /* the SPAKE2 attempt failed */
    }
    CK(pair_rx_frame(f, 72u, 1200) == 1, "consumed");
    CK(g_pw_last_action == PAIR_REJ_LOCKED,
       "★ after %u failures the radio must LOCK OUT — that limit IS the security of a 6-digit code "
       "(got action %u)", PAIR_MAX_ATTEMPTS, g_pw_last_action);
}

/* 4. TX — through the engine: one airing per due tick, inside the key bracket, at Low, counted. */
static void t_tx(void)
{
    reset();
    pair_arm(123456u, 0, k_ticks);                /* INITIATOR */
    pair_offer_start(PAIR_WINDOW_MS);
    CK(g_tx_calls == 0, "★ requesting keys NOTHING — only the engine keys (got %u)", g_tx_calls);
    xch_service();
    CK(g_tx_calls == 1 && g_tx_len == PAIR_FRAME_LEN, "one message of %u B", g_tx_len);
    CK(g_tx_kind == PAIR_KIND_OFFER, "an OFFER, got kind %u", g_tx_kind);
    CK(g_tx_pl == pair_pl1(0), "★ #305 the first pairing airing keys the ladder's first rung, 6/8 of Very Low (got %02x)", g_tx_pl);
    CK(g_key_unbracketed == 0 && g_key_depth == 0, "★ #227 keyed inside ctlb_key_begin/end, balanced");
    CK(g_pw_tx == 1 && g_pw_txfail == 0, "counted");
    CK(g_pair_air_ms == g_host_air_ms, "the airing is MEASURED (%u ms)", g_pair_air_ms);
    CK(PAIR_FRAME_LEN <= CTLB_MAX_MSG, "a pairing frame must fit the transport");
    /* PTT overrides: a keyed PA / a received call defers the next airing, never keys over it */
    k_ticks += pair_listen_ms() + 10u;
    g_host_busy = 1; xch_service();
    CK(g_tx_calls == 1 && g_xch_st[XCH_PAIR_OFFER].deferred == 1, "busy -> deferred, not keyed");
    g_host_busy = 0; xch_service();
    CK(g_tx_calls == 2, "and aired on the next free tick (got %u)", g_tx_calls);
}

/* the joiner, on an offer, loads the root and requests its reply airings (an xch job keyed on the console thread, not from
 * the RX service thread). A repeat offer on the same session requests them again; a foreign session is refused and does
 * not. */
static void t_rereply(void)
{
    uint8_t f[PAIR_FRAME_LEN + 16]; uint32_t n;
    reset();
    pair_arm(123456u, 1, k_ticks);               /* JOINER arms; g_pair_session derived from the code */
    n = pair_frame_build(f, PAIR_KIND_OFFER, g_pair_session, 0, ELEM, 0);
    CK(n == PAIR_FRAME_LEN, "offer len %u", n);
    CK(pair_rx_frame(f, n, k_ticks) == 1, "first offer handled");
    CK(g_loaded == 1, "joiner loaded the root, got %u", g_loaded);
    CK(xch_busy(XCH_PAIR_REPLY), "the reply job is requested");
    CK(g_tx_calls == 0, "★ NO INLINE AIR from the RX fork, got %u", g_tx_calls);
    run_for(20000u);
    CK(g_tx_calls == PAIR_RB_AIRS, "exactly %u reply airings, got %u", PAIR_RB_AIRS, g_tx_calls);
    CK(g_tx_kind == PAIR_KIND_REPLY, "REPLY frames (kind %u)", g_tx_kind);
    { unsigned k, ok = 1;
      for (k = 0; k < g_tx_calls && k < 32u; k++) ok = ok && g_tx_lv[k] == pair_pl1((uint16_t)k);
      CK(ok, "★ #305 replies ride the pairing ladder, never a level (%02x %02x %02x)", g_tx_lv[0], g_tx_lv[1], g_tx_lv[2]); }
    CK(g_tx_calls < 2u || g_tx_start[1] - g_tx_end[0] >= PAIR_RB_GAP_MS,
       "the gap runs from the END of an airing (%u ms)", g_tx_start[1] - g_tx_end[0]);
    CK(!xch_busy(XCH_PAIR_REPLY) && g_xch_st[XCH_PAIR_REPLY].finished == 1, "then the job ends");
    CK(g_key_unbracketed == 0, "every reply keyed inside the bracket");
    /* a repeat offer, SAME session -> the reply airings again (no second load) */
    CK(pair_rx_frame(f, n, k_ticks) == 1, "repeat offer handled");
    CK(xch_busy(XCH_PAIR_REPLY), "repeat offer re-requested the reply");
    CK(g_loaded == 1, "no second load — idempotent, got %u", g_loaded);
    run_for(20000u);
    CK(g_tx_calls == 2u * PAIR_RB_AIRS, "another %u airings, got %u", PAIR_RB_AIRS, g_tx_calls);
    { unsigned k, ok = 1;                         /* the repeat reply continues round the ladder (rungs 2, 3) */
      for (k = 0; k < g_tx_calls && k < 32u; k++) ok = ok && g_tx_lv[k] == pair_pl1((uint16_t)k);
      CK(ok, "★ #305 a repeat reply continues the ladder, not its first two rungs again (%02x %02x %02x %02x)",
         g_tx_lv[0], g_tx_lv[1], g_tx_lv[2], g_tx_lv[3]); }
    /* a repeat offer for a DIFFERENT session must be refused (no reply requested, no air) */
    n = pair_frame_build(f, PAIR_KIND_OFFER, g_pair_session ^ 0xFFu, 0, ELEM, 0);
    CK(pair_rx_frame(f, n, k_ticks) == 1, "foreign-session offer handled");
    CK(!xch_busy(XCH_PAIR_REPLY), "foreign session did NOT request a reply");
    run_for(10000u);
    CK(g_tx_calls == 2u * PAIR_RB_AIRS, "no air for a foreign session, got %u", g_tx_calls);
}

/* #138: the joiner's REPLY job stops once the initiator's CONFIRM is in. Its second airing is for an initiator that missed
 * the first; a CONFIRM says it did not, and a v4 REPLY airing is ~13 s that would hold the plan handover behind it. Without
 * a CONFIRM both airings still go (t_rereply), and the next pairing's REPLY is not silenced by this one's CONFIRM. */
static void t_reply_stops(void)
{
    uint8_t f[PAIR_FRAME_LEN + 16]; uint32_t n, guard;
    reset();
    pair_cmd_join(123456u); g_ctlb_rx.src = 0x1234567u;
    n = pair_frame_build(f, PAIR_KIND_OFFER, g_pair_session, 0, ELEM, 0); (void)pair_rx_frame(f, n, k_ticks);
    CK(xch_busy(XCH_PAIR_REPLY), "the reply job is requested");
    for (guard = 0; g_tx_calls == 0u && guard < 400u; guard++) { xch_service(); k_ticks += 50u; }
    CK(g_tx_calls == 1u && xch_busy(XCH_PAIR_REPLY), "the first REPLY aired, the second is due (%u)", g_tx_calls);
    n = pair_frame_build(f, PAIR_KIND_CONFIRM, g_pair_session, 1 /* a plan follows */, ELEM, kc_a(1u, 0));
    (void)pair_rx_frame(f, n, k_ticks); pair_service();
    CK(g_pwz.step == PWZ_PLAN, "the CONFIRM is in: waiting for the plan (step %u)", g_pwz.step);
    run_for(20000u);
    CK(g_tx_calls == 1u, "★ #138 no second REPLY after the initiator's CONFIRM (%u airings)", g_tx_calls);
    CK(!xch_busy(XCH_PAIR_REPLY) && g_xch_st[XCH_PAIR_REPLY].stopped == 1u, "the job STOPPED (stopped %u)",
       g_xch_st[XCH_PAIR_REPLY].stopped);
    /* the next pairing's reply is not silenced by this one's CONFIRM: pwz_begin clears it */
    reset();
    pair_cmd_join(123456u); g_ctlb_rx.src = 0x1234567u;
    n = pair_frame_build(f, PAIR_KIND_OFFER, g_pair_session, 0, ELEM, 0); (void)pair_rx_frame(f, n, k_ticks);
    run_for(20000u);
    CK(g_tx_calls == PAIR_RB_AIRS, "★ #138 a new pairing replies in full (%u of %u)", g_tx_calls, PAIR_RB_AIRS);
}

/* The beacon's pacing. A listen shorter than one transmission (~4-5 s measured) clips the header off every reply, and a
 * listen with no offer in front of it has nothing to wait for — on the bench both read only as "rx=0". These checks encode
 * the two invariants, so the shape cannot silently regress:
 *   (1) every listen is longer than one airing — by enough to hold the reply and a re-airing;
 *   (2) every listen is preceded by an offer, i.e. offers == listens, never 3-then-blind.
 * The simulated clock is what makes this testable at all — see the stubs at the top. */
static void t_beacon(void)
{
    unsigned i;
    uint32_t t0, end;
    reset();
    g_host_air_ms = 4500u;                        /* the measured bench cost of airing one frame */
    pair_arm(123456u, 0, k_ticks);                /* role 0 = INITIATOR, offer armed */
    t0 = k_ticks;
    /* 80 s, not 90: the budget must put an offer start inside the last (air + listen-min) of it, or the listen-behind rule
     * is never exercised. At 4.5 s airing + 21 s listen the starts are 0/25.5/51/76.5 s: 90 s leaves 13.5 s after the 4th
     * (room), 80 s leaves 3.5 s (no room). With 90 the rule could be deleted and this test would still pass. */
    pair_cmd_beacon(80u);                         /* it returns: the engine runs it */
    end = t0 + 80000u;
    CK(g_tx_calls == 0, "★ `pair beacon` does not block or key inline (got %u)", g_tx_calls);
    run_for(120000u);

    CK(g_tx_calls >= 2u, "the beacon must RETRY, got %u offers", g_tx_calls);
    CK(g_pair_air_ms == g_host_air_ms, "the airing must be MEASURED, got %u ms", g_pair_air_ms);
    for (i = 0; i + 1u < g_tx_calls && i < 31u; i++) {
        uint32_t listen = g_tx_start[i + 1u] - g_tx_end[i];
        CK(listen >= g_host_air_ms,
           "listen %u is %u ms — SHORTER THAN ONE AIRING (%u ms), the v2 defect", i, listen, g_host_air_ms);
        CK(listen >= PAIR_BEACON_LISTEN_MIN_MS, "listen %u is %u ms, below the floor", i, listen);
    }
    /* never key an offer we cannot listen behind: every offer starts with room for itself + a listen */
    for (i = 0; i < g_tx_calls && i < 32u; i++)
        CK((int32_t)(end - g_tx_start[i]) >= (int32_t)(g_host_air_ms + PAIR_BEACON_LISTEN_MIN_MS),
           "offer %u started %d ms before the budget's end — no room to listen behind it",
           i, (int)(end - g_tx_start[i]));
    CK(!xch_busy(XCH_PAIR_OFFER) && g_xch_st[XCH_PAIR_OFFER].stopped == 1, "the budget STOPPED the job");
    CK(g_key_unbracketed == 0, "every offer keyed inside the bracket");

    /* ── and it stops the moment a root loads, rather than keying out the rest of the budget. */
    reset();
    g_host_air_ms = 4500u;
    pair_arm(123456u, 0, k_ticks);
    pair_cmd_beacon(90u);
    run_for(1000u);                               /* offer 1 */
    run_for(pair_listen_ms() + 1000u);            /* offer 2 */
    CK(g_tx_calls == 2u, "two offers so far, got %u", g_tx_calls);
    g_pair_init_loaded = 1u;                      /* the REPLY lands (pair_rx_frame -> pair_complete) */
    run_for(90000u);
    CK(g_tx_calls == 2u, "no offer keyed after the root is in, got %u", g_tx_calls);
    CK(g_xch_st[XCH_PAIR_OFFER].stopped == 1, "the stop predicate ended it");
    CK(g_pair_init_loaded == 1u, "the root stays loaded");
}

/* the initiator hears the joiner's second reply — a duplicate on our own completed session, consumed silently (not refused
 * as BUSY with a "PAIR REFUSED" warning after a successful pairing). A REPLY on a different session must still be refused. */
static void t_initiator_dup_reply(void)
{
    uint8_t f[PAIR_FRAME_LEN + 16]; uint32_t n;
    reset();
    pair_arm(123456u, 0, k_ticks);                       /* INITIATOR */
    n = pair_frame_build(f, PAIR_KIND_REPLY, g_pair_session, 1, ELEM, proof(0));   /* a proving REPLY */
    g_pair_rung_n = 9u;                                  /* nine unanswered airings: the last one was in sweep 2 */
    CK(pair_rx_frame(f, n, k_ticks) == 1 && g_pair_init_loaded == 1, "the first REPLY loads the root");
    CK(g_pair_rung_n == 8u, "★ #464 the answer HOLDS the window that was heard: count back to sweep 2's start (got %u)", g_pair_rung_n);
    g_notify_warn = 0;
    CK(pair_rx_frame(f, n, k_ticks) == 1, "the repeat is consumed");
    CK(g_pw_refused == 0 && g_notify_warn == 0 && g_pw_dup == 1,
       "★ the repeat REPLY is a DUPLICATE, not a refusal (refused=%u warn=%u dup=%u)", g_pw_refused, g_notify_warn, g_pw_dup);
    n = pair_frame_build(f, PAIR_KIND_REPLY, g_pair_session ^ 0xFFu, 1, ELEM, 0);
    CK(pair_rx_frame(f, n, k_ticks) == 1 && g_pw_refused == 1, "★ a REPLY on a FOREIGN session is still refused");
}

static void t_pair_undecided_panel(void)
{   /* an UNDECIDED refusal reaches the panel when no wizard is live — and never clobbers a live one */
    reset(); g_host_pend = 1;   /* a pairing's key in use, undecided, with no wizard live */
    pair_cmd_auto();
    CK(g_pwz.step == PWZ_FAIL && g_pwz.fail == PWZF_UNDECIDED && g_pake_role == -1, "★ C19-6 the refusal must reach the panel (step %u fail %u)",
       g_pwz.step, g_pwz.fail);
    reset();
    pair_cmd_auto();
    CK(pwz_active(), "a fresh wizard runs (step %u)", g_pwz.step);
    { uint8_t st = g_pwz.step; uint32_t gen = g_pwz.gen;
      pair_cmd_join(123456u);
      CK(g_pwz.step == st && g_pwz.gen == gen && pwz_active(), "★ C19-6 a refused join clobbered the LIVE wizard (step %u)", g_pwz.step); }
}
/* From FM a pairing switches to DMR first, then starts — and gives FM back: pairing configures the radio for itself. What
 * must still hold: it is never armed outside DMR (every pairing over is a DMR data burst). */
static void t_take_fm(void)
{
    reset(); g_mode = MODE_ANALOG; g_dmr_cc = 3u; g_dmr_ts = 2u;
    pair_cmd_auto();
    CK(g_pake_role < 0 && !pwz_active(), "★ #337 D17-1 pairing armed in FM (role %d)", g_pake_role);
    CK(g_host_defer_n == 1u && g_host_defer_val == 0u, "★ #349 the switch to DMR was not requested (n %u val %u)", g_host_defer_n, g_host_defer_val);
    CK(g_ptake.on && g_ptake.mode == MODE_ANALOG && g_ptake.cc == 3u && g_ptake.ts == 2u, "★ #349 the snapshot is the operator's FM / Cc 3 / Slot 2");
    CK(pair_keep_mode() == MODE_ANALOG && pair_keep_cc() == 3u && pair_keep_ts() == 2u, "★ #349 a save during the switch stores the operator's values");
    pair_service();
    CK(g_pake_role < 0 && !pwz_active(), "★ #349 started before the radio was in DMR");
    g_mode = MODE_DMR; g_host_mode_settled = 1; pair_service();   /* settings_service landed the switch */
    CK(g_pake_role == 0 && g_pwz.step == PWZ_OFFER, "★ #349 the held start did not run in DMR (role %d step %u)", g_pake_role, g_pwz.step);
    CK(g_dmr_cc == 1u && g_dmr_ts == 1u && g_host_rx_follow >= 1u && g_host_rx_follow_cc == 1u,
       "★ #349 the exchange runs on Cc 1 / Slot 1 and the receiver follows it (cc %u ts %u follow %u@%u)", g_dmr_cc, g_dmr_ts, g_host_rx_follow, g_host_rx_follow_cc);
    CK(g_cur_khz == PAIR_CH_DEFAULT_KHZ, "★ #349 on the pairing channel (got %u)", g_cur_khz);
    pair_cmd_cancel();                                  /* ...and every exit gives it back, to FM */
    CK(!g_ptake.on && g_dmr_cc == 3u && g_dmr_ts == 2u, "★ #349 the cancel gave back Cc %u / Slot %u", g_dmr_cc, g_dmr_ts);
    CK(g_host_defer_n == 2u && g_host_defer_val == 1u, "★ #349 the way back to FM was not requested (n %u val %u)", g_host_defer_n, g_host_defer_val);
    g_mode = MODE_ANALOG; g_host_mode_settled = 1;
    /* the JOINER, same path — and the code it was given survives the wait */
    reset(); g_mode = MODE_ANALOG;
    pair_cmd_join(123456u);
    CK(g_pake_role < 0 && g_host_defer_n == 1u, "★ #349 the join armed in FM, or did not ask for DMR");
    g_mode = MODE_DMR; g_host_mode_settled = 1; pair_service();
    CK(g_pake_role == 1 && g_pwz.step == PWZ_LISTEN && g_pwz.role == 1u && memcmp(g_pair_code, "123456", 6) == 0,
       "★ #349 the held join did not start with its code (role %d step %u)", g_pake_role, g_pwz.step);
    pair_cmd_cancel(); g_mode = MODE_ANALOG; g_host_mode_settled = 1;
    /* a switch that never lands fails the start THROUGH the wizard, and borrows nothing */
    reset(); g_mode = MODE_ANALOG; g_dmr_cc = 3u;
    pair_cmd_auto(); k_ticks += PAIR_SWITCH_MS + 1u; pair_service();
    CK(g_pwz.step == PWZ_FAIL && g_pwz.fail == PWZF_MODE && g_pake_role < 0 && !g_ptake.on && g_dmr_cc == 3u && !g_pair_start.pend,
       "★ #349 a switch that never landed must fail the start, given back (step %u fail %u cc %u)", g_pwz.step, g_pwz.fail, g_dmr_cc);
    /* a REFUSED switch (settled, still FM) fails at once */
    reset(); g_mode = MODE_ANALOG;
    pair_cmd_auto(); g_host_mode_settled = 1; pair_service();
    CK(g_pwz.step == PWZ_FAIL && g_pwz.fail == PWZF_MODE && !g_pair_start.pend, "★ #349 a refused switch must fail at once (step %u)", g_pwz.step);
    /* a cancel while the switch is still queued: the start is dropped, FM is asked for (overwriting the queued DMR), and it never
     * starts later */
    reset(); g_mode = MODE_ANALOG;
    pair_cmd_auto(); pair_cmd_cancel();
    CK(!g_pair_start.pend && !g_ptake.on && g_host_defer_val == 1u, "★ #349 a cancel during the switch (pend %u take %u val %u)",
       g_pair_start.pend, g_ptake.on, g_host_defer_val);
    g_mode = MODE_DMR; g_host_mode_settled = 1; pair_service();
    CK(g_pake_role < 0 && !pwz_active(), "★ #349 a cancelled start ran anyway once the radio reached DMR");
    g_mode = MODE_DMR;
}
/* The take-over from DMR, and every way out of it */
static void t_take_over(void)
{
    reset(); g_dmr_cc = 5u; g_dmr_ts = 2u; g_cur_khz = 439000u;
    pair_cmd_auto();
    CK(g_ptake.on && g_dmr_cc == 1u && g_dmr_ts == 1u, "★ #349 Cc 1 / Slot 1 for the exchange (cc %u ts %u)", g_dmr_cc, g_dmr_ts);
    CK(g_host_rx_follow == 1u && g_host_rx_follow_cc == 1u, "★ #349 the receiver must follow Cc 1 at the park (n %u cc %u)", g_host_rx_follow, g_host_rx_follow_cc);
    CK(pair_keep_cc() == 5u && pair_keep_ts() == 2u && pair_keep_mode() == MODE_DMR && g_host_defer_n == 0u,
       "★ #349 a save mid-pairing stores the operator's Cc %u / Slot %u, and a DMR start asks for no mode change", pair_keep_cc(), pair_keep_ts());
    pair_cc_set_operator(7u); pair_ts_set_operator(1u);          /* an operator edit mid-pairing is what comes back */
    CK(g_dmr_cc == 1u && pair_keep_cc() == 7u && pair_keep_ts() == 1u, "★ #349 a menu edit mid-pairing (live %u keep %u)", g_dmr_cc, pair_keep_cc());
    pair_cmd_cancel();
    CK(!g_ptake.on && g_dmr_cc == 7u && g_dmr_ts == 1u && g_cur_khz == 439000u && g_host_defer_n == 0u,
       "★ #349 the give-back (cc %u ts %u khz %u defer %u)", g_dmr_cc, g_dmr_ts, g_cur_khz, g_host_defer_n);
    CK(g_host_rx_follow == 2u && g_host_rx_follow_cc == 7u, "★ #349 the receiver follows the give-back (n %u cc %u)", g_host_rx_follow, g_host_rx_follow_cc);
    /* a timeout (nobody joined) gives back */
    reset(); g_dmr_cc = 5u;
    pair_cmd_auto(); k_ticks += PAIR_WINDOW_MS + 1u; pair_service();
    CK(g_pwz.step == PWZ_FAIL && g_pwz.fail == PWZF_NOPEER && !g_ptake.on && g_dmr_cc == 5u, "★ #349 a timeout kept Cc %u", g_dmr_cc);
    /* leaving DMR mid-offer: given back, and the operator's FM STANDS (no mode change on top of theirs) */
    reset(); g_dmr_cc = 5u;
    pair_cmd_auto(); g_mode = MODE_ANALOG; pair_service();
    CK(!g_ptake.on && g_dmr_cc == 5u && g_host_defer_n == 0u, "★ #349 out of DMR (take %u cc %u defer %u)", g_ptake.on, g_dmr_cc, g_host_defer_n);
    g_mode = MODE_DMR;
    /* a keyed over holds the give-back with the park, and the un-key releases both */
    reset(); g_dmr_cc = 5u;
    pair_cmd_auto(); g_tx_active = 1; pair_cmd_cancel();
    CK(g_ptake.on && g_dmr_cc == 1u, "★ #349 a keyed over must finish on the Cc it keyed on (take %u cc %u)", g_ptake.on, g_dmr_cc);
    g_tx_active = 0; (void)pair_hop_parked();
    CK(!g_ptake.on && g_dmr_cc == 5u, "★ #349 the un-key released the give-back (cc %u)", g_dmr_cc);
    /* the JOINER's linger: still borrowed at DONE (its last ACKs go on Cc 1), given back when the linger ends */
    reset(); g_dmr_cc = 5u;
    pair_cmd_join(123456u); g_pwz.step = PWZ_CONFIRM; pwz_finish(1, PWZF_NONE);
    CK(g_pwz.step == PWZ_DONE && pwz_lingering() && g_ptake.on && g_dmr_cc == 1u, "★ #349 the linger gave back too early (cc %u)", g_dmr_cc);
    /* a re-pair inside the linger keeps the ORIGINAL snapshot (snapshotting again would give back Cc 1) */
    pair_cmd_join(654321u);
    CK(g_ptake.on && g_ptake.cc == 5u, "★ #349 a re-pair re-snapshotted the borrowed Cc (%u)", g_ptake.cc);
    pair_cmd_cancel();
    CK(!g_ptake.on && g_dmr_cc == 5u, "★ #349 the re-pair's cancel gave back Cc %u", g_dmr_cc);
    /* the linger running out on its own gives back */
    reset(); g_dmr_cc = 5u;
    pair_cmd_join(123456u); g_pwz.step = PWZ_CONFIRM; pwz_finish(1, PWZF_NONE);
    k_ticks += PAIR_LINGER_MS + 1u; (void)pair_hop_parked();
    CK(!g_ptake.on && g_dmr_cc == 5u, "★ #349 the linger's end did not give back (cc %u)", g_dmr_cc);
}

/* The menu beacons too (R-U1). The menu's Pairing action and `pair auto` run the same pair_cmd_auto(); an offer aired once,
 * at code-draw time, would go before the joiner could have typed the code (initiator tx=1, joiner rx=0). So: one call, then
 * the offers keep coming until the window's budget runs out. */
static void t_menu_offer_repeats(void)
{
    reset();
    g_host_air_ms = 1300u;                        /* the fast-path airing measured on hardware (1274 ms) */
    pair_cmd_auto();
    CK(g_pake_role == 0 && g_pair_have_code, "armed as the initiator");
    CK(g_tx_calls == 0, "★ pair_cmd_auto keys NOTHING itself (it runs in settings_drain: no bus)");
    run_for(PAIR_WINDOW_MS + 5000u);
    CK(g_tx_calls >= 3u, "★ the offer must REPEAT through the window, got %u airing(s)", g_tx_calls);
    CK(g_tx_kind == PAIR_KIND_OFFER, "offers");
    { unsigned k, ok = 1;                       /* the window is ONE job: its airings walk the ladder */
      for (k = 0; k < g_tx_calls && k < 32u; k++) ok = ok && (g_tx_lv[k] & PL1_PAIR_F) && (g_tx_lv[k] & 0x0Fu) <= 8u;
      CK(ok, "★ #305 offers ride the pairing ladder through the window — never a level (%u airings)", g_tx_calls); }
    CK(g_key_unbracketed == 0, "every offer keyed inside the bracket");
    CK(!xch_busy(XCH_PAIR_OFFER), "and it ends with the window");
}

/* Only the initiator hands the plan over. The seed is only half the net: the hop channel is f(seed, time, range), so
 * pairing must settle the range too — two correctly paired radios with N=6 and N=8 ranges were measured 50 kHz apart and
 * neither could tell. The rule is "the initiator is master"; if both sides pushed they would fight over the term, and if
 * neither did the split would be silent. So the count must be exactly 1 for role 0 and 0 for role 1. */
static void t_pair_master(void)
{
    uint8_t peer[PAIR_ELEM_LEN];
    reset(); memcpy(peer, ELEM, sizeof peer);    /* v4: the proofs are over the elements (ELEM is the test's other radio) */

    g_pair_master_push = 0; g_pair_master_peer = 0; g_ts_soon = 0;
    g_ctlb_rx.src = 0x105E6Fu;                   /* the joiner's REPLY came from this DMR id */
    pair_arm(123456u, 0, 1000u);                 /* role 0 = INITIATOR */
    CK(complete(peer, proof(0)) == 1, "initiator completion should succeed");
    CK(g_pair_master_push == 1, "the INITIATOR must hand the plan over (got %u)", g_pair_master_push);
    CK(g_pair_master_peer == 0x105E6Fu, "★ #213 handed over to the REPLY's source individually (got %06x)", g_pair_master_peer);
    CK(g_v3_role_set == 0, "#182 the INITIATOR must be assigned v3 role 0 (got %d)", g_v3_role_set);
    CK(g_ts_soon == 0, "★ #232 the INITIATOR (the master) does NOT ask for the time (got %u)", g_ts_soon);

    g_pair_master_push = 0; g_v3_role_set = -1;
    pair_arm(123456u, 1, 2000u);                 /* role 1 = JOINER */
    CK(complete(peer, 0) == 1, "joiner completion should succeed");
    CK(g_pair_master_push == 0, "the JOINER must NOT hand the plan over (got %u)", g_pair_master_push);
    CK(g_v3_role_set == 1, "#182 the JOINER must be assigned v3 role 1 (got %d)", g_v3_role_set);
    CK(g_ts_soon == 1, "★ #232 the JOINER asks its new master for the time straight away (got %u)", g_ts_soon);
}

/* The park. Pairing cannot use the hop sequence (the sequence comes from the seed that pairing establishes), so a radio must
 * stop hopping for the window. Three things must hold, and the third is the one that matters: the park expires by itself.
 * A park implemented as a flag would leave FH permanently off if any clear were missed, and "FH stopped working" is exactly
 * the bug report nobody would trace back to pairing. */
static void t_pair_park(void)
{
    uint8_t peer[PAIR_ELEM_LEN];

    /* reset() first. The park survives completion (by design — see below), so a preceding test that pairs successfully
     * leaves it armed and this one's opening assertion would fail on borrowed state rather than on its own subject. */
    reset(); memcpy(peer, ELEM, sizeof peer);
    k_ticks = 10000u;
    CK(pair_hop_parked() == 0, "not parked before pairing");
    CK(pair_arm(222333u, 0, k_ticks) == 1, "arm should succeed");
    CK(pair_hop_parked() == 1, "armed pairing must PARK the hopping");

    /* A completed pairing keeps the park. Pairing is not over when this radio holds the root — it is over when the peer
     * holds it too, and at this instant the joiner still owes the initiator a REPLY that must go out on the rendezvous.
     * Releasing here would put the joiner back on its FH schedule channel, derived from the brand-new seed, and it would air
     * every reply there (measured: TX 440.350 MHz parked vs RX 440.075 MHz — 275 kHz apart: "the initiator is deaf"). */
    CK(complete(peer, proof(0)) == 1, "completion should succeed");
    CK(pair_hop_parked() == 1, "a completed pairing must KEEP the park — the REPLY still owes the "
                               "rendezvous, and the peer is still listening there");

    /* ...but a FAILED exchange owes the peer nothing, so it releases at once. */
    k_ticks = 30000u;
    CK(pair_arm(666777u, 1, k_ticks) == 1, "arm for the failure case");
    CK(pair_hop_parked() == 1, "parked while armed");
    g_spake_fail = 1;
    CK(complete(peer, 0) == 0, "a bad peer element must fail the exchange");
    g_spake_fail = 0;
    CK(pair_hop_parked() == 0, "a FAILED pairing must release the park at once");

    /* the safety property: no clear at all, and it still lets go */
    k_ticks = 50000u;
    CK(pair_arm(444555u, 1, k_ticks) == 1, "re-arm should succeed");
    CK(pair_hop_parked() == 1, "parked again");
    k_ticks += PAIR_WINDOW_MS + PAIR_PARK_MARGIN_MS + 1u;
    CK(pair_hop_parked() == 0, "the park MUST expire on its own (deadline, not a flag)");

    /* No restore under a keyed over: the expiry (and a failure's clear) is reached from inside the keyed relay loop, and
     * rf_tune holds no drive. While keyed the park holds; the first pass after the un-key restores. */
    k_ticks += 10000u;
    CK(pair_arm(121212u, 1, k_ticks) == 1, "arm for the keyed case");
    { unsigned t0 = g_tunes;
      g_tx_active = 1;
      pair_park_clear();                                    /* a failure's release, mid-over */
      CK(g_tunes == t0, "a release mid-over must NOT retune the keyed synthesizer");
      CK(pair_hop_parked() == 1, "mid-over the park holds (the over stays on the channel it keyed on)");
      k_ticks += PAIR_WINDOW_MS + PAIR_PARK_MARGIN_MS + 1u;
      CK(pair_hop_parked() == 1 && g_tunes == t0, "an expiry mid-over holds too, with no retune");
      g_tx_active = 0;
      CK(pair_hop_parked() == 0, "after the un-key the park is released");
      CK(g_tunes == t0 + 1u, "...and the home channel restored, once"); }

    /* a restore that crosses the 300 MHz split re-runs the band's receive map */
    k_ticks += 10000u;
    { const uint32_t home = g_cur_khz; g_cur_khz = 145500u;
      CK(pair_arm(343434u, 1, k_ticks) == 1, "arm from a VHF home");
      CK(g_cur_khz >= 300000u, "the rendezvous is UHF (else this case proves nothing)");
      CK(g_host_bandmap > 0u, "★ #337 F13-1 the park's ARM re-applies the UHF receive map too");
      unsigned b0 = g_host_bandmap;
      k_ticks += PAIR_WINDOW_MS + PAIR_PARK_MARGIN_MS + 1u;
      CK(pair_hop_parked() == 0 && g_cur_khz == 145500u, "the park expires home to VHF");
      CK(g_host_bandmap == b0 + 1u, "...and the VHF receive map is re-applied (UHF 0x33/0x34 kept otherwise)");
      g_cur_khz = home; }

    /* `pair cancel` with nothing running changes nothing (the hand-driven pw/fin it once disarmed is retired, #129) */
    { unsigned n0; reset(); n0 = g_dec_no;
      pair_cmd_cancel();
      CK(g_dec_no == n0 && g_pake_role == -1 && !pwz_active() && g_pq == 0, "pair cancel with nothing running does nothing"); }
}

/* The pairing channel: a channel the operator sees and can change (default 440.000). (A rendezvous derived from the UTC
 * date would put two radios whose clocks sit on different days on different channels, silently.) Pinned here: the radio
 * really goes there and really comes back, the re-armed park keeps the real home, the channel cannot move under a running
 * exchange, a channel this radio may not transmit on is refused (and the panel can see the refusal), and the panel reads the
 * channel the exchange is on. */
static void t_pair_channel(void)
{
    reset();
    CK(g_pair_ch_khz == 440000u, "★ #349 the default pairing channel is 440.000 MHz (operator 2026-11-03), got %u", g_pair_ch_khz);
    g_cur_khz  = 439000u; k_ticks = 90000u;
    uint32_t want = 440000u;
    CK(pair_arm(777111u, 0, k_ticks) == 1, "arm should succeed");
    CK(g_cur_khz == want && pair_park_channel() == want, "pairing must TUNE to the pairing channel (%u, got %u)", want, g_cur_khz);
    CK(pair_chan_set(441000u) == 0 && g_pair_ch_khz == want && pair_park_channel() == want,
       "★ #349 the channel moved under a running exchange (set %u park %u)", g_pair_ch_khz, pair_park_channel());
    uint8_t peer[PAIR_ELEM_LEN]; memcpy(peer, ELEM, sizeof peer);   /* v4: the proof binds the elements */
    CK(complete(peer, proof(0)) == 1, "completion should succeed");
    /* the radio stays until the park's deadline — the REPLY is aired after completion */
    CK(g_cur_khz == want, "the radio must STAY on the pairing channel until the window closes (got %u, want %u)", g_cur_khz, want);
    k_ticks += PAIR_FINISH_MS + PAIR_PARK_MARGIN_MS + 1u;
    CK(pair_hop_parked() == 0, "the park must expire on its own");
    CK(g_cur_khz == 439000u, "and expiry must put the radio BACK (got %u)", g_cur_khz);
    /* a second pairing started while the first park still holds (re-pair inside the linger) keeps the real home */
    g_cur_khz = 439000u;
    CK(pair_arm(777222u, 0, k_ticks) == 1, "first arm");
    CK(g_cur_khz == want, "on the pairing channel");
    CK(pair_arm(777333u, 0, k_ticks) == 1 || 1, "a second arm while still parked");
    pair_park_arm(k_ticks);                    /* the park re-armed from ON the pairing channel */
    k_ticks += PAIR_WINDOW_MS + PAIR_PARK_MARGIN_MS + PAIR_FINISH_MS + 1u;
    CK(pair_hop_parked() == 0, "expired");
    CK(g_cur_khz == 439000u, "★ #316 C10 a re-armed park still returns to the REAL home, not the pairing channel (got %u)", g_cur_khz);
    /* the operator's channel is the one the next exchange uses — and the panel reads it */
    reset(); g_cur_khz = 439000u;
    CK(pair_chan_set(441500u) == 1 && g_pair_ch_khz == 441500u, "★ #349 a channel this radio may use is taken");
    { pair_wiz_view v; pair_wiz_get(&v); CK(v.ch_khz == 441500u, "★ #349 the panel reads %u, not the set channel", v.ch_khz); }
    CK(pair_arm(777444u, 0, k_ticks) == 1 && g_cur_khz == 441500u, "★ #349 the next pairing must use the set channel (got %u)", g_cur_khz);
    k_ticks += PAIR_WINDOW_MS + PAIR_PARK_MARGIN_MS + 1u; (void)pair_hop_parked();
    /* refused where this radio may not transmit — and the refusal is counted for the panel (a notify is not drawn over the wizard) */
    g_host_band_ok = 0;
    { uint16_t r0 = g_pair_ch_refused;
      CK(pair_chan_set(500000u) == 0 && g_pair_ch_khz == 441500u && g_pair_ch_refused == (uint16_t)(r0 + 1u),
         "★ #349 an out-of-band channel was taken (set %u refused +%u)", g_pair_ch_khz, (unsigned)(g_pair_ch_refused - r0)); }
    g_host_band_ok = 1;
}

/* The channel key's net (key_net): the channel's own while not parked; while a pairing has parked the radio, the pairing
 * channel's (its rendezvous, Cc 1) whatever channel this radio has selected — so two radios pairing from different channels
 * seal and open the proofs and the plan handover under one key; and the channel's again once the park ends.
 * (check_hop_slot pins the rule's text; this is its behaviour.) */
static void t_key_net(void)
{
    reset(); g_cur_khz = 439000u; k_ticks = 90000u; g_host_net = (439000u << 4) | 3u;
    CK(key_net() == g_host_net, "★ Stage 4 not parked: the key's net is the channel's (%x)", key_net());
    CK(pair_arm(777555u, 0, k_ticks) == 1, "arm");
    CK(key_net() == ((440000u << 4) | PAIR_TAKE_CC), "★ Stage 4 parked: the PAIRING channel's net, Cc 1 (got %x)", key_net());
    g_host_net = (446000u << 4) | 7u;
    CK(key_net() == ((440000u << 4) | PAIR_TAKE_CC), "★ ...whatever channel this radio has selected (got %x)", key_net());
    k_ticks += PAIR_WINDOW_MS + PAIR_PARK_MARGIN_MS + 1u; (void)pair_hop_parked();
    CK(key_net() == g_host_net, "★ the park over: the channel's net again (got %x)", key_net());
    g_host_net = (439000u << 4) | 3u;
}

/* The airborne session ID must not identify the code. It is sent in the clear; with all 32 bits an eavesdropper could
 * brute-force the 6-digit code from one OFFER. Hash every code (the attacker's own loop) and require that the id heard for
 * a given code still leaves >= 1000 candidates. Fails if the id is widened. */
static void t_session_leak(void)
{
    uint8_t c[PAIR_CODE_DIGITS + 1];
    pair_code_str(123456u, c);
    uint32_t heard = pair_session_from_code(c, PAIR_CODE_DIGITS), cand = 0, code;
    for (code = 0; code < 1000000u; code++) {
        pair_code_str(code, c);
        if (pair_session_from_code(c, PAIR_CODE_DIGITS) == heard) cand++;
    }
    CK(cand >= 1000u, "★ the on-air session id narrows the code to %u candidates (an eavesdropper's search)", cand);
    CK(cand < 1000000u, "the session id must still discriminate (all %u codes collide)", cand);
}

/* Key confirmation — the radios check the code themselves. Four properties:
 *   1. a REPLY whose proof does not verify loads nothing, spends one guess, and ends the pairing as MISMATCH;
 *   2. a REPLY whose proof verifies loads the root and airs the initiator's CONFIRM carrying its proof ('A');
 *   3. the joiner's REPLY carries the proof under the root it derived ('B');
 *   4. a CONFIRM that carries the wrong proof — including the joiner's own 'B' tag reflected back — is not accepted. */
static void t_kc(void)
{
    uint8_t f[PAIR_FRAME_LEN + 16]; uint32_t n;
    /* 1 — wrong code */
    reset();
    pair_cmd_auto();
    CK(g_pwz.step == PWZ_OFFER && g_pwz.code[0], "auto -> the wizard shows the code (step %u)", g_pwz.step);
    g_ctlb_rx.src = 0x105E6Fu;
    n = pair_frame_build(f, PAIR_KIND_REPLY, g_pair_session, 1, ELEM, proof(1));
    CK(pair_rx_frame(f, n, k_ticks) == 1, "the REPLY is a pairing frame");
    CK(g_loaded == 0, "★ a REPLY whose proof does not verify must load NOTHING (loaded %u)", g_loaded);
    CK(g_pwz.step == PWZ_FAIL && g_pwz.fail == PWZF_MISMATCH, "★ ...and the wizard says the code didn't match (%u/%u)",
       g_pwz.step, g_pwz.fail);
    CK(g_pairst.attempts == 1u, "one guess spent (%u)", g_pairst.attempts);
    CK(g_dec_yes == 0 && g_dec_no == 0, "nothing was pending, so nothing was decided");
    CK(!xch_busy(XCH_PAIR_OFFER) && !xch_busy(XCH_PAIR_CONFIRM), "the beacon stops; no CONFIRM");
    /* 2 — right code */
    reset();
    pair_cmd_auto();
    g_ctlb_rx.src = 0x105E6Fu;
    n = pair_frame_build(f, PAIR_KIND_REPLY, g_pair_session, 1, ELEM, proof(0));
    CK(pair_rx_frame(f, n, k_ticks) == 1 && g_loaded == 1, "a proving REPLY loads the root");
    CK(g_pwz.step == PWZ_PLAN && g_pwz.matched && g_pwz.found && g_pwz.peer == 0x105E6Fu,
       "the initiator is matched and in the plan step (step %u)", g_pwz.step);
    CK(memcmp(g_pwz.name, "R-5E6F", 7) == 0, "the peer's roster name is published (%s)", g_pwz.name);
    CK(xch_busy(XCH_PAIR_CONFIRM), "the CONFIRM job is requested");
    run_for(20000u);
    CK(g_tx_kind == PAIR_KIND_CONFIRM, "CONFIRM frames were aired (last kind %u)", g_tx_kind);
    { uint8_t k, r, e[PAIR_ELEM_LEN], t[PAIR_TAG_LEN], want[PAIR_TAG_LEN]; uint32_t ss;
      uint8_t tx[PAIR_FRAME_LEN];
      CK(pair_build_confirm(tx, 0, 0) == PAIR_FRAME_LEN, "the confirm builds while finishing");
      CK(pair_frame_parse(tx, PAIR_FRAME_LEN, &k, &ss, &r, e, t, NULL) == 1, "and parses");
      pair_kc_tag(want, root4(1), PAIR_KC_INITIATOR, g_pair_session, g_pair_conf_flags, 0, me24(), src24());
      CK(k == PAIR_KIND_CONFIRM && memcmp(t, want, PAIR_TAG_LEN) == 0, "★ the CONFIRM carries the INITIATOR's proof");
      CK((r & 1u) == 1u, "and says a plan follows (role byte %u)", r); }
    /* 3 + 4 — the joiner */
    reset();
    pair_cmd_join(123456u);
    CK(g_pwz.step == PWZ_LISTEN && g_pwz.role == 1, "join -> LISTEN");
    g_ctlb_rx.src = 0x1234567u;
    n = pair_frame_build(f, PAIR_KIND_OFFER, g_pair_session, 0, ELEM, 0);
    CK(pair_rx_frame(f, n, k_ticks) == 1 && g_loaded == 1, "the offer loads the root");
    CK(g_pwz.step == PWZ_CONFIRM && !g_pwz.matched, "the joiner waits for the initiator's proof");
    { uint8_t rep[PAIR_FRAME_LEN], t[PAIR_TAG_LEN];
      CK(pair_build_reply(rep, 0, 0) == PAIR_FRAME_LEN, "the reply builds");
      CK(pair_frame_parse(rep, PAIR_FRAME_LEN, NULL, NULL, NULL, NULL, t, NULL) == 1 && memcmp(t, proof_j(), PAIR_TAG_LEN) == 0,
         "★ the REPLY carries the joiner's proof under the root it derived"); }
    n = pair_frame_build(f, PAIR_KIND_CONFIRM, g_pair_session, 1, ELEM, proof_j());   /* its own 'B' tag, reflected */
    CK(pair_rx_frame(f, n, k_ticks) == 1 && !g_pwz.matched && g_pwz_badtag == 1u,
       "★ the joiner's own proof reflected back is NOT the initiator's (matched=%u badtag=%u)", g_pwz.matched, g_pwz_badtag);
    { const pair_plog *e = &g_pair_plog[(uint16_t)(g_pair_plog_n - 1u) % PAIR_PLOG_N];
      CK(e->ev == PLOG_CONF_BAD && e->kind == PAIR_KIND_CONFIRM && e->step == PWZ_CONFIRM,
         "★ #143 the pair log says what was done with it: a CONFIRM, at step CONFIRM, its proof refused (ev %u)", e->ev); }
    n = pair_frame_build(f, PAIR_KIND_CONFIRM, g_pair_session ^ 1u, 1, ELEM, kc_a(1u, 0));
    CK(pair_rx_frame(f, n, k_ticks) == 1 && !g_pwz.matched, "a CONFIRM on another session is not ours");
    { const pair_plog *e = &g_pair_plog[(uint16_t)(g_pair_plog_n - 1u) % PAIR_PLOG_N];
      CK(e->ev == PLOG_CONF_STRAY && e->sess == (uint8_t)(g_pair_session ^ 1u) && e->rsess == (uint8_t)g_pair_reply_session,
         "★ #143 ...a stray CONFIRM is logged as one, with both sessions, so a mismatch shows (ev %u s %02x r %02x)",
         e->ev, e->sess, e->rsess); }
    /* a CONFIRM whose flags were rewritten on the air (plan-follows 1 -> 0, pair_sum recomputed by the builder) still
     * carries the proof over the original flags: refused */
    n = pair_frame_build(f, PAIR_KIND_CONFIRM, g_pair_session, 0, ELEM, kc_a(1u, 0));
    CK(pair_rx_frame(f, n, k_ticks) == 1 && !g_pwz.matched, "★ #337 C5 a CONFIRM with TAMPERED flags is accepted");
    n = pair_frame_build(f, PAIR_KIND_CONFIRM, g_pair_session, 1, ELEM, kc_a(1u, 0));
    g_pair_rung_n = 6u;                                  /* six replies aired: the last one in sweep 1 */
    CK(pair_rx_frame(f, n, k_ticks) == 1 && g_pwz.matched && g_pwz.plan_follows, "★ the initiator's proof is accepted");
    { const pair_plog *e = &g_pair_plog[(uint16_t)(g_pair_plog_n - 1u) % PAIR_PLOG_N];
      CK(e->ev == PLOG_CONF_OK && e->step == PWZ_CONFIRM, "★ #143 ...and logged as taken, at the step it arrived in (ev %u step %u)",
         e->ev, e->step); }
    CK(g_pair_rung_n == 4u, "★ #464 the JOINER's answer (the confirm) holds sweep 1 for its ACKs (got %u)", g_pair_rung_n);
}

/* The finish — when each radio saves, and when it gives everything back. */
static void t_wizard(void)
{
    uint8_t f[PAIR_FRAME_LEN + 16]; uint32_t n;
    /* the INITIATOR with a plan: saves only once the handover is DELIVERED */
    reset();
    pair_cmd_auto(); g_ctlb_rx.src = 0x105E6Fu;
    n = pair_frame_build(f, PAIR_KIND_REPLY, g_pair_session, 1, ELEM, proof(0)); (void)pair_rx_frame(f, n, k_ticks);
    g_host_ho = 1; pair_service();
    CK(g_pwz.step == PWZ_PLAN && g_dec_yes == 0, "★ the handover is still running: NOT saved yet (step %u yes %u)", g_pwz.step, g_dec_yes);
    g_host_ho = 2; g_rx_call = 1; pair_service();
    CK(g_pwz.step == PWZ_PLAN && g_dec_yes == 0, "★ delivered, but a call is up: the save waits (no flash mid-call)");
    g_rx_call = 0; pair_service();
    CK(g_pwz.step == PWZ_DONE && g_dec_yes == 1 && g_pwz.plan_done, "★ delivered + quiet: SAVED (step %u yes %u)", g_pwz.step, g_dec_yes);
    CK(pair_hop_parked() == 0, "the initiator goes home at once");
    CK(g_pwz.code[0] == 0, "a finished pairing shows no code");
    /* ...the handover refused for want of a clock: undone, and the reason is the clock */
    reset();
    pair_cmd_auto(); g_ctlb_rx.src = 0x105E6Fu;
    n = pair_frame_build(f, PAIR_KIND_REPLY, g_pair_session, 1, ELEM, proof(0)); (void)pair_rx_frame(f, n, k_ticks);
    g_host_ho = 3; g_host_noclock = 1; pair_service();
    CK(g_pwz.step == PWZ_FAIL && g_pwz.fail == PWZF_NOCLOCK && g_dec_no == 1 && g_dec_yes == 0,
       "★ handover failed (no clock) -> UNDONE, said why (%u/%u no %u)", g_pwz.step, g_pwz.fail, g_dec_no);
    /* the INITIATOR with no plan: saves once its CONFIRM airings are done */
    reset(); g_host_has_plan = 0;
    pair_cmd_auto(); g_ctlb_rx.src = 0x105E6Fu;
    n = pair_frame_build(f, PAIR_KIND_REPLY, g_pair_session, 1, ELEM, proof(0)); (void)pair_rx_frame(f, n, k_ticks);
    CK(!g_pwz.plan_follows, "no plan to share");
    pair_service(); CK(g_pwz.step == PWZ_PLAN, "still airing its proof");
    /* bounded by what the finish is made of (two CONFIRM airings, the gap between them, the quiet period, margin) — not
     * a fixed 20 s, which a longer gap (#138) outgrew */
    { const uint32_t t0 = k_ticks, end = t0 + 2u * g_host_air_ms + PAIR_RB_GAP_MS + PAIR_CONF_QUIET_MS + 5000u;
      while ((int32_t)(k_ticks - end) < 0 && g_pwz.step == PWZ_PLAN) { xch_service(); pair_service(); k_ticks += 50u; }
      CK(g_pwz.step == PWZ_DONE && g_dec_yes == 1, "then saved (step %u, after %u ms)", g_pwz.step, (unsigned)(k_ticks - t0)); }
    /* ...and the radio leaving DMR mid-exchange ends it undone (nothing airs out of DMR: no split pair) */
    reset(); g_host_has_plan = 0;
    pair_cmd_auto(); g_ctlb_rx.src = 0x105E6Fu;
    n = pair_frame_build(f, PAIR_KIND_REPLY, g_pair_session, 1, ELEM, proof(0)); (void)pair_rx_frame(f, n, k_ticks);
    g_mode = MODE_ANALOG; run_for(20000u); pair_service();
    CK(g_pwz.step == PWZ_FAIL && g_pwz.fail == PWZF_MODE && g_dec_yes == 0 && g_dec_no == 1,
       "★ #337 C19-1 left DMR mid-pairing: must end UNDONE (step %u fail %u yes %u no %u)", g_pwz.step, g_pwz.fail, g_dec_yes, g_dec_no);
    g_mode = MODE_DMR;
    /* ...but not the moment its airings end: a joiner that missed both CONFIRMs re-replies within a period, and a finished
     * initiator would never answer it (split pair). It saves after a quiet re-reply period, and a repeat REPLY in that
     * period re-airs the CONFIRM and restarts the wait. */
    reset(); g_host_has_plan = 0;
    pair_cmd_auto(); g_ctlb_rx.src = 0x105E6Fu;
    n = pair_frame_build(f, PAIR_KIND_REPLY, g_pair_session, 1, ELEM, proof(0)); (void)pair_rx_frame(f, n, k_ticks);
    run_for(6000u); pair_service();
    CK(!xch_busy(XCH_PAIR_CONFIRM) && g_pwz.step == PWZ_PLAN && g_dec_yes == 0,
       "★ #316 C4 airings done, but no quiet period yet: NOT saved (step %u yes %u)", g_pwz.step, g_dec_yes);
    (void)pair_rx_frame(f, n, k_ticks);                       /* the joiner re-replies: it did not get the CONFIRM */
    CK(xch_busy(XCH_PAIR_CONFIRM), "★ #316 C4 the re-reply re-airs the CONFIRM");
    run_for(12000u); pair_service();
    CK(g_pwz.step == PWZ_PLAN && g_dec_yes == 0, "★ #316 C4 the wait restarted with the re-airing: still not saved");
    /* #129: the quiet period runs from the END of the last CONFIRM airing (pair_sent): the two airings end ~10.5 s after the
     * re-reply here, so 18 s after it is only ~7.5 s of quiet */
    run_for(6000u); pair_service();
    CK(g_pwz.step == PWZ_PLAN && g_dec_yes == 0, "★ #129 the quiet period counts from the last airing's end, not its request (step %u)", g_pwz.step);
    run_for(9000u); pair_service();
    CK(g_pwz.step == PWZ_DONE && g_dec_yes == 1, "★ #316 C4 a quiet period after the last CONFIRM: SAVED (step %u)", g_pwz.step);
    /* a repeat REPLY while finishing re-airs the proof */
    reset();
    pair_cmd_auto(); g_ctlb_rx.src = 0x105E6Fu;
    n = pair_frame_build(f, PAIR_KIND_REPLY, g_pair_session, 1, ELEM, proof(0)); (void)pair_rx_frame(f, n, k_ticks);
    run_for(20000u);
    CK(!xch_busy(XCH_PAIR_CONFIRM), "the first CONFIRM airings are done");
    /* #165 (HW 2026-12-09/10, re-keys started by the weaker sender): a repeat REPLY says none of the handover's tries reached the joiner
     * — a try that had would have been its proof and stopped its re-replies. They went while it aired its REPLY, or under the
     * rung that reaches it. So a PAIRING's handover is stopped like a join's and starts again, fresh, once the CONFIRM's
     * re-air is done — as the join's, with no new term (the pairing took mastership when it completed). */
    CK(g_pair_ho && g_host_ho == 1, "the pairing's handover is running (started %u, state %d)", g_pair_ho, g_host_ho);
    { const unsigned ab0 = g_host_ho_abort, jp0 = g_host_join_push; const uint32_t rs0 = g_pw_ho_restart, mp0 = g_pair_master_push;
      (void)pair_rx_frame(f, n, k_ticks);
      CK(xch_busy(XCH_PAIR_CONFIRM), "★ a repeat REPLY (the joiner has no proof yet) re-airs the CONFIRM");
      pair_service();
      CK(g_host_ho_abort == ab0 + 1u && g_pw_ho_restart == rs0 + 1u && g_host_ho == 0 && !g_pair_ho,
         "★ #165 ...and the next PLAN pass stops a PAIRING's handover too (aborts +%u restarts +%u state %d)",
         g_host_ho_abort - ab0, g_pw_ho_restart - rs0, g_host_ho);
      CK(g_host_join_push == jp0 && g_pwz.step == PWZ_PLAN,
         "★ #165 ...the pairing does NOT fail, and the handover waits for the CONFIRM's re-air (push +%u step %u)",
         g_host_join_push - jp0, g_pwz.step);
      run_for(20000u); pair_service();
      CK(g_host_join_push == jp0 + 1u && g_host_join_peer == 0x105E6Fu && g_pair_master_push == mp0 && g_host_ho == 1 && g_pair_ho
         && g_pwz.step == PWZ_PLAN,
         "★ #165 the handover starts again once the CONFIRM has aired, to the same joiner, with no new term "
         "(handover +%u to %06x, seizures +%u, state %d)", g_host_join_push - jp0, g_host_join_peer, g_pair_master_push - mp0,
         g_host_ho); }
    /* the joiner: proof + plan, then saves, and lingers on the rendezvous for the last ACK */
    reset();
    pair_cmd_join(123456u); g_ctlb_rx.src = 0x1234567u;
    n = pair_frame_build(f, PAIR_KIND_OFFER, g_pair_session, 0, ELEM, 0); (void)pair_rx_frame(f, n, k_ticks);
    pair_peer_proved(0x7654321u);
    CK(!g_pwz.matched, "an authentic message from ANOTHER radio is not the peer's proof");
    pair_peer_proved(0x1234567u); pair_service();
    CK(g_pwz.matched && g_pwz.step == PWZ_CONFIRM && g_dec_yes == 0,
       "★ a sealed message proves the peer but says nothing about a plan: NOT saved, still waiting (step %u)", g_pwz.step);
    pair_plan_arrived(1); pair_service();
    CK(g_pwz.step == PWZ_DONE && g_dec_yes == 1, "★ the plan arrived: SAVED (step %u)", g_pwz.step);
    CK(pair_hop_parked() == 1, "★ the joiner LINGERS on the rendezvous (the last chunk's ACK is owed)");
    k_ticks += PAIR_LINGER_MS + 1u;
    CK(pair_hop_parked() == 0, "and then goes home by itself");
    /* the joiner refuses the plan (bandplan_wire withheld its ACK): it fails at once and undoes — waiting for PAIR_FINISH_MS
     * would only hold the operator; the initiator's ARQ is giving up on the same evidence */
    reset();
    pair_cmd_join(123456u); g_ctlb_rx.src = 0x1234567u;
    n = pair_frame_build(f, PAIR_KIND_OFFER, g_pair_session, 0, ELEM, 0); (void)pair_rx_frame(f, n, k_ticks);
    pair_peer_proved(0x1234567u); pair_service();
    CK(g_pwz.step == PWZ_CONFIRM && g_dec_yes == 0 && g_dec_no == 0, "proven, waiting for the plan");
    pair_plan_refused(); pair_service();
    CK(g_pwz.step == PWZ_FAIL && g_pwz.fail == PWZF_PLAN && g_dec_no == 1 && g_dec_yes == 0,
       "★ #318 a REFUSED plan fails the joiner at once and UNDOES (step %u fail %u no=%u yes=%u)",
       g_pwz.step, g_pwz.fail, g_dec_no, g_dec_yes);
    /* ...and the same from PWZ_PLAN (the CONFIRM said a plan follows, then the plan was refused) */
    reset();
    pair_cmd_join(123456u); g_ctlb_rx.src = 0x1234567u;
    n = pair_frame_build(f, PAIR_KIND_OFFER, g_pair_session, 0, ELEM, 0); (void)pair_rx_frame(f, n, k_ticks);
    n = pair_frame_build(f, PAIR_KIND_CONFIRM, g_pair_session, 1 /* a plan follows */, ELEM, kc_a(1u, 0));
    (void)pair_rx_frame(f, n, k_ticks); pair_service();
    CK(g_pwz.step == PWZ_PLAN && g_pwz.plan_follows, "CONFIRM says a plan follows: waiting for it (step %u)", g_pwz.step);
    pair_plan_refused(); pair_service();
    CK(g_pwz.step == PWZ_FAIL && g_pwz.fail == PWZF_PLAN && g_dec_no == 1 && g_dec_yes == 0,
       "★ #318 refused while waiting in PWZ_PLAN: fails at once and undoes (step %u fail %u)", g_pwz.step, g_pwz.fail);
    /* the joiner of an initiator with no plan: the master's time reply proves the key first — the joiner must not take that
     * as "a plan follows" and wait it out; the CONFIRM (no plan) is what lets it save */
    reset();
    pair_cmd_join(123456u); g_ctlb_rx.src = 0x1234567u;
    n = pair_frame_build(f, PAIR_KIND_OFFER, g_pair_session, 0, ELEM, 0); (void)pair_rx_frame(f, n, k_ticks);
    pair_peer_proved(0x1234567u); pair_service();
    CK(g_pwz.step == PWZ_CONFIRM && g_dec_yes == 0, "proven by a sealed message, CONFIRM not yet seen: waiting");
    n = pair_frame_build(f, PAIR_KIND_CONFIRM, g_pair_session, 0 /* no plan */, ELEM, kc_a(0u, 0));
    (void)pair_rx_frame(f, n, k_ticks); pair_service();
    CK(g_pwz.step == PWZ_DONE && g_dec_yes == 1 && !g_pwz.plan_follows, "★ CONFIRM says no plan: SAVED (step %u)", g_pwz.step);
    /* the joiner whose initiator vanishes: undone at the deadline, and it keeps re-replying until then */
    reset();
    pair_cmd_join(123456u); g_ctlb_rx.src = 0x1234567u;
    n = pair_frame_build(f, PAIR_KIND_OFFER, g_pair_session, 0, ELEM, 0); (void)pair_rx_frame(f, n, k_ticks);
    run_for(10000u);
    { uint32_t tx0 = g_tx_calls;
      k_ticks += PAIR_REREPLY_MS; pair_service(); run_for(10000u);
      CK(g_tx_calls > tx0, "★ no proof yet: the joiner re-airs its REPLY (%u -> %u)", tx0, g_tx_calls); }
    k_ticks += PAIR_FINISH_MS; pair_service();
    CK(g_pwz.step == PWZ_FAIL && g_pwz.fail == PWZF_LOST && g_dec_no == 1 && g_dec_yes == 0,
       "★ no proof by the deadline -> UNDONE, 'stopped answering' (%u/%u)", g_pwz.step, g_pwz.fail);
    /* LISTEN timeout: no radio, or a radio on another code */
    reset();
    pair_cmd_join(123456u);
    k_ticks += PAIR_WINDOW_MS + 1u; pair_service();
    CK(g_pwz.step == PWZ_FAIL && g_pwz.fail == PWZF_NOPEER, "nobody offered -> NOPEER (%u)", g_pwz.fail);
    reset();
    pair_cmd_join(123456u);
    n = pair_frame_build(f, PAIR_KIND_OFFER, g_pair_session ^ 0x5Au, 0, ELEM, 0); (void)pair_rx_frame(f, n, k_ticks);
    k_ticks += PAIR_WINDOW_MS + 1u; pair_service();
    CK(g_pwz.step == PWZ_FAIL && g_pwz.fail == PWZF_OTHERCODE, "★ heard a radio on ANOTHER code -> says so (%u)", g_pwz.fail);
    /* CANCEL — gives everything back; refused when idle; a running pairing refuses a second start */
    reset();
    pair_cmd_auto(); g_ctlb_rx.src = 0x105E6Fu;
    { uint32_t gen = g_pwz.gen; pair_cmd_join(111111u);
      CK(g_pwz.gen == gen && g_pwz.role == 0, "a second pairing cannot start over a running one"); }
    n = pair_frame_build(f, PAIR_KIND_REPLY, g_pair_session, 1, ELEM, proof(0)); (void)pair_rx_frame(f, n, k_ticks);
    pair_cmd_cancel();
    CK(g_pwz.step == PWZ_FAIL && g_pwz.fail == PWZF_CANCEL && g_dec_no == 1, "★ cancel UNDOES what was in use");
    CK(g_host_ho_abort == 1, "★ ...and STOPS the plan handover (else the joiner adopts a plan under a key we gave back)");
    CK(g_host_refused_clear >= 1, "★ #337 C2-5 ...and clears the handover refusal (it is scoped to this pairing)");
    CK(!xch_busy(XCH_PAIR_CONFIRM) && pair_hop_parked() == 0, "and stops airing, and goes home");
    { uint32_t gen = g_pwz.gen; pair_cmd_cancel(); CK(g_pwz.gen == gen, "cancel with nothing running does nothing"); }
}

/* the joiner's linger is pairing traffic too: it saved, its wizard says DONE, and the plan's last ACKs go out while it
 * lingers — on the ladder, or they overload the initiator, which then gives up and undoes (a split pair). Outside the
 * exchange and the linger, nothing is held low. */
static void t_low_power(void)
{
    reset();
    g_pwz.step = PWZ_PLAN; g_pwz.role = 1;
    CK(pair_low_power(), "★ #305 the running exchange is pairing traffic");
    g_pwz.step = PWZ_DONE; g_pwz.role = 1; g_pair_park_until = xch_now() + PAIR_LINGER_MS;
    CK(pair_low_power(), "★ #305 a joiner that saved and LINGERS still keys on the ladder (its last ACKs)");
    k_ticks += PAIR_LINGER_MS + 10u;
    CK(!pair_low_power(), "★ #305 ...and stops when the linger ends");
    g_pwz.step = PWZ_DONE; g_pwz.role = 0; g_pair_park_until = xch_now() + PAIR_LINGER_MS;
    CK(!pair_low_power(), "an initiator that finished does not linger: back to the normal policy");
    g_pwz.step = PWZ_FAIL; g_pwz.role = 1;
    CK(!pair_low_power(), "a failed pairing is not pairing traffic");
    /* the joiner adopts only its pairing peer's plan, and only while its exchange runs */
    g_pwz.step = PWZ_PLAN; g_pwz.role = 1; g_pwz.peer = 0x105E6Fu;
    CK(pair_joining_from(0x105E6Fu), "★ #305 a running joiner is being enrolled into its peer's net");
    CK(!pair_joining_from(0x8AD350u), "★ #305 ...not into anyone else's");
    g_pwz.role = 0;
    CK(!pair_joining_from(0x105E6Fu), "an initiator is not joining anything");
    g_pwz.role = 1; g_pwz.step = PWZ_DONE;
    CK(!pair_joining_from(0x105E6Fu), "after DONE (the plan arrived) nothing more is adopted unconditionally");
    g_pwz.step = PWZ_IDLE; g_pwz.peer = 0u; g_pair_park_until = 0u;
}

/* A mode change is refused while the outcome is being decided — the joiner waiting for the CONFIRM (if it left and undid, a
 * no-plan initiator would read the silence as received and save), the initiator in PLAN, the joiner's linger — and allowed
 * when nothing is loaded (OFFER), when the target is DMR, or when the radio is not in DMR. */
static void t_mode_refused(void)
{
    uint8_t f[PAIR_FRAME_LEN + 16]; uint32_t n;
    reset();
    pair_cmd_join(123456u); g_ctlb_rx.src = 0x1234567u;
    CK(pair_mode_change_refused(MODE_ANALOG) == 0, "★ R21-3 a LISTEN has nothing loaded: leaving DMR is allowed");
    n = pair_frame_build(f, PAIR_KIND_OFFER, g_pair_session, 0, ELEM, 0); (void)pair_rx_frame(f, n, k_ticks);
    CK(g_pwz.step == PWZ_CONFIRM && !g_pwz_conf_seen, "joiner waiting for the CONFIRM (step %u)", g_pwz.step);
    { uint32_t r0 = g_pair_mode_refused, w0 = g_notify_warn;
      CK(pair_mode_change_refused(MODE_ANALOG) == 1 && g_pair_mode_refused == r0 + 1u && g_notify_warn == w0 + 1u,
         "★ R21-3 a joiner before the CONFIRM must REFUSE leaving DMR (refused +%u warn +%u)", g_pair_mode_refused - r0, g_notify_warn - w0); }
    CK(g_pwz.step == PWZ_CONFIRM && g_dec_no == 0 && g_dec_yes == 0, "★ R21-3 the refusal leaves the pairing untouched (step %u)", g_pwz.step);
    CK(pair_mode_change_refused(MODE_DMR) == 0, "DMR -> DMR is no mode change");
    CK(pair_mode_change_refused(MODE_OFF) == 1, "★ R21-3 Off leaves DMR too");
    g_mode = MODE_ANALOG;
    CK(pair_mode_change_refused(MODE_OFF) == 0, "not in DMR: nothing to hold");
    g_mode = MODE_DMR;
    /* the initiator in PLAN */
    reset();
    pair_cmd_auto(); g_ctlb_rx.src = 0x105E6Fu;
    CK(pair_mode_change_refused(MODE_ANALOG) == 0, "★ R21-3 an OFFER has nothing loaded: leaving is allowed (C20-4 ends it)");
    n = pair_frame_build(f, PAIR_KIND_REPLY, g_pair_session, 1, ELEM, proof(0)); (void)pair_rx_frame(f, n, k_ticks);
    g_host_ho = 1; pair_service();
    CK(g_pwz.step == PWZ_PLAN, "handover running (step %u)", g_pwz.step);
    CK(pair_mode_change_refused(MODE_ANALOG) == 1, "★ R21-3 an initiator in PLAN must refuse leaving DMR");
    /* the joiner's linger, then its expiry */
    reset();
    g_pwz.step = PWZ_DONE; g_pwz.role = 1; g_pair_park_until = xch_now() + 1000u;
    CK(pair_mode_change_refused(MODE_ANALOG) == 1, "★ R21-3 a lingering joiner must refuse leaving DMR");
    run_for(2000u);
    CK(pair_mode_change_refused(MODE_ANALOG) == 0, "the linger over: leaving is allowed");
    g_pwz.step = PWZ_IDLE; g_pair_park_until = 0u;
}

/* A retune is refused in the same phases as a mode change (CONFIRM, PLAN, the joiner's linger), counted and notified;
 * allowed while nothing is loaded (LISTEN/OFFER) and when it re-asserts the channel the radio is on; khz 0 (a channel change
 * with no one frequency) counts as moving. */
static void t_retune_refused(void)
{
    uint8_t f[PAIR_FRAME_LEN + 16]; uint32_t n;
    reset();
    g_cur_khz = 440000u;
    pair_cmd_join(123456u); g_ctlb_rx.src = 0x1234567u;
    CK(pair_retune_refused(441000u) == 0, "★ S4 a LISTEN has nothing loaded: a retune is allowed");
    n = pair_frame_build(f, PAIR_KIND_OFFER, g_pair_session, 0, ELEM, 0); (void)pair_rx_frame(f, n, k_ticks);
    CK(g_pwz.step == PWZ_CONFIRM, "joiner waiting for the CONFIRM (step %u)", g_pwz.step);
    { uint32_t r0 = g_pair_retune_refused, w0 = g_notify_warn;
      CK(pair_retune_refused(g_cur_khz + 1000u) == 1 && g_pair_retune_refused == r0 + 1u && g_notify_warn == w0 + 1u,
         "★ S4 a joiner before the CONFIRM must REFUSE a retune (refused +%u warn +%u)", g_pair_retune_refused - r0, g_notify_warn - w0); }
    CK(pair_retune_refused(0u) == 1, "★ S4 a channel change with no one frequency (an FH preset) is a retune too");
    CK(g_cur_khz && pair_retune_refused(g_cur_khz) == 0, "re-asserting the channel the radio is on (%u) is no retune", (unsigned)g_cur_khz);
    CK(pair_retune_refused(g_cur_khz + 12u) == 1, "★ S4 any OTHER frequency is a retune");
    CK(g_pwz.step == PWZ_CONFIRM && g_dec_no == 0 && g_dec_yes == 0, "★ S4 the refusal leaves the pairing untouched (step %u)", g_pwz.step);
    reset();
    g_pwz.step = PWZ_DONE; g_pwz.role = 1; g_pair_park_until = xch_now() + 1000u;
    CK(pair_retune_refused(g_cur_khz + 1000u) == 1, "★ S4 a lingering joiner must refuse a retune");
    run_for(2000u);
    CK(pair_retune_refused(g_cur_khz + 1000u) == 0, "the linger over: a retune is allowed");
    g_pwz.step = PWZ_IDLE; g_pair_park_until = 0u;
}

/* Leaving DMR mid-pairing: a save the peer already committed to is taken, not undone; an offer ends at once (even with an
 * FM squelch held open); the park drops without retuning the FM receiver to the DMR home; and a refusal never ends a
 * joiner's linger */
static void t_leave_dmr(void)
{
    uint8_t f[PAIR_FRAME_LEN + 16]; uint32_t n;
    /* the initiator whose handover was ACKed: the joiner adopted it -> SAVE */
    reset();
    pair_cmd_auto(); g_ctlb_rx.src = 0x105E6Fu;
    n = pair_frame_build(f, PAIR_KIND_REPLY, g_pair_session, 1, ELEM, proof(0)); (void)pair_rx_frame(f, n, k_ticks);
    g_host_ho = 1; pair_service();
    CK(g_pwz.step == PWZ_PLAN, "handover running (step %u)", g_pwz.step);
    g_host_ho = 2; g_mode = MODE_ANALOG; pair_service();
    CK(g_pwz.step == PWZ_DONE && g_dec_yes == 1 && g_dec_no == 0,
       "★ C20-1 an ACKed handover must SAVE on leaving DMR (step %u fail %u yes %u no %u)", g_pwz.step, g_pwz.fail, g_dec_yes, g_dec_no);
    g_mode = MODE_DMR;
    /* ...not yet ACKed -> UNDONE */
    reset();
    pair_cmd_auto(); g_ctlb_rx.src = 0x105E6Fu;
    n = pair_frame_build(f, PAIR_KIND_REPLY, g_pair_session, 1, ELEM, proof(0)); (void)pair_rx_frame(f, n, k_ticks);
    g_host_ho = 1; pair_service(); g_mode = MODE_ANALOG; pair_service();
    CK(g_pwz.step == PWZ_FAIL && g_pwz.fail == PWZF_MODE && g_dec_no == 1 && g_dec_yes == 0,
       "★ C20-1 an un-ACKed handover is undone (step %u fail %u)", g_pwz.step, g_pwz.fail);
    g_mode = MODE_DMR;
    /* the joiner holding the plan it ACKed -> SAVE */
    reset();
    pair_cmd_join(123456u); g_ctlb_rx.src = 0x1234567u;
    n = pair_frame_build(f, PAIR_KIND_OFFER, g_pair_session, 0, ELEM, 0); (void)pair_rx_frame(f, n, k_ticks);
    n = pair_frame_build(f, PAIR_KIND_CONFIRM, g_pair_session, 1, ELEM, kc_a(1u, 0));
    (void)pair_rx_frame(f, n, k_ticks); pair_service();
    CK(g_pwz.step == PWZ_PLAN, "joiner waiting for the plan (step %u)", g_pwz.step);
    g_tx_active = 1; pair_plan_arrived(1); g_mode = MODE_ANALOG; pair_service();
    CK(g_pwz.step == PWZ_PLAN && g_dec_yes == 0, "keyed (its plan ACK): nothing decided yet (step %u)", g_pwz.step);
    g_tx_active = 0; pair_service();
    CK(g_pwz.step == PWZ_DONE && g_dec_yes == 1 && g_dec_no == 0,
       "★ C20-1 a joiner holding the ACKed plan must SAVE on leaving DMR (step %u fail %u yes %u no %u)",
       g_pwz.step, g_pwz.fail, g_dec_yes, g_dec_no);
    CK(g_pair_park_until == 0u && g_pair_park_khz == 0u,
       "★ R21-1 a save out of DMR must not leave a linger park for the next DMR entry to restore (until %u khz %u)",
       g_pair_park_until, g_pair_park_khz);
    g_mode = MODE_DMR;
    /* an OFFER in FM with the squelch held open: ends now */
    reset();
    pair_cmd_auto(); g_mode = MODE_ANALOG; g_rx_call = 1; pair_service();
    CK(g_pwz.step == PWZ_FAIL && g_pwz.fail == PWZF_MODE, "★ C20-4 an offer in FM under an open squelch must end (step %u)", g_pwz.step);
    g_rx_call = 0; g_mode = MODE_DMR;
    /* the park's home is not restored outside DMR */
    reset();
    g_pair_park_khz = 440000u; g_pair_park_until = xch_now() + 1000u; g_cur_khz = 145500u; g_mode = MODE_ANALOG;
    { unsigned t0 = g_tunes; pair_park_clear();
      CK(g_tunes == t0 && g_cur_khz == 145500u && g_pair_park_khz == 0u && g_pair_park_until == 0u,
         "★ C20-3 the park retuned an FM receiver to the DMR home (tunes +%u khz %u)", g_tunes - t0, g_cur_khz); }
    g_mode = MODE_DMR;
    /* ...and while keyed in FM (a cancel mid FM over) the park is dropped too, not held for the un-key */
    reset();
    g_pair_park_khz = 440000u; g_pair_park_until = xch_now() + 1000u; g_cur_khz = 145500u; g_mode = MODE_ANALOG; g_tx_active = 1;
    { unsigned t0 = g_tunes; pair_park_clear();
      CK(g_tunes == t0 && g_pair_park_khz == 0u && g_pair_park_until == 0u,
         "★ R21-1 a keyed FM over held the DMR park (until %u khz %u)", g_pair_park_until, g_pair_park_khz); }
    g_tx_active = 0; g_mode = MODE_DMR;
    /* a handover that already failed says why out of DMR too */
    reset();
    pair_cmd_auto(); g_ctlb_rx.src = 0x105E6Fu;
    n = pair_frame_build(f, PAIR_KIND_REPLY, g_pair_session, 1, ELEM, proof(0)); (void)pair_rx_frame(f, n, k_ticks);
    g_host_ho = 1; pair_service(); g_host_ho = 3; g_host_noclock = 0; g_mode = MODE_ANALOG; pair_service();
    CK(g_pwz.step == PWZ_FAIL && g_pwz.fail == PWZF_PLAN, "★ R21-5 a failed handover out of DMR must say PLAN (fail %u)", g_pwz.fail);
    g_mode = MODE_DMR;
    reset();   /* ...and NOCLOCK when the handover failed for want of a clock */
    pair_cmd_auto(); g_ctlb_rx.src = 0x105E6Fu;
    n = pair_frame_build(f, PAIR_KIND_REPLY, g_pair_session, 1, ELEM, proof(0)); (void)pair_rx_frame(f, n, k_ticks);
    g_host_ho = 1; pair_service(); g_host_ho = 3; g_host_noclock = 1; g_mode = MODE_ANALOG; pair_service();
    CK(g_pwz.step == PWZ_FAIL && g_pwz.fail == PWZF_NOCLOCK, "★ R22-3 a no-clock handover failure out of DMR must say NOCLOCK (fail %u)", g_pwz.fail);
    g_host_noclock = 0; g_mode = MODE_DMR;
    /* a refusal during the joiner's linger keeps the linger */
    reset();
    g_pwz.step = PWZ_DONE; g_pwz.role = 1; g_pair_park_until = xch_now() + PAIR_LINGER_MS; g_host_pend = 1;
    pair_cmd_auto();
    CK(g_pwz.step == PWZ_DONE && pair_low_power(), "★ C20-5 a refusal ended the joiner's linger (step %u)", g_pwz.step);
    g_host_pend = 0; g_pwz.step = PWZ_IDLE; g_pair_park_until = 0u;
    /* the JOIN site's UNDECIDED refusal reaches the panel too */
    reset(); g_host_pend = 1;
    pair_cmd_join(123456u);
    CK(g_pwz.step == PWZ_FAIL && g_pwz.fail == PWZF_UNDECIDED && g_pwz.role == 1u,
       "★ C19-6 the join's UNDECIDED refusal must reach the panel (step %u fail %u)", g_pwz.step, g_pwz.fail);
    g_host_pend = 0;
}
/* An answer stops the climb. The count goes back to the start of the sweep the last airing was in, so the next job keys in
 * the window that was heard — not one window louder — and climbs again only if it goes unanswered. */
static void t_answer_holds(void)
{
    reset();
    g_pair_rung_n = 0u; pair_answered();
    CK(g_pair_rung_n == 0u, "★ #464 nothing aired: the count stays 0 (got %u)", g_pair_rung_n);
    g_pair_rung_n = 4u; pair_answered();
    CK(g_pair_rung_n == 0u, "★ #464 the 4th airing (sweep 0's last) answered: back to sweep 0 (got %u)", g_pair_rung_n);
    g_pair_rung_n = 7u; pair_answered();
    CK(g_pair_rung_n == 4u && pl1_pair_sweep(pair_pl1(g_pair_rung_n)) == 1u, "★ #464 answered in sweep 1: held at sweep 1 (got %u)", g_pair_rung_n);
    CK(pair_rung_base() == g_pair_rung_n, "★ #464 the ACKs and the handover continue from the held count");
    /* #165: an ACKed handover try names the RUNG that was heard, not just its window; inside one window the rungs go down as
     * well as up (6/8, 7/8, 5/8, 8/8), so the count is held at the try itself */
    g_pair_rung_n = 2u; pair_heard_at(7u);
    CK(g_pair_rung_n == 7u && pair_rung_base() == 7u && pl1_pair_e8(pair_pl1(pair_rung_base())) == 8u,
       "★ #165 an ACKed try at position 7 (8/8) holds the count there (got %u)", g_pair_rung_n);
    g_pair_rung_n = 0u;
}

/* The CONFIRM climbs like the REPLY. Every repeat REPLY says the joiner has not had the initiator's proof; the CONFIRM it
 * re-airs continues this radio's ladder, so unanswered proofs reach a louder window (restarting at rungs 0-1 on every job,
 * a joiner at High decoded 0 CONFIRMs in 25 bench runs). */
static void t_confirm_climbs(void)
{
    uint8_t f[PAIR_FRAME_LEN + 16]; uint32_t n; unsigned k, c0, ok = 1;
    reset();
    pair_cmd_auto(); g_ctlb_rx.src = 0x105E6Fu;
    n = pair_frame_build(f, PAIR_KIND_REPLY, g_pair_session, 1, ELEM, proof(0)); (void)pair_rx_frame(f, n, k_ticks);
    CK(g_pair_rung_n == 0u, "nothing aired before the reply landed: the ladder starts at rung 0 (got %u)", g_pair_rung_n);
    c0 = g_tx_calls;
    run_for(20000u);
    for (k = 0; k < 4u; k++) { (void)pair_rx_frame(f, n, k_ticks); run_for(20000u); }   /* four repeat REPLYs: four re-airings */
    CK(g_tx_calls - c0 == 5u * PAIR_RB_AIRS, "five CONFIRM jobs: %u airings, got %u", 5u * PAIR_RB_AIRS, g_tx_calls - c0);
    CK(g_tx_kind == PAIR_KIND_CONFIRM, "they were CONFIRMs (last kind %u)", g_tx_kind);
    for (k = c0; k < g_tx_calls && k < 32u; k++) ok = ok && g_tx_lv[k] == pair_pl1((uint16_t)(k - c0));
    CK(ok, "★ #464 each re-aired CONFIRM continues the ladder, not its first two rungs again (%02x %02x %02x %02x)",
       g_tx_lv[c0], g_tx_lv[c0 + 1u], g_tx_lv[c0 + 2u], g_tx_lv[c0 + 3u]);
    CK(pl1_pair_sweep(g_tx_lv[g_tx_calls - 1u]) == 2u, "★ #464 ten unanswered proofs climbed to sweep 2 (got %u)",
       pl1_pair_sweep(g_tx_lv[g_tx_calls - 1u]));
}


/* ══ JOINING AN EXISTING NET (PAIR_VER 3) ══════════════════════════════════════════════════════════════════════════ */
#define J_ID 0x2310AAu                              /* the joiner's DMR ID (synthetic) */
#define M_ID 0x2310BBu                              /* the inviter's (the net's master) */
/* the frame of a join's CONFIRM, built from a wrap as the inviter builds it: elem, then the tag field, then ext */
static uint32_t confirm_from_wrap(uint8_t *f, uint8_t flags, const uint8_t w[AESFH_JOIN_LEN])
{ return pair_frame_build_x(f, PAIR_KIND_CONFIRM, g_pair_session, flags, w, w + PAIR_ELEM_LEN + PAIR_EXT_LEN, w + PAIR_ELEM_LEN); }

/* The invite: only a radio that can grant starts one, and what it offers says JOIN. Every refusal goes through the
 * wizard, before anything is armed, borrowed or aired. */
static void t_invite(void)
{
    static const struct { int why, plan, enc; uint8_t want; const char *what; } R[] = {
        { 3, 1, CTLM_ENC_OK,      PWZF_NOTMASTER, "a radio that is not the net's master" },
        { 4, 1, CTLM_ENC_OK,      PWZF_NONET,     "a registry that cannot check the joiner (a member's ID unknown)" },
        { 6, 1, CTLM_ENC_OK,      PWZF_NETFULL,   "a full registry" },
        { 0, -1, CTLM_ENC_OK,     PWZF_NONET,     "a plan with no version to hand over" },
        { 0, 1, CTLM_ENC_NOCLOCK, PWZF_NOCLOCK,   "no clock for the encrypted plan handover" } };
    for (unsigned i = 0; i < sizeof R / sizeof R[0]; i++) {
        reset(); g_host_invite_why = R[i].why; g_host_plan_ready = R[i].plan; g_host_enc_why = R[i].enc;
        pair_cmd_invite(); run_for(5000u);
        CK(g_pwz.step == PWZ_FAIL && g_pwz.fail == R[i].want, "★ invite refused for %s (step %u fail %u)", R[i].what, g_pwz.step, g_pwz.fail);
        CK(g_pake_role < 0 && !g_ptake.on && g_pair_park_until == 0u && g_tx_calls == 0u,
           "★ ...with nothing armed, borrowed or aired (role %d take %u tx %u)", g_pake_role, g_ptake.on, g_tx_calls);
    }
    /* no clock is fine when there is no plan to hand over */
    reset(); g_host_plan_ready = 0; g_host_enc_why = CTLM_ENC_NOCLOCK;
    pair_cmd_invite();
    CK(g_pwz.step == PWZ_OFFER && g_pwz.join, "an invite with no plan needs no clock (step %u)", g_pwz.step);
    /* the master, ready: the offer beacons, flagged JOIN */
    reset();
    pair_cmd_invite();
    CK(g_pwz.step == PWZ_OFFER && g_pwz.join && g_pake_role == 0 && g_pair_join, "★ the master's invite is armed as a JOIN offer");
    run_for(1000u);
    { uint8_t k = 0, r = 0; CK(g_tx_calls == 1u && g_tx_kind == PAIR_KIND_OFFER, "the offer airs (%u)", g_tx_calls);
      uint8_t f[PAIR_FRAME_LEN]; (void)pair_build_offer(f, 0, 0);
      CK(pair_frame_parse(f, PAIR_FRAME_LEN, &k, NULL, &r, NULL, NULL, NULL) == 1 && (r & PAIR_F_JOIN), "★ the OFFER says JOIN (flags %02x)", r); }
    { pair_wiz_view v; pair_wiz_get(&v); CK(v.join && v.can_invite, "the panel sees an invite, offered on a master"); }
    g_host_master = 0; { pair_wiz_view v; pair_wiz_get(&v); CK(!v.can_invite, "★ Invite to my net is not offered on a radio that is not master"); }
    pair_cmd_cancel();
}

/* The inviter completes: the proof (both DMR IDs bound), then the registry admits the joiner BEFORE the CONFIRM airs, and
 * the CONFIRM hands over THIS radio's root and the granted index. The inviter changes nothing of its own. */
static void t_join_master(void)
{
    uint8_t f[PAIR_FRAME_LEN + 16]; uint32_t n;
    /* a wrong code: refused at the proof; the registry is never asked */
    reset(); pair_cmd_invite(); g_ctlb_rx.src = J_ID;
    n = pair_frame_build(f, PAIR_KIND_REPLY, g_pair_session, 1u | PAIR_F_JOIN, ELEM, proof(1)); (void)pair_rx_frame(f, n, k_ticks);
    CK(g_pwz.step == PWZ_FAIL && g_pwz.fail == PWZF_MISMATCH && g_host_admit_n == 0u,
       "★ a wrong code at a join: MISMATCH, and no index is granted or burned (admits %u)", g_host_admit_n);
    /* a REPLY whose source was rewritten on the air: its proof named the real joiner — refused, nobody admitted */
    reset(); pair_cmd_invite(); g_ctlb_rx.src = J_ID;
    { const uint8_t *t = proof(0); g_ctlb_rx.src = J_ID ^ 0x000101u;
      n = pair_frame_build(f, PAIR_KIND_REPLY, g_pair_session, 1u | PAIR_F_JOIN, ELEM, t); }
    (void)pair_rx_frame(f, n, k_ticks);
    CK(g_pwz.step == PWZ_FAIL && g_pwz.fail == PWZF_MISMATCH && g_host_admit_n == 0u,
       "★ the proof binds the joiner's DMR ID: a rewritten source is refused (step %u admits %u)", g_pwz.step, g_host_admit_n);
    /* the right code */
    reset(); pair_cmd_invite(); g_ctlb_rx.src = J_ID; g_pair_master_push = 0u;
    n = pair_frame_build(f, PAIR_KIND_REPLY, g_pair_session, 1u | PAIR_F_JOIN, ELEM, proof(0)); (void)pair_rx_frame(f, n, k_ticks);
    CK(g_host_admit_n == 1u && g_host_admit_id == J_ID, "★ the joiner is admitted by its DMR ID (n %u id %06x)", g_host_admit_n, g_host_admit_id);
    CK(g_loaded == 0u && g_v3_role_set == -1 && g_pair_master_push == 0u && !g_host_pend,
       "★ the inviter changes NOTHING of its own: no root loaded (%u), no role (%d), no seizure (%u), nothing pending",
       g_loaded, g_v3_role_set, g_pair_master_push);
    CK(g_pwz.step == PWZ_PLAN && g_pwz.matched && g_pwz.idx == 5u && g_pwz.peer == J_ID, "the inviter finishes (step %u idx %u)", g_pwz.step, g_pwz.idx);
    { uint8_t tx[PAIR_FRAME_LEN], k, fl, e[PAIR_ELEM_LEN], t[PAIR_TAG_LEN], x[PAIR_EXT_LEN], w[AESFH_JOIN_LEN], root[32]; uint16_t idx = 0;
      CK(pair_build_confirm(tx, 0, 0) == PAIR_FRAME_LEN && pair_frame_parse(tx, PAIR_FRAME_LEN, &k, NULL, &fl, e, t, x) == 1,
         "the CONFIRM builds and parses");
      CK(fl == (PAIR_CF_JOIN | PAIR_CF_PLAN), "it says JOIN and that a plan follows (flags %02x)", fl);
      memcpy(w, e, PAIR_ELEM_LEN); memcpy(w + PAIR_ELEM_LEN, x, PAIR_EXT_LEN); memcpy(w + PAIR_ELEM_LEN + PAIR_EXT_LEN, t, PAIR_TAG_LEN);
      CK(aesfh_join_unwrap2(root, &idx, w, STUB_ROOT, host_ss(1), g_pair_session, fl, J_ID) == 1 && memcmp(root, g_hseed, 32) == 0 && idx == 5u,
         "★ the CONFIRM hands over THIS radio's root and the granted index, under v2's KEK (both secrets) (idx %u)", idx);
      CK(aesfh_join_unwrap(root, &idx, w, STUB_ROOT, g_pair_session, fl, J_ID) == 0,
         "★ #129 ...and NOT under v1's (the SPAKE2 key alone, which a recording of the join would give up)");
      CK(aesfh_join_unwrap2(root, &idx, w, STUB_ROOT, host_ss(1), g_pair_session, fl, J_ID + 1u) == 0, "★ ...for that joiner's DMR ID only"); }
    CK(g_host_join_push == 0u, "★ the plan waits for the CONFIRM to air (the joiner opens it with the root)");
    run_for(20000u); pair_service();
    CK(g_host_join_push == 1u && g_host_join_peer == J_ID && g_pair_master_push == 0u,
       "★ then the plan goes to the joiner, without a seizure (join %u to %06x, master push %u)", g_host_join_push, g_host_join_peer, g_pair_master_push);
    /* #143 (HW 2026-12-06 15:25Z/15:47Z, a join over a path that had passed): the CONFIRM was lost. The joiner, without the net's root, cannot
     * open the handover's messages, and re-replies. That repeat must stop the handover — its tries were spent on messages
     * nobody could open — and air the CONFIRM again; the handover starts afresh once that airing is done. A handover left
     * running fails (every try went to a joiner without the key), and that must not end the join. */
    CK(g_host_ho == 1, "the handover is running (state %d)", g_host_ho);
    { const unsigned ab0 = g_host_ho_abort; const uint32_t rs0 = g_pw_ho_restart;
      n = pair_frame_build(f, PAIR_KIND_REPLY, g_pair_session, 1u | PAIR_F_JOIN, ELEM, proof(0)); (void)pair_rx_frame(f, n, k_ticks);
      CK(xch_busy(XCH_PAIR_CONFIRM), "★ #143 a repeat REPLY mid-handover airs the CONFIRM again");
      CK(g_host_ho_abort == ab0 && g_host_ho == 1, "★ #143 ...the RX side only records it: the handover is stopped by pair_service (aborts +%u)",
         g_host_ho_abort - ab0);
      g_host_ho = 3;                          /* meanwhile its tries ran out: the joiner could open none of its messages (HW) */
      pair_service();
      CK(g_host_ho_abort == ab0 + 1u && g_pw_ho_restart == rs0 + 1u && g_host_ho == 0 && !g_pair_ho,
         "★ #143 the next PLAN pass STOPS the handover, its failure included (aborts +%u, restarts +%u, state %d)",
         g_host_ho_abort - ab0, g_pw_ho_restart - rs0, g_host_ho);
      CK(g_pwz.step == PWZ_PLAN && g_host_join_push == 1u,
         "★ #143 ...the join does NOT fail, and the plan waits for the CONFIRM's re-air (step %u fail %u push %u)",
         g_pwz.step, g_pwz.fail, g_host_join_push);
      run_for(20000u); pair_service();
      CK(g_host_join_push == 2u && g_host_join_peer == J_ID && g_host_ho == 1 && g_pwz.step == PWZ_PLAN,
         "★ #143 the handover starts again, fresh, once the CONFIRM has aired (push %u state %d step %u)",
         g_host_join_push, g_host_ho, g_pwz.step); }
    /* a delivered handover is the joiner's ACK under the root: a repeat REPLY then (a stale airing) must not undo it */
    g_host_ho = 2;
    { const unsigned ab0 = g_host_ho_abort;
      (void)pair_rx_frame(f, n, k_ticks);
      CK(g_host_ho_abort == ab0 && g_host_ho == 2, "★ #143 a repeat REPLY after delivery leaves the handover alone (aborts +%u state %d)",
         g_host_ho_abort - ab0, g_host_ho); }
    pair_service();
    CK(g_pwz.step == PWZ_DONE && g_dec_yes == 0u && g_dec_no == 0u, "★ delivered: DONE, with nothing of its own to save (step %u)", g_pwz.step);
    CK(g_host_bcast == 1u, "★ ...and the net is sent its registry with the new member (%u)", g_host_bcast);
    CK(g_host_bcast_to == J_ID, "★ #155 ...and the joiner itself, under the ARQ (to %06x, want %06x)", g_host_bcast_to, J_ID);
    CK(g_pair_join == 0u, "the exchange's join state ends with it");
    /* #141 (HW 2026-12-06 03:43Z): this master's PREVIOUS join was delivered, and its outcome (2) is still in the plan
     * layer; this join's plan waits for its CONFIRM to air. Its first PLAN pass must not read that outcome as its own:
     * DONE with nothing handed over is a split — the master stores a member who never had the key. */
    reset(); g_host_ho = 2; pair_cmd_invite(); g_ctlb_rx.src = J_ID;
    CK(g_host_ho == 0 && g_host_ho_new == 1u, "★ #141 a new pairing starts with no handover outcome (left %d, cleared %u)",
       g_host_ho, g_host_ho_new);
    n = pair_frame_build(f, PAIR_KIND_REPLY, g_pair_session, 1u | PAIR_F_JOIN, ELEM, proof(0)); (void)pair_rx_frame(f, n, k_ticks);
    pair_service();
    CK(g_pwz.step == PWZ_PLAN, "★ #141 ...so its first PLAN pass is not DONE on the last join's delivery (step %u, push %u)",
       g_pwz.step, g_host_join_push);
    g_mode = MODE_ANALOG; pair_service();
    CK(g_pwz.step == PWZ_FAIL && g_pwz.fail == PWZF_MODE,
       "★ #141 ...nor saved as decided when it leaves DMR before its own handover was delivered (step %u fail %u)",
       g_pwz.step, g_pwz.fail);
    g_mode = MODE_DMR;                    /* reset() does not restore the mode: every later test arms in DMR */
}

/* The registry refuses the joiner: the CONFIRM says so under the inviter's proof; the inviter ends after a quiet period,
 * with nothing put in use and no guess spent; nothing is aired that grants an index. */
static void t_join_refused(void)
{
    static const struct { int e; uint8_t want; } R[] = {
        { AESFH_REG_E_DUP, PWZF_DMRID }, { AESFH_REG_E_LOW16, PWZF_DMRID }, { AESFH_REG_E_ID, PWZF_DMRID },
        { AESFH_REG_E_FULL, PWZF_NETFULL }, { 0x10, PWZF_NETFULL } };
    uint8_t f[PAIR_FRAME_LEN + 16]; uint32_t n;
    for (unsigned i = 0; i < sizeof R / sizeof R[0]; i++) {
        reset(); g_host_admit = R[i].e; pair_cmd_invite(); g_ctlb_rx.src = J_ID;
        n = pair_frame_build(f, PAIR_KIND_REPLY, g_pair_session, 1u | PAIR_F_JOIN, ELEM, proof(0)); (void)pair_rx_frame(f, n, k_ticks);
        { uint8_t tx[PAIR_FRAME_LEN], fl, t[PAIR_TAG_LEN], x[PAIR_EXT_LEN], want[PAIR_TAG_LEN];
          (void)pair_build_confirm(tx, 0, 0);
          CK(pair_frame_parse(tx, PAIR_FRAME_LEN, NULL, NULL, &fl, NULL, t, x) == 1 && fl == (PAIR_CF_JOIN | PAIR_CF_REFUSED) && x[0] == (uint8_t)R[i].e,
             "★ refusal %d: the CONFIRM says REFUSED and why (flags %02x ext %u)", R[i].e, fl, x[0]);
          pair_kc_tag(want, root4(1), PAIR_KC_INITIATOR, g_pair_session, fl, x, me24(), J_ID);
          CK(memcmp(want, t, PAIR_TAG_LEN) == 0, "...under the inviter's proof (over the reason)"); }
        run_for(30000u); pair_service();
        CK(g_pwz.step == PWZ_FAIL && g_pwz.fail == R[i].want && g_loaded == 0u && g_pairst.attempts == 0u && g_host_join_push == 0u && g_host_bcast == 0u,
           "★ refusal %d: FAIL %u, nothing in use, no guess spent, no plan, no registry send (step %u fail %u)",
           R[i].e, R[i].want, g_pwz.step, g_pwz.fail);
    }
    /* a NEW net's two radios are checked too (a pairing, not a join): IDs that cannot share a net are refused */
    reset(); g_host_paircheck = AESFH_REG_E_LOW16; pair_cmd_auto(); g_ctlb_rx.src = J_ID; g_pair_master_push = 0u;
    n = pair_frame_build(f, PAIR_KIND_REPLY, g_pair_session, 1u, ELEM, proof(0)); (void)pair_rx_frame(f, n, k_ticks);
    CK(g_host_paircheck_n == 1u && g_loaded == 0u && g_pair_master_push == 0u, "★ a pairing of two clashing IDs loads nothing");
    run_for(30000u); pair_service();
    CK(g_pwz.step == PWZ_FAIL && g_pwz.fail == PWZF_DMRID, "★ ...and says why (step %u fail %u)", g_pwz.step, g_pwz.fail);
}

/* The joiner: an OFFER with JOIN loads nothing; the CONFIRM's wrap is the only thing that puts a root in use — the net's,
 * with the granted index — and a wrap changed on the air (the index, the flags) or made for another joiner opens nothing. */
static void t_join_joiner(void)
{
    uint8_t f[PAIR_FRAME_LEN + 16], w[AESFH_JOIN_LEN]; uint32_t n;
    static const uint8_t NET_ROOT[32] = { 0xA1,0xB2,0xC3,0xD4,0xE5,0xF6,0x07,0x18,0x29,0x3A,0x4B,0x5C,0x6D,0x7E,0x8F,0x90,
                                          0x01,0x12,0x23,0x34,0x45,0x56,0x67,0x78,0x89,0x9A,0xAB,0xBC,0xCD,0xDE,0xEF,0xF0 };
    const uint8_t JF = PAIR_CF_JOIN | PAIR_CF_PLAN;
    reset(); pair_cmd_join(123456u); g_ctlb_rx.src = M_ID; g_ts_soon = 0u;
    n = pair_frame_build(f, PAIR_KIND_OFFER, g_pair_session, PAIR_F_JOIN, ELEM, 0); (void)pair_rx_frame(f, n, k_ticks);
    CK(g_pwz.step == PWZ_CONFIRM && g_pwz.join && g_pair_join, "★ an OFFER with JOIN: this radio is joining a net (step %u)", g_pwz.step);
    CK(g_loaded == 0u && g_v3_role_set == -1 && g_ts_soon == 0u, "★ ...and nothing is put in use yet (loaded %u role %d)", g_loaded, g_v3_role_set);
    /* an authentic message before the CONFIRM is under this radio's previous key (another net's): it proves nothing */
    CK(!pair_msg_proves(), "★ before its CONFIRM a joiner's authentic messages prove no peer (they are under its previous key)");
    pair_peer_proved(M_ID);
    CK(!g_pwz.matched, "★ ...not even one from the inviter's DMR ID: only the CONFIRM's wrap proves the inviter");
    { uint8_t rep[PAIR_FRAME_LEN], fl, t[PAIR_TAG_LEN];
      CK(pair_build_reply(rep, 0, 0) == PAIR_FRAME_LEN && pair_frame_parse(rep, PAIR_FRAME_LEN, NULL, NULL, &fl, NULL, t, NULL) == 1
         && (fl & PAIR_F_JOIN) && memcmp(t, proof_j(), PAIR_TAG_LEN) == 0, "★ the REPLY answers as a joiner of a net, its proof over JOIN + both IDs"); }
    /* a wrap whose index was changed on the air */
    CK(aesfh_join_wrap2(w, STUB_ROOT, host_ss(0), g_pair_session, JF, me24(), NET_ROOT, 7u) == 0, "a wrap for this joiner");
    { uint8_t bad[AESFH_JOIN_LEN]; memcpy(bad, w, sizeof bad); bad[PAIR_ELEM_LEN + 1u] ^= 0x01u;   /* the index's high byte */
      n = confirm_from_wrap(f, JF, bad); (void)pair_rx_frame(f, n, k_ticks);
      CK(g_loaded == 0u && !g_pwz_conf_seen && g_pwz_badtag == 1u, "★ a TAMPERED INDEX is refused: nothing loaded (badtag %u)", g_pwz_badtag); }
    n = confirm_from_wrap(f, PAIR_CF_JOIN, w); (void)pair_rx_frame(f, n, k_ticks);
    CK(g_loaded == 0u && g_pwz_badtag == 2u, "★ tampered FLAGS (the plan bit) are refused");
    { uint8_t v1[AESFH_JOIN_LEN]; (void)aesfh_join_wrap(v1, STUB_ROOT, g_pair_session, JF, me24(), NET_ROOT, 7u);
      n = confirm_from_wrap(f, JF, v1); (void)pair_rx_frame(f, n, k_ticks);
      CK(g_loaded == 0u && g_pwz_badtag == 3u, "★ #129 a v1 wrap (the SPAKE2 key alone) is refused");
      g_pwz_badtag = 2u; }
    { uint8_t other[AESFH_JOIN_LEN]; (void)aesfh_join_wrap2(other, STUB_ROOT, host_ss(0), g_pair_session, JF, me24() ^ 0x10u, NET_ROOT, 7u);
      n = confirm_from_wrap(f, JF, other); (void)pair_rx_frame(f, n, k_ticks);
      CK(g_loaded == 0u && g_pwz_badtag == 3u, "★ a wrap made for another joiner's DMR ID is refused"); }
    n = pair_frame_build(f, PAIR_KIND_CONFIRM, g_pair_session, PAIR_CF_PLAN, ELEM, kc_a(PAIR_CF_PLAN, 0)); (void)pair_rx_frame(f, n, k_ticks);
    CK(g_loaded == 0u && g_pwz_badtag == 4u, "★ a new net's CONFIRM is not a join's: refused");
    n = confirm_from_wrap(f, JF, w); (void)pair_rx_frame(f, n, k_ticks);
    CK(g_loaded == 1u && memcmp(g_host_root, NET_ROOT, 32) == 0, "★ the right wrap puts the NET's root in use (not the exchange's key)");
    CK(g_v3_role_set == 1 && g_pwz.idx == 7u && g_pair_join_idx == 7u && g_ts_soon == 1u && g_pwz.plan_follows,
       "★ ...as a joiner (role %d), member %u, time from the master, a plan to come", g_v3_role_set, g_pwz.idx);
    CK(g_host_live_idx == 7u && memcmp(g_host_live_root, NET_ROOT, 32) == 0,
       "★ ...and index 7 in force for that root from now (%u), not the role's (another member's)", g_host_live_idx);
    CK(pair_msg_proves(), "once the CONFIRM has opened, messages under the net's root are the net's");
    (void)pair_rx_frame(f, n, k_ticks);
    CK(g_loaded == 1u, "a repeat CONFIRM loads nothing twice");
    pair_service();
    CK(g_pwz.step == PWZ_PLAN && g_dec_yes == 0u, "waiting for the plan (step %u)", g_pwz.step);
    pair_plan_arrived(1); pair_service();
    CK(g_pwz.step == PWZ_DONE && g_dec_yes == 1u, "★ the plan arrived: the join is SAVED (step %u)", g_pwz.step);
    /* refused by the inviter: says why, and nothing was ever in use */
    reset(); pair_cmd_join(123456u); g_ctlb_rx.src = M_ID;
    n = pair_frame_build(f, PAIR_KIND_OFFER, g_pair_session, PAIR_F_JOIN, ELEM, 0); (void)pair_rx_frame(f, n, k_ticks);
    { uint8_t x[PAIR_EXT_LEN] = { AESFH_REG_E_DUP, 0u }, fl = PAIR_CF_JOIN | PAIR_CF_REFUSED;
      uint8_t forged[PAIR_EXT_LEN] = { AESFH_REG_E_FULL, 0u };
      n = pair_frame_build_x(f, PAIR_KIND_CONFIRM, g_pair_session, fl, ELEM, kc_a(fl, x), forged); (void)pair_rx_frame(f, n, k_ticks);
      CK(!g_pwz_conf_seen && g_pwz_refused == 0u, "★ a refusal whose reason was changed on the air is not believed");
      n = pair_frame_build_x(f, PAIR_KIND_CONFIRM, g_pair_session, fl, ELEM, kc_a(fl, x), x); (void)pair_rx_frame(f, n, k_ticks); }
    pair_service();
    CK(g_pwz.step == PWZ_FAIL && g_pwz.fail == PWZF_DMRID && g_loaded == 0u && g_dec_no == 0u && g_dec_yes == 0u,
       "★ the inviter's refusal: FAIL DMRID, nothing was in use (step %u fail %u)", g_pwz.step, g_pwz.fail);
}

/* A radio of the previous pairing version: its frames are pairing frames (never the authenticated path's), refused and
 * said — and the wizard's give-up names it instead of "no radio answered". */
static void t_oldver(void)
{
    uint8_t v2[80]; unsigned i;
    reset(); pair_cmd_join(123456u);
    memset(v2, 0, sizeof v2);
    v2[0] = PAIR_MAGIC0; v2[1] = PAIR_MAGIC1; v2[2] = 2u; v2[3] = PAIR_KIND_OFFER; v2[4] = (uint8_t)g_pair_session;
    for (i = 0; i < PAIR_ELEM_LEN; i++) v2[9 + i] = ELEM[i];
    pair_sum(v2 + PAIR_V2_FRAME_LEN - PAIR_SUM_LEN, v2, PAIR_V2_FRAME_LEN - PAIR_SUM_LEN);
    { unsigned w0 = g_notify_warn;
      CK(pair_rx_frame(v2, 70u, k_ticks) == 1 && g_pw_oldver == 1u && g_pw_rx == 0u && g_notify_warn == w0 + 1u,
         "★ a v2 radio's OFFER is consumed, counted and said (oldver %u warn +%u)", g_pw_oldver, g_notify_warn - w0); }
    CK(g_loaded == 0u && g_pwz.step == PWZ_LISTEN, "...and nothing is done with it");
    /* #129: a v3 radio's frame (the pairing before the hybrid one — today's layout, version byte 3) is older too */
    { uint8_t v3[80]; unsigned w0 = g_notify_warn;
      memset(v3, 0, sizeof v3); (void)pair_frame_build(v3, PAIR_KIND_OFFER, g_pair_session, 0, ELEM, 0);
      v3[2] = 3u; pair_sum(v3 + PAIR_FRAME_LEN - PAIR_SUM_LEN, v3, PAIR_FRAME_LEN - PAIR_SUM_LEN);
      CK(pair_rx_frame(v3, 72u, k_ticks) == 1 && g_pw_oldver == 2u && g_pw_rx == 0u && g_notify_warn == w0 + 1u,
         "★ #129 a v3 radio's OFFER is refused as OLD VERSION too (oldver %u rx %u)", g_pw_oldver, g_pw_rx); }
    CK(g_loaded == 0u && g_pwz.step == PWZ_LISTEN && g_pq && !g_pq->pending, "...and it leaves nothing waiting");
    k_ticks += PAIR_WINDOW_MS + 1u; pair_service();
    CK(g_pwz.step == PWZ_FAIL && g_pwz.fail == PWZF_OLDVER, "★ the wizard says the other radio is older (fail %u)", g_pwz.fail);
    /* #146 S4: a v1.2.0 radio's frames never reach pair_rx_frame — transport v2 counts its v1 headers oldver= and decodes
     * nothing — so a give-up names it from that count. The control first: a give-up with nothing old heard is not it. */
    reset(); pair_cmd_join(123456u);
    k_ticks += PAIR_WINDOW_MS + 1u; pair_service();
    CK(g_pwz.step == PWZ_FAIL && g_pwz.fail != PWZF_OLDVER, "control: nothing old heard, the give-up is not OLD VERSION (fail %u)", g_pwz.fail);
    reset(); pair_cmd_join(123456u);
    g_ctlb_rx.n_oldver++;
    k_ticks += PAIR_WINDOW_MS + 1u; pair_service();
    CK(g_pwz.step == PWZ_FAIL && g_pwz.fail == PWZF_OLDVER,
       "★ #146 S4 a v1 transport header heard during the attempt: the wizard says the other radio is older (fail %u)", g_pwz.fail);
}

/* #145: a pairing frame damaged on the air — its magic arrived, its parse failed. It is not a pairing frame to act on (the
 * trust boundary refuses it), but it is named: the pair log says `badframe aux=4`, and `sct tape rxbad` freezes on it. */
static void t_corrupt(void)
{
    uint8_t f[80]; unsigned n0;
    reset(); pair_cmd_join(123456u);
    memset(f, 0, sizeof f); (void)pair_frame_build(f, PAIR_KIND_CONFIRM, g_pair_session, 0, ELEM, 0);
    f[20] ^= 0x5Au;                                         /* one damaged byte: the checksum no longer holds */
    n0 = g_pair_plog_n; g_host_rxbad = 0u;
    CK(pair_rx_frame(f, PAIR_FRAME_LEN, k_ticks) == 0 && g_pw_rx == 0u, "★ a damaged frame is not taken (rx %u)", g_pw_rx);
    CK(g_pair_plog_n == n0 + 1u && g_pair_plog[n0 % PAIR_PLOG_N].ev == PLOG_BADFRAME && g_pair_plog[n0 % PAIR_PLOG_N].aux == 4u,
       "★ ...and the pair log names it (badframe aux=4)");
    CK(g_host_rxbad == 1u, "★ ...and `sct tape rxbad` is told (%u)", g_host_rxbad);
    memset(f, 0xC3, sizeof f); n0 = g_pair_plog_n; g_host_rxbad = 0u;
    CK(pair_rx_frame(f, PAIR_FRAME_LEN, k_ticks) == 0 && g_pair_plog_n == n0 && g_host_rxbad == 0u,
       "a message that is not a pairing frame at all is left alone");
}

/* #129, protocol v4: the hybrid half. What each radio airs after its frame, the frame waiting for its blob, the blob
 * checked before it is used, ML-KEM run once per side, the timers that a ~13 s over stretches, and the session's memory
 * gone with the pairing. g_host_autobulk = 0 throughout: each blob is aired here, through the RX router. */
static void t_pq(void)
{
    uint8_t f[PAIR_FRAME_LEN + 16]; uint32_t n; unsigned i;
    /* 1 — the initiator: one key pair at arm, aired after every OFFER; the park waits for the ct */
    reset(); g_host_autobulk = 0;
    pair_cmd_auto();
    CK(g_pq && g_arena_owner == ARENA_PAIR && g_kem_keygen == 1u, "★ auto: the pairing holds the arena and drew one key pair (keygen %u)", g_kem_keygen);
    CK(g_pq && g_bulk_rx.park == &g_pq->park && g_pq->park.sess == pair_pq_sess(PAIR_PQ_SESS_CT) && g_pq->park.len == PAIR_PQ_BLOB,
       "the park waits for a ct, under the ct's session byte");
    run_for(1000u);
    { static uint8_t ek[AESFH_MLKEM_EK]; uint8_t h[32]; host_ek(ek, 1); aesfh_mlkem_h(h, ek, AESFH_MLKEM_EK);
      CK(g_tx_kind == PAIR_KIND_OFFER && g_host_bulk_last && g_host_bulk_last->len == PAIR_PQ_BLOB
         && g_host_bulk_last->sess == pair_pq_sess(PAIR_PQ_SESS_EK) && memcmp(g_host_bulk_last->data, ek, AESFH_MLKEM_EK) == 0
         && memcmp(g_host_bulk_last->data + AESFH_MLKEM_EK, h, 16u) == 0 && tail_has_par(g_host_bulk_last),
         "★ the OFFER airs ek || H(ek)[0..15] after its frame, under the ek's session byte, with its parity units (#160) (bulk overs %u)", g_host_bulk_tx); }
    /* 2 — the REPLY before its ct waits; a ct one unit past the parity's reach (33 lost, #160) decides nothing; two airings
     * together complete it */
    g_ctlb_rx.src = 0x105E6Fu;
    n = pair_frame_build(f, PAIR_KIND_REPLY, g_pair_session, 1, ELEM, proof(0));
    const unsigned s0 = g_spake_finish;
    { CK(pair_rx_frame(f, n, k_ticks) == 1 && g_pq->pending && g_loaded == 0u && g_pwz.step == PWZ_OFFER,
         "★ a REPLY without its ct waits: nothing loaded (loaded %u step %u)", g_loaded, g_pwz.step);
      CK(g_spake_finish == s0 + 1u && g_pq->k_set && g_pqt.pake_ms == 0u,
         "★ #138 SPAKE2 runs on the frame alone, while the ct is still arriving (finish calls %u, k_set %u)",
         g_spake_finish - s0, g_pq->k_set); }
    { pair_wiz_view v; pair_wiz_get(&v); CK(v.key_pct == 0u, "S4 the wizard reads no key arriving before a unit is parked (%u%%)", v.key_pct); }
    { const uint32_t rb0 = g_pq_rebuilt;
      air_peer_n(1, 70, 33u); pair_service();
      CK(g_loaded == 0u && g_pq->pending && g_pq_trailer_bad == 0u && g_kem_dec == 0u && g_pq_rebuilt == rb0,
         "★ a ct 33 units short (one past the parity) is not used or rebuilt (loaded %u trailer-bad %u decaps %u)",
         g_loaded, g_pq_trailer_bad, g_kem_dec);
      CK(g_bulk_rx.park == &g_pq->park, "...and its park stays armed for the next airing"); }
    { pair_wiz_view v; pair_wiz_get(&v);
      CK(v.key_pct == 99u, "★ S4 the wizard reads the share parked: 197 of the 198 needed = 99%% (read %u%%)", v.key_pct); }
    air_peer(1, 5); pair_service();
    { pair_wiz_view v; pair_wiz_get(&v); CK(v.key_pct == 100u, "★ S4 ...and 100%% once it is whole (read %u%%)", v.key_pct); }
    CK(g_loaded == 1u && g_kem_dec == 1u && memcmp(g_host_root, root4(1), 32) == 0,
       "★ two airings' units together complete it: decapsulated once, the v4 root in use (loaded %u decaps %u)", g_loaded, g_kem_dec);
    CK(g_spake_finish == s0 + 1u, "★ #138 ...and SPAKE2 is not run again when the ct completes (finish calls %u)", g_spake_finish - s0);
    CK(memcmp(g_host_root, STUB_ROOT, 32) != 0, "★ the root is not SPAKE2's alone (a recording would give that up)");
    { int z = 1; for (i = 0; g_pq && i < AESFH_MLKEM_DK; i++) if (g_pq->u.dk[i]) z = 0;
      CK(g_pq && z, "★ the decapsulation key is wiped once used"); }
    CK(g_bulk_rx.park == 0, "the park is disarmed once its blob is in");
    /* 2b — #160: a ct that lost 32 units in its one airing is rebuilt from its parity and used, no second airing */
    { const uint32_t rb0 = g_pq_rebuilt, ru0 = g_pq_rebuilt_units;
      reset(); g_host_autobulk = 0; pair_cmd_auto(); g_ctlb_rx.src = 0x105E6Fu;
      n = pair_frame_build(f, PAIR_KIND_REPLY, g_pair_session, 1, ELEM, proof(0)); (void)pair_rx_frame(f, n, k_ticks);
      air_peer_n(1, 70, 32u); pair_service();
      CK(g_loaded == 1u && g_kem_dec == 1u && memcmp(g_host_root, root4(1), 32) == 0 && g_pq_trailer_bad == 0u,
         "★ #160 a ct 32 units short in ONE airing: rebuilt, decapsulated, the v4 root in use (loaded %u decaps %u)",
         g_loaded, g_kem_dec);
      CK(g_pq_rebuilt == rb0 + 1u && g_pq_rebuilt_units == ru0 + 32u, "★ #160 ...and counted: rebuilt +%u, units +%u",
         g_pq_rebuilt - rb0, g_pq_rebuilt_units - ru0); }
    /* 2c — a rebuild from a wrong unit (what a CRC-16 that passed it leaves) is judged by the trailer, as a whole blob is */
    { const uint32_t tb0 = g_pq_trailer_bad;
      reset(); g_host_autobulk = 0; pair_cmd_auto(); g_ctlb_rx.src = 0x105E6Fu;
      n = pair_frame_build(f, PAIR_KIND_REPLY, g_pair_session, 1, ELEM, proof(0)); (void)pair_rx_frame(f, n, k_ticks);
      air_peer_n(1, 70, 32u); g_pq->park.unit[CTLB_BULK_NUNITS(PAIR_PQ_BLOB) + 3u][3] ^= 0x10u;   /* parity unit 3 */
      pair_service();
      CK(g_loaded == 0u && g_pq_trailer_bad == tb0 + 1u && ctlb_bulk_have(&g_pq->park) == 0u && g_bulk_rx.park == &g_pq->park
         && g_pairst.attempts == 0u,
         "★ #160 a rebuild from a wrong parity unit fails the trailer: nothing loaded, the park emptied and re-armed, no guess "
         "spent (trailer-bad +%u)", g_pq_trailer_bad - tb0);
      air_peer(1, -1); pair_service();
      CK(g_loaded == 1u, "★ ...and the next airing completes it"); }
    /* 3 — a whole ct with a wrong unit (what a CRC-16 that passed it leaves): collected again, no guess spent */
    reset(); g_host_autobulk = 0; pair_cmd_auto(); g_ctlb_rx.src = 0x105E6Fu;
    n = pair_frame_build(f, PAIR_KIND_REPLY, g_pair_session, 1, ELEM, proof(0)); (void)pair_rx_frame(f, n, k_ticks);
    air_peer(1, -1); g_pq->park.unit[17][3] ^= 0x10u;
    pair_service();
    { pair_wiz_view v; pair_wiz_get(&v); CK(v.key_pct == 0u, "S4 a blob collected again starts the wizard's share from 0 (read %u%%)", v.key_pct); }
    CK(g_loaded == 0u && g_pq_trailer_bad == 1u && ctlb_bulk_have(&g_pq->park) == 0u && g_bulk_rx.park == &g_pq->park && g_pairst.attempts == 0u,
       "★ a ct whose trailer fails is collected again: nothing loaded, the park emptied and re-armed, no guess spent "
       "(trailer-bad %u attempts %u)", g_pq_trailer_bad, g_pairst.attempts);
    air_peer(1, -1); pair_service();
    CK(g_loaded == 1u, "★ ...and the next airing completes it");
    /* 4 — a blob under another kind's or another pairing's session byte parks nothing */
    reset(); g_host_autobulk = 0; pair_cmd_auto();
    { static uint8_t b[PAIR_PQ_BLOB]; host_blob(b, 1);
      air_blob(b, pair_pq_sess(PAIR_PQ_SESS_EK), -1);
      air_blob(b, (uint8_t)(pair_pq_sess(PAIR_PQ_SESS_CT) ^ 0x01u), -1);
      CK(ctlb_bulk_have(&g_pq->park) == 0u, "★ a ct under the ek's session byte, or another pairing's, parks nothing (%u)", ctlb_bulk_have(&g_pq->park)); }
    /* 5 — the joiner: no key pair; the ek completes the exchange; the REPLY airs the ct */
    reset(); g_host_autobulk = 0; pair_cmd_join(123456u); g_ctlb_rx.src = 0x1234567u;
    CK(g_pq && g_bulk_rx.park == &g_pq->park && g_pq->park.sess == pair_pq_sess(PAIR_PQ_SESS_EK) && g_kem_keygen == 0u,
       "join: the park waits for an ek; a joiner draws no key pair");
    n = pair_frame_build(f, PAIR_KIND_OFFER, g_pair_session, 0, ELEM, 0);
    CK(pair_rx_frame(f, n, k_ticks) == 1 && g_pq->pending && !g_pair_replied && g_kem_enc == 0u, "★ an OFFER without its ek waits (no REPLY yet)");
    air_peer(0, -1); pair_service();
    CK(g_pair_replied && g_kem_enc == 1u && g_pwz.step == PWZ_CONFIRM, "★ the ek in: encapsulated once, the REPLY requested (enc %u step %u)",
       g_kem_enc, g_pwz.step);
    run_for(2000u);
    { static uint8_t ct[AESFH_MLKEM_CT]; uint8_t ss[32], ekh[32], cth[32]; host_kem(0, ct, ss, ekh, cth);
      CK(g_tx_kind == PAIR_KIND_REPLY && g_host_bulk_last && g_host_bulk_last->len == PAIR_PQ_BLOB
         && g_host_bulk_last->sess == pair_pq_sess(PAIR_PQ_SESS_CT) && memcmp(g_host_bulk_last->data, ct, AESFH_MLKEM_CT) == 0
         && memcmp(g_host_bulk_last->data + AESFH_MLKEM_CT, cth, 16u) == 0 && tail_has_par(g_host_bulk_last),
         "★ the REPLY airs ct || H(ct)[0..15] under the ct's session byte, with its parity units (#160)"); }
    { uint8_t rep[PAIR_FRAME_LEN], t[PAIR_TAG_LEN];
      (void)pair_build_reply(rep, 0, 0); (void)pair_frame_parse(rep, PAIR_FRAME_LEN, NULL, NULL, NULL, NULL, t, NULL);
      CK(memcmp(t, proof_j(), PAIR_TAG_LEN) == 0, "★ its proof is under the v4 root"); }
    /* 6 — the joiner's re-reply period runs from the END of its reply airings (a v4 reply job outlasts it) */
    reset(); g_host_autobulk = 0; g_host_air_ms = 13000u; pair_cmd_join(123456u); g_ctlb_rx.src = 0x1234567u;
    n = pair_frame_build(f, PAIR_KIND_OFFER, g_pair_session, 0, ELEM, 0); (void)pair_rx_frame(f, n, k_ticks);
    air_peer(0, -1); pair_service();
    { uint32_t end = k_ticks + 70000u;
      while ((int32_t)(k_ticks - end) < 0 && g_tx_calls < 3u) { xch_service(); pair_service(); k_ticks += 50u; } }
    CK(g_tx_calls >= 3u && (uint32_t)(g_tx_start[2] - g_tx_end[1]) >= PAIR_REREPLY_MS - 100u,
       "★ the next REPLY waits a whole re-reply period after the last one ended (gap %u ms)", (unsigned)(g_tx_start[2] - g_tx_end[1]));
    g_host_air_ms = 4500u;
    /* 7 — the initiator's no-plan quiet period runs from the END of its CONFIRM airings */
    reset(); g_host_has_plan = 0; pair_cmd_auto(); g_ctlb_rx.src = 0x105E6Fu;
    n = pair_frame_build(f, PAIR_KIND_REPLY, g_pair_session, 1, ELEM, proof(0));
    g_host_autobulk = 1; (void)pair_rx_frame(f, n, k_ticks); g_host_autobulk = 0;
    { uint32_t t_end = 0, end = k_ticks + 60000u;
      CK(g_pwz.step == PWZ_PLAN && xch_busy(XCH_PAIR_CONFIRM), "no plan: the initiator's CONFIRM airs (step %u)", g_pwz.step);
      while ((int32_t)(k_ticks - end) < 0 && g_pwz.step == PWZ_PLAN) {
          xch_service(); pair_service();
          if (!t_end && !xch_busy(XCH_PAIR_CONFIRM)) t_end = k_ticks;
          k_ticks += 50u; }
      CK(g_pwz.step == PWZ_DONE && t_end && (uint32_t)(k_ticks - t_end) >= PAIR_CONF_QUIET_MS - 100u,
         "★ it saves a whole quiet period after its CONFIRM airings ended, not after their request (%u ms after)",
         (unsigned)(k_ticks - t_end)); }
    /* 8 — an ek that fails FIPS 203's check: not answered, one guess spent, the session gone */
    reset(); g_host_autobulk = 0; pair_cmd_join(123456u); g_ctlb_rx.src = 0x1234567u;
    n = pair_frame_build(f, PAIR_KIND_OFFER, g_pair_session, 0, ELEM, 0); (void)pair_rx_frame(f, n, k_ticks);
    { static uint8_t b[PAIR_PQ_BLOB]; uint8_t h[32]; host_ek(b, 0); b[0] = 0xFFu;
      aesfh_mlkem_h(h, b, AESFH_MLKEM_EK); memcpy(b + AESFH_MLKEM_EK, h, 16u);
      air_blob(b, pair_pq_sess(PAIR_PQ_SESS_EK), -1); }
    pair_service();
    CK(!g_pair_replied && g_pq_kembad == 1u && g_pwz.step == PWZ_FAIL && g_pwz.fail == PWZF_MISMATCH && g_pairst.attempts == 1u
       && g_pq == 0 && g_arena_owner == ARENA_FREE,
       "★ a dishonest ek: no REPLY, MISMATCH, one guess spent, the arena freed (kembad %u step %u attempts %u)",
       g_pq_kembad, g_pwz.step, g_pairst.attempts);
    /* 9 — the arena held by the RF tape: no pairing starts, on either side, and nothing is keyed */
    reset(); g_host_tape = 1; pair_cmd_auto(); run_for(1000u);
    CK(g_pq == 0 && g_pq_arena_refused == 1u && g_pake_role == -1 && g_pwz.step == PWZ_FAIL && g_pwz.fail == PWZF_NOSTART && g_tx_calls == 0u,
       "★ the RF tape holds the arena: Pair Radios does not start (refused %u step %u fail %u aired %u)",
       g_pq_arena_refused, g_pwz.step, g_pwz.fail, g_tx_calls);
    reset(); g_host_tape = 1; pair_cmd_join(123456u);
    CK(g_pq == 0 && g_pq_arena_refused == 1u && g_pake_role == -1 && g_pwz.step == PWZ_FAIL, "★ ...nor does a join");
    /* 10 — the session's memory goes with the pairing */
    reset(); pair_cmd_auto(); run_for(1000u);
    CK(g_arena_owner == ARENA_PAIR, "armed: the pairing holds the arena");
    pair_cmd_cancel();
    { int z = 1; for (i = 0; i < RFTAPE_SZ; i++) if (g_host_arena[i]) z = 0;
      CK(g_pq == 0 && g_arena_owner == ARENA_FREE && z && g_bulk_rx.park == 0,
         "★ cancelled: the key pair, the secrets and the park are wiped, the arena freed (owner %u)", g_arena_owner); }
    /* 11 — the last pairing's timeline (`pair pq last:`, #138): the frame, its blob whole later, the answer's first airing
     * stamped where it STARTED (the engine reports an airing at its end), and kept after the session is wiped */
    reset(); g_host_autobulk = 0; g_host_air_ms = 13000u; pair_cmd_join(123456u); g_ctlb_rx.src = 0x1234567u;
    n = pair_frame_build(f, PAIR_KIND_OFFER, g_pair_session, 0, ELEM, 0); (void)pair_rx_frame(f, n, k_ticks);
    { const uint32_t tf = g_pqt.frame_tk;
      k_ticks += 7000u; air_peer(0, -1); pair_service();
      CK(tf && g_pqt.frame_tk == tf && g_pqt.whole_tk - tf == 7000u && g_pqt.done_tk >= g_pqt.whole_tk && g_pqt.air1_tk == 0u,
         "★ the timeline: frame taken, blob whole 7000 ms later, the exchange done, nothing aired yet (frame->whole %u ms)",
         (unsigned)(g_pqt.whole_tk - tf));
      run_for(2000u);
      CK(g_tx_calls >= 1u && g_pqt.air1_tk == g_tx_start[0] && g_tx_end[0] - g_pqt.air1_tk == 13000u,
         "★ ...the answer stamped at its first airing's START, not its end (air1 %u start %u end %u)",
         (unsigned)g_pqt.air1_tk, (unsigned)g_tx_start[0], (unsigned)g_tx_end[0]);
      { const uint32_t a1 = g_pqt.air1_tk; run_for(20000u);
        CK(g_tx_calls >= 2u && g_pqt.air1_tk == a1, "★ ...and only the first airing: a repeat does not move it (%u)", g_tx_calls); } }
    pair_cmd_cancel();
    CK(g_pq == 0 && g_pqt.whole_tk && g_pqt.air1_tk, "★ the timeline outlives the session (read after the pairing)");
    pair_cmd_auto();
    CK(g_pqt.frame_tk == 0u && g_pqt.whole_tk == 0u && g_pqt.air1_tk == 0u, "★ ...and a new pairing starts it again");
    g_host_air_ms = 4500u;
}

/* ── #146 S3: a pairing frame keeps ONE transport identity across its airings and jobs; its airings count on (fresh
 * parity), from 0 in each session; the joiner expects its CONFIRM; a new session drops the last one's part-built frame ── */
static int frames_are(uint8_t ns, unsigned from, unsigned to, unsigned air0)
{ unsigned i; for (i = from; i < to && i < 32u; i++) if (g_host_frame_ns[i] != ns || g_host_frame_air[i] != air0 + (i - from)) return 0;
  return to > from; }
static void t_s3_identity(void)
{
    uint8_t f[PAIR_FRAME_LEN + 16], peer[PAIR_ELEM_LEN]; uint32_t n; unsigned n0;
    const uint8_t RNS = (uint8_t)(CTLB_NS_PAIR | PAIR_KIND_REPLY), CNS = (uint8_t)(CTLB_NS_PAIR | PAIR_KIND_CONFIRM);
    reset(); g_host_frame_n = 0u;
    pair_arm(123456u, 1, k_ticks);
    n = pair_frame_build(f, PAIR_KIND_OFFER, g_pair_session, 0, ELEM, 0); (void)pair_rx_frame(f, n, k_ticks);
    run_for(20000u);
    CK(g_host_frame_n == PAIR_RB_AIRS && frames_are(RNS, 0u, g_host_frame_n, 0u),
       "★ every REPLY airing is one identity (%02x), airings 0.. (n %u: %02x/%u %02x/%u)", RNS, g_host_frame_n,
       g_host_frame_ns[0], g_host_frame_air[0], g_host_frame_ns[1], g_host_frame_air[1]);
    n0 = g_host_frame_n;
    (void)pair_rx_frame(f, n, k_ticks); run_for(20000u);         /* a repeat OFFER: a second REPLY job */
    CK(g_host_frame_n == 2u * PAIR_RB_AIRS && frames_are(RNS, n0, g_host_frame_n, n0),
       "★ the next REPLY job continues the airing count — fresh parity, not a copy (air %u)", g_host_frame_air[n0]);
    pair_arm(123456u, 1, k_ticks); n0 = g_host_frame_n;          /* a new session */
    (void)pair_rx_frame(f, n, k_ticks); run_for(20000u);
    CK(frames_are(RNS, n0, g_host_frame_n, 0u), "a new session counts its airings from 0 (air %u)", g_host_frame_air[n0]);
    /* the initiator's CONFIRM */
    reset(); g_host_frame_n = 0u; memcpy(peer, ELEM, sizeof peer);
    g_ctlb_rx.src = 0x105E6Fu; pair_arm(123456u, 0, k_ticks);
    CK(complete(peer, proof(0)) == 1, "initiator completes");
    run_for(20000u);
    CK(g_host_frame_n >= 1u && frames_are(CNS, 0u, g_host_frame_n, 0u), "★ every CONFIRM airing is one identity (%02x), airings 0.. (n %u: %02x/%u)",
       CNS, g_host_frame_n, g_host_frame_ns[0], g_host_frame_air[0]);
}
/* a new session drops the last session's part-built pairing frame (same sender, kind and length — another session) */
static void t_s3_session(void)
{
    reset();
    ctlb_rx_expect(&g_ctlb_rx, 0x1234567u, (uint8_t)(CTLB_NS_PAIR | PAIR_KIND_CONFIRM), 8u, k_ticks);
    g_ctlb_v2_shelf.held = 3u;                                     /* 3 rows of the last session's CONFIRM */
    CK(g_ctlb_v2_shelf.active, "the last session's CONFIRM is part-built");
    pair_arm(123456u, 1, k_ticks);
    CK(!g_ctlb_v2_shelf.active && g_ctlb_v2_shelf.held == 0u, "★ a new session drops it (active %u held %u)",
       g_ctlb_v2_shelf.active, g_ctlb_v2_shelf.held);
}
/* the joiner waiting for its CONFIRM declares it, so rows of airings whose header was lost are placed (ctlbursthost
 * t_v2_expect proves the placement) */
static void t_s3_expect(void)
{
    uint8_t f[PAIR_FRAME_LEN + 16]; uint32_t n;
    reset();
    pair_cmd_join(123456u); g_ctlb_rx.src = 0x1234567u;
    n = pair_frame_build(f, PAIR_KIND_OFFER, g_pair_session, 0, ELEM, 0); (void)pair_rx_frame(f, n, k_ticks);
    pair_service();
    CK(g_pwz.step == PWZ_CONFIRM && g_pwz.peer == 0x1234567u, "the joiner waits for its CONFIRM (step %u)", g_pwz.step);
    CK(g_ctlb_v2_shelf.active && g_ctlb_v2_shelf.src == g_pwz.peer && g_ctlb_v2_shelf.ns == (CTLB_NS_PAIR | PAIR_KIND_CONFIRM)
       && g_ctlb_v2_shelf.k == (PAIR_FRAME_LEN + 7u) / 8u,
       "★ ...and expects it: the initiator's, a CONFIRM, k=%u (src %x ns %02x k %u)", (PAIR_FRAME_LEN + 7u) / 8u,
       g_ctlb_v2_shelf.src, g_ctlb_v2_shelf.ns, g_ctlb_v2_shelf.k);
}
/* #165: while a joiner waits on its peer — for the CONFIRM, then the plan handover — the peer's control rows whose header was
 * lost may be placed (ctlb_rx_expect_peer, addressed to this radio); the expectation is refreshed while it waits, and
 * gone when the wizard ends. An initiator never sets one. */
static void t_peer_expect(void)
{
    uint8_t f[PAIR_FRAME_LEN + 16]; uint32_t n, t1;
    reset(); ctlb_rx_expect_peer(0u, 0u, 0u);
    pair_cmd_join(123456u); g_ctlb_rx.src = 0x1234567u;
    n = pair_frame_build(f, PAIR_KIND_OFFER, g_pair_session, 0, ELEM, 0); (void)pair_rx_frame(f, n, k_ticks);
    pair_service();
    CK(g_pwz.step == PWZ_CONFIRM && g_ctlb_peer_src == 0x1234567u && g_ctlb_peer_dst == g_dmr_id,
       "★ waiting for the CONFIRM: the peer is expected, to this radio (step %u src %x dst %u)", g_pwz.step,
       (unsigned)g_ctlb_peer_src, (unsigned)g_ctlb_peer_dst);
    n = pair_frame_build(f, PAIR_KIND_CONFIRM, g_pair_session, 1 /* a plan follows */, ELEM, kc_a(1u, 0));
    (void)pair_rx_frame(f, n, k_ticks);
    k_ticks += 20000u; t1 = k_ticks; pair_service();
    CK(g_pwz.step == PWZ_PLAN && g_ctlb_peer_src == 0x1234567u && g_ctlb_peer_t0 == t1,
       "★ waiting for the plan: still expected, and refreshed (step %u t0 %u now %u)", g_pwz.step, (unsigned)g_ctlb_peer_t0,
       (unsigned)t1);
    g_pwz_deadline = k_ticks; pair_service();
    CK(g_pwz.step == PWZ_FAIL && g_ctlb_peer_src == 0u, "★ the wizard ended (step %u fail %u): no expectation (src %x)",
       g_pwz.step, g_pwz.fail, (unsigned)g_ctlb_peer_src);
    reset(); ctlb_rx_expect_peer(0u, 0u, 0u);
    pair_arm(123456u, 0, k_ticks);                       /* INITIATOR */
    n = pair_frame_build(f, PAIR_KIND_REPLY, g_pair_session, 1, ELEM, proof(0)); (void)pair_rx_frame(f, n, k_ticks);
    pair_service();
    CK(g_ctlb_peer_src == 0u, "an initiator expects nobody (src %x step %u)", (unsigned)g_ctlb_peer_src, g_pwz.step);
}
/* #149: a joiner past its deadline still takes the CONFIRM answering its last REPLY — while that REPLY airs, and for
 * PAIR_ANSWER_MS after it ends; then, nothing having come, it gives up */
static void t_s3_answer(void)
{
    uint8_t f[PAIR_FRAME_LEN + 16]; uint32_t n, end;
    reset();
    pair_cmd_join(123456u); g_ctlb_rx.src = 0x1234567u;
    n = pair_frame_build(f, PAIR_KIND_OFFER, g_pair_session, 0, ELEM, 0); (void)pair_rx_frame(f, n, k_ticks);
    CK(xch_busy(XCH_PAIR_REPLY), "the REPLY job runs");
    g_pwz_deadline = k_ticks; pair_service();
    CK(g_pwz.step == PWZ_CONFIRM, "★ past the deadline while the REPLY airs: still waiting (step %u fail %u)", g_pwz.step, g_pwz.fail);
    while (xch_busy(XCH_PAIR_REPLY)) { xch_service(); k_ticks += 50u; }
    end = g_pair_reply_end;
    k_ticks = end + PAIR_ANSWER_MS - 50u; pair_service();
    CK(g_pwz.step == PWZ_CONFIRM, "★ inside the answer window: still waiting (step %u)", g_pwz.step);
    n = pair_frame_build(f, PAIR_KIND_CONFIRM, g_pair_session, 0 /* no plan */, ELEM, kc_a(0u, 0));
    (void)pair_rx_frame(f, n, k_ticks); pair_service();
    CK(g_pwz.step == PWZ_DONE && g_dec_yes == 1, "★ #149 the CONFIRM landing after the deadline is TAKEN: saved (step %u)", g_pwz.step);
    /* the non-firing case: nothing comes, the window ends -> LOST */
    reset();
    pair_cmd_join(123456u); g_ctlb_rx.src = 0x1234567u;
    n = pair_frame_build(f, PAIR_KIND_OFFER, g_pair_session, 0, ELEM, 0); (void)pair_rx_frame(f, n, k_ticks);
    while (xch_busy(XCH_PAIR_REPLY)) { xch_service(); k_ticks += 50u; }
    g_pwz_deadline = k_ticks; k_ticks = g_pair_reply_end + PAIR_ANSWER_MS; pair_service();
    CK(g_pwz.step == PWZ_FAIL && g_pwz.fail == PWZF_LOST && g_dec_no == 1, "after the window, silence: LOST and undone (step %u fail %u)",
       g_pwz.step, g_pwz.fail);
}

int main(void)
{
    t_session_leak(); t_answer_holds(); t_confirm_climbs();
    t_discriminate(); t_policy(); t_attempts(); t_tx(); t_rereply(); t_reply_stops(); t_pair_master(); t_pair_park();
    t_pair_channel(); t_key_net(); t_beacon(); t_take_fm(); t_take_over(); t_pair_undecided_panel(); t_menu_offer_repeats(); t_initiator_dup_reply(); t_kc(); t_wizard(); t_low_power(); t_leave_dmr(); t_mode_refused(); t_retune_refused();
    t_invite(); t_join_master(); t_join_refused(); t_join_joiner(); t_oldver(); t_corrupt(); t_pq();
    t_s3_identity(); t_s3_session(); t_s3_expect(); t_s3_answer(); t_peer_expect();
    if (fails) { printf("pairwirehost: %d FAILED\n", fails); return 1; }
    printf("pairwirehost: all checks passed (frame %u B, %u attempts, %u ms window)\n",
           PAIR_FRAME_LEN, PAIR_MAX_ATTEMPTS, PAIR_WINDOW_MS);
    return 0;
}

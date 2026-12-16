/* ctlmsghost — host self-check of the control-message trust boundary (ctl_msg.inc.c).
 *
 * Links the real crypto-core, not a stub. A trust boundary tested against a fake verifier proves nothing — every
 * accept/reject below is a genuine AES-CMAC verification under a real root. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "control.h"

/* ---- the firmware surface, stubbed ----------------------------------------------------------- */
static uint8_t  g_hseed[32];
/* rtc_hop.inc.c ckey(): the channel key (aesfh_chan_key(root, key_net())). This host is one channel, so the key it seals and
 * opens under is the root itself — the per-channel derivation is crypto-core's (test_interop) and its wiring is
 * check_hop_slot's. */
static const uint8_t *ckey(void){ return g_hseed; }
/* cmd_ctl's `ctl send` sources its counter from ctl_next_seq() (rtc_hop.inc.c in the firmware; not compiled here). The
 * trust-boundary tests below build messages directly with their own counters, so this stub only needs to exist for
 * compilation. */
static uint32_t g_ctl_seq; static uint32_t ctl_next_seq(void){ return ++g_ctl_seq; }
static uint32_t ctl_seq_last(void){ return g_ctl_seq; }   /* ctl_seq.inc.c */
/* ctlm_open's freshness window reads the RTC. 0 = "clock unset" (before the 2026 epoch), under which freshness cannot judge
 * and the small counters of most tests stay valid; t_fresh sets a real clock. */
static uint32_t g_rtc_stub; static uint32_t rtc_read(void){ return g_rtc_stub; }
/* `ctl pwr` lives in ctl_msg.inc.c; the policy variable itself is in ctl_burst_tx.inc.c (not compiled here) */
static uint8_t g_ctlb_pwr;
static uint8_t g_data_key_pl1, g_data_key_apc;   /* recorded by mode_dmr (not compiled here) */
static uint8_t g_data_key_hist[24], g_data_key_hapc[24], g_data_key_htype[24], g_data_key_hn; static uint32_t g_data_key_n;   /* mode_dmr's history, stubbed */
static uint16_t g_my_idx = 1;
static uint32_t g_dmr_tg = 9, g_dmr_id = 1234;
#define UI_MSG_MAX 26
enum { UI_INFO = 0, UI_WARN };
static unsigned g_notify; static void ui_notify(int l, const char *s){ (void)l;(void)s; g_notify++; }
static char *ui_u32(char *p, uint32_t v){ char t[12]; int n=0; if(!v){*p++='0';return p;}
    while(v){t[n++]=(char)('0'+(v%10u));v/=10u;} while(n)*p++=t[--n]; return p; }
static void puts_(const char *s){ (void)s; }
static void putdec(int v){ (void)v; }
static void putc_(char c){ (void)c; }
static void puthex(uint32_t v, int w){ (void)v; (void)w; }   /* cmd_ctl dumps txbuf/rxbuf hex */
static void put_apc(uint32_t v){ (void)v; }                   /* R-M5 io.inc.c's both-bases APC printer */
static int  streq(const char*a,const char*b){ return strcmp(a,b)==0; }
#include "monparse.h"   /* the shipped parser, not a copy */
static uint32_t parse_num(const char*s,int*ok){ return mp_parse_num(s, ok); }
static unsigned g_tx_calls; static unsigned g_tx_len;
static int ctlb_tx_message(const uint8_t*m,unsigned l,uint32_t d,uint32_t s,int g)
{ (void)m;(void)d;(void)s;(void)g; g_tx_calls++; g_tx_len=l; return 1; }
/* the emission counters + the train timing live in ctl_burst_tx.inc.c, which this test does not include; the
 * ready-for-next count lives in sct.inc.c. All read-only to `ctl stat`. */
static uint32_t g_ctlb_tx_msgs, g_ctlb_tx_bursts, g_ctlb_tx_naks, g_ctlb_tx_aborts, g_ctlb_tx_refused, g_ctlb_bracket_mode_deferred;
static uint32_t g_ctlb_ptt_held;   /* ctl_burst_tx.inc.c: presses a control over waited behind (`ctl` prints it) */
static uint32_t g_ctlb_rxheld, g_ctlb_rxheld_expired;   /* the key bracket's open-call holds (ctl_burst_tx.inc.c), printed by `ctl` */
static uint32_t g_ctlb_burstheld, g_ctlb_burstheld_expired;   /* its received-data-burst holds (#138), printed by `ctl` */
static uint32_t g_ctlb_ackheld;                               /* its ACK-window holds (#168), printed by `ctl` */
static uint8_t  g_ctlb_t_ms[1], g_ctlb_t_n;
static uint16_t g_ctlb_t_key_ms, g_ctlb_t_unkey_ms, g_ctlb_t_rearm_ms;
static uint32_t g_rearm_tail, g_rearm_full;   /* post-TX re-arm depth (mode_dmr.inc.c) */
static uint32_t g_sct_rdy43;
static uint32_t g_sct_in43_other;   /* printed beside it by ctl stat */
/* the ARQ surface of ctl_burst_tx.inc.c, stubbed: `ctl send <len> <dst>` routes to ctlb_send_arq (counted, so the
 * individual branch is observable); `ctl` prints the ARQ counters. */
static uint32_t parse_dec(const char*s,int*ok){ if(ok)*ok=1; return (uint32_t)strtoul(s,0,10); }
static unsigned g_arq_calls; static uint32_t g_arq_dst;
static uint8_t g_ctlb_arq_excl;   /* the handover owns the ARQ: ctl send refuses */ static uint32_t g_ctlb_arq_excl_refused; static uint32_t g_ctlb_arq_first_fail;
static int ctlb_send_arq(const uint8_t*m,unsigned l,uint32_t d){ (void)m;(void)l; g_arq_calls++; g_arq_dst=d; return 1; }
static struct { uint8_t active, left; } g_ctlb_arq;
static uint32_t g_ctlb_arq_sent, g_ctlb_arq_acked, g_ctlb_arq_resends, g_ctlb_arq_failed;
static uint32_t g_ctlb_resp_tx, g_ctlb_resp_notours, g_ctlb_resp_other;
static uint32_t g_ctlb_due2key_last, g_ctlb_due2key_min = 0xFFFFFFFFu, g_ctlb_due2key_max, g_ctlb_ackover_ms;
static uint32_t g_ctlb_t_unkey_tick, g_ctlb_t_armed_tick, g_cd_0c_tick;
static uint8_t g_ctlb_arq_qn; static uint32_t g_ctlb_arq_qfull;
/* the 1 ms tick counter (menu_render.inc.c owns it in the firmware) */
static uint32_t g_menu_ms;
/* the pairing fork. Stubbed to decline here so this test exercises the authenticated path only — the fork itself is
 * tested in pairwirehost, against real frames. */
static int pair_rx_frame(const uint8_t *buf, unsigned len, uint32_t now_ms)
{ (void)buf; (void)len; (void)now_ms; return 0; }
/* the pairing's peer-proof hook — counted, so t_ack_after_auth proves it fires on an authentic message only */
static unsigned g_peer_proved;
static void pair_peer_proved(uint32_t src) { (void)src; g_peer_proved++; }
/* pair_wire.inc.c: 0 while a join's joiner has not opened its CONFIRM (it holds no root of the inviter's net yet) */
static int g_msg_proves = 1;
static int pair_msg_proves(void) { return g_msg_proves; }
/* the roster hooks. phonebook.inc.c is a separate unit this test does not include; it needs ctl_burst_tx and mode_dmr,
 * which would drag half the firmware in. Counted rather than ignored, so a test can assert the trust boundary feeds the
 * roster — see t_delivery_feeds_the_roster. */
static unsigned g_pb_heard_calls;
static void pb_note_heard(uint16_t idx, uint16_t rssi_raw) { (void)idx; (void)rssi_raw; g_pb_heard_calls++; }
static int  pb_rx_ctl(uint8_t type, uint16_t from_idx, const uint8_t *msg, unsigned mlen)
{ (void)type; (void)from_idx; (void)msg; (void)mlen; return 0; }

static uint32_t mon_irq_save(void){ return 0u; }              /* stub: IRQ guard (mon.h) — the receive log and the preamble record are taken under it */
static void mon_irq_restore(uint32_t s){ (void)s; }
#include "ctl_burst.inc.c"
/* the real control-exchange engine: (C) below must cancel the pairing reply job through it. */
#define MON_HOST_BUILD 1
#define MON_UNIT_CTLBURSTTX 1
static volatile uint32_t k_ticks = 1000u;
static volatile uint32_t g_disp_tk[4];   /* stub: per-thread dispatch ticks (kernel.inc.c) */
static void con_sec_snap(void) { }   /* stub: console section ticks (kernel.inc.c) */
static void ctl_add(uint8_t kind, uint8_t v) { (void)kind; (void)v; }   /* stub: the call-timeline ring (sct.inc.c) */
static volatile int      k_started = 1;
static int  ctlb_key_begin(void) { return 1; }
static void ctlb_key_end(void)   { }
#include "txpower.h"
#define CTLB_PWR_AUTO 0u    /* ctl_burst_tx.inc.c's, which this host stubs */
static uint8_t ctlb_level_for(uint8_t step) { return pwr_ramp_level(g_ctlb_pwr, step); }   /* the one rule */
static int ctlb_tx_message_pl1(const uint8_t*m,unsigned l,uint32_t d,uint32_t s,int g,uint8_t pl1)
{ (void)pl1; return ctlb_tx_message(m, l, d, s, g); }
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
static int pair_low_power(void) { return 0; }   /* no pairing here: the keyer's hold never engages */
/* the engine's bulk send (#129): counted and forwarded to the send above */
static unsigned g_host_bulk_tx; static const struct ctlb_bulk_tail *g_host_bulk_last;
static int ctlb_tx_message_bulk(const uint8_t *m, unsigned l, uint32_t d, uint32_t s, int g, uint8_t pl1,
                                const struct ctlb_bulk_tail *bt)
{ g_host_bulk_tx++; g_host_bulk_last = bt; return ctlb_tx_message_pl1(m, l, d, s, g, pl1); }
static int ctlb_tx_frame(const uint8_t *m, unsigned l, uint32_t d, uint32_t s, int g, uint8_t pl1,
                         const struct ctlb_bulk_tail *bt, uint8_t ns, uint8_t air)
{ (void)ns; (void)air; return bt ? ctlb_tx_message_bulk(m, l, d, s, g, pl1, bt) : ctlb_tx_message_pl1(m, l, d, s, g, pl1); }
#include "ctl_xch.inc.c"
static unsigned rb_build(uint8_t *m, uint8_t lvl, uint16_t t) { (void)lvl; (void)t; m[0] = 0x50u; return 45u; }
static uint16_t g_radio_rssi;   /* stub: ctlb_rx_route77 latches the per-message RSSI (mode_dmr.inc.c) */
static void rssi_trace_burst(void) { }   /* stub: the sampling trace lives in mode_dmr.inc.c */
static uint16_t rssi_trace_freeze(uint16_t l) { return l; } static void rssi_trace_print(void) { }   /* stubs */
static void tape_note_rxbad(void){}         /* stub: `sct tape rxbad`'s trigger (sct.inc.c) */
#include "ctl_burst_rx.inc.c"
static int g_host_rtc_ok = 1;           /* stub: rtc_plausible (rtc_hop.inc.c in firmware) */
static int rtc_plausible(void) { return g_host_rtc_ok; }
static int g_host_role_set = 1;         /* stub: v3lease_assigned (v3lease_store.inc.c in firmware) */
static int v3lease_assigned(void) { return g_host_role_set; }
static uint8_t v3lease_role(void) { return (uint8_t)(g_my_idx & 1u); }   /* stub: the index is the role */
static int g_host_granted = -1;         /* stub: net_ident's granted member index; -1 = none (the index is the role) */
static uint16_t nid_my_idx(uint16_t role) { return g_host_granted >= 0 ? (uint16_t)g_host_granted : role; }
static int g_host_ctr_out = 0;          /* stub: ctl_seq_exhausted (rtc_hop.inc.c in firmware) */
static int ctl_seq_exhausted(void) { return g_host_ctr_out; }
#ifndef CTLM_SRC
#define CTLM_SRC "ctl_msg.inc.c"
#endif
#include CTLM_SRC

static int fails;
#define CK(c, ...) do{ if(!(c)){ printf("  FAIL %s:%d ", __func__, __LINE__); \
                                 printf(__VA_ARGS__); printf("\n"); fails++; } }while(0)

/* the feature handlers ctlm_deliver dispatches to — decline, so the generic path runs */
static unsigned g_call_rx_n;            /* messages handed to the call handler: a duplicate must never reach it twice */
static int call_rx_ctl(uint8_t t, uint16_t i, const uint8_t *m, unsigned l){ (void)t;(void)i;(void)m;(void)l; g_call_rx_n++; return 0; }
static int tsw_rx_ctl (uint8_t t, uint16_t i, const uint8_t *m, unsigned l){ (void)t;(void)i;(void)m;(void)l; return 0; }
static int g_host_bpw_refuse;            /* the plan handler refuses what it was given (bpw_pair_refuse) */
static int bpw_rx_ctl (uint8_t t, uint16_t i, const uint8_t *m, unsigned l)
{ (void)t;(void)i;(void)m;(void)l; if (!g_host_bpw_refuse) return 0; ctlb_resp_refuse(); return 1; }
static int png_rx_ctl (uint8_t t, uint16_t i, const uint8_t *m, unsigned l){ (void)t;(void)i;(void)m;(void)l; return 0; }
static int g_host_bpw_sticky;            /* the plan handler's sticky refusal (bandplan_wire's g_bpw_pair_refused) */
static int bpw_pair_withholds(uint8_t t) { return g_host_bpw_sticky && (t == AESFH_CT_CFG_CHUNK || t == AESFH_CT_CFG_ADVERT); }
static void png_cmd(int c, char *v[]){ (void)c;(void)v; }
static int echo_rx_ctl(uint8_t t, uint16_t i, const uint8_t *m, unsigned l){ (void)t;(void)i;(void)m;(void)l; return 0; }   /* the range test's handlers (echo_wire.inc.c), stubbed as the Radio Check's are */
static void echo_cmd(int c, char *v[]){ (void)c;(void)v; }
static void ctlb_bulk_cmd(int c, char *v[]){ (void)c;(void)v; }   /* `ctl bulk` (ctl_bulk.inc.c) */
static void reset(void)
{ aesfh_rw_init(&g_ctlm_rw); g_ctlm_dup=0; g_call_rx_n=0; g_ctlm_rej_type=0; g_ctlm_rej_idx=0; g_ctlm_rej_ctr=0; g_ctlm_rej_hw=0; g_ctlm_ok=g_ctlm_reject=g_ctlm_noseed=g_ctlm_nospace=0; g_ctlm_rej_auth=g_ctlm_rej_replay=0; g_ctlm_rej_len=0;
  g_ctlm_last_type=0; g_notify=0; g_tx_calls=0; g_ctlm_rej_stale=0; g_rtc_stub=0;
  g_ctlm_ts_oow=0; g_ctlm_last_oow=0; g_ctlm_last_ctr=0; g_ctlm_skew_any=0; g_ctlm_skew_tk=0;
  for(unsigned i=0;i<32;i++) g_hseed[i]=(uint8_t)(0xA0+i); }

static size_t build(uint8_t *msg, uint8_t type, uint16_t idx, uint32_t ctr, uint8_t plen)
{ uint8_t p[32]; for(unsigned i=0;i<plen;i++) p[i]=(uint8_t)(i+1);
  return aesfh_ctrl_build(msg, g_hseed, type, idx, ctr, p, plen, 0); }

/* a high-water belongs to the key it was learned under: a new root's messages are not replays of the old one's */
static void t_replay_per_key(void)
{
    uint8_t msg[AESFH_CTRL_MAX], pay[64], plen, type; uint16_t idx; size_t n;
    reset();
    n = build(msg, AESFH_CT_CFG_ADVERT, 0, 900, 8);
    CK(ctlm_open(msg,(unsigned)n,&type,&idx,pay,&plen) == 1, "K17-1 setup: key A's message opens");
    n = build(msg, AESFH_CT_CFG_ADVERT, 0, 700, 8);        /* 200 below: under the sender's 128-counter window */
    CK(ctlm_open(msg,(unsigned)n,&type,&idx,pay,&plen) == 0, "K17-1 setup: an older counter under key A is a replay");
    g_hseed[0] ^= 0x5Au;                                   /* a new pairing root */
    n = build(msg, AESFH_CT_CFG_ADVERT, 0, 700, 8);
    CK(ctlm_open(msg,(unsigned)n,&type,&idx,pay,&plen) == 1, "★ #337 K17-1 the new key's message refused as a replay of the OLD key's");
    /* ...and the table, full of the old key's senders, makes room for the new key (never for the current one: see TABLE
     * FULL), and counts each entry it takes back */
    g_hseed[0] ^= 0x5Au;
    reset();
    for (unsigned i = 0; i < AESFH_RW_SENDERS; i++) { n = build(msg, AESFH_CT_PRESENCE, (uint16_t)(100 + i), 10, 4);
                                                      (void)ctlm_open(msg,(unsigned)n,&type,&idx,pay,&plen); }
    g_hseed[0] ^= 0x5Au;
    { const uint32_t rc0 = g_ctlm_rw.reclaimed;
      n = build(msg, AESFH_CT_PRESENCE, 0, 20, 4);
      CK(ctlm_open(msg,(unsigned)n,&type,&idx,pay,&plen) == 1 && g_ctlm_nospace == 0,
         "★ #337 K17-1 a table full of another key's senders refused the current key (nospace=%u)", g_ctlm_nospace);
      CK(g_ctlm_rw.reclaimed == rc0 + 1u, "the entry taken back from the old key is counted (`ctl reclaimed=`)"); }
    g_hseed[0] ^= 0x5Au;
}

/* 1. a genuine message opens; a tampered one does not */
static void t_authentic(void)
{
    uint8_t msg[AESFH_CTRL_MAX], pay[64], plen, type; uint16_t idx;
    size_t n;
    reset();
    n = build(msg, AESFH_CT_PRESENCE, 7, 500, 8);
    CK(n > 0 && n <= CTLB_MAX_MSG, "built %u B", (unsigned)n);
    CK(ctlm_open(msg,(unsigned)n,&type,&idx,pay,&plen) == 1, "★ a genuine message opens");
    CK(type == AESFH_CT_PRESENCE && idx == 7 && plen == 8, "type=%u idx=%u plen=%u", type, idx, plen);
    CK(g_ctlm_ok == 1 && g_ctlm_reject == 0, "counted");

    /* every single-bit tamper across the whole message must be rejected */
    reset();
    n = build(msg, AESFH_CT_PRESENCE, 7, 500, 8);
    for (unsigned b = 0; b < (unsigned)n; b++) {
        uint8_t t[AESFH_CTRL_MAX]; memcpy(t,msg,n); t[b] ^= 0x01u;
        aesfh_rw_init(&g_ctlm_rw);
        CK(ctlm_open(t,(unsigned)n,&type,&idx,pay,&plen) == 0,
           "★ a 1-bit tamper at byte %u must be REJECTED", b);
    }
    CK(g_ctlm_reject == (uint32_t)n, "every tamper counted (%u of %u)", g_ctlm_reject, (unsigned)n);

    /* a refused message keeps a snapshot of the transport's view of it — its rows k and whether parity rebuilt it (#146) */
    reset();
    n = build(msg, AESFH_CT_PRESENCE, 7, 500, 8);
    { uint8_t t[AESFH_CTRL_MAX]; memcpy(t,msg,n); t[n-1] ^= 0x10u;
      g_ctlb_rx.k = 4u; g_ctlb_rx.par = 1u;
      CK(ctlm_open(t,(unsigned)n,&type,&idx,pay,&plen) == 0, "tampered message refused");
      CK(g_ctlm_rejk == 4u && g_ctlm_rejpar == 1u, "★ the refusal snapshots k AND par (k=%u par=%u)", g_ctlm_rejk, g_ctlm_rejpar);
      g_ctlb_rx.par = 0u;
      CK(ctlm_open(msg,(unsigned)n,&type,&idx,pay,&plen) == 1 && g_ctlm_rejpar == 1u,
         "★ a later GOOD message leaves the refusal snapshot alone");
      g_ctlb_rx.k = 0u; }

    /* a CMAC failure is auth (#146: every row is CRC-checked before a message is rebuilt, so air damage is a lost row) */
    reset();
    n = build(msg, AESFH_CT_PRESENCE, 7, 510, 8);
    { uint8_t t[AESFH_CTRL_MAX]; memcpy(t,msg,n); t[3] ^= 0x04u;
      CK(ctlm_open(t,(unsigned)n,&type,&idx,pay,&plen) == 0 && g_ctlm_rej_auth == 1,
         "★ a CMAC failure is counted auth (auth=%u)", g_ctlm_rej_auth);
      CK(ctlm_open(msg,(unsigned)n,&type,&idx,pay,&plen) == 1, "the authentic message is accepted"); }
    /* a length reject is classified (len=), never only counted in `reject` */
    reset();
    n = build(msg, AESFH_CT_PRESENCE, 7, 511, 8);
    CK(ctlm_open(msg,(unsigned)n - 1u,&type,&idx,pay,&plen) == 0 && g_ctlm_rej_len == 1 && g_ctlm_rej_auth == 0,
       "★ #464 a message shorter than its header's plen = len=1 (len=%u auth=%u)", g_ctlm_rej_len, g_ctlm_rej_auth);
    CK(ctlm_open(msg,4u,&type,&idx,pay,&plen) == 0 && g_ctlm_rej_len == 2,
       "★ #464 a message shorter than HDR+TAG = len=2 (len=%u)", g_ctlm_rej_len);
    CK(g_ctlm_reject == 2u, "★ #464 both counted in reject too (reject=%u)", g_ctlm_reject);

    /* a message under a DIFFERENT root must be rejected */
    reset();
    n = build(msg, AESFH_CT_PRESENCE, 7, 500, 8);
    g_hseed[0] ^= 0xFFu;                                   /* our root is now different */
    CK(ctlm_open(msg,(unsigned)n,&type,&idx,pay,&plen) == 0, "★ a foreign root must be rejected");
    CK(g_ctlm_rej_auth == 1 && g_ctlm_rej_replay == 0, "★ #213 a foreign root counts as AUTH, not replay");
    CK(g_ctlm_rejlen == (uint8_t)n && memcmp(g_ctlm_rejbuf, msg, n) == 0, "★ #216 the refused bytes are snapshotted exactly");
    /* as the transport delivers it — whole blocks, the tail zero-padded — the snapshot holds every delivered byte, not the
     * HDR+plen+TAG the parser derived (a pairing frame that fell through would keep only 18 of its 70 bytes) */
    { unsigned dl = ((unsigned)n + 9u) / 10u * 10u + 10u, i;
      for (i = (unsigned)n; i < dl; i++) msg[i] = 0u;
      CK(ctlm_open(msg, dl, &type, &idx, pay, &plen) == 0 && g_ctlm_rejlen == (uint8_t)dl && memcmp(g_ctlm_rejbuf, msg, dl) == 0,
         "★ #464 a padded delivery is snapshotted whole (rejlen=%u, delivered %u, derived %u)", g_ctlm_rejlen, dl, (unsigned)n); }
}

/* 2. replay */
static void t_replay(void)
{
    uint8_t msg[AESFH_CTRL_MAX], pay[64], plen, type; uint16_t idx;
    size_t n;
    reset();
    n = build(msg, AESFH_CT_PRESENCE, 7, 500, 4);
    CK(ctlm_open(msg,(unsigned)n,&type,&idx,pay,&plen) == 1, "first delivery accepted");
    CK(ctlm_open(msg,(unsigned)n,&type,&idx,pay,&plen) == 0, "★ THE SAME MESSAGE MUST NOT BE PROCESSED TWICE");
    CK(ctlm_open(msg,(unsigned)n,&type,&idx,pay,&plen) == 0, "★ and again");
    CK(g_ctlm_ok == 1 && g_ctlm_dup == 2 && g_ctlm_reject == 0,
       "★ a re-air is a DUPLICATE (ACKed, not processed), not a refusal (ok=%u dup=%u reject=%u)", g_ctlm_ok, g_ctlm_dup, g_ctlm_reject);
    CK(g_ctlm_last_authentic == 1, "★ ...and it owes its ACK again (the first may be what was lost)");

    /* an OLDER counter inside the sender's window, never seen here: the late first copy of an earlier message (the
     * ARQ's re-air of a message whose first airing was lost) — processed once */
    n = build(msg, AESFH_CT_PRESENCE, 7, 499, 4);
    CK(ctlm_open(msg,(unsigned)n,&type,&idx,pay,&plen) == 1, "★ a late first copy inside the window is processed");
    CK(ctlm_open(msg,(unsigned)n,&type,&idx,pay,&plen) == 0 && g_ctlm_dup == 3, "★ ...once");
    /* a NEWER counter is fresh and must be accepted */
    n = build(msg, AESFH_CT_PRESENCE, 7, 501, 4);
    CK(ctlm_open(msg,(unsigned)n,&type,&idx,pay,&plen) == 1, "a newer counter is accepted");
    /* below the window: whether it was seen is forgotten, so it is refused and owes no ACK */
    n = build(msg, AESFH_CT_PRESENCE, 7, 501u - AESFH_RW_BITS, 4);
    CK(ctlm_open(msg,(unsigned)n,&type,&idx,pay,&plen) == 0 && g_ctlm_last_authentic == 0,
       "★ a counter below the window is refused, with no ACK");
    CK(g_ctlm_rej_replay == 1 && g_ctlm_rej_auth == 0, "★ #213 counted as REPLAY, not auth (replay=%u auth=%u)", g_ctlm_rej_replay, g_ctlm_rej_auth);
    CK(g_ctlm_rej_idx == 7 && g_ctlm_rej_ctr == 501u - AESFH_RW_BITS && g_ctlm_rej_hw == 501, "★ the refusal's idx/ctr/high-water recorded");

    /* the window is PER SENDER: another index has its own; another type from the same sender shares the sender's (one
     * counter per radio across every type) */
    n = build(msg, AESFH_CT_PRESENCE, 8, 1, 4);
    CK(ctlm_open(msg,(unsigned)n,&type,&idx,pay,&plen) == 1, "★ a different idx has its own window");
    n = build(msg, AESFH_CT_NAME, 7, 501, 4);
    CK(ctlm_open(msg,(unsigned)n,&type,&idx,pay,&plen) == 0 && g_ctlm_dup == 4, "★ a counter its sender already used is a duplicate, whatever the type");
    n = build(msg, AESFH_CT_NAME, 7, 502, 4);
    CK(ctlm_open(msg,(unsigned)n,&type,&idx,pay,&plen) == 1, "...and its next counter is accepted");
}

/* N senders, through the real ctlm_deliver: the ARQ re-airs, the table's size, and a duplicate never reaching a handler.
 * The three -D faults of crypto-core's window (no window, eviction, a duplicate processed) each fail here. */
static void t_n_senders(void)
{
    uint8_t msg[AESFH_CTRL_MAX], a[AESFH_CTRL_MAX], pay[64], plen, type; uint16_t idx; size_t n, na;
    #define LOAD(m, ln_) do{ memset(&g_ctlb_rx,0,sizeof g_ctlb_rx); memcpy(g_ctlb_rx.buf,(m),(ln_)); \
        g_ctlb_rx.len = (uint8_t)((((ln_) + 7u) / 8u) * 8u);   /* v2 delivers k rows of 8 B */ g_ctlb_resp_cand.pend = 1; g_ctlb_resp_cand.dst = 0x55; }while(0)
    /* the ARQ: CALL A (counter 1000) is lost; the sender's next 75 counters (37.5 s at two a second) arrive; A's re-air
     * still arrives inside the window — processed once, ACKed; its later re-airs ACKed and never processed again */
    reset(); g_ctlb_resp_due.pend = 0; g_ctlb_resp_due_n = 0;
    na = build(a, AESFH_CT_CALL, 7, 1000, 8);
    for (unsigned k = 1; k <= 75u; k++) { n = build(msg, AESFH_CT_PING, 7, 1000u + k, 8); LOAD(msg, n); (void)ctlm_deliver(); }
    { const unsigned c0 = g_call_rx_n, due0 = g_ctlb_resp_due_n;
      g_ctlb_resp_due.pend = 0; LOAD(a, na); (void)ctlm_deliver();
      CK(g_call_rx_n == c0 + 1u && g_ctlb_resp_due_n == due0 + 1u,
         "★ an ARQ re-air of a message lost 37.5 s ago is processed and ACKed (handled +%u, ACK +%u)", g_call_rx_n - c0, g_ctlb_resp_due_n - due0);
      for (unsigned r = 0; r < 4u; r++) { g_ctlb_resp_due.pend = 0; LOAD(a, na); (void)ctlm_deliver(); }
      CK(g_call_rx_n == c0 + 1u, "★ its four later re-airs never reach the handler (handled +%u)", g_call_rx_n - c0);
      CK(g_ctlb_resp_due_n == due0 + 5u && g_ctlm_dup == 4u, "★ ...and each is ACKed again (ACK +%u dup=%u)", g_ctlb_resp_due_n - due0, g_ctlm_dup); }
    /* a full net: AESFH_RW_SENDERS senders each send, all accepted; each one's re-air is a duplicate; one more sender is
     * refused (no ACK) and refused again — and no current sender was evicted to make room */
    reset();
    { unsigned ok = 0, dup = 0;
      for (unsigned i = 0; i < AESFH_RW_SENDERS; i++) { n = build(msg, AESFH_CT_PRESENCE, (uint16_t)(200u + i), 50u + i, 4);
                                                        ok += (unsigned)ctlm_open(msg,(unsigned)n,&type,&idx,pay,&plen); }
      CK(ok == AESFH_RW_SENDERS && g_ctlm_nospace == 0, "★ %u senders fit the table (ok=%u nospace=%u)", AESFH_RW_SENDERS, ok, g_ctlm_nospace);
      n = build(msg, AESFH_CT_PRESENCE, 999, 77, 4);
      CK(ctlm_open(msg,(unsigned)n,&type,&idx,pay,&plen) == 0 && g_ctlm_nospace == 1 && g_ctlm_last_authentic == 0,
         "★ one sender more is refused, owing no ACK (nospace=%u)", g_ctlm_nospace);
      for (unsigned i = 0; i < AESFH_RW_SENDERS; i++) { n = build(msg, AESFH_CT_PRESENCE, (uint16_t)(200u + i), 50u + i, 4);
                                                        if (!ctlm_open(msg,(unsigned)n,&type,&idx,pay,&plen) && g_ctlm_last_authentic) dup++; }
      CK(dup == AESFH_RW_SENDERS, "★ ...and no current sender was evicted for it: every re-air is still a duplicate (%u)", dup);
      n = build(msg, AESFH_CT_PRESENCE, 999, 77, 4);
      CK(ctlm_open(msg,(unsigned)n,&type,&idx,pay,&plen) == 0 && g_ctlm_nospace == 2, "the extra sender is refused again"); }
    #undef LOAD
}

/* 3. the two refusals that are security.
 * The time-based counter through the real trust boundary. The sender reflashes (RAM counter back to 0) — its first message
 * must still be accepted by a peer holding a high-water from before; and a receiver that rebooted (empty table) must still
 * refuse an old capture replayed at it. */
static void t_fresh(void)
{
    uint8_t msg[AESFH_CTRL_MAX], pay[64], plen, type; uint16_t idx;
    size_t n; uint32_t T = 2284062u, pre = 0, c;   /* a shared clock base measured on two radios */
    reset(); g_rtc_stub = T + 600u;
    for (unsigned i = 0; i < 20; i++) pre = aesfh_ctrl_counter_next(pre, T + i);   /* before the reflash */
    n = build(msg, AESFH_CT_PRESENCE, 7, pre, 4);
    CK(ctlm_open(msg,(unsigned)n,&type,&idx,pay,&plen) == 1, "pre-reflash message accepted (sets the high-water)");
    c = aesfh_ctrl_counter_next(0u, T + 600u);                                     /* the reflashed sender */
    n = build(msg, AESFH_CT_PRESENCE, 7, c, 4);
    CK(ctlm_open(msg,(unsigned)n,&type,&idx,pay,&plen) == 1, "★ #229 the REFLASHED sender's first message is ACCEPTED");
    CK(g_ctlm_rej_replay == 0, "★ #229 ...not refused as a replay (replay=%u)", g_ctlm_rej_replay);
    /* the receiver reboots: empty high-water table, 3 h later someone replays that capture */
    reset(); g_rtc_stub = T + 600u + 3u * 3600u;
    CK(ctlm_open(msg,(unsigned)n,&type,&idx,pay,&plen) == 0, "★ #229 a REBOOTED receiver refuses a 3 h old capture");
    CK(g_ctlm_rej_stale == 1 && g_ctlm_rej_replay == 0 && g_ctlm_rej_auth == 0,
       "★ #229 ...counted as STALE, not replay/auth (stale=%u)", g_ctlm_rej_stale);
    CK(g_ctlm_last_authentic == 0, "★ #337 C2 a stale message owes NO ACK (it was never processed; #229's 'still ACKed' retracted)");
}

/* a radio whose clock is wrong must still be able to do time sync — and only time sync */
static void t_ts_oow(void)
{
    uint8_t msg[AESFH_CTRL_MAX], pay[64], plen, type; uint16_t idx; size_t n;
    uint32_t T = 1791308381u;                       /* the receiver's (correct) clock */
    uint32_t wiped = aesfh_ctrl_counter_next(0u, 1590576344u);   /* a sender whose clock reads 2020 */
    uint32_t future = aesfh_ctrl_counter_next(0u, T + 400000000u);
    reset(); g_rtc_stub = T;
    n = build(msg, AESFH_CT_TIMEREQ, 7, wiped, 13);
    CK(ctlm_open(msg,(unsigned)n,&type,&idx,pay,&plen) == 1 && type == AESFH_CT_TIMEREQ,
       "★ #281 a TIMEREQ from a wiped clock is ACCEPTED (it is the way back)");
    CK(g_ctlm_last_oow == 1 && g_ctlm_ts_oow == 1 && g_ctlm_last_ctr == wiped && g_ctlm_rej_stale == 0,
       "★ #281 ...marked out-of-window, with the sender's counter (oow=%u ctr ok=%d)", g_ctlm_ts_oow, g_ctlm_last_ctr == wiped);
    n = build(msg, AESFH_CT_TIMERESP, 7, future, 21);
    CK(ctlm_open(msg,(unsigned)n,&type,&idx,pay,&plen) == 1, "★ #281 a TIMERESP from far in the future is accepted too");
    n = build(msg, AESFH_CT_TIMERESP, 7, aesfh_ctrl_counter_next(0u, T), 21);
    CK(ctlm_open(msg,(unsigned)n,&type,&idx,pay,&plen) == 1 && g_ctlm_last_oow == 0,
       "★ #281 ...and did NOT poison the high-water: an in-window reply after it still opens (oow=%u)", g_ctlm_last_oow);
    n = build(msg, AESFH_CT_PRESENCE, 7, wiped, 4);
    CK(ctlm_open(msg,(unsigned)n,&type,&idx,pay,&plen) == 0 && g_ctlm_rej_stale == 1,
       "★ #281 the exemption is TIME SYNC ONLY: a stale presence beacon is still refused (stale=%u)", g_ctlm_rej_stale);
    /* Auto Power's evidence: an authentic out-of-window message (refused or time sync) marks the net's clocks as
     * disagreeing; an in-window one does not. Each path on its own, from a clean mark. */
    reset(); g_rtc_stub = T;
    n = build(msg, AESFH_CT_PRESENCE, 7, aesfh_ctrl_counter_next(0u, T), 4);
    CK(ctlm_open(msg,(unsigned)n,&type,&idx,pay,&plen) == 1 && !ctlm_clock_skew_recent(600000u),
       "★ #281 an in-window message is NOT clock-skew evidence");
    n = build(msg, AESFH_CT_PRESENCE, 8, wiped, 4);
    CK(ctlm_open(msg,(unsigned)n,&type,&idx,pay,&plen) == 0 && ctlm_clock_skew_recent(600000u),
       "★ #281 a refused STALE message marks the clocks as disagreeing");
    k_ticks += 600000u;
    CK(!ctlm_clock_skew_recent(600000u), "★ #281 ...and the mark ages out");
    reset(); g_rtc_stub = T;
    n = build(msg, AESFH_CT_TIMEREQ, 7, wiped, 13);
    CK(ctlm_open(msg,(unsigned)n,&type,&idx,pay,&plen) == 1 && ctlm_clock_skew_recent(600000u),
       "★ #281 an out-of-window TIME SYNC message (accepted) marks it too");
}

static void t_refusals(void)
{
    uint8_t msg[AESFH_CTRL_MAX], pay[64], plen, type; uint16_t idx;
    size_t n;

    /* no seed: an unpaired radio must refuse everything */
    reset();
    n = build(msg, AESFH_CT_PRESENCE, 7, 500, 4);
    memset(g_hseed, 0, sizeof g_hseed);
    CK(ctlm_open(msg,(unsigned)n,&type,&idx,pay,&plen) == 0,
       "★ an UNPAIRED radio must refuse — authenticating under a null key verifies anything");
    CK(g_ctlm_noseed == 1, "counted, got %u", g_ctlm_noseed);

    /* an encrypted control send needs a set clock (counter re-mint after a reboot = keystream reuse) */
    reset();
    g_host_rtc_ok = 1; CK(ctlm_enc_ready() == 1, "seed + clock: encrypted sends allowed");
    g_host_rtc_ok = 0; CK(ctlm_enc_ready() == 0 && g_ctlm_enc_noclock == 1, "★ no clock: encrypted sends refused and counted");
    g_host_rtc_ok = 1;
    /* two radios sharing a role mint the same CTR block (type, idx = role bit, clock counter) */
    g_host_role_set = 0; CK(ctlm_enc_ready() == 0 && g_ctlm_enc_norole == 1, "★ no v3 role: encrypted sends refused and counted");
    /* the reason is asked without counting, and an unassigned role is not "no clock" */
    CK(ctlm_enc_why() == CTLM_ENC_NOROLE && g_ctlm_enc_norole == 1 && g_ctlm_enc_noclock == 1,
       "★ #337 C3-7 ctlm_enc_why names the role, counts nothing (norole=%u noclock=%u)",
       (unsigned)g_ctlm_enc_norole, (unsigned)g_ctlm_enc_noclock);
    g_host_role_set = 1;
    /* a net of more than two: a granted index seals encrypted control; the role's index no longer does, an override
     * back to it is refused like any other */
    g_host_granted = 5; g_my_idx = 5;
    CK(ctlm_enc_ready() == 1, "★ a granted member index (5) seals encrypted control");
    g_my_idx = 1;
    CK(ctlm_enc_why() == CTLM_ENC_IDX, "★ ...and the role's index (1) is refused once an index is granted");
    g_host_granted = -1;
    CK(ctlm_enc_ready() == 1, "(control) with no grant, the role's index seals");
    /* an exhausted counter would repeat its CTR block: encrypted sends refused and counted */
    g_host_ctr_out = 1; CK(ctlm_enc_ready() == 0 && g_ctlm_enc_exhausted == 1, "★ #337 K3-2 counter exhausted: encrypted sends refused");
    g_host_ctr_out = 0;

    /* one peer using every control type takes ONE entry (its counter is one across every type) */
    reset();
    { static const uint8_t T[] = { AESFH_CT_PRESENCE, AESFH_CT_PRESENCE_ACK, AESFH_CT_NAME, AESFH_CT_CFG_ADVERT,
                                   AESFH_CT_CFG_GRANT, AESFH_CT_CFG_CHUNK, AESFH_CT_PWRCTL, AESFH_CT_CALL,
                                   AESFH_CT_CALL_ACK, AESFH_CT_CALL_END, AESFH_CT_TIMEREQ, AESFH_CT_TIMERESP,
                                   AESFH_CT_PING, AESFH_CT_PONG };
      for (unsigned i = 0; i < sizeof T; i++) {
          n = build(msg, T[i], 0, 10u + i, 4);   /* the peer's index (1 is ours: a reflection, dropped) */
          CK(ctlm_open(msg,(unsigned)n,&type,&idx,pay,&plen) == 1, "★ one peer's type 0x%02x accepted (C1)", T[i]);
      }
      { unsigned used = 0; for (unsigned i = 0; i < AESFH_RW_SENDERS; i++) used += g_ctlm_rw.e[i].used;
        CK(g_ctlm_nospace == 0 && used == 1u, "★ one peer's full type set is one replay entry (used=%u nospace=%u)", used, g_ctlm_nospace); } }

    /* table full: must refuse, never fall back to opening without a replay check */
    reset();
    for (unsigned i = 0; i < AESFH_RW_SENDERS; i++) {
        n = build(msg, AESFH_CT_PRESENCE, (uint16_t)(100 + i), 10, 4);
        CK(ctlm_open(msg,(unsigned)n,&type,&idx,pay,&plen) == 1, "entry %u taken", i);
    }
    n = build(msg, AESFH_CT_PRESENCE, 999, 10, 4);
    CK(ctlm_open(msg,(unsigned)n,&type,&idx,pay,&plen) == 0,
       "★ a FULL replay table must REFUSE — otherwise it becomes a replay window an attacker can open");
    CK(g_ctlm_nospace == 1, "counted, got %u", g_ctlm_nospace);
    CK(g_ctlm_last_authentic == 0, "★ #314 C1 a nospace refusal owes no ACK (it was never processed)");
    /* and the existing peers still work, with their counters intact */
    n = build(msg, AESFH_CT_PRESENCE, 100, 10, 4);
    CK(ctlm_open(msg,(unsigned)n,&type,&idx,pay,&plen) == 0 && g_ctlm_dup == 1, "★ an existing peer's re-air is still a duplicate");
    n = build(msg, AESFH_CT_PRESENCE, 100, 11, 4);
    CK(ctlm_open(msg,(unsigned)n,&type,&idx,pay,&plen) == 1, "and its fresh message still accepted");
}

/* 4. a message must never be too long for the transport */
static void t_fits(void)
{
    uint8_t msg[AESFH_CTRL_MAX];
    size_t n = build(msg, AESFH_CT_PRESENCE, 1, 1, 20);
    CK(n <= CTLB_MAX_MSG, "a 20 B payload gives %u B — must fit the %u B transport",
       (unsigned)n, CTLB_MAX_MSG);
    CK(ctlb_blocks_for((unsigned)n) <= CTLB_MAX_BLOCKS, "and %u blocks", ctlb_blocks_for((unsigned)n));
}

/* The burst reassembler hands up blocks*12 bytes with the last block zero-padded (it knows the block count from the
 * header, not the byte length). ctlm_open must derive the real message length from plen (msg[8]) and still authenticate:
 * build a message, present it in a padded blocks*12 buffer, and require it still opens; and require a plen that overruns
 * the buffer is refused (a bounds check, not a crash).
 * The reject snapshot through the real path (R-C5): ctlm_deliver trims the length before ctlm_open, so a direct call would
 * prove nothing. A refused message delivered as whole blocks (tail bytes nonzero, so a cut is visible) must be snapshotted
 * whole, every delivered byte. */
static void t_rejsnap_deliver(void)
{
    uint8_t msg[AESFH_CTRL_MAX]; size_t n; unsigned dl, i;
    reset();
    n = build(msg, AESFH_CT_PRESENCE, 7, 520, 8);                 /* 9+8+8 = 25 B */
    msg[n - 1u] ^= 0x01u;                                          /* a broken tag: refused */
    memset(&g_ctlb_rx, 0, sizeof g_ctlb_rx); memcpy(g_ctlb_rx.buf, msg, n);
    g_ctlb_rx.len = (uint8_t)(((n + 7u) / 8u) * 8u);              /* v2 (#146) delivers whole 8-byte rows past the message */
    dl = ctlb_rx_len(&g_ctlb_rx);
    for (i = (unsigned)n; i < dl; i++) g_ctlb_rx.buf[i] = (uint8_t)(0xA0u + i);
    (void)ctlm_deliver();
    CK(g_ctlm_rejlen == (uint8_t)dl && memcmp(g_ctlm_rejbuf, g_ctlb_rx.buf, dl) == 0,
       "★ #464 a refused delivery is snapshotted WHOLE through ctlm_deliver (rejlen=%u, delivered %u, message %u)",
       g_ctlm_rejlen, dl, (unsigned)n);
}

static void t_padded(void)
{
    uint8_t msg[AESFH_CTRL_MAX], pad[CTLB_MAX_MSG], pay[64], plen, type; uint16_t idx;
    reset();
    size_t n = build(msg, AESFH_CT_PRESENCE, 9, 700, 20);   /* 9+20+8 = 37 B */
    unsigned padlen = ctlb_blocks_for((unsigned)n) * CTLB_BLK_LEN;   /* 4*12 = 48 B, as the RX delivers */
    CK(padlen > (unsigned)n, "padded len %u exceeds message %u (else the test is vacuous)", padlen, (unsigned)n);
    memset(pad, 0, sizeof pad); memcpy(pad, msg, (size_t)n);
    CK(ctlm_open(pad, padlen, &type, &idx, pay, &plen) == 1,
       "★ a genuine message in a zero-padded blocks*12 buffer STILL opens (real len from plen)");
    CK(type == AESFH_CT_PRESENCE && idx == 9 && plen == 20, "padded round-trip type=%u idx=%u plen=%u",
       type, idx, plen);
    /* a plen byte claiming more than the buffer holds must be refused, not read past the end */
    reset();
    n = build(msg, AESFH_CT_PRESENCE, 9, 701, 20);
    memset(pad, 0, sizeof pad); memcpy(pad, msg, (size_t)n);
    pad[8] = 0x7Fu;                                          /* plen 127 -> real 144 > 48 */
    CK(ctlm_open(pad, ctlb_blocks_for((unsigned)n) * CTLB_BLK_LEN, &type, &idx, pay, &plen) == 0,
       "★ a plen that overruns the reassembled buffer must be refused");

    /* The handler's view. ctlm_open() trims the padding into a local mlen, so a dispatch length left padded would reach
     * every feature handler (NAME_ADVERT / CALL / time sync / band plan), which re-opens the raw buffer itself with that
     * length. aesfh_ctrl_open requires HDR+plen+TAG == mlen exactly, so they would all reject what the trust boundary had
     * just accepted. These two assertions state the contract the dispatcher must meet: padded fails, trimmed opens — so
     * anything that hands a handler an untrimmed length is a defect, not a nuance. */
    reset();
    {
        uint8_t t2; uint16_t i2; uint32_t c2; uint8_t p2[64], pl2;
        size_t nn = build(msg, AESFH_CT_PRESENCE, 9, 702, 20);       /* 9+20+8 = 37 B */
        unsigned padded = ctlb_blocks_for((unsigned)nn) * CTLB_BLK_LEN;   /* 48 B as delivered */
        memset(pad, 0, sizeof pad); memcpy(pad, msg, (size_t)nn);
        CK(aesfh_ctrl_open(pad, padded, g_hseed, &t2, &i2, &c2, p2, &pl2, 0) == 0,
           "a handler re-opening with the PADDED dispatch length must FAIL (%u vs real %u) — this is "
           "exactly what rejected every CFG_CHUNK", padded, (unsigned)nn);
        unsigned trimmed = (unsigned)AESFH_CTRL_HDR + pad[8] + (unsigned)AESFH_CTRL_TAG;
        CK(trimmed == (unsigned)nn, "the header's own plen recovers the true length (%u vs %u)",
           trimmed, (unsigned)nn);
        CK(aesfh_ctrl_open(pad, trimmed, g_hseed, &t2, &i2, &c2, p2, &pl2, 0) == 1,
           "...and with the TRIMMED length it opens — so the dispatcher must trim, once, for all "
           "four handlers");
    }
}


/* `ctl send`: no dst = the group send; a dst = individual + ARQ, parsed decimal (the form `dmrid` prints). 12345 is chosen
 * so hex and decimal readings differ (R-M5): hex would be 0x12345 = 74565. */
static void t_send_route(void)
{
    char a0[]="ctl", a1[]="send", a2[]="14", a3[]="12345";
    char *g[] = { a0, a1, a2 }, *i[] = { a0, a1, a2, a3 };
    reset(); g_arq_calls = 0;
    cmd_ctl(3, g);
    CK(g_tx_calls == 1 && g_arq_calls == 0, "no dst -> the group send (ctlb_tx_message), no ARQ");
    reset(); g_arq_calls = 0;
    cmd_ctl(4, i);
    CK(g_arq_calls == 1 && g_tx_calls == 0, "dst -> ctlb_send_arq (individual + ARQ)");
    CK(g_arq_dst == 12345u, "★ dst parsed DECIMAL: got %u (74565 would be the hex misreading)", g_arq_dst);
}

/* Ack only what authenticated — through the real ctlm_deliver: a genuine message promotes its ACK candidate (and quiets a
 * pairing reply beacon), a tampered one withholds it, a resent duplicate still ACKs. */
static void t_ack_after_auth(void)
{
    uint8_t msg[AESFH_CTRL_MAX]; size_t n;
    reset();
    n = build(msg, AESFH_CT_PRESENCE, 7, 900, 8);
    #define LOAD(m, ln_) do{ memset(&g_ctlb_rx,0,sizeof g_ctlb_rx); memcpy(g_ctlb_rx.buf,(m),(ln_)); \
        g_ctlb_rx.len = (uint8_t)((((ln_) + 7u) / 8u) * 8u);   /* v2 delivers k rows of 8 B */ g_ctlb_resp_cand.pend = 1; g_ctlb_resp_cand.dst = 0x55; }while(0)
    { xch_spec rs; memset(&rs, 0, sizeof rs); rs.build = rb_build; rs.tries = 2u;
      xch_request(XCH_PAIR_REPLY, &rs); }          /* a pairing REPLY job still to air */
    g_ctlm_beacon_quieted = 0; g_ctlb_resp_due.pend = 0; g_ctlb_resp_withheld = 0; g_ctlb_resp_due_n = 0;
    g_peer_proved = 0;
    LOAD(msg, n); (void)ctlm_deliver();
    CK(g_ctlb_resp_due.pend && g_ctlb_resp_due_n == 1, "★ authentic -> ACK owed");
    CK(g_peer_proved == 1, "★ #305 an authentic message is offered to the pairing as the peer's proof (%u)", g_peer_proved);
    CK(!xch_busy(XCH_PAIR_REPLY) && g_ctlm_beacon_quieted == 1, "★ (C) an authentic message ends the pairing reply job");
    /* a JOIN's reply: the joiner holds only its previous key until the CONFIRM opens, so an authentic message is from its
     * previous net and proves nothing about the inviter: the reply job airs on */
    { xch_spec rs; memset(&rs, 0, sizeof rs); rs.build = rb_build; rs.tries = 2u;
      xch_request(XCH_PAIR_REPLY, &rs); }
    g_msg_proves = 0; g_ctlm_beacon_quieted = 0;
    n = build(msg, AESFH_CT_PRESENCE, 7, 901, 8);
    LOAD(msg, n); (void)ctlm_deliver();
    CK(xch_busy(XCH_PAIR_REPLY) && g_ctlm_beacon_quieted == 0, "★ (C) a join's reply job is not ended by a message under another key");
    g_msg_proves = 1; xch_cancel(XCH_PAIR_REPLY); g_peer_proved = 1; g_ctlb_resp_due_n = 1;
    n = build(msg, AESFH_CT_PRESENCE, 7, 900, 8);
    g_ctlb_resp_due.pend = 0;
    LOAD(msg, n); (void)ctlm_deliver();                  /* the SAME message again: a resend whose ACK we lost */
    CK(g_ctlb_resp_due.pend && g_ctlb_resp_due_n == 2, "★ a replay-refused DUPLICATE is still ACKed (else the sender resends forever)");
    g_ctlb_resp_due.pend = 0;
    { uint8_t t[AESFH_CTRL_MAX]; memcpy(t, msg, n); t[12] ^= 0x40u;   /* a foreign block's worth of damage */
      LOAD(t, n); (void)ctlm_deliver(); }
    CK(!g_ctlb_resp_due.pend && g_ctlb_resp_withheld == 1, "★ a message that fails its CMAC is NOT ACKed");
    CK(g_peer_proved == 1, "★ #305 ...and neither a replay nor a CMAC failure counts as the peer's proof (%u)", g_peer_proved);
    /* an authentic message under our own index is our own, reflected: it proves no peer and keeps the pairing reply job
     * airing */
    { xch_spec rs; memset(&rs, 0, sizeof rs); rs.build = rb_build; rs.tries = 2u;
      xch_request(XCH_PAIR_REPLY, &rs); }
    g_peer_proved = 0; g_ctlm_beacon_quieted = 0; g_ctlm_rej_self = 0; g_ctlb_resp_due.pend = 0;
    g_ctl_seq = 1000u; g_ctlm_rej_twin = 0; { unsigned nt0 = g_notify;   /* 903 <= our last minted: a reflection */
    n = build(msg, AESFH_CT_PRESENCE, g_my_idx, 903, 8);
    LOAD(msg, n); (void)ctlm_deliver();
    CK(g_ctlm_rej_self == 1 && !g_ctlb_resp_due.pend, "★ #337 K17-2 our own index was not dropped at the trust boundary (self=%u ack=%u)",
       g_ctlm_rej_self, g_ctlb_resp_due.pend);
    CK(g_peer_proved == 0 && xch_busy(XCH_PAIR_REPLY) && g_ctlm_beacon_quieted == 0,
       "★ #337 K16-4 our own reflected message proved the peer (%u) / quieted the reply beacon (%u)",
       g_peer_proved, g_ctlm_beacon_quieted);
    CK(g_ctlm_rej_twin == 0 && g_notify == nt0, "★ #337 C18-5 our own reflection was reported as a twin");
    /* a counter above ours under our index = a peer that shares it: dropped, but said once */
    n = build(msg, AESFH_CT_PRESENCE, g_my_idx, 2000, 8); LOAD(msg, n); (void)ctlm_deliver();
    n = build(msg, AESFH_CT_PRESENCE, g_my_idx, 2001, 8); LOAD(msg, n); (void)ctlm_deliver();
    CK(g_ctlm_rej_self == 3 && g_ctlm_rej_twin == 2 && g_notify == nt0 + 1u,
       "★ #337 C18-5 a peer sharing our index was not said once (twin=%u notify=+%u)", g_ctlm_rej_twin, g_notify - nt0); }
    xch_cancel(XCH_PAIR_REPLY);
    /* an authentic message, then one refused on its length: the second must not inherit the first's verdict */
    n = build(msg, AESFH_CT_PRESENCE, 7, 905, 8);
    LOAD(msg, n); (void)ctlm_deliver();
    CK(g_ctlb_resp_due.pend, "★ #314 C1 (authentic message ACKed first)");
    g_ctlb_resp_due.pend = 0; g_ctlb_resp_withheld = 0;
    { uint8_t t[AESFH_CTRL_MAX]; memcpy(t, msg, n); t[8] = 60u;     /* plen claims more than arrived */
      LOAD(t, n); (void)ctlm_deliver(); }
    CK(!g_ctlb_resp_due.pend, "★ #314 C1 a message refused on its length is NOT ACKed (stale authentic verdict)");
    /* through the delivered path: a set clock, and an authentic message 3 h older than it (a CFG chunk from a peer whose
     * clock is off) — refused as stale and not ACKed, so the sender's ARQ learns it was not delivered */
    { uint32_t T = 2284062u; g_rtc_stub = T + 3u * 3600u;
      n = build(msg, AESFH_CT_CFG_CHUNK, 7, aesfh_ctrl_counter_next(0u, T), 8);
      g_ctlb_resp_due.pend = 0; g_ctlb_resp_due_n = 0; g_ctlm_rej_stale = 0;
      LOAD(msg, n); (void)ctlm_deliver();
      CK(g_ctlm_rej_stale == 1, "C2 setup: the message was not refused as stale (stale=%u)", g_ctlm_rej_stale);
      CK(!g_ctlb_resp_due.pend && g_ctlb_resp_due_n == 0, "★ #337 C2 a STALE message was ACKed (never processed)");
      g_rtc_stub = 0; }
    #undef LOAD
}

/* A handler may take back the ACK its message just earned — the pairing plan handover: the initiator commits on the ACK, so
 * a plan the joiner refuses must not be ACKed. Through the real ctlm_deliver + ctlb_resp_decide. */
static void t_refuse(void)
{
    uint8_t msg[AESFH_CTRL_MAX]; size_t n;
    #define LOAD(m, ln_, cand) do{ memset(&g_ctlb_rx,0,sizeof g_ctlb_rx); memcpy(g_ctlb_rx.buf,(m),(ln_));         g_ctlb_rx.len = (uint8_t)((((ln_) + 7u) / 8u) * 8u);   /* v2 delivers k rows of 8 B */ g_ctlb_resp_cand.pend = (cand); g_ctlb_resp_cand.dst = 0x55; }while(0)
    reset(); g_ctlb_resp_due.pend = 0; g_ctlb_resp_due_n = 0; g_ctlb_resp_refused = 0;
    n = build(msg, AESFH_CT_CFG_CHUNK, 7, 910, 8);
    g_host_bpw_refuse = 0; LOAD(msg, n, 1); (void)ctlm_deliver();
    CK(g_ctlb_resp_due.pend && g_ctlb_resp_due_n == 1 && g_ctlb_resp_refused == 0, "control: an accepted chunk is ACKed");
    g_ctlb_resp_due.pend = 0; g_ctlb_resp_due_n = 0;
    n = build(msg, AESFH_CT_CFG_CHUNK, 7, 911, 8);
    g_host_bpw_refuse = 1; LOAD(msg, n, 1); (void)ctlm_deliver();
    CK(!g_ctlb_resp_due.pend && g_ctlb_resp_due_n == 0 && g_ctlb_resp_refused == 1,
       "★ #318 an authentic chunk whose plan the handler REFUSED is not ACKed (pend=%d due=%u refused=%u)",
       g_ctlb_resp_due.pend, (unsigned)g_ctlb_resp_due_n, (unsigned)g_ctlb_resp_refused);
    /* an ACK still owed for an earlier message survives a later refusal that earned none of its own */
    n = build(msg, AESFH_CT_CFG_CHUNK, 7, 912, 8);
    g_host_bpw_refuse = 0; LOAD(msg, n, 1); (void)ctlm_deliver();
    n = build(msg, AESFH_CT_CFG_CHUNK, 7, 913, 8);
    g_host_bpw_refuse = 1; LOAD(msg, n, 0); (void)ctlm_deliver();     /* a group copy: no ACK candidate of its own */
    CK(g_ctlb_resp_due.pend && g_ctlb_resp_refused == 1, "★ #318 a refusal takes back only ITS OWN message's ACK");
    /* the initiator's ARQ resend of the refused chunk is the same bytes: ctlm_open refuses it as a replay, before any
     * handler runs — so the withhold must be consulted there, or the resend is ACKed and the initiator commits */
    g_ctlb_resp_due.pend = 0; g_ctlb_resp_due_n = 0; g_ctlb_resp_refused = 0;
    n = build(msg, AESFH_CT_CFG_CHUNK, 7, 914, 8);
    g_host_bpw_refuse = 1; LOAD(msg, n, 1); (void)ctlm_deliver();          /* refused: sticky from here */
    g_host_bpw_refuse = 0; g_host_bpw_sticky = 1;
    LOAD(msg, n, 1); (void)ctlm_deliver();                                  /* the resend */
    CK(g_ctlm_dup >= 1, "C4 setup: the resend was not taken as a duplicate");
    CK(!g_ctlb_resp_due.pend && g_ctlb_resp_due_n == 0, "★ #337 C4 a refused handover's RESEND (a replay) was ACKed");
    /* control: a replay of an ordinary message, with no refusal standing, still owes its ACK (the lost-ACK resend) */
    g_host_bpw_sticky = 0; g_ctlb_resp_due.pend = 0; g_ctlb_resp_due_n = 0;
    LOAD(msg, n, 1); (void)ctlm_deliver();
    CK(g_ctlb_resp_due.pend, "C4 control: a replay with no refusal standing is not ACKed");
    g_host_bpw_refuse = 0;
    #undef LOAD
}

/* #146 S4: a radio still on transport v1 heard (its headers counted oldver=, nothing decoded) — said on the panel and the
 * console when the count moves, at most once per CTLM_OLDVER_NOTE_MS: an old radio keeps airing its time sync and presence,
 * and each airing must not beep. A move inside the quiet window is said when the window has passed. */
static void t_oldver_note(void)
{
    unsigned n0 = g_notify;
    ctlm_oldver_service();
    CK(g_notify == n0, "nothing heard: nothing said (notify +%u)", g_notify - n0);
    g_ctlb_rx.n_oldver++; ctlm_oldver_service();
    CK(g_notify == n0 + 1u, "★ a v1 header heard: said (notify +%u)", g_notify - n0);
    ctlm_oldver_service();
    CK(g_notify == n0 + 1u, "★ ...and not again while the count stands still (notify +%u)", g_notify - n0);
    g_ctlb_rx.n_oldver++; k_ticks += 1000u; ctlm_oldver_service();
    CK(g_notify == n0 + 1u, "★ the old radio's next airing, inside the quiet window: not said (notify +%u)", g_notify - n0);
    k_ticks += CTLM_OLDVER_NOTE_MS; ctlm_oldver_service();
    CK(g_notify == n0 + 2u, "★ ...said once the window has passed (notify +%u)", g_notify - n0);
    CK(g_ctlm_oldver_said == g_ctlb_rx.n_oldver, "#154 `ctl` oldver-said= is the count last said (%u of %u)",
       (unsigned)g_ctlm_oldver_said, (unsigned)g_ctlb_rx.n_oldver);
    k_ticks += CTLM_OLDVER_NOTE_MS; ctlm_oldver_service();
    CK(g_notify == n0 + 2u, "...and a window with nothing new heard says nothing (notify +%u)", g_notify - n0);
}

int main(void)
{
    t_authentic(); t_replay_per_key(); t_replay(); t_fresh(); t_ts_oow(); t_refusals(); t_fits(); t_rejsnap_deliver(); t_padded(); t_send_route(); t_ack_after_auth(); t_n_senders();
    t_refuse();
    t_oldver_note();
    if (fails) { printf("ctlmsghost: %d FAILED\n", fails); return 1; }
    printf("ctlmsghost: all checks passed (%u replay senders x %u counters, real AES-CMAC)\n", AESFH_RW_SENDERS, AESFH_RW_BITS);
    return 0;
}

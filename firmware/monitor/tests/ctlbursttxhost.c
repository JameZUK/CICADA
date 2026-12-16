/* ctlbursttxhost — host self-check of the control-burst emission layer (ctl_burst_tx.inc.c).
 *
 * The property this file exists for: the transmitter is turned off on every exit path. A control message that is refused,
 * NAKed halfway, or aborted must still leave the PA off — on a radio that may be far away and unattended, that is the one
 * thing this code cannot get wrong. Every test below asserts the un-key count, not just the happy path. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* ---- the firmware surface this layer sits on, stubbed ---------------------------------------- */
#define SCT_ACK_MS 200u
#include "engine_model.h"   /* the real engine_ctx — a hand-kept copy would miss a field */

static uint8_t  g_tx_active;
static uint8_t  g_dmr_cc = 1;
static uint32_t g_cur_khz = 440000u;

/* The hop schedule, stubbed — ctl_burst_tx asks it which channel the net is on rather than transmitting on g_cur_khz,
 * because a receiver following the time-locked schedule would otherwise sit away from a sender that never hopped (measured:
 * 100 kHz). Both stubs are deliberately inert here: fh_net_khz_at() returns 0 = "FH not armed", which is the branch that
 * keeps g_cur_khz. A test that wanted to exercise the hopping branch would set a non-zero return and assert c.khz
 * followed it. */
static uint32_t g_stub_net_khz = 0u;      /* 0 = FH off; set non-zero to exercise the hop branch */
static uint32_t rtc_read(void) { return 1591444800u; }
static uint32_t fh_net_khz_at(uint32_t t, uint32_t *ctr_out, uint32_t *idx_out)
{ (void)t; if(ctr_out) *ctr_out = 0u; if(idx_out) *idx_out = 0u; return g_stub_net_khz; }

/* net_active_khz(), stubbed with the same precedence the firmware uses: pairing beats the FH schedule beats the configured
 * channel. Stubbed rather than pulled in because rtc_hop.inc.c is not part of this harness — but the order is reproduced
 * deliberately, because it is the thing that can go wrong: a joiner airing its pairing REPLY on its FH schedule channel
 * while the initiator listens on the rendezvous. Default g_stub_parked = 0. */
static unsigned g_stub_parked  = 0u;      /* 1 = a pairing park is in force */
static uint32_t g_stub_rv_khz  = 440350u; /* the rendezvous while parked */
static uint32_t net_active_khz(uint32_t fallback_khz)
{
    if (g_stub_parked) return g_stub_rv_khz;
    if (g_stub_net_khz) return g_stub_net_khz;
    return fallback_khz;
}

/* the kernel tick, stubbed: advance it by a settable amount per drain so the train timing record (g_ctlb_t_ms) can be
 * asserted — on hardware the SCT's withheld ACK makes each entry ~60 ms; here the stub decides. */
static uint32_t k_ticks;
static uint32_t g_pair_park_restored;   /* stub: the park-restore generation (rtc_hop.inc.c) */
static volatile uint32_t g_disp_tk[4];   /* stub: per-thread dispatch ticks (kernel.inc.c) */
static void con_sec_snap(void) { }   /* stub: console section ticks (kernel.inc.c) */
static void ctl_add(uint8_t kind, uint8_t v) { (void)kind; (void)v; }   /* stub: the call-timeline ring (sct.inc.c) */
static uint32_t g_tick_per_drain = 60u;
static unsigned g_abort;                       /* io_abort_requested() answer */
static unsigned g_abort_reads;                 /* how often the layer read the console */
/* test double of the real chokepoint (io.inc.c): a background over (g_ctlb_keying) runs the PA cap and a fresh latch and
 * never reads the console; otherwise one console byte is read. Declared before its globals. */
static volatile uint8_t g_ctlb_keying; static uint8_t g_ctlb_latch0;
static unsigned g_latch; static unsigned g_keydown_checks;
static int io_abort_requested(void) {
    if (g_ctlb_keying) { g_keydown_checks++; return (int)(g_latch && !g_ctlb_latch0); }
    g_abort_reads++; return (int)g_abort; }
/* g_latch = io_abort_latched() answer (power-off supervisor) — declared above with the chokepoint double */
static int io_abort_latched(void) { return (int)g_latch; }
/* g_keydown_checks: the PA cap must still be enforced on a background over (declared above) */
static void keydown_check(void) { g_keydown_checks++; }
static unsigned g_wdt; static void wdt_kick(void) { g_wdt++; }

/* every burst the layer emits, captured verbatim */
#define CAP_MAX 256     /* a bulk over (#129) airs ~175 bursts */
static struct { uint8_t type; uint8_t buf[40]; uint32_t len; } g_cap[CAP_MAX];
static unsigned g_ncap;
static unsigned g_nak_after;                   /* NAK the Nth drain (0 = never) */
static unsigned g_ndrain;

static void sct_send(uint8_t type, const uint8_t *f, uint32_t n)
{
    if (g_ncap < CAP_MAX) {
        g_cap[g_ncap].type = type; g_cap[g_ncap].len = n;
        for (uint32_t i = 0; i < n && i < sizeof g_cap[0].buf; i++) g_cap[g_ncap].buf[i] = f[i];
        g_ncap++;
    }
}
/* the SCT driver's burst sender, stubbed — ctl_burst_tx calls this, never sct_send directly */
static int sct_send_burst_43(uint8_t type, const uint8_t *buf, uint32_t n, const char *tag)
{ (void)tag; sct_send(type, buf, n); g_ndrain++; k_ticks += g_tick_per_drain;
  return (g_nak_after && g_ndrain >= g_nak_after) ? 0 : 1; }

/* the driver, counted so key/un-key balance is provable */
static unsigned g_enter, g_key, g_unkey, g_leave;
static int g_order_bad;
static void drv_enter(const engine_ctx *c){ (void)c; g_enter++; }
/* the power each over was keyed at (engine_ctx.pl1: 1..4 = Low..Turbo, 0 = the voice Tx Power) */
static uint8_t g_key_pl[32]; static unsigned g_nkey_pl;
static uint8_t g_data_key_type;          /* mode_dmr's history TYPE column (set by ctlb_tx_over); the stub keys read it */
static uint8_t g_key_type[32];           /* the type each over carried, as the history would record it */
static void drv_key  (const engine_ctx *c){ if(!g_enter) g_order_bad=1; g_key++; g_tx_active=1;
                                            if (g_nkey_pl < 32u) { g_key_type[g_nkey_pl] = g_data_key_type; g_key_pl[g_nkey_pl++] = c->pl1; } }
static void drv_unkey(const engine_ctx *c){ (void)c; g_unkey++; g_tx_active=0; }
static void drv_leave(const engine_ctx *c){ (void)c; if(g_unkey!=g_key) g_order_bad=1; g_leave++; }
/* the post-over RX re-arm (dmr_over's leave-then-enter): counted, so every over is proven to hand back an armed radio */
static unsigned g_rxleave; static void dmr_drv_rx_leave(void){ if(g_unkey!=g_key || g_tx_active) g_order_bad=1; g_rxleave++; }   /* never while keyed */
/* the re-arm is dmr_drv_rearm (the arm tail), never a second full enter — and only after the RX leave.
 * The RX context the post-over re-arm must use: the radio's encryption config, never the data over's enc = 0. Same shape
 * as mode_dmr.inc.c's dmr_rx_ctx (the real one; check_rx_ctx gates that it reads g_enc_on). */
static uint8_t g_enc_on = 1;
static engine_ctx dmr_rx_ctx(uint32_t khz){ engine_ctx c = {0}; c.khz = khz; c.enc = (uint8_t)(g_enc_on ? 1u : 0u); return c; }
static int g_rearm_enc_first = -1, g_rearm_enc_last = -1;   /* enc of each over's pre-key and post-TX re-arm */
static unsigned g_rearm; static void dmr_drv_rearm(const engine_ctx *c){ if(g_tx_active) g_order_bad=1;
    if(g_rearm == 2u * g_rxleave) g_rearm_enc_first = c->enc; else g_rearm_enc_last = c->enc;
    if(g_rearm == 2u * g_rxleave) g_enter++;                  /* the over's pre-key arm (its enter)          */
    else if(g_rearm + 1u != 2u * g_rxleave) g_order_bad = 1;  /* the post-TX arm must follow the RX leave    */
    g_rearm++; }
/* the pre-key arm is dmr_drv_rearm too, so it counts as the over's enter (balanced by its RX leave) and as a re-arm; the
 * post-TX one follows the RX leave. Per over: enter 1 (pre-key), re-arm 2, RX leave 1.
 * ctlb_tx_message keys via DMR_DRIVER.data_key (the data call), not tx_key — both stub to the same drv_key here: what this
 * test proves (PA key/un-key balance, the train shape) is identical whichever keydown arm runs, and the arm's field content
 * is exercised by the firmware build's gates, not by this host stub. tx_key is kept in the vtable so the shape matches. */
static const struct { void (*enter)(const engine_ctx*); void (*tx_key)(const engine_ctx*);
                     void (*data_key)(const engine_ctx*);
                     void (*tx_unkey)(const engine_ctx*); void (*leave)(const engine_ctx*); }
    DMR_DRIVER = { drv_enter, drv_key, drv_key, drv_unkey, drv_leave };

/* the terminator builder, stubbed — ctl_burst_tx airs the stock data-call terminator (hw_burst_build/HW_OP_TERM) after the
 * last block so the SCT finishes modulating that block before un-key (without it a pairing peer receives nothing). The real
 * builder lives in tx_sched.inc.c, not in this host TU; here it returns a well-formed FP-0x02 terminator-with-LC of the
 * same shape (f[0]=0x43, f[1]=kind, f[2]=9, 9 LC bytes; 12 B) so the emission test can assert the trailing burst is aired. */
enum { HW_OP_TERM = 0x02 };
static int hw_burst_build(uint8_t kind, uint8_t *f)
{ f[0] = 0x43; f[1] = kind; f[2] = 0x09; for (int i = 0; i < 9; i++) f[3+i] = (uint8_t)(0xE0 + i); return 12; }

/* the ARQ's surface: the bus bracket, the call-active guard, our id */
static int g_bus; static unsigned g_locks, g_unlocks;
static void k_mutex_lock(int *m){ (void)m; g_locks++; }
static void k_mutex_unlock(int *m){ (void)m; g_unlocks++; }
static int  g_stub_call_active;
static int  radio_rx_call_active(void){ return g_stub_call_active; }
static int  g_stub_rx_open;         /* the RX FSM's open transaction (mode_dmr.inc.c radio_rx_trans_open) */
static int  radio_rx_trans_open(void){ return g_stub_rx_open; }
static uint32_t g_stub_rx_open_ms;  /* the open transaction's stamp (mode_dmr.inc.c radio_rx_trans_opened_ms) */
static uint32_t radio_rx_trans_opened_ms(void){ return g_stub_rx_open_ms; }
enum { MODE_OFF = 0, MODE_ANALOG, MODE_DMR };   /* sct.inc.c's personality */
static uint8_t g_mode = MODE_DMR;
static uint32_t g_dmr_id = 0x107A8Bu;
static uint16_t g_cd_0d_n;          /* the carrier-lost count (voice.inc.c): end of call */

static uint32_t mon_irq_save(void){ return 0u; }              /* stub: IRQ guard (mon.h) — the receive log and the preamble record are taken under it */
static void mon_irq_restore(uint32_t s){ (void)s; }
#include "ctl_burst.inc.c"
#define V2NB(len) CTLB_V2_BLOCKS(((len) + 7u) / 8u)   /* a message's blocks per airing (#146 v2) */
static uint16_t g_radio_rssi;   /* stub: ctlb_rx_route77 latches the per-message RSSI (mode_dmr.inc.c) */
static void rssi_trace_burst(void) { }   /* stub: the sampling trace lives in mode_dmr.inc.c */
static void tape_note_rxbad(void){}         /* stub: `sct tape rxbad`'s trigger (sct.inc.c) */
#include "ctl_burst_rx.inc.c"
/* the pairing-in-progress hook ctl_burst_tx reads (pair_wire.inc.c on the radio) */
static int g_host_pairing;
static int pair_low_power(void) { return g_host_pairing; }
static uint8_t g_host_rung_base;       /* pair_rung_base(): where the radio's pairing ladder stands */
static uint8_t pair_rung_base(void) { return g_host_rung_base; }
static unsigned g_host_heard_n; static uint8_t g_host_heard_pos;   /* pair_heard_at(): an ACKed pairing try's position */
static void pair_heard_at(uint8_t pos) { g_host_heard_n++; g_host_heard_pos = pos; g_host_rung_base = pos; }   /* the count moves, as pair_wire's */
static int g_host_ptt;                  /* panel.inc.c ptt_holds_background(): PTT held (under Busy Hold) */
static int ptt_holds_background(void) { return g_host_ptt; }
#include "ctl_burst_tx.inc.c"

static int fails;
#define CK(c, ...) do{ if(!(c)){ printf("  FAIL %s:%d ", __func__, __LINE__); \
                                 printf(__VA_ARGS__); printf("\n"); fails++; } }while(0)

static void reset(void)
{ memset(g_cap,0,sizeof g_cap); g_ncap=0; g_ndrain=0; g_nak_after=0; g_abort=0; g_wdt=0;
  g_enter=g_key=g_unkey=g_leave=0; g_rxleave=0; g_rearm=0; g_order_bad=0; g_tx_active=0; k_ticks=1000u; g_tick_per_drain=60u;
  g_ctlb_tx_msgs=g_ctlb_tx_bursts=g_ctlb_tx_naks=g_ctlb_tx_aborts=g_ctlb_tx_refused=0;
  g_ctlb_t_n=0; g_ctlb_t_key_ms=g_ctlb_t_unkey_ms=0;
  memset(&g_ctlb_arq,0,sizeof g_ctlb_arq); memset(&g_ctlb_resp_in,0,sizeof g_ctlb_resp_in);
  memset(&g_ctlb_resp_due,0,sizeof g_ctlb_resp_due); g_ctlb_resp_due_sap=0;
  g_ctlb_arq_sent=g_ctlb_arq_acked=g_ctlb_arq_resends=g_ctlb_arq_failed=0;
  g_ctlb_resp_tx=g_ctlb_resp_rx=g_ctlb_resp_notours=g_ctlb_resp_other=0;
  g_stub_call_active=0; g_stub_rx_open=0; g_ctlb_rxholding=0; g_ctlb_rxheld=g_ctlb_rxheld_expired=0; g_locks=g_unlocks=0; g_ctlb_due_tick=0; g_ctlb_arq_qr=g_ctlb_arq_qn=0; g_ctlb_arq_qfull=0;
  g_ctlb_resp_due_new=0; g_ctlb_resp_due_tk=0; g_ctlb_resp_expired=0; g_ctlb_resp_due_0d=0; g_cd_0d_n=0; g_ctlb_arq_held=0; g_ctlb_arq_excl=0; g_ctlb_resp_qn=0; g_ctlb_resp_lost=0;
  g_ctlb_route_tk=0; g_ctlb_route_t0=0; g_ctlb_burstheld=g_ctlb_burstheld_expired=0; g_ctlb_burstheld_run=g_ctlb_burstexp_run=0;
  g_ctlb_ackwin_tk=0; g_ctlb_ackheld=g_ctlb_ackheld_win=0;
  g_bulk_rx.cur=CTLB_BULK_CUR_NONE; }

/* the train, as the stock firmware shapes it: P preambles, then the header, then the blocks. TRAIN is the count of message
 * bursts — the value ctlb_tx_bursts returns in `sent`. AIRED adds the trailing terminator (the stock firmware queues one at
 * un-key): the number of bursts actually put on the air on a full send. sent stays TRAIN (the terminator is a drain burst,
 * not a message burst), so g_ncap/g_ctlb_t_n/g_ctlb_tx_bursts use AIRED while the return value uses TRAIN. */
#define TRAIN(nb) (CTLB_PREAMBLES + 1u + (nb))
#define AIRED(nb) (TRAIN(nb) + 1u)

/* the safety invariant, asserted after every scenario */
#define PA_SAFE() do{ CK(g_key == g_unkey, "★ PA: keyed %u, un-keyed %u — MUST BALANCE", g_key, g_unkey); \
                      CK(!g_tx_active, "★ PA: transmitter left ON"); \
                      CK(!g_order_bad, "★ PA: key/un-key out of order vs enter/leave"); \
                      CK(g_leave == 0u, "★ #215 a data over must NOT run the voice leave (hw_leave_dmr_tx twice: the SCT NAKs its terminator, +~300 ms deaf) — ran %u", g_leave); \
                      CK(g_rxleave == g_enter && g_rearm == 2u * g_rxleave, "★ every over (%u) arms by the tail before the key AND after the RX leave (%u RX leaves, %u re-arms)", g_enter, g_rxleave, g_rearm); }while(0)

/* 1. the happy path: 5 preambles, the header burst, then N block bursts, each correctly framed.
 * The stock G/I invariant: preamble bit6 == header bit7, for both a group and an individual message. The stock header and
 * preamble builders derive both from the same test with the same polarity; an inverted preamble shows on the air (a HackRF
 * decode finds it) and nowhere else. */
static void t_gi_invariant(void)
{
    uint8_t msg[20]; unsigned i; int grp;
    for (i = 0; i < 20; i++) msg[i] = (uint8_t)i;
    for (grp = 0; grp <= 1; grp++) {
        reset();
        CK(ctlb_tx_message(msg, 20, 9u, 0x105E6Fu, grp) == 1, "sent (group=%d)", grp);
        { uint8_t pre_g = (uint8_t)((g_cap[0].buf[5] & 0x40u) ? 1u : 0u);
          uint8_t hdr_g = (uint8_t)((g_cap[CTLB_PREAMBLES].buf[3] & 0x80u) ? 1u : 0u);
          CK(pre_g == hdr_g, "★ group=%d: preamble G/I %u must equal header G/I %u (stock invariant)", grp, pre_g, hdr_g);
          CK(pre_g == (uint8_t)grp, "★ group=%d: preamble says %s", grp, pre_g ? "GROUP" : "INDIVIDUAL"); }
    }
}

static void t_sequence(void)
{
    uint8_t msg[45]; unsigned i, nb = V2NB(45);
    const unsigned H = CTLB_PREAMBLES;           /* index of the header burst */
    for (i = 0; i < 45; i++) msg[i] = (uint8_t)(i + 1);
    reset();
    CK(ctlb_tx_message(msg, 45, 0x00AABBu, 0x00CCDDu, 0) == 1, "message sent");
    PA_SAFE();
    CK(g_key == 1 && g_rxleave == 1 && g_rearm == 2 && g_enter == 1, "keyed once, pre-key + post-TX both by the TAIL (enter %u, re-arm %u — #218: no full entry)", g_enter, g_rearm);
    CK(g_ncap == AIRED(nb), "bursts: %u, want %u (%u preambles + header + %u blocks + terminator)",
       g_ncap, AIRED(nb), CTLB_PREAMBLES, nb);

    /* the preambles: the stock bytes, the stock decrementing count */
    CK(CTLB_PREAMBLES == 5u, "stock's data call airs FIVE preambles (stock's data-call builder), not %u", CTLB_PREAMBLES);
    for (i = 0; i < CTLB_PREAMBLES; i++) {
        const uint8_t *b = g_cap[i].buf;
        uint32_t dst = 0, src = 0; uint8_t tf = 0, grp = 0xFF;
        CK(g_cap[i].type == 0x05u, "preamble %u SCT type 0x05", i);
        CK(b[0] == 0x43u && b[1] == CTLB_FP_CSBK && b[2] == CTLB_CSBK_LEN,
           "preamble %u framing: %02x %02x %02x", i, b[0], b[1], b[2]);
        CK(g_cap[i].len == 3u + CTLB_CSBK_LEN, "preamble %u burst length %u", i, g_cap[i].len);
        CK(b[3] == 0xBDu, "preamble %u opcode byte 0x%02x, want 0xBD (LB|CSBKO 0x3D)", i, b[3]);
        CK(b[4] == CTLB_FID_STANDARD, "preamble %u FID", i);
        CK(b[5] == 0x80u, "preamble %u flags 0x%02x: data-follows, bit6 CLEAR = INDIVIDUAL for group=0 (stock; #215)", i, b[5]);
        CK(b[6] == (CTLB_PREAMBLES - i) + nb, "preamble %u to-follow %u, want %u", i, b[6],
           (CTLB_PREAMBLES - i) + nb);
        CK(ctlb_preamble_parse(b + 3, &dst, &src, &tf, &grp) == 1, "preamble %u parses back", i);
        CK(dst == 0x00AABBu && src == 0x00CCDDu && grp == 0u, "preamble %u addresses round-trip", i);
    }
    /* the LAST preamble promises exactly the header and the blocks */
    CK(g_cap[CTLB_PREAMBLES - 1u].buf[6] == 1u + nb, "last preamble says header+blocks follow");

    /* the header burst */
    CK(g_cap[H].type == 0x05u, "SCT type 0x05, got 0x%02x", g_cap[H].type);
    CK(g_cap[H].buf[0] == 0x43u, "field 0x43");
    CK(g_cap[H].buf[1] == CTLB_FP_HEADER, "header FrameProperty 0x%02x", g_cap[H].buf[1]);
    CK(g_cap[H].buf[2] == CTLB_HDR_LEN, "header DataLength %u", g_cap[H].buf[2]);
    CK(g_cap[H].len == 3u + CTLB_HDR_LEN, "header burst length %u", g_cap[H].len);
    CK((g_cap[H].buf[3] & 0x0Fu) == CTLB_DPF_CONFIRMED, "DPF in the header body (confirmed 0x3)");
    CK((g_cap[H].buf[3] & CTLB_HDR_A) == CTLB_HDR_A, "A (response-requested) bit set for confirmed");
    CK((g_cap[H].buf[3 + 8] & 0x7Fu) == nb, "blocks-to-follow = %u (0x80|count)", nb);

    /* the timing record: one entry per burst (blocks + terminator), each the stub's 60 ms */
    CK(g_ctlb_t_n == AIRED(nb), "timing entries %u, want %u", g_ctlb_t_n, AIRED(nb));
    for (i = 0; i < g_ctlb_t_n; i++) CK(g_ctlb_t_ms[i] == 60u, "gap %u = %u ms", i, g_ctlb_t_ms[i]);

    /* the v2 rows (#146): exactly the first airing ctlb_v2_blocks makes for this sender and N(S) — the data rows in order
     * (8 bytes + their CRC-16), parity rows 0..2, then the SCT's CRC-32 block (DBSN 127); ctlbursthost proves the bytes */
    { uint8_t vb[CTLB_V2_BLOCKS(CTLB_V2_MAXK)][CTLB_BLK_LEN];
      const unsigned vn = ctlb_v2_blocks(vb, msg, 45, 0x00CCDDu, (uint8_t)((g_cap[H].buf[3 + 9] >> 4) & 7u), 0u);
      CK(vn == nb, "the airing is %u blocks, want %u", vn, nb);
      for (i = 0; i < nb; i++) {
        unsigned k = H + 1u + i;
        const uint8_t *b = g_cap[k].buf;
        CK(b[1] == CTLB_FP_RATE12, "block %u FrameProperty 0x%02x", i, b[1]);
        CK(b[2] == CTLB_BLK_LEN, "block %u DataLength %u", i, b[2]);
        CK(g_cap[k].len == 3u + CTLB_BLK_LEN, "block %u burst length %u", i, g_cap[k].len);
        CK(memcmp(b + 3, vb[i], CTLB_BLK_LEN) == 0, "block %u = the airing's row %u (DBSN<<1 0x%02x)", i, i, b[3]);
        CK(b[4] == 0u, "block %u CRC-9 slot zeroed = 0x%02x", i, b[4]);
      }
      for (i = 0; i < 6u; i++) CK(g_cap[H + 1u + i].buf[3] == (uint8_t)(i << 1), "data row %u at DBSN %u", i, i);
      CK((g_cap[H].buf[3 + 1] & 0xF0u) == CTLB_SAP_V2, "the header carries v2's SAP 10"); }
    /* The terminator is the last burst, after every block — the stock firmware ends a data call with one (FP 0x02) so the
     * SCT finishes modulating the last block before un-key. FP 0x02 is what the RX classifies CTLB_C_OTHER and ignores, so
     * it cannot disturb the already-complete message. */
    { unsigned t = H + 1u + nb;                       /* index just past the last block */
      CK(g_ncap == t + 1u, "one terminator follows the %u blocks (ncap %u)", nb, g_ncap);
      CK(g_cap[t].type == 0x05u, "terminator SCT type 0x05, got 0x%02x", g_cap[t].type);
      CK(g_cap[t].buf[0] == 0x43u && g_cap[t].buf[1] == CTLB_T_TERM,
         "terminator framing %02x %02x, want 43 02", g_cap[t].buf[0], g_cap[t].buf[1]);
      CK(g_cap[t].buf[2] == 0x09u, "terminator DataLength %u, want 9", g_cap[t].buf[2]); }

    CK(g_ctlb_tx_msgs == 1 && g_ctlb_tx_bursts == AIRED(nb), "counters");

    /* a group message sets preamble bit6 (G/I = 1 = group), as the stock firmware does */
    reset();
    CK(ctlb_tx_message(msg, 12, 0x000001u, 0x00CCDDu, 1) == 1, "group message sent");
    for (i = 0; i < CTLB_PREAMBLES; i++)
        CK(g_cap[i].buf[5] == 0xC0u, "group preamble %u flags 0x%02x, want 0xC0 (data-follows | GROUP)", i, g_cap[i].buf[5]);
    PA_SAFE();

    /* a train the stub feeds back-to-back is visible as such — the instrument must not flatter */
    reset(); g_tick_per_drain = 3u;
    CK(ctlb_tx_message(msg, 12, 1, 2, 0) == 1, "sent");
    for (i = 0; i < g_ctlb_t_n; i++) CK(g_ctlb_t_ms[i] == 3u, "unpaced gap %u recorded as %u", i, g_ctlb_t_ms[i]);
    PA_SAFE();
}

/* 2. refusals — nothing is aired, and the PA is never touched */
static void t_refusals(void)
{
    uint8_t msg[CTLB_MAX_MSG + 8];
    memset(msg, 0x5A, sizeof msg);

    reset();
    CK(ctlb_tx_message(msg, 0, 1, 2, 0) == 0, "zero-length refused");
    CK(g_ncap == 0 && g_key == 0, "★ nothing aired, PA never keyed");
    PA_SAFE();

    reset();
    CK(ctlb_tx_message(msg, CTLB_MAX_MSG + 1u, 1, 2, 0) == 0, "over-length refused");
    CK(g_ncap == 0 && g_key == 0, "★ nothing aired, PA never keyed");
    PA_SAFE();

    /* a call already up: never key over the top of it */
    reset(); g_tx_active = 1;
    CK(ctlb_tx_message(msg, 12, 1, 2, 0) == 0, "refused while a call is up");
    CK(g_ncap == 0 && g_key == 0 && g_enter == 0, "★ must not even enter");
    g_tx_active = 0;
    CK(g_ctlb_tx_refused == 1, "counted");

    /* a received call is up (the console's `ctl send` holds the bus but not ctlb_key_begin's bracket) */
    reset(); g_stub_call_active = 1;
    CK(ctlb_tx_message(msg, 12, 1, 2, 0) == 0, "★ #337 C9 a send keyed over a RECEIVED call");
    CK(g_ncap == 0 && g_key == 0 && g_enter == 0 && g_ctlb_tx_refused == 1, "★ #337 C9 ...must not even enter, and is counted");
    g_stub_call_active = 0;

    /* analog mode: a control over would drag the radio into DMR on the FM channel */
    reset(); g_mode = MODE_ANALOG;
    CK(ctlb_tx_message(msg, 12, 1, 2, 0) == 0, "★ #337 D16-1 a send keyed in ANALOG mode");
    CK(g_ncap == 0 && g_key == 0 && g_enter == 0 && g_ctlb_tx_refused == 1, "★ #337 D16-1 ...must not even enter, and is counted");
    /* the bracket refuses too (so a bracketed caller keeps its work due), in any mode but DMR */
    CK(ctlb_key_begin() == 0 && g_ctlb_bracket_mode_deferred == 1, "★ #337 D17-1 the key bracket opened in ANALOG mode");
    g_mode = MODE_OFF;
    CK(ctlb_tx_message(msg, 12, 1, 2, 0) == 0 && ctlb_key_begin() == 0, "★ #337 D17-4 a send / bracket in MODE_OFF");
    g_mode = MODE_DMR;
    CK(ctlb_key_begin() == 1, "the bracket opens in DMR"); ctlb_key_end();
    /* outside DMR the bracket refuses without the bus, and counts once per entry, not per tick */
    { unsigned l0, i; uint32_t d0;
      g_mode = MODE_ANALOG; l0 = g_locks; d0 = g_ctlb_bracket_mode_deferred;
      for (i = 0; i < 5u; i++) (void)ctlb_key_begin();
      CK(g_locks == l0 && g_ctlb_bracket_mode_deferred == d0 + 1u,
         "★ #337 C19-2 in ANALOG the bracket took the bus (%u) or counted per tick (+%u)", g_locks - l0, g_ctlb_bracket_mode_deferred - d0);
      g_mode = MODE_DMR; CK(ctlb_key_begin() == 1, "DMR again"); ctlb_key_end();
      g_mode = MODE_ANALOG; (void)ctlb_key_begin();
      CK(g_ctlb_bracket_mode_deferred == d0 + 2u, "★ #337 C19-2 a second FM entry is counted again");
      g_mode = MODE_DMR; }

    /* the boundary is inclusive — exactly MAX must be accepted */
    reset();
    CK(ctlb_tx_message(msg, CTLB_MAX_MSG, 1, 2, 0) == 1, "exactly MAX must be accepted");
    CK(g_ncap == AIRED(CTLB_V2_BLOCKS(CTLB_V2_MAXK)), "%u bursts for a full message", g_ncap);
    PA_SAFE();
}

/* 3. failure mid-send still un-keys */
static void t_nak_and_abort(void)
{
    uint8_t msg[45]; memset(msg, 0x11, sizeof msg);

    /* the first preamble is NAKed: nothing else may follow */
    reset(); g_nak_after = 1;
    CK(ctlb_tx_message(msg, 45, 1, 2, 0) == 0, "a NAKed preamble fails the message");
    CK(g_ncap == 1, "★ only the first preamble was aired, got %u bursts", g_ncap);
    CK(g_ctlb_tx_naks >= 1, "NAK counted");
    PA_SAFE();

    /* the header is NAKed: no blocks may follow */
    reset(); g_nak_after = CTLB_PREAMBLES + 1u;
    CK(ctlb_tx_message(msg, 45, 1, 2, 0) == 0, "a NAKed header fails the message");
    CK(g_ncap == CTLB_PREAMBLES + 1u, "★ preambles + header aired, no blocks, got %u bursts", g_ncap);
    PA_SAFE();

    /* a block NAK stops the train */
    reset(); g_nak_after = CTLB_PREAMBLES + 3u;   /* preambles, header, block0 ok; block1 NAK */
    CK(ctlb_tx_message(msg, 45, 1, 2, 0) == 0, "a NAKed block fails the message");
    CK(g_ncap == CTLB_PREAMBLES + 3u, "stopped at the NAK, got %u bursts", g_ncap);
    PA_SAFE();

    /* an operator abort stops the loop and still un-keys — before the first preamble */
    reset(); g_abort = 1;
    CK(ctlb_tx_message(msg, 45, 1, 2, 0) == 0, "abort fails the message");
    CK(g_ncap == 0, "★ abort stops before the first preamble, got %u", g_ncap);
    CK(g_ctlb_tx_aborts == 1, "abort counted");
    PA_SAFE();
}

/* a background over (g_ctlb_keying: ctl_xch / ARQ / adverts) is not stopped by console input and never reads it; the PA cap
 * still runs and a latch that rises during the over (power-off) still stops it. A console command's over keeps the
 * operator's stop (t_nak_and_abort above). */
static void t_background_stop(void)
{
    uint8_t msg[45]; memset(msg, 0x22, sizeof msg);
    reset(); g_abort = 1; g_abort_reads = 0; g_keydown_checks = 0; g_latch = 0;
    g_ctlb_keying = 1; g_ctlb_latch0 = 0;
    CK(ctlb_tx_message(msg, 45, 1, 2, 0) == 1, "★ a background over is NOT aborted by a console abort byte");
    CK(g_abort_reads == 0, "★★ a background over must never READ the console (it consumed %u bytes' worth)", g_abort_reads);
    CK(g_keydown_checks > 0, "★ the PA key-down cap is still enforced on a background over");
    CK(g_ctlb_tx_aborts == 0, "no abort counted");
    PA_SAFE();
    reset(); g_abort = 0; g_latch = 1; g_ctlb_keying = 1; g_ctlb_latch0 = 0;   /* power-off latched during the over */
    CK(ctlb_tx_message(msg, 45, 1, 2, 0) == 0, "★ a latch rising during the over (power-off) still stops it");
    CK(g_ctlb_tx_aborts == 1, "and is counted");
    PA_SAFE();
    reset(); g_abort = 0; g_latch = 1; g_ctlb_keying = 1; g_ctlb_latch0 = 1;   /* a stale operator abort */
    CK(ctlb_tx_message(msg, 45, 1, 2, 0) == 1, "★ a stale latch from an earlier command does not stop a background over");
    PA_SAFE();
    g_ctlb_keying = 0; g_latch = 0; g_ctlb_latch0 = 0;
}

/* 4. the burst-airing function has no PA authority at all */
static void t_bursts_cannot_key(void)
{
    uint8_t msg[24]; unsigned nb = V2NB(24); memset(msg, 0x77, sizeof msg);
    reset();
    int n = ctlb_tx_bursts(msg, 24, 1, 2, 0, 0, 0, 0u);
    CK(n == (int)TRAIN(nb), "preambles + header + %u blocks = %u, got %d", nb, TRAIN(nb), n);
    CK(g_key == 0 && g_unkey == 0 && g_enter == 0 && g_leave == 0,
       "★ ctlb_tx_bursts must NEVER touch the PA (key=%u unkey=%u enter=%u leave=%u)",
       g_key, g_unkey, g_enter, g_leave);
    CK(!g_tx_active, "★ and must not leave the transmitter on");
    reset();
    CK(ctlb_tx_bursts(msg, 0, 1, 2, 0, 0, 0, 0u) == -1, "refuses zero length");
    CK(ctlb_tx_bursts(msg, CTLB_MAX_MSG + 1u, 1, 2, 0, 0, 0, 0u) == -1, "refuses over length");
    CK(g_ncap == 0, "nothing aired on a refusal");
}

/* 5. the emission is bounded — no length can produce an unbounded burst train */
static void t_bounded(void)
{
    for (unsigned len = 1; len <= CTLB_MAX_MSG; len++) {
        uint8_t msg[CTLB_MAX_MSG]; memset(msg, (uint8_t)len, sizeof msg);
        reset();
        (void)ctlb_tx_message(msg, len, 1, 2, 0);
        CK(g_ncap <= AIRED(CTLB_V2_BLOCKS(CTLB_V2_MAXK)),
           "★ len %u aired %u bursts — the ceiling is %u", len, g_ncap, AIRED(CTLB_V2_BLOCKS(CTLB_V2_MAXK)));
        CK(g_ncap == AIRED(V2NB(len)), "len %u: %u bursts", len, g_ncap);
        CK(g_ncap <= CTLB_TRAIN_MAX, "the timing record can hold every burst of the train");
        PA_SAFE();
    }
}

/* Which channel does a control burst go out on? Three answers, and the order matters because getting it wrong is silent: a
 * joiner airing its pairing REPLY on its own FH schedule channel while the initiator listens on the rendezvous leaves the
 * initiator deaf (rx=0), and the pair only ever half-completes. */
static void t_channel_precedence(void)
{
    g_stub_parked = 0u; g_stub_net_khz = 0u;
    CK(net_active_khz(440000u) == 440000u, "no FH, no pairing -> the configured channel");

    g_stub_net_khz = 440075u;
    CK(net_active_khz(440000u) == 440075u, "FH armed -> the schedule channel, not the configured one");

    g_stub_parked = 1u;
    CK(net_active_khz(440000u) == g_stub_rv_khz,
       "PAIRING OUTRANKS THE FH SCHEDULE — pairing cannot use the hop sequence at all, because the "
       "sequence comes from the seed pairing establishes (got %u)", net_active_khz(440000u));

    g_stub_parked = 0u; g_stub_net_khz = 0u;   /* leave the harness as we found it */
}


/* the stock confirmed-data ARQ: the Response train, and the sender's 5-attempt / 7.5 s loop */
static void t_arq(void)
{
    uint8_t msg[20]; unsigned i, base;
    for (i = 0; i < 20; i++) msg[i] = (uint8_t)(0xC0 + i);
    const uint32_t PEER = 0x105E6Fu;

    /* 1. an owed ACK is aired: 5 individual preambles, the Response header, the drain terminator */
    reset();
    g_ctlb_resp_due.pend = 1; g_ctlb_resp_due.dst = PEER; g_ctlb_resp_due.src = g_dmr_id;
    g_ctlb_resp_due.cls = CTLB_RESP_ACK_CLS; g_ctlb_resp_due.typ = CTLB_RESP_ACK_TYP; g_ctlb_resp_due_sap = 4;
    g_ctlb_resp_due.ns = 5;
    ctlb_arq_service();
    CK(g_ctlb_resp_due.pend && g_ncap == 0, "★ not while the sender's call is still up (no 0x0d yet)");
    k_ticks += 500u; ctlb_arq_service();
    CK(g_ctlb_resp_due.pend && g_ncap == 0, "★ still waiting: time alone does not end a call");
    g_cd_0d_n++;                         /* the sender's carrier drops: end of call */
    ctlb_arq_service();
    CK(!g_ctlb_resp_due.pend && g_ctlb_resp_tx == 1, "★ the ACK went out once, at end of call");
    CK(g_data_key_type == 0xFFu, "★ #464 the data-key history records an ACK as type 0xFF (got %02x)", g_data_key_type);
    CK(g_ctlb_due2key_last == 500u, "owed->key measured: %u", g_ctlb_due2key_last);
    CK(g_ncap == CTLB_PREAMBLES + 2u, "5 preambles + Response + terminator = %u aired", g_ncap);
    for (i = 0; i < CTLB_PREAMBLES; i++)
        CK(g_cap[i].buf[1] == CTLB_FP_CSBK && !(g_cap[i].buf[3+2] & 0x40u), "preamble %u individual (bit6 CLEAR — #215)", i);
    { const uint8_t *h = &g_cap[CTLB_PREAMBLES].buf[3];
      CK(g_cap[CTLB_PREAMBLES].buf[1] == CTLB_FP_HEADER && h[0] == 0x01 && h[9] == (0x08 | 5), "★ Response header, ACK, echoing N(S) 5: %02x", h[9]);
      CK(h[2] == 0x10 && h[3] == 0x5E && h[4] == 0x6F, "addressed to the sender"); }
    CK(g_locks == 1 && g_unlocks == 1, "keyed under ONE bus bracket");
    PA_SAFE();

    /* 1b. an owed ACK whose end of call never comes expires with the sender's ARQ budget (37.5 s) — never keyed minutes
     * later, where its 3-bit N(S) could credit a different message */
    reset();
    g_ctlb_resp_due.pend = 1; g_ctlb_resp_due.dst = PEER; g_ctlb_resp_due.src = g_dmr_id; g_ctlb_resp_due.ns = 5;
    ctlb_arq_service();
    k_ticks += CTLB_RESP_MAX_MS - 100u; ctlb_arq_service();
    CK(g_ctlb_resp_due.pend && g_ctlb_resp_expired == 0, "C6 control: inside the budget the ACK is still owed");
    k_ticks += 200u; ctlb_arq_service();
    CK(!g_ctlb_resp_due.pend && g_ctlb_resp_expired == 1 && g_ncap == 0, "★ #337 C6 an owed ACK never expires (expired=%u)",
       (unsigned)g_ctlb_resp_expired);
    g_cd_0d_n++; ctlb_arq_service();
    CK(g_ncap == 0 && g_ctlb_resp_tx == 0, "★ #337 C6 an expired ACK was keyed at the next end of call");
    /* 1b2. the budget runs from the message's arrival: an ACK owed by a message that arrived MAX-50 ms ago (the service
     * blocked behind a console command meanwhile) expires 100 ms later, not a whole budget later */
    reset();
    k_ticks += 100000u;
    g_ctlb_resp_due.pend = 1; g_ctlb_resp_due.dst = PEER; g_ctlb_resp_due.src = g_dmr_id; g_ctlb_resp_due.ns = 3;
    g_ctlb_resp_due_tk = k_ticks - (CTLB_RESP_MAX_MS - 50u); g_ctlb_resp_due_new = 1;
    ctlb_arq_service();
    CK(g_ctlb_resp_due.pend && g_ctlb_resp_expired == 0, "C2-4 control: inside the budget (from arrival) the ACK is owed");
    k_ticks += 100u; ctlb_arq_service();
    CK(!g_ctlb_resp_due.pend && g_ctlb_resp_expired == 1,
       "★ #337 C2-4 the expiry is timed from the first SERVICE pass, not the ARRIVAL (expired=%u)", (unsigned)g_ctlb_resp_expired);
    /* 1c. a newer owed ACK replaces the one being timed: its own end of call is waited for, not the old one's */
    reset();
    g_ctlb_resp_due.pend = 1; g_ctlb_resp_due.dst = PEER; g_ctlb_resp_due.src = g_dmr_id; g_ctlb_resp_due.ns = 1;
    ctlb_arq_service();                                  /* timing ACK #1: baseline 0d = 0 */
    g_cd_0d_n = 1;                                       /* message #1's sender ends its call ... */
    g_ctlb_rx_msg_0d = 1;                                /* ... and message #2 arrives after that 0x0d */
    g_ctlb_resp_cand.pend = 1; g_ctlb_resp_cand.dst = PEER; g_ctlb_resp_cand.src = g_dmr_id; g_ctlb_resp_cand.ns = 2;
    ctlb_resp_decide(1);                                 /* #2's ACK overwrites #1's */
    ctlb_arq_service();
    CK(g_ctlb_resp_due.pend && g_ncap == 0, "★ #337 C6 the NEW ACK was keyed on the OLD message's end of call (inside its "
       "sender's call — the #213 race)");
    g_cd_0d_n = 2; ctlb_arq_service();
    CK(!g_ctlb_resp_due.pend && g_ctlb_resp_tx == 1, "C6 the new ACK goes out at ITS end of call");
    PA_SAFE();

    /* 2. an ACK owed to someone else's message (not addressed to us): dropped, never keyed */
    reset();
    g_ctlb_resp_due.pend = 1; g_ctlb_resp_due.dst = PEER; g_ctlb_resp_due.src = 0x000001u;
    ctlb_arq_service();
    CK(!g_ctlb_resp_due.pend && g_ncap == 0 && g_ctlb_resp_notours == 1, "★ not ours: no key");

    /* 3. individual send, ACKed: first attempt now, then an ACK from the peer ends it */
    reset();
    CK(ctlb_send_arq(msg, 20, PEER) == 1, "first attempt aired");
    CK(g_ctlb_arq.active && g_ctlb_arq.left == CTLB_ARQ_ATTEMPTS, "armed with stock's budget of 5");
    CK(g_cap[CTLB_PREAMBLES].buf[3] == (CTLB_HDR_A | CTLB_DPF_CONFIRMED), "★ header is INDIVIDUAL (G/I=0), A set");
    CK(g_cap[CTLB_PREAMBLES].buf[3+9] == (uint8_t)((g_ctlb_arq.ns << 4) | CTLB_HDR_FSN_LAST),
       "★ header byte9 = N(S)<<4 | FSN 8 (stock's header builder): %02x", g_cap[CTLB_PREAMBLES].buf[3+9]);
    base = g_ncap;
    /* an ACK echoing a different N(S) (a late ACK for an earlier message) must not complete this one */
    g_ctlb_resp_in.pend = 1; g_ctlb_resp_in.dst = g_dmr_id; g_ctlb_resp_in.src = PEER; g_ctlb_resp_in.cls = 0;
    g_ctlb_resp_in.ns = (uint8_t)((g_ctlb_arq.ns + 1u) & 7u);
    ctlb_arq_service();
    CK(g_ctlb_arq.active && g_ctlb_arq_acked == 0 && g_ctlb_resp_other == 1, "★ wrong-N(S) ACK refused");
    g_ctlb_resp_in.pend = 1; g_ctlb_resp_in.ns = g_ctlb_arq.ns;
    ctlb_arq_service();
    CK(!g_ctlb_arq.active && g_ctlb_arq_acked == 1 && g_ncap == base, "★ the matching ACK ends it, nothing more aired");
    k_ticks += 100000u; ctlb_arq_service();
    CK(g_ctlb_arq_resends == 0, "no resend after an ACK");
    PA_SAFE();

    /* a first key that failed is still under ARQ: accepted (1), counted, and resent at 7.5 s */
    reset(); g_tx_active = 1;
    { uint32_t ff0 = g_ctlb_arq_first_fail;
      CK(ctlb_send_arq(msg, 20, PEER) == 1 && g_ctlb_arq.active, "★ #337 C7-3 a failed first key refused the message");
      CK(g_ctlb_arq_first_fail == ff0 + 1u, "★ #337 C7-3 the failed first key was not counted"); }
    g_tx_active = 0;
    base = g_ncap;
    k_ticks += CTLB_ARQ_RETRY_MS; ctlb_arq_service();
    CK(g_ctlb_arq_resends == 1 && g_ncap > base, "★ #337 C7-3 the message whose first key failed was not resent");
    ctlb_arq_abort(); PA_SAFE();

    /* 4. no ACK: resend the message every 7.5 s — the same header (identity), FRESH parity rows (#146); give up after 5 */
    reset();
    (void)ctlb_send_arq(msg, 20, PEER);
    base = g_ncap;
    k_ticks += CTLB_ARQ_RETRY_MS - 1u; ctlb_arq_service();
    CK(g_ctlb_arq_resends == 0, "not before 7.5 s");
    k_ticks += 1u; ctlb_arq_service();
    CK(g_ctlb_arq_resends == 1 && g_ncap == 2u * base, "★ resent at 7.5 s");
    CK(memcmp(&g_cap[CTLB_PREAMBLES].buf[3], &g_cap[base+CTLB_PREAMBLES].buf[3], CTLB_HDR_LEN) == 0,
       "★ the resend's header is the first airing's: the same N(S) and k — one identity, its rows add up");
    CK(g_cap[CTLB_PREAMBLES+1].buf[3] == 0u && g_cap[base+CTLB_PREAMBLES+1].buf[3] == (uint8_t)((3u + CTLB_V2_PAR) << 1),
       "★ #146 the resend opens with FRESH parity row %u (DBSN<<1 0x%02x), not the data again",
       3u + CTLB_V2_PAR, g_cap[base+CTLB_PREAMBLES+1].buf[3]);
    for (i = 0; i < 10; i++) { k_ticks += CTLB_ARQ_RETRY_MS; ctlb_arq_service(); }
    CK(g_ctlb_arq_resends == CTLB_ARQ_ATTEMPTS - 1u, "★ 1 + %u resends = 5 attempts", g_ctlb_arq_resends);
    CK(g_ctlb_arq_failed == 1 && !g_ctlb_arq.active, "★ then gives up");
    PA_SAFE();

    /* 5. a busy radio (call being received) defers the resend — it does not spend an attempt */
    reset();
    (void)ctlb_send_arq(msg, 20, PEER);
    g_stub_call_active = 1; k_ticks += CTLB_ARQ_RETRY_MS; ctlb_arq_service();
    CK(g_ctlb_arq_resends == 0 && g_ctlb_arq.left == CTLB_ARQ_ATTEMPTS, "★ deferred, attempt not spent");
    CK(g_locks == g_unlocks, "bus released after the refusal");
    g_stub_call_active = 0; ctlb_arq_service();
    CK(g_ctlb_arq_resends == 1, "resends once the radio is free");

    /* 6. a Response from the wrong peer, or a NACK, ends nothing (stock: resend is timer-driven) */
    reset();
    (void)ctlb_send_arq(msg, 20, PEER);
    g_ctlb_resp_in.pend = 1; g_ctlb_resp_in.dst = g_dmr_id; g_ctlb_resp_in.src = 0x000777u; g_ctlb_resp_in.cls = 0;
    ctlb_arq_service();
    g_ctlb_resp_in.pend = 1; g_ctlb_resp_in.dst = g_dmr_id; g_ctlb_resp_in.src = PEER; g_ctlb_resp_in.cls = 1;
    ctlb_arq_service();
    CK(g_ctlb_arq.active && g_ctlb_resp_other == 2, "★ wrong peer / NACK leave it pending");

    /* 7. one under ARQ at a time, in order (a handover: advert then chunks); a full queue refuses */
    {   uint8_t a[20], b[20], c[20], d[20];
        for (i = 0; i < 20; i++) { a[i] = 0xA0; b[i] = 0xB0; c[i] = 0xC0; d[i] = 0xD0; }
        reset();
        CK(ctlb_send_arq(a, 20, PEER) == 1 && g_ctlb_arq_sent == 1, "A airs now");
        CK(ctlb_send_arq(b, 20, PEER) == 1 && ctlb_send_arq(c, 20, PEER) == 1, "B, C queue");
        CK(g_ctlb_arq_sent == 1 && g_ctlb_arq_qn == 2, "★ nothing else aired while A is under ARQ");
        CK(ctlb_send_arq(d, 20, PEER) == 0 && g_ctlb_arq_qfull == 1, "★ a full queue REFUSES, never overwrites");
        g_ctlb_resp_in.pend = 1; g_ctlb_resp_in.dst = g_dmr_id; g_ctlb_resp_in.src = PEER; g_ctlb_resp_in.cls = 0;
        g_ctlb_resp_in.ns = g_ctlb_arq.ns;
        ctlb_arq_service();                                  /* A ACKed -> B goes out */
        CK(g_ctlb_arq.ns != 0xFF && g_ctlb_arq.msg[0] == 0xB0, "B loaded");
        {   uint8_t bns = g_ctlb_arq.ns;                     /* A's late duplicate ACK must not complete B */
            g_ctlb_resp_in.pend = 1; g_ctlb_resp_in.ns = (uint8_t)((bns + 7u) & 7u);
            ctlb_arq_service();
            CK(g_ctlb_arq.active && g_ctlb_arq.msg[0] == 0xB0 && g_ctlb_arq_acked == 1, "★ A's late ACK does not complete B"); }
        CK(g_ctlb_arq_acked == 1 && g_ctlb_arq_sent == 2 && g_ctlb_arq.msg[0] == 0xB0, "★ B next, after A's ACK");
        /* B never ACKed: the pass that gives up must not also air C — the owner (a pairing handover's pair_service) gets one
         * pass to abort the queue first; C airs on the next pass */
        for (i = 0; i < 12 && !g_ctlb_arq_failed; i++) { k_ticks += CTLB_ARQ_RETRY_MS; ctlb_arq_service(); }
        CK(g_ctlb_arq_failed == 1 && g_ctlb_arq_sent == 2 && !g_ctlb_arq.active && g_ctlb_arq_qn == 1,
           "★ #337 C5-1 the give-up pass does not air the next queued message (sent=%u qn=%u)", g_ctlb_arq_sent, g_ctlb_arq_qn);
        ctlb_arq_service();
        CK(g_ctlb_arq_failed == 1 && g_ctlb_arq_sent == 3 && g_ctlb_arq.msg[0] == 0xC0, "★ C next, after B gave up");
        CK(g_ctlb_arq_qn == 0, "queue drained");
        PA_SAFE();
    }
    /* 9. two Responses drained in one pump pass (the ACK, then another peer's Response): both are taken, in order — the ACK
     * is not overwritten by the later arrival */
    {   uint8_t a[20]; ctlb_resp_evt ack, other;
        for (i = 0; i < 20; i++) a[i] = 0xA2;
        reset();
        CK(ctlb_send_arq(a, 20, PEER) == 1 && g_ctlb_arq.active, "A under ARQ");
        memset(&ack, 0, sizeof ack); ack.pend = 1; ack.dst = g_dmr_id; ack.src = PEER; ack.cls = 0; ack.ns = g_ctlb_arq.ns;
        other = ack; other.src = 0x000777u;
        ctlb_resp_arrive(&ack); ctlb_resp_arrive(&other);
        ctlb_arq_service();
        CK(g_ctlb_arq_acked == 1 && !g_ctlb_arq.active && g_ctlb_resp_other == 1 && !g_ctlb_resp_in.pend && !g_ctlb_resp_qn,
           "★ #337 C6-5 a second Response in the same pass overwrote the ACK (acked=%u other=%u)", g_ctlb_arq_acked, g_ctlb_resp_other);
        for (i = 0; i < CTLB_RESP_Q + 2u; i++) ctlb_resp_arrive(&other);
        CK(g_ctlb_resp_lost == 1, "★ #337 C6-5 a full Response queue is not counted (lost=%u)", g_ctlb_resp_lost);
        ctlb_arq_service(); PA_SAFE();
    }
    /* 8. the same give-up while the ARQ is a handover's (excl): the queue is held, on every later pass, until the owner
     * aborts — pair_service may not read the verdict for many passes (mid-call), and the ARQ runs first */
    {   uint8_t a[20], b[20];
        for (i = 0; i < 20; i++) { a[i] = 0xA1; b[i] = 0xB1; }
        reset(); g_ctlb_arq_excl = 1;
        CK(ctlb_send_arq_upto(a, 20, PEER, CTLB_UPTO_POLICY) == 1 && ctlb_send_arq_upto(b, 20, PEER, CTLB_UPTO_POLICY) == 1,
           "handover advert + chunk queued");
        for (i = 0; i < 12 && !g_ctlb_arq_failed; i++) { k_ticks += CTLB_ARQ_RETRY_MS; ctlb_arq_service(); }
        CK(g_ctlb_arq_failed == 1 && g_ctlb_arq_qn == 1, "the advert gave up, the chunk still queued");
        for (i = 0; i < 5; i++) { k_ticks += 1000u; ctlb_arq_service(); }
        CK(g_ctlb_arq_sent == 1 && g_ctlb_arq_qn == 1 && !g_ctlb_arq.active,
           "★ #337 C6-4 the handover's queued chunk aired after its advert gave up (sent=%u qn=%u)", g_ctlb_arq_sent, g_ctlb_arq_qn);
        ctlb_arq_abort(); g_ctlb_arq_excl = 0;
        CK(!g_ctlb_arq_held && !g_ctlb_arq_qn, "the owner's abort releases the hold");
        CK(ctlb_send_arq(a, 20, PEER) == 1 && g_ctlb_arq_sent == 2, "★ #337 C6-4 the ARQ is usable again after the abort");
        PA_SAFE();
    }
}

/* Data-burst power policy: AUTO = Low first, one level up per retry; FIXED = that level, no ramp; an explicit level
 * (pairing, a Radio Check reply) bypasses the policy; nothing may fall back to pl1 = 0 (the operator's voice Tx Power). */
static void t_power(void)
{
    uint8_t msg[20]; unsigned i;
    const uint32_t PEER = 0x00ABCDEFu;
    for (i = 0; i < 20; i++) msg[i] = (uint8_t)(i * 7u + 1u);
    /* AUTO: a plain one-shot message (a broadcast: nothing can climb, nobody to mirror) goes at Low */
    reset(); g_ctlb_pwr = CTLB_PWR_AUTO; g_nkey_pl = 0;
    CK(ctlb_tx_message(msg, 20, 9u, 0x105E6Fu, 1) == 1 && g_nkey_pl == 1 && g_key_pl[0] == 1u + PWR_LOW,
       "★ #243 AUTO: a one-shot broadcast keys at LOW, not Very Low (pl1=%u)", g_key_pl[0]);
    CK(g_key_type[0] == msg[0], "★ #464 the data-key history records the message's control type, msg[0] (%02x, got %02x)",
       msg[0], g_key_type[0]);
    /* AUTO: try number `step` climbs one level per step and stops at Turbo. The engine (ctl_xch, XCH_PWR_POLICY) keys try n
     * through ctlb_tx_message_pl1(ctlb_level_for(n) + 1) — xchhost proves the ramp end to end; this pins the policy
     * function and the pl1 it keys at. */
    for (i = 0; i < 6u; i++) { reset(); g_nkey_pl = 0;
        (void)ctlb_tx_message_pl1(msg, 20, 9u, 1u, 1, (uint8_t)(ctlb_level_for((uint8_t)i) + 1u));
        CK(g_key_pl[0] == (uint8_t)(1u + (i > PWR_TURBO ? PWR_TURBO : i)), "★ #243 AUTO step %u -> level %u (Very Low first)", i, g_key_pl[0]); }
    /* AUTO: ARQ — first attempt Very Low, each resend one level up, capped at Turbo */
    reset(); g_nkey_pl = 0;
    (void)ctlb_send_arq(msg, 20, PEER);
    for (i = 0; i < 10; i++) { k_ticks += CTLB_ARQ_RETRY_MS; ctlb_arq_service(); }
    CK(g_nkey_pl == CTLB_ARQ_ATTEMPTS && g_key_pl[0] == 1u && g_key_pl[1] == 2u && g_key_pl[2] == 3u
       && g_key_pl[3] == 4u && g_key_pl[4] == 5u,
       "★ #243 ARQ ramps Very Low,Low,Mid,High,Turbo (%u keys: %u %u %u %u %u)", g_nkey_pl,
       g_key_pl[0], g_key_pl[1], g_key_pl[2], g_key_pl[3], g_key_pl[4]);
    /* FIXED: every data burst at that level, no ramp */
    reset(); g_ctlb_pwr = 1u + PWR_HIGH; g_nkey_pl = 0;   /* FIXED High (g_ctlb_pwr = level + 1) */
    (void)ctlb_tx_message(msg, 20, 9u, 1u, 1);
    (void)ctlb_tx_message_pl1(msg, 20, 9u, 1u, 1, (uint8_t)(ctlb_level_for(0u) + 1u));
    (void)ctlb_tx_message_pl1(msg, 20, 9u, 1u, 1, (uint8_t)(ctlb_level_for(3u) + 1u));
    CK(g_nkey_pl == 3 && g_key_pl[0] == 1u + PWR_HIGH && g_key_pl[1] == 1u + PWR_HIGH && g_key_pl[2] == 1u + PWR_HIGH,
       "★ FIXED High holds every step, one-shots included");
    /* EXPLICIT (a pairing rung) bypasses a FIXED policy */
    reset(); g_nkey_pl = 0;
    (void)ctlb_tx_message_pl1(msg, 20, 9u, 1u, 1, pair_pl1(0));
    CK(g_key_pl[0] == pair_pl1(0), "★ an EXPLICIT pairing rung ignores `ctl pwr` (got %02x)", g_key_pl[0]);
    g_ctlb_pwr = CTLB_PWR_AUTO;
    /* The ARQ ACK climbs per repeat. Its stock data header has no room for a level, so the receiver answers the first copy
     * of a message at Very Low and each further copy — a resend: the sender did not hear the last ACK — one level higher,
     * to Turbo. A new message starts again at Very Low. */
    { uint8_t l0 = ctlb_ack_level(PEER, 3u), l1 = ctlb_ack_level(PEER, 3u), l2 = ctlb_ack_level(PEER, 3u);
      uint8_t l3, l4, l5, lnew, lother;
      l3 = ctlb_ack_level(PEER, 3u); l4 = ctlb_ack_level(PEER, 3u); l5 = ctlb_ack_level(PEER, 3u);
      lnew = ctlb_ack_level(PEER, 4u); lother = ctlb_ack_level(PEER + 1u, 4u);
      CK(l0 == PWR_VLOW && l1 == PWR_LOW && l2 == PWR_MID && l3 == PWR_HIGH && l4 == PWR_TURBO && l5 == PWR_TURBO,
         "★ #243 ACKs for one message climb VLow..Turbo and stop (%u %u %u %u %u %u)", l0, l1, l2, l3, l4, l5);
      CK(lnew == PWR_VLOW && lother == PWR_VLOW, "★ #243 a NEW message (or another peer) starts again at Very Low");
      g_ctlb_pwr = 1u + PWR_MID;
      CK(ctlb_ack_level(PEER, 4u) == PWR_MID, "★ a FIXED `ctl pwr` holds the ACK too");
      g_ctlb_pwr = CTLB_PWR_AUTO; }
    /* During a pairing nothing climbs past Low (the radios are side by side). A message sent with the pairing ceiling ramps
     * Very Low, Low and holds; the ACKs a pairing radio sends hold at Low too. Measured without this: a plan handover
     * climbed to Turbo over 8 resends and the peer refused 7 garbled copies. */
    reset(); g_nkey_pl = 0;
    (void)ctlb_send_arq_upto(msg, 20, PEER, PWR_LOW);
    for (i = 0; i < 10; i++) { k_ticks += CTLB_ARQ_RETRY_MS; ctlb_arq_service(); }
    CK(g_nkey_pl == CTLB_ARQ_ATTEMPTS && g_key_pl[0] == 1u + PWR_VLOW && g_key_pl[1] == 1u + PWR_LOW
       && g_key_pl[2] == 1u + PWR_LOW && g_key_pl[3] == 1u + PWR_LOW && g_key_pl[4] == 1u + PWR_LOW,
       "★ #305 a pairing-capped ARQ message keys Very Low then holds Low (%u %u %u %u %u)",
       g_key_pl[0], g_key_pl[1], g_key_pl[2], g_key_pl[3], g_key_pl[4]);
    /* The pairing ladder. With the stock receive word restored after every unkey the peer receiver has its full
     * sensitivity, and Very Low/Low overload it side by side: the handover (CTLB_UPTO_PAIR) and the ACKs a pairing radio
     * sends ride the ladder — fractions of Very Low, cycling — never a user level. */
    reset(); g_nkey_pl = 0;
    (void)ctlb_send_arq_upto(msg, 20, PEER, CTLB_UPTO_PAIR);
    for (i = 0; i < 10; i++) { k_ticks += CTLB_ARQ_RETRY_MS; ctlb_arq_service(); }
    { int ok = g_nkey_pl == CTLB_ARQ_ATTEMPTS; unsigned k;
      for (k = 0; ok && k < CTLB_ARQ_ATTEMPTS; k++) ok = g_key_pl[k] == pair_try_pl1(0u, (uint16_t)k)
                                                         && pl1_pair_e8(g_key_pl[k]) == pair_rung_8ths((uint16_t)k)   /* the base ladder's rungs */
                                                         && (k == 0 || pl1_pair_sweep(g_key_pl[k]) > pl1_pair_sweep(g_key_pl[k - 1u]));   /* a window per try */
      CK(ok, "★ #305 a pairing ARQ message keys every try on the ladder (%02x %02x %02x %02x %02x)",
         g_key_pl[0], g_key_pl[1], g_key_pl[2], g_key_pl[3], g_key_pl[4]); }
    CK(g_key_pl[0] == PL1_PAIR(6u) && (g_key_pl[0] & PL1_PAIR_F), "★ #305 the first pairing try is 6/8 of Very Low (%02x)", g_key_pl[0]);
    g_host_pairing = 1;
    { uint8_t a0 = ctlb_ack_pl1(PEER, 6u), a1 = ctlb_ack_pl1(PEER, 6u), a2 = ctlb_ack_pl1(PEER, 6u),
              a3 = ctlb_ack_pl1(PEER, 6u), a4 = ctlb_ack_pl1(PEER, 6u);
      CK(a0 == pair_try_pl1(0, 0) && a1 == pair_try_pl1(0, 1) && a2 == pair_try_pl1(0, 2) && a3 == pair_try_pl1(0, 3)
         && a4 == pair_try_pl1(0, 4) && pl1_pair_sweep(a1) > pl1_pair_sweep(a0) && pl1_pair_sweep(a4) > pl1_pair_sweep(a3)
         && pl1_pair_e8(a3) == 8u,
         "★ #305 while pairing, repeat ACKs ride the ladder, never a level (%02x %02x %02x %02x %02x)", a0, a1, a2, a3, a4); }
    /* an ACK and a handover send continue the radio's ladder: from the window its exchange was heard in (base 8 = sweep 2),
     * not from window 0 — the ACKs a far joiner sends must not start back under the level that reached it. */
    g_host_rung_base = 8u;
    { uint8_t a0 = ctlb_ack_pl1(PEER, 9u);
      CK(a0 == pair_pl1(8u) && pl1_pair_sweep(a0) == 2u, "★ #464 the first ACK continues the radio's ladder (sweep %u, %02x)",
         pl1_pair_sweep(a0), a0); }
    reset(); g_nkey_pl = 0;
    (void)ctlb_send_arq_upto(msg, 20, PEER, CTLB_UPTO_PAIR);
    for (i = 0; i < 10; i++) { k_ticks += CTLB_ARQ_RETRY_MS; ctlb_arq_service(); }
    CK(g_nkey_pl >= 1u && g_key_pl[0] == pair_pl1(8u), "★ #464 a pairing handover's first try continues the ladder (%02x)", g_key_pl[0]);
    g_host_rung_base = 0u;
    /* #165: a pairing message's ACK names the rung that reached the peer — the latest try's. It is held, so the next message
     * (the plan's next chunk) starts there instead of back at the bottom of the ladder (HW 2026-12-10 s_f165c: the weaker
     * sender's advert was ACKed at its 8/8 try after a lost 5/8 one in 15 of 18 re-keys; the chunk, held, 12/12 first time). */
    g_host_rung_base = 2u; g_host_heard_n = 0u;
    reset(); g_nkey_pl = 0;
    (void)ctlb_send_arq_upto(msg, 20, PEER, CTLB_UPTO_PAIR);           /* try 0: position 2 (5/8) */
    k_ticks += CTLB_ARQ_RETRY_MS; ctlb_arq_service();                   /* try 1: position 7 (8/8) */
    g_ctlb_resp_in.pend = 1; g_ctlb_resp_in.dst = g_dmr_id; g_ctlb_resp_in.src = PEER; g_ctlb_resp_in.cls = CTLB_RESP_ACK_CLS;
    g_ctlb_resp_in.ns = g_ctlb_arq.ns; ctlb_arq_service();
    CK(g_nkey_pl == 2u && g_key_pl[0] == pair_try_pl1(2u, 0) && g_key_pl[1] == pair_try_pl1(2u, 1) && pl1_pair_e8(g_key_pl[0]) == 5u
       && pl1_pair_e8(g_key_pl[1]) == 8u && g_ctlb_arq_acked == 1u && !g_ctlb_arq.active,
       "the case: tried at 5/8 then 8/8, ACKed after the second (keys %u: %02x %02x, acked %u)", g_nkey_pl, g_key_pl[0], g_key_pl[1],
       g_ctlb_arq_acked);
    CK(g_host_heard_n == 1u && g_host_heard_pos == (uint8_t)pair_try_pos(2u, 1u),
       "★ #165 the ACK holds the rung of the try it answered (held %u at %u, want %u)", g_host_heard_n, g_host_heard_pos,
       (unsigned)pair_try_pos(2u, 1u));
    (void)ctlb_send_arq_upto(msg, 20, PEER, CTLB_UPTO_PAIR);           /* the next message */
    CK(g_nkey_pl == 3u && g_key_pl[2] == g_key_pl[1],
       "★ #165 ...so the next message's first try keys at the rung that was heard (%02x, heard at %02x)", g_key_pl[2], g_key_pl[1]);
    /* non-firing: an ACK of a message sent under the user's policy holds nothing (it never rode the ladder) */
    g_host_heard_n = 0u; reset(); g_nkey_pl = 0;
    (void)ctlb_send_arq_upto(msg, 20, PEER, CTLB_UPTO_POLICY);
    g_ctlb_resp_in.pend = 1; g_ctlb_resp_in.dst = g_dmr_id; g_ctlb_resp_in.src = PEER; g_ctlb_resp_in.cls = CTLB_RESP_ACK_CLS;
    g_ctlb_resp_in.ns = g_ctlb_arq.ns; ctlb_arq_service();
    CK(g_ctlb_arq_acked == 1u && g_host_heard_n == 0u, "★ #165 a policy message's ACK holds no pairing rung (held %u)", g_host_heard_n);
    g_host_rung_base = 0u;
    g_host_pairing = 0;
    CK(ctlb_ack_pl1(PEER, 7u) == 1u + PWR_VLOW, "★ #305 out of pairing the ACK is a level again (Very Low first)");
    CK(pwr_vlow_apc(59u, 55u) == 55u && pwr_vlow_apc(35u, 29u) == 29u, "★ #308 a MEASURED Very Low is used (R-5E6F 55, R-1A2B 29)");
    CK(pwr_vlow_apc(59u, 0u) == 59u && pwr_vlow_apc(35u, 0u) == 35u, "★ #308 an UNMEASURED Very Low is Low — never calculated");
    CK(pwr_vlow_apc(59u, 70u) == 59u && pwr_vlow_apc(0u, 55u) == 0u, "★ #243 never above Low; uncalibrated Low -> PA off");
    { unsigned k; int lad = 1;              /* the ladder itself: below or AT Very Low, every rung a pairing code */
      for (k = 0; k < 2u * PAIR_RUNGS; k++) lad = lad && (pair_pl1((uint16_t)k) & PL1_PAIR_F) && (pair_pl1((uint16_t)k) & 0x0Fu) >= 1u
                                                  && (pair_pl1((uint16_t)k) & 0x0Fu) <= 8u;
      CK(lad, "★ #305 every pairing rung is a PL1_PAIR code at <= 8/8 of Very Low"); }
    CK(pair_apc(56u, 6u) == 42u && pair_apc(29u, 6u) == 21u && pair_apc(56u, 8u) == 56u && pair_apc(56u, 15u) == 56u
       && pair_apc(0u, 6u) == 0u, "★ #305 a rung's APC = e8/8 of Very Low, never above it, 0 stays 0 (R-5E6F 56 -> 42)");
    g_host_pairing = 0;
}

/* The receiver decrypts after a control message: the post-over re-arm must take the radio's encryption config, not the data
 * over's own context (enc = 0) — or every encrypted voice call afterwards plays as ciphertext. The pre-key arm stays plain
 * (a data burst is not voice-encrypted); the arm the radio is left in must follow the config. */
static void t_rx_rearm_decrypts(void)
{
    uint8_t msg[12] = {1,2,3,4,5,6,7,8,9,10,11,12};
    for (int enc = 1; enc >= 0; enc--) {
        g_enc_on = (uint8_t)enc; g_rearm_enc_first = g_rearm_enc_last = -1;
        CK(ctlb_tx_message(msg, 12, 0x000001u, 0x00CCDDu, 0) == 1, "#271 message sent (enc=%d)", enc);
        CK(g_rearm_enc_first == 0, "#271 the PRE-KEY arm is the data over's own (plain), got %d", g_rearm_enc_first);
        CK(g_rearm_enc_last == enc, "#271 the radio is LEFT armed per its config (enc=%d), got %d — encrypted voice "
           "after a control message would play undecrypted", enc, g_rearm_enc_last);
    }
    g_enc_on = 1;
}

/* The bracket stands off a received data call. radio_rx_call_active() is voice-delivery recency and reads 0 all through an
 * incoming data over; the open RX transaction is the signal. Firing case, non-firing case, the bound, the reset.
 * A held PTT holds every control over: refused without taking the bus, counted once per press, keyed when it is released */
static void t_ptt_holds(void)
{
    reset(); g_host_ptt = 0;
    CK(ctlb_key_begin() == 1, "idle, PTT up: the bracket opens"); ctlb_key_end();
    uint32_t l0 = g_locks, h0 = g_ctlb_ptt_held;
    g_host_ptt = 1;
    CK(ctlb_key_begin() == 0, "★ B7 a control over keyed while the operator held PTT");
    CK(g_locks == l0, "the held press is learned without the bus");
    CK(ctlb_key_begin() == 0 && g_ctlb_ptt_held == h0 + 1u, "held, and counted ONCE per press");
    g_host_ptt = 0;
    CK(ctlb_key_begin() == 1, "★ B7 the over keys the moment PTT is released"); ctlb_key_end();
    g_host_ptt = 1; CK(ctlb_key_begin() == 0 && g_ctlb_ptt_held == h0 + 2u, "a new press is a new hold");
    g_host_ptt = 0;
}

static void t_rx_data_holds(void)
{
    reset();
    CK(ctlb_key_begin() == 1, "idle channel: the bracket opens"); ctlb_key_end();
    CK(g_ctlb_rxheld == 0, "nothing held on an idle channel");
    g_stub_rx_open = 1;                                     /* a data call is being received: no voice delivery */
    CK(ctlb_key_begin() == 0, "★ #464 the bracket opened over a received DATA call");
    CK(g_locks == g_unlocks, "the bus is released when held");
    CK(g_ctlb_rxheld == 1, "the hold is counted once per call");
    k_ticks += 500u; CK(ctlb_key_begin() == 0 && g_ctlb_rxheld == 1, "still held 500 ms in, counted once");
    g_stub_rx_open = 0;                                     /* its 0x0d: the transaction closes */
    CK(ctlb_key_begin() == 1, "★ #464 the bracket opens the moment the call closes (an owed ACK is not delayed)"); ctlb_key_end();
    g_stub_rx_open = 1; CK(ctlb_key_begin() == 0 && g_ctlb_rxheld == 2, "a NEW call is a new hold");
    k_ticks += CTLB_RXHOLD_MAX_MS;                          /* its end never came */
    CK(ctlb_key_begin() == 1 && g_ctlb_rxheld_expired == 1, "★ #464 a lost end of call is keyed at the bound, and COUNTED"); ctlb_key_end();
    CK(ctlb_key_begin() == 1 && g_ctlb_rxheld_expired == 1, "the bound is counted once"); ctlb_key_end();
    g_stub_rx_open = 0; CK(ctlb_key_begin() == 1, "closed again"); ctlb_key_end();
    g_stub_rx_open = 1; CK(ctlb_key_begin() == 0 && g_ctlb_rxheld == 3, "the bound re-arms for the next call");
    g_stub_rx_open = 0;
    /* a hold that outlived its transaction: call A held, its keyer stopped asking, A closed and B opened with no bracket call
     * between — B is a new hold, not "past the bound" on A's clock (the keyer would key over B at once) */
    reset(); g_stub_rx_open = 1; g_stub_rx_open_ms = k_ticks;
    CK(ctlb_key_begin() == 0 && g_ctlb_rxheld == 1, "call A held");
    k_ticks += CTLB_RXHOLD_MAX_MS + 500u; g_stub_rx_open_ms = k_ticks - 100u;     /* A closed and B opened, unseen by the bracket */
    CK(ctlb_key_begin() == 0, "★ #38 T2 a keyer asking during data call B is HELD (a stale hold from A expired at once and keyed over B)");
    CK(g_ctlb_rxheld == 2 && g_ctlb_rxheld_expired == 0, "★ #38 T2 B is a new hold (held %u expired %u)", g_ctlb_rxheld, g_ctlb_rxheld_expired);
    g_stub_rx_open = 0;
    /* a one-shot send is refused too (ctlb_tx_message takes the same bracket only via its callers; the ARQ resend does) */
    reset(); g_stub_rx_open = 1; k_ticks += CTLB_ARQ_RETRY_MS;
    g_ctlb_arq.active = 1; g_ctlb_arq.left = 3; g_ctlb_arq.len = 12; g_ctlb_arq.due_ms = k_ticks - 1u; g_ctlb_arq.dst = 2;
    ctlb_arq_service();
    CK(g_key == 0, "★ #464 an ARQ resend keyed over a received DATA call");
    g_stub_rx_open = 0; ctlb_arq_service();
    CK(g_key == 1, "...and goes once it closes");
    reset();
}

/* #138: a data over still arriving holds the bracket by its BURSTS, bulk segments included, whatever the RX FSM promoted —
 * in a data-only listen (the bench's `dmr2 rx ... data`) it promotes nothing, and on the product path its hold is bounded
 * at CTLB_RXHOLD_MAX_MS, far short of a v4 pairing over (a message + four bulk segments, ~13.6 s). S5 2026-12-05: a joiner
 * finished the initiator's key mid-OFFER and keyed its REPLY at once over the OFFER's last segment; the initiator, still
 * transmitting, missed the REPLY's frame in every run. Every burst here goes through the real feed (ctlb_rx_route77). */
/* #168: an ARQ try's ACK is on its way back as the try un-keys — nothing keys over it. HW 2026-12-10: a pairing CONFIRM
 * re-air keyed ~70 ms after a handover try and the joiner's ACK was lost (2 of 22 re-keys). The window opens at the try's
 * un-key, holds every keyer for CTLB_ACK_WIN_MS while the message is unanswered, and ends early when the ACK is taken. */
static void t_ack_window(void)
{
    uint8_t msg[20]; unsigned i;
    const uint32_t PEER = 0x105E6Fu;
    for (i = 0; i < 20; i++) msg[i] = (uint8_t)(0xA0 + i);

    /* control: no message under ARQ -> the bracket opens at once */
    reset();
    CK(ctlb_key_begin() == 1 && g_ctlb_ackheld == 0, "control: idle, nothing under ARQ, the bracket opens"); ctlb_key_end();

    /* firing: a first try just un-keyed -> held for the whole window, counted once, the bus released each time */
    reset();
    CK(ctlb_send_arq(msg, 20, PEER) == 1 && g_ctlb_arq.active, "the message is under ARQ");
    CK(g_ctlb_ackwin_tk != 0u, "★ #168 the first try's un-key opened an ACK window");
    { unsigned l0 = g_locks, u0 = g_unlocks;
      CK(ctlb_key_begin() == 0, "★ #168 a keyer due right after the try keyed over the ACK on its way back");
      CK(ctlb_key_begin() == 0, "still held on the next tick");
      CK(g_locks - l0 == g_unlocks - u0, "the bus is released when held");
      CK(g_ctlb_ackheld == 1, "★ #168 the hold is counted once per try (%u)", g_ctlb_ackheld); }
    k_ticks += CTLB_ACK_WIN_MS - 1u;
    CK(ctlb_key_begin() == 0, "held to the window's last ms");
    k_ticks += 1u;
    CK(ctlb_key_begin() == 1, "★ #168 the bracket opens CTLB_ACK_WIN_MS after the try with no ACK"); ctlb_key_end();
    CK(g_ctlb_ackheld == 1, "one try, one count (%u)", g_ctlb_ackheld);

    /* the ACK ends the window early */
    reset();
    (void)ctlb_send_arq(msg, 20, PEER);
    k_ticks += 300u;
    CK(ctlb_key_begin() == 0, "held before the ACK");
    g_ctlb_resp_in.pend = 1; g_ctlb_resp_in.dst = g_dmr_id; g_ctlb_resp_in.src = PEER;
    g_ctlb_resp_in.cls = CTLB_RESP_ACK_CLS; g_ctlb_resp_in.typ = CTLB_RESP_ACK_TYP; g_ctlb_resp_in.ns = g_ctlb_arq.ns;
    ctlb_arq_service();
    CK(!g_ctlb_arq.active && g_ctlb_arq_acked == 1, "the ACK is taken");
    CK(ctlb_key_begin() == 1, "★ #168 the ACK taken ends the window: the bracket opens at once"); ctlb_key_end();

    /* each resend opens its own window, counted again */
    reset();
    (void)ctlb_send_arq(msg, 20, PEER);
    k_ticks += CTLB_ARQ_RETRY_MS; ctlb_arq_service();
    CK(g_ctlb_arq_resends == 1 && g_ctlb_arq.active, "the unanswered message is resent");
    CK(ctlb_key_begin() == 0, "★ #168 a resend's ACK is held for too");
    CK(g_ctlb_ackheld == 1, "counted for the resend (%u)", g_ctlb_ackheld);
    k_ticks += CTLB_ACK_WIN_MS; CK(ctlb_key_begin() == 1, "and opens after its window"); ctlb_key_end();

    /* a first key that failed aired nothing: no ACK is coming, no window */
    reset(); g_tx_active = 1;
    (void)ctlb_send_arq(msg, 20, PEER);
    g_tx_active = 0;
    CK(g_ctlb_arq.active && g_ctlb_ackwin_tk == 0u, "★ #168 a try that never aired opened a window (%u)", g_ctlb_ackwin_tk);
    CK(ctlb_key_begin() == 1, "nothing held for a try that did not air"); ctlb_key_end();
    ctlb_arq_abort();

    /* a new message does not inherit the last one's window: its first try keys, and the window is its own */
    reset();
    (void)ctlb_send_arq(msg, 20, PEER);
    (void)ctlb_send_arq(msg, 20, PEER);                     /* queued behind the first */
    k_ticks += 200u;
    g_ctlb_resp_in.pend = 1; g_ctlb_resp_in.dst = g_dmr_id; g_ctlb_resp_in.src = PEER;
    g_ctlb_resp_in.cls = CTLB_RESP_ACK_CLS; g_ctlb_resp_in.typ = CTLB_RESP_ACK_TYP; g_ctlb_resp_in.ns = g_ctlb_arq.ns;
    { uint32_t sent0 = g_ctlb_arq_sent, k0 = g_key;
      ctlb_arq_service();                                   /* ACK taken, the queued message promoted and aired */
      CK(g_ctlb_arq_sent == sent0 + 1u && g_key > k0 && g_ctlb_arq.active, "★ #168 the queued message aired after the ACK"); }
    CK(g_ctlb_ackwin_tk == k_ticks, "its window is its own try's (%u vs %u)", g_ctlb_ackwin_tk, k_ticks);
    ctlb_arq_abort();
    CK(ctlb_key_begin() == 1, "an aborted message's window holds nothing"); ctlb_key_end();
    PA_SAFE();
}

static void t_rx_burst_holds(void)
{
    static uint8_t blob[CTLB_BULK_MAX];
    uint8_t hb[3 + CTLB_HDR_LEN], bb[3 + CTLB_BLK_LEN], cb[3 + CTLB_BLK_LEN], vb[3 + 27];
    ctlb_bulk_tail bt = { blob, 1584u, 0x77u };
    unsigned i;
    for (i = 0; i < sizeof blob; i++) blob[i] = (uint8_t)(i * 7u + 1u);
    hb[0] = 0x43; hb[1] = CTLB_FP_HEADER; hb[2] = CTLB_HDR_LEN;
    ctlb_bulk_hdr_build(hb + 3, 9u, 0x107A8Bu, ctlb_bulk_seg_len(bt.len, 2u), 2u, 1);
    bb[0] = 0x43; bb[1] = CTLB_FP_RATE12; bb[2] = CTLB_BLK_LEN; ctlb_bulk_block_fill(bb + 3, &bt, 2u, 5u);
    cb[0] = 0x43; cb[1] = CTLB_FP_RATE12; cb[2] = CTLB_BLK_LEN; memset(cb + 3, 0x5A, CTLB_BLK_LEN);   /* a control block */
    memset(vb, 0, sizeof vb); vb[0] = 0x43; vb[1] = 0x10u; vb[2] = 27;                                /* a voice burst */

    reset();
    CK(ctlb_key_begin() == 1, "idle channel: the bracket opens"); ctlb_key_end();
    g_stub_rx_open = 0;                                         /* the FSM promoted nothing: a data-only listen */
    ctlb_rx_route77(hb, (int)sizeof hb);                        /* a bulk segment's header arrives */
    CK(ctlb_key_begin() == 0, "★ #138 a bulk segment arriving HOLDS the bracket with no RX transaction open");
    CK(g_locks == g_unlocks, "the bus is released when held");
    CK(g_ctlb_burstheld == 1, "the hold is counted once per run (%u)", g_ctlb_burstheld);
    for (i = 0; i < 225u; i++) { k_ticks += 60u; ctlb_rx_route77(bb, (int)sizeof bb); }   /* ~13.5 s of segment blocks */
    k_ticks += CTLB_RX_QUIET_MS - 10u;
    CK(ctlb_key_begin() == 0, "★ #138 still held through a 13.5 s bulk over, %u ms after its last burst", CTLB_RX_QUIET_MS - 10u);
    CK(g_ctlb_burstheld == 1 && g_ctlb_burstheld_expired == 0, "one run, one hold, no expiry (%u / %u)",
       g_ctlb_burstheld, g_ctlb_burstheld_expired);
    k_ticks += 10u;
    CK(ctlb_key_begin() == 1, "★ #138 the bracket opens CTLB_RX_QUIET_MS after the over's last burst"); ctlb_key_end();
    /* a control message's blocks hold it the same way (the over before the bulk segments) */
    ctlb_rx_route77(cb, (int)sizeof cb);
    CK(ctlb_key_begin() == 0 && g_ctlb_burstheld == 2, "a control message arriving is a new run, held (%u)", g_ctlb_burstheld);
    k_ticks += CTLB_RX_QUIET_MS; CK(ctlb_key_begin() == 1, "and opens after its quiet"); ctlb_key_end();
    /* a voice burst is not a data burst: radio_rx_call_active() owns voice, this hold does not stand in for it */
    ctlb_rx_route77(vb, (int)sizeof vb);
    CK(ctlb_key_begin() == 1 && g_ctlb_burstheld == 2, "a voice burst does not start a data hold"); ctlb_key_end();
    /* a run that never ends (a transmitter stuck on the channel) is keyed at the bound, and counted once */
    ctlb_rx_route77(bb, (int)sizeof bb);
    for (i = 0; i * 60u < CTLB_RXBURST_HOLD_MAX_MS; i++) { k_ticks += 60u; ctlb_rx_route77(bb, (int)sizeof bb); }
    CK(ctlb_key_begin() == 1 && g_ctlb_burstheld_expired == 1, "★ #138 a run past CTLB_RXBURST_HOLD_MAX_MS keys anyway, COUNTED");
    ctlb_key_end();
    k_ticks += 60u; ctlb_rx_route77(bb, (int)sizeof bb);
    CK(ctlb_key_begin() == 1 && g_ctlb_burstheld_expired == 1, "the expiry is counted once per run"); ctlb_key_end();
    /* an ARQ resend over a bulk over waits too (the bracket is the one door every background keyer uses) */
    reset(); ctlb_rx_route77(hb, (int)sizeof hb); k_ticks += CTLB_ARQ_RETRY_MS;
    for (i = 0; i < 5u; i++) { ctlb_rx_route77(bb, (int)sizeof bb); }
    g_ctlb_arq.active = 1; g_ctlb_arq.left = 3; g_ctlb_arq.len = 12; g_ctlb_arq.due_ms = k_ticks - 1u; g_ctlb_arq.dst = 2;
    ctlb_arq_service();
    CK(g_key == 0, "★ #138 an ARQ resend keyed over a received bulk segment");
    k_ticks += CTLB_RX_QUIET_MS; ctlb_arq_service();
    CK(g_key == 1, "...and goes once the over is quiet");
    reset();
}

/* BULK (#129): a blob aired after the message as segments of self-checked units, and back through the receive router */
static uint8_t g_bblob[CTLB_BULK_MAX], g_bpar[CTLB_BULK_PARB];
/* #176: a one-shot message aired twice (ctlb_tx_message_twice, Send to Net's chunks) — two whole overs at one level, the
 * second under the first's N(S) and carrying airing 1's rows (fresh parity, no row of the first repeated). And what that is
 * for, on the receive code: a member that held 5 of the 6 rows it needed from the first airing, and lost the second's header
 * too, completes from the second's first row (placed by its CRC against the identity held); one that took the first whole
 * builds it again from the second (the replay window then counts it a duplicate, ctlmsghost). A failed first airing is not
 * followed by a second. Mutants: CTLB_FAULT_TWICE_NEW_NS, CTLB_FAULT_TWICE_SAME_ROWS. */
static void t_twice(void)
{
    enum { L = 45 };
    uint8_t msg[L], out[CTLB_V2_MAXK * CTLB_BULK_UNIT], vb[CTLB_V2_BLOCKS(CTLB_V2_MAXK)][CTLB_BLK_LEN];
    unsigned i, j;
    const unsigned nb = V2NB(L), k = (L + 7u) / 8u, H = CTLB_PREAMBLES, A = AIRED(nb);
    for (i = 0; i < L; i++) msg[i] = (uint8_t)(3u * i + 7u);
    reset(); g_nkey_pl = 0;
    CK(ctlb_tx_message_twice(msg, L, 0x000009u, 0x00CCDDu, 1) == 1, "#176 sent twice");
    PA_SAFE();
    CK(g_key == 2u && g_ncap == 2u * A, "#176 two whole overs: keyed %u, %u bursts (want 2, %u)", g_key, g_ncap, 2u * A);
    CK(g_nkey_pl == 2u && g_key_pl[0] == g_key_pl[1] && g_key_pl[0] == 1u + PWR_LOW,
       "#176 both airings at the one-shot level (pl1 %u, %u)", g_key_pl[0], g_key_pl[1]);
    CK(g_cap[A].buf[5] == 0xC0u && (g_cap[A + H].buf[3] & 0x80u), "#176 the second airing is a group over too");
    const uint8_t ns0 = (uint8_t)((g_cap[H].buf[3 + 9] >> 4) & 7u), ns1 = (uint8_t)((g_cap[A + H].buf[3 + 9] >> 4) & 7u);
    CK(ns0 == ns1, "★ #176 the second airing carries the first's N(S) (%u, %u)", ns0, ns1);
    CK(ctlb_v2_blocks(vb, msg, L, 0x00CCDDu, ns0, 1u) == nb, "airing 1 is %u blocks", nb);
    { unsigned same = 0u, rep = 0u;
      for (i = 0; i < nb; i++) if (memcmp(g_cap[A + H + 1u + i].buf + 3, vb[i], CTLB_BLK_LEN) == 0) same++;
      for (i = 0; i + 1u < nb; i++)                      /* the rows (the SCT's CRC-32 block, DBSN 127, ends both) */
          for (j = 0; j + 1u < nb; j++) if (g_cap[A + H + 1u + i].buf[3] == g_cap[H + 1u + j].buf[3]) rep++;
      CK(same == nb && rep == 0u, "★ #176 the second airing is airing 1's rows: %u of %u match, %u of the first's repeated", same, nb, rep); }

    /* a member that lost the first airing's last 4 rows (5 held, 6 needed) and the second's header: its first row completes it */
    { ctlb_v2_rx s; ctlb_rx_init(&s); int ready = 0;
      (void)ctlb_v2_rx_header(&s, g_cap[H].buf + 3, 1000u);
      for (i = 0; i < nb; i++) if (i < k - 1u || i + 1u == nb) ready |= ctlb_v2_rx_block(&s, g_cap[H + 1u + i].buf + 3, 1000u + 60u * i);
      CK(!ready && s.held == k - 1u, "#176 the first airing alone: %u of %u rows held, nothing to decode", s.held, k);
      ready = ctlb_v2_rx_block(&s, g_cap[A + H + 1u].buf + 3, 2500u);
      CK(ready && ctlb_v2_rx_decode(&s, out) >= L && memcmp(out, msg, L) == 0 && s.n_rebuilt == 1u,
         "★ #176 the second airing's first row completes it, its header lost (held %u, rebuilt %u)", s.held, s.n_rebuilt); }
    /* a member that took the first whole builds it again from the second (its header heard) */
    { ctlb_v2_rx s; ctlb_rx_init(&s); int ready = 0;
      (void)ctlb_v2_rx_header(&s, g_cap[H].buf + 3, 1000u);
      for (i = 0; i < nb; i++) ready |= ctlb_v2_rx_block(&s, g_cap[H + 1u + i].buf + 3, 1000u + 60u * i);
      CK(ready && ctlb_v2_rx_decode(&s, out) >= L && memcmp(out, msg, L) == 0, "#176 the first airing whole: delivered");
      (void)ctlb_v2_rx_header(&s, g_cap[A + H].buf + 3, 2500u); ready = 0;
      for (i = 0; i < nb; i++) ready |= ctlb_v2_rx_block(&s, g_cap[A + H + 1u + i].buf + 3, 2500u + 60u * i);
      CK(ready && ctlb_v2_rx_decode(&s, out) >= L && memcmp(out, msg, L) == 0 && s.n_done == 2u,
         "#176 ...and the second builds it again, the same bytes (done %u)", s.n_done); }

    /* a failed first airing ends the send: no second over */
    reset(); g_nak_after = 1u;
    CK(ctlb_tx_message_twice(msg, L, 0x000009u, 0x00CCDDu, 1) == 0 && g_key <= 1u, "#176 a failed first airing: no second (keyed %u)", g_key);
    PA_SAFE();
}

static void t_bulk(void)
{
    const unsigned L = 1584u, NB = 64u * 3u + 42u;   /* 3 full segments (63 units + CRC-32 block) + 9 data + 32 parity + 1 */
    ctlb_bulk_tail bt = { g_bblob, L, 0x77u, g_bpar };
    uint8_t msg[20]; unsigned i, s, k;
    for (i = 0; i < CTLB_BULK_MAX; i++) g_bblob[i] = (uint8_t)(i * 29u + (i >> 8) + 3u);
    CK(ctlb_bulk_par_make(g_bblob, L, g_bpar) == 0, "the blob's parity units are made");
    for (i = 0; i < 20; i++) msg[i] = (uint8_t)(0xA0u + i);

    /* bulk alone: preambles, four segments, the terminator */
    reset();
    CK(ctlb_tx_over(0, 0u, 9u, 0x107A8Bu, 1, 0, 0u, 0u, 1u, &bt, 0u) == 1, "a bulk-only over is sent whole");
    PA_SAFE();
    CK(g_key == 1u, "ONE key-down for the whole train (%u)", g_key);
    CK(g_ncap == CTLB_PREAMBLES + 4u + NB + 1u, "bursts %u, want %u preambles + 4 headers + %u blocks + terminator",
       g_ncap, CTLB_PREAMBLES, NB);
    for (i = 0; i < CTLB_PREAMBLES; i++)
        CK(g_cap[i].buf[6] == (CTLB_PREAMBLES - i) + 64u, "preamble %u announces the first segment (%u)", i, g_cap[i].buf[6]);
    k = CTLB_PREAMBLES;
    for (s = 0; s < 4u; s++) {
        unsigned units = ctlb_bulk_seg_units(L, s), d;
        const uint8_t *h = g_cap[k].buf + 3;
        CK(g_cap[k].buf[1] == CTLB_FP_HEADER, "segment %u starts with a data header", s);
        CK((h[1] & 0xF0u) == CTLB_SAP_BULK && (h[0] & CTLB_HDR_A) == 0u && ((h[9] >> 4) & 7u) == s && (h[8] & 0x7Fu) == units + 1u,
           "segment %u header: SAP 9, A=0, N(S)=%u, %u blocks", s, s, units + 1u);
        k++;
        for (d = 0; d <= units; d++, k++) {
            const uint8_t *b = g_cap[k].buf;
            uint8_t want[CTLB_BLK_LEN];
            ctlb_bulk_block_fill(want, &bt, s, d);
            CK(b[1] == CTLB_FP_RATE12 && b[3] == (uint8_t)(d << 1), "segment %u block %u: rate 1/2, DBSN restarts per segment", s, d);
            CK(memcmp(b + 3, want, CTLB_BLK_LEN) == 0, "segment %u block %u is the unit + CRC-16 (or the CRC-32 block)", s, d);
        }
    }
    CK(g_cap[k].buf[1] == CTLB_T_TERM && k + 1u == g_ncap, "the terminator ends the train");

    /* round trip: every captured burst through the receive router lands the blob in place */
    { static ctlb_bulk_park park; ctlb_bulk_rx rx; memset(&rx, 0, sizeof rx); memset(&park, 0, sizeof park);
      rx.cur = CTLB_BULK_CUR_NONE; park.len = (uint16_t)L; park.sess = 0x77u; rx.park = &park;
      for (i = 0; i < g_ncap; i++) (void)ctlb_bulk_route(&rx, g_cap[i].buf[1], g_cap[i].buf + 3, g_cap[i].buf[2], 5u);
      CK(ctlb_bulk_have(&park) == 230u && rx.crcbad == 0u && rx.tail == 4u && rx.hdr == 4u,
         "round trip: %u units, %u bad, %u tails", ctlb_bulk_have(&park), rx.crcbad, rx.tail);
      CK(memcmp(park.unit, g_bblob, L) == 0, "round trip: the park holds the blob byte for byte");
      /* #160: the same capture with every 7th unit burst lost (32 of them, data and parity alike): one airing, rebuilt */
      { unsigned lost = 0u, blk = 0u;
        memset(&rx, 0, sizeof rx); memset(&park, 0, sizeof park);
        rx.cur = CTLB_BULK_CUR_NONE; park.len = (uint16_t)L; park.sess = 0x77u; rx.park = &park;
        for (i = 0; i < g_ncap; i++) {
            if (g_cap[i].buf[1] == CTLB_FP_RATE12 && (blk++ % 7u) == 3u && lost < 32u) { lost++; continue; }
            (void)ctlb_bulk_route(&rx, g_cap[i].buf[1], g_cap[i].buf + 3, g_cap[i].buf[2], 5u);
        }
        CK(lost == 32u && ctlb_bulk_have(&park) == 198u, "32 unit bursts lost on the air, no CRC-32 block among them (have %u)", ctlb_bulk_have(&park));
        CK(ctlb_bulk_rebuild(&park) >= 0 && ctlb_bulk_data_whole(&park) && memcmp(park.unit, g_bblob, L) == 0,
           "★ #160 rebuilt from the parity the TX path aired: the blob byte for byte, from one airing"); } }

    /* message then bulk: the preambles announce the message, the message keeps its SAP (v2's 10) and A, the bulk follows it */
    reset();
    CK(ctlb_tx_over(msg, 20u, 9u, 0x107A8Bu, 1, 0, 0u, 3u, 1u, &bt, 0u) == 1, "message + bulk sent whole");
    PA_SAFE();
    { unsigned nm = V2NB(20u);
      CK(g_ncap == CTLB_PREAMBLES + 1u + nm + 4u + NB + 1u, "bursts %u", g_ncap);
      CK(g_cap[CTLB_PREAMBLES - 1u].buf[6] == 1u + nm, "the last preamble announces the message");
      CK((g_cap[CTLB_PREAMBLES].buf[4] & 0xF0u) == CTLB_SAP_V2 && (g_cap[CTLB_PREAMBLES].buf[3] & CTLB_HDR_A),
         "the message header is control's (v2's SAP 10, A)");
      CK((g_cap[CTLB_PREAMBLES + 1u + nm].buf[4] & 0xF0u) == CTLB_SAP_BULK, "the bulk follows the message's blocks"); }

    /* refusals: nothing keys */
    reset();
    { ctlb_bulk_tail z = { g_bblob, 0u, 1u, g_bpar }, big = { g_bblob, CTLB_BULK_MAX + 1u, 1u, g_bpar },
                     nul = { 0, 100u, 1u, g_bpar }, nopar = { g_bblob, L, 1u, 0 };
      CK(ctlb_tx_over(0, 0u, 9u, 1u, 1, 0, 0u, 0u, 1u, &nopar, 0u) == 0, "★ #160 a tail without its parity is refused");
      CK(ctlb_tx_over(0, 0u, 9u, 1u, 1, 0, 0u, 0u, 1u, &z, 0u) == 0, "an empty tail is refused");
      CK(ctlb_tx_over(0, 0u, 9u, 1u, 1, 0, 0u, 0u, 1u, &big, 0u) == 0, "a tail over CTLB_BULK_MAX is refused");
      CK(ctlb_tx_over(0, 0u, 9u, 1u, 1, 0, 0u, 0u, 1u, &nul, 0u) == 0, "a tail with no data is refused");
      CK(ctlb_tx_over(0, 0u, 9u, 1u, 1, 0, 0u, 0u, 1u, 0, 0u) == 0, "no message and no tail is refused");
      CK(g_key == 0u && g_ncap == 0u, "★ a refused bulk over never keys (key %u, bursts %u)", g_key, g_ncap); }

    /* a NAK mid-train stops it: no further segment, no terminator, the PA still released */
    reset(); g_nak_after = CTLB_PREAMBLES + 70u;
    CK(ctlb_tx_over(0, 0u, 9u, 0x107A8Bu, 1, 0, 0u, 0u, 1u, &bt, 0u) == 0, "a NAK fails the over");
    PA_SAFE();
    CK(g_ncap == CTLB_PREAMBLES + 70u, "nothing aired after the NAK (%u)", g_ncap);
}

int main(void)
{
    t_rx_rearm_decrypts();
    t_power();
    t_sequence();
    t_gi_invariant(); t_refusals(); t_nak_and_abort(); t_background_stop(); t_bursts_cannot_key(); t_bounded();
    t_channel_precedence(); t_arq(); t_rx_data_holds(); t_rx_burst_holds(); t_ack_window(); t_ptt_holds(); t_bulk(); t_twice();
    if (fails) { printf("ctlbursttxhost: %d FAILED\n", fails); return 1; }
    printf("ctlbursttxhost: all checks passed (max %u bursts per message: %u preambles + header + %u blocks + terminator)\n",
           AIRED(CTLB_V2_BLOCKS(CTLB_V2_MAXK)), CTLB_PREAMBLES, CTLB_V2_BLOCKS(CTLB_V2_MAXK));
    return 0;
}

/* ctl_burst_rx.inc.c — parks inbound control bursts and reassembles them: the receive side.
 *
 * Note: must be included after ctl_burst.inc.c (classifier + reassembly) and sct.inc.c (the drain).
 * Threads: ctlb_rx_route77 / cbstash_push run on the RX service thread (never block, never parse, only park);
 * cbstash_pop and the pump run on the console idle loop.
 *
 * ── Where a received burst comes from — and where it does not
 * Not field 0x43: the stock D878's reply parser treats an inbound 0x43 as the SCT's ready-for-next to the transmitter
 * (status bit 0x400 -> send the next queued burst). Every received non-voice burst — LC header, PI, terminator, CSBK,
 * data header, data block — is delivered as field 0x77 / TYPE 0x30, `{cc, 0x43, FP, len, body}`, into a 29-byte ring
 * that stock's decoder switches on `FP & 0x0f`. This firmware's lc77_note() (sct.inc.c) receives exactly that delivery
 * for the PI and the voice-LC header, so the one feed into this stash is ctlb_rx_route77() below, called from
 * lc77_note() with the same `b` (b[0]=0x43, b[1]=FP, b[2]=len, b[3..]=body). (Readers parking inbound field-0x43 frames
 * left the receiver with parked=0 while the sender's SCT accepted every burst.)
 *
 * ── The defect this is shaped to avoid (recorded in sct.inc.c)
 * `sct_wait_drain` reads whole inbound frames until the FIFO is empty and discards every one —
 * emptying the FIFO is its purpose. Field-0x01 CHAN_D deliveries were eaten that way, and the fix was not to stop
 * draining but to park the frame for its real consumer. An inbound control burst would be eaten by
 * exactly the same reader for exactly the same reason.
 *
 * So this park is `cdstash` for control bursts, deliberately the same shape: a small ring, one writer in
 * the drain, one reader in the service, and — the part that matters — a frame that does not fit is
 * counted (`g_cbstash_trunc`) and one that arrives with the ring full is counted (`g_cbstash_drop`),
 * never silently lost. A control message that vanishes must be attributable.
 *
 * ── Frame shape, matching what is transmitted and what cdstash_push assumes
 *   f[0] = 0x43 (field id)   f[1] = FrameProperty   f[2] = DataLength   f[3..] = body
 *
 * ── Block order comes from the wire, checked (transport v2, #146)
 * ctlb_v2_rx_block (ctl_burst.inc.c) keeps a block only where its CRC-16 checks against the message's identity and its
 * position (the DBSN) — arrival order means nothing, a damaged or foreign block is never kept — and the CMAC still
 * judges the rebuilt message. */
#define MON_UNIT_CTLBURSTRX 1

#ifndef MON_UNIT_CTLBURST
#error "ctl_burst_rx.inc.c must be included AFTER ctl_burst.inc.c"
#endif

#define CBSTASH_N    6            /* a pipeline, not a whole-message buffer: a message is up to 9 bursts (header +
                                    * CTLB_MAX_BLOCKS 8), ~60 ms apart, and the pump drains this every service tick —
                                    * so it holds the bursts not yet pumped, never a message. An overrun is counted
                                    * (g_cbstash_drop, `ctl` drop=); measured 0 on both radios. */
#define CBSTASH_PAY  26           /* DataLength + body, up to the 24 B rate-1 block */
/* The capture that feeds this is lc77_note's LC77_B (sct.inc.c, 20 B from payload[1] = FP).
 * A 12-byte rate-1/2 block arrives as 1 (0x43) + 1 (FP) + 1 (len) + 12 = 15 B, inside LC77_B; a
 * rate-3/4 (18 B) or rate-1 (24 B) block would not fit and cbstash_push counts it as trunc. The firmware
 * transmits rate 1/2 only (ctl_burst_tx.inc.c), so this is a stated limit, not a latent defect —
 * ctlburstrxhost pins the arithmetic with the same constants. */
#define CBSTASH_LC77_MIN (3u + CTLB_BLK_LEN)   /* what one control block needs from the LC capture */
#ifdef LC77_B                                   /* absent in the standalone host build */
_Static_assert(CBSTASH_LC77_MIN <= LC77_B,
               "lc77_note's capture is shorter than one rate-1/2 control block — every block would "
               "reach the stash truncated");
_Static_assert(LC77_B - 2u <= CBSTASH_PAY, "a full LC capture must fit the stash payload");
#endif

static uint8_t  g_cbstash[CBSTASH_N][CBSTASH_PAY];
static uint8_t  g_cbstash_fp[CBSTASH_N];      /* FrameProperty, verbatim */
static uint8_t  g_cbstash_len[CBSTASH_N];     /* payload bytes copied */
static uint8_t  g_cbstash_w, g_cbstash_r, g_cbstash_n;
static uint16_t g_cbstash_drop, g_cbstash_trunc, g_cbstash_push_n;
static uint8_t  g_cbstash_on = 1;             /* off = behave exactly as before this unit existed */
/* When each parked burst arrived (k_ticks at the park — the RX service's routing instant, not the pump's). The pump
 * may run hundreds of ms later (a console thread blocked on g_bus behind a live call), so the arrival survives the
 * park with the burst and the header that starts a message stamps it (g_ctlb_rx_hdr_tk). 0 = unknown. */
static uint32_t g_cbstash_tk[CBSTASH_N];
static uint32_t g_cbstash_pop_tk;             /* the arrival of the burst cbstash_pop just returned */
/* The end-of-call baseline, stamped at the park like the arrival tick. A reply waits for a 0x0d that arrives after its
 * request; read when the console tick absorbs the request — which can lag hundreds of ms — the asker's 0x0d could
 * already be counted and the reply would wait for an end of call that never comes (no timeout, by design: only the
 * asker's retry would recover). So it is g_cd_0d_n when the message's last burst arrived, taken on the RX service
 * thread, the one that counts the 0x0d. */
static uint16_t g_cbstash_0d[CBSTASH_N];
static uint16_t g_cbstash_pop_0d;
static uint16_t g_ctlb_rx_msg_0d;             /* the completed message's end-of-call baseline */
static uint16_t g_ctlb_resp_due_0d;           /* ... carried to the ACK it owes (ctlb_arq_service) */
static uint16_t ctlb_msg_eoc0d(void) { return g_ctlb_rx_msg_0d; }
static uint32_t g_ctlb_rx_hdr_tk;             /* the arrival of the header of the message being reassembled */

/* The count is shared: cbstash_push runs on the RX service thread, cbstash_pop on the console idle loop, and the
 * kernel preempts. `g_cbstash_n++` / `--` are read-modify-writes, so a switch in the middle would lose an update —
 * the ring would then serve a stale slot or overwrite an unread one. Each side owns its own index (w / r); only the
 * count is shared, so only its update needs to be atomic. */
static void cbstash_n_add(int d)
{
#if defined(__arm__)
    uint32_t pm; __asm__ volatile("mrs %0, primask\n\tcpsid i" : "=r"(pm) :: "memory");
    g_cbstash_n = (uint8_t)(g_cbstash_n + d);
    __asm__ volatile("msr primask, %0" :: "r"(pm) : "memory");
#else                                    /* host self-checks: single-threaded */
    g_cbstash_n = (uint8_t)(g_cbstash_n + d);
#endif
}
/* Called with a delivered burst in cbstash frame shape. Same discipline as cdstash_push: never
 * blocks, never parses, only parks. The one live caller is ctlb_rx_route77 below. */
static void cbstash_push(const uint8_t *f, int len)
{
    int pay = len - 2;                        /* f[0]=fid, f[1]=FrameProperty; payload from f[2] */
    uint8_t s;
    if (!g_cbstash_on) return;
    g_cbstash_push_n++;
    if (pay <= 0 || pay > CBSTASH_PAY) { g_cbstash_trunc++; return; }
    if (g_cbstash_n >= CBSTASH_N)      { g_cbstash_drop++;  return; }
    s = g_cbstash_w;
    g_cbstash_fp[s]  = f[1];
    g_cbstash_tk[s]  = k_ticks;                /* arrival tick */
    g_cbstash_0d[s]  = g_cd_0d_n;              /* end-of-call baseline */
    g_cbstash_len[s] = (uint8_t)pay;
    for (int i = 0; i < pay; i++) g_cbstash[s][i] = f[i + 2];
    g_cbstash_w = (uint8_t)((g_cbstash_w + 1u) % CBSTASH_N);
    cbstash_n_add(+1);
}

/* The one feed. Called by lc77_note() (sct.inc.c) for every 0x77/TYPE-0x30 burst that passed
 * stock's guards and the timeslot filter; `b` is {0x43, FrameProperty, DataLength, body...}. Data
 * headers and data blocks are parked; everything else (PI, LC, terminator, CSBK — including the control
 * preambles) is left to the readers that already own it. ctlb_classify is stock's switch. */
/* The signal strength of a control message. The strongest g_radio_rssi seen while its bursts arrived — latched
 * here, per burst, because ctlm_deliver() runs later from the idle loop, when a live read could already be the idle
 * floor. ctlm_deliver() takes it and resets it, so it spans one message.
 * Written by the RX service, read+reset by the console thread: a 16-bit aligned store is atomic, and the
 * worst race loses one burst's contribution to the max, never produces a torn value. */
static volatile uint16_t g_ctlb_rx_rssi;
static volatile uint32_t g_ctlb_route_tk;   /* k_ticks of the last data burst to arrive (0 = never): a data over */
/* A data over is a run of data bursts, one per 60 ms slot. A run ends when CTLB_RX_QUIET_MS passes with none: five slots,
 * so a few bursts lost on a weak link do not split one over into two, and the quiet after an over is long enough for its
 * sender, now receiving, to have re-armed before anything keys back at it. g_ctlb_route_t0 is where the current run
 * began: the key bracket's bound for a run that never ends (ctlb_key_begin). */
#define CTLB_RX_QUIET_MS 300u
static volatile uint32_t g_ctlb_route_t0;
static ctlb_bulk_rx g_bulk_rx = { .cur = CTLB_BULK_CUR_NONE };
static void ctlb_route_stamp(void)
{
    const uint32_t now = k_ticks ? k_ticks : 1u;
    if (!g_ctlb_route_tk || (uint32_t)(now - g_ctlb_route_tk) >= CTLB_RX_QUIET_MS) g_ctlb_route_t0 = now;
    g_ctlb_route_tk = now;
}

/* ── The receive log (#145): what reached this radio, over by over, and what became of each message ──────────────────
 * A control message can die at any layer between the air and its handler: the chip passes no burst up (no sync — not
 * listening, or another channel, colour code or slot), the bursts are refused for their slot, the header is lost and the
 * blocks stray, the message is replaced before it completes, the stash is full, or it completes and delivery refuses it.
 * The counters sum every layer since boot and cannot say which message died where, nor whether this radio was deaf right
 * after its own transmission — which reads in them exactly like RF loss (HW 2026-12-06: a joiner heard none of the
 * master's CONFIRMs while it waited, then two once it had given up). This log says it per over and per message, beside
 * this radio's own overs. Entries:
 *   OVER  one received over: every 0x77 burst (any class) and carrier event (0x0C/0x0D), until RXO_GAP_MS passes quiet
 *   MSG   a completed message, and what delivery made of it (pairing frame / authentic / refused)
 *   LOST  a message a new header replaced before it completed
 *   TX    this radio's own data over (ctlb_tx_over): how long, and its un-key and re-arm
 * Written from whichever thread reads the SCT (always under g_bus) and from the console thread: IRQs off per write.
 * Recording stops RXO_HOLD_MS after a pairing ends (rxo_hold), so traffic after it cannot push the exchange out of the
 * ring; a new pairing restarts it (rxo_reset), and so does `ctl rxlog reset` (a measurement outside a pairing). `ctl
 * rxlog` and `pair` print it (rxo_print, ctl_msg.inc.c). */
enum { RXO_OVER = 1, RXO_MSG, RXO_LOST, RXO_TX };
#include "rxolog.h"   /* the event classes: one definition for its three feeders */
#define RXO_N       48u
#define RXO_GAP_MS 500u               /* a quiet gap this long ends an over: slots are 60 ms, two overs are >= ~0.5 s apart */
#define RXO_HOLD_MS 20000u
typedef struct { uint16_t t; uint8_t ev; uint8_t v[11]; } rxo_ent;   /* t: k_ticks / 64 ms (wraps at ~70 min); 14 B */
static rxo_ent  g_rxo[RXO_N];
static uint16_t g_rxo_n;             /* entries written since the last reset; the newest is at (n - 1) % RXO_N */
static struct { uint8_t open; uint32_t t0, last; uint8_t c[RXO_T_N]; } g_rxo_cur;   /* the over being received */
static uint32_t g_rxo_stop;          /* k_ticks after which nothing is recorded (0 = recording) */
static int  rxo_on(void) { return !g_rxo_stop || (int32_t)(k_ticks - g_rxo_stop) < 0; }
static rxo_ent *rxo_slot_(uint32_t tk, uint8_t ev)   /* IRQs off */
{
    rxo_ent *e = &g_rxo[g_rxo_n % RXO_N];
    unsigned i;
    g_rxo_n++;
    e->t = (uint16_t)(tk >> 6); e->ev = ev;
    for (i = 0; i < sizeof e->v; i++) e->v[i] = 0u;
    return e;
}
static uint8_t rxo_sat(uint32_t x) { return (uint8_t)(x > 255u ? 255u : x); }
static void rxo_close_(void)                         /* IRQs off: the over being received becomes an entry */
{
    rxo_ent *e;
    unsigned i;
    if (!g_rxo_cur.open) return;
    g_rxo_cur.open = 0u;
    e = rxo_slot_(g_rxo_cur.t0, RXO_OVER);
    e->v[0] = rxo_sat((uint32_t)(g_rxo_cur.last - g_rxo_cur.t0) >> 6);
    for (i = 0; i < RXO_T_N; i++) e->v[1u + i] = g_rxo_cur.c[i];
    /* an over that brought bursts but no header: `sct tape rxbad` freezes on it (sct.inc.c) */
    if (g_rxo_cur.c[RXO_T_LC] >= 3u && !g_rxo_cur.c[RXO_T_HDR]) tape_note_rxbad();   /* R-C3: CTLBRX_MUTS 7 */
}
/* the air is active now: an 0x77 burst (lc77_note, before any filter), a slot refusal, or a carrier event (cd_new_event) */
static void rxo_touch(uint8_t what)
{
    uint32_t pm, now;
    if (!rxo_on() || what >= RXO_T_N) return;
    pm = mon_irq_save(); now = k_ticks;
    if (g_rxo_cur.open && (uint32_t)(now - g_rxo_cur.last) > RXO_GAP_MS) rxo_close_();   /* R-C3: CTLBRX_MUTS 3 */
    if (!g_rxo_cur.open) { unsigned i; g_rxo_cur.open = 1u; g_rxo_cur.t0 = now; for (i = 0; i < RXO_T_N; i++) g_rxo_cur.c[i] = 0u; }
    g_rxo_cur.last = now;
    if (g_rxo_cur.c[what] < 255u) g_rxo_cur.c[what]++;
    mon_irq_restore(pm);
}
/* what the router did with a burst of the over being received (counted only inside one: lc77_note touched it first) */
static void rxo_count(uint8_t what)
{
    uint32_t pm;
    /* not once the log holds: an over still open when the hold began would otherwise keep counting for good */
    if (!rxo_on()) return;                                    /* R-C3: CTLBRX_MUTS 6 */
    pm = mon_irq_save();
    if (g_rxo_cur.open && what < RXO_T_N && g_rxo_cur.c[what] < 255u) g_rxo_cur.c[what]++;
    mon_irq_restore(pm);
}
/* the router's burst, by class: a data header or block, and whether the chip flagged it failed */
static void rxo_class(uint8_t fp)
{
    const ctlb_class c = ctlb_classify(fp, 0);
    if (c == CTLB_C_HEADER) rxo_count(RXO_T_HDR); else if (c == CTLB_C_BLOCK) rxo_count(RXO_T_BLK);
    if (c != CTLB_C_OTHER && (fp & CTLB_FP_FAILED)) rxo_count(RXO_T_FLAG);
}
/* a completed message (ctlm_deliver): returns its entry's index for rxo_verdict, or RXO_N when not recording */
enum { RXO_V_PAIR = 1, RXO_V_OK, RXO_V_REFUSED };
static unsigned rxo_msg(const uint8_t *buf, unsigned len, uint32_t src, uint8_t rows, uint8_t par, uint32_t hdr_tk,
                        uint8_t how)
{
    uint32_t pm; rxo_ent *e; unsigned k;
    if (!rxo_on()) return RXO_N;
    pm = mon_irq_save();
    k = g_rxo_n % RXO_N;
    e = rxo_slot_(k_ticks, RXO_MSG);
    e->v[0] = len ? buf[0] : 0u; e->v[1] = rxo_sat(len); e->v[2] = (uint8_t)src; e->v[3] = rows; e->v[4] = par;   /* its k data rows; 1 = parity rows rebuilt it */
    e->v[6] = rxo_sat((uint32_t)(k_ticks - hdr_tk) >> 6);     /* its header's arrival -> delivery, 64 ms units */
    e->v[7] = how;                                             /* #165: opened by its header, by an expectation, or a retry */
    mon_irq_restore(pm);
    return k;
}
static void rxo_verdict(unsigned k, uint8_t v)
{
    if (k < RXO_N && g_rxo[k].ev == RXO_MSG) g_rxo[k].v[5] = v;
}
/* a message replaced by a new header before it completed (the pump) */
static void rxo_lost(uint8_t got, uint8_t want, uint32_t src, uint16_t seen)
{
    uint32_t pm; rxo_ent *e;
    if (!rxo_on()) return;
    pm = mon_irq_save();
    e = rxo_slot_(k_ticks, RXO_LOST);
    e->v[0] = got; e->v[1] = want; e->v[2] = (uint8_t)src; e->v[3] = (uint8_t)seen; e->v[4] = (uint8_t)(seen >> 8);
    mon_irq_restore(pm);
}
/* this radio's own data over (ctlb_tx_over): it ends any over being received; t0 = when it began */
static void rxo_tx(uint32_t t0, uint8_t type, unsigned sent, unsigned want, uint16_t key_ms, uint16_t unkey_ms, uint16_t rearm_ms)
{
    uint32_t pm; rxo_ent *e;
    if (!rxo_on()) return;
    pm = mon_irq_save();
    rxo_close_();
    e = rxo_slot_(t0, RXO_TX);
    e->v[0] = rxo_sat((uint32_t)(k_ticks - t0) >> 6); e->v[1] = type; e->v[2] = rxo_sat(sent); e->v[3] = rxo_sat(want);
    e->v[4] = rxo_sat(key_ms / 8u); e->v[5] = rxo_sat(unkey_ms / 8u); e->v[6] = rxo_sat(rearm_ms / 8u);
    mon_irq_restore(pm);
}
static void rxo_reset(void)
{
    uint32_t pm = mon_irq_save();
    g_rxo_n = 0u; g_rxo_cur.open = 0u; g_rxo_stop = 0u;
    mon_irq_restore(pm);
}
static void rxo_hold(void) { uint32_t s = k_ticks + RXO_HOLD_MS; g_rxo_stop = s ? s : 1u; }
static void ctlb_rx_route77(const uint8_t *b, int n)
{
    if (n < 2) return;
    rxo_class(b[1]);                                    /* the receive log (#145): what this burst is */
    /* Every data burst is stamped, a bulk segment's included (#138): the stamp is what the key bracket stands off, and a
     * v4 pairing over is a message followed by four bulk segments, ~13.6 s of data bursts in one key-down. Stamped only
     * after the bulk route, a bulk burst left no trace, so between segments the channel looked idle and a joiner keyed
     * its REPLY over the rest of the OFFER (S5, 2026-12-05). The two-band hold and the roger read the same stamp: a
     * bulk over is an over in progress, and a received data call, for both. */
#ifndef CTLB_FAULT_BULK_UNSTAMPED     /* R-C3: the old order (stamped after the bulk route) -> ctlbursttxhost FAILS */
    if (ctlb_classify(b[1], 0) != CTLB_C_OTHER) ctlb_route_stamp();
#endif
    /* a bulk segment (#129) is parked here, on this thread, and never reaches the stash (ctl_burst.inc.c, BULK RX);
     * b[2] is the DataLength byte, the body follows */
    if (ctlb_bulk_route(&g_bulk_rx, b[1], n > 3 ? b + 3 : b, n > 3 ? (unsigned)(n - 3) : 0u, k_ticks)) { rxo_count(RXO_T_BULK); return; }
    /* a data preamble names the message after it (#172): noted, never parked — the header still opens a message. Under
     * the IRQ guard, as the pump's read (ctlb_pre_of) is */
    if ((b[1] & 0x0Fu) == CTLB_FP_CSBK && n > 3) {
        const uint32_t pm = mon_irq_save();
        ctlb_pre_note(b + 3, (unsigned)(n - 3), k_ticks);   /* R-C3: CTLBRX_MUTS 9 */
        mon_irq_restore(pm);
    }
    if (ctlb_classify(b[1], 0) == CTLB_C_OTHER) return;
#ifdef CTLB_FAULT_BULK_UNSTAMPED
    ctlb_route_stamp();
#endif
    if (g_radio_rssi > g_ctlb_rx_rssi) g_ctlb_rx_rssi = g_radio_rssi;
    rssi_trace_burst();                                 /* when each burst arrived */
    { const uint16_t lost0 = (uint16_t)(g_cbstash_drop + g_cbstash_trunc);
      cbstash_push(b, n);
      if ((uint16_t)(g_cbstash_drop + g_cbstash_trunc) != lost0) rxo_count(RXO_T_DROP); }
}

static int cbstash_pop(uint8_t *fp, uint8_t *body, uint8_t *len)
{
    uint8_t s, n;
    if (g_cbstash_n == 0u) return 0;
    s = g_cbstash_r;
    *fp = g_cbstash_fp[s];
    g_cbstash_pop_tk = g_cbstash_tk[s];        /* arrival tick */
    g_cbstash_pop_0d = g_cbstash_0d[s];        /* end-of-call baseline */
    n = g_cbstash_len[s];
    if (n < 1u) { g_cbstash_r = (uint8_t)((g_cbstash_r + 1u) % CBSTASH_N); cbstash_n_add(-1); return 0; }
    *len = (uint8_t)(n - 1u);                 /* payload[0] is DataLength; the body follows */
    for (uint8_t i = 0; i < *len; i++) body[i] = g_cbstash[s][i + 1u];
    g_cbstash_r = (uint8_t)((g_cbstash_r + 1u) % CBSTASH_N);
    cbstash_n_add(-1);
    return 1;
}

/* ── the pump: drain the park into the reassembler ───────────────────────────────────────────────
 * Returns the number of messages completed this call (normally 0 or 1). The caller then reads
 * r->buf / ctlb_rx_len(r) and hands it to control.h's aesfh_*_open, which authenticates it. Rows are placed by their
 * CRC and position (transport v2, ctl_burst.inc.c), never by arrival order. */
static uint32_t g_ctlb_rx_msgs, g_ctlb_rx_notours;

/* Confirmed-data ARQ — the receive half's two outputs. Pure state: this unit never keys; ctlb_arq_service()
 * (ctl_burst_tx.inc.c) consumes both from the console thread.
 *  g_ctlb_resp_in   a Response header that arrived: the sender's ACK/NACK.
 *  g_ctlb_resp_due  a Response this radio owes: a confirmed message with A set, addressed individually (G/I=0),
 *                   completed. Stock answers at end-of-message.
 *                   Group messages are never answered here: stock's sender gives a group send a retry budget of
 *                   0, and several receivers ACKing one group message would collide on air. Individual messages
 *                   get ARQ; broadcasts stay group.
 *                   Whether it is addressed to this radio is checked by the consumer, which knows g_dmr_id. */
static ctlb_resp_evt g_ctlb_resp_in;                 /* dst/src as on the wire of the Response */
static ctlb_resp_evt g_ctlb_resp_due;                /* dst = whom this radio answers, src = whom it was for */
static uint8_t  g_ctlb_resp_due_sap;
static uint32_t g_ctlb_resp_rx, g_ctlb_resp_due_n;
/* Responses queue behind g_ctlb_resp_in. The pump does not stop at a Response (only at a completed message), so two
 * Responses drained in one pass — an ACK and a late duplicate, or ACKs from two peers — would overwrite one slot and the
 * first would be lost (its sender's message then resent 7.5 s later, or given up). Up to CTLB_RESP_Q wait here in
 * arrival order; ctlb_arq_service takes them all. A full queue is counted, never silent. */
#define CTLB_RESP_Q 4u
static ctlb_resp_evt g_ctlb_resp_q[CTLB_RESP_Q];
static uint8_t  g_ctlb_resp_qn;
static uint32_t g_ctlb_resp_lost;
static void ctlb_resp_arrive(const ctlb_resp_evt *e)
{
#ifdef CTLB_FAULT_RESP_OVERWRITE         /* R-C3: one slot, a later Response overwrites -> ctlbursttxhost FAILS */
    g_ctlb_resp_in = *e; return;
#endif
    if (!g_ctlb_resp_in.pend) g_ctlb_resp_in = *e;
    else if (g_ctlb_resp_qn < CTLB_RESP_Q) g_ctlb_resp_q[g_ctlb_resp_qn++] = *e;
    else g_ctlb_resp_lost++;
}
/* the next queued Response into g_ctlb_resp_in (it was just consumed); 1 if there was one */
static int ctlb_resp_next(void)
{
    unsigned i;
    if (g_ctlb_resp_in.pend || !g_ctlb_resp_qn) return 0;
    g_ctlb_resp_in = g_ctlb_resp_q[0];
    for (i = 1; i < g_ctlb_resp_qn; i++) g_ctlb_resp_q[i - 1] = g_ctlb_resp_q[i];
    g_ctlb_resp_qn--;
    return 1;
}
/* A completed message is only a candidate for an ACK. Reassembly completing proves nothing about the bytes: a message
 * that completed with a foreign block in it (late pairing traffic in the one reassembler), ACKed here and then refused
 * at the trust boundary, would leave its sender believing it delivered and never resending — the only way the ARQ
 * could lose a message. Stock decides its Response from its own validation of the message (the status is set before it
 * answers). Here that is the CMAC: ctlm_deliver() promotes this candidate to g_ctlb_resp_due only if the message
 * authenticates (a replay-refused duplicate still does — its sender must hear an ACK or it resends forever). */
static ctlb_resp_evt g_ctlb_resp_cand;
static uint8_t  g_ctlb_resp_cand_sap;
static uint32_t g_ctlb_resp_withheld;                /* candidates dropped because the CMAC failed */

/* CTLB_FP_FAILED (ctl_burst.inc.c): headers carrying it are refused (as stock); blocks are accepted (as stock) and
 * recorded. */
static uint32_t g_ctlb_rx_hdr_flagged;               /* headers refused for bit 6 */
static unsigned ctlb_rx_pump(ctlb_rx *r)
{
    uint8_t fp, body[CBSTASH_PAY], len, blen;
    unsigned done = 0;
    while (cbstash_pop(&fp, body, &len)) {
        blen = 0;
        switch (ctlb_classify(fp, &blen)) {
        case CTLB_C_HEADER:
            /* A header the SCT flagged failed (FP bit 6) is refused — stock tests bit 6 first and, if set, only notes
             * a status and returns: no Response and no data-header handling, so a corrupt header neither starts a
             * message nor answers an ARQ. */
            if (fp & CTLB_FP_FAILED) { g_ctlb_rx_hdr_flagged++; break; }
            if (len >= CTLB_HDR_LEN && (body[0] & 0x0Fu) == CTLB_DPF_RESPONSE) {   /* a Response */
                ctlb_resp_evt e; e.pend = 1;
                if (ctlb_resp_parse(body, &e.dst, &e.src, &e.cls, &e.typ)) {
                    e.ns = (uint8_t)(body[9] & 7u);          /* which message this Response answers */
                    ctlb_resp_arrive(&e); g_ctlb_resp_rx++; }
                break;
            }
            /* v2 (#146): a header names an identity — a new message, or a retry of the one held (its rows add up) */
            { const uint8_t held0 = r->held, k0 = r->k, sheld0 = g_ctlb_v2_shelf.held, sk0 = g_ctlb_v2_shelf.k;
              const uint32_t src0 = r->src, ssrc0 = g_ctlb_v2_shelf.src;
              const uint16_t lost0 = r->n_lost, put0 = r->n_shelved;
              /* the burst's ARRIVAL is the identity's time (its hold is measured from when its rows came) */
              const int hv = len >= CTLB_HDR_LEN ? ctlb_v2_rx_header(r, body, g_cbstash_pop_tk) : 0;
              if (hv) {
                  g_ctlb_rx_hdr_tk = g_cbstash_pop_tk;   /* the header's arrival tick */
                  /* the receive log: a part-built message dropped. S3: one shelved is not lost — when the header shelved
                   * the slot's message, what was lost is the one the shelf held */
                  if (r->n_lost != lost0) {
                      if (r->n_shelved != put0) rxo_lost(sheld0, sk0, ssrc0, 0u);
                      else rxo_lost(held0, k0, src0, 0u);
                  }
              } }
            break;
        case CTLB_C_BLOCK:
            /* v2 (#146): a block is kept only where its CRC checks against the identity held (the SCT's bit 6 is no
             * verdict); the k-th distinct row completes the message, rebuilt from parity rows where data rows were lost */
            if (blen == CTLB_BLK_LEN && len >= CTLB_BLK_LEN) {
                const uint16_t open0 = (uint16_t)(r->n_nohdr + r->n_again + r->n_pre);
                const int full = ctlb_v2_rx_block(r, body, g_cbstash_pop_tk);
                /* #165: a message this row opened with no header arrived with this row: its ACK's budget runs from here,
                 * not from the last header heard (ctlb_resp_decide), which may be another message's, long gone */
                if ((uint16_t)(r->n_nohdr + r->n_again + r->n_pre) != open0) g_ctlb_rx_hdr_tk = g_cbstash_pop_tk;
                if (full && ctlb_rx_complete(r)) {
                    done++; g_ctlb_rx_msgs++;
                    g_ctlb_rx_msg_0d = g_cbstash_pop_0d;     /* the end-of-call baseline of this message */
                    if (r->resp && !r->group) {              /* an ACK may be owed — once authenticated */
                        g_ctlb_resp_cand.pend = 1;
                        g_ctlb_resp_cand.dst = r->src; g_ctlb_resp_cand.src = r->dst;
                        g_ctlb_resp_cand.cls = CTLB_RESP_ACK_CLS; g_ctlb_resp_cand.typ = CTLB_RESP_ACK_TYP;
                        g_ctlb_resp_cand.ns = r->ns;         /* echo the sender's N(S) */
                        g_ctlb_resp_cand_sap = r->sap;
                    }
                    /* Stop at a completed message. Draining on, a header parked behind it would start another message
                     * in the slot whose rows ARE this message's bytes (r->buf) before the caller delivered it, and
                     * overwrite its ACK candidate. The rest stays parked for the next pump, after this one is
                     * delivered. */
                    return done;
                }
            }
            break;
        default:
            g_ctlb_rx_notours++;              /* voice / LC / terminator / CSBK — not ours */
            break;
        }
    }
    return done;
}

/* The trust boundary's verdict on the message just completed: promote its ACK candidate to owed only if it
 * authenticated; otherwise withhold it (no ACK -> the sender's 7.5 s ARQ resends a clean copy). */
static uint8_t  g_ctlb_resp_just;                    /* this message's verdict promoted an ACK (ctlb_resp_refuse may take it back) */
static uint32_t g_ctlb_resp_refused;                 /* owed ACKs taken back: authentic, but its handler refused the content */
static uint8_t  g_ctlb_resp_due_new;                 /* a new owed ACK replaced the one the TX service was timing */
static uint32_t g_ctlb_resp_due_tk;                  /* when the message that owes it arrived (its header's tick) */
static uint32_t g_ctlb_resp_expired;                 /* owed ACKs dropped: no end of call within the sender's ARQ budget */
static void ctlb_resp_decide(int authentic)
{
    g_ctlb_resp_just = 0;
    if (!g_ctlb_resp_cand.pend) return;
    g_ctlb_resp_cand.pend = 0;
    if (!authentic) { g_ctlb_resp_withheld++; return; }
    g_ctlb_resp_due = g_ctlb_resp_cand; g_ctlb_resp_due.pend = 1; g_ctlb_resp_due_0d = g_ctlb_rx_msg_0d;   /* + its end-of-call baseline */
    g_ctlb_resp_due_tk = g_ctlb_rx_hdr_tk;   /* the expiry runs from the arrival, as the sender's budget does */
    g_ctlb_resp_due_sap = g_ctlb_resp_cand_sap; g_ctlb_resp_due_n++; g_ctlb_resp_just = 1;
#ifndef CTLB_FAULT_DUE_BASELINE_STALE     /* R-C3: the TX service keeps timing the replaced ACK -> ctlbursttxhost FAILS */
    g_ctlb_resp_due_new = 1;              /* re-baseline: this ACK's end of call, not the one it overwrote */
#endif
}
/* Take back the ACK this message just earned — for a handler whose ACK is a promise about the content, not only about
 * the CMAC. ctlm_deliver() decides the ACK before the handlers run ("ACK only what authenticated"); the ACK itself is
 * keyed later, by the TX service, so until then it can still be withdrawn. Its one user is the pairing plan handover:
 * there the initiator commits on the ACK, so an ACK for a plan the joiner then refused would split the pair (initiator:
 * new key + master; joiner: timed out and undid). Withheld, the initiator's ARQ gives up and it undoes too. Only the
 * current message's ACK — never an older one still waiting to be keyed. */
static void ctlb_resp_refuse(void)
{
    if (!g_ctlb_resp_just) return;
    g_ctlb_resp_just = 0;
#ifndef CTLB_FAULT_REFUSE_NOOP            /* R-C3: the refusal keeps the ACK owed -> ctlmsghost t_refuse FAILS */
    g_ctlb_resp_due.pend = 0; g_ctlb_resp_due_n--;
#endif
    g_ctlb_resp_refused++;
}

/* ── the service entry point ─────────────────────────────────────────────────────────────────────
 * One reassembler instance and one call for the idle loop. Kept here rather than exposing g_ctlb_rx
 * to main.c: the caller should not be able to reach into reassembly state, only to run it. */
static ctlb_rx g_ctlb_rx;

/* Returns 1 when a complete control message is waiting in g_ctlb_rx.buf (length ctlb_rx_len()).
 * The caller hands it to control.h's aesfh_*_open, which authenticates and replay-checks it —
 * nothing here trusts a received message; this layer only reassembles bytes. */
/* The gap between this pump and the one before it (k_ticks): a message delivered after a long gap waited on its
 * caller's loop, not on the air. Read by time sync's per-stage stamps (ctl_pump_gap). And who had the CPU in that gap:
 * the kernel's per-thread dispatch ticks (g_disp_tk: console, service, idle, other) across it — a gap the service
 * filled starved this pump; one the console filled was its own work. */
static uint32_t g_ctlb_pump_last, g_ctlb_pump_gap, g_ctlb_pump_tk0[4], g_ctlb_pump_tk[4];
static uint32_t ctl_pump_gap(void) { return g_ctlb_pump_gap; }
/* when the header of the message being delivered arrived (k_ticks; 0 = unknown) — time sync's T1/T3 */
static uint32_t ctl_msg_hdr_tick(void) { return g_ctlb_rx_hdr_tk; }
static uint32_t ctl_pump_gap_tk(unsigned th) { return th < 4u ? g_ctlb_pump_tk[th] : 0u; }
static int ctlb_service(void)
{
    uint32_t now = k_ticks;
    g_ctlb_pump_gap = now - g_ctlb_pump_last; g_ctlb_pump_last = now;
    for (unsigned k = 0; k < 4u; k++) { uint32_t t = g_disp_tk[k]; g_ctlb_pump_tk[k] = t - g_ctlb_pump_tk0[k]; g_ctlb_pump_tk0[k] = t; }
    con_sec_snap();                                   /* and which console call those ticks went to */
    return ctlb_rx_pump(&g_ctlb_rx) > 0u;
}

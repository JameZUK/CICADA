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
 * ── Block order comes from the wire (confirmed data's DBSN)
 * ctlb_rx_block (ctl_burst.inc.c) places each block by its DBSN; arrival order is advisory only. A mis-assembly
 * still cannot pass the CMAC. */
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
static void ctlb_rx_route77(const uint8_t *b, int n)
{
    if (n < 2) return;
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
    if (ctlb_bulk_route(&g_bulk_rx, b[1], n > 3 ? b + 3 : b, n > 3 ? (unsigned)(n - 3) : 0u, k_ticks)) return;
    if (ctlb_classify(b[1], 0) == CTLB_C_OTHER) return;
#ifdef CTLB_FAULT_BULK_UNSTAMPED
    ctlb_route_stamp();
#endif
    if (g_radio_rssi > g_ctlb_rx_rssi) g_ctlb_rx_rssi = g_radio_rssi;
    rssi_trace_burst();                                 /* when each burst arrived */
    cbstash_push(b, n);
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
 * r->buf / ctlb_rx_len(r) and hands it to control.h's aesfh_*_open, which authenticates it.
 *
 * `blk_idx` counts arrivals within the current message — see the block-order note above. */
static uint8_t g_ctlb_blk_idx;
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
            if (len >= CTLB_HDR_LEN && ctlb_rx_header(r, body)) { g_ctlb_blk_idx = 0; g_ctlb_rx_hdr_tk = g_cbstash_pop_tk; }   /* the header's arrival tick */
            break;
        case CTLB_C_BLOCK:
            if (blen == CTLB_BLK_LEN && len >= CTLB_BLK_LEN) {
                uint16_t seen_before = r->seen;
                int complete = ctlb_rx_block(r, body, g_ctlb_blk_idx);
                if (fp & CTLB_FP_FAILED) {                   /* accepted like stock — but recorded */
                    r->flagged = (uint16_t)(r->flagged | (uint16_t)(r->seen & (uint16_t)~seen_before));
                }
                if (complete) {
                    done++; g_ctlb_rx_msgs++;
                    g_ctlb_rx_msg_0d = g_cbstash_pop_0d;     /* the end-of-call baseline of this message */
                    if (r->resp_req && !r->group) {          /* an ACK may be owed — once authenticated */
                        g_ctlb_resp_cand.pend = 1;
                        g_ctlb_resp_cand.dst = r->src; g_ctlb_resp_cand.src = r->dst;
                        g_ctlb_resp_cand.cls = CTLB_RESP_ACK_CLS; g_ctlb_resp_cand.typ = CTLB_RESP_ACK_TYP;
                        g_ctlb_resp_cand.ns = r->ns;         /* echo the sender's N(S) */
                        g_ctlb_resp_cand_sap = r->sap;
                    }
                    /* Stop at a completed message. Draining on, a header parked behind it would reset `r`
                     * (ctlb_rx_header: want/seen/src/ns) before the caller delivered — the message lost (a CMAC
                     * reject at the wrong length) and its ACK candidate overwritten. The rest stays parked for
                     * the next pump, after this one is delivered. */
                    g_ctlb_blk_idx++;
                    return done;
                }
                g_ctlb_blk_idx++;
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

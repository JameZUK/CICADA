/* ctl_burst_tx.inc.c — airs a control message as DMR data bursts: the part that transmits, plus the confirmed-data ARQ
 * and the key bracket every background control over uses.
 *
 * Note: must be included after ctl_burst.inc.c (framing), sct.inc.c (sct_send) and mode_dmr.inc.c
 *   (DMR_DRIVER) — it is glue over all three and owns none of their logic.
 * Threads: everything that keys runs on the console thread (the idle tick, the console listen loop, a console
 *   command), never on t_service: its stack cannot carry the data-call TX chain.
 *
 * ── Why this is a separate unit from ctl_burst.inc.c
 * ctl_burst.inc.c is pure: framing, segmentation, reassembly, no devices, fully host-tested. The
 * moment a function can key the PA it stops being pure, and mixing the two would make the framing
 * untestable and the keying invisible. So: framing there, emission here.
 *
 * ── Two levels, and only the outer one may key
 *   ctlb_tx_bursts()  airs preambles + header + blocks. Assumes TX is already keyed. No PA authority —
 *                     it cannot key, cannot un-key, and is safe to call from a keyed context only.
 *   ctlb_tx_over()    the full over: rearm -> data_key -> bursts -> tx_unkey -> rx_leave -> rearm (as dmr_over).
 * Splitting them means the burst loop can be reasoned about and tested without a PA in the picture,
 * and there is exactly one function in the tree that turns the transmitter on for a control message.
 *
 * ── The emission is small and bounded, by construction
 * A message is at most CTLB_PREAMBLES (5) preambles + one header + CTLB_V2_BLOCKS(CTLB_V2_MAXK) (14) blocks =
 * 20 bursts (transport v2, #146). There is no loop here that can run longer than that: the block count comes from
 * ctlb_v2_blocks() on a length this function has already bounded, and the preamble count is a
 * constant. That matters because the radios are not in the room.
 *
 * ── The train is stock's data call, not "the message, as fast as possible"
 * Measured: header + 3 blocks straight after key-up, 748 ms of hot PA, the SCT accepted every burst (naks 0) and
 * clocked 14 RF_TIMING edges — and the receiver's demodulator registered nothing, not a carrier event. The stock D878
 * firmware's packet-data transmitter queues five preamble CSBKs before the header, then the blocks, and hands the SCT
 * the next burst only on its ready-for-next (`20 43`, status bit 0x400). Without the preambles the header reaches the
 * air before the receiver has acquired anything to decode it with. So the train is  5 x preamble -> header -> blocks,
 * in that order, one burst per slot.
 *
 * ── Pacing: already the SCT's, through the ACK — measured, not designed
 * There is no 60 ms timer here and there must not be one. The SCT withholds its ACK to a 0x43 write
 * until it has taken the burst, so sct_send_burst_43's drain returns once per slot: the arm table's
 * three LC bursts measure 46/59/60 ms apart (arm_table.inc.c) against stock's +42/+60/+60.
 * `ctl stat` prints the per-burst ms of the last train so this claim is re-measured on every send;
 * a train that shows single-digit gaps has lost its pacing and the receiver will show it too.
 *
 * ── Send-and-return, like stock — and through the driver, not around it
 * The actual bus write is sct_send_burst_43() in sct.inc.c. This file makes zero direct device
 * calls, which is what check_raw_writes.py's ratchet is for: `sct_send` must not spread outside the
 * driver layer, and a transport is a consumer of the SCT, not an owner of it.
 * Stock's own writer ends in a dispatch with timeout 0 — it waits for nothing. This keeps the ACK drain because the
 * every-write-is-checked rule wants it (R-C1), and a control message is not in the voice cadence where that wait
 * was measured to starve the relay. */
#define MON_UNIT_CTLBURSTTX 1
#include "txpower.h"   /* the five levels (Very Low..Turbo) */

#ifndef MON_UNIT_CTLBURST
#error "ctl_burst_tx.inc.c must be included AFTER ctl_burst.inc.c"
#endif

#define CTLB_TX_TYPE 0x05u          /* the SCT command type dtx_terminate uses for a 0x43 burst */

static uint32_t g_ctlb_tx_msgs, g_ctlb_tx_bursts, g_ctlb_tx_naks, g_ctlb_tx_aborts, g_ctlb_tx_refused;
/* 1 while a control over is keyed from outside a console command (ctlb_key_begin: ctl_xch jobs, the ARQ,
 * band-plan adverts) — i.e. a background over nobody at the console asked for. */
static volatile uint8_t g_ctlb_keying = 0;
static uint8_t  g_ctlb_latch0 = 0;          /* the abort latch as the background over began */
/* What may stop an over. A background over (a reply, an ARQ ACK, a band-plan advert) is not stopped by console
 * keystrokes and never reads the console: reading one console byte per burst (ESC/q/Q/^C/^D aborts, anything else is
 * consumed and thrown away) let a bench teardown's ESCs abort a time-sync reply in flight — a reply has one try, so an
 * abort is no reply at all (measured: 3 of 9 replies lost that way). What still stops a background over: the PA
 * key-down cap (keydown_check -> rf_tx_off) and the abort latch rising during this over — which, with no console read,
 * only the power-off supervisor can do. A stale abort from an earlier command is ignored. An over keyed by a console
 * command (`ctl send`, pairing/Radio Check typed at the console) keeps the console's stop.
 * The rule lives in io_abort_requested() itself — the chokepoint every helper inside an over also calls (io.inc.c). */
static int ctlb_stop_requested(void)
{
    return io_abort_requested();
}
static uint32_t g_ctlb_resp_tx;   /* Responses (ACKs) aired */

/* The last train, timed. One entry per burst: ms from the previous burst's ACK (the first entry
 * is ms from the start of ctlb_tx_bursts). `ctl stat` prints it. This is the instrument that says
 * whether the SCT paced us at the slot rate (~60 ms per entry) or took the whole train in a few ms
 * — the two are indistinguishable from the counters above and mean opposite things on the air.
 * k_ticks is the kernel's 1 ms tick; it runs through a blocking console command, and 1 ms is plenty
 * against a 60 ms slot. */
#define CTLB_TRAIN_MAX (CTLB_PREAMBLES + 1u + CTLB_V2_BLOCKS(CTLB_V2_MAXK) + 1u)   /* a v2 airing (#146); +1 = the trailing terminator */
static uint8_t  g_ctlb_t_ms[CTLB_TRAIN_MAX];   /* per-burst gap, ms, capped at 255 */
static uint8_t  g_ctlb_t_n;                    /* entries valid in g_ctlb_t_ms */
static uint16_t g_ctlb_t_key_ms, g_ctlb_t_unkey_ms;   /* enter+tx_key / tx_unkey+leave, ms */
static uint16_t g_ctlb_t_rearm_ms;                    /* the post-over RX re-arm, ms */
static uint32_t g_ctlb_t_unkey_tick, g_ctlb_t_armed_tick;   /* ARQ timeline: last over's un-key / armed k_ticks */

/* Air ONE burst. Returns 1 if the SCT accepted it. */
static int ctlb_tx_one(uint8_t fp, const uint8_t *body, uint8_t len, const char *tag, uint32_t *t_prev)
{
    uint8_t f[3 + 32];
    unsigned n = ctlb_burst(f, fp, body, len);
    int ok;
    g_ctlb_tx_bursts++;
    ok = sct_send_burst_43(CTLB_TX_TYPE, f, (uint32_t)n, tag);
    {   /* time it whether or not it was accepted — a NAK's gap is evidence too */
        uint32_t now = k_ticks, dt = now - *t_prev; *t_prev = now;
        if (g_ctlb_t_n < CTLB_TRAIN_MAX) g_ctlb_t_ms[g_ctlb_t_n++] = (uint8_t)(dt > 255u ? 255u : dt);
    }
    if (!ok) { g_ctlb_tx_naks++; return 0; }
    return 1;
}

/* One data message's header and blocks: the control message's airing (its blocks prebuilt, `rows`), or segment `seg`
 * of a bulk tail. Returns the bursts aired; *whole = 1 only when every one went out. */
static int ctlb_tx_data_msg(const uint8_t hdr[CTLB_HDR_LEN], const uint8_t (*rows)[CTLB_BLK_LEN], unsigned nb,
                            const ctlb_bulk_tail *bt, unsigned seg, uint32_t *t_prev, int *whole)
{
    uint8_t blk[CTLB_BLK_LEN];
    unsigned i;
    int sent = 0;
    *whole = 0;
    if (!ctlb_tx_one(CTLB_FP_HEADER, hdr, CTLB_HDR_LEN, "ctlbh", t_prev)) return sent;
    sent++;
    for (i = 0; i < nb; i++) {
        if (ctlb_stop_requested()) { g_ctlb_tx_aborts++; return sent; }   /* a console stop still wins */
        if (bt) ctlb_bulk_block_fill(blk, bt, seg, i);      /* a bulk segment: self-checked units */
        else    { unsigned j; for (j = 0; j < CTLB_BLK_LEN; j++) blk[j] = rows[i][j]; }   /* a v2 row (#146) */
        if (!ctlb_tx_one(CTLB_FP_RATE12, blk, CTLB_BLK_LEN, "ctlbb", t_prev)) return sent;
        sent++;
        wdt_kick();
    }
    *whole = 1;
    return sent;
}

/* Air preambles + header + blocks (+ a bulk tail's segments). Note: assumes TX is already keyed — this function cannot
 * key or un-key. Returns the number of bursts aired, or -1 if the message was refused before anything went out. */
static int ctlb_tx_bursts(const uint8_t *msg, unsigned len, uint32_t dst, uint32_t src, int group, uint8_t ns,
                          const ctlb_bulk_tail *bt, unsigned air)
{
    uint8_t hdr[CTLB_HDR_LEN], pre[CTLB_CSBK_LEN], rows[CTLB_V2_BLOCKS(CTLB_V2_MAXK)][CTLB_BLK_LEN];
    unsigned nb = 0u, first, i, s;
    int sent = 0, whole = 1;
    uint32_t t_prev = k_ticks;
    g_ctlb_t_n = 0;

    /* The length guard is unreachable-defensive: a fault injection that removes it changes nothing — for every input,
     * including the arithmetic overflow at len near 2^32, ctlb_v2_blocks() returns 0 for a length past
     * CTLB_V2_MAXK rows and the guard below refuses first. Kept because it states the contract where a reader looks for it; the `nb` guard is
     * the one that bites. A bulk tail (#129) may stand alone (len 0: the `ctl bulk` measurement) or follow the message
     * (the hybrid pairing's frame + its ML-KEM key or ciphertext). */
    if (bt && (bt->len == 0u || bt->len > CTLB_BULK_MAX || !bt->data)) { g_ctlb_tx_refused++; return -1; }
    if ((len == 0u && !bt) || len > CTLB_MAX_MSG) { g_ctlb_tx_refused++; return -1; }
    if (len) {   /* transport v2 (#146): this airing's rows, built before anything airs (the parity is computed here) */
        nb = ctlb_v2_blocks(rows, msg, len, src, ns, air);
        if (nb == 0u) { g_ctlb_tx_refused++; return -1; }                   /* ← the real bound */
    }
    /* what the preambles announce: the data message that follows them (the control message, else bulk segment 0) */
    first = len ? nb : ctlb_blocks_for(ctlb_bulk_seg_len(bt->len, 0u));

    /* the preambles — stock's count, stock's bytes, stock's decrementing to-follow (see the
     * unit header and ctl_burst.inc.c). Preamble i says (CTLB_PREAMBLES - i) + first bursts follow:
     * the remaining preambles, the header, the blocks. */
    for (i = 0; i < CTLB_PREAMBLES; i++) {
        if (ctlb_stop_requested()) { g_ctlb_tx_aborts++; return sent; }
        ctlb_preamble_build(pre, dst, src, (uint8_t)((CTLB_PREAMBLES - i) + first), group);
        if (!ctlb_tx_one(CTLB_FP_CSBK, pre, CTLB_CSBK_LEN, "ctlbp", &t_prev)) return sent;
        sent++;
        wdt_kick();
    }

    if (len) {
        ctlb_v2_hdr_build(hdr, dst, src, (len + CTLB_BULK_UNIT - 1u) / CTLB_BULK_UNIT, ns, group, 1);   /* SAP 10, N(S) */
        sent += ctlb_tx_data_msg(hdr, (const uint8_t (*)[CTLB_BLK_LEN])rows, nb, 0, 0u, &t_prev, &whole);
    }
    /* the bulk tail: each segment one more data message in the same over (ctl_burst.inc.c, BULK) */
    for (s = 0; whole && bt && s < CTLB_BULK_NSEG(bt->len); s++) {
        unsigned sl = ctlb_bulk_seg_len(bt->len, s);
        ctlb_bulk_hdr_build(hdr, dst, src, sl, s, group);
        sent += ctlb_tx_data_msg(hdr, 0, ctlb_blocks_for(sl), bt, s, &t_prev, &whole);
    }

    /* The terminator — stock's data call queues one at un-key. The SCT's ready-ACK for a burst means "hand me the
     * next", not "done modulating this one" — the baseband is double-buffered. So un-keying straight after the last
     * block cuts the PA while the SCT is still airing that block's tail, corrupting its last ~4 bytes on the air:
     * short `ctl` messages survive because their tail is padding the CMAC does not cover, but a fixed-length pairing
     * frame puts its checksum's last byte exactly there and every offer was rejected (measured: 43 of 45 bytes intact,
     * the last one wrong). One trailing burst holds the PA hot one more slot so the last real block finishes
     * modulating; the terminator itself becomes the sacrificial last burst. The RX classifies FP 0x02 as CTLB_C_OTHER
     * and ignores it — and by then the message is already complete (reassembly finishes on the last block) — so it
     * cannot disturb delivery. Content is stock's own terminator-with-LC via the one builder the voice path uses
     * (hw_burst_build/HW_OP_TERM); its LC addressing is immaterial here since the RX drops the whole burst. Not counted
     * in `sent` (it is a drain burst, not a message burst, so ctlb_tx_over's sent==want stays exact); only aired when
     * every block went out. */
    if (whole && !ctlb_stop_requested()) {
        uint8_t term[3 + 16];
        int tn = hw_burst_build(HW_OP_TERM, term);   /* {0x43, 0x02, 0x09, LC[9]} = 12 B, FP 0x02 */
        if (tn > 3) (void)ctlb_tx_one(CTLB_T_TERM, term + 3, (uint8_t)(tn - 3), "ctlbt", &t_prev);
    }
    return sent;
}

/* ── The only function here that keys the transmitter ─────────────────────────────────────────────
 * One control message, start to finish. Refuses outright if a call is already up rather than keying
 * over the top of it. Returns 1 only when every burst went out.
 *
 * Note: un-key and leave run on every exit path, including a refused or partial send. A control message
 * that fails halfway must still leave the PA off — that is the one property this function cannot
 * get wrong. */
/* A Response train: the same 5 preambles (stock pushes the codeplug count, floored at 5, then the Response), the
 * 10-byte Response header, then the drain terminator for the same double-buffered-SCT reason as a data message (see
 * ctlb_tx_bursts). Assumes TX is already keyed. */
static int ctlb_tx_resp_bursts(const ctlb_resp_evt *r, uint8_t sap)
{
    uint8_t hdr[CTLB_HDR_LEN], pre[CTLB_CSBK_LEN];
    unsigned i; int sent = 0;
    uint32_t t_prev = k_ticks;
    g_ctlb_t_n = 0;
    for (i = 0; i < CTLB_PREAMBLES; i++) {
        if (ctlb_stop_requested()) { g_ctlb_tx_aborts++; return sent; }
        ctlb_preamble_build(pre, r->dst, r->src, (uint8_t)(CTLB_PREAMBLES - i), 0);   /* individual */
        if (!ctlb_tx_one(CTLB_FP_CSBK, pre, CTLB_CSBK_LEN, "ctlrp", &t_prev)) return sent;
        sent++;
        wdt_kick();
    }
    ctlb_resp_build(hdr, r->dst, r->src, sap, r->cls, r->typ, r->ns);   /* echo N(S) */
    if (!ctlb_tx_one(CTLB_FP_HEADER, hdr, CTLB_HDR_LEN, "ctlrh", &t_prev)) return sent;
    sent++;
    if (!ctlb_stop_requested()) {
        uint8_t term[3 + 16];
        int tn = hw_burst_build(HW_OP_TERM, term);
        if (tn > 3) (void)ctlb_tx_one(CTLB_T_TERM, term + 3, (uint8_t)(tn - 3), "ctlrt", &t_prev);
    }
    return sent;
}

/* A data message (resp == 0) or a Response (resp != 0) — one keyed over, so there is still exactly one
 * function in this unit that turns the transmitter on. */
static int ctlb_tx_over(const uint8_t *msg, unsigned len, uint32_t dst, uint32_t src, int group,
                        const ctlb_resp_evt *resp, uint8_t sap, uint8_t ns, uint8_t pl1, const ctlb_bulk_tail *bt,
                        uint8_t air)   /* which airing of this message: a retry carries fresh parity rows (#146) */
{
    engine_ctx c;
    unsigned want;
    int sent;
    uint32_t ov_t0;                  /* when this over began, for the receive log */

    if (g_tx_active)                 { g_ctlb_tx_refused++; return 0; }   /* never key over a live over */
    /* nor over a received call — the rule ctlb_key_begin applies, here at the chokepoint every send passes, so the
     * console's `ctl send`, `pb advert` and `plan advert|push` (which hold dispatch's bus, not the bracket) do not key
     * on top of an incoming call. For the bracketed callers it is a no-op. */
#ifndef CTLB_FAULT_KEYS_OVER_RX_CALL      /* R-C3: a console send keys over a received call -> ctlbursttxhost FAILS */
    if (radio_rx_call_active())      { g_ctlb_tx_refused++; return 0; }
#endif
    /* nor outside DMR: the over's entry / data key / post-over re-arm each mon_set_mode(MODE_DMR), so a Plan Advert, an
     * ARQ resend, Radio Check or Sync Now pressed in FM would key a DMR burst on the FM channel and leave the radio in
     * DMR — FM receive dead, and the next PTT keying DMR voice. The bracket (ctlb_key_begin) defers outside DMR, so the
     * bracketed callers keep their work due; this refusal stays for the console's sends. Any mode but DMR, as the
     * button's radio_over refuses. */
#ifndef CTLB_FAULT_KEYS_IN_ANALOG      /* R-C3 */
    if (g_mode != MODE_DMR)          { g_ctlb_tx_refused++; return 0; }
#endif
#ifndef CTLB_FAULT_HIST_NO_TYPE                /* R-C3: the type column stays stale -> ctlbursttxhost FAILS */
    g_data_key_type = resp ? 0xFFu : (len ? msg[0] : 0u);                 /* the data-key history's TYPE column */
#endif
    if (resp) want = CTLB_PREAMBLES + 1u;                                  /* preambles + Response header */
    else {
        if ((len == 0u && !bt) || len > CTLB_MAX_MSG) { g_ctlb_tx_refused++; return 0; }
        if (bt && (bt->len == 0u || bt->len > CTLB_BULK_MAX || !bt->data || !bt->par)) { g_ctlb_tx_refused++; return 0; }
        want = CTLB_PREAMBLES + (len ? 1u + CTLB_V2_BLOCKS((len + CTLB_BULK_UNIT - 1u) / CTLB_BULK_UNIT) : 0u)   /* + header + rows */
             + ctlb_bulk_bursts(bt);                                       /* + each bulk segment's header + blocks */
    }

    /* Air the burst on the net's current channel, not wherever the radio was parked. This path runs
     * enter -> tx_key -> bursts -> unkey -> leave and never touches the voice relay loop, so fh_hop_tick
     * (mode_dmr.inc.c) never fires on it; g_cur_khz is "whatever channel the radio last happened to be on", while a
     * boot-armed receiver follows the time-locked schedule (measured: the receiver hopped, the sender did not, and the
     * receiver parked 0 bursts).
     *
     * fh_net_khz_at() is the same derivation the voice path uses — state = f(root_seed, time), pure
     * arithmetic on the shared clock — so a receiver holding the same seed and time is already there.
     * Nothing is signalled and no rendezvous channel is burned.
     *
     * It returns 0 when FH is not armed, and then g_cur_khz is kept: inert on a non-hopping channel.
     * Note: one channel for the whole message, computed once here. A message is at most 14 bursts
     *   (~0.85 s at the slot rate) — inside the 8 s dwell (FH_ACQ_S) — so a dwell edge lands
     *   mid-train in roughly one send in ten (0.85/8, sends uniform in time); such a send is lost
     *   (the receiver hops away from its tail), never mis-delivered — reassembly wants every block
     *   and the control layer's CMAC rejects anything short. Callers that need delivery retry. If the
     *   dwell is ever shortened below the train length this must move inside ctlb_tx_bursts and the
     *   receiver's reassembly would have to survive a mid-message hop.
     *   ⚠ A BULK tail (#129) breaks that bound: 160 blocks are ~10 s of bursts, longer than the dwell, so on a hopping
     *   channel the receiver would hop away from most trains. Bulk is aired only where the channel holds still: the
     *   pairing's rendezvous park (net_active_khz below) and the `ctl bulk` measurement on a fixed channel. Hybrid
     *   pairing (S3) must keep it there.
     * enter()/tx_key() tune through rf_tune/hw_apply, which refuse a cross-band target on their own terms: this chooses
     *   the channel, it does not bypass that. */
    /* via net_active_khz: pairing outranks the FH schedule here. A joiner that aired its pairing REPLY on its own FH
     * schedule channel while the initiator listened on the rendezvous left the initiator deaf (rx=0) and the pair half
     * completed — the "drifting copies" hazard mode_dmr.inc.c warns about, with pairing as the third plane. */
    c.cc = (uint8_t)(g_dmr_cc & 0x0fu); c.khz = net_active_khz(g_cur_khz); c.enc = 0;
    ov_t0 = k_ticks;
    c.nonce = 0u; c.hold_ms = 0u;
    c.pl1 = pl1;                     /* 0 = the radio's power setting; 1..5 = this over at Very Low..Turbo */

    /* Key a data call, not a voice call. DMR_DRIVER.tx_key is the voice arm (dmr_tx_arm: PROCESS_MODE=0x02 relay +
     * VOCODER + the voice-LC group), which opens a voice call and frames the data-type 0x43 bursts as voice: the SCT
     * aired the train, slot-paced, and the far end never synced it. data_key runs dmr_data_arm — stock's lean data
     * keydown (WM=2 + DMR_CC + call-slot + the TX modulator setup the RX-armed enter lacks), no voice-relay machinery.
     * See mode_dmr.inc.c. */
    /* The pre-key arm is the tail too. A full entry here costs ~2.2 s per over (the demod-front reload) before a single
     * burst airs. What data_key needs is the RX-armed hunt state, and dmr_drv_rearm() produces exactly that from the
     * arm tail (+ the RX tune) while the SCT still holds its channel setup, falling back to the full entry when it does
     * not (R-R7). */
    { uint32_t t0 = k_ticks;
      { const uint32_t pr0 = g_pair_park_restored;
        dmr_drv_rearm(&c);                   /* rx-ctx-prekey: the data over's own arm (enc 0); RX re-arms via dmr_rx_ctx after */
        /* a park that ended inside that arm restored home: the over keys where the radio now is, not on the rendezvous
         * c.khz was derived for (lost — the peer went home too — and the re-arm below would then pin it there) */
#ifndef CTLB_FAULT_STALE_PARK_KHZ     /* R-C3 */
        if (g_pair_park_restored != pr0) c.khz = net_active_khz(g_cur_khz);
#endif
      }
      DMR_DRIVER.data_key(&c);
      g_ctlb_t_key_ms = (uint16_t)(k_ticks - t0); }
    /* a key rf_tx_carrier refused (band / battery) airs no bursts: sent = 0 is the caller's failure path */
    sent = !g_tx_active ? 0 : resp ? ctlb_tx_resp_bursts(resp, sap) : ctlb_tx_bursts(msg, len, dst, src, group, ns, bt, air);
    /* One un-key — the voice over's sequence (dmr_over: tx_unkey -> rx_leave -> rearm), and stock's data un-key (let
     * the queue drain so the terminator airs, then drop WORK_MODE once). tx_unkey() followed by DMR_DRIVER.leave() would
     * run hw_leave_dmr_tx twice: the second leave's terminator is written after WORK_MODE is already idle and the SCT
     * NAKs it (`O 05/43 0209..` -> `I 05/43 05`), plus its vocoder settle — 658 ms of un-key, exactly the window a
     * Radio Check PONG arrives in (every Low-power loss measured was the PONG landing while the pinger was un-keying). */
    { uint32_t t0 = k_ticks;
      DMR_DRIVER.tx_unkey(&c);
      g_ctlb_t_unkey_ms = (uint16_t)(k_ticks - t0); }
    /* Hand back an RX-armed radio — dmr_over's own re-arm (leave-then-enter), and stock's: after a data call or a
     * Response it converges to RX idle. Without it the radio is left un-armed until the keep-armed service gets round
     * to it — and keep-armed stands off a console listen entirely (g_radio_cmd_owns): measured, a receiver that aired
     * its ACK inside a listen was deaf to every resend, and a sender re-armed only later missed the peer's ACK arriving
     * ~0.5-1 s after its message in 5/5. The ARQ's whole premise is that both ends are listening the moment an over
     * ends. */
    { uint32_t t0 = k_ticks;
      g_ctlb_t_unkey_tick = t0;              /* timeline: PA off, not yet armed */
      dmr_drv_rx_leave();
      /* Re-arm as a receiver, not with the data over's context. `c` is this over's TX context (enc = 0: data bursts are
       * never voice-encrypted); re-arming RX with it would leave the decrypt gate off, and every encrypted voice call
       * after a control message would be played as ciphertext (a tone). dmr_rx_ctx, same net channel. */
      { engine_ctx rc = dmr_rx_ctx(c.khz);
        dmr_drv_rearm(&rc); }                /* re-arm RX on the same (net) channel — the arm tail,
                                              * not the 2 s channel entry (mode_dmr.inc.c dmr_drv_rearm) */
      g_ctlb_t_armed_tick = k_ticks;
      g_ctlb_t_rearm_ms = (uint16_t)(k_ticks - t0); }
    /* the receive log (#145): this radio's own over, beside what it hears, so deaf-after-its-own-transmission shows */
    rxo_tx(ov_t0, g_data_key_type, sent > 0 ? (unsigned)sent : 0u, want, g_ctlb_t_key_ms, g_ctlb_t_unkey_ms, g_ctlb_t_rearm_ms);

    if (sent == (int)want) { if (resp) g_ctlb_resp_tx++; else g_ctlb_tx_msgs++; return 1; }
    return 0;
}

/* stock's N(S) send counter: steps 0..7 for every new data message header. */
static uint8_t g_ctlb_ns;
static uint8_t ctlb_next_ns(void) { uint8_t n = (uint8_t)(g_ctlb_ns & 7u); g_ctlb_ns = (uint8_t)((n + 1u) & 7u); return n; }

/* Data-burst TX power. A data burst keyed at the user's voice Tx Power (rf_apc_eff, pl1 = 0) is wrong: on a close link
 * even Low overloads the far receiver, and a data message — every block perfect or nothing — is the first thing to
 * fail. So data bursts have their own policy:
 *   AUTO (default)  the first try at Very Low, one level up per retry (Radio Check's ramp, the time-sync re-ask, ARQ
 *                   resends). What cannot climb:
 *                     a one-shot broadcast (plan advert, roster, call setup) -> Low, so its range does not
 *                       shrink (ctlb_level_oneshot);
 *                     a reply mirrors what reached it: a PONG / TIMERESP is keyed at the level its request
 *                       carries; an ARQ ACK — whose stock data header has no room for a level — starts at
 *                       Very Low and climbs one level each time the same message arrives again (a resend
 *                       means the sender did not hear the last ACK) — ctlb_ack_level.
 *   FIXED Very Low..Turbo  every data burst at that level, no ramp — for testing, and a user override.
 *   PAIRING rides the pairing ladder (txpower.h: fractions of Very Low) — side by side — whatever this says.
 * The bench cap (g_apc_cap / `rf apccap`) still clips underneath at the DAC. Note: "no reply -> step up" is the
 * wrong move when the peer is overloaded; the overload-aware step-down is Auto Power's job (ping_wire.inc.c). */
#define CTLB_PWR_AUTO 0u
static uint8_t g_ctlb_pwr = CTLB_PWR_AUTO;   /* 0 = AUTO; 1..5 = FIXED level+1 (Very Low..Turbo). `ctl pwr`; session-only */
/* The power level (0..4 = Very Low..Turbo, txpower.h) for try number `step` (0 = first) under the current policy. */
static int pair_low_power(void);   /* pair_wire.inc.c (later): pairing traffic (the exchange + the joiner's linger) */
static uint8_t pair_rung_base(void);   /* pair_wire.inc.c: where this radio's pairing ladder stands (ACKs + handover continue it) */
static void pair_heard_at(uint8_t pos); /* pair_wire.inc.c: a pairing message's try at ladder position `pos` was ACKed — hold it */
#ifndef CTLB_FAULT_PAIR_FROM_ZERO      /* R-C3: the ACKs and the handover restart the ladder at 0 -> ctlbursttxhost FAILS */
#define CTLB_PAIR_BASE() pair_rung_base()
#else
#define CTLB_PAIR_BASE() 0u
#endif
static uint8_t ctlb_level_for(uint8_t step) { return pwr_ramp_level(g_ctlb_pwr, step); }

/* A one-shot send (no retry, nobody to mirror): Low under AUTO — Very Low would silently shrink a
 * broadcast's range — or the fixed level. */
static uint8_t ctlb_level_oneshot(void) { return g_ctlb_pwr ? ctlb_level_for(0) : PWR_LOW; }
/* The level for an ARQ ACK to (peer, ns). The first ACK for a message at Very Low (its sender's first
 * try is Very Low too); each further ACK for the same message — it was resent, so the last ACK was not heard —
 * one level higher, to Turbo. A fixed `ctl pwr` holds it. Note: N(S) is 3 bits: a new message whose N(S) equals
 * the last one ACKed to the same peer (8 of its messages later, with none ACKed between) starts one level up —
 * a louder ACK, never a lost one. */
static uint32_t g_ctlb_ack_peer;
static uint8_t  g_ctlb_ack_ns = 0xFFu, g_ctlb_ack_rep;
static uint8_t ctlb_ack_level(uint32_t peer, uint8_t ns)
{
    if (peer == g_ctlb_ack_peer && ns == g_ctlb_ack_ns) { if (g_ctlb_ack_rep < PWR_TURBO) g_ctlb_ack_rep++; }
    else { g_ctlb_ack_peer = peer; g_ctlb_ack_ns = ns; g_ctlb_ack_rep = 0; }
    return g_ctlb_pwr ? ctlb_level_for(0) : (uint8_t)(PWR_VLOW + g_ctlb_ack_rep);
}
/* The ACK's over-power code (engine_ctx.pl1). During a pairing the ACKs ride the pairing ladder (txpower.h) — the radios
 * are side by side, and a louder ACK only overloads the sender; otherwise the level above, +1. The ACK continues the
 * radio's ladder (pair_rung_base: the window its exchange was heard in), so a far joiner's ACKs do not start back under
 * the level that reached it. */
static uint8_t ctlb_ack_pl1(uint32_t peer, uint8_t ns)
{
    uint8_t l = ctlb_ack_level(peer, ns);      /* always: it keeps the per-message repeat count */
#ifndef CTLB_FAULT_PAIR_ACK_CLIMBS             /* R-C3: ACKs climb during pairing -> ctlbursttxhost FAILS */
    if (pair_low_power()) return pair_try_pl1(CTLB_PAIR_BASE(), g_ctlb_ack_rep);   /* from the window that was heard */
#endif
    return (uint8_t)(l + 1u);
}
static int ctlb_tx_message(const uint8_t *msg, unsigned len, uint32_t dst, uint32_t src, int group)
{ return ctlb_tx_over(msg, len, dst, src, group, 0, 0u, ctlb_next_ns(), (uint8_t)(ctlb_level_oneshot() + 1u), 0, 0u); }
/* A one-shot message aired twice (#176): the same bytes under the same N(S), the second airing carrying fresh parity rows
 * (ctlb_v2_row, airing 1) — never a copy of the first. A group send is unacknowledged, so the sender cannot know who lost
 * it. A receiver that held part of the first airing adds the second's rows to it, by its header's retry
 * (ctlb_v2_rx_header) or, that header lost, by the rows' CRC against the identity it holds, and decodes from the two
 * together. One that took the first does not act on the second (AESFH_RW_DUP when it decodes it); one that applied a
 * new plan seldom decodes it (2 of 17, 2026-12-12: it leaves the channel). Bench (61 Send to Net sends, 2026-12-11/12):
 * a member lost the chunk in 11 (rx 9, m2 2, m3 0); the one loss captured byte for byte held 5 of the 6 rows it needed.
 * Same level both times (ctlb_level_oneshot). Returns the first airing's verdict: the second is extra, not a condition. */
static int ctlb_tx_message_twice(const uint8_t *msg, unsigned len, uint32_t dst, uint32_t src, int group)
{
    const uint8_t ns = ctlb_next_ns(), pl1 = (uint8_t)(ctlb_level_oneshot() + 1u);
    if (!ctlb_tx_over(msg, len, dst, src, group, 0, 0u, ns, pl1, 0, 0u)) return 0;
#if defined(CTLB_FAULT_TWICE_NEW_NS)      /* R-C3: the second airing is a new message -> ctlbursttxhost t_twice FAILS */
    (void)ctlb_tx_over(msg, len, dst, src, group, 0, 0u, ctlb_next_ns(), pl1, 0, 1u);
#elif defined(CTLB_FAULT_TWICE_SAME_ROWS) /* R-C3: the second airing repeats the first's rows -> ctlbursttxhost t_twice FAILS */
    (void)ctlb_tx_over(msg, len, dst, src, group, 0, 0u, ns, pl1, 0, 0u);
#else
    (void)ctlb_tx_over(msg, len, dst, src, group, 0, 0u, ns, pl1, 0, 1u);
#endif
    return 1;
}
/* A retried control exchange is a ctl_xch job: the engine applies ctlb_level_for(try) itself (XCH_PWR_POLICY). */
/* The same over at an explicit power code (0 / level+1 / PL1_PAIR), bypassing the policy: the exchange engine's one
 * send — pairing (its ladder) and a Radio Check reply (it mirrors the level the PING says it was sent at). */
static int ctlb_tx_message_pl1(const uint8_t *msg, unsigned len, uint32_t dst, uint32_t src, int group, uint8_t pl1)
{ return ctlb_tx_over(msg, len, dst, src, group, 0, 0u, ctlb_next_ns(), pl1, 0, 0u); }
/* ... with a bulk tail aired after it in the same over (#129: the hybrid pairing's ML-KEM key or ciphertext) */
static int ctlb_tx_message_bulk(const uint8_t *msg, unsigned len, uint32_t dst, uint32_t src, int group, uint8_t pl1,
                                const struct ctlb_bulk_tail *bt)
{ return ctlb_tx_over(msg, len, dst, src, group, 0, 0u, ctlb_next_ns(), pl1, bt, 0u); }
/* ...with the message's OWN identity (#146 S3): a pairing frame's fixed N(S) (CTLB_NS_PAIR | its kind) and this airing's
 * index, so all its re-airs add rows to one message at the receiver, each airing fresh parity. The exchange engine's send
 * for a job with a fixed identity (xch_spec.pns); the two above draw a new N(S) per message. */
static int ctlb_tx_frame(const uint8_t *msg, unsigned len, uint32_t dst, uint32_t src, int group, uint8_t pl1,
                         const struct ctlb_bulk_tail *bt, uint8_t ns, uint8_t air)
{ return ctlb_tx_over(msg, len, dst, src, group, 0, 0u, ns, pl1, bt, air); }

/* ══ Confirmed-data ARQ — stock's loop ══════════════════════════════════════════════════════════════════════
 * What the stock firmware does:
 *   RECEIVER  answers a completed confirmed message with a Response header (ACK).
 *   SENDER    individual send: attempt budget 5, timer 75 x 100 ms = 7.5 s (the 100 ms block of its measured 10 ms
 *             tick). On expiry with no success, budget -1; 0 -> give up; else resend the same message and re-arm. An
 *             ACK ends it. No NACK arm was found: resends are timer-driven.
 *             Group sends get budget 0 — so ARQ is individual-only here too.
 * Warning: this keys the PA (a Response, a resend). It runs on the console thread only — the idle tick (main.c) and
 *   the console listen loop (dmr_listen) — never t_service, whose stack (4 KB, kernel.inc.c) cannot carry the
 *   data-call TX chain (it has rebooted the radio). One function, two callers (R-U1). */
#define CTLB_ARQ_ATTEMPTS  5u       /* stock: 5 attempts for an individual send */
#define CTLB_ARQ_RETRY_MS  7500u    /* stock: 75 in the 100 ms timer block */
#define CTLB_RESP_MAX_MS   (CTLB_ARQ_ATTEMPTS * CTLB_ARQ_RETRY_MS)   /* an owed ACK that outlives the sender's budget is dropped */

/* A message sent during pairing never climbs past the pairing level (the ladder's window, which climbs to the
 * channel's power while unanswered — txpower.h): the radios are side by side, so a resend that goes louder only deepens
 * the receiver overload that lost the first try (measured: a hop-plan handover that climbed Very Low -> Turbo over 8
 * resends had 7 copies refused as garbled). `upto` = the highest level a message may use (Very Low first, one step per
 * resend, held there); CTLB_UPTO_POLICY = the normal ramp. */
#define CTLB_UPTO_POLICY 0xFFu
#define CTLB_UPTO_PAIR   0xFEu   /* a pairing message (the hop-plan handover): the pairing ladder, never a level */
static uint8_t ctlb_arq_level(uint8_t upto, uint8_t step)
{
    uint8_t l;
    if (upto == CTLB_UPTO_POLICY) return ctlb_level_for(step);
    l = (uint8_t)(PWR_VLOW + step);
#ifdef CTLB_FAULT_ARQ_NO_CAP                 /* R-C3: ignore the ceiling -> ctlbursttxhost t_power FAILS */
    return l > PWR_TURBO ? PWR_TURBO : l;
#endif
    return l > upto ? upto : l;
}
/* The over-power code for try `step` of a message under ARQ: the pairing ladder for a pairing message, else
 * the capped level above, +1. */
static uint8_t ctlb_arq_pl1(uint8_t upto, uint8_t step)
{
#ifndef CTLB_FAULT_PAIR_ARQ_LEVEL            /* R-C3: the handover keyed at user levels -> ctlbursttxhost FAILS */
    if (upto == CTLB_UPTO_PAIR) return pair_try_pl1(CTLB_PAIR_BASE(), step);   /* from the window that was heard */
#endif
    return (uint8_t)(ctlb_arq_level(upto == CTLB_UPTO_PAIR ? PWR_LOW : upto, step) + 1u);
}
typedef struct {
    uint8_t  active, left, len, ns;   /* ns: this message's N(S) — kept across its resends, like stock */
    uint8_t  upto;                    /* its power ceiling (CTLB_UPTO_POLICY = the normal ramp) */
    uint8_t  pos;                     /* a pairing message: the ladder position its latest try keyed at (#165) */
    uint8_t  msg[CTLB_MAX_MSG];
    uint32_t dst, due_ms;
} ctlb_arq_t;
static ctlb_arq_t g_ctlb_arq;
/* The over-power code for try `step` of the message under ARQ; a pairing message's try also records its ladder position,
 * held on its ACK (#165). */
static uint8_t ctlb_arq_try_pl1(uint8_t step)
{
    if (g_ctlb_arq.upto == CTLB_UPTO_PAIR) g_ctlb_arq.pos = (uint8_t)pair_try_pos(CTLB_PAIR_BASE(), step);
    return ctlb_arq_pl1(g_ctlb_arq.upto, step);
}
/* One message under ARQ at a time, in order. Stock has one send slot (its SMS app sends the next
 * message only after the current one ends — ACK or give-up). A plan handover is several messages (advert,
 * then chunks) that must arrive in order — a chunk before its advert is dropped by the joiner — so the
 * next one waits here until the slot clears. Bounded; a full queue refuses (counted), never overwrites. */
#define CTLB_ARQ_QN 2u
static struct { uint8_t len, upto; uint8_t msg[CTLB_MAX_MSG]; uint32_t dst; } g_ctlb_arq_q[CTLB_ARQ_QN];
static uint8_t  g_ctlb_arq_qr, g_ctlb_arq_qn;
static uint32_t g_ctlb_arq_qfull;
static uint32_t g_ctlb_arq_sent, g_ctlb_arq_acked, g_ctlb_arq_resends, g_ctlb_arq_failed;
static uint32_t g_ctlb_resp_notours, g_ctlb_resp_other;
/* The ARQ timeline — instrumentation, printed by `ctl`. Each radio times against its own tick (no shared
 * clock). RECEIVER: ACK owed (first seen here) -> ACK keyed, and the ACK over. SENDER: the last over's un-key and
 * re-arm ends, so `ctl` can say whether the latest carrier (g_cd_0c_tick, voice.inc.c) came during the re-arm. */
static uint16_t g_ctlb_due_0d;   /* g_cd_0d_n when the ACK became owed: wait for it to move (end of call) */
static uint32_t g_ctlb_due_tick, g_ctlb_due2key_last, g_ctlb_due2key_min = 0xFFFFFFFFu, g_ctlb_due2key_max;
static uint32_t g_ctlb_ackover_ms;
static uint32_t g_ctlb_bracket_mode_deferred;   /* bracketed overs deferred outside DMR */
static uint32_t g_ctlb_ptt_held;                /* presses during which a control over was held (since boot) */
/* A data call being received is a call being received. The bracket's rule — stand off a keyed PA or a call being
 * received — needs more than radio_rx_call_active(), which is voice-delivery recency (mode_dmr.inc.c: stamped only by
 * a CHAN_D AMBE delivery). A data over delivers no AMBE, so every bracketed keyer — the ARQ's resends, the exchange jobs
 * (the pairing REPLY/CONFIRM, time sync, name adverts), the band-plan keyer — would key straight over an incoming data
 * call, and on a simplex channel a radio that keys is deaf: the sender's message is lost. Measured: with the joiner
 * idle 48/48 messages arrived; with its REPLY job airing over the handover (it never once saw the channel busy), 5 of
 * 21 tries, and two of six pairings lost. So the bracket also stands off an open RX transaction (radio_rx_trans_open:
 * 0x0c/0x10 -> 0x0d), which closes at the 0x0d, so an ACK owed at the asker's end of call is not delayed. A hold that
 * outlives CTLB_RXHOLD_MAX_MS is a transaction whose end was lost: the bracket keys anyway and counts it (R-C2) —
 * 2000 ms is > 2x a control message's over (5 preambles + header + 8 blocks + terminator = 15 bursts x 60 ms = 900 ms).
 * It is NOT the longest over any more: a v4 pairing over carries four bulk segments after its message (~13.6 s), and the
 * FSM does not promote at all in a data-only listen. A data over still arriving is held by its bursts instead (below,
 * CTLB_RXBURST_HOLD_MAX_MS), whatever the FSM saw. Stock refuses a TX request on a busy channel at PTT and has no
 * background keyers; this is a deliberate addition (R-R2).
 * CTLB_RXHOLD_MAX_MS (2000 ms) itself is defined in ctl_burst.inc.c: the pairing sizes its REPLY re-air gap from it. */
/* A DATA OVER STILL ARRIVING (#138): its bursts are the evidence. ctlb_rx_route77 stamps every data burst, a bulk
 * segment's included, and where the current run of them began (ctl_burst_rx.inc.c, CTLB_RX_QUIET_MS); the bracket
 * holds while the last one is less than CTLB_RX_QUIET_MS old. Without it, S5 (2026-12-05): the joiner finished the
 * initiator's key mid-OFFER, keyed its REPLY at once over the OFFER's remaining segment, and the initiator — still
 * transmitting — missed the REPLY's frame in every run; every pairing finished on the REPLY's second airing, ~15 s late.
 * A run longer than CTLB_RXBURST_HOLD_MAX_MS — longer than any over this firmware sends — is keyed anyway and counted
 * once (R-C2): a transmitter stuck on the channel must not silence this radio's background traffic for ever. */
#define CTLB_RXBURST_HOLD_MAX_MS 20000u
static uint32_t g_ctlb_burstheld, g_ctlb_burstheld_expired;   /* runs a keyer waited out / runs keyed at the bound */
static uint32_t g_ctlb_burstheld_run, g_ctlb_burstexp_run;    /* the run (its start stamp) each was counted for */
/* AN ACK DUE BACK (#168). Every try of a message under ARQ (its first send, each resend) is answered at the receiver's end
 * of call, so the answer is on its way as this radio un-keys, and not yet a burst it can see: measured, a radio keys its
 * ACK 0-0.33 s after the over it answers ends (n=104 ACKs, p99 0.32 s, 2026-12-10), and the ACK's own key-up is ~0.16 s
 * more before its first burst reaches the router. A keyer that fell due during the try keyed on the first free tick and
 * stepped on that ACK: a pairing CONFIRM re-air keyed 70 ms after a handover try, the joiner's ACK was lost, and a message
 * already delivered was tried again (2 of 22 re-keys, s_f165a/c). So for CTLB_ACK_WIN_MS after a try, while its message
 * is still unanswered, the bracket holds every keyer; the ACK ends the hold (the active flag drops), and once its bursts
 * arrive the burst hold above covers it. Stock's confirmed data waits for its response before sending anything else
 * (R-R6). 1 s covers the measured ~0.55 s with room for a slower end of call; the ARQ's own resend is 7.5 s away. */
#define CTLB_ACK_WIN_MS 1000u
static uint32_t g_ctlb_ackwin_tk;                     /* when the last try of the message under ARQ un-keyed (0 = none) */
static uint32_t g_ctlb_ackheld, g_ctlb_ackheld_win;   /* tries whose ACK window held a keyer / the window counted last */
static uint32_t g_ctlb_rxheld, g_ctlb_rxheld_expired;   /* holds begun by an open RX transaction / holds that reached the bound */
static uint32_t g_ctlb_rxhold_t0;
static uint8_t  g_ctlb_rxholding;                       /* 0 = none, 1 = holding, 2 = bound reached (keying allowed, counted once) */
/* The hold belongs to one transaction. Cleared only by a bracket call that saw the transaction closed, a keyer held by
 * data call A that stopped asking (rescheduled, given up) would leave the hold at 1 with A's start time, and the next
 * keyer to ask during data call B would find it "past the bound" at once and key over B. The hold records its
 * transaction's open stamp (radio_rx_trans_opened_ms) and a different one starts a new hold. */
static uint32_t g_ctlb_rxhold_tx;

/* The key bracket for a transmission started outside a console command (idle tick, listen loop): hold the
 * bus for the whole over, and stand off a keyed PA or a call being received. Shared by the ARQ and the band-plan keyer:
 * one implementation (P1). */
static int  ctlb_key_begin(void)
{
    /* The mode test first, without the bus: outside DMR every 1 ms tick would take g_bus once per deferred keyer for as
     * long as FM lasted (the console thread queued behind each). Re-checked under the lock below. Counted per entry, not
     * per tick. */
#if !defined(CTLB_FAULT_BRACKET_KEYS_IN_ANALOG) && !defined(CTLB_FAULT_MODE_UNDER_LOCK)     /* R-C3 */
    static uint8_t s_mode_held;
    if (g_mode != MODE_DMR) { if (!s_mode_held) { s_mode_held = 1u; g_ctlb_bracket_mode_deferred++; } return 0; }
    s_mode_held = 0u;
#endif
    /* The user's press wins: no control over keys while the front-panel PTT is held (a press waiting in the busy hold
     * or for the talk-permit tone is not keyed yet) — panel.inc.c ptt_holds_background, under Busy Hold. Without the
     * bus, as the mode test above: a held press is the user's, and the keyer must not queue behind the bus to learn it.
     * Counted per press. */
#ifndef CTLB_FAULT_KEYS_OVER_PTT     /* R-C3: ctlbursttxhost t_ptt_holds FAILS */
    { static uint8_t s_ptt_held;
      if (ptt_holds_background()) { if (!s_ptt_held) { s_ptt_held = 1u; g_ctlb_ptt_held++; } return 0; }
      s_ptt_held = 0u; }
#endif
    k_mutex_lock(&g_bus);
    if (g_tx_active || radio_rx_call_active()) { k_mutex_unlock(&g_bus); return 0; }
#ifndef CTLB_FAULT_KEYS_OVER_DATA     /* R-C3: the voice-only gate back -> ctlbursttxhost t_rx_data_holds FAILS */
    if (radio_rx_trans_open()) {
        const uint32_t tx = radio_rx_trans_opened_ms();
#ifndef CTLB_FAULT_HOLD_OUTLIVES_TRANS   /* R-C3: ctlbursttxhost t_rx_data_holds FAILS */
        if (g_ctlb_rxholding && g_ctlb_rxhold_tx != tx) g_ctlb_rxholding = 0u;   /* another transaction: a new hold */
#endif
        if (!g_ctlb_rxholding) { g_ctlb_rxholding = 1u; g_ctlb_rxhold_t0 = k_ticks; g_ctlb_rxhold_tx = tx; g_ctlb_rxheld++; }
        if (g_ctlb_rxholding == 1u) {
            if ((uint32_t)(k_ticks - g_ctlb_rxhold_t0) < CTLB_RXHOLD_MAX_MS) { k_mutex_unlock(&g_bus); return 0; }
            g_ctlb_rxholding = 2u; g_ctlb_rxheld_expired++;
        }
    } else g_ctlb_rxholding = 0u;
#endif
#ifndef CTLB_FAULT_KEYS_OVER_BURSTS     /* R-C3: the burst hold gone -> ctlbursttxhost t_rx_burst_holds FAILS */
    /* Read the last burst first, its run's start second: the RX service writes them in the other order
     * (ctlb_route_stamp), so a stamp landing between the two reads can only hide one burst for one tick — never pair a
     * fresh burst with a stale run start, which would read as a run past the bound and key at once. */
    { const uint32_t last = g_ctlb_route_tk, run = g_ctlb_route_t0;
      if (last && (uint32_t)(k_ticks - last) < CTLB_RX_QUIET_MS) {
          if ((uint32_t)(k_ticks - run) < CTLB_RXBURST_HOLD_MAX_MS) {
              if (g_ctlb_burstheld_run != run) { g_ctlb_burstheld_run = run; g_ctlb_burstheld++; }
              k_mutex_unlock(&g_bus); return 0;
          }
          if (g_ctlb_burstexp_run != run) { g_ctlb_burstexp_run = run; g_ctlb_burstheld_expired++; }
      } }
#endif
#ifndef CTLB_FAULT_KEYS_OVER_ACK      /* R-C3: the ACK window gone -> ctlbursttxhost t_ack_window FAILS */
    if (g_ctlb_arq.active && g_ctlb_ackwin_tk && (uint32_t)(k_ticks - g_ctlb_ackwin_tk) < CTLB_ACK_WIN_MS) {
        if (g_ctlb_ackheld_win != g_ctlb_ackwin_tk) { g_ctlb_ackheld_win = g_ctlb_ackwin_tk; g_ctlb_ackheld++; }
        k_mutex_unlock(&g_bus); return 0;
    }
#endif
    /* nor outside DMR: refused here, every bracketed caller keeps its work due — past this point it is spent */
#ifndef CTLB_FAULT_BRACKET_KEYS_IN_ANALOG     /* R-C3 */
    if (g_mode != MODE_DMR) {
#ifdef CTLB_FAULT_MODE_UNDER_LOCK     /* R-C3: the lock-held variant (bus taken, counted every tick) */
        g_ctlb_bracket_mode_deferred++;
#endif
        k_mutex_unlock(&g_bus); return 0; }
#endif
    g_ctlb_latch0 = (uint8_t)(io_abort_latched() ? 1u : 0u);   /* only a new latch may stop this over */
    g_ctlb_keying = 1;
    ctl_add('C', 0);                            /* timeline: a control over keys (did it land on a call's head?) */
    return 1;
}
static void ctlb_key_end(void) { g_ctlb_keying = 0; ctl_add('c', 0); k_mutex_unlock(&g_bus); }   /* timeline */

/* Send a control message individually to `dst` and hold it for stock's ARQ. The first attempt goes out
 * now, from the caller's context (a console command already holds the bus); resends and the give-up
 * belong to ctlb_arq_service(). A new send replaces any message still pending (stock has one send slot). */
/* A first key that failed is still a message under ARQ: it is resent at 7.5 s like an unACKed one, and its verdict is
 * the ARQ's (ACK or give-up). Returning the first over's result would let a handover whose advert's first key was
 * refused (a call landing, the PA guard) short-circuit `advert && push` — the chunks never queued — and be marked
 * FAILED while the advert went on resending; a later ACK would then complete an advert with no plan behind it. The
 * first-key failure is counted (g_ctlb_arq_first_fail), not returned. */
static uint32_t g_ctlb_arq_first_fail;
static int ctlb_arq_load_and_send(const uint8_t *msg, unsigned len, uint32_t dst, uint8_t upto)
{
    unsigned i;
    for (i = 0; i < len; i++) g_ctlb_arq.msg[i] = msg[i];
    g_ctlb_arq.len = (uint8_t)len; g_ctlb_arq.dst = dst; g_ctlb_arq.ns = ctlb_next_ns(); g_ctlb_arq.upto = upto;
    g_ctlb_arq.left = (uint8_t)CTLB_ARQ_ATTEMPTS; g_ctlb_arq.active = 1;
    g_ctlb_arq_sent++;
    g_ctlb_ackwin_tk = 0;                                   /* a new message: the last one's window is not its own (#168) */
    { int ok = ctlb_tx_over(msg, len, dst, g_dmr_id, 0, 0, 0u, g_ctlb_arq.ns,
                            ctlb_arq_try_pl1(0), 0, 0u);   /* first try: the first level (pairing ladder), airing 0 */
      g_ctlb_arq.due_ms = k_ticks + CTLB_ARQ_RETRY_MS;      /* stamped after the over, like stock's re-arm */
      if (ok) g_ctlb_ackwin_tk = k_ticks ? k_ticks : 1u;   /* its ACK is on the way: nothing keys over it (#168) */
#ifdef CTLB_FAULT_FIRST_FAIL_REFUSES     /* R-C3: the first over's result returned -> ctlbursttxhost FAILS */
      return ok; }
#else
      if (!ok) g_ctlb_arq_first_fail++;
      return 1; }
#endif
}

/* Returns 1 if the message is under ARQ (aired now, or its first key failed and it will be resent) or queued
 * behind the one under ARQ; 0 only if refused outright (bad length, queue full). */
static int ctlb_send_arq_upto(const uint8_t *msg, unsigned len, uint32_t dst, uint8_t upto)
{
    if (len == 0u || len > CTLB_MAX_MSG) { g_ctlb_tx_refused++; return 0; }
    if (!g_ctlb_arq.active) return ctlb_arq_load_and_send(msg, len, dst, upto);
    if (g_ctlb_arq_qn >= CTLB_ARQ_QN) { g_ctlb_arq_qfull++; return 0; }
    { uint8_t w = (uint8_t)((g_ctlb_arq_qr + g_ctlb_arq_qn) % CTLB_ARQ_QN); unsigned i;
      for (i = 0; i < len; i++) g_ctlb_arq_q[w].msg[i] = msg[i];
      g_ctlb_arq_q[w].len = (uint8_t)len; g_ctlb_arq_q[w].dst = dst; g_ctlb_arq_q[w].upto = upto; g_ctlb_arq_qn++; }
    return 1;
}
/* A pairing handover owns the ARQ while it runs: its verdict (bpw_pair_handover_state) reads the shared give-up counter
 * and the "slot clear" state, so another individual send in the middle could fail a good pairing (its own give-up) or
 * make the slot look clear (its ACK). Set by bandplan_wire's bpw_ho_set(); this policy wrapper is the entry for the
 * non-pairing senders (`ctl send <n> <dst>`). */
static uint8_t  g_ctlb_arq_excl = 0;
static uint32_t g_ctlb_arq_excl_refused = 0;
static int ctlb_send_arq(const uint8_t *msg, unsigned len, uint32_t dst)
{
    if (g_ctlb_arq_excl) { g_ctlb_arq_excl_refused++; return 0; }
    return ctlb_send_arq_upto(msg, len, dst, CTLB_UPTO_POLICY);
}

/* Drop the message under ARQ and everything queued behind it — a pairing that was cancelled or failed must not
 * go on airing a plan sealed under a key it has just given back (the joiner would adopt it and save: a split pair).
 * Counted, so `ctl` shows an abandoned handover rather than a silent one. */
static uint32_t g_ctlb_arq_aborted;
/* A give-up while the ARQ is a handover's (g_ctlb_arq_excl) holds the queue until its owner decides: pair_service does
 * not necessarily read the verdict on the next pass (PWZ_PLAN returns early while a call is up — it may write flash —
 * and after the call the ARQ service runs before pair_service in the loop), so the queued CFG chunk could air under the
 * new root after the advert had failed. Cleared by the owner's abort (or a new handover); while held the pairing report
 * shows held=1. */
static uint8_t  g_ctlb_arq_held;
static void ctlb_arq_abort(void)
{
    if (g_ctlb_arq.active || g_ctlb_arq_qn) g_ctlb_arq_aborted++;
    g_ctlb_arq.active = 0; g_ctlb_arq_qn = 0; g_ctlb_arq_qr = 0; g_ctlb_arq_held = 0;
}

/* Poll: consume an arrived Response, answer one we owe, and run the sender's retry timer. */
static void ctlb_arq_service(void)
{
    /* every Response that arrived, in order (ctlb_resp_next refills the slot from the queue) */
    while (g_ctlb_resp_in.pend) {
        ctlb_resp_evt e = g_ctlb_resp_in;
        g_ctlb_resp_in.pend = 0;
        (void)ctlb_resp_next();
        if (e.dst != g_dmr_id) g_ctlb_resp_notours++;
        /* An ACK completes the pending message only if it echoes that message's N(S). Stock does not
         * check (one message ever in flight); the in-order queue here can have a late ACK for message k arrive
         * while k+1 is pending, and crediting it would mark k+1 delivered when it never arrived. */
        else if (g_ctlb_arq.active && e.src == g_ctlb_arq.dst && e.cls == CTLB_RESP_ACK_CLS && e.ns == g_ctlb_arq.ns) {
            g_ctlb_arq.active = 0; g_ctlb_arq_acked++;
            /* A pairing message's ACK names the rung that reached the peer: the latest try's (an ACK comes back in about a
             * second, a resend 7.5 s after the try; a late ACK holds the louder rung, so the next message keys no quieter than
             * what was heard). Held, so the next message — the plan's next chunk — starts there, not back at the bottom of the
             * ladder (#165, HW 2026-12-10 s_f165c: the weaker sender's advert was ACKed at its 8/8 try after a lost 5/8 one in
             * 15 of 18 re-keys; its chunk went through first time 12/12 held, 5/7 when sent back at 5/8). */
#ifndef CTLB_FAULT_PAIR_ACK_NO_HOLD      /* R-C3: the next message starts back at the bottom -> ctlbursttxhost t_power FAILS */
            if (g_ctlb_arq.upto == CTLB_UPTO_PAIR) pair_heard_at(g_ctlb_arq.pos);
#endif
        }
        else g_ctlb_resp_other++;               /* NACK/SACK, or nothing pending: stock's resend is timer-driven */
    }
    if (g_ctlb_resp_due.pend) {
        /* first seen owed; baseline = the message's arrival, not now. And re-taken when a newer ACK replaced the one
         * being timed (ctlb_resp_decide overwrites g_ctlb_resp_due): keeping the old message's 0x0d count would key the
         * new ACK before its sender's call was over. */
        if (!g_ctlb_due_tick || g_ctlb_resp_due_new) {
            /* From the message's arrival, not from the first pass of this service: the service does not run during a
             * console command (other than a listen), so a long command would push the stamp back and an owed ACK could
             * outlive the sender's own ARQ budget — the N(S)-reuse false "delivered" CTLB_RESP_MAX_MS exists to stop. */
#ifndef CTLB_FAULT_DUE_FROM_SERVICE      /* R-C3: stamped at the first service pass -> ctlbursttxhost FAILS */
            g_ctlb_resp_due_new = 0; g_ctlb_due_tick = g_ctlb_resp_due_tk ? g_ctlb_resp_due_tk : (k_ticks ? k_ticks : 1u);
#else
            g_ctlb_resp_due_new = 0; g_ctlb_due_tick = k_ticks ? k_ticks : 1u;
#endif
            g_ctlb_due_0d = g_ctlb_resp_due_0d; }
        if (g_ctlb_resp_due.src != g_dmr_id) { g_ctlb_resp_due.pend = 0; g_ctlb_resp_notours++; g_ctlb_due_tick = 0; }
        /* An owed ACK expires with the sender's whole ARQ budget (stock's 5 x 7.5 s, below). Past it the sender has given
         * up, so the ACK can credit nothing it sent — except, N(S) being 3 bits, a later message that happens to reuse
         * this N(S): a false "delivered". Stock's receiver timeout is not known; this bound is derived from stock's
         * sender, a deliberate deviation (R-R2: purpose stated; host-proven by ctlbursttxhost). */
#ifndef CTLB_FAULT_DUE_NEVER_EXPIRES      /* R-C3: an owed ACK waits forever -> ctlbursttxhost FAILS */
        else if ((uint32_t)(k_ticks - g_ctlb_due_tick) > CTLB_RESP_MAX_MS) {
            g_ctlb_resp_due.pend = 0; g_ctlb_resp_expired++; g_ctlb_due_tick = 0; }
#endif
        /* Answer at end of call, as stock does. Stock's receiver responds from the end-of-message event, i.e. once the
         * sender's call is over. Answering the instant the last block reassembled (owed->key 0 ms) aired the ACK while
         * the sender was still airing its terminator and then re-arming (~2 s), i.e. inside the sender's re-arm, in
         * every run. The SCT's NEW_EVENT 0x0d (carrier lost) is the end-of-call edge (an RX call ends on it too): wait
         * for one to arrive after the ACK became owed. If the end of call is never seen, no ACK — the sender's 7.5 s
         * resend recovers, and the bound above drops an ACK older than the sender's whole budget. */
        else if (g_cd_0d_n == g_ctlb_due_0d) { /* call not over yet: wait */ }
        else if (ctlb_key_begin()) {
            ctlb_resp_evt r = g_ctlb_resp_due;
            uint32_t d = k_ticks - g_ctlb_due_tick, t0;
            g_ctlb_due2key_last = d;
            if (d < g_ctlb_due2key_min) g_ctlb_due2key_min = d;
            if (d > g_ctlb_due2key_max) g_ctlb_due2key_max = d;
            g_ctlb_due_tick = 0;
            g_ctlb_resp_due.pend = 0;
            t0 = k_ticks;
            (void)ctlb_tx_over(0, 0u, 0u, 0u, 0, &r, g_ctlb_resp_due_sap, 0u,
                               ctlb_ack_pl1(r.dst, r.ns), 0, 0u);   /* climbs per repeat (pairing ladder) */
            g_ctlb_ackover_ms = k_ticks - t0;
            ctlb_key_end();
        }                                       /* busy (a call still active / PA keyed): answer on the next pass */
    }
    int gave_up = 0;
    if (g_ctlb_arq.active && (int32_t)(k_ticks - g_ctlb_arq.due_ms) >= 0) {
        if (g_ctlb_arq.left <= 1u) { g_ctlb_arq.active = 0; g_ctlb_arq_failed++; gave_up = 1; }   /* stock: budget -> 0, give up */
        else if (ctlb_key_begin()) {
            g_ctlb_arq.left--; g_ctlb_arq_resends++; g_ctlb_ackwin_tk = 0;
            if (ctlb_tx_over(g_ctlb_arq.msg, g_ctlb_arq.len, g_ctlb_arq.dst, g_dmr_id, 0, 0, 0u,
                               g_ctlb_arq.ns,            /* the SAME N(S): stock rolls its counter back */
                               /* one level up per resend (left was just decremented: 1st resend = step 1) */
                               ctlb_arq_try_pl1((uint8_t)(CTLB_ARQ_ATTEMPTS - g_ctlb_arq.left)), 0,
                               /* its airing: resend n carries fresh parity rows (#146), the receiver adds them up */
                               (uint8_t)(CTLB_ARQ_ATTEMPTS - g_ctlb_arq.left)))
                g_ctlb_ackwin_tk = k_ticks ? k_ticks : 1u;   /* this try's ACK is on the way (#168) */
            g_ctlb_arq.due_ms = k_ticks + CTLB_ARQ_RETRY_MS;
            ctlb_key_end();
        }
    }
    /* the slot is clear (ACKed or given up): the next queued message, in order — but not in the pass that gave up.
     * Falling straight through, the next queued message would air before any owner could react: a pairing handover
     * whose advert's ACKs were all lost would air its CFG chunk under the new root, the joiner would adopt plan + key,
     * and only then would pair_service see the failure and undo the initiator — a split pair. pair_service runs
     * between ARQ passes in both loops, so one pass is enough for bpw_pair_handover_abort to purge the queue; any other
     * queue only waits one pass. */
#ifndef CTLB_FAULT_EXCL_GIVEUP_PROMOTES  /* R-C3: the handover's queue airs after its give-up -> ctlbursttxhost FAILS */
    if (gave_up && g_ctlb_arq_excl) g_ctlb_arq_held = 1u;
#endif
#ifdef CTLB_FAULT_GIVEUP_PROMOTES
    gave_up = 0;
#endif
    if (!gave_up && !g_ctlb_arq_held && !g_ctlb_arq.active && g_ctlb_arq_qn && ctlb_key_begin()) {
        uint8_t r = g_ctlb_arq_qr;
        g_ctlb_arq_qr = (uint8_t)((g_ctlb_arq_qr + 1u) % CTLB_ARQ_QN); g_ctlb_arq_qn--;
        (void)ctlb_arq_load_and_send(g_ctlb_arq_q[r].msg, g_ctlb_arq_q[r].len, g_ctlb_arq_q[r].dst, g_ctlb_arq_q[r].upto);
        ctlb_key_end();
    }
}

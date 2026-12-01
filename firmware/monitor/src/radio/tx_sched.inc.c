/* ============================================================================================
 *  tx_sched.inc.c — the scheduled burst producer (stock's model).
 *
 *  Its own unit so a host harness (schedhost.c) can drive it end to end: the firmware and the harness compile this
 *  same file, so what the harness checks is what ships.
 *
 *  The model: one ring of burst kinds, drained exactly one per slot, each kind built by its own builder and written by
 *  the one writer (field 0x43 + dispatch mode 4 = sct_send(0x05, ...)). Interfaces: hw_burst_push/pop/empty/clear (the
 *  ring), hw_burst_build() (the frame a kind emits, shared by hw_pump_one() in engine.inc.c and the host sim),
 *  hw_sched_hdr_group() (the call-start prologue) and the PI builders hw_build_pi_hdr/hw_build_pi_emb.
 *
 *  Included after voice_cmds.inc.c so dmr_get_lc()/g_tx_nonce/sct_send() are in scope; the PI config lives in
 *  engine.inc.c (later), so it is tentatively declared here. Runs on the TX path: the senders are fire-and-forget and
 *  never wait on the SCT inside the relay's 60 ms window; hw_tx_converge_cycle() takes g_bus itself.
 * ========================================================================================== */
static uint8_t  g_dmr_pi_alg;            /* fwd (tentative): defined in engine.inc.c */
static uint8_t  g_dmr_pi_keyid;
static uint32_t g_hw_tx_converges = 0;   /* per-superframe converge cycles this key-down */
/* Per-superframe converge depth: 0 = off (default), 1 = CC, 2 = CC + CALL_SLOT, 3 = + WORK_MODE (`hw cvg`).
 * Mid-call SCT writes on the relay path cost the relay, and the loss grows with the number of writes per superframe,
 * not with which write it is:
 *   writes/superframe   keyed    relayed   RX sub-frames
 *        0              8626 ms    143          423
 *        1              5156 ms     41           99
 *        3              4328 ms     32           63
 *        4              2202 ms     11          105
 * Stock affords several bursts per superframe because its slot events come from the SCT and its writer is
 * asynchronous; this sustain loop polls, so every write steals from the 60 ms relay window. At a stock receiver the
 * CC/CALL_SLOT re-assert buys nothing observable, and an 8.6 s call holds with no converge at all, so it ships off.
 * WORK_MODE = 0x02 is the call key on this path (there is no CALL_START field), so re-sending it mid-call disturbs a
 * call that is already up. */
static uint8_t g_hw_cvg_mode = 0u;       /* 0=off 1=CC 2=CC+CALLSLOT 3=+WORKMODE */
/* PI copies at call start (stock = 1). Read only by hw_sched_hdr_group*(), whose only caller is the `hw pisend`
 * console diagnostic (engine.inc.c): every live TX goes dmr_drv_tx_key -> ARM_TABLE(dmr_tx_arm) -> one
 * S_LC(HW_K_PI_HDR), a single PI header, as stock enqueues its PI-header kind exactly once per call. */
static uint8_t g_hw_pi_reps  = 3u;       /* PI copies at call start (stock = 1) */
/* Schedule the PI mid-call, per superframe (`hw schedpi`). Off: at a stock receiver the call-start prologue alone
 * puts the PI on air (7.0 PI per key either way); the per-superframe repeat only made this firmware's own receiver
 * parse more copies. */
static uint8_t g_hw_sched_pi = 0u;       /* schedule the PI mid-call per superframe */

/* ---- burst queue = stock's ring of burst kinds ------------------------------------------------
 * One ring, drained exactly one per slot; every kind is built by its own builder and handed to one writer (field 0x43
 * + dispatch mode 4 = sct_send(0x05, ...)). Sent inline instead, as two frames with a 10 ms sleep in the middle of the
 * voice relay's 60 ms window, the PI cost 65% of deliveries. Kinds whose code is a valid 0x43 op byte carry the call
 * LC; the 0xFx codes are not op bytes, they select a builder. */
/* The kind -> op-byte map. Note: two of the names are inverted against stock's meaning:
 *   stock kind 0xe    -> op 0x01   the repeated LC / filler burst   == HW_OP_HEADER
 *   stock kind 2/0x13 -> op 0x11   the voice header announce        == HW_OP_VOICE
 *   stock kind 0xf    -> op 0x02   the terminator                   == HW_OP_TERM
 * Each emitter builds `[op][09][9-byte LC]` for the single writer, and stock's call-start pump is `fp 01 01 01 11`:
 * three filler LC bursts, then the voice header. The names are kept because renaming touches legacy paths that cannot
 * be host-tested. Open: stock's per-superframe group is N x 0xe + PI + voice header (op 0x11); this schedules the PI
 * alone. Stock's kind 0xc is a CSBK-style preamble built from a different buffer; it is not on the encrypted-voice path
 * and no voice mechanism depends on it. */
enum { HW_OP_HEADER = 0x01, HW_OP_VOICE = 0x11, HW_OP_TERM = 0x02,
       HW_K_PI_HDR  = 0xF1,                    /* stock kind 0x24: PI header (alg/keyid/MI/addr)   */
       HW_K_PI_EMB  = 0xF2 };                  /* stock kind 0x25: embedded keyid:alg continuation */
#define HW_BURST_QSZ 16
static uint8_t g_hw_burst_q[HW_BURST_QSZ];
static uint32_t g_hw_burst_drops = 0;   /* enqueues refused by the full-ring guard */
static int g_hw_bq_head = 0, g_hw_bq_tail = 0;
/* Full-ring guard, as stock's enqueue has it: a full ring drops the newest entry rather than overwriting the oldest,
 * which is the one about to be sent. */
static void hw_burst_push(uint8_t op){
    int nt = (g_hw_bq_tail + 1) % HW_BURST_QSZ;
    if(nt == g_hw_bq_head){ g_hw_burst_drops++; return; }   /* full: drop the newest, keep the pending */
    g_hw_burst_q[g_hw_bq_tail] = op; g_hw_bq_tail = nt;
}
static uint8_t hw_burst_pop(void){ uint8_t op = g_hw_burst_q[g_hw_bq_head]; g_hw_bq_head = (g_hw_bq_head + 1) % HW_BURST_QSZ; return op; }
static int hw_burst_empty(void){ return g_hw_bq_head == g_hw_bq_tail; }
static void hw_burst_clear(void){ g_hw_bq_head = g_hw_bq_tail = 0; }

/* The PI is a queued kind, not an inline send. These are stock's PI header (kind 0x24) and PI embedded (kind 0x25)
 * builders; hw_pump_one() calls them when it pops the kind, so each PI burst goes out as the one 0x43 frame that slot
 * is allowed. The byte layout matches stock: alg&7 (|0x20 on a private call), 0x10 (MFID), keyid, MI[4], 3 address
 * bytes. */
static int hw_build_pi_hdr(uint8_t *f){
    uint8_t a = (uint8_t)(g_dmr_pi_alg & 7u), kid = (uint8_t)g_voice_key_slot;   /* key ID = slot mod 256 */
    {
      f[0]=0x43; f[1]=0x00; f[2]=10;                       /* burst 0x24: PI header */
      /* Byte 0 bit 5 is the individual-call flag, not a constant: stock builds alg&7|0x20 and keeps bit 5 only on an
       * individual call, so it airs 0x25 on a private call and 0x05 on a group call. The call type comes from the LC
       * this over airs (FLCO 0x03 = unit-to-unit), so the PI cannot disagree with it. Both receivers read alg as
       * byte & 7 (lc_pi.h, and stock), so this changes what is announced, not what decodes. */
      { uint8_t lc[9]; dmr_get_lc(lc);
#ifndef PI_FAULT_ALG_BIT5_CONST   /* fault injection (R-C3): bit 5 set on every call */
        f[3]=(uint8_t)(a | (((lc[0] & 0x3Fu) == 0x03u) ? 0x20u : 0x00u));
#else
        f[3]=(uint8_t)(a | 0x20u);
#endif
      }
      f[4]=0x10; f[5]=kid;
      /* The PI carries IV_0, the value the over is keyed from (g_vtx.nonce, set by aesfh_voice_tx_start_v3 from
       * v3_next_iv0()), so the receiver locks at the PI (crypto-core aesfh_voice_rx_pi_anchor) instead of
       * blind-acquiring for ~1 s at the head of every over. The MI must be the live value: a constant MI gives a
       * receiver that arms its decryptor from the PI the wrong IV. IV_0 is not secret — superframe 0's 18 in-band MI
       * nibbles already carry it — and the key stays derived from the shared seed.
       * Note: IV_0 == 0 is legitimate (role 0, over 0: the first over on a blank lease log). Do not treat it as "no
       * session"; the receiver's anchor would give up on that over. */
      { uint32_t n = g_vtx.nonce;   /* v3: the PI carries IV_0 */
        f[6]=(uint8_t)(n>>24); f[7]=(uint8_t)(n>>16); f[8]=(uint8_t)(n>>8); f[9]=(uint8_t)n; }
      { uint8_t lc[9]; dmr_get_lc(lc);                     /* stock copies 3 address bytes */
        f[10]=lc[3]; f[11]=lc[4]; f[12]=lc[5]; }           /* LC[3..5] = destination address */
    }
    return 13;
}
static int hw_build_pi_emb(uint8_t *f){
    uint8_t a = (uint8_t)(g_dmr_pi_alg & 7u), kid = (uint8_t)g_voice_key_slot;   /* key ID = slot mod 256 */
    f[0]=0x43; f[1]=0x1f; f[2]=2;                          /* burst 0x25: keyID:alg field */
    f[3]=(uint8_t)(kid >> 5); f[4]=(uint8_t)(((kid & 0x1fu) << 3) | a);
    return 5;
}
/* sched_send keeps the pre-send drain. sct_drain_frames routes rather than bins — field 0x01 goes to cdstash_push()
 * and chan_d_recv pops it back (`stash=`), everything else to sct_inbound_ctrl — so the drain costs time, not data.
 * g_sct_predrain_frames counts frames routed through the stash, not frames lost. */
static void sched_send(uint8_t type, const uint8_t *f, uint32_t n){
    uint8_t prev = g_sct_nodrain;
    sct_send(type, f, n);
    g_sct_nodrain = prev;
}

/* Per-cycle converge, from stock's per-superframe emitter, which does exactly four things in this order:
 *     converge: DMR_CC (0x77, when the CC is in play) + CALL_SLOT (0x6f)
 *     WORK_MODE = 2 (TX)
 *     schedule the burst group (whose prologue is the PI)
 *     drain one
 * CALL_SLOT's byte is dmr_tx_callslot() (0xC1 on TS1, 0xC2 on TS2; voice.inc.c). A literal 0x80 would re-assert slot
 * 0 over the key's value every superframe.
 * Not dmr_tx_cycle(): that cycle is the direct path's heartbeat, and its tail re-asserts PROCESS_MODE=0x82
 * (self-source) and CARRIER_READY. The encrypted relay needs PM to stay at 0x02, so this sends only the records stock's
 * per-superframe path emits and leaves PROCESS_MODE alone. Fire-and-forget under the bus mutex, as dmr_cycle_send (an
 * inline drain here desynced the 4FSK). Not wired at present: nothing calls it. */
__attribute__((unused))  /* kept: the per-cycle converge, not wired */ static void hw_tx_converge_cycle(uint8_t cc){
    if(!g_hw_cvg_mode) return;
    k_mutex_lock(&g_bus);
    { uint8_t f[4];
      f[0]=0x77; f[1]=cc;                        sched_send(0x05, f, 2); /* DMR_CC re-assert   */
      if(g_hw_cvg_mode >= 2u){
        f[0]=0x6F; f[1]=dmr_tx_callslot();      sched_send(0x05, f, 2); /* CALL_SLOT = the key's */
      }
      if(g_hw_cvg_mode >= 3u){
        f[0]=0x18; f[1]=0x02; f[2]=0; f[3]=0;    sched_send(0x05, f, 4); /* WORK_MODE = TX     */
      }
    }
    k_mutex_unlock(&g_bus);
    g_hw_tx_converges++;
}

/* Stock's prologue rule: if privacy is enabled, enqueue the PI header (0x24) and the PI embedded (0x25), then the
 * header kind. Stock calls it once per voice superframe for the whole call with no first-time latch (the PI every
 * ~360 ms), which makes the receiver's re-anchor on every PI idempotent: the transmitted MI is constant for the call.
 * `privacy` stands in for stock's field-0x1e privacy report.
 * One burst per superframe mid-call, not three: this sustain loop polls, so every scheduled burst costs time inside
 * the 60 ms relay window. With a 90 ms tick wait per burst the relay starved (RX sub-frames 420 -> 54); with no
 * spacing the SCT coalesced the bursts (relayed 165 -> 20). The loss tracks the number of bursts, and only the 0x24 PI
 * header re-anchors the receiver (0x25 parses alg/keyid/MI but does not), so mid-call schedules the 0x24 alone and
 * call start keeps stock's full group, where the preamble already owns the wire.
 * Note: g_hw_sched_pi gates the mid-call caller only (engine.inc.c). Testing it here would also silence the call-start
 * PI, the one the receiver depends on; the host sim checks this.
 * full: 0 = mid-call (the 0x24 alone), 1 = standalone group, 2 = call-start prologue — PI + embedded + repeats with no
 * trailing filler, because the caller appends stock's voice header (op 0x11) after it. */
static void hw_sched_hdr_group_n(int privacy, int full){
    if(privacy){
        hw_burst_push(HW_K_PI_HDR);                       /* the only kind that re-anchors the RX */
        if(full) hw_burst_push(HW_K_PI_EMB);
        if(full == 2)
            for(uint8_t k = 1; k < g_hw_pi_reps; k++) hw_burst_push(HW_K_PI_HDR);
    }
    if(full == 1) hw_burst_push(HW_OP_HEADER);
}
/* Call start: stock's full prologue once, then (reps-1) extra PI headers. Repeats are nearly free here: the header
 * preamble already owns the wire and the voice relay has not started. */
static void hw_sched_hdr_group(int privacy){
    hw_sched_hdr_group_n(privacy, 1);
    if(privacy)
        for(uint8_t k = 1; k < g_hw_pi_reps; k++) hw_burst_push(HW_K_PI_HDR);
}

/* One entry point for "the frame this kind emits": hw_pump_one() (engine.inc.c) pops a kind and calls this, and so
 * does the host sim, so the two cannot drift. Kinds whose code is a valid 0x43 op byte carry the call LC; the 0xFx
 * codes select a builder. Returns the frame length. */
static int hw_burst_build(uint8_t kind, uint8_t *f)
{
    if(kind == HW_K_PI_HDR) return hw_build_pi_hdr(f);   /* stock kind 0x24 */
    if(kind == HW_K_PI_EMB) return hw_build_pi_emb(f);   /* stock kind 0x25 */
    { uint8_t lc[9]; dmr_get_lc(lc);
      f[0] = 0x43; f[1] = kind; f[2] = 0x09; for(int i=0;i<9;i++) f[3+i] = lc[i]; }
    return 12;
}

/* The scheduled drain is fire-and-forget, as stock's writer is (dispatch mode 4, timeout 0). hw_pump_one() waits up to
 * g_hw_tick_ms (90 ms in the voice loop) for the SCT's `20 43` slot tick, which is affordable for the five call-start
 * pump slots but not per superframe: it starved the AMBE relay (RX sub-frames per call 420 -> 90 with one scheduled
 * burst per superframe, 54 with three). So the per-slot drain sends and returns; hw_pump_one() keeps its tick wait for
 * the call-start preamble (hw_pump_run). */
static uint32_t g_hw_sched_drains = 0;   /* scheduled bursts drained this key-down */

static uint32_t g_hw_sched_last = 0;     /* DWT at the last scheduled send (non-blocking spacing) */

/* Returns 1 = a burst went out, 0 = the ring is empty, -1 = held back by the slot spacing.
 * Note: the two zero-ish cases must stay distinguishable. The caller's legacy-pump branch may run only when the ring is
 * genuinely empty; conflating them lets the legacy pump push onto a ring that already holds a pending PI and then pop
 * the oldest entry (the PI) through the slow path with the 90 ms tick wait. Not wired at present: nothing calls it. */
__attribute__((unused))  /* kept: the scheduled-burst drain, not wired */ static int hw_sched_drain_one(void){
    if(hw_burst_empty()) return 0;
    /* Non-blocking slot spacing. Stock's drain runs once per slot event, so its bursts are ~60 ms apart; this loop
     * iterates on its own clock and could drain several in quick succession, which coalesces them in the SCT
     * (relayed 165 -> 20). They are spaced by elapsed time instead of by blocking on the `20 43` tick. */
    if((uint32_t)(DWT_CYCCNT - g_hw_sched_last) < (uint32_t)(60u * CYCLES_PER_MS)) return -1;
    g_hw_sched_last = DWT_CYCCNT;
    uint8_t f[16];
    int n = hw_burst_build(hw_burst_pop(), f);
    sched_send(0x05, f, n);              /* dispatch mode 4; the pre-send drain routes (see sched_send) */
    g_hw_sched_drains++;
    return 1;
}

/* Call-start drain, fire-and-forget and slot-paced, as stock's writer is dispatch(4,0) for every one of these bursts.
 * A tick wait at call start measured a null (wait 90 vs 0 ms: PI 2/8 both, VLC 5/8 vs 6/8), and with the PI inside
 * the prologue (8 sends instead of 4) a tick wait plus a draining send tipped the relay into starvation before the
 * first voice record. So: send, wait for nothing, pace to the 60 ms slot stock would use. Not wired at present. */
__attribute__((unused))  /* kept: the call-start drain, not wired */ static void hw_sched_drain_all(void){
    while(!hw_burst_empty()){
        uint32_t t0 = DWT_CYCCNT;
        uint8_t f[16];
        int n = hw_burst_build(hw_burst_pop(), f);
        sched_send(0x05, f, n);
        g_hw_sched_drains++;
        if(io_abort_requested()) break;
        while((uint32_t)(DWT_CYCCNT - t0) < (uint32_t)(60u * CYCLES_PER_MS)){
            if(io_abort_requested()) break;
        }
    }
    g_hw_sched_last = DWT_CYCCNT;
}

/* mode_dmr.inc.c — the DMR mode driver: digital voice and control-data receive and transmit.
 *
 * What it does. Implements the mode_driver vtable DMR_DRIVER (enter, rx_run, tx_key, data_key, tx_sustain, tx_unkey,
 * leave) from declarative arm tables (arm_step.h): the cold RX entry dmr_rx_enter and its per-call tail
 * (dmr_rx_armtail), the voice key-down dmr_tx_arm, the data key-down dmr_data_arm, the BER test arm and the RX leave.
 * Every field value, order and timing follows the stock D878 firmware; the deliberate differences (R-P5) are the
 * AES-256 voice encryption with a time-rotating key (CTR, where stock uses a static-key OFB) and frequency hopping.
 * Voice is relayed through the MCU: on TX each AMBE frame the baseband delivers is encrypted (dmr_ambe_crypt49) into a
 * ring and handed back when the baseband requests it (tx_relay_service); on RX each delivery is decrypted (the v3
 * session g_vrx) into a ring and re-injected for the baseband to vocode, answering its latched requests as stock does.
 * Also here: slow FH (fh_hop_tick, RTC dwell) and burst FH (bfh_*), the RSSI publish and S-meter, the call timeline
 * instruments, the boot arm and keep-armed recovery (boot_arm_service), and the `dmr2` console command.
 *
 * Interfaces other units call. dmr_over() (the one voice over: front-panel button, `dmr2 tx`, walkie, walkone),
 * DMR_DRIVER.data_key (control bursts), dmr_drv_rearm() (the warm return to receive), radio_rx_service()
 * (t_service), boot_arm_service(), dmr_mode_enter(); the published call state the GUI and tones read:
 * radio_rx_call_active(), radio_rx_busy(), radio_rx_busy_press(), radio_call_ended(), radio_carrier_recent(),
 * radio_rx_trans_open(), radio_rssi_rel() / g_radio_sig_bars; the fh_* accessors for the menu; enh_sound_set().
 *
 * Threads, timing and locking. radio_rx_service() runs on t_service and takes g_bus per tick, never across its window
 * (90 ms idle, up to RADIO_RX_CARRIER_CAP_MS while a carrier is present, ~1 s while a call is live); it is the only
 * caller of dmr_rx_tick(). dmr_over() and the console commands run with the caller holding g_bus (dispatch() or the
 * button). boot_arm_service() runs from t_service with g_bus held. The TX relay loop and the un-key waits are radio
 * loops: radio work only, no painting, printing or storage writes (R-U3); the GUI paints from published state on
 * t_ui (R-U2). Key-down is bounded by MP_PA_INTERLOCK_S (R-B2), which also keeps the 12-bit superframe counter from
 * wrapping. Boot never waits on the baseband before USB polls (R-B8): the boot arm is deferred to t_service. */

#include "engine_model.h"

static uint32_t g_dmr_dlv = 0, g_dmr_rly = 0, g_dmr_keyed = 0;   /* per-key TX telemetry     */
static uint32_t g_dmr_rxdlv = 0, g_dmr_rxdec = 0, g_dmr_rxms = 0;/* per-listen RX telemetry  */
/* Transport probe (`dmr2 patchk 1`, with the transmitter sending `hw txpat 4`, a sequenced known pattern). The
 * sequence number rides byte 8's low nibble (the MI channel, which survives the baseband's re-encode); bytes 0-2
 * (which survive too) validate the frame against g_txpat3[(seq % 3) * 9]. Counts drops (sequence gap), duplicates,
 * reorders, foreign sub-frames and payload bit errors.
 * 1 = check each delivered sub-frame against the known pattern, raw, before decryption (no key needed). */
static uint8_t  g_dmr_patchk = 0;
/* Raw sub-frame capture for offline replay: the delivered 9-byte ciphertext sub-frames (before decryption) go into a
 * ring, so a captured over can be replayed through aesfh_voice_rx_frame offline against its real junk and filler
 * structure (a host model without it can pass what fails on air: a filler window can Golay-decode to a plausible ±1
 * superframe count and mis-anchor). `dmr2 rxcap 1` arms and zeroes the ring, `dmr2 rxcap dump` prints the session and
 * the hex sub-frames, `dmr2 rxcap 0` disarms; `dmr2 rxcap tx` captures the sub-frames this radio airs (after
 * encryption, at the CHAN_D send; ev=fe). Diagnostic only; zero cost when off.
 * Capture starts at the first carrier event, so the idle gap before the far end keys cannot fill the ring with
 * silence. Each dumped record is tagged ` ev=XX` (the latched baseband event: 0x0c carrier / 0x10 voice / 0x0d lost)
 * and ` t=XXXX` (k_ticks low 16): together they separate pre-carrier frames, demodulator lock delay and real-voice bit
 * errors, and expose delivery stalls (a jump in t between adjacent records). Host parsers read only the 18-hex token
 * and stop at the space, so the tags are backward-compatible. */
#define RXCAP_SF  256                       /* 256 * 9 = 2304 B: enough for the acquisition head. Do not
                                             * enlarge it without funding the RAM: a 768-deep ring left ~488 B of MSP
                                             * margin and no room for the RX-service stack (service[1024]), which
                                             * overflows under the v3 HKDF re-key and corrupts the MI. */
static uint8_t  g_rxcap_on = 0;           /* capture mode: 0 off · 1 RX · 2 TX · 3 VOC · 4 HELD
                                             * 1 RX: the delivered sub-frames. 2 TX (`dmr2 rxcap tx`): the sub-frames
                                             * this radio airs. 3 VOC (`dmr2 rxcap voc`): what the RX re-injects to its
                                             * vocoder (dmr_rx_reinject_one). 4 HELD: a clip loaded by `dmr2 rxcap
                                             * put`; nothing captures into the ring. 0 also means the ring belongs to
                                             * the product: the range test's recording of the last received call
                                             * lives in it (echo_rec.h) until the bench takes it again. */
static uint16_t g_rxcap_n  = 0;           /* sub-frames held in the capture ring (0..RXCAP_SF) */
static uint8_t  g_rxcap[RXCAP_SF * 9];
static uint8_t  g_rxcap_ev[RXCAP_SF];       /* the latched baseband event per captured sub-frame (0x0c
                                             * carrier / 0x10 voice active / 0x0d carrier lost): tells a pre-carrier
                                             * delivery from a post-carrier one */
static uint16_t g_rxcap_t[RXCAP_SF];        /* k_ticks (low 16) per sub-frame: head duration and stall
                                             * detection (a time jump between adjacent records = delivery stalled) */
static uint8_t  g_rxcap_rs[RXCAP_SF];       /* AT1846S RSSI high byte (0x1b, polled every 10 ms in this
                                             * tick) per sub-frame. After a missed terminator the baseband can keep
                                             * delivering a period-13 pattern with ev=0x10 for ~7-10 s: high RSSI means
                                             * the peer was still on air, the idle floor means the baseband was
                                             * flywheeling. The ev tag cannot tell those apart; this can. */
static uint8_t  g_rxcap_seen = 0;        /* capture starts at the first carrier event (0x0c/0x10), so
                                             * the idle gap before the far end keys cannot fill the 256-deep ring with
                                             * silence */
/* The one append: every capture mode (delivery, TX log, vocoder input) writes its 9-byte sub-frames here. Tags: ev (the
 * baseband event, or fe TX / fd ring frame / fc silence fill), the k_ticks low 16, the RSSI high byte. */
static void rxcap_put(const uint8_t *f, unsigned n, uint8_t ev, uint8_t rs){
    for(unsigned co = 0; co + 9u <= n && g_rxcap_n < RXCAP_SF; co += 9u){
        const unsigned i = g_rxcap_n++;
        memcpy(&g_rxcap[i * 9u], f + co, 9); g_rxcap_ev[i] = ev; g_rxcap_t[i] = (uint16_t)k_ticks; g_rxcap_rs[i] = rs;
    }
}
#include "echo_rec.h"   /* the range test: the ring's product recording and the transmit fill that plays it */
static uint32_t g_pk_sf=0, g_pk_exact=0, g_pk_drop=0, g_pk_dup=0, g_pk_reorder=0, g_pk_foreign=0, g_pk_byteerr=0;
static uint16_t g_pk_last=0; static uint8_t g_pk_have=0;
/* Decrypt-correctness check (with the transmitter sending `hw txpat 5`): kp_sf = decrypted sub-frames checked; kp_ok =
 * those whose recovered bytes 0-4 all equal the known fixture (g_txpat3 slot 0); kp_bytes = total matching bytes (of
 * 5 * kp_sf). A machine-checkable proof that the receiver recovers the sender's plaintext. */
static uint32_t g_pk_kp_sf=0, g_pk_kp_ok=0, g_pk_kp_bytes=0;
static uint32_t g_pk_kp_pos[5]={0,0,0,0,0};  /* per-byte matches (0,1,2 survive the baseband; 3,4 transformed) */
/* raw capture of the first delivered sub-frames (9 B each): shows whether the pattern (and the seq in byte 8's low
 * nibble) survives the CHAN_D delivery path and whether the 9-byte framing aligns */
#define PK_DUMP_N 8
static uint8_t  g_pk_dump[PK_DUMP_N][9]; static uint8_t g_pk_dumpn=0;
/* On index-right decrypted frames (bytes 0-2 match the fixture, so the phase is correct), the 5 recovered bytes, to
 * tell a fixed transform of bytes 3/4 (the same error every frame) from random bit errors. g_txpat3[0..4] = wanted. */
static uint8_t  g_pk_kp_dump[PK_DUMP_N][5]; static uint8_t g_pk_kp_dumpn=0;
/* Bit-error vs transform discriminator: over all index-right frames, per-bit error counts and a popcount histogram for
 * bytes 3 and 4. On an index-right frame the keystream cancels, so recovered ^ plaintext is the raw transport error on
 * that byte. A fixed transform puts the histogram mass at one popcount with all-or-nothing bit counts; random errors
 * give a binomial histogram spread over the 8 bit positions. Denominator: g_pk_kp_ir, the index-right frame count. */
static uint32_t g_pk_kp_ir=0;
static uint32_t g_pk_kp_bit[2][8]={{0},{0}};   /* [0]=byte3 [1]=byte4, per-bit error counts */
static uint16_t g_pk_kp_hist[2][9]={{0},{0}};  /* popcount histogram 0..8 bit-errors, byte3/byte4 */
/* Acquisition latency. With an identical transmission and no hopping, the delivered count over the same 20 s key-down
 * varies (219..405 seen), and repeated identical low counts point at a variable start rather than a variable rate:
 * the gap is seconds of lost head, not frames dropped throughout. These record when delivery began. */
static uint32_t g_dmr_rxt0 = 0, g_dmr_rxttfd = 0;  /* listen start (k_ticks), ms to FIRST delivery */
/* Time to first delivery alone cannot separate the two: the receiver starts listening before the transmitter keys,
 * so it folds the transmitter's start delay in with acquisition. The active span (first to last delivery) is purely
 * receiver-internal and discriminates outright:
 *   short span, full rate  => the receiver acquired late (lost head, delivering fine once started)
 *   full span, low count   => the receiver drops throughout (a different defect) */
static uint32_t g_dmr_rxlast = 0;                  /* k_ticks of the most recent delivery */
/* Decoupled RX decrypt / re-inject ring, as the stock firmware does it: a delivery (field 0x01 marker 0x1b/0x24, bit
 * 16) decrypts and writes the cleartext into a 9-slot ring; the separate request (field 0x01 with no or another
 * marker, bit 17) re-injects the previous frame from the ring. Stock decrypts and re-injects one frame behind (52
 * decrypted / 53 re-injected in one call). 9 slots, as stock's ring (9 x 0x28). */
static uint8_t  g_rx_ring[9][CHAND_FRAME];
static uint8_t  g_rx_ring_len[9];
/* A re-inject request is always answered: with silence when the ring is empty (see the request branch in
 * dmr_rx_tick); an unanswered request lets the microphone path be heard in the speaker. g_rx_sil is the mute frame in
 * the shape of the latest delivery (AMBE bytes 0-6 of each 9-byte sub-frame zeroed, the representation
 * dmr_rx_ring_put uses for a muted frame); g_dmr_rxunder counts the requests that found the ring empty (since boot,
 * R-M1). The mute frame exists from boot, so a request before the first delivery is answered too: a zero DMR CHAN_D
 * voice frame (3 sub-frames x 9 = AMBE_SUPER * AMBE_FRAME, the 0x1b shape). Stock zero-fills its decrypt ring slots
 * the same way, and an all-zero AMBE frame decodes as near-silence on both vocoders. The first delivery overwrites it
 * with the live shape. Checked by check_rx_underrun.py rule 3. */
static uint8_t  g_rx_sil[CHAND_FRAME];
static uint8_t  g_rx_sil_len = AMBE_SUPER * AMBE_FRAME;
static uint32_t g_dmr_rxunder = 0;
static uint8_t  g_rx_ring_wr = 0, g_rx_ring_rd = 0;
static uint8_t  g_rx_ring_n  = 0;                              /* pending frames in the ring (stock keeps the same
                                                               * count). Overflow-safe where a wr/rd gap is not (the
                                                               * gap can exceed 9), and it drains to 0 at call end,
                                                               * so nothing carries across overs. */
static uint32_t g_dmr_rxreinj = 0;                             /* re-injects (tracks the request count) */
/* Stock's request latch. Stock's consume gate sends one ring frame only while the baseband's request is latched (set
 * by the request, cleared only by a re-inject) or the frame is the call's first, and only when a frame is pending. A
 * request that finds the ring empty waits; the next delivery is then re-injected the moment it is decrypted. Measured
 * on a stock D878 decrypting: delivery -> re-inject +0.8..5 ms, the baseband's next request ~17 ms later, never
 * answered on its own. Answering every request on the spot from the ring instead sends the frame delivered ~19 ms
 * earlier, landing just after the request; it was the one difference from stock's relay on a path where every relayed
 * call (encrypted, or clear with Clear RX = Always relay) sounded muffled and robotic against the baseband's own
 * decode. g_rx_req_latched and g_rx_first are stock's request bit and first-frame flag. */
static uint8_t  g_rx_req_latched = 0u;   /* stock's request bit: the baseband asked, not yet sent a frame */
static uint8_t  g_rx_first = 1u;         /* stock's first-frame flag: the call's first frame needs no request */
static uint32_t g_rx_inj_dlv = 0u;   /* since boot (R-M1): sent by a delivery answering a latched request (stock) */
static uint32_t g_rx_inj_req = 0u;   /* since boot: sent by a 2nd request with no delivery between (ring starved) */
/* the ring part of stock's ring init: empty ring, nothing latched, the next call's first frame goes free. The one ring
 * reset. */
static void dmr_rx_ring_init(void){
    g_rx_ring_wr = 0; g_rx_ring_rd = 0; g_rx_ring_n = 0;
    g_rx_req_latched = 0u; g_rx_first = 1u;
}
/* The self-decoded call. With the relay off (Clear RX = Stock, encryption off) the baseband plays the call itself and
 * hands the MCU no deliveries (measured: no MCU<->baseband traffic for the middle 8.4 s of a 10 s call, only the
 * call-start events and the closing 0x0d). So the delivery-recency test in radio_rx_call_active never goes true, and
 * the amp gate, backlight, roger and screen would all miss the call. As stock does, the call's audio is up from either
 * audio-gate trigger (NEW_EVENT 0x10 or a voice LC) until NEW_EVENT 0x0d. No voice-call timeout stands behind it:
 * stock's hang timer is armed only by its TX key state machine and for received data/CSBK LC results, never by a voice
 * call's audio trigger, so none is invented here (R-R1). A missed 0x0d holds until our own key, a full entry or the
 * relay re-engaging; opens and closes are counted so a hang is visible. Read only by radio_rx_call_active(). */
static uint8_t  g_rx_sd_call   = 0u;   /* a self-decoded call is up */
static uint32_t g_rx_sd_end_ms = 0u;   /* k_ticks of its close (the shared RADIO_RX_CALL_HOLD_MS hold runs from here) */
static uint32_t g_rx_sd_opens  = 0u, g_rx_sd_closes = 0u;   /* since boot (R-M1): equal when no call is up */
static uint32_t g_rx_sd_unans  = 0u;   /* baseband re-inject requests on a self-decode arm, left unanswered
                                         * as stock's clear channel does */
static uint32_t g_rx_sd_gen    = 0u;   /* the baseband lifetime (g_sct_gen) the call was opened in */
static uint32_t g_rx_sd_drops  = 0u;   /* closes that were not the call's end (our key, reset, stop) */
/* the call ended (0x0d, or a 0x0d a cursor re-baseline skipped): the shared RADIO_RX_CALL_HOLD_MS hold starts here */
static void dmr_rx_sd_close(void){
    if(!g_rx_sd_call) return;
    g_rx_sd_call = 0u; g_rx_sd_closes++; g_rx_sd_end_ms = k_ticks ? k_ticks : 1u;
}
/* The call was torn down, not ended: our own key or un-key, a baseband reset, self-reported reload or re-arm, or
 * `dmr2 stop`. No hold: a hold after our own un-key kept the audio amp (PA7) open on idle hiss for 400 ms, and a hold
 * at key-down kept the call up through the whole over. */
static void dmr_rx_sd_drop(void){
    if(g_rx_sd_call) g_rx_sd_drops++;
    dmr_rx_sd_close();
    g_rx_sd_end_ms = 0u;
}
/* The one record of what an RX arm did, called after both run_table sites (dmr_drv_arm and the service's per-call
 * tail) so the re-arm tests (dmr_rx_arm_stale) and the call predicate read the arm that actually ran. A full entry
 * takes the baseband's call state with it, and an arm that engaged the relay hands the call back to the deliveries:
 * either closes a self-decoded call. The per-call tail on a self-decode arm does not: it runs at the call's own onset,
 * after the tick may already have opened it. */
static void dmr_rx_arm_note(int front){
    g_rx_arm_relay = g_arm_ctx.relay;   /* what COND_RXRELAY read: the arm's latched decision, not a re-read */
    if(front || g_rx_arm_relay) dmr_rx_sd_close();
}
static uint32_t g_dmr_rxdrop  = 0;                             /* oldest frames dropped on overflow */
static uint32_t g_svc_rxrearm = 0;                             /* event-driven idle CARRIER_READY re-arms (declared
                                                               * here: dmr_rx_tick uses it before the g_svc_ block) */
static uint8_t g_rx_call_torn;   /* tentative definition (defined with the RX tick below) */
static uint8_t g_rx_call_termed; /* tentative definition (defined with g_rx_call_torn below) */
static uint32_t g_dmr_rxtrans_ms;     /* k_ticks the received transaction opened (0 -> 1/2): radio_rx_busy's bound */
static uint8_t  g_dmr_rxtrans = 0;    /* call-active state: 0=hunt 1=40:18 sent, awaiting SLOT_FOUND 2=active(PM=02) */
static uint32_t g_rx_promo1, g_rx_promo2;   /* since boot: carrier promotions to state 1 / SLOT_FOUND
                                            * promotions to PM=02 (state 2). Stock promotes every call it hears at its
                                            * SLOT_FOUND; console prints are dropped between reads, so these are the
                                            * measure (`dmr2 stat` REARM promo=), against g_ctl_7f (slot-found=). */
/* Data-receive mode: a caller-selected RX mode, like the TX's data_key. When set, dmr_rx_tick does not promote the
 * baseband to PM=0x02 voice decode on the carrier NEW_EVENT. Stock promotes to PM=02 at SLOT_FOUND (field 0x7f) for
 * any call type, voice or data (apart from one slot-bookkeeping case); staying in HUNT for data is this firmware's
 * mode choice. Voice RX promotes on the raw carrier event (0x0c/0x10) whatever the decoded type: right for a voice
 * call, wrong for a data call, where the baseband then delivers only the first post-header burst on 0x77 and treats
 * the rest as voice payload (measured: header + 1 of 4 blocks). HUNT keeps every burst delivered on 0x77, which
 * lc77_note routes to the control stash. A mode, not an A/B knob: set only by `dmr2 datarx`, cleared after. */
static uint8_t  g_dmr_rx_dataonly = 0;
static int      ctlb_service(void);   /* fwd: ctl_burst_rx.inc.c (included later), pumps the reassembler */
static void     ctlb_arq_service(void);   /* fwd: ctl_burst_tx.inc.c, the ARQ (Response / resend); keys */
static void     xch_service(void);        /* fwd: ctl_xch.inc.c, the control-exchange jobs (pairing); keys */
static void     pair_service(void);       /* fwd: pair_wire.inc.c, the pairing wizard's finish */
static int      ctlm_deliver(void);   /* fwd: ctl_msg.inc.c (included later), authenticates + dispatches a msg */
static int      radio_rx_call_active(void);   /* fwd: defined below, used by fh_hop_tick's cold-acquisition test */
static uint32_t g_rx_slot_base = 0;   /* g_ctl_7f (SLOT_FOUND count) snapshot at 40:18; PM=02 fires on a NEW one */
/* Copy of stock's audio-gate shadow: 1 = codec P1/R0x10 is currently unmuted. Lives here with the rest of the RX call
 * state because the entry/TX-arm table runners clear it, and they run long before dmr_rx_tick. */
static uint8_t  g_rx_hpl_unmuted = 0;
/* TX-path enter skip. dmr_drv_enter's rf_tune (the RX tune) runs a second latch (rx_on cycle) at the unbiased word,
 * locking the PLL there, so the TX key's +3875 Hz biased latch falls within the PLL lock range and does not relock
 * (the -3127 offset). Without dmr_drv_enter (voice dmr ber) it relocks at the biased word (+1059). So the TX skips
 * the enter's rf_tune; the key re-tunes anyway. */
static uint8_t  g_dmr_enter_skip_tune = 0u;

/* Hold-to-talk (walkie): key with the PTT, hold to talk, release stops TX, on both radios while the other listens. One
 * reader, used by both the RX loop (press -> transmit) and the TX sustain (release -> stop). engine.inc.c's
 * hw_dmr_tx_relay carries its own copy of this poll (g_tx_ptt_gated); that is a different code path and cannot share
 * state with this driver, but this driver must not grow a second polling idiom: one helper, two callers.
 * PA10 = front-panel PTT, active-low with an internal pull-up that mode changes clobber, so the pull-up is re-asserted
 * every poll, as the engine does. `ptt invert` is honoured. */
static uint8_t g_dmr_ptt_walkie = 0;   /* 1 = `dmr2 rx ... ptt`: listen, transmit while held, listen again */
static volatile uint8_t g_dmr_tx_end_release = 0;   /* 1 = the last tx_sustain ended on an observed PTT
                                                    * release (the front-panel lockout needs no second release) */
static uint8_t g_dmr_ptt_hit    = 0;   /* set by rx_run when a PTT PRESS (not a timeout) ended the listen */
/* Inversion of control: the caller injects the stop policy; the radio layer does not read a UX input. The walkie
 * caller supplies a predicate and the driver only asks "does my caller want me to stop?". g_dmr_ptt_walkie survives
 * only for dmr_drv_tx_sustain's release check: that is the stuck-key interlock, safety-critical, kept separate. */
static int (*g_rx_stop_fn)(void) = 0;   /* caller-supplied: non-zero return ends the listen */
/* The pairing reply is not keyed from here: it is a ctl_xch job (pair_wire pair_reply_start), keyed on the console
 * thread, and ctlb_tx_over hands the radio back RX-armed through the warm re-arm like every other data over. Do not
 * key the data-call TX chain from the 2 KB service thread. */
static void dmr_drv_rx_leave(void);   /* fwd: defined below DMR_DRIVER */

/* Wrap-safe elapsed-ms accumulator; bounds three loops: tx_sustain, rx_run and the walkie over.
 * DWT_CYCCNT wraps every ~35.8 s at 120 MHz, so a raw (DWT_CYCCNT - start) / CYCLES_PER_MS breaks for any window over
 * 35.8 s: the value wraps back to 0, the exit check never fires, and the loop spins forever feeding the watchdog (a
 * hang with no self-reset). Small per-iteration deltas, each far below the wrap period, avoid that. Seed
 * *last = DWT_CYCCNT, *acc = 0.
 * Keep the sub-millisecond remainder: advance *last by only the whole milliseconds consumed. Jumping *last to now drops
 * whatever the division truncates, so an iteration shorter than 1 ms contributes zero and a loop of such iterations
 * never advances. That bounds the TX over: when a CHAN_D frame is already waiting, chan_d_recv returns at once, and an
 * 8 s over once ran past 25 s until the PA runaway supervisor forced the transmitter off. Unsigned arithmetic
 * throughout, so the DWT wrap is handled. */
static inline uint32_t elapsed_ms_step(uint32_t *last, uint32_t *acc){
    uint32_t now   = DWT_CYCCNT;
    uint32_t whole = (uint32_t)(now - *last) / CYCLES_PER_MS;
    *acc  += whole;
    *last += whole * CYCLES_PER_MS;   /* carry the remainder: do not jump *last to now */
    return *acc;
}

/* ---- ST_CALL helpers: the genuinely call-parameterised / per-unit-cal steps ---- */
static void dmr_s_modgain(void){ hw_set16(F_MODGAIN, dmr_modgain_wire(g_arm_ctx.khz)); hw_converge_locked(); }
static void dmr_s_modcal(void){ dmr_send_modcal(g_arm_ctx.khz); }   /* 0x39 modcal: per-unit DC offset + DIGI gain */
static void dmr_s_cc(void){ hw_set(F_CC, (uint8_t)(g_arm_ctx.cc & 0x0f)); hw_converge_locked(); }
/* The key's DMR_CALL_SLOT: stock's value for the configured slot (voice.inc.c dmr_tx_callslot). The same write the
 * ST_FIELD step made (hw_set + hw_touch + converge); only the value is computed. */
static void dmr_s_callslot(void){ hw_set(F_CALLSLOT, dmr_tx_callslot()); hw_touch(F_CALLSLOT); hw_converge_locked(); }
/* The key's PROCESS_MODE must reach the wire. Stock records the value but never skips the write, and its key-down
 * sends PM=02 first every time (t=0.0). Through the trunk's dirty-field gate, after the RX service has promoted the
 * baseband to PM=02 on a carrier event (dmr_rx_tick), the key's PM=02 is suppressed as redundant, and the baseband
 * then answers every 0x43 LC of that over with 05 17 01 within 35 us: the over airs nothing, although the baseband is
 * alive (it accepts WORK_MODE and reloads its vocoder). This forgets only PROCESS_MODE: a full forget (hw_gate_forget)
 * would also resend VOCODER_SEL and cost a vocoder reload per key (R-R7). Checked by check_tx_keydown.py: this step
 * must immediately precede every F_PROCMODE in the TX arms. */
static void dmr_s_pm_fresh(void){ g_hws[F_PROCMODE].known = 0; }
/* S7-9: stock's CHAN_D open bracket ff83 / 1b<27-byte blob> / ff00, a prerequisite for 3e=60 MOD_IN=1 (without it the
 * baseband reads 02/ff06/3e=60 as NO-RDY, ACT=0). Reuses the existing emitter (voice.inc.c). The blob is 27 zero
 * bytes on a clear over; on an encrypted over it is the same zeros through dmr_ambe_crypt49 with this over's v3 g_vtx
 * (the TX arm runs after voice_keyup_fresh, nonce rule 7). */
static void dmr_s_cryptoinit(void){
    /* both control frames' ACKs are waited for and consumed (as stock does) and judged as arm steps, like ST_CHAND;
     * the budget is the arm's, so the whole-arm ceiling holds. */
    uint16_t w = arm_expect_ms(g_dmr_relay_fid);
    int r = dmr_crypto_init_bracket(g_arm_ctx.enc, w);
    arm_note_reply(0x00, g_dmr_relay_fid, r & 1, w != 0u);
    arm_note_reply(0x00, g_dmr_relay_fid, (r >> 1) & 1, w != 0u);
}
static void dmr_s_coddump(void);   /* fwd: the codec read as a table step (after dmr_tx_codecdump) */
/* The RX arm sends no 0x7a/0x3d/0x39/0x2c/frequency field: a stock cold DMR-RX entry sends none of those TX/modulator/
 * CTCSS fields for a receive. The AT1846S frequency is set by rf_tune() in dmr_drv_enter. cv_off7a, cv_demod3d,
 * dmr_send_modcal and dmr_modgain_wire serve the TX arm and the engine. */

/* ---- the DMR TX arm (stock-derived; managed fields via converge, one writer, type 0x05) ----
 * Order and values follow stock's encrypted key-down (S1..S17). */
ARM_TABLE(dmr_tx_arm,
    /* Full stock order: the baseband's field stream is an order-sensitive protocol, and a wrong order is rejected
     * wholesale. Order and values are S1..S17 from a stock D878 encrypted key-down:
     *  - no leading 19=00/18=00 clear: that belongs to stock's RX teardown (PM=0x82), not the key;
     *  - VOCODER_SEL (0c) + its echo is stock's own PM-handshake guard (setting PM=0x02 internally sends 0x10=0c and
     *    waits for the echo). It stays as PM's immediate predecessor, and it is needed: the RX entry leaves the
     *    vocoder in RX mode (0x04/0x10), so a TX key-down genuinely changes it;
     *  - PROCESS_MODE=0x02 first (stock t=0.0), DMR_CC second (t=0.7);
     *  - 2a SET_SCRKEY, 3e=00 clear, the CHAN_D open bracket (S7-9, a precondition for 3e=60), the second 19=00 and
     *    the 01 10 40 HPL mute, each in stock's position;
     *  - the tail 02 -> ff06 -> 3e=60 -> 6f -> 18.
     * The RX arm (dmr_rx_enter) matches stock's cold entry byte for byte and in order. */
    /* One send and one wait for that field, as stock does (send 0x10 = 0c, wait up to 50 ms for its echo; success is
     * echo value 0). S_RAW type 0x00 is exactly that: sct_send() (gate + per-unit substitution + wire arbiter + shadow
     * observe, no wait), then, because arm_expect_mode(0x00) == 3, sct_wait_field_echo(0x10), which returns the
     * instant the baseband answers. Do not split it into S_FIELD + S_ECHO: the S_FIELD converge ends in a generic
     * drain (sct_wait_drain_f reads whole frames off the bus until RDY goes high) that eats the 0x10 echo, so the echo
     * wait after it can only time out (measured: 0 of 3 hits, ~99 ms of certain timeout per key, 226 ms to the first
     * burst against stock's ~108 ms for the whole handshake). Leaving S_FIELD loses neither shadow nor gate:
     * sct_field_send_m_real() is the trunk, applying the dirty-field gate and hw_shadow_observe() for every writer,
     * raw sends included. 0x2a below uses the same idiom on the same wire type. */
    S_RAW  (0x00, 0x10, 0x0c),             /* 0x10 VOCODER_SEL = 0c + its own echo wait               */
    S_CALL (dmr_s_pm_fresh),               /* the PM write below ALWAYS reaches the wire (stock)       */
    S_FIELD(F_PROCMODE, 0x02),             /* S1  0x1a PROCESS_MODE = 02 — FIRST (stock t=0.0)        */
    S_CALL (dmr_s_cc),                     /* S2  0x77 DMR_CC (stock t=0.7)                           */
    S_RAW  (0x00, 0x2a, 0x00),             /* S3  0x2a SET_SCRKEY = 00 (stock t=1.6; raw [2a 00])     */
    S_CALL (dmr_s_modcal),                 /* S4  0x39 modcal — DC-offset + DIGI gains (stock t=2.3)  */
    S_CALL (dmr_s_modgain),                /* S5  0x2c MOD_GAIN = dmr_modgain_wire(khz) (stock t=3.2)  */
    S_RAW  (0x00, 0x3e, 0x00),             /* S6  0x3e VOCODER_IO = 00 — CLEAR routing (stock t=21.8)  */
    S_CALL (dmr_s_cryptoinit),             /* S7-9 CHAN_D bracket ff83/1b<blob>/ff00 (stock t=22.5-24) */
    S_FIELD(F_CARRIER,  0x00),             /* S10 0x19 CARRIER_READY = 00 (stock t=24.9)              */
    S_FIELD(F_CARRIER,  0x00),             /* S11 0x19 CARRIER_READY = 00 (stock t=25.8)              */
    S_RAW  (0x40, 0x00, 0x01,0x10,0x40,0x00,0x00),  /* S12 codec 01 10 40 — mute HPL for TX (stock t=26.5) */
    S_RAW  (0x00, 0x02, 0x18),             /* S13 0x02 VOCODER_CMODE = 18 (stock t=31.7)              */
    S_CHAND(0x06),                         /* S14 00:01 = ff 06  CHAN_D control (stock t=32.4)         */
    S_RAW  (0x00, 0x3e, 0x60),             /* S15 0x3e VOCODER_IO = 60 — ENGAGE MCU-relay (stock t=33.1)*/
    S_CALL (dmr_s_callslot),               /* S16 0x6f DMR_CALL_SLOT = 0xC0|slot, 0xC1 on TS1 (stock t=38.1) */
    /* No codec dump on the key path (dmr_s_coddump): it does a sct_wait_drain plus a 0x6A codec read, 0x6A is
     * unreadable in TX so it times out by design, and it cost 264 ms of a 554 ms arm. Stock's whole key-down is nine
     * fields in 118 ms with no such read. Run it from a console command if the two-point modulation work needs it;
     * g_dmr_tx_coddump and dmr_tx_codecdump() remain for that. */
    S_FIELD(F_WORKMODE, 0x02),             /* S17 0x18 = 02  WORK_MODE = TX voice (stock t=38.8)      */
    /* The LC group, explicit: this is the call-open; without it the baseband never starts vocoding. Stock's group: two
     * fillers, [PI header if encrypted = our AES nonce], keyid:alg, voice LC header.
     * The plain call-open matches stock exactly: four bursts, 0x43 fp = 01, 01, 01, 11 at +42, +60, +60 ms. Stock
     * sends no PI or keyid burst on a call with no encryption, so PI_EMB sits inside the COND_ENC guard with PI_HDR (a
     * 0x1f burst in the third filler's slot would be a deviation with no reason, R-R1). A stock radio sets a call up
     * from a CRC-valid Voice LC header and rejects a bad one; a third-party decoder (dsd-fme) saw no Voice LC header at
     * all on a 01, 01, 1f, 11 plain group. The encrypted group is 01, 01, PI_HDR, 1f, 11. */
    S_LC(HW_OP_HEADER),                    /* 01  stock t=66150, first burst, RF is up                */
    S_LC(HW_OP_HEADER),                    /* 01  stock t=66192 (+42 ms)                             */
    S_IF(COND_ENC, 2),
      S_LC(HW_K_PI_HDR),                   /* PI header — OUR MI/nonce         (ENCRYPTED ONLY)      */
      S_LC(HW_K_PI_EMB),                   /* 1f keyid:alg                     (ENCRYPTED ONLY)      */
    S_IF(COND_PLAIN, 1),
      S_LC(HW_OP_HEADER),                  /* 01  stock t=66252 (+60 ms), stock's third filler        */
    S_LC(HW_OP_VOICE)                      /* 11  stock t=66312 (+60 ms) — Voice LC header           */
);

/* The six 0x70 EQUALIZER_FILTER blocks of stock's "Enhance Sound" profile in force are sent from the RAM image g_eq_blk
 * (sct.inc.c, with the four decoded profiles). EQ_STEPS is the one step list: the cold entry below and a profile change
 * (eq_reload_tbl) both run it through run_table, so every block keeps its ACK wait and NAK report. check_enh_sound.py
 * pins the list; check_dmr_entry.py holds what a cold entry sends against the stock capture. */
/* the six blocks, 50 ms apart, as stock delays between them */
#define EQ_STEPS \
    S_RAWP(0x00, g_eq_blk[0], 12), S_DELAY(50), S_RAWP(0x00, g_eq_blk[1], 12), S_DELAY(50), \
    S_RAWP(0x00, g_eq_blk[2], 12), S_DELAY(50), S_RAWP(0x00, g_eq_blk[3], 12), S_DELAY(50), \
    S_RAWP(0x00, g_eq_blk[4], 12), S_DELAY(50), S_RAWP(0x00, g_eq_blk[5], 12)
ARM_TABLE(eq_reload_tbl, EQ_STEPS);   /* a profile change: these six steps alone (bus, blocks, no reset) */

/* ---- the DMR RX-armed entry: byte, type and order exact to a stock D878 cold DMR-RX entry, plus the idle-arm
 * converge stock runs before a call. It sends no modulator or analog field stock leaves out of a receive (0x2c
 * MOD_GAIN, 0x39 DC_OFFSET, 0x26; 0x3d/0x3c/0x6b/0x7a: see the notes at 0x6f below), and it does send 0x70
 * (EQUALIZER_FILTER x6), 0x2f (SYNC_MISS_COUNT) and 0x41 (MODOUT_CONFIG), with stock's values (0x1d = 0xFF, a 13-byte
 * 0x6c SQ_LEVEL, 0x68/0x69 = 07d0/0546, 0x79[4] = 8).
 * Every send uses the exact wire type stock uses (t00/t05; the codec through the t40 baseband relay, never a direct
 * codec_wr_p, which would make the MCU a second I2C master). The AT1846S demod path (discriminator route + DSP block)
 * is applied separately in dmr_drv_enter (rf_tune + digital_rx_at1846_fork). */
ARM_TABLE(dmr_rx_enter,
    S_RAW(0x00, 0x2d, 0x01),                                                      /* CODEC_SELECT           */
    /* DMR_CALL_OPTION: stock's cold-entry bytes, SQ detection on (Data[0] bit 6, CT3258 §1.2.78: "SQ detection is
     * done by CT3258"): the baseband gates the call on its own squelch. With it off, NEW_EVENT 12/13 are not emitted
     * (§1.2.16: only "if CT3258 is to do carrier detection (SQ)"), and the RX audio-enable chain hangs off event 12
     * (stock: amp gate 0.7 ms after it, HPL unmute ~80 ms later), so the call-active gate never fires and RX is silent
     * although frames are delivered. Delivery holds with SQ on through the RX service's carrier-onset fresh enter. The
     * SQ-detect state does not affect decryption. Only bit 6 differs between the two settings (0x41 -> 0x01).
     * Note: requiring 0 good CACH (Data[2] bits 7-4; stock 4) does not set SLOT_FOUND's slot-verified flag on this
     * simplex link (Data[0] bits 1-0 = 1, direct mode), so CACH verification is not what the SQ bit gates. */
    S_RAW(0x05, 0x79, 0x41,0x40,0x42,0x44,0x08),   /* DMR_CALL_OPTION — stock: SQ detect ON (bit6) */
    /* VOCODER_SEL 0x04 then 0x10, as stock's cold entry sends them (CT3258 Table 1-15: 4 = AMBE+2, 0x10 = analog).
     * Changing VOCODER_SEL makes the baseband reload the vocoder, so the 0x04 step costs ~1.2 s; the entry runs once
     * at boot or a channel change, not per key. Idle hunt sits at 0x10; the call's vocoder is selected when the call
     * starts (stock sends 0x0c). */
    S_RAW(0x00, 0x10, 0x04),                                                      /* VOCODER_SEL = AMBE+2 (stock's cold entry sends this first) */
    S_RAW(0x00, 0x10, 0x10),                                                      /* VOCODER_SEL = 0x10 Analog — stock's HUNT state */
    /* The six 0x70 EQUALIZER_FILTER blocks (an audio equaliser, packet type 0x00), decoded from stock's loader: it
     * branches on the audio profile setting into four coefficient sets and emits six blocks for the selected one (not
     * band or RF-mode dependent). Byte 0 is an index (low nibble = filter section 1/2/3, bit 5 selects a second bank;
     * stock sends each section twice with identical coefficients); the other 10 bytes are 5 x 16-bit values, a biquad
     * section by their shape (inferred, not from a datasheet). Paced 50 ms apart, as stock (EQ_STEPS). Stock sends
     * them at channel entry, not in the call window. */
    EQ_STEPS,                                                                     /* 0x70 x6, Enhance Sound profile */
    S_RAW(0x05, 0x2f, 0x01),                                                      /* SYNC_MISS_COUNT        */
    S_RAW(0x05, 0x1d, 0xff),                                                      /* REPORT_FIELD = ALL     */
    S_RAW(0x05, 0x41, 0x00,0x1d,0x00,0x00,0x00),                                  /* MODOUT_CONFIG          */
    /* SQ_LEVEL, CT3258 §1.2.70 Table 1-151, big-endian (as the spec's own worked example shows, where `04 00` is the
     * documented 0x0400 default):
     *   [0] GAIN_ADJUST    0x00  no correction, -128..+127 dB   (spec default 0)
     *   [1] EXT_LNA_GAINL  0x00  external LNA gain              (spec default 0)
     *   [2] Forced RF Gain 0x00  bit7=0 => RF gain left to the AGC algorithm (spec default 0)
     *   [3] OOBE_INTV      0x3c  OOBE detection interval, units of 1.333 ms  (spec default 90)
     *   [4:5] OOBE_HI_D    0x0f3c = 3900   digital OOBE HIGH threshold (spec default 0x4000)
     *   [6:7] OOBE_LO_D    0x0a8c = 2700   digital OOBE LOW  threshold (spec default 0x0400)
     *   [8:9] OOBE_HI_A    0x0f3c = 3900   analog  OOBE HIGH threshold
     *   [10:11] OOBE_LO_A  0x0a8c = 2700   analog  OOBE LOW  threshold
     * Stock firmware constants, built from immediates, not per-unit calibration (they appear in no radio's NAND
     * calibration block). The only conditional in stock's producer forces the analog threshold pair to 0xFFFF; the
     * routine that forces all four to 0xFFFF is stock's factory calibration setup, not an open-squelch mode.
     * Direction: §1.2.70 contradicts itself; the coherent reading is detect when OOBE < LO (OOBE is small with a
     * carrier, "typically below 8", and stock's calibration search starts LO low and steps it +8 until NEW_EVENT 0x10).
     * OOBE is out-of-band energy: high = noisy = squelch closed. The window (2700..3900) is narrow against the spec
     * default (1024..16384), and GAIN_ADJUST = 0 assumes stock's analog path gain (§2.6 Gain Calibration). */
    S_RAW(0x05, DMR_REC_6C),   /* SQ_LEVEL, decoded above: the one record (dmr_init.h); gate check_sq_level.py */
    /* 0x1c DEMOD_GAIN `00 00`: stock's cold entry sends it immediately after SQ_LEVEL, the position used here. Stock
     * takes 0x1c, 0x68 and 0x69 from CPS-writable settings; these are its cold-entry values. */
    S_RAW(0x05, 0x1c, 0x00,0x00),                                                 /* DEMOD_GAIN (stock's cold-entry value) */
    S_RAW(0x00, 0x69, 0x05,0x46),                                                 /* DIGI_SPEAKER_GAIN      */
    S_RAW(0x00, 0x68, 0x07,0xd0),                                                 /* DIGI_MIC_GAIN          */
    /* The codec relays are engine fields, not raw literals: one path for every codec register (volume, mic and the
     * rest). engine.inc.c models eight codec registers as fields (F_LOL F_LOR F_MICR F_HPL F_MICROUTE F_MICL F_ADCAGC
     * F_ADCAGCMX). An S_RAW write would leave the engine's shadow stale (the chip moves, `have` does not, so the next
     * converge compares against a lie and skips a write it should make). S_FIELD is hw_set + hw_touch +
     * hw_converge_locked per step, so the emit order is still this table's order. One field per converge is also the
     * safe shape: two forced 0x40 relay writes inside one converge lose the second one's reply. */
    S_CALL(hw_codec_cal_stage_locked),     /* P1/R0x12 LOL, R0x13 LOR, R0x3c R-MICPGA = per-unit cal 0x92/0x93/0x94 */
    /* P1/R0x10 = HPL driver gain; D6 is mute-when-1 (AIC3204 SLAA557 §5.3.14, reset = 1). Stock's cold entry unmutes
     * HPL here at its volume-derived gain. Stock is still silent at idle because the audio amp is off (PE3 is set
     * 0.7 ms after NEW_EVENT 0x0c) and its audio-active gate follows the carrier: the headphone driver can sit unmuted
     * because nothing downstream is enabled. Do not force the amp on elsewhere (pin_pa7_audio(1)): with HPL unmuted
     * that is a sidetone, the mic path audible with no call. Unmuted through the engine at the operator's volume, every
     * over. */
    S_CALL(hw_hpl_unmute_locked),                                                 /* P1/R0x10 HPL UNMUTED at the volume gain */
    S_FIELD(F_MICROUTE, 0x80),                                                    /* P1/R0x34 L-MICPGA+ <- IN1L */
    /* P1/R0x3b L-MICPGA + P0/R0x56 AGC + P0/R0x58 AGC max, staged from the menu Mic Gain level as stock does
     * (engine.inc.c hw_mic_gain_stage_locked; the table is there). Level 3 (default) = 0x20 / 0xa0 / 0x20, stock's
     * cold-entry bytes in stock's order. */
    S_CALL(hw_mic_gain_stage_locked),
    /* The mic AGC (P0/R86 D7) must be capped by P0/R88 "Left Channel AGC Maximum Gain": its reset value 111 1111 means
     * 58.0 dB (TI SLAA557 §5.2.83, "not recommended for usage"); stock writes 0x20 = 010 0000 = 16.0 dB, immediately
     * after 0x56. Uncapped, the AGC drags room noise up to its target between words and feeds it to the AMBE vocoder:
     * an over-sensitive mic and screech. The value is stock's (R-R1) and F_ADCAGCMX's engine default. */
    /* ---- arm for RX HUNT (stock's idle-arm converge) ---- */
    /* CARRIER_READY = 0x00 opens stock's channel-entry arm. Stock's arm, as the radio sits in it when the first call
     * arrives:
     *     19=00 | 40:10=40 | 18=01 00 00 | 1a=82 | 6f=00 | 3e=00 | 02=08 | ff 00 | 02=18 | ff 06 | 3e=0c | 19=02
     * 0x19 is load-bearing and directional: 0x00 keeps a call up, 0x02 re-arms the carrier; stock brackets the arm
     * with them, 0x00 to open and 0x02 to close. Checked step for step by check_rx_arm.py. */
    S_RAW(0x05, 0x19, 0x00),                                                      /* CARRIER_READY = 0 (arm open) */
    S_RAW(0x05, 0x18, 0x01,0x00,0x00),                                            /* WORK_MODE = RX         */
    S_RAW(0x05, 0x1a, 0x82),                                                      /* PROCESS_MODE = HUNT    */
    /* DMR_CC: the RX entry must set the colour code, or `dmr2 rx` inherits whatever the baseband holds from a previous
     * entry or its default (a CC mismatch is a complete explanation for "carrier detected, call never taken"). CT3258:
     * DMR_CC 0x77, type 5, len 2. Placement is stock's, immediately after PROCESS_MODE (stock's RX init order
     * `... 6b | 19 18 1a 77 39 2c 6f 6f | ...`). dmr_s_cc (g_arm_ctx.cc & 0x0f), so the RX follows g_dmr_cc like every
     * other path. */
    S_CALL(dmr_s_cc),                                                             /* 0x77 DMR_CC            */
    /* Omitted from this RX arm deliberately (R-R2: A/B-tested, delivery unaffected), although stock's mode-entry
     * converge sends them:
     *   0x3d  the DEMOD/4FSK template (in the call window stock re-sends nothing un-dirtied);
     *   0x3c  ANALOG_CFG;
     *   0x6b  MISC_GAIN, a TX modulator field (word1 0x0800 = unity scales the 4FSK modulator output; without it the
     *         modulator runs at its default, about half deviation), so it has no RX-side effect. The TX arm carries
     *         the modulator cal (dmr_s_modcal / dmr_s_modgain).
     * 0x7a DMR_OFFSET is not in this table, but it is not absent from the firmware: it is a per-unit field in the
     * engine's hw_bytes table (engine.inc.c HW_B_OFFSET / cv_off7a[]); whether the engine converge emits it on this RX
     * arm is unconfirmed. Do not read this table's omission as "0x7a is never sent".
     * 0x26 ANALOG_SUB_AUDIO is never sent on a digital RX: stock sends it only on its analog branch (with PROCESS_MODE
     * 0x80), never at a DMR entry or in a DMR call. */
    S_RAW(0x05, 0x6f, 0x00),                                                      /* DMR_CALL_SLOT = RX     */
    /* Stock's RX arm cycle at channel entry (mode setup, not a per-call arm), close then arm:
     *     3e=00 | 02=08 | 01 ff 00              close / idle
     *     02=18 | 01 ff 06 | 3e=0c | 19=02      arm for RX; it waits in this state
     * Do not open CHAN_D (ff 06) without first closing it (ff 00). Stock arms with different values than it uses after
     * sync (3e=0c here vs 3e=00 after; 19=02 here vs 19=00 after); the SLOT_FOUND -> deliver transition (g_dmr_rxtrans,
     * the RXCFG block below) sends the close triple again at call start. */
    S_RAW  (0x00, 0x3e, 0x00),                                                    /* VOCODER_IO = 00 close  */
    S_RAW  (0x00, 0x02, 0x08),                                                    /* VOCODER_CMODE = 08 idle*/
    S_CHAND(0x00),                                                                /* CHAN_D CLOSE  (ff 00)  */
    /* The relay engage (stock's slot-FSM phase 7: 02=18, ff 06, 3e=0c), only when the receive relay is wanted
     * (encrypted, or Clear RX = Always relay). Without it the arm ends in phase 0 (the 3e=00 / 02=08 / ff 00 teardown
     * above, table[0] = 0x00): a stock clear channel, where the baseband decodes by itself. */
    S_IF(COND_RXRELAY, 3),
    S_RAW  (0x00, 0x02, 0x18),                                                    /* VOCODER_CMODE = 18     */
    S_CHAND(0x06),                                                                /* CHAN_D OPEN (ff 06)    */
    S_RAW  (0x00, 0x3e, 0x0c),                                                    /* VOCODER_IO = 0c (arm)  */
    S_RAW  (0x05, 0x19, 0x02)                                                     /* CARRIER_READY          */
);

/* The per-over RX arm = stock's call setup. dmr_rx_enter has two regions:
 *   (1) the demod hunt front: 0x79 DMR_CALL_OPTION / 0x70 x6 EQ / 0x1c DEMOD_GAIN, all ST_RAW, with ~300 ms of EQ
 *       S_DELAY settles. Stock sets it once at mode entry and it persists on the baseband (nothing in the idle path
 *       clobbers it; armgen == sctgen tracks that);
 *   (2) the per-call tail: the codec relays (from the codec-gain call, including the HPL unmute so local audio
 *       returns) and the baseband arm (WORK_MODE / PROCESS_MODE=HUNT / CC / CALL_SLOT / CHAN_D / CARRIER_READY).
 * Stock redoes only the tail per call. Re-running the whole table per over is not stock-faithful and pays the ~2 s
 * reload plus the EQ settles every over (measured, n=3: the decrypt ratio rose from ~9.3% to ~14.6%, with steadier
 * delivery, on the tail alone). Returns the tail start, the codec-gain call (hw_codec_cal_stage_locked), found by scan
 * so the split tracks the table with no offset to drift. ST_END only if the call is missing, which would run nothing
 * (safe; dmrentrycheck requires the call). */
static const arm_step *dmr_rx_armtail(void){
    /* the tail starts at the codec relays, now one call (hw_codec_cal_stage_locked, per-unit cal); a field-only scan
     * would start after it and drop the codec gains and the HPL unmute. The front is all ST_RAW/ST_DELAY, so the
     * first FIELD-or-CALL step is the boundary; check_dmr_entry requires that step to be the codec call. */
    const arm_step *s = dmr_rx_enter;
    while(s->kind != ST_END && s->kind != ST_FIELD && s->kind != ST_CALL) s++;   /* first managed step = the codec call */
    return s;
}

/* No pause silencing (forcing the quietest gain step on every pause frame of a live-encoder over): from gain step 0
 * one flipped unprotected gain bit is ~11 dB over the floor, which is itself a tick. The microphone noise gate and the
 * fast enable pair remove the click. */

/* ---- COMMIT one delivery: AES-encrypt the 49 info-bits (+ MI) and send it back, same turn ---- */
static int dmr_relay_encrypt(const uint8_t *fr, int g, uint8_t *enc){
    int n = (g > CHAND_FRAME) ? CHAND_FRAME : g;
    /* Gated on g_arm_ctx.enc: `dmr2 tx plain` relays the baseband's AMBE untouched. Plain DMR is the elimination rung
     * that separates "the codec/baseband output path is broken" from "the baseband will not vocode our re-injection":
     * if plain is audible and encrypted is not, the fault is ours. Note: this is not a stock path. Stock's plain
     * key-down never engages the relay (only with encryption on), and clear calls run through it air one burst that
     * was never relayed at every key-up. dmr_crypto_init_bracket sends stock's bracket (ff83 on clear calls too),
     * COND_ENC drops the PI header and g_dmr_lc_priv clears the privacy LC. */
    /* txpat=5: known plaintext injected before the crypt. The crypt input is replaced with a fixed known frame
     * (g_txpat3 slot 0 repeated), which is encrypted and stamped with the MI; the receiver decrypts and compares the
     * recovered bytes 0-4 against the fixture: a decrypt-correctness test on hardware. Position-independent. */
    const uint8_t *cin = fr; uint8_t in[CHAND_FRAME];
    if(g_dmr_txpat==5u){ for(int i=0;i<n;i++) in[i]=g_txpat3[i%9]; cin=in; }
    /* txpat=6: the streaming BERT. Each sub-frame's 49 info bits = vb_pat(its position in the over), before the
     * crypt, so the receiver's `dmr2 vbert` scores what survives encryption, air and decryption, frame by frame
     * (vbert.inc.c). */
    if(g_dmr_txpat==6u){ memcpy(in, fr, (unsigned)n); for(int so=0; so+9<=n; so+=9) vb_put(in+so, g_vb_txp++); cin=in; }
    /* txpat=7: a real-speech clip. Each sub-frame's 49 info bits = the next frame of a clip loaded into the rxcap ring
     * (`dmr2 rxcap put`), looped, before the crypt, so what the receiver's vocoder is fed (`dmr2 rxcap voc`) can be
     * resynthesised and heard on the host (no audio in or out of a cabled radio). Byte 6's low 7 bits, 7 and 8 stay
     * as vb_put leaves them. */
    if(g_dmr_txpat==7u && g_rxcap_n){ memcpy(in, fr, (unsigned)n);
        for(int so=0; so+9<=n; so+=9){ const uint8_t *c = &g_rxcap[(g_vb_txp++ % g_rxcap_n) * 9u];
            memcpy(in + so, c, 6); in[so + 6] = (uint8_t)((in[so + 6] & 0x7Fu) | (c[6] & 0x80u)); }
        cin=in; }
    /* The echo: this key's speech is the range-test recording (echo_rec.h), not the microphone, then silence after
     * its last frame, with the scheduled press that keyed it released. The last source: it replaces a bench pattern
     * too. */
    if(g_echo_tx){ uint8_t rel = 0u; memcpy(in, fr, (unsigned)n); echo_tx_fill(in, n, &rel);
        if(rel) g_ptt_sim_n = 0u;
        cin=in; }
    if(g_arm_ctx.enc) dmr_ambe_crypt49(&g_voice_fidx, cin, enc, n);   /* crypto-core (KATs pass) */
    else { memcpy(enc, cin, (unsigned)n);                                      /* plain: relay verbatim ... */
           /* ... except byte 8's low nibble: the chip airs it in voice positions 45-48, so it carries the vocoder's
            * own bits 45-48 (ambe_layout.h ambe_nib_voice). A pattern put into the info bits above (txpat 5-7) is
            * covered the same way: all 49 of its bits reach the air. */
           for(int so = 0; so + 9 <= n; so += 9) ambe_nib_voice(enc + so); }
    /* Modes 1-4 overwrite the payload after the crypt with a known pattern, so the receiver measures transport
     * integrity (bit errors + drop/dup/reorder). Modes 5-7 are applied before the crypt (above). Set by `hw txpat`
     * (default 0 = normal voice). */
    if(g_dmr_txpat && g_dmr_txpat < 5u) txpat_fill(enc, n);   /* 5, 6, 7 are PRE-crypt (above) */
    return n;
}

/* The TX relay is request-paced, as stock's is. An inbound CHAN_D record whose payload[0] is 0x24/0x1b is a delivery
 * (encrypt it into a 9-slot ring); any other payload[0] is the baseband's request for the next TX frame. Stock sends
 * only when a request is pending and the ring holds a frame (the oldest slot; the request is cleared); a request that
 * arrives first stays latched until its frame exists. Committing on every delivery instead, without looking at
 * requests, lands in time or not depending on the delivery -> request phase of the over: late overs air
 * [f(3k-6), f(3k+1), f(3k+2)], because the baseband reads the first AMBE slot of each burst before the commit and
 * airs its double-buffered copy (heard as hiss). One implementation for the sustain loop and the un-key hangover
 * pump (P1). Counters: tx-relay in `dmr2 stat`. */
#include "relay_stash.h"   /* the key-up stale-head rule (pure; relaystashhost) */
#define TXR_N 9u
static uint8_t  g_txr[TXR_N][CHAND_FRAME], g_txr_len[TXR_N];
static uint8_t  g_txr_w = 0, g_txr_r = 0, g_txr_n = 0, g_txr_req = 0;
/* The burst each ringed frame belongs to, taken when it is encrypted (g_vtx's position before the crypt), and the one
 * just sent. Burst FH retunes the transmitter for the burst it actually hands the baseband, not for the encrypt
 * pointer: a delivery is encrypted on arrival and waits in this ring for the request, and the ring starts several
 * frames deep (the over's first deliveries park here during the ~400 ms arm), so g_vtx runs that many bursts ahead of
 * the air; hopping on g_vtx hops that many bursts early. */
static uint32_t g_txr_burst[TXR_N];
static uint32_t g_txr_sent_burst = 0;   /* aesfh_bfh_burst of the frame most recently handed to the SCT */
static uint8_t  g_txr_sent_ok = 0;      /* 1 once a v3 frame has been sent this over */
static uint32_t g_rl_reqs = 0, g_rl_sent = 0, g_rl_ovf = 0;   /* per over: requests seen / frames sent / ring overflows */
/* Which event released each send, the relay's phase: the baseband's request with a frame already ringed (on-req: the
 * frame is there before the baseband reads slot 0), or a delivery that found a request already latched (on-dlv: the
 * send lands after the request, late). Tells the two phases apart per over. */
static uint32_t g_rl_sent_req = 0, g_rl_sent_dlv = 0;
static void tx_relay_reset(void){ g_txr_w = g_txr_r = g_txr_n = g_txr_req = 0; g_txr_sent_ok = 0; g_rl_reqs = g_rl_sent = g_rl_ovf = 0; g_rl_sent_req = g_rl_sent_dlv = 0; }
/* One inbound CHAN_D record (the chan_d_recv result + g_cd_paylen). Returns 1 when it was a DELIVERY. */
static int tx_relay_service(const uint8_t *fr, int g){
    uint16_t pl = g_cd_paylen;                       /* payload[0] verbatim — 0xFFFF = no relay record */
    int dlv = 0;
    if(g > 0 && (pl == 0x1bu || pl == 0x24u)){
        if(g_txr_n >= TXR_N){ g_txr_r = (uint8_t)((g_txr_r + 1u) % TXR_N); g_txr_n--; g_rl_ovf++; }   /* drop the oldest */
        g_txr_burst[g_txr_w] = aesfh_bfh_burst(g_vtx.v3_iv, g_vtx.sub);   /* before the crypt advances g_vtx */
        g_txr_len[g_txr_w] = (uint8_t)dmr_relay_encrypt(fr, g, g_txr[g_txr_w]);
        g_txr_w = (uint8_t)((g_txr_w + 1u) % TXR_N); g_txr_n++;
        dlv = 1;
    } else if(pl != 0xFFFFu){ g_txr_req = 1; g_rl_reqs++; }   /* stock request bit: the baseband asks for a frame */
    if(g_txr_req && g_txr_n){
        chan_d_send_t(g_txr[g_txr_r], g_txr_len[g_txr_r], g_dmr_chand_type);
        /* TX log (`dmr2 rxcap tx`): the exact frame just handed to the baseband to air (after the crypt), into the
         * same ring and dump format as the RX capture, so a receiver's frames can be scored against the sender's own
         * bits (tools/refber.py) with no SDR reference. */
        if(g_rxcap_on == 2u) rxcap_put(g_txr[g_txr_r], g_txr_len[g_txr_r], 0xFEu, 0u);
        g_txr_sent_burst = g_txr_burst[g_txr_r]; g_txr_sent_ok = g_arm_ctx.enc ? 1u : 0u;
        g_txr_r = (uint8_t)((g_txr_r + 1u) % TXR_N); g_txr_n--; g_txr_req = 0;
        g_dmr_rly++; g_rl_sent++;
        if(dlv) g_rl_sent_dlv++; else g_rl_sent_req++;   /* the event that released this send */
    }
    return dlv;
}

/* ======================= mode_driver entry points ======================= */

static uint8_t g_dmr_rx_regdump = 1u; /* 1 = dump the ACTUAL AT1846S state after the DMR-RX arm (diff vs stock). */
/* Codec read-back of the reference-leg DAC drive while the baseband is in TX config (keyed, right after the arm,
 * before the sustain relay starts). Note: the baseband's 0x6A I2C_OPERATION read is a stub on V2.01.07BA (0 of 5
 * write-then-read round trips; all zeroes at every settle time for all three I2C addresses), so every line
 * dmr_tx_codecdump() prints is READ-FAIL and no conclusion may be drawn from it: the codec is not observable from the
 * host. Answer codec questions by capture/RE or a positive control (change a write, observe the effect), never by
 * reading the chip back. Off the key path; kept so the failure stays visible. */
static uint8_t g_dmr_tx_coddump = 1u;
static int dmr_cod_rd(uint8_t page, uint8_t reg){                 /* first codec addr that answers */
    static const uint8_t a3[3] = {0x18, 0x30, 0x34};
    for(int i=0;i<3;i++){ int v = codec_rd_p(page, reg, a3[i]); if(v>=0) return v; }
    return -1;
}
static void dmr_cod_row(const char *nm, uint8_t pg, uint8_t rg){
    int v = dmr_cod_rd(pg, rg);
    puts_("  P"); puthex(pg,1); puts_("_R0x"); puthex(rg,2); puts_(" "); puts_(nm); puts_(" = ");
    if(v>=0){ puts_("0x"); puthex((uint8_t)v,2); } else puts_("READ-FAIL");
    putc_('\n');
}
static void dmr_tx_codecdump(void){
    sct_wait_drain("coddump", SCT_ACK_MS, 32, 0);   /* clear pending SCT->MCU traffic so the 0x6A response isn't corrupted */
    puts_("── TX codec state (0x6A read, pre-WM-TX) — reference leg = R/LOR marked * ──\n");
    dmr_cod_row("L-DAC digital vol ", 0x00, 0x41);
    dmr_cod_row("R-DAC digital vol*", 0x00, 0x42);
    dmr_cod_row("DAC->LOL route    ", 0x01, 0x0e);
    dmr_cod_row("DAC->LOR route*   ", 0x01, 0x0f);
    dmr_cod_row("LOL driver gain   ", 0x01, 0x12);
    dmr_cod_row("LOR driver gain*  ", 0x01, 0x13);
    dmr_cod_row("driver power P1_R9", 0x01, 0x09);
    dmr_cod_row("DAC power/setup   ", 0x00, 0x3f);
    dmr_cod_row("DAC mute/status   ", 0x00, 0x40);
    puts_("  (* = reference/VCTCXO leg; R << L on any stage = the starved leg = the ~half deviation)\n");
    /* No baseband modulator-field read-back here: the type-0x23 GET works for WORK_MODE (0x18 reads back 01 before
     * WM-TX), but the modulator fields (0x2c/0x39/0x6b/0x2a/0x3d) give no reply in this state, and the g_sct_nodrain
     * GET desyncs the arm FIFO (relayed=0). The baseband offers no way to read back whether MOD_GAIN/modcal took; do
     * not add one to the keyed path. */
}
/* Not a table step (see dmr_tx_arm); kept and marked used so the two-point modulation work can fire the read
 * deliberately instead of on every PTT press. */
__attribute__((unused)) static void dmr_s_coddump(void){ if(g_dmr_tx_coddump) dmr_tx_codecdump(); }
/* Is the hardware actually in this mode? Distinct from g_mode, which is only the saved setting: radio_cfg_load
 * restores g_mode = MODE_DMR at boot and nothing arms anything, so a display reading g_mode would say "DMR ENC" while
 * the radio sits in analog. Set here, where the baseband is really configured, and cleared by the RX teardown. */
static uint8_t g_mode_armed = 0;
/* Two questions, two flags:
 *   g_mode_armed  = the baseband is armed for DMR RX right now. Used by the RX service and by the PTT fast path to
 *                   decide whether the cold entry can be skipped.
 *   g_sct_in_dmr  = the baseband holds DMR configuration at all. Used to decide whether PTT may key the DMR relay
 *                   rather than fall back to a bare analog carrier.
 * tx_key leaves the chip in DMR TX config: still DMR, no longer RX-armed. One variable answering both makes the next
 * PTT press after any TX key a plain carrier. */
static uint8_t g_sct_in_dmr = 0;
/* Baseband-lifetime guard for g_sct_in_dmr. It is set once at DMR entry and deliberately stays 1 across a key, but it
 * has no invalidate, so a bare `if(g_sct_in_dmr)` reads stale-true after any baseband reset (sct_reset_stock bumps
 * g_sct_gen: PLL/error recovery, mode reload, `sct boot`), and the front-panel PTT entry-skip would key on top of a
 * baseband that lost its DMR config (stuck TX / deaf after the over). The console `dmr2 tx` path enters
 * unconditionally and is immune. Same shape as g_sct_warm's guard (voice.inc.c): set the generation only where
 * g_sct_in_dmr = 1, test only through sct_in_dmr_valid(). */
static uint32_t g_sct_in_dmr_gen = 0u;
static int sct_in_dmr_valid(void){ return g_sct_in_dmr && (g_sct_in_dmr_gen == g_sct_gen); }
/* The mode-arm generation guard, the arm's half of hw_gen_check(). g_sct_gen counts baseband lifetimes: every reset
 * bumps it, and hw_gen_check() uses it to invalidate the engine's field shadow so every field is re-sent. The mode
 * arm needs the same: after a reset nothing else re-runs run_table(dmr_rx_enter), the table that puts the chip into
 * DMR RX, so g_mode_armed and g_sct_in_dmr would outlive the chip state they claim. The console path hides it
 * (dmr_drv_enter has no early-out and `dmr2 rx` calls it before every listen); the background service never
 * re-enters, so it would poll an unconfigured chip (armed=1, cd-notready 100%, nothing delivered).
 * Warning: the guard must re-arm, not disarm. Clearing g_mode_armed at the reset site makes radio_rx_service return
 * early on !g_mode_armed and the radio comes up deaf, because nothing but dmr_drv_enter re-enters and only console
 * commands call it. Validate in the guard and recover; never invalidate and give up.
 * Self-limiting: the generation moves only on a real reset, so this fires once per reset, not on a timer;
 * g_radio_rearms makes it observable. */
static uint32_t g_radio_arm_gen = 0;   /* the SCT lifetime the current DMR RX arm was established under */
static uint32_t g_radio_rearms  = 0;   /* times the guard re-entered DMR because the chip had been reset */
static uint8_t  g_boot_arm_regen   = 0;   /* 1 = the pending arm is the generation guard's (reload allowed) */
/* FM -> DMR on a chip that still holds the DMR front. Stock's FM -> DMR is the dirty-field converge of the fields the
 * FM switch changed: stop, the DMR `6c`, PROCESS_MODE 82 / CC / CALL_SLOT, restart, the AT1846S DMR map,
 * `3d 39 3c(c0) 6b 2c`, restart: ~106 ms. No `2d`, no `79`, no VOCODER_SEL `10 04` (the full front's 1.57 s vocoder
 * load), no EQ, no codec relays. A warm FM visit sends none of the front, so the chip still holds it while the DMR
 * arm that loaded it belongs to this lifetime: g_radio_arm_gen (stamped where an arm completes, below) == g_sct_gen
 * (moved by every reset: sct_reset_stock, rf_poweron, the adcsweep rail cycle, the cold FM entry's reset included).
 * g_sct_in_dmr cannot say this: mon_set_mode clears it on leaving DMR. 0 = no arm yet in any lifetime. */
static int dmr_front_held(void){ return g_radio_arm_gen != 0u && g_radio_arm_gen == g_sct_gen; }
/* The records the FM switch changed, put back as DMR's (stock's slots), sent through the trunk's per-unit
 * substitution as every other sender's: 39 = dmr_modcal_fill, 3c = the flag by g_mode (c0 on DMR), 2c =
 * dmr_modgain_wire. Note: the order is deliberately this firmware's. They go where the full entry sends its front
 * (after the receiver idle, before the tail, whose closing CARRIER_READY 02 commits them), not after the AT1846S
 * writes as stock interleaves them. Separate chips; the committing restart still follows every record. */
ARM_TABLE(dmr_fm_return_front,
    S_RAW(0x05, DMR_REC_6C),                 /* SQ_LEVEL, the DMR record (FM left ANA_REC_6C)                         */
    S_RAW(0x00, DMR_REC_3D),                 /* CTC/DEMOD template                                                    */
    S_RAW(0x00, 0x39,0x08,0x00,0x08,0x00,0x08,0x00,0x01,0xf4,0x08,0x00,0x05,0xbb),   /* DC_OFFSET (SUB_MODCAL39) */
    S_RAW(0x00, DMR_REC_3C),                 /* ANALOG_CONFIG, flag c0, analog off (FM left c2 on a wide channel)     */
    S_RAW(0x00, DMR_REC_6B),                 /* MISC_GAIN                                                             */
    S_RAW(0x05, 0x2c, 0x0d, 0xac)            /* MOD_GAIN (SUB_MODGAIN; digital = dmr_modgain_wire)                    */
);
static uint16_t g_radio_reloads    = 0;   /* SCT reloads the guard performed (dmr2 stat: sct-reloads=) */
static uint16_t g_svc_rearm_stale  = 0;   /* per-call re-arms SKIPPED because the chip lost the DMR arm */
static uint16_t g_svc_rearm_moved  = 0;   /* onset re-arms dropped: the radio moved (key, mode, capture,
                                           * reset) while the arm waited for g_bus */
static uint8_t  g_svc_stale_noted  = 0;   /* this carrier session's skip is already counted */
static uint16_t g_keeparm_n     = 0;   /* keep-armed re-arms since boot (dmr2 stat); see boot_arm_service() */
static uint32_t g_txk_apply_ms = 0, g_txk_arm_ms = 0;   /* tx_key split: PA/retune vs the TX field arm */
static uint32_t g_txk_rf_ms = 0;   /* tx_key entry -> the arm's first 0x43 burst (stock: 118 ms) */

/* The PTT timeline: t0 at the button, then a mark at each stage of the key, so anomalies in a press show. The other
 * instruments (arm_prof per-step ms, `sct tape` per-byte wire timeline, g_txk_*_ms) all start at arm start, so the
 * press -> arm-start segment (where bus waits live) is otherwise unmeasured, and they are RAM snapshots overwritten
 * by the next press; PLOG_KEY persists the record for a radio keyed by hand off the cable. Marks are cheap (a DWT
 * read + two stores) and bounded (PTTT_N); saturating, so a pathological press records 65535 rather than wrapping
 * into a small number that would read as healthy. */
#define PTTT_N 8
enum { PTTS_PRESS = 0, PTTS_RXOUT, PTTS_APPLY, PTTS_ARM, PTTS_RF, PTTS_UNKEY };
static const char *const g_ptts_name[] = { "press", "rx-out", "pa+tune", "tx-arm", "RF-up", "unkey" };
static uint32_t g_ptt_t0 = 0;              /* DWT at the debounced edge; 0 = no press being timed */
static uint32_t g_ptt_t0_ms = 0;           /* k_ticks at the same edge: the stage clock (DWT wraps at 35.8 s) */
static uint8_t  g_ptt_stage[PTTT_N];
static uint16_t g_ptt_at[PTTT_N];          /* ms SINCE t0 — absolute offsets, so the timeline reads directly */
static uint8_t  g_ptt_k = 0;
static uint16_t g_ptt_presses = 0;         /* presses this boot */
static uint16_t g_ptt_worst_ms = 0;        /* worst press->RF seen this boot */
static uint16_t g_ptt_miss0 = 0;           /* g_arm_missed at the press: the record carries the delta.
                                            * g_arm_missed is cumulative (only ever ++, never reset), so a raw value
                                            * reads as a growing per-press figure (R-M1). */

static void ptt_t0_stamp(void){
    uint32_t t = DWT_CYCCNT;
    g_ptt_t0 = t ? t : 1u;                 /* 0 is the "not timing" sentinel, so never store it */
    g_ptt_t0_ms = k_ticks;
    g_ptt_k = 0; g_ptt_presses++; g_ptt_miss0 = g_arm_missed;   /* baseline the cumulative counter */
    if(g_ptt_k < PTTT_N){ g_ptt_stage[g_ptt_k] = PTTS_PRESS; g_ptt_at[g_ptt_k] = 0; g_ptt_k++; }
    /* The tape starts at the button: firing here spans press -> entry -> arm (an arm-only trigger misses the entry,
     * which dominates press -> RF). Flag-only (four stores, no bus work) and a no-op unless `sct tape key` armed it.
     * The call at the TX arm stays: first fire wins, and it is the trigger for a console `dmr2 tx`, which has no
     * button. */
    tape_trig_fire();
}
static void ptt_mark(uint8_t stage){
    if(!g_ptt_t0 || g_ptt_k >= PTTT_N) return;
    /* k_ticks, not DWT: the UNKEY mark lands after an over of up to MP_PA_INTERLOCK_S, and DWT_CYCCNT wraps every
     * 35.79 s, so a long over's unkey would read back as a small, healthy-looking offset. */
    uint32_t ms = (uint32_t)(k_ticks - g_ptt_t0_ms);
    g_ptt_stage[g_ptt_k] = stage;
    g_ptt_at[g_ptt_k]    = (uint16_t)(ms > 65535u ? 65535u : ms);
    g_ptt_k++;
}
/* The outcome record, called immediately after tx_key returns, not after unkey. plog lives in .noinit and survives a
 * reset, so a hand-keyed session can be read back with `log`. Units are 10 ms, saturating at 255 (2.55 s): a worse
 * press reports the ceiling rather than wrapping to a small number that would read as healthy.
 * The position matters: written after tx_sustain and tx_unkey, a press that hung or aborted anywhere in the over
 * would leave no record and the log would hold only the successes. RF-up is already known here and PLOG_PRESS has
 * already marked the attempt, so a PRESS with no KEY after it identifies the failure. */
static void ptt_key_record(const engine_ctx *c, uint32_t f0){
    uint16_t rf = 0, rxo = 0;
    for(unsigned i = 0; i < g_ptt_k; i++){
        if(g_ptt_stage[i] == PTTS_RF)    rf  = g_ptt_at[i];
        if(g_ptt_stage[i] == PTTS_RXOUT) rxo = g_ptt_at[i];
    }
    uint8_t st = (uint8_t)((rf ? 1u : 0u) | (c->enc ? 2u : 0u) | (hop_N() ? 4u : 0u));
    uint16_t miss = (uint16_t)(g_arm_missed - g_ptt_miss0);          /* DELTA, not the cumulative total */
    plog_add(PLOG_KEY,
             (uint8_t)(rf  / 10u > 255u ? 255u : rf  / 10u),
             (uint8_t)(rxo / 10u > 255u ? 255u : rxo / 10u),
             (uint8_t)(miss > 255u ? 255u : miss), st);
    if(g_fault_tot != f0){
        puts_("  Warning: THIS PRESS RAISED "); putdec(g_fault_tot - f0);
        puts_(" fault(s), last E-"); puthex(g_fault_last, 4);
        puts_(" — `fault` for the ring, `log` for the history\n");
    }
    if(!rf) puts_("  Warning: RF-up was never stamped for this press — the arm did not reach its first "
                  "burst. That is a FAILED KEY, not a slow one.\n");
}

/* Print the timeline as OFFSETS and the gaps between them — the gap is where an anomaly shows. */
static void ptt_timeline_print(void){
    if(!g_ptt_k){ puts_("  ptt: no press timed yet\n"); return; }
    puts_("  ptt timeline (ms from the button):");
    uint16_t prev = 0;
    for(unsigned i = 0; i < g_ptt_k; i++){
        puts_("\n    +"); putdec(g_ptt_at[i]);
        puts_("  "); puts_(g_ptts_name[g_ptt_stage[i] < 6u ? g_ptt_stage[i] : 0u]);
        if(i){ puts_("   (+"); putdec((uint16_t)(g_ptt_at[i] - prev)); puts_(" ms)"); }
        prev = g_ptt_at[i];
    }
    puts_("\n    presses="); putdec(g_ptt_presses);
    puts_("  worst press->RF="); putdec(g_ptt_worst_ms); puts_(" ms");
    puts_("   (stock's whole key-down is 118 ms)\n");
}

/* fwd: defined with the FH dwell state below; dmr_drv_enter re-drives it when the entry tune fails to lock. Same
 * tentative-definition idiom as g_vco_cal_khz in rf.inc.c. */
static uint32_t g_fh_last_ctr;
/* One arm, two depths. `front` = run the whole dmr_rx_enter (the one-time demod hunt front: CODEC_SELECT, the
 * VOCODER_SEL 0x04 reload, the six EQ blocks and their settles, SQ_LEVEL, the gains; then the tail); !front = the
 * tail only (dmr_rx_armtail(): codec relays + baseband arm). Everything else (hw_gate_forget, the AT1846S RX
 * tune/fork/output stage, the armed/lifetime flags) is the same code for both, so the re-arm cannot drift from the
 * entry. dmr_drv_enter() is the entry (front always); dmr_drv_rearm() is the post-transmit return to receive (front
 * only when the chip no longer holds it). */
static uint32_t g_rearm_tail = 0, g_rearm_full = 0;   /* which depth each dmr_drv_rearm ran (re-arm + data pre-key) */
static void dmr_drv_arm(const engine_ctx *c, int front){
    /* Put the baseband into DMR mode, RX-armed, through the guarded table. The guard (the 0x10 VOCODER_SEL echo wait
     * before the PM move, built into S_RAW(0x00,0x10,0x0c), stock's one-send-one-wait shape) stops the accumulating
     * baseband wedge an unguarded entry causes. */
    g_arm_ctx.enc = c->enc; g_arm_ctx.cc = c->cc; g_arm_ctx.khz = c->khz;
    /* read BEFORE the setter below. The chip's state as well as the mode: a DMR boot arrives here with g_mode already
     * DMR while the boot's analog channel entry still runs the receiver (sct_ana_rx_live, #159). from_fm = the
     * operator's FM -> DMR switch alone: it, not the chip's state, is what `audio ste` counts as an FM return. */
    const int from_fm = (g_mode == MODE_ANALOG);
    const int from_analog = from_fm || sct_ana_rx_live();
    /* from FM on a chip that still holds the front: the tail + the FM-changed records, not the 2 s cold front */
    const int fm_return = front && from_analog && dmr_front_held();
    const uint32_t t_arm0 = g_boot_ms;
    if(fm_return) front = 0;
    (void)hw_off7a_refresh((int)pwr_stock_pl(g_tx_pl));   /* 0x7a follows the TX power class (staged) */
    mon_set_mode(MODE_DMR);         /* through the one setter (it resets the wire epoch); set first, so
                                     * managed-field writes wire as type 0x05 (arbiter) */
    /* From FM, idle the receiver first, as stock's FM -> DMR opens (HPL mute `40 00 01 10 40`, `05 19 00`,
     * `05 18 00 00 00`, ... `05 1a 82`) before any DMR field. The cold table (`00 2d 01`, `05 79 …`, `00 10 04`) sent
     * straight onto the analog baseband with its receiver still at WORK_MODE 01 made it go silent ~2 s on `00 10 04` in
     * 3 of 32 switches and answer errcode 04 to everything after (E-0202 + reload). dmr_rx_leave_tbl is that stock move
     * (mute, carrier 0, idle, PM 82), reused, not a second copy. */
    if(from_analog) dmr_drv_rx_leave();
    /* An entry must not trust the shadow. The dirty-field logic suppresses a field equal to its shadow: 0x1a by the
     * trunk's gate (sct_field_send_m_real; gate_slot covers 0x1A/0x18/0x10, and S_RAW cannot escape it because the
     * gate is on the trunk every writer passes, not in sct_send()), 0x77 by hw_set(F_CC) + converge. So the second and
     * later entries would send neither PROCESS_MODE=HUNT nor DMR_CC, and without HUNT the baseband never syncs
     * (delivered 285 -> 1 -> 0 over three calls). `sct boot 0` empties the shadow (sct_modeshadow_invalidate()),
     * `sct ensure` does not, which is why only a booted baseband entered in full. hw_gate_forget() is the primitive for
     * this: always safe, at most one redundant write; an arm is once per call. */
    hw_gate_forget();
    /* The baseband's DMR-RX config (including the type-0x40 codec relay) is in dmr_rx_enter. The AT1846S 4FSK signal
     * path is applied here: rf_tune tunes the channel; digital_rx_at1846_fork(1) routes the discriminator to the
     * baseband (reg0x40 bit0), bypasses the voice filters (reg0x58) and sets the 12.5 kHz digital band (reg0x30) and
     * the D878 demod DSP block; digital_rx_output_stage enables the RX audio output. These are AT1846S I2C / GPIO, not
     * baseband HPI, and follow stock. */
    if(fm_return) run_table(dmr_fm_return_front);         /* the records FM changed, as DMR's (before the latch) */
    dmr_rx_arm_latch();   /* the Clear RX decision for this arm, read once */
    run_table(front ? dmr_rx_enter : dmr_rx_armtail());   /* full entry, or the per-call tail only */
    dmr_rx_arm_note(front);   /* what this arm did (COND_RXRELAY) */
    g_rx_hpl_unmuted = 1;            /* dmr_rx_enter now leaves HPL UNMUTED at 0x19, as stock does */
    if(!g_dmr_enter_skip_tune){      /* TX path: skip the AT1846S RX tune + the RX demod/output; the TX key re-tunes
                                      * biased and has its own digital setup. These RX steps write 0x30=0x4026 (a rx_on
                                      * latch) that relocks the PLL at the unbiased word (+349 vs the ber's -2816), so
                                      * the +3875 bias would overshoot to +4224 instead of +1059. Skipping them
                                      * keeps the PLL at the prep's unbiased (-2816), so the TX key's bias relocks
                                      * at +1059. */
        /* With FH armed, start on the net's current time-locked channel, not the configured g_cur_khz, so a fresh RX
         * arm / boot / flash lands on the sequence at once and fh_hop_tick (cold path) keeps it there.
         * fh_net_khz_at() returns 0 when FH is off, so a non-hopping channel falls back to c->khz. (RX/boot arm only:
         * the TX path sets g_dmr_enter_skip_tune and re-tunes biased in its key path.) */
        uint32_t tune_khz = c->khz;
        int on_sched = 0;
        /* The pairing park owns the frequency, not just the hopping: a joiner put into `dmr2 rx data` to receive the
         * offers lands here, and retuning it to the schedule channel takes it off the rendezvous (with mismatched
         * plans each radio derives a different schedule channel and they walk apart). Suppressing the hop but leaving
         * the entry free to retune is half a park. */
        /* Is this a derived channel at all? Do not test `tune_khz != c->khz`: that asks whether the derivation moved
         * the radio, not whether the target is derived. A radio already on the rendezvous (or on the current schedule
         * channel) derives the kHz it is on and would get the single-attempt rf_tune, the path that fails. */
        const uint32_t pr0 = g_pair_park_restored;          /* a park that ends in the next call restores home */
        int derived = (pair_hop_parked() || hop_N() != 0);
#ifndef ARM_FAULT_STALE_PARK_KHZ     /* R-C3 */
        if(g_pair_park_restored != pr0) tune_khz = g_cur_khz;   /* c->khz is the rendezvous the over keyed on: stale now */
#endif
        { uint32_t nk = net_active_khz(tune_khz);           /* the one derivation (rtc_hop.inc.c) */
          if(nk != c->khz){ tune_khz = nk; on_sched = !pair_hop_parked(); } }
        /* The verdict is used: when the entry tune does not lock on a scheduled channel, invalidating g_fh_last_ctr
         * makes fh_hop_tick treat the next service tick as a fresh dwell edge, so hop_land() re-attempts within ~1
         * tick instead of up to a whole FH_DWELL_S (stock's converge contract: no inline retry, re-drive on the next
         * pass). A derived channel lands the way the idle hop lands it: hop_land() tries the cal-free write first and
         * calibrates only on a real unlock (as stock's frequency set does: sub-band + 0x29/0x2A only), and makes a
         * second attempt; a single-attempt entry tune left the receiver deaf where the idle hop path landed 94 of 94.
         * Its counters (cal-free / escalated / still-deaf) are reported by `rf pllwd`, beside the hop's. A plain
         * channel change is a real change and takes rf_tune's full cal.
         * Warning: do not route a re-entry on an unchanged plain frequency to hop_land. rf_tune's unconditional latch
         * pulse is load-bearing for RX (rf.inc.c: "it is 2 ms and it is the no-carrier fix"); without it the receiver
         * went deaf (4 of 12 overs delivered against 12 of 12) although the PLL faults the pulse causes disappeared. A
         * real fix must keep the latch and stop losing the relock: `rf pllwd` never-locked -> 0 with delivery held at
         * 12/12. */
        int landed = derived ? hop_land(tune_khz) : rf_tune(tune_khz);
        if(!landed && on_sched) g_fh_last_ctr = 0xFFFFFFFFu;
        digital_rx_at1846_fork(1);       /* route the AT1846S 4FSK discriminator -> SCT (reg0x40 bit0)       */
        digital_rx_output_stage();       /* ...and it holds DMR config for this SCT lifetime (see below) */
    }
    g_mode_armed = 1;                /* the SCT is now really in DMR — the display may say so */
    g_sct_in_dmr = 1;                /* ...and it holds DMR config for THIS SCT lifetime (see below) */
    g_sct_in_dmr_gen = g_sct_gen;    /* bind it to this baseband lifetime: sct_in_dmr_valid() goes
                                      * false on the next reset, so the front-panel PTT re-enters */
    if(from_fm){ if(fm_return) g_fmret_fast++; else g_fmret_full++; g_fmret_ms = g_boot_ms - t_arm0; }
    g_radio_arm_gen = g_sct_gen;     /* the arm belongs to this baseband lifetime. Stamped at the one place an
                                      * arm is established, so every caller (boot arm, console listen, PTT re-arm)
                                      * is covered without remembering to. */
    /* No register dump here: a full AT1846S dump printed from inside the entry cost ~1.7 s of a PTT press while the
     * over holds g_bus (the radio unresponsive). Of the callers that reach enter(), only the console `dmr2 rx` wants a
     * dump, so it lives at that one site and every latency-sensitive path is fast by construction. */
}
static void dmr_drv_enter(const engine_ctx *c){ dmr_drv_arm(c, 1); }
/* The post-transmit re-arm: stock's return to receive, not a channel entry. A full entry at the end of every over
 * costs ~2.1 s (VOCODER_SEL = 0x04, the AMBE+2 reload, ~1.6 s; CODEC_SELECT ~140 ms; the EQ settles 250 ms): channel
 * setup redone per over. Stock's un-key after a data call rewrites the AT1846S RX block and then the baseband arm
 * (18=01 6f=00 02=18 ff06 3e=0c 19=0a, then on NEW_EVENT 0x0c 19=00 18=01 6f=00 3e=00 02=08 ff00 02=18 ff06 3e=0c
 * 19=02, 10=10, 1a=82) and none of the front: no 0x2d, no 0x10=0x04, no 0x70 EQ, no 0x79/0x1c/0x69/0x68. That is the
 * tail (dmr_rx_armtail, also the service's per-call arm) plus the RX tune, which is what !front runs (R-R7).
 * Precondition (post-TX caller): the caller has un-keyed through hw_leave_dmr_tx, which puts VOCODER_SEL back to 0x10
 * with stock's 91 ms settle, the one front field TX changes; nothing else in the front has a TX-side writer. (Pre-key
 * caller, ctlb_tx_over: VOCODER_SEL may still be a received call's 0x0c here, which is fine: dmr_data_arm's first
 * step selects 0x0c with its echo wait.)
 * Fallback: a chip that no longer holds the front (a baseband reset in this lifetime: sct_in_dmr_valid(), the guard
 * the service's tail uses) gets the full entry. */
static void dmr_drv_rearm(const engine_ctx *c){
    int front = !sct_in_dmr_valid();
    if(front) g_rearm_full++; else g_rearm_tail++;
    dmr_drv_arm(c, front);
}

/* The baseband's self-generated test pattern (`voice dmr ber`): hold WORK_MODE=TX with a Debug byte so the baseband
 * generates the pattern itself (CT3258 Table 1-23, decimal: 11 = DMR BER, a full decodable frame stream; 2 = raw
 * 4FSK FS1, modulator only; 9 = 1031 Hz tone; 5 = BER test). It isolates the baseband modulator and the RF path from
 * host framing and from the vocoder input, which is why the carrier-offset measurements use it.
 * A separate table rather than a flag through dmr_tx_arm: everything from S6 on opens a call (CHAN_D bracket, 3e=60
 * MCU relay, WORK_MODE=02 via type 0x05, the LC group), and the debug hold must not have a call opened over it. This
 * keeps S1..S5, the modulator setup, and stops. */
ARM_TABLE(dmr_ber_arm,
    S_RAW  (0x00, 0x10, 0x0c),             /* one send + its echo wait (as dmr_tx_arm)               */
    S_CALL (dmr_s_pm_fresh),               /* the PM write below always reaches the wire (stock)       */
    S_FIELD(F_PROCMODE, 0x02),             /* 0x1a PROCESS_MODE = 02                                 */
    S_CALL (dmr_s_cc),                     /* 0x77 DMR_CC                                            */
    S_RAW  (0x00, 0x2a, 0x00),             /* 0x2a SET_SCRKEY = 00                                   */
    S_CALL (dmr_s_modcal),                 /* 0x39 modcal — per-unit DC-offset + DIGI gains (VAR6)   */
    S_CALL (dmr_s_modgain)                 /* 0x2c MOD_GAIN = dmr_modgain_wire(khz)                  */
);

static uint32_t g_txk_refused = 0;   /* voice/data keys refused by rf_tx_carrier (dmr2 stat txk-refused=) */
static int  call_enc_owned(void);                               /* call_wire.inc.c (later): a call holds g_enc_on */
static uint8_t enc_operator(void);                              /* call_wire.inc.c (later): the operator's choice */
static void call_enc_adopt_saved(uint8_t enc, uint8_t pttp);    /* ... hand it the value to restore at VOICE_STOP */
static void call_enc_saved(uint8_t *enc, uint8_t *pttp);        /* ... and read the value it would restore */
/* The `dmr2 rx` listen is the third owner of the plain/enc pair (after the operator and a call): while it holds the
 * window's token in g_enc_on, the operator's choice lives here. enc_operator() shows and saves it and
 * enc_set_operator() changes it (call_wire.inc.c), so the menu never reads, and Save never persists, the listen's
 * token. */
static uint8_t g_listen_enc_held, g_listen_enc_save, g_listen_pttp_save;
/* The hand-back between the encryption owners (operator setter, `dmr2 rx` listen, call VOICE_START/STOP) is a
 * test-then-write on two flags, run from the console, the menu and the call FSM's threads, so each runs under the
 * call FSM's lock (recursive; VOICE_START/STOP already hold it in call_do). Tentative here, defined in
 * call_wire.inc.c. */
static k_mutex g_call_mx;
static uint8_t g_dmr_tx_armed = 0u;   /* 1 = the voice arm ran, 2 = the data arm (the un-key's terminator wait
                                       * differs); 0 = no TX arm ran for this key. The un-key owes a terminator only
                                       * when set: a refused key (band, battery) leaves the baseband RX-armed, and a
                                       * terminator pumped into a receiving baseband is answered 17 01 (reset +
                                       * reload + E-0202). */
static void off7a_for_key(uint32_t khz, uint8_t apc);   /* below (dmr_data_key's neighbour): this over's 0x7a class */
static void dmr_drv_tx_key(const engine_ctx *c){
    g_pahot_seq_key = g_pahot_seq;   /* this over's PA-hot window baseline (re-stamped at the key-up
                                      * edge; a refused key keeps it, so txlast reports 0, never the previous over's
                                      * window) */
    /* The baseband is leaving DMR RX: from here the chip is in TX config, not the RX config g_mode_armed advertises.
     * The PTT fast path skips the pre-key entry when armed, so without this the over would leave the baseband in TX
     * config with armed=1 and the next press would skip the entry it needs. */
    g_mode_armed = 0;   /* RX-armed no longer; g_sct_in_dmr stays 1 — the chip is still DMR */
    g_dmr_tx_armed = 0u;   /* set once the TX arm below has run */
    /* ...and the key is a teardown like the 0x0d one: the reply after our over is a new call, but the received
     * call's 0x0d that lands during the over is re-baselined away at the un-key, so without this its decrypt queue
     * survives and the reply runs (covered) on the previous call's locked session. Same owed arm as the 0x0d path
     * (site 3). */
#ifndef KEY_FAULT_NO_TEARDOWN     /* R-C3 */
    dmr_rx_ring_init(); if(g_dmr_rxtrans != 0u || radio_rx_call_active()){ aesfh_voice_rx_drop_queue(&g_vrx); g_rx_call_torn = 1u; }
#endif
    dmr_rx_sd_drop();   /* the key ends a self-decoded call too (else it stays up through our over) */
    g_dmr_rxtrans = 0; g_rx_slot_base = g_ctl_7f;  /* the whole 0x0d teardown: the key ends any received
                         * call (stock re-arms RX to HUNT after an over). The slot base: a stale one promotes the first
                         * tick after the over to PM=0x02 on an idle channel (deaf). The RX FSM: left at 2 (call active)
                         * by a short over, the next call's SLOT_FOUND promotion would be skipped. The re-inject ring
                         * (above): the dead call's cleartext would be re-injected at the head of the reply. State
                         * only. */
    rx_callslot_forget();   /* the key ends the received call: an answer owed to it would go out as `6f 01` into
                             * the next idle hunt after the over, and the TX arm owns CALL_SLOT now */
    fh_over_hold(c->khz);   /* between overs: this over keeps the band it keys on */
    g_arm_ctx.enc = c->enc; g_arm_ctx.cc = c->cc; g_arm_ctx.khz = c->khz;
    g_dmr_dlv = g_dmr_rly = 0;
    g_dmr_lc_priv = c->enc ? 1u : 0u;                     /* privacy LC (FID 0x10 / SVC 0x40) for encrypted */
    g_tx_voice_enc = g_dmr_lc_priv;                       /* what this over airs (cleared at the un-key) */
    mon_set_mode(MODE_DMR);                               /* BEFORE any converge -> hw_wire_type = 0x05 */
    voice_keyup_fresh(c->enc);    /* fresh CSPRNG nonce per key-down: the chokepoint, voice.inc.c */
    /* tx_key in two timed halves: hw_apply keys the PA and does the biased retune (a VCO calibration and a PLL lock,
     * real hardware settle); run_table is the TX field set. Stock's whole key-down is nine fields in 118 ms. */
    { uint32_t _t = DWT_CYCCNT;
      uint8_t apc = rf_apc_eff(c->khz); uint8_t cap = rf_apc_turbo_cap(c->khz); if(apc > cap) apc = cap;
      off7a_for_key(c->khz, apc);                         /* the 0x7a class of the level keyed */
      hw_target tx = { .khz = c->khz, .dir = HW_TX, .narrow = 1, .apc = apc }; hw_apply(&tx);  /* key PA (stock: tx_on first) */
      /* A refused key (rf_tx_carrier: band / battery) stops here: the slot gate and the baseband TX arm after it
       * would run a whole over (WORK_MODE=2, the vocoder, the burst pump) into an un-keyed radio. */
      if(!g_tx_active){ g_txk_refused++; return; }
      /* Arm the TDMA slot gate: the same two lines for the same reason as dmr_tx.inc.c's dtx_run (rationale,
       * placement and safety argument there). `dmr2 tx`, the command every bench recipe keys with, runs
       * DMR_DRIVER.tx_key, i.e. here; one armed path out of three is indistinguishable from a dead gate. Checked by
       * check_slotgate_wiring.py, which requires every keying path (and hw_dmr_tx_sctcommanded) to carry it. */
      slotgate_arm(apc);
      g_txk_apply_ms = (uint32_t)(DWT_CYCCNT - _t) / CYCLES_PER_MS;
      ptt_mark(PTTS_APPLY); }                              /* PA up + retune done */
    { uint32_t _t = DWT_CYCCNT;
      tape_trig_fire();   /* if `sct tape key` armed it, recording starts here: the TX
                           * arm is the only window that holds the call-open LC group. Inert otherwise (one
                           * predictable branch; it does not touch the wire). */
      run_table(dmr_tx_arm);                              /* arm -> WORK_MODE=0x02 opens the call */
      g_dmr_tx_armed = 1u;                                /* in TX now: the un-key owes the baseband a terminator */
      g_rx_hpl_unmuted = 0;                               /* the TX arm mutes HPL too — same invariant */
      g_txk_arm_ms = (uint32_t)(DWT_CYCCNT - _t) / CYCLES_PER_MS;
      arm_time_snap(&g_prof_tx);                          /* keep the profile — the re-arm would overwrite it */
      g_txk_rf_ms = g_arm_rf_up ? (uint32_t)(g_arm_rf_up - _t) / CYCLES_PER_MS : 0u;
      ptt_mark(PTTS_ARM);                                  /* TX arm table done */
      if(g_arm_rf_up && g_ptt_t0){                         /* RF-up is a DWT stamp, not a duration */
          uint32_t r = (uint32_t)(g_arm_rf_up - g_ptt_t0) / CYCLES_PER_MS;
          if(g_ptt_k < PTTT_N){ g_ptt_stage[g_ptt_k] = PTTS_RF;
              g_ptt_at[g_ptt_k] = (uint16_t)(r > 65535u ? 65535u : r); g_ptt_k++; }
          if(r > g_ptt_worst_ms) g_ptt_worst_ms = (uint16_t)(r > 65535u ? 65535u : r);
      } }
      /* g_txk_rf_ms is arm start -> first burst, not press -> RF (add hw_apply and the entry before it for that):
       * the span stock's 118 ms covers, so the only one comparable to it. */
}
/* ---- the DMR data-call arm (control transport): not the voice arm ----
 * Stock's data key-down is lean: WORK_MODE=2, DMR_CC, call slot, then the burst queue, with none of the voice-relay
 * machinery (no VOCODER_SEL/echo, no PROCESS_MODE=0x02, no VOCODER_CMODE=0x18, no VOCODER_IO=0x60 relay engage, no
 * CHAN_D relay bracket, no voice-LC group). Data-type 0x43 bursts aired through the voice arm open a voice call and
 * are framed as voice: the baseband airs the train, slot-paced, but the far end never syncs it as data.
 * Field by field:
 *  - modcal (0x39) + MOD_GAIN (0x2c): stock sends them at data channel entry, not at key-down. The control path
 *    enters through dmr_rx_enter (RX-armed: no TX modulator), so they must run here or the deviation is wrong; they
 *    lead because they must land before the call opens.
 *  - WORK_MODE=2 (0x18), DMR_CC (0x77 type 5), DMR_CALL_SLOT (0x6f): stock's; the call-slot value is stock's key's
 *    0x80 | 0x40 | slot for a plain DMR channel (dmr_tx_callslot(), 0xC1 on TS1).
 * The arm is a deliberate hybrid (R-R2). Stock's data PROCESS_MODE is established at a data channel entry this
 * firmware does not perform, and the bare stock key-down (WM=2 + CC + call slot, no PM/vocoder) from an RX-armed start
 * (PM=0x82 HUNT) does not pace: the baseband never enters the L2-active state, the bursts go out un-paced (gaps all
 * 255 ms) and `ctl send` fails. The voice arm does reach the paced L2 state, so this is the voice arm with only the
 * voice-framing steps removed:
 *   kept   : VOCODER_SEL 0x0c + echo, PROCESS_MODE 0x02 (these reach the paced L2 state), DMR_CC, SET_SCRKEY,
 *            modcal, MOD_GAIN, VOCODER_IO=0x00 clear, CARRIER_READY x2, DMR_CALL_SLOT, WORK_MODE=2;
 *   dropped: the crypto/CHAN_D relay bracket (dmr_s_cryptoinit, voice AMBE), VOCODER_CMODE 0x18, VOCODER_IO=0x60
 *            (relay engage: makes the baseband expect and relay AMBE), the voice-LC group (it opens a voice call),
 *            and the voice arm's codec HPL mute (TX speaker muting for a voice call, not framing; it would add a
 *            gated HPL writer). The preambles, header and blocks are the data call's own content.
 * The FrameProperty nibble (6 = data header, 7 = block) selects data framing at the baseband. */
ARM_TABLE(dmr_data_arm,
    S_RAW  (0x00, 0x10, 0x0c),             /* one send + its echo wait (as dmr_tx_arm)                */
    S_CALL (dmr_s_pm_fresh),               /* the PM write below always reaches the wire (stock)        */
    S_FIELD(F_PROCMODE, 0x02),             /* PROCESS_MODE 0x02: reaches the paced L2 state (keep)    */
    S_CALL (dmr_s_cc),                     /* 0x77 DMR_CC type 5                                     */
    S_RAW  (0x00, 0x2a, 0x00),             /* 0x2a SET_SCRKEY = 00                                   */
    S_CALL (dmr_s_modcal),                 /* 0x39 modcal — TX modulator                             */
    S_CALL (dmr_s_modgain),                /* 0x2c MOD_GAIN — deviation                              */
    S_RAW  (0x00, 0x3e, 0x00),             /* 0x3e VOCODER_IO = 00, clear routing (not 0x60 engage)  */
    S_FIELD(F_CARRIER,  0x00),             /* 0x19 CARRIER_READY = 00                                */
    S_FIELD(F_CARRIER,  0x00),             /* 0x19 CARRIER_READY = 00                                */
    /* (no codec HPL mute: see above; dmr_data_key still clears g_rx_hpl_unmuted) */
    S_CALL (dmr_s_callslot),               /* 0x6f DMR_CALL_SLOT, stock's key value                  */
    S_FIELD(F_WORKMODE, 0x02)              /* 0x18 WORK_MODE = 2 (TX)                                */
    /* not here, unlike dmr_tx_arm: dmr_s_cryptoinit, VOCODER_CMODE 0x18, S_CHAND 0x06, VOCODER_IO 0x60 and the S_LC
     * voice group, the four things that voice-frame or open the call */
);

/* Keydown for a DATA call: key the PA + arm the slot gate (as tx_key does), then run the DATA arm.
 * NO voice_keyup_fresh() (that is the VOICE AES session nonce; a control message carries its own
 * nonce via aesfh_ctrl_build) and NO g_dmr_lc_priv (voice privacy LC). */
static uint8_t g_data_key_pl1, g_data_key_apc;   /* the last data over: level asked (1..5, 0 = voice) + DAC APC */
/* The last DATA_KEY_HIST_N data overs' asked levels (pl1), oldest first once full: an ARQ's resends and the receiver's
 * ACKs (a climb per repeat) are a sequence; the last one alone cannot show it. Each entry also keeps the DAC APC it
 * keyed and the control type it carried (msg[0], 0xFF = an ARQ response; set by ctlb_tx_over, the one data keyer):
 * a pairing run is ~20 data overs, and the asked level alone cannot say which over keyed where. */
#define DATA_KEY_HIST_N 24u
static uint8_t g_data_key_hist[DATA_KEY_HIST_N], g_data_key_hapc[DATA_KEY_HIST_N], g_data_key_htype[DATA_KEY_HIST_N], g_data_key_hn;
static uint8_t g_data_key_type;                   /* the control type of the over about to key (ctlb_tx_over) */
static uint32_t g_data_key_n;                     /* every data over keyed, since boot */
/* 0x7a DMR_OFFSET for the level this over keys at. 0x7a is the RF_TIMING slot offset (CT3258 §1.2.79, 41.7 us units),
 * the PA gate's timing against the burst, and stock adds +0x14 (0.83 ms) at PL 0/1 only. Stock has one power per
 * channel, so the class it holds always matches the key. Here a data over keys at its own level (`ctl pwr`, Auto, the
 * pairing ladder's rungs), and the first over after an `rf pwr` change keys before any re-arm restages it from
 * g_tx_pl; a mismatched class measurably loses data overs (a High-class handover keyed at Low APC: 0 of 9 delivered).
 * Deliberate deviation (R-R2): stock re-stages at a level change and never inside a key path; this stages before the
 * PA keys (still off-air, the baseband still in RX), because levels change per over. A ladder rung is an arbitrary
 * APC, so the class is the keyed APC against this unit's High cal APC, byte-identical to stock for stock's four
 * levels (Low/Mid +0x14, High/Turbo raw). The re-arm after the over restores g_tx_pl's class. Way back: git revert. */
static void off7a_for_key(uint32_t khz, uint8_t apc){
    if(hw_off7a_refresh(apc >= rf_apc_level(khz, PWR_HIGH) ? 2 : 0)) hw_converge_locked();
}
static void dmr_data_key(const engine_ctx *c){
    g_mode_armed = 0;                                     /* RX-armed no longer; still DMR */
    g_dmr_tx_armed = 0u;                                  /* set once the data arm below has run */
    /* A data over is not a voice call: its terminator LC (dmr_build_lc) would carry the last voice over's privacy
     * bits (FID 0x10 / SVC 0x40). Cleared here; the next voice key sets it from its own enc. */
#ifndef DATA_FAULT_STALE_LC_PRIV     /* R-C3 */
    g_dmr_lc_priv = 0u;
#endif
    dmr_rx_ring_init(); if(g_dmr_rxtrans != 0u || radio_rx_call_active()){ aesfh_voice_rx_drop_queue(&g_vrx); g_rx_call_torn = 1u; }   /* as dmr_drv_tx_key */
    dmr_rx_sd_drop();   /* as dmr_drv_tx_key */
    g_dmr_rxtrans = 0; g_rx_slot_base = g_ctl_7f;         /* the key ends any received call */
    rx_callslot_forget();                                 /* as dmr_drv_tx_key: an answer owed to the ended call
                                                           * would go out as `6f 01` into the hunt after this data over */
    fh_over_hold(c->khz);                                 /* between overs: a data over keeps its band too */
    g_arm_ctx.enc = c->enc; g_arm_ctx.cc = c->cc; g_arm_ctx.khz = c->khz;
    g_dmr_dlv = g_dmr_rly = 0;
    tx_relay_reset();   /* a data over relays no voice: without the reset the un-key's 4-record pump
                         * would run tx_relay_service against the previous voice over's leftover ciphertext, so a
                         * request could send a stale voice frame into the data TX and bump relayed>0, which
                         * _common.voice_over_witnessed reads as "a voice over" */
    mon_set_mode(MODE_DMR);                               /* wire managed fields as type 0x05 */
    /* c->pl1 != 0: this over is keyed at an explicit level (the Radio Check power ramp); else the radio's setting.
     * Either way the Turbo cal caps it here and g_apc_cap in rf_tx_carrier. */
    { uint8_t apc = rf_apc_pl1(c->khz, c->pl1);          /* the one decoder (pairing rungs included) */
      uint8_t cap = rf_apc_turbo_cap(c->khz); if(apc > cap) apc = cap;
      /* Record what this data over keyed at: `hw txlast` carries no data-call power. The DAC gets min(apc, g_apc_cap)
       * in rf_tx_carrier. Note: a data over ends in the same un-key, which bumps txlast's seq and publishes its kHz
       * with relayed=0, so a txlast read is a voice over's only when its relayed= > 0
       * (_common.voice_over_witnessed). */
      g_data_key_pl1 = c->pl1; g_data_key_apc = (uint8_t)(apc > g_apc_cap ? g_apc_cap : apc);
      { unsigned k = g_data_key_hn;
        if (k < DATA_KEY_HIST_N) g_data_key_hn++;
        else { for (k = 1u; k < DATA_KEY_HIST_N; k++) { g_data_key_hist[k - 1u] = g_data_key_hist[k];
                   g_data_key_hapc[k - 1u] = g_data_key_hapc[k]; g_data_key_htype[k - 1u] = g_data_key_htype[k]; }
               k = DATA_KEY_HIST_N - 1u; }
        g_data_key_hist[k] = c->pl1; g_data_key_hapc[k] = g_data_key_apc; g_data_key_htype[k] = g_data_key_type; }
      g_data_key_n++;
      off7a_for_key(c->khz, apc);                         /* this over's 0x7a class, before the PA keys */
      hw_target tx = { .khz = c->khz, .dir = HW_TX, .narrow = 1, .apc = apc }; hw_apply(&tx);  /* key PA */
      if(!g_tx_active){ g_txk_refused++; return; }   /* refused (band/battery): no gate, no arm, no bursts */
      slotgate_arm(apc); }                                /* keys PA + g_mode=MODE_DMR => must arm */
    run_table(dmr_data_arm);
    g_dmr_tx_armed = 2u;                                  /* in TX: the un-key owes a terminator (2 = data) */
    g_rx_hpl_unmuted = 0;                                 /* the TX path mutes HPL — same invariant */
}

/* Frequency hopping, time-locked. Both radios derive the dwell counter and channel from rtc_read(): channel =
 * f(seed, RTC), so two radios with the same seed and clock retune to the same channel on the same wall-clock boundary
 * with no counter exchanged, and a radio that joins late lands on the same channel, because the channel is a function
 * of the time, not of either radio's history (rtc_hop.inc.c `hop auto`). Do not count bursts instead: the transmitter
 * counts what it relays from the instant it keys and the receiver counts what it delivers only after it syncs, so the
 * two walk different counters (an encrypted hopping call delivers nothing).
 * Dwell trades acquisition against agility. The baseband needs a contiguous on-channel window to achieve its first
 * frame sync, and a short dwell keeps interrupting it. Measured (initial acquisition, per run / throughput):
 *     dwell 2 s : 7.40 / 3.46 s            16.72 frames/s
 *     dwell 8 s : 2.46 / 0.58 / 0.92 s     16.71 frames/s
 *     no hop    : 0.50 s                   16.70 frames/s
 * The rate is the same in every arm, so a longer dwell costs no throughput, only frequency agility, which is the
 * security property hopping exists for. 8 s is what the evidence supports for a working link; shortening it is a
 * deliberate security-vs-acquisition decision, not a tuning knob. A better design would hold the schedule until first
 * sync and then hop at any rate, but the transmitter has no sync signal of its own to follow. */
#define FH_DWELL_S 8u                      /* seconds per channel — bounded by inter-radio RTC skew */
/* Two asserts. (1) Enabling the acquisition schedule (FH_SHORT_N != 0) must stop the build: not because it is unsafe
 * (hopschedhost proves the arithmetic) but because FH_DWELL_S is the single number the UI's dwell row prints, and once
 * dwells differ in length that row has no correct value (idle there is no "current dwell" at all). Whoever enables it
 * must decide what the row says, then relax the assert deliberately. Note the form: an assert written as
 * `FH_SHORT_N != 0u || ...` short-circuits to true the moment the schedule is on and checks nothing. */
_Static_assert(FH_SHORT_N == 0u,
               "the acquisition schedule is ON. FH_DWELL_S is what the UI's dwell row prints and "
               "it is now a lie: dwells differ in length. Decide what that row should say "
               "(fh_dwell_at hands back the CURRENT dwell's len), then relax this assert. "
               "It exists to stop you here.");
/* (2) While the schedule is uniform, the printed number must be the real one: with one dwell per period the UI's
 *     figure has to equal that dwell's length. */
_Static_assert(FH_SHORT_N != 0u || FH_DWELL_S == FH_ACQ_S,
               "while the schedule is uniform, FH_DWELL_S must equal FH_ACQ_S: the UI prints it");
static uint32_t g_fh_hops = 0;             /* hops performed this call */
static uint32_t g_fh_last_khz = 0;
/* The trail: the last FH_TRAIL hops, oldest first, in kHz. The main screen's graph shows the hop sequence scattering
 * across the band from it; every entry is a hop that actually happened (nothing predicts forward). 32 bytes. */
#define FH_TRAIL 8u
static uint32_t g_fh_trail[FH_TRAIL];
static uint8_t  g_fh_trail_n = 0;
/* When each trail entry landed: its dwell counter and the RTC second. A trail of channels alone cannot say whether a
 * receiver was on its own schedule or the sender's; the counter says which dwell the landing believed it was in.
 * Printed as `at=ctr@t` beside `trail=`. 64 bytes. */
static uint32_t g_fh_trail_ctr[FH_TRAIL], g_fh_trail_t[FH_TRAIL];
static uint8_t  g_fh_trail_lk[FH_TRAIL];   /* PLL lock flag at the publish: "landed" only if 1, else "asked" */
static uint16_t g_fh_last_idx = 0;  /* which channel of the set is live (the main screen's hop strip marks it).
                                     * 16-bit: the bench plan has 2000 channels (8-bit wraps: idx 1058 reads as 34) */
static uint32_t g_fh_us = 0;               /* cost of the last hop */
static uint16_t g_fh_rssi_on = 0;          /* RSSI at the first hop (the on-channel reference) */
static uint16_t g_fh_rssi_now = 0;         /* RSSI sampled after hops have been running */

/* ── FH state for the menu ─────────────────────────────────────────────────────────────────────────────────────────
 * "Enabled" and "running" are different questions and the screen must not blur them:
 *   enabled is a configuration fact: a hop set exists, so a call would hop;
 *   running is a measured fact: hops have actually happened, with a count to prove it.
 * A stopped RTC can make two radios agree perfectly on a hop schedule (both read the same frozen constant) while
 * being completely wrong; a menu that prints "ON" when all it knows is "configured" hides that. This is the main
 * screen's `armed` split (what the hardware is doing vs what the setting says) applied to the hop.
 * These are functions because menu_render.inc.c is included earlier in the amalgamation and only functions can be
 * forward-declared across units; g_fh_* are file-scope statics here. */
static int      fh_enabled(void)  { return hop_N() != 0u; }
/* What the screen calls "hopping": a hop set is configured and the radio is in DMR, the only mode that hops
 * (mode_fm.inc.c never calls the hop tick). An FM channel keeps its Freq Hop flag (it is the channel's, for when it is
 * DMR again); on FM the line the hop row would cover is the repeater split's. The screen's and the Status page's one
 * reading. */
static int      fh_shown(void)    { return g_mode == MODE_DMR && fh_enabled(); }
static uint32_t fh_channels(void) { return hop_N(); }
static uint32_t fh_hops(void)     { return g_fh_hops; }
/* Hops refused for crossing the VHF/UHF divide. g_fh_bandrej lives in rf.inc.c (included before this file); published
 * here beside fh_hops() because the UI reads the pair together and the screen must not need to know which unit owns
 * which counter. */
static uint32_t fh_bandrej(void)  { return g_fh_bandrej; }
static uint32_t fh_last_khz(void) { return g_fh_last_khz; }
static uint16_t fh_last_idx(void) { return g_fh_last_idx; }

/* Per-channel quality, what the hop graph's strip and Hop View show. For each channel of the hop set: voice frames
 * produced while the radio sat on it (decoded or muted), and frames that decoded (see fh_q_frame). A channel with
 * interference shows many deliveries and few decodes. Attributed to g_fh_last_idx, the channel the last hop landed
 * on, and only once a hop has happened (g_fh_hops): before that the live index is stale and the count would be
 * invented. Kept across calls (a strip that empties every over shows nothing); cleared when the hop set changes,
 * since channel n of a new set is a different frequency. Saturating 16-bit counts; channels past FH_QMAX are not
 * tracked (fh_q() returns -1). */
#define FH_QMAX 128u
static uint16_t g_fh_q_dlv[FH_QMAX], g_fh_q_dec[FH_QMAX];
static uint32_t g_fh_q_sig;                  /* the hop set these counts belong to */
/* A call's head is not a channel's fault: the undecoded frames before the crypto syncs would be charged to whichever
 * channel the call began on, and in a short call that alone drags the channel under 70% and the strip calls it POOR,
 * a false alarm that reads as interference. So a call's deliveries count only from its first decode on. */
static uint8_t  g_fh_q_synced;               /* this call has decoded at least one frame */
/* Declared here (the burst engine below sets it) so the quality count can see it: a burst-hopping call changes
 * channel every N bursts, so its frames belong to no one channel; charging them to g_fh_last_idx (the 8 s rendezvous
 * channel) would describe a channel the call had mostly not been on. */
static uint8_t  g_bfh_live = 0;     /* 1 = this over/call is burst-hopping: fh_hop_tick yields to the engine */
static uint32_t g_bfh_call_hops;    /* burst retunes since this call went live: the main screen's HOP count */
/* The last BFH_RING_N burst retunes (kHz), oldest overwritten. The main screen's hop strip reads the newest
 * min(g_bfh_call_hops, BFH_RING_N) of them (R-U2: the radio records, the GUI reads; a torn read costs one tick of
 * one frame). */
#define BFH_RING_N 16u
static uint32_t g_bfh_ring[BFH_RING_N];
static uint32_t g_bfh_ring_w;       /* entries ever written; the newest is g_bfh_ring[(g_bfh_ring_w - 1) % BFH_RING_N] */
/* When and why each of those retunes happened; `hop burst` prints them against the last terminator send (the kHz
 * alone cannot say which retune split a burst across two channels). cyc = DWT_CYCCNT at the retune; edge = for a TX
 * hop, DWT_CYCCNT of the relay edge that made it due (0 otherwise); why = 'T' TX hop on a relay released by a
 * request, 't' by a delivery, 'D' RX hop on a delivery, 'F' RX free-wheel, 'P' park. */
static uint32_t g_bfh_ring_cyc[BFH_RING_N], g_bfh_ring_edge[BFH_RING_N];
static char     g_bfh_ring_why[BFH_RING_N];
static uint32_t g_unk_term_cyc;     /* DWT_CYCCNT when the last voice un-key sent its terminator (0 = none) */
static void bfh_ring_put(uint32_t khz, char why, uint32_t edge){
    const uint32_t i = g_bfh_ring_w % BFH_RING_N;
    g_bfh_ring[i] = khz; g_bfh_ring_cyc[i] = DWT_CYCCNT; g_bfh_ring_edge[i] = edge; g_bfh_ring_why[i] = why;
    g_bfh_ring_w++;
}
/* Counted where each frame's fate is decided: once per output frame (decoded or muted), so a frame's two counts
 * always move together. On the ordered path deliveries feed a queue and decoded frames leave it later, zero or several
 * per delivery, so counting a delivery at CHAN_D arrival and a decode at dmr_rx_ring_put() lets the pair land either
 * side of a hop (a channel then reads over 100%). */
static void fh_q_frame(int decoded){
    if(decoded) g_fh_q_synced = 1u;
    if(!g_fh_q_synced) return;               /* the call head: not this channel's evidence */
    if(g_bfh_live) return;                   /* a burst-hopping call: no single channel to charge */
    if(!hop_N() || !g_fh_hops || g_fh_last_idx >= FH_QMAX) return;
    if(g_fh_q_dlv[g_fh_last_idx] != 0xFFFFu) g_fh_q_dlv[g_fh_last_idx]++;
    if(decoded && g_fh_q_dec[g_fh_last_idx] != 0xFFFFu) g_fh_q_dec[g_fh_last_idx]++;
}
static void fh_q_check_set(void){            /* at every hop: a different set clears the counts */
    uint32_t n = hop_N(), sig = n ? (n * 2654435761u) ^ hop_freq_hz(0) ^ (hop_freq_hz(n - 1u) << 1) : 0u;
    if(sig != g_fh_q_sig){ g_fh_q_sig = sig; memset(g_fh_q_dlv, 0, sizeof g_fh_q_dlv); memset(g_fh_q_dec, 0, sizeof g_fh_q_dec); }
}
/* -1 = not tracked; else dlv/dec for channel idx */
static int fh_q(uint32_t idx, uint16_t *dlv, uint16_t *dec){
    if(idx >= FH_QMAX || idx >= hop_N()) return -1;
    *dlv = g_fh_q_dlv[idx]; *dec = g_fh_q_dec[idx]; return 0;
}

static uint32_t g_fh_last_ctr = 0xFFFFFFFFu;
static uint32_t g_fh_last_net = 0u;   /* the net (hop_net) the last landing was computed for */
/* The dwell whose failed cold landing was already re-driven, and the channel it was for: one latch per band. The
 * idle two-band search alternates the schedule channel and its other-band substitute every 170 ms, so a single
 * (ctr, khz) pair would re-drive every flip (two rf_tune + two E-0303 per flip). */
static uint32_t g_fh_redrive_ctr[2] = { 0xFFFFFFFFu, 0xFFFFFFFFu };
static uint32_t g_fh_redrive_khz[2] = { 0u, 0u };
static uint32_t g_fh_rtc0 = 0;             /* this radio's RTC at call start — for skew comparison */

/* One hop per dwell, on the RTC counter edge; the burst edge is not consulted. rtc_read() is prescaled to 1 Hz, so
 * the hop instant is quantised to a one-second boundary that two radios cross at different moments. Aligning the hop
 * to the next 60 ms burst boundary (with or without a fallback) measured worse throughput, so the one-second skew is
 * unconfirmed as the loss mechanism. Re-acquisition is measured instead: the gap from a hop to the next delivered burst,
 * sum and worst case across the call. */
static uint32_t g_fh_reacq_t0 = 0;         /* DWT at the last hop; 0 = not waiting */
static uint32_t g_fh_reacq_dlv = 0;        /* delivery count at the last hop */
static uint32_t g_fh_reacq_sum = 0, g_fh_reacq_max = 0, g_fh_reacq_n = 0;


/* Where the receiver was (by its own reckoning, g_cur_khz) when each frame was delivered, per listen. The trail says
 * where it asked to be, an SDR says where the transmitter really was, and this says which channel the receiver
 * credited with each frame: the three disagreeing explains a radio that "follows" with a wrong clock. */
#define FH_DK_N 8u
static uint32_t g_fh_dk_khz[FH_DK_N], g_fh_dk_n[FH_DK_N], g_fh_dk_other;
static void fh_dlv_note(uint32_t khz){
    for(unsigned i = 0; i < FH_DK_N; i++){
        if(g_fh_dk_khz[i] == khz){ g_fh_dk_n[i]++; return; }
        if(!g_fh_dk_n[i]){ g_fh_dk_khz[i] = khz; g_fh_dk_n[i] = 1; return; }
    }
    g_fh_dk_other++;
}
static int radio_carrier_recent(void);   /* fwd: below, beside g_svc_carrier_ms (the RX service's carrier evidence) */
static volatile uint32_t g_ctlb_route_tk;   /* fwd: ctl_burst_rx.inc.c — k_ticks of the last control burst to arrive */
/* The band-change state, stepped once per hop tick (TX relay loop and RX service alike). Between overs on a two-band
 * plan: an over in progress (keyed, or a call being received) holds its band, refreshed while it lasts, then a hang
 * (FHB_HANG_MS) for the reply; with nothing held, the dual-watch search (fhband.h) picks which of the two candidates
 * to sit on. A flip or a hang expiry invalidates the dwell edge so fh_hop_tick re-lands now. Live, or on a one-band
 * plan, nothing is held and nothing is searched: fh_net_khz_at is then exactly the schedule. */
static void fh_band_service(void){
    if(fh_bandmode() != FHB_MODE_OVERS || !fh_two_bands()){ g_fh_held = FHB_NONE; g_fh_srch.on_sub = 0; return; }
    uint32_t now = k_ticks;
    if(fhb_over_now(g_tx_active, radio_rx_call_active(), g_ctlb_route_tk, now)){   /* including a control message */
        if(g_fh_held == FHB_NONE){ g_fh_held = fhb_band(g_cur_khz); g_fh_holds++; }   /* a received call: the band we hear it on */
        g_fh_held_until = now + FHB_HANG_MS;
        return;
    }
    if(g_fh_held != FHB_NONE){
        if((int32_t)(now - g_fh_held_until) < 0) return;                             /* the hang: stay for the reply */
        g_fh_held = FHB_NONE; fhb_search_reset(&g_fh_srch, now); g_fh_last_ctr = 0xFFFFFFFFu;   /* back to the schedule */
        return;
    }
    if(fhb_search_step(&g_fh_srch, now, radio_carrier_recent())){ g_fh_srch_flips++; g_fh_last_ctr = 0xFFFFFFFFu; }
}
/* A park restore that crossed the 300 MHz receive-DSP split re-runs the band's receive map, as the FH landings above
 * do (xb); a bare rf_tune would keep the other band's 0x33/0x34 DSP block (0x44D5/0x2398 for 0x44DD/0x2392) until the
 * next over's re-arm. Called by pair_park_clear (pair_wire.inc.c, included later). */
static void dmr_rx_band_landed(uint32_t from_khz){
    if(g_mode == MODE_DMR && !g_tx_active && ((from_khz < RX_DSP_SPLIT_KHZ) != (g_cur_khz < RX_DSP_SPLIT_KHZ))) digital_rx_at1846_fork(1);
    /* The split is RX_DSP_SPLIT_KHZ (300 MHz, where the fork's DSP block splits), not RF_BAND_SPLIT_KHZ (the 200 MHz
     * cal/APC split): a 222 -> 440 MHz move crosses only the former. */
}
/* The burst FH engine. Settings: rtc_hop.inc.c g_bfh_* (RAM, `hop burst`). Schedule and clock: crypto-core
 * aesfh_bfh_* (test_burst_fh). Hooks:
 *   TX  dmr_drv_tx_sustain + dmr_tx_drain_to_terminator: at each request-paced relay edge (tx_relay_service bumps
 *       g_dmr_rly: the baseband has taken a burst) arm a retune; ~12 ms later, inside the measured safe window of
 *       relay +3..30 ms, retune for the next burst on air, read off the v3 encrypt state (g_vtx).
 *   RX  dmr_rx_tick's delivery branch, encrypted path, before the feed (the measured window is 0..10 ms after the
 *       delivery, and the feed's per-superframe re-key sits between): retune for the burst after this delivery, read
 *       off the v3 decrypt state (g_vrx), and arm that burst's at-risk check. The re-inject on delivery still follows
 *       the feed: it talks to the baseband, the retune to the AT1846S. Between deliveries the free-wheel keeps
 *       hopping on time.
 * No clock (RX not locked, a held head included; deliveries stopped; over ended) => park on the rendezvous channel,
 * the slow-FH channel, which every unlocked receiver and every over's head share. While live, fh_hop_tick yields.
 * Off (bfh_on() = 0: a channel without Burst FH) every hook below returns at its first line: the radio behaves exactly
 * as slow FH. */
#include "bfh_txclk.h"   /* the TX burst clock (pure; bfhtxclkhost) + BFH_TX_HOP_US / BFH_SLOT_MS / BFH_FREEWHEEL_MS */
#include "bfh_rv.h"      /* a call's start does not move at a dwell edge (pure; bfhrvhost) */
/* The call's home (bfh_rv.h): the channel our over keyed on (bfh_tx_reset) or a received call's onset was heard on
 * (the RX FSM's state-1 promotion), and its first delivery's k_ticks (0 = none yet). */
static uint32_t g_bfh_home = 0, g_bfh_home_dlv_ms = 0;   /* g_fh_dwell_waited: rtc_hop.inc.c (`hop` prints it) */
static uint32_t g_fh_edge_deferred = 0xFFFFFFFFu;   /* the dwell counter of the edge a call's start deferred */
static uint8_t  g_bfh_home_rx = 0;      /* 1 = set by a received call's onset, 0 = by our key, 2 = an onset that is the kept
                                         * call coming back (#200, bfh_rx_kept_back): its home is recorded but does not
                                         * govern, the schedule does, and once it delivers it holds no deferred edge
                                         * (fh_call_up) — until a voice header / PI says it is a new call after all
                                         * (bfh_rx_call_start_lc: -> 1). Its onset waits like any other. Read only while
                                         * the kept clock is on: a terminator or our key drops it, so a stale 2 never lets
                                         * a later call's deferred edge go early */
static int radio_rx_busy(void);         /* fwd: below — a received call's evidence (carrier, the RX FSM's onset, a delivery) */
/* The home while it still governs, else 0: ours while we are keyed; a received call's while that call is up and
 * inside its first rendezvous visit (bfh_rv_rx_window). The one reader: bfh_khz, bfh_park and fh_hop_tick ask it. */
static uint32_t bfh_home_now(void){
    if(!g_bfh_home) return 0u;
    if(g_tx_active) return g_bfh_home_rx ? 0u : g_bfh_home;
    if(g_bfh_home_rx != 1u || !radio_rx_busy()) return 0u;   /* 2 = a presumed return (#200): its home does not govern */
    return bfh_rv_rx_window(g_bfh_home_dlv_ms, k_ticks) ? g_bfh_home : 0u;
}
/* The baseband's transmit depth: a frame handed over on a request goes on air this many bursts after the burst that
 * follows the request, the transmit twin of the receiver's one-burst delivery lag (BFH_RXLEAD). So the burst on air
 * next is the one whose frame was sent BFH_SCT_TX_DEPTH relays ago, and that is the burst the TX retunes for.
 * Measured (decrypt-correct of 513 sub-frames, aired bursts intact of 85; controls ~500 of 513): depth 2 = 400 and
 * 389, 84/85, no lost sync (n=2); depth 1 = 53/177, 13/85; depth 3 = 33/69, 11/85; depth 0 (the sent burst itself) =
 * 46/105 and 26/72. Checked by check_fh_timing rule 10 (the value and its use). */
#define BFH_SCT_TX_DEPTH 2u
/* Not a fixed lead from the encrypt pointer: g_vtx leads the air by the relay ring's depth, which is set by how many
 * deliveries queued during the arm and differs per over. The TX retunes from the burst of the frame it just sent
 * (g_txr_sent_burst, tagged at encrypt), exact at any ring depth, less the baseband's own transmit depth. */
#define BFH_RXLEAD 1            /* RX retunes for the burst after the next expected one (delivery lag) */
/* g_bfh_live / g_bfh_call_hops: declared above fh_q_frame */
/* since boot: report deltas (R-M1) */
static uint32_t g_bfh_tx_hops, g_bfh_rx_hops, g_bfh_parks, g_bfh_tx_late, g_bfh_concealed, g_bfh_fail;
static uint32_t g_bfh_tx_rly, g_bfh_tx_due_t, g_bfh_tx_b;   /* g_bfh_tx_b: the sent frame's burst, at the edge */
static uint8_t  g_bfh_tx_due;
static uint8_t  g_bfh_tx_edge_dlv;  /* trace: the last relay edge's send was released by a delivery (not a request) */
static uint32_t g_bfh_tx_dlv0;      /* g_rl_sent_dlv at the previous edge */
static uint8_t  g_bfh_prev[AESFH_SUBFRAME_BYTES], g_bfh_have_prev;   /* the last good output: what a conceal repeats */
static uint32_t g_bfh_rehunts;      /* since boot: 0x0d carrier-lost events taken while burst-hopping (diagnostic) */
static uint32_t g_bfh_rv_later;     /* since boot: bursts of a LATER rendezvous visit delivered (bfh_rv_later, #173) */
static uint32_t g_rx_slotlost_rehunts;   /* since boot: stock's slot-lost re-hunts (0x08/0x11, state 2) */
static uint32_t g_rx_callend_rearms;     /* since boot: stock's call-end carrier re-arms sent (`19 00`, `19 02`) */
static uint32_t g_rx_rearm_echoes;       /* since boot: carrier-lost events taken as a kept re-hunt's re-arm echo */
static uint16_t g_rx_rearm_echo_ix;      /* the tick's event cursor the echo is expected at (g_rx_rearm_echo armed) */
static uint8_t  g_rx_rearm_echo;         /* 1 = the next event the tick takes may be the kept re-hunt's re-arm echo */
static uint32_t g_rx_lossev_end;         /* since boot, never reset: the loss NEW_EVENTs dmr_rx_tick took that end a
                                          * call (every 0x0d, and a 0x08/0x11 the slot-lost re-hunt did not keep the
                                          * call through). The pause bridge compares this (radio_rx_service);
                                          * g_svc_lossev stays the raw instrument. */
static uint32_t g_bfh_dlv_cyc;      /* DWT when the current delivery was taken off CHAN_D (retune-latency number) */
static uint32_t g_bfh_lat_max_us;   /* worst delivery -> RX retune latency (us), since boot */

/* The one mid-call cross-band retune: the slow-FH dwell hop (fh_hop_tick) and the burst engine below both take it. A
 * burst hop sent to rf_hop_fast instead is refused at a band crossing (g_bfh_fail++), so a two-band plan could not
 * carry a burst-hopping call. One condition and one action for both callers (P1); only what a caller does with "not
 * now" differs (a dwell is retried at the next pass, a burst at the next TX loop pass).
 * fh_xband_needed: the hop crosses the 200 MHz cal/band split, or the 300 MHz receive-DSP split, except keyed with the
 * slot gate disarmed (the full keyed retune needs the off-slot; the receive DSP block is not live while keyed, and the
 * post-over re-arm runs the fork on the new channel), which takes the fast hop.
 * fh_xband_midcall -> 1 on khz (RX: retuned + the band's receive map; a failed tune is counted g_fh_xband_fail),
 * 0 refused (keyed, slot gate disarmed: there is no off-slot to find; counted g_fh_bandrej), -1 not now (keyed
 * outside our off-slot, or the window closed inside rf_xband_keyed): the caller retries and must not publish the
 * hop. */
static int fh_xband_needed(uint32_t khz){
#ifndef FH_FAULT_MIDCALL_DSP_SPLIT_IGNORED     /* R-C3 */
    return ((khz >= RF_BAND_SPLIT_KHZ) != (g_cur_khz >= RF_BAND_SPLIT_KHZ))
              || (((khz < RX_DSP_SPLIT_KHZ) != (g_cur_khz < RX_DSP_SPLIT_KHZ)) && !(g_tx_active && !g_slotgate_armed));
#else
    return (khz >= RF_BAND_SPLIT_KHZ) != (g_cur_khz >= RF_BAND_SPLIT_KHZ);
#endif
}
static uint32_t g_fh_xband_modcal;   /* since boot: keyed crossings that sent the landing band's 0x39 */
static int fh_xband_midcall(uint32_t khz){
    if(g_tx_active){
        if(!g_slotgate_armed){ g_fh_bandrej++; return 0; }
        if(!rf_xband_slot_ok()) return -1;
        const uint32_t xfrom = g_cur_khz;     /* the band the over was modulating for */
        /* rf_xband_keyed re-checks the window and returns 0 having done nothing when it just closed; without this check
         * the hop would be consumed and published while the radio kept transmitting on the old band */
#ifndef FH_FAULT_XBAND_RESULT_IGNORED     /* R-C3 */
        if(!rf_xband_keyed(khz) && g_cur_khz != (uint32_t)khz) return -1;
#else
        (void)rf_xband_keyed(khz);
#endif
        /* The landing band's baseband modulator cal (0x39), paced, when the cal struct changes (C >= 300 MHz / D
         * below): the deviation follows the band, as stock's per-band 0x39 does at every channel change
         * (dmr_send_modcal_paced). */
#ifndef FH_FAULT_XBAND_TX_MODCAL_KEPT     /* R-C3: the over keeps its key-up band's modulator cal -> check_fh_timing FAILS */
        if(modcal_struct_base(khz) != modcal_struct_base(xfrom) && dmr_send_modcal_paced(khz)) g_fh_xband_modcal++;
#endif
        return 1;
    }
    uint32_t x0 = DWT_CYCCNT;
    /* The landing band's receive map before the rx_on edge, in stock's receive-entry order: receiver off (0x30=0x4006)
     * -> trim -> frequency (0x05/0x29/0x2A, no latch) -> sub-audio -> the map (0x33/0x34 split at 300 MHz) -> squelch
     * -> the rx_on edge last (0x4006 -> 0x4026). Writing the map after rf_tune's edge would start a VHF -> UHF
     * crossing's receiver with VHF's 0x33/0x34 live; the registers end identical, so no read-back can see the
     * difference. The whole fork for the landing frequency (its DSP block on the 300 MHz split, its 0x49 squelch) is
     * written once, before the edge, and nothing after: the same writes and duration as writing it after, only the
     * order differs. Do not also write the DSP block before rf_tune while keeping the fork after: ~30 more AT1846S
     * writes per crossing (worst 7.4 ms against 3.9 ms) eat the burst-FH receive retune window (0..10 ms after a
     * delivery). rf_tune writes none of the fork's registers except through rf_apply_squelch (the same 0x48/0x49 values
     * for khz) and a 0x3A RMW that keeps the map's 0x40C3, and it ends 0x30 = 0x4026: the same end state. (The cold
     * hop writes the destination's DSP block before hop_land and the fork after; it has no burst-timing budget, this
     * does.) Do not re-arm the baseband (a warm dmr_drv_rearm) after a crossing: it takes ~234 ms inside the crossing,
     * and the burst schedule runs on without it. */
#ifndef FH_FAULT_XBAND_MAP_AFTER_EDGE     /* R-C3: the map after the rx_on edge -> check_fh_timing fails */
    digital_rx_at1846_fork_at(1, khz);
    if(!rf_tune(khz)) g_fh_xband_fail++;
#else
    if(!rf_tune(khz)) g_fh_xband_fail++;
    digital_rx_at1846_fork(1);
#endif
    g_fh_xband_us = (uint32_t)((DWT_CYCCNT - x0) / CYC_PER_US);
    if(g_fh_xband_us > g_fh_xband_us_max) g_fh_xband_us_max = g_fh_xband_us;
    g_fh_xband++;
    return 1;
}
static uint32_t g_bfh_xband;        /* since boot: burst hops that changed band (the rendezvous moved band) */
/* One burst retune: the cal-free fast hop inside a band, the shared mid-call cross-band retune across one.
 * -> 1 retuned, 0 failed (counted g_bfh_fail), -1 not now (keyed outside the off-slot: the TX tick retries). */
static int bfh_retune(uint32_t k, char why, uint32_t edge){   /* why / edge: the ring's trace (bfh_ring_put) */
    if(fh_xband_needed(k)){
        int r = fh_xband_midcall(k);
        if(r > 0){ g_bfh_xband++; g_bfh_call_hops++; bfh_ring_put(k, why, edge); return 1; }
        if(r == 0) g_bfh_fail++;
        return r;
    }
    if(rf_hop_fast(k)){ g_bfh_call_hops++; bfh_ring_put(k, why, edge); return 1; }
    g_bfh_fail++;
    return 0;
}
/* bfh_cfg = configured for this call; bfh_enabled adds the park, through the radio's question (it may run an
 * expired park's restore). The panel asks bfh_cfg() && !pair_hop_parked_peek(): the same predicate, no side effect. */
static int bfh_cfg(void){ return bfh_on() && hop_N() && g_arm_ctx.enc; }
static int bfh_enabled(void){ return bfh_cfg() && !pair_hop_parked(); }
/* the channel for `burst` of the over `iv` belongs to: the rendezvous (slow-FH) channel, or the burst sequence */
static uint32_t bfh_khz(uint32_t iv, uint32_t burst, uint64_t slot){
    /* the call's first rendezvous visit stays on its home (bfh_rv.h); later visits follow the schedule */
    uint32_t rv = bfh_rv_khz(burst, bfh_home_now(), fh_net_khz_at(rtc_read(), 0, 0));   /* check_fh_timing rule 19 */
    if(aesfh_bfh_is_rendezvous(burst)) return rv;
    /* A burst stays in its rendezvous's band. The burst channel is drawn from the channels in the band of this
     * moment's rendezvous (the slow-FH channel): the same keyed index, over that band's channels alone (hop_band_count
     * / hop_band_khz). Drawn from the whole plan, every pick in the other band of a two-band plan would be a crossing
     * rf_hop_fast refuses (57-59% of a call's hops), and a call could never follow its rendezvous across the divide.
     * Both bands are still used: the rendezvous moves band with the 8 s schedule, and the first burst after it does
     * takes the mid-call cross-band retune (bfh_retune). A one-band plan is unchanged, bit for bit: there n == hop_N()
     * and the k-th channel of the band is the plan's k-th channel (bp_freq_hz's own walk, same ON ranges and order). */
#ifndef BFH_FAULT_PICK_WHOLE_PLAN     /* R-C3 */
    if(rv){
        const uint8_t band = fhb_band(rv);
        const uint32_t n = hop_band_count(band);
        if(n) return hop_band_khz(band, bfh_index(slot, iv, burst, bfh_every(), n));
    }
#endif
    return hop_freq_hz(bfh_index(slot, iv, burst, bfh_every(), hop_N())) / 1000u;
}
static uint32_t bfh_burst_plus(uint32_t b, int8_t lead){ int32_t v = (int32_t)b + lead; return v < 0 ? 0u : (uint32_t)v; }
/* The baseband reported carrier lost (0x0d, = 1) or lost sync (0x08, = 2) while this call was live, since its last
 * delivery: the sender un-keyed, or the call faded. Set at the event (dmr_rx_tick), cleared by a delivery and by the
 * park. It parks nothing (#70: the call is followed through it, bfh_rx_follow); a follow that ends with it set prints
 * the kept call's end (bfh_rx_freewheel), and the call-end timing (bfhe) stamps when the tick took it. */
static uint8_t  g_bfh_cl;
static void bfhe_note(void);   /* the call-end timing, defined with the free-wheel's counters below */
static void bfh_park(void){
    const uint32_t hm = bfh_home_now();      /* a receiver with no clock parks on the call's home in its first visit */
    uint32_t k = hm ? hm : fh_net_khz_at(rtc_read(), 0, 0);
    if(g_bfh_live){ bfhe_note(); g_bfh_live = 0; g_bfh_parks++; }   /* the end, timed (before g_bfh_cl clears) */
    g_bfh_cl = 0u;                           /* the carrier-lost evidence belongs to the call just parked */
    if(k && k != g_cur_khz) (void)bfh_retune(k, 'P', 0u);   /* the other band's rendezvous: reached now */
}
/* The TX burst clock: one hop per 60 ms slot, phase-locked to the baseband's requests. A relay edge (the baseband
 * took a frame on its request, ~2 ms after a burst left the air) is the hop trigger, and mid-call it is exact (0 split
 * bursts in ~1,200 on air). Around the terminator it is not: the baseband's requests leave the 60 ms cadence (an
 * extra one ~18-20 ms after the regular edge, or the regular one ~20 ms late), and a retune each of them armed would
 * land 6.4-6.8 ms inside the final burst, the terminator, splitting it across two channels so the receiver never hears
 * it. So an edge is a hop trigger only on the cadence of the last accepted one (within BFH_TX_CADENCE_TOL_MS of a
 * whole number of slots: measured regular spacing 56.4-61.7 ms, the stray ones 18-20 ms off), and when the slot's
 * edge does not come the clock hops anyway, on time, for the next burst (anchor + one per slot): the transmit twin of
 * the receiver's free-wheel below. Both put the terminator, whole, on channel(last voice burst + 1), the channel the
 * receiver hopped to on its last delivery. Stock has no FH: the hop schedule is a deliberate difference (R-P5).
 * The two decisions and their constants: bfh_txclk.h (pure; bfhtxclkhost replays the measured edge sequences). */
static uint8_t  g_bfh_tx_anch;      /* an accepted edge this over: the clock's anchor */
static uint32_t g_bfh_tx_anc_t;     /* DWT of the anchor edge */
static uint32_t g_bfh_tx_wheel;     /* slots the clock has run past the anchor without an edge (0 = hop for the edge itself) */
static uint32_t g_bfh_tx_offcad, g_bfh_tx_wheel_hops;   /* since boot: edges off the cadence (not hop triggers) / clock hops */
/* The due retune's channel and the due it belongs to (its g_bfh_tx_due_t), computed once per due. bfh_khz is two HMAC
 * derivations (the rendezvous + the burst index; one costs ~1.8 ms here), and a band change decides at the edge pass:
 * recomputed at every pass, the edge pass's ~2-3.6 ms would push the in-band hop ~3 ms later (some overs > 12 ms past
 * due, worst 43 ms: into the next burst). */
static uint32_t g_bfh_tx_k, g_bfh_tx_kt;
/* This over's stray edges (ms since the over's first edge, and their phase against the 60 ms cadence) and its retune
 * lag (how long past due a TX retune ran: more than ~17 ms past due lands inside the next burst), for `hop burst`. */
#define BFH_STRAY_N 8u
static uint32_t g_bfh_tx_key_cyc, g_bfh_lag_max_us, g_bfh_lag_n;
static uint16_t g_bfh_stray_ms[BFH_STRAY_N];
static uint8_t  g_bfh_stray_ph[BFH_STRAY_N], g_bfh_stray_n;
static void bfh_stray_note(uint32_t now){
    if(g_bfh_stray_n >= BFH_STRAY_N) return;
    const uint32_t ms = (now - g_bfh_tx_key_cyc) / CYCLES_PER_MS;
    g_bfh_stray_ms[g_bfh_stray_n] = (uint16_t)(ms > 0xFFFFu ? 0xFFFFu : ms);
    g_bfh_stray_ph[g_bfh_stray_n] = (uint8_t)(((now - g_bfh_tx_anc_t) / CYCLES_PER_MS) % BFH_SLOT_MS);
    g_bfh_stray_n++;
}
/* THE KEPT CLOCK (#189): a follow that expires with the call's decrypt locked keeps where the call was (bfh_rx_keep),
 * and the next arm's cold acquire asks bfh_rx_kept_expect whether a clean window is that call's predicted IV
 * (bfh_rx_kept_iv, bfh_txclk.h), so a receiver re-entering it late in a rendezvous visit locks on one window, not two.
 * Only that over can match an IV (the over bits); but an onset is matched on timing alone (#200, bfh_rx_kept_back), so
 * the clock is dropped when a call ends on the channel (radio_call_end_note) and when we key (bfh_tx_reset) — after
 * either, what is heard next is a new call. The PA interlock bounds it (no over outlasts MP_PA_INTERLOCK_S). One packed
 * struct, 16 B: .bss sits at the MSP headroom guard (gd32f303_app.ld). n / locks: since boot, 16-bit (a run reads
 * deltas, R-M1): follows that expired with the clock kept, and locks made on its prediction. backs / hdrs (#200, in what
 * was the struct's padding: no RAM): since boot, 8-bit (wraps; deltas): onsets taken for the kept call's return, and of
 * those, the ones a voice header / PI then showed to be a new call. Declared here, ahead of its first writer
 * (bfh_tx_reset). */
static struct { uint32_t iv, ms; uint16_t n, locks; uint8_t on, sub, backs, hdrs; } g_bfh_kept;
/* The over's home against the schedule. The home is g_cur_khz at key-up (bfh_tx_reset), and the un-key parks the
 * sender back on the schedule only while live (dmr_over's bfh_park): a sender not live at its un-key stays on its
 * last hop channel and keys its next over there, where a receiver parked on the slow-FH channel may not hear the next
 * call's first visit. Counted, with the last pair (since boot; `hop burst` prints them). */
static uint32_t g_bfh_home_off, g_bfh_home_off_cur, g_bfh_home_off_sch;
static void bfh_tx_reset(void){ g_bfh_tx_rly = g_dmr_rly; g_bfh_tx_due = 0; g_bfh_live = 0; g_bfh_tx_anch = 0; g_bfh_tx_wheel = 0;
                                g_bfh_home = g_cur_khz; g_bfh_home_rx = 0; g_bfh_home_dlv_ms = 0;   /* home */
                                g_bfh_kept.on = 0u;   /* #200: we keyed: no received call is still coming back */
                                if(bfh_enabled()){ const uint32_t sch = fh_net_khz_at(rtc_read(), 0, 0);
                                    if(sch && sch != g_cur_khz){ g_bfh_home_off++; g_bfh_home_off_cur = g_cur_khz; g_bfh_home_off_sch = sch; } }
                                g_bfh_stray_n = 0; g_bfh_lag_max_us = 0; g_bfh_lag_n = 0; g_bfh_tx_kt = 0u; }
static void bfh_tx_tick(void){
    if(!bfh_enabled()) return;
    const uint32_t now = DWT_CYCCNT;
    if(g_dmr_rly != g_bfh_tx_rly){                         /* a relay edge: the SCT took a burst */
        g_bfh_tx_rly = g_dmr_rly;
        g_bfh_tx_edge_dlv = (uint8_t)(g_rl_sent_dlv != g_bfh_tx_dlv0); g_bfh_tx_dlv0 = g_rl_sent_dlv;   /* trace */
        /* On the cadence of the anchor, or the first edge of the over: a slot edge. Otherwise a stray request (the
         * terminator's): counted, and it moves nothing (the clock keeps the anchor's slots and burst).
         * It ends nothing either: the pass goes on. This loop passes when the baseband sends a record, and the retune
         * an edge made due runs at the first pass >= 12 ms after it, normally the record ~16-19 ms on. Once the
         * baseband has the terminator, that record is itself a stray request (14-20 ms after the regular edge, in the
         * terminator's own slot and after). Returning on a stray leaves that pass doing nothing, and the retune waits
         * for the next record, 32-35 ms after its edge: inside the terminator on air (measured: the terminator heard in
         * 6 of 22 calls returning, 8 of 10 going on, with every retune on time at 14-18 ms). The retune one slot
         * earlier running 60-62 ms late is not the stray's (no stray falls in that slot): it is the terminator send's
         * blocking wait in dmr_drv_tx_unkey. The same pass also runs the slot clock below for a slot whose edge came
         * late. */
        if(!bfh_txclk_on_cadence(g_bfh_tx_anch, (now - g_bfh_tx_anc_t) / CYCLES_PER_MS)){ g_bfh_tx_offcad++; bfh_stray_note(now); }
        else{
            if(!g_bfh_tx_anch) g_bfh_tx_key_cyc = now;         /* the over's first edge: the stray log's zero */
            if(g_bfh_tx_due) g_bfh_tx_late++;                  /* the last retune never found a loop pass in time */
            g_bfh_tx_due = g_txr_sent_ok; g_bfh_tx_due_t = now;
            g_bfh_tx_b = g_txr_sent_burst;                     /* the frame just taken (airs BFH_SCT_TX_DEPTH later) */
            g_bfh_tx_anch = 1; g_bfh_tx_anc_t = now; g_bfh_tx_wheel = 0;
#ifdef BFH_FAULT_XBAND_WAITS_FOR_PASS     /* R-C3: a band change waits for the 15-20 ms pass like an in-band hop -> check_fh_timing FAILS */
            return;
#endif
        }
        /* no return: this pass decides (bfh_txclk_hop_now); a band change runs at the first pass inside its window */
    }
    /* The slot whose edge did not come: hop on time anyway, for the burst after the anchor's (one per slot), from the
     * slot's own (virtual) edge; the same retune below, at the same 12 ms. Only while live (the anchor's frame was a
     * v3 one). */
    if(!g_bfh_tx_due && g_bfh_tx_anch && g_bfh_live){
        const uint32_t m = bfh_txclk_wheel((now - g_bfh_tx_anc_t) / CYCLES_PER_MS, &g_bfh_tx_wheel);
        if(m){ g_bfh_tx_due = 2u; g_bfh_tx_due_t = g_bfh_tx_anc_t + m * BFH_SLOT_MS * CYCLES_PER_MS; }
    }
    if(!g_bfh_tx_due) return;
    /* An in-band hop waits BFH_TX_HOP_US; a band change does not (bfh_txclk_hop_now). Asked twice: first whether this
     * plan can cross (a one-band plan cannot, and computes nothing early), then whether this hop does. */
    const uint32_t since_us = (uint32_t)((now - g_bfh_tx_due_t) / CYC_PER_US);
    if(!bfh_txclk_hop_now(fh_two_bands(), since_us)) return;
    if(g_bfh_tx_kt != g_bfh_tx_due_t){                     /* once per due (g_bfh_tx_k): the later passes reuse it */
        uint32_t b = bfh_burst_plus(g_bfh_tx_b, -(int8_t)BFH_SCT_TX_DEPTH) + g_bfh_tx_wheel;   /* the burst on air next (+ the slots the clock ran) */
        g_bfh_tx_k = bfh_khz(g_vtx.v3_iv, b, g_vtx.slot); g_bfh_tx_kt = g_bfh_tx_due_t;
    }
    const uint32_t k = g_bfh_tx_k;
    if(!bfh_txclk_hop_now(k && fh_xband_needed(k), since_us)) return;
    if(!g_bfh_live) g_bfh_call_hops = 0;   /* a call going live counts its own hops */
    g_bfh_live = 1;
    if(!k || k == g_cur_khz){ g_bfh_tx_due = 0; return; }
    const int r = bfh_retune(k, g_bfh_tx_due == 2u ? 'W' : (g_bfh_tx_edge_dlv ? 't' : 'T'), g_bfh_tx_due_t);
    /* a band change waits for our off-slot (rf_xband_slot_ok): the retune stays due and the next loop pass retries
     * it; if the baseband takes the next burst first, the relay edge above counts it tx-late, as a missed pass */
#ifndef BFH_FAULT_XBAND_NOT_RETRIED     /* R-C3 */
    if(r < 0) return;
#endif
    if(r > 0){
        g_bfh_tx_hops++; if(g_bfh_tx_due == 2u) g_bfh_tx_wheel_hops++;
        const uint32_t lag = since_us > BFH_TX_HOP_US ? since_us - BFH_TX_HOP_US : 0u;   /* past due (band change: 0) */
        if(lag > g_bfh_lag_max_us) g_bfh_lag_max_us = lag;
        if(lag > 12000u) g_bfh_lag_n++;
    }
    g_bfh_tx_due = 0;
}
/* The RX burst clock. While locked the receiver hops to the air's channel for every burst, but with no delivery
 * there is no hop: if the baseband loses one burst after a hop, the receiver would sit on one channel while the
 * transmitter moves on. So between deliveries it keeps hopping on time (one hop per missed 60 ms slot, inside the same
 * 0..15 ms of where the delivery would have been) for up to BFH_FREEWHEEL_MS, and a delivery after a gap first skips
 * the v3 phase over the bursts that never came (aesfh_voice_rx_skip). */
/* BFH_SLOT_MS / BFH_FREEWHEEL_MS: bfh_txclk.h (the TX burst clock uses them too) */
static uint32_t g_bfh_last_dlv_ms;               /* k_ticks of the last delivery while live */
static uint32_t g_bfh_fw_base;                   /* the burst after the last delivered one */
static uint32_t g_bfh_fw_done;                   /* free-wheel slots already hopped since it */
static uint32_t g_bfh_fw_hops, g_bfh_skipped;    /* since boot */
/* since boot: the gaps the free-wheel bridged (bfh_gap_bucket), the free-wheels that ran out with no delivery (->
 * park), and the parks a heard terminator made; `hop burst` prints them, a run takes deltas (R-M1) */
static uint32_t g_bfh_gap_h[BFH_GAP_NB], g_bfh_fw_expired, g_bfh_term_ended;
static void bfh_rx_keep(void);   /* the follow's expiry keeps the clock (defined after bfh_rx_freewheel) */
/* The last live burst-FH call end, timed: an instrument, it changes nothing. A missed terminator's park lands
 * 286-422 ms after the last delivery, while the baseband's end on the wire comes at +44 ms (lost sync) .. +180 ms
 * (carrier lost); a quick re-key's voice LC header arrives ~+500 ms, so the time between is the margin. Each step, in
 * k_ticks ms after the last delivery while live: the baseband event's parse (g_cd_08_ms / g_cd_0d_ms, read time),
 * the tick's take of the event that set g_bfh_cl, the terminator's note, the park, and the longest gap between two
 * RX ticks in that window. why = the park's cause, read from the counter its caller just moved (T terminator, W the
 * follow expired, X other: no clock / burst FH off / our own key). (C carrier lost and L lost sync went with Hopping >
 * Carrier Park, retired 2026-12-14: a loss parks nothing.) */
static uint32_t g_bfhe_take_ms, g_bfhe_term_ms, g_bfhe_tick_ms, g_bfhe_gap_max;   /* this call (since its last delivery) */
static uint8_t  g_bfhe_take_ev;
static uint32_t g_bfhe_c_term, g_bfhe_c_fw;                                      /* the counters at the last end */
static struct { char why; uint8_t ev; int32_t p08, p0d, take, term, park; uint32_t gap, n; } g_bfhe;   /* the last end */
static int32_t bfhe_since(uint32_t t, uint32_t dlv){ return (t && (int32_t)(t - dlv) >= 0) ? (int32_t)(t - dlv) : -1; }
static void bfhe_put(int32_t v){ if(v < 0) putc_('-'); else putdec((uint32_t)v); }   /* '-' = none since the last delivery */
static void bfhe_note(void){   /* bfh_park, while live: freeze this call's end */
    const uint32_t dlv = g_bfh_last_dlv_ms;
    g_bfhe.why = (g_bfh_term_ended != g_bfhe_c_term) ? 'T' : (g_bfh_fw_expired != g_bfhe_c_fw) ? 'W' : 'X';
    g_bfhe_c_term = g_bfh_term_ended; g_bfhe_c_fw = g_bfh_fw_expired;
    g_bfhe.ev = g_bfhe_take_ms ? g_bfhe_take_ev : 0u;
    g_bfhe.p08 = bfhe_since(g_cd_08_ms, dlv); g_bfhe.p0d = bfhe_since(g_cd_0d_ms, dlv);
    g_bfhe.take = bfhe_since(g_bfhe_take_ms, dlv); g_bfhe.term = bfhe_since(g_bfhe_term_ms, dlv);
    g_bfhe.park = bfhe_since(k_ticks ? k_ticks : 1u, dlv); g_bfhe.gap = g_bfhe_gap_max; g_bfhe.n++;
}
/* The nibble guard's switch (crypto-core aesfh_voice_rx.nib_guard_on), for every encrypted call, fixed or hopping;
 * default on. g_rx_nibguard = the setting (Settings row + prefs slot), g_rx_nibguard_ovr = `dmr2 nibguard
 * on|off|default` (RAM only, the bench A/B). Applied to g_vrx on every delivery. */
static uint32_t g_nib_trips_tot, g_nib_muted_tot;  /* since boot: closed arms' trips / muted (+ live arm's) */
static uint8_t g_rx_nibguard = 1u;                  /* Security > Garble Mute (SET_RX_NIBGUARD, prefs; default On) */
static uint8_t g_rx_nibguard_ovr = BFH_OVR_NONE;    /* `dmr2 nibguard on|off|default`, RAM only; NONE = the setting */
/* A burst-FH call re-latches its receiver before every burst, including the ones that do not hop: the receiver is at
 * its best fresh from a frequency latch. A burst right after a retune lost its first voice frame 5.9% of the time,
 * the 1st-6th burst after the receiver stopped retuning 66%, later ones ~9%: the damage sat in the bursts that do not
 * hop (the rendezvous quarter of every call; most bursts under Burst FH 3 / 6). Latching the same frequency again on
 * a delivery that calls for no hop, through rf_hop_fast (the very sequence a burst hop is), cut first-frame failures
 * (sustained 240 s overs 9.3 -> 4.1% and 11.5 -> 6.0%; Burst 6 47-53 -> 1-5%; Burst 3 48 -> 4%).
 * A deliberate deviation from stock (R-R2): stock has no burst FH and never re-latches inside a call. Why a latch
 * helps is not known (an AGC-like loop adapting to a 50%-duty signal is the leading, unproven candidate). The way
 * back is the one call in bfh_rx_on_delivery. Scope:
 *   - only a locked call (the call site is past aesfh_voice_rx_next_burst); receive only, never while keyed;
 *   - the same frequency only (g_cur_khz), so it can never change band and may call rf_hop_fast where a burst
 *     retune must go through bfh_retune (check_fh_timing rules 11 and 20);
 *   - not a hop: g_bfh_rx_hops, the call's hop count and the hop ring do not see it; a latch that does not lock is
 *     counted at the chokepoint, by rf_hop_fast (g_fh_nolock);
 *   - not the free-wheel (unmeasured); not a fixed / slow-FH channel and not a clear call: a fixed channel already
 *     has no pop or dropout in the hearing test, and with every delivery re-latched a strongly coupled receiver showed
 *     unexplained error patches (3 of 38 steps at BER ~2.5e-2, 0 of 34 without). No bench switch (R-S4).
 * With it, Hop Conceal Off measured 0 pops and 0 dropouts in 20 s of speech (0.34 /s each without); Hop Conceal On
 * kept 0.8-0.9 pops /s either way (its repeats), which is why Hop Conceal defaults Off. */
static uint32_t g_bfh_relatch;      /* since boot: same-channel re-latches made (report deltas, R-M1) */
static void bfh_rx_relatch(void){
    if(g_tx_active || !g_cur_khz) return;
    if(rf_hop_fast(g_cur_khz)) g_bfh_relatch++;
}
static void bfh_rx_on_delivery(int nbytes){
    if(!bfh_enabled()){ if(g_bfh_live) bfh_park(); return; }
    g_vrx.conceal_on = bfh_conceal_of(g_bfh_conceal, g_bfh_conceal_ovr);   /* the setting, or the bench override */
    uint32_t nb;
    /* no clock: rendezvous (an unlocked head is never re-latched) */
    if(!aesfh_voice_rx_next_burst(&g_vrx, &nb)){ if(g_bfh_live) bfh_park(); return; }
    if(g_bfh_live){                              /* a gap since the last delivery: those bursts never came */
        uint32_t gap = k_ticks - g_bfh_last_dlv_ms;
        uint32_t missed = (gap + BFH_SLOT_MS / 2u) / BFH_SLOT_MS;   /* slots elapsed, rounded */
        if(missed > 1u){
            missed -= 1u;
            g_bfh_gap_h[bfh_gap_bucket(missed)]++;   /* a gap the free-wheel bridged: `missed` bursts lost */
            if(aesfh_voice_rx_skip(&g_vrx, missed * AESFH_BFH_SUBS_PER_BURST)){ g_bfh_skipped += missed; (void)aesfh_voice_rx_next_burst(&g_vrx, &nb); }
        }
    }
    {   const uint32_t nd = (uint32_t)nbytes / (AESFH_BFH_SUBS_PER_BURST * AESFH_SUBFRAME_BYTES);   /* this delivery's bursts */
        for(uint32_t i = 0; i < nd; i++) if(bfh_rv_later(nb + i)) g_bfh_rv_later++;   /* heard on the shared clock (#173) */
        nb += nd; }                                                                    /* past this delivery */
    g_bfh_last_dlv_ms = k_ticks; g_bfh_fw_base = nb; g_bfh_fw_done = 0; g_bfh_cl = 0u;   /* the call is here */
    g_bfhe_take_ms = 0u; g_bfhe_term_ms = 0u; g_bfhe_gap_max = 0u;   /* the call-end timing's window restarts */
    uint32_t b = bfh_burst_plus(nb, BFH_RXLEAD);
    uint32_t k = bfh_khz(g_vrx.v3_iv, b, g_vrx.v3_slot);
    if(!g_bfh_live) g_bfh_call_hops = 0;
    g_bfh_live = 1;
    if(!k || k == g_cur_khz){ bfh_rx_relatch(); return; }
    { uint32_t lat = (uint32_t)((DWT_CYCCNT - g_bfh_dlv_cyc) / CYC_PER_US); if(lat > g_bfh_lat_max_us) g_bfh_lat_max_us = lat; }
    if(bfh_retune(k, 'D', 0u) > 0){ g_bfh_rx_hops++; aesfh_voice_rx_atrisk(&g_vrx, b); }   /* a failure counts inside */
}
/* the free-wheel: called every RX tick (<= ~15 ms apart) */
static int radio_call_ended(void);   /* the far end's terminator (the predicate, with the RX call state below) */
/* A received call's boundary line: printed where the call ends — the 0x0d teardown, or the end of a burst-FH follow
 * whose call was kept through its loss (#70). Per-call counters on it: a walkie session is many calls, and the question
 * (did the radio deliver and re-inject this call?) is per call. Totals since boot (R-M1): the host takes the delta
 * between successive lines. reinjected > 0 with no audio points past the baseband to the codec; delivered = 0 points
 * at the relay/FSM. The call's decrypt verdict is on it too (the listen epilogue's `decrypt:` line reads the counters
 * after the next arm has reset them), after rx-reinjected, so walkie.py's CALL_END parse is unchanged. rx-dropped is on
 * the verbose dmr2 prints; this terse line is machine-parsed by walkie.py and fhrejoin.py (check_recipe_parsers). */
static void dmr_rx_call_end_line(void){
    puts_("  [call ended: PM=82 re-hunt  rx-delivered="); putdec(g_dmr_rxdlv);
    puts_(" rx-reinjected="); putdec(g_dmr_rxreinj);
    if(g_arm_ctx.enc){ puts_(" decrypt="); putdec(g_vrx.matched); putc_('/'); putdec(g_vrx.sf_total);
                       puts_(" synced="); putdec(g_vrx.v3_locked); }
    puts_("]\n");
}
static void bfh_rx_freewheel(void){
    if(!g_bfh_live || g_tx_active) return;
    /* Keep hopping the call's schedule, or park on the rendezvous: the decision is bfh_rx_follow (bfh_txclk.h,
     * host-tested by bfhtxclkhost), each reason counted.
     * - The terminator was heard: the call has ended, so back to the rendezvous now, where a quick re-key's header airs.
     *   radio_call_ended() is the predicate (check_terminator_rx: the flag has one reader); the next call's first
     *   delivery clears it, and that call re-lives the clock.
     * - Otherwise the call is followed (#70): a loss with no terminator is a fade as often as an un-key, and the tick
     *   kept the call and its v3 clock through it (dmr_rx_tick, kept = 3), so the first burst heard again is decrypted
     *   and followed (bfh_rx_on_delivery skips the bursts the gap lost). Followed for BFH_RX_FOLLOW_MS with nothing
     *   heard, the call is gone (or the thread is): park, and owe the next carrier session its crypto arm, as the 0x0d
     *   teardown the tick no longer ran would have — the clock the follow kept must not decrypt whatever is heard next
     *   (a new over, or this one re-entered on a rendezvous visit). */
    const uint32_t el = k_ticks - g_bfh_last_dlv_ms;
    switch(bfh_rx_follow(radio_call_ended(), el)){
    case BFH_FW_TERM:   g_bfh_term_ended++; bfh_park(); return;
    case BFH_FW_EXPIRED:
        if(g_bfh_cl) dmr_rx_call_end_line();   /* a call kept through its loss ends here, not at the teardown (#70) */
        g_bfh_fw_expired++; bfh_park();
        bfh_rx_keep();                         /* ...but where it was is kept, before the arm it owes resets it (#189) */
#ifndef RXT_FAULT_FOLLOW_OWES_NO_ARM     /* R-C3 */
        aesfh_voice_rx_drop_queue(&g_vrx); g_rx_call_torn = 1u;
#endif
        return;
    default: break;
    }
    uint32_t m = el / BFH_SLOT_MS;                         /* delivery slots that have passed with nothing */
    if(m <= g_bfh_fw_done) return;
    g_bfh_fw_done = m;
    if(el - m * BFH_SLOT_MS > 15u) return;                 /* noticed too late in this slot: the window is gone */
    uint32_t b = bfh_burst_plus(g_bfh_fw_base + m, BFH_RXLEAD);
    uint32_t k = bfh_khz(g_vrx.v3_iv, b, g_vrx.v3_slot);
    if(!k || k == g_cur_khz) return;
    if(bfh_retune(k, 'F', 0u) > 0){ g_bfh_fw_hops++; aesfh_voice_rx_atrisk(&g_vrx, b); }   /* a failure counts inside */
}
/* the follow expired (#189): keep the call's decrypt position and when it was last heard, if the decrypt had it */
static void bfh_rx_keep(void){
    g_bfh_kept.on = (uint8_t)(g_vrx.v3_locked && !g_tx_active);
    if(!g_bfh_kept.on) return;
    g_bfh_kept.iv = g_vrx.v3_iv; g_bfh_kept.sub = g_vrx.v3_sub; g_bfh_kept.ms = g_bfh_last_dlv_ms; g_bfh_kept.n++;
}
/* the cold acquire's question (aesfh_voice_rx.iv_expect, set at every arm): is this clean window the kept call's? */
static int bfh_rx_kept_expect(uint32_t iv){
    if(!g_bfh_kept.on || g_tx_active) return 0;
    const uint32_t el = k_ticks - g_bfh_kept.ms;
    if(el > MP_PA_INTERLOCK_S * 1000u){ g_bfh_kept.on = 0u; return 0; }   /* no over outlasts the interlock */
    if(!bfh_rx_kept_iv(g_bfh_kept.iv, g_bfh_kept.sub, el, iv)) return 0;
    g_bfh_kept.locks++;                  /* the acquire locks on every 1 it is given */
    return 1;
}
/* #200: is the onset heard now the kept call coming back (bfh_rx_kept_visit)? Then it is a later rendezvous visit, whose
 * channel moves with the schedule: the RX FSM's onset records it (g_bfh_home_rx = 2), its home never governs, and once it
 * delivers a deferred edge is not held for it (fh_call_up). Its onset still waits like any other: until a decoded burst
 * says which call it is (a header or PI: bfh_rx_call_start_lc), it may be a new over keyed just before the edge. The clock
 * is dropped when a terminator is heard or we key (radio_call_end_note, bfh_tx_reset): the channel carries one call at a
 * time, so after either the kept call is not coming back, and a new call's onset keeps its first-visit hold. */
static int bfh_rx_kept_back(void){
    if(!g_bfh_kept.on || g_tx_active) return 0;
    const uint32_t el = k_ticks - g_bfh_kept.ms;
    return el <= MP_PA_INTERLOCK_S * 1000u && bfh_rx_kept_visit(g_bfh_kept.iv, g_bfh_kept.sub, el);
}
/* #200: a voice header or PI on our slot (lc77_note) is a call's START, which a faded call coming back mid-over never
 * sends: an onset taken for the kept call's return is a new call after all. Its home (the channel the onset was heard
 * on, recorded by the promotion) governs its first visit from here, and the kept call is not coming back. */
static void bfh_rx_call_start_lc(void){
    if(g_bfh_home_rx == 2u){ g_bfh_home_rx = 1u; g_bfh_kept.on = 0u; g_bfh_kept.hdrs++; }
}
static void bfh_status_print(void){
    puts_("burst FH: "); puts_(bfh_on() ? "ON" : "off");
    puts_("  every "); putdec(bfh_every()); puts_(" burst(s)  conceal "); puts_(bfh_conceal_of(g_bfh_conceal, g_bfh_conceal_ovr) ? "on" : "off");
    /* an active conceal override says so in the same words, so the bench's restore check ("BENCH OVERRIDE" still in
     * the `hop burst chan` reply fails the restore: benchctl restore_fh) covers it with no second test */
    if(g_bfh_conceal_ovr != BFH_OVR_NONE){ puts_(" (BENCH OVERRIDE; setting: "); puts_(g_bfh_conceal ? "on" : "off"); puts_(")"); }
    puts_(g_bfh_ovr != BFH_OVR_NONE ? "  (BENCH OVERRIDE; channel: " : "  (the channel's; channel: ");
    if(g_bfh_set) { puts_("every "); putdec(BFH_EVERY[g_bfh_set - 1u]); } else puts_("off");   /* which one is live */
    puts_(")");
    puts_(bfh_enabled() ? "  [active on encrypted calls]" : (bfh_on() ? "  [inactive: needs a hop set and Digi Encrypt]" : ""));
    puts_("\n  since boot: tx-hops="); putdec(g_bfh_tx_hops); puts_(" rx-hops="); putdec(g_bfh_rx_hops);
    puts_(" fw-hops="); putdec(g_bfh_fw_hops); puts_(" skipped="); putdec(g_bfh_skipped);
    puts_(" parks="); putdec(g_bfh_parks); puts_(" tx-late="); putdec(g_bfh_tx_late);
    puts_(" tx-offcad="); putdec(g_bfh_tx_offcad); puts_(" tx-wheel="); putdec(g_bfh_tx_wheel_hops); puts_(" fail="); putdec(g_bfh_fail);
    puts_(" xband="); putdec(g_bfh_xband);                 /* burst hops that changed band */
    puts_(" concealed="); putdec(g_bfh_concealed); puts_(" rehunts="); putdec(g_bfh_rehunts);
    puts_(" relatch="); putdec(g_bfh_relatch);            /* same-channel re-latches (a burst that did not hop) */
    puts_(" slotlost-rehunts="); putdec(g_rx_slotlost_rehunts);
    puts_(" callend-rearms="); putdec(g_rx_callend_rearms); puts_(" rearm-echoes="); putdec(g_rx_rearm_echoes);
    puts_(" rx-lat-max-us="); putdec(g_bfh_lat_max_us);
    puts_(" rv-later="); putdec(g_bfh_rv_later);         /* later rendezvous bursts delivered: the shared clock's (#173) */
    /* the free-wheel's evidence (names chosen so no counter parser's `parks=` / `fw-hops=` can match them) */
    puts_("\n  free-wheel: gaps bridged, bursts lost:");
    for(uint32_t j = 0; j < BFH_GAP_NB; j++){
        putc_(' ');
        if(j + 1u == BFH_GAP_NB){ putc_('>'); putdec(BFH_GAP_HI[j - 1u]); }
        else { uint32_t lo = j ? BFH_GAP_HI[j - 1u] + 1u : 1u; putdec(lo); if(lo != BFH_GAP_HI[j]){ putc_('-'); putdec(BFH_GAP_HI[j]); } }
        putc_(':'); putdec(g_bfh_gap_h[j]);
    }
    puts_("  fw-expired="); putdec(g_bfh_fw_expired); puts_(" term-ended="); putdec(g_bfh_term_ended);
    puts_(" kept="); putdec(g_bfh_kept.n); puts_(" kept-locks="); putdec(g_bfh_kept.locks);   /* #189 */
    puts_(" kept-backs="); putdec(g_bfh_kept.backs); puts_(" kept-hdrs="); putdec(g_bfh_kept.hdrs);   /* #200 */
    puts_(" home-off-sched="); putdec(g_bfh_home_off);   /* overs keyed off the schedule channel (last: cur/sched) */
    if(g_bfh_home_off){ putc_(' '); putdec(g_bfh_home_off_cur); putc_('/'); putdec(g_bfh_home_off_sch); }
    /* the last live call end, timed (bfhe_note): ms after the last delivery, '-' = none since it */
    puts_("\n  last end ("); putdec(g_bfhe.n); puts_(" since boot): why="); putc_(g_bfhe.n ? g_bfhe.why : '-');
    puts_(" ms after the last delivery: 0x08 parsed="); bfhe_put(g_bfhe.p08); puts_(" 0x0d parsed="); bfhe_put(g_bfhe.p0d);
    puts_(" taken="); bfhe_put(g_bfhe.take); puts_(" ev="); puthex(g_bfhe.ev, 2); puts_(" term="); bfhe_put(g_bfhe.term);
    puts_(" park="); bfhe_put(g_bfhe.park); puts_(" tick-gap-max="); putdec(g_bfhe.gap);
    puts_("\n  last call: at-risk checked="); putdec(g_vrx.conceal_checked); puts_(" damaged="); putdec(g_vrx.conceal_hits);
    puts_("  live="); putdec(g_bfh_live);
    putc_('\n');
    /* the last BFH_RING_N retunes, oldest first: kHz, cause, ms (0.1) from the last terminator send to the retune and,
     * for a TX hop, to the relay edge that made it due. One line per retune; tagged so no counter parser matches it. */
    puts_("  TX last over: strays="); putdec(g_bfh_stray_n); puts_(" [ms since its first edge / phase vs the 60 ms cadence:");
    for(uint32_t j = 0; j < g_bfh_stray_n; j++){ putc_(' '); putdec(g_bfh_stray_ms[j]); putc_('/'); putdec(g_bfh_stray_ph[j]); }
    puts_("]  retune lag max="); putdec(g_bfh_lag_max_us / 1000u); putc_('.'); putdec((g_bfh_lag_max_us / 100u) % 10u);
    puts_(" ms, >12 ms: "); putdec(g_bfh_lag_n); putc_('\n');
    puts_("  retune trace (oldest first; ms vs the last terminator send"); puts_(g_unk_term_cyc ? "" : " - none since boot");
    puts_("; T/t = TX hop on a relay released by a request/delivery, W = TX slot clock (no edge in time), D = RX on a delivery, "
          "F = free-wheel, P = park):\n");
    const uint32_t w = g_bfh_ring_w, n = w < BFH_RING_N ? w : BFH_RING_N;
    for(uint32_t j = 0; j < n; j++){
        const uint32_t i = (w - n + j) % BFH_RING_N;
        const int32_t at = (int32_t)(g_bfh_ring_cyc[i] - g_unk_term_cyc) / (int32_t)(CYC_PER_US * 100u);   /* 0.1 ms */
        puts_("   rt "); putdec(g_bfh_ring[i]); putc_(' '); putc_(g_bfh_ring_why[i]);
        puts_(" at="); putc_(at < 0 ? '-' : '+'); putdec((uint32_t)(at < 0 ? -at : at) / 10u); putc_('.'); putdec((uint32_t)(at < 0 ? -at : at) % 10u);
        if(g_bfh_ring_edge[i]){
            const int32_t e = (int32_t)(g_bfh_ring_edge[i] - g_unk_term_cyc) / (int32_t)(CYC_PER_US * 100u);
            puts_(" edge="); putc_(e < 0 ? '-' : '+'); putdec((uint32_t)(e < 0 ? -e : e) / 10u); putc_('.'); putdec((uint32_t)(e < 0 ? -e : e) % 10u);
        }
        putc_('\n');
    }
}

/* at_key: 1 = dmr_over landing the dwell its key falls in (#203), 0 = the service's tick (RX tick, relay loop, unkey
 * wait). The landing is the same; only the timeline's kind differs (H4). */
static void fh_hop_tick(int at_key){
    /* the park's lazy expiry runs with FH off too: returning before pair_hop_parked() is asked would never end an
     * idle joiner's linger, and its next front-panel over would key the rendezvous */
#ifndef FH_FAULT_PARK_NEVER_EXPIRES     /* R-C3 */
    if(!hop_N()){ (void)pair_hop_parked(); return; }
#else
    if(!hop_N()) return;
#endif
    /* The received call's first-visit clock starts when the call goes active (a delivery, or a self-decoded call):
     * here, every tick, ahead of every early return, so it starts on time whether or not an edge is pending
     * (bfh_rv.h) */
    if(g_bfh_home_rx && !g_bfh_home_dlv_ms && radio_rx_call_active()) g_bfh_home_dlv_ms = k_ticks ? k_ticks : 1u;
    if(g_bfh_live) return;                     /* the burst engine owns the frequency during this call */
    fh_band_service();
    /* Not while pairing: the hop sequence comes from the root seed and pairing is what establishes it, so hopping
     * through a pairing window walks the radio off the channel its peer is trying to reach. Bounded by a deadline
     * inside pair_hop_parked(), so a missed clear cannot strand FH off. */
    if(pair_hop_parked()) return;
    uint32_t t   = rtc_read();
    /* The schedule owns the arithmetic (rtc_hop.inc.c): at the shipped constants this is exactly `t / FH_DWELL_S`
     * (hopschedhost proves the equivalence over a full day of seconds), and it also hands back the dwell's start
     * second, which keeps the key slot on absolute time once dwells stop being uniform. One derivation, shared:
     * fh_net_khz_at() is the same function the control-burst path uses, so the voice and control planes cannot land
     * on different channels through drifting copies. */
    uint32_t ctr = 0u, idx = 0u;
    uint32_t net_khz = fh_net_khz_at(t, &ctr, &idx);
    /* The RTC-only trigger. Deferring the hop to the shared 60 ms burst edge did not help (RTC-only: 17 hops, 384 /
     * 246 / 206 delivered; edge-gated: 6 hops, 102, deadlocked because the counter stalls with the link; edge +
     * fallback: 17 hops, 115), so alignment is not the loss and the extra machinery only costs throughput. The
     * remaining suspect is baseband re-acquisition after the RF moves, which g_fh_reacq_* measures. */
    /* A new net (another channel frequency or colour code: hop_net) is a new sequence: re-land at once, for every
     * writer (a channel select, the CC row, `rf freq`, the boot record, a pairing's restore). */
    { const uint32_t net = hop_net(); if(net != g_fh_last_net){ g_fh_last_net = net; g_fh_last_ctr = 0xFFFFFFFFu; } }
    if(ctr == g_fh_last_ctr) return;            /* one hop per dwell, on the RTC counter edge */
    /* #179: fh_net_khz_at()'s contract — 0 = no channel, the caller keeps its own. hop_N() was non-zero above and the hop
     * set changes only under g_bus, which this tick holds, so a 0 here is a writer that broke that rule (rtc_hop.inc.c, the
     * hop set's declaration): named (E-0A01, once per dwell) and never tuned to — hop_land(0) is rf_tune(0), an unlock
     * (E-0303) and a deaf dwell. Nothing has moved yet: the next tick retries the same edge. check_bandplan PART 3 pins it. */
    if(!net_khz){
        if(g_fh_nochan_ctr != ctr){ g_fh_nochan_ctr = ctr; g_fh_nochan++; fault_note(E_FH_NOCHAN, (uint8_t)(idx >> 8), (uint8_t)idx, 0); }
        return;
    }
    /* A call's start does not move (bfh_rv.h): the edge waits, not consumed, through our header and first visit, or a
     * received call's onset and its first visit; the first tick after takes it. Burst FH (bfh_khz keeps both on the
     * call's home) and slow FH alike; encrypted calls only (g_enc_on: a clear over's frame count stays 0).
     * A waited edge is then taken at edge + FH_EDGE_DEFER_MS by both radios (bfh_rv.h), not when this radio's own hold
     * ends, which differs between the two by the pipeline (a superframe lost on slow FH). g_fh_edge_deferred marks the
     * edge as deferred so the release stays at the aligned instant after the hold itself has ended.
     * That instant is for a call that is still up (fh_edge_waits, bfh_rv.h). A deferred edge whose call has ended (our
     * over un-keyed, a received over torn down), or that only ever waited for an onset (the false carrier after our
     * own park), is taken at the first tick nothing holds it; holding it to edge + 2.88 s leaves the other radio,
     * un-keyed, on the schedule's channel, where it keys its next over unheard. */
    const int _fw = fh_dwell_waits(g_tx_active, g_rl_sent, radio_rx_busy(), radio_rx_call_active(), !g_tx_active && bfh_home_now() != 0u);
    const int _up = fh_call_up(g_tx_active, radio_rx_call_active(), g_bfh_home_rx == 2u && g_bfh_kept.on);   /* our over, or a received call delivering: not the kept call's return (#200) */
    if(g_enc_on && g_fh_edge_deferred == ctr && !fh_edge_waits(1, _up, _fw)){
        g_fh_edge_deferred = 0xFFFFFFFFu; g_fh_edge_early++;             /* the release: this edge waits no more */
    }
    if(g_enc_on && fh_edge_waits(g_fh_edge_deferred == ctr, _up, _fw)){
        g_fh_edge_deferred = ctr;
        uint32_t esec; uint16_t ems;
        if(rtc_fine(&esec, &ems)){
            fh_dwell_t edw; fh_dwell_at(esec, &edw);
            if(!fh_deferred_due(esec * 1000u + ems, edw.t0 * 1000u)){ g_fh_dwell_waited++; return; }   /* check_fh_timing rule 19 */
        }
    }
    uint32_t prev_ctr = g_fh_last_ctr;          /* a keyed cross-band hop may wait for the off-slot */
    g_fh_last_ctr = ctr;

    uint32_t khz = net_khz;
    uint32_t t0  = DWT_CYCCNT;
    /* Seamless re-join. `cold` = neither transmitting nor in a live RX call: a fresh boot/flash or a radio still
     * hunting, trying to land on the net's current time-locked channel. rf_hop_fast() is cal-free and only locks
     * within the current calibration's ~±3 MHz reach (calspan), so a first hop to a channel farther than that lands
     * unlocked (g_fh_nolock) and the receiver never acquires. The cold hop takes the full cal path when it needs it:
     * there is no 123 us mid-call budget while hunting, and landing locked on a possibly distant channel is what lets
     * a restarted radio re-join a sequence in progress, with no `hopclear` and nothing signalled. A keyed TX
     * (g_tx_active) and an actively delivering RX (radio_rx_call_active) keep the fast, cal-free hop the mid-call
     * 123 us budget depends on. */
    int cold = (!g_tx_active && !radio_rx_call_active());
    uint8_t hk = cold ? (khz == g_cur_khz ? 3u : 1u) : 2u;   /* the timeline's 'H' kind; a cold landing on the
                                                                 * channel it is on is H3 (hop_land returns at once) */
    if(cold){
        /* hop_land() tries the cal-free retune first and calibrates only on a real unlock (stock's policy), and
         * returns whether the radio actually landed locked. */
        int xb = ((khz >= RF_BAND_SPLIT_KHZ) != (g_cur_khz >= RF_BAND_SPLIT_KHZ));
        /* The receive DSP block splits at 300 MHz, not at the 200 MHz cal split xb tests: a 222 <-> 440 MHz landing
         * (one FH band) would keep the other band's 0x33/0x34 words. xdsp decides the DSP block + the fork; xb keeps
         * the cal/band decisions. */
#ifndef FH_FAULT_DSP_ON_CAL_SPLIT     /* R-C3 */
        const int xdsp = ((khz < RX_DSP_SPLIT_KHZ) != (g_cur_khz < RX_DSP_SPLIT_KHZ));
#else
        const int xdsp = xb;
#endif
        /* The destination band's receive map before the latch, in stock's order (frequency -> map -> latch).
         * First-edge lock misses on a UHF -> VHF crossing are caught by the PLL watchdog's re-entry, as stock's are.
         * Note: AT1846S reg 0x21 is receive status (stock reads only its low nibble, analog squelch); a 0x00 high byte
         * is a symptom of being unlocked, not the end of a VCO calibration. The fork after hop_land still runs: same
         * end state. */
        if(xdsp && g_mode == MODE_DMR) digital_rx_dsp_block(khz < RX_DSP_SPLIT_KHZ);
        /* A landing that did not lock is re-driven next tick (the arm's own converge rule, `if(!landed && on_sched)`);
         * otherwise a failed cold landing leaves the receiver deaf until the next dwell edge (up to 8 s) while the
         * trail and the hop count publish it as landed. Once per dwell, not every tick: rf_tune_run moves g_cur_khz
         * before it can fail, so each retry would be an "unchanged channel, unlocked" landing straight back into
         * rf_tune (~8 ms of g_bus) on every service tick, each re-arming the PLL watchdog's 100 ms hold, so the
         * watchdog's own repair (the AT1846N 0x27 VCO cal) never gets a turn and E-0303 floods the fault ring. One
         * re-drive, then the watchdog owns the channel until the next dwell edge. The first failed attempt is not
         * published (hop count, trail, re-acquisition stopwatch); the re-drive's outcome is published either way: it is
         * the dwell's channel, and the PLL watchdog owns its repair. */
        const int land_ok = hop_land((uint32_t)khz);
        /* a band change also changes the receive DSP block (digital_rx_dsp_block's VHF/UHF 0x33/0x34): hop_land
         * retunes, it does not re-run the receive map. dmr_drv_enter does both; so does this. */
        if(xdsp && g_mode == MODE_DMR) digital_rx_at1846_fork(1);
#ifndef FH_FAULT_COLD_LAND_IGNORED     /* R-C3 */
#ifndef FH_FAULT_REDRIVE_UNBOUNDED     /* R-C3 */
        /* once per (dwell, channel): a band flip / seed / plan change inside a dwell that has already spent its
         * re-drive is a different landing and gets its own */
#ifndef FH_FAULT_REDRIVE_ONE_LATCH     /* R-C3 */
        const uint8_t rb = fhb_band((uint32_t)khz);
#else
        const uint8_t rb = 0u;
#endif
        if(!land_ok && (g_fh_redrive_ctr[rb] != ctr || g_fh_redrive_khz[rb] != (uint32_t)khz)){
            g_fh_redrive_ctr[rb] = ctr; g_fh_redrive_khz[rb] = (uint32_t)khz; g_fh_last_ctr = 0xFFFFFFFFu; return; }
#else
        if(!land_ok){ g_fh_last_ctr = 0xFFFFFFFFu; return; }
#endif
#else
        (void)land_ok;
#endif
    /* A mid-call hop across the 300 MHz receive-DSP split is a cross-band hop too (222 <-> 440 MHz in one FH band): the
     * fast hop leaves the other band's 0x33/0x34 words, and the PLL watchdog's re-entry omits the map by design
     * (rf.inc.c), so they would stay until a re-arm. Except keyed with the slot gate disarmed: the full keyed retune
     * needs the off-slot, and refusing a DSP-split-only hop there would keep the over on the old channel for the
     * dwell; it takes the fast hop (the receive DSP block is not live while keyed, and the post-over re-arm runs the
     * fork on the new channel). Only the 200 MHz cal split is refused there. */
    } else if(fh_xband_needed(khz)){
        /* Cross-band mid-call (a full retune is ~4 ms a leg, 342 of 342 locked). Keyed: rf_xband_keyed() in our
         * off-slot only (the slot gate holds the drive at 0 there); if this tick is not in that window, the dwell is
         * not consumed and the next relay-loop tick tries again (at most one slot, 60 ms). With the slot gate disarmed
         * there is no off-slot to find, so the hop is refused and counted. Receiving: the full retune + the band's
         * receive map, after a delivery (the caller's timing). The condition and the retune are fh_xband_needed /
         * fh_xband_midcall, shared with the burst engine; only what -1 / 0 mean is the dwell's own rule. */
        const int xr = fh_xband_midcall(khz);
#ifndef FH_FAULT_XBAND_DWELL_CONSUMED     /* R-C3 */
        if(xr < 0){ g_fh_last_ctr = prev_ctr; return; }   /* not now: not consumed, the next pass retries */
#endif
        if(xr == 0) return;                                 /* refused (slot gate disarmed): consumed, counted g_fh_bandrej */
    } else if(khz == g_cur_khz){
        /* The same channel: nothing to retune. A dwell edge can land where the radio already is (Between overs'
         * substitute, or the first tick of an over keyed on its schedule channel), and re-latching an unchanged
         * frequency is pure risk: every one of 8 fast hops that missed lock in 120 keys was X -> X. Stock never
         * re-latches without a change. */
        g_fh_us = 0;
        hk = 3u;
    } else {
        /* A refused hop is not a hop. rf_hop_fast() returns 0 when the target would cross the VHF/UHF divide: it
         * declines rather than retuning through the wrong filter, front end and PA calibration (see its banner).
         * Everything below publishes "where the radio is now" (the hop count, the live channel, the on-screen trail,
         * the re-acquisition stopwatch); running it on a refusal would display a frequency the radio is not on.
         * g_fh_last_ctr is already advanced above, deliberately: the dwell is consumed either way, so a refused hop is
         * retried on the next counter edge rather than spun on within this one. */
        if(!rf_hop_fast(khz)) return;
        /* hop_us means the retune alone: rf_hop_fast also waits for PLL lock and applies the APC break-before-make,
         * both inside this span, so both are subtracted (the lock cost is reported separately). The cold full-cal hop
         * above does not touch g_fh_us: the metric is the mid-call fast retune only (~121 us). */
        uint32_t span = (uint32_t)((DWT_CYCCNT - t0) / CYC_PER_US);
        uint32_t off = g_fh_lock_us + g_fh_apc_us;
        g_fh_us = (span > off) ? (span - off) : span;
    }
    /* The dwell hop on the call timeline: 'H1' a cold landing (a receiver not yet in a call: the full retune), 'H2' a
     * fast mid-call / keyed retune, 'H3' the same channel (nothing retuned). A receiver counts as cold until its first
     * CHAN_D delivery (radio_rx_call_active) and burst FH goes live only with a burst clock, so a dwell edge inside a
     * call's onset (e0c/e10 .. L01 L00 .. D, ~340-460 ms) retunes it through the headers; this puts the hop itself on
     * the timeline beside the onset. */
    ctl_add('H', at_key ? 4u : hk);
    fh_q_check_set();                           /* a new hop set starts its quality counts from zero */
    g_fh_hops++; g_fh_last_khz = khz; g_fh_last_idx = (uint16_t)idx;
    /* shift-and-append: FH_TRAIL is 8 and a hop is seconds apart, so the copy is free and the array
     * stays in display order (oldest first) with no wrap arithmetic at the reader. */
    { const uint8_t lk = (uint8_t)rf_pll_locked();   /* one 0x0D read per landing, under the caller's bus */
      if(g_fh_trail_n < FH_TRAIL){ g_fh_trail_ctr[g_fh_trail_n] = ctr; g_fh_trail_t[g_fh_trail_n] = t; g_fh_trail_lk[g_fh_trail_n] = lk; g_fh_trail[g_fh_trail_n++] = khz; }
      else { unsigned i; for(i=1;i<FH_TRAIL;i++){ g_fh_trail[i-1] = g_fh_trail[i]; g_fh_trail_ctr[i-1] = g_fh_trail_ctr[i]; g_fh_trail_t[i-1] = g_fh_trail_t[i]; g_fh_trail_lk[i-1] = g_fh_trail_lk[i]; }
             g_fh_trail[FH_TRAIL-1] = khz; g_fh_trail_ctr[FH_TRAIL-1] = ctr; g_fh_trail_t[FH_TRAIL-1] = t; g_fh_trail_lk[FH_TRAIL-1] = lk; } }
    g_fh_reacq_t0 = DWT_CYCCNT ? DWT_CYCCNT : 1u;   /* start the re-acquisition stopwatch */
    g_fh_reacq_dlv = g_dmr_rxdlv;
}

/* The last over's relay, latched (the console print at un-key is not read on the button path). A failing over
 * transmits the 3rd AMBE frame of every burst stale (an exact copy from 2 bursts earlier: the baseband re-sent its
 * slot), so what each relay write carried must be observable: deliveries, inter-delivery gaps, and a histogram of the
 * delivered length g (bytes handed to tx_relay_service). */
static uint32_t g_rl_dn = 0, g_rl_dmin = 0, g_rl_dmax = 0, g_rl_dgap = 0, g_rl_len[6] = {0};   /* len buckets: <9,9,18,27,36,>36 */
/* per-step worst times inside the relay loop (ms) + the delivery index where the worst inter-delivery gap fell:
 * [0]=ui [1]=pll_watchdog_tx_tick [2]=chan_d_recv [3]=tx_relay_service [4]=fh_hop_tick
 * [0] is not a relay step: the UI does not run inside this loop (R-U3; a UI tick there costs 43-104 ms a frame and
 * relay gaps > 90 ms). It is the panel thread's longest frame during this over (t_ui, rtos.inc.c): non-zero proves the
 * screen painted while the relay ran, the case the loop must survive. */
static uint32_t g_rl_stepmax[5] = {0}, g_rl_gap_at = 0;
/* Why the last relay loop ended, printed by dmr_over after the un-key and the re-arm (R-U3: the loop prints nothing;
 * usb_cdc_putc blocks on a full ring, so a host that stopped reading would hold the PA up behind a warning). */
enum { RL_END_HOLD, RL_END_ABORT, RL_END_CAP, RL_END_TOT, RL_END_PA, RL_END_IV, RL_END_PTT };
static uint8_t g_rl_end;
static volatile uint32_t g_ui_frame_over;   /* t_ui's longest frame (ms) since the over began — tx_sustain zeroes it */
static uint32_t g_rl_stash0 = 0, g_rl_fromstash = 0;   /* stale deliveries found queued at key-up (discarded) / taken from the FIFO this over */
static uint16_t g_rl_stash_req = 0;   /* key-up queue: bit i = 1 when record i (oldest first) is a request */
static uint32_t g_rl_stale_drop = 0;  /* received-call deliveries dropped from the queue head at key-up */
static void tx_relay_report(void){
    puts_("  tx-relay (last over): deliveries="); putdec(g_rl_dn); puts_(" inter-ms min="); putdec(g_rl_dmin);
    puts_(" max="); putdec(g_rl_dmax); puts_(" gaps>90ms="); putdec(g_rl_dgap);
    puts_(" len[<9,9,18,27,36,>36]="); for(int i=0;i<6;i++){ putdec(g_rl_len[i]); if(i<5) putc_(','); }
    puts_(" worst-gap-at-delivery="); putdec(g_rl_gap_at);
    puts_(" step-max-ms[ui,pll,recv,commit,fh]="); for(int i=0;i<5;i++){ putdec(g_rl_stepmax[i]); if(i<4) putc_(','); }
    puts_(" end="); putdec(g_rl_end);   /* RL_END_*: 0 hold 1 abort 2 cap 3 tot 4 PA 5 IV 6 PTT */
    puts_(" stale-at-key="); putdec(g_rl_stash0);
    puts_(" ("); for(uint32_t i = 0; i < g_rl_stash0 && i < 16u; i++) putc_(((g_rl_stash_req >> i) & 1u) ? 'R' : 'D'); putc_(')');
    puts_(" dropped="); putdec(g_rl_stale_drop);   /* the received call's deliveries ahead of the first request */
    puts_(" from-fifo="); putdec(g_rl_fromstash);
    puts_(" sent-on[req,dlv]="); putdec(g_rl_sent_req); putc_(','); putdec(g_rl_sent_dlv);   /* the relay's phase */
    puts_(" requests="); putdec(g_rl_reqs); puts_(" sent="); putdec(g_rl_sent); puts_(" ring-ovf="); putdec(g_rl_ovf); putc_('\n');
}
static void dmr_drv_tx_sustain(const engine_ctx *c){
    uint8_t tx_rel_n = 0;
    uint32_t last = DWT_CYCCNT, elapsed = 0;   /* wrap-safe elapsed (DWT wraps at 35.8s) */
    /* relay-cadence probe: inter-delivery gaps starve the baseband modulator (the deviation fluctuates) */
    uint32_t prev = DWT_CYCCNT, dmin = 0xFFFFFFFFu, dmax = 0, dn = 0, dgap = 0;
    g_fh_hops = 0; g_fh_us = 0; g_fh_last_khz = 0; g_fh_last_ctr = 0xFFFFFFFFu; g_fh_trail_n = 0;
    g_fh_nolock = 0; g_fh_lock_us_max = 0; g_fh_lock_us = 0; g_fh_nolock_from = g_fh_nolock_to = 0; g_fh_nolock_land = 0;
    g_fh_bandrej = 0; g_fh_apc_us = 0;   /* per call, like every counter here */
    g_fh_xband = 0; g_fh_xband_fail = 0; g_fh_xband_us_max = 0;   /* per call */
    g_hop_keyed_reedges = g_hop_keyed_held = g_hop_drive_repaid = 0;   /* per over */
    g_fh_rtc0 = rtc_read();   /* no shared counter needed: the RTC is the shared state */
    g_fh_reacq_t0 = g_fh_reacq_sum = g_fh_reacq_max = g_fh_reacq_n = 0;
    for(int i=0;i<6;i++) g_rl_len[i] = 0;   /* per over */
    /* Do not empty the delivery FIFO here: the 6-7 entries queued at key-up are not only the peer's stale RX
     * deliveries, they include this over's own first TX deliveries, parked during the ~400 ms arm, and the relay
     * needs them (emptying it took the decrypt ratio from ~50% to 0% on 7 of 8 overs). The count is kept as evidence
     * (stale-at-key). */
    g_rl_stash0 = g_cdstash_n;
    g_rl_stash_req = 0;
    for(uint8_t i = 0; i < g_cdstash_n && i < 16u; i++){                         /* the queued records, oldest first */
        if(!relay_is_delivery(g_cdstash_p0[(uint8_t)((g_cdstash_r + i) % CDSTASH_N)])) g_rl_stash_req |= (uint16_t)(1u << i);
    }
    /* A delivery ahead of the over's first request is the call still arriving when the radio keyed, not one of ours;
     * ringed as this over's first frame it would put a stale frame in every send and the whole over airs undecodable.
     * Drop just those; the over's own deliveries (after the requests) stay. The rule is relay_stash.h (host-proven,
     * relaystashhost). */
    g_rl_stale_drop = relay_stale_head(g_cdstash_p0, g_cdstash_r, g_cdstash_n, CDSTASH_N);
    g_cdstash_r = (uint8_t)((g_cdstash_r + g_rl_stale_drop) % CDSTASH_N);
    g_cdstash_n = (uint8_t)(g_cdstash_n - g_rl_stale_drop);
    uint32_t fs0 = g_cd_from_stash;
    for(int i=0;i<5;i++) g_rl_stepmax[i] = 0;
    g_rl_gap_at = 0; g_rl_end = RL_END_HOLD; g_ui_frame_over = 0;
    tx_relay_reset();
    bfh_tx_reset();
    /* RADIO-LOOP tx_relay — radio work only: nothing that paints, prints or saves (R-U3, check_panel_thread rule 5) */
    for(;;){
        if(io_abort_requested()){ g_rl_end = RL_END_ABORT; break; }
        /* End the over on the PA's own state, as fm_over does: the key-down cap and the PA interlock un-key through
         * keydown_check (rf_tx_off) without stopping this loop, which would keep relaying into an un-keyed radio (in
         * the walkie for as long as PTT is held, the baseband still in TX WORK_MODE: deaf). */
        if(g_keydown_tripped){ g_keydown_tripped = 0u; g_rl_end = RL_END_CAP; break; }
        if(hw_tot_expired()){ g_rl_end = RL_END_TOT; break; }   /* opt-in TOT (ships off): forced off already */
        if(g_pa_tripped || !g_tx_active){ g_rl_end = RL_END_PA; break; }
        /* The v3 IV space of this over is spent (superframe 0xFFF): voice_session.c then emits zeros (no keystream is
         * reused), but nothing else ends the over. Unreachable under MP_PA_INTERLOCK_S (300 s vs 1474.6 s); if it is
         * ever reached the over stops and says why (E-0602, ctx 2 = exhausted). */
        if(c->enc && g_vtx.exhausted){ fault_note(E_IV_LEASE, 2u, 0u, 0u); g_rl_end = RL_END_IV; break; }
        if(elapsed_ms_step(&last, &elapsed) >= c->hold_ms) break;
        /* Poll the PLL through the key, on the path that actually runs: this loop is what `dmr2 tx` and the PTT run,
         * and the service-thread watchdog cannot cover it, because dispatch() holds g_bus for the whole keyed command,
         * so t_service is blocked for the entire over. Without it nothing checks that the transmitter produces a
         * carrier (a key measured at 7.6 dB peak-to-floor, against 68-70 dB for a real carrier, reported relayed=54
         * with no fault). Self-gated to ~100 ms and reentrancy-guarded (rf.inc.c); raises E_TX_NOCARRIER. */
        uint32_t _tp = DWT_CYCCNT;
        pll_watchdog_tx_tick();
        { uint32_t _d = (DWT_CYCCNT - _tp)/CYCLES_PER_MS; if(_d > g_rl_stepmax[1]) g_rl_stepmax[1] = _d; }
        /* FH, TX side: the same trigger and AES sequence as the RX tick, counted on the bursts this radio relays.
         * rf_hop_fast toggles the live enable, so on a keyed transmitter it drops tx_on for ~12 us rather than rx_on.
         * Guarded by hop_N(): with no hop set configured this is unreachable and TX is unaffected. */
        bfh_tx_tick();                                /* burst FH: retune ~12 ms after each relay */
        { uint32_t _t = DWT_CYCCNT; fh_hop_tick(0); uint32_t _d = (DWT_CYCCNT - _t)/CYCLES_PER_MS; if(_d > g_rl_stepmax[4]) g_rl_stepmax[4] = _d; }
        /* Walkie: PTT release ends the over. hold_ms stays the safety cap (clamp_keydown + the TOT still apply): a
         * release only ever stops TX earlier, it can never extend it. Debounced 2 polls; PA10 crosstalk has produced
         * a stuck TX on this hardware before. */
        if(g_dmr_ptt_walkie){
            if(!ptt_pressed()){ if(++tx_rel_n >= PTT_RELEASE_POLLS){ g_rl_end = RL_END_PTT; g_dmr_tx_end_release = 1; break; } }
            else tx_rel_n = 0;
        }
        uint8_t fr[CHAND_FRAME];
        uint32_t _tr = DWT_CYCCNT;
        int g = chan_d_recv(fr, CHAND_FRAME);              /* ~140ms block for a CHAN_D 0x01 delivery */
        { uint32_t _d = (DWT_CYCCNT - _tr)/CYCLES_PER_MS; if(_d > g_rl_stepmax[2]) g_rl_stepmax[2] = _d; }
        uint32_t _tc = DWT_CYCCNT;
        int dlv = tx_relay_service(fr, g);                 /* request-paced relay (stock's rule) */
        { uint32_t _d = (DWT_CYCCNT - _tc)/CYCLES_PER_MS; if(_d > g_rl_stepmax[3]) g_rl_stepmax[3] = _d; }
        if(dlv){
            uint32_t now = DWT_CYCCNT, dt = (now - prev) / CYCLES_PER_MS; prev = now;   /* inter-delivery ms */
            if(dn){ if(dt < dmin) dmin = dt; if(dt > dmax){ dmax = dt; g_rl_gap_at = dn; } if(dt > 90u) dgap++; }
            dn++;
            g_dmr_dlv++;
            g_rl_len[g < 9 ? 0 : g == 9 ? 1 : g == 18 ? 2 : g == 27 ? 3 : g == 36 ? 4 : 5]++;
        }
        /* No paint and no print here (R-U3): timing is critical in a radio loop. A UI frame costs 43-104 ms (~100 relay
         * gaps > 90 ms per over), and burst FH then loses the call in about half the legs. The display still tracks TX:
         * the panel thread t_ui paints it from the state this over publishes (st.tx = g_tx_active), sharing the CPU
         * 1 ms at a time instead of holding the relay for a frame. */
        wdt_kick();
    }
    /* RADIO-LOOP-END tx_relay */
    g_rl_stepmax[0] = g_ui_frame_over;   /* the panel's longest frame while this over ran (see g_rl_stepmax) */
    g_dmr_keyed = elapsed;
    g_rl_dn = dn; g_rl_dmin = dn>1?dmin:0; g_rl_dmax = dmax; g_rl_dgap = dgap;   /* latched for `dmr2 stat` */
    g_rl_fromstash = g_cd_from_stash - fs0;
    /* the relay-cadence figures are `dmr2 stat`'s tx-relay line (tx_relay_report: the same min/max/gaps, latched
     * above), not printed here, between the loop and the terminator */
}
/* the end-of-over warning, said once the radio is back on receive (the relay loop prints nothing) */
static void tx_relay_end_note(void){
    static const char *const W[] = { 0, 0, "KEY-DOWN CAP (PA already forced off)", "TOT (forced off)", "PA INTERLOCK (un-keyed)",
                                     "v3 IV space of this over spent - over ended (E-0602)", "PTT released -> stopped TX" };
    if(g_rl_end < sizeof W / sizeof W[0] && W[g_rl_end]){ puts_(g_rl_end == RL_END_PTT ? "  " : "  Warning: "); puts_(W[g_rl_end]); putc_('\n'); }
}

/* The un-key. Stock's un-key is ~440 ms and eight fields with no channel re-entry: terminator, +340 ms to let it air,
 * WORK_MODE=0 + VOCODER_SEL=0x10, +91 ms vocoder settle, MISC_GAIN/MOD_GAIN, WORK_MODE=RX. This one: the release
 * hold, the terminator, the waits below (relaying as it goes), then hw_leave_dmr_tx (WM converge, three codec writes,
 * the tx_rearm sequence) and the caller's re-arm. Measure before cutting any of it. */
/* Roger beep, defined in tones.inc.c (included after this file). Both self-gate on g_roger_mode, so calling them
 * unconditionally is correct: the enable lives with the tone framework, not at the call site. */
static void tone_roger(void);
static void tone_unkey_note(void);

/* The un-key waits for the baseband to take the terminator, relaying as it goes, as stock's un-key does. The relay is
 * a FIFO (stock's too: a 9-slot ring + pending count) that sits ~1-2 frames deep from key-up. The baseband withholds
 * the 0x43 ready-for-next until it has taken the terminator, and keeps requesting voice until then, so dropping
 * WORK_MODE after a few records would cut the 1-2 frames still queued and the terminator itself. Stock delays 10 ms,
 * then polls the burst queue empty every 4 ms up to 100 times (the baseband's ready-for-next for the terminator)
 * while its relay keeps answering requests: the 332-340 ms terminator -> WORK_MODE gap of the stock captures. So:
 * relay, request-paced as in the over, until g_sct_rdy43 moves past the pre-terminator snapshot (an inbound `20 43`:
 * sct_note_rdy43, type 0x20 only, as stock; counting any inbound field-0x43 frame would take the baseband refusing
 * the terminator, `05 43 05`, as "taken"), bounded by stock's 10 + 100 x 4 ms. Returns the frames relayed. */
#define DMR_UNKEY_TERM_WAIT_MS 410u
/* ...and then for the baseband to say the message is complete, stock's TX exit. Taking the terminator is not the end
 * of the transmission: the baseband still holds the bursts in its TX pipeline, and leaving at "taken" (~110 ms) cuts
 * the last 12 of 495 sub-frames (240 ms of speech) from every over (n=6). Stock stays in TX until the baseband's
 * 17 0a self-report (g_sct_txdone, sct.inc.c) or its busy timer (2000) runs out (terminator -> WORK_MODE 0 = 340 ms
 * in stock's capture). The timer's unit is not established; 2000 ms is the shorter reading and the one taken, so a
 * baseband that never reports holds the PA at most 2 s past the release, measured from the un-key's start with the
 * release hold below included (stock starts its timer at the stop, after its hold, so this is again the shorter). */
#define DMR_UNKEY_DONE_WAIT_MS 2000u
/* 150 ms: a deliberate, measured deviation from stock's 75 ms (R-R2's four bars):
 *   1. Mechanism: stock's release handler sleeps 75 ms, then stops the TX (event 0 -> TX exit pass 1 -> the
 *      terminator). Purpose not stated; its effect: the voice in the pipeline at the release airs before the
 *      terminator.
 *   2. Why better: at 75 ms the terminator overtook the pipeline in 3 of 6 overs (9 sub-frames = 180 ms of speech
 *      delivered before the release never aired; the baseband then reports "complete" ~80 ms after the terminator,
 *      not ~400), against 0 of 6 at 150 in the same runs. Requirement: complete the TX, never cut it short because
 *      PTT was released.
 *   3. Measured, with a control: above; plus 0 ms lost in 11 of 11 overs at 150 vs 120-180 ms in 9 of 9 at 0.
 *   4. Way back: this constant (the gate pins it; its mutant drops it to 75).
 * The hold does not delay a quick re-press: the baseband's 17 0a comes at the same time after the release either
 * way (89 + 13 + 440 = 542 ms, control 164 + 13 + 380 = 557 ms), so 75 only shortens the over's tail. */
#define DMR_UNKEY_RELEASE_HOLD_MS 150u
/* The un-key poll pace, a deviation under test (R-R2). The baseband writes its two TX-completion frames (`20 17 0a`,
 * `00 01 00`) ~53 us apart; a read ~57 us after the last relay byte reads while the baseband writes, and a tape showed
 * them word-interleaved (one extra frame queued, then every later reply one behind: E-0202/E-0203 at this loop's end).
 * Stock's DMR stack reads on OS-tick cadence (5 ms ticks), not microsecond polls. 1 ms keeps every relay request
 * answered (they come 20-60 ms apart here) while the read falls after the baseband's ~110 us of writing. Hypothesis:
 * the read/write race. */
#define DMR_UNKEY_POLL_US 1000u
/* the one un-key relay loop (all three waits): request-paced relay, the hop ticks and the watchdog, while *ctr == base
 * and the bound since t0 has not run out */
static int dmr_tx_unkey_wait(const uint32_t *ctr, uint32_t base, uint32_t t0, uint32_t bound_ms){
    int got = 0;
    while(*(const volatile uint32_t *)ctr == base && (DWT_CYCCNT - t0) / CYCLES_PER_MS < bound_ms){
        if(io_abort_requested()) break;
        uint8_t fr[CHAND_FRAME];
        int g = chan_d_recv(fr, CHAND_FRAME);
        if(tx_relay_service(fr, g)) got++;
        fh_hop_tick(0);   /* the sustain's hop tick here too: without it a dwell edge
                                   * inside this wait (~130 ms, up to 410) airs the last relays and the terminator
                                   * on the previous dwell's channel */
        bfh_tx_tick();            /* the drain relays bursts too: keep them on the burst schedule */
        wdt_kick();
        dwt_delay_us(DMR_UNKEY_POLL_US);   /* pace the polls: see DMR_UNKEY_POLL_US */
    }
    return got;
}
static int dmr_tx_drain_to_terminator(uint32_t rdy0){
    int got = dmr_tx_unkey_wait(&g_sct_rdy43, rdy0, DWT_CYCCNT, DMR_UNKEY_TERM_WAIT_MS);
    g_unk_term_taken = (uint8_t)(g_sct_rdy43 != rdy0 ? 1u : 0u);
    return got;
}
/* The second wait: the baseband's own "message complete" (done0 = g_sct_txdone before the terminator was sent: the
 * report can arrive inside the first wait's drains), bounded from t0 = the un-key's start. -> deliveries taken in. */
static int dmr_tx_wait_complete(uint32_t done0, uint32_t t0){
    int got = dmr_tx_unkey_wait(&g_sct_txdone, done0, t0, DMR_UNKEY_DONE_WAIT_MS);
    g_unk_done = (uint8_t)(g_sct_txdone != done0 ? 1u : 0u);
    g_unk_done_ms = (uint32_t)(DWT_CYCCNT - t0) / CYCLES_PER_MS;
    return got;
}
/* the release hold: the same loop on a counter nothing moves, so it runs its whole bound -> deliveries taken in */
static int dmr_tx_release_hold(uint32_t t0){
    static const uint32_t k_still = 0u;
    return dmr_tx_unkey_wait(&k_still, 0u, t0, DMR_UNKEY_RELEASE_HOLD_MS);
}
/* The relay pump: take a frame off CHAN_D, commit it, feed the watchdog. A function rather than inline because TBST
 * and DTMF over DMR both need exactly this: air N frames while a tone is gated on. Returns frames actually committed,
 * so a caller can tell "the baseband gave nothing" from "done". */
static int dmr_tx_pump(int frames){
    int got = 0;
    for(int i = 0; i < frames; i++){
        if(io_abort_requested()) break;
        uint8_t fr[CHAND_FRAME];
        int g = chan_d_recv(fr, CHAND_FRAME);
        if(tx_relay_service(fr, g)) got++;             /* the same request-paced relay as the sustain */
        wdt_kick();
    }
    return got;
}

/* the RX tick's NEW_EVENT cursor and the service's live latch, declared here: the un-key re-baselines both */
static uint16_t g_rxt_ev_seen = 0;
/* The one cursor re-baseline (listen start, the service's stand-offs and its live latch). A re-baseline discards the
 * events behind it, and a self-decoded call ends only on its 0x0d, so one skipped here would hold the call up
 * indefinitely. The skipped events are scanned for it (a 0x10 open is not replayed: a stand-off is not a call). */
static void dmr_rxt_ev_rebase(void){
    uint16_t behind = (uint16_t)(g_cd_ev_n - g_rxt_ev_seen);
    if(behind > CD_EVQ_N) behind = CD_EVQ_N;
    uint8_t had0d = 0u;
    for(uint16_t i = 0; i < behind; i++)
        if(g_cd_evq[(uint16_t)(g_cd_ev_n - behind + i) & (CD_EVQ_N - 1u)] == 0x0Du){ dmr_rx_sd_close(); had0d = 1u; break; }
    /* The call timeline records a re-baseline that discarded events: 'R' if a 0x0d was among them (a call end the
     * tick will never tear down), 'r' if not; the value is how many. It says whether a 0x0d was thrown away here or
     * never arrived. */
    if(behind) ctl_add(had0d ? 'R' : 'r', (uint8_t)behind);
    g_rxt_ev_seen = g_cd_ev_n;
}
static uint8_t  g_svc_ev_live;           /* tentative: defined with the RX service */
static void dmr_drv_tx_unkey(const engine_ctx *c){
    g_tx_voice_enc = 0xFFu;   /* no voice over on the air: the screen shows the setting again */
    /* Nothing is transmitted for the roger beep, deliberately: the receiving radio already knows the over ended and
     * sounds its own cue (tone_roger_rx in tones.inc.c), whereas airing one costs 180-700 ms of extra key-down on
     * every over. tone_roger() queues this radio's own beep. */
    /* Did this over close a PA-hot window? Judged since the key-up, not since the un-key started: an over a trip /
     * cap / TOT ended has already been un-keyed (rf_tx_off inside the hold), so its window closed before this
     * snapshot, and `hw txlast` would print PA-hot 0 for every capped over, a key that "never happened". */
#ifndef TXL_FAULT_PAHOT_FROM_UNKEY     /* R-C3 */
    const uint32_t _pahot_seq0 = g_pahot_seq_key;
#else
    const uint32_t _pahot_seq0 = g_pahot_seq;
#endif
    uint32_t _u0 = DWT_CYCCNT;
    g_unk_rel_pos = g_vb_txp; g_unk_rel_backlog = g_txr_n;   /* where the release fell in the stream (`hw txlast`) */
    /* The release hold before the terminator (DMR_UNKEY_RELEASE_HOLD_MS): a voice over whose PA is still keyed keeps
     * relaying for it (the rule the two waits below use: a data over, or a sustain the cap / TOT / interlock ended,
     * has nothing in the pipeline) */
    if(g_dmr_tx_armed == 1u && g_tx_active) g_unk_hold_relays = (uint32_t)dmr_tx_release_hold(_u0);
    else g_unk_hold_relays = 0u;
    g_unk_hold_ms = (uint32_t)(DWT_CYCCNT - _u0) / CYCLES_PER_MS;
    const uint32_t _uh = DWT_CYCCNT;   /* the terminator's own timing (`term`) starts after the hold */
    /* only a baseband TX-armed for this key gets the terminator + hangover (see g_dmr_tx_armed) */
    if(g_dmr_tx_armed){
        uint8_t f[16]; int n = hw_burst_build(HW_OP_TERM, f);          /* 05:43 = 02 .. Terminator-with-LC */
        /* A voice over still on the air sends its terminator and goes straight back to the relay: no blocking wait.
         * sct_wait_drain("dterm") returns when the baseband next sends anything, which is its next slot (~58 ms), with
         * nothing relayed and nothing hopped meanwhile. The release hold ends ~2 ms after a relay edge when the release
         * is in step with the relay (an echo's always is, a finger's some of the time), so the retune that edge made
         * due (12 ms after it) would run 60-63 ms after it, that burst would air whole on the previous burst's channel,
         * and the receiver would miss the terminator. Stock's un-key never blocks its relay (its DMR stack is another
         * thread that polls the burst queue while the relay keeps answering). So: send, mark, and the wait below (the
         * relay loop, hop ticks included) is the wait; the baseband's answer is read by that loop's reader as every
         * inbound frame is (chan_d_recv_raw -> sct_inbound_ctrl / sct_note_rdy43), so a refusal is still counted and
         * "taken" still ends the wait. A data over, and a voice over whose PA has already dropped, keep the drain:
         * _on_air is the rule the two waits below use. Measured: `hw txlast` term 0 ms (was 58), every end-of-over
         * retune 17-21 ms after its edge in 12 of 12, the terminator heard in 10 of 10 received; a fixed channel still
         * loses 0 sub-frames before the release (6 of 6). */
        const uint8_t _on_air = (uint8_t)(g_dmr_tx_armed == 1u && g_tx_active);
        uint32_t rdy0 = g_sct_rdy43;                                    /* before the send: its drain may lift the answer */
        uint32_t done0 = g_sct_txdone;                                  /* likewise the "message complete" */
        if(n > 0){ sct_send(0x05, f, (uint32_t)n); if(!_on_air) sct_wait_drain("dterm", SCT_ACK_MS, 16, 0); g_unkey_term_aired = 1u; }   /* no blocking wait on the air */
        if(n > 0) g_unk_term_cyc = DWT_CYCCNT;   /* the burst-FH retune trace's reference: the terminator is sent */
        g_unk_term_ms = (uint32_t)(DWT_CYCCNT - _uh) / CYCLES_PER_MS;
        { uint32_t _t = DWT_CYCCNT;
          /* A voice over waits for the baseband to take the terminator, relaying (stock). A data over keeps the
           * 4-record pump: its last real block already aired behind ctlb's own drain terminator, and its timing feeds
           * the time-sync RTT / ARQ timers. Only while the PA is still keyed: a sustain the key-down cap, TOT or
           * interlock ended has already un-keyed (rf_tx_off), so nothing the wait relays can air and it would only hold
           * g_bus up to 410 ms. The terminator is still sent above (the baseband is owed it); the 4-record pump drains
           * the answers as a data over does. */
          if(g_dmr_tx_armed == 1u && g_tx_active) g_unk_hang_relays = (uint32_t)dmr_tx_drain_to_terminator(rdy0);
          else { g_unk_hang_relays = (uint32_t)dmr_tx_pump(4); g_unk_term_taken = 2u; }   /* 2 = no wait (pump) */
          /* a voice over then stays keyed until the baseband reports the message complete (stock), taken or not
           * (stock's busy wait does not depend on it either); not a data over or a PA already dropped (as above) */
          if(g_dmr_tx_armed == 1u && g_tx_active) g_unk_hang_relays += (uint32_t)dmr_tx_wait_complete(done0, _u0);
          else { g_unk_done = 2u; g_unk_done_ms = 0u; }
          g_unk_hang_ms = (uint32_t)(DWT_CYCCNT - _t) / CYCLES_PER_MS; }
    } else { g_unk_term_ms = 0u; g_unk_hang_ms = 0u; g_unk_term_taken = 0u; g_unk_hang_relays = 0u; g_unk_done = 2u; g_unk_done_ms = 0u; }
    const uint8_t _voice_unkey = (uint8_t)(g_dmr_tx_armed == 1u);   /* read before the clear below */
    g_dmr_tx_armed = 0u;
    { uint32_t _t = DWT_CYCCNT;
      hw_leave_dmr_tx(c->khz, c->cc);                                 /* single-owner un-key + idle */
      if(g_bfh_live) bfh_park();                                      /* back to the rendezvous to listen */
      /* `sct tape unkey`: freeze the wire TAPE_FAULT_TAIL bytes from here (no-op unless armed). A voice over's un-key
       * only: a time-sync / ARQ data over between the arm and the voice key would freeze the tape on its un-key, and
       * `txtape=tail` would analyse a control burst's tail as the voice over's. */
      if(_voice_unkey) tape_note_unkey();
      tone_unkey_note();   /* every over stamps this radio's un-key; the roger is dmr_over's (voice) */
      g_unk_leave_ms = (uint32_t)(DWT_CYCCNT - _t) / CYCLES_PER_MS; }
    /* Publish to the shared TX telemetry: `hw txlast` is the canonical "what did the last key-down do" readout, and
     * _common.one_call scores every call from it. One telemetry surface, whichever driver keyed. END/ACT/SCT-requests
     * are witnesses this driver does not produce; they are zeroed rather than left holding another call's values,
     * because a stale witness is worse than an absent one. */
    g_txlast_seq++;
    g_txlast_slots   = g_dmr_dlv;
    g_txlast_relayed = g_dmr_rly;
    g_txlast_ms      = g_dmr_keyed;
    /* The PA-hot witness and the band: the PA-hot window is rf_tx_off's g_pahot_ms, taken only if this un-key closed
     * one (g_pahot_seq advanced); otherwise 0, never the previous key's window (a witness that reads the same whether
     * the PA fired or not measures nothing). */
    g_txlast_keyed_ms = (g_pahot_seq != _pahot_seq0) ? g_pahot_ms : 0u;
    g_txlast_khz      = c->khz;
    g_txlast_end = 0; g_txlast_act = 0; g_txlast_reqs = 0;
    g_txlast_valid = 1;
    /* The over's own NEW_EVENTs are not received events. A service pass blocked on g_bus behind the whole over wakes
     * with the radio re-armed and, without a re-baseline, would replay every event the TX path's drains routed (a
     * stale 0x10 unmutes HPL at idle, a stale 0x0c promotes rxtrans and stamps a carrier: a re-arm with no call on
     * air). Every over (voice and data) ends here, so the RX state resumes from now. */
    dmr_rx_sd_drop();    /* we transmitted: no self-decoded call survives our own over, and no hold after it */
#ifndef RXT_FAULT_OVER_EVENTS_REPLAY
    g_rxt_ev_seen = g_cd_ev_n; g_svc_ev_live = 0u;
#endif
    /* ...and the slot base with them: a SLOT_FOUND the TX path's drains routed during the over moves
     * g_ctl_7f past the key's snapshot, and the first tick after the over would promote an idle channel to PM=0x02
     * (deaf) */
#ifndef RXT_FAULT_UNKEY_SLOT_BASE     /* R-C3 */
    g_rx_slot_base = g_ctl_7f;
#endif
}

/* ---- RX voice loop: the symmetric inverse of the TX relay ----
 * enter() has already armed the baseband in DMR HUNT (dmr_rx_enter). Once the baseband frame-syncs a call it streams
 * delivered AMBE as CHAN_D 0x01; each frame is decrypted (dmr_ambe_crypt49 is symmetric: the same crypt the TX side
 * commits) and re-injected so the baseband vocodes it to the speaker.
 *   Session contract: the keystream is in lockstep frame for frame only when RX derives the same (seed, slot, nonce)
 *   as the transmitter. Seed and slot are shared out of band; the nonce arrives on air: TX draws a fresh CSPRNG nonce
 *   per key-down and publishes it as the PI/MI, and the receiver's v3 session (g_vrx, aesfh_voice_rx_start) locks on
 *   it. c->nonce is only the pre-PI bootstrap. The crypt is a deliberate difference from stock: a stock RX takes the
 *   baseband's cleartext AMBE straight through with no MCU crypt.
 *   The call-active edge, as stock: enter() leaves the baseband in PM=0x82 HUNT. When a call arrives the baseband
 *   emits NEW_EVENT (carrier/voice-active) on its own; stock then drives it into active DMR decode (mode packet
 *   40:00=01 10 18 00 00, then PROCESS_MODE 05:1a=02), and only then does the baseband emit SLOT_FOUND (0x7f) and
 *   stream CHAN_D. Passive polling alone leaves it stalled at carrier detect (carrier=1, vsync=0, delivered=0). The
 *   edge is unconditional: stock always drives this transition. */
/* Off: the AFC read is not stock and is rejected. sct_afc_read_raw's `sct_send(0x20, {0x05,0x03}, 2)` is answered
 * errcode 0x06 "error-processing-field" (type 0x20 field 0x05), so every "[AFC read n=.. offset=..Hz]" line it prints
 * is decoded from a NAK, not from AFC_CONFIG. Stock issues no such read. It also fires at the worst instant (NEW_EVENT
 * 0x0C, carrier detected, where delivery is set up) and reads the bus raw: it drives HPI_CS itself and consumes up to
 * 16 bytes with bare hpi_read_byte() outside chan_d_recv's framing, eating bytes of whatever record follows, so it can
 * desync the frame hunt just as the baseband would start delivering. Set to 1 only to demonstrate the fault. */
static uint8_t g_dmr_rx_afcread = 0u;    /* 1 = on carrier, read AFC_CONFIG once + dump (see above) */
/* Read CT3258 AFC_CONFIG (field 0x05, PI 1.2.3): TYPE=0x20 read, field 0x05 + DC-time-constant=3.
 * Response = ..05 <offset:s8 Hz, SATURATES beyond +-127> <reserved>. Fills buf, returns n. Uses the
 * sct.inc.c HPI primitives (defined earlier in the TU). Needs the SCT in RX with a signal present. */
static int sct_afc_read_raw(uint8_t *buf){
    GD_BRR = HPI_CS; for(int g=0; g<16 && !(GD_IDR & HPI_RDY); g++) (void)hpi_read_byte();
    GD_BSRR = HPI_CS; hpi_data_in();
    uint8_t f[2] = { 0x05, 0x03 }; sct_send(0x20, f, 2); rf_msdelay(6);
    int n = 0; GD_BRR = HPI_CS; for(int g=0; g<16 && !(GD_IDR & HPI_RDY); g++) buf[n++] = hpi_read_byte();
    GD_BSRR = HPI_CS; hpi_data_in();
    return n;
}
/* Live LCD telemetry for dmr2 rx: the RX chain read off the screen while the radio is unplugged (USB disables the
 * audio amp; unplugged, serial is lost but the LCD runs on battery). SLOT = SLOT_FOUND this listen; DLV = chan_d_recv
 * deliveries (the baseband handed over AMBE); DEC = decrypts run; ST = deliver state (0 hunt / 1 awaiting slot /
 * 2 active decode). DLV > 0 => the reader works; DLV == 0 with a real reception => the reader/deliver is the bug. */
/* ══════════════════════════════════════════════════════════════════════════════════════════════
 * The radio <-> GUI boundary (R-U2). PTT detection is a caller, architecturally separate from RX / TX.
 * Commands go one way, GUI -> radio: the radio layer reads no UX input (no ptt_pressed(), no keypad, no console).
 *   A PTT press is a caller deciding to transmit, never part of transmitting.
 * Status goes the other way, radio -> GUI: the radio publishes what it is actually doing (the g_radio_* block
 *   below) and the GUI reads that; the renderer never reads the RFIC itself (no at1846_read(0x1B) under g_bus from
 *   ui_tick).
 *
 * dmr_rx_tick() is the radio-layer unit of RX work: one pass of stock's RX service tick (AT1846S status poll ->
 * PI/MI re-seed -> CHAN_D receive/decrypt/re-inject -> event transitions). It takes no context, reads no UX input,
 * owns no screen, and keeps its cross-tick state in the g_rxt_* block so it is resumable. One caller drives it:
 * radio_rx_service(), the background service thread, the operator's path. The `dmr2 rx` console listen
 * (dmr_listen) is a view that watches this service run (check_ui_console_parity pins the single caller).
 * Note: the tick still prints 4 once-per-call transition diagnostics to the console. */
static uint16_t g_radio_rssi    = 0;   /* AT1846S 0x1b, published: the GUI's signal bar reads this */
static uint32_t g_radio_rssi_ms = 0;   /* k_ticks stamp of that read (0 = the radio has never polled) */
static uint32_t g_radio_dlv_ms  = 0;   /* k_ticks stamp of the last CHAN_D delivery = "a call is up" */
/* 1 while a console listen (dmr_listen) is running. The RX service does not stand off on it: it is the receiver the
 * listen is watching. It keeps two keying/arming actors off the radio for the window: boot_arm_service (a full DMR
 * entry under a running listen) and bpw_service (keys from t_service). */
static uint8_t  g_radio_cmd_owns = 0;
static uint16_t g_radio_rssi_peak = 0;   /* max RSSI (0x1b) since boot: did RF arrive? */

/* RSSI from the published 0x1b read: one conversion, beside the value it converts. ui_tick.inc.c labels the signal
 * bar with it, phonebook.inc.c stamps every roster entry with it and Radio Check reports it; two copies of a
 * calibration rule show a peer one number on the screen and another in the roster. The unit is dB above this radio's
 * own cal anchor, as stock uses it (S-meter bar i lights at anchor + 5*i), not dBm: stock never converts to dBm, the
 * AT1846S datasheet and a generator measurement both give 1 dB/count, and the per-unit anchor differs between radios
 * (18 vs 30 on two units). An absolute dBm needs the factory reference level, which is not in the firmware; one
 * external point is raw 36 ≈ -113 dBm. Callable on a latched value (a control message's RSSI is latched per burst in
 * ctlb_rx_route77, not read live when the message is later delivered); the anchor is the band the radio is on
 * (g_cur_khz). */
static int16_t rssi_raw_rel(uint16_t raw)
{ return (int16_t)((int)(uint8_t)(raw >> 8) - (int)rf_rssi_anchor(g_cur_khz)); }
static int16_t radio_rssi_rel(void) { return rssi_raw_rel(g_radio_rssi); }
/* the S-meter, stepped where 0x1B is read (radio_rssi_publish) and published for the GUI (R-U2) */
static uint8_t g_smeter_mode = UI_SMETER_STOCK;     /* the S-Meter setting: index into g_ui_smeter_hold */
static ui_smeter  g_radio_sm;
static ui_relhold g_radio_rh;
static volatile uint8_t g_radio_sig_bars;           /* held bars 0..4 (gated to receiving) */
static volatile int16_t g_radio_rel_held;           /* held dB above the cal anchor (main-screen RX bar) */
static uint16_t radio_rssi_raw(void) { return g_radio_rssi; }

/* The RSSI sampling trace, a permanent instrument. A control message's RSSI is the max of g_radio_rssi seen as each of
 * its bursts arrived (ctlb_rx_route77). DMR is TDMA: the sender's carrier is on for one 30 ms slot in 60, and a burst
 * reaches the receiver after it ends, so the read nearest an arrival may land in the empty slot (Radio Checks at a
 * fixed setup scatter ~30 dB, many at the idle floor). This records every 0x1B read (source: 1 = the RX loop's 10 ms
 * poll, 2 = the service's tick) and every burst arrival, both stamped in k_ticks (ms), and freezes the window when a
 * control message is delivered; `ctl rssi` prints it, so the reads can be placed against the slot timing. */
#define RSSI_TR_N   96u
#define RSSI_TB_N   24u
/* Packed: {u32, u8, u8} pads to 8 B; at 6 B the two 96-entry windows save 384 B of .bss (needed under the 8 KB
 * MSP-headroom floor). Nothing takes a member's address; the M4 loads it unaligned. */
typedef struct __attribute__((packed)) { uint32_t tk; uint8_t raw, src; } rssi_tr_t;
static rssi_tr_t g_rtr[RSSI_TR_N];  static volatile uint8_t g_rtr_w;
static uint32_t  g_rtb[RSSI_TB_N];  static volatile uint8_t g_rtb_w;
static rssi_tr_t g_rtr_msg[RSSI_TR_N]; static uint8_t g_rtr_msg_n;   /* the frozen window of the last message */
static uint32_t  g_rtb_msg[RSSI_TB_N]; static uint8_t g_rtb_msg_n;
static uint8_t   g_rtr_msg_latched;                                  /* what the message was scored at (raw hi) */
static void rssi_trace_read(uint16_t raw, uint8_t src)
{ uint8_t w = g_rtr_w; g_rtr[w].tk = k_ticks; g_rtr[w].raw = (uint8_t)(raw >> 8); g_rtr[w].src = src;
  g_rtr_w = (uint8_t)((w + 1u) % RSSI_TR_N); }
static void rssi_trace_burst(void)
{ uint8_t w = g_rtb_w; g_rtb[w] = k_ticks; g_rtb_w = (uint8_t)((w + 1u) % RSSI_TB_N); }
/* The message's RSSI is the peak read across its bursts. The RX loop reads 0x1B every 15 ms = 4 phase-locked reads
 * per 60 ms frame (carrier, carrier, the empty slot at about the idle floor, and an edge), so latching the read
 * nearest each burst arrival picks an arbitrary phase (raw 38..71 for one fixed link, while the in-slot peak holds at
 * 72..78). Stock's S-meter is a peak-hold too: up at once, down only after 20 lower samples.
 * Window: from one frame (70 ms) before the first burst (the same transmission's preambles) to 30 ms after the last.
 * Bursts are consumed here, so the next message's window cannot reach back into this one. No read in the window (the
 * RX poll was not running) -> the arrival latch it was given. Returns the message's RSSI (raw 0x1B, high byte in the
 * high byte, as g_radio_rssi). */
static uint16_t rssi_trace_freeze(uint16_t latched)
{
    uint32_t now = k_ticks, first = now, last = 0;
    uint8_t i, k, peak = 0;
    g_rtb_msg_n = 0; g_rtr_msg_n = 0;
    for (i = 0; i < RSSI_TB_N; i++) {                                  /* oldest first */
        uint8_t j = (uint8_t)((g_rtb_w + i) % RSSI_TB_N);
        uint32_t t = g_rtb[j];
        if (t && now - t <= 1500u) { g_rtb_msg[g_rtb_msg_n++] = t; if (t < first) first = t; if (t > last) last = t; }
        g_rtb[j] = 0;                                                  /* consumed: one message per burst */
    }
    for (i = 0; i < RSSI_TR_N; i++) {
        k = (uint8_t)((g_rtr_w + i) % RSSI_TR_N);
        if (g_rtr[k].tk && g_rtr[k].tk + 70u >= first && g_rtr[k].tk <= now) {
            g_rtr_msg[g_rtr_msg_n++] = g_rtr[k];
            if (g_rtb_msg_n && g_rtr[k].tk <= last + 30u && g_rtr[k].raw > peak) peak = g_rtr[k].raw;
        }
    }
    g_rtr_msg_latched = peak ? peak : (uint8_t)(latched >> 8);
    return peak ? (uint16_t)((uint16_t)peak << 8) : latched;
}
/* The delivered control message's burst arrivals (k_ticks), frozen above at ctlm_deliver: time sync splits its round
 * trip into on-air span vs delivery latency without a second burst recorder. 0 = none recorded. */
static int ctl_msg_bursts(uint32_t *first, uint32_t *last, uint8_t *n)
{
    if (!g_rtb_msg_n) return 0;
    *first = g_rtb_msg[0]; *last = g_rtb_msg[g_rtb_msg_n - 1u]; *n = g_rtb_msg_n;
    return 1;
}
/* `ctl rssi`: print the frozen window (see above) */
static void rssi_trace_print(void)
{
    uint8_t i; uint32_t t0 = g_rtb_msg_n ? g_rtb_msg[0] : 0u;
    puts_("ctl rssi: last message scored at raw="); putdec(g_rtr_msg_latched);   /* the in-slot peak */
    puts_(" (rel "); { int r = (int)g_rtr_msg_latched - (int)rf_rssi_anchor(g_cur_khz); putc_(r < 0 ? '-' : '+');
                       putdec((uint32_t)(r < 0 ? -r : r)); } puts_(" dB)  bursts="); putdec(g_rtb_msg_n);
    puts_(" reads="); putdec(g_rtr_msg_n); puts_("\n  bursts at ms:");
    for (i = 0; i < g_rtb_msg_n; i++) { putc_(' '); putdec(g_rtb_msg[i] - t0); }
    puts_("\n  reads (ms:raw/src):");
    for (i = 0; i < g_rtr_msg_n; i++) {
        int32_t d = (int32_t)(g_rtr_msg[i].tk - t0);
        putc_(' '); if (d < 0) { putc_('-'); d = -d; } putdec((uint32_t)d); putc_(':');
        putdec(g_rtr_msg[i].raw); putc_('/'); putdec(g_rtr_msg[i].src);
    }
    puts_("\n");
}

static uint16_t g_radio_sq_peak   = 0;   /* max SQ_STATUS (0x1c) — did the squelch ever open? */
static uint16_t g_radio_pll_rx    = 0;   /* AT1846S 0x0d (PLL lock): RX poll telemetry, published */
static uint32_t g_radio_pll_unlk  = 0;   /* RX polls that saw the PLL unlocked (0x0d bit15 clear): the
                                          * demod-quality probe; an over that delivers garbage shows pllunlk>0 if
                                          * the cause is a transient RX PLL/VCO unlock */
static uint32_t g_boot_arm_okn   = 0;   /* fields the baseband acknowledged on the last boot arm */
/* cross-tick state of dmr_rx_tick() — these were loop locals of rx_run before the extraction */
static uint8_t  g_rxt_afc_done = 0;
static uint32_t g_rxt_pi_bursts = 0, g_rxt_pi_seeds = 0;
/* The RX context at the PI-seed instant. v3's PI anchor arms only when sf_total == 0 && !v3_locked (voice_session.c
 * aesfh_voice_rx_pi_anchor), so a context carried over from the previous call fails that test silently. Latched at
 * the last seed; g_rx_crypto_arms counts dmr_rx_crypto_arm() (every per-arm/per-call reset). */
static uint32_t g_pi_seed_sf = 0xFFFFFFFFu, g_rx_crypto_arms = 0;
static uint8_t  g_ctl_dlv_armed = 0;   /* timeline: record the first delivery after each crypto arm */
static uint8_t  g_pi_seed_lk = 0xFF, g_pi_seed_pend = 0xFF;

static uint32_t g_rx_talker_named, g_rx_talker_changes;   /* dmr_rx_talker (below): since boot */
/* One PI/MI reporter, readable from `dmr2 stat` as well as from the listen loop (one function, both sites: a
 * boot-armed radio runs only the background service). By ear, a wrong key and no decrypt attempted are the same
 * noise; only these counters separate them. How to read it (the counters are since boot, like everything in
 * `dmr2 stat`: take one before the over and one after, and compare the deltas, R-M1):
 *   pi-bursts 0                  the LC never reached the parse: not a crypto fault at all
 *   pi-seen 0, pi-bursts > 0     bursts arrived but no valid AES PI decoded
 *   key-slot tx/rx-local/rx-adopted  the time-rotating key: the slot the last TX over keyed in, this clock's slot at
 *                                the RX arm, and the sender's slot adopted from the PI key-ID (slot-adopts counts
 *                                them). rx-adopted must equal the transmitter's tx slot.
 *   pi-seeds 0, pi-seen > 0      the PI decoded but never re-seeded the session => the keystream is still the
 *                                pre-PI bootstrap => ciphertext-shaped noise
 *   pi-seeds > 0                 the session was re-seeded from the on-air MI; if audio is still noise the fault
 *                                is downstream of the nonce (seed, slot, or crypt)
 * pi-mi is the received MI itself: compare it against the transmitter's to prove they agree. */
static void dmr_pi_report(void)
{
    puts_("  pi-bursts="); putdec(g_lcpi.bursts);
    puts_(" pi-short=");   putdec(g_lcpi.shorts);
    puts_(" pi-seen=");    putdec(g_lcpi.seen);
    puts_(" pi-alg=");     putdec(g_lcpi.alg);
    puts_(" pi-keyid=");   putdec(g_lcpi.keyid);
    puts_(" pi-seeds=");   putdec(g_rxt_pi_seeds);
    puts_(" pi-mi=");
    for(int i = 0; i < 4; i++) puthex(g_lcpi.mi[i], 2);
    putc_('\n');
    /* at the last PI seed: sf_total must be 0 and locked 0 for the v3 anchor to arm (armed=1) */
    puts_("  pi-seed-ctx: sf_total="); putdec(g_pi_seed_sf); puts_(" v3_locked="); putdec(g_pi_seed_lk);
    puts_(" anchor-armed="); putdec(g_pi_seed_pend);
    /* the time-rotating key */
    puts_("\n  key-slot: tx="); putdec((uint32_t)g_voice_key_slot);
    puts_(" rx-local="); putdec((uint32_t)g_rx_local_slot);
    puts_(" rx-adopted="); putdec((uint32_t)g_rx_tx_slot);
    puts_(" slot-adopts="); putdec(g_rx_slot_adopts);
    puts_(" pi-newover="); putdec(g_rx_pi_newover);   /* a PI of another over re-armed a locked session (site 6) */
    puts_(" now="); putdec(voice_key_slot(rtc_read()));
    puts_(" crypto-arms="); putdec(g_rx_crypto_arms);
    puts_(" v3="); putdec((uint32_t)g_vrx.v3_slot);   /* the slot the decrypt is keying with now */
    puts_(" pi-this-arm="); putdec(g_rx_pi_this_arm);
    puts_(" kdfix="); putdec(g_rx_kdslot_fix); puts_(" kdamb="); putdec(g_rx_kdslot_amb); puts_(" kdpar="); putdec(g_rx_kdslot_par); putc_('\n');
    /* The decrypt gate itself (`if(g_arm_ctx.enc) dmr_ambe_crypt49(...) else memcpy(...)`): when this reads PLAIN
     * the receiver rings the AMBE verbatim, i.e. plays ciphertext and never attempts a decrypt; by ear
     * indistinguishable from a wrong key. */
    puts_("  rx-crypt="); puts_(g_arm_ctx.enc ? "AES (decrypting)" : "PLAIN (NO decrypt attempted)");
    puts_(" enc-cfg="); puts_(g_enc_on ? "on" : "off");
    putc_('\n');
    puts_("  talker-at-lock: arms="); putdec(g_tal.arms); puts_(" locks="); putdec(g_tal.locks);
    puts_(" known="); putdec(g_tal.known); puts_(" unknown="); putdec(g_tal.unknown);
    puts_(" late="); putdec(g_tal.late); puts_(" late-sum-ms="); putdec(g_tal.late_sum_ms);
    puts_(" late-max-ms="); putdec(g_tal.late_max_ms); puts_(" never="); putdec(g_tal.never);
    puts_(" first-by hdr="); putdec(g_tal.hdr); puts_(" emb="); putdec(g_tal.emb); puts_(" term="); putdec(g_tal.term);
    putc_('\n');
    /* the voice key's sender: this radio's (its LC's SRC) and the receiver's talker; counts since boot */
    puts_("  voice-key: tx-sender="); putdec(g_vtx.sender);
    puts_(" rx-talker="); putdec(g_vrx.sender);
    puts_(" talkers-named="); putdec(g_rx_talker_named); puts_(" talker-changes="); putdec(g_rx_talker_changes);
    putc_('\n');
}

/* The decrypt report: one reporter, reachable from both RX paths (R-U1). A boot-armed / front-panel radio is driven
 * by radio_rx_service(), not by a console listen, so a report printed only in the console epilogues leaves the
 * configuration an operator actually uses with no way to read whether the decrypt worked; check_ui_console_parity.py
 * guards the split. The counters it prints are per arm on the service path, not per call: a console listen
 * (dmr_listen) zeroes them in its prologue, the service has no listen boundary of its own, so a reader on the
 * service path must take deltas of two calls (as bench/recipes/uirx.py does). */
static void dmr_rx_decrypt_report(void)
{
    if(g_arm_ctx.enc){
        /* v3 report. The prefix keeps its shape (e2evoice/txtransport parse it): synced = the v3 lock,
         * resyncs/desyncs = v3's 2-of-2 re-adopts / sustained-disagreement drops. */
        puts_("  decrypt: matched="); putdec(g_vrx.matched);
        puts_(" muted=");   putdec(g_vrx.sf_muted);
        puts_(" of ");      putdec(g_vrx.sf_total);
        puts_(" synced=");  putdec(g_vrx.v3_locked);
        puts_(" resyncs="); putdec(g_vrx.v3_resyncs);
        puts_(" desyncs="); putdec(g_vrx.v3_desyncs);
        puts_(" reacq=");   putdec(g_vrx.v3_reacq);        /* parallel re-locks (new over / drift) */
        puts_(" freewheel="); putdec(g_vrx.v3_freewheels); /* boundaries carried through an undecodable window */
        puts_(" locks=");   putdec(g_vrx.v3_locks);        /* blind 2-of-2 cold locks */
        /* the head: the PI anchor and the held head */
        putc_('\n'); puts_("    acquire: pi_anchors="); putdec(g_vrx.pi_anchors);
        puts_(" pi_gaveup=");  putdec(g_vrx.v3_pi_gaveup);
        puts_(" pi_phase=");   putdec(g_vrx.v3_pi_phase);
        puts_(" held_rec=");   putdec(g_vrx.held_recovered);
        puts_(" held_drop=");  putdec(g_vrx.held_dropped);
        puts_(" oq_overflow="); putdec(g_vrx.oq_overflow);
        puts_(" first_sync="); putdec(g_vrx.dbg_first_sync==0xFFFFu?9999u:(uint32_t)g_vrx.dbg_first_sync);
        puts_(" last_desync="); putdec(g_vrx.dbg_last_desync==0xFFFFu?9999u:(uint32_t)g_vrx.dbg_last_desync);
        puts_(" sf_tot="); putdec(g_vrx.sf_total);   /* loss decomposition: head=first_sync, tail=sf_tot-last_desync */
        /* the talker this arm keys for (0 = not named yet: nothing decrypts) and what waited for it */
        putc_('\n'); puts_("    talker: id="); putdec(g_vrx.sender);
        puts_(" waited_rel="); putdec(g_vrx.talker_held);
        puts_(" waited_lost="); putdec(g_vrx.talker_lost);
        puts_(" changes="); putdec(g_vrx.talker_changes);
        puts_(" voided="); putdec(g_vrx.talker_voided);
        /* the nibble guard, this arm: trips, sub-frames it flagged / muted, the longest disagreeing run, tripped now */
        putc_('\n'); puts_("    nibguard: "); puts_(bfh_flag_of(g_rx_nibguard, g_rx_nibguard_ovr) ? "on" : "off");
        puts_(" trips="); putdec(g_vrx.v3_nib_trips); puts_(" flagged="); putdec(g_vrx.v3_nib_flagged);
        puts_(" muted="); putdec(g_vrx.v3_nib_muted); puts_(" nib_miss="); putdec(g_vrx.v3_nib_miss);
        puts_(" run_max="); putdec(g_vrx.v3_nib_run_max);
        puts_(" aside="); putdec(g_vrx.v3_nib_untrusted);   /* adaptive guard: on untrusted positions */
        puts_(" tripped="); putdec(g_vrx.v3_nib_mute);
        puts_(" since-boot trips="); putdec(g_nib_trips_tot + g_vrx.v3_nib_trips);   /* for a run's deltas (R-M1) */
        puts_(" muted="); putdec(g_nib_muted_tot + g_vrx.v3_nib_muted);
        putc_('\n');
    }
        if(g_dmr_patchk || g_pk_sf){   /* L3/L4 transport-probe results (hw txpat 4 on the TX) */
            puts_("  transport: sf="); putdec(g_pk_sf);
            puts_(" exact=");    putdec(g_pk_exact);
            puts_(" drop=");     putdec(g_pk_drop);
            puts_(" dup=");      putdec(g_pk_dup);
            puts_(" reorder=");  putdec(g_pk_reorder);
            puts_(" foreign=");  putdec(g_pk_foreign);
            puts_(" byteerr=");  putdec(g_pk_byteerr); putc_('\n');
            /* raw: the first delivered sub-frames (got=) vs the pattern predicted from the seq in byte 8's low nibble
             * (exp=). If the seq is monotonic and bytes 0,1,2 match exp, the transport carries our bytes and the
             * framing is aligned; if got looks unrelated, the baseband re-frames / re-encodes the delivery. */
            for(unsigned di=0; di<g_pk_dumpn; di++){
                uint8_t sq=(uint8_t)(g_pk_dump[di][8]&0x0fu); int slot=(int)(sq%3u)*9;
                puts_("    got["); putdec(di); puts_("] ");
                for(int k=0;k<9;k++){ puthex(g_pk_dump[di][k],2); putc_(' '); }
                puts_(" exp(seq="); puthex(sq,2); puts_(") ");   /* seq in byte 8-lo; bytes 0,1,2 validate */
                for(int k=0;k<9;k++){ puthex((k==8)?(uint8_t)((g_txpat3[slot+8]&0xf0u)|sq):g_txpat3[slot+k],2); putc_(' '); }
                putc_('\n');
            }
            if(g_pk_kp_sf){   /* L6: decrypt-correctness vs the TX known fixture (hw txpat 5) */
                puts_("  decrypt-correct: kp_ok="); putdec(g_pk_kp_ok);
                puts_(" of ");  putdec(g_pk_kp_sf);
                puts_(" sub-frames (bytes0-4 exact)   survivor-bytes="); putdec(g_pk_kp_bytes);
                puts_(" of ");  putdec(g_pk_kp_sf*5u); putc_('\n');
                /* Per-byte-position recovery: bytes 0, 1, 2 survive the baseband's AMBE re-encode, byte 3 does not
                 * and byte 4 is transformed. So a high byte 0-2 rate with a low byte 3-4 rate means the decrypt is
                 * correct on the preserved channel; kp_ok (all 5) is capped by the baseband, not by decrypt/lock.
                 * Denominator = kp_sf per position. */
                puts_("    kp-per-byte(0,1,2,3,4)=");
                for(int _j=0;_j<5;_j++){ if(_j) putc_(','); putdec(g_pk_kp_pos[_j]); }
                puts_(" of "); putdec(g_pk_kp_sf); putc_('\n');
                /* Raw-byte diff: index-right frames (b0-2 already match the fixture). want b0-4 = the constant;
                 * err34 = got^want for bytes 3,4. The same err34 every row = a fixed transform; scattered = random
                 * channel bit errors; a single set bit = a demod bit-flip. */
                if(g_pk_kp_dumpn){
                    puts_("    kp-raw want=");
                    for(int _k=0;_k<5;_k++){ puthex(g_txpat3[_k],2); putc_(' '); }
                    putc_('\n');
                    for(unsigned _di=0; _di<g_pk_kp_dumpn; _di++){
                        puts_("      got ");
                        for(int _k=0;_k<5;_k++){ puthex(g_pk_kp_dump[_di][_k],2); putc_(' '); }
                        puts_(" err34=");
                        puthex((uint8_t)(g_pk_kp_dump[_di][3]^g_txpat3[3]),2); putc_(' ');
                        puthex((uint8_t)(g_pk_kp_dump[_di][4]^g_txpat3[4]),2); putc_('\n');
                    }
                }
                /* Bit-error vs transform aggregate over all index-right frames. Per byte: bitcnt[0..7] = how often
                 * each bit erred; hist[0..8] = frames with that many bit errors. A fixed transform => hist mass at
                 * one popcount + bitcnt all-or-nothing; random errors => binomial. */
                if(g_pk_kp_ir){
                    puts_("    kp-ber ir="); putdec(g_pk_kp_ir); putc_('\n');
                    for(int _bi=0; _bi<2; _bi++){
                        puts_(_bi ? "      b4 bitcnt=" : "      b3 bitcnt=");
                        for(int _b=0;_b<8;_b++){ putdec(g_pk_kp_bit[_bi][_b]); putc_(' '); }
                        puts_(" hist=");
                        for(int _p=0;_p<9;_p++){ putdec(g_pk_kp_hist[_bi][_p]); putc_(' '); }
                        putc_('\n');
                    }
                }
            }
        }
}

static uint32_t g_rxt_poll_t0 = 0, g_rxt_polls = 0;
static uint32_t g_rxt_lcv_seen = 0;   /* g_lc77_voice watermark — voice-LC bursts consumed so far */
/* Instrumented audio gate, so "is the audio path open?" is a bench measurement, not an ear test. PA7 is the
 * audio-active enable (audio tracks PA7 exactly; PA7 low = silent even with PE3/4/5 high), so its ODR bit is the
 * instrument; PE3/PE4 are the amp. The codec P1/R0x10 read-back is not usable (the baseband's 0x6A read returns a
 * stub), which is why this reads GPIO. Logged on transition only, so a 22 s listen prints a handful of lines. */
static uint8_t g_rxt_pa7_last = 0xFF;
static uint8_t audio_gate_pa7(void){ return (uint8_t)pin_pa7_audio_get(); }   /* mon.h HAL, beside its writer */
static void audio_gate_log(const char *when){
    uint8_t pa7 = audio_gate_pa7();
    uint8_t pe3 = (uint8_t)pin_pe3_amp_get();
    uint8_t pe4 = (uint8_t)pin_pe4_amp2_get();
    puts_("  [audio-gate "); puts_(when);
    puts_(": PA7="); putc_(pa7 ? '1' : '0');
    puts_(" (audio "); puts_(pa7 ? "ENABLED" : "silent");
    puts_(") PE3="); putc_(pe3 ? '1' : '0');
    puts_(" PE4="); putc_(pe4 ? '1' : '0');
    puts_(" HPL="); puts_(g_rx_hpl_unmuted ? "unmuted" : "muted");
    puts_("]\n");
}

/* The transmitter says the over ended: a DMR over ends with a Terminator-with-LC burst. lc77_note() (sct.inc.c) calls
 * this the moment it sees an inbound terminator. It is an early edge, not a replacement for the timeout: a terminator
 * can be missed (that is why DMR has hang time at all), so a receiver that ended a call only on a burst it might not
 * hear would hang until the next call. Two inputs, one predicate below, and the flag is cleared by the next delivery,
 * so a terminator followed by more audio simply resumes. Idempotent by construction. */
static uint8_t g_radio_call_ended = 0;
static uint32_t g_rx_reopen_after_end = 0;   /* since boot: deliveries that re-opened a call its terminator ended */
static uint32_t g_rx_term_seen = 0;                  /* inbound terminators; reported by `dmr2 stat` */
static void radio_call_end_note(void){
    g_radio_call_ended = 1u; g_rx_term_seen++;
    g_bfh_kept.on = 0u;                  /* #200: a call ended on this channel: the kept one is not coming back */
    if(g_bfh_live && !g_bfhe_term_ms) g_bfhe_term_ms = k_ticks ? k_ticks : 1u;   /* the call-end timing */
#ifndef RXT_FAULT_TERM_OWES_NO_ARM     /* R-C3 */
    if(!g_tx_active) g_rx_call_termed = 1u;   /* far end ended: the next call's header / PI owes its crypto arm */
#endif
}
/* The baseband's in-call reports are carrier evidence: k_ticks of the last SLOT_FOUND (0x7f) or LC burst accepted on
 * our slot (voice header, PI, embedded LC, data) heard while receiving (our own key also reports 0x7f, so a keyed
 * radio stamps nothing). The RX service's per-call latch (radio_rx_service, g_svc_reasserted) clears 300 ms after its
 * last carrier evidence, and between a call's last NEW_EVENT (0x0c/0x10) and its first CHAN_D delivery there are only
 * these frames: 264-374 ms with no other evidence (5 of 8 calls over the hold). Without them a call whose onset the
 * re-entry cooldown had covered loses its latch there, and its first delivery fires the full per-call re-arm after
 * the cooldown (dmr_rx_state_reset + dmr_rx_crypto_arm, 40 ms after the PI header anchored the v3 clock): a fixed
 * channel re-locks blind, but a burst-FH receiver has no clock to follow the hops with and never acquires the call.
 * SLOT_FOUND / LC arrive every <= 120 ms from frame sync to the first delivery; none follows an idle false 0x0c. */
static uint32_t g_rx_sync_ms = 0;   /* k_ticks of the last one; read by radio_rx_service's carrier evidence and radio_rx_sync_within */
static void radio_rx_sync_note(void){ if(!g_tx_active) g_rx_sync_ms = k_ticks ? k_ticks : 1u; }
/* "A slot was found within `ms`", for the tone layer (tones.inc.c tone_rx_call_active): the stamp made at the
 * SLOT_FOUND / LC burst, so its age is true however long the asker was away. A sampler that advances only when a
 * tone asks reads a finished call as live for 500 ms, and drops the talk permit (blocked while muted && a call is up)
 * on the first press after a call that ended without its terminator. */
static int radio_rx_sync_within(uint32_t ms){ return g_rx_sync_ms && (uint32_t)(k_ticks - g_rx_sync_ms) < ms; }
static uint32_t radio_term_seen(void){ return g_rx_term_seen; }   /* for the census in sct.inc.c */

/* The only reader of the flag. Everything that wants the fact "the far end said the over is finished" comes through
 * here: the call-active predicate below, and the tone framework's separate busy test (tones.inc.c). Publishing a
 * function rather than the variable keeps the places that can decide this at one; check_terminator_rx.py pins that
 * count. */
static int radio_call_ended(void){ return g_radio_call_ended != 0u; }

/* A self-decoded call opens on stock's audio triggers (NEW_EVENT 0x10, a voice LC). On a relay arm the deliveries
 * carry the call, so nothing is recorded here. */
static void dmr_rx_sd_open(void){
    if(g_rx_arm_relay) return;
    if(!g_rx_sd_call){ g_rx_sd_call = 1u; g_rx_sd_opens++; }
    g_rx_sd_gen = g_sct_gen;   /* this baseband lifetime: a reset ends the call (boot_arm_service) */
    g_radio_call_ended = 0u;   /* a NEW call is live: a previous terminator no longer applies */
}

/* Radio -> GUI: is a call being received right now? The single predicate: everything that needs to know whether a
 * call is up reads this (the audio gate: squelch_poll drives PA7/PE0 from it; the roger beep's RX edge; the screen).
 * Two ways a call can end feed it, and neither has its own copy of the answer, or the speaker and the screen could
 * disagree. RADIO_RX_CALL_HOLD_MS: the call-active hold after the last evidence, 400 ms = ~6 missed 60 ms frames =
 * genuinely stopped, not a gap; it also holds the background keyers and the roger off inside a fade. One value for
 * both evidence sources below. */
#define RADIO_RX_CALL_HOLD_MS 400u
static int radio_rx_call_active(void){
    /* Analog feeds the same predicate (g_radio_dlv_ms is a CHAN_D delivery stamp, which analog FM RX never touches,
     * so without this Roger Beep -> Theirs would never fire on an analog channel). squelch_poll() (audio.inc.c) is
     * stock's own squelch, unmodified, and g_sq_state is its gate, so no second detector is built: stock acts on the
     * 3rd agreeing sample, exactly SQ_DEBOUNCE 2 with `if(++n > 2)`. analog_rx_open() (audio.inc.c) is the one answer
     * and insists on MODE_ANALOG exactly (g_sq_state is stale outside that mode); tone_rx_call_active() reads the same
     * accessor, so the speaker and the roger beep cannot disagree. No feedback loop: squelch_poll consults this
     * function only on its MODE_DMR branch, and this function reads g_sq_state only on MODE_ANALOG. */
    if(analog_rx_open()) return 1;
    if(radio_call_ended()) return 0;      /* the far end SENT a terminator: believe it immediately */
    /* a self-decode arm has no deliveries: the call is the baseband's own edges (g_rx_sd_call), plus the hold */
    if(!g_rx_arm_relay && g_mode == MODE_DMR)
        return g_rx_sd_call || (g_rx_sd_end_ms && (uint32_t)(k_ticks - g_rx_sd_end_ms) < RADIO_RX_CALL_HOLD_MS);
    if(!g_radio_dlv_ms) return 0;
    /* The fallback: a delivery inside the last RADIO_RX_CALL_HOLD_MS (the AMBE stream is 60 ms, so 400 ms is ~6
     * missed frames = genuinely stopped, not a gap). Do not end this predicate on the 0x0d edge instead: every
     * background keyer (bpw advert/grant/push, ARQ resend, baseband reload) would key inside a live call's fade gap and
     * "Theirs" would fire mid-call; the lag the recency term costs the amp gate is the lesser harm. */
    return (uint32_t)(k_ticks - g_radio_dlv_ms) < RADIO_RX_CALL_HOLD_MS;
}

/* The one 0x1B publish: every RSSI read lands here, and the meter steps here, at the read's own rate (~10 ms in a
 * call, as stock), not the UI's 30 ms, which aliases with the TDMA slot. src as rssi_trace_read (1 RX loop, 2
 * service). */
static void radio_rssi_publish(uint16_t raw, uint8_t src)
{
    g_radio_rssi = raw;
    rssi_trace_read(raw, src);
    uint8_t hold = g_ui_smeter_hold[g_smeter_mode < UI_SMETER_N ? g_smeter_mode : UI_SMETER_STOCK];
    int16_t rel = rssi_raw_rel(raw);
    g_radio_sig_bars = ui_smeter_step(&g_radio_sm, rel, radio_rx_call_active(), hold);
    g_radio_rel_held = ui_relhold_step(&g_radio_rh, rel, hold);
}

/* Reset the tick's cross-tick state: a fresh listen. Called by the background service the first time it takes over
 * after an arm (sites 1 and 2). */
static void dmr_rx_state_reset(void){
    g_radio_call_ended = 0u;   /* a new listen never starts already-ended */
    /* The RX call FSM (g_dmr_rxtrans) gates every transition in dmr_rx_tick, so it is reset here, in the one place
     * every caller shares; a private reset in one path would leave the other inheriting whatever the last caller left
     * (R-U1). State only, no bus I/O: both callers (sites 1 and 2) hold g_bus, but returning the chip to HUNT is the
     * tick's job (the state-2 teardown in dmr_rx_tick, under the bus, reached on the very next tick after this). */
    g_dmr_rxtrans = 0;
    cdstash_reset();   /* empty the delivery FIFO (sct.inc.c) so a fresh listen / re-arm
                        * never serves a prior over's parked deliveries. State only, no bus I/O. */
    dmr_rx_ring_init();   /* drain the re-inject decouple ring, the other cross-over state (count-based, so it
                           * also self-drains to 0 at call end); shared by every arm path */
    /* Force the next fh_hop_tick to hop immediately. g_fh_last_ctr (init 0xFFFFFFFF) suppresses a re-hop until the
     * RTC dwell counter changes; without resetting it, a console -> background handback or a fresh listen would sit
     * on a stale channel for up to a full dwell (<= 8 s) before re-joining the net. */
    g_fh_last_ctr = 0xFFFFFFFFu;
    g_rxt_afc_done = 0;
    g_rxt_pi_bursts = g_rxt_pi_seeds = 0;
    g_rxt_poll_t0 = DWT_CYCCNT;
    g_rxt_polls = 0;
    /* The inbound type census is per listen like every other counter here: a since-boot total under a per-run
     * heading is a units mistake. */
    for(unsigned i=0;i<6;i++) g_ftype_hist[i] = 0;
    for(unsigned i=0;i<4;i++) g_cd_p0_hist[i] = 0;   /* per-listen, like every counter here */
    for(unsigned i=0;i<3;i++) g_sctcmd_hist[i] = 0;
    g_sctcmd_n = 0;
    g_ctloth_n = 0;
    /* g_ctl_other resets with its own fid census, or a since-boot total prints beside a per-listen breakdown. */
    g_ctl_other = 0;
    dmr_rxt_ev_rebase();
    g_rxt_lcv_seen = g_lc77_voice;
    g_rxt_pa7_last = 0xFF;   /* force one audio-gate line at the start of the listen */
    /* The shadow reads the engine, it does not assume: the service's per-over arm runs dmr_rx_armtail(), whose F_HPL
     * step unmutes, and then calls this. A shadow forced to muted would make the call-end dmr_rx_hpl_set(0) match it
     * and never send, leaving the speaker open after the over. F_HPL b6 = mute; the engine's target is the one
     * truth. */
    g_rx_hpl_unmuted = (hw_target_now(F_HPL) & 0x40u) ? 0u : 1u;
    /* The SLOT_FOUND baseline is per listen like the FSM it gates: without it a service re-arm compares against the
     * previous over's base, so stage 2's `g_ctl_7f > g_rx_slot_base` is already true and PM=02 fires before this over
     * has found a slot. */
    g_rx_slot_base = g_ctl_7f;
}

/* The RX crypto arm: one implementation, called by every path that arms a receiver (R-U1). The background service
 * (radio_rx_service) drives dmr_rx_tick() directly, so a crypto start reachable only from the console listen would
 * leave a boot-armed / front-panel radio decrypting against a g_vrx never started (seed NULL, local_slot 0): AES
 * could never work from the button. One function, called by both, cannot drift.
 * Per arm, not per call, by design: build_session() re-derives whenever the MI reports a new (nonce, slot) ("A
 * receiver is armed once and hears many key-downs", voice_session.c). `dmr2 rx` arms once per listen and a listen
 * spans many calls, so the service arming once per takeover is the same contract.
 * Note: g_hseed is borrowed by pointer, which is safe only because it is a 32-byte array (rtc_hop.inc.c) written in
 * place by pairing (radio_cfg.inc.c) and `hop seed`, so a re-pair after the arm is picked up by the next
 * build_session() derive and the pointer never dangles. If g_hseed ever becomes a reassigned pointer this breaks
 * silently.
 * The slot is voice_key_slot(rtc_read()), the FH dwell epoch with FH on or off; the sender's slot is adopted from
 * the PI key-ID. */
#define DMR_RX_BOOTSTRAP_NONCE 0xA1B2C3D4u   /* the RX bootstrap value every RX-arming engine_ctx carries. TX
                                              * never sends it (a fresh nonce per key-down), so it is guaranteed
                                              * wrong until the on-air MI re-seeds; non-zero so a pre-PI decode
                                              * looks like any other wrong key, not a cleared one. */

/* The one receive context. Every arm that leaves the radio listening builds its context here, so the receiver
 * decrypts exactly when the radio is configured to (g_enc_on), never because of what it last transmitted. An arm
 * with the control over's own data context (enc = 0) makes the decrypt gate (`if(!g_arm_ctx.enc)` in the delivery
 * path) play encrypted voice verbatim, ciphertext through the vocoder heard as a tone, on every call whose per-call
 * onset re-arm is skipped (inside RADIO_RX_REENTER_COOLDOWN_MS, or while the call latch bridges); with time sync and
 * the Auto Power probe keying data overs, that state becomes permanent. `dmr2 stat` shows it: rx-crypt=PLAIN (NO
 * decrypt attempted) with enc-cfg=on. */
static engine_ctx dmr_rx_ctx(uint32_t khz)
{
    engine_ctx c = { .cc = (uint8_t)(g_dmr_cc & 0x0f), .khz = khz, .enc = (uint8_t)(g_enc_on ? 1u : 0u),
                     .nonce = DMR_RX_BOOTSTRAP_NONCE, .hold_ms = 0u };
    return c;
}
/* radio_mode_entry(MODE_DMR) (engine.inc.c): the full DMR channel entry, in the one receive context. */
/* The one DMR status line: the boot arm's success and the channel entry (menu Mode, `hw mode dmr`) both say it, so a
 * radio switched back from FM stops announcing "FM READY" (analog_rx_entry is the FM side's one writer). */
static void dmr_status_post(void){ ui_notify(UI_INFO, g_enc_on ? "DMR AES ARMED" : "DMR ARMED"); }
static void dmr_mode_enter(void){ engine_ctx c = dmr_rx_ctx(g_cur_khz); dmr_drv_enter(&c); dmr_status_post(); }
/* Which site armed the crypto, for the call timeline (A1, A2, ...): 1 = the service's not-armed / first-pass path
 * (g_radio_rx_ready), 2 = the per-call re-arm, 3 = a torn call's owed arm at the carrier onset, 4/5 = the owed arm
 * paid on the new call's own header / PI. The caller sets this just before the call. */
static uint8_t g_crypto_arm_site = 0;
static uint8_t g_rx_call_torn;   /* a 0x0d teardown since the last arm: the next carrier session is a new call */
/* A terminator since the last crypto arm: the far end said the over is finished, so the next voice header / PI starts
 * a new call, and its crypto arm is owed even when no 0x0d teardown comes between the overs. Without it the second
 * over of a quick re-key runs on the first over's session: its PI anchor is refused (aesfh_voice_rx_pi_anchor: fresh
 * sessions only), and a burst-FH receiver follows the first over's hop schedule (bfh_khz(g_vrx.v3_iv, ...)) and
 * leaves the call. Stock: a Terminator LC ends the call latch and zeroes the voice slot's event flags; the next voice
 * header starts a new latch. The per-call crypto session is that latch's counterpart (R-P5: this CTR needs a per-call
 * anchor, stock's OFB re-keys from the MI each superframe). Paid only by the next call's own header / PI
 * (radio_rx_owed_arm_lc, site 5), never by the RX service's carrier onset (site 3): between the terminator and the
 * 0x0d the old call's last frames are still being decrypted and re-injected, and an arm there would cut the end of
 * every over. Cleared with the torn debt by every crypto arm. Checked by check_terminator_rx. */
static uint8_t g_rx_call_termed;
static uint8_t g_svc_torn_onset; /* a carrier event after that teardown, in ring order: the owed crypto arm is due */
static uint32_t g_svc_session_ms; /* k_ticks this carrier session was latched: the latch bridge's anchor */
/* The sender's key slot survives a re-arm. The slot a PI names is the sender's key-down epoch, and the PI comes once
 * per over; this arm (below) resets g_vrx to this clock's slot, so a mid-call re-arm after a 30 s boundary would key
 * the rest of the over with the wrong key (hopping makes re-arms frequent). v3 locks without the key and its IV
 * counts superframes since key-down, so once locked the key-down slot is recoverable (v3slot.h). A PI adopted since
 * this arm stays authoritative; without one, follow the IV. */
#include "v3slot.h"
/* The one "which slot did the sender key in": the follower below and the voice session's lock-time hook
 * (g_vrx.slot_at_lock, set at every arm) call it, so the held head and the locking delivery are decrypted under the
 * sender's slot too (they are decrypted inside aesfh_voice_rx_feed, before the follower runs; crypto-core
 * test_v3_pianchor blind-slot). Returns 1 and the slot when the in-flight IV says the key is not the current one;
 * 0 = keep (a PI named it, no clock, the estimate straddles a boundary). */
static int dmr_rx_v3_slot_want(void *ctx, uint32_t iv, uint64_t *slot)
{
    (void)ctx;
    if(g_rx_pi_this_arm) return 0;
    uint32_t s; uint16_t m;
    if(!rtc_fine(&s, &m)) return 0;                 /* no sub-second clock: the arm's own slot stands */
    int amb = 0;
    uint32_t want = v3slot_resolve(s, m, iv, voice_key_slot, &amb);
    if((uint64_t)want == g_vrx.v3_slot) return 0;
    /* the estimate straddles a slot boundary: the midpoint is a coin toss and would re-key back and forth as the
     * per-delivery estimate jitters (±170 ms inside a superframe) — leave the arm's slot, and count it */
    if(amb == 1){ g_rx_kdslot_amb++; return 0; }
    if(amb == 2) g_rx_kdslot_par++;                  /* straddled, resolved by the IV's slot bit */
    g_rx_kdslot_fix++;
    *slot = want;
    return 1;
}
static void dmr_rx_v3_slot_follow(void)
{
    uint64_t sl;
    if(!g_vrx.v3_locked) return;
    if(dmr_rx_v3_slot_want(0, g_vrx.v3_iv, &sl))
        aesfh_voice_rx_set_tx_slot(&g_vrx, sl);     /* re-keys on the next sub-frame (v3_have_key cleared) */
}
/* THE TALKER: an LC burst named the call's talker (call_rx_lc, from lc77_note: inside a frame read, so by the thread
 * holding g_bus, as the delivery feed). The receive key is derived for it (voice_session.h); the first one of an arm
 * releases what waited for it, another one is a new call's key. Our own key's bursts are not a received call. Counted
 * since boot (deltas, R-M1): talkers named, and changes of talker inside an arm. */
static void dmr_rx_talker(uint32_t src)
{
    if(g_tx_active) return;
    const uint32_t was = g_vrx.sender;
    const int r = aesfh_voice_rx_set_sender(&g_vrx, src);
    if(r == 1) g_rx_talker_changes++;
    else if(r == 0 && !was) g_rx_talker_named++;
}
static void dmr_rx_crypto_arm(void)
{
    g_rx_crypto_arms++;          /* counted: every RX crypto reset */
    tal_arm();                   /* talker-at-lock: a new arm has not named its talker yet */
    g_rx_call_torn = 0u;         /* the owed per-call crypto arm is paid */
#ifndef RXT_FAULT_TERM_DEBT_KEPT     /* R-C3 */
    g_rx_call_termed = 0u;       /* ...whichever debt it was (a teardown's or a terminator's) */
#endif
    ctl_add('A', g_crypto_arm_site); g_crypto_arm_site = 0; g_ctl_dlv_armed = 1;   /* timeline; site tag */
    /* No voice_keyup() here: RX touches no TX state. Re-starting the shared TX state g_vtx from this edge (the
     * service reaches it outside g_bus right after every over) could re-key a key that took the bus in between,
     * mid-over, to the IV_0 = 0 placeholder: a two-time pad the receiver decodes normally. check_nonce_freshness's
     * ratchet refuses the caller. */
    /* PI/MI re-seed: reset the decoded-PI state for this arm. lc77_note -> aesfh_lc_pi_feed (lc_pi.h) decodes the PI
     * (alg/keyid/MI) off every FLCO-0 LC burst; a key id left over from a previous call would gate this one. */
    aesfh_lc_pi_reset(&g_lcpi);
    /* ...and its watermark with it: the seed runs when g_lcpi.bursts moves past g_rxt_pi_bursts, which only
     * dmr_rx_state_reset clears otherwise; site 3 (the torn-call payment) arms without it, and the next call's first
     * PI (bursts 1 == the old watermark 1) would never be seeded, so the call would lock blind. */
#ifndef RXT_FAULT_PI_WATERMARK_KEPT     /* R-C3 */
    g_rxt_pi_bursts = 0;
#endif
    g_rx_pi_this_arm = 0;        /* a fresh arm has no PI yet: the IV-derived slot applies until one arrives */
    /* Fresh self-sync RX context. local_slot = this radio's own key slot; the superframe phase is recovered from the
     * on-air MI (or anchored at the PI), so the slot is only a hint. */
    g_rx_local_slot = voice_key_slot(rtc_read());   /* this clock's slot: the key until a PI names the sender's */
    g_nib_trips_tot += g_vrx.v3_nib_trips; g_nib_muted_tot += g_vrx.v3_nib_muted;   /* the arm's guard work */
    aesfh_voice_rx_start(&g_vrx, ckey(), g_rx_local_slot);   /* the channel's key */
    g_vrx.slot_at_lock = dmr_rx_v3_slot_want;   /* the sender's slot at the lock, before the held head is decrypted */
    g_vrx.iv_expect = bfh_rx_kept_expect;       /* a faded call's kept clock: lock on one window of it (#189) */
    g_bfh_have_prev = 0;                  /* a conceal never repeats another call's frame */
    g_vrx.hold_head = 1;   /* hold the PI-search head and decrypt it at the lock (~0.25 s of over latency for the
                            * head's ~12 sub-frames of voice), and a PI-lost head through the blind acquire, capped
                            * at AESFH_V3_HOLD_MAX = 18 sub-frames (~0.36 s) */
    /* Gap-skip re-lock stays off (acq_gapskip, zeroed by rx_start, has no setter). It engages but does not improve
     * recovery: gap_best false-locks mid-call (a stale count base plus an LCS over recent nibbles admits wrong-phase
     * matches within [base-1, base+4]), and a wrong lock emits garbage and re-desyncs. The slip it targets is
     * deterministically ±3 sub-frames (a dropped / duplicated 3-sub-frame record), so a replacement would be a bounded
     * ±3/±6 phase-shift probe validated by the Golay + nonce, not a fuzzy LCS. */
    lc77_census_reset();          /* the LC-burst census is per-arm too */
    /* ...and the voice-LC watermark with it: dmr_rx_state_reset baselines g_rxt_lcv_seen against the census before the
     * reset above zeroes g_lc77_voice, so a stale 4 would unmute HPL at once (0 != 4, no voice LC heard) and a stale 1
     * would swallow the call's first voice LC (1 == 1). The unmute keys on an LC of this arm. */
#ifndef RXT_FAULT_LCV_WATERMARK_KEPT    /* R-C3 */
    g_rxt_lcv_seen = g_lc77_voice;
#endif
}
/* The owed crypto arm, paid on the new call's own voice header / PI (lc77_note, before the burst is read). Site 4 on
 * the timeline (a 0x0d teardown's debt), site 5 (a terminator's debt, g_rx_call_termed); 'a'+site = refused. Not
 * while keyed (our own key's bursts are not a received call). See the note in lc77_note.
 * Under g_bus without taking it: lc77_note runs inside a frame read, and every frame read is made by the thread
 * holding g_bus (hpi_owner_check counts any other: `bus-unowned`, 0 on every run); g_bus is not recursive, so locking
 * here would deadlock. The owner test below states that and refuses otherwise (check_rx_ctx accepts exactly this
 * guard). */
static void radio_rx_owed_arm_lc(void){
#ifndef RXT_FAULT_OWED_ARM_UNGUARDED     /* R-C3 */
    if(!(g_rx_call_torn || g_rx_call_termed) || g_tx_active) return;
#endif
    const uint8_t site = g_rx_call_torn ? 4u : 5u;   /* 4 = a 0x0d teardown's debt, 5 = the far end's terminator's */
    if(k_started && g_bus.owner != k_current) ctl_add('a', site);   /* a refused payment is on the call timeline */
    if(k_started && g_bus.owner != k_current) return;   /* the caller's bus, or nothing */
    g_crypto_arm_site = site; dmr_rx_crypto_arm();
}


/* Stock's audio-output gate, ported: one function with an `on` parameter, as stock has it, writing codec P1/R0x10
 * (unmute / mute). Shadowed, because stock's gate is: it keeps the current state and returns without touching the
 * wire when nothing changed, so a voice LC in every superframe does not re-send the relay, and neither does a tick
 * that re-decides "still idle".
 * The mute half is needed: on a boot-armed radio (background RX service driving, the ear-test configuration)
 * dmr_drv_rx_leave() is never called (only console commands call it), so with an unmute alone the call ends, nothing
 * re-mutes, and the headphone driver stays live at idle: a sidetone. Stock mutes in the call-end arm on NEW_EVENT
 * 0x0d (carrier lost), which requires SQ detection (on), and the caller mutes on 0x0d. Do not mute on delivery
 * recency instead (radio_rx_call_active): at the start of a call no delivery has happened yet, so it mutes
 * microseconds after every unmute (the wire shows 01101800 01104000 01101800 01104000). Not on 0x08 either: stock's
 * 0x08/0x11 arm does not touch the audio gate.
 * Ack-gated, and the shadow follows the accepted write, not the sent one: a rejected write latched as done would make
 * the failure permanent for the call (a silent radio with this very function printing that it unmuted). */
/* The RX audio gate's openings by trigger, since boot (`dmr2 clearrx` HPL line): an onset that no longer runs the arm
 * tail no longer unmutes at carrier, so every call must open on stock's own triggers, 0x10 or the voice LC. A bench
 * over with no new opening (deltas, R-M1) is a call that played nothing. */
static uint32_t g_rx_hpl_by_ev10, g_rx_hpl_by_lc, g_rx_hpl_mutes, g_rx_hpl_naks;
static void dmr_rx_hpl_set(int on, const char *why){
    if(g_rx_hpl_unmuted == (on ? 1u : 0u)) return;   /* stock's shadow: no wire traffic if unchanged */
    /* The level is the engine's, not this function's: P1/R0x10 on the AIC3204 is the HP driver (bit6 = mute,
     * bits[5:0] = gain in dB), and a literal unmute value here (0x18: 24 dB, the gain a captured radio's pot happened
     * to be at, R-S2) would rewrite the output gain on every over and throw away the volume knob. hw_out_refresh()
     * computes `g_muted ? 0x40 : (g_out_gain & 0x3F)`, the operator's volume through stock's pot curve, and
     * hw_mute()/hw_unmute() are its entry points; this function owns only the mute state. check_hpl_shadow.py fails a
     * literal reappearing here as a new undeclared writer.
     * The retry property stays: the write is believed only on a clean ACK, so a rejected unmute is retried on the next
     * tick rather than latched as done (a radio silent with every counter healthy). hw_converge() discards
     * hw_field_apply()'s return, so the verdict comes from g_hw_ack_naks: unchanged = the field landed. */
    uint32_t naks0 = g_hw_ack_naks;   /* uint32_t: g_hw_ack_naks is uint32 (a uint16_t would mis-compare after
                                      * 65536 NAKs) */
    if(on) hw_unmute(); else hw_mute();
    puts_(on ? "  [HPL unmute (" : "  [HPL mute (");
    puts_(why);
    if(g_hw_ack_naks == naks0){
        g_rx_hpl_unmuted = on ? 1u : 0u;
        if(!on) g_rx_hpl_mutes++;
        puts_(")]\n");
    } else {
        /* the shadow is left describing the register as it ACTUALLY is — unchanged — so the next
         * tick retries rather than believing a write that did not land. */
        g_rx_hpl_naks++;
        puts_(") NOT ACCEPTED (codec NAK) — will retry]\n");
    }
}

/* One ring write for every RX decrypt path (the ordered v3 path can release several frames per delivery, the
 * plain/legacy paths exactly one). It always advances the ring: a muted frame becomes silence AMBE, never a skipped
 * write. Stock advances the ring unconditionally in its decrypt arm and, on mute, zeroes the 7 AMBE bytes of each
 * 9-byte sub-frame (keeping the 2 signalling bytes) before re-injecting, so the baseband vocoder gets silence at
 * cadence; a skipped write starves the baseband or re-injects a stale frame. Silence is not ciphertext, so nothing
 * leaks. emit=1 (real decrypt) is unchanged. */
static void dmr_rx_ring_put(uint8_t *ou, int n, int emit){
    if(!emit) for(int so=0; so+9<=n; so+=9) memset(ou+so, 0, 7);
    memcpy(g_rx_ring[g_rx_ring_wr], ou, n);              /* write to the ring (stock write idx) */
    g_rx_ring_len[g_rx_ring_wr] = (uint8_t)n;
    g_rx_ring_wr = (uint8_t)((g_rx_ring_wr + 1u) % 9u);
    if(g_rx_ring_n < 9u) g_rx_ring_n++;                  /* stock's pending count: produce raises it */
    else { g_rx_ring_rd = (uint8_t)((g_rx_ring_rd + 1u) % 9u); g_dmr_rxdrop++; }  /* ring full: drop the OLDEST, count pinned at 9 */
    if(emit) g_dmr_rxdec++;                              /* count real decrypts only, not silence fills */
    fh_q_frame(emit);                                    /* per hop channel: this output frame, decoded or muted */
}

/* The one re-inject send: the ring's oldest frame, or, with the ring empty, the silence frame (stock's head zero-fill
 * is the silence branch's counterpart). The baseband is never left without a frame: on this hardware a relay request
 * left unanswered puts the receiving radio's own microphone into its speaker, an acoustic howl whose pitch follows the
 * operator's hand and that the volume knob cannot touch. Stock never meets it because it never holds frames; this
 * firmware does (the head hold, ~0.25 s per over, and any decrypt stall leave the ring empty while deliveries keep
 * coming): plain DMR does not howl, AES does, AES with hold_head=0 does not. So every answer sends something: a held
 * head is answered with silence, as stock's head re-injects its zero-filled frame on the same delivery. */
static void dmr_rx_reinject_one(void){
    if(g_rx_ring_n > 0u){                                /* stock's c8 != 0: a decrypted frame is pending */
        /* the vocoder's input (a ring frame), and the range test's recording (the ring free of the bench) */
        if(g_rxcap_on == 3u) rxcap_put(g_rx_ring[g_rx_ring_rd], g_rx_ring_len[g_rx_ring_rd], 0xFDu, (uint8_t)(g_radio_rssi >> 8));
        echo_rec_put(g_rx_ring[g_rx_ring_rd], g_rx_ring_len[g_rx_ring_rd], k_ticks, g_menu_ms, (uint8_t)(g_radio_rssi >> 8));
        { uint32_t _spj = DWT_CYCCNT;                                         /* svcprof */
          chan_d_send_t(g_rx_ring[g_rx_ring_rd], g_rx_ring_len[g_rx_ring_rd], g_dmr_chand_type);
          svcprof_add(SVP_INJ, _spj); }
        g_rx_ring_rd = (uint8_t)((g_rx_ring_rd + 1u) % 9u);
        g_rx_ring_n--;                                   /* stock's c8-- (consume lowers the pending count) */
        g_dmr_rxreinj++;
    } else if(g_rx_sil_len){                             /* nothing decrypted yet (held head / stall): silence */
        chan_d_send_t(g_rx_sil, g_rx_sil_len, g_dmr_chand_type);
        /* ...a silence fill, kept in the recording only inside a call */
        if(g_rxcap_on == 3u) rxcap_put(g_rx_sil, g_rx_sil_len, 0xFCu, (uint8_t)(g_radio_rssi >> 8));
        echo_rec_put(g_rx_sil, g_rx_sil_len, k_ticks, g_menu_ms, (uint8_t)(g_radio_rssi >> 8));
        g_dmr_rxunder++;
    }
}
/* Stock's consume gate, the delivery half, run right after the delivery's decrypt: if a request is latched or this is
 * the call's first frame, and a frame is pending, send it and clear both. Stock's ring never holds more than the frame
 * just delivered, so its latched request (set ~17 ms after the previous send) is always answered here, by the
 * delivery, the moment it is decrypted (stock: +0.8..5 ms); see the g_rx_req_latched declaration.
 * One deliberate difference (R-R2): stock's gate would also send at a request that finds a frame pending, a state
 * stock's ring never reaches in steady state and this one does (the held head is released all at once and the ring
 * then runs up to ~7 deep for the rest of the over). Sending there would put every encrypted frame back at the
 * request instant, the timing this fixes. So a request never sends while a delivery is still to come; only a second
 * request with no delivery between (a fade, the call's end) is answered at once (the request branch). Whenever the
 * ring is shallow (stock's only state) this is stock's gate exactly. Control: Clear RX = Stock (the baseband's own
 * decode). Checked by check_rx_underrun.py. */
static void dmr_rx_reinject_on_delivery(void){
    if(!g_rx_arm_relay) return;                          /* self-decode arm: nothing (stock's clear channel) */
    if(!g_rx_req_latched && !g_rx_first) return;         /* nothing asked for yet (stock: bit17 || c6) */
    dmr_rx_reinject_one();
    g_rx_req_latched = 0u; g_rx_first = 0u;              /* stock: bit17 = 0; c6 = 0 */
    g_rx_inj_dlv++;
}

/* One receive hook for the streaming BERT (both RX branches call it). Autocap: when the BERT loses tracking mid-over
 * (it had been matching, then VB_UNTRACK unmatched in a row), arm the raw capture ring here; the ring fills once, so
 * this is how an intermittent late failure is seen. Reuses g_rxcap (no new RAM beyond two words); `dmr2 vbert show`
 * prints capt=<ms> (0 = never fired). */
static uint8_t  g_vb_autocap;   /* `dmr2 vbert autocap 1`: arm the raw capture when tracking is lost mid-over */
static uint32_t g_vb_capt_ms;   /* receiver ms when autocap fired (0 = not fired); `show` prints capt= */
/* The garble snapshot: the receive decrypt's state at the moment a played-not-decrypted run reaches one superframe
 * (VB_SNAP_RUN): whether this call locked from its PI or blind (2-of-2), re-acquired / re-synced / desynced, where
 * its first lock came, whether its PI was adopted, whether burst FH was live. It is the bench evidence of which
 * mechanism made each run: a run the nibble guard (crypto-core) does not explain (nib_runmax < 4 while locked) is
 * another defect. A 4-entry ring, cleared with the BERT (`dmr2 vbert reset`); `dmr2 vbert show` prints it. A bench
 * instrument (needs the sender's pattern). A second snapshot is taken when such a run ends (end = its length; see
 * vbert_rx). */
#define VB_SNAP_RUN 18u
#define VB_SNAP_N   4u
typedef struct { uint32_t t; uint16_t sf, first_sync; uint8_t pi_anch, pi_phase, blind, reacq, resync, desync, pithis, bfh;
                 uint8_t locked, nib_run, nib_runmax, nib_trips, nib_tripped, nib_on; uint16_t end;
                 uint32_t iv, pi_iv, pend_iv; uint8_t pend, disagree; } vb_snap_t;   /* IVs: ours, PI's, air's */
static vb_snap_t g_vb_snap[VB_SNAP_N];
static uint8_t   g_vb_snap_n;
static uint8_t vb_sat8(uint32_t v){ return (uint8_t)(v > 255u ? 255u : v); }
static void vb_snap_take(uint32_t end){
    if(g_vb_snap_n >= VB_SNAP_N) return;
    vb_snap_t *s = &g_vb_snap[g_vb_snap_n++];
    s->end = (uint16_t)(end > 0xFFFFu ? 0xFFFFu : end);
    s->t = k_ticks; s->sf = (uint16_t)(g_vrx.sf_total > 0xFFFFu ? 0xFFFFu : g_vrx.sf_total); s->first_sync = g_vrx.dbg_first_sync;
    s->pi_anch = vb_sat8(g_vrx.pi_anchors); s->pi_phase = g_vrx.v3_pi_phase; s->blind = vb_sat8(g_vrx.v3_locks);
    s->reacq = vb_sat8(g_vrx.v3_reacq); s->resync = vb_sat8(g_vrx.v3_resyncs); s->desync = vb_sat8(g_vrx.v3_desyncs);
    s->pithis = g_rx_pi_this_arm; s->bfh = g_bfh_live;
    s->locked = g_vrx.v3_locked; s->nib_run = g_vrx.v3_nib_run; s->nib_runmax = g_vrx.v3_nib_run_max;   /* guard */
    s->nib_trips = vb_sat8(g_vrx.v3_nib_trips); s->nib_tripped = g_vrx.v3_nib_mute; s->nib_on = g_vrx.nib_guard_on;
    /* The run's discriminator: the locked IV vs the PI's IV_0 vs the air's pending window says whether pi_iv is a
     * previous over's (a stale PI MI) or iv is one superframe off pi_iv's (the anchor's rival, e.g. a boundary 2-of-2
     * re-sync landing a superframe late). */
    s->iv = g_vrx.v3_iv; s->pi_iv = g_vrx.v3_pi_iv; s->pend_iv = g_vrx.v3_pend_iv;
    s->pend = g_vrx.v3_pend_valid; s->disagree = g_vrx.v3_disagree;
}
static void vbert_rx(const uint8_t *sf, int emit){
    uint8_t was = g_vbert.tracking;
    const uint32_t unm0 = g_vbert.unmatched;
    vb_rx_sf(&g_vbert, sf, emit, k_ticks, g_cur_khz);
    /* audible = handed to the vocoder as content and the speaker path open: HPL unmuted (stock's gate shadow) and PA7
     * enabled (PA7 low = silent); unmatched = this frame did not match the sender's pattern */
    const uint32_t run0 = g_vbert.garble_run;
    vb_garble_note(&g_vbert, emit && g_rx_hpl_unmuted && audio_gate_pa7(), g_vbert.unmatched != unm0);
    if(g_vbert.garble_run == VB_SNAP_RUN) vb_snap_take(0u);   /* a superframe: what was the decrypt doing? */
    /* ...and what it did when the run stopped: a re-sync / re-acquire / new lock since the first snapshot = the
     * keystream was wrong and a re-lock fixed it; nothing moved = it was decrypting right all along (channel damage).
     * */
    else if(run0 >= VB_SNAP_RUN && g_vbert.garble_run == 0u) vb_snap_take(run0);
    if(g_vb_autocap && was && !g_vbert.tracking && g_vbert.ok > 100u && !g_vb_capt_ms){
        g_vb_capt_ms = k_ticks; g_rxcap_n = 0; g_rxcap_seen = 1; g_rxcap_on = 1; echo_rec_drop();
    }
}

/* Known-plaintext check (kp), one implementation for both RX branches. With TX `hw txpat 5` (the known frame g_txpat3
 * slot 0, injected before the crypt), does the recovered plaintext `ou` match the fixture on the survivor bytes 0-4?
 * Encrypted: the decrypt recovered the sender's bits. Also called on the plain branch (TX `dmr2 tx ... plain`, RX
 * `ptt enc 0`): with no crypto the same counters measure the channel alone (bit errors per byte/position), the
 * control that says whether residual encrypted kp loss is channel bit errors or crypto. */
static void dmr_rx_kp_check(const uint8_t *ou, int n){
    for(int off=0; off+9<=n; off+=9){
        int m=0; for(int j=0;j<5;j++){ if(ou[off+j]==g_txpat3[j]){ m++; g_pk_kp_pos[j]++; } }
        g_pk_kp_sf++; g_pk_kp_bytes += (uint32_t)m; if(m==5) g_pk_kp_ok++;
        /* Bit-error vs transform: every index-right frame (bytes 0-2 match = phase correct, keystream cancelled,
         * err = raw transport bit error) feeds the byte 3/4 per-bit + popcount accumulators; the first N are also
         * dumped raw. */
        if(ou[off+0]==g_txpat3[0] && ou[off+1]==g_txpat3[1] && ou[off+2]==g_txpat3[2]){
            g_pk_kp_ir++;
            for(int bi=0; bi<2; bi++){
                uint8_t err = (uint8_t)(ou[off+3+bi] ^ g_txpat3[3+bi]);
                int pc=0;
                for(int b=0;b<8;b++){ if(err & (1u<<b)){ g_pk_kp_bit[bi][b]++; pc++; } }
                g_pk_kp_hist[bi][pc]++;
            }
            if(g_pk_kp_dumpn < PK_DUMP_N){
                for(int k=0;k<5;k++) g_pk_kp_dump[g_pk_kp_dumpn][k]=ou[off+k];
                g_pk_kp_dumpn++;
            }
        }
    }
}

/* The arm a PI of another over pays on a locked session (dmr_rx_pi_seed decides; see there). Under the caller's bus
 * or nothing (the arm resets g_lcpi, the LC census and the CALL_SLOT latch, which the drains fill under g_bus); the RX
 * tick holds it. The arm resets the PI record and its watermark, so the PI it was paid for is put back: the seed then
 * adopts its slot and anchors the fresh session on it, as on any new call. */
static void dmr_rx_pi_newover_arm(void){
    if(k_started && g_bus.owner != k_current) return;
    const aesfh_lc_pi pi = g_lcpi;
    g_crypto_arm_site = 6u; dmr_rx_crypto_arm();
    g_lcpi = pi; g_rx_pi_newover++;
}

/* The PI seed, one implementation, called twice per tick: before the receive (a PI parsed by an earlier drain) and
 * after it, just before the delivery is fed to the decrypt. A single chan_d_recv() drains the whole HPI burst: it can
 * parse the call-start PI (lc77_note) and return the first voice frame. Seeded only at the top of the tick, that
 * frame would be fed first (sf_total -> 3), so the next tick's anchor would be refused by its `sf_total == 0` rule and
 * the call would lock blind. Idempotent: it acts only when g_lcpi.bursts moved. Checked by check_rx_ctx rule 5. */
static void dmr_rx_pi_seed(void)
{
    /* Re-seed the session from the on-air MI, stock's rule: stock loads the key and re-inits the decrypt ring on every
     * PI (no de-dupe, no seen-latch), which is safe because the transmitted MI is constant for a call, so re-seeding
     * is idempotent. Gate on `bursts` (FLCO-0 bursts that reached the parse), not on `seen` (a latch), so a later PI
     * can repair a missed or mis-derived session instead of being ignored. MI -> nonce is big-endian, matching the TX
     * builder. */
    if(g_lcpi.bursts != g_rxt_pi_bursts && g_lcpi.seen){
        /* A PI of another over on a locked session is a new call: pay its crypto arm here, then seed it. A call that
         * ends in lost sync takes stock's slot-lost re-hunt, which keeps the v3 lock + phase on purpose (a lost sync
         * mid-call must not lose the CTR clock) and so leaves no arm owed (torn / termed); a quick re-key inside it
         * would run on the previous call's session, its PI anchor refused (fresh sessions only) and its head muted
         * until the parallel re-acquire finds the new IV ~2 superframes in. A PI is aired once, at an over's start,
         * and its MI is that over's IV_0 (low 12 bits zero); the locked stream's IV_0 is v3_iv & ~0xFFF (one IV step
         * per superframe, an over < 4096 of them under the interlock). Different = another over: arm now (site 6),
         * then this PI seeds the fresh session below. The same over's PI re-delivered names the same IV_0 and changes
         * nothing. Not the voice-header predicate: that also matches the embedded LC 0x11 mid-call, which would re-arm
         * a kept call. */
        { const uint32_t piv = ((uint32_t)g_lcpi.mi[0]<<24) | ((uint32_t)g_lcpi.mi[1]<<16) | ((uint32_t)g_lcpi.mi[2]<<8) | (uint32_t)g_lcpi.mi[3];
#ifndef RXT_FAULT_PI_OTHER_OVER_KEPT     /* R-C3: check_terminator_rx fails */
          if(g_vrx.v3_locked && !g_tx_active && (piv & 0xFFFu) == 0u && piv != (g_vrx.v3_iv & 0xFFFFF000u)) dmr_rx_pi_newover_arm();
#endif
        }
        g_rxt_pi_bursts = g_lcpi.bursts;
        /* The key-ID is the sender's time slot (mod 256), not a key selector, so there is no key-ID to match: every
         * PI is accepted and its slot adopted. */
        g_rx_local_slot = voice_key_slot(rtc_read());   /* the clock now, not at the arm: one arm can hear calls an
                                                         * hour apart, past reconstruct's ±127 slots */
        g_rx_tx_slot = aesfh_slot_reconstruct(g_rx_local_slot, g_lcpi.keyid);
        aesfh_voice_rx_set_tx_slot(&g_vrx, g_rx_tx_slot);
        g_rx_slot_adopts++;
        g_rx_pi_this_arm = 1;        /* the PI is authoritative for the rest of this arm */
        {
            uint32_t pin = ((uint32_t)g_lcpi.mi[0]<<24) | ((uint32_t)g_lcpi.mi[1]<<16)
                         | ((uint32_t)g_lcpi.mi[2]<<8)  | (uint32_t)g_lcpi.mi[3];
            g_pi_seed_sf = g_vrx.sf_total; g_pi_seed_lk = g_vrx.v3_locked;
            /* no voice_keyup(pin): RX touches no TX state (g_vtx) */
            aesfh_voice_rx_pi_anchor(&g_vrx, pin);   /* seed the self-sync RX: key from the PI nonce and anchor the
                                                      * superframe phase on the next sub-frame (stock zeroes phase at
                                                      * the PI) */
            g_pi_seed_pend = g_vrx.v3_pi_pending;   /* 1 = the anchor armed */
            g_rxt_pi_seeds++;
        }   /* a key-ID is an epoch, so no PI can be "for another key": g_rxt_pi_block stays at 0 */
    }
}

/* The one RX "back to HUNT" send: stock's PROCESS_MODE 0x82 in its teardown. Three arms of dmr_rx_tick take it: the
 * pre-deliver carrier/slot loss (state 1), stock's slot-lost re-hunt and the carrier-lost teardown (state 2). One
 * sender, so the three cannot drift apart (P1). */
static void dmr_rx_pm82_hunt(void){ uint8_t pm82[2] = { 0x1a, 0x82 }; sct_send(0x05, pm82, 2); rf_msdelay(2); }
/* Stock's call-end carrier re-arm, sent after each of those three arms' sends (#171). Every stock call end is teardown
 * A: PM 0x82, then dmr_sct_event_process(0) from call state 1, whose call-end step sends CARRIER_READY
 * 0x00 and whose dmr_voice_state_event(0) -> sct_mode_converge_rx_idle sends CARRIER_READY fa81 (0x02). Stock's carrier
 * lost (0x0d) and its lost sync on the call's slot (0x08/0x11: its slot-lost handler clears the slot latch, resets
 * the call state, runs teardown A) both end there. Without it the hunt PM 0x82 starts goes stale while a carrier stays up:
 * m2's tape (s_t171b, 2026-12-10) shows a missed terminator, ~520 ms of flywheel, a lost sync at the next over's
 * preambles, our PM 0x82, then ~585 ms with no carrier edge and no SLOT_FOUND until the next idle event's re-arm, after
 * which the over was acquired in 164 ms — its preambles, header and first rows lost. With stock's own AES on, stock sends
 * the 0x02 half later, with its decrypt slot's setup (from dmr_flag_new_ambe_ready_b4); our crypto is not the
 * SCT's, so both halves go here. Through the driver layer's one RX CARRIER_READY writer, as the idle re-arm. */
static void dmr_rx_callend_rearm(void){
    sct_rx_carrier_ready(0x00u); sct_rx_carrier_ready(0x02u);
    g_rx_callend_rearms++;
}
/* One pass of RX radio work: no policy, no UX, no screen. noinline: with one caller left (radio_rx_service) gcc folds
 * this into the service, and the RX path then has no symbol; txrx_census (the RX/TX path inventory), -fstack-usage
 * and the svcprof SVP_TICK split all name it. It is the RX path's unit of work; it stays a real function. */
__attribute__((noinline)) static void dmr_rx_tick(void){
        /* stock's CALL_SLOT answer to a voice-LC burst (see g_rx_cslot_owed, sct.inc.c), on the next tick */
        if(g_rx_cslot_owed){ uint8_t v = g_rx_cslot_owed; g_rx_cslot_owed = 0u; sct_rx_callslot(v == RX_CSLOT_OWE_ZERO ? 0u : v); }
        /* FH, RX side: stop the re-acquisition stopwatch on the first delivered burst after a hop */
        if(g_fh_reacq_t0 && g_dmr_rxdlv > g_fh_reacq_dlv){
            uint32_t ms = (uint32_t)((DWT_CYCCNT - g_fh_reacq_t0) / CYCLES_PER_MS);
            g_fh_reacq_sum += ms; g_fh_reacq_n++;
            if(ms > g_fh_reacq_max) g_fh_reacq_max = ms;
            g_fh_reacq_t0 = 0;
        }
        if(!g_fh_hops) g_fh_rssi_on = g_radio_rssi;   /* reference before the first hop */
        { const uint32_t t = k_ticks;              /* the longest gap between RX ticks while live (call-end timing) */
          if(g_bfh_live && g_bfhe_tick_ms && t - g_bfhe_tick_ms > g_bfhe_gap_max) g_bfhe_gap_max = t - g_bfhe_tick_ms;
          g_bfhe_tick_ms = t; }
        bfh_rx_freewheel();         /* keep hopping on time between deliveries */
        fh_hop_tick(0);   /* slow FH: the RTC picks the channel and the instant */
        /* Stock's RX status poll: stock reads the AT1846S status triple every ~10 ms for the whole call (0.4-0.5 ms
         * apart within the triple): reg 1b (RSSI) -> reg 1c (SQ_STATUS) -> reg 21 (NOISE), and adds reg 0d (PLL
         * lock) at the call edge. Whether baseband delivery depends on a squelch state driven by these reads is
         * unproven, but stock does it continuously, so this does too. Non-destructive (read-only status registers). */
        if((uint32_t)((DWT_CYCCNT - g_rxt_poll_t0) / CYCLES_PER_MS) >= 10u){
            g_rxt_poll_t0 = DWT_CYCCNT;
            radio_rssi_publish(at1846_read(0x1b), 1u); /* RSSI: publish + meter step + trace */
            /* Peak-hold: `dmr2 stat` read after the carrier stops shows only the idle RSSI, so keep the maximum of the
             * 10 ms samples to show whether RF actually arrived at a boot-armed radio. Cumulative from boot (in a
             * bench run the only RF is the TX, so the peak is that transmission). The noise floor reads 0x2e-0x35. */
            if(g_radio_rssi > g_radio_rssi_peak) g_radio_rssi_peak = g_radio_rssi;
            /* One 0x1c read, not two: stock's triple reads each of 1b/1c/21 once (0x1c and 0x21 pair 1:1 in a stock
             * capture), and the peak-hold uses the value this read already has. */
            { uint16_t sq = at1846_read(0x1c);      /* SQ_STATUS */
              if(sq > g_radio_sq_peak) g_radio_sq_peak = sq; }
            (void)at1846_read(0x21);                /* NOISE     */
            g_radio_pll_rx = at1846_read(0x0d);     /* PLL lock: stock reads 0x0d at the call edge; polled here
                                                     * too (a harmless read-only superset) and published */
            if(!(g_radio_pll_rx & 0x8000u)) g_radio_pll_unlk++;   /* 0x0d bit15 = pll_lock_det_flag (1 = locked);
                                                                   * count unlocked polls to test the
                                                                   * demod-garbage cause */
            g_rxt_polls++;
            g_radio_rssi_ms = k_ticks;      /* publish: the GUI reads this instead of touching the RFIC */
            /* RSSI is the honest off-channel check: 0x29/0x2A are write-only, so a register read-back cannot prove
             * the tune took; if the receiver really moved 600 kHz, RSSI collapses. */
            if(g_fh_hops) g_fh_rssi_now = g_radio_rssi;   /* RSSI while hopping */
            svcprof_add(SVP_POLL, g_rxt_poll_t0);         /* the 4 AT1846S reads (started at the stamp above) */
        }
        dmr_rx_pi_seed();   /* a PI an earlier drain parsed (see the helper) */
        uint8_t fr[CHAND_FRAME], ou[CHAND_FRAME];
        uint32_t _spr = DWT_CYCCNT;             /* svcprof */
        int g = chan_d_recv(fr, CHAND_FRAME);   /* ~140ms block for a CHAN_D 0x01 frame (delivery OR request) */
        g_bfh_dlv_cyc = DWT_CYCCNT;             /* the delivery event, for the retune-latency number */
        svcprof_add(SVP_RECV, _spr);
        /* Data RX: chan_d_recv routes 0x77/TYPE-0x30 bursts to lc77_note -> ctlb_rx_route77 -> the control stash as a
         * side effect. The reassembler pump and ctlm_deliver (the trust boundary: aesfh_ctrl_open CMAC + dispatch) run
         * in dmr_listen()'s loop on the console thread, where the idle tick delivers, not here on t_service:
         * delivering here would run SPAKE2 + HMAC (pair_complete), flash writes and bandplan_save's IRQs-off erase
         * mid-reception, concurrently with the console thread's xch_service/pair_service (pwz_finish -> pair_stop_all
         * could wipe the pairing's session under a pair_complete on the other thread). ctlkeyerscheck rule 5 pins the two call
         * sites. */
        uint16_t pl = g_cd_paylen;              /* 0x1b/0x24 = DELIVERY; other = REQUEST; 0xFFFF = no relay frame */
        /* The pending NEW_EVENT is handled on every tick, first: stock's order. Stock's pass handles the NEW_EVENT
         * bit first (0x0d -> mute, then PM=0x82 + decrypt ring init) and calls the CHAN_D relay at its end. Checked by
         * check_terminator_rx.py rules 6 and 7. */
        int ended_now = 0;
        while(g_cd_ev_n != g_rxt_ev_seen){     /* the SCT signalled a new event: EACH of them, in order */
            uint32_t ev7f = 0;
            const uint16_t evix = g_rxt_ev_seen;   /* this event's place in the ring (the re-arm echo's test) */
            const uint8_t ev = cd_ev_take_7f(&g_rxt_ev_seen, &ev7f);
            /* The new call's onset is decided on the cursor that set the teardown. Read through another cursor, a
             * batch [0x0d A, 0x0c B] lifted by a re-inject's pre-send drain could be taken before this loop set
             * g_rx_call_torn (B would run on A's session, and the debt fire mid-B at its next event), and
             * [0x10 A, 0x0d] would make A's own last code look like B's onset. Here every code is seen in ring order.
             * */
#ifndef RXT_FAULT_ONSET_OTHER_CURSOR     /* R-C3 */
            if(g_rx_call_torn && ev != 0x08u && ev != 0x0Du && ev != 0x11u) g_svc_torn_onset = 1u;
#endif
            uint8_t kept = 0u;   /* 1 = the slot-lost re-hunt kept the call through this loss event; 2 = this 0x0d is that
                                  * re-hunt's re-arm echo; 3 = a live burst-FH call kept through a fade (#70, below).
                                  * Either way the event does not end the call. */
            /* The kept re-hunt's re-arm echo: resetting the carrier detector with the carrier up makes the baseband report
             * carrier lost ~14 ms later, then carrier detected ~80 ms after that (m2, s_t171b). If that 0x0d is the very next
             * event, it belongs to the re-arm, not to the sender: no mute, no burst-FH park, no call end for the pause bridge,
             * so the call the re-hunt kept stays kept. Any other next event, or a cursor a stand-off moved, cancels the
             * expectation, and a later 0x0d is taken as stock takes it. */
            if(g_rx_rearm_echo){
                g_rx_rearm_echo = 0u;
#ifndef RXT_FAULT_ECHO_ENDS_CALL     /* R-C3 */
                if(ev == 0x0Du && evix == g_rx_rearm_echo_ix && g_dmr_rxtrans == 0u){ kept = 2u; g_rx_rearm_echoes++; }
#endif
            }
            /* The call timeline records every baseband event the tick takes, and the call state it was taken in: 'E'
             * with a call active (state 2: a 0x0d here is the teardown that owes the next call its crypto arm), 'e' in
             * hunt or awaiting SLOT_FOUND (a 0x0d here tears nothing down), so a missing teardown can be told from one
             * that arrived in the wrong state. */
            ctl_add(g_dmr_rxtrans == 2u ? 'E' : 'e', ev);
            if(g_dmr_rx_afcread && !g_rxt_afc_done && ev == 0x0Cu){   /* on carrier: measure RX<->TX freq offset */
                uint8_t ab[16]; int an = sct_afc_read_raw(ab);
                puts_("  [AFC read n="); putdec(an); puts_(" :");
                for(int i=0;i<an && i<16;i++){ putc_(' '); puthex(ab[i],2); }
                for(int i=0;i+1<an;i++) if(ab[i]==0x05){ puts_("  offset="); putdec((int)(int8_t)ab[i+1]); puts_("Hz(s8 sat>127)"); break; }
                puts_("]\n"); g_rxt_afc_done = 1;
            }
            /* Stock's mute trigger: its 0x0d arm mutes first (audio-out gate off), then tears down. 0x0d requires SQ
             * detection. Mute on carrier lost, not on delivery recency (see dmr_rx_hpl_set). */
            if(ev == 0x0Du && !kept){ dmr_rx_hpl_set(0, "carrier lost 0x0d"); if(g_bfh_live){ g_bfh_rehunts++; g_bfh_cl = 1u; } }
            if(ev == 0x08u && g_bfh_live && !g_bfh_cl) g_bfh_cl = 2u;   /* lost sync while live: the same evidence */
            if(g_bfh_cl && !g_bfhe_take_ms){ g_bfhe_take_ms = k_ticks ? k_ticks : 1u; g_bfhe_take_ev = ev; }
            if(ev == 0x0Du && !kept) dmr_rx_sd_close();   /* the self-decoded call ends where stock mutes */
            else if(ev == 0x10u) dmr_rx_sd_open();   /* ...and opens on stock's event-path unmute trigger */
            /* #70: A LIVE BURST-FH CALL IS KEPT THROUGH A LOSS EVENT WITH NO TERMINATOR HEARD (kept = 3). A fade mid-call
             * (a handheld at range) is reported exactly as an un-key is: lost sync, then carrier lost. Ending the call
             * there threw away the v3 clock, which is also the hop clock: when the baseband picked the call back up
             * (it did, 48-84 ms after the carrier returned, in 2 of 3 faded overs on the bench), the crypto had been
             * re-armed (A3), the delivery had no clock, and the receiver parked on the rendezvous until the sender's
             * next visit: 3.4 s lost for a 300 ms fade (s_f70a, 20261213). So the call is kept as the slot-lost
             * re-hunt keeps it (R-P5: our CTR needs the clock stock's self-keying OFB does not): the baseband side
             * runs as stock's (mute, PM 0x82, the carrier re-arm), the call is not a call end for the pause bridge,
             * and no crypto arm is owed; bfh_rx_freewheel follows the call's schedule and, when the follow ends with
             * nothing heard, parks and owes the arm then. Kept only where the follow will follow it — the decision is
             * bfh_rx_follow's, the same one the free-wheel takes: a heard terminator ends the call at once (it ended it:
             * radio_call_ended()). Checked by check_terminator_rx. */
#ifndef RXT_FAULT_FADE_ENDS_CALL     /* R-C3 */
            if(!kept && g_bfh_live && !g_tx_active && (ev == 0x08u || ev == 0x0Du || ev == 0x11u) &&
               bfh_rx_follow(radio_call_ended(), k_ticks - g_bfh_last_dlv_ms) == BFH_FW_FOLLOW)
                kept = 3u;
#endif
            /* Stock's event-driven CARRIER_READY re-arm: stock's baseband-event processor re-arms the carrier detector
             * by re-sending CARRIER_READY (0x19) on every idle baseband event, keeping the HUNT alive continuously; a
             * poll-driven receiver that never re-arms has a hunt that goes stale between carriers, revived only by the
             * heavyweight onset re-config (without which the receiver is deaf on every over). On a quiet idle event
             * (still hunting: g_dmr_rxtrans == 0, not a carrier onset 0x0c/0x10, which promotes a call, so it can never
             * drop a live or nascent call) re-send CARRIER_READY=0x02 (the re-arm value; 0x00 keeps a call up), through
             * the driver layer's one RX CARRIER_READY writer — sent every time, by design: the engine's redundant-write
             * gate would suppress a re-send of an unchanged value, which is exactly what must be bypassed. The onset
             * re-config stays as the safety net; g_svc_rxrearm counts the fires. */
            if(g_dmr_rxtrans == 0 && ev != 0x0Cu && ev != 0x10u){
                sct_rx_carrier_ready(0x02u);
                g_svc_rxrearm++;
            }
            if(g_dmr_rxtrans == 0 && !g_dmr_rx_dataonly && (ev == 0x0Cu || ev == 0x10u)){
                /* Call active, stage 1: snapshot the SLOT_FOUND count and promote the FSM. Stock does not promote
                 * PROCESS_MODE here: it waits for the baseband to report SLOT_FOUND (0x7f) first, then sends PM=02
                 * (stage 2 below); 40:18 and PM=02 back to back promote the baseband to active before the slot locks
                 * (SLOT_FOUND=1 but 0 CHAN_D). The unmute is gated to 0x10 (voice active), not 0x0c (carrier): in
                 * stock's event-path unmute only ev == 0x10 unmutes, and 0x0c starts the call but never unmutes, so
                 * unmuting on 0x0c would open the amp at carrier onset and expose pre-voice carrier / squelch tail.
                 * The voice-LC unmute (below) is stock's fallback when 0x10 is absent. FSM promotion stays on both
                 * events. */
                if(ev == 0x10u){ if(!g_rx_hpl_unmuted) g_rx_hpl_by_ev10++; dmr_rx_hpl_set(1, "NEW_EVENT 0x10 (voice-active)"); }
#ifndef RXT_FAULT_LIVE_SLOT_BASE     /* R-C3 */
                g_rx_slot_base = ev7f;             /* PM=02 waits for a later SLOT_FOUND (event order) */
#else
                g_rx_slot_base = g_ctl_7f;
#endif
                g_dmr_rxtrans_ms = k_ticks;                /* the transaction opens (0 -> 1) */
                g_dmr_rxtrans = 1; g_rx_promo1++;
                /* the received call's home = the channel its onset was heard on (bfh_rv.h; any FH, encrypted) — a new
                 * call's onset, not a kept burst-FH call picked up again after a fade (#70): that onset is on whatever
                 * channel the schedule had reached, and as the home it would park the call there, off the rendezvous */
                /* ...and nor is the kept call picked up again after its follow expired (#200): a later visit, on the schedule */
                if(hop_N() && g_enc_on && !g_tx_active && !g_bfh_live){ const int back = bfh_rx_kept_back();
                    g_bfh_home = g_cur_khz; g_bfh_home_rx = back ? 2u : 1u; g_bfh_home_dlv_ms = 0; g_bfh_kept.backs += (uint8_t)back; }
                puts_("  [call-active: awaiting SLOT_FOUND]\n");
            }
            else if(g_dmr_rxtrans == 1 &&
                    (ev == 0x0Du || ev == 0x08u || ev == 0x11u)){
                /* Carrier / slot lost before the deliver setup (state 1 only) -> re-hunt: discards a spurious early
                 * carrier (a 0x0c ~7 ms in, before the real TX keys) from a clean hunt. Guarded to state 1: once the
                 * RX-decrypt deliver setup has fired (state 2), tearing back to HUNT on a transient 0x0d kills the
                 * deliver after one frame. Stock rides transient sync losses inside active decode; the window end
                 * tears down. */
                dmr_rx_pm82_hunt();
                dmr_rx_callend_rearm();
                g_dmr_rxtrans = 0;
#ifndef RXT_FAULT_REHUNT_SLOT_BASE     /* R-C3 */
                g_rx_slot_base = g_ctl_7f;      /* as the state-2 teardown: a SLOT_FOUND of the dying burst (or one
                                                 * the PM=82 send drained) would promote PM=0x02 right after the
                                                 * re-hunt (deaf) */
#endif
                puts_("  [carrier/slot-lost (pre-deliver): PM=82 re-hunt]\n");
            }
            /* State 2's exit. The state-1 arm above is guarded on purpose, so a transient 0x0d cannot kill a live call;
             * state 2 (after SLOT_FOUND and the deliver setup: PM=0x02 active, WORK_MODE 0x03, VOCODER_IO 0xa3) needs
             * its own way back to HUNT, or the background service (which never runs the console's prologue or the
             * rx_leave table) sits after one call at trans=2 with the chip in active decode, not hunting, forever
             * (cd-notready 100%). Stock: "the window end tears down"; the service has no window, so the end of the call
             * is its window end.
             * 0x0d ends the call on its edge, as stock does (mute, teardown, PM=0x82, on the event, no recency test).
             * With a recency test the exit is skipped at the 0x0d edge (the last delivery is ~60 ms old) and never
             * re-tested, since nothing re-enters here until the next event; with no PM=0x82 the baseband stays in
             * active decode and keeps delivering a frame every 60 ms off the dead channel (delivery tails of ~2 min
             * after a 30 s key). State 2 is only reached through a real SLOT_FOUND, so a 0x0d there means the baseband
             * itself reports the carrier gone; a transient mid-call 0x0d tears down as stock does, and the next 0x0c
             * re-promotes.
             * 0x08 / 0x11 keep the recency guard (!radio_rx_call_active()) except on the call's own slot, which the
             * slot-lost re-hunt below handles. The event term is load-bearing: on its own, !radio_rx_call_active() is
             * true for "never delivered" as well as "delivered, now stale", so on the first call after a boot it would
             * fire in the ~55 ms between SLOT_FOUND and the first AMBE and tear down the call it was meant to protect.
             * */
            /* Stock's slot-lost re-hunt: on lost sync (0x08 = slot 1, 0x11 = slot 2) on the call's own slot
             * (g_lc_call_slot, latched from the LC; 0 = not yet known), stock clears the call slot and runs teardown A
             * (PM 0x82, the carrier re-arm, decrypt ring re-init), then takes the next sync. Riding it instead leaves the
             * baseband on its lost-sync flywheel for the rest of the call (0x08 from mid-call to the end, intact bursts
             * fading to none). Deliberate difference (R-P5, CTR vs stock's self-keying OFB): the call is kept — the v3
             * decrypt is not re-armed (no g_rx_call_torn); its phase free-wheels across the hunt, which is also the
             * burst-FH hop clock, while stock's OFB re-keys from the MI each superframe and has no phase to lose. So it
             * is not muted either, although stock's teardown A mutes (call-end step: sct_audio_out_gate(1,0) beside its
             * `19 00`; corrected 2026-12-10 — this said stock's branch never touches the gate, which is true only of the
             * dispatcher's own lines, not of the teardown they call). */
            else if(g_dmr_rxtrans == 2 && (ev == 0x08u || ev == 0x11u) &&
                    (g_lc_call_slot == 0u || g_lc_call_slot == (ev == 0x08u ? 1u : 2u))){
                g_lc_call_slot = 0u;                       /* the call slot is cleared (stock) */
                cdstash_reset();                           /* stock zeroes the delivery queue with the ring */
                dmr_rx_pm82_hunt();
#ifndef RXT_FAULT_SLOTLOST_NO_REARM     /* R-C3 */
                dmr_rx_callend_rearm();
                g_rx_rearm_echo = 1u; g_rx_rearm_echo_ix = g_rxt_ev_seen;   /* the next event may be the re-arm's echo */
#endif
                g_dmr_rxtrans = 0;
                g_rx_slot_base = g_ctl_7f;                 /* the re-promotion waits for a SLOT_FOUND after this */
                dmr_rx_ring_init();                        /* stock's decrypt ring re-init */
                aesfh_voice_rx_drop_queue(&g_vrx);         /* the ordered queue goes with it; the lock + phase stay */
                g_rx_slotlost_rehunts++;
                /* ...and the service must not undo it. The call is kept here, but the re-hunt can run longer than the
                 * 300 ms carrier hold (a cross-band FH change: 273-355 ms from E08 to the re-acquired e10); if the call
                 * latch bridge treated any loss event since the arm as an end, the latch would lapse and the
                 * re-acquisition would take the full per-call re-arm, wiping the v3 clock this branch keeps and muting
                 * the rest of the dwell until the in-band IV re-anchored (two-band slow FH ~50-82% vs one band ~97%). A
                 * kept re-hunt is not a call end for the bridge. */
#ifndef RXT_FAULT_SLOTLOST_ENDS_BRIDGE     /* R-C3: check_terminator_rx fails */
                kept = 1u;
#endif
                ended_now = 1;                             /* this tick's frame belongs to the lost thread */
                puts_("  [slot lost 0x"); puthex(ev, 2); puts_(": PM=82 re-hunt, call + v3 clock kept]\n");
            }
            else if(g_dmr_rxtrans == 2 &&
                    (ev == 0x0Du ||
                     (!radio_rx_call_active() && (ev == 0x08u || ev == 0x11u)))){
                /* Forget the ended call's latch first (snapshotting whether `6f 00` is owed): the two sends below drain
                 * the HPI, and a fast re-key's header lifted by those drains would set owed/ans and then be erased by a
                 * forget that ran after them, never answered. */
                uint8_t cur = g_rx_cslot_cur;
                rx_callslot_forget();                      /* the call's latch ends with it (as stock) */
                /* ...and the ended call's queued deliveries with it (stock zeroes its delivery queue after every
                 * drain), or the dead call's tail is handed to the next call's first ticks. Before the sends: anything
                 * their drains lift belongs to the next call and must survive. */
#ifndef RXT_FAULT_TEARDOWN_KEEPS_STASH     /* R-C3 */
                cdstash_reset();
#endif
                dmr_rx_pm82_hunt();
                if(cur) sct_rx_callslot(0u);               /* stock's teardown: `1a 82` then `6f 00` */
                dmr_rx_callend_rearm();
                g_dmr_rxtrans = 0;
                rx_postcall_reenter();     /* stock's RF event 4: the AT1846S RX re-entry */
                g_rx_slot_base = g_ctl_7f;      /* the next call waits for a SLOT_FOUND after this */
                /* stock's teardown re-inits the decrypt ring: nothing decrypted from the dead call is re-injected after
                 * it, and this tick's frame is dropped */
                dmr_rx_ring_init();
                /* ...and so is the v3 decrypt's own ordered queue (a held head released muted), or the
                 * next call's first pops re-inject the dead call's frames. The next call's crypto arm is owed too, even
                 * when its onset lands inside the re-entry cooldown (latched covered) — unless the call is kept (#70,
                 * kept = 3 above): then its lock + phase stay, as the slot-lost re-hunt's do, and the arm is owed only
                 * if the follow ends with nothing heard (bfh_rx_freewheel). */
#ifndef RXT_FAULT_TEARDOWN_KEEPS_VRX     /* R-C3 */
                aesfh_voice_rx_drop_queue(&g_vrx); if(kept != 3u) g_rx_call_torn = 1u;
#endif
                ended_now = 1;
                if(kept == 3u){ puts_("  [carrier lost 0x"); puthex(ev, 2); puts_(" mid-call: PM=82 re-hunt, burst-FH call + v3 clock kept]\n"); }
                else dmr_rx_call_end_line();
            }
            /* in ring order, before the bridge reads it */
            if(!kept && (ev == 0x08u || ev == 0x0Du || ev == 0x11u)) g_rx_lossev_end++;
        }
        if(ended_now) g = -1;                   /* the call just ended: this tick's frame belongs to the dead call */
        if(g >= 0 && (pl == 0x1b || pl == 0x24)){
            /* Decoupled RX decrypt, as stock: the delivery (field 0x01, marker 0x1b/0x24 = bit 16) decrypts and
             * writes the cleartext to the 9-slot ring. Stock's consume half runs in the same slot pass, after the
             * decrypt: the request (bit 17) stays latched until a frame is sent, so a request that found the ring empty
             * is answered by this delivery the moment it is decrypted (stock: +0.8..5 ms).
             * dmr_rx_reinject_on_delivery() at the end of this branch is that half. */
            int n = (g > CHAND_FRAME) ? CHAND_FRAME : g;
            if(g_ctl_dlv_armed){ g_ctl_dlv_armed = 0; ctl_add('D', 0); }   /* timeline */
            /* a delivery that starts a call (none active by the radio's own predicate, read before this delivery
             * restamps it) re-opens the call head: per-channel quality ignores it until it decodes */
            if(!radio_rx_call_active()) g_fh_q_synced = 0;
            /* publish: the call-activity stamp for the GUI and the tone gate */
            g_dmr_rxdlv++; g_radio_dlv_ms = k_ticks; fh_dlv_note(g_cur_khz);
            dlvcen_note(fr, n, g_cd_last_ev, radio_rx_call_active(), k_ticks);   /* whole-over census */
            /* a delivery means the call is live, whatever a previous terminator said: clearing here makes a missed or
             * early terminator self-correct rather than latch */
            if(radio_call_ended()) g_rx_reopen_after_end++;   /* a delivery after the call had ended (re-opens it) */
            g_radio_call_ended = 0u;
            if(!g_dmr_rxttfd) g_dmr_rxttfd = k_ticks - g_dmr_rxt0;   /* first delivery of this listen */
            g_dmr_rxlast = k_ticks;                                  /* ... and the most recent */
            if(g_dmr_patchk){   /* L3/L4 transport probe — RAW delivered bytes vs the TX's sequenced pattern */
                for(int off=0; off+9<=n; off+=9){
                    const uint8_t *sfp = fr+off;
                    /* The seq rides byte 8's low nibble (the MI channel), the only position that survives the RX AMBE
                     * re-encode; the frame is validated by bytes 0, 1, 2 (they survive too), slot = seq % 3, so a clean
                     * frame has bytes 0, 1, 2 == g_txpat3[slot]. Bytes 3, 4, 5-7 are not reliable through delivery. */
                    uint8_t sq = (uint8_t)(sfp[8] & 0x0fu);
                    if(g_pk_dumpn < PK_DUMP_N){ for(int k=0;k<9;k++) g_pk_dump[g_pk_dumpn][k]=sfp[k]; g_pk_dumpn++; }
                    int slot=(int)(sq%3u)*9, be=0;
                    if(sfp[0]!=g_txpat3[slot+0]) be++;
                    if(sfp[1]!=g_txpat3[slot+1]) be++;
                    if(sfp[2]!=g_txpat3[slot+2]) be++;
                    g_pk_sf++; g_pk_byteerr += (uint32_t)be;
                    if(be>=2){ g_pk_foreign++; }                /* >=2 of 3 survivor bytes wrong -> not our aligned frame (head/tail/mis-slot) */
                    else {
                        g_pk_exact++;                           /* an aligned pattern frame */
                        if(g_pk_have){ uint8_t d=(uint8_t)((sq - (uint8_t)g_pk_last) & 0x0fu);
                            if(d==0u) g_pk_dup++;
                            else if(d>=2u && d<=8u) g_pk_drop += (uint32_t)(d-1u);   /* seq gap (mod 16) */
                            else if(d>8u) g_pk_reorder++; }                          /* backwards (mod 16) */
                        g_pk_last=sq; g_pk_have=1;
                    }
                }
            }
            /* Decrypt + emit gate. The receiver self-synchronises off the on-air MI and emit-gates: a frame whose phase
             * is not locked yet (head of call) or that slipped (drop/dup) decrypts fewer sub-frames than were sent,
             * and is muted rather than re-injected as ciphertext (the far end must never hear encrypted audio). */
            int emit = 1, ordered = 0;
            /* the silence template: this delivery's frame shape, AMBE bytes muted (the dmr_rx_ring_put mute form) */
            if(n > 0 && n <= CHAND_FRAME){
                memcpy(g_rx_sil, fr, (unsigned)n);
                for(int so = 0; so + 9 <= n; so += 9) memset(g_rx_sil + so, 0, 7);
                g_rx_sil_len = (uint8_t)n;
            }
            /* raw capture: the delivered bytes (fr[], before decryption) into the offline-replay ring */
            if(g_rxcap_on == 1u){
                /* the first record waits for a carrier, so the idle gap before the far end keys (no-carrier silence
                 * AMBE) cannot consume the buffer; once started, keep capturing (including a mid-over carrier loss,
                 * which is what should be seen). Each record is tagged with the baseband event + time. */
                if(!g_rxcap_seen && (g_cd_last_ev == 0x0Cu || g_cd_last_ev == 0x10u)) g_rxcap_seen = 1;
                if(g_rxcap_seen) rxcap_put(fr, (unsigned)n, g_cd_last_ev, (uint8_t)(g_radio_rssi >> 8));   /* RSSI tag */
            }
            if(!g_arm_ctx.enc){
                memcpy(ou, fr, (unsigned)n);                                          /* PLAIN: verbatim */
                if(g_dmr_patchk) dmr_rx_kp_check(ou, n);   /* kp on plain = the channel-only control */
                if(g_vbert.on) for(int so=0; so+9<=n; so+=9) vbert_rx(ou+so, 1);
            } else {   /* encrypted: the one (v3) path */
                /* The ordered path: the decrypt does not work in place on this delivery. aesfh_voice_rx_feed queues
                 * results in transmission order, and with hold_head the sub-frames the PI anchor spends finding the
                 * phase are held, then released decrypted at the lock ahead of everything after them. So a delivery can
                 * produce zero ring frames (head held: the request finds the ring empty and is answered with silence)
                 * or several (the released head); the ring runs that many frames deep for the rest of the over (the
                 * chosen ~0.25 s latency). A PI-lost head is held too, sliding at AESFH_V3_HOLD_MAX (18): once full,
                 * one muted sub-frame leaves per one fed, so a delivery yields one (silent) ring frame again, and the
                 * blind lock releases <= 6 frames at once: the ring (9) runs <= ~7 deep (0.36 s). */
                int want = n / AESFH_SUBFRAME_BYTES;
                /* the pops below fill whole sub-frames only; a delivery that is not a multiple of 9 would leave
                 * ou[want*9 .. n) as uninitialised stack, re-injected to the baseband by the ring put: silence instead
                 * */
                if(want * AESFH_SUBFRAME_BYTES < n) memset(ou + want * AESFH_SUBFRAME_BYTES, 0, (unsigned)(n - want * AESFH_SUBFRAME_BYTES));
                uint32_t _spd = DWT_CYCCNT;                                           /* svcprof */
                bfh_rx_on_delivery(n);   /* retune for the coming burst first (window 0..10 ms after the delivery) */
                dmr_rx_pi_seed();   /* a PI THIS receive parsed anchors BEFORE its frame is fed */
                g_vrx.nib_guard_on = bfh_flag_of(g_rx_nibguard, g_rx_nibguard_ovr);   /* setting or override */
                aesfh_voice_rx_feed(&g_vrx, fr, n);
                tal_lock(g_vrx.v3_locked, g_boot_ms);   /* talker-at-lock: was the talker known at this arm's first lock */
                dmr_rx_v3_slot_follow();   /* a re-armed / late-joined receiver keys with the sender's slot */
                svcprof_add(SVP_DEC, _spd);
                while(want > 0 && aesfh_voice_rx_queued(&g_vrx) >= want){
                    int all = 1;
                    for(int k = 0; k < want; k++){
                        uint8_t *so = ou + k * AESFH_SUBFRAME_BYTES;
                        int ok = aesfh_voice_rx_pop(&g_vrx, so);
                        if(ok == AESFH_RX_CONCEAL){                                   /* a hop garbled it: repeat */
                            if(g_bfh_have_prev){ memcpy(so, g_bfh_prev, AESFH_SUBFRAME_BYTES); ok = 1; } else ok = 0;
                            g_bfh_concealed++;
                        } else if(ok > 0){ memcpy(g_bfh_prev, so, AESFH_SUBFRAME_BYTES); g_bfh_have_prev = 1; }
                        if(ok <= 0){ all = 0; memset(so, 0, 7); }                    /* mute = silence-AMBE (stock) */
                        if(g_vbert.on) vbert_rx(so, ok > 0);   /* per sub-frame, muted known */
                    }
                    if(g_dmr_patchk) dmr_rx_kp_check(ou, n);   /* decrypt correctness (see the function) */
                    dmr_rx_ring_put(ou, n, all);
                }
                ordered = 1;
            }
            if(!ordered) dmr_rx_ring_put(ou, n, emit);
            dmr_rx_reinject_on_delivery();   /* stock's consume half: a latched request, now */
        } else if(g >= 0 && pl != 0x1b && pl != 0x24 && pl != 0xFFFFu){
            /* The request (field 0x01, no or another marker: stock's short len=7 CHAN_D request, bit 17) does not
             * send, it latches (stock's bit 17, cleared only by a re-inject), and the next delivery answers it
             * (dmr_rx_reinject_on_delivery); sending on every request puts every frame at the vocoder ~19 ms after
             * its delivery instead of right after it.
             * A self-decode arm answers no request: stock re-injects only on an encrypted channel, never on a clear
             * one. Answering with the silence frame regardless feeds ~1,000 zero frames into the baseband's decoder in
             * a 10 s Stock-mode call, ~0.15 ms apart. The mic-in-speaker effect is a relay-arm effect (VOCODER_IO 0x0c
             * routes the decoder input from the MCU); a self-decode arm (0x00) decodes the air. Checked by
             * check_rx_underrun.py rule 4. */
            if(!g_rx_arm_relay){
                g_rx_sd_unans++;
            } else {
                /* A second request while the first is still latched means no delivery came between them (a fade, the
                 * call's end): the older one is answered now (the ring's next frame, or silence), so the baseband is
                 * never left without a frame for more than one request period. Then this request latches for the next
                 * delivery (stock's bit 17). A first request never sends: the delivery that follows it does. */
                if(g_rx_req_latched){ dmr_rx_reinject_one(); g_rx_inj_req++; }
                g_rx_req_latched = 1u;                         /* stock: the request sets bit 17 */
            }
        }
        { uint8_t pa7 = audio_gate_pa7();
          if(pa7 != g_rxt_pa7_last){
              /* Distinguish the entry state from a real edge: dmr_rx_state_reset() resets g_rxt_pa7_last to the 0xFF
               * sentinel, so the first tick of every listen and every background-service handback prints
               * unconditionally; it is labelled "entry", not "OPENED"/"closed", or the count of edges inflates. */
              uint8_t first = (uint8_t)(g_rxt_pa7_last == 0xFFu);
              g_rxt_pa7_last = pa7;
              audio_gate_log(first ? "entry" : (pa7 ? "OPENED" : "closed")); } }
        /* Stock's second unmute trigger: the voice LC header. Stock reaches the audio gate from two independent
         * places: (a) NEW_EVENT 0x10 (stage 1 above; needs SQ detection, and a 0x0c alone never unmutes), and (b) the
         * LC decode returning 2 or 0x13 (a voice LC header), with no dependence on SQ. Stock's LC branch unmutes and
         * nothing else (the rest is display bookkeeping): it does not promote the call, so neither does this;
         * g_dmr_rxtrans is untouched on purpose (setting it would arm the 'carrier/slot-lost -> PM=82 re-hunt'
         * branch, and a listen takes many NEW_EVENT 0x08s, which would tear a working delivery down mid-call).
         * Byte-verified against a captured burst: lc77[0] = 43 01 09 00 10 40 00 00 09 ff b2 84 -> from b+1:
         * [0]=0x01 (type nibble 1, bit 6 clear -> case 1), [2]=0x00 (outside 4..7, not a talker-alias block),
         * [4]=0x40 (not negative as a signed char) -> stock returns 2, not 0x13. Both unmute. */
        if(g_lc77_voice != g_rxt_lcv_seen){
            g_rxt_lcv_seen = g_lc77_voice;
            if(!g_rx_hpl_unmuted) g_rx_hpl_by_lc++;
            dmr_rx_hpl_set(1, "voice LC");
            dmr_rx_sd_open();   /* stock's SQ-free unmute trigger opens a self-decoded call too */
        }
        /* Call active, stage 2, the stock edge: PM=02 only after a SLOT_FOUND (0x7f) arrives. Polled every pass
         * because 0x7f is a control field routed to g_ctl_7f (sct_inbound_ctrl in sct.inc.c), not a NEW_EVENT (0x1b),
         * so it never bumps g_cd_ev_n. g_ctl_7f > snapshot = a slot locked since the 40:18: promote to active, as
         * stock does within <1 ms of 30:7f. Not in data-receive mode (`dmr2 rx data` promises HUNT only, no PM=02
         * promotion), the same gate as stage 1, or a data burst's SLOT_FOUND would promote the data listen into the
         * voice relay. */
        if(g_dmr_rxtrans != 2 && !g_dmr_rx_dataonly && g_ctl_7f > g_rx_slot_base){
            /* RX-decrypt deliver setup. After SLOT_FOUND, stock's delivering call sends exactly one field,
             * PROCESS_MODE = 0x02, and then simply receives (inbound CHAN_D voice 10 ms after sync; the capture's
             * record indices are contiguous, with no other HPI TX). That is all this sends. Without it the baseband
             * self-vocodes the received (encrypted) AMBE straight to the speaker and delivers nothing to the MCU.
             * Do not add the longer sequences seen around a SLOT_FOUND in a capture:
             *   - the 8-field burst (codec relay, 6f=01, 19=00, 18=01 00 00, 1a=82, 6f=00, 3e=00, 02=08) belongs to a
             *     call that aborted (it delivered zero voice frames), and 1a=82 puts PROCESS_MODE back to hunt;
             *   - the CHAN_D close/reopen pair (01 ff 00 / 01 ff 83) is a teardown-phase value (the call-start re-arm
             *     uses ff 06, which the arm already sends); reopening as 0x83 turns delivery into 48-byte (0x30)
             *     records and delivery drops to 0;
             *   - VOCODER_SEL 0x10 = 0x0c stops the baseband delivering at all;
             *   - the codec unmute is not part of this path: stock unmutes ~250 ms after voice is already flowing
             *     (delivery and unmute are separate; the unmute triggers are NEW_EVENT 0x10 and the voice LC).
             * SLOT_FOUND's payload (00) carries no slot number. Ack-gated, not delay-gated: sct_send does not wait, and
             * stock's ACK latencies are 1.3-2.4 ms (sometimes over 2 ms), so each field's reply is waited for with
             * stock's per-field ACK budget and a NAK is counted. Checked by check_rx_postsync.py, which picks its
             * reference window by outcome (the SLOT_FOUND followed by inbound CHAN_D), never by position. */
            #define RXCFG(type, arr, fid) do { sct_send((type), (arr), sizeof(arr)); \
                                               sct_wait_drain_f("rxcfg", SCT_ACK_MS, 12, 0, (fid)); } while(0)
            uint8_t pm02[2]  = { 0x1a, 0x02 };                         RXCFG(0x05, pm02, 0x1a);
            #undef RXCFG
            if(!g_dmr_rxtrans) g_dmr_rxtrans_ms = k_ticks;   /* opened by SLOT_FOUND straight from state 0 */
            g_dmr_rxtrans = 2; g_rx_promo2++;
            /* the print states what was sent (an instrument must describe behaviour, not intent) */
            puts_("  [SLOT_FOUND -> deliver: 1a=02 (stock's delivering call sends only this)]\n");
        }
        else if(g_dmr_rxtrans == 2){
            /* Nothing to do between deliveries: stock configures once and then only re-injects decrypted audio. Its
             * whole encrypted-RX call sends 356 x field 01 (CHAN_D re-inject), 4 x 1a, 3 x 00, 2 x 3e, 2 x 19, 2 x 02,
             * 1 x 6f, 1 x 18, and never queries field 0x1e. A per-slot pull (VOCODER_IO + CARRIER_READY every 60 ms,
             * plus a 0x1e query) runs at ~60 x stock's rate: a divergence, not a sustain. */
        }
}

/* ── the background RX service: how a booted radio hears anything ──────────────────────────────────────────────
 * Called from t_service. Takes g_bus per tick (never across the burst) so the console and the volume poll can
 * interleave. While a call is up it stays in the burst, because the baseband's AMBE cadence is 60 ms and the service
 * period is 100 ms: one tick per period would sample barely a third of the stream. Returns 1 while a call is active
 * so the caller can pace itself. */
#define RADIO_RX_WINDOW_MS 90u   /* listen this long per service pass; the other ~10 ms is t_service's */
/* Carrier-present continuity. The service listens for RADIO_RX_WINDOW_MS, returns to t_service (a ~10 ms
 * housekeeping gap) and is called again. Across those gaps the baseband carrier-detects (NEW_EVENT 0x0c) but never
 * frame-syncs (SLOT_FOUND 0x7f): it loses the carrier -> sync progression in every gap (cd_notready = 100%). Stock's
 * RX is a dedicated continuous superloop, never a bounded poll from a housekeeping thread. So while a carrier is
 * present (hunting, before a call is up) the service stays in the loop like a live call, bounded by
 * RADIO_RX_CARRIER_CAP_MS so a stuck or adjacent-channel carrier cannot starve t_service; an idle channel still yields
 * at RADIO_RX_WINDOW_MS. */
#define RADIO_RX_CARRIER_HOLD_MS 300u   /* carrier counts as "present" this long after the last evidence */
/* The ceiling on bridging a mid-call pause (see the latch note in radio_rx_service): while the baseband's last event
 * still says a call is up, the per-call latch is kept through an evidence lapse up to this long. 3.0 s = stock's own
 * L2 hang (300 x 10 ms). Note: stock arms that hang after a TX or for received data/CSBK LC results, never for a
 * received voice call's audio trigger, so as a bound on this voice-latch bridge it is borrowed, not stock's voice-RX
 * rule. */
#define RADIO_RX_CALL_GONE_MS 3000u
#define RADIO_RX_CARRIER_CAP_MS  4000u  /* hard cap on a pre-call carrier stay (bounds t_service starvation) */
/* RSSI high-byte floor presumed to be a carrier: the idle/noise floor measures 0x28-0x35 and a keyed carrier 0x65;
 * 0x48 sits clear of both. A fallback: the baseband's own NEW_EVENT (0x0c) is the authoritative arm and needs no
 * threshold; RSSI only shortens acquisition when an onset event lands in a gap, and covers the case where the
 * baseband stops re-emitting events while stuck hunting. */
#define RADIO_RX_CARRIER_RSSI_HI 0x48u
/* Fresh-enter cooldown: re-assert the stale baseband config at most once per this interval while a carrier is
 * present and no call is up yet, then stop entirely once a call is delivering (radio_rx_call_active). Without it the
 * onset latch churns 6-14 re-enters per over (each service re-call resets the loop-local carrier state and re-fires
 * the edge), and each re-enter is a ~2 s vocoder reload that eats frames; this bounds it to ~1 per call. ~2 s covers
 * the reload; the extra ~1 s lets the post-enter listen establish the call before a retry is considered. */
#define RADIO_RX_REENTER_COOLDOWN_MS 3000u
static uint8_t g_radio_rx_ready = 0;   /* the tick's cross-tick state has been reset for this arm */
/* Observability: without these, "the service never ticked" and "the service ticked and heard nothing" are
 * indistinguishable, and they are opposite next steps. */
static uint32_t g_radio_svc_ticks = 0;  /* dmr_rx_tick() calls made by the BACKGROUND service */
static uint8_t  g_radio_svc_why   = 4;  /* why the last service pass did what it did (see names below) */
/* Carrier-continuity observability: a capability with no counter reads exactly like a dead device (R-C6). From one
 * `dmr2 stat` delta, whether the carrier stay engaged and whether RF reached the service loop:
 *   carr-arm    iterations that saw a carrier (NEW_EVENT delta or RSSI >= hi): arm condition met
 *   carr-hold   iterations the carrier stay kept the loop past the 90 ms exit: the continuity it buys
 *   svc-rssi-hi max (g_radio_rssi >> 8) seen inside the loop (the only RX loop, so the receiver's peak); >= 0x48
 *               proves RF reached the service loop at carrier strength. */
static uint32_t g_svc_carrier_arm  = 0;
static uint32_t g_svc_carrier_hold = 0;
static uint8_t  g_svc_rssi_loop_hi = 0;
static uint32_t g_svc_reenter_ms   = 0;  /* k_ticks of the last fresh enter (0 = never): the cooldown gate */
static uint32_t g_svc_reenter      = 0;  /* fresh dmr_drv_enter() calls triggered by carrier onset */
static uint32_t g_svc_onset_tail = 0, g_svc_onset_quiet = 0;   /* since boot: onsets that ran the arm tail (the arm
                                                                 * was stale) / that wrote nothing, as stock
                                                                 * (`dmr2 stat` REARM onset=) */
static uint32_t g_svc_latch_bridged = 0;   /* mid-call pauses bridged without a re-arm */
static uint8_t  g_svc_latch_bridging = 0;  /* 1 while one such pause is in progress (counts each pause once) */
static uint32_t g_rxready_arm_n = 0, g_rxready_arm_live = 0;   /* not-armed-path crypto arms (all / live call) */
static uint32_t g_svc_rearm_samecall = 0, g_svc_lossev_at_rearm = 0;   /* re-arms inside one baseband call (the harm) */
static uint32_t g_svc_rearm_live = 0, g_svc_latch_clr_fresh = 0, g_svc_latch_clr_hold = 0;   /* printed + reset by
                                                  * `dmr2 svcprof`: per-call re-arms that fired mid-call, and why the
                                                  * per-call latch was cleared (fresh pass / hold) */
/* Attribution: which evidence last stamped g_svc_carrier_ms, so every re-arm names its trigger. src 1 = a non-loss
 * NEW_EVENT (code kept), 2 = RSSI >= RADIO_RX_CARRIER_RSSI_HI, 3 = a CHAN_D delivery, 4 = a baseband SLOT_FOUND / LC
 * burst (radio_rx_sync_note). */
#define SVC_CSRC_N 5u
static uint8_t  g_svc_csrc = 0, g_svc_ccode = 0;
static uint32_t g_svc_rearm_src[SVC_CSRC_N];          /* re-arms by trigger source (0 = none recorded) */
#define SVC_RALOG_N 16
static struct { uint32_t ms; uint8_t src, code, rssi, live; } g_svc_ralog[SVC_RALOG_N];
static uint8_t  g_svc_ralog_n = 0;                    /* total logged (ring index = n % N) */
static uint32_t g_svc_lossev = 0, g_svc_lossev_rearm = 0;   /* instrument: loss NEW_EVENTs the service saw, and how
                                                              * many would fire a re-arm if a loss event still counted
                                                              * as carrier evidence */
static uint16_t g_svc_ev_seen;              /* the service's NEW_EVENT cursor, kept across passes */
static uint8_t  g_svc_ev_live;              /* 0 = re-baseline at the next pass (the service stood off) */
static uint32_t g_svc_carrier_ms   = 0;  /* k_ticks of the last carrier evidence (0 = never), kept across service
                                           * passes; see radio_rx_service's carrier block */
/* The search's "activity" (fhband.h): carrier evidence within the service's own hold, the same evidence the per-call
 * re-arm acts on, so the search holds a side exactly when the receiver believes something is there. */
static int radio_carrier_recent(void){ return g_svc_carrier_ms && (uint32_t)(k_ticks - g_svc_carrier_ms) < RADIO_RX_CARRIER_HOLD_MS; }
/* "A call is being received", for a re-arm guard. radio_rx_call_active() is delivery recency, so it is blind from
 * the baseband's 0x0c (carrier, slot found) to the first CHAN_D delivery, exactly where a re-arm would restart the
 * receive the baseband has just synchronised; so the guards also stand off a recent carrier and a call the RX FSM has
 * promoted. The open received transaction counts only in DMR, and for at most RX_TRANS_BUSY_MAX_MS: only the DMR RX
 * tick closes it, so a switch to FM during a DMR data over (a background time sync, an advert) or a lost end of call
 * would otherwise leave it open, and every press would read "Channel busy" and never key (the busy hold, main.c
 * ptt_busy_now). The background key bracket bounds the same evidence at CTLB_RXHOLD_MAX_MS; the same bound applies
 * here, for the press only (radio_rx_busy_press); a voice call is covered beyond it by radio_rx_call_active(). The
 * leave closes it too (dmr_drv_rx_leave). */
#define RX_TRANS_BUSY_MAX_MS 2000u
static int radio_rx_trans_busy(void){
#ifndef RXB_FAULT_TRANS_UNBOUNDED     /* R-C3: check_panel_thread rule 11 fails */
    if(g_mode != MODE_DMR || (uint32_t)(k_ticks - g_dmr_rxtrans_ms) >= RX_TRANS_BUSY_MAX_MS) return 0;
#endif
    return g_dmr_rxtrans == 2u;          /* SLOT_FOUND promoted it: the onset state (1) is the carrier term's, below */
}
static int radio_rx_busy(void){ return radio_rx_call_active() || radio_carrier_recent() || g_dmr_rxtrans != 0u; }
/* The operator's press asks this one (main.c ptt_busy_now). It counts a call the baseband has CONFIRMED, not a bare
 * carrier event. The baseband reports a NEW_EVENT 0x0c 6-28 ms after a retune of this radio's own (an idle dwell hop)
 * and closes it with a 0x0d 110-200 ms later, with no 0x10, SLOT_FOUND or delivery between; a real call's onset brings
 * its 0x10 115-119 ms after the 0x0c, then SLOT_FOUND, the header and the PI (bench, 2026-12-14..16). RSSI does not
 * tell the two apart at the 0x0c (real onsets read under RADIO_RX_CARRIER_RSSI_HI there 130 times in 213). Counted, the
 * lone 0x0c held a press made just after the radio's own hop: "Channel busy", the busy tone and a backoff, ~1 s late
 * (2 of ~60 bench presses, both at the sender's own idle hop). Stock's Busy Lock is busy only on the baseband's decoded
 * call (its field-1 call state), never on a carrier event. So: carrier evidence counts
 * unless its latest source is a 0x0c nothing has followed yet (a 0x10, an RSSI over the threshold, SLOT_FOUND / an LC
 * or a delivery each re-stamps it), and the open transaction only once SLOT_FOUND has promoted it (state 1 is the
 * onset, which the carrier term covers once confirmed); the transaction term is bounded (above). The cost: no hold in
 * a real onset's first ~119 ms (0x0c to 0x10), as stock. radio_rx_busy() keeps the lone 0x0c and stays unbounded for
 * its other readers (the baseband re-arm guards, check_enc_shadows: a re-arm must never restart the baseband under a
 * received call or data over; the dwell-edge wait; the burst-FH home; pairing), which defer without a notice and
 * never run outside DMR; the background bracket reads radio_rx_trans_open(), state 1 included. */
static int radio_carrier_confirmed(void){ return radio_carrier_recent() && !(g_svc_csrc == 1u && g_svc_ccode == 0x0Cu); }
static int radio_rx_busy_press(void){ return radio_rx_call_active() || radio_carrier_confirmed() || radio_rx_trans_busy(); }
/* The RX FSM has a received call open, voice or data: g_dmr_rxtrans is promoted at the baseband's 0x0c/0x10 and at
 * SLOT_FOUND and closed at the 0x0d/0x08/0x11 teardown (and by our own key), inside dmr_rx_tick().
 * radio_rx_call_active() cannot see a data call (no AMBE delivery ever stamps it); this can. Its user is the key
 * bracket (ctlb_key_begin, ctl_burst_tx.inc.c). */
static int radio_rx_trans_open(void){ return g_dmr_rxtrans != 0u; }
/* Which open transaction: its open stamp (both promotion sites). The background bracket's hold belongs to one
 * transaction, not to whatever is open the next time a keyer asks (ctl_burst_tx.inc.c ctlb_key_begin). */
static uint32_t radio_rx_trans_opened_ms(void){ return g_dmr_rxtrans_ms; }
static uint32_t g_svc_reenter_covered;   /* carrier sessions latched as covered by a re-arm inside the cooldown */
static uint8_t  g_svc_reasserted   = 0;  /* the per-call baseband re-assert fired for the current carrier session?
                                          * (reset when the carrier drops); see the re-enter block */
/* 0 ran · 1 sctcap · 2 tx-active · 3 console-owns · 4 hpi-down · 5 not-armed */

/* RX entry cal-stability verify. A single entry VCO cal sometimes yields a marginal lock that flickers (pllunlk
 * 20-32 on a failing over vs 0 on a passing one, a perfect predictor), which garbles the acquisition window so the
 * whole over decodes 0%. rf_tune does no lock poll (it assumes locked on the first read), and the 100 ms PLL watchdog
 * misses the transient flickers. After the entry retune, poll the PLL across a short window; if it flickers, re-cal
 * (bounded) until it holds stable. RX-service-scoped: called only from radio_rx_service's re-enter, so it never
 * touches the boot arm or the TX key path (a radio whose PLL does not flicker sees flick=0 and nothing happens). Its
 * sole caller holds g_bus (this touches the AT1846S). g_pllwd_tuning brackets the whole thing so the watchdog does not
 * judge the PLL mid-stabilise, set and cleared with no early return between. Counted: recal_flick (entries that saw a
 * flicker), recal_n (re-cals issued), recal_fail (still flickering after the budget: the re-cal cannot fix it). */
#define RX_PLL_VERIFY_READS  24u   /* PLL reads across a ~48 ms stability window (rf_msdelay(2) each) */
#define RX_PLL_VERIFY_RETRY  3u    /* bounded re-cals before giving up */
static uint32_t g_rx_recal_flick = 0;  /* entry verifies that saw the entry lock flicker */
static uint32_t g_rx_recal_n     = 0;  /* re-cals issued to stabilise the entry lock */
static uint32_t g_rx_recal_fail  = 0;  /* still flickering after RX_PLL_VERIFY_RETRY (re-cal can't fix it) */
static void rx_pll_verify_recal(void){
    g_pllwd_tuning = 1u;               /* the 100 ms watchdog must not judge the PLL while it is stabilised */
    for(unsigned t = 0; t <= RX_PLL_VERIFY_RETRY; t++){
        unsigned flick = 0;
        for(unsigned i = 0; i < RX_PLL_VERIFY_READS; i++){ if(!rf_pll_locked()) flick++; rf_msdelay(2); }
        if(flick == 0) break;          /* stable — done */
        g_rx_recal_flick++;
        if(t == RX_PLL_VERIFY_RETRY){ g_rx_recal_fail++; break; }   /* budget spent, give up */
        at1846s_vco_cal();             /* re-cal and re-verify */
        g_rx_recal_n++;
    }
    g_pllwd_tuning = 0u;
    pllwd_retune_hold();               /* stock's post-disturbance backoff for the final lock */
}

/* The gates re-read under the bus by the takeover edge (site 1): true = the radio moved while waiting (an over, a
 * capture, a mode change); the bus is released and the next pass re-baselines. A helper so the edge stays brace-free
 * for check_rx_ctx / check_ui_console_parity, which read it as one block. */
static int svc_moved_unlock(void){
    if(g_tx_active || g_sctcap || g_mode != MODE_DMR || !g_mode_armed){ k_mutex_unlock(&g_bus); g_svc_ev_live = 0u; return 1; }
    return 0;
}
static int radio_rx_service(void){
    /* svcprof: time spent away in t_service since the last window ended inside a live call */
    if(g_svcprof_gap_live){ svcprof_put(SVP_GAP, g_svcprof_exit); g_svcprof_gap_live = 0; }
    /* ── bus-safety gates ONLY: in these states the radio must not touch the RFIC at all ────── */
    if(g_sctcap)        { g_radio_svc_why = 1; g_svc_ev_live = 0u; dmr_rxt_ev_rebase(); return 0; }   /* capture */
    if(g_tx_active)     { g_radio_svc_why = 2; g_svc_ev_live = 0u; return 0; }   /* transmitting — the TX path owns the radio */
    if(!g_hpi_ready)    { g_radio_svc_why = 4; g_svc_ev_live = 0u; dmr_rxt_ev_rebase(); return 0; }   /* re-baseline */

    /* Publish the RSSI in every state where the bus is safe: ui_tick() does not read 0x1B itself (that read would be a
     * g_bus deadlock risk), so the signal bar shows only what the radio publishes. The publish belongs above the
     * ownership/mode gates, which are about who drives the RX loop, not about whether the GUI may be told what the
     * signal is; placed any narrower, the meter freezes. */
    { uint16_t r; k_mutex_lock(&g_bus); r = at1846_read(0x1B); k_mutex_unlock(&g_bus);
      radio_rssi_publish(r, 2u); }                     /* publish + meter step + the sampling trace */
    g_radio_rssi_ms = k_ticks;

    /* ── ownership / mode gates: who drives the RX loop ──────────────────────────────────────── */
    /* Nothing but this service receives: a console listen watches this loop run. */
    if(g_mode != MODE_DMR || !g_mode_armed){ g_radio_svc_why = 5; g_radio_rx_ready = 0; g_svc_ev_live = 0u; return 0; }
    /* Arm the crypto here too: this edge is the service's equivalent of the console listen's prologue, the moment this
     * path takes over a freshly armed receiver; without it the front panel decrypts with seed=NULL (see
     * dmr_rx_crypto_arm). No dmr_drv_enter() here: entering DMR at takeover measured no benefit (slot_found +0,
     * delivered +0) and costs a ~2 s g_bus hold and a vocoder reload (the entry's two VOCODER_SEL writes: 799 + 772 ms)
     * on every takeover (R-R7). */
    if(!g_radio_rx_ready){
                           /* the crypto reset runs under the same hold: it resets g_lcpi, the LC census and the
                            * CALL_SLOT latch, which the console thread's drains fill under g_bus, so unlocked it
                            * races a drain half-way through writing them (sites 2 and 3 hold it too) */
                           k_mutex_lock(&g_bus);
                           /* the gates again, under the bus, as sites 2 and 3 do: the lock can wait behind a whole
                            * over or mode change, and the reset would then wipe a reply's PI the re-arm drains parsed
                            * */
#ifndef SVC_FAULT_SITE1_NO_RECHECK     /* R-C3 */
                           if(svc_moved_unlock()) return 0;
#endif
                           /* counted after the re-check: an arm the re-check abandons is no arm */
                           if(radio_rx_call_active()) g_rxready_arm_live++;   /* a crypto reset inside a live call */
                           g_rxready_arm_n++;
                           dmr_rx_state_reset();
                           g_crypto_arm_site = 1; dmr_rx_crypto_arm(); k_mutex_unlock(&g_bus);
                           g_radio_rx_ready = 1; }

    /* Duty cycle: chan_d_recv waits DMR_RX_WAIT_MS = 15 ms for HPI_RDY and returns -1 without touching the bus if it
     * expires, so one tick per 100 ms service period listens 15 ms in every ~119 ms (13%) and an RDY assertion landing
     * in the sleep is never seen. Do not poll fast only once a call is up: a call can come up only if the loop polls
     * fast enough to see its first burst. So the service window is filled with back-to-back ticks (the ready-wait
     * paces them), and stays longer while a call is running; the outer t_service cadence stays ~100 ms so its other
     * polls keep their design rate (see the note there). */
    uint32_t t0 = k_ticks;
    /* The bus is taken per tick, not across the window: the service delivers ~98% on the per-tick lock.
     * The service's NEW_EVENT cursor is radio state, not pass state: re-baselined on every pass, every event that
     * lands between passes (while t_service runs its other polls, or the console holds g_bus) would be skipped (a
     * 0x0d never counted as a loss, a 0x0c never stamping a carrier). It persists, and is re-baselined only when the
     * service stood off (capture, own TX, not armed for DMR), and only under the bus after the gate re-check (a copy
     * before the first lock swallows events another thread drained in between). The carrier evidence is radio state
     * too (g_svc_carrier_ms), so it survives the ~1/s yield a live call makes; a per-pass reset would clear
     * g_svc_reasserted on every pass and re-fire the full per-call re-arm mid-call whenever the cooldown allowed. */
    for(;;){
        uint32_t _spi = DWT_CYCCNT;                                   /* svcprof: one iteration */
        g_svcprof_live = (uint8_t)radio_rx_call_active();
        /* Re-check the entry gates every pass: this loop releases g_bus between ticks for up to
         * RADIO_RX_CARRIER_CAP_MS, and a console key, mode change or capture taken in that gap must not get RX ticks
         * driven into it. Same codes as the entry gates. */
        if(g_sctcap){ g_radio_svc_why = 1; g_svc_ev_live = 0u; dmr_rxt_ev_rebase(); break; }   /* re-baseline */
        if(g_tx_active){ g_radio_svc_why = 2; g_svc_ev_live = 0u; break; }
        if(g_mode != MODE_DMR || !g_mode_armed){ g_radio_svc_why = 5; g_radio_rx_ready = 0; g_svc_ev_live = 0u; break; }
        g_radio_svc_why = 0; g_radio_svc_ticks++;
        k_mutex_lock(&g_bus);
        /* ...and again under the bus: the lock can be a wait behind another thread's whole over, which ends with the
         * radio disarmed (tx_key); the gates read above describe the radio before that wait. */
        if(g_tx_active || g_sctcap || g_mode != MODE_DMR || !g_mode_armed){
            k_mutex_unlock(&g_bus);
            g_svc_ev_live = 0u;
            g_radio_svc_why = g_sctcap ? 1 : (g_tx_active ? 2 : 5);
            if(g_radio_svc_why == 5) g_radio_rx_ready = 0;
            break;
        }
        /* The cursor re-baselines under the bus too: the pass-start state is read before a lock that can be a wait
         * behind a whole over; the over's un-key clears g_svc_ev_live, and without this the pass would replay the
         * over's own 0x0c/0x10 as a received carrier (a full re-arm with no call). */
#ifndef SVC_FAULT_BLOCKED_PASS_REPLAYS     /* R-C3 */
        if(!g_svc_ev_live){ g_svc_ev_seen = g_cd_ev_n; g_svc_ev_live = 1u; dmr_rxt_ev_rebase(); }   /* the tick's cursor WITH it, under the bus */
#endif
        { uint32_t _spt = DWT_CYCCNT; dmr_rx_tick(); svcprof_add(SVP_TICK, _spt); }
        k_mutex_unlock(&g_bus);
        wdt_kick();
        /* Gate the amp at the service's rate: the DMR amp gate (squelch_poll's DMR branch: PA7/PE0 from
         * radio_rx_call_active()) driven only from the rtos idle runs ~1/s mid-call (a live call holds this loop) and
         * clips the first second of every over. The DMR branch is GPIO-only (no bus I/O); the g_mode test keeps the
         * analog branch, which reads the AT1846S, off this unlocked path. */
        if(g_squelch && g_mode == MODE_DMR) squelch_poll();
        /* Carrier-present evidence, authoritative first: the baseband signalled a NEW_EVENT (0x0c carrier / slot, no
         * threshold), else live RSSI is elevated (the dense per-tick fallback). g_radio_rssi is refreshed by
         * dmr_rx_tick every 10 ms, so it is current here. */
        uint8_t rssi_hi = (uint8_t)(g_radio_rssi >> 8);
        if(rssi_hi > g_svc_rssi_loop_hi) g_svc_rssi_loop_hi = rssi_hi;   /* peak RSSI the service loop saw */
        /* A loss event is not carrier evidence. The baseband's loss codes (0x08 sync lost, 0x0d carrier lost, 0x11 its
         * slot-2 twin; CT3258 §1.2.16) end a call (dmr_rx_tick), but counted as evidence, the 0x0d that ends a call
         * could start a carrier session when it lands after the 300 ms hold has lapsed: the full per-call re-arm
         * (armtail + FSM reset + crypto re-arm) would fire with no call on the air, wiping the post-over g_vrx/PI
         * counters and re-driving the baseband for nothing. g_svc_lossev_rearm counts the loss events that would have
         * fired that re-arm (latch clear, no fresh evidence). */
        if(g_cd_ev_n != g_svc_ev_seen){
            while(g_cd_ev_n != g_svc_ev_seen){   /* each, in order */
                const uint8_t ev = cd_ev_take(&g_svc_ev_seen);
                if(ev == 0x08u || ev == 0x0Du || ev == 0x11u){
                    g_svc_lossev++;
                    if(!g_svc_reasserted && !(g_svc_carrier_ms && (uint32_t)(k_ticks - g_svc_carrier_ms) < RADIO_RX_CARRIER_HOLD_MS))
                        g_svc_lossev_rearm++;
                } else { g_svc_carrier_ms = k_ticks ? k_ticks : 1u; g_svc_carrier_arm++; g_svc_csrc = 1; g_svc_ccode = ev; }
                /* the torn onset is decided in dmr_rx_tick's event loop (the teardown's own cursor), not here */
            }
        }
        else if(rssi_hi >= RADIO_RX_CARRIER_RSSI_HI){ g_svc_carrier_ms = k_ticks ? k_ticks : 1u; g_svc_carrier_arm++; g_svc_csrc = 2; }
        /* A CHAN_D delivery is carrier evidence. At a realistic link level the RSSI high byte peaks ~0x5a and dips
         * under RADIO_RX_CARRIER_RSSI_HI (0x48) mid-call, and NEW_EVENTs are rare mid-call, so the evidence would lapse
         * > 300 ms, g_svc_reasserted clear, and the full per-call re-arm (armtail + FSM reset + crypto re-arm) re-fire
         * mid-call (some overs at 64-74% vs 97-98% for the rest). A delivery lands every 60 ms for the whole call, far
         * inside the hold, so the latch stays set for the call and still clears ~300 ms after the last delivery (the
         * call end): the same delivery-recency truth radio_rx_call_active() gives the audio gate. The hold is measured
         * from the delivery's own stamp, not from this pass. */
        if(g_radio_dlv_ms && (int32_t)(g_radio_dlv_ms - g_svc_carrier_ms) > 0){ g_svc_carrier_ms = g_radio_dlv_ms; g_svc_csrc = 3; }
        /* ...and so are the baseband's frame sync (SLOT_FOUND) and every LC burst on our slot (the voice header, the
         * PI): they are all that arrives between the call's last NEW_EVENT and its first delivery (264-374 ms, over the
         * 300 ms hold in 5 of 8 calls), and a covered call that lapsed there would be re-armed mid-call at its first
         * delivery once the cooldown ran out (the PI's v3 clock wiped; a burst-FH receiver never acquires). See
         * radio_rx_sync_note. */
#ifndef SVC_FAULT_SYNC_NOT_EVIDENCE     /* R-C3: check_terminator_rx fails */
        if(g_rx_sync_ms && (int32_t)(g_rx_sync_ms - g_svc_carrier_ms) > 0){ g_svc_carrier_ms = g_rx_sync_ms; g_svc_csrc = 4; }
#endif
        uint8_t carrier_now = g_svc_carrier_ms && (uint32_t)(k_ticks - g_svc_carrier_ms) < RADIO_RX_CARRIER_HOLD_MS;
        /* Fresh enter while a carrier is present. The console calls DMR_DRIVER.enter() fresh before every listen; the
         * service's enter ran once at boot (boot_arm_service) and is minutes stale by call time, so a carrier is
         * detected (0x0c) but never frame-syncs. Re-assert the baseband's DMR-RX config as the console does
         * (hw_gate_forget() + the arm tail forces HUNT (0x1a=82) / CC (0x77) / relay past the dirty-field suppression
         * that otherwise drops them on a re-entry). Gated (cooldown + a per-carrier-session latch) so it fires about
         * once per call.
         * A pause is not a call end: the baseband says when a call ends. A latch cleared on any 300 ms lapse in carrier
         * evidence makes the next delivery after a mid-call pause (a weak spot, a real fade) look like a new call: the
         * full per-call re-arm fires inside the call (armtail: HUNT, sync dropped ~420 ms; FSM reset; crypto re-arm),
         * and v3 cannot re-anchor without the call-start PI, so the rest of the over is muted. The call state is the
         * baseband's, as stock keeps it: stock's call flag is set on NEW_EVENT 0x0c/0x10 and cleared only by the loss
         * events 0x0d / 0x08 / 0x11. So while no loss event has ended the call, a lapse keeps the latch; only a loss
         * event, or RADIO_RX_CALL_GONE_MS with no evidence at all (so a call the baseband never closes cannot wedge the
         * latch), clears it. Do not gate this on g_dmr_rxtrans: the onset re-arm itself calls dmr_rx_state_reset(), so
         * rxtrans reads 0 for the rest of the call. */
        /* The new call's crypto arm is paid on its own onset. A 0x0d teardown marks it owed (g_rx_call_torn); the full
         * re-arm pays it, and so does this when the session was covered by the cooldown or never dropped the latch at
         * all (back-to-back calls inside the 300 ms carrier hold): the first carrier event after the teardown is that
         * new call (a covered session sets the flag in the chain below and pays on the next pass, before any arm tail:
         * check_rx_ctx rule 4). State only, no wire byte; under the bus like the onset re-arm. */
        if(!g_rx_call_torn) g_svc_torn_onset = 0u;
        else if(g_svc_torn_onset && g_svc_reasserted && carrier_now){
            k_mutex_lock(&g_bus);
            /* the re-check: the lock can be a wait behind an over / mode change / baseband reset, and then the call it
             * was for is gone: keep the debt, arm nothing */
            if(!(g_tx_active || g_sctcap || g_mode != MODE_DMR || !g_mode_armed || !sct_in_dmr_valid())){
#ifndef SVC_FAULT_TORN_UNPAID     /* R-C3 */
                if(g_rx_call_torn){ g_crypto_arm_site = 3; dmr_rx_crypto_arm(); }   /* the crypto only: the SCT is mid-call, its FSM state stays */
#endif
                g_svc_torn_onset = 0u;
                /* the paid session is a new call: it anchors the pause bridge as the other two session starts do (the
                 * previous call's 0x0d moved the loss count, so the bridge could never fire for it otherwise) */
#ifndef SVC_FAULT_PAID_NO_ANCHOR     /* R-C3 */
                g_svc_lossev_at_rearm = g_rx_lossev_end; g_svc_session_ms = k_ticks ? k_ticks : 1u;
#endif
            }
            k_mutex_unlock(&g_bus);
        }
        if(!carrier_now){
            /* The bridge holds the latch through a lapse only for a call that has delivered since its own onset re-arm
             * (an idle false 0x0c, which the baseband often never closes with a 0x0d, delivers nothing and clears after
             * the normal hold, so a real call arriving in that window still gets its onset arm; each call needs one),
             * or for a self-decoded call (Clear RX = Stock: no deliveries; its evidence is the baseband's own audio
             * trigger, 0x10 / a voice LC: g_rx_sd_call, which an idle false 0x0c never sets). The call is up until a
             * loss event that ends it (g_rx_lossev_end, counted by the tick in ring order; a 0x08/0x11 the slot-lost
             * re-hunt keeps the call through is not one), not while the last code is 0x0c/0x10 (the baseband reports
             * other codes mid-call). Stock clears its flag on 0x08 too, then re-keys its OFB from the next superframe's
             * MI; this CTR needs the clock the re-hunt kept (R-P5), so the bridge holds. */
            if(g_svc_reasserted && g_rx_lossev_end == g_svc_lossev_at_rearm && g_svc_carrier_ms &&
               ((g_radio_dlv_ms && g_svc_session_ms && (int32_t)(g_radio_dlv_ms - g_svc_session_ms) > 0) || g_rx_sd_call) &&   /* this session's deliveries */
               (uint32_t)(k_ticks - g_svc_carrier_ms) < RADIO_RX_CALL_GONE_MS){
                if(!g_svc_latch_bridging){ g_svc_latch_bridging = 1; g_svc_latch_bridged++; }   /* the bridge firing */
            } else {
                /* instrument: why the per-call latch is cleared while it was set: no evidence ever (g_svc_carrier_ms
                 * == 0) vs the hold expiring (a real end) */
                if(g_svc_reasserted){ if(!g_svc_carrier_ms) g_svc_latch_clr_fresh++; else g_svc_latch_clr_hold++; }
                g_svc_reasserted = 0;   /* carrier gone -> re-arm the per-call latch */
                g_svc_stale_noted = 0;  /* ...and the skip counter's, on the same edge */
                g_svc_latch_bridging = 0;
            }
        } else g_svc_latch_bridging = 0;
        /* Fire on the carrier session, not on !radio_rx_call_active(): dmr_rx_tick() stamps g_radio_dlv_ms on a
         * delivery, so if the service's first carrier-seeing tick also delivered (AMBE already flowing), the call would
         * read active here and the per-call re-assert would be skipped for the whole over, leaving the baseband config
         * decayed and the over's delivery corrupt. The new-call signal is the carrier session: fire once per carrier
         * appearance (the g_svc_reasserted latch, reset above when the carrier drops), whether or not the first tick
         * already delivered. The latch (once per session) + the cooldown keep it from re-firing mid-call. */
        /* Only top up an arm the chip still holds: this is the per-call arm tail, not an entry. After a baseband reset
         * it would fire at a chip in its boot loader (8-9 echo waits over a dry FIFO, 200 ms each); when the lifetime
         * has moved on, the generation guard in boot_arm_service() owns recovery (reload + full entry), and the skip is
         * counted once per skipped call (this branch is taken on every iteration until the carrier goes). */
        if(carrier_now && !g_svc_reasserted && !sct_in_dmr_valid()){
            if(!g_svc_stale_noted){ g_svc_stale_noted = 1; g_svc_rearm_stale++; }
        } else
        /* A stale decrypt gate is not held by the cooldown: g_enc_on moves without an arm (a call's VOICE_START/STOP,
         * the operator setter), and the gate (g_arm_ctx.enc) only follows at the next arm. The cooldown stops re-entry
         * churn inside one call; a private call's first reply over lands well inside it, and would play as the wrong
         * kind of audio. When the gate and the setting disagree the onset re-arm (the fast tail, R-R7) fires
         * regardless. A carrier session the cooldown blocks is covered, not postponed: the re-arm that started the
         * cooldown already configured this receiver, so the session is latched and counted. Left clear, the full re-arm
         * would fire ~2 s into a call that arrived within 3 s of an idle false 0x0c, and v3 cannot re-anchor without
         * the call-start PI (the rest of the over muted). */
        if(carrier_now && !g_svc_reasserted && g_svc_reenter_ms
           && (uint32_t)(k_ticks - g_svc_reenter_ms) < RADIO_RX_REENTER_COOLDOWN_MS
           && !dmr_rx_arm_stale((uint8_t)(g_enc_on ? 1u : 0u))){   /* the arm matches encryption AND Clear RX */
#ifndef SVC_FAULT_COOLDOWN_POSTPONES     /* R-C3 */
            g_svc_reasserted = 1; g_svc_reenter_covered++;
#endif
            /* the covered session is this call's anchor for the pause bridge: without it any loss event since the
             * cooldown's re-arm (the previous call's 0x0d) disables the bridge, and a > 300 ms pause in this call
             * clears the latch and lets the full re-arm fire mid-call once the cooldown runs out */
#ifndef SVC_FAULT_COVERED_NO_ANCHOR     /* R-C3 */
            g_svc_lossev_at_rearm = g_rx_lossev_end;
#endif
            /* ...and this session's start: otherwise the bridge counts the previous call's deliveries
             * (after the cooldown's re-arm) as this session's, so an idle false 0x0c holds the latch 3 s and a real
             * call gets no arm */
#ifndef SVC_FAULT_SESSION_PREV_CALL     /* R-C3 */
            g_svc_session_ms = k_ticks ? k_ticks : 1u;
#endif
            /* covered is not a new crypto session when a call ended since the cooldown's re-arm (paid below) */
            if(g_rx_call_torn) g_svc_torn_onset = 1u;
        } else
        /* One chain: stale-lifetime skip, else covered, else the full re-arm (as separate statements, a stale lifetime
         * would lock g_bus on every pass, find `moved` and count rearm-moved, losing the one-count-per-call property).
         * */
        if(carrier_now && !g_svc_reasserted &&
           (!g_svc_reenter_ms || (uint32_t)(k_ticks - g_svc_reenter_ms) >= RADIO_RX_REENTER_COOLDOWN_MS
            || dmr_rx_arm_stale((uint8_t)(g_enc_on ? 1u : 0u))   /* encryption OR Clear RX changed */
           )){
            g_svc_reasserted = 1;
            k_mutex_lock(&g_bus);
            /* Re-check under the bus: the decision to re-arm was taken outside g_bus, and the lock can be a wait behind
             * a whole console command (an over, which ends with its own re-arm; a mode change; a baseband capture; a
             * baseband reset). Writing the DMR arm tail into that result would hit a booted-loader baseband, or put a
             * DMR config + HPL unmute into analog. Drop the re-arm; the carrier logic decides again on the next pass.
             * */
            const int moved = (g_tx_active || g_sctcap || g_mode != MODE_DMR || !g_mode_armed || !sct_in_dmr_valid());
            if(!moved){   /* one unlock, after: the crypto arm below is inside the bus region (check_rx_ctx) */
            /* The re-arm's record is written only for a re-arm that happens, and its context is read under the bus:
             * stamped before the lock and the `moved` re-check, a dropped re-arm would still start a cooldown (holding
             * the next real onset up to RADIO_RX_REENTER_COOLDOWN_MS) and move the loss-event anchor, and `ec` (enc,
             * CC, kHz) would be read before a wait that can span a whole console over or a re-tune. */
            if(radio_rx_call_active()) g_svc_rearm_live++;   /* instrument: a re-arm inside a live call */
            /* The clean mid-call measure: g_svc_rearm_live also counts onset re-arms whenever the first delivery
             * beats the re-arm, so it cannot judge a fix (R-P1). A re-arm is the failure's signature only when it
             * lands inside one baseband call that was already delivering: no loss NEW_EVENT (0x0d/0x08/0x11) since the
             * previous re-arm, and a CHAN_D delivery after it. */
            if(g_svc_reenter_ms && g_rx_lossev_end == g_svc_lossev_at_rearm && g_radio_dlv_ms &&
               (int32_t)(g_radio_dlv_ms - g_svc_reenter_ms) > 0) g_svc_rearm_samecall++;
            g_svc_lossev_at_rearm = g_rx_lossev_end;
            { uint8_t i = (uint8_t)(g_svc_ralog_n % SVC_RALOG_N);   /* attribution: what fired this re-arm */
              g_svc_ralog[i].ms = k_ticks; g_svc_ralog[i].src = g_svc_csrc; g_svc_ralog[i].code = g_svc_ccode;
              g_svc_ralog[i].rssi = rssi_hi; g_svc_ralog[i].live = (uint8_t)radio_rx_call_active();
              g_svc_ralog_n++; g_svc_rearm_src[g_svc_csrc < SVC_CSRC_N ? g_svc_csrc : 0u]++; }
            g_svc_reenter_ms = k_ticks ? k_ticks : 1u;
            g_svc_session_ms = g_svc_reenter_ms;
            engine_ctx ec = dmr_rx_ctx(g_cur_khz);   /* the one receive context */
            /* Stock writes nothing at call start: on 0x0c/0x10 it sets its call-active state and, on 0x10 only, runs
             * the audio gate, with no baseband command; it re-hunts (PM=0x82) at the call's end (0x0d, and the
             * slot-lost 0x08/0x11), which dmr_rx_tick does (the 0x0d exit, the slot-lost re-hunt), and the idle
             * CARRIER_READY re-arm is ported. So the arm tail (dmr_rx_armtail(): the codec relays incl. the F_HPL
             * unmute + WORK_MODE / PROCESS_MODE=HUNT / CC / CALL_SLOT / CHAN_D / CARRIER_READY; never the one-time
             * demod front) runs only when the arm is genuinely stale (encryption / Clear RX / CC changed since the last
             * arm, what stock does at a channel entry). Run at every onset, it holds g_bus 48+ ms (rx_pll_verify_recal)
             * 19 ms into an arriving transmission: the baseband re-reports carrier ~140 ms later, and the preambles and
             * data header go undelivered. Every other onset is state only: the FSM reset and the CTR crypto arm (R-P5's
             * deliberate difference). Audio then opens on 0x10 / the voice LC, as stock. `dmr2 stat` onset= shows which
             * onsets ran the tail. hw_gate_forget first so PM=82/CC punch past the redundant-write gate; g_arm_ctx from
             * ec so dmr_s_cc (0x77) sends the current CC. No rf_tune, no demod front. Note: before the idle
             * CARRIER_READY re-arm and the 0x0d exit existed, dropping the onset re-config left the receiver deaf on
             * every over. */
            const int onset_stale = dmr_rx_arm_stale(ec.enc);   /* BEFORE g_arm_ctx takes this context, or it always reads 0 */
            g_arm_ctx.enc = ec.enc; g_arm_ctx.cc = ec.cc; g_arm_ctx.khz = ec.khz;
            /* Reset first, then the tail: the tail's own sends drain the HPI (sct_send's pre-send drain, the echo
             * waits), and every frame they lift is routed, so a call-start PI or voice LC that arrives during the
             * ~30 ms tail is parsed into g_lcpi / the LC census / cdstash; a reset after the tail would wipe it (the
             * call then locks blind). Both resets are state only (no bus I/O), so running them first changes no wire
             * byte; under the bus because the drains that fill the same state run under it. Checked by check_rx_ctx
             * rule 4. */
            dmr_rx_state_reset();          /* fresh FSM for this call, mirroring the console prologue */
            /* Re-arm the voice crypto at call onset, as the console prologue does on every listen: g_vrx would
             * otherwise keep a stale session (nonce / phase) from the prior over, and a new over's fresh nonce fails to
             * re-acquire (an intermittent ~1/4 decode; offline, a fresh receiver decodes every over the stale one
             * dropped). This block fires once per carrier session (g_svc_reasserted), the per-call boundary. No bus
             * I/O: g_vrx / g_lcpi only. */
            g_crypto_arm_site = 2; dmr_rx_crypto_arm();
#ifndef SVC_FAULT_ONSET_TAIL_ALWAYS     /* R-C3: the tail at every onset again -> check_rx_ctx rule 6 FAILS */
            if(onset_stale)
#else
            (void)onset_stale;
#endif
            {
                hw_gate_forget();
                dmr_rx_arm_latch();   /* one latched relay decision for this arm */
                run_table(dmr_rx_armtail());   /* the arm changed: codec relays (incl. F_HPL unmute) + SCT arm */
                dmr_rx_arm_note(0);   /* what this arm did */
                g_rx_hpl_unmuted = 1;          /* the tail re-runs the F_HPL unmute, as the full dmr_rx_enter does */
                rx_pll_verify_recal();         /* stabilise the VCO lock (RX-service-scoped): see the helper */
                g_svc_onset_tail++;
            }
            else g_svc_onset_quiet++;          /* stock's call start: nothing on the wire */
            }
            k_mutex_unlock(&g_bus);
            if(moved){ g_svc_reasserted = 0; g_svc_rearm_moved++; }   /* the carrier logic decides again next pass */
            else {
                g_svc_reenter++;
                t0 = k_ticks;              /* the ~2 s enter must not count against the listen window */
            }
        }
        svcprof_add(SVP_ITER, _spi);                                  /* svcprof: one iteration's total */
        uint32_t el = (uint32_t)(k_ticks - t0);
        if(radio_rx_call_active()){ if(el >= 1000u) break; }   /* live call: stay, yield ~1/s */
        else if(carrier_now){
            if(el >= RADIO_RX_WINDOW_MS) g_svc_carrier_hold++; /* stayed past the 90 ms window */
            if(el >= RADIO_RX_CARRIER_CAP_MS) break;           /* carrier present: stay continuous, bounded */
        }
        else if(el >= RADIO_RX_WINDOW_MS) break;               /* idle: fill the window, then yield */
    }
    g_svcprof_exit = DWT_CYCCNT; g_svcprof_gap_live = g_svcprof_live;   /* svcprof: start of the t_service gap */
    g_svcprof_live = 0;                    /* scope the probes to the service: nothing outside it counts */
    return radio_rx_call_active();
}

/* The walkie caller's stop policy: a PTT press, debounced like the button's (PTT_RELEASE_POLLS samples; the count is
 * file-scope so the walkie zeroes it after every over). It lives on the caller's side of the boundary because it is
 * about a button, not about receiving. Like the button's lockout, a press counts only after a release was seen, so a
 * walkie started with a stuck or held PTT does not key at once: cleared by the walkie at its start (0) and set by
 * the release wait after every over (which has just seen PTT_RELEASE_POLLS released samples). */
static uint8_t g_rx_ptt_n;
static uint8_t g_rx_ptt_armed, g_rx_ptt_rel;
static int rx_stop_on_ptt(void){
#ifndef WALKIE_FAULT_NO_START_RELEASE     /* R-C3 */
    if(!g_rx_ptt_armed){
        if(ptt_pressed()) g_rx_ptt_rel = 0; else if(++g_rx_ptt_rel >= PTT_RELEASE_POLLS){ g_rx_ptt_armed = 1; g_rx_ptt_n = 0; }
        return 0;
    }
#endif
    if(ptt_pressed()){ if(++g_rx_ptt_n >= PTT_RELEASE_POLLS){ g_rx_ptt_n = 0; ptt_t0_stamp(); return 1; } } else g_rx_ptt_n = 0;   /* the PTT timeline's t0 */
    return 0;
}

/* The console listen is a view onto the service: one receive loop (R-U1). The background service (radio_rx_service)
 * is the only thing that calls dmr_rx_tick(), so a bench number taken through `dmr2 rx` describes the loop the
 * operator runs. A listen:
 *   · begin (bus held): baselines + the per-listen report counters (the recipes read them per listen). It does not
 *     arm the baseband, arm crypto or reset the tick's state: the service owns all three at its per-call boundary,
 *     exactly as for the button. Counters the service itself uses as evidence (g_cd_ev_n: the carrier detector) are
 *     baselined, never zeroed: zeroing one under a live pass reads as a fresh NEW_EVENT and would fire a per-call
 *     re-arm with no call on the air.
 *   · wait: releases g_bus (dispatch() holds it, single depth: the bus_yield() convention) and sleeps, checking
 *     abort / hold / the caller's stop predicate and doing the console's own housekeeping under a brief lock.
 *     t_service runs its whole poll set meanwhile.
 *   · end (bus re-held): the same epilogue report, byte-identical (check_recipe_parsers pins it).
 * The caller decides arming (ensure DMR armed) and what happens after; the listen itself touches no device. */
static void dmr_listen(const engine_ctx *c){
    uint32_t ctl7f0 = g_ctl_7f;                            /* SLOT_FOUND baseline for the on-LCD count */
    /* Baseline the other inbound control counters too (deltas, not resets: sct_drain_frames routes them outside the
     * listen as well, so a delta is the honest per-listen figure, as ctl7f0 above):
     *   0x1b NEW_EVENT   rx-events is printed from a different counter (g_cd_ev_n); printing both shows a
     *                    disagreement
     *   0x1e enc/BER     the source of fa56: the count separates "never arrived" from "arrived and was not latched"
     *   0x27 CALL_MATCH, 0x76 DMR_FLC: counted so arrival is evidence, not assumption */
    uint32_t ctl1b0 = g_ctl_1b, ctl1e0 = g_ctl_1e, ctl270 = g_ctl_27, ctl760 = g_ctl_76;
    /* No screen takeover: the radio never paints the glass. The live screen renders delivered / decoded / muted% and
     * the RX indicator from published state, so it is the status surface; a notification says the listen began. */
    ui_notify(UI_INFO, "DMR RX LISTENING");
    g_dmr_rxdlv = g_dmr_rxdec = 0;   /* per-listen report counters. g_dmr_rxtrans is the service's: it is reset by
                                      * dmr_rx_state_reset() at the service's own arm/call edges (a listen resets no
                                      * tick state: see the header note) */
    g_pk_sf=g_pk_exact=g_pk_drop=g_pk_dup=g_pk_reorder=g_pk_foreign=g_pk_byteerr=0; g_pk_have=0; g_pk_dumpn=0;  /* per-listen transport probe */
    g_pk_kp_sf=g_pk_kp_ok=g_pk_kp_bytes=0; for(int _i=0;_i<5;_i++) g_pk_kp_pos[_i]=0;   /* per-listen decrypt correctness */
    g_pk_kp_dumpn=0;   /* per-listen raw-byte-diff capture */
    g_pk_kp_ir=0; for(int _i=0;_i<2;_i++){ for(int _b=0;_b<8;_b++) g_pk_kp_bit[_i][_b]=0; for(int _p=0;_p<9;_p++) g_pk_kp_hist[_i][_p]=0; }   /* per-listen bit-error accumulators */
    g_dmr_rxt0 = k_ticks; g_dmr_rxttfd = 0; g_dmr_rxlast = 0;   /* acquisition stopwatch starts with the listen */
    /* The listen does not re-baseline g_rx_slot_base: it is the tick's state, and a SLOT_FOUND already routed for a
     * promoted call would be lost (no PM=0x02, no delivery). The per-listen count uses ctl7f0. */
    g_dmr_rxreinj = 0;   /* the report's count only: the decouple ring is the service's live state */
    uint32_t naks0 = g_sct_naks;          /* baseline: NAKs raised during THIS listen only */
    uint32_t lcgen0 = g_lc77_gen;         /* the census generation this listen started on */
    for(int i = 0; i < EV_HIST_N; i++) g_ev_hist[i] = 0;      /* fresh NEW_EVENT census for THIS listen */
    g_ev_other = 0; g_ev_other_code = 0;
    uint16_t cdev0 = g_cd_ev_n;   /* baseline, not zero: the service's carrier detector differences it */
    g_cd_0c_first_ms = 0;
    /* no dmr_rx_crypto_arm() here: the service arms crypto at each call's onset; a constant bootstrap nonce per
     * listen is something the product path never does */
    g_fh_hops = 0; g_fh_us = 0; g_fh_last_khz = 0; g_fh_trail_n = 0;   /* g_fh_last_ctr is hop state: the service's */
    g_fh_nolock = 0; g_fh_lock_us_max = 0; g_fh_lock_us = 0; g_fh_nolock_from = g_fh_nolock_to = 0; g_fh_nolock_land = 0;
    g_fh_bandrej = 0; g_fh_apc_us = 0;   /* per call, like every counter here */
    g_fh_xband = 0; g_fh_xband_fail = 0; g_fh_xband_us_max = 0;   /* per call */
    g_fh_reacq_t0 = g_fh_reacq_sum = g_fh_reacq_max = g_fh_reacq_n = 0;
    g_fh_rssi_on = g_fh_rssi_now = 0; g_fh_rtc0 = rtc_read();
    for(unsigned i = 0; i < FH_DK_N; i++){ g_fh_dk_khz[i] = 0; g_fh_dk_n[i] = 0; } g_fh_dk_other = 0;   /* per listen */
    g_rx_win_t0 = DWT_CYCCNT;                   /* listen-window stamp for the SCT event-reader logs   */
    uint32_t beat = DWT_CYCCNT, last = beat, elapsed = 0;   /* wrap-safe elapsed (DWT wraps at 35.8s) */
    /* The service receives; the listen waits. Without the RTOS there is no t_service and so no receiver at all: say so
     * rather than listen to nothing (the RTOS auto-starts every boot). */
    if(!k_started){ puts_("  Warning: no RX service (RTOS not running) — nothing can receive\n"); }
    g_radio_cmd_owns = 1;          /* keeps boot-arm + bandplan keying off the radio; the RX service ignores it */
    k_mutex_unlock(&g_bus);        /* dispatch()'s whole-command hold, single depth (bus_yield's convention) */
    for(;;){
        if(io_abort_requested()) break;
        if(elapsed_ms_step(&last, &elapsed) >= c->hold_ms) break;
        /* the CALLER's stop policy, injected. What the predicate watches (a PTT press, a timer, a
         * console byte) is the caller's business and is invisible here. g_dmr_ptt_hit still tells the
         * caller that its predicate — not the hold timeout — ended the listen. */
        if(g_rx_stop_fn && g_rx_stop_fn()){ g_dmr_ptt_hit = 1; break; }
        /* Only the console's housekeeping stays here: dmr_rx_tick() and the pairing joiner hooks run in
         * radio_rx_service() (they belong to any reception, not to a console listen), and with the bus released
         * t_service runs its own polls (bus_yield, hw_volume_poll) at their design rate. The progress dot only: the
         * panel is t_ui's (painting here while holding g_bus would stall the RX service a frame at a time). */
        if((uint32_t)((DWT_CYCCNT - beat) / CYCLES_PER_MS) >= 1000u){ beat = DWT_CYCCNT; putc_('.'); }
        bl_rx_service();                       /* the same received-call wake as the idle tick */
        k_mutex_lock(&g_bus); bl_service(); k_mutex_unlock(&g_bus);
        /* ...and the control-exchange jobs and the control-message delivery, for the same reason and on the same
         * thread as the idle tick (a joiner sitting in a bench data listen must still air its pairing reply). No bus:
         * RAM + crypto + handlers. Deliver first: with xch_service ahead of it, a pass after a stall would air the next
         * try (a new nonce) or give up before the parked reply was read, and the reply that arrived would then be
         * refused. */
        if(ctlb_service()) (void)ctlm_deliver();
        /* The ARQ's other caller (the idle tick is the first): a bench data listen must be able to ACK inside the
         * sender's 7.5 s retry window, and the idle tick does not run during a command. It takes g_bus itself
         * (ctlb_key_begin), which this loop has released. After the pump, as the idle tick: ahead of it, a last try's
         * timer could expire with the ACK already parked in the stash (a give-up, and a pairing undo, for a message
         * that was delivered). */
        ctlb_arq_service();
        xch_service();
        pair_service();   /* and the pairing's finish (its re-replies, its deadlines, its save), for the same reason */
        wdt_kick();
        if(k_started) k_delay(5);  /* the service is receiving; this thread only watches the clock */
    }
    k_mutex_lock(&g_bus);          /* re-take dispatch()'s hold before the report and the caller's next step */
    g_radio_cmd_owns = 0;
    g_dmr_rxms = elapsed;
    /* NEW_EVENT census: where in the sync progression the baseband stalls. Names per the SCT3258 spec: 0x0C carrier
     * detected, 0x05 voice sync, 0x04 data sync, 0x01 FEC error, 0x08/0x11 slot 1/2. Both the SLOT_FOUND count (the
     * LCD's SLOT row: field 0x7f, a control field routed by sct_inbound_ctrl, which never bumps g_cd_ev_n) and the
     * NEW_EVENT codes are printed, so a control-field signal is never mistaken for silence. The baseband's answer is
     * reported too (R-C1): without the NAK count, "sent" is not "worked", and a wholesale rejection looks identical to
     * an accepted but ineffective command. */
    puts_("\n  sct-naks="); putdec(g_sct_naks - naks0);
    puts_(" last-ec=0x");    puthex(g_sct_last_ec, 2);
    puts_(" polls=");        putdec(g_rxt_polls);
    puts_(" rssi=");         puthex(g_radio_rssi, 4);
    puts_(" fa56=");         if(g_dmr_fa56_seen) puthex(g_dmr_fa56, 2); else puts_("UNSEEN");
    puts_(" slot-found="); putdec(g_ctl_7f - ctl7f0);
    /* The SLOT_FOUND byte, decoded (CT3258 Table 1-172). Bit 6 is SLOT VERIFY: per §1.2.81's CACH-verify scheme the
     * baseband reports every CACH it finds without the verified flag until it has seen N good ones (N = bits 7-4 of
     * DMR_CALL_OPTION byte 2). Printing it makes "slot-found=1, delivered=0" testable. */
    { uint8_t v = g_ctl_7f_v;
      puts_(" slotf-byte=0x"); puthex(v, 2);
      puts_(v & 0x80u ? " BS-sync" : " MS-sync");
      puts_(" verified="); putdec((v >> 6) & 1u);
      puts_(" invert=");   putdec((v >> 5) & 1u);
      puts_(" AT=");       putdec((v >> 3) & 1u);
      puts_(" TC=");       putdec((v >> 2) & 1u);
      puts_(" lcss=");     putdec(v & 3u); }
    puts_(" rx-events="); putdec((uint16_t)(g_cd_ev_n - cdev0)); puts_(" last=0x"); puthex(g_cd_last_ev, 2);
    puts_(" 0c(carrier)="); putdec(g_ev_hist[0x0c]);
    puts_(" 05(vsync)=");   putdec(g_ev_hist[0x05]);
    puts_(" 04(dsync)=");   putdec(g_ev_hist[0x04]);
    puts_(" 01(fec)=");     putdec(g_ev_hist[0x01]);
    puts_(" trans=");       putdec(g_dmr_rxtrans);
    puts_(" t0c=");         putdec(g_cd_0c_first_ms); puts_("ms\n");
    /* The inbound type census: does the baseband send voice records at all? Stock's delivering call is 552 x type
     * 0x20 field 0x01 (inbound AMBE) + 298 x type 0x00 (the re-inject). If t20 counts records while rx-delivered stays
     * 0, the baseband is delivering and the acceptance drops them: a different bug from "the baseband sends nothing".
     * A counter nothing reads is not an instrument. */
    puts_("  ftype: 00="); putdec(g_ftype_hist[0]);
    puts_(" 05=");         putdec(g_ftype_hist[1]);
    puts_(" 20=");         putdec(g_ftype_hist[2]);   /* <- inbound CHAN_D voice/AMBE */
    puts_(" 30=");         putdec(g_ftype_hist[3]);   /* <- LC / SLOT_FOUND / NEW_EVENT */
    puts_(" 35=");         putdec(g_ftype_hist[4]);
    puts_(" other=");      putdec(g_ftype_hist[5]);
    puts_("   (stock's delivering call: 552x t20 inbound AMBE)\n");
    /* The CHAN_D receive path's readout, to say which loss it is:
     *   framed-relay > 0          -> the relay branch accepted frames and the loss is downstream of it
     *   framed-relay = 0, req > 0 -> the records are the baseband's empty acks (payload[0] not 0x1b/0x24), i.e. no
     *                                voice was sent
     *   trunc / undrained > 0     -> the parser is damaging the frames
     * Stock's delivering call splits 276 voice (len=35) + 276 acks (len=8), paired because each ack answers an MCU
     * re-injection; on a call that re-injects nothing, a large `req` with framed-relay=0 means something else. */
    puts_("  cd: framed-relay="); putdec(g_cd_framed_relay);
    puts_(" hdrless-relay=");     putdec(g_cd_hdrless_relay);
    puts_(" req(cap6)=");         putdec(g_cdreq_n);   /* CDREQ_N=6: 6 means saturated, not six */
    puts_(" stash=");             putdec(g_cd_from_stash);
    puts_(" stash-ovf=");         putdec(g_cdstash_ovf);   /* a relay record the stash could not hold */
    puts_(" trunc=");             putdec(g_cd_trunc);
    puts_(" undrained=");         putdec(g_cd_undrained);
    puts_(" live-bytes=");        putdec(g_cd_live_bytes);
    /* How short, not just how many: shortb is the total bytes missing across the truncated frames, so shortb/trunc
     * says whether one byte per frame is lost (a framing/pad off-by-one) or most of the payload (a length/limit
     * fault). paylen is the last payload[0] the baseband sent: 0x1b (27) and 0x24 (36) are stock's voice sizes,
     * anything else is a request/ack. */
    puts_(" shortb=");            putdec(g_cd_shortb);
    puts_(" last-paylen=0x");     puthex(g_cd_paylen & 0xFFu, 2); putc_('\n');
    /* the DISTRIBUTION of payload[0] over the relay class — what `last-paylen` and the capped `req`
     * sampler cannot say. Stock's voice sizes are 0x1b(27) and 0x24(36). */
    puts_("  cd-p0: 1b="); putdec(g_cd_p0_hist[0]);
    puts_(" 24=");         putdec(g_cd_p0_hist[1]);
    puts_(" 30=");         putdec(g_cd_p0_hist[2]);
    puts_(" other=");      putdec(g_cd_p0_hist[3]);
    puts_("   (stock voice = 1b/24; CHAND_FRAME=36 is the copy limit)\n");
    /* The bytes of the non-stock-sized records: g_cdreq captures payload[0] + the first 15 body bytes + LEN16 +
     * arrival time for every record whose payload[0] is neither 0x1b nor 0x24 (e.g. the 0x30, 48-byte records).
     * CT3258 Table 1-6: CHAN_D is "36 bytes per 80 ms, default 36", specified for dPMR; stock's DMR voice is 27, so a
     * 48 is neither and the bytes decide whether it is a real 48-byte vocoder unit or a mis-framing. */
    /* The baseband's command channel: stock's RX call setup is driven by baseband commands (0x14 carries the FSM
     * phase, 0x11 the audio gate); cmd14 > 0 means the baseband is reporting which phase to run. */
    puts_("  sctcmd: 11(gate)="); putdec(g_sctcmd_hist[0]);
    puts_(" 14(fsm-phase)=");     putdec(g_sctcmd_hist[1]);
    puts_(" 1d(mic)=");           putdec(g_sctcmd_hist[2]);
    puts_(" ctl-other=");         putdec(g_ctl_other);
    puts_("\n  ctl: 1b(new-event)="); putdec(g_ctl_1b - ctl1b0);
    puts_(" 1e(enc/BER->fa56)=");      putdec(g_ctl_1e - ctl1e0);
    puts_(" 27(call-match)=");         putdec(g_ctl_27 - ctl270);
    puts_(" 76(dmr-flc)=");            putdec(g_ctl_76 - ctl760);
    puts_(" hdrless=");           putdec(g_cd_hdrless);
    puts_(" sctcmd-hdrless=");    putdec(g_cd_sctcmd); putc_('\n');
    if(g_ctloth_n){
        puts_("  ctl-other fids:");
        for(uint8_t i=0;i<g_ctloth_n;i++){
            puts_(" t"); puthex(g_ctloth_type[i], 2);
            puts_(":"); puthex(g_ctloth_fid[i], 2);
            puts_("="); putdec(g_ctloth_cnt[i]);
            puts_("(p0="); puthex(g_ctloth_p0[i], 2); putc_(')');
        }
        putc_('\n');
    }
    for(uint8_t i=0;i<g_sctcmd_n;i++){
        puts_("  sctcmd["); putdec(i); puts_("] fid=0x"); puthex(g_sctcmd[i][0], 2); puts_(" :");
        for(uint8_t b=1;b<g_sctcmd_len[i];b++){ putc_(' '); puthex(g_sctcmd[i][b], 2); }
        putc_('\n');
    }
    for(uint8_t i=0;i<g_cdreq_n;i++){
        puts_("  cdreq["); putdec(i); puts_("] p0=0x"); puthex(g_cdreq[i][0], 2);
        puts_(" len16="); putdec(g_cdreq_blen[i]);
        puts_(" t="); putdec(g_cdreq_t[i]); puts_("ms :");
        for(uint8_t b=1;b<g_cdreq_len[i];b++){ putc_(' '); puthex(g_cdreq[i][b], 2); }
        putc_('\n');
    }
    dmr_pi_report();
    /* FH report. Both sides hop the same AES sequence, so a held RSSI means they stayed in step and a collapse means
     * they parted; delivery is reported but is not the verdict (the baseband emits CHAN_D at cadence regardless). RSSI
     * is the high byte of 0x1B, in dB.
     * The band-rejection line is outside the `if(g_fh_hops)` block deliberately: g_fh_hops counts successful hops
     * only, and a plan refusing every hop keeps it at 0, so inside the block the one diagnostic that explains a
     * dead-looking link would be hidden exactly when it is needed. apc_us is the break-before-make drive re-apply,
     * reported apart from hop_us so that number keeps meaning the retune. */
    if(g_fh_bandrej){
        puts_("  FH band: REFUSED "); putdec(g_fh_bandrej);
        puts_(" cross-band hop(s) — keyed with the TDMA slot gate disarmed (no off-slot to retune in).\n"
              "           This radio stayed put.\n");
    }
    /* cross-band hops this call actually made (keyed: rf_xband_keyed in the off-slot; receiving: full retune) */
    if(g_fh_xband || g_fh_xband_fail){
        puts_("  FH cross-band: "); putdec(g_fh_xband); puts_(" hop(s), unlocked="); putdec(g_fh_xband_fail);
        puts_("  last="); putdec(g_fh_xband_us); puts_(" us  worst="); putdec(g_fh_xband_us_max); puts_(" us  tx-modcal="); putdec(g_fh_xband_modcal); putc_('\n');
    }
    /* Between overs on a two-band plan: what the band-change state did (since boot: take it before and after) */
    if(fh_bandmode() == FHB_MODE_OVERS && fh_two_bands()){
        puts_("  FH band-change: overs held="); puts_(g_fh_held == FHB_NONE ? "none" : g_fh_held ? "UHF" : "VHF");
        puts_(" holds="); putdec(g_fh_holds); puts_(" search-flips="); putdec(g_fh_srch_flips); puts_(" (since boot)\n");
    }
    if(g_fh_hops){
        uint8_t on_db = (uint8_t)(g_fh_rssi_on >> 8), now_db = (uint8_t)(g_fh_rssi_now >> 8);
        puts_("  FH-v3: rtc0="); putdec(g_fh_rtc0); puts_(" dwell="); putdec(FH_DWELL_S);
        puts_("s hops="); putdec(g_fh_hops); puts_(" last="); putdec(g_fh_last_khz);
        puts_(" kHz  hop_us="); putdec(g_fh_us);
        puts_("  rssi_dB before="); putdec(on_db); puts_(" while_hopping="); putdec(now_db);
        puts_(" trail="); for(unsigned i = 0; i < g_fh_trail_n; i++){ if(i) putc_(','); putdec(g_fh_trail[i]); }
        puts_(" at="); for(unsigned i = 0; i < g_fh_trail_n; i++){ if(i) putc_(','); putdec(g_fh_trail_ctr[i]); putc_('@'); putdec(g_fh_trail_t[i]); if(!g_fh_trail_lk[i]) putc_('U'); }
        putc_('\n');
        puts_("    PLL: nolock="); putdec(g_fh_nolock); puts_(" of "); putdec(g_fh_hops);
        puts_(" hop(s)  lock_us(worst-locked)="); putdec(g_fh_lock_us_max);   /* timeouts are the nolock count */
        puts_("  apc_us="); putdec(g_fh_apc_us);
        if(g_fh_nolock){ puts_("  of-which-cold-landings="); putdec(g_fh_nolock_land); puts_("  last-unlocked="); putdec(g_fh_nolock_from); puts_("->"); putdec(g_fh_nolock_to); puts_(" kHz"); }
        puts_("  land: cal-free="); putdec(g_fh_land_fast); puts_(" escalated="); putdec(g_fh_land_cal);   /* since boot */
        putc_('\n');
        puts_("    delivered-on (RX's own g_cur_khz):");
        for(unsigned i = 0; i < FH_DK_N && g_fh_dk_n[i]; i++){ putc_(' '); putdec(g_fh_dk_khz[i]); putc_('x'); putdec(g_fh_dk_n[i]); }
        if(g_fh_dk_other){ puts_(" other="); putdec(g_fh_dk_other); }
        puts_("  rtc-now="); putdec(rtc_read()); putc_('\n');
        puts_("    re-acquisition: n="); putdec(g_fh_reacq_n);
        puts_(" mean="); putdec(g_fh_reacq_n ? g_fh_reacq_sum / g_fh_reacq_n : 0u);
        puts_(" ms  worst="); putdec(g_fh_reacq_max); puts_(" ms   (hop itself = ");
        putdec(g_fh_us); puts_(" us)\n");
        if(now_db && on_db && now_db + 20u > on_db)
            puts_("    => LOCKSTEP HELD across the hops — RSSI stayed up, both radios followed the "
                  "same AES-derived sequence.\n");
        else
            puts_("    => WARNING: RSSI fell while hopping: the two sides went OUT OF STEP (or only one hopped). "
                  "That is a SYNC failure, not a hop failure.\n");
    } else if(hop_N()){
        puts_("  FH-v3: no hops fired\n");
    }
    /* The decrypt verdict (self-sync RX): matched = frames released aligned; muted = held by the emit gate (head of
     * call + any slip, never re-injected as ciphertext); synced = phase locked; desyncs/resyncs = phase lost/re-won;
     * rekeys = new (nonce, slot). A working over: matched >> 0, synced=1, desyncs low, muted ~= the head. */
    dmr_rx_decrypt_report();   /* shared with the service path: see dmr_rx_decrypt_report() */
    lc77_census_print(1, lcgen0);
    puts_("  ev-hist:");                         /* every NEW_EVENT code seen, so unlisted codes show up */
    for(int i = 0; i < EV_HIST_N; i++) if(g_ev_hist[i]){ puts_(" 0x"); puthex((uint8_t)i, 2); puts_("="); putdec(g_ev_hist[i]); }
    if(g_ev_other){ puts_(" other(>=0x20)="); putdec(g_ev_other); puts_(" last=0x"); puthex(g_ev_other_code, 2); }
    putc_('\n');
}
/* Stock's RX teardown. TX runs enter -> tx_key -> tx_sustain -> tx_unkey, and tx_unkey tears down; the RX leave is
 * the matching move (stock's PM=0x82 RX teardown, the 19=00/18=00 clear that does not belong in the TX arm). Without
 * it a console listen returns with the baseband call-active, and the next `dmr2 rx` arms HUNT on top of a live call
 * (the receiver never sees the next carrier).
 * S_RAW, not S_FIELD: a field whose desired value equals its shadow default is never sent (engine.inc.c), and
 * F_CARRIER's and F_WORKMODE's defaults are 0x00, the very values wanted here, so S_FIELD would stage and converge
 * nothing while the code read as though it had torn down. Records per the field table: 0x19 = 2 bytes, 0x18 = 4
 * bytes, 0x1a = 2 bytes; type 0x05 is the DMR wire type. */
ARM_TABLE(dmr_rx_leave_tbl,
    /* Mute HPL on the way out: stock's own teardown write (16.5 s after the call's unmute; D6=1 = muted, AIC3204
     * SLAA557 §5.3.14). Sent into the call instead, it silences RX. An engine field, not a raw literal, so F_HPL's
     * shadow follows the chip: a raw 0x40 would leave `have` at the entry's unmute value, and a later converge that
     * wants the unmute would compare equal and skip the write (the speaker muted, the engine believing unmuted). */
    S_CALL(hw_hpl_mute_locked),                    /* P1/R0x10 HPL mute (call over): 0x40, g_muted follows */
    S_RAW(0x05, 0x19, 0x00),                /* CARRIER_READY = 00 — stop the demod gate            */
    S_RAW(0x05, 0x18, 0x00, 0x00, 0x00),    /* WORK_MODE = idle (4-byte record)                    */
    S_RAW(0x05, 0x1a, 0x82)                 /* PROCESS_MODE = 82 — back to HUNT, stock's RX move   */
);
static void dmr_drv_rx_leave(void){
    run_table(dmr_rx_leave_tbl);
    g_sct_ana_rx = 0u;   /* the analog receiver (if it ran) is idled: a later arm in this lifetime need not idle it again */
    g_dmr_rxtrans = 0;   /* the receiver is left: no received call or data over is open any more (FM never ran the tick that closed it) */
    /* the leave table's last codec write MUTES HPL, so the audio-gate shadow must follow it
     * HERE, at the point the register actually changes. Stock's shadow cannot desync because
     * sct_audio_out_gate is the ONLY writer of P1/R0x10; ours has table writers too, so every
     * table that mutes has to say so or the next call would skip its unmute as 'redundant'. */
    g_rx_hpl_unmuted = 0;
    g_mode_armed = 0;
}

static void dmr_drv_leave (const engine_ctx *c){ hw_leave_dmr_tx(c->khz, c->cc); }

static const mode_driver DMR_DRIVER = {
    .name = "dmr",
    .enter = dmr_drv_enter, .rx_run = dmr_listen,   /* a view onto the service: see dmr_listen */
    .tx_key = dmr_drv_tx_key, .data_key = dmr_data_key, .tx_sustain = dmr_drv_tx_sustain,
    .tx_unkey = dmr_drv_tx_unkey,
    .leave = dmr_drv_leave,
};

/* One DMR over: the only place a DMR voice key-down happens (R-U1). The front-panel button, `dmr2 tx`, the console
 * walkie and `dmr2 walkone` all run this and supply only policy (how the over ends, whether a press is being timed),
 * so every bench figure measured through `dmr2 tx` describes the sequence the button runs. In order:
 *   1. enter DMR only if the baseband no longer holds this lifetime's DMR config (sct_in_dmr_valid): the channel
 *      entry belongs to the channel, not to the key (stock); a stale baseband is re-entered here, so no caller can
 *      key on a de-configured chip;
 *   2. key (tx_key: the fresh-IV chokepoint, TX arm, PA), sustain until hold_ms or (policy) a release, un-key;
 *   3. re-arm RX: the warm arm tail (dmr_drv_rearm; the full entry only when the baseband lost its state, R-R7).
 * Bus: the caller holds g_bus (dispatch() for console commands; the button takes it). Audio: bracketed by
 * audio_quiet_* (the speaker crackle it removes is not UI-specific). check_ui_console_parity.py rule 4 fails the
 * build if tx_key / tx_sustain / tx_unkey are called anywhere else. */
/* the policy type is over_policy (engine.inc.c) — shared with fm_over, so both modes take the same knobs */
static uint32_t g_over_n = 0, g_over_reentered = 0;   /* overs run / of which had to re-enter DMR first */
static uint32_t g_v3_key_refused = 0;   /* encrypted overs refused before keying (role / lease / seed / call) */
static uint32_t g_rtc_bad_refused = 0;  /* of which: refused because the RTC reads before the build (clock not set) */
static int ctlm_seed_present(void);   /* ctl_msg.inc.c (later in the amalgamation): ANY of the 32 seed bytes set */
static void call_own_over(void);   /* call_wire.inc.c (later in the amalgamation) */
static int  nid_tx_why(uint32_t src);   /* net_ident.inc.c (later): the voice key's sender against the frozen DMR ID */
static uint32_t nid_frozen_id(void);
static void dmr_over(engine_ctx *c, const over_policy *p){
    const uint32_t pr_over = g_pair_park_restored;   /* a park restored during THIS over (see the re-arm) */
    /* The release witness belongs to this over: reset only after the refusals below, a refused press would return
     * the previous over's "released" and the button's lockout would never latch (dmr_over re-running every 10 ms poll
     * while PTT is held, a lease flash write per try on the E-0602 path). Telemetry likewise. */
    g_dmr_tx_end_release = 0; g_dmr_keyed = 0;
    g_dmr_dlv = g_dmr_rly = 0;   /* all telemetry: else a refused over prints the last relayed= */
    /* Refusals, before the PA, each saying why:
     *   - no encrypted v3 over without a unique IV: IV_0 = role | over, so an over keyed with an unassigned role (both
     *     radios default to 0, the same IV_0 sequence) or with no persisted lease (a reboot can hand the same over out
     *     again) shares keystream with another over: a two-time pad. v3lease_ready() also reserves the lease, so the
     *     chokepoint's draw cannot fail mid-key;
     *   - no encrypted over on a clock that cannot be right: it would key with the wrong time-rotating key, and every
     *     receiver hears garbage;
     *   - no encrypted over without a root seed: a never-paired radio would key "AES" with HKDF(seed = 32 zero bytes,
     *     slot from the RTC, IV in the clear), a key anyone can compute, while the panel says encrypted;
     *   - a private call that owns AES is AES: the call forces g_enc_on / g_pttp_enc for its life, and `dmr2 tx plain`
     *     / `dmr2 walkone` build their own context, so the refusal lives here, in every caller's one over (R-U1);
     *   - no encrypted over keyed for a DMR ID the net does not know this radio by: the key's sender is the SRC of the
     *     over's LC (dmr_lc_src), and while a net key is held that must be the frozen ID (net_ident.inc.c). */
    if(!c->enc && call_enc_owned()){
        g_v3_key_refused++;
        ui_notify(UI_WARN, "CALL IS ENCRYPTED");
        puts_("dmr over REFUSED: a private call owns encryption — a plain over would go out in the clear (`call end` first)\n");
        return;
    }
    if(c->enc && !ctlm_seed_present()){
        g_v3_key_refused++;
        ui_notify(UI_WARN, "NO KEY: PAIR FIRST");
        puts_("dmr over REFUSED: no root seed (all zero) — pair first (`pair auto` / `pair join`, or `hop seed`)\n");
        return;
    }
    if(c->enc && !rtc_plausible()){
        g_v3_key_refused++; g_rtc_bad_refused++;
        ui_notify(UI_WARN, "NO KEY: CLOCK NOT SET");
        puts_("dmr over REFUSED: the RTC reads before this firmware was built — set the clock (`rtc sync req` from the master, GPS, or `rtc set`)\n");
        return;
    }
    if(c->enc){
        int why = v3lease_ready();
        if(why){
            g_v3_key_refused++;
            ui_notify(UI_WARN, why == 1 ? "NO KEY: PAIR FIRST" : "NO KEY: IV LEASE");
            puts_(why == 1 ? "dmr over REFUSED: v3 role never assigned (pair, or `dmr2 role 0|1`)\n"
                           : "dmr over REFUSED: v3 IV lease did not persist (E-0602)\n");
            return;
        }
        const uint32_t src = dmr_lc_src();
        why = nid_tx_why(src);
        if(why){
            g_v3_key_refused++;
            ui_notify(UI_WARN, why == 1 ? "NO KEY: NO DMR ID" : "DMR ID NOT THE NET'S");
            if(why == 1) puts_("dmr over REFUSED: the LC carries no DMR ID to key the voice for (`dmrid`)\n");
            else { puts_("dmr over REFUSED: this radio's DMR ID "); putdec(src); puts_(" is not the one frozen with its net key (");
                   putdec(nid_frozen_id()); puts_(") — `dmrid "); putdec(nid_frozen_id()); puts_("`, or `cfg wipe` and pair again\n"); }
            return;
        }
    }
    /* #203: a key in a dwell's last FH_KEY_EDGE_GUARD_MS waits for the edge, so its header airs on the channel the other
     * radios move to there (bfh_rv.h). Encrypted overs, as every dwell-edge rule; FH on and not parked for pairing (the
     * park's channel does not move at an edge). Timeline W = ms waited.
     * ...and then lands the dwell the clock has reached, when the service has not yet (its tick comes ~25-45 ms after the
     * edge): the one landing (fh_hop_tick, the idle radio's own, its band map included; nothing due = it returns at once).
     * The derivation below takes the schedule's channel only within the band the radio is tuned to, so without the
     * landing a key across a VHF/UHF edge keyed the old band, and burst FH holds the first channel through the first
     * visit: 6 of 6 misses in s_f203a, the receiver hopped and heard none of the over. Timeline H4. */
    if(c->enc && hop_N() && !pair_hop_parked()){
        uint32_t ks; uint16_t kms;
        if(rtc_fine(&ks, &kms)){
            fh_dwell_t kdw; fh_dwell_at(ks, &kdw);
            const uint32_t kw = fh_key_edge_wait_ms(ks * 1000u + kms, (kdw.t0 + kdw.len) * 1000u);
            if(kw){ ctl_add('W', (uint8_t)kw); rf_msdelay(kw + 2u); }   /* +2: the RTC's ms reads past the edge after it */
        }
#ifndef DOVER_FAULT_KEY_NO_LANDING     /* R-C3: the key keeps the old band across a VHF/UHF edge -> check_fh_timing FAILS */
        fh_hop_tick(1);
#endif
    }
    ctl_add('K', 0);                          /* timeline */
    audio_quiet_begin();
    g_over_n++;
    { uint32_t _e = DWT_CYCCNT;
      /* Key on the channel the net is on now: when the dwell edge passed since the service's last hop tick, the
       * caller's g_cur_khz can be the previous dwell's, and the header and call-open LC would go out on the old
       * channel. The one derivation (net_active_khz, as the data over); a band crossing is left to the sustain's
       * cross-band hop, which owns the band map. Both branches: the re-entry branch's entry skips its own derivation
       * (skip_tune). The band compared is the one loaded (g_cur_khz: a park net_active_khz just ended retuned home),
       * not the caller's stale c->khz. */
#ifndef DOVER_FAULT_STALE_CHANNEL     /* R-C3 */
      { const uint32_t nk = net_active_khz(c->khz);
        if(nk && (nk >= RF_BAND_SPLIT_KHZ) == (g_cur_khz >= RF_BAND_SPLIT_KHZ)) c->khz = nk; }
#endif
      if(sct_in_dmr_valid()){
          g_ptt_enter_skipped = 1u;
          g_prof_enter.n = 0;                  /* no entry ran: do not leave the previous re-arm's profile */
      } else {
          g_ptt_enter_skipped = 0u; g_over_reentered++;
          g_dmr_enter_skip_tune = 1u;          /* the TX key re-tunes biased; the RX tune here is wasted */
          DMR_DRIVER.enter(c);
          g_dmr_enter_skip_tune = 0u;
      }
      g_ptt_lat_enter = (uint32_t)(DWT_CYCCNT - _e) / CYCLES_PER_MS;
      if(!g_ptt_enter_skipped) arm_time_snap(&g_prof_enter); }
    uint8_t walkie_save = g_dmr_ptt_walkie;
    g_dmr_ptt_walkie = p->end_on_release; g_dmr_tx_end_release = 0;
    uint32_t f0 = g_fault_tot;
    g_vb_txp = 0u;       /* the BERT stream starts at position 0 every over (console, walkie and button alike) */
    g_txpat_seq = 0u;    /* the mode-4 sequence restarts at key-up too */
    { uint32_t _k = DWT_CYCCNT;
      DMR_DRIVER.tx_key(c);
      g_ptt_lat_key = (uint32_t)(DWT_CYCCNT - _k) / CYCLES_PER_MS; }
    if(p->t0) g_ptt_key_lat_ms = (uint32_t)(DWT_CYCCNT - p->t0) / CYCLES_PER_MS;   /* RF up: the wait felt */
    if(p->record_press) ptt_key_record(c, f0);     /* PLOG_KEY right after tx_key (see its note) */
    const int keyed_ok = g_tx_active ? 1 : 0;       /* 0 = rf_tx_carrier refused the key (band / battery) */
    if(keyed_ok) call_own_over();                   /* my over is call activity (call_wire.inc.c) */
    if(keyed_ok) DMR_DRIVER.tx_sustain(c);          /* a refused key has nothing to sustain */
    DMR_DRIVER.tx_unkey(c);
    if(keyed_ok)
    tone_roger();   /* MY over ended: voice overs only (here, not in tx_unkey, which background data
                     * overs share and would each play a roger). Queued; sounds once the PA is off (tone_poll). */
    if(keyed_ok) call_own_over();                   /* ...and so is its END: a long over is not silence */
    if(p->record_press) ptt_mark(PTTS_UNKEY);
    g_dmr_ptt_walkie = walkie_save;
    ctl_add('U', 0);                          /* timeline */
    { uint32_t _r = DWT_CYCCNT;
      dmr_drv_rx_leave();
      /* The arm tail, not the ~2.1 s cold entry. The same function the data over uses (dmr_drv_rearm):
       * hw_gate_forget, the codec relays incl. the HPL unmute, the baseband arm, the RX tune/fork and
       * digital_rx_output_stage's route re-assert all still run; only the demod front (CODEC_SELECT, the VOCODER_SEL
       * 0x04 reload, EQ, SQ_LEVEL, gains) is skipped, and no voice-TX step writes any front field (dmr_tx_arm /
       * sustain / hw_leave_dmr_tx). A lighter re-arm that drops the gate-forget or the route re-assert loses audio;
       * the walkone instrument checks exactly that class. */
      { engine_ctx rc = dmr_rx_ctx(c->khz);  /* re-arm as a receiver: the over's ctx may be a plain test over */
        /* a park that expired and was restored inside this over (a trip un-keyed it mid-loop, so
         * pair_park_clear ran with g_tx_active = 0) put the radio home, while c->khz is the rendezvous it keyed on. The
         * re-arm's own park snapshot is taken after that restore, so without this it would re-tune the rendezvous for
         * good. */
#ifndef OVER_FAULT_REARM_STALE_PARK     /* R-C3 */
        if(g_pair_park_restored != pr_over) rc = dmr_rx_ctx(g_cur_khz);
#endif
        dmr_drv_rearm(&rc); }
      g_unk_rearm_ms = (uint32_t)(DWT_CYCCNT - _r) / CYCLES_PER_MS; }
    audio_quiet_end();
    if(keyed_ok) tx_relay_end_note();   /* the loop's own warning, now that the radio is back on receive */
}

/* ---- the dmr2 console command and its instruments ---- */
/* The per-over audio-gate snapshot: the settled read-back state the wire capture (`sct tape`) cannot give. `dmr2
 * walkone` prints one after the cold entry (baseline) and after each walkie-style over, so the post-over re-arm is
 * judged by a trace, not the ear. Sources:
 *   gpio  PA7/PE0/PE3/PE4/PC4   chip truth (GPIO ODR): the amp gate; PA7=1 at idle with no carrier is the readable
 *                               half of the sidetone condition and "amp stayed on"
 *   rfic  reg30/rssi            chip truth (AT1846S reads): demod mute (0x30 b7) + the RX signal level
 *   codec route/hpl/micl/micr   shadow only: the AIC3204 cannot be read (0x6A is a stub on 07BA); these are what was
 *                               last commanded (route via g_hp_route, the rest via the engine shadow); the ordered
 *                               codec wire writes are in the `sct tape` dump
 * The baseband control plane (3e/19/02/10/18/1a) is not read back: the type-0x23 field query collides with the wire
 * arbiter's per-field type tracking (field 0x19 is written as t05 on the DMR path; a t23 query trips "WIRE CONFLICT
 * f19"), and the plane is already on the `sct tape` as the actual writes. Baseline vs each over: a field that
 * differs after an over is the re-arm's defect, measured. */
static void walkone_snap(const char *tag, int32_t devf){
    uint16_t r30 = at1846_read(0x30), rssi = at1846_read(0x1B);
    puts_("  walkone snap="); puts_(tag);
    puts_("  gpio PA7="); putdec(pin_pa7_audio_get());
    puts_(" PE0=");        putdec(pin_pe0_led_get());
    puts_(" PE3=");        putdec(pin_pe3_amp_get());
    puts_(" PE4=");        putdec(pin_pe4_amp2_get());
    puts_(" PC4=");        putdec(pin_pc4_rx_frontend_get());
    puts_(" | rfic reg30=0x"); puthex(r30, 4);
    puts_(" demod-mute=");     putdec((uint32_t)((r30 >> 7) & 1u));
    puts_(" rssi=0x");         puthex(rssi, 4);
    puts_(" | codec(shadow) route=0x"); puthex(g_hp_route, 2);
    puts_(" hpl=0x");  puthex((uint8_t)hw_target_now(F_HPL), 2);
    puts_(" micl=0x"); puthex((uint8_t)hw_target_now(F_MICL), 2);
    puts_(" micr=0x"); puthex((uint8_t)hw_target_now(F_MICR), 2);
    puts_(" | sq=");      putdec(g_sq_state);
    puts_(" relayed=");   putdec(g_dmr_rly);
    if(devf >= 0){ puts_(" devfail=+"); putdec((uint32_t)devf); }
    puts_("\n");
}
/* Let the settled amp gate be measured: PA7 is driven by squelch_poll() (from the rtos idle, ~10/s), which does not
 * run while this console command holds the thread, so without this PA7 reads whatever digital_rx_output_stage last
 * forced (=1) rather than the carrier-gated state. Run the poll a few times so PA7 reflects the idle gate the operator
 * would hear. */
static void walkone_settle(void){
    for(int s = 0; s < 8; s++){ if(g_squelch) squelch_poll(); rf_msdelay(40); }
}

static uint8_t pair_keep_cc(void);   /* pair_wire.inc.c (later): the colour code a save stores */
/* A profile change, stock's way: take the bus, the six blocks 50 ms apart, release (no chip reset, no vocoder
 * reload). enh_sound_apply sends the profile g_enh_sound names: in DMR or FM the six go out now; in no mode the next
 * entry carries them (both entries send the same image, sct.inc.c). Returns the steps run (11) or 0. It runs a table,
 * so `last-arm-steps` afterwards shows these 11 steps, not the last arm's. Never under a call: 300 ms on the bus would
 * stall the over (settings_service holds the change until the call ends). */
static int enh_sound_apply(void){
    int n = 0;
    k_mutex_lock(&g_bus);
    eq_profile_fill(g_enh_sound);
    if(g_mode == MODE_DMR || g_mode == MODE_ANALOG){
        uint16_t mi0 = g_arm_missed; uint32_t nk0 = g_sct_naks;
        n = run_table(eq_reload_tbl);
        g_enh_sends++; g_enh_bad = (uint16_t)(g_enh_bad + (uint16_t)(g_arm_missed - mi0) + (uint16_t)(g_sct_naks - nk0));
    }
    k_mutex_unlock(&g_bus);
    return n;
}
/* The one writer of the profile in force: settings_service calls it for the menu's Audio > Sound, the console's
 * `audio enh <n>` (the same menu_set, R-U1) and the boot replay of the stored setting. Nothing to do when the profile
 * is already in force: the chip holds the image whenever a mode is up, because every cold entry sends it. */
static void enh_sound_set(uint8_t p){
    if(p >= ENH_SOUND_N || p == g_enh_sound) return;
    g_enh_sound = p;
    (void)enh_sound_apply();
}
static void cmd_dmr2(int argc, char *argv[]){
    if(argc >= 2 && streq(argv[1], "tx")){
        uint32_t secs = 8; uint8_t enc = 1;
        for(int a = 2; a < argc; a++){                     /* `plain`/`enc` in any position */
            if(streq(argv[a], "plain")){ enc = 0; continue; }
            if(streq(argv[a], "enc")){   enc = 1; continue; }   /* explicit; symmetric with `plain` */
            /* seconds are decimal (`dmr2 tx 10` is 10 s, not 0x10 = 16 s), and a number that does not parse refuses
             * the key instead of keying the default */
            if(mp_is_numtok(argv[a])){ uint32_t v = parse_dec(argv[a], MP_DEC_BAD);
                if(v == MP_DEC_BAD){ puts_("dmr2 tx: bad seconds (decimal) — NOT keyed\n"); return; } secs = v; continue; }
            /* an unknown word refuses, it is not dropped (a typo must not key the default) */
            puts_("dmr2 tx: unknown word '"); puts_(argv[a]); puts_("' (plain | enc | <secs>) — NOT keyed\n"); return;
        }
        /* The TX hold, a separate consumer from a recipe's own cap and from `rf keydown`; the hard PA-on guards still
         * bound it (`rf keydown`, and PA_HOT_MAX_MS = MP_PA_INTERLOCK_S on the wrap-safe SysTick supervisor). */
        if(hold_note_limit(secs) > MP_PA_INTERLOCK_S) secs = MP_PA_INTERLOCK_S;    /* the one limit (R-B2) */
        /* No .nonce here: on TX it is ignored; dmr_drv_tx_key draws a fresh CSPRNG nonce at the key-down chokepoint
         * (voice_keyup_fresh, voice.inc.c). A constant here would read as a live shared secret. */
        engine_ctx c = { .cc = (uint8_t)(g_dmr_cc & 0x0f), .khz = g_cur_khz, .enc = enc,
                         .hold_ms = secs * 1000u };
        /* baseline the baseband's verdict for this over only: counters are since boot (R-M1) */
        uint32_t naks0 = g_sct_naks, naku0 = g_sct_nak_undrained;
        puts_("dmr2 tx: clean DMR driver (commit-on-delivery). mode=");
        puts_(enc ? "ENCRYPTED" : "PLAIN");            /* echo the mode: the ear is the instrument, so the log must say which ran */
        puts_(" hold="); putdec(secs); puts_("s\n");
        /* The same over the button runs (dmr_over): enter only if the baseband's DMR config is stale, key, hold for
         * `secs`, un-key, re-arm RX. */
        { const over_policy pol = { .end_on_release = 0, .record_press = 0, .t0 = 0 };
          dmr_over(&c, &pol); }
        puts_("\n  delivered="); putdec(g_dmr_dlv);
        puts_(" relayed=");      putdec(g_dmr_rly);
        puts_(" keyed=");        putdec(g_dmr_keyed); puts_("ms\n");
        /* Report the baseband's own verdict on this over: without it a key whose fields were rejected looks identical
         * to a good one, and `relayed` (AMBE frames handed to the baseband, not RF) is the only TX number left to score
         * (an over measured at 7.3 dB peak-to-floor, against 68-72 dB for a real carrier, reported relayed=54).
         * naks = rejections seen at all; undrained = those found in the pre-drain, i.e. replies to fire-and-forget
         * sends nobody waited for (see sct_inbound_ctrl's 0x17 case). */
        puts_("  sct-naks="); putdec(g_sct_naks - naks0);
        puts_(" (undrained="); putdec(g_sct_nak_undrained - naku0);
        puts_(") last-ec=0x"); puthex(g_sct_last_ec,2); putc_('\n');
        if(g_dmr_txpat==4u){ puts_("  txpat-seq="); putdec(g_txpat_seq);   /* sub-frames stamped this key (L3/L4 probe) — cross-check vs RX transport sf */
                             puts_(" (sequenced sub-frames sent; compare to RX transport sf)\n"); }
        /* The TX reports its own rtc0: it is the only way to see the clock skew. Both radios derive the channel from
         * aesfh_hop_index(seed, hop_slot_for_ctr(c, DWELL), c) with c = t / FH_DWELL_S (the slot comes from the
         * counter, not the observed clock), so the schedule is shared only as far as their RTCs agree; rtc_read() is
         * prescaled to 1 Hz, so a one-second difference puts the two radios on different channels for part of every
         * dwell, and a receiver on the wrong channel delivers nothing. With both radios printing rtc0, the skew is a
         * subtraction. */
        if(hop_N()){
            puts_("  FH-v3(TX): rtc0="); putdec(g_fh_rtc0);
            puts_(" dwell="); putdec(FH_DWELL_S);
            puts_("s hops="); putdec(g_fh_hops);
            puts_(" last="); putdec(g_fh_last_khz); puts_(" kHz  hop_us="); putdec(g_fh_us);
            puts_(" trail="); for(unsigned i = 0; i < g_fh_trail_n; i++){ if(i) putc_(','); putdec(g_fh_trail[i]); }
        puts_(" at="); for(unsigned i = 0; i < g_fh_trail_n; i++){ if(i) putc_(','); putdec(g_fh_trail_ctr[i]); putc_('@'); putdec(g_fh_trail_t[i]); if(!g_fh_trail_lk[i]) putc_('U'); }   /* where each hop landed */
            putc_('\n');
            if(g_fh_xband || g_fh_xband_fail || g_fh_bandrej){   /* the keyed cross-band retunes, and any refusal */
                puts_("  FH cross-band: "); putdec(g_fh_xband); puts_(" hop(s), unlocked="); putdec(g_fh_xband_fail);
                puts_(" refused="); putdec(g_fh_bandrej);
                puts_("  last="); putdec(g_fh_xband_us); puts_(" us  worst="); putdec(g_fh_xband_us_max); puts_(" us  tx-modcal="); putdec(g_fh_xband_modcal); putc_('\n');
            }
            /* the keyed retunes' lock verdicts: re-edges taken, drive held off (never radiated unlocked), repaid */
            puts_("  PLL(TX): nolock="); putdec(g_fh_nolock); puts_(" re-edges="); putdec(g_hop_keyed_reedges);
            puts_(" drive-held="); putdec(g_hop_keyed_held); puts_(" repaid="); putdec(g_hop_drive_repaid);
            if(g_fh_nolock){ puts_(" last-unlocked="); putdec(g_fh_nolock_from); puts_("->"); putdec(g_fh_nolock_to); puts_(" kHz"); }
            putc_('\n');
        }
        return;
    }
    if(argc >= 2 && streq(argv[1], "rx")){
        uint32_t secs = 15; uint8_t walkie = 0; uint32_t txsecs = 30; uint8_t dataonly = 0;
        int encq = -1;                                     /* -1 = not stated on the command line */
        for(int a = 2; a < argc; a++){                     /* `plain`/`enc`/`ptt`/`data` in any position */
            if(streq(argv[a], "plain")){ encq = 0; continue; }
            if(streq(argv[a], "enc")){   encq = 1; continue; }   /* explicit opposite of `plain` */
            if(streq(argv[a], "ptt")){ walkie = 1; continue; }   /* hold-to-talk: listen, TX while held */
            if(streq(argv[a], "data")){ dataonly = 1; continue; }  /* data receive: HUNT only, no PM=02 */
            if(mp_is_numtok(argv[a])){ uint32_t v = parse_dec(argv[a], MP_DEC_BAD);   /* decimal seconds */
                if(v == MP_DEC_BAD){ puts_("dmr2 rx: bad seconds (decimal)\n"); return; } secs = v; continue; }
            puts_("dmr2 rx: unknown word '"); puts_(argv[a]); puts_("' (plain | enc | ptt | data | <secs>)\n"); return;
        }
        /* Where the saved AES/clear setting lands: a saved radio config governs how the operator's radio behaves, not
         * what an explicit serial command does. Walkie (`ptt`) is the operator-facing standalone mode and the only
         * caller whose default follows the setting (g_pttp_enc / g_enc_on); every scripted invocation keeps the
         * encrypted default (~20 recipes call a bare `dmr2 tx d8` / `dmr2 rx d8` and depend on it). `plain` / `enc`
         * state it explicitly either way and always win.
         * A walkie started while a call or listen owns the pair defaults to the operator's choice, not the owner's
         * forced value: the call's VOICE_STOP restores the listen's token, so a forced AES taken as the default would
         * stay on for the rest of the walkie session against the operator's Encrypt = off. */
        uint8_t op_enc = 0xFFu;
#ifndef WALKIE_FAULT_DEFAULT_OWNER     /* R-C3 */
        if(encq < 0 && walkie){ k_mutex_lock(&g_call_mx); if(call_enc_owned() || g_listen_enc_held) op_enc = enc_operator(); k_mutex_unlock(&g_call_mx); }
#endif
        uint8_t enc = (encq >= 0) ? (uint8_t)encq
                                  : (walkie && op_enc != 0xFFu) ? op_enc
                                  : (walkie ? (uint8_t)(g_pttp_enc == 0xFFu ? (g_enc_on ? 1u : 0u) : (g_pttp_enc ? 1u : 0u)) : 1u)   /* 0xFF = keep, not on */;
        /* No RX cap: a listen keys nothing, so no safety limit applies; the operator's stop key (io_abort_requested)
         * ends it. (A capped listen would have to outlast the TX hold, or the window truncates the call and reports
         * a part as the whole.) */
        g_dmr_ptt_walkie = walkie;
        /* .nonce is an RX bootstrap only: TX never sends this value, so it is guaranteed wrong until the on-air MI
         * re-seeds the session (the PI re-seed in the RX tick); non-zero so a pre-PI decode looks like every other
         * wrong key, not a cleared one. */
        engine_ctx c = { .cc = (uint8_t)(g_dmr_cc & 0x0f), .khz = g_cur_khz, .enc = enc,
                         .nonce = 0xA1B2C3D4u, .hold_ms = secs * 1000u };
        puts_("dmr2 rx: clean DMR driver (armed HUNT). mode=");
        puts_(enc ? "ENCRYPTED (symmetric decrypt)" : "PLAIN (no decrypt)");
        puts_(walkie ? " WALKIE(hold-to-talk)" : "");
        puts_(" listen="); putdec(secs); puts_("s\n");
        if(walkie){ puts_("  WALKIE: listens FOREVER (the `secs` arg is ignored — a radio has no session\n"
                           "  timer). Hold the front-panel PTT to TALK (per-over cap ");
                    putdec(clamp_keydown(txsecs));
                    puts_("s), release to LISTEN.\n  Run on BOTH radios. Stop with any console key.\n"); }
        /* Give the radio back: a console command borrows the radio and must hand it back in the state it found (with
         * g_mode_armed cleared the background RX service refuses to tick, and a standalone radio is deaf for good).
         * Ensure, don't re-enter: the listen is a view onto the service, so the radio only needs to be in the product
         * RX state: enter only if it is not armed for DMR on this baseband lifetime (the predicate dmr_over uses). A
         * radio that was not in DMR is put back where it was after the listen (below). The `plain`/`enc` token governs
         * the service's decrypt for the window (g_enc_on, restored after: the call_wire.inc.c save/restore shape),
         * because the service arms from g_enc_on at each call. */
        uint8_t prior_dmr = (uint8_t)(g_mode == MODE_DMR && g_mode_armed);
        uint8_t enc_save = g_enc_on, pttp_save = g_pttp_enc;   /* both shadows move together (check_enc_shadows) */
        /* Two owners of this pair nest, they do not interleave. A private call's VOICE_START/STOP (call_wire.inc.c)
         * saves and restores it too, and calls are delivered during this listen. If a call already owns it, the
         * listen leaves the call's AES alone; if a call takes it during the listen, the listen's saved (operator) value
         * is handed to the call to restore, instead of being written over the call's live AES. */
        int enc_deferred = 0;
        k_mutex_lock(&g_call_mx);     /* the owners are tested and changed under the call lock */
        const int call_owned0 = call_enc_owned();
        if(!call_owned0){ g_listen_enc_save = enc_save; g_listen_pttp_save = pttp_save; g_listen_enc_held = 1u;
                          g_enc_on = enc; g_pttp_enc = enc; }
        else {
            /* A listen started inside a call nests inside it: the listen holds the operator's value (taken from the
             * call's save) and hands the call its token to restore at VOICE_STOP; the listen's own end then puts the
             * operator's value back (or hands it to the call if the call is still on), the same exit as a listen a
             * call joined. Dropping the token instead would let VOICE_STOP put back the operator's value, and a
             * `dmr2 rx enc` window would run (and key) plain for the rest of the listen. */
            call_enc_saved(&g_listen_enc_save, &g_listen_pttp_save); g_listen_enc_held = 1u;
#ifndef LISTEN_FAULT_TOKEN_DROPPED_IN_CALL     /* R-C3 */
            call_enc_adopt_saved(enc, enc);
#endif
            enc_deferred = (enc != (uint8_t)(g_enc_on ? 1u : 0u));
        }
        k_mutex_unlock(&g_call_mx);
        if(enc_deferred) puts_("  (a call owns encryption now — the listen's setting applies when the call ends)\n");
        c.enc = (uint8_t)(g_enc_on ? 1u : 0u);   /* the arm + rx_run take the live flag: the console token would
                                                  * arm (and key) plain inside a call that owns AES */
        if(!(prior_dmr && sct_in_dmr_valid())) DMR_DRIVER.enter(&c);   /* DMR mode, RX-armed HUNT */
        /* An armed radio keeps the crypto it was armed with: the decrypt gate and the baseband's crypto-init bracket
         * read g_arm_ctx.enc, which only the arm sets, and moving g_enc_on reaches it at the next call-onset re-arm,
         * which is skipped inside its cooldown, so the first call could decrypt the wrong way. Re-arm when they differ,
         * with the warm tail (R-R7: dmr_drv_rearm falls back to the full entry only if the chip lost its front). Not
         * under a call being received: the re-arm restarts the baseband's receive while the service holds that call's
         * rxtrans / decrypt state, so the rest of the call would decode against a restarted receiver; the call ends on
         * its own 0x0d and the next onset arms with the live flag. */
        else if(dmr_rx_arm_stale(c.enc) && !radio_rx_busy()){ engine_ctx rc = dmr_rx_ctx(g_cur_khz); dmr_drv_rearm(&rc); }   /* g_enc_on = enc above */
        /* the AT1846S dump lives here, at the one caller that wants it (a diff-vs-stock diagnostic, out of every key
         * path); not repeated on the hand-back, which re-arms and does not re-diagnose */
        if(g_dmr_rx_regdump) rf_regdump("dmr-rx-arm");
        if(!walkie){
            g_dmr_rx_dataonly = dataonly;                  /* data-RX mode for this run only */
            if(dataonly) puts_("  DATA-RX: HUNT only, no PM=02 promotion — every 0x77 burst delivered\n");
            DMR_DRIVER.rx_run(&c);                         /* the service receives; this reports */
            g_dmr_rx_dataonly = 0;                         /* restore: the mode never leaks past the run */
            /* no rx_leave / hand-back re-enter: the radio never left the product RX state */
        } else {
            /* Walkie (hold-to-talk): listen -> PTT press -> transmit while held -> release -> listen again; run on
             * both radios and each hears the other whenever it is not talking. It lives here, the side that holds the
             * radio, because a press cannot be serviced while rx_run blocks. No session timer: like a normal radio it
             * is in RX always and transmits on demand; `secs` is ignored and it leaves only on console abort. rx_run
             * takes a hold_ms, so it is called in listening chunks; a chunk expiring is not an exit, it loops and
             * listens again (no re-arm needed: nothing transmitted). The only bound is the per-over TX cap
             * (clamp_keydown + the TOT), a safety property: a release only ever ends an over sooner, never extends one,
             * and the wait-for-release below stops one long press being read as a second over. */
            uint32_t overs = 0;
            g_rx_ptt_n = 0; g_rx_ptt_rel = 0; g_rx_ptt_armed = 0;   /* a release before the first press */
            for(;;){
                if(io_abort_requested() || io_abort_latched()) break;
                engine_ctx rx = c;
                rx.hold_ms = 60000u;                       /* a LISTENING CHUNK, not a session limit */
                g_dmr_ptt_hit = 0;
                g_rx_stop_fn = walkie ? rx_stop_on_ptt : 0;   /* GUI -> Radio: the caller's policy */
                DMR_DRIVER.rx_run(&rx);
                g_rx_stop_fn = 0;
                /* read the latch, not a fresh byte: rx_run polls io_abort_requested() itself and consumes the
                 * operator's ESC, so asking for another byte here finds none and the walkie could never be stopped
                 * (see io_abort_latched()) */
                if(io_abort_latched()) break;
                if(!g_dmr_ptt_hit) continue;               /* chunk expired -> keep listening, like a radio */
                overs++;
                puts_("\n  ── PTT pressed -> TX over #"); putdec(overs); puts_(" ──\n");
                ptt_mark(PTTS_RXOUT);          /* the listen has returned; the key starts now (press -> here is
                                                * the segment no other instrument covers) */
                /* Write a record before anything can fail: a record written only after tx_unkey returns leaves no
                 * trace of a press that hung, aborted or never reached RF, so the log would hold only the successes. A
                 * PRESS with no KEY after it is the failure signature. */
                plog_add(PLOG_PRESS, (uint8_t)(g_ptt_presses & 0xFFu),
                         (uint8_t)(g_arm_missed > 255u ? 255u : g_arm_missed),
                         0u, (uint8_t)((g_enc_on ? 2u : 0u) | (hop_N() ? 4u : 0u)));
                engine_ctx tx = c;
                tx.enc = (uint8_t)(g_enc_on ? 1u : 0u);        /* key from the live flag */
                /* ...and the live channel, as the button's over builds it: c was captured at the listen's start, so
                 * with FH on every over would key the start channel (the peer, on the schedule, hears nothing until the
                 * over's own next dwell edge), and a walkie started under a pairing park would key the rendezvous for
                 * good */
#ifndef WALKIE_FAULT_START_CHANNEL     /* R-C3 */
                tx.khz = g_cur_khz; tx.cc = (uint8_t)(g_dmr_cc & 0x0f);
#endif
                tx.hold_ms = clamp_keydown(txsecs) * 1000u;    /* safety cap; release stops it sooner */
                /* The same over as the button and `dmr2 tx` (dmr_over): key, sustain until release or the cap, un-key,
                 * re-arm RX (the warm arm tail). The PLOG_KEY record and the UNKEY timeline mark are taken inside it.
                 * */
                { const over_policy pol = { .end_on_release = 1, .record_press = 1, .t0 = 0 };
                  dmr_over(&tx, &pol); }
                ptt_timeline_print();
                /* One press = one over. Yield the bus while waiting: under dispatch()'s whole-command g_bus hold the RX
                 * service could not tick for as long as the operator kept the key down after an over (or the over hit
                 * its cap), and the radio would be deaf to the reply. The button's release rule (R-U1):
                 * PTT_RELEASE_POLLS consecutive released samples ~10 ms apart, not one (one stray released sample of a
                 * stuck / crosstalking PA10 would end this wait and two pressed polls key the next capped over,
                 * forever). An over that ended by release already saw the count, so this returns at once. */
                { uint8_t rel = 0;
                  while(rel < PTT_RELEASE_POLLS && !io_abort_requested() && !io_abort_latched()){
                      if(ptt_pressed()) rel = 0; else rel++;
                      wdt_kick();
                      /* sleep with the bus released (as rx_run does): a k_delay after bus_yield re-took it would block
                       * the RX service ~10 ms in every 10 while PTT is held */
                      if(rel < PTT_RELEASE_POLLS){ if(k_started){ k_mutex_unlock(&g_bus); k_delay(10); k_mutex_lock(&g_bus); } else k_delay(10); }
                  } }
                g_rx_ptt_n = 0; g_rx_ptt_rel = 0; g_rx_ptt_armed = 1;   /* the wait above saw the release */
                puts_("  ── back to LISTEN ──\n");
                /* `(re-arm N ms)` exactly: walkie.py's REARM regex parses it; the depth goes after the closing paren */
                puts_("  (re-arm "); putdec(g_unk_rearm_ms); puts_(" ms) tail/full so far ");
                putdec(g_rearm_tail); putc_('/'); putdec(g_rearm_full); putc_('\n');
            }
            /* Hand the front panel a lockout: an ESC out of the walkie (even mid release-wait, PTT still held or
             * stuck) would otherwise leave g_ptt_lockout as an earlier clean release cleared it, and the idle poll
             * would key a full front-panel over 30 ms later. The poll clears it on a seen release, as after any over
             * not ended by release. */
            g_ptt_lockout = 1; g_ptt_rel = 0;
            puts_("\n  walkie: "); putdec(overs); puts_(" over(s) transmitted\n");
        }
        /* A listen does not tear the radio down: it stays armed and listening; only a radio that was not in DMR
         * before the listen is returned to that (the keep-armed service then re-arms its saved mode). */
        if(!prior_dmr) DMR_DRIVER.leave(&c);
        k_mutex_lock(&g_call_mx);     /* the hand-back runs under the call lock */
        if(g_listen_enc_held){   /* every listen holds the pair (inside a call too) */
            enc_save = g_listen_enc_save; pttp_save = g_listen_pttp_save;    /* an operator change during the listen */
            g_listen_enc_held = 0u;
            if(call_enc_owned()) call_enc_adopt_saved(enc_save, pttp_save);   /* the call restores the operator's */
            else { g_enc_on = enc_save; g_pttp_enc = pttp_save; }              /* restore both shadows together */
        }
        k_mutex_unlock(&g_call_mx);
        if(prior_dmr && dmr_rx_arm_stale((uint8_t)(g_enc_on ? 1u : 0u)) && !radio_rx_busy()){   /* hand the arm back too; not under a call */
            engine_ctx rc = dmr_rx_ctx(g_cur_khz);
            dmr_drv_rearm(&rc);
        }
        puts_("\n  rx-delivered="); putdec(g_dmr_rxdlv);
        puts_(" rx-decoded=");       putdec(g_dmr_rxdec);
        puts_(" rx-reinjected=");    putdec(g_dmr_rxreinj);
        puts_(" rx-dropped=");      putdec(g_dmr_rxdrop);
        puts_(" rx-underrun-fills="); putdec(g_dmr_rxunder);   /* empty-ring requests answered with silence */
        puts_(" listened=");         putdec(g_dmr_rxms); puts_("ms\n");
        puts_("  acquire=");           if(g_dmr_rxttfd) putdec(g_dmr_rxttfd); else puts_("NEVER");
        puts_("ms to 1st delivery  active-span=");
        putdec(g_dmr_rxttfd ? (g_dmr_rxlast - g_dmr_rxt0 - g_dmr_rxttfd) : 0u); puts_("ms\n");
        g_dmr_ptt_walkie = 0;                              /* never leave the poll armed for the next run */
        return;
    }
    if(argc >= 2 && streq(argv[1], "cc")){
        /* `dmr2 cc [0-15]`: the DMR colour code (decimal), through the same setter the menu row (Channel > Cc) uses
         * (R-U1, as `dmr2 ts`), so it goes through pairing's take-over (a change mid-pairing is what comes back) and
         * `cfg save` persists it. Read: the live code and the one a save stores (they differ only while a pairing
         * borrows the radio). */
        if(argc >= 3){ uint32_t v = parse_dec(argv[2], MP_DEC_BAD);
            if(v == MP_DEC_BAD || v > 15u){ puts_("usage: dmr2 cc [0-15] (decimal) — unchanged\n"); return; }
            puts_(menu_set(SET_COLOUR_CODE, v) ? "colour code set (applies on the next idle tick; `cfg save` persists)\n" : "REFUSED\n"); return; }
        puts_("colour code "); putdec(g_dmr_cc & 0x0fu); puts_("  (saved as "); putdec(pair_keep_cc()); puts_(")\n");
        return;
    }
    if(argc >= 2 && streq(argv[1], "ts")){
        /* `dmr2 ts [1|2]`: the TX time slot, through the same setter the menu row (Channel > Time Slot) uses (R-U1),
         * so it applies on the next idle tick and `cfg save` persists it. Read: the slot and the 0x6f byte the next key
         * sends. */
        if(argc >= 3){ uint32_t v = parse_dec(argv[2], 0);
            if(v != 1u && v != 2u){ puts_("usage: dmr2 ts [1|2]\n"); return; }
            puts_(menu_set(SET_DMR_TS, v - 1u) ? "time slot set (applies on the next idle tick; `cfg save` persists)\n" : "REFUSED\n"); return; }
        puts_("TX time slot "); putdec(g_dmr_ts); puts_("  0x6f on key = 0x"); puthex(dmr_tx_callslot(), 2); putc_('\n');
        return;
    }
    if(argc >= 3 && streq(argv[1], "nibguard")){   /* the nibble guard's bench override (RAM): on | off | default */
        if(streq(argv[2], "on")) g_rx_nibguard_ovr = 1u; else if(streq(argv[2], "off")) g_rx_nibguard_ovr = 0u;
        else if(streq(argv[2], "default")) g_rx_nibguard_ovr = BFH_OVR_NONE;
        else { puts_("usage: dmr2 nibguard on|off|default\n"); return; }
        g_vrx.nib_guard_on = bfh_flag_of(g_rx_nibguard, g_rx_nibguard_ovr);   /* now, not at the next delivery */
        puts_("dmr2 nibguard "); puts_(g_vrx.nib_guard_on ? "on" : "off");
        if(g_rx_nibguard_ovr != BFH_OVR_NONE){ puts_(" (BENCH OVERRIDE; setting: "); puts_(g_rx_nibguard ? "on" : "off"); puts_(")"); }
        putc_('\n'); return;
    }
    if(argc >= 2 && streq(argv[1], "vbert")){
        /* `dmr2 vbert on|off|reset|show`: the streaming BERT's receiver (vbert.inc.c); TX sends `hw txpat 6`. Pure
         * memory: never takes g_bus, so a recipe may poll `show` every few seconds during a call. Counters are
         * cumulative since `reset`: report deltas. `show` prints one line, then `pos:` (errors per info-bit position,
         * byte 0 bit 7 first .. byte 6 bit 7 = 48) and `burst:` (runs of bit-error frames). */
        vbert_t *v = &g_vbert;
        if(argc >= 3 && streq(argv[2], "on"))    { v->on = 1; }
        else if(argc >= 3 && streq(argv[2], "off"))   { v->on = 0; }
        else if(argc >= 3 && streq(argv[2], "reset")) { vb_reset(v); g_vb_capt_ms = 0; g_vb_snap_n = 0; }   /* + the snapshots */
        else if(argc >= 4 && streq(argv[2], "autocap")) { g_vb_autocap = (uint8_t)(argv[3][0] == '1'); g_vb_capt_ms = 0; }
        puts_("vbert: "); puts_(v->on ? "on" : "off");
        puts_(" sf=");   putdec(v->sf);       puts_(" ok=");     putdec(v->ok);
        puts_(" muted="); putdec(v->muted);   puts_(" unmatched="); putdec(v->unmatched);
        puts_(" lost="); putdec(v->lost);     puts_(" dup=");    putdec(v->dup);
        puts_(" reord="); putdec(v->reord);   puts_(" bitframes="); putdec(v->bitframes);
        puts_(" biterr="); putdec(v->biterr); puts_(" overs="); putdec(v->overs);
        puts_(" lock_ms="); putdec(v->first_lock_ms); puts_(" trk="); putdec(v->tracking);
        puts_(" pexp="); putdec(v->pexp);     puts_(" khz="); putdec(g_cur_khz); puts_(" t="); putdec(k_ticks);
        puts_(" txp="); putdec(g_vb_txp);     /* SENDER: sub-frames stamped this over (`hw txpat 6`) */
        puts_(" autocap="); putdec(g_vb_autocap); puts_(" capt="); putdec(g_vb_capt_ms);
        puts_(" garble="); putdec(v->garble); puts_(" garble-max="); putdec(v->garble_max);   /* played while not decrypted */
        /* the receiver's last published AT1846S 0x1B (high byte, decimal: the raw count stock's own S-meter reads), so
         * a txapc sweep lays this raw RSSI beside the stock receiver's at the same steps. Memory only. */
        puts_(" rssi="); putdec((uint32_t)(g_radio_rssi >> 8));
        puts_("\nvbert pos:");
        for(unsigned i = 0; i < VB_INFO_BITS; i++){ putc_(' '); putdec(v->pos[i]); }
        puts_("\nvbert burst:");
        for(unsigned i = 0; i < 8u; i++){ putc_(' '); putdec(v->burst[i]); }
        /* per slot in the burst (position % 3): clean, bit-error, unmatched, muted: slot 0's four, then 1's, then 2's
         * */
        puts_("\nvbert slot:");
        for(unsigned i = 0; i < 3u; i++) for(unsigned k = 0; k < 4u; k++){ putc_(' '); putdec(v->slot[i][k]); }
        puts_("\n");
        for(uint32_t k = 0; k < g_vb_snap_n; k++){   /* one line per snapshot (vbert.py GARBLE_SNAP), after the show/pos/burst lines */
            const vb_snap_t *s = &g_vb_snap[k];
            puts_("vbert garble-snap: t="); putdec(s->t); puts_(" sf="); putdec(s->sf); puts_(" first_sync="); putdec(s->first_sync);
            puts_(" pi_anch="); putdec(s->pi_anch); puts_(" pi_phase="); putdec(s->pi_phase); puts_(" pithis="); putdec(s->pithis);
            puts_(" blind="); putdec(s->blind); puts_(" reacq="); putdec(s->reacq); puts_(" resync="); putdec(s->resync);
            puts_(" desync="); putdec(s->desync); puts_(" bfh_live="); putdec(s->bfh);
            puts_(" locked="); putdec(s->locked); puts_(" nib_run="); putdec(s->nib_run); puts_(" nib_runmax="); putdec(s->nib_runmax);
            puts_(" nib_trips="); putdec(s->nib_trips); puts_(" nib_tripped="); putdec(s->nib_tripped); puts_(" nibguard="); putdec(s->nib_on);
            /* end= the run's length (an end snapshot: what the decrypt did when the run stopped), 0 = taken at
             * VB_SNAP_RUN */
            puts_(" end="); putdec(s->end);
            puts_(" iv="); puthex(s->iv, 8); puts_(" pi_iv="); puthex(s->pi_iv, 8); puts_(" pend_iv="); puthex(s->pend_iv, 8);
            puts_(" pend="); putdec(s->pend); puts_(" disagree="); putdec(s->disagree); putc_('\n');
        }
        return;
    }
    if(argc >= 2 && streq(argv[1], "patchk")){
        /* `dmr2 patchk [0|1]`: arm the transport probe, checking each delivered sub-frame against the transmitter's
         * sequenced known pattern (send `hw txpat 4` on the TX). Reported in the `dmr2 rx` epilogue as `transport:
         * sf=.. exact=.. drop=.. dup=.. reorder=.. foreign=.. byteerr=..`. Default 0 = off. */
        if(argc >= 3){ int o=1; uint32_t v=parse_num(argv[2],&o); if(o) g_dmr_patchk = v ? 1u : 0u; }
        puts_("dmr2 transport probe (patchk) = "); puts_(g_dmr_patchk ? "ON" : "off");
        puts_("  (TX must send `hw txpat 4`)\n");
        return;
    }

    if(argc >= 2 && streq(argv[1], "rxcap")){
        /* Raw capture. `dmr2 rxcap 1` arms (zeroes the ring); `dmr2 rxcap 0` disarms; `dmr2 rxcap dump` prints the
         * session (seed/slot/nonce) + the captured raw 9-byte sub-frames for offline replay through
         * aesfh_voice_rx_frame (host tool), so a re-anchor change is scored against a real over's junk/filler, not an
         * isolated-nibble model. A release build (CICADA_RELEASE, `make release`) never prints the seed: the header
         * starts at localslot= and the replay is given the seed itself (replay_over --seed). */
        if(argc >= 3 && streq(argv[2], "dump")){
#ifndef CICADA_RELEASE
            puts_("RXCAP session seed=");
            if(g_vrx.seed){ for(int i=0;i<32;i++) puthex(g_vrx.seed[i],2); } else puts_("(null)");
            puts_(" localslot="); puthex32((uint32_t)g_vrx.local_slot);
#else
            puts_("RXCAP session localslot="); puthex32((uint32_t)g_vrx.local_slot);
#endif
            puts_(" v3_slot=");    puthex32((uint32_t)g_vrx.v3_slot);   /* v3: the key slot (PI-adopted) */
            puts_(" v3_iv=");      puthex32(g_vrx.v3_iv);               /* and the IV in flight (replay takes IV_0 as its nonce arg) */
            puts_(" n="); putdec(g_rxcap_n); puts_("\n");
            for(uint16_t k=0; k<g_rxcap_n; k++){
                puts_("RXCAP "); putdec(k); puts_(": ");
                for(int j=0;j<9;j++) puthex(g_rxcap[(unsigned)k*9u + (unsigned)j],2);
                puts_(" ev=");  puthex(g_rxcap_ev[k],2);   /* trailing tags: host parsers read the 18-hex token and stop at the space */
                puts_(" t=");   puthex(g_rxcap_t[k],4);
                puts_(" rs=");  puthex(g_rxcap_rs[k],2);   /* RSSI hi byte at this delivery */
                puts_("\n");
            }
            puts_("RXCAP end\n");
            return;
        }
        if(argc >= 3 && streq(argv[2], "tx")){ g_rxcap_on = 2u; g_rxcap_n = 0; g_rxcap_seen = 1; echo_rec_drop(); }   /* TX log */
        else if(argc >= 3 && streq(argv[2], "voc")){ g_rxcap_on = 3u; g_rxcap_n = 0; g_rxcap_seen = 1; echo_rec_drop(); }   /* the vocoder's input */
        else if(argc >= 4 && streq(argv[2], "put")){   /* `dmr2 rxcap put <i> <18 hex>...` loads txpat 7's clip (decimal i) */
            uint32_t i = parse_dec(argv[3], MP_DEC_BAD); g_rxcap_on = 4u; echo_rec_drop();   /* held: the clip keeps the ring (no capture, no range-test recording) until `dmr2 rxcap 0` */
            for(int a = 4; a < argc && i < RXCAP_SF; a++, i++){   /* parse_hexbuf (voice.inc.c): 9 bytes exactly, else refused */
                if(parse_hexbuf(argv[a], &g_rxcap[i * 9u], 9) != 9){ puts_("rxcap put: bad frame (18 hex)\n"); return; }
                if(i + 1u > g_rxcap_n) g_rxcap_n = (uint16_t)(i + 1u);
            }
        }
        else if(argc >= 3){ int o=1; uint32_t v=parse_num(argv[2],&o); if(o){ g_rxcap_on = v?1u:0u; echo_rec_drop(); if(v){ g_rxcap_n = 0; g_rxcap_seen = 0; } } }   /* 0 = the ring back to the product: the next received call records over it (dump first) */
        puts_("rxcap="); putdec(g_rxcap_on); puts_(" cap="); putdec(RXCAP_SF); puts_(" n="); putdec(g_rxcap_n); puts_("\n");
        return;
    }
    if(argc >= 2 && streq(argv[1], "svcbus")){   /* retired: see radio_rx_service */
        puts_("dmr2 svcbus is RETIRED: the RX service takes g_bus per tick.\n");
        return;
    }
    if(argc >= 2 && streq(argv[1], "svcprof")){
        /* `dmr2 svcprof`: where the RX service's time goes, per phase, live call only (see the profiler block in
         * voice.inc.c). `dmr2 svcprof 0` (or `reset`) zeroes it. Read with the `con` recipe after a paircap. Per air
         * frame (60 ms) the baseband sends a delivery + a re-inject request, so ticks/decrypt ~= 2 and a tick must
         * average < 30 ms to keep up. */
        if(argc >= 3 && (streq(argv[2], "0") || streq(argv[2], "reset"))){
            memset(g_svcprof, 0, sizeof g_svcprof);
            memset(g_dlvcen, 0, sizeof g_dlvcen); g_dlvcen_len = 0; g_dlvstr_n = 0;   /* delivery census */
            g_svc_rearm_live = g_svc_latch_clr_fresh = g_svc_latch_clr_hold = 0;
            g_svc_latch_bridged = 0; g_svc_rearm_samecall = 0;
            g_rxready_arm_n = 0; g_rxready_arm_live = 0;
            g_svc_lossev = g_svc_lossev_rearm = 0;
            memset(g_svc_rearm_src, 0, sizeof g_svc_rearm_src); g_svc_ralog_n = 0;          /* attribution */
            puts_("svcprof reset\n"); return;
        }
        puts_("SVCPROF live-call only (n / total ms / mean us / max us)\n");
        for(int k = 0; k < SVP_N; k++){
            const svcprof_t *p = &g_svcprof[k];
            puts_("  "); puts_(g_svcprof_name[k]);
            puts_("  n="); putdec(p->n);
            puts_(" tot="); putdec(p->sum_us / 1000u); puts_("ms");
            puts_(" mean="); putdec(p->n ? p->sum_us / p->n : 0u); puts_("us");
            puts_(" max="); putdec(p->max_us); puts_("us\n");
        }
        puts_("DLVCEN every CHAN_D delivery since reset (not live-gated)\n");
        for(int k = 0; k < DC_N; k++){ puts_("  "); puts_(g_dlvcen_name[k]); puts_("="); putdec(g_dlvcen[k]); putc_('\n'); }
        puts_("  REARM mid-call="); putdec(g_svc_rearm_live); puts_(" latch-clr fresh-pass="); putdec(g_svc_latch_clr_fresh);
        puts_(" hold-expired="); putdec(g_svc_latch_clr_hold);
        puts_(" loss-ev="); putdec(g_svc_lossev); puts_(" loss-ev-would-rearm="); putdec(g_svc_lossev_rearm);
        puts_(" reenter-since-boot="); putdec(g_svc_reenter);
        puts_(" onset=tail:"); putdec(g_svc_onset_tail); puts_("/quiet:"); putdec(g_svc_onset_quiet);   /* stock writes nothing at call start */
        puts_(" promo=1:"); putdec(g_rx_promo1); puts_("/2:"); putdec(g_rx_promo2); puts_(" slot-found="); putdec(g_ctl_7f);
        puts_(" pause-bridged="); putdec(g_svc_latch_bridged);   /* mid-call pauses kept as one call */
        puts_(" same-call="); putdec(g_svc_rearm_samecall);
        puts_(" rxready-arm="); putdec(g_rxready_arm_n); puts_(" (live="); putdec(g_rxready_arm_live); puts_(")\n");   /* same-call = re-arms inside one baseband call; rxready-arm = the other crypto-arm site */
        puts_("  REARM-BY event="); putdec(g_svc_rearm_src[1]); puts_(" rssi="); putdec(g_svc_rearm_src[2]);
        puts_(" delivery="); putdec(g_svc_rearm_src[3]); puts_(" sync="); putdec(g_svc_rearm_src[4]);
        puts_(" none="); putdec(g_svc_rearm_src[0]); putc_('\n');
        { unsigned n = g_svc_ralog_n < SVC_RALOG_N ? g_svc_ralog_n : SVC_RALOG_N;   /* oldest first */
          for(unsigned k = 0; k < n; k++){
            unsigned i = (unsigned)(g_svc_ralog_n - n + k) % SVC_RALOG_N;
            puts_("  RA t="); putdec(g_svc_ralog[i].ms); puts_(" src=");
            puts_(g_svc_ralog[i].src == 1 ? "ev" : g_svc_ralog[i].src == 2 ? "rssi" : g_svc_ralog[i].src == 3 ? "dlv"
                  : g_svc_ralog[i].src == 4 ? "sync" : "-");
            if(g_svc_ralog[i].src == 1){ puts_(":0x"); puthex(g_svc_ralog[i].code, 2); }
            puts_(" rssi=0x"); puthex(g_svc_ralog[i].rssi, 2); puts_(" live="); putdec(g_svc_ralog[i].live); putc_('\n'); } }
        puts_("  streams="); putdec(g_dlvstr_n); puts_(" now_ms="); putdec(k_ticks); putc_('\n');
        for(unsigned i = 0; i < g_dlvstr_n && i < DLVSTR_N; i++){
            puts_("  STREAM t0="); putdec(g_dlvstr[i].t0); puts_(" t1="); putdec(g_dlvstr[i].t1);
            puts_(" dur="); putdec(g_dlvstr[i].t1 - g_dlvstr[i].t0); puts_(" n="); putdec(g_dlvstr[i].n);
            puts_(" ev0="); puthex(g_dlvstr[i].ev0, 2); putc_('\n');
        }
        return;
    }
    if(argc >= 2 && streq(argv[1], "role")){
        /* `dmr2 role <0|1>`: the v3 IV_0 role partition (bit 31). The two paired radios must use different roles or
         * they share keystream on matching over indices (bench: TX radio 0, RX radio 1). The role is persisted
         * (v3lease_store.inc.c): set it once per radio; it survives a reboot. Not while a pairing is undecided:
         * confirm stores the live role, so a hand-set one (possibly the peer's) would go into the stored key as
         * "pairing confirmed", the same IV_0 half on both radios under the new key. */
        if(argc >= 3 && (pair_pending() || pwz_active())){
#ifndef ROLE_FAULT_MIDPAIR     /* R-C3 */
            puts_("dmr2 role: REFUSED — a pairing is undecided: it finishes by itself, or `pair cancel`\n"); return;
#endif
        }
        if(argc >= 3){ int o=1; uint32_t v=parse_num(argv[2],&o);
            /* only 0 or 1: storing v & 1 would turn `dmr2 role 2` into role 0, possibly the peer's half (keystream
             * reuse) */
            if(!o || v > 1u){ puts_("dmr2 role: bad role (0 or 1)\n"); return; }
            if(o && ((uint8_t)(v&1u) != v3lease_role() || !v3lease_assigned())){
                if(!v3lease_set_role((uint8_t)(v&1u))) puts_("dmr2 role: WRITE FAILED (E-0602) — the role did NOT persist\n");
                /* The stored key's role follows, or the next boot's reconcile would put the old one back. Not while a
                 * pairing awaits its answer (confirm stores the live role, reject restores the old), and only when the
                 * stored key is the live one: with a hand-set seed in use the role is this session's (the lease log),
                 * and the stored key keeps the role it was paired with. */
                else if(!pair_pending() && radio_cfg_stored_seed_differs())
                    puts_("dmr2 role: set for the LIVE (hand-set) seed only — the stored key keeps its paired role\n");
                else if(!pair_pending() && !radio_cfg_store_key(0, v3lease_role_raw()))
                    puts_("dmr2 role: the stored key's role did NOT save (E-0401) — the next boot reconciles to the old one\n");
            } }
        puts_("dmr2 role = "); putdec(v3lease_role());
        puts_(" (v3 IV_0 bit31; the two radios MUST differ; persisted)");
        puts_(v3lease_assigned() ? " assigned=yes" : " assigned=NO (encrypted v3 overs refused until set)");
        puts_(" refused="); putdec(g_v3_key_refused); puts_(" clock-refused="); putdec(g_rtc_bad_refused); v3lease_show();
        /* what the last key-down drew vs what the TX state holds now (= what the next PI would advertise). They must
         * match after a key-down; a mismatch means something rewrote g_vtx between the draw and the PI. */
        puts_(" last-draw=0x"); puthex(g_v3_last_draw, 8); puts_(" vtx-iv0=0x"); puthex(g_vtx.nonce, 8);
        putc_('\n');
        return;
    }
    if(argc >= 3 && streq(argv[1], "rxprefix")){
        /* Bisection instrument: run the first n steps of dmr_rx_enter and stop, so the caller can read 0x6c after each
         * prefix and find which step makes the SQ_LEVEL reading move (what reads at 0x6c is a latch, not a noise
         * floor: identical across a run and between runs, moving only on a mode entry, so the commit is some step in
         * the arm). It lives here, not in `diag`: arm_table.inc.c is included before this file, so dmr_rx_enter (a
         * table: only functions cross units in this amalgamation) is not in scope there, and `diag` is never referenced
         * by a mode driver. Decimal argument (parse_dec): a step index is a count, so `dmr2 rxprefix 20` is twenty
         * steps. Leaves the radio half-armed by design: read 0x6c, then `dmr2 rx` to return to a defined state. Keys
         * nothing: dmr_rx_enter is the receive arm, with no PA step, no TX step and no WORK_MODE-to-TX transition. */
        uint32_t n = parse_dec(argv[2], MP_DEC_BAD);
        if(n == MP_DEC_BAD || n > 0x7FFFFFFFu){ puts_("dmr2 rxprefix: bad step count (decimal)\n"); return; }
        mon_set_mode(MODE_DMR);              /* so hw_wire_type() picks the DMR type, as a real entry does */
        int ran = run_table_n(dmr_rx_enter, (int)n);
        puts_("dmr2 rxprefix: ran "); putdec((uint32_t)ran);
        puts_(" of a requested "); putdec(n);
        puts_(" step(s) — radio is HALF-ARMED; `dmr2 rx` to restore.\n");
        return;
    }
    /* `dmr2 ptt`: the PTT timeline alone, because `dmr2 stat` is too long to read over the console (the reader
     * truncates it before the timeline at its end). Reads RAM only and takes no bus: safe to call any time. */
    if(argc >= 2 && streq(argv[1], "ptt")){
        ptt_timeline_print();
        return;
    }
    if(argc >= 2 && streq(argv[1], "walkone")){
        /* `dmr2 walkone [n=3] [secs=4] [enc|plain]`: the per-over audio-gate instrument. Drives n walkie-style overs
         * (the same post-over re-arm as the walkie loop) on a plugged radio, printing a settled read-back snapshot
         * after the cold entry (baseline) and after each over. `sct tape wrap` is armed so the baseband + codec wire
         * sequence of the last over's re-arm is captured; dump it with `sct tape dump` and decode host-side
         * (_common.hpi_frames) for the ordered codec route/HPL writes. The snapshot adds what the tape cannot: the
         * AT1846S/GPIO read-back + the codec write shadow + per-over relayed. Warning: keys the PA into the standing
         * dummy load, n x secs, bounded by clamp_keydown + the interlock. Compare baseline vs over here, not by ear. */
        uint32_t n = 3, secs = 4; int enc = 0, npos = 0;
        for(int a = 2; a < argc; a++){
            if(streq(argv[a], "enc")) enc = 1;
            else if(streq(argv[a], "plain")) enc = 0;
            else if(streq(argv[a], "light")){ puts_("dmr2 walkone: the LIGHT re-arm was RETIRED — every over "
                                                    "re-arms through dmr_over()'s cold entry\n"); return; }
            else if(streq(argv[a], "cold"))  { }           /* accepted for old callers: cold is the only re-arm */
            else if(mp_is_numtok(argv[a])){ uint32_t v = parse_dec(argv[a], MP_DEC_BAD);   /* decimal count + seconds */
                   if(v == MP_DEC_BAD){ puts_("dmr2 walkone: bad count/seconds (decimal) — NOT keyed\n"); return; }
                   if(npos > 1){ puts_("dmr2 walkone: a third number (n secs only) — NOT keyed\n"); return; }   /* refused, not dropped */
                   if(npos == 0) n = v; else if(npos == 1) secs = v; npos++; }
#ifndef WALK_FAULT_UNKNOWN_TOKEN     /* R-C3 */
            else { puts_("dmr2 walkone: unknown word '"); puts_(argv[a]); puts_("' (enc | plain | <n> <secs>) — NOT keyed\n"); return; }
#endif
        }
        /* refused, not reshaped: a count or length outside the bounds keys nothing (silently clamping would key a
         * different session from the one asked for), and above the interlock it refuses rather than clamps (the
         * banner would print a number it would not run) */
        if(n < 1 || n > 20 || secs < 2 || secs > MP_PA_INTERLOCK_S){
            puts_("dmr2 walkone: NOT keyed — n 1..20 overs of 2.."); putdec(MP_PA_INTERLOCK_S); puts_(" s each (decimal)\n"); return; }
        engine_ctx c = { .cc = (uint8_t)(g_dmr_cc & 0x0f), .khz = g_cur_khz, .enc = enc,
                         .hold_ms = clamp_keydown(secs) * 1000u };
        puts_("dmr2 walkone: audio-gate INSTRUMENT — "); putdec(n); puts_(" over(s), ");
        putdec(secs); puts_("s each, "); puts_(enc ? "ENCRYPTED" : "plain");
        puts_(", re-arm=warm tail (dmr_over)");
        puts_("  (KEYS THE PA -> dummy load)\n");
        puts_("  ⓘ baseline 'cold' snapshot = the cold entry; the overs use the selected re-arm. A field"
              " that DIFFERS from 'cold' after an over is the re-arm's defect, MEASURED.\n");
        g_tape_wrap = 1; g_tape_on = 1; g_tape_n = 0;   /* keep the LAST window = the last over's re-arm */
        DMR_DRIVER.enter(&c);                            /* cold entry = the baseline gate state */
        walkone_settle();                                /* let the squelch poll settle PA7 */
        walkone_snap("cold", -1);
        for(uint32_t i = 1; i <= n; i++){
            if(io_abort_requested() || io_abort_latched()){ puts_("  (aborted)\n"); break; }
            engine_ctx tx = c; tx.hold_ms = clamp_keydown(secs) * 1000u;
            /* each over keys the live channel, as the walkie does: `c` is the command's start, and a park that expired
             * between overs or an FH hop would leave every later over (and its re-arm) on the rendezvous / the start
             * channel, tracing a different over from the one the walkie and the button run (R-U1) */
#ifndef WALK_FAULT_START_CHANNEL     /* R-C3 */
            tx.khz = g_cur_khz; tx.cc = (uint8_t)(g_dmr_cc & 0x0f);
#endif
            uint32_t f0 = g_fault_tot;
            { const over_policy pol = { .end_on_release = 0, .record_press = 0, .t0 = 0 };
              dmr_over(&tx, &pol); }                     /* the same over (and re-arm) as the button */
            walkone_settle();
            char t[8]; t[0]='o'; t[1]='v'; t[2]='e'; t[3]='r'; t[4]=(char)('0'+(i%10)); t[5]=0;
            walkone_snap(t, (int32_t)(g_fault_tot - f0));
        }
        g_tape_on = 0;               /* stop the tape before the teardown, so its wrap window holds the
                                      * last over's re-arm, not DMR_DRIVER.leave's HPI (a re-arm longer than the
                                      * window wraps, so its route write shows in the shadow, not the tape: expected) */
        DMR_DRIVER.leave(&c);
        puts_("  READ: compare 'cold' vs each 'over' — a field that DIFFERS is the re-arm's defect.\n");
        puts_("    PA7=1 at idle (no carrier) = amp on -> sidetone if route=mic. route=0x04 = mic bypass.\n");
        puts_("    sct 3e must be 0c (relay-IN) + 19=02 for RX to decode. `sct tape dump` = the wire.\n");
        return;
    }
    if(argc >= 2 && streq(argv[1], "stat")){
        /* Post-hoc RX telemetry: an ear test needs the radio unplugged (PA11/PA12 are the speaker/mic contacts), which
         * kills the serial console, so a listen's end-of-run report is lost for exactly those runs. These counters are
         * globals and survive the run: replug and read them here to tell "never received" from "received and decoded
         * but could not output". Values are absolute since boot (not per-run deltas): compare against a `dmr2 stat`
         * taken before the run (R-M1). */
        puts_("dmr2 stat: ABSOLUTE counters since boot (not per-run deltas) — take one before AND after\n");
        { static const char *W[6] = {"ran","sctcap","tx-active","console-owns","hpi-down","not-armed"};
          puts_("  svc-ticks="); putdec(g_radio_svc_ticks);
          puts_(" svc-state="); puts_(W[g_radio_svc_why < 6 ? g_radio_svc_why : 4]);
          /* carrier-continuity engagement (see the decls): carr-arm / carr-hold delta > 0 proves the stay fired;
           * svc-rssi-hi >= 0x48 proves RF reached the service loop at carrier strength */
          puts_(" carr-arm="); putdec(g_svc_carrier_arm);
          puts_(" carr-hold="); putdec(g_svc_carrier_hold);
          puts_(" svc-reenter="); putdec(g_svc_reenter);
          puts_(" svc-rxrearm="); putdec(g_svc_rxrearm);   /* event-driven idle CARRIER_READY re-arms */
          puts_(" svc-rssi-hi=0x"); puthex(g_svc_rssi_loop_hi, 2);
          /* times the mode-arm generation guard re-entered DMR because the baseband had been reset: 0 on a healthy
           * radio; > 0 means the chip was reset and the service recovered */
          puts_(" rearms="); putdec(g_radio_rearms);
          /* The two generations side by side: armgen = the baseband lifetime the current DMR RX arm was stamped
           * under; sctgen = the live lifetime counter (bumped in sct_reset_stock). Equal => the chip really was entered
           * on this lifetime; unequal => the arm is stale. If sctgen does not move across a `sct boot 0`, the reset
           * does not bump it and the generation signal is unfit. */
          puts_(" armgen="); putdec(g_radio_arm_gen);
          puts_(" sct-reloads="); putdec(g_radio_reloads); puts_(" rearm-stale="); putdec(g_svc_rearm_stale); puts_(" rearm-moved="); putdec(g_svc_rearm_moved);
          puts_(" sctgen="); putdec(g_sct_gen);
          /* the dead-baseband detector: unsolicited 17-01 this lifetime / since boot, and the latch */
          puts_(" sct-unsol="); putdec(g_sct_unsol_rst); puts_("/"); putdec(g_sct_unsol_tot);
          puts_(" sct-dead="); putdec(g_sct_dead);
          puts_(" bus-unowned="); putdec(g_hpi_unowned);   /* must be 0 */
          puts_(" armed="); putdec(g_mode_armed);
          puts_(" keeparm="); putdec(g_keeparm_n);   /* service mode re-arms since boot */
          /* The tuned frequency: a boot-armed radio listens on whatever the boot arm restored, and without this
           * "tuned somewhere else" cannot be told from "tuned right but deaf". */
          puts_(" khz="); putdec(g_cur_khz);
          /* Did the tick reach the wire? chan_d_recv_raw returns -1 without reading a byte when chand_wait_ready_ms()
           * expires, so "no traffic" has two causes:
           *   cd-calls == 0                      -> the tick never reached chan_d_recv at all
           *   cd-calls > 0, notready ~= calls    -> HPI_RDY never asserts: the baseband has nothing to say
           *   cd-calls > 0, notready low         -> it is reading; the fault is downstream */
          puts_(" cd-calls="); putdec(g_cd_calls);
          puts_(" cd-notready="); putdec(g_cd_notready);
          puts_(" cd-nohdr="); putdec(g_cd_nohdr); puts_(" cd-stale="); putdec(g_cd_stale);
          puts_(" sct-rpt="); putdec(g_sct_rpt_reload_n); putc_('/'); putdec(g_sct_rpt_rearm_n);   /* reload/rearm */
          puts_(" acted="); putdec(g_sct_rpt_reloads); putc_('/'); putdec(g_sct_rpt_rearms);
          puts_(" leave-noterm="); putdec(g_leave_idle_noterm);   /* un-keyed leaves: no terminator aired */
          puts_(" leave-term-once="); putdec(g_leave_term_skipped);   /* leaves after the un-key's own terminator */
          puts_(" txk-refused="); putdec(g_txk_refused);          /* keys refused (band/battery), no over aired */
          /* The inbound route split: g_cd_from_stash counts frames chan_d_recv popped from g_cdstash (lifted off the
           * bus by sct_drain_frames inside sct_send_raw, a side effect of an outbound send) against cd-calls /
           * cd-notready, the direct bus reads. The stash is a minor route (9 of ~198 deliveries on a console listen);
           * deliveries come from the direct bus read. */
          puts_(" stash="); putdec(g_cd_from_stash);
          puts_(" sct-ok="); putdec(g_sct_ok); puts_(" sct-dry="); putdec(g_sct_dry);
          puts_(" sct-silent="); putdec(g_sct_silent);
          puts_(" arm-ok="); putdec(g_boot_arm_okn);
          puts_(" arm-exp="); putdec(g_arm_expected);
          puts_(" arm-miss="); putdec(g_arm_missed);
          puts_(" arm-exempt="); putdec(g_arm_exempt);
          puts_(" arm-skip="); putdec(g_arm_skipped);
          puts_(" arm-gated="); putdec(g_arm_gated);   /* suppressed by the dirty-field gate */
          puts_(" svc-covered="); putdec(g_svc_reenter_covered);   /* sessions the cooldown's re-arm covered */
          /* the bus, the other half of press -> RF: max-hold names the longest holder by call site, max-wait the
           * longest waiter; a long hold means shorten that section, a long wait with a short hold means the lock is
           * unfair */
          { puts_("\n  bus: max-hold "); putdec(g_bus_hold_max); puts_("ms @");
            puts_base(g_bus_hold_who); putc_(':'); putdec(g_bus_hold_line);
            puts_("   max-wait "); putdec(g_bus_wait_max); puts_("ms @");
            puts_base(g_bus_wait_who); putc_(':'); putdec(g_bus_wait_line);
            puts_("   handoffs "); putdec(g_bus_handoffs);   /* unlocks that yielded to a waiting thread */
          { uint32_t k0 = g_sctlife_n > SCTLIFE_N ? g_sctlife_n - SCTLIFE_N : 0u;   /* who started each lifetime */
            puts_("\n  sct lifetimes (last "); putdec(g_sctlife_n - k0); puts_(" of "); putdec(g_sctlife_n); puts_("):");
            for (uint32_t k = k0; k < g_sctlife_n; k++) { const sctlife_t *e = &g_sctlife[k % SCTLIFE_N];
              puts_(" ["); putdec(e->at_ms); puts_("ms "); puts_(e->why ? e->why : "?"); puts_(" th"); putdec(e->th);
              if (e->cmd[0]) { puts_(" cmd='"); puts_(e->cmd); putc_('\''); } putc_(']'); }
            }
            /* the service pass by section (max since boot + when, and runs >= BUS_LONG_MS), then the last BUS_LONG_N
             * holds >= BUS_LONG_MS by site + end time (g_boot_ms; `uptime` gives now) */
            puts_("\n  svc sections (max ms @end / runs>=500ms):");
            for(int _i = 0; _i < SVS__N; _i++){
                puts_(" "); puts_(SVS_NAME[_i]); putc_('='); putdec(g_svs_max[_i]);
                putc_('@'); putdec(g_svs_max_end[_i]); putc_('/'); putdec(g_svs_long_n[_i]); }
            puts_("\n  bus holds>=500ms: "); putdec(g_bus_long_n); puts_("  now="); putdec(g_boot_ms);
            for(uint32_t _k = 0; _k < g_bus_long_n && _k < BUS_LONG_N; _k++){
                const bus_long_t *_e = &g_bus_long[(g_bus_long_n - 1u - _k) % BUS_LONG_N];
                puts_("\n    "); putdec(_e->hold_ms); puts_("ms ended "); putdec(_e->end_ms); puts_(" @");
                puts_base(_e->who); putc_(':'); putdec(_e->line); } }
          puts_(" arm-echo-polls="); putdec(g_arm_echo_polls); /* polls, not ms; worst single echo */
          putc_('\n'); ptt_timeline_print();   /* the last press, stage by stage from the button */
          /* The echo guard's score: miss > 0 with hit = 0 means the guard times out every arm (a preceding converge's
           * generic drain already took the echo). Cumulative nhit/nmiss cover every sct_wait_field_echo caller (the
           * ST_RAW mode-3 waits too), so the two together separate the guard from the rest. */
          puts_(" echo-guard: hit="); putdec(g_arm_echog_hit);
          puts_(" miss="); putdec(g_arm_echog_miss);
          puts_("  all-echo-waits: hit="); putdec(g_rx_echo_nhit);
          puts_(" miss="); putdec(g_rx_echo_nmiss);
          /* per step: which fields cost the time. Only steps >= 5 ms are listed. Format t<type>f<field>=<ms>. */
          { puts_("\n  key-up split (last/max over "); putdec(g_ha_n); puts_(" keys): bus-wait=");
            putdec(g_ha_last[0]); putc_('/'); putdec(g_ha_max[0]); puts_(" rf_tx_carrier=");
            putdec(g_ha_last[1]); putc_('/'); putdec(g_ha_max[1]); puts_(" (relock-wait last/max="); putdec(g_key_relock_ms); putc_('/'); putdec(g_key_relock_max);
            puts_(" timed-out="); putdec(g_key_relock_rep); puts_(") converge="); putdec(g_ha_last[2]); putc_('/');
            putdec(g_ha_max[2]); puts_(" ms  slotgate+rest(last)=");
            { uint32_t s3 = g_ha_last[0] + g_ha_last[1] + g_ha_last[2];
              putdec(g_txk_apply_ms > s3 ? g_txk_apply_ms - s3 : 0u); } puts_(" ms");
            puts_("\n  tx_key: hw_apply="); putdec(g_txk_apply_ms);
            puts_("ms arm="); putdec(g_txk_arm_ms);
            puts_("ms  to-first-burst="); putdec(g_txk_rf_ms);
            puts_("ms  <- THE instant stock's 118 ms measures to");
            arm_prof_print("\n  txarm-steps(>=5ms):", &g_prof_tx);
            /* the pre-key entry, snapshotted by the PTT caller (main.c): the live ring by then holds the un-key
             * re-arm's steps (same table, a different starting baseband state, so different costs) */
            arm_prof_print("\n  enter-steps(>=5ms):", &g_prof_enter); }
          /* labelled for what it is: the live ring, i.e. whichever table ran last (after a PTT over, the un-key
           * re-arm, not the pre-key entry, which has its own snapshot above) */
          { uint32_t tot = 0; puts_("\n  last-arm-steps(>=5ms, = the table that ran LAST):");
            for(unsigned i = 0; i < g_armt_n; i++){
                tot += g_armt_ms[i];
                if(g_armt_ms[i] < 5u) continue;
                arm_time_print1(g_armt_kind[i], g_armt_type[i], g_armt_fid[i], g_armt_ms[i]);
            }
            puts_("  steps="); putdec(g_armt_n);
            puts_(" total="); putdec(tot); puts_("ms"); }
          { puts_("\n  arm-miss-who:");        /* sends that EXPECTED a reply (stock's rule) and got none */
            for(int i = 0; i < ARM_MISS_N; i++){
                int k = (g_arm_miss_w + i) % ARM_MISS_N;
                if(!g_arm_miss_mode[k]) continue;
                puts_(" t"); puthex(g_arm_miss_type[k], 2);
                puts_("f"); puthex(g_arm_miss_fid[k], 2);
                puts_("m"); putdec(g_arm_miss_mode[k]);
            } }
          { puts_("\n  sct-silent-who:");            /* the last few unanswered (tag, field) */
            for(int i = 0; i < SCT_SIL_N; i++){
                int k = (g_sct_sil_w + i) % SCT_SIL_N;
                if(!g_sct_sil_tag[k]) continue;
                puts_(" "); puts_(g_sct_sil_tag[k]); puts_("@L"); putdec(g_sct_sil_line[k]);
                puts_(":t"); puthex(g_sct_sil_type[k], 2); puts_("f"); puthex(g_sct_sil_fid[k], 2);
            } }
          puts_(" rssi="); puthex((uint8_t)(g_radio_rssi >> 8), 2); 
            puts_(" rssi-peak="); puthex((uint8_t)(g_radio_rssi_peak >> 8), 2);
            puts_(" sq-peak="); puthex(g_radio_sq_peak, 4);
            puts_(" pll="); puthex(g_radio_pll_rx, 4);
            puts_(" pllunlk="); putdec(g_radio_pll_unlk);
            puts_(" recal-flick="); putdec(g_rx_recal_flick);   /* entry verifies that saw a flicker */
            puts_(" recal-n=");     putdec(g_rx_recal_n);       /* re-cals issued to stabilise the entry lock */
            puts_(" recal-fail=");  putdec(g_rx_recal_fail);    /* still flickering after the budget (re-cal can't fix) */
            putc_('\n'); }   /* RX PLL lock (reg 0x0d): unlock + entry-cal-verify counts */
        puts_("  rx-delivered="); putdec(g_dmr_rxdlv);
        puts_(" rx-decoded=");    putdec(g_dmr_rxdec);
        puts_(" rx-reinjected="); putdec(g_dmr_rxreinj);
        puts_(" rx-dropped="); putdec(g_dmr_rxdrop);
        puts_(" rx-underrun-fills="); putdec(g_dmr_rxunder);
        puts_(" listened=");      putdec(g_dmr_rxms); puts_("ms\n");
        /* where each re-inject was sent from (since boot, R-M1): stock sends on the delivery that answers a latched
         * request */
        puts_("  rx-inject: on-delivery="); putdec(g_rx_inj_dlv);
        puts_(" on-request(starve)="); putdec(g_rx_inj_req);
        puts_(" latched-now=");   putc_(g_rx_req_latched ? '1' : '0'); putc_('\n');
        puts_("  acquire=");        if(g_dmr_rxttfd) putdec(g_dmr_rxttfd); else puts_("NEVER");
        puts_("ms to 1st delivery  active-span=");
        putdec(g_dmr_rxttfd ? (g_dmr_rxlast - g_dmr_rxt0 - g_dmr_rxttfd) : 0u); puts_("ms\n");
        puts_("  slot-found=");   putdec(g_ctl_7f);
        puts_(" trans=");         putdec(g_dmr_rxtrans);
        puts_(" rx-events=");     putdec(g_cd_ev_n);
        puts_(" last-ev=0x");     puthex(g_cd_last_ev, 2);
        puts_(" sct-naks=");      putdec(g_sct_naks);
        puts_(" last-ec=0x");     puthex(g_sct_last_ec, 2); putc_('\n');
        /* the shared PI reporter (the console listen prints the same), so the two sites cannot drift: pi-seeds is what
         * tells "PI decoded but never seeded" (ciphertext-shaped noise) from a seeded session */
        dmr_pi_report();
    dmr_rx_decrypt_report();   /* the same report the console listen prints */
        lc77_census_print(0, 0u);
        ctl_print();                  /* call-start timeline */
        tx_relay_report();            /* the last over's relay */
        puts_("  ev-hist:");
        for(int i = 0; i < EV_HIST_N; i++) if(g_ev_hist[i]){ puts_(" 0x"); puthex((uint8_t)i, 2); puts_("="); putdec(g_ev_hist[i]); }
    if(g_ev_other){ puts_(" other(>=0x20)="); putdec(g_ev_other); puts_(" last=0x"); puthex(g_ev_other_code, 2); }
        putc_('\n');
        puts_("  READ: delivered>0 = the SCT HANDED US VOICE (reception+demod fine; any silence is OUTPUT-side).\n"
              "        delivered=0 with slot-found>0 = synced but the SCT delivered nothing (delivery config).\n"
              "        slot-found=0 = never synced — reception/frequency, NOT the audio path.\n");
        return;
    }
    if(argc >= 2 && streq(argv[1], "stop")){
        /* `dmr2 stop`: the driver's real teardown (DMR_DRIVER.leave, hw_leave_dmr_tx). Not a no-op when idle: it airs
         * a 0x43/0x02 terminator burst to the baseband, disarms the slot gate (idempotent: early-returns if never
         * armed) and converges the chain to HW_RX, so it is PA-safe (everything drives toward un-keyed + RX) but does
         * reconfigure the RF chain (oracle_prefill reads its state before stop for this reason). The next recipe
         * measures the radio this leaves behind: hw_leave_dmr_tx clears g_mode_armed, and keep-armed returns the radio
         * to receive (a listening radio left at WORK_MODE=0 with the flag still 1 would be deaf and claim to listen).
         * */
        g_dmr_ptt_walkie = 0;                       /* a stop must also end walkie hold-to-talk */
        /* ...and a pending `ptt sim` schedule, with the PTT locked out until a release (as `pa safe`): in every mode,
         * before the FM early return, or the schedule's next press would key the front-panel over after the teardown */
#ifndef DMR2STOP_FAULT_KEEPS_PTT_SIM     /* R-C3: check_panel_thread rule 12 fails */
        g_ptt_sim_n = 0u; g_ptt_lockout = 1u; g_ptt_rel = 0u;
#endif
        /* Not in FM: benchctl's teardown runs `dmr2 stop` whatever the mode, and on an FM radio the DMR leave would
         * send WORK_MODE 00 + three codec writes, idling the baseband receiver with nothing to re-arm it in FM (the
         * radio sits on its FM channel deaf after every bench run). Outside DMR there is no DMR call to tear down; `pa
         * safe` (also in the teardown) is the PA guarantee. */
        if(g_mode != MODE_DMR){ puts_("dmr2 stop: not in DMR — nothing torn down (receiver left as it is); walkie off.\n"); return; }   /* same success token benchctl reads */
        engine_ctx c = { .cc = (uint8_t)(g_dmr_cc & 0x0f), .khz = g_cur_khz, .enc = 0,
                         .nonce = 0u, .hold_ms = 0u };
        DMR_DRIVER.leave(&c);
        dmr_rx_sd_drop();   /* a torn-down receiver has no self-decoded call up (the next arm would have closed it) */
        puts_("dmr2 stop: DMR torn down (un-keyed + idle); walkie off.\n");
        return;
    }
    if(argc >= 2 && streq(argv[1], "ber")){
        /* dmr2 ber [debug] [secs]: the baseband's self-generated test pattern, no host framing, no vocoder. parse_num
         * is hex (project convention): pass 0b for decimal 11, or d11. */
        uint8_t dbg = 0x0Bu; uint32_t secs = 5u;
        if(argc > 2){ int o = 1; uint32_t v = parse_num(argv[2], &o);
                      /* refused, not defaulted or truncated (a typo must not key a different pattern) */
                      if(!o || v > 0xFFu){ puts_("dmr2 ber: bad debug byte (hex 0..FF) — NOT keyed\n"); return; }
                      dbg = (uint8_t)v; }
        if(argc > 3){ secs = parse_dec(argv[3], MP_DEC_BAD);   /* the seconds are decimal; dbg stays hex */
                      if(secs == MP_DEC_BAD){ puts_("dmr2 ber: bad seconds (decimal) — NOT keyed\n"); return; } }
        secs = clamp_keydown(secs);                       /* safety cap: the same one every keyed path uses */
        engine_ctx c = { .cc = (uint8_t)(g_dmr_cc & 0x0f), .khz = g_cur_khz, .enc = 0,
                         .nonce = 0u, .hold_ms = secs * 1000u };
        puts_("dmr2 ber: WORK_MODE=TX Debug=0x"); puthex(dbg, 2);
        puts_(" HELD (no LC, no burst, no cycle) for "); putdec(secs); puts_(" s  [DUMMY LOAD]\n");
        DMR_DRIVER.enter(&c);                             /* SCT into DMR + tune (as `dmr2 tx` does)   */
        g_arm_ctx.enc = 0; g_arm_ctx.cc = c.cc; g_arm_ctx.khz = c.khz;
        mon_set_mode(MODE_DMR);                          /* before any converge -> wire type 0x05      */
        { uint8_t apc = rf_apc_eff(c.khz); uint8_t cap = rf_apc_turbo_cap(c.khz); if(apc > cap) apc = cap;
          hw_target tx = { .khz = c.khz, .dir = HW_TX, .narrow = 1, .apc = apc }; hw_apply(&tx); }
        if(!g_tx_active){ g_txk_refused++; puts_("dmr2 ber: key REFUSED (band / battery / power-off) — nothing armed\n"); return; }
        run_table(dmr_ber_arm);                           /* modulator setup ONLY — no call is opened   */
        /* WORK_MODE as type 0x00 (control), not 0x05: the CT3258 app note sends the debug WORK_MODE on the control
         * path, and on type 0x05 the Debug byte is dropped (Debug=9 and Debug=1 then look identical: no test signal).
         * Bytes: 18 02 00 <dbg>. */
        { uint8_t f[4] = { 0x18, 0x02, 0x00, dbg }; sct_send(0x00, f, 4);
          int wr = sct_wait_drain("berwm", SCT_ACK_MS, 40, 0);
          puts_("  WORK_MODE=TX(type00) resp: ");
          puts_((wr & 2) ? "NAK" : (wr & 1) ? "ACK/echo" : "no-reply"); puts_("\n"); }
        if(dbg == 0x02u){       /* raw 4FSK FS1 needs its pattern, or the generator has nothing to send */
            uint8_t fs[7] = { 0x4C, 0x77, 0x77, 0x77, 0x77, 0x77, 0x77 };
            sct_send(0x03, fs, 7); sct_wait_drain("fspat", SCT_ACK_MS, 20, 0);
            puts_("  + DMPR_FS_TR2 (0x4C = 77 x6): 4FSK deviation pattern\n");
        }
        { uint32_t last = DWT_CYCCNT, elapsed = 0, beat = DWT_CYCCNT, repay = DWT_CYCCNT;
          for(;;){
              if(io_abort_requested() || io_abort_latched()) break;
              /* the cap / interlock end this hold too, and the PLL is polled through it (the console holds g_bus, so
               * the service's watchdog never runs): without it a trip would force the PA off while the loop held the
               * bus (the radio deaf) for the rest of the window, then print a keyed time that never happened */
#ifndef BER_FAULT_HOLD_IGNORES_TRIP     /* R-C3 */
              if(g_keydown_tripped || g_pa_tripped || !g_tx_active){ g_keydown_tripped = 0u; puts_("  Warning: PA INTERLOCK / cap (un-keyed)\n"); break; }
              /* the opt-in TOT ends this key too, as it ends the sustain and fm_over (hw_apply armed it) */
              if(hw_tot_expired()){ puts_("  Warning: TOT expired (un-keyed)\n"); break; }
              pll_watchdog_tx_tick();
              /* as `hop tx`: repaid on the relock, polled at `hop tx`'s 1 ms, not every spin (an AT1846S
               * I2C read per iteration while the drive is owed) */
              if(g_hop_drive_owed && (uint32_t)((DWT_CYCCNT - repay) / CYCLES_PER_MS) >= 1u){
                  repay = DWT_CYCCNT; if(rf_pll_locked()) (void)pll_repay_owed(); }
#endif
              if(elapsed_ms_step(&last, &elapsed) >= c.hold_ms) break;
              if((uint32_t)((DWT_CYCCNT - beat) / CYCLES_PER_MS) >= 1000u){ beat = DWT_CYCCNT; putc_('.'); }
              wdt_kick();
          }
          g_dmr_keyed = elapsed;
          puts_("\n  held "); putdec(elapsed); puts_(" ms\n");
          /* a keyed repair that never relocked left the PA undriven: say so, as rf_tx_timed does (txcarrier /
           * tsacarrier measure on this key and must not score an undriven window as a carrier) */
          if(g_hop_drive_owed) puts_("  Warning: the drive was held (PLL unlocked) and never repaid — NO carrier for part of this key\n"); }
        hw_leave_dmr_tx(c.khz, c.cc);                     /* single-owner un-key + idle                 */
        puts_("dmr2 ber: done (un-keyed).\n");
        return;
    }
    if(argc >= 2 && streq(argv[1], "clearrx")){
        /* `dmr2 clearrx [relay|stock]`: the menu's Security > Clear RX through its setter (menu_set, R-U1). Relay = the
         * MCU relay on every received call; Stock = with encryption off the baseband decodes by itself, as stock's
         * clear channel does. With encryption on both relay. Applies at the next re-arm (idle: the next call). */
        if(argc > 2){
            uint32_t v = streq(argv[2], "relay") ? 0u : streq(argv[2], "stock") ? 1u : 9u;
            if(v > 1u){ puts_("dmr2 clearrx: relay | stock — unchanged\n"); return; }
            /* the setter QUEUES (the drain applies it on the next idle tick), so the state is NOT echoed here — it would be
             * the old value. As every sibling console setter (dmr2 ts, rtc autosync, hw tot): say so, and return. */
            puts_(menu_set(SET_CLEAR_RX, v) ? "Clear RX set (applies on the next idle tick; the RX re-arms to it at the next call)\n"
                                            : "dmr2 clearrx: REFUSED\n");
            return;
        }
        puts_("Clear RX = "); puts_(g_rx_clear_stock ? "Stock" : "Always relay");
        puts_("  encryption="); puts_(g_enc_on ? "on" : "off");
        puts_("  wanted="); puts_(dmr_rx_relay_wanted((uint8_t)(g_enc_on ? 1u : 0u)) ? "relay" : "self-decode");
        puts_("  armed="); puts_(g_rx_arm_relay ? "relay" : "self-decode"); putc_('\n');
        /* the self-decoded call (since boot, R-M1: report deltas): opens = closes when none is up */
        puts_("  self-decode calls: opens="); putdec(g_rx_sd_opens); puts_(" closes="); putdec(g_rx_sd_closes);
        puts_(" up="); putc_(g_rx_sd_call ? '1' : '0');
        puts_("  unanswered-requests="); putdec(g_rx_sd_unans);
        puts_("  call-active="); putc_(radio_rx_call_active() ? '1' : '0');
        puts_("  torn-down="); putdec(g_rx_sd_drops);   /* closes that were a teardown (key, reset, stop), no hold */
        putc_('\n');
        puts_("  HPL gate: unmuted="); putc_(g_rx_hpl_unmuted ? '1' : '0');   /* the gate's openings by trigger */
        puts_("  opened-by ev10="); putdec(g_rx_hpl_by_ev10); puts_(" voice-lc="); putdec(g_rx_hpl_by_lc);
        puts_(" onset-tail="); putdec(g_svc_onset_tail); puts_("  mutes(0x0d)="); putdec(g_rx_hpl_mutes);
        puts_(" nak="); putdec(g_rx_hpl_naks); putc_('\n');
        return;
    }
    if(argc >= 2 && streq(argv[1], "txtail")){
        /* `dmr2 txtail`: override the 0x39 tail (VAR6 / DIGI_R_GAIN); the driver reaches the same code (dmr_s_modcal
         * -> dmr_send_modcal(khz) reads g_dmr_txtail). eyesweep sweeps it and benchctl's knob table guards its
         * default. 0 (default) = compute VAR6 from this radio's NAND cal. A literal here is a bug unless running a
         * deliberate A/B: another radio's number (0x1216, ~3x this unit's own cal words) breaks the Voice LC header. */
        if(argc > 2){ int o = 1; uint32_t v = parse_num(argv[2], &o);   /* refused, not ignored */
                      if(!o || v > 0xFFFFu){ puts_("dmr2 txtail: bad value (hex 0..FFFF; 0 = per-unit cal) — unchanged\n"); return; }
                      g_dmr_txtail = (uint16_t)v; }
        puts_("DMR TX 0x39 tail (VAR6) = 0x"); puthex(g_dmr_txtail, 4);
        puts_(g_dmr_txtail ? " — EXPLICIT OVERRIDE (bench A/B only)\n"
                           : " = PER-UNIT: VAR6 comes from THIS radio's cal\n");
        return;
    }
    puts_("dmr2 stop                — tear down DMR (un-key + idle); ends walkie. Safe when idle\n"
          "dmr2 clearrx [relay|stock] — receive path with encryption OFF (= Security > Clear RX): relay | stock\n"
          "dmr2 tx [secs] [plain]   — clean DMR-TX driver (default ENCRYPTED; `plain` relays AMBE verbatim)\n"
          "dmr2 rx [secs] [plain] [ptt] — clean DMR-RX driver (default ENCRYPTED decrypt+re-inject;\n"
          "                           `plain` re-injects verbatim — the audio elimination rung;\n"
          "                           `ptt` = WALKIE hold-to-talk: listens FOREVER (secs ignored), TX while the\n"
          "                           front-panel PTT is held, release to listen. Run on BOTH radios.)\n"
          "dmr2 stat                — reprint the LAST run's RX counters (survives unplug; read after replug)\n"
          "dmr2 patchk [0|1]        — L3/L4 transport probe: check delivered sub-frames vs the TX's\n"
          "                           sequenced known pattern (TX sends `hw txpat 4`); drop/dup/reorder/BER\n"
          "dmr2 vbert [on|off|reset|show|autocap 0|1] — STREAMING BERT receiver (TX sends `hw txpat 6`): every recovered\n"
          "                           sub-frame's 49 info bits vs the sender's position pattern — ok/muted/unmatched/\n"
          "                           lost/dup/reord/bit errors, per bit position; khz= for the host's per-channel view.\n");
}

/* The boot arm runs on the service thread, not inside boot (R-B8). USB enumeration on this MCU is serviced by
 * polling: nothing answers the host until a loop calls usb_cdc_poll(). An enter() called from main() before the RTOS
 * starts blocks on the baseband, and a hung baseband bank (a documented condition on these radios) then leaves the
 * host's enumeration unanswered: the radio does not appear on USB at all (descriptor read error -71, "unable to
 * enumerate"), state-dependent, not build-dependent. A radio that cannot enumerate cannot be reflashed over `dfu`
 * either, so that would brick the console and the recovery path with it. Running before the RTOS buys only a lock
 * that is not needed (g_bus is recursive, and t_service already holds it).
 * So boot only records the intent; t_service performs it on its first tick, ~100 ms later, with the console, USB
 * polling and the fault machinery all live. If the baseband is hung the arm fails loudly through devfail /
 * ui_notify instead of silently taking USB down, and the operator still has a REPL to diagnose from. Not armed on
 * the ESC single-thread recovery path, because t_service never runs there: recovery mode should be inert. */
static volatile uint8_t g_boot_arm_pending = 0;
/* 1 = the boot arm main() queued has reached its first verdict (ok, failed, or given up), or none was queued.
 * One-shot: set, never cleared. Read by tone_req_blocked() (tones.inc.c): no tone may start before it, because a
 * tone's hw_unmute() converges the engine shadow, and the first one after a power-up would send the whole receive
 * front into a baseband that has not had its cold entry, ahead of the AMBE VOCODER_SEL load. */
static volatile uint8_t g_boot_arm_done = 0;
/* the pending arm is a power-up into an FM channel (main.c): when it lands, take the warm switch to FM
 * (boot_arm_fm_done). Set only by main()'s FM boot branch; cleared only by boot_arm_fm_done, on every exit of the
 * arm. */
static volatile uint8_t g_boot_arm_to_fm = 0;
/* (g_boot_fm_warm / g_boot_fm_fallback: audio.inc.c, beside the FM entry counters `audio ste` prints) */
/* The generation guard must reload, not wait. When the pending arm was queued because the baseband was reset under
 * the radio (g_radio_arm_gen != g_sct_gen: `rf full` / rf_poweron's PD6 pulse), the chip sits in its boot loader and
 * never answers sct_answers() on its own: waiting BOOT_ARM_WAIT_MS would raise E-0202 (0xB0) and leave the radio deaf.
 * Stock loads the baseband after every power-up reset, so this path does too: sct_boot(), the one loader (its
 * load-once guard asks the chip first, so a chip that is in fact running is not reloaded). The boot arm keeps its
 * wait: at boot the loader is audio_boot_seq's own stream, still in flight. (The counters / flag are declared with
 * g_radio_arm_gen, above: used before this point.) */

/* Called from t_service with g_bus held. One-shot. sct_answers() lives in sct.inc.c (an SCT primitive: it calls
 * nothing but sct_query), so the load-once guard in sct_boot() and the `schedhost` host self-check can both see it. */

static uint32_t g_boot_arm_t0    = 0;   /* k_ticks when the arm request was first serviced */
static uint8_t  g_boot_arm_tries = 0;
#define BOOT_ARM_WAIT_MS  8000u         /* how long to wait for the SCT to come up before giving up */
#define BOOT_ARM_MAX_TRY  3u
#define SCT_BANK_SETTLE_MS 10000u   /* a bank left this soon after it loaded can wedge the baseband
                                     * (the 17-01 loop): wait. 10 s is the spacing measured clean (sct boot 1 ->
                                     * 10 s -> sct boot 0 = 07BA); back-to-back wedged. */
static uint32_t g_sct_wrong_tk = 0;   /* k_ticks when boot_arm_service first saw a non-operational bank loaded (0 = not now) */
/* Keep-armed. radio_rx_service() self-arms the crypto context but never the mode (it only reads g_mode_armed at its
 * gate); the sole writer of g_mode_armed = 1 is dmr_drv_enter(), reached only from this boot arm and console
 * commands. So any disarm (dmr_drv_tx_key, tx-unkey, rx-leave) would leave a boot-armed / front-panel radio
 * permanently deaf, with nothing service-side to re-enter. The keep-armed block at the top of boot_arm_service()
 * re-asserts the mode arm when the radio is idle in DMR but not armed, reusing all of this function's verify/retry
 * (R-S5): immediate on the disarm edge (fast walkie recovery), then rate-limited to KEEPARM_RETRY_MS so a
 * persistently unanswering baseband cannot spin a full DMR-entry loop. */
#define KEEPARM_RETRY_MS  2000u
static uint8_t  g_keeparm_seen = 0;     /* g_mode_armed snapshot at the last pass (disarm-edge detect) */
static uint32_t g_keeparm_t0   = 0;     /* k_ticks of the last keep-armed re-trigger (rate limit) */

/* A boot arm that proves itself (R-C1): a command that was sent is not a command that worked. Wait until the
 * baseband answers a read-only query, arm, verify it still answers, and on failure raise E_SCT_BOOT and retry; the
 * pending flag is cleared only when the attempt can be accounted for (an enter() that returns void and sets
 * g_mode_armed unconditionally cannot tell an arm whose commands went into the void from one that worked). The wait
 * is time-based, not a tick count: t_service's period is ~10 ms while unarmed and ~100 ms once the RX window engages.
 * */
/* The end of an FM power-up's arm: the one place it leaves DMR for the channel's FM. Bus held (the service pass).
 * armed: the DMR cold entry landed, so hw_set_mode(MODE_ANALOG) takes the warm switch (sct_in_dmr_valid, stamped by
 * dmr_drv_arm), stock's channel converge. Not armed (dead / silent / refused baseband): the same entry, which is then
 * the cold reload, and the glass says why (R-R7). A no-op unless main()'s FM boot branch asked for it. */
static void boot_arm_fm_done(int armed){
    if(!g_boot_arm_to_fm) return;
    g_boot_arm_to_fm = 0;
    if(armed) g_boot_fm_warm++;
    else { g_boot_fm_fallback++; ui_notify(UI_INFO, "FM: SCT NOT ARMED - COLD ENTRY"); }
    (void)hw_set_mode(MODE_ANALOG);   /* the ONE mode switch (R-U1, uiparitycheck); g_bus is re-entrant — the pass holds it */
}
static void boot_arm_service(void)
{
    /* A self-decoded call does not outlive the baseband that played it: g_rx_sd_call closes only on 0x0d, our own
     * over, or a full or relay arm, so a baseband reset (a new lifetime: PD6, `sct reset`, a reload) or a baseband that
     * reported it needs a reload / re-arm (stock acts on those at once) would leave it set, and the two recoveries
     * below are gated on !radio_rx_call_active(): the radio would stay deaf until the operator keyed, with the amp held
     * open, settings deferred and every background keyer refused. Dropped (no hold), before the gates read it. */
    if(g_rx_sd_call && (g_rx_sd_gen != g_sct_gen || g_sct_rpt_reload || g_sct_rpt_rearm)) dmr_rx_sd_drop();
    /* Carry out what the baseband reported (sct.inc.c sct_17_classify), as stock's event task does: never under a TX,
     * a live RX call, a console command or a capture (stock gates on its state); a request raised then simply waits
     * here for the next quiet pass.
     *  reload: sct_reset_stock() = stock's reset; it starts a new lifetime, so the generation guard below reloads the
     *          chip (E-0202 B3) and re-enters DMR: the one recovery path, not a second one.
     *  re-arm: drop the arm; the keep-armed path below re-asserts it on the warm fast path (R-R7), this firmware's
     *          form of stock's WORK_MODE 0 + RX-idle converge. */
    if((g_sct_rpt_reload || g_sct_rpt_rearm) && g_mode == MODE_DMR && !g_radio_cmd_owns && !g_tx_active &&
       !g_sctcap && g_hpi_ready && !g_sct_dead && !radio_rx_call_active() && !g_boot_arm_pending){
        if(g_sct_rpt_reload){
            g_sct_rpt_reload = 0u; g_sct_rpt_rearm = 0u; g_sct_rpt_reloads++;
            sct_reset_stock();
            g_keeparm_t0 = k_ticks - KEEPARM_RETRY_MS;   /* the guard below may act on this very pass */
        } else {
            g_sct_rpt_rearm = 0u; g_sct_rpt_rearms++;
            g_mode_armed = 0; g_keeparm_seen = 1;          /* the keep-armed trigger re-arms immediately */
        }
    }
    /* Keep-armed: re-assert the mode arm on a disarm, reusing the machinery below (see the note above). Gated so it
     * never fights a console listen (g_radio_cmd_owns), a TX (g_tx_active), a baseband capture (g_sctcap) or an
     * un-brought-up HPI (!g_hpi_ready), and only in DMR mode (a deliberate switch to analog clears g_mode, so this can
     * never drag the radio back to DMR). */
    if(g_mode == MODE_DMR && !g_mode_armed && !g_boot_arm_pending &&
       !g_radio_cmd_owns && !g_tx_active && !g_sctcap && g_hpi_ready && !g_sct_dead){
        if(g_keeparm_seen || (uint32_t)(k_ticks - g_keeparm_t0) >= KEEPARM_RETRY_MS){
            g_keeparm_t0 = k_ticks ? k_ticks : 1u;   /* immediate on the disarm edge, else every RETRY_MS */
            g_boot_arm_pending = 1;
            /* a disarmed radio whose baseband was reset since its arm (a reload request, `sct reset`, a PD6 pulse)
             * must reload before it re-enters (the generation guard below covers only an armed radio); otherwise the
             * arm waits 8 s into a boot loader and raises a false E-0202 B0 */
            g_boot_arm_regen = (uint8_t)(g_radio_arm_gen != g_sct_gen);
            g_keeparm_seen = 0;                       /* edge consumed; a successful arm re-latches it */
            if(g_keeparm_n < 0xFFFFu) g_keeparm_n++;
        }
    }
    /* The generation guard: re-arm when the baseband has been reset since the arm ("validate in the guard and
     * recover"; g_radio_rearms makes it observable). Without it, after a boot-time baseband reset the arm describes a
     * chip that no longer holds it (armgen=1, sctgen=2): RX limps on the per-call arm tail and every front-panel press
     * finds sct_in_dmr_valid() false. Same gates as the keep-armed trigger above, plus never inside a live call;
     * rate-limited by KEEPARM_RETRY_MS; it queues the same verified entry (boot_arm_service's retry/verify below),
     * which re-stamps both g_radio_arm_gen and g_sct_in_dmr_gen, so it fires once per reset. */
    else if(g_mode == MODE_DMR && g_mode_armed && g_radio_arm_gen != g_sct_gen && !g_boot_arm_pending &&
            !g_radio_cmd_owns && !g_tx_active && !g_sctcap && g_hpi_ready && !g_sct_dead && !radio_rx_call_active() &&
            (uint32_t)(k_ticks - g_keeparm_t0) >= KEEPARM_RETRY_MS){
        g_keeparm_t0 = k_ticks ? k_ticks : 1u;
        g_boot_arm_pending = 1;
        g_boot_arm_regen = 1;                     /* this arm may reload a reset chip */
        g_radio_rearms++;
    }
    if(g_mode_armed) g_keeparm_seen = 1;   /* LATCH "was armed" — survives the TX/console passes where
                                            * g_mode_armed=0 legitimately, so the next deaf-idle pass is a
                                            * true disarm edge and re-arms immediately (fast walkie recovery) */

    if(!g_boot_arm_pending) return;
    /* Stand off while a console command owns the radio, the same test radio_rx_service() applies: a listen yields the
     * bus every 100 ms, so an arm still pending would otherwise run a full DMR entry underneath a running listen. */
    if(g_radio_cmd_owns) return;
    if(!g_boot_arm_t0) g_boot_arm_t0 = k_ticks ? k_ticks : 1u;

    /* A dead baseband is not a slow baseband: it answers, with a restart loop and a 0x04 refusal of everything, so the
     * wait below would read it as "not ready yet" and query it every service pass for BOOT_ARM_WAIT_MS (an 18 ms
     * E-0201 storm). E_SCT_DEAD has already been raised by the detector (sct_note_unsol_reset): stop here, say so on
     * the screen, and do not query. */
    if(g_sct_dead){
        g_boot_arm_pending = 0; g_boot_arm_t0 = 0; g_boot_arm_tries = 0;
        ui_notify(UI_INFO, "SCT FAILED - POWER CYCLE");
        boot_arm_fm_done(0);   /* an FM power-up still enters its channel (cold), and says so */
        g_boot_arm_done = 1u;  /* a verdict: the held boot tones may sound */
        return;
    }
    /* ...or the chip answers as the wrong personality. sct_answers() is a liveness probe (field 0x30), and every
     * personality passes it: after a load of personality 1 (the System bank, V2.01.06PE: a `sct boot 1`) the arm's
     * fields are rejected (E-0201, errcode 0x06), the arm is lost within ~2 s and keep-armed re-arms every
     * KEEPARM_RETRY_MS forever, and since armgen then equals sctgen, nothing ever asks for a reload. g_sct_loaded_mode
     * is sct_boot's own record of what this firmware loaded, so this is decided without a query, and on every arm. (Not
     * a version string: a radio with a different SCT image would reload forever.) The baseband flash runs in `hw mode
     * off`, where no arm is queued (sctflash.py), so its System-bank session is untouched.
     * Not at once: a reload within milliseconds of the System bank reporting loaded wedges the baseband in the `17 01`
     * loop (E-0202 B0 every 8 s, codec no-reply; only a rail cycle clears it), while `sct boot 1` then `sct boot 0`
     * 10 s later gives V2.01.07BA cleanly. So the arm waits SCT_BANK_SETTLE_MS from the moment it first sees the wrong
     * bank, staying pending (it does not arm the wrong chip meanwhile), and only then reloads. */
    const int sct_wrong = g_sct_loaded && g_sct_loaded_mode != hw_sct_personality(MODE_DMR);
    if(!sct_wrong) g_sct_wrong_tk = 0u;
    else {
        if(!g_sct_wrong_tk) g_sct_wrong_tk = k_ticks ? k_ticks : 1u;
        if((uint32_t)(k_ticks - g_sct_wrong_tk) < SCT_BANK_SETTLE_MS){ g_boot_arm_t0 = 0; return; }   /* keep PENDING; a fresh wait after */
        g_sct_wrong_tk = 0u;
    }
    if(g_hpi_ready && (sct_wrong || (g_boot_arm_regen && !sct_answers()))){
        /* the chip was reset under the arm: load it (sct_boot's guard re-checks the chip first) */
        if(sct_wrong) ui_notify(UI_INFO, "SCT WRONG BANK - RELOAD");
        /* No fault here: this branch is reached only after this firmware's own code started a new baseband lifetime
         * (rf_poweron's PD6 pulse behind `rf full`, `sct boot`, `sct reset`), so a fault would fire on every deliberate
         * reset and freeze the fault tape. A natural death never bumps g_sct_gen; it is recorded by the baseband's own
         * 0x17 report (sct_17_classify) and by benchctl preflight's silent-bank tape save. */
        int br = sct_boot(hw_sct_personality(MODE_DMR));
        if(g_radio_reloads < 0xFFFFu) g_radio_reloads++;
        if(br != 0x01 && br != 0x0a) fault_note(E_SCT_BOOT, 0xB2, (uint8_t)br, 0);   /* reload itself failed */
    }
    g_boot_arm_regen = 0;
    if(!g_hpi_ready || !sct_answers()){
        if((uint32_t)(k_ticks - g_boot_arm_t0) < BOOT_ARM_WAIT_MS) return;   /* keep it PENDING */
        fault_note(E_SCT_BOOT, 0xB0, (uint8_t)g_boot_arm_tries, 0);          /* gave up: SAY SO */
        /* A silent baseband is reloaded, as stock reloads it: giving up here and letting keep-armed re-queue the same
         * wait every KEEPARM_RETRY_MS would never reload, because the generation reload (regen) fires only when the
         * driver knows the lifetime changed, and a baseband that reset itself (or was reset behind the driver) is not
         * that case: it sits in its boot loader answering nothing and logs E-0202 every ~1 s. Stock sends an
         * unanswering baseband through a hardware reset + state wipe + wait for reset-ready + the full init chain
         * through the channel entry. Here: queue the regen (sct_boot + the full entry below), bounded by
         * BOOT_ARM_MAX_TRY; g_boot_arm_tries resets only on a successful arm, so this is at most BOOT_ARM_MAX_TRY
         * reloads per outage. */
        if(g_hpi_ready && ++g_boot_arm_tries < BOOT_ARM_MAX_TRY){
            g_boot_arm_regen = 1; g_boot_arm_t0 = 0;      /* stay PENDING: the next pass reloads, then enters */
            ui_notify(UI_INFO, "SCT SILENT - RELOADING");
            return;
        }
        g_boot_arm_pending = 0;
        g_boot_arm_t0 = 0;   /* the next keep-armed re-queue waits a full BOOT_ARM_WAIT_MS again; left
                              * stale, every re-queue would find it already expired and fault at once (E-0202
                              * every ~1 s instead of once per wait) */
        ui_notify(UI_INFO, "SCT NOT READY - NOT ARMED");
        boot_arm_fm_done(0);   /* (as above) */
        g_boot_arm_done = 1u;  /* a verdict */
        return;
    }

    g_boot_arm_pending = 0; g_boot_arm_t0 = 0;
    /* the wait start is consumed with the pending arm, on every path, the success one included: left at the
     * time of the first arm after boot, every later arm (keep-armed after a disarm, an `hw mode dmr`, a generation
     * re-arm) would compare against a stale start, and one unanswered 0x30 query right after a mode switch would read
     * as an 8-second outage (E-0202 B0 at once + a full baseband reload). Checked by check_sct_loaded_latch.py ("t0
     * consumed"). */
    /* .nonce is an RX bootstrap only (this arms RX; hold_ms = 0); see the `dmr2 rx` site */
    engine_ctx bc = dmr_rx_ctx(g_cur_khz);   /* the one receive context */
    /* stock's test, applied to the WHOLE arm: every field must draw its reply. Snapshot the
     * chokepoint counters across enter() — silence on ANY field means the SCT did not take the arm,
     * however healthy it looked before and after. */
    uint32_t sil0 = g_sct_silent, nak0 = g_sct_naks, ok0 = g_sct_ok;
    /* The fast path (R-R7): dmr_drv_rearm, not DMR_DRIVER.enter. A full entry for every queued arm, including the
     * keep-armed re-arm after a disarm that left the chip in DMR (e.g. `dmr2 stop`, sent by every bench teardown: its
     * leave table writes only HPL mute, CARRIER_READY=0, WORK_MODE idle and PROCESS_MODE 82, all re-set by the tail,
     * none a front field), holds g_bus ~2.1 s each time, and the console waits behind it. dmr_drv_rearm is the one
     * warm/full decision: the full front only when !sct_in_dmr_valid() (the first boot arm, not yet DMR, and the
     * generation re-arm after a reset) and the tail otherwise; its tail/full counters are the evidence (`dmr2 stat`
     * rearm=). */
    dmr_drv_rearm(&bc);
    uint32_t sil = g_sct_silent - sil0, nak = g_sct_naks - nak0, okn = g_sct_ok - ok0;

    /* Verify: if the baseband stopped answering across the arm, it was not armed: say so and retry rather than leave
     * g_mode_armed asserting a receiver that cannot hear. A NAK is fatal; silence is data (arm-miss / sct-silent-who),
     * not a verdict: the silent fields (0x10 VOCODER_SEL x2, 0x2f SYNC_MISS_COUNT, 0x1d REPORT_FIELD, 0x41
     * MODOUT_CONFIG) belong to the same dmr_rx_enter table a fully working receiver runs, and a generic drain cannot
     * tell "no reply" from "the reply I was not looking for". Failing on silence cascades: the boot arm fails, the
     * console's hand-back declines to re-arm, and the radio is left disarmed. */
    if(nak || !sct_answers()){
        g_mode_armed = 0;
        g_sct_in_dmr = 0;   /* the chip does not hold this arm's config: dmr_drv_arm stamped the claim
                             * before anyone judged the arm, so a retry would take the warm tail (sct_in_dmr_valid) and
                             * never re-run the front a NAK may have refused. Withdrawn, the retry is a full entry. */
        /* a=0xB1, b = how many fields were SILENT, ec = how many were NAKed */
        fault_note(E_SCT_BOOT, 0xB1, (uint8_t)(sil > 255u ? 255u : sil),   /* b still carries the silent count, as DATA */
                                      (uint8_t)(nak > 255u ? 255u : nak));
        plog_add(PLOG_ARM, 0, (uint8_t)(g_arm_missed > 255u ? 255u : g_arm_missed),
                            (uint8_t)(sil > 255u ? 255u : sil), (uint8_t)g_boot_arm_tries);
        if(++g_boot_arm_tries < BOOT_ARM_MAX_TRY){
            g_boot_arm_pending = 1; g_boot_arm_t0 = 0;      /* try the whole thing again */
            ui_notify(UI_INFO, "DMR ARM FAILED - RETRY");
        } else {
            ui_notify(UI_INFO, "DMR ARM FAILED");
            boot_arm_fm_done(0);
        }
        g_boot_arm_done = 1u;  /* the FIRST verdict, a failed one too (its retry waits for the bus like any arm) */
        return;
    }
    plog_add(PLOG_ARM, 1, (uint8_t)(g_arm_missed > 255u ? 255u : g_arm_missed),
                        (uint8_t)(sil > 255u ? 255u : sil), (uint8_t)g_boot_arm_tries);
    g_boot_arm_tries = 0;
    /* say HOW MANY fields the SCT actually acknowledged — an arm that "succeeded" with a suspiciously
     * small count is the next thing worth noticing, and it costs nothing to record. */
    g_boot_arm_okn = okn;
    dmr_status_post();
    boot_arm_fm_done(1);   /* an FM power-up's arm landed: the warm switch to its channel, in this same locked pass */
    g_boot_arm_done = 1u;  /* after the FM warm switch too */
}

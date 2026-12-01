/* ===================== mode_fm.inc.c — the analog FM over and the one key-down dispatch =====================
 * The PTT button drives FM as well as every DMR over, through the same code paths as the console. fm_over is the one
 * analog over: the button (via radio_over) and `hw atx` both run it. `rf tx` stays a bare keyed carrier (an RF
 * bring-up instrument), not a voice path. Stock's analog key sends WORK_MODE=2 and its RX arm WORK_MODE=1, and the mic
 * reaches the modulator through the SCT (compander + MOD_GAIN -> LOL -> AT1846S voice-in), so a key with no SCT TX
 * state is not stock's FM.
 *
 * What fm_over does, in order:
 *   1. key: hw_apply(HW_TX) — the one RF owner (AT1846S mode-5 FM modulator + per-band deviation cal, PA, relock
 *      wait) — then WORK_MODE=2 (stock's analog TX start);
 *   2. hold until the hold cap, a PTT release (policy), a console abort, or the PA interlock tripping;
 *   3. the release (rf_ana_release, still keyed): gpio3 = 11, PA7 low, and with STE on the 250 ms tail tone;
 *   4. un-key: WORK_MODE=1 (stock's analog RX arm; 0 = idle would leave the receiver deaf), hw_apply(HW_RX), then
 *      rf_ana_rx_entry, stock's receive entry, so the receive state after an over is the RX map, not the TX one.
 * It never enters a mode: analog mode is established by the mode entry (boot arm / `hw mode analog`).
 * Open: stock's analog key sends PROCESS_MODE 0x80 (on one branch) and ANALOG_SUBAUDIO 0x26, and its RX idle converge
 * sends CARRIER_READY. Which branch of stock's shared key state machine an analog channel takes, and where its
 * WORK_MODE goes, is not settled from the code alone (it needs a stock analog-over capture), so the WM=2/WM=1 bracket,
 * proven on hardware, stands, and the analog mode entry's 0x26 values stand (R-R1). There is no analog analogue of
 * sct_in_dmr_valid(): an SCT reset in analog mode is not detected here.
 *
 * Also here: the warm DMR->FM switch (fm_warm_switch), the FM SCT event service (ana_rx_service, run from t_service),
 * and radio_over, the button's one key-down. Bus: the caller holds g_bus for an over (dispatch() for `hw atx`; the
 * button takes it), as for dmr_over; ana_rx_service takes it itself. The over's hold loop is a radio loop (R-U3). */

static uint32_t g_fm_over_n = 0, g_fm_over_release = 0;   /* FM overs run / of which ended by a PTT release */
/* Stock's warm DMR->FM switch, on a running SCT: stock never resets the SCT on a channel-type change. Its dirty-field
 * converge runs twice: converge 1 stops the receiver (19 00 + 18 00), sets PROCESS_MODE 0x80 (an analog channel type)
 * and restarts it; the channel apply runs the receive entry (rf_ana_rx_entry); converge 2 sends the analog records
 * (6c; 3d, 39, 3c + 6b, 2c) and restarts the receiver. The wire is stock's (~110 ms, every frame ACKed); the S_DELAYs
 * are the gaps in stock's capture. 39 / 3c / 6b / 2c go through the trunk's per-unit substitution (g_fieldpol
 * SUB_MODCAL39 / SUB_CFG3C / SUB_MISC6B / SUB_MODGAIN, the policy every sender uses), so each radio sends its own cal,
 * as stock does. The repeats (two stops, two PM 0x80, the WORK_MODE restarts) are stock's: fm_s_modes_fresh lets them
 * past the dirty-field gate, as dmr_s_pm_fresh does (a gated mode write that stock always sends is a defect, not an
 * optimisation). */
static void fm_s_modes_fresh(void){ g_hws[F_PROCMODE].known = 0; g_hws[F_WORKMODE].known = 0; }
static void fm_s_rx_entry(void){ rf_ana_rx_entry(g_cur_khz); }   /* the channel apply between the converges (stock's receive entry) */
/* Stock's timing as well as its bytes (R-R3): the S_DELAYs reproduce stock's converge tick and receive-entry gaps.
 * They are not what brings the SCT's 0x0c/0x10 events after the switch: that depends on ana_rx_service reading the
 * HPI with chip select asserted (see ana_rx_service). */
ARM_TABLE(fm_warm_switch_tbl,
    S_RAW(0x05, 0x19, 0x00),                 /* converge 1 — stop: CARRIER_READY = 00                       (t=  0.0) */
    S_RAW(0x05, 0x18, 0x00, 0x00, 0x00),     /*   WORK_MODE = idle                                                     */
    S_DELAY(10),                             /* stock's converge tick: pass 2 starts 9.7 ms after pass 1                  */
    S_RAW(0x05, 0x19, 0x00),                 /*   stop again — stock sends it twice                           (t=  9.7) */
    S_CALL(fm_s_modes_fresh),
    S_RAW(0x05, 0x18, 0x00, 0x00, 0x00),
    S_RAW(0x05, 0x1a, 0x80),                 /*   L2 slot 1: PROCESS_MODE = 0x80, the analog channel type               */
    S_RAW(0x05, 0x18, 0x01, 0x00, 0x00),     /*   restart: WORK_MODE = RX                                               */
    S_RAW(0x05, 0x19, 0x02),                 /*            CARRIER_READY = 02                                           */
    S_CALL(fm_s_modes_fresh),
    S_RAW(0x05, 0x1a, 0x80),                 /*   PROCESS_MODE again                                          (t= 19.7) */
    S_DELAY(6),                              /* stock: pass 2 ends 19.7, the channel apply starts 25.7 ms                  */
    S_CALL(fm_s_rx_entry),                   /* channel apply — the AT1846S receive entry               (t= 26..47) */
    S_DELAY(15),                             /* stock's receive entry takes ~21 ms of SPI (this one ~6): the records
                                              * land ~30 ms after PROCESS_MODE, as stock's do (49.3 ms)                   */
    S_RAW(0x05, ANA_REC_6C),                 /* converge 2 — companion slot 0: SQ_LEVEL (analog)          (t= 49.3) */
    S_RAW(0x00, DMR_REC_3D),                 /*   L2 slot 9: CTC/DEMOD template                                         */
    S_RAW(0x00, 0x39,0x08,0x00,0x08,0x00,0x08,0x00,0x01,0xf4,0x08,0x00,0x05,0xbb),   /* L2 0xb DC_OFFSET  (SUB_MODCAL39) */
    S_RAW(0x00, 0x3c,0xc2,0x46,0x50,0x05,0x78,0x09,0xc4,0x05,0xdc,0x01,0x0e),        /* L2 0xd ANALOG_CFG (SUB_CFG3C)    */
    S_RAW(0x00, DMR_REC_6B),                 /*   L2 0xd: MISC_GAIN (SUB_MISC6B)                                         */
    S_RAW(0x05, 0x2c, 0x0d, 0xac),           /*   L2 0x10: MOD_GAIN (SUB_MODGAIN; analog = cal_modgain_u16)  (t= 57.7) */
    S_DELAY(40),
    S_RAW(0x05, 0x19, 0x00),                 /* restart                                                  (t= 99.9) */
    S_DELAY(10),
    S_RAW(0x05, 0x19, 0x00),                 /*                                                          (t=109.9) */
    S_CALL(fm_s_modes_fresh),
    S_RAW(0x05, 0x18, 0x01, 0x00, 0x00),
    S_RAW(0x05, 0x19, 0x02)
    /* No HPL step: the SCT's 0x10 reaches stock's answer (sct_audio_out_gate(1) + `05 6f 01`) through ana_rx_service,
     * so the table is stock's, which has none. check_analog_stock.py rule 11 refuses an HPL step here: the unmute is
     * event-driven (R-R6). */
);
/* Warm = the SCT holds the D878 boot config in this lifetime — the DMR fast re-arm's own test, sct_in_dmr_valid(): a
 * DMR arm completed since the last reset (g_sct_in_dmr, bound to g_sct_gen; mon_set_mode clears it on leaving DMR,
 * which is why analog_rx_entry reads this before its mode change). Else the cold path, which says why.
 * Note: g_sct_loaded is not a warm test. It is set only by sct_boot(), and a power-up loads the SCT through
 * sct_boot_stream(), which never sets it, so a radio armed since boot would take the cold path (~11 s). */
static int fm_warm_ok(void){ return sct_in_dmr_valid(); }
static void fm_warm_switch(void){ run_table(fm_warm_switch_tbl); }
static uint32_t g_over_refused = 0;                        /* radio_over presses in a mode with no over (off/dPMR) */

__attribute__((noinline)) static int fm_over_impl(uint32_t khz, uint32_t hold_ms, const over_policy *p){   /* noinline: txrx_census sees the FM over */
    /* No clear FM inside an AES call. A call holds encryption on (call_enc_owned); a channel change to an analog channel
     * mid-call would let the next press key plain FM while the call and the status bar say encrypted. Refused here, the
     * one FM key-down (the button through radio_over and `hw atx`): no key, counted, on the panel. */
    if(call_enc_owned()){ g_over_refused++; km_lcd("AES CALL: DMR ONLY"); return 0; }
    if(!khz) khz = g_cur_khz;
    /* Stock's key tunes the TX frequency and its receive entry the RX: a split channel keys its Tx Freq (cs_tx_of, the
     * one rule) and comes back to rx. */
    const uint32_t rx = khz;
    khz = cs_tx_of(rx, g_chan_khz, g_chan_txoff_khz);   /* R-C3: check_analog_stock rule 10 fails without it */
    audio_quiet_begin();                         /* speaker off across the over — same bracket as dmr_over */
    uint32_t f0 = g_fault_tot;
    { uint32_t _k = DWT_CYCCNT;
      hw_target ht = { .khz = khz, .dir = HW_TX, .narrow = 0, .apc = rf_apc_eff(khz) };
      hw_apply(&ht);                             /* key: the one RF owner */
      /* A refused key (rf_tx_carrier: band, battery, power-off; `hw atx` reaches here without radio_over's up-front
       * refusal) is a refusal: no WORK_MODE=TX to the SCT, no over, and not "PA INTERLOCK". As dmr_drv_tx_key. */
      if(!g_tx_active){ g_txk_refused++; audio_quiet_end(); return 0; }
      g_fm_over_n++;                             /* an over run (a refused key is g_txk_refused, not an over) */
      hw_set(F_WORKMODE, 0x02); hw_converge();   /* stock analog TX-start: WORK_MODE = TX */
      g_ptt_lat_key = (uint32_t)(DWT_CYCCNT - _k) / CYCLES_PER_MS; }
    if(p->t0) g_ptt_key_lat_ms = (uint32_t)(DWT_CYCCNT - p->t0) / CYCLES_PER_MS;
    if(p->record_press){ ptt_mark(PTTS_RF); { const engine_ctx c = { .khz = khz, .enc = 0 }; ptt_key_record(&c, f0); } }
    uint32_t last = DWT_CYCCNT, el = 0;
    uint8_t rel = 0, why = 0; int by_release = 0;   /* why: 1 cap, 2 PA — reported after the un-key (R-U3) */
    /* TBST: the key bound to "TBST Send", held, sends the repeater tone burst, debounced 2 polls like the PTT; or the
     * console's one armed burst (`rf tbst <at> <len>`). Both start and stop through rf_tbst_* (rf.inc.c). The binding is
     * Key Func's (keyfunc_run.inc.c kf_tbst_bound); only PF1 (PE1) and PF2 (PA14) can carry it. They are direct inputs,
     * read raw here, because the tone's timing must not depend on the panel thread (the keypad scan runs on t_ui during an
     * over). Both active low. */
    uint8_t pf1_n = 0, pf1 = 0;
    uint32_t sched_at = g_tbst_sched_at, sched_len = g_tbst_sched_len;
    g_tbst_sched_at = g_tbst_sched_len = 0u;                 /* one burst per arm */
    cfg_in_pu(4, 1); cfg_in_pu(0, 14);                       /* PE1 = PF1, PA14 = PF2 (km_poll's discretes) */
    /* RADIO-LOOP fm_tx — radio work only (R-U3, checked by check_panel_thread.py rule 5) */
    for(;;){
        if(io_abort_requested()) break;          /* console stop key; also runs keydown_check (the interlock) */
        if(g_keydown_tripped){ g_keydown_tripped = 0u; why = 1u; break; }
        if(hw_tot_expired()) break;                       /* the opt-in TOT (`hw tot`, ships off) — already forced off */
        /* The interlock un-keys through keydown_check without setting g_keydown_tripped: end the over on the PA's own
         * state, so nothing (TBST on PF1 included) starts on an un-keyed chip. */
        if(g_pa_tripped || !g_tx_active){ why = 2u; break; }
        if(elapsed_ms_step(&last, &el) >= hold_ms) break;
        pll_watchdog_tx_tick();                  /* self-gated ~100 ms: the keyed path polls the PLL */
        if(p->end_on_release){                   /* debounced 2 polls, as tx_sustain (PA10 crosstalk) */
            if(!ptt_pressed()){ if(++rel >= PTT_RELEASE_POLLS){ by_release = 1; break; } }   /* the lockout's own count */
            else rel = 0;
        }
        { uint8_t down = (uint8_t)((kf_tbst_bound(KFK_PF1) && !gpio_read(4u, 1u)) ||
                                   (kf_tbst_bound(KFK_PF2) && !gpio_read(0u, 14u)));
          if(down == pf1) pf1_n = 0; else if(++pf1_n >= 2u){ pf1 = down; pf1_n = 0; } }
        { int want = pf1 || (sched_len && el >= sched_at && el < sched_at + sched_len);
          if(want && !g_tbst_on) rf_tbst_start(khz);
          else if(!want && g_tbst_on) rf_tbst_stop(khz); }
        /* no ui_tick() here: the panel thread t_ui paints the over (it tracks g_tx_active) */
        wdt_kick();
        rf_msdelay(10);
    }
    /* RADIO-LOOP-END fm_tx */
    if(g_tbst_on) rf_tbst_stop(khz);             /* never un-key with the tone engine on */
    rf_ana_release(khz);                         /* stock's PTT release, still keyed: gpio3, PA7, the STE tail (250 ms) */
    hw_set(F_WORKMODE, 0x01); hw_converge();     /* stock analog RX arm: WORK_MODE = RX */
    { hw_target ht = { .dir = HW_RX }; hw_apply(&ht); }   /* un-key: the one RF owner */
    rf_ana_rx_entry(rx);                         /* stock's receive entry: the TX state is rebuilt as RX, on the RX frequency */
    if(p->record_press) ptt_mark(PTTS_UNKEY);
    if(by_release) g_fm_over_release++;
    audio_quiet_end();
    if(why) puts_(why == 1u ? "  Warning: KEY-DOWN CAP (PA already forced off)\n" : "  Warning: PA INTERLOCK (un-keyed)\n");
    return by_release;
}
/* The FM SCT event service: stock answers the SCT's NEW_EVENT reports in analog too. Stock's event dispatcher runs when
 * VOCODER_SEL is 0x10 (analog) as well as in DMR: on a 0x10 report it calls sct_audio_out_gate(1), the codec HPL unmute
 * at the volume gain. After the FM entry the SCT reports `30 1b 0c` then `30 1b 10`, and stock answers the 0x10 with
 * `40 00 01 10 <gain>` + `05 6f 01` (captured, twice per entry). Without a reader of the SCT in FM (radio_rx_service is
 * DMR-only) the entry's 0x10 goes unanswered and FM stays silent until the first TX.
 * Deliberately not ported: a 0x0d (carrier lost) mute — stock sent nothing during two received FM calls and the SCT
 * reported no 0x0d in analog — and 0x0c, which stock does not answer with an unmute. Runs from t_service when the DMR
 * service declines. HPL and CALL_SLOT go through the engine (g_out_gain = the volume; F_CALLSLOT): no raw write, no new
 * codec literal. */
static void ana_rx_service(void){
    if(g_mode != MODE_ANALOG || g_tx_active || !g_hpi_ready || g_sctcap) return;
    k_mutex_lock(&g_bus);
    if(g_mode == MODE_ANALOG && !g_tx_active){
        /* RDY low = frames pending: route them (events -> the ring). The chip select must be asserted for the read, and
         * sct_rd_frame does not assert it (every reader does: GD_BRR = HPI_CS ... GD_BSRR = HPI_CS; hpi_data_in()). With
         * PD2 (HPI_CS) high the SCT never drives the bus, every read returns the pull-ups (`ff`), and RDY stays low because
         * the event is never lifted: the warm DMR->FM switch sends no frame after its last record, so its 0x0c would sit
         * unread, the 0x10 never follow, and an HPL a DMR call end had muted stay muted. Checked by check_burst_route.py
         * rule 9: every frame reader asserts CS first. */
        if(!(GD_IDR & HPI_RDY)){
            GD_BRR = HPI_CS;
            (void)sct_drain_frames(16);
            GD_BSRR = HPI_CS; hpi_data_in();
        }
        while(g_cd_ev_n != g_ana_ev_seen){
            const uint8_t ev = cd_ev_take(&g_ana_ev_seen);
            g_ana_ev_n++;
            if(ev == 0x10u){
                /* Stock sends both on every 0x10, whatever the chip already holds, so they are forced past the
                 * dirty-field filter. The HPL unmute goes through the engine's one unmute (it forces F_HPL past the filter
                 * itself, hw_out_refresh) and counts as a write of the output, so a tone playing now does not put its stale
                 * mute back at its end. Two converges, because F_CALLSLOT precedes F_HPL in the enum and one converge
                 * would emit them in the reverse of stock's order. */
                hw_hpl_unmute_locked();                                                  /* sct_audio_out_gate(1): 40 00 01 10 <gain> */
                hw_set(F_CALLSLOT, 0x01); hw_touch(F_CALLSLOT); hw_converge_locked();     /* then 05 6f 01 */
                g_ana_ev_unmute++;
            }
        }
    }
    k_mutex_unlock(&g_bus);
}
static void fm_over(uint32_t khz, uint32_t hold_ms, const over_policy *p){ (void)fm_over_impl(khz, hold_ms, p); }

/* The button's one key-down: the current mode's over, with the button's policy. Returns 1 when the over ended because
 * the PTT was released — the evidence main.c's one-press lockout needs; 0 = it ended any other way (cap, interlock,
 * abort), or no over ran. A mode with no over (off, dPMR — there is no stock dPMR driver) keys nothing: an unmodulated
 * carrier is not a transmission, so the press is refused and counted. Caller holds g_bus. */
static int radio_over(const over_policy *p, uint32_t hold_ms){
    /* Refuse the press, as stock does (band gate, then battery < 6.01 V -> a message, no key). rf_tx_carrier refuses too
     * — it is the chokepoint every path reaches — but there the over would already have started and run on unkeyed to
     * the release. One predicate (rf_tx_refusal) for both. */
    if(g_mode == MODE_DMR || g_mode == MODE_ANALOG){
        uint16_t why = rf_tx_refusal(g_cur_khz, !g_tx_active);
        if(why){
            rf_tx_refusal_note(why, g_cur_khz);
            g_over_refused++;
            km_lcd(why == E_TX_BATT ? "LOW BATTERY" : why == E_TX_PWROFF ? "POWERING OFF" : "TX REFUSED: BAND");
            return 0;
        }
    }
    switch(g_mode){
    case MODE_DMR: {
        engine_ctx tx = { .cc = (uint8_t)(g_dmr_cc & 0x0f), .khz = g_cur_khz,
                          .enc = g_enc_on ? 1u : 0u, .nonce = 0xA1B2C3D4u, .hold_ms = hold_ms };
        dmr_over(&tx, p);
        return g_dmr_tx_end_release ? 1 : 0; }
    case MODE_ANALOG:
        return fm_over_impl(g_cur_khz, hold_ms, p);
    default:
        g_over_refused++;
        km_lcd("NO TX MODE");
        return 0;
    }
}

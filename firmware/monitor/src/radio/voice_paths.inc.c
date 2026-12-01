/* voice_paths.inc.c — the stock DMR entry replay, the key-up front-end re-arm, the receive-arm step vocabulary, and
 * the `sq measure` squelch (OOBE) instrument. An amalgamation unit: main.c #includes it between voice.inc.c and
 * voice_cmds.inc.c, and it shares their statics.
 *
 * Interfaces: dmr_entry_replay_from() and dmr_keyup_rearm() walk stock's DMR entry (dmr_entry_stock.h) — all of it, or
 * its key-up tail from PROCESS_MODE=0x82 — with per-unit cal (engine.inc.c calls the re-arm at un-key); sq_cr_pulse()
 * is the one CARRIER_READY pulse; the RXG_/RXV_/RXA_ enums and dmr_rx_step_t are the receive-arm step vocabulary;
 * cmd_sq is the `sq` console command.
 *
 * Timing: the replay settles 8 ms after each record and kicks the watchdog per record. cmd_sq blocks for its whole
 * sampling run (one query of up to 200 ms per sample) and is a console command, not radio-loop work.
 */
/* Per-step timing for the key-down path (`hw txstat`). The prologue is the bulk of the residual command->RF latency
 * and mixes a stock-captured delay with drain timeouts, so it is measured per step rather than trimmed by eye.
 * [3] is hw_apply. */
static uint32_t g_txsg_t[7] = {0,0,0,0,0,0,0};   /* [4]=pre-prologue, [5]=g_bus lock, [6]=the nominal-110ms VOCODER_SEL step MEASURED */
/* The CARRIER_READY pulse, defined once: the DMR arm sends `0x19 <val>`, and `sq measure`'s 0x6c restore needs the
 * same bracket (a bare 0x6c write does not apply — measured). Raw sct_send, not sct_field_send: SCTW_FULL adds
 * substitution and a settle, neither of which belongs on a bare 2-byte carrier pulse.
 * The value is a parameter because 0x00 and 0x02 do different things: a 0x6c write pegs the SQ_LEVEL reading at
 * 0x7fff, and what releases it is CARRIER_READY = 0x02 sent after the write (step 41 of dmr_rx_enter,
 * S_RAW(0x05, 0x19, 0x02)), as stock sends its carrier pulse after the record write. 0x00 on both sides changes
 * nothing. */
static int sq_cr_pulse(const char *tag, uint8_t val)
{
    uint8_t cr[2] = {0x19, 0x00};
    cr[1] = val;
    sct_send(0x05, cr, 2);
    return sct_wait_drain(tag, SCT_ACK_MS, 8, 0);
}

/* Stock DMR entry replay, table-driven and per-unit sourced. Walks g_dmr_entry_stock (dmr_entry_stock.h) in stock's
 * captured order with stock's captured TYPE bytes, resolving each payload from its declared source:
 *   ES_LIT   send the literal (a genuine constant in stock's entry)
 *   ES_CAL   fill from this radio's NAND cal — never another unit's captured numbers
 *   ES_PARAM runtime value (colour code, scrambler key, report mask)
 * The per-unit cases reuse the trusted accessors rather than new cal maths:
 *   0x39 -> dmr_send_modcal(khz)      (per-unit + per-frequency tail; 0x39 is per-frequency: VAR6 differs between
 *                                      two writes of one capture)
 *   0x2c -> dmr_modgain_wire          (the raw cal, not cal*K: a computed multiplier overdrove the deviation and
 *                                      blocked decode)
 *   0x69 -> cal 0x99/0x9A             0x68 -> cal 0x9B/0x9C
 * Starts at record `from`. Returns the number of records emitted. */
static int dmr_entry_replay_from(uint32_t khz, uint8_t cc, unsigned from){
    uint8_t f[26];
    int sent = 0, calf = 0;
    for(unsigned i=from;i<sizeof(g_dmr_entry_stock)/sizeof(g_dmr_entry_stock[0]);i++){
        const dmr_es_t *e = &g_dmr_entry_stock[i];
        if(e->fid==0x15 && e->type==0x30 && !g_dmr_entry_slot0) continue;   /* the slot-0 report-TYPE frame (g_dmr_entry_slot0) */
        if(e->src == ES_LIT){
            if(e->n + 1u > sizeof(f)) continue;
            f[0]=e->fid; for(uint8_t k=0;k<e->n;k++) f[k+1]=e->p[k];
            sct_send(e->type, f, (int)e->n + 1);
        } else if(e->src == ES_PARAM){
            if(e->fid==0x77){ f[0]=0x77; f[1]=(uint8_t)(cc & 0x0f); sct_send(e->type,f,2); }
            else if(e->fid==0x1d){
                if(g_dmr_reportfield==0xFEu) continue;             /* explicitly suppressed for A/B */
                f[0]=0x1D; f[1]=g_dmr_reportfield; sct_send(e->type,f,2);
            } else if(e->fid==0x2a){
                if(g_dmr_scrkey){                                   /* ENCRYPTED DMR: 2a 04 k0 k1 */
                    f[0]=0x2A;f[1]=0x04;f[2]=(uint8_t)(g_dmr_scrkey>>8);f[3]=(uint8_t)g_dmr_scrkey;
                    sct_send(e->type,f,4);
                } else { f[0]=0x2A;f[1]=0x00; sct_send(e->type,f,2); }   /* plain: scrambler OFF */
            } else continue;
        } else {                                                    /* ES_CAL — per-unit */
            if(e->fid==0x39){ dmr_send_modcal(khz); calf++; }
            else if(e->fid==0x2c){
                uint16_t mg = dmr_modgain_wire(khz);   /* the one MOD_GAIN source; a raw cal_u16(0x90) would be
                                                        * little-endian (bytes swapped) and always struct C */
                f[0]=0x2C;f[1]=(uint8_t)(mg>>8);f[2]=(uint8_t)mg; sct_send(e->type,f,3); calf++;
            } else if(e->fid==0x69){
                f[0]=0x69;f[1]=cal_valid()?cal_u8(0x99u):0x05u;f[2]=cal_valid()?cal_u8(0x9Au):0x46u;
                sct_send(e->type,f,3); calf++;
            } else if(e->fid==0x68){
                f[0]=0x68;f[1]=cal_valid()?cal_u8(0x9Bu):0x07u;f[2]=cal_valid()?cal_u8(0x9Cu):0xd0u;
                sct_send(e->type,f,3); calf++;
            } else continue;
        }
        rf_msdelay(8); sent++;
        /* Stock's eight TYPE-0x40 codec-relay writes sit at slots 18-25 of its entry, immediately after 0x68 and
         * before 0x7a. The capture's first payload byte is the AIC3204 page: six page-1 writes then two page-0
         * writes, exactly digital_rx_sct_dsp_block() (P1/R0x12,0x13,0x3c,0x10,0x34,0x3b then P0/R0x56,0x58). They take
         * the demod from unlocked to locked, routed through the SCT 0x40 relay because the SCT, not the MCU, is the
         * codec I2C master in DMR. g_dmr_entry_codec = 0 leaves them out. */
        if(e->fid==0x68 && g_dmr_entry_codec){
            digital_rx_sct_dsp_block();
            puts_("  + 8 codec-relay writes (0x40) at stock slots 18-25 [P1 x6 -> P0 x2]\n");
        }
        wdt_kick();
    }
    puts_("  stock-entry replay: "); putdec((uint32_t)sent); puts_(" records ("); putdec((uint32_t)calf);
    puts_(" per-unit cal-sourced)  cal="); puts_(cal_valid()?"VALID":"UNREADABLE (literals used)");
    putc_('\n');
    return sent;
}

/* Stock's key-up front-end re-arm. Stock sets its front end (0x3d DEMOD / 0x3c ANALOG_CFG / 0x6b MISC_GAIN) once at
 * channel entry and re-arms it for RX at every key-up with plain field writes (no reset, no reload), so the next
 * key-down is a ~10-field delta from a known state. Left in its TX state, the modulator comes up in one of two
 * latched states at the next key-down (deviation ~214 Hz against a healthy ~1025 Hz). Stock's key-up is the
 * contiguous tail of g_dmr_entry_stock beginning at PROCESS_MODE=0x82, so this replays that tail through the same
 * walker, with 0x39/0x2c from this radio's NAND cal. Not a per-key `sct boot 0`: stock does not reload the SCT per
 * key. */
/* Declared here, not in engine.inc.c: the amalgamation includes this unit before voice_cmds.inc.c and engine.inc.c,
 * so the knob and the teardown both need it visible this early. */
static uint8_t g_dmr_rearmup = 0;   /* 0 = off (an A/B knob) */

static int dmr_keyup_rearm(uint32_t khz, uint8_t cc){
    unsigned start = 0;
    for(unsigned i=0;i<sizeof(g_dmr_entry_stock)/sizeof(g_dmr_entry_stock[0]);i++){
        const dmr_es_t *e = &g_dmr_entry_stock[i];
        if(e->fid==0x1a && e->src==ES_LIT && e->n>=1 && e->p[0]==0x82){ start = i; break; }
    }
    if(!start) return 0;                 /* table changed shape — do nothing rather than guess */
    return dmr_entry_replay_from(khz, cc, start);
}

/* The DMR receive arm as a table, walked by one function. Field order carries settle-time and dependency meaning (the
 * 0x39-after-0x3d deferral, the CARRIER_READY drop/re-arm bracket), so the arms are not factored into a shared
 * prelude: one walker over per-arm tables keeps every byte and every delay where the captured sequence has it, and
 * the tables can be diffed and converged one justified change at a time. Acceptance: the golden DMR RX wire check
 * must pass unchanged; a representation change that moves the wire is a transcription error. */
enum {                                  /* gates — each names the knob that already guarded the step */
    RXG_ALWAYS = 0, RXG_PM80, RXG_SCTDSP, RXG_VSEL_RELAY, RXG_ARMWM, RXG_SCRKEY, RXG_NOSCRKEY,
    RXG_AFC_OVR, RXG_AFC_DEF, RXG_REPORT_OVR, RXG_IOSET, RXG_SLOTACQ, RXG_REPORTFIELD,
    RXG_CALLCFG, RXG_CODEC, RXG_MODCAL, RXG_XFIELD,
    /* dPMR-only gates */
    RXG_DP_VSEL, RXG_DP_PROTOPT, RXG_DP_CALLOPT, RXG_DP_HTCI, RXG_DP_CALLED, RXG_DP_CANON,
    RXG_DP_CALLSTART,
    RXG_SQLEVEL,
    RXG_ANALOGCFG,
    RXG_SUBAUDIO,
    RXG_MISCGAIN,
    RXG_ECHOWAIT
};
enum {                                  /* payload bytes resolved at walk time, not bake time */
    RXV_NONE = 0, RXV_CC, RXV_VSEL, RXV_PM, RXV_WORKMODE, RXV_IOSET, RXV_REPORTFIELD, RXV_CR,
    RXV_SCRKEY_HI, RXV_SCRKEY_LO,
    /* dPMR-only values */
    RXV_DP_VSEL, RXV_DP_PROTOPT, RXV_DP_PM, RXV_DP_CC0, RXV_DP_CC1, RXV_DP_CC2, RXV_DP_ADDRMODE,
    RXV_DP_CALLED2, RXV_DP_CALLED1, RXV_DP_CALLED0, RXV_DP_OWN2, RXV_DP_OWN1, RXV_DP_OWN0,
    RXV_DP_DGAIN_HI, RXV_DP_DGAIN_LO, RXV_DP_REPORTMASK, RXV_DP_WM, RXV_DP_CR
};
enum {                                  /* steps that are a CALL, not a field send */
    RXA_SEND = 0, RXA_SCTDSP, RXA_CODEC, RXA_MODCAL, RXA_AFC_OVR, RXA_REPORT_OVR, RXA_XFIELD,
    RXA_SENDPRE,                         /* sct_field_send_pre — pre-resolved, must not re-substitute */
    RXA_DP_CALLOPT,                      /* 0x47 payload comes from g_dpmr_callopt[5] */
    RXA_DP_CANON,                        /* dpmr_canon_replay(g_dpmr_rxcanon_t0) */
    RXA_DP_CODECSEL,                     /* 0x2D whose TYPE is itself a knob (g_dpmr_rxcodecsel) */
    RXA_ECHOWAIT                         /* stock's PROCESS_MODE echo-wait: poll 0x10 until 0x00 */
};

typedef struct {
    uint8_t  gate, act, type, n;
    uint8_t  pay[9];
    const uint8_t *blob;                 /* non-NULL: send this constant record instead of pay[] */
    /* Up to three substituted bytes: dPMR's DPMR_CC and its 24-bit CALLED/OWN ids need 3 each. */
    uint8_t  sub_i[3], sub_v[3];         /* pay[sub_i[k]] <- runtime value sub_v[k]; idx 0 = unused */
    uint16_t ms;                         /* post-send delay, exactly as the open-coded arm had it */
} dmr_rx_step_t;

/* Stock DMR receive-arm field facts behind the RXG_* gates above:
 *  - ANALOG_CONFIG 0x3c: stock's hunt converge programs PROCESS_MODE=0x82 + VOCODER_SEL=0x10 + CARRIER_READY +
 *    CTC_PARAM 0x3d + DEMOD_GAIN 0x1c + DMR_CC 0x77 + DMR_CALL_SLOT 0x6f + DMR_OFFSET 0x7a + MOD_GAIN 0x2c +
 *    ANALOG_CONFIG 0x3c + DC_OFFSET 0x39. The value is the captured DMR_REC_3C; it goes immediately before 0x39.
 *  - ANALOG_SUBAUDIO 0x26: a DMR-RX-only step of stock's field applier (run only for a DMR channel in hunt), TYPE 5,
 *    value 00 00 for DMR. It precedes the 0x3d demod template.
 *  - DMR_CALL_SLOT 0x6f on receive is 0x00. Bit5 (direct TDMA) changes nothing the SCT reports (0x00 / 0x20 / 0x21
 *    swept).
 *  - MISC_GAIN 0x6b has no RX-specific value: stock builds one shadow {08 00 08 00 | four per-unit bytes | 00 x} from
 *    the NAND 0x02F60040 block, with no mode or band branch, and both of its appliers send it. The wire payload is
 *    12 B and DMR_REC_6B matches the capture. Bytes 4-7 and 9 are per unit (NAND 0x02F60040+0x0a..0x0e);
 *    DMR_REC_6B carries the factory defaults (80 00 80 00 00), so it is not per-unit sourced. */

/* SQ_LEVEL (0x6c): one record, DMR_REC_6C (dmr_init.h). Checked by check_sq_level.py.
 * Layout (legend `SQ_LEVEL`):
 *   id | GAIN_ADJUST | EXT_LNA_GAINL | Forced-RF-Gain | OOBE_INTV | HI_D(2) | LO_D(2) | HI_A(2) | LO_A(2)
 * `sq measure` uses it as the template for its "open" record and restores it afterwards; there is no second copy.
 * The thresholds are stock's operating values: stock's mode entries build the record from the immediates
 * 00 00 00 3c / 0f3c 0a8c / 0f3c 0a8c (the analog pair 0xFFFF when (chan[8]&3)==0), which is what dmr_rx_enter sends.
 * The 0x2000 digital / 0x4000 analog OOBE_HI values are stock's factory-calibration probe values, reached only from an
 * external command; they are not operating thresholds.
 * Open: whether stock ever applies its calibrated LO in operation; no reader of a stored calibration result has been
 * found. */
static const uint8_t sq_rec6c[13] = { DMR_REC_6C };   /* the operating record, by name — NOT a copy of its bytes */

/* `sq measure`: run stock's noise-floor sampling and change nothing. OOBE_LO above is a frozen constant where stock
 * calibrates it per unit; this measures how far that constant is from this radio's actual floor. It follows stock's
 * factory squelch calibration for the sampling half:
 *   1. force all four OOBE thresholds to 0xFFFF so the sampling sees the true floor, inside stock's CARRIER_READY
 *      (0x19) bracket;
 *   2. settle — 2000 ms here. Note: stock's settle is 2000 us (2 ms); the difference is not deliberate and is left;
 *   3. take N samples of the 0x6c query; a read that fails is substituted with 0x40, as stock does;
 *   4. sort descending;
 *   5. report the two percentiles stock uses — [1] (2nd highest, its command 0x19) and the median [50] (its command
 *      0x0d) — beside the frozen constant.
 * It applies nothing: the shipped record is restored before returning, so it cannot leave the squelch wedged open.
 * Which percentile applies to digital RX is not established, so both are printed.
 * OOBE is bytes [2..3], big-endian, of the 6-byte reply — NB_RSSI | WB_RSSI | OOBE(2) | Inband(2) (legend), as stock
 * reads it. Note: the live-dashboard parser in audio.inc.c treats oi+4 as a one-byte OOBE and oi+5..6 as inband,
 * which disagrees with stock and the legend; it only drives a display. */
/* A failed read is counted, not silently reported as a floor. The 0x40 substitution is stock's and is kept, but a run
 * in which every query failed would otherwise report a confident floor of 0x0040 — identical on both radios, the
 * signature of a bad parse (seen when `rf full` precedes it: the 0x6c query then comes back as a non-frame). The
 * failure goes through fault_note() (the per-kind count, the `devfail` ring, the on-screen warning, the bench
 * harness's FAULTS line) and the verdict refuses; the local tally only gives the per-command "N of M" ratio. Not at
 * the read chokepoint (sct_query): that also serves the `audio` dashboard loop, where a fault per failed poll would
 * flush the ring, so this site raises exactly one fault per run. */
static uint32_t g_sq_badread;                       /* failed 0x6c reads in the current `sq measure` */

/* Sample through the matched, stock-shaped query: sct_query() sends TYPE 0x23 and waits up to 200 ms for the reply
 * whose field is 0x6c (handing non-matching frames to the normal parser), copies 6 bytes, OOBE = buf[2]<<8 | buf[3];
 * no reply = 0x40. One query in flight. A fixed-wait raw read would mis-pair replies, because the SCT's replies arrive
 * bunched (several query slots get none, then 2-3 land together). */
static uint16_t sq_sample_oobe(void)
{
    uint8_t pl[8];
    int n = sct_query(0x6C, pl, 6, 200);
    if(n < 4){ g_sq_badread++; return 0x40; }  /* stock substitutes 0x40 on a failed wait; this counts it */
    return (uint16_t)(((uint16_t)pl[2] << 8) | pl[3]);   /* NB | WB | OOBE(2) | Inband(2): OOBE big-endian */
}

static void cmd_sq(int argc, char *argv[])
{
    if(!(argc > 1 && streq(argv[1], "measure"))){
        puts_("usage: sq measure [count] [open] [pulse]  — OOBE sampling; applies NOTHING\n"
              "  open  = force the OOBE thresholds to 0xFFFF first, then restore the operating record\n"
              "  pulse = CARRIER_READY 0x02 before EACH sample (an experiment: see the source)\n");
        return;
    }
    uint32_t n = (argc > 2) ? parse_dec(argv[2], 0) : 100u;   /* DECIMAL (parse_dec) */
    if(n < 8u || n > 200u) n = 100u;

    static uint16_t v[200];
    uint8_t open6c[13];
    for(int i = 0; i < 13; i++) open6c[i] = sq_rec6c[i];   /* open = the operating record with its thresholds forced open */
    open6c[5] = open6c[6] = open6c[7] = open6c[8] = 0xFF;      /* HI_D, LO_D */
    open6c[9] = open6c[10] = open6c[11] = open6c[12] = 0xFF;   /* HI_A, LO_A */

    puts_("sq measure: "); putdec(n);
    puts_(" OOBE samples (add `open` to force thresholds to 0xFFFF first)\n");
    {   /* the same matched query the samples use — one read path, printed once so the frame is visible */
        uint8_t pl[8];
        int nb = sct_query(0x6C, pl, 6, 200);
        puts_("  query reply ("); if(nb < 0) puts_("NONE"); else putdec((uint32_t)nb); puts_(" B, t23 matched on f6c):");
        for(int i = 0; i < nb && i < 6; i++){ putc_(' '); puthex(pl[i], 2); }
        puts_("  = NB | WB | OOBE(2) | Inband(2)\n");
    }
    int open_mode = 0, pulse_mode = 0;
    for(int ai = 2; ai < argc; ai++){
        if(streq(argv[ai], "open"))  open_mode  = 1;
        if(streq(argv[ai], "pulse")) pulse_mode = 1;
    }
    if(open_mode){
        sct_field_send(0x05, open6c, 13, MODE_DMR, "sqopen");
        /* release the write with CARRIER_READY 0x02 AFTER it (stock's order; see sq_cr_pulse) before sampling */
        sq_cr_pulse("sqopencr", 0x02);
        for(int i = 0; i < 20; i++){ wdt_kick(); rf_msdelay(100); }   /* 2000 ms; stock's settle is 2 ms (see the header) */
    }

    g_sq_badread = 0;
    /* `pulse`: one CARRIER_READY 0x02 per sample, an experiment, not the default. A 0x6c write pegs the SQ_LEVEL
     * reading and CARRIER_READY 0x02 releases it, but the release captures one value: 100 samples inside a run are
     * identical, while the value differs between mode entries — a per-entry latch. The hypothesis: if the latch
     * captures on the 0x02, stock's 100 samples are each a release/read cycle (stock issues a full query round trip
     * per sample). Opt-in, so one flash gives both arms of the A/B. Do not make it the default without that result: it
     * adds an SCT round trip per sample, and its effect is what is being measured. */
    for(uint32_t i = 0; i < n; i++){
        wdt_kick();
        if(pulse_mode) sq_cr_pulse("sqsmp", 0x02);
        v[i] = sq_sample_oobe();
    }
    if(pulse_mode){ puts_("  pulse mode: CARRIER_READY 0x02 sent before EACH of the "); putdec(n);
                    puts_(" samples\n"); }
    /* Refuse rather than report: a floor derived from failed reads is not a floor (see g_sq_badread). */
    puts_("  failed 0x6c reads: "); putdec(g_sq_badread);
    puts_(" of "); putdec(n); putc_('\n');
    if(g_sq_badread){
        /* ONE fault for the run, not one per sample: 100 entries would flush the ring and bury the
         * very evidence this is meant to preserve. a=the field, b=how many failed (capped). */
        fault_note(E_SCT_READ, 0x6C, (uint8_t)(g_sq_badread > 255u ? 255u : g_sq_badread), 0);
        puts_("  Warning: NOT A FLOOR — "); putdec(g_sq_badread);
        puts_(" of "); putdec(n);
        puts_(" samples came from a FAILED read and carry stock's 0x40 substitute,\n"
              "     not a measurement. Any percentile below is an artefact of that sentinel. The 0x6c\n"
              "     QUERY is not answering: check the query reply printed above (NONE = no matched\n"
              "     reply). `rf full` is known to break it; a full `dmr2 rx` mode\n"
              "     entry restores it.\n");
    }

    /* Restore after `open`: the arm's leading CARRIER_READY 0x00 pair, the operating record (DMR_REC_6C), then
     * CARRIER_READY 0x02, which commits an SQ_LEVEL write (step 41 of dmr_rx_enter; stock sends it after its record
     * write). */
    if(open_mode){
        sq_cr_pulse("sqcr0a", 0x00); sq_cr_pulse("sqcr0b", 0x00);   /* the arm's own leading pair */
        sct_field_send(0x05, sq_rec6c, 13, MODE_DMR, "sqrestore");   /* restore the operating record */
        sq_cr_pulse("sqcr1", 0x02);   /* release, not another 0x00 — see sq_cr_pulse's note */
    }

    for(uint32_t i = 0; i < n; i++)                            /* sort DESCENDING, as stock does */
        for(uint32_t j = 0; j + 1 < n - i; j++)
            if(v[j] < v[j+1]){ uint16_t t = v[j]; v[j] = v[j+1]; v[j+1] = t; }

    uint16_t ours = (uint16_t)(((uint16_t)sq_rec6c[7] << 8) | sq_rec6c[8]);   /* LO_D of the operating record */
    puts_("  samples="); putdec(n);
    puts_("  max=0x");        puthex(v[0], 4);
    puts_("  2nd=0x");        puthex(v[1], 4);        puts_(" (stock cmd 0x19 STARTS here)");
    puts_("\n  median=0x");   puthex(v[n/2], 4);      puts_(" (stock cmd 0x0d picks this)");
    puts_("  min=0x");        puthex(v[n-1], 4);
    /* Stock's five percentiles: its command 0x19 starts at the 2nd-highest sample and walks five positions down the
     * descending set — samples 1/25/49/73/97 of 100 — requiring each to verify, and returns the fifth (near the lowest
     * sample: the most sensitive threshold that still verifies). */
    {
        static const uint8_t P100[5] = {1, 25, 49, 73, 97};   /* stock's indices, for n == 100 */
        puts_("\n  stock cmd 0x19 walk (samples 1/25/49/73/97 of 100, descending):");
        for(int k = 0; k < 5; k++){
            uint32_t idx = (n == 100u) ? (uint32_t)P100[k]
                                       : ((uint32_t)P100[k] * n) / 100u;   /* scaled, NOT stock-exact */
            if(idx >= n) idx = n - 1u;
            puts_(" 0x"); puthex(v[idx], 4);
        }
        puts_(n == 100u ? "  <- the LAST is stock's answer\n"
                        : "  Note: SCALED, not stock-exact: stock samples exactly 100. Re-run `sq measure`\n"
                          "     with no count for a stock-faithful reading.\n");
    }
    puts_("\n  our frozen OOBE_LO=0x"); puthex(ours, 4);
    puts_("  <- compare. Stock calibrates OOBE_LO per unit; a constant far from this radio's floor shows the gap.\n");
    puts_("  (0x6c re-SENT; a bare 0x6c does NOT take effect - MEASURED. If this left the\n"
          "   thresholds open, re-arm with `dmr2 rx d5`.)\n");
}
/* Wire facts for the DMR receive arm (the step tables and their walker):
 *  - Field 0x3d's on-wire record is 23 bytes (field + 22) per the SCT's own length table (see g_hw_bytes in
 *    engine.inc.c). Stock's template is 24 bytes; sending the template instead of the wire length overruns the field
 *    by two bytes.
 *  - WORK_MODE (0x18) is fid + three payload bytes (length 4 in the SCT's table), and stock sends `00 00 00` /
 *    `01 00 00`. A length question is settled by the SCT's length table, not by a capture ring that stores three
 *    payload bytes for every field. WORK_MODE layout (CT3258 Table 1-21, §1.2.13): byte1 bits3-0 = 0 idle / 1 RX /
 *    2 TX / 3 full duplex, bit7 = two-point-mod disable, bit6 = calibration loop; byte2 bits[7:4] = modem loop mode
 *    (1 codec, 2 4FSK loopback, 3 packet, 4 FEC, 5 vocoder, 6 decimator), bits[3:0] = audio loopback (a different
 *    numbering); byte3 = debug mode (0 = none, Table 1-23).
 *  - DMR_CALL_OPTION (0x79) Data[0] = 0x41 is direct mode. Stock's captured Data[1..3] = 40 42 44 are repeater-mode
 *    counts (Data[2] = 0x42 = four good CACH bursts before a slot is verified + a repeated LC header), and CACH does
 *    not exist in direct mode; the vendor's direct-mode example zeroes them: `79 41 00 00 00 00`.
 *  - The arm's records beyond stock's first-CHAN_D window are load-bearing: an arm cut to stock's 36 records
 *    receives nothing at all. When cutting a sequence, stop on the field, not on a count.
 *  - A packet TYPE byte (CT3258 Table 1-2): bit5 = read, bit4 = far end, bits3-0 = packet type (0x35 = a far-end
 *    DMR read; 0x30 = read | far | control, the type the SCT pushes its RX reports on). */

/* MON-TU-GUARD */  /* the include order in main.c is load-bearing: a wrong order is a compile error */
#ifndef MON_UNIT_CMD_SYS
#error "audio.inc.c must be #included AFTER cmd_sys.inc.c"
#endif
#ifndef MON_UNIT_CRYPTO_CMDS
#error "audio.inc.c must be #included AFTER crypto_cmds.inc.c"
#endif
#ifndef MON_UNIT_FLASH
#error "audio.inc.c must be #included AFTER flash.inc.c"
#endif
#ifndef MON_UNIT_IO
#error "audio.inc.c must be #included AFTER io.inc.c"
#endif
#ifndef MON_UNIT_PANEL
#error "audio.inc.c must be #included AFTER panel.inc.c"
#endif
#ifndef MON_UNIT_RF
#error "audio.inc.c must be #included AFTER rf.inc.c"
#endif
#ifndef MON_UNIT_RTC_HOP
#error "audio.inc.c must be #included AFTER rtc_hop.inc.c"
#endif
#ifndef MON_UNIT_SCT
#error "audio.inc.c must be #included AFTER sct.inc.c"
#endif
#ifndef MON_UNIT_VOICE
#error "audio.inc.c must be #included AFTER voice.inc.c"
#endif
#define MON_UNIT_AUDIO 1
/* audio.inc.c — the analog audio path: the AT1846S receive-audio setup, the SCT3258 baseband init and play-state
 * sequences, the TLV320AIC3204 codec route (written through the SCT's I2C relay), the speaker/amp pins, the live
 * squelch, the RDA5802N broadcast-FM receiver, and the `audio` console command (cmd_audio) with its status dashboard.
 * An amalgamation unit: main.c #includes it, so the whole monitor is one translation unit (static inlining, exact
 * bit-bang timing). Not compiled on its own; no include guards.
 *
 * What other units call: the analog channel entry and boot audio sequence (audio_boot_seq), rf_rxaudio_replay, the
 * codec route and HPL shadow, squelch_poll / the audio gate (stock_indicator_update), usb_audio_route, the I2C bus
 * helpers (i2c_*, g_i2c) and analog_cfg3c_resend.
 *
 * Threads and timing. Every I2C transaction takes the g_i2c mutex for its whole length, because the RDA5802N is also
 * driven from the GUI's FM Radio view. The squelch poll runs many times a second and must stay short. The codec cannot
 * be read back reliably, so the firmware keeps shadows of what it wrote (the HPL source, the codec route). */
/* (The uptime clock is g_boot_ms, kernel.inc.c.) */
/* Stock's AT1846S RX-audio setup for FM, captured live from a patched stock radio: the full RX-audio config — DSP block
 * (0x13/0x15/0x32-0x66), BANK-1 block (0x7F=1..0x07-0x12..0x7F=0), CTCSS (0x4A/0x4D/0x4E), band-path 0x1F=0x9AEx, and
 * rx_on/unmute 0x30=0x7026. A partial version (~5 of these ~64 writes) gives silence. */
/* ══ CAPTURE-REPLAY TABLE — DECODED ═══════════════════════════════════════════════════════════
 *   SOURCE  : stock capture at 145.5 MHz (VHF), VERIFIED against the D878 image
 *   DEVICE  : AT1846S
 *   DECODED : FULL. Every entry is attributed to the stock function that owns it — run the gate with
 *             --show for the per-entry list. [25..53] is not "capture" at all: it is stock's own 25 kHz WIDE analog
 *             channel-bandwidth profile, whose 23-write tail ({0x3A,0x44C3}..{0x7F,0x0000}) is reproduced
 *             byte-for-byte AND in order (the same profile as rf_ana_wide_profile).
 *   BAND/UNIT: 0x32/0x34 ARE band-dependent — stock's profile branches them at 200/300 MHz ({0x32,0x75E3}/
 *             {0x34,0x2B89} for <200 and >=300 MHz; 0x75E4/0x2B8B only for 200-300 MHz). The table holds
 *             0x75E3/0x2B89, stock's value at both 145.5 and 440 (the 222 MHz variant has no PA). The band otherwise
 *             lives in regs 0x05 + 0x1F, and the frequency words are NOT in this table: every call site follows with
 *             rf_tune(g_cur_khz), which owns the sub-band, the per-unit trim, the VCO cal and the latch. Frequency
 *             must never re-enter this table.
 *   GATE    : check_rxaudio_table.py (an order-only prerequisite of `make`)
 *   OPEN    : (a) there is no 12.5 kHz arm here — a narrow analog channel's profile comes from rf_ana_profile;
 *             (b) stock writes 0x13 = (NAND RF chip == "1846N") ? 0xB100 : 0xA100 — one of the two, never both. An
 *                 AT1846S takes 0xA100, as shipped;
 *             (c) [12] {0x44,0x09F9} is a captured VOLUME and [10]/[20] {0x58,0x8085} a runtime-computed filter
 *                 word: per-setting values frozen into a config table.
 * Do not delete "redundant" repeats: stock's own repeats are deliberate (R-S2). */
static const uint16_t g_stock_rxaudio[][2] = {
    {0x30,0x7006},{0x30,0x70A6},{0x1F,0x5AE2},{0x30,0x4006},{0x3A,0x40C3},{0x7A,0x204B},{0x79,0x1E3C},
    {0x1F,0x5AE2},{0x64,0x2AD5},{0x3A,0x40C3},{0x58,0x8085},{0x40,0x0030},{0x44,0x09F9},{0x1F,0x9AE2},
    /* {0x05,0x8763},{0x29,0x0023},{0x2A,0x85C0} removed — sub-band + freq_hi/lo =
     * 145,500 kHz. rf_tune(g_cur_khz) runs immediately after every replay and owns all three. */
    {0x4A,0x6540},{0x4D,0x6540},{0x4E,0x20C2},{0x58,0x8085},
    {0x3A,0x40E1},{0x5B,0x0604},{0x4D,0x6540},{0x3A,0x40E8},{0x0A,0x43A0},{0x13,0xA100},{0x15,0x1F00},
    {0x32,0x75E3},{0x33,0x4495},{0x34,0x2B89},{0x3A,0x44C3},{0x3C,0x0408},{0x41,0x070F},{0x3F,0x29D2},  /* 0x32/33/34 in stock order: the stock 25 kHz profile's <200 / >=300 MHz arm (correct at both 145.5 and 440 MHz) */
    {0x48,0x1E3B},{0x50,0x010A},{0x56,0x0B22},{0x60,0x203E},{0x62,0x2346},{0x65,0x248A},{0x66,0xFF2E},
    {0x7F,0x0001},{0x07,0x0214},{0x08,0x0224},{0x09,0x0314},{0x0A,0x0324},{0x0B,0x0344},{0x0C,0x0384},
    {0x0D,0x1384},{0x0E,0x1B84},{0x0F,0x3F84},{0x12,0xE0EB},{0x7F,0x0000},{0x49,0x0C96},{0x48,0x1E39},
    {0x30,0x7006},{0x30,0x7026},{0x1F,0x9AE2},{0x1F,0x9BE2},{0x1F,0x9BE2},{0x1F,0x9AE2},
};
/* The one replayer of g_stock_rxaudio. The table embeds stock's 25 kHz profile, whose 0x13 is a chip branch (the
 * AT1846N flag): 0xA100 on an AT1846S (the table's literal), 0xB100 on an AT1846N. A caller looping over the literal
 * table would give an AT1846N the S arm on every RX entry, so every replay goes through here (checked by
 * check_rxaudio_table.py). */
static void rf_rxaudio_replay(void){
    for(unsigned i=0;i<sizeof(g_stock_rxaudio)/sizeof(g_stock_rxaudio[0]);i++){
        uint8_t r = (uint8_t)g_stock_rxaudio[i][0];
        uint16_t v = g_stock_rxaudio[i][1];
        if(r == 0x13u && rf_chip_1846n()) v = 0xB100u;                /* the profile's AT1846N arm */
        at1846_write(r, v);
    }
}
/* Stock's analog boot+init SCT sequence: the full 139-packet capture from a confirmed analog-FM channel cold boot,
 * reproduced byte-for-byte (verified by round-trip). Two details a truncated capture gets wrong: reg0x10 is 0x14 at
 * BOOT (0x17 is the play-time value), and CTC_PARAM (0x00 3d ...) is 23 bytes (ending 00 76 03 b3 50 00, the tone
 * param). Boot personality: stock boots the SCT with the RAW mode-0 loader for analog -> `audio rx` boots mode 0.
 * 17 01 (APP LOADED) is the correct analog ACK. Un-mute is done at play time by the reactive loop (audreact_poll).
 * Format: TYPE, NFIELDS, field-bytes... */
static const uint8_t g_sct_init[] = {
    /* CAPTURE-EXACT: stock's 91-command analog channel-entry sequence, extracted verbatim from the
     * SCT boot-capture (868_app_sctbootcap.bin, ). This is stock's FULL setup (blob + these
     * 91 cmds); supersedes the old 139-packet (88 junk) and the 51-packet audio-window subset.
     * Format: TYPE, NFIELDS, field-bytes... Ends WORK_MODE=01 + carrier 0x19=02 + P1_R10 unmute + 6f=01. */
    0x00,0x02,0x2d,0x01,
    0x05,0x06,0x79,0x41,0x40,0x42,0x44,0x00,
    0x00,0x02,0x10,0x04,
    0x00,0x02,0x10,0x10,
    0x00,0x0c,0x70,0x01,0x84,0x5c,0x3b,0xe1,0x3f,0x62,0x84,0x57,0x3c,0x7b,
    0x00,0x0c,0x70,0x21,0x84,0x5c,0x3b,0xe1,0x3f,0x62,0x84,0x57,0x3c,0x7b,
    0x00,0x0c,0x70,0x02,0x87,0xbd,0x39,0x79,0x42,0x67,0x87,0xe8,0x37,0x3e,
    0x00,0x0c,0x70,0x22,0x87,0xbd,0x39,0x79,0x42,0x67,0x87,0xe8,0x37,0x3e,
    0x00,0x0c,0x70,0x03,0x98,0x67,0x37,0xe6,0x3e,0xc2,0x98,0x57,0x39,0x13,
    0x00,0x0c,0x70,0x23,0x98,0x67,0x37,0xe6,0x3e,0xc2,0x98,0x57,0x39,0x13,
    0x05,0x02,0x1d,0xff,
    0x05,0x06,0x41,0x00,0x10,0x00,0x00,0x00,
    0x05,0x0d,ANA_REC_6C,   /* the D878 analog SQ_LEVEL, by name (not the 868's 00 02 00 5a) */
    0x05,0x03,0x1c,0x00,0x00,
    0x00,0x03,0x69,0x05,0x46,
    0x00,0x03,0x68,0x07,0xd0,
    0x40,0x06,0x00,0x01,0x12,0x04,0x00,0x00,
    0x40,0x06,0x00,0x01,0x13,0x08,0x00,0x00,
    0x40,0x06,0x00,0x01,0x3c,0x0c,0x00,0x00,
    0x40,0x06,0x00,0x01,0x10,0x14,0x00,0x00,
    0x40,0x06,0x00,0x01,0x34,0x80,0x00,0x00,
    0x40,0x06,0x00,0x00,0x56,0xa0,0x00,0x00,
    0x40,0x06,0x00,0x00,0x58,0x20,0x00,0x00,
    0x05,0x09,0x7a,0x00,0x85,0x02,0xd0,0x02,0xd0,0x02,0xd0,
    0x00,0x0d,DMR_REC_6B,
    0x05,0x04,0x18,0x00,0x00,0x00,
    0x05,0x02,0x1a,0x02,
    0x05,0x02,0x77,0x01,
    0x00,0x02,0x2a,0x00,
    0x00,0x0d,0x39,0x08,0x00,0x08,0x00,0x00,0x00,0x01,0xf4,0x08,0x00,0x11,0x59,
    0x05,0x03,0x2c,0x0d,0xac,
    0x05,0x02,0x6f,0x00,
    0x05,0x02,0x6f,0x80,
    0x05,0x04,0x18,0x00,0x00,0x00,
    0x00,0x02,0x10,0x10,
    0x05,0x02,0x1a,0x82,
    0x05,0x02,0x77,0x01,
    0x05,0x03,0x26,0x00,0x00,
    0x00,0x17,DMR_REC_3D,
    0x00,0x02,0x2a,0x00,
    0x00,0x0d,0x39,0x08,0x00,0x08,0x00,0x00,0x00,0x01,0xf4,0x08,0x00,0x11,0x59,
    0x00,0x0c,0x3c,0xc2,0x46,0x50,0x05,0x78,0x09,0xc4,0x05,0xdc,0x01,0x0e,
    0x00,0x0d,DMR_REC_6B,
    0x05,0x03,0x2c,0x0d,0xac,
    0x05,0x02,0x19,0x00,
    0x05,0x03,0x26,0x00,0x00,
    0x05,0x04,0x18,0x01,0x00,0x00,
    0x05,0x02,0x1a,0x82,
    0x05,0x02,0x6f,0x00,
    0x05,0x02,0x19,0x02,
    0x23,0x01,0x32,
    0x05,0x02,0x19,0x00,
    0x05,0x02,0x1a,0x80,
    0x05,0x02,0x19,0x00,
    0x40,0x06,0x00,0x01,0x10,0x40,0x00,0x00,
    0x05,0x03,0x26,0x00,0x00,
    0x05,0x04,0x18,0x01,0x00,0x00,
    0x05,0x02,0x19,0x02,
    0x40,0x06,0x00,0x01,0x10,0x14,0x00,0x00,
    0x00,0x02,0x3e,0x00,
    0x00,0x03,0x69,0x05,0x46,
    0x05,0x04,0x18,0x00,0x00,0x00,
    0x05,0x03,0x26,0x00,0x00,
    0x00,0x17,DMR_REC_3D,
    0x00,0x0c,0x3c,0xc2,0x46,0x50,0x05,0x78,0x09,0xc4,0x05,0xdc,0x01,0x0e,
    0x00,0x0d,DMR_REC_6B,
    0x00,0x02,0x2a,0x00,
    0x05,0x03,0x26,0x00,0x00,
    0x05,0x04,0x18,0x01,0x00,0x00,
    0x05,0x02,0x19,0x02,
    0x05,0x02,0x19,0x00,
    0x40,0x06,0x00,0x01,0x10,0x40,0x00,0x00,
    0x05,0x03,0x26,0x00,0x00,
    0x05,0x04,0x18,0x01,0x00,0x00,
    0x05,0x02,0x19,0x02,
    0x40,0x06,0x00,0x01,0x10,0x14,0x00,0x00,
    0x05,0x02,0x19,0x00,
    0x40,0x06,0x00,0x01,0x10,0x40,0x00,0x00,
    0x05,0x03,0x26,0x00,0x00,
    0x05,0x04,0x18,0x01,0x00,0x00,
    0x05,0x02,0x19,0x02,
    0x40,0x06,0x00,0x01,0x10,0x14,0x00,0x00,
    0x40,0x06,0x00,0x01,0x10,0x14,0x00,0x00,
    0x05,0x02,0x6f,0x01,
    0x05,0x02,0x19,0x00,
    0x40,0x06,0x00,0x01,0x10,0x40,0x00,0x00,
    0x05,0x03,0x26,0x00,0x00,
    0x05,0x04,0x18,0x01,0x00,0x00,
    0x05,0x02,0x19,0x02,
    0x40,0x06,0x00,0x01,0x10,0x14,0x00,0x00,
    0x05,0x02,0x6f,0x01,
};
/* g_sct_clean does NOT truncate this replay: g_sct_init is the capture-exact stock init (91 records / 662 bytes) and
 * the walker always sends all of it. g_sct_clean gates ONLY two things, and the `audio clean` reply says so:
 *   - the three analog-power codec_wr_p writes (P1_R1/R2/R10) below, and
 *   - arming the legacy reactive play/mute-burst loop (g_audreact).
 * Note: do not re-add a truncation without a capture to justify the new length — the old "51/405" figures
 *   describe an array that no longer exists. */
static int g_sct_clean = 1;
static uint32_t g_init_7a_withheld = 0;   /* 0x7a withheld outside DMR: analog init records + engine converge PASSES (the
                                           * converge keeps the record owed, so each analog converge while it is owed counts once) */
/* re-send the init table's ONE ANALOG_CFG (0x3c) record through sct_field_send — the same per-record
 * path (and the same SUB_CFG3C substitution, analog_cfg3c_fill) sct_replay_init uses. Caller holds g_bus (settings_service). */
static void analog_cfg3c_resend(void){
    sct_rec_t c; sct_rec_init(&c, g_sct_init, sizeof(g_sct_init));
    while(sct_rec_next(&c)){
        if(c.n < 1u || c.pay[0] != 0x3Cu) continue;
        { uint8_t sv = g_sct_settle; g_sct_settle = 1; (void)sct_field_send(c.t, c.pay, c.n, MODE_ANALOG, "cfg3c"); g_sct_settle = sv; }
        return;
    }
}
static void sct_replay_init(void){
    int npkt=0, n_noreply=0, n_err=0;
    g_inlog_n=0; g_inlog_on=1;   /* capture the SCT reply of every init packet for `sct indump` */
    sct_rec_t c;   /* Stage 2: shared bounds-checked cursor (same guard as before) */
    sct_rec_init(&c, g_sct_init, sizeof(g_sct_init));   /* always the full 91-record capture — see the g_sct_clean note above */
    while(sct_rec_next(&c)){ uint8_t t=c.t, n=c.n; const uint8_t *p=c.pay;
        uint8_t fld = n>0 ? p[0] : 0;
        uint8_t val = n>1 ? p[1] : 0;
        /* PER-UNIT cal substitution (mirror of the DMR init): read the modulator/audio-gain fields from
         * THIS radio's NAND (struct C/D) rather than the hardcoded capture. On R1 these EQUAL the literals
         * (verified by `voice calinit`, no behaviour change); on any other unit it uses ITS own cal. Every
         * other packet is sent byte-identical to before, so the working analog RX is unaffected. */
        /* the SHARED substitution point (sct_canon_subst, voice.inc.c), not a second copy of this logic. The D878 builds
         * 0x39 for every mode by frequency, so analog uses dmr_modcal_fill too (measured at 440 MHz: 08 00 08 00 08 00
         * 01 f4 08 00 05 be, ACK 00). */
        /* Use the send's OWN answer, with no second drain: sct_field_send is SCTW_FULL, which includes SCTW_WAIT, so
         * it already drains the ACK inside its retry loop and returns the result. A second sct_wait_drain() after it
         * has nothing left to read and scores SILENT (a deterministic false "noreply" count at every boot) (R-M2).
         * Note, deliberately not changed here: the settle is also applied twice — once inside the send (SCTW_SETTLE,
         * force-enabled by g_sct_settle=1) and again by the rf_msdelay() below. That changes BOOT TIMING, which is
         * bench-validated, so it needs its own change and its own measurement. */
        /* DMR_OFFSET 0x7a is DMR-only on the D878: its applier sends it only in DMR mode. This table is the 868's analog
         * cold boot, which still carried it; in analog mode the record is withheld (counted). The boot replay in DMR mode
         * is unchanged. 0x79 DMR_CALL_OPTION is also DMR by name, but no caller of its D878 sender could be found
         * (computed dispatch), so no mode gate is proven for it and it is still sent. */
        if(g_mode == MODE_ANALOG && t == 0x05u && fld == 0x7Au){ g_init_7a_withheld++; continue; }
        int r;
        { uint8_t sv=g_sct_settle; g_sct_settle=1;        /* analog opts IN: these times are proven here */
          r = sct_field_send(t, p, n, MODE_ANALOG, "init");
          g_sct_settle=sv; }
        /* STOCK-MATCHED INIT PACING (timed bothdir capture , DWT-cycle timestamps @HCLK 120 MHz (hw-verified; the capture predates that correction),
         * cross-calibrated by the six 0x70 coeff writes measuring 54.67ms = the known ~52ms).
         * The SCT ACKs each cmd in ~47us BUT loads the codec/vocoder in the background for hundreds of
         * ms to >1.5s afterward. Stock waits a FIXED wall-clock time regardless of the fast ACK; we were
         * proceeding on the ACK -> firing the vocoder/codec cmds before the SCT finished loading ->
         * half-applied bring-up -> SCT never enters echo mode -> silence. Measured stock gaps:
         *   2d01 CODEC_SELECT ->  170ms   |   1004 VOCODER_SEL(val 04) -> 1574ms (vocoder load)
         *   1010 VOCODER_SEL(val 10) -> 112ms |   each 0x70 coeff -> 54.67ms   |   rest ~4.6ms */
        /* now the SHARED stock settle table (sct_field_settle_ms) rather than a private
         * copy — this walker was the ONLY one that had it. 5 ms base pacing preserved. */
        uint32_t dly = sct_field_settle_ms_raw(MODE_ANALOG,fld,val); if(!dly) dly = 5;  /* ANALOG: always applied (proven here) */
        rf_msdelay(dly);
        npkt++; if(!(r&1)) n_noreply++; if(r&2) n_err++;   /* always tally (cheap); store for `sct validate` */
    }
    g_inlog_on=0;
    g_sct_ana_rx = 1u; g_sct_ana_rx_gen = g_sct_gen;   /* the analog receiver runs in THIS lifetime (#159, sct.inc.c) */
    g_sct_last_pkts=(uint32_t)npkt; g_sct_last_noreply=(uint32_t)n_noreply; g_sct_last_err=(uint32_t)n_err;
    if(g_sct_verify){
        puts_("sct_replay_init: "); putdec(npkt); puts_(" pkts, ");
        putdec(n_noreply); puts_(" no-reply, "); putdec(n_err); puts_(" 0x17-err\n");
    }
}
/* Stock's SUSTAINED-AUDIO outbound bursts, captured from a confirmed analog-FM-audio session. Stock re-sends the FULL
 * config burst on every carrier cycle — not just P1_R10+WORK_MODE. Format: TYPE, NFIELDS, field-bytes... (as
 * g_sct_init). The play burst ends P1_R10=0x40; the mute burst ends P1_R10=0x10 (0x3c=0xC2, 0x39=...1159,
 * 0x6c=forced-open): stock's codec-apply sweep.
 * Polarity: AIC3204 SLAA557 5.3.14 makes P1_R10 D6 MUTE-WHEN-1, so
 *     0x40 = 0b0100_0000 -> D6=1 -> MUTED        0x10/0x14/0x18 -> D6=0 -> UNMUTED at that gain
 * Note: the tables are verbatim captures and are not edited: `g_audio_mute_burst` — the burst NAMED "mute" — ends
 * with 0x10, D6 CLEAR, i.e. UNMUTED. Either the name is wrong or the analog path relies on it for something not yet
 * decoded; it stays as captured until the table is decoded (R-S2). */
/* Built from a timestamped RTOS trace of stock's play-state sequence (field order: 7a 6b 18 1a 77 2a 39 2c 6f 6f
 * 18 10 1a 77 26 3d 2a 39 3c 6b 2c 19 26 18 1a 6f 19). Short commands' payloads are the trace's; the long ones
 * (7a/6b/39/3d/3c) are g_sct_init's. Stock sends no 0x6c here and no 0x40 codec relay at the end; it does send
 * 0x7a (DAC gain 85/02d0/02d0/02d0), 0x2a twice, 0x10, and the repeated 0x18/0x1a/0x77/0x6b/0x2c/0x39. */
static const uint8_t g_audio_play_burst[] = {
    0x05,0x09,0x7a,0x00,0x85,0x02,0xd0,0x02,0xd0,0x02,0xd0,
    0x00,0x0d,DMR_REC_6B,
    0x05,0x04,0x18,0x00,0x00,0x00,
    0x05,0x02,0x1a,0x02,
    0x05,0x02,0x77,0x01,
    0x00,0x02,0x2a,0x00,
    0x00,0x0d,0x39,0x08,0x00,0x08,0x00,0x00,0x00,0x01,0xf4,0x08,0x00,0x11,0x59,
    0x05,0x03,0x2c,0x0d,0xac,
    0x05,0x02,0x6f,0x00,
    0x05,0x02,0x6f,0x80,
    0x05,0x04,0x18,0x00,0x00,0x00,
    0x00,0x02,0x10,0x10,
    0x05,0x02,0x1a,0x82,
    0x05,0x02,0x77,0x01,
    0x05,0x03,0x26,0x00,0x00,
    0x00,0x17,DMR_REC_3D,
    0x00,0x02,0x2a,0x00,
    0x00,0x0d,0x39,0x08,0x00,0x08,0x00,0x00,0x00,0x01,0xf4,0x08,0x00,0x11,0x59,
    0x00,0x0c,0x3c,0xc2,0x46,0x50,0x05,0x78,0x09,0xc4,0x05,0xdc,0x01,0x0e,
    0x00,0x0d,DMR_REC_6B,
    0x05,0x03,0x2c,0x0d,0xac,
    0x05,0x02,0x19,0x00,
    0x05,0x03,0x26,0x00,0x00,
    0x05,0x04,0x18,0x01,0x00,0x00,
    0x05,0x02,0x1a,0x82,
    0x05,0x02,0x6f,0x00,
    0x05,0x02,0x19,0x02,
};
static const uint8_t g_audio_mute_burst[] = {
    0x05,0x02,0x1a,0x80,
    0x05,0x03,0x26,0x00,0x00,
    0x05,0x04,0x18,0x01,0x00,0x00,
    0x05,0x02,0x19,0x02,
    0x05,0x0d,ANA_REC_6C,   /* the D878 analog SQ_LEVEL, by name (not the 868's 00 02 00 5a) */
    0x05,0x02,0x1a,0x80,
    0x00,0x17,DMR_REC_3D,
    0x00,0x0d,0x39,0x08,0x00,0x08,0x00,0x00,0x00,0x01,0xf4,0x08,0x00,0x11,0x59,
    0x00,0x0c,0x3c,0xc2,0x46,0x50,0x05,0x78,0x09,0xc4,0x05,0xdc,0x01,0x0e,
    0x00,0x0d,DMR_REC_6B,
    0x05,0x03,0x2c,0x0d,0xac,
    0x05,0x02,0x19,0x00,
    0x05,0x02,0x19,0x00,
    0x05,0x03,0x26,0x00,0x00,
    0x05,0x04,0x18,0x01,0x00,0x00,
    0x05,0x02,0x19,0x02,
    0x40,0x06,0x00,0x01,0x10,0x10,0x00,0x00,
};
/* Replay a captured burst (TYPE,n,field-bytes...). Same send+drain as sct_replay_init but a uniform
 * short timeout — these are status/config packets (no slow 0x2D/0x10). Used by audreact_poll. */
/* Stage B: the walk is hw_run_seq(); only the POLICY lives here. The per-record
 * RDY-poll + CS drain moved into the interpreter verbatim as SEQ_DRAIN — same loop bounds (45/40),
 * same order, same GPIO. This function is now a policy declaration and a call. */
static const hw_seq_pol POL_BURST = {
    .mode = MODE_ANALOG, .pol = SCTW_SUBST, .flags = SEQ_DRAIN, .delay_ms = 0,
    .tag = "burst", .file = MON_FILE, .line = MON_LINE, .pre = 0, .post = 0
};
static void sct_replay_burst(const uint8_t *arr, uint32_t sz){
    (void)hw_run_seq(arr, sz, &POL_BURST, 0);
}
/* Single TLV320 codec register write via the SCT 0x40 I2C relay. Field fmt = {00 PAGE REG VAL 00 00}; the relay
 * sets PAGE, writes REG=VAL, then auto-restores page 0, so each write is atomic w.r.t. page: pass the page
 * explicitly. +drain ACK (DS <=40ms). */
static void hw_mute(void);   /* engine.inc.c (later in the amalgamation): the ONE HPL mute — `audio rx 0` */
static int codec_wr_p_at(uint8_t page, uint8_t reg, uint8_t val){
    const char *cf = _codec_caller_file; uint16_t cl = _codec_caller_line;   /* snapshot: nested writes must not retag us */
    uint8_t f[6]={0x00,page,reg,val,0x00,0x00};
    int sdr=0;
    for(int retry=0; retry<3; retry++){        /* Phase 5: ack-check EVERY codec write (all callers, incl the
                                                * DMR-TX 2pt-mod route) + retry a NAK — no fire-and-forget codec write */
        sct_send(0x40,f,6); rf_msdelay(2);
        /* Budget 200 ms. A budget near the datasheet maximum (40 ms) leaves almost no headroom, and any write that runs
         * near the maximum then times out and is recorded as a failure (E-0102 "CODEC write got NO REPLY"). Stock's
         * codec-relay helpers poll up to 200 times for the 40 17 00 relay ACK, but each poll is ~1 us, so stock's own
         * budget is ~200 us + reader time: the 200 ms here is this firmware's ceiling, not stock's. It costs nothing on
         * a healthy write, because the wait returns as soon as RDY drops. */
        sdr = sct_wait_drain("codec",SCT_ACK_MS,8,1); /* bit0=replied, bit1=NAK(0x17 errcode!=0); stock allows 200ms */
        /* Note: READ THIS EXACTLY: the loop breaks on NOT-A-NAK, so a NO-REPLY is retried
         * ZERO times — only an explicit 0x17 reject is resent. The comment below this loop speaks of
         * "failing ALL THREE attempts", which is true only for the NAK path; it is NOT what happens
         * to the no-reply that E-0102 records. Code and comment disagreed and the comment is the one
         * people read, so it is corrected rather than the behaviour.
         * DO NOT "fix" this into retrying a no-reply until says WHY the reply is missing: if
         * the ACK is MIS-ASSOCIATED (the write landed, an earlier drain consumed its reply) then a
         * resend writes the register twice for nothing and hides the real defect. Retry is only right
         * if the reply is genuinely LOST. */
        if(!(sdr&2)) break;                     /* not a NAK -> done (INCLUDING a silent no-reply) */
        if(retry<2) rf_msdelay(15);             /* NAK -> settle + resend */
    }
    /* Stage A.5 — NO observer call here, and that is the CORRECTED design . The first
     * cut added one, on the belief that this path bypassed the trunk. It does not: sct_send() is a
     * macro over sct_send_at() -> sct_field_send_m_real(), so the 0x40 frame above ALREADY reaches
     * the trunk, where hw_shadow_observe()'s t40 branch records it. A second call was redundant, and
     * worse, the NAK guard it carried could never fire — the trunk observes BEFORE this function has
     * a reply to inspect. One reporter, at the chokepoint. */
    /* Capture the failure (R-C2). A write failing all three attempts must leave a trace even when the caller
     * ignores this return, so it is recorded here, at the chokepoint:
     *   bit1 set   = the device answered 0x17 with a nonzero errcode -> an explicit REJECT
     *   bit0 clear = it never answered at all, a different and usually worse failure */
    /* bit0 = TX keyed. That is the bit the open question needs: the converge runs from the RX arm,
     * the TX key, the un-key and the leave, and a fix that skips the output stage "while TX is
     * keyed" is worthless if the failing converge is not during TX.
     * Note: g_tx_active only. g_mode_armed lives in mode_dmr.inc.c, which the amalgamation includes
     * AFTER this file — I wrote it in anyway and the compiler caught it. Recorded rather than
     * worked around: reaching forward for a later unit is the dependency the include order exists
     * to prevent, so the armed bit stays unavailable here until something declares it properly. */
    uint8_t st = (uint8_t)(g_tx_active ? 1u : 0u);
    if(sdr & 2)         fault_note_at(E_CODEC_NAK,     page, reg, g_sct_last_ec, cf, cl, st);
    else if(!(sdr & 1)) fault_note_at(E_CODEC_NOREPLY, page, reg, 0xFF,           cf, cl, st);
    return sdr;
}

/* ROUTE THE DAC TO THE SPEAKER. Enabling the amplifiers (PA7/PE0/PE4) says nothing about what feeds them. The
 * AIC3204's P1/R0x0C selects the HPL source: 0x04 = D2 = IN1L, the ANALOG BYPASS — microphone straight to the speaker —
 * and 0x08 = D3 = L-DAC, the decoded/vocoded audio. Amps on with the route left on the bypass means the mic is audible
 * in standby and received audio has no path out.
 * 0x08 is verified by ear on this hardware: `audio beep`, which sets exactly this, produces an audible tone, proving
 * DAC -> HPL -> HM8872 -> speaker works.
 * Note: a deliberate deviation from stock (R-R2), scoped as narrowly as it can be. Stock does not host-write these
 * registers (the SCT sets them over its private I2C), so this forces the TWO routing registers only — not
 * g_codec_route's ~25 (clocks, PRB, power, MICPGA), which would be a far larger departure. Driver power and unmute are
 * left alone: an audible mic shows the drivers are already powered and unmuted, so the route is the only thing wrong.
 * Note: unconfirmable by readback: the SCT 0x6A codec read is a stub on V2.01.07BA (0/5 roundtrips), so this register
 * cannot be read back in any state; the ear is the instrument.
 * Way back, no reflash: `audio cw 1 0C 04` restores the bypass. */
/* Returns 1 only if BOTH writes were answered without a NAK. codec_wr_p_at already records a
 * failure at the chokepoint (E_CODEC_NAK / E_CODEC_NOREPLY); this return exists so the BOOT LOG can
 * say whether the speaker's source was actually selected — the difference between "the fix ran and
 * something else clicks" and "the fix never took", which an ear alone cannot tell apart. */
/* THE HPL-SOURCE WRITE SHADOW. The codec cannot be read back (the SCT 0x6A read is a stub on
 * V2.01.07BA), and the SCT parks P1/R0x0C on 0x04 (the IN1L mic bypass) on its own init — so the only
 * thing firmware can KNOW about the route is what IT last commanded. This tracks that: 0x08 = L-DAC
 * (the RX voice path), 0x04 = IN1L (mic bypass = the sidetone). The audio-gate instrument reports it,
 * and a re-arm that never calls codec_hp_route_dac() leaves it wherever the last write put it — which,
 * combined with the READABLE amp gate (PA7/PE3), is the sidetone condition made measurable.
 * Note: It is the COMMANDED route, not the chip's: an SCT re-park is invisible to it (nothing to read). */
static uint8_t g_hp_route = 0x04;   /* SCT-init default = mic bypass, until codec_hp_route_dac() runs */
static int codec_hp_route_dac(void){
    int a = codec_wr_p(0x01, 0x0C, 0x08);  /* P1_R12: HPL <- L-DAC (D3), not IN1L (D2 = the mic bypass) */
    int b = codec_wr_p(0x01, 0x0D, 0x08);  /* P1_R13: HPR <- R-DAC                                     */
    if((a & 1) && !(a & 2)) g_hp_route = 0x08;   /* record what we commanded (P1/R0x0C = L-DAC) */
    return ((a & 1) && !(a & 2) && (b & 1) && !(b & 2)) ? 1 : 0;
}
/* ===== AIC3204 DIGITAL-PATH ROUTE (the SCT-private codec regs the host normally never sends) =====
 * The demod audio path is ALL-DIGITAL through the codec:
 * AT1846S AFOUT -> codec IN1R -> R-MICPGA -> ADC -> SCT3258 DSP -> DAC -> HPL -> HM8872 -> speaker.
 * The ADC/DAC power + routing regs (esp. P1_R12=0x08 = L-DAC->HPL, the DIGITAL route) are written by
 * the SCT firmware over its PRIVATE I2C, so they never appear in a host trampoline capture and are
 * NOT in g_sct_init. If the SCT's internal init does not set them, forcing them via the 0x40 relay should
 * complete the path. KEY: P1_R12=0x08 (D3 L-DAC->HPL), NOT 0x04 (D2 analog bypass).
 * {page,reg,val}, powered->routed->gain order. */
/* ══ CAPTURE-REPLAY TABLE — DECODED ═══════════════════════════════════════════════════════════
 *   SOURCE  : NOT a capture. Derived from the AIC3204 documentation (SLAA557 §3.2, the config guide SLAA404) —
 *             these registers are SCT-PRIVATE, so they never appear in a host capture. There is no captured ground
 *             truth to fall back on.
 *   DEVICE  : AIC3204 codec (via the SCT type-0x40 relay)
 *   DECODED : FULL — all 26 entries. Every page/register in the inline comments is verified against the AIC3204
 *             datasheet register map; the names also live in the legend as `aic3204_regs` (conf=proven, cited), so
 *             tools and firmware decode them from ONE source (R-S1).
 *   BAND/UNIT: NEITHER. Codec clocking/power/routing carries no band and no per-unit calibration — unlike
 *             g_stock_rxaudio or SQ_LEVEL's OOBE_LO (per-unit). Safe to replay across units and bands, which is
 *             NOT true of the other tables here.
 *   GATE    : check_codec_route.py — every entry must be a legend-known AIC3204 register, and the table must stay
 *             DEFAULT-OFF.
 *
 * DEFAULT-OFF, deliberately: g_codec_force_route = 0. Stock's analog path does WORK_MODE + gains + packets but NEVER
 * writes the codec LDO/clocks/power/routing — the SCT's analog blob owns the output stage. So this is an A/B arm
 * (`audio route 1`), not shipped behaviour.
 * Note: P0_R82 (0x52) is the ADC FINE GAIN ADJUST register, whose D7/D3 are the L/R ADC mutes — writing 0x00 unmutes at
 * 0 dB.
 * Do not delete "redundant" repeats: stock's own repeats are deliberate (R-S2). */
static const uint8_t g_codec_route[][3] = {
    /* ANALOG POWER / LDO FIRST: without this the HPL driver has NO POWER = guaranteed SILENCE
     * (SLAA557 §3.2 + TI E2E). SCT-private; force it. */
    {0x01,0x01,0x08},                                  /* P1_R1: disable crude AVDD-from-DVDD */
    {0x01,0x02,0x01},                                  /* P1_R2: enable Master Analog Power / internal LDO */
    {0x01,0x0A,0x08},                                  /* P1_R10: common-mode = 1.65V (3.3V supply) */
    /* CLOCKS (SCT-private + MCLK-gated per revalidation; WORK_MODE=RX brings MCLK up from the SCT as
     * I2S master, codec is slave — set the internal dividers so ADC+DAC advance). ~48kHz @ MCLK. */
    {0x00,0x0B,0x81},{0x00,0x0C,0x82},                 /* NDAC=1(pwr), MDAC=2(pwr) */
    {0x00,0x0D,0x00},{0x00,0x0E,0x80},                 /* DOSR = 128 */
    {0x00,0x12,0x81},{0x00,0x13,0x82},                 /* NADC=1(pwr), MADC=2(pwr) */
    {0x00,0x14,0x80},                                  /* AOSR = 128 */
    /* PRB + ADC/DAC power + unmute */
    {0x00,0x3C,0x01},{0x00,0x3D,0x01},                 /* DAC PRB=P1, ADC PRB=R1 */
    {0x00,0x3F,0xD6},{0x00,0x40,0x00},                 /* DAC on (L+R) + unmute */
    {0x00,0x51,0xC0},{0x00,0x52,0x00},                 /* ADC on (L+R) + ADC Fine Gain Adjust: unmute @0dB */
    /* Output driver power + HPL route (THE fix: P1_R12=0x08 = L-DAC->HPL DIGITAL, not 0x04 bypass) */
    {0x01,0x09,0x20},{0x01,0x0C,0x08},                 /* HPL powered + HPL route = L-DAC (DIGITAL, D3) */
    {0x01,0x0D,0x08},{0x01,0x10,0x17},                 /* HPR route = R-DAC + HPL gain +23dB unmuted */
    /* MICPGA input routing — IN1L is the confirmed host demod route; IN1R kept as a hedge */
    {0x01,0x34,0x80},{0x01,0x36,0x01},                 /* L-MICPGA+ IN1L (PRIMARY demod), L-MICPGA- CM2L */
    {0x01,0x37,0x40},{0x01,0x39,0x01},                 /* R-MICPGA+ IN1R (hedge),        R-MICPGA- CM2R */
    {0x01,0x3B,0x0C},{0x01,0x3C,0x0C},                 /* L/R-MICPGA vol +6dB unmute (0x0C = captured ground-truth) */
};
/* Runtime gate for the host-forced codec output-stage route. DEFAULT 0 = skip it, matching the traced stock
 * analog audio path (the stock field engines send WORK_MODE + gains + packets but never write the codec LDO /
 * clocks / power / routing: the SCT analog blob owns the output stage).
 * 1 (`audio route 1`) = force g_codec_route, for an A/B without reflashing; 0 = stock (default). */
static int g_codec_force_route = 0;
/* g_rx_order: 1 = STOCK peripheral order (reset SCT -> AT1846S/analog UP -> stream blob); 0 = legacy
 * (SCT booted first, into a barren context). Tests whether the SCT audio init needs the analog path
 * already live at boot, as stock has it. Default 1 = test stock order. Toggle: `audio order 0|1`. */
static int g_rx_order = 1;
/* g_rx_pure: 1 = send ONLY stock's byte-identical SCT sequence (sct_boot + sct_replay_init) — skip
 * the monitor-added SET_I2C_ADDR=0x30 (0x2e) and the extra WORK_MODE_RX (0x18 01) that stock NEVER
 * sends (0 occurrences in the from-reset capture). The 0x2e override redirects g_sct_init's 0x40
 * codec-relay writes away from where stock sends them -> prime silence suspect. GPIO path enables
 * (PE3 amp, PC4 RX) are kept (stock drives those too, just via other code). Toggle: `audio pure 0|1`. */
static int g_rx_pure = 1;
/* ===== Full hardware-state snapshot (RCU enables + every GPIO CRL/CRH/IDR/ODR) =====
 * SAME address list is used by the stock trampoline (build_hwsnap_patch.py) so the two snapshots diff
 * register-for-register. Finds ANY firmware-controllable delta between stock-playing-audio and our
 * monitor's boot-time init. Order/values fixed — do NOT reorder (the stock decoder assumes this list). */
static const uint32_t g_hwsnap_addr[] = {
  0x40021000u,0x40021004u,0x40021014u,0x40021018u,0x4002101Cu,0x4002102Cu, /* RCU: CTL,CFG0,AHBEN,APB2EN,APB1EN,CFG1 */
  0x40010800u,0x40010804u,0x40010808u,0x4001080Cu,   /* GPIOA CRL,CRH,IDR,ODR */
  0x40010C00u,0x40010C04u,0x40010C08u,0x40010C0Cu,   /* GPIOB */
  0x40011000u,0x40011004u,0x40011008u,0x4001100Cu,   /* GPIOC */
  0x40011400u,0x40011404u,0x40011408u,0x4001140Cu,   /* GPIOD */
  0x40011800u,0x40011804u,0x40011808u,0x4001180Cu,   /* GPIOE */
  0x40011C00u,0x40011C04u,0x40011C08u,0x40011C0Cu,   /* GPIOF */
  0x40012000u,0x40012004u,0x40012008u,0x4001200Cu,   /* GPIOG */
};
#define HWSNAP_N (sizeof(g_hwsnap_addr)/sizeof(g_hwsnap_addr[0]))
static uint32_t g_bootsnap[HWSNAP_N]; static int g_bootsnap_valid=0;
static uint32_t g_bootlog[6];                         /* [0]=SCT boot status,[1]=pkts,[2]=noreply,[3]=nak,[4]=RF id,
                                                       * [5]=audio window: b4=valid b3=route ACKed b2=PA7 b1=PE4 b0=PE3 (the
                                                       *     amp state the silencing window saved+restored). Was documented as
                                                       *     "verify pass/fail packed" and never written by anything. */
static void hwsnap_take(uint32_t *out){ for(unsigned i=0;i<HWSNAP_N;i++) out[i]=REG(g_hwsnap_addr[i]); }
static void hwsnap_dump(const uint32_t *s){
    for(unsigned i=0;i<HWSNAP_N;i++){ puthex32(g_hwsnap_addr[i]); puts_(": "); puthex32(s[i]); putc_('\n'); }
}
static int g_boot_audio = 1;                           /* 1 = run audio_boot_seq() at BOOT in stock order (SCT reset early -> AT1846S+RDA -> blob late) */
static void codec_route_digital(void){
    unsigned n = sizeof(g_codec_route)/sizeof(g_codec_route[0]);
    uint32_t naks0 = g_sct_naks;                       /* 0x40 relay NAKs (errcode 7 = codec I2C didn't ACK) */
    for(unsigned i=0;i<n;i++)
        codec_wr_p(g_codec_route[i][0], g_codec_route[i][1], g_codec_route[i][2]);
    uint32_t naks = g_sct_naks - naks0;
    puts_("  codec route: "); putdec(n); puts_(" writes, "); putdec(naks);
    puts_(" NAK'd (errcode!=0). ");
    puts_(naks==0 ? "all ACKed (codec reachable at 0x30 OR relay rubber-stamps)\n"
                  : "*** some NAK'd -> codec not responding at I2C 0x30 (wrong addr / in reset)\n");
}
/* Send a TYPE-0x05 SCT status/control packet (e.g. WORK_MODE field 0x18, carrier field 0x19) + drain the ACK
 * reply, as stock's WORK_MODE sender does. Same drain pattern as codec_wr_p (DS <=40ms reply). Used by
 * `audio unmute` + the reactive loop. */
static void sct_status_send(const uint8_t *f, uint32_t n){
    sct_send(0x05,f,n); rf_msdelay(2);
    sct_wait_drain("status",SCT_ACK_MS,8,1);
}
/* Single TLV320 codec register write via the SCT 0x40 I2C-relay (fmt: 00 01 reg val 00 00), + drain ACK. */
__attribute__((unused)) static void codec_wr(uint8_t reg, uint8_t val){   /* kept: page-1 codec-write convenience API (codec_wr_p is the primitive) */
    codec_wr_p(0x01, reg, val);   /* {00 01 reg val 00 00} = stock's captured TLV320 codec-bypass write (page 1) */
}
/* Read one TLV320 codec register via the SCT 0x6A I2C_OPERATION read relay (CT3258 PI §1.2.68).
 * Unlike the 0x40 relay (write-only, codec-only), 0x6A does a raw I2C READ to ANY
 * connected device and returns the byte. Request: TYPE=0x20 (read bit set), fields=[0x6A, i2c_addr, reg, 1].
 * Response (raw field bytes, no 84 A9 61 header): [0x6A, data] on success, or [0x17, errcode] (ACK_MESSAGE)
 * on failure — errcode 6 = "error in processing field" (read not implemented in this personality / wrong
 * address), errcode 7 = "I2C write error" (codec NAK'd / not present). The page is selected first by a 0x40
 * write of P0_R0=page (the page register lives at reg 0x00 on every page). This is the ONE host-side window
 * into the SCT-private codec state (resolves "SCT clobbers our writes" / "did our writes stick" without a
 * logic analyzer). REQUIRES the SCT running (caller must have booted it); the 0x6A is a codec-bypass sibling,
 * not a UART. Returns: 0..255 = reg value; -1 = no RDY (timeout, SCT not booted); -2.. = -(ACK errcode);
 * -512 = no 0x6A/0x17 marker in the response bytes. */
/* Raw 0x6A I2C_OPERATION read: issues the read, drains up to `cap` response bytes into buf, returns the
 * count (n), or -1 if the SCT never signalled RDY (dead). SINGLE source of the drain logic — codec_rd_p
 * parses it; `audio crdraw` dumps it raw. `settle_ms` lets a caller widen the FIFO settle when a longer
 * response is being chased (the default 2 ms may drain before the full frame lands). */
static int codec_rd_raw(uint8_t page, uint8_t reg, uint8_t i2c_addr, uint8_t *buf, int cap, int settle_ms){
    codec_wr_p(0x00, 0x00, page);                  /* P0_R0 = page-select (selects the target page) */
    uint8_t f[4]={0x6A, i2c_addr, reg, 0x01};
    sct_send(0x20, f, 4);
    if(!hpi_wait_ready()) return -1;              /* no response within timeout -> SCT not running */
    rf_msdelay(settle_ms);                         /* let the full response land in the SCT FIFO */
    int n=0;
    GD_BRR=HPI_CS;
    for(int g=0; g<cap && !(GD_IDR&HPI_RDY); g++) buf[n++]=hpi_read_byte();  /* drain response FIFO */
    GD_BSRR=HPI_CS; hpi_data_in();
    return n;
}
static int codec_rd_p(uint8_t page, uint8_t reg, uint8_t i2c_addr){
    uint8_t buf[8]; int n=codec_rd_raw(page, reg, i2c_addr, buf, 8, 2);
    if(n<0) return -1;                            /* no response within timeout -> SCT not running */
    for(int i=0;i<n;i++){
        if(buf[i]==0x6A && i+1<n) return buf[i+1];        /* success: 0x6A + data byte */
        if(buf[i]==0x17 && i+1<n) return -(int)buf[i+1];  /* ACK error: 0x17 + errcode (negated) */
    }
    return -512;                                  /* no 0x6A/0x17 marker found */
}
/* Print one codec-register read result (used by `audio crd` and the beep readback). */
static void codec_rd_print(uint8_t page, uint8_t reg, uint8_t addr, int v){
    puts_("  crd P"); puthex(page,1); puts_("_R"); puthex(reg,2); puts_(" @0x"); puthex(addr,2);
    if(v>=0){            puts_(" = 0x"); puthex((uint8_t)v,2); puts_(" (OK — read back)\n"); }
    else if(v==-1){      puts_(" : no RDY (timeout — SCT not running / not booted)\n"); }
    else if(v>-512){     uint8_t e=(uint8_t)(-v); puts_(" : ACK err 0x"); puthex(e,2); puts_(" (");
        puts_(e==6?"error in processing field — 0x6A read not implemented / wrong addr"
             : e==7?"I2C write error — codec NAK'd / not present"
             : "other"); puts_(")\n"); }
    else {               puts_(" : no 0x6A/0x17 marker in response\n"); }
}
/* Read one SCT config-register field via TYPE=0x20 (CT3258 PI §1 config-read). Drains pending FIFO
 * first, sends the read, drains the response. Returns #bytes in buf (response payload after the 0x20
 * marker; noloop-proven pattern). buf must be >=16 bytes. 0 = SCT not responding. */
/* query field `fid` with stock's matched read (sct_query: TYPE 0x23, the reply WHOSE field is
 * fid, bounded 200 ms) and format its PAYLOAD as hex into out (>= 31 B). Returns out, or 0 if the SCT did not answer.
 * Replaces sct_cfg_fmt(), which formatted whatever raw bytes the fixed-4 ms sct_cfg_read had caught . */
static char* sct_q_fmt(uint8_t fid, char *out){
    static const char hx[]="0123456789ABCDEF"; uint8_t pl[16]; int o=0;
    int n = sct_query(fid, pl, (uint8_t)sizeof pl, 200);
    if(n < 0) return 0;
    for(int i=0;i<n && o<30;i++){ uint8_t v=pl[i]; out[o++]=hx[v>>4]; out[o++]=hx[v&0xF]; out[o++]=' '; }
    out[o]=0; return out;
}
/* RETIRED: bputhex / bputdec / append / lcd_vu — their only callers were `audio diag` + `audio micvu`. */
#define UI_MICVU_FS 2500u   /* MIC-VU bar full-scale (AMBE activity units). A constant: it has no
                            * setter, and a knob with no setter is not a knob (R-S4). */
/* Full RX-state readback validation, shared by `audio verify` and the fused `audio rx` (inline right after
 * init). Reads back the AT1846S regs + GPIO pins the audio path writes and compares them with the stock-captured
 * end-state (g_stock_rxaudio + stock's audio-on state), plus an SCT WORK_MODE/SQ_LEVEL config readback and a codec
 * 0x6A probe. Codec P1_R10/routing/PRB/I2S are unverifiable (0x6A returns a fixed 0x00 on this baseband), and
 * that caveat is printed. Returns #passing checks (out of 17: 10 AT1846S + 7 GPIO). Run after init while still
 * plugged. */
static int audio_verify_print(void){
    puts_("=== AUDIO STATE VERIFY (RE-expected vs actual) ===\n");
    /* AT1846S — fully readable via at1846_read. Expected = stock captured end-state (g_stock_rxaudio).
     * flag: 0=stock-captured exact, 1=ours/varies (informational, never a fail), 2=status-bit (mask). */
    /* 0x1F's expectation is the word our band path last WROTE (with the GPS bits) — it was a VHF literal
     * (0x9BA2) that could only pass at 145 MHz with GPS off; the bench runs UHF with GPS on. A readback that differs
     * from our own last write still means something clobbered it, which is what this row is for. */
    const uint16_t e1f = at1846_wire_val(0x1F, g_rf1f_last);
    /* the profile rows follow the Band width: wide (stock's 25 kHz profile: 0x0A 0x43A0, 0x15 0x1F00, 0x30 0x7026)
     * or narrow (stock's 12.5 kHz profile: 0x4380, 0x1100, 0x4026); a correct narrow entry must not read as a
     * mismatch */
    const uint16_t e0a = g_ana_wide ? 0x43A0u : 0x4380u, e15 = g_ana_wide ? 0x1F00u : 0x1100u;
    const uint16_t e30 = (uint16_t)(rf_bw_base() | 0x0026u);
    const struct { uint8_t reg; uint16_t expect; uint8_t flag; const char *name; } R[] = {
        {0x00,0x1846,0,"dev id"},{0x05,0x8763,0,"filter/band"},{0x0A,e0a,0,"PGA/bias RX (by Band width)"},
        {0x0D,0x8000,2,"PLL lock (bit15 RO)"},{0x13,0xA000,2,"DSP (RO bits masked; low byte 0xf2 + bit8 are RO/status)"},{0x15,e15,0,"DSP (by Band width)"},
        {0x1F,e1f,0,"band/mux (= our band path's last write incl. GPS bits)"},{0x2A,0x0000,1,"freq (OURS: rf_tune, varies)"},
        {0x30,e30,0,"rx_on/unmute (by Band width)"},{0x44,0x09F9,1,"vol (stock=0x09F9; audio rx sets 0x0FFF)"},
    };
    int npass=0,nfail=0;
    for(unsigned i=0;i<sizeof(R)/sizeof(R[0]);i++){
        uint16_t a=at1846_read(R[i].reg); int ok;
        if(R[i].flag==2) ok=(a & R[i].expect)==R[i].expect;
        else if(R[i].flag==1) ok=1;
        else ok=(a==R[i].expect);
        puts_("  AT1846 0x"); puthex(R[i].reg,2); puts_(" "); puts_(R[i].name);
        puts_(" exp=0x"); puthex(R[i].expect,4); puts_(" got=0x"); puthex(a,4);
        puts_(ok?"  PASS":"  *** MISMATCH"); if(R[i].flag==1) puts_(" (info)"); puts_("\n");
        if(ok) npass++; else if(R[i].flag!=1) nfail++;
    }
    /* GPIO, readable via IDR. Expected audio-on end-state: PE3 HIGH, PE4/PE5 LOW, PE6 LOW (stock's squelch-open
     * state), PA8/PC6/PD6 HIGH (SCT rail, rf_poweron/hpi_ensure). PE2 left as USB (not checked). */
    uint32_t pe=REG(0x4001180Cu), pa=REG(0x4001080Cu), pc=REG(0x4001100Cu), pd=REG(0x4001140Cu);
    puts_("  GPIO raw: PE=0x"); puthex(pe&0xFFFF,4); puts_(" PA8="); putdec((pa>>8)&1);
    puts_(" PC6="); putdec((pc>>6)&1); puts_(" PD6="); putdec((pd>>6)&1); puts_("\n");
    { int pe3=(pe>>3)&1,pe4=(pe>>4)&1,pe5=(pe>>5)&1,pe6=(pe>>6)&1;
      int pa8=(pa>>8)&1,pc6=(pc>>6)&1,pd6=(pd>>6)&1;
      struct { int v; int e; const char *n; } G[] = {
        /* PE4/PE5 LOW: stock's RX-audio state is PE3 HIGH, PE4/PE5 LOW (captured GPIOE ODR=0x800b); PE5 is the
         * LDMOS PA enable. */
        {pe3,1,"PE3 route"},{pe4,0,"PE4 (low: stock RX audio)"},{pe5,0,"PE5 PA-en (low on RX)"},{pe6,0,"PE6 T/R=RX"},
        {pa8,1,"PA8 SCT-en"},{pc6,1,"PC6 SCT-pwr"},{pd6,1,"PD6 SCT-rst"},
      };
      for(unsigned i=0;i<sizeof(G)/sizeof(G[0]);i++){
        puts_("  "); puts_(G[i].n); puts_("="); putdec(G[i].v);
        puts_(G[i].v==G[i].e?"  PASS":"  *** MISMATCH"); puts_("\n");
        if(G[i].v==G[i].e) npass++; else nfail++;
      }
    }
    /* Codec: the 0x6A readback returns a fixed 0x00 on this baseband (bench-verified). Print the attempt + the
     * caveat so the limit is visible. Needs the SCT booted. */
    puts_("  Codec (0x6A readback — BENCH-VALIDATED STUB, NOT authoritative):\n");
    hpi_ensure();
    { static const uint8_t addrs[3]={0x18,0x30,0x34};
      for(int ai=0;ai<3;ai++){ int v=codec_rd_p(0x01,0x10,addrs[ai]);   /* P1_R16 HPL gain */
        puts_("    P1_R10 @0x"); puthex(addrs[ai],2); puts_(": ");
        if(v>=0){ puts_("0x"); puthex((uint8_t)v,2); puts_(" (STUB — likely fixed 0x00, ignore)\n"); }
        else if(v==-1) puts_("no RDY (boot SCT first)\n");
        else if(v>-512){ puts_("ACK err 0x"); puthex((uint8_t)(-v),2); puts_(" (0x6A not impl in this personality)\n"); }
        else puts_("no marker\n");
      }
    }
    /* SCT readback — WORK_MODE(0x18) + the SQ_LEVEL measurement (0x6C) via stock's matched query . */
    { char hx[40]; const char *r;
      puts_("  SCT WORK_MODE(0x18): "); r=sct_q_fmt(0x18, hx); puts_(r ? r : "(no response — SCT not booted)");
      puts_("  SQ_LEVEL(0x6C) NB|WB|OOBE|Inband: ");
      r=sct_q_fmt(0x6C, hx); puts_(r ? r : "(no response)"); putc_('\n');
      puts_("  AT1846 RSSI(0x1B)=0x"); puthex(at1846_read(0x1B),4); puts_("  (RX signal level — non-zero = carrier present)\n");
    }
    puts_("=== VERIFY: "); putdec(npass); puts_(" PASS, "); putdec(nfail);
    puts_(" FAIL  (AT1846S+GPIO fully observable; codec/SCT-private UNVERIFIABLE — 0x6A stub) ===\n");
    return npass;
}

/* idle-dashboard state: default ON (user choice) — wait_key() repaints it ~2 Hz at the prompt.
 * g_dash_chrome=0 forces a full redraw (static header/labels) on the next paint; repl() clears it
 * after every command so a command that drew its own LCD screen is cleanly replaced. */
static int      g_dash_idle = 1;
static int      g_dash_chrome = 0;
static uint16_t g_dash_tick = 0;
static void        ui_tick();                    /* the ONE renderer */
static uint8_t hw_get_volume(void);                       /* fwd: central engine (engine.inc.c, included later) */

/* USB insert/remove audio routing, as stock (mute = stock's audio teardown clears PE3/4/5; unmute = its jack
 * handler sets PE3, clears PE4/5). The shared USB/headphone jack: while USB is enumerated it owns the jack, so
 * mute the amp; on cable removal restore the speaker. Pure GPIO (PE3 amp gate), no codec write. Registered via
 * usb_cdc_on_present(); fires only on real plug/unplug transitions. PE2 (D+ pull-up) is deliberately NOT touched. */
/* Which GPIOE pins to drive HIGH on USB-unplug (speaker-amp ON). The two candidate states:
 *   0x08 = PE3 only  -> the hardware-proven RX-audio state; PE4/PE5 LOW. PE5=PA-enable
 *          so keeping it LOW is also PA-safe. This is the DEFAULT.
 *   0x38 = PE3/4/5 all high -> a branch of stock's audio-on routine (may be a different audio mode).
 * `ampcfg <hex>` changes it live for a bench A/B without reflashing. present -> always
 * all-LOW (mute) regardless, so the amp is never on while USB owns the shared jack. */
static uint32_t g_amp_on_pins = (1u<<3);           /* PE3 only, as stock (its jack handler sets PE3; a received call moves
                                                   * only PE3). PE4 HIGH lights the top LED blue. */
/* PA7 = the audio-active OUTPUT ENABLE (bench-proven: audio tracks PA7 exactly; PA7 LOW = silent even with
 * PE3/4/5 high). Stock drives it from the RX-active/PTT state; it is not a "TX LED". Drive HIGH for audio. */
/* pin_pa7_audio / pin_pe0_led are now static inline in mon.h (hoisted so rf.inc.c's TX path can call
 * them — audio.inc.c is #included AFTER rf.inc.c in main.c). Byte-equivalent (same gpio_cfg + GPIOA/E
 * BSRR/BRR). The PA7/PE0 role notes in the comment block above still apply. */
/* ===== Faithful emulation of stock's status-indicator + audio-enable driver =====
 * It computes an "active" flag from the channel config, a carrier/receiving check, the PTT state and the
 * operating mode, then drives:
 *   - PE0 (GPIOE b0) = green RX LED: HIGH when active + NOT muted + normal mode(0) + carrier/receiving.
 *   - PA7 (GPIOA b7) = AUDIO ENABLE: HIGH when active + NOT muted + audio-active mode (stock 0x0e) or a
 *                                      DMR/config gate. Stock's mode setter clears PA7 and tears down the audio
 *                                      path on any mode change, which shows PA7 is the audio gate (not an LED).
 *   - a master MUTE flag forces BOTH low.
 * Faithful reduction for the monitor (analog-FM RX = stock's audio-active mode): pass our own state.
 *   `active` = we are in a receive session (channel up, not TX);  `carrier` = squelch open / RSSI over
 *   threshold (AT1846S 0x1B/SQ);  `muted` = our audio-mute request.
 * This is the proper SQUELCH-GATED audio enable: PA7/PE0 follow the carrier instead of being forced high. */
static int radio_rx_call_active(void);   /* fwd: mode_dmr.inc.c (included later) — the DMR audio gate */
/* A PLAYING TONE OPENS THE AUDIO GATE, as stock's sound task does: it drops PA7, starts the MCU tone (TIMER3 PWM
 * on PB9, beep.inc.c), then raises PA7. The gate otherwise follows received audio only, so a tone at idle needs
 * its own term. Set/cleared ONLY by tones.inc.c (tone_start / tone_stop), read ONLY here, so the 10/s squelch
 * poll cannot close the gate mid-beep. Measured on stock's audible boot sound: PA7 = 1 and GPIOE ODR = 0x7f86
 * (PE0, PE3, PE4, PE5 all LOW), so a tone raises PA7 only (stock's PE3/PE4/PE5 on a tone is the top LED). */
static volatile uint8_t g_tone_amp = 0u;
/* THE FM RADIO HOLDS THE GATE. In stock, while the FM radio plays, the audio-active flag is forced to 1, PA7
 * opens (unless the volume knob is at 0) and PE0 is driven LOW (the RFIC/codec path's line; a radio call sets it
 * HIGH instead). Without this term the RDA plays into a closed gate. Set/cleared ONLY by Tools > FM Radio
 * (ui_tick.inc.c) and read ONLY here. */
static volatile uint8_t g_fm_audio = 0;
static void stock_indicator_update(int active, int carrier, int muted){
    if(g_fm_audio && !carrier){                    /* FM playing and no call: stock's FM branch */
        pin_pa7_audio(g_fm_audio); pin_pe0_led(0); pin_pe3_amp(0);   /* PA7 FOLLOWS the FM gate flag */
        return;
    }
    /* PE3 FOLLOWS THE GATE: stock's squelch FSM and DMR call path both end in ONE writer of PE3: HIGH while
     * receive audio is open, LOW otherwise. PE3 is also the top LED's GREEN element, which is how stock shows green
     * on RX (measured on stock through a call: only PE3 moved, ODR 0x6 -> 0xE). PE3 left high at idle = green at
     * idle. */
    if(!active || muted){                          /* stock: (active==0 || mute!=0) -> both LOW */
        pin_pa7_audio(0);                          /* audio OFF */
        pin_pe0_led(0);                            /* RX LED OFF */
        pin_pe3_amp(0);                            /* stock's PE3 writer, closed */
        return;
    }
    pin_pe0_led(carrier);                          /* green RX LED tracks carrier (stock mode0 + carrier) */
    pin_pa7_audio(carrier || g_tone_amp);          /* audio output enabled while a carrier is received, or a tone plays */
    pin_pe3_amp(carrier);                          /* stock's PE3 writer (open): receive-open line + GREEN LED. Not for a
                                                    * tone: stock's audible beep runs with GPIOE ODR 0x7f86 = PE3 LOW (and
                                                    * PE0/PE4/PE5 low), PA7 HIGH. */
}
/* ===== LIVE SQUELCH: auto-gate PA7/PE0 from the AT1846S carrier, run from wait_key's idle
 * poll (~10/s, runs even unplugged; same mechanism as audreact). Drives the stock indicator emulation above
 * with a real carrier. `audio sq [off]`; `audio sq off` forces PA7 HIGH again.
 *
 * ON by default: with the gate off, audio_boot_seq's DEMOD-UNMUTE + the amp coming on at unplug leave an
 * UNSQUELCHED FM receiver, i.e. a speaker full of hiss with no signal. Stock gates its audio on the carrier;
 * running unsquelched would be the deviation. squelch_poll's decision logic is stock's, unmodified.
 * Live squelch gate: 1 = on (default), `audio sq off` turns it off for a test. */
static int      g_squelch   = 1;
static uint16_t g_sq_tick   = 0;
static uint8_t  g_sq_last    = 0xFF;              /* last GATE state, to log transitions only */
static uint8_t  g_sq_state  = 0;                  /* 0 = closed (muted), 1 = open: stock's squelch-gate flag */
static uint8_t  g_sq_deb    = 0;                  /* consecutive sq_cmp samples agreeing: stock's debounce count */
static uint16_t g_sq_cmp    = 0;                  /* last AT1846S 0x1c (compare flags), as stock keeps it */
static uint8_t  g_sq_q      = 0;                  /* last AT1846S 0x21 low nibble (noise metric) */
static uint8_t  g_sq_good   = 0;                  /* quality verdict: stock's quality flag */
/* the tail detector's state is g_sa_det.ste / .sn: ONE detector state with the tone match (.match / .n),
 * rf.inc.c, stepped below. */
static uint32_t g_ste_dets  = 0;                  /* tails detected since boot (`audio sq`) */
static uint32_t g_sq_polls  = 0;                  /* analog squelch polls since boot: the poll RATE is the debounce's
                                                   * clock (stock polls at its 10 ms tick, measured ~100 Hz) */
/* THE THRESHOLD IS STOCK'S, AND SO IS THE CHOICE BETWEEN ITS TWO VALUES (D878, verified decompile):
 *      quality = (read(0x21) & 0xF) < (wide ? 10 : 6)
 * where `wide` is stock's predicate "channel is ANALOG (chan[8] bits 1:0 == 0) AND chan[8] bits 5:4 != 0", and
 * bits 5:4 are the channel's BAND WIDTH: the same predicate picks the 25 kHz RX profile, the 0x30 band nibble, the
 * squelch base and the SCT field-0x0d bandwidth bit. So a WIDE analog channel opens at once on a noise nibble
 * < 10, a NARROW one on < 6. squelch_poll only runs this on an analog channel (it returns early in DMR), so
 * g_ana_wide alone is stock's predicate. Note: bits 5:4 are not "TX-enable bits" (an 868-lineage name);
 * reading them that way opens a Narrow channel on a noise nibble of 6..9 that stock keeps closed. */
#define SQ_QUAL_TH_WIDE   10u   /* stock's wide threshold (a 25 kHz analog channel) */
#define SQ_QUAL_TH_NARROW  6u   /* stock's narrow threshold (a 12.5 kHz analog channel) */
static uint8_t sq_qual_th(void){ return g_ana_wide ? SQ_QUAL_TH_WIDE : SQ_QUAL_TH_NARROW; }   /* */
#define SQ_DEBOUNCE        2u                     /* stock: "if (++n > 2)" — the 3rd agreeing sample acts */
/* Background react/squelch loops run from wait_key (idle/line-read) and used to print transition lines
 * ASYNCHRONOUSLY — which spliced into the host's command echo / responses and garbled the remote link.
 * reclaim: the prints and their switch (`poll verbose`, default off, used by nothing) are gone. */
/* Stock's squelch, not an RSSI threshold of this firmware's own. In 180 s of RX stock WRITES the AT1846S 5 times and
 * READS it 37,999 — 0x1c and 0x21 ~100 Hz each from ONE poll, 0x0d ~10 Hz, and 0x1b only ~2.5 Hz. 0x1b is the one
 * register stock does NOT use for this decision.
 *
 * Stock's decision has TWO inputs and they do different jobs:
 *   0x21 low nibble  a NOISE metric (lower = cleaner). Below threshold => OPEN IMMEDIATELY, no
 *                    debounce. This is the fast path and the only thing that opens on a clean signal.
 *   0x1c bit 0       the AT1846S's own sq_cmp flag. Used ONLY while the noise metric says the signal
 *                    is poor, and then with a 3-sample debounce in BOTH directions.
 * Consequence: a GOOD quality reading never closes the gate. Closing happens only through the sq_cmp debounce, so a
 * clean carrier holds the audio open without a tail timer at all — which is why stock has none, and neither does
 * this.
 *
 * Note: not ported, deliberately: stock ends this decision at PE3 through a single writer (19 call sites, with a
 * global mute override), while this drives PA7+PE0 — a faithful emulation of a DIFFERENT stock function — and PE3/PE4
 * here belong to the USB/headphone jack routing. Moving the output pin is a pin-OWNERSHIP change, not a decision
 * change, and stock's arbitration between the squelch and the jack route is not yet reversed. The decision is aligned;
 * the pin is left alone. */
/* THE ANALOG "A CALL IS UP" SIGNAL, PUBLISHED ONCE.
 * g_sq_state is stock's own squelch gate, maintained by squelch_poll below — a clean
 * signal opens it immediately, and only a 3-sample sq_cmp debounce closes it. That IS "someone is
 * talking on this analog channel", and it needed no new detector: the D878 confirms the count too
 * (stock increments and compares with 3, our SQ_DEBOUNCE 2 with `if(++n > 2)`).
 *
 * TWO predicates need it and neither may own a copy: radio_rx_call_active() (mode_dmr.inc.c — the
 * roger beep's edge, the screen, the advert hold-off) and tone_rx_call_active() (tones.inc.c — "may a
 * tone sound right now"). They ask different questions and are deliberately separate; what they must
 * NOT have is two different answers to "is the analog gate open".
 * Note: MODE_ANALOG EXACTLY. g_sq_state is only refreshed on squelch_poll's analog branch, so in MODE_OFF
 * or MODE_DMR it holds whatever the last analog session left — a stale value that `!= MODE_DMR` would
 * happily report as a live call on an idle radio. */
/* on a CTC/DCS-squelch channel stock's call-side actions follow its AUDIO decision, so a carrier with the
 * wrong tone is not "a call up"; carrier squelch keeps the plain gate. */
static int analog_rx_open(void){
    return (g_mode == MODE_ANALOG) && g_sq_state && (!g_sa_sq_tone || g_sa_det.match);
}

static void squelch_poll(void){                   /* ~100/s under the RTOS (measured); ~10/s only in single-thread recovery mode, where the 7-hit STE debounce (~700 ms) cannot catch a 250 ms tail */
    if(g_tx_active) return;                       /* review fix E: during TX rf_tx_carrier owns PA7/PE0 (drives them LOW);
                                                  * don't let the squelch gate re-enable the audio amp over the TX isolation. */
    /* SAME REASONING, DIGITAL SIDE: in DMR the AT1846S discriminator is routed to the SCT
     * (reg 0x30 = 0x4026, bit7 = 0) and the speaker is fed by the SCT->codec path, so 0x1c/0x21 are not
     * measuring what reaches the ear. Letting an ANALOG noise metric drive PA7 during a digital call
     * could mute delivered voice on a marginal burst — the exact class of fault we are trying to remove.
     * The DMR driver owns the gate there, precisely as rf_tx_carrier owns it during TX.
     * Note: This is why arming the squelch does not reintroduce hiss in DMR: with no call the SCT feeds the
     * codec nothing, so there is no analog noise to hear in the first place.
     * (g_dmr_rxtrans would be the finer per-call flag, but mode_dmr.inc.c is included AFTER this file
     * in the amalgamation; g_mode comes from sct.inc.c and is the correct granularity anyway.) */
    if(g_mode == MODE_DMR){
        /* GATE ON CALL ACTIVITY, do not just return. An idle DMR radio HISSES: audio_boot_seq clears AT1846S reg 0x30
         * bit7 (DEMOD-UNMUTE) and AFOUT reaches the HM8872 DIRECTLY, not through the SCT or the codec, so the analog
         * noise floor is live on a digital channel.
         * Do not mute AFOUT instead: reg 0x30 = 0x4026 with bit7 = 0 is stock's DMR RX value, and that bit routes the
         * discriminator to the SCT. Stock gates the AMP (its squelch decision ends at PE3 through one writer, with a
         * global mute override), so this gates the same way, on the signal that actually means "there is audio": a
         * CHAN_D delivery inside the last 400 ms.
         * Note: not the analog 0x21/0x1c metric — an analog noise number must never mute a delivered digital burst (see
         * below). This uses call activity only. */
        stock_indicator_update(1, radio_rx_call_active(), 0);
        return;
    }
    /* stock's 10 ms poll, in stock's order: the compare flags first, then the quality evaluation */
    g_sq_polls++;
    g_sq_cmp  = at1846_read(0x1C);                /* bit0 = sq_cmp, plus the CTCSS/DCS detect bits */
    g_sq_q    = (uint8_t)(at1846_read(0x21) & 0x0Fu);
    g_sq_good = (uint8_t)(g_sq_q < sq_qual_th());            /* stock's quality evaluation (by Band width) */

    /* stock's squelch FSM, branch for branch */
    if(g_sq_good){
        if(!g_sq_state){ g_sq_state = 1; g_sq_deb = 0; }      /* clean signal: open at once */
    } else if(!g_sq_state){                                   /* poor signal, currently CLOSED */
        if(g_sq_cmp & 1u){ if(++g_sq_deb > SQ_DEBOUNCE){ g_sq_deb = 0; g_sq_state = 1; } }
        else g_sq_deb = 0;
    } else {                                                  /* poor signal, currently OPEN */
        if(!(g_sq_cmp & 1u)){ if(++g_sq_deb > SQ_DEBOUNCE){ g_sq_deb = 0; g_sq_state = 0; } }
        else g_sq_deb = 0;
    }
    /* STOCK'S STE DETECTOR, run from the same poll whenever the STE setting is on: 0x1c bit 8 is the AT1846S's
     * sub-audio match flag (the detector rf_ana_subaudio_rx tuned to the STE tone). 7 polls in a row with it set =>
     * STE DETECTED; then 15 polls in a row without it clear it. Stock's audio decision for a carrier-squelch analog
     * channel is squelch open AND NOT STE detected, so the far end's 250 ms tail tone mutes the speaker before its
     * carrier drops, and the noise burst of the squelch tail is never heard. Note: stock's green LED follows the
     * squelch alone; ours shares one indicator call with the audio gate, so the LED also goes off for the tail. */
    /* STOCK'S SUB-AUDIO, IN THE SAME POLL: the tail detector and, on a CTC/DCS-squelch channel, the tone/code match
     * (CTCSS bit 9 / DCS bit 7 or 6): subaudio.h's sa_poll, host-proven (subaudiohost). It reads the RX tone the
     * detector was CONFIGURED for (g_sa_rx_cfg, set by the receive entry), never the live setting. The tail detector
     * is "armed" (kept) only where the entry configured a bit-8 detector: the STE tone for THIS No-Signal Ste setting
     * on a no-tone channel, or 134.4 Hz on a DCS channel. */
    {   const uint8_t rt = sa_type(g_sa_rx_cfg);
        const int armed = (rt == SA_T_DCS) || (rt == SA_T_OFF && g_ste_rx_armed && g_ste_rx_armed == g_ste);
        const uint8_t ste0 = g_sa_det.ste, m0 = g_sa_det.match;
        sa_poll(&g_sa_det, g_sq_cmp, rt, sa_dcs_inv(g_sa_rx_cfg), g_sa_sq_tone, g_ste != 0u, SA_CTC_STE, armed);
        if(g_sa_det.ste && !ste0) g_ste_dets++;
        if(g_sa_det.match && !m0) g_sa_matches++;
    }
    /* stock's speaker decision: Carrier squelch = open and no tail; CTC/DCS = open and matched */
    stock_indicator_update(1, g_kf_monitor || sa_audio_open(&g_sa_det, g_sq_state, g_sa_sq_tone), 0);  /* PA7(audio)+PE0(LED) from the gate (+ STE) */
    g_sq_last = g_sq_state;
}
/* THE BOOT QUIET WINDOW: silence the speaker across the whole init.
 *
 * Without it the boot is audible as analog static, clicks and pops. The amp is not off during boot:
 * stock_gpio_full() applies stock's own GPIO map, whose GPIOE ODR = 0xDF8A has PE3 = 1, i.e. the speaker amp
 * gate ON, and the very next statements in main() are rf_poweron(); rf_init(); plus a ~1 s settle poll. A full
 * AT1846S bring-up with AFOUT feeding a live amp IS analog static (measured: `audio bootstate` reports
 * amp-on-entry PE3=1 PE4=0 PA7=0, which is exactly what 0xDF8A and GPIOA ODR 0xC401 predict).
 *
 * begin/end are separate so main() opens the window where the amp is actually switched on, while the close
 * stays inside audio_boot_seq where the codec route must be selected first.
 *
 * SAVE AND RESTORE: the exit state is byte-for-byte the entry state, so this can only remove noise and cannot
 * change whether audio works afterwards. A blanket "mute at the end" would silence analog RX on a standalone
 * boot, where nothing else re-enables the amp. begin() is IDEMPOTENT (whoever opens the window first owns the
 * saved state), so callers that run audio_boot_seq on their own (`audio rx`) still get a window, and a
 * double-open cannot capture an already-silenced state as if it were the entry state.
 *
 * Note: via the named HAL, not raw pokes: mon.h owns these pins and its helpers emit the iocap records; a raw
 * GPIOE_BRR write would be invisible in a capture. */
static uint8_t g_quiet_on = 0, g_quiet_pe3 = 0, g_quiet_pe4 = 0, g_quiet_pa7 = 0;
static void audio_quiet_begin(void){
    if(g_quiet_on) return;                             /* first opener owns the saved state */
    uint32_t odrE = GPIO_ODR(GPIO_BASE(4)), odrA = GPIO_ODR(GPIO_BASE(0));
    g_quiet_pe3 = (odrE & (1u<<3)) != 0;
    g_quiet_pe4 = (odrE & (1u<<4)) != 0;
    g_quiet_pa7 = (odrA & (1u<<7)) != 0;               /* NOT PE5 — that is the PA enable, not audio */
    g_quiet_on  = 1;
    pin_pe3_amp(0); pin_pe4_amp2(0); pin_pa7_audio(0); /* speaker dead for the whole init window */
}
static void audio_quiet_end(void){
    if(!g_quiet_on) return;
    pin_pe3_amp(g_quiet_pe3); pin_pe4_amp2(g_quiet_pe4); pin_pa7_audio(g_quiet_pa7);
    g_quiet_on = 0;
}
static void usb_audio_route(int present){
    /* The jack is shared: an enumerated USB DEVICE mutes audio; HEADPHONES or bare internal SPEAKER
     * both play. The discriminator is USB ENUMERATION, which is exactly what
     * drives this callback: present=1 only for a real USB host. So: present=1 (USB) -> mute amp;
     * present=0 (headphones OR nothing) -> full audio-ON (PA7 master enable + amp pins HIGH = listen).
     * PA7 kept HIGH throughout (harmless GD32 GPIO; means the transition only needs to flip amp pins). */
    /* PA7 is not driven here. It is the audio-active gate and stock drives it FROM THE CARRIER (the indicator
     * emulation above); driving it from USB cable presence would open the audio path at idle whenever the cable is
     * unplugged (usb_audio_route(0) is the ear-test configuration), overriding stock_indicator_update()'s gate and
     * producing a sidetone. The JACK routing below (PE3/PE4) is stock's (its audio teardown clears PE3/4/5, its
     * jack handler sets PE3), and the shared USB/headphone jack is a real hardware constraint. */
    /* PE5 IS THE EXTERNAL-PA ENABLE (mon.h pin_pe5_ext_pa) — NOT an amp pin, and this
     * callback runs from the USB poll at ANY time. It used to configure PE5 and write it in the "all amp pins LOW" BRR
     * on every presence change — dropping the PA mid-over behind the TX code (g_tx_active still 1) — and `ampcfg 38`
     * would have driven it HIGH on unplug, keying the LDMOS with no TX path, interlock or iocap record. Stock's audio
     * pins are PE3 (+PE4); PE5 is now outside this function entirely. Gate: check_gpio_rmw (no PE5 in amp masks). */
    gpio_cfg(4,3,CFG_OUT_PP); gpio_cfg(4,4,CFG_OUT_PP);  /* PE3/4 outputs — never PE5 */
    uint32_t all = (1u<<3)|(1u<<4);
    if(present){                                   /* USB in -> can't hear; mute amp */
        REG(0x40011814u)=all;                      /* PE3/4/5 LOW (GPIOE BC) */
    } else {                                       /* USB out -> RESTORE audio (this is the listen state) */
        REG(0x40011814u)=(all & ~g_amp_on_pins);   /* non-selected amp pins LOW */
        REG(0x40011810u)=g_amp_on_pins;            /* selected amp pins HIGH (audio-ON) */
    }
}
/* `ampcfg [hex]`: set/report which GPIOE pins go HIGH on unplug (amp-ON). e.g. `ampcfg 8` = PE3 only,
 * `ampcfg 18` = PE3/4 (PE5 is the PA enable and is refused). No arg = report. Does NOT drive pins now (amp stays
 * off while USB is connected); takes effect at the next unplug. For a bench A/B of the PE3-only vs all-high states. */
static void cmd_ampcfg(int argc, char *argv[]){
    if(argc>1){ int o=1; uint32_t v=parse_num(argv[1],&o); if(o) g_amp_on_pins = v & ((1u<<3)|(1u<<4)); }   /* never PE5 (PA) */
    puts_("ampcfg: on-unplug drives HIGH = 0x"); puthex(g_amp_on_pins,2);
    puts_("  PE3="); putc_((g_amp_on_pins>>3)&1?'1':'0');
    puts_(" PE4="); putc_((g_amp_on_pins>>4)&1?'1':'0');
    puts_((g_amp_on_pins==(1u<<3))?"  (PE3-only, HW-proven + PA-safe)\n"
         : g_amp_on_pins==((1u<<3)|(1u<<4))?"  (PE3+PE4)\n" : "\n");
}

/* ============================ STATUS DASHBOARD ==================================
 * A clean single-screen operating display for the 160x128 ST7735: big frequency, a signal-
 * strength bar (AT1846S RSSI 0x1B), a modulation/audio-activity bar (SCT in-band level 0x6C),
 * and a compact status block (PLL / chip / SCT / squelch / band / USB). Replaces the overlapping
 * ad-hoc debug screens. `full` redraws the static chrome (header + field labels); pass 0 on
 * subsequent frames to update only the live values (no flicker on the static parts). */
#define DSH_BG   RGB(0,0,0)
#define DSH_HDR  RGB(0,110,170)
#define DSH_LBL  RGB(150,150,150)
#define DSH_OK   RGB(0,235,90)
#define DSH_BAD  RGB(255,80,60)
#define DSH_VAL  RGB(255,255,255)
/* rows (y, top of each field) */
#define DSH_Y_FREQ  20
#define DSH_Y_SIG   42
#define DSH_Y_MOD   62
#define DSH_Y_ST1   84
#define DSH_Y_ST2   98
#define DSH_Y_FOOT  114
/* Reactive audio-gate loop. Stock's main redraw re-evaluates the carrier each UI tick and writes P1_R10=0x40
 * (UNMUTE) + WORK_MODE=01 (RX) on carrier-ON, and the mute ramp 0x40->0x17/18/19 + WORK_MODE=00 on
 * carrier-DROP. A static muted state that never reacts leaves the gate closed (silence). `audio rx` arms this
 * poll; it runs in the wait_key idle loop (~10/s). Carrier proxy = AT1846S RSSI (reg 0x1B>>8) with a 0x03
 * bench-calibrated threshold (stock detects the carrier from inbound SCT NEW_EVENT/0x7f status; RSSI is the
 * equivalent physical signal). Does NOT send a standalone 0x19: that crashes the analog SCT; 0x19=02 is sent
 * once, bundled in sct_replay_init. */
static uint8_t g_audreact=0, g_audreact_last=0xFF; static uint16_t g_audreact_tick=0;
/* LCD heartbeat: proves the CPU main-loop is still running when the console is dead (e.g. after
 * `audio rx cut` powers down USB). A spinner + counter that advance every idle tick. If the
 * animation keeps moving, the CPU is alive; if it freezes, we see the exact moment it hung. */
static uint8_t  g_hb_on=0; static uint16_t g_hb_tick=0; static uint32_t g_hb_n=0;
static void heartbeat_tick(void){
    static const char sp[4]={'|','/','-','\\'};
    /* b sized for the WORST case, not the typical one: "[/] " 4 + a 10-digit uint32 + " CPU ALIVE"
     * 10 + NUL = 25. The 24-byte buffer this replaced overflowed by one on a 10-digit counter. */
    char b[32]; char *p=b;
    *p++='['; *p++=sp[g_hb_n&3]; *p++=']'; *p++=' ';
    /* decimal counter so a frozen number is obvious */
    uint32_t v=g_hb_n; char t[10]; int i=0; if(!v){t[i++]='0';} while(v){t[i++]='0'+v%10;v/=10;}
    while(i--){ *p++=t[i]; } *p=0;
    /* through the ONE overlay path. This used to lcd_text the bottom pixel row direct,
     * which is exactly where ui_notify's status line lives — two owners of one row, last writer won.
     * The spinner + counter still prove the main loop is turning; ui_tick() renders them. */
    { const char *sfx=" CPU ALIVE"; while(*sfx) *p++=*sfx++; *p=0; }
    ui_notify(UI_INFO, b);
    if(!k_started) ui_tick();   /* with the kernel running t_ui paints it (it runs while g_hb_on) */
    g_hb_n++;
}
static void audreact_poll(void){
    if(!g_audreact) return;
    uint8_t rssi = (uint8_t)(at1846_read(0x1B)>>8);
    uint8_t carrier = rssi > 0x03 ? 1 : 0;            /* bench-calibrated: above 0x01 noise floor, catches weak dummy-load TX signal */
    if(carrier==g_audreact_last) return;              /* no transition: stock's cache also skips an unchanged state */
    g_audreact_last = carrier;
    if(carrier){                                      /* carrier-ON: replay stock's full PLAY burst (the wall fix) */
        sct_replay_burst(g_audio_play_burst, sizeof(g_audio_play_burst));
    }else{                                            /* carrier-DROP: replay stock's full MUTE burst */
        sct_replay_burst(g_audio_mute_burst, sizeof(g_audio_mute_burst));
    }
}
/* No input pin toggles on jack unplug/replug: the speaker cut-out is a mechanical jack switch, so there is no
 * plug-detect GPIO to poll. */
/* ===== bit-bang I2C bus scan on GPIOB (probe: is the AIC3204 codec on the GD32 I2C bus?) =====
 * The teardown left open whether the AIC3204's SCL/SDA reach the GD32 (PB6/PB7 bus, shared with the
 * accel + RDA5802N) or only the SCT3258 PIO0/PIO1. If the codec ACKs at 7-bit 0x18 here, we can drive
 * it DIRECTLY (and read it back — breaking the 0x6A-stub blindness). Open-drain, external pull-ups.
 * Default (and the CONFIRMED order) SCL=PB7 SDA=PB6. `i2cscan <scl> <sda>` may only swap the pair (6/7):
 * any other GPIOB pin belongs to someone (PB4/PB5 the AT1846S bus the service thread is using, PB8 NAND CS, PB9 the
 * beep, the LCD) and a scan bit-bangs 112 probes onto it; and the order in use is restored afterwards, so a scan in the
 * wrong order no longer leaves the FM tuner NAKing until reboot. */
#define I2CB_CRL  REG(0x40010C00u)
#define I2CB_IDR  REG(0x40010C08u)
#define I2CB_BSRR REG(0x40010C10u)
#define I2CB_BRR  REG(0x40010C14u)
static uint32_t g_i2c_scl=7, g_i2c_sda=6;   /* CONFIRMED bus order: SCL=PB7, SDA=PB6 (not the obvious 6/7) */
/* the bit-bang half-period IN TIME. A 300-pass volatile+nop spin compiled to 15 cycles a pass = 4500 cycles =
 * 37.5 us, i.e. a ~13 kHz bus whose speed was set by the compiler. Kept at that value (well inside I2C standard
 * mode: >= 4.7 us low / 4.0 us high), now independent of layout and -O level. */
#define I2C_HALF_US 37u
static void i2c_dly(void){ dwt_delay_us(I2C_HALF_US); }
/* ONE OWNER PER I2C TRANSACTION. The RDA5802N is driven from the GUI's FM Radio view (console
 * idle, no g_bus — R-U2: the GUI never takes the radio's bus) and from analog_rx_entry() / `audio` / i2cscan.
 * Every caller (`hw mode`, `audio rx`, the PTT-profile entry in dispatch(), the GUI FM view) is on the CONSOLE
 * thread, so no race has been shown; g_i2c is DEFENCE for a second I2C thread, kept because it costs nothing.
 * Two bit-banged transactions interleaved on PB6/PB7 would corrupt both. g_i2c is the device's own
 * lock, the g_adc shape: taken for one START..STOP, nothing under it takes another lock, so it cannot
 * invert with g_bus. And GPIOB CRL is shared with PB4 (the AT1846S SDA the RF driver flips): the mode RMW is
 * skipped when already open-drain and masked otherwise. Gate: check_gpio_rmw rule 6. */
static k_mutex g_i2c;
static void i2c_pins_init(void){
    rcu_gpio_on(1);                                          /* GPIOB clock */
    uint32_t s1=g_i2c_scl*4u, s2=g_i2c_sda*4u, mk=(0xFu<<s1)|(0xFu<<s2), od=(0x7u<<s1)|(0x7u<<s2);
    if((I2CB_CRL & mk) != od){ uint32_t pm = mon_irq_save(); I2CB_CRL = (I2CB_CRL & ~mk) | od; mon_irq_restore(pm); }  /* open-drain out 50MHz */
    I2CB_BSRR=(1u<<g_i2c_scl)|(1u<<g_i2c_sda); i2c_dly();    /* both released high (pulled up) */
}
static void i2c_sclh(void){ I2CB_BSRR=(1u<<g_i2c_scl); i2c_dly(); }
static void i2c_scll(void){ I2CB_BRR =(1u<<g_i2c_scl); i2c_dly(); }
static void i2c_sdah(void){ I2CB_BSRR=(1u<<g_i2c_sda); i2c_dly(); }
static void i2c_sdal(void){ I2CB_BRR =(1u<<g_i2c_sda); i2c_dly(); }
static int  i2c_sdar(void){ return (int)((I2CB_IDR>>g_i2c_sda)&1u); }
static void i2c_start(void){ /* ISR-atomic: a preempted START/STOP deforms the condition */
    uint32_t _pm; __asm__ volatile("mrs %0, primask\n\tcpsid i" : "=r"(_pm) :: "memory");
    i2c_sdah(); i2c_sclh(); i2c_sdal(); i2c_scll();
    __asm__ volatile("msr primask, %0" :: "r"(_pm) : "memory"); }
static void i2c_stop(void){ /* ISR-atomic: a preempted START/STOP deforms the condition */
    uint32_t _pm; __asm__ volatile("mrs %0, primask\n\tcpsid i" : "=r"(_pm) :: "memory");
    i2c_sdal(); i2c_sclh(); i2c_sdah();
    __asm__ volatile("msr primask, %0" :: "r"(_pm) : "memory"); }
static int  i2c_wrbyte(uint8_t b){
/* ISR-ATOMIC: bit-banged, so an ISR landing mid-byte moves an edge and corrupts it.
 * PRIMASK save/restore (never bare cpsid/cpsie) so it nests safely inside a masked caller.
 * Guarded PER BYTE, not per transaction: masking across a whole 2 KB page would starve USB.
 * Same discipline as the SCT HPI strobes, which is the proven pattern in this tree. */
    uint32_t _pm; __asm__ volatile("mrs %0, primask\n\tcpsid i" : "=r"(_pm) :: "memory");
                          /* returns ACK: 0 = device ACKed */
    for(int i=0;i<8;i++){ if(b&0x80)i2c_sdah(); else i2c_sdal(); b<<=1; i2c_sclh(); i2c_scll(); }
    i2c_sdah();                                             /* release SDA for the ACK bit */
    i2c_sclh(); int ack=i2c_sdar(); i2c_scll();    __asm__ volatile("msr primask, %0" :: "r"(_pm) : "memory");

    return ack;
}
/* the WHOLE scan is one g_i2c owner: the pin order (g_i2c_scl/sda) is bus state, and it was
 * swapped, probed and restored with the lock taken only per probe — a second I2C user between probes would have
 * bit-banged the swapped order. Results are printed AFTER the unlock (as i2crd does). A scan in the swapped order
 * clocks arbitrary START/STOP/clock edges onto the real bus and its last STOP is not a real STOP there, so it ends
 * with a 9-clock bus clear + STOP in the restored order (a slave left holding SDA low releases it). This is the
 * scan's own recovery only — the transaction path (i2c_pins_init, the FM/RDA audio route) is unchanged. */
static void i2c_bus_clear(void){
    i2c_pins_init(); i2c_sdah();
    for(int k = 0; k < 9; k++){ i2c_scll(); i2c_sclh(); }
    i2c_scll();                                           /* SCL low first: SDA falling with SCL high would be a START */
    i2c_stop();
}
static void cmd_i2cscan(int argc, char *argv[]){
    uint32_t scl = g_i2c_scl, sda = g_i2c_sda;
    if(argc>2){
        scl = parse_dec(argv[1],7); sda = parse_dec(argv[2],6);
        if(!((scl==6u && sda==7u) || (scl==7u && sda==6u))){
            puts_("i2cscan: SCL/SDA must be PB6/PB7 (either order) — the other GPIOB pins are owned (AT1846S, NAND, beep, LCD)\n");
            return;
        }
    }
    uint8_t ackmap[16] = {0};                             /* bit a: 0x08..0x77 ACKed */
    k_mutex_lock(&g_i2c);
    uint32_t keep_scl = g_i2c_scl, keep_sda = g_i2c_sda;
    g_i2c_scl = scl; g_i2c_sda = sda;
    for(uint8_t a=0x08;a<0x78;a++){
        i2c_pins_init(); i2c_start(); int ack=i2c_wrbyte((uint8_t)(a<<1)); i2c_stop();
        if(ack==0) ackmap[a>>3] |= (uint8_t)(1u<<(a&7u));
    }
    g_i2c_scl = keep_scl; g_i2c_sda = keep_sda;          /* the bus order in use is not the probe's to change */
    int swapped = (scl != keep_scl);
    if(swapped) i2c_bus_clear();
    k_mutex_unlock(&g_i2c);
    puts_("I2C scan GPIOB SCL=PB"); putdec(scl); puts_(" SDA=PB"); putdec(sda);
    puts_(" (7-bit addrs):\n");
    int found=0;
    for(uint8_t a=0x08;a<0x78;a++){
        if(!(ackmap[a>>3] & (1u<<(a&7u)))) continue;
        found++;
        puts_("  ACK @0x"); puthex(a,2);
        if(a==0x18) puts_("  *** AIC3204 CODEC — DIRECT ACCESS POSSIBLE! ***");
        else if(a==0x10||a==0x11) puts_("  (RDA5802N FM tuner)");
        else if(a==0x1D||a==0x1C) puts_("  (MMA8653 accelerometer)");
        putc_('\n');
    }
    if(!found) puts_("  no ACKs (wrong SCL/SDA order, or the bus is not powered)\n");
    else { puts_("  scan done ("); putdec(found); puts_(" device(s)).\n"); }
    if(swapped) puts_("  bus cleared (9 clocks + STOP) in the restored order\n");
}
static uint8_t i2c_rdbyte(int ack){
/* ISR-ATOMIC: bit-banged, so an ISR landing mid-byte moves an edge and corrupts it.
 * PRIMASK save/restore (never bare cpsid/cpsie) so it nests safely inside a masked caller.
 * Guarded PER BYTE, not per transaction: masking across a whole 2 KB page would starve USB.
 * Same discipline as the SCT HPI strobes, which is the proven pattern in this tree. */
    uint32_t _pm; __asm__ volatile("mrs %0, primask\n\tcpsid i" : "=r"(_pm) :: "memory");
                         /* read 1 byte; ack=1 -> master ACK (more), 0 -> NACK (last) */
    uint8_t b=0; i2c_sdah();                                /* release SDA (open-drain input) */
    for(int i=0;i<8;i++){ b=(uint8_t)(b<<1); i2c_sclh(); if(i2c_sdar())b|=1u; i2c_scll(); }
    if(ack) i2c_sdal(); else i2c_sdah();                    /* ACK=pull low, NACK=release high */
    i2c_sclh(); i2c_scll(); i2c_sdah();    __asm__ volatile("msr primask, %0" :: "r"(_pm) : "memory");

    return b;
}
/* ===== RDA5802N FM-broadcast tuner driver (GD32 I2C, dev write-addr 0x20), as stock's =====
 * Stock's rda5802n_init + rda5802n_set_frequency. The RDA analog audio is hard-wired into the summing node ->
 * HM8872 (no mux; source select = the RDA's DMUTE bit). Driving this proves the HM8872->speaker output chain
 * from a GD32-controlled source, bypassing the AIC3204/SCT. */
static const uint8_t g_rda_init[64] = {   /* stock's init image: regs 0x02..0x21, 16-bit big-endian, auto-inc */
    0x80,0x00,0x8b,0x9a,0x04,0x03,0x85,0xaf,0x00,0x00,0x5e,0xc6,0x50,0x96,0x00,0x00,
    0x40,0x00,0x00,0x8f,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0xf0,0x05,0x90,0x00,
    0xf4,0x84,0x70,0x01,0x40,0xf0,0x21,0x80,0x7a,0xd0,0x3e,0x40,0x55,0xa9,0xe8,0x48,
    0x50,0x80,0x00,0x00,0x03,0x7b,0x64,0x00,0xc0,0x79,0xb4,0xc1,0xd8,0x11,0x14,0x5c,
};
/* Sequential write to RDA5802N (dev 0x20). Returns the NUMBER OF NAKs (0 = every byte ACKed).
 * ACK-checked per byte — a NAK means the device isn't there / wrong pins (would have caught the
 * SCL/SDA swap bug). Project rule: never report success on an unchecked hardware transaction. */
static int i2c_dev20_write(const uint8_t *buf, int n){
    int nak=0;
    k_mutex_lock(&g_i2c); i2c_pins_init();                 /* one owner per transaction */
    i2c_start();
    nak += i2c_wrbyte(0x20);                               /* device-address ACK */
    for(int i=0;i<n;i++) nak += i2c_wrbyte(buf[i]);        /* each data-byte ACK */
    i2c_stop();
    k_mutex_unlock(&g_i2c);
    return nak;
}
/* THE ONE RDA5802N driver: stock D878's (not the 868 doc above it):
 *   init  reg02=0x0002 (soft reset), then the 64-byte image (regs 0x02-0x21): ONCE, not per tune
 *   tune  regs 02..05 only = 0xC009, (chan<<6)|0x1A, 0x0402, 0x85A0|vol: chan = (f10k-7600)/5, vol = the
 *         VOLUME KNOB level (the same level the beeps use)
 *   mute  reg02 = 0xC001 (play) / 0x8001 (muted): used while a radio call is received
 *   off   regs 02..05 with reg02=0x8000, reg04=0x0403: standby
 *   read  4 bytes = reg0A, reg0B: STC = 0A bit14, ST = 0A bit10, FM_TRUE (station) = 0B bit8, RSSI = 0B[15:9]
 * Range + step as stock: 87.50 .. 108.00 MHz in 50 kHz steps (10 kHz units 8750..10800, +-5). A soft reset +
 * 64-byte reload + 2 x 50 ms delays per step would make tuning slow. The console (`fmradio`, `rda`) and
 * Tools > FM Radio (ui_tick.inc.c) call these (R-U1). Each returns its NAK count (0 = ACKed). */
#define FM_F_MIN 8750u                  /* 87.50 MHz, 10 kHz units (stock 0x222e) */
#define FM_F_MAX 10800u                 /* 108.00 MHz (stock 0x2a30) */
#define FM_F_STEP 5u                    /* 50 kHz (stock's step) */
static uint16_t g_fm_f10k = 10000u;     /* last tune, 10 kHz units */
static uint8_t  g_fm_vol  = 0u;         /* RDA volume last written (= knob level) */
static uint8_t  g_fm_hw[8] = { 0x80,0x00, 0x8b,0x9a, 0x04,0x03, 0x85,0xaf };   /* regs 02..05 shadow (stock keeps one too) */
static uint8_t  g_fm_dmute = 0u;        /* a call MUTE is in force (rda_mute); rda_set must not undo it */
static int rda_init(void){
    g_fm_dmute = 0u;
    int nak = 0;
    { uint8_t rst[2] = { 0x00, 0x02 }; nak += i2c_dev20_write(rst, 2); }
    rf_msdelay(50);
    nak += i2c_dev20_write(g_rda_init, 64);
    for(int k = 0; k < 8; k++) g_fm_hw[k] = g_rda_init[k];
    return nak;
}
static int rda_set(uint32_t f10k, uint32_t vol){
    if(vol > 15u) vol = 15u;
    if(f10k < FM_F_MIN) f10k = FM_F_MIN;
    if(f10k > FM_F_MAX) f10k = FM_F_MAX;
    uint32_t chan = (f10k - 7600u) / 5u;
    uint16_t r03 = (uint16_t)(((chan & 0x3FFu) << 6) | 0x1Au);   /* CHAN | TUNE | BAND=10 | SPACE=10 (50 kHz) */
    /* reg02 b6 = DMUTE (1 = audio on): a volume change mid-call wrote 0xC0 and UN-MUTED the tuner over the call */
    g_fm_hw[0] = g_fm_dmute ? 0x80 : 0xC0; g_fm_hw[1] = 0x09; g_fm_hw[2] = (uint8_t)(r03 >> 8); g_fm_hw[3] = (uint8_t)r03;
    g_fm_hw[5] = 0x02; g_fm_hw[7] = (uint8_t)((g_fm_hw[7] & 0xF0u) | vol);
    int nak = i2c_dev20_write(g_fm_hw, 8);
    g_fm_f10k = (uint16_t)f10k; g_fm_vol = (uint8_t)vol;
    return nak;
}
static int rda_mute(int mute){
    g_fm_dmute = (uint8_t)(mute ? 1u : 0u);
    uint8_t b[2] = { (uint8_t)(mute ? 0x80 : 0xC0), 0x01 };
    g_fm_hw[0] = b[0];                       /* the shadow follows the register */
    return i2c_dev20_write(b, 2);
}
static uint16_t g_ana_rda_nak = 0u;   /* E2-5 analog RX entries whose tuner-off write the RDA NAKed (`audio ste`) */
static int rda_off(void){
    g_fm_dmute = 0u;
    g_fm_hw[0] = 0x80; g_fm_hw[1] = 0x00; g_fm_hw[5] = 0x03;
    return i2c_dev20_write(g_fm_hw, 8);
}
/* reg0A..0B, 4 bytes. Returns 1 if every byte transferred (address ACKed). */
static int rda_status(uint8_t st[4]){
    k_mutex_lock(&g_i2c);                    /* one owner per transaction */
    i2c_pins_init();
    i2c_start();
    int nak = i2c_wrbyte(0x21);
    for(int k = 0; k < 4; k++) st[k] = i2c_rdbyte(k < 3);
    i2c_stop();
    k_mutex_unlock(&g_i2c);
    return nak == 0;
}
#define RDA_STC(st)     (((st)[0] >> 6) & 1u)
#define RDA_STEREO(st)  (((st)[0] >> 2) & 1u)
#define RDA_STATION(st) ((st)[2] & 1u)
#define RDA_RSSI(st)    ((st)[2] >> 1)
/* `fmradio <freq 10 kHz units> [vol0-15]` — e.g. `fmradio 10000` = 100.00 MHz. Inits + tunes the RDA5802N (the same
 * rda_init/rda_set Tools > FM Radio uses) and prints the tuner's own status. UNPLUG USB to listen. */
static void cmd_fmradio(int argc, char *argv[]){
    uint32_t f = argc>1 ? parse_dec(argv[1], MP_DEC_BAD) : 10000;
    uint32_t vol = argc>2 ? parse_dec(argv[2], MP_DEC_BAD) : 15;
    if(f == MP_DEC_BAD || vol == MP_DEC_BAD || vol > 15u || f < FM_F_MIN || f > FM_F_MAX){   /* not clamped */   /* `fmradio 101.5` tuned 100.00 MHz */
        puts_("usage: fmradio <freq, 10 kHz units, decimal: 10150 = 101.50 MHz> [vol 0-15]\n"); return; }
    int nak = rda_init(); nak += rda_set(f, vol);
    if(nak){
        puts_("*** RDA5802N NOT RESPONDING on I2C: "); putdec(nak);
        puts_(" NAK(s) (SCL=PB"); putdec(g_i2c_scl); puts_(" SDA=PB"); putdec(g_i2c_sda); puts_("). NOT tuned.\n");
        return;
    }
    rf_msdelay(100);
    uint8_t st[4]; int ok = rda_status(st);
    puts_("FM RADIO: RDA5802N "); putdec(g_fm_f10k/100u); putc_('.'); putdec((g_fm_f10k%100u)/10u); putdec(g_fm_f10k%10u);
    puts_(" MHz vol="); putdec(g_fm_vol);
    if(ok){ puts_(" rssi="); putdec(RDA_RSSI(st)); puts_(RDA_STATION(st) ? " STATION" : " -"); puts_(RDA_STEREO(st) ? " STEREO" : "");
            puts_(RDA_STC(st) ? " (tuned)" : " (tuning)"); }
    else puts_(" (status read NAK)");
    puts_("\n  speaker gate is NOT opened from here — Tools > FM Radio owns it. `rda off` to stop.\n");
}
/* `i2cw <addr7> <b0> [b1 ...]` — raw I2C write, ACK-checked (SCL=PB7 SDA=PB6, same bus as RDA/accel).
 * Lets us poke any device reg live without a reflash (e.g. `i2cw 10 00 00` = RDA reg02=0 = off). */
static void cmd_i2cw(int argc, char *argv[]){
    if(argc<3){ puts_("usage: i2cw <addr7> <byte0> [byte1 ...]   (SCL=PB7 SDA=PB6)\n"); return; }
    int o=1; uint32_t addr=parse_num(argv[1],&o);
    uint8_t wb[32]; int nb=0;
    /* every token parsed and in range, or nothing sent: a bad address went to I2C 0 (general call) on the
     * shared bus, and a bad byte wrote 0 (`i2cw 10 02 zz` = RDA reg02 = radio off) */
    if(!o || addr > 0x7Fu){ puts_("i2cw: bad addr7 (hex 0..7F) — nothing sent\n"); return; }
    if(argc > 2+32){ puts_("i2cw: REFUSED — at most 32 bytes — nothing sent\n"); return; }   /* they were dropped */
    for(int i=2;i<argc && i<2+32;i++){ int oo=1; uint32_t b=parse_num(argv[i],&oo);
        if(!oo || b > 0xFFu){ puts_("i2cw: bad byte (hex 0..FF) — nothing sent\n"); return; }
        wb[nb++]=(uint8_t)b; }
    k_mutex_lock(&g_i2c);                    /* one owner per transaction (parsed first: none under the lock) */
    i2c_pins_init(); i2c_start(); int nak=i2c_wrbyte((uint8_t)(addr<<1));
    for(int i=0;i<nb;i++) nak+=i2c_wrbyte(wb[i]);
    i2c_stop();
    k_mutex_unlock(&g_i2c);
    puts_("i2cw 0x"); puthex(addr,2); puts_(nak?"  *** NAK count=":"  all ACKed, n="); putdec(nak); putc_('\n');
}
/* i2crd <addr7> <reg> [count] — read `count` regs from an I2C device (default 8). For ID'ing 0x60. */
static void cmd_i2crd(int argc, char *argv[]){
    if(argc<3){ puts_("usage: i2crd <addr7> <startreg> [count]  (SCL=PB7 SDA=PB6)\n"); return; }
    /* as `i2cw` (U9-6): each token parsed and in range, or nothing on the bus — `i2crd zz 06` was a
     * general-call 0x06 (a RESET of every device on the RDA/accel bus), `i2crd 90 00` read 0x10, a bad count read 8 */
    int oa=1, orr=1; uint32_t addr=parse_num(argv[1],&oa), reg=parse_num(argv[2],&orr);
    uint32_t cnt=argc>3?parse_dec(argv[3],MP_DEC_BAD):8;
    if(!oa || addr > 0x7Fu || !orr || reg > 0xFFu || cnt == MP_DEC_BAD || cnt < 1u || cnt > 32u){
        puts_("i2crd: REFUSED — addr7 hex 0..7F, reg hex 0..FF, count decimal 1..32 — nothing on the bus\n"); return; }
    uint8_t rb[32];
    k_mutex_lock(&g_i2c);                    /* one owner per transaction; printed after the unlock */
    i2c_pins_init();
    i2c_start(); int a1=i2c_wrbyte((uint8_t)(addr<<1)); int a2=i2c_wrbyte((uint8_t)reg);
    if(a1||a2){ i2c_stop(); k_mutex_unlock(&g_i2c); puts_("  no ACK on write phase (addr/reg wrong or device gone)\n"); return; }
    i2c_start(); int a3=i2c_wrbyte((uint8_t)((addr<<1)|1u));   /* repeated start, read mode */
    if(a3){ i2c_stop(); k_mutex_unlock(&g_i2c); puts_("  no ACK on read-addr\n"); return; }
    for(uint32_t i=0;i<cnt;i++) rb[i]=i2c_rdbyte(i<cnt-1);
    i2c_stop(); k_mutex_unlock(&g_i2c);
    puts_("  0x"); puthex(addr,2); puts_(" reg 0x"); puthex(reg,2); puts_(" x"); putdec(cnt); puts_(":");
    for(uint32_t i=0;i<cnt;i++){ putc_(' '); puthex(rb[i],2); }
    putc_('\n');
}

/* ---- audio (analog FM RX path) -----------------------------------------------------------
 * One clean command: `audio rx` (fused init + built-in verify + reactive loop). Supporting: verify,
 * show, crd, off, vol. Grounded in the g_sct_init / g_stock_rxaudio captures of stock. */
/* ===== BOOT-SAFE FULL-ORDER audio init — replicates stock's boot SEQUENCE =====
 * Stock order: sct reset (early) -> [held] -> release -> at1846s_full_init -> rda5802n_init ->
 * (mute) -> ...much later... blob download + SCT config. This runs the same order at BOOT time,
 * before the console, using ONLY boot-safe functions (no puts_ that faults — guarded by
 * g_console_ready — and no usb_cdc). Records outcome + hwsnap for `audio bootstate`. */
static void audio_boot_seq(void){
    /* Silence the speaker across init. This sequence brings the analog path up MID-INIT and then reconfigures the codec
     * underneath it: the DEMOD-UNMUTE below deliberately clears the AT1846S mute so RX is audible after boot, then
     * sct_replay_init reprograms the codec, toggling HPL (P1/R0x10) six times to +20 dB and four times to muted.
     * Squelch-less analog through a codec being reprogrammed is static plus clicks, and on a standalone boot the amp is
     * ON, because usb_audio_route treats "no USB" as the listen state.
     * The amp pins are the one gate upstream of all of it — the codec relay cannot help here, because it runs THROUGH
     * the SCT and the SCT is not up until sct_boot_stream() below.
     * SAVE AND RESTORE, deliberately: the exit state is byte-for-byte what it was on entry, so this can only remove noise
     * during the window and cannot change whether audio works afterwards. A blanket "mute at the end" would silence
     * analog RX on a standalone boot, where nothing else re-enables the amp. */
    /* Note: via the named HAL, not raw pokes. mon.h owns these pins and its helpers emit the iocap records; a raw
     * GPIOE_BRR write would be invisible to every capture and diff. Read state through mon.h's register macros
     * too, rather than hardcoding 0x4001180C. */
    audio_quiet_begin();                                /* idempotent: main() already opened the window */

    ui_boot_step("RAILS + HPI");
    /* RAILS ONLY: rf_poweron() pulses the SCT reset itself and sct_reset_stock() below pulses it again: two resets
     * in one step. Stock: one (assert, then release). */
    dac0_apc(0); rf_rails_on(); hpi_ensure();           /* rails (PA-safe: DAC0=0) */
    ui_boot_done(1);
    ui_boot_step("SCT RESET");
    sct_reset_stock();
    ui_boot_done(1);                                  /* [stock sct_hpi_pins_init + its release] SCT reset+release, now awaits the blob */
    ui_boot_step("AT1846S INIT");
    rf_init_preamble(); g_rf_ready=0;
    /* THE boot chip-ID check (main() used to make it in a duplicate bring-up). A dead RFIC is the most
     * consequential fault the radio can have, so it is a traceable code, not only a colour on the boot screen. */
    { uint16_t id = 0; int t;
      for (t = 0; t < 200; t++) { id = at1846_read(0x00); if (id == 0x1846) break; rf_msdelay(5); }
      g_rf_final = id; g_rf_tries = (uint16_t)(t + 1);
      if (id != 0x1846) fault_note(E_RF_ID, (uint8_t)(id >> 8), (uint8_t)id, 0); }
    ui_boot_done(g_rf_final == 0x1846);      /* the chip ID IS the pass/fail, not "we ran it" */                             /* [stock's reset preamble] ONLY the preamble: the full init runs after the SCT, as stock's does */
    /* [stock rda5802n_init] bring up the FM tuner (its analog is hard-wired into the SHARED codec) */
    { uint8_t rst[2]={0x00,0x02}; (void)i2c_dev20_write(rst,2); } rf_msdelay(50);
    (void)i2c_dev20_write(g_rda_init,64); rf_msdelay(20);
    ui_boot_done(1);
    ui_boot_step("SCT BLOB");
    int br=sct_boot_stream(0);
    ui_boot_done(br == 0x01 || br == 0x0a);          /* 17 01 loaded / 17 0a running — both are up */                           /* [stock channel-entry sct_reboot] blob download LATE — SCT boots with all peripherals up */
    ui_boot_step("SCT CONFIG");
    sct_replay_init();
    ui_boot_done(g_sct_last_err == 0);                                  /* SCT config commands (byte-identical stock init) */
    /* Stock's order: the AT1846S FULL INIT runs AFTER the SCT. Stock's main init runs the reset preamble, brings the SCT
     * up, inits the codec, and only then runs the full init — whose 0x27 triple is the ONE VCO cal stock ever performs —
     * having written NO frequency, so the cal lands on the chip's reset default 409.75 MHz (AT1846S programming guide),
     * in the UHF band it operates in. With the retune doing no cal (stock's no-cal frequency set), other placements fail:
     *   · with NO cal after the SCT, the SCT goes silent at its first post-boot VOCODER_SEL=0x10 switch (the
     *     `00 10 10` never echoes) — E-0202 every ~0.9 s, 3/3 boots;
     *   · with one cal after the SCT but at 145.5 MHz, the SCT lives (6/6 boots) but a radio at 440 MHz runs on a
     *     VHF-calibrated VCO: idle RSSI 0x58-0x65 (normal ~0x25), a permanent false carrier, the RX service pinned in
     *     carrier-hold, the console starved. One forced cal at 440 drops it to 0x25 against an untouched control at
     *     0x58.
     * This is stock's placement AND stock's frequency. Why the SCT needs the chip calibrated after its bring-up is not
     * known. */
    ui_boot_step("AT1846S CAL");
    rf_init_main(); g_rf_ready=0; g_vco_cal_n++;
    ui_boot_done(at1846_read(0x00) == 0x1846);     /* [stock's main init] full init incl. its 0x27 cal */
    at1846_write(0x30, (uint16_t)(at1846_read(0x30) & ~0x0080u));  /* DEMOD-UNMUTE: clear reg0x30 bit7 (the init's last write 0x70A6 leaves it muted); preserves tune. Makes received audio audible on boot. */
    gpio_cfg(2,4,CFG_OUT_PP); pin_pc4_rx_frontend(1); /* PC4 RX front-end ON (amp left to usb_audio_route on unplug) */
    ui_boot_step("AUDIO PATH");
    /* SOURCE FIRST, THEN THE AMP. This block used to enable the amp and only then call
     * codec_hp_route_dac(), which is precisely what the helper's own comment warns against: the SCT
     * parks the codec on P1/R0x0C = 0x04 (IN1L, the MIC bypass), so un-gating the speaker before the
     * route write meant the amp came up on the microphone and then jumped to the DAC — a burst of
     * sidetone and a click, at the END of the boot window, which the amp-silencing above cannot
     * cover because it has already been restored by then. The route write goes over the SCT relay
     * and does not care about the amp pins, so nothing required the old order.
     * (The same inversion existed in digital_rx_output_stage(); both are now source-first, and
     * check_audio_route_order.py fails the build if a third site reintroduces it.) */
    int routed = codec_hp_route_dac();
    audio_quiet_end();                                  /* restore the pre-window amp state, exactly */
    pin_pa7_audio(1);                                   /* PA7 HIGH = audio-active output enable (the year-long missing gate) */
    ui_boot_done(1);
    /* the boot log carries the audio window, because bench counters cannot see this and an ear
     * cannot tell "silenced correctly, something else pops" from "never silenced". Reads:
     * amp<pe3><pe4><pa7> = the state the window SAVED and restored; RT+/RT! = route ACKed or not. */
    { char ab[12]; int q=0;
      ab[q++]='a'; ab[q++]='m'; ab[q++]='p';
      ab[q++]=(char)('0'+g_quiet_pe3); ab[q++]=(char)('0'+g_quiet_pe4); ab[q++]=(char)('0'+g_quiet_pa7);
      ab[q++]=' '; ab[q++]='R'; ab[q++]='T'; ab[q++]=routed?'+':'!'; ab[q]=0;
      ui_boot_note("AUDIO", ab, routed?UI_HI:UI_RED); }
    /* the audio window, READABLE OVER SERIAL. The ui_boot_note above is the right channel for
     * the ear test (the LCD is visible with USB unplugged, which that test requires) but it is
     * unreadable by any tool. Same facts, both channels. */
    g_bootlog[5] = 0x10u | (routed?0x08u:0u) | (g_quiet_pa7?0x04u:0u)
                 | (g_quiet_pe4?0x02u:0u) | (g_quiet_pe3?0x01u:0u);
    g_bootlog[0]=(uint32_t)g_sct_boot_status; g_bootlog[1]=g_sct_last_pkts;
    g_bootlog[2]=g_sct_last_noreply; g_bootlog[3]=g_sct_last_err;
    g_rf_ready=0; g_bootlog[4]=(uint32_t)at1846_read(0x00);
    hwsnap_take(g_bootsnap); g_bootsnap_valid=1; (void)br;
    { char bs[12]; char *q = bs; *q++='1'; *q++='7'; *q++=' ';
      const char *hx="0123456789ABCDEF";
      *q++=hx[((unsigned)br>>4)&0xF]; *q++=hx[(unsigned)br&0xF]; *q=0;
      ui_boot_note("SCT BOOT", bs, UI_HI); }
    /* ui_boot_end() is NOT called here: main.c owns the end of the log, because USB CDC / channels /
     * radio_cfg still have steps to report after this — and because audio_boot_seq is conditional on
     * g_boot_audio, so closing the log from inside it left the console open forever when off. */
}
/* ===== FACTORY CALIBRATION reader/parser: READ-ONLY =====
 * Reads the per-unit cal blob from SPI-NAND 0x02F60000 (~0x76c B) and parses the TX-power tables.
 * No apply (zero TX risk): this validates the decoded offsets against a real unit before anything drives
 * DAC0/varactor from cal. `cal [dump|tx]`. NAND offset = RAM(0x20008d0c)-relative. */
/* NO RAM COPY OF THE CAL HERE. This was `static uint8_t g_cal[0x780]` — 1,920 B of .bss
 * holding a SECOND image of the factory cal (the one the radio uses is rf.inc.c's g_calimg) for a console
 * print. The command now reads what it prints straight from NAND in small chunks, as `cal banks` always did.
 * The ECC false-positive note is OR-ed across the chunk reads (fl_nand_read clears the flag per span). */
static void cmd_cal(int argc, char *argv[]){
    const char *s = argc>1 ? argv[1] : "tx";
    if(streq(s,"banks")){
        /* Dual-bank validation (as stock's dual-bank slot picker). Dumps BOTH banks' commit markers so the active cal
         * bank on THIS radio is visible. READ-ONLY. See rf.inc.c:cal_active_base. */
        uint8_t av[4],ax[4],bv[4],bx[4],a0[8],b0[8];
        fl_nand_read(0x02F60000u+0x1fffcu, av,4); fl_nand_read(0x02F60000u+0x1fff8u, ax,4);
        fl_nand_read(0x02F80000u+0x1fffcu, bv,4); fl_nand_read(0x02F80000u+0x1fff8u, bx,4);
        fl_nand_read(0x02F60000u, a0,8);          fl_nand_read(0x02F80000u, b0,8);
        int av_ok=(av[0]==0x55&&av[1]==0x55&&av[2]==0xAA&&av[3]==0xAA), ax_ok=(ax[0]==0xAA&&ax[1]==0xAA&&ax[2]==0x55&&ax[3]==0x55);
        int bv_ok=(bv[0]==0x55&&bv[1]==0x55&&bv[2]==0xAA&&bv[3]==0xAA), bx_ok=(bx[0]==0xAA&&bx[1]==0xAA&&bx[2]==0x55&&bx[3]==0x55);
        puts_("cal banks (valid=55 55 AA AA @+0x1fffc, superseded=AA AA 55 55 @+0x1fff8):\n");
        puts_("  A @0x02F60000 V["); for(int i=0;i<4;i++){puthex(av[i],2);putc_(' ');}
        puts_("] S["); for(int i=0;i<4;i++){puthex(ax[i],2);putc_(' ');} puts_("] -> ");
        puts_(av_ok?(ax_ok?"valid+SUPERSEDED":"valid+ACTIVE"):"not-valid"); puts_(" first8[");
        for(int i=0;i<8;i++){puthex(a0[i],2);putc_(' ');} puts_("]\n");
        puts_("  B @0x02F80000 V["); for(int i=0;i<4;i++){puthex(bv[i],2);putc_(' ');}
        puts_("] S["); for(int i=0;i<4;i++){puthex(bx[i],2);putc_(' ');} puts_("] -> ");
        puts_(bv_ok?(bx_ok?"valid+SUPERSEDED":"valid+ACTIVE"):"not-valid"); puts_(" first8[");
        for(int i=0;i<8;i++){puthex(b0[i],2);putc_(' ');} puts_("]\n");
        puts_("  cal_load picks: 0x"); puthex(cal_active_base(),8);
        puts_(cal_active_base()==0x02F60000u?" (bank A)\n":" (bank B)\n");
        puts_("  BBT: "); putdec(g_fl_bbt_count); puts_(" bad-block remap(s)");
        if(g_fl_bbt_count){ puts_(" ["); for(uint32_t i=0;i<g_fl_bbt_count && i<8;i++){ puts_("0x"); puthex(g_fl_bbt_bad[i],3); puts_("->0x"); puthex(g_fl_bbt_sub[i],3); putc_(' '); } puts_("]"); }
        puts_(g_fl_bbt_count?"\n":" (none — reads pass through)\n");
        return;
    }
    if(streq(s,"dump")){
        uint32_t base = cal_active_base();                 /* ACTIVE bank (dual-bank), not hardcoded A */
        uint8_t ua[4], va[4], ut[8], vt[8], row[16]; int ecc = 0;
        /* TX power cal: validated NAND offsets:
         * struct A = UHF (base-APC @ NAND 0x002), struct B = VHF (base-APC @ NAND 0x022); per-level freq
         * tables UHF L0-3 @ 0x200/251/2a2/2f3 (81 B), VHF L0-3 @ 0x400/427/44e/475 (39 B). `rf cal` is the
         * live consumer. */
        fl_nand_read(base+0x002u, ua, 4); ecc |= g_nand_ecc_uncorrectable;
        fl_nand_read(base+0x022u, va, 4); ecc |= g_nand_ecc_uncorrectable;
        fl_nand_read(base+0x200u, ut, 8); ecc |= g_nand_ecc_uncorrectable;
        fl_nand_read(base+0x400u, vt, 8); ecc |= g_nand_ecc_uncorrectable;
        puts_("cal: read 0x76c B from NAND 0x"); puthex(base,8);
        puts_(base==0x02F60000u?" (bank A)":" (bank B)");
        putc_('\n');
        {
            for(uint32_t i=0;i<0x76c;i+=16){
                uint32_t n = (0x76c-i < 16u) ? 0x76c-i : 16u;
                fl_nand_read(base+i, row, n); ecc |= g_nand_ecc_uncorrectable;
                puthex(i,4); putc_(':');
                for(uint32_t j=0;j<n;j++){ putc_(' '); puthex(row[j],2); } putc_('\n'); }
        }
        /* this used to read "*** ECC UNCORRECTABLE — cal suspect ***". It is a KNOWN
         * FALSE POSITIVE: this Kioxia/Toshiba NAND flags valid cal pages 0x20 (see the fix at
         * rf.inc.c's trim loader, bench ). The code IGNORES the flag and validates the cal DATA. */
        if(ecc) puts_("  (NAND ECC flag set — known false positive on this part; see `rf cal` for the real verdict)\n");
        puts_("TX power cal (raw NAND bytes; `rf cal` shows the computed per-freq values TX uses):\n");
        puts_("  UHF base-APC L0..3 (hex): "); for(int i=0;i<4;i++){ puthex(ua[i],2); putc_(' '); }   /* R-M5 the base, named */
        puts_("\n  VHF base-APC L0..3 (hex): "); for(int i=0;i<4;i++){ puthex(va[i],2); putc_(' '); }
        puts_("\n  UHF L0 tbl[0..7] (hex)  : "); for(int i=0;i<8;i++){ puthex(ut[i],2); putc_(' '); }
        puts_("\n  VHF L0 tbl[0..7]  : "); for(int i=0;i<8;i++){ puthex(vt[i],2); putc_(' '); }
        puts_("\n  (all-0xFF => erased/unreadable; sane APC bytes are small values. Layout: calfmt.h)\n");
    } else puts_("usage: cal dump | banks   (reads active NAND cal bank, READ-ONLY; layout: calfmt.h)\n");
}

/* ===== MICBIAS test (the RX mic-sidetone lever): AIC3204 P1/R51 (0x33) =====================
 * Stock gates the mic in software: it unmutes the mic only at TX start; RX leaves it muted. MICBIAS (P1/R51)
 * is the mute lever that does not affect the demod (so the demod cannot self-check it) and is SCT-private (host
 * writes get re-applied by the SCT config engine). The electret is codec-biased (no MCU mic-bias pin), so an SCT
 * config that leaves MICBIAS ON in RX would keep the mic live; stock disables it. `mic bias off` writes
 * P1/R51=0 and HOLDS it (re-applied in the idle loop) so an SCT re-apply cannot win, for a clean bench A/B. */
static uint8_t  g_micbias_hold = 0;
static uint16_t g_micbias_tick = 0;
static void micbias_set(uint8_t val){
    uint8_t a[2]={0x2e,0x30}; sct_send(0x03,a,2); rf_msdelay(2);   /* SET_I2C_ADDR=0x30 so the relay hits the codec */
    codec_wr_p(0x01, 0x33, val);                                   /* P1/R51 MICBIAS config = val (0 = off) */
}
static void micbias_poll(void){ if(g_micbias_hold) micbias_set(0x00); }   /* re-apply OFF against the SCT */
/* THE MICROPHONE NOISE GATE — the codec's own AGC noise gate (AIC3204 P0/R87, off at reset; SLAA557 pp. 19-20 and
 * 5.2.82 / .86 / .87), ON for a digital transmit path. The transmit AGC (P0/R86 = A0, max 16 dB — stock's Mic Gain
 * level) sits at its MAXIMUM gain whenever nobody speaks, which is when the per-hop click (and the room) is most
 * exposed; with the gate, an input under the threshold takes the microphone amplifier to 0 dB, and a signal must stay
 * above it for the debounce time to open it again. Measured on real hops, nobody speaking: the click on a hopping burst
 * +0.6 / +1.2 dB -> -21.0 / -18.8 dB (and -21.0 / -20.1), the idle floor -29 -> -35 dB. Nothing changes while speech
 * holds the gate open.
 * The value: 56 = threshold -50 dB with 2 dB hysteresis; R91 = R92 = 08 (noise / signal debounce code 8). The Mic Gain
 * stage of every arm (hw_mic_gain_stage_locked, engine.inc.c) writes it after the AGC registers — the baseband reloads
 * the codec at a full entry, so a one-off write does not last. DIGITAL ONLY: analog FM keeps stock's microphone path,
 * and a codec that carried the gate into an analog entry has it written back to the reset values.
 * Note: a deviation from stock and an audio change (R-R2), on by default; what it does to quiet speech and word starts
 * is not measured. A stored setting: Audio > Mic Gate (SET_MIC_GATE, default On). g_micgate_on is the SETTING;
 * `mic gate <hex>` is the bench's override of the register value (RAM, never saved — settings_read_one reads the
 * setting), `mic gate auto` hands back to the setting. */
#define MICGATE_REG   0x56u                      /* P0/R87 when the setting is On: gate at -50 dB, 2 dB hysteresis */
#define MICGATE_NOOVR 0xFFu                      /* g_micgate_ovr: no bench override (a register value is even and <= 0x7e) */
static uint8_t g_micgate_on  = 1u;               /* Audio > Mic Gate (SET_MIC_GATE, prefs; default On) */
static uint8_t g_micgate_ovr = MICGATE_NOOVR;    /* bench `mic gate <hex>`: codec P0/R87 over the setting (0 = off), RAM; MICGATE_NOOVR = none */
static uint8_t g_micgate_live;                   /* what the codec was last given here (0 = nothing / the reset values) */
static inline __attribute__((always_inline)) uint8_t micgate_reg(void){   /* the register value in force: the bench's, else the setting's */
    return (g_micgate_ovr != MICGATE_NOOVR) ? g_micgate_ovr : (g_micgate_on ? MICGATE_REG : 0u);
}
static inline __attribute__((always_inline)) void micgate_stage_locked(void){   /* inlined: no new real-time section to pin */
    static const uint8_t R[3] = { 0x57, 0x5B, 0x5C };
    const uint8_t want = (g_mode == MODE_DMR) ? micgate_reg() : 0u;
    if(!want && !g_micgate_live) return;         /* nothing to give and nothing to take back */
    for(int i = 0; i < 3; i++) (void)codec_wr_p(0x00, R[i], want ? (i ? 0x08u : want) : 0x00u);
    g_micgate_live = want;
}
static void cmd_mic(int argc, char *argv[]){
    const char *s = argc>1 ? argv[1] : "?";
    if (streq(s,"bias") && argc>2 && streq(argv[2],"off")){
        g_micbias_hold=1; g_micbias_tick=0;
        for(int i=0;i<12;i++) micbias_set(0x00);                   /* burst to beat any immediate SCT re-apply */
        puts_("MICBIAS (P1/R51) forced OFF + HELD (re-applied in idle vs the SCT). Blow into the mic:\n"
              "  sidetone GONE  => MICBIAS was the bias source (our fw leaves it on in RX; stock disables it) -> fix via SCT RX config.\n"
              "  sidetone STAYS => not MICBIAS; next = the SCT mic-monitor field. `mic bias on` releases the hold.\n");
    } else if (streq(s,"bias") && argc>2 && streq(argv[2],"on")){
        g_micbias_hold=0;
        puts_("MICBIAS hold released (SCT re-applies its own value; reboot fully restores).\n");
    } else if (streq(s,"bias") && argc>2){                         /* mic bias <hex> = force an explicit P1/R51 value + hold */
        int o=1; uint32_t v=parse_num(argv[2],&o);
        if(o && v > 0xFFu) o = 0;   /* truncated to u8 */
        if(o){ g_micbias_hold=1; g_micbias_tick=0; for(int i=0;i<12;i++) micbias_set((uint8_t)v);
               puts_("MICBIAS (P1/R51) forced = 0x"); puthex((uint8_t)v,2); puts_(" + held.\n"); }
        else puts_("usage: mic bias off | on | <hex>\n");
    } else if (streq(s,"gate")){                                   /* `mic gate [on|off | hex|auto]` — on/off = the SETTING (Audio > Mic Gate); hex = the bench's override of the gate's register (RAM), auto drops it */
        if(argc>2 && (streq(argv[2],"on") || streq(argv[2],"off"))){   /* the SETTING: the same setter as the menu row (Audio > Mic Gate, R-U1), saved like any menu change */
            puts_(menu_set(SET_MIC_GATE, streq(argv[2],"on") ? 1u : 0u) ? "mic gate setting set (read by the next digital arm's mic stage)\n" : "mic gate: REFUSED\n"); return; }
        if(argc>2){ int o=1; uint32_t v = streq(argv[2],"auto") ? MICGATE_NOOVR : parse_num(argv[2],&o);
            if(!o || (v != MICGATE_NOOVR && (v > 0x7Eu || (v & 1u)))){ puts_("mic gate: on | off (the setting) | auto (drop the bench override) | P0/R87 in hex, even, 0..7e (bench override: 0 = off; 56 = -50 dB, 2 dB hysteresis)\n"); return; }
            k_mutex_lock(&g_bus);
            g_micgate_ovr = (uint8_t)v; micgate_stage_locked();    /* now, when digital: the new value, or the reset values back */
            k_mutex_unlock(&g_bus); }
        puts_("mic gate (codec P0/R87) = 0x"); puthex(micgate_reg(),2);
        puts_(g_micgate_ovr != MICGATE_NOOVR ? " — BENCH OVERRIDE (`mic gate auto` returns to the setting: " : " — the setting (Audio > Mic Gate: ");
        puts_(g_micgate_on ? "On)" : "Off)");
        puts_(g_micgate_live ? "  (on the codec now)\n" : "  (not on the codec now)\n");
    } else {
        puts_("MICBIAS hold = "); puts_(g_micbias_hold?"ON (forcing P1/R51=0)\n":"off (SCT-controlled)\n");
        puts_("usage: mic bias off | on | <hex>   (RX mic-sidetone test; run `audio rx` first, then blow into the mic)\n");
    }
}
/* ANALOG CHANNEL ENTRY — extracted VERBATIM from the `audio rx` command body so
 * radio_mode_entry(MODE_ANALOG) can drive it. Same rule as dpmr_rx_entry(): ALL init lives in a
 * callable entry function, never in a PTT-triggered path. The command-only `audio rx cut` block
 * (which de-enumerates USB and never returns) deliberately stays in the command.
 *
 * Note: NOTE THE USB/SPEAKER INTERLOCK documented below: PA11/PA12 (USB D-/D+) are the SAME physical
 * contacts as SPK/MIC, so while USB is enumerated the amp CANNOT drive the speaker. Any listening
 * test MUST be done with USB UNPLUGGED — that is the whole reason the PTT profile exists. */
static void hw_mic_gain_stage_locked(void);   /* fwd: engine.inc.c (included later) — the ONE Mic Gain stage */
static uint32_t g_fm_warm_n = 0, g_fm_cold_n = 0;   /* analog entries: the warm switch / the cold reload (audio ste) */
static uint32_t g_fm_entry_ms = 0;  /* the last analog entry's duration (SysTick ms), either path — R-R7's watch */
static uint32_t g_boot_fm_warm = 0, g_boot_fm_fallback = 0;   /* FM power-ups: warm switch after the boot arm / cold fallback (mode_dmr.inc.c boot_arm_fm_done) */
static uint32_t g_fmret_fast = 0, g_fmret_full = 0, g_fmret_ms = 0;   /* FM->DMR arms (mode_dmr.inc.c): tail / full front, last ms */
static int  fm_warm_ok(void);       /* mode_fm.inc.c (later): the SCT holds the D878 boot config in this lifetime */
static void fm_warm_switch(void);   /* mode_fm.inc.c (later): stock's DMR->FM converge on the running SCT */
static void analog_rx_entry(void){
    /* WARM OR COLD, decided before anything changes. Stock never resets the SCT on a channel-type change: on a
     * SCT that holds the boot config it converges the analog fields and runs the receive entry, ~110 ms. The reset +
     * blob + full AT1846S init + 868 replay below is the COLD path only (the SCT has no D878 boot config in this
     * lifetime: boot into FM, a reset), and says so (R-R7). */
    const int warm = fm_warm_ok();
    const uint32_t t_entry0 = g_boot_ms;
    /* RAILS ONLY: rf_poweron() pulsed the SCT reset itself and BOTH branches below reset it again
     * (sct_reset_stock / sct_boot) — two resets per analog entry. Stock: one. The AT1846S is re-initialised below
     * (rf_init), so the VCO-cal cache rf_poweron used to void is voided here — cold only: the warm path keeps the chip. */
    if(!warm) g_vco_cal_khz = 0u;
    /* THE MODE IS ANALOG BEFORE THE TUNE. rf_tune latches 0x30 with the bandwidth of g_mode (DMR/dPMR 0x4xxx =
     * 12.5 kHz, analog 0x7xxx = 25 kHz, bits 13:12, AT1846S prog guide p9-10). Set after the tune, an entry from
     * DMR (the boot mode: the PTT-profile path and `audio rx`) would latch FM receive NARROW (0x30=0x4026 against
     * stock's analog 0x7026). Setting it first also stands the DMR service off for the whole entry. */
    mon_set_mode(MODE_ANALOG);
    g_ana_ev_seen = g_cd_ev_n;                         /* the FM event service answers events from THIS entry on (mode_fm.inc.c) */
    dac0_apc(0);                                       /* PA-safe: DAC0 = 0 */
    if(warm){
        /* the rails, HPI pins and the SCT are live (a DMR arm ran on this chip): rf_rails_on would re-mode PD6 (the SCT
         * reset line) and PC12 (its handshake) as outputs, which only sct_reset_stock releases — not on this path. */
        puts_("  [warm] stock DMR->FM converge on the running SCT (no reset, no blob, no replay)\n");
        fm_warm_switch(); g_fm_warm_n++;
    } else {
    g_fm_cold_n++;
    puts_("  [cold] the SCT holds no D878 boot config in this lifetime -> reset + reload\n");
    rf_rails_on(); hpi_ensure();                       /* rail/peripheral power */
    int br;
    if(g_rx_order){                                    /* STOCK ORDER: release SCT, bring AT1846S/analog path UP, THEN stream blob */
        puts_("  [stock-order] reset SCT -> AT1846S full -> blob download\n");
        sct_reset_stock();                             /* reset + PD6-release: SCT now AWAITS the 1024-word download */
        for(int t=0;t<200 && at1846_read(0x00)!=0x1846;t++) rf_msdelay(5);
        rf_init(); g_rf_ready=0;                        /* FULL AT1846S init incl RX audio-DSP/AGC biquads 0x67-0x78 + front-end (Pass-2 #6: audio rx was NOT self-contained — relied on boot-time rf_init). Stock does full_init+retune. */
        rf_rxaudio_replay();   /* channel-entry regs overlaid on the full init */
        rf_tune(g_cur_khz);                              /* PLL lock (analog path live BEFORE the SCT boots) */
        br=sct_boot_stream(0);                          /* NOW download the blob — SCT boots with analog already up */
    } else {                                           /* LEGACY ORDER: SCT first, into a barren context */
        br=sct_boot(0);
        for(int t=0;t<200 && at1846_read(0x00)!=0x1846;t++) rf_msdelay(5);
        rf_rxaudio_replay();
        rf_tune(g_cur_khz);
    }
    /* DEMOD-UNMUTE: rf_tune leaves AT1846S reg0x30 bit7 SET = demod audio MUTED.
     * Clear ONLY bit7 (preserves tune/band; writing 0x1F detunes). THIS is what makes the received
     * signal audible via stock's WORK_MODE=01 path (g_sct_init) — NO Audio-Loop hack (the loop is
     * what dragged the mic in; stock never loops the codec ADC). = clean demod, no mic. */
    at1846_write(0x30, (uint16_t)(at1846_read(0x30) & ~0x0080u));
    /* The D878's receive entry writes 0x203E/0x2346/0x248A/0xFF2E to 0x60/0x62/0x65/0x66 and zeroes none of them
     * (the 868-lineage idea that RX-only zeroes them to stop a mic leak does not hold on the D878). So this runs
     * stock's whole receive entry, which also rebuilds 0x58/0x40/0x44/the squelch and the STE detector
     * (rf_ana_rx_entry, rf.inc.c, the same function the FM over's un-key runs). */
    rf_ana_rx_entry(g_cur_khz);
    puts_("  SCT boot(0 analog) -> 0x"); puthex((uint8_t)br,2);
    puts_((br&0xFF)==0x01?"  OK (17 01 = APP LOADED)\n":"  *** UNEXPECTED (want 17 01)\n");
    puts_("  PLL locked="); putdec(rf_pll_locked()); puts_("  AT1846S RSSI=0x"); puthex(at1846_read(0x1B),4); putc_('\n');
    if(!g_rx_pure){ uint8_t f[2]={0x2e,0x30}; sct_send(0x03,f,2); rf_msdelay(3);   /* SET_I2C_ADDR=0x30 (monitor-added; stock sends NO 0x2e). Gated OFF by default now. */
      for(int w=0;w<45 && (GD_IDR&HPI_RDY);w++){ rf_msdelay(1); } GD_BRR=HPI_CS; for(int g=0;g<8&&!(GD_IDR&HPI_RDY);g++){ (void)hpi_read_byte(); } GD_BSRR=HPI_CS; hpi_data_in(); }
    else puts_("  [pure] skip SET_I2C_ADDR=0x30 (match stock)\n");
    /* NO CODEC SW RESET — the SCT firmware does the full AIC3204 init internally (binary-searched:
     * host NEVER sends P1_R1/P1_R2/PLL/I2S/NDAC/MDAC/DAC-power/HPL-power via 0x40 relay). The SW reset
     * we previously had WIPED the SCT's internal codec init (including P1_R1/P1_R2 = internal LDO enable)
     * and g_sct_init does NOT restore them -> analog blocks unpowered -> silence. Let SCT's init stand. */
    sct_replay_init();                                 /* g_sct_init: 139 packets — codec 0x40 relay, WORK_MODE, BUNDLED 0x19=02, CTC_PARAM, SQ forced-open */
    /* THE MIC GAIN, AS STOCK STAGES IT ON EVERY MODE LOAD.
     * D878: the companion converge sends field 0xe (P1/R0x34=0x80 + P1/R0x3B = v) and 0xf (P0/R0x56 = v|0x80,
     * P0/R0x58 = v) whenever the SCT is (re)loaded, v = the Mic Gain table value: the same byte in analog as in DMR
     * (no mode check in the setter nor in the converge). The 868 capture this init replays sends 0x34/0x56/0x58 but
     * never 0x3B, which would leave F_MICL = 0x00: the mic, which IS the FM over's audio source (CT3258 Analog
     * Setup §6), at 0 dB. The ONE stage the DMR arm uses (engine.inc.c). */
    k_mutex_lock(&g_bus); hw_mic_gain_stage_locked(); k_mutex_unlock(&g_bus);   /* g_bus re-entrant: console callers already hold it */
    if(!g_rx_pure){ uint8_t wm[4]={0x18,0x01,0x00,0x00}; sct_send(0x05,wm,4);  /* extra WORK_MODE_RX (monitor-added; stock's seq ends as captured). Gated OFF by default. */
      for(int w=0;w<45 && (GD_IDR&HPI_RDY);w++){ rf_msdelay(1); } GD_BRR=HPI_CS; for(int g=0;g<8&&!(GD_IDR&HPI_RDY);g++){ (void)hpi_read_byte(); } GD_BSRR=HPI_CS; hpi_data_in(); }
    rf_msdelay(20);
    if(g_codec_force_route)                            /* default OFF: match traced stock analog path (SCT owns output stage) */
    codec_route_digital();  /* FORCE the SCT-private digital route (codec-full-trace §3, revalidated):
                             * clocks + ADC/DAC power+unmute + P1_R12=0x08 L-DAC->HPL + IN1L/IN1R MICPGA.
                             * These regs are NEVER host-sent by stock (SCT sets them over its private I2C);
                             * if the SCT's internal init isn't completing them, forcing them here should
                             * open the AT1846S->AIN->ADC->DSP->DAC->HPL->HM8872 path. THE CANDIDATE AUDIO FIX. */
    /* SCT ALIVE = it answers stock's matched query (sct_answers: TYPE 0x23, the same read `sct send 0x23 0x32`
     * uses). Not a TYPE-0x20 field-0x6A codec read: this SCT firmware does not answer that in ANY mode (measured: no
     * RDY at 0x18/0x30/0x34 in DMR and in analog, while 0x23/0x32 returned V2.01.07BA), so it would report a live SCT
     * dead. */
    puts_("  SCT alive (matched query): ");
    puts_(sct_answers() ? "OK (answers)\n" : "*** NO ANSWER — SCT not responding\n");
    }   /* end of the COLD path — the MCU-side output stage below is common to both */
    rf_cfg_out(4,3); rf_cfg_out(4,4); rf_cfg_out(4,5); rf_cfg_out(4,6);  /* PE3/4/5/6 outputs — NO PE2 (USB D+ pull-up; reconfiguring it drops the console) */
    pin_pe6_antenna(0);                                 /* PE6 LOW (RX, not TX-PA) */
    pin_pa7_audio(1);   /* PA7 HIGH = audio-active OUTPUT ENABLE — the year-long missing gate (bench-proven:
                         * audio tracks PA7 exactly; without it PE3/4/5 high is still dead silent). */
    /* VHF-RX SOURCE SELECT: the RDA5802N goes OFF so broadcast FM drops OUT of the shared HM8872 summing node and
     * the AT1846S->codec path is the sole source. `rda on`/`fmradio` brings it back. Through the one off path,
     * rda_off(): stock's standby writes regs 02..05 with reg02=0x8000 + reg04=0x0403 and keeps the g_fm_hw shadow
     * true. A NAK is counted (`audio ste` prints it). */
    if(rda_off()) g_ana_rda_nak++;
    REG(0x40011810u)=(1u<<3); REG(0x40011814u)=(1u<<4)|(1u<<5);   /* PE3 ONLY: PE3 HIGH
                                                         * (HM8872 amp unmute), PE4/PE5 LOW. This is the hardware-proven
                                                         * stock RX-audio state (captured on stock with speaker audio confirmed,
                                                         * USB unplugged: GPIOE ODR=0x800b = PE3 HIGH / PE4,PE5 LOW). PE5 is the
                                                         * LDMOS PA enable and must stay LOW during RX; stock's all-high audio-on
                                                         * branch does not run in the sustained audio state. */
    /* ============ verified stock audio-ON recipe ============ */
    /* (1) ENABLE THE RX FRONT-END: drive PC4 LOW. Stock's PTT interrupt handler clears PC4 on release (RX) and
     *     sets it on press (TX): PC4 LOW = RX front-end/LNA ON, PC4 HIGH = RX off. Left HIGH (after any TX / a bad
     *     default) the antenna->LNA->mixer path is gated off: RSSI barely moves and no audio is received.
     *     Note: reg 0x1F bits 0x30 are the GPS receiver's power (not an RX bit); they follow the menu GPS setting,
     *     applied at the 0x1F write chokepoint (rf.inc.c at1846_wire_val), so this entry does not touch them. */
    gpio_cfg(2,4,CFG_OUT_PP);   /* masked (mon.h) */ /* PC4 = out push-pull (GPIOC_CRL bits16-19).
                                 * BUGFIX was 0x40011004 (CRH = PC12!) — that typo reconfigured PC12
                                 * to OUTPUT every audio rx, clobbering stock's PC12=input-PD (an SCT handshake/
                                 * data-ready line). Driving PC12 as a GD32 output FIGHTS the SCT's handshake.
                                 * Now correctly targets PC4; PC12 is left released to input-PD (sct_reset_stock). */
    pin_pc4_rx_frontend(1);                            /* PC4 LOW (GPIOC_BRR) = RX front-end ENABLE */
    /* (2) Start the audio-housekeeping timers stock starts in audio-ON:
     *     TIMER5 (0x40001000)=100ms volume/metering tick, TIMER6 (0x40001400)=1ms system tick.
     *     Clock them (RCU_APB1EN bit4=TIMER5, bit5=TIMER6) then set CEN (CTL0 bit0). These do NOT
     *     produce sound (voice=SCT I2S) but replicate stock's exact audio-ON state for the test. */
    RCU_APB1EN |= (1u<<4)|(1u<<5);                      /* clock TIMER5 + TIMER6 */
    REG(0x40001000u) |= 1u;                             /* TIMER5 CTL0 CEN=1 (start, 100ms) */
    REG(0x40001400u) |= 1u;                             /* TIMER6 CTL0 CEN=1 (start, 1ms) */
    /* (3) REMOVED the "USART2 UE" block — it was an RE ARTEFACT: the address 0x40004400 is USART1
     *     (the GPS UART, usart1_gate->gps_enable), NOT USART2; an RE agent saw the always-on GPS
     *     UART enabled during the audio window and mislabeled it "USART2 audio extra." Worse, it
     *     clocked bit18 (real USART2) but wrote UE to USART1 — did nothing coherent. The hwsnap
     *     PROVED stock does NOT set APB1EN bit18 during audio. Removed to match stock. */
    puts_("  RECIPE: AT1846S 0x1F, TIMER5/6 started (no USART2 enable: stock sets none during audio)\n");
    /* ======================================================================================== */
    /* ANALOG POWER belt-and-suspenders — SKIPPED in clean mode (capture-proven stock sends NONE
     * of these; the SCT sets P1_R1/R2/R10 internally). Only sent in legacy (non-clean) mode. */
    if(!g_sct_clean){
    codec_wr_p(0x01,0x01,0x08); rf_msdelay(2);   /* P1_R1:  disable crude AVDD from DVDD */
    codec_wr_p(0x01,0x02,0x01); rf_msdelay(2);   /* P1_R2:  enable Master Analog Power / internal LDO */
    codec_wr_p(0x01,0x0A,0x08); rf_msdelay(2);   /* P1_R10: common mode = 1.65V (3.3V supply) */
    }
    if(!warm){   /* the verify / the replay notes describe the COLD reload — the warm switch is checked on the wire (tape) */
    puts_("=== built-in verify (proves host-side init matches stock) ===\n");
    int npass=audio_verify_print();                    /* 16/17 AT1846S+GPIO + SCT WORK_MODE/SQ + codec-stub caveat */
    puts_("=== INIT "); puts_(npass>=15?"OK":"CHECK-FAIL"); puts_(" | verify "); putdec(npass); puts_("/17 | uptime "); putdec(g_boot_ms / 1000u); puts_("s | reactive loop ARMED ===\n");
    puts_("  -> UNPLUG USB + transmit 145.5 FM (dummy load, <=10s key-down) + LISTEN. 'audio rx 0' to stop.\n");
    puts_("  (codec P1_R10/routing/PRB/I2S UNVERIFIABLE — 0x6A is a stub; REACT lines print on carrier transitions)\n");
    /* CLEAN mode: do NOT arm the reactive play/mute-burst loop — capture-proven stock sends the
     * clean 51-packet init (ending WORK_MODE=01 + carrier 0x19=02) then goes BUS-QUIET; the SCT
     * plays autonomously. The reactive burst is exactly the 88 extra packets stock never sends. */
    /* (the mode is set at the TOP of this entry, before rf_tune) */
    }   /* end of the cold-only reporting */
    /* the legacy loop is the entry's POLICY (`audio clean`), not the reload's: armed the same on both paths */
    if(!g_sct_clean){ g_audreact=1; g_audreact_last=0xFF; }  /* legacy reactive loop (non-clean only) */
    else { g_audreact=0; if(!warm) puts_("  CLEAN mode: 91-record stock init sent, bus now QUIET (SCT plays autonomously). Unplug+listen.\n"); }
    /* This is a LIVE path (not a diagnostic) that writes engine-owned codec
     * registers directly — P1/R0x01, P1/R0x02 — so the engine must not go on believing its
     * shadow. Forgetting is the SAFE half of the fix and changes nothing on the wire.
     * Note: The full migration (staging these through hw_set/F_CDC1/F_CDC2 instead) is DEFERRED
     * on purpose: it would change what the analog RX entry puts on the wire, and the bench
     * covers DMR, not analog RX. Changing an untested path to tidy it is how a working
     * radio becomes a broken one. Migrate it when analog RX has a bench recipe. */
    /* forget when something wrote codec registers behind the engine: the cold replay, or (either path) the legacy
     * `audio clean 0` power writes in the common tail above. The warm switch in clean mode writes none — no forget, so the
     * next converge does not re-send codec fields stock never sends on a DMR->FM switch. */
    if(!warm || !g_sct_clean) hw_codec_forget();
    /* THE STATUS LINE FOLLOWS THE MODE. It is the last UI_INFO message, and only the DMR arm wrote one
     * ("DMR AES ARMED"), so a radio switched to FM from the menu kept announcing DMR AES under an FM header. The DMR side
     * writes its own on the next arm; this is the ONE analog entry (button, menu Mode, `hw mode`), so it says FM here. */
    g_fm_entry_ms = g_boot_ms - t_entry0;
    ui_notify(UI_INFO, "FM READY");
}

static int pair_mode_change_refused(uint8_t mode);   /* pair_wire.inc.c (later) */
static void cmd_audio_inner(int argc, char *argv[])
{
    const char *s = argc>1 ? argv[1] : "?";
    if (streq(s,"rx")){    /* THE clean RX-audio command: fused init + built-in verify + reactive loop, grounded in the captures of stock
     * (g_sct_init, g_stock_rxaudio). Sequence: rail power -> SCT boot analog -> AT1846S RF front-end (captured) ->
     * rf_tune (PLL lock) -> SCT init replay (g_sct_init, 139 packets incl BUNDLED 0x19=02) -> PE3/4/5 HIGH + PE6
     * LOW -> built-in verify -> arm the reactive loop. The reactive loop writes P1_R10=0x40 + WORK_MODE=01 on RSSI
     * carrier-ON (stock's main-redraw reaction) and the mute ramp + WORK_MODE=00 on carrier-DROP. It does NOT send a
     * standalone 0x19: that crashes the analog SCT (the feed mechanism, not the value); 0x19=02 is sent once,
     * BUNDLED in sct_replay_init, as stock does. `audio rx 0` stops the reactive loop. PA-safe: DAC0=0. */
        if(argc>2 && !streq(argv[2],"cut")){ int o=1; uint32_t v=parse_num(argv[2],&o);
            if(o && v==0){ g_audreact=0;   /* only the literal "0" stops the loop; "cut" falls through to init+USB-release */
                /* this wrote P1_R10 = 0x19, which is HPL UNMUTED at +25 dB (D6 is the mute bit),
                 * under a "mute" label. Mute through the engine — the ONE owner of the HPL byte (mute D6 + volume). */
                hw_mute(); uint8_t wm[4]={0x18,0x00,0x00,0x00}; sct_status_send(wm,4);
                puts_("AUDIO RX: reactive loop OFF + HPL muted (engine) + WORK_MODE=idle.\n");
                return;
            }
        }
        if(pair_mode_change_refused(MODE_ANALOG)) return;   /* pairing in progress: stays DMR */
        analog_rx_entry();   /* body moved to analog_rx_entry() — shared channel entry */
        /* ============ NEW: `audio rx cut` — RELEASE USB so the audio path owns the shared lines ============
         * KEY INSIGHT (user, ): PA11/PA12 (USB D-/D+) are the SAME physical contacts as SPK/MIC
         * (progcable.jpg). While USB is enumerated, the GD32 USB core OWNS PA11/PA12 -> the amp can't drive
         * the speaker. Stock DROPS USB when entering audio mode (audio_teardown / usb_disconnect). Our
         * monitor kept USB up -> lines stay in USB mode -> silence even with a perfect codec/GPIO state.
         * `audio rx cut` tears down USB (power-down the controller + drop PE2 D+ pull-up) so PA11/PA12
         * return to the audio path. THIS KILLS THE CONSOLE (it IS the USB link) — the radio keeps running
         * the armed reactive loop autonomously; recover by power-cycling. Carrier-key AFTER running this. */
        if(argc>2 && streq(argv[2],"cut")){
            puts_("AUDIO RX CUT: firmware de-enumerates USB (D+ pull-up off + core power-down) so the shared\n"
                  "  USB/headphone jack frees the speaker. Console drops (power-cycle to recover). Key 145.5 + LISTEN.\n");
            /* Put the SCT in PLAY state (P1_R10=0x40 + 0x3c/0x39/0x6c/0x3d/0x6b/0x2c) before releasing USB. */
            sct_replay_burst(g_audio_play_burst, sizeof(g_audio_play_burst));
            usb_poll_delay_ms(USB_FLUSH_MS);   /* flush this message to the host first (clock-accurate) */
            /* Release USB (stock usb_disconnect logic — bench-CONFIRMED to drop the device from the host). */
            g_io_usb = 0;
            pin_pe2_usb(0);                                /* PE2 low = D+ pull-up off (host sees disconnect) */
            REG(0x40005C40u) = 0x0001u;                    /* USB_CNTR = FRES */
            REG(0x40005C44u) = 0x0000u;                    /* USB_ISTR = 0 */
            REG(0x40005C40u) = 0x0003u;                    /* USB_CNTR = FRES|PDWN (power-down) */
            rf_msdelay(200);
            lcd_init(); backlight(1); g_dash_chrome=0; ui_foreign();   /* lcd_init wipes the panel but not the cell shadow — without ui_foreign the next tick sends only diffs and the screen stays blank */
            /* Self-contained loop — console is dead. Show the live status dashboard + react to the carrier
             * (P1_R10 unmute + WORK_MODE on RSSI-ON). The SCT is healthy so its bounded HPI reads don't hang;
             * the old "pure spinner, no SCT access" workaround is retired. Power-cycle to recover the console. */
            for(;;){
                wdt_kick();                  /* kick IWDG */
                if(g_audreact) audreact_poll();            /* carrier -> P1_R10=0x40 unmute + WORK_MODE=RX */
        ui_tick();                    /* the ONE renderer */
                rf_msdelay(100);             /* pacing in time (was 1500000 spins) */
            }
        }
    } /* `audio analog`: a retired bring-up aid (no host user) */  else if (streq(s,"bypass")){
        /* AIC3204 ANALOG BYPASS — codec IN -> analog output mixer -> HPL/HPR -> HM8872, with NO ADC/DSP/
         * DAC and NO MCLK (SLAA557 §2.4 analog bypass). Sidesteps the SCT-private clock wall entirely.
         * If this makes sound, our 0x40-relay codec writes DO land + the codec output stage works, and the
         * digital-path silence is purely the missing MCLK. Needs the SCT booted (for the relay) + LDO +
         * driver power + IN1x->HPx route (P1_R12/R13 D2) + unmute. Then AT1846S analog RX + PE3 + UNPLUG. */
        dac0_apc(0); rf_poweron(); hpi_ensure();
        { int br=sct_boot(0); puts_("  SCT boot(0) -> 0x"); puthex((uint8_t)br,2); puts_(" (relay needs SCT up)\n"); }
        for(int t=0;t<200 && at1846_read(0x00)!=0x1846;t++) rf_msdelay(5);
        rf_rxaudio_replay();
        rf_tune(g_cur_khz); at1846_write(0x44,0x0FFF);
        { uint8_t f[2]={0x2e,0x30}; sct_send(0x03,f,2); rf_msdelay(3);   /* SET_I2C_ADDR=0x30 (codec) */
          for(int w=0;w<45 && (GD_IDR&HPI_RDY);w++){ rf_msdelay(1); } GD_BRR=HPI_CS; for(int g=0;g<8&&!(GD_IDR&HPI_RDY);g++){ (void)hpi_read_byte(); } GD_BSRR=HPI_CS; hpi_data_in(); }
        uint32_t naks0=g_sct_naks;
        codec_wr_p(0x01,0x01,0x08);   /* P1_R1: disable crude AVDD-from-DVDD */
        codec_wr_p(0x01,0x02,0x01);   /* P1_R2: enable Master Analog Power / internal LDO */
        codec_wr_p(0x01,0x0A,0x08);   /* P1_R10: common-mode 1.65V */
        codec_wr_p(0x01,0x09,0x30);   /* P1_R9: power HPL(D5)+HPR(D4) drivers */
        codec_wr_p(0x01,0x0C,0x04);   /* P1_R12: IN1L -> HPL  (D2 = ANALOG BYPASS, no DAC) */
        codec_wr_p(0x01,0x0D,0x04);   /* P1_R13: IN1R -> HPR  (D2 = ANALOG BYPASS) */
        codec_wr_p(0x01,0x10,0x1D);   /* P1_R16: HPL driver +29dB, unmuted */
        codec_wr_p(0x01,0x11,0x1D);   /* P1_R17: HPR driver +29dB, unmuted */
        rf_cfg_out(4,3); rf_cfg_out(4,4); rf_cfg_out(4,5); rf_cfg_out(4,6);
        pin_pe6_antenna(0);
        REG(0x40011810u)=(1u<<3); REG(0x40011814u)=(1u<<4)|(1u<<5);   /* PE3 HIGH, PE4/5 LOW = the captured stock RX-audio state (0x800b); PE5 LOW during RX */
        puts_("AUDIO BYPASS (codec IN1x->HPx analog, NO clock/DSP): "); putdec(g_sct_naks-naks0);
        puts_(" codec-write NAKs, RSSI=0x"); puthex(at1846_read(0x1B),4);
        puts_("\n  -> UNPLUG USB, tune 145.5 FM, LISTEN. Sound here = relay writes land + codec output works.\n");
    } else if (streq(s,"loopback")){
        /* DATASHEET-CORRECT codec loop-back (CT3258_Packet_Interface.pdf p126 §2.14.3.1). "84 A9 61 00 04 00 18 03 11 00" = WORK_MODE(0x18) via
         * TYPE=0x00 CONTROL (not TYPE=0x05, the DMR type). Value 03 11 00 =
         * Modem-Loop=Codec(1) + Audio-Loop=Codec(1): routes MIC->ADC->DAC->speaker INTERNALLY,
         * NO RF / NO carrier / NO demod. Speak into the mic (unplugged) -> should hear yourself.
         * ISOLATES the SCT->codec->DAC->speaker output path: audible=path works (problem is upstream);
         * silent=the codec/DAC/speaker output IS the wall, precisely localized. */
        puts_("=== AUDIO LOOPBACK (mic->ADC->DAC->speaker, no RF) ===\n");
        dac0_apc(0); rf_poweron(); hpi_ensure();
        int br=sct_boot(0); puts_("  SCT boot(0) -> 0x"); puthex((uint8_t)br,2); putc_('\n');
        { uint8_t f[2]={0x2e,0x30}; sct_send(0x03,f,2); rf_msdelay(3);   /* SET_I2C_ADDRESS=0x30 */
          for(int w=0;w<45 && (GD_IDR&HPI_RDY);w++){ rf_msdelay(1); } GD_BRR=HPI_CS;
          for(int g=0;g<8&&!(GD_IDR&HPI_RDY);g++){ (void)hpi_read_byte(); } GD_BSRR=HPI_CS; hpi_data_in(); }
        sct_replay_init();                                 /* codec/coeff/gain setup (52ms 0x70 pacing) */
        { uint8_t f[2]={0x1a,0x80}; sct_send(0x00,f,2); rf_msdelay(3); sct_wait_drain("procmode",SCT_ACK_MS,8,1); } /* PROCESS_MODE=Analog(0x80) control */
        rf_cfg_out(4,3); rf_cfg_out(4,4); rf_cfg_out(4,5);
        REG(0x40011810u)=(1u<<3); REG(0x40011814u)=(1u<<4)|(1u<<5);          /* PE3-ONLY (amp unmute); PE4/5 LOW: the captured stock audio state, PE5 not asserted (not TX) */
        gpio_cfg(2,4,CFG_OUT_PP); REG(0x40011014u)=(1u<<4); /* PC4 (CRL) out+LOW = RX front-end ON. BUGFIX: was 0x40011004=CRH=PC12 (clobbered the SCT handshake line) */
        { uint8_t f[4]={0x18,0x03,0x11,0x00}; sct_send(0x00,f,4);        /* THE LOOPBACK, TYPE=0x00 */
          puts_("  WORK_MODE loopback (00 18 03 11 00) -> "); sct_show_reply(14); }
        if(argc>2 && streq(argv[2],"voc")){                             /* vocoder-loop variant */
            uint8_t f[4]={0x18,0x03,0x03,0x00}; sct_send(0x00,f,4);
            puts_("  VOCODER loopback (00 18 03 03 00) -> "); sct_show_reply(14); }
        /* CRITICAL: the speaker only works with USB RELEASED (shared jack lines). Release USB stock-style
         * NOW so the listen test is VALID — otherwise audio routes out the USB lines, not the speaker.
         * This kills the console (that's expected); LCD spinner proves CPU alive; power-cycle to recover. */
        puts_("  releasing USB (console drops) so the SPEAKER is live -> SPEAK INTO MIC + LISTEN...\n");
        ui_foreign();   /* this command paints the panel itself — force a clean repaint next tick */
        lcd_init(); lcd_fill_rect(0,0,LCD_W,LCD_H,RGB(0,0,0));
        lcd_text(4,2,"LOOPBACK - SPEAK",RGB(255,255,0),RGB(0,0,0)); REG(0x40010C10u)=(1u<<0);
        usb_poll_delay_ms(USB_FLUSH_MS);      /* flush (clock-accurate) */
        g_io_usb=0;
        pin_pe2_usb(0);                                       /* PE2 low (D+ pull-up off) */
        REG(0x40005C40u)=0x0001u; REG(0x40005C44u)=0x0000u; REG(0x40005C40u)=0x0003u; /* USB_CNTR FRES|PDWN */
        rf_msdelay(1000);
        { uint32_t n=0; for(;;){ wdt_kick();              /* self-contained alive loop */
            { char b[16]; char *p=b; static const char sp[4]={'|','/','-','\\'}; *p++='['; *p++=sp[n&3]; *p++=']'; *p=0;
              lcd_fill_rect(0,LCD_H-14,LCD_W,14,RGB(0,0,0)); lcd_text(4,LCD_H-12,b,RGB(0,255,80),RGB(0,0,0));
              lcd_text(40,LCD_H-12,"MIC->SPK ALIVE",RGB(255,255,0),RGB(0,0,0)); }
            n++; rf_msdelay(100); } }      /* pacing in time (was 1500000 spins) */
    } /* `audio diag`: a retired bring-up aid (no host user) */  else if (streq(s,"verify")){    /* READBACK VALIDATION — the free observability we were missing. Reads back
     * the AT1846S regs + GPIO pins the audio path writes and compares vs the stock-captured expected
     * end-state, so a MISMATCH localizes the bug immediately and a clean PASS pushes the wall onto the
     * unobservable codec/SCT layer. Codec/SCT readback is flagged as unavailable (0x6A returns a fixed
     * 0x00 on this baseband). Run AFTER any audio command while still plugged. */
        audio_verify_print();
    } /* `audio show`: a retired bring-up aid (no host user) */  else if (streq(s,"off")){
        at1846_write(0x30, 0x40A6);                          /* re-mute AT1846S */
        REG(0x40011814u)=(1u<<3)|(1u<<4)|(1u<<5);            /* PE3/4/5 LOW (GPIOE BC) */
        puts_("audio OFF (muted)\n");
    } else if (streq(s,"vol") && argc>2){
        int o=1; uint32_t v=parse_num(argv[2],&o);
        /* / U11-4 0x44[11:8] is gain_tx (AT1846S guide), [15:12] reserved: 0..F only */
        if(!o || v > 0x0Fu){ puts_("audio vol: bad level (hex 0..F; 8..F used) — this is 0x44[11:8] gain_tx\n"); return; }
        at1846_write(0x44, (uint16_t)((v<<8)|0x00FFu));      /* reg 0x44 hi byte = level (0x08..0x0F) */
        puts_("vol reg 0x44 <- 0x"); puthex((v<<8)|0xFFu,4); putc_('\n');
    } else if (streq(s,"bootstate")){/* dump the snapshot + outcome recorded by the BOOT-TIME audio init */
        if(!g_bootsnap_valid){ puts_("no boot-time audio init recorded (g_boot_audio was 0?)\n"); return; }
        puts_("=== BOOT-TIME audio init outcome ===\n");
        /* per-step boot timings (ui.inc.c g_boot_tm_*) — step ms and end time since ~reset */
        puts_("  boot steps (ms / at-ms):");
        for(unsigned i=0;i<g_boot_tm_n;i++){ puts_(" "); puts_(g_boot_tm_lbl[i]?g_boot_tm_lbl[i]:"?"); puts_("=");
            putdec(g_boot_tm_ms[i]); puts_("/"); putdec(g_boot_tm_at[i]); puts_(";"); }
        putc_('\n');
        puts_("  SCT boot status = 0x"); puthex(g_bootlog[0]&0xFF,2);
        puts_("   init pkts="); putdec(g_bootlog[1]); puts_(" noreply="); putdec(g_bootlog[2]); puts_(" nak="); putdec(g_bootlog[3]);
        puts_("   RF id=0x"); puthex(g_bootlog[4]&0xFFFF,4); putc_('\n');
        puts_("  audio window: ");
        if(!(g_bootlog[5]&0x10u)) puts_("NOT RECORDED (audio_boot_seq did not run)\n");
        else { puts_("amp-on-entry PE3="); putdec((g_bootlog[5]>>0)&1);
               puts_(" PE4="); putdec((g_bootlog[5]>>1)&1);
               puts_(" PA7="); putdec((g_bootlog[5]>>2)&1);
               puts_("  codec route -> DAC: ");
               puts_((g_bootlog[5]&0x08u)?"ACKED\n":"*** NOT ACKED (speaker source unconfirmed)\n"); }
        /* the one failure mode this window can introduce: opened and never closed leaves the amp
         * off forever, i.e. a radio that boots permanently silent. It must read CLOSED after boot. */
        puts_("  quiet window: ");
        puts_(g_quiet_on ? "*** STILL OPEN — the amp is being held OFF (audio_quiet_end never ran)\n"
                         : "closed (amp restored)\n");
        puts_("=== boot-time hwsnap (RCU + GPIOA-G) ===\n"); hwsnap_dump(g_bootsnap);
    } else if (streq(s,"boot")){     /* toggle whether the audio init runs at BOOT: `audio boot 0|1` (takes effect next reboot) */
        if(argc>2){ int o=1; uint32_t v=parse_num(argv[2],&o);   /* a bad token is refused, not stored as 0 */
            if(!o || v>1u){ puts_("audio boot: bad value (0|1) — unchanged\n"); return; } g_boot_audio = v?1:0; }
        puts_("boot-time audio init = "); putdec((uint32_t)g_boot_audio); puts_(" (effective next reboot)\n");
    } else if (streq(s,"pure")){     /* A/B: 1=send ONLY stock's byte-identical SCT seq (no monitor-added 0x2e/extra-0x18), 0=with wrappers */
        if(argc>2){ int o=1; uint32_t v=parse_num(argv[2],&o);   /* a bad token is refused, not stored as 0 */
            if(!o || v>1u){ puts_("audio pure: bad value (0|1) — unchanged\n"); return; } g_rx_pure = v?1:0; }
        puts_("rx pure = "); putdec((uint32_t)g_rx_pure);
        puts_(g_rx_pure ? " (PURE: only sct_boot+sct_replay_init, no SET_I2C_ADDR/extra WORK_MODE)\n"
                        : " (WRAPPED: adds monitor SET_I2C_ADDR=0x30 + extra WORK_MODE_RX)\n");
    } else if (streq(s,"order")){    /* A/B peripheral bring-up order: 1=stock (AT1846S up before blob), 0=legacy (SCT first) */
        if(argc>2){ int o=1; uint32_t v=parse_num(argv[2],&o);   /* a bad token is refused, not stored as 0 */
            if(!o || v>1u){ puts_("audio order: bad value (0|1) — unchanged\n"); return; } g_rx_order = v?1:0; }
        puts_("rx order = "); putdec((uint32_t)g_rx_order);
        puts_(g_rx_order ? " (STOCK: reset SCT -> AT1846S/analog UP -> stream blob -> init)\n"
                         : " (LEGACY: SCT boot first, then AT1846S)\n");
    } else if (streq(s,"route")){    /* A/B the host-forced codec output-stage route (default OFF = match stock analog) */
        if(argc>2){ int o=1; uint32_t v=parse_num(argv[2],&o);   /* a bad token is refused, not stored as 0 */
            if(!o || v>1u){ puts_("audio route: bad value (0|1) — unchanged\n"); return; } g_codec_force_route = v?1:0; }
        puts_("codec force-route = "); putdec(g_codec_force_route);
        puts_(g_codec_force_route ? " (ON: audio rx forces g_codec_route output-stage regs)\n"
                                  : " (OFF: audio rx leaves output stage to SCT — matches traced stock analog)\n");
    } else if (streq(s,"clean")){    /* Note: this knob NO LONGER changes the init LENGTH — the replay is always the
                                      * full 91-record capture. It gates only the analog-power codec writes + the reactive
                                      * loop. The old "51 pkts/405B vs 139 pkts" reply was fiction; see the g_sct_clean note. */
        if(argc>2){ int o=1; uint32_t v=parse_num(argv[2],&o);   /* a bad token is refused, not stored as 0 */
            if(!o || v>1u){ puts_("audio clean: bad value (0|1) — unchanged\n"); return; } g_sct_clean = v?1:0; }
        puts_("SCT init = full 91-record capture (662 B) either way — this knob does NOT truncate it.\n");
        puts_("  clean="); putdec((uint32_t)g_sct_clean);
        puts_(g_sct_clean ? ": SKIP the 3 analog-power codec writes (P1_R1/R2/R10) + do NOT arm the reactive burst loop\n"
                          : ": SEND the 3 analog-power codec writes (P1_R1/R2/R10) + ARM the legacy reactive burst loop\n");
    } else if (streq(s,"beep")){    /* CODEC BEEP-GEN BISECTION — the one host-side test that can decide whether
                                     * the codec->amp->speaker path works AT ALL, independent of RX / AT1846S / SCT-DSP
                                     * routing. Drives the TLV320AIC3204's OWN sine-wave generator (P0_R71-79) -> DAC ->
                                     * HPL -> HM8872 -> speaker. No carrier, no reaction loop, no signal needed.
                                     *   TONE  -> codec->amp path is GOOD -> the analog-RX wall is UPSTREAM (AT1846S
                                     *             AFOUT->codec ADC input, or SCT not routing demod->codec DAC).
                                     *   SILENT -> codec OUTPUT path broken in our fw -> focus: DAC clocking, PRB,
                                     *             HPL route/power, or HM8872 /SD (multimeter pin 1).
                                     * PA-SAFE: DAC0=0 (PA undriven) even though PE3/4 go HIGH. DO NOT touch PE2 (USB
                                     * D+ pull-up — reconfiguring it drops the console mid-command). Codec is SCT-rail
                                     * powered (PA8/PC6 via hpi_ensure/sct_boot), NOT PE2.
                                     * RESTORED this test was built (commit f83ab14/ade9b7a) but the
                                     * original was SILENT due to a monitor bug (missing DAC clock dividers P0_R11/R12
                                     * — the beep gen lives in DAC PRB_P25 which only advances when the DAC is clocked
                                     * via NDAC/MDAC from MCLK). The fix (NDAC=0x81/MDAC=0x82/DOSR=0x80) was written but
                                     * NEVER benched before being deleted in the audio-command consolidation. The
                                     * "host-side exhausted" verdict was based on the BUGGY run. This restores the
                                     * FIXED version. Stock does NOT use the codec beep gen (it uses AT1846S tone1),
                                     * so this is a monitor-only diagnostic, NOT stock replication. */
        dac0_apc(0);                                          /* PA OFF (DAC0=TX APC). PE3/4 HIGH below can't key the PA with DAC0=0. */
        hpi_ensure(); { int r=sct_boot(0); puts_("  SCT boot(0 analog) -> 0x"); puthex((uint8_t)r,2); puts_("(codec relay needs the SCT running)\n"); }
        rf_msdelay(100);                                      /* let the SCT settle before the codec relay writes */
        { uint8_t f[2]={0x2e,0x30}; sct_send(0x03,f,2); rf_msdelay(3);   /* SET_I2C_ADDR=0x30: SCT default is 0x34 but AIC3204 is at 0x30.
                                      * sct_boot(0) reloads firmware -> I2C addr resets to 0x34 -> all 0x40 codec writes go to wrong device.
                                      * g_sct_init does NOT include 0x2E (stock set it earlier, before the capture). THIS IS THE MISSED THING. */
          for(int w=0;w<45 && (GD_IDR&HPI_RDY);w++){ rf_msdelay(1); } GD_BRR=HPI_CS; for(int g=0;g<8&&!(GD_IDR&HPI_RDY);g++){ (void)hpi_read_byte(); } GD_BSRR=HPI_CS; hpi_data_in(); }
        /* NO CODEC SW RESET — the SCT firmware does the full AIC3204 init internally (P1_R1, P1_R2, PLL,
         * I2S, NDAC/MDAC, DAC power, HPL power — binary-searched: host NEVER sends these via 0x40 relay).
         * The SW reset we previously had here WIPED the SCT's internal codec init (including P1_R1/P1_R2
         * = internal LDO enable), and g_sct_init does NOT restore them -> analog blocks unpowered -> silence.
         * This was the root cause. Let the SCT's init stand; only add the beep-specific registers. */
        sct_replay_init();                                   /* g_sct_init: 139 packets — stock playing-state codec config
                                     * (codec 0x40 relay runtime tweaks, CTC_PARAM, SQ forced-open, BUNDLED 0x19=02).
                                     * It ENDS with WORK_MODE 01 (RX) + 0x19=02: the analog receiver is left running (#159;
                                     * the table's last packets are 05 04 18 01 00 00 / 05 02 19 02 / 40 .. / 05 02 6f 01). */
        { uint8_t wm[4]={0x18,0x01,0x00,0x00}; sct_send(0x05,wm,4);  /* WORK_MODE_RX, re-asserted. RETRACTED 2026-12-08: this
                                     * said g_sct_init ends in WORK_MODE 0x00 (IDLE); it ends in 01 (above). The write is kept
                                     * (audio works; no change without the operator's ask): an IDLE SCT may not run MCLK, and
                                     * the beep generator in PRB_P25 does not advance without it. */
          for(int w=0;w<45 && (GD_IDR&HPI_RDY);w++){ rf_msdelay(1); } GD_BRR=HPI_CS; for(int g=0;g<8&&!(GD_IDR&HPI_RDY);g++){ (void)hpi_read_byte(); } GD_BSRR=HPI_CS; hpi_data_in(); }
        rf_msdelay(50);
        /* *** CARRIER-REACTION PLAY BURST — the one host-side lever the RE surfaced. The SCT may gate MCLK/DAC-unmute on the CARRIER_READY
         * (0x19=02) carrier reaction that stock's event loop drives but a static WORK_MODE=RX does
         * NOT. g_audio_play_burst is the trampoline-captured stock sustained-audio play burst (stock's
         * codec-apply sweep): 0x6c threshold, 0x1a, 0x77, 0x6f, 0x19=02 carrier-ready,
         * WORK_MODE=01, full codec-apply, P1_R10=0x40 unmute. Sending it statically puts the SCT in
         * the "audio is actively playing" state — the state in which stock has MCLK on — so the beep
         * gen (PRB_P25, fired below) has a clock to advance on. This is the SAME burst audreact_poll
         * sends on carrier-ON, just driven here without needing a carrier. If MCLK was
         * the wall, this produces a tone; if still silent, MCLK-on-pin isn't happening even in the
         * stock play state -> logic analyzer on MCLK is justified. */
        sct_replay_burst(g_audio_play_burst, sizeof(g_audio_play_burst));
        rf_msdelay(50);
        /* speaker route + PA OFF — mirrors `audio on`. NO PE2 (USB D+ pull-up). PE5 LOW = PA off; PE3+PE4 HIGH =
         * speaker route; PC4 HIGH = RX path on (harmless, no signal needed). */
        rf_cfg_out(4,5); rf_cfg_out(4,6); rf_cfg_out(2,4);   /* PE5/PE6/PC4 outputs — NO PE2 */
        REG(0x40011814u)=(1u<<5)|(1u<<6);                    /* PE5 LOW (PA OFF), PE6 LOW */
        REG(0x40011010u)=(1u<<4);                            /* PC4 HIGH (RX path on) */
        rf_cfg_out(4,3); rf_cfg_out(4,4);                    /* PE3/PE4 outputs (audio route) */
        /* *** ANALOG POWER-UP — THE FIX (SLAA557 §3.2-3.3, NXP forum: AIC32X4_LDOCTL=AIC32X4_LDOCTLEN).
         * The SW reset (P0_R1=0x01) above wiped ALL codec regs to defaults. Default P1_R2=0x00 = Master
         * Analog Power OFF = internal LDO disabled = HPL driver has NO POWER -> SILENCE. The host firmware
         * NEVER sends P1_R1/P1_R2 (binary search: zero matches) — the SCT firmware sets them internally over
         * its private I2C. But our SW reset wiped that. g_sct_init (20 codec writes) does NOT restore them.
         * Both the TI E2E and NXP forum threads identify THIS as the root cause: "enable the internal LDO."
         * P1_R1 =0x08: disable crude AVDD generation from DVDD (SLAA557 §3.2 — required before analog startup).
         * P1_R2 =0x01: enable Master Analog Power Control / internal LDO (AIC32X4_LDOCTLEN).
         * P1_R10=0x08: common-mode voltage = 1.65V (3.3V/2) — needed for HPL driver to operate. */
        codec_wr_p(0x01,0x01,0x08); rf_msdelay(2);   /* P1_R1:  disable crude AVDD from DVDD */
        codec_wr_p(0x01,0x02,0x01); rf_msdelay(2);   /* P1_R2:  enable Master Analog Power / internal LDO */
        codec_wr_p(0x01,0x0A,0x08); rf_msdelay(2);   /* P1_R10: common mode = 1.65V (3.3V supply) */
        /* *** DAC CLOCK DIVIDERS — the beep gen lives in DAC PRB_P25, which only advances when the codec DAC is
         * clocked via NDAC/MDAC from MCLK. After SW reset, CODEC_CLKIN defaults to MCLK (P0_R4=0x00), so the
         * PLL is not needed — NDAC/MDAC divide MCLK directly. Set them explicitly for the beep gen. */
        codec_wr_p(0x00,0x0B,0x81);   /* P0_R11: NDAC = 1 (power up DAC CLKGEN, divide MCLK by 1) */
        codec_wr_p(0x00,0x0C,0x82);   /* P0_R12: MDAC = 2 (DAC modulator clock = MCLK/2) */
        codec_wr_p(0x00,0x0D,0x00);   /* P0_R13: DOSR hi = 0 */
        codec_wr_p(0x00,0x0E,0x80);   /* P0_R14: DOSR lo = 128 (DAC oversampling ratio = 128 -> 48 kHz @ 12.288 MHz MCLK/2) */
        /* re-assert the codec OUTPUT path on top of g_sct_init (in case it set different routing/power): power+
         * unmute the DAC, route L-DAC->HPL (D3 = the DIGITAL path; the beep comes FROM the DAC), power the HPL
         * driver, unmute HPL. */
        codec_wr_p(0x00,0x3F,0xD6);   /* P0_R63: power up L+R DAC, route L-data->LDAC / R-data->RDAC (SLAA557 4.0.1) */
        codec_wr_p(0x00,0x40,0x00);   /* P0_R64: unmute DAC digital volume */
        codec_wr_p(0x01,0x09,0x33);   /* P1_R9: power up HPL+HPR drivers + mixer amps */
        codec_wr_p(0x01,0x0C,0x08);   /* P1_R12: L-DAC->HPL (D3) — routes the DAC output (beep source) to HPL */
        codec_wr_p(0x01,0x10,0x17);   /* P1_R16: HPL +23 dB UNMUTED (D6=0) */
        /* beep generator. CRITICAL: the beep gen only exists in DAC processing block PRB_P25 (DS Table 3: every
         * other PRB incl. the reset default P1 shows "Beep Generator: No"). Switch P0_R60 to PRB_P25 = 0x19. */
        codec_wr_p(0x00,0x3C,0x19);   /* P0_R60: DAC PRB = PRB_P25 (the ONLY PRB with the beep generator) */
        codec_wr_p(0x00,0x48,0x00);   /* P0_R72: master vol L/R independent, R beep vol 0 dB */
        codec_wr_p(0x00,0x49,0xFF);   /* P0_R73: Beep SampleLength[23:16] -> 0xFFFFFF (max 24-bit) ~16.7M samples */
        codec_wr_p(0x00,0x4A,0xFF);   /* P0_R74: Beep SampleLength[15:8]   (~349 s @ 48 kHz, ~2184 s @ 8 kHz — minutes) */
        codec_wr_p(0x00,0x4B,0xFF);   /* P0_R75: Beep SampleLength[7:0] */
        codec_wr_p(0x00,0x4C,0x10);   /* P0_R76: Beep Sin(x)[15:8]  (reset default; Sin(x)=sin(2*pi*Fin/Fs)) */
        codec_wr_p(0x00,0x4D,0xD8);   /* P0_R77: Beep Sin(x)[7:0]   -> ~1 kHz @ 48 kHz */
        codec_wr_p(0x00,0x4E,0x7E);   /* P0_R78: Beep Cos(x)[15:8]  (reset default) */
        codec_wr_p(0x00,0x4F,0xE3);   /* P0_R79: Beep Cos(x)[7:0]   (reset default) */
        REG(0x40011810u)=(1u<<4)|(1u<<3);                    /* PE4+PE3 HIGH = speaker route (GPIOE BOP) */
        codec_wr_p(0x00,0x47,0x80);   /* P0_R71: D7=ENABLE (one-shot, self-clears after SampleLength), L vol 0 dB -> FIRES the beep */
        puts_("CODEC BEEP FIRED (FIXED: NDAC=1/MDAC=2/DOSR=128, PRB=P25, P1_R12=D3, HPL unmute, PE3/PE4 HIGH, DAC0=0).\n");
        puts_("  >>> UNPLUG THE USB CABLE NOW + LISTEN <<< (speaker unmutes on unplug; tone plays for minutes)\n");
        puts_("     TONE = codec->amp path GOOD (wall upstream). SILENCE = codec output path broken.\n");
    } else if (streq(s,"crd")){    /* CODEC REGISTER READBACK via the SCT 0x6A I2C_OPERATION read (CT3258 PI
                                   * §1.2.68). The one host-side path to read what the
                                   * SCT ACTUALLY configured the codec to — resolves the "SCT clobbers our
                                   * writes" / "did our writes stick" confounders WITHOUT a logic analyzer.
                                   *   `audio crd <page> <reg>`         probes I2C addrs 0x18/0x30/0x34 (AIC3204
                                   *                                     7-bit=0x18; 0x34 = SCT SET_I2C_ADDRESS default)
                                   *                                     and prints whichever returns 0x6A + a value.
                                   *   `audio crd <page> <reg> <addr>`   reads via a specific address.
                                   * REQUIRES the SCT running — boot it first (`audio rx`),
                                   * else every read returns "no RDY". The 0x6A read is a codec-bypass sibling,
                                   * not a UART — it goes through the SCT HPI like every other codec op. */
        hpi_ensure();
        if(argc<4){ puts_("usage: audio crd <page> <reg> [addr]  (boot SCT first; probes 0x18/0x30/0x34)\n"); }
        else{
            int o=1; uint32_t pg32=parse_num(argv[2],&o); int o2=1; uint32_t rg32=parse_num(argv[3],&o2);
            int o3=1; uint32_t ad32=(argc>4) ? parse_num(argv[4],&o3) : 0u;
            /* a bad parse is refused BEFORE the page register is written (it used to select page 0) */
            if(!o || !o2 || !o3 || pg32 > 0xFFu || rg32 > 0x7Fu || ad32 > 0x7Fu){
                puts_("audio crd: bad args (page hex 0..FF, reg hex 0..7F, addr7 hex 0..7F) — nothing sent\n"); return; }
            uint8_t page=(uint8_t)pg32, reg=(uint8_t)rg32;
            if(argc>4){ uint8_t a=(uint8_t)ad32; codec_rd_print(page,reg,a,codec_rd_p(page,reg,a)); }
            else { static const uint8_t a3[3]={0x18,0x30,0x34}; for(int i=0;i<3;i++) codec_rd_print(page,reg,a3[i],codec_rd_p(page,reg,a3[i])); }
        }
    } else if (streq(s,"crdraw")){ /* RAW 0x6A response dump — diagnose why `crd` finds no 0x6A/0x17
                                   * marker on V2.01.07BA. Prints every byte the SCT returns to the read so
                                   * we can tell a framing/parse miss (data IS there) from a true stub (no
                                   * data). `audio crdraw <page> <reg> <addr> [settle_ms]`. */
        hpi_ensure();
        if(argc<5){ puts_("usage: audio crdraw <page> <reg> <addr> [settle_ms]  (boot SCT first)\n"); }
        else{ int o=1; uint32_t pg32=parse_num(argv[2],&o);
              int o2=1; uint32_t rg32=parse_num(argv[3],&o2);
              int o3=1; uint32_t ad32=parse_num(argv[4],&o3);
              int o4=1; uint32_t sm32=(argc>5) ? parse_num(argv[5],&o4) : 2u;
              /* refused before the page register is written */
              if(!o || !o2 || !o3 || !o4 || pg32 > 0xFFu || rg32 > 0x7Fu || ad32 > 0x7Fu || sm32 > 0x3E8u){
                  puts_("audio crdraw: bad args (page 0..FF, reg 0..7F, addr7 0..7F, settle_ms hex 0..3E8) — nothing sent\n"); return; }
              uint8_t pg=(uint8_t)pg32, rg=(uint8_t)rg32, ad=(uint8_t)ad32; int sm=(int)sm32;
              uint8_t buf[16]; int n=codec_rd_raw(pg,rg,ad,buf,16,sm);
              puts_("crdraw P"); putdec(pg); puts_("_R0x"); puthex(rg,2); puts_(" @0x"); puthex(ad,2);
              puts_(" settle="); putdec(sm); puts_("ms  n="); putdec(n); puts_(" :");
              for(int i=0;i<n && i<16;i++){ puts_(" "); puthex(buf[i],2); } puts_("\n");
        }
    } else if (streq(s,"cw")){    /* LIVE codec-register WRITE via the SCT 0x40 relay — iterate codec routing/
                                   * gain on the bench WITHOUT a reflash. Requires the SCT booted first
                                   * (audio rx / bypass / beep). e.g. `audio cw 1 0c 00` = P1_R12=0 (mic->HPL off),
                                   * `audio cw 1 0c 02` = MAL->HPL, `audio cw 1 34 10` = L-MICPGA+ <- IN1R. */
        hpi_ensure();
        if(argc<5){ puts_("usage: audio cw <page> <reg> <hexval>   (SCT must be booted: run `audio bypass` first)\n"); }
        else{ int o=1; uint32_t pg32=parse_num(argv[2],&o);
              int o2=1; uint32_t rg32=parse_num(argv[3],&o2);
              int o3=1; uint32_t vl32=parse_num(argv[4],&o3);
              /* `audio cw 1 0c zz` wrote P1_R12 = 0; `audio cw 1 10c 1` landed on reg 0x0c */
              if(!o || !o2 || !o3 || pg32 > 0xFFu || rg32 > 0x7Fu || vl32 > 0xFFu){
                  puts_("audio cw: bad args (page hex 0..FF, reg hex 0..7F, value hex 0..FF)\n"); return; }
              uint8_t pg=(uint8_t)pg32, rg=(uint8_t)rg32, vl=(uint8_t)vl32;
              codec_wr_p(pg,rg,vl);
              puts_("codec P"); putdec(pg); puts_("_R"); putdec(rg); puts_(" (0x"); puthex(rg,2);
              puts_(") <= 0x"); puthex(vl,2); puts_(" via SCT 0x40 relay\n");
        }
    } else if (streq(s,"sq")){    /* LIVE SQUELCH: auto-gate PA7(audio)+PE0(LED) on the AT1846S carrier via the
                                   * stock indicator emulation: stock's decision (AT1846S 0x1c sq_cmp + 0x21
                                   * noise nibble), polled ~10/s in wait_key (runs unplugged too).
                                   * `audio sq` = on; `audio sq off` = off + force PA7 HIGH.
                                   * ON BY DEFAULT (see the note at g_squelch).
                                   * Run AFTER `audio anrx`/`audio rx`. */
        if(argc>2 && streq(argv[2],"off")){ g_squelch=0; g_sq_last=0xFF; pin_pa7_audio(1);
            puts_("squelch OFF (PA7 forced HIGH)\n"); }
        else{
            g_squelch=1; g_sq_last=0xFF; g_sq_state=0; g_sq_deb=0;    /* start CLOSED (muted) */
            /* Note: NO THRESHOLD ARGUMENT ANY MORE. It used to set an RSSI level invented here; the
             * decision now uses stock's own registers and stock's own constants, so there is nothing
             * left to tune. Show BOTH inputs so the state is readable at a glance. */
            uint16_t cmp = at1846_read(0x1C); uint8_t q = (uint8_t)(at1846_read(0x21) & 0x0Fu);
            puts_("squelch ON (as stock): 0x21 noise nibble < "); putdec(sq_qual_th()); puts_(g_ana_wide ? " (Wide)" : " (Narrow)");
            puts_(" opens at once, else 0x1c bit0 debounced "); putdec(SQ_DEBOUNCE+1u);
            puts_(" samples\n  now: 0x21="); putdec(q); puts_(q < sq_qual_th() ? " (GOOD)" : " (poor)");
            puts_("  0x1c="); puthex(cmp,4); puts_(" sq_cmp="); putc_((cmp&1u)?'1':'0');
            puts_("  (`audio sq off` to disable)\n");
        }
    } else if (streq(s,"enh")){   /* `audio enh [0-3]` — stock's Enhance Sound profile. With an argument: the SAME setter as the
                                   * menu row (Audio > Sound, R-U1) — applied by the settings service when no call is up,
                                   * and saved like any menu change. Without: the profile in force and the six blocks of its image. */
        if(argc>2){ int o=1; uint32_t v=parse_num(argv[2],&o);
            puts_(o && menu_set(SET_ENH_SOUND, v) ? "enhance sound set (sent at the next idle tick, after a call if one is up)\n" : "audio enh: REFUSED (0 Normal, 1 Mic Enhance, 2 Indoor, 3 Outdoor)\n"); return; }
        puts_("enh="); putdec(g_enh_sound); puts_(" ("); puts_(OPT_ENH[g_enh_sound < ENH_SOUND_N ? g_enh_sound : 0u]);
        puts_(") sends="); putdec(g_enh_sends); puts_(" bad="); putdec(g_enh_bad); puts_(" blocks:");
        for(int i = 0; i < 6; i++){ putc_(' '); puthex(g_eq_blk[i][1], 2); putc_(':'); for(int j = 2; j < 12; j++) puthex(g_eq_blk[i][j], 2); }
        putc_('\n');
    } else if (streq(s,"voc")){   /* `audio voc [0-3]` — the vocoder's options (voc_opt.h): the SAME setter as the
                                   * menu row (Audio > Vocoder, R-U1), so it is saved like the row; from the next key. */
        if(argc>2){ int o=1; uint32_t v=parse_num(argv[2],&o);
            puts_(o && menu_set(SET_VOCODER, v) ? "Vocoder set (from the next key; saved like any menu setting)\n" : "audio voc: REFUSED (0 Stock, 1 No NS, 2 AGC, 3 No NS+AGC)\n"); return; }
        puts_("voc="); putdec(g_voc_opt); puts_(" ("); puts_(OPT_VOCODER[g_voc_opt < VOC_OPT_N ? g_voc_opt : 0u]);
        puts_(") cmode relay=0x"); puthex(voc_cmode(g_voc_opt, 0x18u), 2); puts_(" idle=0x"); puthex(voc_cmode(g_voc_opt, 0x08u), 2);
        puts_(" changed-records="); putdec(g_voc_subs); putc_('\n');
    } else if (streq(s,"ste")){   /* `audio ste [off|55|259]` — the squelch-tail elimination state, both halves: the TX
                                   * tail (rf_ana_release) and the RX detector (squelch_poll). With an argument: the SAME setter
                                   * as the menu row (Audio > Squelch Tail, R-U1); `cfg save` persists it. */
        if(argc>2){ uint32_t v = streq(argv[2],"off") ? 0u : streq(argv[2],"55") ? 1u : streq(argv[2],"259") ? 2u : 9u;
            if(v > 2u){ puts_("usage: audio ste [off|55|259]\n"); return; }
            puts_(menu_set(SET_STE, v) ? "squelch tail set (TX: the next over; RX detector: the next analog channel entry; `cfg save` persists)\n" : "REFUSED\n"); return; }
        puts_("STE (stock No-Signal Ste): "); puts_(g_ste==0u ? "OFF" : g_ste==1u ? "55.2 Hz" : "259.2 Hz");
        puts_("  tail "); putdec(STE_TAIL_MS); puts_(" ms\n  TX tails sent="); putdec(g_ste_tails);
        puts_(" last="); putdec(g_ste_tail_ms); puts_(" ms   RX tails detected="); putdec(g_ste_dets);
        puts_(" now="); putdec(g_sa_det.ste);
        puts_("\n  FM entries: warm="); putdec(g_fm_warm_n); puts_(" cold="); putdec(g_fm_cold_n); puts_(" (last "); putdec(g_fm_entry_ms); puts_(" ms)");   /* */
        puts_("   FM power-ups: via DMR arm="); putdec(g_boot_fm_warm); puts_(" fallback="); putdec(g_boot_fm_fallback);   /* */
        puts_("   FM->DMR: fast="); putdec(g_fmret_fast); puts_(" full="); putdec(g_fmret_full); puts_(" (last "); putdec(g_fmret_ms); puts_(" ms)");
        puts_("   analog RX entries="); putdec(g_ana_rx_entries); puts_(" (no-lock "); putdec(g_ana_rx_nolock); puts_(" tuner-off NAK "); putdec(g_ana_rda_nak);
        puts_(")   squelch polls="); putdec(g_sq_polls); puts_(" at uptime "); putdec(g_boot_ms); puts_(" ms\n");
        puts_("  0x7a withheld outside DMR (init + converge)="); putdec(g_init_7a_withheld); putc_('\n');
        puts_("  FM SCT events answered="); putdec(g_ana_ev_n); puts_(" (HPL unmute on 0x10: "); putdec(g_ana_ev_unmute); puts_(")\n");
        /* the channel's sub-audio: what it sends, what it listens for, what the detector was CONFIGURED for at the
         * last receive entry (the poll reads that one), the squelch mode, and the match (now + since boot) — rfarrive's tone arms */
        { char t[8];
          puts_("  sub-audio: TX "); puts_(sa_label(t, g_sa_tx)); puts_("  RX "); puts_(sa_label(t, g_sa_rx));
          puts_(" (detector "); puts_(sa_label(t, g_sa_rx_cfg)); puts_(")  sq="); puts_(g_sa_sq_tone ? "CTC/DCS" : "carrier");
          puts_("  tone match="); putdec(g_sa_det.match); puts_(" matches="); putdec(g_sa_matches); putc_('\n'); }
    } else if (streq(s,"ind")){   /* exercise the stock indicator emulation: drive PE0(green RX LED) +
                                   * PA7(audio enable) from a carrier/mute state. `audio ind <carrier> [muted]`.
                                   * carrier=1 -> both HIGH (receiving); carrier=0 or muted -> both LOW.
                                   * This is the squelch-gated audio enable stock uses (the live squelch drives
                                   * it from the AT1846S carrier). */
        int o=1; int carrier = argc>2 ? (int)parse_num(argv[2],&o) : 1;
        int o2=1; int muted  = argc>3 ? (int)parse_num(argv[3],&o2) : 0;
        stock_indicator_update(1, carrier, muted);
        int on = carrier && !muted;
        puts_("stock_indicator_update(active=1, carrier="); putdec(carrier); puts_(", muted="); putdec(muted);
        puts_(") -> PA7(audio)="); putdec(on); puts_(" PE0(LED)="); putdec(carrier); putc_('\n');
    } /* `audio micvu`: a retired bring-up aid (no host user) */ /* `audio micvumax` RETIRED (flash reclaim): UI_MICVU_FS is the fixed scale */  else puts_("usage: audio rx|bypass|beep|anrx|cw|ind|verify|crd|off|vol\n");   /* analog/diag/show/micvu retired */
}

/* THE CODEC-SHADOW CHOKEPOINT FOR `audio`.
 *
 * Many `audio` subcommands deliberately raw-poke the codec — that is their JOB, they exist to test
 * the chip directly, and converting them to engine field writes would destroy the instrument. What
 * they must NOT do is leave the engine believing a stale value afterwards: all 23 engine-owned codec
 * registers are also written raw somewhere, and `audio beep` alone touches P0_R60, P1_R9, P1_R16 and
 * P1_R17 — including the HP driver gain, which IS the volume control.
 *
 * So the raw writes stay and the BELIEF is invalidated, at ONE place rather than at each of the ~27
 * call sites, because a per-site rule is one someone will forget. Forgetting after a read-only
 * subcommand is harmless: "unknown" costs at most one redundant write, the same trade
 * hw_gate_forget() has always made for the SCT. */
static void cmd_audio(int argc, char *argv[])
{
    ui_borrow();                  /* several subcommands paint the panel themselves (meters, the cut loop): t_ui parks */
    cmd_audio_inner(argc, argv);
    ui_return();
    hw_codec_forget();
}

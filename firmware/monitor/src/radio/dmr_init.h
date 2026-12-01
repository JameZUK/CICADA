/* dmr_init.h — the stock DMR SCT command tables and the shared modulator / front-end records.
 *
 * Each table is ordered {TYPE, N, field-bytes...}, captured from the stock firmware and replayed through the canon
 * walker, which substitutes the per-unit cal fields (sct_canon_subst: 0x39, 0x2c, 0x69, 0x68, 0x7a). Tables:
 *   g_dmr_canon     — the stock DMR channel-entry init, byte for byte;
 *   g_dmr_tx_entry  — the TX-entry subset re-sent at the PTT on a warm SCT;
 *   g_dmr_tx_rearm  — stock's key-up front-end re-arm.
 * Included by voice.inc.c; every amalgamation unit after it (audio, engine) sees it.
 *
 * The shared records (DMR_REC_*, ANA_REC_6C) are the single source for payloads that several tables send, so a byte fix
 * lands in one place. Each is used as `<TYPE>,<len>, DMR_REC_xx,`: the TYPE and length byte stay at each site. SQ_LEVEL
 * is checked by check_sq_level.py. */
#define DMR_REC_3D  0x3d,0x03,0x84,0x02,0x58,0x06,0x04,0x02,0x01,0x07,0x06,0x80,0xd0,0x05,0x00,0x02,0x26,0x00,0x76,0x03,0xb3,0x50,0x00  /* field 0x3d (23 B): stock's flash template
 * with [13] -> 0x00 and [20] -> 0x50, as stock's runtime state sets them (see dmr_entry_stock.h). */
#define DMR_REC_3C  0x3c,0xc0,0x46,0x50,0x05,0x78,0x09,0xc4,0x05,0xdc,0x01,0x0e  /* field 0x3c ANALOG_CONFIG (12 B) */
#define DMR_REC_6B  0x6b,0x08,0x00,0x08,0x00,0x80,0x00,0x80,0x00,0x00,0x00,0x00,0x00  /* field 0x6b MISC_GAIN (13 B) */
/* Field 0x6c SQ_LEVEL (13 B), as the stock D878 sends it. Stock's producer builds it from immediates —
 * 00 00 00 3c / 0f3c / 0a8c / 0f3c / 0a8c — and its only conditional forces the analog pair to 0xFFFF on an analog
 * channel (ANA_REC_6C); the four leading bytes and the digital pair are unconditional. A stock D878 cold-entry capture
 * carries `05 6c | 00 00 00 3c 0f 3c 0a 8c 0f 3c 0a 8c` byte for byte, and dmr_rx_enter (mode_dmr.inc.c) sends it.
 * Warning: do not reuse an 868 capture's record here (`6c 00 02 00 5a ...`, taken at 145.5 MHz). EXT_LNA_GAINL is not
 * cosmetic: §1.2.70 makes it the SCT's declaration of the external LNA gain band (00 = <6 dB, 01 = 6-12, 10 = 12-18,
 * 11 = 18-24), which the SCT needs to compute RSSI at all, and an 868's band is not the 878's (R-R3). */
#define DMR_REC_6C  0x6c,0x00,0x00,0x00,0x3c,0x0f,0x3c,0x0a,0x8c,0x0f,0x3c,0x0a,0x8c  /* field 0x6c SQ_LEVEL (13 B) */
/* The analog-channel SQ_LEVEL: the same producer on its analog branch ((chan[8]&3) == 0), which forces the analog pair
 * to 0xFFFF. It is the only writer of the leading 00 00 00 3c; the other writes into the same shadow are a 1-byte copy
 * that never reaches those bytes and the factory calibration's HI/LO halves. */
#define ANA_REC_6C  0x6c,0x00,0x00,0x00,0x3c,0x0f,0x3c,0x0a,0x8c,0xff,0xff,0xff,0xff  /* field 0x6c SQ_LEVEL, analog channel */

/* ============================================================================
 * g_dmr_canon — the stock DMR channel-entry init, byte for byte: the sequence stock's field-driven dirty-converge
 * engine emits when the channel knob selects a DMR channel (63 host->SCT commands). It is the real DMR personality
 * load: a smaller spec-built init (missing the full 6-biquad EQ x3 sub-indices, the codec relays, the repeated
 * VOCODER_SEL/PROCESS_MODE/WORK_MODE toggles, the 0x32 DISCONNECT, the 0x3e VOCODER_IO_SET and the RX-arm tail) leaves
 * the SCT in analog FM. Replayed after sct_boot.
 * The capture truncated field 0x3d (a 23-byte record in a 24-byte ring slot); the full record is DMR_REC_3D, whose
 * first 16 bytes match the capture.
 * PROCESS_MODE (0x1a) is written 7 times, ending at 0x82 (Layer-2 + bit7). At replay only 0x77 (DMR_CC) and the
 * per-unit cal (0x2c MOD_GAIN / 0x69 DIGI_SPEAKER / 0x68 DIGI_MIC) are substituted; the TX sends WORK_MODE TX (0x18)
 * separately, at 0x02 (two-point modulation on, as stock).
 * Format {TYPE, N, field-bytes...}. ========================================================= */
static const uint8_t g_dmr_canon[] = {
  0x00,2, 0x2d,0x01,                                                   /* CODEC_SELECT=1 (AIC3204) */
  0x05,6, 0x79,0x41,0x40,0x42,0x44,0x00,                              /* DMR_CALL_OPTION (SQ-detect, CACH verify) */
  0x00,2, 0x10,0x04,                                                   /* VOCODER_SEL=4 (AMBE+2 firmware LOAD) */
  0x00,2, 0x10,0x10,                                                   /* VOCODER_SEL=0x10 (DMR personality — the final vocoder select) */
  0x00,12,0x70,0x01,0x84,0x5c,0x3b,0xe1,0x3f,0x62,0x84,0x57,0x3c,0x7b, /* EQUALIZER biquad 1 sub=01 (Q16.14) */
  0x00,12,0x70,0x21,0x84,0x5c,0x3b,0xe1,0x3f,0x62,0x84,0x57,0x3c,0x7b, /* EQUALIZER biquad 1 sub=21 */
  0x00,12,0x70,0x02,0x87,0xbd,0x39,0x79,0x42,0x67,0x87,0xe8,0x37,0x3e, /* EQUALIZER biquad 2 sub=02 */
  0x00,12,0x70,0x22,0x87,0xbd,0x39,0x79,0x42,0x67,0x87,0xe8,0x37,0x3e, /* EQUALIZER biquad 2 sub=22 */
  0x00,12,0x70,0x03,0x98,0x67,0x37,0xe6,0x3e,0xc2,0x98,0x57,0x39,0x13, /* EQUALIZER biquad 3 sub=03 */
  0x00,12,0x70,0x23,0x98,0x67,0x37,0xe6,0x3e,0xc2,0x98,0x57,0x39,0x13, /* EQUALIZER biquad 3 sub=23 */
  0x05,2, 0x2f,0x01,   /* SYNC_MISS_CNT (CT3258 Table 1-5: the number of sync misses before reporting) = 1: the SCT
                        * reports a sync loss after a single missed sync. Stock's value in stock's position (after the
                        * EQ block, before REPORT_FIELD); present in stock's encrypted-channel captures, not plain. */
  0x05,2, 0x1d,0xff,   /* REPORT_FIELD — spec 1.2.18, which governs the fields the SCT reports on receive. DMR mask
                        * bits: 7=NEW_EVENT 6=DMR_FLC 5=DMR_CSBK 0=SLOTTYPE/EMB (default 0x70). 0xff = every one
                        * enabled, so inbound reporting is not gated by a subscription that is missing. */
  /* byte[1] = 0x1d: stock's RX init sends MODOUT_CONFIG `00 1d 00`. Note: the capture ring records only 3 payload
   * bytes, so bytes 3..5 are unverified. */
  0x05,6, 0x41,0x00,0x1d,0x00,0x00,0x00,                              /* MODOUT_CONFIG (stock RX value) */
  0x05,13, DMR_REC_6C, /* SQ_LEVEL RSSI/OOBE */
  0x05,3, 0x1c,0x00,0x00,                                              /* DEMOD_GAIN=0 (auto-cal) */
  0x00,3, 0x69,0x05,0x46,                                              /* DIGI_SPEAKER_GAIN [cal-patched] */
  0x00,3, 0x68,0x07,0xd0,                                              /* DIGI_MIC_GAIN [cal-patched] */
  0x40,6, 0x00,0x01,0x12,0x04,0x00,0x00,                               /* codec relay P1/R0x12 */
  0x40,6, 0x00,0x01,0x13,0x08,0x00,0x00,                               /* codec relay P1/R0x13 */
  0x40,6, 0x00,0x01,0x3c,0x0c,0x00,0x00,                               /* codec relay P1/R0x3c */
  0x40,6, 0x00,0x01,0x10,0x14,0x00,0x00,                               /* codec relay P1/R0x10=0x14 (HPL UNMUTE, D6=0) */
  0x40,6, 0x00,0x01,0x34,0x80,0x00,0x00,                               /* codec relay P1/R0x34 */
  0x40,6, 0x00,0x01,0x3b,0x20,0x00,0x00,                               /* codec relay P1/R0x3b=0x20 (the 8th write, from a stock TX capture) */
  0x40,6, 0x00,0x00,0x56,0xa0,0x00,0x00,                               /* codec relay P0/R0x56 */
  0x40,6, 0x00,0x00,0x58,0x20,0x00,0x00,                               /* codec relay P0/R0x58 */
  0x05,9, 0x7a,0x00,0x85,0x02,0xd0,0x02,0xd0,0x02,0xd0,               /* DMR_OFFSET RF_TIMING (30ms slot) */
  0x00,13,DMR_REC_6B, /* MISC_GAIN (IQ/CTCSS/DC) */
  /* Stock's RX init order: `... 6b | 19 18 1a 77 39 2c 6f 6f | ...` — CARRIER_READY first, and no SET_SCRKEY in this
   * block. Stock sends 0x2a once, in the second config block (`77 26 3d 2a 39 3c 6b 2c`). */
  0x05,2, 0x19,0x00,                                                   /* CARRIER_READY=0 (stock opens the block with this) */
  0x05,4, 0x18,0x00,0x00,0x00,                                         /* WORK_MODE=0 (idle) */
  0x05,2, 0x1a,0x02,                                                   /* PROCESS_MODE=0x02 (Layer-2) */
  0x05,2, 0x77,0x01,                                                   /* DMR_CC=1 [PATCHED by cc arg] */
  0x00,13,0x39,0x08,0x00,0x08,0x00,0x08,0x00,0x01,0xf4,0x08,0x00,0x05,0xbb, /* modulator cal (struct C/D, DMR values) */
  0x05,3, 0x2c,0x0d,0xac,                                              /* MOD_GAIN — value SUBSTITUTED per-unit by canon_subst(); literal = stock fallback */
  0x05,2, 0x6f,0x00,                                                   /* DMR_CALL_SLOT=0 */
  0x05,2, 0x6f,0x80,                                                   /* DMR_CALL_SLOT=0x80 */
  0x05,4, 0x18,0x00,0x00,0x00,                                         /* WORK_MODE=0 (idle) */
  0x00,2, 0x10,0x10,                                                   /* VOCODER_SEL=0x10 (re-affirm DMR personality) */
  0x05,2, 0x1a,0x82,                                                   /* PROCESS_MODE=0x82 (Layer-2 + bit7) */
  0x05,2, 0x77,0x01,                                                   /* DMR_CC=1 [PATCHED] */
  0x05,3, 0x26,0x00,0x00,                                              /* field 0x26 */
  0x00,23,DMR_REC_3D, /* field 0x3d (23 B modulator config — full; the capture truncated it) */
  0x00,2, 0x2a,0x00,                                                   /* SCRAMBLER_SEED=0 */
  0x00,13,0x39,0x08,0x00,0x08,0x00,0x08,0x00,0x01,0xf4,0x08,0x00,0x05,0xbb, /* modulator cal (re-send) */
  0x00,12,DMR_REC_3C, /* ANALOG_CONFIG (RX volume gain) */
  0x00,13,DMR_REC_6B, /* MISC_GAIN (re-send) */
  0x05,3, 0x2c,0x0d,0xac,                                              /* MOD_GAIN re-send — substituted per-unit; literal = stock fallback */
  0x05,2, 0x19,0x00,                                                   /* CARRIER_READY=0 (disarm) */
  0x05,3, 0x26,0x00,0x00,                                              /* field 0x26 */
  0x05,4, 0x18,0x01,0x00,0x00,                                         /* WORK_MODE=1 (RX) */
  0x05,2, 0x1a,0x82,                                                   /* PROCESS_MODE=0x82 (Layer-2 + bit7) */
  0x05,2, 0x6f,0x00,                                                   /* DMR_CALL_SLOT=0 */
  0x05,2, 0x19,0x02,                                                   /* CARRIER_READY=2 (ARM) */
  0x05,2, 0x1a,0x02,                                                   /* PROCESS_MODE=0x02 (Layer-2) */
  0x23,1, 0x32,                                                        /* DISCONNECT (type 0x23 — clear any prior call) */
  0x05,2, 0x19,0x00,                                                   /* CARRIER_READY=0 */
  0x40,6, 0x00,0x01,0x10,0x40,0x00,0x00,                               /* codec relay P1/R0x10=0x40 (HPL MUTE, D6=1 — RX cycle between slots) */
  0x05,2, 0x1a,0x82,                                                   /* PROCESS_MODE=0x82 */
  0x05,2, 0x19,0x00,                                                   /* CARRIER_READY=0 */
  0x05,3, 0x26,0x00,0x00,                                              /* field 0x26 */
  0x05,4, 0x18,0x01,0x00,0x00,                                         /* WORK_MODE=1 (RX) */
  0x05,2, 0x1a,0x82,                                                   /* PROCESS_MODE=0x82 */
  0x05,2, 0x6f,0x00,                                                   /* DMR_CALL_SLOT=0 */
  0x05,2, 0x19,0x02,                                                   /* CARRIER_READY=2 (ARM) */
  0x05,2, 0x1a,0x82,                                                   /* PROCESS_MODE=0x82 */
  0x00,2, 0x3e,0x00,                                                   /* VOCODER_IO_SET=0x00 (on-chip decode -> codec DAC; MOD_IN=0 from vocoder/tone) */
};
/* g_dmr_tx_entry — the TX-entry set (the warm-PTT fields), from a stock D878's mode-entry capture: a subset of the
 * channel entry (g_dmr_canon), re-sent at the PTT when the SCT is warm (hw_dmr_tx_aes). No 0x39/0x2c/0x79/0x18/0x1a/
 * 0x77/0x6f: those are channel-entry fields (g_dmr_canon / hw_dmr_entry). Ends with 0x19=0x02, the TX arm.
 * Warning: re-driving 0x39/0x2c and the two-point-mod codec at the warm TX entry breaks the PM=0x02 MCU relay (relayed
 * 10 -> 0); a deviation change there must be MOD_GAIN only. */
static const uint8_t g_dmr_tx_entry[] = {
  0x00,12,0x70,0x01,0x84,0x5c,0x3b,0xe1,0x3f,0x62,0x84,0x57,0x3c,0x7b,  /* EQUALIZER biquad 1 sub=01 */
  0x00,12,0x70,0x21,0x84,0x5c,0x3b,0xe1,0x3f,0x62,0x84,0x57,0x3c,0x7b,  /* EQUALIZER biquad 1 sub=21 */
  0x00,12,0x70,0x02,0x87,0xbd,0x39,0x79,0x42,0x67,0x87,0xe8,0x37,0x3e,  /* EQUALIZER biquad 2 sub=02 */
  0x00,12,0x70,0x22,0x87,0xbd,0x39,0x79,0x42,0x67,0x87,0xe8,0x37,0x3e,  /* EQUALIZER biquad 2 sub=22 */
  0x00,12,0x70,0x03,0x98,0x67,0x37,0xe6,0x3e,0xc2,0x98,0x57,0x39,0x13,  /* EQUALIZER biquad 3 sub=03 */
  0x00,12,0x70,0x23,0x98,0x67,0x37,0xe6,0x3e,0xc2,0x98,0x57,0x39,0x13,  /* EQUALIZER biquad 3 sub=23 */
  0x05,2, 0x2f,0x01,                                                   /* field 0x2f=0x01 (from a stock channel-entry capture) */
  0x05,2, 0x1d,0xff,                                                   /* REPORT_FIELD=all */
  0x05,6, 0x41,0x00,0x10,0x00,0x00,0x00,                              /* MODOUT_CONFIG (2-pt-mod phase) */
  0x05,13, DMR_REC_6C, /* SQ_LEVEL RSSI/OOBE */
  0x05,3, 0x1c,0x00,0x00,                                              /* DEMOD_GAIN=0 (auto-cal) */
  0x00,3, 0x69,0x05,0x46,                                              /* DIGI_SPEAKER_GAIN [cal-patched] */
  0x00,3, 0x68,0x07,0xd0,                                              /* DIGI_MIC_GAIN [cal-patched] */
  0x40,6, 0x00,0x01,0x12,0x04,0x00,0x00,                               /* codec relay P1/R0x12 */
  0x40,6, 0x00,0x01,0x13,0x08,0x00,0x00,                               /* codec relay P1/R0x13 */
  0x40,6, 0x00,0x01,0x3c,0x0c,0x00,0x00,                               /* codec relay P1/R0x3c */
  0x40,6, 0x00,0x01,0x10,0x14,0x00,0x00,                               /* codec relay P1/R0x10=0x14 (HPL UNMUTE) */
  0x40,6, 0x00,0x01,0x34,0x80,0x00,0x00,                               /* codec relay P1/R0x34 */
  0x40,6, 0x00,0x01,0x3b,0x20,0x00,0x00,                               /* codec relay P1/R0x3b=0x20 (the 8th) */
  0x40,6, 0x00,0x00,0x56,0xa0,0x00,0x00,                               /* codec relay P0/R0x56 */
  0x40,6, 0x00,0x00,0x58,0x20,0x00,0x00,                               /* codec relay P0/R0x58 */
  0x05,9, 0x7a,0x00,0x85,0x02,0xd0,0x02,0xd0,0x02,0xd0,               /* DMR_OFFSET RF_TIMING (30ms slot) */
  0x00,13,DMR_REC_6B, /* MISC_GAIN (IQ/CTCSS/DC) */
  0x05,2, 0x19,0x02,                                                   /* CARRIER_READY=2 (TX ARM — the TX start) */
};
/* g_dmr_tx_rearm — stock's key-up front-end re-arm, byte for byte from a stock D878's encrypted key-up. Stock re-arms
 * the demod/analog front end (0x3d DEMOD / 0x3c ANALOG_CONFIG / 0x6b MISC_GAIN) and the modulator (0x39/0x2c) for RX at
 * every key-up with plain field writes, no reset, so its front end persists across keys and the next key-down is a
 * ~10-field delta with no reload. It includes the VOCODER_SEL personality re-affirm (0x10=0x10), so the next key-down's
 * 0x0c is a fresh 0x10 -> 0x0c transition, and not the EQ (0x70 x6) or codec relays (0x40 x8), which stock does not
 * send at key-up. 0x39/0x2c are substituted per unit by the walker. (Stock's vocoder-mode cycle that follows —
 * 0x02=08 / CHAN_D / 0x02=18 / 0x3e=0c — is its relay un-key pass 1.) */
static const uint8_t g_dmr_tx_rearm[] = {
  0x05,2,  0x19,0x00,                                                  /* CARRIER_READY = 0 */
  0x05,4,  0x18,0x00,0x00,0x00,                                        /* WORK_MODE = 0 */
  0x00,2,  0x10,0x10,                                                  /* VOCODER_SEL = personality (stock re-affirms it every key-up) */
  0x05,2,  0x1a,0x82,                                                  /* PROCESS_MODE = RX */
  0x05,2,  0x77,0x01,                                                  /* DMR_CC (patched per-unit) */
  0x05,3,  0x26,0x00,0x00,                                             /* ANALOG_SUBAUDIO */
  0x00,23, DMR_REC_3D,                                                 /* CTC/DEMOD front-end */
  0x00,2,  0x2a,0x00,                                                  /* SET_SCRKEY */
  0x00,13, 0x39,0x08,0x00,0x08,0x00,0x08,0x00,0x01,0xf4,0x08,0x00,0x05,0xbb,  /* DC_OFFSET (modcal, patched) */
  0x00,12, DMR_REC_3C,                                                 /* ANALOG_CONFIG front-end */
  0x00,13, DMR_REC_6B,                                                 /* MISC_GAIN front-end */
  0x05,3,  0x2c,0x0d,0xac,                                             /* MOD_GAIN (patched per-unit) */
};
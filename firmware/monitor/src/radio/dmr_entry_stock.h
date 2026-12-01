/* ============================================================================================
 * dmr_entry_stock.h — stock's DMR channel entry, as a sourced table.
 *
 * Ground truth: a capture of a stock D878's outbound HPI traffic entering a DMR channel. Order and TYPE come from the
 * full 48-slot entry capture; multi-byte payloads from the filtered captures; semantics from the vendor driver and the
 * SCT's own field-length table. Walked by dmr_entry_replay_from() (voice_paths.inc.c).
 *
 * Why a table with sources and not a byte blob: several of stock's payloads are per-unit calibration, not constants —
 * field 0x39's VAR6 differs between two writes within one capture (it is per frequency). The per-unit fields are 0x39,
 * 0x2c, 0x68, 0x69, 0x7a, 0x3c and 0x6b. Hard-coding one radio's captured values into another radio is the `cal x K`
 * MOD_GAIN mistake in a new form, so every entry declares where its payload comes from, and the per-unit ones are
 * filled at replay time from this radio's NAND cal:
 *   ES_LIT   literal — a genuine constant in stock's entry (identical across captures)
 *   ES_CAL   per-unit — filled from this radio's cal at replay
 *   ES_PARAM runtime — colour code, scrambler key, report mask (encrypted DMR must stay settable)
 *
 * Notes on individual fields:
 *   0x3d  the full 22 data bytes are stock's: its static demod sender copies a 24-byte flash template and patches exactly
 *         two bytes — [13] <- 0 (else the template's 0x05) and [20] <- 0x50 (0x60 on a branch the DMR path does not
 *         take) — giving `05 00 02 26 00 76 03 b3 50 00` at [12..21], which is what is shipped. A second sender
 *         recomputes [12..21] in double precision from a shadow value, but it is reached only from an external command,
 *         not from the DMR entry; the capture's [14..19] equal the template, which only the static sender leaves as is.
 *   0x6c  not per unit: stock writes it from firmware constants (00 00 00 3c, then BE16 0x0f3c, 0x0a8c, 0x0f3c, 0x0a8c),
 *         and the last two words become 0xffff when (chan[8] & 3) == 0 (analog): the two forms are two channel-mode
 *         branches of one builder. (Its likeness to cal 0x9d, 0b b8 0a 8c 0b b8 0a 8c, is a coincidence of the shared
 *         0x0a8c = 2700; the cal word there is 0x0bb8 = 3000, which stock never sends.)
 *   0x15, 0x2f  not in the vendor map and not in g_dmr_canon; 1-byte payloads captured live.
 *   0x40  stock's eight codec-relay writes sit at slots 18-25, immediately after 0x68 and before 0x7a. They are not in
 *         this table: dmr_entry_replay_from() issues them right after 0x68 through digital_rx_sct_dsp_block(). The
 *         capture's first payload byte is the AIC3204 page — six page-1 writes, then two page-0 writes, exactly that
 *         function.
 * ============================================================================================ */
#ifndef DMR_ENTRY_STOCK_H
#define DMR_ENTRY_STOCK_H

#define ES_LIT   0
#define ES_CAL   1
#define ES_PARAM 2

typedef struct {
    uint8_t     type;    /* HPI TYPE byte — 0x05 for the DMR-only fields, 0x00 otherwise, 0x40 relay */
    uint8_t     fid;     /* field id */
    uint8_t     src;     /* ES_LIT | ES_CAL | ES_PARAM */
    uint8_t     n;       /* literal payload length (ES_LIT only) */
    const uint8_t *p;    /* literal payload (ES_LIT only) */
    const char *what;    /* what this field IS — vendor semantics, not a guess */
} dmr_es_t;

/* ---- literal payloads, verified against BOTH the live capture and g_dmr_canon ---- */
static const uint8_t esp_2d[] = {0x01};                               /* TI3204 = our AIC3204 */
static const uint8_t esp_79[] = {0x41,0x40,0x42,0x44,0x00};           /* DIRECT/simplex traffic mode */
static const uint8_t esp_10a[]= {0x04};                               /* AMBE+2 firmware LOAD */
static const uint8_t esp_10b[]= {0x10};                               /* DMR personality (final select) */
static const uint8_t esp_70_1[]={0x01,0x84,0x5c,0x3b,0xe1,0x3f,0x62,0x84,0x57,0x3c,0x7b};
static const uint8_t esp_70_2[]={0x21,0x84,0x5c,0x3b,0xe1,0x3f,0x62,0x84,0x57,0x3c,0x7b};
static const uint8_t esp_70_3[]={0x02,0x87,0xbd,0x39,0x79,0x42,0x67,0x87,0xe8,0x37,0x3e};
static const uint8_t esp_70_4[]={0x22,0x87,0xbd,0x39,0x79,0x42,0x67,0x87,0xe8,0x37,0x3e};
static const uint8_t esp_70_5[]={0x03,0x98,0x67,0x37,0xe6,0x3e,0xc2,0x98,0x57,0x39,0x13};
static const uint8_t esp_70_6[]={0x23,0x98,0x67,0x37,0xe6,0x3e,0xc2,0x98,0x57,0x39,0x13};
static const uint8_t esp_2f[]  ={0x01};                               /* not in vendor map; live capture */
static const uint8_t esp_41[]  ={0x00,0x10,0x00,0x00,0x00};           /* MODOUT_CONFIG (canon; capture p0=00 agrees) */
static const uint8_t esp_6c[]  ={0x00,0x00,0x00,0x3c,0x0f,0x3c,0x0a,0x8c,0x0f,0x3c,0x0a,0x8c}; /* stock constants, (chan[8]&3)!=0 branch — not per unit */
static const uint8_t esp_1c[]  ={0x00,0x00};                          /* DEMOD_GAIN 0 = auto-calibration */
static const uint8_t esp_7a[]  ={0x00,0x85,0x02,0xd0,0x02,0xd0,0x02,0xd0}; /* DMR_OFFSET (canon; cal-derived variant exists) */
static const uint8_t esp_6b[]  ={0x08,0x00,0x08,0x00,0x80,0x00,0x80,0x00,0x00,0x00,0x00,0x00}; /* MISC_GAIN, 0x0800=unity Q16.11 */
static const uint8_t esp_19_0[]={0x00};                               /* CARRIER_LOST */
static const uint8_t esp_19_2[]={0x02};                               /* CARRIER_READY (reverse) */
static const uint8_t esp_18_0[]={0x00,0x00,0x00};                     /* WORK_MODE IDLE — 3 payload bytes */
static const uint8_t esp_18_1[]={0x01,0x00,0x00};                     /* WORK_MODE RX   — 3 payload bytes */
static const uint8_t esp_1a_02[]={0x02};                              /* PROCESS_MODE 0x02 */
static const uint8_t esp_1a_82[]={0x82};                              /* PROCESS_MODE 0x82 (bit7 set) */
static const uint8_t esp_6f_00[]={0x00};                              /* SLOT ACQ */
static const uint8_t esp_6f_80[]={0x80};                              /* SLOT ACQ */
static const uint8_t esp_26[]  ={0x00,0x00};                          /* SUB_AUDIO off */
static const uint8_t esp_3c[]  ={0xc0,0x46,0x50,0x05,0x78,0x09,0xc4,0x05,0xdc,0x01,0x0e};      /* ANALOG_CFG */
/* Field 0x3d's on-wire record is 23 = field + 22 data (the SCT length table; see engine.inc.c g_hw_bytes). This copy
 * matches DMR_REC_3D. */
static const uint8_t esp_3d[]  ={0x03,0x84,0x02,0x58,0x06,0x04,0x02,0x01,0x07,0x06,0x80,0xd0,
                                 0x05,0x00,0x02,0x26,0x00,0x76,0x03,0xb3,0x50,0x00};           /* 22 data bytes */
static const uint8_t esp_3e[]  ={0x00};                               /* VOCODER_IO_SET = on-chip decode */
/* Stock's slot-0 frame: the first thing stock sends at DMR channel entry is field 0x15 at TYPE 0x30, payload 0xa6.
 * TYPE 0x30 is the type on which the SCT pushes its RX reports, and this is the only frame of the entry stock sends on
 * that TYPE. The 1-byte payload is from the capture alone: the SCT's field-length table has no entry for 0x15.
 * g_dmr_entry_slot0 = 0 leaves it out. */
static const uint8_t esp_15[]  ={0xa6};                               /* slot 0, TYPE 0x30 — captured */

/* ---- the sequence, in stock's captured order ---- */
static const dmr_es_t g_dmr_entry_stock[] = {
 {0x30,0x15,ES_LIT,  sizeof(esp_15),  esp_15,  "slot 0 — TYPE 0x30, the report-TYPE frame"},
 {0x00,0x2d,ES_LIT,  sizeof(esp_2d),  esp_2d,  "CODEC_SELECT = TI3204 (AIC3204)"},
 {0x05,0x79,ES_LIT,  sizeof(esp_79),  esp_79,  "DMR_CALL_OPTION / traffic mode DIRECT"},
 {0x00,0x10,ES_LIT,  sizeof(esp_10a), esp_10a, "VOCODER_SEL = AMBE+2 load"},
 {0x00,0x10,ES_LIT,  sizeof(esp_10b), esp_10b, "VOCODER_SEL = DMR personality"},
 {0x00,0x70,ES_LIT,  sizeof(esp_70_1),esp_70_1,"EQUALIZER biquad 1 (bank A)"},
 {0x00,0x70,ES_LIT,  sizeof(esp_70_2),esp_70_2,"EQUALIZER biquad 1 (bank B)"},
 {0x00,0x70,ES_LIT,  sizeof(esp_70_3),esp_70_3,"EQUALIZER biquad 2 (bank A)"},
 {0x00,0x70,ES_LIT,  sizeof(esp_70_4),esp_70_4,"EQUALIZER biquad 2 (bank B)"},
 {0x00,0x70,ES_LIT,  sizeof(esp_70_5),esp_70_5,"EQUALIZER biquad 3 (bank A)"},
 {0x00,0x70,ES_LIT,  sizeof(esp_70_6),esp_70_6,"EQUALIZER biquad 3 (bank B)"},
 {0x05,0x2f,ES_LIT,  sizeof(esp_2f),  esp_2f,  "(unmapped; live capture)"},
 {0x05,0x1d,ES_PARAM,0,NULL,                   "REPORT_FIELD — TYPE 0x05, g_dmr_reportfield"},
 {0x05,0x41,ES_LIT,  sizeof(esp_41),  esp_41,  "MODOUT_CONFIG"},
 {0x05,0x6c,ES_LIT,  sizeof(esp_6c),  esp_6c,  "WriteRssi — stock CONSTANTS (verified, not per-unit)"},
 {0x05,0x1c,ES_LIT,  sizeof(esp_1c),  esp_1c,  "DEMOD_GAIN = 0 (auto-calibration)"},
 {0x00,0x69,ES_CAL,  0,NULL,                   "DIGI_SPEAKER_GAIN — cal 0x99/0x9A"},
 {0x00,0x68,ES_CAL,  0,NULL,                   "DIGI_MIC_GAIN — cal 0x9B/0x9C"},
 {0x05,0x7a,ES_LIT,  sizeof(esp_7a),  esp_7a,  "DMR_OFFSET (cal-derived variant in engine)"},
 {0x00,0x6b,ES_LIT,  sizeof(esp_6b),  esp_6b,  "MISC_GAIN — bytes 4-8 cal-substituted (NAND 0x04A)"},
 {0x05,0x19,ES_LIT,  sizeof(esp_19_0),esp_19_0,"CARRIER_LOST"},
 {0x05,0x18,ES_LIT,  sizeof(esp_18_0),esp_18_0,"WORK_MODE = IDLE"},
 {0x05,0x1a,ES_LIT,  sizeof(esp_1a_02),esp_1a_02,"PROCESS_MODE = 0x02"},
 {0x05,0x77,ES_PARAM,0,NULL,                   "DMR colour code"},
 {0x00,0x39,ES_CAL,  0,NULL,                   "DC_OFFSET / MODCAL VARs — per-unit + per-freq"},
 {0x05,0x2c,ES_CAL,  0,NULL,                   "MOD_GAIN — per-unit cal (stock 0x0dac, NOT cal*K)"},
 {0x05,0x6f,ES_LIT,  sizeof(esp_6f_00),esp_6f_00,"SLOT ACQUISITION"},
 {0x05,0x6f,ES_LIT,  sizeof(esp_6f_80),esp_6f_80,"SLOT ACQUISITION"},
 {0x05,0x19,ES_LIT,  sizeof(esp_19_0),esp_19_0,"CARRIER_LOST"},
 {0x05,0x18,ES_LIT,  sizeof(esp_18_0),esp_18_0,"WORK_MODE = IDLE"},
 {0x00,0x10,ES_LIT,  sizeof(esp_10b), esp_10b, "VOCODER_SEL = DMR personality"},
 {0x05,0x1a,ES_LIT,  sizeof(esp_1a_82),esp_1a_82,"PROCESS_MODE = 0x82"},
 {0x05,0x77,ES_PARAM,0,NULL,                   "DMR colour code"},
 {0x05,0x26,ES_LIT,  sizeof(esp_26),  esp_26,  "SUB_AUDIO off"},
 {0x00,0x3d,ES_LIT,  sizeof(esp_3d),  esp_3d,  "DEMOD cfg / 4FSK template (22 data bytes)"},
 {0x00,0x2a,ES_PARAM,0,NULL,                   "SET_SCRKEY — ENCRYPTED DMR (2a 04 k0 k1 / 2a 00)"},
 {0x00,0x39,ES_CAL,  0,NULL,                   "DC_OFFSET / MODCAL VARs"},
 {0x00,0x3c,ES_LIT,  sizeof(esp_3c),  esp_3c,  "ANALOG_CFG — cal-substituted (NAND 0x040) by sct_canon_subst"},
 {0x00,0x6b,ES_LIT,  sizeof(esp_6b),  esp_6b,  "MISC_GAIN — cal-substituted (NAND 0x04A)"},
 {0x05,0x2c,ES_CAL,  0,NULL,                   "MOD_GAIN — per-unit cal"},
 {0x05,0x18,ES_LIT,  sizeof(esp_18_1),esp_18_1,"WORK_MODE = RX"},
 {0x05,0x19,ES_LIT,  sizeof(esp_19_2),esp_19_2,"CARRIER_READY (held)"},
 {0x00,0x3e,ES_LIT,  sizeof(esp_3e),  esp_3e,  "VOCODER_IO_SET = on-chip decode -> codec DAC"},
};

#endif /* DMR_ENTRY_STOCK_H */

/* MON-TU-GUARD */  /* the include order in main.c is load-bearing: this makes a wrong order a compile error. */
#ifndef MON_UNIT_IO
#error "sct.inc.c must be #included AFTER io.inc.c"
#endif
#define MON_UNIT_SCT 1
/* sct.inc.c — the SCT3258 baseband host-port (HPI) driver. Amalgamation unit, not compiled separately: main.c #includes
 * it so the monitor stays one translation unit (static inlining and exact bit-bang timing). Do not add include guards.
 *
 * What it holds: the bit-banged HPI bus on GPIOD; the frame writer and the whole-frame reader; the 0x17 ACK classifier
 * and NAK bookkeeping; the per-field policy table (settle, ACK budget, gate eligibility, calibration substitution); the
 * inbound control-record router; the HPI tape and the .noinit capture ring; the boot-loader download and the stock
 * reset sequence; the operating-mode globals (g_mode and friends, here because this unit is included early); and the
 * `hpi` and `sct` console commands.
 *
 * Called by other units: sct_send() (every field write; it tags the call site for the wire arbiter), sct_wait_drain(),
 * sct_query(), sct_send_burst_43(), sct_reset_stock(), sct_boot(), sct_local_tone(),
 * sct_vocoder_tone(), mon_set_mode().
 *
 * Threads and locking: once the kernel runs, the thread that moves an HPI frame must hold g_bus (kernel.inc.c) for the
 * whole transaction; hpi_owner_check() counts every frame that does not. Each byte strobe runs with interrupts masked
 * and must stay a pure busy-wait: never poll USB or do other work inside it. USB is serviced between whole frames
 * (hpi_poll_gap).
 *
 * Bus map (from the stock firmware's driver): data D0-D7 = PD8..PD15 (CRH 0x33333333 = output, 0x88888888 = input with
 * pull-up; read = IDR >> 8); PD2 = chip select, PD3 = write strobe, PD4 = read strobe, all active-low; PD5 = response
 * ready (input, active-low); PD6 = reset (output, active-low). The strobe timing is runtime-tunable (`sct delay`).
 * Frame: 84 A9 61 | LEN_MSB LEN_LSB | TYPE | fields | pad-to-even. */
#define GD_BASE 0x40011400u
#define GD_CRL  REG(GD_BASE+0x00u)
#define GD_CRH  REG(GD_BASE+0x04u)
#define GD_IDR  REG(GD_BASE+0x08u)
#define GD_ODR  REG(GD_BASE+0x0Cu)
#define GD_BSRR REG(GD_BASE+0x10u)
#define GD_BRR  REG(GD_BASE+0x14u)
/* control lines (verified against the stock firmware's HPI write and read routines): */
#define HPI_CS  (1u<<2)      /* PD2 = chip select, held low for a whole transaction */
#define HPI_NWR (1u<<3)      /* PD3 = write strobe (pulsed per byte on writes) */
#define HPI_NRD (1u<<4)      /* PD4 = read strobe  (pulsed per byte on reads)  */

#define HPI_RDY   (1u<<5)  /* PD5 = SCT response-ready, INPUT, active-LOW (verified vs stock) */
#define HPI_RST   (1u<<6)  /* PD6 = SCT reset, OUTPUT, active-LOW */

static int      g_hpi_ready = 0;
/* Strobe setup delay, in passes of hpi_delay()'s spin. Stock's delay is a RAM-byte decrement loop seeded with 0x14 =>
 * 21 iterations of an 8-instruction body (~15 cycles each, ~313 cycles, ~2.6 us at 120 MHz); ours has the same shape
 * (~14 cycles a pass), so 21 matches stock (12 gives ~57 % of stock's window). It is the nWR-low setup window before
 * the data byte is driven, i.e. what decides whether the SCT latches the intended byte.
 * Runtime-tunable via `sct delay <n>` (Note: parse_num is hex by default: `sct delay 15` = 21 decimal) (R-M5). */
static uint32_t g_hpi_delay = 21;      /* the stock D878 HPI strobe-delay loop: 21 iterations */
static int      g_sct_verify = 0;      /* 1 = log SCT reply + flag 0x17 after each send (diag); 0 = silent, byte-identical to prior */
/* 1 = suppress sct_send's stale-frame pre-drain for this send. The pre-drain keeps replies correlated to commands, but
 * it consumes whatever is pending, so if a WritFlash leaves residue in the FIFO, the next WritFlash's pre-drain eats
 * the reply about to be waited for. Set only
 * around the flash-write send; every other path keeps the drain. */
static uint8_t  g_sct_nodrain = 0;
/* SCT command-validation tallies (updated by sct_wait_drain / sct_replay_init regardless of g_sct_verify,
 * so a `sct validate` run can report how many commands the SCT NAK'd or ignored). */
static uint32_t g_sct_naks = 0;        /* cumulative 0x17 ACK replies that are real failures (errcode
                                        * not in {0, 1 reset-ready, 10 send-complete}) — see sct_wait_drain_f */
static uint32_t g_sct_acknote = 0;     /* benign 0x17 notifications (errcode 1 / 10): informational, not NAKs */
static uint32_t g_sct_nak_undrained = 0;  /* real NAKs found in the pre-drain: nobody had waited for them */
static uint8_t  g_sct_out_type = 0, g_sct_out_fid = 0;   /* the last OUTBOUND command — see sct_send_raw */
/* The fields sent since the last accepted reply. Most sends are fire-and-forget, so a NAK can surface in a pre-drain
 * several frames later, when g_sct_out_fid already names a later frame. Each accepted reply drops the oldest entry; a
 * NAK un-knows them all (a redundant re-send costs one frame; a refused value believed held costs the setting). */
#define SCT_OUT_RING 8u
static uint8_t  g_sct_out_ring[SCT_OUT_RING][4], g_sct_out_rn;   /* {type, b0, b1, b2}: enough to name a field OR a codec reg */
static uint8_t  g_sct_in_wait = 0;        /* 1 while sct_wait_drain_f reads: a NAK found then was waited for */
/* The dead-SCT detector. A baseband that dies (seen inside its own AMBE+2 load, VOCODER_SEL=0x04, with no MCU traffic)
 * then sends an unsolicited `17 01` ("ready after system reset", CT3258 Table 1-20) every 24.0 ms and refuses every
 * command with 0x04. A 17-01 is benign, so alone it only bumps g_sct_acknote, and the boot arm reads the refusals as
 * "not ready yet". The one legitimate 17-01 of a lifetime is consumed by sct_boot_stream()'s own raw read and never
 * reaches sct_inbound_ctrl(), so any 17-01 seen there is unsolicited: the chip restarted by itself. One is counted;
 * SCT_DEAD_N in one lifetime is a restart loop, the dead state: latched, raised once as E_SCT_DEAD, and every re-arm
 * path stands off it. Cleared only by sct_reset_stock() (a new lifetime).
 * Note: detection only. A PD6 reset plus re-stream has not recovered a dead chip; only a power cycle has. */
#define SCT_DEAD_N 3u
static uint32_t g_sct_unsol_rst  = 0;  /* unsolicited 17-01 since the last sct_reset_stock (this lifetime) */
static uint32_t g_sct_unsol_tot  = 0;  /* ...since boot (R-M1: report deltas) */
static uint8_t  g_sct_dead       = 0;  /* latched: the SCT is in a restart loop — do not drive it */
static inline void hring_note(uint8_t dir, uint8_t b);   /* the .noinit HPI ring, defined below */
static uint8_t  g_tape_ftrig;          /* 1 = wrap + freeze TAPE_FAULT_TAIL bytes after the first E-02xx or unsolicited 17-01 (defined below) */
static uint16_t g_tape_fault_code;
static void sct_note_unsol_reset(void){
    /* Freeze the fault tape at the restart itself, not at the first E-02xx. The restart loop sends a 17-01 every ~24 ms
     * and E-0202 comes only with the reload that follows, by which time the ring holds nothing but the loop. Freezing
     * TAPE_FAULT_TAIL bytes after the first unsolicited 17-01 keeps the rest of the ring for what was sent just before.
     * 0x0217 = this trigger (not a fault code). */
    if(g_tape_ftrig && !g_tape_fault_code) g_tape_fault_code = 0x0217u;
    g_sct_unsol_rst++; g_sct_unsol_tot++;
    hring_note('U', (uint8_t)g_sct_unsol_rst);   /* marker: an unsolicited 17-01 (the SCT restarted itself) */
    if(!g_sct_dead && g_sct_unsol_rst >= SCT_DEAD_N){
        g_sct_dead = 1;
        fault_note(E_SCT_DEAD, 0x17, 0x01, (uint8_t)(g_sct_unsol_rst > 255u ? 255u : g_sct_unsol_rst));
    }
}
/* read by `dmr2 tx`'s epilogue and `dmr2 stat`; a counter with no reader is indistinguishable from zero. */
static uint8_t  g_sct_last_ec = 0;     /* last nonzero 0x17 errcode seen */
static uint32_t g_sct_last_pkts=0, g_sct_last_noreply=0, g_sct_last_err=0;  /* last sct_replay_init tally */

/* ===================== operating-mode state (single source of truth) =========
 * WORK_MODE (SCT field 0x18) and the RF fork are written in several places; these globals record which mode is live,
 * for the status display and the safety interlocks. g_mode is set (through mon_set_mode) by the mode-establishing
 * commands (audio rx / voice dmr rx / voice dpmr rx / TX paths). Defined here because sct.inc.c is included early, so
 * every later unit can see them. */
enum { MODE_OFF=0, MODE_ANALOG, MODE_DMR, MODE_DPMR };
static uint8_t g_mode      = MODE_OFF;   /* current RX personality/config */
static volatile uint8_t g_tx_active = 0;          /* 1 while keyed (PA on) */
static uint8_t g_enc_on    = 0;          /* 1 = AES voice-encryption mode selected */
static uint8_t g_rx_carrier= 0;          /* last carrier decision (updated by carrier_now / react loops) */

/* Per-mode SCT settle times. The SCT ACKs a command in ~47 us but loads it in the background for hundreds of ms to over
 * 1.5 s, so some fields need a fixed wall-clock wait after the ACK, and how long depends on the
 * mode as well as the field.
 *
 *   ANALOG  Measured from timed captures of the stock sequence 2d01 -> 79 -> 1004 -> 1010 -> 0x70 x6 -> 1d/41/6c/1c...:
 *           0x2d 170 ms, 0x10=0x04 1575 ms (AMBE bank load), other 0x10 115 ms, 0x70 55 ms. Skipping them leaves the
 *           SCT never entering echo mode (silence). Always applied on the analog init walker.
 *           Note: that is the sequence g_dmr_canon replays, so these are stock's DMR entry timings too. Without the
 *           wait after 0x10=0x04 the six 12-byte EQ writes that follow go out in ~8 ms (stock: 1685.9 ms) and the SCT
 *           is completely silent at all six (RDY never low, 45 ms timeout); with stock's wait it answers in 83 us. The
 *           SCT is busy, not slow.
 *
 *   DMR     Empty by default, by measurement. The bank-load wait alone (`sct settle 2 10 d1575 04; sct settle on`)
 *           takes the unanswered writes from 4 to 0 but does not reach the air (deviation +0.36 %, inside a 10 %
 *           tolerance; syncs/calls/VLC unchanged; audio errors worse, 8.5 -> 21, n=2 each way) and costs 1.6 s of
 *           entry latency, so it stays off; reproduce with those two commands. It also clears the unanswered EQ
 *           writes as the cause of the deviation residual (~1101 Hz vs the 1449 Hz spec).
 *           Applying the analog set (0x2d/0x10/0x70) here is harmful: deviation 3056/3038 Hz on vs 1269/1291 Hz off,
 *           over-deviated >2x (n=2 each way). Stock's D878 TX entry sends its fields 0.7-1.2 ms apart.
 *           Note: that A/B never tested a mode-entry settle (there is no 0x1a row). The SCT fails to ACK the first four
 *           commands after 0x1a PROCESS_MODE=02 on a failing call, so a 0x1a settle is an open candidate; sweep it
 *           with `sct settle 2 1a <ms>`.
 *
 *   dPMR    Empty. dPMR is not in the stock firmware at all (it is this firmware's use of SCT personality 3), so there
 *           is no stock capture to learn from; it can only be filled by measurement (`sct settle 3 <fld> <ms>`). Do
 *           not copy the analog numbers into it: those are a different mode's load times.
 *
 * Rows match in order, so a value-specific row (VOCODER_SEL 0x04) must precede the field default.
 * ms=0 = no settle for that mode. Tune live: `sct settle <mode> <fld> <ms> [valHex]`. */

/* The field-policy table: one row per (field, value discriminator) holds every per-field policy: the per-mode
 * background-load settle, the ACK budget, redundant-write gate eligibility and the per-unit calibration substitution
 * (sct_canon_subst, voice.inc.c). The row is the answer to "what does field N do?".
 *
 * Rows are mutable and there are spares: `sct settle <mode> <fld> <ms>` is a live bench knob that can add a settle for
 * a field not listed here (the only way the dPMR column can be filled). A const table would remove that instrument.
 *
 * Note: 0x10 occupies two rows because its settle is value-discriminated (AMBE bank load vs any other VOCODER_SEL
 * write). Its gate/ack/subst columns are duplicated across both rows and must stay in step; every lookup takes the
 * first row matching the id, so row order is load-bearing.
 *
 * gate_slot is an eligibility marker only: `< SCT_GATE_N` means the field takes part in the redundant-write gate. The
 * gate's state is g_hws[].have + .known (engine.inc.c, hw_gate_redundant).
 *
 * Not gated, deliberately: 0x19 CARRIER_READY — stock sends it twice on purpose. */
#define SCT_SETTLE_MAX 6                 /* `sct settle` reports a per-mode row budget */
#define SCT_POL_MAX    16                /* 14 populated + 2 spare for runtime `sct settle` rows */
#define GATE_NONE      0xFFu
enum { SUB_NONE=0, SUB_MODCAL39, SUB_MODGAIN, SUB_SPKGAIN, SUB_MICGAIN, SUB_OFFSET7A,
       SUB_CFG3C, SUB_MISC6B, SUB_EQ70, SUB_VOCMODE };

static uint8_t g_sct_settle = 0;      /* master enable for the GATED (digital) lookup; analog is always on */
static struct {
    uint8_t  id;            /* SCT field id (payload byte 0) */
    uint8_t  val, vmatch;   /* settle value discriminator; vmatch=0 -> matches any value */
    uint8_t  type, len;     /* expected record TYPE / length for the subst guard (0 = don't care) */
    uint8_t  gate_slot;     /* < SCT_GATE_N = gated (eligibility only, see above); else GATE_NONE */
    uint8_t  subst;         /* SUB_* per-unit cal source */
    uint32_t ack_ms;        /* ACK budget in milliseconds; 0 = use the caller's wall-clock budget. Stock's dispatcher
                             * counts its timeout in passes of a 1 ms SysTick delay, and its own captures settle the
                             * unit: read as microseconds, a budget of 200 could not wait the 1.3-1580 ms stock waits
                             * for replies. The unit is in the name because these numbers read as microseconds make
                             * every explicit budget 1000x too short. */
    uint16_t settle_ms[4];  /* [MODE_OFF, MODE_ANALOG, MODE_DMR, MODE_DPMR] */
    const char *name;
} g_fieldpol[SCT_POL_MAX] = {
  /*  id    val vm  type len  gate       subst          ack_ms   OFF ANALOG DMR DPMR   name */
  { 0x10u,0x04u,1u, 0x00u, 0u, 2u,       SUB_NONE,        2500u, {0u,1575u,0u,0u}, "VOCODER_SEL=AMBE" },
  { 0x10u,0x00u,0u, 0x00u, 0u, 2u,       SUB_NONE,        2500u, {0u, 115u,0u,0u}, "VOCODER_SEL"      },
  { 0x18u,0x00u,0u, 0x00u, 0u, 1u,       SUB_NONE,         200u, {0u,   0u,0u,0u}, "WORK_MODE"        },
  { 0x1Au,0x00u,0u, 0x00u, 0u, 0u,       SUB_NONE,         200u, {0u,   0u,0u,0u}, "PROCESS_MODE"     },
  { 0x2Cu,0x00u,0u, 0x05u, 3u, GATE_NONE,SUB_MODGAIN,        0u, {0u,   0u,0u,0u}, "MOD_GAIN"         },
  { 0x2Du,0x00u,0u, 0x00u, 0u, 3u,       SUB_NONE,           0u, {0u, 170u,0u,0u}, "CODEC_SELECT"     },
  { 0x39u,0x00u,0u, 0x00u,13u, GATE_NONE,SUB_MODCAL39,       0u, {0u,   0u,0u,0u}, "MOD/DC cal"       },
  { 0x68u,0x00u,0u, 0x00u, 3u, GATE_NONE,SUB_MICGAIN,        0u, {0u,   0u,0u,0u}, "DIGI_MIC_GAIN"    },
  { 0x69u,0x00u,0u, 0x00u, 3u, GATE_NONE,SUB_SPKGAIN,        0u, {0u,   0u,0u,0u}, "DIGI_SPEAKER_GAIN"},
  /* every 0x02 record's vocoder option bits follow Audio > Vocoder (SUB_VOCMODE, voc_opt.h; Stock = unchanged) */
  { 0x02u,0x00u,0u, 0x00u, 2u, GATE_NONE,SUB_VOCMODE,        0u, {0u,   0u,0u,0u}, "VOCODER_CMODE"    },
  /* the six equaliser blocks follow the Enhance Sound profile in force (SUB_EQ70: g_eq_blk below) */
  { 0x70u,0x00u,0u, 0x00u,12u, GATE_NONE,SUB_EQ70,           0u, {0u,  55u,0u,0u}, "EQ coeff"         },
  /* DMR_OFFSET is per-unit (NAND 0x100). Substituting it here means every 0x7a emitter (canon esp_7a, rxs_off7a,
   * cv_off7a, g_sct_init's analog record, the HW_B_OFFSET converge) gets this radio's value from one builder; a frozen
   * literal carries another radio's calibration (`00 85 …` where one radio's cal gives `00 82 …`). The type/len guard
   * 0x05/9 matches the stock wire and every table here.
   * Not mode-split, unlike 0x39/0x2c: the stock firmware has exactly one 0x7a sender, with one caller, fed from one
   * shadow filled from one calibration block, which branches only on TX power level, never on analog vs digital. */
  { 0x7Au,0x00u,0u, 0x05u, 9u, GATE_NONE,SUB_OFFSET7A,       0u, {0u,   0u,0u,0u}, "DMR_OFFSET"       },
  /* The other two calibration-sourced fields, both from the same NAND 0x040 analog/deviation block (see
   * analog_cfg3c_fill / misc6b_fill, rf.inc.c). Like 0x7a they are not mode-split: one builder each in stock, fed from
   * one shadow, branching only on channel mode (0x3c's +0x28), never on analog vs digital. */
  { 0x3Cu,0x00u,0u, 0x00u,12u, GATE_NONE,SUB_CFG3C,          0u, {0u,   0u,0u,0u}, "ANALOG_CFG"       },
  { 0x6Bu,0x00u,0u, 0x00u,13u, GATE_NONE,SUB_MISC6B,         0u, {0u,   0u,0u,0u}, "MISC_GAIN"        },
};
/* First row whose id matches — the field-level columns (gate/ack/subst/type/len). */
static int sct_pol_idx(uint8_t fld){
    for(int i=0;i<SCT_POL_MAX;i++) if(g_fieldpol[i].name && g_fieldpol[i].id==fld) return i;
    return -1;
}

/* The stock "Enhance Sound" setting: four audio-equaliser profiles. SCT field 0x70 EQUALIZER_FILTER ("Set coefficients
 * for audio equalizer", CT3258 Packet Interface Table 1-5): a block is an index byte and five 16-bit words; stock
 * always sends six, 50 ms apart. Stock's loader branches on the setting Radio Set > Voice Func > "Enhance Sound" (also
 * a key function) into four sequences: 0 Normal, 1 Mic Enhance, 2 Indoor, 3 Outdoor (names from the stock string
 * table). Here it is the menu's Audio > Sound (SET_ENH_SOUND, a stored setting: settings_service -> enh_sound_set).
 *   INDEX BYTE: bits 3:0 = section 1 / 2 / 3; bit 5 and bit 4 = two one-bit fields stock sets per block (its code is a
 *               C bitfield: bic #0xf / adds n, bic #0x10 [adds #0x10], bic #0x20 [adds #0x20]). Every profile writes
 *               each section once with bit 5 clear and once with it set, so six blocks replace a whole profile and
 *               stock changes profile with no chip reset. Measured with an all-zero test block on the sender's encoded
 *               audio (-30.9 dB at index 0x31 against -7.4 ... -13.2 dB at 0x21 / 0x01 / 0x11 and the controls): bit 5
 *               set = the microphone path, bit 4 = enable (clear = the block is ignored). So Normal equalises nothing,
 *               Mic Enhance the microphone, Indoor the other path (the speaker, by elimination), Outdoor both. The
 *               tables remain stock's bytes.
 *   WORDS:      read as [a1 a2 b0 b1 b2] in Q14 they are stable biquads (the other order makes A2 unstable): A1 a
 *               rumble cut, A2 +4.9 dB around 150-200 Hz, A3 -2.5 dB at ~670 Hz, B2 -1.4 dB lows / +2.5 dB at 700 Hz,
 *               C2 +4.7 dB at 700 Hz. An interpretation, for documentation only.
 *   GATE:       check_enh_sound.py derives the four sequences from the stock image itself and requires these tables to
 *               match; check_dmr_entry.py holds profile 0 against the cold-entry capture.
 *   ONE IMAGE:  g_eq_blk is the six blocks of the profile in force, and every sender sends it: the DMR entry and a
 *               profile change point their steps at it (mode_dmr.inc.c EQ_STEPS), and the FM entry's capture
 *               (audio.inc.c g_sct_init, which carries stock's Normal literally) has each 0x70 record replaced by the
 *               image row for the same section and half at the one substitution point (SUB_EQ70 -> sct_canon_subst,
 *               voice.inc.c). So a DMR <-> FM switch cannot leave a profile loaded that the setting does not name.
 * Note: 0x70 is an audio equaliser (per the vendor's table and stock's setting), not a demodulator one. */
#define EQ_A1 0x84,0x5c,0x3b,0xe1,0x3f,0x62,0x84,0x57,0x3c,0x7b
#define EQ_A2 0x87,0xbd,0x39,0x79,0x42,0x67,0x87,0xe8,0x37,0x3e
#define EQ_A3 0x98,0x67,0x37,0xe6,0x3e,0xc2,0x98,0x57,0x39,0x13
#define EQ_B2 0x9c,0xc2,0x33,0x4c,0x41,0x0d,0x9b,0x8d,0x31,0x0b
#define EQ_C2 0x9c,0xc2,0x33,0x4c,0x45,0x0e,0x9d,0x6c,0x2e,0xe9
enum { EQS_A1 = 0, EQS_A2, EQS_A3, EQS_B2, EQS_C2 };
static const uint8_t g_eq_set[5][10] = { { EQ_A1 }, { EQ_A2 }, { EQ_A3 }, { EQ_B2 }, { EQ_C2 } };
/* ENH_SOUND_N and the value names (OPT_ENH) are menu.inc.c's — the option count there is the profile count here. A host
 * test that compiles this file without the menu (schedhost, wirehost) gets the count below; the assert
 * holds both to the table. */
#ifndef ENH_SOUND_N
#define ENH_SOUND_N 4u
#endif
_Static_assert(ENH_SOUND_N == 4u, "g_eq_prof below has exactly stock's four Enhance Sound profiles: a fifth option needs a fifth row");
static const uint8_t g_eq_prof[ENH_SOUND_N][6][2] = {     /* { index byte, coefficient set }, in stock's order */
    { {0x01,EQS_A1}, {0x21,EQS_A1}, {0x02,EQS_A2}, {0x22,EQS_A2}, {0x03,EQS_A3}, {0x23,EQS_A3} },   /* 0 Normal      */
    { {0x01,EQS_A1}, {0x31,EQS_A1}, {0x02,EQS_B2}, {0x32,EQS_B2}, {0x03,EQS_A3}, {0x33,EQS_A3} },   /* 1 Mic Enhance */
    { {0x11,EQS_A1}, {0x21,EQS_A1}, {0x12,EQS_A2}, {0x22,EQS_A2}, {0x13,EQS_A3}, {0x23,EQS_A3} },   /* 2 Indoor      */
    { {0x11,EQS_A1}, {0x31,EQS_A1}, {0x12,EQS_C2}, {0x32,EQS_A2}, {0x03,EQS_A3}, {0x33,EQS_A3} },   /* 3 Outdoor     */
};
#include "voc_opt.h"
static uint8_t  g_voc_opt = 0u;   /* Audio > Vocoder (SET_VOCODER, stored; 0 = Stock): voc_opt.h's value. `audio voc` */
static uint16_t g_voc_subs = 0u;   /* 0x02 records whose option bits the test value changed on their way out (proof the manipulation happened) */
static uint16_t g_enh_sends = 0, g_enh_bad = 0;   /* profile sends made to a live chip / their steps left unanswered or refused (`audio enh`) */
/* The profile a radio with no saved sound setting comes up in: Mic Enhance. A deliberate change from Normal, the first
 * of stock's four (stock's own factory value for the setting is not established: its loader was decoded, its saved
 * default was not). R-R2: the mechanism is stock's own profile, sent as stock sends it; the reason is a listening test;
 * measured on the encoded audio it sits 2-3 dB down below 1.6 kHz against Normal (n = 2 each); the way back is the menu
 * (Audio > Sound > Normal, saved). A saved value still wins: this changes no radio that already stores one.
 * check_enh_sound.py pins the value and requires the two initialisers below to follow it. */
#define ENH_SOUND_DEFAULT 1u       /* Mic Enhance (g_eq_prof row 1) */
static uint8_t g_enh_sound = ENH_SOUND_DEFAULT;   /* the Enhance Sound profile IN FORCE, 0..3 (Audio > Sound, SET_ENH_SOUND, prefs). ONE writer: enh_sound_set (mode_dmr.inc.c) */
/* the six blocks EQ_STEPS sends — { 0x70, index, ten coefficient bytes }. Initialised to the DEFAULT profile, so an arm
 * that runs before any eq_profile_fill() sends the profile the setting shows; check_enh_sound.py requires this
 * initialiser to equal g_eq_prof[ENH_SOUND_DEFAULT] expanded (a gated mirror of the table above — a static initialiser
 * cannot call the fill). */
static uint8_t g_eq_blk[6][12] = {
    { 0x70, 0x01, EQ_A1 }, { 0x70, 0x31, EQ_A1 }, { 0x70, 0x02, EQ_B2 },
    { 0x70, 0x32, EQ_B2 }, { 0x70, 0x03, EQ_A3 }, { 0x70, 0x33, EQ_A3 } };
static void eq_profile_fill(uint8_t p){
    if(p >= ENH_SOUND_N) p = 0u;
    for(int i = 0; i < 6; i++){
        g_eq_blk[i][0] = 0x70u; g_eq_blk[i][1] = g_eq_prof[p][i][0];
        memcpy(&g_eq_blk[i][2], g_eq_set[g_eq_prof[p][i][1]], 10u);
    }
}
/* the image row carrying the same section and bit-5 half as index byte `idx`. Every stock profile sends (section 1, 2,
 * 3) x (bit 5 clear, set) in that order — check_enh_sound.py holds the stock image to it — so the
 * pair is the row's key. */
static const uint8_t *eq_blk_for(uint8_t idx){
    uint8_t sec = (uint8_t)(idx & 0x0Fu);
    if(sec < 1u || sec > 3u) return 0;
    return g_eq_blk[(sec - 1u) * 2u + ((idx >> 5) & 1u)];
}

/* raw = no master-enable check. The analog init walker uses this: those times are proven there. */
/* dPMR follows DMR by default. dPMR is this firmware's own personality-3 mode with no stock counterpart, but it drives
 * the same SCT through the same mechanism, so DMR's timing is the starting point. It is an alias rather than a copy, so
 * dPMR tracks whatever DMR settles on. Give dPMR its own row (`sct settle 3 <fld> <ms>`) when a dPMR measurement says
 * it should differ; that write clears the alias for that field. */
static uint8_t g_settle_alias[4] = {0, 0, 0, MODE_DMR};   /* [MODE_DPMR] -> MODE_DMR */
static uint32_t sct_field_settle_ms_raw(uint8_t mode, uint8_t fld, uint8_t val)
{
    if(mode>3) return 0u;
    /* Match rule: the first row whose id matches, whose value discriminator agrees, and which actually has a settle in
     * this mode. A row with ms==0 for this mode is skipped and the search continues: it means "no settle here", not
     * "stop looking". */
    for(int i=0;i<SCT_POL_MAX;i++){
        if(!g_fieldpol[i].name) continue;
        if(g_fieldpol[i].id != fld) continue;
        if(g_fieldpol[i].vmatch && g_fieldpol[i].val != val) continue;
        if(!g_fieldpol[i].settle_ms[mode]) continue;
        return g_fieldpol[i].settle_ms[mode];
    }
    if(g_settle_alias[mode]) return sct_field_settle_ms_raw(g_settle_alias[mode], fld, val);  /* dPMR -> DMR */
    return 0u;
}
static uint32_t sct_field_settle_ms(uint8_t mode, uint8_t fld, uint8_t val)
{
    if(!g_sct_settle) return 0u;                    /* digital paths OFF by default — see above */
    return sct_field_settle_ms_raw(mode,fld,val);
}

static const char *mon_mode_name(uint8_t m){
    switch(m){ case MODE_ANALOG: return "ANALOG-FM"; case MODE_DMR: return "DMR";
               case MODE_DPMR: return "dPMR"; default: return "OFF"; }
}
/* The LIVE personality, for the menu's Chan Type row. A zero-arg wrapper rather than exporting
 * g_mode, so there stays exactly one reader of the variable outside this file. */
static int radio_mode_is_fm(void) { return g_mode == MODE_ANALOG; }   /* the menu's mode-aware rows (settings.inc.c) */
/* g_dmr_primed == 1: hw_dmr_entry() has run and the SCT is sitting on this DMR channel with the canon + per-unit
 * modulator config applied. Set only by hw_dmr_entry(); cleared by everything that can invalidate that state (mode
 * change, retune, SCT reboot), because a stale prime is the bare-carrier / burst-NAK-0x0f failure.
 * Note: no gate reads it: it is set, cleared and printed (`hw` status) only; the key path decides on
 * sct_in_dmr_valid(). Defined here (the earliest module that rf.inc.c, voice.inc.c and engine.inc.c all see) so every
 * invalidation site can clear it. */
static uint8_t g_dmr_primed  = 0u;
/* The call site of the outbound field, for the wire arbiter's caller tag. Set by the sct_send() macro just before the
 * call, so call sites need no edit. Direct callers of sct_field_send_m() leave the previous value, so a stale tag is
 * possible there; convert them to sct_send() or set these explicitly. */
static const char *_sct_caller_file = 0;
static uint16_t    _sct_caller_line = 0;
/* The trunk feeds the engine's shadow. These live in engine.inc.c (same TU, included later), hence the forward
 * declarations, as for hw_shadow_invalidate() below; sct_field_send_m_real() says why the shadow is fed where it is. */
static void hw_shadow_observe(uint8_t type, const uint8_t *f, uint32_t n);
static void hw_shadow_sync(uint8_t field, uint8_t val);   /* hw_run_seq's SEQ_SYNC (engine.inc.c) */
static int  hw_gate_redundant(uint8_t type, const uint8_t *f, uint32_t n);  /* the gate asks the one shadow */
static void hw_gate_forget(void);                                           /* after a trunk bypass */
static void hw_shadow_unknow(uint8_t field);                               /* a NAKed field is not held */
static void hw_raw_unknow(uint8_t type, const uint8_t *b, uint32_t n, uint8_t sure);   /* by record shape */
static void wire_epoch_reset(const char *why);   /* defined with the wire arbiter below (same TU) */
static int  wire_check(uint8_t type, const uint8_t *f, uint32_t n, const char *file, uint16_t line);
/* A mode change legitimately changes hw_sct_type() (DMR 0x05 / dPMR 0x03 / other 0x00), so the
 * arbiter's "first type wins" rule must start a new epoch here or it would report false conflicts. */
/* fwd — both defined in mode_dmr.inc.c (included later); tentative-definition idiom as in engine.inc.c. */
static uint8_t g_sct_in_dmr, g_mode_armed;
/* Leaving DMR ends both DMR claims. g_sct_in_dmr ("the SCT holds DMR config this lifetime") gates the pre-key entry
 * skip and the warm post-over re-arm (dmr_drv_rearm skips the channel front only while it is true). The product's mode
 * switch reboots the SCT (radio_mode_entry -> hw_dmr_entry / analog_rx_entry), so its generation guard catches that
 * path, but hw_enter_analog_rx loads the analog fields into the same lifetime, where a stale flag would lie. So both
 * are cleared at the one mode setter, not at each caller. */
static void mon_set_mode(uint8_t m){
    if(m!=g_mode){ g_dmr_primed=0u; wire_epoch_reset("mode change");
                   if(m!=MODE_DMR){ g_sct_in_dmr=0u; g_mode_armed=0u; } }
    g_mode=m; }   /* one setter so future hooks (display refresh, log) have a seam */

/* HPI atomicity: hpi_delay sets the nWR/nRD strobe width. It is called only from inside a cpsid-guarded byte strobe
 * (hpi_read_byte / hpi_wb_raw), so it must be a pure NOP spin, with no usb_cdc_poll: a USB poll mid-strobe (interrupts
 * on) stretches the strobe and corrupts the SCT byte. USB is serviced from SysTick in the gaps between the atomic
 * bytes, and by the callers' inter-frame usb_cdc_poll (hpi_poll_gap, below). The HPI strobe stays deterministic. */
static void hpi_delay(void){
    for(volatile uint32_t i=0;i<g_hpi_delay;i++) mon_nop();
}
/* Inter-transaction USB keepalive: call at safe points between whole HPI frames/bytes (never mid-strobe), so a long
 * bit-bang op (the 2 KB sct_boot blob) keeps the polled CDC alive even if SysTick alone lags.
 * Gated on g_io_usb, not g_usb_ready: USB is interrupt-serviced (usb_cdc.c), so this keepalive is a convenience for the
 * console only. It sits on the CHAN_D relay's critical path, and polling here whenever USB is ready halves the
 * delivered frames (282 -> 138). Do not widen it. */
/* the event trace drains here too: the existing keepalive, off the relay's critical path */
static inline void hpi_poll_gap(void){ if(g_io_usb){ usb_cdc_poll(); evt_drain(); iocap_drain(); } }
static void hpi_data_in(void){ GD_BSRR = 0xFF00u; GD_CRH = 0x88888888u; }  /* ODR(pull-up) BEFORE CRH(input) — stock order, no turnaround glitch */
static void hpi_data_out(void){ GD_BSRR = 0xFF00u << 16; GD_CRH = 0x33333333u; }   /* BSRR, not an ODR RMW: atomic */
static void hpi_ensure(void)
{
    if (g_hpi_ready) return;
    rcu_gpio_on(3);                                            /* GPIOD clock (IOPDEN) */
    { uint32_t pm = mon_irq_save();   /* GPIOD CRL is shared: masked. One write (not per-pin
                                       * gpio_cfg) so the strobes and RST change mode together */
      GD_CRL = (GD_CRL & ~((0xFu<<8)|(0xFu<<12)|(0xFu<<16)|(0xFu<<20)|(0xFu<<24)))
             | (CFG_OUT_PP<<8) | (CFG_OUT_PP<<12) | (CFG_OUT_PP<<16)  /* PD2/3/4 out PP */
             | (CFG_IN_PU<<20)                                        /* PD5 RDY -> input PU */
             | (CFG_OUT_PP<<24);                                      /* PD6 RST -> out PP */
      mon_irq_restore(pm); }
    GD_BSRR = HPI_CS|HPI_NWR|HPI_NRD|HPI_RST|HPI_RDY;          /* strobes idle high, reset released, PD5 PU */
    hpi_data_in();
    g_hpi_ready = 1;
}
/* (The bare PD6 pulse is not used: sct_reset_stock() below does the full stock PA8/PC6 strap + PD6 100/100/500 ms
 *  sequence.) */
/* A deadline, not a spin count: a spin's duration depends on code layout and -O level. 20 ms is the budget the original
 * 300000-pass spin gave (~8 cycles a pass at 120 MHz), now stated in time. Callers that need a different budget use
 * hpi_wait_ready_ms(). */
#define HPI_RDY_WAIT_US 20000u
static int hpi_wait_ready(void)                               /* poll PD5 low (data avail) */
{
    dwt_on();
    uint32_t t0 = DWT_CYCCNT;
    do { if(!(GD_IDR & HPI_RDY)) return 1; } while(!dwt_passed(t0, DWT_US(HPI_RDY_WAIT_US)));
    return !(GD_IDR & HPI_RDY);                                /* one last look at the deadline */
}
/* The same wait in milliseconds of real time, for flash operations: a bank erase takes seconds (the vendor allows 15 s,
 * InitFlash_Timeout), and looking for its ACK too early streams data into a still-erasing chip. RDY is sampled
 * continuously; USB and the IWDG are serviced once per ms, since callers may wait 20 s with the tick paused. */
static int hpi_wait_ready_ms(uint32_t ms)
{
    if(ms > 35000u) ms = 35000u;   /* ms*CYCLES_PER_MS and CYCCNT both wrap at ~35.79 s (rf_msdelay's clamp) */
    dwt_on();
    uint32_t t0 = DWT_CYCCNT, tick = t0, lim = ms * CYCLES_PER_MS;
    do {
        if(!(GD_IDR & HPI_RDY)) return 1;
        if(dwt_passed(tick, CYCLES_PER_MS)){ tick = DWT_CYCCNT; wdt_kick(); if(g_io_usb) usb_cdc_poll(); }
    } while(!dwt_passed(t0, lim));
    return !(GD_IDR & HPI_RDY);
}

/* The HPI tape: a byte-level bidirectional tap, below every parser.
 *
 * Every other observable filters, and one filter destroys: sct_send() calls sct_drain_empty(512) before every command
 * frame, reading and discarding whatever the SCT had pushed. That is right for reply correlation and fatal for push
 * observation: a loop sending 5-15 frames per cycle eats the SCT's reports before any counter sees them. sct_rd_frame()
 * returns 0 and drops a partial frame, gives up its magic scan after 96 bytes and caps len at 64; sct_cap_poll() runs
 * only from wait_key(), i.e. at an idle prompt, never during a blocking command, when the interesting traffic happens.
 *
 * So no other observable can distinguish "the SCT said nothing" from "it was thrown away". This tap sits inside
 * hpi_read_byte()/hpi_wb_raw(), the two primitives every path funnels through, so it records bytes that are later
 * discarded, mis-framed or unparsed. It is the g_hpicap outbound capture extended to both directions and timestamped,
 * so outbound writes and the SCT's pushes interleave on one timeline: "an echo vs a genuine
 * push" is a matter of record.
 *
 * Record: bits0-7 = byte, bit8 = dir (0 = IN from SCT, 1 = OUT to SCT), bits9-31 = delta
 * microseconds since the previous record, saturating at 0x7FFFFF (8.38 s). One word per byte. */
/* ────────────────────────────────────────────────────────────────────────────────────────────
 * GATE-ATTRIBUTION COUNTERS
 *
 * A gate that reports only its symptom (`sub-frames=0 phase=searching`) cannot say which term stopped it, and gets
 * misdiagnosed. One line, `blk: ambe=213 pm=0 priv=0`, names the blocking term.
 *
 * It also makes an A/B on a race affordable: at a 22 % VOID rate, scoring "did this call go VOID" needs ~25 healthy
 * calls per arm to separate 22 % from < 5 %; `ambe` large with `fired=0` identifies a blocked call individually, so 3-5
 * calls suffice.
 *
 * Self-checking: tried == fired + sum(blk) must hold. gate_dump() asserts it, so a counter set that does not balance
 * exposes a bug in the instrument rather than in the subsystem.
 *
 * Cheap on purpose: 12 B per gate, no ring, no timestamps (the timeline is another instrument's job).
 * ──────────────────────────────────────────────────────────────────────────────────────────── */
typedef struct { uint16_t tried, fired, blk[4]; } gate_t;

enum { GATE_RELAY = 0, GATE_N };                      /* add gates here as they are instrumented */
enum { GB_OFF = 0, GB_ALREADY, GB_AMBE, GB_PRIV };    /* term ids for GATE_RELAY */

static gate_t g_gate[GATE_N];
static const char *const g_gate_name[GATE_N] = { "relay" };
static const char *const g_gate_term[GATE_N][4] = { { "off", "already", "ambe", "priv" } };

#define GATE_TRY(g)     (g_gate[g].tried++)
#define GATE_FIRE(g)    (g_gate[g].fired++)
#define GATE_BLK(g,t)   (g_gate[g].blk[t]++)
#define GATE_RESET_ALL() do { for(unsigned _i=0;_i<GATE_N;_i++){ g_gate[_i].tried=0; g_gate[_i].fired=0; \
                              for(unsigned _j=0;_j<4;_j++) g_gate[_i].blk[_j]=0; } } while(0)

/* Structured, one line per gate. `bal=BAD` means the instrument is broken, not the subsystem. */
static void gate_dump(void)
{
    for(unsigned i = 0; i < GATE_N; i++){
        uint32_t sum = g_gate[i].fired;
        for(unsigned j = 0; j < 4; j++) sum += g_gate[i].blk[j];
        puts_("  gate "); puts_(g_gate_name[i]);
        puts_(" tried="); putdec(g_gate[i].tried);
        puts_(" fired="); putdec(g_gate[i].fired);
        for(unsigned j = 0; j < 4; j++){
            if(!g_gate_term[i][j]) continue;
            puts_(" "); puts_(g_gate_term[i][j]); puts_("=");
            putdec(g_gate[i].blk[j]);
        }
        puts_(sum == g_gate[i].tried ? " bal=ok\n" : " bal=BAD\n");
    }
}

/* SIZE: the linker caps RAM at 64 KB on purpose (one binary boots the 64 KB and 96 KB parts, gd32f303_app.ld), and .bss
 * must leave the 8 KB MSP/ISR stack floor below _estack (the deep crypto command trees run on MSP before the RTOS
 * starts). When .bss grows elsewhere, shrink this tape (or another .bss buffer), never the floor. One record per byte:
 * 2016 records is ~201 ten-byte frames, ~9 s of a pairing exchange's wire; one 1-2 s press is ~150-250 records.
 * `sct tape wrap` keeps the most recent TAPE_MAX bytes for longer runs. 2288 until 2026-12-06: 192 records (768 B) went to
 * the receive log (#145, ctl_burst_rx.inc.c). 2096 until 2026-12-07: 48 records (192 B) went to transport v2's receive
 * shelf and the pairing frames' airing counters (#146 S3, ctl_burst.inc.c / pair_wire.inc.c) — the link was 48 B short.
 * 2048 until 2026-12-10: 32 records (128 B) went to a net master's unsent hop-plan draft, g_bp_draft (108 B) and its
 * drafts-sent counter (#111, plan_edit.inc.c) — the link was 48 B short. */
#define TAPE_MAX 2016u
static uint32_t g_tape[TAPE_MAX];
static uint32_t g_tape_n = 0;          /* records written (stops at TAPE_MAX unless wrapping) */
static uint32_t g_tape_lost = 0;       /* bytes seen after the tape filled: a full tape is not a complete one */
static uint32_t g_tape_last = 0;       /* DWT stamp of the previous record */
static uint8_t  g_tape_on = 0;
static uint8_t  g_tape_wrap = 0;       /* 1 = keep the MOST RECENT TAPE_MAX bytes instead of the first */
/* Triggered arm: neither fill-once nor wrap can see the TX arm. `dmr2 tx` runs the RX-entry table and then tx_key's TX
 * arm, so a fill-once tape armed from the console is spent on the entry before the LC group (and a full tape then reads
 * as "no 0x43 burst on the wire", which looks like a finding); wrap keeps the last bytes, the un-key, so the call-open
 * is evicted by the voice relay. So the tape is armed but holds off recording until the transmitter's arm begins (the
 * same reason a capture patch on the stock firmware freezes its ring at tx_on). */
static uint8_t  g_tape_trig = 0;       /* 1 = armed for the TX arm (`sct tape key`); 2 = for an RX call's carrier (`sct tape rx`);
                                        * 3 = recording in wrap, freeze after the next DMR un-key (`sct tape unkey`);
                                        * 4 = the same, after the next bad receive (`sct tape rxbad`, #145) */

/* g_tape_last = now, as every other arm does: record 0 of a triggered tape has dt = 0, the time since the trigger. */
static void tape_trig_start(void){ g_tape_trig = 0; g_tape_n = 0; g_tape_lost = 0; g_tape_last = DWT_CYCCNT; g_tape_on = 1; }
/* Called from the keyed path at the instant the TX arm begins. No-op unless `sct tape key` armed it. */
static void tape_trig_fire(void){
    if(g_tape_trig != 1u) return;
    tape_trig_start();
}
/* The receive-side twin. Called from cd_new_event on the SCT's carrier event (0x0C), the first thing a receiver learns
 * of an incoming call, so a fill-once tape holds the call start: the LC header, the PI that should follow ~60 ms later,
 * the MCU's SLOT_FOUND reaction. That window says whether a missing PI was never delivered by the SCT or was delivered
 * and lost by the firmware. No-op unless `sct tape rx` armed it. */
static void tape_trig_fire_rx(void){
    if(g_tape_trig != 2u) return;
    tape_trig_start();
}
/* Fault-triggered freeze. An SCT boot downloads its firmware blob over this same wire (tens of KB), so across a mode
 * switch fill-once keeps only the start of the blob and wrap keeps only the recovery reload that follows a failure.
 * This mode records in wrap and, when the first SCT-class fault (E-02xx: field rejected / no bank / restart loop) is
 * noted, keeps TAPE_FAULT_TAIL more bytes and stops: the ring holds the lead-up and the immediate aftermath.
 * `sct tape fault` arms it. */
#define TAPE_FAULT_TAIL 400u
static uint16_t g_tape_fault_code;   /* tentative: DEFINED + latched in devcheck.inc.c (fault_note_at); host tests
                                      * that include this file without devcheck get this one */
static uint8_t  g_tape_ftrig = 0;      /* 1 = wrap + freeze TAPE_FAULT_TAIL bytes after the first E-02xx or unsolicited 17-01 */
static uint16_t g_tape_ftail = 0;      /* bytes recorded since that fault */
static uint16_t g_tape_frozen_by = 0;  /* the fault code that froze it (0 = not frozen) */
/* Arm the fault tape. One implementation: `sct tape fault` and boot (main.c, after the SCT boot load, before the RTOS)
 * both call it, so the tape is in place after every reflash or reboot without anyone arming it. Wrap mode costs a few
 * dozen cycles per HPI byte (vs ~336 per byte of strobe delay). The boot load itself is deliberately not taped: it is
 * timing-sensitive. */
static void tape_arm_fault(void){
    g_tape_trig=0; g_tape_wrap=1; g_tape_n=0; g_tape_lost=0; g_tape_last=DWT_CYCCNT;
    g_tape_fault_code=0; g_tape_ftail=0; g_tape_frozen_by=0; g_tape_ftrig=1; g_tape_on=1;
}
/* The un-key window: which side of the terminator an over's last relayed bursts were handed over on. Fill-once from the
 * arm (`key`) cannot reach the end of a 10 s over; plain `wrap` is overwritten by the RX service within seconds of it.
 * So: the fault tape's wrap + freeze with the un-key as the trigger. dmr_drv_tx_unkey() calls tape_note_unkey() after
 * its leave, and TAPE_FAULT_TAIL bytes later the ring stops, holding the last relays, the terminator, the hangover and
 * the leave. An SCT fault before that still freezes it, as in `fault` (the stat line says which).
 * `sct tape unkey` arms it. */
#define TAPE_UNKEY_MARK 0x0F0Fu        /* frozen_by for the un-key (not a fault code; cf. 0x0217 for an unsolicited 17-01) */
static void tape_note_unkey(void){
    if(g_tape_trig == 3u && g_tape_ftrig && !g_tape_fault_code) g_tape_fault_code = TAPE_UNKEY_MARK;
}
/* The bad receive (#145): the same wrap + freeze, triggered by the receive log on an over that ended with bursts but no
 * header (ctl_burst_rx.inc.c rxo_close_) or a pairing frame whose magic arrived and whose parse failed (pair_rx_frame) —
 * the two ways a joiner was seen losing the master's CONFIRMs and plan. The ring then holds that over's 0x77 deliveries,
 * their FrameProperty bytes, and what this firmware wrote to the SCT around them. `sct tape rxbad` arms it. */
#define TAPE_RXBAD_MARK 0x0F0Eu        /* frozen_by for a bad receive (not a fault code) */
static void tape_note_rxbad(void){
    if(g_tape_trig == 4u && g_tape_ftrig && !g_tape_fault_code) g_tape_fault_code = TAPE_RXBAD_MARK;
}
/* The reply lag, detected at its onset. In the desync's steady state the reply to command N is readable only after
 * command N+1 is written, so every echo wait times out holding an earlier command's echo, self-sustaining until a full
 * reload (which otherwise comes only 8+ s later, as a misleading E-0202 B0 "no bank"). The backlog can be deeper than
 * one (several stale `1a 6f 3e 02 01` in one burst), so a lag wait is a wait that saw not its own echo but the echo of
 * another recently sent command: one of the last 8 fields sent. An unsolicited report such as an RX call's 0x77 is not
 * one, so a call cannot trip it, and CHAN_D 01, ACK 17, ready-for-next 43 and NEW_EVENT 1b are not echoes. The third
 * lag wait in a row raises E-0203 C0 once and requests stock's full reload (g_sct_rpt_reload -> boot_arm_service, which
 * acts only when quiet: no TX, no RX call, no console command); the boot-armed fault tape freezes on it, so its ring
 * holds the lead-up. `sct rdystat` counts lag waits. */
static uint8_t  g_sct_sent_fid[8], g_sct_sent_w, g_lag_run, g_lag_saw;
static uint32_t g_sct_lag_waits;
static volatile uint8_t g_sct_rpt_reload;   /* tentative: defined with the self-report requests below */
static int sct_lag_fid(uint8_t f){        /* an echo of a command we sent recently — not an unsolicited report */
    if(f == 0x01u || f == 0x17u || f == 0x43u || f == 0x1bu) return 0;
    for(unsigned i = 0; i < 8u; i++) if(g_sct_sent_fid[i] == f) return 1;
    return 0;
}
static void sct_lag_note(int own, int saw_other){
    if(own || !saw_other){ g_lag_run = 0u; return; }
    g_sct_lag_waits++;
    if(++g_lag_run == 3u){ fault_note(E_SCT_READ, 0xC0u, g_sct_out_fid, 0u); g_sct_rpt_reload = 1u; }
    if(g_lag_run > 3u) g_lag_run = 4u;
}
static inline void tape_put(uint8_t b, uint8_t dir)
{
    if(!g_tape_on) return;
    if(g_tape_ftrig && g_tape_fault_code && ++g_tape_ftail > TAPE_FAULT_TAIL){
        g_tape_on = 0; g_tape_ftrig = 0; g_tape_trig = 0; g_tape_frozen_by = g_tape_fault_code; return;   /* frozen */
    }
    uint32_t now = DWT_CYCCNT;
    uint32_t dt  = (now - g_tape_last) / (CYCLES_PER_MS/1000u);   /* -> microseconds */
    g_tape_last = now;
    if(dt > 0x7FFFFFu) dt = 0x7FFFFFu;
    if(g_tape_n >= TAPE_MAX){
        if(!g_tape_wrap){ g_tape_lost++; return; }
        g_tape_n = 0;                                             /* wrap: keep the newest window */
        g_tape_lost++;
    }
    g_tape[g_tape_n++] = (dt << 9) | ((uint32_t)(dir & 1u) << 8) | b;
}

/* ══ .noinit HPI capture ring: survives a reset, so the boot arm can be seen ═══════════
 * `sct tape` lives in .bss and is wiped by the reset that starts the boot arm, so the boot arm's ~25 sends can only be
 * observed here. This ring lives in .noinit (between _ebss and _end, escaping both .bss zeroing and stack painting,
 * like the persistent fault log), so it is intact when the console comes up.
 *
 * Fill-once, not wrap: the interesting bytes are the earliest. On overflow it disarms rather than overwriting, so a
 * boot capture cannot be scrolled away by ordinary traffic afterwards.
 *
 * Dump format is byte-identical to `sct tape dump` (`idx dt_us dir hexbyte`), so one decoder reads both.
 * Tapped in hpi_read_byte()/hpi_wb_raw(), the two primitives every HPI path must funnel through. */
#define HRING_MAGIC 0x48524E37u        /* 'HRN7': bump on any layout change */
#define HRING_N     942                /* 8 B/rec = ~7.5 KB. Sized so .bss stays above the 8 KB MSP floor: when .bss
                                        * grows elsewhere, shrink this, never the floor (16 records = 128 B). */
/* dt = us since the previous record; n = repeats (markers only). dt is 32-bit: a 16-bit dt saturates at 65535 us and
 * cannot tell a 70 ms reply from a 200 ms timeout, the two cases worth distinguishing. 8 bytes/record. */
typedef struct { uint32_t dt; uint8_t dir; uint8_t b; uint16_t n; } hring_rec;
static struct {
    uint32_t magic; uint16_t w; uint16_t boot; uint8_t armed; uint8_t full;
    uint16_t lost; uint32_t last_cyc;
    hring_rec r[HRING_N];
} g_hring __attribute__((section(".noinit"), used));

static void hring_init(void){
    if(g_hring.magic != HRING_MAGIC){          /* cold RAM: start clean */
        for(unsigned i = 0; i < sizeof g_hring; i++) ((uint8_t*)&g_hring)[i] = 0;
        g_hring.magic = HRING_MAGIC;
    }
    g_hring.w = 0; g_hring.full = 0; g_hring.lost = 0;
    g_hring.boot++;
    g_hring.last_cyc = DWT_CYCCNT;
    g_hring.armed = 1;                         /* arm at boot: that is the purpose */
}

/* Re-arm after the SCT blob. audio_boot_seq() streams the ~2 KB SCT firmware blob over this same HPI, so a fill-once
 * ring armed only in main() fills with blob bytes and is disarmed before the boot arm runs. hring_init runs early
 * (magic, boot counter); this re-arms after the blob and before the deferred arm. */
static void hring_rearm(void){
    if(g_hring.magic != HRING_MAGIC) return;
    g_hring.w = 0; g_hring.full = 0; g_hring.lost = 0;
    g_hring.last_cyc = DWT_CYCCNT;
    g_hring.armed = 1;
}

/* Arm-on-echo. `sct ring echo` sets g_hring.armed = 2 (waiting); the next sct_wait_field_echo() entry re-arms it, so
 * the records start at the echo wait (the one runtime caller of hpi_wait_ready_ms()).
 * Pass mode: during the wait RDY sits asserted over a dry FIFO and each pass reads `42 41` x3 and stale-aborts (~146
 * times in ~7 ms), which fills a byte ring long before a VOCODER_SEL echo lands (~107 ms). So an echo
 * capture records passes, not bytes, and identical consecutive markers are run-length folded into rec.n, so a 2.5 s
 * wait fits. armed = 3..6 drops inbound 'I' bytes: 4 = waiting for a pass's first byte, 5 = it was the magic 0x84,
 * 6 = it was not. Outbound bytes become one folded 'o' marker (b=0, n=bytes), so a reset's ~996-byte boot blob does
 * not fill the ring.
 * Markers (dir != 'I'/'O'):
 *   E = echo-wait entry (b = field)               H/M = echo hit/miss (b = last value)
 *   p = one pass (b: 0x80 RDY was HIGH at entry = an edge was waited for, 0x40 the wait timed out, 0x20 a stale-word
 *       abort, 0x10 the pass's first byte was 0x84, 0x0f frames read)
 *   F = frame read in the wait (b = field id)     R = sct_reset_stock (b = gen)     U = unsolicited 17-01
 *   w = wait returned ready (byte mode only)      T = context (hring_note_ctx)      f = outbound frame's first field */
static inline void hring_note(uint8_t dir, uint8_t b){
    uint8_t a = g_hring.armed;
    if(a != 1u && (a < 3u || a > 6u)) return;   /* 0 = off, 1 = bytes, 2 = waiting for the next echo wait, 3..6 = passes */
    if(dir == 'I' && a != 1u){ if(a == 4u) g_hring.armed = (b == 0x84u) ? 5u : 6u; return; }
    if(dir == 'O' && a != 1u){ dir = 'o'; b = 0; }   /* pass mode: count outbound bytes, do not store them */
    uint32_t now = DWT_CYCCNT;
    /* fold a repeated marker. Byte mode folds markers too (never 'I'/'O' bytes): repeated 'p' (poll pass) markers would
     * otherwise fill the ring (613 of 942 records) before the boot's SCT config is recorded. Every byte is still
     * stored; only identical consecutive markers fold. */
    if(g_hring.w && (a != 1u || (dir != 'I' && dir != 'O'))){
        hring_rec *p = &g_hring.r[g_hring.w - 1u];
        if(p->dir == dir && p->b == b && p->n != 0xffffu){ p->n++; return; }
    }
    if(g_hring.w >= HRING_N){ g_hring.full = 1; g_hring.armed = 0; return; }   /* fill-once */
    uint32_t d = (now - g_hring.last_cyc) / (CYCLES_PER_MS / 1000u ? CYCLES_PER_MS / 1000u : 1u);
    g_hring.last_cyc = now;
    hring_rec *e = &g_hring.r[g_hring.w++];
    e->dt = d;
    e->dir = dir; e->b = b; e->n = 1;
}

/* Who is on the bus: a 'T' marker, b = 0x80|exception number when in an ISR, else the RTOS thread index (k_tcbs order:
 * 0 console, 1 service, 2 idle; 0x7f = before the scheduler). Pass mode only. It names the context of bytes sent with
 * no inbound frame before them (e.g. into a VOCODER_SEL load wait). */
static inline void hring_note_ctx(void){
    uint8_t a = g_hring.armed;
    if(a < 3u || a > 6u) return;
#if defined(MON_HOST_BUILD)
    hring_note('T', 0x7fu);                   /* host: no kernel, no exception state */
#else
    uint32_t ipsr; __asm__ volatile("mrs %0, ipsr" : "=r"(ipsr));
    hring_note('T', (ipsr & 0x1ffu) ? (uint8_t)(0x80u | (ipsr & 0x7fu))
                                   : (k_current ? (uint8_t)(k_current - k_tcbs) : 0x7fu));
#endif
}

/* The stock D878's read: one CS pulse per byte. CS low -> nRD low -> the strobe delay -> data dir to input ->
 * b = IDR>>8 -> nRD high -> CS high. Holding CS low across a whole frame and toggling only nRD (the 868's write-buffer
 * shape) reads past a half-written frame: 27 payload bytes of a CHAN_D frame of which the SCT had written only its
 * 8-byte header (PD5 stayed asserted, the data register repeated the last word, `01 1b`), and every later reply was old
 * FIFO content until a full reload. Writes differ: the stock frame writer holds CS once per frame. The callers' own CS
 * asserts around reads are redundant (harmless: every write path asserts CS itself before writing; none reads then
 * writes in one CS window). Checked by check_burst_route.py (rule 10).
 * Atomic strobe: IRQs are masked across it so nothing stretches nRD or samples GD_IDR at the wrong instant. */
static uint8_t hpi_read_byte(void)
{
    uint32_t _pm = mon_irq_save();
    GD_BRR  = HPI_CS;                                          /* CS low (PD2)                */
    GD_BRR  = HPI_NRD;  hpi_delay();                           /* nRD low, then the strobe delay */
    hpi_data_in();                                             /* ODR |= 0xff00, CRH = input: after nRD low, as stock */
    uint8_t b = (uint8_t)(GD_IDR >> 8);
    GD_BSRR = HPI_NRD;                                         /* nRD high */
    GD_BSRR = HPI_CS;                                          /* CS high: one CS pulse per byte */
    mon_irq_restore(_pm);
    tape_put(b, 0);                                            /* tape outside the strobe (never stretch nRD) */
    hring_note('I', b);
    return b;
}
/* Frame-synchronized SCT reply read. Every SCT reply is framed: magic 84 A9 61 | len_hi len_lo | type | <len field
 * bytes> | even-pad. These primitives sync to the magic and read whole frames, and sct_send drains stale frames before
 * sending so the reply correlates to that command (a read of an unaligned window of the byte stream never correlates a
 * reply to its command, and makes every ACK/NAK read stale). */
#define SCT_M0 0x84u
#define SCT_M1 0xA9u
#define SCT_M2 0x61u

/* RDY lies when the FIFO empties: read whole frames only.
 *
 * Measured on the tape, with no counter-example: when the SCT's FIFO runs dry, RDY (PD5) does not go high. The data
 * register keeps presenting the last 16-bit word, and any loop shaped `while(!(GD_IDR & HPI_RDY)) read()` re-reads that
 * word until its guard expires: ~192 times per frame, 78.8 % of all inbound bytes on a live run:
 *     frame@1122 [1b 0c] -> tail word 1b 0c x192      frame@730 [19 00] -> tail 19 00 x192
 * Every repeat was exactly the preceding frame's last word. Real inter-event gaps were ~101 ms; every phantom byte
 * followed at +3 us, i.e. back-to-back bit-bang reads. So RDY-low is not proof that a byte exists and can never be the
 * loop condition: one stale `1b 00` word, re-read, counts as 371 NEW_EVENTs.
 *
 * The discipline: only frame structure proves a byte is real. A frame is 84 A9 61 | len_hi len_lo | TYPE | <len field
 * bytes> | pad-to-even (len counts field bytes only, not type). So: read exactly 6+len(+pad) bytes, then require the
 * next frame to start with the magic. Anything else means the FIFO is dry: stop, do not keep reading. Two independent
 * stops, because one alone can be fooled:
 *   (1) stale-word detector: a 2-byte value repeating with no magic is the signature above.
 *   (2) bounded resync: SCT_RESYNC_MAX bytes, not a free 96-byte scan.
 * g_sct_stale_aborts counts stops of kind (1), so the guard is itself observable (`sct rdystat`). */
#define SCT_RESYNC_MAX  24   /* max bytes to skip hunting a magic; a frame-aligned reader needs ~0 */
#define SCT_STALE_REPS   3   /* 3 identical consecutive 16-bit words with no magic => FIFO is dry */
static uint32_t g_sct_stale_aborts = 0;   /* stale-word stops */
/* The stale-word rule, once: every HPI reader that hunts a magic uses this, including the CHAN_D reader's header hunt
 * (voice.inc.c chan_d_recv_raw). After a PD6 reset the SCT holds PD5 asserted and the data register presents a stale
 * `17 00` forever; a hunt without this stop burns its whole 600-byte scan budget on it every service tick (~600 kB in
 * 20 s). Push each byte; 1 = the FIFO is dry. */
typedef struct { uint8_t h[4]; uint8_t nh, reps; } hpi_stale_t;
static inline int hpi_stale_push(hpi_stale_t *s, uint8_t b){
    s->h[3]=s->h[2]; s->h[2]=s->h[1]; s->h[1]=s->h[0]; s->h[0]=b;
    if(s->nh<4) s->nh++;
    if(s->nh==4 && s->h[0]==s->h[2] && s->h[1]==s->h[3]) s->reps++; else s->reps=0;
    return s->reps >= SCT_STALE_REPS;
}
/* HPI frames moved by a thread that does not own g_bus. A frame sent, or a reply drained, without g_bus while another
 * thread holds the bus mid-arm can land inside the ~1.5 s AMBE load (after which the SCT goes silent for good) or read
 * replies meant for that thread's echo wait (e.g. tone_poll() sending LOCAL_TONE 0x1f from the console's idle loop).
 * The compiler cannot see this class of bug, so it is counted at the two chokepoints every frame passes (sct_send's
 * frame writer, sct_rd_frame): once the kernel runs, g_bus must be held by the current thread. ctx = thread index (0
 * console, 1 service, 2 idle), fld = field (0xfe = a read). Read by `dmr2 stat` (bus-unowned=) and `sct rdystat`.
 * Anything but 0 is a bug, not noise. */
static uint32_t g_hpi_unowned = 0;
static uint8_t  g_hpi_unowned_ctx = 0xffu, g_hpi_unowned_fld = 0xffu;
/* Who moved the unowned frame: the first unowned frame after a clear snapshots the Thumb return addresses on its stack
 * (odd words inside the app image); `sct rdystat` prints them; map with arm-none-eabi-addr2line -f -e monitor.elf.
 * Bounded: stops at _estack and after HPI_TRACE_N hits. Costs nothing unless the check has already fired. */
#define HPI_TRACE_N 12u
static uint32_t g_hpi_unowned_trace[HPI_TRACE_N];
#if !defined(MON_HOST_BUILD)
extern uint32_t _estack;
static void __attribute__((noinline)) hpi_owner_trace(void){
    uint32_t *sp; __asm__ volatile("mov %0, sp" : "=r"(sp));
    unsigned n = 0;
    for(unsigned i = 0; i < 512u && n < HPI_TRACE_N && (sp + i) < &_estack; i++){
        uint32_t w = sp[i];
        /* a code address = an odd word inside the image */
        if((w & 1u) && w >= 0x08004000u && w < (uint32_t)_eflash_image) g_hpi_unowned_trace[n++] = w;
    }
    while(n < HPI_TRACE_N) g_hpi_unowned_trace[n++] = 0u;
}
#endif
static inline void hpi_owner_check(uint8_t fld){
#if !defined(MON_HOST_BUILD)
    if(k_started && g_bus.owner != k_current){
        if(!g_hpi_unowned) hpi_owner_trace();              /* the first one after a clear */
        g_hpi_unowned++; g_hpi_unowned_fld = fld;
        g_hpi_unowned_ctx = k_current ? (uint8_t)(k_current - k_tcbs) : 0x7fu;
    }
#else
    (void)fld;
#endif
}
static uint32_t g_sct_frames_rd    = 0;   /* whole frames successfully read */
static uint32_t g_sct_predrain_frames = 0;/* real frames discarded by sct_send's correlation drain */

/* `sct gap <us>`: minimum spacing between outbound HPI frames. Default 0 = off.
 * Stock paces its outbound frames 1.0-5.8 ms apart (floor 1.010 ms, p50 5.79 ms; both radios in DMR receive idle); this
 * firmware sends them back-to-back at 22-26 us. It is not busier (0.60-0.65x stock's frame rate); it compresses a whole
 * cycle into one burst and then idles, a ~46x difference at the floor from identical digital content.
 * Note: an instrument for an A/B against the VOID rate, not a fix; default off. If spacing does not move VOID, the
 * burst structure is exonerated and this stays off. */
/* Phase gate. Spacing every outbound frame breaks call entry (at 1000 us the call collapsed to the short regime 4/6,
 * control 0/5; at 200 us 1/2, the waits concentrated in entry): entry cannot absorb the delay. The relay is what
 * produces the on-air signal, so the gap can be gated to the relay phase, leaving entry back-to-back. g_sct_in_relay is
 * set by hw_dmr_tx_relay around its timed loop (engine.inc.c). */
static uint8_t  g_sct_gap_relay = 0;       /* 1 = apply the gap ONLY during the voice relay */
static uint8_t  g_sct_in_relay  = 0;       /* set by the relay loop; cleared before teardown */
static uint32_t g_sct_gap_us   = 0;
static uint32_t g_sct_gap_last = 0;        /* DWT stamp of the previous frame's CS deassert */
static uint32_t g_sct_gap_waits = 0;       /* how often we actually had to wait (0 => gap never binds) */

/* Read ONE whole frame. Returns 1 and fills *type + fld[*fldlen] (capped at fldmax), else 0 and
 * consumes nothing further. Never free-runs on RDY. */
/* The read settle. A dry-FIFO over-read at a moment the SCT is still writing a frame (27 bytes read past a half-written
 * CHAN_D frame: the header, then the last word repeated; or `84 a9` read twice, the second time from an empty FIFO)
 * leaves the FIFO replaying old ring content (earlier echoes, a long-past version reply) until a full reload. PD5 stays
 * asserted while the SCT is mid-frame, and these readers read within microseconds of it, whereas stock's reader runs
 * from its task loop, i.e. after the frame is written. So both frame readers (this one, chan_d_recv_raw) wait
 * HPI_RD_SETTLE_US once PD5 asserts before the first byte. The 1 ms un-key pace (DMR_UNKEY_POLL_US) is the same idea in
 * one loop. Note: a hypothesis under test, not a proven cause. */
#define HPI_RD_SETTLE_US 200u
static int sct_rd_frame(uint8_t *type, uint8_t *fld, int fldmax, int *fldlen){
    hpi_owner_check(0xfeu);                                    /* reads must own the bus too */
    if(!(GD_IDR & HPI_RDY)) dwt_delay_us(HPI_RD_SETTLE_US);    /* let the SCT finish writing the frame */
    int m=0, scanned=0;
    hpi_stale_t st = {{0,0,0,0},0,0};                          /* detector (1): hpi_stale_push */
    while(scanned < SCT_RESYNC_MAX){
        if(GD_IDR & HPI_RDY) return 0;                         /* RDY high = definitely nothing */
        uint8_t b=hpi_read_byte(); scanned++;
        if      (m==2 && b==SCT_M2){ m=3; break; }             /* magic complete -> frame-aligned */
        else if (m==1 && b==SCT_M1)  m=2;
        else if (b==SCT_M0)          m=1;
        else                         m=0;
        /* (1) Stale-word detector. The HPI is 16-bit, so a dry FIFO repeats a 2-byte word: compare the newest byte pair
         * against the one before it. `1b 0c 1b 0c ...` and a run of `00 00 ...` (the measured empty patterns) both trip
         * this within ~6 bytes. A completed magic breaks out above first, so a real frame start can never be mistaken
         * for a stale word. */
        if(hpi_stale_push(&st, b)){ g_sct_stale_aborts++; return 0; }
    }
    if(m!=3) return 0;                                         /* no magic within the bounded resync */
    if(GD_IDR & HPI_RDY) return 0;
    uint8_t len_hi = hpi_read_byte();                          /* len_hi (frames are small: 0) */
    if(GD_IDR & HPI_RDY) return 0;
    int len = hpi_read_byte();                                 /* len_lo = FIELD byte count */
    if(len>64) len=64;                                         /* sanity cap vs a corrupt length */
    if(GD_IDR & HPI_RDY) return 0;
    *type = hpi_read_byte();
    *fldlen = len;
    for(int i=0;i<len;i++){ if(GD_IDR & HPI_RDY){ *fldlen=i; break; } uint8_t b=hpi_read_byte(); if(i<fldmax) fld[i]=b; }
    /* Clamp *fldlen to fldmax. The loop stores at most fldmax bytes, but len can be up to 64, so an unclamped *fldlen
     * makes a caller that indexes fld with it over-read past the buffer (e.g. rfl[16] then rfl[rlen-1] at the WFLASH
     * ACK read). The extra bytes are still consumed off the bus; only the reported length is capped. */
    if(*fldlen > fldmax) *fldlen = fldmax;
    if(((6+len)&1) && !(GD_IDR & HPI_RDY)) (void)hpi_read_byte();  /* even pad */
    g_sct_frames_rd++;
    /* IOCAP inbound, in stock's t_hpi format. *fldlen, not len: a frame cut short by RDY going high is recorded as the
     * bytes that actually arrived; the declared length would manufacture payload that was never on the bus. fld is
     * capped at fldmax by the loop above, so pass the smaller. */
    {   uint32_t got = (uint32_t)(*fldlen < fldmax ? *fldlen : fldmax);
        iocap_note_hpi_rx(len_hi, (uint8_t)len, *type, fld, got);   }
    return 1;
}
/* Frame-bounded drain: discards whole frames until the FIFO is dry (no magic / stale word) or maxframes is hit, and
 * returns the number of frames discarded. (A byte-counting drain, `while(!(GD_IDR & HPI_RDY) && n<guard) read()`, is
 * ~99 % stale-word noise.) */
/* The pre-send drain. sct_send_raw drains before every outbound frame whenever RDY says the SCT has data. During a
 * keyed call the SCT streams CHAN_D continuously, so that is true for most writes, and a drain that discards loses
 * deliveries and requests alike (17 % of everything the SCT produced on a keyed AES call: 23 of 135 frames). So, as in
 * sct_wait_drain_f, the FIFO is still emptied (stale frames must not correlate to the next command's reply), but field
 * 0x01 is parked in the stash instead of thrown away, so chan_d_recv still gets it. `sct cdstash 0` turns the stash
 * off for both readers.
 * Note: cdstash_push is defined further down with the stash itself; forward-declared here. */
static void cdstash_push(const uint8_t *f, int len);
/* An inbound 0x43 is not a received burst: it is the SCT asking for the next one. In the stock D878 an inbound 0x43
 * with TYPE 0x20 sets a ready-for-next status bit and nothing else (no copy, no ring), and the event dispatcher answers
 * that bit by sending the next queued TX burst. So `20 43` is the ready-for-next of the SCT-paced transmitter (the SCT
 * paces the MCU with `84 a9 61 00 01 20 43`). A received burst of any non-voice kind (LC header, PI, terminator, CSBK,
 * data header, data block) comes up as field 0x77 / TYPE 0x30 and lands in lc77_note() below, which feeds the control
 * stash through ctlb_rx_route77(). What remains of 0x43 inbound is a count, so a bench can see the SCT pacing a train
 * (`ctl stat`: sct-rdy43=). ctlb_rx_route77 is defined in ctl_burst_rx.inc.c, which the amalgamation includes after
 * this file (as for cd_note below). */
static void ctlb_rx_route77(const uint8_t *b, int n);
/* the receive log (#145, ctl_burst_rx.inc.c): the air is active — an 0x77 burst before any filter, a slot refusal, a carrier
 * event (cd_new_event, voice.inc.c). Defined after this file, as ctlb_rx_route77 is. */
#include "rxolog.h"   /* its event classes */
static void rxo_touch(uint8_t what);
/* Ready-for-next is TYPE 0x20 only, as in stock: stock sets the ready-for-next bit for an inbound field 0x43 with TYPE
 * 0x20 and for no other TYPE (every TYPE bumps its frame count, nothing more). Counting every TYPE would let the
 * terminator wait (and `hw txlast`'s "taken") accept the SCT refusing the terminator (`05 43 05`, sent to an SCT
 * already out of TX) as the SCT taking it. Same rule as dmr_wait_slot_tick (`len==1 && type==0x20`). The other TYPEs
 * are counted separately (`ctl stat`: sct-in43-other=), so a refusal is seen, not binned. Checked by
 * check_burst_route.py (rule 1c). */
static uint32_t g_sct_rdy43 = 0;      /* inbound 20 43 frames seen by any reader (the TX ready-for-next) */
static uint32_t g_sct_in43_other = 0; /* inbound field-0x43 frames of any OTHER TYPE (e.g. 05 43 05, a refusal) */
static inline void sct_note_rdy43(uint8_t type){
#ifndef RDY43_FAULT_TYPE_BLIND           /* fault injection (R-C3): count any TYPE as ready-for-next; schedhost fails */
    if(type == 0x20u) g_sct_rdy43++; else g_sct_in43_other++;
#else
    (void)type; g_sct_rdy43++;
#endif
}
/* The SCT's "message to far end complete", stock's TX-exit trigger. Stock leaves TX on the second pass of its TX exit,
 * which its event dispatcher runs once the reply parser has latched field 0x17 in a frame whose TYPE is not 0x40, with
 * code 0x0a: the SCT reporting on itself ("message to far end completion indication", CT3258 Table 1-20), never its
 * reply to a command (a TYPE 0x40 17 0a is a benign ACK and is not it). Counted here for the un-key's wait
 * (dmr_tx_wait_complete, mode_dmr.inc.c). Pure: schedhost proves both TYPEs. */
static uint32_t g_sct_txdone = 0;     /* inbound 17 0a self-reports (TYPE != 0x40) seen by any reader */
static inline int sct_17_is_txdone(uint8_t type, uint8_t code){
#ifndef TXDONE_FAULT_ANY_TYPE            /* fault injection (R-C3): a 0x40 reply counts too; schedhost fails */
    return type != 0x40u && code == 0x0Au;
#else
    (void)type; return code == 0x0Au;
#endif
}
/* How many of a frame's body bytes are its head (field id, payload[0]): never more than LEN16. Reading both for every
 * frame makes a LEN16=1 frame (`20 43`, the ready-for-next itself) give up its pad as "payload[0]", and the pad read
 * after it is the next frame's 0x84: that frame is lost. Pure: schedhost proves it. */
static inline uint16_t hpi_body_head_n(uint16_t blen){
#ifdef HPI_HEAD_FAULT_TWO                /* fault injection (R-C3): always two (the over-read); schedhost fails */
    (void)blen; return 2u;
#else
    return blen < 2u ? blen : 2u;
#endif
}

static void sct_inbound_ctrl(uint8_t type, const uint8_t *f, int len);  /* defined below */
static void cd_new_event(uint8_t code);   /* the one NEW_EVENT route: voice.inc.c (owns the event state) */
/* Field 0x17, classified as stock does. TYPE 0x40 = the reply to a command sent: 00 accepted; 01/0A benign; anything
 * else a rejection. Any other TYPE = the SCT reporting on itself: 01/0C/0D/0E -> full reset + reload, 06 -> soft
 * re-arm (WORK_MODE 0 + converge RX idle), the rest informational. Pure: schedhost proves it. */
typedef enum { S17_ACK_OK, S17_ACK_INFO, S17_ACK_NAK, S17_RPT_RELOAD, S17_RPT_REARM, S17_RPT_INFO } s17_act;
static s17_act sct_17_classify(uint8_t type, uint8_t code){
    if(type == 0x40u)
        return code == 0u ? S17_ACK_OK : (code == 0x01u || code == 0x0Au) ? S17_ACK_INFO : S17_ACK_NAK;
    if(code == 0x01u || code == 0x0Cu || code == 0x0Du || code == 0x0Eu) return S17_RPT_RELOAD;
    if(code == 0x06u) return S17_RPT_REARM;
    return S17_RPT_INFO;
}
/* requests raised by an SCT self-report, carried out by the RX service (mode_dmr.inc.c boot_arm_service) */
static volatile uint8_t g_sct_rpt_reload = 0u, g_sct_rpt_rearm = 0u;
static uint32_t g_sct_rpt_reload_n = 0, g_sct_rpt_rearm_n = 0;   /* reports received (dmr2 stat: sct-rpt=) */
static uint32_t g_sct_rpt_reloads = 0, g_sct_rpt_rearms = 0;     /* ...and acted on */
static void cd_note(uint8_t fid, uint8_t len);   /* defined in voice.inc.c (same TU): the echo wait must
                                                  * timeline what it consumes, see below */
/* The one inbound route. Every reader that lifts a frame off the HPI and is not waiting for that particular frame
 * hands it here, so no reader can bin what another is waiting for (a reader that binned NAKs, 17-xx self-reports,
 * NEW_EVENTs and CHAN_D frames on the terminator pump, with the PA keyed, is the failure this prevents). The routes are
 * exclusive: a CHAN_D frame goes to the stash only, never also to sct_inbound_ctrl (where it would inflate ctl-other).
 * Checked by check_burst_route.py: every sct_rd_frame loop calls this, or marks the read `ROUTE-EXEMPT: <why>`. */
static void sct_route_frame(uint8_t type, const uint8_t *f, int len){
    if(len >= 1 && f[0] == 0x43u){ sct_note_rdy43(type); return; }   /* TX ready-for-next (20 43) — a count, see the decl */
    if(len < 2) return;
    if(f[0] == 0x01u){ cdstash_push(f, len); return; }          /* CHAN_D: the AMBE / request stash */
    sct_inbound_ctrl(type, f, len);                              /* everything else: LC, events, ACKs, reports */
}
static int sct_drain_frames(int maxframes){
    uint8_t type, f[64]; int len=0, n=0;
    while(n < maxframes && sct_rd_frame(&type, f, (int)sizeof(f), &len)){
        n++;
        sct_route_frame(type, f, len);
        /* Route every frame, not just CHAN_D: a drain that bins the rest destroys every 0x77/TYPE-0x30 LC burst,
         * 0x27 CALL_MATCH and 0x76 DMR_FLC it reaches before any other reader sees them. Route the class, not the
         * field of the week (sct_route_frame). */
    }
    return n;
}
/* Self-capture: log every byte clocked onto the HPI (blob + all command frames), so the emitted stream can be diffed
 * against stock's captured stream. Catches any frame-construction / length / pad / ordering corruption that would make
 * the SCT parse a different packet and reply the short ack instead of the full-field echo. */
#if defined(MON_HOST_BUILD)
/* Host-only. The host gates (schedhost.c) read this to check what the firmware would put on the wire. On the radio
 * every byte is also on `sct tape` (with direction and timing) and in the .noinit ring, so it is not built there
 * (3.6 KB of .bss). */
static uint8_t g_hpicap[3600]; static uint32_t g_hpicap_n=0; static int g_hpicap_on=0;
#endif
static int g_sct_boot_status = 0;     /* last sct_boot_stream result (0x01=app loaded), for `audio bootstate` */
/* ms from the post-stream settle to the 17-01/0a (0 = never); printed by `status` as SCT load=. */
static uint16_t g_sct_boot_app_ms = 0;       /* (u16: <= SCT_APP_WAIT_MS 20000) */
static int g_pc12_release = 1;        /* 1 = as stock: PC12 -> input with pull-up after reset (a
                                       * hardware-snapshot diff) */
/* SCT boot settle/poll timing, in wall-time ms (rf_msdelay is 1 ms at HCLK 120 MHz: CYCLES_PER_MS, mon.h). These are
 * the proven wall times. Halved (as a wrong clock assumption once did), the SCT app-load reply (0x17 0x01) never
 * arrives in the poll and the SCT boot fails (boot=0xff, DMR/dPMR dead): the SCT hardware needs these full settles. */
#define SCT_RESET_SETTLE_MS   200u   /* PA8 strap high / RST high settle (proven 200 ms) */
#define SCT_RST_HOLD_MS      1000u   /* hold SCT in reset, RST low (proven 1000 ms) */
#define SCT_PRE_STREAM_MS     100u   /* settle before streaming the blob (proven 100 ms) */
#define SCT_APP_LOAD_MS       100u   /* let the SCT begin loading its on-chip app (proven 100 ms) */
/* The app-load wait is a deadline: 20 s, the budget the original poll loop really gave (800 passes of ~25 ms each: the
 * 5 ms step plus hpi_wait_ready()'s ~20 ms spin). g_sct_boot_app_ms records how long each load takes, so this can be
 * tightened from data (n >= 10 boots). */
#define SCT_APP_WAIT_MS     20000u
#define SCT_APP_POLL_STEP_MS    5u   /* per-iter settle */
/* PD8..15 <- v in one BSRR store (set v's ones, reset its zeros), not an ODR read-modify-write: every ODR write goes
 * through BSRR/BRR, and the single store moves the same pins at the same instant (the last data store still
 * immediately precedes the nWR latch). */
#define HPI_DATA_BSRR(v) (((uint32_t)(uint8_t)(v) << 8) | ((uint32_t)(uint8_t)~(v) << 24))
/* raw byte: data bus ASSUMED already output-configured (caller did hpi_data_out once per frame). */
static void hpi_wb_raw(uint8_t v)
{
    hring_note('O', v);   /* outbound tap — see the .noinit ring above */
#if defined(MON_HOST_BUILD)
    if (g_hpicap_on && g_hpicap_n < sizeof(g_hpicap)) g_hpicap[g_hpicap_n++] = v;   /* capture OUTSIDE the strobe */
#endif
    tape_put(v, 1);                                            /* bidirectional tape: mark this byte outbound */
    /* Atomic nWR strobe: IRQs masked across nWR-low -> data-drive -> nWR-high (latch), so nothing can stretch the
     * pulse or move the data setup relative to the latch edge (which corrupts the byte the SCT latches). */
    uint32_t _pm = mon_irq_save();
    /* Stock write-cycle geometry: nWR low -> settle -> drive data -> nWR high, CS held by the caller for the frame (the
     * stock D878 frame writer has exactly this shape; its read is per-byte CS, see hpi_read_byte). */
    GD_BRR  = HPI_NWR;                                     /* nWR low first (stock) */
    hpi_delay();                                          /* settle (stock's strobe delay) */
    GD_BSRR = HPI_DATA_BSRR(v);                            /* drive data during nWR-low window */
    GD_BSRR = HPI_NWR;                                     /* nWR high = latch */
    mon_irq_restore(_pm);
}
static void hpi_write_byte(uint8_t v)                         /* standalone single byte: configures bus each call */
{
    hpi_data_out();
    hpi_wb_raw(v);
}
/* Stock's odd-byte realign. The HPI moves 16-bit words; if one byte goes missing (a stray read, a cut frame) every
 * later packet reaches the SCT one byte off, and it answers each with ACK errcode 0x0F "odd byte error" (CT3258 §1.2.12
 * Table 1-20). Without a realign one slip is permanent: the SCT keeps "answering" (so no reload is triggered) and
 * accepts nothing until power-cycled. The stock D878's ACK handler, on errcode 0x0f, sends one HPI single-byte write
 * (CS/nWR pulse, data 0x00 on PD8-15): one pad byte that restores word alignment. This is that, from both places that
 * classify an ACK.
 * Mark here, pad at the next frame boundary: both places run mid-transaction (CS still asserted for the read/drain),
 * where a byte write or a CS toggle would cut the transaction in progress. Stock runs its handler from the event
 * dispatcher, i.e. between transactions, so sct_send's frame writer sends the pad, with its own CS pulse, immediately
 * before its next frame, under g_bus. */
static uint8_t  g_sct_realign_due  = 0;       /* an ACK 0x0f was seen; pad before the next frame */
static uint32_t g_sct_oddbyte_pads = 0;       /* odd-byte realigns performed (sct rdystat) */
static void sct_ack_realign(uint8_t ec)
{
    if(ec == 0x0Fu) g_sct_realign_due = 1u;
}
/* Mode-switch write gate: entry as clean as stock's, in every mode.
 *
 * Stock's DMR entry sets PROCESS_MODE (0x1a) once. Each write is a baseband mode switch, and commands issued while the
 * SCT is mid-transition are the ones it fails to ACK (the first four commands after PROCESS_MODE=02 go unanswered on a
 * failing call), so a redundant write (the SCT told to enter the mode it is already in) is not free.
 *
 * Dirty-field semantics at the wire: the engine's shadow rule (hw_set marks dirty only on change) applied at the one
 * point every path converges on. Direct sct_send() callers bypass the engine shadow, and canon records are data, not
 * call sites, so gating here covers both, in every mode. The shadow is invalidated on any SCT boot/reset: the chip's
 * state is unknown again, so the next write must go through. `sct modegate 0` disables it for an A/B.
 *
 * Per-field opt-in, never blanket: some repeats are stock behaviour (stock deliberately sends CARRIER_READY 0x19 twice
 * in its TX entry, so gating it would diverge from stock). Only fields where a redundant write is a no-op (a mode/bank
 * select) are listed.
 *
 * 0x2D CODEC_SELECT is gated: the pre-key DMR entry spent 142 of its 264 ms on this one field and the un-key re-arm
 * another 141 (the SCT really takes ~170 ms to re-select the codec). CODEC_SELECT holds a constant 0x01 (AIC3204) in
 * every table shipped, the TX arm never touches it, and stock's key-down does not send it at all (its entry runs once
 * at channel setup). So suppressing a write of the value the chip already holds converges on stock, and the cold path
 * still sends it, because the gate refuses to suppress until the observer has seen the field on the wire
 * (g_hws[].known). */
#define SCT_GATE_N 4
/* The gate list is the gate_slot column of g_fieldpol (0x1A->0, 0x18->1, 0x10->2, 0x2D->3). The gate asks
 * g_hws[].have (hw_gate_redundant, engine.inc.c);
 * gate_slot in g_fieldpol survives as the ELIGIBILITY marker (which fields are gated at all). */
static uint8_t  g_sct_modegate  = 1u;
static uint32_t g_sct_pm_skipped = 0;     /* observable: redundant writes suppressed */
/* A suppressed write must be distinguishable from a sent one: the arm interpreter sends and then waits for the field's
 * echo, and an echo for a message never transmitted only arrives by accident, so a suppressed field reported as sent
 * costs a full echo budget (200 ms, 400 ms for VOCODER_SEL) doing nothing, and saving that time is the gate's purpose.
 * The bit shares nothing with wr's 0x01 (answered) / 0x02 (NAK), so callers that ignore or bit-test the return are
 * unaffected. */
#define SCT_W_SUPPRESSED 0x40u
/* Unanswered / NAKed field writes (see the counter block in sct_field_send_m): a per-field histogram, so "which field
 * dominates" is answerable from the output. */
#define SCT_NOACK_H 16
static uint32_t g_sct_noack_n = 0, g_sct_nak_n = 0, g_sct_ackask_n = 0;
static uint8_t  g_sct_noack_fld[SCT_NOACK_H]; static uint16_t g_sct_noack_cnt[SCT_NOACK_H];
static uint8_t  g_sct_noack_i = 0;
#define SCT_SEND_RETRIES 2      /* extra attempts on an unanswered write (stock re-sends) */
static uint32_t g_sct_resend_n = 0;   /* re-sends issued because a write went unanswered */
static void sct_noack_bump(uint8_t fld){
    for(int i=0;i<g_sct_noack_i;i++) if(g_sct_noack_fld[i]==fld){ g_sct_noack_cnt[i]++; return; }
    if(g_sct_noack_i < SCT_NOACK_H){ g_sct_noack_fld[g_sct_noack_i]=fld; g_sct_noack_cnt[g_sct_noack_i]=1; g_sct_noack_i++; }
}
static inline void sct_modeshadow_invalidate(void){
    hw_gate_forget();   /* one shadow: forget what the chip is believed to hold */
    /* Note: do not clear g_mode_armed here. radio_rx_service() returns early when !g_mode_armed, and a disarm on this
     * path left the radio deaf after a boot (armed=0, svc-state=not-armed, svc-ticks frozen); the path that re-enters
     * here after the boot arm is not identified. A future fast path that needs an honest flag must bring the hook back
     * with a measurement that shows the radio still hears afterwards. */
}
/* Cal substitution lives in voice.inc.c (it needs the modcal builders) which is included AFTER this
 * unit, so it is injected as a hook. Keeps ONE writer without inverting the include order. */
static int (*g_canon_subst_hook)(int digital, uint8_t t, uint8_t n, const uint8_t *in, uint8_t *out) = 0;
static inline int sct_gate_idx(uint8_t fld){
    int i = sct_pol_idx(fld);
    if(i<0 || g_fieldpol[i].gate_slot>=SCT_GATE_N) return -1;
    return (int)g_fieldpol[i].gate_slot;
}

/* No-header diagnostic. `nohdr` counts scans where the HPI had data but no `84 a9 61` turned up inside the byte budget
 * (6-9 on every RX run): either framing noise or real frames mis-synced on, which have opposite implications. The
 * whole failed scan is recorded (g_nohdr, below), so the question is answerable: 16 bytes were enough to show real SCT
 * content (`1b 0c` voice-ACTIVE, `01 09` = CHAN_D len 9) but not whether `84 a9 61` appears at another byte phase.
 * `sct rawrd` cannot answer it: the SCT raises HPI ready only while the poll loop runs, so inside chan_d_recv's real
 * scan is the only vantage point. Filled by chan_d_recv() (voice.inc.c).
 * Note: declared in this unit, not next to its writer, because the amalgamation includes sct.inc.c before voice.inc.c.
 * The header-less parse knob and counters below are declared here for the same reason; off by default until shown to
 * extract something real rather than stale-word noise. */
static uint8_t  g_dmr_rx_hdrless = 0u;
static uint32_t g_cd_hdrless = 0, g_cd_sctcmd = 0, g_cd_hdrless_relay = 0;
/* Which inbound route delivers the voice? chan_d_recv has three:
 *   1. the stash: frames sct_wait_drain lifted earlier, returned verbatim
 *   2. the framed parse: `84 a9 61 | LEN16 | TYPE | fid | payload`, LEN16 authoritative, 16-bit pad consumed
 *      (g_dmr_rx_stockrd, default on) => byte-aligned
 *   3. the header-less walk: bare `fid,len,payload` inferred from bytes that carried no header (the SCT's own command
 *      channel); no LEN16, no pad rule: boundaries come from `hlen` alone.
 * A fixed repeating payload framed at varying offsets is the signature of a rotating frame boundary, which route 3 can
 * produce and route 2 cannot, so the routes are counted separately. */
static uint32_t g_cd_framed_relay = 0;
/* The LC burst: fid 0x77 with packet TYPE 0x30. 0x77 means two different things, told apart only by the packet TYPE
 * (stock's reply parser):
 *     TYPE 0x05  fid 0x77  = DMR_CC, the one-byte colour code
 *     TYPE 0x30  fid 0x77  = the link control burst -> a 10-slot ring -> the LC decoder -> FLCO switch -> PI parse
 *                            (alg / key ID / MI) -> the decrypt ring init
 * i.e. the LC burst is the head of the entire decrypt chain; `0x76 DMR_FLC` is a dead end (its handler copies 3 bytes
 * and returns). A field id is not a message type. Stock's guards, applied verbatim below: payload[1]==0x43,
 * payload[2] not in {0x20,0xa0}, burst length = payload[3]+2. */
#define LC77_N 4
#define LC77_B 20   /* observed burst = 15 B from payload[1]; 16 was marginal */
static uint32_t g_lc77_seen = 0, g_lc77_ok = 0, g_lc77_rej = 0;
/* Voice-LC count: stock's other HPL-unmute trigger, made observable. Stock's event dispatcher unmutes the headphone
 * driver from three places:
 *   (a) NEW_EVENT 0x0c/0x10, carrier detected. It needs SQ detection, which is off here, so it cannot fire (ev-hist is
 *       0x08 only).
 *   (b) the LC-burst decode returning 2 or 0x13 (its case 1), i.e. a voice LC header (type nibble 1 of burst byte 0 =
 *       b[1] here), guarded on bit 6 of that byte being clear. 0x13 vs 2 is bit 7 of burst byte 4; both unmute.
 *   (c) the voice-slot FSM's phase 1 (call setup); a received call runs phases 7/9, which never touch HPL, so (c) is
 *       not the RX path.
 * So (b) is the only stock trigger that does not depend on SQ. These counters only measure; they do not act. */
static uint32_t g_lc77_voice = 0;   /* bursts stock would decode as case 1 => 2/0x13 => unmute */
static uint32_t g_lc77_slotrej = 0; /* bursts discarded by stock's timeslot filter */
/* The SCT's in-call reports (SLOT_FOUND 0x7f and every LC burst accepted on this slot) are the RX service's carrier
 * evidence (radio_rx_sync_note, mode_dmr.inc.c: it stamps k_ticks, which this unit does not read; the host harnesses
 * build it without the kernel, as for radio_call_end_note). See the definition for why. */
static void radio_rx_sync_note(void);   /* fwd: mode_dmr.inc.c (schedhost.c / wirehost.c stub it) */
static uint8_t  g_lc_call_slot = 0; /* the slot this call is locked to (as stock) */
static uint8_t  g_lc77_n = 0, g_lc77_len[LC77_N], g_lc77[LC77_N][LC77_B];
/* Shared LC-burst capture, callable from every inbound reader. `b` points at payload[1] (i.e. frame+2: f[0]=fid,
 * f[1]=payload[0]). Stock's guards verbatim: payload[1]==0x43, payload[2] not in {0x20,0xa0}.
 *
 * The LC/PI consumer follows stock's chain:
 *     0x77/TYPE 0x30 -> ring -> the LC decoder: switch on (burst byte 0 & 0xf)      <- FLCO
 *        case 0 (Group Voice), only when bit 6 of byte 0 is clear and the 0x1e gate is open: the PI parse
 *     PI parse(p): alg = p[0] & 7                     (4 or 5 => AES; 1 and 2 are other classes)
 *                  key ID = p[2]; MI = p[3..6] (4 B)
 *                  if the configured key ID == the received one: arm the decrypt ring; else decrypt is blocked,
 *                  silently
 * Where `p` is, derived from stock's reply parser (it copies the burst from payload[2] for payload[3]+2 bytes): stock's
 * burst byte 0 is b[1] here and p = b + 3, so alg = b[3]&7, key ID = b[5], MI = b[6..9]. Cross-check against a real
 * burst, 43 09 0c 1a 8a aa e2 ...: b[1]=0x09 => FLCO 9 (not Group Voice, no PI: consistent); b[2]=0x0c => burst length
 * 0x0c+2 = 14 from b[1].
 * This path runs on a received call (wire-verified: lc77-bursts=5 ok=5 rej=0 voice-lc=3).
 * The offsets and the parse live in lc_pi.h, shared verbatim with the host self-check (`make lcpi`), so the check
 * exercises the shipped code and not a copy of it; that file has the full chain and why stock's `p` is b+3. */
static aesfh_lc_pi g_lcpi = { 0xFFu, 0, 0, 0, 0, 0, 0, 0xFFu, {0,0,0,0} };

/* The FLCO sequence. The PI parses only from an FLCO-0 burst, and FLCO 0 was measured to arrive in ~2 of 8 calls while
 * FLCO 1 always did. FLCO 1 is this firmware's own per-superframe MAC burst (voice.inc.c, {0x43,0x01,0x09,...}); FLCO 0
 * is the PI header, sent once at prime. The ring above keeps only the first 4 payloads, so it cannot show which bursts
 * arrived across a whole call: every burst's FLCO byte and length is logged, in order. */
#define LCSEQ_N 16
static uint8_t g_lcseq_f[LCSEQ_N], g_lcseq_l[LCSEQ_N], g_lcseq_n = 0;

/* call_wire.inc.c is included much later (it needs ui/tones/ctl_burst_tx); a forward-declared
 * function is the only way to reach it from this driver-layer file. */
static void call_rx_lc(const uint8_t *b, int n);

/* Whether a receiver knows the talker when it locks: the evidence a voice key bound to the talker's DMR ID depends on,
 * since such a key can only be derived once the talker is known. Per crypto arm (each call onset, and each re-arm):
 * which LC burst first named the talker (the voice LC header, the embedded LC mid-call, or the terminator), whether
 * that came before the v3 session's first lock, and how long after it when it did not. `never` counts arms that
 * locked and ended without ever naming the talker. Printed by `dmr2 stat` as "talker-at-lock:"; the counters are
 * since boot, so a measurement is the difference of two readings. */
static struct {
    uint32_t arms, locks, known, unknown, late, late_sum_ms, late_max_ms, never, hdr, emb, term, lock_ms;
    uint8_t  have, locked;
} g_tal;
static inline void tal_arm(void)
{
    if (g_tal.locked && !g_tal.have) g_tal.never++;
    g_tal.arms++; g_tal.have = 0; g_tal.locked = 0;
}
/* An LC naming a talker was parsed (call_rx_lc). dtype is the burst's data type: low nibble 2 = terminator with LC,
 * bit 4 set = the embedded LC of a voice superframe (0x11), otherwise the voice LC header (0x01). now = the caller's
 * millisecond clock (the helpers stay inline and clock-free, so the host tests that include this file need neither). */
static inline void tal_src(uint8_t dtype, uint32_t now)
{
    if (g_tal.have) return;
    g_tal.have = 1;
    if ((dtype & 0x0Fu) == 0x02u) g_tal.term++; else if (dtype & 0x10u) g_tal.emb++; else g_tal.hdr++;
    if (g_tal.locked) {
        uint32_t d = now - g_tal.lock_ms;
        g_tal.late++; g_tal.late_sum_ms += d; if (d > g_tal.late_max_ms) g_tal.late_max_ms = d;
    }
}
/* After every frame feed: the first lock of this arm. */
static inline void tal_lock(int v3_locked, uint32_t now)
{
    if (g_tal.locked || !v3_locked) return;
    g_tal.locked = 1; g_tal.locks++; g_tal.lock_ms = now;
    if (g_tal.have) g_tal.known++; else g_tal.unknown++;
}
/* fwd: mode_dmr.inc.c, same TU, included later. The one way to say "the far end ended its over": mode_dmr owns the
 * call-active predicate and this file must not keep a second opinion. */
static void radio_call_end_note(void);
static uint32_t radio_term_seen(void);
/* fwd: mode_dmr.inc.c: a new call's voice header / PI pays the crypto arm a 0x0d teardown left owed (see lc77_note) */
static void radio_rx_owed_arm_lc(void);
static void bfh_rx_call_start_lc(void);   /* #200: mode_dmr.inc.c */

/* Call-start timeline: a ring that the per-call resets do not clear, so the order of events at a call head survives the
 * very reset under suspicion. `dmr2 stat` prints it, oldest first, in ms. Kinds:
 *   'L'+type = an LC burst reached lc77_note (b[1]);  'A' = dmr_rx_crypto_arm (wipes the PI record + census);
 *   'D' = first CHAN_D voice delivery after an arm;  'K'/'U' = this radio's own over key/un-key (dmr_over);
 *   'C'/'c' = its control-burst over (ctlb_key_begin/end);  'E'/'e' = an SCT NEW_EVENT the RX tick took, with / without
 *   a call active;  'R'/'r' = a cursor re-baseline that discarded events (with / without a 0x0d among them);
 *   'H' = an FH dwell hop (fh_hop_tick): 1 cold landing, 2 fast retune, 3 same channel, 4 landed by our own key (#203).
 * 64 entries: a two-over pair is ~24 of them. */
#define CTL_N 64u
/* Stamped in DWT cycles (host harnesses define DWT_CYCCNT; k_ticks lives in the kernel unit) and stored as ms since
 * the previous event, so a ring spanning several calls survives the 35.8 s DWT wrap between them. dt is 16 bits: a DWT
 * difference wraps at 35.8 s, so it never exceeds ~35,800 ms. */
static uint16_t g_ctlt_dt[CTL_N]; static uint8_t g_ctlt_k[CTL_N], g_ctlt_v[CTL_N]; static uint32_t g_ctlt_n = 0, g_ctlt_last = 0;
static void ctl_add(uint8_t kind, uint8_t v){
    uint32_t now = DWT_CYCCNT, i = g_ctlt_n++ % CTL_N;
    uint32_t dt = g_ctlt_n > 1u ? (uint32_t)(now - g_ctlt_last) / CYCLES_PER_MS : 0u;
    g_ctlt_dt[i] = (uint16_t)(dt > 0xFFFFu ? 0xFFFFu : dt);
    g_ctlt_last = now; g_ctlt_k[i] = kind; g_ctlt_v[i] = v;
}
static void ctl_print(void){
    uint32_t n = g_ctlt_n < CTL_N ? g_ctlt_n : CTL_N, first = g_ctlt_n - n;
    if(!n) return;
    puts_("  call-timeline (+ms since the previous event; L=LC burst type, A=crypto arm (A1 not-armed path, A2 per-call re-arm, A3 torn-call debt, A4 the same debt paid at the call's header/PI, A5 a terminator's debt paid there, a4/a5 refused off-bus), D=1st delivery, K/U=own key/unkey, W=own key waited ms for the dwell edge, C/c=own CONTROL over key/unkey, E/e=SCT event taken in a call / not, R/r=events discarded by a re-baseline with / without a 0x0d, H=FH dwell hop (H1 cold landing, H2 fast retune, H3 same channel, H4 landed by our key), >35s gaps wrap):");
    for(uint32_t j = first; j < g_ctlt_n; j++){
        uint32_t i = j % CTL_N;
        putc_(' '); putc_((char)g_ctlt_k[i]);
        if(g_ctlt_k[i] == 'L' || g_ctlt_k[i] == 'E' || g_ctlt_k[i] == 'e'){ puthex(g_ctlt_v[i], 2); }   /* LC type / event code */
        else if(g_ctlt_k[i] == 'R' || g_ctlt_k[i] == 'r' || g_ctlt_k[i] == 'W'){ putdec(g_ctlt_v[i]); }   /* events discarded / ms waited */
        else if((g_ctlt_k[i] == 'A' || g_ctlt_k[i] == 'a') && g_ctlt_v[i]){ putdec(g_ctlt_v[i]); }   /* which site armed the crypto (a = refused) */
        else if(g_ctlt_k[i] == 'H'){ putdec(g_ctlt_v[i]); }                                      /* the FH dwell hop's kind */
        putc_('+'); putdec(j == first ? 0u : g_ctlt_dt[i]);
    }
    putc_('\n');
}
/* The RX CALL_SLOT echo state (see the note above lc77_census_reset). Answered once per call, as stock does: the
 * canonical stock capture's second call carries two identical `77 43 01` headers with one `6f 01` after them. Stock
 * re-answers a voice header (event 2/0x13 -> `6f 01|02`) when no call is held, or when the last event it took was not a
 * header. Its talker compare is a no-op (the LC decoder copies the new talker over the comparand before the compare
 * runs), so: once per call, and again after an intervening non-header event.
 * Note: the one such event modelled here is the PI header (case 0, bit 6 clear -> event 0x24, which stock always
 * takes); CSBK/data-header events reach it only through results not reverse-engineered here: stated, not modelled.
 * The latch is per call: cleared by the 0x0d teardown and by rx_callslot_forget() wherever the call context ends (the
 * crypto arm / census reset, a new SCT lifetime, a TX key: voice or data). */
#define RX_CSLOT_OWE_ZERO 0x80u      /* g_rx_cslot_owed: the Terminator LC is owed `6f 00` */
static uint8_t  g_rx_cslot_owed;     /* 1|2 = a voice-LC burst on that slot is owed its CALL_SLOT answer;
                                      * RX_CSLOT_OWE_ZERO = 00 */
static uint8_t  g_rx_cslot_cur;      /* the RX CALL_SLOT the SCT now holds from us (0 = the arm's / teardown's 0x00) */
static uint8_t  g_rx_cslot_ans;      /* the slot answered this call (0 = none yet): stock's call-held latch */
static uint8_t  g_rx_cslot_nonhdr;   /* a non-header event since the last answer (stock: the last
                                      * event was not 2/0x13) */
static uint32_t g_rx_cslot_sent;     /* answers sent, since boot (printed by the lc77 census: listen + `dmr2 stat`) */
static void rx_callslot_forget(void){ g_rx_cslot_owed = 0u; g_rx_cslot_ans = 0u; g_rx_cslot_cur = 0u; g_rx_cslot_nonhdr = 0u; }
static void lc77_note(const uint8_t *b, int n){
    g_lc77_seen++;
    rxo_touch(RXO_T_LC);                              /* the receive log: every burst, before any filter */
    if(n >= 2 && b[0] == 0x43u) ctl_add('L', b[1]);   /* timeline: every LC burst, before any filter */
    if(n >= 2 && b[0] == 0x43u && b[1] != 0x20u && b[1] != 0xA0u){
        /* A new call's own header pays its crypto arm, here, before its PI is read. A 0x0d teardown leaves the next
         * call's arm owed (g_rx_call_torn); paid on that call's first carrier event instead, it can land after the
         * call's PI (timeline `L01 L00 D L11 L1f A3`, against `A2|A3 L01 L00 D` in every pair that decoded). The PI
         * anchor only takes on a fresh session (aesfh_voice_rx_pi_anchor: !v3_locked && sf_total == 0), so on the old
         * over's session it is refused, and the late arm then wipes what is left. Paid here, before the slot latch and
         * before aesfh_lc_pi_feed below, the arm's resets (PI record, census, slot latch) run first and this burst is
         * the first thing the fresh arm records, the header's unmute trigger and CALL_SLOT answer included. Voice
         * header (case 1) or PI (case 0) only: the call's start. A no-op unless an arm is owed (radio_rx_owed_arm_lc).
         * Checked by check_terminator_rx.py. */
#ifndef RXT_FAULT_OWED_ARM_NOT_AT_HEADER     /* fault injection (R-C3): the owed arm is not paid at the header */
        if(aesfh_lc_is_voice_header(b, n) || (b[1] & 0x4Fu) == 0x00u) radio_rx_owed_arm_lc();
#endif
        /* Stock's timeslot filter, before anything is decoded (see lc_pi.h). Stock discards a burst from a slot other
         * than the one its call is locked to; so does this, latching the slot on the first burst of a listen (stock
         * latches when its decode result is > 1, i.e. on any recognised LC, which here is any burst that gets this
         * far). Note: inert on a single-slot bench (every burst captured has been slot 1): ported for parity, not as a
         * fix; `lc-slotrej` stays 0 until something two-slot appears. */
        { uint8_t slot = aesfh_lc_slot(b, n);
          if(!aesfh_lc_slot_ok(g_lc_call_slot, slot)){ g_lc77_slotrej++; rxo_touch(RXO_T_SLOT); return; }
          g_lc_call_slot = slot; }
        g_lc77_ok++;
        radio_rx_sync_note();   /* an LC burst on this slot = a call is up */
        if(aesfh_lc_is_call_start(b, n)) bfh_rx_call_start_lc();   /* #200: a call's start on our slot, never its embedded LC */
        if(g_lcseq_n < LCSEQ_N){ g_lcseq_f[g_lcseq_n] = b[1]; g_lcseq_l[g_lcseq_n] = (uint8_t)n; g_lcseq_n++; }
        /* The control transport listens here. A data header (nibble 6) or a data block (7/8/0xA) is delivered by the
         * SCT exactly as the PI and the voice-LC header are (this field, this type, this parser), and stock's LC
         * decoder switches on the same nibble to route them. (Inbound 0x43 is only the transmitter's ready-for-next:
         * see sct_note_rdy43.) Same discipline as the PI feed below: the router classifies and
         * parks; nothing here parses. */
        ctlb_rx_route77(b, n);
        /* stock's voice-LC-header predicate — the HPL-unmute trigger. The test itself lives in
         * lc_pi.h beside the offsets it uses, so `make lcpi` exercises the shipped code (same
         * reason the PI parse lives there); this file just counts what it reports. */
        if(aesfh_lc_is_voice_header(b, n)){
            g_lc77_voice++;
            /* stock answers a voice-LC header with CALL_SLOT = its slot: once per call, and again after a non-header
             * event (see g_rx_cslot_nonhdr) */
            uint8_t sl = aesfh_lc_slot(b, n);
            if(!g_rx_cslot_ans || g_rx_cslot_nonhdr){
                g_rx_cslot_owed = sl; g_rx_cslot_ans = sl; g_rx_cslot_nonhdr = 0u;
            }
        } else if((b[1] & 0x4Fu) == 0x00u) g_rx_cslot_nonhdr = 1u;   /* PI header (case 0, bit 6 clear) = event 0x24 */
        /* Stock answers a Terminator LC (case 2, bit 6 clear -> event 0xf) with `6f 00` on a plain digital channel,
         * and the same branch ends the call latch, so a re-key's next header is answered `6f 01|02` again (with the
         * latch left set, the SCT holds CALL_SLOT 00 for the whole next over). Note: as far as is known no nibble-2
         * burst arrives here (see the terminator note below); the 0x0d teardown's `6f 00` still
         * carries the call end. */
        if((b[1] & 0x4Fu) == 0x02u){ g_rx_cslot_owed = RX_CSLOT_OWE_ZERO; g_rx_cslot_ans = 0u; }
        /* The terminator: the burst that says the over is finished. Without it a receiver learns a call has ended from
         * the silence afterwards, up to 400 ms late, a lag inherited by everything downstream (the audio gate, the
         * roger beep, the screen). The type is the low nibble of b[1], stock's own convention (lc_pi.h: "this one
         * masked test IS stock's condition"; lc_pi_test.c asserts the real 0x11 variant triggers too): the high nibble
         * varies on the wire (0x11 is byte-for-byte 0x01 but for it). Do not compare with the transmitter's op code
         * (hw_burst_build's 0x02, tx_sched.inc.c HW_OP_TERM): what is sent and what arrives from the SCT are separate
         * namespaces. 0x02 is spelled out because tx_sched.inc.c is included after this file. check_terminator_rx.py
         * holds captured bursts as a fixture, and schedhost.c feeds a burst from the shipped builder through this
         * parser.
         * Note: early edge only, and necessary rather than sufficient. No burst with low nibble 2 has been observed
         * arriving here, so term stays 0 on the bench and the 400 ms fallback in radio_rx_call_active() carries the
         * call end; whether the SCT delivers a Terminator-with-LC to this hook at all is an open question. A
         * terminator can be missed, so the fallback stays. */
        if((b[1] & 0x0Fu) == 0x02u) radio_call_end_note();
        aesfh_lc_pi_feed(&g_lcpi, b, n);           /* use it, do not merely keep it */
        call_rx_lc(b, n);                          /* the addressed-call accept decision. Pure comparisons; does
                                                    * not gate audio (see call_rx_lc()). */
        if(g_lc77_n < LC77_N){
            uint8_t k = g_lc77_n++;
            uint8_t m = (uint8_t)(n > LC77_B ? LC77_B : n);
            g_lc77_len[k] = m;
            for(uint8_t i=0;i<m;i++) g_lc77[k][i] = b[i];
        }
    } else g_lc77_rej++;
}
/* A per-call census, reset only at the RX service's call onset (dmr_rx_crypto_arm); the listen prologue does not touch
 * it. So a listen that hears no onset (silence, or a carrier inside the re-arm cooldown) still prints the previous
 * call. g_lc77_gen counts the resets; the listen's report says which call the census describes (this listen's / the
 * last call), so no reader has to infer it from a carrier count. */
static uint32_t g_lc77_gen;
/* The RX CALL_SLOT echo. Stock's LC router latches the burst's slot (FrameProperty bit 7) and, for a voice-LC header
 * (case 1, bit 6 clear, not a talker-alias block: exactly aesfh_lc_is_voice_header), raises event 2/0x13, answered
 * with CALL_SLOT 0x6F = 0x01 | 0x02. The canonical stock RX capture shows `6f 01` after each such `30:77 43 01|11 ...`
 * burst, and `6f 00` beside the teardown's `1a 82`. This is stock's event-driven answer to a burst, sent by the RX
 * service tick (dmr_rx_tick) under the bus and ACK-checked, not a pulse inside the SLOT_FOUND deliver block. The
 * channel's Time Slot setting does not filter here: stock's explicit reject applies only to a non-plain channel. */
static void lc77_census_reset(void){
    g_lc77_gen++;
    g_lc77_seen = g_lc77_ok = g_lc77_rej = g_lc77_voice = g_lc77_slotrej = 0;
    g_lc77_n = 0; g_lcseq_n = 0;
    g_lc_call_slot = 0;      /* this firmware's lifecycle: stock clears it on a flag not modelled here. Reset with
                              * the rest of the census. */
    rx_callslot_forget();    /* the arm's tail writes `6f 00` right after this (dmr_rx_armtail): the SCT holds 00
                              * again, and a header owed from before the arm belongs to no call now */
}
/* One printer, called by both `dmr2 rx`'s epilogue and `dmr2 stat` (the pi-* block is duplicated between those two
 * sites: a wart, not a convention to copy). Notation: counts are decimal, burst bytes are hex with an explicit 0x/hex
 * column (R-M5). */
static void lc77_census_print(int listen, uint32_t gen0){
    puts_("  lc77-census gen="); putdec(g_lc77_gen);      /* which call this describes */
    /* "reset during this listen" is not "a call was heard": an idle FH hop's false 0x0c re-arms too and resets an empty
     * census (gen 19 -> 40 across a silent 6 s listen). The label says only what it knows. */
    if(listen) puts_(g_lc77_gen != gen0 ? " (reset during this listen)" : " (LAST call - no call onset during this listen)");
    putc_('\n');
    puts_("  lc77-bursts="); putdec(g_lc77_seen);
    puts_(" ok=");          putdec(g_lc77_ok);
    puts_(" rej=");         putdec(g_lc77_rej);
    puts_(" voice-lc=");    putdec(g_lc77_voice);
    puts_(" slotrej=");     putdec(g_lc77_slotrej);
    puts_(" slot=");        putdec(g_lc_call_slot);
    /* terminators heard. term=0 on a call that plainly ended means the burst never reached this hook and the 400 ms
     * fallback did the work: a different situation from term>0, and indistinguishable without this number. */
    puts_(" term=");        putdec(radio_term_seen());
    puts_(" rx-callslot-sent(boot)="); putdec(g_rx_cslot_sent);   /* stock's 6f=slot answers, since boot */
    puts_("  (voice-lc>0 = stock would UNMUTE here: LC case 1 -> 2/0x13)\n");
    if(g_lcseq_n){
        puts_("  lc77-seq (type byte/len):");
        for(uint8_t i = 0; i < g_lcseq_n; i++){
            puts_(" 0x"); puthex(g_lcseq_f[i], 2);
            puts_("/");   putdec(g_lcseq_l[i]);
        }
        putc_('\n');
    }
    /* the raw bursts: stock's 2-vs-0x13 choice is bit 7 of b[5] and its talker-alias exclusion reads b[3]; neither is
     * decidable from a count. */
    for(uint8_t k = 0; k < g_lc77_n; k++){
        puts_("  lc77["); putdec(k); puts_("]:");
        for(uint8_t i = 0; i < g_lc77_len[k]; i++){ putc_(' '); puthex(g_lc77[k][i], 2); }
        putc_('\n');
    }
}
/* The one inbound control router. Stock hands every frame to its reply-field parser; readers that each handle part and
 * bin the rest bin exactly the fields that matter (0x77 LC burst, 0x27 CALL_MATCH, 0x76 DMR_FLC). Every reader that
 * pulls a frame off the HPI calls this, so no reader can silently eat evidence.
 * `f[0]`=fid, `f[1]`=payload[0], so payload[1] is f+2. */
static uint32_t g_ctl_27=0, g_ctl_76=0, g_ctl_1b=0, g_ctl_7f=0, g_ctl_1e=0, g_ctl_other=0;
static uint8_t  g_ctl_27_v=0, g_ctl_7f_v=0, g_ctl_cc=0, g_ctl_last=0;
/* Checked field by field against stock's reply-field parser. Stock's control fields and what it does with each:
 *   0x1b NEW_EVENT -> its event latch    0x27 CALL_MATCH -> a latch    0x76 DMR_FLC -> a 3 B copy
 *   0x7f SLOT_FOUND -> a latch + the slot handlers    0x1e -> an 11 B copy
 *   0x77 -> the CC byte always, then TYPE 0x30 + guards -> LC burst
 * So 0x7f (station 2 of the RX chain) and 0x1e are routed too, and the 0x77 CC byte is kept on non-0x30 TYPEs.
 * Extent: stock copies the burst from payload[2] for payload[3]+2 bytes. This captures from payload[1] for the whole
 * frame, a superset (it keeps the 0x43 marker), and records stock's length separately, so the content is never
 * ambiguous. Verified against a real capture:
 *   LC[0] 43 09 0c 1a 8a aa e2 2a 8a a8 c9 cb 20 cf e2
 *   payload[1]=0x43 (guard ok) payload[2]=0x09 (not 0x20/0xa0, ok) payload[3]=0x0c -> 14 bytes
 *   => stock's burst is the 14 bytes from 0x09; this one is those plus the leading 0x43. */
/* the SCT command class (0x11 audio gate / 0x14 FSM phase / 0x1d mic route): see sct_inbound_ctrl. Samples keep the
 * payload so the commanded phase is readable. */
#define SCTCMD_N 8
/* distinct-fid census for the unrouted inbound control records (g_ctl_other). */
#define CTLOTH_N 10
static uint8_t  g_ctloth_fid[CTLOTH_N], g_ctloth_p0[CTLOTH_N], g_ctloth_type[CTLOTH_N];
static uint16_t g_ctloth_cnt[CTLOTH_N];
static uint8_t  g_ctloth_n = 0;
static uint32_t g_sctcmd_hist[3];
static uint8_t  g_sctcmd[SCTCMD_N][5];
static uint8_t  g_sctcmd_len[SCTCMD_N];
static uint8_t  g_sctcmd_n = 0;
static void sct_inbound_ctrl(uint8_t type, const uint8_t *f, int len){
    if(len < 2) return;
    g_ctl_last = f[0];
    if(f[0] == 0x77u){                       /* stock notes the CC byte before the TYPE guard */
        g_ctl_cc = f[1];
        if(type == 0x30u) lc77_note(f+2, len-2);
        return;
    }
    if(f[0] == 0x27u){ g_ctl_27++; g_ctl_27_v = f[1]; return; }   /* CALL_MATCH  */
    if(f[0] == 0x76u){ g_ctl_76++; return; }                      /* DMR_FLC     */
    if(f[0] == 0x7Fu){ g_ctl_7f++; g_ctl_7f_v = f[1]; radio_rx_sync_note(); return; }   /* SLOT_FOUND (carrier evidence) */
    if(f[0] == 0x1Eu){ g_ctl_1e++; return; }                      /* enc/BER word */
    if(f[0] == 0x1Bu){ g_ctl_1b++; cd_new_event(f[1]); return; }   /* NEW_EVENT: the one route */
    /* 0x17 ACK_MESSAGE: the SCT's answer to a command. sct_send_at() does not wait, so the ~380 send sites, including
     * every per-frame AMBE relay send in an over, are fire-and-forget: the reply turns up in the next send's pre-drain
     * (sct_drain_frames), which routes it here. Without this case a rejection is counted as an anonymous fid in
     * ctl-other with its errcode discarded: not in g_sct_naks, not in the fault ring, not on the screen. The SCT always
     * returns a status code, and this is where it is checked for every fire-and-forget send.
     * Benign codes are not failures (CT3258 Table 1-20, the same test sct_wait_drain_f uses): 0x00 = accepted, 0x01 =
     * reset-ready, 0x0A = far-end send complete ("does not indicate an error condition"). Counting those would inflate
     * g_sct_naks. */
    if(f[0] == 0x17u){
        uint8_t ec = f[1];
        if(sct_17_is_txdone(type, ec)) g_sct_txdone++;   /* the un-key's "message complete" (see the decl) */
        /* Who is speaking, by stock's rule: a 0x17 in a TYPE 0x40 frame is the SCT's answer to a command sent; in any
         * other TYPE it is the SCT reporting on itself, and stock acts on it: 01/0C/0D/0E -> full reset + reload, 06 ->
         * soft re-arm. Self-reports read as ACKs (e.g. runs of `E-0201 05/17 0x06` / `00/17 0x06`, in TYPE 0x05/0x00
         * frames) are logged as "field rejected" and answered by nothing until the chip goes silent. Acting needs the
         * bus, and this runs inside whoever is draining (maybe another thread's send), so it only records and requests;
         * the RX service carries the request out (boot_arm_service), as stock's event task does. */
        switch(sct_17_classify(type, ec)){
        case S17_ACK_NAK:                                   /* a real rejection of a command sent */
            g_sct_naks++; g_sct_last_ec = ec;
            if(!g_sct_in_wait) g_sct_nak_undrained++;       /* found in the pre-drain, i.e. nobody waited */
            fault_note(E_SCT_NAK, g_sct_out_type, g_sct_out_fid, ec);   /* what was rejected */
            /* And it is not held: every NAK lands here, the waited ones and the fire-and-forget ones (arm-table ST_RAW
             * steps, RXCFG 1a 02, the raw 1a 82 re-hunt/teardown sends) that the trunk's SCTW_WAIT branch never sees.
             * hw_shadow_observe recorded the value before the send; the refused field must be re-sent, not suppressed
             * as already held. Same attribution as the fault note above (the last outbound command). Every send since
             * the last accepted reply is un-known too (sure = 0: which one was refused is not known). */
            hw_shadow_unknow(g_sct_out_fid);
            { unsigned k; for (k = 0; k < g_sct_out_rn; k++) hw_raw_unknow(g_sct_out_ring[k][0], &g_sct_out_ring[k][1], 3u, 0u); g_sct_out_rn = 0; }   /* every send since the last accepted reply (unsure which) */
            sct_ack_realign(ec);                            /* stock's 0x0f pad byte */
            break;
        case S17_ACK_INFO:                                  /* benign reply (01 reset-ready / 0A sent) */
            g_sct_acknote++;
            /* Every 17-01 that reaches here counts, whatever its TYPE: the one legitimate 17-01 of a lifetime is
             * consumed by sct_boot_stream()'s raw read, so any 17-01 seen here is an unrequested restart. Only the
             * reload request depends on the type; the dead latch must not lose inputs. */
            if(ec == 0x01u) sct_note_unsol_reset();
            break;
        case S17_RPT_RELOAD:                                /* stock: full reset + reload */
            g_sct_rpt_reload_n++; g_sct_last_ec = ec;
            fault_note(E_SCT_BOOT, 0xB4, type, ec);         /* B4 = the SCT reported it needs a reload */
            if(ec == 0x01u) sct_note_unsol_reset();         /* an unrequested restart (dead latch) */
            g_sct_rpt_reload = 1u;
            break;
        case S17_RPT_REARM:                                 /* stock: WORK_MODE 0 + converge RX idle */
            g_sct_rpt_rearm_n++; g_sct_last_ec = ec;
            fault_note(E_SCT_NAK, type, f[0], ec);          /* same code as before: the ring stays comparable */
            g_sct_rpt_rearm = 1u;
            break;
        case S17_RPT_INFO:
            g_sct_acknote++;
            sct_ack_realign(ec);                            /* an 0x0f odd-byte error can arrive as a report too */
            break;
        default:                                            /* S17_ACK_OK */
            if (g_sct_out_rn) {                             /* the oldest outstanding send was accepted */
                unsigned k, j; for (k = 1; k < g_sct_out_rn; k++) for (j = 0; j < 4u; j++) g_sct_out_ring[k - 1u][j] = g_sct_out_ring[k][j];
                g_sct_out_rn--; }
            break;
        }
        return;
    }
    /* The SCT command class: 0x11 / 0x14 / 0x1d. Counted, not acted on. Stock's RX is SCT-commanded: its command
     * dispatcher runs
     *     case 0x11 -> the audio output gate (p2, p3)
     *     case 0x14 -> the voice-slot FSM (p2, p3, p4)        (p2 is the FSM phase)
     * so stock's whole RX call setup (18=00, VOCODER_SEL relay, 1a=02, 18=03, the unmute) runs because the SCT asks for
     * it, phase by phase, while this firmware drives the SCT. Count first, act later, deliberately: acting on a phase
     * not yet seen to arrive would be a guess. This says whether stock's command channel arrives at all, and with which
     * phases. Buckets: 0x11, 0x14, 0x1d. The first few payloads are kept so the phase is readable. */
    if(f[0] == 0x11u || f[0] == 0x14u || f[0] == 0x1Du){
        uint8_t b = (f[0] == 0x11u) ? 0u : (f[0] == 0x14u ? 1u : 2u);
        g_sctcmd_hist[b]++;
        if(g_sctcmd_n < SCTCMD_N){
            uint8_t k = g_sctcmd_n++;
            g_sctcmd[k][0] = f[0];
            uint8_t nb = (uint8_t)((len > 5) ? 5 : len);
            for(uint8_t i=1;i<nb;i++) g_sctcmd[k][i] = f[i];
            g_sctcmd_len[k] = nb;
        }
        return;
    }
    /* Which fids are the "other"? ctl-other measured ~197 per call; a bare total cannot say what, so keep a small
     * distinct-fid census (fid + count, first CTLOTH_N distinct). Route the class, and when it cannot be routed, at
     * least name it. */
    for(uint8_t i=0;i<g_ctloth_n;i++){
        if(g_ctloth_fid[i] == f[0]){ g_ctloth_cnt[i]++; g_ctl_other++; return; }
    }
    if(g_ctloth_n < CTLOTH_N){
        uint8_t k = g_ctloth_n++;
        g_ctloth_fid[k] = f[0]; g_ctloth_cnt[k] = 1; g_ctloth_p0[k] = f[1]; g_ctloth_type[k] = type;
    }
    g_ctl_other++;
}
/* Inbound TYPE census. Every LC hypothesis assumes the SCT emits TYPE 0x30 frames and that something gates which ones:
 *   TYPE 0x30 never appears for any fid  => the SCT does not use that transport at all on this personality, and no
 *                                           field-level tweak can produce an LC burst;
 *   TYPE 0x30 appears for other fids     => the transport works and 0x77/0x30 specifically is being withheld.
 * Buckets: 0x00, 0x05, 0x20, 0x30, 0x35, other. */
static uint32_t g_ftype_hist[6];
static uint8_t ftype_bucket(uint8_t t){
    switch(t){ case 0x00: return 0; case 0x05: return 1; case 0x20: return 2;
               case 0x30: return 3; case 0x35: return 4; default: return 5; }
}
/* Live (non-stale) bytes seen across all failed scans, and the longest single live prefix: the honest measure of
 * whether the bus carried anything at all. The record count is not, because a stale word with a plausible low byte
 * parses as a record over and over. */
static uint32_t g_cd_live_bytes = 0;
static uint16_t g_cd_live_max = 0;
/* Stock-shaped inbound reader: LEN16-authoritative body, 16-bit pad on odd frames, data-ready checked before every
 * byte, 0x13-byte header patience, all four as stock's reader does. On by default because it is what stock does;
 * `voice dmr rxstockrd 0` restores the old reader as the A/B control. */
static uint8_t  g_dmr_rx_stockrd = 1u;
static uint32_t g_cd_pads = 0;              /* pad bytes consumed — 0 means no odd frame was seen */

/* The relay mode variable + per-slot pump: stock's RX voice shape. Stock's per-slot AMBE decrypt tick runs
 *     mode = (field 0x1e reply byte[1] & 0x80) ? 9 : 7;    // field 0x1e bit 7 picks the mode
 *     voice-slot FSM(mode, 0);                              // sets the standing mode variable
 *     CARRIER_READY 0x19 (value);                           // every slot
 *     value = byte 5 of field 0x24's shadow;                // the next value, from the SCT's own report
 *     per-slot pump(mode): case 7, 9: voice arrived -> decrypt the slot
 * So stock's relay is a standing mode plus a per-slot re-dispatch, not a one-shot field set followed by a polling read
 * (mode 0 = relay off). */
static uint8_t  g_dmr_fa56       = 0u;      /* stock's field 0x1e payload[1] shadow */
static uint8_t  g_dmr_fa56_seen  = 0u;      /* did the SCT ever report field 0x1e this call? */
/* The 0x1e query: the gate on the whole RX voice chain. Stock runs the per-slot decrypt only while the 0x1e reply's
 * byte[1] bit 0 is set, and the reply exists only because the MCU asks:
 *     send: fid 0x1e, TYPE 0x23, LEN 0            wait: an 11-byte reply, 15 s
 *     ok = (rc == 3) && (reply[0] == 0x01);       if (reply[1] < 3 && reply[2] < 3) -> invalid
 * The payload is genuinely empty: the send's 4th argument is the length, and it is 0. */
/* Do not write VOCODER_SEL (0x10) on the RX call-active edge: it reconfigures the SCT at the instant the burst starts
 * and causes a FEC error on every call. */
/* CARRIER_READY (0x19) values, decoded: stock sends byte 5 of field 0x24's shadow (a value the SCT reports; the MCU
 * never writes it) with state flags ORed on, which accounts for every captured value: 0x02, 0x0a (|0x08), 0x12
 * (|0x10). This SCT never reports 0x1e or 0x24, so the base is 0 here and stock's own per-slot echo would write 0x00.
 * Bench, n=3: 0x02 re-arms the carrier and drops + re-acquires the call (ACTIVE=6 END=6); 0x00 is an inert handshake
 * and the call stays up (ACTIVE=1 END=0). */

/* VOCODER_IO_SET (field 0x3e): stock's table, indexed by the voice-slot FSM phase. The FSM mode is that phase, so the
 * RX mode-set and the TX per-phase writer index the same table, which is why it lives here, in the module both include
 * paths see (sct -> ... -> voice -> ... -> engine).
 *     [0] 0x00 idle/teardown   (stock writes 0x3e=00 at teardown; wire capture)
 *     [1] 0x08 call setup      DEC_IN=MCU
 *     [6] 0x60 TX-encrypt      MOD_IN=MCU + ENC_OUT=2   (stock writes 0x60 in-call)
 *     [7] 0x0c RX-decrypt      DEC_IN=MCU + DEMOD_OUT=MCU+dec   (== the armed g_dmr_ioset_rx)
 *     [8] 0x61 TX-encrypt (phase 6 + bit0)   [9] 0x0e RX-decrypt   [10] 0xe0 TX-encrypt
 * One table, both indexers, no per-path duplicate: a second copy of one reverse-engineered constant is the defect (a
 * copy read at the wrong image offset wrote 0x3e = 0xFF at call-active, clobbering the 0x0c that routes demodulated
 * audio to the MCU). Three independent confirmations of these values: stock's wire capture (00/60/0c), the CT3258
 * Table 1-76 bit fields, and the RX arm independently arriving at 0x0c. */
static const uint8_t g_vocio_tab[16] = {0x00,0x08,0x40,0x04, 0x20,0x10,0x60,0x0c,
                                        0x61,0x0e,0xe0,0x80, 0x44,0x01,0x41,0x80};

#define NOHDR_SLOTS 4
/* 128 B/slot x 4 slots: capture depth here is worth less than a complete wire-arbiter writer inventory (WIRE_NSLOT
 * 32), which this space funds; the inbound-reader question it serves is closed (pads=0). */
#define NOHDR_BYTES 128
static uint8_t  g_nohdr[NOHDR_SLOTS][NOHDR_BYTES];
static uint8_t  g_nohdr_w = 0;      /* next slot (wraps) */

/* Outbound frames are recorded by iocap_note_hpi_tx: the whole frame (header and parity trailer included), stamped with
 * the full 32-bit DWT (the clock stock stamps with), in stock's own record format (decoded by iocap_decode). `sct tape`
 * is not redundant with it: it records every HPI byte with a delta time, a finer instrument than any frame record. */
/* The last outbound command (g_sct_out_type / g_sct_out_fid, declared at the top of the file), so a 0x17 NAK can name
 * what was rejected: when the reject is parsed, the only frame in scope is the inbound ACK itself, and "something was
 * rejected with code 6" is not actionable. sct_inbound_ctrl, the one 0x17 classifier, reads them. */
static void sct_send_raw(uint8_t type, const uint8_t *fields, uint32_t n)
{
    /* Inter-frame spacing (see g_sct_gap_us), measured from the previous frame's CS deassert, so it is a gap between
     * frames rather than a period, matching what the pacing capture compares. Busy-wait on DWT: at 1-6 us granularity a
     * scheduler yield is far coarser than the quantity imposed, and this path runs with the bus already owned. */
    if (g_sct_gap_us && (!g_sct_gap_relay || g_sct_in_relay)){
        uint32_t need = g_sct_gap_us * (CYCLES_PER_MS/1000u);
        if ((uint32_t)(DWT_CYCCNT - g_sct_gap_last) < need){
            g_sct_gap_waits++;
            while ((uint32_t)(DWT_CYCCNT - g_sct_gap_last) < need) { /* spin */ }
        }
    }

    if(!g_sct_nodrain && !(GD_IDR & HPI_RDY)){                 /* drain stale reply frames before sending, so the
                                                               * reply read afterwards correlates to this command.
                                                               * Frame-bounded: it stops when the FIFO is dry and
                                                               * counts frames (a byte count is ~99 % stale-word
                                                               * noise, and every real push it threw away was
                                                               * uncounted). */
        GD_BRR = HPI_CS;
        int nd = sct_drain_frames(16);
        if(nd) g_sct_predrain_frames += (uint32_t)nd;           /* observable: pushes lost to correlation */
        GD_BSRR = HPI_CS; hpi_data_in();
    }
    /* What is sent is recorded only after the pre-drain: a NAK lifted off the bus by that drain rejects the previous
     * frame, and recording first would make fault_note(E_SCT_NAK, out_type, out_fid) blame the frame about to go. */
    g_sct_out_type = type; g_sct_out_fid = (n && fields) ? fields[0] : 0u;
    if (n && fields) g_sct_sent_fid[g_sct_sent_w++ & 7u] = fields[0];   /* the recent-sends ring (sct_lag_fid) */
    if (n && fields) {                                  /* outstanding until a reply accepts it (the
                                                         * oldest drops when full) */
        if (g_sct_out_rn >= SCT_OUT_RING) { unsigned k, j; for (k = 1; k < SCT_OUT_RING; k++) for (j = 0; j < 4u; j++) g_sct_out_ring[k - 1u][j] = g_sct_out_ring[k][j]; g_sct_out_rn--; }
        { uint8_t *e = g_sct_out_ring[g_sct_out_rn++];
          e[0] = type; e[1] = fields[0]; e[2] = n > 1u ? fields[1] : 0u; e[3] = n > 2u ? fields[2] : 0u; } }
    /* No parity trailer is sent. For reference (vendor SCT3252.AddParity/GenerateParity, SCT_Device.dll): with the SCT
     * in parity mode (field 0x16 = 01) every outbound frame must carry a two-byte trailer, marker 0x2F then an XOR
     * check, and the declared length includes those two bytes. The XOR runs from lenHi through the byte before the
     * check (lenHi ^ lenLo ^ type ^ payload ^ 0x2F); e.g. `16 00 2F 3D`: 0x00^0x04^0x00^0x16^0x00^0x2F = 0x3D. The
     * vendor calls SetupParityCheck(true) immediately before every InitFlash, so the SCT's flash commands are probably
     * only accepted in parity mode. */
    /* The 0x83 HPI-TX record below carries the entire frame, but it does not stream, and `keydown` reads EV_TXFRAME
     * live during a key (see io.inc.c). */
    evt_put(EV_TXFRAME, (int16_t)(((uint16_t)type << 8) | (n ? fields[0] : 0u)));
    uint8_t hdr[6] = {0x84,0xA9,0x61,(uint8_t)(n>>8),(uint8_t)n,type};
    uint32_t total = 6 + n;
    /* IOCAP in stock's record format: stock records the assembled outbound frame at the transmit instant; this is the
     * same instant (immediately before CS asserts) and the same bytes, so an outbound frame from either firmware
     * decodes through iocap_decode identically and a diff of the two is a set operation. The record's length equals
     * the length the frame itself declares. */
    iocap_note_hpi_tx(hdr, 6u, fields, n);
    hring_note_ctx(); hring_note('f', n ? fields[0] : 0xffu);   /* who sends, and which field */
    hpi_owner_check(n ? fields[0] : 0xffu);                    /* and does it own g_bus */
    if (g_sct_realign_due){                                    /* stock's odd-byte realign (see sct_ack_realign) */
        g_sct_realign_due = 0u;
        GD_BRR = HPI_CS; hpi_data_out(); hpi_wb_raw(0x00u); GD_BSRR = HPI_CS;   /* stock's
                                                                                 * single-byte write: one byte */
        g_sct_oddbyte_pads++;
    }
    GD_BRR = HPI_CS;                                           /* assert CS for the frame */
    hpi_data_out();                                            /* configure the data bus to output
                                                                * once per frame (as stock) */
    for (int i=0;i<6;i++) hpi_wb_raw(hdr[i]);
    for (uint32_t i=0;i<n;i++) hpi_wb_raw(fields[i]);
    if (total & 1) hpi_wb_raw(0x00);                           /* HPI 16-bit: pad even */
    GD_BSRR = HPI_CS;                                          /* deassert CS */
    hpi_data_in();                                             /* release the data bus to input + pull-up
                                                                * (idle high, as stock) */
    g_sct_gap_last = DWT_CYCCNT;                               /* stamp AFTER the frame, for the next gap */
}
static void sct_show_reply(int n)
{
    (void)n;   /* frame-synced: read whole reply frames (magic 84 A9 61 | len | type | fields), not a fixed byte
                * count, which reads mid-stream and leaves the FIFO misaligned. */
    int rdy = hpi_wait_ready();
    puts_("  reply"); puts_(rdy ? ":" : " (no PD5-ready):");
    GD_BRR = HPI_CS;
    int nframes=0;
    while(!(GD_IDR & HPI_RDY) && nframes<8){
        uint8_t type, f[40]; int len=0;   /* 40 = a full CHAN_D delivery (38 B); 16 truncates it */
        if(!sct_rd_frame(&type, f, (int)sizeof f, &len)) break;
        nframes++;
        sct_route_frame(type, f, len);   /* printed and routed: a console read mid-call must not eat an LC/event */
        puts_(" [type0x"); puthex(type,2); putc_(':');
        for(int i=0;i<len && i<16;i++){ putc_(' '); puthex(f[i],2); }
        putc_(']');
    }
    GD_BSRR = HPI_CS; hpi_data_in();
    if(nframes==0) puts_(" (no frame)");
    putc_('\n');
}
/* g_sctcap is the constant 0: there is no background SCT inbound capture (the byte-level tape, `sct tape`, is the
 * instrument). About twenty guards in the receive service, the panel poll and the volume poll stand off "while a
 * capture owns the inbound route", and their text is pinned by gates (check_panel_thread, check_terminator_rx); as a
 * constant they read as before and compile to nothing. */
static const uint8_t g_sctcap = 0u;
/* Wait for the SCT reply (PD5/RDY low = data available), then drain the reply FIFO, optionally logging the bytes.
 * Returns flags: bit0 = RDY went low (the SCT produced a reply = it accepted/acted on the command); bit1 = a 0x17 ACK
 * with a nonzero errcode was seen (a real error). A 0x40 codec write replies "84 a9 61 00 02 40 17 00" = TYPE echo +
 * 0x17 ACK_MESSAGE + errcode 0x00 = accepted (bench-confirmed). The 0x6A read path uses the same 0x17 + errcode frame
 * only on failure (success returns 0x6A + data, no 0x17): errcode 6 = "error in processing field", 7 = "I2C write
 * error / codec NAK'd" (codec_rd_p). So 0x17 + errcode 0 = OK; 0x17 + nonzero errcode = error. Stock uses the
 * identical 0x40 relay and its audio plays, so these writes take effect, confirming errcode 0 = accepted.
 * g_sct_verify==0 (default): silent. */
/* SCT reply capture, for the IN-stream diff against stock's: when g_inlog_on, store the full drained reply of each init
 * packet (`sct indump` prints them) with the sent type and field beside it (g_sct_out_type / g_sct_out_fid at drain
 * time), so a packet that drew no reply can be attributed: a silence is otherwise an empty row.
 * Layout: [0]=replylen+1  [1]=reply type  [2..9]=reply fields  [10]=sent type  [11]=sent fid */
static uint8_t g_inlog[100][12]; static int g_inlog_n=0, g_inlog_on=0;
static uint32_t g_inb_fields_sd = 0, g_inb_ambe_sd = 0;  /* inbound census (drain reader) */
/* Field-echo watch: stock's own verification, observable per field. Stock never issues a standalone read: its
 * VOCODER_SEL relay writes field 0x10 and then walks the inbound list for a frame whose field id equals the one just
 * written, and reads its payload (0 = accepted). That works because its SCT echoes the field: per CT3258 spec 1.2.12
 * an ACK_MESSAGE (0x17) is the reply "when the packet field is not recognizable or unreliable", while a field
 * recognised reliably is answered "with the command field instead of ACK_MESSAGE". Stock's inbound census is full of
 * field echoes (0x6f x54, 0x18 x40, 0x19 x40, 0x1a x28 ...); this firmware's has shown only 0x01 and 0x17, i.e. every
 * field answered in the form the spec reserves for "not recognised reliably", even though the errcode is 0 and the
 * writes visibly take effect, so stock's verifier copied verbatim would fail on every field. These globals let the
 * drain report, per write, which form came back. */
static uint8_t  g_echo_watch = 0;        /* field id to watch, 0 = off */
static uint8_t  g_echo_seen  = 0;        /* 1 = the SCT echoed g_echo_watch */
static uint8_t  g_echo_ack   = 0;        /* 1 = answered with 0x17 ACK_MESSAGE instead */
#define SCT_ECHO_PL_MAX 16          /* largest QUERY reply is 0x6c at 13 bytes; 4 would truncate every read the 0x23
                                    * path can do */
static uint8_t  g_echo_pl[SCT_ECHO_PL_MAX];
static uint8_t  g_echo_pln   = 0;
/* The measured stock per-field packet TYPE, for `sct echo`'s probe frames (all 585 stock SCT_OUT records in 5
 * captures agree). This mirrors hw_wire_type() (engine.inc.c), duplicated rather than called because the amalgamation
 * includes engine.inc.c after this file: keep the two in step. A wrong TYPE sends a field on the wrong namespace and
 * makes the wire arbiter fire on the diagnostic itself. */
static uint8_t sct_echo_type(uint8_t fid){
    switch(fid){
        case 0x10u: case 0x2au: case 0x2du: case 0x39u: case 0x3cu:
        case 0x3du: case 0x3eu: case 0x68u: case 0x69u: case 0x6bu:
        case 0x70u: return 0x00u;
        default:    return 0x05u;
    }
}
/* Inbound vs outbound. The SCT echoes every field it accepts, so the inbound count is largely a function of the
 * outbound count (stock sends far more, 69 CHAN_D + the 0x43 bursts, because its voice loop runs): stock's 184
 * inbound fields in an 8 s TX against 68 here is circular unless inbound ~= outbound + AMBE fails on one side.
 * g_out_fields counts at sct_send, the single outbound choke point. */
static uint32_t g_out_fields = 0;
/* Field suppress list: the bisect instrument for "this arm is a superset of stock's". Stock's TX ring (133 records,
 * 18 distinct fields) against this firmware's relay tape (180, 30): stock sends nothing this one does not, but this
 * one sends twelve fields stock never does (0x70 x14, 0x6c x7, 0x2d/0x79 x2, and 0x1c 0x1d 0x2f 0x32 0x41 0x68 0x69
 * 0x7a). This drops chosen field ids at the trunk: every outbound field from every writer passes there, for the same
 * reason the wire arbiter lives there and not in sct_send() (a detector on a subset produces a confident all-clear).
 * Note: suppressing a load-bearing field (0x41 MODOUT_CONFIG, 0x7a DMR_OFFSET) may break the arm outright; that is
 * what a bisect is for, and a broken arm shows up as 0 % coverage. `sct skipfld clear` is the way back. */
#define SKIPFLD_N 16
static uint8_t  g_skipfld[SKIPFLD_N];
static uint8_t  g_skipfld_n = 0;   /* number of SCT field ids in g_skipfld[] that sct_send must DROP */
static uint16_t g_skipfld_hits = 0;
static int fld_is_skipped(uint8_t f){
    for(uint8_t i=0;i<g_skipfld_n;i++) if(g_skipfld[i]==f) return 1;
    return 0;
}
/* The wire tape (`sct tape`) records every field when an inbound field census is wanted. g_inb_ambe is read (the
 * relay-entry gate and the event log); g_inb_fields / g_inb_fields_sd are write-only counters. */
/* The latched NEW_EVENT code. Note: only the dormant hw_rx_drain (engine.inc.c) reads it; the live NEW_EVENT route is
 * cd_new_event (voice.inc.c), through sct_inbound_ctrl. Last 0x1b per drain wins. */
static uint8_t g_rx_new_event = 0;   /* latched NEW_EVENT code (0 = none pending) */
/* The SCT-command dispatcher latch. The D878 is SCT-commanded: the SCT sends 0x11 (codec route), 0x14 (voice-slot
 * FSM trigger) and 0x1d (mic route) to the MCU. sct_wait_drain latches the last inbound command here; on the bench
 * 0x1b 0x0c ACTIVE was seen rather than 0x14, so the engine also reacts to ACTIVE. g_sct_tx_cmds counts per command. */
static uint8_t g_sct_tx_cmd = 0;        /* last inbound SCT TX command (0x11/0x14/0x1d) */
static uint32_t g_sct_tx_cmds[8] = {0,0,0,0,0,0,0,0};  /* tally: [0x11]=idx1, [0x14]=idx4, [0x1d]=idx5 */
/* g_txlog captures every SCT reply frame (type + field id + bytes) during a TX arm, to observe whether the SCT sends
 * the D878 TX commands (0x11 codec route, 0x14 voice-slot FSM, 0x1d mic route). g_inlog logs only the last frame per
 * drain; g_txlog logs every frame in the loop. Set by `hw txlisten`, which arms TX mode without keying the PA (no RF).
 * 64 frames (a keying draws ~10 replies): one constant for both bounds, sized to keep .bss above the 8 KB MSP floor. */
#define TXLOG_N 64
static uint8_t g_txlog[TXLOG_N][10]; static int g_txlog_n=0, g_txlog_on=0;
/* One inbound route for CHAN_D. sct_wait_drain reads whole frames until the FIFO is empty: emptying the FIFO is its
 * purpose (so the next command's reply correlates). Stock has one inbound parser and so cannot lose a frame; a drain
 * that discards loses every field-0x01 frame arriving outside the voice loop's own chan_d_recv window, deliveries and
 * requests alike (the SCT does issue requests: `fid01 00 00`, payload[0]=0, stock's exact request shape). So the drain
 * parks CHAN_D here, and chan_d_recv takes from this stash before touching the bus: a single logical route for field
 * 0x01. The frame buffer is 40 B and CDSTASH_PAY 36, so a full delivery fits (stack measured 3204 B free after a keyed
 * arm, so the +24 B is no risk). A frame that still would not fit is counted (g_cdstash_ovf),
 * never silently dropped. */
#define CDSTASH_N    12
#define CDSTASH_PAY  36                  /* a full AMBE delivery (40-byte frame buffer - fid - len) */
static uint8_t  g_cdstash[CDSTASH_N][CDSTASH_PAY];
static uint8_t  g_cdstash_len[CDSTASH_N];      /* payload bytes actually copied */
static uint16_t g_cdstash_p0[CDSTASH_N];       /* payload[0] verbatim (stock classifies on this) */
static uint8_t  g_cdstash_w=0, g_cdstash_r=0, g_cdstash_n=0;
static uint16_t g_cdstash_ovf=0, g_cd_from_stash=0;   /* ovf = a record too big for a slot, or the
                                                       * stash full (one counter) */
/* The 0x1b NEW_EVENT push count. g_rx_new_event is a single-slot latch written inside a loop that reads many frames,
 * so a reader that takes it once per poll is handed one code however many the SCT pushed: a count of polls that ended
 * with a non-zero latch can never exceed the poll count and collapses any burst to 1. g_sd_evt_n counts the pushes
 * themselves, at the instant they happen: every 0x1b frame this reader saw.
 * Note: chan_d_recv has its own 0x1b count (g_cd_ev_n, voice.inc.c) and sees its own window; the two readers split
 * the event stream, so read both or neither. */
static uint16_t g_sd_evt_n=0;
/* One route, shared by both drains (sct_wait_drain_f and sct_send_raw's pre-drain). f = the whole inbound frame:
 * f[0]=fid, f[1]=payload[0], f[2..] = payload. Parks the frame if it fits. Frames too big for the stash, or arriving
 * with it full, are counted (g_cdstash_ovf, `dmr2 stat` stash-ovf=), never silently lost: that distinction is what
 * keeps this class of bug visible. */
static void cdstash_push(const uint8_t *f, int len){
    uint16_t p0 = f[1];
    int pay = len - 2;                               /* payload bytes present in THIS buffer */
    /* payload[0] is a byte count only for a delivery (0x1b / 0x24: stock's rule, the same test chan_d_recv_raw uses).
     * For a request it is the SCT's marker, so a `p0 > pay` test would drop every request a drain lifts, while
     * chan_d_recv_raw returns the same frame verbatim. Stock's reader queues every relay record in arrival order; so
     * does this: a request is parked with the bytes present, and the consumer reads it exactly as the direct reader
     * returns it (g_cd_paylen = marker). */
    int deliv = (p0 == 0x1Bu || p0 == 0x24u);
    if(pay > CDSTASH_PAY || (deliv && (int)p0 > pay) || g_cdstash_n >= CDSTASH_N){ g_cdstash_ovf++; return; }
    uint8_t s = g_cdstash_w;
    g_cdstash_p0[s] = p0;
    g_cdstash_len[s] = (uint8_t)pay;
    for(int i=0;i<pay;i++) g_cdstash[s][i] = f[i+2];
    g_cdstash_w = (uint8_t)((g_cdstash_w+1u) % CDSTASH_N);
    g_cdstash_n++;
}
/* Empty the delivery FIFO. Stock's receive queue is zeroed after every drain and its ring self-drains via the pending
 * count, so nothing survives a call; a queue left non-empty at the end of a call carries stale prior-over deliveries
 * into the next over (one of the two states that made the service path degrade after ~3 overs). Called on every RX
 * (re)arm, so a new over starts from an empty queue, as in stock. */
static void cdstash_reset(void){
    g_cdstash_n = 0; g_cdstash_r = 0; g_cdstash_w = 0;
}
/* Stock-matched ACK wait: microsecond polling, stock's iteration budgets.
 *
 * In the stock D878 the SCT ACK wait is a parameter on the send wrappers, and the dispatcher and the field reader are
 * the same loop: poll the reply reader with a 1 us delay, repeat up to N times.
 *   PROCESS_MODE 0x1a / WORK_MODE 0x18 senders -> dispatch(3, 200)
 *   VOCODER_SEL 0x10 relay                     -> field read (0x10, 1 B, 50000) + a reply check
 * So those numbers are microsecond-granularity poll counts: ~200 us for the mode fields, ~50 ms for the vocoder relay.
 * The SCT ACKs in ~47 us, so stock catches it within a few polls and, when no ACK comes, gives up in ~200 us. A wait
 * that looks every ~2 ms and gives up after ~92 ms is ~450x stock's timeout at ~1/1000th the resolution: on a failing
 * call the SCT does not ACK the first four commands after PROCESS_MODE=02, which costs stock ~1 ms and such a wait
 * ~370 ms, stretching TX entry from ~18 ms to ~376 ms (the entry-gap discriminator: 109 ms passing vs 378/468 failing).
 * The microsecond poll is the only wait (R-S4: no knob). */
static inline void sct_usdelay(uint32_t us){          /* DWT spin; no USB poll (caller does it) */
    uint32_t t0 = DWT_CYCCNT, n = us * (CYCLES_PER_MS/1000u);
    while((uint32_t)(DWT_CYCCNT - t0) < n){ }
}
/* ACK budget in microseconds (what the spin loop wants) for the fields that have an explicit one; 0 = use the
 * caller's. The table is in ms (see ack_ms), so convert here, in exactly one place. Note: 2500 ms x 1000 = 2.5e6 us,
 * comfortably inside uint32. */
static uint32_t sct_ack_budget_us(uint8_t fld){
    int i = sct_pol_idx(fld);                         /* the ack_ms column of g_fieldpol */
    return (i<0) ? 0u : (uint32_t)g_fieldpol[i].ack_ms * 1000u;
}
/* Silence is a failure, as in stock's model. Stock's dispatcher waits for the specific expected reply per field (mode
 * 2 ' V', 3 field echo, 4 ' C', 5 codec 40 17 00, 6 17 0a) at ~1 ms and returns 0 if none arrived. This function's
 * return carries the same information (bit0 ready, bit1 NAK), and g_sct_naks counts only real NAKs, so a field that
 * drew no reply at all is indistinguishable from an accepted one unless silence is counted too (a boot-armed radio can
 * otherwise report armed=1, sct-naks=0, 0 faults and hear nothing). Counted here, at the chokepoint, so no caller can
 * forget (R-C2); this covers the engine's converge as well as the raw arm sends. */
static uint32_t g_sct_ok = 0;       /* replied, no NAK                                  */
static uint32_t g_sct_dry = 0;      /* RDY was low but no complete frame was read (stale-word abort / no magic): counted
                                     * apart from ok, so the bench can measure how often a "reply" was none. The wait
                                     * still returns 'ready': treating it as silence would add field retries on the SCT
                                     * wire, which waits on that measurement (R-P6). */
static uint32_t g_sct_silent = 0;   /* no reply at all */
/* Which field went silent, not just how many: the counts alone cannot distinguish "one specific field is never
 * answered" from "the SCT answers nothing written", opposite causes. Keep the last few silent (tag, field) pairs;
 * `dmr2 stat` prints them. */
#define SCT_SIL_N 6
static const char *g_sct_sil_tag[SCT_SIL_N];
static uint16_t    g_sct_sil_line[SCT_SIL_N];   /* _sct_caller_line of the send that drew no reply */
static uint8_t     g_sct_sil_type[SCT_SIL_N];   /* and which field: g_sct_out_type / g_sct_out_fid, */
static uint8_t     g_sct_sil_fid[SCT_SIL_N];    /* already set by sct_send_raw on every send        */
static uint8_t     g_sct_sil_w = 0;
/* Note: not the `fld` parameter. Every arm call site passes fld=0 because it is a budget hint, not the field being
 * sent, and passing the real field there would change the wait budget, i.e. the very timing under measurement.
 * _sct_caller_line is set by the sct_send() macro at every call site and is still valid when the drain runs, so it
 * identifies the exact send. */

/* One ACK budget, and it is stock's: every stock SCT sender ends in dispatch(<n>, 200) (the codec HPL gain/mute
 * relay, LOCAL_TONE 0x1f and the rest of that family). A longer budget costs nothing on a healthy write (the wait
 * returns as soon as RDY drops); it only spends time where a reply is genuinely missing, which is when waiting is
 * wanted. (An 8 ms tone budget was 25x tighter than stock's.) */
#define SCT_ACK_MS 200

static int sct_wait_drain_f(const char *tag, int wait_ms, int max, int verbose, uint8_t fld)
{
    /* RDY is polled at ~1 us (as stock). A known field uses stock's own budget; otherwise the caller's wall-clock
     * budget is kept, sampled 1000x finer. USB CDC is still serviced about once per ms so long waits cannot starve
     * the endpoint. */
    uint32_t budget = sct_ack_budget_us(fld);
    if(!budget) budget = (uint32_t)(wait_ms>0?wait_ms:0) * 1000u;
    {
        /* One deadline, not `budget` x (1 us + a poll): counting spins and adding a ~1 ms keepalive every 1024 of
         * them runs a 200 ms budget for ~400 ms. The keepalive is scheduled inside the budget. */
        dwt_on();
        uint32_t t0 = DWT_CYCCNT, gap = t0, lim = DWT_US(budget);
        while((GD_IDR & HPI_RDY) && !dwt_passed(t0, lim)){
            if(dwt_passed(gap, CYCLES_PER_MS)){ gap = DWT_CYCCNT; hpi_poll_gap(); }
        }
    }
    int ready = !(GD_IDR & HPI_RDY);                                    /* RDY low = SCT replied */
    int has17=0, nframes=0; uint8_t ec=0;
    int own = 0, saw_prev = 0;                                         /* the reply-lag check */
    uint8_t lastf[16]; int lastlen=0; uint8_t lasttype=0;
    GD_BRR = HPI_CS;
    /* Read whole frames (magic-synced) until the FIFO is empty (RDY high), with no fixed byte cap that stops mid-frame
     * and leaves a misaligned residual. A frame whose first field byte is 0x17 (ACK_MESSAGE) carries the errcode in
     * field[1] (0 = OK, !=0 = NAK); any other first byte = a field echo = accepted. Fully draining keeps the FIFO empty
     * so the next command's reply correlates. */
    int fguard = (max>0?max:24) + 4;
    g_sct_in_wait = 1u;
    while(!(GD_IDR & HPI_RDY) && nframes < fguard){
        /* 40 bytes: a CHAN_D delivery record is fid + payload[0] + up to 36 AMBE bytes = 38, and every reader on the
         * voice path (this drain, the echo wait) must take a whole one. The console thread measured 3204 B of stack
         * free after a keyed arm, so the buffer is no risk. */
        uint8_t type, f[40]; int len=0;
        if(!sct_rd_frame(&type, f, 40, &len)) break;
        nframes++; lasttype=type; lastlen=len; for(int i=0;i<len && i<16;i++) lastf[i]=f[i];
        if(len>=1){ if(f[0]==g_sct_out_fid) own = 1; else if(sct_lag_fid(f[0])) saw_prev = 1; }
        /* Not every nonzero errcode is a failure (CT3258 §1.2.12 / Table 1-20): 1 = "Response to system reset,
         * CT3258 is ready to receive command from the host" and 10 = far-end send completion ("0x17 0x0A does not
         * indicate an error condition"). One classifier for 0x17: sct_inbound_ctrl (via sct_route_frame below) does
         * all the counting with stock's rule; this drain only asks whether the frame rejected what was sent. Judging
         * it here as well would count every waited NAK twice and read an SCT self-report (0x17 in a frame that is not
         * TYPE 0x40, e.g. 17-06 = a re-arm request) as a rejection, and retry it. */
        if(len>=2 && f[0]==0x17){ if(sct_17_classify(type, f[1]) == S17_ACK_NAK){ has17 = 1; ec = f[1]; } }
        g_inb_fields_sd++;   /* inbound census, second reader (see g_inb_ambe in voice.inc.c) */
        if(g_echo_watch && len>=1){                       /* see the field-echo watch note above */
            if(f[0]==g_echo_watch){ g_echo_seen=1;
                g_echo_pln = (uint8_t)((len-1)>SCT_ECHO_PL_MAX ? SCT_ECHO_PL_MAX : (len-1));
                for(int i=0;i<g_echo_pln;i++) g_echo_pl[i]=f[i+1]; }
            else if(f[0]==0x17) g_echo_ack=1;
        }
        if(len>=1 && f[0]==0x01 && len>=24) g_inb_ambe_sd++;
        /* CHAN_D seen by the drain: count it, then route it instead of dropping it. fid is f[0]; payload[0] is f[1];
         * payload bytes are f[2..len-1]. Note: 0x01 is the literal relay fid (g_dmr_relay_fid lives in voice.inc.c,
         * included after this file; every DMR arm uses 0x01). */
        sct_route_frame(type, f, len);                   /* the one inbound route (CHAN_D, 0x43, all else) */
        /* This drain runs constantly during the RX loop, so it routes everything (0x77 LC burst, 0x27 CALL_MATCH, 0x76
         * FLC, 0x7f SLOT_FOUND, 0x1e) rather than reading them off the bus and dropping them. Non-exclusive on purpose:
         * the 0x1b latch below still runs. */
        if(len>=2 && f[0]==0x1b){                            /* latch the SCT NEW_EVENT code (in the
                                                              * reply handler, as stock) */
            /* No "lost event" count: every NEW_EVENT is routed through sct_inbound_ctrl, and this latch has no live
             * consumer, so "a 0x1b overwrote an unconsumed code" would mean nothing. */
            if(g_sd_evt_n < 0xFFFFu) g_sd_evt_n++;
            g_rx_new_event = f[1];
        }
        /* latch the D878 SCT-commanded TX commands (0x11/0x14/0x1d) for the engine dispatcher (stock's command
         * dispatcher model), with a tally per command for the hw-txaes telemetry */
        if(len>=1 && (f[0]==0x11 || f[0]==0x14 || f[0]==0x1d)){ g_sct_tx_cmd = f[0];
            if(f[0]<8) g_sct_tx_cmds[f[0]]++; }
        if(g_txlog_on && g_txlog_n < TXLOG_N){ g_txlog[g_txlog_n][0]=(uint8_t)(len+1); g_txlog[g_txlog_n][1]=type;
            for(int i=0;i<8;i++){ g_txlog[g_txlog_n][i+2] = (i<len)?f[i]:0; } g_txlog_n++; }  /* every frame, for the txlisten diagnostic */
    }
    g_sct_in_wait = 0u;
    if(nframes) sct_lag_note(own, saw_prev);
    /* counting, capture (fault ring, `devfail`) and the odd-byte realign are done once, by sct_inbound_ctrl's
     * S17_ACK_NAK case, for every 0x17 any reader lifts off the bus */
    if (g_inlog_on && g_inlog_n < 100){ g_inlog[g_inlog_n][0]=(uint8_t)(lastlen+1); g_inlog[g_inlog_n][1]=lasttype;
        for (int i=0;i<8;i++) g_inlog[g_inlog_n][i+2] = (i<lastlen)?lastf[i]:0;   /* [0]=len,[1]=type,[2..]=fields */
        g_inlog[g_inlog_n][10]=g_sct_out_type; g_inlog[g_inlog_n][11]=g_sct_out_fid;  /* what was sent */
        g_inlog_n++; }
    GD_BSRR = HPI_CS; hpi_data_in();
    if (g_sct_verify && verbose){
        puts_("  ack "); puts_(tag); puts_(ready ? " rdy" : " NO-RDY"); puts_(" frames="); putdec(nframes);
        puts_(" last=type0x"); puthex(lasttype,2); puts_("[");
        for (int i=0;i<lastlen && i<8;i++){ puthex(lastf[i],2); putc_(' '); } puts_("]");
        if (has17){ puts_(" NAK-err=0x"); puthex(ec,2); }
        putc_('\n');
    }
    if(has17)      { /* g_sct_naks already counted above */ }
    else if(ready && !nframes) g_sct_dry++;
    else if(ready) g_sct_ok++;
    else {                              /* silence: the SCT never answered this field */
        g_sct_silent++;
        g_sct_sil_tag[g_sct_sil_w] = tag; g_sct_sil_line[g_sct_sil_w] = _sct_caller_line;
        g_sct_sil_type[g_sct_sil_w] = g_sct_out_type; g_sct_sil_fid[g_sct_sil_w] = g_sct_out_fid;
        g_sct_sil_w = (uint8_t)((g_sct_sil_w + 1u) % SCT_SIL_N);
    }
    return (ready?1:0) | (has17?2:0);
}
static int sct_wait_drain(const char *tag, int wait_ms, int max, int verbose){
    return sct_wait_drain_f(tag, wait_ms, max, verbose, 0);   /* no field hint -> caller's budget */
}

/* The canonical SCT field write: every path goes through this. One function, in order, so a field behaves identically
 * no matter who writes it (a per-field policy scattered across walkers gives the same field different behaviour
 * depending on which walker sent it):
 *   1. DIRTY-FIELD GATE   skip a mode/bank SELECT the SCT already holds (stock writes it once)
 *   2. PER-UNIT CAL       substitute 0x39/0x2c/0x69/0x68 from this radio's cal (values only)
 *   3. SEND               the raw framed write
 *   4. ACK WAIT           stock per-field budget, microsecond polling (0x1a/0x18=200us, 0x10=50ms)
 *   5. SETTLE             per-mode background-load wait (analog only, by measurement)
 * `mode` selects the cal region and the settle row. `tag` is for the drain diagnostics.
 * A caller that has already computed a field's per-unit value must not have it recomputed (sct_field_send_pre, no
 * SUBST): substitution fills in a table literal, never overrides a computed value. Re-substituting the DMR-TX
 * modulator overlay (dmr_send_modcal_m(khz, txmode=1): VAR3=0000, tail 0x1216) with the txmode=0 entry form runs the
 * RX cal during transmit (~3x under-deviation, 370 Hz vs 1345). */
/* Explicit policy bits: every per-command behaviour the writer can perform is a named bit, and every entry point
 * states exactly which ones it wants. A default that silently adds behaviour to every raw call site is how an ACK wait
 * and a settle reach the DMR voice feed loop, which sends its 0x43 frame on a strict 60 ms cycle and deliberately does
 * not drain: 0x43 has no ACK-budget entry, so the budget falls back to wait_ms*1000 = 45 ms of RDY polling plus a drain
 * of up to 12 reply frames inside a 60 ms slot, on a pump that is itself ACK-paced on those replies (carrier-on 17 % ->
 * 26 %, decodable calls 24-26 -> 15-19). A behaviour with no name cannot be reasoned about at a call site. */
#define SCTW_SUBST   0x01u   /* substitute per-unit cal values (0x39/0x2c/0x68/0x69) */
#define SCTW_WAIT    0x02u   /* stock ACK wait, per-field budget, microsecond polling */
#define SCTW_SETTLE  0x04u   /* per-mode background-load settle */
#define SCTW_FULL    (SCTW_SUBST|SCTW_WAIT|SCTW_SETTLE)

static int sct_field_send_m_real(uint8_t type, const uint8_t *fields, uint32_t n, uint8_t mode,
                            const char *tag, uint8_t pol)
{
    /* IWDG liveness on the trunk: every outbound field, from every writer, passes here, so one kick covers the whole
     * cold-arm canon walk whichever caller drives it (companion to the kick in rf_msdelay()). Issuing a field is
     * foreground progress, and the send itself is timeout-bounded, so this cannot hold off the dog through a real
     * hang. */
    wdt_kick();
    uint8_t fld = (n>=1) ? fields[0] : 0u;
    uint8_t val = (n>=2) ? fields[1] : 0u;
    /* the bisect suppress list (see g_skipfld): before the gate, the substitution and the arbiter, so a suppressed
     * field reaches none of them */
    if(g_skipfld_n && fld_is_skipped(fld)){ g_skipfld_hits++; return 0; }
    /* The wire arbiter lives here, not in sct_send(): sct_send() is only one of sct_field_send_m()'s callers, and an
     * arbiter on that branch calls the trunk clean while another writer overrides the field (`t00 f2c 00 0d`). A
     * detector on a subset of the wire is worse than none: it produces a confident all-clear. This is the trunk, every
     * outbound field from every writer. */
    /* 1. dirty-field gate — mode/bank SELECTs only (never CARRIER_READY: stock repeats it on purpose) */
    if(n>=2 && ((type&0x0Fu)==0x05u || type==0x00u)){
        /* eligibility comes from gate_slot; "is this redundant?" is answered by the one shadow, byte for byte. The
         * observer records what actually reached the chip a few lines below. */
        if(g_sct_modegate && sct_gate_idx(fld) >= 0 && hw_gate_redundant(type, fields, n)){
            g_sct_pm_skipped++; return (int)SCT_W_SUPPRESSED;   /* not 0: see SCT_W_SUPPRESSED */
        }
    }
    /* 2. per-unit cal substitution (values only: never add/drop/reorder a record) */
    uint8_t sbuf[24]; const uint8_t *out = fields;
    if((pol & SCTW_SUBST) && g_canon_subst_hook && n<=sizeof(sbuf)){
        int digital = (mode==2u || mode==3u);            /* MODE_DMR / MODE_DPMR */
        if(g_canon_subst_hook(digital, type, (uint8_t)n, fields, sbuf)) out = sbuf;
    }
    /* The arbiter checks `out`, after the gate and the substitution: it judges what reaches the SCT, not the input. A
     * gate-suppressed write never reaches the SCT, and the per-unit substitution rewrites values (0x2c MOD_GAIN ->
     * dmr_modgain_wire(), 0x69/0x68 gains from cal), so canon records carrying different raw literals all leave as the
     * same bytes; judged on the input, the arbiter reports a `0x2c` override the tape shows is not there (3 identical
     * `t05 f2c 0d ac` writes). An instrument's confident answer is a hypothesis about the instrument until a second,
     * independent instrument agrees. */
    if(!wire_check(type, out, n, _sct_caller_file, _sct_caller_line)) return 0;
    /* 3. send (+ 4. ACK wait), with stock's re-send on an unanswered write.
     * The retry lives here, at the write, not in the converge engine: the 0x70 EQ records are emitted by this walker
     * and never touch hw_field_apply, so a retry in the converge never applies to them (and a budget change there
     * shortens every wait globally: unanswered 47 -> 60, deviation 519 -> 351, syncs 25 -> 0).
     * Why re-send: stock waits only 200 us per field (dispatch(3,200) for 0x70) yet works, because it propagates an
     * unanswered write and its dirty-field engine sends again until the field takes. Waiting 45 ms and then carrying on
     * regardless leaves the baseband silently unconverged (field 0x70 answered 0/12 at DMR entry gives a 519 Hz
     * deviation and a rejected Voice LC Header).
     * Bounded at SCT_SEND_RETRIES extra attempts: an unbounded retry could wedge mode entry on a genuinely dead field,
     * a worse failure than under-convergence. A NAK is not retried here: the SCT refused, which is a different
     * condition from not answering. */
    /* One shadow, many writers: the trunk records what actually went to the SCT into the engine's shadow, so g_hws[]
     * describes the chip whichever direct writer produced the record, with no call site touched. Placed after the gate
     * and the substitution, on `out`, for the same reason as the arbiter: record what reaches the SCT, not what a
     * caller passed in; a gate-suppressed write never happens and must not update the shadow. */
    hw_shadow_observe(type, out, n);
    int wr = 0;
    for(int attempt=0; ; attempt++){
        sct_send_raw(type, out, n);
        if(!(pol & SCTW_WAIT)) break;             /* paced callers (0x43 feed) never wait or retry */
        wr = sct_wait_drain_f(tag?tag:"fld", SCT_ACK_MS, 12, 0, fld);
        if(wr) break;                             /* answered (or NAKed) -> done, caller inspects wr */
        if(attempt >= SCT_SEND_RETRIES) break;    /* give up; the counters below record it */
        g_sct_resend_n++;
    }
    if(pol & SCTW_WAIT){
        /* The unanswered-write counter, pure instrumentation. Stock propagates an unanswered write (its field write
         * returns 0xffffffff when never acknowledged); an ignored return makes an unanswered PROCESS_MODE
         * indistinguishable from a successful one, and entry runs to completion with the baseband in a state it is
         * believed not to be in. This makes it visible: `sct noack` turns "corrupt audio, cause unknown" into "field
         * 0x?? was never applied at entry". */
        g_sct_ackask_n++;      /* the denominator (see `sct noack`): 0 unanswered out of 0 asked is not evidence the
                                * SCT answered, it is evidence nobody asked */
        if(wr==0){ g_sct_noack_n++; sct_noack_bump(fld);
                   /* Nor is an unanswered write held: after the retries a write the SCT never acknowledged would
                    * still be `known` (hw_shadow_observe ran before the send), so the next identical write would be
                    * suppressed as held, whereas stock keeps re-sending an unanswered field until it takes. Not
                    * hw_workmode_post's TX path: its unacknowledged WORK_MODE 2 still starts the burst pump, which
                    * the over needs. */
                   hw_shadow_unknow(fld); }
        else if(wr & 2){
            g_sct_nak_n++;
            /* The NAK un-knows the field here, at the trunk, for the waited path (only SCTW_WAIT writers reach this
             * branch; the NAK classifier, S17_ACK_NAK, un-knows every rejected field, waited for or not).
             * hw_shadow_observe recorded `out` before the send, so a refused PROCESS_MODE / WORK_MODE / VOCODER_SEL
             * would stay `known` with the refused value, and the next identical write from any writer (a table step,
             * dmr_rx_tick's raw 1a 82, an arm) would be suppressed as already held while the SCT kept its old state. */
            hw_shadow_unknow(fld);
        }
    }
    /* 5. per-mode background-load settle */
    /* Always honour the master enable (sct_field_settle_ms); the analog init walker opts in explicitly. An always-on
     * lookup cannot be disabled by `sct settle off`, and because sct_send() passes the live g_mode, DMR-path writes
     * taken while g_mode is still ANALOG would pick up the analog table (~1.5 s of extra entry: carrier-on 17 % -> 26
     * %, RMS deviation 1336 -> 972 Hz from averaged-in idle time). */
    if(pol & SCTW_SETTLE){ uint32_t st = sct_field_settle_ms(mode,fld,val); if(st) rf_msdelay(st); }
    return wr;
}
/* sct_field_send() and sct_field_send_pre() exist only as macros (the _SCT_STAMP wrappers near hw_wire_type). Do not
 * reintroduce function forms: a name defined both ways resolves differently depending on where in the amalgamation the
 * call sits, and a call above the #define would get the function and silently lose the wire arbiter's caller tag
 * (file/line), the one thing the arbiter exists to supply when two writers fight over a field. */
/* sct_send() is behaviour-preserving: dirty-field gate, then send, with per-unit calibration substitution and nothing
 * else. An ACK wait and a settle on every raw caller regress the DMR voice feed (it sends its 0x43 frame on a strict
 * 60 ms cycle and would pay a 45 ms RDY poll plus a 12-frame drain per frame: carrier-on 17 % -> 26 %), and callers
 * that want a drain already call sct_wait_drain explicitly right after.
 * SUBST is kept: dmr_cycle_send and the other walkers have no explicit sct_canon_subst() call and depend on this to
 * supply per-unit values; dropping it would put frozen literals on the wire.
 * A caller that wants the ACK wait or the settle must ask for it, by name, at the call site. */
/* ========================= THE WIRE ARBITER =========================================
 * Two writers for one field is how a correct value gets silently overridden. engine.inc.c is meant to be the single
 * owner of every modelled field, but legacy direct writers (the canon replay in voice.inc.c, hw_sct_seq, hand-built
 * records) still drive the same fields. The failure it catches: a cold `hw txaes` put
 *     t05 f2c 0d ac      (the canon: 0x0dac = 3500, the stock MOD_GAIN)
 *     t05 f2c 0d ac
 *     t00 f2c 00 0d      (last, so it wins: wrong value and wrong record type)
 * on the wire, and went on air 3 kHz off with 2.1x deviation while every write was ACKed.
 *
 * A field's record TYPE and LENGTH are properties of the field (and the mode), never something that legitimately
 * changes inside one arm. So within an epoch (reset by any SCT reset, g_sct_gen, or any mode change) the first
 * (type, len) a field goes out with is authoritative, and a later write that disagrees is a bug by construction. It is
 * detected at the one chokepoint every outbound field passes, so no writer added later can escape the check, and
 * printed inline with both writers' file:line as it happens.
 *
 * Value re-writes are not errors: WORK_MODE 0->1->2, PROCESS_MODE and CHAN_D legitimately change within an arm. Do not
 * "fix" a conflict by refusing value changes (it would break the FSM), nor by dropping the conflicting write: that
 * declares the first writer authoritative, which is a guess. Find which writer is wrong and fix that (R-R1). */
/* Associative, not id-indexed: a 256-entry table is 3 KB of .bss and overflows RAM. SCT field ids are sparse (the
 * whole vendor map is ~78). */
#define WIRE_NSLOT 32
/* Caller tag: a detector that names only the field id makes the reader guess the writer; naming the file and line
 * makes each fix a one-line certainty. fi0/l0 = whoever established the authoritative (type, len) for this field this
 * epoch; the conflicting site is printed inline as it happens. */
/* File names are interned, not stored per slot: every caller tag is one of a handful of file-name literals, so one
 * small pointer table and a 1-byte index per writer saves RAM against a pointer in every slot (.bss headroom under the
 * 64 KB cap in gd32f303_app.ld is tight). */
#define WIRE_NFILE 8
static const char *g_wire_files[WIRE_NFILE];
static uint8_t     g_wire_nfile = 0;
#define WIRE_FNONE 0xFFu
static uint8_t wire_file_id(const char *f){          /* intern; never reset — __FILE__ literals are immortal */
    if(!f) return WIRE_FNONE;
    for(uint8_t i=0;i<g_wire_nfile;i++) if(g_wire_files[i]==f) return i;
    if(g_wire_nfile >= WIRE_NFILE) return 0xFEu;     /* intern table full — prints "?" rather than a wrong name */
    g_wire_files[g_wire_nfile] = f; return g_wire_nfile++;
}
static const char *wire_file_name(uint8_t i){ return (i < g_wire_nfile) ? g_wire_files[i] : "?"; }
/* A slot holds only what the conflict test reads: the field, the record shape its first writer set this epoch, and
 * that writer's file:line (6 B a slot). */
typedef struct { uint16_t l0; uint8_t fi0, id, type, len; } wire_fld;   /* l0/fi0 = the writer that set the shape */
static wire_fld g_wire[WIRE_NSLOT];
static uint8_t  g_wire_n = 0;

/* Note: a repeat inside a stock capture is not waste; it is the reference. g_dmr_canon is a byte-for-byte capture of
 * stock's DMR channel entry, and stock repeats config blocks on purpose (the ~170 ms periodic repeat = dual-watch
 * scan), so the same field with the same bytes twice in a canon walk (0x77 0x39 0x2c 0x26 0x6b 0x2a) must not be
 * "fixed". Count a stock capture before calling a repeat redundant. */
static void wire_epoch_reset(const char *why){ g_wire_n = 0; (void)why; }
/* returns 1 = send it (always; the int return keeps the caller's shape) */
static int wire_check(uint8_t type, const uint8_t *f, uint32_t n, const char *file, uint16_t line){
    if(n < 1) return 1;
    uint8_t id = f[0];
    /* Data-carrying fields are exempt from the length rule: their payload length is the point. 0x01 CHAN_D is 2 B as a
     * control record (chan_d_ctrl) and 28 B as an AMBE frame; 0x43 DIGC_DATA_FRAME likewise. Without this the arbiter
     * fires ~100 times per key on CHAN_D alone and buries the real conflicts. */
    if(id == 0x01u || id == 0x43u) return 1;
    /* TYPE 0x20 and 0x23 are field queries, not writes: a payload-less read for a field id (t20 in sct_afc_read_raw and
     * audio.inc.c's 4-byte probe; t23 is stock's own query, sct_query) scored against that field's config record would
     * report a false conflict on every read (e.g. "WIRE CONFLICT f6c: first t05/12B now t23/0B" per `sq measure`
     * sample). A reader is not a competing writer. */
    if(type == 0x20u || type == 0x23u) return 1;
    uint8_t plen = (uint8_t)((n-1) > 255u ? 255u : (n-1));
    wire_fld *w = 0;
    for(int i=0;i<g_wire_n;i++) if(g_wire[i].id==id){ w=&g_wire[i]; break; }
    if(!w){
        if(g_wire_n >= WIRE_NSLOT) return 1;         /* table full: this field id is not tracked this epoch */
        w = &g_wire[g_wire_n++];
        w->id=id; w->type=type; w->len=plen;
        w->fi0 = wire_file_id(file); w->l0 = line;   /* the writer that set the authoritative shape */
        return 1;
    }
    if(w->type != type || w->len != plen){
        puts_("  Warning: WIRE CONFLICT f"); puthex(id,2);
        puts_(": first t"); puthex(w->type,2); puts_("/"); putdec(w->len);
        puts_("B now t"); puthex(type,2); puts_("/"); putdec(plen);
        puts_("B — two writers disagree\n     first set by "); puts_(wire_file_name(w->fi0));
        puts_(":"); putdec(w->l0); puts_("   now from "); puts_(file?file:"?");
        puts_(":"); putdec(line); putc_('\n');
    }
    return 1;   /* reported, and sent */
}

/* Returns the trunk's status. Callers may ignore it; what matters is that SCT_W_SUPPRESSED reaches them, so a caller
 * that is about to wait for this field's reply can skip a wait for a message that was never put on the wire. */
static int sct_send_at(uint8_t type, const uint8_t *fields, uint32_t n){
    g_out_fields++;                       /* outbound census (see g_out_fields) */
    return sct_field_send_m_real(type, fields, n, g_mode, 0, SCTW_SUBST);  /* gate + subst + send: no wait, no settle */
}
/* Record the call site, then call: a macro, so every sct_send() carries the tag. Note: do not take the address of
 * sct_send; use sct_send_at() directly if a pointer is ever needed. */
#define sct_send(t,f,n)  (_sct_caller_file=MON_FILE, _sct_caller_line=(uint16_t)MON_LINE, sct_send_at((t),(f),(n)))
/* The RX CALL_SLOT write (stock: 0x00 armed, 0x01|0x02 the slot of the voice-LC burst being answered). One
 * driver-layer writer for the RX answer; the reply is drained here and a NAK is counted centrally (sct_inbound_ctrl).
 * Note: not "ACK-checked": the drain result is not judged, and the first frame lifted may be a queued CHAN_D request
 * rather than this echo. g_rx_cslot_cur tracks what was last sent; the arm tail's own `6f 00` is accounted for by
 * rx_callslot_forget() (lc77_census_reset, called by the crypto arm before it). */
static void sct_rx_callslot(uint8_t v){
    uint8_t cs[2] = { 0x6f, v };
    sct_send(0x05, cs, 2);
    (void)sct_wait_drain_f("rxslot", SCT_ACK_MS, 12, 0, 0x6f);
    g_rx_cslot_cur = v;
    if(v) g_rx_cslot_sent++;
}
/* The RX CARRIER_READY write (field 0x19): 0x02 re-arms the baseband's carrier detector; 0x00 is the half stock sends
 * before it when a call ends (#171). One driver-layer writer for the RX loop's re-arms (dmr_rx_tick's idle re-arm and
 * dmr_rx_callend_rearm). Sent every time, by design: a re-arm re-sends an unchanged value, which the engine's
 * redundant-write gate would drop (0x19 is not gated here either: stock sends it twice on purpose). Not drained, as
 * those sends never were: the ACK is counted centrally (sct_inbound_ctrl), and a draining wait inside the RX loop can
 * eat the next wait's reply (#147). */
static void sct_rx_carrier_ready(uint8_t v){
    uint8_t cr[2] = { 0x19, v };
    sct_send(0x05, cr, 2);
}

/* Air one field-0x43 burst. It lives here because sct.inc.c owns the SCT: the raw-write ratchet (check_raw_writes.py)
 * stops `sct_send` spreading into files that are not the driver layer, and the control transport is a consumer of the
 * SCT, not an owner. This keeps ctl_burst_tx.inc.c at zero direct device writes, with one place that airs a burst.
 * Note: sct_send is a caller-tagging macro, so every control burst is attributed to this file; the `tag` argument
 * carries the real provenance ("ctlbh" header / "ctlbb" block), which is what the drain records.
 *   buf = {0x43, FrameProperty, DataLength, body...}: the shape hw_burst_build assembles.
 * Note: dmr_tx.inc.c's dtx_terminate still calls sct_send directly for its terminator.
 *
 * The success test. sct_wait_drain() returns a bitmask: bit0 = the SCT replied (good: the command was seen), bit1 = a
 * real NAK (0x17 with an errcode not in {0, 0x01 reset-ready, 0x0A send-complete}). A reply is not promised for a
 * burst (stock's own 0x43 writer dispatches with timeout 0 and waits for nothing), so requiring bit 0 would be
 * non-stock and fail legitimately, and requiring the whole mask to be 0 demands silence and fails the healthy case
 * (which broke the over-the-air band-plan push). So the drain is kept (every write is checked) and judged the only way
 * that is both stock-shaped and honest: a real NAK fails, anything else passes. Returns 1 unless the SCT refused.
 * Note: the mask is the contract. Do not reduce this to a truthiness test: `!= 0` would be wrong the other way,
 * passing a NAK whenever the SCT also replied. */
static int sct_send_burst_43(uint8_t type, const uint8_t *buf, uint32_t n, const char *tag)
{
    sct_send(type, buf, n);
    return (sct_wait_drain(tag, SCT_ACK_MS, 16, 0) & 2u) == 0u;   /* fail only on a real NAK */
}

/* One read primitive: sct_query() below, stock's TYPE 0x23, matched on the field, bounded 200 ms. A TYPE 0x20 read
 * with a fixed wait and raw unframed bytes is not one: its replies bunch and mis-pair, and it truncates the SCT version
 * ("V2.01.07" for "V2.01.07BA"). */

/* Stock's read path: SCT QUERY (packet TYPE 0x23). Stock sets packet type 0x23, queues the field with a zero payload
 * and reads the answer back (its version and field queries: 0x30, 0x31, 0x32, 0x33, 0x6c). Writing the field with an
 * empty payload is what makes the SCT speak; a read-only probe that waits for a reply without writing gets nothing
 * from an idle SCT. Stock attributes the answer by field id: it walks the inbound list for an entry whose field equals
 * the requested one (payload byte 0 == 0 meaning accepted) and hands non-matching entries to the normal parser, so
 * nothing is lost. sct_wait_drain's bit0 ("something arrived") says nothing about a particular write while the SCT
 * streams CHAN_D, so the field-echo watch (g_echo_watch) is the matcher here.
 *
 * Framing: stock's frame builder forces the payload length for types with bit 0x20 set, so a query packet is the field
 * id alone (len = 1), e.g. `HPI len=6 type=23 ... 84a961000123` on the wire.
 *
 * Known-readable fields and their reply sizes (stock's own callers):
 *     0x30 Q_PRO_VER 11B   0x31 Q_HW_VER 9B   0x32 Q_SW_VER 11B   0x33 9B   0x6c 6B
 * (13 B is the 0x6c write, the SQ_LEVEL config. A query of 0x6c returns the 6-byte measurement
 * NB_RSSI|WB_RSSI|OOBE(2)|Inband(2), e.g. 98 9b 1b 8c 99 72, exactly what stock's calibration reads.)
 *
 * Returns the number of payload bytes read (0..outmax), -1 if the SCT did not answer, -2 for a write-only field (never
 * sent). Note: an answer is not automatically success: the SCT can reply 0x17 ACK_MESSAGE instead, which the id
 * matcher does not accept as an echo, so that lands as -1 with g_echo_ack set. On a streaming field (0x01 CHAN_D) a
 * match may be an unsolicited delivery rather than a reply, so read 0x01 only when the stream is idle. */
/* The SCT software version, retained, and only ever what was actually read. The About screen shows it because the
 * version invalidates measurements: V2.01.05NJ does not emit field 0x77 and cannot do the encrypted AMBE relay, so a
 * result on the wrong baseband must be thrown away (R-B6). A hardcoded "V2.01.07BA" would assert the very thing being
 * checked, so it is captured at the read chokepoint below and starts empty; the screen says NOT READ until something
 * has queried it. */
#define SCT_SWVER_MAX 12u
static char g_sct_swver[SCT_SWVER_MAX + 1];   /* "" = never successfully read */

/* The readable SCT fields: a gated mirror of capture_legend.json sct_fields[*].rw (CT3258 Packet Interface Table 1-5:
 * Y = read and write, N = write only), bit (fid & 7) of byte (fid >> 3). A read of a write-only field is not merely
 * refused: querying CARRIER_READY 0x19 / PROCESS_MODE 0x1a has wedged an SCT (boot arm E-0202 every ~8 s, the
 * bank-cycle re-init failing) until a rail cycle. So the one read primitive refuses them before a byte is sent, for
 * every caller. Checked by check_ack_codes.py (the SCT legend mirrors): regenerate from the legend, never hand-edit
 * (R-S1). */
static const uint8_t g_sct_readable[16] = { 0x20u, 0x01u, 0x00u, 0x59u, 0x00u, 0x02u, 0x4fu, 0x00u, 0x0cu, 0x18u, 0xdcu, 0x10u, 0x00u, 0x34u, 0xc0u, 0x60u };
static int sct_query(uint8_t fid, uint8_t *out, uint8_t outmax, int wait_ms)
{
#ifndef SCTQ_FAULT_READS_ANY     /* fault injection (R-C3): read any field; check_ack_codes --selftest */
    if(fid > 0x7Fu || !((g_sct_readable[fid >> 3] >> (fid & 7u)) & 1u)) return -2;   /* write-only: never sent */
#endif
    uint8_t save = g_echo_watch;
    g_echo_watch = fid; g_echo_seen = 0; g_echo_ack = 0; g_echo_pln = 0;
    { uint8_t f[1] = { fid }; sct_send(0x23, f, 1); }        /* type 0x23, payload-less: stock's shape */
    /* Bounded in time, not in iterations: each drain costs up to SCT_ACK_MS (200 ms), so a loop count named in ms
     * makes sct_query(..., 200) worst-case ~40 s, and sct_answers() passes exactly that from sct_boot()'s load-once
     * guard, whose whole purpose is the unresponsive case. Both bounds are kept, deliberately. The clock is DWT_CYCCNT,
     * this file's own time source (k_ticks belongs to the kernel, is frozen until the scheduler starts, and is not
     * linkable from the schedhost host check, which compiles this file without kernel.inc.c). If the DWT is not
     * running, CYCCNT is stuck and the time bound never fires, so the iteration cap is what terminates the loop then;
     * the time bound keeps a healthy probe short. Neither alone is safe. The budget fits a uint32 of cycles: 200 ms x
     * 120000 cyc/ms = 24e6, and CYCCNT wraps at ~35.8 s. */
    uint32_t t0     = DWT_CYCCNT;
    uint32_t budget = (wait_ms > 0) ? (uint32_t)wait_ms : 200u;
    uint32_t bcyc   = budget * CYCLES_PER_MS;
    uint32_t maxit  = budget / SCT_ACK_MS + 2u;          /* each drain costs <= SCT_ACK_MS */
    for(uint32_t w = 0; w < maxit && !g_echo_seen; w++){
        (void)sct_wait_drain_f("query", SCT_ACK_MS, 12, 0, 0);
        if((uint32_t)(DWT_CYCCNT - t0) >= bcyc) break;
    }
    int n = -1;
    if(g_echo_seen){
        n = g_echo_pln; if(n > outmax) n = outmax;
        for(int i=0;i<n;i++) out[i] = g_echo_pl[i];
        /* 0x32 is Q_SW_VER (11 B, ASCII). Captured HERE, at the one read primitive stock also uses,
         * so every path that asks — `sct query`, the boot arm, a recipe — populates it and none can
         * forget to. Non-printable bytes are dropped rather than rendered as noise on the panel. */
        if (fid == 0x32u) {
            unsigned k = 0;
            for (int i = 0; i < n && k < SCT_SWVER_MAX; i++)
                if (out[i] >= 0x20u && out[i] < 0x7Fu) g_sct_swver[k++] = (char)out[i];
            g_sct_swver[k] = 0;
        }
    }
    g_echo_watch = save;
    return n;
}


/* The genuinely raw path, for the hand-typed diagnostics `sct send <type> <bytes...>` and `sct <type> <bytes...>`,
 * which exist to put exactly the typed bytes on the bus. Through sct_send() they would get two behaviours a diagnostic
 * must not have: (1) the dirty-field gate (`sct send 05 1a 02` silently suppressed when the shadow already holds 0x02,
 * the command still printing the bytes and then reading a reply that belongs to an earlier frame); (2) per-unit
 * substitution (`sct send 05 2c 12 34` rewritten to this radio's cal MOD_GAIN). Either way the printed bytes and the
 * wire disagree.
 * Note: sct_send_raw alone is not enough: it is below the trunk, so neither the gate nor the observer sees it, and the
 * engine shadow would describe a value the SCT no longer holds (the next legitimate gated write would be suppressed on
 * the strength of it). So forget the shadow too: "unknown" is always safe; it costs one redundant write. */
static void sct_raw_diag(uint8_t type, const uint8_t *fields, uint32_t n){
    sct_send_raw(type, fields, n);
    sct_modeshadow_invalidate();
}

/* The echo-wait: stock's PROCESS_MODE handshake. Stock's L2 field applier does not just send VOCODER_SEL and move on:
 * it sends field 0x10, then polls the SCT's pushed reply stream (sending nothing) for a frame carrying that field id,
 * one tick per iteration, and succeeds when the payload reads 0x00. Only then does it latch the new vocoder state, and
 * the applier's entry gate skips steps 8 (listen-arm), 9 (0x3d demod) and 0xd (0x3c+0x6b) until that latch reads
 * 0x10: three steps hang off this one acknowledgement. This is not the 0x23 query: it asks nothing and waits for the
 * echo stock waits for.
 * Non-matching frames are routed (sct_route_frame), as stock hands them to its reply parser, so a mid-call use cannot
 * swallow the traffic it waits alongside.
 * Instrumented on purpose: if the echo never arrives, that is itself the finding (the SCT never completing the
 * vocoder switch would explain three dead steps at once). So the outcome, the poll count, the last payload byte seen
 * for the field and the frames scanned are recorded. Returns 1 on echo, 0 on timeout. */
static uint16_t g_rx_echo_polls  = 0;      /* poll iterations before the echo, not milliseconds: one iteration is a
                                            * frame read when RDY is already low (a 50-iteration guard took 99 ms) */
static uint8_t  g_rx_echo_hit    = 0;      /* 1 = the last wait saw the echo */
static uint8_t  g_rx_echo_last   = 0xff;   /* last payload byte seen for the field; 0xff = none */
static uint16_t g_rx_echo_frames = 0;      /* inbound frames scanned during the wait */
static uint16_t g_rx_echo_nhit   = 0, g_rx_echo_nmiss = 0;   /* cumulative across arms */
/* Raw first-frame capture: what the first scanned frame actually is (type, field id, payload), not only whether it
 * matched. If it is not really `0x10 00`, the SEEN is bogus (an empty FIFO gives frames=0 and a timeout for every
 * field, 0x10 included, so a negative control alone proves nothing). */
static uint8_t g_rx_echo_f_type = 0xff, g_rx_echo_f0 = 0xff, g_rx_echo_f1 = 0xff;
static uint8_t g_rx_echo_flen = 0, g_rx_echo_got1 = 0;

/* max_ms is a time budget in milliseconds (DWT-timed), not a poll count: a pass returns immediately whenever RDY is
 * already low, so a poll-count budget runs out early by an amount set by code speed. The whole-arm ceiling
 * (arm_budget_left, ARM_TOTAL_MS, g_boot_ms) still bounds every arm. */
static int sct_wait_field_echo(uint8_t fld, uint8_t want, uint16_t max_ms){
    /* Real time, as stock (its field reader spends a 1 us delay per iteration). A pass-count budget makes the wait's
     * duration a function of code speed: 400 polls for the VOCODER_SEL=0x04 load ended after ~1.2 s while the load
     * takes ~1.575 s (g_fieldpol), so the arm sent VOCODER_SEL=0x10 into the load, and whether the SCT survived
     * depended on code layout (some builds hung: a spurious LC 0x77 report, then RDY never asserted again).
     * Note: not the same size as stock's. Stock's 50000-poll VOCODER_SEL wait is ~50 ms plus reader time, not
     * seconds; the 2500 ms here is this firmware's own ceiling for the AMBE load (where stock covers that load is an
     * open question). */
    const uint32_t t_start = DWT_CYCCNT, budget_cyc = (uint32_t)max_ms * CYCLES_PER_MS;
    if(g_hring.armed == 2u){ hring_rearm(); g_hring.armed = 3u; }   /* `sct ring echo`: record passes from here */
    hring_note('E', fld); hring_note_ctx();   /* and which context is waiting */
    uint8_t prev = g_sct_nodrain, prev_w = g_sct_in_wait;
    g_sct_nodrain = 1;                     /* do not drain the very echo being waited for */
    /* A NAK read here was waited for (it is not `nak-undrained`). The wait still runs to its budget on a NAK: stock's
     * field reader matches only its own field and hands every other frame, a 0x17 included, to the parser, so
     * stopping early would be a deviation. */
    g_sct_in_wait = 1u;
    g_rx_echo_hit = 0; g_rx_echo_polls = 0; g_rx_echo_last = 0xff; g_rx_echo_frames = 0;
    g_rx_echo_f_type = 0xff; g_rx_echo_f0 = 0xff; g_rx_echo_f1 = 0xff;
    g_rx_echo_flen = 0; g_rx_echo_got1 = 0; g_lag_saw = 0u;
    for(uint16_t t = 0; (uint32_t)(DWT_CYCCNT - t_start) < budget_cyc && !g_sct_dead; t++){   /* a dead chip will never echo */
        const uint8_t pass_edge = (GD_IDR & HPI_RDY) ? 0x80u : 0x00u;   /* RDY high at entry =
                                                                         * the wait catches an edge */
        const uint32_t pass_stale = g_sct_stale_aborts;
        uint8_t pass_frames = 0;
        if(hpi_wait_ready_ms(1)){
            if(g_hring.armed == 1u) hring_note('w', 1);    /* marker: the wait returned ready (byte mode) */
            if(g_hring.armed == 3u) g_hring.armed = 4u;   /* pass mode: classify this pass's first byte */
            GD_BRR = HPI_CS;
            uint8_t type, f[40]; int len = 0;   /* 40 = a full CHAN_D delivery (38 B) */
            for(int k = 0; k < 8 && sct_rd_frame(&type, f, (int)sizeof f, &len); k++){
                g_rx_echo_frames++; if(pass_frames < 15u) pass_frames++;
                hring_note('F', len >= 1 ? f[0] : 0xffu);
                if(!g_rx_echo_got1){                    /* raw capture of the first frame seen */
                    g_rx_echo_got1 = 1; g_rx_echo_f_type = type; g_rx_echo_flen = (uint8_t)len;
                    g_rx_echo_f0 = (len >= 1) ? f[0] : 0xff;
                    g_rx_echo_f1 = (len >= 2) ? f[1] : 0xff;
                }
                if(len >= 1 && f[0] != fld && sct_lag_fid(f[0])) g_lag_saw = 1u;   /* another recent command's echo */
                if(len >= 1 && f[0] == fld){
                    g_rx_echo_last = (len >= 2) ? f[1] : 0xfe;   /* 0xfe = field seen, no payload */
                    if(len >= 2 && f[1] == want){ g_rx_echo_hit = 1; break; }
                }
                /* Route the non-matching frames, do not bin them: a mid-call use (the call-active VOCODER_SEL echo)
                 * otherwise swallows the traffic it waits alongside, e.g. a `01:05` CHAN_D request. Stock hands
                 * non-matching frames to its reply parser. */
                else sct_route_frame(type, f, len);   /* the one inbound route */
                if(len >= 2) cd_note(f[0], f[1]);   /* keep it in the timeline either way */
            }
            GD_BSRR = HPI_CS; hpi_data_in();
            const uint8_t first84 = (g_hring.armed == 5u) ? 0x10u : 0x00u;
            if(g_hring.armed >= 4u && g_hring.armed <= 6u) g_hring.armed = 3u;
            hring_note('p', (uint8_t)(pass_edge | first84 | (g_sct_stale_aborts != pass_stale ? 0x20u : 0u) | pass_frames));
        } else hring_note('p', (uint8_t)(pass_edge | 0x40u));
        if(g_rx_echo_hit){ g_rx_echo_polls = t; break; }   /* Note: POLLS, not ms (see the header) */
        /* No wdt_kick() of its own: every pass calls hpi_wait_ready_ms(1), which kicks the IWDG once per ms, so the
         * watchdog is fed for the whole wait. What bounds the wait is the real-time budget above (max_ms of DWT) and
         * the whole-arm ceiling (arm_budget_left, arm_table.inc.c), not the IWDG. A wait must be made short enough to
         * be safe, never made unkillable so it can be long. */
    }
    g_sct_nodrain = prev; g_sct_in_wait = prev_w;
    hring_note(g_rx_echo_hit ? 'H' : 'M', g_rx_echo_last);   /* marker: echo outcome */
    if(g_rx_echo_hit) g_rx_echo_nhit++; else g_rx_echo_nmiss++;
    sct_lag_note(g_rx_echo_hit, g_lag_saw);
    return g_rx_echo_hit;
}


/* One cursor over a {TYPE, LEN, payload...} table. Every walker that replays a table uses it, so they agree on bounds
 * checking: a loop shaped `while(q < tab+sizeof(tab))` with no truncation guard lets a short final record walk the
 * cursor past the end of the table, reading whatever follows it in flash. Today's tables are well-formed (g_dmr_init
 * consumes 421/421), but a hand-edited capture table is one mis-edited length byte away from that.
 * This unifies the mechanism only: policy (per-unit substitution, ACK wait, settle) stays at each call site, where it
 * is visible and argued for. For a well-formed table the wire bytes are unchanged.
 * The payload is exposed as a const pointer into the table. A walker that edits (the dPMR knobs, the DMR_CC patch)
 * copies into its own buffer first, and must check `n` against that buffer before copying: a loop that copies at most
 * sizeof(buf) bytes and then sends `n` transmits uninitialised stack for an oversized record. */
typedef struct { const uint8_t *p, *e; uint8_t t, n; const uint8_t *pay; } sct_rec_t;

static void sct_rec_init(sct_rec_t *c, const uint8_t *tab, uint32_t sz){
    c->p = tab; c->e = tab + sz; c->t = 0; c->n = 0; c->pay = 0;
}
static int sct_rec_next(sct_rec_t *c){
    if(c->p + 2 > c->e) return 0;                 /* no room for {TYPE,LEN} */
    c->t = *c->p++; c->n = *c->p++;
    if(c->p + c->n > c->e){ c->p = c->e; return 0; }   /* truncated record -> STOP, never overrun */
    c->pay = c->p; c->p += c->n;
    return 1;
}
/* fwd decls: sct_status_send (audio.inc.c) and sct_replay_init (audio.inc.c, used by `sct validate`) are defined later
 * in the TU. codec_wr_p is a macro (devcheck.inc.c) that tags the caller; the real function, codec_wr_p_at, is
 * declared there. */
static void sct_status_send(const uint8_t *f, uint32_t n);
static void sct_replay_init(void);

static void cmd_hpi(int argc, char *argv[])
{
    hpi_ensure();
    char *s = argc>1 ? argv[1] : "";
    if (streq(s,"rd")){
        GD_BRR=HPI_CS; puts_("byte = "); puthex(hpi_read_byte(),2); GD_BSRR=HPI_CS; putc_('\n');
    } else if (streq(s,"wr")&&argc>2){
        /* the raw pokes refuse instead of truncating or defaulting (`hpi wr 100` must not put 0x00 on the bus) */
        int o=1; uint32_t v=parse_num(argv[2],&o);
        if(!o || v > 0xFFu){ puts_("hpi wr: REFUSED — byte hex 00..FF\n"); return; }
        GD_BRR=HPI_CS; hpi_write_byte((uint8_t)v); GD_BSRR=HPI_CS; puts_("ok\n");
    }
    else if (streq(s,"delay")&&argc>2){ int o=1; uint32_t v=parse_num(argv[2],&o);
        if(!o || v > 0xFFFFu){ puts_("hpi delay: REFUSED — hex 0..FFFF\n"); return; }
        g_hpi_delay=v; puts_("ok\n"); }
    else puts_("usage: hpi rd|wr <b>|delay <n>\n");
}
/* ---- SCT mode entry: the stock boot-loader download ------
 * The SCT runs no protocol until the host streams it a 1024-word (2048-byte) boot loader over the HPI after reset
 * (16-bit, low byte first: the stock byte stream is replayed as-is). The blob is embedded (sct_blob.h, extracted from
 * the stock image), so the download is self-contained: the DFU bootloader mass-erases the app region, so a pointer
 * into the stock image's flash would read 0xFF and stream noise. The mode framing patches a few bytes
 * (0x34c/0x352/0x45c-d) to select DMR/DPMR/analog. After the load the SCT replies 17 01 (app loaded) / 17 00 (no app).
 * `sct boot <mode> <addr>` overrides the source pointer. */
#include "sct_blob.h"
static const uint8_t *g_sct_blob = sct_boot_blob;
/* Stock SCT enable straps + reset. A bare PD6 pulse is not enough: the SCT boot ROM also needs PA8/PC6 high (enable
 * straps) + PC7/PC12/PD1/PD7 low and the 100/100/500 ms PD6 timing, or a byte-perfect download still returns 17 00
 * (no app). */
static void rf_cfg_out(uint32_t port,uint32_t pin);   /* fwd-decl (defined below in the RF section) */
static void rf_msdelay(uint32_t ms);                  /* fwd-decl (defined below in the RF section) */
/* The SCT generation counter: the structural end of inherited state. Every SCT hardware reset bumps it, in
 * sct_new_lifetime(), which every reset path calls, so any path that resets the chip advances it whether or not its
 * author remembers an invalidation call. hw_converge_locked() latches the generation it last converged against and
 * force-invalidates the entire shadow when it changes. A counter, not more invalidate calls: invalidate-at-each-reset-
 * site is a convention, and a missed multi-byte record (0x39/0x3d/0x7a) sends a cold `hw txaes` on air 3 kHz off and
 * 2.1x over-deviated. A generation check at the single point where "send only changed fields" is decided cannot be
 * forgotten by a future field or a future reset path: the engine refuses to trust a shadow from a previous lifetime. */
static volatile uint32_t g_sct_gen = 0;
/* The analog receiver is RUNNING in this SCT lifetime: the analog channel entry (g_sct_init, sct_replay_init) ends at
 * PROCESS_MODE 80, WORK_MODE 01, CARRIER_READY 02 and stamps this; the receiver idle (dmr_drv_rx_leave) clears it. It
 * is the chip's state, not g_mode. A DMR boot runs that entry while g_mode already reads DMR (radio_cfg_load sets it
 * from the settings), so a DMR arm that asked only g_mode sent the cold table (00 2d 01, 05 79, 00 10 04) onto a
 * running analog receiver: the SCT then went silent ~1.94 s on 00 10 04 and restarted (17 01) — 23 of ~571 flash
 * boots, 11-05..12-08, five radios (23 of the 39 fault-boot rings that reach the arm). #159: the FM->DMR failure #352
 * fixed for the switch (dmr_drv_arm). */
static uint8_t  g_sct_ana_rx = 0u;
static uint32_t g_sct_ana_rx_gen = 0u;
static int sct_ana_rx_live(void){ return g_sct_ana_rx && g_sct_ana_rx_gen == g_sct_gen; }

/* One SCT lifetime, whoever pulses PD6. Every PD6 pulse (sct_reset_stock, rf_poweron's in rf.inc.c) must call this:
 * a reset without the bookkeeping puts the chip back in its boot loader while g_sct_gen, the mode shadow and the wire
 * epoch still describe the running DMR app, so the service's next arm runs the short re-arm on an unloaded chip (9
 * echo waits over RDY-asserted / dry FIFO, 200 ms each) and leaves the radio deaf with nothing to restart it.
 * Who started each lifetime: each new lifetime costs a full re-arm (boot_arm can hold g_bus ~6 s), so the last
 * SCTLIFE_N lifetimes keep when (g_boot_ms), why, the thread (0 console, 1 service, 2 idle; 9 = pre-kernel) and the
 * console command in progress. Printed by `dmr2 stat` beside sctgen. */
#define SCTLIFE_N 8u
typedef struct { uint32_t at_ms; const char *why; uint8_t th; char cmd[16]; } sctlife_t;
static sctlife_t g_sctlife[SCTLIFE_N];
static uint32_t  g_sctlife_n;
static void sctlife_ctx(uint32_t *at_ms, uint8_t *th, char *cmd, unsigned n);   /* kernel.inc.c: when/who/which command */
static void sct_new_lifetime(const char *why)
{
    { sctlife_t *e = &g_sctlife[g_sctlife_n % SCTLIFE_N]; unsigned i;
      (void)i; e->why = why; sctlife_ctx(&e->at_ms, &e->th, e->cmd, sizeof e->cmd); g_sctlife_n++; }
    g_sct_gen++;                   /* new SCT lifetime: everything the engine believes is now void */
    hring_note('R', (uint8_t)g_sct_gen);   /* marker: an SCT hardware reset */
    g_sct_unsol_rst = 0; g_sct_dead = 0;   /* a new lifetime starts undead: re-judged from its own traffic */
    rx_callslot_forget();                  /* a reset SCT holds no CALL_SLOT from us and owes no answer */
    g_sct_out_rn = 0u;                     /* nothing the old lifetime sent is outstanding in the new one */
    g_sct_boot_status = 0;         /* not loaded until sct_boot_stream says so: a stale 0x01 after a PD6
                                    * reset names the app on the status bar and lets tone_sct_ready() send LOCAL_TONE
                                    * into the boot loader. sct_boot()'s cached path is unaffected in outcome: a reset
                                    * chip fails sct_answers() and is reloaded either way. */
    g_sct_rpt_reload = 0u; g_sct_rpt_rearm = 0u;   /* a self-report of the old lifetime asks nothing of the new one:
                                    * acted on later it resets a healthy, freshly loaded chip (a 2nd
                                    * reload, seconds deaf) */
    g_sct_realign_due = 0u;        /* a 0x0f NAK of the old lifetime owes the new one no pad byte: the boot stream
                                    * (hpi_boot_chunk) never reaches the frame writer that clears it, so the first frame
                                    * of a fresh, aligned chip would be preceded by a stray 0x00 */
    wire_epoch_reset(why);         /* new lifetime = new wire epoch; see THE WIRE ARBITER */
    sct_modeshadow_invalidate();   /* SCT state unknown after a reset */
}
static void sct_reset_stock(void)
{
    sct_new_lifetime("sct reset");
    hpi_ensure();                                     /* PD2/3/4 out, PD5 in-PU, PD6 out */
    rcu_gpio_on(0); rcu_gpio_on(2);                   /* GPIOA + GPIOC clocks: without them the PA8/PC6 strap
                                                       * writes are silent no-ops */
    rf_cfg_out(0,8);                                   /* PA8 out */
    rf_cfg_out(2,6); rf_cfg_out(2,7); rf_cfg_out(2,12);/* PC6/PC7/PC12 out */
    rf_cfg_out(3,1); rf_cfg_out(3,7);                  /* PD1/PD7 out */
    REG(0x40010810u)=(1u<<8);                          /* PA8  HIGH = SCT enable strap  (GPIOA BSRR) */
    GD_BSRR = HPI_CS|HPI_NWR|HPI_NRD;                  /* PD2/3/4 idle HIGH */
    GD_BRR  = (1u<<1)|(1u<<7);                         /* PD1/PD7 LOW */
    REG(0x40011014u)=(1u<<12)|(1u<<7);                 /* PC12/PC7 LOW  (GPIOC BRR) */
    REG(0x40011010u)=(1u<<6);                          /* PC6  HIGH = SCT power/enable  (GPIOC BSRR) */
    rf_msdelay(SCT_RESET_SETTLE_MS);
    GD_BSRR = HPI_RST;                                 /* PD6 HIGH */
    rf_msdelay(SCT_RESET_SETTLE_MS);
    GD_BRR  = HPI_RST;                                 /* PD6 LOW  = hold SCT in reset */
    rf_msdelay(SCT_RST_HOLD_MS);
    GD_BSRR = HPI_RST;                                 /* PD6 HIGH = release -> boot mode (awaits 1024 words) */
    /* As stock: after reset-release, PC12 -> input with pull-down. A hardware-snapshot diff found this the one config
     * delta in the SCT strap region: stock releases PC12, where it would otherwise stay driven low from the strap; if
     * PC12 is also a functional SCT signal, holding it low after reset could matter. (Off if g_pc12_release=0.) */
    if(g_pc12_release){
        { uint32_t pm = mon_irq_save();     /* GPIOC CRH is shared (PC8/9 encoder, PC10/11 BT UART): masked */
          REG(0x40011004u) = (REG(0x40011004u) & ~(0xFu<<16)) | (0x8u<<16);  /* GPIOC CRH: PC12 = input PU/PD */
          mon_irq_restore(pm); }
        REG(0x40011014u) = (1u<<12);                                        /* GPIOC BRR: PC12 ODR=0
                                                                             * -> pull-down (as stock) */
    }
    rf_msdelay(SCT_PRE_STREAM_MS);                                  /* settle before streaming */
}
/* CS-framed boot transactions. Stock streams the personality as a sequence of independent CS-framed transactions: it
 * pulses CS low->high around each blob chunk (CS low -> per-byte nWR -> CS high) and around each type-4
 * "program-packet" control byte. Holding CS low for the whole stream means the control bytes (0xA1/0x62/0x04 for DMR,
 * 0xF2/0xCB for dPMR) are never presented as their own CS-framed commands, so the app select is malformed: boot 2
 * (dPMR) goes silent and boot 1 (DMR) NAKs config fields with errcode 6, while boot 0 (analog, no control bytes)
 * works because a single continuous chunk is stock's single CS-framed chunk. These helpers are stock's framing. */
static void hpi_boot_chunk(const uint8_t *p, uint32_t n){   /* one CS-framed blob chunk (as stock) */
    GD_BRR = HPI_CS; hpi_data_out();
    for(uint32_t i=0;i<n;i++) hpi_wb_raw(p[i]);
    GD_BSRR = HPI_CS;
}
static void hpi_boot_ctrl(uint8_t v){                        /* one CS-framed type-4 control byte (as stock) */
    GD_BRR = HPI_CS; hpi_data_out();
    hpi_wb_raw(v);
    GD_BSRR = HPI_CS;
}
/* Blob download + app-loaded poll only (the SCT must already be reset and released, awaiting 1024 words). Split out
 * to match stock's order: reset-release the SCT, bring up the AT1846S/analog path, then stream the blob, instead of
 * streaming into a barren context immediately after reset. */
static int sct_boot_stream(int mode)
{
    sct_modeshadow_invalidate();   /* the SCT reboots here -> its mode state is unknown; never
                                    * suppress the next write */
    const uint8_t *b = g_sct_blob;
    /* as stock: each chunk + each control byte is its own CS-framed transaction */
    switch (mode) {
      case 0: hpi_boot_chunk(b,0x800); break;
      case 1: hpi_boot_chunk(b,0x34c); hpi_boot_ctrl(0xA1); hpi_boot_chunk(b+0x34d,5);
              hpi_boot_ctrl(0x62); hpi_boot_chunk(b+0x353,0x10a); hpi_boot_ctrl(0x04);
              hpi_boot_chunk(b+0x45e,0x3a2); break;
      case 2: hpi_boot_chunk(b,0x45c); hpi_boot_ctrl(0xF2); hpi_boot_ctrl(0xCB);
              hpi_boot_chunk(b+0x45e,0x3a2); break;
      case 3: hpi_boot_chunk(b,0x34c); hpi_boot_ctrl(0xA4); hpi_boot_chunk(b+0x34d,5);
              hpi_boot_ctrl(0x72); hpi_boot_chunk(b+0x353,0x4ad); break;
      /* mode 4 = the vendor-exact dPMR personality. Sicomm's own SCT3252.BootFromSystem() patches [0x34c]=0xA1,
       * [0x352]=0x72 (dPMR) or 0x62 (DMR), [0x45d]=0x04: vendor dPMR is byte-for-byte mode 1 with the one protocol
       * discriminator at 0x352 flipped 0x62->0x72. Mode 3 is a different construction (0xA4, and no 0x45d patch) and
       * is what the dPMR/CHAN_D work here uses. */
      case 4: hpi_boot_chunk(b,0x34c); hpi_boot_ctrl(0xA1); hpi_boot_chunk(b+0x34d,5);
              hpi_boot_ctrl(0x72); hpi_boot_chunk(b+0x353,0x10a); hpi_boot_ctrl(0x04);
              hpi_boot_chunk(b+0x45e,0x3a2); break;
      /* mode 5 = hybrid: AnyTone's CHAN_D-enabling bytes (0x34c=0xA4, no 0x45d patch) with the DMR discriminator
       * (0x352=0x62). 0x352 alone does not gate the MCU voice route (bench: mode 3, A4/72/-, delivers CHAN_D 48/48/48;
       * mode 4, A1/72/04, delivers 0/0/0), so 0x34c and/or the 0x45d patch are the gate; if so, this is DMR + a CHAN_D
       * tap. */
      case 5: hpi_boot_chunk(b,0x34c); hpi_boot_ctrl(0xA4); hpi_boot_chunk(b+0x34d,5);
              hpi_boot_ctrl(0x62); hpi_boot_chunk(b+0x353,0x4ad); break;
      /* mode 6 = BootFromUser3Flash (from Sicomm's SCT3252.cs). The vendor names every patch combination; these map as
       * 0=BootFromUserFlash, 1=BootFromSystem, 2=BootloaderHPI (not dPMR: it NOPs word[0x22e] to 0xCBF2 and parks in
       * the HPI download loop), 3=BootFromUser2Flash (the bench-confirmed dPMR). User3 is a fourth boot source:
       * [0x34c]=0xA7, [0x352]=0xE2, no 0x45d patch, the same shape as mode 3. */
      case 6: hpi_boot_chunk(b,0x34c); hpi_boot_ctrl(0xA7); hpi_boot_chunk(b+0x34d,5);
              hpi_boot_ctrl(0xE2); hpi_boot_chunk(b+0x353,0x4ad); break;
      default: return -3;
    }
    hpi_data_in();
    /* The digital (DMR/dPMR) app is pulled from the SCT's own on-chip flash after the stream, so it takes time to load
     * (analog replies 17 00 at once). Poll, with settle delays, for the app-loaded reply (status 01/0a, as stock's
     * matcher) within SCT_APP_WAIT_MS. */
    rf_msdelay(SCT_APP_LOAD_MS);                          /* let the SCT begin loading its on-chip app */
    int last=-1;
    dwt_on(); g_sct_boot_app_ms = 0;
    const uint32_t app_t0 = DWT_CYCCNT;
    while (!dwt_passed(app_t0, SCT_APP_WAIT_MS * CYCLES_PER_MS)) {   /* see SCT_APP_WAIT_MS */
        if (!hpi_wait_ready()){ rf_msdelay(SCT_APP_POLL_STEP_MS); continue; }
        GD_BRR=HPI_CS; int prev=-1;
        for (int i=0;i<48;i++){ uint8_t v=hpi_read_byte();
            if (prev==0x17){ last=v;                       /* remember status */
                if (v==0x01 || v==0x0a){ GD_BSRR=HPI_CS; g_sct_boot_status=v;
                    g_sct_boot_app_ms = (DWT_CYCCNT - app_t0) / CYCLES_PER_MS + 1u;   /* +1: 0 means "never" */
                    return v; } }  /* app LOADED -> done */
            prev=v; }
        GD_BSRR=HPI_CS;
        rf_msdelay(SCT_APP_POLL_STEP_MS);
        /* keep waiting: 17 00 is just the boot handshake; the app-loaded 17 01 comes LATER */
    }
    g_sct_boot_status=last;
    return last;                                  /* app never loaded -> last status (00) or -1 timeout */
}
/* Load-once personality. Stock streams the personality once at first boot; every later mode entry does only a soft
 * reconfigure (the reply buffer + the HPI GPIO) and skips the re-download. A hard reset (PD6) + re-stream on every
 * entry corrupts the SCT's DMR state: a fresh `sct boot 0` ACKs PROCESS_MODE=0x82 (DMR L2 function present), but after
 * repeated reboots it returns 17 0e "function not loaded" and the TX collapses to a plain carrier. So: full reset +
 * stream only on the first load or a real mode change; on re-entry (same mode, app loaded) just the light HPI re-init,
 * returning the cached status. `sct boot <mode>` sets g_sct_force_reload to force a full reload for recovery or
 * re-validation. */
static uint8_t g_sct_loaded = 0;                  /* personality streamed and app-loaded (as stock's latch) */
static int     g_sct_loaded_mode = -1;            /* which personality is currently live */
static uint8_t g_sct_force_reload = 0;            /* one-shot: force the full reset+stream (recovery/validation) */
static void hw_shadow_invalidate(void);   /* defined in engine.inc.c (same TU) */
static void sct_warm_invalidate(void);    /* defined in voice.inc.c (same TU) */
/* Read-only liveness: does the SCT identify itself? (type-0x23 query, field 0x30 -> "SCT3258TD "). It calls nothing
 * but sct_query(), so it is an SCT primitive and lives beside one (boot_arm_service, mode_dmr.inc.c, also calls it),
 * which also makes it linkable from the schedhost host check, which compiles sct.inc.c but not mode_dmr.inc.c. */
static int sct_answers(void){
    uint8_t b[16];
    if(g_sct_dead) return 0;   /* a restart loop answers every query with 0x04: asking again is the storm */
    return sct_query(0x30, b, (uint8_t)sizeof b, 200) > 0;
}
static int sct_boot(int mode)                     /* load-once: full reset+stream only when needed */
{
    sct_modeshadow_invalidate();   /* the SCT reboots here -> its mode state is unknown; never
                                    * suppress the next write */
    g_dmr_primed = 0u;   /* any personality (re)load invalidates the DMR channel prime; hw_dmr_entry re-sets it */
    /* The latch is not the chip: ask it. g_sct_loaded is set here on a successful stream, but a PD6 pulse hardware-
     * resets the SCT outside sct_boot() (rf_poweron() behind `rf full`/`rf wait`/`rf on`, and `sct reset`), and nothing
     * clears the latch there. Trusted alone, it takes the early return, skips the re-stream, and the DMR entry fires
     * WORK_MODE_RX/CHAN_D/CARRIER at a chip sitting in boot mode (the E-0201 errcode 0x0c "chip not activated" storm).
     * Reproducible with no key-down: `sct boot 0` -> `sct query 30` answers "SCT3258TD" -> `rf full` -> `sct ensure 0`
     * reports "already loaded" -> `sct query 30` gets no reply.
     * So validate, do not invalidate: sct_answers() is the same read-only liveness probe boot_arm_service trusts. If
     * the chip no longer answers, fall through to the full reset+stream.
     * Note: not at the reset sites. Invalidating inside rf_poweron() causes a boot loop: it runs 3x in the pre-USB boot
     * sequence. This guard short-circuits on g_sct_loaded, which is 0 for the whole boot (audio_boot_seq loads via
     * sct_boot_stream(), which never sets the latch), so sct_answers() is not called until a re-entry after the first
     * successful sct_boot. The cost on the hot path is one bounded query a healthy SCT answers in ms; the 200 is a time
     * budget in ms (see sct_query). */
    if (g_sct_loaded && g_sct_loaded_mode==mode && !g_sct_force_reload
        && (g_sct_boot_status==0x01 || g_sct_boot_status==0x0a)
        && sct_answers()){                        /* the latch claims loaded: make the chip confirm it */
        hpi_ensure();                             /* stock soft-reconfigure: re-init host HPI GPIO only — NO PD6, NO re-stream */
        return g_sct_boot_status;                 /* the SCT keeps its loaded personality + accumulated DMR state */
    }
    g_sct_force_reload = 0;
    sct_reset_stock();                            /* straps + PD6 pulse -> SCT boot mode, awaits 1024 words */
    g_sct_loaded = 0;   /* our reset: nothing is loaded until the stream below says so. A failed reload that left the
                         * old claim standing (loaded=1, mode=1) would make boot_arm_service see the wrong bank on every
                         * arm and reload again and again. Success sets it back. */
    int r = sct_boot_stream(mode);
    /* 2 ms, as stock: stock sends its first command 2.16 ms after the ready signal. 17-01 (errcode 0x01) is "CT3258 is
     * ready to receive command from the host" (CT3258 Table 1-20), not a busy NAK, and sct_boot_stream() already waits
     * for it (SCT_APP_WAIT_MS, an event wait), so the SCT has said it is ready by now.
     * Note: unproven on the bench. A symptom once read as three busy NAKs may have been real even though that diagnosis
     * was wrong; the RX path is intermittent, so this needs repeats to validate, not one run. */
    rf_msdelay(2);
    /* Invalidate the engine shadow. sct_reset_stock() + the personality re-stream put every SCT field back to its
     * defaults, but the engine's shadow still holds the previous values; a dirty-field engine then emits nothing on the
     * next converge ("already correct"), and the SCT stays at defaults while every write is ACKed (after arming WM=0x03
     * the SCT read back WORK_MODE=0x00). Only the full-reset path invalidates: the early return above does not reset
     * the SCT (it keeps its loaded personality + state), so its shadow is still valid. */
    hw_shadow_invalidate();
    /* Same for the warm-SCT marker. g_sct_warm means "the SCT already has the full DMR canon, so the TX entry may send
     * only the short warm subset"; after a full reset + re-stream that is false by construction (a warm subset sent to
     * a freshly reset SCT gives `62 slots / 0 relayed / ACT=0`). */
    sct_warm_invalidate();
    if (r==0x01 || r==0x0a){ g_sct_loaded=1; g_sct_loaded_mode=mode; }  /* mark loaded on success */
    return r;
}
/* ===== LOCAL_TONE (field 0x1f): stock's own local-beep mechanism =========================
 *
 * The single LOCAL_TONE sender in this firmware. `sct tone` (the analog-path diagnostic) and the UI tone framework in
 * tones.inc.c both go through here, so there is one construction of this descriptor and one place a mistake in it can
 * live.
 *
 * From the stock D878 (the spec): a beep is SCT command 0x16, whose handler builds the descriptor below and queues it
 * as field 0x1f, dispatched with a 200 budget.
 *
 * DESCRIPTOR (17 bytes, after the field id), the byte offsets stock's builder stores:
 *     [0]     level | gate     0x7f when on, 0x00 when off, always OR 0x80
 *     [1..2]  tone 1 frequency, big-endian
 *     [3..4]  tone 2 frequency == tone 1  => a single tone, not a dual-tone pair
 *     [9,10]  0x20, 0x20       levels
 *     [13]    0xff             duration hi: effectively "run until told to stop"
 *
 * Why the other bytes are zero, and why that is safe rather than a guess: stock's builder reserves the frame and
 * stores exactly the eight bytes above, with no memset and no struct copy (checked in the disassembly, not just the
 * decompiler). So stock ships whatever the previous stack frame left in [5..8], [11..12] and [14..16], and its tones
 * work regardless: those bytes are don't-care to the SCT for a single tone, and zero is inside the range stock emits.
 *
 * The packet TYPE is mode-dependent, as in stock, where it is a RAM variable shared by 37 field senders and set to 5
 * in DMR: 0x05 in DMR, 0x00 in analog/idle (both vendor rows read `61 00 12 00 1F ...`). A constant is wrong either
 * way: 0x05 is refused in analog (E-0201 `05/1f` errcode 0x0c, "chip not activated"), 0x00 is refused in DMR (errcode
 * 0x04, "unknown command error"), and the radios boot-arm into DMR, so every real beep failed. hw_wire_type() /
 * hw_sct_type() model the variable; this is the one source of truth for the wire type. */
static uint8_t hw_wire_type(uint8_t field);   /* fwd: engine.inc.c, same TU, included after this */

/* Start (on=1) or stop (on=0) the SCT's local tone at `hz`. Returns 1 if the SCT answered, 0 if it
 * did not. A rejected field is captured as E_SCT_NAK by sct_wait_drain_f itself, so a caller that
 * ignores the return still cannot turn a NAK into a silent no-op. */
static int sct_local_tone(uint16_t hz, int on)
{
    uint8_t d[18];
    for (unsigned i = 0; i < sizeof d; i++) d[i] = 0;
    d[0]  = 0x1F;                                       /* field id: LOCAL_TONE                     */
    d[1]  = (uint8_t)(on ? (0x7Fu | 0x80u) : 0x80u);    /* desc[0]  level | gate                    */
    d[2]  = (uint8_t)(hz >> 8); d[3] = (uint8_t)hz;     /* desc[1..2] tone 1, BIG-ENDIAN            */
    d[4]  = (uint8_t)(hz >> 8); d[5] = (uint8_t)hz;     /* desc[3..4] tone 2 = tone 1               */
    d[10] = 0x20; d[11] = 0x20;                         /* desc[9..10] levels                       */
    d[14] = 0xFF;                                       /* desc[13] duration hi                     */
    sct_send(hw_wire_type(0x1F), d, sizeof d);   /* stock's per-mode type, never a constant */
    /* Accepted = it replied (bit0) and did not answer 0x17 with a nonzero errcode (bit1). A NAK is a reply, so "the SCT
     * replied" (`& 1`) alone scores a refused field as a success. */
    int r = sct_wait_drain_f("tone", SCT_ACK_MS, 4, 0, 0x1F);
    int acc = ((r & 1) && !(r & 2));
    tgate_note(&g_tgate, TGATE_LOCAL, on, acc, g_sct_gen, DWT_CYCCNT);   /* the gate's state, at the one writer */
    return acc;
}

/* Transmitted tone: SCT field 0x08 VOCODER_TONE, the sibling of sct_local_tone() and the opposite end of the audio
 * path. LOCAL_TONE (0x1f) drives the SCT's generator into the codec DAC, so only the operator hears it. VOCODER_TONE
 * is, in the vendor's words, the field that "force[s] the encoder to transmit a tone frame": the tone is synthesised
 * inside the vocoder, so it lands in the AMBE stream and the far end hears it.
 *
 * A facility, not a feature: it is not the roger beep (the receiving radio sounds its own cue instead, which costs no
 * air time, lets the listener choose the sound and works with a stock far end; see tones.inc.c's ROGER BEEP MODE
 * note). It is the mechanism for TBST and DTMF over DMR, and exercised by the `sct vtone` diagnostic. Do not wire it
 * into the un-key path: check_vocoder_tone.py fails the build if it is.
 *
 * No special case on the crypto side: the TX relay pulls finished AMBE frames off CHAN_D and encrypts them, and tone
 * frames arrive on that same path looking like any other voice frame.
 *
 * DESCRIPTOR: CT3258 Packet Interface s1.2.5, Tables 1-11/1-12/1-13, cross-checked byte for byte against stock:
 *   d[1] Tone Configuration  bit0 = tone on/off, bit1 = direction (0 near end, 1 far end),
 *                            bit2 = "16-bit frequency field follows" (never set, nor by stock)
 *   d[2] Tone Data           0x05..0x7A = single tone at value * 31.25 Hz. 0x80.. = DTMF/KNOX/etc.
 *   d[3] Amplitude           dB, vendor default -10 dB = 0xF6, the constant stock hardcodes.
 *
 * A deliberate deviation from stock (R-R2): stock uses this field for exactly one thing, DTMF over the air on a
 * mid-call keypress (Tone Data 0x80|digit). The single-tone range 0x05..0x7A is exposed too, which stock never uses:
 * a tone not meant as DTMF must not be DTMF ("#" sent as 0x8F is a "#", and repeaters and radios listening for DTMF
 * would decode it as a command). The single-tone range is the vendor's documented facility for this; the mechanism,
 * the layout and the amplitude are stock's, only the Tone Data value comes from the datasheet's formula. The DTMF
 * range is a separate entry point, sct_vocoder_dtmf(), which cannot express a single tone just as sct_vocoder_tone()
 * cannot express a DTMF code; both go through one descriptor builder (sct_vtone_desc), and the sequencing lives in
 * dtmf.inc.c.
 * Note: not proven on air. The bytes are gated against stock by check_vocoder_tone.py; that a far end hears them is
 * design, not a measurement (`sct vtone` mid-call, into a dummy load, would settle it). Stock's command dispatcher
 * also refuses this command in one state not yet identified, so even a silent result would need that eliminated. */
/* hz -> Tone Data, i.e. round(hz / 31.25) done in integers: hz/31.25 == hz*4/125. The clamp is the range: 0x05 =
 * 156.25 Hz, 0x7A = 3812.5 Hz. Deliberately no HZ_MIN/HZ_MAX #defines beside it: they would be a second copy of the
 * same two numbers. check_vocoder_tone.py pins these two against capture_legend.json. */
static uint8_t voctone_data(uint16_t hz)
{
    uint32_t td = (((uint32_t)hz * 4u) + 62u) / 125u;    /* +62 = round-to-nearest on a 125 divisor */
    if(td < 0x05u) td = 0x05u;
    if(td > 0x7Au) td = 0x7Au;
    return (uint8_t)td;
}

/* The one descriptor builder, shared by the single-tone entry point below and the DTMF one after it; neither owns a
 * copy of the layout, a hardware table gated against stock. `tonedata` is the raw Table 1-13 code and is the only
 * thing that differs between the two; everything else is stock's. check_vocoder_tone.py parses this function for the
 * id, the config byte, the amplitude and the length, so the pin follows the layout rather than either caller. */
static int sct_vtone_desc(uint8_t tonedata, int on, const char *who)
{
    uint8_t d[4];
    for (unsigned i = 0; i < sizeof d; i++) d[i] = 0;   /* every byte is written below; the zero-fill is this file's
                          * convention and check_local_tone treats its absence in the sibling as a defect (an
                          * unwritten descriptor byte becomes whatever the stack held) */
    d[0] = 0x08;                                        /* field id: VOCODER_TONE                   */
    d[1] = (uint8_t)(on ? 0x03u : 0x00u);               /* cfg: bit0 gate | bit1 FAR END (stock's)  */
    d[2] = on ? tonedata : 0x00u;                       /* Tone Data (Table 1-13), 0 when off       */
    d[3] = 0xF6;                                        /* amplitude -10 dB: vendor default, stock's */
    sct_send(hw_wire_type(0x08), d, sizeof d);   /* stock's per-mode type, never a constant */
    /* Accepted = it replied (bit0) and did not answer 0x17 with a nonzero errcode (bit1): a NAK is a reply. */
    int r = sct_wait_drain_f(who, SCT_ACK_MS, 4, 0, 0x08);
    int acc = ((r & 1) && !(r & 2));
    tgate_note(&g_tgate, TGATE_VOC, on, acc, g_sct_gen, DWT_CYCCNT);     /* the gate's state, at the one writer */
    return acc;
}

/* Single tone (Table 1-13 range 0x05..0x7A). Not stock's use of the field (see the deviation note above), and unable
 * to express a DTMF code: voctone_data() clamps to 0x7A. */
static int sct_vocoder_tone(uint16_t hz, int on)
{
    return sct_vtone_desc(voctone_data(hz), on, "vtone");
}

/* DTMF over DMR: stock's own use of this field, and a separate entry point on purpose. The two ranges must never be
 * confusable at a call site: a single tone that lands on a DTMF code is a DTMF code to every repeater and radio
 * listening for one, so the range is a wire-visible decision. sct_vocoder_tone() cannot reach 0x80+ (voctone_data
 * clamps at 0x7A) and this cannot reach below it (0x80 | idx&0x0F): the value ranges separate them.
 * Provenance, from the stock D878's tone player: its key-id -> index map decodes to a keypad and nothing else, then ORs
 * 0x80. Table 1-13: 0x80..0x8F = DTMF "0".."9","A".."D","*","#". Stock's map: <=10 -> id-1 (digits 0-9), 11 -> 14 (*),
 * 12 -> 15 (#), 19/20 -> 10/11 (A/B), 15/16 -> 12/13 (C/D), else 15: the same index order as here, confirmed
 * independently of the spec. */
static int sct_vocoder_dtmf(uint8_t idx, int on)
{
    return sct_vtone_desc((uint8_t)(0x80u | (idx & 0x0Fu)), on, "vdtmf");
}

/* The tick-paused byte wait is a deadline, not a poll count. `sct dlraw` / `sct wflash` pause SysTick (so the PA
 * interlock and the IWDG feed stop) and wait for each host byte; a fixed iteration bound runs for seconds unfed by the
 * watchdog on a slow poll. Same bound and same clock as dfu's DFU_RX_MS (DWT), and the IWDG is fed while it waits.
 * Returns 1 when a byte is ready, 0 at the deadline. */
#define SCT_PAUSED_RX_MS 2500u
static int sct_paused_rx_wait(void){
    uint32_t t0 = DWT_CYCCNT;
    while(!io_rx_ready()){
        usb_cdc_poll(); console_loop_alive(); wdt_kick_now();   /* the beat + the IWDG itself (wdt_kick's flag needs the tick) */
        if((uint32_t)((DWT_CYCCNT - t0) / CYCLES_PER_MS) >= SCT_PAUSED_RX_MS) return 0;
    }
    return 1;
}
/* The one console byte-list parser for raw SCT frames (`sct send`, `sct <type> ...`, `diag raw`): every token is a hex
 * byte 00..FF or the whole frame is refused (a typo must not become 0x00, `105` must not go out as 0x05, a bad token
 * must not be dropped to send a shifted frame, and a list longer than the buffer is not truncated). Prints its own
 * refusal. */
static int sct_parse_bytes(int argc, char *argv[], int from, uint8_t *out, uint32_t max, uint32_t *n, const char *who){
    *n = 0;
    for(int i = from; i < argc; i++){
        int ok = 1; uint32_t v = parse_num(argv[i], &ok);
        if(!ok || v > 0xFFu){ puts_(who); puts_(": bad byte '"); puts_(argv[i]); puts_("' (hex 00..FF) — nothing sent\n"); return 0; }
        if(*n >= max){ puts_(who); puts_(": too many bytes (max "); putdec(max); puts_(") — nothing sent\n"); return 0; }
        out[(*n)++] = (uint8_t)v;
    }
    return 1;
}
/* a console-given SCT boot blob: the whole 0x800-byte stream inside the GD32F303VG's 1 MB internal flash */
static int sct_blob_addr_ok(uint32_t a){ return a >= 0x08000000u && a <= 0x08100000u - 0x800u; }
static void cmd_sct(int argc, char *argv[])
{
    hpi_ensure();
    if (argc>2 && streq(argv[1],"get")){
        /* Synchronous field get, `sct get <field>`. `sct send 23 <field>` emits the right request (type 0x23 = GET),
         * but sct_send_raw drains and discards pending reply frames before every command (right for reply
         * correlation, fatal here), so it would throw away the answer it had just asked for; this sets the one flag
         * that prevents that.
         * What it unblocks: stock gates its EQ block on a readiness poll (read field 0x1b 10x at 200 us until it reads
         * 0x10), after which a 200 us ACK budget suffices, where a write to a still-busy baseband needs 55-100 ms.
         * Prove it on a known field before trusting it on 0x1b: `sct get 2c` must return the per-unit MOD_GAIN (0x0dac
         * on the bench radios). A GET that cannot read a value already known is not a GET (a positive control). */
        int o=1; uint8_t fld=(uint8_t)parse_num(argv[2],&o);
        if(!o){ puts_("bad field\n"); return; }
        uint8_t prev = g_sct_nodrain;
        g_sct_nodrain = 1;                       /* do not discard the reply about to be asked for */
        sct_raw_diag(0x23, &fld, 1);
        puts_("sct get 0x"); puthex(fld,2); puts_(" -> ");
        sct_show_reply(12);
        g_sct_nodrain = prev;
        return;
    }
    if (argc>2 && streq(argv[1],"send")){    /* raw SCT packet: `sct send <type> <b0> [b1 ...]`, to try WORK_MODE /
                                              * routing modes live (no reflash). Key uses:
                                              *   sct send 00 18 01 00 00  = WORK_MODE=RX (analog RX, no mic loop)
                                              *   sct send 00 18 03 11 00  = Audio-Loop=Codec (mic+demod loopback)
                                              *   sct send 00 1a 80        = PROCESS_MODE=Analog */
        int o=1; uint32_t t32=parse_num(argv[2],&o);
        if(!o || t32 > 0xFFu){ puts_("sct send: bad type (hex 00..FF) — nothing sent\n"); return; }
        uint8_t type=(uint8_t)t32, f[16]; uint32_t n=0;
        if(!sct_parse_bytes(argc, argv, 3, f, sizeof f, &n, "sct send")) return;
        sct_raw_diag(type, f, n);   /* genuinely raw: see sct_raw_diag */
        puts_("sct send TYPE=0x"); puthex(type,2); puts_(" ["); for(uint32_t i=0;i<n;i++){ puthex(f[i],2); putc_(' '); } puts_("]-> ");
        sct_show_reply(12);
        return;
    }
    if (argc>3 && streq(argv[1],"wflash")){
        /* `sct wflash <addr24> <nbytes>`: one vendor WritFlash block, as SCT3252.WritFlash builds it: field 0x94, TYPE
         * 3, payload [0x94, addr>>16, addr>>8, addr, len, <len data bytes>], len capped at 255, success = the reply's
         * last byte == 0.
         * Warning: the only command in the monitor that can write baseband flash. It writes one block and reports the
         * SCT's verdict; the erase is a separate command, issued deliberately (`sct eraseflash`). Nothing here erases,
         * and a block written without a preceding erase simply fails: the safe failure mode.
         * Note: addr and nbytes are parsed hex (parse_num convention) (R-M5). */
        int o=1; uint32_t addr = parse_num(argv[2],&o); uint32_t n = parse_num(argv[3],&o);
        if(!o || n==0u || n>255u){ puts_("usage: sct wflash <addr24-hex> <nbytes-hex 1..ff>\n"); return; }
        /* the block must fit the 24-bit SCT flash (an address past it would wrap to 0x000000) */
        if(addr > 0xFFFFFFu || addr + n > 0x1000000u){ puts_("sct wflash: REFUSED — the block must lie inside 0..FFFFFF — nothing written\n"); return; }
        static uint8_t f[261];
        f[0]=0x94; f[1]=(uint8_t)(addr>>16); f[2]=(uint8_t)(addr>>8); f[3]=(uint8_t)addr; f[4]=(uint8_t)n;
        if(tick_pause_refused()) return;
        uint32_t stk = SYSTICK_CTRL; SYSTICK_CTRL = SYSTICK_CSR_POLL;
        puts_("WFLASH-READY "); putdec(n); putc_('\n');
        uint32_t got=0; int timeout=0;
        while(got<n){
            if(!sct_paused_rx_wait()){ timeout=1; break; }
            if(timeout) break;
            f[5+got] = (uint8_t)io_getc(); got++;
        }
        wdt_kick_now();                    /* feed IWDG — the tick is paused */
        if(timeout){ SYSTICK_CTRL = stk; puts_("WFLASH-TIMEOUT after "); putdec(got); putc_('\n'); return; }
        /* Require a positive ACK: the vendor's contract (SCT3252.WritFlash) is the reply's last byte == 0. "No NAK bit"
         * is not success: a chip busy erasing and listening to nothing raises no NAK bit either (1160 consecutive false
         * OKs while 294 KB went nowhere, and a baseband flash bank was lost). No reply is its own, distinct outcome.
         * The pre-drain must not eat a pending WritFlash reply (g_sct_nodrain), and the reply may be late (the vendor
         * exposes a per-packet timeout in its own UI), so wait 12 s.
         * SysTick stays paused across the HPI transaction: the bus is bit-banged on GPIOD with CS held low for the
         * whole 266-byte frame, and the preemptive RTOS's SysTick also drives usb_cdc_poll, so a thread that touches
         * USB could preempt mid-frame and stretch the bit timing (`dfu recv` guards its critical section for the same
         * reason). The tick is restored only after the reply has been read. */
        g_sct_nodrain = 1;
        sct_send(0x03, f, 5u+n);
        g_sct_nodrain = 0;
        uint8_t rty=0, rfl[40]; int rlen=0, gotf=0, ackok=0;
        if(hpi_wait_ready_ms(12000u)){
            GD_BRR = HPI_CS;
            if(sct_rd_frame(&rty, rfl, (int)sizeof rfl, &rlen) && rlen>0){ gotf=1; ackok=(rfl[rlen-1]==0u); }   /* ROUTE-EXEMPT: SCT flash loader, not in a radio mode */
            GD_BSRR = HPI_CS; hpi_data_in();
        }
        SYSTICK_CTRL = stk;                          /* transaction + reply done: tick back on */
        puts_("WFLASH addr=0x"); puthex(f[1],2); puthex(f[2],2); puthex(f[3],2);
        puts_(" len="); putdec(n);
        if(!gotf)      puts_("  -> NO-REPLY\n");          /* not success: the SCT is not listening */
        else if(ackok){ puts_("  -> ACK ["); for(int i=0;i<rlen && i<8;i++){ puthex(rfl[i],2); putc_(' '); } puts_("]\n"); }
        else          { puts_("  -> BAD ["); for(int i=0;i<rlen && i<8;i++){ puthex(rfl[i],2); putc_(' '); } puts_("]\n"); }
        return;
    }
    if (argc>2 && streq(argv[1],"eraseflash")){
        /* `sct eraseflash <mode-hex>`: InitFlash(isStart=1, initType=<mode>), field 0x93 TYPE 0.
         * Warning: this erases baseband flash. Mode 7 = EraseUserFlashNoVocode (payload byte 0x0F).
         * Its own command because a bank erase takes seconds (the vendor allows 15 s, InitFlash_Timeout), while `sct
         * send` looks for a reply almost immediately: an erase through `sct send` reports "(no frame)", and data
         * streamed after it goes into a chip that is still erasing (which loses the bank). This waits up to 20 s for
         * the vendor contract: reply fields [0]==0x93 and [1]==0x00. */
        int o=1; uint32_t mode = parse_num(argv[2],&o);
        if(!o || mode>15u){ puts_("usage: sct eraseflash <mode 0..f>  (7 = EraseUserFlashNoVocode)\n"); return; }
        uint8_t e[2]; e[0]=0x93; e[1]=(uint8_t)(0x01u | (mode<<1));
        puts_("ERASE: 93 "); puthex(e[1],2); puts_("  (waiting up to 20s for the ACK)\n");
        sct_send(0x00, e, 2);
        uint8_t rty=0, rfl[40]; int rlen=0;
        if(hpi_wait_ready_ms(20000u)){
            GD_BRR = HPI_CS;
            int r = sct_rd_frame(&rty, rfl, (int)sizeof rfl, &rlen);   /* ROUTE-EXEMPT: SCT flash erase, not in a radio mode */
            GD_BSRR = HPI_CS; hpi_data_in();
            if(r && rlen>=2 && rfl[0]==0x93u && rfl[1]==0x00u){
                puts_("ERASE-OK ["); for(int i=0;i<rlen && i<8;i++){ puthex(rfl[i],2); putc_(' '); } puts_("]\n");
            } else {
                puts_("ERASE-BAD ["); for(int i=0;i<rlen && i<8;i++){ puthex(rfl[i],2); putc_(' '); } puts_("]\n");
            }
        } else puts_("ERASE-NO-REPLY (20s) — do NOT stream blocks after this\n");
        return;
    }
    /* ---- named SCT runtime commands ----
     * One-shot sct_send wrappers for SCT field commands the engine does not model (init/one-shot, not converging
     * state). Most are already sent by the g_dmr_init/g_dmr_canon replay; these make them individually accessible for
     * bench tweaks. */

    if (argc>1 && streq(argv[1],"verify")){
        if (argc>2 && (streq(argv[2],"on")||streq(argv[2],"1"))) g_sct_verify=1;
        else if (argc>2 && (streq(argv[2],"off")||streq(argv[2],"0"))) g_sct_verify=0;
        puts_("sct verify "); puts_(g_sct_verify?"ON (logs reply+0x17 after each codec/status/init send)\n"
                                               :"OFF (silent, fire-and-forget replies)\n");
        return;
    }
    if (argc>1 && streq(argv[1],"echo")){
        /* `sct echo <fid> [val] [type]`: stock's own verification, per field. Writes the field, then reports which
         * reply form the SCT sent back:
         *   ECHO <fid>   = recognised reliably  (what stock gets, and what its field reader waits for)
         *   ACK 0x17     = "not recognizable or unreliable" per CT3258 spec 1.2.12
         *   (silence)    = no reply at all
         * Not a standalone read (stock never issues one): stock's write-then-verify, with the reply form surfaced
         * instead of collapsed into rdy/NAK. See the field-echo watch note. `sct echo` with no fid sweeps a standard
         * set so the two forms can be compared. */
        static const uint8_t SWEEP[] = {0x18,0x1a,0x19,0x77,0x6f,0x10,0x2c,0x3e,0x02,0x2a,0x1d,0x39,0x69,0x68,0x43,0x26,0x6b,0x1c,0x3d,0x3c,0x01};
        uint8_t one[1]; const uint8_t *list = SWEEP; int n = (int)sizeof(SWEEP);
        uint32_t nbytes = 2;   /* record length INCLUDING the field id; 2 = fid + 1 payload byte */
        /* Wire type per field -> sct_echo_type() (above), the mirror of hw_wire_type().
         * Note: the sweep writes val=0x00 by default, which is not a legal value for every field: fid 0x10 reads
         * "silent" at val 0x00 but echoes at 0x0c and at 0x10, so a silent cell means "not this value", not "this field
         * is unanswered". Pass the real value: `sct echo 0x10 0x0c`. (0x04 stays silent because it is the ~2.5 s AMBE
         * bank load.) */
        uint8_t val = 0x00, type = 0xFFu;   /* 0xFF = pick per field, see above */
        /* Each argument parses or nothing is sent: a bad fid must not fall back to the sweep (which writes the value
         * into all 21 fields, recoverable only by `reset`), and a bad value / type / nbytes is not defaulted. */
        int o=1;
        if(argc>2){ uint32_t v=parse_num(argv[2],&o); if(!o || v > 0xFFu){ puts_("sct echo: bad fid (hex 00..FF) — nothing sent\n"); return; } one[0]=(uint8_t)v; list=one; n=1; }
        if(argc>3){ uint32_t v=parse_num(argv[3],&o); if(!o || v > 0xFFu){ puts_("sct echo: bad value (hex 00..FF) — nothing sent\n"); return; } val=(uint8_t)v; }
        if(argc>4){ uint32_t v=parse_num(argv[4],&o); if(!o || v > 0xFFu){ puts_("sct echo: bad type (hex 00..FF) — nothing sent\n"); return; } type=(uint8_t)v; }
        if(argc>5){ uint32_t v=parse_num(argv[5],&o); if(!o || v > 16u){ puts_("sct echo: bad nbytes (0..16) — nothing sent\n"); return; } nbytes=v;   /* 0 = sweep */ }
        /* Suspend the redundant-write gate for the probe. The gate (`sct modegate`) covers 0x1a/0x18/0x10 and returns
         * before the frame is sent, so a probe write whose value matched the shadow would never reach the SCT and be
         * reported as "-- (silent)": a reply form for a frame never transmitted. A diagnostic must not be subject to
         * the optimisation it is diagnosing. */
        /* Warning: this command is destructive to the transmitter. It writes the probe value into every field it
         * sweeps (MOD_GAIN 0x2c, the modcal 0x39, DEMOD 0x3d/0x3c, DEMOD_GAIN 0x1c), leaving the SCT mis-configured:
         * after a sweep, `voice dmr ber` (the SCT's own pattern) drops from 1059 Hz / 28 syncs to ~200 Hz / 0 syncs,
         * and `sct boot 0` does not recover it; only a full `reset` does. Never measure RF after a census without a
         * `reset` first. */
        uint8_t gate_save = g_sct_modegate; g_sct_modegate = 0;
        puts_("sct echo: reply FORM per field  [modegate suspended]\n"
              "  Warning: DESTRUCTIVE: writes probe values into 0x2c/0x39/0x3d/0x3c/0x1c. `reset` before\n"
              "     any RF measurement — `sct boot 0` does NOT undo it.\n");
        puts_("  ECHO = recognised reliably (stock's case) | ACK = 0x17 unreliable (ours) | -- = silent\n");
        /* len 0 = sweep 2..8 and report every accepted length for the field: one command instead of ~150 serial round
         * trips. */
        if(nbytes == 0){
            puts_("  (len 0 = sweep 2..8; E=echo A=ack .=silent)\n");
            k_mutex_lock(&g_bus);
            for(int i=0;i<n;i++){
                uint8_t fid = list[i];
                uint8_t t = (type==0xFFu) ? sct_echo_type(fid) : type;
                puts_("  fid "); puthex(fid,2); puts_(" t"); puthex(t,2); puts_("  len2..8: ");
                for(uint32_t L=2; L<=8u; L++){
                    uint8_t fr[16]; fr[0]=fid; for(uint32_t b=1;b<L;b++) fr[b]=val;
                    g_echo_watch=fid; g_echo_seen=0; g_echo_ack=0;
                    sct_send(t, fr, L);
                    for(int w=0; w<60 && !g_echo_seen; w++) (void)sct_wait_drain("esw",SCT_ACK_MS,12,0);
                    putc_(g_echo_seen ? 'E' : (g_echo_ack ? 'A' : '.'));
                    g_echo_watch=0;
                }
                putc_('\n');
            }
            k_mutex_unlock(&g_bus);
            g_sct_modegate = gate_save;
            puts_("  => E at a length = the SCT accepts that record. Compare with what we SEND.\n"
                  "  Note: the sweep stops at 8; 0x3d(23) 0x3c(12) 0x39(13) 0x43(12) cannot be reached\n"
                  "    here at all, so 'A everywhere' for those means UNTESTED, not malformed.\n");
            return;
        }
        int nech=0, nack=0, nsil=0;
        k_mutex_lock(&g_bus);
        for(int i=0;i<n;i++){
            uint8_t fid = list[i];
            uint8_t t = (type==0xFFu) ? sct_echo_type(fid) : type;
            /* The record length is part of the format: 0x18 answers ACK at 2 bytes and stock sends it as 4 (fid + 3),
             * so sweeping the length finds each field's true record. */
            uint8_t fr[16]; fr[0]=fid; for(uint32_t b=1;b<nbytes && b<16u;b++) fr[b]=val;
            g_echo_watch = fid; g_echo_seen = 0; g_echo_ack = 0; g_echo_pln = 0;
            sct_send(t, fr, nbytes);
            /* Poll the whole window, do not drain once: sct_wait_drain returns as soon as the FIFO is momentarily
             * empty, so if the 0x17 ACK lands at ~1 ms and a field echo at ~20 ms, a single drain reads the ACK, sees
             * RDY high and exits blind to the echo. Stock's field reader loops (up to 50000 x 1 us = ~50 ms) and stops
             * only when the field it wants shows up; same shape here: 60 x 1 ms slices, stopping early on the echo. */
            for(int w=0; w<60 && !g_echo_seen; w++) (void)sct_wait_drain("echo", SCT_ACK_MS, 12, 0);
            puts_("  fid "); puthex(fid,2); puts_(" t"); puthex(t,2);
            puts_(" len"); putdec(nbytes); puts_("  -> ");
            if(g_echo_seen){ nech++; puts_("ECHO  payload"); 
                for(int b=0;b<g_echo_pln;b++){ putc_(' '); puthex(g_echo_pl[b],2); } putc_('\n'); }
            else if(g_echo_ack){ nack++; puts_("ACK 0x17 (not recognised reliably)\n"); }
            else { nsil++; puts_("-- (silent)\n"); }
            g_echo_watch = 0;
        }
        k_mutex_unlock(&g_bus);
        g_sct_modegate = gate_save;
        puts_("  => ECHO="); putdec((uint32_t)nech);
        puts_("  ACK="); putdec((uint32_t)nack);
        puts_("  silent="); putdec((uint32_t)nsil);
        /* An all-silent census measures a chip not re-booted since a key-down (every field silent), not a reply form:
         * after a fresh `sct boot 0` the census gives ECHO on 0x1a/0x19/0x77/0x6f/0x01. Re-boot the SCT before any
         * census. */
        puts_("   (ECHO=recognised. Note: all-silent = the SCT needs `sct boot 0`, not a finding)\n");
        return;
    }
    if (argc>1 && streq(argv[1],"validate")){          /* replay g_sct_init, report per-command ACK/no-reply tally */
        uint32_t naks0=g_sct_naks;
        puts_("SCT init validation: replaying g_sct_init and checking every ACK...\n");
        sct_replay_init();
        puts_("  "); putdec(g_sct_last_pkts); puts_(" commands sent, ");
        putdec(g_sct_last_noreply); puts_(" got NO reply (SCT ignored/not booted), ");
        putdec(g_sct_last_err); puts_(" NAK'd (0x17 errcode!=0)\n");
        if(g_sct_naks!=naks0){ puts_("  last NAK errcode = 0x"); puthex(g_sct_last_ec,2);
            puts_(" (6=bad field, 7=I2C/codec NAK)\n"); }
        /* And the benign ones, separately: errcode 0x01 (reset-ready) and 0x0a (far-end send complete) are not
         * failures. Without this line "naks=0" cannot be told from "naks=0 and nothing was notified either". */
        if(g_sct_acknote){ puts_("  benign 0x17 notes = "); putdec(g_sct_acknote);
            puts_(" (errcode 1 reset-ready / 10 send-complete — NOT failures)\n"); }
        puts_(g_sct_last_err? "  *** some commands were NAK'd -- init not fully accepted ***\n"
              : g_sct_last_noreply? "  (no NAKs; no-replies usually mean SCT not booted -- run `sct boot` first)\n"
              : "  all commands ACKed OK\n");
        return;
    }

    /* `sct tape` records the emitted boot + init stream in both directions with timing; the self-capture buffer
     * (g_hpicap) survives for the host gates only. */
    if (argc>1 && streq(argv[1],"indump")){            /* dump the captured SCT replies (run `sct validate` first) for the IN-stream diff */
        puts_("SCT IN replies (per init packet; run `sct validate` first).\n"
              "  fmt: [idx] sent=TT/FF  replylen: bytes     (replylen 1 = NO frame came back)\n");
        for (int i=0;i<g_inlog_n;i++){ puts_("  ["); putdec(i); puts_("] sent=");
            puthex(g_inlog[i][10],2); putc_('/'); puthex(g_inlog[i][11],2); puts_("  ");
            putdec(g_inlog[i][0]); puts_(": ");
            for (int j=0;j<g_inlog[i][0] && j<9;j++){ puthex(g_inlog[i][j+1],2); putc_(' '); }
            if (g_inlog[i][0] <= 1) puts_(" <- SILENT");
            putc_('\n'); }
        puts_("  ("); putdec(g_inlog_n); puts_(" replies captured)\n");
        return;
    }
    if (argc>1 && streq(argv[1],"reset")){
        sct_reset_stock(); puts_("SCT stock reset (PA8/PC6 straps + PD6 100/100/500ms); RDY(PD5)=");
        puts_((GD_IDR & HPI_RDY) ? "high\n" : "low\n"); return;
    }
    if (argc>1 && streq(argv[1],"raw")){                 /* dump raw HPI bytes the SCT streams (diag) */
        int o=1; uint32_t n=argc>2?parse_num(argv[2],&o):48u; if(n>256)n=256;
        for(int t=0;t<200;t++){                          /* wait up to ~1s for the SCT to have data */
            if(hpi_wait_ready()){ GD_BRR=HPI_CS; puts_("raw HPI: ");
                for(uint32_t i=0;i<n;i++){ puthex(hpi_read_byte(),2); putc_(' '); }
                GD_BSRR=HPI_CS; putc_('\n'); return; }
            rf_msdelay(5);
        }
        puts_("raw HPI: (no RDY in ~1s -> SCT not streaming anything)\n"); return;
    }
    if (argc>1 && streq(argv[1],"boot")){
        int o=1; uint32_t mode = argc>2 ? parse_num(argv[2],&o) : 0u;
        /* Modes 0..6 only: sct_boot() pulses the PD6 reset before its switch refuses an unknown mode (-3), so an
         * unknown mode would reset the SCT and leave it with no app; and a blob address off the internal flash would be
         * stored for every later boot (and fault on the first byte). */
        if(!o || mode > 6u){ puts_("sct: bad mode (0..6) — no reset, nothing loaded\n"); return; }   /* 0 = stock normal-boot download */
        if (argc>3){ uint32_t a=parse_num(argv[3],&o); if(!o || !sct_blob_addr_ok(a)){ puts_("sct: bad blob address (hex, inside the internal flash) — no reset\n"); return; } g_sct_blob=(const uint8_t*)a; }
        if (g_sct_blob[0]==0xFF && g_sct_blob[1]==0xFF && g_sct_blob[2]==0xFF)
            puts_("WARN: boot blob reads 0xFF (erased) — stock app not resident here; pass an addr\n");
        puts_("SCT boot: mode "); putdec(mode); puts_(" blob@0x"); puthex32((uint32_t)g_sct_blob);
        /* vendor names (SCT3252.cs): 0=BootFromUserFlash 1=BootFromSystem 2=BootloaderHPI (not dPMR)
         * 3=BootFromUser2Flash (dPMR) 4=vendor-exact dPMR 5=DMR+CHAN_D hybrid 6=BootFromUser3Flash */
        puts_(" (0=UserFlash 1=System 2=BootloaderHPI 3=User2/dPMR 6=User3) ...\n");
        g_sct_force_reload = 1;               /* explicit `sct boot` = full reset+stream
                                               * (overrides the load-once guard) */
        int r=sct_boot((int)mode);
        if      (r==0x01) puts_("  -> 17 01: APP LOADED, SCT running (try `voice dpmr cap` to ID DPMR)\n");
        else if (r==0x0a) puts_("  -> 17 0a: digital app RUNNING (stock matcher's digital-run status!)\n");
        else if (r==0x00) puts_("  -> 17 00: reset ok but NO app loaded (wrong mode/blob)\n");
        else if (r==-1)   puts_("  -> no 17 xx handshake (timeout) — check blob/mode/HPI timing\n");
        else if (r==-3)   puts_("  -> bad mode (use 0..6)\n");
        else { puts_("  -> reply byte 0x"); puthex((uint8_t)r,2); putc_('\n'); }
        return;
    }
    if (argc>1 && streq(argv[1],"gate")){
        /* gate_dump() instruments the dirty-field gate (the subsystem that can silently suppress a needed write such as
         * PROCESS_MODE=HUNT) and self-checks (tried == fired + sum(blk)), so a counter set that does not balance
         * exposes a bug in the instrument rather than the subsystem. */
        gate_dump();
        return;
    }
    if (argc>1 && streq(argv[1],"ensure")){
        /* Load-once boot. Unlike `sct boot`, this does not set g_sct_force_reload, so sct_boot()'s load-once guard
         * applies: if the SCT is already loaded and healthy in this mode, it does only the light HPI re-init and
         * returns the cached status, with no PD6 reset and no 2 KB re-stream (a per-call personality re-stream hangs
         * the SCT: "17 0e function not loaded" after repeated reboots). Use this for a harness's per-call boot; keep
         * `sct boot` (which forces) for recovery / validation. A bank cycle still forces a real reload, because each
         * step changes mode (a mode change bypasses the load-once guard). If the SCT is genuinely hung, run `sct boot`
         * first: this command trusts the loaded flag and will not re-stream a bank it believes is up. */
        int o=1; uint32_t mode = argc>2 ? parse_num(argv[2],&o) : 0u;
        if(!o || mode > 6u){ puts_("sct ensure: bad mode (0..6) — no reset, nothing loaded\n"); return; }
        if (argc>3){ uint32_t a=parse_num(argv[3],&o); if(!o || !sct_blob_addr_ok(a)){ puts_("sct ensure: bad blob address (hex, inside the internal flash) — no reset\n"); return; } g_sct_blob=(const uint8_t*)a; }
        puts_("SCT ensure: mode "); putdec(mode); puts_(" (load-once, no force) ...\n");
        int r=sct_boot((int)mode);            /* g_sct_force_reload stays 0 -> honours the load-once guard */
        if      (r==0x01) puts_("  -> 17 01: APP LOADED / already loaded (light re-init)\n");
        else if (r==0x0a) puts_("  -> 17 0a: digital app RUNNING\n");
        else if (r==0x00) puts_("  -> 17 00: reset ok but NO app loaded (wrong mode/blob)\n");
        else if (r==-1)   puts_("  -> no 17 xx handshake (timeout) — check blob/mode/HPI timing\n");
        else if (r==-3)   puts_("  -> bad mode (use 0..6)\n");
        else { puts_("  -> reply byte 0x"); puthex((uint8_t)r,2); putc_('\n'); }
        return;
    }
    /* There is no `sct keyup`: DMR transmit is TX-only (CT3258 §2.5.1.4 / §2.5.2.5: WORK_MODE `18 02`), and WORK_MODE
     * 0x03 (duplex) + DMR_CALL_START resets the SCT into a `17 01` reset-ready loop that survives a PD6 reset and an
     * MCU reboot (only a rail cycle, PA8/PC6, recovers it). The keying path is `dmr2 tx`. */
    if (argc>1 && streq(argv[1],"query")){                   /* stock's TYPE-0x23 read path */
        /* `sct query [<fid>]`: with no argument, reads the five fields stock itself queries. The only read primitive
         * here that stock also uses; see sct_query(). */
        static const uint8_t Q[5] = { 0x30, 0x31, 0x32, 0x33, 0x6c };
        uint8_t one = 0; int n_one = 0;
        if (argc>2){ int ok=1; uint32_t v = parse_num(argv[2], &ok);
            if(!ok || v>0x7f){ puts_("usage: sct query [<fid>]   (HEX; d48 = 48 decimal)\n"); return; }
            one = (uint8_t)v; n_one = 1; }
        for (int i=0; i < (n_one ? 1 : (int)sizeof(Q)); i++){
            uint8_t fid = n_one ? one : Q[i];
            uint8_t buf[SCT_ECHO_PL_MAX];
            int n = sct_query(fid, buf, (uint8_t)sizeof buf, 200);
            puts_("  fld "); puthex(fid,2); puts_(" -> ");
            if (n == -2){ puts_("REFUSED: write-only (CT3258 Table 1-5)\n"); continue; }   /* nothing was sent */
            if (n < 0){ puts_(g_echo_ack ? "ACK/NAK, no echo\n" : "no reply\n"); continue; }
            putdec(n); puts_("B [");
            for (int b=0;b<n;b++){ if(b) putc_(' '); puthex(buf[b],2); }
            puts_("]\n");
        }
        return;
    }
    if (argc>1 && streq(argv[1],"tone")){                    /* SCT-internal LOCAL_TONE (field 0x1f) */
        /* Tests the SCT's own tone generator -> codec DAC -> HPL -> amp -> speaker, with no codec software reset and no
         * host-side beep generator. Goes through sct_local_tone(), the one descriptor builder, so this diagnostic
         * exercises exactly the bytes the UI tone framework ships.
         *   `sct tone`            -> 1000 Hz on
         *   `sct tone off`        -> tone off
         *   `sct tone <hz>`       -> that frequency on (hex by default; d1000 = 1000 decimal) */
        uint16_t hz = 1000; int on = 1;
        if (argc>2){
            if (streq(argv[2],"off")) on = 0;
            else { int ok=1; uint32_t v = parse_num(argv[2], &ok);
                   if(!ok || v==0 || v>20000){ puts_("usage: sct tone [<hz>|off]  (HEX; d1000 = 1000 decimal)\n"); return; }
                   hz = (uint16_t)v; }
        }
        int ok = sct_local_tone(hz, on);
        puts_("LOCAL_TONE "); puts_(on ? "on " : "off "); if(on){ putdec(hz); puts_(" Hz"); }
        /* accepted, not "answered": a NAK is a reply */
        puts_(ok ? " — ACCEPTED by the SCT\n" : " — REJECTED or no reply (see `fault`)\n");
        return;
    }
    if (argc>1 && streq(argv[1],"vtone")){                   /* SCT VOCODER_TONE (field 0x08) */
        /* The transmitted-tone facility, kept as a facility. The roger beep does not use it (the receiving radio sounds
         * its own cue; see tones.inc.c), but the mechanism is gated and wanted for TBST and DTMF over DMR, so this is
         * the one way to exercise it, and also what keeps it from becoming an orphan (a sender with no caller is
         * invisible to every check except the unused-symbol detector).
         * Note: this only does anything mid-call. It makes the encoder emit a tone frame, so with no transmission up
         * there is no stream for the frame to enter: the SCT may ACK and nothing happens. Key a call first; it is a
         * transmission (dummy load).
         *   `sct vtone`         -> 1000 Hz on      `sct vtone off`   -> off
         *   `sct vtone <hz>`    -> that frequency (hex by default; d1000 = 1000 decimal) */
        uint16_t hz = 1000; int on = 1;
        if (argc>2){
            if (streq(argv[2],"off")) on = 0;
            else { int ok=1; uint32_t v = parse_num(argv[2], &ok);
                   if(!ok || v < 157u || v > 3812u){
                       puts_("usage: sct vtone [<hz 157..3812>|off]  (HEX; d1000 = 1000 decimal)\n"
                             "  the SCT's single-tone grid is 31.25 Hz: 0x05..0x7A = 156.25..3812.5 Hz\n");
                       return; }
                   hz = (uint16_t)v; }
        }
        int ok = sct_vocoder_tone(hz, on);
        puts_("VOCODER_TONE "); puts_(on ? "on " : "off ");
        if(on){ putdec(hz); puts_(" Hz -> tone data 0x"); puthex(voctone_data(hz),2);
                puts_(" = "); putdec((uint32_t)voctone_data(hz) * 3125u / 100u); puts_(" Hz actual"); }
        /* accepted, not "answered": a NAK is a reply */
        puts_(ok ? "  — ACCEPTED by the SCT\n" : "  — REJECTED or no reply (see `fault`)\n");
        return;
    }
    /* There is no `sct loop`: `audio loopback` is the AMLOOP test (TYPE=0x00 per the datasheet; stock never uses
     * AMLOOP). An unknown word fails the hex TYPE parse below and sends nothing. */
    /* `sct tape`: the byte-level bidirectional tap (see the tape header comment above).
     *   sct tape on|wrap   arm (wrap = keep the last TAPE_MAX bytes rather than the first)
     *   sct tape fault     wrap, and freeze TAPE_FAULT_TAIL bytes after the first SCT-class fault E-02xx (the wire
     *                      around a failed boot / rejected entry; stat says what froze it)
     *   sct tape rxbad     wrap, and freeze TAPE_FAULT_TAIL bytes after the next bad receive (an over with bursts but no
     *                      header, or a pairing frame that failed its parse: #145)
     *   sct tape off       disarm
     *   sct tape stat      records / lost / span
     *   sct tape listen <secs>   pure listener: read the HPI whenever RDY is low and record, sending nothing. No
     *                            sct_send => no destructive pre-send drain, no classifier. The trustworthy-negative
     *                            instrument.
     *   sct tape dump [off] [n]  one line per byte: <idx> <+dt_us> <dir> <hex>
     * The dump is machine-readable on purpose: host-side analysis, not on-radio guessing. */
    /* `sct rdystat` makes the stale-word guard observable instead of asserted: stale_aborts counting up while frames
     * stays flat = the FIFO is dry and the detector is doing its job. predrain_frames = real pushes sct_send discarded
     * for reply correlation; if that climbs during an RX run, the correlation drain is eating reports. */
    if (argc>1 && streq(argv[1],"gap")){
        /* `sct gap [us]`: show or set the minimum outbound inter-frame gap. Echoes the value so a harness can verify
         * the arm rather than assume it took. */
        /* Note: parse_dec, not parse_num: this is a duration in microseconds and parse_num is hex by default (`sct gap
         * 1000` would set 4096 us). parse_dec accepts "1000", "d1000" and "0x3e8" alike (R-M5). */
        if(argc>3) g_sct_gap_relay = streq(argv[3],"relay") ? 1u : 0u;
        if(argc>2){ uint32_t v = parse_dec(argv[2], 0);
            /* Clamp: this spins on the path of every outbound frame, including the voice relay, where a slot is 60 ms;
             * a fat-fingered value would starve the relay and look like a firmware fault. Stock's floor is ~1 ms, so
             * anything above 20 ms is a typo, not an experiment. */
            if(v > 20000u){ v = 20000u; puts_("  (clamped to 20000 us)\n"); }
            g_sct_gap_us = v; g_sct_gap_waits = 0; }
        puts_("  sct gap = "); putdec(g_sct_gap_us); puts_(" us  waits="); putdec(g_sct_gap_waits);
        puts_(g_sct_gap_relay ? "  phase=RELAY-ONLY" : "  phase=all");
        puts_(g_sct_gap_us ? "  (SPACING ON)\n" : "  (off = back-to-back, today's behaviour)\n");
        return;
    }
    if (argc>1 && streq(argv[1],"skipfld")){
        /* `sct skipfld <hex>` add | `sct skipfld clear` | `sct skipfld` show. Drops a field id at the outbound trunk:
         * the bisect instrument for this arm being a superset of stock's. */
        if(argc>2 && streq(argv[2],"clear")){ g_skipfld_n=0; g_skipfld_hits=0; }
        else if(argc>2){ int o=1; uint32_t v=parse_num(argv[2],&o);
            /* refused, not truncated or ignored (`sct skipfld 118` must not suppress WORK_MODE 0x18) */
            if(!o || v > 0xFFu){ puts_("sct skipfld: REFUSED — field id hex 00..FF\n"); return; }
            if(g_skipfld_n >= SKIPFLD_N){ puts_("sct skipfld: REFUSED — the list is full (`sct skipfld clear`)\n"); return; }
            g_skipfld[g_skipfld_n++]=(uint8_t)v; }
        puts_("outbound field suppress list ("); putdec(g_skipfld_n); puts_("):");
        for(uint8_t i=0;i<g_skipfld_n;i++){ puts_(" 0x"); puthex(g_skipfld[i],2); }
        if(!g_skipfld_n) puts_(" (empty — all fields sent)");
        puts_("   suppressed-so-far="); putdec(g_skipfld_hits); putc_('\n');
        return;
    }
    if (argc>1 && streq(argv[1],"rdystat")){
        if(argc>2 && streq(argv[2],"clear")){ g_sct_stale_aborts=0; g_sct_frames_rd=0; g_sct_predrain_frames=0; g_sct_resend_n=0;
            g_hpi_unowned=0; }
        puts_("HPI read discipline (frame-bounded; RDY is NOT proof a byte exists):\n");
        puts_("  whole frames read      = "); putdec(g_sct_frames_rd); putc_('\n');
        puts_("  stale-word aborts      = "); putdec(g_sct_stale_aborts);
        puts_("   (dry-FIFO stops)\n");   /* each one is ~192 phantom bytes a free-running read would count */
        puts_("  bus-unowned frames     = "); putdec(g_hpi_unowned);
        if(g_hpi_unowned){ puts_("  last: thread "); putdec(g_hpi_unowned_ctx); puts_(" field 0x"); puthex(g_hpi_unowned_fld, 2);
            puts_("\n    first-unowned stack (addr2line -f -e monitor.elf):");
            for(unsigned i = 0; i < HPI_TRACE_N && g_hpi_unowned_trace[i]; i++){ puts_(" "); puthex(g_hpi_unowned_trace[i], 8); } }
        puts_("   (moved by a thread NOT holding g_bus — must be 0)\n");
        puts_("  reply-lag waits        = "); putdec(g_sct_lag_waits); putc_('\n');
        puts_("  odd-byte realigns      = "); putdec(g_sct_oddbyte_pads);
        puts_("   (ACK 0x0f -> one 0x00 pad byte, as stock does)\n");
        puts_("  pre-send drained frames= "); putdec(g_sct_predrain_frames);
        puts_("   (REAL pushes discarded by sct_send for reply correlation)\n");
        /* The re-send counter. An unanswered write is retried up to SCT_SEND_RETRIES times, so the number of frames on
         * the wire depends on ACK timing rather than on the code path: frame counts vary run to run on the same build
         * and radio (DMR RX 45/53/51/56, dPMR RX 20/22/22/22/23/43), which defeats any structural golden. Printed so
         * that variance can be tested against it. `sct rdystat clear` zeroes it for a per-run measurement. */
        puts_("  unanswered RE-SENDS    = "); putdec(g_sct_resend_n);
        puts_("   (retries of writes the SCT did not answer in budget — a source of\n"
              "                            run-to-run wire variance; `sct rdystat clear` to zero)\n");
        puts_("  RDY now = "); puts_((GD_IDR & HPI_RDY) ? "high (idle)\n" : "low (data claimed)\n");
        return;
    }
    if (argc>1 && streq(argv[1],"modegate")){
        if(argc>2){ int o=1; uint32_t v=parse_num(argv[2],&o); if(o) g_sct_modegate=(uint8_t)(v?1:0); }
        puts_("sct modegate: "); puts_(g_sct_modegate?"ON (skip redundant PROCESS_MODE writes)":"OFF");
        for(int i=0;i<SCT_POL_MAX;i++){ if(!g_fieldpol[i].name || g_fieldpol[i].gate_slot>=SCT_GATE_N) continue;
            if(g_fieldpol[i].vmatch) continue;   /* one line per FIELD, not per settle-variant row */
            puts_("   0x"); puthex(g_fieldpol[i].id,2); }   /* the value lives in the engine shadow: `hw dump` */
        puts_("  suppressed="); putdec(g_sct_pm_skipped); putc_('\n');
        puts_("\n  gated: 0x1a PROCESS_MODE, 0x18 WORK_MODE, 0x10 VOCODER_SEL (mode/bank SELECTs).\n"
              "  NOT gated: 0x19 CARRIER_READY — stock sends it twice ON PURPOSE.\n"
              "  stock sets PROCESS_MODE ONCE per entry; the gate skips the redundant writes.\n");
        return;
    }
    if (argc>1 && streq(argv[1],"noack")){    /* unanswered field writes: the open-fault instrument */
        if(argc>2 && streq(argv[2],"clear")){ g_sct_noack_n=0; g_sct_nak_n=0; g_sct_noack_i=0; g_sct_ackask_n=0; }
        puts_("sct noack: asked="); putdec(g_sct_ackask_n);
        puts_("  unanswered="); putdec(g_sct_noack_n);
        puts_("  NAKed="); putdec(g_sct_nak_n);
        puts_("  fields:");
        if(!g_sct_noack_i) puts_(" (none)");
        else for(int i=0;i<g_sct_noack_i;i++){ puts_(" 0x"); puthex(g_sct_noack_fld[i],2);
                                               puts_("x"); putdec(g_sct_noack_cnt[i]); }
        puts_("\n  An UNANSWERED write means the SCT never drove RDY low inside the budget, so that\n"
              "  field was probably never applied -- yet entry continued. Stock treats this as an\n"
              "  ERROR (its field write returns 0xffffffff); this counts it.\n"
              "  `sct noack clear` before a key-down, read it after. Counts writes that ASKED for an\n"
              "  ACK (SCTW_WAIT) only -- the paced voice feed deliberately does not.\n"
              "  ** READ `asked` FIRST. unanswered=0 out of asked=0 does NOT mean the SCT\n"
              "  answered -- it means nothing on that path requested an ACK, so this probe\n"
              "  observed nothing. Only asked>0 makes unanswered meaningful. **\n");
        return;
    }
    if (argc>1 && streq(argv[1],"ackbudget")){   /* runtime ACK budget per field, in milliseconds */
        if(argc>3){ int o=1; uint32_t f=parse_num(argv[2],&o), ms=0;
            if(o) ms=parse_num(argv[3],&o);
            if(!o) puts_("usage: sct ackbudget <fieldHex> <ms>\n");
            else { int i=sct_pol_idx((uint8_t)f);
                   if(i<0) puts_("no policy row for that field (add one via `sct settle` first)\n");
                   else { g_fieldpol[i].ack_ms = ms; } } }
        puts_("sct ackbudget (ms, per field):\n");
        /* Show the row the lookup actually uses. 0x10 occupies two rows (its settle is value-discriminated), and
         * sct_ack_budget_us() and this command both resolve via sct_pol_idx(), which returns the first row matching the
         * id; a display that skips vmatch rows writes one row and prints a different one, a read-back that can never
         * confirm the write. Print the first row per id, exactly what sct_pol_idx returns. */
        for(int i=0;i<SCT_POL_MAX;i++){ if(!g_fieldpol[i].name) continue;
            if(sct_pol_idx(g_fieldpol[i].id) != i) continue;   /* not the row the lookup resolves to */
            puts_("  0x"); puthex(g_fieldpol[i].id,2); puts_(" = "); putdec(g_fieldpol[i].ack_ms);
            puts_(g_fieldpol[i].ack_ms?" ms":" ms (0 = caller's wall-clock)"); putc_('\n'); }
        puts_("  Warning: MEASUREMENT KNOB, not a shipped value. Stock's budgets are 200 us (0x1a/0x18) and\n"
              "  50000 us (0x10) — do NOT bake in anything else without RE'ing it. The SCT ACKs in\n"
              "  ~47 us nominally; the LOAD is what takes hundreds of ms. So a field that misses a\n"
              "  45 ms budget is 1000x past nominal, and RAISING the budget is a probe to find out\n"
              "  whether it answers LATE or NEVER — not a fix.\n");
        return;
    }
    if (argc>1 && streq(argv[1],"settle")){        /* per-MODE settle tables; runtime tunable */
        static const char *MN[4]={"OFF","ANALOG","DMR","dPMR"};
        if(argc>2 && (streq(argv[2],"on")||streq(argv[2],"off"))) g_sct_settle = streq(argv[2],"on");
        else if(argc>4){                              /* sct settle <mode> <fieldHex> <ms> [valHex] */
            int o=1; uint32_t md=parse_num(argv[2],&o), f=0, ms=0, vv=0; int haveval=0;
            if(o) f=parse_num(argv[3],&o);
            if(o) ms=parse_num(argv[4],&o);
            if(o && argc>5){ vv=parse_num(argv[5],&o); haveval=1; }
            if(!o || md>3) puts_("usage: sct settle <mode 1=ANALOG 2=DMR 3=dPMR> <fieldHex> <ms> [valHex]\n");
            else {
                /* Rows live in g_fieldpol: find an existing row for this (field, value discriminator), otherwise claim
                 * a spare. Setting a dPMR ms overrides the DMR alias for that field, because the alias is only
                 * consulted when this mode's ms is 0. */
                int slot=-1;
                for(int i=0;i<SCT_POL_MAX;i++)
                    if(g_fieldpol[i].name && g_fieldpol[i].id==(uint8_t)f
                       && (!haveval || (g_fieldpol[i].vmatch && g_fieldpol[i].val==(uint8_t)vv))){ slot=i; break; }
                if(slot<0) for(int i=0;i<SCT_POL_MAX;i++) if(!g_fieldpol[i].name){
                    slot=i; g_fieldpol[i].id=(uint8_t)f; g_fieldpol[i].name="(runtime)";
                    g_fieldpol[i].gate_slot=GATE_NONE; g_fieldpol[i].subst=SUB_NONE;
                    g_fieldpol[i].type=0u; g_fieldpol[i].len=0u; g_fieldpol[i].ack_ms=0u;
                    g_fieldpol[i].vmatch=(uint8_t)haveval; g_fieldpol[i].val=(uint8_t)vv; break; }
                if(slot<0) puts_("the field-policy table is full\n");
                else {
                    g_fieldpol[slot].settle_ms[md] = (uint16_t)ms;
                    /* Release a runtime row once its last settle is cleared, or a bench sweep
                     * (`sct settle 3 <fld> <ms>` over a range of fields, the way to fill the dPMR row) burns one spare
                     * per field and hits "table full" after six, even though every one was set back to 0. Static rows
                     * are never freed: they carry gate/ack/subst that must survive a settle being zeroed. */
                    if(g_fieldpol[slot].name && g_fieldpol[slot].name[0]=='(' && !ms
                       && !g_fieldpol[slot].settle_ms[1] && !g_fieldpol[slot].settle_ms[2]
                       && !g_fieldpol[slot].settle_ms[3])
                        g_fieldpol[slot].name = 0;
                }
            }
        }
        puts_("sct settle (digital gate): "); puts_(g_sct_settle?"ON":"OFF");
        puts_("   [ANALOG is always applied]\n");
        for(int m=1;m<4;m++){
            puts_("  "); puts_(MN[m]); puts_(":");
            int any=0;
            for(int i=0;i<SCT_POL_MAX;i++){
                if(!g_fieldpol[i].name || !g_fieldpol[i].settle_ms[m]) continue;
                any=1; puts_("  0x"); puthex(g_fieldpol[i].id,2);
                if(g_fieldpol[i].vmatch){ puts_("/"); puthex(g_fieldpol[i].val,2); }
                puts_("="); putdec(g_fieldpol[i].settle_ms[m]); puts_("ms");
            }
            if(!any){
                if(m==3 && g_settle_alias[3]) puts_("  (no own entries -> FOLLOWS DMR)");
                else if(m==2) puts_("  (empty - 0x1a mode-entry settle still under test; analog times measured HARMFUL here)");
                else puts_("  (empty)");
            }
            putc_('\n');
        }
        puts_("  set: `sct settle 2 10 640 04` = DMR field 0x10 val 0x04 -> 640 ms\n");
        return;
    }
    /* The wire arbiter has no report command: a type/length conflict (the one case that is always a bug) is printed
     * inline by wire_check, with both writers' file:line, as it happens. The CHAN_D stash is always on; `dmr2 stat`
     * prints stash= (records routed) and stash-ovf= (records the stash could not hold). */
    if (argc>1 && streq(argv[1],"ring")){
        /* the .noinit HPI ring: what the radio said and heard before this console existed. `sct tape` cannot answer
         * that: it lives in .bss and the reset wipes it. */
        if(argc>2 && streq(argv[2],"clear")){ g_hring.w = 0; g_hring.full = 0; g_hring.armed = 1;
                                              g_hring.last_cyc = DWT_CYCCNT;
                                              puts_("hpi ring: cleared and re-armed\n"); return; }
        if(argc>2 && streq(argv[2],"pass")){ hring_rearm(); g_hring.armed = 3u;   /* pass mode from now */
                                             puts_("hpi ring: re-armed NOW in PASS mode (outbound frames + context + echo passes; inbound folded)\n");
                                             return; }
        if(argc>2 && streq(argv[2],"echo")){ g_hring.armed = 2;
                                             puts_("hpi ring: disarmed; re-arms at the NEXT echo wait in PASS mode (fill-once, 1008 recs, markers folded)\n");
                                             return; }
        puts_("hpi ring: boot="); putdec(g_hring.boot);
        puts_(" recs="); putdec(g_hring.w); puts_("/"); putdec(HRING_N);
        puts_(g_hring.full ? " FULL(fill-once, disarmed)" : (g_hring.armed == 2u ? " waiting-for-echo" : (g_hring.armed >= 3u ? " armed(passes)" : (g_hring.armed ? " armed" : " disarmed"))));
        puts_("  idx dt_us dir byte\n");
        for(uint16_t i = 0; i < g_hring.w; i++){
            putdec(i); putc_(' '); putdec(g_hring.r[i].dt); putc_(' ');
            putc_((char)g_hring.r[i].dir); putc_(' '); puthex(g_hring.r[i].b, 2);
            if(g_hring.r[i].n > 1u){ puts_(" x"); putdec(g_hring.r[i].n); }   /* folded repeats (markers only) */
            putc_('\n');
        }
        return;
    }
    if (argc>1 && streq(argv[1],"tape")){
        if (argc>2 && streq(argv[2],"off")){ g_tape_on=0; g_tape_trig=0; g_tape_ftrig=0; puts_("tape OFF\n"); return; }
        if (argc>2 && streq(argv[2],"fault")){        /* wrap, freeze a tail after the first E-02xx */
            tape_arm_fault();
            puts_("tape ARMED-ON-FAULT (wrap; freezes "); putdec(TAPE_FAULT_TAIL);
            puts_(" bytes after the first SCT-class fault E-02xx)\n");
            return;
        }
        if (argc>2 && streq(argv[2],"unkey")){        /* wrap now, freeze TAPE_FAULT_TAIL bytes
                                                       * after the next DMR un-key */
            tape_arm_fault(); g_tape_trig = 3u;
            puts_("tape ARMED-ON-UNKEY (wrap; freezes "); putdec(TAPE_FAULT_TAIL);
            puts_(" bytes after the next DMR un-key's leave, or after an SCT fault first)\n");
            return;
        }
        if (argc>2 && streq(argv[2],"rxbad")){        /* wrap now, freeze TAPE_FAULT_TAIL bytes after a bad receive */
            tape_arm_fault(); g_tape_trig = 4u;
            puts_("tape ARMED-ON-BAD-RECEIVE (wrap; freezes "); putdec(TAPE_FAULT_TAIL);
            puts_(" bytes after the next over with bursts but no header, or a pairing frame that failed its parse)\n");
            return;
        }
        if (argc>2 && streq(argv[2],"key")){          /* arm at the TX arm, not at this command */
            g_tape_on=0; g_tape_wrap=0; g_tape_trig=1; g_tape_ftrig=0; g_tape_frozen_by=0; g_tape_n=0; g_tape_lost=0;
            puts_("tape ARMED-ON-KEY (fill-once, starts at the TX arm — not now).\n"
                  "  The RX entry that `dmr2 tx` runs first would otherwise consume the whole tape.\n");
            return;
        }
        if (argc>2 && streq(argv[2],"rx")){           /* arm at the next RX carrier event (0x0C), not now */
            g_tape_on=0; g_tape_wrap=0; g_tape_trig=2; g_tape_ftrig=0; g_tape_frozen_by=0; g_tape_n=0; g_tape_lost=0;
            puts_("tape ARMED-ON-RX-CARRIER (fill-once, starts at the SCT's 0x0C carrier event — not now).\n");
            return;
        }
        if (argc>2 && streq(argv[2],"stat")){
            /* In wrap mode tape_put() resets g_tape_n to 0 at TAPE_MAX and keeps going, so after the first wrap the
             * ring holds TAPE_MAX valid records and g_tape_n is only where the next byte lands; reporting it as the
             * record count makes a full ring look partial. Say how many records are valid, and
             * where the oldest one is. */
            uint8_t wrapped = (g_tape_wrap && g_tape_lost) ? 1u : 0u;
            uint32_t valid = wrapped ? TAPE_MAX : g_tape_n;
            puts_("tape: "); puts_(g_tape_on?"ARMED":"off");
            puts_(g_tape_wrap?" (wrap)":" (fill-once)");
            if(g_tape_ftrig) puts_(" [fault-trigger armed]");
            if(g_tape_trig == 3u) puts_(" [un-key trigger armed]");
            if(g_tape_trig == 4u) puts_(" [bad-receive trigger armed]");
            if(g_tape_frozen_by == TAPE_UNKEY_MARK) puts_(" [FROZEN after the un-key]");
            else if(g_tape_frozen_by == TAPE_RXBAD_MARK) puts_(" [FROZEN after a bad receive]");
            else if(g_tape_frozen_by){ puts_(" [FROZEN by E-"); puthex(g_tape_frozen_by, 4); puts_("]"); }
            puts_("  records="); putdec(valid); puts_("/"); putdec(TAPE_MAX);
            puts_("  lost="); putdec(g_tape_lost);
            if(wrapped){ puts_("  wraps="); putdec(g_tape_lost); puts_(" oldest-at="); putdec(g_tape_n);
                         puts_("  (FULL ring; dump walks it oldest-first)"); }
            putc_('\n');
            if(g_tape_lost && !g_tape_wrap) puts_("  ** LOST > 0: the tape filled. It is NOT a complete record — use `wrap` or a shorter run.\n");
            return;
        }
        if (argc>2 && streq(argv[2],"listen")){
            int ok=1; uint32_t secs = (argc>3)?parse_num(argv[3],&ok):5u; if(!ok||secs>60u) secs=5u;
            /* The listen's own mode: fill-once, untriggered, like its report. A `key`/`rx` trigger left armed would
             * restart the tape mid-listen (tape_trig_start zeroes g_tape_n), and the boot fault watch's wrap would turn
             * "the first N bytes" into "the last N" while the report printed lost= as a fill-once overflow. */
            g_tape_trig=0; g_tape_wrap=0;
            g_tape_ftrig=0; g_tape_frozen_by=0; g_tape_n=0; g_tape_lost=0; g_tape_last=DWT_CYCCNT; g_tape_on=1;
            puts_("TAPE LISTEN: recording every HPI byte for "); putdec(secs);
            puts_("s, SENDING NOTHING (no pre-send drain, no parser).\n");
            /* Wrap-safe timebase (see the matching note in rf_rxwatch()): `secs*1000*CYCLES_PER_MS` overflows uint32_t
             * above ~35.8 s at 120 MHz (a 60 s listen would run 24.2 s, and a key-down after the window reads as a
             * receiver fault). The raw DWT difference wraps identically, so accumulate ms from small deltas. */
            uint32_t total_ms = secs*1000u;
            uint32_t el = 0, tprev = DWT_CYCCNT;
            uint32_t bursts=0;
            while(el < total_ms){
                wdt_kick();                    /* feed IWDG */
                /* advance the wrap-safe clock first: the idle path below `continue`s, and skipping this there would
                 * stall `el` forever and hang the loop */
                { uint32_t now=DWT_CYCCNT, d=(uint32_t)(now-tprev);
                  el += d / CYCLES_PER_MS; tprev = now - (d % CYCLES_PER_MS); }
                if(GD_IDR & HPI_RDY){ hpi_poll_gap(); continue; }   /* nothing pending */
                /* Frame-bounded, like every other drain: a free-running read on RDY repeats the stale word. The tape
                 * still records every byte read (including the resync bytes sct_rd_frame consumes before it gives up),
                 * so the evidence trail is unchanged; the read simply stops early. */
                GD_BRR = HPI_CS;
                { uint8_t type, f[64]; int len=0, got=0;
                  while(got<16 && sct_rd_frame(&type, f, (int)sizeof(f), &len)){ got++; sct_route_frame(type, f, len); } }   /* the tape has the bytes; route the frames */
                GD_BSRR = HPI_CS; hpi_data_in();
                bursts++;
            }
            g_tape_on=0;
            puts_("  bursts="); putdec(bursts);
            puts_(" records="); putdec(g_tape_n);
            puts_(" lost="); putdec(g_tape_lost); putc_('\n');
            puts_(g_tape_n ? "  -> `sct tape dump` to read it out.\n"
                           : "  -> ZERO bytes. RDY never went low: the SCT pushed nothing at all.\n");
            return;
        }
        if (argc>2 && streq(argv[2],"dump")){
            /* a bad token is refused: the parse flag is sticky, so one bad value would also throw away n */
            int ok=1; uint32_t off=(argc>3)?parse_num(argv[3],&ok):0u;
            uint32_t n=(argc>4)?parse_num(argv[4],&ok):512u;
            if(!ok){ puts_("usage: sct tape dump [off] [n] (hex) — bad value, nothing dumped\n"); return; }
            /* Dump the whole ring, oldest first. In wrap mode after a wrap, logical index 0 is the oldest valid record,
             * physical index g_tape_n; clamping to g_tape_n would make the older part of a full ring unreachable. */
            uint8_t wrapped = (g_tape_wrap && g_tape_lost) ? 1u : 0u;
            uint32_t valid = wrapped ? TAPE_MAX : g_tape_n;
            uint32_t base  = wrapped ? g_tape_n : 0u;      /* physical index of logical 0 */
            if(off>valid) off=valid;
            if(off+n>valid) n=valid-off;
            puts_("TAPE n="); putdec(valid); puts_(" lost="); putdec(g_tape_lost);
            if(wrapped){ puts_(" wrapped oldest-at="); putdec(g_tape_n); }
            puts_(" ["); putdec(off); puts_(".."); putdec(off+n); puts_("]  idx dt_us dir byte\n");
            for(uint32_t i=0;i<n;i++){
                uint32_t r=g_tape[(base+off+i) % TAPE_MAX];
                putdec(off+i); putc_(' ');
                putdec(r>>9); putc_(' ');
                putc_((r&0x100u)?'O':'I');                     /* O = MCU->SCT, I = SCT->MCU */
                putc_(' '); puthex(r&0xFFu,2); putc_('\n');
                if((i&0x3Fu)==0x3Fu) hpi_poll_gap();           /* keep USB alive through a long dump */
            }
            return;
        }
        /* Only a bare `sct tape`, `on` (fill-once) or `wrap` arms here. Any other word falling through to this arm
         * would disarm the boot fault watch and discard a frozen capture (a typo destroying the evidence it was meant
         * to keep), so it is refused and the tape left as it was. Checked by check_burst_route.py (rule 13). */
        if (argc>2 && !streq(argv[2],"on") && !streq(argv[2],"wrap")){
            puts_("usage: sct tape [on|wrap|key|rx|fault|unkey|listen <s>|stat|dump|off] (tape unchanged)\n"); return; }
        g_tape_wrap = (argc>2 && streq(argv[2],"wrap")) ? 1 : 0;
        g_tape_trig=0;   /* a plain arm cancels a pending key/rx/unkey trigger (a `key` left armed would restart
                          * it at the next TX arm) */
        g_tape_ftrig=0; g_tape_frozen_by=0; g_tape_n=0; g_tape_lost=0; g_tape_last=DWT_CYCCNT; g_tape_on=1;
        puts_("tape ARMED"); puts_(g_tape_wrap?" (wrap: keeps the LAST ":" (fill-once: keeps the FIRST ");
        putdec(TAPE_MAX); puts_(" bytes)\n");
        puts_("  Records EVERY HPI byte both directions, below sct_send's pre-send drain and below the\n"
              "  frame parser -- so bytes that are discarded or mis-framed still land on the tape.\n");
        return;
    }
    /* sct <typeHex> <fieldHex...> : send one raw frame, then read 14-byte reply */
    if (argc<2){ puts_("usage: sct <type> <field hex...>   |   sct keyup <cc> <own> <called>  |  sct listen [secs]\n"); return; }
    int o=1; uint32_t type=parse_num(argv[1],&o); if(!o || type > 0xFFu){puts_("bad type (hex 00..FF)\n");return;}
    uint8_t f[32]; uint32_t n=0;
    if(!sct_parse_bytes(argc, argv, 2, f, sizeof f, &n, "sct")) return;   /* a bad token is refused, not dropped */
    sct_raw_diag((uint8_t)type,f,n);   /* genuinely raw: see sct_raw_diag */
    puts_("sent "); putdec(n); puts_(" field byte(s)\n"); sct_show_reply(14);
}


/* Call-site stamping on every entry point. Most traffic reaches the chokepoint through sct_field_send/_pre/_m
 * directly, so stamping only sct_send() leaves the globals stale and attributes every field to one site; a detector
 * that names the wrong writer is worse than one that names none. Every public entry is a macro that stamps
 * _sct_caller_* immediately before the call, and the internal wrappers call *_real so they never overwrite their own
 * caller's stamp.
 * Note: these are macros: do not take their address; call the *_real / *_at form if a pointer is needed. */
#define _SCT_STAMP  (_sct_caller_file=MON_FILE, _sct_caller_line=(uint16_t)MON_LINE)
#define sct_field_send_m(t,f,n,m,tg,p)  (_SCT_STAMP, sct_field_send_m_real((t),(f),(n),(m),(tg),(p)))
#define sct_field_send(t,f,n,m,tg)      (_SCT_STAMP, sct_field_send_m_real((t),(f),(n),(m),(tg),SCTW_FULL))
#define sct_field_send_pre(t,f,n,m,tg)  (_SCT_STAMP, sct_field_send_m_real((t),(f),(n),(m),(tg),SCTW_FULL & ~SCTW_SUBST))

/* ========================= THE ONE SEQUENCE INTERPRETER =========================
 * One function iterates a {TYPE,N,bytes...} table and emits each record, for every walker:
 *
 *   hw_sct_seq_real (engine)  live g_mode  SCTW_FULL   rf_msdelay(2)      + 0x70 rdy-probe, WM post-seam
 *   sct_replay_burst (audio)  MODE_ANALOG  SCTW_SUBST  RDY-poll+CS drain
 *   dmr_cycle_send  (voice)   MODE_DMR     SCTW_SUBST  per-field settle   + live-CC subst, 0x39 deferral
 *
 * The differences between them are policy, not structure (which mode to declare, which writer policy, how to pace,
 * a couple of per-record specials), so the structure is one function and the differences are data.
 *
 * The specials are hooks, not flags. The interpreter knows nothing about colour codes, modulator cal or WORK_MODE
 * seams: those live in the caller's own unit and are reached through `pre`/`post` function pointers with a
 * caller-owned `ctx`. As flags they would put voice.inc.c and engine.inc.c knowledge into sct.inc.c, which is included
 * before both.
 *
 * `pre` returning non-zero means "I emitted this record myself, skip the default path": that is how the live-CC
 * substitution replaces a record without the interpreter knowing what a colour code is.
 *
 * Attribution: a policy carries the file/line of its own definition, so the wire arbiter names a real owning site
 * rather than this shared trunk. A policy with file==0 leaves the caller's existing stamp intact (that is how
 * hw_sct_seq attributes records to whoever supplied the table). Re-stamped per record, because a hook may send and
 * clobber it. */
#define SEQ_SYNC    0x01u   /* keep the scalar shadow coherent (legacy; the trunk observer now covers this) */
#define SEQ_SETTLE  0x02u   /* per-field stock settle from g_fieldpol */
#define SEQ_DRAIN   0x04u   /* analog RDY-poll + CS drain after each record */
typedef struct {
    uint8_t     mode;        /* MODE_* to declare to the writer: explicit, never the live g_mode */
    uint8_t     pol;         /* SCTW_* writer policy */
    uint8_t     flags;       /* SEQ_* */
    uint8_t     delay_ms;    /* fixed post-record delay (0 = none) */
    const char *tag;
    const char *file;        /* attribution for the arbiter; 0 = keep the caller's stamp */
    uint16_t    line;
    int  (*pre )(uint8_t t, const uint8_t *p, uint8_t n, void *ctx);            /* !=0 => handled, skip default */
    void (*post)(uint8_t t, const uint8_t *p, uint8_t n, int wr, void *ctx);
} hw_seq_pol;

static int hw_run_seq(const uint8_t *seq, uint32_t sz, const hw_seq_pol *pl, void *ctx){
    int nrec = 0;
    sct_rec_t c; sct_rec_init(&c, seq, sz);      /* the shared bounds-checked cursor, unchanged */
    while(sct_rec_next(&c)){
        uint8_t t = c.t, n = c.n; const uint8_t *p = c.pay;
        if(pl->pre && pl->pre(t, p, n, ctx)){ nrec++; continue; }
        if(pl->file){ _sct_caller_file = pl->file; _sct_caller_line = pl->line; }
        int wr = sct_field_send_m_real(t, p, n, pl->mode, pl->tag, pl->pol);
        if(pl->delay_ms) rf_msdelay(pl->delay_ms);
        /* No SEQ_SYNC write here: the trunk (sct_field_send_m_real -> hw_shadow_observe) has already recorded this
         * record at its real width, and a scalar sync afterwards would overwrite it with p[1] alone, truncating every
         * multi-byte field (MOD_GAIN 0x0dac -> 0x0d). The flag stays defined so existing policies compile; it is a
         * no-op. */
        if(pl->flags & SEQ_SETTLE){ uint32_t st = sct_field_settle_ms(pl->mode, p[0], n >= 2 ? p[1] : 0); if(st) rf_msdelay(st); }
        if(pl->flags & SEQ_DRAIN){                /* audio bring-up drain */
            for(int w = 0; w < 45 && (GD_IDR & HPI_RDY); w++) rf_msdelay(1);
            /* Framed and routed, not raw bytes binned: a raw read eats whatever follows (a NAK, a 0x1B NEW_EVENT, a
             * CHAN_D delivery) and can stop mid-frame, misaligning the next reader. sct_drain_frames routes every frame
             * (cdstash / rdy43 / sct_inbound_ctrl), like every other reader. */
            GD_BRR = HPI_CS;
            (void)sct_drain_frames(8);
            GD_BSRR = HPI_CS; hpi_data_in();
        }
        if(pl->post) pl->post(t, p, n, wr, ctx);
        nrec++;
    }
    return nrec;
}

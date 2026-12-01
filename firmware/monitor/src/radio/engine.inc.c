/* MON-TU-GUARD */  /* the include order in main.c is load-bearing: this makes a wrong order a compile error. */
#ifndef MON_UNIT_AUDIO
#error "engine.inc.c must be #included AFTER audio.inc.c"
#endif
#ifndef MON_UNIT_CRYPTO_CMDS
#error "engine.inc.c must be #included AFTER crypto_cmds.inc.c"
#endif
#ifndef MON_UNIT_IO
#error "engine.inc.c must be #included AFTER io.inc.c"
#endif
#ifndef MON_UNIT_KERNEL
#error "engine.inc.c must be #included AFTER kernel.inc.c"
#endif
#ifndef MON_UNIT_PANEL
#error "engine.inc.c must be #included AFTER panel.inc.c"
#endif
#ifndef MON_UNIT_RF
#error "engine.inc.c must be #included AFTER rf.inc.c"
#endif
#ifndef MON_UNIT_RTC_HOP
#error "engine.inc.c must be #included AFTER rtc_hop.inc.c"
#endif
#ifndef MON_UNIT_SCT
#error "engine.inc.c must be #included AFTER sct.inc.c"
#endif
#ifndef MON_UNIT_VOICE
#error "engine.inc.c must be #included AFTER voice.inc.c"
#endif
#define MON_UNIT_ENGINE 1
/* engine.inc.c — the central hardware controller. Amalgamation unit, not compiled separately: main.c #includes it after
 * the units the guards above name.
 *
 * One driver owns the fields of all three peripherals, the codec (AIC3204, through the SCT's 0x40 relay), the baseband
 * (SCT3258) and the RFIC (AT1846S), and drives them as the stock firmware does: a field-driven engine. Stock keeps a
 * shadow of every config field and sends only the changed ones (its codec sweep and the baseband's set-if-changed); a
 * mode entry is an SCT reboot followed by a converge. Replaying a flat config snapshot plus one-off codec pokes fights
 * that engine: the SCT re-applies its own field state over the pokes (the "mic won't die" / non-reproducible-config
 * instability).
 *
 * How it works: an hw_* call stages the caller's intent for a field and marks it dirty; a converge emits the deltas, in
 * enum order, under the bus mutex g_bus (kernel.inc.c), so no transaction ever interleaves (hw_converge() takes the
 * lock; the *_locked forms expect the caller to hold it). The shadow (`have`) is fed by observers on every write path:
 * the SCT trunk (hw_shadow_observe, from sct_field_send_m_real), every AT1846S write (hw_rfic_observe) and every
 * AIC3204 write from all four 0x40 emitters (hw_codec_observe). So `hw dump` shows what the wire last carried for every
 * modelled field, whoever wrote it, and a legacy direct writer cannot make the shadow stale. Volume runs stock's curve
 * onto the HP driver gain (section 4). The DMR channel entry is field-driven and reply-aware (hw_dmr_entry): each
 * field's 0x17 ACK is read, and a WORK_MODE (0x18) post-logic seam (hw_workmode_post) mirrors stock's RX/TX/idle
 * branch.
 *
 * Warning, for moving any direct writer onto hw_*: "the engine models this field" does not mean "the engine writes
 * it". A field whose desired value equals its shadow default is never staged, so never sent: F_DACMUTE (0x00) and
 * F_WORKMODE idle (0x00) need hw_touch() (a force-send) where the direct write was, or the chip never receives the
 * record it receives today. Order is load-bearing (see §5 below), so a touch must land where the direct write did.
 *
 * Stock's volume path, the reason volume is on HPL and not on the DAC digital volume: level 0 -> index 0, else index =
 * tbl1[bank*15 + (level-1)] (9 banks x 15 levels), byte = tbl2[index], sent as SCT field 0x0d (HPL, P1/R0x10).
 * tbl2[i] == i-6 as 6-bit two's complement, -6 .. +29 dB, exactly the AIC3204 HP driver gain range, and an independent
 * D878 image carries the byte-identical 9x15 table. So 0x14 / 0x17 / 0x1D are entries of that curve (different pot
 * positions), not competing constants. Level 0 is -6 dB, not silence: mute is D6 (0x40), sharing the register, so a
 * volume write must never clear the mute bit while muted (hw_out_refresh models that). Stock's sibling write of field
 * 0x0e uses a step/bitmask table (`18 1c 20 24 2a 40 20 10 08 04 02 01`), so 0x0e is not the HPR twin.
 *
 * Called by other units: hw_set* / hw_touch / hw_converge, hw_mute / hw_unmute, hw_set_volume / hw_volume_poll,
 * hw_set_mode / radio_mode_entry, hw_dmr_entry, hw_sct_seq, hw_enter_analog_rx, the observers and the redundant-write
 * gate (hw_gate_redundant / hw_gate_forget, from sct.inc.c), and the `hw` console command.
 *
 * Dependencies (all defined in earlier amalgamation units): codec_wr_p (audio.inc.c), sct_send + sct_boot + g_mode +
 * the MODE_ enum + mon_set_mode (sct.inc.c), adc_read_ch (panel.inc.c), g_bus + the k_mutex API (kernel.inc.c),
 * g_hpi_ready / g_sctcap / g_tx_active (audio / sct). */

/* ========================= 1. FIELD MODEL =========================
 * One table spanning all three peripherals: CODEC (AIC3204 via the 0x40 relay, u8 regs), SCT (baseband, scalar u8 +
 * multi-byte fields), RFIC (AT1846S, 16-bit regs + the 32-bit freq word across 0x29/0x2A). As stock's typed config
 * struct + per-field appliers: each field has a KIND (which peripheral) and a TYPE (value width: u8/u16/u32/bytes), so
 * the applier builds and sends the right on-wire bytes. The shadow `have` (u32 holds u8/u16/u32) is the single source
 * of truth; multi-byte fields (0x39 modcal 13 B, 0x3d demod 25 B, 0x7a offset 9 B) live in the separate hw_bytes[]
 * table (few, large). Converge order = enum order: SCT control first, output drivers last, so the HPL unmute lands
 * after routing/gain (stock applies the HPL field last too). Note: the appended step-6b block breaks that for routing
 * and driver power; read the §5 block below before editing the enum. */
enum {
    F_VOCODER = 0, F_PROCMODE, F_WORKMODE, F_CARRIER,             /* SCT control plane (scalar u8) */
    F_CC, F_CALLSLOT, F_REPORT, F_MODGAIN,                         /* SCT call/control: CC(0x77 u8) CALL_SLOT(0x6f u8) REPORT(0x1d u8) MOD_GAIN(0x2c u16) */
    F_DACMUTE, F_DACL, F_DACR,                                    /* DAC digital vol / mute (P0, u8) */
    F_MICL, F_MICR,                                               /* MIC PGAs (P1, u8) */
    F_LOL, F_LOR, F_HPR, F_HPL,                                   /* output drivers (P1, u8) — HPL LAST */
    F_FREQ, F_SQUELCH, F_PABIAS, F_TXON,                          /* RFIC (AT1846S): freq(u32→0x29/0x2A) squelch(0x49 u16) PA-bias(0x0A u16) tx_on(0x30 u16) */
    /* 2pt-mod codec regs (step 6b: the full ~17-reg 2pt-mod setup in the engine) */
    F_OUTPWR, F_MICROUTE, F_ADCAGC, F_ADCAGCMX,                  /* P1/R9 power(0x3C) P1/R52 mic-route(0x80) P0/R86 ADC-AGC(0xA0) P0/R88 AGC-max(0x20) */
    F_CDC1, F_CDC2, F_CLK0B, F_CLK0C, F_CLK0D, F_CLK0E,          /* P1/R1(0x08) P1/R2(0x01) P0/R0B(0x81) P0/R0C(0x82) P0/R0D(0x00) P0/R0E(0x80) */
    F_P0R3C, F_P0R3F, F_DACLRT, F_DACRRT,                        /* P0/R60(0x01) P0/R63(0xD6) P1/R14 DAC-L-route(0x08) P1/R15 DAC-R-route(0x08) */
    /* Observe-only SCT fields (HW_SCT_OBS): known, never driven (see the HW_SCT_OBS note below). Placed last on
     * purpose: the converge loop skips them, so their enum position cannot affect emit order, and appending here can
     * never disturb the §5 ordering assertions. */
    F_SCRSEED, F_CODECSEL, F_CHENC, F_VOCIO,                     /* 0x2a seed · 0x2d codec-sel · 0x2f SYNC_MISS_CNT · 0x3e vocoder-IO (u8) */
    F_DEMODGAIN, F_F26, F_MICGAIN, F_SPKGAIN,                    /* 0x1c demod-gain · 0x26 · 0x68 digi-mic · 0x69 digi-spk (u16) */
    HW_NFIELDS
};

/* §5: the ordering constraints, stated once and checked. Converge order is enum declaration order and several
 * behaviours depend on it; these assertions turn that convention into a compile error (zero bytes, zero wire change).
 * Add one here whenever a new constraint is discovered.
 * Note: this guards one of three ordering regimes. The other two are not enum order and are not checkable here: (a) the
 * replay tables carry their own capture-derived order, which is data, walked verbatim by hw_run_seq; (b) hand-sequenced
 * call order inside the arm/entry appliers. When those disagree with enum order, enum order loses (see the split
 * converge note below). */

/* (1) The SCT control plane commits before any codec register. */
_Static_assert(F_MODGAIN < F_DACMUTE,
               "SCT control fields must commit before the codec block");

/* (2) HPL is the last output driver to be unmuted — after the other drivers and after DAC gain, so a
 *     driver is never opened onto a path whose level is still being set. Stock applies HPL last too. */
_Static_assert(F_HPL > F_LOL && F_HPL > F_LOR && F_HPL > F_HPR,
               "HPL unmute must be the LAST output driver");
_Static_assert(F_HPL > F_DACL && F_HPL > F_DACR && F_HPL > F_DACMUTE,
               "HPL unmute must land after DAC gain/mute");

/* (3) hw_dmr_tx_relay stages CARRIER, WORKMODE, VOCODER, CC in THAT call order and relies on the commit
 *     re-ordering them to VOCODER, WORKMODE, CARRIER, CC. Documented at hw_converge_locked (C.2). */
_Static_assert(F_VOCODER < F_WORKMODE && F_WORKMODE < F_CARRIER && F_CARRIER < F_CC,
               "hw_dmr_tx_relay relies on the commit emitting VOCODER, WORKMODE, CARRIER, CC");

/* (4) A constraint enum order cannot satisfy. Stock's TX arm sends 0x6f CALL_SLOT then 0x18 WORK_MODE (0.7 ms apart),
 * but F_WORKMODE precedes F_CALLSLOT here, so a single converge emits them backwards (`f18 02` then `f6f c1`). A path
 * that must produce stock's pair order converges after each set (a split converge); one converge cannot. Reordering
 * the enum is not free: F_WORKMODE's position is load-bearing for (3). */
_Static_assert(F_WORKMODE < F_CALLSLOT,
               "if this ever flips, revisit the split converge in hw_dmr_tx_relay — it exists BECAUSE "
               "enum order emits WORK_MODE before CALL_SLOT and stock wants the opposite");

/* (5) A known inversion, deliberately not fixed. The step-6b 2pt-mod block was appended to the end of the enum, so
 *     F_HPL = 16   but   F_OUTPWR = 21 (P1/R9 driver power), F_P0R3F = 32 (P0/R63 DAC routing),
 *                        F_DACLRT = 33, F_DACRRT = 34 (P1/R14-15 DAC->LOL/LOR routing)
 * and routing and driver power commit after the drivers they feed, the inversion rule (2) exists to prevent. It is
 * reachable: hw_init() calls hw_mark_all(), so the first converge emits all of them. Not reordered: there is no
 * measured defect (analog RX works), and reordering the bring-up wire needs stock's purpose, a reason, a bench
 * measurement with a control and a way back (R-R2). To resolve: capture stock's own bring-up order for P1/R9 / P0/R63 /
 * P1/R14-15 vs P1/R16, then either reorder and A/B the analog-RX wire + a listening test, or correct rule (2). Until
 * then this is documented, not asserted: an assertion here would fail the build. */
/* Modelled and driven are different things. HW_SCT_OBS = an SCT field the engine knows but does not own: the
 * observers record it, `hw dump` reports it, the arbiter can attribute it, but the converge loop never emits it and
 * hw_mark_all() never forces it, so adding one cannot change the wire.
 * Why: a full decode of all 12 replay tables (341 records, 27 field ids) splits the fields into
 *   CONSTANT across every table and mode: 0x1c 0x26 0x2a 0x2d 0x2f 0x3e 0x68 0x69 0x6b 0x79 …
 *   VARYING (the FSM trajectory):         0x10 0x18 0x19 0x1a 0x6f  (the modelled, driven ones)
 * The volatile five cannot be gated (an FSM trajectory re-sends the same value on purpose); observing the stable ten
 * costs one enum row each and makes `hw dump` tell the truth about them.
 * Not done, deliberately: gating them. 0x26 is written 20x, 0x6b 16x, 0x2c 14x, 0x2a 10x across the tables, and those
 * repeats are stock's; suppressing them needs the RE first ("what does stock's repeat accomplish?").
 * 0x70 EQUALIZER cannot be modelled by a field-id-keyed shadow at all: its writes carry six distinct payloads selected
 * by byte[1] in {01,02,03,21,22,23}, six independent registers behind one field id, which needs a
 * (field, sub-index) key. */
enum { HW_CODEC = 0, HW_SCT = 1, HW_RFIC = 2, HW_SCT_OBS = 3 };  /* which peripheral / observe-only */
#define HW_IS_SCT(k) ((k) == HW_SCT || (k) == HW_SCT_OBS)
enum { HW_T_U8 = 0, HW_T_U16, HW_T_U32 };                         /* value width (bytes use hw_bytes[] table) */
/* The field table is split: a const descriptor (kind, type, a, b, name: the hardware, never changing at runtime, so in
 * flash) and the mutable state (RAM), 12 B a field. */
typedef struct {
    uint8_t  kind;    /* HW_CODEC | HW_SCT | HW_RFIC */
    uint8_t  type;    /* HW_T_U8 | HW_T_U16 | HW_T_U32 (value width) */
    uint8_t  a;       /* CODEC: page ; SCT: on-wire PAYLOAD LENGTH (field+val+pad) ; RFIC: 2nd-reg-for-freq (0x2A) */
    uint8_t  b;       /* CODEC: reg  ; SCT: field id ; RFIC: reg (0x49/0x0A/0x30/0x29) */
    const char *name;
} hw_fdesc;

/* Mutable per-field state: the only part in RAM. */
typedef struct {
    /* `have`: what the chip has, not what is wanted. Written by the observers (hw_shadow_observe / hw_rfic_observe) to
     * record what actually went on the wire, and by nothing else; intent does not live here.
     * Why the distinction is load-bearing: when one variable meant both, an applier that declared intent
     * (`hw_set(F_CARRIER,2)`) and then wrote an intermediate value to the same field (`CARRIER_READY=0`, the FSM
     * "begin" step) had its intent destroyed by its own wire traffic; the arm step re-sent 0 and the RX window was
     * never armed. Intermediate values are not drift: the SCT's FSM requires trajectories (CR 0->2, WM 0->1).
     * So intent is a parameter, never global state: an applier receives its targets; it does not read them back out of
     * the shadow. Do not add a `want` beside this: desired-state reconciliation (target = a point, divergence = drift
     * to auto-correct) is false here on three counts: trajectories are required; `want` and `have` are not even in the
     * same units once the per-unit substitution rewrites a value in the trunk (0x2c/0x39/0x7a/0x68/0x69/0x3c/0x6b); and
     * spontaneous re-assertion is what re-sends F_TXON's idle value and un-keys the PA mid-key. Stock does not
     * reconcile either: its set-if-changed converge runs when a sequence runs. */
    uint32_t have;    /* what the wire last carried: written by the observers only */
    /* Staged intent. hw_set() writes here, never into `have`, so the wire cannot destroy a caller's intent.
     * Intent is cleared only when the device confirms: clearing it before the apply is known to have worked leaves a
     * failed field nothing to re-drive (the engine would commit a clean shadow over a device that refused the write, so
     * a retune that never achieved PLL lock would look identical to one that did, and only the 100 ms PLL watchdog
     * would notice). This is not a `want` column: the danger there is intent persisting indefinitely and re-asserting
     * itself. Stock's own converge keeps a field dirty only until the device confirms, and bounds it
     * (`if (99 < ++fail) { fail = 0; flag = 1; }`), so the dirtiness is bounded and self-terminating. The same here:
     * HW_CONVERGE_FAIL_MAX is stock's 100, after which the intent is dropped and E_HW_CONVERGE raised rather
     * than retried forever. */
    uint32_t stage;
    uint8_t  staged;  /* 1 = `stage` holds a value for the next commit */
    uint8_t  force;   /* one-shot force-send (hw_touch / hw_mark_all / hw_shadow_invalidate) */
    uint8_t  failn;   /* consecutive failed applies, bounded by HW_CONVERGE_FAIL_MAX (stock's 100) */
    /* Has `have` ever been observed on the wire? 0 = what the chip holds is not known, so the redundant-write gate must
     * never suppress. `have` is seeded with the power-on defaults; without this the gate would suppress the very first
     * WORK_MODE=0 write, which is how the canon opens. */
    uint8_t  known;
} hw_fstate;

/* AIC3204 register map (page,reg) + SCT field ids. SCT `a` = the field's on-wire length: WORK_MODE (0x18) is a 4-byte
 * record {0x18,val,0,0}, the others are 2-byte {field,val} (as the working sends in sct.inc.c/voice.inc.c). SQUELCH
 * (0x6c) is a fixed 5-byte config packet, not a runtime scalar, so it is not modelled here: the bring-up owns it. */
static const hw_fdesc g_hwd[HW_NFIELDS] = {
    /* CONST half -> FLASH. { kind, type, a, b, name } — CODEC: a=page b=reg ; SCT: a=on-wire len b=field-id ;
     * RFIC: a=2nd-reg b=reg */
    [F_VOCODER]     = { HW_SCT, HW_T_U8, 2, 0x10, "VOCODER_SEL" },   /* 0x10=analog / 0x04=AMBE+2 / 0x0c=TX-encode */
    [F_PROCMODE]    = { HW_SCT, HW_T_U8, 2, 0x1A, "PROCESS_MODE" },  /* 0x80=analog / 0x02=DMR L2 / 0x82=HUNT */
    [F_WORKMODE]    = { HW_SCT, HW_T_U8, 4, 0x18, "WORK_MODE" },     /* 0=idle 1=RX 2=TX (4-byte record) */
    [F_CARRIER]     = { HW_SCT, HW_T_U8, 2, 0x19, "CARRIER_READY" }, /* 0=lost 2=ready */
    [F_CC]          = { HW_SCT, HW_T_U8, 2, 0x77, "DMR_CC" },       /* color code (low nibble) */
    [F_CALLSLOT]    = { HW_SCT, HW_T_U8, 2, 0x6f, "CALL_SLOT" },    /* TX = dmr_tx_callslot() (0xC1/0xC2), RX = 0x00 */
    [F_REPORT]      = { HW_SCT, HW_T_U8, 2, 0x1d, "REPORT_FIELD" }, /* 0xff = all NEW_EVENTs */
    [F_MODGAIN]     = { HW_SCT, HW_T_U16, 3, 0x2c, "MOD_GAIN" },   /* Q16.11 deviation (u16, 3-byte record: field+2B) */
    [F_DACMUTE]     = { HW_CODEC, HW_T_U8, 0x00, 0x40, "DAC_MUTE" },  /* P0/R64: b3=LDAC mute b2=RDAC */
    [F_DACL]        = { HW_CODEC, HW_T_U8, 0x00, 0x41, "DAC_L_VOL" }, /* P0/R65: 0=0dB, 2's-comp 1dB step */
    [F_DACR]        = { HW_CODEC, HW_T_U8, 0x00, 0x42, "DAC_R_VOL" }, /* P0/R66 */
    [F_MICL]        = { HW_CODEC, HW_T_U8, 0x01, 0x3B, "L_MICPGA" },  /* P1/R59: mic (TX) — off for RX */
    [F_MICR]        = { HW_CODEC, HW_T_U8, 0x01, 0x3C, "R_MICPGA" },  /* P1/R60: demod input gain (stock 0x0C) */
    [F_LOL]         = { HW_CODEC, HW_T_U8, 0x01, 0x12, "LOL" },       /* P1/R18: line-out L (muted) */
    [F_LOR]         = { HW_CODEC, HW_T_U8, 0x01, 0x13, "LOR" },       /* P1/R19: line-out R (muted) */
    [F_HPR]         = { HW_CODEC, HW_T_U8, 0x01, 0x11, "HPR" },       /* P1/R17: headphone R (muted) */
    [F_HPL]         = { HW_CODEC, HW_T_U8, 0x01, 0x10, "HPL" },       /* P1/R16: HPL->HM8872->SPKR; b6=mute — LAST */
    [F_FREQ]        = { HW_RFIC, HW_T_U32, 0x2A, 0x29, "FREQ" },    /* AT1846S freq kHz -> 0x29/0x2A = kHz*16 (u32) */
    [F_SQUELCH]     = { HW_RFIC, HW_T_U16, 0, 0x49, "SQUELCH" }, /* AT1846S RSSI squelch (u16) */
    [F_PABIAS]      = { HW_RFIC, HW_T_U16, 0, 0x0A, "PA_BIAS" }, /* AT1846S PA bias reg0x0A (u16) */
    [F_TXON]        = { HW_RFIC, HW_T_U16, 0, 0x30, "TX_ON" },   /* AT1846S reg0x30 tx_on (u16, idle 0x4026) */
    /* 2pt-mod codec regs (step 6b: the full 2pt-mod setup via the engine) */
    [F_OUTPWR]      = { HW_CODEC, HW_T_U8, 0x01, 0x09, "OUT_PWR" },    /* P1/R9: power up LOL/LOR+HPL/HPR (0x3C) */
    [F_MICROUTE]    = { HW_CODEC, HW_T_U8, 0x01, 0x34, "MIC_ROUTE" },  /* P1/R52: L-MICPGA+ <- IN1L (0x80) */
    [F_ADCAGC]      = { HW_CODEC, HW_T_U8, 0x00, 0x56, "ADC_AGC" },   /* P0/R86: L-ADC AGC enable+target (0xA0) */
    [F_ADCAGCMX]    = { HW_CODEC, HW_T_U8, 0x00, 0x58, "ADC_AGC_MAX" },/* P0/R88: L-ADC AGC max gain (0x20) */
    [F_CDC1]        = { HW_CODEC, HW_T_U8, 0x01, 0x01, "CDC1" },       /* P1/R1: codec setup (0x08) */
    [F_CDC2]        = { HW_CODEC, HW_T_U8, 0x01, 0x02, "CDC2" },       /* P1/R2: codec setup (0x01) */
    [F_CLK0B]       = { HW_CODEC, HW_T_U8, 0x00, 0x0B, "CLK_0B" },     /* P0/R0B: clocking (0x81) */
    [F_CLK0C]       = { HW_CODEC, HW_T_U8, 0x00, 0x0C, "CLK_0C" },     /* P0/R0C: clocking (0x82) */
    [F_CLK0D]       = { HW_CODEC, HW_T_U8, 0x00, 0x0D, "CLK_0D" },     /* P0/R0D: clocking (0x00) */
    [F_CLK0E]       = { HW_CODEC, HW_T_U8, 0x00, 0x0E, "CLK_0E" },     /* P0/R0E: clocking (0x80) */
    [F_P0R3C]       = { HW_CODEC, HW_T_U8, 0x00, 0x3C, "P0_R60" },      /* P0/R60 (0x01) */
    [F_P0R3F]       = { HW_CODEC, HW_T_U8, 0x00, 0x3F, "P0_R63" },      /* P0/R63: DAC routing (0xD6) */
    [F_DACLRT]      = { HW_CODEC, HW_T_U8, 0x01, 0x0E, "DAC_L_ROUTE" }, /* P1/R14: DAC-L->LOL routing (0x08) */
    [F_DACRRT]      = { HW_CODEC, HW_T_U8, 0x01, 0x0F, "DAC_R_ROUTE" }, /* P1/R15: DAC-R->LOR routing (0x08) */
    /* ---- OBSERVE-ONLY: recorded from the wire, never emitted by converge (HW_SCT_OBS) ---- */
    [F_SCRSEED]     = { HW_SCT_OBS, HW_T_U8,  2, 0x2a, "SCRAMBLER_SEED" }, /* CONSTANT 0x00 in all tables */
    [F_CODECSEL]    = { HW_SCT_OBS, HW_T_U8,  2, 0x2d, "CODEC_SELECT" },   /* CONSTANT 0x01 = AIC3204 */
    [F_CHENC]       = { HW_SCT_OBS, HW_T_U8,  2, 0x2f, "SYNC_MISS_CNT" },  /* CT3258 §1.2.35: 0x2F = SYNC_MISS_CNT,
                     * "threshold of sync miss to exceed before report sync miss", default 255 = never report. 1 is
                     * sent, as stock does at RX entry. The enum tag F_CHENC is a historical name (not "encrypted");
                     * nothing writes it. */
    [F_VOCIO]       = { HW_SCT_OBS, HW_T_U8,  2, 0x3e, "VOCODER_IO_SET" }, /* CONSTANT 0x00 */
    [F_DEMODGAIN]   = { HW_SCT_OBS, HW_T_U16, 3, 0x1c, "DEMOD_GAIN" },     /* CONSTANT 0x0000 (auto-cal) */
    [F_F26]         = { HW_SCT_OBS, HW_T_U16, 3, 0x26, "FIELD_26" },       /* CONSTANT 0x0000;
                                                                            * purpose unknown (20 writes) */
    [F_MICGAIN]     = { HW_SCT_OBS, HW_T_U16, 3, 0x68, "DIGI_MIC_GAIN" },  /* per-unit substituted in the trunk */
    [F_SPKGAIN]     = { HW_SCT_OBS, HW_T_U16, 3, 0x69, "DIGI_SPK_GAIN" },  /* per-unit substituted in the trunk */
};
/* MUTABLE half -> RAM. { have, stage, staged, force } — `have` seeded to the power-on/default value so
 * the engine starts in agreement with the field table, exactly as the old combined table did. */
static hw_fstate g_hws[HW_NFIELDS] = {
    [F_VOCODER]     = { 0x10, 0, 0, 0 },
    [F_PROCMODE]    = { 0x80, 0, 0, 0 },
    [F_WORKMODE]    = { 0x00, 0, 0, 0 },
    [F_CARRIER]     = { 0x00, 0, 0, 0 },
    [F_CC]          = { 0x01, 0, 0, 0 },
    [F_CALLSLOT]    = { 0x00, 0, 0, 0 },
    [F_REPORT]      = { 0x00, 0, 0, 0 },
    [F_MODGAIN]     = { 0x0DAC, 0, 0, 0 },
    [F_DACMUTE]     = { 0x00, 0, 0, 0 },
    [F_DACL]        = { 0x00, 0, 0, 0 },
    [F_DACR]        = { 0x00, 0, 0, 0 },
    [F_MICL]        = { 0x00, 0, 0, 0 },
    [F_MICR]        = { 0x0C, 0, 0, 0 },
    [F_LOL]         = { 0x40, 0, 0, 0 },
    [F_LOR]         = { 0x40, 0, 0, 0 },
    [F_HPR]         = { 0x40, 0, 0, 0 },
    [F_HPL]         = { 0x40, 0, 0, 0 },
    [F_FREQ]        = { 439000, 0, 0, 0 },
    [F_SQUELCH]     = { 0, 0, 0, 0 },
    [F_PABIAS]      = { 0, 0, 0, 0 },
    [F_TXON]        = { 0x4026, 0, 0, 0 },
    /* 2pt-mod codec regs (step 6b: the full 2pt-mod setup via the engine) */
    [F_OUTPWR]      = { 0x3C, 0, 0, 0 },
    [F_MICROUTE]    = { 0x80, 0, 0, 0 },
    [F_ADCAGC]      = { 0xA0, 0, 0, 0 },
    [F_ADCAGCMX]    = { 0x20, 0, 0, 0 },
    [F_CDC1]        = { 0x08, 0, 0, 0 },
    [F_CDC2]        = { 0x01, 0, 0, 0 },
    [F_CLK0B]       = { 0x81, 0, 0, 0 },
    [F_CLK0C]       = { 0x82, 0, 0, 0 },
    [F_CLK0D]       = { 0x00, 0, 0, 0 },
    [F_CLK0E]       = { 0x80, 0, 0, 0 },
    [F_P0R3C]       = { 0x01, 0, 0, 0 },
    [F_P0R3F]       = { 0xD6, 0, 0, 0 },
    [F_DACLRT]      = { 0x08, 0, 0, 0 },
    [F_DACRRT]      = { 0x08, 0, 0, 0 },
    /* observe-only: `have` seeded to the table literal, `known` starts 0 (never seen on the wire) */
    [F_SCRSEED]     = { 0x0000, 0, 0, 0 },
    [F_CODECSEL]    = { 0x0001, 0, 0, 0 },
    [F_CHENC]       = { 0x0001, 0, 0, 0 },
    [F_VOCIO]       = { 0x0000, 0, 0, 0 },
    [F_DEMODGAIN]   = { 0x0000, 0, 0, 0 },
    [F_F26]         = { 0x0000, 0, 0, 0 },
    [F_MICGAIN]     = { 0x07d0, 0, 0, 0 },
    [F_SPKGAIN]     = { 0x0546, 0, 0, 0 },
};

/* SCT packet TYPE. hw_sct_type() is the mode default (analog = Control 0x00, DMR = 0x05, dPMR = 0x03), so every config
 * field of a mode uses one consistent type. hw_wire_type() is the per-field type, measured from 585 stock outbound
 * records (MCU->SCT only, five captures): every field carries exactly one type, with no mode dependence:
 *     t00: 0x10 0x2a 0x2d 0x39 0x3c 0x3d 0x3e 0x68 0x69 0x6b 0x70
 *     t05: 0x18 0x19 0x1a 0x1c 0x1d 0x26 0x2c 0x41 0x43 0x6c 0x6f 0x77 0x79 0x7a
 *     t40: 0x00 (AIC3204 relay)          t23: 0x32
 * Corroborated in the stock D878 image: every other sender sets the type from one variable written once, to 5, while
 * all five field-0x10 senders pass a literal 0 (and the canon, a stock capture, sends VOCODER_SEL as type 0x00), so the
 * exception is deliberate in stock. g_fieldpol's type column (sct.inc.c) agrees for all 12 fields it carries.
 * The type is not cosmetic: stock's frame builder puts it in the frame header and branches on it (bit 0x40 selects the
 * 5-byte-per-field relay form, bit 0x20 truncates the payload: a field query). t00 and t05 take the same length path,
 * so they differ only in the header byte the SCT parses, which is the byte it dispatches on. With the full map, TX is
 * unchanged (A/B/C/A: 1061/1064/1061/1068 Hz, 28 syncs, decodes in all four arms).
 * Note: add a field here only from a capture, never by inference. */

static uint8_t hw_sct_type(void);
static uint8_t hw_wire_type(uint8_t field){
    if(field == 0x10u) return 0x00u;                      /* VOCODER_SEL: stock sends t00 (the canon) */
    /* VOCODER_TONE. The provenance is the stock image, not a capture (no radio has sent this field), admitted because
     * stock's sender is unambiguous rather than inferred: it is eight instructions end to end, set type = 0x00 (a
     * hardcoded immediate) then queue field 0x08, with no variable and no other path. LOCAL_TONE 0x1f, by contrast,
     * loads the type from a global, which is why 0x1f is not listed here and follows the mode. A static scan of stock's
     * field senders suggests ~14 more fields are hardcoded t00 while the mode type is sent here: an open question, not
     * a change to make from a scan. */
    if(field == 0x08u) return 0x00u;
    /* 0x01 (CHAN_D) and 0x02 are t00, measured off stock's own bus: over 1286 stock HPI-TX frames (6 captures, 29
     * fields, wiretype_census.py) field 0x01 appears 914 times and is only ever type 00, field 0x02 46 times, likewise.
     * The same census refutes the static scan for 0x79 (stock sends it t05), which is deliberately not here.
     * Note: 0x01 is the hottest path (the AMBE voice relay, ~900 frames per call) and stock's frame builder branches on
     * the type byte; the bench A/B baseline is relayed=337 delivered=441 decoded=441 (n=2, dmr2rx secs=20
     * freq=440000 recover=1). Revert this if delivered/decoded regress. */
    switch(field){                                        /* the rest of the measured t00 set */
        case 0x01u: case 0x02u:
        case 0x2au: case 0x2du: case 0x39u: case 0x3cu: case 0x3du:
        case 0x3eu: case 0x68u: case 0x69u: case 0x6bu: case 0x70u: return 0x00u;
        default: return hw_sct_type();
    }
}
static uint8_t hw_sct_type(void){
    /* Analog uses t05 too. Stock's own analog channel entry, g_sct_init (audio.inc.c, a byte-exact capture of stock's
     * analog entry from the 868 image, cited for the SCT protocol layer only: the same V2.01.07BA baseband, R-R3),
     * sends every mode field it touches (0x18 WORK_MODE, 0x79, 0x1d, 0x41, 0x6c, 0x1c, 0x7a) as type 05, exactly as
     * DMR does, and only the fixed-t00 set (hw_wire_type's table) as 00. With 00 for analog, the engine's analog
     * WORK_MODE (fm_over's TX start / RX arm) would go out t00 after the channel entry sent it t05 (a WIRE CONFLICT
     * f18). The SCT ACKs both, so this aligns with stock rather than fixing a visible failure. dPMR/off keep 00: no
     * capture says otherwise. */
    switch(g_mode){ case MODE_DMR: case MODE_ANALOG: return 0x05; default: return 0x00; }
}

/* ========================= 2. SHADOW PRIMITIVES ========================= */
/* Intent is staged, not written into the shadow. When hw_set() wrote the caller's target straight into the shadow, one
 * variable meant both "what is wanted" and "what the chip has", and the wire (which legitimately writes intermediate
 * values on the way through an FSM trajectory) destroyed the first meaning: `hw_set(F_CARRIER,2)` followed by the
 * sequence's own `CARRIER_READY=0` begin step left the arm step re-sending 0, and the RX window was never armed. Intent
 * goes to `stage` (see the hw_fstate contract), and the wire cannot clobber it (the observers only touch `have`).
 * Note: the comparison is deliberately against "latest intent, else reality", not against `have` alone: comparing
 * against `have` would silently drop a set-A-then-set-back-to-B sequence inside one batch. */
static uint32_t hw_target_now(int f){            /* the value this field is currently headed for */
    /* FREQ's `have` is not reality: nothing observes it, and most tunes bypass the engine (rf_tune direct, the hop), so
     * comparing a new FREQ against it would skip the retune whenever the request equals a stale value. The radio's own
     * channel is the truth here, as in the converge's bare-force case. */
    if(f == F_FREQ && !g_hws[f].staged) return g_cur_khz;
    return g_hws[f].staged ? g_hws[f].stage : g_hws[f].have;
}
static void hw_stage(int f, uint32_t val){       /* stage intent; no-op if already headed there */
    if((unsigned)f >= HW_NFIELDS) return;
    if(hw_target_now(f) != val){ g_hws[f].stage = val; g_hws[f].staged = 1; }
    else if(g_hws[f].staged) g_hws[f].staged = 1;   /* re-asked for = a fresh intent again, not a stale NAK */
}
static void hw_set  (int f, uint8_t  val){ hw_stage(f, (uint32_t)val); }   /* u8  (mode/CC/callslot…) */
static void hw_set16(int f, uint16_t val){ hw_stage(f, (uint32_t)val); }   /* u16 (MOD_GAIN, SQUELCH, PA_BIAS, TX_ON) */
static void hw_set32(int f, uint32_t val){ hw_stage(f, val); }             /* u32 (FREQ kHz) */
/* force-resend: re-assert whatever the field is headed for, even if it already matches reality */
static void hw_touch(int f){ if((unsigned)f < HW_NFIELDS) g_hws[f].force = 1; }
/* The one console field writer (`hw set` and `diag field`). Prints its own refusal; 1 = set (not yet converged). It
 * dispatches on the field's width (a u8 truncation would tune `hw set FREQ 6b6c0` to a few hundred kHz) and checks the
 * range (`hw set WORK_MODE 102` must not send 0x02). TX_ON is refused: it keys the transmitter outside every key-down
 * path (PA interlock arming, slot gate, nonce); use the key commands. */
static int hw_set_console(int i, uint32_t v){
    if((unsigned)i >= HW_NFIELDS){ puts_("no such field — see `hw dump`\n"); return 0; }
    if(i == F_TXON){ puts_("TX_ON is not settable here — key through `dmr2 tx` / `rf tx`\n"); return 0; }
    if((g_hwd[i].type == HW_T_U16 && v > 0xFFFFu) || (g_hwd[i].type != HW_T_U32 && g_hwd[i].type != HW_T_U16 && v > 0xFFu)){
        puts_("hw set: value wider than the field\n"); return 0; }
    /* FREQ must be a kHz the radio can tune (hex: `hw set FREQ 440000` would stage 4,456,448 kHz) (R-M5) */
#ifndef HWSET_FAULT_FREQ_ANY     /* fault injection (R-C3): any FREQ is accepted */
    /* a receive frequency: this unit's receive window (as stock), not the TX band test; every key-up re-checks its own
     * TX window (rf_tx_carrier), so an RX-only frequency refused here would be refused for nothing */
    if(i == F_FREQ && !var_rx_ok(BP_VARIANT(), v)){ puts_("hw set FREQ: REFUSED — kHz (HEX) inside this radio's receive window — e.g. 6b6c0 = 440000\n"); return 0; }
#endif
    if(g_hwd[i].type == HW_T_U32)      hw_set32(i, v);
    else if(g_hwd[i].type == HW_T_U16) hw_set16(i, (uint16_t)v);
    else                               hw_set(i, (uint8_t)v);
    return 1;
}
/* (VOCODER_SEL as last observed on the wire is g_hws[F_VOCODER].have: written by the observers only, so it is what the
 * wire carried, not what was intended.) */

static void hw_mark_all(void){ for(int i=0;i<HW_NFIELDS;i++) if(g_hwd[i].kind != HW_SCT_OBS) g_hws[i].force = 1; }

/* ---- ACK/NAK/error verification (no fire-and-forget) ----------
 * Every converge send waits for the SCT's 0x17 reply. A NAK (0x17 errcode != 0) is retried up to HW_ACK_RETRY times; a
 * persistent NAK is counted and its field/errcode recorded (surfaced by `hw acks`). A send that draws no 0x17 reply is
 * tolerated (many fields are legitimately fire-and-forget) but tallied. `hw acks off` restores the fire-and-forget path
 * for an A/B. */
#define HW_ACK_RETRY 2
/* Stock's own bound, not a chosen number: stock's converge counts failures and at `99 < ++fail` resets the count and
 * raises a flag, i.e. 100 attempts, then escalate. The same value gives up exactly where stock does. */
#define HW_CONVERGE_FAIL_MAX 100u
static uint32_t g_hw_converge_giveup = 0u;   /* fields abandoned after HW_CONVERGE_FAIL_MAX tries */
/* A re-armed NAK is the oldest intent, not the newest. The converge re-arms a refused field as `staged = 2` (below).
 * Every observer settles a pending intent only when the wire carries the same value (a sequence's intermediate write
 * must not cancel a fresh request), so without this a refused value would survive any later writer that put a
 * different one on the wire (the legacy direct writers: arm tables, the key's PROCESS_MODE) and the next converge would
 * re-drive it over them (e.g. PROCESS_MODE 0x82, refused after `hw mode dmr`, re-sent inside the TX arm). A re-armed
 * intent (2) is therefore superseded by any later write of its field; a fresh one (1) keeps the rule. Counted, not
 * silent. */
static uint32_t g_hw_renak_drops = 0u;
static inline void hw_obs_settle(hw_fstate *s, uint32_t v){
    if(s->staged && (s->stage == v || s->staged == 2u)){ if(s->stage != v) g_hw_renak_drops++; s->staged = 0; }
}
static uint8_t  g_hw_ack_check    = 1;     /* master enable */
static uint32_t g_hw_ack_sends    = 0;     /* total converge field sends */
static uint32_t g_hw_ack_naks     = 0;     /* persistent NAKs (survived the retries) */
static uint32_t g_hw_ack_noreply  = 0;     /* sends that drew no 0x17 reply */
static uint8_t  g_hw_ack_lastfield = 0, g_hw_ack_lastec = 0;
static const char *g_hw_ack_lastname = "-";

/* Apply one field and verify its reply. `v` is the value to put on the wire (the staged intent, or `have` for a
 * force-resend); const columns come from g_hwd[], mutable state from g_hws[]. Returns 1 = accepted (ACK or benign
 * no-reply), 0 = NAK after retries. Called under the caller's g_bus lock so the send+reply pair never interleaves. */
static uint8_t g_hw_wm_b1 = 0;   /* WORK_MODE payload byte 1 -- see hw_field_apply */
static int hw_field_apply(int fi, uint32_t v){
    const hw_fdesc *fp = &g_hwd[fi];
    int sdr = 0;
    g_hw_ack_sends++;
    for(int retry=0; ; retry++){
        if(fp->kind == HW_CODEC){
            sdr = codec_wr_p(fp->a, fp->b, (uint8_t)v);   /* AIC3204 via the SCT 0x40 relay; always drains */
        } else if(fp->kind == HW_RFIC){
            /* The RFIC answers, just not with an HPI 0x17: for a FREQ change the chip's answer is the PLL lock, which
             * rf_tune() polls and returns (1 = locked, 0 = never locked, rf.inc.c). Treating this branch as fire-and-
             * forget would make the AT1846S the one device class whose failed op reports success.
             * Note: the u16 RFIC registers stay unverified: readback is not uniform (0x30 mixes control with read-only
             * status and is unverifiable, see at1846_writeonly()), so "verify every RFIC write" has to follow that map
             * rather than be applied blanket. */
            if(fp->type == HW_T_U32){                               /* FREQ: the PLL lock IS the verdict */
                int ok = rf_tune(v);
                /* nothing else observes FREQ, so record it here: otherwise `hw dump` shows the 439000 seed and
                 * hw_mark_all() (`hw init`) re-tunes the radio to 439.000 MHz whatever channel it is on */
                if(ok){ g_hws[fi].have = v; g_hws[fi].known = 1; }
                return ok;
            }
            at1846_write(fp->b, (uint16_t)v);                       /* u16 RFIC reg (SQUELCH/PA_BIAS/TX_ON) */
            return 1;                                               /* not readback-uniform yet: see above */
        } else { /* HW_SCT */
            uint8_t f[5] = { fp->b, 0, 0, 0, 0 };
            if(fp->type == HW_T_U16){ f[1]=(uint8_t)(v>>8); f[2]=(uint8_t)v; }  /* u16 (MOD_GAIN 0x2c, big-endian) */
            else { f[1]=(uint8_t)v; }                                  /* u8 */
            /* WORK_MODE's second payload byte. Stock's phase 1 builds the record as {0x18, 03, 03, 00} (byte 1 = (prev
             * & 0xf0) + 3); every other caller wants byte1 = 0 and gets it, because g_hw_wm_b1 rests at 0. This avoids
             * a second writer for 0x18 in the phase-1 arm (the duplicate-writer defect the wire arbiter catches).
             * Retyping F_WORKMODE to U16 would silently corrupt every existing hw_set(F_WORKMODE, x) call site. */
            if(fp->b == 0x18) f[2] = g_hw_wm_b1;
            uint8_t len = fp->a ? fp->a : 2;                                /* record len (WORK_MODE=4, MOD_GAIN=3, else 2) */
            int sr = sct_send(hw_wire_type(fp->b), f, len);                 /* stock's packet type for THIS field */
            /* The trunk's redundant-write gate put nothing on the wire: there is no reply to wait for (waiting would
             * hold g_bus for SCT_ACK_MS, tally a no-reply and log a silence pinned on the previous send's field). Note:
             * a force (hw_touch / hw_mark_all) of a gated field is still suppressed when the value is known; changing
             * that alters the analog entry's wire and needs a bench A/B. */
            if(sr & (int)SCT_W_SUPPRESSED) return 1;
            sdr = g_hw_ack_check ? sct_wait_drain("hwck", SCT_ACK_MS, 12, 0) : 0;
        }
        if(!g_hw_ack_check) return 1;                      /* fire-and-forget: accept, do not inspect */
        if(!(sdr & 2)){                                    /* not a NAK */
            if(!(sdr & 1)) g_hw_ack_noreply++;             /* replied? bit0. no 0x17 => tolerate + tally */
            return 1;
        }
        /* A codec NAK is already retried by codec_wr_p() itself (audio.inc.c); retrying here too would make a
         * persistent codec NAK 3 x 3 = 9 relay writes (~2 s under g_bus) and three E_CODEC_NAK faults per converge. One
         * retry policy per device: the codec's own. */
        if(fp->kind == HW_CODEC) break;
        /* The observer recorded this value before the reply, so the shadow claims what the chip refused, and the
         * trunk's redundant-write gate (0x1A/0x18/0x10) would suppress the retry below as already held. A NAK un-knows
         * the field: the retry goes out. */
        g_hws[fi].known = 0;
        if(retry >= HW_ACK_RETRY) break;                   /* persistent NAK -> record below */
        rf_msdelay(15);                                    /* settle, then resend the SAME field */
    }
    g_hw_ack_naks++; g_hw_ack_lastfield = fp->b; g_hw_ack_lastec = g_sct_last_ec; g_hw_ack_lastname = fp->name;
    return 0;
}

/* ---- multi-byte SCT fields (0x39 modcal 13 B, 0x3d demod 23 B, 0x7a offset 9 B): the hw_bytes[] table ----
 * Byte arrays that do not fit the scalar table (u8/u16/u32), each with its own shadow buffer and applier (sct_send
 * type, {field, *buf bytes}, len+1). Filled from per-unit cal (0x39), the D878 demod template (0x3d) and the offset
 * (0x7a).
 * The lengths are the SCT's own, not chosen: stock's frame builder resolves every field's on-wire record length (the
 * field byte included; payload = len-1) from a table in the stock image, cross-checked against 14 fields emitted here:
 *     0x00=2  0x10=2  0x12=2  0x18=4  0x1c=3  0x1f=18 0x26=3  0x2c=3
 *     0x39=13 0x3c=12 0x3d=23 0x41=6  0x68=3  0x69=3  0x6b=13 0x6c=13 0x70=12 0x7a=9
 * The frame builder also pads the frame to an even byte count (that trailing 00 in every capture decode is padding,
 * not payload). Do not read a length off a capture; read it off this table. So 0x3d is 23 = field + 22 data: stock's
 * template is 24 bytes, and its last two are slack stock never transmits. There is no SCT field 0x12 carrying cal (see
 * hw_d878_tx_block). */
#define HW_NBYTES 3
enum { HW_B_MODCAL=0, HW_B_DEMOD, HW_B_OFFSET };
/* failn: consecutive NAKs, bounded like a field's; populated: hw_bytes_set() has filled buf (see
 * hw_shadow_invalidate) */
typedef struct { uint8_t field; uint8_t len; uint8_t *buf; uint8_t dirty; const char *name;
                 uint8_t populated; uint8_t failn; } hw_bytes;
static uint8_t g_hw_modcal[12], g_hw_demod[22], g_hw_offset[8];
static hw_bytes g_hw_bytes[HW_NBYTES] = {
    [HW_B_MODCAL] = { 0x39, 12, g_hw_modcal, 0, "DC_OFFSET_MODCAL" },  /* on-wire 13: 0x39 + 12 data */
    [HW_B_DEMOD]  = { 0x3d, 22, g_hw_demod,  0, "DEMOD" },             /* on-wire 23: 0x3d + 22 data (cv_demod3d[0]=0x3d) */
    [HW_B_OFFSET] = { 0x7a, 8,  g_hw_offset, 0, "DMR_OFFSET" },        /* on-wire  9: 0x7a +  8 data, per unit
                                                                        * via dmr_offset7a_fill */
};
/* apply one multi-byte field: sct_send(type, {field, *buf bytes}, len+1) + ACK/NAK tally. */
static int hw_bytes_apply(hw_bytes *bp){
    uint8_t f[32]; f[0] = bp->field;
    for(int i=0;i<bp->len && i<31;i++) f[1+i] = bp->buf[i];
    /* stock's capture shows t00 for 0x3d DEMOD and 0x39 in DMR (0x7a is t05): hw_wire_type, not the mode type. These
     * are single-writer fields, so the wire arbiter (which reports disagreement between two writers) cannot flag a
     * wrong type here. */
    sct_send(hw_wire_type(bp->field), f, (uint32_t)(1 + bp->len));
    int sdr = g_hw_ack_check ? sct_wait_drain("hwbk", SCT_ACK_MS, 12, 0) : 0;
    g_hw_ack_sends++;
    if(g_hw_ack_check && (sdr & 2)){ g_hw_ack_naks++; g_hw_ack_lastfield=bp->field; g_hw_ack_lastec=g_sct_last_ec; g_hw_ack_lastname=bp->name; return 0; }
    if(g_hw_ack_check && !(sdr & 1)) g_hw_ack_noreply++;
    return 1;
}

/* the SCT lifetime this shadow was last converged against: see g_sct_gen in sct.inc.c */
static uint32_t g_hw_seen_gen = 0;
static uint32_t g_hw_gen_invalidations = 0;   /* how many times the guard below actually fired (for `hw status`) */

/* Generation guard: inheriting state across an SCT reset is impossible. If the SCT has been reset since the last
 * reconcile, every shadow value describes a chip that no longer exists, so all of it is marked for re-send. No call
 * site has to remember, and a field or reset path added later is covered for free (see g_sct_gen).
 * It runs before the canon walk, not at the next converge. Run inside the converge, it would invalidate everything the
 * canon had just written and re-send it: sct boot -> g_sct_gen++; hw_sct_seq -> the canon writes 0x1d 0x77 0x2c 0x26
 * ...; hw_converge -> the guard fires and re-sends them all (0x1d x2, 0x77 x3, 0x2c x3, 0x26 x3, each the same value).
 * Reconciled at the start of the walk, the canon writes each field into a freshly invalidated shadow, and the converge
 * that follows sends only what the canon did not cover, which is the "send only the changed fields" the engine exists
 * to do. A field the canon never touches stays dirty and is still re-sent. */

static void hw_gen_check(void){        /* no-op unless the SCT has been reset since the last call */
    if(g_hw_seen_gen != g_sct_gen){
        g_hw_seen_gen = g_sct_gen;
        g_hw_gen_invalidations++;
        hw_shadow_invalidate();
    }
}

/* There is no TX-arm delay: the converge loop emits the TX-arm field writes back to back. (A delay probe here found
 * dPMR's ~270 ms between those writes, not in the canon walk, which `hw seqdelay` paces.) */

/* Converge: send every dirty field, clear its dirty bit. The caller must already hold g_bus (shared by hw_converge and
 * hw_apply), so a background thread (the RTOS service poll) cannot split a transaction; in single-thread mode g_bus is
 * a no-op. Returns the number of fields sent (0 = already converged). */
static int hw_converge_locked(void){
    int n = 0;
    hw_gen_check();
    /* The commit walks the field table in enum order, not in hw_set() call order, and that is load-bearing:
     * hw_dmr_tx_relay stages CARRIER, WORKMODE, VOCODER, CC while the table emits VOCODER, WORKMODE, CARRIER, CC;
     * emitting in call order would silently reorder the wire. Enum order also puts the codec output drivers last (HPL
     * unmute after routing and gain), as stock. */
    for(int i=0;i<HW_NFIELDS;i++){
        hw_fstate *st = &g_hws[i];
        if(g_hwd[i].kind == HW_SCT_OBS) { st->staged = 0; st->force = 0; continue; }  /* known, not owned */
        if(!st->staged && !st->force) continue;
        /* P1/R9 output-driver power: stock's MCU never writes this register by any route (see g_tx_r9 in voice.inc.c),
         * and hw_init()'s hw_mark_all() would otherwise emit it. Consume the pending flags so the shadow stays
         * coherent, but do not put the write on the wire. */
        if(i == F_OUTPWR && !g_tx_r9){ st->staged = 0; st->force = 0; continue; }
        /* staged intent wins; a bare force re-asserts what the chip already has */
        uint32_t sendv = st->staged ? st->stage : st->have;
        /* a bare force of FREQ re-asserts the channel the radio is on: most tunes bypass the engine (rf_tune direct,
         * the hop), so `have` is not reality for this one field */
        if(i == F_FREQ && !st->staged) sendv = g_cur_khz;
        /* `have` is not written here: the observers record what actually reached the chip, including any per-unit
         * substitution the trunk applies. Writing it here would overwrite reality with the pre-substitution literal. */
        /* Commit on success only, stock's contract (see the `stage` declaration). Stock leaves a refused field dirty
         * and re-drives it on the next converge pass, bounding the attempts
         * (`if (99 < ++fail) { fail = 0; flag = 1; }`). So: success -> consume the intent and reset the count; failure
         * -> leave it staged so the next converge re-drives it; HW_CONVERGE_FAIL_MAX (stock's 100) -> give up, drop the
         * intent so it cannot spin forever, and raise E_HW_CONVERGE naming the field. This is a re-drive on the next
         * pass, never an inline loop: that keeps the converge bounded in time (stock runs it inside a 2.5 ms guard
         * interval). hw_field_apply's own short ACK retry for SCT NAKs (HW_ACK_RETRY=2) is a separate mechanism. */
        if(hw_field_apply(i, sendv)){
            st->staged = 0; st->force = 0; st->failn = 0;      /* device confirmed: intent consumed */
        } else if(i == F_FREQ){
            /* A FREQ that did not lock is not re-driven by the converge: rf_tune idles 0x30 (rx_on/tx_on clear) and
             * sets T/R=RX, so re-driving it from the next converge, which runs inside the TX arm after the key, would
             * un-key a live over, again and again. The PLL watchdog owns lock recovery. */
            st->staged = 0; st->force = 0; st->failn = 0;
        } else if(++st->failn >= HW_CONVERGE_FAIL_MAX){
            st->staged = 0; st->force = 0; st->failn = 0;      /* bounded: stop re-driving */
            g_hw_converge_giveup++;
            fault_note(E_HW_CONVERGE, g_hwd[i].b, (uint8_t)i, 0);   /* a = field id, b = field index */
        } else {
            /* Still dirty: re-arm it here. The trunk's observer (hw_shadow_observe / hw_codec_observe) runs on the
             * send, before any reply, and has already cleared `staged` + `force` and set `have` to the value the chip
             * refused; without this a NAKed field would be silently dropped and never reach the give-up. Restore the
             * intent and un-know the field so the trunk's redundant-write gate cannot suppress the re-drive. */
            st->stage = sendv; st->staged = 2; st->known = 0;   /* 2 = a re-armed NAK: any later write supersedes it */
        }
        n++;
    }
    for(int i=0;i<HW_NBYTES;i++){
        if(g_hw_bytes[i].dirty){
            hw_bytes *bp = &g_hw_bytes[i];
            /* DMR_OFFSET 0x7a is DMR-only: stock sends it only in DMR. Every SCT reboot (`hw mode analog` -> sct_boot)
             * invalidates the shadow and re-marks the boot-populated 0x7a dirty, so it is withheld here in analog, at
             * the one emitter of the record (otherwise the console mode path diverges from the arm path, R-U1).
             * Withheld is still owed: the record stays dirty until a DMR converge sends it. FM->DMR does not reboot the
             * SCT (stock does not either: it never resets the SCT on a mode change), so a record cleared here as if
             * sent would leave the SCT keying DMR with the reset-default DMR_OFFSET until an MCU reboot (post-FM data
             * overs 0/5 decoded on air; with 0x7a forced out, `05 7a 00 82 02d0..` ACKed, 5/5 exact). The
             * hw_shadow_observe of the send clears `dirty`, so the record is sent once, at the first DMR converge.
             * g_init_7a_withheld counts withheld passes (each analog converge while it is owed),
             * not distinct records. */
            if(i == HW_B_OFFSET && g_mode != MODE_DMR){ g_init_7a_withheld++; continue; }
            /* same contract as the scalar fields: a NAKed record stays dirty (bounded), never cleared as sent */
            if(hw_bytes_apply(bp))                          { bp->dirty = 0; bp->failn = 0; }
            else if(++bp->failn >= HW_CONVERGE_FAIL_MAX)   { bp->dirty = 0; bp->failn = 0; g_hw_converge_giveup++;
                                                             fault_note(E_HW_CONVERGE, bp->field, (uint8_t)(HW_NFIELDS + i), 0); }
            else                                             bp->dirty = 1;
            n++;
        }
    }
    return n;
}
/* 0x7a DMR_OFFSET follows the TX power class, as stock's does. The value is per-unit cal with +0x14 on byte 1 at stock
 * PL 0/1 (calfmt.h cf_off7a); stock re-queues it on every DMR mode reload and on every power-level change. Sent only in
 * g_sct_init (the SCT boot), its PL class would freeze at whatever g_tx_pl was at boot. Called from the DMR RX arm
 * (dmr_drv_arm: entry and every post-over re-arm, off-air, never inside the order-sensitive TX key): if the bytes this
 * radio should hold now differ from the last ones the SCT saw (hw_shadow_observe records g_sct_init's send), stage
 * them; the arm's next converge emits the record. Equal bytes send nothing. Returns 1 when it staged a change. */
static uint32_t g_off7a_restage = 0;   /* `hw acks` evidence: times the class change re-staged 0x7a */
static int hw_off7a_refresh(int pl){   /* pl = the stock PL whose class the SCT should hold */
    uint8_t r[9];
    hw_bytes *bp = &g_hw_bytes[HW_B_OFFSET];
    if(!dmr_offset7a_fill(r, pl)) return 0;                   /* no valid cal: leave what boot sent */
    if(bp->populated && !memcmp(bp->buf, r + 1, 8)) return 0;
    memcpy(bp->buf, r + 1, 8);
    bp->populated = 1; bp->dirty = 1;
    g_off7a_restage++;
    return 1;
}
static int hw_converge(void){
    k_mutex_lock(&g_bus);
    int n = hw_converge_locked();
    k_mutex_unlock(&g_bus);
    return n;
}

/* ========================= 3. OUTPUT MUTE / GAIN ========================= */
/* HPL/HPR driver gain when unmuted. 0x14 = stock's analog play-time value (bit6 clear = unmuted). */
static uint8_t g_out_gain = 0x14;
static uint8_t g_muted    = 1;    /* start muted (matches the table's 0x40 seed) */
/* Every write of the output's mute state, by any writer: the four functions below are the only places g_muted is set
 * (check_local_tone.py). A tone that unmuted for its tune puts the mute back at its end only if this has not moved
 * since its own unmute: a write in between means the output's owner (the SCT's FM 0x10 event, a DMR arm or call end,
 * the console) took it over, and the tone's snapshot is stale (e.g. a boot jingle that snapshotted the boot-time mute,
 * then re-muted HPL for the whole boot after the SCT's 0x10 unmuted 15 ms into the tune). */
static uint32_t g_out_writes = 0;

static void hw_out_refresh(void){                 /* recompute HPL/HPR from gain+mute, force-send */
    uint8_t v = g_muted ? 0x40 : (uint8_t)(g_out_gain & 0x3F);
    /* This is intent ("the drivers shall be at v"), so it is staged, not written into `have`. The force stays: an
     * explicit mute/unmute must always land even if another writer (react loop / bring-up) already left the chip at v,
     * so it must not be gated by the value comparison. Staging supplies the value; the force defeats the gate. */
    /* F_HPR is not written: stock never writes HPR. In the stock D878 the audio-out gate's speaker leg is the HPL
     * gain/mute helper (`01 10 VAL`), its other leg is the mic enable/route, and the one function in the image that
     * writes P1/R0x11 has no callers (its two siblings each resolve to one caller, so this is a real asymmetry, not a
     * TBB/TBH analysis gap, R-R4). Writing HPR too would also put two forced codec writes back to back in one
     * hw_converge(), and the SCT cannot service two type-0x40 relay writes ~2 ms apart: the second one's 0x17 never
     * arrives (E-0102 "CODEC write got NO REPLY" on 01/11, ~1 per 10 unmutes; with the pair paced apart the fault
     * vanishes). Dropping HPR removes the back-to-back pair by construction. The force semantics for HPL are
     * unchanged. */
    hw_stage(F_HPL, v);
    hw_touch(F_HPL);
}
/* Same value, but dirty-gated (no hw_touch). The volume path runs on a ~100 ms poll, so it must not force-resend HPL
 * every tick, only when the gain moved; hw_out_refresh's force exists for explicit mute/unmute, which must land
 * unconditionally. Mute is preserved by construction: the same `g_muted ? 0x40 : gain` expression is the sole source of
 * the byte, so a volume update can never clear the D6 mute bit while muted. */
static void hw_out_apply_gain(void){
    uint8_t v = g_muted ? 0x40 : (uint8_t)(g_out_gain & 0x3F);
    hw_set(F_HPL, v);   /* HPL only: stock never writes P1/R0x11 (see hw_out_refresh) */
}
static void hw_mute(void){   g_muted = 1; g_out_writes++; hw_out_refresh(); hw_converge(); }
static void hw_unmute(void){ g_muted = 0; g_out_writes++; hw_out_refresh(); hw_converge(); }
/* The DMR arm's HPL unmute, for the arm table (bus already held -> converge_locked). Stock's entry converge unmutes at
 * the volume-derived gain; a literal F_HPL value in the table (one captured radio's pot position) would reset the
 * speaker gain at every over (dmr_rx_armtail runs it at each carrier onset), so the operator's volume would hold only
 * until the next call. The value comes from hw_out_refresh, the one place that computes it (`g_muted ? 0x40 :
 * g_out_gain`), and g_muted follows the chip. */
static void hw_hpl_unmute_locked(void){ g_muted = 0; g_out_writes++; hw_out_refresh(); hw_converge_locked(); }
/* And its mute twin, for the leave table: a bare F_HPL mute field would mute the chip but leave g_muted = 0, so the
 * next volume-knob change (hw_set_out_gain -> hw_out_refresh) would write the gain to F_HPL, un-muting HPL at idle or
 * in analog with nothing asking for it. Same value on the wire (0x40). */
static void hw_hpl_mute_locked(void){ g_muted = 1; g_out_writes++; hw_out_refresh(); hw_converge_locked(); }
static void hw_set_out_gain(uint8_t g){ g_out_gain = g & 0x3F; if(!g_muted){ hw_out_refresh(); hw_converge(); } }

/* ========================= 4. VOLUME (panel pot -> stock curve -> HP driver gain) =========
 * Stock's architecture: volume on the HP driver gain (P1/R16[5:0], SCT field 0x0d) through a two-stage table, not on
 * the DAC digital volume (see the header). Stock's own code:
 *     idx  = (level<=0) ? 0 : tbl1[bank*15 + (level-1)];
 *     byte = tbl2[idx];
 *     send SCT field 0x0d, 1 byte
 * The tables below are stock's bytes verbatim from the D878 v4.00 image, not derived and not tuned; an unrelated 2018
 * D878 full-chip dump carries the byte-identical tbl1, and tbl2's span is exactly the AIC3204 HP driver gain range
 * (-6..+29 dB).
 * Note: louder than a DAC-volume mapping at every position (see `hw volcurve`): the stock curve spans only -6..+29 dB
 * (35 dB) where a DAC map spans -60..0 dB, so the bottom of the pot rises a lot. That is stock behaviour. */

/* tbl1: 9 banks x 15 levels. Index [bank*15 + (level-1)] -> an index into tbl2. */
static const uint8_t g_vol_tbl1[9*15] = {
    0x00, 0x02, 0x04, 0x06, 0x09, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f, 0x10, 0x11, 0x12, 0x13, 0x14,   /* bank 0 */
    0x00, 0x02, 0x04, 0x06, 0x09, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f, 0x10, 0x11, 0x12, 0x13, 0x14,   /* bank 1 */
    0x00, 0x02, 0x04, 0x06, 0x09, 0x0c, 0x0e, 0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17,   /* bank 2 */
    0x00, 0x04, 0x06, 0x09, 0x0c, 0x0e, 0x10, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18, 0x19,   /* bank 3 */
    0x00, 0x09, 0x0c, 0x0e, 0x10, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x1b,   /* bank 4 */
    0x00, 0x09, 0x0c, 0x0e, 0x10, 0x12, 0x14, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x1b, 0x1c, 0x1d,   /* bank 5 */
    0x00, 0x09, 0x0e, 0x12, 0x14, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x1b, 0x1c, 0x1d, 0x1e, 0x1f,   /* bank 6 */
    0x00, 0x09, 0x0e, 0x12, 0x16, 0x18, 0x19, 0x1a, 0x1b, 0x1c, 0x1d, 0x1e, 0x1f, 0x20, 0x21,   /* bank 7 */
    0x00, 0x09, 0x0e, 0x12, 0x16, 0x18, 0x1a, 0x1c, 0x1d, 0x1e, 0x1f, 0x20, 0x21, 0x22, 0x23,   /* bank 8 */
};
/* tbl2: index -> the P1/R16[5:0] register byte. It is exactly (i-6) in 6-bit two's complement over the whole reachable
 * domain (tbl1's max index is 0x23 = 35), i.e. -6 dB .. +29 dB. Kept as stock's bytes rather than computed: 36 bytes is
 * not worth replacing verified data with an identity a future edit could drift from. */
static const uint8_t g_vol_tbl2[36] = {
    0x3a, 0x3b, 0x3c, 0x3d, 0x3e, 0x3f, 0x00, 0x01, 0x02, 0x03, 0x04, 0x05,
    0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f, 0x10, 0x11,
    0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x1b, 0x1c, 0x1d,
};
_Static_assert(sizeof(g_vol_tbl1) == 135, "stock volume tbl1 is 9 banks x 15 levels");
_Static_assert(sizeof(g_vol_tbl2) == 36,  "stock volume tbl2 must cover tbl1's max index 0x23");

static uint8_t g_vol_pct    = 80;      /* current applied volume % */
/* The three volume switches are constants at the values every radio runs with: the panel knob, stock's curve onto the
 * HP driver gain, bank 8. The branches they would select away from compile to nothing. */
static const uint8_t g_vol_manual = 0; /* 0 = follow the panel knob */
static uint8_t g_vol_have   = 0;       /* have we applied any volume yet (forces first write) */
static const uint8_t g_vol_on_hpl = 1; /* 1 = stock curve onto HP gain; 0 = legacy DAC digital vol */
/* Which of stock's 9 banks to use: this firmware's choice, the one invented number here. Stock picks the bank from
 * config not modelled here (one flag -> fixed bank 8; else one of two config bytes). Bank 8 is one of stock's three
 * behaviours (its fixed-bank path) and the only bank whose range spans all three separately reverse-engineered stock
 * literals 0x14/0x17/0x1D: under bank 0 (+14 dB max) 0x1D is unreachable, so a lower bank would contradict captured
 * values. */
static const uint8_t g_vol_bank = 8;

/* Stock, verbatim. level 0..15, bank 0..8 -> the P1/R16[5:0] byte.
 * Note: level 0 is not silence: stock yields tbl2[0] = 0x3a = -6 dB, the quietest gain. Silence is the separate D6 mute
 * bit; this firmware's 0% case mutes via F_DACMUTE (see hw_set_volume). */
static uint8_t hw_vol_curve(uint8_t level, uint8_t bank){
    if(bank  > 8)  bank  = 8;
    if(level > 15) level = 15;
    uint8_t idx = (level == 0) ? 0u : g_vol_tbl1[bank*15u + (level - 1u)];
    if(idx >= sizeof(g_vol_tbl2)) idx = sizeof(g_vol_tbl2) - 1u;   /* unreachable; keeps the index safe */
    return g_vol_tbl2[idx];
}
/* This firmware's: 1..100% -> stock level 1..15, linear, exact at both ends (1->1, 100->15). Stock's own pot->level
 * step is not reverse-engineered, so this is plumbing, kept as the same linear map the raw->pct conversion uses. */

static uint8_t hw_vol_level(uint8_t pct){
    if(pct == 0) return 0;
    if(pct > 100) pct = 100;
    return (uint8_t)(1u + (((uint32_t)(pct - 1u) * 14u + 49u) / 99u));
}

static void hw_set_volume(uint8_t pct){
    if(pct > 100) pct = 100;
    g_vol_pct = pct; g_vol_have = 1;
    if(g_vol_on_hpl){
        /* As stock: the DAC digital volume is not the volume control. It sits at 0 dB and the pot drives the HP driver
         * gain; parking DACL/DACR at 0 dB keeps the two paths from stacking. */
        hw_set(F_DACL, 0x00); hw_set(F_DACR, 0x00);
        if(pct == 0){
            hw_set(F_DACMUTE, 0x0C);                    /* 0% = silence (this firmware's; stock's level 0 is -6 dB) */
        } else {
            hw_set(F_DACMUTE, 0x00);
            g_out_gain = hw_vol_curve(hw_vol_level(pct), g_vol_bank);
            hw_out_apply_gain();                        /* dirty-gated; preserves mute by construction */
        }
    } else {
        /* Legacy path (the way back): AIC3204 DAC digital volume P0/R65-66, -60..0 dB in 1 dB steps. Values stay in the
         * valid 0x81..0xFF/0x00 band, never the reserved 0x01..0x7F/0x80. */
        if(pct == 0){
            hw_set(F_DACMUTE, 0x0C);                    /* mute L+R DAC */
        } else {
            int db = -60 + (60 * (int)pct) / 100;       /* 0%=-60dB .. 100%=0dB (1 dB steps) */
            uint8_t reg = (db >= 0) ? 0x00 : (uint8_t)(256 + db * 2);   /* 0.5dB/LSB, 2's-comp for <0 */
            hw_set(F_DACMUTE, 0x00);
            hw_set(F_DACL, reg); hw_set(F_DACR, reg);
        }
    }
    hw_converge();
}
static uint8_t hw_get_volume(void){ return g_vol_have ? g_vol_pct : 0; }

/* Panel volume knob = ADC ch12 (PC2), bench-verified: ch12 tracks the knob 1 (min)..4095 (max) rock-stable, while
 * ch10/PC0 reads uniform garbage (floating/unused on this board). Read with the clean averaged single-shot path
 * (adc_read_avg): the entropy free-running ADC returns garbage otherwise. The poll re-applies only on a real change
 * (deadbanded to avoid thrashing the ~50 ms codec bus) and only when the codec is reachable. (ch11/PC1 = battery
 * voltage; see batt_read_cv.) */
#define VOL_ADC_CH 12u
static uint8_t g_vol_last_pct = 0xFF;
static void hw_volume_poll(void){
    if(g_vol_manual || !g_hpi_ready || g_sctcap || g_tx_active) return;
    uint16_t raw = adc_read_avg(VOL_ADC_CH, 24);        /* 0..4095, clean averaged (NOT adc_read_ch) */
    uint8_t pct  = (uint8_t)(((uint32_t)raw * 100u) / 4095u);
    uint8_t d    = (pct > g_vol_last_pct) ? (pct - g_vol_last_pct) : (g_vol_last_pct - pct);
    int first    = (g_vol_last_pct == 0xFF);   /* read before the assignment below overwrites it */
    /* 1% granularity: re-apply on any >=1% change. No bus thrash: the poll is rate-limited by the caller (~6.7/s
     * single-thread, ~2.5/s RTOS), and hw_set_volume dirties at most 2 fields per tick: HPL on the stock-curve path
     * (and only when the curve output moved: 100 pot steps collapse onto 15 levels, so most 1% ticks are a no-op at the
     * wire), or DACL/DACR on the legacy path; the 0<->non-0 mute edge adds F_DACMUTE. Stock samples the pot every
     * 100 ms (TIMER5), so this is well within budget. */
    if(g_vol_last_pct == 0xFF || d >= 1){
        g_vol_last_pct = pct; hw_set_volume(pct);
        /* Show it: this edge is the exact moment the knob moved enough to change the hardware, so it needs no new
         * polling. The first call after a reset (g_vol_last_pct == 0xFF) is not an operator action, so it sets the
         * level without announcing it (otherwise every boot would open with a volume banner). */
        if(!first){ bl_activity();     /* the pot is an operator control: moving it wakes the screen */
            char b[16]; char *q=b;
            *q++='V'; *q++='O'; *q++='L'; *q++=' ';
            if(pct >= 100u) *q++='1';
            if(pct >= 10u)  *q++=(char)('0' + (pct/10u)%10u);
            *q++=(char)('0' + pct%10u); *q++='%'; *q=0;
            ui_notify(UI_INFO, b); }
    }
}

/* ========================= 5. MIC ROUTING (TX only; OFF for RX by construction) ========================= */
/* The analog entry stages the mic route + PGA like the DMR arm (hw_mic_gain_stage_locked): the stock D878 stages the
 * mic route + PGA (field 0xe) and the AGC (0xf) from the Mic Gain level on every mode load, analog included.
 * (Checked by check_analog_stock.py, rule 7.) `hw mic off` is a diagnostic. */
static void hw_mic_disable(void){ hw_set(F_MICL, 0x00); hw_converge(); }
static void hw_mic_gain(uint8_t g){ hw_set(F_MICL, g); hw_converge(); }

/* Mic gain: stock's 5-level setting, one value, three registers. Stock looks the codeplug Mic Gain level up in a table
 * and stages the same byte v into fields 0xe and 0xf; the converge then sends
 *   0xe -> the mic enable / route / volume L : P1/R0x34 = 0x80, P1/R0x3B (L-MICPGA gain) = v
 *   0xf -> the AGC                           : P0/R0x56 (AGC enable+target) = v|0x80, P0/R0x58 (AGC max gain) = v
 * Level 3 = 0x20 = stock's cold-entry capture. Stock never writes the AGC dynamics (P0/R0x57/0x59/0x5A: absent from
 * the image). The menu's Mic Gain drives g_mic_gain_lvl; the DMR arm stages from it (S_CALL,
 * per-call tail included). */
static const uint8_t k_mic_gain_tab[5] = { 0x18, 0x1c, 0x20, 0x24, 0x2a };   /* stock, levels 1..5 */
static uint8_t g_mic_gain_lvl = 3;                                           /* 1..5; persisted via prefs */
static uint8_t mic_gain_val(void){
    uint8_t l = g_mic_gain_lvl;
    if(l < 1u || l > 5u) l = 3u;
    return k_mic_gain_tab[l - 1u];
}
/* The arm-table steps (run_table holds g_bus), in stock's per-field order, each touched and converged exactly as the
 * three S_FIELD steps they replace were: same bytes, same order, on the default level.
 * hw_codec_cal_stage_locked: the DMR arm's codec gains, staged from this unit's cal (as stock: cal 0x92/0x93/0x94), one
 * converge per field in the table's order. */
static void hw_codec_cal_stage_locked(void){
    hw_set(F_LOL,  cal_codec_gain(0)); hw_touch(F_LOL);  hw_converge_locked();
    hw_set(F_LOR,  cal_codec_gain(1)); hw_touch(F_LOR);  hw_converge_locked();
    hw_set(F_MICR, cal_codec_gain(2)); hw_touch(F_MICR); hw_converge_locked();
}
static void hw_mic_gain_stage_locked(void){
    uint8_t v = mic_gain_val();
    hw_set(F_MICL,     v);                  hw_touch(F_MICL);     hw_converge_locked();
    hw_set(F_ADCAGC,   (uint8_t)(v | 0x80)); hw_touch(F_ADCAGC);   hw_converge_locked();
    hw_set(F_ADCAGCMX, v);                  hw_touch(F_ADCAGCMX); hw_converge_locked();
    micgate_stage_locked();                 /* the AGC noise gate for a digital transmit path (audio.inc.c) */
}
/* The menu apply (settings_service: taking g_bus is legal there). Records the level and pushes it to the codec in DMR
 * and analog: stock's menu setter stages fields 0xe/0xf with no mode check. In analog the mic is the TX audio source
 * (CT3258 Analog Setup §6: mic -> ADC-L -> SCT -> DAC-L -> VCO), so 0 dB here would be ~16 dB under stock's level 3. */
static void hw_mic_gain_apply(uint8_t lvl){
    if(lvl < 1u || lvl > 5u) return;
    g_mic_gain_lvl = lvl;
    if(g_mode != MODE_DMR && g_mode != MODE_ANALOG) return;   /* no SCT codec path to stage into (off) */
    uint8_t v = mic_gain_val();
    hw_set(F_MICL, v); hw_set(F_ADCAGC, (uint8_t)(v | 0x80)); hw_set(F_ADCAGCMX, v);
    hw_converge();
}

/* ========================= 6. RX / TX (WORK_MODE) ========================= */
/* (No standalone idle/RX/TX setters: WORK_MODE is driven by the mode entries, the arm tables and the key paths.) */

/* ========================= 7. MODE ENTRY (mirrors analog_digital_mode_entry) ========================= */
/* Load the mode's SCT field set into the shadow (mark dirty). Codec output stays as-is (mute state is
 * owned by the react/hw_mute path). Mic left OFF for RX. */
static void hw_load_mode_fields(uint8_t mode){
    switch(mode){
        case MODE_ANALOG:
            hw_set(F_VOCODER,  0x10);   /* analog vocoder */
            hw_set(F_PROCMODE, 0x80);   /* 128 = analog */
            hw_set(F_WORKMODE, 0x01);   /* RX */
            hw_set(F_CARRIER,  0x00);
            hw_set(F_MICL,     mic_gain_val());   /* stock's Mic Gain level (field 0xe, mode-common) */
            break;
        case MODE_DMR:
            hw_set(F_VOCODER,  0x04);   /* AMBE+2 firmware load (the canon then re-selects 0x10 as the final DMR
                                         * personality: the authoritative vocoder sequence is driven by
                                         * hw_dmr_entry(g_dmr_canon); this scalar is only the bench seed) */
            hw_set(F_PROCMODE, 0x82);   /* Layer-2 0x02 | bit7: the stock DMR channel entry (g_dmr_canon) rests
                                         * PROCESS_MODE at 0x82 */
            hw_set(F_WORKMODE, 0x01);
            hw_set(F_CARRIER,  0x02);
            hw_set(F_MICL,     0x00);
            break;
        case MODE_DPMR:
            hw_set(F_VOCODER,  0x04);   /* AMBE+2 */
            hw_set(F_PROCMODE, 0x03);   /* Easy/Layer-3 */
            hw_set(F_WORKMODE, 0x01);
            hw_set(F_CARRIER,  0x02);
            hw_set(F_MICL,     0x00);
            break;
        default: /* MODE_OFF */
            hw_set(F_WORKMODE, 0x00);
            break;
    }
}

/* Map the MODE_ enum to sct_boot's personality index. Stock boots the SCT with personality 0 (the raw 2048 B blob) for
 * DMR and analog alike: DMR-vs-analog is field values + TYPE-0x05 framing, not a different boot blob. Personality 1
 * loads an app that rejects DMR TYPE-5 config (errcode 6; NAKs went 180 -> 0 with DMR booted on personality 0). */
static int hw_sct_personality(uint8_t mode){
    (void)mode; return 0;   /* every remaining mode uses SCT personality 0 */
}

/* Orchestrated mode change: reboot the SCT to the personality, load the mode's SCT/vocoder fields, converge. Mirrors
 * stock's mode entry (mode + cmd type -> SCT reboot -> the field engine re-converges). Note: like stock's, this is the
 * SCT-personality + config-field step only: it does not tune the AT1846S or raise the audio output stage (rf_tune and
 * hw_unmute, called separately, as stock keeps RF/PA in their own drivers).
 * Returns sct_boot() status: 0x01/0x0a = app loaded (success); 0x00 / -1 (timeout) / -3 (bad mode) = boot failed. Only
 * converge onto the SCT when it actually loaded, or the fields go nowhere. */
static int radio_mode_entry(uint8_t mode);   /* below: the channel entry; `hw mode` analog/dmr go through it */
static int pair_mode_change_refused(uint8_t mode);   /* pair_wire.inc.c (later) */
static int hw_set_mode(uint8_t mode){
    int r;
    if(pair_mode_change_refused(mode)) return -4;   /* the pairing's outcome is decided in DMR */
    /* Analog and DMR are the operator's entries, not a second implementation (R-U1): a reboot + field load alone has no
     * codec init, no 0x3c, no SQ/CTC records for analog, and no AT1846S DMR entry at all for DMR (after `hw mode
     * analog`, `hw mode dmr` would leave 0x30=0x7026 (25 kHz) and 0x58/0x40 in the analog map while g_mode read DMR).
     * Off / dPMR keep this path. */
    if(mode == MODE_ANALOG || mode == MODE_DMR){ k_mutex_lock(&g_bus); r = radio_mode_entry(mode); k_mutex_unlock(&g_bus); return r; }
    k_mutex_lock(&g_bus);
    mon_set_mode(mode);                          /* single source of truth for the mode (dashboard reads it) */
    r = sct_boot(hw_sct_personality(mode));      /* the "reboot": reset + stream the personality */
    if(r==0x01 || r==0x0a){ hw_load_mode_fields(mode); hw_converge(); }  /* app loaded -> push config */
    k_mutex_unlock(&g_bus);
    return r;
}

/* ===================== 7b. FIELD-DRIVEN DMR ENTRY ===================== */
/* Why: a flat replay of g_dmr_canon (send bytes, RDY-poll drain, discard the reply) is byte-for-byte identical to stock
 * on the wire, yet leaves the SCT in analog FM. The gap is the two things stock's field engine does that flat replay
 * does not:
 *   (1) Reply-aware: stock's per-field setter sends field 0x18 (WORK_MODE), then reads the ACK and branches on it.
 *   (2) WORK_MODE post-logic: after WORK_MODE lands, stock runs a branch keyed on the resting mode:
 *         RX (1)   -> codec HPL re-apply + state
 *         TX (2)   -> the DMR call setup: build and send the LC / start the superframe framing (what actually starts
 *                     4FSK; a flat replay of WORK_MODE=TX never fires it)
 *         idle (0) -> idle handling
 * This section runs the DMR channel entry on the field engine: the same bytes, reply-aware, with a WORK_MODE seam
 * (hw_workmode_post) where the TX call setup plugs in. */

static uint8_t  g_hw_last_wm   = 0xFF;   /* last WORK_MODE value the engine drove (0/1/2) */
static uint32_t g_hw_seq_naks  = 0;      /* NAKs (0x17 errcode!=0) seen during the last hw_sct_seq */

/* Keep the scalar shadow coherent when a raw {type,n,bytes} record for a modelled SCT field goes out outside the
 * trunk's view. Only for the two hand-written callers that are not table walks (hw_workmode_set's 0x18 and
 * dmr_cycle_send's 0x77, both genuinely u8): every record walked by hw_run_seq goes through the trunk, where
 * hw_shadow_observe() records it correctly, width and all. It refuses anything wider than one payload byte rather than
 * truncating (`val` is u8: a canon `t05 f2c 0d ac` would set MOD_GAIN.have = 0x0d instead of 0x0dac). */
static void hw_shadow_sync(uint8_t field, uint8_t val){
    for(int i=0;i<HW_NFIELDS;i++)
    /* A write satisfies a pending request iff it carries the requested value. Clearing `staged` unconditionally would
     * let the sequence's own intermediate CR=0 cancel a pending CR=2 (the RX-arm bug); never clearing it would make
     * the converge after hw_dmr_entry re-send the 16 fields hw_load_mode_fields() staged and the canon then wrote.
     * Comparing the value distinguishes the two exactly. */
        if(HW_IS_SCT(g_hwd[i].kind) && g_hwd[i].b==field){
            if(g_hwd[i].type != HW_T_U8) return;   /* wider than u8: refuse, do not truncate */
            g_hws[i].have = val;
            hw_obs_settle(&g_hws[i], (uint32_t)val);
            g_hws[i].force = 0; g_hws[i].known = 1; return; }
}


/* The trunk feeds the shadow. Called from sct_field_send_m_real() for every outbound record, from all writers, after
 * the gate and the per-unit substitution: it records what actually reached the SCT, so the shadow is authoritative for
 * every writer without editing any call site (a shadow with one reporter goes stale the moment voice.inc.c,
 * audio.inc.c or a replay table writes the same field).
 * Scope: SCT scalar and multi-byte records, plus the t40 codec relay, decoded in its own branch below (a t40 record has
 * field id 0x00 with a page/reg payload, so it must never reach the scalar field lookup, which would corrupt whatever
 * field 0x00 maps to). For everything else the type filter matches hw_sct_seq's rule: only DMR/analog config types
 * carry a scalar field record. The RFIC does not come through this trunk; hw_rfic_observe handles it.
 * `force` is cleared: the field was just transmitted, so by definition it is converged. */
/* WORK_MODE is a 4-byte record ({0x18, mode, b1, b2}) on a U8 field: `have` holds only the mode, so a gate that rebuilt
 * the record with b1/b2 = 0 would suppress {18,03,00,00} after another writer's phase-1 {18,03,03,00}, against a chip
 * still holding b1 = 3. The observer keeps the tail; the gate compares it. */
static uint8_t g_hw_wm_tail[2];

/* The AT1846S counterpart of hw_shadow_observe(). Called from at1846_write() for every RFIC write, so the modelled
 * registers can never hold a value the chip does not. F_FREQ is a u32 kHz value derived from the 0x29/0x2A register
 * pair, not the raw halves, so it is deliberately not observed here: rf_tune owns it and writes both halves, and
 * observing one half would put a 16-bit register value into a field that means kilohertz. */
static void hw_rfic_observe(uint8_t reg, uint16_t val){
    for(int i=0;i<HW_NFIELDS;i++){
        if(g_hwd[i].kind != HW_RFIC || g_hwd[i].type == HW_T_U32) continue;
        if(g_hwd[i].b != reg) continue;
        g_hws[i].have = val;
        hw_obs_settle(&g_hws[i], (uint32_t)val);   /* see hw_shadow_sync + hw_obs_settle */
        g_hws[i].force = 0; g_hws[i].known = 1;
        return;
    }
}

/* The AIC3204 counterpart of hw_shadow_observe / hw_rfic_observe. Called from one place, the t40 branch of
 * hw_shadow_observe() below, i.e. the trunk. That covers every codec write in the firmware, because all four 0x40
 * emitters (codec_wr_p, codec_relay_wr, the replay tables via hw_run_seq, the misc_cmds probe) reach the trunk:
 * sct_send() is a macro over sct_send_at() -> sct_field_send_m_real(). Do not add direct calls in those emitters: they
 * would be redundant (the observer is idempotent), and a "do not record a NAK" guard there could never fire, because
 * the trunk observes before the reply exists.
 * So codec writes are recorded on the same terms as every SCT field: what went on the wire, pre-reply. A persistent NAK
 * leaves the shadow claiming a value the chip refused, a risk shared with all SCT fields.
 * Without it, codec change detection is dead: with intent in `stage`, nothing else writes `have` for codec fields, so
 * every comparison in hw_stage() would run against the power-on seed and re-send unchanged values (`hw vol d50`
 * twice re-sends DAC-L/R).
 * Note: page and reg must both match. The AIC3204 register number is only unique within a page, and the table holds
 * pairs that would alias on reg alone (P0/R0x40 DAC_MUTE vs the page-1 entries). codec_rd_p's page-select write is
 * codec_wr_p(0x00,0x00,page) = P0/R0, which no field models. */
static void hw_codec_observe(uint8_t page, uint8_t reg, uint8_t val){
    for(int i=0;i<HW_NFIELDS;i++){
        if(g_hwd[i].kind != HW_CODEC) continue;
        if(g_hwd[i].a != page || g_hwd[i].b != reg) continue;
        g_hws[i].have = val;
        hw_obs_settle(&g_hws[i], (uint32_t)val);   /* see hw_shadow_sync + hw_obs_settle */
        g_hws[i].force = 0; g_hws[i].known = 1;
        return;
    }
}

/* The redundant-write gate asks the one shadow (g_hws[].have), byte for byte.
 * Scope is only the fields carrying a gate_slot (0x1A, 0x18, 0x10, 0x2D). Widening it to every modelled field is
 * rejected: stock repeats config fields on purpose (0x2c x21, 0x77 x22, 0x26 x24 in one cold channel entry), so
 * suppressing repeats would make the wire diverge from the reference for reasons not yet reverse-engineered.
 * It rebuilds the canonical record from `have` and compares every byte (a one-byte payload hash could collide, and
 * could not tell apart 0x18 records differing only in bytes [2]/[3]).
 * Note: it deliberately does not compare the packet type: type conflicts are the wire arbiter's job. */
static int hw_gate_redundant(uint8_t type, const uint8_t *f, uint32_t n){
    (void)type;
    if(n < 2) return 0;
    uint8_t field = f[0];
    for(int i=0;i<HW_NFIELDS;i++){
        /* HW_IS_SCT, not ==HW_SCT: an observe-only field (HW_SCT_OBS: CODEC_SELECT, SCRAMBLER_SEED, ...) is one the
         * engine never drives, but the observer records it just the same, so `have` is exactly as trustworthy here as
         * for a driven field (otherwise 0x2d is ungateable whatever gate_slot says). */
        if(!HW_IS_SCT(g_hwd[i].kind) || g_hwd[i].b != field) continue;
        if(!g_hws[i].known) return 0;                        /* never observed => never suppress */
        uint8_t want_len = g_hwd[i].a ? g_hwd[i].a : 2u;
        if(n != want_len || n > 5u) return 0;                /* different record shape => a different write */
        uint8_t rec[5] = { field, 0, 0, 0, 0 };
        if(g_hwd[i].type == HW_T_U16){ rec[1]=(uint8_t)(g_hws[i].have>>8); rec[2]=(uint8_t)g_hws[i].have; }
        else                          rec[1]=(uint8_t)g_hws[i].have;
        if(field == 0x18u){ rec[2] = g_hw_wm_tail[0]; rec[3] = g_hw_wm_tail[1]; }   /* see g_hw_wm_tail */
        for(uint32_t k = 0; k < n; k++) if(f[k] != rec[k]) return 0;
        return 1;                                            /* byte-for-byte what the chip already holds */
    }
    return 0;                                                /* not modelled => cannot know => never suppress */
}
/* A write that bypasses the trunk (sct_raw_diag) leaves `have` stale, so forget it: "unknown" is always safe and costs
 * at most one redundant write. */
static void hw_gate_forget(void){
    /* HW_IS_SCT: must match hw_gate_redundant's scope exactly. The gate honours observe-only fields (0x2d
     * CODEC_SELECT), so "forget what the chip holds" must reach them too: a CODEC_SELECT left known across an SCT
     * reset would be suppressed on the next entry, against a chip that has just lost it, and the codec would never be
     * selected. Whatever the gate may suppress, this must be able to un-know. */
    for(int i=0;i<HW_NFIELDS;i++) if(HW_IS_SCT(g_hwd[i].kind)) g_hws[i].known = 0;
}

/* The same rule for the codec. A diagnostic that raw-pokes an engine-owned codec register (audio beep, loopback, micvu,
 * sct acktest) leaves `have` stale, and the next converge suppresses a write as redundant against a value the chip no
 * longer holds (all engine-owned codec registers are also written raw somewhere; the tone framework poking P1/R0x10,
 * the HP driver gain = the volume control, is one case). Call this after any direct codec write that bypasses the
 * field trunk. */
static void hw_codec_forget(void){
    for(int i=0;i<HW_NFIELDS;i++) if(g_hwd[i].kind==HW_CODEC) g_hws[i].known = 0;
}

/* The chip refused this field's last write (the trunk saw the NAK): whatever the observer recorded for it is not held,
 * so the redundant-write gate must not suppress the next write of it. Same scope as hw_gate_forget. */
static void hw_shadow_unknow_ex(uint8_t field, uint8_t sure){
    for(int i=0;i<HW_NFIELDS;i++) if(HW_IS_SCT(g_hwd[i].kind) && g_hwd[i].b == field) g_hws[i].known = 0;
    /* Only a refusal attributed to this field (sure) re-sends its multi-byte records (0x39 modcal / 0x3d demod / 0x7a
     * offset). hw_shadow_observe clears their dirty flag at send, so a refused one is believed applied and must be
     * re-sent (only real bytes: populated). The NAK ring's un-know cannot say which outstanding send a late NAK refers
     * to, so it is unsure: then the gate just stops suppressing the next write (known = 0), which is all the doubt
     * warrants, and accepted records are not re-sent mid-call for nothing. */
    if(!sure) return;
    for(int i=0;i<HW_NBYTES;i++) if(g_hw_bytes[i].field == field && g_hw_bytes[i].populated) g_hw_bytes[i].dirty = 1;
}
static void hw_shadow_unknow(uint8_t field){ hw_shadow_unknow_ex(field, 1u); }
/* a refused/unanswered raw record, by its shape: a type-0x40 codec record {0x00,page,reg,val,..} names a codec register
 * (hw_shadow_observe recorded it as held), anything else names an SCT field by its first byte */
static void hw_raw_unknow(uint8_t type, const uint8_t *b, uint32_t n, uint8_t sure){
    if(!b || !n) return;
    if(type == 0x40u){
        if(n >= 3u && b[0] == 0x00u)   /* {0x00,page,reg}: the ring keeps the first 3 bytes */
            for(int i=0;i<HW_NFIELDS;i++) if(g_hwd[i].kind == HW_CODEC && g_hwd[i].a == b[1] && g_hwd[i].b == b[2]) g_hws[i].known = 0;
        return;
    }
    hw_shadow_unknow_ex(b[0], sure);
}
static void hw_shadow_observe(uint8_t type, const uint8_t *f, uint32_t n){
    if(n < 2) return;
    /* A type-0x40 record is a codec write, and the replay tables are full of them: dmr_init.h carries ~30 t40 records
     * driving eight modelled registers (P1/R0x12 LOL, R0x13 LOR, R0x3b MICL, R0x3c MICR, R0x10 HPL, R0x34 MIC_ROUTE,
     * P0/R0x56 ADC_AGC, R0x58 AGC_MAX): the canon's own mic-arm and HPL mute/unmute trajectory. Layout {0x00, page,
     * reg, val, 0x00, 0x00}, the 6-byte frame codec_wr_p and codec_relay_wr both build (that length is stock's; see
     * codec_relay_wr in voice.inc.c).
     * Note: deliberately asymmetric. This records what was put on the wire (it observes before the send/retry loop, the
     * trunk's convention for all SCT fields), whereas codec_wr_p records only what was not NAKed, because it has a
     * real per-write NAK in hand. */
    if(type == 0x40u){
        if(n >= 4 && f[0] == 0x00u) hw_codec_observe(f[1], f[2], f[3]);
        return;
    }
    if(type == 0x20u || type == 0x23u) return;                    /* field query / disconnect */
    if(!((type & 0x0Fu) == 0x05u || type == 0x00u || type == 0x03u)) return;
    uint8_t field = f[0];
    if(field == 0x01u || field == 0x43u) return;                  /* streaming data, not config state */
    for(int i=0;i<HW_NFIELDS;i++){
        if(!HW_IS_SCT(g_hwd[i].kind) || g_hwd[i].b != field) continue;
        uint8_t want = g_hwd[i].a ? g_hwd[i].a : 2u;                /* the field's canonical record length */
        if(n != want) return;                                     /* a record not modelled: do not guess */
        if(g_hwd[i].type == HW_T_U16) g_hws[i].have = (uint32_t)((f[1] << 8) | f[2]);
        else                         g_hws[i].have = f[1];
        if(field == 0x18u){ g_hw_wm_tail[0] = f[2]; g_hw_wm_tail[1] = f[3]; }   /* the whole
                                                                                 * record (see g_hw_wm_tail) */
        hw_obs_settle(&g_hws[i], g_hws[i].have);   /* see hw_shadow_sync + hw_obs_settle */
        g_hws[i].force = 0; g_hws[i].known = 1;
        return;
    }
    for(int i=0;i<HW_NBYTES;i++){                                 /* 0x39 modcal / 0x3d demod / 0x7a offset */
        if(g_hw_bytes[i].field != field) continue;
        if(n != (uint32_t)(1 + g_hw_bytes[i].len)) return;
        for(int k=0;k<g_hw_bytes[i].len;k++) g_hw_bytes[i].buf[k] = f[1+k];
        g_hw_bytes[i].dirty = 0;
        g_hw_bytes[i].populated = 1;                              /* it now holds real bytes:
                                                                   * see hw_shadow_invalidate */
        return;
    }
}

/* Invalidate the shadow: call after any SCT reset / personality reload. Marks fields dirty so the next
 * hw_converge_locked() re-emits them instead of assuming the SCT still holds the old values; otherwise the engine
 * silently skips the mode writes after a reinit and the SCT sits at its personality defaults (WORK_MODE=0x00,
 * VOCODER_SEL=0x04) while every write is ACKed. An ACK proves the packet was well-formed, not that it was applied.
 * Both tables: an SCT reboot resets the multi-byte records in g_hw_bytes[] (0x39 DC_OFFSET_MODCAL, 0x3d DEMOD, 0x7a
 * DMR_OFFSET) exactly like the scalars. Missing 0x39 (the DC offset and the modulator cal) sends a cold `hw txaes` on
 * air 3 kHz off and 2.1x over-deviated (carrier -6877 Hz, 2899 Hz deviation), and a stock radio decodes nothing.
 * Note: SCT only, not "everything". An SCT reset does not touch the AT1846S, so its shadow stays authoritative, and
 * force-resending it mid-key writes F_TXON = AT1846S reg 0x30 back to its idle value 0x4026, which un-keys the
 * transmitter (the firmware reports a clean key while nothing reaches the air). Re-send what the reset destroyed,
 * nothing more: a superfluous re-send is not free when the field is a direction/keying register. */
static void hw_shadow_invalidate(void){
    /* HW_IS_SCT for `known`, as in hw_gate_forget: the gate can suppress an observe-only field, so a reset must be able
     * to un-know one. `force` stays on the driven fields only: force means "converge must re-send this", and converge
     * never emits an observe-only field, so setting it there would be a promise nothing keeps. */
    for(int i=0;i<HW_NFIELDS;i++) if(HW_IS_SCT(g_hwd[i].kind)){ g_hws[i].known=0; if(g_hwd[i].kind==HW_SCT) g_hws[i].force=1; }
    /* Only the records that were actually filled (populated). g_hw_modcal[12] / g_hw_demod[22] / g_hw_offset[8] are
     * zero-initialised and not filled on every path, so marking them all dirty would re-send all-zero 0x39/0x3d/0x7a
     * records over the correct canon values (deviation 758 -> 235 Hz, the carrier shifted). Re-sending a buffer that
     * never held anything destroys what a different writer correctly sent. */
    for(int i=0;i<HW_NBYTES;i++) if(g_hw_bytes[i].populated) g_hw_bytes[i].dirty=1;   /* 0x39/0x3d/0x7a */
    g_hw_last_wm = 0xFF;
}

/* WORK_MODE (0x18) post-logic seam: mirrors stock's branch after the field lands. Records the resting mode for status.
 * `reply` is the sct_wait_drain result of the WORK_MODE send (bit0 = ACK/echo, bit1 = NAK). */
static void hw_workmode_post(uint8_t val, int reply){
    /* a NAKed WORK_MODE did not land: do not record it as the resting mode, and do not re-know the field the trunk just
     * un-knew */
    if(reply & 2) return;
    g_hw_last_wm = val;
    hw_shadow_sync(0x18, val);
    /* stock's branch on the resting mode, traced to the SCT wire:
     *   val==1 (RX)   -> codec HPL re-apply (the audreact/canon already covers HPL): omitted.
     *   val==0 (idle) -> teardown: omitted (the mode change handles it).
     *   val==2 (TX)   -> the DMR call setup, fully traced to the LC burst builder: sct_hpi(type=5, field=0x43,
     *      [fp][09][9B LC], timeout 0). Its SCT-wire effect is exactly the 5-frame LC burst pump (fp 01/01/01/11/02,
     *      body bc614e), fired back to back, byte for byte the stock TX capture's records 1-5. So
     *      that is reproduced here. */
    if(val == 0x02) dmr_tx_burstpump(g_dmr_specseq, g_dmr_cc);   /* the 5-frame call-start LC burst (specseq honours the
                                                                  * spec TYPE-0x08 + CC framing) */

}

/* Reply-aware, field-driven walk of a {TYPE, N, field-bytes...} SCT sequence (g_dmr_canon format). Unlike
 * sct_replay_burst (send + RDY poll + discard), this reads each field's 0x17 ACK (counting NAKs via g_sct_naks) and
 * invokes the WORK_MODE post-logic seam. The caller holds g_bus. Returns the number of records driven. Per-unit
 * substitution applies (see sct_canon_subst() in voice.inc.c for why substitute rather than delete or add records;
 * digital=1: these are the DMR channel-entry canons, so 0x39 resolves against struct C/D by frequency).
 * Attribution: each record is attributed to whoever supplied the table, not to a line inside this function (a report
 * naming a shared trunk says nothing about the caller). _hw_seq_file/_hw_seq_line carry the origin through the walk.
 * Load pacing: HW_SEQ_DELAY_MS (2 ms) after every record, the delay that separates the two dPMR deviation states
 * (~1128 Hz vs ~1265 Hz, the only wire difference being ~270 ms of extra inter-command delay from retried unanswered
 * writes; DMR shows the same bimodality, ~1250 Hz with no delay vs ~3100 Hz with delay, and its 1449 Hz target lies
 * between them). See the load-pacing note below. */
#define HW_SEQ_DELAY_MS 2u
static const char *_hw_seq_file = 0;
static uint16_t    _hw_seq_line = 0;
static int hw_sct_seq_real(const uint8_t *seq, uint32_t sz);
#define hw_sct_seq(s,z)  (_hw_seq_file=MON_FILE, _hw_seq_line=(uint16_t)MON_LINE, hw_sct_seq_real((s),(z)))
/* Walk a stock capture table (g_dmr_canon / g_dmr_tx_entry). The same walk as hw_sct_seq; the name at the call sites
 * says "this table is a byte-for-byte stock capture", whose repeats are stock's own deliberate config re-sends. */
#define hw_sct_seq_stock(s,z) hw_sct_seq((s),(z))
/* This walker is hw_run_seq() + a policy + two hooks. The hooks stay in engine.inc.c because hw_workmode_post and the
 * origin stamp are engine knowledge, and the interpreter lives in sct.inc.c, which is included before this unit. The
 * mode is the live g_mode for this walker (unlike POL_BURST / POL_CYCLE, which declare a fixed one), so the policy is
 * built per call rather than being a file-scope constant. */
typedef struct { const char *ofile; uint16_t oline; } hw_seq_ctx;

static int hw_seq_pre(uint8_t t, const uint8_t *p, uint8_t n, void *vc){
    hw_seq_ctx *cx = (hw_seq_ctx *)vc; (void)t; (void)p; (void)n;
    /* The policy carries file=0 so the interpreter leaves this to the hook: the origin is dynamic (whoever supplied the
     * table), which a file-scope policy constant cannot express. */
    _sct_caller_file = cx->ofile; _sct_caller_line = cx->oline;
    return 0;                                  /* not handled: the interpreter emits it */
}
static void hw_seq_post(uint8_t t, const uint8_t *p, uint8_t n, int wr, void *vc){
    (void)vc;
    uint8_t field = (n>=1) ? p[0] : 0, val = (n>=2) ? p[1] : 0;
    if(field==0x18 && ((t&0x0F)==0x05 || t==0x00)) hw_workmode_post(val, wr);  /* WORK_MODE seam */
}

static int hw_sct_seq_real(const uint8_t *seq, uint32_t sz){
    uint32_t naks0=g_sct_naks;
    hw_seq_ctx cx = { _hw_seq_file, _hw_seq_line };                    /* latch: nested sends clobber the globals */
    /* Reconcile the shadow with the SCT lifetime here, before the walk overwrites it: deferred to the next
     * hw_converge_locked(), it would invalidate and re-send every field this walk had just written. See hw_gen_check().
     * No-op when no reset has happened. */
    hw_gen_check();
    hw_seq_pol pol = {
        .mode = g_mode, .pol = SCTW_FULL, .flags = SEQ_SYNC, .delay_ms = HW_SEQ_DELAY_MS,
        .tag = "dmrseq", .file = 0, .line = 0, .pre = hw_seq_pre, .post = hw_seq_post
    };
    int nrec = hw_run_seq(seq, sz, &pol, &cx);
    g_hw_seq_naks = g_sct_naks - naks0;
    return nrec;
}

/* Load pacing: `delay_ms = 2` in the policy above is this delay. It is not redundant with the ACK wait, and must not be
 * removed without measuring carrier-on: the SCT ACKs a command instantly but loads it in the background (the reason
 * the analog walker's per-command load waits exist), and sct_wait_drain_f returns the microsecond RDY goes low, so it
 * measures the ACK, not the load; rushing the load misconfigures the SCT. Without it, carrier-on rises from 17 % to 26
 * % (bisected, gain-independent). With the DMR/dPMR settle defaulted off (measured harmful), this delay is the only
 * inter-command pacing on the DMR path. It is unconditional and not gated on g_mode: hw_sct_seq also drives the
 * VOCODER_SEL / VOCODER_INI / CODEC_SELECT singles, which need it too. The value (2) is unmeasured; it has not been
 * re-derived. */

/* Field-driven DMR channel entry: sct_boot (personality 0), then drive the byte-for-byte stock canon through the
 * reply-aware sequence driver. Sets g_mode=DMR and syncs the scalar shadows. Returns sct_boot status (0x01/0x0a =
 * loaded); the NAK count is in g_hw_seq_naks.
 * The NAND-0x100 per-unit cal is field 0x7a, not a field 0x12: stock's "op 2, 0x12" call is its shadow-state API with
 * 0x12 a shadow index, whose applier queues field 0x7a, record length 9 = field + exactly those 8 bytes (field 0x12's
 * record length is 2; sending the cal as field 0x12 is a malformed frame, and TX collapses to a bare carrier). The cal
 * reaches the SCT through the per-unit substitution of the 0x7a records the canon already sends (dmr_offset7a_fill,
 * rf.inc.c). */
static int hw_dmr_entry(void){
    int r;
    k_mutex_lock(&g_bus);
    mon_set_mode(MODE_DMR);
    r = sct_boot(hw_sct_personality(MODE_DMR));         /* personality 0 */
    if(r==0x01 || r==0x0a){
        hw_load_mode_fields(MODE_DMR);                  /* seed the scalar shadows to DMR defaults */
        hw_sct_seq_stock(g_dmr_canon, sizeof(g_dmr_canon));   /* reply-aware field-driven channel entry */
        /* Override the canon's hardcoded 0x39 with the per-unit computed one: all 10 fixed modulator bytes from this
         * radio's cal + forced VAR4 (01 f4) + the per-frequency VAR6 tail (dmr_modcal_tail, 60/19/51 segment-width
         * divisors). Sent at channel entry only, not the warm TX entry: re-driving the modulator block there breaks the
         * PM=0x02 relay. The canon's 0x39 is sent first (above), then overridden here; the SCT uses the last. */
        dmr_send_modcal(g_cur_khz);
        /* Per-unit MOD_GAIN: the canon's 0x2c is hardcoded (0x2026); override it with this radio's raw per-unit cal
         * (dmr_modgain_wire, struct C/D by the 300 MHz split) via the engine, so any radio's cal flows through. This is
         * the channel-entry MOD_GAIN: the warm TX entry (g_dmr_tx_entry) does not re-send 0x2c, so it inherits this
         * value. Stock's single-PTT flow: channel entry first (this), then the TX entry at PTT. */
        hw_set16(F_MODGAIN, dmr_modgain_wire(g_cur_khz));
        hw_converge_locked();
        sct_warm_set();   /* the SCT is now warm (DMR mode + modulator set up); the TX path uses g_dmr_tx_entry */
        g_dmr_primed = 1; /* the SCT is on this DMR channel: a key-down may skip straight to the TX transition. Set
                           * only here; cleared by mon_set_mode / rf_tune / sct_boot. */
    }
    k_mutex_unlock(&g_bus);
    return r;
}

/* The shared channel-entry function, radio_mode_entry(mode): one parameterised init, called by whatever needs it (mode
 * switches, the boot arm). This is the stock model, and why no init belongs in a PTT-triggered path: stock warms the
 * SCT + modulator at channel entry and the PTT then performs only the TX transition. The entry arms RX and leaves the
 * modulator configured for TX, like a real radio sitting on a channel (a PTT path with no entry radiates a bare
 * unmodulated carrier).
 * Warning (USB / speaker interlock): PA11/PA12 (USB D-/D+) are the same physical contacts as SPK/MIC, so while USB is
 * enumerated the amp cannot drive the speaker. Every listening test must be done with USB unplugged. */
static void dmr_mode_enter(void);   /* mode_dmr.inc.c: DMR_DRIVER.enter with the one receive context */
static int radio_mode_entry(uint8_t mode){
    switch(mode){
        /* DMR is the driver's own full arm (dmr_drv_arm front=1: AT1846S + SCT + crypto context), the one the boot arm
         * and `dmr2` use; not hw_dmr_entry(), which is SCT-only (no AT1846S DMR map). */
        case MODE_DMR:    dmr_mode_enter(); return g_sct_boot_status;
        case MODE_ANALOG: analog_rx_entry(); return g_sct_boot_status;   /* rails + AT1846S full init + SCT analog blob + audio output stage */
        default:          return -1;
    }
}

/* ===================== 7c. FIELD-DRIVEN DMR TX SUSTAIN ===================== */
/* A started DMR call must be maintained, or the SCT's DMR call-control guard timer tears it down ~5.8 s in (an RF power
 * cut, not just modulation loss). Stock keeps it alive by re-emitting its full modulator + call-slot heartbeat cycle
 * every superframe, crucially DMR_CC=0x77=01 + DMR_CALL_SLOT=0x6f=80 (TX direction), the "still transmitting on this
 * slot" keepalive. These helpers run that sustain on the engine: one heartbeat per tick under g_bus, the modelled
 * scalar shadows kept coherent, and a per-key tick count. The cycle send itself stays fire-and-forget: inline reply
 * draining lengthens the hot loop and desyncs the 4FSK (see dmr_tx_cycle). */
static uint8_t  g_hw_sustaining    = 0;   /* 1 while the engine is maintaining a DMR TX call */
static uint32_t g_hw_sustain_ticks = 0;   /* heartbeat cycles emitted this key-down */
/* Note: unwired engine scaffolding: these have no live caller. Re-wire, do not delete. */
__attribute__((unused))  /* dormant: sustain telemetry helper, not on the live path */ static void hw_dmr_sustain_begin(void){ g_hw_sustain_ticks = 0; dmr_sustain_wire_reset(); }  /* key-up: reset telemetry + arm the ENTRY cycle + 0x39 phase A (voice.inc.c wire state) */
__attribute__((unused))  /* dormant: sustain telemetry helper, not on the live path */ static void hw_dmr_sustain_end(void){   g_hw_sustaining = 0;    dmr_sustain_wire_end();   }  /* teardown: leave sustain-live (0x39 back to always-A) */

/* ========================= 8. INIT ========================= */
/* Seed the shadow to the current mode's defaults and mark everything dirty, so the next converge writes a known-good
 * baseline. Call after the codec + SCT are up (g_hpi_ready). Does not itself converge: the caller converges when it
 * wants the writes to land. */
static uint8_t g_hw_inited = 0;
static void hw_init(void){
    hw_load_mode_fields(g_mode);
    hw_out_refresh();
    hw_mark_all();
    g_hw_inited = 1;
}

/* ========================= 9a. TX TIME-OUT TIMER (TOT) + burst queue + pump =========================
 * Stock's event pump plus the TOT safety backstop. The burst queue holds the opcodes to pump (header preamble -> voice
 * -> terminator); hw_pump_run ACK-paces them on the SCT `20 43` slot tick (dmr_wait_slot_tick), with the TOT guard
 * that warns then forces TX->RX at the limit.
 * The TOT ships off: the only hard limit in the firmware is the PA interlock (R-B2). It is a real radio feature and
 * stays available (`hw tot <s>` = the menu TX Timer), but nothing imposes it by default. It runs on g_pa_hot_ms, the
 * same wrap-safe SysTick PA-on counter the interlock uses (uint32 ms = 49 days), so one clock serves every TX duration
 * guard. Do not time it with DWT_CYCCNT: that wraps every 35.79 s at 120 MHz, so a limit beyond the wrap could not be
 * measured. 0 = disabled. */
#define HW_TX_TOT_MS      0u              /* OFF by default; TX Timer / `hw tot <s>` opts in (0 = off) */
#define HW_TX_TOT_WARN_MS 5000u           /* warn 5 s before the limit, when a limit is set         */
static uint32_t g_hw_tot_ms    = HW_TX_TOT_MS;
static uint32_t g_hw_tot_warn  = HW_TX_TOT_WARN_MS;
static uint32_t g_hw_tot_start = 0;       /* g_pa_hot_ms at key-down (0 = not armed)                */
static uint8_t  g_hw_tot_warned = 0;
static uint32_t g_hw_tot_tripped = 0;     /* telemetry: TOT force-offs */
static uint32_t g_hw_pump_acks = 0, g_hw_pump_noreply = 0;  /* telemetry: `20 43` ticks vs no-reply */

/* Arm the TOT at key-down (called by the TX-entry path). */
static void hw_tot_arm(void){ g_hw_tot_start = g_pa_hot_ms + 1u; g_hw_tot_warned = 0; }  /* +1: 0 means disarmed */
/* Disarm at key-up. */
static void hw_tot_disarm(void){ g_hw_tot_start = 0; g_hw_tot_warned = 0; }
/* TOT guard: returns 1 = OK to continue, 0 = TOT tripped (force-off already done). The force-off uses the single RF
 * owner (hw_apply HW_RX), as stock does (clear the timer + TX teardown + leave TX). */
/* The TOT itself, split out of hw_tot_check so the product overs can ask it without also consuming g_keydown_tripped
 * (their own break handles the cap). hw_apply arms it on every new key, and both sustain loops (dmr_drv_tx_sustain,
 * fm_over_impl) check it. Ships off (R-B2). Returns 1 = the TOT tripped (force-off already done). */
static int hw_tot_check(void);   /* below: the TOT + key-down-cap guard */
static int hw_tot_expired(void){
    if(!g_hw_tot_ms)    return 0;                          /* TOT disabled (the default) */
    if(!g_hw_tot_start) return 0;                          /* not armed (no TX) */
    return !hw_tot_check();
}
static int hw_tot_check(void){
    /* the hard PA-on cap fired (rf.inc.c keydown_check): the PA is already down; make the running TX grammar exit too
     * rather than keep pumping HPI into a dead transmitter */
    if(g_keydown_tripped){ g_keydown_tripped = 0u; puts_("  Warning: KEY-DOWN CAP (PA already forced off)\n"); return 0; }
    if(!g_hw_tot_ms)    return 1;                          /* TOT disabled (the default) */
    if(!g_hw_tot_start) return 1;                          /* not armed (no TX) */
    uint32_t start   = g_hw_tot_start - 1u;
    uint32_t elapsed = (g_pa_hot_ms >= start) ? (g_pa_hot_ms - start) : g_pa_hot_ms;
    if(elapsed >= g_hw_tot_ms){                            /* TOT tripped -> force TX->RX */
        g_hw_tot_tripped++;
        hw_tot_disarm();
        { hw_target ht = { .dir=HW_RX }; hw_apply(&ht); } /* the single-owner teardown (PA un-key) */
        puts_("  Warning: TOT-TRIPPED (forced TX off)\n");
        return 0;
    }
    /* guard the subtraction: a TOT shorter than the warn window would underflow to ~4e9 ms and the warning would never
     * fire */
    if(!g_hw_tot_warned && g_hw_tot_ms > g_hw_tot_warn && elapsed >= g_hw_tot_ms - g_hw_tot_warn){
        g_hw_tot_warned = 1;
        puts_("  Warning: TOT warn (release soon)\n");            /* TODO: hw_beep(HW_BEEP_TOT_WARN) once beeps land */
    }
    return 1;
}

/* the scheduled burst producer (kinds ring, PI builders, prologue rule, per-cycle converge) lives in tx_sched.inc.c, so
 * the host sim drives the shipped code */

/* Pump one burst: send 0x43/<op>/09/<9B LC> fire-and-forget, wait for the SCT `20 43` slot tick, then pace to a full
 * 60 ms DMR slot (DWT_CYCCNT). The `20 43` returns in ~2 ms (an immediate echo), so pacing on it alone overruns the SCT
 * (all bursts in ~10 ms -> coalesced -> no bursts air): the 60 ms slot hold is the SCT's modulation rate. Returns 1 =
 * got the `20 43`, 0 = no reply. */
/* g_hw_pump_pace: 1 = hold the full 60 ms slot inside this call (for the call-start preamble via hw_pump_run); 0 =
 * return as soon as the ACK is in and let the caller own the slot clock. The voice sustain loop sets 0: stacking this
 * hold on top of chan_d_recv's wait + bus scan gives ~700 ms per frame (~1 AMBE/s) where DMR voice needs one frame per
 * 60 ms slot (~16.7/s), and the receiver then locks and shows the call but decodes no audio. */
static uint8_t g_hw_pump_pace = 1;
/* Slot-tick wait budget (ms) inside hw_pump_one; 0 = skip the wait. At call start the `00-01-20` tick is answered (10
 * of 11 call-start pump bursts), so this wait is not dead time there; the sustain loop, where the tick is not emitted,
 * assigns its own value (g_dmr_voice_tick_ms) and restores this afterwards. Setting it to 0 for call start is a null:
 * interleaved two-radio A/Bs, 8 keys per arm, wait=90 PI 2/8 VLC 5/8, wait=0 PI 2/8 VLC 6/8 (an early 4-v-4 that
 * favoured 0 reversed on the repeat). */
static uint8_t g_hw_tick_ms = 90;
static int hw_pump_one(void){
    uint32_t t0 = DWT_CYCCNT;
    uint8_t f[16];
    int n = hw_burst_build(hw_burst_pop(), f);             /* tx_sched.inc.c — shared with schedhost.c */
    sct_send(0x05, f, n);                                 /* TYPE 0x05, field 0x43 (fire-and-forget, dispatch mode 4) */
    int r = g_hw_tick_ms ? dmr_wait_slot_tick(g_hw_tick_ms) : 0;   /* slot-tick wait; 0 = skip */
    if(r & 2) g_hw_pump_acks++; else g_hw_pump_noreply++;
    if(g_hw_pump_pace)
        while((uint32_t)(DWT_CYCCNT - t0) < (uint32_t)(60u*CYCLES_PER_MS)){ if(io_abort_requested()) break; }  /* pace to a 60ms DMR slot */
    return (r & 2) ? 1 : 0;
}
/* The header preamble is pumped with the PA hot and takes ~300 ms; the bursts are data, and the SCT emits its own
 * voice bursts between them. The interleaved prologue (tx_sched.inc.c) leaves no dead slots there (schedhost asserts
 * it), so no primer runs between the pumped bursts. */

/* pump run: loop the burst queue, ACK-paced, with the TOT guard + io abort. */
static void hw_pump_run(void){
    while(!hw_burst_empty()){
        if(io_abort_requested()) break;                          /* abort on host input */
        if(!hw_tot_check()) break;                        /* TOT tripped -> force-off done, stop */
        hw_pump_one();
    }
}

/* ========================= 9. `hw` COMMAND (bench control of the central engine) ========================= */
static void hw_dump(void){
    puts_("field           kind  addr        val      dirty\n");
    for(int i=0;i<HW_NFIELDS;i++){
        const char *nm = g_hwd[i].name; int pad = 15;
        puts_("  "); puts_(nm); for(int k=0;nm[k];k++) pad--; while(pad-->0) putc_(' ');
        if(g_hwd[i].kind==HW_CODEC){ puts_("codec P"); putdec(g_hwd[i].a); puts_("/R"); putdec(g_hwd[i].b); }
        else if(g_hwd[i].kind==HW_RFIC){ puts_("rfic  r0x"); puthex(g_hwd[i].b,2); }
        else                      { puts_("sct   f0x"); puthex(g_hwd[i].b,2); puts_(" ty0x"); puthex(hw_sct_type(),2); }
        puts_("  0x");
        if(g_hwd[i].type==HW_T_U32) puthex32(g_hws[i].have);
        else if(g_hwd[i].type==HW_T_U16) puthex(g_hws[i].have,4);
        else puthex(g_hws[i].have,2);
        puts_(g_hws[i].staged?"  S":(g_hws[i].force?"  *":"   ")); putc_('\n');   /* S = staged intent pending, * = forced re-send */
    }
}
/* ========================= RF DIRECTION OWNER ========================= */
/* The converge entry point: a caller declares intent (hw_target); hw_apply takes the RF chain from its current state
 * (g_rf_dir) to the target, idempotently, under g_bus. It owns the RX<->TX transition via the bench-verified sequences
 * rf_tx_carrier / rf_tx_off (values and order untouched); direct callers of those primitives keep the shadow correct
 * because the primitives update g_rf_dir themselves. HW_IDLE/RX/TX and hw_target live in rf.inc.c, so the earlier
 * units can converge through hw_apply. */
static uint16_t g_tx_flag_leaks = 0;   /* g_tx_active strands cleared by the un-key contract guard below (see
                                        * PLOG_TXLEAK): should read 0. Surfaced by `status`. */
/* Where a key-up's hw_apply time goes (one radio measured 611 ms against another's 5 ms, its overs arriving ~16
 * deliveries short). Parts: [0] bus-mutex wait, [1] rf_tx_carrier (of which g_key_relock_ms is the relock wait), [2]
 * hw_converge_locked (the dirty codec/baseband flush, ACK-gated through the SCT relay). Last and worst per part;
 * `dmr2 stat` prints them. */
static uint32_t g_ha_last[3], g_ha_max[3], g_ha_n = 0;
static void hw_apply(const hw_target *t){
    uint32_t _h0 = DWT_CYCCNT;
    k_mutex_lock(&g_bus);
    uint32_t _h1 = DWT_CYCCNT;
    uint32_t khz = t->khz ? t->khz : g_cur_khz;
    uint8_t  txk = (uint8_t)(t->dir == HW_TX);
    if(t->dir == HW_TX){
        uint32_t apc = t->apc;                            /* 0 = no drive: never a silent substitution */
        int keyed = 1;
        const int newkey = !g_tx_active;                  /* a new key arms the TOT; a keyed re-key keeps its start */
        if(g_rf_dir != RFDIR_TX || khz != g_rf_dir_khz)   /* (re)key only on a real change — idempotent */
            keyed = rf_tx_carrier(khz, apc, t->narrow);   /* bench-verified key-up (updates g_rf_dir); 0 = refused */
        if(newkey && g_tx_active) hw_tot_arm();
        /* a refused key (band / battery) is already captured as E-0306/E-0307 by rf_tx_carrier; checking its key
         * outcome here would file it again, wrongly, as E-0304 "write did not read back" (tx_on clear by design) */
        if(keyed && g_hw_ack_check){                      /* the AT1846S has no per-write ack, and readback is
                                                           * unreliable (read-only bits, write-only 0x29), so verify the
                                                           * key outcomes instead: tx_on (0x30[6])
                                                           * + PLL lock (0x0D[15]) */
            int locked = rf_pll_locked();
            if(!(at1846_read(0x30) & 0x40u) || !locked){
                g_hw_ack_naks++; g_hw_ack_lastfield = 0x30; g_hw_ack_lastname = "RFIC tx_on/PLL";
                g_hw_ack_lastec = locked ? 0xE0u : 0xE1u; /* E0 = tx_on lost, E1 = PLL unlock */
                /* Captured, not only counted (R-C2): the PLL watchdog returns silently when 0x30[6:5] == 0, so tx_on
                 * lost is recorded nowhere else. This samples right after this key-up wrote tx_on (not in a TDMA gap):
                 * unlocked = no carrier (E-0305), tx_on clear = the key write did not take (E-0304). */
                if(locked) fault_note(E_RF_WRITE,     0x30, (uint8_t)at1846_read(0x30), 0xE0u);   /* tx_on did not take */
                /* an unlocked key whose drive rf_tx_carrier owed (DAC0 held at 0, E-0303 ctx 4 already filed) is not
                 * "keyed with no carrier": filing E-0305 too would count one key-up twice. Checked by
                 * check_pa_interlock.py (rule 7). */
                else if(!g_hop_drive_owed) fault_note(E_TX_NOCARRIER, 0x30, (uint8_t)at1846_read(0x30), 0xE1u);   /* keyed unlocked */
            }
        }
    } else {                                              /* HW_RX / HW_IDLE (both un-keyed) */
        /* This branch is "un-keyed": its contract is g_tx_active==0 on exit. The clear lives in rf_tx_off, reached here
         * only when g_rf_dir==RFDIR_TX; if g_rf_dir drifted off TX while still keyed, g_tx_active would be stranded at
         * 1 (the status bar shows TX forever and the front-panel gate, !g_tx_active in main.c, jams). rf_tx_off
         * self-guards on g_tx_active, so reaching it on either witness is safe. The leak is counted and logged
         * (PLOG_TXLEAK) so the drift source is traceable; it must read 0. */
        if(g_rf_dir == RFDIR_TX || g_tx_active){
            if(g_rf_dir != RFDIR_TX){
                if(g_tx_flag_leaks < 0xFFFFu) g_tx_flag_leaks++;
                plog_add(PLOG_TXLEAK, (uint8_t)g_rf_dir, (uint8_t)t->dir, 0, (uint8_t)g_mode);
            }
            rf_tx_off();                                  /* bench-verified un-key (updates g_rf_dir) */
            hw_tot_disarm();                              /* the opt-in TOT ends with the over */
        }
        else if(t->khz && khz != g_cur_khz)
            rf_tune(khz);                                 /* hw_apply owns the RX freq change too */
        g_rf_dir = t->dir;                                /* record IDLE vs RX */
    }
    uint32_t _h2 = DWT_CYCCNT;
    hw_converge_locked();   /* flush any dirty codec/baseband fields under the same g_bus lock: hw_apply is the single
                             * converge entry for RF + codec + baseband (one owner, one mutex, ACK-checked).
                             * Idempotent: a no-op when nothing is dirty. */
    k_mutex_unlock(&g_bus);
    if(txk){                /* key-up split (TX only) */
        uint32_t p[3] = { (_h1 - _h0) / CYCLES_PER_MS, (_h2 - _h1) / CYCLES_PER_MS,
                          (uint32_t)(DWT_CYCCNT - _h2) / CYCLES_PER_MS };
        for(int i = 0; i < 3; i++){ g_ha_last[i] = p[i]; if(p[i] > g_ha_max[i]) g_ha_max[i] = p[i]; }
        g_ha_n++;
    }
}

/* ========================= 9c. DMR TX: call-start parameters and probes =========================
 * DMR TX runs on the mode_dmr arm tables and the burst scheduler (tx_sched.inc.c); the PM=0x02 MCU relay is the path
 * that carries this firmware's AES'd AMBE. Facts the TX path depends on:
 *   - The SCT does the AMBE FEC itself, both directions: the MCU must not FEC-code the voice payload (stock's only
 *     Golay user protects the MI/nonce on the crypto stream, not the AMBE). With no MCU coding the receiver gets the
 *     info bits, which is what the SCT hands up and what the MI nibble rides in.
 *   - Stock's encrypted TX writes one CHAN_D per delivered frame (59 writes in 3699 ms = one every 63.78 ms), and the
 *     short CHAN_D that sets the request bit is the SCT's reply to a write, not an autonomous ask. Per-delivery sending
 *     at a faster feed (~40 ms) kills sync at 1.2 s; at stock's cadence it does not.
 *   - Stock's relay RE: delivery = buffer only, send on request / prime; a reply of length 0x24 or 0x1b is a delivery,
 *     anything else a request; the CHAN_D control {0xff, n|0x80} sets frames per burst (length = n*9: DMR 27, dPMR 36).
 *   - Do not hand the SCT a 0x43 burst in a slot the receiver expects to carry voice: interleaving the call-open into
 *     the voice stream made the receiver lose superframe sync (NEW_EVENT 8 every 420 ms, no CHAN_D) on 4 of 4 calls.
 *   - LC-burst survival depends on where in the call a burst is sent (10 good calls: voice records 1410/1410, LC bursts
 *     56/150): prologue bursts (before voice starts) ~67 %, voice headers pumped during voice ~8 %, on the same RF
 *     path. So call-open redundancy belongs in the prologue; repeating a header inside the voice stream, or late, does
 *     not help, and more pumped headers is worse.
 *   - The receiver's demod takes ~720 ms to converge (per-window match 28 % -> 50 % -> 83 %).
 */
/* Call-start LC-header burst count (`hw hdrn <n>`). Stock's plaintext capture is 3 (`01 01 01 11` = 3 LC headers + 1
 * voice-superframe announce, ~one per 60 ms slot) and its encrypted keydown airs 2 filler LCs before the PI header; 4
 * is the known-good default (7-19 % muted). Changing several call-start defaults at once once gave zero good calls,
 * with nothing attributable, so `hw hdrn 2`
 * is the stock-capture value to re-test on its own. */
static uint8_t g_hw_hdr_n = 4;
/* PI (privacy indicator) call setup: advertise the call as encrypted. Stock queues burst codes 0x24 + 0x25 (instead of
 * one extra 0x0e preamble) when privacy is enabled, both sent as field 0x43 ([op][len][payload]), the same path
 * hw_pump_one uses. Exact wire bytes:
 *   0x24: op=0x00 len=10  [ (alg&7)|0x20, 0x10, keyID, IV[4], addr[3] ]
 *   0x25: op=0x1f len=2   [ keyID>>5, (keyID&0x1f)<<3 | (alg&7) ]
 * alg: 4 = AES-128, 5 = AES-256. The PI header follows the over's encryption (engine_ctx.enc, COND_ENC). A valid PI
 * header is what lets the receiver arm at all (LOCK 6/7 with it vs 1/7 with a malformed one, alg&7=1 and the nonce one
 * byte low). */
static uint8_t  g_dmr_pi_alg   = 5;   /* 4 = AES-128, 5 = AES-256 */
static uint8_t  g_dmr_pi_keyid = 1;   /* not aired: the PI key ID carries the voice key's time slot mod 256
                                       * (tx_sched.inc.c). Kept only because radio_cfg persists it (layout
                                       * compatibility); `hw pi` does not set it. */
/* Note: the PI header is a single point of failure: if its bursts are lost the receiver never learns the call is
 * encrypted, for the whole call (measured: the LC arrived 4/4, the PI parsed 1/4, the failures seeing FLCO 1 but never
 * FLCO 0). Repeating the PI pair inside the voice window costs ~65 % of voice delivery for no gain (the two-burst send
 * is not free inside the 60 ms relay window), so robustness must come from somewhere that does not share it.
 * Open: a separate nonce PI burst (`00/12`, f[2]=0x09 with 9 payload bytes) was sent on every key-down and received
 * zero times in nine arms, independent of timing, while stock's 0x24 burst (f[2]=10, 10 bytes) parses; what the SCT
 * requires of a field-0x43 fp=0x00 burst is not yet reverse-engineered. */
/* The stuck-at probe, `hw txpat [0|1|2|3|4]`, default 0: a diagnostic, not a mode. It replaces the relayed payload
 * with a known pattern and the air is captured. With 1 = all 0x00 and 2 = all 0xFF, a bit that reads 0 in the zeros
 * arm and 1 in the ones arm passes through; a bit that reads the same in both is overwritten by the SCT, and the two
 * arms together give the exact mask. It needs no crypto, no alignment sweep and no keystream, so "no change" is a
 * result, not an ambiguity. (The stock configuration matches: CHAN_D TYPE 0x00 after the &0x7f mask; VOCODER_IO_SET
 * 0x3e = 0x60 written once at 33 ms = MOD_IN from the MCU + ENC_OUT to modem and MCU; encrypted = 27 B = 3x9.)
 * Note: it transmits a constant: the air carries no voice in these arms. 0 is the default
 * and the way back. */
static uint8_t  g_dmr_txpat = 0;
/* Mode 3 = a fixed high-entropy pattern (SHA-256("aesfh-txpat3-2026-08-07")[0..26]). It separates entropy from
 * constancy (if the SCT rejected high-entropy frames, this would land at the encrypted arm's on-air rate, not the
 * constant arms' ~78 %), and gives a third point on the transfer function (a byte that passes 0x00, 0xFF and 0x66
 * unchanged is passing values, not saturating). The 27 bytes all differ per sub-frame (not a 9-byte repeat), so the
 * three sub-frames are individually identifiable on air, which also reports whether sub-frame order survives. */
static const uint8_t g_txpat3[27] = {
    0x66,0xb6,0x57,0xc2,0x67,0x09,0x8e,0xd9,0x93,   /* sub-frame 0 */
    0xc2,0x20,0x14,0xf2,0xf9,0x13,0x77,0x1e,0x0b,   /* sub-frame 1 */
    0x88,0x4a,0xd6,0x78,0xc7,0x9f,0xd9,0xff,0x07 }; /* sub-frame 2 */

/* Mode 4 = a sequenced known pattern, the transport probe. Mode 3 gives the per-byte BER, but every record is
 * identical, so it cannot see a dropped, duplicated or re-ordered sub-frame. Mode 4 stamps byte 3 of each 9-byte
 * sub-frame with a running seq (mod 256); byte 3 passes the SCT 24/24 (the g_txpat3 through-relay capture; see
 * voice_session.h's AESFH_MI_BYTE note), so the receiver recovers the seq on the wire and detects a drop (gap), dup
 * (repeat), reorder (decrease) or insert (a foreign sub-frame). The seq also selects the pattern slot (seq%3), so the
 * receiver checks corruption on the other 8 bytes from the received byte alone: one source of truth, no second copy of
 * the pattern. g_txpat_seq is shared by the primer and the dmr2 loop so the stream is continuous;
 * it is reset at key-up. */
static uint32_t g_txpat_seq = 0;

static void txpat_fill(uint8_t *out, int n){
    if(g_dmr_txpat==1u || g_dmr_txpat==2u){
        uint8_t p=(g_dmr_txpat==1u)?0x00u:0xFFu;
        for(int i=0;i<n;i++){ out[i]=p; }
        return;
    }
    if(g_dmr_txpat==3u){
        for(int i=0;i<n;i++){ out[i]=g_txpat3[i%27]; }
        return;
    }
    if(g_dmr_txpat==4u){
        /* The seq rides byte 8's low nibble (the MI channel), the only position measured to survive the receiver's AMBE
         * re-encode on delivery (byte 3 survives to air but not through delivery). A 4-bit seq (mod 16): a drop / dup
         * / reorder of < 16 sub-frames is detectable; the pattern slot = seq%3, so the receiver derives it from the
         * surviving nibble. Bytes 0,1,2 (which also survive) carry the slot pattern and validate the frame. */
        for(int sf=0; sf*9 < n; sf++){
            uint8_t s = (uint8_t)(g_txpat_seq++ & 0x0fu);
            int slot = (int)(s % 3u) * 9;
            for(int j=0;j<9 && sf*9+j<n;j++){ out[sf*9+j] = g_txpat3[slot+j]; }
            if(sf*9+8 < n) out[sf*9+8] = (uint8_t)((g_txpat3[slot+8] & 0xf0u) | s);  /* byte 8-lo = seq */
        }
    }
}
#define TXCAP_N 40                    /* CHAN_D frames fingerprinted per keying (printed after TX) */
typedef struct { uint8_t len, x, s, b0, b1; } txcap_t;


/* Last-TX summary, stashed so a delayed key (run with USB unplugged, the only way to get a live mic) can be read back
 * with `hw txlast` after re-plugging the console. */
static uint32_t g_txlast_slots=0, g_txlast_relayed=0, g_txlast_ms=0, g_txlast_reqs=0;
/* Whether the SCT self-sourced plaintext is answered by the on-air capture against `relayed=` (rawsym.py --cover,
 * vbert txcap=1): `relayed` counts records put on the wire, and the on-air total must match it. */

/* The full PA-hot window for this key-down, latched from g_pahot_ms after the un-key. g_txlast_ms above is the hold
 * loop only (see the g_pahot_ms header). */
static uint32_t g_txlast_keyed_ms=0;
/* The frequency, latched too: g_cur_khz defaults to 145500 (rf.inc.c) and every reset, a watchdog reset mid-session
 * included, silently returns the radio to 145.500 MHz. Without the band in the TX banner, a key-down on the wrong
 * frequency looks identical on the console to a correct one (same "keyed 8072 ms", same slots, same relayed), and a
 * receiver that hears nothing reads as a decode failure. */
static uint32_t g_txlast_khz=0;

static uint8_t  g_txlast_end=0, g_txlast_act=0, g_txlast_valid=0;
/* A sequence number for the latched TX telemetry: a path that does not write g_txlast_* leaves the previous call's
 * numbers standing, and `hw txlast` would report them as this run's. Read seq before and after: an unchanged seq means
 * the path never ran and the numbers belong to an earlier call. Never quote a latched telemetry value that has no
 * seq. */
static uint32_t g_txlast_seq=0;
/* Facts from the TX bring-up that the call-start pump and the relay rest on (the knobs that measured them are gone):
 *   - PTT release must stop the carrier: a sustain loop that polls the front-panel PTT (PA10, active-low + pull-up)
 *     breaks on release, requiring two consecutive released reads so a contact bounce cannot chop a transmission.
 *   - Re-asserting the codec mic path (P1/R0x34=0x80 IN1L->L-MICPGA, P1/R0x3b=0x20 gain) keeps a live input on the
 *     vocoder; without it the SCT starves after ~8 frames and stops producing voice (relayed 9 vs 40..94).
 *   - Stock sends one unsolicited CHAN_D at TX entry (it sets the request bit by hand at the end of its call-setup
 *     phase, then dispatches) to start the SCT's request cycle; without it the SCT drains its pipeline and stops.
 *   - Stock emits 0x6f CALL_SLOT and 0x18 WORK_MODE last, at t=38 ms immediately before the 0x43 pump, after the crypto
 *     bracket and the 0x02 / CHAN_D{ff,06} / 0x3e enabler:
 *         … ff 83 | blob | ff 00 | 19 | 19 | 02=18 | ff 06 | 3e=60 | 6f=c1 | 18=02 | 43 …
 *     and writes 0x3e = 0x00 at t=22.0 ms (before the bracket) and 0x19 CARRIER_READY = 0x00 twice between the bracket
 *     and the 0x02 enabler (a doubling the dirty-field engine would suppress, so it is sent directly).
 *   - Stock's encrypted 5 s TX sends exactly five 0x43 frames, all inside the first 220 ms:
 *         40.1 `01 09`  90.2 `01 09`  152.3 `00 0a 05`  212.5 `1f 02`  220.2 `11 09`
 *     then nothing but CHAN_D 0x01 every 60 ms. By the frame-property table (spec 1.2.47 Table 1-83: bit4 =
 *     data/voice burst, bits3-0 = data type), `01 09` = data burst / Voice LC header and `11 09` = voice burst, both a
 *     9 B full LC PDU; the MCU passes data-burst contents through 0x43 and the CT3258 adds FEC and builds the TDMA
 *     burst (the spec: DIGC_DATA_FRAME "is used to start or stop a voice or data call"). Pumping `11 09` every slot for
 *     the whole call holds relayed at 9 and the air at 0 syncs; stopping after the entry sequence gives 101 relayed at
 *     12.4 AMBE/s and a decodable call. No call-start 0x43 at all breaks the call start (the SCT never goes
 *     call-active, never issues CHAN_D requests: SCT-requests=7 relayed=8 on 4 of 4 calls); pumping the first 5 voice
 *     slots measured 7-19 % muted (g_dmr_pumpslots, tx_sched.inc.c).
 */
/* 1 = at key-up, send stock's captured front-end RX re-arm (g_dmr_tx_rearm: 0x3d/0x3c/0x6b + modulator + PM=82/WM=01).
 * Stock does this at every key-up so its front end persists and the next keydown is a delta with no reload. Default
 * off: with the reload on, the key-up re-arm buys nothing (the reload wipes
 * it), so return to the known-good 7/7 config (txrearm=0 txdelta=0). `hw txrearm 1` to A/B. */
static uint8_t g_dmr_txrearm = 0;
/* DMR TX teardown: send the terminator, WM=idle, un-key the PA, disarm the TOT, as stock's TX teardown does (clear the
 * timer + TX teardown + leave TX mode). hw_leave_dmr_tx must also clear g_mode_armed
 * (forward-declared in sct.inc.c). */
static uint32_t g_leave_idle_noterm = 0;   /* un-keyed leaves that (correctly) aired no terminator */
/* 1 = this key's terminator already aired (dmr_drv_tx_unkey's Terminator-with-LC + hangover), so the leave must not
 * pump a second one while still keyed: stock's un-key airs one. The abort (dmr_drv_leave) and `dmr2 ber` stop still get
 * the leave's. Consumed (cleared) by every leave. */
static uint8_t  g_unkey_term_aired = 0;
static uint32_t g_leave_term_skipped = 0;  /* leaves whose key's terminator had already aired */
static void hw_leave_dmr_tx(uint32_t khz, uint8_t cc){
    /* Belt and braces: every DMR TX teardown funnels through here, so no early-exit path can leave the frame gap
     * applied to entry or to idle. */
    g_sct_in_relay = 0;
    /* The terminator only when keyed. This teardown is also the idle path (`dmr2 stop` -> DMR_DRIVER.leave -> here, on
     * both radios after every bench run), and a 0x43/0x02 terminator pumped into an SCT in receive is answered with
     * `T05 17 01`, which stock's parser reads as the SCT asking for a full reset + reload (an E-0202 B4 and a full SCT
     * reload per radio per run). Stock's TX teardown runs from a key; with no carrier up there is nothing to
     * terminate. */
    if(g_unkey_term_aired) g_leave_term_skipped++;
    else if(g_tx_active || g_rf_dir == RFDIR_TX){
        k_mutex_lock(&g_bus);
        hw_burst_clear(); hw_burst_push(HW_OP_TERM); hw_pump_one();   /* 0x43/0x02 terminator: must air while keyed */
        k_mutex_unlock(&g_bus);
    } else g_leave_idle_noterm++;
    g_unkey_term_aired = 0u;
    /* Un-key here, before the cleanup: the WM=0 converge and the L-MICPGA relay write below, run with the PA still
     * keyed, air each SCT transaction and its drain as unmodulated carrier (~0.5 s of trailing carrier beyond the
     * reported keyed time). Only the terminator burst has to be transmitted; the WM/codec cleanup is SCT-internal state
     * and needs no RF. So: terminator (keyed) -> un-key -> clean up off-air. */
    /* Disarm the slot gate here, after the terminator (which airs under the gate, as in stock, whose ISR is live for
     * the whole digital key) and immediately before the un-key, leaving the PA fully keyed so hw_apply below owns the
     * transition. Idempotent: it masks EXTI+NVIC unconditionally, then returns early if it was never armed. */
    { uint32_t ge = g_slotgate_edges; slotgate_disarm();
      if(ge){ puts_("  slot gate: "); putdec(ge); puts_(" RF_TIMING edges gated\n"); } }
    { hw_target ht = { .dir=HW_RX }; hw_apply(&ht); }            /* un-key the PA (single owner) */
    k_mutex_lock(&g_bus);
    hw_set(F_WORKMODE, 0x00); hw_converge_locked();              /* WM = idle (now off-air) */
    /* WORK_MODE = 0 takes the SCT out of receive, so say so: clear g_mode_armed. Every real over already clears it at
     * the key (tx_key / data_key), but this teardown also runs on a radio that is not transmitting (the bench's
     * `dmr2 stop` on both radios), and a flag left at armed=1 there makes `dmr2 rx` skip its entry and keep-armed see
     * nothing to do: no NEW_EVENT at all through a whole 6 s key at the link level. With the flag honest,
     * boot_arm_service's keep-armed path re-arms the radio on the disarm edge, the way stock always returns to
     * receive. */
    g_mode_armed = 0;
    /* Put the vocoder back in HUNT (0x10) before the listen re-arms with PROCESS_MODE=0x82. Stock's un-key is WM=0 ->
     * VOCODER_SEL=0x10 -> its reply -> 0x82 -> WM=1. With the vocoder left in TX-encode (0x0c), the SCT rejects a
     * 0x82 sent back to back with WM=01 with errcode 0x06 (an E-0201 once per press). Off-air here (the PA is already
     * un-keyed).
     * The settle is the reply wait, once: stock's VOCODER_SEL write polls for the field's own reply (up to 50000 x
     * [reader + 1 us]) and goes on when it comes, with no sleep after it; the 91 ms in stock's capture is that wait.
     * The converge here also waits for the reply (hw_field_apply -> sct_wait_drain "hwck", <= SCT_ACK_MS 200), so a
     * sleep after it would be 91 ms of nothing every un-key (R-M2: measure once); the 0x82 still lands >= one full
     * reply wait after the 0x10, which is >= stock's. Checked by check_burst_route.py (rule 5b). */
    hw_set(F_VOCODER, 0x10); hw_converge_locked();              /* VOCODER_SEL = 0x10 (back to HUNT); waits for its reply = the settle */
    /* Mute the mic on teardown. The DMR TX sequences (g_dmr_canon / g_dmr_tx_entry) arm the vocoder by enabling
     * L-MICPGA (P1/R0x3b=0x20) via the 0x40 relay; left on, the mic stays hot after every DMR TX, and on USB unplug
     * (usb_audio_route() powers the speaker amp, PA7 + PE3/4) the live mic feeds mic -> codec -> speaker as an analog
     * loop that bypasses the DAC volume. Mirrors the RX-DSP block (voice.inc.c P1/R0x3b=0x00). The shadow needs no
     * poke: every t40 record reaches the trunk, whose t40 branch feeds hw_codec_observe, so F_MICL's `have` reads 0x20
     * here and this write corrects it (observers write `have`, nothing else).
     * Note: it stays an unconditional relay write rather than hw_set() + converge, which would route it through
     * codec_wr_p's different retry/drain policy on a teardown path not re-benched. */
    codec_relay_wr(0x01, 0x3B, 0x00);                           /* L-MICPGA OFF — kill the hot mic */
    /* And put the speaker's source back. Muting L-MICPGA kills the mic's ADC path, but P1/R0x0C = 0x04 is the
     * IN1L->HPL analog bypass, which does not go through MICPGA at all: TX leaves the route on the mic and, unless it
     * is put back, the sidetone returns after the first key. */
    (void)codec_hp_route_dac();                                 /* HPL/HPR <- DAC again, not the mic */
    /* Stock's key-up front-end RX re-arm (off-air, after the un-key): g_dmr_tx_rearm (0x3d DEMOD / 0x3c ANALOG_CONFIG /
     * 0x6b MISC_GAIN + modulator + PM=82/WM=01), what the D878 sends at every un-key, keeping the front end in the
     * known RX state so a later keydown could be a delta without the reload. Held under g_bus
     * (required by the walker). */
    if(g_dmr_txrearm) hw_sct_seq_stock(g_dmr_tx_rearm, sizeof(g_dmr_tx_rearm));
    /* Key-up front-end re-arm, the measured target for the modulator latch. VOID is a deviation collapse (213-215 Hz vs
     * 1019-1034 Hz, bimodal, a 763 Hz gap): the modulator comes up armed or not. Stock re-arms its front end
     * (0x3d/0x3c/0x6b + 0x39/0x2c/0x26) for RX at every key-up as plain field writes. Runs last and off-air (the PA was
     * un-keyed above), so it costs no carrier time. */
    if(g_dmr_rearmup){
        int n = dmr_keyup_rearm(khz, cc);
        puts_("  key-up re-arm: "); putdec(n); puts_(" stock records\n");
    }
    k_mutex_unlock(&g_bus);
    hw_tot_disarm();
}
/* Note: unwired, keep. It carries a bench-measured invariant (cutting the per-slot drain made the pump explode 1 ->
 * 177 ms and CHAN_D delivery stop dead). Re-wire onto the live RX tick if a per-slot drain is needed. */
static uint16_t hw_rx_drain(void);  /* fwd-decl: the cheap no-wait per-slot drain (see below) */
/* ═══════════ The PM=0x02 MCU-relay TX and its terminology ═══════════
 * The D878's AES TX is SCT-commanded: the SCT sends AMBE to the MCU (CHAN_D field 0x01), the MCU AES-encrypts it and
 * feeds it back (CHAN_D 0x01). That gives AES voice plus full TX control (LC headers, in-band nonce/MAC, hop state),
 * impossible on PM=0x82 self-source, where the SCT generates voice internally and the MCU never sees the AMBE.
 * Codec page-0 ownership: the D878 MCU writes only codec page 1; page 0 is SCT-internal (the SCT owns ADC AGC, I2S,
 * NDAC/MDAC, clocking; arming WM + VOCODER=0x0c turns on the codec I2S), so the relay sets no page-0 codec field
 * (F_ADCAGC/F_ADCAGCMX/F_CLK0B-E/F_P0R3C/F_P0R3F/F_DACMUTE). PM=0x82 needs VOCODER=0x10; PM=0x02 + VOCODER=0x0c is the
 * relay pair.
 * Three independent axes; do not conflate them:
 *   - Where the crypto runs: the MCU, always. Stock's encrypted voice is MCU-side AES on the CHAN_D-tapped AMBE (set
 *     the key -> encrypt a block -> XOR the keystream; the SCT never holds a key or sees plaintext). The PM=0x02
 *     MCU relay is that path.
 *   - "MCU relay" (PM=0x02): SCT vocoder -> AMBE -> MCU taps via CHAN_D 0x01 -> (optional AES) -> MCU re-injects via
 *     CHAN_D 0x01 -> SCT modulates, with the MCU in the per-frame loop. The working, decodable path, plain and AES.
 *   - "Self-source" (PM=0x82): the SCT modulates its own internally generated AMBE, self-clocked, the MCU out of the
 *     per-frame loop. A modulation term, not a crypto term, and incompatible with encryption (the SCT never exposes
 *     plaintext AMBE). Adding the self-source SCT-modulation setup to the relay starves the CHAN_D tap (relayed 10 ->
 *     0).
 * "Self-source" said of crypto usually means "the MCU does the crypto" (= the relay); said of this code it means "the
 * SCT owns modulation". Same words, different axis.
 * Stock's encrypted keydown mutes HPL (codec P1/R0x10=0x40) right before the 0x02=18 enabler ("0x00 01 10 40"); the
 * canon leaves it unmuted (P1/R0x10=0x14): an untested candidate for why 0x10-mode delivery stops at ~8. */
/* ══════════════════════════════════════════════════════════════════════════════════════════════
 * The cycle clock: the one number the relay is scored on.
 *
 * The model it measures (the SCT designer's cheapest implementation): the SCT keeps no queue. It needs one voice-frame
 * buffer for ordinary TX anyway (the vocoder writes it every 60 ms and the modulator latches it every 60 ms); relay
 * mode hands the buffer up on CHAN_D and lets an MCU write overwrite it before the latch. Whatever is in the buffer at
 * the latch goes to air. No queue, no flow control, no RAM. Everything measured falls out of it: whole-burst
 * substitution (one buffer = one burst), the substitute being the SCT's own vocoder output rather than silence or a
 * repeat, and the short CHAN_D after each write being a write-ack rather than a request.
 *
 * So coverage is not a throughput problem; it is one ratio:
 *        air frames that are ours  =  60 ms / (interval between our writes)
 * Checked against four raw captures over the steady window (bursts 4..68): 56 writes per 65 bursts predicts a
 * substituted burst every 6.3 and the air shows every 7; 61 per 65 predicts every 15.4 and the air shows every 16. The
 * drop spacing is uniform (7,7,7,7,... in the zeros/ones/entropy arms), the signature of a free-running rate
 * difference against a hard deadline; a queue overflowing clusters its losses instead. That uniformity is the evidence
 * for the no-queue model, and why chasing a lost-frame counter is the wrong tree.
 *
 * The target is exactly 60 ms, not "as small as possible": a second write inside one burst period can only overwrite
 * a record the modulator has not latched yet, and against a single buffer a write racing the latch is a torn frame (a
 * ~40 ms feed killed sync at 1.2 s). Under-run drops a burst, over-run corrupts one, so the optimum is a lock, not a
 * minimum, and the two failure directions must be counted separately or a min/avg/max hides both.
 *
 * Measured in microseconds: the deficit to find is ~4 ms in ~64, and whole-ms accumulation truncates every sub-ms
 * stage to 0.
 *   DLV   delivery -> delivery: the SCT's clock as seen here. 60 ms = every one caught; a larger figure means
 *         deliveries are being skipped, a different fault from being slow and indistinguishable from it in `relayed`.
 *   TURN  delivery -> our write complete: the latency under this firmware's control.
 *   WR    write -> write: the coverage number above.
 * plus per-stage sums and maxima (recv / crypt / fec / send / drain+poll / slot-wait), with `other` derived from the
 * whole-iteration total so nothing can hide in an unmeasured gap.
 * Note: file-scope statics, not locals: this loop's stack is tight, and instrumentation must not re-open it.
 * ══════════════════════════════════════════════════════════════════════════════════════════════ */
/* CYC_PER_US lives in mon.h. */
#define CYCHIST_N 8
/* Bin edges in us, centred on the 60 ms target so "missed the latch" and "raced it" are both readable at a glance:
 * <50 | 50-56 | 56-59 | 59-61 | 61-64 | 64-70 | 70-80 | >=80 ms. */
/* ══════════════════════════════════════════════════════════════════════════════════════════════
 * The plaintext head, a deviation from stock, and why stock does not need it.
 *
 * Measured on air (txpat 3, so "ours" is bit-exact): bursts 0,1,2 of every encrypted call are the SCT's own vocoder
 * output and burst 3 is a 27-zero-byte kick: 180 ms of plaintext voice radiated at the top of every encrypted call, a
 * confidentiality problem, not a coverage statistic. Under the single-buffer model the cause is plain: the modulator
 * latches a buffer not yet written, so it emits what the vocoder last put there.
 * Stock has no equivalent: when stock's write is late, the buffer still holds the SCT's own vocoder frame, which for
 * a plaintext transmitter is exactly the frame it wanted to send. Stock's fallback is correct output; an encrypting
 * transmitter's is a leak. This failure mode is reachable only by an encrypting transmitter, so "stock does not do
 * this" carries no information here.
 * Remedies measured: a real encrypted primer record (crypt + MI nibble + FEC) written before the PA is keyed, and a
 * write floor that re-sends the last record when no delivery arrived within ~60 ms (every LATE event in the cycle
 * clock is one burst that otherwise goes out as the SCT's own frame; measured 1:1 against the air). The floor is a
 * floor, not a timer: below ~60 ms it becomes the ~40 ms free-running feed that tears the buffer. (Neither runs in
 * this build.)
 * ══════════════════════════════════════════════════════════════════════════════════════════════ */
/* Keydown facts (the knobs that measured them are gone):
 *   - A delta keydown on a warm re-key (skip the reload and the canon, send only stock's per-key modulator delta)
 *     leaves the TX relay cadence spiking (send-interval max ~330-380 ms vs ~63-76 ms with the reload), and the RX
 *     frame counter drifts off the TX superframe phase: lock 2/7 vs 7/7. Stock never moves PROCESS_MODE until the
 *     VOCODER_SEL (0x10) change is ACKed (0x10 echoes payload 0, <= 50 ms); a PM move after a generic drain instead of
 *     that specific ACK wedges the modulator, which a full reload papers over. The delta also skips the canon's 0x32
 *     DISCONNECT ("clear any prior call"), so the SCT's prior encrypted-call state accumulates (decode 57 -> 9 -> 0,
 *     cleared only by the full reload), and omits 0x41 MODOUT_CONFIG, which the cold canon sends.
 *   - Stock's warm keydown is ~4 commands on a standing arm (PROCESS_MODE / CALL_SLOT / WORK_MODE=0x02 / VOCODER /
 *     0x43), ~40 HPI bytes, against ~2056 bytes for a re-run of the whole ~24-field channel entry (g_dmr_tx_entry).
 *   - In one set of four calls the healthy call started voice at PA+760 ms (14 prologue bursts) while the VOID and
 *     short calls started at ~580 ms (10 bursts), with the same key-down fields: the prologue length is the only
 *     TX-side quantity found to differ (n=1 healthy).
 *   - The event-trace phase reference is the DWT tick of the first voice write and the write index: phase error =
 *     actual - (base + n*60000 us), which separates a ramp (clock drift, its slope the ppm), a step (a slipped slot)
 *     and noise (jitter only); no aggregate can tell those apart. An instrument is trusted only after it sees a fault
 *     planted on purpose (a known delay on every Nth write must show as a phase step of exactly that size, there).
 *   - Self-source (PM=0x82, the D878 capture replayed) radiates a bare carrier on this SCT (-145/+138 Hz and -130/+125
 *     Hz, a week apart); the modulating TX is the PM=0x02 MCU feed + VOCODER_SEL=0x0c TX-encode bank + the 0x43
 *     call-start burst (6.8 kHz occupied bandwidth, p5-p95 -1143/+1132 Hz).
 * The modulating stock grammar, step by step (every position is bench-load-bearing; do not reorder):
 *  1 prologue, pre-key: 19=00 clears carrier-ready; 18=00 drops to idle, because the vocoder bank cannot be swapped
 *    from TX/RX; 10=0c loads the TX-encode bank (0x04 = AMBE load, 0x10 = self-source/idle) and needs its settle: it
 *    is a bank load, not a mode flag (its absence = a bare carrier).
 *  2 key the PA via hw_apply, the single owner of dir/APC (never poke PE5/DAC0 directly).
 *  3 TX start, post-key: 1a=02 selects Layer-2 / MCU feed with 2-point mod (0x82 would be self-source); 2a=00
 *    disables the SCT's 16-bit LFSR scrambler (plaintext); 0x39 modcal + 0x2c MOD_GAIN set the modulator; 19=00
 *    twice; 6f=80 assigns the TX-direction slot. Hoisting this block above the key breaks modulation entirely.
 *  4 WORK_MODE=TX, ACK-gated (fire-and-forget lets the SCT drop it).
 *  5 the 4-frame 0x43 LC burst, fired back to back (stock dispatches with timeout 0; pacing desyncs the call start
 *    from the SCT's slot).
 *  6 the sustain is silent and stays at 0x0c/0x02: nothing is sent on the HPI for the whole key-down. It must not move
 *    to VOCODER_SEL=0x10 + PM=0x82: self-source rejects every fed 0x43 (167/167 NAK errcode 6).
 * It is raw wire, not hw_set()/hw_converge(): the dirty-field engine transmits a field only when its shadow value
 * changes, and the stock grammar deliberately re-sends unchanged values (19=00 in the prologue, then twice more in the
 * TX start), which hw_set() would collapse to zero writes. So the wire is driven directly under g_bus, then
 * hw_shadow_invalidate() so the engine does not trust a shadow these writes invalidated. The helpers are the shared
 * stock grammar (voice.inc.c, also used by the front-panel PTT): one source of truth for the wire bytes. */
static uint32_t g_txsg_keylat = 0;   /* ms from entering the TX function to the PA keying (the number the "entry on
                                      * every key" fix is judged by). Latched, not printed live: the console is
                                      * USB-CDC poll-starved through a TX. `hw txstat`. */
/* ========================= 9d. DMR RX =========================
 * The live RX consumes g_rx_new_event-class events in the mode_dmr service (through cd_new_event). Below is the split
 * drain: the cheap half of a per-slot poll. A per-slot poll's cost is sct_wait_drain's wait, which burns the full
 * 30 ms whenever nothing is queued (59 ms of an 80 ms slot). Passing wait_ms = 0 skips only that wait: the frame loop
 * still runs, so this still latches g_rx_new_event (0x1b), the 0x17 ACK/NAK errcode and the 0x11/0x14/0x1d TX
 * commands; in an 80 ms slot loop a reply not ready now is read on the next slot. The drain is not optional: cutting
 * it makes the pump explode (1 -> 177 ms) and CHAN_D delivery stop dead; the SCT's reply queue must be emptied every
 * slot or the HPI backs up, and a full poll (pump + recv + poll = 105 ms) does not fit an 80 ms slot. Drain every slot
 * (cheap); decode events on the periodic slot. */
__attribute__((unused))  /* dormant: cheap per-slot drain, not on the live path */ static uint16_t hw_rx_drain(void){
    int sdr = sct_wait_drain("rxdr", SCT_ACK_MS, 12, 0);   /* wait_ms=0: consume what is already queued, never wait */
    uint16_t ev = g_rx_new_event;
    g_rx_new_event = 0;
    if(ev) return ev;
    return (sdr & 1) ? 0x100 : 0;
}

/* ========================= 9e. Frequency hopping in the engine =====
 * hw_hop = one hop step via the engine: compute the hop channel (aesfh_hop_index + hop_freq_hz) -> hw_set32(F_FREQ,
 * kHz) -> hw_converge (the RFIC applier retunes via rf_tune). The engine is the single source of truth for the freq
 * (F_FREQ), so the hop retunes through the engine, not a direct rf_tune; the hop computation is reused, not
 * duplicated. */
static void hw_hop(void){
    uint32_t idx = hop_index(g_hop_slot, g_hop_ctr, hop_N());
    uint32_t hz  = hop_freq_hz(idx);
    hw_set32(F_FREQ, hz / 1000u);      /* engine shadow (RFIC applier -> rf_tune on converge) */
    hw_converge();
    g_hop_ctr++;
    puts_("  hw_hop -> ch"); putdec(idx); puts_(" "); putdec(hz/1000u); puts_(" kHz (engine retune)\n");
}

/* ========================= 9f. Analog =========================
 * Hybrid, like DMR TX: the engine sets the SCT scalar fields (FREQ, WORK_MODE) and the mode entry (hw_init loads the
 * analog field set + converges); the AT1846S FM mod/demod and squelch setup are the existing analog RFIC/codec code.
 * Analog TX = FM (the AT1846S self-modulates from the mic, no SCT burst pump), so the sustain is HPI silence + the TOT
 * guard. */
static int hw_enter_analog_rx(uint32_t khz, uint8_t cc){
    (void)cc;
    if(pair_mode_change_refused(MODE_ANALOG)) return 0;   /* the pairing's outcome is decided in DMR */
    mon_set_mode(MODE_ANALOG);
    hw_set32(F_FREQ, khz);
    hw_init();                         /* load the analog mode fields (VOCODER=0x10/PM=0x80/etc) + converge */
    hw_set(F_WORKMODE, 0x01);          /* WORK_MODE = RX */
    hw_converge();
    return 1;
}
/* One over policy for every mode. A key-down is one function per mode, dmr_over (mode_dmr.inc.c) and fm_over
 * (mode_fm.inc.c), and every caller (the front-panel button, the console commands, the walkie) supplies only this
 * policy: how the over ends and whether a press is being timed. radio_over (mode_fm.inc.c) picks the mode's over for
 * the button. Declared here because `hw atx` below is the FM over's console caller and this unit precedes both mode
 * units. (The FM over leaves WORK_MODE=1 at un-key, as stock's analog RX arm sends, not 0.) */
typedef struct {
    uint8_t  end_on_release;   /* 1 = a PTT release ends the over early (button, walkie); 0 = hold cap only */
    uint8_t  record_press;     /* 1 = a PTT press timeline is running (ptt_t0_stamp): record its outcome    */
    uint32_t t0;               /* DWT at the press (button): press->RF latency; 0 = not timed                */
} over_policy;
static void fm_over(uint32_t khz, uint32_t hold_ms, const over_policy *p);   /* mode_fm.inc.c */

static void cmd_hw(int argc, char *argv[]){
    char *s = argc>1 ? argv[1] : "status";
    if(streq(s,"status")){
        puts_("HW ENGINE (central codec+baseband controller)\n");
        puts_("  mode="); puts_(mon_mode_name(g_mode));
        puts_("  sct-type=0x"); puthex(hw_sct_type(),2);
        puts_("  out="); puts_(g_muted?"MUTED":"on"); puts_(" gain=0x"); puthex(g_out_gain,2);
        puts_("  vol="); putdec(hw_get_volume()); puts_(g_vol_manual?"% (manual)":"% (knob)");
        puts_("\n  inited="); puts_(g_hw_inited?"yes":"no");
        /* this command runs under dispatch's own g_bus hold, so "this-console" is the expected answer */
        puts_("  bus="); puts_(g_bus.owner == k_current ? "this-console" : g_bus.owner ? "locked" : "free");
        puts_("  last-wm="); if(g_hw_last_wm==0xFF) puts_("none"); else puthex(g_hw_last_wm,2);
        { int d=0; for(int i=0;i<HW_NFIELDS;i++) if(g_hws[i].staged||g_hws[i].force) d++; puts_("  pending="); putdec((uint32_t)d); }
        puts_("\n  dmr-sustain="); if(g_hw_sustaining){ puts_("LIVE ticks="); putdec(g_hw_sustain_ticks); }
        else { puts_("off"); if(g_hw_sustain_ticks){ puts_(" (last key="); putdec(g_hw_sustain_ticks); puts_(" ticks)"); } }
        putc_('\n');
        return;
    }
    if(streq(s,"dump")){ hw_dump(); return; }
    if(streq(s,"init")){ hw_init(); int n=hw_converge(); puts_("hw init + converge: "); putdec((uint32_t)n); puts_(" fields sent\n"); return; }
    /* (No bare `hw converge`: every hw_* setter converges itself.) */
    if(streq(s,"mute")){   hw_mute();   puts_("output MUTED (HPL bit6 — HPR is not driven)\n"); return; }
    if(streq(s,"unmute")){ hw_unmute(); puts_("output ON (HPL gain=0x"); puthex(g_out_gain,2); puts_(")\n"); return; }
    /* `hw txstat`: the last key-down's latched telemetry. The loop's own prints are lost to USB-CDC poll starvation
     * during a blocking TX, so the numbers are latched and read back here. */
    if(streq(s,"txstat")){
        /* The voice key-down, reported first and separately: everything below this block describes the PA and slot-gate
         * state of the last key on any path, and a block whose seq= has not changed since the last read is stale (a
         * latched number from an earlier run, quoted as this one's, is the failure the seq guards against). */
        puts_("last VOICE key-down (`voice dmr tx`/`aestx`): ");
        if(!g_key_seq) puts_("NEVER RUN since boot — any TX below came from hw txsct/txsg, not this\n");
        else {
            puts_("seq="); putdec(g_key_seq);
            puts_(" lasted="); putdec(g_key_ms);
            puts_(" ms of "); putdec(g_key_req); puts_(" requested  exit=");
            puts_(g_key_exit==1?"wall-clock-cap (ran to time)":
                  g_key_exit==2?"io_rx-abort (a console byte cut the TX short)":"other");
            puts_("\n  Note: same seq= on two reads means the second is STALE — re-key, do not quote it\n");
        }
        /* `lasted=` is the sustain loop, not the key. The PA-hot window below is the real transmit duration, read live
         * from the single owner (rf_tx_on/off), so it is correct for every path that reaches here. */
        puts_("PA hot on the LAST key (ANY path): "); putdec(pahot_ms_now());
        puts_(" ms  seq="); putdec(g_pahot_seq);
        puts_("  rf_tx_on x"); putdec(g_pahot_onhits); puts_(" rf_tx_off x"); putdec(g_pahot_offhits);
        if(g_pahot_onhits > 1) puts_("  <-- re-asserted while HOT (one continuous emission)");
        if(g_pahot_offhits > 1) puts_("  <-- WARNING: the PA CYCLED: several separate emissions, not one");
        if(g_tx_active) puts_("  <-- WARNING: STILL KEYED, this is a partial reading");
        puts_("\n  Note: same seq= on two reads = STALE (the radio has not keyed since)\n");
        /* Slot-gate coverage, latched (the console is USB-CDC poll-starved through a blocking TX). Each RF_TIMING
         * half-slot is ~30 ms, so edges ~= keyed_ms/30 when the gate covers the whole key. */
        puts_("  slot gate: "); puts_(g_dmr_slotgate?"ON":"OFF"); if(g_dmr_slotgate && g_slotgate_hold) puts_(" (carrier HELD on the last key)");
        puts_("  last TX gated "); putdec(g_slotgate_edges); puts_(" RF_TIMING edges (~30 ms each)");
        puts_("  EXTI0 entries="); putdec(g_slotgate_isr); puts_(" (cumulative since boot, NOT per-key)\n");
        slotgate_ivl_report();   /* the count says the gate ran; only the interval says it ran on the slot */
        puts_("  key path ms: 19="); putdec(g_txsg_t[0]); puts_(" 18="); putdec(g_txsg_t[1]);
        puts_(" sg0c-drain="); putdec(g_txsg_t[2]); puts_(" hw_apply="); putdec(g_txsg_t[3]);
        puts_(" | pre-prologue="); putdec(g_txsg_t[4]); puts_(" (of which g_bus lock="); putdec(g_txsg_t[5]);
        puts_(")  10=0c+110-nominal MEASURED="); putdec(g_txsg_t[6]); puts_(" ms\n");
        puts_("  key latency (command -> PA on) = "); putdec(g_txsg_keylat); puts_(" ms   channel ");
        puts_(g_dmr_primed?"PRIMED\n":"NOT primed\n");
        return;
    }
    






    




    





    





    





    if(streq(s,"slotgate")){   /* `hw slotgate selftest [n]` — prove the EXTI0 vector with the PA OFF */
        if(argc>2 && streq(argv[2],"selftest")){
            uint32_t n = 5; if(argc>3){ int o=1; uint32_t v=parse_num(argv[3],&o); if(o&&v&&v<=100) n=v; }
            if(g_tx_active){ puts_("REFUSED: TX is keyed. The selftest exists to validate the vector with the PA OFF.\n"); return; }
            uint32_t got = slotgate_selftest(n);
            puts_("slotgate selftest: fired "); putdec(n); puts_(" software EXTI0 events, ISR ran ");
            putdec(got); puts_(" times -> ");
            puts_(got==n ? "VECTOR OK (external IRQ table is live)\n"
                         : got ? "PARTIAL — vector reached but events were lost\n"
                               : "ISR NEVER RAN — do NOT key with the gate on\n");
            return;
        }
        /* The setter: an A/B needs a control arm, and a feature that cannot be turned off has none (and this one
         * re-asserts PA drive from an ISR, which should not ship without an off switch). */
        if(argc>2 && (streq(argv[2],"on") || streq(argv[2],"off") || streq(argv[2],"hold") || streq(argv[2],"gate"))){
            if(g_tx_active){ puts_("REFUSED: TX is keyed. Changing the slot gate mid-key would leave the"
                                   " PA in whichever state the last edge drove.\n"); return; }
            /* on|off = the gate armed | disarmed, the TX Lead-in back to the operator's setting; hold|gate =
             * armed with the bench override of that setting (the carrier held | stock's gating, on any channel): RAM
             * only, the A/B's arms */
            g_dmr_slotgate = streq(argv[2],"off") ? 0u : 1u;
            g_tx_leadin_ovr = streq(argv[2],"hold") ? 1u : streq(argv[2],"gate") ? 0u : BFH_OVR_NONE;
        }
        /* echo the state on every form, including a set (as `hw acks` does): a setter that does not read back can print
         * "ON" while doing nothing. The usage lines are for the bare command only, so an A/B's log is not padded. */
        puts_("hw slotgate: "); puts_(g_dmr_slotgate?"ON":"OFF");
        /* what the next key will do, and why: the resolver's own answer for the channel in use
         * (slotgate_arm asks it) */
        puts_("  hold="); puts_(!g_dmr_slotgate ? "n/a" : slotgate_hold_policy() ? "YES" : "no");
        puts_(g_tx_leadin_ovr != BFH_OVR_NONE ? " (BENCH OVERRIDE; setting " : " (setting "); puts_(g_tx_leadin == TXLEAD_FULL ? "Full" : "Off");
        puts_(hop_N() ? ", this channel hops)\n" : ", fixed channel)\n");
        if(argc<=2){
            puts_("hw slotgate on|off         arm | disarm the TDMA slot gate (default on); the TX Lead-in follows the operator's setting\n");
            puts_("hw slotgate hold|gate      bench override, RAM only: armed, the carrier HELD between bursts | stock's gating, on any channel\n");
            puts_("hw slotgate selftest [n]   fire n software EXTI0 events (PA off) and count ISR entries\n");
        }
        return;
    }
    if(streq(s,"acks")){   /* ACK/NAK/ERROR verification tally for the converge (`hw acks [on|off]`) */
        if(argc>2) g_hw_ack_check = !streq(argv[2],"off");
        puts_("hw ack-check: "); puts_(g_hw_ack_check?"ON\n":"OFF (fire-and-forget)\n");
        puts_("  converge sends="); putdec(g_hw_ack_sends);
        puts_("  NAKs(after retry)="); putdec(g_hw_ack_naks);
        puts_("  no-reply="); putdec(g_hw_ack_noreply);
        /* fields the converge abandoned after stock's 100 tries: the engine saying "the device never accepted this",
         * the one number that says the shadow and the chip have genuinely diverged (a counter with no reader is
         * invisible: check_counter_readers.py) */
        puts_("  converge give-ups="); putdec(g_hw_converge_giveup);
        puts_("  refused-intent superseded="); putdec(g_hw_renak_drops);
        puts_("  0x7a restaged="); putdec(g_off7a_restage); putc_('\n');   /* the power-class refresh */
        puts_("  last NAK: field=0x"); puthex(g_hw_ack_lastfield,2);
        puts_(" ("); puts_(g_hw_ack_lastname); puts_(") errcode=0x"); puthex(g_hw_ack_lastec,2); putc_('\n');
        return;
    }
    if(streq(s,"tot")){    /* `hw tot [<s>]`: the TX Timer (stock's Off / 30..240 s; 0 = off), the
                            * continuous-key backstop */
        /* Decimal, and a bad token refuses. It is the menu's Other Func > TX Timer: seconds in stock's 30 s steps, set
         * through the menu's own setter (R-U1) so the value is the stored setting, with no arbitrary-ms knob beside it
         * (R-S4). */
        if(argc>2){ uint32_t v=parse_dec(argv[2],MP_DEC_BAD);
                    if(v==MP_DEC_BAD || v % 30u || v > 240u){ puts_("hw tot: bad seconds (0 = off, or 30..240 in 30 s steps)\n"); return; }
                    if(!menu_set(SET_TOT, v / 30u)){ puts_("hw tot: refused\n"); return; }
                    /* menu_set queues: the line below is still the old limit until the settings drain runs, so it is
                     * labelled `now:` and the request is named, not presented as already in force */
                    puts_("TX Timer "); putdec(v); puts_(" s requested - queued for the settings drain; `hw tot` again reads it back\n"); }
        puts_("hw TOT now: limit="); putdec((uint32_t)g_hw_tot_ms); puts_("ms  warn="); putdec((uint32_t)g_hw_tot_warn);
        puts_("ms  tripped="); putdec(g_hw_tot_tripped); puts_("  armed="); if(g_hw_tot_start) puts_("yes"); else puts_("no"); putc_('\n');
        return;
    }
    if(streq(s,"apply")){   /* RF-direction converge: `hw apply rx|idle|tx` (TX = dummy load, auto-off <= 5 s) */
        hw_target t = { .khz=0, .dir=HW_RX, .narrow=(uint8_t)((g_mode==MODE_DMR)?1:0), .apc=0 };
        const char *w = argc>2 ? argv[2] : "rx";
        if(streq(w,"tx")){
            t.dir=HW_TX; t.apc=rf_apc_cal(g_cur_khz); hw_apply(&t);   /* the cal, asked for (0 = no drive now) */
            puts_("hw_apply TX (DUMMY LOAD) — auto-off <=5s, press a key to abort...\n");
            for(int i=0;i<5000 && !io_rx_ready(); i++) rf_msdelay(1);
            if(io_rx_ready()) (void)io_getc();
            t.dir=HW_RX; hw_apply(&t);          /* converge back to RX (idempotent) */
        } else {
            if(streq(w,"idle")) t.dir=HW_IDLE;
            hw_apply(&t);
        }
        puts_("hw_apply -> g_rf_dir="); putdec(g_rf_dir);
        puts_(" ("); puts_(g_rf_dir==RFDIR_TX?"TX":g_rf_dir==RFDIR_IDLE?"IDLE":"RX"); puts_(")\n");
        return;
    }
            





    





    






    


    


    





    




    




    




    




    


    





    





    if(streq(s,"txpat")){   /* `hw txpat [0..7]`: replace the relayed payload with a known pattern so the air reports
                             * which bits the SCT passes through and which it rewrites (see g_dmr_txpat). Diagnostic;
                             * 0 = normal, the way back. */
        int o=1; if(argc>2){ uint32_t v=parse_num(argv[2],&o);
            if(!o || v>7u){ puts_("hw txpat: bad mode (0..7) — unchanged\n"); return; }   /* refused, not ignored; 7 = speech clip */
            g_dmr_txpat=(uint8_t)v; }
        if(g_dmr_txpat==4u) g_txpat_seq=0;    /* start the sequence clean when the mode is (re)selected */
        puts_("CHAN_D relay payload = ");
        puts_(g_dmr_txpat==1u ? "CONSTANT 0x00 (stuck-at probe; NOT voice)\n"
            : g_dmr_txpat==2u ? "CONSTANT 0xFF (stuck-at probe; NOT voice)\n"
            : g_dmr_txpat==3u ? "FIXED HIGH-ENTROPY pattern 66b657... (entropy-vs-constancy probe; NOT voice)\n"
            : g_dmr_txpat==4u ? "SEQUENCED pattern (byte 8-lo=per-sub-frame seq; L3/L4 drop/dup/reorder probe; NOT voice)\n"
            : g_dmr_txpat==5u ? "KNOWN plaintext PRE-crypt (L6 decrypt-correctness; RX recovers it on bytes 0-4; NOT voice)\n"
            : g_dmr_txpat==6u ? "STREAMING BERT pattern PRE-crypt (49 info bits = f(position in the over); RX `dmr2 vbert`; NOT voice)\n"
            : g_dmr_txpat==7u ? "SPEECH CLIP\n"
                              : "the encrypted AMBE frame (normal)\n");
        return;
    }
    








    /* Stock's TX-encrypt phase entry (its voice-slot FSM cases 6/8/10), so the SCT requests AMBE instead of only
     * delivering:
     *     field 0x02 = 0x18                 (the slot control byte: 0x08 | ((n & 7) << 4), every bit set explicitly)
     *     CHAN_D 0x01 control {0xff, 0x06}
     *     field 0x3e = g_vocio_tab[phase]    (phase 6 -> 0x60, stock's value; its wire capture shows 0x60 in-call)
     *     decrypt ring reset + prime         (done in the TX loop here)
     * Stock enters phases 6/8 only when privacy is on; for a plain call it never runs the CHAN_D relay and the SCT
     * self-sources vocoder -> modulator, so "the SCT never requests" is expected in plain mode.
     * Stock's privacy setup is three CHAN_D (field 0x01) frames, in this order, from idle:
     *     {0xff, n|0x80}          select N AMBE frames/burst (AES n=3)
     *     {0x1b, <27-byte blob>}  the crypto-init blob
     *     {0xff, 0x00}            end control
     * The blob's keystream is AES-OFB seeded by a 16-byte IV, itself expanded from a 4-byte seed by stock's 32-bit
     * Fibonacci LFSR (new_bit0 = b31^b21^b1^b0, clocked 32x, with two byte-swap wrappers); KS[0]=AES(IV),
     * KS[i+1]=AES(KS[i]); block 0 is skipped (the read starts at offset 0x10). Layout per 9-byte sub-frame: +0..6 = 7
     * keystream bytes, +7 = untouched, +8 = MI nibble (from stock's Golay(24,12) + interleave chain). */
    if(streq(s,"pi")){   /* `hw pi [0|1] [alg]` — advertise the call as ENCRYPTED (stock 0x24+0x25). */
        int o=1;
        if(argc>2) puts_("(PI arg ignored: the PI header follows encryption — `ptt enc` / `voice enc`)\n");
        if(argc>3){ uint32_t v=parse_num(argv[3],&o); if(o&&v<8u) g_dmr_pi_alg=(uint8_t)v; }
        if(argc>4) puts_("(keyid arg ignored: the key-ID is the key's time slot, not a setting)\n");
        puts_("PI=enc("); putdec(g_enc_on); puts_(") alg="); putdec(g_dmr_pi_alg);
        puts_(" keyID="); putdec((uint8_t)g_voice_key_slot); puts_(" (= key slot mod 256)\n");
        { uint8_t f[16]; (void)hw_build_pi_hdr(f);   /* the one builder: what the next PI header airs */
          puts_("PI byte0=0x"); puthex(f[3],2); puts_((f[3] & 0x20u) ? " (bit5: individual call)\n" : " (bit5 clear: group call)\n"); }
        return;
    }
    if(streq(s,"encparts")){   /* `hw encparts [enc] [lcpriv]`: split what `voice enc on` fuses.
        * `voice enc on` sets g_enc_on + g_dmr_lc_priv together, which is right for operating the radio but useless for
        * diagnosis: an RF A/B of "encrypted" vs "clear + PI" then moves several variables at once (the ciphertext and
        * the privacy LC), so a decode failure cannot be attributed to either. This sets each independently. Args are
        * optional and positional; omitted ones are left alone. `voice enc on/off` still fuses them. */
        /* both args parsed before either is applied, 0 / 1 only: a bad first arg must not leave encryption off while
         * the operator reads it as set (the next key would go out clear) */
        uint32_t ve = 0, vl = 0; int oe = 1, ol = 1;
        if(argc > 4){ puts_("hw encparts: at most 2 args (enc lcpriv) — unchanged\n"); return; }
        if(argc>2) ve=parse_num(argv[2],&oe);
        if(argc>3) vl=parse_num(argv[3],&ol);
        if(!oe || !ol || ve>1u || vl>1u){ puts_("hw encparts: bad args (0|1 [0|1]) — unchanged\n"); return; }
        if(argc>2) enc_set_operator((uint8_t)ve);   /* the one setter */
        if(argc>3) g_dmr_lc_priv =(uint8_t)vl;
        puts_("enc="); putdec(g_enc_on);
        puts_(" lcpriv="); putdec(g_dmr_lc_priv);
        puts_("\n");
        return;
    }
    if(streq(s,"pireps")){     /* PI copies scheduled AT CALL START (free; lifts the one-shot land rate) */
        int o=1; if(argc>2){ uint32_t v=parse_num(argv[2],&o); if(o) g_hw_pi_reps=(uint8_t)(v?(v>8?8:v):1); }
        puts_("pireps="); putdec(g_hw_pi_reps); putc_('\n'); return;
    }
    if(streq(s,"cvg")){        /* Note: a temporary bisect knob; see tx_sched.inc.c */
        int o=1; if(argc>2){ uint32_t v=parse_num(argv[2],&o); if(o) g_hw_cvg_mode=(uint8_t)(v>3?3:v); }
        puts_("cvg="); putdec(g_hw_cvg_mode);
        puts_("  0=off 1=CC 2=+CALL_SLOT 3=+WORK_MODE\n"); return;
    }
    if(streq(s,"schedpi")){    /* Note: a temporary bisect knob; see tx_sched.inc.c */
        int o=1; if(argc>2){ uint32_t v=parse_num(argv[2],&o); if(o) g_hw_sched_pi=(uint8_t)(v?1:0); }
        puts_("schedpi="); putdec(g_hw_sched_pi); putc_('\n'); return;
    }
    if(streq(s,"pisend")){ hw_sched_hdr_group(1); hw_pump_run(); puts_("PI group scheduled + pumped (0x24,0x25,hdr)\n"); return; }
    







    if(streq(s,"vocarm")){
        /* the phase is decimal (0..15) and a bad one is refused (R-M5) */
        uint32_t ph = 6; if(argc>2){ uint32_t v=parse_dec(argv[2],MP_DEC_BAD);
            if(v==MP_DEC_BAD || v>15u){ puts_("hw vocarm: bad phase (decimal 0..15) — nothing sent\n"); return; } ph=v; }
        k_mutex_lock(&g_bus);
        { uint8_t f[3];
          f[0]=0x02; f[1]=0x18;                       sct_send(0x00,f,2); rf_msdelay(5);  /* slot ctrl 0x18 */
          f[0]=0x01; f[1]=0xff; f[2]=(uint8_t)ph;     sct_send(0x00,f,3); rf_msdelay(5);  /* {0xff, phase} */
          f[0]=0x3e; f[1]=g_vocio_tab[ph & 0x0f];     sct_send(0x00,f,2);                 /* VOCODER_IO_SET */
        }
        k_mutex_unlock(&g_bus);
        puts_("vocarm phase "); putdec(ph); puts_(": slot_ctrl_02=0x18  CHAN_D{0xff,0x");
        puthex((uint8_t)ph,2); puts_("}  VOCODER_IO_SET(0x3e)=0x"); puthex(g_vocio_tab[ph & 0x0f],2);
        puts_("\n  (stock enters phases 6/8 only with privacy ON)\n");
        return;
    }
    /* The 27-vs-36 frame split is encryption on/off, not DMR vs dPMR: stock's privacy setup selects 27 B (3x9) frames
     * with privacy enabled and 36 B (4x9) without, so plain DMR's 36-byte frames are correct. Stock pairs 27/3 with a
     * third control frame, {0x1b, <27 B crypto-init blob>}, sent between the {0xff,n|0x80} and {0xff,0x00} frames, from
     * idle. */
    if(streq(s,"prefill") || streq(s,"wrfloor")){   /* retired: the mechanism had no consumer */
        puts_("hw "); puts_(s); puts_(": RETIRED — the mechanism never ran (no setter / no reader); the interleaved\n"
              "  prologue leaves no unwritten slots to fill\n");
        return;
    }
    if(streq(s,"txlast")){  /* `hw txlast` — replay the last TX summary (for delayed keys done with USB unplugged). */
        if(!g_txlast_valid){ puts_("no TX recorded since boot\n"); return; }
        if(g_ptt_key_lat_ms){ puts_("  PTT press -> RF: "); putdec(g_ptt_key_lat_ms);
            puts_(" ms  = bus-wait "); putdec(g_ptt_lat_lock);
            puts_(" + enter "); putdec(g_ptt_lat_enter);
            if(g_ptt_enter_skipped) puts_("(SKIPPED: SCT already armed)");
            puts_(" + tx_key "); putdec(g_ptt_lat_key);
            puts_(" ms\n");
            puts_("  un-key: hold "); putdec(g_unk_hold_ms);   /* the release hold, before the terminator (150
                                                                * ms measured, stock 75) */
            puts_(" + term "); putdec(g_unk_term_ms);
            puts_(" + term-wait "); putdec(g_unk_hang_ms);
            puts_(" + leave "); putdec(g_unk_leave_ms);
            puts_(" + re-arm "); putdec(g_unk_rearm_ms);
            puts_(" ms   (stock: ~440 ms total, NO re-entry)\n"); }
        puts_("last TX: seq="); putdec(g_txlast_seq);   /* an unchanged seq across a key = stale, do not quote */
        puts_(" slots="); putdec(g_txlast_slots); puts_(" relayed="); putdec(g_txlast_relayed);
        puts_(" END="); putdec(g_txlast_end); puts_(" ACT="); putdec(g_txlast_act);
        puts_(" SCT-requests="); putdec(g_txlast_reqs);
        /* the un-key's wait for the SCT to take the terminator: "taken" is stock's end condition; "NOT taken" means the
         * 410 ms bound ended it (the terminator then did not air); "pump" = no wait ran (a data over, or a voice over
         * whose PA the cap / TOT / interlock had already dropped) */
        puts_(" term-wait="); putdec(g_unk_hang_ms);
        puts_(g_unk_term_taken == 1u ? "ms(taken)" : g_unk_term_taken == 2u ? "ms(pump)" : "ms(NOT taken)");
        puts_(" term-relays="); putdec(g_unk_hang_relays);
        /* stock's end condition: the SCT's own "message complete" (17 0a); "NOT reported" = the
         * 2000 ms bound ended it */
        puts_(" complete=");
        if(g_unk_done == 2u) puts_("n/a");
        else { putdec(g_unk_done_ms); puts_(g_unk_done == 1u ? "ms(reported)" : "ms(NOT reported)"); }
        /* the release point in the stamped stream: positions delivered before it are speech the receiver must get */
        puts_(" release: pos="); putdec(g_unk_rel_pos); puts_(" backlog="); putdec(g_unk_rel_backlog);
        /* the release hold: ms kept relaying after the release before the terminator / deliveries taken in */
        puts_(" hold="); putdec(g_unk_hold_ms); puts_("ms/"); putdec(g_unk_hold_relays);
        /* The scheduler's own witnesses: converge cycles (CC/CALL_SLOT/WORK_MODE re-asserted per superframe) and
         * scheduled bursts drained. cvg==0 on an 8 s call means the per-cycle converge never ran, and the SCT's
         * call-control guard then tears the call down ~5.8 s in. pumped counts the one-per-slot drains
         * (PI/header/voice kinds). */
        puts_(" cvg="); putdec(g_hw_tx_converges);
        puts_(" pumped="); putdec(g_hw_pump_acks + g_hw_pump_noreply);
        puts_(" sched="); putdec(g_hw_sched_drains);   /* fire-and-forget scheduled bursts */

        puts_(" qdrop="); putdec(g_hw_burst_drops);    /* enqueues refused by the full-ring guard */
        puts_(" interlock="); putdec(g_pa_trips); puts_(" (hold-reached="); putdec(g_pa_hold_reached);
        puts_(")");
        /* To check what reached the air: compare `relayed` with the on-air frame count from a capture (a shortfall is
         * SCT-self-sourced plaintext on air), and score the air with `rawsym.py --cover` per sub-frame by Hamming
         * distance (a whole-burst equality test scores V2.01.07's one changed bit as a lost burst). The coverage model
         * (ours = 60000/WR) holds on V2.01.05 only: on V2.01.07 it predicts 91 % against 100 % ours on air mid-call. */
        /* `keyed=` is PA-hot, end to end (8015 ms of hold loop against 30538 ms of hot PA on the encrypted path); the
         * hold figure is the voice-sustain window that slots/relayed belong to, so it stays, labelled. */
        puts_(" keyed="); putdec(g_txlast_keyed_ms); puts_(" ms PA-hot (hold ");
        putdec(g_txlast_ms); puts_(" ms)");
        puts_(" @"); putdec(g_txlast_khz); puts_(" kHz");   /* the band it actually radiated on */
        if(g_txlast_khz == 145500u) puts_("  <-- WARNING: BOOT DEFAULT: `rf freq` was never set, RX is deaf");
        puts_("\n");
        return;
    }
    





    






    







    





    



    






    






    if(streq(s,"txrearm")){ /* `hw txrearm [0|1]`: at key-up, send stock's captured front-end RX re-arm */
        int o=1; if(argc>2){ uint32_t v=parse_num(argv[2],&o); if(o) g_dmr_txrearm = v?1:0; }
        puts_("DMR TX key-up front-end re-arm = "); puts_(g_dmr_txrearm?"ON":"OFF");
        puts_(g_dmr_txrearm?"  (teardown sends g_dmr_tx_rearm: 0x3d/0x3c/0x6b+mod, PM=82/WM=01 — stock's key-up sequence)\n"
                           :"  (teardown leaves the front-end in the TX state — current behaviour)\n");
        return;
    }
    






    






    





    








    



    



    






    






    




    






    





    





    





    





    





    if(streq(s,"hdrn")){    /* `hw hdrn [<n>]` — call-start LC-header burst count. Stock capture = 3 (`01 01 01 11`). */
        int o=1; if(argc>2){ uint32_t v=parse_num(argv[2],&o); if(o){ if(v>8u) v=8u; g_hw_hdr_n=(uint8_t)v; } }
        puts_("DMR call-start LC headers = "); putdec(g_hw_hdr_n);
        puts_(g_hw_hdr_n==3?" (stock clean-439 capture: 01 01 01 11)\n":" (non-stock; stock = 3)\n");
        return;
    }
    





    





    





    if(streq(s,"txlisten")){    /* `hw txlisten [secs]`: arm SCT TX mode without keying the PA (no hw_apply, no RF) and
                                * capture every SCT reply frame, to see whether the SCT sends the D878 TX commands (0x11
                                * codec route, 0x14 voice-slot FSM, 0x1d mic route: the SCT-commanded TX). If they
                                * appear, the SCT supports the SCT-commanded TX; if silent, it does not. Default 5 s,
                                * clamped to the interlock (MP_PA_INTERLOCK_S, R-B2). No PA key = no RF. */
        int o=1; uint32_t secs=5, wm=0x02, pa=0, pm=0x02;
        if(argc>2){ secs=parse_dec(argv[2],MP_DEC_BAD); if(secs==MP_DEC_BAD){ puts_("bad seconds (decimal)\n"); return; } }
        if(argc>3){ uint32_t v=parse_num(argv[3],&o); if(!o || v > 3u){ puts_("hw txlisten: bad wm (0..3)\n"); return; } wm=v; }
        if(argc>4){ uint32_t v=parse_num(argv[4],&o); if(!o || v > 1u){ puts_("hw txlisten: bad pa (0|1)\n"); return; } pa=v; }
        if(argc>5){ uint32_t v=parse_num(argv[5],&o); if(!o || v > 0xFFu){ puts_("hw txlisten: bad pm (hex 0..FF)\n"); return; } pm=v; }
        secs = clamp_keydown(secs);
        puts_("hw txlisten: arm TX wm=0x"); puthex((uint8_t)wm,2); puts_(" pm=0x"); puthex((uint8_t)pm,2); puts_(pa?" (PA KEYED, real TX — dummy load!)":" (NO PA, no RF)"); puts_(" + listen "); putdec(secs); puts_("s\n");
        k_mutex_lock(&g_bus);
        /* The D878 TX entry: phase 1 = CARRIER_READY (field 0x19) -> the SCT sends 0x14 (voice-slot FSM) -> the MCU
         * runs the 11-step phase 1. Arming only WM + VOCODER + PM, without CARRIER_READY, gives frames=0 (a false
         * negative). So: CARRIER_READY=2 + WM=0x00 (step 2) + VOCODER_SEL=0x0c (step 3) + PM (step 4) + WM (step 5),
         * then listen for 0x14. */
        /* One converge per step: staging all five and converging once would let the second WORK_MODE overwrite the
         * first (WM=0 never reaches the wire) and emit in field-enum order, not phase order. */
        hw_set(F_CARRIER, 0x02);          hw_converge_locked();   /* CARRIER_READY=2 (the D878 phase-1 trigger) */
        hw_set(F_WORKMODE, 0x00);         hw_converge_locked();   /* WM=0x00 (phase-1 step 2) */
        hw_set(F_VOCODER, 0x0c);          hw_converge_locked();   /* TX-encode bank (phase-1 step 3) */
        hw_set(F_PROCMODE, (uint8_t)pm);  hw_converge_locked();   /* PROCESS_MODE (phase-1 step 4): 0x02=L2 (D878 MCU-relay) or 0x82=self-source */
        hw_set(F_WORKMODE, (uint8_t)wm);  hw_converge_locked();   /* WM=TX (phase-1 step 5: 0x02 simplex or 0x03 duplex — D878 uses 0x03) */
        k_mutex_unlock(&g_bus);
        if(pa){ hw_target ht = { .khz=g_cur_khz, .dir=HW_TX, .narrow=1, .apc=(uint8_t)(rf_apc_eff(g_cur_khz)) }; hw_apply(&ht); }   /* key the PA (real TX): the D878 FSM may only start with RF live */
        k_mutex_lock(&g_bus);
        g_txlog_n=0; g_txlog_on=1;        /* capture every SCT reply frame */
        k_mutex_unlock(&g_bus);
        uint32_t t0=g_boot_ms;   /* a ms clock: secs*1000*CYCLES_PER_MS wraps past 35 s (R-B2) */
        while((uint32_t)(g_boot_ms - t0) < secs*1000u){
            if(io_abort_requested()) break;
            /* a keyed hold (pa=1) ends on a trip / cap / refusal and on the TOT, and polls the PLL
             * (the console holds g_bus, so the service watchdog never runs) */
#ifndef TXL_FAULT_HOLD_UNGUARDED     /* fault injection (R-C3): the keyed hold runs unguarded */
            if(pa){ if(g_keydown_tripped || g_pa_tripped || !g_tx_active){ g_keydown_tripped = 0u; puts_("  Warning: PA INTERLOCK / cap / refused (un-keyed)\n"); break; }
                    if(hw_tot_expired()){ puts_("  Warning: TOT expired (un-keyed)\n"); break; }
                    pll_watchdog_tx_tick(); }
#endif
            k_mutex_lock(&g_bus); sct_wait_drain("txlisten", SCT_ACK_MS, 12, 0); k_mutex_unlock(&g_bus);
            console_loop_alive();   /* as ambecap: a long pa=0 hold would otherwise write a
                                     * false stall record at 90 s */
            rf_msdelay(20);
        }
        g_txlog_on=0;
        if(pa){ hw_target ht = { .dir=HW_RX }; hw_apply(&ht); }   /* un-key the PA */
        k_mutex_lock(&g_bus);
        hw_set(F_WORKMODE, 0x00); hw_converge_locked();   /* WM = idle (leave TX mode) */
        k_mutex_unlock(&g_bus);
        if(pa){ uint8_t r30=at1846_read(0x30); puts_("  PA verify: reg0x30="); puthex(r30,4); puts_(r30&0x40?" STILL-KEYED":" (off)\n"); }
        int got11=0, got14=0, got1d=0, got01=0, got1b=0;
        for(int i=0;i<g_txlog_n && i<TXLOG_N;i++){
            uint8_t fid = g_txlog[i][2];
            if(fid==0x11){ got11=1; } if(fid==0x14){ got14=1; } if(fid==0x1d){ got1d=1; } if(fid==0x01){ got01=1; } if(fid==0x1b){ got1b=1; }
            puts_("   ["); putdec(i); puts_("] t"); puthex(g_txlog[i][1],2); puts_(" fid"); puthex(fid,2);
            for(int j=1;j<g_txlog[i][0] && j<8;j++){ putc_(' '); puthex(g_txlog[i][j+2],2); } putc_('\n');
        }
        puts_("hw txlisten done: frames="); putdec((uint32_t)g_txlog_n);
        puts_("  0x11(codec)="); putdec((uint32_t)got11); puts_(" 0x14(voiceFSM)="); putdec((uint32_t)got14);
        puts_(" 0x1d(microute)="); putdec((uint32_t)got1d); puts_(" 0x01(CHAN_D)="); putdec((uint32_t)got01);
        puts_(" 0x1b(NEW_EVENT)="); putdec((uint32_t)got1b); puts_("\n");
        return;
    }
    if(streq(s,"ambecap")){    /* `hw ambecap [secs] [pa]`: capture the SCT's relayed AMBE in the PM=0x02 pump path and
                               * report whether it varies (audio feeding the vocoder) or is fixed (no changing audio
                               * in). Arms DMR TX voice (PM=0x02, the key's CALL_SLOT, WM=0x03), pumps 0x43, reads each
                               * CHAN_D 0x01 AMBE frame, and prints a per-frame checksum + frame0's bytes. Run it
                               * silent, then while speaking into the mic: checksums that change with speech => the mic
                               * is feeding the vocoder; identical => the vocoder gets no changing audio. Default no PA
                               * (no RF); `hw ambecap 4 1` keys the PA. */
        /* The ground-truth instrument for the CHAN_D representation, with no RF, no second radio, no demodulator and no
         * sync engine. CT3258 Table 1-76/1-77: field 0x3e bits 5:4 ENC_OUT = 01 routes the voice encoder's output to
         * the MCU (the vendor's "Local Recording = 0x20"), so the SCT's own vocoder manufactures CHAN_D records on
         * demand. Captured offline, they say whether CHAN_D carries the 72-bit coded frame (valid ambe_fec codewords)
         * or the 49 info bits (+ 23 pass-through), decided by the SCT itself, deterministically, not by an over-the-air
         * A/B. 0x20 is the vendor's spec'd value for this; 0xa3 (bit 7 and bits 1:0 set, all reserved per Table 1-76)
         * stays reachable as the control through the 3rd arg: `hw ambecap 4 0 a3`. */
        int o=1; uint32_t secs=4, pa=0, ioset=0x20;
        if(argc>2){ secs=parse_dec(argv[2],MP_DEC_BAD); if(secs==MP_DEC_BAD){ puts_("bad seconds (decimal)\n"); return; } }
        /* pa keys the PA: 0|1 only, and a bad ioset refuses */
        if(argc>3){ uint32_t v=parse_num(argv[3],&o); if(!o || v > 1u){ puts_("hw ambecap: bad pa (0|1)\n"); return; } pa=v; }
        if(argc>4){ uint32_t v=parse_num(argv[4],&o); if(!o || v > 0xFFu){ puts_("hw ambecap: bad ioset (hex 0..FF)\n"); return; } ioset=v; }
        secs = clamp_keydown(secs);
        puts_("hw ambecap: pump + capture SCT AMBE"); puts_(pa?" (PA KEYED — dummy load!)":" (NO PA, no RF)");
        puts_(" "); putdec(secs); puts_("s — SPEAK INTO THE MIC\n");
        k_mutex_lock(&g_bus);
        if(sct_warm_valid()){ hw_sct_seq_stock(g_dmr_tx_entry, sizeof(g_dmr_tx_entry)); }
        else { hw_sct_seq_stock(g_dmr_canon, sizeof(g_dmr_canon)); sct_warm_set(); }
        hw_set(F_CARRIER, 0x00); hw_set(F_WORKMODE, 0x00); hw_set(F_VOCODER, 0x0c); hw_set(F_CC, 1); hw_converge_locked();
        hw_set(F_PROCMODE, 0x02); hw_set(F_CALLSLOT, dmr_tx_callslot()); hw_set(F_WORKMODE, 0x03); hw_converge_locked();   /* the key's slot */
        { uint8_t a[2]={0x2a,0x00}; sct_send(0x00,a,2); sct_wait_drain("ac2a",SCT_ACK_MS,12,0); }
        /* (no 0x69 here: g_dmr_canon / g_dmr_tx_entry send it pre-WM; post-WM it is refused with ec 0x06) */
        { uint8_t v[2]={0x3e,(uint8_t)ioset}; sct_send(0x00,v,2); sct_wait_drain("ac3e",SCT_ACK_MS,12,0); }
        k_mutex_unlock(&g_bus);
        if(pa){ uint8_t _apc=rf_apc_eff(g_cur_khz); uint8_t _cap=rf_apc_turbo_cap(g_cur_khz); if(_apc>_cap)_apc=_cap;
                hw_target ht={ .khz=g_cur_khz, .dir=HW_TX, .narrow=1, .apc=_apc }; hw_apply(&ht); }   /* hw_apply arms the TOT */
        k_mutex_lock(&g_bus);
        hw_burst_clear();
        for(int k=0;k<(int)g_hw_hdr_n;k++) hw_burst_push(HW_OP_HEADER);
        hw_burst_push(HW_OP_VOICE); hw_pump_run();
        uint16_t csum[24]; int ncap=0; uint32_t got=0; uint8_t first[CHAND_FRAME]; int havefirst=0;
        uint8_t firstlen=0; uint32_t seen_any=0, len27=0, len36=0, lenoth=0;
        g_captap_n = 0;                     /* reuse the RX raw tap: these never run together */
        uint32_t t0=g_boot_ms;   /* a ms clock (see hw txlisten) */
        while((uint32_t)(g_boot_ms - t0) < secs*1000u){
            if(io_abort_requested()) break;
            if(pa && !hw_tot_check()) break;
#ifndef AMB_FAULT_HOLD_UNGUARDED     /* fault injection (R-C3): the keyed hold runs unguarded */
            /* ...and a trip / refused key, and the PLL polled through the hold (see hw txlisten) */
            if(pa){ if(g_pa_tripped || !g_tx_active){ puts_("  Warning: PA INTERLOCK / refused (un-keyed)\n"); break; }
                    pll_watchdog_tx_tick(); }
#endif
            console_loop_alive();   /* the hold owns g_bus up to 300 s: a false stall record at 90 s otherwise */
            hw_burst_push(HW_OP_VOICE); hw_pump_one();
            uint8_t fr[CHAND_FRAME];
            int g = chan_d_recv(fr, CHAND_FRAME);
            if(g > 0){ seen_any++; if(g==27) len27++; else if(g==36) len36++; else lenoth++; }
            /* Accept any whole number of 9-byte sub-frames and report the length census: every DMR CHAN_D record is 27
             * B (0x1b), encrypted or not, while 36 is dPMR and the CHAN_D spec default, so a test for 36 would discard
             * every DMR record and print "NO AMBE", blaming the SCT for its own arithmetic. */
            if(g >= 9 && (g % 9) == 0){
                got++;
                uint16_t c=0; for(int i=0;i<g;i++) c=(uint16_t)(c + fr[i]);
                if(ncap<24) csum[ncap++]=c;
                if(!havefirst){ for(int i=0;i<g;i++) first[i]=fr[i]; firstlen=(uint8_t)g; havefirst=1; }
                /* keep a spread of whole frames, not just frame 0: the start of a vocoder run carries the codec's own
                 * ramp-up, and one frame cannot show whether the representation is stable. Skip 8, then every 4th. */
                if(got > 8u && (got % 4u) == 0u && g_captap_n < 8u){
                    g_captap_len[g_captap_n] = (uint8_t)g;
                    for(int i=0;i<g && i<CHAND_FRAME;i++) g_captap_buf[g_captap_n][i] = fr[i];
                    g_captap_n++;
                }
            }
        }
        hw_set(F_WORKMODE, 0x00); hw_converge_locked();
        k_mutex_unlock(&g_bus);
        if(pa){ hw_target ht={ .dir=HW_RX }; hw_apply(&ht); }
        puts_("  AMBE frames: "); putdec(got); puts_("  checksums: ");
        int allsame=(ncap>1);
        for(int i=0;i<ncap;i++){ puthex(csum[i],4); putc_(' '); if(i>0 && csum[i]!=csum[0]) allsame=0; }
        putc_('\n');
        /* the length census, printed always, including when got==0: "no AMBE" and "records arrived in a length this
         * command refused to count" are different failures, and only this line tells them apart */
        puts_("  CHAN_D lens: any="); putdec(seen_any); puts_(" 27B="); putdec(len27);
        puts_(" 36B="); putdec(len36); puts_(" other="); putdec(lenoth); putc_('\n');
        /* print firstlen bytes, not CHAND_FRAME: 36 bytes of a 27-byte record appends 9 bytes of stale stack that read
         * exactly like payload */
        if(havefirst){ puts_("  frame0 ("); putdec(firstlen); puts_(" B): ");
                       for(int i=0;i<firstlen;i++){ puthex(first[i],2); putc_(' '); } putc_('\n'); }
        /* the ground-truth dump: the SCT's own vocoder output, unpadded hex, for the offline codeword test, with the
         * 0x3e that produced it (a capture whose routing is unstated is not evidence) */
        puts_("  AMBECAP ioset=0x"); puthex((uint8_t)ioset,2);
        puts_(" frames="); putdec(g_captap_n); puts_(" (SCT vocoder output, raw):\n");
        for(uint8_t k=0;k<g_captap_n;k++){ puts_("   ["); putdec(k); puts_("] ");
            for(int j=0;j<g_captap_len[k];j++) puthex(g_captap_buf[k][j],2);
            putc_('\n'); }
        puts_(got==0? "  => NO AMBE (SCT produced nothing — try `hw ambecap 4 1` with PA)\n"
             : allsame? "  => checksums IDENTICAL: vocoder output FIXED (no changing audio reaching it)\n"
                      : "  => checksums VARY: vocoder output CHANGES — the mic/audio IS feeding the vocoder\n");
        return;
    }
    if(streq(s,"hop")){    /* `hw hop [n]`: engine-driven frequency hop (hw_hop): compute the next hop channel
                           * (aesfh_hop_index) + retune via the engine (F_FREQ -> converge). `hw hop 5` hops 5x. */
        uint32_t n=1;   /* decimal 1..20, refused outside */
        if(argc>2){ n=parse_dec(argv[2],MP_DEC_BAD); if(n==MP_DEC_BAD || n==0u || n>20u){ puts_("hw hop: bad count (decimal 1..20) — not hopped\n"); return; } }
        for(uint32_t k=0;k<n;k++) hw_hop();
        return;
    }
    if(streq(s,"arx")){    /* `hw arx [khz]`: engine-driven analog RX */
        uint32_t khz=0;
        /* parse_dec, not parse_num: parse_num is hex by default, so `hw arx 439000` would mean 0x439000 = 4,427,776 kHz
         * (4.43 GHz); every frequency command (`rf tx`, `rf freq`) uses parse_dec (R-M5) */
        if(argc>2){ khz=parse_dec(argv[2],MP_DEC_BAD);
                    if(khz==MP_DEC_BAD){ puts_("hw arx: bad kHz (decimal, e.g. 439000) — not tuned\n"); return; } }
        if(!khz) khz=g_cur_khz;   /* "0 / none = the current channel", before the window check */
        /* inside this radio's receive window, as `hw set FREQ` */
        if(!var_rx_ok(BP_VARIANT(), khz)){ puts_("hw arx: REFUSED — kHz outside this radio's receive window — not tuned\n"); return; }
        puts_("hw arx (engine): analog RX "); putdec(khz); puts_(" kHz\n");
        if(!hw_enter_analog_rx(khz, 0)) return;   /* refused mid-pairing */
        puts_("  analog RX armed (FM demod via the AT1846S)\n");
        return;
    }
    if(streq(s,"atx")){    /* `hw atx [khz] [secs]`: one analog FM over, the same fm_over() the front-panel button runs
                            * in analog mode (on the channel's own frequency a split channel keys its Tx Freq, as the
                            * button does). Needs analog mode already entered. Dummy load. */
        int o=1; uint32_t khz=0, secs=3;
        /* Both decimal, and a refused token refuses (rather than keying on g_cur_khz / the 3 s default): the frequency
         * on parse_dec (hex would make `hw atx 439000` 4.43 GHz, where the AT1846S cannot tune and nothing radiates at
         * 439 MHz), and the seconds decimal like every other duration (hex `30` would key 48 s) (R-M5). */
        (void)o;
        if(argc>2){ khz=parse_dec(argv[2],MP_DEC_BAD); if(khz==MP_DEC_BAD){ puts_("hw atx: bad kHz (decimal) — NOT keyed\n"); return; } }
        if(!khz) khz=g_cur_khz;
        if(argc>3){ secs=parse_dec(argv[3],MP_DEC_BAD); if(secs==MP_DEC_BAD){ puts_("hw atx: bad seconds (decimal) — NOT keyed\n"); return; } }
        secs = clamp_keydown(secs);
        if(g_mode != MODE_ANALOG){ puts_("hw atx: not in analog mode — `hw mode analog` first (fm_over never enters a mode)\n"); return; }
        puts_("hw atx: analog FM over "); putdec(khz); puts_(" kHz "); putdec(secs); puts_("s — DUMMY LOAD, press a key to abort\n");
        { const over_policy pol = { .end_on_release = 0, .record_press = 0, .t0 = 0 };
          fm_over(khz, secs * 1000u, &pol); }                 /* the FM over: the button runs the same */
        puts_("hw atx done, un-keyed\n");
        return;
    }
    /* (No `hw dmr_init` or `hw idle`: the DMR entry sends 0x79 + 0x2d itself, and WORK_MODE idle is set by the mode
     * entries.) */
    if(streq(s,"gain")){ if(argc<3){ puts_("usage: hw gain <hex 0-3F>\n"); return; }
        int o=1; uint32_t g=parse_num(argv[2],&o); if(!o || g > 0x3Fu){ puts_("hw gain: bad gain (hex 0..3F)\n"); return; }
        hw_set_out_gain((uint8_t)g);
        puts_("HPL unmuted gain = 0x"); puthex((uint8_t)(g&0x3F),2); putc_('\n'); return; }
    if(streq(s,"mic")){
        if(argc<3){ puts_("usage: hw mic off | hw mic <hex gain>\n"); return; }
        if(streq(argv[2],"off")){ hw_mic_disable(); puts_("mic (L-MICPGA) OFF — no RX sidetone\n"); return; }
        int o=1; uint32_t g=parse_num(argv[2],&o); if(!o){ puts_("bad number\n"); return; }
        if(g > 0xFFu){ puts_("hw mic: bad gain (hex 0..FF)\n"); return; }   /* refused, not truncated
                                                                             * (`hw mic 100` must not write 0) */
        hw_mic_gain((uint8_t)g);
        puts_("L-MICPGA gain = 0x"); puthex((uint8_t)g,2); putc_('\n'); return;
    }
    if(streq(s,"mode")){
        if(argc<3){ puts_("usage: hw mode off|analog|dmr|dpmr\n"); return; }
        /* an unknown name is refused: falling through to MODE_OFF would reboot the SCT on a typo */
        if(!streq(argv[2],"off") && !streq(argv[2],"analog") && !streq(argv[2],"dmr") && !streq(argv[2],"dpmr")){
            puts_("hw mode: unknown mode `"); puts_(argv[2]); puts_("` — off|analog|dmr|dpmr (nothing changed)\n"); return; }
        uint8_t m = streq(argv[2],"analog")?MODE_ANALOG : streq(argv[2],"dmr")?MODE_DMR :
                    streq(argv[2],"dpmr")?MODE_DPMR : MODE_OFF;
        puts_("hw mode -> "); puts_(mon_mode_name(m)); puts_(" (sct reboot + field converge)\n");
        int r = hw_set_mode(m);
        puts_("  sct_boot="); putdec((uint32_t)r); putc_('\n');
        return;
    }
    if(streq(s,"dmr")){    /* field-driven DMR entry via the converge engine */
        char *sub = argc>2 ? argv[2] : "entry";
        if(streq(sub,"entry")){
            puts_("hw dmr entry: sct_boot(0) + reply-aware field-driven g_dmr_canon\n");
            int r = hw_dmr_entry();
            puts_("  sct_boot=0x"); puthex((uint8_t)r,2);
            puts_("  NAKs="); putdec(g_hw_seq_naks);
            puts_("  WORK_MODE="); if(g_hw_last_wm==0xFF) puts_("(none)"); else puthex(g_hw_last_wm,2);
            putc_('\n');
            if(!(r==0x01||r==0x0a)) puts_("  Warning: SCT did not load (boot!=01/0a) — canon NOT sent\n");
            return;
        }
        if(streq(sub,"txoff")){
            hw_target t = { .khz=g_cur_khz, .dir=HW_RX, .narrow=1, .apc=0 };
            hw_apply(&t);
            puts_("hw dmr txoff: PA un-keyed (converge back to RX).\n");
            return;
        }
        puts_("usage: hw dmr entry | rx [cc] | active | tx [cc] | txoff\n"
              "  rx  = converge HUNT arm (the RX-lock fix)   active = HUNT->ACTIVE on sync\n"
              "  tx  = converge TX-start + key PA (DUMMY LOAD)   txoff = un-key\n");
        return;
    }
    /* (The stock volume curve, pot% -> level -> register byte -> dB, is not printed: hw_vol_curve() serves the volume
     * path only.) */
    if(streq(s,"set")){    /* hw set <fieldname> <hex>: low-level field poke (for bring-up) */
        if(argc<4){ puts_("usage: hw set <field> <hexval>  (see `hw dump` for field names)\n"); return; }
        for(int i=0;i<HW_NFIELDS;i++) if(streq(argv[2],g_hwd[i].name)){
            int o=1; uint32_t v=parse_num(argv[3],&o); if(!o){ puts_("bad number\n"); return; }
            if(!hw_set_console(i, v)) return;
            int n=hw_converge();
            puts_("set "); puts_(g_hwd[i].name); puts_(" = 0x"); puthex(v, g_hwd[i].type == HW_T_U32 ? 8 : (g_hwd[i].type == HW_T_U16 ? 4 : 2));
            puts_("  ("); putdec((uint32_t)n); puts_(" sent)\n"); return;
        }
        puts_("unknown field — see `hw dump`\n"); return;
    }
    puts_("hw — central codec+baseband engine. Commands:\n"
          "  hw status              engine state (mode, mute, volume, dirty count)\n"
          "  hw dump                every field: kind / addr / shadow value / dirty\n"
          /* terse on purpose (flash): the names are kept, `knobs` prints live state, and each subcommand's handler
           * carries its own rationale in-source */
          "  init mode dmr-entry rx|tx mute|unmute gain vol mic set\n");
}

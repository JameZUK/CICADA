/* MON-TU-GUARD */  /* the include order in main.c is load-bearing: a wrong order is a compile error */
#ifndef MON_UNIT_IO
#error "rf.inc.c must be #included AFTER io.inc.c"
#endif
#ifndef MON_UNIT_KERNEL
#error "rf.inc.c must be #included AFTER kernel.inc.c"
#endif
#ifndef MON_UNIT_SCT
#error "rf.inc.c must be #included AFTER sct.inc.c"
#endif
#define MON_UNIT_RF 1
/* rf.inc.c — the AT1846S RF transceiver driver. An amalgamation unit: main.c #includes it, so the whole monitor is one
 * translation unit (static inlining, exact bit-bang timing). Not compiled on its own; no include guards.
 *
 * What it holds:
 *   - the 3-wire bus (at1846_write / at1846_read / at1846_write_v / at1846_pulse30) and the I/O capture tape (iocap_*)
 *     that records this bus, the HPI frames, GPIO edges and the analog nodes in the stock capture's record format;
 *   - power-up, the init tables, band classing, the reference-oscillator trim and the factory calibration (from NAND);
 *   - tuning and hopping (rf_tune_run, rf_tune_at, rf_hop_fast), VCO calibration and the PLL watchdog;
 *   - TX: the PA APC drive (dac0_apc), the TDMA slot gate (EXTI0 on PD0), keying (rf_tx_carrier / rf_tx_off), the
 *     sub-audio and analog profiles, and the PA-on guards (keydown_check and the interlock in io.inc.c);
 *   - analog RX entry, the RX watch report, and the `rf` console command (cmd_rf).
 *
 * Threads and timing. Every AT1846S transaction runs with interrupts masked (PRIMASK saved and restored, so a caller
 * may already be masked). The tape emitters only record and never block; the stream drains from the HPI gap /
 * io_rx_ready path, never from an interrupt. rf_msdelay is the one delay every keyed path passes through, so it also
 * enforces the PA-on limits.
 */
/* ===================== AT1846S RF transceiver (bit-bang 3-wire on GPIOB) =====
 * The same waveform as the stock routines: SCL=PB3, SDA=PB4 (bidirectional), EN/CS=PB5. Frame: EN low; 24 bits
 * MSB-first per write [reg&0x7F][hi][lo], latched on the SCL rising edge; a read samples SDA while SCL is high.
 * Frequency: AT1846S word = freq_kHz * 16, split hi -> reg 0x29, lo -> reg 0x2A.
 * Safety: this drives the real RF synthesiser (bench / dummy load only). Nothing here sets TX enable (reg 0x30), so
 * `rf freq` retunes the PLL without keying. */
#define RFB      0x40010C00u                      /* GPIOB */
#define RFB_CRL  REG(RFB+0x00u)
#define RFB_IDR  REG(RFB+0x08u)
#define RFB_BSRR REG(RFB+0x10u)
#define RFB_BRR  REG(RFB+0x14u)
#define RF_SCL   (1u<<3)      /* PB3: clock (mask 0x08, as stock) */
#define RF_SDA   (1u<<4)      /* PB4: data out / sample in (mask 0x10), turned around for reads */
#define RF_EN    (1u<<5)      /* PB5 (EN, mask 0x20, idle high) */

/* Every AT1846S write is recorded in the engine's shadow. Defined in engine.inc.c (included later in the same TU), so
 * it needs a forward declaration, like hw_apply() below and hw_shadow_observe() in sct.inc.c. See at1846_write(). */
static void hw_rfic_observe(uint8_t reg, uint16_t val);

static int      g_rf_ready = 0;   /* 1 once rf_init() has run: the AT1846S is powered and its init table loaded */
static uint16_t g_rf_final = 0xEEEE;                        /* AT1846S reg0 at boot (after the reset preamble) */
static uint16_t g_rf_tries = 0;                            /* how many polls until 0x1846 (or timeout) */
/* AT1846S 3-wire bus timing (datasheet v0.3, Table 2 "Three-wire Timing Characteristics"):
 *   SCLK cycle tCLK>=35ns; high tHI>=10ns; low tLO>=10ns; SDIO setup ts>=10ns; hold th>=10ns.
 * Each edge phase is held a fixed time on the DWT cycle counter, so the timing does not depend on the compiler or -O
 * level. Do not replace it with back-to-back stores or a NOP count: at -O2 the compiler packs set-SDA / SCL-high /
 * SCL-low ~8 ns apart, violating ts/th, and the chip latches nothing (a live chip then reads back 0xffff). */
#define RF_EDGE_CYC 7u      /* edge phase: 7 cycles at the 120 MHz HCLK = ~58 ns, well above the 10 ns minima (a ~5 MHz
                             * SCLK). Bench-proven; keep the explicit cycle count rather than re-deriving it. */
static void rf_timing_init(void){ DWT_DEMCR |= DEMCR_TRCENA; DWT_CTRL |= DWT_CYCCNTENA; } /* DWT regs now in mon.h */
static void rf_delay(void){ uint32_t t0=DWT_CYCCNT; while((DWT_CYCCNT-t0)<RF_EDGE_CYC){} }
/* GPIOB CRL is shared (PB0 backlight, PB1/PB2 keypad rows, PB6/PB7 I2C): the SDA flip is a masked read-modify-write so
 * no other thread's CRL write can land between its read and its write. */
static void rf_sda_out(void){ uint32_t pm = mon_irq_save(); RFB_CRL = (RFB_CRL & ~0xF0000u) | 0x30000u; mon_irq_restore(pm); }   /* PB4 (SDA) out PP */
static void rf_sda_in(void){ RFB_BSRR = RF_SDA; uint32_t pm = mon_irq_save(); RFB_CRL = (RFB_CRL & ~0xF0000u) | 0x80000u; mon_irq_restore(pm); } /* PB4 (SDA) in PU */
static void rf_ensure(void){
    if (g_rf_ready) return;
    rf_timing_init();                              /* enable the DWT cycle counter for the bus timing */
    rcu_gpio_on(1);                                /* GPIOB clock */
    RCU_APB2EN |= 1u;                              /* AFIO clock (needed to write SWJ_CFG) */
    REG(0x40010004u) = (REG(0x40010004u) & ~0x07000000u) | 0x04000000u; /* SWJ_CFG=100: free PB3(JTDO)/PB4(NJTRST) -> GPIO.
        Done here, not only at power-on: without it a cold `rf id` runs the bus on the JTAG pins and reads 0xFFFF. */
    { uint32_t pm = mon_irq_save();                /* GPIOB CRL is shared (the GUI's i2c_pins_init, PB6/PB7) */
      RFB_CRL = (RFB_CRL & ~((0xFu<<12)|(0xFu<<20))) | (0x3u<<12) | (0x3u<<20); /* PB3(SCL),PB5(EN) out PP */
      mon_irq_restore(pm); }
    rf_sda_out();                                 /* PB4 (SDA) out PP */
    RFB_BSRR = RF_EN;                              /* EN idle high */
    g_rf_ready = 1;
}
static void rf_byte(uint8_t b){
    rf_sda_out(); RFB_BRR = RF_SCL;
    for (int i=0;i<8;i++){
        if (b & 0x80) RFB_BSRR = RF_SDA; else RFB_BRR = RF_SDA;
        b <<= 1;
        rf_delay();                                /* SDA setup before the rising edge */
        RFB_BSRR = RF_SCL; rf_delay();             /* rising edge latches the bit */
        RFB_BRR  = RF_SCL; rf_delay();             /* low/hold phase */
    }
}
static uint16_t rf_in16(void){
    uint16_t v=0; rf_sda_in(); RFB_BRR = RF_SCL;
    for (int i=0;i<16;i++){
        v <<= 1;
        RFB_BSRR = RF_SCL; rf_delay();
        if (RFB_IDR & RF_SDA) v |= 1;              /* sample on SCL high */
        RFB_BRR = RF_SCL; rf_delay();              /* low phase */
    }
    rf_sda_out(); RFB_BRR = RF_SDA;
    return v;
}

/* ===== RF TAPE: the AT1846S bus (and the other buses) in the same record format as the stock I/O capture =========
 * Identical 40-byte records, tags, DWT timebase and header to the capture taken on the stock firmware, so one decoder
 * (tools/iocap_decode.py) reads both firmwares and iodiff compares them directly. A stock capture alone says what stock
 * does; this half says what this firmware does differently.
 *
 * Layout matches the stock capture byte for byte (hdr 96 | canary_lo 16 | records | canary_hi 16), so a plain hex dump
 * of this buffer decodes with no decoder changes. NREC matches stock's 143 so neither side is favoured by ring depth.
 *
 * A read filter matching the stock build is available (reads of 0x1c/0x21/0x0d dropped): on stock those are a 10 ms
 * RSSI poll that fills the ring and evicts the write map. A diff is only fair if both sides filter identically. */
#define RFTAPE_NREC   143u
#define RFTAPE_RECSZ  40u
#define RFTAPE_MAGIC  0xA11846AFu          /* v6: the ring carries GPIO edges, GPIO register snapshots, the analog nodes
                                            * and the PA edge as well as the two buses. Note: the magic changes when
                                            * coverage changes, not only the layout: an older dump decodes perfectly
                                            * but holds no GPIO records, which would read as "GPIO was quiet" when it
                                            * means "GPIO was not captured". (v5 added the DWT stamp at [36..39]; a
                                            * v4 dump has zeros there and every record would decode at t=0.) */
#define RFTAPE_HDR    96u
#define RFTAPE_CAN    16u
#define RFTAPE_REC0   (RFTAPE_HDR + RFTAPE_CAN)
#define RFTAPE_SZ     (RFTAPE_REC0 + RFTAPE_NREC*RFTAPE_RECSZ + RFTAPE_CAN)
#define RFTAG_WR      0x81u
#define RFTAG_RD      0x82u
static uint8_t  g_rftape[RFTAPE_SZ] __attribute__((aligned(4)));
static uint8_t  g_rftape_on = 0;   /* RF tape capture armed — the rf.inc.c hooks return early when 0 */
/* Read filter, default 0 (capture everything). The filtered registers 0x1c, 0x21 and 0x0d are exactly the ones stock
 * polls most in RX (0x1c and 0x21 ~17,900 times each in 180 s, 0x0d ~1,800); filtering them out hides the whole
 * steady-state RX behaviour.
 * Same reasoning as F1 on the stock side: filtering is available, but it is an explicit choice. */
static uint8_t  g_rftape_rdfilt = 0;
/* Capture window. Mode 0 ("key") records from arming and freezes at the AT1846S tx_on: the window is the setup ending
 * at key-down. It says nothing about the voice phase (a mid-call write, retune or PA change lands after the freeze).
 * Mode 1 ("voice") records nothing until tx_on, then captures forward and freezes when the ring is full: the first NREC
 * transactions after the key. Same ring, records and decoder; only the window moves. Modes 2-4: see iocap_slot. */
static uint8_t  g_rftape_mode = 0;         /* 0 = freeze AT the key (setup) · 1 = start AT the key (voice) */
static uint8_t  g_rftape_started = 0;
#define RFTAPE_POSTUNKEY 48u                  /* records kept AFTER the un-key trigger: rf_tx_off is
                                               * ~10 writes and ~6 pin drives, so 48 spans it with room */
static uint8_t  g_rftape_untrig = 0;          /* countdown once the un-key has been seen */
static uint16_t g_iocap_gpio_state[5];        /* last RECORDED level per whitelisted bit, per port */
static uint8_t  g_iocap_gpio_known[5];        /* which bits we have ever recorded (0 = no baseline)  */
/* Suppressed re-assertions are counted per port, not in one global: a single count cannot say whether the suppressed
 * edges were the pins under investigation or the slot gate re-driving PE6/PC4. The count says how many, the last
 * suppressed mask says which. */
static uint32_t g_iocap_gpio_dup;             /* total re-assertions suppressed — NOT lost, counted  */
static uint16_t g_iocap_dup_port[5];          /* ... broken down by port                             */
static uint16_t g_iocap_dup_mask[5];          /* ... and the last pin suppressed on each             */
#define IOCAP_LAG   8u
static uint32_t g_iocap_rd;        /* stream cursor, in ABSOLUTE record seq (not a ring index)      */
static uint32_t g_iocap_lost;      /* records the writer lapped before they were sent               */
static uint8_t  g_iocap_stream;    /* 1 = drain continuously to the host; the ring stops freezing   */
/* ── THE PAIRING ARENA (#129) ─────────────────────────────────────────────────────────────────────────────────────
 * The hybrid pairing needs ~6 KB for one session (an ML-KEM-1024 key, a blob being reassembled) and the image has a few
 * hundred bytes of static RAM left before the main-stack floor. The RF tape's buffer is a debug instrument that is idle
 * unless `rf tape` arms it, so the two share it: one owner at a time. A claim is refused while the tape records or
 * streams, and `rf tape` is refused while a claim holds it (so a dump can never print what a pairing left there).
 * The first claim and the release both wipe it. */
#define ARENA_FREE 0u
#define ARENA_BULK 1u                     /* the `ctl bulk` measurement (ctl_bulk.inc.c) */
#define ARENA_PAIR 2u                     /* a hybrid pairing's session (pair_wire.inc.c pair_pq) */
static uint8_t g_arena_owner;
static void *arena_claim(uint8_t who, unsigned need)
{
#ifndef ARENA_FAULT_IGNORES_TAPE          /* R-C3: a claim taken while the tape records -> arenahost FAILS */
    if (g_rftape_on || g_iocap_stream) return 0;
#endif
    if (need > sizeof g_rftape || who == ARENA_FREE) return 0;
    if (g_arena_owner != ARENA_FREE && g_arena_owner != who) return 0;
    if (g_arena_owner == ARENA_FREE) {    /* a new hold starts clean; the holder claiming again keeps its contents */
        aesfh_wipe(g_rftape, sizeof g_rftape);
        g_arena_owner = who;
    }
    return g_rftape;
}
static void arena_release(uint8_t who)
{
    if (g_arena_owner != who || who == ARENA_FREE) return;
#ifndef ARENA_FAULT_NO_WIPE               /* R-C3: the arena released unwiped -> noncecheck FAILS */
    aesfh_wipe(g_rftape, sizeof g_rftape);
#endif
    g_arena_owner = ARENA_FREE;
}

static void rf_tape_init(void){
    uint32_t *h = (uint32_t *)(void *)g_rftape;
    for(unsigned i=0;i<RFTAPE_SZ;i++) g_rftape[i]=0;
    g_rftape_started = 0;
    g_rftape_untrig = 0;
    g_iocap_gpio_dup = 0;
    g_iocap_rd = 0; g_iocap_lost = 0;   /* the stream restarts with the ring */
    for(unsigned i=0;i<5;i++){ g_iocap_gpio_state[i]=0; g_iocap_gpio_known[i]=0; }  /* no stale baseline
                                       * across an arm: the first edge after `clear` must always record */
    DWT_DEMCR |= DEMCR_TRCENA; DWT_CTRL |= DWT_CYCCNTENA;
    h[0]=RFTAPE_MAGIC; h[1]=0; h[2]=0; h[3]=0;              /* magic, seq, frozen, trunc */
    h[4]=RFTAPE_NREC;  h[5]=RFTAPE_RECSZ; h[6]=1;           /* nrec, recsz, nseg */
    h[7]=(uint32_t)(uintptr_t)&g_rftape[RFTAPE_REC0];       /* seg0 base */
    h[8]=RFTAPE_NREC;                                       /* seg0 nrec */
    h[13]=DWT_CYCCNT;                                       /* tick0 (offset 52) */
    h[14]=REG(0x40021000u); h[15]=REG(0x40021004u); h[16]=REG(0x4002102Cu);  /* RCU CTL/CFG0/CFG1 */
    h[17]=(uint32_t)(uintptr_t)&g_rftape[0];                /* hdr VA (offset 68) */
    for(unsigned i=0;i<RFTAPE_CAN;i++) g_rftape[RFTAPE_HDR+i]=0xA5;
    for(unsigned i=0;i<RFTAPE_CAN;i++) g_rftape[RFTAPE_REC0+RFTAPE_NREC*RFTAPE_RECSZ+i]=0x5A;
}

/* Called at the ENTRY of each transaction, where the stock capture hook sits, so the two timelines are comparable. The
 * whole note runs under PRIMASK: at1846_write already masks for the ~100 us bit-bang, so a few stores cost nothing, and
 * the claim + stamp are atomic against the preemptive kernel (SysTick runs usb_cdc_poll every 1 ms) without LDREX.
 * One ring for all buses, as the stock capture uses: iocap_slot() claims and stamps a record; rf_tape_note and the HPI
 * emitters below are different payloads in the same ring. Every record type claims here, so the window rules (and the
 * freeze decision) exist once and apply to all of them. Do not add a second claim path: a window countdown that lives
 * in one emitter only moves on that emitter's records. Returns NULL when the tape is off, frozen, or in a windowed mode
 * that has not triggered. */
static uint8_t *iocap_slot(uint8_t tag, uint8_t trig, uint8_t untrig){
    uint32_t *h = (uint32_t *)(void *)g_rftape;
    if(h[0]!=RFTAPE_MAGIC || h[2]) return 0;
    /* Not a plain `if(g_rftape_mode)`: this suppresses everything before the trigger, right for voice/wrap/unkey and
     * wrong for span (mode 4), which must hold both sides of the key. Nor while streaming: the host holds the history,
     * so a window has nothing to select. */
    if(!g_iocap_stream && g_rftape_mode && g_rftape_mode != 4u && !g_rftape_started){   /* nothing before the key */
        if(!trig) return 0;
        g_rftape_started = 1u;
    }
    uint32_t seq = h[1]; h[1] = seq + 1u;
    uint8_t *r = &g_rftape[RFTAPE_REC0 + (seq % RFTAPE_NREC) * RFTAPE_RECSZ];
    for(unsigned i=0;i<RFTAPE_RECSZ;i++) r[i]=0;            /* a stale payload must never read as data */
    r[0] = tag;
    *(uint32_t *)(void *)&r[36] = DWT_CYCCNT;
    /* ── THE WINDOW RULES, in one place, applied to EVERY record type ──────────────────────────
     *  0 key    freeze AT tx_on            — the setup, ending at the key
     *  1 voice  start at tx_on, freeze full — the first NREC after the key
     *  2 wrap   never freeze                — a rolling tail, ending wherever it is stopped
     *  3 unkey  freeze N records AFTER the un-key  — rf_tx_off writes 0x30 FIRST and drops the pins
     *                                                after, so ending AT the trigger shows none of it
     *  4 span   freeze N records AFTER tx_on       — the ring still holds what came before, so BOTH
     *                                                halves of the key are in one capture
     * A streaming ring never freezes: the host holds the history and the ring is only the FIFO. */
    if(!g_iocap_stream){
        if(g_rftape_mode == 1u){
            if(h[1] >= (uint32_t)RFTAPE_NREC) h[2]=1u;
        } else if(g_rftape_mode == 4u || g_rftape_mode == 3u){
            uint8_t arm = (g_rftape_mode == 4u) ? trig : untrig;
            if(arm && !g_rftape_untrig) g_rftape_untrig = RFTAPE_POSTUNKEY;
            if(g_rftape_untrig && --g_rftape_untrig == 0u) h[2]=1u;
        } else if(g_rftape_mode == 0u && trig){
            h[2]=1u;
        }
    }
    return r;
}

/* HPI frames, in stock's record format: 0x83 = MCU->SCT (payload len at [1]), and a plain length byte
 * at [0] = SCT->MCU. Both carry the raw frame from the sync onward, so iocap_decode renders our HPI
 * and stock's identically and a field-by-field diff is a set operation rather than a bespoke script. */
#define IOCAP_MAXTX  34u
#define IOCAP_MAXRX  35u
/* Same semantics as the stock capture's HPI filter: it can drop the CHAN_D voice flood so it does not evict the config
 * map from the ring — "field 0x01 with total length >= min". 0 = disabled, like stock's default of 0xFF. Both sides
 * must be able to filter identically, or a
 * diff of the two rings compares our flood against stock's filtered stream and calls it a difference. */
static uint8_t g_rftape_hpifilt = 0;
static int iocap_hpi_dropped(uint8_t field0, uint32_t total){
    return g_rftape_hpifilt && field0 == 0x01u && total >= (uint32_t)g_rftape_hpifilt;
}

/* MCU->SCT. Takes the frame in two segments because that is how sct_send_raw has it (a header on the stack and the
 * caller's field array); joining them first would put a 40-byte copy on every outbound frame. The record is identical
 * either way: tag 0x83, the length at [1], and the frame from [2], as the stock capture stores it. */
static void iocap_note_hpi_tx(const uint8_t *hdr, uint32_t nh, const uint8_t *pay, uint32_t np){
    if(!g_rftape_on) return;
    if(iocap_hpi_dropped(np ? pay[0] : 0u, nh + np)) return;  /* before claiming a slot, as stock */
    uint32_t _pm; __asm__ volatile("mrs %0, primask\n\tcpsid i" : "=r"(_pm) :: "memory");
    uint8_t *r = iocap_slot(0x83u, 0u, 0u);
    if(r){
        uint32_t tot = nh + np, n = tot > IOCAP_MAXTX ? IOCAP_MAXTX : tot;
        if(tot > IOCAP_MAXTX){ uint32_t *h=(uint32_t *)(void *)g_rftape; h[3]++; }  /* trunc, as stock */
        r[1] = (uint8_t)n;
        for(uint32_t i=0;i<n;i++)
            r[2+i] = (i < nh) ? hdr[i] : pay[i-nh];
    }
    __asm__ volatile("msr primask, %0" :: "r"(_pm) : "memory");
}
/* SCT->MCU. Tag = the true total length (sync 3 + len 2 + type 1 + len_lo payload = len_lo+6) and the frame from [1],
 * the layout of the stock capture. The length is computed from what was actually read, not from a remembered
 * constant: an off-by-one here silently loses the last byte of every frame. */
static void iocap_note_hpi_rx(uint8_t len_hi, uint8_t len_lo, uint8_t type,
                              const uint8_t *fld, uint32_t nf){
    if(!g_rftape_on) return;
    if(iocap_hpi_dropped(nf ? fld[0] : 0u, nf + 6u)) return;
    uint32_t tot = nf + 6u;
    uint32_t n = tot > IOCAP_MAXRX ? IOCAP_MAXRX : tot;
    uint32_t _pm; __asm__ volatile("mrs %0, primask\n\tcpsid i" : "=r"(_pm) :: "memory");
    uint8_t *r = iocap_slot((uint8_t)(n ? n : 1u), 0u, 0u);      /* tag = length, never 0 (0 = unwritten) */
    if(r){
        if(tot > IOCAP_MAXRX){ uint32_t *h=(uint32_t *)(void *)g_rftape; h[3]++; }
        uint8_t head[6] = {0x84u,0xA9u,0x61u,len_hi,len_lo,type};
        for(uint32_t i=0;i<n;i++) r[1+i] = (i < 6u) ? head[i] : fld[i-6u];
    }
    __asm__ volatile("msr primask, %0" :: "r"(_pm) : "memory");
}

/* ═══ THE REST OF STOCK'S RECORD SET ═══════════════════════════════════════════════════════════
 * GPIO edges and snapshots, the analog nodes and the RF anchor: same ring, same 40-byte record, same DWT stamp, same
 * sub-type numbers as the stock capture. With these a stock-vs-this-firmware comparison sees what drove the buses as
 * well as the bus traffic itself. */

/* 0x84 — a GPIO edge on one of the six whitelisted pins (stock's t_gpset / t_gprst).
 * Port id is the compact (base>>10)&0xff form: GPIOA 0x42, B 0x43, C 0x44, E 0x46.
 * Transitions only; suppressed re-assertions are counted, not silently dropped. Stock records every store, which on
 * stock is nearly every transition because its callers change a pin only when the state changes. This firmware's do
 * not: the TDMA slot gate re-asserts PE6 and PC4 every 30 ms and squelch_poll re-drives PA7/PE0 at 10 Hz, so recording
 * every call would put ~100 GPIO records/s into the 143-record ring, filling it in 1.4 s and evicting the AT1846S and
 * HPI records the tape exists to capture. A record per change matches what stock's stream effectively contains; the
 * re-assertion count (printed by `rf tape`) is the real behavioural difference. */
void iocap_gpio(uint32_t base, uint32_t mask, int set){
    if(!g_rftape_on) return;
    uint32_t pi = (base - 0x40010800u) / 0x400u;
    if(pi < 5u){
        uint16_t bit = (uint16_t)mask;
        uint16_t now = (uint16_t)(set ? bit : 0u);
        if((g_iocap_gpio_known[pi] & 1u) && ((g_iocap_gpio_state[pi] & bit) == now)){
            g_iocap_gpio_dup++;               /* same level as last recorded — a re-assert, not an edge */
            if(g_iocap_dup_port[pi] < 0xFFFFu) g_iocap_dup_port[pi]++;
            g_iocap_dup_mask[pi] = bit;
            return;
        }
        g_iocap_gpio_state[pi] = (uint16_t)((g_iocap_gpio_state[pi] & ~bit) | now);
        g_iocap_gpio_known[pi] |= 1u;
    }
    uint32_t _pm; __asm__ volatile("mrs %0, primask\n\tcpsid i" : "=r"(_pm) :: "memory");
    uint8_t *r = iocap_slot(0x84u, 0u, 0u);
    if(r){
        r[1] = (uint8_t)((base >> 10) & 0xFFu);
        r[2] = (uint8_t)(mask >> 8); r[3] = (uint8_t)mask;
        r[4] = (uint8_t)(set ? 1 : 0);
    }
    __asm__ volatile("msr primask, %0" :: "r"(_pm) : "memory");
}

/* 0x85 — the full GPIO configuration, one record per port: a state question, not a timing one ("which pins were even
 * outputs" is what an edge log cannot answer). Also fills g_gpio_snap, so `gpio snap` and the tape read one sampling of
 * the hardware rather than two that can disagree. */
void iocap_gpio_snapshot(void){
    uint32_t _pm; __asm__ volatile("mrs %0, primask\n\tcpsid i" : "=r"(_pm) :: "memory");
    for(int p = 0; p < 5; p++){
        uint32_t b = 0x40010800u + (uint32_t)p * 0x400u;
        uint32_t crl = REG(b+0x00u), crh = REG(b+0x04u), idr = REG(b+0x08u), odr = REG(b+0x0Cu);
        g_gpio_snap[p][0]=crl; g_gpio_snap[p][1]=crh; g_gpio_snap[p][2]=idr; g_gpio_snap[p][3]=odr;
        if(g_rftape_on){
            uint8_t *r = iocap_slot(0x85u, 0u, 0u);
            if(r){
                r[1] = (uint8_t)((b >> 10) & 0xFFu);
                *(uint32_t *)(void *)&r[4]  = crl;
                *(uint32_t *)(void *)&r[8]  = crh;
                *(uint32_t *)(void *)&r[12] = idr;
                *(uint32_t *)(void *)&r[16] = odr;
            }
        }
    }
    g_gpio_snapped = 1;
    __asm__ volatile("msr primask, %0" :: "r"(_pm) : "memory");
}

/* 0x87 — the analog nodes, read back from the hardware rather than from shadows: the TX-side variables nothing else
 * observes. DAC0 is the PA APC set-point, DAC1 the PA-bias regulator set-point, TIMER2_CH0 the 26 MHz reference
 * varactor. Each radio drives its own factory calibration here, so these differ radio to radio. */
void iocap_analog(void){
    if(!g_rftape_on) return;
    uint32_t _pm; __asm__ volatile("mrs %0, primask\n\tcpsid i" : "=r"(_pm) :: "memory");
    uint8_t *r = iocap_slot(0x87u, 0u, 0u);
    if(r){
        *(uint32_t *)(void *)&r[4]  = REG(0x40007408u) & 0xFFFu;   /* DAC0 DHR12R0 — PA APC       */
        *(uint32_t *)(void *)&r[8]  = REG(0x40007414u) & 0xFFFu;   /* DAC1 DHR12R1 — bias set-pt  */
        /* Raw addresses: TIMER2's defines live further down this file, after the trim tables. Same
         * base stock uses for the reference varactor — 0x40000400 (+0x34 CH0CV, +0x2C CAR). */
        *(uint32_t *)(void *)&r[12] = REG(0x40000434u) & 0xFFFFu;  /* TIMER2 CH0CV — varactor duty*/
        *(uint32_t *)(void *)&r[16] = REG(0x4000042Cu) & 0xFFFFu;  /* TIMER2 CAR   — its period   */
        *(uint32_t *)(void *)&r[20] = REG(0x40007400u);            /* DAC_CTL — are they enabled? */
        *(uint32_t *)(void *)&r[24] = REG(0x40000400u);            /* TIMER2 CTL0 — is it running?*/
        *(uint32_t *)(void *)&r[28] = REG(0x4002101Cu);            /* RCU APB1EN — are they clocked*/
    }
    __asm__ volatile("msr primask, %0" :: "r"(_pm) : "memory");
}

/* 0x8D — this firmware's RF anchor, deliberately not stock's 0x8A. Stock's 0x8A records the PTT press on PD0. This
 * firmware does not key from a PTT press, and on this hardware PD0 carries the SCT's RF_TIMING slot clock, so filing
 * the key edge as 0x8A would put it under a different physical signal. This is the PA edge (PE5), the one event
 * visible in both timebases: the MCU stamps DWT here and an IQ capture shows the carrier rise. GPIOD's IDR rides along,
 * so PD0's level is in the record and the two anchors can be related. */
void iocap_pa_edge(int on){
    if(!g_rftape_on) return;
    uint32_t _pm; __asm__ volatile("mrs %0, primask\n\tcpsid i" : "=r"(_pm) :: "memory");
    uint8_t *r = iocap_slot(0x8Du, 0u, 0u);
    if(r){
        r[1] = (uint8_t)(on ? 1 : 0);
        *(uint32_t *)(void *)&r[4] = REG(0x40011400u + 0x08u) & 0xFFFFu;   /* GPIOD IDR (PD0 = RF_TIMING) */
        *(uint32_t *)(void *)&r[8] = REG(0x40011800u + 0x0Cu) & 0xFFFFu;   /* GPIOE ODR (the RF control pins) */
    }
    __asm__ volatile("msr primask, %0" :: "r"(_pm) : "memory");
}

/* ═══ LIVE STREAMING ══════════════════════════════════════════════════════════════════════════
 * Why a stream and not a bigger ring: 143 records x 40 B is 5,720 B — 0.30 s at the 470 rec/s measured on stock idle,
 * 0.19 s at its 748 rec/s RX peak. A call is ~8 s: buffering one would take ~4,000 records = 160,000 B, on a part with
 * 96 KB of SRAM of which ~20 KB is free. Stock's capture streams for the same reason.
 *
 * The rules this obeys:
 *  · Drain off the hot path. A hook in interrupt context records; it never drains. Draining from the 1 kHz timer ISR
 *    preempts the USB driver and corrupts the stream (tens of thousands of resyncs when tried on stock). This runs from
 *    hpi_poll_gap() / io_rx_ready(), where evt_drain already runs.
 *  · Never block. The emitters run under PRIMASK, so blocking one is a hang, not a slowdown. If the CDC has no room the
 *    record stays queued and the next gap tries again.
 *  · Lag the writer. The writer claims a slot and fills it in several stores; reading within IOCAP_LAG records of the
 *    write cursor can splice half of one record onto another. Stock uses the same lag for the same reason.
 *  · Loss is counted, not silent. If the writer laps the reader the old records are gone; g_iocap_lost says how many,
 *    so a gap in sequence numbers is explained. */

static int iocap_emit_one(const uint8_t *r, uint32_t seq){
    static const char HEXD[] = "0123456789abcdef";
    if(usb_cdc_tx_space() < 100) return 0;         /* checked BEFORE any byte: the line cannot tear */
    char b[100]; int n = 0;
    b[n++]='#'; b[n++]='R'; b[n++]=' ';
    for(int i=7;i>=0;i--) b[n++]=HEXD[(seq >> (i*4)) & 0xFu];
    b[n++]=' ';
    for(unsigned k=0;k<RFTAPE_RECSZ;k++){ b[n++]=HEXD[r[k]>>4]; b[n++]=HEXD[r[k]&0xFu]; }
    b[n++]='\r'; b[n++]='\n';
    for(int i=0;i<n;i++) usb_cdc_putc_nb((uint8_t)b[i]);
    return 1;
}

void iocap_drain(void){
    if(!g_iocap_stream || !g_io_usb) return;
    uint32_t *h = (uint32_t *)(void *)g_rftape;
    if(h[0] != RFTAPE_MAGIC) return;
    uint32_t wr = h[1];
    if((uint32_t)(wr - g_iocap_rd) > RFTAPE_NREC){         /* lapped — those records no longer exist */
        g_iocap_lost += (uint32_t)(wr - g_iocap_rd) - RFTAPE_NREC;
        g_iocap_rd = wr - RFTAPE_NREC;
    }
    int budget = 4;                                        /* bounded: a keepalive must stay short  */
    while(budget-- > 0 && (uint32_t)(wr - g_iocap_rd) > IOCAP_LAG){
        const uint8_t *r = &g_rftape[RFTAPE_REC0 + (g_iocap_rd % RFTAPE_NREC) * RFTAPE_RECSZ];
        if(!iocap_emit_one(r, g_iocap_rd)) break;          /* no room: leave it, try the next gap   */
        g_iocap_rd++;
    }
}

static void rf_tape_note(uint8_t tag, uint8_t reg, uint16_t val){
    if(!g_rftape_on) return;
    if(tag==RFTAG_RD && g_rftape_rdfilt){
        uint8_t r = reg & 0x7Fu;
        if(r==0x1Cu || r==0x21u || r==0x0Du) return;
    }
    uint32_t _pm; __asm__ volatile("mrs %0, primask\n\tcpsid i" : "=r"(_pm) :: "memory");
    uint32_t *h = (uint32_t *)(void *)g_rftape;
    if(h[0]==RFTAPE_MAGIC && !h[2]){
        uint8_t trig = (uint8_t)(tag==RFTAG_WR && (reg & 0x7Fu)==0x30u && (val & 0x0040u));
        /* Mode 3 (unkey): record from arm and freeze on the 0x30 write that clears tx_on — the falling-edge mirror of
         * the key trigger. Mode wrap cannot answer this: after a call the idle poll (0x30 + 0x0d every 100 ms) refills
         * 143 records in ~7 s, so the un-key is evicted before the tape is stopped. A trigger does not depend on how
         * soon the tape is stopped. */
        uint8_t untrig = (uint8_t)(tag==RFTAG_WR && (reg & 0x7Fu)==0x30u && !(val & 0x0040u));
        uint8_t *r = iocap_slot(tag, trig, untrig);     /* ONE claim path — see iocap_slot */
        if(r){ r[1]=reg; r[2]=(uint8_t)(val>>8); r[3]=(uint8_t)val; }
    }
    __asm__ volatile("msr primask, %0" :: "r"(_pm) : "memory");
}

/* Every call site uses at1846_write(); at1846_write_at() is the implementation. */
static void at1846_write_at(uint8_t reg, uint16_t val);
#define at1846_write(r,v) at1846_write_at((r),(v))

/* The GPS receiver's power is AT1846S reg 0x1F GPIO2 = bits 5:4, the stock mechanism: stock keeps one shadow of 0x1F,
 * sets (shadow & 0xffcf) | (on ? 0x30 : 0x20) from the codeplug GPS setting, and writes the register. Stock 0x1F words
 * captured from radios with GPS off (0x5AE2 / 0x9AE2 / 0x9AA2 / 0x9AE3 ...) carry 0x20, so replaying them as-is keeps
 * the AT6558 unpowered (PA3 low, no UART interrupts). The bits are applied here, at the one write every 0x1F word
 * passes through (band path, init + audio tables, `rf w`), so no writer can drop them — the reason stock keeps them in
 * its one shadow. g_gps_on is the menu's GPS setting (SET_GPS, default On); g_rf1f_last is the last word a caller asked
 * for, so re-applying the setting re-sends exactly that word (rf_gps_power_apply).
 * Deliberate difference: stock also stops USART1 when GPS is off. This firmware leaves it listening — with the module
 * unpowered it receives nothing, and `gps` then reports the vector silent, which is the truth. */
static uint8_t  g_gps_on    = 1u;        /* SET_GPS: 1 = AT6558 powered (0x30), 0 = off (0x20) */
static uint16_t g_rf1f_last = 0x5AE2u;   /* the last 0x1F word a caller wrote, BEFORE the GPS bits */
static uint16_t at1846_wire_val(uint8_t reg, uint16_t val){
    if((reg & 0x7Fu) != 0x1Fu) return val;
    return (uint16_t)((val & (uint16_t)~0x30u) | (g_gps_on ? 0x30u : 0x20u));
}
/* The register bank the next write lands on. 0x7F = 1 maps 0x00-0x3F onto bank 1 (the TX biquads rf_ana_wide_profile
 * writes as 0x07..0x12, incl. 0x0A). The shadow models bank-0 registers only (F_PABIAS = bank-0 0x0A), so a bank-1
 * write must not be recorded there: `hw` would show a biquad coefficient as the PA bias, and a staged PA_BIAS equal to
 * it would be cleared unsent. */
static uint8_t  g_rf_bank = 0u;
static void at1846_write_at(uint8_t reg, uint16_t val){
    if((reg & 0x7Fu) == 0x7Fu) g_rf_bank = (uint8_t)(val & 1u);
    if((reg & 0x7Fu) == 0x1Fu && !g_rf_bank) g_rf1f_last = val;
    val = at1846_wire_val(reg, val);      /* the GPS power bits ride on every 0x1F write */
    rf_tape_note(RFTAG_WR, reg, val);
    rf_ensure();
    /* Interrupts are masked across the whole 3-wire write. A mid-bit-bang ISR corrupts the SCL/SDA timing, and under
     * the preemptive kernel the SysTick ISR (usb_cdc_poll every 1 ms) can land between any two bits. A corrupted read
     * is loud (0xffff); a corrupted write is silent — the RFIC latches a wrong value and nothing reports it. Every RF
     * parameter goes through here: freq 0x29/0x2A, deviation 0x59, PA bias 0x0A, band path 0x1F, VCO cal 0x27. PRIMASK
     * is saved and restored (not bare cpsid/cpsie) so this nests inside an already-masked caller. */
    uint32_t _pm; __asm__ volatile("mrs %0, primask\n\tcpsid i" : "=r"(_pm) :: "memory");
    RFB_BRR = RF_SCL; RFB_BRR = RF_EN;             /* assert EN low */
    rf_byte(reg & 0x7F); rf_byte(val>>8); rf_byte(val&0xFF);
    RFB_BSRR = RF_EN; RFB_BRR = RF_SDA;            /* deassert, SDA idle */
    __asm__ volatile("msr primask, %0" :: "r"(_pm) : "memory");
    /* Every RFIC write feeds the engine's shadow. g_hw[] models four AT1846S registers (F_FREQ 0x29/0x2A, F_SQUELCH
     * 0x49, F_PABIAS 0x0A, F_TXON 0x30), and this function has well over a hundred call sites across rf, voice, audio,
     * misc and engine. Recording every write here means the shadow cannot hold a value the chip does not. A stale
     * shadow is dangerous: F_TXON holding the idle 0x4026 while rf_tx_carrier had keyed the PA directly, re-sent by an
     * invalidation, un-keys the transmitter mid-key while the firmware reports a clean key.
     * Note: this does not make the RFIC auto-converge — hw_shadow_invalidate stays SCT-only. An RFIC re-send is not
     * free (0x30 is a keying register); the point here is that the shadow is true. */
    if(!g_rf_bank) hw_rfic_observe(reg & 0x7F, val);   /* bank-0 registers only (see g_rf_bank) */
}
/* The keyed hop's tx_on drop + raise go out back to back on a fast fixed clock: at1846_pulse30().
 * The click a keyed retune puts into the transmitter's own microphone audio grows with the time tx_on is off. Measured
 * relative click level (both directions, n=2 each, control first and last): about 0 dB with one ordinary register
 * write between drop and raise (~12-17 us: three DWT-timed phases a bit), about -10 dB with this pair; reception at
 * the far end unchanged on UHF, VHF and a two-band channel. The two 0x30 words are clocked with fixed 4-cycle phases
 * (33 ns at 120 MHz against the chip's 10 ns minima, datasheet v0.3 Table 2; every other write keeps the 7-cycle DWT
 * phase) inside one masked section, so nothing can stretch the gap: about 4-5 us off.
 * The tape gets both words first (as an ordinary write notes before it sends) and the shadow the word the register
 * ends on. Note: the two tape stamps are the notes' times (about 1 us apart, ahead of the bus), so the tape cannot
 * measure this gap.
 * R-R2: a deliberate deviation (stock never retunes a keyed transmitter); purpose and gain measured above; the way back
 * is two at1846_write calls. Pinned by check_fh_timing rule 22 (the pair, the mask, nothing between the words). */
#define RF_NOP4() __asm__ volatile("nop\n\tnop\n\tnop\n\tnop")
static inline __attribute__((always_inline)) void at1846_word_fast(uint32_t w){   /* 24 bits MSB first; IRQs masked, SDA an output */
    RFB_BRR = RF_SCL; RFB_BRR = RF_EN; RF_NOP4();
    for(int i = 0; i < 24; i++){
        if(w & 0x800000u) RFB_BSRR = RF_SDA; else RFB_BRR = RF_SDA;
        w <<= 1; RF_NOP4();
        RFB_BSRR = RF_SCL; RF_NOP4();
        RFB_BRR  = RF_SCL; RF_NOP4();
    }
    RFB_BSRR = RF_EN; RFB_BRR = RF_SDA;
}
static void at1846_pulse30(uint16_t off, uint16_t on){
    rf_tape_note(RFTAG_WR, 0x30, off); rf_tape_note(RFTAG_WR, 0x30, on);
    rf_ensure();
    uint32_t _pm; __asm__ volatile("mrs %0, primask\n\tcpsid i" : "=r"(_pm) :: "memory");
    rf_sda_out();
    at1846_word_fast(0x300000u | off); RF_NOP4(); at1846_word_fast(0x300000u | on);   /* drop + raise: nothing between */
    __asm__ volatile("msr primask, %0" :: "r"(_pm) : "memory");
    if(!g_rf_bank) hw_rfic_observe(0x30, on);
}
static uint16_t at1846_read(uint8_t reg){
    rf_ensure();
    /* Interrupts masked around the whole 3-wire transaction: a mid-bit-bang ISR corrupts SCL/SDA timing and yields
     * 0xffff even on a live chip. PRIMASK is saved and restored (a bare cpsie would re-enable interrupts inside an
     * already-masked caller's critical section). */
    uint32_t _pm; __asm__ volatile("mrs %0, primask\n\tcpsid i" : "=r"(_pm) :: "memory");
    RFB_BRR = RF_SCL; RFB_BRR = RF_EN;
    rf_byte(reg | 0x80);
    uint16_t v = rf_in16();
    RFB_BSRR = RF_EN; RFB_BRR = RF_SDA;
    __asm__ volatile("msr primask, %0" :: "r"(_pm) : "memory");
    /* The note is taken after the read so it logs the value as well as the register (a hook on stock's read primitive
     * sees only the argument). The values matter: during voice this firmware's TX makes no AT1846S writes between
     * key-on and key-off but polls reg 0x30 about 112 times per call, so a mid-call RFIC divergence (PLL, mode,
     * status) shows in these values and nowhere else. */
    rf_tape_note(RFTAG_RD, reg, v);
    return v;
}
/* ===== AT1846S write VALIDATION =========================================================
 * The write path (at1846_write) puts the same waveform on the bus as stock's register write: clear SCL, clear EN,
 * bit-bang reg&0x7F/hi/lo, set EN, clear SDA. A plain write is therefore validated by construction. What this adds is
 * optional readback verification for the registers whose read returns the written control word.
 *
 * Not every AT1846S register can be verified by readback (bench-measured):
 *   - 0x29/0x2A  freq latches: WRITE-ONLY. A read returns a fixed internal PLL value (0x265f/0x39f4) whatever was
 *                written, so 0x29 looks "stuck". Verify by construction only. (Neighbour reg 0x28 does read back.)
 *   - 0x30       rx/tx/pll STATUS bits mixed with control -> readback != written word.
 *   - 0x0D 0x1B 0x1C  pure status (PLL-lock / RSSI / flags).
 *   - 0x13       config bits take but the low byte reads back status.
 *   - 0x28 0x44  high nibble reserved/RO (write 0xABCD -> read 0x2BCD).
 * A validated write therefore needs a per-register descriptor, not a blanket read-compare. */
static int at1846_writeonly(uint8_t reg){
    switch(reg){ case 0x29: case 0x2A: case 0x30: case 0x0D: case 0x1B: case 0x1C: return 1; }
    return 0;
}
static uint16_t at1846_ro_mask(uint8_t reg){   /* bits that read back != written (ignore in compare) */
    switch(reg){
        case 0x28: case 0x44: return 0xF000u;  /* high nibble reserved/RO (write 0xABCD -> read 0x2BCD) */
        case 0x13: return 0x00FFu;             /* DSP: low byte reads back status */
        case 0x27: return 0x0800u;             /* VCO-cal: bit11 is REWRITTEN by the chip_cal_en VCO cal engine
                                                * (seed 0x6CA4, cal runs, reg reads 0x64A4). Not a failed write:
                                                * PLL lock (0x0D bit15) proves the cal took. */
    }
    return 0x0000u;
}
/* Validated write. Emits the same wire waveform as at1846_write(), then (for verifiable registers) reads back and
 * compares under the RO mask. Returns 1 = verified OK (or write-only: validated by construction), 0 = readback
 * MISMATCH. Optional *rb_out = the raw readback (0xFFFF for write-only).
 * The readback adds bus traffic: use it on init/config, not in a replay path whose inter-write timing must match stock.
 * The chokepoint records its own failures (counters below, fault E_RF_WRITE), so no caller can forget (R-C2).
 * Scope: this is not the chokepoint every AT1846S write passes through — that is the unverified at1846_write(). The
 * call sites of at1846_write_v() are the reg 0x05 write in rf_tune_run and `rf wv`; every mismatch is a fault. */
static uint32_t g_rf_wr_bad   = 0u;   /* AT1846S writes that did not read back (RO bits masked) */
static uint32_t g_rf_wr_ver   = 0u;   /* AT1846S writes actually VERIFIED (denominator for the above) */
static int at1846_write_v(uint8_t reg, uint16_t val, uint16_t *rb_out){
    at1846_write(reg, val);
    val = at1846_wire_val(reg, val);      /* compare against what went on the wire (GPS bits on 0x1F) */
    if(at1846_writeonly(reg)){ if(rb_out) *rb_out = 0xFFFFu; return 1; }
    uint16_t rb = at1846_read(reg);
    if(rb_out) *rb_out = rb;
    g_rf_wr_ver++;
    if(((rb ^ val) & (uint16_t)~at1846_ro_mask(reg)) == 0) return 1;
    g_rf_wr_bad++;
    /* a = which register; b/ec = what the chip ACTUALLY holds (the written value is in the source) */
    fault_note(E_RF_WRITE, reg, (uint8_t)(rb >> 8), (uint8_t)rb);
    return 0;
}
/* Hard PA-on deadline. A cap on the timed hold alone does not bound key-down: on the dPMR path the PA is keyed during
 * the CALL_START setup that precedes the hold, so real key-down = setup + hold (measured ~13 s for an 8 s request).
 * So the time the PA is ON is bounded, independently of which grammar is running:
 *   armed   in dac0_apc on the 0 -> non-zero edge (the single owner of the PA drive; arming in rf_tx_carrier would
 *           miss the dPMR path)
 *   cleared in rf_tx_off / the dPMR un-key
 *   checked in rf_msdelay, the one chokepoint every path passes through, setup included (a hold-loop check would miss
 *           the dPMR setup).
 * Warning: do not arm this on APC/PA writes. The TDMA slot gate re-asserts dac0_apc() every 30 ms, so a write-triggered
 * deadline would reset every slot and never fire; the keyed-state transition is the only correct trigger.
 * Re-entrancy: g_keydown_killing stops a delay inside rf_tx_off from recursing back in here. */
static uint32_t g_keydown_t0 = 0u;
/* `rf keydown`: an opt-in, experiment-scoped PA-on guard. It defaults to the interlock (PA_HOT_MAX_MS), so out of the
 * box it never ends a transmission earlier than the one hard limit does (R-B2). Lower it deliberately for a test that
 * wants a short ceiling;
 * nothing lowers it for you. Same wrap-safe clock as the interlock (g_pa_hot_ms). */
static uint32_t g_keydown_max_ms = PA_HOT_MAX_MS;
static uint32_t g_keydown_trips = 0u;
static uint8_t  g_keydown_armed = 0u;
static uint8_t  g_keydown_killing = 0u;
static uint8_t  g_keydown_tripped = 0u;      /* latched for hw_tot_check so the grammar aborts too */
static volatile uint32_t g_tx_off_gen = 0u;  /* bumped by every rf_tx_off(): a key that saw it move was tripped */
static uint32_t g_key_aborted = 0u;          /* keys abandoned because a trip landed inside rf_tx_carrier */
static void rf_tx_off(void);                 /* fwd — defined with the TX keying below */
static void keydown_check(void){
    if(g_keydown_killing) return;
    /* The runaway interlock fired (io.inc.c pa_supervisor_tick): it dropped PE5/PE6/DAC0 from the ISR. Finish the
     * un-key here (tx_on off, 0x30 back to RX, band word, LED), whatever the settable cap is armed at. */
    if(g_pa_tripped && g_tx_active){
        g_keydown_killing = 1u; g_keydown_armed = 0u;
        rf_tx_off();
        g_keydown_killing = 0u;
        g_keydown_tripped = 1u;   /* the loops' own abort (hw_tot_check, the FM/DMR sustain): without
                                   * it they keep pumping SCT voice into the un-keyed transmitter for the rest of
                                   * their run */
        puts_("\n  ** PA RUNAWAY INTERLOCK — key ended, PA forced OFF **\n");
        return;
    }
    if(!g_keydown_armed) return;
    /* Compared in milliseconds of PA-on time: g_pa_hot_ms is incremented once per SysTick millisecond while PE5 is HIGH
     * (io.inc.c pa_supervisor_tick), so it cannot wrap in any realistic key (uint32 ms = 49 days) and needs no
     * subtraction. Do not go back to DWT cycles: DWT_CYCCNT wraps every 2^32/120e6 = 35.79 s, and
     * max_ms * CYCLES_PER_MS (120000) overflows uint32 above 35,791 ms — a 38 s cap became ~2.2 s.
     * Both PA guards share this one clock: this settable cap, and PA_HOT_MAX_MS (= MP_PA_INTERLOCK_S), which is both
     * its default and the backstop. */
    if(g_pa_hot_ms < g_keydown_max_ms) return;
    g_keydown_killing = 1u; g_keydown_armed = 0u;
    g_keydown_trips++;
    rf_tx_off();                             /* full un-key: APC 0, PE5 off, PB9 down, 0x30 back to RX */
    g_keydown_killing = 0u;
    /* Set after the un-key, as the interlock branch above does: set before it, a PD0 slot rise in the window runs the
     * slot gate's dac0_apc, which re-arms the cap and clears g_keydown_tripped, and the loops never see the trip. */
    g_keydown_tripped = 1u;
    puts_("\n  ** KEY-DOWN CAP TRIPPED — PA forced OFF **\n");
}
static void rf_msdelay(uint32_t ms){                    /* accurate ms delay on the DWT cycle counter. CYCCNT counts
    * real CPU cycles, so the wait is immune to preemption: rf_msdelay(2500) is 2.5 s of real time (a NOP-count loop
    * stretches ~8x under the RTOS when another thread spins on g_bus). Every stock-derived settle that uses it (SCT
    * reset, RF settle, the DMR vocoder load) depends on that. */
    DWT_DEMCR |= DEMCR_TRCENA; DWT_CTRL |= DWT_CYCCNTENA;  /* TRCENA + CYCCNTENA (idempotent; regs in mon.h) */
    /* USB CDC is serviced about once per ms so long delays (sct_boot's ~4-5 s HPI bit-bang, the 2500 ms vocoder load)
     * do not starve the CDC stack and make the host drop the endpoint. g_io_usb guards the early-boot rf_poweron polls
     * that run before usb_cdc_init.
     * One deadline for the whole delay, with the poll scheduled inside it rather than added to it. Do not wait a full
     * millisecond after each poll: usb_cdc_poll() itself costs ~1 ms with a console attached, so rf_msdelay(N) would
     * deliver ~2N ms and every stock-derived timing would run at about double its captured value (measured: a nominal
     * 110 ms pre-key step took 219 ms). */
    /* Clamped to 35 s: ms*CYCLES_PER_MS wraps above 2^32/120000 = 35,791 ms and DWT_CYCCNT itself wraps at 35.79 s, so
     * a longer request would silently become a near-zero delay. Every current caller passes a few seconds at most. */
    if(ms > 35000u) ms = 35000u;
    uint32_t t0 = DWT_CYCCNT, total = ms * CYCLES_PER_MS, last = t0;
    while((uint32_t)(DWT_CYCCNT - t0) < total){
        /* The USB peripheral is interrupt-serviced; this poll is a console convenience, not the pump (see
         * hpi_poll_gap). */
        if(g_io_usb && (uint32_t)(DWT_CYCCNT - last) >= CYCLES_PER_MS){
            usb_cdc_poll(); last = DWT_CYCCNT;
            /* The watchdog is fed here too. The DMR TX slot loop kicks it (engine.inc.c), but the arm does not, and
             * the arm is where a cold key spends its time: the full g_dmr_canon walk is a long chain of sends
             * separated by rf_msdelay() settles. A cold first key (e.g. after a flash) can otherwise trip the IWDG
             * at ~17.5 s before the slot loop is entered; the reset leaves no TX record and returns g_cur_khz to the
             * boot default, so the failure is invisible and puts the next key out of band.
             * This is a liveness signal, not a bypass: the delay is deadline-bounded by DWT (and clamped above), so
             * reaching here means the foreground is in an intended, bounded wait. */
            wdt_kick();
        }
        keydown_check();                    /* hard PA-on deadline — see keydown_check() */
    }
}
static void rf_cfg_out(uint32_t port,uint32_t pin){     /* push-pull 50MHz output */
    uint32_t base=0x40010800u+port*0x400u;
    volatile uint32_t*cr=(volatile uint32_t*)(base+((pin<8)?0:4)); uint32_t sh=(pin&7)*4;
    uint32_t pm = mon_irq_save();                    /* a shared CR word: masked RMW (the cfg_out shape) */
    *cr=(*cr&~(0xFu<<sh))|(0x3u<<sh);
    mon_irq_restore(pm);
}
/* The stock RF/baseband power-up: assert the two static enables PA8+PC6, park the SCT HPI idle lines, pulse the PD6
 * reset, honour the settle delays, then poll the AT1846S device ID (reg0 == 0x1846) like stock (up to 200x @ 5 ms). */
static uint32_t g_vco_cal_khz;   /* fwd — defined with rf_tune below */
static uint8_t  g_bfh_live;      /* fwd — mode_dmr.inc.c (included later): 1 = the burst engine owns the frequency */
/* The rails half of the power-up: clocks, pins, rails, PD6 HIGH, 100 ms settle, and no SCT reset pulse. Stock powers
 * up once and pulses PD6 once, so boot and audio_boot_seq take the rails here and leave the one pulse to
 * sct_reset_stock(). rf_poweron() (rails + its own pulse) serves its other callers. */
/* The Bluetooth module's power (PA1) as last driven by bt.inc.c's bt_pwr(); 0 = off (boot). Defined here because
 * rf_rails_on below must re-assert it and bt.inc.c is included later in the TU. */
static uint8_t g_bt_pwr;
static void rf_rails_on(void){
    RCU_APB2EN |= (1u<<0)|(1u<<2)|(1u<<3)|(1u<<4)|(1u<<5); /* AFIO + GPIOA/B/C/D clocks (stock: AFEN first) */
    REG(0x40010004u) = (REG(0x40010004u) & ~0x07000000u) | 0x04000000u; /* SWJ_CFG=100 (full disable) like stock -> frees PB3/PB4 */
    rf_cfg_out(0,8);                                   /* PA8 enable */
    rf_cfg_out(2,6); rf_cfg_out(2,7); rf_cfg_out(2,12); /* PC6 enable, PC7/PC12 */
    rf_cfg_out(3,1); rf_cfg_out(3,2); rf_cfg_out(3,3); rf_cfg_out(3,4); rf_cfg_out(3,6); rf_cfg_out(3,7);
    /* Stock board init holds these output-PP LOW before the RF probe.
     * PA1 = the Bluetooth module power (stock raises it before the BT AT init and drops it after); LOW = BT off. It is
     * not an audio LDO enable: no audio LDO enable GPIO exists. PC13 = analog/unused; driving it LOW is harmless.
     * PB6/PB7 = the I2C bus (RDA/accelerometer) and the USART0 console remap; stock parks them low before RF. (GPS is
     * USART1 on PA2/PA3, io.inc.c UARTS.) */
    /* PA1 is written from g_bt_pwr (bt.inc.c owns it): rf_rails_on also runs on `rf full` / rf_poweron, and a hard LOW
     * here would cut a powered Bluetooth module behind its driver's back. */
    rf_cfg_out(0,1);  REG(g_bt_pwr ? 0x40010810u : 0x40010814u)=(1u<<1);   /* PA1 = out PP, BT power (LOW = off) */
    rf_cfg_out(2,13); REG(0x40011014u)=(1u<<13);       /* PC13 = out PP, LOW  (analog/unused — harmless) */
    rf_cfg_out(1,6);  rf_cfg_out(1,7); REG(0x40010c14u)=(1u<<6)|(1u<<7); /* PB6/PB7 = out PP, LOW (parked, as stock) */
    /* Stock order: PA8 HIGH, PD2/3/4 HIGH, PD1/PD7 LOW, PC12/PC7 LOW, PC6 HIGH, delay, assert PD6 LOW + delay, release
     * PD6 HIGH. This sets PD6 HIGH with the idle lines; the end state (PD6 HIGH = SCT running) matches stock, and
     * sct_reset_stock re-runs the exact pulse, so the ordering difference (PD6 HIGH before vs after the 100 ms settle)
     * is harmless.
     * PD6 is ACTIVE-LOW (LOW = reset asserted, HIGH = released): PD6 reads HIGH while the SCT is running. Leaving it
     * LOW holds the SCT in reset and the AT1846S never wakes. */
    REG(0x40010810u)=(1u<<8);                           /* PA8 = HIGH  (GPIOA BSRR) */
    REG(0x40011410u)=(1u<<2)|(1u<<3)|(1u<<4)|(1u<<6);   /* PD2,3,4 = HIGH (HPI idle) + PD6 HIGH (SCT reset released) */
    REG(0x40011414u)=(1u<<1)|(1u<<7);                   /* PD1,PD7 = LOW */
    REG(0x40011014u)=(1u<<12)|(1u<<7);                  /* PC12,PC7 = LOW (GPIOC BRR) */
    REG(0x40011010u)=(1u<<6);                           /* PC6 = HIGH  (GPIOC BSRR) */
    rf_msdelay(100);                                    /* rail settles, PD6 high (SCT out of reset) */
    g_rf_ready=0;                                       /* force the bus to re-init */
}
static void rf_poweron(void){
    g_vco_cal_khz = 0u;   /* the chip is about to be reset — any cached VCO cal is void */
    rf_rails_on();
    sct_new_lifetime("rf poweron");                     /* this IS an SCT reset — record it (sct.inc.c) */
    REG(0x40011414u)=(1u<<6);                           /* PD6 = LOW: assert SCT reset (active-low) */
    rf_msdelay(100);
    REG(0x40011410u)=(1u<<6);                           /* PD6 = HIGH: release SCT reset -> LEFT HIGH (matches alive capture) */
    rf_msdelay(500);
    g_rf_ready=0;                                       /* force the bus to re-init */
}
/* ================= AT1846S REGISTER MAP (quick reference) =================================
 * Sources: AT1846S datasheet v0.3 + Programming Guide v1.4, the stock init, the OpenGD77 reference, and bench
 * readback. Access: 24-bit writes [r/w | 7-bit addr | 16-bit data]. Regs >0x7F need a bank switch: write
 * 0x7F=0x0001, access (addr-0x80), then 0x7F=0x0000. "def" = datasheet default value.
 *
 *  REG   NAME / FUNCTION                                          notes (RO = not readback-verifiable)
 *  0x00  DEVID              chip id, RO = 0x1846                   liveness check
 *  0x01  chip config/ver    def 0x003F
 *  0x03  xtal/ref config    def 0x2B51
 *  0x04  CLK_MODE           clk_mode[0]; def 0x0FD1               (we write 0x0FD0)
 *  0x05  BAND/FILTER SEL    sub-band filter: 0x8763/0x8643/0x8543 by sub-band (rf_band05)
 *  0x0A  PABIAS / RX-PGA    pabias_voltage[5:0] TX; RX PGA/bias; def 0x7C20  (RX uses 0x43A0/0x4380)
 *  0x0D  PLL_LOCK           bit15 pll_lock_det_flag = LOCKED       RO STATUS (rf_pll_locked)
 *  0x0F  config flag        AT1846N only (0x8C24); see g_rf_init_1846n_only
 *  0x13  DSP config         config bits take; low byte + bit8 = RO status (mask 0x00FF)
 *  0x15  DSP                def 0x1100
 *  0x1B  RSSI               high byte = RX signal level            RO STATUS (the SIG meter)
 *  0x1C  CTCSS/flags        carrier/CTCSS detect flags             RO STATUS
 *  0x1F  BAND-MUX / GPIO    band-select GPIOs; bits 5:4 = GPS power (GPIO2); RX=0x9AE2
 *  0x24  AGC?               def 0x0001
 *  0x27  VCO CAL            VCO band/gain cal (UNDOCUMENTED). Seed 0x74A4/0x7CA4/0x6CA4 then the
 *                           chip_cal_en pulse (0x30) runs the cal and REWRITES bit 0x0800 -> reads
 *                           0x64A4. NOT a failed write; PLL-lock proves it. (ro_mask 0x0800)
 *  0x29  FREQ_HI            freq<29:16> = kHz*16 high              WRITE-ONLY latch (readback = PLL state)
 *  0x2A  FREQ_LO            freq<15:0>  = kHz*16 low; def 0x3A84   WRITE-ONLY latch
 *  0x30  MAIN_CTL           rx_on[5] tx_on[6] chip_cal_en[1] pdn_reg[?] mute xtal_mode[14]; def 0x0000
 *                           mixes control + RO status bits -> readback != written (write-only for verify)
 *  0x31  init               0x0031
 *  0x32  AGC                def 0x7497
 *  0x3A  CTCSS/flags cfg    def 0x40C3
 *  0x41-0x49  AGC / filter / squelch config     (0x41 def 0x4006; 0x44 below)
 *  0x44  TX GAIN            internal TX gain (analog: rf_ana_tx_gain44); high nibble RO (mask 0xF000); def 0x00FF
 *  0x4E  AGC                def 0x20C2
 *  0x4F 0x53 0x54 0x55 0x57 0x58 0x5A 0x63   AGC / DSP / filter config (stock init constants)
 *  0x59  TX DEVIATION       from NAND cal (rf_tx_dev59)
 *  0x67-0x76  DTMF detection coefficients (decoded at g_rf_coef868); 0x77-0x79 stock init constants
 *  0x7F  BANK SELECT        1 = access regs >0x7F, 0 = normal bank
 * ==========================================================================================
 * Stock AT1846S wake + init sequence. Datasheet Deep-Sleep: 30H[2]=pdn_reg must be written 1 to leave power-down; a
 * sleeping chip still accepts the exit-sleep write. The interspersed 0x30 writes + 0x27 triple are the VCO calibration
 * sequence (chip_cal_en pulse -> VCO band/gain measure -> 0x27 result). */
/* The table is the D878's own init (the radios are D878s): the reset preamble, then the full init.
 * Registers 0x67-0x76 differ from the 868 image: the D878 writes zero to all of them except 0x6A = 0x0410, and uses
 * 0x77 = 0x2284 where the 868 uses 0x2264. The D878's init is the only writer of 0x67 and 0x77 in its image, so these
 * are the only values a D878 ever puts there. Everything else matches the 868 byte for byte.
 * `{0x31,0x0031}`: register and value are both 0x31 (confirmed in the disassembly; a decompiler shows a one-argument
 * call).
 * The delay is per-entry data, because stock's schedule is not a function of the register: 100 ms after the
 * 0x30=0x0001 reset (stock delays 50 twice), none after 0x30=0x0004, 5 ms after 0x27=0x74A4, and none after the final
 * 0x30=0x70A6 (stock goes straight on to the next init step). */
/* ══ CAPTURE-REPLAY TABLE — READ BEFORE TRUSTING ═══════════════════════════════════════════════
 *   SOURCE  : D878 stock image, extracted by tools/check_rf_init.py
 *   DEVICE  : AT1846S
 *   DECODED : PROVEN as a set — diffed against the stock D878 image on every build
 *   BAND/UNIT: D878-derived; per-band values handled by rf_band05/rf_tune
 *   GATE    : check_rf_init.py, an order-only prerequisite of make
 * Replayed verbatim. An entry not marked PROVEN has never been decoded, and a wrong one silently disables a whole
 * path. Do not delete "redundant" repeats: stock's own repeats are deliberate (R-S2). */
static const uint16_t g_rf_init[][3] = {   /* reg, value, post-write delay in ms */
    /* --- reset preamble (after polling reg0 for 0x1846) --- */
    {0x30,0x0001,100},{0x30,0x0004,  0},{0x0A,0x43A5,  0},{0x04,0x0FD0,  0},
    /* --- main init: the stock D878 sequence --- */
    {0x0A,0x4380,  0},{0x0F,0x8C24,  0},                /* 0x0F: AT1846N ONLY — see g_rf_init_1846n_only */
    {0x1F,0x5AE2,  0},{0x31,0x0031,  0},{0x41,0x470F,  0},{0x42,0x1036,  0},{0x43,0x00A9,  0},
    {0x45,0x100F,  0},{0x47,0x7F2F,  0},{0x4F,0x2C62,  0},{0x53,0x0094,  0},{0x54,0x2A18,  0},{0x55,0x0081,  0},
    {0x57,0x1C00,  0},{0x58,0x840D,  0},{0x59,0x0C50,  0},{0x5A,0x0CDD,  0},{0x63,0x3FFF,  0},
    {0x30,0x40A4, 50},{0x30,0x40A6,100},{0x30,0x4006, 50},
    {0x27,0x74A4,  5},{0x27,0x7CA4,  0},{0x27,0x6CA4,  0},
    /* 0x67-0x76: ZERO on the D878 (0x6A is the sole exception). The 868's bank is NOT loaded here. */
    {0x67,0x0000,  0},{0x68,0x0000,  0},{0x69,0x0000,  0},{0x6A,0x0410,  0},{0x6B,0x0000,  0},{0x6C,0x0000,  0},
    {0x6D,0x0000,  0},{0x6E,0x0000,  0},{0x6F,0x0000,  0},{0x70,0x0000,  0},{0x71,0x0000,  0},{0x72,0x0000,  0},
    {0x73,0x0000,  0},{0x74,0x0000,  0},{0x75,0x0000,  0},{0x76,0x0000,  0},
    {0x77,0x2284,  0},{0x78,0xD984,  0},{0x79,0x1E3C,  0},
    {0x30,0x7006, 50},{0x30,0x70A6,  0},
};
/* The 868's coefficient bank, kept only so the D878-vs-868 comparison can be made within one session: `rf coef 868`
 * re-writes it live instead of needing two flashes. Never written at init. A within-session toggle matters because
 * failure rates drift across a session, which makes a cross-flash A/B unreliable. */
/* ══ CAPTURE-REPLAY TABLE — DECODED ═══════════════════════════════════════════════════════════
 *   SOURCE  : the 868 stock image
 *   DEVICE  : AT1846S
 *   DECODED : FULL for 16 of 17 — these are the DTMF TONE-DETECTION COEFFICIENTS, not a filter bank.
 *   BAND/UNIT: crystal-dependent (the datasheet quotes its defaults "for 12.8MHz and 25.6MHz"), NOT
 *              per-unit and NOT band-dependent.
 *   GATE    : check_rf_init.py diffs the SHIPPED D878 bank against the stock image; this 868 bank is a
 *              deliberate A/B arm and is never the default (g_rf_coef = 1).
 *
 * What they are (AT1846S programming guide, register table):
 *     0x67 dtmf_c0  697 Hz     0x6B dtmf_c4 1209 Hz    0x6F dtmf_c0_2nd_harm  (default 0x017A)
 *     0x68 dtmf_c1  770 Hz     0x6C dtmf_c5 1336 Hz    0x70 dtmf_c1_2nd_harm  (default 0x0FE7)
 *     0x69 dtmf_c2  852 Hz     0x6D dtmf_c6 1477 Hz    0x71 dtmf_c2_2nd_harm  (default 0x0F1C)
 *     0x6A dtmf_c3  941 Hz     0x6E dtmf_c7 1633 Hz    0x72 dtmf_c3_2nd_harm  (default 0x0D91)
 *                                                      0x73 dtmf_c4_2nd_harm  (default 0x09B8)
 *                                                      0x74 dtmf_c5_2nd_harm  (default 0x08DE)
 *                                                      0x75 dtmf_c6_2nd_harm  (default 0x081F)
 *                                                      0x76 dtmf_c7_2nd_harm  (default 0x0810)
 *     0x77 — UNKNOWN. Not in the guide's DTMF block. D878 writes 0x2284, the 868 writes 0x2264. Not decoded.
 * 0x67-0x6E are the Goertzel coefficients for the eight DTMF row/column tones; 0x6F-0x76 are their
 * second harmonics, used to reject speech that happens to sit near a tone.
 *
 * So the D878 disables the AT1846S DTMF decoder, and the 868 values enable it with 868-derived constants. The effect
 * is limited to DTMF decoding: it cannot affect the voice path, the deviation, the squelch or DMR sync. An 868 value
 * must still not ship.
 * Three 868 values match the datasheet default exactly (0x6F, 0x71, 0x72), which supports the decode. Four are close
 * but not equal (0x73 0x0A3E vs 0x09B8, 0x74 0x090E vs 0x08DE, 0x75 0x0833 vs 0x081F, 0x76 0x0806 vs 0x0810),
 * consistent with a different reference clock. One is far off: 0x70 = 0x004C against a 0x0FE7 default, unexplained.
 * Do not delete "redundant" repeats: stock's own repeats are deliberate (R-S2). */
static const uint16_t g_rf_coef868[][2] = {
    {0x67,0x0628},{0x68,0x05E5},{0x69,0x0555},{0x6A,0x04B8},{0x6B,0x02FE},{0x6C,0x01DD},
    {0x6D,0x00B1},{0x6E,0x0F81},{0x6F,0x017A},{0x70,0x004C},{0x71,0x0F1C},{0x72,0x0D91},
    {0x73,0x0A3E},{0x74,0x090E},{0x75,0x0833},{0x76,0x0806},{0x77,0x2264},
};
static uint8_t g_rf_coef = 1;                 /* 1 = D878 (what the radio's own firmware writes), 0 = 868 */
/* The selection is sticky and rf_init honours it; it is not a one-shot re-write. A bench prep that runs `rf full`
 * before every call re-runs this init, so a one-shot arm would be wiped before the first call is keyed, and an A/B
 * would run its control twice while reporting two arms. Selecting the bank here means the prep re-applies it. */
static uint16_t rf_coef_value(uint8_t reg, uint16_t d878_value){
    if(g_rf_coef) return d878_value;
    for(unsigned i=0;i<sizeof(g_rf_coef868)/sizeof(g_rf_coef868[0]);i++)
        if((uint8_t)g_rf_coef868[i][0]==reg) return g_rf_coef868[i][1];
    return d878_value;                        /* 0x78/0x79 agree between the images */
}
/* Re-write ONLY 0x67-0x77 immediately, so an arm takes effect without waiting for the next `rf full`.
 * Everything else in the init is identical between the two images, so exactly one variable moves. */
static void rf_coef_apply(void){
    for(unsigned i=0;i<sizeof(g_rf_init)/sizeof(g_rf_init[0]);i++){
        uint8_t r=(uint8_t)g_rf_init[i][0];
        if(r>=0x67u && r<=0x77u) at1846_write(r, rf_coef_value(r, g_rf_init[i][1]));
    }
}
static void beep_hw_init(void);                          /* fwd: beep.inc.c — stock's TIMER3/TIMER4 beep hardware */
/* The table is stock's two init functions, which stock runs at two different points of its main init: the reset
 * preamble before the SCT bring-up, and the full init (whose 0x27 triple is stock's only VCO cal) after it. The boot
 * sequence needs them apart; every other caller runs both via rf_init(). */
#define RF_INIT_PREAMBLE_ROWS 4u        /* g_rf_init rows 0..3 = the reset preamble */
/* The AT1846N-only rows: stock writes them only when the radio's own NAND says its RF chip is an AT1846N. Stock skips
 * the 0x0F write unless the 5 bytes at NAND 0x02FA0120 (in the bank its dual-bank picker chooses) read "1846N". The
 * radios here read FF there (AT1846S), so stock never writes 0x0F on them and the chip keeps its power-on 0x8824.
 * Measured, unkeyed `rf freq` A/B/A: 0x0F=0x8C24 -> 0 of 6 tunes locked at 430-450 MHz (0x0D=0289); 0x0F=0x8824 ->
 * 6 of 6 locked (0x0D=8289), flipping back and forth with the register alone. check_rf_init.py reads stock's branch
 * and requires this list. */
static const uint8_t g_rf_init_1846n_only[] = { 0x0F };
static void fl_nand_read(uint32_t addr, uint8_t *dst, uint32_t n);   /* flash.inc.c (later) */
/* Stock's dual-bank picker (the same two checks for the RF-chip record and the cal): a 128 KB NAND record lives in
 * bank A and bank B = A + 0x20000; bank A's last 8 bytes are commit markers, +0x1fffc == 55 55 AA AA "valid" and
 * +0x1fff8 == AA AA 55 55 "superseded". Stock reads A iff valid && !superseded, else B. One implementation: the cal
 * loader (cal_active_base) and the RF-chip read both call this. */
static uint32_t nand_active_bank(uint32_t bank_a){
    uint8_t v[4], s[4];
    fl_nand_read(bank_a + 0x1fffcu, v, 4);
    fl_nand_read(bank_a + 0x1fff8u, s, 4);
    int valid = (v[0]==0x55 && v[1]==0x55 && v[2]==0xAA && v[3]==0xAA);
    int super = (s[0]==0xAA && s[1]==0xAA && s[2]==0x55 && s[3]==0x55);
    return (valid && !super) ? bank_a : bank_a + 0x20000u;
}
static int8_t  g_rf_1846n = -1;          /* -1 unread, 0 AT1846S, 1 AT1846N */
static uint8_t g_rf_chipid[5];           /* the 5 NAND bytes it was decided from (shown by `rf cal`) */
/* The factory variant record, read once like stock. Besides the chip id it carries the region variant (TX-permitted /
 * RX windows) and Turbo permission; variant.h lists every stock consumer. One loader for all three. */
#include "variant.h"
static radio_variant_t g_radio_var = { 0u, 1u, 0u, 0u, 0u, 1u };   /* variant 0 / Turbo allowed until the record is read */
static uint32_t g_cfgrec_base;           /* the bank it was read from (`rf cal`); the bytes live on the stack (.bss headroom) */
static uint8_t  g_nand_ecc_uncorrectable = 0;   /* set by fl_nand_read (flash.inc.c) on an uncorrectable page */
static uint8_t  g_cfgrec_tries = 0, g_cfgrec_ecc_bad = 0;
static void radio_cfgrec_load(void){     /* stock reads it ONCE at boot; this reads it on first use */
    if(g_rf_1846n >= 0) return;
    g_cfgrec_base = nand_active_bank(0x02FA0000u);                       /* the same dual-bank picker as stock */
    uint8_t rec[15], model[9], serial[16];
    /* The read is checked by data, as the cal is. Latching one bad read could make an AT1846N unit an AT1846S for the
     * whole power cycle (skip 0x0F=0x8C24, write 0x13=0xA100, take the wrong watchdog arm) with nothing recorded
     * (R-C2). The ECC flag alone is not trusted (on these units it is a known false positive on good pages; see the cal
     * loader), so a flagged read is read again: two identical reads are deterministic data and are kept; a mismatch is
     * captured (E_NAND_READ) and not latched, so the next use reads again, up to 3 times. `rf cal` shows the flag. */
    uint8_t bad = 0;
    fl_nand_read(g_cfgrec_base + 0x000u, rec, 15);         bad |= g_nand_ecc_uncorrectable;
    fl_nand_read(g_cfgrec_base + 0x010u, model, 9);        bad |= g_nand_ecc_uncorrectable;
    fl_nand_read(g_cfgrec_base + 0x030u, serial, 16);      bad |= g_nand_ecc_uncorrectable;
    fl_nand_read(g_cfgrec_base + 0x120u, g_rf_chipid, 5);  bad |= g_nand_ecc_uncorrectable;
    g_cfgrec_ecc_bad = bad ? 1u : 0u;
    if(bad){
        uint8_t r2[15], c2[5]; int same = 1;
        fl_nand_read(g_cfgrec_base + 0x000u, r2, 15);
        fl_nand_read(g_cfgrec_base + 0x120u, c2, 5);
        for(int i = 0; i < 15; i++) if(r2[i] != rec[i]) same = 0;
        for(int i = 0; i < 5;  i++) if(c2[i] != g_rf_chipid[i]) same = 0;
        if(!same){
            fault_note(E_NAND_READ, (uint8_t)(g_cfgrec_base >> 16), (uint8_t)(g_cfgrec_base >> 8), g_cfgrec_tries);
            if(++g_cfgrec_tries < 3u) return;   /* not latched: the next use reads again */
        }
    }
    g_radio_var = var_decode(rec, model, serial);
    static const char id[5] = { '1','8','4','6','N' };   /* the id string stock compares against */
    int m = 1; for(int i=0;i<5;i++) if(g_rf_chipid[i] != (uint8_t)id[i]) m = 0;
    g_rf_1846n = (int8_t)m;              /* stock's NAND reformat keeps the chip id (rewrites 0x120 from RAM) */
}
static int rf_chip_1846n(void){ radio_cfgrec_load(); return g_rf_1846n; }
static const radio_variant_t *radio_var(void){ radio_cfgrec_load(); return &g_radio_var; }
/* Region policy: CICADA runs every radio as region 0 — the most open stock variant (TX/RX 136-174 + 400-480 MHz,
 * Turbo, wideband) — whatever region its factory record holds. The record is read and shown (`rf cal`) but never obeyed
 * for the windows, and never written (stock firmware sees it unchanged). The real hardware limit is the radio's own
 * calibration, so that is what gates a key: cal_tx_ok() refuses any frequency whose per-unit APC calibration is erased,
 * and Turbo needs its own cal. The RF-chip identity (1846N) is hardware, not policy: it is obeyed everywhere. */
static const radio_variant_t g_region_policy = { 0u, 1u, 0u, 0u, 0u, 1u };
#define BP_VARIANT() (&g_region_policy)  /* bandplan.inc.c's view of the region (bandplanhost.c defines its own) */
#define BP_CAL_OK(k) cal_tx_ok(k)        /* bandplan.inc.c: and the unit's own calibration must cover the frequency */
static int cal_tx_ok(uint32_t khz);      /* defined beside cal_apc */
static int cal_level_ok(uint32_t khz, int pl);
static int rf_init_row_skipped(uint8_t reg){
    for(unsigned k=0;k<sizeof(g_rf_init_1846n_only);k++)
        if(g_rf_init_1846n_only[k] == reg) return !rf_chip_1846n();
    return 0;
}
static void rf_init_rows(unsigned lo, unsigned hi){
    for(unsigned i=lo;i<hi;i++){
        if(rf_init_row_skipped((uint8_t)g_rf_init[i][0])) continue;   /* stock skips the AT1846N-only rows */
        /* rf_coef_value is the identity unless `rf coef 868` is armed (see g_rf_coef). This is the only place an armed
         * bank survives a per-call `rf full`. */
        at1846_write((uint8_t)g_rf_init[i][0],
                     rf_coef_value((uint8_t)g_rf_init[i][0], g_rf_init[i][1]));
        /* The schedule is data (column 2), transcribed from the D878: only 0x40A6 gets 100 ms, 0x70A6 gets none (it is
         * the last write and the caller continues immediately), and 0x27=0x74A4 gets 5 ms. No register-based rule (such
         * as `is30 ? 50 : 2`) can express that. */
        if(g_rf_init[i][2]) rf_msdelay(g_rf_init[i][2]);
    }
}
static void rf_init_preamble(void){
    /* stock waits 50 ms between finding the chip id and the 0x30=0x0001 reset */
    rf_msdelay(50);
    rf_init_rows(0u, RF_INIT_PREAMBLE_ROWS);
}
static void rf_init_main(void){
    rf_init_rows(RF_INIT_PREAMBLE_ROWS, sizeof(g_rf_init)/sizeof(g_rf_init[0]));
    /* Not stock's: stock's caller proceeds with no settle, but it goes on to other init work, while this firmware
     * retunes immediately. */
    rf_msdelay(50);
    beep_hw_init();                                     /* stock's TIMER3 (PB9 PWM) + TIMER4 beep; PB9 left analog */
}
static void rf_init(void){ rf_init_preamble(); rf_init_main(); }
/* --- Tuning (stock's tune + mode-commit) ---
 * Order: band 0x05 -> freq 0x29/0x2A (=kHz*16, WRITE-ONLY) -> reg 0x30 enable pulse (value, then value|0x20).
 * The reg-0x30 write is the "latch": it re-enables RX/TX and re-locks the PLL at the new freq. 0x29/0x2A
 * read back internal PLL state, not the written value; stock never reads them nor checks PLL lock. This firmware
 * adds a lock poll (0x0D[15]) as a diagnostic. */

/* Stock's sub-band classifier, from the D878's own UHF and VHF classifiers. Each returns 0, 1 or 2 for a frequency,
 * and stock feeds the result to two places:
 *   - reg 0x05 sub-band select (the frequency-set routine): 0 -> 0x8763, and per BAND
 *       UHF: 1 -> 0x8543, 2 -> 0x8643        VHF: 1 -> 0x8643, 2 -> 0x8543
 *   - the ANALOG TX deviation index (the analog mode-dispatch branch):
 *       UHF: 1 -> +0x10, 2 -> +0x06          VHF: 1 -> +0x06, 2 -> +0x11
 * Note: the two are not the same mapping — reg 0x05's 1/2 swap between bands relative to the deviation offsets. Each
 * is transcribed from its own stock call site, not shared.
 *
 * The tables are narrow spur/birdie windows, not a general sub-band split. Most frequencies classify 0 and get no
 * offset, but the windows include 432.30250-433.30000 (UHF -> 2) and 143.98000-144.18000 (VHF -> 2).
 *
 * Frequencies are in the stock unit of 10 Hz (kHz * 100); the VHF/UHF split is <= 30,000,000 = 300.000 MHz, from the
 * D878's own compare. Note: the monitor tunes in whole kHz, so exact-match entries on a fractional kHz (e.g.
 * 420.87250) can never be hit from its input: a frequency-resolution limit, not a porting gap.
 * check_band_class.py derives stock's table pointers and lengths from the image on every build, so these tables
 * cannot drift from the D878's. */
static const uint32_t g_uhf2_lo[14] = {
     40050000u,  43230250u,  45490000u,  45500250u,  47126000u,  47198000u,
     47207000u,  47358000u,  47430000u,  47510000u,  47600000u,  48004000u,
     48100000u,  48160000u,
};
static const uint32_t g_uhf2_hi[14] = {
     40070000u,  43330000u,  45499750u,  45530000u,  47135000u,  47206000u,
     47220000u,  47380000u,  47465000u,  47550000u,  48000000u,  48040000u,
     48115000u,  48200000u,
};
static const uint32_t g_uhf1_lo[11] = {
     40850000u,  40910000u,  41020000u,  43115000u,  45470000u,  45570000u,
     48425000u,  48490000u,  48507000u,  48820000u,  48908000u,
};
static const uint32_t g_uhf1_hi[11] = {
     40880000u,  41000000u,  41040000u,  43230000u,  45489750u,  45590000u,
     48435000u,  48506000u,  48520000u,  48842000u,  48920000u,
};
static const uint32_t g_uhf1_eq[17] = {
     40950000u,  42087500u,  42087250u,  42087750u,  43225000u,  44362250u,
     44362500u,  44362750u,  46637250u,  46637500u,  46637750u,  47774750u,
     47775000u,  47775250u,  48912500u,  50050000u,  51187500u,
};
/* c=2 exact matches. The D878 walks a list of three (the 868 has one, 455.000); stock loops over the list, so a list
 * is the faithful port. */
static const uint32_t g_uhf2_eq[3] = {  45500000u,  49400000u,  52000000u };
static const uint32_t g_vhf2_lo[21] = {
     13620500u,  13623250u,  13642000u,  13650250u,  13675500u,  13677750u,
     14398000u,  14408250u,  14433000u,  14436000u,  15817250u,  15841750u,
     15844750u,  15893500u,  15952250u,  16034000u,  16656750u,  16677750u,
     16683250u,  16708250u,  16711000u,
};
static const uint32_t g_vhf2_hi[21] = {
     13622500u,  13624750u,  13649750u,  13659000u,  13676750u,  13678750u,
     14407750u,  14418000u,  14435000u,  14437250u,  15819750u,  15843000u,
     15845750u,  15951500u,  15956500u,  16035750u,  16659000u,  16682750u,
     16691000u,  16710000u,  16712500u,
};
static const uint32_t g_vhf1_lo[6] = {
     15160250u,  15167250u,  17331000u,  17333750u,  17358000u,  17361000u,
};
static const uint32_t g_vhf1_hi[6] = {
     15166750u,  15178750u,  17332750u,  17336000u,  17359750u,  17362750u,
};
static const uint32_t g_vhf1_eq[27] = {
     14028750u,  14029000u,  14029250u,  14029375u,  14029500u,  14408000u,
     14408125u,  14787250u,  14787500u,  14787750u,  15167000u,  15166875u,
     15545500u,  15545625u,  15545750u,  15546000u,  15546250u,  16303750u,
     16304250u,  16304375u,  16304500u,  16304000u,  16683000u,  16683125u,
     17062250u,  17062500u,  17062750u,
};
#define VHF2_EQA 13650000u
#define VHF2_EQB 15925000u

/* stock returns 0/1/2; the scan ORDER and early-outs are transcribed exactly (an exact-match hit
 * RETURNS immediately and outranks a range hit; the EQ2 test runs last and can override). */
static int rf_uhf_class(uint32_t f10)
{
    int r = 0;
    for(unsigned i=0;i<14u;i++) if(g_uhf2_lo[i]<=f10 && f10<=g_uhf2_hi[i]){ r=2; break; }
    for(unsigned i=0;i<11u;i++) if(g_uhf1_lo[i]<=f10 && f10<=g_uhf1_hi[i]){ r=1; break; }
    for(unsigned i=0;i<17u;i++) if(g_uhf1_eq[i]==f10) return 1;
    for(unsigned i=0;i<3u;i++)  if(g_uhf2_eq[i]==f10) return 2;
    return r;
}
static int rf_vhf_class(uint32_t f10)
{
    int r = 0;
    for(unsigned i=0;i<21u;i++) if(g_vhf2_lo[i]<=f10 && f10<=g_vhf2_hi[i]){ r=2; break; }
    for(unsigned i=0;i<6u;i++)  if(g_vhf1_lo[i]<=f10 && f10<=g_vhf1_hi[i]) return 1;
    for(unsigned i=0;i<27u;i++) if(g_vhf1_eq[i]==f10) return 1;
    if(f10==VHF2_EQA || f10==VHF2_EQB) r=2;
    return r;
}
/* 1 = UHF path. Stock's split is 300 MHz. The 200 MHz split elsewhere (RF_BAND_SPLIT_KHZ, calfmt.h) is stock's cal/APC
 * split, a different one. */
/* The receive DSP block's split (digital_rx_dsp_block: the VHF/UHF 0x33/0x34 words) is 300 MHz, not RF_BAND_SPLIT_KHZ
 * (200 MHz, the cal/APC split). On a variant receiving 220-225 MHz the two disagree. */
#define RX_DSP_SPLIT_KHZ 300000u
static int rf_is_uhf(uint32_t khz){ return khz > 300000u; }
static int rf_band_class(uint32_t khz){
    uint32_t f10 = khz * 100u;                      /* kHz -> stock's 10 Hz unit */
    return rf_is_uhf(khz) ? rf_uhf_class(f10) : rf_vhf_class(f10);
}
/* The ANALOG TX deviation index offset (stock's analog mode-dispatch branch), verified against the D878:
 *     below 300 MHz (stock's 10 Hz unit, 0x1c9c381)  => VHF classifier: 1 -> cal + 0x06, 2 -> cal + 0x11, else cal
 *     otherwise                                      => UHF classifier: 1 -> cal + 0x10, 2 -> cal + 0x06, else cal
 * The classifiers are the ones check_band_class.py derives from the image, so classifier and offsets are both
 * D878-sourced. The band-swapped look (UHF 0x10/0x06 vs VHF 0x06/0x11) is stock's own, not a transcription slip: do
 * not "tidy" it. Pinned by check_band_class.py. */
static int8_t rf_dev_band_off(uint32_t khz){
    int c = rf_band_class(khz);
    if(rf_is_uhf(khz)) return (int8_t)(c==1 ? 0x10 : (c==2 ? 0x06 : 0));
    return (int8_t)(c==1 ? 0x06 : (c==2 ? 0x11 : 0));
}

/* AT1846S reg 0x64's bytes as the D878 indexes them: analog hi = B[AnaMic*3 + col], lo = B[15 + AnaMic*3 + col];
 * digital hi = B[9 + col], lo = B[24 + col]. B = the 31 bytes of the D878's table. B[0] = 0x0C is the last byte of the
 * TX 0x44 table before it (g_ana_tx44_hi), and B[1..15] / B[16..30] are the two 15-byte tables the 868 also has: stock
 * indexes from one byte early, so AnaMic 0 (menu level 1) reads B[0]/B[15] and writes 0x065A. Use the D878's form, not
 * the 868's `AnaMic*3 + col - 1` (which agrees at every index except AnaMic 0, where it computes -1) (R-R3).
 * Default (AnaMic 2, col 0): analog B[6]/B[21] = 0x2AD5; digital B[9]/B[24] = 0x2BD6. */
static const uint8_t g_r64_b[31] = {
    0x0C,
    0x4D,0x50,0x52,0x4E,0x52,0x55,0x50,0x54,0x57,0x51,0x55,0x58,0x52,0x58,0x5A,     /* hi */
    0x4D,0x50,0x52,0x4E,0x52,0x55,0x4F,0x53,0x56,0x50,0x54,0x57,0x51,0x57,0x59 };   /* lo */

/* AT1846S reg 0x64: stock writes it on the ANALOG TX path as well as digital.
 *
 * Stock builder (the same structure in the 868 and the D878; the D878 indexes one byte earlier, see g_r64_b):
 *     analog : idx = chan[0x0f] * 3 + (chan[0x0c] - 1)
 *     digital: idx = chan[0x0c] + 8
 *     reg 0x64 = tbl_hi[idx] << 7 | tbl_lo[idx]
 * The tables are 5 rows x 3 columns of per-band audio-processing constants.
 *
 * Both indices are sourced, not guessed:
 *   chan[0x0c] = 0 — from the stock capture: every stock DMR-TX capture writes reg 0x64 <- 0x2BD6, which is
 *     idx 8 = chan[0x0c] + 8.
 *   chan[0x0f] = 2 — stock's factory default, which stock also clamps back to if out of range (> 4). It is stock's
 *     AnaMic Level, the FM mic sensitivity (menu Voice Func), now the menu setting SET_ANA_MIC (g_ana_mic below,
 *     stored 0..4 = shown 1..5); the factory 2 is its default. The analog reg-0x44 path uses the same byte.
 * => analog idx = 2*3 + 0 - 1 = 5 -> 0x2AD5 ;  digital idx = 8 -> 0x2BD6 (matches the capture).
 * A separate derivation of the analog-RX branch (e3*3+e0 indexing) also gives 0x2AD5: the two agreeing is why this is
 * a value rather than a guess.
 *
 * The digital branch comes from the same tables instead of a hardcoded 0x2BD6, so the two can never drift apart. */
/* Stock's AnaMic Level (0..4 = menu 1..5): indexes the analog TX 0x44, RX 0x44 and 0x64 tables. Factory default 2.
 * One writer: settings_apply's SET_ANA_MIC (menu, prefs replay). */
static uint8_t g_ana_mic = 2u;
/* Stock's Band width: 1 = Wide (25 kHz, the shipped default), 0 = Narrow (12.5 kHz). Stock tests "analog AND channel
 * byte +8 bits[5:4] != 0", on RX and on the voice key alike. (A different setting, the APRS menu's Upload WN, is read
 * only by the analog APRS beacon TX.) One writer: settings_apply's SET_BANDWIDTH. */
static uint8_t g_ana_wide = 1u;
/* The 0x30 band nibble (bits 13:12): 0x7000 = 25 kHz only for a WIDE analog channel, 0x4000 = 12.5 kHz for digital and
 * for narrow analog — stock's RX and TX entries branch on the bandwidth test this way. Every 0x30 band choice in this
 * file goes through here. */
static uint16_t rf_bw_base(void){ return (g_mode != MODE_DMR && g_mode != MODE_DPMR && g_ana_wide) ? 0x7000u : 0x4000u; }
/* The analog path always writes reg 0x64, as stock does, and the column is a constant. Stock's index keeps its shape
 * below (row*3 + column / 9 + column); check_analog_stock.py holds the expression to stock's. */
static const uint8_t g_r64_col = 0u;   /* chan[0x0c] — 0, from the stock DMR-TX capture (idx 8 = 0x2BD6) */
static uint16_t rf_reg64(int digital){
    unsigned hi = digital ? 9u + g_r64_col : (unsigned)g_ana_mic * 3u + g_r64_col;   /* the D878's index (above) */
    unsigned lo = hi + 15u;
    if(lo >= sizeof g_r64_b) return 0xFFFFu;                /* past stock's bytes -> caller skips the write */
    return (uint16_t)(((uint16_t)g_r64_b[hi] << 7) | g_r64_b[lo]);
}

/* Reg 0x05 sub-band select from the classifier. Class 0 (most frequencies) yields 0x8763; only the spur windows
 * change it. Note: the 1/2 -> value mapping is band-swapped relative to the deviation offsets; it is transcribed from
 * stock's frequency-set routine, a different call site. Do not "unify" them. */
static uint16_t rf_band05(uint32_t khz){
    int c = rf_band_class(khz);
    if(rf_is_uhf(khz)) return (c==2) ? 0x8643u : (c==1 ? 0x8543u : 0x8763u);
    return                (c==2) ? 0x8543u : (c==1 ? 0x8643u : 0x8763u);
}
static int rf_pll_locked(void){ return (at1846_read(0x0D) & 0x8000u) != 0; }   /* 0x0D[15] pll_lock_det_flag */

/* ===== reference-oscillator frequency-trim PWM (per-unit factory calibration) =====
 * Stock pulls the 26MHz reference varactor with TIMER2_CH0 (PA6), a 12-bit PWM (period 4095), so RX+TX
 * land on the TRUE frequency; the AT1846S 0x29/0x2A word stays kHz*16 (uncorrected) and all crystal
 * error is taken out here.
 * Per radio: the trim anchors are read from this radio's own factory cal on the NAND at first use (cal struct A
 * @0x02F6000A = UHF low/mid/high @400/440/480 MHz; struct B @0x02F6002A = VHF @136/155/174 MHz), each a 12-bit duty,
 * so a different unit picks up its own crystal trim. The per-frequency duty is computed from the three anchors as the
 * D878 does (calfmt.h; see rf_trim_load). */
#define TIMER2        0x40000400u
#define TIMER2_CH0CV  REG(TIMER2+0x34u)
#define GPIOA_CRL     REG(0x40010800u)
static uint16_t g_trim_uhf_a[3], g_trim_vhf_a[3];      /* per-band low/mid/high anchors (for display) */
/* (table entries are computed from the three anchors: cf_trim_ut/vt in calfmt.h) */
static int g_trim_loaded=0, g_trim_valid=0, g_trim_ready=0;
static uint16_t g_trim_dac1=0;   /* DAC1/PA5 value (per-unit NAND cal +0x00, read in rf_trim_load); driven when g_dac1_drive (default ON). */
static int      g_dac1_drive=1;  /* DAC1/PA5 is the PB9 switch-mode
                                  * PA-bias regulator's voltage set-point (per-unit cal +0x00); stock writes it at every
                                  * TX. At DAC1=0 the regulator targets 0 V -> no PA drain bias -> zero RF, so it is
                                  * driven with this radio's per-unit cal value. Distinct from the PA6-PWM
                                  * reference-varactor frequency trim (g_pwm_trim): both are per-unit cal, both applied.
                                  * `rf dac1 0` disables it (clears DEN1) for an A/B. */
static uint16_t g_pwm_force=0xFFFFu; /* 0xFFFF = cal-derived duty; else force this CH0CV. `rf pwm` */
static int      g_pwm_trim=1;    /* the PA6-PWM reference-varactor trim is the per-unit factory FREQUENCY calibration
                                  * (anchors: this radio's NAND +0x0A UHF / +0x2A VHF, rf_trim_load). The pin/timer
                                  * config (PA6 = TIMER2_CH0 AF, PWM mode 1, 12-bit) matches stock's timer init. Read
                                  * per-unit cal, never hardcode: it is applied on every retune so each radio lands on
                                  * its calibrated frequency. `rf pwmtrim off` disables it for an A/B. */
/* NAND ECC integrity flag. Toshiba SPI-NAND feature reg 0xC0
 * status: OIP=0x01 (busy), ECCS bits [5:4] — 0x00=no error, 0x10=corrected, 0x20=NOT corrected
 * (UNCORRECTABLE), 0x30=corrected at/above threshold. Stock treats 0x20 as "corrected, acceptable"
 * and returns the data. fl_nand_read() sets these on an uncorrectable read so a caller can refuse the buffer
 * rather than trust it (the cal loaders validate by data instead; see rf_trim_load). Cleared at the top of each
 * fl_nand_read(). */
/* g_nand_ecc_uncorrectable: declared above radio_cfgrec_load, which reads it first */
static uint32_t g_nand_ecc_fail_addr = 0;
/* ===== full factory cal image — READ FROM THIS RADIO'S NAND, never hardcoded =====
 * Stock's TX-power cal loader packs NAND 0x02F60000 (~0x620 B used) into RAM; this keeps the raw NAND layout and
 * indexes it (calfmt.h). Lazy-loaded and cached on first use (= startup). Every per-unit cal value (DAC1 ref, PWM
 * anchors, APC, squelch, battery, ...) comes from here, so this firmware on any radio picks up that radio's own factory
 * calibration. Nothing radio-specific is baked into the image. */
static uint8_t g_calimg[0x620];
static int     g_cal_ok = 0;
static uint32_t g_cal_base = 0x02F60000u;   /* which bank cal_load selected (diagnostic; set by cal_active_base) */
static int      g_cal_ecc_bad = 0;          /* 1 = an uncorrectable ECC hit occurred during the cal read */
/* Dual-bank cal selection, as stock's cal loader does: the per-unit cal is stored in two 128 KB banks, A=0x02F60000,
 * B=0x02F80000 (+0x20000), chosen by nand_active_bank (bank A iff valid and not superseded, else B). Do not hardcode
 * bank A: on a radio whose active cal was re-committed to bank B it reads a stale or half-written cal (an uncalibrated
 * DMR modulator: field 0x39 / MOD_GAIN / freq trim all wrong). */
static uint32_t cal_active_base(void){ return nand_active_bank(0x02F60000u); }   /* the shared picker */
/* One attempt from the accessors. cal_valid() is reached from the EXTI0 ISR (slotgate_tick -> dac0_apc ->
 * rf_apc_turbo_cap), and on a unit whose cal is erased/invalid g_cal_ok never becomes 1, so retrying there would do a
 * full NAND read inside the ISR on every slot rise (and could tear a thread's NAND transfer). An explicit cal_load()
 * from thread context (rf_cal_boot) still retries. */
static int bp_band_of(uint32_t khz);   /* bandplan.inc.c (later): 1 VHF, 2 UHF, 0 outside the calibrated windows */
static uint8_t g_cal_tried = 0;
static void cal_load(void){
    g_cal_tried = 1u;
    if(g_cal_ok) return;
    g_cal_base = cal_active_base();                          /* read the bank stock would, not hardcoded A */
    g_cal_ecc_bad = 0;
    for(uint32_t o=0; o<sizeof(g_calimg); o+=256u){
        uint32_t n = (uint32_t)sizeof(g_calimg)-o; if(n>256u) n=256u;
        fl_nand_read(g_cal_base+o, g_calimg+o, n);           /* THIS unit's NAND cal, from the ACTIVE bank */
        if(g_nand_ecc_uncorrectable) g_cal_ecc_bad = 1;      /* record uncorrectable ECC, don't hide it */
    }
    g_cal_ok = (g_calimg[0]!=0xFF || g_calimg[1]!=0xFF);          /* erased page reads all-0xFF -> invalid */
}
static uint16_t cal_u16(uint32_t off){ if(!g_cal_tried) cal_load(); return (uint16_t)(g_calimg[off]|(g_calimg[off+1]<<8)); }
static uint8_t  cal_u8 (uint32_t off){ if(!g_cal_tried) cal_load(); return g_calimg[off]; }
static int      cal_valid(void){ if(!g_cal_tried) cal_load(); return g_cal_ok; }

/* per-unit TX-power APC code from NAND cal (stock's TX-power set): 8-bit DAC0 code, per
 * band(200MHz)/level(PL 0-3)/frequency(1MHz). APC = base[PL] + ftab[PL][idx] - ftab[PL][midanchor].
 * All values from g_calimg (NAND) — NOTHING hardcoded. Returns 0 (PA off) if cal invalid. */
/* The VHF/UHF divide of the cal, named once (RF_BAND_SPLIT_KHZ). cal_apc() reads a completely different NAND
 * calibration either side of it — different base byte, ftab and anchor MHz — so it is where the PA's drive calibration
 * changes identity, not a cosmetic boundary. check_bandplan.py keeps bandplan.inc.c's copy in step. */
#include "calfmt.h"   /* RF_BAND_SPLIT_KHZ + every cal formula live there, host-tested against stock (make calhost) */

/* The RSSI anchor. Stock never converts AT1846S 0x1B to dBm: its S-meter compares the raw high byte (1 dB/count per
 * the datasheet; measured with a generator: 5 counts per 5 dB bar) with this per-unit byte, captured live at a factory
 * reference level by the cal menu. NAND cal +0x10 (UHF) / +0x30 (VHF); stock's factory defaults 0x1D / 0x1F stand in
 * for an erased or invalid cal. */
#define RSSI_ANCHOR_UHF_OFF  0x10u
#define RSSI_ANCHOR_VHF_OFF  0x30u
static int16_t  radio_rssi_rel(void);   /* mode_dmr.inc.c — the ONE conversion (included after this unit) */
static uint16_t radio_rssi_raw(void);   /* mode_dmr.inc.c — the published 0x1B read */
static uint8_t rf_rssi_anchor(uint32_t khz){
    int uhf = khz >= RF_BAND_SPLIT_KHZ;
    uint8_t a = cal_valid() ? cal_u8(uhf ? RSSI_ANCHOR_UHF_OFF : RSSI_ANCHOR_VHF_OFF) : 0xFFu;
    return (a == 0xFFu) ? (uint8_t)(uhf ? 0x1Du : 0x1Fu) : a;   /* erased -> stock's own factory default */
}

static uint8_t cal_apc(uint32_t khz, int pl){ return cal_valid() ? cf_apc(g_calimg, khz, pl) : 0u; }   /* calfmt.h */
/* Is this unit calibrated here? cal_apc() falls back to "base only" when the per-MHz curve entry is erased, i.e. it
 * would key the PA with a value the factory never measured for this frequency. A region-restricted unit may carry
 * calibration only for its own sub-band, so under the region-0 policy this is the real limit: the level's base byte,
 * its curve entry at this MHz and its anchor entry must all be programmed. */
static int cal_level_ok(uint32_t khz, int pl){ return cal_valid() && cf_level_ok(g_calimg, khz, pl); }   /* calfmt.h */
/* Low, Mid and High must all be calibrated at khz for it to be transmittable at all (Very Low derives from Low). */
static int cal_tx_ok(uint32_t khz){ return cal_level_ok(khz, 0) && cal_level_ok(khz, 1) && cal_level_ok(khz, 2); }
/* The DMR codec gains are per-unit cal. Stock's DMR entry sends the codec P1/R0x12 LOL, P1/R0x13 LOR and P1/R0x3C
 * R-MICPGA values straight from cal struct C bytes 0x12/0x13/0x14 = NAND 0x92/0x93/0x94, for every band. One accessor,
 * used by every DMR writer of those three registers. i: 0 = LOL, 1 = LOR, 2 = MICR.
 * No cal at all -> the captured literal (the radio still needs a value); a programmed byte is used as stock uses it. */
static uint8_t cal_codec_gain(int i){
    static const uint8_t lit[3] = { 0x04u, 0x08u, 0x0Cu };
    if(i < 0 || i > 2) return 0;
    return cal_valid() ? cf_codec_gain(g_calimg, i) : lit[i];
}
/* per-unit RSSI squelch threshold for AT1846S reg 0x49 (stock's squelch writer), user level sql 1..9. From NAND. */
static uint16_t cal_sql49(uint32_t khz, int sql){
    /* The formula (UHF reference entry 12, the default rows, the analog-only level term, the byte maths, the
     * 200-310 MHz flat base, the 176-200 MHz UHF-row read, the unmasked close byte) is in calfmt.h, host-tested
     * against stock. */
    return cal_valid() ? cf_sql49(g_calimg, khz, sql, g_mode == MODE_ANALOG) : 0u;
}
/* (The analog 0x39 is built by dmr_modcal_fill (voice.inc.c), stock's one 0x39 builder for every mode: struct by
 * frequency (300 MHz) + the interpolated tail.) */
/* ===== cal INDICES that stand in for stock's per-channel struct (the monitor has no codeplug channel) =====
 * Stock derives PL from chan[8] bits[3:2] and the squelch level from the user setting; the monitor keeps
 * them as globals so the SAME per-unit cal formulas above can be exercised. Set via `rf pwr` / `rf sql`. */
/* Five TX power levels: Very Low below stock's four. g_tx_pl is the radio's level 0..4 = Very Low / Low / Mid / High /
 * Turbo, not stock's chan[8] index. pwr_stock_pl() maps it back to stock's 0..3 (Very Low -> 0, the Low class) for
 * every consumer of a stock formula (cal_apc, the 0x7a +0x14 rule). Only rf_apc_level() below turns a level into an
 * APC.
 * Why a fifth level (R-R2: a deliberate deviation — stock has four): at close range (the bench, or two radios side by
 * side) even Low overloads the far receiver — every message airs clean, yet the radios reject or miss them. It is a
 * normal-use level (close proximity), and Auto / pairing start at it. Way back: git revert.
 * The level constants, names and the stock mapping live once in txpower.h. */
#include "txpower.h"
static uint8_t g_tx_pl   = PWR_LOW; /* TX power level 0..4 = VeryLow/Low/Mid/High/Turbo (pwr_stock_pl -> cal) */
static uint8_t g_ap_on   = 0;       /* Tx Power = Auto: the background loop (ping_wire.inc.c) sets g_tx_pl; a fixed level turns it off */
/* The Very Low APC. There is no stock calibration for it, so it is measured per radio (`rf vlow <apc>`: the APC that
 * lands Low - 10 dB, persisted in radio_cfg). A radio where it was never measured uses Low — never a calculated value:
 * the factory cal holds no point below Low, so a fixed offset gives a different power on every unit (15 counts below
 * Low measured -33 dB on one radio, whose output collapses below APC 52). Always clamped to at most Low. */
static uint8_t g_vlow_apc = 0;      /* 0 = not measured (Very Low = Low); else this radio's measured value */
static uint8_t rf_apc_vlow(uint32_t khz){ return pwr_vlow_apc(cal_apc(khz, 0), g_vlow_apc); }   /* txpower.h, host-tested */
/* SCT field 0x7a DMR_OFFSET — the per-unit TX cal at NAND 0x100.
 *
 * Traced in the D878 image (v4.00): stock copies the 8 cal bytes, adds 0x14 to byte[1] only when chan[8] bits[3:2]
 * (the TX power level) is 0/1, and queues them under shadow index 0x12 — a shadow index, not a field id — whose
 * applier sends SCT field 0x7a, record length 9 = field + exactly these 8 bytes.
 * Do not send this data as SCT field 0x12: the SCT's own length table makes 0x12 a two-byte record (one payload byte;
 * the RX arms send {0x12,0x00}), and 8 bytes under it is a malformed frame (the TX collapses to a bare carrier,
 * 0.1 kHz occupied bandwidth).
 *
 * The +0x14 is POWER-LEVEL CONDITIONAL in stock: PL 0/1 (Low/Mid) get it, PL 2/3 (High/Turbo) get the raw cal byte.
 * g_tx_pl is the monitor's stand-in for chan[8] bits[3:2].
 *
 * Falls back to "keep the table literal" (return 0) on an invalid cal, like dmr_modcal_fill / the gain substitutions:
 * a bad cal must never regress a working radio. `voice dmr off7a 0` restores the captured literal for an A/B. */
static uint8_t g_dmr_off7a_cal = 1u;      /* 1 = THIS radio's cal; 0 = the captured literal */
static int dmr_offset7a_fill(uint8_t *out9, int pl){   /* out9[0]=0x7a, out9[1..8] = 8 data bytes; pl = stock PL (0..3) */
    if(!g_dmr_off7a_cal || !cal_valid()) return 0;
    /* (an erased 0x100 block is not special: as in stock it fails the 'f' check below and becomes 00 6E like any
     *  other unmarked block) */
    out9[0]=0x7Au;
    cf_off7a(g_calimg, pl, out9 + 1);   /* calfmt.h: 'f' rule (F-9) + PL 0/1 +0x14 (Very Low = 0) */
    return 1;
}
/* The other two cal-sourced SCT fields — 0x3c (ANALOG_CFG) and 0x6b (MISC_GAIN).
 *
 * Stock builds both from the NAND 0x040 analog/deviation block (15 bytes). Traced in the D878 image (v4.00); as with
 * 0x7a, the shadow index is not the field id:
 *
 *   the 0x3c builder
 *     for(i=0;i<15;i++) buf[i] = cal_ram[0x40+i];              <- NAND 0x040 block, all 15 bytes
 *     if ((chan[8] & 3) > 1)                                    <- channel MODE, not power level
 *         BE16@buf[8] = BE16(cal[0x48]) + 0x28;                 <- +40 on the last word only
 *     queued under shadow index 0x15 (10 bytes); its applier sends
 *        payload = [ (flag & 0x7f) | 0x80 ] + shadow[0..9]      -> SCT FIELD 0x3c, record length 12 (field + 11)
 *
 *   the 0x6b builder
 *     buf[0..3] = 08 00 08 00                                   <- CONSTANTS (unity Q16.11), not cal
 *     buf[4..7] = cal[0x4A..0x4D]                               <- cal
 *     buf[8]    = 0                                             <- CONSTANT
 *     buf[9]    = cal[0x4E]                                     <- cal
 *     queued under shadow index 0x17                            -> SCT FIELD 0x6b, record length 13 (field + 12).
 *      Stock writes only 10 of the 12 payload bytes; bytes 10-11 stay whatever the shadow held (0).
 *
 * On the bench radios the 0x040 block reads `46 50 05 78 09 c4 05 dc 01 0e 80 00 80 00 00`, byte-identical to the
 * literal these replace, so the change is null there; it is what makes any other unit correct.
 *
 * Note: the `+0x28` branch is deliberately not taken here. It is keyed on chan[8] bits[1:0] = the channel MODE, and
 * stock's own DMR entry capture shows the unpatched word on the wire (`01 0e`), i.e. DMR runs the <=1 branch. The
 * monitor has no codeplug channel record, so g_cfg3c_mode stands in for chan[8]&3 as g_tx_pl stands in for chan[8]
 * bits[3:2]; it defaults to the DMR-correct 0, and `rf cfg3c mode <n>` exercises the other branch rather than
 * guessing it. */
static uint8_t g_cfg3c_cal  = 1u;   /* 1 = THIS radio's cal; 0 = the captured literal (A/B) */
static uint8_t g_misc6b_cal = 1u;
static uint8_t g_cfg3c_mode = 0u;   /* stand-in for chan[8] bits[1:0]; >1 enables stock's +0x28 */
static int cal_040_erased(void){
    for(int i=0;i<15;i++) if(cal_u8(0x40u+(uint32_t)i)!=0xFFu) return 0;
    return 1;
}
static int analog_cfg3c_fill(uint8_t *out12){  /* out12[0]=0x3c, out12[1]=flag, out12[2..11]=10 data bytes */
    if(!g_cfg3c_cal || !cal_valid() || cal_040_erased()) return 0;   /* erased -> keep the literal */
    out12[0]=0x3Cu;
    /* (flag & 0x7f) | 0x80. Stock starts the flag at 0x40 and sets bit 1 only on a 25 kHz ANALOG channel (chan[8]
     * bits1:0 == 0 and bits5:4 == 1: a WIDE analog channel), clearing it (& 0xf5) otherwise. So 0xC2 in analog wide,
     * 0xC0 on DMR and on a narrow FM channel. Every DMR capture carries 0xc0; the 868 analog boot capture behind
     * g_sct_init carries 0xc2. */
#ifndef RF_FAULT_CFG3C_BW_BLIND          /* R-C3: the flag ignores Band width again -> check_analog_stock FAILS */
    out12[1]=(g_mode == MODE_ANALOG && g_ana_wide) ? 0xC2u : 0xC0u;
#else
    out12[1]=(g_mode == MODE_ANALOG) ? 0xC2u : 0xC0u;
#endif
    for(int i=0;i<10;i++) out12[2+i]=cal_u8(0x40u+(uint32_t)i);
    if(g_cfg3c_mode > 1u){                              /* stock: BE16 at payload[8] += 0x28 */
        uint16_t w = (uint16_t)(((uint16_t)cal_u8(0x48u)<<8) | cal_u8(0x49u));
        w = (uint16_t)(w + 0x28u);
        out12[10]=(uint8_t)(w>>8); out12[11]=(uint8_t)w;
    }
    return 1;
}
static int misc6b_fill(uint8_t *out13){        /* out13[0]=0x6b, out13[1..12]=12 data bytes */
    if(!g_misc6b_cal || !cal_valid() || cal_040_erased()) return 0;
    out13[0]=0x6Bu;
    out13[1]=0x08u; out13[2]=0x00u; out13[3]=0x08u; out13[4]=0x00u;  /* stock constants (unity) */
    for(int i=0;i<4;i++) out13[5+i]=cal_u8(0x4Au+(uint32_t)i);        /* cal 0x4A..0x4D */
    out13[9]=0x00u;                                                   /* stock constant */
    out13[10]=cal_u8(0x4Eu);                                          /* cal 0x4E */
    out13[11]=0x00u; out13[12]=0x00u;         /* stock writes only 10 of 12; the shadow tail stays 0 */
    return 1;
}
/* squelch level 1..9 (cal_sql49 index). DEFAULT 1 is deliberate: at level 1 the computed reg 0x49 open threshold
 * (~25) equals the monitor's known-good analog-init value (0x0C96, open=25), so wiring the per-unit cal cannot tighten
 * squelch below what already works (higher levels only raise it). Protects
 * the working analog RX; raise with `rf sql` for a tighter, stock-like (5) squelch. */
static uint8_t g_sql_lvl = 1;
/* Bench EMI ceiling on the actual DAC0 APC (`rf apccap`): on one radio apc >= ~96 dropped the USB console (radiated
 * EMI). The per-unit cal value still flows through the real code path. */
static uint8_t g_apc_cap = 0xFF;   /* =255 — stock: per-unit cal value flows through UNCLIPPED (the number
                                   * is cal_apc() reading this radio's NAND). Stock Low/Mid/High/Turbo =
                                   * 0x32/0x3C/0x4B/0x5B = 50/60/75/91 after the cal_u8 read + dac0_apc <<4; 0xFF never
                                   * clips any valid per-unit cal. The PA-on interlock and the dummy load are the
                                   * safety, not a power cap. */
/* Per-unit TX APC (DAC0 code) for a power level, hard-capped at the per-unit Turbo cal (cal_apc(khz, PL3)). This is
 * the single source the auto-keying TX paths use. The cap is the maximum the radio's cal allows: no override can drive
 * the PA above it. Cal-invalid -> 70 (a safe Low default, never full power). Every number is cal_apc() reading this
 * radio's NAND. `voice txapc` + `rf pwr` select within [Low, Turbo].
 * rf_apc_level() is the one per-level lookup (0..4 = Very Low..Turbo); rf_apc_cal() is it at the radio's own setting;
 * the Radio Check ramp asks for a level per over. */
/* The hard PA ceiling: this unit's Turbo cal, or its High cal where this unit has no Turbo cal at khz (the region-0
 * policy: the cal decides). The factory record's Turbo permission (radio_var()->turbo_ok) is not read, and stock does
 * not apply it either: stock sets that permission on every boot, so its channel-power drop never fires on a running
 * radio (variant.h). Every PA drive is capped here. */
static uint8_t rf_apc_turbo_cap(uint32_t khz){
    if(!cal_valid()) return 70;
    uint8_t cap = cal_apc(khz, cal_level_ok(khz, 3) ? 3u : 2u);
    return (cap == 0) ? 70 : cap;           /* the max the radio allows — the hard ceiling */
}
static uint8_t rf_apc_level(uint32_t khz, uint8_t lvl){
    if(!cal_valid()) return 70;             /* safe Low default (never full power) */
    if(lvl > PWR_TURBO) lvl = PWR_TURBO;
    if(lvl == PWR_TURBO && !cal_level_ok(khz, 3)) lvl = PWR_HIGH;  /* Turbo only where its cal exists */
    uint8_t a = (lvl == PWR_VLOW) ? rf_apc_vlow(khz)        /* no stock cal: the measured value, else Low */
                                  : cal_apc(khz, pwr_stock_pl(lvl));   /* the per-unit cal at that level */
    uint8_t cap = cal_apc(khz, cal_level_ok(khz, 3) ? 3u : 2u);   /* HARD cap: Turbo cal (else High) */
    if(cap == 0) return 70;                 /* uncalibrated -> safe Low (don't key the PA at 0/full) */
    if(a > cap) a = cap;                    /* NEVER exceed the ceiling */
    return a;
}
static uint8_t rf_apc_cal(uint32_t khz){ return rf_apc_level(khz, g_tx_pl); }
/* A pairing rung: e8/8 of a window's top (txpower.h PAIR_RUNG_8THS). Window 0's top is this radio's Very Low; the
 * windows above climb to the channel's power (txpower.h pair_win_tops). 0 stays 0 at every window (an uncalibrated
 * Low keeps the PA off, as rf_apc_vlow does). */
static uint8_t rf_apc_pair_cap(uint32_t khz);            /* voice.inc.c: the climb's ceiling = the channel's power */
static unsigned rf_pair_tops(uint32_t khz, uint8_t t[PWR_LEVELS + 1u]){
    uint8_t lvl[PWR_LEVELS]; unsigned i;
    for(i=0;i<PWR_LEVELS;i++) lvl[i] = i ? rf_apc_level(khz,(uint8_t)i) : rf_apc_vlow(khz);
    return pair_win_tops(t, lvl, rf_apc_pair_cap(khz));
}
static uint8_t rf_apc_pair(uint32_t khz, uint8_t pl1){
    uint8_t t[PWR_LEVELS + 1u]; unsigned n = rf_pair_tops(khz, t);
    return t[0] ? pair_win_apc(t, n, pl1) : 0u;
}
/* The one decoder of a DATA over's power code (engine_ctx.pl1): PL1_PAIR|e8 = a pairing rung, 1..5 = level+1,
 * 0 = the radio's setting. A pairing code is tested FIRST — read as level+1 it would clamp to Turbo. */
static uint8_t rf_apc_eff(uint32_t khz);                 /* defined below */
static uint8_t rf_apc_pl1(uint32_t khz, uint8_t pl1){
    if(pl1 & PL1_PAIR_F) return rf_apc_pair(khz, pl1);   /* the whole code: e8 and the sweep */
    return pl1 ? rf_apc_level(khz, (uint8_t)(pl1 - 1u)) : rf_apc_eff(khz);
}


static void rf_trim_load(void){
    uint8_t a[6], b[6], hd[2];
    uint32_t base = cal_active_base();                 /* active cal bank (dual-bank), not hardcoded A */
    fl_nand_read(base, hd, 2);                          /* cal blob +0x00: the DAC1/PA5 value; stock writes it to
                                                        * DAC1 (R12DH1) on every retune */
    g_trim_dac1 = (uint16_t)(hd[0]|(hd[1]<<8)) & 0x0FFFu;
    if(g_trim_dac1==0 || g_trim_dac1==0x0FFFu) g_trim_dac1=0;   /* 0/erased -> leave DAC1 undriven (no regression) */
    fl_nand_read(base+0x0Au, a, 6);                    /* cal struct A +0x0A: UHF anchors */
    fl_nand_read(base+0x2Au, b, 6);                    /* cal struct B +0x0A: VHF anchors */
    for(int i=0;i<3;i++){ g_trim_uhf_a[i]=(uint16_t)(a[2*i]|(a[2*i+1]<<8));
                          g_trim_vhf_a[i]=(uint16_t)(b[2*i]|(b[2*i+1]<<8)); }
    /* The cal DATA is validated (anchors in the 12-bit range, non-zero / non-erased, monotonic) instead of trusting
     * the NAND ECC flag. This Kioxia/Toshiba NAND false-flags a valid cal page as ECC-uncorrectable (0x20): rejecting
     * on the flag discards a page that reads clean and matches a backup, forcing the neutral 2048 trim (~0.6-0.8% off
     * frequency). The anchor check is the integrity guard here: a corrupt read yields 0xFFFF/0/out-of-range/
     * non-monotonic anchors and is still rejected.
     * Note: keep the strict ECC guard for a key-slot loader; do not relax that one. */
    /* per band: bit0 = UHF anchors valid, bit1 = VHF (calfmt.h); rf_trim_duty asks for the band in use */
    g_trim_valid = (cf_trim_valid_u(g_trim_uhf_a) ? 1 : 0) | (cf_trim_valid_v(g_trim_vhf_a) ? 2 : 0);
    /* The tables are the D878's, computed per entry (no .bss):
     *   UHF: 13 points @10 MHz from 400: t0=A0, t1..3 += (A1-A0)/4, t4=A1, t5..7 += (A2-A1)/4, t8=A2,
     *        t9..11 += (0x1000-A2)/4, t12=0x1000
     *   VHF: 1 MHz from 136: t0=V0, t1..18 += (V1-V0)/19, t19=V1, t20..37 += (V2-V1)/19, t38=V2
     *        (the mid anchor is at 155 MHz)
     * Stock's consumer interpolates both exactly as rf_trim_duty below. (The 868's builder differs: VHF mid anchor at
     * index 18, upper segment /20; UHF 9 points.) */
    g_trim_loaded=1;
}
static void rf_trim_init(void){
    rcu_gpio_on(0);                                    /* GPIOA clock */
    REG(0x40021018u) |= 1u;                            /* RCU_APB2EN bit0 = AFIO */
    REG(0x4002101Cu) |= (1u<<1);                       /* RCU_APB1EN bit1 = TIMER2 */
    gpio_cfg(0, 6, 0xBu);                              /* PA6 = AF PP 50MHz (TIMER2_CH0) */
    REG(TIMER2+0x28u)=0x0000u;                          /* PSC = 0 (div 1) */
    REG(TIMER2+0x2Cu)=0x0FFFu;                          /* CAR = 4095 -> 12-bit PWM */
    REG(TIMER2+0x18u)=0x0078u;                          /* CHCTL0: CH0 PWM mode1 + OC0PE */
    REG(TIMER2+0x20u)=0x0001u;                          /* CHCTL2: CH0EN, active high */
    REG(TIMER2+0x44u)=0x8000u;                          /* CCHP: POEN */
    REG(TIMER2+0x00u)=0x0081u;                          /* CTL0: ARSE + CEN */
}
/* per-freq 12-bit duty (stock's interpolator, via calfmt.h). */
static uint16_t rf_trim_duty(uint32_t khz){
    if(!g_trim_loaded) rf_trim_load();
    if(!cf_trim_valid_at(g_trim_uhf_a, g_trim_vhf_a, khz)) return 2048u;   /* band uncalibrated -> mid-scale */
    return cf_trim_duty(g_trim_uhf_a, g_trim_vhf_a, khz);   /* calfmt.h: D878 tables, 8-bit fraction, 220 MHz ext */
}
static void rf_trim(uint32_t khz){
    if(!g_trim_loaded) rf_trim_load();                 /* load cal (also for `rf trim` / `rf dac1`) */
    if(g_pwm_trim){                                     /* PA6-PWM freq trim: default on (per-unit cal) */
        if(!g_trim_ready){ rf_trim_init(); g_trim_ready=1; }
        /* g_pwm_force overrides the cal-derived duty so the PA6 -> varactor drive can be tested independently of the
         * cal (a duty sweep that does not move the carrier means the drive is dead). Applied here, inside rf_tune, so
         * it survives a retune; a one-shot write would be clobbered by the next `rf freq` or a TX-entry tune.
         * 0xFFFF = use cal. */
        TIMER2_CH0CV = (g_pwm_force != 0xFFFFu) ? g_pwm_force : rf_trim_duty(khz);
    }
    /* DAC1/PA5 is driven with this radio's per-unit cal value (g_trim_dac1 from NAND +0x00) when g_dac1_drive (default
     * on); see the g_dac1_drive declaration. `rf dac1 0` disables it (clears DEN1) for an A/B. */
    if(g_dac1_drive && g_trim_dac1){
        REG(0x4002101Cu) |= (1u<<29);                  /* RCU_APB1EN DACEN */
        REG(0x40007400u) |= (1u<<16);                  /* DAC_CTL DEN1 = enable DAC1 */
        REG(0x40007400u) |= (1u<<17);                  /* DBOFF1 = DAC1 output BUFFER OFF (hi-Z), matching stock
                                                        * (stock's DAC init writes DAC_CTL=0x00030003). Buffer on
                                                        * (low-Z) shunts the AC modulation on the reference/VCTCXO
                                                        * node and attenuates the two-point modulation's slow leg. */
        REG(0x40007414u) = (uint32_t)g_trim_dac1;      /* DAC1 R12DH1 */
    }
}

static uint32_t g_tx_band_refused = 0;   /* keys refused by the TX window (rf_tx_carrier) */
#include "batt.h"                         /* BATT_LOW_CV — stock's 0x259 */
static volatile uint16_t g_batt_cv;       /* adc.inc.c (included later): the averaged battery reading, cV; 0 = none yet */
static uint32_t g_tx_batt_refused = 0;   /* new keys refused for a battery below stock's 6.01 V (rf_tx_carrier) */
static uint32_t g_cur_khz = 145500u;   /* last frequency rf_tune() landed on — for the status display */
/* The channel frequency: what `rf freq`, the channel knob, the boot record and the menu's Frequency row set, and what
 * radio_cfg STORES. Distinct from g_cur_khz on purpose: every tune writes g_cur_khz, hops and the pairing rendezvous
 * included, so storing g_cur_khz would save a hop channel as the radio's frequency (likely with store-on-change, which
 * saves after any menu edit). Hops and parks never write this one. 0 = not set yet (the stored record then falls back
 * to the live tune). */
static uint32_t g_chan_khz = 0u;
/* The channel's FM TX split as stock stores it: an OFFSET from the receive frequency, so every receive change (the
 * Frequency row, the knob, a channel select, `rf freq`) moves the TX with it, as stock's Rx Freq edit keeps the
 * offset. 0 = simplex. Set by the Tx Freq row (SET_TX_FREQ) and a channel select / boot; read by the FM over through
 * cs_tx_of. FM only: on DMR an offset is repeater operation (base-station sync), not built — the DMR key never reads
 * it. */
#include "chanrec.h"     /* cs_tx_of */
static int32_t g_chan_txoff_khz = 0;
static uint8_t  g_chan_retune = 0u;    /* FH was turned OFF: the settings service returns the radio to g_chan_khz */
static int radio_set_channel_khz(uint32_t khz, int tune_now);   /* channels.inc.c (included later) — THE channel setter */
/* Read from an earlier unit: menu_render.inc.c draws the Freq row but is included before this file, so the value
 * crosses as a function — the file's standing convention. */

/* The PA-hot stopwatch: the one true "how long did we transmit" number. `hw txlast keyed=` and `hw txstat lasted=`
 * are timed from the hold loop, so the TX-start wire, the 0x43 pump and the entire teardown fall outside them while
 * the PA is hot for all of it (measured on the encrypted relay path: hold loop 8015 ms, PA-hot 30538 ms). The PA-on
 * limit is judged against this number.
 * Instrumented here, in rf_tx_on/rf_tx_off, because they are the single owner of the PA-hot state: any path that keys
 * the PA is timed, including ones that do not exist yet, and the number cannot drift from the hardware the way a
 * per-path stopwatch can.
 * Note: g_pahot_seq increments on every un-key — an UNCHANGED seq across a key-down means the reading is STALE (the
 * same guard as g_txlast_seq). */
static volatile uint32_t g_pahot_t0  = 0;   /* g_boot_ms at the PA key. Not DWT_CYCCNT, which wraps at 35.8 s (a 60 s
                                             * key would report ~24 s in `hw txlast keyed=`) */
static volatile uint32_t g_pahot_ms  = 0;   /* last COMPLETE PA-hot window, ms */
static volatile uint32_t g_pahot_seq = 0;   /* ++ on every un-key; a repeat means STALE */
static volatile uint32_t g_pahot_seq_key = 0; /* g_pahot_seq at the key-up: "closed since the key" */
/* The stopwatch starts only on a genuine 0->1 edge of g_tx_active. rf_tx_on is re-entered mid-key, and a call while
 * already keyed is a re-assert, not a new key (the PA never went cold); restarting the clock there under-reports the
 * key. The two counters distinguish "re-asserted while hot" (onhits>1, one continuous emission) from "the PA actually
 * cycled" (offhits>1, several separate emissions), a distinction the single duration figure erases: a cycling PA is a
 * different RF envelope entirely. */
static volatile uint16_t g_pahot_onhits = 0;   /* rf_tx_on calls in this window (1 = clean) */
static volatile uint16_t g_pahot_offhits = 0;  /* rf_tx_off closes since the last genuine key */
/* PA-hot ms: the live elapsed time while keyed, the last completed window otherwise. Reading this DURING
 * a key (the console is poll-starved through a TX, so it happens) gives a partial-but-honest number
 * rather than the previous key's. */
static uint32_t pahot_ms_now(void){
    return g_tx_active ? (uint32_t)(g_boot_ms - g_pahot_t0) : g_pahot_ms;
}

/* Single carrier-detect source of truth for squelch_poll, the dashboard and the react loops. AT1846S reg 0x1B
 * high byte = RX signal level; >= CARRIER_RSSI => carrier present. Updates g_rx_carrier so
 * the status display and interlocks agree. */
#define CARRIER_RSSI 0x20u
static uint8_t carrier_now(void){
    if(!g_rf_ready) { g_rx_carrier=0; return 0; }
    uint8_t lvl = (uint8_t)(at1846_read(0x1B) >> 8);
    g_rx_carrier = (lvl >= CARRIER_RSSI) ? 1 : 0;
    return g_rx_carrier;
}

static void rf_rx_bandpath(uint32_t khz);                    /* defined below (needs g_rf1f): the RX band GPIOs */
/* Apply the AT1846S RSSI + SNR squelch thresholds from THIS unit's cal, at level g_sql_lvl, as stock's reg-0x48/0x49
 * writer does: reg 0x49 = per-unit RSSI threshold (cal_sql49, from NAND); reg 0x48 = SNR threshold whose BASE is
 * BANDWIDTH-SELECTED, not a fixed narrowband constant:
 *     narrow analog -> 0x34 - 2*level    wide analog -> 0x3e - 2*level
 *     digital       -> fixed 0x32        wide digital -> fixed 0x3c
 * Digital RX here is always 12.5 kHz (0x40xx), so digital uses 0x32; analog takes the wide or narrow base from the Band
 * width setting. (Stock's own captured analog value in g_stock_rxaudio is 0x1E39 = base 0x3e at level 1.)
 * On DMR, digital_rx_dsp_block writes its map (0x48 = 0x203E) and then calls this last, in stock's order.
 * Skipped when cal is invalid so the init defaults (reg 0x49=0x0C96) stand. */
static void rf_apply_squelch(uint32_t khz){
    if(!cal_valid()) return;
    at1846_write(0x49, cal_sql49(khz, g_sql_lvl));            /* RSSI squelch — per-unit cal */
    int s;
    if(g_mode==MODE_DMR || g_mode==MODE_DPMR) s = 0x32;       /* stock's fixed narrow-digital base */
    else { s = (g_ana_wide ? 0x3e : 0x34) - 2*(int)g_sql_lvl; if(s<0) s=0; }   /* stock: wide 0x3E / narrow 0x34 */
    at1846_write(0x48, (uint16_t)(((s & 0x1FF) << 7) | ((s-3) & 0x7F)));
}
/* The one live squelch apply: `rf sql` and the menu's Squelch (through settings_service, bus held) both call this, so
 * a level change takes effect now from either side (R-U1). */
static void rf_squelch_live(void){ rf_apply_squelch(g_cur_khz); }

/* The DMR receive DSP block and fork live here: the driver layer owns its AT1846S registers. */
/* DMR RX digital DSP block (the D878's). Stock loads this full digital block for both DMR RX and DMR TX (identical):
 * 0x32/0x33/0x34 are the demod/AGC the 4FSK correlator needs to lock. Without it DMR RX runs with the ANALOG demod/AGC
 * registers (0x32=0x4495, 0x35=0x51EC, 0x48=0x1D3B, 0x60=0x1CB8 + the analog bank 1) and does not lock. The analog
 * configuration is not just deaf but noisy — its silent control produced more false pushes than its signal cells — so
 * a run without a silent control can look like reception.
 * Measured: with the block, 16 of the 18 registers it moves land exactly on stock's digital values (0x13/0x35/0x36
 * carry RO bits); on air, signal vs a silent control under the same arm separated in 3 of 3 rounds (0 of 3 without).
 *
 * Safe for TX: digital_tx_at1846_fork rewrites every register this block touches (0x0A/0x13/0x15/
 * 0x32-0x36/0x3A/0x3C/0x3F/0x41/0x48/0x50/0x56/0x60-0x66 + the bank-1 biquads), so no RX state leaks
 * into a warm key. Note: dPMR RX also gets this block (the fork is byte-identical) but has not been validated on air:
 * do that before trusting a dPMR RX number. */

/* The frequency the block is FOR: its 0x49 squelch is per-unit per-frequency, and a crossing writes the landing band's
 * map BEFORE rf_tune moves g_cur_khz (stock's order). digital_rx_dsp_block() = this, for the current channel. */
static void digital_rx_dsp_block_at(int vhf, uint32_t khz){
    at1846_write(0x0A, 0x4381);
    at1846_write(0x13, rf_chip_1846n() ? 0xB100u : 0xA100u);   /* DSP band: A100 AT1846S, B100 AT1846N */
    at1846_write(0x15, 0x1100);
    at1846_write(0x32, 0x44D5);   /* demod (analog value 0x4495) */
    at1846_write(0x33, vhf?0x44DD:0x44D5);
    at1846_write(0x34, vhf?0x2392:0x2398); /* demod (analog value 0x2B8E) */
    /* 0x35/0x36 are not AGC. AT1846S Programming Guide v1.4:
     *   35H[15:0] tone1_freq<15:0> = tone1 frequency(Hz)*10
     *   36H[15:0] tone2_freq<15:0> = tone2 frequency(Hz)*10
     * Plain [15:0] config fields, NO read-only annotation, so readback should equal writeback.
     * 0x50A9 = 2064.9 Hz (stock's digital value, written for BOTH DMR RX and TX).
     * Note: a keyed register dump reads both as 0xA68E = 4263.8 Hz during transmit, while idle reads 0x50A9:
     * something overwrites them at key-down (0xA68E is written nowhere in this source). */
    at1846_write(0x35, 0x50A9);   /* tone1_freq (analog value 0x51EC) */
    at1846_write(0x36, 0x50A9);   /* tone2_freq */
    at1846_write(0x3C, 0x1A32);
    at1846_write(0x41, 0x4006);
    at1846_write(0x3A, 0x40C3);
    at1846_write(0x3F, 0x28D0);
    at1846_write(0x48, 0x203E);   /* (analog value 0x1D3B) */
    at1846_write(0x50, 0x010B);
    at1846_write(0x56, 0x0B02);
    at1846_write(0x60, 0x101E);   /* (analog value 0x1CB8) */
    at1846_write(0x62, 0x0A10);
    at1846_write(0x65, 0x2494);
    at1846_write(0x66, 0xEB2E);
    /* bank-1 voice-shaping biquad (digital coeffs) */
    at1846_write(0x7F, 0x0001);
    at1846_write(0x07, 0x020C); at1846_write(0x08, 0x0214);
    at1846_write(0x09, 0x030C); at1846_write(0x0A, 0x0314);
    at1846_write(0x0B, 0x0324); at1846_write(0x0C, 0x0344);
    at1846_write(0x0D, 0x1344); at1846_write(0x0E, 0x1B44); at1846_write(0x0F, 0x3F44);
    at1846_write(0x12, 0xE0EB);
    at1846_write(0x7F, 0x0000);   /* back to bank 0 */
    /* Stock's order: the map, then the squelch, so every DMR receive entry ends in stock's state. Stock's channel setup
     * runs this digital map (0x48 = 0x203E) and then the squelch (0x49 = the per-unit SQTHU formula, 0x48 = 0x192F for
     * a digital channel). 0x48/0x49 are the squelch comparator (programming guide §8); 0x30 bit3 sq_on = 0 on DMR, so
     * they gate nothing in the receive path.
     * TX: digital_tx_at1846_fork rewrites 0x48 for the key, and a keyed cross-band hop must not squelch-load. */
    if(!g_tx_active) rf_apply_squelch(khz);
}
static void digital_rx_dsp_block(int vhf){ digital_rx_dsp_block_at(vhf, g_cur_khz); }
/* dsp_on = 1 loads the D878 digital DSP block, which stock loads unconditionally for DMR RX; without it DMR RX runs
 * with the ANALOG demod/AGC registers and the 4FSK correlator never locks. Every live caller passes 1. */
static void rf_ana_subaudio_rx(void);   /* below, beside the analog receive entry */
static uint16_t g_rx_afgain = 0u;   /* 0 = stock 0x0afa; non-zero = DIAGNOSTIC override (see below) */
/* The receive fork FOR a frequency (the landing channel of a mid-call crossing, written before the rx_on edge);
 * digital_rx_at1846_fork() = this, for the channel the radio is on — ONE implementation. */
static void digital_rx_at1846_fork_at(int dsp_on, uint32_t khz){
    /* The RX sub-audio, as stock's receive entry does for every mode. Stock's channel RX entry (default branch) runs
     * the sub-audio RX setup after the 0x58/0x40 route and BEFORE the digital map, on a digital channel too: a digital
     * channel has no tone, so it takes the no-tone arm, which with STE on (factory 2) is rf_ana_subaudio_rx. Its
     * 0x58/0x3A RMWs are overwritten below / by the map, exactly as in stock's order; 0x4A/0x4D/0x4E(& 0x3FFF)/0x5B
     * survive. No stock RX path writes 0x4E = 0x2002 on a digital channel (that is the digital KEY's encoder-off, which
     * this firmware's key already writes). Gate: check_analog_stock rule 7. */
    rf_ana_subaudio_rx();
    if(dsp_on) digital_rx_dsp_block_at(khz < RX_DSP_SPLIT_KHZ, khz);   /* D878 digital demod/AGC DSP block FIRST.
                                                             * vhf flag: stock splits reg 0x33/0x34 at 300 MHz
                                                             * (its <200 and 200-300 arms are IDENTICAL), not
                                                             * 200. Only 222 MHz differs; 2m/70cm are the same. */
    /* reg 0x64: stock writes it on EVERY DMR channel entry = 0x2BD6 (captured from a stock radio: 7 DMR entries, all
     * identical; analog entries = 0x2AD5). It sits in the AT1846S 0x60-0x66 AGC/RSSI block; the DSP block above sets
     * 0x60/0x62/0x65/0x66, so without this 0x64 stays at its power-up default on RX and the AGC block is incomplete.
     * rf_reg64(1) computes 0x2BD6 (idx 8). Stock writes it before the demod block; matched here. */
    { uint16_t r64 = rf_reg64(1); if(r64 != 0xFFFFu) at1846_write(0x64, r64); }
    at1846_write(0x58, 0x80e5);   /* bypass voice HP/LP filters -> flat discriminator to SCT */
    at1846_write(0x40, 0x0031);   /* bit0 = enable digital/discriminator output route to SCT */
    /* D878 DMR-RX AF gain = 0x0afa — a stock-sourced value. Note: g_rx_afgain overrides it for diagnosis only. 0x44
     * sets the amplitude the SCT's 4FSK slicer sees (AT1846S discriminator -> codec IN1R -> R-ADC -> I2S -> SCT). A
     * sweep asks whether sync depends on this level at all; it is not a search for a better number. Any fix must come
     * from finding where the paths differ, not from adopting a swept value (R-R1). */
    at1846_write(0x44, g_rx_afgain ? g_rx_afgain : 0x0afa);
    at1846_write(0x30, 0x4026);   /* 12.5 kHz band mode + rx_on, bit7=0 (demod->SCT): DMR RX reg0x30=0x4026.
                                   * `audio rx` (run first) leaves the ANALOG 0x7026 (25 kHz); this forks it to the digital
                                   * 12.5 kHz bandwidth so the AT1846S filter/DSP band matches a DMR/dPMR channel. */
    if(!dsp_on){
        /* legacy path: zero the TX-DSP/mic regs (0x60-66) to kill sidetone. When the DSP block above ran,
         * it already set 0x60/62/65/66 to the digital RX values — don't clobber them. */
        at1846_write(0x60, 0);
        at1846_write(0x62, 0);
        at1846_write(0x65, 0);
        at1846_write(0x66, 0);
    }
}
static void digital_rx_at1846_fork(int dsp_on){ digital_rx_at1846_fork_at(dsp_on, g_cur_khz); }
/* The frequency the AT1846S VCO is currently calibrated + PLL-locked on (0 = unknown/invalid). Lets rf_tune skip a
 * redundant recal when re-keying on the same frequency — see the note in rf_tune. */
static uint32_t g_vco_cal_khz     = 0u;   /* (declared above rf_poweron) */
static uint32_t g_tune_reedges = 0u;     /* retunes that needed a 2nd/3rd latch edge to lock (stock no-cal freq set) */
static uint16_t at1846_read(uint8_t reg);
/* Freq-latch forensics. This latch is a READ-MODIFY-WRITE where stock's post-tune 0x30 write is ABSOLUTE (0x4006 then
 * 0x4026): if 0x30 reads back anything other than exactly 0x4026 at that instant, a different word goes out than
 * stock's. Recorded on every rf_tune; [4] flags whether the call came from the TX path.
 * [0]=0x30 at entry  [1]=0x30 at the latch  [2]=lv written  [3]=lv|0x20 written  [4]=from-TX flag */
static uint16_t g_tune_r30[5] = {0,0,0,0,0};
static uint8_t  g_tune_e78       = 1u;   /* stock's per-retune RMW clears on 0x3A/0x7A/0x79 */
static uint8_t  g_tune_latchgap  = 0u;   /* ms held between rx_on=0 and rx_on=1; stock = 0 (same ms) */
static uint16_t g_rf_lock_polls  = 0u;   /* 1 ms poll iterations spent waiting for PLL lock */
static uint16_t g_hop_r30        = 0u;   /* 0x30 as rf_hop_fast found it (is rx_on 0x20 set?) */
static uint32_t g_hop_bad30 = 0u;          /* a fast hop that read an impossible 0x30 (stray tx_on / both enables) */
/* Hop PLL-lock instrumentation: a cal-free hop is only valid inside the reach of the CURRENT calibration; beyond it
 * the loop never locks and the dwell is silent. */
/* Deadline, not a poll count: the DMR guard interval is ~2500 us and an AT1846S access measures 12 us, so this
 * ceiling is ~83 reads and leaves >1.5 ms of guard unspent. A locked loop costs ONE read (~12 us): no polls were
 * needed at any step out to +3 MHz. */
#define FH_LOCK_US_MAX 1000u
static uint32_t g_fh_nolock = 0, g_fh_lock_us = 0, g_fh_lock_us_max = 0;
static uint8_t  g_fh_hop_locked = 1u;   /* the last rf_hop_fast verdict (after any keyed re-edges) */
/* WHICH fast hop landed unlocked (the last one): from -> to kHz. The count alone cannot say whether it was a mid-call
 * hop or a cold landing about to escalate to the full retune (hop_land), nor across what span. */
static uint32_t g_fh_nolock_from = 0, g_fh_nolock_to = 0;
static uint8_t  g_fh_in_land = 0;      /* hop_land is the caller: a miss escalates to rf_tune */
static uint32_t g_fh_nolock_land = 0;  /* ... and how many of g_fh_nolock were those (the rest were mid-call: no retry) */
/* How the FH cold acquisition landed: a cheap cal-free hop vs an escalation to the full retune. Stock calibrates ONLY
 * on a real unlock (reg 0x27 is written in exactly two places in the whole D878 image: the full init, and the
 * watchdog's lock-flag-clear branch — 0 writes in a measured 4.3 h). Escalations should be rare; if they track the
 * hop count, the firmware is calibrating on a schedule again. */
static uint32_t g_fh_land_fast = 0u;   /* cold hops that landed LOCKED with no calibration */
static uint32_t g_fh_land_cal  = 0u;   /* cold hops that ESCALATED to the full rf_tune (a real unlock, or a band/class
                                        * change). Note: not "needed a VCO cal": rf_tune runs no VCO cal at vcocal=0
                                        * (the default), and every 0x05-class crossing escalates. */
static uint32_t g_fh_land_fail = 0u;   /* still not locked after the cal — genuinely deaf this dwell */
/* Hops REFUSED because they would have crossed the VHF/UHF divide, and what the APC re-apply cost. Counted, not
 * silent: a refused hop means this radio stayed put while the schedule moved, and that must be visible on the
 * screen. */
static uint32_t g_fh_bandrej = 0, g_fh_apc_us = 0;
/* The slot gate's cached APC, declared here, above rf_hop_fast, because the hop must keep it in step. It is the value
 * the TDMA gate re-applies on every RF_TIMING edge (~30 ms), so it is a SECOND copy of "what the PA drive should be":
 * a hop that re-applies DAC0 and leaves this holding the pre-hop value is overwritten by the gate within one slot. The
 * gate is armed from dmr_tx.inc.c right after the PA key, so this is live. */
static volatile uint8_t g_slotgate_apc = 0u;   /* the APC the key was made with */
static volatile uint8_t  g_slotgate_armed = 0u;   /* 1 only between TX-start and the un-key */
static volatile int g_slotgate_last = 1;    /* last RF_TIMING level driven (starts 1); hops restore drive at 1 */
/* The carrier held through this radio's off-slot: the TX LEAD-IN. A deliberate deviation from stock (R-R2), on by
 * default for hopping channels only.
 * Measured: the receiver loses the first voice frame of a burst when the carrier ARRIVES with the burst, and the slot
 * gate (stock's and this one) drives the PA only in its own 30 ms slot, so every burst begins ~1 ms after the carrier
 * appears. With the gate off on the sender (`hw slotgate off`: the carrier stays on), first-frame failures went
 * 65 / 58 of 671 -> 0 / 0 on a fixed channel, 57 / 46 of ~1002 -> 1 / 2 on burst FH, and 294 / 213 of ~4002 -> 35 / 19
 * over sustained 240 s overs, control first and last each time. But a DISARMED gate cannot run a two-band channel: a
 * keyed band change needs the off-slot's timing (rf_xband_slot_ok), which only the armed gate keeps. HOLD is the armed
 * gate with ONE difference: its fall edge leaves DAC0 and the T/R pins alone.
 *   - g_slotgate_hold = THIS over's answer, taken once at the arm from slotgate_hold_policy() (rtc_hop.inc.c): the bench
 *     override if one is set, else the user's setting (Hopping > Advanced > TX Lead-in, default Full) on a channel that
 *     HOPS. A fixed channel and a setting of Off keep stock's gating. slotgate_arm is its ONE writer.
 *   - g_slotgate_pd0  = the RF_TIMING level last SEEN: the edge detect and the off-slot test (rf_xband_slot_ok) read it.
 *   - g_slotgate_last = the level last DRIVEN. Under hold the fall is not driven, so it stays 1 — and every restore
 *     site that asks "may I drive now" (`if(!g_slotgate_armed || g_slotgate_last)`: the fast hop, the owed-drive repay,
 *     the keyed re-key's pins and drive) answers yes as soon as its own lock is in, with no edit to any of them. That
 *     turns a keyed hop's break-before-make into a carrier LEAD-IN: drive off for the retune, on at the lock.
 *   - what still drops the drive: every keyed retune (its own break-before-make), an unlocked landing (owed), the PLL
 *     repair, the un-key, a trip.
 * Stock drops DAC0 and returns PC4 / PE6 to receive on every fall. Purpose of its gating: TDMA — the other 30 ms slot
 * stays free for a second call or a repeater's reverse channel — and half the PA's on-time. What the deviation costs:
 * both slots are occupied while keyed (wrong into a repeater or on a shared DMR channel, hence hopping channels only,
 * which are this system's alone) and the PA is on about twice as long while keyed (it is rated for it: analog FM is
 * continuous). The way back: the setting, Off. Gate: check_fh_timing rule 21. */
static volatile int g_slotgate_pd0 = 1;     /* the RF_TIMING (PD0) level last seen by the gate; == g_slotgate_last unless hold */
static volatile uint8_t g_slotgate_hold = 0u;   /* 1 = this over holds its carrier through our off-slot (slotgate_arm, from slotgate_hold_policy) */
static uint8_t slotgate_hold_policy(void);  /* fwd: rtc_hop.inc.c (the setting + its bench override + "this channel hops") */
/* A keyed retune that did not lock holds the drive off, so it never radiates unlocked (seen at VHF in two-band overs).
 * The drive it would have restored is OWED here; pll_watchdog_poll pays it back the first time it sees the PLL locked
 * with tx_on high (its keyed repair is what relocks it). 0 = nothing owed. Cleared at un-key. */
static volatile uint8_t g_hop_drive_owed = 0u;
static uint32_t g_key_unlocked_held = 0u;   /* key-ups whose drive was owed: the PLL was not locked at the ramp */
static uint32_t g_hop_keyed_reedges = 0u, g_hop_keyed_held = 0u, g_hop_drive_repaid = 0u;   /* per over (TX report) */
/* voice.inc.c is #included AFTER this file and owns the effective TX APC (the per-unit cal at the selected power level,
 * already hard-capped at the band's Turbo cal). A forward declaration reaches it from the driver layer; a second
 * opinion about what the PA drive should be is exactly the defect to avoid. */
static uint8_t rf_apc_eff(uint32_t khz);
/* dac0_apc() is defined further down this file (with the PA-interlock arming it owns). Forward-declared rather than
 * moved: it is the single owner of the PA drive and every route already passes through it. */
static void dac0_apc(uint32_t code8);
static uint8_t  g_tune_idlefirst = 1u;   /* stock puts the chip idle BEFORE the freq write — see rf_tune */
static uint8_t  g_tune_from_tx = 0u;
/* TX/RX carrier-offset bias, in AT1846S freq-word LSBs (1 LSB = 62.5 Hz), applied to EVERY tune (rf_tune AND
 * rf_hop_fast), RX and TX alike. Set to 0. Do not reintroduce a shared nonzero value: an earlier +62 (+3875 Hz) was
 * compensating the per-key VCO cal_en edge pulling the carrier down (~-3.1 kHz at 440.000, measured on a spectrum
 * analyser), not a crystal error; with no per-key cal it put the radios ~4-5 kHz HIGH, off frequency for any external
 * receiver. A shared bias is loopback-neutral (the relative TX-RX offset is invariant to a shared term), so decode does
 * not show it. A residual per-unit reference error (~+1.3 kHz on one radio) belongs in rf_trim / the NAND reference
 * cal; the term stays at the freq word so a future PER-UNIT term has a home. */
#define TX_CARRIER_BIAS_LSB  0u
/* Per-key VCO cal, default 0 (off): rf_tune defers the relock to the tx_on edge and rf_tx_carrier waits for lock,
 * stock's cadence. The per-key cal_en edge pulls the reference/VCTCXO node and crushes the two-point-modulation 4FSK
 * symbol (the encrypted-voice decrypt loss). Measured with it skipped: decrypt success (kp) ~41% -> ~58%, byte-4
 * survival ~44% -> ~62%, the byte-4 gradient eliminated, and the carrier survives (n=2). `rf vcocal 1` restores the
 * per-key cal for an A/B. Note: a key must not go out unlocked — an unlocked AT1846S radiates nothing (see below).
 * Qualified on DMR TX at 440 MHz on a fixed channel; cold-start first key, FH, analog and absolute frequency still
 * to confirm. */
static uint8_t  g_rf_force_vcocal = 0u;
/* Stock's VCO calibration is the reg 0x27 triple, and stock does recalibrate — lazily, from a background watchdog, so
 * a retune capture shows no cal on the wire. Stock's watchdog polls reg 0x0d every 100 ms through RX and keyed TX:
 *     if (...guards...) { rearm(100ms);
 *       if (read(0x0D) & 0x8000) == 0) {              // PLL UNLOCKED
 *          ... or ...   write(0x27,0x74a4); delay_ms(10); write(0x27,0x7ca4); write(0x27,0x6ca4); }}
 * That triple is byte-identical to the one stock's full init issues at boot right after the chip_cal_en edge — so 0x27
 * is the calibration TRIGGER, and stock re-issues it whenever the lock flag drops.
 * Note: the bench relock measurements once recorded here were taken while the init still wrote reg 0x0F=0x8C24 (the
 * AT1846N-only write, see g_rf_init_1846n_only), which alone stops the PLL locking at 430-450 MHz on these AT1846S
 * units; they are not evidence about stock's design.
 * Why an unlocked key radiates nothing: AT1846S programming guide 24H[15] pll_lock_det_sel = 0 (the chip reads
 * 0x24=0x0045) = "if PLL unlock, AT1846S will SHUTDOWN RF signal". */
static void at1846s_vco_cal_reg27(void){
    at1846_write(0x27, 0x74A4); rf_msdelay(10);   /* stock: delay_ms(10) between the first and second */
    at1846_write(0x27, 0x7CA4);
    at1846_write(0x27, 0x6CA4);
}
/* TX safety: the `| 0x0020` below forces rx_on. That is right when calibrating from RX/idle, but while KEYED it would
 * set rx_on WITH tx_on still set — a simultaneous TX+RX enable that stock never commands. Enable bits are asserted
 * only when not keyed; the keyed repair path uses the 0x27 triple instead (see pll_watchdog_poll), which touches no
 * enable bits — likely why stock's runtime watchdog uses the triple rather than a cal_en edge. */
static void at1846s_vco_cal_calen(void){
    uint16_t r = at1846_read(0x30);
    uint16_t m = (r & 0x0040u) ? r : (uint16_t)(r | 0x0020u);      /* keyed: leave enables exactly as-is */
    at1846_write(0x30, (uint16_t)(m & ~0x0002u)); rf_msdelay(1);   /* chip_cal_en = 0 */
    at1846_write(0x30, (uint16_t)(m |  0x0002u)); rf_msdelay(5);   /* chip_cal_en = 1 -> start VCO cal */
}
/* The two calibrations are NOT equivalent on this chip. Both relock a PLL that an rx_on cycle has unlocked, but keyed
 * (same build, same primed key, 8 s at 439.000): the chip_cal_en edge left all four PLL status reads LOCKED with a
 * gated carrier (24.3 dB contrast, 60.00 ms period / 29.40 ms on); the 0x27 triple left three of four UNLOCKED and no
 * RF. The cal_en edge leaves the synthesiser in a state that survives hw_apply's 0x30=0x4006 and the tx_on enable; the
 * triple does not. Stock's triple is a REPAIR for a chip already in the right state, not a substitute for the cal_en
 * calibration, so rf_tune's cal is the cal_en edge and the triple stays the PLL watchdog's repair. (Measured while the
 * init still wrote the AT1846N-only 0x0F; see above.) */
static uint32_t g_vco_cal_n = 0;   /* rf_tune full VCO cals since boot; stock: 0 in 4.3 h. `rf pllwd` */
static void at1846s_vco_cal(void){ at1846s_vco_cal_calen(); }
/* The minimal hop: four register accesses and nothing else — freq hi, freq lo, drop the latch enable, restore it.
 * No VCO cal, no settle delay, no lock poll. ~12 us per access => ~48 us, against DMR's ~2500 us guard interval.
 * Each omission is measured:
 *   no cal        one cal locks across +3 MHz, 12 of 12 steps (a cal'd retune 11552 us -> 3930 us)
 *   no lock poll  the PLL is locked on the FIRST read at every step
 *   no msdelay    rf_tune's 3.93 ms is TWO rf_msdelay(1) calls (each also servicing USB CDC), not the chip; the bus
 *                 is ~0.12 ms of it.
 * Note: READ-MODIFY-WRITE ON 0x30, deliberately. During a keyed TX that register carries tx_on (0x4046); writing
 * rf_tune's literal base|0x0026 would CLEAR IT AND UN-KEY THE PA. This preserves whatever enables are live and toggles
 * only the latch bit, so it is safe to call in either direction.
 * Note: reg 0x0D[15] "locked" is not "settled to spec". */
/* The band guard, and why it REFUSES rather than escalates.
 *
 * The hazard is wrong PA drive. A mid-call hop happens WHILE THE PA IS KEYED, and DAC0 holds the APC latched at
 * key-down for the band it was on then. cal_apc() reads a different NAND table either side of RF_BAND_SPLIT_KHZ, so a
 * VHF<->UHF hop would drive one band's PA with the other band's code. In-band that is benign (the ftab is nearly
 * flat); across the split it is a different calibration entirely.
 *
 * APC is only one of the things this path does not do. It is the FAST path by construction: it writes 0x29/0x2A and
 * re-latches, and deliberately skips
 *   · the VCO calibration  — a ~290 MHz step is far outside the reach of the cal in force, so the loop would not lock;
 *   · reg 0x1F             — the band mux / external LNA-PA select (rf_rx_bandpath);
 *   · DAC0                 — the APC, above.
 * (reg 0x05, the sub-band filter, is written on every fast hop within a band.) An APC re-apply alone would leave a
 * radio keying through the wrong filter and the wrong front end, unlocked, so this path REFUSES the hop and counts it.
 *
 * Refusing is deterministic and symmetric, which makes it safe for the link: both radios derive the same channel from
 * the same seed and counter, so both refuse the same hop and both stay where they are.
 *
 * A band change goes to the FULL retune instead: receiving, hop_land/rf_tune + the band's RX map (~4.1-4.3 ms, none
 * unlocked); keyed, rf_xband_keyed() in the off-slot. Measured: 60 s encrypted overs on a 440.000/145.500 plan, the
 * TX trail crossing the divide mid-over, 1002 relayed, 951 delivered, 0 faults. */
/* Returns 1 if the radio MOVED, 0 if the hop was refused. The return is load-bearing: the caller counts hops,
 * publishes the live channel and appends to the on-screen trail. A refused hop reported as a hop would display a
 * frequency the radio is NOT on — a stale latch that reads like a live measurement. */
/* Stock's post-retune backoff. Stock never judges a PLL that a retune has just disturbed: its watchdog runs only when
 * a backoff counter is 0, and BOTH the watchdog itself AND the channel-entry state machine re-arm that counter to 10 —
 * a suppression window on both sides of a retune.
 * The constant is stock's: the poll cadence measures 100.001 ms on a stock D878 (n=1650, p10 99.992 / p90 100.064),
 * and the counter is reloaded with 10, so its tick is 10 ms and 10 ticks = 100 ms of suppression. The end-to-end gap
 * after a stock retune measures 327.6-328.1 ms (n=3), but that is channel-entry work PLUS this backoff: 100 ms is the
 * constant and 328 ms the observation. Do not "correct" this to 328 (check_pllwd_backoff pins it).
 * Without it the watchdog judges the PLL mid-relock and re-reports the retune's OWN failure as a second,
 * differently-named fault (E-0302 landing 5-10 ms behind an E-0303).
 * Bounded by construction: this is a deadline, never a flag. It expires on its own, so it cannot silently disable the
 * watchdog for the rest of the session. The skips are COUNTED and reported by `rf pllwd`, so a hold that somehow
 * became permanent is visible. A slow lock (E-0305, ~220 ms) is a separate matter; the post-repair backoff below
 * breaks its 50 ms cascade. */
#define PLLWD_RETUNE_HOLD_MS 100u
static uint32_t g_pllwd_hold_until = 0u;   /* g_boot_ms deadline: watchdog stays quiet until then. Not k_ticks, which is
                                            * frozen pre-kernel: in ESC-recovery mode the hold would never expire, the
                                            * watchdog never run again and an owed drive never be repaid */
static uint32_t g_pllwd_held       = 0u;   /* polls skipped because a retune had just run */
/* The other half of stock's window. Stock suppresses the watchdog on BOTH sides of a retune: the deadline above covers
 * AFTER, and a "channel entry in progress" flag covers DURING. A deadline alone is not enough: it is armed only when
 * rf_tune_run() RETURNS, and a failing retune sits in a 100x1 ms lock poll before that (E-0303 and E-0302 then land 1
 * ms apart). A retune that takes longer than the backoff cannot be covered by a backoff that starts when it ends. Note:
 * a FLAG, NOT A DEADLINE — the one place that is safe: it is set and cleared in rf_tune()'s wrapper with NO early
 * return between the two, so the pair is structurally balanced and cannot leak. Everywhere else the hold stays a
 * deadline, because a leaked flag would silently disable the watchdog for the session. The skips are counted either
 * way, so a stuck flag shows up as `held` climbing with `checks` flat. */
static uint8_t  g_pllwd_tuning     = 0u;   /* 1 while a retune is IN FLIGHT (stock's channel-entry flag) */
static void pllwd_retune_hold(void){ g_pllwd_hold_until = g_boot_ms + PLLWD_RETUNE_HOLD_MS; }

static uint16_t g_rf1f;                                     /* fwd: the 0x1F shadow (defined with rf_bandpath) */
static uint16_t rf_gpio7_tx(uint16_t w, uint32_t khz, int tx);   /* fwd */
static int rf_hop_fast(uint32_t khz){
    /* The guard is first, before any register is touched: a half-applied cross-band retune is worse than a refused
     * one. */
    if((khz >= RF_BAND_SPLIT_KHZ) != (g_cur_khz >= RF_BAND_SPLIT_KHZ)){
        g_fh_bandrej++;
        return 0;                     /* stay on the current channel; g_cur_khz unchanged */
    }
    /* Order for a RECEIVE hop: write the frequency while rx_on is LOW. Writing 0x29/0x2A with rx_on still high and then
     * toggling latches nothing — the registers are written, the latch fires (a real 1->0->1 edge), and the RF does not
     * move (measured: RSSI held at 9051 against a ~46-53 noise floor while nominally 600 kHz away). rf_tune's idle
     * latch drops rx_on first, the frequency is written while the receiver is disabled, and raising rx_on latches it.
     * A KEYED hop is the other way round, by measurement: see the latch below. */
    /* Break-before-make on the drive, the discipline PE5/PE6 already use and what the TDMA slot gate does every 30 ms:
     * the PA must not be driven while the synthesiser is moved and re-latched. Only when KEYED (with the PA off it
     * would only cost two DAC writes on the RX hop path). */
    /* Latched, not re-tested: g_tx_active is volatile and the drop and the restore MUST agree about whether this hop
     * was keyed. Testing it twice could drop the drive and never put it back. */
    uint8_t  apc_was = 0;
    uint32_t apc_cyc = 0;
    /* Zero the slot gate's cached drive too, not only DAC0. The EXTI0 slot gate re-applies g_slotgate_apc on every
     * RF_TIMING rise (slotgate_tick); with only DAC0 zeroed, a rise during the retune + lock wait (up to 1 ms + two
     * keyed re-edges) would drive the PA while the synthesiser moves — breaking "never radiate unlocked" from the ISR.
     * rf_xband_keyed does the same. */
    if(g_tx_active){ apc_was = 1; uint32_t a0 = DWT_CYCCNT; g_slotgate_apc = 0u; dac0_apc(0); apc_cyc += DWT_CYCCNT - a0; }
    uint32_t word = khz * 16u + TX_CARRIER_BIAS_LSB;      /* same units + shared bias as rf_tune (now 0) */
    uint16_t r = at1846_read(0x30);                        /* keep the LIVE enables (tx_on included) */
    g_hop_r30 = r;                                         /* what the latch actually saw */
    /* Toggle whichever enable is live. A keyed TX reads 0x4046 — tx_on (0x40) SET and rx_on (0x20) CLEAR (the TX key
     * writes 0x4006 -> 0x4046). Toggling rx_on there would be a no-op: clearing a bit that is already 0 gives no edge
     * and latches nothing. One implementation, both directions: drop the enable that is actually asserted, write the
     * frequency while the synthesiser is idle, then restore the exact word. */
    /* A 0x30 the radio could never legitimately hold is corrected, not toggled: a RECEIVE hop that read tx_on up (a
     * glitched 0xFFFF read, a stray enable) would restore tx_on and rx_on together, leaving the RFIC in TX on a
     * receiving radio; a KEYED hop that read both keeps tx_on only. A keyed TDMA gap (tx_on legitimately low) is
     * untouched. */
#ifndef HOP_FAULT_TRUST_R30     /* fault injection (R-C3): skip the impossible-0x30 correction */
    if(!apc_was && (r & 0x0040u)){ g_hop_bad30++; r = (uint16_t)((r & ~0x0040u) | 0x0020u); }
    else if(apc_was && (r & 0x0060u) == 0x0060u){ g_hop_bad30++; r = (uint16_t)(r & ~0x0020u); }
#endif
    uint16_t en = (uint16_t)((r & 0x0040u) ? 0x0040u : 0x0020u);   /* tx_on when keyed, else rx_on */
    /* The reference trim follows the frequency, FIRST, as every stock retune does: stock's minimal retune and its
     * channel entry both set the PA6/TIMER2_CH0 duty + DAC1 before the frequency, and rf_tune_run writes rf_trim first
     * for the same reason. Without it a fast hop keeps the duty of the last full retune (measured 532-1093 counts off
     * across a UHF plan: at ~0.12 Hz/count, ~60-130 Hz of carrier/LO error per radio — inferred, not measured per
     * channel). MMIO only (no I2C), so it costs the hop nothing measurable.
     * Except a BURST hop, which HOLDS the trim — a deliberate deviation, by measurement (R-R2). Re-trimming every 30 ms
     * burst stepped the PA6 duty by up to ~3000 counts per burst into the varactor's RC filter, a timescale stock never
     * runs (it retunes per channel change): whole-UHF burst FH 94.5 / 88.0 % / a call that never joined, against
     * 98.3 / 94.6 / 95.1 % holding it, fixed controls 98.5-98.7 % both ways (n=3 per arm). Inference (not observed):
     * the reference cannot settle inside a burst, and a moving reference costs more than a static ~100 Hz error. The
     * burst engine sets g_bfh_live before each burst retune and clears it before the park, so the call holds the trim
     * of its rendezvous landing (a dwell hop, trimmed), and dwell / cold / park hops trim as stock does. */
    if(!g_bfh_live) rf_trim(khz);
    if(apc_was){
        /* A KEYED hop writes its frequency first, then drops and raises tx_on with nothing between. Dropping tx_on puts
         * a click on the codec's microphone input line, the encoder codes it, and its size grows with the time tx_on is
         * off. Measured in the transmitter's encoder output, nobody speaking (floor -28 dB): drop, 0x05 / 0x29 / 0x2A
         * inside the gap, raise -> +15.4 / +17.2 dB on every hopping burst; this order -1.6 dB, the far end receiving
         * 95.7 % against 94.5 / 96.1 %. Also measured (far end): with the enable up and NO drop the transmitter does
         * not move (10.7 %); a chip_cal_en pulse instead does not move it either (5.0 %, PLL faults); 0x05 ahead and
         * the frequency words inside the gap fails (20.2 %). So the words go in with tx_on UP and the drop + raise
         * latches them. (The receive order below was measured on a receive hop and is unchanged.)
         * Not from stock: stock never retunes a keyed transmitter (R-R2). Way back: git revert. Gate: check_fh_timing
         * rule 22. */
        at1846_write(0x05, rf_band05(khz));                /* the sub-band filter follows the frequency, every hop */
        at1846_write(0x29, (uint16_t)((word >> 16) & 0x3FFFu));
        at1846_write(0x2A, (uint16_t)(word & 0xFFFFu));
        at1846_pulse30((uint16_t)(r & ~en), r);            /* drop + raise: ONE masked pair on the fast clock, nothing between */
    } else {
    at1846_write(0x30, (uint16_t)(r & ~en));               /* enable = 0 — writes land while idle */
    /* The sub-band filter follows the frequency, as stock's frequency set does (it writes 0x05 on EVERY set). The class
     * changes INSIDE a band, not only across the VHF/UHF divide: a UHF hop set spanning 433.0-434.0 straddles the
     * class-2 window 432.3025-433.3000 MHz (433.000-433.300 -> 0x8643, 433.3125 up -> 0x8763). One more write in the
     * idle window. */
    at1846_write(0x05, rf_band05(khz));
    at1846_write(0x29, (uint16_t)((word >> 16) & 0x3FFFu));
    at1846_write(0x2A, (uint16_t)(word & 0xFFFFu));
    at1846_write(0x30, r);                                 /* enable = 1 -> LATCHES 0x29/0x2A */
    }   /* (the latch: keyed order above, receive order here) */
    /* Check that the synthesiser actually locked. This path deliberately skips the VCO calibration (that is what makes
     * it ~121 us instead of ~11.5 ms), so it is valid only as far as the current calibration reaches; retuning and
     * assuming the PLL followed would be an unchecked device operation (R-C2). Inside a small hop set the loop relocks
     * immediately (12 of 12 locked with no polls at every step out to +3 MHz from 440.000), but this is exactly what
     * would break silently the moment a hop set is widened past the cal's reach.
     * Bounded in time, not in polls: a poll count is a guess about bus speed (400 polls at the measured 12 us/access is
     * ~4.8 ms, nearly double the ~2.5 ms DMR guard interval); a deadline is not. */
    {
        uint32_t l0 = DWT_CYCCNT;
        int locked = 0;
        while(((DWT_CYCCNT - l0) / CYC_PER_US) < FH_LOCK_US_MAX){
            if(rf_pll_locked()){ locked = 1; break; }
        }
        g_fh_lock_us = (uint32_t)((DWT_CYCCNT - l0) / CYC_PER_US);   /* time SPENT (the hop-timing cost), locked or not */
        /* the worst LOCK is over hops that LOCKED: a deadline expiry is a nolock, not a slow lock */
        if(locked && g_fh_lock_us > g_fh_lock_us_max) g_fh_lock_us_max = g_fh_lock_us;
        if(!locked){ g_fh_nolock++; g_fh_nolock_from = g_cur_khz; g_fh_nolock_to = khz; if(g_fh_in_land) g_fh_nolock_land++; }   /* landed UNLOCKED within the deadline */
        /* KEYED: two more latch edges (rf_tune's and rf_xband_keyed's rule — the lock is bimodal, a fresh edge is a
         * fresh try), drive still at 0. A receive hop is NOT re-edged: its misses are slow locks (no E-0302 follows,
         * delivery unharmed), and an edge would restart them. */
        for(int edge = 1; !locked && apc_was && edge < 3; edge++){
            at1846_write(0x30, (uint16_t)(r & ~en));
            at1846_write(0x30, r);
            g_hop_keyed_reedges++;
            uint32_t l1 = DWT_CYCCNT;
            while(((DWT_CYCCNT - l1) / CYC_PER_US) < FH_LOCK_US_MAX){ if(rf_pll_locked()){ locked = 1; break; } }
        }
        g_fh_hop_locked = (uint8_t)locked;
    }
    if(khz != g_cur_khz) g_dmr_primed = 0u;   /* as rf_tune_run: a prime names one frequency */
    g_cur_khz = khz;
    /* A RECEIVE hop re-asserts the receive band word (reg 0x1F). rf_tune() sets it (rf_rx_bandpath) and the TX key
     * replaces it with the TRANSMIT word (rf_bandpath(khz,1): T/R switch gpio3 and PA branch gpio5 in their TX
     * positions). With FH on, every receive landing is this cal-free hop, so without this write the radio receives with
     * the TX word latched (measured idle: 0x1F = 0x9EB2, the UHF TX word 0x9EA2 + GPS, vs 0x9AF3 = RX word 0x9AE3 + GPS
     * with FH off), heard as the receiving radio's own mic howling in its speaker. Only when the RECEIVER is the live
     * enable: a keyed hop keeps the TX word. Same band guaranteed (the cross-band guard above), so this is one register
     * write. Gated: check_fh_timing. */
    /* "The receiver is the live enable" is decided by apc_was (g_tx_active, latched above), NOT by the 0x30 readback:
     * DMR TX is TDMA and tx_on is legitimately LOW between bursts, so a keyed hop landing in a gap would read
     * en == rx_on and write the RECEIVE band word (T/R switch + PA branch to RX) into reg 0x1F for the rest of the
     * over. */
    if(!apc_was && en == 0x0020u) rf_rx_bandpath(khz);
    /* ...and a KEYED hop keeps the TX word but not its frequency-switched part: gpio7 [15:14] is 11 on TX
     * 165.000-300.000 MHz and 10 elsewhere (as stock sets it at the key). A 160-170 MHz plan keyed at 160 and hopped to
     * 170 would transmit with 10 where stock uses 11. Re-evaluate those two bits only (one write, only when they
     * change). */
    if(apc_was){ uint16_t w7 = rf_gpio7_tx(g_rf1f, khz, 1); if(w7 != g_rf1f){ g_rf1f = w7; at1846_write(0x1F, w7); } }
    /* Re-apply from the NEW frequency's calibration — after g_cur_khz moves, never before. rf_apc_eff(khz) reads the
     * per-unit cal at the selected power level for this frequency, and dac0_apc() then clamps against
     * rf_apc_turbo_cap(g_cur_khz), so both the value and its ceiling follow the new frequency only because the
     * assignment above has already happened. The other order would apply the OLD band's ceiling to the NEW band's
     * value.
     * With the guard above an in-band hop moves the ftab index by a few MHz at most; this stays as defence in depth:
     * if the guard is ever lifted or a new caller appears, the drive still follows the frequency. */
    if(apc_was){
        uint8_t a = rf_apc_eff(khz);
        uint32_t a0 = DWT_CYCCNT;
        if(g_fh_hop_locked){
            /* Restore the drive only in this radio's ON-slot. A hop landing in the OFF slot (PD0 low, about half of all
             * keyed hops) must not put full APC on a PA whose antenna switch slotgate_tick has already set to RX
             * (PE6=0) with the RX front end on (PC4). Set the gate's cached value first and decide under PRIMASK, so
             * the EXTI0 ISR cannot interleave: in the on-slot (or with the gate disarmed) drive now; in the off-slot
             * the gate drives it on the next rise — rf_xband_keyed's rule. Gate: check_fh_timing.py rule 5. */
            uint32_t pm; __asm__ volatile("mrs %0, primask\n\tcpsid i" : "=r"(pm) :: "memory");
            g_hop_drive_owed = 0u;     /* a locked hop pays the drive itself: a debt left from an
                                        * earlier unlocked hop would otherwise be "repaid" ~100 ms later by
                                        * pll_watchdog_poll at THAT hop's APC (another band's level on a cross-band
                                        * plan). Gate: check_fh_timing */
            g_slotgate_apc = a;
            if(!g_slotgate_armed || g_slotgate_last) dac0_apc(a);
            __asm__ volatile("msr primask, %0" :: "r"(pm) : "memory");
        } else {                       /* never radiate unlocked: hold off, owe it (pll_watchdog_poll repays) */
            g_slotgate_apc = 0u; g_hop_drive_owed = a; g_hop_keyed_held++;
            fault_note(E_RF_TUNE, (uint8_t)((khz/1000u) >> 8), (uint8_t)(khz/1000u), 3);
        }
        apc_cyc += DWT_CYCCNT - a0;
    }
    /* The PA-runaway deadline is not restarted by this, by design. dac0_apc() arms the hard PA-on cap only on the
     * 0 -> non-zero EDGE (`!g_keydown_armed`) and never disarms on 0, so the slot gate's 30 ms slam-to-zero cannot keep
     * pushing the deadline out. A hop's break-before-make has the same shape and inherits the same protection: the cap
     * still fires measured from the original key-down (verified on hardware at 195000 ms). */
    /* Both edges, because both sit inside the caller's hop-timing span. g_fh_us means THE RETUNE (~121 us); letting the
     * drive writes leak into it would silently redefine a number with the same name. The caller subtracts this. */
    g_fh_apc_us = (uint32_t)(apc_cyc / CYC_PER_US);
    pllwd_retune_hold();              /* a hop IS a retune — see pllwd_retune_hold() */
    return 1;
}

/* The lock verdict is captured at the chokepoint, not the call site. rf_tune() returns 0 when the PLL never locked,
 * and about a dozen callers (hop_tune, audio_boot_seq / the analog paths, engine hw_apply, chan_off...) discard that
 * verdict, so a retune that silently failed would leave the radio DEAF with only the 100 ms PLL watchdog noticing,
 * after the fact. Fixing each call site is the call-site rule devcheck.inc.c rejects ("report at the CHOKEPOINT every
 * operation already passes through"), and the next caller would forget again. So the failure is recorded HERE: every
 * caller inherits it, checked or not (R-C2), and the return value stays for any caller that can RECOVER (none does
 * yet). Recording it is not the same as recovering from it.
 * A retry that then succeeds does not erase this: attempt 1 really did fail. Context a/b = the frequency in MHz
 * (16-bit, lossless: 440 -> 01/b8). */
static uint32_t g_rf_tune_fail = 0u;   /* retunes that ended without PLL lock (all callers) */
/* WHICH retune failed — the fault context alone cannot say. E_RF_TUNE's context is the frequency in MHz, so 440000,
 * 440025 and 440175 all encode as 01/b8: it distinguishes neither the hop channel from the base nor one call site from
 * another. Four different call sites retune to 440 MHz during boot alone (chan_boot -> chan_load, chan_sync_to_khz,
 * boot_arm_service -> dmr_drv_enter, and the analog entry). The caller tag records FILE and LINE, because a line
 * number alone is a different place in every file. Warning: do not take the address of rf_tune (it is a macro). */
static uint16_t    _rf_tune_line = 0;
static const char *_rf_tune_file = 0;
static uint16_t    g_rf_tf_line  = 0;      /* caller of the LAST retune that never locked */
static const char *g_rf_tf_file  = 0;
static uint32_t    g_rf_tf_khz   = 0;      /* and the exact kHz it was aiming at (not MHz-rounded) */
static uint32_t    g_rf_tf_ms    = 0;
static int rf_tune_nolock(uint32_t khz){
    g_rf_tune_fail++;
    g_rf_tf_file = _rf_tune_file; g_rf_tf_line = _rf_tune_line;   /* WHO asked for this tune */
    g_rf_tf_khz  = khz;                                           /* exact kHz — the fault only has MHz */
    g_rf_tf_ms   = g_boot_ms;
    uint32_t mhz = khz / 1000u;
    fault_note(E_RF_TUNE, (uint8_t)(mhz >> 8), (uint8_t)mhz, 0);
    return 0;
}
static int rf_tune_run(uint32_t khz){
    if(khz != g_cur_khz) g_dmr_primed = 0u;                   /* retune invalidates the DMR channel prime:
                                                               * the canon carries the PER-FREQUENCY modulator
                                                               * cal (0x39 tail, MOD_GAIN), so a prime taken on
                                                               * another frequency is not valid here. */
    g_tune_r30[0] = at1846_read(0x30);                        /* 0x30 as rf_tune is ENTERED */
    g_tune_r30[4] = g_tune_from_tx;
    g_cur_khz = khz;                                          /* remember it for the dashboard */
    /* Chip idle first: stock's retune SHAPE, not just its values. Stock's channel retune opens with the band-mode RX
     * idle (0x30 = 0x4006 -> rx_on = 0), configures everything while the chip is idle (band path, gains, 0x58/0x40,
     * squelch, and the frequency set's 0x05/0x29/0x2A), and only at the very end brings rx_on back up with its
     * post-tune latch. So the frequency changes with the synthesiser DISABLED and is then enabled — not written into a
     * running, locked PLL and cleaned up by a pulse afterwards. `rf idlefirst 0` A/Bs it. */
    if(g_tune_idlefirst){
        /* 0x4006 in EVERY mode: stock's idle (which both its RX entry and its key open with) writes 0x4006 (0x4016 when
         * a factory flag is set; factory 0) whatever the bandwidth — only the latch pair carries the 25 kHz bits
         * 0x7xxx. */
        uint16_t idle = 0x4006u;
        at1846_write(0x30, idle); rf_msdelay(1);
    }
    /* Stock's three read-modify-write clears, performed on EVERY retune right after the RX idle (stock's TX-on state
     * machine runs them too, so they are on both paths):
     *     0x3A = (0x3A & 0x8fff) | 0x4000      bits[14:12] := 4
     *     0x7A =  0x7A & 0x7fff                clear bit15
     *     0x79 =  0x79 & 0x3fff                clear bits[15:14]
     * (g_rf_init writes 0x79 once and never touches 0x7A.) `rf e78 0` A/Bs it. */
    if(g_tune_e78){
        uint16_t v;
        v = at1846_read(0x3A); at1846_write(0x3A, (uint16_t)((v & 0x8FFFu) | 0x4000u));
        v = at1846_read(0x7A); at1846_write(0x7A, (uint16_t)(v & 0x7FFFu));
        v = at1846_read(0x79); at1846_write(0x79, (uint16_t)(v & 0x3FFFu));
    }
    rf_trim(khz);                                             /* per-unit reference-trim PWM (on-frequency RX+TX) */
    (void)at1846_write_v(0x05, rf_band05(khz), 0);              /* band / sub-band select (spur windows), verified:
                                                                * rf_tune already costs ms, so a readback is
                                                                * affordable here (NOT in the ~121 us rf_hop_fast
                                                                * path — see at1846_write_v's header). A bad band
                                                                * select is E_RF_WRITE, not silent. */
    rf_rx_bandpath(khz);                                       /* reg 0x1F: external-LNA select + T/R=RX */
    /* Stock writes 0x1F on BOTH sides of the latch (before the frequency and after), so writing it before is not a
     * divergence. (Moving it after the latch edge made no difference to first-edge misses.) */
    uint32_t word = khz * 16u;                                 /* AT1846S 1/16-kHz units (1 LSB = 62.5 Hz) */
    /* The carrier bias (TX_CARRIER_BIAS_LSB, now 0; see the #define) applies to RX and TX alike: a reference error is
     * shared by both, which tune through this same word. A TX-only bias puts the TX on frequency while the RX LO stays
     * off, so a radio can no longer frame-sync its peer (in loopback the two equal errors cancel; a TX-only correction
     * breaks that). Biasing both puts each radio absolutely on frequency, right for loopback and for an external
     * receiver. */
    word += TX_CARRIER_BIAS_LSB;   /* now 0 (see the #define). Unconditional, not `if(g_tune_from_tx || g_tx_active)`:
        * hw_apply's final hw_converge_locked() can re-tune F_FREQ without g_tune_from_tx and would overwrite a
        * TX-only bias; an unconditional bias is immune to that re-tune by construction. */
    at1846_write(0x29, (uint16_t)((word>>16)&0x3FFFu));        /* freq high (write-only) */
    at1846_write(0x2A, (uint16_t)(word & 0xFFFFu));            /* freq low  (write-only) */
    /* FREQ LATCH: pulse rx_on 0->1 to LATCH the write-only 0x29/0x2A. Without it the words never take and the AT1846S
     * stays at its default ~136.58 MHz (measured: `rf tx 145500` transmitted at 136.5812 MHz). A cal_en pulse does NOT
     * latch the frequency: it recalibrates the VCO at the un-latched default and the PLL locks there. Stock latches a
     * key via the 0x30 tx_on pulse (0x4006->0x4046) after its frequency set. */
    /* Absolute and mode-dependent, stock's form, not a read-modify-write. Stock's post-tune writes absolute values
     * chosen by the channel:
     *     digital: 0x30=0x4006 then 0x4026     analog: 0x30=0x7006 then 0x7026
     * bits13:12 are filter_band_sel + band_mode_sel (1 = 25 kHz, 0 = 12.5 kHz), so stock ESTABLISHES the correct
     * bandwidth as part of the latch. A read-modify-write propagates whatever was already there (measured: entering
     * rf_tune from the DMR TX path, 0x30 read back 0x7026, so a DMR channel was latched and relocked in 25 kHz
     * mode). */
    { uint16_t base = rf_bw_base();
      uint16_t off  = (uint16_t)(base | 0x0006u);               /* rx_on = 0 */
      uint16_t on   = (uint16_t)(base | 0x0026u);               /* rx_on = 1 -> LATCH 0x29/0x2A */
      g_tune_r30[1] = at1846_read(0x30); g_tune_r30[2] = off; g_tune_r30[3] = on;
      /* No gap between rx_on=0 and rx_on=1: stock's two writes land in the same millisecond. Holding rx_on low for
       * 1 ms may be long enough for the synthesiser to power down and need reacquisition where stock's coasts
       * through. `rf latchgap <ms>` A/Bs it (0 = stock). */
      at1846_write(0x30, off); if(g_tune_latchgap) rf_msdelay(g_tune_latchgap);
      /* Not on the KEY-UP tune. Stock's key-down (captured on a real D878) writes 0x30=0x4006 first, then band / 0x05 /
       * 0x29 / 0x2A and the whole modulator block with the synthesiser IDLE, then 0x4006 -> 0x4046: there is no rx_on
       * 0x4026 at the key — the tx_on edge is what latches the TX frequency (stock keys repeater splits this way). An
       * rx_on pulse here starts an RX-side VCO relock that rf_tx_carrier cuts off ~1 ms later when it idles the chip
       * and keys, starting the tx_on relock on top of it; on one radio that relock then outran rf_tx_carrier's 300 ms
       * wait on 5 of 16 keys (tx_key 870 ms vs ~285, ~10 frames lost, half the rest corrupt on air).
       * RX retunes keep the pulse: stock's post-tune does exactly 0x4006 -> 0x4026. */
      if(!(g_tune_from_tx && !g_rf_force_vcocal)){
          at1846_write(0x30, on);  rf_msdelay(1);
      } }
    /* per-unit RSSI/SNR squelch (reg 0x49/0x48) — RX ONLY. Also not in the KEY's tune (g_tune_from_tx): stock's key
     * writes no squelch (its tune is 0x05/0x29/0x2a only), the TX map written right after replaces 0x48 anyway, and the
     * receive entry after the over (rf_ana_rx_entry / the DMR re-arm) sets it. */
    if(!g_tx_active && !g_tune_from_tx) rf_apply_squelch(khz);
    /* VCO calibration on a retune: none by default, as stock (see below). Note: the latch pulse above (the rx_on 0->1
     * transition with chip_cal_en set) itself starts a VCO relock, so the PLL can be transiently unlocked when the
     * writes return; the code below waits that out (RX) or leaves it to the tx_on edge (the key-up tune). Returning
     * mid-relock with neither is a keyed-but-dead transmitter. `rf vcocal 1` forces the old per-retune chip_cal_en cal
     * for an A/B. */
    if(!g_rf_force_vcocal && g_tune_from_tx){
        /* KEY-UP tune: skip the per-key VCO cal and let the tx_on (0x30=0x4046) edge relock the PLL, as stock does (no
         * cal at the key). The per-key cal_en 0->1 edge pulls the reference/VCTCXO node and crushes the two-point-mod
         * eye. Do NOT poll here: the PLL is still parked on the RX freq; rf_tx_carrier waits for the tx_on relock.
         * This branch is the shipped default (g_rf_force_vcocal = 0). */
        g_vco_cal_khz = 0;
        return 1;
    }
    /* Stock's frequency set: no VCO cal on a retune. It writes 0x05, 0x29, 0x2A and nothing else; the channel entry's
     * rx_on edge (the latch pulse above) latches the word; 0x27 is written only at chip init (the same triple as
     * g_rf_init) and by the watchdog repair (AT1846N only). Measured on stock: 0 cals in 4.3 h. A cal on every
     * frequency change costs ~10 ms and its cal_en edge disturbs the reference.
     * No long poll: the lock is bimodal (by +1 ms or never), so a miss gets a second and third latch EDGE, not a longer
     * wait — ~2 ms per check, <= 3 edges, <= ~12 ms worst case (the cal path costs ~11.5 ms EVERY retune). A long poll
     * at boot also exposes a boot-arm/SCT race. Still unlocked -> E-0303, and the watchdog's RX re-entry repairs it,
     * stock's own path. `rf vcocal 1` forces the old cal for A/B (g_rf_force_vcocal). Way back: git revert. */
    if(!g_rf_force_vcocal){
        uint16_t base = rf_bw_base();
        g_rf_lock_polls = 0;
        for(int edge = 0; edge < 3; edge++){
            if(edge){                                                /* a further latch edge = a fresh try */
                at1846_write(0x30, (uint16_t)(base | 0x0006u));
                at1846_write(0x30, (uint16_t)(base | 0x0026u));
                g_tune_reedges++;
            }
            for(int i=0;i<2;i++){ if(rf_pll_locked()){ g_vco_cal_khz = khz; return 1; } g_rf_lock_polls++; rf_msdelay(1); }
        }
        if(rf_pll_locked()){ g_vco_cal_khz = khz; return 1; }
        g_vco_cal_khz = 0;
        return rf_tune_nolock(khz);
    }
    g_vco_cal_n++; at1846s_vco_cal();                          /* FORCED only (`rf vcocal 1`) */
    for(int i=0;i<100;i++){ if(rf_pll_locked()){ g_vco_cal_khz = khz; return 1; } rf_msdelay(1); }  /* poll PLL lock ~100ms */
    g_vco_cal_khz = 0;                                         /* never cache a failed lock */
    return rf_tune_nolock(khz);
}
/* The retune chokepoint. rf_tune_run() has five exits; re-arming the watchdog backoff at each of them is the per-site
 * rule this file rejects elsewhere, and the next exit added would forget. One wrapper means no exit and no caller can
 * miss it — the same reasoning that put the no-lock fault in rf_tune_nolock() rather than at ~12 call sites. */
/* The first retunes since boot, as a measurement. Stock's boot makes ONE frequency set + ONE rx_on latch edge, and
 * every latch edge is a chip auto-cal (0x30 bit1). A radio can occasionally lose the lock on one of this firmware's
 * boot re-entries at an UNCHANGED frequency, so how many latches the boot makes, and from where, is recorded here
 * rather than read off the source. First RFTL_N calls only (boot is what matters; later retunes are covered by the
 * no-lock tag + counters). Scope: rf_tune only — hop landings (rf_hop_fast) and the watchdog's RX re-entry latch
 * outside it and have their own counters. */
#define RFTL_N 16u
typedef struct { uint32_t ms, khz; const char *file; uint16_t line; uint8_t same, locked, reedges, tx; } rftl_t;
static rftl_t   g_rftl[RFTL_N];
static uint32_t g_rftl_n = 0u;             /* rf_tune calls since boot (the log keeps the first RFTL_N) */
/* And the last RFTL_N, rolling. A miss hours in (a NO-LOCK while only receiving) needs the retunes AROUND it — what
 * came before, how many extra latch edges they needed, TX or RX — which the first 16 cannot show. Same record, every
 * rf_tune, overwritten oldest-first. */
static rftl_t   g_rftl_last[RFTL_N];
static void rftl_print(const rftl_t *e){
    puts_("\n     "); putdec(e->ms); puts_(" ms  "); putdec(e->khz); puts_(" kHz  ");
    puts_(e->same ? "SAME " : "MOVE "); puts_(e->tx ? "TX " : "RX "); puts_(e->locked ? "locked" : "NO-LOCK");
    puts_(" +edges="); putdec(e->reedges); puts_("  "); puts_(e->file ? e->file : "?"); puts_(":"); putdec(e->line);
}
static int rf_tune_at(uint32_t khz){
    uint32_t tl_re0 = g_tune_reedges; uint8_t tl_same = (uint8_t)(khz == g_cur_khz);
    g_pllwd_tuning = 1u;                  /* DURING: stock's channel-entry gate (no early return below) */
    uint8_t tl_tx = (uint8_t)(g_tune_from_tx ? 1u : 0u);
    int locked = rf_tune_run(khz);
    { rftl_t e;
      e.ms = g_boot_ms; e.khz = khz; e.file = _rf_tune_file; e.line = _rf_tune_line;
      e.same = tl_same; e.locked = (uint8_t)(locked ? 1u : 0u);
      e.reedges = (uint8_t)(g_tune_reedges - tl_re0); e.tx = tl_tx;
      if(g_rftl_n < RFTL_N) g_rftl[g_rftl_n] = e;
      g_rftl_last[g_rftl_n % RFTL_N] = e; }                         /* the rolling last-RFTL_N */
    g_rftl_n++;
    g_pllwd_tuning = 0u;
    pllwd_retune_hold();                  /* AFTER:  stock's 10 x 10 ms backoff */
    return locked;
}
#define rf_tune(k) (_rf_tune_file = MON_FILE, _rf_tune_line = (uint16_t)MON_LINE, rf_tune_at(k))
/* Stock's PLL-unlock watchdog. Stock checks reg 0x0D[15] every 100 ms — in RX and right through a keyed TX — and
 * re-runs the VCO cal whenever the lock flag has dropped. Without it, a PLL that loses lock mid-call (temperature,
 * supply sag, a stray rx_on cycle) leaves the AT1846S's own lock detect shutting the RF down (24H[15]=0): the rest of
 * the call goes out as silence with no indication. Stock repairs it within 100 ms.
 *
 * Runs from t_service (rtos.inc.c), which already ticks at 100 ms UNDER g_bus, so the register writes can never
 * interleave a console/TX bus transaction — and it inherits the !g_sctcap gate so it cannot corrupt an SCT capture.
 * Repairs are counted, never silent: `rf pllwd` reports them. */
static uint8_t  g_pllwd = 1u;              /* PLL-unlock watchdog enabled */
static uint32_t g_pllwd_checks  = 0u;      /* lock-flag samples taken */
static uint32_t g_pllwd_repairs = 0u;      /* times the 0x27 cal was re-issued */
static uint32_t g_pllwd_stray_tx = 0u;     /* a tx_on found up on a radio that was not keyed — cleared */
static uint32_t g_pllwd_txrepairs = 0u;    /* repairs made while KEYED (the ones that save a call) */
static uint32_t g_pllwd_txgap_skips = 0u; /* unlocked reads with TX active but tx_on low (TDMA gap): left alone */
static uint32_t g_pllwd_rxreentry = 0u;   /* idle/RX repairs done as stock's RX re-entry (freq + rx_on edge, no cal) */
static uint32_t g_pllwd_postcall = 0u;    /* post-call RX re-entries paid (stock's post-call RF event) */
static uint32_t g_tx_nocarrier = 0u;      /* keys caught KEYED-but-UNLOCKED: the over went out as nothing */
static uint8_t  g_pllwd_busy = 0u;         /* reentrancy guard: the repair itself calls rf_msdelay() */
/* Which repair to use while KEYED (g_pllwd_txcal, `rf pllwd cal <n>`) — the difference between rescuing a carrier
 * and rescuing a call. Repairing in place on a marginally calibrated VCO can chop the carrier into ~0.8 ms bursts
 * (measured: 0 group-call decodes): 24H[15]=0 shuts RF down whenever the PLL is unlocked and 24H[14:13]=00 resets the
 * PLL 10 us after each unlock, so the modulator trips the detector over and over, far faster than a 100 ms watchdog
 * samples.
 * Note: the MID-CALL keyed repair under mode 3 has not been measured (none occurred); a regression there shows in
 * `rf pllwd` KEYED and E-0302. Way back: `rf pllwd cal 2` / git revert.
 *   0 = chip_cal_en edge with tx_on HELD (no rx_on asserted -> no duplex enable).
 *   1 = the 0x27 triple. Stock uses it only on an AT1846N (NAND 0x02FA0120 = "1846N"); the radios here read FF there,
 *       so stock takes the re-key on them. Measured on the key-up failure in the shipped config: the repaired over
 *       decodes 85.7-89.4 %, 16 of 16 legs (n=2 runs) — a measurement of mode 1, not evidence that mode 1 is stock.
 *   2 = drop to idle, cal the way a cold key does (rx_on + cal_en edge), re-assert tx_on: a ~7 ms carrier gap, and the
 *       cal_en edge at the key pulls the reference and crushes the two-point-modulation eye, so the repaired over
 *       decodes only 23-52 % (7 runs).
 *   3 = stock's AT1846S keyed repair, the RE-KEY (default). Stock re-runs the key-down: the frequency set (0x05, 0x29,
 *       0x2A — no latch pulse, no cal), the per-mode map, then 0x30 = x006 -> x046. NO VCO cal. The tx_on edge is a
 *       fresh lock attempt: the key-up relock is bimodal (locks by +1 ms or never), so a second edge is a second
 *       independent try. If it misses again the TX-loop
 *       watchdog (100 ms, pll_watchdog_tx_tick) re-keys again — stock's own repeat cadence. */
static uint8_t  g_pllwd_txcal = 3u;
static uint8_t  g_tx_map_narrow = 0u;              /* the key-up's `narrow`, for the re-key's map (rf_tx_map) */
static void rf_tx_map(uint32_t khz, int narrow);  /* defined beside rf_tx_carrier */
static void rf_tbst_reassert(uint32_t khz);       /* defined beside rf_tbst_start */
/* The ONE repay of a held-off drive: the slot gate's cache + DAC0 now when the gate is off or this radio is in its
 * on-slot, only while still keyed, untripped and with tx_on set. Called by the watchdog's locked poll AND straight
 * after its own keyed repair (a repair that relocked in ~1 ms would otherwise wait out pllwd_retune_hold + the TX
 * tick's 100 ms cadence at zero drive — 2-3 lost voice bursts per repair). */
static int pll_repay_owed(void){
    if(!g_hop_drive_owed || !g_tx_active || g_pa_tripped || !(at1846_read(0x30) & 0x0040u)) return 0;
    uint8_t a = g_hop_drive_owed;
    uint32_t pm; __asm__ volatile("mrs %0, primask\n\tcpsid i" : "=r"(pm) :: "memory");
    g_slotgate_apc = a; g_hop_drive_owed = 0u;
    if(!g_slotgate_armed || g_slotgate_last) dac0_apc(a);
    __asm__ volatile("msr primask, %0" :: "r"(pm) : "memory");
    g_hop_drive_repaid++;
    return 1;
}
/* The ONE hold before a keyed repair — both arms (the AT1846S re-key and the AT1846N 0x27 triple) retune or re-cal a
 * keyed synthesiser that has just been found unlocked: zero the drive under PRIMASK and OWE it. */
static void pll_hold_drive(void){
    if(!g_tx_active) return;
    /* Owe the OVER's drive, not the user's setting: an over keyed at an explicit level (the pairing ladder, the Radio
     * Check ramp — rf_apc_pl1) would otherwise come back from a repair at rf_apc_eff, possibly higher (enough to
     * overload a close receiver). The live drive is the slot gate's cache, or DAC0 itself with the gate disarmed. */
    uint32_t pm; __asm__ volatile("mrs %0, primask\n\tcpsid i" : "=r"(pm) :: "memory");
    uint8_t a = g_slotgate_apc ? g_slotgate_apc : (uint8_t)((REG(0x40007408u) >> 4) & 0xFFu);
    /* A ZERO drive is owed as zero: an over keyed at apc 0 (an uncalibrated pairing rung, `rf tx … 0`) must not be
     * repaid at rf_apc_eff — the full setting — on every on-slot. */
#ifndef PLL_FAULT_ZERO_OWES_OPERATOR     /* fault injection (R-C3): a zero drive is owed the full setting */
    if(!g_hop_drive_owed && a) g_hop_drive_owed = a;
#else
    if(!a) a = rf_apc_eff(g_cur_khz);
    if(!g_hop_drive_owed) g_hop_drive_owed = a;
#endif
    g_slotgate_apc = 0u; dac0_apc(0u);
    __asm__ volatile("msr primask, %0" :: "r"(pm) : "memory");
    g_hop_keyed_held++;
}
static void pll_repair_keyed(uint16_t r30){
    /* The trip witness is rf_tx_off's generation, not g_tx_active: this repair also runs from rf_tx_carrier's key-up
     * relock, BEFORE g_tx_active is set, where a `!g_tx_active` stand-off would leave 0x30 at x026 (RX) and key the PA
     * with the RFIC in RX — locked, no drive owed, no fault. */
    const uint32_t offgen0 = g_tx_off_gen;
    /* Never radiate unlocked: the repair is a retune / VCO cal on a keyed synthesiser the watchdog has just found
     * unlocked. As rf_hop_fast and rf_xband_keyed do across the same operation, zero the drive under PRIMASK and OWE
     * it; pll_watchdog_poll repays it on the first poll that finds the PLL locked while keyed. */
    pll_hold_drive();
    if(g_pllwd_txcal == 3u){
        uint32_t khz  = g_cur_khz;
        uint32_t word = khz * 16u + TX_CARRIER_BIAS_LSB;
        (void)at1846_write_v(0x05, rf_band05(khz), 0);                 /* stock's frequency set: sub-band */
        at1846_write(0x29, (uint16_t)((word >> 16) & 0x3FFFu));          /*               freq high */
        at1846_write(0x2A, (uint16_t)(word & 0xFFFFu));                  /*               freq low  */
        rf_tx_map(khz, g_tx_map_narrow);                                 /* the per-mode map */
        /* The same stand-off as modes 0 and 2: there is no rf_msdelay here, so only the SysTick interlock can land
         * inside this — but if it has, re-asserting x046 would undo its un-key (PE5/DAC0 already low, the RFIC left in
         * TX). */
        if(g_tx_off_gen != offgen0 || g_pa_tripped) return;
        at1846_write(0x30, (uint16_t)((r30 & 0xF000u) | 0x0006u));      /* stock's key edge: x006 ...   */
        at1846_write(0x30, (uint16_t)((r30 & 0xF000u) | 0x0046u));      /*               ... -> x046 */
        rf_tbst_reassert(khz);                                           /* the map rewrote 0x35/0x3A: a live burst back */
        return;
    }
    if(g_pllwd_txcal == 1u){ at1846s_vco_cal_reg27(); return; }
    if(g_pllwd_txcal == 2u){
        uint16_t base = (uint16_t)(r30 & 0xF000u);
        at1846_write(0x30, (uint16_t)(base | 0x0006u));                 /* idle: tx_on/rx_on off */
        at1846_write(0x30, (uint16_t)(base | 0x0024u));                 /* rx_on, cal_en = 0 */
        at1846_write(0x30, (uint16_t)(base | 0x0026u)); rf_msdelay(5);  /* cal_en 0->1 -> VCO cal */
        /* rf_msdelay runs keydown_check: an interlock / cap un-key inside the cal must not be undone by re-asserting
         * tx_on (the RFIC would stay in TX with g_tx_active = 0, and nothing reconciles that), nor by the "idle again"
         * write: rf_tx_off put 0x30 back to RX, and x006 would clear rx_on, leaving a deaf idle chip the idle watchdog
         * skips (both enables off). So the stand-off sits BEFORE it. */
#ifndef PLL_FAULT_REKEY_AFTER_TRIP     /* fault injection (R-C3): re-key after a trip */
        if(g_tx_off_gen != offgen0 || g_pa_tripped) return;
#endif
        at1846_write(0x30, (uint16_t)(base | 0x0006u));                 /* idle again */
        at1846_write(0x30, r30);                                        /* re-assert the exact TX word */
        return;
    }
    at1846_write(0x30, (uint16_t)(r30 & ~0x0002u)); rf_msdelay(1);      /* cal_en = 0, tx_on held */
    if(g_tx_off_gen != offgen0 || g_pa_tripped) return;                 /* as above */
    at1846_write(0x30, (uint16_t)(r30 |  0x0002u)); rf_msdelay(5);      /* cal_en = 1 -> VCO cal */
}
/* Stock's AT1846S RX re-entry, ONE implementation, two callers: the watchdog's RX unlock repair (event 1) and the
 * post-call re-entry below (event 4). Stock's order: 0x30 = x006 (idle) -> frequency set (0x05, 0x29, 0x2A) -> the
 * rx_on EDGE 0x30 = x006 -> x026; the mode flags in bits 13:12/7/4 are kept from the live r30. (Not the freq words
 * written with the synth running and a pulse after: the order rf_tune_run's own comment calls wrong.)
 * Deliberate omission (R-R2): stock's re-entry also re-writes 0x3A/0x58/0x40/0x44, the trim, the tones, the per-mode
 * map and squelch — registers that hold their values (measured: none of them moves after a call); the EDGE is what
 * restarts the receive chain. Way back: git revert. */
static void rf_rx_reenter(uint16_t r30){
    uint32_t khz  = g_cur_khz;
    uint32_t word = khz * 16u + TX_CARRIER_BIAS_LSB;
    at1846_write(0x30, (uint16_t)(r30 & ~0x0060u));                     /* x006: idle */
    (void)at1846_write_v(0x05, rf_band05(khz), 0);
    at1846_write(0x29, (uint16_t)((word >> 16) & 0x3FFFu));
    at1846_write(0x2A, (uint16_t)(word & 0xFFFFu));
    at1846_write(0x30, (uint16_t)(r30 & ~0x0060u));                     /* the latch: x006 ...      */
    at1846_write(0x30, (uint16_t)((r30 & ~0x0040u) | 0x0020u));         /* ... -> x026, the rx_on edge */
}
/* The post-call RX re-entry. Stock's DMR receive-state handler, when the call state drops to 0 after a call was
 * entered, posts RF event 4 — a full RX re-entry ending in the rx_on edge — after EVERY received DMR call, at once.
 * Without it, a received High-power signal at bench range leaves the AT1846S receive chain in a degraded state (idle
 * RSSI ~10 dB high, 0x1c bits 15:13 set, 0x1c/0x1d moving from 0004/0016 to ~03d7) that cost ~15-20 % of later data
 * calls (56/56 before any High key, 105/140 after) until a retune or the rx_on edge ALONE cleared it (3/3 each).
 * Called by mode_dmr's state-2 teardown, in the call's end, so it can never land on the next call or after this
 * radio's own reply. Do not defer it to the 100 ms watchdog tick (a deviation from stock's timing): a pairing joiner,
 * whose reply keys within that window, then pays it AFTER its reply, as the initiator's next frame arrives (pairing
 * failed 0 of 3). This radio's own over needs none: its un-key is an rx_on edge (tx_on -> rx_on), which is stock's
 * event 5. Only a receiving, unkeyed chip; then the backoff, as stock's re-entry ends. */
static void rx_postcall_reenter(void){
    uint16_t r30 = at1846_read(0x30);
    if(g_tx_active || (r30 & 0x0060u) != 0x0020u) return;
    rf_rx_reenter(r30);
    g_pllwd_postcall++;
    pllwd_retune_hold();
}
static void pll_watchdog_poll(void){
    if(!g_pllwd || g_pllwd_busy) return;
    /* stock's backoff gate: do not judge a PLL the retune has just disturbed. Counted, not silent — `rf pllwd`
     * reports the skips so a stuck hold cannot hide. */
    if(g_pllwd_tuning){ g_pllwd_held++; return; }       /* a retune is IN FLIGHT */
    if((int32_t)(g_boot_ms - g_pllwd_hold_until) < 0){ g_pllwd_held++; return; }
    g_pllwd_checks++;
    /* Do not "repair" a synthesiser that is deliberately OFF. With 0x30[6:5]==00 (rx_on and tx_on both clear) the PLL
     * is legitimately unlocked, and an unguarded watchdog burns 3 register writes + 10 ms every 100 ms while the chip
     * is parked idle (measured: 21 pointless repairs in ~2 s parked). Stock guards its watchdog too. rf_tune holds the
     * synth off for ~2 ms, well under one tick. */
    uint16_t r30 = at1846_read(0x30);
    if((r30 & 0x0060u) == 0u) return;
    /* A STRAY tx_on ON A RADIO THAT IS NOT KEYED is cleared, never repaired as a key. Choosing the keyed arm from 0x30
     * bit 6 alone would re-key a receiving radio (TX map, x006 -> x046) whose PLL is unlocked, and keep a locked one's
     * RFIC in TX for good. Stock chooses by its TX-ACTIVE flag and never leaves tx_on up without one. Counted
     * (`rf pllwd` stray-tx=). */
#ifndef PLLWD_FAULT_STRAY_TX_KEPT     /* fault injection (R-C3): keep a stray tx_on */
    if((r30 & 0x0040u) && !g_tx_active){
        g_pllwd_stray_tx++;
        r30 = (uint16_t)((r30 & ~0x0040u) | 0x0020u);
        at1846_write(0x30, r30);
    }
#endif
    if(rf_pll_locked()){
        /* A held-off drive is repaid the first time the PLL is locked while keyed, the way rf_hop_fast restores: set
         * the gate's cached drive and, under PRIMASK, drive DAC0 now only when the gate is disarmed or this radio is in
         * its on-slot. (Setting only g_slotgate_apc would leave DAC0 at 0 for the rest of the over whenever the slot
         * gate was not armed: a silent zero-power over.) */
        if(r30 & 0x0040u) (void)pll_repay_owed();
        return;
    }
    /* A PLL that had to be repaired IS a fault, even though the watchdog then fixes it: repairs during a call mean the
     * synthesiser is being disturbed. Traceable code, shown on screen, kept with its context. */
    fault_note(E_RF_PLL, 0x30, (uint8_t)r30, 0);
    g_pllwd_repairs++;
    g_pllwd_busy = 1u;
    /* The AT1846N arm. Stock's watchdog branches on the RF chip BEFORE it looks at TX/RX: on an AT1846N the repair is
     * the 0x27 triple (0x74A4, 10 ms, 0x7CA4, 0x6CA4) in every state; the re-key / RX re-entry below is the AT1846S arm
     * only. The factory record decides (rf_chip_1846n), so this arm can run on a bench unit. */
    if(rf_chip_1846n()){
        /* an over's TDMA gap is still an over: the 10 Hz keyed poll lands between bursts too, and the 10 ms
         * triple must not run with the slot gate's cached drive live (it would be re-applied at the next on-slot edge
         * onto a synthesiser being recalibrated). Stock picks by its TX-ACTIVE flag (see the AT1846S arm below). */
        const int ov = (r30 & 0x0040u) || g_tx_active;
        if(ov){ g_tx_nocarrier++; fault_note(E_TX_NOCARRIER, 0x30, (uint8_t)r30, 0); g_pllwd_txrepairs++;
                           pll_hold_drive(); }   /* no 10 ms triple at full drive on an unlocked synth */
        at1846s_vco_cal_reg27();
        if(ov){ uint32_t l0 = DWT_CYCCNT;   /* and the drive comes back the moment it relocks */
          while(((DWT_CYCCNT - l0) / CYC_PER_US) < FH_LOCK_US_MAX){ if(rf_pll_locked()){ (void)pll_repay_owed(); break; } } }
        pllwd_retune_hold();
        g_pllwd_busy = 0u;
        return;
    }
    /* Note: this can run during a live over: pll_watchdog_tx_tick() calls it from inside the keyed loop at 10 Hz, and a
     * poll landing between TDMA slots sees tx_on LOW. The idle leg is gated on !g_tx_active (stock chooses its repair
     * by its TX-active flag, not by 0x30), so a TDMA gap is left alone. */
    if((r30 & 0x0040u) && g_tx_active){   /* KEYED (tx_on, and an over) — see g_pllwd_txcal */
        /* A KEYED TRANSMITTER WITH AN UNLOCKED PLL EMITS NOTHING — a different event from the idle PLL drop E_RF_PLL
         * above: an over the far end could never hear. It has its own code because `relayed` counts AMBE frames handed
         * to the SCT and knows nothing about RF (measured: a key at 7.6 dB peak-to-floor, against 68-70 dB for a real
         * carrier, reported relayed=54 and raised nothing).
         * Note: reached only if a TX loop actually POLLS — see pll_watchdog_tx_tick's callers. */
        g_tx_nocarrier++;
        fault_note(E_TX_NOCARRIER, 0x30, (uint8_t)r30, 0);
        g_pllwd_txrepairs++;
        pll_repair_keyed(r30);
        /* The repair relocks by +1 ms or not at all (bimodal): poll it inline, bounded like a hop's lock wait, and
         * repay the drive the moment it locks — not after the backoff below and the next 100 ms tick. */
        { uint32_t l0 = DWT_CYCCNT;
          while(((DWT_CYCCNT - l0) / CYC_PER_US) < FH_LOCK_US_MAX){ if(rf_pll_locked()){ (void)pll_repay_owed(); break; } } }
        /* re-arm the retune backoff AFTER the repair (E-0305): the repair IS a retune, and stock backs off
         * after every retune (PLLWD_RETUNE_HOLD_MS, 100 ms). Without it the next 10 Hz poll catches the PLL still
         * mid-repair and re-flags it: a cascade of E-0305s 50 ms apart. The inline repair stays because this radio's
         * PLL can drop (stock's never does: 0 in 269856 checks), so a relock is needed; the backoff gives it the settle
         * time stock gives a retune, and stops the re-flag. */
        pllwd_retune_hold();
    } else if(g_tx_active){
        /* A keyed over's TDMA gap: tx_on is legitimately LOW between bursts (see pll_watchdog_tx_tick), so this branch
         * can be reached mid-transmission. Stock picks its repair by its TX-ACTIVE flag, not by 0x30: with TX active it
         * never re-enters RX. An rx_on edge here would switch the chip to RX mid-over, and a full VCO cal is just as
         * wrong. Do nothing; a real keyed unlock is repaired by the branch above whenever a poll samples tx_on high. */
        g_pllwd_txgap_skips++;
    } else {
        /* Stock's AT1846S RX repair is an RX RE-ENTRY, not a VCO cal: an unlock with TX inactive posts event 1, whose
         * re-entry writes the frequency set and the rx_on edge 0x30 = x006 -> x026 (bits 13:12, 7, 4 kept as mode
         * flags) and NEVER writes 0x27. The rx_on edge is a fresh lock attempt (the latch is bimodal, as on TX). Then
         * the normal backoff; the next poll re-judges it and re-enters again if needed — stock's cadence.
         * Deliberate omission (R-R2): see rf_rx_reenter. Way back: restore `at1846s_vco_cal();` / git revert. */
        rf_rx_reenter(r30);
        g_pllwd_rxreentry++;
        pllwd_retune_hold();
    }
    g_pllwd_busy = 0u;
}

/* The watchdog during TX. `dispatch()` holds g_bus for the WHOLE of a keyed `voice dmr tx`, and k_mutex is recursive,
 * so t_service blocks for the entire key and the 100 ms watchdog above does not run — exactly when it matters most.
 * Stock's watchdog runs through the key (its captures poll 0x0d every 100 ms across a 7.5 s key-down).
 * So the TX sustain loop pumps the watchdog itself. The console thread already OWNS g_bus (recursive), so this is
 * inside the same bus transaction — no lock change, no new thread, and it cannot interleave an SCT/AT1846S transfer.
 * Gated to ~100 ms off the DWT timebase the loop already uses; the repair is reentrancy-guarded because
 * at1846s_vco_cal* calls rf_msdelay(). */
static uint32_t g_pllwd_txlast = 0u;
static uint32_t g_pllwd_txchecks = 0u;   /* polls made FROM THE TX LOOP — proves it ran through the key */
/* A 10 Hz PLL poll INSIDE the keyed TX loop: a deliberate deviation from stock (R-R2), which never polls the PLL
 * during a key.
 * Purpose: a transmitter that keys with an unlocked synthesiser emits NOTHING, and that failure is otherwise invisible
 * — `relayed` counts AMBE frames handed to the SCT and knows nothing about RF (measured: a key at 7.6 dB
 * peak-to-floor, against 68-70 dB for a real carrier, reported relayed=54 and raised no fault).
 * Cost: pll_watchdog_poll() does not only observe; on an unlocked read it repairs (pll_repair_keyed). DMR TX is TDMA,
 * so a free-running ~100 ms sample catches tx_on legitimately LOW a large fraction of the time; the poll leaves a
 * TDMA gap alone (see pll_watchdog_poll).
 * Measured: the poll costs the relay nothing (over a 15 s key: 253 deliveries, inter-frame mean 59 ms, max 60, no gap
 * over 90 ms, against DMR's 60 ms frame period), and keyed runs show no repairs (faults +0).
 * The trade, if reopened (the way back): repair (today) — the over is disturbed but survives a genuine mid-key PLL
 * drop; read-only — no disturbance, but a real drop means the rest of the over radiates nothing; stock (no poll) — a
 * carrierless over is invisible again. Changing this is a judgement about which failure to prefer, not a bug fix.
 * Do not "tidy" it.
 * Do not assert tx_on here either: a two-slot TDMA transmitter keys the PA in bursts, so a "tx_on must be set" check
 * on a free-running sample is wrong by construction (measured over 10 keys: a false E-0305 on a key with a 72.5 dB
 * carrier, nothing on a key with no RF), and a false-positive fault poisons E-0305 and `devfail` for every reader.
 * Any future carrier/lock check must sample IN PHASE with the slot, or integrate PA-on time across the over. Still
 * open: a key with tx_on SET and the PLL locked that does not radiate (APC / PA / antenna switch) needs a power or
 * current measurement. */
static void pll_watchdog_tx_tick(void){
    if(!g_pllwd) return;
    uint32_t now = DWT_CYCCNT;
    if((uint32_t)(now - g_pllwd_txlast) < 100u*CYCLES_PER_MS) return;
    g_pllwd_txlast = now;
    g_pllwd_txchecks++;
    pll_watchdog_poll();
}

/* ===== TX cal + bare-carrier keying (for on-bench measurement) =====
 * TX deviation (AT1846S 0x59) comes from THIS unit's NAND cal: (dev<<6)|c_dev, dev = cal 0x06 + a sub-band offset,
 * c_dev = the sub-audio (CTCSS/DCS) deviation: cal 0x07, or cal 0x08 when the channel's TX tone is DCS. Stock picks
 * between them by the channel's tone type (DCS), never by bandwidth. TX gain (0x44) = a firmware level table (not
 * per-unit).
 * SAFETY: rf_tx_carrier drives the PA -> real RF out. DUMMY LOAD / attenuator ONLY, never a live antenna. */
static uint8_t g_txd_idx, g_txd_cdev, g_txd_cdev_dcs; static int g_txcal_loaded=0;   /* cal 0x06 / 0x07 / 0x08 */
/* Analog TX reg 0x44, as the D878: {07,08,09,0A,0C}[AnaMic] << 8 | 0xFF, indexed by the same factory-default-2
 * setting as the 0x64 table (g_ana_mic), so the default is 0x09FF. (Not the 868's table, indexed by a "power level"
 * stock does not use here.) */
static const uint8_t g_ana_tx44_hi[5] = {0x07,0x08,0x09,0x0A,0x0C};
static uint16_t rf_ana_tx_gain44(void){ return (uint16_t)(((uint16_t)g_ana_tx44_hi[g_ana_mic < 5u ? g_ana_mic : 2u] << 8) | 0xFFu); }
/* Analog RX reg 0x44, as the D878's analog arm: a u16 table indexed by the same AnaMic setting as the TX table —
 * 0x09F9 at the factory default. The digital arm writes 0x0AFA. Without it analog RX holds the key's 0x09FF. */
static const uint16_t g_ana_rx44[5] = {0x07F9,0x08F9,0x09F9,0x0AF9,0x0CF9};
static uint16_t rf_ana_rx_gain44(void){ return g_ana_rx44[g_ana_mic < 5u ? g_ana_mic : 2u]; }
/* STE — squelch-tail elimination, stock's "No-Signal Ste". The transmitter ends every analog over with a sub-audio tone
 * for a fixed time; a receiver that detects it mutes before the carrier drops, so the squelch tail (the noise burst) is
 * never heard. Stock's setting: 0 Off · 1 55.2 Hz · 2 259.2 Hz — factory default 2, which the bench radios' codeplugs
 * also hold. The tail lasts 0x19 ticks of stock's 10 ms base timer (tick measured 10 ms) = 250 ms.
 * Stock's CTCSS tail-phase setting (factory 0 = no phase shift) only acts on a channel that sends CTCSS; see
 * SA_CTC_STE. SET_STE is the menu row (Audio > Squelch Tail). */
static uint8_t g_ste = 2u;               /* SET_STE: 0 off, 1 55.2 Hz, 2 259.2 Hz (stock factory) */
#define STE_TAIL_MS 250u                 /* 25 x the 10 ms base tick */
static uint32_t g_ste_tails = 0u, g_ste_tail_ms = 0u, g_ana_rx_entries = 0u, g_ana_rx_nolock = 0u;
/* The FM SCT event service (mode_fm.inc.c ana_rx_service): its cursor into the ONE NEW_EVENT ring and what it did.
 * Here so `audio ste` (audio.inc.c, earlier in the TU) can report them. */
static uint16_t g_ana_ev_seen = 0u;
static uint32_t g_ana_ev_n = 0u, g_ana_ev_unmute = 0u;
static uint16_t rf_ste_hz100(void){ return (g_ste == 1u) ? 0x1590u : 0x6540u; }   /* 55.20 / 259.20 Hz x 100 */
/* The channel's sub-audio — CTCSS / DCS — as the stock D878 encodes and detects it. The tables, the DCS word and the
 * detector are in subaudio.h (a gated mirror, check_analog_stock rule 9; host-tested by subaudiohost). The tones are
 * the CHANNEL's (chanrec.h tx_tone / rx_tone) and reach the chip through g_sa_tx / g_sa_rx, set by the SET_TX_TONE /
 * SET_RX_TONE apply (chan_select and the Chan Set rows alike, R-U1). One C function per stock function below; the two
 * dispatchers are the key's and the receive entry's arms.
 * The writes of 0x3a[4:0] (the guide's RX detect mode) and 0x5b (its RX thresholds) belong to the RX DETECTOR, not the
 * TX tone. */
#include "subaudio.h"
static uint16_t g_sa_tx = SA_OFF, g_sa_rx = SA_OFF;   /* the channel in use's TX / RX tone (subaudio.h value) */
static uint8_t  g_sa_sq_tone = 0u;                    /* its Squelch mode: 0 Carrier, 1 CTC/DCS (stock modes 0 / 1) */
static uint16_t g_sa_rx_cfg = SA_OFF;                 /* the RX tone the detector was CONFIGURED for at the last entry */
static sa_det   g_sa_det;                             /* the poll's detector state (squelch_poll) */
static uint32_t g_sa_matches = 0u;                    /* tone/code matches since boot (`audio sq`) */
/* Stock's "CTC Ste", factory 0 = no phase-shift tail: a CTCSS release has no tail and the CTCSS tail detector is off.
 * Not a setting yet. The encoder / detector arms and the poll already take it; the CTCSS RELEASE tails for CTC Ste 1..4
 * (0x4e = 0x2002, stock's phase reversal) are not built — rf_ana_release says so — so a menu row for it needs those
 * arms first. */
#define SA_CTC_STE 0u
static uint16_t sa_shift(uint8_t ctc_ste){ return (ctc_ste < 2u) ? 0u : (uint16_t)((uint16_t)(ctc_ste - 1u) << 14); }
static int rf_sa_tx_dcs(void){ return sa_type(g_sa_tx) == SA_T_DCS; }   /* DCS TX tone: c_dev = cal 0x08 */

/* The TX sub-audio of a channel with no CTCSS/DCS: park the STE tone in 0x4a/0x4d (the CTCSS encoder's frequency) and
 * switch the encoder OFF (0x4e = 0x2002, sel = 00). The un-key turns it on (0x4e = 0x2602) for the tail. */
static void rf_ana_ste_park(void){
    if(g_ste){ at1846_write(0x4A, rf_ste_hz100()); at1846_write(0x4D, rf_ste_hz100()); }
    at1846_write(0x4E, 0x2002u);
}
/* The CTCSS encoder: 0x4a = 0x4d = the NOMINAL tone x 10 (67.0 Hz -> 6700), 0x4e = 0x2602 | the CTC Ste shift. */
static void rf_sa_ctc_tx(uint16_t v){
    const uint16_t f = (uint16_t)(SA_CTC_NOM[sa_ctc_idx(v)] * 10u);
    at1846_write(0x4A, f); at1846_write(0x4D, f);
    at1846_write(0x4E, (uint16_t)(0x2602u | sa_shift(SA_CTC_STE)));
}
/* The DCS encoder: 0x4a = 0x4d = 134.4 Hz, 0x4b/0x4c = the reversed Golay word, 0x4e = 0x2482 / 0x2582 (invert). */
static void rf_sa_dcs_tx(uint16_t v){
    const uint32_t w = sa_dcs_reg(sa_dcs_code(v));
    at1846_write(0x4A, SA_DCS_HZ100); at1846_write(0x4D, SA_DCS_HZ100);
    at1846_write(0x4B, (uint16_t)((w >> 16) & 0xFFu)); at1846_write(0x4C, (uint16_t)(w & 0xFFFFu));
    at1846_write(0x4E, sa_dcs_inv(v) ? 0x2582u : 0x2482u);
}
/* The TX sub-audio at the key — stock's analog key arm, by the channel's TX type. */
static void rf_ana_subaudio_tx(void){
    switch(sa_type(g_sa_tx)){
    case SA_T_CTC: rf_sa_ctc_tx(g_sa_tx); break;
    case SA_T_DCS: rf_sa_dcs_tx(g_sa_tx); break;
    default:       rf_ana_ste_park();     break;
    }
}
/* The RX sub-audio of a channel with no CTCSS/DCS — stock's last detector arm, STE on, as (f, k):
 *   detector(f, 1):     0x4a = 0x4d = f*10 · 0x4e = (0x4e & 0x3fff) (mode 1 = no phase bits) · 0x58 &= 0xfff7 ·
 *                       0x3a = (0x3a & 0xffc0) | 0x21
 *   thresholds(k):      0x5b = k + 0x404
 *   then                0x4d = f*10 · 0x3a = (0x3a & 0xffc0) | 0x28
 * with (f, k) = (0x228, 0x2220) for 55.2 Hz and (0xa20, 0x200) for 259.2 Hz. The map written after it puts 0x3a back
 * to 0x44c3, as stock's order does; 0x4a/0x4d/0x4e/0x5b survive it. STE off: stock writes nothing here. */
/* The STE value the RX DETECTOR was actually configured for (0 = not configured). The menu/console setter only writes
 * g_ste, which reaches the chip at the next analog RX entry — so squelch_poll asks THIS, not g_ste: OFF -> ON while
 * sitting on a channel must not read 0x1C bit 8 from an unconfigured detector. */
static uint8_t g_ste_rx_armed = 0u;
static void rf_ana_ste_rx(void){
    g_ste_rx_armed = g_ste;
    if(!g_ste) return;
    uint16_t f = rf_ste_hz100(), k = (g_ste == 1u) ? 0x2220u : 0x0200u, v;
    at1846_write(0x4A, f); at1846_write(0x4D, f);
    v = at1846_read(0x4E); at1846_write(0x4E, (uint16_t)(v & 0x3FFFu));
    v = at1846_read(0x58); at1846_write(0x58, (uint16_t)(v & 0xFFF7u));
    v = at1846_read(0x3A); at1846_write(0x3A, (uint16_t)((v & 0xFFC0u) | 0x21u));
    at1846_write(0x5B, (uint16_t)(k + 0x404u));
    at1846_write(0x4D, f);
    v = at1846_read(0x3A); at1846_write(0x3A, (uint16_t)((v & 0xFFC0u) | 0x28u));
}
/* The CTCSS DETECTOR (stock's thresholds then detector): 0x5b = thr + 0x404 · 0x4a = 0x4d = the DETECT list's tone x 10
 * (67.0 Hz -> 6710, stock's own offset list) · 0x4e = (0x4e & 0x3fff) | shift · 0x58 &= ~8 ·
 * 0x3a = (0x3a & 0xffc0) | 0x21. */
static void rf_sa_ctc_rx(uint16_t v){
    const uint8_t i = sa_ctc_idx(v);
    const uint16_t f = (uint16_t)(SA_CTC_DET[i] * 10u);
    uint16_t r;
    at1846_write(0x5B, (uint16_t)(SA_CTC_THR[i] + SA_THR_BIAS));
    at1846_write(0x4A, f); at1846_write(0x4D, f);
    r = at1846_read(0x4E); at1846_write(0x4E, (uint16_t)((r & 0x3FFFu) | sa_shift(SA_CTC_STE)));
    r = at1846_read(0x58); at1846_write(0x58, (uint16_t)(r & 0xFFF7u));
    r = at1846_read(0x3A); at1846_write(0x3A, (uint16_t)((r & 0xFFC0u) | 0x21u));
}
/* The DCS DETECTOR (thresholds 0x403, then the code): 0x5b = 0x807 · 0x4b/0x4c = the reversed word ·
 * 0x4a = 0x4d = 134.4 Hz · 0x4e = 0x2482 / 0x2582 · 0x58 &= ~8 · 0x3a = (0x3a & 0xffc0) | 0x2a normal / 0x2c inverted. */
static void rf_sa_dcs_rx(uint16_t v){
    const uint32_t w = sa_dcs_reg(sa_dcs_code(v));
    uint16_t r;
    at1846_write(0x5B, (uint16_t)(SA_DCS_THR + SA_THR_BIAS));
    at1846_write(0x4B, (uint16_t)((w >> 16) & 0xFFu)); at1846_write(0x4C, (uint16_t)(w & 0xFFFFu));
    at1846_write(0x4A, SA_DCS_HZ100); at1846_write(0x4D, SA_DCS_HZ100);
    at1846_write(0x4E, sa_dcs_inv(v) ? 0x2582u : 0x2482u);
    r = at1846_read(0x58); at1846_write(0x58, (uint16_t)(r & 0xFFF7u));
    r = at1846_read(0x3A); at1846_write(0x3A, (uint16_t)((r & 0xFFC0u) | (sa_dcs_inv(v) ? 0x2Cu : 0x2Au)));
}
/* The RX sub-audio at the receive entry (stock's receive entry, before the map), by the channel's RX type; the
 * detector's state starts clean, as stock resets it at the receive entry and at the key.
 * Stock runs this on a DIGITAL channel too (digital_rx_at1846_fork); it reads the channel's RX type there as well. */
static void rf_ana_subaudio_rx(void){
    sa_det_reset(&g_sa_det);
    g_sa_rx_cfg = g_sa_rx;
    g_ste_rx_armed = 0u;
    switch(sa_type(g_sa_rx)){
    case SA_T_CTC: rf_sa_ctc_rx(g_sa_rx); break;
    case SA_T_DCS: rf_sa_dcs_rx(g_sa_rx); break;
    default:       rf_ana_ste_rx();       break;
    }
}
/* The TX deviation cal is validated by DATA, not by the NAND ECC flag. This NAND false-flags valid cal pages as
 * ECC-uncorrectable (see rf_trim_load); rejecting on the flag zeroes the analog FM deviation scaler (reg 0x59 = 0) on a
 * page whose other bytes the same load uses successfully. The guard is: cal valid (stock's own gate is a cal-valid
 * flag) AND the bytes not erased. A corrupt read yields 0xFF/0 and is still rejected, so this cannot feed garbage into
 * the modulator.
 * Note: keep the strict ECC guard for a key-slot loader. */
static void rf_txcal_load(void){
    uint8_t d[3]; fl_nand_read(cal_active_base()+0x06u, d, 3);     /* dev_idx / c_dev (CTCSS, none) / c_dev (DCS), ACTIVE bank */
    if(!cal_valid()) return;                           /* stock gates the whole builder on cal-valid */
    if(d[0]==0xFFu || d[0]==0x00u) return;             /* erased/absent dev_idx -> leave reg 0x59 at 0 */
    if(d[1]==0xFFu && d[2]==0xFFu) return;             /* both scales erased -> not a calibrated unit */
    g_txd_idx=d[0]; g_txd_cdev=d[1]; g_txd_cdev_dcs=d[2]; g_txcal_loaded=1;
}
/* EAGER boot-time read of ALL per-unit cal from THIS radio's NAND, as ONE deliberate startup step (rather than lazily
 * on first use). Loads the full cal image (g_calimg: APC / squelch / battery / DMR-modulator struct C/D) + the
 * freq-trim (DAC1 + PWM anchors) + the TX-deviation cal. Idempotent (each loader caches). Called from main() at boot
 * so `rf cal` / TX / RX never pay a first-use NAND read mid-operation, and so "all cal read from hardware on startup"
 * holds literally. */
static void cal_boot_load(void){
    cal_load();          /* full NAND cal image 0x02F60000 -> g_calimg */
    rf_trim_load();      /* DAC1 freq reference + PWM trim anchors */
    rf_txcal_load();     /* TX deviation (reg 0x59) cal */
}
/* The per-band deviation offset. Stock builds reg 0x59 as
 *     dev   = cal[+6] + band_off        band_off from the sub-band classifier, see rf_dev_band_off
 *     c_dev = dcs ? cal[+8] : cal[+7]
 *     reg 0x59 = ((dev & 0x3ff) << 6) | (c_dev & 0x3f)
 * Outside the spur windows the classifier returns 0 and the offset is a no-op; inside them (432.30-433.30 UHF,
 * 143.98-144.18 VHF) stock adds 6..17 counts to the deviation index.
 * Faithful 8-bit arithmetic: stock accumulates into a SIGNED CHAR and only then sign-extends into the `& 0x3ff` mask,
 * so a cal[+6] that overflows 0x7F after the add produces a large masked value. Reproduced exactly rather than
 * "corrected" — it is what the radio does.
 * The DIGITAL branch is untouched: stock writes reg 0x59 = 0 there, which digital_tx_at1846_fork already writes via
 * g_dmr_txdev. */
static uint16_t rf_tx_dev59_khz(uint32_t khz, int dcs){
    if(!g_txcal_loaded) rf_txcal_load();
    /* No cal (unreadable) -> no offset. Stock gates the whole builder on cal-valid and does not write reg 0x59 at all;
     * this still writes, so at minimum it must not apply a cal-INDEX adjustment to a cal it could not read (that would
     * turn a 0 into 0x400). */
    int8_t dev = (int8_t)((int8_t)g_txd_idx + (g_txcal_loaded ? rf_dev_band_off(khz) : 0));  /* 8-bit signed, as stock */
    uint32_t d  = ((uint32_t)(int32_t)dev) & 0x3FFu;                   /* sign-extend, then mask */
    return (uint16_t)((d<<6) | ((dcs?g_txd_cdev_dcs:g_txd_cdev)&0x3Fu));
}
/* Back-compat shim for the diagnostic/report call sites that have no frequency in hand: uses the
 * CURRENT tuned frequency, so `rf cal` prints what the radio would actually key. */
static uint16_t rf_tx_dev59(int dcs){ return rf_tx_dev59_khz(g_cur_khz, dcs); }
/* --- TX hardware routing (as stock: T/R switch + PA enable + AT1846S band GPIOs) --- */
#define GPIOC_CRL   REG(0x40011000u)
#define GPIOC_BSRR  REG(0x40011010u)
#define GPIOC_BRR   REG(0x40011014u)
#define GPIOE_CRL   REG(0x40011800u)
#define GPIOE_BSRR  REG(0x40011810u)
#define GPIOE_BRR   REG(0x40011814u)
static int g_txgpio_ready=0;
static uint16_t g_rf1f=0x5AE2u;                        /* AT1846S reg 0x1F shadow (init value) */
/* The band path: the COMPLETE reg 0x1F band + T/R word for (khz, tx), written whole — never a partial
 * read-modify-write of the shared g_rf1f shadow. Partial setters leave stale band bits across a VHF<->UHF or RX<->TX
 * change (a VHF carrier routed through the UHF filter/PA branch is weak to near-noise; a VHF word with gpio4=11 +
 * gpio7=11, 0xDBE2, is the UHF band branch: PLL-locked but ~25 dB weak). Called inside rf_tune (RX) and the TX key
 * (TX); no caller manages band bits by hand. gpio0/gpio5 = external band switch + PA branch, gpio4 = LNA(RX)/PA path,
 * gpio3 = T/R switch, gpio7 = frequency-switched on TX (rf_gpio7_tx).
 *
 * The word is the one stock emits, not a derivation. The fields' stock policies:
 *     field         policy
 *     gpio0[1:0]    BAND only:  VHF->2, UHF->3
 *     gpio4[9:8]    BAND only:  VHF->3, UHF->2
 *     gpio3[7:6]    mode/PTT policy; every RX channel entry sets 11 (HIGH); the key sets 10 (below)
 *     gpio5[11:10]  TX ONLY:    VHF->2, UHF->3  (RX never writes it)
 *     gpio7[15:14]  ->10, except TX at 165-300 MHz -> 11 (rf_gpio7_tx)
 * gpio3's policy at the key has mode- and PTT-dependent branches, so re-deriving the word would mean inventing that
 * policy. Instead the table holds the words stock emits (R-R1):
 *
 *     VHF   RX 0x9BE2   TX 0x9AA2
 *     UHF   RX 0x9AE3   TX 0x9EA2      (UHF @439, DMR)
 *
 * All four share bits13:12=01, 5:4=10, 3:2=00, so the whole word is well-defined. The bands are not symmetric: a rule
 * derived on one band and carried to the other put the UHF RX word at 0x9EA3, i.e. receiving with gpio3 (T/R switch)
 * and gpio5 (PA branch) in their TRANSMIT positions.
 * VHF RX 0x9BE2 is what stock writes on every VHF RX channel entry (a capture of 77 channel entries, 144.5-148.9 /
 * 435.5-440 MHz: 0x9BE2 on every VHF RX entry). A gpio3 = 10 word on RX (e.g. 0x9BA2) is the TRANSMIT position. */
static const uint16_t g_rf1f_stock[2][2] = {   /* [uhf][tx] */
    { 0x9BE2u, 0x9AA2u },   /* VHF: RX, TX  — RX = D878 stock; TX = D878 key path (below) */
    { 0x9AE3u, 0x9EA2u },   /* UHF: RX, TX  — captured @439   */
};
/* VHF TX 0x9AA2: the D878 key sets gpio3 = 10 (unless a Bluetooth headset is up or a factory flag is 2), gpio0/gpio4 =
 * 10 and, below 300 MHz, gpio5 = 10 — the same gpio3 the UHF TX word 0x9EA2 carries. */
/* The UHF TX gpio5 (PA-branch) question. A capture of the stock image keying DMR at 440.000 MHz emits reg 0x1F =
 * 0x9AA2, i.e. gpio5[11:10] = 2, where the stored UHF TX word 0x9EA2 drives 3; every other field agrees.
 *   - stock's gpio5 setter is driven by a FREQUENCY threshold (300.000 MHz in 10 Hz units); there is no power term.
 *   - by that rule 440 MHz (>300) gives gpio5=3, as here. Stock's 2 is inherited from earlier state: its key-down 0x1F
 *     writes are 9ae2 -> 9ae2 -> 9aa2, and the last step changes only gpio3 (bit 6); it never re-evaluates gpio5 when
 *     keying.
 * So "copy stock exactly" and "follow stock's own rule" point opposite ways here. The stored 0x9EA2 is what ships; an
 * A/B is a source edit + commit (R-S4). */
/* gpio7[15:14] on TX is FREQUENCY-switched, not fixed. The D878 key sets 0x1F |= 0xC000 when 16,500,000 <= TX f
 * (10 Hz units) <= 30,000,000, else |= 0x8000; the RX entry always takes the 0x8000 arm. So TX at 165.000-300.000 MHz
 * (inclusive both ends) carries gpio7 = 11 — e.g. VHF TX 0x9AA2 -> 0xDAA2 at 170 MHz. Every stock word captured
 * (145.5 / 439 / 440 MHz) sits outside that window, which is why none of them shows it. */
#define RF_GPIO7_TX_LO_KHZ 165000u
#define RF_GPIO7_TX_HI_KHZ 300000u
static uint16_t rf_gpio7_tx(uint16_t w, uint32_t khz, int tx){
    w = (uint16_t)((w & ~0xC000u) | 0x8000u);
    if(tx && khz >= RF_GPIO7_TX_LO_KHZ && khz <= RF_GPIO7_TX_HI_KHZ) w |= 0x4000u;
    return w;
}
static void rf_bandpath(uint32_t khz, int tx){
    int uhf = (khz >= RF_BAND_SPLIT_KHZ);
    g_rf1f = g_rf1f_stock[uhf][tx?1:0];
    g_rf1f = rf_gpio7_tx(g_rf1f, khz, tx);
    at1846_write(0x1F, g_rf1f);
}
static void rf_rx_bandpath(uint32_t khz){ rf_bandpath(khz, 0); }   /* compat wrapper: RX band-path */
/* TBST — the repeater tone burst, stock's own register sequence. Stock runs it from its analog TX handler as a
 * START/STOP pair while KEYED. Here it is bound to SIDE BUTTON 1 (PF1), held while transmitting on an analog channel;
 * the caller is fm_over_impl (mode_fm.inc.c). Bus: the caller holds g_bus (the over does).
 * START:
 *   0x59 = (0x59 & 0x3f) | (dev << 6), dev = 0x21 + the band offset (rf_dev_band_off, 8-bit as stock)
 *   0x58 = 0x808d · 0x44 = 0x08ff · 0x1F gpio3[7:6] = 11
 *   0x35 = Hz*10 (tone1_set) · 0x3a = (0x3a & 0x8fff) | 0x1000 · 0x7a |= 0x8000 · 0x79 |= 0xc000  (RMW, as stock)
 * STOP:
 *   (stock) 0x1F gpio3 = 10 · 0x3a = (0x3a & 0x8fff) | 0x4000 · 0x7a &= 0x7fff · 0x79 &= 0x3fff · 0x59 = the keyed deviation
 *   This stop restores the over's own saved keyed state (g_tbst_sv*) instead — a deliberate deviation (R-R2, below).
 * Not copied: stock's Bluetooth audio leg, a no-op unless BT is on. */
static const uint16_t TBST_HZ[4] = { 1000u, 1450u, 1750u, 2100u };   /* stock's table */
static uint8_t  g_tbst_idx = 2u;          /* 1750 Hz — the European repeater access tone */
static uint8_t  g_tbst_on = 0u;
static uint32_t g_tbst_starts = 0u, g_tbst_ms_last = 0u, g_tbst_t0 = 0u, g_tbst_reasserts = 0u;
/* The over's own keyed state, saved at START and put back at STOP — a deliberate deviation (R-R2). Stock's stop
 * restores only gpio3 (to 10) and the 0x59 deviation and LEAVES 0x58 = 0x808D (pre-emphasis bypassed) and
 * 0x44 = 0x08FF for the rest of the over. This firmware's analog key writes its own 0x58/0x44 (rf_tx_map), so the voice
 * after a burst would lose its pre-emphasis, and on VHF the TX word carries gpio3 = 11 where stock's stop writes 10.
 * Purpose: the voice after a burst must sound like the voice before it. Measured: the burst itself is unchanged
 * (start is stock's sequence). Way back: git revert. When the over is ALREADY un-keyed (an interlock / cap trip
 * un-keys first), the keyed registers are not written onto the receive state — only the tone engine is closed. */
static uint16_t g_tbst_sv58, g_tbst_sv44, g_tbst_sv59, g_tbst_sv1f;
static void rf_tbst_gpio3(int hi){ g_rf1f = (uint16_t)((g_rf1f & ~0x00C0u) | (hi ? 0x00C0u : 0x0080u)); at1846_write(0x1F, g_rf1f); }
static void rf_tbst_send(uint32_t khz);
static void rf_tbst_start(uint32_t khz){
    if(!g_tx_active) return;                                                         /* only ever on a live key */
    g_tbst_sv58 = at1846_read(0x58); g_tbst_sv44 = at1846_read(0x44); g_tbst_sv1f = g_rf1f; g_tbst_sv59 = at1846_read(0x59);
    rf_tbst_send(khz);
    g_tbst_on = 1u; g_tbst_starts++; g_tbst_t0 = g_boot_ms;   /* g_boot_ms: k_ticks is frozen in ESC recovery */
}
/* Stock's start sequence proper (the over's keyed state is saved by the caller). Also the keyed PLL re-key's:
 * pll_repair_keyed mode 3 re-runs the per-mode map, and the analog map writes 0x3A (voice_sel), so a re-key in the
 * middle of a burst would end or retune the tone while g_tbst_on still said 1. The re-key re-sends the burst when one
 * is live (rf_tbst_reassert). */
static void rf_tbst_send(uint32_t khz){
    uint16_t r;
    uint8_t dev = (uint8_t)(0x21 + rf_dev_band_off(khz));                         /* & 0xff, as stock */
    r = at1846_read(0x59); at1846_write(0x59, (uint16_t)((r & 0x3Fu) | ((uint16_t)dev << 6)));
    at1846_write(0x58, 0x808Du);
    at1846_write(0x44, 0x08FFu);
    rf_tbst_gpio3(1);
    at1846_write(0x35, (uint16_t)(TBST_HZ[g_tbst_idx & 3u] * 10u));
    r = at1846_read(0x3A); at1846_write(0x3A, (uint16_t)((r & 0x8FFFu) | 0x1000u));
    r = at1846_read(0x7A); at1846_write(0x7A, (uint16_t)(r | 0x8000u));
    r = at1846_read(0x79); at1846_write(0x79, (uint16_t)(r | 0xC000u));
}
static void rf_tbst_reassert(uint32_t khz){ if(g_tbst_on && g_tx_active){ rf_tbst_send(khz); g_tbst_reasserts++; } }
static void rf_tbst_stop(uint32_t khz){
    uint16_t r;
    (void)khz;
    r = at1846_read(0x3A); at1846_write(0x3A, (uint16_t)((r & 0x8FFFu) | 0x4000u));   /* tone engine off */
    r = at1846_read(0x7A); at1846_write(0x7A, (uint16_t)(r & 0x7FFFu));
    r = at1846_read(0x79); at1846_write(0x79, (uint16_t)(r & 0x3FFFu));
    if(g_tx_active){                                     /* still keyed: the over's own keyed state back (see above) */
        g_rf1f = (uint16_t)((g_rf1f & ~0x00C0u) | (g_tbst_sv1f & 0x00C0u)); at1846_write(0x1F, g_rf1f);
        at1846_write(0x59, g_tbst_sv59);
        at1846_write(0x58, g_tbst_sv58);
        at1846_write(0x44, g_tbst_sv44);
    }
    g_tbst_on = 0u; g_tbst_ms_last = (uint32_t)(g_boot_ms - g_tbst_t0);
}
/* the console's trigger for the next analog over (`rf tbst <at_ms> <len_ms>`) — the button's is PF1 held; both reach the
 * SAME rf_tbst_start/stop through fm_over_impl (R-U1: the trigger is policy, the burst is one implementation) */
static uint32_t g_tbst_sched_at = 0u, g_tbst_sched_len = 0u;

static void rf_set_bandpath(uint32_t khz){ rf_bandpath(khz, 0); }  /* compat: RX (TX calls rf_bandpath(khz,1)) */
/* The menu's GPS setting reaching the chip: record it, then re-send the last 0x1F word (the chokepoint adds the GPS
 * bits). A DEVICE call — settings_service() only (g_bus held), never the settings drain. Same word, so the band and
 * T/R bits do not move; only GPIO2 changes. */
static void rf_gps_power_apply(uint8_t on){
    g_gps_on = on ? 1u : 0u;
    at1846_write(0x1F, g_rf1f_last);
}
static void rf_tx_gpio_init(void){
    if(g_txgpio_ready) return;
    rcu_gpio_on(2); rcu_gpio_on(4);                    /* GPIOC, GPIOE clocks */
    gpio_cfg(2, 4, 0x3u);                              /* PC4 out PP (RX-path enable), masked */
    { uint32_t pm = mon_irq_save();                    /* GPIOE CRL is shared (keypad/LCD, PF1): masked,
                                                        * and ONE write so PE3-6 (LED, gate, PA enable,
                                                        * T/R) change mode together */
      GPIOE_CRL = (GPIOE_CRL & ~((0xFu<<12)|(0xFu<<16)|(0xFu<<20)|(0xFu<<24)))
                | (0x3u<<12)|(0x3u<<16)|(0x3u<<20)|(0x3u<<24);   /* PE3,4,5,6 out PP */
      mon_irq_restore(pm); }
    g_txgpio_ready=1;
}
/* The analog TX map is stock's 25 kHz bandwidth profile. Stock's analog key writes 0x58=0x8405, 0x40=0x0030, then (an
 * analog channel) this profile, then 0x0A bits 14:11 = 7, the 0x0A RMW &0x780F|0x3A0, 0x44 (rf_ana_tx_gain44) on
 * analog, 0x41=0x070F, and 0x64. It replaces an 868-derived table that wrote 0x13=0xB100 (the AT1846N arm; an AT1846S
 * takes 0xA100) and 0x32/0x34 values no D878 arm has. The same profile is what the RX path replays (g_stock_rxaudio,
 * audio.inc.c), so RX and TX set one chain.
 * Gated: check_rxaudio_table.py walks stock's profile in the image and compares the head, the arms and the tail. */
static const uint16_t g_ana_wide_arm[2][3] = {           /* 0x32,0x33,0x34 — the profile's two arms */
    {0x75E3,0x4495,0x2B89},                               /* [0] < 200 MHz and >= 300 MHz */
    {0x75E4,0x4495,0x2B8B},                               /* [1] 200 .. 300 MHz */
};
static const uint16_t g_ana_wide_tail[][2] = {           /* the profile from 0x3A on, verbatim and in order */
    {0x3A,0x44C3},{0x3C,0x0408},{0x41,0x070F},{0x3F,0x29D2},{0x48,0x1E3B},{0x50,0x010A},
    {0x56,0x0B22},{0x60,0x203E},{0x62,0x2346},{0x65,0x248A},{0x66,0xFF2E},{0x7F,0x0001},
    {0x07,0x0214},{0x08,0x0224},{0x09,0x0314},{0x0A,0x0324},{0x0B,0x0344},{0x0C,0x0384},   /* bank 1 biquads */
    {0x0D,0x1384},{0x0E,0x1B84},{0x0F,0x3F84},{0x12,0xE0EB},{0x7F,0x0000},
};
static void rf_ana_wide_profile(uint32_t khz){
    at1846_write(0x0A, 0x43A0);
    at1846_write(0x13, rf_chip_1846n() ? 0xB100u : 0xA100u);   /* the AT1846N flag (NAND "1846N") */
    at1846_write(0x15, 0x1F00);
    const uint16_t *t = g_ana_wide_arm[(khz >= 200000u && khz < 300000u) ? 1 : 0];
    at1846_write(0x32, t[0]); at1846_write(0x33, t[1]); at1846_write(0x34, t[2]);
    for(unsigned i=0;i<sizeof(g_ana_wide_tail)/sizeof(g_ana_wide_tail[0]);i++)
        at1846_write((uint8_t)g_ana_wide_tail[i][0], g_ana_wide_tail[i][1]);
}
/* Stock's 12.5 kHz analog profile, verbatim and in order (0x13 is its chip branch, as the wide one's). Stock reaches it
 * on receive and on the key the same way. Its 0x35/0x36 = 0x51EC are stock's own (tone1/tone2 freq, read only while the
 * tone engine runs). Gated: check_analog_stock. */
static const uint16_t g_ana_narrow_tail[][2] = {         /* the narrow profile from 0x15 on */
    {0x15,0x1100},{0x34,0x2B8E},{0x32,0x4495},{0x33,0x4493},{0x34,0x2B8E},{0x35,0x51EC},{0x36,0x51EC},{0x3A,0x40C3},
    {0x3C,0x0408},{0x41,0x070F},{0x3F,0x28D0},{0x48,0x1D3B},{0x50,0x010A},{0x56,0x0B22},{0x60,0x1CB8},{0x62,0x0A10},
    {0x65,0x2494},{0x66,0xEB2E},{0x7F,0x0001},
    {0x07,0x020C},{0x08,0x0214},{0x09,0x030C},{0x0A,0x0314},{0x0B,0x0324},{0x0C,0x0344},              /* bank 1 biquads */
    {0x0D,0x1344},{0x0E,0x1B44},{0x0F,0x3F44},{0x12,0xE0EB},{0x7F,0x0000},
};
static uint16_t rf_rx_0a(void);   /* below: the ONE receive 0x0A — 0x4380 for a narrow analog channel */
static void rf_ana_narrow_profile(void){
    at1846_write(0x0A, rf_rx_0a());
    at1846_write(0x13, rf_chip_1846n() ? 0xB100u : 0xA100u);   /* the AT1846N flag (NAND "1846N") */
    for(unsigned i=0;i<sizeof(g_ana_narrow_tail)/sizeof(g_ana_narrow_tail[0]);i++)
        at1846_write((uint8_t)g_ana_narrow_tail[i][0], g_ana_narrow_tail[i][1]);
}
/* the analog profile for the channel's Band width (stock's bandwidth test picks wide or narrow) */
static void rf_ana_profile(uint32_t khz){ if(g_ana_wide) rf_ana_wide_profile(khz); else rf_ana_narrow_profile(); }
/* TX output power = GD32 DAC0 (PA4) APC voltage @ 0x40007408 (code<<4). Stock: power code on key,
 * 0 on un-key (PA drive OFF). reg 0x44 is only the AT1846S internal gain, NOT the PA throttle.
 * Leaving DAC0 at idle 0x800 = unthrottled PA = overheating. apc = 8-bit code; 0 = PA off. */
#define DAC0_CTL  REG(0x40007400u)
#define DAC0_DHR  REG(0x40007408u)
/* The DAC peripheral clock (RCU_APB1EN bit29 = DACEN) must be on: on GD32 a write to an unclocked peripheral is a
 * silent no-op, so without it every DAC write (APC, FM, analog volume) goes nowhere. Stock enables it. Idempotent. */
static void dac_clock_on(void){ RCU_APB1EN |= (1u<<29); }
/* Hard TX-power ceiling at the ONE hardware choke point. Every keyed-TX path reaches the PA power DAC through here —
 * rf_tx_carrier, engine hw_apply (via rf_tx_carrier), analog TX, and the per-slot DMR voice bias (voice.inc.c calls
 * dac0_apc directly, bypassing rf_tx_carrier's g_apc_cap). So clamping HERE makes it structurally impossible to key the
 * PA above THIS radio's calibrated Turbo, whatever the caller or a bad override. code8==0 is PA-OFF and is NEVER
 * clamped up. rf_apc_turbo_cap reads the current-freq (g_cur_khz) Turbo cal from the per-unit NAND (cal-invalid -> safe
 * Low 70, never full). */
static void dac0_apc(uint32_t code8){
    dac_clock_on(); DAC0_CTL |= 1u|(1u<<1);   /* DEN0 + DBOFF0 (DAC0 buffer OFF, hi-Z) — stock's DAC_CTL=0x00030003 */
    uint8_t c = (uint8_t)(code8 & 0xFFu);
    /* The trip test and the DHR write are ONE step: a SysTick interlock trip landing between them would leave DAC0
     * driven after the ISR had zeroed it. PRIMASK is saved and restored, so this nests inside the callers' own masks. */
    uint32_t pm; __asm__ volatile("mrs %0, primask\n\tcpsid i" : "=r"(pm) :: "memory");
    if(g_pa_tripped) c = 0u;                            /* no route re-drives a tripped key */
    /* Arm the hard PA-on cap HERE — the single owner every PA-drive route passes through (rf_tx_carrier, engine
     * hw_apply, analog TX, and the per-slot DMR/dPMR voice bias); arming in rf_tx_carrier would miss the dPMR path.
     * Note: arm ONLY on the 0->non-zero edge (`!g_keydown_armed`) and NEVER disarm on c==0: the TDMA slot gate slams
     * APC to 0 and back every 30 ms, so disarming here would restart the deadline every slot and the cap would never
     * fire. Disarm belongs to the un-key paths only. */
    if(c && !g_keydown_armed){ g_keydown_t0 = DWT_CYCCNT; g_keydown_armed = 1u; g_keydown_tripped = 0u; }
    if(c){                                             /* c==0 = PA-off: leave it off */
        uint8_t tcap = rf_apc_turbo_cap(g_cur_khz);    /* per-band Turbo cal = the absolute PA ceiling */
        if(c > tcap)      c = tcap;                     /* never key above Turbo */
        if(c > g_apc_cap) c = g_apc_cap;               /* bench EMI cap (defense-in-depth; default 0xFF) */
    }
    DAC0_DHR = (uint32_t)((uint32_t)c << 4);
    __asm__ volatile("msr primask, %0" :: "r"(pm) : "memory");
}
/* THE DMR TDMA SLOT GATE — stock's PD0 EXTI0 handler, which is the DMR per-slot RF gate and the "RF Transmit Control
 * (MCU Generate)" of SCT3258 datasheet Figure 5-5:
 *
 *     if (tx_active && (channel_mode & 3) != 0 && submode_flag == 0) {   // digital channels only
 *         if (gpio_input_read(PD0) == 0) {        // RF_TIMING LOW  = our slot is OFF
 *             gpio_brr_clear(GPIOE, 0x40);        //   PE6 -> antenna back to RX
 *             gpio_brr_clear(GPIOC, 0x10);        //   PC4 -> RX front-end back ON
 *             dac0_apc_write(0);                  //   APC = 0 -> PA drive OFF
 *         } else {                                // RF_TIMING HIGH = our slot is ON
 *             gpio_bop_set(GPIOC, 0x10);
 *             gpio_bop_set(GPIOE, 0x40);
 *             dac0_apc_write(tx_power_setpoint);  //   APC = power -> PA drive ON
 *         }
 *     }
 *     exti_clear_pending(1);                      // EXTI line 0 = PD0
 *
 * Stock does a FULL T/R FLIP every 30 ms — it genuinely listens in the other timeslot — and the ~30 dB on-air gating is
 * the APC DAC being slammed to zero.
 *
 * PD0 IS RF_TIMING, NOT AN ACCESSORY PTT: during a keyed DMR TX it is the only pin in the GPIO space carrying a clean
 * 50%-duty square wave at the slot period, and stock arms EXTI line 0 on exactly it.
 *
 * Driven by the EXTI0 interrupt on PD0, stock's own mechanism: exact edge timing, and no dependence on the main thread
 * happening to be inside a delay. The startup vector table carries IRQ 0..59 (blink/startup_gd32f303.c); with a table
 * that stops after SysTick, arming NVIC EXTI0 would fetch a vector from past its end and branch into whatever flash
 * followed, while the PA is keyed.
 * Note: `hw slotgate selftest` fires EXTI0 via EXTI_SWIEV with the gate disarmed, so a wrong vector faults with the PA
 * off (a reset) rather than leaving a stuck transmitter.
 *
 * Note: INTERLOCK: the tick is gated on g_tx_active, which `rf_tx_off` clears BEFORE it drops APC. So once an un-key
 * begins, the gate cannot re-assert PA drive even if slotgate_disarm() were missed. That interlock, not the disarm
 * call, is what makes this safe. */
/* The setter is `hw slotgate on|off` (engine.inc.c). Keep the purpose on the DECLARATION LINE: gen_cmd_manifest reads
 * the declaration-line comment (or the last comment line before the declaration) as the knob's description in
 * COMMANDS.md. (Do not quote a comment terminator inside this prose: it ends the comment early and breaks the
 * build.) */
static volatile uint8_t  g_dmr_slotgate   = 1u;   /* TDMA slot gate, default ON (bench-verified) — `hw slotgate on|off` */
/* g_slotgate_armed + g_slotgate_last: declared beside g_slotgate_apc; rf_hop_fast reads them. */
static volatile uint32_t g_slotgate_edges = 0;    /* telemetry: slot transitions actually gated */
/* Edge-interval instrument. The edge COUNT alone cannot say whether the gate runs on the right cadence (SCT3258 §5.3
 * specifies RF_TIMING as "a square wave with a period of 60 milliseconds"): counting proves the gate RUNS; only an
 * interval says whether it runs on the SLOT. Recorded in tenths of a millisecond, in slotgate_tick() at the confirmed
 * level change (NOT per ISR entry — a glitch that re-enters the ISR without changing the level is not an edge and must
 * not enter the statistics). Cost: a subtract and a store, inside a handler that already does three GPIO writes and a
 * DAC write. */
#define SGI_N 64
static volatile uint16_t g_sgi[SGI_N];            /* ring of edge intervals, units of 0.1 ms */
static volatile uint8_t  g_sgi_w = 0, g_sgi_n = 0;
static volatile uint32_t g_sgi_prev = 0;
/* Whole-key histogram. A last-64 ring can report a perfect 30.0 ms half-period while the key's mean interval is far
 * shorter: the fast edges are early and the ring cannot see them. So EVERY edge of the key is bucketed, with the time
 * of the last sub-20 ms interval — that timestamp says whether the fast phase ENDS. */
static volatile uint32_t g_sgi_hist[8];           /* <1 <2 <5 <10 <20 <25 <35 >=35 ms */
static volatile uint32_t g_sgi_t0 = 0;            /* g_boot_ms at arm (DWT wraps at 35.79 s) */
static volatile uint32_t g_sgi_lastfast = 0;      /* ms from arm of the last interval < 20 ms */
/* How long the gate was actually ARMED. The gate arms at the PA key, while g_txlast_ms is timed from the hold loop, so
 * the TX-start wire, the 0x43 pump and the whole teardown sit OUTSIDE the reported keyed time but INSIDE the key (the
 * PA is hot for all of it). Measure the window rather than infer it. */
static volatile uint32_t g_slotgate_armms = 0;
static void slotgate_tick(void){
    if(!g_slotgate_armed || !g_tx_active || g_pa_tripped) return;   /* the interlock (see the header) */
    int hi = gpio_read(3u, 0u) ? 1 : 0;                  /* PD0 = SCT RF_TIMING */
    if(hi == g_slotgate_pd0) return;                     /* unchanged slot costs one GPIO read */
    g_slotgate_pd0 = hi;
    /* Stock's edge order:
     *   ON:  PE6 set, PC4 set, 4 us, THEN DAC0 (stock shapes a ramp at High/Turbo — not ported)
     *   OFF: DAC0 -> 0 (ramp at High/Turbo), 4 us, THEN PC4 and PE6 cleared.
     * Never move the antenna T/R with the PA still driven. */
    if(hi){ g_slotgate_last = 1; pin_pe6_antenna(1); pin_pc4_rx_frontend(0); dwt_delay_us(4u); dac0_apc(g_slotgate_apc); }
    else if(!g_slotgate_hold){ g_slotgate_last = 0; dac0_apc(0); dwt_delay_us(4u); pin_pc4_rx_frontend(1); pin_pe6_antenna(0); }
    /* else: HOLD — the fall is seen (g_slotgate_pd0, the edge count, the interval the off-slot test times from) and
     * nothing is driven: the PA and the T/R state stay as the rise left them. */
    g_slotgate_edges++;
    { uint32_t now = DWT_CYCCNT, d = now - g_sgi_prev; g_sgi_prev = now;
      uint32_t t10 = d / (CYCLES_PER_MS/10u);            /* tenths of a ms */
      if(t10 > 65535u) t10 = 65535u;
      g_sgi[g_sgi_w] = (uint16_t)t10;
      g_sgi_w = (uint8_t)((g_sgi_w + 1u) % SGI_N);
      if(g_sgi_n < SGI_N) g_sgi_n++;
      g_sgi_hist[ t10<10u?0: t10<20u?1: t10<50u?2: t10<100u?3: t10<200u?4: t10<250u?5: t10<350u?6:7 ]++;
      if(t10 < 200u) g_sgi_lastfast = g_boot_ms - g_sgi_t0; }
}
/* median/min/max of the interval ring — insertion sort of <=64 u16 on a cold path. */
static void slotgate_ivl_report(void){
    uint8_t n = g_sgi_n;
    if(!n){ puts_("  RF_TIMING edge intervals: none recorded\n"); return; }
    uint16_t v[SGI_N];
    for(uint8_t i=0;i<n;i++) v[i] = g_sgi[i];
    for(uint8_t i=1;i<n;i++){ uint16_t k=v[i]; int j=i-1; while(j>=0 && v[j]>k){ v[j+1]=v[j]; j--; } v[j+1]=k; }
    puts_("  RF_TIMING edge intervals (last "); putdec(n); puts_(", 0.1 ms): min=");
    putdec(v[0]); puts_(" med="); putdec(v[n/2]); puts_(" max="); putdec(v[n-1]);
    puts_("   -> half-period med "); putdec(v[n/2]/10u); putc_('.'); putdec(v[n/2]%10u);
    puts_(" ms (stock RF_TIMING = 30.0 ms half of a 60 ms square wave)\n");
    { static const char *lbl[8] = {"<1ms","<2ms","<5ms","<10ms","<20ms","<25ms","<35ms",">=35ms"};
      puts_("  whole-key interval histogram:");
      for(int i=0;i<8;i++){ puts_(" "); puts_(lbl[i]); puts_("="); putdec(g_sgi_hist[i]); }
      puts_("\n  gate ARMED for "); putdec(g_slotgate_armms);
      puts_(" ms (cross-check: should track the PA-hot window above/`hw txlast keyed=`)");
      puts_("\n  last sub-20ms edge at "); putdec(g_sgi_lastfast);
      puts_(" ms from key (0 = none; a NON-ZERO value near the key length means the fast phase never ends)\n"); }
}
/* EXTI0 on PD0 — stock's own mechanism. AFIO_EXTISS0[3:0] = 3 selects port D for EXTI line 0; both edges; NVIC IRQ
 * 6. */
#define AFIO_EXTISS0  REG(0x40010008u)
#define EXTI_INTEN    REG(0x40010400u)
#define EXTI_RTEN     REG(0x40010408u)
#define EXTI_FTEN     REG(0x4001040Cu)
#define EXTI_SWIEV    REG(0x40010410u)
#define EXTI_PD       REG(0x40010414u)
#define NVIC_ISER0    REG(0xE000E100u)
#define NVIC_ICER0    REG(0xE000E180u)
#define NVIC_IPR1     REG(0xE000E404u)      /* IRQ 4..7; EXTI0 = IRQ6 -> byte 2 */
static volatile uint32_t g_slotgate_isr = 0;         /* ISR entry count — proves the vector, independent of edges */
void EXTI0_IRQHandler(void){
    EXTI_PD = 1u;                            /* clear pending FIRST (write-1-to-clear) so a level that
                                              * changes again during the handler is not lost */
    g_slotgate_isr++;
    slotgate_tick();
}
static void slotgate_exti_init(void){
    static uint8_t done = 0;
    if(done) return;
    RCU_APB2EN |= (1u<<0);                   /* AFIO clock — required to write EXTISS */
    AFIO_EXTISS0 = (AFIO_EXTISS0 & ~0xFu) | 0x3u;   /* EXTI line 0 source = port D (PD0) */
    EXTI_RTEN |= 1u; EXTI_FTEN |= 1u;        /* both edges: slot on AND slot off */
    EXTI_PD = 1u;                            /* discard anything latched while we were configuring */
    /* Priority 0x40: well above PendSV (0xFF, deliberately lowest) so slot timing is not held off by the
     * scheduler, but not 0 -- it has no business preempting a fault or the highest-priority work. */
    NVIC_IPR1 = (NVIC_IPR1 & ~(0xFFu<<16)) | (0x40u<<16);
    done = 1;
}
/* Armed from EVERY TX key path: dtx_run (dmr_tx.inc.c), dmr_drv_tx_key (mode_dmr.inc.c — `dmr2 tx`, which every
 * recipe keys with) and hw_dmr_tx_sctcommanded (`hw txsct`), each with the apc its own hw_apply used.
 * check_slotgate_wiring.py pins the set, so a further key path cannot ship armed-on-paper. A gate armed on one path of
 * three reads exactly like a dead device: zero gated edges while PD0 toggles (R-C6).
 * Measured on hardware: 676 gated edges against ~687 expected for a 20614 ms armed window at 30 ms half-slots,
 * interval median 30.0 ms (the SCT3258 §5.3 half of a 60 ms square wave), no interval under 20 ms; TX unaffected
 * (relayed 337 in both arms, delivered 402/402 against the controls' 403/401), 0 faults. (Fast early edges seen with an
 * earlier polled gate were an artefact of the polling, not something the device does.) */
static void slotgate_arm(uint8_t apc){
    /* Reset the telemetry BEFORE the enable check: a key-down with the gate disabled must not leave the previous key's
     * numbers on display (a stale latch reads like a live measurement). Every call site invokes this unconditionally,
     * so the counters always mean "the last key-down". */
    g_slotgate_edges = 0; g_sgi_n = 0; g_sgi_w = 0; g_sgi_prev = DWT_CYCCNT;
    g_sgi_t0 = g_boot_ms; g_sgi_lastfast = 0;
    for(int _i=0;_i<8;_i++) g_sgi_hist[_i] = 0;
    if(!g_dmr_slotgate) return;
    g_slotgate_apc = g_hop_drive_owed ? 0u : apc;   /* an unlocked key's drive is OWED, not armed */
    g_slotgate_hold = slotgate_hold_policy();       /* THIS over's: the bench override, else the setting on a hopping channel */
    g_slotgate_pd0 = 1; g_slotgate_last = 1; g_slotgate_armed = 1;
    slotgate_exti_init();
    EXTI_PD = 1u;                            /* start clean; do not act on a stale edge from before the key */
    EXTI_INTEN |= 1u;
    NVIC_ISER0 = (1u<<6);                    /* enable EXTI0 (IRQ 6) */
}
/* Disarm and leave the PA in the fully-keyed state, so whatever the caller does next behaves exactly as
 * it did before this gate existed; rf_tx_off then un-keys as the single owner.
 * Note: mask the interrupt FIRST. g_slotgate_armed alone would still leave an ISR able to fire between the flag clear
 * and the un-key; masking at both the EXTI and the NVIC makes the gate provably quiet before anything touches the PA.
 * The g_tx_active interlock inside slotgate_tick() remains as the backstop. */
static void slotgate_disarm(void){
    EXTI_INTEN &= ~1u;
    NVIC_ICER0 = (1u<<6);
    EXTI_PD = 1u;
    if(!g_slotgate_armed) return;
    g_slotgate_armms = g_boot_ms - g_sgi_t0;
    g_slotgate_armed = 0;
    /* a TRIPPED key keeps its antenna on RX and its drive at 0: this re-drive is for a live over leaving the gate */
    if(g_tx_active && !g_pa_tripped){ pin_pc4_rx_frontend(0); pin_pe6_antenna(1); dac0_apc(g_slotgate_apc); }
}
/* The FAULT landing's disarm (pa_fault_land, io.inc.c): the gate comes down and NOTHING is re-driven — the landing has
 * just dropped PE5/PE6/DAC0 and latched the trip. Safe from any context (register writes + two stores). */
static void slotgate_disarm_fault(void){
    EXTI_INTEN &= ~1u;
    NVIC_ICER0 = (1u<<6);
    EXTI_PD = 1u;
    g_slotgate_armed = 0; g_slotgate_apc = 0u;
}
/* `hw slotgate selftest` — prove the new vector table entry WITHOUT keying the PA. Configures EXTI0 and
 * fires it in software (EXTI_SWIEV) with the gate DISARMED, so slotgate_tick() no-ops on the g_tx_active
 * interlock and nothing can touch the PA. If the vector were wrong this faults with the PA off, which is
 * a reset; getting that wrong with the PA keyed is a stuck transmitter. Hence: software first. */
static uint32_t slotgate_selftest(uint32_t n){
    slotgate_exti_init();
    uint32_t before = g_slotgate_isr;
    EXTI_INTEN |= 1u; NVIC_ISER0 = (1u<<6);
    for(uint32_t i=0;i<n;i++){ EXTI_SWIEV = 1u; rf_msdelay(2); }
    EXTI_INTEN &= ~1u; NVIC_ICER0 = (1u<<6); EXTI_PD = 1u;
    return g_slotgate_isr - before;
}
/* PB9 is not a TX-bias PWM: it is analog through every stock key-down, and its job is stock's beep PWM output (TIMER3,
 * beep.inc.c). */
/* Digital-mode TX AT1846S modulator = stock's digital (PTT-active) modulator block: reg 0x32=0x44d5, band-dependent
 * 0x33/0x34, and a VOICE-SHAPING biquad (not a flat filter).
 *  - reg 0x32 is agc_target_pwr, NOT deviation; the real TX deviation is reg 0x59, and stock digital writes reg 0x59=0
 *    (the AT1846S internal FM-dev path MUTED; the SCT's 4FSK enters via two-point modulation).
 *  - stock applies exactly ONE modulator block (the analog block followed by another is a double write).
 * Post-block gain: reg 0x41=0x70f voice_gain_tx, reg 0x44=0x0bff gain_tx.
 * vhf = (khz < 200 MHz). The digital route (0x58/0x40) is set explicitly (the key does not enter via a digital RX). */
/* reg 0x59 = the AT1846S voice-FM-DEVIATION SCALER (xmitter_dev[15:6]), 0 here. Do not set it to the D878 map's 0x0C50:
 * measured with the same tool (HackRF RMS, self-source key at 436.325): stock 945 Hz, reg 0x59 = 0 -> 391 Hz, reg 0x59
 * = 0x0C50 -> 113 Hz (ATTENUATED). This fork's 4FSK rides the reg 0x40-bit0 DC-coupled "low-freq-audio" path (below),
 * and a NONZERO reg 0x59 attenuates that path instead of adding to it. 0x0C50 belongs to the D878's DIFFERENT
 * modulation path (reg 0x58 = 0x840d, no reg 0x40=0x31 bit, and the ~11 registers this fork omits): one register cannot
 * be swapped between the two coupled architectures. Reaching stock's deviation means porting the whole D878 map as a
 * coherent block, not poking reg 0x59 here. `voice txdev` A/B knob: literal overrides (0xFFFF = analog
 * `rf_tx_dev59` ref). */
static uint16_t g_dmr_txdev = 0x0000u;
/* Stock's LOAD-then-ZERO of the TX deviation register at key-down is reproduced unconditionally (see the 0x59 write
 * below): it is stock's measured key-down sequence, adopted because it is what stock does (it was ruled out as the
 * cause of a deviation collapse). */
/* Three more stock key-down details, unconditional:
 *   0x0A  stock does a double READ-MODIFY-WRITE 4381 -> 3b81 -> 3ba1, not the endpoint written flat.
 *   0x1F  stock RE-WRITES the band path immediately AFTER tx_on.
 *   PE3/PE4  stock CLEARS them at the key (audio amp down for TX). */
/* Two measured timing differences from stock's key, not adopted (the key runs as it always shipped):
 *   FRONT-END TEARDOWN   stock drops PE3/PE4 at -13.9 ms, PC4 at -12.2, PE0/PA7 at -12.0, THEN keys. This firmware
 *                        drops PC4/PA7/PE0 ~42 us before tx_on, and PE3/PE4 after the ramp.
 *   ANTENNA              stock switches PE6 to TX at +107 ms AFTER tx_on; here PE6 follows the relock wait.
 * Warning: PE5 must move with PE6. Stock never enables the external PA in any captured key, so delaying the antenna
 * alone would leave this PA driving into the RX path for 107 ms — a hardware hazard stock never creates. Adopting
 * stock's timing would be a change with its own measurement. */
/* Tentative definition: g_amp_on_pins is DEFINED with its initialiser in audio.inc.c, which the
 * amalgamation includes AFTER this file. Declaring it here lets rf_tx_off restore the amp pins from
 * the same shadow `ampcfg` writes, instead of rf.inc.c inventing a second opinion about which pins
 * mean "audio on" — which is how two sources of truth start. */
static uint32_t g_amp_on_pins;
/* Reg 0x64 and 0x44 on the DMR TX path.
 *   reg 0x64 — stock writes it per band (the TX voice-processing block 0x60-0x66). The digital value is 0x2BD6
 *              (table[8]<<7 | table[23] = 0x57<<7|0x56; rf_reg64(1), idx 8). If 0x64 is a TX audio compander/limiter,
 *              a wrong default would COMPRESS the 4FSK (which rides the reg0x40 low-freq-audio path). 0xFFFF = don't
 *              write.
 *   reg 0x44 — the TX gain. */
/* Default is the SENTINEL 0xFFFE = "compute from the stock tables" (rf_reg64(1)) = 0x2BD6, byte-identical to the stock
 * capture, from the same source as the analog branch so the two cannot drift apart.
 * 0xFFFF = don't write (old baseline); any other value = explicit literal override. */
#define REG64_COMPUTE 0xFFFEu
static uint16_t g_dmr_reg64 = REG64_COMPUTE;   /* reg 0x64 TX voice-proc; a build-time constant */
static uint16_t dmr_reg64_wire(void){ return (g_dmr_reg64==REG64_COMPUTE) ? rf_reg64(1) : g_dmr_reg64; }
static uint16_t g_dmr_reg44 = 0x0BFFu;   /* reg 0x44 TX gain = the D878's digital TX value */
static uint16_t g_dmr_reg41 = 0x070Fu;   /* reg 0x41 voice_gain_tx = the D878's digital TX value */
/* `rf_regdump()` — read the AT1846S back, in the condition that matters. A static comparison of
 * digital_tx_at1846_fork() against stock's DMR-TX capture finds the map byte-identical on every register stock
 * writes, so the remaining question is not "what do we intend to write" but "what does the chip actually HOLD while
 * transmitting" — the two differ if a write is masked, reordered, or undone. Only the chip can answer that.
 *
 * Note: READBACK IS NOT WRITEBACK on this part, and mismatches on these are EXPECTED, not defects:
 *   0x29/0x2A  write-only frequency latches — readback returns PLL state, not the written word
 *   0x30       mixes control with RO status bits -> readback != written
 *   0x27       the VCO cal REWRITES bit 0x0800 (seed 0x6CA4 reads back 0x64A4) — that is the cal working
 *   0x0D 0x1B 0x1C  pure status (PLL lock / RSSI / flags)
 *   0x13 0x44  carry RO bits in the low byte / high nibble
 * The header printed with the dump repeats this, so the next reader cannot mistake a latch for a bug.
 *
 * Bank 0 only (it never touches 0x7F). `rf page0` / `rf page1` dump both banks in full (un-keyed — page1 toggles
 * 0x7F). */
static const uint8_t g_regdump[] = {
    0x00,0x04,0x05,0x0A,0x0D,0x13,0x15,0x1B,0x1F,0x27,0x29,0x2A,0x30,0x31,0x32,0x33,0x34,0x35,0x36,
    0x3A,0x3C,0x3F,0x40,0x41,0x42,0x43,0x44,0x45,0x47,0x48,0x4A,0x4D,0x4E,0x4F,0x50,0x53,0x54,0x55,
    0x56,0x57,0x58,0x59,0x5A,0x5B,0x60,0x62,0x63,0x64,0x65,0x66,
    /* The cap bank 0x67-0x79: in stock's bring-up (0x67-0x76 mostly 0, 0x6a=0x0410, 0x77=0x2284, 0x78=0xd984,
     * 0x79=0x1e3c), written once from static values. If a crystal-loading cap bank is wrong, the reference is wrong.
     * Note: undocumented in the AT1846S Programming Guide, so readback semantics are unknown: treat a mismatch as a
     * LEAD to verify, not a proven fault. */
    0x67,0x68,0x69,0x6A,0x6B,0x6C,0x6D,0x6E,0x6F,0x70,0x71,0x72,0x73,0x74,0x75,0x76,0x77,0x78,0x79,
    0x7F,
};
static void rf_regdump(const char *tag){
    puts_("=== AT1846S REGDUMP ["); puts_(tag); puts_("]  khz=");
    putdec(g_cur_khz); puts_("  mode="); putdec(g_mode); putc_('\n');   /* (g_rf_dir is declared later in this TU; the tag carries the condition) */
    puts_("  (readback != writeback for 0x29/0x2A latches, 0x30/0x13/0x44 RO bits, 0x27 VCO-cal, 0x0D/0x1B status,\n"
          "   and 0x35/0x36 WHILE KEYED — both read 0xA68E during TX regardless of what is written; see below)\n");
    for(unsigned i=0;i<sizeof(g_regdump);i++){
        if((i % 6u)==0u) puts_("  ");
        puts_("0x"); puthex(g_regdump[i],2); putc_('=');
        puthex(at1846_read(g_regdump[i]),4);
        puts_(((i % 6u)==5u) ? "\n" : "  ");
    }
    if((sizeof(g_regdump) % 6u)!=0u) putc_('\n');
}
static void digital_tx_at1846_fork(int vhf, int narrow){
    /* --- stock's digital modulator block (bank 0) --- */
    at1846_write(0x0A,0x4381);
    at1846_write(0x13, rf_chip_1846n() ? 0xB100u : 0xA100u);   /* stock's chip branch: B100 only on an
                                                                 * AT1846N; an AT1846S takes 0xA100 for DIGITAL on
                                                                 * both bands (stock's UHF DMR-TX writes 0xA100) */
    at1846_write(0x15,0x1100);
    at1846_write(0x32,0x44D5);
    at1846_write(0x33, vhf?0x44DD:0x44D5);
    at1846_write(0x34, vhf?0x2392:0x2398);
    at1846_write(0x35,0x50A9); at1846_write(0x36,0x50A9);
    at1846_write(0x3C,0x1A32); at1846_write(0x41,0x4006); at1846_write(0x3A,0x40C3);
    at1846_write(0x3F,0x28D0); at1846_write(0x48,0x203E);
    at1846_write(0x50,0x010B); at1846_write(0x56,0x0B02);
    at1846_write(0x60,0x101E); at1846_write(0x62,0x0A10);
    at1846_write(0x65,0x2494); at1846_write(0x66,0xEB2E);
    /* --- voice-shaping biquad (bank 1) — stock's coefficients, not a flat 0x3f44 --- */
    at1846_write(0x7F,0x0001);
    at1846_write(0x07,0x020C); at1846_write(0x08,0x0214);
    at1846_write(0x09,0x030C); at1846_write(0x0A,0x0314);
    at1846_write(0x0B,0x0324); at1846_write(0x0C,0x0344);
    at1846_write(0x0D,0x1344); at1846_write(0x0E,0x1B44); at1846_write(0x0F,0x3F44);
    at1846_write(0x12,0xE0EB);
    at1846_write(0x7F,0x0000);                          /* back to bank 0 */
    /* --- post-modulator gain + the digital mode dispatch --- */
    at1846_write(0x41,g_dmr_reg41);                     /* voice_gain_tx 0x070F (stock: overrides 0x4006) */
    at1846_write(0x44,g_dmr_reg44);                     /* TX gain 0x0BFF = the D878's digital TX value (R-R3) */
    /* The 0x59 load-then-zero, measured off stock's own key-down: stock writes 0x59 = 0x0C50 (the deviation value),
     * then two other registers, then 0x59 = 0x0000 about 300 us later and ~500 us before keying. The final state is the
     * same as writing only the zero, so no register snapshot can see it; a transaction capture can. 0x59 is the TX
     * deviation register, and a register loaded then cleared right before the key is the shape of a latch load.
     * 0x0C50 is stock's static init value (in g_rf_init, from the D878 image), not per-unit cal. */
    {   /* Unconditional — stock's own key-down sequence: 0x59=0x0C50, then 0x64 and 0x4E, then 0x59=final ~300 us
         * later. Writing only the endpoint is not the same transaction even though the final state matches. */
        at1846_write(0x59, 0x0C50);                     /* stock's LOAD */
        { uint16_t r64=dmr_reg64_wire(); if(r64 != 0xFFFFu) at1846_write(0x64,r64); }
        at1846_write(0x4E,0x2002);
    }
    at1846_write(0x59, (g_dmr_txdev==0xFFFFu)?rf_tx_dev59(0):g_dmr_txdev); /* voice-FM-dev scaler (g_dmr_txdev) */
    /* --- digital route: FLAT / DC-coupled "low-freq-audio" mode (as stock and OpenGD77) --- */
    at1846_write(0x58,0x80E5);                          /* voice HP/LP filters BYPASSED (flat passband) */
    at1846_write(0x40,0x0031);                          /* bit0=1 = "low-freq-audio"/DC-coupled digital mod (OpenGD77 "MAGIC bit"; FM=0x30) */
    /* --- stock's digital-TX writes in its TX-on state machine --- */
    /* reg0x0A — padrv_ibit=7 + pabias_voltage=0x21, by stock's PATH, not only its endpoint: stock's key-down does a
     * double READ-MODIFY-WRITE (measured: RD 4381, WR 3b81, RD 3b81, WR 3ba1) — bits 11-14 first, then bit 5. The
     * same final value written flat in one write puts different edges on the bus. */
    (void)at1846_read(0x0A);
    at1846_write(0x0A,0x3B81);                          /* padrv_ibit first, pabias still low */
    (void)at1846_read(0x0A);
    at1846_write(0x0A,0x3BA1);                          /* then pabias_voltage=0x21 */
    {   /* Not repeated here: the latch block above already sent 0x4E and 0x64, in stock's order and at stock's
         * position. These would double-write both on every key. */
#if 0
        at1846_write(0x4E,0x2002);                      /* disable CTCSS/CDCSS on the digital carrier (stock's DMR sub-audio branch) */
        { uint16_t r64=dmr_reg64_wire(); if(r64 != 0xFFFFu) at1846_write(0x64,r64); }
#endif
    }
}

/* The shipping DMR map, digital_tx_at1846_fork, is stock's DIGITAL arm, tap for tap (verified against the D878
 * binary, and against stock's own captured DMR key-down: 0x60=101e and the graduated biquad). For reference:
 *   - the digital arm: 0x60=101e 0x62=0a10 0x65=2494 0x66=eb2e, and the GRADUATED biquad 07=020c 08=0214 09=030c
 *     0a=0314 0b=0324 0c=0344 0d=1344 0e=1b44 0f=3f44 — exactly what is written above.
 *   - the OTHER branch (stock picks between them on its bandwidth/mode test) has sixteen flat 0x3F44 taps and
 *     0x60=203e 0x62=2346 0x65=248a 0x66=ff2e — the ANALOG values. It is not the digital map.
 *   - stock's AT1846S power-on INIT is g_rf_init, not a "DMR-TX map"; the real per-channel map runs ONCE PER CHANNEL
 *     ENTRY, not per key.
 *   - 0x58 / 0x40 are stock's own channel-setup values:
 *       analog : 0x58=0x8085, 0x40=0x30      digital: 0x58=0x80E5, 0x40=0x31
 *     (0x840D is only the INIT value.)
 * Verify claims about this map against the binary, not against comments.
 * dPMR keeps digital_tx_at1846_fork() as well (separately bench-validated: CHAN_D AES voice works there and must not
 * regress); analog is a different branch entirely. */
/* PA7 is the audio/speaker OUTPUT gate, NOT the AT1846S/RF enable. Stock holds PA7 LOW for DMR TX (its band-nibble
 * re-raise is analog-only) and still keys a carrier, so rf_tx_carrier drives PA7 LOW (stock-faithful; it mutes the
 * speaker during TX). */
/* ---- RF DIRECTION: the single-owner shadow + converge target (hw-state-model refactor) -----------
 * g_rf_dir is the authoritative current RF direction. The bench-verified key/un-key sequences
 * (rf_tx_carrier / rf_tx_off) UPDATE it at their end, so it is always current no matter who drives
 * them. hw_apply() (defined in engine.inc.c) is THE converge entry point: a caller declares intent
 * (hw_target) and hw_apply takes the RF chain to it. The type + forward-decl live HERE so the earlier
 * TUs (rf/rtc_hop/voice) can converge through the one owner instead of poking rf_tx_carrier directly. */
enum { RFDIR_IDLE = 0, RFDIR_RX = 1, RFDIR_TX = 2 };
enum { HW_IDLE = RFDIR_IDLE, HW_RX = RFDIR_RX, HW_TX = RFDIR_TX };
typedef struct {
    uint32_t khz;     /* 0 = keep current (g_cur_khz) */
    uint8_t  dir;     /* HW_IDLE / HW_RX / HW_TX */
    uint8_t  narrow;  /* digital bandwidth: 0 = 25 kHz, 1 = 12.5 kHz */
    uint8_t  apc;     /* TX power (DAC0 code). 0 = NO DRIVE (so `rf tx`'s documented 0=off and an uncalibrated
                       * pairing rung do not key at the user's level). Want the cal? pass rf_apc_cal(khz). */
} hw_target;
static uint8_t  g_rf_dir     = RFDIR_RX;   /* current RF direction (single source of truth) */
static uint32_t g_rf_dir_khz = 0;          /* freq the TX was last keyed at (idempotency check) */
static void hw_apply(const hw_target *t);  /* owner; body in engine.inc.c (after rf_tx_carrier) */

/* PLL-lock trace through the TX key path. Reg 0x0D[15] = pll_lock_det_flag, sampled at four points so two runs can
 * be diffed to find WHERE lock is lost, instead of theorising about which write disturbs the VCO. `rf pllstat`. */
static uint16_t g_pll_trace[9] = {0,0,0,0,0,0,0,0,0};
/* Post-tx_on relock probe. The key's 0x4006->0x4046 is itself an enable transition with chip_cal_en set — the kind
 * that relocks the PLL — and trace point [3] samples immediately after the write, so it would miss a relock that
 * completes later. Points [4..8] sample +1/+2/+5/+10/+20 ms. Gated off by default: the delays sit between tx_on
 * and the PA-bias
 * sequence, so leaving them on would add ~20 ms to every key. `rf pllprobe 1`. */
static uint8_t g_pll_probe = 0u;
/* key-up relock wait: last duration (ms) and how many timed out into the keyed repair */
static uint32_t g_key_relock_ms = 0, g_key_relock_max = 0, g_key_relock_rep = 0;
static uint32_t g_key_rekeys = 0;       /* re-keys issued at key-up (>= g_key_relock_rep: a key may need several) */
static uint32_t g_key_relock_fail = 0;  /* keys still UNLOCKED after every pre-PA re-key: left to the TX watchdog */
/* Pre-PA re-key retries — a deliberate deviation from stock (R-R2). Stock re-keys an unlocked TX only from its 100 ms
 * watchdog. The key-up tx_on lock is bimodal (locks by +1 ms or never) and each re-key is an independent ~70 % try
 * (measured 7 of 10 first-try); a miss left to the watchdog radiates >=100 ms unlocked (3 E-0305 in 18 keys, one over
 * decoded 61.9 %). Retrying BEFORE the PA is enabled costs ~20 ms per try and radiates nothing. Bound 3 => ~3 %
 * residual, which the TX-loop watchdog still re-keys (stock's cadence). Way back: set to 1 / git revert. */
#define KEYUP_REKEY_MAX 3
/* The per-mode TX map, separate from rf_tx_carrier so the key-up AND the keyed PLL re-key repair (pll_repair_keyed)
 * run the SAME writes — stock re-runs its per-mode map on every re-key. */
/* stock's two analog-key 0x0A modifies, pure (padrv_ibit = 7, and the pabias setter's first line) */
static inline uint16_t rf_0a_padrv(uint16_t r){ return (uint16_t)((r & 0x87FFu) | (7u << 11)); }   /* padrv_ibit = 7 */
static inline uint16_t rf_0a_pabias(uint16_t r){ return (uint16_t)((r & 0x780Fu) | 0x03A0u); }     /* pabias */
static void rf_tx_map(uint32_t khz, int narrow){
    g_tx_map_narrow = (uint8_t)(narrow ? 1u : 0u);    /* the re-key repeats the key-up's map exactly */
    if(g_mode==MODE_DMR || g_mode==MODE_DPMR){         /* DIGITAL: stock's digital block + gain + reg0x59=0 */
        /* the fork = stock's digital arm */
        /* The TX map's VHF/UHF 0x33/0x34 words split at 300 MHz, NOT the 200 MHz cal split: stock's key calls the SAME
         * digital map as receive, which tests the channel's RX frequency against 30000000 (10 Hz units). Simplex, so
         * khz is that frequency, and the split is the receive DSP block's own (RX_DSP_SPLIT_KHZ). Differs only for
         * 200-300 MHz channels. */
#ifndef RF_FAULT_TXMAP_CAL_SPLIT   /* fault injection (R-C3): split the TX map at the 200 MHz cal split */
        digital_tx_at1846_fork(khz < RX_DSP_SPLIT_KHZ, narrow); /* ONE modulator block; reg0x59 via g_dmr_txdev */
#else
        digital_tx_at1846_fork(khz < RF_BAND_SPLIT_KHZ, narrow);
#endif
    } else {                                            /* ANALOG: the D878 analog key arm, in its order */
        at1846_write(0x58, 0x8405);                    /* pre-emphasis applied (bit7=0), before the map */
        at1846_write(0x40, 0x0030);                    /* analog route (digital 0x31), before the map */
        rf_ana_profile(khz);                           /* by Band width: the 25 kHz or the 12.5 kHz profile */
        /* No 0x35/0x36 write here: stock's analog key and every callee write neither (0x51EC is the digital map's
         * value). Both are tone1/tone2 frequencies, read only while the tone engine runs (0x7a bit15, off here). TBST
         * writes 0x35 itself. */
        /* Stock's two 0x0A READ-MODIFY-WRITEs, computed as stock computes them: padrv (r & 0x87FF) | 7<<11, then pabias
         * (r & 0x780F) | 0x3A0, each after reading the chip. r is the profile's 0x0A (rf_rx_0a()): WIDE 0x43A0 ->
         * 0x3BA0, 0x3BA0 (stock writes the same value twice — keep the repeat, R-R2); NARROW 0x4380 -> 0x3B80, 0x3BA0.
         * The value comes from what the profile just wrote, not from the read — the digital fork's pattern: the read is
         * stock's bus shape, and a failed read (0xFFFF) must never be folded into a PA-bias register. Stock's own reads
         * return what was written (digital capture: RD 4381, WR 3b81). */
        {   uint16_t a0a = rf_0a_padrv(rf_rx_0a());
            (void)at1846_read(0x0A); at1846_write(0x0A, a0a);
            (void)at1846_read(0x0A); at1846_write(0x0A, rf_0a_pabias(a0a)); }
        at1846_write(0x44, rf_ana_tx_gain44());        /* the analog TX gain (AnaMic table) */
        at1846_write(0x41, 0x070F);                    /* repeats the profile's value — stock's own repeat */
        at1846_write(0x59, 0x0C50);                    /* stock's last pabias-setter write: 0x59 = 0x0C50
                                                        * BEFORE the deviation; stock loads it on every key, the
                                                        * real value follows */
        /* reg 0x64 — stock's analog TX writes it (after the pabias setter). See rf_reg64() for how both indices are
         * sourced. */
        { uint16_t r64 = rf_reg64(0); if(r64 != 0xFFFFu) at1846_write(0x64, r64); }
        rf_ana_subaudio_tx();                          /* the channel's CTCSS / DCS encoder, or the STE tone parked
                                                        * with the encoder off */
        at1846_write(0x59, rf_tx_dev59_khz(khz, rf_sa_tx_dcs()));   /* c_dev = cal 0x08 when the channel's TX tone is
                                                        * DCS, else cal 0x07 (by tone type, not bandwidth). After
                                                        * 0x64 and the sub-audio: stock's order. (Digital ignores
                                                        * this — uses g_dmr_txdev=0.) */
    }
}

/* Stock's DAC0 ramp at the key: apc/3, 10 us, 2*apc/3, 10 us, apc — stock's delay is a SysTick MICROSECOND delay, so
 * the whole ramp is ~20 us. Called after tx_on and PE6, as stock does. dac0_apc keeps its interlock/trip checks per
 * step. */
static void rf_apc_ramp(uint32_t apc){
    dac0_apc(apc / 3u);              dwt_delay_us(10u);
    dac0_apc((apc * 2u) / 3u);       dwt_delay_us(10u);
    dac0_apc(apc);
}
/* THE ONE TX-REFUSAL PREDICATE — rf_tx_carrier (every key-up) and radio_over (the user's press, refused up front as
 * stock does) both ask here, so the two can never disagree. Returns 0 = may key, else the fault code. new_key: the
 * battery test applies to a NEW key only (stock tests at the press, not on a mid-over re-key where the PA's own load
 * sags the voltage). */
static uint32_t g_tx_pwroff_refused = 0;   /* new keys refused while the power knob reads OFF */
static uint16_t rf_tx_refusal(uint32_t khz, int new_key){
    if(!bp_band_of(khz)) return E_TX_BAND;
    if(new_key && g_batt_cv != 0u && g_batt_cv < BATT_LOW_CV) return E_TX_BATT;
    /* Power-off: stage 1 latches g_pa_tripped, but a NEW key clears that latch (rf_tx_carrier), so a background over or
     * ACK starting inside the 3 s before stage 2 cuts the rail would key anyway. Refuse it here. On the KNOB, not on
     * the sticky g_pwr_abort: a knob that bounced back to ON must not refuse every key for the rest of the session.
     * check_pa_interlock rule 7. */
    if(new_key && g_pwr_off_ms >= PWR_OFF_DEBOUNCE_MS) return E_TX_PWROFF;
    return 0;
}
static void rf_tx_refusal_note(uint16_t why, uint32_t khz){
    if(why == E_TX_BAND){ g_tx_band_refused++; fault_note(E_TX_BAND, (uint8_t)(khz >> 16), (uint8_t)(khz >> 8), (uint8_t)cal_tx_ok(khz)); }
    else if(why == E_TX_BATT){ g_tx_batt_refused++; fault_note(E_TX_BATT, (uint8_t)(g_batt_cv >> 8), (uint8_t)g_batt_cv, 0); }
    else               { g_tx_pwroff_refused++; fault_note(E_TX_PWROFF, (uint8_t)(g_pwr_off_ms >> 8), (uint8_t)g_pwr_off_ms, 0); }
}
/* Returns 1 = keyed, 0 = REFUSED (band / battery / power-off). A refusal must be visible to the caller: hw_apply's
 * key-outcome check would otherwise find tx_on clear and file it as E-0304 "an AT1846S write did not read back", and a
 * refused re-key mid-over must end the key rather than leave PE5 / tx_on / the old channel up. */
static int rf_tx_carrier(uint32_t khz, uint32_t apc, int narrow){
    /* A NEW key (not keyed now) starts with a clean interlock latch. g_pa_tripped is cleared by rf_tx_off(), but a trip
     * with no key in progress (`paproof`, a stray PE5) never reaches rf_tx_off — and dac0_apc refuses drive while it is
     * set, so the next real key would air NOTHING. A trip DURING a key still ends that key. Cleared AFTER the refusal
     * below: a refused new key keys nothing, so it must not wipe the latch. */
    /* THE TX-FREQUENCY GATE (as stock's): a key outside the region-0 window, or where THIS unit's calibration is erased
     * (bp_band_of -> var_tx_ok + cal_tx_ok), is REFUSED, never keyed. This is the ONE key-up every path reaches (engine
     * hw_apply, `rf tx`, analog PTT, the re-key repair), so it covers them all; the plan validator (bp_band_of) already
     * keeps plans inside it, so this only fires on a channel that slipped past.
     * Stock, right after its band gate, refuses a PTT press while the averaged battery reading is < 0x259 = 6.01 V — at
     * the PRESS only (see rf_tx_refusal). 0 = no reading yet (the first ~0.8 s after boot): not refused, as stock's
     * reading is primed before its PTT is serviced. */
    /* A NEW key's PA-hot baseline is stamped HERE, ahead of the refusal: every key (voice, the data / control over's
     * dmr_data_key, `rf tx`, analog) reaches this one function, and a refused data key must not leave the previous
     * over's stamp (its shared un-key would publish that over's PA-hot window as this one's). */
#ifndef PAHOT_FAULT_NO_CHOKEPOINT_STAMP     /* fault injection (R-C3): no PA-hot stamp at the chokepoint */
    if(!g_tx_active) g_pahot_seq_key = g_pahot_seq;
#endif
    { uint16_t why = rf_tx_refusal(khz, !g_tx_active);
      if(why){
          rf_tx_refusal_note(why, khz);
          if(g_tx_active) rf_tx_off();   /* a refused RE-key ends the key: nothing stale stays up */
          else            dac0_apc(0);
          return 0;
      } }
    /* A KEYED re-key after the interlock / power-off trip fired (latch set, keydown_check not yet run) is refused and
     * ends the key: re-raising PE6/PE5/tx_on would restart g_pa_hot_ms from 0 — a fresh 300 s window — breaking the
     * rule that nothing re-drives a tripped key. */
    if(g_tx_active && g_pa_tripped){ rf_tx_off(); g_keydown_tripped = 1u; return 0; }   /* the loops see it */
    if(!g_tx_active) g_pa_tripped = 0u;                /* a NEW key starts with a clean latch (see above) */
    /* A trip inside the body ends the key. The check above runs once, at entry; the body then waits
     * (rf_tune's settle, the relock loop, the key timing) and every rf_msdelay runs keydown_check — so the interlock,
     * the power-off stage or the `rf keydown` cap can fire HERE and un-key (rf_tx_off). Carrying on would raise tx_on,
     * PE6, the DAC0 drive (whose first non-zero write re-arms the cap and CLEARS g_keydown_tripped), PE5 and
     * g_tx_active = 1: a fresh 300 s window on a key that had just been stopped. rf_tx_off bumps g_tx_off_gen; the body
     * re-checks it before every step that drives the transmitter. */
    const uint32_t offgen0 = g_tx_off_gen;
#define RFK_TRIPPED() (g_tx_off_gen != offgen0 || g_pa_tripped)
#define RFK_ABORT()   do { rf_tx_off(); g_keydown_tripped = 1u; g_key_aborted++; return 0; } while(0)
    if(apc > g_apc_cap) apc = g_apc_cap;               /* the bench EMI ceiling: EVERY keyed-TX path is capped HERE
                                                        * (rf tx / voice / hop / any future caller). `rf apccap` raises
                                                        * it; `rf pwr`/rf_apc_cal choose the cal value below it. */
    rf_tx_gpio_init();
    g_slotgate_apc = 0u;                               /* no slot-gate re-drive at a mid-retune PD0 rise (a keyed re-key) */
    dac0_apc(0);                                       /* PA drive OFF until fully keyed */
    g_tune_from_tx = 1; rf_tune(khz); g_tune_from_tx = 0;                                      /* freq + per-unit trim + PLL lock (also sets reg0x1F band + T/R=RX) */
    g_pll_trace[0] = at1846_read(0x0D);                 /* [0] after rf_tune */
    rf_bandpath(khz, 1);                               /* full VHF/UHF band + T/R=TX in one deterministic write */
    /* Chip idle before the modulator, as stock: stock's TX-on state machine writes 0x30=0x4006 (xtal_mode + cal_en +
     * rx_off + tx_off = IDLE) BEFORE the modulator block, so the modulator registers are written while the chip is IDLE
     * (rf_tune may leave it in RX). Writing the modulator with rx_on set diverges from stock and keys no carrier even
     * with every register value matching. (0x4006's 0x40 hi-nibble is transient; the tx_key below writes the correct
     * 0x70xx/0x40xx bandwidth.) No settle after it: stock's capture at the key shows the entire RF switch — band, freq,
     * the whole modulator block, and 0x30 0x4006 -> 0x4046 — inside ONE millisecond:
     *     +0ms  reg 0x30 <- 0x4006
     *     +0ms  reg 0x30 <- 0x4046      <- TX on, same millisecond */
    at1846_write(0x30, 0x4006u);
    g_pll_trace[1] = at1846_read(0x0D);                 /* [1] after band-path + 0x30=0x4006 (chip idle) */
    rf_tx_map(khz, narrow);                            /* the per-mode TX map (also the re-key's) */
    /* A keyed RE-KEY in this radio's off-slot leaves the T/R state to the slot gate (slotgate_tick switched PC4/PE6 to
     * RX on the falling edge and switches them back on the next rise, in stock's order). A new key: the gate is not
     * armed, so this is the plain key-up. Under PRIMASK, so the EXTI0 edge cannot land between the test and the
     * write. */
    { uint32_t pm; __asm__ volatile("mrs %0, primask\n\tcpsid i" : "=r"(pm) :: "memory");
      if(!g_slotgate_armed || g_slotgate_last) pin_pc4_rx_frontend(0);   /* PC4 HIGH = RX-off (TX), as stock */
      __asm__ volatile("msr primask, %0" :: "r"(pm) : "memory"); }
    pin_pa7_audio(0);         /* PA7 = the audio/speaker gate, NOT the RF enable: stock DMR TX holds PA7 LOW and keys a
                               * carrier. Driving PA7 here does not affect the carrier. */
    pin_pe0_led(0);                                    /* PE0 LOW = green RX LED off for TX (stock) */
    /* DAC0 is NOT driven here. The D878 key keys tx_on, sets gpio5, and ONLY THEN raises PE6 and ramps DAC0. Driving
     * the PA before the synthesiser has relocked also breaks "never radiate unlocked". The drive is applied after the
     * relock wait and PE6 — see rf_apc_ramp() below. */
    /* reg 0x30 hi-nibble = CHANNEL BANDWIDTH, NOT band (AT1846S PG 30H[13] filter_band_sel + 30H[12] band_mode_sel:
     * 1=25 kHz, 0=12.5 kHz). 0x70xx=25 kHz (ANALOG FM wide) / 0x40xx=12.5 kHz (DIGITAL DMR/dPMR, narrow FM). A 12.5 kHz
     * DMR channel keyed in 25 kHz band mode is wrong. (VHF TX strength is the reg 0x1F band path, not this.) */
    uint16_t txbw = rf_bw_base();
    g_pll_trace[2] = at1846_read(0x0D);                 /* [2] after the modulator block, before tx_on */
    if(RFK_TRIPPED()) RFK_ABORT();                     /* tripped during the tune: never raise tx_on */
    at1846_write(0x30, (uint16_t)(txbw | 0x0006u));    /* band-mode, tx/rx off (setup) */
    at1846_write(0x30, (uint16_t)(txbw | 0x0046u));    /* tx_key (bit6 tx_on) BEFORE the external PA is biased (stock
                                                       * order: tx_key -> PE6 up -> PE5 up), so the PA amplifies an
                                                       * actual signal, not key-up noise/transients. */
    /* No 0x27 write after tx_on: the D878 key writes only 0x30 and 0x1F here, and the only 0x27 writers are the init
     * and the AT1846N-only watchdog triple. A VCO-calibration-register poke on every key has no stock basis. */
    /* reg0x1F re-written AFTER tx_on, as stock does (measured at +0.2 ms). Note: g_rf1f, NOT stock's literal 0x9EA2:
     * that value is the UHF band-path word and matched stock's capture only because the capture was on the same band.
     * The ACTION is stock's, the VALUE must stay this radio's. */
    at1846_write(0x1F, g_rf1f);
    /* PE3/PE4 go down for TX, as stock does (audio amp off while transmitting). Note: paired with the restore in
     * rf_tx_off, and not optional: PE3/PE4 are otherwise driven only by usb_audio_route/`ampcfg`, so clearing them here
     * without restoring would leave RX AUDIO DEAD after every transmission until a USB plug event. Use the named
     * helpers, not raw gpio_set/gpio_clr: the raw ones bypass iocap_gpio, so the capture could not see the change. */
    g_pll_trace[3] = at1846_read(0x0D);                 /* [3] after tx_on (0x4046) — the moment we key */
    if(g_pll_probe){                                    /* [4..8] the relock curve: +1/+2/+5/+10/+20 ms */
        static const uint8_t dly[5] = {1,1,3,5,10};     /* cumulative: 1,2,5,10,20 */
        for(int i=0;i<5;i++){ rf_msdelay(dly[i]); g_pll_trace[4+i] = at1846_read(0x0D); }
    }
    /* Key-up relock wait (no per-key VCO cal): wait for the tx_on (0x4046) edge to relock the PLL before switching the
     * antenna, as stock relies on. The relock is BIMODAL: 0x0D[15] is either set by tx_on +1 ms or never (measured over
     * ~70 keys: 0x0189 at +0/+1/+2/+5/+10/+20 ms and on to a 600 ms wait, with no late lock). A long wait buys nothing
     * but lost over (~10 frames), so the good relock gets ~20 ms of margin, then a repair at once (g_pllwd_txcal:
     * stock's AT1846S re-key, a fresh freq write + tx_on edge, i.e. a second lock attempt), up to KEYUP_REKEY_MAX tries
     * before the PA is enabled; a further miss is re-keyed by the TX-loop watchdog at stock's 100 ms cadence. */
    if(!g_rf_force_vcocal){
        uint32_t _rl = DWT_CYCCNT;                     /* how long the key-up relock wait took */
        for(int i=0;i<10;i++){ if(rf_pll_locked()) break; rf_msdelay(1); }
        if(!rf_pll_locked()){
            g_key_relock_rep++;
            for(int r=0; r<KEYUP_REKEY_MAX && !rf_pll_locked(); r++){          /* pre-PA: radiates nothing */
                pll_repair_keyed(at1846_read(0x30)); g_key_rekeys++;
                for(int i=0;i<10;i++){ if(rf_pll_locked()) break; rf_msdelay(1); }   /* the repair's own relock */
            }
            if(!rf_pll_locked()) g_key_relock_fail++;
        }
        g_key_relock_ms = (uint32_t)(DWT_CYCCNT - _rl) / CYCLES_PER_MS;
        if(g_key_relock_ms > g_key_relock_max) g_key_relock_max = g_key_relock_ms;
    }
    if(RFK_TRIPPED()) RFK_ABORT();                     /* tripped in the relock wait: tx_on comes back down, no PE6 */
    { uint32_t pm; __asm__ volatile("mrs %0, primask\n\tcpsid i" : "=r"(pm) :: "memory");
      if(!g_slotgate_armed || g_slotgate_last) pin_pe6_antenna(1);       /* PE6 HIGH = antenna -> TX (on-slot only) */
      __asm__ volatile("msr primask, %0" :: "r"(pm) : "memory"); }
    /* Never radiate unlocked, at the key-up too. The relock wait above can end unlocked (g_key_relock_fail++, and the
     * force-vcocal path does not wait), and the ramp below would then drive the PA on an unlocked / off-frequency
     * synthesiser. As the fast hop and the cross-band re-key do: hold DAC0 at 0, owe the drive, and pll_watchdog_poll
     * repays it the first time the PLL is locked while keyed (slotgate_arm arms 0 while a drive is owed).
     * check_fh_timing rule 8. */
    if(!rf_pll_locked()){
        g_hop_drive_owed = (uint8_t)(apc > 0xFFu ? 0xFFu : apc); g_hop_keyed_held++; g_key_unlocked_held++;
        fault_note(E_RF_TUNE, (uint8_t)((khz/1000u) >> 8), (uint8_t)(khz/1000u), 4);
    } else if(g_slotgate_armed){
        /* a KEYED RE-KEY under the armed slot gate: the cached APC was parked at 0 for the retune (above), so
         * hand it back and drive only in this radio's on-slot — rf_hop_fast's and rf_xband_keyed's rule (an off-slot
         * drive puts full APC on a PA whose antenna slotgate_tick has switched to RX). Under PRIMASK: no EXTI0 between. */
        g_hop_drive_owed = 0u;
        uint32_t pm; __asm__ volatile("mrs %0, primask\n\tcpsid i" : "=r"(pm) :: "memory");
        g_slotgate_apc = (uint8_t)(apc > 0xFFu ? 0xFFu : apc);
        if(g_slotgate_last) dac0_apc(apc);
        __asm__ volatile("msr primask, %0" :: "r"(pm) : "memory");
    } else {
        g_hop_drive_owed = 0u;
        rf_apc_ramp(apc);                              /* stock's ramp: AFTER tx_on + PE6, in 3 steps */
    }
    /* The named helpers, not a raw GPIOE_BRR: a raw write is invisible to the capture tape. */
    pin_pe3_amp(0); pin_pe4_amp2(0);
    if(RFK_TRIPPED()) RFK_ABORT();                     /* the ramp waits too (rf_apc_ramp): last chance before PE5 */
    pin_pe5_ext_pa(1);                                 /* PE5 HIGH = external PA on (AFTER tx_on) */
    gpio_cfg(1, 9, 0x0u);                                /* PB9 = analog INPUT, as stock (no PWM bias) */
    /* PA-hot stopwatch: start ONLY on a genuine 0->1 edge; see the g_pahot_ms header. */
    if(!g_tx_active){ g_pahot_t0 = g_boot_ms; g_pahot_onhits = 0; g_pahot_offhits = 0; g_pahot_seq_key = g_pahot_seq; }
    if(g_pahot_onhits < 0xFFFFu) g_pahot_onhits++;
    g_tx_active = 1;                                   /* keyed — reflected in the status display + interlocks */
    g_rf_dir = RFDIR_TX; g_rf_dir_khz = khz;           /* keep the single-owner RF-direction shadow current */
    return 1;
}
#undef RFK_TRIPPED
#undef RFK_ABORT
/* A KEYED CROSS-BAND HOP — the transmit half of cross-band FH. rf_hop_fast() refuses a VHF<->UHF hop because its
 * cal-free path touches only 0x29/0x2A and would leave the band switch, sub-band filter, modulator map and PA drive on
 * the OLD band. This is the full version, built from stock's own keyed re-key (pll_repair_keyed mode 3: 0x05,
 * 0x29/0x2A, the per-mode map, 0x30 x006 -> x046) plus the three things a band change adds: the 0x1F band/PA-branch/T-R
 * word (rf_bandpath TX), the per-unit trim, and the APC from the NEW band's calibration.
 * Where it may run (the caller's job, checked here too): ONLY in this radio's off-slot, early (rf_xband_slot_ok). The
 * slot gate drives DAC0 to 0 on PD0's fall and back to g_slotgate_apc on its rise; parking g_slotgate_apc at 0 FIRST
 * means a rise landing mid-retune drives nothing, and the new band's level is armed only after the synthesiser has
 * LOCKED on it. So the PA is never driven on a band its filter, branch and calibration do not match.
 * Stock has no FH, so there is no stock cross-band sequence to copy; every write here is one stock makes on its own
 * key-down or re-key (R-R2: the deviation is WHEN, not WHAT). Returns 1 locked on khz, 0 if refused/unlocked (an
 * unlocked landing leaves the drive at 0 for the rest of the dwell — silence, never a wrong-band carrier). */
static uint32_t g_fh_xband = 0, g_fh_xband_fail = 0, g_fh_xband_us = 0, g_fh_xband_us_max = 0;
static int rf_xband_slot_ok(void){
    /* our slot is OFF (PD0 low, the gate has driven 0) and it fell < 20 ms ago, leaving >= 10 ms before the rise */
    return g_slotgate_armed && g_tx_active && g_slotgate_pd0 == 0   /* the level SEEN: under hold the DRIVEN one stays 1 */
        && (uint32_t)(DWT_CYCCNT - g_sgi_prev) < 20u * CYCLES_PER_MS;
}
static int rf_xband_keyed(uint32_t khz){
    if(!rf_xband_slot_ok()) return 0;
    uint32_t t0 = DWT_CYCCNT;
    g_slotgate_apc = 0u; dac0_apc(0);                  /* no drive through the band change, and none at a mid-retune rise */
    g_pllwd_tuning = 1u;                               /* stock's channel-entry flag: no judging a retune */
    uint16_t r30  = at1846_read(0x30);
    uint16_t base = (uint16_t)(r30 & 0xF000u);
    at1846_write(0x30, (uint16_t)(base | 0x0006u));    /* idle: tx_on off (stock's re-key, first half) */
    rf_trim(khz);                                      /* per-unit reference trim for the new frequency */
    rf_bandpath(khz, 1);                               /* 0x1F: band switch + PA branch, T/R = TX */
    (void)at1846_write_v(0x05, rf_band05(khz), 0);     /* sub-band filter */
    { uint32_t word = khz * 16u + TX_CARRIER_BIAS_LSB;
      at1846_write(0x29, (uint16_t)((word >> 16) & 0x3FFFu));
      at1846_write(0x2A, (uint16_t)(word & 0xFFFFu)); }
    rf_tx_map(khz, g_tx_map_narrow);                   /* the per-band modulator map (VHF/UHF 0x33/0x34...) */
    if(khz != g_cur_khz) g_dmr_primed = 0u;            /* as rf_hop_fast / rf_tune_run: a prime names one frequency */
    g_cur_khz = khz;
    int locked = 0;
    for(int edge = 0; edge < 3 && !locked; edge++){    /* rf_tune's own re-edge rule: a further latch edge = a fresh try */
        if(edge) at1846_write(0x30, (uint16_t)(base | 0x0006u));
        at1846_write(0x30, (uint16_t)(base | 0x0046u));  /* tx_on -> latches 0x29/0x2A + VCO cal */
        uint32_t l0 = DWT_CYCCNT;
        while((uint32_t)(DWT_CYCCNT - l0) < 2u * CYCLES_PER_MS){ if(rf_pll_locked()){ locked = 1; break; } }
    }
    g_pllwd_tuning = 0u; pllwd_retune_hold();
    g_fh_xband_us = (uint32_t)((DWT_CYCCNT - t0) / CYC_PER_US);
    if(g_fh_xband_us > g_fh_xband_us_max) g_fh_xband_us_max = g_fh_xband_us;
    { uint32_t a = rf_apc_eff(khz); uint8_t cap = rf_apc_turbo_cap(khz);
      if(a > cap) a = cap;
      if(a > g_apc_cap) a = g_apc_cap;
      if(!locked){ g_fh_xband_fail++; g_hop_drive_owed = (uint8_t)a; g_hop_keyed_held++;   /* owed, as a fast hop */
                   fault_note(E_RF_TUNE, (uint8_t)((khz/1000u) >> 8), (uint8_t)(khz/1000u), 2); return 0; }
      g_slotgate_apc = (uint8_t)a; g_hop_drive_owed = 0u; }   /* the gate drives it at the next rise */
    g_fh_xband++;
    return 1;
}
/* THE ONE receive value of reg 0x0A — the mode's, as stock's channel setup leaves it (re-run after every over): the
 * digital map 0x4381, the wide analog profile 0x43A0, the narrow analog profile 0x4380. Used by rf_tx_off (the unkey)
 * and `pa safe` (the bench teardown); a flat 0x4380 (stock's NARROW-analog value) would leave the DMR receiver one bit
 * off stock after every over. */
static uint16_t rf_rx_0a(void){ return (g_mode==MODE_DMR||g_mode==MODE_DPMR) ? 0x4381u : (g_ana_wide ? 0x43A0u : 0x4380u); }
static void rf_tx_off(void){
    /* Close the PA-hot stopwatch BEFORE clearing g_tx_active — guarded, because rf_tx_off is called idempotently on
     * paths that were never keyed, and an unguarded close would overwrite a real measurement with a garbage window
     * measured from a stale g_pahot_t0. */
    if(g_tx_active){ g_pahot_ms = (uint32_t)(g_boot_ms - g_pahot_t0); g_pahot_seq++;
                     if(g_pahot_offhits < 0xFFFFu) g_pahot_offhits++;
#ifndef PA_FAULT_HOLD_FLAG_KEPT     /* fault injection (R-C3): keep the at-limit flag across keys */
                     g_hold_at_limit = 0u;   /* a key ENDED: the next is not at the limit unless clamped */
#endif
                   }
    g_tx_off_gen++;                                    /* a key in progress (rf_tx_carrier) sees it was ended */
    g_tx_active = 0;                                   /* un-keyed */
    g_keydown_armed = 0u;                              /* disarm the hard PA-on cap */
    g_hop_drive_owed = 0u;                             /* nothing is owed to an over that has ended */
    dac0_apc(0);                                       /* DAC0 = 0 -> PA drive OFF (FIRST, like stock) */
    /* return to RX: reg 0x30 hi-nibble = bandwidth (PG 30H[13:12]) — 12.5 kHz digital / 25 kHz analog */
    at1846_write(0x30, (uint16_t)(rf_bw_base() | 0x0026u));   /* tx_on=0, rx_on=1; narrow analog = 0x4026 */
    /* The RECEIVE band word comes back with the unkey. The key wrote the TRANSMIT word (rf_bandpath(khz,1): T/R gpio3 +
     * PA branch gpio5 in their TX positions); stock's post-TX channel setup rebuilds 0x1F straight back to the receive
     * word. Without this the radio receives with the TX word — 0x1F is the external-LNA select + T/R switch — until its
     * next hop or retune (measured: idle 0x1F = 0x9EB2 with 0x30 = 0x4026, receiving, on a radio that keys background
     * control overs). rf_tx_off is the ONE unkey (the only PE5-off site), never per-slot, so this is one write per
     * over. */
    rf_rx_bandpath(g_cur_khz);
    pin_pe5_ext_pa(0);                                 /* PE5 LOW = PA enable off */
    pin_pe6_antenna(0);                                /* PE6 LOW = antenna -> RX */
    pin_pc4_rx_frontend(1);                            /* PC4 LOW = RX front-end ON: stock's RX clears PC4 */
    /* No PE3/PE4 restore here: stock leaves both LOW at TX end. PE3 is owned by the receive gate
     * (stock_indicator_update: PE3 = audio open, as stock's one writer), and PE4 stays low; restoring them from
     * g_amp_on_pins here would light the top LED (PE3 = green, PE4 = blue) after every over. */
    /* PA7 is not forced high on return to RX: PA7 is the audio-ACTIVE gate, and stock drives it from the carrier, not
     * from the TX state. Forcing it here would leave the audio path open at idle after every over, overriding
     * stock_indicator_update()'s gate. The squelch poll re-opens PA7 within ~100 ms of a real carrier. */
    pin_pe0_led(1);                                    /* PE0 HIGH = green RX LED back on (RX) */
    at1846_write(0x0A, rf_rx_0a());                    /* the mode's receive value (not a flat 0x4380) */
    g_rf_dir = RFDIR_RX;                                /* keep the single-owner RF-direction shadow current */
    g_pa_tripped = 0u;                                  /* the key is fully over: the next one starts clean */
}
/* THE ANALOG RECEIVE ENTRY — the AT1846S part of stock's channel RX entry, in stock's order, for an analog channel.
 * Stock runs it after EVERY analog over (when the tail ends), at a channel change and at mode entry:
 *   chip idle         0x30 = 0x4006                                    (0x4016 with a factory flag set; factory 0)
 *   tone engine off   0x3a = (0x3a & 0x8fff)|0x4000 · 0x7a &= 0x7fff · 0x79 &= 0x3fff     (mic source)
 *   T/R               0x1F gpio3[7:6] = 11
 *   0x64              the analog arm
 *                     0x3a = (0x3a & 0x8fff)|0x4000
 *   route             0x58 = 0x8085 · 0x40 = 0x0030                    analog (digital: 0x80e5 / 0x0031)
 *   RX gain           0x44 = rf_ana_rx_gain44() (0x09F9 at the factory mic level)
 *   gpio7             0x1F gpio7[15:14] = 10
 *   frequency         reference trim (MCU PWM) · 0x05, 0x29, 0x2a
 *   sub-audio         no tone + STE -> rf_ana_subaudio_rx (the STE tone detector)
 *   profile           the analog map for the Band width (rf_ana_profile — the key's tables)
 *   squelch           0x49 then 0x48 (rf_apply_squelch, calhost-proven)
 *   latch             0x30 = 0x7006, 0x7026                            rx_on: latches the freq, demod unmuted (bit7 0)
 *   band              0x1F gpio0/gpio4 by band                         (rf_bandpath's RX word, stock-captured)
 * Why: without it, after an FM over the receive state IS the transmit state — 0x58 0x8405 (pre-emphasis), 0x44 0x09FF,
 * 0x48 the map's 0x1E3B instead of the squelch — because the un-key (rf_tx_off) writes only 0x30/0x1F/0x0A. And the map
 * writes 203E/2346/248A/FF2E to 0x60/0x62/0x65/0x66; stock never zeroes them on analog entry.
 * Differences from stock, stated: (1) the frequency goes through rf_tune — the lock-checked primitive (trim, 0x05, the
 * RX band word, 0x29/0x2a, a latch edge, squelch) — at stock's frequency-set point, so there is one latch edge before
 * the map that stock does not make; stock's own latch follows the map as here, and the lock is checked after it with
 * rf_tune's re-edge rule. (2) 0x1F is the whole stock-captured RX word (rf_bandpath) where stock RMWs two fields.
 * Caller holds g_bus. Analog only (callers check the mode). Counted: `rf ana`. */
static void rf_ana_rx_entry(uint32_t khz){
    uint16_t v;
    if(!khz) khz = g_cur_khz;
    at1846_write(0x30, 0x4006u);                                                          /* chip idle */
    v = at1846_read(0x3A); at1846_write(0x3A, (uint16_t)((v & 0x8FFFu) | 0x4000u));       /* tone engine off */
    v = at1846_read(0x7A); at1846_write(0x7A, (uint16_t)(v & 0x7FFFu));
    v = at1846_read(0x79); at1846_write(0x79, (uint16_t)(v & 0x3FFFu));
    g_rf1f = (uint16_t)((g_rf1f & ~0x00C0u) | 0x00C0u); at1846_write(0x1F, g_rf1f);       /* gpio3 = 11 */
    { uint16_t r64 = rf_reg64(0); if(r64 != 0xFFFFu) at1846_write(0x64, r64); }            /* 0x64, analog arm */
    v = at1846_read(0x3A); at1846_write(0x3A, (uint16_t)((v & 0x8FFFu) | 0x4000u));       /* 0x3a again, as stock */
    at1846_write(0x58, 0x8085u);                                                          /* analog RX: pre-emphasis bypassed */
    at1846_write(0x40, 0x0030u);
    at1846_write(0x44, rf_ana_rx_gain44());                                               /* the analog RX gain */
    g_rf1f = (uint16_t)((g_rf1f & ~0xC000u) | 0x8000u); at1846_write(0x1F, g_rf1f);       /* gpio7 = 10 */
    (void)rf_tune(khz);                                                                   /* trim + frequency */
    rf_ana_subaudio_rx();                                                                 /* the RX sub-audio */
    rf_ana_profile(khz);                                                                  /* by Band width */
    rf_apply_squelch(khz);                                                                /* the squelch (0x48/0x49), as stock's entry */
    for(int edge = 0; edge < 3; edge++){                                                  /* latch + re-edges */
        at1846_write(0x30, (uint16_t)(rf_bw_base() | 0x0006u)); at1846_write(0x30, (uint16_t)(rf_bw_base() | 0x0026u));
        int locked = 0;
        for(int i = 0; i < 2 && !locked; i++){ if(rf_pll_locked()) locked = 1; else rf_msdelay(1); }
        if(locked || rf_pll_locked()) break;
        if(edge == 2) g_ana_rx_nolock++;
    }
    rf_bandpath(khz, 0);                                                                  /* the RX band word */
    g_ana_rx_entries++;
}
/* THE ONE LIVE BAND WIDTH APPLY (menu Channel > Band width, via settings_service with the bus held): an FM radio
 * re-runs stock's receive entry so the profile, the 0x30 nibble and the squelch base change NOW; DMR has no analog
 * state to change (the next FM entry and every key read g_ana_wide). Never under a key — the over keeps its map. */
static void analog_cfg3c_resend(void);   /* audio.inc.c (later in the amalgamation): the ONE 0x3c record, re-sent */
/* A Band width change in FM also re-sends the SCT's ANALOG_CFG (0x3c), whose flag byte follows the width
 * (analog_cfg3c_fill). Stock rewrites the 0x3c flag's source and marks it dirty, so its converge pushes the new flag to
 * the running SCT; this re-sends the one record through the same per-record path the analog init uses. */
static void rf_bandwidth_live(void){ if(g_mode == MODE_ANALOG && !g_tx_active){ analog_cfg3c_resend(); rf_ana_rx_entry(g_cur_khz); } }
/* THE ONE LIVE RX-TONE APPLY (settings_service, bus held): an FM radio re-runs stock's receive entry, so the new
 * detector is set up in stock's order (the detector before the map). DMR has no analog detector to change — the next FM
 * entry reads g_sa_rx (and the digital fork's own call to rf_ana_subaudio_rx follows the channel's RX type, as stock's). */
static void rf_subaudio_live(void){ if(g_mode == MODE_ANALOG && !g_tx_active) rf_ana_rx_entry(g_cur_khz); }
/* THE ANALOG PTT RELEASE — the part of stock's release that runs while the PA is STILL KEYED, by the channel's TX tone
 * (stock's three arms):
 *   CTCSS  CTC Ste 0 (factory; SA_CTC_STE) -> straight to the receive entry: NO tail. (CTC Ste 1 = a tail with
 *          0x4e = 0x2002, >= 2 = a tail with a 0x30 |= 0x800 phase reversal — not built: CTC Ste is not a setting yet.)
 *   DCS    ALWAYS a tail, whatever No-Signal Ste says: 0x59 again + 0x4e = 0x2602 (the encoder in CTCSS mode on the
 *          134.4 Hz the key left in 0x4a): the standard DCS turn-off tone, which the far detector reads as its tail.
 *   none   the STE tail below (No-Signal Ste off -> straight to the receive entry).
 * The no-tone arm:
 *   first             0x1F gpio3 = 11 · PA7 low
 *   STE off           -> the receive entry at once (the caller's un-key + rf_ana_rx_entry)
 *   STE on            -> the tail timer, 0x59 = the keyed deviation again, 0x4e = 0x2602 (the CTCSS encoder ON with the
 *                        tone parked at the key, 259.2 Hz at the factory setting); the receive entry when it expires.
 * The tail is the STE tone ON THE AIR for 250 ms, so the far receiver can mute before the carrier goes (rf_ana_subaudio_rx +
 * squelch_poll's detector). The PA interlock still owns the key throughout: the wait ends early on a trip. Caller holds g_bus. */
static void rf_ana_release(uint32_t khz){
    g_rf1f = (uint16_t)((g_rf1f & ~0x00C0u) | 0x00C0u); at1846_write(0x1F, g_rf1f);       /* gpio3 = 11 */
    pin_pa7_audio(0);
    if(!g_tx_active) return;
    { const uint8_t t = sa_type(g_sa_tx);                                                 /* the TX tone type */
      if(t == SA_T_CTC) return;                                                           /* CTC Ste 0: reason 5, no tail */
      if(t != SA_T_DCS && !g_ste) return; }                                               /* no tone + STE off: no tail */
    at1846_write(0x59, rf_tx_dev59_khz(khz, rf_sa_tx_dcs()));                             /* keyed deviation */
    at1846_write(0x4E, 0x2602u);                                                          /* the tone encoder on */
    /* Timed on g_boot_ms, NOT k_ticks: k_ticks advances only once the kernel has started (the pre-kernel SysTick branch
     * returns before `k_ticks++`), so in ESC-recovery / single-threaded mode the loop would never end and the carrier +
     * STE tone would stay keyed until the 300 s PA interlock. g_boot_ms is SysTick's first statement on both branches
     * (check_uptime_clock rule 2 + 5). */
    uint32_t t0 = g_boot_ms;
    while((uint32_t)(g_boot_ms - t0) < STE_TAIL_MS){
        if(g_pa_tripped || !g_tx_active || g_keydown_tripped) break;
        wdt_kick(); rf_msdelay(5);
    }
    g_ste_tail_ms = (uint32_t)(g_boot_ms - t0); g_ste_tails++;
}
/* Mid-TX VCO re-cal: pulse chip_cal_en (reg0x30 bit1) 0->1 while KEEPING tx_on (bit6), so the AT1846S re-measures its
 * VCO band/gain without dropping the carrier. The frequency (0x29/0x2A) is already latched, so no rx_on re-latch (that
 * would drop TX). Written for a carrier loss at ~5-7 s of DMR TX. UNUSED (no caller). Keyed TX has since run ~136 s (17
 * hops x 8 s dwell), plain and encrypted, so the failure it addressed is gone. Note: a hop retunes and re-latches the
 * PLL, so FH may be doing this job every 8 s; long NON-hopping TX is measured only to ~15 s. Keep it until a long
 * non-hopping key-down answers that. */
static void __attribute__((unused)) rf_tx_vco_recal(void){
    uint16_t txv = (uint16_t)(rf_bw_base() | 0x0046u); /* live tx-key: tx_on(bit6)+cal_en(bit1) */
    at1846_write(0x30, (uint16_t)(txv & ~0x0002u)); rf_msdelay(1);   /* chip_cal_en = 0 (tx_on preserved) */
    at1846_write(0x30, txv);                        rf_msdelay(5);   /* chip_cal_en = 1 -> re-trigger the VCO cal */
}
/* Mid-TX full PLL re-latch: re-write the freq (0x29/0x2A, khz*16), then pulse the tx-key (0x30 tx_off 0x4006 ->
 * tx_on 0x4046) to re-latch the frequency and re-lock the PLL at khz. Unlike rf_tx_vco_recal (chip_cal_en only re-cals
 * VCO band/gain into the same state), the tx-key pulse is stock's frequency latch and re-locks the loop. Brief (~1 ms)
 * carrier dip during the tx_off half. Keeps digital band-mode; NO rx_on (would drop into RX).
 * UNUSED (no caller), for the same reason and with the same open question as rf_tx_vco_recal above. */
static void __attribute__((unused)) rf_tx_pll_relatch(uint32_t khz){
    uint32_t word = khz * 16u;
    at1846_write(0x29, (uint16_t)((word>>16)&0x3FFFu));   /* re-write freq high (write-only latch) */
    at1846_write(0x2A, (uint16_t)(word & 0xFFFFu));       /* re-write freq low */
    uint16_t txbw = (uint16_t)rf_bw_base();
    at1846_write(0x30, (uint16_t)(txbw | 0x0006u)); rf_msdelay(1);   /* tx_off (latch prep) */
    at1846_write(0x30, (uint16_t)(txbw | 0x0046u)); rf_msdelay(1);   /* tx_key -> LATCH the re-written freq */
    /* THEN re-cal the VCO at the fresh latch (rf_tune order: latch -> chip_cal_en). Without it the VCO sits uncal'd at
     * the new latch and the PLL drifts out ~0.7 s later. */
    at1846_write(0x30, (uint16_t)(txbw | 0x0044u)); rf_msdelay(1);   /* chip_cal_en=0 (tx_on kept) */
    at1846_write(0x30, (uint16_t)(txbw | 0x0046u)); rf_msdelay(5);   /* chip_cal_en=1 -> VCO cal -> RE-LOCK PLL */
}
/* Self-limiting keyed TX: key -> hold `secs` (accurate SysTick, IWDG-fed) -> auto un-key. Safe even if the host
 * disconnects mid-TX. secs capped at the ONE limit; APC clamped below full-scale. noinline: a declared TX path, kept
 * observable to txrx_census.py. Returns HOW the hold ended: 0 = its own timer, 1 = a user abort, 2 = a trip / refused
 * key. */
static int hw_tot_expired(void);   /* engine.inc.c (included later) */
__attribute__((noinline)) static int rf_tx_timed(uint32_t khz, uint32_t apc, uint32_t secs){
    int how = 0;
    if(hold_note_limit(secs)>MP_PA_INTERLOCK_S) secs=MP_PA_INTERLOCK_S;  /* the ONE limit (monparse.h) */
    if(apc>0xA0u) apc=0xA0u;                           /* clamp APC below DAC full-scale */
    { hw_target ht = { .khz=khz, .dir=HW_TX, .narrow=1, .apc=(uint8_t)apc }; hw_apply(&ht); }  /* key: single owner */
    /* TICKINT stays on: the uptime clock (g_boot_ms) advances in the SysTick ISR, pre-kernel too. */
    SYSTICK_LOAD=SYSTICK_1MS; SYSTICK_VAL=0u; SYSTICK_CTRL=SYSTICK_CSR_RUN;  /* SysTick 1ms, HCLK, TICKINT always */
    for(uint32_t ms=0; ms<secs*1000u; ms++){
        while(!(SYSTICK_CTRL&SYSTICK_COUNTFLAG)){}          /* exactly 1 real ms */
        /* (PB9 stays analog INPUT, as stock: no per-ms re-configuration next to the AT1846S bit-bang bus.) */
        if((ms&0xFFu)==0) wdt_kick();    /* feed IWDG */
        /* io_abort_requested() lets the user stop a key in progress and runs keydown_check() itself (the hard PA-on
         * cap); it returns 1 only on a real stop key (ESC/q/Ctrl-C/Ctrl-D) — ordinary console traffic is consumed, not
         * treated as an abort. */
        if((ms&0x0Fu)==0 && io_abort_requested()){ puts_("  (aborted)\n"); how = 1; break; }
        /* A TRIP (the PA interlock, the key-down cap, power-off stage 1) or a refused key ENDS the hold, as in the
         * FM/DMR sustains: the loop must not run on to `secs` driving a transmitter already forced off. */
        if(g_keydown_tripped || g_pa_tripped || !g_tx_active){ g_keydown_tripped = 0u; puts_("  Warning: PA INTERLOCK / refused (un-keyed)\n"); how = 2; break; }
        /* the opt-in TOT ends this key too (hw_apply armed it) */
#ifndef RFTX_FAULT_IGNORES_TOT     /* fault injection (R-C3): the hold ignores the TOT */
        if(hw_tot_expired()){ puts_("  Warning: TOT expired (un-keyed)\n"); how = 2; break; }
#endif
        /* The keyed PLL watchdog runs here too, as in the FM/DMR sustains: the console holds g_bus for the whole hold,
         * so the service's watchdog never runs — a lost lock would radiate unlocked for the whole key, and a key-up
         * that ended unlocked would owe the drive with nothing to repay it (a silent carrier reported as a timed
         * key). */
#ifndef RFTX_FAULT_NO_WATCHDOG     /* fault injection (R-C3): no PLL watchdog in the hold */
        pll_watchdog_tx_tick();
#endif
    }
    if(g_hop_drive_owed) puts_("  Warning: the drive was held (PLL unlocked) and never repaid — NO carrier for part of this key\n");
    { hw_target ht = { .dir=HW_RX }; hw_apply(&ht); }  /* un-key via the single owner */
    return how;
}
/* Full stock RF power-up: rails -> chip-ID probe -> stock init table -> tune -> report PLL lock. */
static void rf_init_full(uint32_t khz){
    rf_poweron();
    uint16_t id=0; for(int t=0;t<200;t++){ id=at1846_read(0x00); if(id==0x1846) break; rf_msdelay(5); }
    rf_init();                                                 /* full stock init table */
    int lk = rf_tune(khz);
    rf_set_bandpath(khz);                                      /* reg 0x1F band-path for RX */
    puts_("rf init-full ("); putdec(khz); puts_(" kHz): reg0="); puthex(at1846_read(0x00),4);
    puts_(" band05="); puthex(rf_band05(khz),4);
    puts_(lk?"  *** PLL LOCKED ***\n":"  PLL unlock (try other band05 via `rf w 0x05 ..`)\n");
}
/* Accurate-time RF wake test: power up, then wait ACCURATE seconds via SysTick (SYSTICK_1MS from mon.h = 1 ms @ HCLK
 * 120 MHz, COUNTFLAG-polled, no IRQs needed, so IRQs are shown irrelevant), polling reg0 read-only each second.
 * Separates "the AT1846S wake is elapsed time" from a rail / hardware fault. */
static void rf_wait_secs(uint32_t sec){
    SYSTICK_LOAD=SYSTICK_1MS; SYSTICK_VAL=0u; SYSTICK_CTRL=SYSTICK_CSR_RUN;   /* SysTick 1ms, HCLK, TICKINT always */
    rf_poweron();                                                            /* PA8/PC6 HIGH, PD6 reset pulse */
    puts_("rf wait: PA8/PC6 up, PD6 pulsed; ACCURATE SysTick wait, reg0 each second:\n");
    for(uint32_t s=0;s<sec;s++){
        bus_yield();                          /* let the service thread run each second (RTOS; no-op single-thread) */
        for(uint32_t ms=0;ms<1000;ms++){
            while(!(SYSTICK_CTRL&SYSTICK_COUNTFLAG)){}                            /* COUNTFLAG => exactly 1 real ms */
            wdt_kick();                                        /* feed IWDG each ms */
        }
        uint16_t id=at1846_read(0x00);
        puts_("  t="); putdec(s+1); puts_("s reg0="); puthex(id,4); putc_('\n');
        if(io_abort_requested()){ puts_("  aborted\n"); return; }      /* a long wait can be stopped */
        if(id==0x1846){ puts_("  *** AT1846S ALIVE at "); putdec(s+1); puts_("s -> WAKE IS ELAPSED TIME ***\n"); return; }
    }
    puts_("  still ffff after "); putdec(sec); puts_("s of REAL time -> NOT a settle/timing issue (hardware/rail)\n");
}
/* `rf rxwatch <secs>` — the combined RX instrument. "Is DMR RX broken?" needs TWO facts from the SAME key-down: (1) did
 * a carrier actually reach the AT1846S, and (2) did the SCT react to it. Split across two runs, a negative means
 * nothing (no carrier was proven present) and a positive cannot say whether the SCT responded. A host-driven poll is
 * the wrong shape too (~3 s per round-trip, output buffered to the end). This samples in firmware at ~10 ms and BUCKETS
 * THE TIMELINE, so the instrument answers "did the key land between samples?" itself.
 *
 * Reads RSSI from AT1846S reg 0x1B (high byte) and drains the SCT with the frame-bounded, stale-word-aware
 * sct_rd_frame() — never a free-running byte budget. TYPE 0x30 is the only unambiguous push: the MCU never sends it.
 * Sends NOTHING to the SCT, so there is no destructive pre-send drain. */
#define RXW_BUCKETS 30
/* Latched result: a long blocking loop prints nothing until it ends, and a client can stop listening before then, so
 * everything is latched into globals and `rf rxwatchstat` re-prints the LAST result on demand. The measurement survives
 * any console drop. */
static uint8_t  g_rxw_bmax[RXW_BUCKETS], g_rxw_bpush[RXW_BUCKETS];
/* The full NEW_EVENT code byte is kept (256 counters). Masking it to 4 bits aliases every code above 0x0f onto a low
 * one, so a success reads as a failure: 0x7f DMR_SLOT_FOUND would print as "WRONG VOCODER (15)" and 0x10 ACTIVE as
 * "no event". */
#define RXW_NEVC 256
static uint16_t g_rxw_evc[RXW_NEVC];
static uint32_t g_rxw_samples, g_rxw_frames, g_rxw_push30, g_rxw_echo, g_rxw_ev, g_rxw_secs;
static uint32_t g_rxw_hi, g_rxw_trans;   /* samples above threshold; low->high crossings (TDMA gating) */
static uint32_t g_rxw_snr_sum; static uint8_t g_rxw_snr_min=0xFFu, g_rxw_snr_max;  /* SNR = rssi_db - noise_db */
static uint8_t  g_rxw_rmin=0xFFu, g_rxw_rmax, g_rxw_valid;

static void rf_rxwatch_report(void){
    if(!g_rxw_valid){ puts_("rxwatch: no run latched yet — `rf rxwatch <secs>` first.\n"); return; }
    puts_("RXWATCH (latched, "); putdec(g_rxw_secs); puts_("s)  samples="); putdec(g_rxw_samples);
    puts_(" RSSI min=0x"); puthex(g_rxw_rmin,2); puts_(" max=0x"); puthex(g_rxw_rmax,2);
    puts_("  frames="); putdec(g_rxw_frames);
    puts_(" PUSH(type30)="); putdec(g_rxw_push30);
    puts_(" echo="); putdec(g_rxw_echo);
    puts_(" NEW_EVENT="); putdec(g_rxw_ev); putc_('\n');
    puts_("  RSSI timeline (per bucket, hex): ");
    for(int i=0;i<RXW_BUCKETS;i++){ puthex(g_rxw_bmax[i],2); putc_(' '); }
    putc_('\n');
    puts_("  push timeline (per bucket, dec): ");
    for(int i=0;i<RXW_BUCKETS;i++){ putdec(g_rxw_bpush[i]); putc_(' '); }
    putc_('\n');
    if(g_rxw_ev){
        static const char *nm[16]={0,"FEC-ERR",0,"CCH","HDR/SYNC","SUPERFRM","FS3","FS4","LOST","FS1",
                                   "FS2",0,"CARRIER","CARR-LOST","UNSUP","WRONGVOC"};
        puts_("  NEW_EVENT codes:");
        for(int k=0;k<RXW_NEVC;k++) if(g_rxw_evc[k]){ puts_(" 0x"); puthex((uint8_t)k,2);
            if(k<16 && nm[k]){ puts_("/"); puts_(nm[k]); }
            else if(k==0x10){ puts_("/ACTIVE"); }
            else if(k==0x7f){ puts_("/DMR_SLOT_FOUND"); }      /* the acquisition we are chasing */
            else puts_("/UNNAMED");
            puts_("="); putdec(g_rxw_evc[k]); }
        putc_('\n');
    }
    /* The verdict. reg 0x1B PROVES RF ENERGY AT A FREQUENCY; IT SAYS NOTHING ABOUT MODULATION. Never conclude a
     * receiver fault from it: a far radio sending an unmodulated analog carrier lifts RSSI while the SCT correctly
     * ignores a non-DMR signal. The only honest unaided verdict is "RF present, modulation unverified". What the
     * firmware CAN contribute: DMR is TDMA — a real call gates the carrier on/off every ~30 ms, so at a 10 ms sample
     * rate a gated carrier shows MANY low->high crossings while a continuous carrier (analog FM / CW) shows ~1. That is
     * evidence, not proof (the AT1846S RSSI has its own averaging), so it is reported as an indication and a fault
     * verdict still demands an independent off-air decode. */
    { int lift = (g_rxw_rmax >= (uint8_t)(g_rxw_rmin + 0x10u));
      puts_("  carrier: RF-present samples="); putdec(g_rxw_hi);
      puts_("  gating transitions="); putdec(g_rxw_trans);
      if(g_rxw_hi){
          puts_("\n  SNR (rssi_db - noise_db, over carrier-on): avg="); putdec(g_rxw_snr_sum / g_rxw_hi);
          puts_("dB  min="); putdec(g_rxw_snr_min); puts_("dB  max="); putdec(g_rxw_snr_max);
          puts_("dB   <- LOW SNR ON A STRONG CARRIER = a MODULATION/QUALITY fault, not a link-budget one");
      }
      if(lift && g_rxw_trans >= 8u)      puts_("  (GATED — consistent with TDMA/DMR)\n");
      else if(lift)                      puts_("  (CONTINUOUS — looks like an analog/CW carrier, NOT DMR)\n");
      else                               puts_("\n");

      if(!lift)
          puts_("  => NO RF SEEN (RSSI never lifted): the far end did not reach us in this window.\n"
                "     This run says NOTHING about the receiver -- re-key inside the window.\n");
      else if(g_rxw_push30)
          puts_("  => *** RF **AND** SCT PUSHES *** — the receiver is reacting to the signal.\n");
      else if(g_rxw_trans < 8u)
          puts_("  => RF PRESENT BUT CONTINUOUS (no TDMA gating) — almost certainly NOT a DMR\n"
                "     transmission, so the SCT is right to stay silent. NOT a receiver result.\n"
                "     Confirm what the far end actually emitted before drawing any conclusion.\n");
      else
          puts_("  => RF PRESENT AND GATED, BUT NO SCT PUSH — a CANDIDATE RX fault, NOT a proven one.\n"
                "     RSSI cannot tell DMR from any other modulation. To call this a fault you must\n"
                "     ALSO prove the far end emitted DMR on this frequency (off-air decode of a\n"
                "     simultaneous capture) AND that its colour code matches the armed one.\n"); }
}

static void rf_rxwatch(uint32_t secs){
    uint8_t  bmax[RXW_BUCKETS], bpush[RXW_BUCKETS];
    for(int i=0;i<RXW_BUCKETS;i++){ bmax[i]=0; bpush[i]=0; }
    /* count straight into g_rxw_evc: no second copy of the same census in .bss */
    uint16_t *evc = g_rxw_evc; for(int i=0;i<RXW_NEVC;i++) evc[i]=0;
    uint32_t samples=0, frames=0, push30=0, echo=0, ev=0;
    uint32_t hi=0, trans=0; uint8_t hi_state=0;   /* TDMA-gating detector state */
    uint32_t snr_sum=0; uint8_t snr_min=0xFFu, snr_max=0;   /* rssi_db - noise_db, over carrier-on */
    uint8_t  rmin=0xFFu, rmax=0;
    /* Wrap-safe timebase. `limit = secs*1000*CYCLES_PER_MS` overflows uint32_t (at CYCLES_PER_MS=120000 anything over
     * ~35.8 s wraps: a 45 s window became 9.2 s), and a raw DWT_CYCCNT difference wraps at the same 35.8 s. So
     * milliseconds are accumulated from SMALL deltas, carrying the remainder so it does not drift. A silently truncated
     * window lets a key-down land outside the capture and read as a receiver fault. */
    uint32_t total_ms = secs*1000u;
    uint32_t el = 0, tprev = DWT_CYCCNT;
    uint32_t hb=0;                       /* heartbeat: keeps the CDC console from idling out */

    g_rxw_valid = 0;                     /* a half-finished run must never read as a result */
    puts_("RX WATCH "); putdec(secs); puts_("s: RSSI(0x1B hi) + SCT pushes, SENDING NOTHING.\n");
    puts_("  key the far end NOW.\n");

    while(el < total_ms){
        uint32_t b  = (el * RXW_BUCKETS) / total_ms;
        if(b >= RXW_BUCKETS) b = RXW_BUCKETS-1u;

        /* Read the WHOLE word. AT1846S programming guide §16:
         *      1bH[15:8] rssi_db   — received RF signal strength, unit 1 dB
         *      1bH[7:0]  noise_db  — received NOISE strength,      unit 1 dB
         * The low byte is the more diagnostic half: RSSI alone cannot distinguish "signal too weak" from "signal
         * present but unusable", whereas RSSI-noise is a direct SNR. A strong carrier with poor SNR is a
         * modulation/quality problem, a different fault from a link-budget problem. */
        uint16_t rw = at1846_read(0x1B);
        uint8_t  r  = (uint8_t)(rw >> 8);                               /* rssi_db  */
        uint8_t  nz = (uint8_t)(rw & 0xFFu);                            /* noise_db */
        samples++;
        if(r < rmin) rmin = r;
        if(r > rmax) rmax = r;
        if(r > bmax[b]) bmax[b] = r;
        /* TDMA-gating detector. Adaptive threshold at the midpoint of the observed range with hysteresis of range/8, so
         * a steady carrier cannot chatter across it. DMR gates the carrier every ~30 ms => many crossings at a 10 ms
         * sample rate; an analog/CW carrier gives ~1. This is what keeps an unmodulated carrier from reading as an RX
         * fault. */
        if(rmax > (uint8_t)(rmin + 0x10u)){
            uint8_t range = (uint8_t)(rmax - rmin);
            uint8_t mid   = (uint8_t)(rmin + range/2u);
            uint8_t hyst  = (uint8_t)(range/8u ? range/8u : 1u);
            if(!hi_state && r > (uint8_t)(mid + hyst)){ hi_state = 1; trans++; }
            else if(hi_state && r < (uint8_t)(mid - hyst)) hi_state = 0;
            if(hi_state){
                hi++;
                uint8_t s = (r > nz) ? (uint8_t)(r - nz) : 0u;          /* SNR in dB, floored at 0 */
                snr_sum += s;
                if(s < snr_min) snr_min = s;
                if(s > snr_max) snr_max = s;
            }
        }

        if(!(GD_IDR & HPI_RDY)){                                        /* something claimed */
            GD_BRR = HPI_CS;
            { uint8_t type, f[64]; int len=0, got=0;
              while(got<16 && sct_rd_frame(&type, f, (int)sizeof(f), &len)){
                got++; frames++;
                if(type==0x30u){ push30++; if(bpush[b]<255u) bpush[b]++; }
                else             echo++;
                if(len>=1 && f[0]==0x1Bu){ ev++; if(len>=2) evc[f[1]]++; }   /* FULL byte (see g_rxw_evc) */
                sct_route_frame(type, f, len);   /* censused AND routed */
              } }
            GD_BSRR = HPI_CS; hpi_data_in();
        }
        wdt_kick();                                     /* feed IWDG */
        rf_msdelay(10);                                                 /* also services USB-CDC */
        /* heartbeat ~every 2 s: emits a byte so the host client does not treat the long silent
         * loop as "command finished" and stop reading before the summary is printed. */
        if(++hb >= 200u){ hb=0; putc_('.'); }
        /* advance the wrap-safe clock from a SMALL delta, carrying the sub-ms remainder */
        { uint32_t now = DWT_CYCCNT, d = (uint32_t)(now - tprev);
          el += d / CYCLES_PER_MS; tprev = now - (d % CYCLES_PER_MS); }
    }
    putc_('\n');

    /* latch BEFORE printing — the print is the fragile part, the result must not depend on it */
    for(int i=0;i<RXW_BUCKETS;i++){ g_rxw_bmax[i]=bmax[i]; g_rxw_bpush[i]=bpush[i]; }
    g_rxw_samples=samples; g_rxw_frames=frames; g_rxw_push30=push30; g_rxw_echo=echo;
    g_rxw_ev=ev; g_rxw_rmin=rmin; g_rxw_rmax=rmax; g_rxw_secs=secs;
    g_rxw_hi=hi; g_rxw_trans=trans;
    g_rxw_snr_sum=snr_sum; g_rxw_snr_min=snr_min; g_rxw_snr_max=snr_max; g_rxw_valid=1;

    rf_rxwatch_report();
    puts_("  (latched — `rf rxwatchstat` re-prints this if the console dropped.)\n");
}

static void dmr_rx_band_landed(uint32_t from_khz);   /* mode_dmr.inc.c (included later) */
static void cmd_rf(int argc, char *argv[])
{
    char *s = argc>1 ? argv[1] : "id";
    /* seconds are DECIMAL (a duration read by a human) and capped at 120 s; any console key aborts (rf_wait_secs). */
    if (streq(s,"wait")){ uint32_t sec = argc>2 ? parse_dec(argv[2],20u) : 20u; if(!sec) sec=20u; if(sec>120u) sec=120u; rf_wait_secs(sec); return; }
    if (streq(s,"init")){ rf_init(); puts_("AT1846S init sent; reg0="); puthex(at1846_read(0x00),4); puts_(" reg1="); puthex(at1846_read(0x01),4); putc_(0x0a); return; }
    if (streq(s,"full")){ uint32_t k = argc>2 ? parse_dec(argv[2],MP_DEC_BAD) : 439000u;   /* `439.5` tuned 439.000 */
        if(k == MP_DEC_BAD){ puts_("rf full: bad kHz (decimal, e.g. 439000) — not tuned\n"); return; }
        rf_init_full(k); return; }
    /* `rf tbst` — the repeater tone burst. No args: status. `rf tbst <at_ms> <len_ms> [idx]` (DECIMAL; idx 0..3 =
     * 1000/1450/1750/2100 Hz, default 2) arms ONE burst for the NEXT analog over (`hw atx`), <at_ms> after the key, for
     * <len_ms>. The button's trigger is PF1 held during an analog over. Note: an analog over KEYS THE PA. */
    if (streq(s,"tbst")){
        if(argc>3){ uint32_t at = parse_dec(argv[2],MP_DEC_BAD), len = parse_dec(argv[3],MP_DEC_BAD), i = 0xFFu;
                    if(argc>4){ i = parse_dec(argv[4],MP_DEC_BAD); if(i >= 4u){ puts_("rf tbst: bad idx (0..3) — not armed\n"); return; } }
                    if(at == MP_DEC_BAD || len == MP_DEC_BAD){ puts_("rf tbst: bad at/len ms (decimal) — not armed\n"); return; }
                    if(i < 4u) g_tbst_idx = (uint8_t)i;
                    g_tbst_sched_at = at; g_tbst_sched_len = len; }
        puts_("tbst: "); putdec(TBST_HZ[g_tbst_idx&3u]); puts_(" Hz  on="); putdec(g_tbst_on); puts_("  reasserts="); putdec(g_tbst_reasserts);
        puts_(" starts="); putdec(g_tbst_starts); puts_(" last_ms="); putdec(g_tbst_ms_last);
        puts_(" armed="); if(g_tbst_sched_len){ putdec(g_tbst_sched_at); puts_("+"); putdec(g_tbst_sched_len); puts_(" ms"); } else puts_("none");
        puts_("  (button: hold PF1 while transmitting on an analog channel)\n");
        return; }
    if (streq(s,"coef")){
        /* The one-variable A/B of the AT1846S coefficient bank: `rf coef d878` (default, what the radio's own firmware
         * writes) vs `rf coef 868`. Re-writes ONLY 0x67-0x77; every other register in the init is identical between
         * the two images, so exactly one thing moves. */
        if (argc>2 && (streq(argv[2],"868")||streq(argv[2],"d878"))){
            g_rf_coef = (uint8_t)(streq(argv[2],"d878") ? 1 : 0);   /* set HERE, next to argv, so the
                                    * knob registry generator sees it — a sticky knob `knobs` cannot
                                    * report is a knob that silently voids an arm. */
            rf_coef_apply();
            puts_("AT1846S 0x67-0x77 = "); puts_(g_rf_coef?"D878 (stock for this radio)":"868 (the AT-D868UV image's bank)");
            putc_('\n');
        }
        puts_("coef bank = "); puts_(g_rf_coef?"d878":"868");
        puts_(" (STICKY: rf_init/`rf full` re-applies this bank, so it survives per-call prep)");
        puts_("   live 0x6a="); puthex(at1846_read(0x6A),4);
        puts_(" 0x77="); puthex(at1846_read(0x77),4);
        puts_("  (0x67-0x76 are ZERO on the D878 except 0x6a=0x0410)\n");
        return; }
    if (streq(s,"tape")){
        uint32_t *h = (uint32_t *)(void *)g_rftape;
#ifndef ARENA_FAULT_TAPE_IGNORES_OWNER    /* R-C3: `rf tape` runs while the arena is held -> arenahost FAILS */
        if (g_arena_owner != ARENA_FREE) {   /* its buffer holds a pairing's state (the arena, above): no tape, no dump */
            puts_("rf tape: refused — the buffer is in use (a pairing or `ctl bulk`); `ctl bulk off` frees a test hold\n");
            return; }
#endif
        if (argc>2 && streq(argv[2],"on")){
            if(h[0]!=RFTAPE_MAGIC) rf_tape_init();
            g_rftape_on=1; puts_("rf tape ON (freezes at AT1846S tx_on)\n"); return; }
        if (argc>2 && streq(argv[2],"off")){ g_rftape_on=0; puts_("rf tape off\n"); return; }
        if (argc>2 && (streq(argv[2],"clear")||streq(argv[2],"arm"))){
            rf_tape_init(); puts_("rf tape cleared + re-armed\n"); return; }
        if (argc>3 && streq(argv[2],"mode")){
            g_rftape_mode = streq(argv[3],"voice") ? 1u
                          : streq(argv[3],"wrap")  ? 2u
                          : streq(argv[3],"unkey") ? 3u
                          : streq(argv[3],"span")  ? 4u : 0u;
            rf_tape_init();                                  /* window change re-arms: mixing windows in one ring is meaningless */
            puts_("rf tape window = ");
            puts_(g_rftape_mode==4u ? "SPAN (freeze N records AFTER tx_on — BOTH sides of the key in one window)"
                 :g_rftape_mode==3u ? "UNKEY (record from arm, FREEZE on the 0x30 write that clears tx_on)"
                 :g_rftape_mode==2u ? "WRAP (start at tx_on, never freeze — keeps the LAST NREC)"
                 :g_rftape_mode==1u ? "VOICE (start at tx_on, freeze when full)"
                                    : "KEY (record from arm, freeze at tx_on)");
            puts_("  (re-armed)\n"); return; }
        if (argc>3 && streq(argv[2],"rdfilt")){
            int o=1; uint32_t v=parse_num(argv[3],&o);
            if(o){ g_rftape_rdfilt=(uint8_t)(v?1:0); puts_("rdfilt="); putdec(g_rftape_rdfilt); putc_('\n'); }
            return; }
        if (argc>2 && streq(argv[2],"snap")){
            /* On-demand 0x85 + 0x87. Both normally fire only at the PA key edge, so without this they could only be
             * validated by transmitting. This emits one of each on command, through the same two emitters the PA edge
             * calls, so the acceptance test is TX-free and the records can be checked against what the REPL reports for
             * the same registers. */
            iocap_gpio_snapshot(); iocap_analog();
            puts_("emitted GPIOSNAP x5 + ANALOG into the tape\n"); return; }
        if (argc>2 && streq(argv[2],"stream")){
            /* Streaming turns the ring into a FIFO in front of the host instead of the record itself, so neither freeze
             * applies while it is on. `#R <seq8> <40 bytes hex>` per line — the RAW record, so the host reconstructs
             * exactly what iocap_decode already parses. */
            if(argc>3 && streq(argv[3],"on")){
                if(((uint32_t *)(void *)g_rftape)[0]!=RFTAPE_MAGIC) rf_tape_init();
                /* "neither freeze applies" includes a freeze that happened BEFORE stream on: iocap_slot refuses every
                 * record while h[2] is set, so a ring frozen by an earlier key (the radio's own background control
                 * over, under the default window=key) would stream NOTHING. Clear it. (The span/unkey countdown needs
                 * no reset: iocap_slot skips every window rule while streaming.) */
                g_iocap_stream=1;   /* FIRST: once set no writer can freeze, so the clear below cannot be undone */
                ((uint32_t *)(void *)g_rftape)[2] = 0u;
                g_rftape_on=1;
                puts_("iocap STREAM on: `#R <seq> <record hex>` per line, drained from the USB keepalive\n");
            } else if(argc>3 && streq(argv[3],"off")){
                g_iocap_stream=0; puts_("iocap stream off\n");
            }
            puts_("stream="); puts_(g_iocap_stream?"ON":"off");
            puts_("  sent="); putdec(g_iocap_rd);
            puts_("  LOST="); putdec(g_iocap_lost);
            puts_(g_iocap_lost?"  ** the writer lapped the reader — records are GONE, not delayed\n":"\n");
            return; }
        if (argc>3 && streq(argv[2],"hpifilt")){
            /* The same filter as stock's HPIFILT_MIN: drop field 0x01 (CHAN_D) once the frame reaches this total
             * length, so the voice flood cannot evict the config map from a 143-record ring. 0 = off, matching stock's
             * 0xFF default. A ring-to-ring diff is only fair when both sides filter the same, so set this to what the
             * stock build used. */
            int o=1; uint32_t v=parse_num(argv[3],&o);
            if(o){ g_rftape_hpifilt=(uint8_t)v; puts_("hpifilt="); putdec(g_rftape_hpifilt);
                   puts_(g_rftape_hpifilt?" (drop field 01 frames >= this many bytes)\n":" (off)\n"); }
            return; }
        if (argc>2 && streq(argv[2],"dump")){
            /* raw buffer, 64 B/line — hex-decode on the host and feed straight to iocap_decode.py */
            for(unsigned i=0;i<RFTAPE_SZ;i++){
                puthex(g_rftape[i],2);
                if((i&63u)==63u) putc_('\n');
            }
            putc_('\n'); return; }
        /* An unknown subcommand must be LOUD. Falling through to the status print would answer a command this build
         * does not implement with a plausible, successful-looking reply — and benchctl's knob_check detects an
         * unsupported command by its ERROR text, so a missing arm would read as present and leaked. */
        if (argc>2 && !streq(argv[2],"on") && !streq(argv[2],"off") && !streq(argv[2],"clear")
                   && !streq(argv[2],"arm") && !streq(argv[2],"mode") && !streq(argv[2],"rdfilt")
                   && !streq(argv[2],"hpifilt") && !streq(argv[2],"stream") && !streq(argv[2],"snap")
                   && !streq(argv[2],"dump")){
            puts_("rf tape: ? unknown subcommand '"); puts_(argv[2]);
            puts_("' — on|off|clear|mode|rdfilt|hpifilt|stream|snap|dump\n"); return; }
        /* default: status */
        puts_("rf tape "); puts_(g_rftape_on?"ON":"off");
        puts_("  magic="); puts_(h[0]==RFTAPE_MAGIC?"ok":"UNINIT");
        puts_(" seq="); putdec(h[1]);
        puts_(" frozen="); putdec(h[2]);
        puts_(" nrec="); putdec(RFTAPE_NREC);
        puts_(" rdfilt="); putdec(g_rftape_rdfilt);
        puts_(" hpifilt="); putdec(g_rftape_hpifilt);
        puts_("\n  GPIO re-asserts suppressed = "); putdec(g_iocap_gpio_dup);
        { static const char PN[5] = {'A','B','C','D','E'};
          puts_("  [");
          for(unsigned i=0;i<5;i++){ if(!g_iocap_dup_port[i]) continue;
              putc_(PN[i]); putc_('='); putdec(g_iocap_dup_port[i]);
              puts_("/last:"); puthex(g_iocap_dup_mask[i],4); putc_(' '); }
          puts_("]"); }
        puts_("  (edges are recorded; a re-drive to the SAME level is counted here — stock's callers"
              "\n   change a pin on transition, ours re-assert on a 30 ms slot gate)");
        puts_(" window="); puts_(g_rftape_mode==4u?"span":g_rftape_mode==3u?"unkey":g_rftape_mode==2u?"wrap":g_rftape_mode==1u?"voice":"key");
        puts_(" started="); putdec(g_rftape_started);
        { unsigned bad=0;
          for(unsigned i=0;i<RFTAPE_CAN;i++){
            if(g_rftape[RFTAPE_HDR+i]!=0xA5) bad++;
            if(g_rftape[RFTAPE_REC0+RFTAPE_NREC*RFTAPE_RECSZ+i]!=0x5A) bad++; }
          puts_(" canary="); puts_(bad?"DAMAGED -> RUN IS VOID":"intact"); }
        putc_('\n');
        return; }
    if (streq(s,"id")){
        uint16_t id = at1846_read(0x00);
        puts_("AT1846S reg0 = "); puthex(id,4);
        puts_(id==0x1846 ? "  (chip-ID OK)\n" : "  (expected 0x1846 — check PB3/4/5 wiring)\n");
    } else if (streq(s,"r") && argc>2){
        int o=1; uint32_t reg=parse_num(argv[2],&o);
        if(o){ puts_("reg "); puthex(reg,2); puts_(" = "); puthex(at1846_read(reg&0x7F),4); putc_('\n'); }
    } else if (streq(s,"w") && argc>3){
        int o1=1,o2=1; uint32_t reg=parse_num(argv[2],&o1), val=parse_num(argv[3],&o2);
        /* refused, not masked: a 9-bit register number would wrap onto reg 0x30 (TX/RX enable) */
        /* and never tx_on (0x30 bit 6): that keys the RFIC outside every key path — no slot gate, no nonce, no
         * interlock arming (the PA supervisor watches PE5 only). `hw set TX_ON` is refused for the same reason. */
        if(o1&&o2&&reg==0x30u&&(val&0x0040u)){ puts_("rf w: REFUSED — 0x30 tx_on keys the RFIC outside the key path (use rf tx / dmr2 tx)\n"); }
        else if(o1&&o2&&reg<=0x7Fu&&val<=0xFFFFu){ at1846_write(reg,val); puts_("ok\n"); } else puts_("bad args (reg hex 0..7F, value hex 0..FFFF)\n");
    } else if (streq(s,"wv") && argc>3){
        int o1=1,o2=1; uint32_t reg=parse_num(argv[2],&o1), val=parse_num(argv[3],&o2); uint16_t rb=0;
        /* refused, not masked — as `rf w` */
        if(o1&&o2&&reg==0x30u&&(val&0x0040u)){ puts_("rf wv: REFUSED — 0x30 tx_on keys the RFIC outside the key path\n"); return; }
        if(o1&&o2&&reg<=0x7Fu&&val<=0xFFFFu){ int p=at1846_write_v(reg,val,&rb);
            puts_(at1846_writeonly(reg&0x7F)?"wrote (write-only, no readback)\n":
                  p?"verified OK\n":"MISMATCH read=");
            if(!at1846_writeonly(reg&0x7F)&&!p){ puthex(rb,4); puts_(" romask "); puthex(at1846_ro_mask(reg&0x7F),4); putc_('\n'); }
        } else puts_("rf wv: bad args (reg hex 0..7F, value hex 0..FFFF)\n");
    /* (`rf r d` reads 0x0D: bit 15 = PLL locked) */
    } else if (streq(s,"txprobe")){                               /* DIAGNOSTIC: key + dump the actual TX drive state (why is TX weak?) */
        uint32_t khz=argc>2?parse_dec(argv[2],MP_DEC_BAD):145500u;   /* a bad token refuses, never keys 145.5 */
        if(khz==MP_DEC_BAD){ puts_("rf txprobe: bad kHz (decimal) — NOT keyed\n"); return; }
        puts_("TX PROBE: keying PA APC=0x30 @"); putdec(khz); puts_(" kHz (DUMMY LOAD, ~3s)...\n");
        { hw_target ht = { .khz=khz, .dir=HW_TX, .narrow=1, .apc=0x30 }; hw_apply(&ht); }  /* full key path, APC48 */
        rf_msdelay(250);
        uint16_t r30=at1846_read(0x30), r44=at1846_read(0x44), r1f=at1846_read(0x1F), r0d=at1846_read(0x0D);
        uint16_t r0a=at1846_read(0x0A), r64=at1846_read(0x64), r41=at1846_read(0x41), r48=at1846_read(0x48), r49=at1846_read(0x49);
        uint16_t r58=at1846_read(0x58), r59=at1846_read(0x59), r40=at1846_read(0x40), r3a=at1846_read(0x3A), r0a2=at1846_read(0x0A);
        uint32_t dac0=REG(0x40007408u)&0xFFFu, den=REG(0x40007400u);
        uint32_t odrE=REG(0x4001180Cu);
        puts_("  AT1846S reg0x30="); puthex(r30,4); puts_(r30&0x40u?" [TX_ON ok]":" [tx_on=0 BAD]");
        puts_("  reg0x0D="); puthex(r0d,4); puts_(r0d&0x8000u?" [PLL lock]":" [PLL UNLOCK]");
        puts_("\n  reg0x44(gain)="); puthex(r44,4); puts_("  reg0x1F(band/TR)="); puthex(r1f,4);
        /* TX-weak diagnostic: dump the PA-driver + cal registers stock's PTT block writes (0x0A padrv_ibit, 0x64
         * per-level cal, 0x41/0x48/0x49/0x58/0x59/0x40/0x3A), to compare with stock's TX values. */
        puts_("\n  PA: reg0x0A="); puthex(r0a,4); puts_("(padrv_ibit="); putdec((r0a>>11)&0xF); puts_("/pga="); putdec((r0a>>6)&0x1F); puts_("/pabias="); puthex(r0a&0x3F,2); puts_(")");
        puts_("  reg0x64="); puthex(r64,4); puts_("  reg0x41="); puthex(r41,4);
        puts_("\n  reg0x48="); puthex(r48,4); puts_("  reg0x49="); puthex(r49,4); puts_("  reg0x58="); puthex(r58,4); puts_("  reg0x59="); puthex(r59,4);
        puts_("\n  reg0x40="); puthex(r40,4); puts_("  reg0x3A="); puthex(r3a,4); (void)r0a2;
        puts_("\n  DAC0(APC)=0x"); puthex(dac0,3); puts_("/0xfff "); puts_(dac0>=0x2F0u?"[~48 ok]":"[LOW/0 BAD]");
        puts_("  DAC_CTL="); puthex(den,4); puts_(den&1u?" [DEN0 on]":" [DEN0 OFF BAD]");
        puts_("\n  PE5(extPA)="); putdec((odrE>>5)&1u); puts_(((odrE>>5)&1u)?" [PA ON]":" [PA OFF! -> weak TX]");
        puts_("  PE6(ant)="); putdec((odrE>>6)&1u); puts_(((odrE>>6)&1u)?" [ant=TX]":" [ant=RX!]");
        puts_("  PE3="); putdec((odrE>>3)&1u); puts_(" PE4="); putdec((odrE>>4)&1u); putc_('\n');
        rf_msdelay(2500);                                         /* hold keyed for a HackRF capture */
        { hw_target ht = { .dir=HW_RX }; hw_apply(&ht); }         /* un-key via the owner */
        puts_("TX probe done, un-keyed. (compare DAC0/PE5/reg0x30 to expected: DAC0~0x300, PE5=1, reg0x30 bit6=1)\n");
    } else if (streq(s,"pwm")){
        /* `rf pwm <duty|off>` — force the PA6 TIMER2_CH0 duty (0..4095), or `off` for cal.
         * Survives retune (applied inside rf_tune). Diagnostic for the varactor DRIVE. */
        if(argc>2){
            if(streq(argv[2],"off")){ g_pwm_force=0xFFFFu; }
            /* the VCXO fine-trim drive refuses a bad / >12-bit duty (masking it would turn 0x1000 into duty 0) */
            else { int o=1; uint32_t v=parse_num(argv[2],&o);
                   if(!o || v > 0x0FFFu){ puts_("rf pwm: bad duty (hex 0..FFF) — unchanged\n"); return; }
                   g_pwm_force=(uint16_t)v; }
            if(g_pwm_force!=0xFFFFu) TIMER2_CH0CV = g_pwm_force;   /* apply immediately too */
        }
        puts_("PA6 PWM duty = ");
        if(g_pwm_force==0xFFFFu) puts_("CAL (not forced)"); else putdec(g_pwm_force);
        puts_("  live CH0CV="); putdec(TIMER2_CH0CV);
        puts_("  g_pwm_trim="); putdec(g_pwm_trim);
        puts_("  g_trim_ready="); putdec(g_trim_ready); putc_('\n');
        /* State readback. A duty sweep that does not move the carrier does not by itself mean the varactor drive is
         * broken: "not driven" and "not our control" look identical from the RF side. These registers separate them
         * WITHOUT any RF. If the timer is disabled or PA6 is not in AF push-pull, the drive never leaves the MCU. If
         * they are all correct and the carrier still will not move, the pin does not reach what the RE says it reaches.
         * Expected after rf_trim_init(): CTL0 b0 CEN=1, CHCTL2 b0 CH0EN=1, CHCTL0=0x0078 (PWM mode1+OC0PE), CAR=0x0FFF,
         * CCHP b15 POEN=1, GPIOA_CRL[27:24]=0xB. */
        puts_("  TIMER2 CTL0="); puthex(REG(TIMER2+0x00u),4);
        puts_(" CHCTL0=");       puthex(REG(TIMER2+0x18u),4);
        puts_(" CHCTL2=");       puthex(REG(TIMER2+0x20u),4);
        puts_(" CAR=");          puthex(REG(TIMER2+0x2Cu),4);
        puts_(" PSC=");          puthex(REG(TIMER2+0x28u),4);
        puts_(" CCHP=");         puthex(REG(TIMER2+0x44u),4);
        puts_(" CNT=");          puthex(REG(TIMER2+0x24u),4); putc_('\n');
        puts_("  GPIOA_CRL="); puthex(GPIOA_CRL,8);
        puts_("  PA6 nibble="); puthex((GPIOA_CRL>>24)&0xFu,1);
        puts_((((GPIOA_CRL>>24)&0xFu)==0xBu) ? " (AF push-pull 50MHz = CORRECT)\n" : " (NOT AF-PP -> drive never leaves the MCU)\n");
        puts_("  RCU_APB1EN="); puthex(REG(0x4002101Cu),8);
        puts_(" TIMER2clk="); putdec((REG(0x4002101Cu)>>1)&1u); putc_('\n');
    } else if (streq(s,"trim")){
        if(!g_trim_loaded) rf_trim_load();
        puts_("cal anchors (from THIS radio's NAND): UHF@400/440/480="); putdec(g_trim_uhf_a[0]);
        putc_('/'); putdec(g_trim_uhf_a[1]); putc_('/'); putdec(g_trim_uhf_a[2]);
        puts_("  VHF@136/155/174="); putdec(g_trim_vhf_a[0]); putc_('/'); putdec(g_trim_vhf_a[1]);
        putc_('/'); putdec(g_trim_vhf_a[2]); puts_((g_trim_valid & 1) ? "  [UHF valid" : "  [UHF INVALID->neutral 2048"); puts_((g_trim_valid & 2) ? ", VHF valid]\n" : ", VHF INVALID->neutral 2048]\n");
        if(argc>2){ uint32_t khz=parse_dec(argv[2],MP_DEC_BAD);
            /* a bad token is REFUSED, not silently ignored */
            if(khz == MP_DEC_BAD || khz == 0u){ puts_("rf trim: bad kHz (decimal, e.g. 440000) — nothing done\n"); return; }
            /* REPORT for any kHz, LOAD only for the tuned channel: loading the trim of another frequency would leave
             * the live reference mistrimmed until the next full retune (a key that skipped it would air
             * off-frequency) */
            if(khz){ uint16_t duty=rf_trim_duty(khz);
                if(khz == g_cur_khz) rf_trim(khz);
                puts_("trim "); putdec(khz); puts_(" kHz -> PA6 TIMER2_CH0 duty="); putdec(duty);
                puts_("/4095 (CH0CV="); puthex(duty,4); puts_(khz == g_cur_khz ? ") loaded\n" : ") — NOT loaded (not the tuned channel)\n"); } }
    } else if (streq(s,"dac1")){                                   /* DAC1/PA5 = coarse VCXO reference trim (see `rf trim` fine PWM) */
        if(!g_trim_loaded) rf_trim_load();
        if(argc>2){ int o=1; uint32_t v=parse_num(argv[2],&o);
            /* a bad token or a value past 12 bits is refused, not masked (masking 0x1000 switches the drive OFF) */
            if(!o || v > 0x0FFFu){ puts_("rf dac1: bad value (hex 0..FFF) — unchanged\n"); return; }
            g_trim_dac1=(uint16_t)v; g_dac1_drive=(v!=0);                                   /* force DAC1 drive (0 = TRULY disable, clears DEN1) */
            if(v){ REG(0x4002101Cu)|=(1u<<29); REG(0x40007400u)|=(1u<<16); REG(0x40007414u)=v; }  /* DACEN + DEN1 + set live */
            else { REG(0x40007414u)=0u; REG(0x40007400u)&=~(1u<<16); }                      /* DAC1=0 + DEN1 OFF (back to reset/high-Z) */
            puts_("DAC1/PA5 = "); putdec(v); puts_(v?" (force-drive ON, persists on retune)\n":" (drive OFF/disabled — DEN1 cleared)\n"); }
        else { puts_("DAC1/PA5 reference trim: NAND-cal="); putdec(g_trim_dac1);
            puts_(" (0x"); puthex(g_trim_dac1,3); puts_(")  live=0x"); puthex(REG(0x40007414u)&0xFFFu,3);
            puts_("  [coarse VCXO trim; 0=not driven]\n"); }
    } else if (streq(s,"cal")){                                    /* verify per-unit NAND cal + the values TX/RX actually use */
        if(!cal_valid()){ puts_("cal: NAND cal image INVALID (erased/unreadable) — TX APC/squelch/batt use fallbacks\n"); return; }
        uint32_t k=g_cur_khz; int vhf=(k<RF_BAND_SPLIT_KHZ);
        puts_("factory cal (read from THIS radio's NAND, per-unit — nothing hardcoded):\n");
        puts_("  DAC1 ref=0x"); puthex(cal_u16(0),3); puts_("  batt cal[0x11]="); putdec(cal_u8(0x11));
        puts_("  band="); puts_(vhf?"VHF":"UHF"); puts_(" @"); putdec(k); puts_("kHz\n");
        puts_("  APC base L0-3 (dec)="); for(int i=0;i<4;i++){ putdec(cal_u8((vhf?0x22u:0x02u)+i)); putc_(i<3?'/':' '); }   /* R-M5 */
        puts_("-> APC(freq) L0-3 (dec)="); for(int i=0;i<4;i++){ putdec(cal_apc(k,i)); putc_(i<3?'/':'\n'); }
        puts_("  RSSI anchor (cal +0x10 UHF / +0x30 VHF) here="); putdec(rf_rssi_anchor(k));
        puts_(" -> 0x1B now raw="); putdec((uint32_t)(radio_rssi_raw() >> 8)); puts_(" = ");
        { int r = radio_rssi_rel(); putc_(r < 0 ? '-' : '+'); putdec((uint32_t)(r < 0 ? -r : r)); }
        puts_(" dB above the anchor (1 dB/count; not dBm)\n");
        puts_("  SQL RSSI base=0x"); puthex(cal_u8(vhf?0x29u:0x09u),2);
        puts_(" -> reg0x49(sql"); putdec(g_sql_lvl); puts_(")=0x"); puthex(cal_sql49(k,g_sql_lvl),4); putc_('\n');
        puts_("  USED IN TX: pwr level="); puts_(PWR_NAME[g_tx_pl < PWR_LEVELS ? g_tx_pl : PWR_TURBO]);
        puts_(" -> APC="); put_apc(rf_apc_level(k,g_tx_pl));
        puts_(", bench cap=0x"); puthex(g_apc_cap,2); puts_(" -> actual DAC0 APC="); put_apc(rf_apc_cal(k)); putc_('\n');
        /* cal-audit completeness: active bank + ECC + reg0x59 TX-dev + DMR modcal validity, so every per-unit value
         * this unit uses can be confirmed as read from ITS NAND, not hardcoded. */
        puts_("  active bank="); puts_(g_cal_base==0x02F60000u?"A":"B"); puts_(" @0x"); puthex(g_cal_base,8);
        if(g_cal_ecc_bad){ puts_("  (NAND ECC flag — known false positive, cal validated by data)"); } putc_('\n');
        /* the RF-chip identity stock gates its AT1846N-only writes on (0x0F at init, 0x13=B100, the 0x27 repair) */
        /* the ADDRESS ACTUALLY READ: the chip id comes from the bank the dual-bank picker chose (base+0x120), so on a
         * unit whose record is in bank B it is 0x02FC0120. rf_chip_1846n() first: it sets g_cfgrec_base. */
        (void)rf_chip_1846n();
        puts_("  RF chip (NAND "); puthex32(g_cfgrec_base + 0x120u); puts_(") = "); puts_(rf_chip_1846n()?"AT1846N":"AT1846S"); puts_("  [");
        for(int i=0;i<5;i++){ puthex(g_rf_chipid[i],2); if(i<4) putc_(' '); }
        puts_("]  reg0x0F="); puthex(at1846_read(0x0F),4); puts_(rf_chip_1846n()?" (init wrote 8C24)":" (init leaves it: AT1846S)");
        puts_(g_cfgrec_ecc_bad ? "  [cfgrec ECC flag; re-read compared]\n" : "\n");
        { const radio_variant_t *v = radio_var();      /* the factory variant record (variant.h) */
          puts_("  factory variant (NAND "); puthex32(g_cfgrec_base); puts_("): record says region "); putdec(v->idx);
          if(v->raw_idx != v->idx){ puts_(" (stored "); putdec(v->raw_idx); puts_(", clamped as stock)"); }
          puts_("  Turbo "); puts_(v->turbo_ok ? "allowed" : "NOT allowed");
          if(!v->raw_turbo) puts_(" (stored byte 10 = 0; stock sets it at boot)");
          puts_(v->code878 ? "  code 878#" : "");
          puts_(v->reformat ? "  Warning: record would be REFORMATTED by stock (bad model/serial) -> defaults\n" : "\n");
          puts_("  CICADA policy REGION 0 (TX 136000-174000 / 400000-480000 kHz) where calibrated;  refused keys=");
          putdec(g_tx_band_refused); puts_("  low-battery refusals="); putdec(g_tx_batt_refused);
          puts_("  power-off refusals="); putdec(g_tx_pwroff_refused); putc_('\n');
          /* acceptance of a NEW unit: where THIS unit is calibrated, per level, as MHz ranges over both per-MHz tables
           * — cal_level_ok itself (calfmt.h), so this is what the key-up gate will allow, not a second opinion. */
          puts_("  cal coverage (MHz, cal_level_ok):");
          for(int pl = 0; pl < 4; pl++){
              static const char *const nm[4] = { " L=", " M=", " H=", " T=" };
              puts_(nm[pl]); int any = 0;
              for(int b = 0; b < 2; b++){
                  uint32_t lo = b ? 400u : 136u, hi = b ? 520u : 174u, run = 0u; int in = 0;
                  for(uint32_t mhz = lo; mhz <= hi + 1u; mhz++){
                      int ok = (mhz <= hi) && cal_level_ok(mhz * 1000u, pl);
                      if(ok && !in){ run = mhz; in = 1; }
                      if(!ok && in){ if(any) putc_(','); putdec(run); putc_('-'); putdec(mhz - 1u); any = 1; in = 0; }
                  }
              }
              if(!any) puts_("none");
          }
          putc_('\n');
          if(!g_trim_loaded) rf_trim_load();
          puts_("  cal flags: 0x7a mark "); puts_(cal_u8(0x108u) == (uint8_t)'f' ? "'f'" : "absent (stock sends 00 6E)");
          puts_("  trim UHF "); puts_((g_trim_valid & 1) ? "valid" : "INVALID (neutral 2048)"); puts_(" VHF "); puts_((g_trim_valid & 2) ? "valid" : "INVALID (neutral 2048)");
          puts_("  sql rows VHF "); puts_(cal_u8(0x500u) > 200u ? "default" : "own"); puts_(" UHF "); puts_(cal_u8(0x520u) > 200u ? "default" : "own");
          puts_("  codec gains "); for(int i = 0; i < 3; i++){ puthex(cal_codec_gain(i), 2); if(i < 2) putc_('/'); } putc_('\n'); }
        puts_("  reg0x59 TX-dev (analog): CTCSS/none=0x"); puthex(rf_tx_dev59(0),4); puts_(" DCS=0x"); puthex(rf_tx_dev59(1),4); putc_('\n');
        { uint32_t mb=(vhf?0xC0u:0x80u); int erased=1; for(int i=0;i<10;i++) if(cal_u8(mb+i)!=0xFFu){ erased=0; break; }
          puts_("  DMR modcal (struct "); puts_(vhf?"D":"C"); puts_(" @0x"); puthex(mb,2); puts_("): ");
          puts_(erased?"ERASED -> literal fallback (no per-unit modulator cal on this unit)\n":"valid (per-unit)\n"); }
    } else if (streq(s,"pllstat")){                                /* PLL lock through the last TX key */
        static const char *lbl[9] = {"after rf_tune       ","after bandpath+4006 ",
                                     "after modulator blk ","after tx_on (0x4046)",
                                     "  tx_on +1 ms       ","  tx_on +2 ms       ",
                                     "  tx_on +5 ms       ","  tx_on +10 ms      ",
                                     "  tx_on +20 ms      "};
        puts_("PLL lock trace of the LAST TX key (reg 0x0D, bit15 = pll_lock_det_flag):\n");
        for(int i=0;i<(g_pll_probe?9:4);i++){
            puts_("  ["); putdec((uint32_t)i); puts_("] "); puts_(lbl[i]);
            puts_("  0x0D=0x"); puthex(g_pll_trace[i],4);
            puts_((g_pll_trace[i] & 0x8000u) ? "  LOCKED\n" : "  ** UNLOCKED **\n");
        }
    } else if (streq(s,"e78")){                                    /* stock's per-retune RMW clears */
        if(argc>2){ int o=1; uint32_t v=parse_num(argv[2],&o); if(o) g_tune_e78=(uint8_t)(v?1:0); }
        puts_("per-retune RMW clears (stock: 0x3A|=0x4000, 0x7A&=~bit15, 0x79&=~bits15:14) = ");
        puts_(g_tune_e78?"ON\n":"OFF\n");
        puts_("  live 0x3A=0x"); puthex(at1846_read(0x3A),4);
        puts_(" 0x7A=0x"); puthex(at1846_read(0x7A),4);
        puts_(" 0x79=0x"); puthex(at1846_read(0x79),4); puts_("\n");
    } else if (streq(s,"latchgap")){                               /* rx_on low-time in the latch */
        if(argc>2){ int o=1; uint32_t v=parse_num(argv[2],&o); if(o && v<=50u) g_tune_latchgap=(uint8_t)v; }
        puts_("freq-latch rx_on low-time = "); putdec(g_tune_latchgap);
        puts_(" ms (STOCK = 0: its 0x4006/0x4026 land in the same millisecond)\n");
    } else if (streq(s,"idlefirst")){                              /* stock's retune ordering */
        if(argc>2){ int o=1; uint32_t v=parse_num(argv[2],&o); if(o) g_tune_idlefirst=(uint8_t)(v?1:0); }
        puts_("retune with the chip IDLE first (stock's order) = "); puts_(g_tune_idlefirst?"ON":"OFF");
        puts_("\n  ON = 0x30 rx_on:=0 BEFORE 0x05/0x29/0x2A, enable at the end (stock);"
              " OFF = retune a live synthesizer\n");
    }  else if (streq(s,"pllprobe")){                               /* post-tx_on relock sampling */
        if(argc>2){ int o=1; uint32_t v=parse_num(argv[2],&o); if(o) g_pll_probe=(uint8_t)(v?1:0); }
        puts_("post-tx_on PLL relock probe = "); puts_(g_pll_probe?"ON":"OFF");
        puts_("  (ON adds ~20 ms to every key — diagnostic only)\n");
    }   else if (streq(s,"keydown")){                                /* hard PA-on cap (bench safety) */
        if(argc>2){ uint32_t v=parse_dec(argv[2],0u);   /* DECIMAL: parse_num reads bare digits as HEX,
                                                        * so `rf keydown 2000` silently set 8192 ms. A
                                                        * safety cap must not have a numeric-base trap. */
            /* The cap bounds ACTUAL PA-on time INCLUDING setup, so it must sit above the requested hold or it trips at
             * the very end of the key. The bound is PA_HOT_MAX_MS (derived from MP_PA_INTERLOCK_S, R-B2); the clock is
             * the wrap-safe g_pa_hot_ms. */
            if(v>=500u && v<=PA_HOT_MAX_MS) g_keydown_max_ms=v;   /* derived, never a literal */
            else { puts_("  (range 500.."); putdec(PA_HOT_MAX_MS); puts_(" ms, DECIMAL)\n"); } }
        puts_("hard PA-on cap = "); putdec(g_keydown_max_ms);
        puts_(" ms  trips="); putdec(g_keydown_trips);
        puts_(g_keydown_armed?"  [ARMED — keyed now]\n":"  [idle]\n");
        puts_("  bounds ACTUAL PA-on time incl. setup, not just the timed hold (the dPMR overrun)\n");
        return;
    } else if (streq(s,"calspan")){
        /* How wide is one VCO cal valid? The hop budget turns on this: a cal-free retune is far cheaper than a cal'd
         * one (the cal is most of an 11.55 ms retune), cheap enough to fit DMR's ~2.5 ms guard interval — the
         * difference between per-slot and per-guard hopping. METHOD: cal properly at BASE, then for each step retune
         * WITHOUT a cal and poll the PLL. The cache is pre-seeded to the TARGET so rf_tune() takes its no-cal path; the
         * chip's actual calibration is still BASE's — which is the question: does the PLL lock at BASE+delta on BASE's
         * cal? RX-ONLY: rf_tune does not key. No PA, no emission. Note: parse_dec, not parse_num — kHz arguments are
         * decimal (the 439000 -> 4.43 GHz trap). */
        uint32_t base = (argc>2) ? parse_dec(argv[2],0) : g_cur_khz;  if(!base) base = g_cur_khz;
        uint32_t step = (argc>3) ? parse_dec(argv[3],0) : 250u;       if(!step) step = 250u;
        uint32_t n    = (argc>4) ? parse_dec(argv[4],0) : 8u;         if(!n || n>32u) n = 8u;
        /* every target inside this radio's receive window (a span past it would tune the RFIC to GHz: nothing the chip
         * can do there is a measurement) */
        /* EVERY target, not the two ends: the window is two parts (VHF + UHF), so the ends alone can pass with middle
         * steps outside it; and base+n*step can wrap at 2^32 */
        { int bad = (step > (0xFFFFFFFFu - base) / n);
          for(uint32_t k = 0; !bad && k <= n; k++) if(!var_rx_ok(BP_VARIANT(), base + k * step)) bad = 1;
          if(bad){ puts_("rf calspan: REFUSED — every target base+k*step (kHz, DECIMAL) must lie in this radio's receive window\n"); return; } }
        const uint32_t was_khz = g_cur_khz;   /* the channel to go back to */
        uint8_t  sv_force = g_rf_force_vcocal;
        puts_("rf calspan: cal ONCE at "); putdec(base); puts_(" kHz, then retune WITHOUT cal.\n");
        puts_("  delta_kHz   target      lock   cost_us\n");
        g_rf_force_vcocal = 1; (void)rf_tune(base);                   /* a real, honest cal at BASE */
        uint32_t last_khz = base;
        for(uint32_t k = 1; k <= n; k++){
            uint32_t tgt = base + k*step; last_khz = tgt;
            g_rf_force_vcocal = 0; g_vco_cal_khz = tgt;               /* take the no-cal path at tgt */
            uint32_t t0 = DWT_CYCCNT;
            int ok = rf_tune(tgt);
            uint32_t us = (uint32_t)((DWT_CYCCNT - t0) / (CYCLES_PER_MS/1000u));
            puts_("  +"); putdec(k*step); puts_("       "); putdec(tgt); puts_("   ");
            puts_(ok ? "LOCK  " : "unlock"); puts_("  "); putdec(us);
            puts_("   polls="); putdec(g_rf_lock_polls); putc_('\n');
            if(!ok){ puts_("  ^ first failure: one cal does NOT reach this far.\n"); break; }
        }
        /* PER-ACCESS bus cost. polls=0 above proves the PLL is locked on the first read, so the 1 ms poll granularity
         * is not the cost. One rf_msdelay(1) after the 0x30 latch accounts for 1 ms; the rest should be AT1846S bus
         * time. Time 20 reads to size it: a MINIMAL hop (freq hi, freq lo, latch off, latch on = 4 accesses, no band
         * select, no squelch re-apply, no cal, no msdelay) is 4 accesses — the guard-vs-slot question. */
        { uint32_t t0 = DWT_CYCCNT;
          for(int i=0;i<20;i++) (void)at1846_read(0x00);
          uint32_t us20 = (uint32_t)((DWT_CYCCNT - t0) / (CYCLES_PER_MS/1000u));
          puts_("  I2C: 20 reads = "); putdec(us20); puts_(" us => "); putdec(us20/20u);
          puts_(" us/access; a 4-access minimal hop ~= "); putdec((us20/20u)*4u); puts_(" us\n"); }
        /* back to the channel the radio was ON (not left on BASE), with an honest cal, and the band's receive map if
         * that crosses bands */
        g_rf_force_vcocal = 1; (void)rf_tune(was_khz);
        g_rf_force_vcocal = sv_force;
        dmr_rx_band_landed(last_khz);   /* re-runs the receive map only when the restore crossed the split */
        puts_("  restored to "); putdec(was_khz); puts_(" kHz (cal forced again)\n");
        return;
    }  else if (streq(s,"page1") || streq(s,"page0")){              /* read-only dump of AT1846S BANK 1 (0x7F=1) */
        /* Bank 1 holds the table the digital RX entry writes (digital_rx_dsp_block: 0x07-0x0F, 0x12). A two-command
         * page switch would let the RX service talk to the chip with bank 1 selected between commands; this runs inside
         * ONE dispatch, which holds g_bus throughout, so nothing interleaves. Page 0 is restored before printing.
         * Read-only apart from the 0x7F select itself. `rf page0` = BANK 0, 0x00-0x7F (the normal map: RX gain/AGC,
         * RSSI, squelch, PLL), the same one-hold read with no select written — the readback of the receiver's state
         * right after a received call. One loop, two banks (R-S5). */
        const int b1 = streq(s,"page1"); const unsigned n = b1 ? 0x40u : 0x80u;
        uint16_t v[0x80];
        if(b1) at1846_write(0x7F, 0x0001u);
        for(unsigned i = 0; i < n; i++) v[i] = at1846_read((uint8_t)i);
        if(b1) at1846_write(0x7F, 0x0000u);
        puts_(b1 ? "AT1846S bank 1 (0x00-0x3F), page restored to 0 (0x7F now " : "AT1846S bank 0 (0x00-0x7F) (0x7F ");
        puthex(at1846_read(0x7F), 4); puts_("):\n");
        for(unsigned i = 0; i < n; i++){
            if((i & 7u) == 0u){ puts_("  "); puthex(i, 2); puts_(":"); }
            putc_(' '); puthex(v[i], 4);
            if((i & 7u) == 7u) putc_('\n');
        }
    } else if (streq(s,"pllwd")){                                  /* stock's PLL-unlock watchdog */
        if(argc>3 && streq(argv[2],"cal")){                        /* `rf pllwd cal <0|1|2|3>` — keyed repair */
            int o=1; uint32_t v=parse_num(argv[3],&o); if(o&&v<4u) g_pllwd_txcal=(uint8_t)v;
            puts_("keyed repair = "); puts_(g_pllwd_txcal==0?"chip_cal_en edge, tx_on held"
                                          :g_pllwd_txcal==1?"0x27 triple (stock's AT1846N path)"
                                          :g_pllwd_txcal==2?"idle -> rx_on cal -> re-key"
                                                           :"stock AT1846S re-key (freq+map+tx_on edge)");
            putc_('\n'); return; }
        if(argc>2){ int o=1; uint32_t v=parse_num(argv[2],&o); if(o) g_pllwd=(uint8_t)(v?1:0); }
        puts_("PLL-unlock watchdog = "); puts_(g_pllwd?"ON":"OFF");
        puts_("  (100 ms: t_service when idle, pumped by the TX loop while keyed)\n  checks=");
        putdec(g_pllwd_checks);
        puts_("  repairs="); putdec(g_pllwd_repairs);
        puts_(" stray-tx="); putdec(g_pllwd_stray_tx); puts_(" hop-bad30="); putdec(g_hop_bad30);
        /* the post-retune backoff, so a hold that never expires is VISIBLE: held should track the retune rate; held
         * climbing with checks frozen = a stuck deadline. */
        puts_("  held-after-retune="); putdec(g_pllwd_held);
        puts_(" (backoff "); putdec(PLLWD_RETUNE_HOLD_MS); puts_(" ms = stock's backoff counter of 10)");
        puts_(" (of which KEYED="); putdec(g_pllwd_txrepairs); puts_(", RX re-entries="); putdec(g_pllwd_rxreentry);
        puts_(", post-call="); putdec(g_pllwd_postcall); puts_(", TDMA-gap skips="); putdec(g_pllwd_txgap_skips); puts_(")");
        /* RF device-operation health, reported beside the watchdog: retunes that never locked (rf_tune's verdict is
         * discarded by many callers) and the runtime AT1846S writes that were verified, so "the chip is doing what we
         * asked" is a reading, not an assumption. (check_counter_readers.py enforces that a counter has a reader: on a
         * radio an unreported counter is indistinguishable from one that is zero.) */
        puts_("\n  AT1846S writes verified = "); putdec(g_rf_wr_ver);
        puts_("  MISMATCH = "); putdec(g_rf_wr_bad);
        puts_("   retunes that never locked = "); putdec(g_rf_tune_fail);
        puts_("\n   FH land: cal-free="); putdec(g_fh_land_fast);
        puts_("  escalated-to-cal="); putdec(g_fh_land_cal);
        puts_("  still-deaf="); putdec(g_fh_land_fail);
        puts_("  (stock cals only on a REAL unlock; escalations tracking the hop count = calibrating on a schedule)");
        if(g_rf_tune_fail && g_rf_tf_file){
            /* the fault ring records MHz; this records WHO and the exact kHz, which is what tells a
             * boot retune apart from an idle FH hop to a channel 25 kHz away. */
            puts_("\n   last no-lock: "); putdec(g_rf_tf_khz); puts_(" kHz asked by ");
            puts_(g_rf_tf_file); puts_(":"); putdec(g_rf_tf_line);
            puts_("  at uptime "); putdec(g_rf_tf_ms); puts_(" ms");
        }
        /* the boot retune log (stock boot = ONE freq set + ONE latch edge) */
        puts_("\n   rf_tune calls since boot = "); putdec(g_rftl_n); puts_(" (first "); putdec(RFTL_N); puts_("):");
        for(uint32_t i = 0; i < g_rftl_n && i < RFTL_N; i++) rftl_print(&g_rftl[i]);
        /* the LAST RFTL_N, oldest first — the retunes around a miss that happens hours in */
        if(g_rftl_n > RFTL_N){
            puts_("\n   last "); putdec(RFTL_N); puts_(" (oldest first):");
            for(uint32_t i = 0; i < RFTL_N; i++) rftl_print(&g_rftl_last[(g_rftl_n + i) % RFTL_N]);
        }
        puts_("\n  TX keyed with NO CARRIER = "); putdec(g_tx_nocarrier);
        puts_("  (keyed + PLL unlocked = an over nobody could hear; `relayed` cannot see it)");
        puts_("\n  polls from the TX loop = "); putdec(g_pllwd_txchecks);
        puts_("  (~10/s while keyed; 0 = the watchdog never ran during a key)");
        puts_("\n  VCO cals since boot = "); putdec(g_vco_cal_n); puts_("  key-up relock timed-out = "); putdec(g_key_relock_rep);
        puts_("  retune re-edges = "); putdec(g_tune_reedges);
        puts_("  re-keys = "); putdec(g_key_rekeys); puts_("  still-unlocked-at-PA = "); putdec(g_key_relock_fail);
        puts_("  drive-owed (unlocked) = "); putdec(g_key_unlocked_held);
        puts_("  tripped-mid-key = "); putdec(g_key_aborted);   /* a trip inside rf_tx_carrier ended the key there */
        puts_("  (stock: 0 cals in 4.3 h — it cals only on a real unlock)");
        puts_("\n  keyed repair = "); puts_(g_pllwd_txcal==0?"chip_cal_en edge, tx_on held"
                                            :g_pllwd_txcal==1?"0x27 triple (stock's AT1846N path)"
                                            :g_pllwd_txcal==2?"idle -> rx_on cal -> re-key"
                                                             :"stock AT1846S re-key (freq+map+tx_on edge)");
        puts_("  0x0D now = "); puthex(at1846_read(0x0D),4);
        puts_(rf_pll_locked()?"  LOCKED\n":"  ** UNLOCKED **\n");
        return;
    } else if (streq(s,"vcocal")){                               /* force the AT1846S VCO recal every tune */
        if(argc>2){ int o=1; uint32_t v=parse_num(argv[2],&o);   /* 0|1, anything else refused */
                    if(!o || v > 1u){ puts_("rf vcocal: bad value (0 | 1)\n"); return; } g_rf_force_vcocal=(uint8_t)v; }
        puts_("force VCO recal every tune = "); puts_(g_rf_force_vcocal?"ON":"OFF (skip when the freq has not moved — stock does no cal at TX key)");
        puts_("\n  currently cal'd+locked on "); putdec(g_vco_cal_khz); puts_(" kHz\n");
    } else if (streq(s,"pwr")){                                    /* TX power LEVEL (vlow..turbo) */
        if(argc>2){ uint8_t v=pwr_parse(argv[2]);
            if(v==0xFFu){ puts_("usage: rf pwr [vlow|low|mid|high|turbo]  (by name — numbers are refused)\n"); return; }
            g_tx_pl=v; g_pttp_pl=g_tx_pl; g_ap_on=0; }  /* the walkie follows; a FIXED level ends Auto */
        puts_("TX power level="); puts_(PWR_NAME[g_tx_pl < PWR_LEVELS ? g_tx_pl : PWR_TURBO]);
        if(g_ap_on) puts_(" (AUTO — `txpwr` for the loop)");
        puts_(" -> APC="); put_apc(rf_apc_cal(g_cur_khz)); puts_(" (bench cap 0x"); puthex(g_apc_cap,2); puts_(")\n  levels here (APC dec):");
        for(uint8_t i=0;i<PWR_LEVELS;i++){ putc_(' '); puts_(PWR_NAME[i]); putc_('='); putdec(rf_apc_level(g_cur_khz,i)); }
        putc_('\n');
    } else if (streq(s,"vlow")){                                   /* this radio's MEASURED Very Low APC */
        if(argc>2){ uint32_t v=parse_dec(argv[2],MP_DEC_BAD);   /* a bad token cleared the MEASURED value (0) */
                    if(v==MP_DEC_BAD || v>0xFFu){ puts_("rf vlow: bad APC (decimal 0..255) — unchanged\n"); return; }
                    g_vlow_apc=(uint8_t)v; }
        puts_("Very Low APC="); put_apc(rf_apc_vlow(g_cur_khz));   /* both bases (R-M5) */
        if(g_vlow_apc){ puts_(" (set "); put_apc(g_vlow_apc); puts_(", clamped to Low "); put_apc(cal_apc(g_cur_khz,0)); puts_(")"); }
        else { puts_(" (not measured: = Low "); put_apc(cal_apc(g_cur_khz,0)); puts_(")"); }
        { uint8_t t[PWR_LEVELS + 1u]; unsigned i, n = rf_pair_tops(g_cur_khz, t);   /* the pairing climb, here */
          puts_("\n  pairing windows (tops, APC dec):"); for(i=0;i<n;i++){ putc_(' '); putdec(t[i]); }
          puts_(" — to the channel's power "); put_apc(rf_apc_pair_cap(g_cur_khz)); }
        puts_("\n  usage: rf vlow [<apc decimal>|0]   (a MEASURED value; 0 = unmeasured -> Low; `cfg save` to persist)\n");
    } else if (streq(s,"apccap")){                                 /* bench EMI cap on the ACTUAL DAC0 APC (safety) */
        if(argc>2){ int o=1; uint32_t v=parse_num(argv[2],&o);
            /* the SAFETY cap is refused past 8 bits, not masked: `rf apccap 1ff` set 0xFF — no cap */
            if(!o || v > 0xFFu){ puts_("rf apccap: bad cap (hex 0..FF) — unchanged\n"); return; }
            g_apc_cap=(uint8_t)v; }
        puts_("APC bench cap=0x"); puthex(g_apc_cap,2); puts_(" ("); putdec(g_apc_cap);
        puts_(") — actual TX APC is min(cal,cap); raise for product once USB-EMI fixed\n");
    } else if (streq(s,"sql")){                                    /* squelch LEVEL (cal_sql49 index 1..9); applied on next tune */
        /* ONE range with the menu (Squelch 0..9; 0 and 1 are the same level in cf_sql49), and a bad token is refused,
         * not turned into a default or silently clamped. */
        if(argc>2){ uint32_t v=parse_dec(argv[2],MP_DEC_BAD);
                    if(v==MP_DEC_BAD || v>9u){ puts_("rf sql: bad level (decimal 0..9) — unchanged\n"); return; }
                    g_sql_lvl=(uint8_t)v; rf_squelch_live(); }
        puts_("squelch level="); putdec(g_sql_lvl); puts_(" -> reg0x49=0x"); puthex(cal_sql49(g_cur_khz,g_sql_lvl),4);
        puts_(" (live=0x"); puthex(at1846_read(0x49),4); puts_(")\n");
    } else if (streq(s,"regdump")){                               /* AT1846S read-back audit (rf_regdump()).
        * `rf page1` dumps all 64 bank-1 registers. */
        rf_regdump("manual");
    }  else if (streq(s,"mic")){                                 /* AT1846S mic-path regs (0x60/0x62/0x65/0x66) — the
        * non-codec mic-sidetone lever (the codec + SCT are excluded; the mic is wired to the AT1846S for analog FM TX,
        * and stock disables this path in RX. The monitor writes these on TX but not on RX, so the mic path stays
        * active -> sidetone leak). Find the register that stops the mic-on-speaker, then add it to the RX path. */
        if(argc>2 && streq(argv[2],"0")){                       /* kill the mic path (sidetone A/B test) */
            at1846_write(0x60,0); at1846_write(0x62,0); at1846_write(0x65,0); at1846_write(0x66,0);
            puts_("mic-path KILLED (0x60/0x62/0x65/0x66 = 0) — listen for the sidetone stopping\n");
        } else if(argc>3){                                       /* rf mic <reg> <val> — sweep one reg */
            int o1=1,o2=1; uint32_t r32=parse_num(argv[2],&o1), v32=parse_num(argv[3],&o2);
            /* a bad token is refused, and so is reg 0x30 (TX/RX enable) */
            if(!o1 || !o2 || r32 > 0x7Fu || v32 > 0xFFFFu){ puts_("rf mic: bad args (reg hex 0..7F, value hex 0..FFFF)\n"); return; }
            if(r32 == 0x30u && (v32 & 0x0040u)){ puts_("rf mic: REFUSED — 0x30 tx_on\n"); return; }
            uint8_t r=(uint8_t)r32; uint16_t v=(uint16_t)v32;
            at1846_write(r,v); puts_("mic reg 0x"); puthex(r,2); puts_(" = 0x"); puthex(v,4); putc_('\n');
        } else {                                                 /* show current */
            puts_("mic-path regs 0x60="); puthex(at1846_read(0x60),4); puts_(" 0x62="); puthex(at1846_read(0x62),4);
            puts_(" 0x65="); puthex(at1846_read(0x65),4); puts_(" 0x66="); puthex(at1846_read(0x66),4); putc_('\n');
            puts_("  rf mic 0  (kill all 4 — sidetone test) | rf mic <reg> <val>  (find the one that stops the mic-on-speaker)\n");
        }
    } else if (streq(s,"tx") && argc>2){
        uint32_t khz=parse_dec(argv[2],0);
        int o=1; uint32_t apc;                                   /* DAC0 APC code (hex), "cal"=per-unit cal@level (capped), default 0=OFF */
        if(argc>3 && streq(argv[3],"cal")) apc=rf_apc_cal(khz);  /* use THIS unit's cal APC (already bench-capped) */
        else apc=argc>3?parse_num(argv[3],&o):0u;
        if(!o){ puts_("rf tx: bad APC (hex, or `cal`) — NOT keyed\n"); return; }   /* a bad token never keys */
        uint32_t secs=argc>4?parse_dec(argv[4],MP_DEC_BAD):5u;   /* key-down seconds (default 5, capped MP_PA_INTERLOCK_S) */
        if(secs==MP_DEC_BAD){ puts_("rf tx: bad seconds (decimal) — NOT keyed\n"); return; }   /* not "5 s" */
        if(!khz){ puts_("usage: rf tx <kHz> [apc_hex|cal,0=off] [secs]  *** DUMMY LOAD ONLY, self-limiting (PA interlock) ***\n"); return; }
        /* keying is refused outside the calibrated VHF/UHF windows (the same windows the band plan validates): there is
         * no per-unit cal there, so the drive and its ceiling would be guesses. */
        if(!bp_band_of(khz)){ puts_("REFUSED: "); putdec(khz); puts_(" kHz is outside the calibrated VHF/UHF windows — not keyed\n"); return; }
        puts_("*** TX "); putdec(khz); puts_(" kHz APC="); put_apc(apc>g_apc_cap?g_apc_cap:apc);   /* capped in rf_tx_carrier; R-M5 */
        puts_(" for "); putdec(secs>MP_PA_INTERLOCK_S?MP_PA_INTERLOCK_S:secs); puts_("s (auto-off) ***\n");
        int how = rf_tx_timed(khz, apc, secs);                   /* keys, holds, AUTO un-keys (safe on disconnect) */
        puts_(how == 0 ? "TX auto-off (timeout), RX on\n" : how == 1 ? "TX stopped (aborted), RX on\n"
                       : "TX ENDED EARLY (interlock / refused key), RX on\n");
    } else if (streq(s,"rx") || streq(s,"off")){
        { hw_target ht = { .dir=HW_RX }; hw_apply(&ht); } puts_("TX off, PA off, RX on\n");  /* un-key via the owner */
    } else if (streq(s,"rxwatchstat")){
        rf_rxwatch_report();            /* Note: was DESCRIBED in the commit + comments but never wired —
                                         * the command fell through to `usage:`. Latching the result
                                         * is worthless if nothing can read it back. */
    } else if (streq(s,"rxwatch")){
        int ok=1; uint32_t secs = (argc>2)?parse_dec(argv[2],0):0u; if(!secs||secs>60u) secs=20u; (void)ok;
        rf_rxwatch(secs);
    } else if (streq(s,"freq") && argc>2){
        /* freq in DECIMAL kHz (e.g. `rf freq 439000`). Full stock retune: band 0x05 -> 0x29/0x2A -> reg 0x30
         * enable pulse -> poll PLL lock (0x0D[15]). Run `rf init` (or `rf full`) first so the PLL can lock. */
        uint32_t khz=parse_dec(argv[2],0);
        if(!khz){ puts_("usage: rf freq <kHz decimal>\n"); return; }
        int lk = radio_set_channel_khz(khz, 1);   /* the ONE channel setter (menu Frequency, knob, boot); tunes now */
        if(lk < 0) return;                         /* refused mid-pairing (it said so) — not "tuned" */
        puts_("tuned "); putdec(khz); puts_(" kHz (band05="); puthex(rf_band05(khz),4);
        puts_(") -> PLL "); puts_(lk?"LOCKED\n":"unlock (run `rf init` first, or try `rf w 0x05 ..`)\n");
    } else {
        puts_("usage: rf id|r|w|wv|validate|rxwatch|freq|lock|init|full|trim|dac1|cal|pwr|sql|regs|mic|apccap|tx\n");
    }
}


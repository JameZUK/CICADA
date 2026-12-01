/* beep.inc.c — the beep engine: the stock firmware's MCU tone hardware (TIMER3 PWM on PB9, TIMER4 sample clock).
 *
 * Interface: beep_hw_init() at boot (from rf_init_main), beep_play() / beep_stop() / beep_done() from thread context
 * (tones.inc.c), and TIMER4_IRQHandler, the sample clock.
 *
 * The stock key beep never goes through the SCT baseband: a capture of the stock firmware beeping on key presses
 * shows zero HPI-TX field 0x1f writes at its lowest-level SCT byte writer, so nothing routes around it. Stock's
 * sound path (D878):
 *   * a sound id is posted to a task, which drives PA7 low, turns the generator off, picks the (Hz, duration)
 *     sequence, puts PB9 in alternate-function mode (cfg 0x18030200) and plays; the audio gate (PA7) then opens;
 *   * per note: TIMER4 (0x40000C00) PSC 9 / ARR 750000/Hz - 1 / enable, TIMER3 (0x40000800) enable; at the end
 *     CH3CV (0x40000840) = 0, PB9 back to analog (cfg 0x30200), both timers off;
 *   * the TIMER4 IRQ (vector 66), with a sound playing: index += 2 (wrap 32), duty = table[idx] (a 0..180 raised
 *     cosine) scaled by the volume level, written to TIMER3 CH3CV;
 *   * TIMER3 boot set-up: PSC 0, ARR 0xFF (469 kHz carrier at 120 MHz), CH3 compare mode 0x7 (PWM1) + compare
 *     shadow, output enabled active-high, ARR shadow, CV 0, update forced, counter off.
 *
 * Stock, exactly: the two timers and their roles, TIMER3's set-up, TIMER4's 12 MHz clock (PSC 9), PB9
 * alternate-function only while sounding and analog otherwise, the PA7 gate (opened by tones.inc.c through
 * stock_indicator_update), and the amplitude law (beep_synth.inc.c). CICADA's own: the sample content and a fixed
 * 20 kHz rate (beep_synth.inc.c — a C64-style voice). Checked by check_local_tone.py.
 *
 * Warning: PB9's pin mode is switched only from thread context (beep_play / beep_stop), never in the ISR: GPIOB_CTL1
 * is a read-modify-write register it shares with the LCD control lines, and two RMWs must not interleave.
 * Note: PB9 is not a TX-bias PWM — it is analog through every stock key-down.
 */
#define BEEP_T3              0x40000800u     /* TIMER3: the PWM carrier, CH3 -> PB9          */
#define BEEP_T4              0x40000C00u     /* TIMER4: the sample clock (update interrupt)  */
#define BEEP_TIM_CTL0(b)     REG((b) + 0x00u)
#define BEEP_TIM_DMAINTEN(b) REG((b) + 0x0Cu)
#define BEEP_TIM_INTF(b)     REG((b) + 0x10u)
#define BEEP_TIM_SWEVG(b)    REG((b) + 0x14u)
#define BEEP_TIM_CHCTL1(b)   REG((b) + 0x1Cu)
#define BEEP_TIM_CHCTL2(b)   REG((b) + 0x20u)
#define BEEP_TIM_CNT(b)      REG((b) + 0x24u)
#define BEEP_TIM_PSC(b)      REG((b) + 0x28u)
#define BEEP_TIM_CAR(b)      REG((b) + 0x2Cu)
#define BEEP_TIM_CH3CV(b)    REG((b) + 0x40u)
#define BEEP_GPIOB_CTL1      REG(0x40010C04u)  /* PB8..PB15 mode nibbles; PB9 = bits 7:4 */
#define BEEP_PB9_AF_PP       0xBu              /* stock's play mode: alternate push-pull, 50 MHz */
#define BEEP_PB9_ANALOG      0x0u              /* stock's idle mode: analog input                 */
#define BEEP_T4_IRQ          50u               /* TIMER4 global interrupt                          */
#define BEEP_T4_ARR          ((12000000u / BEEP_FS) - 1u)   /* 12 MHz / 20 kHz - 1 = 599 */
_Static_assert(12000000u % BEEP_FS == 0u, "BEEP_FS must divide TIMER4's 12 MHz clock exactly");

static beep_state_t g_beep = { .done = 1 };
static volatile uint32_t g_beep_isr = 0;       /* samples produced — proves the interrupt runs     */
static uint32_t g_beep_plays = 0;              /* tunes started                                     */
/* The unplugged instrument. Bench readings are taken with USB connected (the console needs it), but listening is
 * done unplugged, and usb_audio_route() changes pins on unplug. So the ISR snapshots the whole pin + TIMER3 state
 * 5 ms into the first note of every tune (BEEP_SNAP_AT samples) — register reads only, once per tune — and `tone`
 * prints the last one after USB is reconnected. [p][0..2] = CRL, CRH, ODR of ports A..E; t3[] = CTL0, CH3CV, CNT. */
/* Stock's lead-in and tail. A stock key beep is: a 148 ms rest with PB9 already on the PWM and PA7 opening during
 * it, three 100 ms notes, a 50 ms rest, end. The rest is not decoration — it is the time the speaker path takes to
 * come up after the gate opens. Without it a short tune is over before the amp is live: 12 ms and 50 ms key clicks
 * are not heard, while an 820 ms jingle is. One place, every tune (beep_play). */
#define BEEP_LEAD_MS 150u
#define BEEP_TAIL_MS 50u
#define BEEP_SNAP_AT ((BEEP_LEAD_MS + 5u) * (BEEP_FS / 1000u))   /* 5 ms into the first note */
static volatile uint32_t g_beep_snap[5][3];
static volatile uint32_t g_beep_snap_t3[3];
static volatile uint32_t g_beep_snap_seq = 0, g_beep_snap_n = 0;   /* tune number snapped / samples into it */
static uint32_t g_beep_tune_isr0 = 0;
static volatile uint8_t g_usb_present_last = 0xFFu;   /* last USB presence seen by usb_present_changed (main.c); 0xFF = never */

static void beep_pb9_mode(uint32_t nib)
{
    uint32_t pm = mon_irq_save();                                  /* GPIOB CRH is shared (PB8 NAND CS, PB14/15) */
    BEEP_GPIOB_CTL1 = (BEEP_GPIOB_CTL1 & ~(0xFu << 4)) | (nib << 4);
    mon_irq_restore(pm);
}

/* Boot: stock's TIMER3 set-up + TIMER4 as the sample clock. Leaves both timers stopped and PB9 analog. Called from
 * rf_init_main(). Idempotent. */
static void beep_hw_init(void)
{
    RCU_APB1EN |= (1u << 2) | (1u << 3);                         /* TIMER3EN, TIMER4EN */
    beep_pb9_mode(BEEP_PB9_ANALOG);
    BEEP_TIM_CTL0(BEEP_T3)    = 0;                                /* counter off while configuring */
    BEEP_TIM_PSC(BEEP_T3)     = 0;
    BEEP_TIM_CAR(BEEP_T3)     = 0xFFu;
    BEEP_TIM_CHCTL1(BEEP_T3)  = (BEEP_TIM_CHCTL1(BEEP_T3) & 0x00FFu) | 0x7800u;   /* CH3: PWM1 (111) + COMSEN */
    BEEP_TIM_CHCTL2(BEEP_T3)  = (BEEP_TIM_CHCTL2(BEEP_T3) & ~(0x3u << 12)) | (0x1u << 12); /* CH3EN, active-high */
    BEEP_TIM_CH3CV(BEEP_T3)   = 0;
    BEEP_TIM_DMAINTEN(BEEP_T3) &= ~0x0100u;                       /* stock clears bit 8 */
    BEEP_TIM_CTL0(BEEP_T3)    = 0x0080u;                          /* ARSE, counter off */
    BEEP_TIM_SWEVG(BEEP_T3)   = 1u;                               /* load PSC/CAR/CV shadows */

    BEEP_TIM_CTL0(BEEP_T4)    = 0;
    BEEP_TIM_PSC(BEEP_T4)     = 9u;                               /* 120 MHz / 10 = 12 MHz (stock) */
    BEEP_TIM_CAR(BEEP_T4)     = BEEP_T4_ARR;
    BEEP_TIM_SWEVG(BEEP_T4)   = 1u;
    BEEP_TIM_INTF(BEEP_T4)    = 0;                                /* the forced update set UPIF */
    BEEP_TIM_DMAINTEN(BEEP_T4) = 0x0001u;                         /* UPIE */
    *(volatile uint8_t *)(0xE000E400u + BEEP_T4_IRQ) = 0xC0u;     /* low priority: never ahead of the slot gate */
    NVIC_ISER1 = (1u << (BEEP_T4_IRQ - 32u));
    g_beep.done = 1;
}

/* Thread context: stop sounding NOW and return PB9 to analog (stock's end-of-sound state). */
static void beep_stop(void)
{
    BEEP_TIM_CTL0(BEEP_T4) &= ~1u;
    BEEP_TIM_CH3CV(BEEP_T3) = 0;
    BEEP_TIM_CTL0(BEEP_T3) &= ~1u;
    g_beep.done = 1;
    beep_pb9_mode(BEEP_PB9_ANALOG);
}

/* Thread context: play a tune. amp from the volume level (stock's law). Replaces anything playing. */
static void beep_play(const tone_step_t *seq, uint8_t n, uint8_t level)
{
    BEEP_TIM_CTL0(BEEP_T4) &= ~1u;                                /* the ISR must not see a half-built state: */
    REG(0xE000E184u) = (1u << (BEEP_T4_IRQ - 32u));               /* mask it (NVIC ICER1) and drop a pending */
    REG(0xE000E284u) = (1u << (BEEP_T4_IRQ - 32u));               /* update (ICPR1) that stopping cannot stop */
    beep_synth_start(&g_beep, seq, n, beep_amp_for_level(level));
    beep_synth_pad(&g_beep, BEEP_LEAD_MS, BEEP_TAIL_MS);              /* stock's settle rest + tail */
    NVIC_ISER1 = (1u << (BEEP_T4_IRQ - 32u));
    if (g_beep.done) { beep_stop(); return; }
    g_beep_plays++;
    g_beep_tune_isr0 = g_beep_isr;
    BEEP_TIM_CH3CV(BEEP_T3) = 0;
    BEEP_TIM_CTL0(BEEP_T3) |= 1u;
    beep_pb9_mode(BEEP_PB9_AF_PP);
    BEEP_TIM_CNT(BEEP_T4) = 0;
    BEEP_TIM_INTF(BEEP_T4) = 0;
    BEEP_TIM_CTL0(BEEP_T4) |= 1u;
}

static int beep_done(void) { return g_beep.done != 0; }

/* The sample clock. Registers only — no pin modes, no prints (see the header). */
void TIMER4_IRQHandler(void)
{
    BEEP_TIM_INTF(BEEP_T4) = 0;
    g_beep_isr++;
    BEEP_TIM_CH3CV(BEEP_T3) = beep_synth_tick(&g_beep);
    if (g_beep_isr - g_beep_tune_isr0 == BEEP_SNAP_AT) {           /* one snapshot per tune, 5 ms into its first note */
        for (uint32_t p = 0; p < 5u; p++) {
            uint32_t b = GPIO_BASE(p);
            g_beep_snap[p][0] = REG(b + 0x00u); g_beep_snap[p][1] = REG(b + 0x04u); g_beep_snap[p][2] = REG(b + 0x0Cu);
        }
        g_beep_snap_t3[0] = BEEP_TIM_CTL0(BEEP_T3); g_beep_snap_t3[1] = BEEP_TIM_CH3CV(BEEP_T3); g_beep_snap_t3[2] = BEEP_TIM_CNT(BEEP_T3);
        g_beep_snap_n = BEEP_SNAP_AT; g_beep_snap_seq = g_beep_plays;
    }
    if (g_beep.done) { BEEP_TIM_CTL0(BEEP_T4) &= ~1u; BEEP_TIM_CH3CV(BEEP_T3) = 0; }
}

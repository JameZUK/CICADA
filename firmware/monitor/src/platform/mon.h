/* ============================================================================
 *  mon.h — shared foundation for the D868/D878 monitor firmware.
 *
 *  The bare-metal substrate every peripheral module needs: the raw MMIO accessor,
 *  the RCU clock-enable + GPIO register map (STM32F1/GD32F1 layout), and the named
 *  RF/audio control-pin HAL (single source of truth for the safety-critical pins).
 *
 *  Everything here is header-only (macros + `static inline`), so including it from
 *  several translation units is safe; unused helpers are dropped by --gc-sections.
 *  Also here: the one clock constant set (CPU_HCLK_HZ and what derives from it), the
 *  DWT deadline helpers every device wait uses, the named critical section, the one
 *  soft reset, and the lists of pins a probe tool must never reconfigure or drive.
 *  Note: usb_cdc.c must not include this header (it defines its own REG/RCU macros).
 * ========================================================================== */
#ifndef MON_H
#define MON_H
#include <stdint.h>
#include <stddef.h>
/* the end of the flashed image (gd32f303_app.ld _eflash_image): the top of code, so nothing may erase at or below it */
extern const uint8_t _eflash_image[];

#include "monline.h"   /* MON_LINE / MON_FILE: what a caller tag records */

/* Raw 32-bit MMIO accessor. `REG(addr) = val` / `x = REG(addr)`. */
#define REG(a) (*(volatile uint32_t *)(a))

/* NVIC set-enable. ISER0 is IRQ 0-31, ISER1 is IRQ 32-63.
 * ISER1 lives here because two units need it: gps_nmea.inc.c (USART1, IRQ 38) and bt.inc.c (UART3, IRQ 52).
 * One definition removes any include-order dependency (the macro-collision class check_macro_collisions.py
 * guards). NVIC_ISER0 lives in rf.inc.c, its only user. */
#ifndef NVIC_ISER1
#define NVIC_ISER1 REG(0xE000E104u)
#endif

/* ---- RCU (reset & clock unit) ---- */
#define RCU_APB2EN  REG(0x40021018u)   /* AFIOEN0 IOPAEN2 IOPBEN3 IOPCEN4 IOPDEN5 IOPEEN6 USART0EN14 */
#define RCU_APB1EN  REG(0x4002101Cu)   /* USART1EN17 USART2EN18 */
#define RCU_CTL     REG(0x40021000u)
#define RCU_CFG0    REG(0x40021004u)
#define AFIO_PCF0   REG(0x40010004u)

/* ---- CPU / SysTick / DWT timing: the single source of truth for the clock ----------
 * HCLK is 120 MHz, read from hardware (`rcu`): RCU_CFG0=0x00a1c40a -> SWS=PLL, PLLMF=8 (x10 -> SYSCLK
 * 120 MHz), and HPRE[7:4]=0 = AHB divide-by-1 (system_gd32f303.c never sets HPRE; reset = div1) -> HCLK =
 * SYSCLK = 120 MHz. Corroboration: PB9 TIM4 PWM constants are tuned for a 120 MHz timer clock (ARR=427 ->
 * the required 281 kHz; the PA-bias rail pumps); USB = 120/2.5 = 48; APB1 = /2 = 60.
 * Trap: a delay that also polls USB each ms (rf_msdelay) hides a wrong clock constant, because the poll
 * pads every ms; a pure-DWT/SysTick wait does not. Measure the clock with a pure wait, never with
 * rf_msdelay (a 60 MHz constant made every pure-DWT hold run 2x fast: a requested 10 s hold keyed 5 s).
 * Use CPU_HCLK_HZ for per-second math, SYSTICK_1MS for any SysTick RVR, CYCLES_PER_MS for DWT waits.
 * Note: u32 ceiling: secs*1000*CYCLES_PER_MS overflows above ~35 s. */
#define CPU_HCLK_HZ   120000000u  /* AHB clock feeding SysTick + DWT CYCCNT (Hz), verified on hardware (HPRE=/1) */
#define CYCLES_PER_MS (CPU_HCLK_HZ / 1000u)   /* 120000: DWT CYCCNT counts per 1 ms */
#define SYSTICK_1MS   (CYCLES_PER_MS - 1u)    /* 119999: SysTick RVR for a 1 ms tick (CLKSOURCE=HCLK) */
#define CYC_PER_US    (CYCLES_PER_MS / 1000u)  /* 120: DWT ticks per microsecond. Here, not in a later
                                               * unit, so every unit can use the one spelling.
                                               * Derived from CPU_HCLK_HZ like every other timing. */

/* ---- ARMv7-M SysTick (single source of truth for the 0xE000E01x magic addresses) ----
 * Used by the REPL 1 ms time base (main.c), the TX-hold loops (rf.inc.c, voice.inc.c),
 * the RTOS tick (kernel.inc.c), and the DFU tick-park (dfu.inc.c). CSR bit layout:
 * bit0=ENABLE, bit1=TICKINT, bit2=CLKSOURCE(1=HCLK), bit16=COUNTFLAG(=1 each wrap, polled). */
#define SYSTICK_CTRL  REG(0xE000E010u)
#define SYSTICK_LOAD  REG(0xE000E014u)
#define SYSTICK_VAL   REG(0xE000E018u)
#define SYSTICK_COUNTFLAG (1u<<16)
/* SYSTICK_CTRL bit fields (used as `k_started ? ENABLE|TICKINT|CLKSOURCE : ENABLE|CLKSOURCE`):
 * ENABLE(1) starts the counter; TICKINT(2) raises the IRQ each wrap (kept ON when the RTOS
 * kernel is live so its tick survives; OFF for polled/busy-wait use); CLKSOURCE(4) = HCLK. */
#define SYSTICK_ENABLE     (1u<<0)
#define SYSTICK_TICKINT    (1u<<1)
#define SYSTICK_CLKSOURCE  (1u<<2)
#define SYSTICK_CSR_RUN    (SYSTICK_ENABLE|SYSTICK_TICKINT|SYSTICK_CLKSOURCE)  /* 7 — kernel tick */
#define SYSTICK_CSR_POLL   (SYSTICK_ENABLE|SYSTICK_CLKSOURCE)                  /* 5 — polled COUNTFLAG */

/* ---- DWT cycle counter (the accurate delay substrate for rf_msdelay and every deadline) ----
 * TRCENA (DEMCR bit24) gates the whole DWT block; CYCCNTENA (DWT_CTRL bit0) starts the
 * free-running 32-bit cycle counter that rf_msdelay busy-waits on. Defined once here. */
#define DWT_DEMCR     REG(0xE000EDFCu)
#define DWT_CTRL      REG(0xE0001000u)
#define DWT_CYCCNT    REG(0xE0001004u)
#define DEMCR_TRCENA     (1u<<24)
#define DWT_CYCCNTENA   (1u)

/* The one soft reset. SCB AIRCR = VECTKEY(0x05FA)|SYSRESETREQ: a soft system reset that re-enters this app;
 * the bootloader is untouched and .noinit + the saved codeplug/config survive. One inline so the magic
 * vectkey lives in a single place across the four callers that reset (dfu install, `reset`/`reboot`, the
 * kernel stall supervisor, the fault handler). Each caller does its own pre-reset work (drain to host,
 * PA-off) before calling this; it never returns. */
/* always_inline: ramfunc_dfu_install() ends with this after overwriting the app (ramfunccheck). */
static inline __attribute__((always_inline)) void mcu_soft_reset(void){ REG(0xE000ED0Cu) = 0x05FA0004u; for(;;){} }

/* ---- Boot / USB wait timeouts, in real, clock-independent ms ----
 * usb_poll_delay_ms() is the clock-accurate "flush the message to the host" wait (it pumps USB the whole
 * time, unlike rf_msdelay which is g_io_usb-gated for early boot). DWT_CYCCNT-based. */
/* Real-time deadlines, one shape. A device wait whose budget is an iteration count lasts however long each
 * pass happens to take (code layout, -O level). Every device wait is a deadline on DWT_CYCCNT (CPU cycles at
 * HCLK = CPU_HCLK_HZ). Two limits:
 *   - CYCCNT wraps at 2^32 cycles = 35.79 s at 120 MHz; a single deadline must be shorter than that.
 *   - it counts HCLK, so before the PLL is up (system_gd32f303.c) a "ms" here is 15x too long —
 *     nothing before SystemInit's clock switch may use these.
 * check_wait_budgets.py invariant 4 fails the build on a new count-bounded device poll. */
static inline void dwt_on(void){ DWT_DEMCR |= DEMCR_TRCENA; DWT_CTRL |= DWT_CYCCNTENA; }
#define DWT_US(us)  ((uint32_t)(us) * (CYCLES_PER_MS / 1000u))
static inline int dwt_passed(uint32_t t0, uint32_t cyc){ return (uint32_t)(DWT_CYCCNT - t0) >= cyc; }
static inline void dwt_delay_us(uint32_t us){ dwt_on(); uint32_t t0 = DWT_CYCCNT; while(!dwt_passed(t0, DWT_US(us))){ } }

#define USB_ENUM_TIMEOUT_MS   2000u   /* max wait for USB CDC to enumerate at boot (breaks early on configured) */
#define USB_FLUSH_MS           200u   /* "drain the puts_ message to the host" before a long op / kernel_go */
static inline void usb_poll_delay_ms(uint32_t ms){
    DWT_DEMCR |= DEMCR_TRCENA; DWT_CTRL |= DWT_CYCCNTENA;      /* idempotent: ensure the cycle counter is running */
    uint32_t s = DWT_CYCCNT;
    while((uint32_t)(DWT_CYCCNT - s) < ms * CYCLES_PER_MS) usb_cdc_poll();
}

/* ---- GPIO (STM32F1/GD32F1 style: CRL/CRH/IDR/ODR/BSRR/BRR) ---- */
#define GPIO_BASE(p)  (0x40010800u + (uint32_t)(p) * 0x400u)  /* p:0=A..6=G */
#define GPIO_CRL(b)   REG((b) + 0x00u)
#define GPIO_CRH(b)   REG((b) + 0x04u)
#define GPIO_IDR(b)   REG((b) + 0x08u)
#define GPIO_ODR(b)   REG((b) + 0x0Cu)
#define GPIO_BSRR(b)  REG((b) + 0x10u)
#define GPIO_BRR(b)   REG((b) + 0x14u)
/* CRL/CRH 4-bit configs (MODE50MHz=0b11): */
#define CFG_OUT_PP    0x3u   /* general purpose output push-pull */
#define CFG_AF_PP     0xBu   /* alternate-function push-pull (UART TX) */
#define CFG_IN_PU     0x8u   /* input with pull-up/down (set ODR=1 for pull-up) */

/* Named critical section. The HPI byte strobes must not be preempted: a tick landing mid-strobe stretches
 * nWR or moves the data setup relative to the latch edge, and that corrupts the byte the SCT latches.
 * One definition, used everywhere: on target it is `mrs/msr primask` asm (static inline); under
 * MON_HOST_BUILD it is a no-op, which is what lets wirehost.c run the shipped sct.inc.c on the host.
 * Note: do not simplify these to bare cpsid/cpsie: the save/restore form is required because these
 *   sections nest inside callers that may already have IRQs masked. */
#if defined(MON_HOST_BUILD)
static inline uint32_t mon_irq_save(void){ return 0u; }
static inline void     mon_irq_restore(uint32_t pm){ (void)pm; }
static inline void     mon_nop(void){ }
#else
static inline uint32_t mon_irq_save(void){
    uint32_t pm; __asm__ volatile("mrs %0, primask\n\tcpsid i" : "=r"(pm) :: "memory"); return pm; }
static inline void     mon_irq_restore(uint32_t pm){
    __asm__ volatile("msr primask, %0" :: "r"(pm) : "memory"); }
static inline void     mon_nop(void){ __asm__ volatile("nop"); }
#endif

/* the clock enable and the pin-mode nibble are read-modify-writes of registers several threads share (GPIOA CRL: PA7
 * audio gate from the GUI's FM view and the service thread's squelch; GPIOB CRL: the AT1846S SDA flip). Steady state
 * writes nothing (the bits are already right); a change is written with interrupts masked, the cfg_out shape. Checked by
 * check_gpio_rmw.py rule 3. */
static inline void rcu_gpio_on(uint32_t port) {
    uint32_t m = (1u << (2u + port)) | 1u /*AFIOEN*/;
    if ((RCU_APB2EN & m) != m) { uint32_t pm = mon_irq_save(); RCU_APB2EN |= m; mon_irq_restore(pm); }
}

static inline void gpio_cfg(uint32_t port, uint32_t pin, uint32_t cfg4)
{
    rcu_gpio_on(port);
    uint32_t b = GPIO_BASE(port);
    volatile uint32_t *cr = (pin < 8u) ? &GPIO_CRL(b) : &GPIO_CRH(b);
    uint32_t s = (pin & 7u) * 4u;
    if (((*cr >> s) & 0xFu) != cfg4) { uint32_t pm = mon_irq_save(); *cr = (*cr & ~(0xFu << s)) | (cfg4 << s); mon_irq_restore(pm); }
}
static inline void gpio_write(uint32_t port, uint32_t pin, int on)
{ GPIO_BSRR(GPIO_BASE(port)) = on ? (1u << pin) : (1u << (pin + 16u)); }
static inline int gpio_read(uint32_t port, uint32_t pin)
{ return (GPIO_IDR(GPIO_BASE(port)) >> pin) & 1u; }
/* set (BSRR) / clear (BRR) a pin using the separate BRR register, as stock's set/clear helpers do (not
 * the BSRR high-half), so emitted bus writes match. */
static inline void gpio_set(uint32_t port, uint32_t pin){ GPIO_BSRR(GPIO_BASE(port)) = (1u<<pin); }
static inline void gpio_clr(uint32_t port, uint32_t pin){ GPIO_BRR(GPIO_BASE(port))  = (1u<<pin); }

/* ================= Named RF/audio control-pin drives ==============================
 * Single source of truth for the safety-critical control pins. Ports: A=0, C=2, E=4.
 * Polarities verified against the stock firmware and on hardware.
 *   pin_rf_power   PA8 + PC6  HIGH = SCT/RF power+enable straps ON
 *   pin_pc4_rx_frontend  PC4  LOW = RX front-end/LNA ON, HIGH = RX-off (TX)
 *   PD0 (input)          PD0  SCT3258 PIO3 = RF_TIMING, the DMR slot clock: 50%-duty, 30 ms high
 *                        (this radio's slot, RF on) / 30 ms low (other slot, RF off). Stock arms EXTI
 *                        line 0 on it and gates APC+PE6+PC4 from it every slot (see g_dmr_slotgate in
 *                        voice.inc.c). Note: not an accessory PTT (measured).
 *   pin_pe6_antenna      PE6  HIGH = antenna->TX, LOW = antenna->RX
 *   pin_pe5_ext_pa       PE5  HIGH = external LDMOS PA enable, TX only. Stock's TX key sets PE5+PE6 HIGH
 *                        + DAC0 APC bias. Warning: stock keeps PE5 LOW during RX audio (measured on the
 *                        stock firmware with speaker audio playing: GPIOE ODR = 0x800b = PE3 HIGH / PE4,PE5
 *                        LOW). So audio-on is PE3 only; driving PE5 HIGH for RX audio would assert the
 *                        PA-enable pin stock never touches for audio.
 *   pin_pe3_amp          PE3  HIGH = audio amp / speaker route ON  (the real RX-audio switch)
 *   pin_pe2_usb          PE2  HIGH = USB D+ soft-connect (pull-up) ON, LOW = USB disconnect
 *   pin_pa7_audio        PA7  HIGH = audio output master enable ON, LOW = mute (as stock; not a TX LED)
 *   pin_pe0_led          PE0  HIGH = green RX LED on, LOW = off (pure indicator) */
/* One instrument. These are the stock capture record types, emitted into the same 40-byte ring, on the
 * same DWT clock, with the same tag encoding as the stock capture patch, so a dump from either firmware
 * decodes through iocap_decode and a diff is a set operation. Declared here (not static) for the same
 * reason evt_trace_pa is: mon.h's inline pin helpers are the only complete list of the safety-critical
 * GPIO writers, and they are expanded long before rf.inc.c defines the ring. Hooking the named pins
 * rather than gpio_set/gpio_clr is deliberate and matches stock, which whitelists six pins: the raw
 * helpers also carry LCD and keypad traffic, which would evict the records that matter. */
void iocap_gpio(uint32_t base, uint32_t mask, int set);
void iocap_gpio_snapshot(void);        /* 0x85: CRL/CRH/IDR/ODR for every port, one record each */
void iocap_analog(void);               /* 0x87: DAC0 (PA APC), DAC1 (bias set-point), varactor PWM */
void iocap_pa_edge(int on);            /* 0x8D: the RF anchor: the PE5 PA key edge */
/* The ring is 5,720 B = 0.19-0.30 s at stock's measured record rates, while a call is 8 s. Buffering a call
 * would need 160 KB on a 96 KB part, so streaming is the only way to capture a whole call. Drained from the
 * same two keepalive points evt_drain uses: never from an emitter, never from an ISR (draining from a 1 kHz
 * timer handler produces tens of thousands of decoder resyncs). */
void iocap_drain(void);

/* the RFIC power rails (PA8 + PC6), called from boot and from `rf poweron`, not from the TX path. Recorded
 * like every other named helper: "not in the hot path" is no reason to leave a pin write out of the capture. */
static inline void pin_rf_power(int on){
    if(on){gpio_set(0,8);gpio_set(2,6);} else {gpio_clr(0,8);gpio_clr(2,6);}
    iocap_gpio(0x40010800u,1u<<8,on); iocap_gpio(0x40011000u,1u<<6,on);
}
/* The one list of pins a probe tool must not reconfigure. `keymon` / `keys map` turn candidate pins into pulled-up
 * inputs and `ledscan` drives them; a live control line in their lists would, for example, pull PE5 (the external-PA
 * enable) high and leave it an input for the session (rf_tx_gpio_init is cached), re-configure the RF/SCT rails
 * PA8/PC6 or the NAND CS PB8, or walk USB D-/D+ and the SCT reset.
 * pin_ctl_owned(): an output / bus this firmware owns: never an input-probe or drive target.
 * pin_probe_drive_forbidden(): additionally inputs another device drives or that power the radio down if driven. */
static inline int pin_ctl_owned(int port, int pin){
    switch(port){
    case 0: return pin==1 || (pin>=4 && pin<=8) || pin==11 || pin==12;                  /* BT power (PA1, bt_pwr), DAC0 APC, DAC1 bias (PA5), varactor PWM, audio, RF rail, USB */
    case 1: return pin>=3 && pin<=8;                                                    /* AT1846S bus, UART0/I2C, NAND CS */
    case 2: return pin==3 || pin==4 || pin==6 || pin==7;                                /* power hold, RX front end, RF rail, PC7 SCT strap */
    case 3: return pin>=1;                                                              /* PD1/PD7 SCT straps (sct_reset_stock), SCT HPI: CS/nWR/nRD/RDY, reset, D0-D7 */
    case 4: return pin==0 || (pin>=2 && pin<=6);                                        /* RX LED, USB D+, amps/LED, PA enable, T/R */
    default: return 0;
    }
}
/* pins with a live consumer whose set-up is cached (configured once, behind a latch): a probe that re-configures or
 * drives one breaks that subsystem until a reboot, because nothing re-asserts it.
 *   PA2/PA3 GPS USART1 · PA15 NAND MISO, PB14/PB15 NAND CLK/MOSI (fl_ensure, g_fl_ready) · PB1/PB2/PC5 keypad rows
 *   (km_hw_init, g_km_init) · PC8/PC9 channel encoder (EXTI 8/9, channels.inc.c) · PC10/PC11 BT UART3 · PC12 the SCT
 *   handshake line ("must be input, not driven", main.c) · PE7-PE14 LCD bus = keypad columns · PB10-PB13 the LCD's
 *   DC/RST/CS/WR (st7735 gpio_out, lcd_init only: RST left low = a dead screen until reboot). */
static inline int pin_cached_init(int port, int pin){
    switch(port){
    case 0: return pin==2 || pin==3 || pin==15;
    case 1: return pin==1 || pin==2 || (pin>=10 && pin<=15);
    case 2: return pin==5 || (pin>=8 && pin<=12);
    case 4: return pin>=7 && pin<=14;
    default: return 0;
    }
}
/* not to be re-configured by a probe (an input probe / `gpio i` / the button-discovery scans): read IDR as-is instead */
static inline int pin_no_reconfig(int port, int pin){ return pin_ctl_owned(port, pin) || pin_cached_init(port, pin); }
static inline int pin_probe_drive_forbidden(int port, int pin){
    return pin_no_reconfig(port, pin) || (port==0 && (pin==0 || pin==13 || pin==14))   /* + power key, SWD (PA14 = SIDE2: read, never drive) */
        || (port==3 && pin==0);                                                         /* + SCT slot clock */
}
static inline void pin_pc4_rx_frontend(int on){ if(on) gpio_clr(2,4); else gpio_set(2,4); iocap_gpio(0x40011000u,1u<<4,!on); }
static inline void pin_pe6_antenna(int tx){ if(tx) gpio_set(4,6); else gpio_clr(4,6); iocap_gpio(0x40011800u,1u<<6,tx); }
/* The RF anchor. This edge is the one event visible in both timebases: the MCU stamps its DWT tick here,
 * and an IQ capture shows the carrier rise/fall. Two edges (key and un-key) give the offset and the rate
 * ratio between the MCU and the SDR crystals; without them an RF observation cannot be placed in firmware
 * time. evt_trace_pa() is defined in io.inc.c. */
void evt_trace_pa(int on);
           /* 0x8D: the RF anchor: the PA key edge */
static inline void pin_pe5_ext_pa(int on){ if(on) gpio_set(4,5); else gpio_clr(4,5); iocap_gpio(0x40011800u,1u<<5,on); evt_trace_pa(on); }
/* Note: evt_trace_pa after the pin, not before. It snapshots all GPIO ports; called first it would capture
 * the state with PE5 still low (the configuration going into the key rather than the keyed state), which
 * reads as "the PA enable is off during TX". */
static inline void pin_pe3_amp(int on){ if(on) gpio_set(4,3); else gpio_clr(4,3); iocap_gpio(0x40011800u,1u<<3,on); }
/* PE4: the second audio-output enable (see g_amp_on_pins). A named helper for the same reason all the
 * others have one: a pin driven through raw gpio_set/gpio_clr is invisible to the capture. */
static inline void pin_pe4_amp2(int on){ if(on) gpio_set(4,4); else gpio_clr(4,4); iocap_gpio(0x40011800u,1u<<4,on); }
static inline void pin_pe2_usb(int on){ if(on) gpio_set(4,2); else gpio_clr(4,2); iocap_gpio(0x40011800u,1u<<2,on); }
/* PA7/PE0 are gpio_cfg'd on every call: rf_tx_gpio_init covers only PC4+PE3-6, so the first TX before any
 * RX/audio path would otherwise BSRR/BRR an unconfigured (input) pin. */
static inline void pin_pa7_audio(int on){ gpio_cfg(0,7,CFG_OUT_PP); if(on) gpio_set(0,7); else gpio_clr(0,7); iocap_gpio(0x40010800u,1u<<7,on); }
/* Readers for the audio gate, so "is the audio path open?" is a measurement. PA7 corresponds to audibility
 * (measured: audio tracks PA7 exactly; PA7 low = silent even with PE3/4/5 high), so reading its ODR bit is
 * the instrumented stand-in for an ear test (the codec's own P1/R0x10 readback is a stub).
 * They live here, beside their writers, so no unit open-codes its own copy: a reader that disagrees with its
 * writer about which bit it is would produce confident, wrong evidence. */
static inline int pin_pa7_audio_get(void){ return (int)((GPIO_ODR(GPIO_BASE(0)) >> 7) & 1u); }
static inline int pin_pe3_amp_get(void){   return (int)((GPIO_ODR(GPIO_BASE(4)) >> 3) & 1u); }
static inline int pin_pe4_amp2_get(void){  return (int)((GPIO_ODR(GPIO_BASE(4)) >> 4) & 1u); }
/* the rest of the amp-gate readback: PE0 (RX LED / audio enable) and PC4 (RX front-end, LOW=on). The
 * audio-gate instrument (`dmr2 walkone`) reads all five so the settled amp state after a re-arm is a
 * measurement, not an inference. Same GPIO_ODR read as the three above. */
static inline int pin_pe0_led_get(void){   return (int)((GPIO_ODR(GPIO_BASE(4)) >> 0) & 1u); }
static inline int pin_pc4_rx_frontend_get(void){ return (int)((GPIO_ODR(GPIO_BASE(2)) >> 4) & 1u); }
/* The PA-key truth. PE5 = external-PA enable: high iff the PA is really keyed. This is what
 * pa_supervisor_tick and paproof read as ground truth; a named getter so "am I actually transmitting?" is
 * the pin, not the g_tx_active intent flag that the ISR/fault force-off paths can strand at 1. Used by the
 * service-loop keyed-flag reconciler (rtos.inc.c). */
static inline int pin_pe5_pa_get(void){    return (int)((GPIO_ODR(GPIO_BASE(4)) >> 5) & 1u); }
static inline void pin_pe0_led(int on){ gpio_cfg(4,0,CFG_OUT_PP); if(on) gpio_set(4,0); else gpio_clr(4,0); iocap_gpio(0x40011800u,1u<<0,on); }


#endif /* MON_H */

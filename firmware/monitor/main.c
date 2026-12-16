/* ============================================================================
 *  D868/D878 interactive hardware monitor (GD32F303VGT6, custom app @0x08004000)
 *
 *  The CICADA firmware's main unit: the console REPL (peek/poke memory and registers,
 *  GPIO, RF, SCT, crypto, hop), the front-panel PTT poll, the fault landing pads, and
 *  boot. It is a single translation unit: every *.inc.c module is #included below in a
 *  fixed order, so they share static globals and functions. The order is load-bearing:
 *  each unit may use only what the units before it define (later definitions are
 *  reached through forward declarations placed just above the include that needs them),
 *  and each unit's MON-TU-GUARD #errors if it is included too early.
 *
 *  Threads: boot runs single-threaded, then kernel_go() starts the RTOS (console,
 *  service, idle, ui threads; rtos.inc.c). ESC at boot keeps the monitor single-threaded
 *  with no watchdog: the recovery path. The console thread runs repl() -> dispatch()
 *  with g_bus held for the whole command; its idle loop (wait_key) polls the PTT and
 *  runs the control-message services.
 *
 *  SWD fallback: g_heartbeat increments forever and g_active_uart shows the locked port
 *  index, both readable over SWD if the console is silent.
 *
 *  Safety: bench tool. It can key the PA and drive arbitrary GPIOs on request: run on a
 *  benched unit, antenna -> dummy load, with the PF3+PTT serial-recovery path ready.
 *  The bootloader region below 0x08004000 is never written.
 * ========================================================================== */
#include <stdint.h>
#include <stddef.h>
#include "derive.h"            /* aesfh_hop_index — seed+time hop derivation (crypto-core) */
#include "kdf.h"               /* aesfh_wipe: key wipes the compiler may not elide (crypto-core) */
#include "voice_session.h"     /* AESFH voice TX/RX + in-band MI session channel (crypto-core) */
#include "iv_lease.h"          /* persistent v3 over counter (lease log; crypto-core) */
#include "ambe_fec.h"          /* AMBE+2 channel coding — the SCT does not code what we relay */
#include "sha256.h"            /* entropy conditioning for the tx_nonce CSPRNG */
#include "spake2.h"            /* SPAKE2 passphrase pairing (the `pair` command) */
#include "control.h"           /* who/cfg/txpwr — auth'd control channel (presence/config/power) */
#include "kex.h"               /* the join wrap: a net's root handed to a joiner under the pairing key (crypto-core) */
#include "registry.h"          /* the net's member registry: index <-> DMR ID, admission, merge (crypto-core) */
#include "usb_cdc.h"           /* REPL over native USB CDC (/dev/ttyACM0) — no TTL adapter needed */
#include "st7735.h"            /* LCD boot screen (bit-banged 8080) instead of a bare backlight */
#include "mon.h"               /* REG(), RCU/GPIO register map, gpio_* helpers, RF/audio pin HAL */
#include "ambe_layout.h"       /* AMBE crypt bit-span layouts: shared with the host self-check `make ambelayout` */
#include "modcal_tail.h"       /* per-frequency 0x39 modulator tail: shared with the host self-check `make modcal` */
#include "monparse.h"          /* number parsing + key-down clamp: shared with the host self-check `make parse` */
#include "lc_pi.h"             /* DMR LC burst + PI decode: shared with the host self-check `make lcpi` */
#include "busy_backoff.h"      /* the busy hold's random backoff: shared with the host self-check `make busybackoffhost` */

/* freestanding libc shims the linked crypto-core needs (-nostdlib build) */
void *memcpy(void *d, const void *s, size_t n){ uint8_t *a=d; const uint8_t *b=s; while(n--) *a++=*b++; return d; }
void *memset(void *d, int c, size_t n){ uint8_t *a=d; while(n--) *a++=(uint8_t)c; return d; }
int   memcmp(const void *a, const void *b, size_t n){ const uint8_t *x=a,*y=b; while(n--){ if(*x!=*y) return *x-*y; x++; y++; } return 0; }
void *memmove(void *d, const void *s, size_t n){ uint8_t *a=d; const uint8_t *b=s;
    if(a<b){ while(n--) *a++=*b++; } else { a+=n; b+=n; while(n--) *--a=*--b; } return d; }

/* ---- proof-of-life / SWD-observable state ---- */
volatile uint32_t g_heartbeat   = 0xC0FFEE00u;
volatile uint32_t g_active_uart = 0xFFFFFFFFu;
volatile uint32_t g_fault_count = 0;
/* PA10's state through boot. g_ptt_boot_polls counts PTT polls that read pressed before the very first
 * release was observed; g_ptt_boot_seen latches at that release. A healthy radio shows 0 (released from the
 * first poll). A nonzero value says PA10 really was low at boot, and for how long. */
volatile uint16_t g_ptt_boot_polls = 0;
volatile uint8_t  g_ptt_boot_seen  = 0;
/* The boot edge, captured. The lockout (g_ptt_lockout starts at 1) suppresses any TX from a pin that reads
 * pressed at boot, so the condition itself would be invisible; this records it, read-only:
 *   g_ptt_boot_raw : the first 32 raw "pressed" samples, bit0 = the very first poll
 *   g_ptt_boot_cr/odr/idr : GPIOA CRH / ODR / IDR sampled at the first poll, so a wrong pin
 *                           configuration or a missing pull-up at that instant is visible directly.
 * A healthy boot reads raw=00000000 with CRH nibble[11:8]=8 and ODR bit10=1. Any set bit in raw is
 * the fault occurring silently, and its position says how early. */
volatile uint32_t g_ptt_boot_raw = 0;
volatile uint8_t  g_ptt_boot_n   = 0;
volatile uint32_t g_ptt_boot_cr  = 0, g_ptt_boot_odr = 0, g_ptt_boot_idr = 0;
volatile int g_ptt_key_tx = 1;           /* PTT-key-TX. DEFAULT 1=ON (init at boot + stay ready). Safe: PA10 = FRONT-PANEL PTT, active-LOW + internal pull-UP
                                          * (re-applied each poll), so released reads high -> no TX; only a real press (low) keys.
                                          * (PD0 is the SCT's RF_TIMING slot clock, not a PTT: see mon.h.) `ptt off` disables. */
/* PTT profile: settings applied by `ptt arm`, so the radio can be driven with no USB. The mic + speaker are
 * disabled whenever USB is connected (shared path), so a live-mic voice test is impossible over the console:
 * configure the profile over USB, `ptt arm` it, unplug, then key with the front-panel PTT. Applied at arm time
 * (not at press time) because DMR mode entry is slow; doing it on the press would make the PTT unresponsive and
 * could key mid-setup. 0 / 0xFF on a field = "leave as-is". The lockout still applies; dummy load only. */
volatile uint32_t g_pttp_khz  = 0;       /* PTT TX frequency in kHz (0 = keep current) */
volatile uint8_t  g_pttp_mode = 0xFF;    /* MODE_* to enter (0xFF = keep current) */
volatile uint8_t  g_pttp_cc   = 0xFF;    /* DMR colour code (0xFF = keep) */
volatile uint8_t  g_pttp_pl   = 0xFF;    /* TX power level 0..4 Very Low..Turbo, txpower.h (0xFF = keep) */
volatile uint8_t  g_pttp_enc  = 0xFF;    /* 1 = AES voice on, 0 = plain, 0xFF = keep */
/* The hold cap defaults to the one limit (R-B2): a front-panel over ends when PTT is released, and only the PA
 * interlock bounds it. A smaller default would be a second hard limit beside MP_PA_INTERLOCK_S that ends every held
 * over early. `ptt secs <n>` still lowers it deliberately. */
volatile uint16_t g_pttp_secs = MP_PA_INTERLOCK_S;   /* relay-path key-down seconds per press, clamped to MP_PA_INTERLOCK_S.
                                          * uint16_t: 300 truncates to 44 in a uint8_t, a silent wrong key length. `ptt secs` */
volatile int g_ptt_invert = 0;           /* 1 = invert the PTT polarity (if the PTT is active-LOW). `ptt invert` */
/* PTT poll timing. The poll runs once per PTT_POLL_TICKS SysTick ticks (= PTT_POLL_MS).
 * There is no separate PTT key-down limit (R-B2): every press is one radio_over(), bounded by the hold cap
 * clamp_keydown(g_pttp_secs) and MP_PA_INTERLOCK_S; a held pin still cannot re-key (the lockout). */
#define PTT_POLL_TICKS   10u   /* sample PTT every 10 SysTick ticks (= PTT_POLL_MS): debounce + efficiency */
#define PTT_POLL_MS      10u   /* poll period in ms (PTT_POLL_TICKS x the 1 ms tick) */
/* Press -> RF latency, in ms. The PTT path may run a full DMR_DRIVER.enter() before tx_key; measure it
 * rather than guess: `hw txlast` reports this, and it is readable after a key done with USB unplugged. */
volatile uint32_t g_ptt_key_lat_ms = 0;  /* press-detect -> tx_key returned, last PTT over */
/* The latency split into three spans, measured on DWT_CYCCNT rather than k_ticks because SysTick lags through
 * the cpsid-atomic HPI strobes, the very thing being timed. Reported by `hw txlast`. */
volatile uint32_t g_ptt_lat_lock = 0;    /* waiting for g_bus (the service thread holds it in bursts) */
volatile uint32_t g_ptt_lat_enter = 0;   /* DMR_DRIVER.enter() — the SCT DMR-RX entry */
volatile uint32_t g_ptt_lat_key = 0;     /* DMR_DRIVER.tx_key() — TX arm + biased retune + PA key */
/* un-key split. Declared here, not in mode_dmr.inc.c, because `hw txlast` lives in engine.inc.c, which the
 * amalgamation includes before mode_dmr.inc.c (the same include-order rule as the g_ptt_lat_* group above). */
volatile uint32_t g_unk_term_ms = 0;     /* terminator burst + its drain */
volatile uint32_t g_unk_hang_ms = 0;     /* the wait for the SCT to take the terminator (relay running) */
volatile uint8_t  g_unk_term_taken = 0;  /* 1 = the last un-key saw the SCT take its terminator (`20 43` ready-for-next);
                                          * 0 = the 410 ms bound ended the wait; 2 = no wait ran (the 4-record pump) */
volatile uint32_t g_unk_hang_relays = 0; /* CHAN_D deliveries taken in during that wait: deliveries, not sends;
                                          * each is relayed on the SCT's next request (`relayed=` counts the sends) */
volatile uint8_t  g_unk_done = 2;        /* 1 = the last un-key saw the SCT's "message complete" (17 0a self-report);
                                          * 0 = the 2000 ms bound ended the wait; 2 = no wait ran (data over / PA already down) */
volatile uint32_t g_unk_done_ms = 0;     /* ms from the un-key's start to that report (or the bound) */
volatile uint32_t g_unk_rel_pos = 0;     /* `hw txpat 6` positions delivered by the SCT when the un-key began (g_vb_txp): the
                                          * speech before the release ends there; a receiver short of it lost real speech */
volatile uint32_t g_unk_rel_backlog = 0; /* deliveries still waiting in the relay ring for the SCT's request at that moment */
volatile uint32_t g_unk_hold_ms = 0;     /* ms of the release hold before the terminator (150 measured, stock 75) (0 = no hold ran: a data
                                          * over, or a PA the cap / TOT / interlock had already dropped) */
volatile uint32_t g_unk_hold_relays = 0; /* CHAN_D deliveries taken in during that hold (each relayed on a request) */
volatile uint32_t g_unk_leave_ms = 0;    /* hw_leave_dmr_tx: 2nd term, WM, codec */
volatile uint32_t g_unk_rearm_ms = 0;    /* the full DMR re-entry stock never does */
volatile uint8_t  g_ptt_enter_skipped = 0; /* 1 = the SCT was already armed, cold entry skipped */
/* g_ptt_lockout starts at 1: the radio must see a PTT release before it may ever key. The key test is a level
 * test (`ptt && !g_tx_active && g_cur_khz && !g_ptt_lockout`), so with the lockout starting at 0 a PA10 that reads
 * pressed on the very first poll would key immediately, without ever observing a released state (an unattended
 * transmission of up to the full per-over cap at every boot). Starting latched means: read pressed at boot -> key
 * nothing until the operator physically releases. Costs a real user nothing (they release before their first over)
 * and makes a spurious or floating PA10 at boot unable to transmit at all. */
/* front-panel press accounting (`ptt` prints it): every debounced press edge, what it became. */
static uint32_t g_fp_press = 0, g_fp_keyed = 0, g_fp_ign_lock = 0, g_fp_ign_active = 0, g_fp_ign_nofreq = 0;
static uint32_t g_fp_lock_set = 0, g_fp_last_poll = 0, g_fp_gap_max = 0;
static uint32_t g_fp_cold_enter = 0;   /* DMR presses that re-entered DMR first */
/* One release count for the poll's lockout and both overs' end-on-release tests. With different counts (an over
 * ending on 2 released samples, the lockout wanting 3) a stuck / crosstalking PA10 that glitched twice would end each
 * over "by release" (no lockout) and re-key 30 ms later, forever, with PE5 dropping between overs so the interlock
 * never runs. */
#define PTT_RELEASE_POLLS 3u
static uint8_t g_ptt_rel;   /* consecutive released PTT polls; EVERY lockout set zeroes it (one stale count of 3 + one
                             * released sample cannot clear a lockout set by `ptt on`/`ptt arm`/a landing) */
volatile uint8_t  g_ptt_lockout   = 1;   /* TX safety: 1 after an over ends WITHOUT a release —
                                          * the hold cap (`ptt secs`), the PA interlock or an abort: blocks re-key until
                                          * the PTT is physically released. Without it, a held/stuck/miswired PA10 would
                                          * re-key on the very next poll (~100% duty forever). Cleared on release. */

/* Boot escape-window timing: real ms via DWT (clock-independent; see mon.h CYCLES_PER_MS + DWT regs). */
#define BOOT_RX_DRAIN_QUIET_MS  600u   /* drain stale RX until this much consecutive quiet */
#define BOOT_RX_DRAIN_MAX_MS   2000u   /* ...bounded by this total drain time */
#define BOOT_ESCAPE_WINDOW_MS  2000u   /* press-ESC window before the RTOS auto-starts */
#define BOOT_IWDG_FEED_MS        50u   /* IWDG feed interval during the boot wait loops */

/* ---- fault recovery ----------------------------------------------------
 * A bad `md`/`rw` (unmapped/illegal address) bus-faults. Instead of hanging, catch it and longjmp back to
 * a landing pad. Minimal setjmp/longjmp + a HardFault handler that rewrites the stacked return PC.
 *
 * One landing pad per context, selected by which thread was running when the fault hit (the handler picks
 * the faulting frame from MSP-vs-PSP by EXC_RETURN bit 2, below):
 *   - console thread / pre-kernel  -> slot 0, repl()'s per-command setjmp
 *   - service, idle, ui            -> their own slot, armed at thread entry, resumes their own loop
 *   - anything unarmed             -> PA off, then a deliberate system reset rather than a longjmp onto a
 *                                     stack that belongs to someone else.
 * A single global pad would restore the console's SP for a fault on another thread (two threads on one
 * stack), and the landing releases only the locks its own context holds.
 * Note: mon_setjmp must be called in the frame that will be resumed: a longjmp cannot return into a function
 *   that has already returned. That is why arming is open-coded at each site instead of wrapped in a helper;
 *   a `mon_fault_arm()` that returns would capture a frame that no longer exists. */
typedef uint32_t mon_jmp[10];          /* r4-r11, sp, lr */
#define MON_FAULT_SLOTS 6              /* == K_MAXTHREAD; _Static_assert'd after the includes */
static mon_jmp g_fault_jmp[MON_FAULT_SLOTS];
static volatile uint8_t g_fault_armed[MON_FAULT_SLOTS];
static volatile uint32_t g_fault_svc = 0;   /* faults recovered on the service thread */
static int  mon_fault_slot(void);        /* fwd: needs the kernel — defined after the includes */
static void mon_fault_panic(void);       /* fwd: needs rf_tx_off — defined after the includes */
static void mon_fault_release_bus(void); /* fwd: needs g_bus/k_current — ditto (rtos.inc.c calls it) */
static void mon_fault_land_owners(int console); /* fwd: rtos.inc.c landings call it */

__attribute__((naked,noinline)) static int mon_setjmp(mon_jmp b)
{
    (void)b;
    __asm__ volatile(
        "mov   r1, sp\n"
        "stmia r0!, {r4-r11}\n"
        "str   r1, [r0], #4\n"
        "str   lr, [r0], #4\n"
        "movs  r0, #0\n"
        "bx    lr\n");
}
__attribute__((naked,noinline)) static void mon_longjmp(mon_jmp b, int val)
{
    (void)b; (void)val;
    __asm__ volatile(
        "ldmia r0!, {r4-r11}\n"
        "ldr   r2, [r0], #4\n"
        "mov   sp, r2\n"
        "ldr   r3, [r0], #4\n"
        "cmp   r1, #0\n"
        "it    eq\n"
        "moveq r1, #1\n"
        "mov   r0, r1\n"
        "bx    r3\n");
}
/* Runs in thread mode on the faulting context's own stack (HardFault_Handler rewrote the stacked PC
 * to point here). Pick that context's landing pad; if it has none, do not guess: reset. */
static void fault_landing(void)
{
    /* PRIMASK is not stacked. A fault inside a cpsid section (chan_state_save, a mon_irq_save span, an HPI strobe)
     * arrives here with interrupts still masked, and every landing pad is a top-level loop that never unmasks them:
     * SysTick (the PA interlock) and PendSV would stay dead until the IWDG. Every landing pad runs with interrupts
     * enabled, so unmask before taking one. */
    __asm__ volatile("cpsie i" ::: "memory");
    int s = mon_fault_slot();
    if (s >= 0 && g_fault_armed[s]) mon_longjmp(g_fault_jmp[s], 1);   /* never returns */
    mon_fault_panic();                                                /* never returns */
    for (;;) { }
}

/* C part of the fault handler: rewrite stacked PC so exception-return lands in
 * fault_landing (thread mode), then unwinds to the REPL via longjmp. */
__attribute__((used)) void hardfault_c(uint32_t *frame)
{
    g_fault_count++;
    /* A fault inside an ISR has no landing pad. The stacked xPSR's IPSR field (bits 8:0) is the exception that was
     * running when it faulted. Rewriting its PC to fault_landing would resume that handler in handler mode and then
     * longjmp onto a thread's stack: the exception would never return, so SysTick (which carries pa_supervisor_tick,
     * the PA interlock) and PendSV would stop for good. Nothing in an ISR can be recovered: drop the PA drive by register
     * (DAC0, PE5 ext PA, PE6 antenna to RX: no SPI, no delay, nothing that needs an interrupt) and reset. */
    if (frame[7] & 0x1FFu) {
        REG(0x40007408u) = 0u;            /* DAC0 DHR12R0: APC 0 */
        gpio_clr(4, 5); gpio_clr(4, 6);   /* PE5 ext PA off, PE6 antenna -> RX */
        mcu_soft_reset();
    }
    frame[6] = (uint32_t)fault_landing;   /* stacked PC */
    frame[7] |= (1u << 24);               /* keep Thumb bit set in xPSR */
}
__attribute__((naked)) void HardFault_Handler(void)
{
    /* Select the faulting frame from MSP or PSP by EXC_RETURN bit2: single-thread code faults on MSP,
     * but under the RTOS a thread faults on PSP; reading MSP there would rewrite the wrong frame and
     * re-fault forever. tst lr,#4: 0=MSP, 1=PSP. */
    __asm__ volatile("tst lr, #4\n ite eq\n mrseq r0, msp\n mrsne r0, psp\n b hardfault_c\n");
}

/* RCU clock-enable macros, the GPIO register map, gpio_* helpers, and the RF/audio pin HAL
 * (pin_rf_power / pin_pc4_rx_frontend / pin_pe6_antenna / pin_pe5_ext_pa / pin_pe3_amp /
 *  pin_pe2_usb) live in mon.h, the shared foundation every peripheral module includes. */


/* ---- UI tone hooks. tones.inc.c is included late (it needs sct_local_tone + codec_wr_p), but the
 * things that request a tone (the keypad scan in panel.inc.c and ui_notify() in ui.inc.c) come
 * earlier in the amalgamation. These are requests only: they set a flag, and tone_poll() plays it
 * from the main loop, so no early module ever touches the SCT bus. */
/* Defined in engine.inc.c, which the amalgamation includes after audio.inc.c and sct.inc.c; but
 * those are exactly the files whose diagnostics raw-poke engine-owned codec registers and must tell
 * the engine to stop believing its shadow. See hw_codec_forget(). */
static void hw_codec_forget(void);

static void tone_key(void);
static void tone_notify(void);
static void tone_error(void);

/* ==== module amalgamation: each unit is #included into this translation unit, in order (see the header).
 *      The comment on an include says what the unit is and, where it matters, why it sits where it does. ==== */
#include "io.inc.c"
#include "kernel.inc.c"   /* minimal preemptive kernel. Auto-starts on every normal boot (kernel_go(), below); only the ESC-at-boot recovery path stays single-threaded */
#include "cmd_sys.inc.c"
#include "ui.inc.c"      /* the display owner: 26x16 grid, dirty cells, boot console, notify */
#include "splash.inc.c"  /* CICADA boot splash. After ui.inc.c: uses lcd_fill_rect,
                          * lcd_text and RGB() from st7735.h. Pixel art, so it does not go through
                          * ui.inc.c's 26x16 cell grid: a full-screen takeover before the
                          * boot console starts. */
/* the Hop Plan page says why a row cannot be used (MASTER ONLY / no ranges): plan_menu.inc.c, included later */
static const char *plan_menu_dead(uint8_t id);
#define MENU_PLAN_DEAD(id) plan_menu_dead(id)
#include "menu.inc.c"        /* menu engine: const tree in flash, 48 B of state. No drivers. */
#include "settings.inc.c"    /* the value chokepoint: validates from the tree, queues a command */
#include "menu_render.inc.c" /* menu -> ui.inc.c cells + the keypad hook. After ui + settings. */
/* One ring, both firmwares. These live in rf.inc.c (with the tape they write into) but are called
 * from sct.inc.c, which the amalgamation includes first, so they are declared here, next to the
 * include order that makes it necessary. */
static void iocap_note_hpi_tx(const uint8_t *hdr, uint32_t nh, const uint8_t *pay, uint32_t np);
static void iocap_note_hpi_rx(uint8_t len_hi, uint8_t len_lo, uint8_t type,
                              const uint8_t *fld, uint32_t nf);
#include "devcheck.inc.c" /* every write checked, every failure captured (R-C2): must precede
                            * every device-write chokepoint (sct/rf/audio) that reports into it. */
#include "vbert.inc.c" /* streaming voice-channel BERT: pattern + counter; pure, before engine/mode_dmr (its users) */
#include "tgate.inc.c" /* tone gates: a sounding tone is closed and the close confirmed; pure, before its writer sct.inc.c */
#include "sct.inc.c"
#include "rf.inc.c"
#include "rtc_fine.inc.c"   /* the sub-second RTC arithmetic, no MMIO. Before rtc_hop.inc.c,
                            * which is the only consumer. Host-tested by rtcfinehost.c. */
#include "bandplan.inc.c" /* the FH band plan: N validated ranges as one shared object. Before
                          * rtc_hop.inc.c, which presents it as the hopset. Pure data + validation:
                          * no devices, no I/O; bandplanhost.c proves it on host. */
#include "rtc_hop.inc.c"
#include "uart_ring.inc.c"  /* one single-producer/single-consumer byte ring, shared by
                             * every interrupt-fed UART receiver. No MMIO; must precede gps_nmea. */
#include "gps_nmea.inc.c"   /* GPS: USART1 RBNE ISR -> ring -> NMEA RMC -> RTC discipline.
                             * After rtc_hop.inc.c (calls rtc_set/rtc_fine) and io.inc.c (uart_init). */
#include "bt.inc.c"        /* Bluetooth on UART3: RBNE ISR + AT framing + stock's on/off/probe sequences.
                             * After uart_ring.inc.c (g_bt_rx is a uart_ring). The port is opened at
                             * boot; the module is not auto-quietened (see the header for why). */
#include "adc.inc.c"        /* ADC0 driver + telemetry (adc/adcsweep/batt); must precede
                              crypto_cmds.inc.c, whose CSPRNG calls it */
#include "crypto_cmds.inc.c"
#include "voice.inc.c"
#include "voice_paths.inc.c"  /* stockgram TX-start + RX entry/idle/squelch + loopback */
#include "voice_cmds.inc.c"   /* `voice` command dispatch */
#include "tx_sched.inc.c" /* scheduled burst producer (stock ring model): host-testable via schedhost.c */
#include "mcuflash.inc.c"   /* RAM-resident internal MCU flash (FMC) writers. Not
                              flash.inc.c: that is the external SPI-NAND. Early on purpose: flash (the arm record),
                              dfu and v3lease write internal flash and are included later. */
#include "flash.inc.c"
#include "control.inc.c"
#include "keyfunc_run.inc.c" /* Key Func: press timing + the bound functions (menu_set/menu_action). Before panel (km_poll calls it). */
#include "panel.inc.c"
#include "audio.inc.c"
#include "engine.inc.c"   /* central codec+baseband controller (field-driven, stock-modeled) */
#include "misc_cmds.inc.c"
#include "dfu.inc.c"      /* self-flash over USB (uses mcuflash.inc.c's ramfunc_flash_*) */
#include "font.inc.c"     /* the main screen's font tables in the top of MCU flash (0x080F8000, 32 KB) + `font`. After dfu (dfu_crc32). */
#include "radio_id.inc.c" /* per-radio identity: MCU-UID hw id + persistent name and DMR identity (dfu_crc32; NAND store) */
#include "arm_table.inc.c" /* declarative arm-table grammar + interpreter + `diag` */
#include "mode_dmr.inc.c" /* DMR mode driver (table-driven arm + commit-on-delivery relay) */
#include "mode_fm.inc.c"  /* the analog FM over + radio_over(), the one key-down the button runs. After mode_dmr (dmr_over). */
#include "ctl_burst.inc.c"     /* control-message framing over DMR data bursts (D878-derived) */
#include "ctl_burst_rx.inc.c"  /* the control-burst park + reassembly pump; fed by lc77_note via ctlb_rx_route77 (sct.inc.c forward-declares it). */
#include "ctl_burst_tx.inc.c"  /* emission. after mode_dmr.inc.c: it uses DMR_DRIVER. */
#include "ctl_xch.inc.c"       /* the one keyer for control exchanges (pairing, Radio Check, time
                                * sync). After ctl_burst_tx (key bracket), before its clients. */
#include "ctl_bulk.inc.c"      /* `ctl bulk`: the bulk transport's loss measurement (#129). After ctl_burst_tx + rf (arena) */
#include "call_accept.inc.c" /* whose voice is opened. Pure; before ctl_msg. */
#include "call_fsm.inc.c"    /* the private-call state machine: a pure decision function,
                              * returns an action bitmask, touches no device. */
#include "phonebook.inc.c"  /* the roster: idx <-> DMR ID <-> name. Before ctl_msg.inc.c,
                            * which feeds it every authenticated message; after ctl_burst_tx
                            * (pb_advert transmits) and mode_dmr (radio_rssi_rel). */
#include "ctl_msg.inc.c"      /* the trust boundary: aesfh_ctrl_open + the `ctl` command */
#include "pair_policy.inc.c" /* when a radio may be paired (window/attempts/lockout) + the frame codec */
#include "pair_wire.inc.c"   /* pairing over the burst transport. Bypasses the trust boundary, by design. */
#include "beep_synth.inc.c" /* the beep synth: SID-style voices, one sample per call; pure, host-tested (beephost.c) */
#include "beep.inc.c"       /* stock's MCU beep hardware: TIMER3 PWM on PB9 + TIMER4 sample ISR. Before tones.inc.c */
#include "tones.inc.c"  /* UI tone sequencer: requests, policy, gates; plays through beep.inc.c */
#include "dtmf.inc.c"   /* DTMF over DMR: transmitted tones (SCT field 0x08), not tones.inc.c's
                         * local beeps. Needs sct_vocoder_dtmf (sct.inc.c) and dmr_tx_pump (mode_dmr),
                         * both included above. Kept out of tones.inc.c on purpose: that file's whole
                         * premise is that nothing it does leaves the radio. */
#include "call_wire.inc.c"   /* the glue: performs the FSM's action mask (this is what
                              * keys), owns g_call, and hosts `call`. After tones/ui/ctl_burst_tx. */
#include "about.inc.c"       /* the About screen's values + its two full-screen views.
                            * Last of the feature units on purpose: it reports on every one of
                            * them, so being included after them removes a dozen accessors. */
#include "timesync_policy.inc.c" /* when a correction may be applied: pure decision. */
#include "timesync_wire.inc.c"   /* the glue: TIMEREQ/TIMERESP + apply. After call_wire
                                  * (reads g_call.phase for the policy's `in_call`). */
#include "ping_wire.inc.c"       /* Radio Check: authenticated PING -> PONG. After phonebook (names)
                                  * and menu_render (MV_RADIOCHECK); before settings_apply (the menu action). */
#include "echo_wire.inc.c"       /* the range test: ECHO_REQ -> ECHO_RPT + the echo. After ping_wire (its helpers). */
#include "rtos.inc.c"     /* RTOS worker threads + `kernel start` */
#include "settings_apply.inc.c" /* menu command queue -> radio state. Late: after rf/rtc_hop/panel/radio_id. */
#include "radio_cfg.inc.c" /* persistent radio config (mode/enc/cc/pwr/freq/seed): `cfg save|wipe`; a sealed NAND-store object */
#include "v3lease_store.inc.c" /* the v3 over counter + role, persisted (internal flash pages 0x0807B000/B800). After mcuflash + devcheck */
#include "net_ident.inc.c" /* this radio's net identity: member index + frozen DMR ID (NAND store). After radio_cfg + v3lease_store */
#include "bandplan_chan.inc.c" /* the plan store: the radio's record + a plan per channel (NAND store).
                               * Storage only, so settingsstorehost runs it with channels.inc.c over the chip model. */
#include "mastership.inc.c"    /* who may edit the plan: pure FSM, no I/O, so
                               * mastershiphost.c proves it; every failure here is silent on a radio. */
#include "bandplan_store.inc.c" /* band-plan persistence (NAND store) + the `plan` command. The model
                                * is bandplan.inc.c, included early and host-tested: the same split as
                                * settings.inc.c / settings_store.inc.c. */
#include "net_reg.inc.c"       /* the net's member registry (NAND store): admission, the pages, a takeover's skip. After
                                * bandplan_store (mastership) and net_ident; before bandplan_wire (it carries the pages). */
#include "bandplan_wire.inc.c" /* the plan over the paired link: CFG_ADVERT/CFG_CHUNK. After
                               * bandplan_store.inc.c (bp_version/bandplan_save) and the ctl transport. */
#include "plan_menu.inc.c" /* the Hop Plan page (the FH ranges from the radio). After bandplan_store + bandplan_wire
                            * (plan_edit, plan_save_bumped, bpw_push); before settings_store (settings_read_one asks it). */
#include "settings_store.inc.c" /* menu-shadow persistence + the one save
                                 * chokepoint. After radio_cfg (radio_cfg_save) + radio_id
                                 * (rid_write_cfg) + settings_apply (settings_apply_one). */
#include "channels.inc.c" /* memory channels (the channel store) + the channel knob (PC8/PC9) + the selected slot (NAND store).
                           * After settings_store (it applies through settings_apply_one and saves through the one save). */
#include "ui_tick.inc.c"  /* the UI gatherer, last of the state units: needs mode_dmr's RX counters and the channel in use's name */
#include "knobs.inc.c"   /* `knobs`: diff/reset operator state vs boot values. Last: knobs_gen.h names globals from every unit above. */

/* ==== fault-recovery helpers: defined here because they need the kernel (k_current/k_tcbs)
 *      and the RF HAL (rf_tx_off), both of which the amalgamation defines above. ==== */
_Static_assert(MON_FAULT_SLOTS >= K_MAXTHREAD,
               "one fault-recovery landing pad per thread: MON_FAULT_SLOTS must cover K_MAXTHREAD");

/* Which landing pad belongs to the context that faulted.
 * Pre-kernel the REPL runs on the MSP and there is exactly one context -> slot 0, which is also
 * t_console's slot once the kernel starts. They never coexist: kernel_go() never returns, and the
 * pre-kernel REPL only runs on the ESC path where the kernel is never started. */
static int mon_fault_slot(void)
{
    if (!k_started) return 0;
    k_tcb *c = (k_tcb *)k_current;
    if (!c) return -1;
    for (int i = 0; i < k_nthread; i++) if (&k_tcbs[i] == c) return i;
    return -1;                                  /* unknown context — caller resets rather than guess */
}
/* #166 (io.inc.c): a console command is running AND this is the console thread (slot 0, launched first by kernel_go).
 * The only context, besides the REPL's own reader, that may read the console a byte at a time. */
static int io_cmd_context(void)
{
    return g_io_in_cmd && (!k_started || mon_fault_slot() == 0);
}

/* Release the side locks only if the faulting context actually owns them: clearing a lock unconditionally
 * could hand another thread's lock away mid-transaction. */
static void mon_fault_release_aux(void)
{
    /* the side locks only (g_adc, g_i2c, ...), so the console landing can take g_bus without waiting on a thread that
     * holds it while spinning on a lock this context leaked */
    k_mutex *const held[] = { &g_adc, &g_i2c, &g_call_mx, &g_nand };   /* the call FSM's lock too, and the NAND leaf lock */
    for (unsigned i = 0; i < sizeof held / sizeof held[0]; i++)
        if (held[i]->owner == k_current) {
            if (held[i] == &g_call_mx) g_call_from_rx = 0;   /* set only under g_call_mx: cleared by its owner */
            held[i]->owner = 0; held[i]->count = 0; }
}
static void mon_fault_release_bus(void)
{
    /* every lock the faulting context holds, not g_bus alone: the landing pad longjmps past the inner
     * k_mutex_unlock, and a leaked g_adc (service batt_service + console entropy/adc) or g_i2c would leave the other
     * thread spinning on it while holding g_bus: the radio wedged until the stall reset. */
    /* g_nand: a fault landing between fl_nand_unlock and fl_nand_relock leaves the chip's block lock open (A0 BL2..0
     * cleared) until the next writer call relocks it on its way out; `nv` shows lock=. Writes are still refused outside
     * the region / unarmed: the lock is the second line, not the first. */
    /* g_nvs_lock: a fault landing inside a store call can leave the RAM index half-updated (nv_put moves the bank
     * pointer, the page count and the entry map in turn). The chip is the truth: forget the index, the next call re-scans. */
    k_mutex *const held[] = { &g_bus, &g_adc, &g_i2c, &g_call_mx, &g_nand, &g_nvs_lock };
    for (unsigned i = 0; i < sizeof held / sizeof held[0]; i++)
        if (held[i]->owner == k_current) {
            if (held[i] == &g_call_mx) g_call_from_rx = 0;   /* set only under g_call_mx: cleared by its owner */
            if (held[i] == &g_nvs_lock) g_nvs_scanned = 0u;
            held[i]->owner = 0; held[i]->count = 0; }
}

/* The ownership flags a fault unwound past. Releasing the locks is not enough; the flags set beside them must go too:
 * g_ctlb_keying (a control over's key: otherwise the UI shows "data TX" for good and io_abort stays keyed-latched),
 * g_radio_cmd_owns (a console listen's: otherwise boot-arm, bandplan keying and the SCT-report re-arms stand off for good)
 * and the listen's held encryption setting (otherwise the operator's Encryption stays whatever the listen forced). Called
 * before the bus is released: a control over holds g_bus for its whole key, so "this context owns g_bus" is "this context
 * was keying". console = the console landing (the listen flags belong to it alone; a service-thread fault must not end a
 * live listen). */
static void mon_fault_land_owners(int console)
{
    if (!k_started || g_bus.owner == k_current) g_ctlb_keying = 0;
    /* the RF guard flags a fault unwinds past: set/cleared around code that can fault (the watchdog's own repair and
     * retunes call rf_msdelay / the bus). A stuck g_pllwd_busy would disable the PLL watchdog for good (keyed no-carrier
     * repair, the drive hold and the repay with it), and a stuck g_tune_from_tx would log every later RX tune as TX, skip
     * its squelch and force the VCO cal. */
#ifndef LAND_FAULT_RF_GUARDS_STUCK     /* fault injection (R-C3): the RF guard flags stay stuck */
    /* only when this context owned the bus they are written under: a t_idle landing (never holds g_bus) must not
     * clear t_service's live repair/retune guards. g_call_from_rx is cleared where g_call_mx is released. */
    if (!k_started || g_bus.owner == k_current) { g_pllwd_busy = 0u; g_pllwd_tuning = 0u; g_tune_from_tx = 0u; }
#endif
    if (!console) return;
    /* an over a fault unwound past its un-key: the screen's latch. The console's own landing only: a service / idle
     * landing between dmr_over's latch set and its key would wipe the console over's value */
    if (!g_tx_active) g_tx_voice_enc = 0xFFu;
    /* a fault inside a front-panel over unwinds past `if(!released) g_ptt_lockout = 1`; without this a held / stuck
     * PTT would key again 10 ms after the landing: a key, fault, land loop for as long as it was held */
    g_ptt_lockout = 1; g_ptt_rel = 0;
    g_radio_cmd_owns = 0;
    g_io_in_cmd = 0;                            /* the faulted command is over, and its console reads with it (#166) */
    k_mutex_lock(&g_call_mx);                   /* the encryption hand-back runs under the call lock */
    if (g_listen_enc_held) {                    /* as the listen's own end does (mode_dmr.inc.c) */
        g_listen_enc_held = 0u;
        if (call_enc_owned()) call_enc_adopt_saved(g_listen_enc_save, g_listen_pttp_save);
        else { g_enc_on = g_listen_enc_save; g_pttp_enc = g_listen_pttp_save; }
    }
    k_mutex_unlock(&g_call_mx);
}

/* No landing pad for this context. Do not longjmp onto another context's stack. Make the radio safe and
 * reset; `id` then reports "SOFT" as the reset cause, which is the visible signal that this fired. */
static void mon_fault_panic(void)
{
    rf_tx_off();                                /* TX safety first: idempotent, un-keys every path */
    if (g_console_ready) {
        puts_("\n*** FAULT in a context with no recovery pad (fault #"); putdec(g_fault_count);
        puts_(") — PA off, resetting ***\n");
        usb_poll_delay_ms(USB_FLUSH_MS);        /* give the host a chance to see it */
    }
    mcu_soft_reset();                           /* SCB_AIRCR: soft system reset */
}

/* Busy hold. While this radio is receiving a call (radio_rx_busy_press: from its confirmed onset: carrier, the call FSM,
 * a delivery; on burst FH the receiver is on the call's channel), and for PTT_BUSY_GUARD_MS after its last received
 * frame, a held PTT does not key: the panel says "Channel busy" (once per press); once the guard has passed and PTT is
 * still held, the over keys (the level test below). Stock refuses the press outright (Busy Lock per channel, "Chan
 * Busy!" popup, no tone); holding it until the channel is free is a deliberate difference (R-R2). It cannot cure a
 * collision with a call this radio never acquired: that one it cannot see.
 * PTT_BUSY_GUARD_MS: the far end is back in receive ~275 ms after this radio's last frame of its over: its terminator
 * ~60 ms after its last voice burst, its un-key complete ~183 ms after the terminator (`hw txlast` complete=), its warm
 * RX re-arm ~32 ms.
 * Switchable (menu + bench, default On): g_ptt_busy = the setting, g_ptt_busy_ovr = `ptt busy on|off|default` (RAM only,
 * the bench A/B). Resolved by bfh_flag_of (bfh.h). */
#define PTT_BUSY_GUARD_MS 300u
/* (its state (g_ptt_busy, g_ptt_busy_ovr, g_ptt_busy_held, the counters) lives in panel.inc.c beside `ptt sim`'s: the knob
 * table names every global, and knobs.inc.c is compiled before this file's own body) */
/* The call's onset counts: the predicate is radio_rx_busy_press() (mode_dmr.inc.c): a delivery within
 * RADIO_RX_CALL_HOLD_MS, carrier evidence within RADIO_RX_CARRIER_HOLD_MS that something has confirmed (a 0x10, RSSI over
 * the threshold, SLOT_FOUND / an LC, a delivery), or the RX FSM's call promoted by SLOT_FOUND. Delivery recency alone
 * misses a press in the other radio's onset (its key-up to the first delivery here, ~400-500 ms), which is where the
 * collisions were measured. A bare 0x0c does not count: the baseband reports one after every retune of this radio's own
 * (an idle dwell hop), and counted it held a press made just after that hop ~1 s ("Channel busy", the tone, a backoff).
 * The background bracket (ctlb_key_begin) still defers on any open transaction (radio_rx_trans_open: a lone 0x0c
 * opens one, closed by its 0x0d), silently. */
/* The evidence alone, no setting: the range test asks it before it schedules an echo's press
 * (echo_wire.inc.c echo_service), the same answer the operator's own press gets. */
static int ptt_chan_busy(void){
    if(radio_rx_busy_press()) return 1;    /* R-C3: check_panel_thread rule 11 (its mutant: radio_rx_call_active() alone); bounded */
    return g_radio_dlv_ms && (uint32_t)(k_ticks - g_radio_dlv_ms) < PTT_BUSY_GUARD_MS;
}
static int ptt_busy_now(void){
    /* forced for an echo's press: with Busy Hold off a radio still never keys itself over traffic */
    if(!(bfh_flag_of(g_ptt_busy, g_ptt_busy_ovr) || g_echo_tx)) return 0;
    return ptt_chan_busy();
}
/* A HELD press does not key the moment the channel clears: it waits its own random backoff first (busy_backoff.h,
 * g_ptt_bb), so two radios whose presses one call held do not key together when it ends. A press that was never held
 * keys at once. */
/* 1 = this press may key now. While busy: 0, and the first time for this press the notice + the count. */
static int ptt_busy_gate(void){
    if(ptt_busy_now()){
        if(g_echo_tx){ echo_press_back(); return 0; }   /* an echo's press: taken back quietly; nobody here pressed anything */
        if(!g_ptt_busy_held){ g_ptt_busy_held = 1u; g_fp_busy_held++; ui_notify(UI_INFO, "Channel busy"); tone_busy(); }   /* the notice once per press */
        bb_busy(&g_ptt_bb);                             /* the next clearing draws afresh */
        return 0;
    }
    if(g_ptt_busy_held){
        if(!bb_clear(&g_ptt_bb, k_ticks, rid_dmr_id() ^ DWT_CYCCNT)) return 0;   /* its backoff, once the channel is clear */
        bb_busy(&g_ptt_bb);
        g_ptt_busy_held = 0u; g_fp_busy_keyed++; g_ptt_was_held = 1u; }
    return 1;
}
/* The talk permit (Voice > Talk Permit Off / After Hold / Every Key). Before a front-panel DMR key-down, a short rising
 * tone says "talk now": After Hold = only for a press the busy hold held (the channel has just cleared), Every Key = every
 * press (stock's Talk Permit Digital: a tone at the key-down, the voice start held for its length). This firmware plays
 * the tone and then keys (stock keys and holds the voice): the TX key path is unchanged, the press waits ~200 ms. A tone
 * that cannot sound (dropped) or overruns PTT_PERMIT_MAX_MS keys anyway: a permit never blocks a key. DMR only, as stock's
 * Digital option. */
#define PTT_PERMIT_MAX_MS 600u
static int ptt_permit_gate(void){
    if(g_mode != MODE_DMR || g_ptt_permit == 2u) return 1;
    if(g_echo_tx){ g_ptt_permit = 2u; return 1; }   /* no talk-permit tone for an echo: there is no talker here to tell */
    const uint8_t mode = bfh_value_of(g_talk_permit, g_talk_permit_ovr);
    if(!(mode == 2u || (mode == 1u && g_ptt_was_held))){ g_ptt_permit = 2u; return 1; }
    if(g_ptt_permit == 0u){ g_ptt_permit = 1u; g_ptt_permit_raised = 1u; g_ptt_permit_t0 = k_ticks; g_fp_permit_tones++; tone_permit(); return 0; }
    if(tone_permit_pending()){
        if((uint32_t)(k_ticks - g_ptt_permit_t0) < PTT_PERMIT_MAX_MS) return 0;
        g_fp_permit_timeouts++;
    }
    g_ptt_permit = 2u;
    return 1;
}

static void dispatch(int argc, char *argv[])
{
    char *c=argv[0];
    io_abort_clear();      /* a new command starts with a clean abort latch (see io.inc.c) */
    if      (streq(c,"help")||streq(c,"?")) cmd_help();
    else if (streq(c,"splash")) { ui_borrow(); splash_draw(); ui_return(); puts_("CICADA splash drawn (press a key or change channel to return)\n"); }
    else if (streq(c,"ping"))   puts_("pong\n");
    else if (streq(c,"proto")){ /* opt-in framed reply mode for machine clients.
        * on = replies become STX/status/len/payload/crc16/ETX envelopes (echo + "> " prompt suppressed);
        * off = human text REPL. The proto command's own reply is in the new mode (proto on -> a frame,
        * proto off -> text), so a client flips its reader right after sending it. See mon_client.py --proto. */
        if(argc>1 && streq(argv[1],"on")){ g_proto=1; puts_("proto: FRAMED (STX|status|len16|payload|crc16|ETX; binary-safe, length-delimited)\n"); }
        else if(argc>1 && streq(argv[1],"off")){ g_proto=0; puts_("proto: text (human REPL)\n"); }
        else { puts_("proto = "); puts_(g_proto?"FRAMED":"text"); puts_("   usage: proto on|off  (framed = machine-parseable replies)\n"); } }
    else if (streq(c,"reset"))  cmd_reset();
    else if (streq(c,"reboot")) cmd_reset();    /* alias of `reset`: one implementation, friendlier name (config survives) */
    else if (streq(c,"bl"))     cmd_bl(argc,argv);
    else if (streq(c,"keys"))   cmd_keys(argc,argv);
    else if (streq(c,"fault"))  cmd_fault(argc,argv);
    else if (streq(c,"paproof")) cmd_paproof(argc,argv);   /* fire the PA runaway interlock on purpose */
    else if (streq(c,"sq"))     cmd_sq(argc,argv);        /* stock's noise-floor sampling, applies nothing */
    else if (streq(c,"id"))     cmd_id();
    else if (streq(c,"evt"))    cmd_evt(argc, argv);
    else if (streq(c,"gpiosnap")) cmd_gpiosnap();
    else if (streq(c,"ptt")){   /* PTT-key-TX: front-panel PTT (PA10, active-low) keys TX on the current freq/mode.
        * `ptt on` = enable (default), `ptt off` = disable, `ptt invert` = flip the PA10 polarity,
        * `ptt` = show status. The PTT is polled in the REPL idle (wait_key); pressing it keys TX
        * on g_cur_khz + g_mode + rf_apc_cal via radio_over, release unkeys, `ptt secs` caps the hold. Dummy load only. */
        if(argc>1 && streq(argv[1],"on")){ g_ptt_key_tx=1; g_ptt_lockout=1; g_ptt_rel=0; }   /* as `ptt arm`: a release first */
        else if(argc>1 && streq(argv[1],"off")) g_ptt_key_tx=0;
        /* a polarity flip, like `ptt arm`, needs a release seen before the next key: flipping it with the
         * button up makes the idle level read as pressed, and the next poll would key the PA unrequested. */
        else if(argc>1 && streq(argv[1],"invert")){ g_ptt_invert^=1; g_ptt_lockout=1; g_ptt_rel=0; }
        /* `ptt sim <ms>`: hold the front-panel PTT "down" in software for <ms> (decimal), through the
         * one reader, so the bench drives the exact button path. Returns immediately: the idle-loop poll does
         * the keying, exactly as for a finger. Bounded by MP_PA_INTERLOCK_S. `ptt sim 0` releases now. */
        /* `ptt sim <ms> [<gap> <ms>]...`: release for gap ms, then press again (decimal; the quick re-key / a human's tap
         * burst, timed by this radio's clock in panel.inc.c), up to PTT_SIM_N presses. Every press is bounded to the PA
         * interlock, every gap to 60 s; a 0 press ends the schedule there. g_boot_ms, because k_ticks is frozen in recovery
         * mode. Any new `ptt sim` (incl. `ptt sim 0`) drops a pending one. */
        else if(argc>2 && streq(argv[1],"sim")){
            g_ptt_sim_n = 0u;                                    /* the old schedule goes first: released now */
            uint32_t t = g_boot_ms, n = 0u;
            for(int a = 2; a < argc && n < PTT_SIM_N; ){
                uint32_t ms = parse_dec(argv[a++], 0);
                if(ms > (uint32_t)MP_PA_INTERLOCK_S * 1000u) ms = (uint32_t)MP_PA_INTERLOCK_S * 1000u;   /* R-C3: check_panel_thread rule 10 */
                if(!ms) break;
                g_ptt_sim_at[n] = t; t += ms; g_ptt_sim_until[n] = t; n++;
                if(a + 1 >= argc) break;                         /* no <gap> <ms> pair follows: that was the last press */
                uint32_t g = parse_dec(argv[a++], 0); if(g > 60000u) g = 60000u;
                t += g;
            }
            g_ptt_sim_n = (uint8_t)n;                            /* published last (panel.inc.c) */
            /* the echo is read back from the schedule itself (vbert matches "then held") */
            puts_("ptt sim: held for "); putdec(n ? g_ptt_sim_until[0] - g_ptt_sim_at[0] : 0u); puts_(" ms (front-panel path)");
            for(uint32_t k = 1u; k < n; k++){ puts_(", released "); putdec(g_ptt_sim_at[k] - g_ptt_sim_until[k - 1u]);
                puts_(" ms, then held "); putdec(g_ptt_sim_until[k] - g_ptt_sim_at[k]); puts_(" ms"); }
            if(n == PTT_SIM_N && argc > 1 + 2 * (int)PTT_SIM_N) puts_(" (the first 8 presses only)");
            putc_('\n'); return; }
        else if(argc>2 && streq(argv[1],"busy")){   /* the busy hold's bench override (RAM): on | off | default */
            if(streq(argv[2],"on")) g_ptt_busy_ovr = 1u; else if(streq(argv[2],"off")) g_ptt_busy_ovr = 0u;
            else if(streq(argv[2],"default")) g_ptt_busy_ovr = BFH_OVR_NONE;
            else { puts_("usage: ptt busy on|off|default\n"); return; }
            puts_("ptt busy "); puts_(bfh_flag_of(g_ptt_busy, g_ptt_busy_ovr) ? "on" : "off");
            if(g_ptt_busy_ovr != BFH_OVR_NONE){ puts_(" (BENCH OVERRIDE; setting: "); puts_(g_ptt_busy ? "on" : "off"); puts_(")"); }
            putc_('\n'); return; }
        else if(argc>2 && streq(argv[1],"permit")){   /* the talk permit's bench override (RAM): off | after | every | default */
            if(streq(argv[2],"off")) g_talk_permit_ovr = 0u; else if(streq(argv[2],"after")) g_talk_permit_ovr = 1u;
            else if(streq(argv[2],"every")) g_talk_permit_ovr = 2u; else if(streq(argv[2],"default")) g_talk_permit_ovr = BFH_OVR_NONE;
            else { puts_("usage: ptt permit off|after|every|default\n"); return; }
            static const char *const PN[3] = { "off", "after", "every" };
            puts_("ptt permit "); puts_(PN[bfh_value_of(g_talk_permit, g_talk_permit_ovr) % 3u]);
            if(g_talk_permit_ovr != BFH_OVR_NONE){ puts_(" (BENCH OVERRIDE; setting: "); puts_(PN[g_talk_permit % 3u]); puts_(")"); }
            putc_('\n'); return; }
        else if(argc>1 && streq(argv[1],"stats")){
            puts_("ptt front-panel: presses="); putdec(g_fp_press); puts_(" keyed="); putdec(g_fp_keyed);
            puts_(" ignored: lockout="); putdec(g_fp_ign_lock); puts_(" tx-active="); putdec(g_fp_ign_active);
            puts_(" no-freq="); putdec(g_fp_ign_nofreq); puts_("  lockout-latched="); putdec(g_fp_lock_set);
            puts_(" lockout-now="); putdec(g_ptt_lockout); puts_(" poll-gap-max="); putdec(g_fp_gap_max); puts_("ms");
            puts_(" dmr-reentered="); putdec(g_fp_cold_enter); puts_(" refused-no-tx-mode="); putdec(g_over_refused);
            puts_(" | dmr_over: overs="); putdec(g_over_n); puts_(" reentered="); putdec(g_over_reentered);   /* all callers */
            puts_(" last-rearm="); putdec(g_unk_rearm_ms); puts_("ms");
            puts_(" | fm_over: overs="); putdec(g_fm_over_n); puts_(" by-release="); putdec(g_fm_over_release);
            puts_(" | busy: "); puts_(bfh_flag_of(g_ptt_busy, g_ptt_busy_ovr) ? "on" : "off");
            puts_(" held="); putdec(g_fp_busy_held); puts_(" keyed-after="); putdec(g_fp_busy_keyed);
            puts_(" backoffs="); putdec(g_ptt_bb.draws); puts_(" last-backoff="); putdec(g_ptt_bb.wait_ms); puts_("ms");
            puts_(" | permit tones="); putdec(g_fp_permit_tones); puts_(" timeouts="); putdec(g_fp_permit_timeouts);
            puts_(" | held-keys="); putdec(g_fp_held_keys); puts_(" of them permit="); putdec(g_fp_held_keys_permit); putc_('\n');   /* the per-key count */
            if(argc>2 && streq(argv[2],"0")){ g_fp_press=g_fp_keyed=g_fp_ign_lock=g_fp_ign_active=g_fp_ign_nofreq=0;
                g_fp_lock_set=0; g_fp_gap_max=0; g_fp_cold_enter=0; puts_("  (reset)\n"); }
            return; }
        /* --- PTT profile (drive the radio with USB unplugged; see the g_pttp_* block above) --- */
        /* parse_dec, not parse_num: parse_num defaults to hex, so `ptt freq 436325` would be
         * 0x436325 = 4416293 kHz and arm the radio on a garbage frequency (a wrong-frequency PTT would
         * transmit somewhere unintended). `rf freq` uses parse_dec too.
         * Range-checked against the radio's bands so a typo can never arm an out-of-band TX. */
        else if(argc>2 && streq(argv[1],"freq")){ uint32_t v=parse_dec(argv[2],MP_DEC_BAD);
            /* a bad token is rejected too (not parsed as 0 = "keep current") */
            /* this unit's TX windows (bp_band_of = the key-up chokepoint's own test), not a literal
             * 136-174 / 400-480 copy, which would be wrong on a variant with other windows */
            if(v == MP_DEC_BAD || (v && !bp_band_of(v))){
                puts_("ptt freq REJECTED: "); puts_(argv[2]); puts_(" (decimal kHz, inside this radio's calibrated TX bands)\n"); return; }
            g_pttp_khz=v;
            puts_("ptt freq = "); putdec(g_pttp_khz); puts_(g_pttp_khz?" kHz\n":" (keep current)\n"); return; }
        else if(argc>2 && streq(argv[1],"mode")){
            /* an unknown word is refused, not taken as "(keep current)" */
            if(!streq(argv[2],"analog") && !streq(argv[2],"dmr") && !streq(argv[2],"keep")){
                puts_("ptt mode: analog|dmr|keep — unchanged\n"); return; }
            g_pttp_mode = streq(argv[2],"analog")?MODE_ANALOG : streq(argv[2],"dmr")?MODE_DMR : 0xFFu;
            puts_("ptt mode = "); puts_(g_pttp_mode==0xFFu?"(keep current)":mon_mode_name(g_pttp_mode)); putc_('\n'); return; }
        else if(argc>2 && streq(argv[1],"cc")){ uint32_t v=parse_dec(argv[2],MP_DEC_BAD);
            /* a bad token or a value past 15 is refused (not masked) */
            if(v == MP_DEC_BAD || v > 15u){ puts_("ptt cc: bad colour code (decimal 0..15) — unchanged\n"); return; }
            g_pttp_cc=(uint8_t)v;
            puts_("ptt cc = "); putdec(g_pttp_cc); putc_('\n'); return; }
        else if(argc>2 && streq(argv[1],"pwr")){ uint8_t v=pwr_parse(argv[2]);   /* by name (a number would shift) */
            if(v==0xFFu){ puts_("usage: ptt pwr <vlow|low|mid|high|turbo>\n"); return; }
            g_pttp_pl=v; g_tx_pl=g_pttp_pl; g_ap_on=0;  /* most recent change wins: apply live now; a fixed level ends Auto */
            puts_("ptt pwr level = "); puts_(PWR_NAME[g_pttp_pl]); putc_('\n'); return; }
        else if(argc>2 && streq(argv[1],"enc")){
            /* only on/off (or 1/0): anything else is refused, not parsed as 0 = off */
            uint32_t ev = streq(argv[2],"on") ? 1u : streq(argv[2],"off") ? 0u : parse_dec(argv[2],MP_DEC_BAD);
            if(ev == MP_DEC_BAD || ev > 1u){ puts_("ptt enc: say on|off (or 1|0) — unchanged\n"); return; }
            uint8_t e=(uint8_t)ev;
            enc_set_operator(e);   /* the one setter (call nesting); most recent change wins, both shadows */
            puts_("ptt enc = "); puts_(e?"ON (AES)\n":"off (plain)\n"); return; }
        else if(argc>2 && streq(argv[1],"secs")){ uint32_t ps = parse_dec(argv[2],MP_DEC_BAD);   /* a bad token is refused */
            if(ps == MP_DEC_BAD){ puts_("ptt secs: bad seconds (decimal) — unchanged\n"); return; }
            g_pttp_secs=(uint16_t)clamp_keydown(ps);
            puts_("ptt secs = "); putdec(g_pttp_secs); puts_(" s per press\n"); return; }
        else if(argc>1 && streq(argv[1],"arm")){
            puts_("ptt arm: applying profile (this may run a slow DMR mode entry — wait for DONE)\n");
            if(g_pttp_khz && pair_retune_refused(g_pttp_khz)){ puts_("ptt arm: NOT armed\n"); return; }   /* refused while pairing owns the channel */
            /* the bench override is a retune too: the destination band's receive map follows it when it crossed the
             * 300 MHz DSP split, as the channel setter's does (it is not the setter: the override must not become the channel) */
            if(g_pttp_khz){ const uint32_t from = g_cur_khz; rf_tune(g_pttp_khz); dmr_rx_band_landed(from);
                            puts_("  tuned "); putdec(g_pttp_khz); puts_(" kHz\n"); }
            if(g_pttp_pl!=0xFFu){ g_tx_pl=g_pttp_pl; puts_("  power level "); puts_(PWR_NAME[g_tx_pl<=PWR_TURBO?g_tx_pl:PWR_TURBO]); putc_('\n'); }
            if(g_pttp_cc!=0xFFu){ g_dmr_cc=g_pttp_cc; puts_("  cc "); putdec(g_dmr_cc); putc_('\n'); }
            /* while a call or a listen owns the pair, g_pttp_enc is that owner's value (a call's forced AES), not the
             * profile; copying it back through the setter would make the call's AES the operator's choice after the call */
            if(g_pttp_enc!=0xFFu && (call_enc_owned() || g_listen_enc_held)) puts_("  enc: kept (a call or listen owns encryption now)\n");
            else if(g_pttp_enc!=0xFFu){ enc_set_operator(g_pttp_enc); puts_("  enc "); puts_(g_pttp_enc?"ON\n":"off\n"); }   /* the one setter */
            if(g_pttp_mode!=0xFFu && pair_mode_change_refused(g_pttp_mode)){ /* refused: the mode stays DMR */ }
            else if(g_pttp_mode!=0xFFu){
                /* One mode switch for every mode, through hw_set_mode: the switch the menu, `hw mode` and the boot use
                 * (R-U1). All init lives there; the PTT path does only the TX transition. Do not open-code
                 * `mon_set_mode(m); radio_mode_entry(m);` here: setting the mode first makes dmr_drv_arm read
                 * from_analog = 0, so an FM->DMR `ptt arm` would skip the receiver idle (stock's FM->DMR opening move)
                 * and send the cold DMR table onto a receiving analog SCT, which then goes silent and answers errcode
                 * 04 to everything after; it would also run without g_bus. (A mode without its entry would fall
                 * through to rf_tx_carrier() and radiate a bare unmodulated carrier.) */
                puts_("  channel entry ("); puts_(mon_mode_name(g_pttp_mode)); puts_(") ... ");
                int r = hw_set_mode(g_pttp_mode);
                if(r<0)      puts_("UNSUPPORTED mode\n");
                else       { puts_("done (sct=0x"); puthex((uint8_t)r,2); puts_(")\n"); }
            }
            g_ptt_key_tx=1; g_ptt_lockout=1; g_ptt_rel=0;   /* armed, but the next key waits for a release (a held / stuck PTT does not key) */
            puts_("ptt arm DONE — UNPLUG USB, then press the FRONT-PANEL PTT. DUMMY LOAD; the over ends on release or at `ptt secs`.\n");
            return; }
        puts_("PTT boot trace: raw="); puthex32(g_ptt_boot_raw);
        puts_(" n="); putdec(g_ptt_boot_n);
        puts_(" CRH="); puthex32(g_ptt_boot_cr);
        puts_(" IDR="); puthex32(g_ptt_boot_idr);
        puts_(" ODR="); puthex32(g_ptt_boot_odr);
        puts_("\n  (PA10: CRH nibble[11:8] should be 8 = input-pull, ODR bit10 = 1 = pull-UP,"
              " IDR bit10 = 1 = released. raw bit0 = the FIRST poll.)\n");
        puts_("PTT boot-low polls: "); putdec(g_ptt_boot_polls);
        puts_(g_ptt_boot_seen ? " (released since boot)" : " (NO RELEASE SEEN YET — PA10 still low)");
        puts_("\n");
        puts_("PTT-key-TX: "); puts_(g_ptt_key_tx?"ON":"OFF");
        puts_("  PA10 front-panel PTT (active-LOW, pull-UP)  invert="); puts_(g_ptt_invert?"ON":"off");
        puts_("  freq="); putdec(g_cur_khz); puts_(" kHz  mode="); putdec(g_mode);
        puts_(g_ptt_key_tx?"  (press the FRONT-PANEL PTT to key — DUMMY LOAD ONLY)\n":"  (disabled — use `rf tx`)\n");
        puts_("  PROFILE (applied by `ptt arm`): freq="); if(g_pttp_khz) putdec(g_pttp_khz); else puts_("keep");
        puts_(" mode="); puts_(g_pttp_mode==0xFFu?"keep":mon_mode_name(g_pttp_mode));
        puts_(" cc="); if(g_pttp_cc!=0xFFu) putdec(g_pttp_cc); else puts_("keep");
        puts_(" pwr="); if(g_pttp_pl!=0xFFu) puts_(PWR_NAME[g_pttp_pl<=PWR_TURBO?g_pttp_pl:PWR_TURBO]); else puts_("keep");
        puts_(" enc="); puts_(g_pttp_enc==0xFFu?"keep":(g_pttp_enc?"ON":"off"));
        puts_(" secs="); putdec(g_pttp_secs); puts_(" (DMR keys the PM=0x02 relay)");
        puts_("\n  usage: ptt freq <kHz> | mode <dmr|analog> | cc <n> | pwr <vlow|low|mid|high|turbo> | enc <0|1> | secs <n> | arm | on | off\n");
        puts_("  WHY: the mic+speaker are DISABLED while USB is connected — configure, `ptt arm`, UNPLUG, then key.\n");
    }
    else if (streq(c,"tone"))   cmd_tone(argc,argv);
    else if (streq(c,"dtmf"))   cmd_dtmf(argc,argv);   /* DTMF over a live DMR over */
    else if (streq(c,"name"))   cmd_name(argc,argv);
    else if (streq(c,"dmrid"))  cmd_dmrid(argc,argv);
    else if (streq(c,"rcu"))    cmd_rcu();
    else if (streq(c,"md")&&argc>1)   cmd_md(argc,argv);
    else if (streq(c,"mw")&&argc>2)   cmd_mw(argv);
    else if ((streq(c,"rb")||streq(c,"rh")||streq(c,"rw"))&&argc>1) cmd_sized(c,argv,argc);
    else if ((streq(c,"wb")||streq(c,"wh")||streq(c,"ww"))&&argc>2) cmd_sized(c,argv,argc);
    else if (streq(c,"gpio")&&argc>3) cmd_gpio(argv);
    else if (streq(c,"s")&&argc>2)    cmd_drive(argv,1);
    else if (streq(c,"c")&&argc>2)    cmd_drive(argv,0);
    else if (streq(c,"p")&&argc>2)    cmd_pread(argv);
    else if (streq(c,"ledscan"))      cmd_ledscan(argc,argv);
    else if (streq(c,"keymon"))       cmd_keymon(argc,argv);
    else if (streq(c,"btns"))         cmd_btns(argc,argv);
    else if (streq(c,"hpi"))          cmd_hpi(argc,argv);
    else if (streq(c,"sct"))          cmd_sct(argc,argv);
    else if (streq(c,"rf"))           cmd_rf(argc,argv);
    else if (streq(c,"audio"))        cmd_audio(argc,argv);
    else if (streq(c,"mic"))          cmd_mic(argc,argv);
    else if (streq(c,"dfu"))          cmd_dfu(argc,argv);
    else if (streq(c,"font"))         cmd_font(argc,argv);
    else if (streq(c,"kernel"))       cmd_kernel(argc,argv);
    else if (streq(c,"hw"))           cmd_hw(argc,argv);
    else if (streq(c,"vol")||streq(c,"volume")) { char *v[3]={(char*)"hw",(char*)"vol",argc>1?argv[1]:0}; cmd_hw(argc>1?3:2, v); }
    /* `micgain [1-5]`: the same path as the menu's Mic Gain (menu_set -> queue -> drain -> deferred
     * service -> hw_mic_gain_apply), so the bench exercises what the button does (R-U1). No arg: report. */
    else if (streq(c,"micgain")) {
        if (argc > 1) {
            int ok = 1; uint32_t n = parse_num(argv[1], &ok);
            puts_(ok && menu_set(SET_MIC_GAIN, n) ? "micgain: queued\n" : "micgain: refused (1-5)\n");
        }
        puts_("micgain level="); putdec(g_mic_gain_lvl); puts_(" v=0x"); puthex(mic_gain_val(), 2);
        puts_("  live targets: L_MICPGA=0x"); puthex((uint8_t)hw_target_now(F_MICL), 2);
        puts_(" ADC_AGC=0x"); puthex((uint8_t)hw_target_now(F_ADCAGC), 2);
        puts_(" ADC_AGC_MAX=0x"); puthex((uint8_t)hw_target_now(F_ADCAGCMX), 2); putc_('\n');
    }
    else if (streq(c,"cal"))          cmd_cal(argc,argv);
    else if (streq(c,"pa"))           cmd_pa(argc,argv);
    else if (streq(c,"status")||streq(c,"st")) cmd_status(argc,argv);
    else if (streq(c,"i2cscan"))      cmd_i2cscan(argc,argv);
    else if (streq(c,"i2crd"))        cmd_i2crd(argc,argv);
    else if (streq(c,"i2cw"))         cmd_i2cw(argc,argv);
    else if (streq(c,"fmradio"))      cmd_fmradio(argc,argv);
    else if (streq(c,"dash")||streq(c,"display")) cmd_dash(argc,argv);
    else if (streq(c,"log"))          cmd_plog(argc,argv);   /* the reset-surviving event log */
    else if (streq(c,"wdt"))          cmd_wdt(argc,argv);    /* watchdog state; `wdt test` proves it bites */
    else if (streq(c,"usb"))          cmd_usb(argc,argv);
    else if (streq(c,"ampcfg"))       cmd_ampcfg(argc,argv);
    else if (streq(c,"rtc"))          cmd_rtc(argc,argv);
    else if (streq(c,"gps"))          cmd_gps(argc,argv);   /* counters; `gps on|off` = the menu GPS row */
    else if (streq(c,"bt"))           cmd_bt(argc,argv);   /* `bt` reports, `bt on|off` = Audio > Bluetooth */
    else if (streq(c,"pb"))           cmd_pb(argc,argv);   /* the roster; `pb advert` keys the PA (an XCH_NAME job) */
    else if (streq(c,"hop"))          cmd_hop(argc,argv);
    else if (streq(c,"plan"))         cmd_plan(argc,argv);   /* FH band plan */
    else if (streq(c,"chan"))         cmd_chan(argc,argv);
    else if (streq(c,"voice"))        cmd_voice(argc,argv);
    else if (streq(c,"diag"))         cmd_diag(argc,argv);    /* the engine's HW-poke surface */
    else if (streq(c,"dmr2"))         cmd_dmr2(argc,argv);    /* the DMR driver */
    else if (streq(c,"pair"))         cmd_pair(argc,argv);
    else if (streq(c,"adc"))          cmd_adc(argc,argv);
    else if (streq(c,"adcsweep"))     cmd_adcsweep(argc,argv);
    else if (streq(c,"batt")||streq(c,"battery")) cmd_batt(argc,argv);
    else if (streq(c,"flash"))        cmd_flash(argc,argv);
    else if (streq(c,"nv"))           cmd_nv(argc,argv);     /* the NAND settings store: status | arm */
    else if (streq(c,"ctl"))          cmd_ctl(argc,argv);
    else if (streq(c,"uptime"))       { puts_("uptime "); putdec(g_boot_ms / 1000u); puts_(" s (resets on reboot — use to detect reboots / confirm reliable bench data)\n"); }
    else if (streq(c,"cfg"))          cmd_cfg(argc,argv);
    else if (streq(c,"txpwr"))        cmd_txpwr(argc,argv);
    else if (streq(c,"call"))         cmd_call(argc,argv);
    else if (streq(c,"knobs"))        cmd_knobs(argc,argv);   /* what state is the radio actually in? */
    else { puts_("? unknown — try 'help'\n"); }
}

/* ============================ REPL ===================================== */
/* SysTick (polled COUNTFLAG) as a 1 ms time base for the idle services. RVR = SYSTICK_1MS (mon.h). */
/* The prompt is the end of a reply: keep it last. The RX service (and idle services) print event lines whenever
 * they happen, including after the REPL has printed "> " and is waiting for a line, so the stream would no longer end
 * in "> " and a client that (correctly) takes the trailing prompt as "reply complete" would read a partial reply.
 * Rule: while the REPL waits on an empty line, any output that has ended a line since the prompt is followed by a
 * fresh prompt. A quiet console therefore always ends in "> ", and every line of background output is bounded by
 * prompts. (A half-typed line is never disturbed: n>0 suppresses it.) */
static volatile uint8_t  g_repl_empty_wait;     /* 1 = REPL is waiting for the first char of a line */
static volatile uint32_t g_prompt_out_n;        /* g_out_n just after the last prompt emitted */
static void repl_reprompt_if_needed(void){
    if (g_repl_empty_wait && !g_proto && g_out_n != g_prompt_out_n && g_out_last == '\n') {
        puts_("> "); g_prompt_out_n = g_out_n;
    }
}
static char wait_key(void){
    static int st_init=0;
    if(!st_init){ systick_1ms_start(); st_init=1; }   /* usually already running: boot starts it as soon as USB is up. RVR=SYSTICK_1MS -> 1 ms at
                                                         * HCLK 120 MHz (mon.h). TICKINT is always on: SysTick_Handler services the
                                                         * USB-CDC poll every 1 ms even with the RTOS dormant, so long blocking ops
                                                         * (DMR TX, sct_boot, vocoder load) cannot starve the console. COUNTFLAG
                                                         * polling below is unaffected: the ISR never reads SYSTICK_CTRL. */ /* usually already running: boot starts it as soon as USB is up. RVR=SYSTICK_1MS -> 1 ms at
                                                         * HCLK 120 MHz (mon.h). TICKINT is always on: SysTick_Handler services the
                                                         * USB-CDC poll every 1 ms even with the RTOS dormant, so long blocking ops
                                                         * (DMR TX, sct_boot, vocoder load) cannot starve the console. COUNTFLAG
                                                         * polling below is unaffected: the ISR never reads SYSTICK_CTRL. */
    while(!io_rx_ready()){
        repl_reprompt_if_needed();   /* background output since the prompt -> the prompt is last again */
        g_fg_beat++;        /* liveness is "I got back here", not "I did some work". See the
                             * stall supervisor in kernel.inc.c: the ~40 wdt_kick() sites cannot tell a
                             * spinning loop from a progressing one. */
        tone_poll();        /* advance a playing tune and start any requested one (a
                            * compare when idle). The only place a tone reaches the SCT. Here for the
                             * same reason as pa_trip_report: wait_key is the one idle loop that runs
                             * in both single-thread and RTOS mode. */
        pa_trip_report();   /* the PA interlock trips in SysTick and only latches a flag;
                             * this is the foreground half that records the E-code and shows the red
                             * banner. Here because wait_key is the one idle loop that runs in both
                             * single-thread and RTOS mode. */
        wdt_kick();     /* the REPL idle loop is the liveness proof: reaching here means the console
                         * thread is alive and accepting input. A hang inside a command never gets here,
                         * which is exactly the case a tick-only feed would hide. */
        power_poll();
        if(SYSTICK_CTRL & SYSTICK_COUNTFLAG){                 /* COUNTFLAG set => ~1 ms elapsed */
            /* uptime is not counted here (this loop drops every ms the console is busy): g_boot_ms, SysTick */
            bl_rx_service();                                /* a received call wakes / holds the screen */
            bl_service();                                   /* idle blank (timestamp-based; see panel.inc.c) */
            /* Background polls: run here in single-thread mode; when the RTOS is active the service thread
             * runs them under the bus mutex instead (so !k_started skips them here). */
            /* there is no DMR carrier-detect react loop (measured harmful; see voice.inc.c) */
            if(!k_started && !g_sctcap && g_audreact && ++g_audreact_tick>=100u){ g_audreact_tick=0; audreact_poll(); } /* ~10/s analog reactive unmute */
            if(!k_started && !g_sctcap && g_squelch && ++g_sq_tick>=100u){ g_sq_tick=0; squelch_poll(); }   /* ~10/s live squelch gating */
            if(!k_started && !g_sctcap && g_micbias_hold && ++g_micbias_tick>=400u){ g_micbias_tick=0; micbias_poll(); } /* ~2.5/s force MICBIAS P1/R51=0 vs SCT re-apply (mic-sidetone test) */
            if(g_hb_on && ++g_hb_tick>=250u){ g_hb_tick=0; heartbeat_tick(); }               /* ~4/s LCD CPU-alive spinner */
            { static uint16_t vtick=0;                                                        /* volume knob follow (~6.7/s for 1% granularity; self-gated on codec-ready) */
              if(!k_started && ++vtick>=150u){ vtick=0; hw_volume_poll(); } }
            /* the channel knob is sampled in both modes (the RTOS is default-on, so a !k_started gate would kill it).
             * The RF tune a detent implies is applied by chan_service(), below. */
            /* The channel knob is interrupt-driven (stock's PC8-edge decode, channels.inc.c); there is no 1 ms encoder
             * poll. A poll from SysTick could not help anyway: SysTick is exactly what the cpsid-atomic HPI strobes
             * defer, while EXTI latches the edge in hardware and delivers it when the mask lifts. `chan` prints
             * enc-isr + the steps each way. */
            chan_tick_1ms();
            /* the internal pages the NAND store replaced (they could hold a plaintext seed): erased once, one page a pass,
             * never mid-call (flash.inc.c nv_retired_erase_step). A blank page costs a 2 KB read; after the last, nothing. */
            nv_retired_erase_step();
            /* the deferred settings are device calls, so they run where the bus may be taken, never in
             * settings_drain() (a channel select defers its retune / mode entry to this same service). */
            if(!k_started) settings_service();
            /* call timeouts. Note: this can key (a ring that times out emits CALL_END), so it is on the
             * service path, never the 1 ms tick. Self-rate-limits to ~10/s. */
            if(!k_started) call_service();
            /* GPS. On the service path and not the 1 ms tick, deliberately: the parser does 32-bit division and
             * the discipline may call rtc_set(), and neither belongs in a context that must not be slow. It takes
             * no lock (the ISR mails one RMC line at a time) and is bounded per call.
             * in_call uses tone_busy_blocked(), the same predicate the tone path uses for "the radio is busy", so
             * the clock is never stepped under a live call and the hop channel (a step function of this clock)
             * cannot move beneath it. */
            /* Rate-limited: the rtc_read() argument crosses the backup-domain synchroniser (~8 APB reads), and the
             * main loop runs thousands of times a second. The ISR assembles lines and mails one RMC (stock's
             * mechanism), so this only has to run about once per RMC period (~1 s).
             * No `!k_started` guard: the RTOS starts on every boot and the service thread has no gps_service()
             * call, so with the guard NMEA would never be parsed. It needs no bus, so it belongs here, in the
             * console idle tick, which runs with the kernel up. The limiter runs on xch_now() (k_ticks), not
             * g_menu_ms: under RTOS load g_menu_ms runs slow, and a stretched interval would overflow the slot.
             * The idle tick does not run while a console command blocks (e.g. a long `dmr2 rx`); an RMC that
             * arrives while the slot is still full is lost whole and counted (`gps` rmc-dropped), never torn. */
            { static uint32_t gps_last_ms;
              if((uint32_t)(xch_now() - gps_last_ms) >= 100u){
                  gps_last_ms = xch_now();
                  (void)gps_service(rtc_read(), tone_busy_blocked());
              } }
            /* BT drain. Not rate-limited: bt_resp_feed's idle-timeout framing wants to be sampled promptly or a reply's
             * end is detected late. Bounded per call and lock-free, the same as the GPS drain. */
            /* unguarded, for the same reason as the GPS drain above: with the guard the BT ring could only fill and count
             * drops on a running radio. */
            /* xch_now() (k_ticks once the kernel runs), not g_menu_ms: g_menu_ms advances only when the panel poll runs,
             * which with the kernel up is far slower than 1 ms, so stock's 300 ms / 2 s command waits would stretch to
             * seconds each. */
            (void)bt_service(xch_now());
            /* roster aging. Self-rate-limited to 5 s; clears `present` only: a name learned once is never forgotten
             * because the peer went quiet. No bus, no device call. */
            /* unguarded, so roster aging runs with the kernel up. It keeps g_menu_ms: every roster timestamp
             * (pb_note_heard) is on that clock, and mixing clocks would be worse than a slow one. */
            pb_service();
            /* band-plan advert. Self-rate-limited to 120 s and self-gated on the operator's setting, so it does
             * nothing unless enabled. Note: it transmits when it fires, which is why it refuses while the PA is up
             * or a call is being received, and why it announces itself through ui_notify every time. */
            /* No `!k_started` guard: this idle tick runs in the console thread's wait_key loop, which executes
             * whether or not the kernel is up; a guard would stop bpw_service ever running on a real radio (no plan
             * handover after a pairing, no periodic Plan Advert).
             * Note: it belongs here, not in t_service. bpw_push() -> aesfh_ctrl_build (CMAC) -> ctlb_tx_message ->
             * the DMR data-call TX path is the deepest chain in this firmware; this thread's stack is sized for every
             * command handler, and t_service's is not. And because wait_key only spins when no command is running,
             * it cannot key while a console command is driving the radio. */
            g_con_sec = CON_SEC_BPW;
            bpw_service(g_menu_ms);
            bp_menu_digest_service(g_menu_ms);   /* the menu's Plan ID: computed here (stack), the menu only reads it */
            /* The control-exchange keyer: the pairing offer/reply, the Radio Check PING/PONG and the time-sync
             * TIMEREQ/TIMERESP are its jobs. Here and not in the RX service for bpw_service's reason above: it keys
             * the PA, and this is the thread with the stack for it. The menu (settings_drain, below), the console and
             * the RX fork only request jobs. png_service/tsw_service key nothing: they close a Radio Check and give up
             * an unanswered time request. */
            /* Delivery first: read what arrived, then decide. Otherwise a pass that follows a stall spanning a reply wait
             * lets xch_service air the next try (a new nonce) or tsw_service give up before the reply already parked
             * is read, and a good reply is refused (`rtc sync` bad=). */
            g_con_sec = CON_SEC_DLV;
            if (ctlb_service()) (void)ctlm_deliver();   /* reassemble, then AUTHENTICATE. No bus held (an adopted plan takes it for its install alone, #179). */
            g_con_sec = CON_SEC_XCH;
            xch_service();
            g_con_sec = CON_SEC_PNG;
            png_service();
            echo_service();   /* the range test: schedules / closes this radio's echo press, scores one it asked for. Keys nothing. */
            g_con_sec = CON_SEC_TSW;
            tsw_service();
            /* the pairing wizard's clock: its give-ups and its commit/undo (which write flash, so they belong on
             * this thread, never the RX service's; pair_service itself holds them while a call is up). */
            g_con_sec = CON_SEC_PAIR;
            pair_service();
            /* Keypad. The column drives are the LCD's 8-bit data bus (st7735.c DATA_MASK = PE7..PE14), so the
             * scan and the painters share one thread. With the kernel running that thread is t_ui (rtos.inc.c),
             * not this one: this loop also keys every front-panel over (R-U3). Here only single-threaded (the
             * ESC-at-boot recovery console). The scan's KEY lines are printed here, from the console's own thread. */
            g_con_sec = CON_SEC_KM;
            if(!k_started) km_tick_1ms();
            km_log_drain();
            g_con_sec = CON_SEC_SET;
            /* The channel knob's detents (and the UP/DOWN keys' requests) are applied here, beside the menu's drain and
             * for its reason: a channel select is variable writes + settings deferrals (settings_service performs the
             * retune / mode entry with the bus held), and the channel store's writes (the write-back of the channel
             * being left) must come from one thread: this one, which also runs the menu drain, the one save and
             * `chan`. */
            chan_service();
            settings_drain();   /* apply anything the menu queued. Variable writes only: no bus. */
            g_con_sec = CON_SEC_ARQ;
            ctlb_arq_service();   /* stock's ARQ: answer an ACK owed, resend on timeout. RAM-only unless
                                   * there is work; it takes g_bus (ctlb_key_begin) only to key. Console thread. */
            /* USB just enumerated (flagged from the ISR-context presence callback): announce it here,
             * where the UI and the console are safe to touch. */
            if(g_console_usb_new){ g_console_usb_new = 0; ui_notify(UI_INFO, "CONSOLE USB"); }
            ctlm_oldver_service();   /* a radio of an earlier transport version heard: say so (rate-limited) */
            g_con_sec = CON_SEC_PTT;   /* the PTT poll, and an over a press runs inside it */
            { static uint16_t ptt_tick=0; static uint8_t ptt_db=0; static uint8_t ptt_last=0; /* PTT-key-TX: PA10 front-panel PTT (active-low). The PA10 pull-up is re-applied every poll so any sct_boot/mode-change cannot clobber it. Debounce: 3 consecutive pressed polls (~30 ms) for the noisy PA10/crosstalk. km_lcd shows the PTT state on the LCD on each press/release. */
              if(!g_ptt_key_tx || g_sctcap) g_ptt_down = 0u;   /* a poll that is off publishes no press */
              if(g_ptt_key_tx && !g_sctcap && ++ptt_tick>=PTT_POLL_TICKS){ ptt_tick=0;  /* every PTT_POLL_MS (10 ms): responsive, not too frequent */
                /* The decision goes through ptt_pressed(), the one reader (panel.inc.c): two readers of this
                 * safety-critical input must not exist. ptt_pressed() re-asserts the pull-up, applies the
                 * inversion, and carries the bench's `ptt sim` window, so the button path is drivable.
                 * The raw pin is read below only for the boot trace, which must see the pin itself. */
                int ptt_raw = pin_low(0,10);                                     /* boot-trace only (raw PA10, active-LOW) */
                { uint32_t nowp = k_ticks;                                       /* poll gap: console-thread starvation */
                  if(g_fp_last_poll){ uint32_t gap = nowp - g_fp_last_poll; if(gap > g_fp_gap_max) g_fp_gap_max = gap; }
                  g_fp_last_poll = nowp; }
                /* the release that clears the lockout is debounced like the press: one stray released sample (the PA10
                 * crosstalk the press debounce exists for) must not clear it, or a held/stuck PTT re-keys 30 ms later.
                 * g_ptt_rel counts consecutive released polls; 3 (~30 ms) = a real release. */
                if(ptt_pressed()){ if(ptt_db<3u) ptt_db++; g_ptt_rel=0; } else { ptt_db=0; if(g_ptt_rel<PTT_RELEASE_POLLS) g_ptt_rel++; }      /* debounce: 3 consecutive pressed polls (~30 ms) filters the noisy/bouncing PA10 + the crosstalk (PD0/PC14/PC15/PD1/PD7) the keymon showed */
                /* capture the first 32 raw samples + the pin's actual configuration at the
                 * very first poll, before any debounce or inversion can hide it. */
                if(g_ptt_boot_n < 32u){
                    if(g_ptt_boot_n == 0u){
                        g_ptt_boot_cr  = REG(0x40010804u);   /* GPIOA CRH (PA8..PA15) */
                        g_ptt_boot_idr = REG(0x40010808u);   /* GPIOA IDR */
                        g_ptt_boot_odr = REG(0x4001080Cu);   /* GPIOA ODR (pull sel) */
                    }
                    if(ptt_raw) g_ptt_boot_raw |= (1u << g_ptt_boot_n);
                    g_ptt_boot_n++;
                }
                int ptt = (ptt_db >= 3u);                                        /* inversion is applied inside ptt_pressed() */
                g_ptt_down = (uint8_t)ptt;                                       /* published: the control keyer holds while it is down */
                if(ptt != ptt_last){ ptt_last=ptt; bl_activity();   /* PTT is an operator control: wake the screen */
                                     km_lcd(ptt?"PTT":"PTT-RELEASED");  /* show the PTT press/release on the LCD (on state change, not every poll) */
                                     if(ptt){                        /* every debounced press edge is counted, and why it did not key */
                                         g_fp_press++;
                                         if(g_ptt_lockout)          g_fp_ign_lock++;
                                         else if(g_tx_active)       g_fp_ign_active++;
                                         else if(!g_cur_khz)        g_fp_ign_nofreq++;
                                     } }
                /* Diagnostic: how long did PA10 read pressed before the first release? The lockout makes a stuck-low
                 * PA10 harmless, but harmless is not correct, and "was it low at boot, and for how long" is the one
                 * measurement that separates a floating pin from a real stuck press from a config-order mistake.
                 * Latched at the first release, so it records the boot condition and nothing after. */
                if(!ptt){
                    if(!g_ptt_boot_seen){ g_ptt_boot_seen = 1; }   /* first release: freeze the count */
#ifndef PTT_FAULT_ONE_SAMPLE_RELEASE     /* fault injection (R-C3): one released sample clears the lockout */
                    if(g_ptt_rel >= PTT_RELEASE_POLLS)
#endif
                    g_ptt_lockout = 0;                             /* TX safety: a physical release always clears the lockout (a re-press then keys normally) */
                    g_ptt_busy_held = 0u;                          /* a release ends a held press (it never keyed) */
                    g_ptt_was_held = 0u; g_ptt_permit = 0u;        /* the next press starts its own permit */
                    g_ptt_permit_raised = 0u;
                } else if(!g_ptt_boot_seen && g_ptt_boot_polls < 0xFFFFu){
                    g_ptt_boot_polls++;                            /* still no release since boot */
                }
                /* One press = one over of the current mode, through radio_over() (mode_fm.inc.c): DMR -> dmr_over,
                 * analog -> fm_over, the same functions `dmr2 tx` / the walkie / walkone and `hw atx` run, so the PTT
                 * button drives the same code paths as the console (R-U1). A mode with no over keys nothing. DMR mode
                 * always keys DMR, never a bare carrier: dmr_over re-enters DMR itself when the SCT's config is stale.
                 * Both modes end the same way: a release, or the one hold cap clamp_keydown(g_pttp_secs) (`ptt secs`),
                 * under the PA interlock (R-B2).
                 * What stays here is the button's policy only: taking g_bus (dispatch() holds it for console commands;
                 * the idle loop must take it), the press timeline, the accounting, the lockout. */
                if(ptt && !g_tx_active && g_cur_khz && !g_ptt_lockout && ptt_busy_gate() && ptt_permit_gate()){   /* busy hold, talk permit */
                    ptt_t0_stamp();                    /* the shared PTT timeline + plog press record */
                    g_fp_keyed++;
                    if(g_ptt_was_held){ g_fp_held_keys++; if(g_ptt_permit_raised) g_fp_held_keys_permit++; }   /* the per-key count */
                    uint32_t ptt_t0 = DWT_CYCCNT;                              /* press -> RF, see g_ptt_key_lat_ms */
                    k_mutex_lock(&g_bus);
                    g_ptt_lat_lock = (uint32_t)(DWT_CYCCNT - ptt_t0) / CYCLES_PER_MS;
                    uint32_t re0 = g_over_reentered;
                    const over_policy pol = { .end_on_release = 1, .record_press = 1, .t0 = ptt_t0 };
                    /* the Radio Check screen is up and this is the operator's press (not an echo this radio is answering
                     * with): the screen shows the talk timer, and the release asks for the echo. */
                    const uint8_t rc_talk = (uint8_t)(menu_is_open(&g_menu) && g_menu_view == MV_RADIOCHECK && !g_echo_tx && g_mode == MODE_DMR);
                    g_rc_talk_t0 = xch_now(); g_rc_talk = rc_talk;
                    int released = radio_over(&pol, clamp_keydown(g_pttp_secs) * 1000u);
                    g_rc_talk = 0u;
                    /* ...echo_request: the one implementation (`ctl echo go` calls it too, R-U1). It only requests the message. */
                    if(rc_talk){ g_rc_mode = 1u; (void)echo_request(AESFH_ECHO_F_LAST, AESFH_ECHO_ALL); }
                    g_fp_cold_enter += g_over_reentered - re0;   /* presses that had to re-enter DMR first */
                    k_mutex_unlock(&g_bus);
                    /* Latch the lockout only when the over did not end by a release. Latching it unconditionally, after the
                     * ~2 s post-over re-arm (a window in which this poll does not run), would miss a release + re-press
                     * inside it: the new press would do nothing until pressed again. The over already observed the
                     * release, which is exactly the evidence the lockout demands. An over that ended any other way (the
                     * hold cap, the interlock, an abort, or no over at all) still latches, so a held pin can never re-key. */
                    if(!released){ g_ptt_lockout = 1; g_ptt_rel = 0; g_fp_lock_set++; }
#ifndef PTT_FAULT_STALE_DEBOUNCE     /* fault injection (R-C3): the debounce state survives the over */
                    ptt_db = released ? 0u : 3u; g_ptt_rel = 0; ptt_last = released ? 0u : 1u;   /* ptt_db with ptt_last: the edge state the over left. Zeroing ptt_db under a still-held PTT would read RELEASED for two polls and then count a 2nd PRESS (safe, since !released has latched the lockout and only 3 released polls, which zero ptt_db, clear it); the next key needs a fresh debounced press, and there is no false RELEASED edge */
#endif
                    /* The permit belongs to a key, not a press. The press state (busy hold, "was held", the permit) is otherwise
                     * reset only when this poll sees a release, but an over that ends on a release observed it itself, and on
                     * a short tap gap the next press starts before the poll runs again: that press would inherit
                     * g_ptt_permit = 2 (keyed with no permit raised), and a stale g_ptt_was_held could tone a press that was
                     * never held. Every over consumes its own. */
#ifndef PTT_FAULT_PERMIT_PER_PRESS     /* fault injection (R-C3): the permit is per press; check_panel_thread rule 14 must fail */
                    g_ptt_busy_held = 0u; g_ptt_was_held = 0u; g_ptt_permit = 0u;
#endif
                    g_ptt_permit_raised = 0u;
                    g_fp_last_poll = k_ticks;   /* the over ran inside this poll: do not score it as a poll gap */
                } } }
            /* the UI, every 30 ms, single-threaded only: with the kernel running t_ui paints it (a main-screen frame costs
             * 43-104 ms, and this thread keys the front-panel over and runs the control pump) (R-U3). */
            if(!k_started && g_dash_idle && !g_hb_on && ++g_dash_tick>=30u){
                g_dash_tick=0;
                g_con_sec = CON_SEC_UI;
                ui_tick();
                g_dash_chrome=1; }
            g_con_sec = CON_SEC_REST;
        }
    }
    bl_activity();                          /* any key restarts the idle clock + wakes the screen */
    g_io_holding = 0;                       /* the REPL is taking the queued input: a later hold is a new one (#166) */
    g_io_repl_rd = 1; char c = io_getc(); g_io_repl_rd = 0;
    return c;
}

static void repl(void)
{
    char line[96];
    int pend = -1;      /* one-char lookahead across the CR/LF fold (persists between lines) */
    puts_("\nD868/878 monitor ready. type 'help'.\n");
    g_io_repl_up = 1;                        /* from here every console byte is the REPL's or its command's (#166) */
    for(;;){
        if(!g_proto) puts_("> ");            /* framed mode: no prompt (the client keys off the STX..ETX envelope, not "> ") */
        g_prompt_out_n = g_out_n;            /* the prompt is the last thing out */
        int n=0, over=0;
        for(;;){
            char ch;
            if(pend>=0){ ch=(char)pend; pend=-1; } else { g_repl_empty_wait = (uint8_t)(n == 0); ch=wait_key(); g_repl_empty_wait = 0; }
            if(ch=='\r'||ch=='\n'){
                if(!g_proto) putc_('\n');    /* framed mode: no echo */
                /* Fold CR+LF (either order) into one terminator. A client sending "\r\n" would otherwise make the
                 * trailing char a phantom empty line -> a 2nd "> " prompt -> the extra prompt lingers and desyncs
                 * the next command. If the paired terminator is already waiting, swallow it; a real next char is
                 * stashed in `pend` so nothing is lost. */
                if(io_rx_ready()){
                    char nx=wait_key();   /* io_rx_ready() said a char is ready, so this will not block */
                    if(!((nx=='\r'||nx=='\n') && nx!=ch)) pend=(int)(unsigned char)nx;  /* keep non-pair chars */
                }
                break;
            }
            if((ch==0x7F||ch==0x08)){ if(n){n--; if(!g_proto) puts_("\b \b"); } continue; }
            if(ch>=' '&&ch<0x7F){ if(n<(int)sizeof(line)-1){ line[n++]=ch; if(!g_proto) putc_(ch); } else over=1; }
            g_heartbeat++;
        }
        line[n]=0;
        /* A line longer than the buffer is refused whole, never run cut: characters past 95 would be dropped silently
         * and the rest run (a long `chan set ...` would set some keys, lose the last, and say OK). A command that was
         * sent is not a command that worked (R-C1): the client must split it. */
#ifndef REPL_FAULT_RUN_TRUNCATED   /* fault injection (R-C3): a 96-char line runs instead of being refused */
        if(over){ puts_("? line too long (95 chars max): NOT run - split it\n"); continue; }
#endif
        char *argv[MAXARGS]; int argc=tokenize(line,argv);
        if(argc>0){
            { unsigned _k = 0;                                   /* name + times of this command (kernel.inc.c) */
              for(int _a = 0; _a < argc && _a < 2; _a++){
                  if(_a && _k < sizeof g_cmd_last - 1u) g_cmd_last[_k++] = ' ';
                  for(const char *_p = argv[_a]; *_p && _k < sizeof g_cmd_last - 1u; _p++) g_cmd_last[_k++] = *_p;
              }
              g_cmd_last[_k] = 0; g_cmd_treq = g_boot_ms; g_cmd_t0 = 0; g_cmd_t1 = 0;
              g_cmd_txfree0 = g_io_usb ? usb_cdc_tx_space() : -1;    /* backlog ahead of this reply */
              if(g_cmd_txfree0 >= 0 && g_cmd_txfree0 < g_txfree0_min){
                  g_txfree0_min = g_cmd_txfree0;
                  for(unsigned _i = 0; _i < sizeof g_txfree0_min_cmd; _i++){ g_txfree0_min_cmd[_i] = g_cmd_last[_i]; if(!g_cmd_last[_i]) break; } } }
            k_mutex_lock(&g_bus);   /* serialize the bus vs the RTOS service thread (no-op pre-kernel) */
            g_cmd_t0 = g_boot_ms;   /* the bus is held: dispatch starts */
            /* arm this context's landing pad (slot 0 = console/pre-kernel), not a global one.
             * The setjmp must live in repl()'s own frame: see the note on mon_jmp above. */
            { int _s = mon_fault_slot(); if(_s < 0) _s = 0;
              int _r = mon_setjmp(g_fault_jmp[_s]);
              g_fault_armed[_s] = 1;   /* set after the setjmp: arming first would advertise a
                                        * zeroed buffer on the very first pass, and a fault in that
                                        * window would longjmp to SP=0/PC=0 instead of resetting. */
              if (_r==0){ g_io_in_cmd = 1; dispatch(argc,argv); g_io_in_cmd = 0; g_cmd_t1 = g_boot_ms; k_mutex_unlock(&g_bus); }
              else { /* faulted: the longjmp unwound past any inner k_mutex_unlock, so the recursive
                      * g_bus count is leaked: release it, but only if this context is the owner
                      * (clearing it unconditionally could steal another thread's lock). */
                   /* The order: the PA goes off raw at once (no bus: the ISR/thread landings' own first step), the side locks
                    * are let go (a thread spinning on a leaked g_adc/g_i2c holds g_bus, so taking g_bus first could
                    * deadlock), then rf_tx_off's AT1846S writes run under g_bus (after the release they would interleave
                    * with the service thread's PLL-watchdog / RSSI / tune transactions on PB3/PB4). */
                   pa_fault_land();            /* the full trip (DAC0 + latch), not PE5/PE6 alone */
                   /* a fault inside a tick-paused command (dfu recv, sct dlraw/wflash) unwinds past its restore: SysTick would
                    * stay polled (the PA interlock, the stall + power-off supervisors and the uptime clock stopped for good)
                    * and g_io_raw would stay 1 (every evt/iocap print suppressed). Both come back here. */
                   if(!(SYSTICK_CTRL & SYSTICK_TICKINT)) SYSTICK_CTRL = SYSTICK_CSR_RUN;
                   g_io_raw = 0;
                   mon_fault_release_aux();
                   k_mutex_lock(&g_bus);       /* recursive: +1 on the faulting command's own leaked hold */
                   rf_tx_off();   /* TX safety: a fault taken mid-TX unwinds past the TX path's un-key, which would leave the PA keyed
                                   * with no auto-off net. rf_tx_off() is idempotent + un-keys on every path (DAC0->tx_off
                                   * ->PE5->PB9->antenna), so no abort route can leave the PA energized. */
                   mon_fault_land_owners(1);   /* and the ownership flags the fault unwound past */
                   mon_fault_release_bus();    /* every count this context holds, the one just taken included */
                   puts_("\n<recovered from fault #"); putdec(g_fault_count);
                   puts_(" — bad access; PA force-unkeyed; try a valid address>\n"); } }
            g_dash_chrome=0;   /* a command may have drawn its own LCD screen: force a full idle-dashboard repaint */
        }
#ifndef REPL_FAULT_LINE_KEEPS_KEYS     /* fault injection (R-C3): the console line keeps the key material */
        aesfh_wipe(line, sizeof line);   /* `hop seed <64 hex>` / `pair pw <code>` must not stay in this frame */
#endif
        if(g_proto) proto_flush();   /* framed mode: emit the whole buffered reply (incl. empty) as one envelope: the client always gets exactly one frame per command */
    }
}

/* ============================ probe + main ============================= */
/* ---- visible boot indicator: proof the firmware is running with no UART/console
 *      attached (light the LCD backlight + blink the status LED). Pins from the
 *      hardware map: PB0=LCD backlight, PE0=RX LED. */
#define GPIOA_B 0x40010800u
#define GPIOB_B 0x40010C00u
#define GPIOE_B 0x40011800u
__attribute__((unused)) static void boot_indicator_init(void){   /* kept: optional boot LED/backlight bring-up (main() uses boot_blink) */
    rcu_gpio_on(0); rcu_gpio_on(1); rcu_gpio_on(4);              /* GPIOA, GPIOB, GPIOE clocks */
    gpio_cfg(0, 7, 0x3u); gpio_cfg(1, 0, 0x3u); gpio_cfg(4, 0, 0x3u);   /* PA7 / PB0 (backlight) / PE0 (RX LED) out PP (gpio_cfg: the CR RMW masked, skip-if-unchanged) */
    REG(GPIOB_B+0x10u) = (1u<<0);                               /* BSRR: backlight ON */
}
static void boot_blink(uint32_t on){
    /* PE0 only. PA7 is not an LED: it is the audio-output enable (mon.h); do not toggle it here. */
    if(on) REG(GPIOE_B+0x10u)=(1u<<0);   /* LED on */
    else   REG(GPIOE_B+0x14u)=(1u<<0);   /* LED off */
}

/* One presence handler, two consumers. usb_cdc has a single callback slot; this chains the audio routing and the
 * console adoption rather than adding a parallel notification path.
 *
 * Console adoption: boot does not wait for USB, so USB is picked up whenever it enumerates (first plug, replug, or a
 * host that only appears minutes after boot). The console only ever switches to USB, never away: a transient suspend
 * mid-recipe must not drop the console out from under a bench run, and a dead USB simply reads as "no input".
 *
 * Note: ISR context. usb_present_update() runs from usb_cdc_poll(), which the SysTick handler calls every 1 ms, so this
 * sets flags only: no puts_, no bus access, no UI painting. The idle loop turns the flag into the visible notification. */
static void usb_present_changed(int present){
    usb_audio_route(present);                     /* the shared-jack audio routing */
    g_usb_present_last = (uint8_t)(present ? 1u : 0u);   /* so the beep snapshot can say if it was taken unplugged */
    if(present && !g_io_usb){ g_io_usb = 1; g_console_usb_new = 1; }
}

#define USB_LOCK 0xE0u                                        /* sentinel: console is USB, not a UART */

/* Replicate the stock board-init's peripheral + GPIO setup, so no "non-RF" peripheral (DAC bias, timers) or GPIO
 * that is actually an RF prerequisite differs from stock. */
/* The full stock GPIO map, per port. PC3 high = power-hold on (stock also sets PC3 high at boot). PE2/USB left
 * low here, brought up afterwards. ODR is set before CR so pins drive the stock level the instant they become
 * outputs. */
static void stock_gpio_full(void){
    REG(0x40021018u) |= 0x000063FDu;                          /* all GPIO + AFIO clocks */
    REG(0x40010004u) = (REG(0x40010004u)&~0x07000000u)|0x04000000u; /* SWJ_CFG=100 (stock) */
    REG(0x4001080Cu)=0xC401u;  REG(0x40010800u)=0x3B004B38u; REG(0x40010804u)=0x88844883u; /* GPIOA (PA8=out LOW: RF off early). PA9 nibble 8 (input-pull), as stock's CRH 0x88844883 */
    REG(0x40010C0Cu)=0x7926u;  REG(0x40010C00u)=0x3333388Bu; REG(0x40010C04u)=0x33333303u; /* GPIOB */
    REG(0x4001100Cu)=0xC328u;  REG(0x40011000u)=0x33833000u; REG(0x40011004u)=0x88384488u; /* GPIOC (PC3 HIGH, PC6=out LOW). PC12 nibble 8 (input-PD), as stock's CRH 0x88384488: PC12 = the SCT handshake line, must be input, not driven */
    REG(0x4001140Cu)=0x003Cu;  REG(0x40011400u)=0x33833338u; REG(0x40011404u)=0x33333333u; /* GPIOD (PD0 ODR bit0=0 = pull-down; PD0 is the SCT's RF_TIMING output, an input here: a pull-up would hold it high) */
    /* GPIOE (PE2 LOW). PE15 = input, pull-down (ODR bit15 0, CRH nibble 8): the D878's own state. PE15 is the
     * Bluetooth indicator (the top LED's blue): the D878 board init configures it as an input and resets it, and only
     * the BT code sets it, when the BT link state is >= 2. As an output high it would light the LED blue at every idle
     * moment. */
    REG(0x4001180Cu)=0x5F8Au;  REG(0x40011800u)=0x33333383u; REG(0x40011804u)=0x83333333u;
    REG(0x4002101Cu) |= 0x2002003Eu; REG(0x40021014u) |= 1u;  /* APB1: TIMER2-6+DAC; AHB: DMA0 */
    dac0_apc(0);                                            /* DAC0=TX APC=0 (PA off); DAC1=PA-bias cal: leave 0 (stock boots DAC1=0).
                                                              * A mid-scale DAC write here would mis-bias the PA at boot. */
}

#ifndef HYBRID_SKIP
#define HYBRID_SKIP 0x08063251u   /* default: the stock board-init function the patch skipped (Thumb +1); override with -DHYBRID_SKIP */
#endif
#ifndef HYBRID_CAP_ADDR
#define HYBRID_CAP_ADDR 0x080A0000u  /* bank1 flash page the capture writes to */
#endif
#if defined(HYBRID_USBCON) || defined(HYBRID_COOP)
/* Compact command handler for the bank0 live-stock USB console (HYBRID builds: fits the 4K b0 page). Prints route to
 * USB via g_io_usb=1 -> io_putc -> usb_cdc_putc (which polls, keeping the CDC serviced). */
static uint32_t uc_hex(const char *s){ uint32_t v=0; if(!s) return 0; if(s[0]=='0'&&(s[1]=='x'||s[1]=='X'))s+=2;
    for(;;){ char c=*s++; uint32_t d; if(c>='0'&&c<='9')d=c-'0'; else if(c>='a'&&c<='f')d=c-'a'+10;
        else if(c>='A'&&c<='F')d=c-'A'+10; else break; v=(v<<4)|d; } return v; }
static void usbcon_cmd(char *line){
    char *t[4]={0,0,0,0}; int nt=0; char *p=line;
    while(*p&&nt<4){ while(*p==' ')p++; if(!*p)break; t[nt++]=p; while(*p&&*p!=' ')p++; if(*p)*p++=0; }
    if(!nt) return;
    char *c=t[0];
    if(streq(c,"rw")){ puthex32(REG(uc_hex(t[1]))); puts_("\r\n"); }
    else if(streq(c,"rf")){
        if(nt>=3&&streq(t[1],"r")){ g_rf_ready=0; puts_("reg "); puthex(uc_hex(t[2])&0x7F,2); puts_("="); puthex(at1846_read(uc_hex(t[2])&0x7F),4); puts_("\r\n"); }
        else if(nt>=4&&streq(t[1],"w")){ at1846_write(uc_hex(t[2])&0x7F,(uint16_t)uc_hex(t[3])); puts_("ok\r\n"); }
        else { uint16_t sv=(uint16_t)((int(*)(int))0x0804cbd7u)(0);   /* stock read (reference) */
               g_rf_ready=0; uint16_t oi=at1846_read(0);              /* this firmware's read, with cpsid */
               rf_ensure();                                          /* this firmware's read without cpsid, inline (like stock) */
               RFB_BRR=RF_SCL; RFB_BRR=RF_EN; rf_byte(0x80);
               uint16_t on=rf_in16(); RFB_BSRR=RF_EN; RFB_BRR=RF_SDA;
               puts_("stk="); puthex(sv,4); puts_(" irq="); puthex(oi,4); puts_(" noirq="); puthex(on,4); puts_("\r\n"); } }
#ifndef HYBRID_COOP
    else if(streq(c,"hpi")){ puts_("GPIOD CRL="); puthex32(REG(0x40011400u)); puts_(" CRH="); puthex32(REG(0x40011404u));
        puts_(" IDR="); puthex32(REG(0x40011408u)); puts_(" ODR="); puthex32(REG(0x4001140Cu)); puts_("  (PD6=rst PD5=rdy PD8-15=data)\r\n"); }
    else if(streq(c,"rfwake")){ /* poll: IRQ windows + time, ~15s */
        puts_("polling reg0 ~15s...\r\n"); int woke=0;
        for(int tk=0;tk<3000;tk++){
            __asm__ volatile("cpsid i" ::: "memory"); g_rf_ready=0; uint16_t v=at1846_read(0x00);
            __asm__ volatile("cpsie i" ::: "memory");
            if(v==0x1846){ puts_("*** ALIVE at t="); putdec(tk); puts_(" ***\r\n"); woke=1; break; }
            for(volatile uint32_t d=0;d<600000u;d++){ if((d&0x3FFu)==0) REG(0x40003000u)=0xAAAAu; usb_cdc_poll(); } }
        __asm__ volatile("cpsid i" ::: "memory");
        if(!woke) puts_("still ffff\r\n"); }
#endif
    else puts_("cmds: rw rf d\r\n");
}
#endif
int main(void)
{
    /* First statement in main: latch why the radio booted (watchdog / brown-out / power-on / software)
     * before any init can disturb RCU_RSTSCK. Read it back with `id`. See rst_latch() in io.inc.c. */
    rst_latch();
    /* Start the reset-surviving log the moment the reset cause is latched, and before anything can fault. Its first
     * record is the boot itself with those flags, so a lockup shows as "faults ... then BOOT rst=0x.." and the cause is
     * readable after the reset rather than lost with it. Safe here: it touches only .noinit RAM (no device, no clock,
     * nothing to wait on), the rule the boot-order gate enforces for this region. */
    plog_init(g_rst_flags, 0);
    hring_init();   /* arm the .noinit HPI ring here, before audio_boot_seq streams the SCT blob
                     * and long before the deferred boot arm, so the boot arm's own sends land in it.
                     * Fill-once: the earliest bytes are the ones otherwise never seen. */
    /* install the per-unit cal substituter into the canonical SCT writer before anything can talk
     * to the SCT. Without this the hook is null and every canon record ships its captured literal. */
    sct_canon_subst_install();
#ifdef HYBRID
#ifdef HYBRID_COOP
    /* Cooperative live console (HYBRID_COOP): patched into the stock RF thread's per-iteration service call. Runs every
     * RF-service iteration; does one non-blocking USB tick + returns into the thread, so stock keeps running fully (RF
     * alive) while an interactive prompt runs on the live radio. State persists via the blob_start.c first-call guard.
     * usbcon_cmd = md/rw/rf/hpi. */
    {
        static int inited=0;                                   /* .bss, persists across ticks */
        if(!inited){
            inited=1;                                          /* one-time USB takeover (IRQs stay ON; no enum wait) */
            RCU_APB2EN |= (1u<<6);
            gpio_cfg(4, 2, 0x3u);                    /* gpio_cfg: the CR RMW masked, skip-if-unchanged */
            pin_pe2_usb(0);                          /* PE2 LOW -> USB disconnect */
            REG(0x40021010u)|=(1u<<23);                        /* APB1RST: reset USBD (take it from stock) */
            for(volatile uint32_t d=0;d<2400000u;d++){}        /* ~80ms disconnect+reset */
            REG(0x40021010u)&=~(1u<<23);
            for(volatile uint32_t d=0;d<600000u;d++){}
            usb_cdc_bringup(); g_io_usb=1;                        /* clock+enable+PE2 high */
            /* Tight enum on the first tick: the host's control transfers need fast polling; the RF thread's
             * once-per-loop tick is too slow. Block here (one-time) until configured, feeding IWDG. After
             * config, cooperative ticks are enough for I/O. RF is already alive so a ~1-2s stall is fine. */
            for(volatile uint32_t i=0;i<60000000u;i++){ usb_cdc_poll(); if(usb_cdc_configured()) break;
                if((i&0x3FFFu)==0) REG(0x40003000u)=0xAAAAu; }
        }
        usb_cdc_poll();                                        /* service enum + I/O incrementally, non-blocking */
        if(usb_cdc_configured()){
            static int banner=0; static char line[64]; static int n=0;
            if(!banner){ banner=1; puts_("\r\n[COOP live-stock console: stock RUNNING, RF alive] md rw rf hpi\r\n> "); }
            while(usb_cdc_rx_ready()){
                int ch=usb_cdc_getc();
                if(ch=='\r'||ch=='\n'){ puts_("\r\n"); line[n]=0; if(n) usbcon_cmd(line); n=0; puts_("> "); }
                else if(ch==8||ch==127){ if(n){ n--; puts_("\b \b"); } }
                else if(ch>=' '&&ch<0x7F&&n<63){ line[n++]=(char)ch; putc_((char)ch); }
            }
        }
        ((void(*)(void))HYBRID_SKIP)();                        /* the real stock RF service the patch replaced */
        return 0;
    }
#endif
#ifdef HYBRID_TCAP
    /* Post-kernel thread capture (HYBRID_TCAP): patched into the stock RF thread's per-iteration service call (RF alive,
     * post-scheduler). Read reg0 via the stock function (atomic, IRQs masked), and the first time write a one-shot capture
     * (reg0 + all GPIO) to bank1 flash via an inline bank0->bank1 FMC write (no RAM-resident routine, so no collision with
     * live RTOS task RAM). Then call the real stock service and return into the thread. */
    {
        uint16_t rid;
        __asm__ volatile("cpsid i" ::: "memory");
        rid = (uint16_t)((int(*)(int))0x0804cbd7u)(0);         /* stock reg0 read, atomic */
        if(REG(HYBRID_CAP_ADDR)!=0x1846A11Eu){                 /* one-shot: capture the first RF-thread hit, whatever reg0 is */
            uint32_t cap[40]; int c=0;
            cap[c++]=0x1846A11Eu; cap[c++]=rid;
            { static const uint32_t GB[]={0x40010800u,0x40010C00u,0x40011000u,0x40011400u,0x40011800u};
              for(int g=0;g<5;g++) cap[c++]=REG(GB[g]+0x00u);  /* CRL A-E */
              for(int g=0;g<5;g++) cap[c++]=REG(GB[g]+0x04u);  /* CRH A-E */
              for(int g=0;g<5;g++) cap[c++]=REG(GB[g]+0x08u);  /* IDR A-E */
              for(int g=0;g<5;g++) cap[c++]=REG(GB[g]+0x0Cu); }/* ODR A-E */
            cap[c++]=REG(0x40021000u); cap[c++]=REG(0x40021004u);
            cap[c++]=REG(0x40021014u); cap[c++]=REG(0x40021018u); cap[c++]=REG(0x4002101Cu);
            cap[c++]=REG(0x40010004u); cap[c++]=REG(0x40007000u); cap[c++]=REG(0x40007004u);
            cap[c++]=0xDEADBEEFu;
            /* inline bank1 FMC write (GD32F30x XL bank1: KEY1=44 STAT1=4C CTL1=50 ADDR1=54) */
            REG(0x40022044u)=0x45670123u; REG(0x40022044u)=0xCDEF89ABu;   /* unlock bank1 */
            REG(0x40022050u)|=0x2u; REG(0x40022054u)=HYBRID_CAP_ADDR; REG(0x40022050u)|=0x40u; /* PER+START */
            while(REG(0x4002204Cu)&0x1u){}
            REG(0x40022050u)&=~0x2u;
            for(int i=0;i<c;i++){
                REG(0x40022050u)|=0x1u;                                    /* PG */
                *(volatile uint16_t*)(HYBRID_CAP_ADDR+i*4u)=(uint16_t)cap[i];
                while(REG(0x4002204Cu)&0x1u){}
                *(volatile uint16_t*)(HYBRID_CAP_ADDR+i*4u+2u)=(uint16_t)(cap[i]>>16);
                while(REG(0x4002204Cu)&0x1u){}
                REG(0x40022050u)&=~0x1u;
            }
            REG(0x40022050u)|=0x80u;                                       /* lock bank1 */
        }
        __asm__ volatile("cpsie i" ::: "memory");
        ((void(*)(void))HYBRID_SKIP)();                                    /* the real stock RF service */
        return 0;
    }
#endif
#ifdef HYBRID_USBCON
    /* Bank0 live-stock USB command console (HYBRID_USBCON: full takeover + tight usb_cdc poll).
     * repl via usbcon_cmd (md/rw/ww/rf/hpi). IRQs off; stock halted at its scheduler start with board-init state intact. */
    __asm__ volatile("cpsid i" ::: "memory");
    REG(0x40003000u)=0x5555u; REG(0x40003004u)=7u; REG(0x40003008u)=0xFFFu; REG(0x40003000u)=0xAAAAu;
    RCU_APB2EN |= (1u<<6);
    REG(0x40011800u) = (REG(0x40011800u) & ~(0xFu<<8)) | (0x3u<<8);
    pin_pe2_usb(0);                                /* PE2 LOW -> disconnect */
    REG(0x40021010u) |= (1u<<23); for(volatile uint32_t d=0; d<3000000u; d++){ if((d&0x3FFu)==0) REG(0x40003000u)=0xAAAAu; }
    REG(0x40021010u) &= ~(1u<<23); for(volatile uint32_t d=0; d<1500000u; d++){}
    usb_cdc_bringup(); g_io_usb=1;
    for(volatile uint32_t i=0;i<120000000u;i++){ usb_cdc_poll(); if(usb_cdc_configured()) break;
        if((i&0x3FFF)==0) REG(0x40003000u)=0xAAAAu; }
    puts_("\r\n[live-stock console] cmds: md rw ww rf hpi\r\n> ");
    { char line[64]; int n=0;
      for(;;){
        REG(0x40003000u)=0xAAAAu; usb_cdc_poll();
        if(usb_cdc_rx_ready()){
            int ch=usb_cdc_getc();
            if(ch=='\r'||ch=='\n'){ puts_("\r\n"); line[n]=0; if(n) usbcon_cmd(line); n=0; puts_("> "); }
            else if(ch==8||ch==127){ if(n){ n--; puts_("\b \b"); } }
            else if(ch>=' '&&ch<0x7F&&n<63){ line[n++]=(char)ch; putc_((char)ch); }
            usb_cdc_flush();
        }
      }
    }
#endif
#ifdef HYBRID_USBECHO
    /* Minimal bank0 USB echo (fits the 3K b0 page). Full USB takeover, then a tight poll loop that echoes RX and
     * answers 'i' with AT1846S reg0: tests whether a bank0 + tight-poll console sustains the CDC. Never returns; IWDG
     * fed each iteration. */
    __asm__ volatile("cpsid i" ::: "memory");
    REG(0x40003000u)=0x5555u; REG(0x40003004u)=7u; REG(0x40003008u)=0xFFFu; REG(0x40003000u)=0xAAAAu;
    RCU_APB2EN |= (1u<<6);
    REG(0x40011800u) = (REG(0x40011800u) & ~(0xFu<<8)) | (0x3u<<8);
    pin_pe2_usb(0);                                /* PE2 LOW -> disconnect */
    REG(0x40021010u) |= (1u<<23);                             /* APB1RST: reset USBD */
    for(volatile uint32_t d=0; d<3000000u; d++){ if((d&0x3FFu)==0) REG(0x40003000u)=0xAAAAu; }
    REG(0x40021010u) &= ~(1u<<23);
    for(volatile uint32_t d=0; d<1500000u; d++){}
    usb_cdc_bringup(); g_io_usb=1;
    for(volatile uint32_t i=0;i<120000000u;i++){ usb_cdc_poll(); if(usb_cdc_configured()) break;
        if((i&0x3FFF)==0) REG(0x40003000u)=0xAAAAu; }
    usb_cdc_putc('U');usb_cdc_putc('S');usb_cdc_putc('B');usb_cdc_putc('!');usb_cdc_putc('\r');usb_cdc_putc('\n');
    usb_cdc_flush();
    for(;;){
        REG(0x40003000u)=0xAAAAu;                              /* IWDG */
        usb_cdc_poll();
        if(usb_cdc_rx_ready()){
            int c=usb_cdc_getc();
            if(c=='i'){ g_rf_ready=0; uint16_t v=at1846_read(0x00);
                static const char H[]="0123456789abcdef";
                usb_cdc_putc('r');usb_cdc_putc('f');usb_cdc_putc('=');
                usb_cdc_putc(H[(v>>12)&0xF]);usb_cdc_putc(H[(v>>8)&0xF]);usb_cdc_putc(H[(v>>4)&0xF]);usb_cdc_putc(H[v&0xF]);
                usb_cdc_putc('\r');usb_cdc_putc('\n');
            } else if(c>=0){ usb_cdc_putc((uint8_t)c); }        /* echo */
            usb_cdc_flush();
        }
    }
#endif
#ifdef HYBRID_USBDIAG
    /* USB-override diagnostic: full takeover attempt (reset the peripheral to clear the bootloader's
     * state, set the 48MHz clock, PE2 disconnect->reconnect pulse, usb_cdc_init), poll ~10s for enum,
     * then capture the USB + clock regs to flash and continue boot (recoverable normally). Read via
     * `md 0x080A0000`: says whether the clock is 48MHz, the peripheral runs, and the host sends SOF. */
    __asm__ volatile("cpsid i" ::: "memory");
    REG(0x40003000u)=0x5555u; REG(0x40003004u)=7u; REG(0x40003008u)=0xFFFu; REG(0x40003000u)=0xAAAAu;
    RCU_APB2EN |= (1u<<6);                                      /* GPIOE clock */
    REG(0x40011800u) = (REG(0x40011800u) & ~(0xFu<<8)) | (0x3u<<8); /* PE2 out PP */
    pin_pe2_usb(0);                                 /* PE2 LOW -> USB disconnect */
    REG(0x40021010u) |= (1u<<23);                              /* APB1RST: assert USBD peripheral reset */
    for(volatile uint32_t d=0; d<3000000u; d++){ if((d&0x3FFu)==0) REG(0x40003000u)=0xAAAAu; } /* ~100ms */
    REG(0x40021010u) &= ~(1u<<23);                             /* release USBD reset */
    for(volatile uint32_t d=0; d<1500000u; d++){}
    usb_cdc_bringup();                                            /* clock + USBDEN + CNTR + PE2 high (reconnect) */
    g_io_usb=1;
    uint32_t cfg=0;
    for(volatile uint32_t i=0;i<120000000u;i++){ usb_cdc_poll(); if(usb_cdc_configured()){cfg=1;break;}
        if((i&0x3FFF)==0) REG(0x40003000u)=0xAAAAu; }
    { uint32_t cap[16]; int c=0;
      cap[c++]=0x05BD1A6Eu;                                    /* magic */
      cap[c++]=cfg;                                            /* 1 = enumerated+configured */
      cap[c++]=REG(0x40021004u);                               /* RCU_CFG0 (USBDPSC[23:22], SYSCLK cfg) */
      cap[c++]=REG(0x4002101Cu);                               /* APB1EN (USBDEN=bit23) */
      cap[c++]=REG(0x40021000u);                               /* RCU_CTL (PLL/HXTAL ready) */
      cap[c++]=(uint32_t)(*(volatile uint16_t*)0x40005C40u);   /* USB_CNTR */
      cap[c++]=(uint32_t)(*(volatile uint16_t*)0x40005C44u);   /* USB_ISTR */
      cap[c++]=(uint32_t)(*(volatile uint16_t*)0x40005C48u);   /* USB_FNR (frame#; nonzero => host SOF => the bus has seen the device) */
      cap[c++]=(uint32_t)(*(volatile uint16_t*)0x40005C4Cu);   /* USB_DADDR (host-assigned addr if enumerated) */
      cap[c++]=REG(0x40011808u);                               /* GPIOE ODR (PE2 level) */
      cap[c++]=0xDEADBEEFu;
      ramfunc_flash_wrblock(0x080A0000u, cap, c);
    }
    __asm__ volatile("cpsie i" ::: "memory");
    ((void(*)(void))HYBRID_SKIP)(); return 0;                  /* continue boot -> recover normally */
#endif
#ifdef HYBRID_REPL
    /* Live-stock console (HYBRID_USBCON REPL): reached via a patched bl at the stock board-init's scheduler start (which
     * never returns anyway). Full USB takeover (APB1RST reset + PE2 disconnect pulse) enumerates this CDC on the radio's
     * native USB. Then run the full monitor REPL. IRQs stay off (enabling them there lets the SysTick ISR attempt a context
     * switch before the scheduler is up -> freeze). So stock is halted at its scheduler start but its board-init state
     * (SCT booted, all peripherals configured) is intact: interactive `rf`/`md`/`rw`/`sct`/`hpi` poke of the real stock
     * context. wait_key feeds the IWDG; repl() never returns. */
    REG(0x40003000u)=0x5555u; REG(0x40003004u)=7u; REG(0x40003008u)=0xFFFu; REG(0x40003000u)=0xAAAAu; /* IWDG slow (~26s) */
#ifdef HYBRID_REPL_UART
    /* Option 3: talk on USART0/PB6-PB7 (needs a serial adapter wired there). IRQs on from the start. */
    __asm__ volatile("cpsie i" ::: "memory");
    uart_init(&UARTS[0], 115200u);
    g_io_usb=0; g_active_uart=0; g_ubase=UARTS[0].base;
#else
    /* Option 2 (default): talk on the radio's native USB CDC (/dev/ttyACM).
     * Enumerate with IRQs off for clean timing; the host already saw the bootloader's USB, so force a
     * re-enumeration with a PE2 (D+ soft-connect pullup) disconnect pulse first. */
    __asm__ volatile("cpsid i" ::: "memory");                  /* IRQs off during enum */
    RCU_APB2EN |= (1u<<6);                                      /* GPIOE clock */
    REG(0x40011800u) = (REG(0x40011800u) & ~(0xFu<<8)) | (0x3u<<8); /* PE2 output PP */
    pin_pe2_usb(0);                                 /* PE2 BRR = LOW -> USB disconnect */
    REG(0x40021010u) |= (1u<<23);                              /* APB1RST: reset the USBD peripheral (clear bootloader state) */
    for(volatile uint32_t d=0; d<3000000u; d++){ if((d&0x3FFu)==0) REG(0x40003000u)=0xAAAAu; } /* ~100ms disconnect+reset */
    REG(0x40021010u) &= ~(1u<<23);                             /* release USBD reset */
    for(volatile uint32_t d=0; d<1500000u; d++){}
    usb_cdc_bringup();                                            /* raises PE2 -> reconnect -> host re-enumerates */
    g_io_usb=1;
    for(volatile uint32_t i=0;i<120000000u;i++){ usb_cdc_poll(); if(usb_cdc_configured()) break;
        if((i&0x3FFF)==0) REG(0x40003000u)=0xAAAAu; }          /* wait for enum (feed IWDG) */
    /* Post-config: keep servicing USB ~3s so the host finishes CDC interface setup + opens the port
     * before repl() starts; otherwise the device enumerates then drops (repl does not poll fast enough
     * during the trailing control transfers). */
    for(volatile uint32_t i=0;i<180000000u;i++){ usb_cdc_poll(); if((i&0x3FFF)==0) REG(0x40003000u)=0xAAAAu; }
    /* Keep IRQs off: the AT1846S does not wake via ISR/timing, so enabling them buys nothing and can freeze
     * the console. repl() runs with stock halted at its scheduler start but its board-init state (SCT
     * booted, peripherals configured) intact: a stable interactive poke of the stock context. */
#endif
    puts_("\r\n[LIVE-STOCK console] IRQs on; RF wakes via stock ISRs. Try `rf id` (poll it a few times).\r\n");
    repl();                                                    /* never returns; wait_key feeds IWDG + polls USB */
    return 0;
#endif
    /* HYBRID: reached only via a patched jump from the stock board-init (replacing the main-loop call). The stock's real
     * board-init has run, so RF is powered + inited. Do not touch PA8/PC6 or run this firmware's board-init: just read the
     * AT1846S (from the stock's setup) + bring up the console. If reg0=0x1846 here, the stock's init works and this read
     * works, so a failure elsewhere is in this firmware's init. */
    /* RF alive-check. Reached via the patched bl in the stock board-init right after its RF read, with this blob's
     * RAM in the free region (stock intact) so it can safely return into board-init.
     *   reg0 == 0x1846  -> RF is alive under the stock's init and this read works -> return so board-init
     *                      resumes and the radio boots to its normal UI (a real screen).
     *   reg0 != 0x1846  -> halt here -> the radio stays at the AnyTone logo.
     * So the boot outcome itself is the readback: "normal screen" = RF alive, "logo" = RF dead. */
    /* Use the stock's own read function (Thumb +1), no rf_ensure/bus-reconfig, and poll it like the stock's init
     * does (~200x, 5ms). If it ever returns 0x1846 the RF is genuinely alive. */
#ifdef HYBRID_NOIRQ
    __asm__ volatile("cpsid i" ::: "memory");               /* no-IRQ test: interrupts off for the whole poll */
#endif
    { int r0=0; for(int i=0;i<3000;i++){                    /* poll up to ~15s: AT1846S PLL lock can be slow */
#ifndef HYBRID_NOIRQ
        __asm__ volatile("cpsid i" ::: "memory");           /* mask IRQs only around the bit-bang (clean timing) */
#endif
#ifdef HYBRID_OURREAD
        g_rf_ready=0; r0 = at1846_read(0x00);               /* this firmware's read (configs PB3/4/5 itself): rules out a stock-read confound */
#else
        r0 = ((int(*)(int))0x0804cbd7u)(0);                 /* stock read reg0 */
#endif
#ifndef HYBRID_NOIRQ
        __asm__ volatile("cpsie i" ::: "memory");           /* re-enable so timers/tasks run between reads */
#endif
        if(r0==0x1846) break;
        for(volatile uint32_t d=0; d<600000u; d++){ if((d&0x3FFu)==0) REG(0x40003000u)=0xAAAAu; } /* ~5ms */
      }
#ifdef HYBRID_NOIRQ
      __asm__ volatile("cpsie i" ::: "memory");
#endif
#ifdef HYBRID_CAPTURE
      if(1){                                                /* capture: always record reg0 (alive or dead) -> unambiguous per run */
#else
      if(r0==0x1846){                                       /* RF alive (stock read) */
#endif
#ifdef HYBRID_CONSOLE
        /* Console jump: RF alive under stock init. Fully reset the USB peripheral (wipe stock's leftover state),
         * then bring up usb_cdc fresh and stream the live alive-state + this firmware's own rf id. Without the
         * USB reset the dump fails to enumerate. IRQs off (polled USB), IWDG maxed. */
        __asm__ volatile("cpsid i" ::: "memory");
        REG(0x40003000u)=0x5555u; REG(0x40003004u)=7u; REG(0x40003008u)=0xFFFu; REG(0x40003000u)=0xAAAAu;
        REG(0x40021010u) |= (1u<<23);                       /* RCC_APB1RST: assert USBD reset */
        for(volatile uint32_t z=0;z<200000u;z++){}
        REG(0x40021010u) &= ~(1u<<23);                      /* release USBD reset -> clean peripheral */
        for(volatile uint32_t z=0;z<200000u;z++){}
        g_io_usb = 1; usb_cdc_bringup();
        for(volatile uint32_t i=0;i<80000000u;i++){ usb_cdc_poll(); if(usb_cdc_configured()) break; if((i&0x3FFF)==0) REG(0x40003000u)=0xAAAAu; }
        { static const uint32_t A[]={
            0x40010800,0x40010804,0x4001080C, 0x40010C00,0x40010C04,0x40010C0C,
            0x40011000,0x40011004,0x4001100C, 0x40011400,0x40011404,0x4001140C,
            0x40011800,0x40011804,0x4001180C, 0x40021000,0x40021004,0x40021014,0x40021018,0x4002101C,
            0x40010004,0x40007000,0x40007004 };
          static const char *L[]={"A_CRL","A_CRH","A_ODR","B_CRL","B_CRH","B_ODR","C_CRL","C_CRH","C_ODR",
            "D_CRL","D_CRH","D_ODR","E_CRL","E_CRH","E_ODR","RCC_CTL","RCC_CFG","AHBEN","APB2EN","APB1EN",
            "AFIO_MAP","PMU_CTL","PMU_CS"};
          for(;;){
            puts_("\r\n==ALIVE-STATE (stock board-init)==\r\n");
            for(unsigned k=0;k<23;k++){ puts_(L[k]); puts_("="); puthex32(REG(A[k])); puts_("\r\n"); }
            g_rf_ready=0; puts_("our_rf_id="); puthex(at1846_read(0x00),4);
            puts_("  stock_rf_id="); puthex((uint16_t)((int(*)(int))0x0804cbd7u)(0),4); puts_("\r\n");
            for(volatile uint32_t d=0; d<10000000u; d++){ usb_cdc_poll(); if((d&0x3FFF)==0) REG(0x40003000u)=0xAAAAu; }
          }
        }
#endif
#ifdef HYBRID_CAPTURE
        /* RF confirmed alive under the stock's full board-init. Capture the exact live peripheral state into
         * spare bank1 internal flash (0x080A0000) so the monitor can read it back (rw) and diff it. IRQs off,
         * IWDG max. Bank1 FMC regs: KEY1=44 STAT1=4C CTL1=50 ADDR1=54 (GD32F30x XL). */
        __asm__ volatile("cpsid i" ::: "memory");
        REG(0x40003000u)=0x5555u; REG(0x40003004u)=7u; REG(0x40003008u)=0xFFFu; REG(0x40003000u)=0xAAAAu;
        { uint32_t cap[40]; int c=0;
          g_rf_ready=0; uint16_t rid=at1846_read(0x00);
          cap[c++]=0x1846A11Eu; cap[c++]=rid;
          static const uint32_t GB[]={0x40010800,0x40010C00,0x40011000,0x40011400,0x40011800};
          for(int g=0;g<5;g++) cap[c++]=REG(GB[g]+0x00);   /* CRL */
          for(int g=0;g<5;g++) cap[c++]=REG(GB[g]+0x04);   /* CRH */
          for(int g=0;g<5;g++) cap[c++]=REG(GB[g]+0x08);   /* IDR */
          for(int g=0;g<5;g++) cap[c++]=REG(GB[g]+0x0C);   /* ODR */
          cap[c++]=REG(0x40021000); cap[c++]=REG(0x40021004);           /* RCC CTL, CFGR */
          cap[c++]=REG(0x40021014); cap[c++]=REG(0x40021018); cap[c++]=REG(0x4002101C); /* AHB/APB2/APB1 EN */
          cap[c++]=REG(0x40010004);                                     /* AFIO MAPR */
          cap[c++]=REG(0x40007000); cap[c++]=REG(0x40007004);           /* PMU CTL, CS */
          cap[c++]=0xDEADBEEFu;
          /* Write the block to the capture page (the blob runs from bank1, so it can erase bank0: dual-bank cannot
           * erase the executing bank). Survives the monitor reflash (per-page erase). */
          ramfunc_flash_wrblock(HYBRID_CAP_ADDR, cap, c);
          if(REG(HYBRID_CAP_ADDR)==0x1846A11Eu){ ((void(*)(void))HYBRID_SKIP)(); return 0; } /* write OK -> boot to the channel screen */
        }
        for(;;){ REG(0x40003000u)=0xAAAAu; }   /* write failed -> halt at logo */
#endif
#ifdef HYBRID_DUMP
        /* RF confirmed alive under the stock's full board-init. Draw the stock's live GPIO output state on the LCD so it
         * can be read off the screen and diffed against this firmware's. IRQs off (stay out of the stock RTOS), IWDG
         * to max, re-init the LCD, draw the 5 port ODRs + clocks + a live rf id, then loop kicking the watchdog so it
         * stays on screen. */
        __asm__ volatile("cpsid i" ::: "memory");
        REG(0x40003000u)=0x5555u; REG(0x40003004u)=7u; REG(0x40003008u)=0xFFFu; REG(0x40003000u)=0xAAAAu; /* IWDG ~26s */
        lcd_init();
        { static const uint32_t A[]={0x4001080C,0x40010C0C,0x4001100C,0x4001140C,0x4001180C,0x40021018,0x4002101C};
          static const char PN[]="ABCDE";
          static const char H[]="0123456789ABCDEF";
          for(int k=0;k<7;k++){
            uint32_t v=REG(A[k]); char b[16]; int p=0;
            if(k<5){ b[p++]=PN[k]; } else { b[p++]=(k==5)?'2':'1'; b[p++]='E'; }
            b[p++]='=';
            for(int n=28;n>=0;n-=4) b[p++]=H[(v>>n)&0xF];
            b[p]=0;
            lcd_fill_rect(0,10+k*14,LCD_W,13, RGB(0,0,40));
            lcd_text(4,12+k*14,b, RGB(0,255,180), RGB(0,0,40));
          }
          g_rf_ready=0; uint16_t rid=at1846_read(0x00);
          { char b[12]; int p=0; b[p++]='R';b[p++]='F';b[p++]='=';
            for(int n=12;n>=0;n-=4) b[p++]=H[(rid>>n)&0xF]; b[p]=0;
            lcd_fill_rect(0,10+7*14,LCD_W,13, RGB(40,0,0));
            lcd_text(4,12+7*14,b, RGB(255,255,0), RGB(40,0,0)); }
        }
        for(;;){ REG(0x40003000u)=0xAAAAu; }   /* hold the screen, keep watchdog fed */
#endif
#ifdef HYBRID_TESTOURS
        /* The chip is confirmed alive. Now test this firmware's own read routine on it. If it also reads 0x1846, the
         * bus/pin/bit-bang code is correct and a monitor failure is purely init/power. If it reads !=0x1846 on a
         * known-alive chip, the read code (rf_ensure/timing) is the bug. Encoded in the boot outcome: boot normally
         * only if this read also succeeds; else halt at the logo. */
        g_rf_ready = 0;                                     /* force our bus (re)config */
        if(at1846_read(0x00) != 0x1846){ for(;;){ REG(0x40003000u)=0xAAAAu; } }  /* this read failed -> logo */
#endif
#ifdef HYBRID_OURINIT
        /* Chip confirmed alive. Run this firmware's full bring-up on the live chip, then re-read. Stays 0x1846 -> the
         * init is safe (a monitor problem is missing prior context). Goes FFFF -> rf_poweron/rf_init kills a working
         * chip (a concrete fixable bug). Encoded in the boot outcome: channel screen = safe, logo = kills it. */
        rf_poweron(); rf_init(); g_rf_ready = 0;
        if(at1846_read(0x00) != 0x1846){ for(;;){ REG(0x40003000u)=0xAAAAu; } }  /* this init killed it -> logo */
#endif
        ((void(*)(void))HYBRID_SKIP)();                     /* run the skipped board-init function then resume -> normal boot */
        return 0;
      } }
    for(;;){ REG(0x40003000u)=0xAAAAu; }                    /* RF dead -> halt at the logo */
#else
    /* One power-up, one SCT reset, as stock (which pulses PD6 once): no clean-state probe or extra rf_poweron here
     * before audio_boot_seq, which powers up and resets the SCT itself in stock order. The stock GPIO map, then the rails
     * only: cal_boot_load and the boot screen need clocks/rails, nothing here needs the SCT or the AT1846S. The chip-ID
     * check (g_rf_final, E_RF_ID) is audio_boot_seq's, after its AT1846S reset preamble. */
    stock_gpio_full();
    /* Open the quiet window here, not in audio_boot_seq. stock_gpio_full has just written stock's GPIOE ODR, whose
     * PE3 = 1 is the speaker amp gate on, and the AT1846S bring-up that follows feeds AFOUT into that live amp (analog
     * static at boot). audio_quiet_begin() saves the state it found and audio_quiet_end() puts it back byte-for-byte,
     * so this can only remove noise. */
    audio_quiet_begin();
    rf_rails_on();
    /* the boot console: ui_boot_begin paints the banner and then each audio_boot_seq step reports itself with
     * its own elapsed ms (or the CICADA splash, see below). lcd_init happens inside it. */
    { uint32_t uid = *(volatile uint32_t*)0x1FFFF7E4u ^ *(volatile uint32_t*)0x1FFFF7E8u
                   ^ *(volatile uint32_t*)0x1FFFF7ECu;
      char sn[20]; const char *h="0123456789ABCDEF"; int p=0;
      sn[p++]='S'; sn[p++]='/'; sn[p++]='N'; sn[p++]=' ';
      for(int i=7;i>=0;i--) sn[p++]=h[(uid>>(i*4))&0xF];
      sn[p]=0;
      /* Scan the front panel before the screen exists: the held key decides what the screen shows. Hold MENU
       * (GREEN) at power-on for the per-step boot console; otherwise the CICADA splash owns the boot.
       * A level scan, necessarily: km_poll() is edge-triggered and wants two agreeing samples, so at boot (with
       * no previous state) it reports nothing for a key already down.
       * Also reports any held key, because "hold PTT + top button at power-on" is the documented recovery
       * gesture, and without this a failed recovery and a mistimed press would look identical. GPIO only, no
       * device wait, so the pre-USB boot-order rule is untouched. */
      char held[40];
      int nheld = km_scan_held(held, sizeof held);
      int verbose = km_held_has(held, "GREEN");
      ui_boot_begin(BUILD_VER_SHOWN, sn, verbose);   /* "<hash> FAULT" on a fault build */
      if(nheld > 0){
          ui_boot_note("KEY HELD", held, UI_HI);      /* no-op unless verbose */
          puts_("boot: KEY HELD "); puts_(held);
          puts_(verbose ? "  (MENU -> boot log)\n" : "\n");
      } }
    ui_boot_step("CAL LOAD");
    cal_boot_load();                                          /* eager per-unit cal read from NAND: all cal loaded from hardware as one boot step (not lazily) */
    ui_boot_done(1);
    /* ===== Boot-time audio init: runs before usb_cdc_bringup (see the note at that call). Matches stock: SCT/audio
     * inited during boot, in order. Records outcome + full hwsnap for `audio bootstate`. Touches only PE3-6/PC4/GPIOD
     * (not the USB pins PA11/PA12/PE2). Gated by g_boot_audio. */
    /* No IWDG configuration here: wdt_start() (io.inc.c) writes PSC and RLD itself before starting, the one
     * source of the period. The boot feeds below are no-ops until it runs (reloading a stopped IWDG does nothing). */
    if(g_boot_audio){
        /* Every boot inits the SCT as a DMR boot does, whatever the selected channel. An FM channel gets stock's analog
         * SCT state (0x3c C2 / 0x7a withheld) from the warm DMR->FM switch the FM boot ends with (below +
         * boot_arm_service), the same records the button path sends. Do not boot the SCT analog-flavoured: the radio
         * would sit in analog from the RTOS start with the SCT in its boot-replay state, where squelch_poll drives PA7
         * from the AT1846S noise metric (it ignores the quiet window): static at boot. */
        audio_boot_seq();                                     /* full stock-order init at boot (boot-safe: puts_ guarded, no usb_cdc). ~5s. */
        /* the RF probe reports itself into the boot log (after audio_boot_seq, which makes the chip-ID check and
         * sets g_rf_final). */
        { static const char H[]="0123456789ABCDEF"; char b[16]; int p=0;
          b[p++]=H[(g_rf_final>>12)&0xF]; b[p++]=H[(g_rf_final>>8)&0xF];
          b[p++]=H[(g_rf_final>>4)&0xF];  b[p++]=H[g_rf_final&0xF]; b[p++]=' ';
          if(g_rf_final==0x1846){ b[p++]='A';b[p++]='L';b[p++]='I';b[p++]='V';b[p++]='E'; }
          else { b[p++]='D';b[p++]='E';b[p++]='A';b[p++]='D'; }
          b[p]=0;
          ui_boot_note("AT1846S", b, g_rf_final==0x1846?UI_HI:UI_RED); }
        hring_rearm();   /* the blob is streamed; start the capture here so the ring holds the
                          * deferred boot arm, not 1024 bytes of SCT firmware. */
        wdt_kick_now();                             /* feed IWDG after the long init */
    } else {
        /* audio_boot_seq owns the close of the quiet window. If it is gated off, nothing else would
         * ever restore the amp and the radio would boot permanently silent, so close it here. */
        audio_quiet_end();
    }
    /* USB comes up after cal_boot_load and audio_boot_seq: measured, not assumed. Bringing it up earlier (so a hang in
     * those steps could not stop enumeration) corrupts enumeration: audio_boot_seq streams the SCT blob, and the HPI
     * byte strobes are cpsid-atomic; they defer SysTick often enough, for long enough, that USB is starved exactly
     * while the host is asking for descriptors. Measured at 1 reboot in 20: "can't read configurations, error -110",
     * the device coming up as a bare 0483:5740 with no manufacturer/product/serial, unaddressable by every tool. You
     * cannot poll from a tick you keep disabling.
     * So this order stays: the hang exposure is theoretical (never observed); the enumeration corruption is measured.
     * check_boot_order allows exactly these two calls before USB, and still refuses any new device-waiting call (R-B8). */
    ui_boot_step("USB CDC");
    usb_cdc_bringup();                                          /* native USB CDC -> /dev/ttyACM0 (drives PE2 high) */
    systick_1ms_start();   /* immediately: PE2 is now high, so the host starts enumerating
                            * this instant. From here the 1 ms tick services USB, so every remaining
                            * boot step (CHAN + CFG reaches the AT1846S and NAND) can block without
                            * the host being left unanswered. See systick_1ms_start() in io.inc.c. */
    usb_cdc_on_present(usb_present_changed);                 /* audio routing and console adoption: see the note there */
    for(uint32_t i=0;i<NUARTS;i++) uart_init(&UARTS[i], 115200u);
    ui_boot_done(1);
    ui_boot_step("CHAN + CFG");
    chan_boot();        /* scan the channel store + the selected slot; arm the knob. Flash reads only: no tune. */
    radio_cfg_load();   /* restore mode/enc/cc/pwr/freq/seed. The per-channel fields here (khz/mode/enc/cc/pl)
                         * are the migration's input; the selected channel (chan_boot_apply, after prefs_load) wins. */
    /* The selected channel is the one source of the frequency: chan_boot_apply sets g_cur_khz and tunes it in one
     * place (do not make the RFIC follow radio_cfg's frequency separately). */
    /* Restore the FH band plan. Variable writes only (it reads the store and validates), so it cannot stall boot. A stored
     * range this build would refuse is rejected whole, leaving the defaults, and says so in the boot log.
     * It deliberately does not retune: hopping tunes to the derived channel on the first `hop step/run/auto`. Loading a
     * hopset is not the same as entering it. */
    bandplan_load(1);   /* boot: mastership initialised on every path */
    v3lease_load();     /* resume the v3 over counter above every index a previous boot may have used,
                         * and restore the role. Flash read only: no device, cannot stall boot (R-B8). */
    radio_cfg_role_reconcile();   /* the role stored with the seed wins (an unconfirmed pairing abandoned by a
                                   * power-off). Only on a mismatch; no device (R-B8). */
    /* Restore the menu settings. The order is load-bearing, twice over:
     *  - rid_load() first and explicitly. It is normally lazy (rid_name()/rid_dmr_id() call it on first touch), and it
     *    overwrites g_dmr_id/g_dmr_tg/g_dmr_grp from RID_CFG. Left lazy, it would fire at some arbitrary later moment
     *    and silently undo whatever prefs_load restored.
     *  - prefs_load() after radio_cfg_load(), so a value the operator set in the menu wins over the same field in
     *    RC_CFG. They are written together by settings_save_all() and so agree; the order only decides a first boot
     *    after upgrade, where RC_CFG exists and prefs does not.
     * prefs_load performs variable writes only (settings_apply.inc.c's stated invariant), so it touches no device and
     * cannot stall boot: boot never waits on hardware. */
    rid_load();
    call_wire_init();   /* before any RX: call_rx_lc runs on the LC hot path and must not
                         * lazily initialise there (rid_dmr_id() can touch the store). rid_load()
                         * above has just resolved the DMR id it needs. */
    /* These three inits write only zeros into statics the C startup has already zero-filled, so calling them changes
     * nothing today; they are called anyway, so the day one of them gets a nonzero default (a lockout window, a
     * starting stratum) the zero-fill coincidence does not silently stop being equivalent. (pair_pol_init sets phase =
     * PAIR_IDLE, which is 0.) */
    pair_wire_init();
    ctlb_rx_init(&g_ctlb_rx);
    settings_defer_clear();
    prefs_load();
    /* The net identity: after the menu prefs restored the DMR ID and the role was reconciled with the stored key, so a
     * migration freezes the ID the radio really uses. A store read, and once per migration a write; no device. */
    nid_boot();
    /* The selected channel, last of the stores, so it wins over each of their copies of its fields: the migration
     * (an empty store: the default channels, each with the values the loads above just restored), then its fields as
     * variable writes and the tune. */
    chan_boot_apply();
    ui_boot_done(1);

    /* The clock, and the one thing that can discipline it. rtc_boot() is here and not earlier for two gated reasons: it
     * must follow usb_cdc_bringup (check_boot_order), and every wait inside it is bounded (check_wait_budgets). It
     * touches only the backup domain (no SCT, no RFIC, no codec), so it is not in the device-waiting family that rule
     * is really about.
     * Why it matters that this is automatic: the whole hop schedule derives from this clock, and a stopped RTC reads the
     * same constant on both radios, so their schedules then agree perfectly: the failure is invisible exactly where it
     * is worst. A failure here is therefore loud. */
    ui_boot_step("CLOCK + GPS");
    { int rs = rtc_boot();
      ui_boot_note("RTC", rs==1?"LSE 32768":rs==2?"LSI 40k":"STOPPED", rs?UI_HI:UI_RED);
      if (!rs) { fault_note(E_RTC_WRITE, 0, 0, 3); ui_notify(UI_WARN, "RTC STOPPED - NO TIME"); } }
    /* GPS: enables the USART1 RBNE vector and nothing more. It never waits on the receiver: if no
     * AT6558 answers, `gps` reports irq=0 and the radio is otherwise unaffected. */
    gps_uart_start();
    /* BT: opens UART3 and arms its receive vector; sends nothing here. The module's probe and the
     * Bluetooth setting are run by bt_service() from the service loop, never by boot (R-B8). */
    bt_uart_start();
    ui_boot_done(1);
    /* The boot log is complete here: everything below this point waits on the operator (a USB enumeration or a
     * keypress), so its duration is not boot cost and must not land in TOTAL. `rf` prints the AT1846S bring-up words
     * over serial with their interpretation (rf.inc.c); the LCD has no second copy. */
    ui_boot_end();
    tone_boot();   /* power-up chime. A request: the SCT is brought up by the deferred arm, after
                    * boot returns, so tone_poll() holds this until g_sct_loaded is true rather than
                    * sounding it into a baseband that is not running yet. Boot itself never waits. */
    /* Boot never waits for USB. USB is detected at any time and does not affect boot.
     *
     * A boot that spins until USB enumerates (or a UART key arrives) with no timeout never leaves that loop on a radio
     * powered from battery with no host: no REPL, no keypad, no idle screen, no mode arm.
     *
     * So boot completes straight through. The console defaults to UART0 (writing to a UART nobody is listening to is
     * harmless) and USB is adopted the moment it enumerates, whenever that happens, via the presence callback above.
     * Nothing blocks on a host that may never arrive. usb_cdc_putc drops instead of spinning when no host is attached,
     * so output before/without USB cannot stall either. */
    boot_blink(1);                                            /* bring-up done: LEDs solid */
    g_active_uart = 0; g_ubase = UARTS[0].base;               /* default console: UART0, always present */
    g_io_usb = usb_cdc_configured() ? 1u : 0u;                /* ...unless USB already enumerated during boot */
    g_console_ready = 1;                                      /* puts_ is safe from here */
    ui_notify(UI_INFO, g_io_usb ? "CONSOLE USB" : "CONSOLE UART0");
    { const char *banner = "\r\n[D868/878 monitor] ready. USB attaches whenever you plug it in.\r\n";
      for(uint32_t i=0;i<NUARTS;i++){ const char*b=banner; while(*b) uart_putc(UARTS[i].base,*b++); } }
    /* Arm whatever mode the radio was in before the reboot. radio_cfg_load restores g_mode/enc/cc/freq as settings,
     * and without this nothing acts on them: the radio would come up idle (the screen claiming DMR, a manual PTT keying
     * a bare carrier, nothing decoded at either end).
     *
     * Placed here deliberately: after the console has locked, so the boot log and the console race are finished, and
     * before the RTOS starts. It is the non-blocking arm request only; it does not enter a listen loop, so the REPL
     * comes up normally and bench recipes that expect a quiet prompt are unaffected. An FM channel takes this same arm
     * and then the warm switch (the branch below). */
    if(g_rc_loaded && g_mode == MODE_DMR && g_rf_final == 0x1846){
        /* Hold the quiet window open across the arm. The deferred arm reprograms the SCT and the codec (25 fields
         * incl. 7 codec relay writes) with the amp already restored on, which is audible as noise just before the main
         * screen loads. Re-open here; the service loop closes it the moment the arm stops being pending, so retries
         * stay covered. begin/end are save-and-restore, so the amp still ends up exactly as it was. */
        audio_quiet_begin();
        g_boot_arm_pending = 1;          /* performed by t_service: see boot_arm_service() in
                                          * mode_dmr.inc.c for why it must not happen here. */
        puts_("boot: saved mode DMR on "); putdec(g_cur_khz);
        puts_(g_enc_on ? " kHz (AES)" : " kHz (CLEAR)");
        puts_(" — arming on the service thread once the console is live\n");
    } else if(g_mode == MODE_ANALOG && g_rf_final == 0x1846){
        /* A power-up into FM is a DMR boot, then the warm switch (R-R7). Stock's boot loads the same SCT for every
         * channel type and then converges the selected channel; here: the same deferred boot arm a DMR channel takes (the
         * D878 cold entry, under the held quiet window), and boot_arm_service ends it with hw_set_mode(MODE_ANALOG), the one
         * mode switch, warm, because the arm just stamped sct_in_dmr_valid() (a ~100 ms switch whose SCT 0x10 unmutes
         * HPL). The radio is in DMR until then, as on a DMR boot, so the analog services (squelch_poll's PA7 gate, the FM
         * event reader) stand off across the arm.
         * Do not run only rf_ana_rx_entry on an FM boot (no SCT entry at all): the radio would sit in analog with the amp
         * under squelch_poll from the RTOS start (static before the boot tone), and the first engine converge would push
         * the boot's whole DMR-shaped shadow into the FM SCT. The receive entry (the squelch, the analog map, the STE
         * detector) is the switch's own fm_s_rx_entry. */
        mon_set_mode(MODE_DMR);
        audio_quiet_begin();
        g_boot_arm_to_fm = 1;
        g_boot_arm_pending = 1;          /* performed by t_service, as the DMR boot arm above */
        puts_("boot: saved channel FM on "); putdec(g_cur_khz);
        puts_(" kHz — the DMR boot arm first, then the warm switch to FM (service thread)\n");
    }
    if(!g_boot_arm_pending) g_boot_arm_done = 1u;   /* no boot arm queued (no RF): nothing for a tone to wait for */

    /* Default-on RTOS with an escape hatch: the preemptive kernel auto-starts after a ~2 s window in which pressing ESC
     * keeps the monitor single-threaded. The escape is checked in single-thread mode (console works), so it is a reliable
     * recovery path if a kernel change ever misbehaves: boot, press ESC, and the plain monitor is back with no reflash.
     * `kernel start` still works from the single-thread fallback. All bring-up above ran single-threaded (like stock's
     * pre-osKernelStart init); the kernel takes over only for steady state. */
    /* First drain any stale RX until the line is quiet: USB buffers can hold leftover bytes across the reboot, which
     * would otherwise trip the escape. Draining first means the escape triggers only on a deliberate keypress.
     * DWT-cycle-time-based. */
    DWT_DEMCR |= DEMCR_TRCENA; DWT_CTRL |= DWT_CYCCNTENA;       /* ensure the cycle counter is running */
    { uint32_t start=DWT_CYCCNT, last=start, last_feed=start, quiet_ms=0;
      while((uint32_t)(DWT_CYCCNT - start) < BOOT_RX_DRAIN_MAX_MS*CYCLES_PER_MS){
          usb_cdc_poll();
          uint32_t now=DWT_CYCCNT;
          if((uint32_t)(now-last_feed) >= BOOT_IWDG_FEED_MS*CYCLES_PER_MS){ last_feed=now; wdt_kick_now(); }
          if(io_rx_ready()){ (void)io_getc(); last=now; quiet_ms=0; }
          else if((uint32_t)(now-last) >= CYCLES_PER_MS){ last=now; if(++quiet_ms>=BOOT_RX_DRAIN_QUIET_MS) break; }
      } }
    tape_arm_fault();   /* the SCT fault tape is armed on every boot (after the SCT boot load): sct.inc.c */
    puts_("\nRTOS auto-starts in ~2s — press ESC now to stay SINGLE-THREADED (recovery)...\n");
    { int escape=0;
      uint32_t start=DWT_CYCCNT, last_feed=start;
      while((uint32_t)(DWT_CYCCNT - start) < BOOT_ESCAPE_WINDOW_MS*CYCLES_PER_MS){
          usb_cdc_poll();
          uint32_t now=DWT_CYCCNT;
          if((uint32_t)(now-last_feed) >= BOOT_IWDG_FEED_MS*CYCLES_PER_MS){ last_feed=now; wdt_kick_now(); }
          /* Require the ESC key specifically (not "any key"): merely connecting a console enumerates USB
           * and the client's sync bytes (\n / ping) would trip "any key" -> spurious single-thread. ESC
           * (0x1B) is deliberate and not sent by mon_client, so a normal connect lets the RTOS auto-start;
           * only a human pressing ESC escapes. Non-ESC bytes are drained. */
          if(io_rx_ready()){ char c=io_getc(); if(c==0x1B){ escape=1; break; } }
      }
      /* Start the watchdog here, after all the slow boot init (SCT/codec/cal/NAND) has finished, so a long cold
       * boot can never trip it before the supervised reload is running (see the wdt_* block in io.inc.c).
       *
       * Note: deliberately skipped on the ESC path. The IWDG cannot be stopped once started, so if the supervised
       * feed turns out to be too aggressive for some path not yet exercised, a radio that reset-loops would have no
       * way back. ESC-at-boot is that way back: a single-threaded console with no watchdog. Keep this escape hatch. */
      /* The knob boot baseline. Taken here, on both paths, for the same reason the watchdog is started here: all
       * slow boot init (SCT/codec/cal/NAND) has completed, so the values are real, and no command has run yet,
       * because the ESC window above only drains raw bytes and neither repl() nor kernel_go() has been entered.
       * This is the only point in boot that has both properties. Snapshotting later would silently absorb operator
       * state into the baseline and hide it. See knobs.inc.c. */
      knobs_boot_snapshot();
      if(escape){ puts_("staying SINGLE-THREADED (run `kernel start` to activate the RTOS)\n");
                  puts_("watchdog NOT started on this path (recovery mode)\n"); repl(); }
      else { puts_("starting preemptive RTOS (console+service+idle threads)...\n");
             wdt_start();                       /* IWDG live from here; `id` reports it */
             usb_poll_delay_ms(USB_FLUSH_MS);   /* flush the message to the host first (clock-accurate, polls USB) */
             kernel_go(); }                                              /* never returns */
    }
    return 0;
#endif
}

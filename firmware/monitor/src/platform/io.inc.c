/* MON-TU-GUARD */  /* the include order in main.c is load-bearing; this makes a wrong order a compile error instead of a confusing one. */
#define MON_UNIT_IO 1
/* io.inc.c — amalgamation unit (not compiled separately).
 * #included by main.c in sequence so the whole monitor stays one translation unit
 * (preserves static-linkage inlining + exact bit-bang timing). Do not add include guards.
 * Contents: UART bring-up, active-port console I/O (USB CDC or UART, text or framed), the streamed
 * event trace, the abort latch, the watchdog (supervised kick), the SysTick safety supervisors (PA
 * runaway interlock, power-off), the reset-cause latch, the MSP high-water, and number parsing /
 * formatting.
 *
 * The supervisors (pa_supervisor_tick, power_supervisor_tick) run from SysTick in both the kernel and
 * the pre-kernel path; they only write pins and set latches, never block, and never call into the UI
 * or the capture ring. Console output (putc_) may be called from any thread; framed-mode appends are
 * masked.
 */
/* ============================ UART ====================================== */
/* USART regs (offsets): STAT0@0 DATA@4 BAUD@8 CTL0@C */
#define U_STAT(b) REG((b)+0x00u)
#define U_DATA(b) REG((b)+0x04u)
#define U_BAUD(b) REG((b)+0x08u)
#define U_CTL0(b) REG((b)+0x0Cu)
#define STAT_RBNE (1u<<5)   /* RX not empty */
#define STAT_TBE  (1u<<7)   /* TX empty */
#define STAT_ORE  (1u<<3)   /* RX overrun. Cleared by reading STAT0 then DATA — an unread ORE
                             * re-asserts the RBNE vector forever, so an ISR MUST drain DATA. */
#define CTL0_UEN  (1u<<13)
#define CTL0_TEN  (1u<<3)
#define CTL0_REN  (1u<<2)
#define CTL0_RBNEIE (1u<<5) /* RX-not-empty interrupt enable (polled paths leave this clear) */

typedef struct {
    uint32_t base, pclk;
    uint8_t  tx_port, tx_pin, rx_port, rx_pin;
    uint8_t  apb;        /* 2 -> APB2EN bit, 1 -> APB1EN bit */
    uint8_t  en_bit;
} uart_t;

static const uart_t UARTS[] = {
    /* USART0 on the remapped pins PB6/PB7. The default USART0 pins PA9/PA10 are not used: PA10 is the
     * front-panel PTT (active-low, internal pull-up; main.c reads pin_low(0,10) and every press keys TX),
     * which would otherwise hijack UART RX. (Note: PD0 is not the PTT; it is the SCT3258 RF_TIMING slot
     * clock, see mon.h.) USB is the primary console; this remapped UART is a fallback.
     * Warning: PB6/PB7 are also the bit-banged I2C bus (RDA5802N FM tuner + accelerometer; SDA=PB6,
     * SCL=PB7; audio.inc.c, pin_ctl_owned). Two owners on one pair: uart_init sets PB6
     * AF push-pull and enables USART0 RX on PB7; every I2C transaction re-runs i2c_pins_init under g_i2c (open-drain
     * back), so no transaction runs on UART-configured pins. What remains: standalone on the UART console (g_io_usb=0),
     * console output drives PB6 push-pull with SCL high (START/STOP edges on the I2C bus) until the next I2C, and an
     * FM poll's SCL clocking reaches USART0 RX as 0x00 bytes (dropped by the REPL; only spurious key wakeups). */
    { 0x40013800u, 120000000u, 1, 6, 1, 7, 2, 14 },  /* USART0 TX=PB6 RX=PB7 (AFIO remap) */
    /* USART1 (PA2/PA3)=GPS NMEA and USART2 (PB10/PB11)=LCD RS/DC+RESET are also excluded. */
};
#define NUARTS (sizeof(UARTS)/sizeof(UARTS[0]))

static void uart_init(const uart_t *u, uint32_t baud)
{
    if (u->apb == 2) RCU_APB2EN |= (1u << u->en_bit); else RCU_APB1EN |= (1u << u->en_bit);
    RCU_APB2EN |= 1u; /* AFIOEN */
    if (u->base == 0x40013800u) AFIO_PCF0 |= (1u << 2); /* USART0_REMAP -> PB6/PB7 (PA9/PA10 are front panel) */
    gpio_cfg(u->tx_port, u->tx_pin, CFG_AF_PP);
    gpio_cfg(u->rx_port, u->rx_pin, CFG_IN_PU);
    gpio_write(u->rx_port, u->rx_pin, 1);              /* pull-up */
    U_BAUD(u->base) = (u->pclk + baud / 2u) / baud;    /* BRR = round(fck/baud), 12.4 fmt */
    U_CTL0(u->base) = CTL0_UEN | CTL0_TEN | CTL0_REN;  /* 8N1, enable */
}
static void uart_putc(uint32_t base, char c)
{ while (!(U_STAT(base) & STAT_TBE)) {} U_DATA(base) = (uint8_t)c; }
static int  uart_rx_ready(uint32_t base) { return (U_STAT(base) & STAT_RBNE) != 0; }
static char uart_getc(uint32_t base)     { return (char)(U_DATA(base) & 0xFF); }

/* ---- active-port I/O (set once locked) ---- */
static uint32_t g_ubase;
static volatile uint8_t g_io_usb = 0;                 /* 1 = REPL runs over the native USB CDC port */
/* USB must be detected at any time and must not affect boot. g_io_usb means "the console is on USB"; it
 * must not also decide whether to service the USB peripheral. usb_cdc_poll() is what calls
 * usb_present_changed(), the only thing that sets g_io_usb=1, so polling only `if(g_io_usb)` would make
 * adoption circular: boot with the cable out (the radio is used unplugged, since the mic and speaker are
 * disabled while USB is connected) and plugging in later could never complete enumeration (the host sees
 * PE2 raised and gets "device descriptor read/64, error -71").
 *
 * g_usb_ready is the other question: "has the USB peripheral been brought up, so it must be pumped?"
 * Set once by usb_cdc_bringup() and never cleared. Servicing USB while the console is on UART is
 * correct and is what makes late plug-in work. */
static volatile uint8_t g_usb_ready = 0;
/* USB re-present watchdog state. Defined here, beside g_usb_ready, because the amalgamation includes
 * misc_cmds.inc.c (the `usb` command that reports it) before rtos.inc.c (the service that drives it),
 * the same include-order rule this codebase records for
 * codec_hp_route_dac and radio_rx_call_active. The logic lives with the service thread. */
#define USB_REPRESENT_MS 4000u      /* unconfigured this long -> offer the device to the host again */
static uint32_t g_usb_reconn = 0;   /* how many re-presents since boot (0 = never needed) */
static uint32_t g_usb_unconf_t = 0; /* k_ticks when not-configured was first seen (0 = not timing) */
static uint8_t  g_usb_detached = 0; /* phase: PE2 is low, bring it back up on the next pass */
static uint16_t g_usb_backoff = 0;  /* ms to wait before the next offer; doubles while it fails */
/* Set from the USB presence callback (ISR context, via usb_cdc_poll on SysTick) when USB enumerates
 * and becomes the console; consumed by the idle loop, which is where it is safe to paint/print.
 * Declared here beside g_io_usb because wait_key() — the consumer — is compiled before main.c's
 * handler. See usb_present_changed() in main.c. */
static volatile uint8_t g_console_usb_new = 0;
static uint8_t  g_console_ready = 0;          /* 0 = console/USB/UART not up yet -> puts_ no-ops (boot-safe) */
/* Opt-in framed reply mode (`proto on`). In a half-duplex, echoed, unframed text stream the reply boundary is a
 * non-unique "> " prompt, which a host tool can desync on. Default off: the human REPL is byte-for-byte unchanged
 * (all paths gate on `g_proto`). When on: input echo +
 * the "> " prompt are suppressed and each command's WHOLE output is buffered, then emitted as ONE envelope the
 * client parses deterministically (length-delimited -> no prompt-scanning, binary-safe, truncation-detectable):
 *   STX(0x02) | STATUS(1: bit0=truncated) | LEN(2 LE) | PAYLOAD[LEN] | CRC16-CCITT(2 LE over STATUS+LEN+PAYLOAD) | ETX(0x03)
 * Frame bytes are written RAW (no \n->\r\n translation) so the envelope stays binary-exact. See mon_client.py --proto. */
#define PROTO_BUF 4096u
static uint8_t  g_proto      = 0;             /* 0 = human text REPL (default), 1 = framed */
static uint8_t  g_proto_raw  = 0;             /* 1 while flushing -> putc_ falls through to the wire (bypass the buffer) */
static uint8_t  g_proto_out[PROTO_BUF];       /* one command's reply, accumulated */
static uint16_t g_proto_len  = 0;
static uint8_t  g_proto_trunc = 0;            /* set if a reply exceeded PROTO_BUF */
/* The console's print gaps. Two places can hold a reply mid-string: the host not collecting an armed IN packet
 * (kernel.inc.c's SysTick measures that, g_usbin_*) or the console not producing: this, the longest gap between two
 * characters of one command's output, with the command and whether a control burst was being keyed
 * (ctlb_key_begin/end).
 * Tentative declarations: g_boot_ms/g_cmd_* live in kernel.inc.c, g_ctlb_keying in ctl_burst_tx.inc.c. */
static volatile uint32_t g_boot_ms;
static char     g_cmd_last[16];
static uint32_t g_cmd_t0, g_cmd_t1;
static volatile uint8_t g_ctlb_keying;
static uint8_t g_ctlb_latch0;             /* the abort latch as the background over began (ctl_burst_tx) */
static int      g_cmd_txfree0;
static int      g_pg_max_txfree0;
static volatile uint32_t g_disp_tk[4], g_disp_notready;
static uint32_t g_pg_tk0[4], g_pg_nr0, g_pg_max_tk[4], g_pg_max_nr;
static uint32_t g_pg_last, g_pg_max, g_pg_max_end, g_pg_max_t0;
static char     g_pg_max_cmd[16];
static uint8_t  g_pg_max_keying;
/* what the console last sent (text mode): the REPL re-asserts its prompt after background
 * output that lands while it is idle at the prompt, so a quiet console always ends in "> " (main.c wait_key). */
static volatile uint32_t g_out_n;          /* characters emitted on the wire, since boot */
static volatile char     g_out_last = '\n';
static void putc_(char c) {
    if (!g_console_ready) return;
    if (g_cmd_t0 && !g_cmd_t1) {                          /* inside a command's dispatch */
        uint32_t now = g_boot_ms;
        if (g_pg_last >= g_cmd_t0 && now - g_pg_last > g_pg_max) {
            g_pg_max = now - g_pg_last; g_pg_max_end = now; g_pg_max_t0 = g_cmd_t0; g_pg_max_keying = g_ctlb_keying;
            g_pg_max_txfree0 = g_cmd_txfree0;
            for (int k = 0; k < 4; k++) g_pg_max_tk[k] = g_disp_tk[k] - g_pg_tk0[k];   /* ticks per thread IN the gap */
            g_pg_max_nr = g_disp_notready - g_pg_nr0;
            unsigned i = 0; for (; i < sizeof g_pg_max_cmd - 1u && g_cmd_last[i]; i++) g_pg_max_cmd[i] = g_cmd_last[i];
            g_pg_max_cmd[i] = 0;
        }
        g_pg_last = now;
        for (int k = 0; k < 4; k++) g_pg_tk0[k] = g_disp_tk[k];
        g_pg_nr0 = g_disp_notready;
    }             /* boot-time init runs before the console: drop output, do not fault on an unclocked UART/USB */
    if (g_proto && !g_proto_raw) {            /* framed mode: buffer the reply; proto_flush() emits it as one envelope */
        uint32_t pm = mon_irq_save();         /* another thread's putc_ can preempt this append */
        if (g_proto_len < PROTO_BUF) g_proto_out[g_proto_len++] = (uint8_t)c; else g_proto_trunc = 1;
        mon_irq_restore(pm);
        return;
    }
    if (g_io_usb) { if (c=='\n') usb_cdc_putc('\r'); usb_cdc_putc((uint8_t)c); }
    else          { if (c=='\n') uart_putc(g_ubase,'\r'); uart_putc(g_ubase, c); }
    g_out_n++; g_out_last = c;
}
/* The only way USB is brought up. A helper rather than `usb_cdc_init(); g_usb_ready=1;` repeated at
 * seven call sites, because the seventh is where it would eventually be forgotten. */
static inline void usb_cdc_bringup(void){ usb_cdc_init(); g_usb_ready = 1; }

/* Start the 1 ms tick as soon as USB is up. g_usb_ready lets SysTick pump USB, so the tick must run from
 * usb_cdc_bringup() (which raises PE2, so the host immediately starts trying to enumerate) onwards:
 * otherwise any blocking boot step before the drain loop (CHAN + CFG touch the AT1846S and NAND) leaves
 * the host talking to a device that never answers ("device descriptor read/64, error -71") (R-B8).
 *
 * One implementation, shared with wait_key's lazy init, so the two cannot drift. Idempotent: calling
 * it twice just reloads the same values.
 *
 * Safe to run this early because both SysTick supervisors are already boot-safe: the PA interlock
 * watches a pin that is low during boot (and cutting it would be right if it were not), and the power
 * supervisor is gated on g_pwr_pin_ready, which power_poll only sets once PA0 is configured. */
static inline void systick_1ms_start(void){
    SYSTICK_LOAD = SYSTICK_1MS; SYSTICK_VAL = 0u; SYSTICK_CTRL = SYSTICK_CSR_RUN;
}

static void proto_putraw(uint8_t b){ if(g_io_usb) usb_cdc_putc(b); else uart_putc(g_ubase,(char)b); }   /* raw wire byte, no \n translation */
/* The frame is a snapshot. Other threads print too, and their bytes land in this buffer. LEN, the CRC and the emit all
 * use one snapshot n (reading g_proto_len live would send bytes that are not in LEN or the CRC, a corrupt frame), and
 * whatever arrived during the flush is kept for the next frame. */
static void proto_flush(void){        /* emit the buffered reply as one STX..ETX envelope, then reset */
    uint32_t pm = mon_irq_save();
    uint16_t n = g_proto_len; uint8_t status = g_proto_trunc ? 1u : 0u;
    mon_irq_restore(pm);
    uint8_t meta[3] = { status, (uint8_t)(n & 0xFFu), (uint8_t)(n >> 8) };
    uint16_t crc = 0xFFFFu;                                              /* CRC-16/CCITT-FALSE over STATUS+LEN+PAYLOAD */
    for(int i=0;i<3;i++){ crc ^= (uint16_t)meta[i] << 8; for(int b=0;b<8;b++) crc = (crc&0x8000u)?(uint16_t)((crc<<1)^0x1021u):(uint16_t)(crc<<1); }
    for(uint16_t i=0;i<n;i++){ crc ^= (uint16_t)g_proto_out[i] << 8; for(int b=0;b<8;b++) crc = (crc&0x8000u)?(uint16_t)((crc<<1)^0x1021u):(uint16_t)(crc<<1); }
    proto_putraw(0x02); proto_putraw(meta[0]); proto_putraw(meta[1]); proto_putraw(meta[2]);
    for(uint16_t i=0;i<n;i++) proto_putraw(g_proto_out[i]);
    proto_putraw((uint8_t)(crc & 0xFFu)); proto_putraw((uint8_t)(crc >> 8)); proto_putraw(0x03);
    pm = mon_irq_save();
    uint16_t more = (uint16_t)(g_proto_len - n);                        /* appended by another thread during the flush */
    for(uint16_t i=0;i<more;i++) g_proto_out[i] = g_proto_out[n + i];
    g_proto_len = more; g_proto_trunc = 0;
    mon_irq_restore(pm);
}
/* ══════════════════════════════════════════════════════════════════════════════════════════════
 * Event trace: streamed, not buffered.
 *
 * Why: a timing instrument that reports min/avg/max, or a capture that holds only part of a call, cannot
 * show a spike or say whether a late write came before a collapse. The trace streams ordered, DWT-stamped
 * events instead. A RAM ring big enough for one call would be ~16 KB and still could not see drift across
 * calls, so the ring here is only a 2 KB backpressure buffer: ~250 events/s at 8 B is ~2 KB/s, which CDC
 * swallows trivially.
 *
 * Two rules, both load-bearing:
 *  1. Never block the hot path. usb_cdc_putc waits for room; calling it from the relay loop would
 *     manufacture the cadence spike this trace exists to find. The producer only stamps DWT and stores
 *     8 bytes; the drain uses the non-blocking write and gives up the moment the ring is full.
 *  2. Loss is fatal for timing, so count it. A biased sample of events gives meaningless intervals.
 *     `lost` is reported and a run with lost>0 is invalid for timing.
 *
 * Note: text mode only. In framed mode (`proto on`) a reply is one STX..ETX envelope with a CRC; injecting
 * lines into it would break the frame. `evt on` refuses rather than corrupting the protocol. */
#define EVT_N 256                     /* 256 x 8 B = 2 KB of backpressure, not storage */
typedef struct { uint32_t tick; uint16_t kind; int16_t aux; } evt_t;
static evt_t g_evt[EVT_N];
static volatile uint16_t g_evt_wr = 0, g_evt_rd = 0;
static uint32_t g_evt_lost = 0, g_evt_emit = 0;
static uint8_t  g_evt_on = 0;   /* streamed event trace armed (`evt on|off`) */

/* event kinds: keep in sync with tools/evt_decode.py. The numbers are never renumbered (evt_decode.py maps kind
 * numbers to names, and a renumber would relabel every historical trace).
 * Kinds 1, 5, 8, 9, 10 duplicate records in the iocap ring (stock's format, one clock); they stay because the iocap
 * ring does not stream, and recipes read these kinds live during a call. Remove them only together with those
 * recipes, once the iocap ring streams. The rest (3, 4, 6, 7) are internal decisions the bus tape cannot
 * reconstruct: the voice-write phase error, a write-floor re-send, which entry path was taken, a host marker. */
#define EV_TXFRAME 1u   /* aux = type<<8|field  also in the 0x83 HPI-TX record (whole frame)        */
#define EV_PA      5u   /* aux = 1 on / 0 off   also in the 0x8D PA-edge record                     */
#define EV_PWM     8u   /* aux = TIMER2_CH0CV   also in the 0x87 ANALOG record, at full width       */
#define EV_DAC0    9u   /* aux = DAC0 (PA4)     also in the 0x87 ANALOG record                      */
#define EV_DAC1   10u   /* aux = DAC1 (PA5)     also in the 0x87 ANALOG record                      */
#define EV_VOICE   3u   /* aux = phase err us  a CHAN_D voice write, vs the 60000 us instant */
#define EV_RESEND  4u   /* aux = 0             the write floor re-sent the previous frame    */
#define EV_ENTRY   6u   /* aux = entry path    0 cold canon / 1 warm subset / 2 delta        */
#define EV_MARK    7u   /* aux = user tag      host-visible marker                           */
/* The analog nodes: two MCU peripherals that are neither SCT fields nor AT1846S registers, so they appear in
 * neither the HPI tape, the RF tape nor the field set:
 *   - the reference varactor pull: a 12-bit PWM on TIMER2 CH0 (PA6), applied on RX and TX;
 *   - DAC1 (PA5), stock's per-frequency fine reference-bias trim (held at 0 here).
 * A reference-node fault would show as reduced deviation together with a carrier shift (two-point
 * modulation injects the LF component via the reference/PLL). Sampled at the PA edge, per call. */

/* Defined out-of-line because mon.h's pin_pe5_ext_pa() calls it BEFORE this file's statics exist in
 * the translation order; the prototype lives in mon.h. */
void evt_trace_pa(int on);
static inline void evt_put(uint16_t kind, int16_t aux){
    if(!g_evt_on) return;
    uint16_t w = g_evt_wr, nxt = (uint16_t)((w + 1u) % EVT_N);
    if(nxt == g_evt_rd){ g_evt_lost++; return; }      /* full: count, never wait */
    g_evt[w].tick = DWT_CYCCNT;                        /* stamp as early as possible */
    g_evt[w].kind = kind; g_evt[w].aux = aux;
    g_evt_wr = nxt;
}

/* "#T tttttttt kkkk aaaa\r\n" = 24 bytes. Written all-or-nothing: a torn line would desync the host
 * decoder, which is a silent corruption rather than a visible loss. */
static int evt_emit_one(const evt_t *e){
    static const char HEXD[] = "0123456789abcdef";
    char b[24]; int n = 0;
    if(usb_cdc_tx_space() < 24) return 0;
    b[n++]='#'; b[n++]='T'; b[n++]=' ';
    for(int i=7;i>=0;i--) b[n++]=HEXD[(e->tick >> (i*4)) & 0xFu];
    b[n++]=' ';
    for(int i=3;i>=0;i--) b[n++]=HEXD[(e->kind >> (i*4)) & 0xFu];
    b[n++]=' ';
    { uint16_t a=(uint16_t)e->aux; for(int i=3;i>=0;i--) b[n++]=HEXD[(a >> (i*4)) & 0xFu]; }
    b[n++]='\r'; b[n++]='\n';
    for(int i=0;i<n;i++) usb_cdc_putc_nb((uint8_t)b[i]);   /* space checked above: cannot tear */
    return 1;
}

/* Full GPIO snapshot at the PA edge. The stock capture hook records GPIO by whitelist (six pins:
 * PE6/PE5/PE3/PE2/PA7/PC4) and excludes GPIOB (the AT1846S bit-bang port) entirely, so a mismatch on any
 * other pin would be invisible to a capture diff. This captures CRL/CRH/IDR/ODR for ports A-E at the
 * instant of keying: both the pin direction/mode config and the live levels.
 * Note: a snapshot, not a stream: 5 ports x 4 regs is 20 words, far too much for the 16-bit event aux,
 * and it is a state question rather than a timing one. Read it back with `gpio snap` after the call. */
uint32_t g_gpio_snap[5][4];
static uint8_t g_gpio_snapped = 0;

/* The PA edge feeds the iocap ring, on the one clock, in stock's own format:
 *   0x8D PA-edge record (it carries GPIOD IDR + GPIOE ODR with it);
 *   0x87 ANALOG: PWM, DAC0 and DAC1 in one record at full width, with the enable and clock registers
 *        beside them, so "dac1=0" and "DAC1 is not even enabled" do not look identical;
 *   0x85 GPIOSNAP, one record per port (iocap_gpio_snapshot also fills g_gpio_snap, so `gpio snap` and
 *        the tape can never disagree).
 * The evt_put calls are the live-streaming bridge described at the EV_ kinds above. */
void evt_trace_pa(int on){
    iocap_pa_edge(on);
    if(on){
        iocap_gpio_snapshot();
        iocap_analog();
    }
    /* the bridge — see the EV_ block above. Raw addresses because rf.inc.c's defines come later. */
    evt_put(EV_PA, (int16_t)(on ? 1 : 0));
    if(on){
        evt_put(EV_PWM,  (int16_t)(REG(0x40000434u) & 0x0FFFu));
        evt_put(EV_DAC0, (int16_t)(REG(0x40007408u) & 0x0FFFu));
        evt_put(EV_DAC1, (int16_t)(REG(0x40007414u) & 0x0FFFu));
    }
}

/* Drained from hpi_poll_gap(), the USB keepalive in the HPI paths, i.e. off the hot path.
 * Bounded per call so a big backlog cannot turn the keepalive into a long operation of its own. */
static void evt_drain(void){
    if(!g_evt_on || !g_io_usb) return;
    int budget = 8;
    while(g_evt_rd != g_evt_wr && budget-- > 0){
        if(!evt_emit_one(&g_evt[g_evt_rd])) break;     /* no room: leave it queued, try next gap */
        g_evt_rd = (uint16_t)((g_evt_rd + 1u) % EVT_N);
        g_evt_emit++;
    }
}

/* The trace also drains here: hpi_poll_gap() only runs during HPI activity, so events queued while the
 * radio sits at the REPL would never be emitted. This is the console's own idle poll, so it costs nothing
 * when the trace is off and empties the ring between calls as well as during them. The USB peripheral is
 * interrupt-serviced; this poll only keeps the console ring drained, so g_io_usb ("is the console on
 * USB") is the right question here.
 * g_io_raw suppresses the piggy-backed drains during a raw byte stream. evt_drain() and iocap_drain() both
 * print, and `dfu recv` calls this once per image byte (~264,000 times for a 129-page image), so anything
 * queued would land in the middle of the raw stream (garbage between ACKs) and burn TX ring space and time
 * inside the loop that must not stall. Set while a raw binary transfer owns the console; the drains resume
 * the moment it clears. */
static volatile uint8_t g_io_raw = 0;
static int  io_rx_ready(void){ uint32_t b=g_ubase;
    if (g_io_usb){ usb_cdc_poll();
                   if(!g_io_raw){ evt_drain(); iocap_drain(); }
                   return usb_cdc_rx_ready(); }
    return uart_rx_ready(b); }
/* #166: who may read the console. The REPL's line reader (wait_key) and a console command it is running, nothing else:
 * any other reader takes a byte of the operator's next command (measured 2026-12-08/09 over 30,700 bench commands:
 * whole lines and FIRST BYTES lost - `plan` arrived as `lan` - and a `hop clear` that never ran). g_io_in_cmd is set by
 * repl() around dispatch() and cleared on its fault landing; io_cmd_context() (main.c) adds "and this is the console
 * thread". Two counters show the rule working, each with the return address of the last caller (map it with
 * addr2line on monitor.elf), printed by `usb`:
 *   console-held  = times a loop outside a command found input queued and LEFT it for the REPL (the rule firing)
 *   console-stray = bytes read by anything that is neither the REPL's reader nor a running command (must stay 0) */
static volatile uint8_t g_io_in_cmd = 0;
static uint8_t  g_io_repl_up = 0;            /* the REPL is running: boot's stale-input drain before it is deliberate */
static uint8_t  g_io_repl_rd = 0;            /* 1 while wait_key() takes the REPL's own byte */
static uint8_t  g_io_holding = 0;            /* the current queued input was already counted as held */
static uint32_t g_io_held = 0, g_io_held_ra = 0, g_io_stray = 0, g_io_stray_ra = 0;
static int io_cmd_context(void);             /* fwd-decl (main.c) */
static __attribute__((noinline)) char io_getc(void){
    if(g_io_repl_up && !g_io_repl_rd && !io_cmd_context()){ g_io_stray++; g_io_stray_ra = (uint32_t)__builtin_return_address(0); }
    uint32_t b=g_ubase; return g_io_usb ? (char)usb_cdc_getc() : uart_getc(b); }
/* the operator's stop keys: ESC, q/Q, Ctrl-C, Ctrl-D. One definition for both readers below. */
static int io_is_stop(int c){ return c==27 || c=='q' || c=='Q' || c==3 || c==4; }
/* io_abort_requested(): "did the operator ask to stop", not "did a byte arrive". mon_client does ping/pong
 * sync, so merely holding a console connection injects bytes; aborting a long TX/RX loop on any byte would
 * silently truncate every held-connection measurement (a 6 s TX ending after ~2.5 s).
 * So, inside a console command, the byte is consumed and the loop aborts only on a real stop key (ESC, q/Q, Ctrl-C, Ctrl-D). Anything
 * else (newlines, pings, stray sync bytes) is swallowed and the loop continues. Loops stay bounded by their
 * own `secs` argument and by the PA interlock regardless, so this cannot create a stuck TX. */
static void keydown_check(void);          /* fwd-decl (defined in the RF section) */
/* The abort must survive the loop that consumed it. io_abort_requested() consumes the byte (an unread byte
 * re-triggers forever), which makes the answer readable exactly once. In a nested loop that is a trap:
 * `dmr2 rx ... ptt` is an outer for(;;) around a listening chunk, so one ESC would end the chunk and the
 * outer check would find no byte and start another (and "q\n" does not help: the newline is what the outer
 * check reads, and a newline is not an abort char).
 * So the request is latched. One operator abort stops the whole command, however deeply nested, and the
 * latch is cleared when the REPL dispatches the next command (dispatch(), main.c) so it can never leak
 * into an unrelated run.
 * Volatile, because SysTick writes it: the power supervisor sets this latch from the ISR so a blocking TX
 * unwinds through its normal teardown. Without volatile the compiler may cache it in a register inside the
 * tight loops that must notice it, and the off switch would silently not work. */
static volatile uint8_t g_io_abort_latch = 0;
static int io_abort_latched(void){ return g_io_abort_latch; }
static void io_abort_clear(void){ g_io_abort_latch = 0; }
static int io_abort_requested(void){
    /* the PA-on cap is enforced here, not only in rf_msdelay: a hold loop that spins directly on
     * DWT_CYCCNT / SYSTICK_COUNTFLAG never calls rf_msdelay, but every spin loop calls this on each pass
     * as its escape check, which makes it the universal chokepoint for "should the PA still be on?".
     * Cost when disarmed is a single flag test. */
    keydown_check();
    /* A background over never reads the console, enforced here, at the one chokepoint (every helper the over
     * calls passes through it, e.g. hw_pump_one's 60 ms slot pacing). Reading here would swallow a queued
     * console command (a `pa safe`, a `dfu go CONFIRM`) a byte at a time: no echo, no reply. A background over is
     * stopped only by the PA cap (keydown_check, above) and by a latch that rose during it (power-off); a stale
     * operator abort is ignored. The bytes stay queued for the REPL once the over ends. */
    if(g_ctlb_keying) return io_abort_latched() && !g_ctlb_latch0;
    if(!io_rx_ready()){ g_io_holding = 0; return 0; }
    /* #166: outside a console command (a PTT over keyed from the REPL's idle loop: the button, `ptt sim`, an echo answer)
     * the queued bytes are the operator's NEXT command, not this loop's. Leave them for the REPL; a stop key anywhere in
     * the queue still stops the over (the teardown's bare ESCs break a `ptt sim` over exactly as before). The UART console
     * cannot be looked past its one receive register, so there nothing is read outside a command. */
    if(!io_cmd_context()){
        if(g_io_usb && usb_cdc_rx_take_stop(io_is_stop) >= 0){ g_io_holding = 0; g_io_abort_latch = 1; return 1; }
        if(!g_io_holding){ g_io_holding = 1; g_io_held++; g_io_held_ra = (uint32_t)__builtin_return_address(0); }
        return 0;
    }
    char c = io_getc();                       /* consume: an unread byte would re-trigger forever */
    if(io_is_stop(c)){ g_io_abort_latch = 1; return 1; }
    return 0;
}
/* console pacing in time: wait `ms` or until a key is waiting (returns 1 if a key is). Not a spin count,
 * whose length would be set by the compiler. Pumps USB once per ms (same g_io_usb gate as rf_msdelay). No
 * wdt_kick: pacing is short; the caller's loop owns liveness. */
static int wait_ms_or_key(uint32_t ms){
    dwt_on(); uint32_t t0 = DWT_CYCCNT, tick = t0;
    while(!dwt_passed(t0, ms * CYCLES_PER_MS)){
        if(io_rx_ready()) return 1;
        if(dwt_passed(tick, CYCLES_PER_MS)){ tick = DWT_CYCCNT; if(g_io_usb) usb_cdc_poll(); }
    }
    return io_rx_ready();
}
/* Power key = PA0 (active-low); power-hold latch = PC3. Hold PC3 high (done in SystemInit) but
 * release it (PC3 low -> regulator off) when the operator long-presses the power key, so the
 * radio can be switched OFF normally instead of pulling the battery. */
static void rf_msdelay(uint32_t ms);   /* fwd-decl (defined in the RF section) */
/* Power-off, as stock does it: the volume-knob off-detent is a maintained switch on PA0 (ON = PA0 low(0),
 * OFF = PA0 high(1)), a level, not a momentary/long-press. Stock reads the level, re-reads ~10 ms later to
 * debounce, then drives PC3 low to cut the regulator. PA0 has a pull-up (open detent -> reads 1). */
/* A file-scope flag so the SysTick power supervisor can gate on it. PA0 is only a valid OFF-detent reading
 * after this init configures it as input-with-pull-up; before that it is a floating input at reset and can
 * read high. SysTick starts in wait_key before the first power_poll() call in the same loop, so an ungated
 * supervisor could latch a spurious power-off during boot. One init, one flag, both readers. */
static volatile uint8_t g_pwr_pin_ready = 0;
static void power_poll(void){
    if (!g_pwr_pin_ready){
        gpio_cfg(0, 0, CFG_IN_PU);                             /* PA0 = input w/ pull: masked RMW (GPIOA CRL is shared with PA7) */
        REG(0x40010810u) = 1u;                                 /* PA0 ODR=1 -> pull-UP (GPIOA BSRR) */
        g_pwr_pin_ready=1;
    }
    if (REG(0x40010808u) & 1u){                        /* PA0 HIGH = knob at OFF detent */
        rf_msdelay(10);                                /* stock double-read debounce */
        if (REG(0x40010808u) & 1u)                     /* still off -> commit */
            REG(0x40011014u) = (1u<<3);                /* GPIOC_BRR: PC3 low -> power OFF */
    }
}
static void puts_(const char *s) { while (*s) putc_(*s++); }
#ifdef MON_ZTEXT      /* the image build stores puts_'s literals compressed (tools/ztext.py): puts_z prints them back */
#include "ztext.h"
#endif
static void puthex(uint32_t v, int digits)
{ for (int i = digits-1; i >= 0; i--) { uint32_t n=(v>>(i*4))&0xF; putc_(n<10?'0'+n:'a'+n-10); } }
static void puthex32(uint32_t v){ puts_("0x"); puthex(v,8); }
static void putdec(uint32_t v)
{ char b[10]; int i=0; if(!v){putc_('0');return;} while(v){b[i++]='0'+v%10;v/=10;} while(i--)putc_(b[i]); }
/* An APC value prints in both bases, "0x44(68)": the one printer, so no APC goes out bare (R-M5). `rf apccap` and the
 * bench's LINK_APC are hex, `rf vlow` and the cal tables' derived levels are decimal, so a bare "44" is ambiguous by 24
 * counts. check_arg_notation fails an APC print that is not this or base-labelled. Not masked: a value past 0xFF prints
 * all of it, it does not wrap into a plausible one. */
static void put_apc(uint32_t v){ puts_("0x"); puthex(v, v > 0xFFu ? 3 : 2); putc_('('); putdec(v); putc_(')'); }

/* Reset-cause latch: "why did the radio reboot?". From the host side a watchdog recovery, a brown-out and a
 * bumped battery are indistinguishable, and a hang the IWDG silently recovers just looks like "the radio
 * stopped talking for a while".
 *
 * RCU_RSTSCK (0x40021024) records the cause. The flags are cleared only by a power reset or by writing
 * RSTFC, so they survive the reboot. Latch them at the top of main() before anything can disturb them, then
 * clear RSTFC so the next reset reports its own cause rather than an accumulation. Surfaced by `id`.
 *
 * Note: bit positions from the GD32F30x user manual §5.3.10; they sit one bit higher than the obvious guess
 * (29 is the free/independent watchdog, not 28):
 *     31 LPRSTF  30 WWDGTRSTF  29 FWDGTRSTF(=IWDG)  28 SWRSTF  27 PORRSTF  26 EPRSTF  24 RSTFC
 * Reset value is 0x0C000000 (POR+EP both set), so a normal power-on reads "POWER-ON PIN": the healthy case,
 * not a fault. `IWDG-WATCHDOG` is the one that means the firmware hung. */
/* The watchdog (IWDG). wdt_start() writes the start key (0xCCCC); without it every reload is a no-op and a
 * firmware hang is permanent until the battery is pulled.
 *
 * Note: an unconditional tick feed is not enough. Feeding from the SysTick ISR keeps the dog happy for as
 * long as interrupts live, so it only catches a total lockup; a radio whose foreground is wedged while
 * interrupts run (USB still enumerable, REPL silent) would be petted forever.
 *
 * So the feed is supervised: the tick reloads the watchdog only if the foreground has signalled progress
 * since the last reload. wdt_kick() is that signal; the ~40 feed sites sit where long blocking work
 * happens, so they are the liveness proof. (A loop that spins forever while kicking is caught by the
 * stall supervisor in kernel.inc.c instead.)
 *
 * Two kinds of kick; do not mix them up:
 *   wdt_kick()     - normal path. Sets the flag; the tick does the actual reload. Use everywhere the
 *                    SysTick interrupt is still running.
 *   wdt_kick_now() - direct hardware reload. Only for sections that run with the tick paused or IRQs
 *                    disabled (the DFU flash paths), where no tick can arrive to do it.
 *                    A wdt_kick() there would set a flag nobody reads, and the radio would reset
 *                    mid-flash.
 *
 * Period: PSC=/256, RLD=0xFFF -> 4096*256/40kHz = 26.2 s nominal. The IRC40K is spec'd 30-60 kHz, so
 * the guaranteed-safe window is the 60 kHz case = ~17.5 s. Every blocking op must kick inside 17 s.
 * Checked by check_wdt_raw.py. */
#define IWDG_KR   0x40003000u
#define IWDG_PSC  0x40003004u
#define IWDG_RLD  0x40003008u
#define IWDG_STAT 0x4000300Cu
static volatile uint8_t g_wdt_alive = 1;   /* foreground progress since the last reload */
static volatile uint8_t g_wdt_on    = 0;   /* 1 once started (it can never be stopped again) */
static inline void wdt_kick(void)     { g_wdt_alive = 1; }
/* always_inline, not a hint: ramfunc_dfu_install() calls this while it rewrites the app, and a plain
 * `inline` can compile as a call through a veneer into flash, which the installer has just overwritten.
 * Checked by ramfunccheck (check_ramfunc_calls.py). */
static inline __attribute__((always_inline)) void wdt_kick_now(void) { g_wdt_alive = 1; REG(IWDG_KR) = 0xAAAAu; }
/* Non-static so usb_cdc.c (a separate TU) can prove liveness the supervised way instead of poking
 * IWDG_KR directly — see the note at usb_cdc_putc's spin. */
void mon_wdt_kick_extern(void){ wdt_kick(); }
#define IWDG_UPD_WAIT_US 10000u   /* >> 5 IRC40K periods (~125 us); a bound, not a tuning value */
static void wdt_start(void){
    if(g_wdt_on) return;
    REG(IWDG_KR)  = 0x5555u;                       /* unlock PSC/RLD */
    /* PUD/RUD clear within a few IRC40K periods (~25 us each); IWDG_UPD_WAIT_US bounds the wait in time,
     * not in passes (whose length would be set by the compiler, not by the watchdog clock). */
    dwt_on(); uint32_t t0 = DWT_CYCCNT;
    while((REG(IWDG_STAT) & 0x3u) && !dwt_passed(t0, DWT_US(IWDG_UPD_WAIT_US))){ }   /* wait PUD/RUD clear */
    REG(IWDG_PSC) = 7u;                            /* /256 */
    REG(IWDG_RLD) = 0xFFFu;                        /* max reload */
    t0 = DWT_CYCCNT;
    while((REG(IWDG_STAT) & 0x3u) && !dwt_passed(t0, DWT_US(IWDG_UPD_WAIT_US))){ }
    REG(IWDG_KR)  = 0xAAAAu;                       /* load it */
    REG(IWDG_KR)  = 0xCCCCu;                       /* start: without this key every reload is a no-op */
    g_wdt_on = 1; g_wdt_alive = 1;
}

/* PA runaway interlock: the last line of defence against a stuck transmitter.
 *
 * Why nothing else catches this: every other TX bound is cooperative and only fires if the foreground keeps
 * reaching it (hw_tot_check() inside loops; clamp_keydown() bounds the requested duration, not the achieved
 * one; the DMR relay un-keys at its single return). So a hang, a hard fault, or any path that does not
 * arrive there leaves the PA hot. Two things make that unrecoverable rather than merely wrong: power is
 * software-held, so a wedged MCU cannot switch the radio off, and the relay calls wdt_kick() every
 * iteration, so a hang inside a loop that keeps kicking feeds the watchdog forever.
 *
 * So the interlock must not depend on the foreground. It lives in SysTick, which runs at 1 ms in both modes
 * (RTOS and the single-threaded/ESC path) and preempts any blocked thread.
 *
 * It watches the pin, not a flag. The truth is GPIOE ODR bit5, what was actually commanded onto the
 * PA-enable line; any software "am I transmitting" flag is exactly the state a hang leaves stale.
 *
 * It writes raw, deliberately. It does not call pin_pe5_ext_pa(): that helper emits capture records
 * (iocap_gpio + evt_trace_pa), and the capture ring must never be fed from an ISR. A single BRR write takes
 * no lock, cannot block, and cannot re-enter. PE6 goes with it so the antenna returns to RX rather than being
 * left switched to a PA that is now off.
 *
 * The ISR only latches the event; fault_note()/ui_notify happen in the foreground (devcheck.inc.c), because a
 * fault ring and a UI call have no business running in an interrupt.
 *
 * The threshold is PA_HOT_MAX_MS = MP_PA_INTERLOCK_S (300 s, monparse.h), the firmware's only hard duration
 * limit (R-B2): this supervisor is the mechanism, not the policy. Checked by check_pa_interlock.py. */
static volatile uint32_t g_pa_hot_ms   = 0;   /* consecutive ms PE5 has been driven HIGH */
static volatile uint32_t g_pa_trips    = 0;   /* times the interlock has fired this session */
static volatile uint32_t g_pa_trip_ms  = 0;   /* how long the PA had been hot at the last trip */
static volatile uint8_t  g_pa_trip_new = 0;   /* ISR -> foreground latch, consumed by pa_trip_report() */
static volatile uint8_t  g_pa_tripped  = 0;   /* sticky until rf_tx_off(): the slot gate stands off, keydown_check un-keys */
/* A hold asked for at the limit ends on the interlock: that is the hold, not a runaway. The interlock counts PA-hot ms
 * from the PE5 rise, and arming keys the PA before the hold loop starts, so a hold requested at MP_PA_INTERLOCK_S always
 * trips it a little before its own timer. The one limit stays the one limit (R-B2): this only classifies (no E-code, no
 * red banner for a hold reached). g_hold_at_limit is set by the hold clamp when the request reached the limit and
 * cleared when a key ends; the ISR copies it at the trip, so a later un-key cannot reclassify a trip that already happened. A trip
 * with no such hold (a stuck PE5, a PTT held past every cap, paproof) is still E_PA_RUNAWAY. */
static volatile uint8_t  g_hold_at_limit  = 0;   /* the current key's hold was requested at (or past) the interlock */
static volatile uint8_t  g_pa_trip_at_hold = 0;  /* ISR copy at the last trip: 1 = the hold reached, 0 = a runaway */
static volatile uint32_t g_pa_hold_reached = 0;  /* trips classified as "hold reached" this session (hw txlast prints it) */

/* Raw, ISR-safe, idempotent: drop the external PA and put the antenna back to RX. */
static inline void pa_force_off_raw(void)
{
    GPIO_BRR(GPIO_BASE(4)) = (1u << 5) | (1u << 6);       /* PE5 ext-PA enable, PE6 antenna->TX */
}

/* Every fault landing trips the full set: PE5/PE6 down, DAC0 = 0, and the sticky latch that dac0_apc and the EXTI0 slot
 * gate obey. pa_force_off_raw() alone is not enough: a fault while the console holds a key would leave DAC0 driven and the
 * AT1846S tx_on, and the slot gate would put PE6 + DAC0 back on the next slot, so the over would carry on silently.
 * keydown_check (the key's owner) sees the latch and runs the full un-key; a new key clears it (rf_tx_carrier). Checked by
 * check_pa_interlock.py (every mon_setjmp landing calls this). */
static void slotgate_disarm_fault(void);   /* rf.inc.c (later) */
static uint8_t g_keydown_killing;   /* tentative: defined (= 0u) with keydown_check in rf.inc.c */
static inline void pa_fault_land(void)
{
    pa_force_off_raw();
    REG(0x40007408u) = 0u; g_pa_tripped = 1u;
    /* and the TDMA slot gate comes down with it: otherwise, after a fault mid-DMR-over, EXTI0 stays live with
     * g_slotgate_armed = 1, and the next key (FM, `rf tx`) goes through rf_tx_carrier's armed branches (PE6/DAC0 only on
     * a PD0 high, then chopped on every edge by slotgate_tick, which has no mode test). */
    slotgate_disarm_fault();
    /* a fault inside keydown_check's rf_tx_off longjmps out with g_keydown_killing = 1; left set, every later
     * keydown_check would return at once, and neither the interlock finish nor the settable key-down cap would fire */
    g_keydown_killing = 0u;
}

/* A command that pauses the tick (SYSTICK_CSR_POLL: dfu recv, sct dlraw, sct wflash) pauses the PA runaway interlock, the
 * power-off supervisor and the stall supervisor with it. It must not start with the PA live: refuse when PE5 is driven or
 * DAC0 holds a drive. Checked by check_pa_interlock.py (every SYSTICK_CSR_POLL site is preceded by this). */
static int tick_pause_refused(void)
{
    if(((GPIO_ODR(GPIO_BASE(4)) >> 5) & 1u) || (REG(0x40007408u) & 0xFFFu)){
        puts_("refused: the PA is live — this command pauses the tick, and with it the PA interlock. Un-key first.\n");
        return 1;
    }
    return 0;
}

/* Called from SysTick every 1 ms, on both the kernel and the dormant path. */
static inline void pa_supervisor_tick(void)
{
    if((GPIO_ODR(GPIO_BASE(4)) >> 5) & 1u){
        if(++g_pa_hot_ms >= PA_HOT_MAX_MS){
            pa_force_off_raw();
            /* A trip must stop the drive, not only the external PA: with PE5/PE6 alone, DAC0 keeps its APC, the
             * AT1846S stays tx_on, and the EXTI0 slot gate puts PE6 back to TX and re-drives DAC0 on every slot
             * rise. The foreground cap cannot finish the job either (keydown_check's default threshold is
             * PA_HOT_MAX_MS and this ISR zeroes g_pa_hot_ms in the same pass that reaches it). So: DAC0 = 0 here
             * (one ISR-safe store) and a sticky latch that dac0_apc + the slot gate obey; keydown_check() (run by
             * every holding loop via io_abort_requested) sees it and runs the full un-key. Checked by
             * check_pa_interlock.py rule 6. */
            REG(0x40007408u) = 0u;              /* DAC0_DHR (rf.inc.c): PA drive 0 */
            g_pa_tripped = 1u;
            g_pa_trip_ms = g_pa_hot_ms;
            g_pa_hot_ms  = 0;
            g_pa_trips++;
            g_pa_trip_at_hold = g_hold_at_limit;   /* classified at the trip, before any un-key clears it */
            g_pa_trip_new = 1;
        }
    } else {
        g_pa_hot_ms = 0;
    }
}

/* The off switch must work during a transmission.
 *
 * Power is software-held (PC3), and the OFF detent (PA0) is sampled by power_poll(), which is called from
 * wait_key(), the REPL idle loop. A blocking command never returns to wait_key, so without this supervisor
 * the switch is not sampled at all during a keyed TX and the radio cannot be turned off.
 *
 * Two stages, deliberately.
 *  1. At 30 ms held (comfortably past stock's 10 ms double-read, and free here because the tick is a
 *     1 ms debounce): set the abort latch and drop the PA. The latch is the machinery the long TX/RX
 *     loops already check, so the transmission unwinds through its normal teardown (terminator, WM
 *     idle, un-key) instead of being severed. Then wait_key resumes and power_poll does the actual
 *     power-off. Nothing new decides when the radio powers down.
 *  2. At 3 s still held: power off directly. Stage 1 only works if the stuck code reaches an abort
 *     check; if it never does, stage 1 alone would leave the operator holding a switch that does
 *     nothing. Three seconds of deliberate hold is unambiguous intent.
 *
 * Why the escalation is safe enough: the risk of cutting the rail from an ISR is landing mid
 * flash-page write. Those writes take milliseconds and the foreground is, by hypothesis, wedged — so
 * after 3 s of holding, the chance of coinciding with one is negligible, and a radio that cannot be
 * switched off is the worse failure. Stage 1 is always tried first precisely so stage 2 is rare. */
#define PWR_OFF_DEBOUNCE_MS 30u
#define PWR_OFF_FORCE_MS    3000u
static volatile uint16_t g_pwr_off_ms  = 0;   /* consecutive ms PA0 has read the OFF detent */
static volatile uint8_t  g_pwr_abort   = 0;   /* stage 1 fired (surfaced by `fault`/`id` diagnostics) */

static inline void power_supervisor_tick(void)
{
    if(!g_pwr_pin_ready){ g_pwr_off_ms = 0; return; }   /* PA0 not configured yet: see g_pwr_pin_ready above */
    if(REG(0x40010808u) & 1u){                          /* GPIOA IDR bit0: HIGH = knob at OFF detent */
        if(g_pwr_off_ms < 0xFFFFu) g_pwr_off_ms++;
        if(g_pwr_off_ms == PWR_OFF_DEBOUNCE_MS){
            g_pwr_abort = 1;
            g_io_abort_latch = 1;      /* unwind any blocking command, including a keyed TX */
            pa_force_off_raw();        /* and make the RF safe now, not whenever it unwinds */
            /* the full trip shape (see pa_supervisor_tick): PE5/PE6 alone would leave DAC0 driven and the EXTI0 slot
             * gate re-keying PE6 + DAC0 every slot until the TX unwound. DAC0 = 0 + the sticky latch that dac0_apc and
             * the slot gate obey; keydown_check then runs the full un-key. check_pa_interlock rule 6. */
            REG(0x40007408u) = 0u; g_pa_tripped = 1u;
        } else if(g_pwr_off_ms >= PWR_OFF_FORCE_MS){
            pa_force_off_raw();
            REG(0x40007408u) = 0u; g_pa_tripped = 1u;
            REG(0x40011014u) = (1u<<3);   /* GPIOC_BRR: PC3 low -> power OFF (same write power_poll uses) */
        }
    } else {
        g_pwr_off_ms = 0;
    }
}

#define RCU_RSTSCK_ADDR 0x40021024u
static uint32_t g_rst_flags = 0;
static void rst_latch(void){
    g_rst_flags = REG(RCU_RSTSCK_ADDR);
    REG(RCU_RSTSCK_ADDR) |= (1u<<24);      /* RSTFC: clear, so the next boot's flags are the next boot's */
}
static void rst_print(void){
    uint32_t f = g_rst_flags;
    puts_("reset ");
    if(f & (1u<<27)) puts_("POWER-ON ");
    if(f & (1u<<26)) puts_("PIN ");
    if(f & (1u<<28)) puts_("SOFT ");
    if(f & (1u<<29)) puts_("*** IWDG-WATCHDOG (the firmware HUNG and was recovered) *** ");
    if(f & (1u<<30)) puts_("WWDG ");
    if(f & (1u<<31)) puts_("LOW-POWER/BROWN-OUT ");
    if(!(f & 0xFC000000u)) puts_("(no flags — already cleared this power cycle) ");
    puts_(" raw="); puthex32(f);
    puts_("   watchdog "); puts_(g_wdt_on ? "ON (~17-26 s, supervised)" : "OFF (recovery mode)");
    putc_('\n');
}

/* Main-stack high-water. Startup paints the free RAM between .bss and the stack top so the deepest the MSP
 * ever got is measurable instead of assumed. Scan up from the painted floor: the first word that is no
 * longer the paint value is the high-water mark.
 * Note: "peak" is a lower bound: a frame that was allocated but never written leaves paint behind, and
 *   startup leaves a small unpainted cap just below its own live frame.
 * Note: this is the MSP, which is not the stack at risk once the RTOS is running. Every command then runs
 *   on the console thread's stack (k_stk.console, 6 KB, in .bss) while the MSP sits nearly idle carrying
 *   only exception frames, so a large "free" here says nothing about that margin. The per-thread stacks
 *   are painted and reported by `kernel info` and `id` (kernel.inc.c). */
extern uint32_t g_stack_top, g_stack_base;   /* defined in startup_gd32f303.c */
/* Bytes of the main stack never touched, from the 0xC0FFEE5A paint. One scan: stack_print() and the About
 * screen both report it, and two copies of a watermark walk are two chances to get the sentinel or the
 * direction wrong. Note the caveat above: this is the MSP, not the per-thread stacks that are actually
 * tight, so the About row labels it MSP rather than "free RAM". */
static uint32_t stack_free_bytes(void){
    uint32_t *p = (uint32_t*)g_stack_base;
    while((uint32_t)p < g_stack_top && *p == 0xC0FFEE5Au) p++;
    return (uint32_t)p - g_stack_base;
}
static void stack_print(void){
    puts_("stack ");
    uint32_t total  = g_stack_top - g_stack_base;
    uint32_t unused = stack_free_bytes();
    puts_("top="); puthex32(g_stack_top); puts_(" size="); putdec(total);
    puts_(" B, peak-used="); putdec(total - unused);
    puts_(" B, free="); putdec(unused); puts_(" B");
    if(unused < 512u) puts_("   *** LESS THAN 512 B FREE — the stack is close to .bss ***");
    putc_('\n');
}

/* ============================ parsing =================================== */
/* The bodies live in monparse.h, shared with the host self-check `make parse`. These are thin aliases for
 * the ~500 call sites. Do not re-inline them here: a host test can only defend them if it runs this code
 * (monparse.h explains why each one is worth a test).
 *
 * `noinline` is load-bearing: with `static inline` bodies in a header GCC inlines the whole parser at every
 * one of those ~500 call sites, ~10.5 KB of flash. Pinning one copy here gives it back; a call is far
 * cheaper than 20 inlined instructions, and nothing on a REPL path cares about the call overhead.
 * If you add another shared-header helper with hundreds of call sites, mark its wrapper noinline and check
 * the flash line `make` prints. */
static int is_sp(char c){ return mp_is_sp(c); }
/* parse a token as hex (with/without 0x) or decimal if prefixed 'd'. returns value; *ok set. */
__attribute__((noinline)) static uint32_t parse_num(const char *s, int *ok){ return mp_parse_num(s, ok); }
/* Decimal-first parse (for kHz freqs, durations and counts, where parse_num's hex default surprises);
 * returns def if no digits. Accepts both explicit prefixes, so one notation is safe everywhere:
 * "d123" = 123, "123" = 123, "0x7b" = 123. The two parsers otherwise disagree (parse_num: hex by default,
 * so "12" means 18); the `d` prefix works with both. See monparse.h for the rules and why the ~50 parse_num
 * duration sites keep their hex default. */
__attribute__((noinline)) static uint32_t parse_dec(const char *s, uint32_t def){ return mp_parse_dec(s, def); }
/* body in monparse.h (shared with `make parse`). Clamps a requested key-down to the one limit,
 * MP_PA_INTERLOCK_S (R-B2). Note: rf.inc.c and voice.inc.c use different clamps on purpose (no lower
 * bound / 0->3 default) and are deliberately not folded in here. */
#define KEYDOWN_MAX_S MP_PA_INTERLOCK_S
/* the one hold clamp also records whether the request reached the limit (g_hold_at_limit, see the PA interlock) */
static uint32_t hold_note_limit(uint32_t requested_s){ g_hold_at_limit = (uint8_t)(requested_s >= MP_PA_INTERLOCK_S ? 1u : 0u); return requested_s; }
static uint32_t clamp_keydown(uint32_t secs){ return mp_clamp_keydown(hold_note_limit(secs)); }
/* split line into argv (in place). returns argc. */
#define MAXARGS 24
static int tokenize(char *line, char *argv[])
{
    int argc=0; char *p=line;
    while (*p && argc<MAXARGS) {
        while (is_sp(*p)) p++;
        if (!*p) break;
        argv[argc++]=p;
        while (*p && !is_sp(*p)) p++;
        if (*p) *p++=0;
    }
    return argc;
}
__attribute__((noinline)) static int streq(const char *a,const char *b){ while(*a&&*a==*b){a++;b++;} return *a==*b; }
/* parse a port letter A..G / a..g -> 0..6, or -1 */
static int parse_port(const char *s)
{ char c=s[0]; if(c>='A'&&c<='G')return c-'A'; if(c>='a'&&c<='g')return c-'a'; return -1; }

/* `gpio snap` — print the GPIO A-E register snapshot taken at the last PA edge. See g_gpio_snap. */
static void cmd_gpiosnap(void)
{
    if(!g_gpio_snapped){ puts_("gpio snap: nothing captured yet (no key-down since boot)\n"); return; }
    puts_("port  CRL       CRH       IDR       ODR\n");
    for(int p = 0; p < 5; p++){
        puts_("  "); putc_((char)('A' + p)); puts_("   ");
        for(int r = 0; r < 4; r++){ puthex(g_gpio_snap[p][r], 8); puts_("  "); }
        putc_('\n');
    }
}

/* `evt on|off|mark [n]|stat` — arm the streamed event trace. See the event trace block above. */
static void cmd_evt(int argc, char *argv[])
{
    if(argc>1 && streq(argv[1],"on")){
        if(g_proto){ puts_("REFUSED: the event trace needs TEXT mode — `proto off` first.\n"
                           "  (framed replies are one CRC'd envelope; injecting lines breaks it)\n");
                     return; }
        g_evt_wr = g_evt_rd = 0; g_evt_lost = 0; g_evt_emit = 0; g_evt_on = 1;
        puts_("evt ON  — streaming `#T <tick8> <kind4> <aux4>` (hex, DWT ticks)\n");
        return;
    }
    if(argc>1 && streq(argv[1],"off")){ g_evt_on = 0; puts_("evt OFF\n"); return; }
    if(argc>1 && streq(argv[1],"mark")){
        evt_put(EV_MARK, (int16_t)(argc>2 ? parse_dec(argv[2],0) : 0));
        puts_("evt mark\n"); return;
    }
    puts_("evt "); puts_(g_evt_on ? "ON" : "off");
    puts_("  emitted="); putdec(g_evt_emit);
    puts_("  lost="); putdec(g_evt_lost);
    /* Loss is not a quality note: it invalidates intervals, because a biased sample of events gives
     * meaningless gaps. Say so where it is read. */
    puts_(g_evt_lost ? "   *** LOSS: timing data from this run is INVALID ***\n"
                     : "   (no loss)\n");
}

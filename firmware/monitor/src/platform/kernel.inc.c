/* MON-TU-GUARD */  /* the include order in main.c is load-bearing; this makes a wrong order a compile error instead of a confusing one. */
#ifndef MON_UNIT_IO
#error "kernel.inc.c must be #included AFTER io.inc.c"
#endif
#define MON_UNIT_KERNEL 1
/* kernel.inc.c — amalgamation unit. Minimal preemptive kernel (Cortex-M4) modeled on the stock
 * firmware's CMSIS-RTOS.
 *
 * Interfaces: k_thread_create / k_start (via kernel_go, rtos.inc.c), k_delay, k_yield, the recursive
 * k_mutex (g_bus serialises the SCT/AT1846S/codec bus; g_adc, g_i2c, g_nand are plain owner locks), the
 * single-word mailbox, bus_yield(), the uptime clock g_boot_ms, and the stall supervisor. The handlers are
 * the vector names (SysTick_Handler / PendSV_Handler, strong, overriding startup's weak defaults).
 *
 * The RTOS auto-starts on every normal boot (main.c calls kernel_go(), which enables the tick and creates
 * the threads); `kernel start` is the same activation reached manually from the ESC-at-boot recovery mode,
 * which alone stays single-threaded. If the kernel ever faults, ESC-at-boot (then a power-cycle) returns to
 * the single-threaded monitor, no reflash. Pre-kernel, every k_mutex operation is a no-op and SysTick only
 * services USB, the PA interlock and the watchdog.
 *
 * Known constraints:
 *   1. USB is serviced from its ISR (usb_cdc.c USBD_LP_CAN0_RX0_IRQHandler) and from the tick; the ISR owns
 *      the EPR RMW + ring fill, the threads only drain the console ring. If you touch usb_cdc.c's EPR path,
 *      confirm that RMW is safe against the ISR (a PRIMASK window around it, or route all EPR writes
 *      through the ISR).
 *   2. repl() holds g_bus around the whole dispatch: a deliberate trade-off, not a defect. Whole-command
 *      atomicity is the safe default (an SCT boot or a voice frame must not be interleaved); splitting the
 *      lock across ~60 command handlers would let the engine race itself. The background poll that matters
 *      during a long op (stock's 100 ms AT1846S PLL repair) is carried by the TX loops themselves via
 *      pll_watchdog_tx_tick(); the IWDG does not depend on t_service either (wdt_kick() sets the flag, SysTick
 *      reloads). What is lost is react/squelch/micbias/volume polling during the command, which would be wrong
 *      to interleave into a TX arm anyway. The selective relaxation is bus_yield() (below), used only between
 *      whole transactions; add a call site only for a measured starvation.
 *   3. Thread stacks are measured, painted and canaried, with guard bands between them (`kernel info`, `id`
 *      report per-thread peak/free plus an overflow latch). There is no MPU guard: the canary is detection
 *      after the fact, not prevention.
 *   4. FPU: PendSV stores EXC_RETURN per thread and conditionally saves S16-S31 (see PendSV_Handler); GCC
 *      emits FP register moves even without float arithmetic, so every thread may carry FP state.
 * ============================================================================================ */
#define KTICK_1MS SYSTICK_1MS   /* reuse the shared mon.h 1 ms SysTick RVR (HCLK 120 MHz, verified on hardware, CLKSOURCE=1) */
#define K_MAXTHREAD 6
#define K_READY   0
#define K_DELAY   1
#define K_BLOCKED 2
typedef struct k_tcb {
    uint32_t *sp;              /* saved PSP: must be at offset 0 (the switch asm uses [tcb,#0]) */
    struct k_tcb *next;        /* round-robin ring */
    volatile uint32_t delay;   /* ticks until READY (k_delay) */
    volatile uint8_t  state;   /* K_READY / K_DELAY / K_BLOCKED */
    uint8_t  prio;
} k_tcb;

static k_tcb  k_tcbs[K_MAXTHREAD];
static int    k_nthread = 0;
/* k_current/k_next are shared with the PendSV asm by symbol name. They must be `used` (the asm ref is
 * opaque to the C optimizer, which would otherwise drop k_next as write-only) and `volatile` (touched
 * concurrently by the switch asm: keep every access). */
__attribute__((used)) static k_tcb * volatile k_current = 0;  /* running thread (switch asm reads/writes) */
__attribute__((used)) static k_tcb * volatile k_next    = 0;  /* scheduler's pick (switch asm reads) */
static volatile uint32_t k_ticks = 0;
/* The one uptime clock: ms since reset, advanced by SysTick_Handler on both branches (kernel and pre-kernel), so it
 * never stops. Do not derive uptime from the console idle loop's view of SysTick's COUNTFLAG: every ms the console
 * spends busy would be lost. k_ticks is not a substitute: it only counts once the kernel starts. One 32-bit word, so a
 * reader cannot tear it (wraps after 49.7 days). Every fault-ring "when" and every `uptime` is on this clock.
 * Note: it pauses in exactly three places, all console raw transfers that deliberately take TICKINT off (the tick must
 * stay out of the stream): `dfu` (dfu.inc.c), `sct dlraw` + `sct wflash` (sct.inc.c). Boot and normal operation
 * never do. Everything else that reprograms SysTick keeps TICKINT on (io.inc.c boot, rf.inc.c). */
static volatile uint32_t g_boot_ms = 0;
/* host-side IN starvation: the longest a packet sat armed on the IN endpoint with no collection (SysTick) */
static uint32_t g_usbin_since, g_usbin_last_n, g_usbin_max, g_usbin_max_end;
static uint8_t  g_usbin_max_keying;
static char     g_usbin_max_cmd[16];
/* backlog: free TX-ring space when each command started (a reply queued behind old output waits for it) */
static int      g_cmd_txfree0 = -1, g_txfree0_min = 0x7FFF;
static char     g_txfree0_min_cmd[16];
/* Who had the CPU while a command was running: per-thread tick counts (0 console, 1 service, 2 idle) plus
 * ticks where the console was not runnable. putc_ snapshots them, so the longest print gap says who ran during it.
 * The scheduler is plain round-robin (k_schedule ignores prio), so a thread that busy-waits keeps its full turn
 * instead of sleeping on an event — this is the evidence for which wait that is. */
static volatile uint32_t g_disp_tk[4], g_disp_notready;
/* Where the console's idle loop spends its ticks. The loop (main.c wait_key) tags the call it is in
 * (CON_SEC_*); SysTick counts a console tick against the tag. A reader takes deltas (ctlb_service, per pump), so a
 * stalled pump names the call that held the loop. CON_SEC_REST = everything untagged (the loop's own polls, waits). */
enum { CON_SEC_REST, CON_SEC_BPW, CON_SEC_XCH, CON_SEC_PNG, CON_SEC_TSW, CON_SEC_KM, CON_SEC_SET, CON_SEC_DLV,
       CON_SEC_ARQ, CON_SEC_PTT, CON_SEC_UI, CON_SEC_PAIR /* pairing */, CON_SEC__N };
static const char *const CON_SEC_NAME[CON_SEC__N] =
    { "rest", "bpw", "xch", "png", "tsw", "km", "set", "dlv", "arq", "ptt", "ui", "pair" };
static volatile uint8_t  g_con_sec;
static volatile uint32_t g_con_sec_tk[CON_SEC__N];
static uint32_t g_con_sec_tk0[CON_SEC__N], g_con_sec_d[CON_SEC__N];
/* The console's longest g_bus wait, per pump interval, with its call site. A thread spinning in k_mutex_lock yields
 * every try, so the tick sampler above almost never catches it. The wait itself is timed here instead; con_sec_snap()
 * rolls it into the last-interval copy. */
static uint32_t    g_con_bw_cur, g_con_bw;
static const char *g_con_bw_who_cur = "-", *g_con_bw_who = "-";
static uint16_t    g_con_bw_line_cur, g_con_bw_line;
static uint32_t    g_con_bw_at_cur, g_con_bw_at;           /* k_ticks when that wait started */
static char        g_con_bw_cmd_cur[16], g_con_bw_cmd[16];  /* g_cmd_last then: the command line it was for, if any */
/* take a delta of the per-section console ticks since the previous call (ctlb_service: one per pump) */
static void con_sec_snap(void)
{ for (unsigned i = 0; i < CON_SEC__N; i++) { uint32_t t = g_con_sec_tk[i]; g_con_sec_d[i] = t - g_con_sec_tk0[i]; g_con_sec_tk0[i] = t; }
  g_con_bw = g_con_bw_cur; g_con_bw_who = g_con_bw_who_cur; g_con_bw_line = g_con_bw_line_cur; g_con_bw_at = g_con_bw_at_cur;
  for (unsigned i = 0; i < sizeof g_con_bw_cmd; i++) g_con_bw_cmd[i] = g_con_bw_cmd_cur[i];
  g_con_bw_cur = 0; g_con_bw_who_cur = "-"; g_con_bw_line_cur = 0; g_con_bw_at_cur = 0; g_con_bw_cmd_cur[0] = 0; }
/* when the console's longest wait in the last interval started (k_ticks) and the command line it was for */
static uint32_t con_bus_wait_at(const char **cmd) { *cmd = g_con_bw_cmd; return g_con_bw_at; }
/* the console's longest bus wait in the last snapped interval (ms; site via *who/*line) */
static uint32_t con_bus_wait(const char **who, uint16_t *line) { *who = g_con_bw_who; *line = g_con_bw_line; return g_con_bw; }
/* the section that took most of the console's ticks in the last snapped interval (name, ticks) */
static const char *con_sec_top(uint32_t *tk)
{ unsigned b = 0; for (unsigned i = 1; i < CON_SEC__N; i++) if (g_con_sec_d[i] > g_con_sec_d[b]) b = i;
  *tk = g_con_sec_d[b]; return CON_SEC_NAME[b]; }
/* What the console last ran, and when (g_boot_ms): these stamps let a gap in the console idle tick name the command
 * it overlaps. t_req = the line arrived (before g_bus), t0 = g_bus taken (dispatch starts), t1 = dispatch returned —
 * so a gap spent WAITING for the bus (the service thread holding it) reads differently from one spent IN a command. */
static char     g_cmd_last[16];
static uint32_t g_cmd_treq, g_cmd_t0, g_cmd_t1;
static volatile int k_started = 0;

__attribute__((unused)) static void k_thread_exit(void){ __asm__ volatile("cpsid i"); for(;;){} } /* a thread must never return */

/* --- stack paint / high-water / overflow latch ---------------------------------
 * As the MSP has (startup_gd32f303.c): once the RTOS is running the per-thread stacks are the ones at
 * risk, not the MSP. */
#define K_STACK_PAINT 0xC0FFEE5Au
static uint32_t *k_stack_lo[K_MAXTHREAD];       /* lowest word of each thread's stack */
static uint32_t  k_stack_words[K_MAXTHREAD];    /* its size, in words */
static volatile uint8_t k_stack_blown = 0;      /* bitmask: thread i ate its entire stack */

/* bytes never touched — scan up from the low end while the paint survives */
__attribute__((unused)) static uint32_t k_stack_unused(int i){
    uint32_t *p = k_stack_lo[i]; uint32_t n = 0;
    if(!p) return 0;
    while(n < k_stack_words[i] && p[n] == K_STACK_PAINT) n++;
    return n * 4u;
}
/* Cheap canary sweep (one word per thread). The bottom word losing its paint means the stack was
 * fully consumed — i.e. it has already run into whatever .bss sits below it. Latched, not fatal:
 * resetting on detection would destroy the evidence, and the console is the thing you need to read
 * it back. Reported by `kernel info` and `id`. */
__attribute__((unused)) static void k_stack_check(void){
    for(int i = 0; i < k_nthread; i++)
        if(k_stack_lo[i] && k_stack_lo[i][0] != K_STACK_PAINT) k_stack_blown |= (uint8_t)(1u << i);
}

/* create a thread: build an initial frame (exception frame + callee-saved) so the first restore runs fn(). */
__attribute__((unused))
static k_tcb *k_thread_create(void (*fn)(void), uint32_t *stack, uint32_t words, uint8_t prio){
    k_tcb *t = &k_tcbs[k_nthread];
    uint32_t *sp = stack + words;                 /* full-descending: top of stack */
    *(--sp) = 0x01000000u;                        /* xPSR (Thumb) */
    *(--sp) = ((uint32_t)fn) | 1u;                /* PC = fn */
    *(--sp) = (uint32_t)k_thread_exit;            /* LR */
    *(--sp) = 0; *(--sp)=0; *(--sp)=0; *(--sp)=0; /* R12,R3,R2,R1 */
    *(--sp) = 0;                                  /* R0 */
    /* the EXC_RETURN slot PendSV saves/restores per thread (see PendSV_Handler).
     * 0xFFFFFFFD = return to Thread mode, use PSP, basic (non-FP) frame: correct for a thread that
     * has not touched the FPU yet. Pushed first so it lands above r4-r11, matching the memory order
     * `stmdb {r4-r11, lr}` produces (lowest register at the lowest address). */
    *(--sp) = 0xFFFFFFFDu;                        /* EXC_RETURN */
    for(int i=0;i<8;i++) *(--sp)=0;               /* R11..R4 (restored by PendSV_Handler) */
    /* paint everything below the initial frame so the high-water mark is a measurement, and the
     * bottom word doubles as the overflow canary (k_stack_check). */
    for(uint32_t *q = stack; q < sp; q++) *q = K_STACK_PAINT;
    k_stack_lo[k_nthread]    = stack;
    k_stack_words[k_nthread] = words;
    t->sp=sp; t->delay=0; t->state=K_READY; t->prio=prio;
    k_nthread++;
    return t;
}

/* is any thread other than the caller ready to run? The idle thread asks before it sleeps (rtos.inc.c t_idle):
 * a `wfi` taken while the console or the service has work hands the rest of the 1 ms slot to nobody. */
static int k_others_ready(void){
    for(int i = 0; i < k_nthread; i++) if(&k_tcbs[i] != k_current && k_tcbs[i].state == K_READY) return 1;
    return 0;
}
/* scheduler: pick the next READY thread (round-robin), store in k_next. Called from k_pendsv. */
__attribute__((used))
static void k_schedule(void){
    k_tcb *t = k_current ? k_current->next : &k_tcbs[0];
    for(int i=0;i<=k_nthread;i++){ if(t->state==K_READY){ k_next=t; return; } t=t->next; }
    k_next = k_current;   /* nobody ready (the idle thread should always be READY) */
}

/* PendSV context switch (naked). Cortex-M4 HW saves R0-R3,R12,LR,PC,xPSR; we save/restore R4-R11.
 * Strong PendSV_Handler overrides startup's weak default; inert until k_start pends it.
 *
 * EXC_RETURN is stored per thread, in its own stack frame (the standard CMSIS/FreeRTOS shape), and the
 * callee-saved FP registers s16-s31 are saved/restored alongside it when that thread has FP state.
 * EXC_RETURN bit 4 tells the hardware how much to unstack: 0 = the 104-byte extended (FP) frame, 1 = the
 * 32-byte basic frame. Returning with the outgoing thread's EXC_RETURN instead would pop 104 bytes off an
 * incoming 32-byte frame: the incoming thread would resume with PSP 72 bytes too high and return to a
 * garbage address, once per thread per boot (an intermittent wedge, not an instant crash).
 *   - `tst lr, #0x10` — bit 4 clear means this context has live FP state.
 *   - s0-s15 + FPSCR are handled by the hardware in the exception frame; only s16-s31 are ours.
 * Frame layout below the exception frame is now:  [r4..r11][EXC_RETURN]  (k_thread_create builds it).
 *
 * Note: this is needed even without floating-point arithmetic in the source: GCC emits `vldr/vstr d7` as
 * an 8-byte block move (`make novfp` counts them; which functions get one depends on the compiler, e.g. ed25519's
 * modL, which SPAKE2 pairing runs). Those set CONTROL.FPCA just as arithmetic does, on whichever thread runs the
 * code. "No floats" is not a reason to drop the FP save. */
__attribute__((naked, used)) void PendSV_Handler(void){
    __asm__ volatile(
        "cpsid i                 \n"
        "mrs   r0, psp           \n"   /* r0 = current PSP */
        "tst   lr, #0x10         \n"   /* EXC_RETURN bit4: 0 => this context has FP state */
        "it    eq                \n"
        "vstmdbeq r0!, {s16-s31} \n"   /* save the callee-saved FP regs only if so */
        "stmdb r0!, {r4-r11, lr} \n"   /* callee-saved core regs + this thread's EXC_RETURN */
        "ldr   r1, =k_current    \n"
        "ldr   r2, [r1]          \n"
        "str   r0, [r2]          \n"   /* k_current->sp = r0 */
        "push  {r1, lr}          \n"
        "bl    k_schedule        \n"   /* choose k_next */
        "pop   {r1, lr}          \n"
        "ldr   r2, =k_next       \n"
        "ldr   r2, [r2]          \n"
        "str   r2, [r1]          \n"   /* k_current = k_next */
        "ldr   r0, [r2]          \n"   /* r0 = k_next->sp */
        "ldmia r0!, {r4-r11, lr} \n"   /* restore core regs + the incoming thread's EXC_RETURN */
        "tst   lr, #0x10         \n"
        "it    eq                \n"
        "vldmiaeq r0!, {s16-s31} \n"   /* restore its FP regs only if it had them */
        "msr   psp, r0           \n"
        "cpsie i                 \n"
        "bx    lr                \n"   /* EXC_RETURN now matches the frame we are returning to */
    );
}

/* SysTick tick: feed IWDG (so no blocking work can ever starve it), age delays, request a switch.
 * Strong SysTick_Handler overrides startup's weak default; inert until k_start enables TICKINT. */
/* defined further down: the stall supervisor reads the bus-instrumentation globals
 * (g_bus_who / g_bus_t0), which are declared with the mutex below. Prototyped here so the
 * tick can call it without moving either block. */
static void stall_supervisor_tick(void);

__attribute__((used)) void SysTick_Handler(void){
    g_boot_ms++;               /* the uptime clock: first, above every branch and early return */
    if(g_usb_ready){           /* how long has an armed IN packet waited for the host? (two reads, no lock) */
        uint32_t n = usb_cdc_in_done_n();
        /* counted only inside a command: between bench sessions the port is closed, the host driver collects
         * nothing, and an armed packet waiting then is expected. */
        if(g_cmd_t0 && !g_cmd_t1 && usb_cdc_in_busy() && n == g_usbin_last_n){
            if(!g_usbin_since) g_usbin_since = g_boot_ms;
            else if(g_boot_ms - g_usbin_since > g_usbin_max){
                g_usbin_max = g_boot_ms - g_usbin_since; g_usbin_max_end = g_boot_ms; g_usbin_max_keying = g_ctlb_keying;
                for(unsigned _i = 0; _i < sizeof g_usbin_max_cmd; _i++){ g_usbin_max_cmd[_i] = g_cmd_last[_i]; if(!g_cmd_last[_i]) break; } }
        } else g_usbin_since = 0;
        g_usbin_last_n = n;
    }
    /* who is running, per tick, counted always, not only inside a command: the idle loop (no command) is where control
     * messages are pumped. Every reader takes a delta between two of its own snapshots (io.inc.c within one command,
     * ctlb_service per pump), so counting outside a command changes none of them. */
    if(k_started && k_current){
        int _ti = (int)(k_current - k_tcbs);
        g_disp_tk[(_ti >= 0 && _ti < 3) ? _ti : 3]++;
        if(_ti == 0) g_con_sec_tk[g_con_sec < CON_SEC__N ? g_con_sec : CON_SEC_REST]++;   /* console section ticks */
        if(k_tcbs[0].state != K_READY) g_disp_notready++;
    }
    /* Safety first, and before the mode branch on purpose. The PA runaway interlock (io.inc.c) must run
     * whether or not the RTOS was ever started: the ESC recovery path is single-threaded forever, and it is
     * the mode in use when things are already broken. Placing it above the `if(!k_started)` split makes that
     * structural rather than a pair of call sites that can drift apart. It is a pin read plus, at most, one
     * BRR write: no lock, no block, no re-entry. Checked by check_pa_interlock.py. */
    pa_supervisor_tick();
    power_supervisor_tick();
    stall_supervisor_tick();   /* neither idle loop reached in 90 s = wedged. Reset with evidence. */
    if(!k_started){
        /* Console keep-alive without the RTOS: a fixed 1 ms USB-CDC service from the tick, so a long
         * blocking op cannot starve the poll and make the host drop the endpoint (the command's result
         * would then never arrive). Safe from ISR context: usb_cdc_poll() runs entirely under usb_lock()
         * (a PRIMASK save/restore), so a thread mid-poll/mid-ring-RMW has IRQs off and this tick is
         * deferred: no re-entry, no ring race. Paired with the cpsid-atomic SCT HPI strobes (sct.inc.c), so
         * a tick landing mid-strobe is deferred to the inter-byte gap and cannot stretch nRD/nWR.
         * Does not read SYSTICK_CTRL: that would clear COUNTFLAG and break wait_key()'s polled 1 ms
         * timebase (main.c). */
        if(g_usb_ready) usb_cdc_poll();
        /* Supervised IWDG reload, on this path too: the ESC-at-boot recovery mode runs single-threaded
         * forever, and feeding only on the kernel path below would reset the radio every ~20 s in exactly
         * the mode used when things are already broken. Reload only if the foreground signalled progress,
         * so a wedged main loop with healthy interrupts still trips the dog. See the wdt_* block in
         * io.inc.c. */
        if(g_wdt_alive){ g_wdt_alive = 0; REG(0x40003000u)=0xAAAAu; }
        return;                 /* dormant: console service only — no thread aging, no PendSV */
    }
    k_ticks++;
    if(g_wdt_alive){ g_wdt_alive = 0; REG(0x40003000u)=0xAAAAu; }   /* supervised: see above */
    /* Service USB every 1 ms, decoupled from the threads, so a long blocking op that keeps the console thread
     * runnable (sct_boot's ~4-5 s HPI blob + the 2500 ms vocoder load, or a cold DMR TX) cannot starve the poll
     * and make the host drop/reset the endpoint. Safe from ISR context: usb_lock() is a PRIMASK save/restore and
     * getc/putc/poll all take it, so a thread mid-ring-RMW has IRQs off and SysTick cannot preempt it. The SCT
     * HPI byte strobes are cpsid-atomic, so a tick that lands mid-strobe is deferred to the inter-byte gap and
     * cannot stretch the nRD/nWR pulse or move the data setup vs the latch edge (without the atomic strobes this
     * poll corrupts the SCT stream). The IWDG is fed first above, so a (bounded) poll here cannot delay it. */
    if(g_usb_ready) usb_cdc_poll();
    for(int i=0;i<k_nthread;i++)
        if(k_tcbs[i].state==K_DELAY && k_tcbs[i].delay && --k_tcbs[i].delay==0) k_tcbs[i].state=K_READY;
    REG(0xE000ED04u) = (1u<<28);                    /* ICSR PENDSVSET -> tail-chain a context switch */
}

__attribute__((unused)) static void k_yield(void){ if(k_started) REG(0xE000ED04u)=(1u<<28); }
__attribute__((unused)) static void k_delay(uint32_t ticks){
    if(!k_started){ rf_msdelay(ticks); return; }   /* pre-kernel: 1 tick = 1 ms (KTICK_1MS), in time */
    k_current->delay=ticks; k_current->state=K_DELAY; REG(0xE000ED04u)=(1u<<28);
}

/* One thread owns the panel: t_ui (rtos.inc.c). Non-radio work stays out of the radio loops: timing is critical (R-U3).
 * A main-screen frame costs 43-104 ms; painted from inside the keyed TX relay loop it stalls the relay and loses burst-FH
 * calls. t_ui does the keypad scan (its columns are the LCD data bus PE7..PE14: one owner for both), the menu and every
 * paint, reading published state. A console tool that must drive the panel itself (keymon, btns, splash, the audio
 * meters, dash) borrows it: t_ui finishes its pass and parks; the tool draws; ui_return() hands it back with a full
 * repaint. ui_panel_mine() is the runtime twin of the panelthreadcheck gate (rules 5-10): a paint from any other thread
 * while t_ui runs is refused and counted (g_ui_offthread). */
static k_tcb *volatile g_ui_tcb = 0;              /* t_ui, once kernel_go has created it */
static volatile uint8_t g_ui_borrow = 0, g_ui_parked = 0;
static uint32_t g_ui_offthread = 0, g_ui_borrows = 0, g_ui_borrow_to = 0;
static uint32_t g_uit_passes, g_uit_frames, g_uit_frame_max;   /* t_ui: passes, main-screen frames, worst frame ms (`display text`) */
static int ui_panel_mine(void){   /* check_panel_thread rule 7 fails when a painter stops asking (R-C3) */
    return !k_started || !g_ui_tcb || k_current == g_ui_tcb || (g_ui_borrow && g_ui_parked);
}
static void ui_foreign(void);
static void ui_borrow(void){
    if(!k_started || !g_ui_tcb || k_current == g_ui_tcb) return;
    g_ui_borrows++; g_ui_borrow = 1u;
    for(uint32_t t = 0; !g_ui_parked; t++){ if(t >= 500u){ g_ui_borrow_to++; break; } k_delay(1); }   /* a wedged t_ui: 0.5 s, then go */
}
static void ui_return(void){ g_ui_borrow = 0u; ui_foreign(); }   /* the borrower drew behind the cell shadow: repaint in full */

/* --- mutex (recursive, owner+count). Serializes a shared resource (the SCT/AT1846S/codec `bus`). --- */
/* `waiters`: threads spinning in k_mutex_lock right now. Stock's lock (a counting semaphore driven through
 * osMutexWait/osMutexRelease) wakes one waiter on release, so a waiter is guaranteed the next turn. Without that, a
 * waiter spins and yields, and a holder that unlocks and locks again in the same breath (the RX service, one
 * dmr_rx_tick per lock, back to back for a whole call) re-takes it every time: a console command arriving mid-call
 * measured 0.44-0.66 s at the REPL lock (n=12). k_mutex_unlock yields when someone waits. */
typedef struct { volatile k_tcb *owner; volatile int count; volatile int waiters; } k_mutex;
/* Who holds the bus, and who waited: measured, not guessed. A slow key-up (a PTT press measured up to ~1 s of
 * bus-wait) fits two causes that need opposite fixes:
 *   · one long holder: the service loop's locked region runs boot_arm_service (a full DMR entry), rf_tune
 *     (VCO cal + PLL lock) and the codec volume converge;
 *   · starvation: the service thread releases and immediately re-acquires every pass, so a waiting thread only
 *     wins if it is scheduled inside the gap (see `waiters` above).
 * The file/line of the longest holder separates them. Recorded here rather than at the ~40 call sites, for the
 * same reason the device-failure ring lives at its chokepoint: a per-site rule is one people forget.
 * Costs a few clock reads per acquire/release of an uncontended lock and nothing on the recursive path. */
static uint32_t    g_bus_t0        = 0;      /* g_boot_ms at the acquiring (count 0 -> 1) lock. Not DWT, which wraps
                                              * at 35.8 s: the 90 s stall witness's hold_ms could not be right */
static const char *g_bus_who       = "-";    /* and who took it */
static uint16_t    g_bus_line      = 0;
static uint32_t    g_bus_hold_max  = 0;      /* longest hold seen, ms */
static const char *g_bus_hold_who  = "-";
static uint16_t    g_bus_hold_line = 0;
static uint32_t    g_bus_wait_max  = 0;      /* longest wait-to-acquire seen, ms */
static uint32_t    g_bus_handoffs;           /* unlocks that yielded to a waiting thread */
static const char *g_bus_wait_who  = "-";
static uint16_t    g_bus_wait_line = 0;
/* The long holds, not just the longest. max-hold is since boot, so it cannot say what held the bus at a given moment.
 * Every hold >= BUS_LONG_MS is kept (last BUS_LONG_N) with its site and end time on g_boot_ms, so it can be matched
 * against a gap seen elsewhere. The service pass takes the bus at ONE site for its whole locked region, so
 * that region is also timed PER SECTION (g_svs_*, filled by rtos.inc.c's SVS()): the site alone would only ever say
 * "the service pass". Reported by `dmr2 stat`. */
#define BUS_LONG_MS 500u
#define BUS_LONG_N  8u
typedef struct { uint32_t end_ms, hold_ms; const char *who; uint16_t line; } bus_long_t;
static bus_long_t g_bus_long[BUS_LONG_N];
static uint32_t   g_bus_long_n;
enum { SVS_RECON, SVS_ARM, SVS_POLLS, SVS_PLLWD, SVS_CALL, SVS_SET, SVS_CHAN, SVS_VOL, SVS__N };
static const char *const SVS_NAME[SVS__N] =
    { "reconcile", "boot_arm", "react/sq", "pllwd", "call", "settings", "chan", "volume" };
static uint32_t g_svs_max[SVS__N], g_svs_max_end[SVS__N], g_svs_long_n[SVS__N];

/* The bus statistics are g_bus's only. Stamping g_bus_t0/who/line, the wait and hold maxima, the long-hold ring and the
 * handoff count for every mutex would let a g_adc take (an entropy draw, a battery poll) overwrite the stamp of a g_bus
 * hold in progress, so the stall supervisor (g_stallrec) would name the wrong holder. g_adc / g_i2c are plain owner
 * locks. Checked by check_gpio_rmw.py rule 7. Declared here (it is defined with its comment below) so the test can name
 * it. */
static k_mutex g_bus;
__attribute__((unused)) static void k_mutex_lock_at(k_mutex *m, const char *file, uint16_t line){
    if(!k_started) return;   /* pre-kernel: a true no-op, must not touch owner/count. `kernel start`
                              * runs inside the repl's g_bus lock and never returns to unlock it; if the
                              * lock left count=1 it would poison g_bus after activation (t_service would
                              * deadlock on the first command). Post-start, g_bus begins clean (0,0). */
    uint32_t w0 = g_boot_ms;                     /* ms clock, not DWT (see g_bus_t0) */
    int waiting = 0;                              /* counted in m->waiters while this thread spins */
    for(;;){
        __asm__ volatile("cpsid i");
        if(m->owner==0 || m->owner==k_current){
            int fresh = (m->owner==0);            /* a re-entrant take is not an acquire: do not re-stamp */
            m->owner=k_current; m->count++;
            if(waiting) m->waiters--;
            __asm__ volatile("cpsie i");
            if(fresh && m == &g_bus){
                g_bus_t0 = g_boot_ms; g_bus_who = file; g_bus_line = line;
                uint32_t w = (uint32_t)(g_bus_t0 - w0);
                if(w > g_bus_wait_max){ g_bus_wait_max = w; g_bus_wait_who = file; g_bus_wait_line = line; }
                if(k_current == &k_tcbs[0] && w > g_con_bw_cur){   /* the console's longest wait */
                    g_con_bw_cur = w; g_con_bw_who_cur = file; g_con_bw_line_cur = line; g_con_bw_at_cur = k_ticks - w;
                    for(unsigned _i = 0; _i < sizeof g_con_bw_cmd_cur; _i++){ g_con_bw_cmd_cur[_i] = g_cmd_last[_i]; if(!g_cmd_last[_i]) break; }
                    g_con_bw_cmd_cur[sizeof g_con_bw_cmd_cur - 1u] = 0; }
            }
            return;
        }
        if(!waiting){ waiting = 1; m->waiters++; }
        __asm__ volatile("cpsie i");
        k_yield();
    }
}
/* Stamp the call site, then lock. A macro so all ~40 existing k_mutex_lock() call sites gain it free. */
#define k_mutex_lock(m)  k_mutex_lock_at((m), MON_FILE, (uint16_t)MON_LINE)
__attribute__((unused)) static void k_mutex_unlock(k_mutex *m){
    if(!k_started) return;   /* pre-kernel: a true no-op (pairs with the lock no-op) */
    __asm__ volatile("cpsid i");
    int handoff = 0;                                  /* a waiter gets the next turn */
    if(m->owner==k_current && m->count>0 && --m->count==0){
        m->owner=0;
        handoff = (m->waiters > 0);
        uint32_t h = (m == &g_bus) ? (uint32_t)(g_boot_ms - g_bus_t0) : 0u;
        if(h > g_bus_hold_max){ g_bus_hold_max = h; g_bus_hold_who = g_bus_who; g_bus_hold_line = g_bus_line; }
        if(h >= BUS_LONG_MS){                          /* keep it, with when (interrupts are off here) */
            bus_long_t *e = &g_bus_long[g_bus_long_n % BUS_LONG_N];
            e->end_ms = g_boot_ms; e->hold_ms = h; e->who = g_bus_who; e->line = g_bus_line; g_bus_long_n++;
        }
    }
    __asm__ volatile("cpsie i");
    if(handoff){ if(m == &g_bus) g_bus_handoffs++; k_yield(); }   /* stock wakes one waiter on release: let it run */
}
/* Foreground-stall supervisor: "the dog is fed" and "the radio is alive" are different statements.
 *
 * A radio can freeze with the display frozen and the channel knob dead while still enumerated on USB:
 * interrupts and SysTick running, and the IWDG reloaded, because both threads are wedged and the watchdog
 * is fed by the very code that is stuck.
 *
 * Why the watchdog cannot catch this: wdt_kick() is called from ~40 sites that are doing work
 * (sct_field_send_m_real() on every field send, rf_msdelay() on every delay, the TX sustain and PTT release
 * loops every iteration). A loop that spins forever calls them exactly as often as a loop that progresses.
 * Liveness proven by doing work cannot distinguish the two.
 *
 * So liveness is proven the other way: by returning to an idle loop. g_fg_beat advances only at the top of
 * wait_key (the REPL idle loop) and g_svc_beat only at the top of the service loop. A radio doing anything
 * legitimate reaches one of them; a radio wedged behind the bus reaches neither.
 *
 * The deadline is deliberately generous. During a legitimate long TX over the console thread is inside the
 * command and the service thread is blocked on g_bus, so neither beats; but the tick below returns early while
 * PE5 is high, so a keyed transmitter never accumulates stall time, and the PA interlock bounds that at
 * PA_HOT_MAX_MS. The 90 s deadline therefore bounds a wedge with the PA down. Paths that legitimately run longer
 * return to the REPL between blocks (the SCT flash streams a command per block) or pause SysTick entirely (the
 * DFU flash), so neither is affected.
 *
 * It leaves the evidence: a battery pull erases .noinit, so this records the last bus acquirer's file:line into
 * .noinit and then issues a soft reset, which .noinit survives. `log` names the code that was holding the bus. */
#define STALL_NOTE_MS   90000u      /* record the evidence — but do NOT reset yet */
/* Derived, so the ordering cannot collide: two safety ceilings on the same number is the confusion the one-constant
 * rule exists to stop (R-B2). They do not race in practice (this tick returns early while PE5 is high, so a keyed
 * radio accrues no stall time), and check_pa_interlock.py enforces PA_HOT_MAX_MS < STALL_RESET_MS. +60 s keeps the PA
 * interlock strictly first. */
#define STALL_RESET_MS ((MP_PA_INTERLOCK_S + 60u) * 1000u)   /* only now is it certainly not coming back */
#define STALL_MAGIC    0x53544c31u          /* 'STL1' */
static volatile uint32_t g_fg_beat = 0;     /* ++ at the top of wait_key   (REPL idle)    */
static volatile uint32_t g_svc_beat = 0;    /* ++ at the top of t_service  (service idle) */
/* A console loop that waits on the operator is alive. ledscan, btns, keymon, keys map, hop auto/run and dash loop until
 * a key, inside dispatch, so wait_key never runs; without this the stall supervisor would write a "stall observed"
 * witness at 90 s (overwriting any real one in .noinit) and soft-reset the radio at 360 s, and the IWDG would not be fed.
 * Each such loop calls this once per pass: the heartbeat says the console thread is turning, the kick feeds the IWDG. A
 * wedge still stops beating, which is what the supervisor exists to catch. */
static inline void console_loop_alive(void){ g_fg_beat++; wdt_kick(); }
static uint32_t g_stall_fg = 0, g_stall_svc = 0, g_stall_ms = 0;
static struct {
    uint32_t magic;
    const char *who;      /* the last bus acquirer: a flash pointer, valid across a soft reset */
    uint32_t line, hold_ms, fg, svc;
    uint32_t reset;       /* 0 = stall observed and the radio recovered; 1 = the supervisor reset it */
} g_stallrec __attribute__((section(".noinit"), used));

static void stall_supervisor_tick(void){
    /* Honour the recovery boot. The ESC path deliberately starts no watchdog so a reset loop always
     * has a way back; a supervisor that resets anyway would take that away. */
    if(!g_wdt_on) return;
    /* A keyed transmitter is not a stall. During a legitimate long over the console thread is inside the
     * command and the service thread is blocked on g_bus, so neither beats, and a legal key (up to the 5-min
     * interlock) far exceeds the 90 s note threshold, which would write a misleading "stall observed" record
     * for a radio that was working perfectly. PE5 high is
     * the same truth the PA interlock watches (the pin, not a flag), and that interlock force-drops
     * the PA at PA_HOT_MAX_MS — so this can postpone the supervisor by at most that, never forever. */
    if((GPIO_ODR(GPIO_BASE(4)) >> 5) & 1u){ g_stall_ms = 0; return; }
    if(g_fg_beat != g_stall_fg || g_svc_beat != g_stall_svc){
        g_stall_fg = g_fg_beat; g_stall_svc = g_svc_beat; g_stall_ms = 0; return;
    }
    g_stall_ms++;
    /* Record first, reset much later. A radio can freeze for minutes (panel dead, REPL silent) and then
     * come back by itself (a livelock that ends the moment a host drains the USB ring); a 90 s auto-reset
     * would reboot a radio that was going to recover, and destroy the state that explained it. So 90 s
     * captures the witness and keeps running; only STALL_RESET_MS with neither idle loop reached concludes
     * it is never coming back. */
    if(g_stall_ms == STALL_NOTE_MS){
        g_stallrec.magic   = STALL_MAGIC;
        g_stallrec.who     = g_bus_who;
        g_stallrec.line    = g_bus_line;
        g_stallrec.hold_ms = (uint32_t)(g_boot_ms - g_bus_t0);
        g_stallrec.fg      = g_fg_beat;
        g_stallrec.svc     = g_svc_beat;
        g_stallrec.reset   = 0;                /* observed and survived, unless the line below runs */
        return;
    }
    if(g_stall_ms < STALL_RESET_MS) return;
    pa_force_off_raw();                       /* RF safe first, exactly as the fault landing pad does */
    g_stallrec.reset = 1;
    mcu_soft_reset();                         /* AIRCR SYSRESETREQ, a soft reset: .noinit survives */
}

/* basename, so a report says "rtos.inc.c:111" not the whole build path */
static void puts_base(const char *p){
    if(!p){ puts_("-"); return; }
    const char *b = p;
    for(const char *q = p; *q; q++) if(*q=='/' || *q=='\\') b = q+1;
    puts_(b);
}

/* --- message queue (mailbox), single-word messages: the driver-command IPC (stock's osMessageGet). --- */
#define K_QDEPTH 16
typedef struct { volatile uint32_t buf[K_QDEPTH]; volatile uint8_t h,t; } k_queue;
/* PRIMASK saved and put back: a put/get from inside a caller's own IRQ-off window (or an ISR) must not switch
 * interrupts back on under it */
__attribute__((unused)) static int k_queue_put(k_queue *q, uint32_t msg){
    uint32_t ipm = mon_irq_save();
    uint8_t nh=(uint8_t)((q->h+1)%K_QDEPTH);
    if(nh==q->t){ mon_irq_restore(ipm); return 0; }      /* full */
    q->buf[q->h]=msg; q->h=nh; mon_irq_restore(ipm); return 1;
}
__attribute__((unused)) static int k_queue_get(k_queue *q, uint32_t *msg){
    uint32_t ipm = mon_irq_save();
    if(q->h==q->t){ mon_irq_restore(ipm); return 0; }    /* empty */
    *msg=q->buf[q->t]; q->t=(uint8_t)((q->t+1)%K_QDEPTH); mon_irq_restore(ipm); return 1;
}

/* --- the shared bit-banged bus (SCT HPI + AT1846S + codec relay) serialized behind one owner mutex.
 * Commands (console thread) and the background polls (service thread) both take it, so a transaction is
 * never interleaved (no codec/baseband state races). In pre-kernel single-threaded mode it is a no-op. --- */
/* static k_mutex g_bus; is declared above k_mutex_lock_at (the statistics are scoped to it) */

/* Cooperative bus-yield point for long-running commands (constraint 2 in the header). The REPL holds
 * g_bus for the whole command (so every command + multi-packet sequence like the SCT boot or a voice
 * frame stays atomic: the safe default). A multi-second command that would otherwise starve the
 * service thread calls bus_yield() at a safe point (between whole transactions, never mid-SCT-boot /
 * mid-voice-frame): it fully releases g_bus, lets the scheduler run the service thread (volume knob /
 * background polls), then re-acquires. No-op pre-kernel. This keeps atomicity where it's needed and
 * adds concurrency only where it is provably safe, rather than locking every primitive (which would
 * corrupt the atomic HPI sequences). */
__attribute__((unused)) static void bus_yield(void){
    if(!k_started) return;
    k_mutex_unlock(&g_bus);   /* release the repl's whole-command hold */
    k_yield();                /* scheduler runs t_service (which can now take g_bus) */
    k_mutex_lock(&g_bus);     /* re-acquire before the command's next transaction */
}

/* Thread stack sizes, measured (-fstack-usage + the call graph), not guessed.
 *
 * Every switch costs, per thread: extended exception frame 104 (once any thread touches the FPU, all of
 * them inherit extended frames; see PendSV_Handler) + r4-r11 & EXC_RETURN 36 + s16-s31 64 = 204 bytes, on
 * top of the thread's own call tree. The per-member comments give each thread's measured chain and peak.
 *
 * They are painted and canaried (k_stack_paint/k_stack_check), so when one is wrong the radio says so via
 * `kernel info` / `id` instead of corrupting .bss silently.
 * Note: do not shrink these on the grounds that "peak used" looks small: peak is a lower bound (a frame
 * allocated but never written leaves paint behind), and the static call graph misses indirect calls. */
/* Guard bands between the PSP stacks. The full-descending stacks are packed into one struct so their order is
 * guaranteed contiguous (bare declarations are subject to -fdata-sections reordering). A dead K_GUARD_WORDS band sits
 * immediately below each stack (the way it grows), so a marginal overflow lands in a guard (caught by k_guard_check)
 * instead of silently corrupting the neighbouring thread's stack, where one overflow would present as a different
 * subsystem dying on each boot. The bottom-word canary (k_stack_check) still catches a stack that ate its whole self.
 * aligned(8): every stack 8-byte aligned (AAPCS); every member offset here is a multiple of 8. */
#define K_GUARD_WORDS 8u
/* the panel thread's stack. Measured (gcc -Os -fcallgraph-info=su, the shipped flags, main + st7735 +
 * crypto-core TUs): the deepest t_ui chain is 1,936 B — t_ui -> ui_tick (208) -> ui_main (344, noinline for this) -> home_chan
 * (1,096: four hrow scratch rows) -> lcd_aa_box (240); the gather's lazy cal/NAND read is shallower. On top: an exception's FP
 * frame (26 words) + PendSV's saved r4-r11 and s16-s31 (24 words) = 200 B. 2,560 B leaves ~420 B (17 %); indirect calls (the
 * Hop View's two lookups) are not in the static figure. Re-measure when a painter grows; `kernel info` free= and the canary. */
#define K_UI_STACK_WORDS 640u
static struct {
    uint32_t guard0[K_GUARD_WORDS];      /* below console */
    uint32_t console[1536];              /* 6 KB: REPL + every command handler (pair/ed25519/hkdf).
                                          * The static worst is 3,096 B (-Os -fcallgraph-info=su: repl -> dispatch -> dmr listen ->
                                          * pair_arm -> spake2_start -> ed25519 add, 1,176) + a ~200 B switch frame, but indirect calls
                                          * are not in that figure: measured with `kernel info` after pairing runs, the console peak
                                          * reached 4,084 B, so 4 KB leaves no margin on the thread that runs the pairing crypto, where
                                          * an exception frame (up to 104 B with FPU state) lands on top of the deepest call. RAM allows
                                          * 6 KB (the MSP region read 8,232 B with a 2,092 B peak). `kernel info` free= and the canary
                                          * remain the check. */
    uint32_t guard1[K_GUARD_WORDS];      /* below service */
    uint32_t service[896];               /* 3.5 KB: measured `kernel info` peak 2,084 B, 1.5 KB margin kept (the static graph
                                          * reads low here, 1,484 B, because the arm tables dispatch through pointers, so the
                                          * measured peak is the figure). Background polls and the v3 AES decrypt run on this
                                          * thread: aesfh_voice_rx_frame -> v3_rekey -> hkdf_sha256(+hmac+sha256) is a ~1.9 KB
                                          * call chain (measured -fstack-usage, -Os). Note: 2 KB is too small: the canary is
                                          * eaten and garbage MI is scribbled into adjacent RAM (corruption only when
                                          * encrypted). */
    uint32_t guard2[K_GUARD_WORDS];      /* below idle */
    uint32_t idle[192];                  /* 768 B: usb_cdc_poll chain (static 224 B, measured peak 216 B) + a ~200 B switch frame */
    uint32_t guard3[K_GUARD_WORDS];      /* cap above idle, and below ui */
    uint32_t ui[K_UI_STACK_WORDS];       /* 2.5 KB: the panel thread (t_ui, rtos.inc.c): the keypad scan, the menu,
                                          * every paint. Sized from the measured call graph — see K_UI_STACK_WORDS. */
    uint32_t guard4[K_GUARD_WORDS];      /* cap above ui */
} k_stk __attribute__((aligned(8)));
static volatile uint8_t k_guard_blown = 0;   /* bit i set = guard band i overwritten (a neighbour stack overflowed into it) */
__attribute__((unused)) static void k_guard_paint(void){
    for(unsigned i=0;i<K_GUARD_WORDS;i++)
        k_stk.guard0[i]=k_stk.guard1[i]=k_stk.guard2[i]=k_stk.guard3[i]=k_stk.guard4[i]=K_STACK_PAINT;
}
__attribute__((unused)) static void k_guard_check(void){
    for(unsigned i=0;i<K_GUARD_WORDS;i++){
        if(k_stk.guard0[i]!=K_STACK_PAINT) k_guard_blown|=1u;
        if(k_stk.guard1[i]!=K_STACK_PAINT) k_guard_blown|=2u;
        if(k_stk.guard2[i]!=K_STACK_PAINT) k_guard_blown|=4u;
        if(k_stk.guard3[i]!=K_STACK_PAINT) k_guard_blown|=8u;
        if(k_stk.guard4[i]!=K_STACK_PAINT) k_guard_blown|=16u;   /* above the panel thread */
    }
}


/* start the scheduler (called by kernel_go() at every normal boot, and by `kernel start` from ESC
 * recovery). Wires the ring, sets PendSV=lowest prio, enables the SysTick tick, launches thread 0, and
 * never returns. The first-launch asm is exercised by every boot. */
__attribute__((unused))
static void k_start(uint32_t tick_reload){
    for(int i=0;i<k_nthread;i++) k_tcbs[i].next=&k_tcbs[(i+1)%k_nthread];
    k_current=&k_tcbs[0]; k_next=&k_tcbs[0]; k_started=1;
    /* SHPR3: PendSV is bits[23:16], SysTick is bits[31:24]. PendSV must be the lowest priority (0xFF)
     * so the tick-pended context switch tail-chains after SysTick returns to thread level, never
     * preempting SysTick mid-handler (which would save/restore the wrong R4-R11 and fault). SysTick stays
     * at its reset 0x00 (highest). USB, USART1, UART3, EXTI0, EXTI5_9 and TIMER4 are live too; what
     * matters is that PendSV stays the lowest of them. */
    REG(0xE000ED20u)=(REG(0xE000ED20u)&0xFF00FFFFu)|0x00FF0000u;                    /* SHPR3: PendSV(b23:16) = 0xFF */
    SYSTICK_LOAD=tick_reload; SYSTICK_VAL=0u; SYSTICK_CTRL=SYSTICK_CSR_RUN; /* SysTick ENABLE|TICKINT|CLKSOURCE (kernel tick) */
    __asm__ volatile("cpsie i" ::: "memory");   /* the scheduler requires global IRQs: guarantee PRIMASK clear regardless of ambient REPL state */
    /* `adds r0,#4` skips the EXC_RETURN slot that k_thread_create places above r4-r11 (see
     * PendSV_Handler). This launch does not perform an exception return: it pops the
     * built frame by hand — so it must consume that word explicitly. Omitting it would leave PSP one
     * word low and thread 0 would pop its R0 from the EXC_RETURN value.
     * CONTROL=2 sets SPSEL=1 (use PSP) with FPCA=0, which is why the initial EXC_RETURN is the
     * BASIC-frame 0xFFFFFFFD. */
    __asm__ volatile(
        "ldr   r0, =k_current \n" "ldr r0,[r0] \n" "ldr r0,[r0] \n"  /* r0 = thread0 sp */
        "ldmia r0!, {r4-r11}  \n"                                    /* restore callee-saved */
        "adds  r0, #4         \n"                                    /* skip the EXC_RETURN slot */
        "msr   psp, r0        \n" "movs r0,#2 \n" "msr control,r0 \n" "isb \n"  /* use PSP, thread mode */
        "pop   {r0-r3, r12, lr}\n" "pop {pc} \n"                     /* pop built frame; jump into fn */
    );
}

/* the context of an SCT reset, for sct.inc.c's lifetime log (kept here so sct.inc.c needs no kernel symbols):
 * uptime, the running thread (0 console, 1 service, 2 idle; 9 = pre-kernel) and the console's last command line */
static void sctlife_ctx(uint32_t *at_ms, uint8_t *th, char *cmd, unsigned n)
{
    unsigned i;
    *at_ms = g_boot_ms;
    *th = (uint8_t)(k_started && k_current ? (unsigned)(k_current - k_tcbs) : 9u);
    for (i = 0; i + 1u < n && g_cmd_last[i]; i++) cmd[i] = g_cmd_last[i];
    cmd[i] = 0;
}

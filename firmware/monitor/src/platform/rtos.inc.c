/* MON-TU-GUARD */  /* the include order in main.c is load-bearing; this makes a wrong order a compile error instead of a confusing one. */
/* fwd: channels.inc.c is the last amalgamation unit; this file is included before it. */
static void chan_service(void);
static void settings_service(void);   /* settings_apply.inc.c, included later */
static void call_service(void);       /* call_wire.inc.c, included later */

#ifndef MON_UNIT_AUDIO
#error "rtos.inc.c must be #included AFTER audio.inc.c"
#endif
#ifndef MON_UNIT_ENGINE
#error "rtos.inc.c must be #included AFTER engine.inc.c"
#endif
#ifndef MON_UNIT_IO
#error "rtos.inc.c must be #included AFTER io.inc.c"
#endif
#ifndef MON_UNIT_KERNEL
#error "rtos.inc.c must be #included AFTER kernel.inc.c"
#endif
#ifndef MON_UNIT_RF
#error "rtos.inc.c must be #included AFTER rf.inc.c"
#endif
#ifndef MON_UNIT_SCT
#error "rtos.inc.c must be #included AFTER sct.inc.c"
#endif
#ifndef MON_UNIT_VOICE
#error "rtos.inc.c must be #included AFTER voice.inc.c"
#endif
#define MON_UNIT_RTOS 1
/* rtos.inc.c — amalgamation unit, included late. RTOS activation: the worker threads + `kernel start`.
 * Modeled on stock: a console thread (the REPL), a service thread that owns the background polls under
 * the `g_bus` mutex, an idle thread that keeps USB serviced, and the panel thread (t_ui). The RTOS
 * auto-starts on every normal boot (main.c calls kernel_go()); `kernel start` is the manual activation
 * used only from the ESC-at-boot recovery mode (which stays single-threaded, no watchdog), so that
 * recovery path is the way back if the scheduler ever misbehaves: a power-cycle + ESC returns to the
 * single-threaded monitor.
 *
 * Each thread has its own fault landing pad (mon_setjmp in its never-returning frame): a fault puts the
 * RF safe first (pa_fault_land), gives back every lock it held, and resumes that thread's own loop. */

static void repl(void);   /* fwd-decl: defined in main.c after the includes */

/* idle: lowest priority. Pumps USB so it keeps flowing during a long blocking console command (when
 * t_console is busy in dispatch and not polling). This is safe: usb_cdc.c wraps its ring/EP RMW in
 * a PRIMASK critical section (usb_lock), so idle's poll cannot corrupt the console thread's putc/getc.
 * The WFI sleeps until the next tick after each poll, so idle services USB ~once per scheduling slot
 * without spinning (no tick/IRQ starvation). */
static void t_idle(void){
    /* own landing pad: with a single global one, a fault here would longjmp onto the console
     * thread's stack. The setjmp must sit in this frame; t_idle never returns, so the frame is
     * valid forever. */
    { int s = mon_fault_slot();
      if(s >= 0){ if(mon_setjmp(g_fault_jmp[s]) != 0){ pa_fault_land(); mon_fault_land_owners(0); mon_fault_release_bus(); }   /* the full trip */
                  g_fault_armed[s] = 1; } }
    /* Sleep only when nobody else can run. The scheduler is round-robin (k_schedule ignores prio), so idle gets a turn even
     * while the console or the service has work; an unconditional `wfi` would hold the CPU asleep until the next tick, up to
     * 1 ms of every round given to no one (measured: a NAND backup page whose bit-banging costs ~30 ms of CPU took 87 ms). An
     * idle thread runs only when nothing else is ready (the RTOS norm, and stock's on its RTOS): with work pending, idle polls
     * USB and hands the CPU straight back (k_yield); with every thread blocked (console and service sleep in k_delay between
     * passes) it sleeps, so a quiet radio still spends its time in `wfi`. An interrupt that readies a thread between the check
     * and the `wfi` pends PendSV, which tail-chains before the `wfi` executes, so the race only ever costs one switch. */
    for(;;){ usb_cdc_poll(); if(k_others_ready()) k_yield(); else __asm__ volatile("wfi"); }
}

/* t_ui: the panel's thread (R-U3; the ownership rules are at ui_panel_mine, kernel.inc.c).
 * Everything the front panel does, and nothing the radio does: the keypad scan (km_poll: its column drives are the LCD
 * data bus, so scan and paint share this one thread), the menu (key routing, the inactivity exit, its 20 Hz repaint), and
 * the main screen every UI_DASH_MS. It reads what the radio publishes and requests through the settings queue (R-U2); it
 * takes no g_bus. Painting must not run in the console thread (which keys every front-panel over) or inside the TX relay
 * loop. It sleeps 1 ms per pass, so it shares the CPU round-robin like any other thread: a frame can cost the radio threads
 * one 1 ms turn, never the whole frame (measured by the relay's own gap counters). */
#define UI_DASH_MS 30u
static void t_ui(void){
    { int s = mon_fault_slot();
      if(s >= 0){ if(mon_setjmp(g_fault_jmp[s]) != 0){ pa_fault_land(); mon_fault_land_owners(0); mon_fault_release_bus(); g_ui_parked = 0u; }   /* a fault in a painter: back to the
                  * top, unparked, and every lock it held given back (g_i2c — the FM tuner; g_nand — the lazy cal read); it holds no g_bus */
                  g_fault_armed[s] = 1; } }
    uint32_t dash = 0;
    for(;;){
        if(g_ui_borrow){ g_ui_parked = 1u; k_delay(1); continue; }   /* a console tool has the panel */
        g_ui_parked = 0u;
        g_uit_passes++;
        km_tick_1ms();                                    /* the keypad scan + the menu's tick (exit + 20 Hz repaint) */
        if((g_dash_idle || g_hb_on) && ++dash >= UI_DASH_MS){
            dash = 0;
            uint32_t t0 = DWT_CYCCNT; ui_tick();
            uint32_t ms = (DWT_CYCCNT - t0) / CYCLES_PER_MS;   /* the frame's cost, as the relay's step timer measures it */
            g_uit_frames++;
            if(ms > g_uit_frame_max) g_uit_frame_max = ms;
            if(ms > g_ui_frame_over) g_ui_frame_over = ms;      /* the TX relay reports it per over (g_rl_stepmax[0]) */
        }
        k_delay(1);
    }
}

/* service: runs the background react/squelch/micbias polls under the bus mutex, so they can never
 * interleave a console command's bus transaction (the state-race fix). ~10/s via the kernel tick. */
static uint32_t g_svc_vol_ms = 0;   /* last volume-knob poll, k_ticks: time-based, see below */
/* USB re-present watchdog: USB must work even if the cable was not plugged in during boot.
 *
 * usb_cdc_init() raises PE2 (the D+ pull-up) at boot whether or not a cable is there. A radio booted
 * with the cable out sits with D+ already pulled up; plugging in later does not reliably produce the
 * attach the host needs, and without this the radio stays unreachable until a power cycle. (SysTick
 * pumps USB whenever it is up, not only when the console is on it; that is the other half.) A device
 * which has no host must keep offering itself.
 *
 * Why this is safe: it runs only when usb_cdc_configured() is false. A working link is never touched,
 * so it cannot break the console, a bench run, or a `dfu` transfer (during which USB is configured by
 * definition). USB is also the recovery net, which is why this is gated on the link already being down
 * rather than on any cleverer condition.
 *
 * The detach is spread over two service passes (~100 ms apart) instead of blocking: PE2 low, then a
 * full usb_cdc_bringup() on the next pass. Hosts debounce an attach over ~100 ms, and this thread's
 * period is already that. With no cable at all this simply toggles a pin every few seconds into
 * nothing, which costs nothing and harms nothing.
 * Counted in g_usb_reconn and reported by `usb`, so "did it ever have to do this?" is answerable. */
static void usb_represent_service(void){
    if(!g_usb_ready) return;                       /* USB was never brought up: nothing to offer */
    if(usb_cdc_configured()){                      /* healthy: never touch a working link */
        g_usb_unconf_t = 0; g_usb_detached = 0; g_usb_backoff = 0; return;
    }
    if(g_usb_detached){                            /* phase 2: ~100 ms of SE0 has elapsed */
        g_usb_detached = 0;
        usb_cdc_bringup();                         /* peripheral reset + PE2 high = a fresh attach */
        g_usb_reconn++;
        return;
    }
    if(!g_usb_backoff) g_usb_backoff = USB_REPRESENT_MS;
    if(!g_usb_unconf_t){ g_usb_unconf_t = k_ticks | 1u; return; }   /* start timing (never 0) */
    if((uint32_t)(k_ticks - g_usb_unconf_t) < g_usb_backoff) return;
    g_usb_unconf_t = k_ticks | 1u;
    /* Back off while it is not working: a fixed 4 s retry shows in the host's log as the bus being reset
     * constantly. Doubles to a 64 s ceiling and resets the moment a host actually configures the device,
     * so a genuine re-attach still happens within seconds. */
    if(g_usb_backoff < 64000u) g_usb_backoff = (uint16_t)(g_usb_backoff * 2u);
    pin_pe2_usb(0);                                /* phase 1: drop D+: the host sees a detach */
    g_usb_detached = 1;
}

static void t_service(void){
    /* t_service touches the SCT / AT1846S / codec bus on every 100 ms tick, so it is the likeliest
     * context to take a bad access. A fault lands back here and resumes its own loop (a shared landing
     * pad would put two threads on one stack). The setjmp is in t_service's frame (which never returns),
     * and on recovery g_bus is dropped only if this thread holds it; the poll below takes it every
     * iteration. */
    { int s = mon_fault_slot();
      if(s >= 0){
          /* RF safe before the bus is freed: a hard fault taken mid-TX must not leave the PA keyed
           * (recovering the firmware is not recovering the radio). */
          if(mon_setjmp(g_fault_jmp[s]) != 0){ pa_fault_land(); mon_fault_land_owners(0); mon_fault_release_bus(); g_fault_svc++; }   /* the full trip */
          g_fault_armed[s] = 1;
      } }
    for(;;){
        g_svc_beat++;              /* the service half of the liveness proof, before the lock,
                                    * so "blocked on g_bus forever" reads as stalled, which it is. */
        k_mutex_lock(&g_bus);
        if(!g_sctcap){                         /* during an SCT capture, only the inbound reader may touch
                                                * the bus — mirror wait_key's !g_sctcap gate so the react
                                                * loops don't corrupt the capture. */
            /* Keyed-flag reconciler: the PA pin is the truth, g_tx_active is intent. rf_tx_off clears the
             * flag on the normal un-key, and hw_apply's HW_RX branch catches a g_rf_dir drift, but the
             * ISR/fault force-off paths (pa_supervisor_tick, power-hold, the fault landing pad above) drop
             * PE5 raw without clearing g_tx_active. A stranded flag (a) shows false red TX (st.tx =
             * g_tx_active), (b) jams the front-panel key gate (`!g_tx_active`, main.c) so the next press
             * does nothing, and (c) makes radio_rx_service return early (mode_dmr), so the strand
             * deadlocks: the flag blocks the very service that would clear it. This runs before that gate,
             * every service pass, with the bus held: if the flag says keyed but the pin says not, run the
             * proper un-key (returns the AT1846S/antenna/front-end to RX and clears g_tx_active). Counted +
             * logged (PLOG_TXLEAK) exactly like the hw_apply catch. */
/* time one section of the locked service pass: per-section max (+ when) and a count of >= BUS_LONG_MS runs */
#define SVS(i, stmt) do { uint32_t _c0 = DWT_CYCCNT; stmt; \
        uint32_t _m = (uint32_t)(DWT_CYCCNT - _c0) / CYCLES_PER_MS; \
        if(_m > g_svs_max[i]){ g_svs_max[i] = _m; g_svs_max_end[i] = g_boot_ms; } \
        if(_m >= BUS_LONG_MS) g_svs_long_n[i]++; } while(0)
            SVS(SVS_RECON, if(g_tx_active && !pin_pe5_pa_get()){
                if(g_tx_flag_leaks < 0xFFFFu) g_tx_flag_leaks++;
                plog_add(PLOG_TXLEAK, (uint8_t)g_rf_dir, 0xFFu, 0, (uint8_t)g_mode);
                rf_tx_off();                   /* full un-key: AT1846S 0x30->RX, PE5/PE6/PC4 to RX, g_tx_active=0 */
            });
            SVS(SVS_ARM, boot_arm_service());   /* one-shot: the saved-mode arm, kept off the boot path
                                                * so a hung SCT cannot stop USB from enumerating (R-B8).
                                                * See mode_dmr.inc.c. */
            /* Close the boot quiet window when the arm stops being pending.
             * One site rather than three inside boot_arm_service (proceed / gave-up / retry), so a
             * future exit path cannot leave the amp held off — which would be a radio that boots
             * permanently silent. Idempotent, so running it every pass costs nothing, and
             * `audio bootstate` reports "quiet window: STILL OPEN" if it ever does not close. */
            if(!g_boot_arm_pending) audio_quiet_end();
            SVS(SVS_POLLS, {
            if(g_audreact)       audreact_poll();   /* there is no DMR react loop (harmful; see voice.inc.c) */
            if(g_squelch)        squelch_poll();
            if(g_micbias_hold)   micbias_poll(); });
            SVS(SVS_PLLWD, pll_watchdog_poll()); /* stock's 100 ms AT1846S PLL-unlock repair */
            SVS(SVS_CALL, call_service());     /* call timeouts; can key (CALL_END on a
                                                * ring timeout). Bus already held here. */
            SVS(SVS_SET, settings_service());  /* deferred settings whose apply is a device
                                                * call (volume, mode, frequency, band width). Here
                                                * because the bus is already held. */
            /* chan_service() runs on the console thread's idle tick (main.c, beside settings_drain), not here: a
             * channel select is variable writes + settings deferrals (this thread performs the retune / mode entry
             * above, in SVS_SET), and the channel store has one writer: the console thread (the menu drain, the one
             * save, `chan`). The SVS_CHAN bucket stays in the table and reads 0. */
        }
        /* Time-gated, not a pass-count divider: "every 4th pass" means "every 400 ms" only while the
         * loop's period is exactly 100 ms, and an idle pass with the background RX service can take
         * ~240 ms (chan_d_recv waits up to 140 ms for the SCT), which would silently slow the knob
         * follow. Gating on elapsed time makes the cadence independent of whatever else this thread
         * grows. */
        if((uint32_t)(k_ticks - g_svc_vol_ms) >= 400u){ g_svc_vol_ms = k_ticks; SVS(SVS_VOL, hw_volume_poll()); }
        batt_service(k_ticks, g_tx_active != 0);   /* battery gauge + low-battery alert (same thread as the knob ADC) */
        k_stack_check();   /* one word per thread, ~10/s: latches a stack that ate itself */
        k_guard_check();   /* the between-stacks guard bands: latches a neighbour overflow */
        k_mutex_unlock(&g_bus);
        /* The background RX service: this is what makes a switched-on, armed radio actually listen
         * (without it the RX loop would be reachable only from `dmr2 rx`).
         * Note: called with g_bus released, deliberately. radio_rx_service() takes the mutex per tick
         * so the console and the volume poll interleave between ticks; calling it above, inside the
         * locked region, would deadlock on a non-recursive mutex.
         * The radio, not the GUI, owns the RFIC: this call is also what publishes the RSSI that
         * ui_tick() renders (see the RADIO <-> GUI boundary block in mode_dmr.inc.c). */
        usb_represent_service();   /* keep offering the device while no host has it.
                                    * Outside the g_bus region deliberately: it touches only the
                                    * USB peripheral and PE2, never the SCT/RFIC/codec bus. */
        int rx_call = radio_rx_service();
        if(!rx_call) ana_rx_service();   /* FM: answer the SCT's NEW_EVENT reports (mode_fm.inc.c); a no-op outside FM */
        /* radio_rx_service() blocks for ~RADIO_RX_WINDOW_MS (90 ms) listening back-to-back, so this
         * delay is only the remainder of the ~100 ms service period. Keeping the outer cadence at
         * ~100 ms matters: squelch_poll / pll_watchdog_poll run once per pass and are designed for that
         * rate; speeding the loop up would silently speed them up too (the volume-knob trap above). */
        k_delay(rx_call ? 1 : 10);
    }
}

/* console: the interactive REPL. dispatch() takes g_bus internally (see repl in main.c). */
static void t_console(void){ repl(); }

/* Create the worker threads and start the scheduler. Never returns (t_console runs the REPL). Shared
 * by the `kernel start` command and the default-on boot autostart (main.c). thread 0 = console
 * (launched first by k_start), then service, then idle, then ui. */
/* Stack sizes are derived from the arrays, not restated: a restated literal silently keeps the old
 * size when an array is resized. */
#define K_STACK_WORDS(a) ((uint32_t)(sizeof (a) / sizeof (a)[0]))
static void kernel_go(void){
    k_guard_paint();                                              /* dead-word bands between the stacks */
    k_thread_create(t_console, k_stk.console, K_STACK_WORDS(k_stk.console), 0x10);
    k_thread_create(t_service, k_stk.service, K_STACK_WORDS(k_stk.service), 0x20);
    k_thread_create(t_idle,    k_stk.idle,    K_STACK_WORDS(k_stk.idle),    0x40);
    /* the panel thread last: index 3, so the per-thread tick buckets keep 0 console / 1 service / 2 idle */
    g_ui_tcb = k_thread_create(t_ui, k_stk.ui, K_STACK_WORDS(k_stk.ui), 0x30);
    k_start(KTICK_1MS);                                            /* never returns — scheduler takes over */
}

static void cmd_kernel(int argc, char *argv[]){
    if(argc>1 && streq(argv[1],"start")){
        if(k_started){ puts_("kernel already running\n"); return; }
        puts_("\nStarting preemptive RTOS: console + service + idle threads, bus mutex serializes the\n"
              "SCT/AT1846S/codec bus. If anything misbehaves, POWER-CYCLE to return to single-thread.\n");
        usb_poll_delay_ms(USB_FLUSH_MS);     /* flush this message to the host (clock-accurate, not a spin count) */
        kernel_go();
    } else if(argc>1 && streq(argv[1],"info")){
        puts_("kernel: "); puts_(k_started?"RUNNING (preemptive)":"dormant (single-thread)");
        puts_("  ticks="); putdec(k_ticks); puts_(" threads="); putdec((uint32_t)k_nthread);
        puts_(" bus="); puts_(g_bus.owner?"locked":"free"); putc_('\n');
        /* the per-thread stacks are the ones at risk once the RTOS runs (`id`'s stack line is the
         * MSP, which is nearly idle by then). peak is a lower bound. */
        { static const char *NM[4] = { "console", "service", "idle   ", "ui     " };   /* thread 3 = t_ui */
          for(int i=0;i<k_nthread;i++){
              uint32_t tot = k_stack_words[i]*4u, freeb = k_stack_unused(i);
              puts_("  ["); putdec((uint32_t)i); puts_("] ");
              puts_(i<4?NM[i]:"thread "); puts_(" size "); putdec(tot);
              puts_(" B, peak "); putdec(tot-freeb); puts_(" B, free "); putdec(freeb); puts_(" B");
              if(k_stack_blown & (1u<<i)) puts_("   *** OVERFLOWED — this stack ate its canary ***");
              else if(freeb < 256u)       puts_("   ** under 256 B free **");
              putc_('\n');
          } }
    } else {
        puts_("usage: kernel start | info\n");
        puts_("  start = activate the stock-modeled preemptive RTOS (console+service+idle threads, bus mutex).\n");
        puts_("  The boot starts it (main.c) — `kernel start` only matters on a build/boot that left it dormant.\n");   /* the boot autostarts it */
    }
}

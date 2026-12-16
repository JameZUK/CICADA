/* ===================== devcheck.inc.c — project-wide fault capture, with traceable codes =========
 * Every write is checked, and every failure is captured and shown (R-C2).
 *
 * What this is: one place every detected fault in the firmware is reported to. Each fault has a stable
 * numeric code that is greppable in the source, printable on the screen, listable with `fault list`, and
 * never reused, so someone who sees `E-0102` on the panel can find exactly what raised it without reading
 * the code, and a bench log that mentions a code stays unambiguous.
 *
 * Why: a primitive that returns an outcome nobody remembers leaves three different situations looking the
 * same when a write has no effect:
 *     the write was rejected                  -> fix the command
 *     the write landed, the SCT overwrote it  -> fix when it is written, or stop fighting the SCT
 *     the write landed and held, theory wrong -> abandon the theory
 * They imply three different next moves. One recorded errcode separates them.
 *
 * Design rules:
 *  - Report at the chokepoint every operation already passes through, never at the call site. A
 *    per-call-site rule is one people forget; a chokepoint is one the code enforces.
 *  - Codes are stable. Add new ones at the end of a subsystem's range; never renumber, never reuse.
 *  - The code table is the single source for names (R-S1): `fault list` prints it, so the firmware
 *    documents its own failure modes. Checked by check_fault_codes.py.
 *  - Faults are shown (ui_notify), not just counted. The operator must not have to go looking.
 *
 * Also here: the reset-surviving event log (`log`, .noinit), the watchdog proofs (`wdt test|stall`) and the
 * PA-interlock proof (`paproof`). fault_note() may be called from any thread, never from an ISR (the PA trip
 * in SysTick only sets a flag; pa_trip_consume() turns it into a code in the foreground). */
/* timestamps come from g_boot_ms (kernel.inc.c): the one uptime clock, advanced in SysTick. */

/* ---- The code table. 0xSSNN: SS = subsystem, NN = the specific fault. Never renumber. ---------- */
enum {
    E_CODEC_NAK      = 0x0101,   /* codec write rejected by the SCT relay (0x17, nonzero errcode)   */
    E_CODEC_NOREPLY  = 0x0102,   /* codec write drew no reply at all after retries                  */
    E_SCT_NAK        = 0x0201,   /* an SCT field was rejected (0x17 + errcode)                      */
    E_SCT_BOOT       = 0x0202,   /* SCT boot did not report a loaded/running bank                   */
    E_SCT_READ       = 0x0203,   /* a config query reply was not a frame (no type+field echo)       */
    E_SCT_DEAD       = 0x0204,   /* SCT in a restart loop (unsolicited 17-01 x SCT_DEAD_N): power cycle */
    E_RF_ID          = 0x0301,   /* AT1846S chip-id readback was not 0x1846                         */
    E_RF_PLL         = 0x0302,   /* AT1846S PLL reported unlocked                                   */
    E_RF_TUNE        = 0x0303,   /* a retune never reached PLL lock, even after a re-cal retry       */
    E_RF_WRITE       = 0x0304,   /* an AT1846S write did not read back (RO bits masked)              */
    E_TX_NOCARRIER   = 0x0305,   /* keyed but the PLL was unlocked: the over went out as nothing    */
    E_TX_BAND        = 0x0306,   /* key refused: frequency outside this radio's factory TX window */
    E_TX_BATT        = 0x0307,   /* key refused: battery below stock's 6.01 V */
    E_TX_PWROFF      = 0x0308,   /* key refused: the power knob is at OFF (the power-down is under way) */
    E_FLASH_WRITE    = 0x0401,   /* an internal-flash page write did not verify                     */
    E_NAND_READ      = 0x0402,   /* a NAND record read failed ECC (factory cfg record)     */
    E_NAND_WRITE     = 0x0403,   /* a NAND program/erase was refused (outside the store region, or not armed) or failed */
    E_PA_RUNAWAY     = 0x0501,   /* TX safety: PA ran past the ceiling and was forced off          */
    E_ENTROPY_WEAK   = 0x0601,   /* CSPRNG health test failed as a TX voice nonce was drawn         */
    E_IV_LEASE       = 0x0602,   /* v3 over-counter lease did not persist (or the space is spent) */
    E_RTC_WRITE      = 0x0701,   /* RTC config-mode write did not complete (LWOFF never cleared)    */
    E_HW_CONVERGE    = 0x0901,   /* engine gave up: a field never converged after stock's 100 tries  */
    E_BOOT_STEP      = 0x0801,   /* a boot step reported failure; ui.inc.c holds which (About)     */
    E_FH_NOCHAN      = 0x0A01,   /* the dwell tick found no channel in its hop set (#179): kept its own */
};
typedef struct { uint16_t code; const char *name; } fault_def_t;
static const fault_def_t g_fault_defs[] = {
    { E_CODEC_NAK,     "CODEC write REJECTED by the SCT relay" },
    { E_CODEC_NOREPLY, "CODEC write got NO REPLY after retries" },
    { E_SCT_NAK,       "SCT field REJECTED" },
    { E_SCT_BOOT,      "SCT boot: no bank loaded/running" },
    { E_SCT_READ,      "SCT config QUERY reply was not a frame" },
    { E_SCT_DEAD,      "SCT DIED (restart loop) - POWER CYCLE the radio" },
    { E_RF_ID,         "AT1846S chip id readback wrong" },
    { E_RF_PLL,        "AT1846S PLL unlocked" },
    { E_RF_TUNE,       "retune did not lock — that channel may be DEAF" },
    { E_RF_WRITE,      "AT1846S write did not read back — the RFIC may be mis-programmed" },
    { E_TX_NOCARRIER,  "TX KEYED WITH NO CARRIER — the PLL was unlocked while transmitting" },
    { E_TX_BAND,       "TX REFUSED — frequency outside this radio's permitted band (factory variant)" },
    { E_TX_BATT,       "TX REFUSED — battery below 6.01 V (as stock); charge or change it" },
    { E_TX_PWROFF,     "TX REFUSED — the power knob is at OFF; the radio is powering down" },
    { E_FLASH_WRITE,   "internal flash page write did not verify" },
    { E_NAND_READ,     "NAND record read failed ECC — the factory record (RF chip, variant) is not trusted" },
    { E_NAND_WRITE,    "NAND write refused or failed — the settings store did not change (see `nv`)" },
    { E_PA_RUNAWAY,    "TX SAFETY: PA ran past the ceiling — FORCED off" },
    { E_ENTROPY_WEAK,  "CSPRNG health test FAILED — TX voice nonce may be weak" },
    { E_IV_LEASE,      "v3 IV lease NOT persisted — a reboot may reuse keystream; re-pair if it repeats" },
    { E_RTC_WRITE,     "RTC write did not complete — the clock may not have been set" },
    { E_BOOT_STEP,     "a BOOT STEP failed — see About > Boot Errors for which" },
    { E_HW_CONVERGE,   "engine gave up converging a field — the device kept refusing it" },
    { E_FH_NOCHAN,     "hop set changed under the dwell tick — no channel; it kept its own (firmware defect)" },
};
#define FAULT_NDEF ((int)(sizeof(g_fault_defs)/sizeof(g_fault_defs[0])))

static const char *fault_name(uint16_t code){
    for(int i = 0; i < FAULT_NDEF; i++) if(g_fault_defs[i].code == code) return g_fault_defs[i].name;
    return "(unknown code — add it to g_fault_defs)";
}

/* Which code path failed, not just which register. "E-0102 01/11" says the HPR write got no reply;
 * it does not say who asked for it, and without the caller every other cause has to be eliminated by
 * experiment. Same shape as sct_send's caller tag: a macro records the file/line of the caller
 * (MON_FILE / MON_LINE), so the function needs no new parameter and no call site has to remember
 * anything. */
static const char *_codec_caller_file = "?";
static uint16_t    _codec_caller_line = 0;
static int codec_wr_p_at(uint8_t page, uint8_t reg, uint8_t val);
#define codec_wr_p(p,r,v) (_codec_caller_file=MON_FILE, _codec_caller_line=(uint16_t)MON_LINE, \
                           codec_wr_p_at((p),(r),(v)))

/* The fault ring (fault_rec_t, FAULT_RING, g_fault[], g_fault_w, g_fault_tot, g_fault_last) is
 * declared in ui.inc.c, beside the boot-error ring: about_paint_faultlog() renders the ring on-radio,
 * and that painter must live in ui.inc.c (the earliest module, so uirender.c renders the real painter;
 * see about.inc.c). devcheck.inc.c is the sole writer:
 * fault_note() below fills g_fault, and every consumer here uses the ui.inc.c-declared symbols. The
 * struct fields are documented at the declaration; `st` is fault_state() and `code` is an E_* above. */

/* ═══════════════ Persistent event log: survives a reset, which is the entire point ═══════════
 *
 * The fault ring above lives in .bss, so a reset wipes it, and a reset is exactly what happens when
 * the firmware locks up. A log that dies with the failure it is meant to describe is not a log.
 *
 * This one lives in .noinit: RAM the startup code neither zeroes nor paints (see the placement note
 * in gd32f303_app.ld; it sits between _ebss and _end, and moving it either side destroys it silently).
 * It therefore survives a soft reset, a watchdog reset and a firmware crash. It does not survive a
 * power cycle: after power-on the RAM is undefined, so the log validates itself with a magic word
 * rather than trusting what it finds.
 *
 * Records carry the boot number, so "this happened before the reset" is visible rather than inferred:
 * the most important property when the reset is the symptom. */
#define PLOG_MAGIC 0x504C4732u        /* 'PLG2' — bump on any layout change so stale RAM is rejected */
#define PLOG_N     64

typedef struct {
    uint32_t ms;      /* uptime within that boot                    */
    uint16_t code;    /* E_* , or PLOG_BOOT                         */
    uint16_t boot;    /* which boot generation produced it          */
    uint8_t  a, b;    /* context (codec page/reg, SCT type/field …) */
    uint8_t  ec;      /* errcode, 0xFF = no reply                   */
    uint8_t  st;      /* bit0 = TX keyed                            */
} plog_rec;

#define PLOG_BOOT 0xF001u             /* synthetic: a boot happened; a=reset flags b=watchdog on */
/* Status, not a byte dump: not the HPI ring itself, which is far too big for a 64-entry log and has its
 * own `sct ring` dump. These are the four numbers that decide a boot-RX question, in 4 bytes, readable
 * after a reset with no live console. */
#define PLOG_ARM  0xF002u             /* boot arm result:  a=armed b=fields-missed ec=silent st=try */
#define PLOG_RX   0xF003u             /* RX snapshot:      a=slot-found b=delivered ec=events st=why */
#define PLOG_PRESS 0xF005u            /* written at the button, before anything can fail.
                                       * a=press# low byte, b=arm-missed so far (cumulative), st=flags.
                                       * A PRESS with no following KEY is a press that never completed:
                                       * that absence is the failure signature, and the only way a hung
                                       * or aborted key can leave evidence. */
#define PLOG_KEY  0xF004u             /* PTT press: a=press->RF b=press->rx-out (both in 10 ms
                                       * units, saturating at 255=2.55 s) ec=arm-missed
                                       * st: bit0 RF came up, bit1 encrypted, bit2 FH armed.
                                       * a=0 with bit0 clear is a FAILED key, not a fast one. */
#define PLOG_TXLEAK 0xF006u          /* g_tx_active was stranded at 1 through an un-key (g_rf_dir had
                                      * drifted off RFDIR_TX, so rf_tx_off was skipped): a stuck red TX
                                      * and a jammed PTT. hw_apply clears it and logs this: a=g_rf_dir at
                                      * the leak, b=target dir, st=g_mode. */

static struct {
    uint32_t magic;
    uint32_t n;                       /* total ever appended (never wraps)  */
    uint16_t w;                       /* next write slot                    */
    uint16_t boot;                    /* boot generation                    */
    plog_rec r[PLOG_N];
} g_plog __attribute__((section(".noinit"), used));

static void plog_add(uint16_t code, uint8_t a, uint8_t b, uint8_t ec, uint8_t st){
    if(g_plog.magic != PLOG_MAGIC) return;      /* not initialised yet: refuse rather than corrupt */
    plog_rec *e = &g_plog.r[g_plog.w];
    g_plog.w = (uint16_t)((g_plog.w + 1u) % PLOG_N);
    g_plog.n++;
    e->ms = g_boot_ms;
    e->code = code; e->boot = g_plog.boot; e->a = a; e->b = b; e->ec = ec; e->st = st;
}

/* Call once, as early in boot as the uptime counter allows. Cold RAM (power-on) is detected by the
 * magic and starts a fresh log; a warm reset keeps the records (that is what makes the log worth
 * having), so do not clear it here. */
static void plog_init(uint32_t rst_flags, uint8_t wdt_on){
    if(g_plog.magic != PLOG_MAGIC){
        for(unsigned i=0;i<sizeof g_plog;i++) ((volatile uint8_t*)&g_plog)[i] = 0;
        g_plog.magic = PLOG_MAGIC;
        g_plog.boot  = 0;
    }
    g_plog.boot++;
    plog_add(PLOG_BOOT, (uint8_t)((rst_flags >> 24) & 0xFF), wdt_on, 0, 0);
}

/* `wdt test`: prove the watchdog bites. `id`'s "watchdog ON" only reports g_wdt_on, a software flag set
 * by wdt_start() itself; it does not confirm the peripheral is running. So this command reintroduces the
 * fault (R-C3).
 *
 * What it discriminates, and the two answers lead opposite ways:
 *   · the radio reboots and `id` then says IWDG-WATCHDOG -> the dog is real. A lock-up that needs a
 *     battery pull therefore kept the dog fed, which means the wedge is a loop that calls wdt_kick()
 *     (the `while(ptt_pressed()) wdt_kick()` class) or the foreground was never wedged at all and it is
 *     USB that died. Both are then narrow, findable bugs.
 *   · the radio does not come back -> the watchdog does not work, and that alone makes every hang
 *     terminal. A working one turns "battery pull" into "reboots itself and keeps the .noinit log",
 *     which is also the only way such a hang becomes diagnosable: a battery pull erases the log.
 *
 * The hang is deliberate and total: interrupts off, so the SysTick reload, the PA interlock and the
 * power-switch supervisor are all out of the picture and the IWDG is the only thing left that can
 * recover the radio. The PA is forced off first for exactly that reason. */
static void cmd_wdt(int argc, char *argv[])
{
    if(argc > 1 && streq(argv[1], "test")){
        puts_("wdt test: hanging the foreground with INTERRUPTS OFF.\n");
        puts_("  expect a reboot in ~17-26 s; `id` must then report IWDG-WATCHDOG.\n");
        puts_("  if it never comes back, the watchdog is dead — that IS the result.\n");
        usb_poll_delay_ms(USB_FLUSH_MS);          /* the message must reach the host before the hang */
        pa_force_off_raw();                       /* nothing can drop the PA once IRQs are off */
        __asm__ volatile("cpsid i");
        for(;;){ }                                /* the only way out is the watchdog */
    }
    if(argc > 1 && streq(argv[1], "stall")){
        /* Reproduce the real lock-up shape, not a simpler one. `wdt test` hangs with interrupts off, which
         * the IWDG catches. This wedges the foreground with interrupts on while calling wdt_kick() every
         * iteration, as the in-loop kick sites do (frozen display, dead knob, USB still enumerated, the dog
         * fed). Only the stall supervisor can end it.
         * It holds g_bus as a real wedge does, so the recorded acquirer is this command and the evidence
         * path is proven end to end. */
        puts_("wdt stall: wedging the foreground WITH the watchdog fed (the real lock-up shape).\n");
        puts_("  expect a self-reset in ~"); putdec(STALL_RESET_MS / 1000u);
        puts_(" s, then `log` must name this command as the bus acquirer.\n");
        usb_poll_delay_ms(USB_FLUSH_MS);
        k_mutex_lock(&g_bus);
        for(;;){ wdt_kick(); }                    /* IRQs on, dog fed: only the supervisor can end it */
    }
    puts_("watchdog: "); puts_(g_wdt_on ? "STARTED by wdt_start()" : "NOT started (ESC/recovery boot)");
    puts_("   PSC="); puthex(REG(IWDG_PSC), 1);
    puts_(" RLD=0x"); puthex(REG(IWDG_RLD), 3);
    puts_(" STAT=0x"); puthex(REG(IWDG_STAT), 1);
    puts_("\n  "); rst_print();
    puts_("  supervised: the 1 ms tick reloads ONLY if the foreground set g_wdt_alive (now ");
    putdec(g_wdt_alive); puts_(")\n");
    puts_("  Note: STARTED is a software flag — `wdt test` is the only thing that PROVES the dog bites.\n");
    puts_("  stall supervisor: "); putdec(STALL_RESET_MS / 1000u);
    puts_(" s with NEITHER idle loop reached -> soft reset + a `log` record naming the bus holder.\n");
    puts_("  `wdt stall` = wedge the foreground WITH the dog fed — the shape the IWDG cannot catch.\n");
}

/* `log` — the reset-surviving event log. The BOOT column is what makes it worth reading: records
 * from an earlier boot generation are the ones describing what happened before the reset, which is
 * precisely the evidence a crash destroys in the ordinary fault ring. */
static void cmd_plog(int argc, char *argv[])
{
    if(g_plog.magic != PLOG_MAGIC){ puts_("log: not initialised (cold RAM?)\n"); return; }
    if(argc > 1 && streq(argv[1], "clear")){
        g_plog.n = 0; g_plog.w = 0; g_stallrec.magic = 0;
        for(int i=0;i<PLOG_N;i++) g_plog.r[i].code = 0;
        puts_("log: cleared\n"); return;
    }
    /* The stall record first: it is the reason this log exists. The stall supervisor soft-resets a
     * wedged radio (which .noinit survives, where a battery pull would erase it) and leaves the
     * file:line of the last code to acquire the bus. That is the suspect, named. */
    if(g_stallrec.magic == STALL_MAGIC){
        puts_(g_stallrec.reset ? "\n*** FOREGROUND STALL — the radio wedged and reset ITSELF ***\n"
                               : "\n*** FOREGROUND STALL OBSERVED — the radio recovered on its own ***\n");
        puts_("  neither idle loop was reached for ");
        putdec((g_stallrec.reset ? STALL_RESET_MS : STALL_NOTE_MS) / 1000u); puts_(" s\n");
        puts_("  last bus acquirer: "); puts_base(g_stallrec.who); putc_(':'); putdec(g_stallrec.line);
        puts_("   held "); putdec(g_stallrec.hold_ms); puts_(" ms at the reset\n");
        puts_("  beats at the stall: repl-idle="); putdec(g_stallrec.fg);
        puts_(" service-idle="); putdec(g_stallrec.svc); putc_('\n');
        puts_("  (`log clear` also clears this record)\n\n");
    }
    /* `when` comes from g_boot_ms, advanced in SysTick, so it keeps counting through a console-held
     * operation (a clock advanced in the main loop would stamp every record of a long listen with the
     * same ms). The PTT records' own timings (press->RF etc.) are DWT-derived. The ring is written in
     * sequence, so order is always correct. */
    puts_("persistent log (.noinit — survives reset, NOT power-off)   boot="); putdec(g_plog.boot);
    puts_("  records="); putdec(g_plog.n); putc_('\n');
    puts_("  boot   when        code    ctx     ec     state\n");
    int shown = 0;
    for(int k = 0; k < PLOG_N; k++){
        int i = (g_plog.w - 1 - k + 2*PLOG_N) % PLOG_N;
        const plog_rec *e = &g_plog.r[i];
        if(!e->code) continue;
        shown++;
        puts_(e->boot == g_plog.boot ? "   now  " : "  PREV  ");
        putdec(e->ms); puts_("ms  ");
        if(e->code == PLOG_ARM){
            /* the boot arm's own verdict, readable after a reset with no live console */
            puts_(e->a ? "  BOOT-ARM ok " : "  BOOT-ARM FAILED ");
            puts_("missed="); putdec(e->b);
            puts_(" silent="); putdec(e->ec);
            puts_(" try="); putdec(e->st); putc_('\n'); continue;
        }
        if(e->code == PLOG_RX){
            puts_("  RX slot="); putdec(e->a);
            puts_(" dlv="); putdec(e->b);
            puts_(" ev="); putdec(e->ec);
            puts_(" why="); putdec(e->st); putc_('\n'); continue;
        }
        if(e->code == PLOG_PRESS){
            puts_("  PTT  press #"); putdec(e->a);
            puts_(" STARTED   (if no 'PTT press->RF' follows this line, THIS PRESS NEVER COMPLETED)");
            if(e->st & 2u) puts_(" ENC");
            if(e->st & 4u) puts_(" FH");
            putc_('\n'); continue;
        }
        if(e->code == PLOG_KEY){
            /* one PTT press. Units are 10 ms (saturating at 255 = 2.55 s), so print them back as ms.
             * A press with RF=0 and bit0 clear is a failed key: say so, because "0 ms" in a
             * timing column otherwise reads as the fastest press in the log. */
            puts_("  PTT  press->RF ");
            if(e->st & 1u){ putdec((uint16_t)e->a * 10u); puts_("ms"); }
            else            puts_("NEVER (failed key)");
            puts_("  press->rx-out "); putdec((uint16_t)e->b * 10u); puts_("ms");
            puts_("  arm-missed="); putdec(e->ec); puts_(" (this press)");
            if(e->st & 2u) puts_(" ENC");
            if(e->st & 4u) puts_(" FH");
            if(e->a == 255u) puts_("  (CEILING — the real press was >=2.55 s)");
            putc_('\n'); continue;
        }
        if(e->code == PLOG_TXLEAK){
            puts_("  TX-FLAG LEAK cleared (g_tx_active was stuck ON at un-key: rfdir=");
            putdec(e->a); puts_(" tgt="); putdec(e->b);
            puts_(") — display red-TX + PTT jam avoided\n"); continue;
        }
        if(e->code == PLOG_BOOT){
            puts_("BOOT    rst=0x"); puthex(e->a, 2);
            puts_("  watchdog "); puts_(e->b ? "ON" : "OFF");
        } else {
            puts_("E-"); puthex(e->code, 4);
            puts_("  "); puthex(e->a, 2); puts_("/"); puthex(e->b, 2);
            puts_("  "); if(e->ec == 0xFF) puts_("NOREP"); else { puts_("0x"); puthex(e->ec, 2); }
            puts_("  "); puts_((e->st & 1) ? "TX-KEYED" : "not-keyed");
        }
        putc_('\n');
    }
    if(!shown) puts_("  (empty)\n");
    puts_("  Note: boot=PREV rows are from BEFORE the last reset — read those first after a lockup.\n");
}

/* Report one fault. ec 0xFF = the device never answered, which is a different and usually worse
 * failure than an explicit reject, so it is kept distinct rather than folded in.
 * Capture the state, not just the call site: the engine's converge runs from the RX arm, the TX key,
 * the un-key and the leave, and which of those failed matters (a fix that skips the output stage "while
 * TX is keyed" does nothing if the failing converge is not during TX).
 * Note: `st` is supplied by the caller. devcheck.inc.c is included before sct.inc.c and mode_dmr.inc.c,
 * so it cannot see g_tx_active or g_mode_armed, and reaching forward for them is the dependency the
 * include order exists to prevent. bit0 = TX keyed. */
/* the first SCT-class fault (E-02xx) since `sct tape fault` armed: latched here, read by sct.inc.c's tape_put to
 * freeze the wire capture a short tail after it. This file precedes sct.inc.c, so the dependency runs the allowed
 * way: this file publishes a code, the tape decides what to do with it. */
static uint16_t g_tape_fault_code = 0;   /* first SCT-class fault E-02xx since `sct tape fault` armed: the tape's freeze trigger */
static void fault_note_at(uint16_t code, uint8_t a, uint8_t b, uint8_t ec,
                          const char *fn, uint16_t ln, uint8_t st){
    g_fault_tot++;
    if((code & 0xFF00u) == 0x0200u && !g_tape_fault_code) g_tape_fault_code = code;   /* tape trigger */
    g_fault_last = code;
    fault_rec_t *e = &g_fault[g_fault_w];
    g_fault_w = (uint8_t)((g_fault_w + 1u) % FAULT_RING);
    e->ms = g_boot_ms;
    e->code = code; e->a = a; e->b = b; e->ec = ec; e->fn = fn; e->ln = ln; e->st = st;
    plog_add(code, a, b, ec, st);   /* and to the log that survives the reset */
    /* Seen, not merely recorded. WARN, not ERR: a rejected write is a real problem, but it is not the
     * PA being keyed; red is reserved for what must never be missed. */
    { char m[UI_MSG_MAX + 1]; char *p = m; static const char H[] = "0123456789ABCDEF";
      *p++='E'; *p++='-';
      *p++=H[(code>>12)&0xF]; *p++=H[(code>>8)&0xF]; *p++=H[(code>>4)&0xF]; *p++=H[code&0xF];
      *p++=' ';
      *p++=H[(a>>4)&0xF]; *p++=H[a&0xF]; *p++='/';
      *p++=H[(b>>4)&0xF]; *p++=H[b&0xF]; *p++=' ';
      if(ec == 0xFF){ *p++='N'; *p++='O'; *p++='R'; *p++='E'; *p++='P'; }
      else { *p++='E'; *p++='C'; *p++=H[(ec>>4)&0xF]; *p++=H[ec&0xF]; }
      *p = 0;
      /* Silent: a fault report must not sound a tone, because the tone path performs codec
       * writes that can themselves fault. See the note on g_ui_notify_silent in ui.inc.c. */
      g_ui_notify_silent = 1; ui_notify(UI_WARN, m); g_ui_notify_silent = 0; }
}

/* Every non-codec reporter keeps the plain signature: only the codec write path has a caller worth
 * recording, and adding a parameter to the others would carry no information. */
static void fault_note(uint16_t code, uint8_t a, uint8_t b, uint8_t ec){
    fault_note_at(code, a, b, ec, 0, 0, 0);
}

/* The boot-error bridge. ui.inc.c is included earlier and owns the boot log, but the E_* codes live
 * here, so it calls this rather than naming a code it would have to duplicate. The label stays
 * there (a flash literal, 4 bytes); the uptime, radio state and ring slot are this
 * file's job, which is the standing rule: one failure store, one chokepoint. */
static void boot_step_failed(const char *what)
{
    (void)what;                       /* the label is held by ui.inc.c; this records the occurrence */
    fault_note(E_BOOT_STEP, 0, 0, 0);
}

/* Consume the PA interlock's latch. The trip itself happens in SysTick (io.inc.c pa_supervisor_tick)
 * and deliberately does nothing but drop the pin and set a flag: a fault ring and a UI call have no
 * business running in an interrupt. This is the foreground half: it turns that flag into a traceable
 * E-code and a red banner.
 *
 * UI_ERR, not the UI_WARN fault_note() raises by default: the comment in fault_note reserves red for
 * "what must never be missed ... the PA being keyed", and a transmitter that had to be force-stopped
 * is precisely that case. fault_note runs first so the code is recorded and greppable; the louder
 * banner then replaces its own.
 *
 * `a` = seconds the PA had been hot when it tripped, `b` = how many trips this session. Both are
 * saturated to 255 rather than wrapped: a saturated count that says 255 is honest, one that wraps to
 * 0 reads as "never happened", and this is the one fault where that misreading is dangerous. */
static void pa_trip_report(void)
{
    if(!g_pa_trip_new) return;
    g_pa_trip_new = 0;
    uint32_t secs = g_pa_trip_ms / 1000u;
    /* a hold requested at the limit that ended on the interlock is the hold reached, not a runaway: counted, said quietly,
     * no E-code, no red banner. The PA was forced off either way (the ISR did it). */
#ifndef PA_FAULT_HOLD_IS_RUNAWAY    /* fault injection (R-C3): a hold at the limit is reported as a runaway */
    if(g_pa_trip_at_hold){ g_pa_hold_reached++; ui_notify(UI_INFO, "TX HOLD REACHED"); return; }
#endif
    fault_note(E_PA_RUNAWAY,
               (uint8_t)(secs > 255u ? 255u : secs),
               (uint8_t)(g_pa_trips > 255u ? 255u : g_pa_trips), 0);
    /* the PA trip is a safety event and stays audible: it is raised by the supervisor, not by a
     * codec write, so it cannot feed back into the codec path. */
    ui_notify(UI_ERR, "PA FORCED OFF");
}

/* `paproof`: prove the PA runaway interlock on hardware.
 *
 * The interlock above is the last line of defence on a radio whose power rail is software-held (a
 * wedged MCU cannot be switched off) and whose hung loops keep kicking the IWDG, so the watchdog will
 * not rescue it either. An untested last line of defence is an assumption, so this fires it (R-C3).
 *
 * What this reproduces, faithfully: PE5 driven high (what a stuck transmitter leaves behind) and a
 * foreground that never returns: busy, servicing nothing, and feeding the watchdog every pass, which
 * is precisely why the IWDG cannot help. SysTick still runs, so the supervisor still ticks.
 *
 * Why it is safe to run:
 *  · PE5 alone enables the LDMOS PA but does not drive it. DAC0 APC stays 0 and the AT1846S is never
 *    keyed, so there is no drive and no bias: the pin under test is exercised, RF is not.
 *  · The wedge self-terminates on an independent deadline. The loop exits on its own after `escape` ms
 *    whether or not the interlock fires, and PE5 is forced low unconditionally on the way out. The test
 *    therefore does not depend on the mechanism under test to end: if the interlock is broken, the
 *    failure is a report, not a stuck transmitter.
 *  · It refuses to start if PE5 is already high: that would mean something really is keyed, and
 *    layering a deliberate wedge on top of a real transmission is not a test, it is an incident.
 *  · g_boot_ms is the clock. Not k_ticks, which is frozen before the kernel starts (in ESC recovery the
 *    backstop would never expire). Not DWT: CYCCNT wraps at ~35.8 s at 120 MHz, below the threshold,
 *    so DWT would silently mis-time the very interval being measured. SysTick keeps counting through
 *    the wedge because it is an ISR, the same property the interlock itself relies on.
 *
 * A trip is the expected outcome, so this run will record E_PA_RUNAWAY and raise the on-screen banner.
 * A `fault` count of zero here means the test failed, not that it was clean. */
static void cmd_paproof(int argc, char *argv[])
{
    if((GPIO_ODR(GPIO_BASE(4)) >> 5) & 1u){
        puts_("REFUSED: PE5 is already HIGH — something is keyed. Un-key first; a deliberate wedge on\n"
              "         top of a live transmission is an incident, not a test.\n");
        return;
    }
    /* The escape is bounded at PA_HOT_MAX_MS + 30 s (check_pa_interlock derives it): it bounds how long a wedge whose interlock
     * failed stays keyed, and it is what painterlock waits for. Argument is decimal ms (parse_dec).
     * An escape past STALL_RESET_MS does not reset the MCU mid-test: stall_supervisor_tick zeroes its count every tick PE5 is
     * high, and this wedge holds PE5 high throughout. */
    uint32_t escape = (argc > 1) ? parse_dec(argv[1], MP_DEC_BAD) : (PA_HOT_MAX_MS + 15000u);
    /* Refused, not defaulted: a default would turn `paproof 500` / `paproof 5s` into a full-length wedge with PE5 high.
     * And above the threshold: the interlock cannot fire before PA_HOT_MAX_MS, so a shorter escape would always print "FAIL:
     * the interlock did NOT fire" about a working interlock (R-D6). With a 2 s margin: the loop's clock and the SysTick
     * supervisor start from different origins, so an escape a hair above the threshold could still end first. */
    if(escape == MP_DEC_BAD || escape < PA_HOT_MAX_MS + 2000u || escape > (PA_HOT_MAX_MS + 30000u)){
        puts_("paproof: REFUSED — escape is DECIMAL ms, "); putdec(PA_HOT_MAX_MS + 2000u); puts_("..");
        putdec(PA_HOT_MAX_MS + 30000u); puts_(" (above the interlock threshold; PE5 untouched)\n"); return; }

    puts_("PA RUNAWAY INTERLOCK PROOF\n  threshold PA_HOT_MAX_MS="); putdec(PA_HOT_MAX_MS);
    puts_("ms   independent escape="); putdec(escape);
    puts_("ms\n  driving PE5 HIGH with NO drive (APC=0, AT1846S un-keyed), then wedging the\n"
          "  foreground WITH the watchdog fed. Console is unresponsive until this returns.\n");

    uint32_t trips0 = g_pa_trips;
    g_hold_at_limit = 0u;   /* a deliberate wedge is no hold: its trip must classify as E_PA_RUNAWAY (the pass) */
    uint32_t t0 = g_boot_ms;
    GPIO_BSRR(GPIO_BASE(4)) = (1u << 5);         /* raw set, exactly as a stuck key leaves the pin.
                                                  * Raw and not pin_pe5_ext_pa() for the same reason
                                                  * pa_force_off_raw is: the helper emits capture
                                                  * records, and this must mimic a wedge, not narrate it. */

    uint32_t el = 0;
    int dropped = 0;
    for(;;){
        g_wdt_alive = 1;                          /* a real hang feeds the dog, so this one does too */
        el = g_boot_ms - t0;
        if(!((GPIO_ODR(GPIO_BASE(4)) >> 5) & 1u)){ dropped = 1; break; }   /* something dropped PE5 */
        if(el >= escape) break;                   /* independent backstop: never relies on the ISR */
    }
    pa_force_off_raw();                           /* unconditional: never leave the pin up */

    uint32_t fired = g_pa_trips - trips0;
    puts_("  result: PE5 "); puts_(dropped ? "WAS DROPPED" : "STAYED HIGH");
    puts_(" after "); putdec(el); puts_("ms   interlock trips=+"); putdec(fired);
    puts_("  trip_ms="); putdec(g_pa_trip_ms); putc_('\n');
    if(dropped && fired){
        puts_("  ==> PASS: the supervisor fired from SysTick while the foreground was wedged and\n"
              "      feeding the watchdog. Expect one E_PA_RUNAWAY in `fault` — that IS the pass.\n");
    } else if(dropped){
        puts_("  ==> AMBIGUOUS: PE5 dropped but the trip counter did not move. Something other than\n"
              "      the supervisor cleared the pin; do NOT read this as a pass.\n");
    } else {
        puts_("  ==> FAIL: the PA stayed enabled for the whole wedge. The interlock did NOT fire.\n"
              "      The independent escape ended the test — that is the backstop, not the feature.\n");
    }
}

static void cmd_fault(int argc, char *argv[]){
    if(argc > 1 && streq(argv[1], "list")){
        puts_("known fault codes (grep the source for the E_ name):\n");
        for(int i = 0; i < FAULT_NDEF; i++){
            puts_("  E-"); puthex(g_fault_defs[i].code, 4);
            puts_("  "); puts_(g_fault_defs[i].name); puts_("\n");
        }
        return;
    }
    if(argc > 1 && streq(argv[1], "clear")){
        g_fault_tot = 0; g_fault_w = 0; g_fault_last = 0;
        for(int i = 0; i < FAULT_RING; i++){ g_fault[i].code = 0; g_fault[i].ms = 0; }
        puts_("faults: cleared\n"); return;
    }
    puts_("faults this session: "); putdec(g_fault_tot);
    if(g_fault_last){ puts_("   last=E-"); puthex(g_fault_last, 4); }
    puts_("\n");
    if(!g_fault_tot){
        puts_("  none — every checked operation succeeded.\n");
        puts_("  `fault list` = every code this firmware can raise.\n");
        return;
    }
    puts_("  newest first:   when        code    context   errcode  meaning  <- caller\n");
    for(int n = 0; n < FAULT_RING; n++){
        int i = (g_fault_w - 1 - n + 2 * FAULT_RING) % FAULT_RING;
        const fault_rec_t *e = &g_fault[i];
        if(!e->code) continue;
        puts_("    "); putdec(e->ms); puts_("ms  E-"); puthex(e->code, 4);
        puts_("  "); puthex(e->a, 2); puts_("/"); puthex(e->b, 2); puts_("  ");
        if(e->ec == 0xFF) puts_("NOREPLY  ");
        else { puts_("0x"); puthex(e->ec, 2); puts_("     "); }
        puts_(fault_name(e->code));
        /* Who asked for it. Blank for reporters that have no meaningful caller (SCT/RF/PA), set for
         * every codec write via the codec_wr_p macro. This is the line that turns "01/11 failed" into
         * a code path. */
        if(e->fn){ puts_("  <- "); puts_(e->fn); puts_(":"); putdec(e->ln); }
        if(e->fn) puts_((e->st & 1) ? "  st=TX-KEYED" : "  st=not-keyed");
        puts_("\n");
    }
    puts_("  Warning: a measurement taken while this is non-zero is SUSPECT — report it alongside the result.\n");
}

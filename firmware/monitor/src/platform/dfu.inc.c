/* MON-TU-GUARD */  /* the include order in main.c is load-bearing; this makes a wrong order a compile error instead of a confusing one. */
#ifndef MON_UNIT_IO
#error "dfu.inc.c must be #included AFTER io.inc.c"
#endif
#ifndef MON_UNIT_PANEL
#error "dfu.inc.c must be #included AFTER panel.inc.c"
#endif
#define MON_UNIT_DFU 1
/* dfu.inc.c — amalgamation unit (#included by main.c after mcuflash.inc.c, for ramfunc_flash_*).
 * Self-flash the app region over USB, with no PF3+PTT button sequence.
 *
 * The stock bootloader decides app-vs-DFU purely from the PA10+PB2 buttons: it has no backup-register /
 * RAM-flag hook, so a plain reset cannot be steered into DFU. Instead the app self-flashes: `dfu recv`
 * stages the new image into the upper flash bank (DFU_STAGE, clear of the app) while running from the
 * app and verifies its CRC; `dfu go` then runs a RAM-resident installer that erases the app region
 * (0x08004000+) and copies the staged image over it, then resets. The stock bootloader then jumps to
 * the new app. The bootloader region (below 0x08004000) is never written.
 *
 * Safety:
 *  - `dfu recv` only writes the staging area, never the running code (safe to run and repeat), and the
 *    CRC is required: it is the only integrity check.
 *  - `dfu go` (the copy) is gated behind CONFIRM + a CRC re-verify + a vector-table sanity check.
 *  - The installer erases app page 0 (the vector table) first and writes it last, so the app is invalid
 *    for exactly the window in which it is incomplete. If a `go` is interrupted, or a page fails to
 *    verify, the bootloader's SP validation refuses to jump and the radio stays in the (untouched)
 *    bootloader, recoverable via the USB bootloader (`flash-serial`), button-DFU or SWD (R-B8). Not a
 *    hard brick.
 *
 * Runs on the console thread with the RTOS tick paused for the transfer and interrupts off during the
 * install; it refuses to start with the PA live (tick_pause_refused), because the PA interlock pauses too.
 */
#define DFU_STAGE  0x08080000u          /* staging base = the upper bank (0x08080000+, 512 KB). It must never overlap the app:
                                        * the install's page-erase of the app tail would erase the staging start and install a
                                        * corrupt app (the _Static_assert below enforces it). The upper bank is otherwise empty;
                                        * `dfu bank1test` verifies it is writable (write+readback 0x08080000). */
#define DFU_APP    0x08004000u          /* app region: where the monitor runs */
/* install outcome, in .noinit so it survives the installer's reset (the ramfunc cannot print: it must
 * not call into flash while erasing bank0). Reported by `dfu info`. */
static struct { uint32_t magic, pages, bad, retries; } g_dfu_last __attribute__((section(".noinit"), used));
#define DFU_LAST_MAGIC 0xDF00A11Eu
#define DFU_PAGE   0x800u               /* 2 KB flash page */
/* per-byte receive deadline. Long enough that normal host pacing (256 B chunks, per-page
 * ACK flow control) never trips it, short enough that a stalled transfer frees the console while
 * dfu_send still has retries left — its own per-page wait is 10 s. */
#define DFU_RX_MS  2500u
/* words programmed per IRQ-off chunk. A word program is ~50-70 us, so 32 words is ~2 ms: short
 * enough that the USB host never sees the device go unresponsive, large enough that the
 * per-chunk overhead stays negligible against a 129-page transfer. */
#define DFU_PGM_WORDS 32u
static uint32_t g_dfu_stage_bad = 0;   /* pages whose staging readback failed (retried) this recv */
#define DFU_WORDS  (DFU_PAGE/4u)        /* 512 words/page */
/* DFU_MAXIMG is bounded by the linker's app region (gd32f303_app.ld FLASH LENGTH, 476K), the largest image
 * that can be linked for this target. `dfu go` copies npages from DFU_STAGE down to DFU_APP; a larger image
 * would walk the destination through the staging base, erasing the source of the copy in progress. The
 * _Static_assert below makes that overlap a build error, and `dfu recv` rejects size > DFU_MAXIMG, so
 * "install overruns staging" is unreachable.
 * Note: the ~491 KB stock app cannot be dfu'd: flash it via the USB bootloader (flash_serial.py). */
#define DFU_MAXIMG 0x77000u             /* 476 KB = the linked app region 0x08004000..0x0807B000 */
_Static_assert(DFU_APP + DFU_MAXIMG <= DFU_STAGE,
               "dfu: a max-size image would overrun the staging area during install — "
               "DFU_APP + DFU_MAXIMG must stay <= DFU_STAGE");

static uint32_t g_dfu_size = 0, g_dfu_crc = 0;      /* last staged image size + CRC32 */
static uint32_t g_dfu_buf[DFU_WORDS];               /* 2 KB RAM page buffer (recv + install share it) */

/* standard zlib/CRC-32 (poly 0xEDB88320) over a byte range */
/* Incremental core. `dfu_crc32` is a wrapper over it rather than a second copy of the loop, so the
 * wire-side and flash-side CRCs are the same arithmetic by construction: a diagnostic that compares
 * two hashes is worthless if the two hashes can drift apart. Seed 0xFFFFFFFF, finalise with ~. */
static uint32_t __attribute__((section(".text.dfu_crit"))) dfu_crc32_upd(uint32_t crc, const uint8_t *p, uint32_t n){
    for(uint32_t i=0;i<n;i++){ crc ^= p[i];
        for(int b=0;b<8;b++){ uint32_t m = (crc & 1u) ? 0xEDB88320u : 0u; crc = (crc>>1) ^ m; } }
    return crc;
}
static uint32_t __attribute__((section(".text.dfu_crit"))) dfu_crc32(const uint8_t *p, uint32_t n){
    return ~dfu_crc32_upd(0xFFFFFFFFu, p, n);
}

/* RAM-resident installer: copy the staged bank1 image over the app region, page by page, then reset.
 * Each page is read staging->RAM first (no flash op active), then the app page is erased+programmed from
 * RAM, so it is safe whether the flash is true-dual-bank or single-bank-stall. Must be entered with IRQs
 * off (an ISR would fetch from the stalled flash). Self-contained: no flash-resident calls (ramfunccheck
 * fails the build if a RAM function branches out of RAM). Never returns. */
__attribute__((section(".data.ramfunc"), noinline, used))
/* The install copy is verified page by page. The staged image's CRC proves nothing about the copy
 * staging->app, and the bootloader's SP validation covers only page 0: an unverified bad page would boot a
 * corrupt app that answers `id` with the right version string. The installer cannot print (it is a
 * ramfunc and must not call into flash while erasing bank0), so the outcome is recorded in .noinit (RAM
 * that survives the reset) and reported by `dfu info`. */
static void ramfunc_dfu_install(uint32_t npages){
    volatile uint32_t *K=(volatile uint32_t*)0x40022004, *S=(volatile uint32_t*)0x4002200C,
                      *C=(volatile uint32_t*)0x40022010, *ADDR=(volatile uint32_t*)0x40022014; /* bank0 FMC */
    g_dfu_last.magic = DFU_LAST_MAGIC; g_dfu_last.pages = npages;
    g_dfu_last.bad = 0; g_dfu_last.retries = 0;
    /* invalidate the app first: erase page 0 (its vector table) before any other page is touched */
    wdt_kick_now();
    *K=0x45670123u; *K=0xCDEF89ABu; while(*S & 1u){}
    *C|=(1u<<1); *ADDR=DFU_APP; *C|=(1u<<6); while(*S & 1u){} *C&=~(1u<<1); *C|=(1u<<7);
    for(uint32_t q=1; q<=npages; q++){
        uint32_t p = (q == npages) ? 0u : q;                 /* pages 1..n-1, then page 0 last */
        /* A failed page withholds page 0. Writing it anyway would make a corrupt image bootable (the bootloader's
         * SP check passes on a good vector table over a bad page). Page 0 was erased above, so the bootloader
         * stays in its serial-recovery mode (`flash-serial`), the recovery net (R-B8). Checked by
         * check_ramfunc_calls.py rule 2. */
        if(p == 0u && g_dfu_last.bad) break;
        /* Reload the watchdog directly, per page. This runs with IRQs off (cpsid i in the caller), so no
         * SysTick arrives to do the supervised reload, and a wdt_kick() here would set a flag nobody reads.
         * Erasing + programming ~200 pages takes seconds and would otherwise exceed the ~17 s worst-case
         * IWDG period mid-install, leaving a half-written app. */
        wdt_kick_now();          /* the helper, not a raw poke: this runs with the tick paused, which
                                  * is what wdt_kick_now() is for. Warning: it must stay always_inline.
                                  * A `bl` into flash from here would run the new image's bytes once
                                  * that page is rewritten, and brick the radio wherever the old and
                                  * new images differ. ramfunccheck fails the build if any RAM
                                  * function branches out of RAM. */
        uint32_t src = DFU_STAGE + p*DFU_PAGE, dst = DFU_APP + p*DFU_PAGE;
        for(uint32_t i=0;i<DFU_WORDS;i++) g_dfu_buf[i] = *(volatile uint32_t*)(src + i*4);   /* staging -> RAM */
        /* Verify every page, and retry it. A word that failed to program is silent otherwise, and
         * the radio would reset into a corrupt app. Three attempts: a transient program failure is
         * the realistic mode, and re-erasing is safe because the source is already in RAM. */
        int ok = 0;
        for(int att=0; att<3 && !ok; att++){
            wdt_kick_now();
            *K=0x45670123u; *K=0xCDEF89ABu; while(*S & 1u){}
            *C|=(1u<<1); *ADDR=dst; *C|=(1u<<6); while(*S & 1u){} *C&=~(1u<<1);               /* erase app page */
            for(uint32_t i=0;i<DFU_WORDS;i++){ *C|=1u; *(volatile uint32_t*)(dst+i*4)=g_dfu_buf[i]; while(*S & 1u){} *C&=~1u; }
            *C|=(1u<<7);
            ok = 1;
            for(uint32_t i=0;i<DFU_WORDS;i++){ if(*(volatile uint32_t*)(dst+i*4) != g_dfu_buf[i]){ ok = 0; break; } }
            if(!ok) g_dfu_last.retries++;
        }
        if(!ok) g_dfu_last.bad++;   /* persistent: recorded, not hidden — `dfu info` reports it */
    }
    mcu_soft_reset();    /* SCB_AIRCR soft reset -> re-enter this app (bootloader untouched) */
}

static void __attribute__((section(".text.dfu_crit"))) cmd_dfu(int argc, char *argv[]){
    const char *s = argc>1 ? argv[1] : "?";
    if (streq(s,"recv") && argc>=3){
        int o=1; uint32_t size = parse_num(argv[2],&o);
        uint32_t wcrc = (argc>=4) ? parse_num(argv[3],&o) : 0;
        if(!o || argc<4 || size==0 || size>DFU_MAXIMG){ puts_("usage: dfu recv <size> <crc32hex>  (size <= 0x"); puthex32(DFU_MAXIMG);
            puts_(" = DFU_MAXIMG = the linked app region; the crc32 is REQUIRED — it is the only integrity check)\n"); return; }
        uint32_t npages = (size + DFU_PAGE - 1)/DFU_PAGE;
        g_dfu_size=0; g_dfu_crc=0;
        /* Pause the RTOS tick for the whole transfer. Under the preemptive kernel the tight byte-read
         * loop gets preempted (t_service/t_idle also touch USB), desyncing the stream -> dropped ACKs.
         * The flash is a critical atomic op; run it single-threaded. This loop feeds the IWDG per page
         * itself (the tick normally does that). Restored on every exit. */
        if(tick_pause_refused()) return;   /* the transfer pauses the PA interlock: never with the PA live */
        g_io_raw = 1;   /* the raw stream owns the console: no evt/iocap prints into it */
        uint32_t stk = SYSTICK_CTRL; SYSTICK_CTRL=SYSTICK_CSR_POLL;   /* TICKINT off (polled), unconditionally: the tick's USB poll runs even with the RTOS dormant, and this loop services USB itself (below) + feeds the IWDG per page, so the tick must stay out of the flash streaming. Restored on every exit. */
        /* Pre-erase the whole staging span before the host starts streaming. An erase is ~30 ms; inside a
         * per-page IRQ-off window mid-transfer, a USB device that cannot answer for that long is dropped
         * by the host ("device disconnected" at random pages). Here the host is still waiting for
         * DFU-READY, so it costs nothing, and interrupts are re-enabled + USB serviced between sectors so
         * the link stays alive across the whole erase.
         * Note: DFU_STAGE is 0x08080000 = bank1, whose erase unit is a 4 KB sector. Stepping 2 KB here
         * would erase the sector twice and wipe the first page of each pair. Step 4 KB. */
        { uint32_t span = npages * DFU_PAGE;
          for(uint32_t off=0; off < span; off += 0x1000u){
              wdt_kick_now();
              { uint32_t ipm = mon_irq_save();   /* PRIMASK saved and put back, not forced on */
              ramfunc_flash_erase1(DFU_STAGE + off);
                mon_irq_restore(ipm); }
              usb_cdc_poll();                       /* keep the link serviced between sectors */
          }
          puts_("DFU-ERASED sectors="); putdec((span + 0xFFFu)/0x1000u); putc_('\n'); }
        /* Drain stale RX before announcing ready: a one-byte shift is invisible until the CRC. Every byte
         * after a residual byte lands one position early, so the transfer completes, every page ACKs, and
         * staging fails the CRC with nothing to point at. Residue is easy to get: a "\r\n" terminator
         * where the REPL consumed only the "\n" (dfu_send guards its side), or leftovers from a previous
         * aborted `dfu recv`. Only the device can see its own ring.
         * Bounded so a stuck-full ring cannot spin here, and it reports what it found: a nonzero count is
         * itself a finding about the previous attempt. */
        { uint32_t stale=0; while(io_rx_ready() && stale < 8192u){ (void)io_getc(); stale++; }
          if(stale){ puts_("DFU-DRAINED stale="); putdec(stale); putc_('\n'); } }
        puts_("DFU-READY pages="); putdec(npages); puts_("  (send raw image; one ACK per 2KB page)\n");
        uint32_t got=0; g_dfu_stage_bad = 0;
        /* Wire-side CRC. The per-page readback verify below proves only `flash == what was received`; it
         * cannot prove `what was received == what the host sent`. Hashing the bytes as they arrive, before
         * they reach flash, tells the two failures apart:
         *     rx-crc == expected, staged crc != expected  -> the wire is clean, the flash/address is wrong
         *     rx-crc != expected                          -> the bytes arrived corrupt
         * Covers exactly the `size` real bytes, never the 0xFF padding of the final page. */
        uint32_t rcrc = 0xFFFFFFFFu;
        for(uint32_t p=0; p<npages; p++){
            wdt_kick_now();                                                 /* feed IWDG (tick paused) */
            uint8_t *pb=(uint8_t*)g_dfu_buf; uint32_t plen = (size-got > DFU_PAGE) ? DFU_PAGE : (size-got);
            for(uint32_t i=0;i<plen;i++){
                /* Bounded in time, not in iterations: a spin count around usb_cdc_poll() can be
                 * minutes, so after one lost byte the radio would sit inside `dfu recv` after the
                 * host gave up (its own 10 s per page), and the host's next attempts could not sync
                 * the console. DFU_RX_MS is a real deadline, so a stall aborts cleanly and the next
                 * attempt starts from a healthy console. It does not stop bytes being lost; it stops
                 * one loss from cascading. DWT is free-running and wrap-safe over this span. */
                uint32_t t0 = DWT_CYCCNT;
                while(!io_rx_ready()){
                    usb_cdc_poll();
                    wdt_kick_now();   /* the tick is paused here: only this feeds the IWDG through a 2.5 s byte wait */
                    if((uint32_t)((DWT_CYCCNT - t0) / CYCLES_PER_MS) >= DFU_RX_MS){
                        puts_("DFU-TIMEOUT page="); putdec(p); puts_(" byte="); putdec(i);
                        puts_(" — aborting recv so the console stays usable\n");
                        SYSTICK_CTRL=stk; g_io_raw = 0; return;
                    }
                }
                pb[i]=(uint8_t)io_getc();
            }
            rcrc = dfu_crc32_upd(rcrc, pb, plen);        /* wire-side: real bytes only, pre-flash */
            for(uint32_t i=plen;i<DFU_PAGE;i++) pb[i]=0xFF;                            /* pad final page */
            /* Program in chunks, not one 30 ms block. 512 word-programs is ~25-30 ms with interrupts
             * off, which is long enough for the host to drop the device even with the erase out of the
             * stream. DFU_PGM_WORDS words per chunk keeps every IRQ-off
             * window to a couple of ms, and USB is serviced between chunks. The pages were pre-erased
             * above, so this is program-only — calling wrblock here would erase mid-stream again and
             * (on bank1) wipe the previous page. */
            for(uint32_t w=0; w<DFU_WORDS; w+=DFU_PGM_WORDS){
                uint32_t nw = (DFU_WORDS-w < DFU_PGM_WORDS) ? (DFU_WORDS-w) : DFU_PGM_WORDS;
                { uint32_t ipm = mon_irq_save();   /* PRIMASK saved and put back, not forced on */
                ramfunc_flash_program(DFU_STAGE + p*DFU_PAGE + w*4u, g_dfu_buf + w, (int)nw);
                  mon_irq_restore(ipm); }
                usb_cdc_poll();
            }
            /* Verify the staging write, per page, and say which word failed. The program loop waits for
             * BSY but does not check the FMC error bits, so a failed word is otherwise silent (R-C2).
             * Reading back names the first bad page and word, turning "the CRC is wrong somewhere" into
             * an address. One retry, because a transient program failure is the realistic mode and the
             * source is still in RAM. */
            { const volatile uint32_t *v = (const volatile uint32_t*)(DFU_STAGE + p*DFU_PAGE);
              uint32_t bad = 0xFFFFFFFFu;
              for(uint32_t i=0;i<DFU_WORDS;i++) if(v[i] != g_dfu_buf[i]){ bad = i; break; }
              if(bad != 0xFFFFFFFFu){
                  g_dfu_stage_bad++;
                  /* Do not erase here. On bank1 the erase granularity is a 4 KB sector while a page
                   * is 2 KB, so erasing "this page's sector" to retry an odd page wipes the even page
                   * already programmed and verified beside it (see ramfunc_flash_wrblock), silently:
                   * the retried page verifies, its neighbour is left 0xFFFFFFFF.
                   * The whole staging span is pre-erased before the stream, so a retry only needs to
                   * reprogram. Programming the same values into already-programmed flash is
                   * idempotent (bits only ever go 1->0), so this is safe whether the first attempt
                   * dropped a word or wrote it correctly. */
                  { uint32_t ipm = mon_irq_save();   /* PRIMASK saved and put back, not forced on */
                  ramfunc_flash_program(DFU_STAGE + p*DFU_PAGE, g_dfu_buf, (int)DFU_WORDS);
                    mon_irq_restore(ipm); }
                  bad = 0xFFFFFFFFu;
                  for(uint32_t i=0;i<DFU_WORDS;i++) if(v[i] != g_dfu_buf[i]){ bad = i; break; }
                  if(bad != 0xFFFFFFFFu){
                      puts_("\nDFU-STAGE-BAD page="); putdec(p); puts_(" word="); putdec(bad);
                      puts_(" wrote=0x"); puthex32(g_dfu_buf[bad]);
                      puts_(" read=0x"); puthex32(v[bad]); putc_('\n');
                  }
              } }
            wdt_kick_now();
            got += plen; puts_("ACK "); putdec(p); putc_('\n');
        }
        SYSTICK_CTRL=stk; g_io_raw = 0;                                           /* restore the tick */
        uint32_t vcrc = dfu_crc32((const uint8_t*)DFU_STAGE, size);                    /* re-read staged CRC */
        g_dfu_size=size; g_dfu_crc=vcrc;
        rcrc = ~rcrc;                                                                 /* finalise wire CRC */
        puts_("DFU-STAGED size="); putdec(size); puts_(" crc="); puthex32(vcrc);
        puts_(" rx-crc="); puthex32(rcrc);
        if(g_dfu_stage_bad){ puts_(" stage-retries="); putdec(g_dfu_stage_bad); }
        /* Name which stage failed, so the next step is never a guess. */
        if(rcrc!=wcrc)       puts_(" WIRE-BAD (bytes arrived corrupt)");
        else if(vcrc!=wcrc)  puts_(" FLASH-BAD (wire clean, staging wrong)");
        if(vcrc!=wcrc){ puts_(" CRC-MISMATCH (staged bad — do NOT go)\n"); g_dfu_size=0; }
        else puts_(" OK  ->  `dfu go CONFIRM`  to install\n");
    } else if (streq(s,"go")){
        if(g_dfu_size==0){ puts_("nothing valid staged (`dfu recv <size> <crc>` first)\n"); return; }
        uint32_t sp  = *(volatile uint32_t*)DFU_STAGE;                                 /* image[0] = initial SP */
        uint32_t rst = *(volatile uint32_t*)(DFU_STAGE+4);                             /* image[1] = reset vector */
        if((sp & 0xFFFE0000u)!=0x20000000u || (rst & 0xFF000000u)!=0x08000000u || rst<DFU_APP){
            puts_("staged image looks INVALID (SP="); puthex32(sp); puts_(" reset="); puthex32(rst);
            puts_(") — abort. Re-`dfu recv`.\n"); return; }
        if(!(argc>=3 && streq(argv[2],"CONFIRM"))){
            puts_("\xe2\x9a\xa0  `dfu go` ERASES + overwrites the RUNNING app from bank1 staging.\n");
            puts_("  staged: size="); putdec(g_dfu_size); puts_(" crc="); puthex32(g_dfu_crc);
            puts_(" SP="); puthex32(sp); puts_(" reset="); puthex32(rst);
            puts_("\n  A clean interrupt is recoverable via button-DFU/SWD (bootloader untouched).\n");
            puts_("  Type  `dfu go CONFIRM`  to proceed.\n"); return; }
        if(dfu_crc32((const uint8_t*)DFU_STAGE, g_dfu_size) != g_dfu_crc){ puts_("staged CRC changed — abort\n"); return; }
        /* the install runs with interrupts off for seconds (erase + copy, then reset), and the PA interlock and every
         * supervisor with them, as in a tick-paused command: never start it with the PA live */
        if(tick_pause_refused()) return;
        puts_("INSTALLING — do NOT power off...\n");
        usb_poll_delay_ms(USB_FLUSH_MS);                                                 /* drain TX to host (in time, not a poll count) */
        __asm__ volatile("cpsid i");
        ramfunc_dfu_install((g_dfu_size + DFU_PAGE - 1)/DFU_PAGE);                     /* copies + resets; never returns */
    } else if (streq(s,"bank1test")){
        /* verify the upper bank (0x08080000) is writable before using it for the dfu staging. Write a test pattern
         * (erase+program a 2KB page via ramfunc_flash_wrblock), read it back, compare. RAM-resident + IRQ-off
         * (flash stall safe). */
        for(uint32_t i=0;i<DFU_WORDS;i++) g_dfu_buf[i] = 0xDEADBEEFu ^ (i*0x01010101u);   /* unique-per-word pattern */
        uint32_t ba = 0x08080000u;
        puts_("bank1test: write+readback 0x"); puthex32(ba); puts_(" (upper bank)...\n");
        /* the ramfunc's contract is "call with IRQs off" (every other caller keeps it) */
        { uint32_t ipm = mon_irq_save(); wdt_kick_now();
          ramfunc_flash_wrblock(ba, g_dfu_buf, (int)DFU_WORDS);                             /* erase + program the page */
          mon_irq_restore(ipm); }
        int ok=1;
        for(uint32_t i=0;i<8;i++){ uint32_t exp = 0xDEADBEEFu ^ (i*0x01010101u); uint32_t rd = *(volatile uint32_t*)(ba+i*4);
            if(rd!=exp){ ok=0; }   /* braced: the prints below are deliberately unguarded (every word is listed); the unbraced form would read as part of the failure path (-Wmisleading-indentation) */
            puts_("  ["); putdec(i); puts_("] wr 0x"); puthex32(exp); puts_(" rd 0x"); puthex32(rd); puts_(rd==exp?" OK":" MISMATCH"); putc_('\n'); }
        puts_("bank1test: "); puts_(ok?"PASS — upper bank WRITABLE (dfu staging @0x08080000 is safe to use)\n":"FAIL — upper bank NOT writable (revert DFU_STAGE to 0x08040000, use flash_serial)\n");
        /* leave the test pattern in flash (harmless — it's in the empty upper bank, overwritten on the next dfu stage) */
    } else if (streq(s,"info")){
        puts_("DFU self-flash: stage @0x"); puthex32(DFU_STAGE); puts_(" (UPPER bank, clear of the app), app @0x");
        puthex32(DFU_APP); puts_(", page=2KB, max="); putdec(DFU_MAXIMG); puts_(" B.\n");
        puts_("  staged size="); putdec(g_dfu_size); puts_(" crc="); puthex32(g_dfu_crc); putc_('\n');
        /* Report the last install. The installer verifies every page and retries a bad one, but it
         * cannot print, so it leaves the outcome in .noinit. bad>0 means the running app is not what was
         * staged, even though the staged image verified. */
        if(g_dfu_last.magic == DFU_LAST_MAGIC){
            puts_("  last install: pages="); putdec(g_dfu_last.pages);
            puts_(" retried-pages="); putdec(g_dfu_last.retries);
            puts_(" BAD="); putdec(g_dfu_last.bad);
            puts_(g_dfu_last.bad ? "  Warning: a page failed: page 0 was WITHHELD (app left invalid -> bootloader); this app is not that image\n"
                                 : "  (every page verified)\n");
        } else puts_("  last install: no record (never installed since this RAM was last cold)\n");
    } else {
        puts_("usage: dfu recv <size> [crc32] | go [CONFIRM] | info   (size+crc are HEX)\n");
        puts_("  Self-flash the app over USB (no PF3+PTT). recv stages above the app (SAFE);\n");
        puts_("  go copies staging over the running app + resets. SWD/button-DFU is the backstop.\n");
    }
}

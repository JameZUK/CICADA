/* MON-TU-GUARD */  /* the include order in main.c is load-bearing; this makes a wrong order a compile error instead of a confusing one. */
#ifndef MON_UNIT_AUDIO
#error "misc_cmds.inc.c must be #included AFTER audio.inc.c"
#endif
#ifndef MON_UNIT_CRYPTO_CMDS
#error "misc_cmds.inc.c must be #included AFTER crypto_cmds.inc.c"
#endif
#ifndef MON_UNIT_FLASH
#error "misc_cmds.inc.c must be #included AFTER flash.inc.c"
#endif
#ifndef MON_UNIT_IO
#error "misc_cmds.inc.c must be #included AFTER io.inc.c"
#endif
#ifndef MON_UNIT_PANEL
#error "misc_cmds.inc.c must be #included AFTER panel.inc.c"
#endif
#ifndef MON_UNIT_RF
#error "misc_cmds.inc.c must be #included AFTER rf.inc.c"
#endif
#ifndef MON_UNIT_RTC_HOP
#error "misc_cmds.inc.c must be #included AFTER rtc_hop.inc.c"
#endif
#ifndef MON_UNIT_SCT
#error "misc_cmds.inc.c must be #included AFTER sct.inc.c"
#endif
#define MON_UNIT_MISC_CMDS 1
/* misc_cmds.inc.c — amalgamation unit (not compiled separately).
 * #included by main.c in sequence so the whole monitor stays one translation unit
 * (preserves static-linkage inlining + exact bit-bang timing). Do not add include guards.
 * Contents: the PA safety gate (`pa`), USB diagnostics (`usb`), the LCD dashboard / screen reader
 * (`dash`, alias `display`) and the one-shot radio state (`status`).
 * All run on the console thread. `dash` and `dash icons` borrow the panel from the UI thread and hand it
 * back; they release the bus for an operator-paced wait. There is no console `selftest`: the per-subsystem
 * commands (`rf`, `sct`, `ctest`, `rtc`, `adcsweep`) read the same things.
 */
/* PA safety gate. `pa safe` forces the PA-OFF set; `pa` (status) reports it.
 * Primary interlocks = PE5 (PA enable) + DAC0 (APC); reg 0x30 bit6 (tx_on) + reg 0x0A (bias) secondary. */
static void cmd_pa(int argc, char *argv[])
{
    const char *s = argc>1 ? argv[1] : "status";
    if (streq(s,"safe")){
        /* a pending `ptt sim` schedule is cancelled and the PTT locked out (a release is needed before the next key): the PA
         * is forced off now, and the schedule's next press would otherwise key the front-panel over again, unsupervised */
#ifndef PASAFE_FAULT_KEEPS_PTT_SIM     /* fault injection (R-C3): the schedule survives; check_panel_thread rule 12 must fail */
        g_ptt_sim_n = 0u; g_ptt_lockout = 1u; g_ptt_rel = 0u;
#endif
        dac0_apc(0);                                     /* DAC0 = 0 -> APC/PA drive off */
        rf_cfg_out(4,5); rf_cfg_out(4,6);                /* PE5/PE6 outputs */
        REG(0x40011814u)=(1u<<5)|(1u<<6);                /* PE5 LOW (PA enable off), PE6 LOW (T/R=RX) */
        uint16_t m=at1846_read(0x30); at1846_write(0x30,(uint16_t)(m & ~0x0040u)); /* tx_on=0 */
        at1846_write(0x0A, rf_rx_0a());                  /* the mode's RX value (a flat 0x4380 would leave DMR off stock) */
        rf_rx_bandpath(g_cur_khz);                       /* 0x1F T/R (gpio3) + PA branch back to receive too: PE6 alone leaves the chip's own T/R on TX */
        puts_("PA forced OFF (PE5 low, DAC0=0, tx_on=0, reg0x0A=0x"); puthex(rf_rx_0a(),4); puts_(", PE6=RX)\n");
    }
    uint32_t ode=REG(0x4001180Cu), dac=REG(0x40007408u);
    uint16_t r30=at1846_read(0x30), r0a=at1846_read(0x0A);
    int pe5=(ode>>5)&1, pe6=(ode>>6)&1, txon=(r30>>6)&1, dacnz=(dac&0xFFFu)!=0;
    puts_("PA state (safety interlocks):\n");
    puts_("  PE5 PA-enable = "); putdec(pe5); puts_(pe5?"  *** DANGER: PA ENABLED ***\n":"  off (safe)\n");
    puts_("  DAC0 APC      = 0x"); puthex(dac&0xFFFu,3); puts_(dacnz?"  *** DANGER: APC nonzero ***\n":"  0 (safe)\n");
    puts_("  PE6 T/R       = "); putdec(pe6); puts_(pe6?"  TX\n":"  RX (safe)\n");
    puts_("  tx_on 0x30.6  = "); putdec(txon); puts_(txon?"  (keyed - AT1846S)\n":"  off\n");
    puts_("  reg 0x0A      = 0x"); puthex(r0a,4);
    puts_(r0a==rf_rx_0a()?"  RX bias\n":"  (not this mode's RX bias / AT1846S maybe down)\n");   /* the mode's value, not a flat 0x4380 */
    puts_((!pe5 && !dacnz) ? "  => PA OFF (primary interlocks safe)\n" : "  => *** PA MAY BE LIVE -- run `pa safe` ***\n");
}
/* `usb` — USB link + audio-routing diagnostics. Shows configured/suspended/present, the SUSP
 * (cable-removed) + RESET counters, and the live amp-gate pins PE3/4/5. Use it to verify the
 * unplug->amp-on path: after a plug->unplug->replug cycle, susp_cnt must have incremented, which
 * proves the SUSP event fired on cable removal and the callback drove PE3/4/5 high (un-muting the
 * speaker) during the unplug. If susp_cnt stays 0, the amp never un-mutes on unplug. Every value is
 * read live. */
static void cmd_usb(int argc, char *argv[]){
    /* `usb represent`: exercise the USB watchdog's re-present step on demand. The watchdog only fires
     * when the link is already down, which is exactly when nobody can watch it. This runs the same two
     * phases by hand from a working link, so the mechanism (drop D+ -> host sees a detach -> peripheral
     * reset + D+ high -> host re-enumerates) can be proven. If the console comes back within a few
     * seconds, the watchdog will work.
     * Note: it drops the console for ~1 s by design; that is the test. */
    if(argc > 1 && streq(argv[1], "represent")){
        puts_("usb: re-presenting (D+ low ~200 ms, then a fresh attach) — the console will drop\n");
        pin_pe2_usb(0);
        dwt_delay_us(200000u);                               /* 200 ms of SE0 — DWT, no tick dependency, no USB poll */
        usb_cdc_bringup();
        g_usb_reconn++;
        return;
    }
    (void)argc; (void)argv;
    uint32_t rst,setup,istr,daddr; usb_cdc_status(&rst,&setup,&istr,&daddr);
    uint32_t e=REG(0x40011808u);
    /* the two flags side by side: whether g_io_usb and g_usb_ready are both 1 is measured here, not
     * assumed. */
    puts_("  g_usb_ready="); putdec(g_usb_ready);
    puts_(" g_io_usb=");     putdec(g_io_usb);
    puts_("   (both 1 = the USB poll guards on these two flags are no-ops here)\n");
    puts_("USB: configured="); putdec(usb_cdc_configured());
    puts_(" suspended=");      putdec(usb_cdc_suspended());
    puts_(" present=");        putdec(usb_cdc_present()); putc_('\n');
    /* the lock-up's own counter: tx-stall>0 means the ring filled with no host collecting and output
     * was dropped (left unhandled, that livelock freezes the panel). `stalled-now=1` means it is
     * happening now (which reading it here cannot show, since reading it proves a host is draining). */
    puts_("  tx-stalls=");      putdec(usb_cdc_tx_stalls());
    /* RX bytes lost to a full ring: the explanation for a DFU transfer that completes with every ACK
     * and then stages with a CRC mismatch. A nonzero value means console input was corrupted: treat any
     * measurement taken across it as suspect. */
    puts_("  rx-drops=");       putdec(usb_cdc_rx_drops());
    puts_("  tx-drops=");       putdec(usb_cdc_tx_drops());   /* a dropped ACK looks like a lost one */
    puts_(" stalled-now=");     putdec((uint32_t)usb_cdc_tx_stalled());
    puts_("   (>0 = a host stopped collecting IN transfers; output was dropped, not spun on)\n");
    /* #166 (io.inc.c): the console's readers. held = a loop outside a console command found input queued and LEFT it
     * for the REPL (the rule firing; the caller is that loop). stray = a byte read by anything but the REPL or its
     * running command, i.e. a byte of the operator's next command taken: must stay 0. Callers map with addr2line. */
    puts_("  console-held=");   putdec(g_io_held);  puts_(" (last caller "); puthex32(g_io_held_ra);
    puts_(")  console-stray="); putdec(g_io_stray); puts_(" (last caller "); puthex32(g_io_stray_ra); puts_(")\n");
    /* where a reply can stall: the host not collecting an armed IN packet, or the console not producing
     * (longest gap between two characters of one command). keying=1 = a control over was being keyed then. */
    puts_("  in-cmd in-wait max="); putdec(g_usbin_max); puts_("ms (ended "); putdec(g_usbin_max_end);
    puts_(" in '"); puts_(g_usbin_max_cmd); puts_("' keying="); putdec(g_usbin_max_keying);
    puts_(")\n  print-gap max="); putdec(g_pg_max);
    puts_("ms (ended "); putdec(g_pg_max_end); puts_(" in '"); puts_(g_pg_max_cmd); puts_("' started ");
    putdec(g_pg_max_t0); puts_(" keying="); putdec(g_pg_max_keying); puts_(" txfree-at-start=");
    if(g_pg_max_txfree0 < 0) puts_("-"); else putdec((uint32_t)g_pg_max_txfree0);
    puts_(")\n  during that gap, ticks: console="); putdec(g_pg_max_tk[0]); puts_(" service="); putdec(g_pg_max_tk[1]);
    puts_(" idle="); putdec(g_pg_max_tk[2]); puts_(" other="); putdec(g_pg_max_tk[3]);
    puts_("  console-not-runnable="); putdec(g_pg_max_nr);
    puts_("\n  fullest backlog at a command start: txfree="); putdec((uint32_t)g_txfree0_min);
    puts_(" before '"); puts_(g_txfree0_min_cmd); puts_("'  (ring free now "); putdec((uint32_t)usb_cdc_tx_space());
    puts_(")  now="); putdec(g_boot_ms); putc_('\n');
    puts_("  susp_cnt=");      putdec(usb_cdc_susp_cnt());
    puts_(" rst_cnt=");        putdec(rst);
    puts_("  re-present=");    putdec(g_usb_reconn);   /* >0 = the link was down and was re-offered */
    puts_("  (susp_cnt must be >0 after an unplug->replug -> proves amp-on-at-unplug fires)\n");
    puts_("  CNTR=0x");        puthex(usb_cdc_cntr(),4);
    puts_(" ISTR=0x");         puthex(istr,4);
    puts_("  LED/PA PE3=");    putc_((e>>3)&1?'1':'0');
    puts_(" PE4=");            putc_((e>>4)&1?'1':'0');
    puts_(" PE5=");            putc_((e>>5)&1?'1':'0');
    puts_(" (RX-audio should be PE3=1, PE4=PE5=0 per HW-proven audio-on)\n");
}
/* Live status dashboard on the LCD — clean frequency / signal / modulation / status screen.
 *   `dash`         run the blocking full-refresh viewer (exits on any keypress)
 *   `dash on|off`  enable/disable the AUTO idle dashboard (default ON: repaints at the prompt)
 *   `dash icons`   show the CICADA icon set on the LCD (exits on any keypress)
 * Alias `display`. Stays on the console (does not release USB). */
static void ui_view_text(void);   /* ui_tick.inc.c (included later): the open view, as text */
static void cmd_dash(int argc, char *argv[])
{
    /* `display text`: read the screen over serial. The fault banner is rendered to the LCD, so without
     * this every diagnosis of what the operator saw depends on someone reading it back. g_ui_have is the
     * glass (the cell shadow of what was actually painted), so dumping it gives the operator's exact
     * view, character for character.
     *
     * Read-only and non-blocking, unlike `dash` itself (which repaints and then waits for a key), so it
     * is safe to call from a bench recipe on a radio that has just misbehaved without disturbing the
     * state being investigated: the evidence must survive being looked at.
     * The S-Meter setting has no console twin here; it is the Display menu's S-Meter row (SET_SMETER). */
    if(argc>1 && streq(argv[1],"text")){
        puts_("--- LCD as the operator sees it (g_ui_have = what is ON the glass) ---\n");
        /* the panel thread: alive (passes), painting (frames, worst frame), and nobody else painting (offthread) */
        puts_("  panel: passes="); putdec(g_uit_passes); puts_(" frames="); putdec(g_uit_frames);
        puts_(" max-frame-ms="); putdec(g_uit_frame_max); puts_(" offthread="); putdec(g_ui_offthread);
        puts_(" borrows="); putdec(g_ui_borrows); puts_(" borrow-timeouts="); putdec(g_ui_borrow_to);
        puts_(" menu-boxes="); putdec(g_mr_aa_boxes); putc_('\n');   /* smoothed menu boxes drawn: an idle menu adds 0 */
        for(unsigned r=0; r<UI_ROWS; r++){
            putc_('|');
            for(unsigned c=0; c<UI_COLS; c++){
                uint8_t ch = g_ui_have[r][c].ch;
                putc_((ch >= 0x20 && ch < 0x7F) ? (char)ch : ' ');
            }
            puts_("|\n");
        }
        /* The banner text outlives its time on screen: g_ui_ban still holds the last warning even
         * after g_ui_ban_ms has expired and the cells have been repainted over. That is the case that
         * matters: a fault flashed up, the operator saw it, and by the time anyone looks the glass has
         * moved on. */
        puts_("  banner: \""); puts_(g_ui_ban); puts_("\"  level=");
        puts_(g_ui_ban_lvl == UI_ERR ? "ERR" : (g_ui_ban_lvl == UI_WARN ? "WARN" : "INFO"));
        puts_("  status: \""); puts_(g_ui_msg); puts_("\"\n");
        /* the hero (pixel rows 31-60) is pixels too: print what it was drawn from, the live frequency; on a burst channel
         * the held value (250 ms), the number the operator can read. */
        puts_("  big: \""); puts_(g_ui_freq_last); puts_("\"\n");
        /* the main screen's row layout, as numbers, so a reader never hard-codes it (vbert reads the hop row by this):
         * a hard-coded index goes stale when the rows move and then reads the wrong line in silence */
        puts_("  rows: chan="); putdec(UI_R_CHAN); puts_(" call="); putdec(UI_R_CALL); puts_(" hop="); putdec(UI_R_HOP);
        puts_(" sec="); putdec(UI_R_SEC); puts_(" band="); putdec(UI_R_BAND); puts_(" hero="); putdec(UI_R_HERO); putc_('\n');
        /* the status bar is pixels (rows 0-1 are blank above), so say what it was drawn from */
        { const ui_status *b = &g_ui_sb_last;
          static const char *const SY[] = { "off", "none", "synced", "master" }, *const DA[] = { "idle", "tx", "rx", "wait" },
                            *const GP[] = { "off", "search", "fix" };
          puts_("  bar: sig="); putdec(b->sig_bars);   /* what was drawn (gated + held), not a recomputation */
          puts_(" rel="); { int r = b->rssi_rel; putc_(r < 0 ? '-' : '+'); putdec((uint32_t)(r < 0 ? -r : r)); } puts_(b->enc ? " ENC" : " CLEAR"); puts_(b->hop ? " HOP" : " nohop");
          puts_(" time="); puts_(SY[b->sync & 3u]); puts_(" data="); puts_(DA[b->data & 3u]);
          puts_(" gps="); puts_(GP[b->gps < 3u ? b->gps : 0u]); puts_(b->fault ? " FAULT" : ""); puts_(b->tx ? " TX" : "");
          { static const char PW[] = "-VLMHT";            /* the Tx power badge as drawn: its letter, "(auto)" when teal */
            puts_(" pwr="); putc_(PW[b->pwr <= 5u ? b->pwr : 0u]); puts_(b->pwr_auto ? "(auto)" : ""); }
          puts_(" clock="); puts_(b->clock[0] ? b->clock : "?"); putc_('\n'); }
        /* a full-screen view is pixels too (the cells above are stale under it): name it, and
         * print the fields its painter was handed — the same gatherer, so the text is what the glass shows */
        ui_view_text();
        return;
    }
    /* `dash icons`: the CICADA icon set on the real panel (the same ui_icon_sheet() that
     * `make screens` renders as icons.png), so the art is judged on the glass, not only on a host PNG.
     * Claims the panel with ui_foreign() and holds it until a key, like `dash` itself. */
    if(argc>1 && streq(argv[1],"icons")){
        ui_borrow();   /* the panel thread parks while the sheet is up */
        ui_foreign(); backlight(1); ui_icon_sheet();
        puts_("icon sheet on LCD — press any key to exit\n");
        /* the `dash` shape: release dispatch()'s bus for the operator-paced wait (otherwise the RX service, PLL watchdog
         * and call_service block behind it), and beat the console heartbeat: a bare wdt_kick feeds the IWDG but not the
         * stall supervisor, which writes its witness at 90 s and resets the radio at 360 s. */
        k_mutex_unlock(&g_bus);
        while(!io_rx_ready()){ console_loop_alive(); power_poll(); (void)wait_ms_or_key(50); }
        k_mutex_lock(&g_bus);
        (void)io_getc(); ui_return();
        puts_("icon sheet closed\n");
        return;
    }
    /* A frozen frame must not pass for a live one: left up after a call, the last frame would show "TX" and an
     * AF level on a radio that had long since un-keyed. So the glass says the display is paused, and by what.
     * (Console-only: the front panel has no `dash off`.) */
    if(argc>1 && streq(argv[1],"off")){
        ui_borrow(); g_dash_idle=0;
        lcd_fill(g_ui_pal[UI_BG]);
        lcd_text(4, 52, "DISPLAY PAUSED", g_ui_pal[UI_AMB], g_ui_pal[UI_BG]);
        lcd_text(4, 64, "BY THE CONSOLE (DASH OFF)", g_ui_pal[UI_DIM], g_ui_pal[UI_BG]);
        ui_return();   /* t_ui paints no main screen while g_dash_idle = 0, so the notice stays */
        puts_("idle dashboard OFF (the panel says DISPLAY PAUSED until `dash on`)\n"); return; }
    if(argc>1 && streq(argv[1],"on")){  g_dash_idle=1; g_dash_chrome=0; puts_("idle dashboard ON (auto-repaints at the prompt)\n"); return; }
    /* The bare `dash` re-initialises the panel and hands it back: t_ui paints the live screen from then on (it always
     * does while g_dash_idle). Do not give it its own paint loop: that would be a second live painter beside the idle
     * one, holding g_bus while the RX service waits behind it (R-U3). */
    ui_borrow();
    lcd_init(); ui_foreign();                 /* panel initialised + cleared (and the cell shadow with it) */
    backlight(1); g_dash_idle = 1;
    ui_return();
    puts_("dashboard repainted (live on the panel)\n");
}

/* `status` / `st` — one-shot full radio state (RSSI/PLL/freq + key AT1846S regs + SCT boot + audio pins).
 * The bench workhorse: one command, one reply, no multi-command round-trips. */
static void cmd_status(int argc, char *argv[]){
    (void)argc; (void)argv;
    /* --- top line: what mode we are in + what we are receiving (the at-a-glance state) --- */
    uint8_t car = carrier_now();                              /* live carrier decision (updates g_rx_carrier) */
    puts_("MODE: "); puts_(mon_mode_name(g_mode));
    puts_("  "); puts_(g_tx_active ? "TX" : "RX");
    puts_("  carrier="); puts_(car ? "YES" : "no ");
    puts_("  ENC="); puts_(g_enc_on ? "ON" : "off");
    puts_("  HOP="); if(hop_N()){ puts_(g_hop_mode?"range/":"list/"); putdec(hop_N()); } else puts_("off");
    { char fb[16]; char *fp = ui_khz(fb, g_cur_khz); *fp = 0;      /* one formatter: ui.inc.c */
      puts_("  freq="); puts_(fb); puts_(" MHz\n"); }
    uint16_t r30=at1846_read(0x30), r1f=at1846_read(0x1F), r3a=at1846_read(0x3A), r44=at1846_read(0x44);
    uint16_t rssi=at1846_read(0x1B); int lk=(at1846_read(0x0D)&0x8000u)!=0;
    puts_("STATUS: AT1846S id="); puthex(at1846_read(0x00),4);
    puts_(" PLL="); puts_(lk?"LOCK":"----");
    puts_(" RSSI=0x"); puthex(rssi,4); puts_("(hi="); puthex(rssi>>8,2); puts_(")");
    puts_(" freq="); putdec(g_cur_khz);
    puts_("\n  regs: 0x30="); puthex(r30,4); puts_("(mute="); putc_((r30&0x0080)?'1':'0'); puts_(")");
    puts_(" 0x1F="); puthex(r1f,4); puts_(" 0x3A="); puthex(r3a,4); puts_(" 0x44="); puthex(r44,4);
    puts_("\n  SCT boot=0x"); puthex(g_sct_boot_status&0xFF,2);
    puts_(" load="); putdec(g_sct_boot_app_ms); puts_("ms");   /* app-load time of the last SCT boot (0 = never) */
    puts_("  txleak="); putdec(g_tx_flag_leaks);   /* g_tx_active strands cleared by hw_apply (want 0) */
    puts_("  pins: PA7="); putc_(((REG(0x4001080Cu)>>7)&1)?'1':'0');       /* GPIOA ODR bit7 = audio enable */
    puts_(" PE3="); putc_(((REG(0x4001180Cu)>>3)&1)?'1':'0');              /* GPIOE ODR bit3 = amp */
    puts_(" PE0="); putc_(((REG(0x4001180Cu)>>0)&1)?'1':'0');              /* PE0 = RX LED */
    puts_(" PC4="); putc_(((REG(0x4001100Cu)>>4)&1)?'1':'0'); putc_('\n'); /* PC4 = RX front-end (LOW=on) */
}



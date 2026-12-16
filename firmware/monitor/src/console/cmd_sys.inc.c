/* MON-TU-GUARD */  /* the include order in main.c is load-bearing; this makes a wrong order a compile error instead of a confusing one. */
#ifndef MON_UNIT_IO
#error "cmd_sys.inc.c must be #included AFTER io.inc.c"
#endif
#define MON_UNIT_CMD_SYS 1
/* cmd_sys.inc.c — amalgamation unit (not compiled separately).
 * #included by main.c in sequence so the whole monitor stays one translation unit
 * (preserves static-linkage inlining + exact bit-bang timing). Do not add include guards.
 * Contents: system/memory/GPIO REPL commands (help, id, rcu, md, mw, gpio, drive, ledscan).
 * All run on the console thread. The pin commands refuse any pin this firmware owns or must not drive
 * (the one list in mon.h); raw `mw` is the explicit escape. Long-running ones (md, ledscan) beat the
 * console heartbeat so the stall supervisor does not reset the radio.
 */
/* ============================ commands ================================= */
/* per-radio identity — defined in radio_id.inc.c (#included later in the amalgamation) */
static const char *rid_name(void);
static uint32_t    rid_uid_tag(void);
static const char *rid_board(void);
static void cmd_help(void)
{
    puts_("commands:\n");
    puts_("  ping                 -> pong\n");
    puts_("  reboot               soft reset into this app (config + log survive; not the bootloader)\n");
    puts_("  reset                system reset (reboots this firmware)\n");
    puts_("  call [me <idx>|to <idx>|answer|reject|end]  private calls; to/answer/reject/end KEY THE PA\n");
    puts_("  splash               draw the boot splash (any repaint restores the UI)\n");
    puts_("  bl on|off|<sec>      backlight: force on / off / idle-timeout seconds (default 20, max 60)\n");
    puts_("  keys [on|off]        front-panel keypad driver\n");
    puts_("  keys map [secs]      map every button (matrix rows + discretes)\n");
    puts_("  keys press <KEY>     press GREEN/RED/UP/DOWN/0-9, * or # (drives the menu)\n");
    puts_("  fault [list|clear]   every fault this session (E-xxxx codes)\n");
    puts_("  keymon               live keys/PTT/power/knob/volume (ENTER stops)\n");
    puts_("  btns                 pressed button names on the LCD (ENTER stops)\n");
    puts_("  id                   chip id, flash, UID, radio name + USB by-id serial\n");
    puts_("  name [<label>|default]  this radio's persistent name\n");
    puts_("  rcu                  clock tree status\n");
    puts_("  md <addr> [n]        dump n words (default 8)\n");
    puts_("  mw <addr> <val>      write word\n");
    puts_("  rb|rh|rw <addr>      read 8|16|32-bit\n");
    puts_("  wb|wh|ww <addr> <v>  write 8|16|32-bit\n");
    puts_("  gpio <P> <pin> o|i|a config out / in-pullup / af\n");
    puts_("  s <P> <pin>          drive pin high (configs output)\n");
    puts_("  c <P> <pin>          drive pin low\n");
    puts_("  p <P> <pin>          read pin level\n");
    puts_("  ledscan [P]          step each pin high/low; ENTER advances (find the LED)\n");
    puts_("  hpi rd|wr <b>|delay <n>  SCT HPI bus probe\n");
    puts_("  sct reset            pulse the SCT reset (PD6)\n");
    puts_("  sct boot [mode][addr] load the SCT boot loader (mode 0-3 = personality)\n");
    puts_("  sct <type> <fields..> send one SCT frame, read the reply\n");
    puts_("  sct tone|loop        SCT LOCAL_TONE / codec loop test\n");
    puts_("  sct vtone [<hz>|off] a tone inside the vocoder (TX, mid-call)\n");
    puts_("  sct ring [clear|echo|pass]  raw HPI byte ring (survives a reset); echo = arm at the next echo wait, pass = now\n");
    puts_("  sct tape [on|wrap|key|rx|fault|unkey|listen <s>|stat|dump|off]  HPI wire tape: from a key / RX carrier,\n"
          "                      or frozen after an SCT fault / a DMR un-key; boot arms fault\n");
    puts_("  sct verify on|off    log each SCT reply + ACK error\n");
    puts_("  rf id|r <reg>|w <reg> <v>|freq <kHz>  AT1846S 3-wire\n");
    puts_("  rf page0|page1       AT1846S register bank 0 | 1\n");
    puts_("  rf mic 0|<reg> <val> AT1846S mic-path regs (sidetone A/B)\n");
    puts_("  flash id|read <addr> <len>  external SPI-NAND (codeplug + cal)\n");
    puts_("  flash backup|bkhash <blk> <n>  READ-ONLY NAND backup of n blocks (HEX): data / CRC\n");
    puts_("  nv [arm <crc>]       NAND settings store state | arm after a verified backup (HEX)\n");
    puts_("  dash|display         re-init the LCD + show the status screen\n");
    puts_("  dash on|off          auto idle dashboard (off keeps a diagnostic screen up)\n");
    puts_("  rf wv <reg> <v>      write one AT1846S register and read it back\n");
    puts_("  sct validate         replay SCT init, count ACK / no-reply / NAK\n");
    puts_("  rtc [set <s>|init [cold]|sync ...]  read/set the RTC; init cold = crystal cold start (loses time)\n");
    puts_("  gps [on|off]         GPS power + counters\n");
    puts_("  bt [on|off]          Bluetooth state + counters; on|off = the menu setting\n");
    puts_("  pb [advert|clear]    phone book; advert announces us (KEYS PA)\n");
    /* Every dispatchable command has a help line (gen_cmd_manifest checks the command name as a token, not a
     * substring of the help text). Descriptions are taken from each handler's own output or purpose comment. */
    puts_("  status | st         one-shot radio status (carrier, mode, counters)\n");
    puts_("  audio <sub>          codec/audio path (`audio` alone lists them)\n");
    puts_("  audio ste [off|55|259] FM squelch-tail tone (= the menu setting)\n");
    puts_("  audio enh [0-3]      Enhance Sound profile: Normal / Mic Enhance / Indoor / Outdoor (= the menu setting)\n");
    puts_("  audio voc [0-3]      Vocoder options: Stock / No NS / AGC / both (= the menu setting, saved)\n");
    puts_("  volume | vol [n]     AF volume through the hw engine\n");
    puts_("  micgain [1-5]        mic gain (= the menu; 3 = stock)\n");
    puts_("  battery | batt       battery voltage from ADC0\n");
    puts_("  usb [represent]      USB link health; represent = re-attach (DROPS the console)\n");
    puts_("  dash icons           show the icon set (any key exits)\n");
    puts_("  kernel [start|info]  RTOS threads: start / stack use\n");
    puts_("  log                  log that SURVIVES a reset (read it after a lockup)\n");
    puts_("  tone [<name> [<sec>]] | on | off  UI tones: play now or <sec> later (unplug to hear)\n");
    puts_("  dtmf <digits> [on] [gap]  DTMF over DMR (TRANSMITTED; needs a keyed call)\n");
    puts_("  mic [on|off]         force the mic path / MICBIAS (sidetone A/B)\n");
    puts_("  cal [dump|banks]     factory calibration, READ-ONLY (applies nothing)\n");
    puts_("  sq measure [n] [open] [pulse]  squelch noise sampling (applies nothing)\n");
    puts_("  i2cscan              scan the codec I2C bus\n");
    puts_("  diag <sub>           direct hardware pokes for bring-up\n");
    puts_("  adc [ch]             read ADC0 channel (11=battery/PC1, 12=volume pot, 10=unused/noise)\n");
    puts_("  hop seed <hex>|stored|add <kHz>|range <base> <step> <count>|clear|on|off|slot|step|run|auto|tx [n][ms]|band live|overs\n");
    puts_("       seed+time frequency hopping; auto = follow the call schedule, auto <dwell> = a manual sweep;\n");
    puts_("       tx = a keyed hop demo (DUMMY LOAD ONLY)\n");
    puts_("  plan show|add <base_kHz> <step_Hz> <count>|on|off|del <i>|clear|local|save\n");
    puts_("       the FH band plan: up to 8 ranges, persisted; a paired master's edit waits for `plan push`\n");
    puts_("       (local = hop the waiting edit on this radio only, unsaved and unsent: the bench's)\n");
    puts_("  plan master|force|grant <id>  who may edit the plan (one master)\n");
    puts_("  plan net [send]      the net's members (index, DMR ID), the next index; send = to the net (TRANSMITS)\n");
    puts_("  plan advert          announce the plan's version to the net (TRANSMITS)\n");
    puts_("  plan push            send the plan to the net: advert + chunks, as Send to Net (TRANSMITS)\n");
    puts_("  chan [<n>|list|new|del <n>|name <text>]  memory channels 1..64 (DECIMAL, as on screen)\n");
    puts_("  chan tone tx|rx <off|67.0|D023N|D023I> | chan sq carrier|ctc  FM sub-audio / squelch mode\n");
    puts_("  chan txf <kHz>       the channel's FM Tx Freq (repeater split)\n");
    puts_("  chan get <n> | chan set k=v ..  a channel as DECIMAL key=value (set = the channel in use; then cfg save)\n");
    puts_("  chan burst off|1|2|3|6  Burst FH: encrypted calls hop every N bursts\n");
    puts_("                       (knob steps CW/CCW; the selection persists: settled, or at `cfg save`)\n");   /* stored on the NAND */
    puts_("  voice keyup [nonce]|kcv <slot> [iv0] [sender]|rng [n]|health [n]|enc on|off  voice session + encryption (kcv: voice key check value)\n");
    puts_("  pair auto|join <code>|cancel  over-the-air pairing (KEYS THE PA; takes the radio over, then gives it back)\n");
    puts_("  pair invite          the net's master brings another radio into its net (KEYS THE PA; `plan net` = members)\n");
    puts_("  pair chan [kHz]       the pairing channel (DECIMAL, default 440000; the same on both)\n");
      puts_("  ctl [send <paylen>]  control messages over DMR data; send KEYS THE PA\n");
      puts_("  ctl ping [show]      Radio Check (paired radios answer); KEYS THE PA\n");
      puts_("  ctl bulk [rx [len]|tx [len] [level|p5..p8]|off]  bulk-transport loss test; tx KEYS THE PA\n");
      puts_("  ctl echo [go|replay [idx]|replies on|off|default]  range test: paired radios play your last over back; go/replay KEY THE PA\n");
    puts_("  cfg save|wipe|show      settings on the NAND store (seed sealed)\n");
    puts_("  cfg idx [<n>]           the net index; <n> (decimal) grants one, unique per radio\n");
    puts_("  txpwr [auto|fixed <l>|check]  Auto Power state / mode; check KEYS THE PA\n");
    /* `call` has one help line, above: it takes `call to <idx>`; bare `call <idx>` is not parsed. */
    puts_("  hw status|dump|mode|rx|tx|dmr|vol|mute|gain|mic|set   codec+baseband engine\n");
    puts_("  rf freq|tune|cal|pwr|sql|apccap|tx|txprobe   AT1846S RF + NAND cal\n");
    puts_("  ptt [invert]         front-panel PTT status + polarity (a press KEYS THE PA)\n");
    puts_("  ptt sim <ms>         software PTT press via the front-panel path; KEYS THE PA\n");
    puts_("  ptt sim <ms> <gap> <ms2> [<gap> <ms>]...  release, press again: up to 8 presses (quick re-key, taps)\n");
    puts_("  ptt busy on|off|default  busy hold (bench override): a press waits while a call is received\n");
    puts_("  ptt permit off|after|every|default  talk-permit tone before a DMR key (bench override)\n");
    puts_("  ptt stats [0]        press accounting: keyed / locked out / poll gap\n");
    puts_("  dfu recv|go [CONFIRM]   USB-bootloader self-flash; host: dfu_send.py\n");
    puts_("  font [erase|w <off> <hex>|commit]  main-screen font tables: status | load\n");
    puts_("  pa [safe]            PA safety state; safe = force the PA OFF\n");
    /* `knobs` answers "did a previous arm leave state behind?" before every bench run. */
    puts_("  knobs [all|boot|reset]  operator state CHANGED SINCE BOOT (run before an arm)\n");
    puts_("  (P = port A..G; TX commands print freq/APC/secs before keying — DUMMY LOAD ONLY)\n");
    /* Every top-level command appears here (gen_cmd_manifest.py --check, `make cmdmanifestcheck`). */
    puts_("  dmr2 rx|tx|stat|stop DMR driver: receive / transmit / status / tear down\n");
    puts_("  dmr2 ptt             the last PTT press, stage by stage (press -> RF)\n");
    puts_("  dmr2 ts [1|2]        the DMR TX time slot (= the menu)\n");
    puts_("  dmr2 nibguard on|off|default  mute a locked decrypt the air's IV left (bench override)\n");
    puts_("  dmr2 cc [0-15]       the DMR colour code (DECIMAL; = the menu)\n");
    puts_("  dmr2 rxprefix <n_dec> run the first n RX-arm steps (bisection; leaves it HALF-ARMED)\n");
    puts_("  dmr2 walkone [n secs] N overs + a per-over GPIO/SCT/codec snapshot (KEYS PA)\n");
    puts_("  dmrid [<id>]         this radio's 24-bit DMR id (persistent)\n");
    puts_("  evt on|off|mark|stat streamed event trace\n");
    puts_("  wdt [test]           watchdog state; test PROVES it bites\n");
    puts_("  paproof              KEYS THE PA: fires the runaway interlock on purpose\n");
    puts_("  uptime               seconds since boot (spots an unexpected reboot)\n");
    puts_("  proto on|off         framed replies for machine clients\n");
    puts_("  rfwake               RF IRQ-wake test (~15 s)\n");
    puts_("  adcsweep             internal voltmeter: every ADC0 channel on the RF rail\n");
    puts_("  ampcfg [hex]         audio amplifier configuration\n");
    puts_("  fmradio <f×10kHz> [vol0-15]  RDA5802N FM broadcast: init + tune + status, e.g. `fmradio 10050` = 100.50 MHz\n");
    puts_("  i2crd <addr7> <reg> [n]   raw I2C read   (SCL=PB7 SDA=PB6)\n");
    puts_("  i2cw  <addr7> <b0> [b1..] raw I2C write  (SCL=PB7 SDA=PB6)\n");
    puts_("  gpiosnap             snapshot the GPIO port registers\n");

}
#ifndef BUILD_VER
#define BUILD_VER "nover"
#endif
#ifndef BUILD_DATE
#define BUILD_DATE "?"
#endif
/* A fault build says so: the Makefile names every -D..._FAULT_... it compiled in (CFLAGS + EXTRA); "" = none. `id` prints them on
 * their own line (the build line keeps its shape: the flash recipe's stamp check reads it), and the About page and the boot screen
 * show BUILD_VER_SHOWN ("<hash> FAULT"), so a mutant on a radio cannot look like a release. */
#ifndef BUILD_FAULTS
#define BUILD_FAULTS ""
#endif
#define BUILD_VER_SHOWN (BUILD_FAULTS[0] ? BUILD_VER " FAULT" : BUILD_VER)
static void cmd_id(void)
{
    /* The stamp prints through a pointer, so it stays plain bytes in the image: the console-text compressor
     * (tools/ztext.py) rewrites only literal arguments, and a stamp in its table would change the table on every commit
     * and every minute, so no build could reuse it. The About page and boot screen hold the same plain strings. */
    const char *ver = BUILD_VER, *date = BUILD_DATE;
    puts_("build "); puts_(ver); puts_(" ("); puts_(date);
    puts_(")   <- flashed image; VERIFY this matches after every dfu install\n");
    if(BUILD_FAULTS[0]){ puts_("FAULT BUILD (an R-C3 A/B arm, NOT a release): "); puts_(BUILD_FAULTS); putc_('\n'); }
    puts_("IDCODE "); puthex32(REG(0xE0042000u));
    puts_("  flashKB "); putdec(REG(0x1FFFF7E0u) & 0xFFFF);
    puts_("  UID "); puthex(REG(0x1FFFF7ECu),8); puthex(REG(0x1FFFF7E8u),8); puthex(REG(0x1FFFF7E4u),8);
    putc_('\n');
    puts_("board "); puts_(rid_board()); putc_('\n');
    puts_("name "); puts_(rid_name());
    puts_("  by-id CICADA_D868_Monitor_"); puthex(rid_uid_tag(),8); putc_('\n');
    rst_print();   /* why this boot happened: see the rst_latch note in io.inc.c */
    /* Faults are recovered per thread, and a recovery on the service or idle thread prints nothing at
     * the time (there is no prompt there). Surface the counters so a silent recovery is still visible: a
     * nonzero svc count means a background poll took a bad access and its loop was restarted. `reset SOFT`
     * in the line above means the panic path fired instead (a fault in a context with no landing pad). */
    puts_("faults "); putdec(g_fault_count); puts_(" total, "); putdec(g_fault_svc);
    puts_(" recovered on the service thread\n");
    /* stack_print() reports the MSP, which is nearly idle once the RTOS is running; the stacks actually
     * at risk are the per-thread ones. Summarise the worst here and point at `kernel info` for the
     * breakdown, so the `id` line does not mislead. */
    if(k_started){
        uint32_t worst = 0xFFFFFFFFu; int wi = 0;
        for(int i=0;i<k_nthread;i++){ uint32_t f = k_stack_unused(i); if(f < worst){ worst = f; wi = i; } }
        puts_("thread stacks: tightest is ["); putdec((uint32_t)wi); puts_("] with ");
        putdec(worst); puts_(" B free");
        if(k_stack_blown || k_guard_blown) puts_("   *** A THREAD STACK OVERFLOWED (canary/guard-band tripped) — see `kernel info` ***");
        puts_("   (`kernel info` for all)\n");
    }
    stack_print(); /* how close the main stack came to eating .bss (see startup_gd32f303.c) */
}
static void cmd_rcu(void)
{
    uint32_t cfg=RCU_CFG0;
    puts_("RCU_CTL "); puthex32(RCU_CTL); puts_("  RCU_CFG0 "); puthex32(cfg);
    puts_("  SCSS="); putdec((cfg>>2)&3); puts_(" (2=PLL)  PLLMF_field="); putdec((cfg>>18)&0xF);
    puts_("  HPRE="); putdec((cfg>>4)&0xF);
    puts_("\n  -> HCLK 120 MHz (SYSCLK=PLL 120, HPRE=/1 hw-verified; USB 48=/2.5, APB1 60=/2), see mon.h\n");
}
static void cmd_md(int argc, char *argv[])
{
    int ok=1; uint32_t a=parse_num(argv[1],&ok); if(!ok){puts_("bad addr\n");return;}
    uint32_t n=8; if(argc>2){int o2=1; n=parse_num(argv[2],&o2); if(!o2||!n)n=8;}
    /* `n` is hex words (R-M5). Capped at 0x4000 words (64 KB), and the dump beats the console heartbeat as it prints:
     * an unbounded dump with no liveness would run the console into an IWDG reset. */
    if(n > 0x4000u){ puts_("md: n capped at 4000 (hex words = 64 KB)\n"); n = 0x4000u; }
    a&=~3u;
    for(uint32_t i=0;i<n;i++){
        if((i&63u)==0) console_loop_alive();
        if((i&3)==0){ if(i)putc_('\n'); puthex32(a+i*4); puts_(": "); }
        puthex(REG(a+i*4),8); putc_(' ');
    }
    putc_('\n');
}
static void cmd_mw(char *argv[])
{ int o1=1,o2=1; uint32_t a=parse_num(argv[1],&o1),v=parse_num(argv[2],&o2);
  if(!o1||!o2){puts_("usage: mw <addr> <val>\n");return;} REG(a&~3u)=v; puts_("ok\n"); }

static void cmd_sized(const char *op, char *argv[], int argc)
{
    int o1=1; uint32_t a=parse_num(argv[1],&o1); if(!o1){puts_("bad addr\n");return;}
    int wr = (op[0]=='w'); int sz = op[1]=='b'?1:op[1]=='h'?2:4;
    if(wr){ int o2=1; uint32_t v=parse_num(argc>2?argv[2]:"",&o2); if(!o2){puts_("need val\n");return;}
        if((sz==1 && v > 0xFFu) || (sz==2 && v > 0xFFFFu)){ puts_("value wider than the access\n"); return; }   /* a wider value would be truncated */
        if(sz==1)*(volatile uint8_t*)a=v; else if(sz==2)*(volatile uint16_t*)a=v; else *(volatile uint32_t*)a=v;
        puts_("ok\n");
    } else {
        uint32_t v = sz==1?*(volatile uint8_t*)a : sz==2?*(volatile uint16_t*)a : *(volatile uint32_t*)a;
        puthex32(a); puts_(": "); puthex(v, sz*2); putc_('\n');
    }
}
static void cmd_gpio(char *argv[])
{
    int port=parse_port(argv[1]); int ok=1; uint32_t pin=parse_num(argv[2],&ok);
    if(port<0||!ok||pin>15){puts_("usage: gpio <A-G> <0-15> o|i|a\n");return;}
    /* the one list (mon.h): re-configuring a pin this firmware owns (PE5 PA enable as a pulled-up input, the AT1846S/SCT
     * buses, power hold) would break the subsystem that owns it. Raw `mw` stays the explicit escape. */
    char m=argv[3][0];
    /* `o`/`a` drive the pin, so they take the drive list (as `s`/`c` do): PA0 is the power detent (driven high it reads
     * as OFF and power_poll / the supervisor cut the regulator), PD0 the SCT's slot-clock output, PA13/14 SWD. `i` only
     * re-configures, so the owned list is its bar. */
    if(m=='i' ? pin_no_reconfig(port,(int)pin) : pin_probe_drive_forbidden(port,(int)pin)){   /* owned pins and pins with a cached set-up */
        puts_("REFUSED: a control pin this firmware owns, a pin with a cached set-up, or a driven input (mon.h pin_no_reconfig / pin_probe_drive_forbidden) — use the subsystem's command, or `mw` deliberately\n"); return; }
    uint32_t cfg = m=='o'?CFG_OUT_PP : m=='a'?CFG_AF_PP : CFG_IN_PU;
    gpio_cfg(port,pin,cfg); if(m=='i')gpio_write(port,pin,1);
    puts_("P"); putc_('A'+port); putdec(pin); puts_(" cfg="); puthex(cfg,1); putc_('\n');
}
static void cmd_drive(char *argv[], int on)
{
    int port=parse_port(argv[1]); int ok=1; uint32_t pin=parse_num(argv[2],&ok);
    if(port<0||!ok||pin>15){puts_("usage: s|c <A-G> <0-15>\n");return;}
    if(pin_probe_drive_forbidden(port,(int)pin) && !(port==4 && (pin==2 || pin==5))){   /* the one list (mon.h) */
        puts_("REFUSED: a control pin or a driven input (mon.h pin_probe_drive_forbidden) — use the subsystem's command, or `mw` deliberately\n"); return;
    }
    if(port==4 && pin==2 && !on){        /* PE2 = USB soft-connect (D+ pull-up); low disconnects the CDC console */
        puts_("REFUSED: PE2 is the USB soft-connect (D+ pull-up) — driving it low drops the USB console. Left high.\n"); return;
    }
    if(port==4 && pin==5 && on){         /* PE5 = LDMOS PA enable; high powers the PA -> heat (bench-safety) */
        puts_("REFUSED: PE5 is the LDMOS PA enable — driving it high powers the PA (overheats). Use the TX commands.\n"); return;
    }
    gpio_cfg(port,pin,CFG_OUT_PP); gpio_write(port,pin,on);
    puts_("P"); putc_('A'+port); putdec(pin); puts_(on?" = 1\n":" = 0\n");
}
static void cmd_pread(char *argv[])
{
    int port=parse_port(argv[1]); int ok=1; uint32_t pin=parse_num(argv[2],&ok);
    if(port<0||!ok||pin>15){puts_("usage: p <A-G> <0-15>\n");return;}
    /* `p` re-configures the pin as a pulled-up input before reading it: on an owned pin (PE5, the PA enable) that is a
     * hazard reached by a command that reads as harmless. Owned pins: report IDR only. */
    if(pin_no_reconfig(port,(int)pin)){   /* owned pins and the cached-set-up pins */
        puts_("P"); putc_('A'+port); putdec(pin); puts_(" = "); putdec(gpio_read(port,pin)); puts_("  (owned / cached-set-up pin: read as-is, not re-configured)\n"); return;
    }
    gpio_cfg(port,pin,CFG_IN_PU); gpio_write(port,pin,1);
    puts_("P"); putc_('A'+port); putdec(pin); puts_(" = "); putdec(gpio_read(port,pin)); putc_('\n');
}
/* forward */
static char wait_key(void);
static void cmd_ledscan(int argc, char *argv[])
{
    int p0=0, p1=6;                          /* default: ports A..G */
    if(argc>1){ int pp=parse_port(argv[1]); if(pp>=0){p0=p1=pp;} }
    puts_("LED scan: each pin toggles ~1Hz. Watch the radio; press ENTER on the\n");
    puts_("pin that lights it (q to quit). Candidate ports drive: PE/PA/PB/PC.\n");
    /* the walk drives only pins no subsystem owns (pin_probe_drive_forbidden), so it needs no bus:
     * release dispatch()'s hold for the operator-paced session (the `dash` shape) and re-take it on every way out. */
    k_mutex_unlock(&g_bus);
    for(int port=p0; port<=p1; port++){
        for(uint32_t pin=0; pin<16; pin++){
            /* Skip pins whose toggle is hazardous / brick-class (mirror cmd_drive refusals + SWD):
             * PC3=power-hold (low cuts the regulator -> radio powers off), PE2=USB D+ pull-up (low drops
             * the console), PE5=LDMOS PA-enable (high keys the PA -> heat), PA13/PA14=SWD (lose recovery),
             * PA0=power key, PE6/PC4=TX enables. The scan is interactive anyway, but do not auto-blink these. */
            if (pin_probe_drive_forbidden(port, (int)pin)) {   /* the one list (mon.h) */
                puts_("-> P"); putc_('A'+port); putdec(pin); puts_("  [SKIPPED: power/USB/PA/SWD/TX-en pin]\n"); continue;
            }
            gpio_cfg(port,pin,CFG_OUT_PP);
            puts_("-> P"); putc_('A'+port); putdec(pin); puts_("  [ENTER=next q=quit] ");
            /* blink until a key arrives */
            for(;;){
                gpio_write(port,pin,1);
                (void)wait_ms_or_key(200);           /* in time, not a spin count; pumps USB */
                gpio_write(port,pin,0);
                (void)wait_ms_or_key(200);
                if(io_rx_ready()) break;
                g_heartbeat++; console_loop_alive();  /* lingering on one pin is the point of the tool */
            }
            char k=io_getc(); putc_('\n');
            if(k=='q'||k=='Q'){ k_mutex_lock(&g_bus); puts_("scan stopped\n"); return; }
        }
    }
    k_mutex_lock(&g_bus);
    puts_("scan complete\n");
}


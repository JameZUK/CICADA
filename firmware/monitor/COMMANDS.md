# Monitor console surface — commands and knobs

⚠ **GENERATED — do not hand-edit.** `make cmdmanifest` regenerates; `cmdmanifestcheck` gates
it on every build. Commands are documented by their line in `cmd_help()`; knobs by the
comment on their declaration.

**Every command and knob says what it is for (R-D3).**

## Commands (86 top-level, all present in `help`)

```
  ping                 -> pong
  reboot               soft reset into this app (config + log survive; not the bootloader)
  reset                system reset (reboots this firmware)
  call [me <idx>|to <idx>|answer|reject|end]  private calls; to/answer/reject/end KEY THE PA
  splash               draw the boot splash (any repaint restores the UI)
  bl on|off|<sec>      backlight: force on / off / idle-timeout seconds (default 20, max 60)
  keys [on|off]        front-panel keypad driver
  keys map [secs]      map every button (matrix rows + discretes)
  keys press <KEY>     press GREEN/RED/UP/DOWN/0-9, * or # (drives the menu)
  fault [list|clear]   every fault this session (E-xxxx codes)
  keymon               live keys/PTT/power/knob/volume (ENTER stops)
  btns                 pressed button names on the LCD (ENTER stops)
  id                   chip id, flash, UID, radio name + USB by-id serial
  name [<label>|default]  this radio's persistent name
  rcu                  clock tree status
  md <addr> [n]        dump n words (default 8)
  mw <addr> <val>      write word
  rb|rh|rw <addr>      read 8|16|32-bit
  wb|wh|ww <addr> <v>  write 8|16|32-bit
  gpio <P> <pin> o|i|a config out / in-pullup / af
  s <P> <pin>          drive pin high (configs output)
  c <P> <pin>          drive pin low
  p <P> <pin>          read pin level
  ledscan [P]          step each pin high/low; ENTER advances (find the LED)
  hpi rd|wr <b>|delay <n>  SCT HPI bus probe
  sct reset            pulse the SCT reset (PD6)
  sct boot [mode][addr] load the SCT boot loader (mode 0-3 = personality)
  sct <type> <fields..> send one SCT frame, read the reply
  sct tone|loop        SCT LOCAL_TONE / codec loop test
  sct vtone [<hz>|off] a tone inside the vocoder (TX, mid-call)
  sct ring [clear|echo|pass]  raw HPI byte ring (survives a reset); echo = arm at the next echo wait, pass = now
  sct verify on|off    log each SCT reply + ACK error
  rf id|r <reg>|w <reg> <v>|freq <kHz>  AT1846S 3-wire
  rf page0|page1       AT1846S register bank 0 | 1
  rf mic 0|<reg> <val> AT1846S mic-path regs (sidetone A/B)
  flash id|read <addr> <len>  external SPI-NAND (codeplug + cal)
  flash backup|bkhash <blk> <n>  READ-ONLY NAND backup of n blocks (HEX): data / CRC
  nv [arm <crc>]       NAND settings store state | arm after a verified backup (HEX)
  dash|display         re-init the LCD + show the status screen
  dash on|off          auto idle dashboard (off keeps a diagnostic screen up)
  rf wv <reg> <v>      write one AT1846S register and read it back
  sct validate         replay SCT init, count ACK / no-reply / NAK
  rtc [set <s>|init [cold]|sync ...]  read/set the RTC; init cold = crystal cold start (loses time)
  gps [on|off]         GPS power + counters
  bt [on|off]          Bluetooth state + counters; on|off = the menu setting
  pb [advert|clear]    phone book; advert announces us (KEYS PA)
  status | st         one-shot radio status (carrier, mode, counters)
  audio <sub>          codec/audio path (`audio` alone lists them)
  audio ste [off|55|259] FM squelch-tail tone (= the menu setting)
  audio enh [0-3]      Enhance Sound profile: Normal / Mic Enhance / Indoor / Outdoor (= the menu setting)
  audio voc [0-3]      Vocoder options: Stock / No NS / AGC / both (= the menu setting, saved)
  volume | vol [n]     AF volume through the hw engine
  micgain [1-5]        mic gain (= the menu; 3 = stock)
  battery | batt       battery voltage from ADC0
  usb [represent]      USB link health; represent = re-attach (DROPS the console)
  dash icons           show the icon set (any key exits)
  kernel [start|info]  RTOS threads: start / stack use
  log                  log that SURVIVES a reset (read it after a lockup)
  tone [<name> [<sec>]] | on | off  UI tones: play now or <sec> later (unplug to hear)
  dtmf <digits> [on] [gap]  DTMF over DMR (TRANSMITTED; needs a keyed call)
  mic [on|off]         force the mic path / MICBIAS (sidetone A/B)
  cal [dump|banks]     factory calibration, READ-ONLY (applies nothing)
  sq measure [n] [open] [pulse]  squelch noise sampling (applies nothing)
  i2cscan              scan the codec I2C bus
  diag <sub>           direct hardware pokes for bring-up
  adc [ch]             read ADC0 channel (11=battery/PC1, 12=volume pot, 10=unused/noise)
  hop seed <hex>|stored|add <kHz>|range <base> <step> <count>|clear|on|off|slot|step|run|auto|tx [n][ms]|band live|overs
       seed+time frequency hopping; auto = follow the call schedule, auto <dwell> = a manual sweep;
       tx = a keyed hop demo (DUMMY LOAD ONLY)
  plan show|add <base_kHz> <step_Hz> <count>|on|off|del <i>|clear|save
       the FH band plan: up to 8 ranges, persisted
  plan master|force|grant <id>  who may edit the plan (one master)
  plan net [send]      the net's members (index, DMR ID), the next index; send = to the net (TRANSMITS)
  plan advert          announce the plan's version to the net (TRANSMITS)
  plan push            send the plan to the net: advert + chunks, as Send to Net (TRANSMITS)
  chan [<n>|list|new|del <n>|name <text>]  memory channels 1..64 (DECIMAL, as on screen)
  chan tone tx|rx <off|67.0|D023N|D023I> | chan sq carrier|ctc  FM sub-audio / squelch mode
  chan txf <kHz>       the channel's FM Tx Freq (repeater split)
  chan get <n> | chan set k=v ..  a channel as DECIMAL key=value (set = the channel in use; then cfg save)
  chan burst off|1|2|3|6  Burst FH: encrypted calls hop every N bursts
                       (knob steps CW/CCW; the selection persists: settled, or at `cfg save`)
  voice keyup [nonce]|kcv <slot> [iv0] [sender]|rng [n]|health [n]|enc on|off  voice session + encryption (kcv: voice key check value)
  pair pw a|b <phrase>|fin <hex>  establish the shared root seed (SPAKE2)
  pair confirm|reject   answer the SAS: confirm saves the new key + plan, reject restores the old
  pair auto|join <code>|cancel  over-the-air pairing (KEYS THE PA; takes the radio over, then gives it back)
  pair invite          the net's master brings another radio into its net (KEYS THE PA; `plan net` = members)
  pair chan [kHz]       the pairing channel (DECIMAL, default 440000; the same on both)
  ctl [send <paylen>]  control messages over DMR data; send KEYS THE PA
  ctl ping [show]      Radio Check (paired radios answer); KEYS THE PA
  ctl echo [go|replay [idx]|replies on|off|default]  range test: paired radios play your last over back; go/replay KEY THE PA
  cfg save|wipe|show      settings on the NAND store (seed sealed)
  cfg idx [<n>]           the net index; <n> (decimal) grants one, unique per radio
  txpwr [auto|fixed <l>|check]  Auto Power state / mode; check KEYS THE PA
  hw status|dump|mode|rx|tx|dmr|vol|mute|gain|mic|set   codec+baseband engine
  rf freq|tune|cal|pwr|sql|apccap|tx|txprobe   AT1846S RF + NAND cal
  ptt [invert]         front-panel PTT status + polarity (a press KEYS THE PA)
  ptt sim <ms>         software PTT press via the front-panel path; KEYS THE PA
  ptt sim <ms> <gap> <ms2> [<gap> <ms>]...  release, press again: up to 8 presses (quick re-key, taps)
  ptt busy on|off|default  busy hold (bench override): a press waits while a call is received
  ptt permit off|after|every|default  talk-permit tone before a DMR key (bench override)
  ptt stats [0]        press accounting: keyed / locked out / poll gap
  dfu recv|go [CONFIRM]   USB-bootloader self-flash; host: dfu_send.py
  font [erase|w <off> <hex>|commit]  main-screen font tables: status | load
  pa [safe]            PA safety state; safe = force the PA OFF
  knobs [all|boot|reset]  operator state CHANGED SINCE BOOT (run before an arm)
  (P = port A..G; TX commands print freq/APC/secs before keying — DUMMY LOAD ONLY)
  dmr2 rx|tx|stat|stop DMR driver: receive / transmit / status / tear down
  dmr2 ptt             the last PTT press, stage by stage (press -> RF)
  dmr2 ts [1|2]        the DMR TX time slot (= the menu)
  dmr2 nibguard on|off|default  mute a locked decrypt the air's IV left (bench override)
  dmr2 cc [0-15]       the DMR colour code (DECIMAL; = the menu)
  dmr2 rxprefix <n_dec> run the first n RX-arm steps (bisection; leaves it HALF-ARMED)
  dmr2 walkone [n secs] N overs + a per-over GPIO/SCT/codec snapshot (KEYS PA)
  dmrid [<id>]         this radio's 24-bit DMR id (persistent)
  evt on|off|mark|stat streamed event trace
  wdt [test]           watchdog state; test PROVES it bites
  paproof              KEYS THE PA: fires the runaway interlock on purpose
  uptime               seconds since boot (spots an unexpected reboot)
  proto on|off         framed replies for machine clients
  rfwake               RF IRQ-wake test (~15 s)
  adcsweep             internal voltmeter: every ADC0 channel on the RF rail
  ampcfg [hex]         audio amplifier configuration
  fmradio <f×10kHz> [vol0-15]  RDA5802N FM broadcast: init + tune + status, e.g. `fmradio 10050` = 100.50 MHz
  i2crd <addr7> <reg> [n]   raw I2C read   (SCL=PB7 SDA=PB6)
  i2cw  <addr7> <b0> [b1..] raw I2C write  (SCL=PB7 SDA=PB6)
  gpiosnap             snapshot the GPIO port registers
```

## Commands by subsystem (derived from the handler's source file)

- **adc** — `adc`, `adcsweep`, `batt`
- **arm_table** — `diag`
- **audio** — `ampcfg`, `audio`, `cal`, `fmradio`, `i2crd`, `i2cscan`, `i2cw`, `mic`
- **bandplan_store** — `plan`
- **bt** — `bt`
- **call_wire** — `call`
- **channels** — `chan`
- **cmd_sys** — `c`, `gpio`, `help`, `id`, `ledscan`, `md`, `mw`, `p`, `rb`, `rcu`, `s`, `wb`
- **control** — `cfg`
- **crypto_cmds** — `pair`
- **ctl_msg** — `ctl`
- **devcheck** — `fault`, `log`, `paproof`, `wdt`
- **dtmf** — `dtmf`
- **engine** — `hw`
- **flash** — `flash`, `nv`
- **font** — `font`
- **gps_nmea** — `gps`
- **io** — `evt`, `gpiosnap`
- **knobs** — `knobs`
- **main / inline** — `?`, `battery`, `dfu`, `display`, `micgain`, `ping`, `proto`, `ptt`, `rfwake`, `rh`, `rw`, `splash`, `st`, `uptime`, `vol`, `volume`, `wh`, `ww`
- **misc_cmds** — `dash`, `pa`, `status`, `usb`
- **mode_dmr** — `dmr2`
- **panel** — `bl`, `btns`, `keymon`, `keys`, `reboot`, `reset`
- **phonebook** — `pb`
- **ping_wire** — `txpwr`
- **radio_id** — `dmrid`, `name`
- **rf** — `rf`
- **rtc_hop** — `hop`, `rtc`
- **rtos** — `kernel`
- **sct** — `hpi`, `sct`
- **tones** — `tone`
- **voice_cmds** — `voice`
- **voice_paths** — `sq`

## Knobs (95, all documented)

| knob | purpose |
|---|---|
| `g_amp_on_pins` | PE3 only, as stock (its jack handler sets PE3; a received call moves |
| `g_ap_on` | Tx Power = Auto: the background loop (ping_wire.inc.c) sets g_tx_pl; a fixed level turns it off |
| `g_apc_cap` | =255 — stock: per-unit cal value flows through UNCLIPPED (the number |
| `g_bfh_clpark_ovr` | `hop burst clpark on/off`, RAM only; NONE = the setting |
| `g_bfh_conceal_ovr` | `hop burst conceal on/off`, RAM only; NONE = the setting |
| `g_bfh_ovr` | burst FH bench override (`hop burst ...`), RAM only; NONE = the channel's |
| `g_bl_timeout_ms` | backlight idle timeout, ms (`bl <sec>`; 0 = never blank) |
| `g_boot_audio` | 1 = run audio_boot_seq() at BOOT in stock order (SCT reset early -> AT1846S+RDA -> blob late) |
| `g_codec_force_route` | 1 (`audio route 1`) = force g_codec_route, for an A/B without reflashing; 0 = stock (default). */ |
| `g_ctlb_pwr` | 0 = AUTO; 1..5 = FIXED level+1 (Very Low..Turbo). `ctl pwr`; session-only |
| `g_dac1_drive` | DAC1/PA5 is the PB9 switch-mode |
| `g_dash_idle` | after every command so a command that drew its own LCD screen is cleanly replaced. */ |
| `g_dmr_lc_priv` | dmr_drv_tx_key (mode_dmr.inc.c); see dmr_build_lc. */ |
| `g_dmr_modgain` | DMR TX modulator gain (SCT MOD_GAIN field 0x2c, Q16.11/2048=0dB). |
| `g_dmr_modscale` | 256/256 = x1.0 = stock: MOD_GAIN is the raw per-unit cal value stock sends, |
| `g_dmr_patchk` | 1 = check each delivered sub-frame against the known pattern, raw, before decryption (no key needed). */ |
| `g_dmr_pi_alg` | 4 = AES-128, 5 = AES-256 |
| `g_dmr_ptt_walkie` | 1 = `dmr2 rx ... ptt`: listen, transmit while held, listen again |
| `g_dmr_slotgate` | TDMA slot gate, default ON (bench-verified) — `hw slotgate on/off` |
| `g_dmr_txdev` | `rf_tx_dev59` ref). */ |
| `g_dmr_txpat` | and the way back. */ |
| `g_dmr_txrearm` | it), so return to the known-good 7/7 config (txrearm=0 txdelta=0). `hw txrearm 1` to A/B. */ |
| `g_dmr_txtail` | 0 = per-unit cal tail. Non-zero = explicit bench override (another radio's value breaks the VLC). |
| `g_evt_on` | streamed event trace armed (`evt on/off`) |
| `g_fault_w` | write index into g_fault (mod FAULT_RING) — written in devcheck.inc.c |
| `g_font_st` | FONT_UNCHECKED, FONT_LOADING, or fb_check's verdict (FB_OK..) |
| `g_hop_ctr` | frequency-hop counter; reset to 0 when `hop` arms a range (channels.inc.c) |
| `g_hop_mode` | rasters are exact. Frequencies carried in Hz internally; the crypto picks idx in [0,N). */ |
| `g_hpi_delay` | the stock D878 HPI strobe-delay loop: 21 iterations |
| `g_hw_ack_check` | master enable |
| `g_hw_cvg_mode` | 0=off 1=CC 2=CC+CALLSLOT 3=+WORKMODE |
| `g_hw_hdr_n` | is the stock-capture value to re-test on its own. */ |
| `g_hw_pi_reps` | PI copies at call start (stock = 1) |
| `g_hw_sched_pi` | schedule the PI mid-call per superframe |
| `g_iocap_stream` | 1 = drain continuously to the host; the ring stops freezing |
| `g_keydown_max_ms` | nothing lowers it for you. Same wrap-safe clock as the interlock (g_pa_hot_ms). */ |
| `g_km_on` | the driver, not the diagnostic; `keys off` disables |
| `g_micbias_hold` | P1/R51=0 and HOLDS it (re-applied in the idle loop) so an SCT re-apply cannot win, for a clean bench A/B. */ |
| `g_micgate_ovr` | bench `mic gate <hex>`: codec P0/R87 over the setting (0 = off), RAM; MICGATE_NOOVR = none |
| `g_pake_role` | static int parse_hexbuf(const char *h, uint8_t *out, int max); /* defined below */ |
| `g_pll_probe` | sequence, so leaving them on would add ~20 ms to every key. `rf pllprobe 1`. */ |
| `g_pllwd` | PLL-unlock watchdog enabled |
| `g_pllwd_txcal` | watchdog (100 ms, pll_watchdog_tx_tick) re-keys again — stock's own repeat cadence. */ |
| `g_proto` | 0 = human text REPL (default), 1 = framed |
| `g_ptt_busy_ovr` | `ptt busy on/off/default`, RAM only; NONE = the setting |
| `g_ptt_key_tx` | PTT-key-TX. DEFAULT 1=ON (init at boot + stay ready). Safe: PA10 = FRONT-PANEL PTT, active-LOW + internal pull-UP |
| `g_ptt_lockout` | TX safety: 1 after an over ends WITHOUT a release — |
| `g_ptt_rel` | consecutive released PTT polls; EVERY lockout set zeroes it (one stale count of 3 + one |
| `g_ptt_sim_n` | `ptt sim` presses scheduled, 0 = none (a knob reset releases a simulated press) |
| `g_pttp_cc` | DMR colour code (0xFF = keep) |
| `g_pttp_khz` | PTT TX frequency in kHz (0 = keep current) |
| `g_pttp_mode` | MODE_* to enter (0xFF = keep current) |
| `g_pttp_pl` | TX power level 0..4 Very Low..Turbo, txpower.h (0xFF = keep) |
| `g_pttp_secs` | relay-path key-down seconds per press, clamped to MP_PA_INTERLOCK_S. |
| `g_pwm_force` | 0xFFFF = cal-derived duty; else force this CH0CV. `rf pwm` |
| `g_rf_coef` | 1 = D878 (what the radio's own firmware writes), 0 = 868 |
| `g_rf_force_vcocal` | to confirm. */ |
| `g_rftape_hpifilt` | diff of the two rings compares our flood against stock's filtered stream and calls it a difference. */ |
| `g_rftape_mode` | 0 = freeze AT the key (setup) · 1 = start AT the key (voice) |
| `g_rftape_on` | RF tape capture armed — the rf.inc.c hooks return early when 0 |
| `g_rftape_rdfilt` | Same reasoning as F1 on the stock side: filtering is available, but it is an explicit choice. */ |
| `g_rx_nibguard_ovr` | `dmr2 nibguard on/off/default`, RAM only; NONE = the setting |
| `g_rx_order` | already live at boot, as stock has it. Default 1 = test stock order. Toggle: `audio order 0/1`. */ |
| `g_rx_pure` | (PE3 amp, PC4 RX) are kept (stock drives those too, just via other code). Toggle: `audio pure 0/1`. */ |
| `g_rxcap_n` | sub-frames held in the capture ring (0..RXCAP_SF) |
| `g_rxcap_on` | capture mode: 0 off · 1 RX · 2 TX · 3 VOC · 4 HELD |
| `g_sct_clean` | describe an array that no longer exists. */ |
| `g_sct_gap_relay` | 1 = apply the gap ONLY during the voice relay |
| `g_sct_gap_us` | static uint8_t g_sct_in_relay = 0; /* set by the relay loop; cleared before teardown */ |
| `g_sct_modegate` | gate_slot in g_fieldpol survives as the ELIGIBILITY marker (which fields are gated at all). */ |
| `g_sct_nodrain` | around the flash-write send; every other path keeps the drain. */ |
| `g_sct_settle` | master enable for the GATED (digital) lookup; analog is always on |
| `g_sct_verify` | 1 = log SCT reply + flag 0x17 after each send (diag); 0 = silent, byte-identical to prior |
| `g_skipfld_n` | number of SCT field ids in g_skipfld[] that sct_send must DROP |
| `g_sq_state` | 0 = closed (muted), 1 = open: stock's squelch-gate flag |
| `g_sql_lvl` | the working analog RX; raise with `rf sql` for a tighter, stock-like (5) squelch. */ |
| `g_squelch` | Live squelch gate: 1 = on (default), `audio sq off` turns it off for a test. */ |
| `g_talk_permit_ovr` | `ptt permit off/after/every/default`, RAM only; NONE = the setting |
| `g_tape_frozen_by` | the fault code that froze it (0 = not frozen) |
| `g_tape_ftrig` | 1 = wrap + freeze TAPE_FAULT_TAIL bytes after the first E-02xx or unsolicited 17-01 (defined below) |
| `g_tape_on` | static uint32_t g_tape_last = 0; /* DWT stamp of the previous record */ |
| `g_tape_trig` | 1 = armed for the TX arm (`sct tape key`); 2 = for an RX call's carrier (`sct tape rx`); |
| `g_tape_wrap` | 1 = keep the MOST RECENT TAPE_MAX bytes instead of the first |
| `g_tone_later_at` | k_ticks when it is due |
| `g_tone_on` | the key click (`tone off`, menu Beep) — nothing else |
| `g_trim_dac1` | DAC1/PA5 value (per-unit NAND cal +0x00, read in rf_trim_load); driven when g_dac1_drive (default ON). |
| `g_tune_e78` | stock's per-retune RMW clears on 0x3A/0x7A/0x79 |
| `g_tune_idlefirst` | stock puts the chip idle BEFORE the freq write — see rf_tune |
| `g_tune_latchgap` | ms held between rx_on=0 and rx_on=1; stock = 0 (same ms) |
| `g_tx_leadin_ovr` | `hw slotgate hold/gate`, RAM only; NONE = the setting |
| `g_tx_pl` | TX power level 0..4 = VeryLow/Low/Mid/High/Turbo (pwr_stock_pl -> cal) |
| `g_vb_autocap` | `dmr2 vbert autocap 1`: arm the raw capture when tracking is lost mid-over |
| `g_vb_capt_ms` | receiver ms when autocap fired (0 = not fired); `show` prints capt= |
| `g_vlow_apc` | 0 = not measured (Very Low = Low); else this radio's measured value |
| `g_voice_tx_apc` | voice-TX APC override. 0 = the per-unit cal (g_tx_pl), the product value |

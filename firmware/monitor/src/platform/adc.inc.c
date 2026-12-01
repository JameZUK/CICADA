/* MON-TU-GUARD */  /* the include order in main.c is load-bearing; this makes a wrong order a compile error instead of a confusing one. */
#ifndef MON_UNIT_IO
#error "adc.inc.c must be #included AFTER io.inc.c"
#endif
#ifndef MON_UNIT_RF
#error "adc.inc.c must be #included AFTER rf.inc.c"
#endif
#define MON_UNIT_ADC 1
/* adc.inc.c — amalgamation unit (not compiled separately).
 * #included by main.c in sequence so the whole monitor stays one translation unit
 * (preserves static-linkage inlining + exact bit-bang timing). Do not add include guards.
 * Contents: the ADC0 peripheral driver + its telemetry commands (`adc`, `adcsweep`, `batt`), and the
 * battery service.
 *
 * ADC0 is the shared analog-input driver for the whole radio: panel.inc.c reads the volume pot through
 * adc_read_avg(), engine.inc.c does the same for the volume shadow, batt_read_cv() is the battery gauge,
 * and the CSPRNG in crypto_cmds.inc.c (the nonce state, SHA-256 conditioning, SP800-90B health tests)
 * calls adc_sample()/adcs_read() as its entropy source, which is why this unit is included before it.
 *
 * Threads: the battery gauge and volume poll run on the RX service thread; entropy draws run on the
 * caller's thread (a key, a pairing). Every multi-sample sequence holds g_adc.
 *
 * Note: cal_valid()/cal_u8() (battery cal byte) come from rf.inc.c, hence the guard above. */
#define ADC0       0x40012400u
#define ADC_STAT   REG(ADC0+0x00u)
#define ADC_CTL1   REG(ADC0+0x08u)
#define ADC_SAMPT0 REG(ADC0+0x0Cu)
#define ADC_SAMPT1 REG(ADC0+0x10u)
#define ADC_RSQ0   REG(ADC0+0x2Cu)
#define ADC_RSQ2   REG(ADC0+0x34u)
#define ADC_RDATA  REG(ADC0+0x4Cu)

static int      g_adc_ready = 0;
/* One owner per ADC sequence. ADC0 is shared: the entropy draws (nonce at a key, the pairing scalar) sample it
 * free-running on VREFINT, while the service thread's battery gauge and volume poll switch the channel and turn CONT
 * off (adc_read_avg). A poll that preempts a draw leaves it reading stale RDATA or the battery pin, and the RCT/APT
 * health tests then fail it (a refused pairing, a spurious E-0601). Every multi-sample sequence (never a single
 * sample: that protects nothing) holds g_adc; nothing under it takes another lock. */
static k_mutex g_adc;
static void adc_entropy_init(void)
{
    if (g_adc_ready) return;
    RCU_APB2EN |= (1u<<9);               /* ADC0 clock */
    RCU_CFG0   |= (3u<<14);              /* ADCPSC = /8 (~15 MHz; accuracy irrelevant for noise) */
    ADC_RSQ0    = 0;                     /* regular length 1 */
    ADC_RSQ2    = 17;                    /* channel 17 = VREFINT (internal) */
    ADC_SAMPT0  = 0x00FFFFFFu;           /* max sample time (noisier LSBs) */
    ADC_SAMPT1  = 0x00FFFFFFu;
    ADC_CTL1    = (1u<<0)|(1u<<1)|(1u<<23)|(7u<<17)|(1u<<20); /* ADCON|CONT|TSVREN|ETSRC=SW|ETERC */
    dwt_delay_us(2200u);   /* tSTAB: the datasheet needs tSU = 1 us; 2.2 ms is a 2000x margin, kept from the
                            * earlier spin loop's measured length */
    ADC_CTL1   |= (1u<<22);              /* SWRCST -> continuous conversions */
    g_adc_ready = 1;
}
/* The EOC wait is a deadline in time, not a spin count (whose length would be whatever the compiler made it).
 * A conversion is sampling (<= 5.99 us at fADC=40 MHz, GD32F303 datasheet ts) + 12.5 ADC clocks; 1 ms is >100x
 * that at any ADC clock configured here. A missed EOC still returns (stale data), never hangs. */
#define ADC_EOC_WAIT_US 1000u
static uint16_t adc_sample(void)
{
    dwt_on(); uint32_t t0=DWT_CYCCNT;   /* EOC, bounded in time (see ADC_EOC_WAIT_US) */
    while(!(ADC_STAT & (1u<<1)) && !dwt_passed(t0, DWT_US(ADC_EOC_WAIT_US))){}
    return (uint16_t)ADC_RDATA;          /* read clears EOC */
}
/* `adc [ch]` — single conversion of an ADC0 channel (default 12=battery/PC2). Reads
 * volume(ch10/PC0), battery-calibrated(ch11/PC1), battery-raw(ch12/PC2). Restores RSQ2
 * to VREFINT after so the tx_nonce CSPRNG source is unaffected. */
/* Configure the GPIO pin behind an ADC0 channel as analog input (CRL/CRH nibble=0). */
static void adc_pin_analog(uint32_t ch){
    uint32_t base,pin;
    if      (ch<=7){  rcu_gpio_on(0); base=0x40010800u; pin=ch;    }   /* PA0..7  */
    else if (ch<=9){  rcu_gpio_on(1); base=0x40010C00u; pin=ch-8;  }   /* PB0..1  */
    else if (ch<=15){ rcu_gpio_on(2); base=0x40011000u; pin=ch-10; }   /* PC0..5  */
    else return;                                                       /* 16=temp,17=vref */
    volatile uint32_t*cr=(volatile uint32_t*)(base+((pin<8)?0:4));
    uint32_t pm = mon_irq_save();                    /* GPIOC CRL is shared (PC4 RX front end, keypad row PC5) */
    *cr &= ~(0xFu<<((pin&7)*4));
    mon_irq_restore(pm);
}
static uint16_t adcs_read(uint32_t ch){
    k_mutex_lock(&g_adc);
    ADC_RSQ2=ch; uint16_t v=0; for(int i=0;i<8;i++) v=adc_sample();   /* settle channel switch */
    k_mutex_unlock(&g_adc); return v;
}
/* Clean averaged single-shot read of one ADC0 channel, for volume/battery (not the entropy path).
 * The CSPRNG runs ADC0 free-running (CONT) on VREFINT; switching RSQ2 to a high-impedance external
 * channel mid-free-run returns garbage (the volume pot measured as uniform 0..4095 noise with the knob
 * held still). This suspends CONT, does N software-triggered single conversions (discarding the first
 * few to settle the mux after the channel switch), averages, then restores the continuous VREFINT
 * entropy mode. Matches stock, which DMA-scans ch10/11/12 at a fixed sample time and averages 128
 * volume samples. */
static uint16_t adc_read_avg(uint32_t ch, int nsamp){
    if(nsamp < 1) nsamp = 1;
    adc_entropy_init();                     /* ADC0 clocked + g_adc_ready */
    adc_pin_analog(ch);                     /* route the GPIO pin as analog (all channels; no-op 16/17) */
    k_mutex_lock(&g_adc);                   /* the whole CONT-off sequence is one owner's */
    ADC_RSQ0 = 0;                           /* regular sequence length = 1 */
    ADC_RSQ2 = ch;
    if(ch >= 16) ADC_CTL1 |= (1u<<23);      /* TSVREN for internal temp/vref channels */
    ADC_CTL1 &= ~(1u<<1);                   /* CONT=0 -> one conversion per software trigger */
    uint32_t acc=0; int got=0;
    for(int i=0; i < nsamp+4; i++){
        ADC_CTL1 |= (1u<<22);               /* SWRCST: start a single conversion */
        dwt_on(); uint32_t t0=DWT_CYCCNT;   /* wait EOC, bounded in time — see ADC_EOC_WAIT_US */
        while(!(ADC_STAT & (1u<<1)) && !dwt_passed(t0, DWT_US(ADC_EOC_WAIT_US))){}
        uint16_t v = (uint16_t)ADC_RDATA;   /* read clears EOC */
        if(i >= 4){ acc += v; got++; }      /* discard first 4 = settle the S/H after the mux switch */
    }
    ADC_RSQ2 = 17;                          /* restore VREFINT for the CSPRNG */
    ADC_CTL1 |= (1u<<1) | (1u<<22);         /* CONT back on + re-arm continuous conversions */
    k_mutex_unlock(&g_adc);
    return (uint16_t)(got ? acc/got : 0);
}
/* Battery voltage in centivolts (0.01 V), read from ch11/PC1 with the exact stock conversion:
 * cv = raw*1320/4096 + cal[0x11] - 100, where cal[0x11] is this radio's per-unit NAND offset byte (cal blob
 * + 0x11). On one test radio that byte is 0x64 = 100, which exactly cancels the -100 => cv = raw*1320/4096.
 * Not hardcoded: read via cal_u8(). Fallback when the cal page is unreadable = 100 (the common factory value,
 * keeps the clean formula); a 0 offset would read ~1 V low. Measured: ch11 = battery V, ch12 = volume pot,
 * ch10/PC0 = noise/unused. */
#define BATT_ADC_CH 11u
static uint16_t batt_read_cv_n(int nsamp){
    uint16_t raw = adc_read_avg(BATT_ADC_CH, nsamp);
    int off = cal_valid() ? (int)cal_u8(0x11) : 100;                 /* per-unit NAND +0x11 (stock); 100 fallback */
    int cv = (int)((uint32_t)raw * 1320u / 4096u) - 100 + off;
    return (uint16_t)(cv < 0 ? 0 : cv);
}
static uint16_t batt_read_cv(void){ return batt_read_cv_n(12); }
/* The battery service: stock D878's gauge (decisions in batt.h, host-tested). Run from the RX service thread
 * (rtos.inc.c, beside the volume poll: one thread owns the ADC conversions). Each pass >= 100 ms takes one
 * 4-conversion sample; 8 samples average into a reading (stock's 4 x 8); the reading drives the level (with stock's
 * hysteresis, frozen while keyed) and the low-battery latch (< 6.01 V, cleared > 6.09 V).
 * Published for the GUI (R-U2): g_batt_cv / g_batt_level / g_batt_low. 0xFF level = no reading yet.
 * Low-battery alert: on entry, and every BATT_ALERT_MS while it stays low, a "LOW BATTERY" banner + the klaxon
 * (TUNE_LOWBATT). Stock repeats on a 300-tick timer whose rate is not known; 60 s is this firmware's choice.
 * Note: stock also raises PE5 for this; not ported, because this firmware's pin map treats PE5 as the PA enable
 * (safe-checks read it). */
#include "batt.h"
#define BATT_ALERT_MS 60000u
static volatile uint16_t g_batt_cv = 0;   /* (tentatively declared in rf.inc.c for the key-up battery gate) */
static volatile uint8_t  g_batt_level = 0xFFu, g_batt_low = 0;
static uint32_t g_batt_acc, g_batt_last_ms, g_batt_alert_ms, g_batt_alerts;
static uint8_t  g_batt_n;
static void tone_lowbatt(void);       /* tones.inc.c (included later) */
static void batt_service(uint32_t now_ms, int keyed){
    if((uint32_t)(now_ms - g_batt_last_ms) < 100u) return;
    g_batt_last_ms = now_ms;
    g_batt_acc += batt_read_cv_n(4);
    if(++g_batt_n < 8u) return;
    uint16_t cv = (uint16_t)(g_batt_acc / 8u); g_batt_acc = 0; g_batt_n = 0;
    g_batt_cv = cv;
    if(g_batt_level == 0xFFu) g_batt_level = batt_level_init(cv);
    else if(!keyed)           g_batt_level = batt_level_step(g_batt_level, cv);
    uint8_t low = batt_low_step(g_batt_low, cv);
    if(low && (!g_batt_low || (uint32_t)(now_ms - g_batt_alert_ms) >= BATT_ALERT_MS)){
        g_batt_alert_ms = now_ms; g_batt_alerts++;
        ui_notify(UI_WARN, "LOW BATTERY - CHARGE");
        tone_lowbatt();
    }
    g_batt_low = low;
}
static void cmd_batt(int argc, char *argv[]){ (void)argc;(void)argv;
    uint16_t r11 = adc_read_avg(11, 12), r12 = adc_read_avg(12, 12);
    uint16_t cv  = batt_read_cv();
    puts_("battery: "); putdec(cv/100u); putc_('.');
    putc_((char)('0'+(cv/10u)%10u)); putc_((char)('0'+cv%10u)); puts_("V");
    puts_("   (ch11/PC1 batt-raw="); putdec(r11); puts_("  ch12/PC2 vol-raw="); putdec(r12);
    puts_(")\n  formula: raw*1320/4096 + cal[0x11] - 100 cV (stock battery_periodic_sampler); cal[0x11]=");
    putdec(cal_valid()?cal_u8(0x11):100); puts_(cal_valid()?" (from NAND)\n":" (fallback; cal unreadable)\n");
    puts_("  gauge (stock D878): reading="); putdec(g_batt_cv/100u); putc_('.'); putc_((char)('0'+(g_batt_cv/10u)%10u));
    putc_((char)('0'+g_batt_cv%10u)); puts_("V level=");
    if(g_batt_level == 0xFFu) puts_("? (no reading yet)"); else { putdec(g_batt_level); puts_("/3"); }
    puts_(g_batt_low ? "  LOW BATTERY" : ""); puts_("  alerts="); putdec(g_batt_alerts);
    puts_("\n  thresholds 6.45/6.85/7.45 V (+0.10 V to rise), low < 6.01 V, cleared > 6.09 V\n");
}
/* `adcsweep` — internal voltmeter on the RF rail. Reads every ADC0 channel with the RF
 * enables (PA8+PC6) low then high; a channel whose value jumps is tied to the RF/AVDD rail,
 * which shows in software whether the rail actually rises. No external meter needed.
 * It is also a recovery step (`adcsweep ; rf full`) run on a live radio, so it must leave the radio consistent:
 *  1. the rail cut is an SCT + AT1846S reset (PA8/PC6 low 120 ms), so it does rf_poweron's bookkeeping:
 *     sct_new_lifetime() (otherwise the engine goes on believing a loaded, armed SCT: g_sct_gen unchanged, mode
 *     shadow valid, the per-call tail free to send into a boot loader), g_rf_ready and g_vco_cal_khz;
 *  2. owned pins (pin_ctl_owned, mon.h) are skipped and printed as such, and GPIOA/B/C CRL are restored on exit:
 *     PA4 (DAC0 APC), PA6/PA7 (varactor PWM, audio), PC3 (power hold) and PC4 (RX front end) must not be left
 *     as analog inputs. */
static int adc_ch_pin(uint32_t ch, int *port, int *pin){
    if(ch<=7){ *port=0; *pin=(int)ch; return 1; }
    if(ch<=9){ *port=1; *pin=(int)ch-8; return 1; }
    if(ch<=15){ *port=2; *pin=(int)ch-10; return 1; }
    return 0;                                            /* 16 = temp, 17 = vref: internal */
}
static void cmd_adcsweep(int argc, char *argv[]){ (void)argc;(void)argv;
    adc_entropy_init();
    uint32_t crl_a = REG(0x40010800u), crl_b = REG(0x40010C00u), crl_c = REG(0x40011000u);   /* restored below */
    uint8_t own[18];
    for(uint32_t ch=0;ch<=17;ch++){ int po, pi; own[ch] = (uint8_t)(adc_ch_pin(ch,&po,&pi) && pin_no_reconfig(po,pi));   /* owned + cached-set-up pins (GPS UART, keypad row) */
                                    if(ch<=15 && !own[ch]) adc_pin_analog(ch); }
    rf_cfg_out(0,8); rf_cfg_out(2,6);                    /* PA8,PC6 = outputs */
    g_vco_cal_khz = 0u;                                  /* the chips are about to lose power (= rf_poweron) */
    pin_rf_power(0);                                     /* RF OFF: PA8,PC6 LOW */
    sct_new_lifetime("adcsweep rail cycle");
    rf_msdelay(120);
    uint16_t off[18]; for(uint32_t ch=0;ch<=17;ch++) off[ch]=adcs_read(ch);
    pin_rf_power(1);                                     /* RF ON: PA8,PC6 HIGH */
    rf_msdelay(120);
    g_rf_ready = 0;                                      /* force the bus to re-init (= rf_poweron) */
    uint16_t on[18];  for(uint32_t ch=0;ch<=17;ch++) on[ch]=adcs_read(ch);
    /* restore every pin this sweep re-moded (CRL holds pins 0..7 = every ADC pin; PA8/PC6 live in CRH/CRL
     * and were outputs before — rf_cfg_out left them so) */
    REG(0x40010800u) = crl_a; REG(0x40010C00u) = crl_b; REG(0x40011000u) = crl_c;
    puts_("ch  off   on   delta\n");
    for(uint32_t ch=0;ch<=17;ch++){
        int dv=(int)on[ch]-(int)off[ch];
        puts_(ch<10?" ":""); putdec(ch); puts_("  ");
        if(own[ch]){ puts_("(owned pin — not re-moded, not read)\n"); continue; }
        putdec(off[ch]); puts_("  "); putdec(on[ch]); puts_("  ");
        if(dv<0){ puts_("-"); dv=-dv; } putdec(dv);
        if(dv>40) puts_("   <== RAIL-SENSE?");
        puts_("\n");
    }
    ADC_RSQ2=17;                                         /* restore VREFINT */
}
static void cmd_adc(int argc, char *argv[])
{
    adc_entropy_init();                                  /* ADC0 clocked + continuous on */
    if (argc>1 && streq(argv[1],"temp")){                /* GD32 internal die-temp sensor (ch16) + Vrefint (ch17) */
        ADC_CTL1 |= (1u<<23);                            /* TSVREN: enable temp + Vrefint channels */
        rf_msdelay(1);
        uint16_t vt=adcs_read(16), vr=adcs_read(17);
        uint32_t vdda = vr ? (1200u*4095u/vr) : 3300u;   /* Vdda(mV) via Vrefint(~1.2V) */
        uint32_t vs   = (uint32_t)vt*vdda/4095u;         /* Vsense(mV) */
        int t = ((int)1450 - (int)vs)*10/41 + 25;        /* GD32F303: ~(V25 1.45V - Vs)/4.1mV + 25C */
        puts_("MCU die temp ~ "); if(t<0){putc_('-');t=-t;} putdec((uint32_t)t);
        puts_(" C  (Vsense="); putdec(vs); puts_("mV Vdda="); putdec(vdda);
        puts_("mV) -- internal sensor, approx; NOT the PA\n");
        ADC_RSQ2=17; return;
    }
    if (argc>2 && streq(argv[1],"avg")){                 /* `adc avg <ch>`: clean single-shot averaged read */
        int ok=1; uint32_t ach=parse_num(argv[2],&ok); if(!ok){ puts_("bad channel\n"); return; }
        /* Refused, not reconfigured: adc_pin_analog() makes the pin behind any channel analog, so `adc avg d` (ch13)
         * would put PC3, the power hold, into analog (the regulator can drop), and ch6/7 would take the PA6 varactor PWM
         * and the PA7 audio gate. A channel above 17 or a pin this firmware owns or reads is refused. */
        { int po, pi;
#ifndef ADC_FAULT_AVG_ANY_PIN     /* fault injection (R-C3): any channel's pin is re-moded */
          /* pin_probe_drive_forbidden, not pin_no_reconfig: analog mode is permanent until reboot, and PA0 (the power-knob
           * detent: analog reads 0 = ON, so the knob could neither power down nor abort a keyed TX) and PB0 (the LCD
           * backlight output) are not in the owned list */
          if(ach > 17u || (adc_ch_pin(ach, &po, &pi) && (pin_probe_drive_forbidden(po, pi) || (po == 1 && pi == 0)))){
              puts_("adc avg: REFUSED — channel 0..11 (hex), and not one whose pin this firmware owns or reads (power key PA0, backlight PB0)\n"); return; }
#else
          (void)po; (void)pi;
#endif
        }
        uint16_t v=adc_read_avg(ach,24);
        puts_("ADC0 ch"); putdec(ach); puts_(" (avg24) = "); putdec(v); puts_(" (0x"); puthex(v,4); puts_(")");
        puts_(ach==12?"  VOLUME/PC2\n":ach==11?"  battery-V/PC1\n":ach==10?"  (noise/unused)/PC0\n":"\n");
        return;
    }
    int o=1; uint32_t ch = argc>1 ? parse_num(argv[1],&o) : 12u;
    /* a bad token / a channel past 17 is refused (it would write ADC_RSQ2 with whatever parsed) */
    if(!o || ch > 17u){ puts_("adc: REFUSED — channel 0..11 (hex; 0b = 11 = battery PC1, 0c = 12 = volume PC2), `adc avg <ch>`, `adc temp`\n"); return; }
    if (ch>=10 && ch<=12) gpio_cfg(2, ch-10, 0u);        /* PC0/PC1/PC2 -> analog input (gpio_cfg: the CR RMW masked, skip-if-unchanged) */
    k_mutex_lock(&g_adc);                                /* one owner per sequence */
    ADC_RSQ2 = ch;
    uint16_t v=0; for(int i=0;i<4;i++) v=adc_sample();   /* let the channel switch settle */
    ADC_RSQ2 = 17;                                       /* restore VREFINT for the CSPRNG */
    k_mutex_unlock(&g_adc);
    puts_("ADC0 ch"); putdec(ch); puts_(" = "); putdec(v); puts_(" (0x"); puthex(v,4); puts_(")");
    puts_(ch==12?"  VOLUME/PC2\n":ch==11?"  battery-V/PC1\n":ch==10?"  (noise/unused)/PC0\n":"\n");
}

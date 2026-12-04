/* voice_cmds.inc.c — the `voice` command-dispatch surface: `voice keyup | kcv | rng | health | enc on|off | txapc |
 * modgain | modscale | txdev | calinit`, plus the answers for retired words.
 *
 * main.c #includes this immediately after voice.inc.c, so every static global/function defined earlier in the TU
 * is in scope here. Nothing above calls these dispatchers, so no forward declarations are needed. Edit a
 * `voice ...` subcommand here; edit the engine in voice.inc.c.
 *
 * Runs on the console thread. The entropy commands hold g_adc while sampling, so their counts are bounded (a
 * long loop would block gen_tx_nonce for every other thread until the watchdog resets the radio). */

/* RXA_NEVC was the event-histogram size of the retired `voice dmr rxactive` probe; nothing uses it. */
#define RXA_NEVC 256


/* `voice` handler: the AES voice session (keyup, enc), the entropy source (rng, health) and the DMR modulator
 * settings (txapc, modgain, modscale, txdev, calinit). */

static void enc_set_operator(uint8_t enc);   /* call_wire.inc.c (later): the one operator encryption setter */
/* the four retired v1 voice commands share one explanation (~740 B smaller than four copies) */
static const char VOICE_V1_RETIRED[] = ": RETIRED — it used the v1 frame cipher (g_vses), which no v3 receiver decodes. v3: `make -C crypto-core` (KATs), `dmr2 tx enc` (on air).\n";
static void cmd_voice(int argc, char *argv[])
{
    char *s = argc>1 ? argv[1] : "status";
    if (streq(s,"keyup")){
        int o=1; uint32_t nonce = argc>2 ? parse_num(argv[2],&o) : gen_tx_nonce();  /* CSPRNG default */
        if(!o){ puts_("voice keyup: REFUSED — nonce is HEX\n"); return; }   /* a bad token would key a 0 nonce */
        g_voice_key_slot = voice_key_slot(rtc_read());   /* same capture as voice_keyup_fresh */
        voice_keyup(nonce);
        puts_("voice keyed: slot="); putdec((uint32_t)g_voice_key_slot);
        puts_(" tx_nonce="); puthex32(nonce); puts_(argc>2?" (fixed)\n":" (ADC-CSPRNG)\n");
    } else if (streq(s,"kcv")){
        /* `voice kcv <slot> [iv0] [sender]` — the check value of the voice key an over (slot, IV_0) is keyed with: the
         * N-radio nets' keystream probe (bench recipe ksprobe). Derived by aesfh_voice_tx_start_v3 — the call voice_keyup
         * makes on every key-down — under this channel's key (ckey()), for this radio's LC source (dmr_lc_src(), the
         * sender voice_keyup keys every over for) or the sender given. Prints 3 bytes of a fixed label encrypted under
         * superframe 0's K_tx: equal keys give equal values, and the label is no CTR counter block, so no keystream is
         * shown. Into a LOCAL TX state, wiped: keys nothing, leaves the real one (g_vtx) alone. */
        int o = 1;
        const uint32_t slot = argc>2 ? parse_dec(argv[2], MP_DEC_BAD) : MP_DEC_BAD;
        const uint32_t iv0  = argc>3 ? parse_num(argv[3], &o) : 0u;
        const uint32_t snd  = argc>4 ? parse_dec(argv[4], MP_DEC_BAD) : dmr_lc_src();
        if(slot == MP_DEC_BAD || !o || snd == MP_DEC_BAD){ puts_("usage: voice kcv <slot DEC> [iv0 HEX] [sender DEC]\n"); return; }
        static const uint8_t KCV_LBL[17] = "CICADA KCV v2 sf";       /* 16 bytes used */
        aesfh_voice_tx vt; uint8_t blk[16];
        if(aesfh_voice_tx_start_v3(&vt, ckey(), slot, iv0, snd) != 0){
            aesfh_wipe(&vt, sizeof vt);
            puts_("voice kcv: REFUSED — sender 0 or above 24 bits\n"); return; }
        aes256_encrypt_block(&vt.ses.enc, KCV_LBL, blk);
        puts_("voice kcv: slot="); putdec(slot); puts_(" iv0="); puthex32(iv0); puts_(" sender="); putdec(snd);
        puts_(" kcv="); puthex(((uint32_t)blk[0] << 16) | ((uint32_t)blk[1] << 8) | blk[2], 6); putc_('\n');
        aesfh_wipe(&vt, sizeof vt); aesfh_wipe(blk, sizeof blk);
    } else if (streq(s,"rng")){
        int o=1; uint32_t cnt = argc>2 ? parse_num(argv[2],&o) : 4u;
        /* bounded: `voice rng ffffffff` would loop for hours with no abort until the IWDG reset the radio */
        if(!o || cnt == 0u || cnt > 0x100u){ puts_("voice rng: REFUSED — count is HEX, 1..100\n"); return; }
        puts_("tx_nonce CSPRNG (ADC VREFINT noise + DWT/RTC, SHA-256 conditioned):\n");
        for (uint32_t i=0;i<cnt;i++){ puts_("  "); puthex32(gen_tx_nonce()); putc_('\n'); }
        puts_("  source: "); puts_(g_entropy_ok?"OK\n":"DEGRADED (see `voice health`)\n");
    } else if (streq(s,"health")){
        int o=1; uint32_t n = argc>2 ? parse_num(argv[2],&o) : 1024u;
        /* bounded: the loop holds g_adc (inside the REPL's g_bus) with no kick or abort, so a large n would block
         * gen_tx_nonce for every other thread until the IWDG reset the radio */
        if(!o || n == 0u || n > 0x10000u){ puts_("voice health: REFUSED — samples is HEX, 1..10000\n"); return; }
        adc_entropy_init(); entropy_draw_begin();        /* this run's verdict, not the boot's history */
        k_mutex_lock(&g_adc);   /* one owner per ADC sequence */
        for (uint32_t i=0;i<n;i++){ uint16_t v=adc_sample(); health_sample((uint8_t)(v^(v>>8))); }
        k_mutex_unlock(&g_adc);
        puts_("entropy health-tests ("); putdec(n); puts_(" samples): ");
        puts_(g_entropy_ok?"OK\n":"DEGRADED\n");
        puts_("  RCT max-run "); putdec(g_rct_max); puts_(" / cutoff "); putdec(RCT_CUTOFF);
        puts_("   APT max "); putdec(g_apt_max); puts_(" / cutoff "); putdec(APT_CUTOFF);
        puts_("   total fails "); putdec(g_health_fails); putc_('\n');
    } else if (streq(s,"test")){
        /* retired: an in-RAM KAT of the v1 frame cipher, which no air path uses. The v3 cipher's KATs are
         * crypto-core's (`make -C crypto-core`). */
        { puts_("voice test"); puts_(VOICE_V1_RETIRED); }
    } else if (streq(s,"enc") && argc>2){
        if(streq(argv[2],"on")){
            /* Arm the strong-encryption voice mode: derive a fresh session from the shared seed
             * (g_hseed, set by `pair`) + the current hop slot + a CSPRNG nonce, and flag g_enc_on so
             * the TX path encrypts AMBE frames and the status display shows ENC=ON. */
            { uint8_t any = 0; for(int i = 0; i < 32; i++) any |= g_hseed[i];      /* all 32 bytes */
              if(!any) puts_("  (warning: seed is all-zero — overs will be REFUSED until you `pair` or `hop seed`)\n"); }
            voice_keyup(gen_tx_nonce());
            enc_set_operator(1u);   /* the one setter (call nesting). Most recent change wins: the walkie-default
                               * shadow moves in lockstep with the live flag, so `voice enc on` cannot print
                               * "ARMED" while a front-panel key would TX in the clear (check_enc_shadows.py). */
            /* The DMR encrypted-call signalling is implied by `voice enc on`, not separate knobs a harness must
             * remember. alg/keyid stay configurable via `hw pi`. `voice enc off` restores plain-call signalling. */
            g_dmr_lc_priv = 1;   /* the PI follows g_enc_on */
            puts_("AES voice-encryption mode ARMED: seed+slot session, nonce=0x"); puthex((g_tx_nonce>>16)&0xFFFF,4); puthex(g_tx_nonce&0xFFFF,4);
            puts_(" slot="); putdec((uint32_t)g_voice_key_slot);
            puts_("\n  DMR signalling: PI on, LC privacy on, in-band MI on (implied by enc)\n");
            puts_("  (voice <mode> tx will encrypt; `voice enc off` to clear)\n");
        } else if(streq(argv[2],"off")){
            enc_set_operator(0u);   /* the one setter; most recent change wins: walkie default follows the live flag */
            g_dmr_lc_priv = 0;   /* back to plain-call signalling */
            puts_("AES voice-encryption mode OFF (clear voice; DMR signalling back to plain)\n");
        } else {
            /* `voice enc <hex9>` is retired: it printed the v1 frame cipher of a frame. */
            { puts_("voice enc <hex9>"); puts_(VOICE_V1_RETIRED); }
        }
    } else if (streq(s,"txapc")){                            /* voice-TX APC override, hard-capped at the per-unit Turbo cal.
        * `voice txapc <hex>` sets the voice-TX APC (0 = use the per-unit cal @ g_tx_pl, Low by default). Any value
        * above the Turbo cal (cal_apc(khz, PL3), ~129 on one unit) is capped at Turbo, so the PA cannot be driven
        * above the radio's calibrated max. `rf pwr vlow..turbo` selects the level (txpower.h). */
        if(argc>2){ int o=1; uint32_t v=parse_num(argv[2],&o);
            if(o && v > 0xFFu){ puts_("voice txapc: bad APC (hex 0..FF)\n"); return; }   /* refused, not truncated: hex `130` would become 0x30 */
            if(o){
            uint8_t cap = rf_apc_turbo_cap(g_cur_khz);
            if(v > cap){ v = cap; puts_("CAPPED at Turbo cal = 0x"); puthex(cap,2); puts_("\n"); }
            g_voice_tx_apc=(uint8_t)v;
        }}
        puts_("voice TX APC override = 0x"); puthex(g_voice_tx_apc,2);
        puts_(g_voice_tx_apc?" (forced, max Turbo)\n":" (0 = per-unit cal @ g_tx_pl, Low default)\n");
        puts_("  Turbo cal cap = 0x"); puthex(rf_apc_turbo_cap(g_cur_khz),2); puts_(" (the hard ceiling)\n");
    }  else if (streq(s,"modgain")){
        if(argc>2){ if(streq(argv[2],"cal")) g_dmr_modgain=0xFFFFu;
                    else { int o=1; uint32_t v=parse_num(argv[2],&o);   /* 0xFFFF is `cal`, not a value */
                           if(!o || v >= 0xFFFFu){ puts_("voice modgain: bad value (hex 0..FFFE, or cal)\n"); return; }
                           g_dmr_modgain=(uint16_t)v; } }
        uint32_t sc=(g_cur_khz>=200000u)?0x80u:0xC0u;
        puts_("DMR MOD_GAIN = ");
        if(g_dmr_modgain==0xFFFFu){ puts_("cal 0x");
            puthex(cal_valid()?((cal_u8(sc+0x10u)<<8)|cal_u8(sc+0x11u)):0,4);
            puts_(" * "); putdec(g_dmr_modscale); puts_("/256 -> WIRE 0x"); puthex(dmr_modgain_wire(g_cur_khz),4);
            puts_(" (per-unit cal * structural K; works on any radio)"); }
        else { puts_("0x"); puthex(g_dmr_modgain,4); puts_(" (override)"); }
        puts_("  (SCT field 0x2c; `voice modgain cal` for per-unit; applied on next `voice dmr tx`)\n");
    } else if (streq(s,"modscale")){
        /* decimal, as it is printed (x/256): parse_num would read `256` as 0x256 = 598 = x2.34 MOD_GAIN */
        if(argc>2){ uint32_t v=parse_dec(argv[2],MP_DEC_BAD);   /* a bad token is refused, not ignored */
            if(v==MP_DEC_BAD || v==0u || v>=4096u){ puts_("voice modscale: bad scale (decimal 1..4095, x/256) — unchanged\n"); return; }
            g_dmr_modscale=(uint16_t)v; }
        puts_("DMR MOD_GAIN structural scale = "); putdec(g_dmr_modscale);
        puts_("/256 = "); putdec(g_dmr_modscale*100u/256u); puts_("% (cal*K; 602=2.35x, matched to stock's +-2900 on two test radios)\n");
        puts_("  cal 0x0dac * "); putdec(g_dmr_modscale); puts_("/256 -> 0x"); puthex(dmr_modgain_wire(g_cur_khz),4); putc_('\n');
    /* No longer settings (one correct position each, R-S4): `voice stockkey` (the 0x0A double RMW and the 0x1F re-write
     * after tx_on are unconditional in rf_tx_carrier), `voice keytime` (PE3/PE4 drop after the ramp), `voice pa7` (PA7
     * low for TX, as stock), `voice probe`, `voice vcokick` (stock writes no 0x27=0x8446 at a key; see the tx_on site in
     * rf.inc.c) and `voice devlatch` (stock's 0x59 load-then-zero is unconditional). Such a word falls through to the
     * status line. A/B a behaviour with git, not with a runtime flag. */
    } else if (streq(s,"txdev")){
        if(argc>2){ int o=1;
            if(streq(argv[2],"cal")) g_dmr_txdev=0xFFFFu;
            else { uint32_t v=parse_num(argv[2],&o);   /* 0xFFFF is `cal`, not a value */
                   if(!o || v >= 0xFFFFu){ puts_("voice txdev: bad value (hex 0..FFFE, or cal)\n"); return; }
                   g_dmr_txdev=(uint16_t)v; } }
        puts_("DMR TXDEV reg0x59 = ");
        if(g_dmr_txdev==0xFFFFu) puts_("cal (rf_tx_dev59 = analog dev, over-deviates DMR)");
        else if(g_dmr_txdev==0) puts_("0 (STOCK DIGITAL — FM-dev path muted, 4FSK via 2-pt-mod)");
        else { puts_("0x"); puthex(g_dmr_txdev,4); puts_(" (override)"); }
        puts_("  (AT1846S reg0x59; next `voice dmr tx`. 0=stock-digital, cal=old-analog-ref)\n");
    } 



 









  else if (streq(s,"calinit")){                       /* verify the DMR init reads per-unit cal: literal-vs-NAND */
        if(!cal_valid()){ puts_("cal INVALID — DMR init falls back to g_dmr_canon literals\n"); return; }
        uint32_t sc=(g_cur_khz>=200000u)?0x80u:0xC0u;
        puts_("DMR init per-unit cal (hardcoded-literal -> NAND read; MUST match on the radio the literals came from):\n");
        puts_("  MOD_GAIN(0x2c)   0x0dac -> 0x"); puthex((cal_u8(sc+0x10u)<<8)|cal_u8(sc+0x11u),4); putc_('\n');
        puts_("  DIGI_SPK(0x69)   0x0546 -> 0x"); puthex((cal_u8(0x99u)<<8)|cal_u8(0x9Au),4); putc_('\n');
        puts_("  DIGI_MIC(0x68)   0x07d0 -> 0x"); puthex((cal_u8(0x9Bu)<<8)|cal_u8(0x9Cu),4); putc_('\n');
        puts_("  field 0x39 fixed 08000800.. -> "); for(int i=0;i<6;i++) puthex(cal_u8(sc+(uint32_t)i),2);
        puts_(".. word(var"); putdec(g_dmr_modcal_var); puts_(")=0x");
        { uint32_t vo=sc+10u+2u*(uint32_t)(g_dmr_modcal_var%3); puthex((cal_u8(vo)<<8)|cal_u8(vo+1u),4); } putc_('\n');
        puts_("  (struct "); puts_(modcal_struct_base(g_cur_khz)==0x80u?"C/UHF":"D/VHF"); puts_("; all read from THIS radio's NAND)\n");
        puts_("  field 0x39 (ALL modes): ");
        { uint8_t ab[13]; if(dmr_modcal_fill(g_cur_khz, ab)){ for(int i=0;i<13;i++) puthex(ab[i],2); }
          else puts_("(cal invalid/erased -> keeps the table literal)"); }
        puts_("\n");
    } else if (streq(s,"send")){
        /* retired: it handed the SCT a v1-ciphered frame over codec-bypass */
        { puts_("voice send"); puts_(VOICE_V1_RETIRED); }
    } else if (streq(s,"mac")){
        /* retired: a v1 per-superframe MAC in an MFID LC no receiver parses */
        { puts_("voice mac"); puts_(VOICE_V1_RETIRED); }
    } else if (streq(s,"dmr") || streq(s,"dpmr")) {
        /* `voice dmr` / `voice dpmr` are retired: dmr2/dmrtx are the only DMR interface (`ber` -> `dmr2 ber`,
         * `txtail` -> `dmr2 txtail`, `stop` -> `dmr2 stop`, tx/rx -> `dmr2 tx`/`dmr2 rx`). dPMR is out of scope.
         * This branch answers instead of falling through to "? unknown", so an old script is told where the
         * command went rather than a bare error. */
        puts_("`voice dmr` / `voice dpmr` are RETIRED — use `dmr2`.\n"
              "  tx/rx -> dmr2 tx | dmr2 rx [plain|enc|ptt]     stop -> dmr2 stop\n"
              "  ber   -> dmr2 ber [dbg] [secs]                 txtail -> dmr2 txtail [hex]\n"
              "  dPMR is not part of this firmware.\n");
    } else {
        puts_("voice "); puts_(g_voice_keyed?"KEYED":"idle");
        puts_("  slot="); putdec((uint32_t)g_voice_key_slot); puts_(" nonce="); puthex32(g_tx_nonce);
        puts_(" frame="); putdec(g_voice_fidx);
        puts_("\n  voice keyup [nonce] | kcv <slot> [iv0] [sender] | rng [n] | health [n] | enc on|off\n");
    }
}


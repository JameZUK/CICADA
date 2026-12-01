/* MON-TU-GUARD */  /* the include order in main.c is load-bearing; this makes a wrong order a compile error instead of a confusing one. */
#ifndef MON_UNIT_IO
#error "crypto_cmds.inc.c must be #included AFTER io.inc.c"
#endif
#ifndef MON_UNIT_RF
#error "crypto_cmds.inc.c must be #included AFTER rf.inc.c"
#endif
#ifndef MON_UNIT_RTC_HOP
#error "crypto_cmds.inc.c must be #included AFTER rtc_hop.inc.c"
#endif
#ifndef MON_UNIT_SCT
#error "crypto_cmds.inc.c must be #included AFTER sct.inc.c"
#endif
#ifndef MON_UNIT_ADC
#error "crypto_cmds.inc.c must be #included AFTER adc.inc.c"
#endif
#define MON_UNIT_CRYPTO_CMDS 1
/* crypto_cmds.inc.c — amalgamation unit (not compiled separately).
 * #included by main.c in sequence so the whole monitor stays one translation unit
 * (preserves static-linkage inlining + exact bit-bang timing). Do not add include guards.
 * Contents: the tx_nonce CSPRNG (conditions ADC noise from adc.inc.c) + SP800-90B health tests,
 *           and the console side of pairing (`pair`: SPAKE2 passphrase, X25519 public key, and the
 *           entry points of the over-the-air flow in pair_wire.inc.c). The ADC0 driver itself is
 *           adc.inc.c: it is the shared analog-input driver (volume pot, battery), not a crypto part.
 *
 * Interfaces: gen_tx_nonce() (one per key-down), the pairing scalar draw, pair_loaded() (installs a root).
 * Threads: draws run on the caller's thread and hold g_adc while sampling; `pair` runs on the console
 * thread. Secrets (scalars, roots, the pool's input) are wiped with aesfh_wipe as soon as they are spent.
 */
/* ===================== tx_nonce CSPRNG (ADC noise) ==========================
 * A per-PTT nonce MUST be unpredictable — a repeated (seed,slot,tx_nonce) reuses the
 * CTR keystream. Source: ADC LSB noise on the internal VREFINT channel (no pin needed),
 * folded with DWT cycle jitter + RTC + a counter (non-repetition backstop) and
 * conditioned through SHA-256 (raw LSBs are biased; never use them directly). A rolling
 * pool chains forward so output is uniform even if the ADC is dead.
 * Note: practical entropy for a hobby HT, not a certified TRNG. */
/* DWT_DEMCR / DWT_CTRL / DWT_CYCCNT (+ DEMCR_TRCENA, DWT_CYCCNTENA) are defined once in mon.h. */
static uint32_t g_nonce_ctr = 0;
static uint8_t  g_ent_pool[32];          /* rolling conditioned pool */


/* ---- SP800-90B-style continuous health tests on the RAW sample byte stream ----
 * RCT (Repetition Count) catches a stuck source; APT (Adaptive Proportion) catches a
 * degraded one. On failure the source is flagged DEGRADED but a nonce is still emitted: the
 * counter+pool backstop guarantees non-repetition, so it is a health alarm, not a DoS.
 * Cutoffs are conservative "is the noise alive" thresholds, not entropy certification. */
#define RCT_CUTOFF  32u          /* 32 identical bytes in a row -> stuck */
#define APT_WINDOW  256u
#define APT_CUTOFF  230u         /* one value >230/256 (~90%) -> near-stuck */

static uint8_t  g_rct_prev=0; static uint32_t g_rct_run=0, g_rct_max=0;
static uint8_t  g_apt_ref=0;  static uint32_t g_apt_cnt=0, g_apt_pos=0, g_apt_max=0;
static uint32_t g_health_fails=0;
static int      g_entropy_ok=1;   /* the health of the last draw (reset per draw); g_health_fails is the history */

/* start a draw's verdict: g_entropy_ok reports this draw (g_health_fails keeps the history). */
static void entropy_draw_begin(void){ g_entropy_ok = 1; }
static void health_sample(uint8_t s)
{
    /* RCT */
    if (g_rct_run && s==g_rct_prev) g_rct_run++; else { g_rct_prev=s; g_rct_run=1; }
    if (g_rct_run>g_rct_max) g_rct_max=g_rct_run;
    if (g_rct_run>=RCT_CUTOFF){ g_health_fails++; g_entropy_ok=0; }
    /* APT */
    if (g_apt_pos==0){ g_apt_ref=s; g_apt_cnt=1; } else if (s==g_apt_ref) g_apt_cnt++;
    if (++g_apt_pos>=APT_WINDOW){
        if (g_apt_cnt>g_apt_max) g_apt_max=g_apt_cnt;
        if (g_apt_cnt>=APT_CUTOFF){ g_health_fails++; g_entropy_ok=0; }
        g_apt_pos=0;
    }
}
/* The pool is never the output. If the pool kept the secret it had just produced, then after `pair auto|join` wiped
 * g_pake the pool would still hold the SPAKE2 scalar x, and with x and the public element T a RAM read brute-forces the
 * 6-digit code offline. So the conditioned hash h is split under two domain tags (the next pool = SHA-256(
 * "aesfh/ent/pool" | h), the draw = SHA-256("aesfh/ent/out" | h)) so neither reveals the other, and h (and the raw
 * buffer) are wiped. One function, both draws (noncecheck rule 5: g_ent_pool is written nowhere else). */
static void ent_split(uint8_t h[32], uint8_t out[32])
{
    static const char P[] = "aesfh/ent/pool", O[] = "aesfh/ent/out";
    sha256_ctx c;
#ifndef ENT_FAULT_POOL_IS_OUTPUT          /* fault injection (R-C3): the pool keeps the secret; noncecheck must fail */
    sha256_init(&c); sha256_update(&c, (const uint8_t*)P, sizeof P - 1u); sha256_update(&c, h, 32); sha256_final(&c, g_ent_pool);
#endif
    sha256_init(&c); sha256_update(&c, (const uint8_t*)O, sizeof O - 1u); sha256_update(&c, h, 32); sha256_final(&c, out);
    aesfh_wipe(h, 32); aesfh_wipe(&c, sizeof c);
}
static uint32_t gen_tx_nonce(void)
{
    entropy_draw_begin();      /* per draw: a verdict latched since boot would make one transient trip log
                                * E_ENTROPY_WEAK on every later key until reboot */
    adc_entropy_init();
    DWT_DEMCR |= DEMCR_TRCENA; DWT_CTRL |= DWT_CYCCNTENA;   /* cycle counter for timing jitter */
    uint8_t buf[96]; int n=0;
    k_mutex_lock(&g_adc);                        /* no poll switches the ADC channel under the draw */
    for (int i=0;i<32;i++){
        uint16_t s = adc_sample();
        uint8_t  b = (uint8_t)(s ^ (s>>8));      /* fold the noisy LSBs */
        health_sample(b);                        /* continuous RCT + APT on the raw stream */
        buf[n++] = b;
        buf[n++] = (uint8_t)DWT_CYCCNT;          /* sample-to-sample timing jitter */
    }
    k_mutex_unlock(&g_adc);
    uint32_t t = g_rtc_clk ? rtc_read() : g_heartbeat;
    buf[n++]=(uint8_t)t; buf[n++]=(uint8_t)(t>>8); buf[n++]=(uint8_t)(t>>16); buf[n++]=(uint8_t)(t>>24);
    buf[n++]=(uint8_t)g_nonce_ctr; buf[n++]=(uint8_t)(g_nonce_ctr>>8);
    buf[n++]=(uint8_t)(g_nonce_ctr>>16); buf[n++]=(uint8_t)(g_nonce_ctr>>24);
    g_nonce_ctr++;
    uint8_t h[32];
    sha256_ctx c; sha256_init(&c);
    sha256_update(&c, g_ent_pool, 32);           /* chain the previous pool */
    sha256_update(&c, buf, n);
    sha256_final(&c, h);
    aesfh_wipe(buf, sizeof buf); aesfh_wipe(&c, sizeof c);   /* the ctx holds the pool + the samples */
    { uint8_t o[32]; uint32_t r;
      ent_split(h, o);                           /* stir forward under its own domain */
      r = ((uint32_t)o[0]<<24)|((uint32_t)o[1]<<16)|((uint32_t)o[2]<<8)|o[3];
      aesfh_wipe(o, sizeof o); aesfh_wipe(h, sizeof h);    /* h determines the next pool (ent_split) */
      return r; }
}
/* 32-byte CSPRNG scalar for pairing — same ADC-noise + SHA-256 conditioning as the nonce.
 * Returns 1 when this draw passed the health tests, 0 (fault E-0601 recorded) when it did not. A
 * pairing key is the root of every later voice key and hop: callers refuse on 0, never use the scalar. */
static int gen_scalar32(uint8_t out[32]){
    entropy_draw_begin();
    adc_entropy_init(); DWT_DEMCR |= DEMCR_TRCENA; DWT_CTRL |= DWT_CYCCNTENA;
    uint8_t buf[112]; int n=0;
    k_mutex_lock(&g_adc);   /* one owner per ADC sequence */
    for(int i=0;i<48;i++){ uint16_t s=adc_sample(); uint8_t b=(uint8_t)(s^(s>>8)); health_sample(b);
        buf[n++]=b; buf[n++]=(uint8_t)DWT_CYCCNT; }
    k_mutex_unlock(&g_adc);
    uint32_t t=g_rtc_clk?rtc_read():g_heartbeat;
    buf[n++]=(uint8_t)t;buf[n++]=(uint8_t)(t>>8);buf[n++]=(uint8_t)(t>>16);buf[n++]=(uint8_t)(t>>24);
    buf[n++]=(uint8_t)g_nonce_ctr; g_nonce_ctr++;
    uint8_t h[32];
    sha256_ctx c; sha256_init(&c); sha256_update(&c,g_ent_pool,32); sha256_update(&c,buf,(size_t)n);
    sha256_final(&c,h); aesfh_wipe(buf, sizeof buf); aesfh_wipe(&c, sizeof c);
    ent_split(h, out);                           /* the pool is not the scalar */
    if(!g_entropy_ok){
        fault_note(E_ENTROPY_WEAK, (uint8_t)(g_health_fails > 255u ? 255u : g_health_fails),
                   (uint8_t)(g_rct_max > 255u ? 255u : g_rct_max), 1);   /* ec=1: a PAIRING draw */
        puts_("entropy health test FAILED — pairing refused (E-0601); retry, and see `voice health`\n");
        return 0;
    }
    return 1;
}

/* ===================== pairing — shared root-seed establishment ==============
 * Two radios derive the SAME 32-byte root with NO typed key, then load it as the
 * hop/voice seed (g_hseed). The operators confirm the 4-byte SAS matches.
 *   passphrase (eavesdrop-safe): `pair pw a <phrase>` / `pair pw b <phrase>` print an
 *     element each; exchange, then `pair fin <peer>` -> shared root (SPAKE2).
 *   public-key: `pair pub` prints our X25519 pubkey; `pair x <peerpub>` -> shared root. */
static int parse_hexbuf(const char *h, uint8_t *out, int max);   /* defined below */
static spake2_ctx g_pake; static int g_pake_role=-1; static uint8_t g_kex_priv[32];
/* 1 only between `pair pub` and the `pair x` that consumes it. g_kex_priv is all-zero at boot (RAM only), and
 * x25519 clamps a zero scalar to the fixed 2^254, so `pair x` before `pair pub` (or after a reboot) would produce a
 * root any listener could compute from the public peer key. */
static uint8_t g_kex_have = 0;
static int v3lease_set_role(uint8_t role);   /* v3lease_store.inc.c — included later in the amalgamation */
static int slen(const char*s){ int n=0; while(s[n])n++; return n; }
static void ph32(const uint8_t *b){ for(int i=0;i<32;i++) puthex(b[i],2); }
static void pair_hold(const uint8_t sas[4]);   /* pair_wire.inc.c: keep the previous key until answered */
static void pair_loaded(const uint8_t root[32]){
    /* The SAS is a hash of the root, not its first 4 bytes. Operators read it aloud and it lands in every
     * console/run log; printing root[0..3] would disclose 32 bits of the actual seed. Both radios still compare
     * equal exactly when their roots are equal. */
    static const char TAG[] = "AESFH/sas/v1";
    uint8_t buf[sizeof TAG - 1u + 32u], h[32];
    memcpy(buf, TAG, sizeof TAG - 1u); memcpy(buf + sizeof TAG - 1u, root, 32);
    sha256(buf, sizeof buf, h);
    pair_hold(h);                    /* before the swap: the previous key is what a reject gives back */
    memcpy(g_hseed, root, 32);
    puts_("paired: 32-byte root IN USE as hop/voice seed. SAS=");
    for(int i=0;i<4;i++) puthex(h[i],2);
    /* the over-the-air pairing finishes by itself (both radios prove the key, then the plan); only the hand-driven
     * pw/fin and pub/x pairings have no proof and still need the operators to compare this SAS. */
    puts_("\n  over the air: finishes by itself (`pair` shows the step). pw/fin or pub/x: both radios must read the\n"
          "  SAME SAS — `pair confirm` saves it, `pair reject` undoes it. Nothing is saved until then; a power-off\n"
          "  keeps the previous key.\n");
    aesfh_wipe(buf, sizeof buf);
}
/* The automatic over-the-air flow lives in pair_wire.inc.c, which the amalgamation includes after
 * this file (the cbstash_push precedent). Declared here so `pair` stays one command rather than
 * growing a second, differently-named one for the same feature.
 * Note: only functions cross. pair_state is defined in pair_policy.inc.c and g_pairst/g_pair_session are
 * statics in pair_wire.inc.c; both come later in the amalgamation, so a type or an `extern` on a static
 * cannot reach back here. Plain function declarations can. */
static void pair_cmd_auto(void);
static void pair_cmd_reoffer(void);
static void pair_cmd_beacon(uint32_t secs);
static void pair_cmd_join(uint32_t code);
static void pair_cmd_confirm(void);
static void pair_cmd_reject(void);   /* the SAS did not match */
static void pair_cmd_cancel(void);   /* the wizard's CANCEL, from the console */
static void pair_cmd_chan(int has_arg, uint32_t khz);   /* the pairing channel (shown + editable; the wizard's page too) */

static void pair_wire_report(void);
/* `pair chan [kHz]`: decimal kHz (a frequency a human reads off the other radio's screen); refused outside the radio's own
 * transmit windows and while a pairing runs (pair_chan_set); no arg = show it. A helper, not inline in cmd_pair: gen_knobs reads
 * any global assigned near a parse inside a cmd_ body as an operator knob, and this parse sat beside `pair pub`'s g_kex_have. */
static void pair_chan_console(int argc, char *argv[])
{
    uint32_t k = 0;
    if (argc > 2) {
        k = mp_parse_dec(argv[2], MP_DEC_BAD);
        if (k == MP_DEC_BAD) { puts_("usage: pair chan [DECIMAL kHz, e.g. 440000] — not changed\n"); return; }
    }
    pair_cmd_chan(argc > 2, k);
}
static void cmd_pair(int argc, char *argv[]){
    if(argc<2){ pair_wire_report(); }   /* bare `pair` answers "did anything arrive?" */
    const char *m = argc>1 ? argv[1] : "?";
    /* The manual key writers wait for an undecided pairing (as `hop seed` does): `pair x` / `fin` replace g_hseed and
     * the v3 role, and pair_decide(1) would then store that as "pairing CONFIRMED" while the peer stores the exchange's
     * root (a split pair); `pw` would overwrite the g_pake the over-the-air exchange is still using. */
    if ((streq(m,"pw") || streq(m,"fin") || streq(m,"pub") || streq(m,"x")) && (pair_pending() || pwz_active())) {
#ifndef PAIR_FAULT_MANUAL_MIDPAIR     /* fault injection (R-C3): a manual key write runs mid-pairing */
        puts_("pair: REFUSED — a pairing is undecided: `pair confirm`, `pair reject` or `pair cancel` first\n"); return;
#endif
    }
    if (streq(m,"pw") && argc>3){
        int role = streq(argv[2],"b") ? 1 : 0;
        uint8_t x[32]; if(!gen_scalar32(x)) return;
        spake2_start(&g_pake, role, (const uint8_t*)argv[3], (size_t)slen(argv[3]), x);
        aesfh_wipe(x, sizeof x);   /* the scalar is spent */
        g_pake_role=role;
        puts_("SPAKE2 role "); puts_(role?"B":"A"); puts_("; send this element to the peer:\n  ");
        ph32(g_pake.T); puts_("\n  then run: pair fin <peer-element>\n");
    } else if (streq(m,"fin") && argc>2){
        if(g_pake_role<0){ puts_("no pairing in progress (run `pair pw a|b <phrase>` first)\n"); return; }
        uint8_t pt[32]; if(parse_hexbuf(argv[2],pt,32)!=32){ puts_("need 64 hex chars (peer element)\n"); return; }
        uint8_t root[32];
        if(spake2_finish(root,&g_pake,g_pake_role,pt)!=0){ puts_("bad peer element\n"); g_pake_role=-1; aesfh_wipe(&g_pake, sizeof g_pake); return; }   /* wipe the scalar */
        pair_loaded(root);
        v3lease_set_role((uint8_t)(g_pake_role == 0 ? 0u : 1u));   /* as the OTA flow does: a vs b = distinct v3 IVs */
        g_pake_role=-1; aesfh_wipe(&g_pake, sizeof g_pake);   /* the scalar is spent: wipe it */
        aesfh_wipe(root, sizeof root);                        /* pair_loaded took its copy */
    } else if (streq(m,"auto")){
        pair_cmd_auto();                       /* keys the PA */
    } else if (streq(m,"offer")){
        pair_cmd_reoffer();                    /* keys the PA: re-air the armed offer */
    } else if (streq(m,"beacon")){
        /* Keys the PA. Initiator convergence: air OFFER + warm-listen for the REPLY, looped.
         * Optional decimal seconds arg (default 30); the initiator must have `pair auto`'d first.
         * A bad token is refused (not silently the 30 s default) and an overflow does not wrap. */
        uint32_t secs = 30; if (argc > 2) {
            secs = mp_parse_dec(argv[2], MP_DEC_BAD);
            if (secs == MP_DEC_BAD) { puts_("usage: pair beacon [DECIMAL seconds] — refused, nothing keyed\n"); return; }
        }
        pair_cmd_beacon(secs);
    } else if (streq(m,"join") && argc>2){
        /* the code is decimal: it is read aloud by a human, so `123456` must mean 123456.
         * (The monitor parses hex by default; this is one of the places that must not.) */
        /* at most 6 digits: a longer code would wrap modulo 2^32 and could land under 1000000 as a code nobody typed */
        uint32_t code = 0; const char *d = argv[2]; int ok = (*d != 0), nd = 0;
        while (*d) { if (*d < '0' || *d > '9' || ++nd > 6) { ok = 0; break; } code = code*10u + (uint32_t)(*d-'0'); d++; }
        if (!ok || code >= 1000000u) { puts_("usage: pair join <6-digit DECIMAL code>\n"); return; }
        pair_cmd_join(code);
    } else if (streq(m,"confirm")){
        pair_cmd_confirm();
    } else if (streq(m,"reject")){
        pair_cmd_reject();                 /* the SAS did not match: previous key, role and plan back */
    } else if (streq(m,"cancel")){
        pair_cmd_cancel();                 /* stop an over-the-air pairing; anything it put in use comes back out */
    } else if (streq(m,"chan")){
        pair_chan_console(argc, argv);     /* the pairing channel (show / set) */
    } else if (streq(m,"pub")){
        if(!gen_scalar32(g_kex_priv)){ memset(g_kex_priv,0,sizeof g_kex_priv); g_kex_have = 0; return; }
        g_kex_have = 1; uint8_t pub[32]; aesfh_pubkey(pub,g_kex_priv);
        puts_("X25519 pubkey (send to peer):\n  "); ph32(pub); puts_("\n  then run: pair x <peer-pubkey>\n");
    } else if (streq(m,"x") && argc>2){
        uint8_t pp[32]; if(parse_hexbuf(argv[2],pp,32)!=32){ puts_("need 64 hex chars (peer pubkey)\n"); return; }
        if(!g_kex_have){ puts_("no fresh key: run `pair pub` first (and send the peer the NEW pubkey)\n"); return; }
        uint8_t root[32], mine[32]; aesfh_pubkey(mine,g_kex_priv);
        int rc = aesfh_pair(root,g_kex_priv,pp);
        aesfh_wipe(g_kex_priv,sizeof g_kex_priv); g_kex_have = 0;   /* one key, one pairing; a wipe the compiler keeps */
        if(rc != 0){ aesfh_wipe(root, sizeof root); puts_("bad peer pubkey (low-order point) — refused\n"); return; }
        pair_loaded(root);
        /* the v3 role: the same pubkey ordering aesfh_pair puts in its salt, so the two sides always differ */
        v3lease_set_role((uint8_t)(memcmp(mine, pp, 32) > 0 ? 1u : 0u));
        aesfh_wipe(root,sizeof root);                         /* a memset of a dead buffer may be elided */
    } else {
        puts_("usage: pair auto | offer | beacon [secs] | join <code> | cancel   (over the air, 6-digit code; finishes itself)\n");
        puts_("       offer  = re-air the armed offer so a joiner that armed after `auto` can catch it\n");
        puts_("       beacon = air the offer + warm-listen for the REPLY in a loop until the root loads\n");
        puts_("       pair pw a|b <passphrase> | fin <peerHex64> | pub | x <peerPubHex64>\n");
        puts_("  pw/fin = SPAKE2 passphrase pairing (eavesdrop-safe); pub/x = X25519 public-key\n");
        puts_("  pw/fin and pub/x: the shared 32B root is IN USE; compare the SAS, then `pair confirm` (saves) or `pair reject` (undoes)\n");
    }
}


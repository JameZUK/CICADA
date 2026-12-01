/* keyfunc.h — "Key Func": what each programmable key does, short and long. Pure (no I/O): the function lists, the
 * stock firmware's function codes, the per-key defaults and the press-timing state machine, so all of it is
 * host-tested (keyfunchost.c). The actions themselves live in panel.inc.c (kf_run), each calling the one function the
 * menu calls (R-U1).
 *
 * The stock D878 v4.00 behaviour this follows:
 *   * keys PF1 (PE1, side 1), PF2 (PA14, side 2), PF3 (the top key, TOP here), P1/P2 (front keypad row 2, R2C0/R2C1);
 *   * each has a short and a long function, stored as a function code (stock names 57 functions);
 *   * long press = (setting + 1) s, default 1 -> 2 s; short fires on release unless the long already fired, long
 *     fires once while held;
 *   * momentary codes (Monitor 0x12, Alarm 0x0c, TBST Send 0x2e, Sub Ptt 0x09) act on press and on release and have
 *     no long — stock hides them from the Long rows;
 *   * factory defaults: PF1 S = Volt, PF2 S = Monitor, PF3 S = Alarm, P1 S = Main CH Switch, P2 S = VFO/MR, every
 *     Long = Off.
 * Here: the functions this firmware implements, stored as the index into a row's option list.
 * Deviations, stated: (1) PF3/P1/P2 short default Off — stock's Alarm / Main CH Switch / VFO-MR are not implemented;
 * (2) TBST Send is offered on PF1/PF2 only — the FM over (mode_fm.inc.c) is the only place it can act and it can read
 * only the direct-input keys there (the matrix is not scanned while keyed); (3) the long-press time is stock's
 * default, fixed (stock sets it from the CPS only). */
#ifndef KEYFUNC_H
#define KEYFUNC_H
#include <stdint.h>

/* the functions, with stock's code beside each (KF_STOCK_CODE) */
enum { KF_OFF = 0, KF_VOLT, KF_TXPWR, KF_CHTYPE, KF_ENC, KF_MONITOR, KF_FMRADIO, KF_TBST, KF_FH, KF_RCHECK, KF_SQL, KF__N };
/* stock's function code for each (0xFF = no stock code: Freq Hop and Radio Check are CICADA's) */
static const uint8_t KF_STOCK_CODE[KF__N] = { 0x00, 0x01, 0x02, 0x22, 0x05, 0x12, 0x0b, 0x2e, 0xFF, 0xFF, 0x38 };
/* stock's own names (the menu's option labels must match these through each list — settingshost t_keyfunc_names).
 * Index 3 is "FM/DMR" (stock CPS: Switch Channel Type): a Side Keys row is a BIG label + this name in 134 px, and
 * "Switch ChType" did not fit even in SMALL; the menu lists (menu.inc.c OPT_KF_*) carry the same name
 * (settingshost). */
static const char *const KF_NAME[KF__N] = { "Off", "Volt", "Tx Power", "FM/DMR", "Digi Encrypt", "Monitor", "FM Radio",
                                            "TBST Send", "Freq Hop", "Radio Check", "Sq Level" };
static inline int kf_momentary(uint8_t fn){ return fn == KF_MONITOR || fn == KF_TBST; }   /* stock's momentary set */

/* the keys, in stock's row order */
enum { KFK_PF1 = 0, KFK_PF2, KFK_TOP, KFK_P1, KFK_P2, KFK__N };
static inline int kf_key_direct(int k){ return k == KFK_PF1 || k == KFK_PF2; }   /* GPIO inputs readable inside an over */

/* the three option lists — a row stores the index into its own list */
static const uint8_t KF_LIST_SHORT_DIRECT[] = { KF_OFF, KF_VOLT, KF_TXPWR, KF_CHTYPE, KF_ENC, KF_MONITOR, KF_FMRADIO,
                                                 KF_TBST, KF_FH, KF_RCHECK, KF_SQL };            /* PF1/PF2 short */
static const uint8_t KF_LIST_SHORT[]        = { KF_OFF, KF_VOLT, KF_TXPWR, KF_CHTYPE, KF_ENC, KF_MONITOR, KF_FMRADIO,
                                                 KF_FH, KF_RCHECK, KF_SQL };                      /* TOP/P1/P2 short */
static const uint8_t KF_LIST_LONG[]         = { KF_OFF, KF_VOLT, KF_TXPWR, KF_CHTYPE, KF_ENC, KF_FMRADIO,
                                                 KF_FH, KF_RCHECK, KF_SQL };                      /* every long: no momentary */
#define KF_NSHORT_DIRECT ((uint8_t)sizeof KF_LIST_SHORT_DIRECT)
#define KF_NSHORT        ((uint8_t)sizeof KF_LIST_SHORT)
#define KF_NLONG         ((uint8_t)sizeof KF_LIST_LONG)

/* stored index -> function for key k, slot (0 short / 1 long); an out-of-range index is Off */
static inline uint8_t kf_fn(int k, int slot, uint32_t idx){
    const uint8_t *l = slot ? KF_LIST_LONG : (kf_key_direct(k) ? KF_LIST_SHORT_DIRECT : KF_LIST_SHORT);
    uint32_t n = slot ? KF_NLONG : (kf_key_direct(k) ? KF_NSHORT_DIRECT : KF_NSHORT);
    return (uint8_t)(idx < n ? l[idx] : KF_OFF);
}
static inline uint8_t kf_nopt(int k, int slot){ return slot ? KF_NLONG : (kf_key_direct(k) ? KF_NSHORT_DIRECT : KF_NSHORT); }
/* stock's factory defaults as list indices: PF1 S = Volt, PF2 S = Monitor, everything else Off (see the deviations) */
static inline uint8_t kf_default(int k, int slot){
    if(slot) return 0u;
    if(k == KFK_PF1) return 1u;                    /* KF_LIST_SHORT_DIRECT[1] = Volt */
    if(k == KFK_PF2) return 5u;                    /* KF_LIST_SHORT_DIRECT[5] = Monitor */
    return 0u;
}

/* The one store of the key choices: [key][0 short / 1 long] = index into that row's list. Written only by the settings
 * drain (settings_apply.inc.c), read by panel.inc.c and the FM over. Boots at stock's defaults (kf_default; keyfunchost
 * proves the two agree). */
static uint8_t g_kf_idx[KFK__N][2] = { { 1u, 0u }, { 5u, 0u }, { 0u, 0u }, { 0u, 0u }, { 0u, 0u } };
static inline uint8_t kf_bound(int k, int slot){ return kf_fn(k, slot, g_kf_idx[k][slot]); }   /* the function key k runs now */

/* ── the press-timing state machine (stock's logic) ─────────────────────────────────────────────────── */
#define KF_LONG_MS 2000u                           /* (setting + 1) s with stock's default 1 */
enum { KF_EV_NONE = 0, KF_EV_SHORT, KF_EV_LONG, KF_EV_MOM_DOWN, KF_EV_MOM_UP };
typedef struct { uint8_t down, long_fired, mom; uint32_t t0; } kf_state;

/* One input step: `down` = the key's debounced level now, `now` = ms. fn_s/fn_l = the key's short/long functions.
 * Returns the one event to perform (or NONE). A long press with Long = Off still suppresses the short, as stock does:
 * once the 2 s mark passes, the release does nothing. */
static inline int kf_step(kf_state *s, int down, uint32_t now, uint8_t fn_s, uint8_t fn_l){
    if(down && !s->down){                          /* press */
        s->down = 1u; s->long_fired = 0u; s->t0 = now;
        s->mom = (uint8_t)(kf_momentary(fn_s) ? 1u : 0u);
        return s->mom ? KF_EV_MOM_DOWN : KF_EV_NONE;
    }
    if(!down && s->down){                          /* release */
        s->down = 0u;
        if(s->mom){ s->mom = 0u; return KF_EV_MOM_UP; }
        return s->long_fired ? KF_EV_NONE : KF_EV_SHORT;
    }
    if(down && !s->mom && !s->long_fired && (uint32_t)(now - s->t0) >= KF_LONG_MS){
        s->long_fired = 1u;
        return fn_l != KF_OFF ? KF_EV_LONG : KF_EV_NONE;
    }
    return KF_EV_NONE;
}
#endif

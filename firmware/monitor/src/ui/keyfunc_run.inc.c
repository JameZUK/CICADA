/* keyfunc_run.inc.c — "Key Func": the five programmable keys' presses, timed (keyfunc.h kf_step), and what each
 * bound function does. Every function is the menu's own — a value goes through menu_set (the settings queue, the same
 * validation and drain as the row), an action through menu_action — so a key and the menu row cannot diverge (R-U1),
 * and nothing here touches a device (R-U2: the radio service applies it). Called from km_poll (panel.inc.c), the
 * console thread's idle tick, which holds no bus. Host-tested in menurenderhost.c (t_keyfunc), over the real menu +
 * settings.
 *
 * What a press does, by stock's rule (keyfunc.h): a short function on release (a tap), a long one once at 2 s while
 * held; Monitor and TBST Send act while the key is down. A press on a dark screen only wakes it, and a press the menu
 * consumes (an open menu that uses the key) is the menu's — both are "swallowed" until the key is released. */

static int settings_read_one(uint8_t id, uint32_t *out);   /* settings_store.inc.c (later in the amalgamation) */
static int settings_pending(uint8_t id, uint32_t *out);    /* settings_apply.inc.c (later): queued, not yet applied */

/* Monitor (stock 0x12, momentary): held = the FM squelch gate open regardless of the carrier detector. The one
 * reader is squelch_poll's gate (audio.inc.c); FM only — DMR has no squelch to open (said on the glass).
 * Bit k = key k is holding the gate open. The release closes it by the key, not by what the key is bound to at the
 * release: otherwise rebinding a held Monitor key (menu or console) would leave the release asking the new function
 * (say Volt), nothing would close the gate, and the squelch would stay open until the next Monitor press. */
static volatile uint8_t g_kf_monitor;

static kf_state g_kf_st[KFK__N];
static uint8_t  g_kf_swallow;          /* bit k: this press belongs to the wake or the menu, not to Key Func */
static uint32_t g_kf_runs;             /* functions performed (console `keys`) */

/* the panel's key names -> the Key Func keys (panel.inc.c mtx_name / the discrete table) */
static int kf_key_of_name(const char *nm)
{
    if (streq(nm, "SIDE1")) return KFK_PF1;
    if (streq(nm, "SIDE2")) return KFK_PF2;
    if (streq(nm, "TOP"))   return KFK_TOP;
    if (streq(nm, "P1"))    return KFK_P1;
    if (streq(nm, "P2"))    return KFK_P2;
    return -1;
}

/* "<KEY> <what happened>" — the panel's own rule (km_dispatch: always name the key, then say what it did) */
static void kf_say(int k, const char *what, const char *val)
{
    static const char *const KN[KFK__N] = { "PF1", "PF2", "TOP", "P1", "P2" };
    char b[UI_MSG_MAX + 1]; char *p = b;
    const char *s = KN[k];
    while (*s) *p++ = *s++;
    *p++ = ' ';
    for (s = what; *s && (p - b) < UI_MSG_MAX; ) *p++ = *s++;
    if (val) { if ((p - b) < UI_MSG_MAX) *p++ = ' '; for (s = val; *s && (p - b) < UI_MSG_MAX; ) *p++ = *s++; }
    *p = 0;
    ui_notify(UI_INFO, b);
}

/* what the radio holds now (not the menu's shadow, which is only seeded when the menu opens), or what it is about to
 * hold: a Mode / Frequency / Band width change waits out a call (settings_service), and a second press of Switch
 * ChType inside that call must toggle from the queued value, not the applied one, or "back" becomes a second "FM". */
static uint32_t kf_now(uint8_t id) {
    uint32_t v = 0u;
    if (settings_pending(id, &v)) return v;
    return settings_read_one(id, &v) ? v : menu_get(id);
}

/* step an ENUM/U32 row to its next value, wrapping, through the menu's own chokepoint; returns the label shown */
static const char *kf_step_row(uint8_t id, char *buf)
{
    const menu_item *it = set_bounds(id);
    if (!it) return "?";
    uint32_t v = kf_now(id), nv;
    if (it->type == MI_U32) { nv = (v + mi_step(it) > mi_hi(it)) ? mi_lo(it) : v + mi_step(it); }
    else                    { nv = (v + 1u < it->nopt) ? v + 1u : 0u; }
    if (!menu_set(id, nv)) return "REFUSED";
    if (it->type == MI_U32) { char *q = ui_u32(buf, nv); *q = 0; return buf; }
    return it->opts[nv];
}

/* the function `fn` on event `ev`, for key k */
static void kf_run(int k, uint8_t fn, int ev)
{
    char buf[12];
    if (ev == KF_EV_MOM_UP) {                                  /* the release of a momentary function — by key */
        (void)fn;
        if (g_kf_monitor & (1u << k)) { g_kf_monitor &= (uint8_t)~(1u << k); kf_say(k, "MONITOR", "OFF"); }
        return;
    }
    g_kf_runs++;
    switch (fn) {
    case KF_VOLT: {                                            /* stock 0x01: the battery voltage */
        uint16_t cv = g_batt_cv; char *q = buf;
        if (!cv) { kf_say(k, "BATTERY", "--"); return; }
        q = ui_u32(q, cv / 100u); *q++ = '.'; *q++ = (char)('0' + (cv / 10u) % 10u); *q++ = (char)('0' + cv % 10u);
        *q++ = 'V'; *q = 0;
        kf_say(k, "BATTERY", buf); return; }
    case KF_TXPWR:  kf_say(k, "TX POWER", kf_step_row(SET_TX_POWER, buf)); return;   /* stock 0x02: next level */
    case KF_SQL:    kf_say(k, "SQL", kf_step_row(SET_SQUELCH, buf));       return;   /* stock 0x38: next level */
    case KF_CHTYPE: {                                          /* stock 0x22: Digital <-> Analog */
        uint32_t m = kf_now(SET_MODE) ? 0u : 1u;
        kf_say(k, "MODE", menu_set(SET_MODE, m) ? (m ? "FM" : "DMR") : "REFUSED"); return; }
    case KF_ENC: {                                             /* stock 0x05: encryption on/off */
        uint32_t e = kf_now(SET_ENCRYPT) ? 0u : 1u;
        kf_say(k, "ENCRYPT", menu_set(SET_ENCRYPT, e) ? (e ? "ON" : "OFF") : "REFUSED"); return; }
    case KF_FH: {                                              /* CICADA's: Freq Hop on/off — the menu's value row */
        uint32_t f = kf_now(SET_FH_EN) ? 0u : 1u;
        kf_say(k, "FREQ HOP", menu_set(SET_FH_EN, f) ? (f ? "ON" : "OFF") : "REFUSED"); return; }
    case KF_FMRADIO:                                           /* stock 0x0b: the broadcast receiver's own view */
        menu_open_for_key();
        if (!menu_action(ACT_FMRADIO)) kf_say(k, "FM RADIO", "REFUSED");
        return;
    case KF_RCHECK:                                            /* CICADA's: Radio Check — keys the PA, like the row */
        menu_open_for_key();
        if (!menu_action(ACT_RADIO_CHECK)) kf_say(k, "RADIO CHECK", "REFUSED");
        return;
    case KF_MONITOR:                                           /* stock 0x12, momentary: open the FM squelch while held */
        if (!radio_mode_is_fm()) { kf_say(k, "MONITOR", "FM ONLY"); return; }
        g_kf_monitor |= (uint8_t)(1u << k); kf_say(k, "MONITOR", "ON"); return;
    case KF_TBST:                                              /* stock 0x2e, momentary: the FM over reads the key */
        kf_say(k, "TBST", "HOLD WITH PTT"); return;
    default: return;                                           /* Off: the press is named by the caller's log only */
    }
}

/* A press edge seen by km_poll. `lit` = the screen was on (a dark press only wakes). Returns 1 if the key is a Key
 * Func key (km_poll then does not km_dispatch it — the timing below owns it). */
static int kf_press_edge(const char *nm, int lit)
{
    int k = kf_key_of_name(nm);
    if (k < 0) return 0;
    if (!lit || menu_key_route(nm)) g_kf_swallow |= (uint8_t)(1u << k);
    return 1;
}

/* Every poll: step each key's timer with its debounced level (bit k of `down`). */
static void kf_poll(uint8_t down, uint32_t now)
{
    for (int k = 0; k < KFK__N; k++) {
        int d = (down >> k) & 1;
        if (g_kf_swallow & (1u << k)) {
            if (!d) { g_kf_swallow &= (uint8_t)~(1u << k); g_kf_st[k].down = 0u; g_kf_st[k].mom = 0u; }
            continue;
        }
        uint8_t fs = kf_bound(k, 0), fl = kf_bound(k, 1);
        int ev = kf_step(&g_kf_st[k], d, now, fs, fl);
        if (ev == KF_EV_SHORT || ev == KF_EV_MOM_DOWN) kf_run(k, fs, ev);
        else if (ev == KF_EV_LONG)                     kf_run(k, fl, ev);
        else if (ev == KF_EV_MOM_UP)                   kf_run(k, fs, ev);
    }
}

/* The FM over's TBST question (mode_fm.inc.c): is a key bound to TBST Send held right now? Only PF1/PF2 can be (their
 * lists alone offer it, keyfunc.h) — read raw from their pins because the keypad scan does not run inside an over. */
static int kf_tbst_bound(int k) { return kf_bound(k, 0) == KF_TBST; }

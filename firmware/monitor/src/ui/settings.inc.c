/* settings.inc.c — the value chokepoint the menu writes through (menu.inc.c declares it).
 *
 * Must be included after menu.inc.c — it implements menu_get/menu_set/menu_action and reads the menu tree for its
 * bounds. Interface: menu_get, menu_set, menu_set_text, menu_action, menu_action_arg (producers: the menu and Key
 * Func on t_ui, the console's `set`/`chan` paths); settings_cmd_pop / settext_apply (the one consumer: the settings
 * drain in settings_apply.inc.c, on the console thread).
 *
 * Why this is its own unit: the menu must not touch a driver, and the radio service must not be re-entered from a
 * keypress. So a setting change is a three-step journey and this file owns the middle one:
 *
 *      menu (renderer)  --menu_set(id,val)-->  SHADOW + COMMAND QUEUE  --pop-->  settings drain
 *          no drivers            validated here          no drivers               drivers here
 *
 * The keypress returns immediately having only written RAM; the change is applied on the drain's own tick, under its
 * own g_bus discipline. That is the GUI->Radio direction of the boundary (R-U2), and it is why a menu keypress can
 * never starve the service thread the way a console command does.
 *
 * Bounds come from the tree, not from a second table: set_bounds() looks the item up in MENU_TREE by setting id. The
 * descriptor that draws a control is therefore the same one that validates it — there is no second copy to drift.
 * Any other writer (a console command, a CPS load) gets identical validation by calling menu_set.
 *
 * Every refusal is counted: a full queue or an out-of-range value returns 0, which the menu surfaces and counts.
 * Nothing is dropped silently — a rejected write must never be indistinguishable from an applied one (R-C2). */
#define MON_UNIT_SETTINGS 1

#ifndef MON_UNIT_MENU
#error "settings.inc.c must be included AFTER menu.inc.c"
#endif

#define SETQ_N 8u          /* pending commands; the service drains every tick, so this is deep */

enum { SETQ_SET = 1, SETQ_ACTION = 2 };
typedef struct { uint8_t kind, id; uint32_t val; } set_cmd;

typedef struct {
    uint32_t val[SET__COUNT];        /* the shadow — what the user has chosen */
    set_cmd  q[SETQ_N];
    uint8_t  head, tail;             /* head==tail: empty. One slot is left unused to tell full
                                      * from empty without a separate count. */
    uint32_t n_set, n_action, n_rej_range, n_rej_full, n_applied;
} settings_state;

static settings_state g_set;

/* Find the descriptor that owns a setting id. The tree is the single source of bounds. */
static const menu_item *set_bounds(uint8_t id)
{
    unsigned pi, ii;
    if (id == SET_NONE || id >= SET__COUNT) return 0;
    for (pi = 0; pi < PG__COUNT; pi++)
        for (ii = 0; ii < MENU_TREE[pi].n; ii++) {
            const menu_item *it = &MENU_TREE[pi].items[ii];
            if (it->id == id && (it->type == MI_BOOL || it->type == MI_ENUM || it->type == MI_U32))
                return it;
        }
    for (ii = 0; ii < sizeof MENU_ROWLESS / sizeof MENU_ROWLESS[0]; ii++)   /* a setting with no row of its own */
        if (MENU_ROWLESS[ii].id == id) return &MENU_ROWLESS[ii];
    return 0;
}

static int set_in_range(const menu_item *it, uint32_t v)
{
    if (it->type == MI_BOOL || it->type == MI_ENUM) return v < it->nopt;
    if (it->type == MI_U32)                         return v >= mi_lo(it) && v <= mi_hi(it);
    return 0;
}

static void settings_init(void)
{
    unsigned i;
    for (i = 0; i < SET__COUNT; i++) g_set.val[i] = 0;
    for (i = 0; i < SETQ_N; i++) { g_set.q[i].kind = 0; g_set.q[i].id = 0; g_set.q[i].val = 0; }
    g_set.head = g_set.tail = 0;
    g_set.n_set = g_set.n_action = g_set.n_rej_range = g_set.n_rej_full = g_set.n_applied = 0;
    /* defaults that are not zero must come from the tree's own floor, so a setting can never boot
     * outside the range its own control would allow. */
    for (i = 1; i < SET__COUNT; i++) {
        const menu_item *it = set_bounds((uint8_t)i);
        if (it && it->type == MI_U32 && mi_lo(it) > 0u) g_set.val[i] = mi_lo(it);
    }
}

static uint8_t setq_next(uint8_t i) { return (uint8_t)((i + 1u) % SETQ_N); }
static int     setq_full(void)      { return setq_next(g_set.tail) == g_set.head; }

/* Two producers: the menu and Key Func (t_ui) and the console's `set`/`chan` paths (console thread) both push; the
 * one consumer is the console's drain. A push is a few stores under PRIMASK, so two pushes can never take the same
 * slot. No k_mutex: t_ui takes none (R-U2). */
#if defined(MON_UNIT_IO)
#define SETQ_LOCK()   uint32_t setq_pm_ = mon_irq_save()
#define SETQ_UNLOCK() mon_irq_restore(setq_pm_)
#else
#define SETQ_LOCK()   do { } while (0)
#define SETQ_UNLOCK() do { } while (0)
#endif
static int setq_push(uint8_t kind, uint8_t id, uint32_t val)
{
    SETQ_LOCK();
    if (setq_full()) { g_set.n_rej_full++; SETQ_UNLOCK(); return 0; }
    g_set.q[g_set.tail].kind = kind; g_set.q[g_set.tail].id = id; g_set.q[g_set.tail].val = val;
    g_set.tail = setq_next(g_set.tail);
    SETQ_UNLOCK();
    return 1;
}

/* Drained by settings_drain (settings_apply.inc.c), the only thing that may touch a driver. Returns 0 when empty.
 * The drain applies *out and then calls settings_applied(). */
static int settings_cmd_pop(set_cmd *out)
{
    if (g_set.head == g_set.tail) return 0;
    *out = g_set.q[g_set.head];
    g_set.head = setq_next(g_set.head);
    return 1;
}
static void settings_applied(void) { g_set.n_applied++; }

/* ── Text settings ───────────────────────────────────────────────────────────────────────────────
 * Same discipline as the numeric chokepoint: the menu names an id, never a driver. A text setting
 * has no shadow here — the owning module already holds the string (radio_id.inc.c owns the radio
 * name and its flash write), so a second copy would be a second source of truth. These forward to
 * the owner, which is declared later in the amalgamation. */
static void rid_get_name(char *out, unsigned max);        /* radio_id.inc.c */
static int  rid_set_name(const char *s);                  /* radio_id.inc.c */

static uint32_t g_settext_ok, g_settext_rej;

/* The mode a row is judged against (menu.inc.c menu_row_live). The firmware reads the live personality; a host test
 * has no g_mode and sets g_menu_host_fm instead. ANALOG = FM; every other mode (DMR, and OFF at boot) = the DMR
 * rows. */
#if defined(MON_UNIT_IO)
static int radio_mode_is_fm(void);    /* sct.inc.c (included later) — beside radio_mode_name, the menu's other mode read */
static int menu_mode_now(void) { return radio_mode_is_fm() ? MR_FM : MR_DMR; }
#else
static int g_menu_host_fm;
static int menu_mode_now(void) { return g_menu_host_fm ? MR_FM : MR_DMR; }
#endif

/* ── The chokepoint (declared by menu.inc.c) ──────────────────────────────────────────────────── */
static uint32_t menu_get(uint8_t id)
{ return (id != SET_NONE && id < SET__COUNT) ? g_set.val[id] : 0u; }

static int menu_set(uint8_t id, uint32_t v)
{
    const menu_item *it = set_bounds(id);
    if (!it || !set_in_range(it, v)) { g_set.n_rej_range++; return 0; }
    if (!setq_push(SETQ_SET, id, v))                        return 0;   /* counted in setq_push */
    g_set.val[id] = v;            /* shadow updates only once the command is safely queued */
    g_set.n_set++;
    return 1;
}

static const char *chan_cur_name(void);   /* fwd: channels.inc.c — the channel in use's name */
static int chan_cur_no(void);             /* fwd: channels.inc.c — its number, 0 = none */
static int chan_set_name(const char *s);    /* fwd: channels.inc.c — renames the channel in use (stores it) */
static void menu_get_text(uint8_t id, char *out, unsigned max)
{
    if (max == 0u) return;
    out[0] = 0;
    if (id == SET_RADIO_NAME) rid_get_name(out, max);
    if (id == TXT_CHAN_NAME || id == TXT_CHAN_LABEL) {   /* the label leads with the channel's number */
        const char *n = chan_cur_name(); unsigned i = 0;
        if (id == TXT_CHAN_LABEL) {
            int no = chan_cur_no(); char d[4]; unsigned k = 0;
            if (no <= 0) { d[k++] = '-'; d[k++] = '-'; }
            else { if (no >= 10) d[k++] = (char)('0' + (no / 10) % 10); d[k++] = (char)('0' + no % 10); }
            for (unsigned j = 0; j < k && i + 1u < max; j++) out[i++] = d[j];
            if (i + 1u < max) out[i++] = ' ';
        }
        for (unsigned j = 0; n && n[j] && i + 1u < max; j++) out[i++] = n[j];
        out[i] = 0;
    }
}

/* A text edit is applied by the console thread (settings_drain -> settext_apply), like every other menu change: the
 * menu runs on t_ui, and the channel store and the radio-id record have one writer (the console thread — the drain,
 * `chan`, `name`). The menu hands the string over here; one edit in flight, a second before the drain is refused. */
static char g_settext_buf[MENU_TEXT_MAX + 1u];
static volatile uint8_t g_settext_id;
#ifdef SET_FAULT_TEXT_DIRECT
static void settext_apply(void);
#endif
static int menu_set_text(uint8_t id, const char *s)
{
    if (id != SET_RADIO_NAME && id != TXT_CHAN_NAME) { g_settext_rej++; return 0; }
#ifndef SET_FAULT_TEXT_NO_BUSY   /* R-C3: settingshost FAILS (a 2nd edit overwrote the one the drain is reading) */
    if (!s || !s[0] || g_settext_id) { g_settext_rej++; return 0; }   /* an empty name is a refusal, not a wipe */
#else
    if (!s || !s[0]) { g_settext_rej++; return 0; }
#endif
    unsigned i = 0;
    for (; s[i] && i + 1u < sizeof g_settext_buf; i++) g_settext_buf[i] = s[i];
    g_settext_buf[i] = 0;
    __asm__ volatile("" ::: "memory");                 /* the string is whole before the drain can see the id */
    g_settext_id = id;
#ifdef SET_FAULT_TEXT_DIRECT   /* R-C3: settingshost FAILS (the menu thread writes the record itself) */
    settext_apply();
#endif
    return 1;
}
/* the other half: settings_drain (settings_apply.inc.c) applies the edit on the console thread */
static void settext_apply(void)
{
    uint8_t id = g_settext_id;
    if (!id) return;
    if (id == TXT_CHAN_NAME ? chan_set_name(g_settext_buf) : rid_set_name(g_settext_buf)) g_settext_ok++;
    else g_settext_rej++;
    g_settext_id = 0;
}

static int menu_action(uint8_t id)
{
    if (id < ACT_BASE || id >= ACT__END) return 0;
    if (!setq_push(SETQ_ACTION, id, 0u))    return 0;
    g_set.n_action++;
    return 1;
}
/* An action that carries one value — the Pair Radios wizard's JOIN and its 6-digit code. The same queue and the same
 * drain as every action; settings_apply validates the value (a code is < 1000000). */
static int menu_action_arg(uint8_t id, uint32_t v)
{
    if (id < ACT_BASE || id >= ACT__END) return 0;
    if (!setq_push(SETQ_ACTION, id, v))     return 0;
    g_set.n_action++;
    return 1;
}

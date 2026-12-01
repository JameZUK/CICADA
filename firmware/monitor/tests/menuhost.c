/* menuhost — host self-check of the menu engine (menu.inc.c): tree integrity + input behaviour.
 *
 * Two jobs. First it walks the whole const tree and proves it is well-formed, fully reachable and acyclic — a malformed row
 * (an out-of-range submenu, an enum with no options, a U32 whose step cannot reach hi) is a crash or a dead control on a
 * radio, and is invisible by reading. Second it drives the engine through every key path, with menu_get/menu_set/
 * menu_action stubbed, which is what proves the chokepoint discipline: cancelling an edit must write nothing. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <stdarg.h>

#include "menu.inc.c"

static int fails;
#define CK(c, ...) do{ if(!(c)){ printf("  FAIL %s:%d ", __func__, __LINE__); \
                                 printf(__VA_ARGS__); printf("\n"); fails++; } }while(0)

/* ── the stubbed chokepoint: every write the engine attempts is recorded here and nowhere else */
static uint32_t g_val[SET__COUNT];
static int      g_set_n, g_act_n, g_last_set_id, g_last_act_id;
static uint32_t g_last_set_val;
static int      g_refuse;                 /* make menu_set refuse, to prove refusals are counted */

static uint32_t menu_get(uint8_t id)   { return (id < SET__COUNT) ? g_val[id] : 0u; }
static int menu_set(uint8_t id, uint32_t v)
{
    g_set_n++; g_last_set_id = id; g_last_set_val = v;
    if (g_refuse) return 0;
    if (id < SET__COUNT) g_val[id] = v;
    return 1;
}
static int menu_action(uint8_t id) { g_act_n++; g_last_act_id = id; return 1; }
static int g_fm;                           /* the mode the stubbed radio is in: 0 DMR, 1 FM */
static int menu_mode_now(void) { return g_fm ? MR_FM : MR_DMR; }
static char g_text[MENU_TEXT_MAX + 1] = "OLD";
static int  g_set_text_n; static uint8_t g_last_text_id;
static void menu_get_text(uint8_t id, char *out, unsigned max)
{ (void)id; unsigned i=0; while(g_text[i] && i+1<max){ out[i]=g_text[i]; i++; } out[i]=0; }
static int menu_set_text(uint8_t id, const char *s)
{ g_set_text_n++; g_last_text_id=id; unsigned i=0; while(s[i] && i<MENU_TEXT_MAX){ g_text[i]=s[i]; i++; } g_text[i]=0; return 1; }

/* Navigate by label, never by a press count: a test that counts MK_DOWNs breaks the moment the tree grows, on a change that
 * is perfectly correct. Selecting by name is position-independent, so a test only fails when the thing it is testing
 * actually breaks. */
static int nav_sel(menu_ui *m, const char *label)
{
    unsigned n = menu_cur_page(m)->n, i;
    for (i = 0; i < n; i++) {
        if (!strcmp(menu_cur_item(m)->label, label)) return 1;
        menu_key_press(m, MK_DOWN, 0);
    }
    return 0;
}
/* Descend through a path from the root, e.g. nav_path(&m, "Radio", "Squelch", 0). */
static int nav_path(menu_ui *m, ...)
{
    va_list ap; const char *l; int ok = 1;
    va_start(ap, m);
    while ((l = va_arg(ap, const char *)) != 0) {
        if (!nav_sel(m, l)) { ok = 0; break; }
        if (menu_cur_item(m)->type == MI_SUBMENU) menu_key_press(m, MK_OK, 0);
    }
    va_end(ap);
    return ok;
}

static void reset(void)
{ memset(g_val,0,sizeof g_val); g_set_n=g_act_n=g_set_text_n=0; g_last_set_id=g_last_act_id=0;
  g_last_set_val=0; g_refuse=0; g_last_text_id=0;
  g_fm = 1;   /* FM by default: Squelch, the classic U32 test row, is an FM row; t_mode_rows covers DMR */
  { const char *d="OLD"; unsigned i=0; while(d[i]){ g_text[i]=d[i]; i++; } g_text[i]=0; } }

/* ── 1. TREE INTEGRITY ─────────────────────────────────────────────────────────────────────── */
static void t_tree(void)
{
    uint8_t seen[PG__COUNT]; unsigned pi, ii, k;
    memset(seen, 0, sizeof seen);

    for (pi = 0; pi < PG__COUNT; pi++) {
        const menu_page *p = &MENU_TREE[pi];
        CK(p->title && p->title[0], "page %u has no title", pi);
        CK(p->n > 0, "page %u (%s) is empty", pi, p->title ? p->title : "?");
        CK(p->items != 0, "page %u has no items", pi);
        for (ii = 0; ii < p->n; ii++) {
            const menu_item *it = &p->items[ii];
            CK(it->type == MI_LINK || (it->label && it->label[0]), "page %u item %u has no label", pi, ii);
            switch (it->type) {
            case MI_SUBMENU:
                CK(it->sub < PG__COUNT, "%s/%s: submenu %u out of range", p->title, it->label, it->sub);
                CK(it->sub != pi, "%s/%s: submenu points at its own page", p->title, it->label);
                if (it->sub < PG__COUNT) seen[it->sub]++;
                break;
            case MI_BOOL: case MI_ENUM:
                CK(it->nopt >= 2u, "%s/%s: enum needs >=2 options, has %u", p->title, it->label, it->nopt);
                CK(it->opts != 0, "%s/%s: enum has no option table", p->title, it->label);
                if (it->opts) for (k = 0; k < it->nopt; k++)
                    CK(it->opts[k] && it->opts[k][0], "%s/%s: option %u blank", p->title, it->label, k);
                CK(it->id != SET_NONE && it->id < SET__COUNT, "%s/%s: bad setting id %u",
                   p->title, it->label, it->id);
                break;
            case MI_U32:
                CK(mi_lo(it) < mi_hi(it), "%s/%s: lo %u !< hi %u", p->title, it->label, mi_lo(it), mi_hi(it));
                CK(mi_step(it) > 0u, "%s/%s: step 0 — the control could never move", p->title, it->label);
                CK(it->id != SET_NONE && it->id < SET__COUNT, "%s/%s: bad setting id %u",
                   p->title, it->label, it->id);
                break;
            case MI_ACTION:
                CK(it->id >= ACT_BASE && it->id < ACT__END, "%s/%s: bad action id %u",
                   p->title, it->label, it->id);
                break;
            case MI_TEXT:   /* a setting's name, or a text id outside the setting space (the channel's name) */
                CK((it->id != SET_NONE && it->id < SET__COUNT) || it->id == TXT_CHAN_NAME, "%s/%s: bad setting id %u",
                   p->title, it->label, it->id);
                break;
            case MI_INFO: break;
            case MI_LINK: CK(it->sub < PG__COUNT && it->sub != pi, "%s/link %u: home page %u", p->title, ii, it->sub); break;   /* t_links */
            default: CK(0, "%s/%s: unknown type %u", p->title, it->label, it->type);
            }
        }
    }
    /* reachability + acyclicity: PG_MAIN is the root and is never a submenu target; every other page must be reached
     * exactly once, which rules out both orphans and a second parent. */
    CK(seen[PG_MAIN] == 0, "PG_MAIN is reachable as a submenu — that is a cycle");
    for (pi = 1; pi < PG__COUNT; pi++)
        CK(seen[pi] == 1, "page %u (%s) reached %u times — orphan or duplicated parent",
           pi, MENU_TREE[pi].title, seen[pi]);
}

/* ── 2. NAVIGATION ─────────────────────────────────────────────────────────────────────────── */
static void t_nav(void)
{
    menu_ui m; reset(); menu_init(&m);
    CK(!menu_is_open(&m), "starts closed");
    CK(menu_key_press(&m, MK_UP, 0) == 0, "keys other than MENU do nothing while closed");
    CK(!menu_is_open(&m), "still closed");

    menu_key_press(&m, MK_MENU, 100);
    CK(menu_is_open(&m), "MENU opens");
    CK(menu_cur_page(&m)->title && !strcmp(menu_cur_page(&m)->title, "Menu"), "opens on Menu, got %s", menu_cur_page(&m)->title ? menu_cur_page(&m)->title : "?");
    CK(m.st[m.sp-1].sel == 0, "selection starts at 0");

    /* DOWN wraps at the end, UP wraps at the start */
    for (unsigned i = 0; i < MENU_TREE[PG_MAIN].n; i++) menu_key_press(&m, MK_DOWN, 100);
    CK(m.st[m.sp-1].sel == 0, "DOWN wraps back to the top, got %u", m.st[m.sp-1].sel);
    menu_key_press(&m, MK_UP, 100); CK(m.st[m.sp-1].sel == MENU_TREE[PG_MAIN].n - 1u, "UP wraps to the bottom, got %u", m.st[m.sp-1].sel);

    /* descend and come back */
    CK(nav_sel(&m, "System"), "found System by label");
    menu_key_press(&m, MK_OK, 100); CK(menu_cur_page(&m)->title && !strcmp(menu_cur_page(&m)->title, "System"), "descended, got %s", menu_cur_page(&m)->title ? menu_cur_page(&m)->title : "?");
    CK(m.sp == 2, "stack depth %u", m.sp);
    menu_key_press(&m, MK_BACK, 100); CK(menu_cur_page(&m)->title && !strcmp(menu_cur_page(&m)->title, "Menu"), "BACK returns, got %s", menu_cur_page(&m)->title ? menu_cur_page(&m)->title : "?");
    CK(m.sp == 1, "depth %u", m.sp);
    menu_key_press(&m, MK_BACK, 100);
    CK(!menu_is_open(&m), "BACK at the root closes the menu");

    /* EXIT closes from any depth */
    menu_key_press(&m, MK_MENU, 200);
    CK(nav_path(&m, "Hopping", "Advanced", 0), "descended two levels by label");   /* the tree is 3 deep at most */
    CK(m.sp == 3, "three deep, got %u", m.sp);
    menu_key_press(&m, MK_EXIT, 200);
    CK(!menu_is_open(&m), "EXIT closes from depth");
}

/* ── 3. EDITING — and the chokepoint discipline ────────────────────────────────────────────── */
static void t_edit_commit(void)
{
    menu_ui m; reset(); menu_init(&m);
    /* Seed non-zero: seeding 0 and asserting 0 would let "seeds from the current value" and "seeds from 0" coincide, and
     * the test could not tell them apart. Pick values where the two readings differ. */
    g_val[SET_SQUELCH] = 4u; g_fm = 1;                          /* Squelch Level is an FM row on Audio, its one home */
    menu_open(&m, 0);
    CK(nav_path(&m, "Audio", "Squelch Level", 0), "navigated to Squelch");

    menu_key_press(&m, MK_OK, 0);
    CK(m.editing, "OK on a value item enters edit");
    CK(m.editing && (m.editing ? m.edit_val : menu_get(menu_cur_item(&m)->id)) == 4u, "edit seeds from the CURRENT value (4), got %u", (m.editing ? m.edit_val : menu_get(menu_cur_item(&m)->id)));
    CK(g_set_n == 0, "entering edit must not write");

    menu_key_press(&m, MK_UP, 0); CK((m.editing ? m.edit_val : menu_get(menu_cur_item(&m)->id)) == 5u, "stepped to 5, got %u", (m.editing ? m.edit_val : menu_get(menu_cur_item(&m)->id)));
    CK(g_set_n == 0, "stepping must not write — only OK commits");

    menu_key_press(&m, MK_OK, 0);
    CK(!m.editing, "OK leaves edit mode");
    CK(g_set_n == 1, "exactly one write, got %d", g_set_n);
    CK(g_last_set_id == SET_SQUELCH && g_last_set_val == 5u, "wrote id=%d val=%u",
       g_last_set_id, g_last_set_val);
    CK(m.n_set_ok == 1 && m.n_set_rej == 0, "counters ok=%u rej=%u", m.n_set_ok, m.n_set_rej);
}

/* The one that matters: a cancelled edit must write nothing, by any of the three cancel routes. */
static void t_edit_cancel_never_writes(void)
{
    const menu_key CANCEL[] = { MK_BACK, MK_MENU, MK_EXIT };
    for (unsigned c = 0; c < 3u; c++) {
        menu_ui m; reset(); menu_init(&m);
        g_val[SET_BEEP] = 0;
        menu_open(&m, 0);
        g_fm = 1; (void)nav_path(&m, "Audio", "Squelch Level", 0);   /* its one home (FM) */
        menu_key_press(&m, MK_OK, 0);                 /* edit */
        menu_key_press(&m, MK_UP, 0);                 /* change it */
        menu_key_press(&m, CANCEL[c], 0);             /* cancel */
        CK(!m.editing, "cancel[%u] leaves edit mode", c);
        CK(g_set_n == 0, "cancel[%u] MUST NOT WRITE — %d write(s) seen", c, g_set_n);
        CK(g_val[SET_BEEP] == 0u, "cancel[%u] left the value changed", c);
        CK(m.n_cancel == 1, "cancel[%u] counted %u", c, m.n_cancel);
    }
    /* the inactivity timeout is a cancel too */
    {
        menu_ui m; reset(); menu_init(&m);
        menu_open(&m, 1000);
        g_fm = 1; (void)nav_path(&m, "Audio", "Squelch Level", 0);   /* its one home (FM) */
        menu_key_press(&m, MK_OK, 1000); menu_key_press(&m, MK_UP, 1000);
        CK(menu_tick(&m, 1000 + MENU_EXIT_MS - 1) == 0, "must not exit early");
        CK(menu_tick(&m, 1000 + MENU_EXIT_MS) == 1, "must exit on time");
        CK(!menu_is_open(&m), "timeout closes the menu");
        CK(g_set_n == 0, "an abandoned edit MUST NOT WRITE — %d write(s)", g_set_n);
        CK(m.n_cancel == 1, "counted as a cancel");
    }
}

/* ── 4. value stepping: enums wrap, numbers clamp ──────────────────────────────────────────── */
static void t_stepping(void)
{
    menu_ui m; reset(); menu_init(&m);
    /* enum wraps in both directions */
    menu_open(&m, 0);
    CK(nav_path(&m, "Channel", "Tx Power", 0), "navigated to Tx Power");
    menu_key_press(&m, MK_OK, 0);
    /* the last option is derived from the tree (5 Tx Power levels), not a literal */
    { unsigned last = (unsigned)menu_cur_item(&m)->nopt - 1u;
      menu_key_press(&m, MK_DOWN, 0); CK((m.editing ? m.edit_val : menu_get(menu_cur_item(&m)->id)) == last, "enum wraps downward 0->%u, got %u", last, (m.editing ? m.edit_val : menu_get(menu_cur_item(&m)->id)));
      menu_key_press(&m, MK_UP, 0); CK((m.editing ? m.edit_val : menu_get(menu_cur_item(&m)->id)) == 0u, "enum wraps upward %u->0, got %u", last, (m.editing ? m.edit_val : menu_get(menu_cur_item(&m)->id))); }
    menu_key_press(&m, MK_BACK, 0);

    /* number clamps — holding Up must never roll a radio ID around to the minimum */
    menu_key_press(&m, MK_BACK, 0); g_fm = 1;                    /* Squelch Level: Audio, an FM row */
    CK(nav_path(&m, "Audio", "Squelch Level", 0), "navigated to Squelch");
    menu_key_press(&m, MK_OK, 0);
    for (int i = 0; i < 20; i++) menu_key_press(&m, MK_UP, 0);
    CK((m.editing ? m.edit_val : menu_get(menu_cur_item(&m)->id)) == 9u, "clamps at hi, got %u", (m.editing ? m.edit_val : menu_get(menu_cur_item(&m)->id)));
    for (int i = 0; i < 40; i++) menu_key_press(&m, MK_DOWN, 0);
    CK((m.editing ? m.edit_val : menu_get(menu_cur_item(&m)->id)) == 0u, "clamps at lo, got %u", (m.editing ? m.edit_val : menu_get(menu_cur_item(&m)->id)));

    /* the 24-bit radio ID must clamp without overflowing */
    { const menu_item *rid = &MI_SYSTEM[1];
      CK(!strcmp(rid->label, "Radio ID"), "System row 2 is Radio ID, got %s", rid->label);
      CK(menu_step(rid, mi_hi(rid), +1) == mi_hi(rid), "radio ID clamps at hi");
      CK(menu_step(rid, mi_lo(rid), -1) == mi_lo(rid), "radio ID clamps at lo");
      CK(menu_step(rid, 0xFFFFFFFFu, +1) == mi_hi(rid), "must not overflow past hi"); }
}

/* ── 5. actions, info, refusals, preemption, depth ─────────────────────────────────────────── */
static void t_misc(void)
{
    menu_ui m; reset(); menu_init(&m);
    menu_open(&m, 0);
    CK(nav_path(&m, "Security", "Pair Radios", 0), "navigated to Pair Radios");
    /* the row only opens the wizard — it keys nothing, so it fires on one press (the wizard's START screen is the
     * deliberate step). The two-OK confirm is proven on Sync Now in t_confirm. */
    menu_key_press(&m, MK_OK, 0);
    CK(g_act_n == 1 && g_last_act_id == ACT_PAIR_WIZARD, "action fired n=%d id=%d", g_act_n, g_last_act_id);
    CK(!m.editing, "an action never enters edit mode");
    CK(g_set_n == 0, "an action must not write a setting");

    /* Navigate by type, not by a press count: stepping until an INFO row is selected is position-independent and will not
     * break the next time the tree grows. The status rows live on System > Status — no settings page carries one. */
    menu_close(&m); menu_open(&m, 0); (void)nav_path(&m, "System", "Status", 0);   /* the live rows */
    { unsigned guard = 0;
      while (menu_cur_item(&m)->type != MI_INFO && guard++ < 16u) menu_key_press(&m, MK_DOWN, 0);
      CK(menu_cur_item(&m)->type == MI_INFO, "found an INFO row on this page"); }
    CK(menu_key_press(&m, MK_OK, 0) == 0, "OK on INFO does nothing");
    CK(!m.editing, "INFO is not editable");

    /* a refused write is counted as refused, and the engine still leaves edit mode */
    reset(); menu_init(&m); g_refuse = 1;
    menu_open(&m, 0); g_fm = 1; (void)nav_path(&m, "Audio", "Squelch Level", 0);   /* its one home (FM) */
    menu_key_press(&m, MK_OK, 0); menu_key_press(&m, MK_UP, 0); menu_key_press(&m, MK_OK, 0);
    CK(m.n_set_rej == 1 && m.n_set_ok == 0, "refusal counted ok=%u rej=%u", m.n_set_ok, m.n_set_rej);
    CK(!m.editing, "leaves edit mode even when refused");

    /* preemption: something with a stronger claim takes the screen */
    reset(); menu_init(&m); menu_open(&m, 0); menu_key_press(&m, MK_OK, 0);
    CK(menu_is_open(&m), "open");
    menu_close(&m);
    CK(!menu_is_open(&m) && !m.editing, "menu_close yields the screen unconditionally");

    /* a closed menu must still be safe to inspect. sp==0 would index st[-1] without the clamp; this reads the accessors on a
     * closed menu deliberately, which is exactly what a forgetful caller would do. It must not read out of bounds and must
     * not report an open menu. */
    CK(m.sp == 0, "closed means sp==0");
    CK(!menu_is_open(&m), "closed");
    CK(menu_cur_page(&m) == &MENU_TREE[0], "closed accessor must clamp to page 0");
    CK(menu_cur_item(&m) == &MENU_TREE[0].items[0], "closed item accessor must clamp");
    CK(m.editing == 0, "closed menu is not editing");
}


/* The other mode's rows are hidden. The cursor, the position count and the digits all count the shown rows, so on a DMR
 * channel the five FM rows are simply not there. Mutant-proven (Makefile): MENU_FAULT_SHOW_OTHER_MODE (counted again),
 * MENU_FAULT_NO_MODE_SKIP (the cursor lands on one). */
static void t_mode_rows(void)
{
    menu_ui m;
    const menu_page *ch = &MENU_TREE[PG_CHANNEL], *au = &MENU_TREE[PG_AUDIO], *qk = &MENU_TREE[PG_QUICK];
    reset(); g_fm = 0; const unsigned nd = mv_n(ch), ad = mv_n(au), qd = mv_n(qk);
    g_fm = 1;          const unsigned nf = mv_n(ch), af = mv_n(au), qf = mv_n(qk);
    CK(nd == 14u && nf == 12u, "★ the Channel page shows 14 rows on DMR and 12 on FM, got %u / %u", nd, nf);
    CK(ad == 6u && af == 7u, "★ Audio shows 6 rows on DMR (no FM mic / squelch / tail; #72 Sound, Mic Gate and the temporary Vocoder test) and 7 on FM (Sound, neither DMR row), got %u / %u", ad, af);
    CK(qd == 4u && qf == 2u, "★ Quick hides its DMR links on FM (a link follows its home row), got %u / %u", qd, qf);

    reset(); g_fm = 0; menu_init(&m); menu_open(&m, 0);           /* ── DMR */
    CK(nav_path(&m, "Channel", "Talk Group", 0), "DMR: found Talk Group");
    menu_key_press(&m, MK_DOWN, 0);
    CK(!strcmp(menu_cur_item(&m)->label, "New Channel"), "★ DMR: DOWN from Talk Group steps past the hidden FM rows, got %s",
       menu_cur_item(&m)->label);
    CK(menu_digit(&m, 6) == 1 && !strcmp(menu_cur_item(&m)->label, "Encryption"), "★ DMR: digit 6 = the 6th SHOWN row, got %s",
       menu_cur_item(&m)->label);

    reset(); g_fm = 1; menu_init(&m); menu_open(&m, 0);           /* ── FM */
    CK(nav_path(&m, "Channel", "Tx Power", 0), "FM: found Tx Power");
    menu_key_press(&m, MK_DOWN, 0);
    CK(!strcmp(menu_cur_item(&m)->label, "Tx Freq"), "★ FM: DOWN from Tx Power steps past the hidden DMR rows, got %s",
       menu_cur_item(&m)->label);
    CK(menu_digit(&m, 6) == 1 && !strcmp(menu_cur_item(&m)->label, "Tx Freq"), "★ FM: digit 6 = Tx Freq, got %s",
       menu_cur_item(&m)->label);
    CK(nav_sel(&m, "Squelch Type"), "FM: found Squelch Type"); menu_key_press(&m, MK_DOWN, 0);
    CK(!strcmp(menu_cur_item(&m)->label, "New Channel"), "★ FM: Squelch Type -> New Channel, got %s", menu_cur_item(&m)->label);
    CK(menu_key_press(&m, MK_UP, 0) == 1 && menu_key_press(&m, MK_OK, 0) == 1 && m.editing, "Squelch Type is editable in FM");

    /* the mode changes under the cursor (Key Func's Switch ChType, the console): the row it sits on is now hidden — OK must
     * not edit it (MENU_FAULT_EDIT_DEAD_ROW) */
    reset(); g_fm = 1; menu_init(&m); menu_open(&m, 0);
    CK(nav_path(&m, "Channel", "Tx Tone", 0), "FM: found Tx Tone");
    g_fm = 0;
    CK(menu_key_press(&m, MK_OK, 0) == 0 && !m.editing, "★ OK on a row the mode just hid does NOT edit");
    CK(g_set_n == 0, "and writes nothing");
}

/* Read-only rows on a settings page are shown, not visited. A page of read-only rows only keeps the cursor on them so it can
 * scroll. Mutant-proven: MENU_FAULT_CURSOR_ON_INFO. */
static void t_info_skip(void)
{
    menu_ui m;
    reset(); g_fm = 0; menu_init(&m); menu_open(&m, 0);
    CK(nav_sel(&m, "Hopping"), "found Hopping"); menu_key_press(&m, MK_OK, 0);
    CK(!strcmp(menu_cur_item(&m)->label, "Take Master"), "★ Hopping opens past the read-only Plan Master, on %s", menu_cur_item(&m)->label);
    menu_key_press(&m, MK_UP, 0);
    CK(!strcmp(menu_cur_item(&m)->label, "Advanced"), "★ UP wraps past Plan Master to the last row, got %s", menu_cur_item(&m)->label);
    CK(menu_digit(&m, 1) == 1 && strcmp(menu_cur_item(&m)->label, "Plan Master"), "★ digit 1 (Plan Master) does not select it");
    CK(m.st[m.sp-1].top == 0u, "★ at the first setting the window still shows Plan Master above it (top %u)", m.st[m.sp-1].top);
    menu_key_press(&m, MK_BACK, 0);
    CK(nav_path(&m, "System", "About", 0), "found About");
    CK(!strcmp(menu_cur_item(&m)->label, "Build"), "★ About (read-only rows only) opens ON its first row, got %s", menu_cur_item(&m)->label);
    menu_key_press(&m, MK_DOWN, 0);
    CK(!strcmp(menu_cur_item(&m)->label, "Built"), "★ ...and the cursor walks them, got %s", menu_cur_item(&m)->label);
}

/* The Quick page holds links: each is its home row — label, value, edit — and every link has a home. */
static void t_links(void)
{
    menu_ui m; unsigned links = 0;
    for (unsigned pi = 0; pi < PG__COUNT; pi++)
        for (unsigned ii = 0; ii < MENU_TREE[pi].n; ii++) {
            const menu_item *it = &MENU_TREE[pi].items[ii];
            if (it->type != MI_LINK) continue;
            links++;
            const menu_item *h = mi_res(it);
            CK(h != it && h->type != MI_LINK && h->id == it->id && h >= MENU_TREE[it->sub].items
               && h < MENU_TREE[it->sub].items + MENU_TREE[it->sub].n, "★ link %u/%u resolves to a row on its home page", pi, ii);
        }
    CK(links == 4u, "the Quick page's four links (operator 2026-11-22), found %u", links);
    reset(); g_fm = 0; g_val[SET_TX_POWER] = 2u; menu_init(&m); menu_open(&m, 0);
    CK(nav_path(&m, "Quick", "Tx Power", 0), "★ Quick > Tx Power is labelled as its home row");
    CK(menu_key_press(&m, MK_OK, 0) == 1 && m.editing && m.edit_val == 2u, "★ ...and edits it, seeded from the setting (got %u)", m.edit_val);
    menu_key_press(&m, MK_UP, 0); menu_key_press(&m, MK_OK, 0);
    CK(g_last_set_id == SET_TX_POWER && g_last_set_val == 3u, "★ ...and writes THE setting, got id %d val %u", g_last_set_id, g_last_set_val);
}

/* An edit belongs to the channel it started on: the channel changes under it (g_chan_gen — chan_select) and it is cancelled,
 * never committed into the new channel. The control (no change) commits. Mutant-proven: MENU_FAULT_EDIT_KEEPS_STALE. */
static void t_edit_chan_change(void)
{
    menu_ui m;
    reset(); g_fm = 0; menu_init(&m); menu_open(&m, 0);
    CK(nav_path(&m, "Channel", "Colour Code", 0), "found Colour Code");
    menu_key_press(&m, MK_OK, 0); menu_key_press(&m, MK_UP, 0);
    g_chan_gen++;                                             /* `chan 9` from the console, under the open edit */
    menu_key_press(&m, MK_OK, 0);
    CK(g_set_n == 0 && !m.editing && m.n_cancel == 1u, "★ the old channel's edit is CANCELLED, not written (sets %u cancels %u)",
       g_set_n, m.n_cancel);
    menu_key_press(&m, MK_OK, 0); menu_key_press(&m, MK_UP, 0); menu_key_press(&m, MK_OK, 0);   /* control: no change under it */
    CK(g_set_n == 1u && g_last_set_id == SET_COLOUR_CODE, "control: an edit on an unchanged channel commits (sets %u)", g_set_n);
}

/* ── 6. scroll window and wrap-safe timeout ────────────────────────────────────────────────── */
static void t_scroll_and_wrap(void)
{
    menu_ui m; reset(); menu_init(&m);
    menu_open(&m, 0); (void)nav_path(&m, "Channel", 0);
    for (unsigned i = 0; i < MENU_TREE[PG_CHANNEL].n; i++) {
        /* the window is in shown positions (mv_pos): the cursor's position, not its item index */
        const unsigned p = mv_pos(&MENU_TREE[PG_CHANNEL], m.st[m.sp-1].sel);
        CK(p >= m.st[m.sp-1].top && p < (unsigned)m.st[m.sp-1].top + MENU_ROWS,
           "selection %u outside the window [%u,%u)", p, m.st[m.sp-1].top, m.st[m.sp-1].top + MENU_ROWS);
        menu_key_press(&m, MK_DOWN, 0);
    }
    /* the inactivity timer must survive the 32-bit millisecond rollover. The hazard is now_ms not yet wrapped while
     * t_key + EXIT_MS has — same shape as the call FSM's. */
    reset(); menu_init(&m);
    { uint32_t near = 0xFFFFFF00u;
      menu_open(&m, near);
      CK(menu_tick(&m, near + 0x10u) == 0, "must not exit 16 ms in, across the wrap");
      CK(menu_is_open(&m), "still open");
      CK(menu_tick(&m, near + MENU_EXIT_MS) == 1, "must exit on time across the wrap"); }
}

/* ── 7. the renderer's value formatter. The compiler's unused-function list is a lost-wiring detector (R-C6): renderer-facing
 * code with no coverage shows up there. */
static void t_value_label(void)
{
    unsigned pi, ii, k;
    /* every enumerated value in the whole tree must render to a non-empty label */
    for (pi = 0; pi < PG__COUNT; pi++)
        for (ii = 0; ii < MENU_TREE[pi].n; ii++) {
            const menu_item *it = &MENU_TREE[pi].items[ii];
            if (it->type != MI_BOOL && it->type != MI_ENUM) {
                CK(menu_value_label(it, 0) == 0, "%s: non-enum must have no label", it->label);
                continue;
            }
            for (k = 0; k < it->nopt; k++) {
                const char *L = menu_value_label(it, k);
                CK(L && L[0], "%s value %u renders blank", it->label, k);
            }
            /* out of range must return 0, never read past the table */
            CK(menu_value_label(it, it->nopt) == 0, "%s: out-of-range value must not render",
               it->label);
            CK(menu_value_label(it, 0xFFFFFFFFu) == 0, "%s: huge value must not render", it->label);
        }
    /* the labels promised to the operator, from the stock vocabulary — by name, not index: an index-based assertion follows a
     * moved row into the wrong one. */
    { const menu_item *beep = 0;
      for (unsigned pi = 0; pi < PG__COUNT && !beep; pi++)
        for (unsigned ii = 0; ii < MENU_TREE[pi].n; ii++)
          if (!strcmp(mi_res(&MENU_TREE[pi].items[ii])->label, "Key Tone")) { beep = &MENU_TREE[pi].items[ii]; break; }
      CK(beep != 0, "Key Tone (stock's name for the beep) exists somewhere in the tree");
      if (beep) { CK(!strcmp(menu_value_label(beep, 0), "Off"), "Beep 0 = Off");
                  CK(!strcmp(menu_value_label(beep, 1), "On"),  "Beep 1 = On"); } }
    { const menu_item *enc = 0;   /* by name: Encryption is a Channel row (Security's first row is Pair Radios) */
      for (unsigned ii = 0; ii < MENU_TREE[PG_CHANNEL].n; ii++)
          if (!strcmp(mi_res(&MENU_TREE[PG_CHANNEL].items[ii])->label, "Encryption")) enc = &MENU_TREE[PG_CHANNEL].items[ii];
      CK(enc && menu_value_label(enc, 1) && !strcmp(menu_value_label(enc, 1), "On"), "Encryption 1 = On"); }
    /* an INFO row has no enumerated value at all — and menu_value_label must return 0, not a dangling pointer. By name: the
     * Pair Radios action row */
    { const menu_item *pr = 0;
      for (unsigned ii = 0; ii < sizeof MI_SECURITY / sizeof MI_SECURITY[0]; ii++)
        if (!strcmp(MI_SECURITY[ii].label, "Pair Radios")) pr = &MI_SECURITY[ii];
      CK(pr != 0, "Pair Radios exists in Security");
      if (pr) CK(menu_value_label(pr, 0) == 0, "an INFO row renders no value label"); }
    { const menu_item *cr = 0;   /* the Clear RX row's labels */
      for (unsigned ii = 0; ii < sizeof MI_HOPADV / sizeof MI_HOPADV[0]; ii++)   /* Hopping > Advanced */
        if (!strcmp(MI_HOPADV[ii].label, "Clear RX")) cr = &MI_HOPADV[ii];
      CK(cr != 0 && !strcmp(menu_value_label(cr, 0), "Always relay") && !strcmp(menu_value_label(cr, 1), "Stock"),
         "★ #360 Clear RX = Always relay / Stock"); }
}

/* ── 8. conditions the shipped tree cannot reach, so the engine is driven to them directly. The tree is 3 deep against a
 * 6-deep stack, and its widest page is 5 rows against a 6-row window — so neither the depth guard nor the scroll window is
 * exercised by any key sequence. A guard that the fixtures cannot reach is not a tested guard. */
static void t_unreachable_by_tree(void)
{
    menu_ui m; reset(); menu_init(&m);

    /* depth guard: fill the stack, then try to descend once more */
    menu_open(&m, 0);
    m.sp = MENU_DEPTH;
    m.st[MENU_DEPTH-1].page = PG_MAIN;          /* item 0 is a submenu */
    m.st[MENU_DEPTH-1].sel  = 0;
    CK(menu_cur_item(&m)->type == MI_SUBMENU, "precondition: on a submenu item");
    CK(menu_key_press(&m, MK_OK, 0) == 0, "descending past the stack must be refused");
    CK(m.sp == MENU_DEPTH, "stack must not grow past %u, got %u", MENU_DEPTH, m.sp);
    CK(m.n_deep == 1, "refusal counted, got %u", m.n_deep);

    /* scroll window: drive the cursor over every shown row of a page longer than the window, both ways, and assert the
     * invariant every time — in shown positions (mv_pos), the window's unit; the Channel page is 14 shown rows on DMR */
    { reset(); menu_init(&m); menu_open(&m, 0); g_fm = 0;
      m.sp = 2; m.st[1].page = PG_CHANNEL; m.st[1].top = 0;
      const menu_page *cp = &MENU_TREE[PG_CHANNEL];
      CK(mv_n(cp) > MENU_ROWS, "precondition: a page longer than the window (%u shown)", mv_n(cp));
      for (unsigned pass = 0; pass < 2u; pass++)
          for (unsigned k = 0; k < cp->n; k++) {
              const unsigned sel = pass ? cp->n - 1u - k : k;
              if (!menu_row_shown(&cp->items[sel])) continue;
              m.st[1].sel = (uint8_t)sel; menu_scroll(&m);
              const unsigned p = mv_pos(cp, sel), top = m.st[1].top;
              CK(p >= top && p < top + MENU_ROWS, "sel %u (shown %u) outside the window [%u,%u)", sel, p, top, top + MENU_ROWS);
          } }
}

/* 9. Digit entry — the joiner types a 6-digit pairing code, which is unusable one UP-press at a time. Reuses the edit
 * scratch, so commit/cancel behave identically to a stepped value. */
static void t_digits(void)
{
    menu_ui m; reset(); menu_init(&m);
    g_val[SET_SQUELCH] = 0;
    menu_open(&m, 0);
    g_fm = 1; CK(nav_path(&m, "Audio", "Squelch Level", 0), "navigated to Squelch");

    /* A digit outside an edit jumps to that row (1 = first row) and is therefore consumed (falling through would only reach
     * panel.inc.c's unbound-key path). Audio in FM: Mic Level DMR, Mic Level FM, Squelch Level, Key Tone, Roger Beep,
     * Squelch Tail — the cursor is walked back to Squelch before the edit-mode probes below. */
    CK(menu_digit(&m, 4) == 1, "★ a digit in LIST mode jumps, and is consumed");
    CK(m.st[m.sp-1].sel == 3u, "digit 4 selects the FOURTH row, got %u", m.st[m.sp-1].sel);
    CK(menu_digit(&m, 9) == 1, "★ an out-of-range digit is consumed, not leaked");
    CK(m.st[m.sp-1].sel == 3u, "out of range must not move the cursor, got %u", m.st[m.sp-1].sel);
    CK(menu_digit(&m, 0) == 0, "★ 0 is not a row — it still falls through");
    CK(menu_digit(&m, 3) == 1, "jump back to Squelch");
    CK(m.st[m.sp-1].sel == 2u && !strcmp(menu_cur_item(&m)->label, "Squelch Level"), "Squelch Level is Audio's third row, got %u", m.st[m.sp-1].sel);

    menu_key_press(&m, MK_OK, 0);                                 /* enter edit */
    CK(menu_digit(&m, 7) == 1, "consumed while editing");
    CK(m.edit_val == 7u, "typed 7, got %u", m.edit_val);
    CK(g_set_n == 0, "typing must not write — only OK commits");
    /* 7 then 9 would be 79, past hi=9 ⇒ start over at 9, not silently clamp to 9 from 79 */
    CK(menu_digit(&m, 9) == 1, "consumed");
    CK(m.edit_val == 9u, "★ past the ceiling restarts at the new digit, got %u", m.edit_val);
    menu_key_press(&m, MK_OK, 0);
    CK(g_last_set_val == 9u, "committed %u", g_last_set_val);

    /* a 6-digit code into a wide field, the joiner's actual case */
    { const menu_item *rid = &MI_SYSTEM[1];                          /* Radio ID, hi = 16776415 */
      reset(); menu_init(&m); menu_open(&m, 0);
      CK(nav_path(&m, "System", "Radio ID", 0), "navigated to Radio ID");
      menu_key_press(&m, MK_OK, 0);
      for (const char *d = "123456"; *d; d++) CK(menu_digit(&m, (uint8_t)(*d-'0')) == 1, "digit %c", *d);
      CK(m.edit_val == 123456u, "★ typed 123456, got %u", m.edit_val);
      CK(mi_hi(rid) >= 123456u, "the field is wide enough"); }

    /* The first digit replaces a non-zero current value. Every digit test above starts from reset()'s 0, where appending
     * and replacing are the same thing. */
    { reset(); g_val[SET_RADIO_ID] = 1234567u; menu_init(&m); menu_open(&m, 0);
      CK(nav_path(&m, "System", "Radio ID", 0), "navigated to Radio ID");
      menu_key_press(&m, MK_OK, 0);
      CK(m.edit_val == 1234567u, "edit seeds from the current ID, got %u", m.edit_val);
      for (const char *d = "5678"; *d; d++) (void)menu_digit(&m, (uint8_t)(*d-'0'));
      CK(m.edit_val == 5678u, "★ typing 5678 over 1234567 gives 5678 (not appended), got %u", m.edit_val);
      menu_key_press(&m, MK_OK, 0);
      CK(g_last_set_val == 5678u, "committed %u", g_last_set_val);
      /* a second edit is fresh again */
      menu_key_press(&m, MK_OK, 0); (void)menu_digit(&m, 9);
      CK(m.edit_val == 9u, "★ the next edit's first digit replaces too, got %u", m.edit_val); }
    { reset(); g_val[SET_SQUELCH] = 5u; menu_init(&m); menu_open(&m, 0);
      g_fm = 1; CK(nav_path(&m, "Audio", "Squelch Level", 0), "navigated to Squelch");
      menu_key_press(&m, MK_OK, 0); (void)menu_digit(&m, 3);
      CK(m.edit_val == 3u, "★ Squelch 5 + digit 3 = 3, got %u", m.edit_val); }

    /* enums are stepped, not typed */
    reset(); menu_init(&m); menu_open(&m, 0);
    (void)nav_path(&m, "Channel", "Tx Power", 0);
    menu_key_press(&m, MK_OK, 0);
    CK(menu_digit(&m, 3) == 0, "★ an enum must not accept typed digits");
    CK(menu_digit(&m, 99) == 0, "a non-digit is refused");
}

/* 10. Multi-tap text entry. Typing a name is the one interaction where a wrong edge case is immediately infuriating, so
 * every boundary is asserted: advance-in-place, set wrap, the timeout that starts a new character, a different key
 * settling the previous one, backspace, and the length limit refusing rather than wrapping. */
static void t_text(void)
{
    menu_text_t t;

    /* first press = first letter of the set; a second press advances in place, it does not append */
    menu_text_begin(&t, 0);
    CK(t.len == 0 && t.buf[0] == 0, "starts empty");
    menu_text_key(&t, 2, 1000);  CK(!strcmp(t.buf, "A"), "2 -> A, got %s", t.buf);
    menu_text_key(&t, 2, 1100);  CK(!strcmp(t.buf, "B"), "★ 22 -> B in place, got %s", t.buf);
    menu_text_key(&t, 2, 1200);  CK(!strcmp(t.buf, "C"), "222 -> C, got %s", t.buf);
    menu_text_key(&t, 2, 1300);  CK(!strcmp(t.buf, "2"), "2222 -> the digit, got %s", t.buf);
    menu_text_key(&t, 2, 1400);  CK(!strcmp(t.buf, "A"), "★ the set WRAPS, got %s", t.buf);

    /* a different key settles the previous character and starts a new one */
    menu_text_begin(&t, 0);
    menu_text_key(&t, 4, 1000);                       /* G */
    menu_text_key(&t, 6, 1010);                       /* M — immediately, no timeout needed */
    CK(!strcmp(t.buf, "GM"), "★ a different key starts a NEW char, got %s", t.buf);

    /* the same key after the timeout also starts a new character */
    menu_text_begin(&t, 0);
    menu_text_key(&t, 2, 1000);
    menu_text_key(&t, 2, 1000u + MENU_TAP_MS + 1u);
    CK(!strcmp(t.buf, "AA"), "★ same key after the window -> a new char, got %s", t.buf);

    /* and the tick settles it, so a later same-key press is a new char even without a gap in calls */
    menu_text_begin(&t, 0);
    menu_text_key(&t, 5, 1000);
    CK(menu_text_tick(&t, 1000u + MENU_TAP_MS - 1u) == 0, "tick must not settle early");
    CK(menu_text_tick(&t, 1000u + MENU_TAP_MS) == 1, "tick settles on time");
    menu_text_key(&t, 5, 1000u + MENU_TAP_MS + 1u);
    CK(!strcmp(t.buf, "JJ"), "★ after a settle, the same key appends, got %s", t.buf);

    /* punctuation — only what a radio name may hold (rid_write_cfg: 0-9 A-Z a-z - _) */
    menu_text_begin(&t, 0);
    menu_text_key(&t, 0, 1000);  CK(!strcmp(t.buf, "_"), "0 -> '_', got [%s]", t.buf);
    menu_text_key(&t, 1, 2000);  CK(!strcmp(t.buf, "_-"), "1 -> '-', got [%s]", t.buf);
    { int bad = 0;                                       /* every T9 character is one the store keeps */
      for (int k = 0; k < 10; k++) for (const char *c = MENU_T9[k]; *c; c++)
          if (!((*c>='0'&&*c<='9')||(*c>='A'&&*c<='Z')||*c=='-'||*c=='_')) bad++;
      CK(bad == 0, "★ U11 the keypad offers only storable name characters (%d not)", bad); }

    /* backspace, and it must settle — otherwise the next same-key press would edit a deleted char */
    menu_text_begin(&t, 0);
    menu_text_key(&t, 2, 1000);  menu_text_key(&t, 3, 1010);      /* "AD" */
    CK(menu_text_backspace(&t) == 1, "backspace");
    CK(!strcmp(t.buf, "A"), "one char removed, got %s", t.buf);
    menu_text_key(&t, 3, 1020);
    CK(!strcmp(t.buf, "AD"), "★ after backspace the same key APPENDS, got %s", t.buf);
    menu_text_backspace(&t); menu_text_backspace(&t);
    CK(t.len == 0, "emptied");
    CK(menu_text_backspace(&t) == 0, "backspace on empty is a no-op");

    /* the length limit refuses — it must not wrap, truncate silently, or corrupt the NUL */
    menu_text_begin(&t, 0);
    for (unsigned i = 0; i < MENU_TEXT_MAX; i++) menu_text_key(&t, 7, 1000u + i * 1000u);
    CK(t.len == MENU_TEXT_MAX, "filled to %u", t.len);
    CK(menu_text_key(&t, 8, 99000) == 0, "★ a full buffer REFUSES a new char");
    CK(t.len == MENU_TEXT_MAX, "length unchanged, got %u", t.len);
    CK(t.buf[MENU_TEXT_MAX] == 0, "★ the NUL survives a refused keypress");
    /* but editing the last character in place must still work when full */
    CK(menu_text_key(&t, 7, 99000) == 0, "a settled full buffer refuses");

    /* seeding from an existing value, and over-long seed is clamped */
    menu_text_begin(&t, "BASE");
    CK(!strcmp(t.buf, "BASE") && t.len == 4, "seeded, got %s", t.buf);
    menu_text_begin(&t, "ABCDEFGHIJKLMNOPQRSTUVWXYZ");
    CK(t.len == MENU_TEXT_MAX && t.buf[MENU_TEXT_MAX] == 0,
       "★ an over-long seed is clamped to %u, got %u", MENU_TEXT_MAX, t.len);

    /* wrap-safe timing across the 32-bit millisecond rollover */
    { uint32_t near = 0xFFFFFF00u;
      menu_text_begin(&t, 0);
      menu_text_key(&t, 2, near);
      menu_text_key(&t, 2, near + 100u);
      CK(!strcmp(t.buf, "B"), "★ advance works across the wrap, got %s", t.buf);
      /* measure from the last tap (near+100), not from `near`: near+MENU_TAP_MS+1 is only 701 ms after the tap — still
       * inside the window. */
      menu_text_key(&t, 2, near + 100u + MENU_TAP_MS + 1u);
      CK(!strcmp(t.buf, "BA"), "★ the window expires correctly across the wrap, got %s", t.buf); }
}

/* 11. MI_TEXT through the engine: seed from current, type, commit / cancel. */
static void t_text_item(void)
{
    menu_ui m; reset(); menu_init(&m);
    menu_open(&m, 0);
    CK(nav_path(&m, "System", "Radio Name", 0), "navigated to Radio Name");
    CK(menu_cur_item(&m)->type == MI_TEXT, "it is a text item");

    menu_key_press(&m, MK_OK, 0);
    CK(m.editing == 2, "★ OK on a text item enters TEXT edit (editing=%u)", m.editing);
    CK(!strcmp(m.txt.buf, "OLD"), "★ seeded from the CURRENT text, got %s", m.txt.buf);
    CK(g_set_text_n == 0, "entering edit must not write");

    /* type "AB": 2 then 2 again (advance), then 2 after the window (new char) */
    CK(menu_digit(&m, 2) == 1, "digit routed to the text scratch");
    CK(!strcmp(m.txt.buf, "OLDA"), "appended A, got %s", m.txt.buf);
    CK(menu_digit(&m, 2) == 1, "advance");
    CK(!strcmp(m.txt.buf, "OLDB"), "★ advanced in place, got %s", m.txt.buf);
    CK(menu_backspace(&m) == 1, "* backspaces");
    CK(!strcmp(m.txt.buf, "OLD"), "back to OLD, got %s", m.txt.buf);
    CK(g_set_text_n == 0, "still no write");

    menu_digit(&m, 4);                                   /* G */
    menu_key_press(&m, MK_OK, 0);                        /* commit */
    CK(m.editing == 0, "commit leaves edit mode");
    CK(g_set_text_n == 1, "★ exactly one text write, got %d", g_set_text_n);
    CK(!strcmp(g_text, "OLDG"), "★ committed %s", g_text);

    /* cancel must not write */
    menu_key_press(&m, MK_OK, 0);
    menu_digit(&m, 9); menu_digit(&m, 9);
    CK(menu_key_press(&m, MK_BACK, 0) == 1, "cancel");
    CK(g_set_text_n == 1, "★ cancel must NOT write (still %d)", g_set_text_n);
    CK(!strcmp(g_text, "OLDG"), "★ the stored text is unchanged, got %s", g_text);

    /* UP/DOWN must not corrupt the text while typing */
    menu_key_press(&m, MK_OK, 0);
    CK(menu_key_press(&m, MK_UP, 0) == 0, "UP does nothing while typing");
    CK(!strcmp(m.txt.buf, "OLDG"), "text untouched by UP, got %s", m.txt.buf);
    menu_key_press(&m, MK_BACK, 0);

    /* the inactivity timeout is a cancel here too */
    menu_key_press(&m, MK_OK, 0); menu_digit(&m, 5);
    CK(menu_tick(&m, MENU_EXIT_MS + 10u) == 1, "timeout closes");
    CK(g_set_text_n == 1, "★ an abandoned text edit must NOT write");
}

/* ── 13. The confirm step. A safety mechanism, so it is proven rather than assumed. ─────────────────── */
static void t_confirm(void)
{
    menu_ui m; reset(); menu_init(&m); menu_open(&m, 0);
    /* Sync Now keys the PA from one row. (Tools > Radio Check opens a screen and keys nothing, so it carries no
     * confirm.) */
    CK(nav_path(&m, "System", "Time & GPS", "Sync Now", 0), "navigated to Sync Now");

    /* Arm -> cancel by a non-OK key. The action must not run, and the key must not also navigate: a keypress that both
     * cancels and moves leaves the operator unable to tell what happened. */
    uint8_t sel_before = m.st[m.sp-1].sel;
    menu_key_press(&m, MK_OK, 0);
    CK(m.confirming && m.n_armed == 1, "the first OK arms (confirming=%u)", m.confirming);
    menu_key_press(&m, MK_DOWN, 0);
    CK(!m.confirming, "★ any other key cancels the arm");
    CK(g_act_n == 0, "★ a cancelled arm must NOT have fired the action");
    CK(m.st[m.sp-1].sel == sel_before, "★ the cancelling key is CONSUMED — it must not also navigate");
    CK(m.n_cancel == 1, "the cancel is counted");

    /* BACK must cancel the arm, not leave the page — otherwise the operator loses their place and cannot tell whether the
     * action ran. */
    uint8_t sp_before = m.sp;
    menu_key_press(&m, MK_OK, 0);   CK(m.confirming, "armed again");
    menu_key_press(&m, MK_BACK, 0);
    CK(!m.confirming && m.sp == sp_before, "★ BACK cancels the arm and does NOT leave the page");
    CK(g_act_n == 0, "still not fired");

    /* Arm -> confirm. Two OKs fire it exactly once. */
    menu_key_press(&m, MK_OK, 0);
    menu_key_press(&m, MK_OK, 0);
    CK(g_act_n == 1 && g_last_act_id == ACT_SYNC_NOW, "★ two OKs fire it once (n=%d)", g_act_n);
    CK(!m.confirming, "★ the arm is cleared after firing — a third OK must re-arm, not re-fire");
    menu_key_press(&m, MK_OK, 0);
    CK(g_act_n == 1 && m.confirming, "★ the next OK ARMS again rather than firing a second time");

    /* a digit while armed cancels too, and is consumed — it must not move the selection with the arm still set (the next
     * OK would fire a different, unarmed row) */
    reset(); menu_init(&m); menu_open(&m, 0);
    CK(nav_path(&m, "System", "Time & GPS", "Sync Now", 0), "navigated to Sync Now (U7-2)");
    sel_before = m.st[m.sp-1].sel;
    menu_key_press(&m, MK_OK, 0);  CK(m.confirming, "armed (U7-2)");
    (void)menu_digit(&m, (uint8_t)(sel_before == 0u ? 2u : 1u));
    CK(!m.confirming, "★ #337 U7-2 a digit left the arm set");
    CK(m.st[m.sp-1].sel == sel_before, "★ #337 U7-2 the cancelling digit also moved the selection");
    menu_key_press(&m, MK_OK, 0);
    CK(g_act_n == 0 && m.confirming, "★ #337 U7-2 the OK after a digit fired instead of re-arming (n=%d)", g_act_n);

    /* An action without the flag still fires on one press: the confirm must be opt-in, or it becomes noise on every
     * action and operators learn to press through it. */
    reset(); menu_init(&m); menu_open(&m, 0);
    CK(nav_path(&m, "System", "About", "Logo", 0), "navigated to an unflagged action");   /* Logo is on About */
    menu_key_press(&m, MK_OK, 0);
    CK(g_act_n == 1 && !m.confirming, "★ an UNFLAGGED action still fires on ONE press (n=%d)", g_act_n);
}

/* ── 14. every action that transmits or seizes shared state must carry the flag ─────────────────────── */
static void t_dangerous_actions_are_flagged(void)
{
    /* Walking the tree, not a hand-kept list: a new dangerous row added to any page is caught. */
    static const uint8_t DANGEROUS[] = { ACT_SYNC_NOW /* keys the PA */, ACT_PLAN_PUSH /* keys the PA */ };
    /* ACT_RADIO_CHECK is not listed: it opens the Radio Check screen and keys nothing (the PTT and the screen's own keys do).
     * ACT_PAIR_START keys the PA too, and is deliberately not a row: only the Pair Radios wizard fires it, from its START
     * screen, which says it transmits. A row carrying it would key on one press — so its absence is pinned. */
    for (unsigned p = 0; p < PG__COUNT; p++)
        for (unsigned i = 0; i < MENU_TREE[p].n; i++)
            CK(!(MENU_TREE[p].items[i].type == MI_ACTION && MENU_TREE[p].items[i].id == ACT_PAIR_START),
               "★ ACT_PAIR_START must not be a menu row (\"%s\") — only the wizard's START fires it", MENU_TREE[p].items[i].label);
    for (unsigned p = 0; p < PG__COUNT; p++)
        for (unsigned i = 0; i < MENU_TREE[p].n; i++)
            CK(!(MENU_TREE[p].items[i].type == MI_ACTION && MENU_TREE[p].items[i].id == ACT_RADIO_CHECK && MENU_TREE[p].items[i].confirm),
               "★ #78 Radio Check opens a screen: a confirm step in front of it would be a press that does nothing");
    for (unsigned d = 0; d < sizeof DANGEROUS / sizeof DANGEROUS[0]; d++) {
        int found = 0;
        for (unsigned p = 0; p < PG__COUNT; p++)
            for (unsigned i = 0; i < MENU_TREE[p].n; i++) {
                const menu_item *it = &MENU_TREE[p].items[i];
                if (it->type != MI_ACTION || it->id != DANGEROUS[d]) continue;
                found = 1;
                CK(it->confirm, "★ action id %u (\"%s\") TRANSMITS or seizes shared state and MUST "
                                "carry confirm — without it one keypress keys the PA", it->id, it->label);
            }
        CK(found, "dangerous action id %u is not in the tree — update this list", DANGEROUS[d]);
    }
}

int main(void)
{
    t_mode_rows(); t_info_skip(); t_links(); t_edit_chan_change();
    t_text(); t_text_item(); t_tree(); t_nav(); t_edit_commit(); t_edit_cancel_never_writes(); t_digits();
    t_stepping(); t_misc(); t_scroll_and_wrap(); t_value_label(); t_unreachable_by_tree();
    t_confirm(); t_dangerous_actions_are_flagged();
    if (fails) { printf("menuhost: %d FAILED\n", fails); return 1; }
    printf("menuhost: all checks passed (%u pages, %u settings, %u actions)\n",
           (unsigned)PG__COUNT, (unsigned)SET__COUNT - 1u, (unsigned)ACT__COUNT - 1u);
    return 0;
}

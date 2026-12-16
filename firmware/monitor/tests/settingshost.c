/* settingshost — host self-check of the settings chokepoint (settings.inc.c + menu.inc.c together).
 *
 * menuhost stubs the chokepoint to test the engine; this tests the real one: that bounds come from the menu tree (not a
 * second table), that a value the control could never produce is refused, that every accepted change reaches the command
 * queue exactly once, and that a full queue refuses rather than dropping — a silently dropped setting is the failure mode
 * the every-write-is-checked rule exists to prevent (R-C2). */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "menu.inc.c"
/* radio_id.inc.c owns the radio name and its flash write; these tests do not include it */
static char g_rid_name_stub[24] = "RADIO";
static void rid_get_name(char *out, unsigned max)
{ unsigned i=0; if(!max) return; while(g_rid_name_stub[i] && i+1<max){ out[i]=g_rid_name_stub[i]; i++; } out[i]=0; }
/* Deliberately permissive. The real radio_id.inc.c also refuses an empty name (defence in depth), but a stub that
 * re-implements the guard under test hides it: removing settings.inc.c's refusal would change nothing, because the stub
 * refused anyway. The stub accepts what it is given so the layer being tested is the one that decides. */
static int rid_set_name(const char *s)
{ if(!s) return 1; unsigned i=0; while(s[i] && i<23u){ g_rid_name_stub[i]=s[i]; i++; } g_rid_name_stub[i]=0; return 1; }

#include "chan_name_stub.h"   /* the channel name seam */
#include "settings.inc.c"

static int fails;
#define CK(c, ...) do{ if(!(c)){ printf("  FAIL %s:%d ", __func__, __LINE__); \
                                 printf(__VA_ARGS__); printf("\n"); fails++; } }while(0)

/* every setting id in the enum must be owned by exactly one control in the tree — an id with no control is unreachable,
 * and an id with two is two controls fighting over one value.
 * The invariant that makes the type filter belt-and-braces: setting ids and action ids share one `id` field; they are
 * safe only because the ranges cannot overlap. Pinned here, because the whole argument for the lookup being unambiguous
 * rests on it. */
static void t_id_spaces_disjoint(void)
{
    CK(SET__COUNT <= ACT_BASE, "setting ids (max %u) must stay below ACT_BASE (0x%02x)",
       (unsigned)SET__COUNT - 1u, (unsigned)ACT_BASE);
    CK(ACT_BASE > SET_NONE, "ACT_BASE must not collide with SET_NONE");
    for (unsigned a = ACT_BASE; a < ACT__END; a++)
        CK(a >= SET__COUNT, "action id 0x%02x collides with the setting range", a);
    /* and no control in the tree may carry an id from the wrong space */
    for (unsigned pi = 0; pi < PG__COUNT; pi++)
        for (unsigned ii = 0; ii < MENU_TREE[pi].n; ii++) {
            const menu_item *it = &MENU_TREE[pi].items[ii];
            if (it->type == MI_ACTION)
                CK(it->id >= ACT_BASE && it->id < ACT__END,
                   "%s: action id 0x%02x outside the action space", it->label, it->id);
            else if (it->type==MI_BOOL||it->type==MI_ENUM||it->type==MI_U32)
                CK(it->id > SET_NONE && it->id < SET__COUNT,
                   "%s: setting id %u outside the setting space", it->label, it->id);
        }
}

static void t_ids_covered(void)
{
    for (unsigned id = 1; id < SET__COUNT; id++) {
        unsigned n = 0;
        /* the one id with no menu control, on purpose: the volume knob owns the level (as on the stock radio); a menu row
         * that the knob's next poll undid would be wrong. Its id stays (prefs layout) and menu_set refuses it — asserted
         * below. Any other id with no control is still a failure. */
        if (id == SET_VOLUME) {
            CK(set_bounds((uint8_t)id) == 0, "SET_VOLUME must have NO tree control (the knob owns it)");
            continue;
        }
        /* SET_BFH_CLPARK (Hopping > Carrier Park) was retired 2026-12-14 (#70): its id stays so the prefs layout keeps
         * every id after it, but nothing may set it — no row, no bounds (settingsstorehost t_clpark_retired: menu_set
         * refuses it, a stored value is skipped). The Makefile's SETTINGS_RETIRED_MUT puts the row back in a copy of
         * menu.inc.c, and that build must FAIL here. */
        if (id == SET_BFH_CLPARK) {
            CK(set_bounds((uint8_t)id) == 0, "★ #70 the retired Carrier Park id has NO control (no row, no bounds)");
            continue;
        }
        /* SET_CLEAR_RX reuses the slot of a retired pairing-code setting (a row, an apply, persisted); the pairing code has
         * no path but the wizard's ACT_PAIR_JOIN — a 6-digit value through this id is out of range. */
        if (id == SET_CLEAR_RX) {
            CK(set_bounds((uint8_t)id) != 0, "★ #360 SET_CLEAR_RX has its tree row");
            CK(menu_set((uint8_t)id, 123456u) == 0, "★ #360 a pairing code through the old slot is refused (out of range)");
        }
        /* every id has a row, so none is exempt (an appended id with no row would be refused by menu_set). */
        const menu_item *first = 0;
        for (unsigned pi = 0; pi < PG__COUNT; pi++)
            for (unsigned ii = 0; ii < MENU_TREE[pi].n; ii++) {
                const menu_item *it = &MENU_TREE[pi].items[ii];
                if (it->id == id && (it->type==MI_BOOL||it->type==MI_ENUM||it->type==MI_U32||it->type==MI_TEXT)) {
                    n++;
                    /* the Quick page repeats a few rows (Encryption, Mic Level, Freq Hop). A repeat is allowed only if it
                     * validates identically — set_bounds() returns the first, so a second row with other bounds would draw
                     * one range and enforce another. */
                    if (!first) first = it;
                    else CK(it->type == first->type && it->nopt == first->nopt && it->opts == first->opts &&
                            mi_lo(it) == mi_lo(first) && mi_hi(it) == mi_hi(first) && mi_step(it) == mi_step(first) && it->modes == first->modes,
                            "setting id %u: row '%s' does not match row '%s' (type/options/bounds/mode)", id,
                            it->label, first->label);
                }
            }
        /* a setting whose row is a composite view (Freq Hop, Burst FH -> the Hopping row) or hidden (Bluetooth) is still a
         * setting: MENU_ROWLESS is its control (menu_set validates against it) */
        for (unsigned k = 0; k < sizeof MENU_ROWLESS / sizeof MENU_ROWLESS[0]; k++) n += MENU_ROWLESS[k].id == id;
        CK(n >= 1, "setting id %u is owned by %u controls (want at least 1)", id, n);
        /* A text setting legitimately has no numeric bounds — set_bounds only describes BOOL/ENUM/U32. Requiring bounds for
         * every id would force a fake range onto a name. */
        { int is_text = 0;
          for (unsigned pi = 0; pi < PG__COUNT; pi++)
            for (unsigned ii = 0; ii < MENU_TREE[pi].n; ii++)
              if (MENU_TREE[pi].items[ii].id == id && MENU_TREE[pi].items[ii].type == MI_TEXT) is_text = 1;
          if (!is_text) CK(set_bounds((uint8_t)id) != 0, "set_bounds(%u) found nothing", id); }
    }
    CK(set_bounds(SET_NONE) == 0, "SET_NONE must have no bounds");
    CK(set_bounds(SET__COUNT) == 0, "an out-of-range id must have no bounds");
    CK(set_bounds(255) == 0, "a wild id must have no bounds");
}

static void t_bounds_from_tree(void)
{
    settings_init();
    /* Squelch is 0..9 in the tree; 10 is out of range and must be refused here, not clamped */
    CK(menu_set(SET_SQUELCH, 9u) == 1, "9 is in range");
    CK(menu_set(SET_SQUELCH, 10u) == 0, "10 must be REFUSED");
    CK(g_set.val[SET_SQUELCH] == 9u, "a refused write must not change the shadow, got %u",
       g_set.val[SET_SQUELCH]);
    CK(g_set.n_rej_range == 1, "refusal counted, got %u", g_set.n_rej_range);

    /* a 2-option bool must refuse 2 */
    CK(menu_set(SET_BEEP, 1u) == 1, "1 ok");
    CK(menu_set(SET_BEEP, 2u) == 0, "2 must be refused for a 2-option control");

    /* Very Low..Turbo, then Auto (PWR_SET_AUTO = 5): a 6-option enum takes 5 and must refuse 6 */
    CK(menu_set(SET_TX_POWER, 4u) == 1, "4 (Turbo) ok");
    CK(menu_set(SET_TX_POWER, 5u) == 1, "5 (Auto) ok");
    CK(menu_set(SET_TX_POWER, 6u) == 0, "6 must be refused for a 6-option control");

    /* radio ID: the tree's own floor and ceiling */
    { const menu_item *r = set_bounds(SET_RADIO_ID);
      CK(r != 0, "radio id has bounds");
      CK(menu_set(SET_RADIO_ID, mi_lo(r)) == 1, "lo accepted");
      CK(menu_set(SET_RADIO_ID, mi_hi(r)) == 1, "hi accepted");
      CK(menu_set(SET_RADIO_ID, mi_lo(r) - 1u) == 0, "below lo refused");
      CK(menu_set(SET_RADIO_ID, mi_hi(r) + 1u) == 0, "above hi refused"); }

    CK(menu_set(SET_NONE, 0u) == 0, "SET_NONE is not writable");

    /* Text: an empty name must be refused, never written. Committing an empty edit would wipe the radio's name — and the
     * name is what identifies it to every paired radio. */
    { char got[24];
      CK(menu_set_text(SET_RADIO_NAME, "ALPHA") == 1, "a real name is accepted");
      /* the menu (t_ui) only hands the name over; the console's drain writes it — one writer of the record */
      menu_get_text(SET_RADIO_NAME, got, sizeof got);
      CK(strcmp(got, "ALPHA") != 0, "★ #465 the name was written by the MENU, not handed to the drain, got %s", got);
      CK(menu_set_text(SET_RADIO_NAME, "BRAVO") == 0, "★ #465 a second edit while one is in flight must be REFUSED");
      settext_apply();
      menu_get_text(SET_RADIO_NAME, got, sizeof got);
      CK(!strcmp(got, "ALPHA"), "stored by the drain, got %s", got);
      CK(menu_set_text(SET_RADIO_NAME, "") == 0, "★ an EMPTY name must be REFUSED");
      CK(menu_set_text(SET_RADIO_NAME, 0)  == 0, "★ a NULL name must be REFUSED");
      menu_get_text(SET_RADIO_NAME, got, sizeof got);
      CK(!strcmp(got, "ALPHA"), "★ the stored name SURVIVES a refused write, got %s", got);
      CK(menu_set_text(SET_NONE, "X") == 0, "a non-text id is refused");
      CK(menu_set_text(SET_SQUELCH, "X") == 0, "a NUMERIC id is refused by the text setter"); }
    CK(menu_set(SET__COUNT, 0u) == 0, "an out-of-range id is not writable");
}

static void t_queue(void)
{
    set_cmd c = { 0, 0, 0 };            /* a failed pop must not leave stale bytes to assert on */
    unsigned i, got;
    settings_init();
    CK(settings_cmd_pop(&c) == 0, "empty queue pops nothing");

    CK(menu_set(SET_BEEP, 1u) == 1, "queued");
    CK(settings_cmd_pop(&c) == 1, "one command");
    CK(c.kind == SETQ_SET && c.id == SET_BEEP && c.val == 1u, "kind=%u id=%u val=%u",
       c.kind, c.id, c.val);
    CK(settings_cmd_pop(&c) == 0, "and only one");

    CK(menu_action(ACT_SAVE) == 1, "action queued");
    CK(settings_cmd_pop(&c) == 1 && c.kind == SETQ_ACTION && c.id == ACT_SAVE, "action popped");
    CK(menu_action(ACT_NONE) == 0, "ACT_NONE refused");
    CK(menu_action(ACT__END) == 0, "out-of-range action refused");
    CK(menu_action(SET_RADIO_ID) == 0, "a SETTING id must never fire as an action");

    /* full must refuse, never drop. Fill it, then prove the shadow did not move either. */
    settings_init();
    for (i = 0; i < SETQ_N - 1u; i++)
        CK(menu_set(SET_SQUELCH, i % 10u) == 1, "fill %u", i);
    CK(setq_full(), "queue should now be full (%u slots usable)", SETQ_N - 1u);
    { uint32_t before = g_set.val[SET_SQUELCH];
      CK(menu_set(SET_SQUELCH, 7u) == 0, "a full queue must REFUSE");
      CK(g_set.n_rej_full == 1, "full-refusal counted, got %u", g_set.n_rej_full);
      CK(g_set.val[SET_SQUELCH] == before,
         "a refused write must not change the shadow (%u -> %u)", before, g_set.val[SET_SQUELCH]); }

    /* draining makes room again, and order is preserved */
    got = 0; while (settings_cmd_pop(&c)) got++;
    CK(got == SETQ_N - 1u, "drained %u, expected %u", got, SETQ_N - 1u);
    CK(menu_set(SET_SQUELCH, 7u) == 1, "accepts again after draining");

    /* FIFO order across a wrap of the ring index */
    settings_init();
    for (i = 0; i < SETQ_N - 1u; i++) menu_set(SET_SQUELCH, i % 10u);
    for (i = 0; i < SETQ_N - 1u; i++) {
        CK(settings_cmd_pop(&c) == 1, "pop %u", i);
        CK(c.val == i % 10u, "FIFO order broken at %u: got %u", i, c.val);
    }
    for (i = 0; i < SETQ_N - 1u; i++) menu_set(SET_SQUELCH, (i + 3u) % 10u);   /* forces a wrap */
    for (i = 0; i < SETQ_N - 1u; i++) {
        CK(settings_cmd_pop(&c) == 1, "wrapped pop %u", i);
        CK(c.val == (i + 3u) % 10u, "FIFO broken across the wrap at %u: got %u", i, c.val);
    }
}

/* defaults must be inside the range of their own control — a setting cannot boot un-representable */
static void t_defaults(void)
{
    settings_init();
    for (unsigned id = 1; id < SET__COUNT; id++) {
        const menu_item *it = set_bounds((uint8_t)id);
        if (!it) continue;                    /* text settings have no numeric default to check */
        CK(set_in_range(it, g_set.val[id]),
                   "%s boots at %u, outside its own control's range", it->label, g_set.val[id]);
    }
}

/* the whole journey: a keypress must reach the queue and nothing else */
static void t_end_to_end(void)
{
    menu_ui m; set_cmd c = { 0, 0, 0 };
    settings_init(); menu_init(&m);
    g_menu_host_fm = 1;                                 /* Squelch is an FM row */
    menu_open(&m, 0);
    /* by label, not by press count — the tree is restructured periodically and a positional walk breaks on changes that
     * are perfectly correct. */
    { const char *path[] = { "Audio", "Squelch Level" };   /* its one home */
      for (unsigned k = 0; k < sizeof path / sizeof path[0]; k++) {
          unsigned n = menu_cur_page(&m)->n, i;
          for (i = 0; i < n && strcmp(menu_cur_item(&m)->label, path[k]); i++)
              menu_key_press(&m, MK_DOWN, 0);
          CK(!strcmp(menu_cur_item(&m)->label, path[k]), "found %s", path[k]);
          if (menu_cur_item(&m)->type == MI_SUBMENU) menu_key_press(&m, MK_OK, 0);
      } }
    menu_key_press(&m, MK_OK, 0);                       /* edit       */
    menu_key_press(&m, MK_UP, 0);
    menu_key_press(&m, MK_UP, 0);
    CK(settings_cmd_pop(&c) == 0, "navigating and editing must queue NOTHING");
    menu_key_press(&m, MK_OK, 0);                       /* commit     */
    CK(settings_cmd_pop(&c) == 1, "commit queues exactly one command");
    CK(c.kind == SETQ_SET && c.id == SET_SQUELCH && c.val == 2u, "kind=%u id=%u val=%u",
       c.kind, c.id, c.val);
    CK(settings_cmd_pop(&c) == 0, "and only one");
    CK(menu_get(SET_SQUELCH) == 2u, "the shadow reads back what was committed");
}

/* every Key Func row's option labels are keyfunc.h's names through that row's own list (a label that drifted from the list
 * would show one function and bind another), and every id maps to the key its label names. */
static void t_keyfunc_names(void)
{
    static const char *const KEYN[KFK__N] = { "PF1", "PF2", "Top", "P1", "P2" };
    unsigned rows = 0;
    for (unsigned pi = 0; pi < PG__COUNT; pi++)
        for (unsigned ii = 0; ii < MENU_TREE[pi].n; ii++) {
            const menu_item *it = &MENU_TREE[pi].items[ii]; int k, sl;
            if (it->type == MI_SUBMENU || !menu_kf_of(it->id, &k, &sl)) continue;
            rows++;
            char want[24]; snprintf(want, sizeof want, "%s %s", KEYN[k], sl ? "Long" : "Short");
            CK(strcmp(it->label, want) == 0, "Key Func id %u is labelled '%s', maps to '%s'", it->id, it->label, want);
            CK(it->type == MI_ENUM && it->nopt == kf_nopt(k, sl), "'%s' offers %u options, its list has %u", it->label, it->nopt, kf_nopt(k, sl));
            for (unsigned o = 0; o < it->nopt && o < kf_nopt(k, sl); o++)
                CK(strcmp(it->opts[o], KF_NAME[kf_fn(k, sl, o)]) == 0, "'%s' option %u reads '%s', binds '%s'", it->label, o,
                   it->opts[o], KF_NAME[kf_fn(k, sl, o)]);
        }
    CK(rows == 2u * KFK__N, "Key Func has %u rows, want %u (five keys x short/long)", rows, 2u * KFK__N);
}

/* Every numeric setting keeps the bounds its row had. lo / hi / step live in one table keyed by setting id (menu.inc.c
 * MENU_BOUNDS); the values below are written out as the oracle, so a table entry that drifted — or a lookup that answers
 * with another setting's bounds (MENU_FAULT_BOUNDS_NEXT) — fails here. A test that read the bounds back through the same
 * accessor would agree with any lookup. */
static void t_bounds_literal(void)
{
    static const struct { uint8_t id; uint32_t lo, hi, step; } OLD[] = {
        { SET_FREQ, 136000u, 480000u, 25u }, { SET_MIC_GAIN, 1u, 5u, 1u }, { SET_SQUELCH, 0u, 9u, 1u },
        { SET_COLOUR_CODE, 0u, 15u, 1u }, { SET_TX_FREQ, 136000u, 480000u, 25u }, { SET_TALKGROUP, DMR_ID_MIN, DMR_ID_MAX, 1u },
        { SET_TX_TONE, SA_OFF, SA_MAX, 1u }, { SET_RX_TONE, SA_OFF, SA_MAX, 1u }, { SET_ANA_MIC, 1u, 5u, 1u },
        { SET_RADIO_ID, DMR_ID_MIN, DMR_ID_MAX, 1u }, { SET_PLAN_SEL, 1u, 8u, 1u }, { SET_PLAN_BASE, 136000u, 480000u, 25u },
        { SET_PLAN_COUNT, 1u, 2000u, 1u } };
    unsigned rows = 0;
    for (unsigned k = 0; k < sizeof OLD / sizeof OLD[0]; k++) {
        const menu_item *it = set_bounds(OLD[k].id);
        CK(it && it->type == MI_U32, "setting %u is a numeric row", OLD[k].id);
        if (!it) continue;
        CK(mi_lo(it) == OLD[k].lo && mi_hi(it) == OLD[k].hi && mi_step(it) == OLD[k].step,
           "setting %u ('%s'): bounds %u..%u step %u, the tree had %u..%u step %u", OLD[k].id, it->label,
           mi_lo(it), mi_hi(it), mi_step(it), OLD[k].lo, OLD[k].hi, OLD[k].step);
    }
    for (unsigned pi = 0; pi < PG__COUNT; pi++)                  /* and no numeric row is left without an entry */
        for (unsigned ii = 0; ii < MENU_TREE[pi].n; ii++)
            if (MENU_TREE[pi].items[ii].type == MI_U32) {
                const menu_item *it = &MENU_TREE[pi].items[ii]; unsigned found = 0; rows++;
                for (unsigned k = 0; k < sizeof OLD / sizeof OLD[0]; k++) found |= OLD[k].id == it->id;
                CK(found, "numeric row '%s' (setting %u) is not in the oracle — add its bounds to both tables", it->label, it->id);
            }
    CK(rows == 13u, "13 numeric rows in the tree (#43 S1: one home per setting), found %u", rows);
}

int main(void)
{
    t_id_spaces_disjoint(); t_ids_covered(); t_bounds_from_tree(); t_bounds_literal(); t_queue(); t_defaults(); t_end_to_end(); t_keyfunc_names();
    if (fails) { printf("settingshost: %d FAILED\n", fails); return 1; }
    printf("settingshost: all checks passed (%u settings, %u actions, queue depth %u)\n",
           (unsigned)SET__COUNT - 1u, (unsigned)(ACT__END - ACT_BASE), (unsigned)SETQ_N - 1u);
    return 0;
}

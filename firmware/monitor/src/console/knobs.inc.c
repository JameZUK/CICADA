/* MON-TU-GUARD */  /* included late: knobs_gen.h references globals from every earlier unit. */
#ifndef MON_UNIT_IO
#error "knobs.inc.c must be #included AFTER io.inc.c"
#endif
#ifndef MON_UNIT_ENGINE
#error "knobs.inc.c must be #included AFTER engine.inc.c (knobs_gen.h names its globals)"
#endif
#define MON_UNIT_KNOBS 1
/* knobs.inc.c — amalgamation unit. `knobs`: what state is the radio actually in?
 *
 * The monitor has hundreds of file-scope globals written from command handlers. Knob state persists
 * across bench runs, so every relevant knob must be set in every arm, not just the varied one; a
 * forgotten knob does not fail loudly, it silently voids the arm. `knobs` prints only what differs
 * from the boot value, so "did I forget something?" is a two-second read.
 *
 * The contract: every line `knobs` prints is something a command (or a previous arm) changed since
 * boot. Three mechanisms make that true:
 *   1. Statistics (nonzero after any SCT traffic) are excluded from the registry by mechanism
 *      (gen_knobs.py, "STATISTICS ARE EXCLUDED").
 *   2. Values written by boot-time init are absorbed by the boot snapshot below, so the diff is
 *      measured against what the knobs held once boot finished, not against `dflt`, which is only the
 *      C initialiser and can never be right for a per-unit value (g_trim_dac1 is read from this
 *      radio's NAND cal). `knobs boot` shows what boot init wrote, so that information is moved
 *      rather than destroyed.
 *   3. Globals that a forever-running path re-derives after the snapshot (g_vol_last_pct by the
 *      volume-pot poll, g_dash_chrome by the LCD repaint) are excluded (gen_knobs.py DERIVED); the
 *      operator-intent sibling of each stays registered: g_vol_manual (`vol <n>` override) and
 *      g_dash_idle (`dash on|off`). Do not move the snapshot later to catch them instead: past that
 *      point a command can run and be absorbed.
 *
 * The table is generated (knobs_gen.h, by gen_knobs.py) rather than hand-kept, because a 300-entry
 * hand list drifts. `make knobscheck` fails the build if the checked-in header is stale.
 *
 * Note: the registry is a heuristic over C text (see the generator's docstring), tuned for recall:
 *   a missing knob is a silent bench void, an extra one is a line in a listing already being read.
 *   That asymmetry is why `knobs`/`knobs all` are read-only and only `knobs reset` writes.
 *
 * Runs on the console thread only; it reads and writes plain globals and touches no device. */
#include "knobs_gen.h"

static uint32_t knob_get(const knob_t *k){
    switch(k->size){
        case 1:  return *(volatile uint8_t  *)k->p;
        case 2:  return *(volatile uint16_t *)k->p;
        default: return *(volatile uint32_t *)k->p;
    }
}
static void knob_put(const knob_t *k, uint32_t v){
    switch(k->size){
        case 1:  *(volatile uint8_t  *)k->p = (uint8_t)v;  break;
        case 2:  *(volatile uint16_t *)k->p = (uint16_t)v; break;
        default: *(volatile uint32_t *)k->p = v;           break;
    }
}
/* The boot baseline. `dflt` is the C initialiser, which is not the value a knob holds once boot init has
 * run: some (g_trim_dac1, g_vol_last_pct) are per-unit or runtime-derived, so no literal in a generated
 * table could be right. Snapshotting the real post-init values makes the command's contract ("this list is
 * what you changed") true by construction.
 *
 * Note: the snapshot point is the whole risk, which is why it is taken in exactly one place.
 *   * Too early and boot init writes land after it: no better than comparing against `dflt`.
 *   * Too late and an operator command is absorbed into the baseline, making real arm state invisible:
 *     a silent void instead of a noisy one.
 *   It is taken in main() immediately before the RTOS/ESC branch resolves, the same point the watchdog is
 *   started, where all slow boot init (SCT/codec/cal/NAND) has completed. No command can have run: the
 *   ESC window only drains raw bytes, and neither repl() nor kernel_go() has been entered.
 *   `knobs_boot_snapshot()` is idempotent so a second call cannot silently re-baseline live state. */
/* Packed at each knob's own width (KNOB_BOOT_BYTES, generated: the sum of the sizes) rather than 4 bytes per
 * knob. Lossless: a knob is read and written at its size (knob_get/knob_put), so a wider slot
 * never held more than this does. */
static uint8_t  g_knob_boot_raw[KNOB_BOOT_BYTES];
static uint8_t  g_knob_boot_valid = 0;

static void knobs_boot_snapshot(void){
    if(g_knob_boot_valid) return;                  /* once: never re-baseline over operator state */
    unsigned off = 0;
    for(unsigned i = 0; i < KNOB_COUNT; i++){
        uint32_t v = knob_get(&g_knobs[i]); unsigned sz = g_knobs[i].size;
        if(off + sz > KNOB_BOOT_BYTES) return;     /* a table the generator did not size: no snapshot (falls back below) */
        for(unsigned b = 0; b < sz; b++) g_knob_boot_raw[off + b] = (uint8_t)(v >> (8u * b));
        off += sz;
    }
    g_knob_boot_valid = 1;
}
static uint32_t knob_boot_get(unsigned i){
    unsigned off = 0;
    for(unsigned j = 0; j < i; j++) off += g_knobs[j].size;
    uint32_t v = 0;
    for(unsigned b = 0; b < g_knobs[i].size; b++) v |= (uint32_t)g_knob_boot_raw[off + b] << (8u * b);
    return v;
}
/* Falls back to the C initialiser if the snapshot never ran (single-threaded ESC-recovery paths that
 * bypass main()'s tail, or a `knobs` wired up before the hook) — degraded, never wrong-by-silence. */
static uint32_t knob_base(unsigned i){
    return g_knob_boot_valid ? knob_boot_get(i) : (uint32_t)g_knobs[i].dflt;
}

static void knob_show(const knob_t *k, uint32_t v, uint32_t base){
    puts_("  "); puts_(k->name);
    puts_(" = "); putdec(v);
    puts_(g_knob_boot_valid ? "  (boot " : "  (default "); putdec(base); puts_(")");
    if(k->noreset) puts_("  [no-reset: mirrors hardware]");
    putc_('\n');
}

static void cmd_knobs(int argc, char *argv[]){
    const char *s = argc > 1 ? argv[1] : "";

    if(streq(s,"all")){
        puts_("all registered knobs (generated table, "); putdec(KNOB_COUNT); puts_(" entries):\n");
        for(unsigned i = 0; i < KNOB_COUNT; i++) knob_show(&g_knobs[i], knob_get(&g_knobs[i]), knob_base(i));
        return;
    }

    /* `knobs boot` exists because the snapshot hides something. Baselining against post-init values
     * deliberately absorbs every write boot init performs, so if boot init ever starts writing something
     * wrong, the normal diff stays empty. This lists exactly what boot init changed (snapshot vs the C
     * initialiser), so that information is moved rather than destroyed. */
    if(streq(s,"boot")){
        if(!g_knob_boot_valid){ puts_("no boot snapshot (single-threaded recovery path?) — `knobs` is "
                                      "comparing against C initialisers\n"); return; }
        unsigned n = 0;
        for(unsigned i = 0; i < KNOB_COUNT; i++)
            if(knob_boot_get(i) != (uint32_t)g_knobs[i].dflt){
                if(!n) puts_("written by BOOT INIT (snapshot vs C initialiser) — this is the baseline,\n"
                             "not arm state; `knobs` measures against these:\n");
                knob_show(&g_knobs[i], knob_boot_get(i), (uint32_t)g_knobs[i].dflt); n++;
            }
        if(!n) puts_("boot init changed no registered knob (baseline == C initialisers)\n");
        else { puts_("  "); putdec(n); puts_(" of "); putdec(KNOB_COUNT);
               puts_(" written during boot.  (shown as `value (default <initialiser>)`)\n"); }
        return;
    }

    if(streq(s,"reset")){
        /* Restores the boot value of every registered knob without rebooting, which matters because a
         * reboot costs a 15-40 s SCT re-warm, so "just power-cycle between arms" is not free.
         *
         * Restoring the boot snapshot rather than `dflt` keeps runtime-derived and per-unit values right:
         * g_trim_dac1 goes back to this radio's cal, not to the initialiser 0 (zeroing a shadow while DAC1
         * stays driven would be a hazard).
         * Note: the noreset skip is still needed: an entry that mirrors live hardware still lies if the
         * shadow is restored while the hardware has moved on. */
        if(!(argc > 2 && streq(argv[2],"CONFIRM"))){
            unsigned n = 0;
            for(unsigned i = 0; i < KNOB_COUNT; i++)
                if(!g_knobs[i].noreset && knob_get(&g_knobs[i]) != knob_base(i)) n++;
            puts_("knobs reset would restore "); putdec(n);
            puts_(g_knob_boot_valid ? " knob(s) to their BOOT values.\n"
                                    : " knob(s) to their C initialisers (no boot snapshot).\n");
            puts_("  This does NOT reboot and does NOT touch the SCT/RF — the radio stays warm.\n");
            puts_("  Type  `knobs reset CONFIRM`  to do it.\n");
            return;
        }
        unsigned changed = 0, skipped = 0;
        for(unsigned i = 0; i < KNOB_COUNT; i++){
            const knob_t *k = &g_knobs[i];
            uint32_t v = knob_get(k), base = knob_base(i);
            if(v == base) continue;
            if(k->noreset){ skipped++; puts_("  SKIP "); puts_(k->name);
                            puts_(" = "); putdec(v); puts_("  (mirrors hardware)\n"); continue; }
            puts_("  "); puts_(k->name); puts_(": "); putdec(v);
            puts_(" -> "); putdec(base); putc_('\n');
            knob_put(k, base); changed++;
        }
        g_ptt_rel = 0;   /* the reset restores g_ptt_lockout = 1: its release count starts afresh */
        puts_("knobs reset: "); putdec(changed); puts_(" restored, "); putdec(skipped);
        puts_(" skipped.\n");
        return;
    }

    /* default: the diff, the whole point of the command. Measured against the boot snapshot, so on a
     * fresh boot this is empty by construction. */
    unsigned n = 0;
    for(unsigned i = 0; i < KNOB_COUNT; i++){
        uint32_t v = knob_get(&g_knobs[i]), base = knob_base(i);
        if(v != base){ if(!n) puts_(g_knob_boot_valid ? "knobs CHANGED SINCE BOOT:\n"
                                                      : "knobs DIFFERING from C initialisers (no boot snapshot):\n");
                       knob_show(&g_knobs[i], v, base); n++; }
    }
    if(!n){ puts_("all "); putdec(KNOB_COUNT);
            puts_(g_knob_boot_valid ? " registered knobs are at their BOOT values (clean state)\n"
                                    : " registered knobs are at their C initialisers (clean state)\n"); }
    else  { puts_("  "); putdec(n); puts_(" of "); putdec(KNOB_COUNT);
            puts_(" changed. Warning: any of these can void an arm — see `knobs reset`.\n");
            /* Querying via `mon_client.py --proto` shows g_proto, because entering framed mode sets it: a
             * true change since boot, made by the client rather than by an arm. --proto is the recommended
             * mode (plain mode silently truncates long replies), so without this note every boot would
             * show an unexplained line. */
            if(g_proto) puts_("  (g_proto=1 just means your client is in framed `--proto` mode)\n"); }
    if(argc <= 1)
        puts_("  usage: knobs | knobs all | knobs boot | knobs reset [CONFIRM]\n");
}

/* arm_table.inc.c — the one interpreter for declarative arm tables.
 *
 * run_table() walks an arm_step[] (arm_step.h) to its ST_END. On the target it emits to hardware; under MON_HOST_BUILD
 * the same calls are captured (g_hpicap) for wire-vs-intent validation — one code path, so target and host cannot
 * drift. The unit also keeps the per-arm reply accounting (arm-miss / skip / exempt / gated), the per-step timing ring
 * and its profiles (`dmr2 stat`), the RX-arm staleness test dmr_rx_arm_stale(), and the `diag` console command.
 *
 * Depends on the HW layer below it in the amalgamation: hw_set/hw_touch/hw_converge_locked (converge),
 * sct_send/sct_wait_drain/sct_wait_field_echo (transport), hw_burst_build (LC), chan_d_ctrl, codec_wr_p, at1846_write,
 * rf_msdelay. Included after those; mode drivers are included after this.
 *
 * Timing: a table runs on its caller's thread with the bus held (t_service for the boot arm), so the whole arm is
 * bounded by ARM_TOTAL_MS and every field wait is clamped to what is left of it. */

#include "arm_step.h"

/* Call context for ST_IF predicates + ST_CALL helpers — the driver sets it before run_table(). */
/* relay = the Clear RX decision for this arm, latched by the RX arm sites before run_table (dmr_rx_arm_latch):
 * COND_RXRELAY and the record (dmr_rx_arm_note) read the one value. Re-reading g_rx_clear_stock instead would race the
 * console thread's settings drain, which writes it while t_service is mid-table: a toggle between the two reads would
 * record an arm that never ran. */
typedef struct { uint8_t enc; uint8_t cc; uint32_t khz; uint8_t relay; } arm_ctx;
static arm_ctx g_arm_ctx = { 0, 0, 0, 1 };

/* The "Clear RX" setting: 0 = always relay, 1 = stock. Stock's RX idle arm engages the receive relay (02=18, ff 06,
 * 3e = table[7] 0x0c) only when the channel is encrypted, and then for every received call, clear or not; on a clear
 * channel it never does — the slot FSM stays in phase 0 (3e = table[0] 0x00) and the SCT decodes by itself. With
 * encryption on, both values relay (= stock); the setting only decides the encryption-off arm. Menu Security > Clear RX
 * and `dmr2 clearrx` both go through menu_set (R-U1); persisted in the prefs bank (a retired slot that every saved bank
 * holds as 0 = this default). */
static uint8_t g_rx_clear_stock = 0u;
static uint8_t dmr_rx_relay_wanted(uint8_t enc){ return (uint8_t)((enc || !g_rx_clear_stock) ? 1u : 0u); }
static uint8_t g_rx_arm_relay = 1u;   /* did the last RX arm engage the relay? Set by mode_dmr.inc.c after each run_table of
                                       * dmr_rx_enter / dmr_rx_armtail; dmr_rx_arm_stale() below compares it with the setting */
/* The one "the live RX arm no longer matches the settings" test: the decrypt gate (encryption), the relay (Clear RX)
 * or the colour code. Every re-arm decision reads it (radio_rx_service's onset re-arm and its cooldown branch, the
 * `dmr2 rx` entry and its hand-back), so a new arm property is added here once, not at four sites. enc = the encryption
 * the caller wants armed. The colour code is in it because g_dmr_cc moves without an arm (the menu's Cc, pairing's
 * take-over to Cc 1 and its give-back) while the SCT decodes on the 0x77 the last arm sent: a receiver armed on the old
 * code hears the carrier and takes no call. Every arm builds its ctx from g_dmr_cc, so this goes quiet after one re-arm. */
static int dmr_rx_arm_stale(uint8_t enc){ return g_arm_ctx.enc != enc || g_rx_arm_relay != dmr_rx_relay_wanted(enc) || g_arm_ctx.cc != (uint8_t)(g_dmr_cc & 0x0fu); }
/* the one read of the setting for an RX arm — immediately before its run_table */
static void dmr_rx_arm_latch(void){ g_arm_ctx.relay = dmr_rx_relay_wanted(g_arm_ctx.enc); }

static int arm_cond(uint8_t cond){
    switch(cond){
        case COND_ENC:   return g_arm_ctx.enc != 0;
        case COND_PLAIN: return g_arm_ctx.enc == 0;
        case COND_UHF:   return g_arm_ctx.khz >= 200000u;
        case COND_VHF:   return g_arm_ctx.khz <  200000u;
        case COND_RXRELAY: return g_arm_ctx.relay != 0u;   /* the arm's latched Clear RX decision */
        default:         return 1;
    }
}

/* ST_PIN -> the mon.h HAL single-owner helpers (never a raw GPIO poke). PA/ANT/AUDIO/RXPATH ownership is the FSM's
 * (hw_apply); pin steps in tables are for the rare in-sequence edge only. Stubbed, so no table can key the PA behind
 * the FSM's back. */
static void arm_pin(uint8_t pinid, uint8_t level){
    (void)pinid; (void)level;
}

/* Stock's expected-reply rule. Stock's generic field sender sets the TYPE, queues the field and dispatches, and what
 * the dispatch waits for follows from the packet TYPE, so no hand-maintained per-field table is needed:
 *     type 0x00 / 0x05   config field   -> dispatch(3)          = the field echo
 *     type 0x40          codec relay    -> dispatch(5)          = 40 17 00
 *     type 0x43 / 0x30   CHAN_D         -> dispatch(4, 0|2000)  = ' C'
 *     type 0x23          query          -> the query dispatch (read path; not used in an arm)
 * A dispatch that returns 0 means the expected reply never came, and stock treats the write as failed. Mode 0 means
 * stock deliberately does not wait (its enc-77 + CHAN_D send uses dispatch(4,0)): such a step must never be judged by
 * its silence. ST_RAW mode-3 steps wait for their specific field echo; the others use the generic drain. */
static uint8_t arm_expect_mode(uint8_t type){
    switch(type){
        case 0x00: case 0x05: return 3;    /* field echo               */
        case 0x40:            return 5;    /* codec relay ack 40 17 00 */
        case 0x43: case 0x30: return 4;    /* CHAN_D ' C'              */
        default:              return 0;    /* stock does not wait -> never judge this by silence */
    }
}

/* Per-field budgets. Stock's senders for REPORT_FIELD 0x1d, field 0x2f and MODOUT_CONFIG 0x41 use dispatch(3, 200),
 * and its VOCODER_SEL 0x10 relay send waits for the 0x10 reply with a budget of 50000, success = (r == 3 && v == 0).
 * Each stock poll is a 1 us delay plus one reader pass, so dispatch(3,200) is ~200 us plus reader time and the
 * VOCODER_SEL wait ~50 ms: the budgets below are this firmware's ceilings, not stock's values (a ceiling costs nothing on
 * a reply that arrives). A flat 120 ms per field gave up before the SCT answered these four.
 * The values are milliseconds (sct_wait_field_echo is time-based). VOCODER_SEL gets the field table's ack_ms for it
 * (g_fieldpol: 2500 ms; the 0x04 vocoder load measures 1575 ms), still far inside the ~17-26 s IWDG and far above
 * stock; how stock covers the 1.5 s load is open. A budget that runs out before the load finishes lets the next
 * VOCODER_SEL collide with it. Note: the echo wait does not pump USB, so no budget may approach the IWDG period. */
#define ARM_ECHO_VOCODER_MS 2500u      /* == g_fieldpol ack_ms for VOCODER_SEL (sct.inc.c) */
#define ARM_ECHO_FIELD_MS    200u      /* this firmware's ceiling; stock's dispatch(3,200) is ~200 us of polls */
/* Must cover the one vocoder load the arm contains: 4000 covers ~150 ms of prologue + the 1575 ms load + the rest,
 * and three boot-arm retries (12 s) still sit inside the IWDG, which is the property this ceiling protects. */
#define ARM_TOTAL_MS   4000u        /* ceiling on the WHOLE arm — the real safety property */

/* The whole arm is bounded, not just each field. Per-field budgets alone are not a safety property: ~20 mode-3 fields
 * x 200 ms is 4 s, x3 boot-arm retries is 12 s, all on t_service holding g_bus, which leaves the console unresponsive.
 * A field wait is clamped to what is left of the arm's budget, so the arm always returns promptly however many fields
 * go unanswered; past the ceiling the waits collapse to 0 (the sends still happen) and count as skipped. */
static uint32_t g_arm_t0 = 0;
static uint16_t arm_budget_left(void){
    uint32_t el = (uint32_t)(g_boot_ms - g_arm_t0);   /* g_boot_ms: k_ticks is frozen pre-kernel, so an ESC-recovery arm's
                                                    * ceiling would never run down */
    return (el >= ARM_TOTAL_MS) ? 0u : (uint16_t)(ARM_TOTAL_MS - el);
}
static uint16_t arm_expect_ms(uint8_t fid){
    /* Both sides are milliseconds: the echo wait is time-based. */
    uint16_t want = (fid == 0x10) ? ARM_ECHO_VOCODER_MS : ARM_ECHO_FIELD_MS;
    uint16_t left = arm_budget_left();
    return (want < left) ? want : left;      /* never outrun the whole-arm ceiling */
}

/* per-step outcome ring: which sends expected a reply and did not get one */
#define ARM_MISS_N 8
static uint8_t  g_arm_miss_type[ARM_MISS_N];
static uint8_t  g_arm_miss_fid[ARM_MISS_N];
static uint8_t  g_arm_miss_mode[ARM_MISS_N];
static uint8_t  g_arm_miss_w = 0;
static uint16_t g_arm_expected = 0, g_arm_missed = 0, g_arm_exempt = 0;
static uint16_t g_arm_skipped = 0;   /* budget spent before we could wait — NOT a miss */
static uint16_t g_arm_gated   = 0;   /* writes the dirty-field gate suppressed (the chip already held it) */
static uint16_t g_arm_echo_polls = 0;   /* worst field-echo poll count seen (not ms) */
/* The ST_ECHO guard's own score (no arm table uses S_ECHO at present). S_ECHO(0x10,50) followed S_FIELD(F_VOCODER),
 * whose converge already ran a generic drain (sct_wait_drain "hwck") that reads every waiting frame off the bus, the
 * 0x10 echo among them, so the guard could only time out. hit/miss says which. */
static uint16_t g_arm_echog_hit = 0, g_arm_echog_miss = 0;

/* Skipped is not missed. When the whole-arm ceiling is spent, arm_expect_ms() returns 0 and the wait never runs;
 * counting that as a miss made `missed` mostly fields that were never looked at, while the SCT answers every field
 * (42 sent, 42 acknowledged, median 57 us). They are separate counters. */
static void arm_note_reply(uint8_t type, uint8_t fid, int drain_r, int waited){
    uint8_t mode = arm_expect_mode(type);
    if(!mode){ g_arm_exempt++; return; }        /* stock would not have waited — not a failure */
    if(!waited){ g_arm_skipped++; return; }     /* arm budget spent: UNKNOWN, not a miss */
    g_arm_expected++;
    if(drain_r & 1) return;                      /* something came back */
    g_arm_missed++;
    g_arm_miss_type[g_arm_miss_w] = type; g_arm_miss_fid[g_arm_miss_w] = fid;
    g_arm_miss_mode[g_arm_miss_w] = mode;
    g_arm_miss_w = (uint8_t)((g_arm_miss_w + 1u) % ARM_MISS_N);
}

/* Per-step timing: every step's type, field and elapsed ms, so the few slow steps can be found (most fields reply in
 * microseconds; the HPI ring measured a 57 us median). Note: arm-echo-ms is the worst single echo, not a total.
 * Reported by `dmr2 stat`; one DWT read per step. */
#define ARM_TIME_N 32u
/* The kind is recorded too: `a` means a different thing per step kind (arm_step.h) — the packet TYPE for ST_RAW (the
 * field is bytes[0]), the field id for ST_FIELD, the LC kind for ST_LC; ST_CALL has neither. */
static uint8_t  g_armt_kind[ARM_TIME_N], g_armt_type[ARM_TIME_N], g_armt_fid[ARM_TIME_N];
static uint16_t g_armt_ms[ARM_TIME_N];
static uint8_t  g_armt_n = 0;
static uint32_t g_arm_rf_up = 0;   /* DWT at the first 0x43 burst of this arm — stock's "RF is up" instant, so
                                    * the two key-down figures measure the same thing */
static void arm_time_reset(void){ g_armt_n = 0; g_arm_rf_up = 0; }
/* Snapshots, because the live ring is reset by every run_table and a PTT over runs three tables in a row (the pre-key
 * entry, the TX arm, the un-key re-arm); whatever reads the live ring afterwards sees only the last. One buffer per arm
 * that needs its time attributed, taken by that arm's own caller. */
typedef struct {
    uint8_t  kind[ARM_TIME_N], type[ARM_TIME_N], fid[ARM_TIME_N];
    uint16_t ms[ARM_TIME_N];
    uint8_t  n;
} arm_prof;
static arm_prof g_prof_tx;      /* the TX arm table (dmr_drv_tx_key)                       */
static arm_prof g_prof_enter;   /* the pre-key DMR entry (inside press -> RF) */
static void arm_time_snap(arm_prof *d){
    d->n = g_armt_n;
    for(unsigned i = 0; i < g_armt_n; i++){
        d->kind[i] = g_armt_kind[i]; d->type[i] = g_armt_type[i];
        d->fid[i]  = g_armt_fid[i];  d->ms[i]   = g_armt_ms[i];
    }
}
static void arm_time_note(uint8_t kind, uint8_t type, uint8_t fid, uint32_t ms){
    if(g_armt_n >= ARM_TIME_N) return;
    g_armt_kind[g_armt_n] = kind; g_armt_type[g_armt_n] = type; g_armt_fid[g_armt_n] = fid;
    g_armt_ms[g_armt_n] = (uint16_t)(ms > 65535u ? 65535u : ms);
    g_armt_n++;
}
/* One identifier per step, printed the way that step is actually addressed. */
static void arm_time_print1(uint8_t kind, uint8_t type, uint8_t fid, uint16_t ms){
    switch(kind){
        case ST_RAW:   puts_(" t"); puthex(type,2); puts_("f"); puthex(fid,2); break;
        case ST_FIELD: puts_(" F");  puthex(type,2);            break;   /* a IS the field id */
        case ST_LC:    puts_(" LC"); puthex(type,2);            break;
        case ST_CALL:  puts_(" CALL");                          break;
        case ST_PIN:   puts_(" PIN"); puthex(type,2);           break;
        default:       puts_(" ?");   puthex(kind,2);           break;
    }
    puts_("="); putdec(ms);
}

/* Print one saved profile: only steps >= 5 ms (the point is to find the few slow ones), plus the total — the sum is the
 * number that has to come down. */
static void arm_prof_print(const char *label, const arm_prof *p){
    uint32_t tot = 0;
    puts_(label);
    for(unsigned i = 0; i < p->n; i++){
        tot += p->ms[i];
        if(p->ms[i] >= 5u) arm_time_print1(p->kind[i], p->type[i], p->fid[i], p->ms[i]);
    }
    puts_("  steps="); putdec(p->n);
    puts_(" total="); putdec(tot); puts_("ms");
}
static void arm_step_run(const arm_step *s){
    uint32_t _t0 = DWT_CYCCNT;
    uint32_t nak0 = g_sct_naks;                          /* catch an SCT NAK (0x17 ACK_MESSAGE errcode) on this command */
    switch(s->kind){
        case ST_FIELD:                                   /* managed field, one writer, arbiter-checked */
            hw_set(s->a, s->b); hw_touch(s->a); hw_converge_locked();
            break;
        case ST_RAW:                                     /* non-managed field, direct */
            {   /* Wait for the specific reply stock waits for, not for any bytes: a generic drain returns on any
                 * inbound traffic, so it can neither confirm this field was accepted nor tell silence from someone
                 * else's reply. */
                uint8_t typ = s->a, fid = s->bytes ? s->bytes[0] : 0u;
                int r;
                int sr = sct_send(typ, (uint8_t *)s->bytes, s->nbytes); /* SEND first, then wait for ITS reply */
                /* Nothing sent, nothing to wait for. The dirty-field gate suppresses a write of the value the chip
                 * already holds; waiting for its echo afterwards could only use the whole budget or mistake a stray
                 * frame for it. Counted, not judged: a suppressed field is neither answered nor missed. */
                if(sr & (int)SCT_W_SUPPRESSED){ g_arm_gated++; break; }
                uint16_t polls = arm_expect_ms(fid);   /* real ms (name kept: `polls == 0` = ceiling spent) */
                int waited = 1;
                if(arm_expect_mode(typ) == 3){
                    /* stock's mode 3: this field's echo, status byte 0 (sct_vocoder_sel_relay_10
                     * checks exactly `r == 3 && v == 0`). */
                    if(polls == 0u){ r = 0; waited = 0; }     /* ceiling spent — do not pretend */
                    else          r = sct_wait_field_echo(fid, 0x00, polls) ? 1 : 0;
                    if(r && g_rx_echo_polls > g_arm_echo_polls) g_arm_echo_polls = g_rx_echo_polls;  /* worst latency seen */
                } else {
                    r = sct_wait_drain("armraw", arm_budget_left() ? SCT_ACK_MS : 0, 16, 0);   /* 0x40 relay / others, inside the arm budget */
                }
                arm_note_reply(typ, fid, r, waited);
                /* The trunk recorded this record as held before the send (hw_shadow_observe). A step stock waits for
                 * whose reply never came (no echo, or a non-zero mode-3 status) is not held, so it is marked for re-send. */
                if(waited && arm_expect_mode(typ) && !(r & 1)) hw_raw_unknow(typ, s->bytes, s->nbytes, 1u);
            }
            break;
        case ST_LC: {                                    /* 0x43 DMR_DATA_FRAME burst */
            /* RF-up mark. Stock's key-down figure (118 ms) is measured to its first 0x43 burst; the bursts after it
             * (+42/+60/+60 ms) are the voice cadence, not setup. The first burst of an arm is stamped so the two
             * figures measure the same instant. */
            if(!g_arm_rf_up) g_arm_rf_up = DWT_CYCCNT ? DWT_CYCCNT : 1u;
            uint8_t f[16]; int n = hw_burst_build(s->a, f);
            /* The drain honours the whole-arm ceiling too: past it, read what is queued and do not wait (a silent SCT
             * would otherwise add ~200 ms per remaining LC burst). */
            if(n > 0){ sct_send(0x05, f, (uint32_t)n); sct_wait_drain("armlc", arm_budget_left() ? SCT_ACK_MS : 0, 16, 0); }
            break;
        }
        case ST_CHAND:
            /* Stock's dispatch(3, 200): the control frame's ACK is waited for and consumed (chan_d_ctrl), and judged like
             * any mode-3 step — clamped to the whole-arm ceiling, an unanswered one counted as arm-miss. */
            {   uint16_t w = arm_expect_ms(g_dmr_relay_fid);
                int r = chan_d_ctrl(s->a, 0x00, w);
                arm_note_reply(0x00, g_dmr_relay_fid, r, w != 0u); }
            break;
        case ST_ECHO:
            /* ST_ECHO is a guard: it blocks until the SCT echoes the field. Both outcomes are counted, so a guard that
             * never fires and one that always fires do not read the same from outside. Clamped to what is left of the
             * whole-arm ceiling, like ST_RAW's mode-3 wait. */
            { uint16_t w = s->b, left = arm_budget_left(); if(w > left) w = left;
              if(w && sct_wait_field_echo(s->a, 0x00, w)) g_arm_echog_hit++;
              else                                       g_arm_echog_miss++; }
            break;
        case ST_DELAY:
            rf_msdelay(((uint32_t)s->a << 8) | (uint32_t)s->b);
            break;
        case ST_CODEC:
            codec_wr_p(s->a, s->b, s->c);
            break;
        case ST_RFIC:
            at1846_write(s->a, (uint16_t)(((uint16_t)s->b << 8) | (uint16_t)s->c));
            break;
        case ST_PIN:
            arm_pin(s->a, s->b);
            break;
        case ST_CALL:
            if(s->fn) s->fn();
            break;
        default:                                         /* ST_END / ST_IF handled by the walker */
            break;
    }
    if(g_sct_naks > nak0){   /* the SCT rejected this command (datasheet §1.2.12 0x17 ACK_MESSAGE) */
        puts_("  SCT-NAK arm-step kind=0x"); puthex(s->kind,2);
        if(s->kind==ST_RAW && s->bytes){ puts_(" field=0x"); puthex(s->bytes[0],2); }
        else                           { puts_(" a=0x");     puthex(s->a,2); }
        puts_(" errcode=0x"); puthex(g_sct_last_ec,2);
        puts_(" (2=len>max,4=unknown,5=len-mismatch,6=proc-fail)\n");
    }
    { uint8_t _fd = (s->kind == ST_RAW && s->bytes) ? s->bytes[0] : 0u;
      arm_time_note(s->kind, s->a, _fd, (uint32_t)(DWT_CYCCNT - _t0) / CYCLES_PER_MS); }
}

/* Bounded walk, the bisection instrument. maxn < 0 = the whole table (run_table). A non-negative maxn stops after that
 * many executed steps (ST_IF is control flow and is not counted), so a caller can run a prefix of an arm and see what
 * the device did — e.g. to find which step of dmr_rx_enter commits the 0x6c SQ_LEVEL record (the reading is a latch
 * that only moves on mode entry).
 * Warning: a prefix leaves the device half-configured by construction. This is a diagnostic: run it, read, then do a
 * full `dmr2 rx` to return to a defined state. It keys nothing: dmr_rx_enter is the receive-side arm and contains no PA,
 * TX or mode-to-TX step. */
static int run_table_n(const arm_step *steps, int maxn);
static int run_table(const arm_step *steps){ return run_table_n(steps, -1); }

/* Walk a table. ST_IF(cond, n): when cond is false, skip the next n steps. */
static int run_table_n(const arm_step *steps, int maxn){
    int ran = 0;
    arm_time_reset();                /* per-step timing for this arm (see arm_time_note) */
    g_arm_t0 = g_boot_ms;            /* start the whole-arm budget (see arm_budget_left) */
    /* Note: the budget is measured in g_boot_ms, which is SysTick-driven and lags through the cpsid-atomic HPI strobes
     * — exactly during the work being budgeted — so real elapsed time can exceed ARM_TOTAL_MS. Everything else
     * timing-critical here uses the free-running DWT_CYCCNT. */
    for(const arm_step *s = steps; s->kind != ST_END; s++){
        if(s->kind == ST_IF){
            if(!arm_cond(s->a)) s += s->c;               /* skip the guarded block */
            continue;
        }
        if(maxn >= 0 && ran >= maxn) break;   /* bounded walk: stop BEFORE the (maxn+1)th step */
        arm_step_run(s);
        ran++;
    }
    return ran;
}


/* ---- `diag` — the single HW-poke surface (knob retirement). Direct access to the HW layer for
 * bring-up; NEVER referenced by a mode driver. Grows as the rebuild proceeds. ---- */
static void cmd_diag(int argc, char *argv[]){
    if(argc < 2){
        puts_("diag: HW-layer poke surface (engine rebuild).\n"
              "  diag field <f_hex> <v_hex>   managed field via converge\n"
              "  diag raw <type> <b0> [b1..]  raw sct_send\n");
        return;
    }
    const char *s = argv[1];
    if(streq(s, "field") && argc >= 4){
        int o = 1, o2 = 1; uint32_t f = parse_num(argv[2], &o); uint32_t v = parse_num(argv[3], &o2);
        if(!o || !o2){ puts_("diag field: bad index / value (hex)\n"); return; }
        if(!hw_set_console((int)f, v)) return;     /* the one checked writer (as `hw set`): TX_ON, width, index */
        hw_touch((int)f); hw_converge_locked();
        puts_("diag field 0x"); puthex((uint8_t)f, 2); puts_(" = 0x"); puthex(v, 8); putc_('\n');
    } else if(streq(s, "raw") && argc >= 4){
        int o = 1; uint32_t type = parse_num(argv[2], &o);
        if(!o || type > 0xFFu){ puts_("diag raw: bad type (hex 00..FF) — nothing sent\n"); return; }
        uint8_t buf[12]; uint32_t n = 0;
        if(!sct_parse_bytes(argc, argv, 3, buf, sizeof buf, &n, "diag raw")) return;   /* no silent buf[12] drop */
        sct_send((uint8_t)type, buf, n); sct_wait_drain("diag", SCT_ACK_MS, 16, 0);
        puts_("diag raw type 0x"); puthex((uint8_t)type, 2); puts_(" sent "); putdec(n); puts_(" bytes\n");
    } else if(streq(s, "naktest")){
        /* Prove the per-command NAK detector: a known-good field (must stay quiet), then deliberately bad fields (must
         * fire SCT-NAK + a datasheet errcode), through the real arm_step_run path. Non-keying: SCT reply only, no RF.
         * `sct boot 0` first. */
        static const uint8_t f_good[] = {0x26,0x00,0x00};    /* SUB_AUDIO off — benign, accepted */
        static const uint8_t f_over[] = {0x1a,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0}; /* 0x1a + 27 junk = over-length */
        static const uint8_t f_unk[]  = {0xee,0x11,0x22};    /* 0xee = unknown command */
        struct { const char *nm; uint8_t type; const uint8_t *b; uint8_t n; } tv[] = {
            {"GOOD 0x26 (quiet expected)", 0x05, f_good, (uint8_t)sizeof(f_good)},
            {"BAD 0x1a over-length",       0x05, f_over, (uint8_t)sizeof(f_over)},
            {"BAD field 0xee unknown",     0x00, f_unk,  (uint8_t)sizeof(f_unk)},
        };
        puts_("diag naktest — proving the arm NAK detector:\n");
        for(unsigned i=0;i<sizeof(tv)/sizeof(tv[0]);i++){
            arm_step ns = { .kind = ST_RAW, .a = tv[i].type, .bytes = tv[i].b, .nbytes = tv[i].n };
            uint32_t n0 = g_sct_naks;
            g_arm_t0 = g_boot_ms;    /* each probe is its own arm: a stale budget would collapse its wait to 0 (NAK unread) */
            puts_(" ["); putdec(i); puts_("] "); puts_(tv[i].nm); puts_(":\n");
            arm_step_run(&ns);                               /* prints the SCT-NAK line itself on a reject */
            puts_("     g_sct_naks delta="); putdec(g_sct_naks - n0);
            if(g_sct_naks > n0){ puts_(" ec=0x"); puthex(g_sct_last_ec,2); }
            putc_('\n');
        }
        puts_("VERDICT: [0] delta MUST be 0 (quiet on GOOD); >=1 of [1]/[2] MUST be >=1 + a SCT-NAK line\n"
              "  => the return-code check is PROVEN to fire on a real reject.\n");
    } else {
        puts_("diag: unknown subcommand\n");
    }
}

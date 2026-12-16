/* wirehost.c — run the shipped SCT wire code on the host and record what it emits.
 *
 * Why
 * ---
 * `make wirecheck` is the strongest regression guard for the SCT wire, and it needs both radios flashed with the build
 * under test — so it cannot gate a commit. Refactors that look harmless can break the wire: one clobbered a caller's
 * pre-resolved TX modulator overlay (~3x under-deviation); another put an ACK wait on ~380 call sites and destroyed the
 * 60 ms slot pacing (carrier-on 17% -> 26%) while changing zero bytes. The byte-and-order half of that check does not need
 * a radio. This runs it in milliseconds.
 *
 * What it is
 * ----------
 * Not a reimplementation. It #includes the real sct.inc.c and drives the real `sct_field_send_m_real` — the trunk every
 * SCT write funnels through, the wire arbiter, the per-unit cal substitution and the record walker. Only the MCU underneath
 * is fake: `REG()` lands in an array, the HPI strobes are captured, and the timing/IO/kernel calls are stubs.
 *
 * Emission is captured by the firmware's own instrumentation: hpi_wb_raw() records every outbound byte into g_hpicap[],
 * which is what `sct tape` dumps and golden_wire.py parses on the bench. Host output and hardware goldens therefore come
 * from the same point by construction. Frames are rendered in the canonical form golden_wire.py uses ("<type> <len>
 * <payload...>", per-unit values tokenised).
 *
 * What this deliberately does not cover — read before trusting a green run:
 *   * Timing. Nothing here measures inter-command gaps, and a pacing regression can change no bytes at all. `make
 *     wirecheck` on hardware remains the only guard for that half. A pass here is necessary, never sufficient.
 *   * The SCT's replies. `sct_wait_drain` is stubbed, so anything conditional on what the baseband answered
 *     (ACK/echo/status) takes the no-reply branch.
 *   * Anything above sct.inc.c — the engine's converge order and the voice paths live in later amalgamation units and are
 *     not built here.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

/* ---------- fake MCU ---------- */
static uint32_t g_fakemem[0x40000];
#define REG(a)            (g_fakemem[((a) >> 2) & 0x3FFFFu])
#define DWT_CYCCNT        (g_fake_cyc += 1000u)
#define CYCLES_PER_MS     120000u
#define SYSTICK_CTRL      REG(0xE000E010u)
#define SYSTICK_CSR_POLL  0x5u
#define CFG_OUT_PP        0x3u
#define CFG_IN_PU         0x8u
static uint32_t g_fake_cyc = 0;
/* mon.h's real-time deadline helpers, over the fake CYCCNT (DWT_CYCCNT, above) (so a deadline really expires) */
#define DWT_US(us)  ((uint32_t)(us) * (CYCLES_PER_MS / 1000u))
static inline void dwt_on(void){ }
static inline int dwt_passed(uint32_t t0, uint32_t cyc){ return (uint32_t)(DWT_CYCCNT - t0) >= cyc; }
static inline void dwt_delay_us(uint32_t us){ (void)us; }

/* ---------- stubs the SCT unit needs ---------- */
#define MON_UNIT_IO 1
static int  streq(const char *a, const char *b){ while(*a && *a==*b){a++;b++;} return *a==*b; }
static void puts_(const char *s){ (void)s; }
static void putc_(char c){ (void)c; }
static void putdec(uint32_t v){ (void)v; }
static void puthex(uint32_t v, int d){ (void)v; (void)d; }
static void puthex32(uint32_t v){ (void)v; }
static void rf_msdelay(uint32_t ms){ (void)ms; }
static void wdt_kick(void){}
static void wdt_kick_now(void){}
static void console_loop_alive(void){}   /* stub: the paused byte wait's beat (kernel.inc.c) */
static void usb_cdc_poll(void){}
static void rcu_gpio_on(int p){ (void)p; }
static uint32_t parse_num(const char *s, int *ok){ (void)s; if(ok)*ok=0; return 0; }
static uint32_t parse_dec(const char *s, uint32_t d){ (void)s; return d; }
/* devcheck.inc.c is not part of this harness — it pulls in the UI, which has no place in a host wire check. sct.inc.c calls
 * fault_note(E_SCT_NAK, ...), so stub the sink. The value below is deliberately meaningless and is not a second copy of the
 * fault-code table: this fault_note discards everything, so nothing can ever observe it. The real code lives once in
 * devcheck.inc.c and is gated by check_fault_codes.py. A missing symbol here breaks `make wirehost` (it reports "BUILD
 * FAILED" rather than comparing any wire), and a gate that cannot build is not a gate. */
enum { E_SCT_NAK = 0, E_SCT_DEAD = 0, E_SCT_BOOT = 0, E_SCT_READ = 0 };   /* E_SCT_READ: the reply-lag onset; the detector raises E_SCT_DEAD; a reported reload notes E_SCT_BOOT */
static void fault_note(uint16_t c, uint8_t a, uint8_t b, uint8_t e){ (void)c;(void)a;(void)b;(void)e; }
/* Same reason, second symbol. codec_wr_p is a macro in devcheck.inc.c that tags the calling file/line before dispatching to
 * codec_wr_p_at. With devcheck excluded there is no macro and no declaration, so sct.inc.c would call it implicitly and a
 * stub after the include would conflict with that implicit int(). It must therefore be declared before the include. */
static int codec_wr_p(uint8_t page, uint8_t reg, uint8_t val){ (void)page;(void)reg;(void)val; return 0; }
static void hw_codec_forget(void){ }   /* engine.inc.c — engine shadow, not part of the wire trunk */
/* hw_wire_type() (engine.inc.c) picks the SCT packet TYPE per field and per mode — 0x05 in DMR, 0x00 otherwise, plus a
 * measured t00 field set. engine.inc.c is not part of this harness, so this harness cannot know the right answer. It must
 * therefore not return a guess: a wrong type byte would make the comparison pass or fail against bytes the stock firmware
 * never sends, which is the one failure a wire check must never have. Refuse loudly instead. If a future case genuinely
 * needs it, bring in the real chooser rather than reimplementing it here — one source, not two. */
static uint8_t hw_wire_type(uint8_t field){
    (void)field;
    fprintf(stderr, "wirehost: hw_wire_type() was called, but engine.inc.c is excluded from this "
                    "harness so the per-mode wire type is unknown. Refusing to compare against a "
                    "guessed type byte.\n");
    exit(2);
}

/* The capture/trace sinks. sct.inc.c emits into the iocap ring and the event log; a host wire check wants neither — it
 * wants the frames, which it captures itself. All no-ops, so nothing here can change the bytes under test. Enumerated by
 * grepping sct.inc.c for the evt_/iocap_/EV_ families rather than added one compile error at a time. */
enum { EV_TXFRAME = 0 };
static void evt_put(int a, int16_t b){ (void)a; (void)b; }
static void evt_drain(void){}
static void iocap_drain(void){}
static void iocap_decode(void){}
/* Signatures copied verbatim from rf.inc.c — not guessed. A stub whose prototype drifts from the real one fails the build in
 * a way that looks like the code under test is wrong. */
static void iocap_note_hpi_tx(const uint8_t *hdr, uint32_t nh, const uint8_t *pay, uint32_t np)
{ (void)hdr;(void)nh;(void)pay;(void)np; }
static void iocap_note_hpi_rx(uint8_t len_hi, uint8_t len_lo, uint8_t type,
                              const uint8_t *fld, uint32_t nf)
{ (void)len_hi;(void)len_lo;(void)type;(void)fld;(void)nf; }
static int  io_rx_ready(void){ return 0; }
static char io_getc(void){ return 0; }
static uint8_t g_io_usb = 0;
typedef struct { void *owner; int count; } wh_mutex;
static wh_mutex g_bus;
static void k_mutex_lock(wh_mutex *m){ (void)m; }
static void k_mutex_unlock(wh_mutex *m){ (void)m; }
/* The named critical section from mon.h. Under MON_HOST_BUILD these are no-ops — that is what makes the shipped sct.inc.c
 * compile here. */
static inline uint32_t mon_irq_save(void){ return 0u; }
static inline void     mon_irq_restore(uint32_t pm){ (void)pm; }
static inline void     mon_nop(void){ }

/* No intercept is needed. hpi_wb_raw() already records every outbound byte into g_hpicap[] — the firmware's own capture,
 * the one `sct tape` dumps and golden_wire.py parses on the bench. Reusing it means host output and hardware goldens come
 * from the same instrumentation point by construction. */
#include "lc_pi.h"   /* aesfh_lc_pi_feed — sct.inc.c calls it in lc77_note; header-only, no deps */
/* cd_note lives in voice.inc.c (same amalgamation TU on-target, but not built here) — it only feeds the inbound census
 * timeline, which this byte-and-order harness does not score. Stub it. */
static void cd_note(uint8_t fid, uint8_t len){ (void)fid; (void)len; }
/* lc77_note routes data-class 0x77 bursts to the control-burst park (ctlb_rx_route77, ctl_burst_rx.inc.c — not included
 * here). Stubbed inert: the routing is not what these tests measure. (Inbound 0x43 is the SCT's TX ready-for-next, not a
 * delivery.) */
static void ctlb_rx_route77(const uint8_t *b, int n){ (void)b; (void)n; }
static void rxo_touch(uint8_t what){ (void)what; }   /* stub: the receive log (ctl_burst_rx.inc.c) */

/* call_wire.inc.c is not part of this host test; sct.inc.c's lc77_note calls into it. No-op stub: the call accept decision
 * is proven against the real functions in callhost/callfsmhost, not here. */
static void call_rx_lc(const uint8_t *b, int n) { (void)b; (void)n; }
/* mode_dmr.inc.c's end-of-over hook, same situation. Counting rather than inert: this harness drives the SCT wire trunk, so
 * if a burst ever reaches lc77_note here the count is the honest answer. The round trip (shipped builder -> shipped parser)
 * is proven in schedhost.c; the sender/parser op agreement is gated by check_terminator_rx.py. */
static unsigned g_wh_term_n;
static void     radio_call_end_note(void) { g_wh_term_n++; }
/* mode_dmr.inc.c's carrier-evidence hook (SLOT_FOUND / accepted LC bursts). Counting, for the same reason as the
 * terminator hook: a burst driven into lc77_note must reach it, or the evidence is unwired. */
static unsigned g_wh_sync_n;
static void     radio_rx_sync_note(void) { g_wh_sync_n++; }
/* mode_dmr.inc.c's owed-crypto-arm hook (a new call's voice header / PI). Counting, as the terminator and carrier-evidence
 * hooks: a header driven into lc77_note must reach it, or the payment is unwired. */
static unsigned g_wh_owed_n;
static void     radio_rx_owed_arm_lc(void) { g_wh_owed_n++; }
/* mode_dmr.inc.c's call-start hook for burst FH (#200: a voice header / PI on our slot makes a presumed return a new
 * call). Counting, as the owed-arm hook. */
static unsigned g_wh_cstart_n;
static void     bfh_rx_call_start_lc(void) { g_wh_cstart_n++; }
/* the one NEW_EVENT route (voice.inc.c, not in this harness). Counted; schedhost.c asserts the route itself. */
static unsigned g_wh_ev_n;
static void cd_new_event(uint8_t code){ (void)code; g_wh_ev_n++; }
static uint32_t radio_term_seen(void)     { return g_wh_term_n; }

static void sctlife_ctx(uint32_t *at_ms, uint8_t *th, char *cmd, unsigned n) { *at_ms = 0; *th = 9u; if (n) cmd[0] = 0; }   /* stub (kernel.inc.c) */
#include "tgate.inc.c"   /* sct.inc.c records each tone gate here (main.c includes it first too) */
static int tick_pause_refused(void){ return 0; }   /* io.inc.c: the PA is never live on the host */
#include "monline.h"   /* MON_LINE / MON_FILE: the caller tags sct.inc.c records (mon.h is not included here) */
#include "sct.inc.c"

/* Forward-declared in sct.inc.c but defined in later amalgamation units (engine/rf/audio/voice). Stubbed rather than pulled
 * in: this harness deliberately covers the SCT wire trunk only — see the caveat at the top. hw_shadow_observe in particular
 * means the engine shadow is not updated here, which is fine for a byte-and-order check and is why the engine's converge
 * order is not covered. */
static void hw_gate_forget(void){ }
static void hw_shadow_unknow(uint8_t field){ (void)field; }   /* the trunk's NAK un-know (engine) */
static void hw_raw_unknow(uint8_t type, const uint8_t *b, uint32_t n, uint8_t sure){ (void)type; (void)b; (void)n; (void)sure; }   /* stub (engine) */
static int  hw_gate_redundant(uint8_t type, const uint8_t *f, uint32_t n){ (void)type;(void)f;(void)n; return 0; }
static void hw_shadow_invalidate(void){ }
static void hw_shadow_observe(uint8_t type, const uint8_t *f, uint32_t n){ (void)type;(void)f;(void)n; }
static void rf_cfg_out(uint32_t port, uint32_t pin){ (void)port;(void)pin; }
static void sct_replay_init(void){ }
static void sct_status_send(const uint8_t *f, uint32_t n){ (void)f;(void)n; }
static void sct_warm_invalidate(void){ }

/* ---------- canonical rendering, matching golden_wire.py::canon_line ---------- */
/* Per-unit (cal-derived) fields are tokenised so the output is radio-independent — the same rule the
 * bench recorder uses, or a frozen literal would compare equal to a real per-unit value. */
static int perunit(uint8_t f){ return f==0x2c||f==0x39||f==0x68||f==0x69||f==0x7a; }

/* Frame layout, derived from the emitted bytes rather than assumed:
 *     84 a9 61 00  <n>  <type>  <payload x n>  [pad]
 * n is the payload length (not payload+type: assuming that renders every frame one byte short). An odd n is followed by a
 * pad byte: the n=3 record consumed 10 bytes, not 9. The scanner resynchronises on the magic, so the pad is skipped
 * naturally rather than needing to be modelled. */
static void wh_dump(const char *tag)
{
    printf("### %s\n", tag);
    unsigned i = 0, frames = 0;
    while(i + 6 <= g_hpicap_n){
        if(!(g_hpicap[i]==0x84 && g_hpicap[i+1]==0xa9 && g_hpicap[i+2]==0x61 && g_hpicap[i+3]==0x00)){ i++; continue; }
        unsigned paylen = g_hpicap[i+4], type = g_hpicap[i+5];
        if(paylen == 0 || i + 6 + paylen > g_hpicap_n) break;
        const uint8_t *pay = &g_hpicap[i+6];
        printf("%02x %02x", type, paylen);
        if(paylen && perunit(pay[0])) printf(" %02x <PU:%02x>", pay[0], pay[0]);
        else for(unsigned k = 0; k < paylen; k++) printf(" %02x", pay[k]);
        printf("\n");
        frames++;
        i += 6 + paylen;   /* an odd paylen leaves a pad byte; the magic scan skips it */
    }
    if(getenv("WIREHOST_RAW")){                       /* WIREHOST_RAW=1 to see the byte stream */
        printf("### RAW:");
        for(unsigned k = 0; k < g_hpicap_n && k < 200u; k++) printf(" %02x", g_hpicap[k]);
        printf("\n");
    }
    printf("### %s: %u frames, %u bytes\n", tag, frames, (unsigned)g_hpicap_n);
    g_hpicap_n = 0;
}

int main(int argc, char **argv)
{
    (void)argc; (void)argv;
    g_hpicap_on = 1;   /* the firmware's own outbound capture — same point `sct tape` uses */

    /* Drive the real trunk with the real record walker over a table supplied here, so the harness
     * exercises sct_rec_next + the arbiter + the substitution + the framing exactly as the firmware
     * does. (The big replay tables live in later amalgamation units; see the header caveat.) */
    static const uint8_t seq[] = {
        0x05,0x02, 0x1a,0x02,
        0x05,0x02, 0x77,0x01,
        0x00,0x02, 0x2a,0x00,
        0x05,0x03, 0x2c,0x0d,0xac,          /* per-unit -> must render as <PU:2c> */
        0x05,0x04, 0x18,0x00,0x00,0x00,
        0x00,0x02, 0x10,0x10,
        0x05,0x02, 0x6f,0x80,
    };
    sct_rec_t c; sct_rec_init(&c, seq, sizeof seq);
    while(sct_rec_next(&c))
        (void)sct_field_send_m_real(c.t, c.pay, c.n, 0 /*mode*/, "wirehost", SCTW_FULL);
    wh_dump("walker+trunk");
    return 0;
}

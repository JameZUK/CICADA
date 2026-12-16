/* schedhost.c — run the shipped burst scheduler on the host and check what it emits.
 *
 * Why this exists
 * ---------------
 * Neither half of the TX/RX architecture is bench-scoreable alone (both ends must land together), and `make wirehost`
 * covers only the TX arm's 7 frames — so it is not evidence the scheduler is right. This is the gate that can catch a wrong
 * scheduler before a radio is touched.
 *
 * What it is
 * ----------
 * Not a reimplementation — that would be unable to catch a bug in the thing it is testing. It #includes the real
 * tx_sched.inc.c (the kinds ring, the PI builders, the stock prologue rule, the per-cycle converge) and the real sct.inc.c
 * trunk underneath, and drives them exactly as hw_dmr_tx_relay's sustain loop does: per superframe converge + schedule,
 * then drain one kind per slot with the voice burst as filler. Emission is captured by the firmware's own g_hpicap[], the
 * same instrumentation `sct tape` dumps — so host output and bench goldens come from one point.
 *
 * What it checks (the properties the scheduler is supposed to have)
 *   1. Per superframe the PI goes out once, as 0x24 + 0x25 in front of the header — the stock prologue rule, re-run every
 *      superframe with no first-time latch.
 *   2. Never two 0x43 bursts in one slot (the stock drain sends one per call) — which is what an inline PI inside the 60 ms
 *      relay window would do — and no filler traffic on the empty slots.
 *   3. The ring stays bounded over a long call — 3 signalling bursts per superframe, rest silent.
 *   4. The PI header's bytes match the RE'd layout that the RX parser (lc_pi.h) reads: f[1]=0x00 FLCO-0, f[3]=alg|0x20,
 *      f[5]=keyid, f[6..9]=MI, and the MI is the live nonce.
 *   5. The per-cycle converge emits CC 0x77, CALL_SLOT 0x6f=0x80, WORK_MODE 0x18=02 — and does not touch PROCESS_MODE
 *      (0x1a), which the relay needs left standing at 0x02.
 *   6. A plain (unencrypted) call schedules no PI at all.
 *
 * Not covered: timing/pacing (nothing here measures the 60 ms slot clock), the SCT's replies (drains are stubbed, so
 * reply-conditional branches take the no-reply path), and the whole RX side. A pass is necessary, never sufficient — same
 * caveat as wirehost.c.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

/* ---------- fake MCU (same shims as wirehost.c) ---------- */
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

#define MON_UNIT_IO 1
static int  streq(const char *a, const char *b){ while(*a && *a==*b){a++;b++;} return *a==*b; }
static void puts_(const char *s){ (void)s; }
static void putc_(char c){ (void)c; }
static void putdec(uint32_t v){ (void)v; }
static void puthex(uint32_t v, int d){ (void)v; (void)d; }
static void puthex32(uint32_t v){ (void)v; }
static void rf_msdelay(uint32_t ms){ (void)ms; }
static void wdt_kick(void){}
/* lc77_note routes data-class 0x77 bursts to the control-burst park (ctlb_rx_route77, ctl_burst_rx.inc.c — a file this host
 * test does not include). Stubbed inert: the routing is not what these tests measure. */
static void ctlb_rx_route77(const uint8_t *b, int n){ (void)b; (void)n; }
static void rxo_touch(uint8_t what){ (void)what; }   /* stub: the receive log (ctl_burst_rx.inc.c) */
static void wdt_kick_now(void){}
static void console_loop_alive(void){}   /* stub: the paused byte wait's beat (kernel.inc.c) */
static void usb_cdc_poll(void){}
static void rcu_gpio_on(int p){ (void)p; }
static uint32_t parse_num(const char *s, int *ok){ (void)s; if(ok)*ok=0; return 0; }
static int  io_rx_ready(void){ return 0; }
static int  io_abort_requested(void){ return 0; }   /* host: never aborted */
static char io_getc(void){ return 0; }
static uint8_t g_io_usb = 0;
typedef struct { void *owner; int count; } wh_mutex;
static wh_mutex g_bus;
static void k_mutex_lock(wh_mutex *m){ (void)m; }
static void k_mutex_unlock(wh_mutex *m){ (void)m; }
static inline uint32_t mon_irq_save(void){ return 0u; }
static inline void     mon_irq_restore(uint32_t pm){ (void)pm; }
static inline void     mon_nop(void){ }
#include "lc_pi.h"
static void cd_note(uint8_t fid, uint8_t len){ (void)fid; (void)len; }
/* The stubs must precede the include: after `#include "sct.inc.c"`, every symbol sct.inc.c calls gets an implicit
 * declaration and then conflicts with the real stub below it, and the harness stops building at all. Keep this block in sync
 * when sct.inc.c gains a new external call — a host self-check that does not compile is not a check. */
static int  codec_wr_p(uint8_t page, uint8_t reg, uint8_t val){ (void)page;(void)reg;(void)val; return 0; }
static void hw_gate_forget(void){ }
static void hw_shadow_unknow(uint8_t field){ (void)field; }   /* the trunk's NAK un-know (engine) */
static void hw_raw_unknow(uint8_t type, const uint8_t *b, uint32_t n, uint8_t sure){ (void)type; (void)b; (void)n; (void)sure; }   /* stub (engine) */
static void hw_codec_forget(void){ }
static int  hw_gate_redundant(uint8_t type, const uint8_t *f, uint32_t n){ (void)type;(void)f;(void)n; return 0; }
static void hw_shadow_invalidate(void){ }
static void hw_shadow_observe(uint8_t type, const uint8_t *f, uint32_t n){ (void)type;(void)f;(void)n; }
static void rf_cfg_out(uint32_t port, uint32_t pin){ (void)port;(void)pin; }
static void sct_replay_init(void){ }
static void sct_status_send(const uint8_t *f, uint32_t n){ (void)f;(void)n; }
static void sct_warm_invalidate(void){ }
static uint32_t parse_dec(const char *s, uint32_t dflt){ (void)s; return dflt; }
/* hw_wire_type() lives in engine.inc.c, which this harness does not include (sct_local_tone() takes its packet type from
 * it). The DMR value is the meaningful one for a scheduler test. */
static uint8_t hw_wire_type(uint8_t field){ (void)field; return 0x05u; }
/* no-op macros, so the harness never has to track these hooks' signatures as they evolve */
#define E_SCT_NAK   0x0201u
#define E_SCT_DEAD  0x0204u
#define E_SCT_BOOT  0x0202u   /* a reported reload is noted as E-0202 ctx B4 */
#define E_SCT_READ  0x0203u   /* the reply-lag onset (sct_lag_note) */
#define EV_TXFRAME  0
/* a FUNCTION, not a macro: check_fault_codes.py exempts a definition whose first parameter is typed
 * (its "(?:const )?uintN_t \w+" rule), and a `#define fault_note(c,...)` reads to that gate as a CALL
 * passing a bare value instead of an E_* name. Conform to the convention rather than weaken the gate. */
static uint16_t g_host_last_fault = 0; static int g_host_nfault = 0;   /* lets a check see which fault fired */
static int g_host_ndead = 0;            /* E_SCT_DEAD counted on its own — a 17-01 report also notes B4 */
static uint8_t g_host_last_a = 0;       /* the context byte (B4 = reported reload) */
static void fault_note(uint16_t code, uint8_t a, uint8_t b, uint8_t ec){ (void)b;(void)ec; g_host_last_fault = code; g_host_nfault++;
    g_host_last_a = a; if(code == 0x0204u) g_host_ndead++; }
#define evt_put(kind,aux)          ((void)0)
#define evt_drain()                ((void)0)
#define iocap_note_hpi_tx(...)     ((void)0)
#define iocap_note_hpi_rx(...)     ((void)0)
#define iocap_drain()              ((void)0)
/* call_wire.inc.c is not part of this host test; sct.inc.c's lc77_note calls into it. No-op stub: the call accept decision is
 * proven against the real functions in callhost/callfsmhost, not here. */
static void call_rx_lc(const uint8_t *b, int n) { (void)b; (void)n; }
/* the terminator hook. Counting, not inert: schedhost drives lc77_note with real burst bytes, so a stub that did nothing would
 * let the detector be deleted without this harness noticing. The count is asserted below. */
static unsigned g_sh_term_n;
static void     radio_call_end_note(void) { g_sh_term_n++; }
/* mode_dmr.inc.c's carrier-evidence hook (SLOT_FOUND / accepted LC bursts). Counting, for the same reason as the terminator
 * hook: a burst driven into lc77_note must reach it, or the evidence is unwired. */
static unsigned g_sh_sync_n;
static void     radio_rx_sync_note(void) { g_sh_sync_n++; }
/* mode_dmr.inc.c's owed-crypto-arm hook (a new call's voice header / PI). Counting, as the terminator and carrier-evidence
 * hooks: a header driven into lc77_note must reach it, or the payment is unwired. */
static unsigned g_sh_owed_n;
static void     radio_rx_owed_arm_lc(void) { g_sh_owed_n++; }
/* mode_dmr.inc.c's call-start hook for burst FH (#200: a voice header / PI on our slot makes a presumed return a new
 * call). Counting: the checks below drive the real lc77_note and assert which bursts reach it. */
static unsigned g_sh_cstart_n;
static void     bfh_rx_call_start_lc(void) { g_sh_cstart_n++; }
static uint32_t radio_term_seen(void)     { return g_sh_term_n; }

/* the one NEW_EVENT route lives in voice.inc.c (not in this harness). Recording, not inert: the check below drives the real
 * sct_inbound_ctrl with a 0x1b frame — the path sct_send's pre-send drain takes — and asserts the code arrives, so the route
 * cannot be cut without this harness noticing. */
static unsigned g_sh_ev_n; static uint8_t g_sh_ev_code;
static void cd_new_event(uint8_t code){ g_sh_ev_n++; g_sh_ev_code = code; }
static void sctlife_ctx(uint32_t *at_ms, uint8_t *th, char *cmd, unsigned n) { *at_ms = 0; *th = 9u; if (n) cmd[0] = 0; }   /* stub (kernel.inc.c) */
#include "tgate.inc.c"   /* sct.inc.c records each tone gate here (main.c includes it first too) */
static int tick_pause_refused(void){ return 0; }   /* io.inc.c: the PA is never live on the host */
#include "monline.h"   /* MON_LINE / MON_FILE: the caller tags sct.inc.c records (mon.h is not included here) */
#include "sct.inc.c"

/* ---------- the two things tx_sched.inc.c needs from later amalgamation units ---------- */
static uint32_t g_tx_nonce = 0x11111111u;      /* the CSPRNG nonce — the PI must not carry it (it carries IV_0) */
/* the PI builder advertises IV_0 (g_vtx.nonce) for codec v3 — voice.inc.c owns both on target. */
#include "voice_session.h"
static aesfh_voice_tx g_vtx = { .nonce = 0xE9A46B2Cu };   /* v3 only: the PI carries the over's IV_0 (g_vtx.nonce) */
/* the PI key-ID carries the voice key's time slot mod 256 — rtc_hop.inc.c owns it on target. */
static uint64_t g_voice_key_slot = 59375133u;   /* a realistic RTC/30 s slot; low byte 0x9D */
/* dmr_get_lc() builds the call LC from the configured source/dest IDs; the scheduler only copies it,
 * so a fixed stand-in is enough here and keeps the harness independent of the codeplug. */
static uint8_t g_host_flco = 0x00u;   /* 0x00 group call, 0x03 individual: the PI's byte-0 bit 5 follows it */
static void dmr_get_lc(uint8_t *lc){
    lc[0]=g_host_flco; lc[1]=0x10; lc[2]=0x00;        /* FLCO/FID */
    lc[3]=0x00; lc[4]=0x00; lc[5]=0x01;        /* dest addr */
    lc[6]=0x00; lc[7]=0x00; lc[8]=0x02;        /* src addr  */
}
/* dmr_tx_callslot() lives in voice.inc.c, which this harness does not include; the scheduler's only user is the unwired
 * per-cycle converge, which nothing here calls. TS1's value (g_dmr_ts = 1), named so a CALL_SLOT on the tape is judged against
 * the key's byte and not 0x80. */
static uint8_t dmr_tx_callslot(void){ return 0xC1u; }
#include "tx_sched.inc.c"
/* the PI config that engine.inc.c defines on target (tentative decls in tx_sched.inc.c) */
static uint8_t  g_dmr_pi_alg   = 5;
static uint8_t  g_dmr_pi_keyid = 1;
static uint8_t  g_dmr_pi_iv[4] = {0x12,0x34,0x56,0x78};

/* ---------- captured-frame decode (same layout rule as wirehost.c) ---------- */
typedef struct { uint8_t type, paylen, pay[32]; } frame_t;
static frame_t g_fr[512]; static int g_fr_n = 0;
static void collect(void){
    unsigned i = 0;
    while(i + 6 <= g_hpicap_n){
        if(!(g_hpicap[i]==0x84 && g_hpicap[i+1]==0xa9 && g_hpicap[i+2]==0x61 && g_hpicap[i+3]==0x00)){ i++; continue; }
        unsigned paylen = g_hpicap[i+4], type = g_hpicap[i+5];
        if(paylen == 0 || i + 6 + paylen > g_hpicap_n) break;
        if(g_fr_n < (int)(sizeof g_fr / sizeof g_fr[0])){
            frame_t *f = &g_fr[g_fr_n++];
            f->type = (uint8_t)type; f->paylen = (uint8_t)(paylen > 32 ? 32 : paylen);
            memcpy(f->pay, &g_hpicap[i+6], f->paylen);
        }
        i += 6 + paylen;
    }
    g_hpicap_n = 0;
}

static int fails = 0;
static void ok(const char *what, int cond){ printf("  %-62s %s\n", what, cond?"ok":"FAIL"); if(!cond) fails++; }

/* ---------- drive the scheduler exactly as hw_dmr_tx_relay's sustain loop does ---------- */
/* engine.inc.c's loop, with the hardware-dependent parts (tick wait, 60 ms pacing, TOT, prime) left
 * out — those do not change a single emitted byte, which is what this harness scores. */
static int g_slot_frames[256];      /* 0x43 bursts emitted per slot */
static uint8_t g_slot_kind[256];    /* the 0x43 op byte seen in that slot (0 = none) */
static int g_qdepth_max = 0;


/* drain the whole ring, a slot of fake time apart (the spacing check needs real elapsed time) */
static int drain_all(void){
    int n = 0;
    while(!hw_burst_empty()){
        if(hw_sched_drain_one()) n++;
        g_fake_cyc += 60u * CYCLES_PER_MS;
    }
    collect();
    return n;
}

static void sim_call(int superframes, int privacy, uint8_t cc)
{
    /* Mirrors hw_dmr_tx_relay's loop, including the legacy pump's g_dmr_pumpslots gate with the shipped default. A sim that
     * modelled a different shape (a VOICE filler on every empty slot) would pass while the real loop pushed a 0x43 burst
     * every slot — which the bench rejects outright (keyed 15 s -> 2.1 s). A harness that does not track the shipped loop is
     * worse than none. */
    const uint32_t PUMPSLOTS = 5;            /* g_dmr_pumpslots default */
    hw_burst_clear();
    for(uint32_t slots = 0; slots < (uint32_t)superframes * 6u; slots++){
        int before = g_fr_n;
        if((slots % 6u) == 0u){
            if(g_hw_cvg_mode) hw_tx_converge_cycle(cc);          /* off by default — measured costly */
            if(g_hw_sched_pi) hw_sched_hdr_group_n(privacy, 0);  /* off by default */
        }
        int d = hw_sched_drain_one();        /* 1 sent, 0 empty, -1 spacing held it */
        if(d == 1){
        } else if(d == 0 && slots < PUMPSLOTS){   /* legacy pump ONLY on a genuinely empty ring */
            hw_burst_push(HW_OP_VOICE);
            uint8_t f[16]; int n = hw_burst_build(hw_burst_pop(), f); (void)sct_send(0x05, f, n);
        }
        { int d = (g_hw_bq_tail - g_hw_bq_head + HW_BURST_QSZ) % HW_BURST_QSZ;
          if(d > g_qdepth_max) g_qdepth_max = d; }
        collect();
        g_fake_cyc += 60u * CYCLES_PER_MS;   /* a slot of real time — the drain's spacing needs it */
        g_slot_frames[slots] = 0; g_slot_kind[slots] = 0;
        for(int k = before; k < g_fr_n; k++)
            if(g_fr[k].paylen >= 2 && g_fr[k].pay[0] == 0x43){
                g_slot_frames[slots]++; g_slot_kind[slots] = g_fr[k].pay[1];
            }
    }
}

int main(void)
{
    g_hpicap_on = 1;
    printf("=== schedhost: the SHIPPED burst scheduler, on the host ===\n\n");

    /* ---- encrypted call, 6 superframes ---- */
    g_fr_n = 0; g_qdepth_max = 0;
    sim_call(6, 1, 0x01);
    int pi_hdr = 0, pi_emb = 0, hdr = 0, voice = 0, cc = 0, callslot = 0, wm = 0, procmode = 0;
    int two_in_a_slot = 0, empty_slots = 0;
    for(int i = 0; i < 36; i++){
        if(g_slot_frames[i] > 1) two_in_a_slot++;
        if(g_slot_frames[i] == 0) empty_slots++;
    }
    for(int i = 0; i < g_fr_n; i++){
        const uint8_t *p = g_fr[i].pay;
        if(g_fr[i].paylen < 2) continue;
        if(p[0] == 0x43){
            if(p[1] == 0x00) pi_hdr++; else if(p[1] == 0x1f) pi_emb++;
            else if(p[1] == HW_OP_HEADER) hdr++; else if(p[1] == HW_OP_VOICE) voice++;
        }
        else if(p[0] == 0x77) cc++;
        else if(p[0] == 0x6f){ callslot++; if(p[1] != dmr_tx_callslot()) printf("  !! CALL_SLOT byte %02x, expected %02x\n", p[1], dmr_tx_callslot()); }
        else if(p[0] == 0x18) wm++;
        else if(p[0] == 0x1a) procmode++;
    }
    printf("  6 superframes, encrypted: PI hdr=%d emb=%d header=%d voice=%d | CC=%d CALL_SLOT=%d WM=%d PM=%d\n",
           pi_hdr, pi_emb, hdr, voice, cc, callslot, wm, procmode);
    printf("  slots with >1 burst=%d, empty slots=%d, max ring depth=%d\n",
           two_in_a_slot, empty_slots, g_qdepth_max);

    /* Mid-call PI is off by default: the per-superframe PI measured a null on air (7.0 per key either way), so the call-start
     * prologue carries it and nothing is scheduled mid-call. (Scheduled sends set g_sct_nodrain, so the pre-send drain cannot
     * discard inbound voice if it is turned back on.) */
    ok("nothing is scheduled mid-call at the shipped defaults", pi_hdr == 0 && pi_emb == 0 && hdr == 0);
    ok("...and both mid-call knobs are off", g_hw_sched_pi == 0 && g_hw_cvg_mode == 0);
    ok("never more than ONE 0x43 burst in a slot (stock drains one per slot)", two_in_a_slot == 0);
    /* the stock ring is empty on most slots and the drain then does nothing — the scheduler must not manufacture filler
     * traffic. 6 superframes = 36 slots: 18 carry signalling, and of the remaining 18 only the legacy pump's first slots emit
     * anything at all. */
    ok("the scheduler emits NO filler traffic (empty slots stay silent)", empty_slots >= 15);
    ok("voice bursts come only from the legacy head-of-call pump", voice <= 5);
    ok("the ring stays bounded over the call", g_qdepth_max <= 4);
    /* the default converge is CC + CALL_SLOT (g_hw_cvg_mode 2): adding WORK_MODE measured worse on the bench (PI parsed 5-6
     * -> 2, muting 45/54 -> 90/90), so it is off by default and knobbed. */
    ok("no converge traffic at the shipped defaults (oracle: it buys nothing on air)",
       cc == 0 && callslot == 0 && wm == 0);
    ok("converge does NOT touch PROCESS_MODE (relay must stand at 0x02)", procmode == 0);

    /* ---- the call-start group: the stock prologue + the repeats, and the PI's bytes ---- */
    g_fr_n = 0; hw_burst_clear(); g_hpicap_n = 0;
    hw_sched_hdr_group(1);                       /* full=1 + (pireps-1) extra PI headers */
    { int n = drain_all();
      int h = 0, em = 0, hd = 0;
      const uint8_t *pi = NULL;
      for(int i2 = 0; i2 < g_fr_n; i2++){
          const uint8_t *p = g_fr[i2].pay;
          if(g_fr[i2].paylen < 2 || p[0] != 0x43) continue;
          if(p[1] == 0x00){ h++; if(!pi && g_fr[i2].paylen >= 10) pi = p; }
          else if(p[1] == 0x1f) em++;
          else if(p[1] == HW_OP_HEADER) hd++;
      }
      printf("  call-start group: %d kinds -> PI hdr=%d emb=%d header=%d (pireps=%d)\n",
             n, h, em, hd, g_hw_pi_reps);
      ok("call start emits stock's full prologue (0x24 + 0x25 + header)", em == 1 && hd == 1);
      ok("...plus the extra PI copies that lift the one-shot land rate", h == g_hw_pi_reps);
      ok("a PI header frame was emitted", pi != NULL);
      if(pi){
          printf("  PI header:");
          for(int k = 0; k < 13; k++) printf(" %02x", pi[k]);
          printf("\n");
          ok("FLCO 0 (the byte the RX's PI parser keys on)", pi[1] == 0x00);
          /* bit 5 = individual call (as the stock firmware sets it): a group call airs the bare alg (AES-256 -> 0x05). The make
           * rule checks the exit status, so this line fails the build when it fails. */
          ok("#334 group call: alg byte = alg (AES-256 -> 0x05), bit 5 clear", pi[3] == (uint8_t)(g_dmr_pi_alg & 7u));
          { uint8_t fi[16]; g_host_flco = 0x03u; (void)hw_build_pi_hdr(fi); g_host_flco = 0x00u;
            ok("#334 individual call: alg|0x20 (AES-256 -> 0x25)", fi[3] == (uint8_t)((g_dmr_pi_alg & 7u) | 0x20u)); }
          ok("MFID 0x10 where stock puts it", pi[4] == 0x10);
          ok("#179 keyid at b[5] = the key's time slot mod 256 (not the static user key-ID)",
             pi[5] == (uint8_t)g_voice_key_slot);
          { uint8_t e[8]; int ne = hw_build_pi_emb(e);
            uint8_t kid = (uint8_t)((e[3] << 5) | (e[4] >> 3));
            ok("#179 the 0x25 embedded keyID:alg carries the same slot byte", ne == 5 && kid == (uint8_t)g_voice_key_slot); }
          ok("MI[4] at b[6..9] = the over's IV_0 (g_vtx.nonce) — not the static IV, not g_tx_nonce",
             pi[6] == 0xE9 && pi[7] == 0xA4 && pi[8] == 0x6B && pi[9] == 0x2C);
          /* codec v3: the PI must advertise IV_0 (what the over is keyed from), not the CSPRNG nonce — the receiver's v3 PI
           * anchor keys superframe 0 from it. */
          { uint8_t f3[16]; uint32_t keep = g_vtx.nonce; g_vtx.nonce = 0x80005000u;
            int n3 = hw_build_pi_hdr(f3); g_vtx.nonce = keep;
            ok("codec v3: PI MI = IV_0 (g_vtx.nonce), not g_tx_nonce (#191)",
               n3 == 13 && f3[6] == 0x80 && f3[7] == 0x00 && f3[8] == 0x50 && f3[9] == 0x00); }
          { uint8_t f0[16]; uint32_t keep = g_vtx.nonce; g_vtx.nonce = 0u;   /* role 0, over 0: a real IV_0 */
            int n0 = hw_build_pi_hdr(f0); g_vtx.nonce = keep;
            ok("codec v3: IV_0 == 0 is advertised as 0, not the static fallback IV (#191)",
               n0 == 13 && f0[6] == 0 && f0[7] == 0 && f0[8] == 0 && f0[9] == 0); }
          aesfh_lc_pi s2; aesfh_lc_pi_reset(&s2);
          aesfh_lc_pi_feed(&s2, pi, 13);
          ok("the REAL RX parser accepts it (seen + alg 5 + keyid)",
             s2.seen == 1 && s2.alg == 5 && s2.keyid == (uint8_t)g_voice_key_slot);
          ok("and recovers the same MI the TX put in",
             s2.mi[0]==0xE9 && s2.mi[1]==0xA4 && s2.mi[2]==0x6B && s2.mi[3]==0x2C);
      }
    }

    /* ---- call-start prologue: the stock firmware enqueues it and lets the per-slot drain air it ---- */
    /* Draining eagerly at enqueue time produces a long head on the air (measured: 542 ms). The stock firmware enqueues N
     * fillers + (PI hdr, PI emb) + the voice header, and empties the ring one burst per slot while CHAN_D voice flows. So:
     * nothing may be aired at enqueue time, and the per-slot drain must produce the stock op order over the following
     * slots. */
    { g_fr_n = 0; hw_burst_clear(); g_hpicap_n = 0;
      const int NFILL = 2;   /* the sim pins 2 deliberately: it tests the order, which is independent of the count. The
                              * radio default is 4. */
      for(int k = 0; k < NFILL; k++) hw_burst_push(HW_OP_HEADER);   /* stock kind 0xe, op 0x01 */
      hw_burst_push(HW_K_PI_HDR);                                   /* stock 0x24 -> op 0x00 */
      hw_burst_push(HW_K_PI_EMB);                                   /* stock 0x25 -> op 0x1f */
      hw_burst_push(HW_OP_VOICE);                                   /* stock kind 2, op 0x11, LAST */
      collect();
      ok("NOTHING is aired at enqueue time (no eager drain)", g_fr_n == 0);
      ok("the prologue is pending in the ring", !hw_burst_empty());
      /* now the sustain loop's per-slot drain, exactly as hw_dmr_tx_relay calls it */
      int n = 0; uint8_t ops[32];
      for(int slot = 0; slot < 12 && n < 32; slot++){
          int d = hw_sched_drain_one();
          if(d == 1){ collect();
              for(int i2 = 0; i2 < g_fr_n && n < 32; i2++)
                  if(g_fr[i2].paylen >= 2 && g_fr[i2].pay[0] == 0x43) ops[n++] = g_fr[i2].pay[1];
              g_fr_n = 0;
          }
          g_fake_cyc += 60u * CYCLES_PER_MS;      /* one slot of real time */
      }
      printf("  per-slot drain op order:");
      for(int k = 0; k < n; k++) printf(" %02x", ops[k]);
      printf("   (stock: 01 01 00 1f 11)\n");
      int ok_fill = (n > NFILL) && ops[0]==0x01 && ops[1]==0x01;
      int ok_pi   = (n > NFILL+1) && ops[NFILL]==0x00 && ops[NFILL+1]==0x1f;
      int ok_last = (n >= 1) && ops[n-1]==0x11;
      int ok_cnt  = (n == NFILL + 3);
      ok("fillers first (op 0x01)", ok_fill);
      ok("then the PI pair (0x24 -> op 0x00, 0x25 -> op 0x1f)", ok_pi);
      ok("the VOICE HEADER (op 0x11) is LAST", ok_last);
      ok("exactly NFILL+3 bursts — no extra copies", ok_cnt);
      ok("ONE burst per slot, never two", n <= 12);
      /* no primer: with the prologue interleaved there are no dead slots to fill — which this sim's "one burst per slot"
       * above already pins. */
    }

    /* ---- cvg=3 must still emit WORK_MODE (the knob is the way back) ---- */
    g_fr_n = 0; g_qdepth_max = 0; g_hw_cvg_mode = 3;
    sim_call(3, 1, 0x01);
    { int wm3 = 0, cc3 = 0;
      for(int i = 0; i < g_fr_n; i++)
          if(g_fr[i].paylen >= 2){ if(g_fr[i].pay[0] == 0x18) wm3++; else if(g_fr[i].pay[0] == 0x77) cc3++; }
      printf("  cvg=3: CC=%d WORK_MODE=%d over 3 superframes\n", cc3, wm3);
      ok("`hw cvg 3` restores the WORK_MODE re-assert", wm3 == 3 && cc3 == 3);
    }
    g_hw_cvg_mode = 2;

    /* ---- a plain call must schedule no PI at all ---- */
    g_fr_n = 0; g_qdepth_max = 0;
    sim_call(4, 0, 0x01);
    { int p_hdr = 0, p_emb = 0, p_hdrk = 0;
      for(int i = 0; i < g_fr_n; i++){
          const uint8_t *p = g_fr[i].pay;
          if(g_fr[i].paylen >= 2 && p[0] == 0x43){
              if(p[1] == 0x00) p_hdr++; else if(p[1] == 0x1f) p_emb++; else if(p[1] == HW_OP_HEADER) p_hdrk++;
          }
      }
      printf("  4 superframes, PLAIN: PI hdr=%d emb=%d header=%d\n", p_hdr, p_emb, p_hdrk);
      ok("a plain call schedules NO PI", p_hdr == 0 && p_emb == 0);
      /* mid-call a plain call schedules nothing at all — the LC header goes at call start only, because three bursts per
       * superframe measured as relay contention. */
      ok("and schedules no mid-call LC header either", p_hdrk == 0);
    }

    /* ---- the drain's three-way contract, and the full-ring guard ---- */
    { hw_burst_clear(); g_hw_burst_drops = 0; g_hpicap_n = 0; g_fr_n = 0;
      ok("empty ring reports 0 (so the legacy pump may run)", hw_sched_drain_one() == 0);
      hw_burst_push(HW_OP_VOICE);
      g_fake_cyc += 60u * CYCLES_PER_MS;
      ok("a queued burst reports 1", hw_sched_drain_one() == 1);
      hw_burst_push(HW_OP_VOICE);
      ok("spacing reports -1, NOT 0 (the legacy pump must not fire on it)", hw_sched_drain_one() == -1);
      /* fill past the ring: the stock firmware drops the newest and keeps what is pending */
      hw_burst_clear(); g_hw_burst_drops = 0;
      for(int k = 0; k < HW_BURST_QSZ + 4; k++) hw_burst_push(HW_OP_VOICE);
      int depth = (g_hw_bq_tail - g_hw_bq_head + HW_BURST_QSZ) % HW_BURST_QSZ;
      printf("  ring guard: depth=%d of %d, drops=%u\n", depth, HW_BURST_QSZ, g_hw_burst_drops);
      ok("a full ring drops the NEWEST instead of overwriting the pending one",
         depth == HW_BURST_QSZ - 1 && g_hw_burst_drops == 5);
      collect();
    }

    /* ---- the terminator, sent and heard, in one test ----
     * The burst is built by the shipped sender (hw_burst_build) and fed to the shipped receiver (lc77_note). That is the
     * point: sct.inc.c must spell the op as a literal 0x02 because tx_sched.inc.c is included after it, so nothing in the
     * compiler ties the two ends together. Here they meet at runtime — rename HW_OP_TERM's value and this fails, whichever
     * side moved. */
    { uint8_t f[16];
      lc77_census_reset(); g_sh_term_n = 0; g_sh_sync_n = 0; g_sh_owed_n = 0; g_sh_cstart_n = 0;

      int n = hw_burst_build(HW_OP_TERM, f);
      printf("  terminator burst:");
      for(int k = 0; k < n; k++) printf(" %02x", f[k]);
      printf("\n");
      ok("the sender builds a 12-byte 0x43 burst", n == 12 && f[0] == 0x43 && f[2] == 0x09);
      lc77_note(f, n);
      ok("the receiver calls the end-of-over hook on the burst the sender built", g_sh_term_n == 1);
      ok("radio_term_seen() reports it (the census reads THIS counter, not a second one)",
         radio_term_seen() == 1);

      /* the other two kinds share the frame shape and must NOT end the call */
      n = hw_burst_build(HW_OP_HEADER, f); lc77_note(f, n);
      n = hw_burst_build(HW_OP_VOICE,  f); lc77_note(f, n);
      ok("the filler and voice-header kinds do NOT end the call", g_sh_term_n == 1);
      /* a call start reaches the owed-crypto-arm hook: both case-1 voice-LC bursts (0x01 repeat, 0x11 header — one predicate,
       * aesfh_lc_is_voice_header) and a PI header (case 0); the terminator (case 2) and a data header do not */
      ok("#445 the two voice-LC bursts reach the owed-crypto-arm hook, the terminator does not", g_sh_owed_n == 2);
      /* #200: a call's START is only the header (0x01) and, below, the PI. On receive 0x11 is a running call's embedded LC
       * (timeline `L01 L00 D L11`): a faded call's return delivers it, and taking it for a start undid the return 3 of 3 */
      ok("#200 only the voice LC header reaches the burst-FH call-start hook: not the embedded LC 0x11, not the terminator",
         g_sh_cstart_n == 1);

      /* a burst lc77_note rejects outright must not reach the hook either */
      { uint8_t bad[12]; for(int k = 0; k < 12; k++) bad[k] = f[k]; bad[0] = 0x44;
        lc77_note(bad, 12); }
      ok("a rejected burst never reaches the hook", g_sh_term_n == 1 && g_lc77_rej == 1);
      ok("#200 nor the call-start hook", g_sh_cstart_n == 1);
      /* every accepted LC burst is the RX service's carrier evidence (the terminator, the filler, the voice header: 3), a
       * rejected one is not; and SLOT_FOUND (0x7f) through the inbound router is, once per frame */
      ok("#439 each accepted LC burst reaches the carrier-evidence hook, a rejected one does not", g_sh_sync_n == 3);
      { const uint8_t sf[2] = {0x7Fu, 0x00u}; sct_inbound_ctrl(0x30, sf, 2); }
      ok("#439 SLOT_FOUND through the inbound router reaches the carrier-evidence hook", g_sh_sync_n == 4);
      /* (after the carrier-evidence counts: these are accepted LC bursts too) */
      { uint8_t pi[12]; for(int k = 0; k < 12; k++) pi[k] = f[k]; pi[1] = 0x00u; lc77_note(pi, 12); }
      ok("#445 a PI header (case 0) reaches the owed-crypto-arm hook", g_sh_owed_n == 3);
      ok("#200 and the call-start hook", g_sh_cstart_n == 2);
      { uint8_t dh[12]; for(int k = 0; k < 12; k++) dh[k] = f[k]; dh[1] = 0x06u; lc77_note(dh, 12); }
      ok("#445 a data header (case 6) does not", g_sh_owed_n == 3);
      ok("#200 nor does it start a call", g_sh_cstart_n == 2);
      printf("  lc77 census after: seen=%u ok=%u rej=%u term=%u\n",
             g_lc77_seen, g_lc77_ok, g_lc77_rej, g_sh_term_n);
      collect();
    }

    /* the dead-SCT detector, driven through the real inbound chokepoint (sct_inbound_ctrl). The measured death: an
     * unsolicited `17 01` every 24 ms. Benign 17-00 / 17-0a must not count; one or two 17-01 are data; SCT_DEAD_N latches
     * g_sct_dead and raises E_SCT_DEAD exactly once. */
    {
        printf("\n#205 dead-SCT detector:\n");
        g_sct_unsol_rst = 0; g_sct_dead = 0; g_host_nfault = 0; g_host_last_fault = 0; g_host_ndead = 0;
        const uint8_t ok0[2] = {0x17, 0x00}, snd[2] = {0x17, 0x0a}, rst[2] = {0x17, 0x01};
        sct_inbound_ctrl(0x20, ok0, 2); sct_inbound_ctrl(0x20, snd, 2);
        ok("17-00 / 17-0a are not restarts", g_sct_unsol_rst == 0 && !g_sct_dead);
        for(unsigned i = 1; i < SCT_DEAD_N; i++) sct_inbound_ctrl(0x20, rst, 2);
        ok("fewer than SCT_DEAD_N unsolicited 17-01: counted, NOT dead", g_sct_unsol_rst == SCT_DEAD_N - 1u && !g_sct_dead && g_host_ndead == 0);
        sct_inbound_ctrl(0x20, rst, 2);
        ok("SCT_DEAD_N-th 17-01 latches dead and raises E_SCT_DEAD", g_sct_dead && g_host_last_fault == E_SCT_DEAD && g_host_ndead == 1);
        for(int i = 0; i < 20; i++) sct_inbound_ctrl(0x20, rst, 2);
        ok("the loop keeps going: E_SCT_DEAD raised ONCE, not per frame", g_host_ndead == 1);
        /* Not checked here: sct_answers() short-circuiting on g_sct_dead. On the host sct_query gets no reply, so
         * sct_answers() is 0 either way — such a check passes with the short-circuit deleted. check_sct_loaded_latch.py pins
         * it textually instead. */
        g_sct_unsol_rst = 0; g_sct_dead = 0;
    }
    {
        /* a NEW_EVENT lifted by any reader reaches the event route with its code: a carrier-lost 0x0d read by sct_send's
         * pre-send drain (0.07 ms after a re-inject request) must not be counted and dropped, or the call never ends. Fed
         * through the real router, as that drain does. */
        printf("\n#289 NEW_EVENT routed from any reader:\n");
        unsigned n0 = g_sh_ev_n;
        const uint8_t ev0d[2] = {0x1b, 0x0d}, ev0c[2] = {0x1b, 0x0c};
        sct_inbound_ctrl(0x30, ev0d, 2);
        ok("a 0x0d through sct_inbound_ctrl reaches cd_new_event with its code", g_sh_ev_n == n0 + 1u && g_sh_ev_code == 0x0d);
        sct_inbound_ctrl(0x20, ev0c, 2);
        ok("whatever the packet TYPE (0x20 here): 0x0c arrives too", g_sh_ev_n == n0 + 2u && g_sh_ev_code == 0x0c);
        const uint8_t notev[2] = {0x27, 0x0d};
        sct_inbound_ctrl(0x30, notev, 2);
        ok("a different field (0x27 CALL_MATCH) is NOT an event", g_sh_ev_n == n0 + 2u);
    }
    {
        printf("\n#247 field 0x17 classified as STOCK does (TYPE 0x40 = our reply; any other TYPE = SCT self-report):\n");
        ok("40/17-00 is an accepted ACK", sct_17_classify(0x40, 0x00) == S17_ACK_OK);
        ok("40/17-06 is a REJECTION of our command (unchanged)", sct_17_classify(0x40, 0x06) == S17_ACK_NAK);
        ok("40/17-01 and 40/17-0a are benign replies", sct_17_classify(0x40, 0x01) == S17_ACK_INFO && sct_17_classify(0x40, 0x0a) == S17_ACK_INFO);
        ok("★ 05/17-06 (today's natural deaths) is a SELF-REPORT -> soft re-arm", sct_17_classify(0x05, 0x06) == S17_RPT_REARM);
        ok("★ 00/17-06 likewise", sct_17_classify(0x00, 0x06) == S17_RPT_REARM);
        ok("★ 01/0C/0D/0E reported -> full reload", sct_17_classify(0x20, 0x01) == S17_RPT_RELOAD && sct_17_classify(0x05, 0x0c) == S17_RPT_RELOAD
                                                    && sct_17_classify(0x05, 0x0d) == S17_RPT_RELOAD && sct_17_classify(0x00, 0x0e) == S17_RPT_RELOAD);
        ok("other reported codes are informational", sct_17_classify(0x05, 0x0f) == S17_RPT_INFO && sct_17_classify(0x05, 0x0a) == S17_RPT_INFO);
        g_sct_rpt_reload = g_sct_rpt_rearm = 0; g_sct_dead = 0; g_sct_unsol_rst = 0; g_host_nfault = 0;
        const uint8_t e06[2] = {0x17, 0x06}, e0c[2] = {0x17, 0x0c};
        sct_inbound_ctrl(0x05, e06, 2);
        ok("a reported 06 RAISES the re-arm request and is recorded", g_sct_rpt_rearm == 1 && !g_sct_rpt_reload && g_host_nfault == 1);
        sct_inbound_ctrl(0x40, e06, 2);
        ok("a 40/17-06 raises NO request (it answers our command)", !g_sct_rpt_reload && g_host_nfault == 2);
        sct_inbound_ctrl(0x05, e0c, 2);
        ok("a reported 0C RAISES the reload request, recorded as E-0202 B4", g_sct_rpt_reload == 1 && g_host_last_fault == 0x0202u && g_host_last_a == 0xB4u);
        g_sct_unsol_rst = 0; const uint8_t r01[2] = {0x17, 0x01};
        sct_inbound_ctrl(0x40, r01, 2);
        ok("a 40/17-01 still counts toward the #205 dead latch (no input lost)", g_sct_unsol_rst == 1);
        const uint8_t r0f[2] = {0x17, 0x0f};
        g_sct_realign_due = 0; sct_inbound_ctrl(0x40, r0f, 2);
        ok("#204 a 0x0F in a REPLY (40) still arms the odd-byte realign", g_sct_realign_due == 1u);
        g_sct_realign_due = 0; sct_inbound_ctrl(0x05, r0f, 2);
        ok("#204 a 0x0F in a SELF-REPORT (05) still arms it too", g_sct_realign_due == 1u);
        g_sct_realign_due = 0;
        g_sct_rpt_reload = g_sct_rpt_rearm = 0; g_sct_dead = 0; g_sct_unsol_rst = 0;
    }
    /* ---- the one inbound route (sct_route_frame) ---- */
    printf("\n  #337 the one inbound route:\n");
    {
        cdstash_reset(); uint32_t oth0 = g_ctl_other, r430 = g_sct_rdy43; uint16_t tr0 = g_cdstash_ovf;   /* one counter for too-big and stash-full */
        uint8_t dlv[2+27]; dlv[0] = 0x01; dlv[1] = 27; for(int i = 0; i < 27; i++) dlv[2+i] = (uint8_t)i;
        sct_route_frame(0x00, dlv, (int)sizeof dlv);
        ok("a CHAN_D delivery is parked", g_cdstash_n == 1 && g_cdstash_p0[0] == 27);
        ok("...and does NOT also land in ctl-other (S7)", g_ctl_other == oth0);
        uint8_t req[2+3] = { 0x01, 0x05, 0xaa, 0xbb, 0xcc };   /* a REQUEST: payload[0] is a marker, not a count */
        sct_route_frame(0x00, req, (int)sizeof req);
        ok("a CHAN_D request is parked, not dropped as trunc (S2)", g_cdstash_n == 2 && g_cdstash_ovf == tr0
           && g_cdstash_p0[1] == 0x05 && g_cdstash_len[1] == 3);
        uint8_t shortd[2+4] = { 0x01, 0x24, 1, 2, 3, 4 };       /* a DELIVERY claiming 36 with 4 present */
        sct_route_frame(0x00, shortd, (int)sizeof shortd);
        ok("a short delivery is still counted (stash-ovf)", g_cdstash_ovf == tr0 + 1 && g_cdstash_n == 2);
        /* the other half of the merged counter: a record arriving with the stash full is counted, not parked */
        for(int i = g_cdstash_n; i < CDSTASH_N; i++) sct_route_frame(0x00, req, (int)sizeof req);
        ok("#61 the stash fills to its size", g_cdstash_n == CDSTASH_N && g_cdstash_ovf == tr0 + 1);
        sct_route_frame(0x00, req, (int)sizeof req);
        ok("#61 a record past a full stash is counted (stash-ovf), not parked", g_cdstash_n == CDSTASH_N && g_cdstash_ovf == tr0 + 2);
        cdstash_reset(); sct_route_frame(0x00, dlv, (int)sizeof dlv); sct_route_frame(0x00, req, (int)sizeof req);   /* back to 2 parked */
        uint8_t tick[1] = { 0x43 };
        sct_route_frame(0x20, tick, 1);
        ok("the 20 43 slot tick counts ready-for-next", g_sct_rdy43 == r430 + 1);
        /* the stock reply parser sets ready-for-next for TYPE 0x20 only: the SCT refusing a terminator (05 43 05) is not it
         * taking one — counted apart, never as ready */
        uint32_t oth43 = g_sct_in43_other;
        uint8_t refuse[2] = { 0x43, 0x05 };
        sct_route_frame(0x05, refuse, 2);
        ok("#361 S1 a 05 43 05 refusal is NOT ready-for-next", g_sct_rdy43 == r430 + 1);
        ok("#361 S1 ...it is counted as other-TYPE 0x43", g_sct_in43_other == oth43 + 1);
        sct_route_frame(0x40, tick, 1);
        ok("#361 S1 nor is any other TYPE (40 43)", g_sct_rdy43 == r430 + 1 && g_sct_in43_other == oth43 + 2);
        /* the stock TX-exit trigger: 17 0a in a non-0x40 frame = the SCT reporting the message complete; a 0x40 17 0a is its
         * benign reply to one of our commands and must not end the un-key's wait */
        uint32_t dn0 = g_sct_txdone;
        uint8_t done[2] = { 0x17, 0x0a };
        sct_route_frame(0x40, done, 2);
        ok("#443 a 40 17 0a REPLY is not the message-complete report", g_sct_txdone == dn0);
        sct_route_frame(0x05, done, 2);
        ok("#443 a 05 17 0a SELF-REPORT is the message-complete report", g_sct_txdone == dn0 + 1);
        uint8_t other[2] = { 0x17, 0x00 };
        sct_route_frame(0x05, other, 2);
        ok("#443 ...and no other code is (05 17 00)", g_sct_txdone == dn0 + 1);
        /* a frame's head is at most LEN16 bytes: a LEN16=1 frame (20 43) has no payload[0] — reading one would take its pad,
         * and the pad read after it would be the next frame's 0x84 */
        ok("#361 S3 head bytes: LEN16 0 -> 0, 1 -> 1", hpi_body_head_n(0) == 0 && hpi_body_head_n(1) == 1);
        ok("#361 S3 head bytes: LEN16 2 -> 2, 29 -> 2", hpi_body_head_n(2) == 2 && hpi_body_head_n(29) == 2);
        uint8_t ev[2] = { 0x7Fu, 0x01 };
        sct_route_frame(0x00, ev, 2);
        ok("any other field reaches sct_inbound_ctrl", g_ctl_last == 0x7Fu);
        cdstash_reset();
    }

    printf("\n%s\n", fails ? "SCHEDHOST: SOME CHECKS FAILED" : "schedhost: all checks passed");
    return fails ? 1 : 0;
}

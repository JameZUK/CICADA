/* ctlseqhost — host self-check of the control counter (ctl_seq.inc.c, the real code; BKP registers and the clock stubbed).
 * What it proves: the counter is one monotonic sequence across a pairing (no walk-back under the new root when the counter
 * ran ahead of the clock); an exhausted counter restarts at pair_hold, an undo gives it back, and the BKP floor is not
 * lowered until the new key's save verified — so a power loss in between boots the old key still on its exhausted floor
 * (refused, never re-used). R-C3: -DCTLSEQ_FAULT_RESET_AT_CONFIRM (a reset placed at the confirm) must fail. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "control.h"
static uint32_t g_bkp[6], g_pmu, g_other;   /* two slots: DATA2-4 and DATA5-7 */
static volatile uint32_t *host_reg(uint32_t a)
{
    if (a >= 0x40006C0Cu && a <= 0x40006C20u) return &g_bkp[(a - 0x40006C0Cu) / 4u];
    if (a == 0x40007000u) return &g_pmu;
    return &g_other;
}
#define REG(a) (*host_reg(a))
#define PMU_CTL REG(0x40007000u)
static void rtc_clk_on(void){}
static uint32_t g_t = 1000u;
static uint32_t rtc_read(void){ return g_t; }
#include "ctl_seq.inc.c"

static int fails;
#define CK(c, ...) do { if (!(c)) { fails++; printf("FAIL: " __VA_ARGS__); printf("\n"); } } while (0)
static void reboot(void){ g_ctl_seq = 0u; g_ctl_seq_loaded = 0u; g_ctl_seq_hold = 0u; g_ctl_seq_prev = 0u; }

/* a counter AHEAD of the clock (a time-sync step back) stays monotonic through pending -> confirm */
static void t_live_counter_monotonic(void)
{
    memset(g_bkp, 0, sizeof g_bkp); reboot(); g_t = 1000u;
    uint32_t last = 0u;
    for (int i = 0; i < 5; i++) last = ctl_next_seq();          /* 2000, 2001, ... */
    g_t = 900u;                                                /* stepped back 100 s */
    ctl_seq_key_pending();                                     /* pair_hold: the new root goes into use */
    uint32_t pend[6]; for (int i = 0; i < 6; i++) pend[i] = ctl_next_seq();   /* the handover under the new root */
    ctl_seq_key_decided(1, 1);                                 /* CONFIRM, key saved */
    uint32_t after[6]; for (int i = 0; i < 6; i++) after[i] = ctl_next_seq();
    int mono = pend[0] > last;
    for (int i = 1; i < 6; i++) mono &= pend[i] > pend[i - 1];
    mono &= after[0] > pend[5];
    for (int i = 1; i < 6; i++) mono &= after[i] > after[i - 1];
    CK(mono, "★ K4-1 the counter walked back under the new root (last %u, pending %u..%u, after confirm %u..)",
       last, pend[0], pend[5], after[0]);
    CK(ctl_seq_floor_read() == after[5], "the floor (%u) is not the last counter (%u)", ctl_seq_floor_read(), after[5]);
}

/* an EXHAUSTED counter restarts for the new key; the floor holds until the save verified; an undo gives it back */
static void t_exhausted(void)
{
    memset(g_bkp, 0, sizeof g_bkp); reboot(); g_t = 1000u;
    g_ctl_seq = 0xFFFFFFFFu; g_ctl_seq_loaded = 1u; ctl_seq_floor_write(0xFFFFFFFFu);
    CK(ctl_seq_exhausted(), "setup: not exhausted");
    ctl_seq_key_pending();
    CK(!ctl_seq_exhausted(), "★ K4-1 an exhausted counter did not restart for the new root");
    uint32_t c = ctl_next_seq();
    CK(c == 2000u, "restart did not mint from the clock (%u)", c);
    CK(ctl_seq_floor_read() == 0xFFFFFFFFu, "★ K4-1 the floor dropped (%u) before the new key was saved", ctl_seq_floor_read());
    /* power loss here: the OLD key boots, and must still be exhausted (refused), never re-minting its blocks */
    { uint32_t s = g_ctl_seq; uint8_t h = g_ctl_seq_hold; reboot();
      CK(ctl_seq_exhausted(), "★ K4-1 after a power loss mid-pairing the OLD key boots below its high-water");
      g_ctl_seq = s; g_ctl_seq_hold = h; g_ctl_seq_loaded = 1u; g_ctl_seq_prev = 0xFFFFFFFFu; }
    ctl_seq_key_decided(0, 0);                                  /* UNDO */
    CK(ctl_seq_exhausted(), "★ K4-1 an undo kept the restarted counter for the OLD key (%u)", g_ctl_seq);
    /* again, confirmed but the key save FAILED: the old key is what boots, so the floor must keep holding */
    ctl_seq_key_pending(); (void)ctl_next_seq(); ctl_seq_key_decided(1, 0);
    (void)ctl_next_seq();
    CK(ctl_seq_floor_read() == 0xFFFFFFFFu, "★ K4-1 a confirm whose key save FAILED lowered the floor (%u)", ctl_seq_floor_read());
    /* and a confirm that saved: the floor follows the new key from here */
    reboot(); g_ctl_seq = 0xFFFFFFFFu; g_ctl_seq_loaded = 1u; ctl_seq_floor_write(0xFFFFFFFFu);
    ctl_seq_key_pending(); uint32_t c2 = ctl_next_seq(); ctl_seq_key_decided(1, 1);
    CK(ctl_seq_floor_read() == c2, "a saved confirm did not land the new floor (%u vs %u)", ctl_seq_floor_read(), c2);
    uint32_t c3 = ctl_next_seq();
    CK(c3 > c2 && ctl_seq_floor_read() == c3, "after a saved confirm the floor does not follow (%u %u)", c3, ctl_seq_floor_read());
}

/* the hold ends with the key it was for */
static void t_hold_follows_key(void)
{
    /* pending restart, then `hop seed stored` (the exhausted key back) — it must come back refused, not at 0 */
    reboot(); g_ctl_seq = 0xFFFFFFFFu; g_ctl_seq_loaded = 1u; ctl_seq_floor_write(0xFFFFFFFFu);
    ctl_seq_key_pending(); (void)ctl_next_seq();
    ctl_seq_key_replaced();
    CK(ctl_seq_exhausted(), "★ K5-1 the replaced (exhausted) key kept the restarted counter (%u): its blocks again", g_ctl_seq);
    CK(!g_ctl_seq_hold, "★ K5-1 the hold outlived the key it was for");
    /* no hold: a replacement changes nothing */
    reboot(); g_ctl_seq = 41u; g_ctl_seq_loaded = 1u; ctl_seq_floor_write(41u);
    ctl_seq_key_replaced();
    CK(g_ctl_seq == 41u, "a key replacement with no pending restart moved the counter (%u)", g_ctl_seq);
    /* confirm whose save failed, then a later verified save of that key — the floor lands */
    reboot(); g_ctl_seq = 0xFFFFFFFFu; g_ctl_seq_loaded = 1u; ctl_seq_floor_write(0xFFFFFFFFu);
    ctl_seq_key_pending(); uint32_t c = ctl_next_seq(); ctl_seq_key_decided(1, 0);
    ctl_seq_key_saved();
    CK(!g_ctl_seq_hold && ctl_seq_floor_read() == c, "★ K5-3 a later verified key save did not land the floor (%u vs %u)",
       ctl_seq_floor_read(), c);
    reboot();
    CK(!ctl_seq_exhausted(), "★ K5-3 after the key saved, the next boot refuses everything (exhausted floor kept)");
}

/* a reset that tears a floor write (slot invalidated, not yet re-checked) must not read back as "no floor": the other slot
 * still holds the previous counter, and the next boot mints above it */
static void t_torn(void)
{
    memset(g_bkp, 0, sizeof g_bkp); reboot(); g_t = 1000u;
    uint32_t c = 0u;
    for (int i = 0; i < 4; i++) c = ctl_next_seq();          /* 2000..2003, alternating slots */
    /* the reset lands inside the NEXT write: its slot's check word was zeroed first */
    uint32_t *ck = (g_ctl_seq_slot == 0u) ? &g_bkp[2] : &g_bkp[5];
    *ck = 0u;
    reboot(); g_t = 10u;                                      /* the clock fell far behind (a step back) */
    uint32_t n = ctl_next_seq();
    CK(n >= c, "★ #337 K6-3 a torn floor write read as NO floor: after %u the next boot minted %u (a counter reused)", c, n);
    /* a deliberate lowering (a new key's restarted counter) still lands — both slots */
    ctl_seq_floor_set(5u); reboot();
    CK(ctl_seq_floor_read() == 5u, "★ #337 K6-3 a deliberate floor lowering did not land in both slots (%u)", ctl_seq_floor_read());
}

/* a clock read past 2^31 s must not exhaust the counter (and its BKP floor) for good */
static void t_wild_clock(void)
{
    memset(g_bkp, 0, sizeof g_bkp); reboot(); g_t = 1000u;
    uint32_t a = ctl_next_seq();
    g_t = 0x90000000u;                                        /* a corrupt RTC / a bad step */
    uint32_t b = ctl_next_seq();
    CK(b == a + 1u && !ctl_seq_exhausted(), "★ K7-2 a wild clock exhausted the counter (%u -> %u)", a, b);
    g_t = 1000u; reboot();
    CK(!ctl_seq_exhausted(), "★ K7-2 the next boot came up exhausted (floor %u)", ctl_seq_floor_read());
}

int main(void)
{
    t_live_counter_monotonic();
    t_exhausted();
    t_hold_follows_key();
    t_torn();
    t_wild_clock();
    printf("ctlseqhost: %s (%d failure%s)\n", fails ? "FAIL" : "PASS", fails, fails == 1 ? "" : "s");
    return fails ? 1 : 0;
}

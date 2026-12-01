/* keyfunchost.c — host test of keyfunc.h (the side keys' Key Func): the option lists, the stock firmware's codes and
 * defaults, and the press-timing state machine against the stock rules. Mutants in the Makefile (KEYFUNC_MUTS) must fail it. */
#include <stdio.h>
#include <stdlib.h>
#ifndef KEYFUNC_SRC
#define KEYFUNC_SRC "keyfunc.h"
#endif
#include KEYFUNC_SRC

static int g_fail = 0;
#define CHECK(c, msg) do{ if(!(c)){ printf("FAIL: %s (line %d)\n", msg, __LINE__); g_fail = 1; } }while(0)

static void t_lists(void){
    for(int k = 0; k < KFK__N; k++){
        for(int slot = 0; slot < 2; slot++){
            uint8_t n = kf_nopt(k, slot);
            CHECK(n >= 9u, "every list offers the design's functions");
            CHECK(kf_fn(k, slot, 0) == KF_OFF, "index 0 is Off in every list");
            CHECK(kf_fn(k, slot, n) == KF_OFF, "an out-of-range index reads Off");
            for(uint32_t i = 0; i < n; i++){
                uint8_t f = kf_fn(k, slot, i);
                if(slot) CHECK(!kf_momentary(f), "no momentary function on a Long row (stock hides them)");
                if(f == KF_TBST) CHECK(kf_key_direct(k) && !slot, "TBST only on a direct key's Short row");
            }
        }
    }
    int tbst = 0, mon = 0;
    for(uint32_t i = 0; i < kf_nopt(KFK_PF1, 0); i++){ tbst |= kf_fn(KFK_PF1, 0, i) == KF_TBST; mon |= kf_fn(KFK_PF1, 0, i) == KF_MONITOR; }
    CHECK(tbst && mon, "PF1 Short offers TBST Send and Monitor");
    mon = 0; for(uint32_t i = 0; i < kf_nopt(KFK_P1, 0); i++) mon |= kf_fn(KFK_P1, 0, i) == KF_MONITOR;
    CHECK(mon, "P1 Short offers Monitor");
}
static void t_stock(void){
    CHECK(KF_STOCK_CODE[KF_OFF] == 0x00 && KF_STOCK_CODE[KF_VOLT] == 0x01 && KF_STOCK_CODE[KF_TXPWR] == 0x02, "stock codes 0/1/2");
    CHECK(KF_STOCK_CODE[KF_CHTYPE] == 0x22 && KF_STOCK_CODE[KF_ENC] == 0x05 && KF_STOCK_CODE[KF_MONITOR] == 0x12, "stock codes 22/05/12");
    CHECK(KF_STOCK_CODE[KF_FMRADIO] == 0x0b && KF_STOCK_CODE[KF_TBST] == 0x2e && KF_STOCK_CODE[KF_SQL] == 0x38, "stock codes 0b/2e/38");
    CHECK(kf_momentary(KF_MONITOR) && kf_momentary(KF_TBST) && !kf_momentary(KF_VOLT), "momentary = Monitor, TBST (as stock's key handler)");
    CHECK(kf_fn(KFK_PF1, 0, kf_default(KFK_PF1, 0)) == KF_VOLT, "PF1 Short default = Volt (stock)");
    CHECK(kf_fn(KFK_PF2, 0, kf_default(KFK_PF2, 0)) == KF_MONITOR, "PF2 Short default = Monitor (stock)");
    for(int k = KFK_TOP; k < KFK__N; k++) CHECK(kf_fn(k, 0, kf_default(k, 0)) == KF_OFF, "TOP/P1/P2 Short default Off (stated deviation)");
    for(int k = 0; k < KFK__N; k++) CHECK(kf_fn(k, 1, kf_default(k, 1)) == KF_OFF && kf_default(k, 1) < kf_nopt(k, 1), "every Long default Off");
    for(int k = 0; k < KFK__N; k++) for(int sl = 0; sl < 2; sl++)
        CHECK(g_kf_idx[k][sl] == kf_default(k, sl), "the boot store g_kf_idx = stock's defaults (kf_default)");
    CHECK(kf_bound(KFK_PF1, 0) == KF_VOLT && kf_bound(KFK_PF2, 0) == KF_MONITOR, "kf_bound reads the store through the list");
}
/* drive a press of `ms`, sampling every 10 ms (km_poll's rate); return the events in order as a bitmask sequence */
static int run(uint32_t t0, uint32_t ms, uint8_t fs, uint8_t fl, int *ev, int max){
    kf_state s = {0}; int n = 0; uint32_t t = t0;
    int e = kf_step(&s, 1, t, fs, fl); if(e && n < max) ev[n++] = e;
    for(uint32_t d = 10; d <= ms; d += 10){ t = t0 + d; e = kf_step(&s, 1, t, fs, fl); if(e && n < max) ev[n++] = e; }
    t = t0 + ms + 10u; e = kf_step(&s, 0, t, fs, fl); if(e && n < max) ev[n++] = e;
    e = kf_step(&s, 0, t + 10u, fs, fl); if(e && n < max) ev[n++] = e;   /* idle after: nothing more */
    return n;
}
static void t_timing(void){
    int ev[8], n;
    n = run(1000, 150, KF_VOLT, KF_TXPWR, ev, 8);
    CHECK(n == 1 && ev[0] == KF_EV_SHORT, "a tap fires the SHORT, on release");
    n = run(1000, 1980, KF_VOLT, KF_TXPWR, ev, 8);
    CHECK(n == 1 && ev[0] == KF_EV_SHORT, "1.98 s is still a short press");
    n = run(1000, 2500, KF_VOLT, KF_TXPWR, ev, 8);
    CHECK(n == 1 && ev[0] == KF_EV_LONG, "a 2 s hold fires the LONG once, and the release does nothing");
    n = run(1000, 6000, KF_VOLT, KF_TXPWR, ev, 8);
    CHECK(n == 1 && ev[0] == KF_EV_LONG, "holding past 2 s fires the long ONCE");
    n = run(1000, 2500, KF_VOLT, KF_OFF, ev, 8);
    CHECK(n == 0, "Long = Off: a 2 s hold still suppresses the short (stock)");
    n = run(1000, 3000, KF_MONITOR, KF_TXPWR, ev, 8);
    CHECK(n == 2 && ev[0] == KF_EV_MOM_DOWN && ev[1] == KF_EV_MOM_UP, "momentary: down on press, up on release, never a long");
    n = run(0xFFFFFF00u, 2500, KF_VOLT, KF_TXPWR, ev, 8);
    CHECK(n == 1 && ev[0] == KF_EV_LONG, "the long timer survives the ms counter wrapping");
}
int main(void){
    t_lists(); t_stock(); t_timing();
    if(g_fail){ printf("keyfunchost: FAIL\n"); return 1; }
    printf("keyfunchost: OK\n"); return 0;
}

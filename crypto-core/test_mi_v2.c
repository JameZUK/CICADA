/* test_mi_v2.c — the v2 MI codec KAT (host; v2 is retired from the voice path, mi.c keeps it).
 * Validates the triple-SFC beacon + multiplexed nonce:
 *  1) round-trip (no errors): beacon recovers SFC exactly; nonce superframes reassemble nonce+slot exactly.
 *  2) recover rate at the measured byte-8 error distribution (must be ~97%, >> v1's ~79%).
 *  3) falselock on garbage (misaligned window) must be ~0% (the 18-position alignment search stays clean).
 *  4) wrong-SFC must-mute: a decoded beacon SFC that differs from the true one must be rare (mis-lock ~0%).
 * Build: gcc -I. golay24.c mi.c test_mi_v2.c -o test_mi_v2 && ./test_mi_v2
 */
#include <stdio.h>
#include <stdint.h>
#include "mi.h"

static int fails = 0;
static void ok(const char *what, int cond){ printf("  %-56s %s\n", what, cond?"ok":"FAIL"); if(!cond) fails++; }

static uint32_t rng = 0x1234567u;
static uint32_t rnd(void){ rng = rng*1664525u + 1013904223u; return rng; }
static const int BW[7]={1,7,9,13,43,30,3}, BLO[7]={0,1,2,3,4,6,10}, BHI[7]={0,1,2,3,5,9,15};
static int draw_d(void){ int tot=0; for(int i=0;i<7;i++) tot+=BW[i]; int r=rnd()%tot,c=0,i=0;
    for(i=0;i<7;i++){ c+=BW[i]; if(r<c) break; } return BLO[i]+(BHI[i]>BLO[i]?(int)(rnd()%(BHI[i]-BLO[i]+1)):0); }
static void flip(uint8_t nib[18], int d){ for(int e=0;e<d;e++){ int k=rnd()%72; nib[k/4]^=(uint8_t)(1u<<(3-(k%4))); } }

int main(void){
    printf("=== Build A v2 MI codec (triple-SFC beacon + multiplexed nonce) ===\n\n");

    /* 1) round-trip, no errors */
    {
        int beacon_ok=1, nonce_ok=1;
        for(uint32_t t=0;t<20000;t++){
            uint16_t sfc = rnd()&0xfff; uint32_t nonce = rnd(); uint64_t slot = rnd();
            uint8_t nib[18]; aesfh_mi_encode2(sfc, nonce, slot, nib);
            aesfh_mi2_word w; int r = aesfh_mi_decode2(nib, &w);
            if(sfc & 1){ /* nonce superframe: g0=sfc, chunk carries the nonce slice */
                if(r!=0 || w.beacon || w.sfc!=sfc || !w.chunk_ok) nonce_ok=0;
            } else {      /* beacon: SFC recovered, even */
                if(r!=0 || !w.beacon || w.sfc!=sfc) beacon_ok=0;
            }
        }
        ok("round-trip: beacon (even sfc) recovers SFC exactly", beacon_ok);
        ok("round-trip: nonce superframe decodes with chunk", nonce_ok);
    }

    /* 1b) nonce fully reassembles from two consecutive odd superframes (rot0 + rot1) */
    {
        int good=1;
        for(int t=0;t<5000;t++){
            uint32_t nonce = rnd(); uint8_t slot_lo = (uint8_t)rnd();
            uint64_t slot = (rnd() & ~0xffull) | slot_lo;   /* arbitrary hi, known lo */
            aesfh_mi_rx rx; aesfh_mi_rx_init(&rx);
            for(uint16_t sfc=1; sfc<=3; sfc+=2){            /* sfc=1 (rot0), sfc=3 (rot1) */
                uint8_t nib[18]; aesfh_mi_encode2(sfc, nonce, slot, nib);
                aesfh_mi2_word w; aesfh_mi_decode2(nib, &w); aesfh_mi_rx_feed2(&rx, &w);
            }
            if(!rx.acquired || rx.nonce!=nonce || rx.slot_lo!=slot_lo) good=0;
        }
        ok("nonce+slot_lo reassemble exactly from rot0+rot1", good);
    }

    /* 2) recover rate at the measured BER (beacons only — that's what acquisition uses) */
    {
        int M=100000, rec=0, wrong=0;
        for(int t=0;t<M;t++){
            uint16_t sfc = (rnd()&0xffe);            /* EVEN sfc = beacon */
            uint8_t nib[18]; aesfh_mi_encode2(sfc, rnd(), rnd(), nib); flip(nib, draw_d());
            aesfh_mi2_word w;
            if(aesfh_mi_decode2(nib,&w)==0 && w.beacon){ if(w.sfc==sfc) rec++; else wrong++; }
        }
        double rp = 100.0*rec/M, wp = 100.0*wrong/M;
        printf("  beacon recover=%.1f%%  wrong-sfc(mis-lock)=%.2f%%\n", rp, wp);
        ok("beacon recover >= 92% (vs v1 ~79%)", rp >= 92.0);
        ok("beacon mis-lock (wrong sfc) <= 0.1%", wp <= 0.1);
    }

    /* 3) falselock on garbage — a misaligned window must almost never pass the beacon test */
    {
        int M=100000, fl=0;
        for(int t=0;t<M;t++){ uint8_t nib[18]; for(int i=0;i<18;i++) nib[i]=(uint8_t)(rnd()&0xf);
            aesfh_mi2_word w; if(aesfh_mi_decode2(nib,&w)==0 && w.beacon) fl++; }
        double fp = 100.0*fl/M;
        printf("  garbage beacon-falselock=%.3f%%\n", fp);
        ok("garbage falselock (beacon) <= 0.1%", fp <= 0.1);
    }

    printf("\n%s\n", fails? "SOME TESTS FAILED" : "all v2 MI codec tests passed");
    return fails ? 1 : 0;
}

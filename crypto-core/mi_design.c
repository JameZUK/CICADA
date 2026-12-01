/* mi_design.c — a design experiment for the MI codec (host-only, not shipped).
 * Measures PHASE-LOCK RATE of candidate MI codecs under the measured byte-8 error distribution, so the
 * coding design is picked by data. Metrics:
 *   recover = P(SFC decoded == true SFC) on an ALIGNED window (the head-of-call lock probability)
 *   falselock = P(a MISALIGNED/garbage window decodes to a plausible SFC) — must stay tiny (a wrong lock)
 * Designs:
 *   CUR : the v1 codec (SFC straddles g0|g1, decode needs all 3 codewords)     -> baseline
 *   D2  : SFC in g0 AND g1 (repeated), nonce slice in g2; SFC from ag/either    -> phase-robust + in-band nonce
 *   D3  : SFC in g0,g1,g2 (triple), majority-vote; nonce moves to the PI        -> max phase-robust
 * Build:  gcc -I. golay24.c mi_design.c -o mi_design && ./mi_design
 */
#include <stdio.h>
#include <stdint.h>
#include "golay24.h"

#define N 18
static uint32_t rng = 0xC0FFEE11u;
static uint32_t rnd(void){ rng = rng*1664525u + 1013904223u; return rng; }

/* bit-level interleave (AESFH default from mi.c): out bit k = codeword k%3, bit k/3 */
static void il(const uint32_t cw[3], uint8_t nib[N]){
    for(int i=0;i<N;i++) nib[i]=0;
    for(unsigned k=0;k<72;k++){ unsigned c=k%3,b=k/3; uint32_t v=(cw[c]>>(23-b))&1; nib[k/4]|=(uint8_t)(v<<(3-(k%4))); }
}
static void dil(const uint8_t nib[N], uint32_t cw[3]){
    cw[0]=cw[1]=cw[2]=0;
    for(unsigned k=0;k<72;k++){ unsigned c=k%3,b=k/3; uint32_t v=(nib[k/4]>>(3-(k%4)))&1; cw[c]|=v<<(23-b); }
}

/* ---- error model: draw d per the measured distribution, flip bits (random OR nibble-clustered) ---- */
/* buckets [0,1,2,3,4-5,6-9,10-15]  counts [1,7,9,13,43,30,3]  (ALIGNED part; d>=16 handled separately) */
static const int BW[7]={1,7,9,13,43,30,3};
static const int BLO[7]={0,1,2,3,4,6,10}, BHI[7]={0,1,2,3,5,9,15};
static int draw_d(void){
    int tot=0; for(int i=0;i<7;i++) tot+=BW[i];
    int r=rnd()%tot, c=0,i=0; for(i=0;i<7;i++){ c+=BW[i]; if(r<c) break; }
    return BLO[i] + (BHI[i]>BLO[i] ? (int)(rnd()%(BHI[i]-BLO[i]+1)) : 0);
}
static void flip_bits(uint8_t nib[N], int d, int clustered){
    if(!clustered){ for(int e=0;e<d;e++){ int k=rnd()%72; nib[k/4]^=(uint8_t)(1u<<(3-(k%4))); } }
    else { /* corrupt whole nibbles: ~d/2 nibbles fully flipped (transport unit is the nibble) */
        int nn=(d+1)/2; for(int e=0;e<nn;e++){ int i=rnd()%N; nib[i]^=(uint8_t)(rnd()&0xf); } }
}

/* ---- CUR: the v1 codec (SFC in [31:20] of a 36-bit word split g0|g1|g2) ---- */
static void cur_enc(uint16_t sfc, uint32_t nonce, uint8_t nib[N]){
    uint32_t pay = (sfc&1)?(((nonce>>20)&0xfff)<<8):(nonce&0xfffff);
    uint64_t w=((uint64_t)(1&0xf)<<32)|((uint64_t)(sfc&0xfff)<<20)|(pay&0xfffff);
    uint32_t cw[3]; cw[0]=golay24_encode((w>>24)&0xfff); cw[1]=golay24_encode((w>>12)&0xfff); cw[2]=golay24_encode(w&0xfff);
    il(cw,nib);
}
static int cur_dec(const uint8_t nib[N], uint16_t *sfc){
    uint32_t cw[3]; dil(nib,cw); uint16_t g[3];
    for(int k=0;k<3;k++){ if(golay24_decode(cw[k],&g[k])<0) return -1; }
    uint64_t w=((uint64_t)(g[0]&0xfff)<<24)|((uint64_t)(g[1]&0xfff)<<12)|(g[2]&0xfff);
    if(((w>>32)&0xf)!=1) return -1;
    *sfc=(uint16_t)((w>>20)&0xfff); return 0;
}

/* ---- D2: g0=SFC, g1=SFC, g2=nonce-slice; SFC from agreement or single decode ---- */
static void d2_enc(uint16_t sfc, uint32_t nonce, uint8_t nib[N]){
    uint32_t cw[3]; cw[0]=golay24_encode(sfc&0xfff); cw[1]=golay24_encode(sfc&0xfff);
    cw[2]=golay24_encode(((sfc&3)*0x111 ^ (nonce>>((sfc&3)*8)))&0xfff); il(cw,nib);
}
static int d2_dec(const uint8_t nib[N], uint16_t *sfc){
    uint32_t cw[3]; dil(nib,cw); uint16_t a,b; int ea=golay24_decode(cw[0],&a), eb=golay24_decode(cw[1],&b);
    if(ea>=0 && eb>=0 && a==b){ *sfc=a; return 0; }   /* STRICT: both decode AND agree */
    (void)ea;(void)eb; return -1;
}

/* ---- D3: g0=g1=g2=SFC; majority vote ---- */
static void d3_enc(uint16_t sfc, uint32_t nonce, uint8_t nib[N]){ (void)nonce;
    uint32_t cw[3]; for(int k=0;k<3;k++) cw[k]=golay24_encode(sfc&0xfff); il(cw,nib);
}
static int d3_dec(const uint8_t nib[N], uint16_t *sfc){
    uint32_t cw[3]; dil(nib,cw); uint16_t g[3]; int ok[3];
    for(int k=0;k<3;k++) ok[k]=(golay24_decode(cw[k],&g[k])>=0);
    /* STRICT majority: require >=2 decoded copies to AGREE (no single-decode fallback) */
    if(ok[0]&&ok[1]&&g[0]==g[1]){*sfc=g[0];return 0;}
    if(ok[0]&&ok[2]&&g[0]==g[2]){*sfc=g[0];return 0;}
    if(ok[1]&&ok[2]&&g[1]==g[2]){*sfc=g[1];return 0;}
    return -1;
}

typedef void(*enc_f)(uint16_t,uint32_t,uint8_t[N]); typedef int(*dec_f)(const uint8_t[N],uint16_t*);
static void run(const char*name, enc_f enc, dec_f dec, int clustered){
    const int M=200000; int rec=0, wrong=0, fl=0, fltot=0;
    for(int t=0;t<M;t++){
        uint16_t sfc=rnd()&0xfff; uint32_t nonce=rnd(); uint8_t nib[N];
        enc(sfc,nonce,nib); flip_bits(nib,draw_d(),clustered);
        uint16_t got; int r=dec(nib,&got);
        if(r==0){ if(got==sfc) rec++; else wrong++; }
    }
    /* false-lock: feed pure garbage (misaligned window), how often does it decode to a plausible SFC? */
    for(int t=0;t<M;t++){ uint8_t nib[N]; for(int i=0;i<N;i++) nib[i]=(uint8_t)(rnd()&0xf); uint16_t got; fltot++; if(dec(nib,&got)==0) fl++; }
    printf("  %-4s %s: recover=%.1f%%  MISLOCK(wrong-sfc)=%.2f%%  falselock(garbage)=%.2f%%\n",
        name, clustered?"[nibble-clustered]":"[random-bit]     ",
        100.0*rec/M, 100.0*wrong/M, 100.0*fl/fltot);
}
int main(void){
    printf("BUILD A design — phase-lock rate under the Gate-1a byte-8 error distribution [1,7,9,13,43,30,3]\n");
    printf("(recover = SFC decoded correctly on an aligned window = head-of-call lock probability)\n\n");
    for(int cl=0; cl<2; cl++){
        run("CUR", cur_enc, cur_dec, cl); run("D2 ", d2_enc, d2_dec, cl); run("D3 ", d3_enc, d3_dec, cl);
        printf("\n");
    }
    return 0;
}

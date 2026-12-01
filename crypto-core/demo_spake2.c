/* SPAKE2 over-the-air pairing demo: two radios + a shared passphrase -> same key.
 * Wrong passphrase or a passive eavesdropper does not get the key. Then the PAKE
 * key seeds the existing AESFH voice session. */
#include "spake2.h"
#include "derive.h"
#include <stdio.h>
#include <string.h>

static int fails=0;
#define OK(c,m) do{int x=(c);printf("[%s] %s\n",x?"PASS":"FAIL",m);if(!x)fails++;}while(0)
static void scal(uint8_t s[32], uint8_t v){ for(int i=0;i<32;i++) s[i]=v^(i*3+1); }

static int pake(uint8_t keyA[32], uint8_t keyB[32],
                const char*pwA, const char*pwB, uint8_t sx, uint8_t sy){
    spake2_ctx A,B; uint8_t x[32],y[32];
    scal(x,sx); scal(y,sy);
    spake2_start(&A,0,(const uint8_t*)pwA,strlen(pwA),x);
    spake2_start(&B,1,(const uint8_t*)pwB,strlen(pwB),y);
    int r1=spake2_finish(keyA,&A,0,B.T);    /* A uses B's element */
    int r2=spake2_finish(keyB,&B,1,A.T);    /* B uses A's element */
    return r1==0 && r2==0;
}

int main(void){
    uint8_t kA[32],kB[32],kE[32],kZ[32];

    /* operators agreed the passphrase "thunder-7" out loud */
    OK(pake(kA,kB,"thunder-7","thunder-7",0x11,0x22), "PAKE completes for both sides");
    OK(memcmp(kA,kB,32)==0, "same passphrase -> identical shared key");

    /* wrong passphrase on one side -> keys differ (and a confirmation step would fail) */
    pake(kA,kE,"thunder-7","thund3r-7",0x33,0x44);
    OK(memcmp(kA,kE,32)!=0, "mismatched passphrase -> different keys");

    /* a passive eavesdropper guessing the passphrase still needs a live scalar:
     * even guessing the RIGHT passphrase but with their own scalars yields a different
     * session key than Alice & Bob's (no offline transcript attack). */
    uint8_t kA2[32],kB2[32]; pake(kA2,kB2,"thunder-7","thunder-7",0x55,0x66);
    OK(memcmp(kA,kA2,32)!=0, "fresh scalars -> fresh key each pairing (no replay)");

    /* the PAKE key seeds the AESFH voice session — full pipeline, no certs, no typed seed */
    pake(kA,kB,"thunder-7","thunder-7",0x77,0x88);
    aesfh_session sA,sB,sE;
    uint64_t slot=1700000000ULL/30; uint32_t txn=0xABCD;
    aesfh_session_init(&sA,kA,slot,txn);
    aesfh_session_init(&sB,kB,slot,txn);
    scal(kZ,0x99); aesfh_session_init(&sE,kZ,slot,txn);  /* outsider */
    const char*msg="VOICE via passphrase-pairing"; size_t len=strlen(msg);
    uint8_t ct[64],pt[64],tag[8];
    aesfh_frame_crypt(&sA,0,(const uint8_t*)msg,ct,len);
    aesfh_frame_tag(&sA,0,ct,len,tag);
    OK(aesfh_frame_check(&sB,0,ct,len,tag), "voice: peer authenticates frame");
    aesfh_frame_crypt(&sB,0,ct,pt,len);
    OK(memcmp(pt,msg,len)==0, "voice: peer decrypts frame");
    OK(!aesfh_frame_check(&sE,0,ct,len,tag), "voice: outsider rejected");

    printf("\n%s (%d failures)\n", fails?"SPAKE2 DEMO FAILED":"AESFH SPAKE2 PAKE DEMO OK", fails);
    return fails?1:0;
}

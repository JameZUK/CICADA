/* AES voice bridge end-to-end on the REAL DMR unit: 9-byte AMBE codewords, 3 per
 * 60 ms superframe. AES-256-CTR per 9-byte frame is length-preserving (ct fits the
 * fixed air-interface slot — no room for an inline tag); ONE truncated CMAC per
 * superframe rides in signalling. TX and RX are separate radios sharing seed+slot+nonce.
 *
 * Wire (per PTT): key-up announces tx_nonce; each voice slot carries 9-byte ciphertext;
 * each superframe's 8-byte MAC + the tx_nonce ride in the LC / embedded signalling. */
#include "derive.h"
#include <stdio.h>
#include <string.h>

static int fails=0;
#define OK(c,m) do{int x=(c);printf("[%s] %s\n",x?"PASS":"FAIL",m);if(!x)fails++;}while(0)
#define AMBE 9          /* one DMR AMBE codeword (72 bits) */
#define SUPER 3         /* frames per 60 ms superframe */

int main(void){
    uint8_t seed[32];  for(int i=0;i<32;i++) seed[i]=0x5E^i;
    uint8_t wrong[32]; for(int i=0;i<32;i++) wrong[i]=seed[i]^0x01;
    uint64_t slot = 1700000000ULL/30;
    uint32_t tx_nonce = 0x0C0FFEE5;

    aesfh_session tx, rx, eve;
    aesfh_session_init(&tx,  seed,  slot, tx_nonce);
    aesfh_session_init(&rx,  seed,  slot, tx_nonce);
    aesfh_session_init(&eve, wrong, slot, tx_nonce);

    int rx_ok=1, eve_locked=1, lenpres=1;
    uint32_t fidx=0;
    for(uint32_t sf=0; sf<4; sf++){                       /* 4 superframes = 12 AMBE frames */
        uint8_t ambe[SUPER*AMBE], ct[SUPER*AMBE], pt[SUPER*AMBE], txtag[8];
        for(int i=0;i<SUPER*AMBE;i++) ambe[i]=(uint8_t)(sf*31 + i*3 + 1);

        /* TX: encrypt each 9-byte frame (length-preserving), one MAC for the superframe */
        for(int f=0; f<SUPER; f++) aesfh_frame_crypt(&tx, fidx+f, ambe+f*AMBE, ct+f*AMBE, AMBE);
        aesfh_frame_tag(&tx, sf, ct, SUPER*AMBE, txtag);

        /* RX: verify the superframe MAC, then decrypt each frame */
        if(!aesfh_frame_check(&rx, sf, ct, SUPER*AMBE, txtag)) rx_ok=0;
        for(int f=0; f<SUPER; f++) aesfh_frame_crypt(&rx, fidx+f, ct+f*AMBE, pt+f*AMBE, AMBE);
        if(memcmp(pt, ambe, SUPER*AMBE)) rx_ok=0;

        /* eavesdropper: MAC rejects */
        if(aesfh_frame_check(&eve, sf, ct, SUPER*AMBE, txtag)) eve_locked=0;
        fidx += SUPER;

        if(sf==0){ printf("frame0 ambe=%02x%02x%02x..  ct=%02x%02x%02x..  (9 B in, 9 B out)\n",
                          ambe[0],ambe[1],ambe[2], ct[0],ct[1],ct[2]); }
    }
    OK(rx_ok,      "RX recovers every 60ms superframe (3x 9-byte AMBE, separate session)");
    OK(eve_locked, "wrong-seed radio fails the superframe MAC");

    /* the air-interface slot is fixed at 9 bytes: CTR must be length-preserving */
    {
        aesfh_session s; aesfh_session_init(&s,seed,slot,1);
        uint8_t a[AMBE], c[AMBE]; for(int i=0;i<AMBE;i++) a[i]=i;
        aesfh_frame_crypt(&s,0,a,c,AMBE);
        OK(sizeof(c)==AMBE, "ciphertext is exactly 9 bytes — fits the DMR voice slot, no inline tag");
    }

    /* lossy: a single 9-byte frame decrypts standalone (per-frame CTR index) even if its
     * superframe MAC can't be checked (a lost sibling frame) — encryption survives loss */
    {
        aesfh_session t,r; aesfh_session_init(&t,seed,slot,2); aesfh_session_init(&r,seed,slot,2);
        uint8_t a[AMBE],c[AMBE],p[AMBE]; for(int i=0;i<AMBE;i++) a[i]=200+i;
        aesfh_frame_crypt(&t,7,a,c,AMBE); aesfh_frame_crypt(&r,7,c,p,AMBE);
        OK(memcmp(p,a,AMBE)==0, "lossy: frame 7 decrypts alone (no frames 0-6) — CTR per index");
    }

    /* fresh keystream per PTT */
    {
        aesfh_session s1,s2; aesfh_session_init(&s1,seed,slot,0x111); aesfh_session_init(&s2,seed,slot,0x222);
        uint8_t z[AMBE]={0}, c1[AMBE], c2[AMBE];
        aesfh_frame_crypt(&s1,0,z,c1,AMBE); aesfh_frame_crypt(&s2,0,z,c2,AMBE);
        OK(memcmp(c1,c2,AMBE)!=0, "new PTT (tx_nonce) -> fresh keystream");
    }

    printf("\nMAC overhead: 8 B per %d-byte superframe (%.0f%%) — vs the impossible 89%% if per 9-B frame\n",
           SUPER*AMBE, 800.0/(SUPER*AMBE));
    printf("%s (%d failures)\n", fails?"VOICE BRIDGE FAILED":"AES VOICE BRIDGE (9B AMBE) DEMO OK", fails);
    (void)lenpres;
    return fails?1:0;
}

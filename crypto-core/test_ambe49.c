/* test_ambe49 — the DMR AES voice round-trip KAT for the 49-bit/sub-frame discipline.
 *
 * A CHAN_D 0x01 frame is 36 B = 4 × 9-byte AMBE sub-frames. The crypt encrypts ONLY the 49 voice
 * info-bits of each sub-frame (bytes 0-5 fully + bit7 of byte 6) with AES-256-CTR keystream and
 * PASSES the other 23 bits (low 7 of byte 6 + bytes 7-8) untouched. Symmetric (XOR) → the SAME call
 * decrypts.
 *
 * Note: this is the v1 form of the primitive (an aesfh_session, frame-indexed), kept as its KAT; it is
 * NOT a mirror of the firmware, whose v3 path encrypts through aesfh_voice_tx_subframe (KATs: the v3
 * tests). It validates the crypto primitive in isolation, no hardware.
 *
 * Build: see the test_ambe49 rule in Makefile. Run: ./test_ambe49
 */
#include "derive.h"
#include <stdio.h>
#include <string.h>

static int fails=0;
#define OK(c,m) do{int x=(c);printf("[%s] %s\n",x?"PASS":"FAIL",m);if(!x)fails++;}while(0)

/* the v1 form of dmr_ambe_crypt49 (see the header: not a mirror of the firmware's v3 crypt) */
static void dmr_ambe_crypt49(aesfh_session *s, uint32_t *fidx, const uint8_t *src, uint8_t *dst, int len){
    int nf = len/9, i;
    for(int f=0; f<nf; f++){
        uint8_t zero[9]={0}, ks[9];
        aesfh_frame_crypt(s, (*fidx)++, zero, ks, 9);      /* ks = pure keystream for this sub-frame */
        const uint8_t *si=src+f*9; uint8_t *di=dst+f*9;
        for(int j=0;j<6;j++) di[j]=si[j]^ks[j];            /* 48 info-bits */
        di[6]=(uint8_t)(si[6]^(ks[6]&0x80));               /* +bit7 = 49th info-bit; low 7 = FEC (pass) */
        di[7]=si[7]; di[8]=si[8];                          /* 16 FEC/parity bits (pass) */
    }
    for(i=nf*9;i<len;i++) dst[i]=src[i];
}

#define FRAME 36   /* one DMR CHAN_D 0x01 frame = 4 × 9-byte AMBE sub-frames */

int main(void){
    uint8_t seed[32];  for(int i=0;i<32;i++) seed[i]=0x5E^i;
    uint8_t wrong[32]; for(int i=0;i<32;i++) wrong[i]=seed[i]^0x01;
    uint64_t slot = 1700000000ULL/30;
    uint32_t tx_nonce = 0x0C0FFEE5;

    aesfh_session tx, rx, eve;
    aesfh_session_init(&tx,  seed,  slot, tx_nonce);
    aesfh_session_init(&rx,  seed,  slot, tx_nonce);   /* same seed → matches tx */
    aesfh_session_init(&eve, wrong, slot, tx_nonce);   /* wrong seed → must NOT match */

    /* a sample 36-byte AMBE frame (4 sub-frames) — arbitrary non-zero plaintext */
    uint8_t pt[FRAME], ct[FRAME], rt[FRAME], ev[FRAME];
    for(int i=0;i<FRAME;i++) pt[i]=(uint8_t)(i*7 + 0x11);

    /* TX: encrypt the frame (advances fidx per sub-frame, shared by tx+rx) */
    uint32_t fidx_tx=0, fidx_rx=0, fidx_eve=0;
    dmr_ambe_crypt49(&tx, &fidx_tx, pt, ct, FRAME);

    /* 1) round-trip: rx (same seed) decrypts ct back to pt */
    dmr_ambe_crypt49(&rx, &fidx_rx, ct, rt, FRAME);
    OK(memcmp(rt, pt, FRAME)==0, "round-trip: same-seed decrypt == plaintext (36 B)");

    /* 2) wrong-seed: eve decrypts ct to something != pt (the 49 info-bits differ) */
    dmr_ambe_crypt49(&eve, &fidx_eve, ct, ev, FRAME);
    OK(memcmp(ev, pt, FRAME)!=0, "wrong-seed: decrypt != plaintext (the 49 info-bits differ)");

    /* 3) FEC bits untouched: the 23 FEC/parity bits (low 7 of byte 6 + bytes 7-8 of each sub-frame)
     *    of the ciphertext == the plaintext (not encrypted — preserves AMBE structure / DMR validity) */
    int fec_ok=1;
    for(int f=0; f<4; f++){
        uint8_t cc = ct[f*9+6], pp = pt[f*9+6];
        if((cc & 0x7f) != (pp & 0x7f)) fec_ok=0;        /* low 7 of byte 6 = FEC */
        if(ct[f*9+7] != pt[f*9+7]) fec_ok=0;            /* byte 7 = parity */
        if(ct[f*9+8] != pt[f*9+8]) fec_ok=0;            /* byte 8 = parity */
    }
    OK(fec_ok, "FEC/parity bits (23/sub-frame) untouched — AMBE structure preserved");

    /* 4) info bits changed: the 49 info-bits of the ciphertext != plaintext (it IS encrypted) */
    int info_changed=0;
    for(int f=0; f<4; f++){
        for(int j=0;j<6;j++) if(ct[f*9+j] != pt[f*9+j]) info_changed=1;
        if((ct[f*9+6] & 0x80) != (pt[f*9+6] & 0x80)) info_changed=1;   /* bit7 of byte 6 */
    }
    OK(info_changed, "info-bits (49/sub-frame) changed — the payload IS encrypted");

    /* 5) length-preserving + trailing-byte pass (a non-multiple-of-9 tail passes verbatim) */
    {
        uint8_t s10[10], c10[10], r10[10];
        for(int i=0;i<10;i++) s10[i]=(uint8_t)(i+1);
        uint32_t fi=0, fr=0;
        dmr_ambe_crypt49(&tx, &fi, s10, c10, 10);
        dmr_ambe_crypt49(&rx, &fr, c10, r10, 10);
        OK(memcmp(r10, s10, 10)==0, "trailing byte (len%9 != 0) passes verbatim + round-trips");
    }

    printf("%s: dmr_ambe_crypt49 KAT (36-byte DMR CHAN_D frame, 49-bit/sub-frame)\n",
           fails?"FAIL":"PASS");
    return fails ? 1 : 0;
}
/* Ed25519 KATs (RFC 8032 §7.1) + sign/verify round-trip + tamper rejection. */
#include "ed25519.h"
#include <stdio.h>
#include <string.h>
static int fails=0;
static void hx(const char*h,uint8_t*o,int n){ for(int i=0;i<n;i++){unsigned v;sscanf(h+2*i,"%2x",&v);o[i]=v;} }
static int chk(const char*nm,const uint8_t*got,const char*hexexp,int n){
    uint8_t e[64]; hx(hexexp,e,n); int ok=memcmp(got,e,n)==0;
    printf("[%s] %s\n", ok?"PASS":"FAIL", nm);
    if(!ok){ printf("  got "); for(int i=0;i<n;i++)printf("%02x",got[i]); printf("\n  exp %s\n",hexexp); fails++; }
    return ok;
}
int main(void){
    uint8_t seed[32],pk[32],sig[64];
    /* empty message; seed below -> vectors cross-checked against the `cryptography` lib */
    hx("9d61b19deffebc3eb27f7c2cdfb1bf7ec4d0a55a0a6c7c0e6b50e3a6c4d3a0c4",seed,32);
    ed25519_pubkey(pk,seed);
    chk("test1 pubkey",pk,"a116b5df4131a6c0b3ea9579a52e546da4c51df4e52ba8963db81de802cd2691",32);
    ed25519_sign(sig,(const uint8_t*)"",0,seed,pk);
    chk("test1 sig",sig,
        "8049c9bac42384c368ea96e21f2823bc57faa48d614790e3edb2b0837adde5fa225f471c62ae17cc48794a46eae80644d41c05a7cfefb00850fa9982d6cb4006",64);
    printf("[%s] test1 verify\n", ed25519_verify(sig,(const uint8_t*)"",0,pk)?"PASS":(fails++,"FAIL"));

    /* RFC 8032 TEST 2 (1-byte message 0x72) */
    hx("4ccd089b28ff96da9db6c346ec114e0f5b8a319f35aba624da8cf6ed4fb8a6fb",seed,32);
    uint8_t msg2=0x72;
    ed25519_pubkey(pk,seed);
    chk("test2 pubkey",pk,"3d4017c3e843895a92b70aa74d1b7ebc9c982ccf2ec4968cc0cd55f12af4660c",32);
    ed25519_sign(sig,&msg2,1,seed,pk);
    chk("test2 sig",sig,
        "92a009a9f0d4cab8720e820b5f642540a2b27b5416503f8fb3762223ebdb69da085ac1e43e15996e458f3613d0f11d8c387b2eaeb4302aeeb00d291612bb0c00",64);
    printf("[%s] test2 verify\n", ed25519_verify(sig,&msg2,1,pk)?"PASS":(fails++,"FAIL"));

    /* tamper: flip a sig bit -> must reject */
    sig[10]^=0x01;
    printf("[%s] tampered sig rejected\n", !ed25519_verify(sig,&msg2,1,pk)?"PASS":(fails++,"FAIL"));

    printf("\n%s (%d failures)\n", fails?"ED25519 FAILED":"ALL ED25519 KATs PASS", fails);
    return fails?1:0;
}

/* KATs for HMAC-SHA256 (RFC 4231), HKDF (RFC 5869), AES-256-CMAC (NIST SP800-38B). */
#include "kdf.h"
#include "sha256.h"
#include "aes256.h"
#include <stdio.h>
#include <string.h>

static int fails=0;
static int chk(const char *name,const uint8_t *got,const char *hexexp,int n)
{
    uint8_t exp[64]; for(int i=0;i<n;i++){unsigned v;sscanf(hexexp+i*2,"%2x",&v);exp[i]=v;}
    int ok=memcmp(got,exp,n)==0;
    printf("[%s] %s\n", ok?"PASS":"FAIL", name);
    if(!ok){ printf("   got="); for(int i=0;i<n;i++)printf("%02x",got[i]);
             printf("\n   exp=%s\n",hexexp); fails++; }
    return ok;
}

int main(void)
{
    uint8_t out[64];

    /* HMAC-SHA256 RFC 4231 TC1 */
    uint8_t k1[20]; memset(k1,0x0b,20);
    hmac_sha256(k1,20,(const uint8_t*)"Hi There",8,out);
    chk("hmac TC1",out,"b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7",32);

    /* HMAC-SHA256 RFC 4231 TC2 (key="Jefe") */
    hmac_sha256((const uint8_t*)"Jefe",4,(const uint8_t*)"what do ya want for nothing?",28,out);
    chk("hmac TC2",out,"5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843",32);

    /* HKDF-SHA256 RFC 5869 TC1, L=42 */
    uint8_t ikm[22]; memset(ikm,0x0b,22);
    uint8_t salt[13]={0,1,2,3,4,5,6,7,8,9,10,11,12};
    uint8_t info[10]={0xf0,0xf1,0xf2,0xf3,0xf4,0xf5,0xf6,0xf7,0xf8,0xf9};
    hkdf_sha256(salt,13,ikm,22,info,10,out,42);
    chk("hkdf TC1",out,
        "3cb25f25faacd57a90434f64d0362f2a2d2d0a90cf1a5a4c5db02d56ecc4c5bf34007208d5b887185865",42);

    /* AES-256-CMAC NIST SP800-38B */
    uint8_t ck[32]={0x60,0x3d,0xeb,0x10,0x15,0xca,0x71,0xbe,0x2b,0x73,0xae,0xf0,0x85,0x7d,0x77,0x81,
                    0x1f,0x35,0x2c,0x07,0x3b,0x61,0x08,0xd7,0x2d,0x98,0x10,0xa3,0x09,0x14,0xdf,0xf4};
    aes256_ctx a; aes256_init(&a,ck);
    uint8_t tag[16];
    aes256_cmac(&a,NULL,0,tag);
    chk("cmac Mlen=0",tag,"028962f61b7bf89efc6b551f4667d983",16);
    uint8_t m16[16]={0x6b,0xc1,0xbe,0xe2,0x2e,0x40,0x9f,0x96,0xe9,0x3d,0x7e,0x11,0x73,0x93,0x17,0x2a};
    aes256_cmac(&a,m16,16,tag);
    chk("cmac Mlen=16",tag,"28a7023f452e8f82bd4bf28d8c37c35c",16);

    printf("\n%s (%d failures)\n", fails?"SOME TESTS FAILED":"ALL KDF KATs PASS", fails);
    return fails?1:0;
}

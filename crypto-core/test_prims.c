/* Known-answer tests for the primitives, against published vectors. */
#include "sha256.h"
#include "aes256.h"
#include <stdio.h>
#include <string.h>

static int fails = 0;
static void hexp(const uint8_t *b, int n){ for(int i=0;i<n;i++) printf("%02x",b[i]); }
static int chk(const char *name, const uint8_t *got, const char *hexexp, int n)
{
    uint8_t exp[64];
    for (int i=0;i<n;i++){ unsigned v; sscanf(hexexp+i*2,"%2x",&v); exp[i]=v; }
    int ok = memcmp(got,exp,n)==0;
    printf("[%s] %s  got=", ok?"PASS":"FAIL", name); hexp(got,n);
    if(!ok){ printf("  exp=%s", hexexp); fails++; }
    printf("\n");
    return ok;
}

int main(void)
{
    uint8_t d[32], ct[16];

    /* SHA-256 (FIPS 180-4 / NIST) */
    sha256("abc",3,d);
    chk("sha256(abc)",d,"ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",32);
    sha256("",0,d);
    chk("sha256()",d,"e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855",32);
    const char *msg="abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    sha256(msg,strlen(msg),d);
    chk("sha256(448bit)",d,"248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1",32);

    /* AES-256 (FIPS-197 Appendix C.3) */
    uint8_t key[32]; for(int i=0;i<32;i++) key[i]=i;
    uint8_t pt[16]={0x00,0x11,0x22,0x33,0x44,0x55,0x66,0x77,0x88,0x99,0xaa,0xbb,0xcc,0xdd,0xee,0xff};
    aes256_ctx a; aes256_init(&a,key);
    aes256_encrypt_block(&a,pt,ct);
    chk("aes256-enc",ct,"8ea2b7ca516745bfeafc49904b496089",16);

    /* AES-256-CTR (NIST SP800-38A F.5.5) */
    uint8_t ck[32]={0x60,0x3d,0xeb,0x10,0x15,0xca,0x71,0xbe,0x2b,0x73,0xae,0xf0,0x85,0x7d,0x77,0x81,
                    0x1f,0x35,0x2c,0x07,0x3b,0x61,0x08,0xd7,0x2d,0x98,0x10,0xa3,0x09,0x14,0xdf,0xf4};
    uint8_t ctr[16]={0xf0,0xf1,0xf2,0xf3,0xf4,0xf5,0xf6,0xf7,0xf8,0xf9,0xfa,0xfb,0xfc,0xfd,0xfe,0xff};
    uint8_t pin[16]={0x6b,0xc1,0xbe,0xe2,0x2e,0x40,0x9f,0x96,0xe9,0x3d,0x7e,0x11,0x73,0x93,0x17,0x2a};
    uint8_t cout[16];
    aes256_ctx a2; aes256_init(&a2,ck);
    aes256_ctr(&a2,ctr,pin,cout,16);
    chk("aes256-ctr blk1",cout,"601ec313775789a5b7a7f504bbf3d228",16);

    printf("\n%s (%d failures)\n", fails?"SOME TESTS FAILED":"ALL PRIMITIVE KATs PASS", fails);
    return fails?1:0;
}

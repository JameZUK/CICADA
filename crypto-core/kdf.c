/* HMAC-SHA256, HKDF-SHA256 (RFC 5869) and AES-256-CMAC (NIST SP 800-38B).
 *
 * Every key-derived intermediate is wiped before a function returns, so a caller that wipes its own PRK/OKM copies
 * leaves nothing behind in dead stack (test_wipe checks it). Pure functions on caller-owned buffers: reentrant, never
 * block, safe on any thread. */
#include "kdf.h"
#include "sha256.h"
#include <string.h>

/* HMAC over up to three message parts, streamed: the one implementation hmac_sha256 and the HKDF expand both use.
 * Every intermediate that is a function of the key (k, ipad, opad, inner, the hash state) is wiped before return.
 * Streaming means HKDF needs no fixed concatenation buffer, so infolen has no length limit. */
static void hmac3(const uint8_t *key, size_t keylen, const uint8_t *a, size_t al,
                  const uint8_t *b, size_t bl, const uint8_t *c3, size_t cl, uint8_t out[32])
{
    uint8_t k[64], pad[64], inner[32];
    sha256_ctx c;
    memset(k,0,64);
    if (keylen>64) sha256(key,keylen,k); else memcpy(k,key,keylen);
    for (int i=0;i<64;i++) pad[i]=k[i]^0x36;
    sha256_init(&c); sha256_update(&c,pad,64);
    if (al) sha256_update(&c,a,al);
    if (bl) sha256_update(&c,b,bl);
    if (cl) sha256_update(&c,c3,cl);
    sha256_final(&c,inner);
    for (int i=0;i<64;i++) pad[i]=k[i]^0x5c;
    sha256_init(&c); sha256_update(&c,pad,64); sha256_update(&c,inner,32); sha256_final(&c,out);
#ifndef KDF_FAULT_NO_WIPE                 /* R-C3: the key schedule is left on the stack -> test_kdf FAILS */
    aesfh_wipe(k,sizeof k); aesfh_wipe(pad,sizeof pad); aesfh_wipe(inner,sizeof inner); aesfh_wipe(&c,sizeof c);
#endif
}

void hmac_sha256(const uint8_t *key, size_t keylen,
                 const uint8_t *msg, size_t msglen, uint8_t out[32])
{
    hmac3(key, keylen, msg, msglen, 0, 0, 0, 0, out);
}

void hkdf_sha256(const uint8_t *salt, size_t saltlen,
                 const uint8_t *ikm, size_t ikmlen,
                 const uint8_t *info, size_t infolen,
                 uint8_t *okm, size_t L)
{
    uint8_t prk[32], zerosalt[32];
    if (!salt || saltlen==0){ memset(zerosalt,0,32); salt=zerosalt; saltlen=32; }
    hmac_sha256(salt,saltlen,ikm,ikmlen,prk);             /* extract */

    uint8_t t[32]; size_t tlen=0, done=0; uint8_t ctr=1;
    while (done<L){
        hmac3(prk, 32, t, tlen, info, infolen, &ctr, 1, t); tlen=32;   /* T(i) = HMAC(PRK, T(i-1)|info|i) */
        size_t k = (L-done<32)?(L-done):32;
        memcpy(okm+done,t,k); done+=k; ctr++;
    }
#ifndef KDF_FAULT_NO_WIPE
    aesfh_wipe(prk,sizeof prk); aesfh_wipe(t,sizeof t);
#endif
}

/* ---- AES-256-CMAC ---- */
static void dbl(uint8_t out[16], const uint8_t in[16])
{
    uint8_t carry = in[0]>>7;
    for (int i=0;i<15;i++) out[i]=(in[i]<<1)|(in[i+1]>>7);
    out[15]=in[15]<<1;
    out[15]^= carry*0x87;
}
void aes256_cmac(const aes256_ctx *c, const uint8_t *msg, size_t len, uint8_t tag[16])
{
    uint8_t L[16], K1[16], K2[16], zero[16]={0};
    aes256_encrypt_block(c, zero, L);
    dbl(K1,L); dbl(K2,K1);

    size_t nblk = (len+15)/16; int complete;
    if (nblk==0){ nblk=1; complete=0; } else complete = (len%16==0);

    uint8_t x[16]={0}, m[16];
    for (size_t i=0;i<nblk-1;i++){
        for (int j=0;j<16;j++) x[j]^=msg[i*16+j];
        aes256_encrypt_block(c,x,x);
    }
    /* last block */
    size_t rem = len ? (len - (nblk-1)*16) : 0;
    if (rem > 16) rem = 16;                 /* invariant: rem in [0,16]; aids the optimizer */
    memset(m,0,16);
    if (rem) memcpy(m,msg+(nblk-1)*16,rem);
    if (complete){ for(int j=0;j<16;j++) m[j]^=K1[j]; }
    else { m[rem]=0x80; for(int j=0;j<16;j++) m[j]^=K2[j]; }
    for (int j=0;j<16;j++) x[j]^=m[j];
    aes256_encrypt_block(c,x,tag);
}

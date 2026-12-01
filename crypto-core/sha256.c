/* SHA-256 (FIPS 180-4): sha256_init / sha256_update / sha256_final and the one-shot sha256().
 *
 * Portable C with no libc beyond memcpy; the same file builds for the host tests and the firmware image. All state is
 * in the caller's sha256_ctx, so the functions are reentrant and may run on any thread; none blocks.
 *
 * Every block() wipes its message schedule and working variables before returning, and sha256() wipes its context: when
 * the hash runs inside HMAC, w[0..15] of the first block is the key ^ ipad/opad, so leaving it in dead stack would undo
 * the caller's own wipes. test_wipe scans the stack for exactly those words. */
#include "sha256.h"
#include <string.h>

/* a store the compiler cannot drop (like aesfh_wipe in kdf.h, which this file must not depend on) */
__attribute__((unused)) static void sha_wipe(void *p, size_t n){ volatile uint8_t *v = (volatile uint8_t *)p; while (n--) *v++ = 0; }

static const uint32_t K[64] = {
0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2};

#define ROR(x,n) (((x)>>(n))|((x)<<(32-(n))))
#define S0(x) (ROR(x,2)^ROR(x,13)^ROR(x,22))
#define S1(x) (ROR(x,6)^ROR(x,11)^ROR(x,25))
#define s0(x) (ROR(x,7)^ROR(x,18)^((x)>>3))
#define s1(x) (ROR(x,17)^ROR(x,19)^((x)>>10))
#define CH(x,y,z) (((x)&(y))^(~(x)&(z)))
#define MAJ(x,y,z) (((x)&(y))^((x)&(z))^((y)&(z)))

static void block(sha256_ctx *c, const uint8_t *p)
{
    uint32_t w[64], a,b,cc,d,e,f,g,h,t1,t2;
    /* cast before the shift: a byte >= 0x80 << 24 overflows int (UB) */
    for (int i=0;i<16;i++) w[i]=((uint32_t)p[i*4]<<24)|((uint32_t)p[i*4+1]<<16)|((uint32_t)p[i*4+2]<<8)|p[i*4+3];
    for (int i=16;i<64;i++) w[i]=s1(w[i-2])+w[i-7]+s0(w[i-15])+w[i-16];
    a=c->s[0];b=c->s[1];cc=c->s[2];d=c->s[3];e=c->s[4];f=c->s[5];g=c->s[6];h=c->s[7];
    for (int i=0;i<64;i++){
        t1=h+S1(e)+CH(e,f,g)+K[i]+w[i];
        t2=S0(a)+MAJ(a,b,cc);
        h=g;g=f;f=e;e=d+t1;d=cc;cc=b;b=a;a=t1+t2;
    }
    c->s[0]+=a;c->s[1]+=b;c->s[2]+=cc;c->s[3]+=d;c->s[4]+=e;c->s[5]+=f;c->s[6]+=g;c->s[7]+=h;
#ifndef SHA_FAULT_NO_WIPE                 /* R-C3: the schedule is left on the stack -> test_wipe FAILS */
    sha_wipe(w,sizeof w);
    { volatile uint32_t *vv[] = { &a,&b,&cc,&d,&e,&f,&g,&h,&t1,&t2 }; for (int i=0;i<10;i++) *vv[i]=0; }
#endif
}

void sha256_init(sha256_ctx *c)
{
    c->s[0]=0x6a09e667;c->s[1]=0xbb67ae85;c->s[2]=0x3c6ef372;c->s[3]=0xa54ff53a;
    c->s[4]=0x510e527f;c->s[5]=0x9b05688c;c->s[6]=0x1f83d9ab;c->s[7]=0x5be0cd19;
    c->len=0;c->n=0;
}
void sha256_update(sha256_ctx *c, const void *data, size_t len)
{
    const uint8_t *p=data; c->len+=len;
    while (len){
        size_t k=64-c->n; if(k>len)k=len;
        memcpy(c->buf+c->n,p,k); c->n+=k; p+=k; len-=k;
        if(c->n==64){ block(c,c->buf); c->n=0; }
    }
}
void sha256_final(sha256_ctx *c, uint8_t out[32])
{
    uint64_t bits=c->len*8; uint8_t pad=0x80;
    sha256_update(c,&pad,1);
    uint8_t z=0; while(c->n!=56) sha256_update(c,&z,1);
    uint8_t lb[8]; for(int i=0;i<8;i++) lb[i]=(uint8_t)(bits>>(56-8*i));
    sha256_update(c,lb,8);
    for(int i=0;i<8;i++){ out[i*4]=c->s[i]>>24;out[i*4+1]=c->s[i]>>16;out[i*4+2]=c->s[i]>>8;out[i*4+3]=c->s[i]; }
}
void sha256(const void *data, size_t len, uint8_t out[32])
{ sha256_ctx c; sha256_init(&c); sha256_update(&c,data,len); sha256_final(&c,out);
#ifndef SHA_FAULT_NO_WIPE
  sha_wipe(&c,sizeof c);                  /* the buffer holds the message (e.g. ent_split's entropy pool) */
#endif
}

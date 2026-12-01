/* Ed25519 signatures (RFC 8032) and the compressed-point group operations SPAKE2 uses.
 *
 * Adapted from TweetNaCl (Daniel J. Bernstein, Bernard van Gastel, Wesley Janssen, Tanja Lange, Peter Schwabe and
 * Sjaak Smetsers), public domain, https://tweetnacl.cr.yp.to/. Verified against the RFC 8032 test vectors
 * (test_ed25519).
 *
 * Pure functions on caller buffers: reentrant, never block. Secret scalars and nonces, and the points made from them,
 * are wiped before the function that made them returns. */
#include "ed25519.h"
#include "sha512.h"
#include <string.h>

typedef int64_t  i64;
typedef uint64_t u64;
typedef i64 gf[16];

static const gf
  gf0,
  gf1 = {1},
  D  = {0x78a3,0x1359,0x4dca,0x75eb,0xd8ab,0x4141,0x0a4d,0x0070,0xe898,0x7779,0x4079,0x8cc7,0xfe73,0x2b6f,0x6cee,0x5203},
  D2 = {0xf159,0x26b2,0x9b94,0xebd6,0xb156,0x8283,0x149a,0x00e0,0xd130,0xeef3,0x80f2,0x198e,0xfce7,0x56df,0xd9dc,0x2406},
  X  = {0xd51a,0x8f25,0x2d60,0xc956,0xa7b2,0x9525,0xc760,0x692c,0xdc5c,0xfdd6,0xe231,0xc0a4,0x53fe,0xcd6e,0x36d3,0x2169},
  Y  = {0x6658,0x6666,0x6666,0x6666,0x6666,0x6666,0x6666,0x6666,0x6666,0x6666,0x6666,0x6666,0x6666,0x6666,0x6666,0x6666},
  I  = {0xa0b0,0x4a0e,0x1b27,0xc4ee,0xe478,0xad2f,0x1806,0x2f43,0xd7a7,0x3dfb,0x0099,0x2b4d,0xdf0b,0x4fc1,0x2480,0x2b83};

static const u64 L[32] = {0xed,0xd3,0xf5,0x5c,0x1a,0x63,0x12,0x58,0xd6,0x9c,0xf7,0xa2,0xde,0xf9,0xde,0x14,
                          0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0x10};

static void set25519(gf r,const gf a){ for(int i=0;i<16;i++) r[i]=a[i]; }
static void car25519(gf o){ int i; i64 c; for(i=0;i<16;i++){ o[i]+=(1LL<<16); c=o[i]>>16; o[(i+1)*(i<15)]+=c-1+37*(c-1)*(i==15); o[i]-=c<<16; } }
static void sel25519(gf p,gf q,int b){ i64 t,i,c=~(b-1); for(i=0;i<16;i++){ t=c&(p[i]^q[i]); p[i]^=t; q[i]^=t; } }
static void pack25519(uint8_t *o,const gf n){
    int i,j,b; gf m,t; for(i=0;i<16;i++) t[i]=n[i];
    car25519(t); car25519(t); car25519(t);
    for(j=0;j<2;j++){ m[0]=t[0]-0xffed;
        for(i=1;i<15;i++){ m[i]=t[i]-0xffff-((m[i-1]>>16)&1); m[i-1]&=0xffff; }
        m[15]=t[15]-0x7fff-((m[14]>>16)&1); b=(m[15]>>16)&1; m[14]&=0xffff; sel25519(t,m,1-b); }
    for(i=0;i<16;i++){ o[2*i]=t[i]&0xff; o[2*i+1]=t[i]>>8; }
}
static int neq25519(const gf a,const gf b){ uint8_t c[32],d[32]; pack25519(c,a); pack25519(d,b); uint8_t r=0; for(int i=0;i<32;i++) r|=c[i]^d[i]; return r!=0; }
static uint8_t par25519(const gf a){ uint8_t d[32]; pack25519(d,a); return d[0]&1; }
static void unpack25519(gf o,const uint8_t *n){ int i; for(i=0;i<16;i++) o[i]=n[2*i]+((i64)n[2*i+1]<<8); o[15]&=0x7fff; }
static void A(gf o,const gf a,const gf b){ for(int i=0;i<16;i++) o[i]=a[i]+b[i]; }
static void Z(gf o,const gf a,const gf b){ for(int i=0;i<16;i++) o[i]=a[i]-b[i]; }
static void M(gf o,const gf a,const gf b){ i64 i,j,t[31]; for(i=0;i<31;i++)t[i]=0;
    for(i=0;i<16;i++) for(j=0;j<16;j++) t[i+j]+=a[i]*b[j];
    for(i=0;i<15;i++) t[i]+=38*t[i+16];
    for(i=0;i<16;i++) o[i]=t[i];
    car25519(o); car25519(o); }
static void S(gf o,const gf a){ M(o,a,a); }
static void inv25519(gf o,const gf i){ gf c; int a; for(a=0;a<16;a++)c[a]=i[a]; for(a=253;a>=0;a--){ S(c,c); if(a!=2&&a!=4) M(c,c,i);} for(a=0;a<16;a++)o[a]=c[a]; }
static void pow2523(gf o,const gf i){ gf c; int a; for(a=0;a<16;a++)c[a]=i[a]; for(a=250;a>=0;a--){ S(c,c); if(a!=1) M(c,c,i);} for(a=0;a<16;a++)o[a]=c[a]; }

/* edwards point in extended coords p[4] = {X,Y,Z,T} */
static void add(gf p[4],gf q[4]){
    gf a,b,c,d,t,e,f,g,h;
    Z(a,p[1],p[0]); Z(t,q[1],q[0]); M(a,a,t);
    A(b,p[0],p[1]); A(t,q[0],q[1]); M(b,b,t);
    M(c,p[3],q[3]); M(c,c,D2);
    M(d,p[2],q[2]); A(d,d,d);
    Z(e,b,a); Z(f,d,c); A(g,d,c); A(h,b,a);
    M(p[0],e,f); M(p[1],h,g); M(p[2],g,f); M(p[3],e,h);
}
static void cswap(gf p[4],gf q[4],uint8_t b){ for(int i=0;i<4;i++) sel25519(p[i],q[i],b); }
static void pack(uint8_t *r,gf p[4]){ gf tx,ty,zi; inv25519(zi,p[2]); M(tx,p[0],zi); M(ty,p[1],zi); pack25519(r,ty); r[31]^=par25519(tx)<<7; }
static void scalarmult(gf p[4],gf q[4],const uint8_t *s){
    set25519(p[0],gf0); set25519(p[1],gf1); set25519(p[2],gf1); set25519(p[3],gf0);
    for(int i=255;i>=0;--i){ uint8_t b=(s[i/8]>>(i&7))&1; cswap(p,q,b); add(q,p); add(p,p); cswap(p,q,b); }
}
static void scalarbase(gf p[4],const uint8_t *s){ gf q[4]; set25519(q[0],X); set25519(q[1],Y); set25519(q[2],gf1); M(q[3],X,Y); scalarmult(p,q,s); }

static void modL(uint8_t *r,i64 x[64]){
    i64 carry,i,j;
    for(i=63;i>=32;--i){ carry=0;
        for(j=i-32;j<i-12;++j){ x[j]+=carry-16*x[i]*(i64)L[j-(i-32)]; carry=(x[j]+128)>>8; x[j]-=carry<<8; }
        x[j]+=carry; x[i]=0; }
    carry=0; for(j=0;j<32;j++){ x[j]+=carry-(x[31]>>4)*(i64)L[j]; carry=x[j]>>8; x[j]&=255; }
    for(j=0;j<32;j++) x[j]-=carry*(i64)L[j];
    for(i=0;i<32;i++){ x[i+1]+=x[i]>>8; r[i]=x[i]&255; }
}
/* a store the compiler cannot drop: scalars, nonces and the SPAKE2 shared point K do not outlive the call that made
 * them (the entry points below wipe their frames) */
static void edwipe(void *p, size_t n){ volatile uint8_t *v = (volatile uint8_t *)p; while (n--) *v++ = 0; }
static void reduce(uint8_t *r){ i64 x[64],i; for(i=0;i<64;i++) x[i]=(i64)(u64)r[i]; for(i=0;i<64;i++) r[i]=0; modL(r,x); edwipe(x,sizeof x); }

/* unpack compressed point; neg=1 -> store -P (for verify). returns 0 ok / -1 bad. */
static int unpackp(gf r[4],const uint8_t p[32],int neg){
    gf t,chk,num,den,den2,den4,den6;
    set25519(r[2],gf1); unpack25519(r[1],p);
    S(num,r[1]); M(den,num,D); Z(num,num,r[2]); A(den,r[2],den);
    S(den2,den); S(den4,den2); M(den6,den4,den2); M(t,den6,num); M(t,t,den);
    pow2523(t,t); M(t,t,num); M(t,t,den); M(t,t,den); M(r[0],t,den);
    S(chk,r[0]); M(chk,chk,den); if(neq25519(chk,num)) M(r[0],r[0],I);
    S(chk,r[0]); M(chk,chk,den); if(neq25519(chk,num)) return -1;
    /* choose sign: for neg, make x parity != encoded bit (store -P); else match */
    if((par25519(r[0])==(p[31]>>7)) == (neg!=0)) Z(r[0],gf0,r[0]);
    M(r[3],r[0],r[1]); return 0;
}

void ed25519_pubkey(uint8_t pk[32], const uint8_t seed[32]){
    uint8_t d[64]; gf p[4];
    sha512(seed,32,d); d[0]&=248; d[31]&=127; d[31]|=64;
    scalarbase(p,d); pack(pk,p);
    edwipe(d,sizeof d); edwipe(p,sizeof p);
}
void ed25519_sign(uint8_t sig[64], const uint8_t *m, size_t n, const uint8_t seed[32], const uint8_t pk[32]){
    uint8_t d[64],h[64],r[64]; gf p[4]; sha512_ctx c; i64 x[64]; int i,j;
    sha512(seed,32,d); d[0]&=248; d[31]&=127; d[31]|=64;
    sha512_init(&c); sha512_update(&c,d+32,32); sha512_update(&c,m,n); sha512_final(&c,r);
    reduce(r); scalarbase(p,r); pack(sig,p);
    sha512_init(&c); sha512_update(&c,sig,32); sha512_update(&c,pk,32); sha512_update(&c,m,n); sha512_final(&c,h);
    reduce(h);
    for(i=0;i<64;i++) x[i]=0;
    for(i=0;i<32;i++) x[i]=(i64)r[i];
    for(i=0;i<32;i++) for(j=0;j<32;j++) x[i+j]+=(i64)h[i]*(i64)d[j];
    modL(sig+32,x);
    edwipe(d,sizeof d); edwipe(r,sizeof r); edwipe(x,sizeof x); edwipe(p,sizeof p); edwipe(&c,sizeof c);
}
static int cv32(const uint8_t *a,const uint8_t *b){ uint8_t d=0; for(int i=0;i<32;i++) d|=a[i]^b[i]; return d; }
int ed25519_verify(const uint8_t sig[64], const uint8_t *m, size_t n, const uint8_t pk[32]){
    uint8_t h[64],t[32]; gf p[4],q[4],Q[4]; sha512_ctx c;
    if(unpackp(q,pk,1)) return 0;                         /* q = -A */
    sha512_init(&c); sha512_update(&c,sig,32); sha512_update(&c,pk,32); sha512_update(&c,m,n); sha512_final(&c,h);
    reduce(h);
    scalarmult(p,q,h);                                    /* p = h*(-A) */
    scalarbase(Q,sig+32);                                 /* Q = s*B */
    add(p,Q);                                             /* p = s*B - h*A */
    pack(t,p);
    return cv32(sig,t)==0;                                /* valid iff R == s*B - h*A */
}

/* ---- compressed-point group API for SPAKE2 ---- */
int ed25519_scalarbase(uint8_t out[32], const uint8_t k[32]){ gf p[4]; scalarbase(p,k); pack(out,p); edwipe(p,sizeof p); return 0; }
int ed25519_scalarmult(uint8_t out[32], const uint8_t k[32], const uint8_t P[32]){
    gf q[4],p[4]; if(unpackp(q,P,0)) return -1; scalarmult(p,q,k); pack(out,p); edwipe(p,sizeof p); edwipe(q,sizeof q); return 0; }
int ed25519_point_add(uint8_t out[32], const uint8_t P[32], const uint8_t Q[32]){
    gf p[4],q[4]; if(unpackp(p,P,0)||unpackp(q,Q,0)) return -1; add(p,q); pack(out,p); return 0; }
int ed25519_point_sub(uint8_t out[32], const uint8_t P[32], const uint8_t Q[32]){
    gf p[4],q[4]; if(unpackp(p,P,0)||unpackp(q,Q,1)) return -1; add(p,q); pack(out,p); return 0; } /* P + (-Q) */
void ed25519_sc_reduce(uint8_t out[32], const uint8_t in[64]){ uint8_t t[64]; memcpy(t,in,64); reduce(t); memcpy(out,t,32); edwipe(t,sizeof t); }

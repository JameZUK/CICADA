/* SPAKE2 over edwards25519 (spake2.h): spake2_start makes this side's element, spake2_finish derives the shared key.
 *
 * spake2_finish follows RFC 9382 §3.3/§4: it multiplies by the cofactor and aborts on the identity, so a peer cannot
 * learn x mod 8 or force a password-independent key with a small-order element (test_interop proves both). Every
 * password-derived intermediate is wiped on every exit, refusals included (test_wipe). Pure functions on caller
 * buffers: reentrant, never block. */
#include "spake2.h"
#include "ed25519.h"
#include "sha512.h"
#include "kdf.h"
#include <string.h>

/* RFC 9382 edwards25519 seed points M and N (compressed) */
static const uint8_t SP_M[32]={
 0xd0,0x48,0x03,0x2c,0x6e,0xa0,0xb6,0xd6,0x97,0xdd,0xc2,0xe8,0x6b,0xda,0x85,0xa3,
 0x3a,0xda,0xc9,0x20,0xf1,0xbf,0x18,0xe1,0xb0,0xc6,0xd1,0x66,0xa5,0xce,0xcd,0xaf};
static const uint8_t SP_N[32]={
 0xd3,0xbf,0xb5,0x18,0xf4,0x4f,0x34,0x30,0xf2,0x9d,0x0c,0x92,0xaf,0x50,0x38,0x65,
 0xa1,0xed,0x32,0x81,0xdc,0x69,0xb3,0x5d,0xd8,0x68,0xba,0x85,0xf8,0x86,0xc4,0xab};

void spake2_start(spake2_ctx *c, int role, const uint8_t *pw, size_t pwlen,
                  const uint8_t scalar[32]){
    uint8_t h[64], xB[32], wP[32];
    sha512(pw, pwlen, h);
    ed25519_sc_reduce(c->w, h);                 /* w = H(pw) mod L */
    memcpy(c->x, scalar, 32);
    ed25519_scalarbase(xB, c->x);               /* x*B */
    ed25519_scalarmult(wP, c->w, role ? SP_N : SP_M);  /* w*M (A) or w*N (B) */
    ed25519_point_add(c->T, xB, wP);            /* T = x*B + w*(M|N) */
    aesfh_wipe(h, sizeof h); aesfh_wipe(xB, sizeof xB); aesfh_wipe(wP, sizeof wP);   /* h = H(pw) gives w */
}

int spake2_finish(uint8_t shared_key[32], const spake2_ctx *c, int role,
                  const uint8_t peer_T[32]){
    uint8_t wQ[32], diff[32], K[32], salt[64];
    int rc = -1;
    const uint8_t *peer_point = role ? SP_M : SP_N;   /* A's peer used N, B's peer used M */
    static const uint8_t ID[32] = { 0x01 };                /* the edwards25519 identity (x=0, y=1), compressed */
    /* one exit: every refusal below leaves through `out`, which wipes wQ (= w*peer_point, a function of the password),
     * diff and K. A peer can force the identity abort with a small-order element, so the refusal paths must wipe too,
     * with aesfh_wipe (a memset there is elidable). */
    memset(K, 0, sizeof K); memset(diff, 0, sizeof diff);
    ed25519_scalarmult(wQ, c->w, peer_point);
    if (ed25519_point_sub(diff, peer_T, wQ)) goto out;    /* peer_T - w*peer_point */
    /* RFC 9382 §3.3/§4: K = h*x*(T - w*N), h = 8, and "MUST abort if K is the identity". Without the cofactor a peer
     * could add a small-order component to its element and learn x mod 8 from the confirmation; a difference of small
     * order (an element built as w*N + L) would give a K that does not depend on the password. */
#ifndef SPAKE2_FAULT_NO_COFACTOR   /* fault injection (R-C3): no cofactor, no identity abort */
    for (int i = 0; i < 3; i++) if (ed25519_point_add(diff, diff, diff)) goto out;   /* 8*(T - w*N) */
#endif
    if (ed25519_scalarmult(K, c->x, diff)) goto out;      /* x*8*(...) = 8*x*y*B */
#ifndef SPAKE2_FAULT_NO_COFACTOR
    if (memcmp(K, ID, 32) == 0) goto out;
#else
    (void)ID;
#endif
    {
        /* transcript salt: A's element first regardless of who computes */
        const uint8_t *TA = role ? peer_T : c->T;
        const uint8_t *TB = role ? c->T   : peer_T;
        memcpy(salt, TA, 32); memcpy(salt+32, TB, 32);
        hkdf_sha256(salt, 64, K, 32, (const uint8_t*)"AESFH/spake2/v1", 15, shared_key, 32);
        rc = 0;
    }
out:
#ifndef SPAKE2_FAULT_NO_WIPE              /* R-C3: test_wipe's refused-element case must then find wQ */
    aesfh_wipe(K, sizeof K); aesfh_wipe(wQ, sizeof wQ); aesfh_wipe(diff, sizeof diff);   /* not memset: elidable */
#endif
    return rc;
}

/* test_siv — the SIV wrap with associated data (kex.h): the group wrap it replaced, and the join handover built on it.
 *
 * What this proves:
 *   - the group wrap is byte-identical to the construction it was factored out of (a pinned vector, computed
 *     independently with Python's hmac/hashlib and the `cryptography` package's X25519, AES-CMAC and AES-CTR);
 *   - the join wrap matches its specification byte for byte (a vector from the same independent implementation);
 *   - a join wrap opens only for the joiner, session, flags byte and K_pake it was made for: a different DMR ID or flags
 *     byte (bound only by the AD) is refused, as is every single-bit change of the wrap, and a refusal writes nothing;
 *   - two secrets wrapped under one KEK never share keystream; the same inputs give the same bytes;
 *   - over a real SPAKE2 exchange the joiner receives the master's EXISTING root (not K_pake), and a wrong code opens
 *     nothing.
 * Fault injection (R-C3, the Makefile): -DKEX_FAULT_AD_UNBOUND (the tag ignores the AD) must FAIL this test, in the
 * "another joiner's DMR ID" check. */
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include "kex.h"
#include "spake2.h"

static int fails = 0;
static void ck(int c, const char *w)
{ if (c) printf("  ok    %s\n", w); else { printf("  FAIL  %s\n", w); fails++; } }

/* aesfh_group_wrap(root = i ^ 0x5a, ctrl_priv = 0x40 + i, member_pub = X25519(0x90 + 3i)) */
static const uint8_t GROUP_KAT[AESFH_WRAP_LEN] = {
    0x47,0xf2,0xa1,0xd5,0xf5,0x0b,0x6c,0xec,0x3a,0x74,0x16,0xe2,0xba,0x4d,0x00,0x7a,
    0x27,0x79,0x2f,0xd0,0x79,0x83,0x86,0x53,0x97,0xbb,0x30,0x0e,0xb5,0x0b,0x46,0xc9,
    0x10,0x57,0x82,0xb5,0xb6,0x90,0xf2,0x73,0xaf,0xbe,0x61,0x36,0x6c,0x57,0x61,0x0c };
/* aesfh_join_wrap(K_pake = 29i + 7, session 0x1A2B3C4D, flags 0x01, joiner 0x123456, root = 37i + 11, index 0x0203) */
static const uint8_t JOIN_KAT[AESFH_JOIN_LEN] = {
    0x70,0x3b,0x91,0x74,0x28,0xb3,0xec,0x0b,0x03,0xbe,0x0a,0x50,0xa6,0x5a,0x33,0x79,
    0xc8,0xf8,0xfb,0x6b,0x34,0x8b,0x03,0x66,0x43,0x24,0xa0,0xbf,0xce,0x1e,0x09,0xb3,
    0xa4,0x7a,0xc0,0x30,0x0c,0xca,0x61,0xd9,0x5e,0xbd,0x2f,0xde,0x44,0x20,0x90,0xa1,
    0xfd,0xc6 };
#define SESSION 0x1A2B3C4Du
#define FLAGS   0x01u
#define JOINER  0x123456u
#define INDEX   0x0203u

int main(void)
{
    uint8_t kp[32], root[32], w[AESFH_JOIN_LEN], got[32]; uint16_t gi;
    unsigned i;
    for (i = 0; i < 32; i++) { kp[i] = (uint8_t)(i * 29 + 7); root[i] = (uint8_t)(i * 37 + 11); }

    printf("group wrap (the SIV with an empty AD):\n");
    { uint8_t cpriv[32], mpriv[32], mpub[32], cpub[32], r[32], g[AESFH_WRAP_LEN], out[32];
      for (i = 0; i < 32; i++) { cpriv[i] = (uint8_t)(0x40 + i); mpriv[i] = (uint8_t)(0x90 + 3 * i); r[i] = (uint8_t)(i ^ 0x5a); }
      aesfh_pubkey(mpub, mpriv); aesfh_pubkey(cpub, cpriv);
      aesfh_group_wrap(g, r, cpriv, mpub);
      ck(memcmp(g, GROUP_KAT, sizeof g) == 0, "group wrap = the pinned vector (the original construction's bytes)");
      ck(aesfh_group_unwrap(out, g, mpriv, cpub) == 1 && memcmp(out, r, 32) == 0, "group unwrap opens it"); }

    printf("join wrap:\n");
    ck(aesfh_join_wrap(w, kp, SESSION, FLAGS, JOINER, root, INDEX) == 0, "join wrap accepts a 24-bit DMR ID");
    ck(memcmp(w, JOIN_KAT, sizeof w) == 0, "join wrap = the pinned vector (the specification's bytes)");
    memset(got, 0, sizeof got); gi = 0;
    ck(aesfh_join_unwrap(got, &gi, w, kp, SESSION, FLAGS, JOINER) == 1 && memcmp(got, root, 32) == 0 && gi == INDEX,
       "join unwrap returns the root and the member index");
    { uint8_t w2[AESFH_JOIN_LEN];
      aesfh_join_wrap(w2, kp, SESSION, FLAGS, JOINER, root, INDEX);
      ck(memcmp(w, w2, sizeof w) == 0, "deterministic: the same inputs give the same bytes (a re-aired CONFIRM)"); }

    /* each field the wrap is bound to; a refusal must leave the outputs untouched */
    { uint8_t z[32]; memset(z, 0xA5, sizeof z); memcpy(got, z, 32); gi = 0x7777u;
      ck(aesfh_join_unwrap(got, &gi, w, kp, SESSION, FLAGS, JOINER + 1u) == 0 && memcmp(got, z, 32) == 0 && gi == 0x7777u,
         "another joiner's DMR ID is refused, and nothing is written");
      ck(aesfh_join_unwrap(got, &gi, w, kp, SESSION, FLAGS ^ 1u, JOINER) == 0, "another flags byte is refused");
      ck(aesfh_join_unwrap(got, &gi, w, kp, SESSION + 1u, FLAGS, JOINER) == 0, "another session is refused");
      { uint8_t kq[32]; memcpy(kq, kp, 32); kq[31] ^= 0x80;
        ck(aesfh_join_unwrap(got, &gi, w, kq, SESSION, FLAGS, JOINER) == 0, "another K_pake is refused"); }
      { int all = 1; unsigned b;
        for (b = 0; b < 8u * AESFH_JOIN_LEN; b++) {
            uint8_t t[AESFH_JOIN_LEN]; memcpy(t, w, sizeof t); t[b >> 3] ^= (uint8_t)(1u << (b & 7u));
            if (aesfh_join_unwrap(got, &gi, t, kp, SESSION, FLAGS, JOINER) != 0) all = 0; }
        ck(all, "every single-bit change of the 50 wrapped bytes is refused"); }
      ck(memcmp(got, z, 32) == 0 && gi == 0x7777u, "...and no refusal wrote the root or the index"); }

    /* the DMR ID is a 24-bit field: values that are not DMR IDs are refused, not truncated into another's AD */
    ck(aesfh_join_wrap(w, kp, SESSION, FLAGS, 0u, root, INDEX) == -1, "DMR ID 0 is refused by wrap");
    ck(aesfh_join_wrap(w, kp, SESSION, FLAGS, 0x1000000u | JOINER, root, INDEX) == -1, "a 25-bit ID is refused by wrap");
    aesfh_join_wrap(w, kp, SESSION, FLAGS, JOINER, root, INDEX);
    ck(aesfh_join_unwrap(got, &gi, w, kp, SESSION, FLAGS, 0x1000000u | JOINER) == 0, "...and by unwrap");

    printf("generic SIV:\n");
    { uint8_t kek[AESFH_KEK_LEN], a[AESFH_JOIN_PT], b[AESFH_JOIN_PT], wa[AESFH_JOIN_LEN], wb[AESFH_JOIN_LEN], o[AESFH_JOIN_PT];
      const uint8_t ad[5] = { 1, 2, 3, 4, 5 }, ad2[5] = { 1, 2, 3, 4, 4 }, ad3[4] = { 1, 2, 3, 4 };
      int reuse = 1;
      for (i = 0; i < sizeof kek; i++) kek[i] = (uint8_t)(i * 13 + 1);
      for (i = 0; i < sizeof a; i++) { a[i] = (uint8_t)(i * 3); b[i] = (uint8_t)(i * 3 + 0x41); }
      aesfh_siv_wrap(wa, kek, ad, sizeof ad, a, sizeof a); aesfh_siv_wrap(wb, kek, ad, sizeof ad, b, sizeof b);
      for (i = 0; i < sizeof a; i++) if ((uint8_t)(wa[i] ^ wb[i]) != (uint8_t)(a[i] ^ b[i])) reuse = 0;
      ck(!reuse, "two secrets under one KEK do not share keystream");
      ck(aesfh_siv_unwrap(o, kek, ad, sizeof ad, wa, sizeof a) == 1 && memcmp(o, a, sizeof a) == 0, "it opens under its AD");
      ck(aesfh_siv_unwrap(o, kek, ad2, sizeof ad2, wa, sizeof a) == 0, "a different AD is refused");
      ck(aesfh_siv_unwrap(o, kek, ad3, sizeof ad3, wa, sizeof a) == 0, "a shorter AD is refused");
      ck(aesfh_siv_unwrap(o, kek, NULL, 0, wa, sizeof a) == 0, "no AD is refused");
      { uint8_t ip[AESFH_JOIN_LEN]; memcpy(ip, a, sizeof a);
        aesfh_siv_wrap(ip, kek, ad, sizeof ad, ip, sizeof a);                   /* out aliasing pt is allowed */
        ck(memcmp(ip, wa, sizeof ip) == 0, "wrap in place (out = pt) gives the same bytes"); }
      { uint8_t big[AESFH_SIV_MAX + 16u]; memset(big, 0, sizeof big);
        ck(aesfh_siv_wrap(big, kek, ad, sizeof ad, big, AESFH_SIV_MAX) == -1, "pt + ad over AESFH_SIV_MAX is refused by wrap");
        ck(aesfh_siv_unwrap(big, kek, ad, sizeof ad, big, AESFH_SIV_MAX) == 0, "...and by unwrap"); } }

    printf("join over SPAKE2:\n");
    { spake2_ctx A, B; uint8_t xa[32], xb[32], ka[32], kb[32], net[32], out[32]; uint16_t idx = 0;
      for (i = 0; i < 32; i++) { xa[i] = (uint8_t)(i * 11 + 5); xb[i] = (uint8_t)(i * 17 + 9); net[i] = (uint8_t)(i * 7 + 3); }
      spake2_start(&A, 0, (const uint8_t *)"482915", 6, xa);
      spake2_start(&B, 1, (const uint8_t *)"482915", 6, xb);
      ck(spake2_finish(ka, &A, 0, B.T) == 0 && spake2_finish(kb, &B, 1, A.T) == 0 && memcmp(ka, kb, 32) == 0,
         "master and joiner agree K_pake from the same code");
      aesfh_join_wrap(w, ka, SESSION, FLAGS, JOINER, net, 2u);
      ck(aesfh_join_unwrap(out, &idx, w, kb, SESSION, FLAGS, JOINER) == 1 && memcmp(out, net, 32) == 0 && idx == 2u,
         "the joiner receives the master's existing root and its index");
      ck(memcmp(out, kb, 32) != 0, "...which is not K_pake (the net is not re-rooted)");
      spake2_start(&B, 1, (const uint8_t *)"482916", 6, xb);
      ck(spake2_finish(kb, &B, 1, A.T) == 0 && aesfh_join_unwrap(out, &idx, w, kb, SESSION, FLAGS, JOINER) == 0,
         "a joiner with a wrong code opens nothing"); }

    printf("join v2 (#129, K_pake | ss_kem):\n");
    { /* the pinned vector: Python's `cryptography` (HKDF-SHA256, AES-CMAC, AES-CTR) on the specification in kex.h, the
       * same independent implementation that reproduces JOIN_KAT above byte for byte; ss = 53i + 19 */
      static const uint8_t JOIN2_KAT[AESFH_JOIN_LEN] = {
        0x5e,0x7f,0xaf,0xbd,0x73,0x32,0x2f,0x5e,0x2e,0xdd,0x04,0x84,0x39,0x5b,0x00,0x10,
        0x39,0x76,0x20,0x20,0xfa,0x91,0x5b,0xf7,0xf0,0x06,0x13,0x3a,0x28,0x76,0x99,0x16,
        0x20,0xfd,0xc0,0xf3,0x99,0x19,0x0a,0xc8,0x5d,0x49,0x35,0x25,0x18,0x56,0x99,0xe4,
        0x25,0xc1 };
      uint8_t ss[32], ss2[32], w2[AESFH_JOIN_LEN], w1[AESFH_JOIN_LEN];
      for (i = 0; i < 32; i++) ss[i] = (uint8_t)(i * 53 + 19);
      memcpy(ss2, ss, 32); ss2[0] ^= 1;
      ck(aesfh_join_wrap2(w2, kp, ss, SESSION, FLAGS, JOINER, root, INDEX) == 0 && memcmp(w2, JOIN2_KAT, sizeof w2) == 0,
         "join v2 = the pinned vector (the specification's bytes)");
      memset(got, 0, sizeof got); gi = 0;
      ck(aesfh_join_unwrap2(got, &gi, w2, kp, ss, SESSION, FLAGS, JOINER) == 1 && memcmp(got, root, 32) == 0 && gi == INDEX,
         "join v2 unwrap returns the root and the member index");
      ck(aesfh_join_unwrap2(got, &gi, w2, kp, ss2, SESSION, FLAGS, JOINER) == 0,
         "ss: a different ML-KEM secret opens nothing (K_pake alone is not enough)");
      { uint8_t kq[32]; memcpy(kq, kp, 32); kq[5] ^= 1;
        ck(aesfh_join_unwrap2(got, &gi, w2, kq, ss, SESSION, FLAGS, JOINER) == 0,
           "a different K_pake opens nothing (the ML-KEM secret alone is not enough)"); }
      aesfh_join_wrap(w1, kp, SESSION, FLAGS, JOINER, root, INDEX);
      ck(aesfh_join_unwrap2(got, &gi, w1, kp, ss, SESSION, FLAGS, JOINER) == 0 &&
         aesfh_join_unwrap(got, &gi, w2, kp, SESSION, FLAGS, JOINER) == 0,
         "a v1 wrap does not open as v2, nor v2 as v1 (the label separates them)");
      ck(aesfh_join_unwrap2(got, &gi, w2, kp, ss, SESSION, FLAGS, JOINER + 1u) == 0,
         "another joiner's DMR ID is refused under v2 as well"); }

    printf("%s\n", fails ? "SELFTEST FAILED" : "siv wrap: all checks pass");
    return fails != 0;
}

/* test_pqpair — the hybrid pairing's root (pqpair.c, #129): SPAKE2 AND ML-KEM-1024, over the whole transcript.
 *   - the root matches its specification byte for byte (a vector computed independently with Python's `cryptography`
 *     HKDF-SHA256 from pqpair.h's formula: t_a = 3i+1, t_b = 5i+2, H(ek) = 7i+3, H(ct) = 11i+4, k = 13i+5, ss = 53i+19);
 *   - ss:   the ML-KEM secret changes the root (an attacker with only the SPAKE2 key — a recorded pairing and a discrete-log
 *           solver — cannot derive it);
 *   - k:    the SPAKE2 key changes the root (ML-KEM alone is not enough either);
 *   - transcript: H(ek) and H(ct) each change it, and so does swapping the SPAKE2 elements (a substituted ek or ct
 *           gives the two sides different roots, which key confirmation refuses).
 * Fault injection (R-C3, the Makefile): -DPQPAIR_FAULT_NO_SS must FAIL this test in its 'ss:' check, and
 * -DPQPAIR_FAULT_NO_TRANSCRIPT in its 'transcript:' check. */
#include <stdio.h>
#include <string.h>
#include "pqpair.h"

static int fails = 0;
static void ck(int c, const char *w) { if (c) printf("  ok    %s\n", w); else { printf("  FAIL  %s\n", w); fails++; } }

static const uint8_t ROOT_KAT[32] = {
    0x1c,0x9c,0x48,0xe6,0x66,0xb6,0xf4,0xce,0x33,0x1e,0xa3,0x81,0x8c,0xce,0xae,0x84,
    0xf3,0xa3,0x6a,0x9d,0xe8,0xdc,0x79,0x04,0xae,0xcd,0x3e,0xd1,0x89,0x30,0xa4,0x3b };

int main(void) {
    uint8_t ta[32], tb[32], ekh[32], cth[32], k[32], ss[32], r[32], r2[32], t[32];
    unsigned i;
    for (i = 0; i < 32; i++) {
        ta[i] = (uint8_t)(i * 3 + 1); tb[i] = (uint8_t)(i * 5 + 2); ekh[i] = (uint8_t)(i * 7 + 3);
        cth[i] = (uint8_t)(i * 11 + 4); k[i] = (uint8_t)(i * 13 + 5); ss[i] = (uint8_t)(i * 53 + 19);
    }
    printf("hybrid pairing root v4:\n");
    aesfh_pair_root_v4(r, ta, tb, ekh, cth, k, ss);
    ck(memcmp(r, ROOT_KAT, 32) == 0, "root = the pinned vector (the specification's bytes)");
    aesfh_pair_root_v4(r2, ta, tb, ekh, cth, k, ss);
    ck(memcmp(r, r2, 32) == 0, "deterministic: both sides of one exchange derive the same root");

    memcpy(t, ss, 32); t[31] ^= 0x80; aesfh_pair_root_v4(r2, ta, tb, ekh, cth, k, t);
    ck(memcmp(r, r2, 32) != 0, "ss: the ML-KEM secret changes the root (the SPAKE2 key alone does not give it)");
    memcpy(t, k, 32); t[0] ^= 1; aesfh_pair_root_v4(r2, ta, tb, ekh, cth, t, ss);
    ck(memcmp(r, r2, 32) != 0, "k: the SPAKE2 key changes the root (the ML-KEM secret alone does not give it)");

    memcpy(t, ekh, 32); t[9] ^= 4; aesfh_pair_root_v4(r2, ta, tb, t, cth, k, ss);
    ck(memcmp(r, r2, 32) != 0, "transcript: H(ek) is bound (a substituted ek gives another root)");
    memcpy(t, cth, 32); t[17] ^= 2; aesfh_pair_root_v4(r2, ta, tb, ekh, t, k, ss);
    ck(memcmp(r, r2, 32) != 0, "transcript: H(ct) is bound (a substituted ct gives another root)");
    aesfh_pair_root_v4(r2, tb, ta, ekh, cth, k, ss);
    ck(memcmp(r, r2, 32) != 0, "the two SPAKE2 elements are ordered (A's first)");

    printf("%s\n", fails ? "SELFTEST FAILED" : "pqpair: all checks pass");
    return fails != 0;
}

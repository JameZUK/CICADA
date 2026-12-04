/* test_kdf_v2 — the voice key v2 (derive.h aesfh_session_init_v2): the sender's DMR ID in the derivation.
 *
 * What this proves:
 *   - known answers: the 64-byte key block and the CTR keystream for two senders, computed independently with Python's
 *     hmac/hashlib (RFC 5869) and the `cryptography` package's AES-CTR, pinned here;
 *   - two senders with the SAME key, slot and IV get unrelated keystream: no 16-byte block of one sender's first 64
 *     frames equals any block of the other's, and IDs one apart differ;
 *   - v1 and v2 differ for the same inputs (a v1 receiver does not open a v2 sender), while slot and IV still key v2;
 *   - an unknown sender (0) or an ID above 24 bits is refused, and the session is wiped so no earlier key survives.
 * Fault injection (R-C3, the Makefile): -DKDF2_FAULT_NO_SENDER (the sender left out of the info) must FAIL this test,
 * in a "sender:" check. */
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include "derive.h"

static int fails = 0;
static void ck(int c, const char *w)
{ if (c) printf("  ok    %s\n", w); else { printf("  FAIL  %s\n", w); fails++; } }

#define SLOT   0x1A2B3C4D5Eull
#define IV     0x80001000u                 /* role 1, over 1, superframe 0 */
#define SND_A  0x2345ABu
#define SND_B  0x2345ACu

static const uint8_t OKM_A[64] = {
    0x51,0xb8,0x2c,0x45,0xb8,0xb6,0x22,0x2b,0x5b,0xcb,0x74,0xca,0xdd,0x36,0x5b,0x1a,
    0x19,0xa6,0x14,0xa8,0x25,0x82,0x62,0xa2,0x84,0x6a,0xdf,0xb6,0xd7,0x6f,0x64,0xe7,
    0x2d,0xa6,0xdd,0x6e,0xf2,0xb4,0x84,0xf8,0x8b,0x09,0xd8,0x38,0x90,0x41,0x59,0xe0,
    0xbd,0x1a,0xa4,0x94,0x95,0xfd,0x26,0x69,0x6b,0xef,0x35,0x70,0xbf,0x6a,0x9c,0x57 };
static const uint8_t KS_A_F0[32] = {
    0xf4,0x5e,0xbd,0x3f,0xd6,0x98,0x61,0xa7,0xec,0x54,0x53,0x40,0xe2,0x51,0xb7,0xec,
    0x47,0xf4,0x77,0xcc,0x59,0x63,0x91,0x3c,0xdd,0x5c,0x9e,0x2d,0x15,0x65,0x29,0x75 };
static const uint8_t KS_A_F17[16] = {
    0x59,0x3a,0xd2,0xd9,0xa3,0x1d,0xa6,0xf6,0x74,0xf0,0x65,0x1b,0xe8,0x13,0x27,0x55 };
static const uint8_t OKM_B[64] = {
    0x11,0x4b,0x1d,0xe6,0x5e,0x4c,0xbd,0x7f,0x0e,0x45,0x4a,0x09,0xc3,0xe2,0xfd,0x30,
    0x99,0xd8,0xc8,0x60,0x39,0x60,0x1e,0x77,0x9b,0x8b,0x80,0xfb,0x8b,0xc3,0x06,0xcd,
    0x2b,0xc2,0xfd,0x87,0xc6,0x88,0xa9,0xe2,0xbd,0x98,0xe4,0xf8,0xf1,0xbd,0x5b,0xc6,
    0x0f,0x6e,0xa1,0xa5,0x28,0x01,0xec,0x3a,0xf0,0x45,0xed,0xf5,0xda,0xec,0xb0,0x49 };
static const uint8_t KS_B_F0[32] = {
    0x0e,0x57,0xdc,0xf8,0xc3,0x59,0x4f,0x00,0x1e,0x4f,0xdd,0x20,0xd6,0xb9,0x7f,0xb4,
    0xb6,0xe1,0x6e,0xf7,0x6f,0xc8,0xab,0x45,0x67,0x9c,0xc4,0x43,0xce,0x24,0xbb,0x58 };

static void keystream(const aesfh_session *s, uint32_t frame, uint8_t *out, size_t n)
{ memset(out, 0, n); aesfh_frame_crypt(s, frame, out, out, n); }

#define FRAMES 64u
int main(void)
{
    uint8_t key[32], ks[32];
    aesfh_session a, b, v1, t;
    unsigned i, j;
    for (i = 0; i < 32; i++) key[i] = (uint8_t)(i * 19 + 3);

    printf("known answers:\n");
    ck(aesfh_session_init_v2(&a, key, SLOT, IV, SND_A) == 0, "sender A: derived");
    /* aes256_init keeps the key itself as the first 32 bytes of the schedule */
    ck(memcmp(a.enc.rk, OKM_A, 32) == 0 && memcmp(a.mac.rk, OKM_A + 32, 32) == 0, "sender: A's key block = the vector");
    keystream(&a, 0, ks, 32);  ck(memcmp(ks, KS_A_F0, 32) == 0, "sender: A's frame 0 keystream (2 blocks) = the vector");
    keystream(&a, 17, ks, 16); ck(memcmp(ks, KS_A_F17, 16) == 0, "sender: A's frame 17 keystream = the vector");
    ck(aesfh_session_init_v2(&b, key, SLOT, IV, SND_B) == 0, "sender B: derived");
    ck(memcmp(b.enc.rk, OKM_B, 32) == 0 && memcmp(b.mac.rk, OKM_B + 32, 32) == 0, "sender: B's key block = the vector");
    keystream(&b, 0, ks, 32);  ck(memcmp(ks, KS_B_F0, 32) == 0, "sender: B's frame 0 keystream = the vector");
    ck(a.tx_nonce == IV && a.time_slot == SLOT, "the session carries the IV and slot it was keyed for");

    printf("two senders, the same IV:\n");
    { static uint8_t ka[FRAMES][16], kb[FRAMES][16]; int clash = 0;
      for (i = 0; i < FRAMES; i++) { keystream(&a, i, ka[i], 16); keystream(&b, i, kb[i], 16); }
      for (i = 0; i < FRAMES; i++) for (j = 0; j < FRAMES; j++) if (memcmp(ka[i], kb[j], 16) == 0) clash = 1;
      ck(!clash, "sender: no keystream block of A's 64 frames equals any of B's (IDs one apart)"); }
    { int distinct = 1; uint8_t k0[16], k1[16];
      for (i = 0; i < 24u; i++) {                                    /* every single-bit change of the 24-bit ID */
          uint32_t id = SND_A ^ (1u << i);
          if (id == 0u) continue;
          aesfh_session_init_v2(&t, key, SLOT, IV, id); keystream(&t, 0, k1, 16);
          keystream(&a, 0, k0, 16);
          if (memcmp(k0, k1, 16) == 0) distinct = 0; }
      ck(distinct, "sender: every one-bit change of the sender's ID changes the keystream"); }

    printf("v1 and v2:\n");
    aesfh_session_init(&v1, key, SLOT, IV);
    { uint8_t k1[16], k2[16]; keystream(&v1, 0, k1, 16); keystream(&a, 0, k2, 16);
      ck(memcmp(k1, k2, 16) != 0 && memcmp(v1.enc.rk, a.enc.rk, 32) != 0, "v1 and v2 differ for the same key, slot and IV"); }
    { uint8_t k1[16], k2[16];
      aesfh_session_init_v2(&t, key, SLOT + 1u, IV, SND_A); keystream(&t, 0, k1, 16); keystream(&a, 0, k2, 16);
      ck(memcmp(k1, k2, 16) != 0, "another slot gives another key");
      aesfh_session_init_v2(&t, key, SLOT, IV + 1u, SND_A); keystream(&t, 0, k1, 16);
      ck(memcmp(k1, k2, 16) != 0, "another IV gives another key");
      aesfh_session_init_v2(&t, key, SLOT, IV, SND_A); keystream(&t, 0, k1, 16);
      ck(memcmp(k1, k2, 16) == 0, "deterministic: the same inputs give the same key (sender and receiver agree)"); }

    printf("refusals:\n");
    { static const uint8_t zero[sizeof(aesfh_session)];
      t = a; ck(aesfh_session_init_v2(&t, key, SLOT, IV, 0u) == -1, "an unknown sender (0) is refused");
      ck(memcmp(&t, zero, sizeof t) == 0, "...and the session is wiped (A's key does not survive in it)");
      t = a; ck(aesfh_session_init_v2(&t, key, SLOT, IV, 0x1000000u | SND_A) == -1, "an ID above 24 bits is refused");
      ck(memcmp(&t, zero, sizeof t) == 0, "...and the session is wiped");
      ck(aesfh_session_init_v2(&t, key, SLOT, IV, 0xFFFFFFu) == 0, "the largest 24-bit ID is accepted"); }

    printf("%s\n", fails ? "SELFTEST FAILED" : "kdf v2: all checks pass");
    return fails != 0;
}

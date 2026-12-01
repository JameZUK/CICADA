/* test_replay — what AESFH actually does and does not guarantee about FRESHNESS.
 *
 * WHY. Per-frame integrity is NOT a CMAC tag carried in-band: aesfh_frame_tag exists and is exercised
 * by the demos and test_interop, but voice_session.c NEVER CALLS IT. The live voice path is
 * unauthenticated AES-256-CTR.
 *
 * That is not a simple omission, and this test exists so the real position is a recorded fact rather
 * than an argument: an 8-byte tag cannot ride in a 49-bit AMBE payload that also carries the MI
 * nibble. Voice authentication/replay protection is design work, not something that ships (README.md).
 * Unauthenticated CTR for voice is also what DMR/P25 do, for the same reason.
 *
 * The three properties below are measured, not asserted. Nothing here is a vulnerability report: it
 * is the threat model, made executable so it cannot drift from the code.
 */
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include "derive.h"
#include "mi.h"

int main(void)
{
    uint8_t seed[32];
    for (int i = 0; i < 32; i++) seed[i] = (uint8_t)(0x3C ^ i);
    int fail = 0;
    const uint8_t voice[9] = {0x11,0x22,0x33,0x44,0x55,0x66,0x77,0x88,0x99};

    /* ── 1. WITHIN one over: a replayed superframe decrypts identically. No freshness check. ── */
    aesfh_session s;
    aesfh_session_init(&s, seed, 1000u, 0xA1B2C3D4u);
    uint8_t ct[9], p1[9], p2[9];
    uint32_t idx = aesfh_mi_frame_index(7, 3);
    aesfh_frame_crypt(&s, idx, voice, ct, 9);
    aesfh_frame_crypt(&s, idx, ct, p1, 9);      /* legitimate receive  */
    aesfh_frame_crypt(&s, idx, ct, p2, 9);      /* the SAME burst again */
    printf("1. replay within an over decrypts to the same plaintext : %s\n",
           (!memcmp(p1, voice, 9) && !memcmp(p2, voice, 9)) ? "YES — no cryptographic replay bar" : "no");
    if (memcmp(p1, voice, 9) || memcmp(p2, voice, 9)) { printf("   ⛔ premise wrong\n"); fail = 1; }

    /* ── 2. ACROSS overs: the nonce is fresh per key-down, so a replay into a new over fails ── */
    aesfh_session s2;
    aesfh_session_init(&s2, seed, 1000u, 0xA1B2C3D5u);   /* next PTT: different nonce */
    uint8_t p3[9];
    aesfh_frame_crypt(&s2, idx, ct, p3, 9);
    printf("2. the SAME burst replayed into the NEXT over decrypts to : %s\n",
           memcmp(p3, voice, 9) ? "garbage — fresh nonce blocks cross-over replay" : "the ORIGINAL VOICE");
    if (!memcmp(p3, voice, 9)) { printf("   ⛔ a fresh nonce must change the keystream\n"); fail = 1; }

    /* ── 3. the FREQUENCY HOP gives incidental replay resistance the cipher does not ──
     * The channel is aesfh_hop_index(local seed, local RTC) — NOTHING on the air feeds it. A
     * recording replayed at a different wall-clock time lands on a channel the receiver is not on. */
    uint32_t agree = 0, trials = 0;
    for (uint32_t t = 1000; t < 3000; t += 7) {
        uint32_t now   = aesfh_hop_index(seed, t / 30u, t / 8u, 64);
        uint32_t later = aesfh_hop_index(seed, (t + 60u) / 30u, (t + 60u) / 8u, 64);  /* +1 min */
        if (now == later) agree++;
        trials++;
    }
    printf("3. a recording replayed 60 s later lands on the same channel : %.1f%% of the time "
           "(1/N = %.1f%% is chance)\n", 100.0 * agree / trials, 100.0 / 64.0);
    if (agree * 20 > trials) { printf("   ⛔ far above chance — the hop is not moving\n"); fail = 1; }

    printf("\nSUMMARY — AESFH voice provides CONFIDENTIALITY, not AUTHENTICITY or FRESHNESS.\n"
           "  * an attacker cannot read voice without the seed (that is the charter's goal)\n"
           "  * an attacker CAN replay a captured burst within the same over, and CTR is malleable:\n"
           "    flipping a ciphertext bit flips the plaintext bit (corrupts audio; cannot forge speech)\n"
           "  * a fresh per-PTT nonce blocks replay ACROSS overs, and the frequency hop makes replay at\n"
           "    a later time land on the wrong channel — incidental, not a cryptographic guarantee\n"
           "  * adding a MAC is README design work; an 8-byte tag does not fit a 49-bit AMBE payload\n");
    printf("\n%s\n", fail ? "SELFTEST FAILED" : "freshness properties: as documented");
    return fail;
}

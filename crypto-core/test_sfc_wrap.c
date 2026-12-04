/* test_sfc_wrap — the v3 over's IV space is 12 bits of superframe; at its end the TX must STOP, not carry.
 *
 * It must exercise v3 itself (a model of the retired v1 counter would pass whatever v3 does). v3 keys each superframe
 * from its IV:
 *     IV_sf = role<<31 | over<<12 | sf        (voice.inc.c v3_next_iv0; +1 per superframe, aesfh_iv_advance)
 * so superframe 0xFFF's successor would be IV_0 of the NEXT over index: that over's keystream, reused. 4096 x 360 ms
 * = 1474.6 s of continuous key-down. The PA interlock (MP_PA_INTERLOCK_S, 300 s) keeps it out of reach — 4.9x —
 * and check_keydown_caps.py enforces that in the build; this test proves the CRYPTO side holds on its own:
 *   1. through superframe 0xFFF the IV advances by exactly +1 and never leaves its over;
 *   2. the next superframe does NOT become (over+1)<<12 — the TX is exhausted and emits zeros, no keystream;
 *   3. control: that keystream really would be the next over's (so the refusal is load-bearing, not cosmetic).
 * Fault injection: -DAESFH_V3_FAULT_IV_CARRY removes the stop; this test must FAIL (the Makefile proves it). */
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include "derive.h"
#include "mi.h"
#include "voice_session.h"

#define SF_MS 360u
#define TALKER 0x2345ABu   /* the transmitter's DMR ID: the voice key's sender (synthetic) */

int main(void)
{
    uint8_t seed[32];
    for (int i = 0; i < 32; i++) seed[i] = (uint8_t)(0x5A ^ i);
    const uint32_t over = 0x1234u, role = 1u;
    const uint32_t iv0 = (role << 31) | (over << 12), next_iv0 = (role << 31) | ((over + 1u) << 12);
    int fail = 0;

    aesfh_voice_tx tx;
    aesfh_voice_tx_start_v3(&tx, seed, 777u, iv0, TALKER);
    uint8_t sf[AESFH_SUBFRAME_BYTES];
    uint32_t n_sf = 0, bad_adv = 0;
    for (uint32_t s = 0; s < 4096u * AESFH_SUBFRAMES; s++) {
        uint32_t before = tx.v3_iv;
        memset(sf, 0x55, sizeof sf);
        aesfh_voice_tx_subframe(&tx, sf);
        if (tx.sub == 0) { n_sf++; if (!tx.exhausted && tx.v3_iv != before + 1u) bad_adv++; }
        if (tx.v3_iv == next_iv0) { printf("  ⛔ superframe %u carried into the NEXT over's IV_0 %08x\n", n_sf, next_iv0); fail = 1; break; }
    }
    printf("4096 superframes = %.1f s of key-down; last IV %08x (over %u, sf %u), exhausted=%u\n",
           4096u * SF_MS / 1000.0, tx.v3_iv, (tx.v3_iv >> 12) & 0x7FFFFu, tx.v3_iv & 0xFFFu, tx.exhausted);
    if (bad_adv) { printf("  ⛔ %u superframes did not advance by exactly +1\n", bad_adv); fail = 1; }
    if (!tx.exhausted || tx.v3_iv != (iv0 | 0xFFFu)) { printf("  ⛔ expected exhausted at IV %08x\n", iv0 | 0xFFFu); fail = 1; }

    /* 2. after exhaustion every sub-frame is zeros: no keystream goes out at all */
    memset(sf, 0xA7, sizeof sf);
    aesfh_voice_tx_subframe(&tx, sf);
    { int z = 1; for (unsigned i = 0; i < sizeof sf; i++) if (sf[i]) z = 0;
      printf("sub-frame after exhaustion is all zeros: %s\n", z ? "yes" : "NO");
      if (!z) fail = 1; }

    /* 3. control: the keystream the carry WOULD have used is exactly the next over's superframe 0 */
    aesfh_voice_tx a, b;
    aesfh_voice_tx_start_v3(&a, seed, 777u, next_iv0, TALKER);
    /* the successor comes from THE advance (aesfh_iv_advance, mi.c): writing `iv0 + 0x1000` here would restate the
     * arithmetic it is meant to check, and the control could not fail. */
    if (aesfh_iv_advance(iv0 | 0xFFFu) != next_iv0) { printf("  ⛔ the advance does not carry into the next over — re-read mi.c\n"); fail = 1; }
    aesfh_session_init_v2(&b.ses, seed, 777u, aesfh_iv_advance(iv0 | 0xFFFu), TALKER);
    { uint8_t ka[9] = {0}, kb[9] = {0}, z9[9] = {0};
      aesfh_frame_crypt(&a.ses, 0, z9, ka, 9); aesfh_frame_crypt(&b.ses, 0, z9, kb, 9);
      printf("control: (IV 0xFFF)+1 keys exactly like the next over's IV_0: %s\n", memcmp(ka, kb, 9) == 0 ? "yes" : "NO");
      if (memcmp(ka, kb, 9) != 0) { printf("  ⛔ the premise is wrong — re-read the IV layout\n"); fail = 1; } }

    printf("\n%s\n", fail ? "SELFTEST FAILED" : "v3 IV space: the over stops at superframe 0xFFF, no carry, no reuse");
    return fail;
}

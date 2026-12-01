/* test_iv_advance — the KAT for the v3 word codec + advance + 2-of-2 lock primitive.
 *
 * Proves the single-superframe carriage the advancing-IV design rests on:
 *   1. the advance is deterministic (IV_sf = IV_0 + sf) and lives in one place (aesfh_iv_advance);
 *   2. aesfh_iv_encode -> 18 nibbles -> aesfh_iv_decode round-trips the IV exactly, 0 errors;
 *   3. a light corruption (within the Golay(24,12,8) budget) is CORRECTED -> the right IV, errors>0;
 *   4. the CRC4 REJECTS Golay mis-corrections: the single-window false-accept rate on random nibbles
 *      is low (a few %), so a lone clean window is a trustworthy CANDIDATE (not yet an accept);
 *   5. the RX 2-of-2 advance-consistency (cand == aesfh_iv_advance(accepted)) drives the false-accept
 *      to ~0 — the real cold-lock gate. A true consecutive pair locks; random pairs do not.
 *
 * R-C3 fault injection (separate make target): build with AESFH_IV_NOCRC. crc4_iv() then returns 0, so
 * the CRC no longer rejects mis-corrections and the single-window false-accept rate SPIKES -> test 4's
 * bound is breached -> the KAT fails, proving the CRC is load-bearing.
 */
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include "mi.h"

static uint32_t rng_state = 0x1234abcdu;
static uint32_t xr(void) { uint32_t x = rng_state; x ^= x<<13; x ^= x>>17; x ^= x<<5; return rng_state = x; }
static void rand_nib(uint8_t nib[AESFH_MI_NIBBLES]) { for (int i=0;i<AESFH_MI_NIBBLES;i++) nib[i]=(uint8_t)(xr()&0xf); }

/* flip `n` random info bits by toggling random nibble bits (models channel errors on the bearer). */
static void corrupt(uint8_t nib[AESFH_MI_NIBBLES], int n)
{
    for (int i=0;i<n;i++) { int p = xr()%AESFH_MI_NIBBLES; nib[p] ^= (uint8_t)(1u << (xr()&3)); }
}

int main(void)
{
    int fail = 0;

    /* 1. advance is deterministic and is the counter the reuse KAT assumed. */
    {
        uint32_t iv0 = 0xC0FFEE00u, iv = iv0;
        int ok = 1;
        for (uint32_t sf=0; sf<1000; sf++) { if (iv != iv0 + sf) { ok=0; break; } iv = aesfh_iv_advance(iv); }
        if (!ok || aesfh_iv_advance(0xffffffffu) != 0) { printf("  FAIL: advance not IV_0+sf / wrap\n"); fail=1; }
        else printf("  ok: advance is IV_0+sf, wraps cleanly (one definition)\n");
    }

    /* 2. clean round-trip for a spread of IVs. */
    {
        int ok = 1;
        uint32_t ivs[] = {0, 1, 0xffffffffu, 0xA1B2C3D4u, 0x0000FFFFu, 0x80000000u, 0x5555AAAAu};
        for (unsigned t=0; t<sizeof(ivs)/sizeof(ivs[0]); t++) {
            uint8_t nib[AESFH_MI_NIBBLES]; uint32_t got=0xDEADu; int errs=-1;
            aesfh_iv_encode(ivs[t], nib);
            if (aesfh_iv_decode(nib, &got, &errs) != 0 || got != ivs[t] || errs != 0) { ok=0; printf("    iv %08x -> got %08x errs %d\n", ivs[t], got, errs); }
        }
        if (!ok) { printf("  FAIL: clean round-trip\n"); fail=1; } else printf("  ok: encode->decode round-trips every IV, 0 errors\n");
    }

    /* 3. a light corruption is CORRECTED to the right IV (Golay budget), not rejected. */
    {
        int recovered=0, total=0;
        for (uint32_t t=0; t<2000; t++) {
            uint32_t iv = xr(); uint8_t nib[AESFH_MI_NIBBLES];
            aesfh_iv_encode(iv, nib);
            corrupt(nib, 1);                       /* 1 flipped bit: well within Golay(24,12,8) */
            uint32_t got=0; int errs=0;
            total++;
            if (aesfh_iv_decode(nib, &got, &errs) == 0 && got == iv) recovered++;
        }
        /* one bit lands in one of the three codewords; Golay corrects <=3 -> essentially all recover */
        if (recovered < total*0.98) { printf("  FAIL: 1-bit corruption not corrected (%d/%d)\n", recovered, total); fail=1; }
        else printf("  ok: 1-bit channel errors corrected -> right IV (%d/%d)\n", recovered, total);
    }

    /* 4. CRC rejects Golay mis-corrections: single-window false-accept on RANDOM nibbles is low. */
    {
        const int N = 20000; int accept = 0, wrong_iv = 0;
        (void)wrong_iv;
        for (int i=0;i<N;i++) {
            uint8_t nib[AESFH_MI_NIBBLES]; rand_nib(nib);
            uint32_t got=0; int errs=0;
            if (aesfh_iv_decode(nib, &got, &errs) == 0) accept++;   /* passed Golay AND CRC */
        }
        double rate = 100.0*accept/N;
        printf("  single-window false-accept on random bearer: %.2f%% (%d/%d)\n", rate, accept, N);
        /* with the CRC the bound is a few % (Golay-decodable ~18%, times CRC ~1/16 ~= 1.2%); without it
         * (AESFH_IV_NOCRC) it is ~18% and this bound is breached -> R-C3. */
        if (rate > 5.0) { printf("  FAIL: false-accept > 5%% -> CRC not filtering mis-corrections\n"); fail=1; }
        else printf("  ok: CRC keeps single-window false-accept < 5%%\n");
    }

    /* 5. the RX 2-of-2 advance-consistency is the real gate: a true consecutive pair locks; random
     *    candidate pairs (even both individually Golay+CRC valid) almost never satisfy advance(). */
    {
        /* true pair locks */
        uint32_t iv = 0x13572468u; uint8_t a[AESFH_MI_NIBBLES], b[AESFH_MI_NIBBLES];
        aesfh_iv_encode(iv, a); aesfh_iv_encode(aesfh_iv_advance(iv), b);
        uint32_t ca=0, cb=0; int e=0;
        int lock = (aesfh_iv_decode(a,&ca,&e)==0 && aesfh_iv_decode(b,&cb,&e)==0 && cb == aesfh_iv_advance(ca));
        if (!lock) { printf("  FAIL: true consecutive pair did not 2-of-2 lock\n"); fail=1; }
        else printf("  ok: true consecutive pair locks (cand==advance(accepted))\n");

        /* random pairs: count how many pass the 2-of-2 by chance -> expect 0 */
        const int M = 40000; int false_lock = 0;
        for (int i=0;i<M;i++) {
            uint8_t n1[AESFH_MI_NIBBLES], n2[AESFH_MI_NIBBLES]; rand_nib(n1); rand_nib(n2);
            uint32_t c1=0,c2=0; int e1=0,e2=0;
            if (aesfh_iv_decode(n1,&c1,&e1)==0 && aesfh_iv_decode(n2,&c2,&e2)==0 && c2 == aesfh_iv_advance(c1)) false_lock++;
        }
        if (false_lock != 0) { printf("  FAIL: %d/%d random pairs falsely 2-of-2 locked\n", false_lock, M); fail=1; }
        else printf("  ok: 0/%d random pairs falsely locked (advance-consistency ~2^-32)\n", M);
    }

    printf(fail ? "test_iv_advance: FAIL\n" : "test_iv_advance: PASS — v3 word codec + advance + 2-of-2 lock are sound\n");
    return fail;
}

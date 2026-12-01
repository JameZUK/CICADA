/* test_golay24 — proof that the syndrome decoder is IDENTICAL to an exhaustive codeword search.
 *
 * WHY THIS MATTERS: golay24_decode sits under every MI decode (v1/v2/v3) and the AMBE FEC. It is a syndrome
 * decoder for SPEED ONLY (a 4096-codeword search costs 63 ms per 60 ms air frame on the MCU, so the RX service
 * cannot keep up and the SCT drops superframes). Any change in WHAT it returns would silently move every
 * downstream verdict, so equality is proven, not sampled:
 *
 *   1. LEADERS   the 2048 coset leaders (every pattern of weight <= 3 on bits 23..1) are built here from
 *                golay24_encode(); each syndrome must be covered exactly once (the (23,12) code is perfect), and the
 *                decoder must correct EVERY leader back to the zero codeword at exactly its weight. (The
 *                decoder holds no table — it traps the pattern — so the test builds its own.)
 *   2. EXHAUSTIVE all 2^24 received words: every word the new decoder decodes is at EXACTLY the reported
 *                distance (<= 3) from the codeword it returns, and the number decoded equals
 *                4096 * (1+24+276+2024) = 9,523,200 = the union of the radius-3 spheres. The spheres are
 *                disjoint (d_min = 8), so decoded-set == union and each answer is the unique codeword the
 *                exhaustive search would find; everything else returns -1 exactly as before.
 *   3. ORACLE    200,000 random words compared directly (weight, data, -1) against the exhaustive
 *                search, kept verbatim below as the reference — an independent second path (R-P1).
 *   4. SPEED     reported, not gated (host ns; the MCU ratio is similar).
 *
 * R-C3: `make test_golay24_faultinject` builds golay24.c with -DGOLAY24_FAULT_NOPARITY (the 24th-bit
 * correction removed), -DGOLAY24_FAULT_NO_X17 (one covering position dropped) and -DGOLAY24_FAULT_UNROT (the trapped
 * pattern not rotated back); the exhaustive proof MUST fail for each. */
#define _POSIX_C_SOURCE 199309L   /* clock_gettime under -std=c11 (host-only test) */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <time.h>
#include "golay24.h"

static int pc24(uint32_t v){ int n=0; while(v){ v&=v-1; n++; } return n; }

/* THE EXHAUSTIVE-SEARCH DECODER, verbatim (the oracle). */
static int golay24_decode_exhaustive(uint32_t cw24, uint16_t *out12)
{
    uint32_t r = cw24 & 0x00ffffff;
    int best = 25, bestd = 0;
    for (uint32_t d = 0; d < 4096; d++) {
        int w = pc24(r ^ golay24_encode((uint16_t)d));
        if (w < best) { best = w; bestd = (int)d; }
        if (w <= 3) break;
    }
    if (best > 3) return -1;
    if (out12) *out12 = (uint16_t)bestd;
    return best;
}

static uint32_t rng = 0x9e3779b9u;
static uint32_t xr(void){ uint32_t x=rng; x^=x<<13; x^=x>>17; x^=x<<5; return rng=x; }
static double now(void){ struct timespec t; clock_gettime(CLOCK_MONOTONIC,&t); return t.tv_sec*1e9+t.tv_nsec; }

static int t_table(void)
{
    static uint32_t tab[2048]; static uint8_t hit[2048];
    memset(hit, 0, sizeof hit);
    int filled = 0;
    for (int a = 0; a <= 23; a++) for (int b = a; b <= 23; b++) for (int c = b; c <= 23; c++) {
        if (a && (b == a)) continue;
        if (b && (c == b)) continue;
        if (!a && b && b == c) continue;
        uint32_t e = (a ? 1u<<a : 0) | (b ? 1u<<b : 0) | (c ? 1u<<c : 0);
        uint16_t s = (uint16_t)(((golay24_encode((uint16_t)((e>>12)&0xfff)) >> 1) ^ (e >> 1)) & 0x7ff);
        if (hit[s]) { if (tab[s] != e) { printf("  FAIL table: syndrome %03x hit by two patterns (not perfect)\n", s); return 1; } continue; }
        hit[s] = 1; tab[s] = e; filled++;
    }
    if (filled != 2048) { printf("  FAIL table: %d of 2048 syndromes covered\n", filled); return 1; }
    /* the decoder must turn each leader (a received word = that error pattern on the zero codeword) back into the
     * zero codeword at exactly the leader's weight — a table lookup's job, done here by trapping */
    for (int s = 0; s < 2048; s++) {
        uint16_t d = 0xffff; int w = golay24_decode(tab[s], &d);
        if (w != pc24(tab[s]) || d != 0) { printf("  FAIL table: leader %06x (syndrome %03x, weight %d) decodes to d=%03x w=%d\n", tab[s], s, pc24(tab[s]), d, w); return 1; }
    }
    printf("  ok table: 2048/2048 syndromes, each once (perfect code); the decoder corrects every leader at its weight\n");
    return 0;
}

static int t_exhaustive(void)
{
    uint32_t decoded = 0, bad = 0;
    for (uint32_t r = 0; r < (1u << 24); r++) {
        uint16_t d;
        int w = golay24_decode(r, &d);
        if (w < 0) continue;
        decoded++;
        if (w > 3 || pc24(r ^ golay24_encode(d)) != w) { if (bad < 5) printf("  FAIL exhaustive: r=%06x -> d=%03x w=%d but distance %d\n", r, d, w, pc24(r ^ golay24_encode(d))); bad++; }
    }
    const uint32_t union_size = 4096u * (1u + 24u + 276u + 2024u);
    if (bad || decoded != union_size) {
        printf("  FAIL exhaustive: decoded %u (want %u = the radius-3 sphere union), %u at the wrong distance\n", decoded, union_size, bad);
        return 1;
    }
    printf("  ok exhaustive: all 2^24 words — %u decode, each at its reported distance <= 3; the rest -1 (== exhaustive search)\n", decoded);
    return 0;
}

static int t_oracle(void)
{
    const int N = 200000; int mism = 0;   /* the exhaustive proof is the gate; this is the independent 2nd path */
    for (int i = 0; i < N; i++) {
        /* half near codewords (the interesting region), half uniform */
        uint32_t r = (i & 1) ? (golay24_encode((uint16_t)(xr() & 0xfff)) ^ (1u << (xr()%24)) ^ ((xr()&1) ? (1u << (xr()%24)) : 0)
                                 ^ ((xr()&3)==0 ? (1u << (xr()%24)) : 0) ^ ((xr()&7)==0 ? (1u << (xr()%24)) : 0))
                             : (xr() & 0xffffff);
        uint16_t d1 = 0xffff, d2 = 0xffff;
        int w1 = golay24_decode(r, &d1), w2 = golay24_decode_exhaustive(r, &d2);
        if (w1 != w2 || (w1 >= 0 && d1 != d2)) { if (mism < 5) printf("  FAIL oracle: r=%06x new(w=%d,d=%03x) old(w=%d,d=%03x)\n", r, w1, d1, w2, d2); mism++; }
    }
    if (mism) { printf("  FAIL oracle: %d of %d differ from the exhaustive search\n", mism, N); return 1; }
    printf("  ok oracle: %d words (half near-codeword, half uniform) identical to the exhaustive search\n", N);
    return 0;
}

static void t_speed(void)
{
    volatile int sink = 0; const int N = 200000; uint16_t d; double t;
    t = now(); for (int i = 0; i < N; i++) sink += golay24_decode(xr() & 0xffffff, &d);                double tn = (now()-t)/N;
    t = now(); for (int i = 0; i < N/100; i++) sink += golay24_decode_exhaustive(xr() & 0xffffff, &d); double to = (now()-t)/(N/100);
    printf("  speed (host): syndrome %.0f ns vs exhaustive %.0f ns per word -> %.0fx faster\n", tn, to, to/tn);
    (void)sink;
}

int main(int argc, char **argv)
{
    int fail = 0;
    (void)argc; (void)argv;
    fail |= t_table();
    fail |= t_exhaustive();
    fail |= t_oracle();
    t_speed();
    printf(fail ? "test_golay24: FAIL\n"
                : "test_golay24: PASS — syndrome decoder is identical to the exhaustive search on all 2^24 inputs\n");
    return fail;
}

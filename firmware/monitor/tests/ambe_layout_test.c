/* ambe_layout_test.c — host self-check of the AMBE crypt layouts (no hardware needed). Run: make ambelayout
 *
 * Why: a dispatch written as
 *   if (layout) {60-bit} else if (layout == 2) {all-9}
 * makes mode 2 unreachable while the console still prints "ALL 9 BYTES (container probe)" and runs the 60-bit layout.
 * Two on-air captures taken as independent arms would then be the same arm, and nothing on the bench could tell: both
 * key, both decode, both produce plausible numbers.
 *
 * This test asserts, for the shipped dispatch in ambe_layout.h (not a copy of it):
 *   1. each layout changes exactly the bits its documented mask claims — no more, no fewer;
 *   2. the layouts are pairwise distinct (the check that fails on an unreachable branch);
 *   3. popcounts are 49 / 60 / 72 as named;
 *   4. every layout is an involution (XOR), so RX undoes TX;
 *   5. an unknown layout id falls back to STOCK49 rather than to no crypt at all.
 *
 * Bit numbering: bit 0 = MSB of byte 0 ... bit 71 = LSB of byte 8, the same MSB-first order used by every on-air analysis
 * in tools/ and by dsd-fme's decoded AMBE dump.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "ambe_layout.h"

static int fails = 0;

static void fail(const char *fmt, const char *a, int b)
{
    printf("[FAIL] ");
    printf(fmt, a, b);
    printf("\n");
    fails++;
}

/* Deterministic PRNG — no time/rand dependence, so a failure reproduces exactly. */
static uint32_t rng_state = 0x2026u;
static uint8_t rnd(void)
{
    rng_state = rng_state * 1103515245u + 12345u;
    return (uint8_t)(rng_state >> 16);
}

/* Accumulate, over many random (src, ks) pairs, which output bits ever differ from src.
 * That is the layout's true covered-bit set, measured rather than declared. */
static void measure_mask(uint8_t layout, uint8_t out[9])
{
    int trial, j;
    memset(out, 0, 9);
    for (trial = 0; trial < 4096; trial++) {
        uint8_t src[9], ks[9], dst[9];
        for (j = 0; j < 9; j++) { src[j] = rnd(); ks[j] = rnd(); }
        ambe_apply_layout(layout, src, dst, ks);
        for (j = 0; j < 9; j++) out[j] |= (uint8_t)(src[j] ^ dst[j]);
    }
}

static int popcount9(const uint8_t m[9])
{
    int n = 0, i, b;
    for (i = 0; i < 9; i++)
        for (b = 0; b < 8; b++)
            if (m[i] & (1u << b)) n++;
    return n;
}

static void show(const char *name, const uint8_t m[9])
{
    int i;
    printf("  %-9s ", name);
    for (i = 0; i < 9; i++) printf("%02x ", m[i]);
    printf(" popcount=%d\n", popcount9(m));
}

int main(void)
{
    const uint8_t want[AMBE_LAYOUT_N][9] = {
        AMBE_MASK_STOCK49, AMBE_MASK_INIT60, AMBE_MASK_ALL72
    };
    const char *name[AMBE_LAYOUT_N] = { "STOCK49", "INIT60", "ALL72" };
    const int  wantpop[AMBE_LAYOUT_N] = { 49, 60, 72 };
    uint8_t got[AMBE_LAYOUT_N][9];
    int L, M, j, trial;

    printf("AMBE crypt layout self-check (bit 0 = MSB of byte 0)\n");

    /* 1 + 3: measured coverage == declared mask, and the popcount the name promises. */
    for (L = 0; L < AMBE_LAYOUT_N; L++) {
        measure_mask((uint8_t)L, got[L]);
        show(name[L], got[L]);
        if (memcmp(got[L], want[L], 9) != 0) {
            printf("         ^ EXPECTED ");
            for (j = 0; j < 9; j++) printf("%02x ", want[L][j]);
            printf("\n");
            fail("layout %s covers the wrong bits", name[L], 0);
        }
        if (popcount9(got[L]) != wantpop[L])
            fail("layout %s covers %d bits", name[L], popcount9(got[L]));
    }

    /* 2: pairwise distinct. This is the assertion that fails on an unreachable branch — an aliased layout measures
     * identically to the one that shadows it. */
    for (L = 0; L < AMBE_LAYOUT_N; L++)
        for (M = L + 1; M < AMBE_LAYOUT_N; M++)
            if (memcmp(got[L], got[M], 9) == 0) {
                printf("[FAIL] layouts %s and %s are the SAME — one is unreachable\n",
                       name[L], name[M]);
                fails++;
            }

    /* 4: involution — applying the same keystream twice restores the source (TX/RX symmetry). */
    for (L = 0; L < AMBE_LAYOUT_N; L++) {
        for (trial = 0; trial < 256; trial++) {
            uint8_t src[9], ks[9], enc[9], dec[9];
            for (j = 0; j < 9; j++) { src[j] = rnd(); ks[j] = rnd(); }
            ambe_apply_layout((uint8_t)L, src, enc, ks);
            ambe_apply_layout((uint8_t)L, enc, dec, ks);
            if (memcmp(src, dec, 9) != 0) {
                fail("layout %s is not an involution (trial %d)", name[L], trial);
                break;
            }
        }
    }

    /* 5: an out-of-range id must fall back to the stock crypt, not to a pass-through. A layout that silently stopped
     * encrypting would look exactly like AES never reaching the air. */
    {
        uint8_t m[9];
        measure_mask(0x7f, m);
        if (memcmp(m, want[AMBE_LAYOUT_STOCK49], 9) != 0) {
            show("bogus-id", m);
            fail("unknown layout id does not fall back to STOCK49", "", 0);
        }
    }

    /* Printed so a bench arm can be specified against it: which record bits each layout leaves unvaried. The 12 bits only
     * ALL72 varies (byte 7 + byte 8's high nibble) are the ones the on-air residue {27,28,45,46} is attributed to. */
    printf("\n  bits left UNVARIED per layout (these pass through from the SCT's delivered frame):\n");
    for (L = 0; L < AMBE_LAYOUT_N; L++) {
        printf("  %-9s ", name[L]);
        for (j = 0; j < 9; j++) printf("%02x ", (uint8_t)~got[L][j]);
        printf(" = %d bits\n", 72 - popcount9(got[L]));
    }

    /* the four voice bits of a clear relayed sub-frame (ambe_nib_voice): for every value of info bits 45-48 the nibble is
     * that value bit-reversed (the two pairs measured at a receiver: 9 beside 9, B beside D), nothing else in the frame
     * moves, and byte 8's high nibble is kept. */
    {
        unsigned v, k, bad = 0;
        for (v = 0; v < 16u; v++) {
            uint8_t sf[9] = { 0x5a, 0xc3, 0x3c, 0xa5, 0x69, 0xf8, 0x7f, 0x11, 0xa6 }, was[9];
            unsigned rev = ((v & 1u) << 3) | ((v & 2u) << 1) | ((v & 4u) >> 1) | ((v & 8u) >> 3);
            sf[5] = (uint8_t)((sf[5] & 0xF8u) | (v >> 1));            /* info 45, 46, 47 = the value's top three bits */
            sf[6] = (uint8_t)((sf[6] & 0x7Fu) | ((v & 1u) << 7));     /* info 48 = its last bit */
            for (k = 0; k < 9; k++) was[k] = sf[k];
            ambe_nib_voice(sf);
            if ((sf[8] & 0x0Fu) != rev) { bad++; printf("[FAIL] #71 info 45-48 = %x -> nibble %x, want %x (bit-reversed)\n", v, sf[8] & 0x0Fu, rev); }
            if ((sf[8] & 0xF0u) != (was[8] & 0xF0u)) { bad++; printf("[FAIL] #71 byte 8 high nibble changed (%02x -> %02x)\n", was[8], sf[8]); }
            for (k = 0; k < 8; k++) if (sf[k] != was[k]) { bad++; printf("[FAIL] #71 byte %u changed\n", k); }
        }
        {   uint8_t a[9] = { 0 }, b[9] = { 0 };
            a[5] = 0x04; a[6] = 0x80; ambe_nib_voice(a);              /* info 45-48 = 1001 = 9 */
            b[5] = 0x05; b[6] = 0x80; ambe_nib_voice(b);              /* info 45-48 = 1011 = B */
            if ((a[8] & 0x0Fu) != 0x9u || (b[8] & 0x0Fu) != 0xDu) { bad++; printf("[FAIL] #71 the measured pairs: 9 -> %x (want 9), B -> %x (want D)\n", a[8] & 0x0Fu, b[8] & 0x0Fu); }
        }
        fails += (int)bad;
        printf("\n  #71 clear-call voice bits: info 45-48 -> byte 8 low nibble, reversed, 16 values + the two measured pairs: %s\n", bad ? "FAILED" : "ok");
    }

    printf("\n%s (%d failure%s)\n", fails ? "FAILED" : "PASS", fails, fails == 1 ? "" : "s");
    return fails ? 1 : 0;
}

/* AMBE+2 2450+1150 channel coding (ambe_fec.h): the 49 voice bits <-> the 72-bit coded sub-frame. The layout, the
 * interleave and the scramble are derived from stock air frames; ambe_fec.h says how. */
#include "ambe_fec.h"
#include "golay24.h"

/* ---- bit helpers: MSB-first, bit 0 = bit 7 of byte 0 --------------------- */
static int gb(const uint8_t *b, int i)
{
    return (b[i >> 3] >> (7 - (i & 7))) & 1;
}

static void sb(uint8_t *b, int i, int v)
{
    if (v) b[i >> 3] |= (uint8_t)(0x80u >> (i & 7));
    else   b[i >> 3] &= (uint8_t)~(0x80u >> (i & 7));
}

/* ---- the interleave: codeword bit t of a row -> coded frame position ----- */
static int pos_r0(int t)
{
    if (t < 12) return 4 * t;
    if (t < 18) return 48 + 4 * (t - 12);
    return 1 + 4 * (t - 18);
}

static int pos_r1(int t)
{
    if (t < 12) return 25 + 4 * t;
    if (t < 18) return 2 + 4 * (t - 12);
    return 26 + 4 * (t - 18);
}

/* ---- the AMBE+2 pseudo-random sequence, seeded by the first info word -----
 * pr[0] = 16*b0; pr[i] = (173*pr[i-1] + 13849) mod 65536; the bit used is the
 * top bit of each word. Row-1 codeword bit t is masked with pr[t+1] — the
 * mapping came out of the data as a straight offset, all 23 positions. */
static void pr_seq(uint16_t b0, uint8_t out[24])
{
    uint32_t p = (uint32_t)(16u * (uint32_t)b0) & 0xffffu;
    out[0] = (uint8_t)(p >> 15);
    for (int i = 1; i < 24; i++) {
        p = (173u * p + 13849u) & 0xffffu;
        out[i] = (uint8_t)(p >> 15);
    }
}

static uint16_t word_of(const uint8_t *info, int first)
{
    uint16_t v = 0;
    for (int i = 0; i < 12; i++) v = (uint16_t)((v << 1) | gb(info, first + i));
    return v;
}

void ambe_fec_encode(const uint8_t info[AMBE_INFO_BYTES], uint8_t coded[AMBE_CODED_BYTES])
{
    for (int i = 0; i < AMBE_CODED_BYTES; i++) coded[i] = 0;

    uint16_t u0 = word_of(info, 0);
    uint16_t u1 = word_of(info, 12);
    uint32_t cw0 = golay24_encode(u0);
    uint32_t cw1 = golay24_encode(u1);

    for (int t = 0; t < 24; t++)
        sb(coded, pos_r0(t), (int)((cw0 >> (23 - t)) & 1u));

    uint8_t pr[24];
    pr_seq(u0, pr);
    /* 23 bits only: the extended code's overall-parity bit (t = 23) is punctured. */
    for (int t = 0; t < 23; t++)
        sb(coded, pos_r1(t), (int)((cw1 >> (23 - t)) & 1u) ^ pr[t + 1]);

    for (int k = 0; k < 7; k++)  sb(coded, 46 + 4 * k, gb(info, 24 + k));
    for (int k = 0; k < 18; k++) sb(coded, 3 + 4 * k,  gb(info, 31 + k));
}

int ambe_fec_decode(const uint8_t coded[AMBE_CODED_BYTES], uint8_t info[AMBE_INFO_BYTES])
{
    for (int i = 0; i < AMBE_INFO_BYTES; i++) info[i] = 0;

    uint32_t cw0 = 0;
    for (int t = 0; t < 24; t++) cw0 = (cw0 << 1) | (uint32_t)gb(coded, pos_r0(t));
    uint16_t u0 = 0;
    int e0 = golay24_decode(cw0, &u0);
    if (e0 < 0) return -1;

    /* The receiver seeds the descrambler from the CORRECTED row-0 word, so a
     * corrupted row 0 takes row 1 down with it — the two are not independent. */
    uint8_t pr[24];
    pr_seq(u0, pr);

    /* Rebuild the codeword from the 23 received bits. The 24th (overall parity)
     * bit was punctured, so we do not know it: decode with both values and keep
     * whichever explains the 23 REAL positions with fewer errors. Appending a
     * fixed guess instead would cost a bit of correction power — a wrong guess
     * adds one error to every candidate distance. */
    uint32_t cw1 = 0;
    for (int t = 0; t < 23; t++)
        cw1 = (cw1 << 1) | (uint32_t)(gb(coded, pos_r1(t)) ^ pr[t + 1]);

    uint16_t u1 = 0;
    int e1 = -1;
    for (int guess = 0; guess < 2; guess++) {
        uint16_t cand = 0;
        if (golay24_decode((cw1 << 1) | (uint32_t)guess, &cand) < 0) continue;
        uint32_t re = golay24_encode(cand) >> 1;      /* drop the overall parity */
        uint32_t diff = re ^ cw1;
        int w = 0;
        while (diff) { diff &= diff - 1; w++; }
        if (e1 < 0 || w < e1) { e1 = w; u1 = cand; }
    }
    if (e1 < 0) return -1;

    for (int i = 0; i < 12; i++) {
        sb(info, i,      (int)((u0 >> (11 - i)) & 1u));
        sb(info, 12 + i, (int)((u1 >> (11 - i)) & 1u));
    }
    for (int k = 0; k < 7; k++)  sb(info, 24 + k, gb(coded, 46 + 4 * k));
    for (int k = 0; k < 18; k++) sb(info, 31 + k, gb(coded, 3 + 4 * k));

    return e0 + e1;
}

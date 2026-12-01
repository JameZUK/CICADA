/* Extended Golay(24,12,8) encode and decode (golay24.h): the encoder is bit-exact to the stock firmware's, the decoder
 * is a table-free syndrome decoder. Pure functions: reentrant, never block. */
#include "golay24.h"

#define GOLAY_POLY_SHR 0x63a   /* 0xC75 >> 1, the stock LFSR step */

static int popcount24(uint32_t v)
{
    int n = 0;
    while (v) { v &= v - 1; n++; }
    return n;
}

uint32_t golay24_encode(uint16_t data12)
{
    uint32_t d  = (uint32_t)(data12 & 0x0fff);
    uint32_t cw = d << 12;                 /* data bits, MSB-first, at 23..12 */

    /* Parity LFSR. Stock buffers the 12 emitted bits in reverse and replays them,
     * i.e. the register is fed LSB-of-the-data first. */
    uint32_t reg = 0;
    for (int i = 0; i < 12; i++) {
        uint32_t fb = ((d >> i) ^ reg) & 1;
        reg = ((reg >> 1) ^ (fb ? GOLAY_POLY_SHR : 0)) & 0x7ff;
    }
    cw |= reg << 1;                        /* 11 parity bits, MSB-first, at 11..1 */

    /* Overall parity over the 23 bits placed so far -> bit 0. */
    uint32_t p = cw;
    p ^= p >> 16; p ^= p >> 8; p ^= p >> 4; p ^= p >> 2; p ^= p >> 1;
    return cw | (p & 1);
}

/* SYNDROME DECODE, not an exhaustive search over all 4096 codewords.
 * WHY: a search costs ~2048 re-encodes per codeword on average even for a clean word, x3 codewords per v3 MI
 * window, on EVERY RX sub-frame (the parallel re-acquire decodes a window each sub-frame). Profiled over live
 * calls on the MCU, that was 63 ms mean per 60 ms air frame (77 % of the RX service's time): the service could
 * not keep up with the air, and the baseband backed up and dropped 2-3 superframes every few seconds, slipping
 * the v3 phase.
 * HOW: bits 23..1 are the PERFECT Golay(23,12) code (generator 0xC75), so every 11-bit syndrome has
 * exactly one error pattern of weight <= 3. Find it, correct those 23 bits, then the overall-parity bit 0
 * (a codeword has EVEN weight over all 24): a parity mismatch means bit 0 is also wrong (+1 error).
 * Total <= 3 -> the unique codeword within radius 3; else -1.
 * The pattern is found by ERROR TRAPPING (Kasami's decoder for this code), not a 4 KB coset table: the table
 * buys nothing but its lookup and costs flash. The 23-bit part W = cw >> 1 is CYCLIC and its parity is the
 * low 11 bits, so:
 *   - syndrome(rotl(W)) = x * syndrome(W) mod 0xC75 — one shift/XOR step;
 *   - a pattern lying wholly inside the 11 parity bits IS its own syndrome.
 * Rotate until either the syndrome has weight <= 3 (all errors trapped in the parity bits), or it has weight <= 2 after
 * removing the syndrome of ONE error at bit 16 or at bit 17 (the two covering positions: every weight-3 pattern has a
 * rotation of one of those three shapes), then rotate the pattern back. <= 23 steps, each three weight tests; a clean
 * word ends at step 0.
 * The result equals an exhaustive search on all 2^24 inputs (same codeword, same returned weight, same -1 set):
 * test_golay24 proves it exhaustively (every decode is at its reported distance <= 3, and exactly 4096 x 2325 words
 * decode = the union of the disjoint radius-3 spheres), corrects every one of the 2048 coset leaders the test builds
 * from the encoder, and makes 200k direct comparisons against the exhaustive search kept in the test as the oracle. */
#define G23_POLY 0xC75u
#define G23_S16  0x366u   /* syndrome of a single error at bit 16 of the 23-bit part (x^16 mod the generator) */
#define G23_S17  0x6CCu   /* ... at bit 17 */

static int parity24(uint32_t v)
{
    v ^= v >> 16; v ^= v >> 8; v ^= v >> 4; v ^= v >> 2; v ^= v >> 1;
    return (int)(v & 1u);
}

/* weight(v) <= n, without counting: clear the lowest set bit up to n times */
static int golay_wle(uint32_t v, int n)
{
    while (n-- && v) v &= v - 1u;
    return v == 0u;
}

int golay24_decode(uint32_t cw24, uint16_t *out12)
{
    uint32_t r = cw24 & 0x00ffffff;
    uint32_t s = ((golay24_encode((uint16_t)(r >> 12)) >> 1) ^ (r >> 1)) & 0x7ffu;
    uint32_t e = 0;                           /* unique weight<=3 pattern on the 23-bit part (bit k = codeword bit k+1) */
    int i;
    for (i = 0; i < 23; i++) {
        uint32_t t = s;
        if (golay_wle(t, 3)) { /* trapped: the errors are the syndrome */ }
        else if (golay_wle(t = s ^ G23_S16, 2)) t |= 1u << 16;
#ifndef GOLAY24_FAULT_NO_X17                  /* fault injection (R-C3): no second covering position */
        else if (golay_wle(t = s ^ G23_S17, 2)) t |= 1u << 17;
#endif
        else { s <<= 1; if (s & 0x800u) s ^= G23_POLY; continue; }   /* rotate the word left by one: x * s mod g */
#ifndef GOLAY24_FAULT_UNROT                   /* fault injection (R-C3): pattern not rotated back */
        e = ((t >> i) | (t << (23 - i))) & 0x7fffffu;
#else
        e = t;
#endif
        break;
    }
    if (i == 23) return -1;                   /* unreachable while the code is perfect (test_golay24: all 2048 leaders) */
    uint32_t c = r ^ (e << 1);                /* bits 23..1 are now a (23,12) codeword  */
    int w = popcount24(e);
#ifndef GOLAY24_FAULT_NOPARITY                /* fault injection (R-C3): ignore the 24th bit */
    if (parity24(c)) { c ^= 1u; w++; }        /* odd weight: the overall-parity bit is wrong too */
#else
    (void)parity24;
#endif
    /* d_min = 8: weight <= 3 identifies a unique codeword; 4 is ambiguous (equidistant from two
     * codewords) and must be reported as uncorrectable. */
    if (w > 3) return -1;
    if (out12) *out12 = (uint16_t)(c >> 12);
    return w;
}

/* ============================================================================
 *  Extended Golay(24,12,8) — bit-exact to the stock AnyTone D878 v4.00 encoder.
 *
 *  The stock encoder, as reverse-engineered:
 *    codeword      12 data bits MSB-first, then 11 parity bits MSB-first,
 *                  then one overall-parity bit  =  24 bits.
 *    parity LFSR   fed the 12 data bits *LSB-first*.
 *    LFSR step     generator polynomial 0xC75:
 *                      fb  = data_bit ^ (reg & 1)
 *                      reg = (reg >> 1) ^ (fb ? 0x63A : 0)      (0x63A = 0xC75 >> 1)
 *
 *  0xC75 is the standard DMR/ETSI Golay(23,12) generator; the 24th overall-parity
 *  bit extends it to d=8. Corrects <=3 bit errors, detects 4.
 *
 *  BIT ORDER: a codeword is a uint32 holding 24 bits, where the FIRST transmitted
 *  bit is bit 23 and the LAST is bit 0. So `cw >> 23` is the leading data bit and
 *  `cw & 1` is the overall parity. Data occupies bits 23..12, parity 11..1.
 *
 *  Pure functions: reentrant, never block. The decoder runs on the RX path for
 *  every v3 MI window, so its cost matters (golay24.c).
 * ========================================================================== */
#ifndef GOLAY24_H
#define GOLAY24_H
#include <stdint.h>

/* Encode 12 data bits (low 12 bits of `data12`) into a 24-bit codeword. */
uint32_t golay24_encode(uint16_t data12);

/* Minimum-distance decode of a received 24-bit codeword.
 * Returns the number of bit errors corrected (0..3) and stores the recovered 12
 * data bits in *out12, or -1 if >=4 errors were detected (uncorrectable).
 * Syndrome decode (error trapping on the perfect cyclic (23,12) part + overall parity, no table), proven identical
 * on all 2^24 inputs to an exhaustive 4096-codeword search (test_golay24). Do not go back to the search: it cost
 * 63 ms per 60 ms air frame on the MCU, more than the RX service has. */
int golay24_decode(uint32_t cw24, uint16_t *out12);

#endif

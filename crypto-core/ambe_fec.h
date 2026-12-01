/* ============================================================================
 *  AMBE+2 2450+1150 channel coding — the 49 voice bits <-> the 72 bits that
 *  travel in a DMR voice burst.
 *
 *  WHY IT IS NEEDED. The SCT3258 relays a CHAN_D record to the modulator BYTE
 *  FOR BYTE (measured by slicing raw bursts out of a dsd-fme symbol capture:
 *  three arms, 58/55/56 bursts at Hamming distance 0/1/1 from exactly what the
 *  MCU handed down). It does NOT channel-code what it relays. So an encrypted
 *  payload written straight into the record reaches the air as a NON-codeword,
 *  and every receiver's FEC decoder "corrects" it into something else. Stock's
 *  air frames are valid codewords (288/288 at err 0,0), so the MCU must do this
 *  coding itself. This is that stage.
 *
 *  WHERE THE CONSTANTS COME FROM. All of it was DERIVED from 288 stock frames
 *  captured off the air, never assumed:
 *    - 49 of the 72 coded positions solved as exact GF(2) functions of the info
 *      bits across all 288 frames, which gave the interleave and both Golay
 *      parity sets;
 *    - the other 23 are row 1. Its layout came from the 10 frame pairs that
 *      share u0 (the scramble cancels between them), and every one of its 23
 *      positions matched a row-0 Golay functional;
 *    - the scramble then matched the AMBE+2 LCG at 23 of 23 positions over 278
 *      distinct seeds, with zero contradictions.
 *  Two independent confirmations that the model is right, not merely fitted:
 *  the derived parity is bit-identical to golay24.c (reverse-engineered from the
 *  stock firmware's own encoder, an entirely different source), and the single
 *  parity bit that row 1 drops turns out to be the overall-parity bit — the
 *  textbook (24,12) -> (23,12) puncture.
 *
 *  ACCEPTANCE: encode() reproduces all 288 stock air frames bit-exactly.
 *
 *  Note: the firmware's voice TX path does not call this coder. A later
 *  measurement through the SCT relay found that the SCT does not deliver the
 *  codeword form and transforms bytes 5 (low nibble) to 7 of the record (see
 *  AESFH_MI_BYTE in voice_session.h). test_ambe_fec still verifies the coder.
 *
 *  FRAME LAYOUT (coded bit positions, 0 = first on air)
 *    row 0  Golay(24,12) over info bits 0..11    codeword bit t -> 4t          (t<12)
 *                                                                 48+4(t-12)   (t<18)
 *                                                                 1+4(t-18)
 *    row 1  Golay(23,12) over info bits 12..23   codeword bit t -> 25+4t       (t<12)
 *           (extended code punctured at its                        2+4(t-12)   (t<18)
 *            overall-parity bit) then XOR pr[t+1]                  26+4(t-18)
 *    row 2  info bits 24..30, uncoded                        k -> 46+4k
 *    row 3  info bits 31..48, uncoded                        k -> 3+4k
 *
 *  BIT ORDER throughout: MSB-first. Info bit 0 is bit 7 of info[0]; coded bit 0
 *  is bit 7 of coded[0]. Info bits 49..55 of the last byte are unused and are
 *  written as 0.
 *
 *  Pure functions on caller buffers: reentrant, never block.
 * ========================================================================== */
#ifndef AMBE_FEC_H
#define AMBE_FEC_H
#include <stdint.h>

#define AMBE_INFO_BYTES   7    /* 49 bits, MSB-first, 7 low bits of byte 6 unused */
#define AMBE_CODED_BYTES  9    /* 72 bits, MSB-first — one CHAN_D sub-frame       */

/* 49 info bits -> the 72-bit coded frame. */
void ambe_fec_encode(const uint8_t info[AMBE_INFO_BYTES], uint8_t coded[AMBE_CODED_BYTES]);

/* 72 coded bits -> the 49 info bits, correcting up to 3 errors per Golay word.
 * Returns the total number of bit errors corrected, or -1 if either word was
 * uncorrectable (>=4 errors). Row 1 is descrambled with the sequence seeded by
 * the CORRECTED row-0 word, exactly as a receiver does it. */
int ambe_fec_decode(const uint8_t coded[AMBE_CODED_BYTES], uint8_t info[AMBE_INFO_BYTES]);

#endif

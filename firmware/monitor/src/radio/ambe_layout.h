/* ambe_layout.h — which bits of a 9-byte AMBE sub-frame the AES keystream covers, and the clear-call nibble fix.
 *
 * The record carries 49 info bits (bytes 0..5 + bit 7 of byte 6). The SCT relays it to the modulator byte for byte and
 * does not channel-code it; crypto-core's ambe_fec_encode generates the real FEC afterwards. Byte 7 and byte 8's high
 * nibble never reach the air; byte 8's low nibble does (see ambe_nib_voice below). Layout 0, the default and the only one
 * shipped, covers exactly the 49 info bits; the other layouts are A/B arms. Note: the per-layout comments that call bytes
 * 7-8 "FEC/parity bits that pass" describe an older model of the record.
 *
 * The dispatch lives here as one explicit switch, shared verbatim by voice.inc.c and ambe_layout_test.c
 * (`make ambelayout`, host, no hardware), so the self-check exercises the shipped code: a test over a copy would miss a
 * bug in the original (an if/else chain once made layout 2 unreachable while printing its name).
 *
 * Bit numbering in the masks and in every on-air analysis: bit 0 = MSB of byte 0, bit 71 = LSB of byte 8 (MSB-first
 * across the sub-frame) — the order dsd-fme prints its 49-bit decoded AMBE in, so the two compare directly.
 *
 * Stock's crypt is exactly AMBE_LAYOUT_STOCK49: 6 bytes, byte 6 masked 0x80, bytes 7-8 passed, 7 keystream bytes consumed
 * per sub-frame:
 *     for (j=0;j<6;j++) dst[i*9+j] = src[i*9+j] ^ ks[kidx++];
 *     dst[i*9+6] = src[i*9+6] ^ (ks[kidx] & 0x80);  dst[i*9+7]=src[i*9+7]; dst[i*9+8]=src[i*9+8];
 *     kidx += 1;
 * Stock's byte-8 low nibble is its in-band MI channel (TX: (src & 0xf0) | an MI nibble, high and low alternating, the
 * MI index advancing every second sub-frame), so a layout that encrypts that nibble (ALL72) cannot carry stock's MI.
 * Stock's keystream is one contiguous stream (7 bytes per sub-frame from an AES-chained buffer, block 0 the seed and
 * never used as keystream, re-keyed every ~18 sub-frames); this firmware's is per sub-frame. That is a deliberate
 * difference, self-consistent for this firmware's own TX/RX pair. */
#ifndef AMBE_LAYOUT_H
#define AMBE_LAYOUT_H

#include <stdint.h>

enum {
    /* Stock's per-frame crypt:
     *     for (b=0;b<6;b++) dst[b] = src[b] ^ ks[b];
     *     dst[6] = src[6] ^ (ks[6] & 0x80);   dst[7] = src[7];   dst[8] = src[8];
     * 49 bits = the AMBE+2 voice info word. Bytes 7-8 and byte 6's low 7 bits pass. */
    AMBE_LAYOUT_STOCK49 = 0,

    /* Not stock's per-frame crypt: the shape of stock's 27-byte crypto-init buffer (7 keystream bytes + skip byte 7 + a
     * 4-bit MI nibble per sub-frame), i.e. keystream generation, not application. An A/B arm only; less faithful than
     * layout 0. */
    AMBE_LAYOUT_INIT60  = 1,

    /* Container / source probe: every bit of the record varied, a deliberate deviation from stock. Its point is the 12
     * bits no other arm varies — byte 7 and byte 8's high nibble, pass-through from the SCT's delivered frame. If it
     * frees the residual stuck on-air bits {27,28,45,46}, they are sourced from the record and the residue is a
     * test-source artefact, not a crypto defect. */
    AMBE_LAYOUT_ALL72   = 2,

    AMBE_LAYOUT_N       = 3
};

/* Bit masks (bit 0 = MSB of byte 0) of the positions each layout can change. Asserted against
 * the code by ambe_layout_test.c — if you edit the switch, the test fails until you edit these
 * too, on purpose. */
#define AMBE_MASK_STOCK49 { 0xff,0xff,0xff,0xff,0xff,0xff, 0x80, 0x00, 0x00 }   /* 49 bits */
#define AMBE_MASK_INIT60  { 0xff,0xff,0xff,0xff,0xff,0xff, 0xff, 0x00, 0x0f }   /* 60 bits */
#define AMBE_MASK_ALL72   { 0xff,0xff,0xff,0xff,0xff,0xff, 0xff, 0xff, 0xff }   /* 72 bits */

/* Apply one layout to ONE 9-byte sub-frame. XOR, so it is its own inverse: TX and RX call it
 * identically. `ks` is 9 bytes of pure keystream for this sub-frame. */
static inline void ambe_apply_layout(uint8_t layout, const uint8_t *si, uint8_t *di,
                                     const uint8_t *ks)
{
    int j;
    switch (layout) {
    case AMBE_LAYOUT_INIT60:
        for (j = 0; j < 7; j++) di[j] = (uint8_t)(si[j] ^ ks[j]);
        di[7] = si[7];                                        /* byte 7 never written (stock) */
        di[8] = (uint8_t)(si[8] ^ (ks[7] & 0x0fu));           /* 4-bit nibble */
        break;
    case AMBE_LAYOUT_ALL72:
        for (j = 0; j < 9; j++) di[j] = (uint8_t)(si[j] ^ ks[j]);
        break;
    case AMBE_LAYOUT_STOCK49:
    default:
        for (j = 0; j < 6; j++) di[j] = (uint8_t)(si[j] ^ ks[j]);
        di[6] = (uint8_t)(si[6] ^ (ks[6] & 0x80u));           /* the 49th info bit; the low 7 bits pass */
        di[7] = si[7];
        di[8] = si[8];                                        /* bytes 7-8 pass */
        break;
    }
}

/* The four voice bits of a clear relayed sub-frame. In the relay path the baseband chip's transmitter airs byte 8's low
 * nibble in voice positions 45-48, bit order reversed, and never the info bits the MCU returned there (measured at a
 * receiver: info 45-48 equals the reversed nibble in 256 of 256 frames). So a clear call would lose the vocoder's real
 * bits 45-48 to the filler nibble. This puts them back: the sub-frame's own info bits 45, 46, 47 (byte 5 bits 2, 1, 0)
 * and 48 (byte 6 bit 7) into byte 8's low nibble, reversed — nibble bit 0 = info bit 45 ... nibble bit 3 = info bit 48.
 * Clear frames only: on an encrypted call the nibble is the decrypt's sync bearer (voice.inc.c) and is left to it.
 * Shared with ambe_layout_test.c (`make ambelayout`). */
static inline void ambe_nib_voice(uint8_t *sf)
{
#ifndef AMBE_FAULT_NIB_NOT_REVERSED      /* fault injection (R-C3): the nibble not reversed; ambe_layout_test fails with it */
    const uint8_t nib = (uint8_t)((((sf[6] >> 7) & 1u) << 3) | ((sf[5] & 1u) << 2) | (((sf[5] >> 1) & 1u) << 1) | ((sf[5] >> 2) & 1u));
#else
    const uint8_t nib = (uint8_t)(((sf[5] & 7u) << 1) | ((sf[6] >> 7) & 1u));
#endif
#ifndef AMBE_FAULT_NIB_CLOBBERS_HIGH     /* fault injection (R-C3): the high nibble clobbered; ambe_layout_test fails with it */
    sf[8] = (uint8_t)((sf[8] & 0xF0u) | nib);
#else
    sf[8] = nib;
#endif
}

#endif /* AMBE_LAYOUT_H */

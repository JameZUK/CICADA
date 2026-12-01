/* The in-band session channel (mi.h): the 3 x Golay(24,12,8) bearer and its interleave, the v1 and v2 word codecs
 * kept for offline analysis, the v3 IV codec the voice path airs, and the receiver-side accumulators.
 * Pure functions on caller buffers: reentrant, never block. */
#include "mi.h"
#include "golay24.h"

/* ---- 36-bit word <-> 3 x 12-bit Golay groups --------------------------- */

static void word_to_groups(uint64_t w36, uint16_t g[3])
{
    g[0] = (uint16_t)((w36 >> 24) & 0xfff);
    g[1] = (uint16_t)((w36 >> 12) & 0xfff);
    g[2] = (uint16_t)( w36        & 0xfff);
}

static uint64_t groups_to_word(const uint16_t g[3])
{
    return ((uint64_t)(g[0] & 0xfff) << 24) |
           ((uint64_t)(g[1] & 0xfff) << 12) |
            (uint64_t)(g[2] & 0xfff);
}

/* ---- interleave ---------------------------------------------------------
 * Both mappings scatter the 72 coded bits (3 codewords x 24) over the 18 nibbles.
 *
 * STOCK:  out[i*4 + j] = in[(i%3)*24 + (i/3)*4 + j]
 *   Nibble i is 4 *consecutive* coded bits of codeword (i%3). Consequence: one
 *   fully-corrupted nibble = 4 errors in a single codeword, and Golay(24,12,8)
 *   corrects only 3. A single lost nibble is therefore unrecoverable.
 *
 * AESFH (default):  out bit k = codeword (k%3), bit (k/3)
 *   Round-robin at *bit* granularity. Because 4 == 1 (mod 3), the 4 bits of any
 *   nibble land on three different codewords (2/1/1), so a destroyed nibble costs
 *   at most 2 errors in any one codeword — and even two adjacent destroyed
 *   nibbles stay within the 3-error budget. Same code, same airtime, strictly
 *   more robust on a channel whose transport unit IS the nibble.
 *
 * This channel does not interoperate with stock (different payload format entirely),
 * so nothing is lost by improving the scatter. Build with -DAESFH_MI_STOCK_IL to
 * get stock's exact mapping for cross-validation against a captured stock call.
 *
 * Codewords are held first-transmitted-bit-at-23, so bit b of a codeword (in
 * transmission order) sits at (23 - b).                                        */

static void bit_map(unsigned k, unsigned *cw_idx, unsigned *bit)
{
#ifdef AESFH_MI_STOCK_IL
    unsigned i = k / 4, j = k % 4;
    *cw_idx = i % 3;
    *bit    = (i / 3) * 4 + j;
#else
    *cw_idx = k % 3;
    *bit    = k / 3;
#endif
}

static void interleave(const uint32_t cw[3], uint8_t nib[AESFH_MI_NIBBLES])
{
    for (unsigned i = 0; i < AESFH_MI_NIBBLES; i++) nib[i] = 0;
    for (unsigned k = 0; k < 72; k++) {
        unsigned c, b;
        bit_map(k, &c, &b);
        uint32_t v = (cw[c] >> (23 - b)) & 1;
        nib[k / 4] |= (uint8_t)(v << (3 - (k % 4)));
    }
}

static void deinterleave(const uint8_t nib[AESFH_MI_NIBBLES], uint32_t cw[3])
{
    cw[0] = cw[1] = cw[2] = 0;
    for (unsigned k = 0; k < 72; k++) {
        unsigned c, b;
        bit_map(k, &c, &b);
        uint32_t v = (nib[k / 4] >> (3 - (k % 4))) & 1;
        cw[c] |= v << (23 - b);
    }
}

/* ---- transmit ---------------------------------------------------------- */

void aesfh_mi_encode(uint16_t sfc, uint32_t tx_nonce, uint64_t time_slot,
                     uint8_t nib[AESFH_MI_NIBBLES])
{
    uint32_t pay;
    if (sfc & 1)                              /* NONCE_HI (12) || SLOT_LO (8) */
        pay = ((tx_nonce >> 20) & 0xfff) << 8 |
              (uint32_t)(time_slot % AESFH_MI_SLOT_MOD);
    else                                      /* NONCE_LO (20)                */
        pay = tx_nonce & 0xfffff;

    uint64_t w36 = ((uint64_t)(AESFH_MI_VER & 0xf) << 32) |
                   ((uint64_t)(sfc & 0xfff)        << 20) |
                    (uint64_t)(pay & 0xfffff);

    uint16_t g[3];
    uint32_t cw[3];
    word_to_groups(w36, g);
    for (int k = 0; k < 3; k++) cw[k] = golay24_encode(g[k]);
    interleave(cw, nib);
}

/* ---- receive ----------------------------------------------------------- */

int aesfh_mi_decode(const uint8_t nib[AESFH_MI_NIBBLES], aesfh_mi_word *w)
{
    uint32_t cw[3];
    uint16_t g[3];
    int errs = 0;

    deinterleave(nib, cw);
    for (int k = 0; k < 3; k++) {
        int e = golay24_decode(cw[k], &g[k]);
        if (e < 0) return -1;                 /* >=4 errors in a codeword */
        errs += e;
    }

    uint64_t w36 = groups_to_word(g);
    w->ver    = (uint8_t)((w36 >> 32) & 0xf);
    w->sfc    = (uint16_t)((w36 >> 20) & 0xfff);
    w->pay    = (uint32_t)(w36 & 0xfffff);
    w->is_hi  = (uint8_t)(w->sfc & 1);
    w->errors = errs;

    return (w->ver == AESFH_MI_VER) ? 0 : -1;
}

/* ── v3: single advancing 32-bit IV + 4-bit CRC (the single-superframe codec) ──────────────
 * Reuses the SAME FEC bearer as v2 (word_to_groups -> 3x Golay(24,12,8) -> interleave); only the 36-bit
 * payload changes: [35:4] = IV(32), [3:0] = CRC4(IV). One clean superframe yields a complete IV
 * candidate — no even/odd split, no separate SFC (the advancing IV IS the phase). The advance is a
 * counter so the RX 2-of-2 lock is `cand == aesfh_iv_advance(accepted)`; the CRC4 rejects the Golay
 * mis-corrections a bare version tag would pass through. The advance lives in ONE place. */
uint32_t aesfh_iv_advance(uint32_t iv) { return iv + 1u; }

/* MSB-first CRC-4, poly x^4 + x + 1 (0x3), init 0 — sized to the 4 spare bits; its job is to catch the
 * ~1/16 Golay mis-corrections so a single-window candidate is not silently a garbage IV. */
static uint8_t crc4_iv(uint32_t iv)
{
    uint8_t crc = 0;
    for (int i = 31; i >= 0; i--) {
        uint8_t inbit = (uint8_t)((crc >> 3) & 1u) ^ (uint8_t)((iv >> i) & 1u);
        crc = (uint8_t)((crc << 1) & 0xfu);
        if (inbit) crc ^= 0x3u;
    }
    return crc;
}

void aesfh_iv_encode(uint32_t iv, uint8_t nib[AESFH_MI_NIBBLES])
{
    uint64_t w36 = ((uint64_t)iv << 4) | (uint64_t)crc4_iv(iv);
    uint16_t g[3]; uint32_t cw[3];
    word_to_groups(w36, g);
    for (int k = 0; k < 3; k++) cw[k] = golay24_encode(g[k]);
    interleave(cw, nib);
}

int aesfh_iv_decode(const uint8_t nib[AESFH_MI_NIBBLES], uint32_t *iv_out, int *errors_out)
{
    uint32_t cw[3]; uint16_t g[3]; int errs = 0;
    deinterleave(nib, cw);
    for (int k = 0; k < 3; k++) {
        int e = golay24_decode(cw[k], &g[k]);
        if (e < 0) return -1;                  /* >=4 errors in a codeword: unrecoverable */
        errs += e;
    }
    uint64_t w36 = groups_to_word(g);
    uint32_t iv  = (uint32_t)(w36 >> 4);
    uint8_t  crc = (uint8_t)(w36 & 0xfu);
    if (errors_out) *errors_out = errs;
#ifndef AESFH_IV_NOCRC                          /* fault injection (R-C3): strip the integrity check entirely */
    if (crc4_iv(iv) != crc) return -1;         /* CRC rejects a Golay mis-correction -> not a false IV */
#else
    (void)crc;
#endif
    if (iv_out) *iv_out = iv;
    return 0;
}

void aesfh_mi_rx_init(aesfh_mi_rx *rx)
{
    rx->nonce = 0; rx->slot_lo = 0; rx->sfc = 0;
    rx->sfc_lo = 0; rx->sfc_hi = 0;
    rx->have_lo = rx->have_hi = rx->acquired = 0;
}

/* Two halves are only combinable if they came from the same transmission. A call
 * restarts SFC at 0, so a backwards or far-forward jump means "new call" and the
 * half-collected state must be dropped rather than blended across sessions. */
#define SFC_ADJACENT 3

int aesfh_mi_rx_feed(aesfh_mi_rx *rx, const aesfh_mi_word *w)
{
    if ((rx->have_lo || rx->have_hi) &&
        (w->sfc < rx->sfc || (uint16_t)(w->sfc - rx->sfc) > SFC_ADJACENT)) {
        rx->have_lo = rx->have_hi = rx->acquired = 0;
    }
    rx->sfc = w->sfc;

    if (w->is_hi) {
        rx->nonce   = (rx->nonce & 0x000fffff) | ((w->pay >> 8) << 20);
        rx->slot_lo = (uint8_t)(w->pay & 0xff);
        rx->have_hi = 1; rx->sfc_hi = w->sfc;
    } else {
        rx->nonce   = (rx->nonce & 0xfff00000) | (w->pay & 0xfffff);
        rx->have_lo = 1; rx->sfc_lo = w->sfc;
    }

    if (rx->have_lo && rx->have_hi) {
        uint16_t d = rx->sfc_hi > rx->sfc_lo ? rx->sfc_hi - rx->sfc_lo
                                             : rx->sfc_lo - rx->sfc_hi;
        rx->acquired = (d <= SFC_ADJACENT);
    }
    return rx->acquired;
}

/* ---- v2 codec: phase-first triple-SFC beacon + multiplexed nonce ------------------------------- */

void aesfh_mi_encode2(uint16_t sfc, uint32_t tx_nonce, uint64_t time_slot,
                      uint8_t nib[AESFH_MI_NIBBLES])
{
    uint16_t g0, g1, g2;
    if ((sfc & 1) == 0) {                         /* BEACON: triple-redundant SFC */
        g0 = g1 = g2 = (uint16_t)(sfc & 0xfff);
    } else {                                       /* NONCE superframe */
        uint32_t chunk;
        g0 = (uint16_t)(sfc & 0xfff);
        if (((sfc >> 1) & 1) == 0)                 /* rot0: nonce[31:8] (24 bits) */
            chunk = (tx_nonce >> 8) & 0xffffffu;
        else                                       /* rot1: nonce[7:0] || slot[7:0] (16 bits) */
            chunk = (((tx_nonce & 0xff) << 8) | (uint32_t)(time_slot % AESFH_MI_SLOT_MOD)) & 0xffffffu;
        g1 = (uint16_t)((chunk >> 12) & 0xfff);
        g2 = (uint16_t)( chunk        & 0xfff);
    }
    uint32_t cw[3];
    cw[0] = golay24_encode(g0); cw[1] = golay24_encode(g1); cw[2] = golay24_encode(g2);
    interleave(cw, nib);
}

int aesfh_mi_decode2(const uint8_t nib[AESFH_MI_NIBBLES], aesfh_mi2_word *w)
{
    uint32_t cw[3];
    uint16_t g[3];
    int ok[3];
    deinterleave(nib, cw);
    for (int k = 0; k < 3; k++) ok[k] = (golay24_decode(cw[k], &g[k]) >= 0);

    w->ok = 0; w->beacon = 0; w->chunk_ok = 0; w->rot = 0; w->chunk = 0;

    /* BEACON: strict >=2-of-3 AGREE, and a beacon SFC is always even. This is the ONLY path an
     * acquiring RX trusts, so garbage/misaligned windows (random 12-bit decodes) almost never pass. */
    uint16_t v = 0; int found = 0;
    if      (ok[0] && ok[1] && g[0] == g[1]) { v = g[0]; found = 1; }
    else if (ok[0] && ok[2] && g[0] == g[2]) { v = g[0]; found = 1; }
    else if (ok[1] && ok[2] && g[1] == g[2]) { v = g[1]; found = 1; }
    if (found && (v & 1) == 0) { w->ok = 1; w->beacon = 1; w->sfc = v; return 0; }

    /* NONCE superframe: g0 decoded to an ODD sfc. Only acted on POST-lock (caller knows sfc is odd). */
    if (ok[0] && (g[0] & 1) == 1) {
        w->ok = 1; w->sfc = g[0]; w->rot = (uint8_t)((g[0] >> 1) & 1);
        if (ok[1] && ok[2]) { w->chunk_ok = 1; w->chunk = ((uint32_t)(g[1] & 0xfff) << 12) | (g[2] & 0xfff); }
        return 0;
    }
    return -1;
}

int aesfh_mi_rx_feed2(aesfh_mi_rx *rx, const aesfh_mi2_word *w)
{
    if ((rx->have_lo || rx->have_hi) &&
        (w->sfc < rx->sfc || (uint16_t)(w->sfc - rx->sfc) > SFC_ADJACENT)) {
        rx->have_lo = rx->have_hi = rx->acquired = 0;
    }
    rx->sfc = w->sfc;

    if (!w->beacon && w->chunk_ok) {
        if (w->rot == 0) {                         /* nonce[31:8] */
            rx->nonce   = (rx->nonce & 0x000000ffu) | (w->chunk << 8);
            rx->have_lo = 1; rx->sfc_lo = w->sfc;
        } else {                                   /* nonce[7:0] || slot[7:0] */
            rx->nonce   = (rx->nonce & 0xffffff00u) | ((w->chunk >> 8) & 0xff);
            rx->slot_lo = (uint8_t)(w->chunk & 0xff);
            rx->have_hi = 1; rx->sfc_hi = w->sfc;
        }
    }
    if (rx->have_lo && rx->have_hi) {
        uint16_t d = rx->sfc_hi > rx->sfc_lo ? rx->sfc_hi - rx->sfc_lo : rx->sfc_lo - rx->sfc_hi;
        rx->acquired = (d <= 8);                   /* both halves from the same over (<= a few superframes) */
    }
    return rx->acquired;
}

uint64_t aesfh_slot_reconstruct(uint64_t local_slot, uint8_t slot_lo)
{
    uint64_t base = (local_slot / AESFH_MI_SLOT_MOD) * AESFH_MI_SLOT_MOD + slot_lo;
    /* Pick whichever congruent candidate is nearest our own clock. */
    if (base + AESFH_MI_SLOT_MOD / 2 < local_slot)
        base += AESFH_MI_SLOT_MOD;
    else if (base >= local_slot + AESFH_MI_SLOT_MOD / 2 && base >= AESFH_MI_SLOT_MOD)
        base -= AESFH_MI_SLOT_MOD;
    return base;
}

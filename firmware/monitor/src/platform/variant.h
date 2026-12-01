/* variant.h — the radio's factory variant, decoded exactly as the stock D878 v4.00 firmware decodes it.
 *
 * What it is: every D878 carries a 15-byte factory record at NAND 0x02FA0000 (bank B = +0x20000, the same dual-bank
 * picker as the cal). Stock reads it once at boot, and three things in it change how the radio behaves:
 *   byte 3   the region / band-limit variant 0..17: the RX tuning and TX-permitted windows below
 *   byte 10  Turbo permission: 0 -> the Turbo power level is dropped to High. But stock never lets a stored 0 reach
 *            that reader: its boot code sets the runtime flag to 1 on every boot (see var_decode)
 *   0x120    "1846N": the RF chip is an AT1846N (rf_chip_1846n, rf.inc.c); not in this header
 * Bytes 11..14 are a keypad code; "878#" is the only thing that lets variant 14 stand.
 *
 * How stock uses the variant:
 *   the TX-frequency gate, called on PTT: split at 300 MHz (khz <= 300000 = "VHF"), clamp to TX_VHF / TX_UHF[idx]
 *     (variant 14: 200..300 MHz uses the 220 band) and refuse the key if the channel was outside;
 *   variants 16 and 17 refuse any transmit >= 300 MHz (UHF receive-only units);
 *   the VFO / keypad / list paths clamp receive tuning to RX_VHF / RX_UHF[idx];
 *   variant 1 forces every channel narrowband (chan[8] bits 5:4 cleared);
 *   the factory reformat runs when the model at 0x02FA0010 is not "D878UV" or the serial at 0x030 is not
 *     16 x [0-9A-Z]; it rewrites the record with variant 0, Turbo allowed. This firmware never writes the record: it
 *     decodes it as stock would after its reformat (defaults), and reports that it did.
 *
 * The firmware's own rule on top: a frequency must also be inside the calibrated windows (bandplan.inc.c BP_*), so
 * variants 11/12/14/15 stay capped at 480 MHz and variant 14's 220 band is refused (no per-unit cal or trim there):
 * conservative, never wider.
 *
 * Pure C, no globals: shared with varianthost.c. The tables are a gated mirror of the stock image (check_variant.py).
 */
#ifndef VARIANT_H
#define VARIANT_H
#include <stdint.h>

#define VAR_N 18u
static const uint32_t VAR_TXV_KHZ[VAR_N][2] = {   /* stock lo / hi tables (10 Hz units / 100) */
    {136000u,174000u},   /*  0 */
    {136000u,174000u},   /*  1 */
    {144000u,146000u},   /*  2 */
    {144000u,146000u},   /*  3 */
    {144000u,146000u},   /*  4 */
    {144000u,146000u},   /*  5 */
    {136000u,174000u},   /*  6 */
    {144000u,148000u},   /*  7 */
    {136000u,174000u},   /*  8 */
    {144000u,146000u},   /*  9 */
    {144000u,148000u},   /* 10 */
    {136000u,174000u},   /* 11 */
    {136000u,174000u},   /* 12 */
    {136000u,174000u},   /* 13 */
    {136000u,174000u},   /* 14 */
    {144000u,148000u},   /* 15 */
    {144000u,147000u},   /* 16 */
    {136000u,174000u},   /* 17 */
};

static const uint32_t VAR_TXU_KHZ[VAR_N][2] = {   /* stock lo / hi tables (10 Hz units / 100) */
    {400000u,480000u},   /*  0 */
    {400000u,480000u},   /*  1 */
    {430000u,440000u},   /*  2 */
    {430000u,440000u},   /*  3 */
    {434000u,438000u},   /*  4 */
    {434000u,447000u},   /*  5 */
    {446000u,447000u},   /*  6 */
    {420000u,450000u},   /*  7 */
    {400000u,470000u},   /*  8 */
    {430000u,432000u},   /*  9 */
    {430000u,450000u},   /* 10 */
    {400000u,520000u},   /* 11 */
    {400000u,490000u},   /* 12 */
    {403000u,470000u},   /* 13 */
    {400000u,520000u},   /* 14 */
    {420000u,520000u},   /* 15 */
    {430000u,440000u},   /* 16 */
    {430000u,440000u},   /* 17 */
};

static const uint32_t VAR_RXV_KHZ[VAR_N][2] = {   /* stock lo / hi tables (10 Hz units / 100) */
    {136000u,174000u},   /*  0 */
    {136000u,174000u},   /*  1 */
    {144000u,146000u},   /*  2 */
    {136000u,174000u},   /*  3 */
    {144000u,146000u},   /*  4 */
    {144000u,146000u},   /*  5 */
    {136000u,174000u},   /*  6 */
    {136000u,174000u},   /*  7 */
    {136000u,174000u},   /*  8 */
    {144000u,146000u},   /*  9 */
    {136000u,174000u},   /* 10 */
    {136000u,174000u},   /* 11 */
    {136000u,174000u},   /* 12 */
    {136000u,174000u},   /* 13 */
    {136000u,174000u},   /* 14 */
    {144000u,148000u},   /* 15 */
    {144000u,147000u},   /* 16 */
    {136000u,174000u},   /* 17 */
};

static const uint32_t VAR_RXU_KHZ[VAR_N][2] = {   /* stock lo / hi tables (10 Hz units / 100) */
    {400000u,480000u},   /*  0 */
    {400000u,480000u},   /*  1 */
    {430000u,440000u},   /*  2 */
    {400000u,480000u},   /*  3 */
    {434000u,438000u},   /*  4 */
    {434000u,447000u},   /*  5 */
    {446000u,447000u},   /*  6 */
    {400000u,480000u},   /*  7 */
    {400000u,470000u},   /*  8 */
    {430000u,432000u},   /*  9 */
    {400000u,480000u},   /* 10 */
    {400000u,520000u},   /* 11 */
    {400000u,490000u},   /* 12 */
    {400000u,480000u},   /* 13 */
    {400000u,520000u},   /* 14 */
    {420000u,520000u},   /* 15 */
    {430000u,440000u},   /* 16 */
    {430000u,440000u},   /* 17 */
};
#define VAR_220_LO_KHZ 220000u    /* stock 220 band (variant 14 only), RX and TX alike */
#define VAR_220_HI_KHZ 225000u
#define VAR_SPLIT_KHZ  300000u    /* stock tests f < 0x1c9c381 in 10 Hz units -> khz <= 300000 is the low side */

typedef struct {
    uint8_t idx;        /* region variant 0..17 (after stock's clamps) */
    uint8_t turbo_ok;   /* stock's runtime Turbo flag: always 1 after boot */
    uint8_t code878;    /* bytes 11..14 == "878#" */
    uint8_t reformat;   /* 1 = stock would have reformatted this record at boot (bad model / serial): defaults used */
    uint8_t raw_idx;    /* byte 3 as stored, before the clamps (for display) */
    uint8_t raw_turbo;  /* byte 10 as stored (for display only: no stock reader ever sees it) */
} radio_variant_t;

/* rec15 = NAND +0x000 (15 B), model9 = +0x010 (9 B), serial16 = +0x030 (16 B). Mirrors stock's boot decode order. */
static inline radio_variant_t var_decode(const uint8_t *rec15, const uint8_t *model9, const uint8_t *serial16)
{
    radio_variant_t v = { 0u, 1u, 0u, 0u, rec15[3], rec15[10] };
    static const uint8_t model[7] = { 'D','8','7','8','U','V',0 };            /* stock model string */
    int bad = 0;
    for (int i = 0; i < 7; i++) if (model9[i] != model[i]) bad = 1;
    for (int i = 0; i < 16; i++) {                                            /* stock serial check: [0-9] or [A-Z] */
        uint8_t c = serial16[i];
        if (!((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z'))) bad = 1;
    }
    if (bad) { v.reformat = 1u; return v; }                                   /* stock's reformat defaults */
    static const uint8_t code[4] = { '8','7','8','#' };                       /* stock unlock code */
    v.code878 = 1u;
    for (int i = 0; i < 4; i++) if (rec15[11 + i] != code[i]) v.code878 = 0u;
    uint8_t idx = rec15[3];
    if (idx > 0x11u) idx = 0u;                                                /* stock: variant > 0x11 -> 0 */
    if (!v.code878 && idx == 0x0Eu) idx = 0u;                                 /* stock: variant 14 without "878#" -> 0 */
    v.idx = idx;
    /* Stock's runtime Turbo flag is 1 whatever byte 10 says. Its boot code compares two record bytes: when equal it
     * stores 1; when not, it saves the copy, reloads defaults and spins until the watchdog resets, so the next boot takes
     * the equal arm. The only other writer is the reformat (also 1), and the readers (power level, menu) run after boot.
     * Do not derive this from rec15[10]: a unit with a stored 0 would read "Turbo not allowed" when stock allows it. */
    v.turbo_ok = 1u;
    return v;
}

/* May this radio transmit on khz? Stock's gate (frequency gate + PTT refusal), before the calibration windows. */
static inline int var_tx_ok(const radio_variant_t *v, uint32_t khz)
{
    uint8_t i = v->idx < VAR_N ? v->idx : 0u;
    if (khz > VAR_SPLIT_KHZ) {
        if (i == 16u || i == 17u) return 0;                                   /* UHF receive-only units */
        return khz >= VAR_TXU_KHZ[i][0] && khz <= VAR_TXU_KHZ[i][1];
    }
    if (i == 14u && khz >= 200000u) return khz >= VAR_220_LO_KHZ && khz <= VAR_220_HI_KHZ;
    return khz >= VAR_TXV_KHZ[i][0] && khz <= VAR_TXV_KHZ[i][1];
}
/* May this radio receive on khz? (stock clamps RX tuning to these) */
static inline int var_rx_ok(const radio_variant_t *v, uint32_t khz)
{
    uint8_t i = v->idx < VAR_N ? v->idx : 0u;
    if (khz > VAR_SPLIT_KHZ) return khz >= VAR_RXU_KHZ[i][0] && khz <= VAR_RXU_KHZ[i][1];
    if (i == 14u && khz >= 200000u) return khz >= VAR_220_LO_KHZ && khz <= VAR_220_HI_KHZ;
    return khz >= VAR_RXV_KHZ[i][0] && khz <= VAR_RXV_KHZ[i][1];
}
static inline int var_force_narrow(const radio_variant_t *v) { return v->idx == 1u; }   /* stock: variant 1 = narrowband only */
#endif

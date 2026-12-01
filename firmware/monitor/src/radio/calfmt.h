/* calfmt.h — the per-unit calibration formulas, pure functions over the factory cal image.
 *
 * One implementation, two users (P1): rf.inc.c calls these on g_calimg (the 0x620 bytes of the active NAND cal bank,
 * cal_load), and `make calhost` runs them against a literal transcription of stock's own code on every real cal image
 * held plus synthetic ones (calhost.c). The transcription is independent by construction (P3): it rebuilds stock's RAM
 * layout from the stock loader's copies and reads stock's RAM addresses, while this file reads NAND offsets.
 *
 * The stock D878 v4.00 routines reproduced here:
 *   loader        NAND -> RAM, the 'f' rule on 0x108, default squelch rows when the first byte > 200
 *   TX APC        base[PL] + curve[PL][MHz] - curve[PL][anchor], 200-300 MHz flat, 12-bit DAC
 *   squelch 0x49  the threshold and its packing
 *   freq trim     the UHF table, the VHF table + 220 MHz extension, and their consumer
 *   SCT 0x7a      +0x14 on byte 1 for PL 0/1 only
 *   codec gains   cal 0x92/0x93/0x94 -> codec P1/R0x12 LOL, P1/R0x13 LOR, P1/R0x3C R-MICPGA
 *
 * Where stock's arithmetic wraps or reads past its own table (all OUTSIDE the calibrated windows, or on a segment that
 * descends), this file returns the nearest sane value instead and says so beside the line. Those are the ONLY places
 * the two may differ, and calhost classifies every disagreement against exactly this list:
 *   D1 APC: an erased (0xFF) base -> 0 (PA off); an erased curve entry -> base only; result clamped 0..255
 *      (stock: no erased check, ushort maths & 0xFFF). cf_level_ok() refuses a key on any of these anyway.
 *   D2 APC: outside 136-174 / 200-300 / 400-520 MHz the index is clamped (stock indexes past the level's table).
 *      300-400 MHz -> 0 (stock's (f-400 MHz) wraps).
 *   D3 trim: a DESCENDING segment interpolates signed (stock's uint16 maths wraps to a near-full-scale duty).
 *   D4 trim: below 136 MHz -> table[0]; 174-220 MHz -> table[38] (stock's (f-220 MHz) wraps); 224-225 MHz -> the
 *      extension's last point (stock reads the next table, the APC curve); 310-400 MHz -> table[0] ((f-400) wraps).
 *   D5 squelch: below 136 MHz / 310-400 MHz the row index is 0 (stock's subtraction wraps); above 520 MHz the UHF
 *      index is clamped at 24 (stock reads past the row).
 * Everything else is bit-exact, including stock's quirks inside the windows (the VHF trim fraction is taken from an
 * 8-bit step count, the 0x49 close threshold is an 8-bit byte OR'd in unmasked). */
#ifndef CALFMT_H
#define CALFMT_H
#include <stdint.h>

/* The VHF/UHF divide for the TX APC, named once (stock: TX freq < 20000000 in 10 Hz units). The APC reads a completely
 * different NAND calibration either side of this line. bandplan.inc.c's BP_BAND_SPLIT, the hop guard and
 * check_bandplan.py all pin to it. (The trim and squelch split differently — CF_*_KHZ below — because stock selects them
 * from the channel's BCD frequency byte, chan[0] < 0x20 / < 0x31.) */
#define RF_BAND_SPLIT_KHZ 200000u
#define CF_APC_FLAT_HI_KHZ   300000u   /* APC: f < 0x1c9c381 (10 Hz) -> one flat APC, NAND 0x33, every level */
#define CF_SQL_FLAT_LO_KHZ   200000u   /* squelch: chan[0] >= 0x20 -> flat VHF base, no row, no level term */
#define CF_UHF_SEL_KHZ       310000u   /* squelch and trim: chan[0] >= 0x31 -> the UHF formula */
#define CF_TRIM_VHF_HI_KHZ   174000u   /* trim: f < 0x10980c1 -> the 39-point VHF table */
#define CF_TRIM_220_KHZ      220000u   /* trim: the 220 MHz extension's origin (0x014fb180 in 10 Hz) */

/* ---- TX APC ---------------------------------------------------------------------------------------------------- */
/* NAND layout: per-level base at 0x02+pl (UHF) / 0x22+pl (VHF); per-MHz curves at 0x200 + pl*0x80 (121 entries from
 * 400 MHz, anchor index 60 = 460 MHz) / 0x400 + pl*0x40 (39 entries from 136 MHz, anchor index 19 = 155 MHz). The NAND
 * curves are padded to 0x80 / 0x40 per level; stock's RAM copy is packed (0x79 / 0x27), which only matters past the
 * table's end (D2). pl is stock's 0..3 (Low/Mid/High/Turbo). */
static inline uint8_t cf_apc(const uint8_t *c, uint32_t khz, int pl){
    if(pl<0){ pl=0; } if(pl>3){ pl=3; }
    uint32_t bo,fo,idx,mid; int32_t dd;
    if(khz >= RF_BAND_SPLIT_KHZ && khz <= CF_APC_FLAT_HI_KHZ){   /* stock: 200-300 MHz = one flat value (NAND 0x33), all levels */
        uint8_t f = c[0x33];
        return (f == 0xFFu) ? 0u : f;                             /* D1: erased -> PA off */
    }
    if(khz>=RF_BAND_SPLIT_KHZ){ bo=0x02u+pl; fo=0x200u+(uint32_t)pl*0x80u;  /* UHF: base NAND 0x02, ftab 0x200 (0x80 stride), 400MHz@1MHz, anchor 460 */
        if(khz < 400000u) return 0u;                              /* D2: stock's (f-400 MHz) wraps here; refuse */
        dd=(int32_t)khz-400000; if(dd<0) dd=0; idx=(uint32_t)dd/1000u; if(idx>120u) idx=120u; mid=0x3Cu; }
    else { bo=0x22u+pl; fo=0x400u+(uint32_t)pl*0x40u;             /* VHF: base NAND 0x22, ftab 0x400 (0x40 stride), 136MHz@1MHz, anchor 155 */
        dd=(int32_t)khz-136000; if(dd<0) dd=0; idx=(uint32_t)dd/1000u; if(idx>38u) idx=38u; mid=0x13u; }
    uint8_t base=c[bo];
    if(base==0xFFu) return 0;                                     /* D1: this power level uncalibrated (erased base) -> PA off */
    uint8_t fi=c[fo+idx], fm=c[fo+mid];
    int32_t v=(int32_t)base;
    if(fi!=0xFFu && fm!=0xFFu) v += (int32_t)fi-(int32_t)fm;      /* D1: freq comp only where the curve is programmed */
    if(v<0){ v=0; } if(v>0xFF){ v=0xFF; } return (uint8_t)v;     /* D1: stock is ushort & 0xFFF, written <<4 to DAC0 */
}
/* Is this unit calibrated here? The region-0 TX limit: the level's base byte, its curve entry at this MHz and its anchor
 * must all be programmed, inside the per-MHz table. (The 200-300 MHz flat value is stock's, but no plan reaches it and it
 * is not a measured curve, so it does not count as calibrated.) */
static inline int cf_level_ok(const uint8_t *c, uint32_t khz, int pl){
    if(pl < 0 || pl > 3) return 0;
    uint32_t bo, fo, idx, mid, nmax; int32_t dd;
    if(khz>=RF_BAND_SPLIT_KHZ){ bo=0x02u+(uint32_t)pl; fo=0x200u+(uint32_t)pl*0x80u; dd=(int32_t)khz-400000; mid=0x3Cu; nmax=120u; }
    else                      { bo=0x22u+(uint32_t)pl; fo=0x400u+(uint32_t)pl*0x40u; dd=(int32_t)khz-136000; mid=0x13u; nmax=38u; }
    if(dd < 0 || (uint32_t)dd/1000u > nmax) return 0;              /* outside the per-MHz table: no calibration here */
    idx = (uint32_t)dd/1000u;
    return c[bo] != 0xFFu && c[fo+idx] != 0xFFu && c[fo+mid] != 0xFFu;
}

/* ---- RSSI squelch, AT1846S reg 0x49 ---------------------------------------------------------------------------- */
/* sql = the user level 1..9; analog = an analog channel (stock: (chan[8] & 3) == 0 — only there does the level move the
 * threshold). Rows: VHF NAND 0x500 (20 entries, 2 MHz from 136, reference 10), UHF 0x520 (25, 5 MHz from 400, ref 12);
 * a row whose first byte is > 200 is replaced by stock's built-in row of 0x3C (45 bytes, read from the stock image).
 * Stock's RAM rows are contiguous (VHF then UHF), so a VHF index 20..31 (176-200 MHz) reads the UHF row — reproduced
 * exactly here. */
static inline uint8_t cf_sql_row(const uint8_t *c, uint32_t i){  /* i over the 45-byte RAM pair: 0..19 VHF, 20..44 UHF */
    if(i < 20u) return (c[0x500] > 200u) ? 0x3Cu : c[0x500u + i];
    return (c[0x520] > 200u) ? 0x3Cu : c[0x520u + (i - 20u)];
}
static inline uint16_t cf_sql49(const uint8_t *c, uint32_t khz, int sql, int analog){
    uint8_t lv  = (analog && sql > 1) ? (uint8_t)(sql - 1) : 0u;   /* stock: level-1 on analog, else 0 */
    uint8_t raw;
    if(khz < CF_SQL_FLAT_LO_KHZ){                                  /* chan[0] < 0x20: the VHF formula */
        int32_t dd = (int32_t)khz - 136000; if(dd < 0) dd = 0;     /* D5 */
        uint32_t idx = (uint32_t)dd / 2000u;                       /* 0..31 (199.999 MHz); >= 20 reads the UHF row, as stock */
        raw = (uint8_t)(c[0x29] - (uint8_t)(lv << 1) + cf_sql_row(c, 10u) - cf_sql_row(c, idx));
    } else if(khz < CF_UHF_SEL_KHZ){                               /* chan[0] 0x20..0x30: VHF base alone */
        raw = c[0x29];
    } else {                                                       /* chan[0] >= 0x31: the UHF formula */
        int32_t dd = (int32_t)khz - 400000; if(dd < 0) dd = 0;     /* D5 */
        uint32_t idx = (uint32_t)dd / 5000u; if(idx > 24u) idx = 24u;   /* D5 */
        raw = (uint8_t)(c[0x09] - (uint8_t)(lv << 1) + cf_sql_row(c, 32u) - cf_sql_row(c, 20u + idx));
    }
    uint8_t t = (raw < 0x89u) ? (uint8_t)(0x89u - raw) : 0u;       /* stock: byte maths, >= 0x89 -> 0 (open) */
    return (uint16_t)(((uint16_t)(t & 0x1FFu) << 7) | (uint8_t)(t - 3u));   /* stock's packing: open<<7 | uxtb(t-3), unmasked */
}

/* ---- SCT field 0x7a DMR_OFFSET payload (8 bytes) ---------------------------------------------------------------- */
static inline void cf_off7a(const uint8_t *c, int stock_pl, uint8_t out8[8]){
    for(int i=0;i<8;i++) out8[i] = c[0x100u+(uint32_t)i];
    if(c[0x108] != (uint8_t)'f'){ out8[0] = 0x00u; out8[1] = 0x6Eu; }   /* stock's loader: an unmarked block -> 00 6E */
    if(stock_pl <= 1) out8[1] = (uint8_t)(out8[1] + 0x14u);              /* PL 0/1 only, as stock */
}

/* ---- DMR codec gains (cal struct C bytes 0x12..0x14) ----------------------------------------------------------- */
static inline uint8_t cf_codec_gain(const uint8_t *c, int i){ return (i < 0 || i > 2) ? 0u : c[0x92u + (uint32_t)i]; }

/* ---- reference-oscillator trim (TIMER2 CH0 PWM duty) ----------------------------------------------------------- */
/* Anchors: UHF NAND 0x0A/0x0C/0x0E (400/440/480 MHz), VHF 0x2A/0x2C/0x2E (136/155/174 MHz), 12-bit little-endian.
 * Tables (computed per entry; stock builds them once):
 *   UHF (stock's UHF builder): 13 points @10 MHz from 400: A0, +(A1-A0)/4 x3, A1, +(A2-A1)/4 x3, A2, +(0x1000-A2)/4 x3,
 *       0x1000
 *   VHF (stock's VHF builder): 39 points @1 MHz from 136: V0, +(V1-V0)/19 x18, V1, +(V2-V1)/19 x18, V2
 *       and a 5-point 220 MHz extension: 0xFFF-4s .. 0xFFF-s, 0xFFF with s = (0xFFF-V2)/51 */
/* Trim-anchor validity, per band, covering the mid anchors (u[1] 440 MHz, v[1] 155 MHz) and the UHF low end
 * (u[0] < 0x1000) too: an erased (0xFFFF) or out-of-range anchor would interpolate a duty past 12 bits into TIMER2 CH0CV
 * and put the reference oscillator on the rail, so an invalid trim drives the neutral 2048 instead. Per band, because a
 * unit calibrated on one band only must keep its trim on that band. Stock builds each table from its own band's anchors
 * and tests nothing; the validity test is this firmware's deliberate guard. */
static inline int cf_trim_valid_u(const uint16_t *u){ return u[0]!=0 && u[0]<0x1000u && u[1]<0x1000u && u[2]<0x1000u; }
static inline int cf_trim_valid_v(const uint16_t *v){ return v[0]!=0 && v[1]<0x1000u && v[2]<0x1000u && v[2]>v[0]; }
/* the band cf_trim_duty reads for khz (stock: chan[0] < 0x31 -> the VHF tables) */
static inline int cf_trim_valid_at(const uint16_t *u, const uint16_t *v, uint32_t khz){
    return khz < CF_UHF_SEL_KHZ ? cf_trim_valid_v(v) : cf_trim_valid_u(u);
}
static inline int32_t cf_trim_ut(const uint16_t *u, uint32_t i){
    int32_t a0=u[0], a1=u[1], a2=u[2];
    if(i < 4u)  return a0 + (int32_t)i*((a1-a0)/4);
    if(i < 8u)  return a1 + (int32_t)(i-4u)*((a2-a1)/4);
    if(i < 12u) return a2 + (int32_t)(i-8u)*((0x1000-a2)/4);
    return 0x1000;
}
static inline int32_t cf_trim_vt(const uint16_t *v, uint32_t i){
    int32_t v0=v[0], v1=v[1], v2=v[2];
    if(i < 19u) return v0 + (int32_t)i*((v1-v0)/19);
    if(i < 38u) return v1 + (int32_t)(i-19u)*((v2-v1)/19);
    return v2;
}
static inline int32_t cf_trim_xt(const uint16_t *v, uint32_t i){   /* the 220 MHz extension, i 0..4 */
    int32_t s = (0xFFF - (int32_t)v[2]) / 51;
    return 0xFFF - (int32_t)(4u - (i > 4u ? 4u : i)) * s;
}
static inline uint16_t cf_trim_lerp(int32_t p, int32_t q, uint32_t frac){
    return (uint16_t)(p + (q-p)*(int32_t)frac/10);                 /* = stock's uint16 maths whenever q >= p (D3 otherwise) */
}
static inline uint16_t cf_trim_duty(const uint16_t *u, const uint16_t *v, uint32_t khz){
    if(khz < CF_UHF_SEL_KHZ){                                       /* stock: chan[0] < 0x31 */
        if(khz <= CF_TRIM_VHF_HI_KHZ){
            if(khz < 136000u) return (uint16_t)cf_trim_vt(v, 0u);   /* D4 */
            uint32_t d = khz*100u - 13600000u;                      /* 10 Hz units, as stock */
            uint32_t idx = (uint8_t)(d/100000u);                    /* 1 MHz steps */
            if(idx >= 38u) return (uint16_t)cf_trim_vt(v, 38u);
            /* Stock takes uxtb of the 100 kHz step count before the %10, so above 161.6 MHz (256 steps) the fraction
             * comes from the wrapped count. Reproduced: the factory cal was set on it. */
            uint32_t frac = (uint32_t)(uint8_t)(d/10000u) % 10u;
            return cf_trim_lerp(cf_trim_vt(v, idx), cf_trim_vt(v, idx+1u), frac);
        }
        if(khz < CF_TRIM_220_KHZ) return (uint16_t)cf_trim_vt(v, 38u);   /* D4: stock's (f-220 MHz) wraps */
        uint32_t d = khz*100u - 22000000u;
        uint32_t idx = (uint8_t)(d/100000u);
        if(idx >= 4u) return (uint16_t)cf_trim_xt(v, 4u);           /* idx 4: D4 (stock reads past); >= 5: 0xFFF, stock */
        uint32_t frac = (uint32_t)(uint8_t)(d/10000u) % 10u;
        return cf_trim_lerp(cf_trim_xt(v, idx), cf_trim_xt(v, idx+1u), frac);
    }
    if(khz < 400000u) return (uint16_t)cf_trim_ut(u, 0u);           /* D4 */
    uint32_t d = khz*100u - 40000000u;
    uint32_t idx = (uint8_t)(d/1000000u);                           /* 10 MHz steps */
    if(idx >= 12u) return (uint16_t)cf_trim_ut(u, 12u);
    uint32_t frac = (uint32_t)(uint8_t)(d/100000u) % 10u;           /* 1 MHz steps (never wraps below 655 MHz) */
    return cf_trim_lerp(cf_trim_ut(u, idx), cf_trim_ut(u, idx+1u), frac);
}
#endif

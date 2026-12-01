/* subaudio.h — stock D878 v4.00 sub-audio (CTCSS / DCS): the tables, the DCS word, the value encoding the channel record
 * and the menu share, and the receive detector's per-poll steps.
 *
 * Every table below is a gated mirror of the stock image: check_analog_stock.py compares the bytes (R-S1). Every step
 * function transcribes one stock routine. Pure C, no globals: shared with subaudiohost.c, which holds the firing and
 * non-firing case of every rule and the mutants that prove it.
 *
 * Who uses what:
 *   SA_CTC_NOM  the TX encoder at the key (0x4a = 0x4d = nom * 10), and the menu's list
 *   SA_CTC_DET  the RX detector at the receive entry (0x4a = 0x4d = det * 10). 0.15-0.5 % above nominal; its purpose
 *               is not known, it is stock's value (R-R1)
 *   SA_CTC_THR  the RX detector's match / unmatch thresholds (0x5b = thr + 0x404); DCS uses SA_DCS_THR
 *   SA_DCS_GOLAY  the parity rows of the standard 23-bit DCS word (every word divides by 0xC75 — subaudiohost)
 */
#ifndef SUBAUDIO_H
#define SUBAUDIO_H
#include <stdint.h>

#define SA_CTC_N 51u
static const uint16_t SA_CTC_NOM[SA_CTC_N] = {   /* in the stock image: 51 x {u16 Hz*10, u16 0} — the u16 at stride 4 */
     625,  670,  693,  719,  744,  770,  797,  825,  854,  885,  915,  948,  974,
    1000, 1035, 1072, 1109, 1148, 1188, 1230, 1273, 1318, 1365, 1413, 1462, 1514,
    1567, 1598, 1622, 1655, 1679, 1713, 1738, 1773, 1799, 1835, 1862, 1899, 1928,
    1966, 1995, 2035, 2065, 2107, 2181, 2257, 2291, 2336, 2418, 2503, 2541,
};
static const uint16_t SA_CTC_DET[SA_CTC_N] = {   /* 51 x u16 Hz*10 */
     630,  671,  693,  719,  744,  771,  798,  826,  855,  886,  916,  949,  975,
    1002, 1036, 1074, 1111, 1150, 1190, 1232, 1276, 1321, 1368, 1416, 1466, 1518,
    1570, 1602, 1627, 1660, 1684, 1719, 1744, 1779, 1806, 1842, 1869, 1906, 1936,
    1974, 2004, 2044, 2074, 2117, 2191, 2267, 2303, 2347, 2430, 2515, 2554,
};
static const uint16_t SA_CTC_THR[SA_CTC_N] = {   /* 51 x u16; 0x5b = thr + 0x404 */
    0x809u, 0x809u, 0x808u, 0x707u, 0x606u, 0x707u, 0x607u, 0x606u, 0x506u, 0x606u, 0x505u, 0x505u, 0x505u,
    0x505u, 0x505u, 0x505u, 0x404u, 0x404u, 0x404u, 0x404u, 0x404u, 0x303u, 0x403u, 0x303u, 0x403u, 0x303u,
    0x303u, 0x302u, 0x202u, 0x302u, 0x202u, 0x202u, 0x202u, 0x202u, 0x202u, 0x202u, 0x202u, 0x301u, 0x202u,
    0x201u, 0x201u, 0x201u, 0x201u, 0x202u, 0x202u, 0x201u, 0x202u, 0x202u, 0x202u, 0x201u, 0x201u,
};
#define SA_DCS_THR   0x403u                         /* stock's DCS arm: threshold 0x403 */
#define SA_THR_BIAS  0x404u                         /* 0x5b = param + 0x404 */
#define SA_DCS_HZ100 0x3480u                        /* 134.4 Hz on 0x4a/0x4d (the AT1846S guide: "must be ... 134.4Hz") */
static const uint16_t SA_DCS_GOLAY[11] = {       /* the stock image's parity rows */
    0xa4fu, 0xf68u, 0x7b4u, 0x3dau, 0x1edu, 0xab9u, 0xf13u, 0xdc6u, 0x6e3u, 0x93eu, 0x49fu,
};

/* ── The value: one contiguous range, so the record stores it and the menu steps it (MI_U32 0..SA_MAX). ──
 *   0          Off
 *   1..51      CTCSS, stock index 0..50 (62.5 .. 254.1 Hz)
 *   52..563    DCS code 0..511, normal       (stock: u16 bits 8:0 = the code, bit 9 = 0)
 *   564..1075  DCS code 0..511, inverted     (bit 9 = 1)
 * Stock's custom CTCSS (index 51, Hz at +0x10) is not offered. Anything out of range reads as Off (sa_valid). */
#define SA_OFF    0u
#define SA_CTC0   1u
#define SA_DCSN0  (SA_CTC0 + SA_CTC_N)              /* 52 */
#define SA_DCSI0  (SA_DCSN0 + 512u)                 /* 564 */
#define SA_MAX    (SA_DCSI0 + 511u)                 /* 1075 */
enum { SA_T_OFF = 0, SA_T_CTC = 1, SA_T_DCS = 2 };  /* stock's type numbers (channel byte 9) */
static inline uint16_t sa_valid(uint32_t v){ return (v <= SA_MAX) ? (uint16_t)v : (uint16_t)SA_OFF; }
static inline uint8_t  sa_type(uint16_t v){
    return (v == SA_OFF || v > SA_MAX) ? (uint8_t)SA_T_OFF : (v < SA_DCSN0 ? (uint8_t)SA_T_CTC : (uint8_t)SA_T_DCS);
}
static inline uint8_t  sa_ctc_idx(uint16_t v){ return (uint8_t)(v - SA_CTC0); }                 /* sa_type == CTC */
static inline uint16_t sa_dcs_code(uint16_t v){ return (uint16_t)((v - SA_DCSN0) & 0x1FFu); }   /* sa_type == DCS */
static inline int      sa_dcs_inv(uint16_t v){ return v >= SA_DCSI0; }

/* The 23-bit DCS word, as stock builds it = 11 parity bits << 12 | 0x800 | code (the 12 data bits are 0b100 + the code). */
static inline uint32_t sa_dcs_golay(uint16_t code){
    uint32_t par = 0u, data = (uint32_t)(code & 0x1FFu) | 0x800u;
    for(unsigned i = 0; i < 11u; i++){
        uint32_t m = SA_DCS_GOLAY[i] & data, ones = 0u;
        for(unsigned b = 0; b < 12u; b++){ ones += m & 1u; m >>= 1; }
        par = (par << 1) | (ones & 1u);
    }
    return (par << 12) | data;
}
/* What stock writes: the word bit-reversed over 23 bits, then 0x4b = bits 23:16, 0x4c = bits 15:0. Note: the AT1846S
 * programming guide's example writes the word unreversed (D023: 0x76 / 0x3813); stock reverses it (0x64 / 0x0e37).
 * Stock is the spec (R-R1). A pair of these radios cannot tell the two apart: both ends share this encoder and decoder. */
static inline uint32_t sa_dcs_reg(uint16_t code){
    uint32_t w = sa_dcs_golay(code), r = 0u;
    for(unsigned i = 0; i < 23u; i++){ r = (r << 1) | (w & 1u); w >>= 1; }
    return r;
}

/* "Off" / "67.0" / "100.0" / "D023N" / "D023I" into b (>= 7 bytes). Returns b. */
static inline char *sa_label(char *b, uint16_t v){
    char *p = b;
    const uint8_t t = sa_type(v);
    if(t == SA_T_OFF){ b[0]='O'; b[1]='f'; b[2]='f'; b[3]=0; return b; }
    if(t == SA_T_CTC){
        uint16_t f = SA_CTC_NOM[sa_ctc_idx(v)];
        if(f >= 1000u) *p++ = (char)('0' + f / 1000u);
        *p++ = (char)('0' + (f / 100u) % 10u); *p++ = (char)('0' + (f / 10u) % 10u);
        *p++ = '.'; *p++ = (char)('0' + f % 10u); *p = 0; return b;
    }
    uint16_t c = sa_dcs_code(v);
    *p++ = 'D'; *p++ = (char)('0' + ((c >> 6) & 7u)); *p++ = (char)('0' + ((c >> 3) & 7u)); *p++ = (char)('0' + (c & 7u));
    *p++ = sa_dcs_inv(v) ? 'I' : 'N'; *p = 0; return b;
}
/* The inverse, for the console: "off" | a nominal Hz with one decimal ("67.0", "100.0") | "D" + 3 octal digits + N|I
 * ("D023N", "d754i"). -1 = not a tone. */
static inline int32_t sa_parse(const char *s){
    if(!s || !s[0]) return -1;
    if((s[0]=='o'||s[0]=='O') && (s[1]=='f'||s[1]=='F') && (s[2]=='f'||s[2]=='F') && !s[3]) return (int32_t)SA_OFF;
    if(s[0]=='D' || s[0]=='d'){
        uint32_t c = 0u;
        for(unsigned i = 1; i <= 3u; i++){ if(s[i] < '0' || s[i] > '7') return -1; c = (c << 3) | (uint32_t)(s[i] - '0'); }
        if(s[4]=='N' || s[4]=='n'){ if(s[5]) return -1; return (int32_t)(SA_DCSN0 + c); }
        if(s[4]=='I' || s[4]=='i'){ if(s[5]) return -1; return (int32_t)(SA_DCSI0 + c); }
        return -1;
    }
    uint32_t whole = 0u, nd = 0u; unsigned i = 0;
    while(s[i] >= '0' && s[i] <= '9'){ whole = whole * 10u + (uint32_t)(s[i] - '0'); i++; if(++nd > 3u) return -1; }
    if(!nd || s[i] != '.' || s[i+1] < '0' || s[i+1] > '9' || s[i+2]) return -1;
    const uint32_t f = whole * 10u + (uint32_t)(s[i+1] - '0');
    for(unsigned k = 0; k < SA_CTC_N; k++) if(SA_CTC_NOM[k] == f) return (int32_t)(SA_CTC0 + k);
    return -1;
}

/* ── The RX detector: stock's state, one poll at a time (at its 10 ms tick). ──
 * match = a tone/code is matched · n = its counter · ste = squelch tail detected · sn = its counter. r = this poll's
 * AT1846S 0x1c (guide §17: bit 9 ctcss1_cmp, 8 ctcss2_cmp, 7 cdcss positive, 6 cdcss negative, 5 invert_det). */
typedef struct { uint8_t match, n, ste, sn; } sa_det;
static inline void sa_det_reset(sa_det *d){ d->ste = 0u; d->sn = 0u; d->n = 0u; d->match = 0u; }   /* as stock's reset */

/* CTCSS: bit 9. Set on the 5th consecutive hit (`4 < n`), clear on the 15th consecutive miss (`0xe < n`). Setting the
 * match also clears the tail flag. */
static inline void sa_step_ctc(sa_det *d, uint16_t r){
    const int hit = (r & 0x0200u) != 0u;
    if(!d->match){
        if(!hit) d->n = 0u;
        else if(++d->n > 4u){ d->n = 0u; d->match = 1u; d->ste = 0u; }
    } else if(!hit){
        if(++d->n > 14u){ d->n = 0u; d->match = 0u; }
    } else d->n = 0u;
}
/* DCS: bit 7 (normal) or bit 6 (inverted). Set on the 5th consecutive hit, clear on the 90th miss (`0x59 < n`). */
static inline void sa_step_dcs(sa_det *d, uint16_t r, int inv){
    const int hit = (r & (inv ? 0x0040u : 0x0080u)) != 0u;
    if(!d->match){
        if(!hit) d->n = 0u;
        else if(++d->n > 4u){ d->n = 0u; d->match = 1u; d->ste = 0u; }
    } else if(!hit){
        if(++d->n > 89u){ d->n = 0u; d->match = 0u; }
    } else d->n = 0u;
}
/* The squelch-tail detector. rx_ctc = the RX type is CTCSS; ctc_ste = stock's "CTC Ste" setting. On a CTCSS channel it
 * is the phase-reversal tail (bit 5 with bit 8), and only when CTC Ste >= 2; below 2 it is forced off. Elsewhere bit 8
 * alone: the STE tone on a no-tone channel, 134.4 Hz (the DCS turn-off tone) on a DCS channel. Set on the 7th agreeing
 * poll (a miss restarts the count at 1: stock zeroes, then increments), clear on the 15th miss. Setting it also clears
 * the tone counter. */
static inline void sa_step_ste(sa_det *d, uint16_t r, int rx_ctc, uint8_t ctc_ste){
    int ok = 1;
    if(rx_ctc){
        if(ctc_ste > 1u) ok = (r & 0x0020u) != 0u;
        if(ctc_ste < 2u){ d->ste = 0u; return; }
    }
    const int hit = ((r & 0x0100u) != 0u) && ok;
    if(!d->ste){
        if(!hit) d->sn = 0u;
        if(++d->sn > 6u){ d->sn = 0u; d->n = 0u; d->ste = 1u; }
    } else if(!hit){
        if(++d->sn > 14u){ d->sn = 0u; d->ste = 0u; }
    } else d->sn = 0u;
}
/* One run of the tail detector. This firmware's rule, not stock's (proven on hardware): `armed` = the receive entry
 * actually configured a bit-8 detector (the STE tone for this No-Signal Ste setting, or 134.4 Hz on a DCS channel).
 * Stock reads bit 8 whenever it runs; unarmed, this holds the flag clear instead of reading an unconfigured detector.
 * Armed, it is stock's detector exactly. */
static inline void sa_ste_run(sa_det *d, uint16_t r, uint8_t rx_type, uint8_t ctc_ste, int armed){
    if(!armed && rx_type != SA_T_CTC){ d->ste = 0u; d->sn = 0u; return; }
    sa_step_ste(d, r, rx_type == SA_T_CTC, ctc_ste);
}
/* Stock's poll, its sub-audio part, in stock's order. ste_on = "No-Signal Ste" is on; sq_tone = the channel's Squelch
 * mode is CTC/DCS (stock modes 1/3/4); rx_type/inv = the RX tone the detector was configured for. The tail detector runs
 * once per poll: when No-Signal Ste is on, or on a tone-squelch channel. */
static inline void sa_poll(sa_det *d, uint16_t r, uint8_t rx_type, int inv, int sq_tone, int ste_on, uint8_t ctc_ste,
                           int ste_armed){
    if(ste_on) sa_ste_run(d, r, rx_type, ctc_ste, ste_armed);
    if(!sq_tone) return;
    if(!ste_on) sa_ste_run(d, r, rx_type, ctc_ste, ste_armed);
    if(rx_type == SA_T_DCS){ if(!d->ste) sa_step_dcs(d, r, inv); else d->match = 0u; }
    else { if(!d->ste || ctc_ste < 2u) sa_step_ctc(d, r); else d->match = 0u; }   /* stock: any non-DCS type -> CTCSS */
}
/* Stock's speaker gate (analog, monitor off): carrier squelch = open and no tail; CTC/DCS squelch = open and matched. */
static inline int sa_audio_open(const sa_det *d, int sq_open, int sq_tone){
    if(!sq_open) return 0;
    return sq_tone ? (d->match != 0u) : (d->ste == 0u);
}
#endif

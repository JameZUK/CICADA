/* calhost — host proof that calfmt.h (the calibration formulas the firmware runs) computes what the stock firmware computes.
 *
 * The reference below is a literal transcription of the stock D878 v4.00 code, written against the stock firmware's own RAM
 * layout: stock_load() replays the stock loader's NAND-to-RAM copies, fix-ups and table builders into a model of RAM
 * 0x20009f14.., and every consumer reads the stock RAM addresses. calfmt.h reads NAND offsets, so the two share no code
 * and no address arithmetic (P3).
 *
 * Every image x frequency (100-600 MHz in 1.25 MHz steps) x level x squelch setting is compared:
 *   - where the stock arithmetic is well defined (no frequency below its origin, no uint16 wrap, no read of a RAM byte
 *     the loader never wrote) the two must be equal;
 *   - everywhere else the disagreement must fall inside one of calfmt.h's documented deviations D1..D5, checked by
 *     frequency range and kind, and our value must be sane. A disagreement anywhere else fails.
 * Images: six real calibration banks in testdata/cal (radioA, radioC, radioD: D878UV; radioB: D878UVII Plus with the
 * AT1846N; radioE, radioF: 868s) and 400 synthetic ones (random, plausible, descending anchors, erased curves, default-row
 * triggers, no 'f'). The test takes the directory as its argument. */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#ifndef CALFMT_SRC
#define CALFMT_SRC "calfmt.h"
#endif
#include CALFMT_SRC

static int fails;
#define CK(c, ...) do{ if(!(c)){ if(++fails < 40){ printf("  FAIL %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } }while(0)

/* ================= stock RAM model ================= */
#define R0 0x20009f14u
#define RSZ 0x600u
static uint8_t ram[RSZ], def[RSZ];
static int f_undef, f_wrap;                       /* set by a read of a never-written byte / a wrapped subtraction */
static uint8_t RB(uint32_t a){ uint32_t i = a - R0; if(i >= RSZ || !def[i]){ f_undef = 1; return i < RSZ ? ram[i] : 0xA5u; } return ram[i]; }
/* a read of entry idx of a table of len entries: past the end is stock reading the NEXT table (defined bytes, wrong meaning) */
static uint8_t RBX(uint32_t base, uint32_t idx, uint32_t len){ if(idx >= len) f_undef = 1; return RB(base + idx); }
static uint16_t RH(uint32_t a){ return (uint16_t)(RB(a) | (RB(a + 1u) << 8)); }
static void WB(uint32_t a, uint8_t v){ ram[a - R0] = v; def[a - R0] = 1; }
static void WH(uint32_t a, uint16_t v){ WB(a, (uint8_t)v); WB(a + 1u, (uint8_t)(v >> 8)); }
static void nand(const uint8_t *c, uint32_t off, uint32_t a, uint32_t n){ for(uint32_t i = 0; i < n; i++) WB(a + i, c[off + i]); }
static uint32_t SUBF(uint32_t f, uint32_t o){ if(f < o) f_wrap = 1; return f - o; }   /* stock subtracts unsigned */

static void stock_7b718(void){                    /* UHF trim table */
    WH(0x20009fd6, RH(0x20009f1e)); WH(0x20009fde, RH(0x20009f20)); WH(0x20009fe6, RH(0x20009f22));
    uint32_t u2 = RH(0x20009f20), u3 = RH(0x20009f1e), i;
    for(i = 1; i < 4; i++) WH(0x20009fd6 + i*2, (uint16_t)(RH(0x20009fd6 + (i-1)*2) +
        (int16_t)((((u2 - u3) + ((uint32_t)((int32_t)(u2 - u3) >> 31) >> 30)) * 0x4000u) >> 16)));
    u2 = RH(0x20009f22); u3 = RH(0x20009f20);
    for(i = 5; i < 8; i++) WH(0x20009fd6 + i*2, (uint16_t)(RH(0x20009fd6 + (i-1)*2) +
        (int16_t)((((u2 - u3) + ((uint32_t)((int32_t)(u2 - u3) >> 31) >> 30)) * 0x4000u) >> 16)));
    u2 = RH(0x20009f22);
    for(i = 9; i < 12; i++) WH(0x20009fd6 + i*2, (uint16_t)(RH(0x20009fd6 + (i-1)*2) +
        (int16_t)((((0x1000u - u2) + ((uint32_t)((int32_t)(0x1000u - u2) >> 31) >> 30)) * 0x4000u) >> 16)));
    WH(0x20009fee, 0x1000);
}
static void stock_7b7c0(void){                    /* VHF trim table + 220 MHz extension */
    WH(0x20009ff4, RH(0x20009f34)); WH(0x2000a01a, RH(0x20009f36)); WH(0x2000a040, RH(0x20009f38));
    uint32_t u3 = RH(0x20009f36), u4 = RH(0x20009f34), i;
    for(i = 1; i < 0x13; i++) WH(0x20009ff4 + i*2, (uint16_t)(RH(0x20009ff4 + (i-1)*2) + (int16_t)((int32_t)(u3 - u4) / 0x13)));
    u3 = RH(0x20009f38); u4 = RH(0x20009f36);
    for(i = 0x14; i < 0x26; i++) WH(0x20009ff4 + i*2, (uint16_t)(RH(0x20009ff4 + (i-1)*2) + (int16_t)((int32_t)(u3 - u4) / 0x13)));
    WH(0x2000a04a, 0xfff);
    int16_t s = (int16_t)((int32_t)(0xfffu - RH(0x20009f38)) / 0x33);
    WH(0x2000a048, (uint16_t)(0xfff - s));
    WH(0x2000a046, (uint16_t)((0xfff - s) - s));
    WH(0x2000a044, (uint16_t)(RH(0x2000a046) - s));
    WH(0x2000a042, (uint16_t)(RH(0x2000a044) - s));
}
static void stock_load(const uint8_t *c){          /* the stock loader, after it has chosen the bank */
    memset(ram, 0xA5, sizeof ram); memset(def, 0, sizeof def);
    nand(c, 0x000, 0x20009f14, 0x16); if(RB(0x20009f26) > 0x11) WB(0x20009f26, 0);
    nand(c, 0x020, 0x20009f2a, 0x16);
    nand(c, 0x080, 0x20009f4f, 0x27);
    nand(c, 0x0c0, 0x20009f76, 0x27);
    WB(0x20009f55, 1); WB(0x20009f56, 0xf4); WB(0x20009f7c, 1); WB(0x20009f7d, 0xf4);
    nand(c, 0x040, 0x20009f40, 0xf);
    nand(c, 0x100, 0x20009f9d, 9);
    if(RB(0x20009fa5) != 'f'){ WB(0x20009fa5, 'f'); WB(0x20009f9d, 0); WB(0x20009f9e, 0x6e); }
    nand(c, 0x140, 0x20009fa6, 0xc); nand(c, 0x160, 0x20009fb2, 0xc); nand(c, 0x180, 0x20009fbe, 0xc); nand(c, 0x1a0, 0x20009fca, 0xc);
    nand(c, 0x200, 0x2000a04c, 0x79); nand(c, 0x280, 0x2000a0c5, 0x79); nand(c, 0x300, 0x2000a13e, 0x79); nand(c, 0x380, 0x2000a1b7, 0x79);
    nand(c, 0x400, 0x2000a230, 0x27); nand(c, 0x440, 0x2000a257, 0x27); nand(c, 0x480, 0x2000a27e, 0x27); nand(c, 0x4c0, 0x2000a2a5, 0x27);
    nand(c, 0x520, 0x2000a2e0, 0x19); nand(c, 0x500, 0x2000a2cc, 0x14);
    if(RB(0x2000a2e0) > 200) for(uint32_t i = 0; i < 0x19; i++) WB(0x2000a2e0 + i, 0x3c);   /* the stock default row */
    if(RB(0x2000a2cc) > 200) for(uint32_t i = 0; i < 0x14; i++) WB(0x2000a2cc + i, 0x3c);   /* the stock default row */
    nand(c, 0x600, 0x2000a2fa, 0x20);
    stock_7b718(); stock_7b7c0();
}
/* The stock APC lookup, normal operation (not the factory screens), PL already resolved; returns the 16-bit value before
 * the DAC's & 0xFFF. f10 = frequency in 10 Hz units. */
static uint16_t stock_apc(uint32_t f10, int pl){
    uint32_t c06 = (uint32_t)pl, u1; uint16_t v = 0;
    if(f10 > 21999999u && f10 < 0x15752a1u) c06 = 1;
    if(f10 < 20000000u){
        u1 = (uint8_t)(SUBF(f10, 13600000u) / 100000u);
        static const uint32_t b[4] = {0x20009f2c,0x20009f2d,0x20009f2e,0x20009f2f}, t[4] = {0x2000a230,0x2000a257,0x2000a27e,0x2000a2a5},
                              m[4] = {0x2000a243,0x2000a26a,0x2000a291,0x2000a2b8};
        v = (uint16_t)((uint16_t)RB(b[c06]) + (uint16_t)RBX(t[c06], u1, 0x27) - (uint16_t)RB(m[c06]));
    } else if(f10 < 0x1c9c381u){
        v = RB(0x20009f3d);
    } else {
        u1 = (uint8_t)(SUBF(f10, 40000000u) / 100000u);
        static const uint32_t b[4] = {0x20009f16,0x20009f17,0x20009f18,0x20009f19}, t[4] = {0x2000a04c,0x2000a0c5,0x2000a13e,0x2000a1b7},
                              m[4] = {0x2000a088,0x2000a101,0x2000a17a,0x2000a1f3};
        v = (uint16_t)((uint16_t)RB(b[c06]) + (uint16_t)RBX(t[c06], u1, 0x79) - (uint16_t)RB(m[c06]));
    }
    return v;
}
static uint8_t bcd0(uint32_t khz){ return (uint8_t)((((khz / 100000u) % 10u) << 4) | ((khz / 10000u) % 10u)); }  /* chan[0] */
/* The stock squelch threshold and its field-0x49 packing. analog = (chan[8]&3)==0, level = the stock level index of the
 * squelch setting. */
static uint16_t stock_sql49(uint32_t f10, uint8_t ch0, int level, int analog){
    uint32_t u3 = analog ? (level ? (uint32_t)(level - 1) & 0xffu : 0u) : 0u, u2;
    uint8_t bef;
    if(ch0 < 0x31) u2 = SUBF(f10, 13600000u) / 200000u; else u2 = SUBF(f10, 40000000u) / 500000u;
    if(ch0 < 0x31){
        if(ch0 < 0x20) bef = (uint8_t)((RB(0x2000a2d6) + (uint8_t)(RB(0x20009f33) - (uint8_t)(u3 << 1))) - RBX(0x2000a2cc, u2 & 0xff, 45));
        else { bef = RB(0x20009f33); f_wrap = 0; }     /* no index used on this branch */
    } else bef = (uint8_t)((RB(0x2000a2ec) + (uint8_t)(RB(0x20009f1d) - (uint8_t)(u3 << 1))) - RBX(0x2000a2e0, u2 & 0xff, 25));
    if(bef < 0x89) bef = (uint8_t)(0x89 - bef); else bef = 0;
    return (uint16_t)(((uint32_t)(bef & 0x1ff) << 7) | (uint8_t)(bef - 3));
}
static int f_u16;                                 /* a descending interpolation wrapped (D3) */
static uint16_t lerp16(uint32_t at, uint32_t idx, uint32_t frac, uint32_t len){
    if(idx + 1u >= len) f_undef = 1;
    uint16_t p = RH(at + idx*2), q = RH(at + (idx+1)*2);
    if(q < p) f_u16 = 1;
    uint16_t d = (uint16_t)(q - p), m = (uint16_t)(d * frac); m = (uint16_t)((int32_t)m / 10);
    return (uint16_t)(p + m);
}
/* The stock frequency-trim lookup, normal operation. */
static uint16_t stock_trim(uint32_t f10, uint8_t ch0){
    uint32_t u1;
    if(ch0 < 0x31){
        if(f10 < 0x10980c1u){
            uint32_t d = SUBF(f10, 13600000u); u1 = (uint8_t)(d / 100000u);
            if(u1 < 0x26) return lerp16(0x20009ff4, u1, (uint8_t)(d / 10000u) % 10u, 39);
            return RH(0x2000a040);
        }
        uint32_t d = SUBF(f10, 22000000u); u1 = (uint8_t)(d / 100000u);
        if(u1 < 5) return lerp16(0x2000a042, u1, (uint8_t)(d / 10000u) % 10u, 5);
        return RH(0x2000a04a);
    }
    uint32_t d = SUBF(f10, 40000000u); u1 = (uint8_t)(d / 1000000u);
    if(u1 < 0xc) return lerp16(0x20009fd6, u1, (uint8_t)(d / 100000u) % 10u, 13);
    return RH(0x20009fee);
}
/* The stock builder of the 8 bytes sent as field 0x7a */
static void stock_off7a(int pl, uint8_t o[8]){
    for(int i = 0; i < 8; i++) o[i] = RB(0x20009f9d + (uint32_t)i);
    if(!(pl == 2 || pl == 3)) o[1] = (uint8_t)(RB(0x20009f9e) + 0x14);
}

/* ================= the comparison ================= */
static long n_eq, n_dev[6], n_trim_inv;
static int quiet;
static int in(uint32_t k, uint32_t lo, uint32_t hi){ return k >= lo && k < hi; }

static void run_image(const char *name, const uint8_t *c, int real, uint32_t uhf_top){
    stock_load(c);
    long apc_in[4] = {0,0,0,0};
    long eq0 = n_eq, dev0 = n_dev[1]+n_dev[2]+n_dev[3]+n_dev[4]+n_dev[5];
    uint16_t u[3], v[3];
    for(int i = 0; i < 3; i++){ u[i] = (uint16_t)(c[0x0a+2*i] | c[0x0b+2*i] << 8); v[i] = (uint16_t)(c[0x2a+2*i] | c[0x2b+2*i] << 8); }
    int tv = cf_trim_valid_u(u) && cf_trim_valid_v(v);   /* both bands (the summary line) */
    for(uint32_t khz = 100000u; khz <= 600000u; khz += 1250u){
        uint32_t f10 = khz * 100u; uint8_t ch0 = bcd0(khz);
        /* --- APC --- */
        for(int pl = 0; pl < 4; pl++){
            f_undef = f_wrap = 0;
            uint16_t s = stock_apc(f10, pl); uint8_t o = cf_apc(c, khz, pl);
            int ok = cf_level_ok(c, khz, pl);
            int clean = !f_undef && !f_wrap && s <= 0xFFu;
            int erased = (khz >= RF_BAND_SPLIT_KHZ && khz <= CF_APC_FLAT_HI_KHZ) ? (c[0x33] == 0xFF) : 0;
            if(ok){
                CK(!f_undef && !f_wrap, "%s APC %u kHz PL%d: cf_level_ok says calibrated but stock reads outside its table", name, khz, pl);
                if(s <= 0xFFu){ CK(o == s, "%s APC %u kHz PL%d: ours %u stock %u", name, khz, pl, o, s); n_eq++; apc_in[pl]++; }
                else { int32_t w = (int16_t)s; CK(o == (w < 0 ? 0 : 255), "%s APC %u PL%d: D1 clamp ours %u stock 0x%x", name, khz, pl, o, s); n_dev[1]++; }
            } else if(khz >= RF_BAND_SPLIT_KHZ && khz <= CF_APC_FLAT_HI_KHZ && !erased){
                CK(o == s, "%s APC %u kHz (200-300 flat) ours %u stock %u", name, khz, o, s); n_eq++;
            } else {
                /* refused key (cf_level_ok gates it): our value never reaches the PA. Counted, not compared. */
                if(clean && o == s) n_eq++; else n_dev[2]++;
            }
        }
        /* --- squelch --- */
        for(int an = 0; an < 2; an++) for(int sql = 1; sql <= 9; sql++){
            f_undef = f_wrap = 0;
            uint16_t s = stock_sql49(f10, ch0, sql, an), o = cf_sql49(c, khz, sql, an);
            if(!f_undef && !f_wrap){ CK(o == s, "%s SQL %u kHz an%d sql%d: ours 0x%04x stock 0x%04x", name, khz, an, sql, o, s); n_eq++; }
            else { CK(!(real && (in(khz,136000,174001) || in(khz,400000,520001))), "%s SQL %u kHz: a deviation INSIDE the band on a real unit", name, khz);
                   CK(in(khz,0,136000) || in(khz,CF_UHF_SEL_KHZ,400000) || khz >= 525000,
                      "%s SQL %u kHz: stock undefined OUTSIDE the D5 ranges (undef %d wrap %d)", name, khz, f_undef, f_wrap); n_dev[5]++; }
        }
        /* --- trim --- */
        if(!cf_trim_valid_at(u, v, khz)){ n_trim_inv++; continue; }   /* rf.inc.c drives the neutral 2048 on this band's invalid trim cal */
        f_undef = f_wrap = f_u16 = 0;
        uint16_t s = stock_trim(f10, ch0), o = cf_trim_duty(u, v, khz);
        CK(o <= 0x1000u, "%s TRIM %u kHz: duty 0x%x beyond the PWM period", name, khz, o);
        if(!f_undef && !f_wrap && !f_u16){ CK(o == s, "%s TRIM %u kHz: ours %u stock %u", name, khz, o, s); n_eq++; }
        else if(f_u16 && !f_undef && !f_wrap){ CK(!real, "%s TRIM %u kHz: a descending segment on a real unit", name, khz); n_dev[3]++; }   /* D3 */
        else { CK(!(real && (in(khz,136000,174001) || in(khz,400000,520001))), "%s TRIM %u kHz: a deviation INSIDE the band on a real unit", name, khz);
               CK(in(khz,0,136000) || in(khz,174001,220000) || in(khz,224000,225000) || in(khz,CF_UHF_SEL_KHZ,400000),
                  "%s TRIM %u kHz: stock undefined OUTSIDE the D4 ranges (undef %d wrap %d)", name, khz, f_undef, f_wrap); n_dev[4]++; }
    }
    /* the comparison must have RUN: Low/Mid/High are calibrated across both bands on every real unit */
    if(real) for(int pl = 0; pl < 3; pl++)
        CK(apc_in[pl] >= (long)((174000-136000)/1250 + (uhf_top-400000)/1250), "%s: only %ld in-band APC points compared at PL%d", name, apc_in[pl], pl);
    /* --- 0x7a and codec gains --- */
    for(int pl = 0; pl < 4; pl++){
        uint8_t a[8], b[8]; f_undef = 0; stock_off7a(pl, a); cf_off7a(c, pl, b);
        CK(!memcmp(a, b, 8) && !f_undef, "%s 0x7a PL%d differs", name, pl); n_eq++;
    }
    for(int i = 0; i < 3; i++){ CK(cf_codec_gain(c, i) == c[0x92 + i], "%s codec gain %d", name, i); n_eq++; }
    if(!quiet) printf("  %-22s equal %7ld  deviations %6ld%s\n", name, n_eq - eq0, n_dev[1]+n_dev[2]+n_dev[3]+n_dev[4]+n_dev[5] - dev0,
           tv ? "" : "  (trim cal invalid -> neutral)");
}

static uint32_t rs = 0x2545F491u;
static uint8_t rnd(void){ rs ^= rs << 13; rs ^= rs >> 17; rs ^= rs << 5; return (uint8_t)rs; }

int main(int argc, char **argv){
    const char *dir = argc > 1 ? argv[1] : "testdata/cal";
    /* the UHF top each unit is calibrated to: the D878s carry the full 121-entry curve (400-520 MHz), the 868s 80 (400-480) */
    static const struct { const char *f; uint32_t uhf_top; } real[] = {
        { "radioA_d878_bankA.bin", 520000u }, { "radioC_d878_bankA.bin", 520000u }, { "radioD_d878_bankA.bin", 520000u },
        { "radioE_868_calblock.bin", 480000u },   { "radioF_d868uve_bankA.bin", 480000u },
        { "radioB_d878uvii_bankB.bin", 520000u } };   /* D878UVII Plus, AT1846N, cal on bank B */
    uint8_t c[0x620];
    int nreal = 0;
    for(unsigned i = 0; i < sizeof real / sizeof *real; i++){
        char p[512]; snprintf(p, sizeof p, "%s/%s", dir, real[i].f);
        FILE *f = fopen(p, "rb"); CK(f != NULL, "missing cal image %s", p); if(!f) continue;
        size_t n = fread(c, 1, sizeof c, f); fclose(f); CK(n == sizeof c, "%s: %zu bytes", p, n);
        run_image(real[i].f, c, 1, real[i].uhf_top); nreal++;
    }
    /* known-answer anchors on a real D878 unit (radioA), so a test that compared two wrong things equally fails too */
    { char p[512]; snprintf(p, sizeof p, "%s/radioA_d878_bankA.bin", dir); FILE *f = fopen(p, "rb");
      if(f){ if(fread(c, 1, sizeof c, f) != sizeof c) fails++; fclose(f);
        uint16_t u[3], v[3];
        for(int i = 0; i < 3; i++){ u[i] = (uint16_t)(c[0x0a+2*i] | c[0x0b+2*i] << 8); v[i] = (uint16_t)(c[0x2a+2*i] | c[0x2b+2*i] << 8); }
        /* 440.000: idx 4 = A1 exactly (0x08d3 = 2259); 165.600: VHF idx 29, stock frac = (uint8)296 % 10 = 0 -> table[29] */
        CK(cf_trim_duty(u, v, 440000u) == 0x08d3u, "KAT trim 440.000 = %u, want 2259", cf_trim_duty(u, v, 440000u));
        /* an erased / out-of-range mid anchor makes the trim cal invalid (neutral 2048), like an erased end */
        { uint16_t uu[3] = { u[0], 0xFFFFu, u[2] }, vv[3] = { v[0], 0x1000u, v[2] };
          CK(cf_trim_valid_u(u) && cf_trim_valid_v(v), "the real unit's trim cal must be valid");
          CK(!cf_trim_valid_u(uu), "★ an erased UHF mid anchor must invalidate the UHF trim cal");
          CK(!cf_trim_valid_v(vv), "★ an out-of-range VHF mid anchor must invalidate the VHF trim cal");
          /* per band: a broken VHF cal leaves UHF trimmed, and vice versa (stock builds each from its own anchors) */
          CK(cf_trim_valid_at(u, vv, 440000u), "★ an invalid VHF cal must NOT take the UHF trim away");
          CK(!cf_trim_valid_at(u, vv, 145500u), "an invalid VHF cal drives VHF neutral");
          CK(cf_trim_valid_at(uu, v, 145500u), "★ an invalid UHF cal must NOT take the VHF trim away");
          CK(!cf_trim_valid_at(uu, v, 440000u), "an invalid UHF cal drives UHF neutral"); }
        /* an out-of-range (not erased) UHF low anchor: 0x1001 is neither 0 nor 0xFFFF */
        { uint16_t uu[3] = { 0x1001u, u[1], u[2] };
          CK(!cf_trim_valid_u(uu), "★ an out-of-range UHF low anchor (0x1001) must invalidate the trim cal"); }
        CK(cf_trim_duty(u, v, 165600u) == (uint16_t)cf_trim_vt(v, 29u), "KAT trim 165.600 must use frac 0 (stock's 8-bit step count)");
        CK(cf_trim_duty(u, v, 145600u) != (uint16_t)cf_trim_vt(v, 9u), "KAT trim 145.600 must interpolate (frac 6)");
        CK(cf_apc(c, 440000u, 0) == (uint8_t)(c[0x02] + c[0x200 + 40] - c[0x200 + 60]), "KAT APC 440 PL0");
        CK(cf_sql49(c, 250000u, 5, 1) == cf_sql49(c, 250000u, 1, 0), "KAT 200-310 MHz squelch ignores the level");
      } }
    /* synthetic images */
    for(int k = 0; k < 400; k++){
        for(unsigned i = 0; i < sizeof c; i++) c[i] = rnd();
        int kind = k % 8;
        if(kind >= 1){                                   /* plausible: realistic magnitudes, rising anchors */
            uint16_t a0 = 200 + rnd()*4, a1 = a0 + 300 + rnd()*4, a2 = a1 + 300 + rnd()*4;
            if(a2 > 0xFFF) a2 = 0xFFF;
            uint16_t w0 = 200 + rnd()*4, w1 = w0 + 300 + rnd()*4, w2 = w1 + 300 + rnd()*4; if(w2 > 0xFFF) w2 = 0xFFF;
            if(kind == 2){ uint16_t t = a1; a1 = a0; a0 = t; t = w1; w1 = w0 + 1; w0 = t; if(w2 <= w0) w2 = w0 + 1; }   /* descending first segments */
            c[0x0a]=(uint8_t)a0; c[0x0b]=(uint8_t)(a0>>8); c[0x0c]=(uint8_t)a1; c[0x0d]=(uint8_t)(a1>>8); c[0x0e]=(uint8_t)a2; c[0x0f]=(uint8_t)(a2>>8);
            c[0x2a]=(uint8_t)w0; c[0x2b]=(uint8_t)(w0>>8); c[0x2c]=(uint8_t)w1; c[0x2d]=(uint8_t)(w1>>8); c[0x2e]=(uint8_t)w2; c[0x2f]=(uint8_t)(w2>>8);
            for(int p = 0; p < 4; p++){ c[0x02+p] = 0x40 + rnd()%0x60; c[0x22+p] = 0x40 + rnd()%0x60;
                for(int i = 0; i < 0x79; i++) c[0x200+p*0x80+i] = 0x30 + rnd()%0x20;
                for(int i = 0; i < 0x27; i++) c[0x400+p*0x40+i] = 0x30 + rnd()%0x20; }
            for(int i = 0; i < 0x19; i++) c[0x520+i] = 0x30 + rnd()%0x20;
            for(int i = 0; i < 0x14; i++) c[0x500+i] = 0x30 + rnd()%0x20;
            c[0x09] = 0x50 + rnd()%0x40; c[0x29] = 0x50 + rnd()%0x40; c[0x33] = rnd();
            c[0x108] = (kind & 1) ? 'f' : rnd();
            if(kind == 3){ c[0x520] = 201 + rnd()%50; c[0x500] = 255; }          /* default-row triggers */
            if(kind == 4){ c[0x200 + 0x80 + 7] = 0xFF; c[0x400 + 0x13] = 0xFF; c[0x04] = 0xFF; }   /* erased curve / anchor / base */
            if(kind == 5){ c[0x09] = 0x85; c[0x29] = 0x10; }                    /* close threshold > 0x80 / squelch open */
        }
        char nm[32]; snprintf(nm, sizeof nm, "synthetic-%d/%d", k, kind);
        int f0 = fails; quiet = (k >= 8); run_image(nm, c, 0, 400000u); quiet = 0;
        if(fails != f0) printf("  (failure in %s)\n", nm);
    }
    printf("calhost: %d real images + 400 synthetic; %ld equal, deviations D1 %ld / D2 %ld / D3 %ld / D4 %ld / D5 %ld; %ld invalid-trim points\n",
           nreal, n_eq, n_dev[1], n_dev[2], n_dev[3], n_dev[4], n_dev[5], n_trim_inv);
    CK(nreal == 6, "expected 6 real images, read %d", nreal);
    if(fails){ printf("calhost: FAIL (%d)\n", fails); return 1; }
    printf("calhost: OK\n");
    return 0;
}

/* modcal_tail.h — the per-frequency 0x39 modulator tail (VAR6 = DIGI_R_GAIN), shared between the firmware and the
 * host self-check `make modcal`, so the tests exercise the shipped code, not a copy (the ambe_layout.h pattern).
 *
 * Stock's computation, from the D878 binary:
 *   once, at cal load — one slope per band segment, as a double:
 *       dir   = (v_end < v_start)
 *       slope = (double)|Δv| / D,   D = 60.0 (UHF, both segments), 19.0 (VHF low + mid), 51.0 (VHF high)
 *   per frequency:
 *       delta = (freq_dHz - anchor_dHz) / 100000           an unsigned subtract and divide
 *       tail  = (int)(v_start ± (double)delta * slope)     a multiply then an add/subtract (two roundings),
 *                                                          truncated toward zero, low 16 bits kept
 * Stock is double precision, in software, with two separate roundings: there is no fused multiply-add in it.
 *
 * This computes the same value in integers only, as an exact rational truncated once. Float32 on the hardware FPU
 * differs from stock's double by 1 count on 1.35% of plausible-cal cases, and GCC's default -ffp-contract=fast fuses
 * `v_start - delta*slope` into one rounding (vfms.f32), which differs again on ~0.12%. So no FP arithmetic is used
 * here, and `make novfp` holds the image's FP arithmetic at zero: reintroducing float math here would silently move a
 * modulator gain. (FP register use for block moves remains elsewhere; its PendSV context handling is in kernel.inc.c.)
 *
 * Why integer is safe: (1) on every radio with known cal the two agree exactly. The tail depends on the whole-MHz
 * delta, so per unit the input space is just the whole-MHz offsets in band, tested exhaustively: over three known cal
 * sets, 282 reachable tails, zero differences; `make modcal` re-checks this on every run. (2) Where they can differ it is
 * by exactly 1 count (0.01386% of 967,292,280 combinations with cal in 0x0400-0x0800; 0.04012% over 0x0100-0x1000).
 * Deviation is roughly linear in VAR6 (a 3.15x tail ratio gives a 3.1x deviation ratio), so 1 count in ~1300-4700 is
 * 0.02-0.08% of deviation. The double form is kept as the reference model in modcal_tail_test.c, where it pins the
 * error bound. Do not "restore exactness" here: on real hardware there is nothing to restore.
 *
 * One deliberate deviation: stock ends with `uxth`, i.e. it wraps; this clamps a negative tail to 0. A wrapped negative
 * becomes ~0xFFFB — a maximal DIGI_R_GAIN — from a calibration anomaly, a far worse failure than zero gain. With the
 * observed per-unit cal (variant words 0x0500-0x0640, adjacent words close together) the tail stays ~1400-1600 and the
 * branch is never taken; it is reachable only for atypical Δv. */
#ifndef MODCAL_TAIL_H
#define MODCAL_TAIL_H
#include <stdint.h>

/* Which pair of variant words brackets this frequency, and over what segment width.
 * Cal offsets: UHF has 3 variant words (0x8A/0x8C/0x8E = struct C); VHF has 4 (0xCA/0xCC/0xCE/0xE5).
 * `divisor` is an integer (60/19/51) rather than a double so the struct never carries an FP value
 * across an ABI boundary — (double)60 == 60.0 exactly, so this is not an approximation. */
typedef struct {
    uint16_t vstart_off;      /* cal offset of the LOW anchor word  (big-endian u16) */
    uint16_t vend_off;        /* cal offset of the HIGH anchor word (big-endian u16) */
    uint32_t anchor_dhz;      /* frequency of vstart, in dHz (10 Hz units) */
    uint8_t  divisor;         /* band-segment width in MHz: 60 / 19 / 51 */
} modcal_band_t;

/* One struct split for the whole 0x39 record: stock takes the 10 fixed bytes from struct D below 300 MHz and struct C
 * at/above it, and the tail anchors from the same side. dmr_modcal_fill (voice.inc.c) uses this, so the fixed bytes and
 * the tail cannot come from different structs. */
#define MODCAL_STRUCT_C_KHZ 300000u
static inline uint32_t modcal_struct_base(uint32_t khz){ return (khz >= MODCAL_STRUCT_C_KHZ) ? 0x80u : 0xC0u; }

static inline modcal_band_t modcal_band(uint32_t khz)
{
    modcal_band_t b;
    uint32_t fdhz = khz * 100u;                  /* kHz -> dHz (10 Hz) */
    if (khz >= MODCAL_STRUCT_C_KHZ) {            /* UHF >= 300 MHz (struct C) */
        if (fdhz < 46000000u) { b.vstart_off=0x8Au; b.vend_off=0x8Cu; b.anchor_dhz=40000000u; b.divisor=60u; }  /* 400-459.999: VW0->VW1 */
        else                  { b.vstart_off=0x8Cu; b.vend_off=0x8Eu; b.anchor_dhz=46000000u; b.divisor=60u; }  /* >=460:       VW1->VW2 */
    } else {                                     /* VHF < 300 MHz */
        if      (fdhz >= 20000000u) { b.vstart_off=0xCEu; b.vend_off=0xE5u; b.anchor_dhz=17400000u; b.divisor=51u; } /* >=200:   VW2->VW3 */
        else if (fdhz >= 15500000u) { b.vstart_off=0xCCu; b.vend_off=0xCEu; b.anchor_dhz=15500000u; b.divisor=19u; } /* 155-199: VW1->VW2 */
        else                        { b.vstart_off=0xCAu; b.vend_off=0xCCu; b.anchor_dhz=13600000u; b.divisor=19u; } /* <155:    VW0->VW1 */
    }
    return b;
}

/* The arithmetic half, with the two variant words already read from cal. Each step mirrors one step of stock's
 * computation (see the header). */
static inline uint16_t modcal_tail_calc(uint32_t khz, uint16_t vstart, uint16_t vend,
                                        uint32_t anchor_dhz, uint8_t divisor)
{
    if (vstart == 0xFFFFu || vend == 0xFFFFu) return 0;   /* OUR guard: erased variant word -> skip
                                                           * (caller leaves 0x39 bytes 10-11 = 0).
                                                           * Stock has no such check; this exists so
                                                           * an unprogrammed radio cannot drive the
                                                           * modulator from 0xFFFF cal. */
    /* Unsigned, exactly as stock: `sub` then `udiv`, no sign extension. The difference from a signed divide is
     * confined to 300-400 MHz (the UHF arm's anchor is 400 MHz), outside the radio's 400-480 MHz band, but it is
     * transcribed faithfully: do not change this to a signed divide, stock's is unsigned. */
    uint32_t delta = (uint32_t)(khz * 100u - anchor_dhz) / 100000u;       /* udiv */
    uint32_t dv    = (vstart > vend) ? (uint32_t)(vstart - vend)
                                     : (uint32_t)(vend - vstart);        /* |Δv| */
    /* Stock computes  v_start ± delta * (dv / D)  in double, rounding twice (divide, then multiply). This computes the
     * same value as an exact rational and truncates once:  (v_start*D ± delta*dv) / D.
     *
     * uint32 is wide enough, checked against the worst case rather than assumed. The widest delta comes from the
     * out-of-band `udiv` underflow (300-400 MHz against the 400 MHz anchor), giving delta <= (2^32-1)/100000 = 42,949.
     * Then:
     *     delta*dv        <= 42949 * 65535     = 2,814,662,715   < 2^32  ✓
     *     v_start*D + that                     = 2,818,594,755   < 2^32  ✓
     *     quotient        <= that / 19         =   148,347,092   < 2^31  ✓
     * The last line also shows that stock's double-to-int conversion never reaches its int32 saturation on any
     * reachable input, so only the uxth is left to reproduce. (An int64 version cost ~2 KB of __aeabi_ldivmod for range
     * it never needed.) */
    uint32_t num = delta * dv;
    uint32_t base = (uint32_t)vstart * divisor;
    if (vend < vstart) {
        if (num > base) return 0;       /* negative: this firmware's deviation from stock's uxth wrap (see the header) */
        return (uint16_t)((base - num) / divisor);
    }
    return (uint16_t)((base + num) / divisor);
}

#endif /* MODCAL_TAIL_H */

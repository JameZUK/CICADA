/* test_iv_reuse — the LOAD-BEARING KAT for the v3 advancing in-band IV.
 *
 * WHY. v3 keys every superframe from a per-superframe ADVANCING IV. Its one sharp crypto risk is keystream
 * reuse, and that must be *proven on host before any firmware*. This is that proof. It covers the reuse
 * traps (a bare-random IV_0 has a birthday collision; an RTC-time IV_0 repeats when the RTC is stopped —
 * the safe source is a MONOTONIC persistent over-counter) AND the TWO-RADIO trap:
 *
 *   Warning: TWO-RADIO REUSE. This is a two-radio system sharing ONE seed and (FH off) ONE slot. If both
 *   radios ran an independent monotonic over-counter from 0, radio A's over #5 and radio B's over #5
 *   would both give IV_0 = 5*SPAN -> identical K_sf -> a two-time pad across the two radios. So IV_0
 *   is PARTITIONED BY TRANSMITTER ROLE: the 32-bit IV space is split in half by bit 31 (role 0 = the
 *   lower-DMR-ID radio, role 1 = the higher), and the monotonic over-counter fills bits [30:12]:
 *
 *       IV_0(role,over) = ((uint32_t)(role&1) << 31) | (((uint32_t)(over & OVER_MASK)) << IV_SPAN_LOG2)
 *       IV_sf           = IV_0 + sf                                    (sf in [0, MAX_SF), MAX_SF <= SPAN)
 *       K_sf            = aesfh_session_init(seed, time_slot, IV_sf)   (PER-SUPERFRAME re-key, stock's model)
 *
 *   The role rides in the IV itself (bit 31 of every IV_sf) — the reliable in-band channel — so the
 *   receiver derives the right key from the IV it HEARS, with no separate role knowledge. Uniqueness:
 *   role separates the two radios (disjoint halves); the monotonic counter separates each radio's own
 *   overs; MAX_SF <= SPAN separates the superframes within an over. No two (role, over, sf) triples
 *   share an (slot, IV_sf) below the per-role wrap at over = 2^19, which slot rotation then covers.
 *   Note: this partition is for exactly TWO transmitters. N>2 needs more role bits (fewer overs); out of
 *   scope here.
 *
 * The R-C3 fault-injections (separate make targets) each MUST detect reuse and fail:
 *   AESFH_IV_SPAN=512   -> SPAN < MAX_SF, per-over ranges overlap (the intra-radio guard).
 *   AESFH_IV_NOROLE     -> role bit forced to 0, so the two radios collide (the inter-radio guard).
 */
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include "derive.h"

/* --- v3 parameters (the firmware mirrors these) --- */
#ifndef AESFH_IV_SPAN
#define AESFH_IV_SPAN 4096u          /* 2^12 IVs allocated per over (== the old 12-bit SFC range) */
#endif
#define AESFH_IV_SPAN_LOG2 12u        /* log2(4096); IV_0 = over << this, so over fills bits above SPAN */
#define AESFH_IV_OVER_BITS 19u        /* over-counter width: 32 - 1 (role) - 12 (sf) = 19 bits */
#define AESFH_IV_OVER_MASK ((1u << AESFH_IV_OVER_BITS) - 1u)   /* 0x7FFFF */
/* Max superframes in one over, from the 300 s key-down interlock (MP_PA_INTERLOCK_S): 300000/360 ~= 834.
 * We assert the design invariant MAX_SF <= AESFH_IV_SPAN so the per-over IV ranges never overlap. */
#define MAX_SF        900u           /* > 834 (324 s), safe upper bound; must stay <= AESFH_IV_SPAN */
#define SUBFRAMES     18u

/* IV_0 for (transmitter role, over index). Role bit at 31 partitions the two radios; the monotonic
 * over-counter fills [30:12]; sf fills [11:0]. Under AESFH_IV_NOROLE the role bit is dropped (R-C3). */
static uint32_t iv0_role(unsigned role, uint64_t over)
{
    uint32_t base = ((uint32_t)(over & AESFH_IV_OVER_MASK)) << AESFH_IV_SPAN_LOG2;
#ifdef AESFH_IV_NOROLE
    (void)role; return base;                        /* fault injection: both radios share the lower half */
#else
    return ((uint32_t)(role & 1u) << 31) | base;
#endif
}
static uint32_t iv0(uint64_t over)                    { return iv0_role(0, over); }               /* role-0 shorthand */
static uint32_t iv_sf_role(unsigned role, uint64_t over, uint32_t sf) { return iv0_role(role, over) + sf; }
static uint32_t iv_sf(uint64_t over, uint32_t sf)     { return iv_sf_role(0, over, sf); }

/* the whole per-superframe keystream (18 sub-frames x the crypt footprint), through the real primitive */
static void ks_of(const uint8_t seed[32], uint64_t slot, uint32_t iv, uint8_t out[SUBFRAMES][16])
{
    aesfh_session s; aesfh_session_init(&s, seed, slot, iv);
    uint8_t zero[16] = {0};
    for (uint32_t sub = 0; sub < SUBFRAMES; sub++)
        aesfh_frame_crypt(&s, sub, zero, out[sub], 16);
}

int main(void)
{
    uint8_t seed[32]; for (int i = 0; i < 32; i++) seed[i] = (uint8_t)(0xA1 ^ (i * 7));
    int fail = 0;

    /* 0. DESIGN INVARIANT: the whole non-overlap proof rests on MAX_SF <= SPAN. */
    if (MAX_SF > AESFH_IV_SPAN) {
        printf("  FAIL: MAX_SF (%u) > AESFH_IV_SPAN (%u) -> IV ranges overlap -> reuse\n",
               MAX_SF, AESFH_IV_SPAN);
        fail = 1;
    } else {
        printf("  ok: MAX_SF=%u <= IV_SPAN=%u -> per-over IV ranges are disjoint\n", MAX_SF, AESFH_IV_SPAN);
    }

    /* 1. Within one over, every superframe's IV is distinct (counter advance). */
    {
        uint32_t seen_lo = iv_sf(12345, 0), seen_hi = iv_sf(12345, MAX_SF - 1);
        if (seen_hi - seen_lo != MAX_SF - 1) { printf("  FAIL: intra-over IV not contiguous\n"); fail = 1; }
        else printf("  ok: intra-over IVs contiguous [%08x..%08x], all distinct\n", seen_lo, seen_hi);
    }

    /* 2. Across overs sharing ONE (worst-case pinned) slot, NO (slot,IV_sf) collision below the wrap.
     *    Structural: ranges are disjoint. Spot-check the boundary IVs of many overs are all unique. */
    {
        const uint64_t pinned_slot = 7;             /* pinned == FH off; also models a stopped-RTC constant */
        int adj_ok = 1;
        for (uint64_t o = 0; o < 100000; o++) {
            uint32_t last = iv_sf(o, MAX_SF - 1), next = iv_sf(o + 1, 0);
            if (last >= next && (o + 1) <= AESFH_IV_OVER_MASK) { adj_ok = 0; break; }
        }
        if (!adj_ok) { printf("  FAIL: adjacent-over IV ranges overlap below wrap\n"); fail = 1; }
        else printf("  ok: 100000 adjacent-over pairs disjoint on pinned slot=%llu (reboot-continued counter)\n",
                    (unsigned long long)pinned_slot);

        /* direct keystream distinctness: same slot, three overs, their IVs must give different keystreams */
        uint8_t a[SUBFRAMES][16], b[SUBFRAMES][16], c[SUBFRAMES][16];
        ks_of(seed, pinned_slot, iv_sf(0, 5),   a);
        ks_of(seed, pinned_slot, iv_sf(1, 5),   b);   /* next over, same sf offset */
        ks_of(seed, pinned_slot, iv_sf(0, 6),   c);   /* same over, next superframe */
        if (memcmp(a, b, sizeof a) == 0) { printf("  FAIL: cross-over keystream REUSED (same slot)\n"); fail = 1; }
        else if (memcmp(a, c, sizeof a) == 0) { printf("  FAIL: adjacent-superframe keystream REUSED\n"); fail = 1; }
        else printf("  ok: distinct IV -> distinct AES-CTR keystream (cross-over AND cross-superframe)\n");
    }

    /* 2b. TWO-RADIO: the two transmitters share seed AND slot but must NEVER share an IV_sf. Every
     *     over/sf of role 0 lives in the low half of the IV space, role 1 in the high half. Prove the
     *     worst case — the SAME over index and sf on both radios — gives distinct IVs and keystreams. */
    {
        const uint64_t slot = 7;
        int reuse = 0;
        for (uint64_t o = 0; o < 4096; o++)
            for (uint32_t sf = 0; sf < 4; sf++)
                if (iv_sf_role(0, o, sf) == iv_sf_role(1, o, sf)) { reuse = 1; break; }
        uint8_t ka[SUBFRAMES][16], kb[SUBFRAMES][16];
        ks_of(seed, slot, iv_sf_role(0, 5, 3), ka);    /* radio A (role 0), its over #5 */
        ks_of(seed, slot, iv_sf_role(1, 5, 3), kb);    /* radio B (role 1), its over #5 — SAME index */
        if (reuse || memcmp(ka, kb, sizeof ka) == 0) {
            printf("  FAIL: two-radio reuse — role 0 and role 1 share an IV/keystream at the same over\n"); fail = 1;
        } else {
            printf("  ok: two radios, shared seed+slot, same over index -> disjoint IV halves, distinct keystream\n");
        }
    }

    /* 3. The per-role wrap boundary is REAL and far, and slot rotation covers it (R-P4). */
    {
        uint64_t wrap_over = ((uint64_t)AESFH_IV_OVER_MASK) + 1;     /* 2^19 = 524288 overs per role */
        if (iv0(0) != iv0(wrap_over)) { printf("  FAIL: wrap arithmetic wrong\n"); fail = 1; }
        else {
            uint8_t w0[SUBFRAMES][16], w1[SUBFRAMES][16];
            ks_of(seed, 7,  iv_sf(0, 0),          w0);
            ks_of(seed, 8,  iv_sf(wrap_over, 0),  w1);   /* same IV, DIFFERENT slot */
            if (memcmp(w0, w1, sizeof w0) == 0) { printf("  FAIL: slot rotation did NOT separate the wrap\n"); fail = 1; }
            else printf("  ok: IV wraps at over=%llu (~524k overs/role/slot); slot rotation separates it\n",
                        (unsigned long long)wrap_over);
        }
    }

    /* 4. CONTROL (R-P3): a WRONG slot on the SAME IV must give a different keystream (proves the slot
     *    is bound into the key — a receiver on the wrong slot decrypts to garbage, never the same stream). */
    {
        uint8_t right[SUBFRAMES][16], wrong[SUBFRAMES][16];
        ks_of(seed, 100, iv_sf(42, 3), right);
        ks_of(seed, 101, iv_sf(42, 3), wrong);
        if (memcmp(right, wrong, sizeof right) == 0) { printf("  FAIL: slot NOT bound into the key\n"); fail = 1; }
        else printf("  ok: control — wrong slot, same IV -> different keystream (slot is in the key)\n");
    }

    /* 5. The REJECTED alternative, made concrete: a bare-RANDOM IV_0 (not monotonic) can collide.
     *    It is not used; this documents WHY, and that the KAT would catch it. */
    {
        uint32_t rnd_a = 0x51234000u, rnd_b = rnd_a + 3;   /* < MAX_SF apart: the birthday case */
        uint8_t a[SUBFRAMES][16], b[SUBFRAMES][16];
        ks_of(seed, 7, rnd_a + 5, a);
        ks_of(seed, 7, rnd_b + 2, b);   /* rnd_a+5 == rnd_b+2 -> SAME IV -> SAME keystream */
        if (memcmp(a, b, sizeof a) == 0)
            printf("  ok: documented — a random IV_0 CAN alias (why monotonic IV_0 is mandatory)\n");
        else { printf("  FAIL: the random-IV_0 alias demo did not alias (model wrong)\n"); fail = 1; }
    }

    printf(fail ? "test_iv_reuse: FAIL\n" : "test_iv_reuse: PASS — v3 advancing IV has no keystream reuse (single- or two-radio) in the envelope\n");
    return fail;
}

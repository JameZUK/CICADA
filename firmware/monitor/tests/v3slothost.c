/* v3slothost.c — host test of v3slot.h: the receiver recovers the sender's key-down slot from the v3 IV.
 * A stand-in slot function (t / 30 — the uniform schedule's slot) is enough: what is under test is the time arithmetic
 * and the boundary flag, not the dwell schedule (hopschedhost owns that). `make` runs it, and sed-made mutants of
 * v3slot.h (Makefile V3SLOT_MUTS) must each fail it. V3SLOT_SRC lets the Makefile substitute a mutant copy. */
#include <stdio.h>
#include <stdint.h>
#ifndef V3SLOT_SRC
#define V3SLOT_SRC "v3slot.h"
#endif
#include V3SLOT_SRC

static int fails = 0;
#define CK(c, msg) do { if (!(c)) { printf("FAIL: %s\n", msg); fails++; } } while (0)
static uint32_t slot30(uint32_t t) { return t / 30u; }

int main(void)
{
    int amb;
    /* 1. a re-arm 36 s into an over: the receiver's clock is in slot 33, the sender keyed in slot 32 */
    {   uint32_t kd_s = 963;                                     /* key-down at 963.0 s  -> slot 32 */
        uint32_t sf = 100;                                       /* 100 superframes later = 36.0 s */
        uint64_t now = (uint64_t)kd_s * 1000u + sf * V3SLOT_SF_MS + V3SLOT_LAT_MS;   /* 999.67 s -> local slot 33 */
        uint32_t s = v3slot_resolve((uint32_t)(now / 1000u), (uint16_t)(now % 1000u), sf, slot30, &amb);
        CK(s == 32 && slot30((uint32_t)(now / 1000u)) == 33, "a re-arm past the boundary must key with the SENDER's slot (32), not the local one (33)");
        CK(!amb, "a key-down 18 s inside its slot is not ambiguous"); }
    /* 2. the IV's high bits (role bit 31, the over counter in 30:12) must not move the estimate */
    {   uint32_t iv = 0x80000000u | (0x1234u << 12) | 100u;
        uint64_t now = 963000u + 100u * V3SLOT_SF_MS + V3SLOT_LAT_MS;
        CK(v3slot_resolve((uint32_t)(now / 1000u), (uint16_t)(now % 1000u), iv, slot30, &amb) == 32, "role/over bits of the IV must be masked off");
    }
    /* 3. a long over: 290 s (805 superframes) — still the key-down slot */
    {   uint64_t now = 963000u + 805u * V3SLOT_SF_MS + V3SLOT_LAT_MS;
        CK(v3slot_resolve((uint32_t)(now / 1000u), (uint16_t)(now % 1000u), 805u, slot30, &amb) == 32, "a 290 s over must still resolve the key-down slot");
    }
    /* 4. the head of an over (sf 0): the slot it keyed in */
    {   uint64_t now = 975000u + V3SLOT_LAT_MS;
        CK(v3slot_resolve((uint32_t)(now / 1000u), (uint16_t)(now % 1000u), 0u, slot30, &amb) == 32 && !amb, "sf 0 resolves its own slot");
    }
    /* 5. key-down within the tolerance of a boundary (960.3 s -> slot 32): the straddle is resolved by the IV's slot bit */
    {   uint64_t now = 960300u + 50u * V3SLOT_SF_MS + V3SLOT_LAT_MS;
        uint32_t iv = (0x200u << V3SLOT_PAR_SHIFT) | 50u;            /* over 0x200: LSB 0 = slot 32's LSB */
        uint32_t s5 = v3slot_resolve((uint32_t)(now / 1000u), (uint16_t)(now % 1000u), iv, slot30, &amb);
        CK(amb == 2 && s5 == 32, "a key-down 0.3 s after a boundary: straddled, and the IV's slot bit must pick slot 32");
    }
    /* 5b. the mirror: key-down 0.3 s BEFORE the boundary (959.7 s -> slot 31), IV slot bit 1 -> slot 31 */
    {   uint64_t now = 959700u + 50u * V3SLOT_SF_MS + V3SLOT_LAT_MS;
        uint32_t iv = (0x201u << V3SLOT_PAR_SHIFT) | 50u;
        uint32_t s5 = v3slot_resolve((uint32_t)(now / 1000u), (uint16_t)(now % 1000u), iv, slot30, &amb);
        CK(amb == 2 && s5 == 31, "a key-down 0.3 s before a boundary: the IV's slot bit must pick slot 31");
    }
    /* 6. Closed loop: the sender draws its over index by the TX rule (v3slot_over_ok, skipping a mismatch, strictly
     *    increasing) for a key-down every 50 ms across a boundary; the receiver, late, resolves it — always the sender's
     *    slot, and every straddle is resolved (none left at amb 1). */
    {   uint32_t over = 0x300u, last = 0u, wrong = 0u, unres = 0u, nonmono = 0u, straddles = 0u;
        for (uint32_t kd = 958000u; kd <= 962000u; kd += 50u) {
            uint32_t slot = slot30(kd / 1000u);
            uint32_t o = over++; if (!v3slot_over_ok(o, slot)) o = over++;
            if (o <= last && last) nonmono++;
            last = o;
            uint32_t iv = (o << V3SLOT_PAR_SHIFT) | 40u;
            uint64_t now = (uint64_t)kd + 40u * V3SLOT_SF_MS + V3SLOT_LAT_MS;
            uint32_t r = v3slot_resolve((uint32_t)(now / 1000u), (uint16_t)(now % 1000u), iv, slot30, &amb);
            if (r != slot) wrong++;
            if (amb == 1) unres++;
            if (amb == 2) straddles++;
        }
        CK(!wrong, "closed loop: a late joiner must resolve the sender's slot at every key-down offset across a boundary");
        CK(!unres, "closed loop: no straddle may be left unresolved");
        CK(straddles > 0, "closed loop: the sweep must actually exercise the straddle (else it proves nothing)");
        CK(!nonmono, "closed loop: the over draws must stay strictly increasing (no keystream reuse)");
    }
    if (fails) { printf("v3slothost: %d FAIL\n", fails); return 1; }
    printf("v3slothost: PASS\n");
    return 0;
}

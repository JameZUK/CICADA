/* v3slot.h — the sender's key slot, recovered from the v3 IV, so a receiver that was re-armed mid-call or joined
 * late keys with the slot the sender keyed with, not with its own clock's slot. Pure; host-tested by v3slothost.c.
 *
 * Why. The voice key is f(seed, slot) with slot = the 30 s epoch of the TX key-down (voice_key_slot(), captured once per
 * key-down, rtc_hop.inc.c). The receiver learns it from the PI, which comes once, at the head of the over. Every crypto
 * re-arm (dmr_rx_crypto_arm) resets the receiver to its own clock's slot — right only while the over is younger than the
 * next 30 s boundary. Measured without this: an encrypted FH over decrypted for 70 s and then 0 % for the rest of a 290 s
 * over (5 mid-call re-arms); the other direction, with no PI ever adopted, 0.01 %.
 *
 * The fix uses what v3 already carries. IV_0 = role | over<<12 with the low 12 bits zero at key-down
 * (v3_next_iv0, voice.inc.c), and the IV advances by one per superframe of AESFH_SUBFRAMES (18) sub-frames x 20 ms
 * = 360 ms. The receiver recovers the IV from the plaintext MI nibbles without the key, so once v3 has locked:
 *     key-down ~= now - (iv & 0xFFF) * 360 ms - V3SLOT_LAT_MS
 * and the sender's slot is slot_at(key-down) on the shared (time-synced) clock.
 * The slot is evaluated at key-down -/+ V3SLOT_TOL_MS as well; if they differ, the estimate straddles a slot boundary
 * and *amb is set (counted by the caller — the instrument that says whether the tolerance is ever exercised). */
#ifndef V3SLOT_H
#define V3SLOT_H
#include <stdint.h>

#define V3SLOT_SF_MS   360u   /* one v3 superframe: 18 sub-frames x 20 ms — what one IV step means in time            */
#define V3SLOT_LAT_MS  670u   /* TX slot capture -> this sub-frame's arrival: key-up arm ~293 + to-first-burst ~122 ms
                               * (`dmr2 stat` key-up split) + receive/decode ~100 ms + the unknown position inside the
                               * current superframe (0..340 ms, taken at its middle)                                   */
#define V3SLOT_TOL_MS  700u   /* the estimate's spread (the in-superframe position, the latencies, ms clock skew)      */

typedef uint32_t (*v3slot_at_fn)(uint32_t sec);

/* The slot's low bit rides in the IV. A late joiner without the PI whose key-down estimate straddles a slot boundary
 * cannot tell slot s from s+1; keeping its own clock's slot, it would decrypt the whole over on the wrong key (measured: 2
 * of 12 late-entry overs locked but noise). So the sender draws an over index whose LSB — IV bit 12, stable for the whole
 * over (the low 12 bits never carry into it) — equals its key slot's LSB, and a straddling estimate takes the side with
 * that parity. Adjacent slots differ by one, so exactly one side matches. The lease stays strictly increasing (a
 * mismatching index is skipped, never re-used): no keystream reuse, at most one index wasted per over.
 * Not chosen: re-airing the PI mid-call — not what the stock firmware does, costs voice bursts, and PI delivery to the
 * MCU is sparse. */
#define V3SLOT_PAR_SHIFT 12u
static inline int v3slot_over_ok(uint32_t over, uint32_t slot) { return ((over ^ slot) & 1u) == 0u; }   /* TX: draw rule */

/* *amb: 0 = the estimate is clear of a boundary · 2 = it straddles one and the IV's slot bit picked the side ·
 *       1 = it straddles one and nothing resolves it (the caller keeps its slot and counts it) */
static uint32_t v3slot_resolve(uint32_t now_s, uint16_t now_ms, uint32_t iv, v3slot_at_fn slot_at, int *amb)
{
    uint64_t now  = (uint64_t)now_s * 1000u + now_ms;
    uint64_t back = (uint64_t)(iv & 0xFFFu) * V3SLOT_SF_MS + V3SLOT_LAT_MS;
    uint64_t kd   = now > back ? now - back : 0u;
    uint32_t lo   = slot_at((uint32_t)((kd > V3SLOT_TOL_MS ? kd - V3SLOT_TOL_MS : 0u) / 1000u));
    uint32_t hi   = slot_at((uint32_t)((kd + V3SLOT_TOL_MS) / 1000u));
    if (lo == hi) { *amb = 0; return lo; }
#ifndef V3SLOT_FAULT_NO_PARITY   /* R-C3: the resolver without the parity bit — a straddle stays unresolved */
    uint32_t par = (iv >> V3SLOT_PAR_SHIFT) & 1u;
    if (((lo ^ hi) & 1u) != 0u) { *amb = 2; return ((lo & 1u) == par) ? lo : hi; }
#endif
    *amb = 1;
    return slot_at((uint32_t)(kd / 1000u));
}
#endif

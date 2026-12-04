/* busy_backoff.h — the busy hold's random backoff: two presses held by one call do not key together when it ends.
 *
 * The busy hold (main.c ptt_busy_gate) holds a press while a call is received and lets it key once the channel has been
 * clear PTT_BUSY_GUARD_MS. Two radios whose operators both pressed during that call would both key at that instant — a
 * collision neither can hear, and in a net of more than two radios the ordinary case. So a press the hold HELD waits a
 * further random number of slots (0..BB_SLOTS-1, BB_SLOT_MS each) once the channel is clear, drawn afresh at every
 * clearing: the radio with the shorter wait keys first, and the other sees its carrier (the hold's own evidence,
 * radio_rx_busy_press) and stays held. Two waiting radios collide only when they draw the same slot (1 in BB_SLOTS).
 * A press on a clear channel was never held and keys at once: the backoff costs nothing when nobody else is waiting.
 *
 * BB_SLOT_MS is chosen at the hold's carrier window (RADIO_RX_CARRIER_HOLD_MS, mode_dmr.inc.c): a slot must outlast the
 * time from one radio's key to the other seeing its carrier, which is not measured; the contention test measures what
 * the slots buy. Worst added latency for a held press: (BB_SLOTS - 1) x BB_SLOT_MS = 900 ms.
 *
 * The draw is not a secret, only a value two radios are unlikely to share: this radio's DMR ID (one per member of a net)
 * stirred with the cycle counter at the moment the press meets a clear channel. Pure: no hardware, no clock of its own
 * (the caller passes the time and the stir); busybackoffhost runs it against two simulated radios. */
#ifndef BUSY_BACKOFF_H
#define BUSY_BACKOFF_H
#include <stdint.h>

#define BB_SLOT_MS 300u
#define BB_SLOTS   4u

typedef struct {
    uint32_t clear_t0;              /* ms the held press first saw the channel clear (valid while `clear`) */
    uint32_t wait_ms;               /* this clearing's drawn wait */
    uint32_t prng;                  /* the draw's state */
    uint32_t draws;                 /* since boot: clearings a held press waited out */
    uint8_t  clear;                 /* a clearing is being waited out (0: busy, or no press held) */
} bb_t;

/* the next slot, from the state stirred with `stir` (xorshift32) */
static inline uint32_t bb_draw(bb_t *b, uint32_t stir)
{
    uint32_t x = (b->prng ^ stir) | 1u;
    x ^= x << 13; x ^= x >> 17; x ^= x << 5;
    b->prng = x;
    return (x >> 8) % BB_SLOTS;
}
/* The channel is busy: the next clearing draws afresh. */
static inline void bb_busy(bb_t *b) { b->clear = 0u; }
/* The channel is clear and the press was held: 1 = it may key now. `now_ms` the time, `stir` the draw's stir. */
static inline int bb_clear(bb_t *b, uint32_t now_ms, uint32_t stir)
{
#ifdef BB_FAULT_FIXED_GUARD                /* fault injection (R-C3): no backoff — the fixed guard alone (busybackoffhost) */
    (void)b; (void)now_ms; (void)stir; return 1;
#else
    if (!b->clear) { b->clear = 1u; b->clear_t0 = now_ms; b->wait_ms = bb_draw(b, stir) * BB_SLOT_MS; b->draws++; }
    return (uint32_t)(now_ms - b->clear_t0) >= b->wait_ms;
#endif
}
#endif

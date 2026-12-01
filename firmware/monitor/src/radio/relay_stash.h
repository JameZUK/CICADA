/* relay_stash.h — the stale head of the CHAN_D queue at TX key-up. Pure, host-tested (relaystashhost.c).
 *
 * At key-up the inbound queue (g_cdstash, sct.inc.c) holds what the drains lifted during the ~400 ms TX arm: normally the
 * SCT's first TX requests followed by this over's own first TX deliveries ("RRRRRDD"). Emptying the queue there loses
 * those deliveries, so it is kept. But when the radio keys while a call is still arriving (the peer's over), a delivery
 * of that received call sits ahead of the first request ("DRRRRDDD"): the request-paced relay would ring it as this
 * over's first frame, every later send would carry a stale frame, and the receiver would never find an IV.
 * A TX delivery answers the SCT's request, so none can precede the over's first request: the deliveries ahead of the
 * first request are the received call's. Returns how many records at the queue head to drop — the leading deliveries,
 * but only when a request follows them; a queue of deliveries only is left alone (nothing tells a received delivery
 * apart). */
#ifndef RELAY_STASH_H
#define RELAY_STASH_H
#include <stdint.h>
static inline int relay_is_delivery(uint16_t p0){ return p0 == 0x1Bu || p0 == 0x24u; }   /* stock's rule (payload[0] = length) */
static inline uint8_t relay_stale_head(const uint16_t *p0ring, uint8_t r, uint8_t n, uint8_t ring_n)
{
    uint8_t k = 0;
    while (k < n && relay_is_delivery(p0ring[(uint8_t)((r + k) % ring_n)])) k++;
#ifndef RELAY_STASH_FAULT_DROP_UNFOLLOWED   /* fault injection (R-C3): drop leading deliveries even when no request follows */
    if (k == n) return 0;                    /* deliveries only: nothing marks them as the received call's */
#endif
    return k;
}
#endif

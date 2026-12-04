/* Per-sender replay window (replay_window.h): the verdict for one authentic control message and the table of senders.
 * Pure logic on a caller-owned table: reentrant over distinct tables, never blocks. 32-bit words only, so the window
 * shift needs no 64-bit helper from the runtime library. */
#include "replay_window.h"
#include <string.h>

#define RW_WORDS (AESFH_RW_BITS / 32u)

void aesfh_rw_init(aesfh_rw_t *t) { memset(t, 0, sizeof *t); }

/* The high-water rose by d: bit p (counter hw - p) becomes bit p + d; what passes the top of the window is forgotten. */
static void rw_shift(uint32_t w[RW_WORDS], uint32_t d)
{
    uint32_t q = d >> 5, r = d & 31u;
    int i;
    for (i = (int)RW_WORDS - 1; i >= 0; i--) {
        int s = i - (int)q;
        uint32_t v = 0u;
        if (d < AESFH_RW_BITS && s >= 0) {
            v = w[s] << r;
            if (r && s > 0) v |= w[s - 1] >> (32u - r);
        }
        w[i] = v;
    }
}

/* The entry for (kfp, idx), or a new one: a free entry first, else one learned under another key. NULL when every
 * entry belongs to the current key — never one of those, since that would forget counters that are still live. */
static aesfh_rw_entry *rw_slot(aesfh_rw_t *t, uint32_t kfp, uint16_t idx)
{
    aesfh_rw_entry *nu = 0, *other = 0;
    unsigned i;
    for (i = 0; i < AESFH_RW_SENDERS; i++) {
        aesfh_rw_entry *e = &t->e[i];
        if (!e->used) { if (!nu) nu = e; }
        else if (e->kfp != kfp) { if (!other) other = e; }
        else if (e->idx == idx) return e;
    }
#ifdef AESFH_RW_FAULT_EVICT               /* fault injection (R-C3): a full table evicts a current-key sender */
    if (!nu && !other) other = &t->e[0];
#endif
    if (!nu) { nu = other; if (nu) t->reclaimed++; }
    if (nu) { memset(nu, 0, sizeof *nu); nu->used = 1u; nu->kfp = kfp; nu->idx = idx; }
    return nu;
}

int aesfh_rw_accept(aesfh_rw_t *t, uint32_t kfp, uint16_t idx, uint32_t counter)
{
    aesfh_rw_entry *e;
    uint32_t p, bit;
    if (counter == 0u) return AESFH_RW_STALE;           /* never minted: the counter starts at 1 */
    e = rw_slot(t, kfp, idx);
    if (!e) return AESFH_RW_FULL;
    if (counter > e->hw) {                              /* a new high-water (always so for a new entry: hw = 0) */
        rw_shift(e->win, counter - e->hw);
        e->win[0] |= 1u; e->hw = counter;
        return AESFH_RW_NEW;
    }
    p = e->hw - counter;
#ifdef AESFH_RW_FAULT_NO_WINDOW           /* fault injection (R-C3): a plain high-water, as before the window */
    p = AESFH_RW_BITS;
#endif
    if (p >= AESFH_RW_BITS) return AESFH_RW_STALE;      /* below the window: whether it was seen is forgotten */
    bit = 1u << (p & 31u);
    if (e->win[p >> 5] & bit) {
#ifndef AESFH_RW_FAULT_DUP_NEW            /* fault injection (R-C3): a duplicate is processed again */
        return AESFH_RW_DUP;
#endif
    }
    e->win[p >> 5] |= bit;
    return AESFH_RW_NEW;
}

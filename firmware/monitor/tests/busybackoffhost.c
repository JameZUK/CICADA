/* busybackoffhost — the busy hold's random backoff (busy_backoff.h) against simulated radios that were all held by one
 * call: when it ends, does more than one key before it can see another's carrier?
 *
 * Each radio polls every 10 ms (the PTT poll); the channel is clear from t = 0 (the call ended, its guard passed) until
 * the first radio keys; a radio sees another's carrier SEE_MS after that one keyed and is then held again. Two radios
 * that key less than SEE_MS apart have collided. SEE_MS is set below one slot, the condition the slot size is chosen for.
 * Each trial stirs the draw as the firmware does: the radio's own DMR ID (distinct per member) and a cycle count.
 * Proven: two radios collide about 1 in BB_SLOTS (the fixed guard: every time, BB_FAULT_FIXED_GUARD must FAIL here);
 * the added wait is bounded; a clearing that turns busy draws afresh. */
#include <stdio.h>
#include <stdint.h>
#include BB_SRC

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("  FAIL "); printf(__VA_ARGS__); printf("\n"); fails++; } } while (0)

#define SEE_MS 250u              /* one radio's key -> the others see its carrier (below BB_SLOT_MS) */
#define MAXR   4u

/* one trial with `nr` radios; returns 1 when two keyed less than SEE_MS apart. *last = the last key's time. */
static uint32_t g_cyc = 0x12345u;
static int trial(unsigned nr, uint32_t *first_key, uint32_t *max_key)
{
    bb_t b[MAXR] = { { 0 } };
    uint32_t keyed_at[MAXR]; int keyed[MAXR] = { 0 };
    static const uint32_t ID[MAXR] = { 2310101u, 2310202u, 2310303u, 2310404u };
    for (unsigned r = 0; r < nr; r++) b[r].prng = ID[r] * 2654435761u;   /* boot state differs per radio */
    *first_key = 0xFFFFFFFFu; *max_key = 0u;
    for (uint32_t t = 0; t < 5000u; t += 10u) {
        for (unsigned r = 0; r < nr; r++) {
            if (keyed[r]) continue;
            int busy = 0;
            for (unsigned o = 0; o < nr; o++) if (o != r && keyed[o] && t >= keyed_at[o] + SEE_MS) busy = 1;
            g_cyc = g_cyc * 1664525u + 1013904223u;               /* the cycle counter: different at every draw */
            if (busy) { bb_busy(&b[r]); continue; }
            if (bb_clear(&b[r], t, ID[r] ^ g_cyc)) { keyed[r] = 1; keyed_at[r] = t; }
        }
        int any_left = 0; for (unsigned r = 0; r < nr; r++) if (!keyed[r]) any_left = 1;
        if (!any_left) break;
    }
    int coll = 0;
    for (unsigned r = 0; r < nr; r++) if (keyed[r]) {
        if (keyed_at[r] < *first_key) *first_key = keyed_at[r];
        if (keyed_at[r] > *max_key) *max_key = keyed_at[r];
        for (unsigned o = r + 1u; o < nr; o++)
            if (keyed[o] && (keyed_at[r] > keyed_at[o] ? keyed_at[r] - keyed_at[o] : keyed_at[o] - keyed_at[r]) < SEE_MS) coll = 1;
    }
    return coll;
}

int main(void)
{
    const unsigned N = 4000u;
    unsigned coll2 = 0, coll3 = 0; uint32_t worst_first = 0, f, m;
    for (unsigned i = 0; i < N; i++) {
        coll2 += (unsigned)trial(2u, &f, &m);
        if (f > worst_first) worst_first = f;
    }
    for (unsigned i = 0; i < N; i++) coll3 += (unsigned)trial(3u, &f, &m);
    printf("busybackoffhost: two held radios collide %u/%u (%.1f %%), three %u/%u (%.1f %%); the first key waits <= %u ms\n",
           coll2, N, 100.0 * coll2 / N, coll3, N, 100.0 * coll3 / N, worst_first);
    /* two radios: one draw in BB_SLOTS matches; 1.4 x that leaves room for the draw's spread over 4000 trials */
    CHECK(coll2 * 10u <= N * 14u / BB_SLOTS, "★ two held radios key together %u/%u times (the fixed guard: every time)", coll2, N);
    CHECK(worst_first <= (BB_SLOTS - 1u) * BB_SLOT_MS + 10u, "the first key waits at most (BB_SLOTS-1) slots (%u ms)", worst_first);
    /* one radio alone: keys within its draw; a clearing that turns busy draws afresh */
    { bb_t b = { 0 }; unsigned d0; int k = 0; uint32_t t;
      b.prng = 99u;
      for (t = 0; t < 2000u && !k; t += 10u) k = bb_clear(&b, t, 7u);
      CHECK(k && t - 10u <= (BB_SLOTS - 1u) * BB_SLOT_MS, "one held radio keys within its wait (%u ms)", t - 10u);
      d0 = b.draws; bb_busy(&b); (void)bb_clear(&b, 5000u, 8u);
      CHECK(b.draws == d0 + 1u && b.clear_t0 == 5000u, "a clearing after a busy spell draws afresh (draws %u)", b.draws); }
    if (fails) { printf("busybackoffhost: %d FAILED\n", fails); return 1; }
    printf("busybackoffhost: all checks passed\n");
    return 0;
}

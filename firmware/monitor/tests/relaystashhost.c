/* relaystashhost — host test of the key-up stale-head rule (relay_stash.h) on queues measured on hardware, plus edge cases.
 * The Makefile rebuilds it with mutants of relay_stash.h; each must fail (R-C3). */
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include RELAY_STASH_SRC
static int fails;
static void t(const char *name, const char *seq, uint8_t r0, int want)
{
    uint16_t ring[16]; memset(ring, 0x00, sizeof ring);   /* 12-entry ring + a guard: an unwrapped read lands on a REQUEST */
    uint8_t n = (uint8_t)strlen(seq);
    for (uint8_t i = 0; i < n; i++) ring[(uint8_t)((r0 + i) % 12u)] = seq[i] == 'D' ? (i & 1 ? 0x24u : 0x1Bu) : (i & 1 ? 0xFFu : 0x00u);
    int got = relay_stale_head(ring, r0, n, 12u);
    if (got != want) { printf("FAIL %s: %s -> %d (want %d)\n", name, seq, got, want); fails++; }
}
int main(void)
{
    t("good over (HW 8/8)",           "RRRRRDD",  0, 0);
    t("dead over (HW 4/4)",           "DRRRRDDD", 0, 1);
    t("dead over, 7 records",         "DRRRRDD",  0, 1);
    t("two received deliveries",      "DDRRRD",   0, 2);
    t("wraps the ring",               "DRRRRDD",  9, 1);
    t("leading deliveries across the wrap", "DDRR", 11, 2);
    t("deliveries only",              "DDD",      0, 0);
    t("empty",                        "",         0, 0);
    t("a request first, D after",     "RDRD",     0, 0);
    printf(fails ? "relaystashhost: FAIL\n" : "relaystashhost: PASS — 9 queues (HW good/dead, wrap, deliveries-only, empty)\n");
    return fails != 0;
}

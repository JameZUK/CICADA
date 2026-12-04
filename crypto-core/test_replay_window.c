/* test_replay_window — the per-sender control-plane replay window (replay_window.h).
 *
 * What this proves:
 *   - the ARQ case the window exists for: a message re-aired after later messages from the same sender is processed
 *     once, its re-airs are DUP (ACKed, not processed), and its late first copy is still accepted;
 *   - the edges: counter 0, the window's last slot (hw - 127) and the first slot past it (hw - 128), jumps of every
 *     size across the 32-bit word boundaries and past the whole window;
 *   - a model check: 400,000 random messages from 5 senders, verdicts equal to a reference that remembers every
 *     counter it accepted;
 *   - keys: an entry belongs to its key; a full table refuses a new sender and never evicts a current-key entry, and
 *     reclaims an entry learned under another key.
 * Fault injection (R-C3, the Makefile): each mutant must FAIL this test in its own check —
 *   AESFH_RW_FAULT_NO_WINDOW  (a plain high-water)            -> "window:"
 *   AESFH_RW_FAULT_EVICT      (a full table evicts a sender)  -> "full:"
 *   AESFH_RW_FAULT_DUP_NEW    (a duplicate processed again)   -> "dup:" */
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include "replay_window.h"

static int fails = 0;
static void ck(int c, const char *w)
{ if (c) printf("  ok    %s\n", w); else { printf("  FAIL  %s\n", w); fails++; } }

#define KA 0x1234ABCDu
#define KB 0x0BADF00Du

/* the reference: every counter accepted, remembered forever (a bitmap), and the highest */
#define MODEL_N   5u
#define MODEL_TOP (1u << 20)
static uint8_t  g_seen[MODEL_N][MODEL_TOP / 8u];
static uint32_t g_top[MODEL_N];
static int model(unsigned s, uint32_t c)
{
    if (c == 0u) return AESFH_RW_STALE;
    if (c > g_top[s]) { g_top[s] = c; g_seen[s][c >> 3] |= (uint8_t)(1u << (c & 7u)); return AESFH_RW_NEW; }
    if (g_top[s] - c >= AESFH_RW_BITS) return AESFH_RW_STALE;
    if (g_seen[s][c >> 3] & (1u << (c & 7u))) return AESFH_RW_DUP;
    g_seen[s][c >> 3] |= (uint8_t)(1u << (c & 7u));
    return AESFH_RW_NEW;
}
static uint32_t g_rng = 0x9E3779B9u;
static uint32_t rnd(void) { g_rng ^= g_rng << 13; g_rng ^= g_rng >> 17; g_rng ^= g_rng << 5; return g_rng; }

int main(void)
{
    static aesfh_rw_t t;
    unsigned i;

    printf("dup / window: the confirmed-data ARQ\n");
    aesfh_rw_init(&t);
    ck(aesfh_rw_accept(&t, KA, 1, 0u) == AESFH_RW_STALE, "counter 0 is refused (never minted)");
    /* the sender mints m1 = 1000, m2 = 1002, m3 = 1015; m1's first copy is lost, the receiver hears m2 and m3 first */
    ck(aesfh_rw_accept(&t, KA, 1, 1002u) == AESFH_RW_NEW, "m2 is new");
    ck(aesfh_rw_accept(&t, KA, 1, 1015u) == AESFH_RW_NEW, "m3 is new");
    ck(aesfh_rw_accept(&t, KA, 1, 1000u) == AESFH_RW_NEW, "window: m1's late first copy (below the high-water) is new");
    ck(aesfh_rw_accept(&t, KA, 1, 1000u) == AESFH_RW_DUP, "dup: m1's re-air is a duplicate (ACK, do not process)");
    ck(aesfh_rw_accept(&t, KA, 1, 1002u) == AESFH_RW_DUP, "dup: m2's re-air below the high-water is a duplicate");
    ck(aesfh_rw_accept(&t, KA, 1, 1015u) == AESFH_RW_DUP, "dup: m3's re-air at the high-water is a duplicate");
    ck(aesfh_rw_accept(&t, KA, 1, 1001u) == AESFH_RW_NEW, "window: an unseen counter inside the window is new");
    /* 37.5 s of re-airing at 2 counter values a second = 75 values behind the newest */
    ck(aesfh_rw_accept(&t, KA, 1, 1000u + 75u) == AESFH_RW_NEW, "a message 37.5 s later is new");
    ck(aesfh_rw_accept(&t, KA, 1, 1000u) == AESFH_RW_DUP, "dup: m1 re-aired 37.5 s after it was minted is still a duplicate");

    printf("edges:\n");
    aesfh_rw_init(&t);
    ck(aesfh_rw_accept(&t, KA, 2, 5000u) == AESFH_RW_NEW, "a first message is new");
    ck(aesfh_rw_accept(&t, KA, 2, 5000u - 127u) == AESFH_RW_NEW, "window: hw - 127 (the last slot) is new");
    ck(aesfh_rw_accept(&t, KA, 2, 5000u - 127u) == AESFH_RW_DUP, "dup: ...and then a duplicate");
    ck(aesfh_rw_accept(&t, KA, 2, 5000u - 128u) == AESFH_RW_STALE, "hw - 128 (past the window) is stale");
    ck(aesfh_rw_accept(&t, KA, 2, 5001u) == AESFH_RW_NEW, "hw + 1 is new");
    ck(aesfh_rw_accept(&t, KA, 2, 5000u - 127u) == AESFH_RW_STALE, "...which pushes the old last slot out: stale");
    ck(aesfh_rw_accept(&t, KA, 2, 5000u) == AESFH_RW_DUP, "dup: the old high-water, now bit 1, is a duplicate");
    ck(aesfh_rw_accept(&t, KA, 2, 5001u + 128u) == AESFH_RW_NEW, "a jump of exactly 128 is new");
    ck(aesfh_rw_accept(&t, KA, 2, 5001u) == AESFH_RW_STALE, "...and the previous high-water has left the window");
    ck(aesfh_rw_accept(&t, KA, 2, 0xFFFFFFFFu) == AESFH_RW_NEW, "the last counter value is new");
    ck(aesfh_rw_accept(&t, KA, 2, 0xFFFFFFFFu) == AESFH_RW_DUP, "dup: ...and then a duplicate");
    /* every jump 1..140 from a window that holds the first 33 counters below the high-water */
    { int all = 1; uint32_t d, k;
      for (d = 1; d <= 140u; d++) {
          aesfh_rw_init(&t);
          for (k = 0; k <= 32u; k++) aesfh_rw_accept(&t, KA, 3, 10000u + k);   /* seen: 10000..10032 */
          if (aesfh_rw_accept(&t, KA, 3, 10032u + d) != AESFH_RW_NEW) all = 0;
          for (k = 0; k <= 32u; k++) {
              uint32_t c = 10000u + k, top = 10032u + d;
              int want = (top - c >= AESFH_RW_BITS) ? AESFH_RW_STALE : AESFH_RW_DUP;
              if (aesfh_rw_accept(&t, KA, 3, c) != want) all = 0;
          }
          for (k = 1; k < d; k++) {                                       /* the counters jumped over: unseen */
              uint32_t c = 10032u + k, top = 10032u + d;
              int want = (top - c >= AESFH_RW_BITS) ? AESFH_RW_STALE : AESFH_RW_NEW;
              if (aesfh_rw_accept(&t, KA, 3, c) != want) all = 0;
          }
      }
      ck(all, "dup / window: every jump 1..140 keeps exactly the seen counters still in the window"); }

    printf("model:\n");
    { int all = 1; unsigned n, s, mism = 0;
      aesfh_rw_init(&t);
      for (n = 0; n < 400000u; n++) {
          uint32_t r = rnd(), c;
          s = r % MODEL_N;
          if (g_top[s] == 0u)            c = 1000u + (rnd() % 1000u);
          else if ((r >> 8) % 1000u == 0u) c = g_top[s] + 129u + (rnd() % 300u);            /* a long silence */
          else                           c = g_top[s] + 20u - (rnd() % 170u);              /* re-airs + new */
          if (c >= MODEL_TOP) { aesfh_rw_init(&t); memset(g_seen, 0, sizeof g_seen); memset(g_top, 0, sizeof g_top); continue; }
          if (aesfh_rw_accept(&t, KA, (uint16_t)(s * 7u + 1u), c) != model(s, c)) { all = 0; mism++; }
      }
      if (!all) printf("        %u verdicts differ from the reference\n", mism);
      ck(all, "dup / window: 400000 random messages, every verdict equals the reference"); }

    printf("keys and a full table:\n");
    aesfh_rw_init(&t);
    ck(aesfh_rw_accept(&t, KA, 4, 700u) == AESFH_RW_NEW, "idx 4 under key A: new");
    ck(aesfh_rw_accept(&t, KB, 4, 700u) == AESFH_RW_NEW, "the same idx and counter under key B: new (its own entry)");
    ck(aesfh_rw_accept(&t, KA, 4, 700u) == AESFH_RW_DUP, "dup: ...and key A's entry still remembers it");
    aesfh_rw_init(&t);
    for (i = 0; i < AESFH_RW_SENDERS; i++) aesfh_rw_accept(&t, KA, (uint16_t)i, 900u + i);
    ck(aesfh_rw_accept(&t, KA, (uint16_t)AESFH_RW_SENDERS, 2000u) == AESFH_RW_FULL, "full: a 25th sender is refused");
    { int all = 1;
      for (i = 0; i < AESFH_RW_SENDERS; i++) if (aesfh_rw_accept(&t, KA, (uint16_t)i, 900u + i) != AESFH_RW_DUP) all = 0;
      ck(all, "full: ...and every one of the 24 still refuses its re-air as a duplicate (none evicted)"); }
    ck(aesfh_rw_accept(&t, KA, (uint16_t)AESFH_RW_SENDERS, 2000u) == AESFH_RW_FULL, "full: the 25th is refused again");
    /* the key changes: entries learned under A are reclaimed one by one, never an entry under B */
    { int all = 1; const uint32_t rc0 = t.reclaimed;
      for (i = 0; i < AESFH_RW_SENDERS; i++) if (aesfh_rw_accept(&t, KB, (uint16_t)(100u + i), 50u) != AESFH_RW_NEW) all = 0;
      ck(all, "after a key change, 24 senders under the new key each reclaim an old-key entry");
      ck(rc0 == 0u && t.reclaimed == AESFH_RW_SENDERS, "each reclaim is counted (the table's `reclaimed`)");
      ck(aesfh_rw_accept(&t, KB, 200u, 50u) == AESFH_RW_FULL, "full: a 25th under the new key is refused");
      for (i = 0; i < AESFH_RW_SENDERS; i++) if (aesfh_rw_accept(&t, KB, (uint16_t)(100u + i), 50u) != AESFH_RW_DUP) all = 0;
      ck(all, "full: ...and none of the new key's entries was evicted"); }
    { aesfh_rw_t m; aesfh_rw_init(&m);
      for (i = 0; i < AESFH_RW_SENDERS; i++) aesfh_rw_accept(&m, (i & 1u) ? KB : KA, (uint16_t)i, 10u);
      ck(aesfh_rw_accept(&m, KB, 999u, 10u) == AESFH_RW_NEW, "a full table with old-key entries takes a new sender");
      { int all = 1;
        for (i = 1; i < AESFH_RW_SENDERS; i += 2) if (aesfh_rw_accept(&m, KB, (uint16_t)i, 10u) != AESFH_RW_DUP) all = 0;
        ck(all, "full: ...by reclaiming an old-key entry, never a current-key one"); } }

    printf("%s\n", fails ? "SELFTEST FAILED" : "replay window: all checks pass");
    return fails != 0;
}

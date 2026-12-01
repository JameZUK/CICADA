/* test_mi.c — the in-band session channel + the session-resync rule it enables.
 *
 * Covers two acceptance criteria:
 *   - encode a nonce, corrupt bits per codeword, decode correctly;
 *   - two hosts with the same seed and a clock offset derive identical keys.
 * The MI word here is the v1 format (mi.h), kept for offline analysis; v3 is in test_voice_v3_e2e.
 */
#include <stdio.h>
#include <string.h>
#include "golay24.h"
#include "mi.h"
#include "derive.h"

static int fails = 0;
static void ok(const char *what, int cond)
{
    printf("  %-58s %s\n", what, cond ? "ok" : "FAIL");
    if (!cond) fails++;
}

/* ---- 1. Golay(24,12,8) --------------------------------------------------- */

static int weight(uint32_t v){ int n=0; while(v){v&=v-1;n++;} return n; }

static void test_golay(void)
{
    printf("Golay(24,12,8)  [poly 0xC75, bit-exact to the D878's own encoder]\n");

    /* Systematic: the data must appear verbatim in the top 12 bits. */
    int sys = 1, dmin = 99;
    for (uint32_t d = 0; d < 4096; d++)
        if (((golay24_encode((uint16_t)d) >> 12) & 0xfff) != d) sys = 0;
    ok("systematic: data recoverable from bits 23..12", sys);

    /* Every codeword must have even weight (the overall-parity bit guarantees it)
     * and the minimum non-zero weight must be exactly 8 — that IS d=8. */
    int even = 1;
    for (uint32_t d = 1; d < 4096; d++) {
        int w = weight(golay24_encode((uint16_t)d));
        if (w & 1) even = 0;
        if (w < dmin) dmin = w;
    }
    ok("all codewords even weight", even);
    printf("  %-58s %d\n", "minimum distance (linear code => min weight)", dmin);
    ok("d_min == 8", dmin == 8);

    /* Correct every possible 1-, 2- and 3-bit error pattern on a sample of words. */
    int c1 = 1, c2 = 1, c3 = 1;
    for (uint32_t d = 0; d < 4096; d += 137) {
        uint32_t cw = golay24_encode((uint16_t)d);
        uint16_t got;
        for (int a = 0; a < 24; a++) {
            if (golay24_decode(cw ^ (1u<<a), &got) != 1 || got != d) c1 = 0;
            for (int b = a+1; b < 24; b++) {
                if (golay24_decode(cw ^ (1u<<a) ^ (1u<<b), &got) != 2 || got != d) c2 = 0;
                for (int c = b+1; c < 24; c += 5)
                    if (golay24_decode(cw ^ (1u<<a) ^ (1u<<b) ^ (1u<<c), &got) != 3 || got != d) c3 = 0;
            }
        }
    }
    ok("corrects all 1-bit errors", c1);
    ok("corrects all 2-bit errors", c2);
    ok("corrects 3-bit errors", c3);

    /* 4 errors are equidistant between codewords: must be REPORTED, never guessed. */
    uint32_t cw = golay24_encode(0x5a5);
    ok("detects (refuses) a 4-bit error",
       golay24_decode(cw ^ 0xf, NULL) == -1);
}

/* ---- 2. the MI word round-trip ------------------------------------------ */

static void test_mi_roundtrip(void)
{
    printf("\nAESFH MI word  [36 bits/superframe over 18 sub-frame nibbles]\n");

    const uint32_t nonce = 0xDEADBEEF;
    const uint64_t slot  = 1780000123ull;
    uint8_t nib[AESFH_MI_NIBBLES];
    aesfh_mi_word w;

    int range_ok = 1;
    aesfh_mi_encode(0, nonce, slot, nib);
    for (int i = 0; i < AESFH_MI_NIBBLES; i++) if (nib[i] > 15) range_ok = 0;
    ok("encoder emits 18 nibbles, all in 0..15", range_ok);

    ok("even SFC decodes as NONCE_LO", aesfh_mi_decode(nib, &w) == 0 &&
                                       !w.is_hi && w.sfc == 0 && w.errors == 0 &&
                                       w.pay == (nonce & 0xfffff));
    aesfh_mi_encode(1, nonce, slot, nib);
    ok("odd SFC decodes as NONCE_HI||SLOT_LO",
       aesfh_mi_decode(nib, &w) == 0 && w.is_hi && w.sfc == 1 &&
       (w.pay >> 8) == (nonce >> 20) &&
       (w.pay & 0xff) == (slot % AESFH_MI_SLOT_MOD));

    /* Nibble-granularity robustness — the property the AESFH interleave buys and
     * stock's 4-bit block interleave does not. The nibble is the transport unit:
     * if byte 8 of a sub-frame is hit, the whole nibble is suspect. */
    int one_nib = 1;
    for (int a = 0; a < AESFH_MI_NIBBLES; a++) {
        aesfh_mi_encode(4, nonce, slot, nib);
        nib[a] ^= 0xf;
        if (aesfh_mi_decode(nib, &w) != 0 || w.pay != (nonce & 0xfffff)) one_nib = 0;
    }
    ok("survives ANY one fully-destroyed nibble", one_nib);

    /* Two destroyed nibbles: each nibble costs its "home" codeword (i%3) 2 errors
     * and the other two 1 each, so a pair survives unless the two nibbles are
     * CONGRUENT MOD 3 (then one codeword takes 2+2=4 and is past the budget).
     * That is 3 groups x C(6,2) = 45 of the 153 pairs — and adjacent nibbles,
     * the realistic burst case, are never congruent. */
    int two_nib = 1, two_bad = 0, adj_ok = 1;
    for (int a = 0; a < AESFH_MI_NIBBLES; a++)
        for (int b = a+1; b < AESFH_MI_NIBBLES; b++) {
            aesfh_mi_encode(4, nonce, slot, nib);
            nib[a] ^= 0xf; nib[b] ^= 0xf;
            int good = (aesfh_mi_decode(nib, &w) == 0 && w.pay == (nonce & 0xfffff));
            if (!good) two_bad++;
            if (good != (a % 3 != b % 3)) two_nib = 0;      /* exactly predicted */
            if (b == a + 1 && !good) adj_ok = 0;
        }
    printf("  %-58s %d/153\n", "two destroyed nibbles: pairs lost", two_bad);
    ok("lost pairs are EXACTLY those congruent mod 3 (45/153)",
       two_nib && two_bad == 45);
    ok("survives any two ADJACENT destroyed nibbles", adj_ok);

    /* Longest burst of consecutive coded bits corrected at EVERY start offset. */
    int maxburst = 0;
    for (int len = 1; len <= 24; len++) {
        int all = 1;
        for (int s = 0; s + len <= 72 && all; s++) {
            aesfh_mi_encode(4, nonce, slot, nib);
            for (int k = s; k < s + len; k++) nib[k/4] ^= 1u << (3 - (k%4));
            if (aesfh_mi_decode(nib, &w) != 0 || w.pay != (nonce & 0xfffff)) all = 0;
        }
        if (all) maxburst = len; else break;
    }
    printf("  %-58s %d bits\n", "longest burst corrected at every offset", maxburst);
    ok("burst tolerance >= 8 consecutive coded bits", maxburst >= 8);

    /* The decode acceptance proper: 3 bit errors per codeword in ALL THREE at once
     * (9 total) — the worst pattern still inside the correction budget. Under the
     * round-robin map, out-bit k belongs to codeword k%3. */
    int spread_ok = 1;
    for (int rep = 0; rep < 24; rep++) {
        aesfh_mi_encode((uint16_t)rep, nonce, slot, nib);
        for (int c = 0; c < 3; c++)
            for (int n = 0; n < 3; n++) {
                int k = c + 3 * (n * 7 + rep % 5);       /* 3 spread hits per codeword */
                nib[k/4] ^= 1u << (3 - (k%4));
            }
        aesfh_mi_word v;
        if (aesfh_mi_decode(nib, &v) != 0 || v.sfc != (uint16_t)rep) spread_ok = 0;
    }
    ok("corrects 3 errors in EVERY codeword simultaneously (9 total)", spread_ok);

    /* SFC must survive to its full 12-bit range and keep selecting the right half. */
    int sfc_ok = 1;
    for (uint32_t s = 0; s < 4096; s++) {
        aesfh_mi_encode((uint16_t)s, nonce, slot, nib);
        aesfh_mi_word v;
        if (aesfh_mi_decode(nib, &v) != 0 || v.sfc != s || v.is_hi != (s & 1)) sfc_ok = 0;
    }
    ok("all 4096 SFC values round-trip", sfc_ok);

    /* Full nonce reassembly across the two halves. */
    int nonce_ok = 1;
    const uint32_t vec[] = {0, 1, 0xfffff, 0x100000, 0xDEADBEEF, 0xFFFFFFFF, 0x80000000};
    for (unsigned i = 0; i < sizeof vec/sizeof vec[0]; i++) {
        aesfh_mi_rx rx; aesfh_mi_rx_init(&rx);
        for (uint16_t s = 0; s < 2; s++) {
            aesfh_mi_encode(s, vec[i], slot, nib);
            aesfh_mi_word v; aesfh_mi_decode(nib, &v); aesfh_mi_rx_feed(&rx, &v);
        }
        if (!rx.acquired || rx.nonce != vec[i]) nonce_ok = 0;
    }
    ok("32-bit nonce reassembles from the two halves", nonce_ok);
}

/* ---- 3. late entry ------------------------------------------------------- */

static void test_late_entry(void)
{
    printf("\nLate entry  [receiver joins a call already in progress]\n");

    const uint32_t nonce = 0x13579BDF;
    const uint64_t slot  = 1780000123ull;
    uint8_t nib[AESFH_MI_NIBBLES];

    int worst = 0, all_ok = 1;
    for (uint16_t join = 0; join < 64; join++) {
        aesfh_mi_rx rx; aesfh_mi_rx_init(&rx);
        int n = 0;
        for (uint16_t s = join; s < join + 8 && !rx.acquired; s++, n++) {
            aesfh_mi_encode(s, nonce, slot, nib);
            aesfh_mi_word v;
            if (aesfh_mi_decode(nib, &v) == 0) aesfh_mi_rx_feed(&rx, &v);
        }
        if (!rx.acquired || rx.nonce != nonce ||
            rx.slot_lo != slot % AESFH_MI_SLOT_MOD) all_ok = 0;
        if (n > worst) worst = n;
    }
    ok("acquires from every join point in the call", all_ok);
    printf("  %-58s %d superframes (%d ms)\n",
           "worst-case acquisition", worst, worst * 360);
    ok("acquires within 2 superframes (<=720 ms)", worst <= 2);

    /* A new call restarts SFC at 0. Half-collected state from the previous call
     * must be dropped, never blended into the new session. */
    aesfh_mi_rx rx; aesfh_mi_rx_init(&rx);
    aesfh_mi_word v;
    aesfh_mi_encode(40, 0xAAAAAAAA, slot, nib);           /* tail of call A */
    aesfh_mi_decode(nib, &v); aesfh_mi_rx_feed(&rx, &v);
    aesfh_mi_encode(0, 0x55555555, slot, nib);            /* head of call B */
    aesfh_mi_decode(nib, &v); aesfh_mi_rx_feed(&rx, &v);
    ok("does not blend halves across two different calls", !rx.acquired);
    aesfh_mi_encode(1, 0x55555555, slot, nib);
    aesfh_mi_decode(nib, &v); aesfh_mi_rx_feed(&rx, &v);
    ok("then acquires call B cleanly", rx.acquired && rx.nonce == 0x55555555);
}

/* ---- 4. clock offset -> identical session keys ---------------------------- */

static void test_resync(void)
{
    printf("\nSession resync  [Phase 2: same seed + skewed clocks -> same keys]\n");

    /* Slot reconstruction picks the congruent candidate nearest the local clock. */
    int rec_ok = 1;
    const uint64_t tx_slot = 1780000123ull;
    for (int off = -127; off <= 127; off++) {
        uint64_t local = (uint64_t)((int64_t)tx_slot + off);
        if (aesfh_slot_reconstruct(local, (uint8_t)(tx_slot % 256)) != tx_slot) rec_ok = 0;
    }
    ok("recovers TX slot for every offset in +/-127 slots", rec_ok);
    ok("boundary: reconstruction is exact across a slot rollover",
       aesfh_slot_reconstruct(255, 0) == 256 &&
       aesfh_slot_reconstruct(256, 255) == 255);

    /* End to end: TX picks a nonce and uses its own clock; RX has a skewed clock
     * and only what it heard on air. Both must derive the same session. */
    uint8_t seed[32];
    for (int i = 0; i < 32; i++) seed[i] = (uint8_t)(i * 7 + 1);
    const uint32_t nonce = 0xC0FFEE42;

    aesfh_session tx;
    aesfh_session_init(&tx, seed, tx_slot, nonce);

    uint8_t plain[27];
    for (int i = 0; i < 27; i++) plain[i] = (uint8_t)(i * 11);

    int all_match = 1;
    for (int off = -100; off <= 100; off += 25) {
        uint8_t nib[AESFH_MI_NIBBLES];
        aesfh_mi_rx rx; aesfh_mi_rx_init(&rx);
        for (uint16_t s = 0; s < 2; s++) {
            aesfh_mi_encode(s, nonce, tx_slot, nib);
            aesfh_mi_word v; aesfh_mi_decode(nib, &v); aesfh_mi_rx_feed(&rx, &v);
        }
        uint64_t rx_local = (uint64_t)((int64_t)tx_slot + off);
        uint64_t rx_slot  = aesfh_slot_reconstruct(rx_local, rx.slot_lo);

        aesfh_session r;
        aesfh_session_init(&r, seed, rx_slot, rx.nonce);

        /* Prove the keys match by round-tripping voice through them. */
        uint8_t ct[27], pt[27];
        uint32_t fi = aesfh_mi_frame_index(5, 9);
        aesfh_frame_crypt(&tx, fi, plain, ct, 27);
        aesfh_frame_crypt(&r,  fi, ct,    pt, 27);
        if (memcmp(pt, plain, 27) != 0 || memcmp(ct, plain, 27) == 0) all_match = 0;
    }
    ok("TX and RX derive identical keys across +/-100 slots of skew", all_match);

    /* A radio without the seed must get nothing. */
    uint8_t wrong[32]; memcpy(wrong, seed, 32); wrong[0] ^= 1;
    aesfh_session bad; aesfh_session_init(&bad, wrong, tx_slot, nonce);
    uint8_t ct[27], pt[27];
    aesfh_frame_crypt(&tx,  1, plain, ct, 27);
    aesfh_frame_crypt(&bad, 1, ct,    pt, 27);
    ok("a 1-bit-different seed recovers nothing", memcmp(pt, plain, 27) != 0);

    /* Frame indices must never collide: that is what keeps CTR safe. */
    int uniq = 1;
    for (uint16_t s = 0; s < 200; s++)
        for (uint8_t f = 0; f < AESFH_SUBFRAMES; f++)
            if (aesfh_mi_frame_index(s, f) != (uint32_t)s * 18 + f) uniq = 0;
    ok("frame_index = sfc*18 + sub is collision-free and agreed by both ends", uniq);
}

int main(void)
{
    printf("=== AESFH in-band session channel (MI) ===\n\n");
    test_golay();
    test_mi_roundtrip();
    test_late_entry();
    test_resync();
    printf("\n%s\n", fails ? "FAILURES" : "all MI/session tests passed");
    return fails ? 1 : 0;
}

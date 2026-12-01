/* vberthost.c — host test of vbert.inc.c, the streaming voice-channel BERT: a synthetic over with known drops, duplicates,
 * reorders, bit flips, noise and muted frames must be counted exactly, and random frames must almost never be mistaken for
 * pattern. `make` runs it on the real unit and on sed-made mutants (vberthost target), each of which must fail.
 * VBERT_SRC lets the Makefile substitute a mutant copy. */
#include <stdint.h>
#include <stdio.h>
#ifndef VBERT_SRC
#define VBERT_SRC "vbert.inc.c"
#endif
#include VBERT_SRC

static int fails = 0;
#define CK(c, msg) do { if (!(c)) { printf("FAIL: %s\n", msg); fails++; } } while (0)

static uint64_t rs = 0x1234567u;
static uint8_t rnd8(void) { rs ^= rs << 13; rs ^= rs >> 7; rs ^= rs << 17; return (uint8_t)rs; }

static void frame(uint8_t sf[9], uint32_t p)
{
    for (int i = 0; i < 9; i++) sf[i] = 0xA5;               /* FEC / MI bytes: anything — they are never scored */
    vb_put(sf, p);
}
static void feed(vbert_t *st, uint32_t p, uint32_t ms) { uint8_t sf[9]; frame(sf, p); vb_rx_sf(st, sf, 1, ms, 440000u); }

int main(void)
{
    (void)g_vbert; (void)g_vb_txp;
    vbert_t st = {0};
    uint8_t a[9], b[9];

    /* 1. determinism + vb_put leaves the FEC bits alone */
    frame(a, 77); frame(b, 77);
    CK(vb_dist(a, 77) == 0 && a[6 - 0] == b[6] && (a[6] & 0x7F) == (0xA5 & 0x7F) && a[7] == 0xA5 && a[8] == 0xA5,
       "the pattern must be a function of position only, and vb_put must keep byte 6 low 7, bytes 7-8");
    frame(b, 78);
    CK(vb_dist(a, 78) > VB_ACCEPT, "neighbouring positions must not look alike");

    /* 2. a clean over: everything ok, nothing else */
    vb_reset(&st);
    for (uint32_t p = 0; p < 1000; p++) feed(&st, p, p * 20);
    CK(st.ok == 1000 && st.lost == 0 && st.dup == 0 && st.reord == 0 && st.biterr == 0 && st.unmatched == 0,
       "a clean over must be 1000 ok and nothing else");

    /* 3. drops: 100, 101 and 500 never arrive */
    vb_reset(&st);
    for (uint32_t p = 0; p < 1000; p++) if (p != 100 && p != 101 && p != 500) feed(&st, p, p * 20);
    CK(st.ok == 997 && st.lost == 3, "three dropped frames must count lost=3");

    /* 4. a duplicate */
    vb_reset(&st);
    for (uint32_t p = 0; p < 300; p++) { feed(&st, p, p * 20); if (p == 200) feed(&st, p, p * 20); }
    CK(st.dup == 1 && st.ok == 300 && st.lost == 0, "a repeated frame must count dup=1, not ok");

    /* 5. a reorder (301 before 300): one reorder, no loss */
    vb_reset(&st);
    for (uint32_t p = 0; p < 400; p++) {
        if (p == 300) { feed(&st, 301, p * 20); feed(&st, 300, p * 20); p++; continue; }
        feed(&st, p, p * 20);
    }
    CK(st.reord == 1 && st.lost == 0 && st.ok == 400, "a swapped pair must count reord=1, lost=0");

    /* 6. bit flips: exact count, exact positions (byte 0 bit 7 = position 0; byte 6 bit 7 = position 48) */
    vb_reset(&st);
    for (uint32_t p = 0; p < 100; p++) {
        uint8_t sf[9]; frame(sf, p);
        if (p == 10) sf[0] ^= 0x80;                         /* position 0 */
        if (p == 20) { sf[6] ^= 0x80; sf[5] ^= 0x01; }      /* positions 48 and 47 */
        if (p == 30) sf[6] ^= 0x7F;                         /* FEC bits only: NOT an info-bit error */
        if (p == 40) { sf[2] ^= 0xFF; sf[3] ^= 0x03; }      /* 10 bits — the expected position still accepts it */
        vb_rx_sf(&st, sf, 1, p * 20, 440000u);
    }
    CK(st.biterr == 1 + 2 + 10 && st.bitframes == 3, "bit errors must be counted exactly, FEC bits ignored");
    CK(st.pos[0] == 1 && st.pos[48] == 1 && st.pos[47] == 1 && st.pos[16] == 1 && st.pos[30] == 1 && st.pos[31] == 1 && st.pos[29] == 0,
       "bit errors must land on the right info-bit positions");
    CK(st.ok == 100 && st.unmatched == 0, "a 10-bit-hit frame at the expected position is a bit-error frame, not unmatched");

    /* 7. noise frames in the stream: unmatched, and they do not invent losses */
    vb_reset(&st);
    for (uint32_t p = 0; p < 200; p++) {
        feed(&st, p, p * 20);
        if (p % 50 == 25) { uint8_t sf[9]; for (int i = 0; i < 9; i++) sf[i] = rnd8(); vb_rx_sf(&st, sf, 1, p * 20, 440000u); }
    }
    CK(st.unmatched == 4 && st.lost == 0 && st.ok == 200, "noise frames must be unmatched, with no false loss");

    /* 8. muted frames at the head of an over (decrypt not yet locked), then lock at position 25 */
    vb_reset(&st);
    for (uint32_t p = 0; p < 25; p++) { uint8_t z[9] = {0}; vb_rx_sf(&st, z, 0, p * 20, 440000u); }
    for (uint32_t p = 25; p < 100; p++) feed(&st, p, p * 20);
    CK(st.muted == 25 && st.lost == 0 && st.biterr == 0 && st.ok == 75 && st.first_lock_ms == 25 * 20,
       "muted head frames must be muted (not lost, not bit errors) and first-lock must be timed");

    /* 9. two overs separated by the end edge */
    vb_reset(&st);
    for (uint32_t p = 0; p < 100; p++) feed(&st, p, p * 20);
    vb_over_end(&st);
    for (uint32_t p = 0; p < 100; p++) feed(&st, p, 5000 + p * 20);
    vb_over_end(&st);
    CK(st.overs == 2 && st.ok == 200 && st.reord == 0 && st.dup == 0 && st.lost == 0, "two overs must be two clean overs");

    /* 9b. two overs separated only by TIME (terminator missed): the gap starts the new over */
    vb_reset(&st);
    for (uint32_t p = 0; p < 100; p++) feed(&st, p, p * 20);
    for (uint32_t p = 0; p < 100; p++) feed(&st, p, 10000 + p * 20);
    CK(st.overs == 1 && st.ok == 200 && st.reord == 0 && st.dup == 0 && st.lost == 0 && st.unmatched == 0,
       "a >800 ms gap must start a new over at position 0 — no reorders, no losses");

    /* 10. a long loss (300 frames) is re-acquired by the wide search and counted */
    vb_reset(&st);
    for (uint32_t p = 0; p < 100; p++) feed(&st, p, p * 20);
    for (int i = 0; i < 8; i++) { uint8_t sf[9]; for (int j = 0; j < 9; j++) sf[j] = rnd8(); vb_rx_sf(&st, sf, 1, 2000, 440000u); }
    for (uint32_t p = 400; p < 500; p++) feed(&st, p, p * 20);
    CK(st.ok == 200 && st.lost == 292 && st.unmatched == 8,
       "a 300-position gap with 8 unmatched frames in it must re-acquire and count lost=292 (unmatched occupy positions)");

    /* 10b. frames too damaged to recognise, in place: unmatched, not also lost (counted once) */
    vb_reset(&st);
    for (uint32_t p = 0; p < 300; p++) {
        uint8_t sf[9]; frame(sf, p);
        if (p % 20 == 7) { sf[0] ^= 0xFF; sf[1] ^= 0xFF; }   /* 16 bits wrong: beyond the expected-position accept */
        vb_rx_sf(&st, sf, 1, p * 20, 440000u);
    }
    CK(st.unmatched == 15 && st.lost == 0 && st.ok == 285, "a damaged frame is unmatched and holds its position: lost must stay 0");

    /* 10c. an early loss: 60 matched, ~6 s heard nothing, then the stream resumes where the sender now is. A matcher that
     * searched only 0..64 until pexp passed 64 would never re-acquire. */
    vb_reset(&st);
    for (uint32_t p = 0; p < 60; p++) feed(&st, p, p * 20);
    for (uint32_t p = 360; p < 1000; p++) feed(&st, p, p * 20);
    CK(st.ok == 700 && st.lost == 300 && st.unmatched == 0, "an early 300-position loss must re-acquire: ok=700 lost=300");

    /* 10d. a long unmatched stretch (1,500 frames of noise in place, ~30 s): unmatched frames do not advance pexp, so a
     * search anchored on pexp drifts out of reach; the sender's position must be found from time */
    vb_reset(&st);
    for (uint32_t p = 0; p < 100; p++) feed(&st, p, p * 20);
    for (uint32_t p = 100; p < 1600; p++) { uint8_t sf[9]; for (int j = 0; j < 9; j++) sf[j] = rnd8(); vb_rx_sf(&st, sf, 1, p * 20, 440000u); }
    for (uint32_t p = 1600; p < 2000; p++) feed(&st, p, p * 20);
    CK(st.ok >= 499 && st.ok <= 500 && st.lost == 0 && st.unmatched >= 1500 && st.unmatched <= 1501,
       "after 1,500 unmatched frames the stream must be re-found where the sender is: ok=500, lost=0");

    /* 10e. a late join: the receiver missed the head and first hears the over at position 300 */
    vb_reset(&st);
    for (uint32_t p = 300; p < 800; p++) feed(&st, p, 6000 + (p - 300) * 20);
    CK(st.ok >= 499 && st.ok <= 500 && st.lost == 300 && st.unmatched <= 1, "a late joiner (first frame = position 300) must acquire, the 300 head frames it never heard counted lost");

    /* 10f. the undecrypted-audio detector: only audible unmatched frames count; anything else breaks the run; the max holds */
    vb_reset(&st);
    vb_garble_note(&st, 1, 1); vb_garble_note(&st, 1, 1); vb_garble_note(&st, 1, 1);     /* a run of 3 audible garbled */
    vb_garble_note(&st, 1, 0);                                                           /* a good audible frame: run broken */
    vb_garble_note(&st, 0, 1); vb_garble_note(&st, 0, 1);                                /* muted / speaker shut: not played */
    vb_garble_note(&st, 1, 1);
    CK(st.garble == 4 && st.garble_max == 3 && st.garble_run == 1,
       "#33 garble counts audible unmatched frames only (4), the longest run (3) holds, a good or inaudible frame breaks it");
    vb_garble_note(&st, 0, 1);
    CK(st.garble_run == 0, "#33 an inaudible frame ends the run");
    vb_reset(&st);
    CK(st.garble == 0 && st.garble_max == 0 && st.garble_run == 0, "#33 vb_reset clears the detector");

    /* 11. false accepts: random frames while TRACKING */
    vb_reset(&st);
    for (uint32_t p = 0; p < 10; p++) feed(&st, p, p * 20);
    uint32_t fa = 0, N = 200000;
    for (uint32_t i = 0; i < N; i++) {
        uint8_t sf[9]; for (int j = 0; j < 9; j++) sf[j] = rnd8();
        uint32_t ok0 = st.ok, dup0 = st.dup, ro0 = st.reord;
        st.tracking = 1; st.unm_run = 0;                       /* hold it in the tracking (narrow) search */
        vb_rx_sf(&st, sf, 1, 0, 440000u);
        if (st.ok != ok0 || st.dup != dup0 || st.reord != ro0) { fa++; st.pexp = 10; st.last_p = 9; }
    }
    double far = (double)fa / N;
    printf("false accepts while tracking: %u of %u (%.2e per frame, bound %.0e)\n", (unsigned)fa, (unsigned)N, far, VB_FALSE_MAX);
    CK(far <= VB_FALSE_MAX, "random frames must almost never be accepted as pattern");

    /* the slot in the burst: slot 0 muted (the hop's damage), slot 1 with 2 bit errors, slot 2 clean, and one slot-1 frame
     * replaced by noise (unmatched). The over's first frame (position 0, muted) has no anchor yet: not counted. */
    vb_reset(&st);
    for (uint32_t p = 0; p < 300; p++) {
        uint8_t sf[9]; frame(sf, p);
        if (p % 3u == 0u) { vb_rx_sf(&st, sf, 0, p * 20, 440000u); continue; }
        if (p == 151u) { for (int i = 0; i < 9; i++) sf[i] = rnd8(); vb_rx_sf(&st, sf, 1, p * 20, 440000u); continue; }
        if (p % 3u == 1u) { sf[0] ^= 0x81u; }
        vb_rx_sf(&st, sf, 1, p * 20, 440000u);
    }
    CK(st.slot[0][3] == 99 && st.slot[0][0] == 0 && st.slot[0][1] == 0, "#53 slot 0: 99 muted (the first has no anchor), nothing else");
    CK(st.slot[1][1] == 99 && st.slot[1][2] == 1 && st.slot[1][0] == 0, "#53 slot 1: 99 with bit errors + 1 unmatched");
    CK(st.slot[2][0] == 100 && st.slot[2][1] == 0 && st.slot[2][2] == 0 && st.slot[2][3] == 0, "#53 slot 2: 100 clean");

    if (fails) { printf("vberthost: %d FAIL\n", fails); return 1; }
    printf("vberthost: PASS\n");
    return 0;
}

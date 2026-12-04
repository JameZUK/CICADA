/* test_v3_reacq — the v3 PARALLEL RE-ACQUIRE gate. A locked v3 session that meets a NEW over (fresh IV, its own phase)
 * free-wheels the PRIOR over's dead keystream across the boundary: over4's boundary windows are undecodable
 * at over3's stale phase, so the boundary desync-detect (which needs a DECODABLE-but-disagreeing window at
 * OUR phase) never fires. The parallel re-acquire scans EVERY locked sub-frame for an off-phase
 * advance-consistent IV pair that disagrees with the free-wheeled IV and re-locks onto it. This replays two
 * consecutive overs as a receiver captured them (v3_reacq_fixture.h: that capture's MI nibbles, lost sub-frames and bit
 * errors, re-encrypted under the published test seed by tools/gen_v3_fixtures.c) through ONE session and asserts the
 * second over decodes — kp_ok well above the free-wheel floor AND v3_reacq fired.
 *   R-C3 fault injection: `make test_v3_reacq_faultinject` rebuilds with -DAESFH_V3_NO_REACQ (removes the
 *   parallel scan) and REQUIRES a NONZERO (failing) exit — proving the re-acquire is what recovers over4.
 *
 * THE NIBBLE GUARD, ON THE SAME CAPTURED BOUNDARY. Until the re-acquire, a receiver without the guard PLAYS over4 on
 * over3's keystream: 33 wrong sub-frames in a row (0.66 s of undecrypted audio; garble runs of 19, 20 and 53 frames
 * were heard). With nib_guard_on the run must end within AESFH_V3_NIB_MUTE + 1 sub-frames, and the guard must cost
 * NOTHING the receiver decodes correctly: over3's and over4's correct sub-frames are unchanged, a correct lock never
 * trips, one damaged burst (3 sub-frames, nibbles wrong) does not trip it, and two back-to-back damaged bursts trip it
 * and it CLEARS again.
 *   Fault injection (test_v3_reacq_faultinject): -DAESFH_V3_FAULT_NIB_NOGUARD (trips, mutes nothing),
 *   -DAESFH_V3_NIB_MUTE=3u (one damaged burst trips it), -DAESFH_V3_NIB_CLEAR=255u (never clears) — each must FAIL
 *   this test. */
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include "voice_session.h"
#include "mi.h"
#include "v3_reacq_fixture.h"
#include "v3_fixture_seed.h"

/* The known plaintext every voice sub-frame carries (the TX test pattern). A correctly-decrypted sub-frame
 * reproduces bytes 0..4 of it. */
#define TXPAT V3_FIXTURE_TXPAT

/* One pass over the two overs. corrupt_at/corrupt_n: XOR the IV nibble of that many sub-frames (a damaged burst). */
typedef struct { int kp3, kp4, run_b, garb_span, trips3, mute_end3, reacq_at; } guard_res;
static guard_res guard_pass(int guard, int corrupt_at, int corrupt_n)
{
    aesfh_voice_rx rx; aesfh_voice_rx_start(&rx, V3_FIXTURE_SEED, 0ull); aesfh_voice_rx_set_sender(&rx, V3_FIXTURE_SENDER); rx.nib_guard_on = (uint8_t)guard;
    guard_res r = {0, 0, 0, 0, 0, 0, -1}; int run = 0; uint32_t reacq0 = 0;
    for (int k = 0; k < V3RE_OVER_N; k++) {
        uint8_t buf[9]; memcpy(buf, V3RE_OVER[k], 9);
        if (k >= corrupt_at && k < corrupt_at + corrupt_n) buf[AESFH_MI_BYTE] ^= 0x05u;   /* the nibble only: AMBE untouched */
        int st = aesfh_voice_rx_frame(&rx, buf, 9);
        int m = 0; for (int j = 0; j < 5; j++) if (buf[j] == TXPAT[j]) m++;
        int good = (st == AESFH_RX_OK) && m == 5, bad = (st == AESFH_RX_OK) && m != 5;
        if (k < V3RE_BOUNDARY) { r.kp3 += good; r.trips3 = (int)rx.v3_nib_trips; r.mute_end3 = rx.v3_nib_mute; }
        else r.kp4 += good;
        if (rx.v3_reacq != reacq0 && r.reacq_at < 0) r.reacq_at = k;
        reacq0 = rx.v3_reacq;
        if (k >= V3RE_BOUNDARY - 2) { if (bad) { if (++run > r.run_b) r.run_b = run; } else run = 0; }
        if (k >= V3RE_BOUNDARY && r.reacq_at < 0 && bad) r.garb_span++;   /* played wrong, boundary .. re-acquire */
    }
    return r;
}

static int guard_tests(void)
{
    printf("\n=== #33 the nibble guard across the same boundary ===\n");
    guard_res off = guard_pass(0, -1, 0), on = guard_pass(1, -1, 0);
    guard_res one = guard_pass(1, 120, 3), two = guard_pass(1, 150, 6);
    printf("  off: boundary run %d, played wrong until re-acquire %d (re-acquire at %d), kp %d/%d\n", off.run_b, off.garb_span, off.reacq_at, off.kp3, off.kp4);
    printf("  on : boundary run %d, played wrong until re-acquire %d (re-acquire at %d), kp %d/%d, over3 trips %d\n", on.run_b, on.garb_span, on.reacq_at, on.kp3, on.kp4, on.trips3);
    printf("  one damaged burst: trips %d kp3 %d · two back-to-back: trips %d, tripped at over3's end %d, kp3 %d\n", one.trips3, one.kp3, two.trips3, two.mute_end3, two.kp3);
    int bad = 0;
#define CK(name, cond) do { int c_ = (cond); printf("  %-66s %s\n", name, c_ ? "ok" : "FAIL"); bad += !c_; } while (0)
    CK("the case is real: guard off plays >= 20 wrong at the boundary", off.run_b >= 20);
    CK("guard on: the boundary run ends within AESFH_V3_NIB_MUTE + 1", on.run_b <= (int)AESFH_V3_NIB_MUTE + 1);
    CK("guard on: <= AESFH_V3_NIB_MUTE + 1 played wrong before the re-acquire", on.garb_span <= (int)AESFH_V3_NIB_MUTE + 1);
    CK("guard on: the re-acquire still fires where it did", on.reacq_at == off.reacq_at && on.reacq_at > 0);
    CK("guard on: no correct sub-frame lost (kp over3 and over4 unchanged)", on.kp3 == off.kp3 && on.kp4 == off.kp4);
    CK("a correct lock never trips it (over3)", on.trips3 == 0);
    CK("one damaged burst (3 wrong nibbles) does not trip it, kp unchanged", one.trips3 == 0 && one.kp3 == off.kp3);
    CK("two back-to-back damaged bursts trip it, and it clears again", two.trips3 == 1 && two.mute_end3 == 0);
    CK("...losing at most the 6 + AESFH_V3_NIB_CLEAR sub-frames", two.kp3 >= off.kp3 - 6 - (int)AESFH_V3_NIB_CLEAR);
#undef CK
    return bad;
}

int main(void)
{
    printf("=== v3 parallel re-acquire across a NEW over (#181) ===\n");
    aesfh_voice_rx rx;
    aesfh_voice_rx_start(&rx, V3_FIXTURE_SEED, 0ull); aesfh_voice_rx_set_sender(&rx, V3_FIXTURE_SENDER);

    int emitted = 0, kp = 0, kp_over4 = 0;
    for (int k = 0; k < V3RE_OVER_N; k++) {
        uint8_t buf[9]; memcpy(buf, V3RE_OVER[k], 9);
        if (aesfh_voice_rx_frame(&rx, buf, 9) == AESFH_RX_OK) {
            emitted++;
            int m = 0; for (int j = 0; j < 5; j++) if (buf[j] == TXPAT[j]) m++;
            if (m == 5) { kp++; if (k >= V3RE_BOUNDARY) kp_over4++; }
        }
    }
    printf("  sub-frames=%d  emitted=%d kp_ok=%d (over4 alone=%d)  v3_locks=%u v3_reacq=%u v3_freewheels=%u final_iv=%08x\n",
           V3RE_OVER_N, emitted, kp, kp_over4, rx.v3_locks, rx.v3_reacq, rx.v3_freewheels, rx.v3_iv);

    /* Free-wheel floor (over3 only, over4 all garbage): kp~127, kp_over4~0, reacq=0. Re-acquire recovers
     * over4: kp~283, kp_over4>100, reacq>=1, final_iv on over4's 0x00034xxx stream. Assert we cleared the
     * floor by a wide margin AND the mechanism fired on over4's own frames. */
    int ok = (kp >= 200) && (kp_over4 >= 80) && (rx.v3_reacq >= 1);
    printf("  %-58s %s\n", "the new over decodes after a parallel re-lock", ok ? "ok" : "FAIL");
    printf("\n%s\n", ok ? "v3 re-acquire: the new over recovers"
                        : "SELFTEST FAILED — over4 never re-locked (free-wheeled the prior over's keystream)");
    int gbad = guard_tests();
    if (gbad) printf("\nSELFTEST FAILED — the #33 nibble guard (%d check(s))\n", gbad);
    return (ok && !gbad) ? 0 : 1;
}

/* test_v3_multicand — the v3 cold-acquire GATE: the multi-candidate ring must lock an over that a single candidate
 * slot never could. V3MC_OVER (v3_multicand_fixture.h) replays what a receiver captured on the air — kp 0/1002 there with
 * a single slot, because a false-positive MI window (CRC-lucky, golay_errs>=2) lands ~1 sub-frame after each real
 * superframe boundary and clobbers the one candidate slot before the real advance-consistent pair can chain. The
 * multi-candidate ring retains every recent clean window, so the real 00024006->00024007 pair (18 sub-frames apart,
 * golay_errs=0) locks. The fixture is synthetic but not a model: it carries that capture's exact MI nibbles, junk
 * records and lost sub-frames, re-encrypted under the published test seed (tools/gen_v3_fixtures.c), and it goes
 * through the real acquire path, which must LOCK.
 *   R-C3 fault injection: `make test_v3_multicand_faultinject` rebuilds with -DAESFH_V3_SINGLECAND (the
 *   one-slot behaviour) and REQUIRES a NONZERO (failing) exit — proving the RING is what recovers the lock,
 *   not something else. */
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include "voice_session.h"
#include "mi.h"
#include "v3_multicand_fixture.h"
#include "v3_fixture_seed.h"

int main(void)
{
    printf("=== v3 multi-candidate cold-acquire on a capture-damaged clobbered over (#133) ===\n");
    aesfh_voice_rx rx;
    aesfh_voice_rx_start(&rx, V3_FIXTURE_SEED, 0ull); aesfh_voice_rx_set_sender(&rx, V3_FIXTURE_SENDER);
    for (int k = 0; k < V3MC_OVER_N; k++) {
        uint8_t buf[9]; memcpy(buf, V3MC_OVER[k], 9);
        aesfh_voice_rx_frame(&rx, buf, 9);
    }
    printf("  sub-frames=%d  v3_locks=%u v3_iv=%08x v3_freewheels=%u v3_desyncs=%u first_sync=%u\n",
           V3MC_OVER_N, rx.v3_locks, rx.v3_iv, rx.v3_freewheels, rx.v3_desyncs, rx.dbg_first_sync);
    /* Multi-candidate: locks (v3_locks=1 on this fixture). Single-candidate (-DAESFH_V3_SINGLECAND): 0. */
    int ok = (rx.v3_locks >= 1);
    printf("  %-58s %s\n", "the clobbered over acquires (advance-consistent pair chained)", ok ? "ok" : "FAIL");
    printf("\n%s\n", ok ? "v3 multi-candidate: the capture-damaged clobbered over acquires"
                        : "SELFTEST FAILED — the over never locked (single candidate slot clobbered?)");
    return ok ? 0 : 1;
}

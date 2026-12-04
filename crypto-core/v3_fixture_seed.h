/* v3_fixture_seed.h — the published inputs the synthetic v3 receive fixtures (v3_pianchor_fixture*.h, v3_reacq_fixture.h,
 * v3_multicand_fixture.h) are encrypted with. tools/gen_v3_fixtures.c builds the fixtures from them, and test_v3_pianchor,
 * test_v3_reacq and test_v3_multicand decrypt with them: one definition, so the two sides cannot disagree.
 *
 * V3_FIXTURE_SEED is deliberately synthetic (the bytes 0x00..0x1f): no radio was ever provisioned with it, and it must
 * never be used as one. V3_FIXTURE_SENDER is the DMR ID the fixture transmitter keys as (aesfh_voice_tx_start_v3), which
 * every receiver test names as the talker (aesfh_voice_rx_set_sender). V3_FIXTURE_TXPAT is the transmitter's fixed test pattern, the known plaintext every voice sub-frame
 * of the fixtures carries; a receiver that decrypts a sub-frame correctly reproduces its bytes 0..4 (bytes 5..8 are not
 * compared: byte 8's low nibble is the MI nibble, and the receiving baseband rewrites bytes 5..7 in transit — see
 * AESFH_MI_BYTE in voice_session.h). */
#ifndef V3_FIXTURE_SEED_H
#define V3_FIXTURE_SEED_H
#include <stdint.h>

static const uint8_t V3_FIXTURE_SEED[32] = {
    0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f,
    0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x1b, 0x1c, 0x1d, 0x1e, 0x1f };
#define V3_FIXTURE_SLOT 0u          /* the time slot every fixture over is keyed in */
#define V3_FIXTURE_SENDER 0x123456u /* the transmitter's DMR ID, the voice key's sender (synthetic, like the seed) */
static const uint8_t V3_FIXTURE_TXPAT[9] = {0x66, 0xb6, 0x57, 0xc2, 0x67, 0x09, 0x8e, 0xd9, 0x93};

#endif

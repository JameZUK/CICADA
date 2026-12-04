/* test_voice_slot — the TIME-ROTATING voice key on v3: RX adopts the sender's slot from the PI key-ID.
 *
 * v3 derives every per-superframe key as HKDF(seed, slot, IV) and carries NO slot in its MI, so a receiver
 * whose clock sits in a different 30 s slot than the sender's (clock skew across a slot boundary) keys wrong
 * and — v3 having no key check — plays garbage silently. The fix: the TX puts slot mod 256 in the PI key-ID
 * byte; the RX rebuilds the full slot with aesfh_slot_reconstruct and calls aesfh_voice_rx_set_tx_slot.
 *
 *   1. ADOPT AT CALL START — TX slot S, RX local clock S+1 (and S-1): PI anchor + set_tx_slot(reconstruct)
 *      -> every emitted sub-frame decrypts byte-exact.
 *   2. RECONSTRUCTION EDGES — RX local S±127 still recovers S from slot_lo (the ±127 tolerance).
 *   3. LATE ADOPTION — the slot arrives mid-call (the 0x25 embedded LC, a late joiner): frames before it are
 *      wrong, every frame after the next superframe boundary decrypts.
 *   4. CONTROL (R-P3) — the same skewed receiver WITHOUT set_tx_slot decrypts 0 frames correctly: the key
 *      really depends on the slot, and locking is not decrypting.
 *   5. SAME SLOT — RX local == S, no set_tx_slot: decrypts.
 *
 * R-C3 fault injection (make target): -DAESFH_V3_NO_TX_SLOT makes set_tx_slot a no-op -> tests 1-3 fail.
 */
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include "voice_session.h"
#include "mi.h"

static uint32_t rng = 0x2545F491u;
static uint32_t xr(void){ uint32_t x=rng; x^=x<<13; x^=x>>17; x^=x<<5; return rng=x; }

static const uint8_t SEED[32] = {
    0x11,0x22,0x33,0x44,0x55,0x66,0x77,0x88,0x99,0xaa,0xbb,0xcc,0xdd,0xee,0xff,0x01,
    0x02,0x03,0x04,0x05,0x06,0x07,0x08,0x09,0x0a,0x0b,0x0c,0x0d,0x0e,0x0f,0x10,0x20 };
#define TALKER 0x2345ABu   /* the transmitter's DMR ID: the voice key's sender (synthetic) */
#define SFN  12
#define SUBN (SFN * AESFH_SUBFRAMES)
#define S    ((uint64_t)59375133u)          /* a realistic slot: RTC seconds / 30 */

static uint8_t plain[SUBN][9], ct[SUBN][9];

static int info49_eq(const uint8_t *a, const uint8_t *b)
{
    for (int j=0;j<6;j++) if (a[j]!=b[j]) return 0;
    return ((a[6]^b[6]) & 0x80) == 0;
}

static void build_over(uint64_t tx_slot, uint32_t iv0)
{
    aesfh_voice_tx tx;
    aesfh_voice_tx_start_v3(&tx, SEED, tx_slot, iv0, TALKER);
    for (int i=0;i<SUBN;i++){
        uint8_t f[9];
        for (int j=0;j<9;j++) f[j]=(uint8_t)xr();
        memcpy(plain[i], f, 9);
        aesfh_voice_tx_subframe(&tx, f);
        memcpy(ct[i], f, 9);
    }
}

/* Feed the over to a receiver with local clock `local`. adopt_at: sub-frame index at which the slot from the
 * key-ID is adopted (-1 = never). Returns correct frames; *emitted / *first_ok_at for reporting. */
static int run_rx(uint64_t local, uint32_t iv0, int adopt_at, int *emitted, int *first_ok_at)
{
    aesfh_voice_rx rx; aesfh_voice_rx_start(&rx, SEED, local); aesfh_voice_rx_set_sender(&rx, TALKER);
    aesfh_voice_rx_pi_anchor(&rx, iv0);
    int ok = 0, em = 0, first = -1;
    for (int i=0;i<SUBN;i++){
        if (i == adopt_at)
            aesfh_voice_rx_set_tx_slot(&rx, aesfh_slot_reconstruct(local, (uint8_t)(S & 0xffu)));
        uint8_t f[9]; memcpy(f, ct[i], 9);
        if (aesfh_voice_rx_subframe(&rx, f) == AESFH_RX_OK){
            em++;
            if (info49_eq(f, plain[i])){ ok++; if (first < 0) first = i; }
        }
    }
    if (emitted) *emitted = em;
    if (first_ok_at) *first_ok_at = first;
    return ok;
}

int main(void)
{
    int fail = 0, em, first;
    uint32_t iv0 = 0x4000A000u;
    build_over(S, iv0);

    /* 1 + 2: adopt at call start, across skews that straddle slot boundaries, incl. the ±127 edges */
    const int64_t skews[] = { 1, -1, 127, -127 };
    for (unsigned k=0;k<sizeof skews/sizeof skews[0];k++){
        uint64_t local = (uint64_t)((int64_t)S + skews[k]);
        int ok = run_rx(local, iv0, 0, &em, &first);
        int pass = (em > 0 && ok == em);
        printf("  %s adopt@start local=S%+lld: emitted %d correct %d\n",
               pass ? "ok  " : "FAIL", (long long)skews[k], em, ok);
        if (!pass) fail = 1;
    }

    /* 3: late adoption (embedded LC mid-call): correct from the next superframe after adoption */
    {
        int adopt = 4 * AESFH_SUBFRAMES + 7;
        int ok = run_rx(S + 1, iv0, adopt, &em, &first);
        int pass = (ok > 0 && first >= adopt && first <= adopt + AESFH_SUBFRAMES + 1);
        printf("  %s late adopt @%d: emitted %d correct %d first-correct @%d\n",
               pass ? "ok  " : "FAIL", adopt, em, ok, first);
        if (!pass) fail = 1;
    }

    /* 4: control — skewed receiver that never adopts: locks, but decrypts nothing */
    {
        int ok = run_rx(S + 1, iv0, -1, &em, &first);
        int pass = (em > 0 && ok == 0);
        printf("  %s control (no adopt, local=S+1): emitted %d correct %d  [locking is not decrypting]\n",
               pass ? "ok  " : "FAIL", em, ok);
        if (!pass) fail = 1;
    }

    /* 5: same slot, no adoption needed */
    {
        int ok = run_rx(S, iv0, -1, &em, &first);
        int pass = (em > 0 && ok == em);
        printf("  %s same slot, no adopt: emitted %d correct %d\n", pass ? "ok  " : "FAIL", em, ok);
        if (!pass) fail = 1;
    }

    printf(fail ? "test_voice_slot: FAIL\n" : "test_voice_slot: PASS\n");
    return fail;
}

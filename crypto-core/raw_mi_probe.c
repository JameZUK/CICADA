/* Host probe: WHICH BYTE of a delivered CHAN_D record is actually carrying our MI nibble?
 *
 * WHY. On some calls the receiver's byte-8 nibble stream matches our transmitted MI sequence at ~63 %
 * (channel BER), and on others it matches at chance at EVERY offset and no 18-nibble window Golay-decodes
 * anywhere. The second case has three possible owners: the frames are not ours, our TX stamped something
 * else, or WE ARE READING THE WRONG BYTE — a delivered record framed one or more bytes off puts the MI
 * nibble somewhere other than byte 8, and then no offset search can ever find it. That third case is a
 * software bug on our side and it is the one this probe tests, because nothing else does.
 *
 * HOW. Feed it the `RX RAW CHAN_D` records the firmware already dumps (8 records x 27 bytes, pre-decrypt).
 * For every candidate position p in a 9-byte sub-frame it builds the nibble stream (byte p of each
 * sub-frame, in order) and scores it against the expected MI stream over a wide range of absolute start
 * indices. Byte 8 winning is the healthy answer; any other p winning localises the fault to framing.
 * 8 records = 24 nibbles per position, enough for one full 18-nibble window plus slack.
 *
 * Note: 24 nibbles is a small sample: chance is ~1.5/24, so read the margin, not the winner alone. A real
 * hit sits near (1 - byte-8 BER) x 24, i.e. ~15-20; anything under ~10 is noise whatever position it is at.
 *
 * Build: gcc raw_mi_probe.c mi.c golay24.c -o raw_mi_probe
 * Usage: raw_mi_probe <nonce_hex> <slot> <rec0hex> [rec1hex ...]     (records of 54 hex chars = 27 bytes)
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "mi.h"
/* AESFH_MI_BYTE/MASK live in voice_session.h, not mi.h — include it rather than re-hardcode the
 * position here: copies of this constant drift apart; one definition, one place. */
#include "voice_session.h"

#define SFB   AESFH_SUBFRAME_BYTES
#define MASK  AESFH_MI_MASK
#define MAXR  64
#define SCAN_SF 40       /* absolute start indices scanned: 0 .. SCAN_SF*18 */

static int hexv(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

int main(int argc, char **argv)
{
    if (argc < 4) { fprintf(stderr, "usage: %s <nonce_hex> <slot> <rec0hex> [rec1hex ...]\n", argv[0]); return 2; }
    uint32_t nonce = (uint32_t)strtoul(argv[1], 0, 16);
    uint64_t slot  = (uint64_t)strtoull(argv[2], 0, 0);

    uint8_t rec[MAXR][27]; int nrec = 0;
    for (int a = 3; a < argc && nrec < MAXR; a++) {
        const char *h = argv[a];
        if (strlen(h) != 54) { fprintf(stderr, "record %d: %zu hex chars, need 54\n", nrec, strlen(h)); return 2; }
        for (int i = 0; i < 27; i++) {
            int hi = hexv(h[2*i]), lo = hexv(h[2*i+1]);
            if (hi < 0 || lo < 0) { fprintf(stderr, "record %d: bad hex\n", nrec); return 2; }
            rec[nrec][i] = (uint8_t)((hi << 4) | lo);
        }
        nrec++;
    }
    int nsub = nrec * 3;                       /* 3 sub-frames per 27-byte record */
    printf("%d records = %d sub-frames, nonce=%08x slot=%llu\n", nrec, nsub, nonce,
           (unsigned long long)slot);

    /* expected MI stream, sfc 0..SCAN_SF+2 */
    static uint8_t E[(SCAN_SF + 4) * AESFH_MI_NIBBLES];
    for (int s = 0; s < SCAN_SF + 4; s++)
        aesfh_mi_encode((uint16_t)s, nonce, slot, E + s * AESFH_MI_NIBBLES);
    int Elen = (SCAN_SF + 4) * AESFH_MI_NIBBLES;

    printf("\n  byte  best_a0  match/%d   (sfc,sub)      decodes(err<=3)\n", nsub);
    int bestP = -1, bestM = -1, bestA = -1;
    for (int p = 0; p < SFB; p++) {
        uint8_t R[MAXR * 3];
        for (int r = 0; r < nrec; r++)
            for (int k = 0; k < 3; k++)
                R[r * 3 + k] = (uint8_t)(rec[r][k * SFB + p] & MASK);

        int bm = -1, ba = -1;
        for (int a0 = 0; a0 + nsub <= Elen; a0++) {
            int m = 0;
            for (int t = 0; t < nsub; t++) if (R[t] == E[a0 + t]) m++;
            if (m > bm) { bm = m; ba = a0; }
        }
        /* independent of the nonce: does ANY window at this position Golay-decode cleanly? */
        int dec = 0;
        for (int i = 0; i + AESFH_MI_NIBBLES <= nsub; i++) {
            aesfh_mi_word w;
            if (aesfh_mi_decode(R + i, &w) == 0 && w.errors <= 3) dec++;
        }
        printf("  %s%d %8d   %3d/%-3d %5.0f%%  (%2d,%2d)   %d%s\n",
               p == AESFH_MI_BYTE ? "*" : " ", p, ba, bm, nsub, 100.0 * bm / nsub,
               ba / AESFH_MI_NIBBLES, ba % AESFH_MI_NIBBLES, dec,
               p == AESFH_MI_BYTE ? "   <- where we READ it" : "");
        if (bm > bestM) { bestM = bm; bestP = p; bestA = ba; }
    }
    printf("\n  best position = byte %d (a0=%d, %d/%d = %.0f%%)\n", bestP, bestA, bestM, nsub,
           100.0 * bestM / nsub);
    if (bestM < nsub / 2)
        printf("  VERDICT: NO position carries our MI above noise — the frames are not our stamped\n"
               "           stream at all (not a framing offset). Look at what produced them.\n");
    else if (bestP == AESFH_MI_BYTE)
        printf("  VERDICT: byte %d, as designed — framing is correct here.\n", AESFH_MI_BYTE);
    else
        printf("  VERDICT: *** THE MI IS AT BYTE %d, NOT %d — the delivered record is framed %d byte(s)\n"
               "           off, so reading byte %d gets unrelated data. This is ours to fix. ***\n",
               bestP, AESFH_MI_BYTE, bestP - AESFH_MI_BYTE, AESFH_MI_BYTE);
    return 0;
}

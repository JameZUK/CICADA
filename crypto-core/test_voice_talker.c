/* test_voice_talker — the voice session keyed for its sender (voice_session.h, the talker): the transmitter names
 * itself, the receiver keys with the talker the call's LC names, and nothing is decrypted without one.
 *
 * What this proves, through the session itself (aesfh_voice_tx_* / aesfh_voice_rx_*), not only derive.c:
 *   known answers: the session's keystream for two senders, pinned to vectors computed independently in Python;
 *   sender:  two transmitters with the same seed, slot and IV_0 produce unrelated ciphertext of the same plaintext, and
 *            a receiver keyed for one does not open the other;
 *   unknown: a receiver with no talker locks its phase from the MI but releases nothing decrypted — the ordered path
 *            holds, the in-place path mutes;
 *   late:    the talker named after the lock releases what waited for it, decrypted, in order; what waited longer than
 *            AESFH_V3_HOLD_MAX is released muted; the blind (PI-lost) acquire does the same;
 *   change:  an LC naming another talker mid-arm voids what the previous talker's key decrypted and had not been played,
 *            and nothing after it is decrypted under the previous key, even on the same IV stream;
 *   refusals: a sender of 0 or above 24 bits is refused by both ends; a new arm forgets the talker.
 * Fault injection (R-C3, the Makefile): KDF2_FAULT_NO_SENDER (derive.c), AESFH_V3_FAULT_TALKER_GUESSED,
 * _LATE_MUTED, _KEPT, _KEEPS_KEY and _NO_VOID (voice_session.c) must each FAIL this test, in its own check. */
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include "voice_session.h"

static int fails = 0;
static void ck(int c, const char *w)
{ if (c) printf("  ok    %s\n", w); else { printf("  FAIL  %s\n", w); fails++; } }

/* synthetic inputs: no radio was provisioned with these */
static const uint8_t SEED[32] = {
    0x3c, 0x91, 0x07, 0xe2, 0x5d, 0xa8, 0x14, 0x6f, 0xc3, 0x2a, 0x88, 0x51, 0xf6, 0x0d, 0x9b, 0x47,
    0x72, 0xe9, 0x1c, 0xb5, 0x60, 0x2f, 0xd4, 0x8a, 0x03, 0x7e, 0xc1, 0x56, 0x99, 0x3b, 0xa0, 0xee };
#define SLOT  41u
#define IV0   0x80012000u                  /* role 1, over 0x12, superframe 0 */
#define SND_A 0x2345ABu
#define SND_B 0x2345ACu                    /* one apart: the closest two IDs can be */
#define NSF   (8u * AESFH_SUBFRAMES)       /* eight superframes per over */

/* the plaintext of sub-frame t: distinct per position, so a frame released out of order is caught too */
static void plain(uint32_t t, uint8_t sf[AESFH_SUBFRAME_BYTES])
{
    for (unsigned j = 0; j < AESFH_SUBFRAME_BYTES; j++) sf[j] = (uint8_t)(t * 7u + j * 13u + 1u);
}
/* the 49 encrypted bits (bytes 0..5 + bit 7 of byte 6) equal sub-frame t's plaintext */
static int is_plain(uint32_t t, const uint8_t sf[AESFH_SUBFRAME_BYTES])
{
    uint8_t p[AESFH_SUBFRAME_BYTES]; plain(t, p);
    return memcmp(sf, p, 6) == 0 && ((sf[6] ^ p[6]) & 0x80u) == 0;
}

/* one over from `sender`, IV_0 = iv0: NSF sub-frames, ciphertext + MI nibble as on the air */
static uint8_t g_over_a[NSF][AESFH_SUBFRAME_BYTES], g_over_b[NSF][AESFH_SUBFRAME_BYTES];
static void make_over(uint8_t (*o)[AESFH_SUBFRAME_BYTES], uint32_t iv0, uint32_t sender)
{
    aesfh_voice_tx tx;
    if (aesfh_voice_tx_start_v3(&tx, SEED, SLOT, iv0, sender) != 0) { printf("  FAIL  setup: sender refused\n"); fails++; }
    for (uint32_t t = 0; t < NSF; t++) { plain(t, o[t]); aesfh_voice_tx_subframe(&tx, o[t]); }
}

/* Feed sub-frames [from, to) of an over one at a time (as the firmware does, one delivery at a time) and pop
 * everything ready after each. Output k belongs to fed sub-frame k (the queue's order contract), counted from the
 * arm. Tallies: decrypted to the right plaintext, decrypted to anything else, muted. */
typedef struct { uint32_t out, good, bad, muted; } tally;
static void drain(aesfh_voice_rx *rx, uint32_t tbase, tally *ty)
{
    uint8_t out[AESFH_SUBFRAME_BYTES]; int r;
    while ((r = aesfh_voice_rx_pop(rx, out)) >= 0) {
        const uint32_t src_t = ty->out++ - tbase;              /* the over-relative position of this output */
        if (r == 1 || r == (int)AESFH_RX_CONCEAL) { if (is_plain(src_t, out)) ty->good++; else ty->bad++; }
        else ty->muted++;
    }
}
static void run(aesfh_voice_rx *rx, uint8_t (*o)[AESFH_SUBFRAME_BYTES], uint32_t from, uint32_t to, uint32_t tbase,
                tally *ty, int pop)
{
    for (uint32_t t = from; t < to; t++) {
        (void)aesfh_voice_rx_feed(rx, o[t], AESFH_SUBFRAME_BYTES);
        if (pop) drain(rx, tbase, ty);
    }
}
static void arm(aesfh_voice_rx *rx, int pi)
{
    aesfh_voice_rx_start(rx, SEED, SLOT); rx->hold_head = 1;
    if (pi) aesfh_voice_rx_pi_anchor(rx, IV0);
}

/* KNOWN ANSWERS: the voice keystream through the session (a zero sub-frame's 49 encrypted bits: bytes 0..5 and bit 7
 * of byte 6) at sub-frames 0 and 17 of superframe 0, 0 of superframe 1 (the first re-key) and 17 of superframe 2,
 * computed independently with Python's hmac/hashlib (HKDF, RFC 5869) and the `cryptography` package's AES-256-CTR:
 * K_enc = HKDF(salt = slot(8, BE) | IV_sf(4, BE), ikm = SEED, info = "AESFH/keys/v2" | sender(3, BE))[0..31],
 * counter = IV_sf(4, BE) | sub(4, BE) | 0(8), IV_sf = IV0 + superframe. */
static const uint32_t KAT_T[4] = { 0, 17, 18, 53 };
static const uint8_t KAT_A[4][7] = {
    {0x4a,0x0b,0x09,0x41,0x1b,0x9b,0x80}, {0xcc,0x84,0xfe,0x5a,0x1e,0xbe,0x00},
    {0x24,0x8e,0x43,0xe3,0x29,0x53,0x00}, {0x3e,0x9e,0x71,0x7d,0x93,0x70,0x00} };
static const uint8_t KAT_B[4][7] = {
    {0xe3,0xe5,0x72,0xaf,0xf2,0x31,0x00}, {0x46,0x25,0x57,0x54,0x57,0xed,0x00},
    {0x8f,0x42,0x4d,0xce,0x40,0xc9,0x00}, {0x8b,0x90,0x08,0xeb,0xa5,0x27,0x80} };
static int kat(uint32_t sender, const uint8_t (*want)[7])
{
    aesfh_voice_tx tx; uint8_t sf[AESFH_SUBFRAME_BYTES]; int ok = 1; unsigned k = 0;
    if (aesfh_voice_tx_start_v3(&tx, SEED, SLOT, IV0, sender) != 0) return 0;
    for (uint32_t t = 0; t <= KAT_T[3]; t++) {
        memset(sf, 0, sizeof sf); aesfh_voice_tx_subframe(&tx, sf);
        if (t != KAT_T[k]) continue;
        if (memcmp(sf, want[k], 6) != 0 || (sf[6] & 0x80u) != want[k][6]) ok = 0;
        k++;
    }
    return ok && k == 4u;
}

int main(void)
{
    printf("known answers: the voice keystream, v2\n");
    ck(kat(SND_A, KAT_A), "sender: A's session keystream at sub-frames 0, 17, 18, 53 = the independent vector");
    ck(kat(SND_B, KAT_B), "sender: B's (one ID apart, the same seed, slot and IV) = its vector");

    make_over(g_over_a, IV0, SND_A);
    make_over(g_over_b, IV0, SND_B);

    printf("sender: two transmitters on one IV\n");
    { uint32_t same = 0, xor_zero = 0;
      for (uint32_t t = 0; t < NSF; t++) {
          if (memcmp(g_over_a[t], g_over_b[t], 6) == 0) same++;
          uint8_t pa[9], x = 0; plain(t, pa);
          for (unsigned j = 0; j < 6; j++) x |= (uint8_t)(g_over_a[t][j] ^ g_over_b[t][j]);
          if (!x) xor_zero++; }
      ck(same == 0 && xor_zero == 0, "sender: A's and B's ciphertext of the same plaintext on the same IV differ in every sub-frame");
      ck((g_over_a[5][AESFH_MI_BYTE] & AESFH_MI_MASK) == (g_over_b[5][AESFH_MI_BYTE] & AESFH_MI_MASK),
         "...while their MI nibbles agree (the same IV: only the sender separates them)"); }
    { aesfh_voice_rx rx; tally a = {0}, b = {0};
      arm(&rx, 1); (void)aesfh_voice_rx_set_sender(&rx, SND_A); run(&rx, g_over_a, 0, NSF, 0, &a, 1); drain(&rx, 0, &a);
      ck(a.good >= NSF - 8u && a.bad == 0, "sender: a receiver keyed for A opens A's over");
      arm(&rx, 1); (void)aesfh_voice_rx_set_sender(&rx, SND_A); run(&rx, g_over_b, 0, NSF, 0, &b, 1); drain(&rx, 0, &b);
      ck(b.good == 0 && b.bad >= NSF - 8u, "sender: ...and does not open B's over on the same IV (B's voice is noise to it)");
      printf("        A for A: %u good %u bad %u muted; A for B: %u good %u bad\n", a.good, a.bad, a.muted, b.good, b.bad); }

    printf("unknown: no talker named\n");
    { aesfh_voice_rx rx; tally u = {0};
      arm(&rx, 1); run(&rx, g_over_a, 0, NSF, 0, &u, 1);
      ck(rx.v3_locked == 1, "unknown: the phase locks from the MI alone");
      ck(u.good == 0 && u.bad == 0, "unknown: nothing is released decrypted (the ordered path)");
      ck(u.muted == u.out && u.out == NSF - AESFH_V3_HOLD_MAX && rx.oq_n == AESFH_V3_HOLD_MAX,
         "unknown: ...what leaves goes out muted, in order; the newest AESFH_V3_HOLD_MAX still wait");
      aesfh_voice_rx_drop_queue(&rx);
      ck(rx.matched == 0 && rx.talker_lost == NSF && rx.oq_n == 0,
         "unknown: the call's end drops what still waited: every sub-frame counted lost, none decrypted");
      aesfh_voice_rx r2; aesfh_voice_rx_start(&r2, SEED, SLOT); aesfh_voice_rx_pi_anchor(&r2, IV0);
      int ok = 0; uint8_t buf[NSF][AESFH_SUBFRAME_BYTES]; memcpy(buf, g_over_a, sizeof buf);
      for (uint32_t t = 0; t < NSF; t += 3) ok += aesfh_voice_rx_frame(&r2, buf[t], 3 * AESFH_SUBFRAME_BYTES);
      ck(ok == 0 && r2.v3_locked == 1, "unknown: the in-place path decrypts nothing either (locked, muted)"); }

    printf("late: the talker named after the lock\n");
    { aesfh_voice_rx rx; tally l = {0};
      arm(&rx, 1); run(&rx, g_over_a, 0, 12, 0, &l, 1);
      ck(rx.v3_locked == 1 && l.out == 0, "late: locked at the PI, 12 sub-frames in, nothing released yet");
      ck(aesfh_voice_rx_set_sender(&rx, SND_A) == 0, "late: the talker is adopted");
      drain(&rx, 0, &l);
      ck(l.good == 12 && l.bad == 0 && l.muted == 0, "late: all 12 that waited are released decrypted, in order");
      run(&rx, g_over_a, 12, NSF, 0, &l, 1); drain(&rx, 0, &l);
      ck(l.good == NSF && l.bad == 0, "late: ...and the rest of the over follows decrypted");
      printf("        good %u bad %u muted %u, talker_held %u\n", l.good, l.bad, l.muted, rx.talker_held); }
    { aesfh_voice_rx rx; tally l = {0};
      arm(&rx, 1); run(&rx, g_over_a, 0, 40, 0, &l, 1);
      (void)aesfh_voice_rx_set_sender(&rx, SND_A); drain(&rx, 0, &l);
      ck(l.good == AESFH_V3_HOLD_MAX && l.muted == 40u - AESFH_V3_HOLD_MAX && l.bad == 0,
         "late: a talker named 40 sub-frames in releases the newest AESFH_V3_HOLD_MAX decrypted, the older muted");
      ck(rx.oq_overflow == 0, "late: ...and the wait never overflowed the queue");
      printf("        good %u muted %u lost %u\n", l.good, l.muted, rx.talker_lost); }
    { aesfh_voice_rx rx; tally l = {0};                   /* PI lost: the blind 2-of-2 acquire, then the talker */
      arm(&rx, 0); run(&rx, g_over_a, 0, 3u * AESFH_SUBFRAMES, 0, &l, 1);
      ck(rx.v3_locked == 1, "late: the blind acquire locks without the talker");
      (void)aesfh_voice_rx_set_sender(&rx, SND_A); drain(&rx, 0, &l);
      run(&rx, g_over_a, 3u * AESFH_SUBFRAMES, NSF, 0, &l, 1); drain(&rx, 0, &l);
      ck(l.bad == 0 && l.good >= NSF - 3u * AESFH_SUBFRAMES + AESFH_V3_HOLD_MAX,
         "late: blind — what waited is released decrypted, nothing wrong");
      printf("        good %u bad %u muted %u\n", l.good, l.bad, l.muted); }

    printf("change: another talker mid-arm, on the same IV stream\n");
    { aesfh_voice_rx rx; tally c = {0};
      arm(&rx, 1); (void)aesfh_voice_rx_set_sender(&rx, SND_A);
      run(&rx, g_over_a, 0, 3u * AESFH_SUBFRAMES, 0, &c, 1);       /* A talks: superframes 0..2 */
      const uint32_t a_good = c.good;
      ck(a_good >= 3u * AESFH_SUBFRAMES - 8u && c.bad == 0, "change: A's superframes 0..2 decrypt");
      /* B takes over where A stopped (same IV stream, a missed end of call), and B's first sub-frames are fed before
       * B's LC arrives: they are decrypted under A's key and sit in the queue unplayed */
      const uint32_t b0 = 3u * AESFH_SUBFRAMES;
      run(&rx, g_over_b, b0, b0 + 4u, 0, &c, 0);
      ck(aesfh_voice_rx_set_sender(&rx, SND_B) == 1, "change: B's LC is a new talker");
      const uint32_t before = c.good, bad_before = c.bad;
      drain(&rx, 0, &c);
      ck(c.bad == bad_before && c.good == before, "change: the 4 decrypted under A's key are voided, not played");
      run(&rx, g_over_b, b0 + 4u, NSF, 0, &c, 1); drain(&rx, 0, &c);
      ck(c.bad == 0, "change: nothing after the change is decrypted under A's key (no garbage played)");
      ck(c.good - before == NSF - b0 - 4u, "change: B's own sub-frames decrypt from the next one on");
      printf("        good %u bad %u muted %u voided %u changes %u\n", c.good, c.bad, c.muted, rx.talker_voided, rx.talker_changes); }

    printf("refusals\n");
    { aesfh_voice_tx tx; uint8_t sf[AESFH_SUBFRAME_BYTES];
      ck(aesfh_voice_tx_start_v3(&tx, SEED, SLOT, IV0, 0u) == -1 && tx.exhausted, "a transmitter with sender 0 is refused, exhausted");
      memset(sf, 0x5A, sizeof sf); aesfh_voice_tx_subframe(&tx, sf);
      { int z = 1; for (unsigned j = 0; j < sizeof sf; j++) if (sf[j]) z = 0; ck(z, "...and sends zeros: no keystream"); }
      ck(aesfh_voice_tx_start_v3(&tx, SEED, SLOT, IV0, 0x1000000u) == -1, "...and an ID above 24 bits");
      aesfh_voice_rx rx; arm(&rx, 1);
      ck(aesfh_voice_rx_set_sender(&rx, 0u) == -1 && rx.sender == 0u, "a receiver refuses talker 0");
      ck(aesfh_voice_rx_set_sender(&rx, 0x1000000u) == -1 && rx.sender == 0u, "...and one above 24 bits");
      (void)aesfh_voice_rx_set_sender(&rx, SND_A);
      ck(aesfh_voice_rx_set_sender(&rx, SND_A) == 0 && rx.talker_changes == 0, "the same talker again is no change");
      arm(&rx, 1);
      ck(rx.sender == 0u, "a new arm forgets the talker (no cache across arms)"); }

    printf("%s\n", fails ? "SELFTEST FAILED" : "test_voice_talker: PASS — keyed for its sender, nothing without one");
    return fails != 0;
}

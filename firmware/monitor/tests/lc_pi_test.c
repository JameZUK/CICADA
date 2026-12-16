/* lc_pi_test.c — host self-check of the DMR LC-burst / PI decode. No hardware.
 *
 * `make lcpi`. Exercises lc_pi.h, the same header the firmware compiles, so this cannot drift into testing a copy — the
 * failure mode ambe_layout.h exists to prevent.
 *
 * The point of this test: the bench alone cannot tell whether the offsets are right — a wrong offset would surface as a
 * wrong answer that looks like a fresh mystery. Byte-geometry constants are exactly the kind of error no bench run has
 * caught. */
#include <stdio.h>
#include <string.h>
#include "lc_pi.h"

static int fails = 0;
static void ok(const char *what, int cond)
{
    printf("  %-62s %s\n", what, cond ? "ok" : "FAIL");
    if (!cond) fails++;
}

/* Build the burst exactly as hw_send_pi_bursts (engine.inc.c) does, from b[0] = the 0x43 marker.
 *     f[0]=0x43 f[1]=0x00 f[2]=10 f[3]=alg|0x20 f[4]=0x10 f[5]=keyid f[6..9]=MI f[10..12]=dest */
static int build_our_pi(uint8_t *b, uint8_t alg, uint8_t keyid, const uint8_t mi[4])
{
    b[0] = 0x43; b[1] = 0x00; b[2] = 10;
    b[3] = (uint8_t)(alg | 0x20u); b[4] = 0x10; b[5] = keyid;
    memcpy(b + 6, mi, 4);
    b[10] = 0xAA; b[11] = 0xBB; b[12] = 0xCC;          /* destination address */
    return 13;
}

int main(void)
{
    printf("=== DMR LC burst / PI decode (lc_pi.h) ===\n\n");
    aesfh_lc_pi s;

    /* ---- 1. a real burst captured off the air ------------------------------------
     * FLCO 9 is not Group Voice, so there is no PI in it — and the parser must say so rather than decode the following
     * bytes as one. */
    printf("The one real captured burst  [43 09 0c 1a 8a aa e2 2a 8a a8 c9 cb 20 cf e2]\n");
    {
        static const uint8_t real[] = {0x43,0x09,0x0c,0x1a,0x8a,0xaa,0xe2,0x2a,
                                       0x8a,0xa8,0xc9,0xcb,0x20,0xcf,0xe2};
        aesfh_lc_pi_reset(&s);
        aesfh_lc_pi_feed(&s, real, (int)sizeof real);
        printf("    %-58s %u\n", "FLCO", s.flco);
        printf("    %-58s %u\n", "stock burst length b[2]+2", (unsigned)real[2] + 2);
        ok("FLCO decodes as 9, matching the recorded reading", s.flco == 9);
        ok("stock's burst length is 14 bytes from b[1]", (unsigned)real[2] + 2 == 14);
        ok("no PI claimed from a non-Group-Voice burst", s.seen == 0 && s.bursts == 0);
        ok("decrypt is ALLOWED when no PI has been seen",
           aesfh_lc_pi_key_ok(&s, 1) && aesfh_lc_pi_key_ok(&s, 99));
    }

    /* ---- 2. round-trip against our own TX PI builder ------------------------
     * The strongest check available without the far end: the TX burst builder and the RX parser were derived from the
     * same RE but written separately, so agreement is a real constraint. */
    printf("\nRound-trip  [hw_send_pi_bursts layout -> the RX parser]\n");
    {
        const uint8_t mi[4] = {0xDE,0xAD,0xBE,0xEF};
        uint8_t b[16]; int n = build_our_pi(b, 5, 1, mi);
        aesfh_lc_pi_reset(&s);
        aesfh_lc_pi_feed(&s, b, n);
        ok("FLCO 0 (Group Voice) recognised", s.flco == 0 && s.bursts == 1);
        ok("ALG recovered as 5 (AES-256) through the |0x20 flag bit", s.seen && s.alg == 5);
        ok("KEY ID recovered", s.keyid == 1);
        ok("MI recovered bit-exactly", memcmp(s.mi, mi, 4) == 0);
        ok("our own key id passes the gate", aesfh_lc_pi_key_ok(&s, 1));
        ok("a DIFFERENT key id is blocked", !aesfh_lc_pi_key_ok(&s, 2));

        uint8_t b2[16]; build_our_pi(b2, 4, 0x2A, mi);   /* AES-128, key 42 */
        aesfh_lc_pi_reset(&s); aesfh_lc_pi_feed(&s, b2, 13);
        ok("ALG 4 (AES-128) also decodes", s.seen && s.alg == 4 && s.keyid == 0x2A);
    }

    /* ---- 3. the guards, and what must NOT be decoded ------------------------ */
    printf("\nGuards  [things that must NOT produce a PI]\n");
    {
        const uint8_t mi[4] = {1,2,3,4};
        uint8_t b[16];

        build_our_pi(b, 5, 1, mi); b[1] |= 0x40u;       /* stock: case-0 body needs bit 6 CLEAR */
        aesfh_lc_pi_reset(&s); aesfh_lc_pi_feed(&s, b, 13);
        ok("bit 6 of the FLCO byte set -> no PI (stock's guard)", !s.seen && s.bursts == 0);

        build_our_pi(b, 5, 1, mi); b[3] = (uint8_t)((b[3] & ~7u) | 3u);   /* alg 3 */
        aesfh_lc_pi_reset(&s); aesfh_lc_pi_feed(&s, b, 13);
        ok("a non-AES alg is counted, not decoded as AES", !s.seen && s.alg_other == 3 && s.bursts == 1);

        build_our_pi(b, 5, 1, mi);
        aesfh_lc_pi_reset(&s); aesfh_lc_pi_feed(&s, b, 9);   /* one byte short of the MI */
        ok("a truncated FLCO-0 burst is counted short, never half-parsed",
           !s.seen && s.shorts == 1);

        aesfh_lc_pi_reset(&s); aesfh_lc_pi_feed(&s, b, 1);
        ok("a 1-byte burst is ignored entirely", !s.seen && s.flco == 0xFF);
    }

    /* ---- 4. per-call reset -------------------------------------------------
     * The bug class: state that outlives the thing it describes. A key ID from the previous call must not gate this one. */
    printf("\nPer-call reset  [a stale key ID must not gate the next call]\n");
    {
        const uint8_t mi[4] = {9,9,9,9};
        uint8_t b[16]; build_our_pi(b, 5, 0x77, mi);     /* someone else's key */
        aesfh_lc_pi_reset(&s); aesfh_lc_pi_feed(&s, b, 13);
        ok("call 1 blocks us (key 0x77 is not ours)", !aesfh_lc_pi_key_ok(&s, 1));
        aesfh_lc_pi_reset(&s);
        ok("after reset, decrypt is allowed again", aesfh_lc_pi_key_ok(&s, 1));
        ok("and every decoded field is cleared",
           s.seen == 0 && s.keyid == 0 && s.alg == 0 && s.flco == 0xFF &&
           s.flco_hist == 0 && s.bursts == 0 && s.shorts == 0 && s.alg_other == 0xFF &&
           s.mi[0] == 0 && s.mi[1] == 0 && s.mi[2] == 0 && s.mi[3] == 0);
    }

    /* ---- 5. the voice-LC-header predicate -----------------------------------
     * This is the HPL-unmute trigger: the stock LC decoder's case 1 returns 2/0x13 and its event dispatcher unmutes on
     * either. Getting it wrong has two distinct costs, so both directions are tested: too loose unmutes on bursts the
     * stock firmware ignores; too tight leaves the radio silent on a real call, which is the bug this trigger exists to
     * fix. The positive cases are real bursts captured off the air (their source ID replaced by a neutral test ID), not
     * hand-made ones. */
    printf("\nVoice-LC header  [the HPL-unmute trigger — stock case 1 -> 2/0x13]\n");
    {
        /* 43 01 09 00 10 40 ... — stock LC byte 0 = 0x01, byte 2 = 0x00, byte 4 = 0x40 (our b[1], b[3], b[5]) -> stock
         * returns 2 */
        const uint8_t real1[12] = {0x43,0x01,0x09,0x00,0x10,0x40,0x00,0x00,0x09,0x10,0x9c,0x0d};
        /* the 0x11 variant from the same call — nibble 1, bit 4 set, bit 6 still clear */
        const uint8_t real2[12] = {0x43,0x11,0x09,0x00,0x10,0x40,0x00,0x00,0x09,0x10,0x9c,0x0d};
        /* the PI header from the same call — nibble 0, must NOT unmute (stock returns 0x24) */
        const uint8_t pi[13]    = {0x43,0x00,0x0a,0x25,0x10,0x01,0xa1,0xb2,0xc3,0xd4,0,0,0x09};
        const uint8_t misc[5]   = {0x43,0x1f,0x02,0x00,0x0d};      /* nibble 0xf */
        uint8_t t[12];

        ok("the REAL captured voice LC (0x01) triggers", aesfh_lc_is_voice_header(real1, 12));
        ok("the REAL 0x11 variant triggers too",         aesfh_lc_is_voice_header(real2, 12));
        ok("the PI header (nibble 0) does NOT",         !aesfh_lc_is_voice_header(pi, 13));
        ok("nibble 0xf does NOT",                       !aesfh_lc_is_voice_header(misc, 5));

        memcpy(t, real1, 12); t[1] = 0x41;                 /* nibble 1 but bit 6 SET */
        ok("bit 6 set blocks it (stock's <<0x19 sign test)", !aesfh_lc_is_voice_header(t, 12));

        /* talker-alias blocks: stock LC byte 2 (our b[3]) in 4..7 is the stock alias path, not a voice LC */
        for (uint8_t v = 4; v <= 7; v++) {
            memcpy(t, real1, 12); t[3] = v;
            ok("talker-alias b[3] in 4..7 does NOT trigger", !aesfh_lc_is_voice_header(t, 12));
        }
        memcpy(t, real1, 12); t[3] = 0x44;                 /* aliases to 4 only AFTER &0x3f */
        ok("0x44 (aliases into 4..7 under &0x3f) does NOT", !aesfh_lc_is_voice_header(t, 12));
        memcpy(t, real1, 12); t[3] = 0x03;
        ok("b[3]=3 (just below the alias range) DOES",       aesfh_lc_is_voice_header(t, 12));
        memcpy(t, real1, 12); t[3] = 0x08;
        ok("b[3]=8 (just above it) DOES",                    aesfh_lc_is_voice_header(t, 12));

        ok("a 3-byte burst is refused (b[3] would be OOB)", !aesfh_lc_is_voice_header(real1, 3));
        ok("exactly 4 bytes is enough",                      aesfh_lc_is_voice_header(real1, 4));

        /* A call's start (#200): the header and the PI, never the embedded LC a running call delivers every superframe.
         * The voice-header predicate above takes 0x11 by design (stock's unmute); the call-start one must not. */
        printf("\nCall start  [#200: header or PI, not the embedded LC]\n");
        ok("the voice LC header (0x01) starts a call",            aesfh_lc_is_call_start(real1, 12));
        ok("the PI (0x00) starts a call",                         aesfh_lc_is_call_start(pi, 13));
        ok("the embedded LC (0x11) does NOT start a call",       !aesfh_lc_is_call_start(real2, 12));
        ok("0x1f (embedded, nibble f) does NOT",                 !aesfh_lc_is_call_start(misc, 5));
        memcpy(t, real1, 12); t[1] = 0x81;
        ok("a slot-2 voice LC header (0x81) starts a call",       aesfh_lc_is_call_start(t, 12));
        memcpy(t, real1, 12); t[1] = 0x91;
        ok("a slot-2 embedded LC (0x91) does NOT",               !aesfh_lc_is_call_start(t, 12));
        { uint8_t p2[13]; memcpy(p2, pi, 13); p2[1] = 0x80;
          ok("a slot-2 PI (0x80) starts a call",                  aesfh_lc_is_call_start(p2, 13)); }
        memcpy(t, real1, 12); t[1] = 0x02;
        ok("the terminator (0x02) does NOT",                     !aesfh_lc_is_call_start(t, 12));
        memcpy(t, real1, 12); t[1] = 0x41;
        ok("bit 6 set does NOT (header)",                        !aesfh_lc_is_call_start(t, 12));
        memcpy(t, real1, 12); t[1] = 0x40;
        ok("bit 6 set does NOT (PI)",                            !aesfh_lc_is_call_start(t, 12));
        memcpy(t, real1, 12); t[3] = 0x05;
        ok("a talker-alias block does NOT",                      !aesfh_lc_is_call_start(t, 12));
        ok("a 1-byte burst is refused",                          !aesfh_lc_is_call_start(pi, 1));
    }

    /* ---- 6. the stock timeslot filter ----------------------------------------------
     * Inert on a bench where every captured burst is slot 1; tested here because the bench cannot exercise it — the same
     * reason this whole file exists. */
    printf("\nTimeslot filter  [stock's slot filter — bit 7 of byte 0 is the TDMA slot]\n");
    {
        const uint8_t s1[12] = {0x43,0x01,0x09,0x00,0x10,0x40,0x00,0x00,0x09,0x10,0x9c,0x0d};
        uint8_t s2[12]; memcpy(s2, s1, 12); s2[1] = (uint8_t)(s1[1] | 0x80u);   /* same LC, slot 2 */

        ok("bit 7 clear -> slot 1",            aesfh_lc_slot(s1, 12) == 1);
        ok("bit 7 set   -> slot 2",            aesfh_lc_slot(s2, 12) == 2);
        ok("a 1-byte burst yields slot 0",     aesfh_lc_slot(s1, 1)  == 0);
        ok("EVERY burst we have captured is slot 1 (0x00/0x01/0x11/0x1f)",
           aesfh_lc_slot((const uint8_t[]){0x43,0x00}, 2) == 1 &&
           aesfh_lc_slot((const uint8_t[]){0x43,0x01}, 2) == 1 &&
           aesfh_lc_slot((const uint8_t[]){0x43,0x11}, 2) == 1 &&
           aesfh_lc_slot((const uint8_t[]){0x43,0x1f}, 2) == 1);

        ok("no slot locked yet -> accept either", aesfh_lc_slot_ok(0, 1) && aesfh_lc_slot_ok(0, 2));
        ok("locked to 1 -> accept slot 1",        aesfh_lc_slot_ok(1, 1));
        ok("locked to 1 -> REJECT slot 2",       !aesfh_lc_slot_ok(1, 2));
        ok("locked to 2 -> REJECT slot 1",       !aesfh_lc_slot_ok(2, 1));
        ok("locked to 2 -> accept slot 2",        aesfh_lc_slot_ok(2, 2));

        /* the filter must not change the voice-LC verdict for the slot it accepts */
        ok("a slot-2 voice LC is still a voice LC once its slot is locked",
           aesfh_lc_is_voice_header(s2, 12));
    }

    printf("\n%s\n", fails ? "LC/PI DECODE FAILURES" : "ALL LC/PI DECODE CHECKS PASS (0 failures)");
    return fails ? 1 : 0;
}

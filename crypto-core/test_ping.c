/* test_ping — Radio Check: the PING/PONG wire format and its BINDING.
 *
 * What this proves is the requirement "only a paired radio can answer": a PONG must verify under the
 * shared root, echo OUR nonce, be unmodified, and resolve to a paired index. The responder must take the
 * nonce from the VERIFIED payload — the negative that matters is an unpaired (wrong-root) PING being refused,
 * so an unpaired radio can never provoke a reply either.
 */
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <time.h>
#include "control.h"

static int fails = 0;
static void ck(int c, const char *w)
{ if (c) printf("  ok    %s\n", w); else { printf("  FAIL  %s\n", w); fails++; } }

static const uint8_t ROOT[32] = {
    0x10,0x21,0x32,0x43,0x54,0x65,0x76,0x87,0x98,0xa9,0xba,0xcb,0xdc,0xed,0xfe,0x0f,
    0x1f,0x2e,0x3d,0x4c,0x5b,0x6a,0x79,0x88,0x97,0xa6,0xb5,0xc4,0xd3,0xe2,0xf1,0x00 };
#define EPOCH 4242u
#define NMAX  8u
#define ME    1u
#define PEER  3u
#define NONCE 0x5EED1234u

int main(void)
{
    uint8_t ping[AESFH_CTRL_MAX], pong[AESFH_CTRL_MAX];
    printf("test_ping — PING/PONG (#215 Radio Check)\n\n");

    size_t pl = aesfh_ping(ping, ROOT, ME, 10u, EPOCH, NONCE, 2u);
    printf("FRAMING:\n");
    ck(pl == AESFH_CTRL_HDR + 13u + AESFH_CTRL_TAG, "PING is header + 13 + tag");

    printf("\nRESPONDER — the nonce comes from the verified payload:\n");
    uint32_t got = 0; uint8_t lvl = 9;
    int from = aesfh_ping_check(ping, pl, ROOT, NMAX, EPOCH, 1, &got, &lvl, NULL);
    ck(from == (int)ME, "the pinger resolves to the right index");
    ck(got == NONCE, "the nonce read back is the one sent (not the frame tail / tag bytes)");
    ck(lvl == 2u, "★ the power level the PING was keyed at is read back (so the PONG can answer at it)");
    { uint8_t bad[32]; memcpy(bad, ROOT, 32); bad[5] ^= 0x80u;
      uint8_t up[AESFH_CTRL_MAX]; size_t ul = aesfh_ping(up, bad, ME, 11u, EPOCH, NONCE, 0u);
      ck(aesfh_ping_check(up, ul, ROOT, NMAX, EPOCH, 1, &got, NULL, NULL) < 0,
         "★ an UNPAIRED radio's PING (other root) is refused — it cannot provoke a reply"); }

    size_t ql = aesfh_pong(pong, ROOT, PEER, 20u, EPOCH, got, (int8_t)-64, lvl);
    ck(ql == AESFH_CTRL_HDR + 14u + AESFH_CTRL_TAG, "PONG is header + 14 + tag");

    printf("\nROUND TRIP:\n");
    { int8_t r = 0; uint8_t pl2 = 9;
      int p = aesfh_pong_check(pong, ql, ROOT, NMAX, EPOCH, 1, NONCE, &r, &pl2, NULL);
      ck(p == (int)PEER, "the responder resolves to the right index");
      ck(r == -64, "the responder's RSSI of our PING survives the wire (signed)");
      ck(pl2 == 2u, "★ the PONG echoes the level it was keyed at (= the PING's)"); }

    printf("\n★ BINDING:\n");
    { ck(aesfh_pong_check(pong, ql, ROOT, NMAX, EPOCH, 1, NONCE + 1u, NULL, NULL, NULL) < 0,
         "an old PONG replayed against a NEW ping (different nonce) is refused"); }
    { uint8_t bad[32]; memcpy(bad, ROOT, 32); bad[0] ^= 0x01u;
      uint8_t up[AESFH_CTRL_MAX]; size_t ul = aesfh_pong(up, bad, PEER, 21u, EPOCH, NONCE, 0, 0u);
      ck(aesfh_pong_check(up, ul, ROOT, NMAX, EPOCH, 1, NONCE, NULL, NULL, NULL) < 0,
         "★ an UNPAIRED radio's PONG (other root) is refused, even echoing the right nonce"); }
    { int accepted = 0;
      for (size_t i = 0; i < ql; i++) {
          uint8_t t[AESFH_CTRL_MAX]; memcpy(t, pong, ql); t[i] ^= 0x01u;
          if (aesfh_pong_check(t, ql, ROOT, NMAX, EPOCH, 1, NONCE, NULL, NULL, NULL) >= 0) accepted++;
      }
      ck(accepted == 0, "every single-bit corruption of the PONG is refused"); }
    { ck(aesfh_pong_check(ping, pl, ROOT, NMAX, EPOCH, 1, NONCE, NULL, NULL, NULL) < 0,
         "a PING is not accepted as a PONG");
      ck(aesfh_ping_check(pong, ql, ROOT, NMAX, EPOCH, 1, NULL, NULL, NULL) < 0,
         "a PONG is not accepted as a PING");
      /* type and length tested INDEPENDENTLY (a builder would never produce these) */
      uint8_t p2[AESFH_ID_LEN + 6], m[AESFH_CTRL_MAX];
      aesfh_pseudonym(p2, ROOT, PEER, EPOCH);
      /* the wire is LITTLE-endian (control.c put32). Note: big-endian here makes the wrong-type case
       * fail at the ECHO check instead of the type check, so it would test the wrong check (R-C5). */
      p2[AESFH_ID_LEN]   = (uint8_t)NONCE;         p2[AESFH_ID_LEN+1] = (uint8_t)(NONCE >> 8);
      p2[AESFH_ID_LEN+2] = (uint8_t)(NONCE >> 16); p2[AESFH_ID_LEN+3] = (uint8_t)(NONCE >> 24);
      p2[AESFH_ID_LEN+4] = 0; p2[AESFH_ID_LEN+5] = 0;
      size_t n = aesfh_ctrl_build(m, ROOT, AESFH_CT_PRESENCE, PEER, 900u, p2, sizeof p2, 0);
      ck(aesfh_pong_check(m, n, ROOT, NMAX, EPOCH, 1, NONCE, NULL, NULL, NULL) < 0,
         "★ right length + echo but WRONG TYPE is refused");
      n = aesfh_ctrl_build(m, ROOT, AESFH_CT_PONG, PEER, 901u, p2, AESFH_ID_LEN + 6, 0);
      ck(aesfh_pong_check(m, n, ROOT, NMAX, EPOCH, 1, NONCE, NULL, NULL, NULL) == (int)PEER,
         "(control) the hand-crafted PONG itself IS accepted — so the two refusals around it are real");
      n = aesfh_ctrl_build(m, ROOT, AESFH_CT_PONG, PEER, 902u, p2, AESFH_ID_LEN + 4, 0);
      ck(aesfh_pong_check(m, n, ROOT, NMAX, EPOCH, 1, NONCE, NULL, NULL, NULL) < 0,
         "★ right type but WRONG LENGTH is refused"); }
    { uint8_t m[AESFH_CTRL_MAX];      /* right root, but an index outside the fleet — only the pseudonym
                                          * resolve can refuse this (the CMAC verifies it) */
      size_t n = aesfh_pong(m, ROOT, NMAX + 12u, 30u, EPOCH, NONCE, 0, 0u);
      ck(aesfh_pong_check(m, n, ROOT, NMAX, EPOCH, 1, NONCE, NULL, NULL, NULL) < 0,
         "★ a sender outside the fleet (index >= nmax) is refused by the pseudonym resolve");
      n = aesfh_pong(m, ROOT, PEER, 31u, EPOCH + 50u, NONCE, 0, 0u);
      ck(aesfh_pong_check(m, n, ROOT, NMAX, EPOCH, 1, NONCE, NULL, NULL, NULL) < 0,
         "a pseudonym from a far-off epoch (outside the guard) is refused"); }
    { uint8_t m[AESFH_CTRL_MAX];      /* a level that does not exist must never be keyed at */
      size_t n = aesfh_ping(m, ROOT, ME, 40u, EPOCH, NONCE, AESFH_PING_LEVELS);
      ck(aesfh_ping_check(m, n, ROOT, NMAX, EPOCH, 1, NULL, NULL, NULL) < 0,
         "★ a PING asking for a power level > Turbo (4) is refused (the responder would key at it)");
      n = aesfh_pong(m, ROOT, PEER, 41u, EPOCH, NONCE, 0, AESFH_PING_LEVELS);
      ck(aesfh_pong_check(m, n, ROOT, NMAX, EPOCH, 1, NONCE, NULL, NULL, NULL) < 0,
         "a PONG reporting a level > Turbo is refused");
      /* the TOP level (Turbo = 4, with Very Low below Low) must still be accepted — a bound sized for four
       * levels would refuse Turbo and the ramp would end one step early. */
      uint8_t tl = 9;
      n = aesfh_ping(m, ROOT, ME, 42u, EPOCH, NONCE, AESFH_PING_LEVELS - 1u);
      ck(AESFH_PING_LEVELS == 5u && aesfh_ping_check(m, n, ROOT, NMAX, EPOCH, 1, NULL, &tl, NULL) == (int)ME
         && tl == 4u, "★ #243 five levels: a PING at Turbo (4) is accepted and reads back 4"); }
    { uint32_t hw = 0;
      ck(aesfh_pong_check(pong, ql, ROOT, NMAX, EPOCH, 1, NONCE, NULL, NULL, &hw) == (int)PEER,
         "first delivery with a high-water mark is accepted");
      ck(aesfh_pong_check(pong, ql, ROOT, NMAX, EPOCH, 1, NONCE, NULL, NULL, &hw) < 0,
         "the SAME PONG delivered twice is refused (counter replay)"); }

    /* A net of more than two radios: indices up to 65,533 (registry.h). The sender is the index its authenticated header
     * names; its pseudonym is checked for that index only, so the cost is 2 guard + 1 HMACs whatever the index space. */
    printf("\nN-RADIO INDEX SPACE:\n");
    { uint8_t m[AESFH_CTRL_MAX], ps[AESFH_ID_LEN + 5]; uint32_t got2 = 0;
      const uint16_t space = 0xFFFEu, far = 0xFFF0u;
      size_t n = aesfh_ping(m, ROOT, 40000u, 50u, EPOCH, NONCE, 0u);
      ck(aesfh_ping_check(m, n, ROOT, space, EPOCH, 1, &got2, NULL, NULL) == 40000 && got2 == NONCE,
         "★ a PING from index 40000 of a 65,534-index net is resolved to it");
      /* the pseudonym of index 3 under a header naming index 5: authentic (the CMAC passes), but the two disagree */
      aesfh_pseudonym(ps, ROOT, 3u, EPOCH);
      ps[AESFH_ID_LEN] = (uint8_t)NONCE; ps[AESFH_ID_LEN+1] = (uint8_t)(NONCE >> 8);
      ps[AESFH_ID_LEN+2] = (uint8_t)(NONCE >> 16); ps[AESFH_ID_LEN+3] = (uint8_t)(NONCE >> 24); ps[AESFH_ID_LEN+4] = 0u;
      n = aesfh_ctrl_build(m, ROOT, AESFH_CT_PING, 5u, 51u, ps, sizeof ps, 0);
      ck(aesfh_ping_check(m, n, ROOT, space, EPOCH, 1, NULL, NULL, NULL) < 0,
         "★ a pseudonym that is not the header index's is refused (the sender is the header's index, never a search)");
      n = aesfh_ctrl_build(m, ROOT, AESFH_CT_PING, 3u, 52u, ps, sizeof ps, 0);
      ck(aesfh_ping_check(m, n, ROOT, space, EPOCH, 1, NULL, NULL, NULL) == 3,
         "(control) the same payload under its own index IS accepted — the refusal above is the binding");
      /* The cost: one check of a sender at the top of the space, an epoch off (the far side of the guard). A search of
       * the space costs ~196,000 HMACs for it; the check costs 3. The bound is far above the check's own cost on any
       * host and far below the search's. */
      n = aesfh_ping(m, ROOT, far, 53u, EPOCH + 1u, NONCE, 0u);
      { clock_t t0 = clock(); int r = aesfh_ping_check(m, n, ROOT, space, EPOCH, 1, NULL, NULL, NULL);
        double ms = (double)(clock() - t0) * 1000.0 / CLOCKS_PER_SEC;
        printf("        (index 0x%04x, epoch+1: %.3f ms)\n", far, ms);
        ck(r == (int)far && ms < 20.0, "★ resolving a sender costs 2 guard + 1 HMACs, not a search of the index space"); }
      n = aesfh_ping(m, ROOT, space, 54u, EPOCH, NONCE, 0u);
      ck(aesfh_ping_check(m, n, ROOT, space, EPOCH, 1, NULL, NULL, NULL) < 0,
         "an index at or above nmax is refused (0xFFFE and 0xFFFF are not member indices)"); }

    printf("\n%s (%d failure%s)\n", fails ? "FAILED" : "ALL PASS", fails, fails == 1 ? "" : "s");
    return fails ? 1 : 0;
}

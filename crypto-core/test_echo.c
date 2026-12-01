/* test_echo — the range test's two messages: ECHO_REQ ("play my last over back") and ECHO_RPT (the answer before the
 * echo).
 *
 * ECHO_REQ MAKES ANOTHER RADIO TRANSMIT. What this proves is that only a paired radio can cause that, that the request it
 * acts on is exactly one well-formed request, and that a report shown to the operator answers THIS request and no other:
 *   - a request or a report under another root is refused; so is every single-bit corruption of either;
 *   - the nonce the responder echoes comes from the VERIFIED payload; a report echoing another nonce is refused;
 *   - a flags byte that is empty, has both requests, or has an unknown bit is refused (never guessed at);
 *   - a target that is nobody (an index outside the fleet) is refused, while "everyone" and a real index are accepted;
 *   - a status the screen has no meaning for is refused;
 *   - the anti-replay high-water refuses the same request a second time;
 *   - neither message is accepted as the other, as a PING or as a PONG.
 * Fault injection (R-C3, the Makefile loop): ECHO_FAULT_FLAGS_UNCHECKED, ECHO_FAULT_TARGET_UNCHECKED and
 * ECHO_FAULT_NONCE_UNCHECKED each make this test FAIL. */
#include <stdio.h>
#include <string.h>
#include <stdint.h>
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
#define NONCE 0xEC400078u

int main(void)
{
    uint8_t req[AESFH_CTRL_MAX], rpt[AESFH_CTRL_MAX], m[AESFH_CTRL_MAX], bad[32];
    size_t n;
    printf("test_echo — ECHO_REQ / ECHO_RPT (#78 range test)\n\n");

    printf("FRAMING + ROUND TRIP:\n");
    size_t ql = aesfh_echo_req(req, ROOT, ME, 10u, EPOCH, NONCE, AESFH_ECHO_F_LAST, AESFH_ECHO_ALL);
    ck(ql == AESFH_CTRL_HDR + 14u + AESFH_CTRL_TAG, "ECHO_REQ is header + 14 + tag");
    { uint32_t got = 0; uint8_t f = 9, t = 9;
      ck(aesfh_echo_req_check(req, ql, ROOT, NMAX, EPOCH, 1, &got, &f, &t, NULL) == (int)ME, "the requester resolves to the right index");
      ck(got == NONCE, "the nonce read back is the one sent (from the verified payload)");
      ck(f == AESFH_ECHO_F_LAST && t == AESFH_ECHO_ALL, "flags and target survive the wire"); }
    size_t rl = aesfh_echo_rpt(rpt, ROOT, PEER, 20u, EPOCH, NONCE, AESFH_ECHO_ST_OK, 250u, (int8_t)-37);
    ck(rl == AESFH_CTRL_HDR + 15u + AESFH_CTRL_TAG, "ECHO_RPT is header + 15 + tag");
    { uint8_t st = 9, fr = 0; int8_t rs = 0;
      ck(aesfh_echo_rpt_check(rpt, rl, ROOT, NMAX, EPOCH, 1, NONCE, &st, &fr, &rs, NULL) == (int)PEER, "the responder resolves to the right index");
      ck(st == AESFH_ECHO_ST_OK && fr == 250u && rs == -37, "status, frame count and signed RSSI survive the wire"); }

    printf("\n★ ONLY A PAIRED RADIO CAN ASK, OR ANSWER:\n");
    memcpy(bad, ROOT, 32); bad[5] ^= 0x80u;
    n = aesfh_echo_req(m, bad, ME, 11u, EPOCH, NONCE, AESFH_ECHO_F_LAST, AESFH_ECHO_ALL);
    ck(aesfh_echo_req_check(m, n, ROOT, NMAX, EPOCH, 1, NULL, NULL, NULL, NULL) < 0,
       "★ an UNPAIRED radio's request (other root) is refused — it cannot make a radio transmit");
    n = aesfh_echo_rpt(m, bad, PEER, 21u, EPOCH, NONCE, AESFH_ECHO_ST_OK, 250u, 0);
    ck(aesfh_echo_rpt_check(m, n, ROOT, NMAX, EPOCH, 1, NONCE, NULL, NULL, NULL, NULL) < 0,
       "★ an UNPAIRED radio's report (other root) is refused, even echoing the right nonce");
    { int a1 = 0, a2 = 0;
      for (size_t i = 0; i < ql; i++) { memcpy(m, req, ql); m[i] ^= 0x01u;
          if (aesfh_echo_req_check(m, ql, ROOT, NMAX, EPOCH, 1, NULL, NULL, NULL, NULL) >= 0) a1++; }
      for (size_t i = 0; i < rl; i++) { memcpy(m, rpt, rl); m[i] ^= 0x01u;
          if (aesfh_echo_rpt_check(m, rl, ROOT, NMAX, EPOCH, 1, NONCE, NULL, NULL, NULL, NULL) >= 0) a2++; }
      ck(a1 == 0, "every single-bit corruption of the request is refused");
      ck(a2 == 0, "every single-bit corruption of the report is refused"); }
    n = aesfh_echo_req(m, ROOT, NMAX + 12u, 12u, EPOCH, NONCE, AESFH_ECHO_F_LAST, AESFH_ECHO_ALL);
    ck(aesfh_echo_req_check(m, n, ROOT, NMAX, EPOCH, 1, NULL, NULL, NULL, NULL) < 0,
       "a requester outside the fleet (index >= nmax) is refused by the pseudonym resolve");

    printf("\n★ THE REPORT ANSWERS THIS REQUEST:\n");
    ck(aesfh_echo_rpt_check(rpt, rl, ROOT, NMAX, EPOCH, 1, NONCE + 1u, NULL, NULL, NULL, NULL) < 0,
       "★ a report replayed against a NEW request (different nonce) is refused");

    printf("\n★ EXACTLY ONE WELL-FORMED REQUEST:\n");
    { static const uint8_t badf[] = { 0x00u, 0x03u, 0x04u, 0x81u, 0xFFu }; int acc = 0;
      for (unsigned i = 0; i < sizeof badf; i++) {
          n = aesfh_echo_req(m, ROOT, ME, 30u + i, EPOCH, NONCE, badf[i], AESFH_ECHO_ALL);
          if (aesfh_echo_req_check(m, n, ROOT, NMAX, EPOCH, 1, NULL, NULL, NULL, NULL) >= 0) acc++; }
      ck(acc == 0, "★ flags that are empty, both requests at once, or carry an unknown bit are refused"); }
    { uint8_t f = 0;
      n = aesfh_echo_req(m, ROOT, ME, 40u, EPOCH, NONCE, AESFH_ECHO_F_REPLAY, AESFH_ECHO_ALL);
      ck(aesfh_echo_req_check(m, n, ROOT, NMAX, EPOCH, 1, NULL, &f, NULL, NULL) == (int)ME && f == AESFH_ECHO_F_REPLAY,
         "(control) the replay request alone IS accepted"); }
    { int acc = 0; uint8_t t = 9;
      for (unsigned tg = NMAX; tg < 0xFFu; tg++) {
          n = aesfh_echo_req(m, ROOT, ME, 50u + tg, EPOCH, NONCE, AESFH_ECHO_F_LAST, (uint8_t)tg);
          if (aesfh_echo_req_check(m, n, ROOT, NMAX, EPOCH, 1, NULL, NULL, NULL, NULL) >= 0) acc++; }
      ck(acc == 0, "★ a target that is nobody (every index from nmax to 0xFE) is refused");
      n = aesfh_echo_req(m, ROOT, ME, 400u, EPOCH, NONCE, AESFH_ECHO_F_LAST, (uint8_t)PEER);
      ck(aesfh_echo_req_check(m, n, ROOT, NMAX, EPOCH, 1, NULL, NULL, &t, NULL) == (int)ME && t == PEER,
         "(control) a real target index IS accepted and reads back"); }
    { int acc = 0; uint8_t st = 9;
      for (unsigned s = AESFH_ECHO_ST_N; s < 256u; s++) {
          n = aesfh_echo_rpt(m, ROOT, PEER, 500u + s, EPOCH, NONCE, (uint8_t)s, 0u, 0);
          if (aesfh_echo_rpt_check(m, n, ROOT, NMAX, EPOCH, 1, NONCE, NULL, NULL, NULL, NULL) >= 0) acc++; }
      ck(acc == 0, "a status the screen has no meaning for is refused");
      int ok = 1;
      for (unsigned s = 0; s < AESFH_ECHO_ST_N; s++) {
          n = aesfh_echo_rpt(m, ROOT, PEER, 800u + s, EPOCH, NONCE, (uint8_t)s, 7u, 0);
          if (aesfh_echo_rpt_check(m, n, ROOT, NMAX, EPOCH, 1, NONCE, &st, NULL, NULL, NULL) != (int)PEER || st != s) ok = 0; }
      ck(ok && AESFH_ECHO_ST_N == 5, "(control) each of the five statuses IS accepted and reads back"); }

    printf("\n★ NO REPLAY, NO TYPE CONFUSION:\n");
    { uint32_t hw = 0;
      n = aesfh_echo_req(m, ROOT, ME, 900u, EPOCH, NONCE, AESFH_ECHO_F_LAST, AESFH_ECHO_ALL);
      ck(aesfh_echo_req_check(m, n, ROOT, NMAX, EPOCH, 1, NULL, NULL, NULL, &hw) == (int)ME, "a request above the high-water is accepted once");
      ck(aesfh_echo_req_check(m, n, ROOT, NMAX, EPOCH, 1, NULL, NULL, NULL, &hw) < 0, "★ the SAME request again is refused (a recorded request cannot key the radio twice)"); }
    ck(aesfh_echo_rpt_check(req, ql, ROOT, NMAX, EPOCH, 1, NONCE, NULL, NULL, NULL, NULL) < 0, "a request is not accepted as a report");
    ck(aesfh_echo_req_check(rpt, rl, ROOT, NMAX, EPOCH, 1, NULL, NULL, NULL, NULL) < 0, "a report is not accepted as a request");
    n = aesfh_ping(m, ROOT, ME, 950u, EPOCH, NONCE, 1u);
    ck(aesfh_echo_req_check(m, n, ROOT, NMAX, EPOCH, 1, NULL, NULL, NULL, NULL) < 0, "a PING is not accepted as a request");
    ck(aesfh_ping_check(req, ql, ROOT, NMAX, EPOCH, 1, NULL, NULL, NULL) < 0, "a request is not accepted as a PING");
    ck(aesfh_pong_check(rpt, rl, ROOT, NMAX, EPOCH, 1, NONCE, NULL, NULL, NULL) < 0, "a report is not accepted as a PONG");
    { uint8_t p2[AESFH_ID_LEN + 6];              /* a well-formed request body under the WRONG type, and at the wrong length */
      aesfh_pseudonym(p2, ROOT, ME, EPOCH);
      p2[AESFH_ID_LEN] = (uint8_t)NONCE; p2[AESFH_ID_LEN+1] = (uint8_t)(NONCE >> 8);
      p2[AESFH_ID_LEN+2] = (uint8_t)(NONCE >> 16); p2[AESFH_ID_LEN+3] = (uint8_t)(NONCE >> 24);
      p2[AESFH_ID_LEN+4] = AESFH_ECHO_F_LAST; p2[AESFH_ID_LEN+5] = AESFH_ECHO_ALL;
      n = aesfh_ctrl_build(m, ROOT, AESFH_CT_ECHO_REQ, ME, 960u, p2, sizeof p2, 0);
      ck(aesfh_echo_req_check(m, n, ROOT, NMAX, EPOCH, 1, NULL, NULL, NULL, NULL) == (int)ME, "(control) the hand-built request IS accepted");
      n = aesfh_ctrl_build(m, ROOT, AESFH_CT_PRESENCE, ME, 961u, p2, sizeof p2, 0);
      ck(aesfh_echo_req_check(m, n, ROOT, NMAX, EPOCH, 1, NULL, NULL, NULL, NULL) < 0, "★ the same body under the WRONG TYPE is refused");
      n = aesfh_ctrl_build(m, ROOT, AESFH_CT_ECHO_REQ, ME, 962u, p2, AESFH_ID_LEN + 5, 0);
      ck(aesfh_echo_req_check(m, n, ROOT, NMAX, EPOCH, 1, NULL, NULL, NULL, NULL) < 0, "★ the right type at the WRONG LENGTH is refused"); }

    printf("\n%s (%d failure%s)\n", fails ? "FAILED" : "ALL OK", fails, fails == 1 ? "" : "s");
    return fails ? 1 : 0;
}

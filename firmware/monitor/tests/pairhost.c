/* pairhost — host self-check of pair_policy.inc.c, the pairing policy. No hardware.
 *
 * The SPAKE2 crypto is KAT-tested elsewhere. What is tested here is the part that makes a 6-digit code safe over the
 * air: SPAKE2 allows exactly one guess per active interaction, so 10^6 codes fall to an online search unless the radio
 * stops answering. The attempt limit is the control; the window only bounds exposure. Every rule below exists to make
 * guessing not work.
 */
#include <stdio.h>
#include <stdint.h>
#include <string.h>

#include "sha256.h"
#include "pair_policy.inc.c"

static int fails = 0;
static void ck(int c, const char *w)
{ if (c) printf("  ok    %s\n", w); else { printf("  FAIL  %s\n", w); fails++; } }

#define SES 0xA5A5A5A5u

int main(void)
{
    printf("pairhost — over-the-air pairing policy\n\n");

    printf("CLOSED BY DEFAULT:\n");
    { pair_state s; pair_pol_init(&s);
      ck(s.phase == PAIR_IDLE, "a radio boots NOT pairable");
      ck(pair_offer(&s, 1000u, SES) == PAIR_REJ_CLOSED,
         "an unsolicited element is refused — pairing is not a standing service"); }

    printf("\nWINDOW:\n");
    { pair_state s; pair_pol_init(&s);
      ck(pair_open_window(&s, 1000u, SES) == 1, "operator opens the window");
      ck(pair_offer(&s, 1000u + PAIR_WINDOW_MS - 1u, SES) == PAIR_ACCEPT, "inside the window: engage");
      pair_pol_init(&s); pair_open_window(&s, 1000u, SES);
      ck(pair_offer(&s, 1000u + PAIR_WINDOW_MS + 1u, SES) == PAIR_REJ_EXPIRED, "past it: refused");
      ck(pair_offer(&s, 1000u + PAIR_WINDOW_MS + 2u, SES) == PAIR_REJ_CLOSED,
         "and the window STAYS shut — it does not re-open itself"); }

    printf("\nSESSION BINDING:\n");
    { pair_state s; pair_pol_init(&s); pair_open_window(&s, 1000u, SES);
      ck(pair_offer(&s, 1100u, 0x12345678u) == PAIR_REJ_SESSION,
         "another pair's element nearby does NOT cross into our exchange");
      ck(pair_offer(&s, 1100u, SES) == PAIR_ACCEPT, "ours still engages"); }

    printf("\n★ ONLINE GUESSING — the control that makes 6 digits safe:\n");
    { pair_state s; pair_pol_init(&s); pair_open_window(&s, 1000u, SES);
      int engaged = 0;
      for (int i = 0; i < 50; i++) {
          if (pair_offer(&s, 1100u + (uint32_t)i, SES) == PAIR_ACCEPT) {
              engaged++; pair_result(&s, 1100u + (uint32_t)i, 0);   /* wrong code */
          }
      }
      ck(engaged == (int)PAIR_MAX_ATTEMPTS,
         "50 wrong codes -> exactly PAIR_MAX_ATTEMPTS guesses were ever answered");
      ck(s.phase == PAIR_LOCKED, "the radio locked itself out");
      ck(pair_offer(&s, 2000u, SES) == PAIR_REJ_LOCKED, "and keeps refusing while locked");
      ck(pair_open_window(&s, 2000u, SES) == 0,
         "★ the operator CANNOT re-open during lockout — else it is one press from bypassed");
      ck(pair_open_window(&s, 2000u + PAIR_LOCKOUT_MS + 1u, SES) == 1, "after the lockout: allowed again"); }

    printf("\n★ #305 a successful exchange is still not a commit (it must FINISH — proofs + plan):\n");
    { pair_state s; pair_pol_init(&s); pair_open_window(&s, 1000u, SES);
      pair_offer(&s, 1100u, SES);
      pair_result(&s, 1100u, 1);                               /* SPAKE2 succeeded */
      ck(s.phase == PAIR_AWAIT_CONFIRM, "success moves to AWAIT_CONFIRM, it does not commit");
      ck(pair_offer(&s, 1200u, SES) == PAIR_REJ_BUSY, "a second element is refused while awaiting");
      ck(pair_confirm(&s, 0) == 0, "the finish failed (no proof / no plan / cancel) -> no commit");
      ck(s.n_commit == 0u, "nothing was committed");
      pair_pol_init(&s); pair_open_window(&s, 1000u, SES);
      pair_offer(&s, 1100u, SES); pair_result(&s, 1100u, 1);
      ck(pair_confirm(&s, 1) == 1, "the finish succeeded -> commit");
      ck(pair_confirm(&s, 1) == 0, "and a replayed confirm does nothing (phase already cleared)"); }

    printf("\nOBSERVABILITY:\n");
    { pair_state s; pair_pol_init(&s);
      pair_offer(&s, 1000u, SES);                              /* CLOSED */
      pair_open_window(&s, 1000u, SES);
      pair_offer(&s, 1100u, 0xDEADBEEFu);                      /* SESSION */
      ck(s.n[PAIR_REJ_CLOSED] == 1u && s.n[PAIR_REJ_SESSION] == 1u,
         "every refusal is COUNTED — a silent refusal cannot be told from a dead radio"); }

    printf("\n★ WIRE — the checksum defends the ATTEMPT BUDGET, not secrecy:\n");
    { uint8_t elem[PAIR_ELEM_LEN], f[PAIR_FRAME_LEN], e2[PAIR_ELEM_LEN], tag[PAIR_TAG_LEN], t2[PAIR_TAG_LEN];
      for (unsigned i = 0; i < PAIR_ELEM_LEN; i++) elem[i] = (uint8_t)(i * 7u + 1u);
      for (unsigned i = 0; i < PAIR_TAG_LEN; i++)  tag[i]  = (uint8_t)(0xC0u + i);
      uint32_t n = pair_frame_build(f, PAIR_KIND_REPLY, SES, 1u, elem, tag);
      ck(n == PAIR_FRAME_LEN, "frame is the declared length");
      uint8_t kind = 9, role = 9; uint32_t ses = 0;
      ck(pair_frame_parse(f, n, &kind, &ses, &role, e2, t2, NULL) == 1, "a good frame parses");
      ck(kind == PAIR_KIND_REPLY && ses == SES && role == 1u && memcmp(e2, elem, PAIR_ELEM_LEN) == 0,
         "kind / session / role / element survive exactly");
      ck(memcmp(t2, tag, PAIR_TAG_LEN) == 0, "★ #305 the key-confirmation tag survives exactly");
      /* the OFFER carries no proof (nothing is derived yet): its tag field is zeros, not stale bytes */
      { uint8_t o[PAIR_FRAME_LEN], ot[PAIR_TAG_LEN]; unsigned z = 0;
        pair_frame_build(o, PAIR_KIND_OFFER, SES, 0u, elem, 0);
        ck(pair_frame_parse(o, PAIR_FRAME_LEN, NULL,NULL,NULL,NULL, ot, NULL) == 1, "an OFFER parses");
        for (unsigned i = 0; i < PAIR_TAG_LEN; i++) z |= ot[i];
        ck(z == 0u, "an OFFER's tag field is zero"); }
      /* the CONFIRM kind is recognised (a parser that refused it would make every pairing time out) */
      { uint8_t c[PAIR_FRAME_LEN], k = 0;
        pair_frame_build(c, PAIR_KIND_CONFIRM, SES, 1u, elem, tag);
        ck(pair_frame_parse(c, PAIR_FRAME_LEN, &k, NULL,NULL,NULL,NULL, NULL) == 1 && k == PAIR_KIND_CONFIRM,
           "a CONFIRM parses as a CONFIRM"); }

      int slipped = 0;
      for (uint32_t i = 0; i < n; i++)
          for (unsigned b = 0; b < 8; b++) {
              uint8_t t[PAIR_FRAME_LEN]; memcpy(t, f, n); t[i] ^= (uint8_t)(1u << b);
              if (pair_frame_parse(t, n, NULL,NULL,NULL,NULL,NULL, NULL)) slipped++;
          }
      ck(slipped == 0, "★ every single-bit corruption is caught — a burst of interference cannot "
                       "burn the 5-attempt budget");

      ck(pair_frame_parse(f, n - 1u, NULL,NULL,NULL,NULL,NULL, NULL) == 0, "a truncated frame is refused");
      /* Note: corrupting version/kind also breaks the checksum, so a naive test here exercises the checksum and not the
       * field check. These frames are intact but wrong: the checksum is recomputed over the modified bytes. */
      { uint8_t t[PAIR_FRAME_LEN]; memcpy(t, f, n); t[2] = PAIR_VER + 1u;
        pair_sum(t + PAIR_FRAME_LEN - PAIR_SUM_LEN, t, PAIR_FRAME_LEN - PAIR_SUM_LEN);
        ck(pair_frame_parse(t, n, NULL,NULL,NULL,NULL,NULL, NULL) == 0,
           "★ a future VERSION with a VALID checksum is still refused, not guessed at"); }
      { uint8_t t[PAIR_FRAME_LEN]; memcpy(t, f, n); t[3] = 0x7Fu;
        pair_sum(t + PAIR_FRAME_LEN - PAIR_SUM_LEN, t, PAIR_FRAME_LEN - PAIR_SUM_LEN);
        ck(pair_frame_parse(t, n, NULL,NULL,NULL,NULL,NULL, NULL) == 0,
           "★ an unknown KIND with a VALID checksum is still refused"); }
      { uint8_t t[PAIR_FRAME_LEN]; memcpy(t, f, n); t[10] ^= 0x01u;   /* corrupt the element */
        uint8_t k2 = 0xAAu, r2 = 0xAAu; uint32_t s2 = 0xAAAAAAAAu; uint8_t x2[PAIR_ELEM_LEN], g2[PAIR_TAG_LEN];
        memset(x2, 0xAA, sizeof x2); memset(g2, 0xAA, sizeof g2);
        ck(pair_frame_parse(t, n, &k2, &s2, &r2, x2, g2, NULL) == 0, "a corrupted element is refused");
        ck(k2 == 0xAAu && r2 == 0xAAu && s2 == 0xAAAAAAAAu && x2[0] == 0xAAu && g2[0] == 0xAAu,
           "★ and NOTHING was written to the caller on failure"); }
      { uint8_t t[PAIR_FRAME_LEN]; memcpy(t, f, n); t[9 + PAIR_ELEM_LEN] ^= 0x01u;   /* corrupt the TAG */
        ck(pair_frame_parse(t, n, NULL,NULL,NULL,NULL,NULL, NULL) == 0, "★ #305 a corrupted tag is refused by the checksum"); }
      /* v3: the two ext bytes (the join wrap's last ciphertext bytes, or a refusal's reason) survive and are covered */
      { uint8_t x[PAIR_FRAME_LEN], ex[PAIR_EXT_LEN] = { 0x5Au, 0xC3u }, eo[PAIR_EXT_LEN] = { 0, 0 };
        pair_frame_build_x(x, PAIR_KIND_CONFIRM, SES, PAIR_CF_JOIN, elem, tag, ex);
        ck(pair_frame_parse(x, PAIR_FRAME_LEN, NULL,NULL,NULL,NULL,NULL, eo) == 1 && eo[0] == 0x5Au && eo[1] == 0xC3u,
           "v3: the ext bytes survive exactly");
        x[9 + PAIR_ELEM_LEN + PAIR_TAG_LEN] ^= 0x01u;
        ck(pair_frame_parse(x, PAIR_FRAME_LEN, NULL,NULL,NULL,NULL,NULL, NULL) == 0, "v3: a corrupted ext byte is refused by the checksum"); } }

    printf("\n★ A v2 RADIO's FRAME — recognised as one, never parsed as v3:\n");
    { uint8_t elem[PAIR_ELEM_LEN], v2[PAIR_FRAME_LEN + 9u], f3[PAIR_FRAME_LEN + 9u];
      unsigned i;
      for (i = 0; i < PAIR_ELEM_LEN; i++) elem[i] = (uint8_t)(i * 5u + 3u);
      /* a v2 frame as a v2 radio builds it: no ext, version 2, its sum over 57 bytes; delivered padded to whole blocks */
      memset(v2, 0, sizeof v2);
      v2[0] = PAIR_MAGIC0; v2[1] = PAIR_MAGIC1; v2[2] = 2u; v2[3] = PAIR_KIND_OFFER;
      v2[4] = 0xA5u; v2[8] = 0u; memcpy(v2 + 9, elem, PAIR_ELEM_LEN);
      pair_sum(v2 + PAIR_V2_FRAME_LEN - PAIR_SUM_LEN, v2, PAIR_V2_FRAME_LEN - PAIR_SUM_LEN);
      ck(pair_frame_old(v2, 70u) == 1, "★ a v2 OFFER (61 B, delivered as 70) is recognised as an older radio's");
      ck(pair_frame_parse(v2, PAIR_FRAME_LEN, NULL,NULL,NULL,NULL,NULL, NULL) == 0, "★ ...and never parses as a v3 frame");
      v2[20] ^= 0x10u;
      ck(pair_frame_old(v2, 70u) == 0, "a corrupted v2 frame is not one (its checksum)");
      v2[20] ^= 0x10u;
      ck(pair_frame_old(v2, 60u) == 0, "a buffer shorter than a v2 frame is not one");
      pair_frame_build(f3, PAIR_KIND_OFFER, SES, PAIR_F_JOIN, elem, 0);
      ck(pair_frame_old(f3, 70u) == 0, "a v3 frame is not an old one"); }

    printf("\nCODE GENERATION — uniform, because a predictable code weakens the one control:\n");
    { uint32_t c = 0xFFFFFFFFu;
      uint8_t r[4] = { 0, 0, 0, 0 };
      ck(pair_code_pick(r, 4, &c) == 1 && c == 0u, "all-zero entropy -> code 0 (in range)");
      /* a draw inside the REJECT band must be skipped, not folded in */
      uint8_t rej[8] = { 0xFF,0xFF,0xFF,0xFF,  0x39,0x30,0x00,0x00 };   /* 0xFFFFFFFF (reject) then 12345 */
      ck(pair_code_pick(rej, 8, &c) == 1 && c == 12345u % PAIR_CODE_MOD,
         "★ a value in the reject band is SKIPPED, and the next draw is used");
      uint8_t only_rej[4] = { 0xFF,0xFF,0xFF,0xFF };
      ck(pair_code_pick(only_rej, 4, &c) == 0,
         "★ entropy exhausted returns FAILURE — it never falls back to a biased value");
      int bad = 0;
      for (uint32_t v = 0; v < 40000u; v++) {
          uint8_t b[4] = { (uint8_t)v, (uint8_t)(v>>8), (uint8_t)(v>>16), (uint8_t)(v>>24) };
          uint32_t cc;
          if (pair_code_pick(b, 4, &cc) && cc >= PAIR_CODE_MOD) bad++;
      }
      ck(bad == 0, "every accepted code is within 000000-999999"); }

    printf("\nCONFIRM OR UNDO (#302):\n");
    { pair_pend p; memset(&p, 0, sizeof p);
      uint8_t A[32], B[32], C[32], sas[4] = { 1, 2, 3, 4 }, live[32]; int owed = 9;
      memset(A, 0xA5, 32); memset(B, 0xB2, 32); memset(C, 0xC3, 32);
      ck(pair_pend_seed_to_persist(&p, A) == A, "nothing pending: a save writes the live key");
      ck(pair_pend_answer(&p, 1, &owed) == 0, "an answer with nothing pending does nothing");
      memcpy(live, A, 32); pair_pend_begin(&p, live, 0x02u, sas); memcpy(live, B, 32);   /* exchange 1: A -> B */
      ck(memcmp(pair_pend_seed_to_persist(&p, live), A, 32) == 0,
         "★ pending: a save writes the PREVIOUS key, never the unconfirmed one");
      ck(pair_pend_role_to_persist(&p, 0x03u) == 0x02u, "pending: a save writes the PREVIOUS role");
      pair_pend_begin(&p, live, 0x03u, sas); memcpy(live, C, 32);                       /* exchange 2: B -> C, no answer yet */
      ck(memcmp(p.prev_seed, A, 32) == 0 && p.prev_role == 0x02u,
         "★ a 2nd exchange before an answer keeps the ORIGINAL previous key (undo never lands on an unconfirmed one)");
      ck(pair_pend_defer_plan(&p) == 1, "pending: a plan save is DEFERRED");
      ck(pair_pend_answer(&p, 0, &owed) == 2 && owed == 1 && !p.pending && p.n_undo == 1,
         "reject: returns undo, reports the owed plan, clears pending");
      ck(pair_pend_seed_to_persist(&p, live) == live && pair_pend_defer_plan(&p) == 0,
         "after the answer: saves are live again and plans are not deferred");
      pair_pend_begin(&p, A, 0x02u, sas);
      ck(pair_pend_answer(&p, 1, &owed) == 1 && owed == 0 && p.n_confirm == 1, "confirm: returns commit, no plan owed"); }

    printf("\n%s\n", fails ? "PAIRHOST FAILED"
           : "pairhost: policy + wire — guess-limited, session-bound, SAS-gated; frames integrity-checked; codes unbiased");
    return fails ? 1 : 0;
}

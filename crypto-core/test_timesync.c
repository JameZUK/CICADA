/* test_timesync — the TIMEREQ/TIMERESP wire format, and that it composes with the decision policy.
 *
 * The estimator is trivially accurate here (tolerance ~0.8 s vs a round trip of tens of ms), so what
 * these tests are really for is the BINDING: a reply must be provably a reply to OUR request, from a
 * paired radio, unmodified, and not a replay. Everything else is field fidelity.
 * Built and run by `make -C crypto-core`, which also requires each time-sync fault injection to fail here
 * in its own check (R-C3).
 */
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include "control.h"

/* the decision policy lives firmware-side; its hardware half is behind MON_UNIT_IO, so it compiles
 * here unchanged. Including it proves the two halves actually fit together. */
#include "../firmware/monitor/src/network/timesync_policy.inc.c"

static int fails = 0;
static void ck(int c, const char *w)
{ if (c) printf("  ok    %s\n", w); else { printf("  FAIL  %s\n", w); fails++; } }

static const uint8_t ROOT[32] = {
    0x00,0x11,0x22,0x33,0x44,0x55,0x66,0x77,0x88,0x99,0xaa,0xbb,0xcc,0xdd,0xee,0xff,
    0x0f,0x1e,0x2d,0x3c,0x4b,0x5a,0x69,0x78,0x87,0x96,0xa5,0xb4,0xc3,0xd2,0xe1,0xf0 };
#define EPOCH 12345u
#define NMAX  8u
#define PEER  3u
#define NONCE 0xCAFEBABEu

int main(void)
{
    uint8_t req[AESFH_CTRL_MAX], rsp[AESFH_CTRL_MAX];
    printf("test_timesync — TIMEREQ/TIMERESP\n\n");

    size_t rq = aesfh_time_req(req, ROOT, 1u, 100u, EPOCH, NONCE, 3u, 0);
    size_t rl = aesfh_time_resp(rsp, ROOT, PEER, 200u, EPOCH, NONCE,
                                1788609600u, 750u, AESFH_STRATUM_GPS, 0u, 0u, 0u, 0);
    printf("FRAMING:\n");
    ck(rq == AESFH_CTRL_HDR + 13u + AESFH_CTRL_TAG, "TIMEREQ is header + 13 + tag (#243 level)");
    ck(rl == AESFH_CTRL_HDR + 24u + AESFH_CTRL_TAG, "TIMERESP is header + 24 + tag (#225 hold_ms, #245 air_ms)");
    ck(rl + 4u <= 5u * 10u, "★ #245 still 5 confirmed blocks on air (+4 B SCT CRC, 10 B/block) — the airing it reports is its own size");
    ck(rl <= AESFH_CTRL_MAX, "fits the control-layer maximum");

    printf("\n★ #225 THE RESPONDER'S HALF — request -> check -> response -> check, end to end:\n");
    { uint32_t got = 0; uint8_t lvl = 9;
      int who = aesfh_time_req_check(req, rq, ROOT, NMAX, EPOCH, 1, &got, &lvl, NULL, 0);
      ck(who == 1, "the asker resolves to its index");
      ck(got == NONCE, "the nonce comes back from the VERIFIED payload");
      ck(lvl == 3u, "★ #243 the level the request was keyed at comes back (the reply is keyed at it)");
      { uint8_t m[AESFH_CTRL_MAX]; uint8_t tl = 9;      /* the level bound, both sides of it */
        size_t ml = aesfh_time_req(m, ROOT, 1u, 110u, EPOCH, NONCE, AESFH_PING_LEVELS, 0);
        ck(aesfh_time_req_check(m, ml, ROOT, NMAX, EPOCH, 1, &got, NULL, NULL, 0) < 0,
           "★ #243 a TIMEREQ asking for a level > Turbo is refused (the reply would key at it)");
        ml = aesfh_time_req(m, ROOT, 1u, 111u, EPOCH, NONCE, AESFH_PING_LEVELS - 1u, 0);
        ck(aesfh_time_req_check(m, ml, ROOT, NMAX, EPOCH, 1, &got, &tl, NULL, 0) == 1 && tl == 4u,
           "★ #243 ...and one at Turbo (4) is accepted"); }
      uint8_t r2[AESFH_CTRL_MAX];
      size_t l2 = aesfh_time_resp(r2, ROOT, PEER, 300u, EPOCH, got, 1788609600u, 5u, AESFH_STRATUM_GPS, 0u, 0u, 0u, 0);
      ck(aesfh_time_resp_check(r2, l2, ROOT, NMAX, EPOCH, 1, NONCE, NULL,NULL,NULL,NULL,NULL, NULL,NULL, 0) == (int)PEER,
         "★ a response built from the CHECKED nonce is accepted by the asker");
      /* the trap: echo = the frame's last 4 bytes, big-endian (CMAC tag bytes) must never pass */
      uint32_t tail = ((uint32_t)req[rq-4] << 24) | ((uint32_t)req[rq-3] << 16)
                    | ((uint32_t)req[rq-2] << 8)  |  (uint32_t)req[rq-1];
      l2 = aesfh_time_resp(r2, ROOT, PEER, 301u, EPOCH, tail, 1788609600u, 5u, AESFH_STRATUM_GPS, 0u, 0u, 0u, 0);
      ck(aesfh_time_resp_check(r2, l2, ROOT, NMAX, EPOCH, 1, NONCE, NULL,NULL,NULL,NULL,NULL, NULL,NULL, 0) < 0,
         "(the pre-#225 echo — the frame tail — is refused: that was every real reply)");
      uint8_t bad[32]; memcpy(bad, ROOT, 32); bad[7] ^= 0x02u;
      uint8_t u[AESFH_CTRL_MAX]; size_t ul = aesfh_time_req(u, bad, 1u, 101u, EPOCH, NONCE, 0u, 0);
      ck(aesfh_time_req_check(u, ul, ROOT, NMAX, EPOCH, 1, &got, NULL, NULL, 0) < 0,
         "an unpaired radio's TIMEREQ is refused (we do not answer strangers)");
      ck(aesfh_time_req_check(rsp, rl, ROOT, NMAX, EPOCH, 1, &got, NULL, NULL, 0) < 0,
         "a TIMERESP is not accepted as a TIMEREQ"); }

    printf("\nROUND TRIP:\n");
    { uint32_t es = 0; uint16_t fr = 0; uint8_t st = 9;
      int p = aesfh_time_resp_check(rsp, rl, ROOT, NMAX, EPOCH, 1, NONCE, &es, &fr, &st, NULL, NULL, NULL, NULL, 0);
      ck(p == (int)PEER, "the responder resolves to the right radio index");
      ck(es == 1788609600u && fr == 750u && st == AESFH_STRATUM_GPS,
         "epoch_s / frac_ms / stratum survive the wire exactly"); }

    printf("\n★ BINDING — a reply must be a reply to OUR request:\n");
    { uint8_t other[AESFH_CTRL_MAX];
      size_t ol = aesfh_time_resp(other, ROOT, PEER, 201u, EPOCH, NONCE ^ 1u,
                                  1788609600u, 0u, AESFH_STRATUM_GPS, 0u, 0u, 0u, 0);
      ck(aesfh_time_resp_check(other, ol, ROOT, NMAX, EPOCH, 1, NONCE, NULL,NULL,NULL,NULL,NULL, NULL,NULL, 0) < 0,
         "a reply echoing a DIFFERENT nonce is refused (it answered someone else)"); }

    printf("\nAUTHENTICITY:\n");
    { uint8_t bad[32]; memcpy(bad, ROOT, 32); bad[0] ^= 0x40u;
      ck(aesfh_time_resp_check(rsp, rl, bad, NMAX, EPOCH, 1, NONCE, NULL,NULL,NULL,NULL,NULL, NULL,NULL, 0) < 0,
         "a different root cannot verify it"); }
    { int accepted = 0;
      for (size_t i = 0; i < rl; i++) {
          uint8_t t[AESFH_CTRL_MAX]; memcpy(t, rsp, rl); t[i] ^= 0x01u;
          if (aesfh_time_resp_check(t, rl, ROOT, NMAX, EPOCH, 1, NONCE, NULL,NULL,NULL,NULL,NULL, NULL,NULL, 0) >= 0) accepted++;
      }
      ck(accepted == 0, "every single-bit corruption of the reply is refused"); }
    { ck(aesfh_time_resp_check(req, rq, ROOT, NMAX, EPOCH, 1, NONCE, NULL,NULL,NULL,NULL,NULL, NULL,NULL, 0) < 0,
         "a TIMEREQ is not accepted as a TIMERESP");
      /* Note: the line above passes even with the TYPE check deleted, because the two payloads have
       * different lengths and the LENGTH check rejects it. To exercise type and length INDEPENDENTLY,
       * craft messages the builders would never produce. */
      uint8_t pl[AESFH_ID_LEN + 14], m[AESFH_CTRL_MAX];
      aesfh_pseudonym(pl, ROOT, PEER, EPOCH);
      for (unsigned i = AESFH_ID_LEN; i < sizeof pl; i++) pl[i] = 0;
      /* correct LENGTH, wrong TYPE */
      size_t n = aesfh_ctrl_build(m, ROOT, AESFH_CT_PRESENCE, PEER, 900u, pl, sizeof pl, 0);
      ck(aesfh_time_resp_check(m, n, ROOT, NMAX, EPOCH, 1, 0u, NULL,NULL,NULL,NULL,NULL, NULL,NULL, 0) < 0,
         "★ right length but WRONG TYPE is refused (the type check, tested alone)");
      /* correct TYPE, wrong LENGTH */
      n = aesfh_ctrl_build(m, ROOT, AESFH_CT_TIMERESP, PEER, 901u, pl, AESFH_ID_LEN + 4, 0);
      ck(aesfh_time_resp_check(m, n, ROOT, NMAX, EPOCH, 1, 0u, NULL,NULL,NULL,NULL,NULL, NULL,NULL, 0) < 0,
         "★ right type but WRONG LENGTH is refused (the length check, tested alone)"); }

    printf("\nOUTPUTS ARE NOT WRITTEN ON FAILURE:\n");
    { /* nmax=0 makes the pseudonym unresolvable, so the peer check fails LAST — after the tag and
       * the nonce have already passed. Outputs must still be untouched. */
      uint32_t es = 0xDEADBEEFu; uint16_t fr = 0xBEEFu; uint8_t st = 0x5Au;
      int r = aesfh_time_resp_check(rsp, rl, ROOT, 0u, EPOCH, 1, NONCE, &es, &fr, &st, NULL, NULL, NULL, NULL, 0);
      ck(r < 0, "an unresolvable peer is refused");
      ck(es == 0xDEADBEEFu && fr == 0xBEEFu && st == 0x5Au,
         "★ and NOTHING was written to the caller's variables"); }

    printf("\nREPLAY:\n");
    { uint32_t hw = 0;
      ck(aesfh_time_resp_check(rsp, rl, ROOT, NMAX, EPOCH, 1, NONCE, NULL,NULL,NULL,NULL,NULL, NULL,&hw, 0) == (int)PEER,
         "first use accepted, high-water advanced");
      ck(aesfh_time_resp_check(rsp, rl, ROOT, NMAX, EPOCH, 1, NONCE, NULL,NULL,NULL,NULL,NULL, NULL,&hw, 0) < 0,
         "the SAME message replayed is refused"); }

    printf("\n★ #454 IDENTITY RIDES THE HANDSHAKE (name + DMR ID, encrypted):\n");
    { static const aesfh_ident ME = { 2341201u, 9, "CICADA-02" };
      aesfh_ident YOU = { 2341202u, 16, { 0 } }; memcpy(YOU.name, "A-SIXTEEN-CHARS!", 16);   /* a full 16, no NUL */
      static const char *ID_NAME = "CICADA-02";
      uint8_t q[AESFH_CTRL_MAX], r[AESFH_CTRL_MAX]; aesfh_ident got_id; uint32_t n0 = 0;
      size_t ql = aesfh_time_req(q, ROOT, 1u, 500u, EPOCH, NONCE, 2u, &ME);
      memset(&got_id, 0x5A, sizeof got_id);
      ck(aesfh_time_req_check(q, ql, ROOT, NMAX, EPOCH, 1, &n0, NULL, NULL, &got_id) == 1 && n0 == NONCE
         && got_id.dmr_id == ME.dmr_id && got_id.len == 9 && !memcmp(got_id.name, "CICADA-02", 9),
         "★ an ASK carries the asker's DMR ID and name to the responder");
      ck(ql == AESFH_CTRL_HDR + 13u + 3u + 9u + AESFH_CTRL_TAG, "the ask grows by exactly id(3) + name(len)");
      size_t rl2 = aesfh_time_resp(r, ROOT, PEER, 501u, EPOCH, NONCE, 1788609600u, 5u, AESFH_STRATUM_GPS, 0u, 0u, 0u, &YOU);
      memset(&got_id, 0x5A, sizeof got_id);
      ck(aesfh_time_resp_check(r, rl2, ROOT, NMAX, EPOCH, 1, NONCE, NULL,NULL,NULL,NULL,NULL, NULL,NULL, &got_id) == (int)PEER
         && got_id.dmr_id == YOU.dmr_id && got_id.len == 16 && !memcmp(got_id.name, "A-SIXTEEN-CHARS!", 16),
         "★ a REPLY carries the responder's DMR ID and a full 16-char name back");
      ck(rl2 <= 76u - 4u, "the longest reply still fits the 8-block transport (76 B incl the CRC-32)");
      /* privacy: the name is the operator's and the NAME_ADVERT never sends it in the clear — neither may time sync */
      int leak = 0;
      for (size_t i = 0; i + 9u <= ql; i++) if (!memcmp(q + i, ID_NAME, 9)) leak = 1;
      for (size_t i = 0; i + 16u <= rl2; i++) if (!memcmp(r + i, "A-SIXTEEN-CHARS!", 16)) leak = 1;
      ck(!leak && (q[1] & AESFH_CF_ENC) && (r[1] & AESFH_CF_ENC), "★ the name never appears in the wire bytes (both are ENCRYPTED)");
      /* no identity (a peer without the tail, or a radio whose encryption is not ready — a lost clock asking for the
       * time): the tail-less format, plain, byte for byte; understood, and it says nothing about who sent it */
      size_t ol2 = aesfh_time_req(q, ROOT, 1u, 502u, EPOCH, NONCE, 2u, 0);
      memset(&got_id, 0x5A, sizeof got_id);
      ck(aesfh_time_req_check(q, ol2, ROOT, NMAX, EPOCH, 1, &n0, NULL, NULL, &got_id) == 1 && got_id.dmr_id == 0 && got_id.len == 0
         && ol2 == AESFH_CTRL_HDR + 13u + AESFH_CTRL_TAG && !(q[1] & AESFH_CF_ENC),
         "a tail-less ask is the OLD plain format (a lost clock can still ask), accepted, identity none");
      /* malformed tails: 1..2 bytes (no room for the id) and 20 bytes (a 17-char name) are refused, both types */
      uint8_t pl[AESFH_ID_LEN + 16 + 20], m[AESFH_CTRL_MAX]; size_t ml;
      aesfh_pseudonym(pl, ROOT, PEER, EPOCH);
      for (unsigned i = AESFH_ID_LEN; i < sizeof pl; i++) pl[i] = 0;
      /* echo nonce 0 (the zeroed bytes) checked against sent_nonce 0: ONLY the tail length can refuse these (R-C5) */
      int bad = 0;
      for (unsigned t = 1; t <= 20; t++) {
          if (t >= 3 && t <= 19) continue;
          ml = aesfh_ctrl_build(m, ROOT, AESFH_CT_TIMEREQ, PEER, 600u + t, pl, (uint8_t)(AESFH_ID_LEN + 5 + t), 1);
          if (aesfh_time_req_check(m, ml, ROOT, NMAX, EPOCH, 1, &n0, NULL, NULL, 0) >= 0) bad++;
          ml = aesfh_ctrl_build(m, ROOT, AESFH_CT_TIMERESP, PEER, 700u + t, pl, (uint8_t)(AESFH_ID_LEN + 16 + t), 1);
          if (aesfh_time_resp_check(m, ml, ROOT, NMAX, EPOCH, 1, 0u, NULL,NULL,NULL,NULL,NULL, NULL,NULL, 0) >= 0) bad++;
      }
      /* the control: the same crafted messages with a VALID tail length ARE accepted — so the refusals above are the
       * length */
      ml = aesfh_ctrl_build(m, ROOT, AESFH_CT_TIMEREQ, PEER, 650u, pl, (uint8_t)(AESFH_ID_LEN + 5 + 3), 1);
      int ok_req = aesfh_time_req_check(m, ml, ROOT, NMAX, EPOCH, 1, &n0, NULL, NULL, 0) >= 0;
      ml = aesfh_ctrl_build(m, ROOT, AESFH_CT_TIMERESP, PEER, 750u, pl, (uint8_t)(AESFH_ID_LEN + 16 + 19), 1);
      int ok_rsp = aesfh_time_resp_check(m, ml, ROOT, NMAX, EPOCH, 1, 0u, NULL,NULL,NULL,NULL,NULL, NULL,NULL, 0) >= 0;
      ck(ok_req && ok_rsp, "control: the same crafted messages with a valid tail (3, 19 bytes) ARE accepted");
      ck(bad == 0, "★ a tail of 1, 2 or 20 bytes is REFUSED on both types (only none, or id + 0..16 chars)");
      /* the encryption rule, both ways: a valid tail sent PLAIN (a name in the clear), and an ENCRYPTED message with no
       * tail */
      int mixed = 0;
      ml = aesfh_ctrl_build(m, ROOT, AESFH_CT_TIMEREQ, PEER, 660u, pl, (uint8_t)(AESFH_ID_LEN + 5 + 3), 0);
      if (aesfh_time_req_check(m, ml, ROOT, NMAX, EPOCH, 1, &n0, NULL, NULL, 0) >= 0) mixed++;
      ml = aesfh_ctrl_build(m, ROOT, AESFH_CT_TIMERESP, PEER, 760u, pl, (uint8_t)(AESFH_ID_LEN + 16 + 19), 0);
      if (aesfh_time_resp_check(m, ml, ROOT, NMAX, EPOCH, 1, 0u, NULL,NULL,NULL,NULL,NULL, NULL,NULL, 0) >= 0) mixed++;
      ml = aesfh_ctrl_build(m, ROOT, AESFH_CT_TIMEREQ, PEER, 661u, pl, (uint8_t)(AESFH_ID_LEN + 5), 1);
      if (aesfh_time_req_check(m, ml, ROOT, NMAX, EPOCH, 1, &n0, NULL, NULL, 0) >= 0) mixed++;
      ml = aesfh_ctrl_build(m, ROOT, AESFH_CT_TIMERESP, PEER, 761u, pl, (uint8_t)(AESFH_ID_LEN + 16), 1);
      if (aesfh_time_resp_check(m, ml, ROOT, NMAX, EPOCH, 1, 0u, NULL,NULL,NULL,NULL,NULL, NULL,NULL, 0) >= 0) mixed++;
      ck(mixed == 0, "★ a tail sent PLAIN, or an ENCRYPTED message with no tail, is REFUSED (both types)");
      /* the advert decodes through the same encoding */
      uint8_t adv[AESFH_CTRL_MAX]; uint16_t ai; uint32_t aid; char an[AESFH_PB_NAME]; uint8_t al;
      size_t na = aesfh_name_advert(adv, ROOT, 1u, 800u, ME.dmr_id, ME.name, ME.len);
      ck(aesfh_name_open(adv, na, ROOT, &ai, &aid, an, &al, NULL) == 1 && aid == ME.dmr_id && al == 9 && !memcmp(an, ME.name, 9),
         "the NAME_ADVERT round-trips through the same identity encoding"); }

    printf("\nDETERMINISM:\n");
    { uint8_t a[AESFH_CTRL_MAX], b[AESFH_CTRL_MAX];
      size_t la = aesfh_time_resp(a, ROOT, PEER, 7u, EPOCH, NONCE, 42u, 1u, 2u, 3u, 4u, 0u, 0);
      size_t lb = aesfh_time_resp(b, ROOT, PEER, 7u, EPOCH, NONCE, 42u, 1u, 2u, 3u, 4u, 0u, 0);
      ck(la == lb && memcmp(a, b, la) == 0, "identical inputs produce identical bytes"); }

    printf("\n★ COMPOSITION — wire format + decision policy together:\n");
    { /* a real exchange: we send at t0, the peer's clock reads 5 s ahead, we receive at t1 */
      ts_state s; ts_init(&s);
      uint32_t t0 = 100000u, t1 = 100120u;              /* 120 ms round trip */
      uint32_t es; uint16_t fr; uint8_t st;
      uint8_t m[AESFH_CTRL_MAX];
      int applied = 0;
      for (int i = 0; i < 4; i++) {
          /* ts_decide's 3rd argument is the RTT EXCESS over the two airings, not the raw RTT (passing the raw
           * rtt=120 reads every exchange as 120 ms over budget and refuses it). The reply airing crosses the wire
           * and the excess is computed exactly as timesync_wire.inc.c does: 60 ms each way, 120 ms round trip ->
           * excess 0. */
          uint16_t air = 0;
          size_t n = aesfh_time_resp(m, ROOT, PEER, (uint32_t)(300u + i), EPOCH, NONCE,
                                     1788609600u, 0u, AESFH_STRATUM_GPS, 0u, 0u, 60u, 0);
          int p = aesfh_time_resp_check(m, n, ROOT, NMAX, EPOCH, 1, NONCE, &es, &fr, &st, NULL, NULL, &air, NULL, 0);
          if (p < 0) continue;
          uint32_t rtt = 0;
          /* peer time in ms, as the firmware would compute it from epoch_s/frac_ms */
          int64_t srv = (int64_t)t1 + 5000;              /* 5 s ahead of us */
          int32_t off = ts_offset(t0, t1, srv, &rtt);
          if (ts_decide(&s, off, ts_rtt_excess(rtt, 60u, air), st, 0, 400000u + (uint32_t)i * 100000u) == TS_ACCEPT) applied++;
      }
      ck(applied == 1, "3 agreeing corrections -> exactly ONE step applied");
      ck(s.stratum == 1u, "and we become stratum 1 behind the GPS peer"); }

    printf("\n★ #232 THE FLAGS — who is answering (master? chain on GPS?):\n");
    { uint8_t m[AESFH_CTRL_MAX], f = 0xEEu, st = 0;
      size_t n = aesfh_time_resp(m, ROOT, PEER, 401u, EPOCH, NONCE, 1788609600u, 0u, 1u,
                                 AESFH_TSF_MASTER | AESFH_TSF_GPS, 0u, 0u, 0);
      ck(aesfh_time_resp_check(m, n, ROOT, NMAX, EPOCH, 1, NONCE, NULL, NULL, &st, &f, NULL, NULL, NULL, 0) == (int)PEER
         && f == (AESFH_TSF_MASTER | AESFH_TSF_GPS) && st == 1u, "flags + rank survive the wire exactly");
      n = aesfh_time_resp(m, ROOT, PEER, 402u, EPOCH, NONCE, 1788609600u, 0u, 2u, 0u, 0u, 0u, 0);
      ck(aesfh_time_resp_check(m, n, ROOT, NMAX, EPOCH, 1, NONCE, NULL, NULL, NULL, &f, NULL, NULL, NULL, 0) == (int)PEER
         && f == 0u, "a relay's zero flags read back as zero");
      m[12] ^= 0x01u;
      f = 0xEEu;
      ck(aesfh_time_resp_check(m, n, ROOT, NMAX, EPOCH, 1, NONCE, NULL, NULL, NULL, &f, NULL, NULL, NULL, 0) < 0 && f == 0xEEu,
         "★ tampered -> refused, and flags are NOT written"); }

    printf("\n★ #245 THE REPLY AIRING crosses the wire exactly, and only on success:\n");
    { uint8_t m[AESFH_CTRL_MAX]; uint16_t air = 0xEEEEu;
      size_t n = aesfh_time_resp(m, ROOT, PEER, 410u, EPOCH, NONCE, 1788609600u, 0u, AESFH_STRATUM_GPS, 0u, 372u, 1262u, 0);
      ck(aesfh_time_resp_check(m, n, ROOT, NMAX, EPOCH, 1, NONCE, NULL, NULL, NULL, NULL, NULL, &air, NULL, 0) == (int)PEER
         && air == 1262u, "air_ms survives the wire exactly (the measured 1262 ms reply airing)");
      m[AESFH_CTRL_HDR + 22u] ^= 0x01u; air = 0xEEEEu;
      ck(aesfh_time_resp_check(m, n, ROOT, NMAX, EPOCH, 1, NONCE, NULL, NULL, NULL, NULL, NULL, &air, NULL, 0) < 0
         && air == 0xEEEEu, "a tampered air_ms is refused by the MAC, and NOT written"); }

    printf("\n★ #225 THE HOLD — the reply half of the round trip is longer than the request half:\n");
    { uint8_t m[AESFH_CTRL_MAX]; uint16_t hold = 0;
      size_t n = aesfh_time_resp(m, ROOT, PEER, 400u, EPOCH, NONCE, 1788609600u, 0u, AESFH_STRATUM_GPS, 0u, 700u, 0u, 0);
      ck(aesfh_time_resp_check(m, n, ROOT, NMAX, EPOCH, 1, NONCE, NULL, NULL, NULL, NULL, &hold, NULL, NULL, 0) == (int)PEER
         && hold == 700u, "hold_ms survives the wire exactly");
      /* the hardware's shape: TRUE offset +5000 ms; the request takes 900 ms to be delivered, the responder
       * holds it 700 ms before stamping, the reply takes 900 ms back. All times in the ASKER's clock. */
      uint32_t t0 = 100000u, t_rx = t0 + 900u, t_stamp = t_rx + 700u, t1 = t_stamp + 900u, rtt = 0;
      int64_t srv = (int64_t)t_stamp + 5000;          /* the responder's clock at its stamp */
      int32_t old_est = ts_offset(t0, t1, srv, &rtt);
      int32_t new_est = ts_offset_hold(t0, t1, srv, 700u, &rtt);
      ck(old_est - 5000 == 350, "(Cristian's estimate is biased by exactly hold/2 = +350 ms — the HW residual)");
      ck(new_est == 5000, "★ NTP's estimate with the reported hold is EXACT (+5000 ms)");
      ck(ts_offset_hold(t0, t1, srv, 0u, &rtt) == old_est, "hold 0 reduces to Cristian's (old peers unchanged in maths)");
      ck(ts_offset_hold(t0, t1, srv, 99999u, &rtt) == (int32_t)(srv - (int64_t)t1),
         "an impossible hold (> rtt) is clamped to the round trip"); }

    printf("\n%s\n", fails ? "TEST_TIMESYNC FAILED"
           : "test_timesync: framing, binding, authenticity, replay, determinism, and policy composition");
    return fails ? 1 : 0;
}

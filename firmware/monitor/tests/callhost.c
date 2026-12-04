/* callhost — host self-check of call_accept.inc.c, receive-side call addressing. No hardware.
 *
 * These tests define what "addressable" means: a private call for someone else must not open, and a group call on a
 * talkgroup the radio does not monitor must not open. Those two are the whole point — everything else is bookkeeping.
 */
#include <stdio.h>
#include <stdint.h>
#include <string.h>

#include "call_accept.inc.c"

static int fails = 0;
static void ck(int c, const char *w)
{ if (c) printf("  ok    %s\n", w); else { printf("  FAIL  %s\n", w); fails++; } }

/* build the 9 LC bytes exactly as dmr_build_lc() does */
static void mk(uint8_t *lc, uint8_t flco, int priv, uint32_t dst, uint32_t src)
{
    lc[0] = flco; lc[1] = priv ? 0x10u : 0x00u; lc[2] = priv ? 0x40u : 0x00u;
    lc[3] = (uint8_t)(dst >> 16); lc[4] = (uint8_t)(dst >> 8); lc[5] = (uint8_t)dst;
    lc[6] = (uint8_t)(src >> 16); lc[7] = (uint8_t)(src >> 8); lc[8] = (uint8_t)src;
}
static call_verdict judge(call_cfg *c, uint8_t flco, int priv, uint32_t dst, uint32_t src)
{
    uint8_t lc[9]; call_lc p; mk(lc, flco, priv, dst, src);
    if (!call_lc_parse(lc, &p)) { p.flco = 0xFFu; p.dst = dst; p.src = src; }
    return call_accept(c, &p);
}

#define ME   0x00BCA14Eu
#define TG9  9u
#define OTHER 0x00123456u

int main(void)
{
    printf("callhost — receive-side call addressing\n\n");

    printf("★ THE TWO THAT MATTER — a call not for us must NOT open:\n");
    { call_cfg c; call_cfg_init(&c, ME); call_tg_add(&c, TG9);
      ck(judge(&c, CALL_FLCO_UNIT, 1, OTHER, 0x999u) == CALL_REJECT,
         "a PRIVATE call addressed to ANOTHER radio is rejected");
      ck(judge(&c, CALL_FLCO_GROUP, 1, 77u, 0x999u) == CALL_REJECT,
         "a GROUP call on a talkgroup we do not monitor is rejected"); }

    printf("\nACCEPTANCE:\n");
    { call_cfg c; call_cfg_init(&c, ME); call_tg_add(&c, TG9);
      ck(judge(&c, CALL_FLCO_UNIT,  1, ME,  0x999u) == CALL_ACC_PRIVATE, "private call to US: accepted");
      ck(judge(&c, CALL_FLCO_GROUP, 1, TG9, 0x999u) == CALL_ACC_GROUP,   "group call on OUR talkgroup: accepted");
      ck(call_tg_add(&c, 77u) && judge(&c, CALL_FLCO_GROUP, 1, 77u, 0x999u) == CALL_ACC_GROUP,
         "a second monitored talkgroup also opens (all radios join the group call)");
      ck(call_tg_add(&c, TG9) && c.ntg == 2u, "adding a talkgroup twice is idempotent"); }

    printf("\nPARSING — the bytes dmr_build_lc actually emits:\n");
    { uint8_t lc[9]; call_lc p;
      mk(lc, CALL_FLCO_GROUP, 1, TG9, ME);
      ck(call_lc_parse(lc, &p) == 1, "a well-formed group LC parses");
      ck(p.dst == TG9 && p.src == ME, "DEST and SRC are the 24-bit fields, not swapped");
      ck(p.privacy == 1u && p.fid == 0x10u, "privacy is SVC bit6 and FID is 0x10 (stock's own air)");
      mk(lc, CALL_FLCO_GROUP, 0, TG9, ME);
      ck(call_lc_parse(lc, &p) == 1 && p.privacy == 0u, "a plain call is not flagged private");
      /* the PF bit is NOT part of the FLCO — a radio that folded it in would misclassify */
      mk(lc, (uint8_t)(CALL_FLCO_GROUP | 0x80u), 1, TG9, ME);
      ck(call_lc_parse(lc, &p) == 1 && p.flco == CALL_FLCO_GROUP,
         "★ the ETSI Protect Flag (bit7) is masked off, not mistaken for the FLCO");
      mk(lc, 0x07u, 0, TG9, ME);
      ck(call_lc_parse(lc, &p) == 0, "an FLCO we do not understand is refused, not guessed at"); }

    /* The frame off the air: lc77 frames as captured from a radio's SCT (the 24-bit source IDs replaced by neutral test
     * IDs), not our own builder: a test that feeds our TX bytes to our RX parser proves the two agree, not that either
     * matches the wire. */
    printf("\nTHE BURST AS IT ARRIVES (captured lc77 frames):\n");
    { static const uint8_t VH_ENC[12]  = {0x43,0x01,0x09, 0x00,0x10,0x40, 0x00,0x00,0x09, 0x10,0x1a,0x2b};
      static const uint8_t VH_11[12]   = {0x43,0x11,0x09, 0x00,0x10,0x40, 0x00,0x00,0x09, 0x10,0x5e,0x6f};
      static const uint8_t VH_CLR[12]  = {0x43,0x01,0x09, 0x00,0x00,0x00, 0x00,0x00,0x09, 0x10,0x5e,0x6f};
      static const uint8_t TERM[12]    = {0x43,0x02,0x09, 0x00,0x10,0x40, 0x00,0x00,0x09, 0x10,0x5e,0x6f};
      static const uint8_t PI[13]      = {0x43,0x00,0x0a, 0x25,0x10,0xf5,0x00,0x14,0x30,0x00, 0x00,0x00,0x09};
      static const uint8_t DATAHDR[13] = {0x43,0x06,0x0a, 0xc3,0x45,0x00,0x00,0x09,0x10,0x5e,0x6f,0x85,0x48};
      static const uint8_t SHORT1F[5]  = {0x43,0x1f,0x02, 0x00,0x0d};
      call_cfg c; call_lc p; call_cfg_init(&c, 0x103c4du); call_tg_add(&c, TG9);
      ck(call_lc_from_burst(VH_ENC, 12, &p) == 1 && p.flco == CALL_FLCO_GROUP && p.dst == TG9 && p.src == 0x101a2bu
         && p.privacy == 1u, "★ an encrypted voice LC header: group, TG 9, source 0x101a2b (R-1A2B's DMR ID), privacy");
      ck(call_accept(&c, &p) == CALL_ACC_GROUP, "★ ...and it OPENS on TG 9 (the #99 offset rejected every one)");
      ck(call_lc_from_burst(VH_11, 12, &p) == 1 && p.src == 0x105e6fu, "the 0x11 variant of the header carries the same LC");
      ck(call_lc_from_burst(VH_CLR, 12, &p) == 1 && p.privacy == 0u && p.dst == TG9, "a clear header: not private");
      ck(call_lc_from_burst(TERM, 12, &p) == 1 && p.src == 0x105e6fu, "the terminator (type 2) carries the LC too");
      ck(call_lc_from_burst(PI, 13, &p) == 0, "★ a PI header is NOT an LC (it read as a group call to 0x10f500)");
      ck(call_lc_from_burst(DATAHDR, 13, &p) == 0, "a data header is not an LC");
      ck(call_lc_from_burst(SHORT1F, 5, &p) == 0, "a short 0x1f burst is not an LC");
      ck(call_lc_from_burst(VH_ENC, 11, &p) == 0, "a header cut short of its source ID is not parsed");
      /* the talker an encrypted call's voice key is derived for (call_lc_talker): every LC that names one, nothing else */
      ck(call_lc_talker(VH_ENC, 12) == 0x101a2bu && call_lc_talker(VH_11, 12) == 0x105e6fu
         && call_lc_talker(TERM, 12) == 0x105e6fu,
         "★ the voice key's talker: the SRC of the header, of its 0x11 variant (the embedded LC) and of the terminator");
      ck(!call_lc_talker(PI, 13) && !call_lc_talker(DATAHDR, 13) && !call_lc_talker(SHORT1F, 5) && !call_lc_talker(VH_ENC, 11),
         "★ ...and none from a PI, a data header, a short burst or a header cut short of its SRC");
      { uint8_t ta[12]; memcpy(ta, VH_ENC, 12); ta[3] = 0x04u;   /* FLCO 4: a talker-alias block, no SRC in it */
        ck(!call_lc_talker(ta, 12), "a talker-alias block names no talker");
        memcpy(ta, VH_ENC, 12); ta[9] = ta[10] = ta[11] = 0u;
        ck(!call_lc_talker(ta, 12), "an LC with SRC 0 names no talker (0 is the unknown talker)"); } }

    printf("\nPROMISCUOUS MODE:\n");
    { call_cfg c; call_cfg_init(&c, ME); call_tg_add(&c, TG9);
      ck(c.monitor == 0u, "monitor mode is OFF by default — selectivity is the default, not an option");
      c.monitor = 1u;
      ck(judge(&c, CALL_FLCO_UNIT, 1, OTHER, 0x999u) == CALL_ACC_MONITOR,
         "with monitor on, someone else's call opens — and is REPORTED as monitor, not as ours");
      ck(judge(&c, CALL_FLCO_UNIT, 1, ME, 0x999u) == CALL_ACC_PRIVATE,
         "★ a call really addressed to us still reports PRIVATE — monitor never disguises it"); }

    printf("\nOBSERVABILITY:\n");
    { call_cfg c; call_cfg_init(&c, ME); call_tg_add(&c, TG9);
      judge(&c, CALL_FLCO_UNIT, 1, OTHER, 1u);
      judge(&c, CALL_FLCO_UNIT, 1, ME,    1u);
      ck(c.n[CALL_REJECT] == 1u && c.n[CALL_ACC_PRIVATE] == 1u,
         "accepted and rejected calls are both COUNTED"); }

    printf("\n%s\n", fails ? "CALLHOST FAILED"
           : "callhost: addressing — private to us only, group on monitored TGs only, PF masked, monitor explicit");
    return fails ? 1 : 0;
}
